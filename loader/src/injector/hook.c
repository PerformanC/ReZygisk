#include <stdlib.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <dlfcn.h>
#include <link.h>
#include <regex.h>

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <unistd.h>

#include <csoloader.h>
#include <plti.h>

#include "daemon.h"
#include "hook.h"
#include "misc.h"
#include "module.h"

#include "art_method.h"
#include "cpp_strings.h"
#include "registers.h"

void *start_addr = NULL;
size_t block_size = 0;

dev_t self_dev;
ino_t self_ino;

/* INFO: Flag indices */
enum {
  POST_SPECIALIZE,
  APP_FORK_AND_SPECIALIZE,
  APP_SPECIALIZE,
  SERVER_FORK_AND_SPECIALIZE,
  DO_REVERT_UNMOUNT,
  SKIP_FD_SANITIZATION,

  FLAG_MAX
};

#define MAX_FD_SIZE 32768
#define MAX_REGISTER_INFO 64
#define MAX_IGNORE_INFO 64
#define MAX_EXEMPTED_FDS 128

#define FD_ALLOWED_SET(ctx, fd) ((ctx)->allowed_fds[(fd) >> 3] |= (uint8_t)(1u << ((fd) & 7)))
#define FD_ALLOWED_GET(ctx, fd) (((ctx)->allowed_fds[(fd) >> 3] & (uint8_t)(1u << ((fd) & 7))) != 0)

struct register_info {
  regex_t regex;
  char *symbol;
  void *callback;
  void **backup;
};

struct ignore_info {
  regex_t regex;
  char *symbol;
};

struct zygisk_context {
  JNIEnv *env;
  union {
    void *ptr;
    struct app_specialize_args_v5 *app;
    struct server_specialize_args_v1 *server;
  } args;

  const char *process;
  jstring process_jstr;

  int pid;
  bool forked;
  uint32_t flags;
  uint32_t info_flags;
  uint8_t allowed_fds[MAX_FD_SIZE / 8];
  int exempted_fds[MAX_EXEMPTED_FDS];
  size_t exempted_fds_count;

  pthread_mutex_t hook_info_lock;
  struct register_info register_info[MAX_REGISTER_INFO];
  size_t register_info_count;
  struct ignore_info ignore_info[MAX_IGNORE_INFO];
  size_t ignore_info_count;
};

/* INFO: Current context */
static struct zygisk_context *g_ctx = NULL;

/* INFO: Helper macros for flags */
#define FLAG_SET(ctx, f) ((ctx)->flags |= (1u << (f)))
#define FLAG_GET(ctx, f) (((ctx)->flags & (1u << (f))) != 0)

#define DCL_PRE_POST(name)                                   \
  static void rz_## name ##_pre(struct zygisk_context *ctx); \
  static void rz_## name ##_post(struct zygisk_context *ctx)

/* INFO: Early declarations */
static void rz_init(struct zygisk_context *ctx, JNIEnv *env, void *args);
static void rz_cleanup(struct zygisk_context *ctx);

DCL_PRE_POST(run_modules);
DCL_PRE_POST(fork);
DCL_PRE_POST(app_specialize);
DCL_PRE_POST(nativeForkAndSpecialize);
DCL_PRE_POST(nativeSpecializeAppProcess);
DCL_PRE_POST(nativeForkSystemServer);

#undef DCL_PRE_POST

static inline bool is_zygote_child(struct zygisk_context *ctx) {
  if (FLAG_GET(ctx, APP_FORK_AND_SPECIALIZE) || FLAG_GET(ctx, SERVER_FORK_AND_SPECIALIZE)) {
    return ctx->pid == 0;
  }

  return ctx->pid <= 0;
}

struct plt_hook_entry {
  const char *lib_path;
  const char *symbol;
  void *new_func;
  void **backup;
  uint32_t group_id;
};

struct jni_hook_entry {
  uintptr_t orig;
  uintptr_t backup;
};

struct plti plti_ctx;

static struct plt_hook_entry *plt_hook_list = NULL;
static size_t plt_hook_list_count = 0;

static struct jni_hook_entry *jni_hook_list = NULL;
static size_t jni_hook_list_count = 0;

struct rezygisk_module *zygisk_modules = NULL;
size_t zygisk_module_length = 0;

static bool should_unmap_zygisk = false;
static bool art_pages_all_stashed = true;
static atomic_bool enable_unloader = false;
static atomic_int active_unloader_calls = 0;
static atomic_flag unloader_hooked = ATOMIC_FLAG_INIT;
static bool hooked_fork = false;
static bool hooked_strdup = false;
static bool hooked_property_get = false;
static bool hooked_reopen_or_detach = false;
static bool hooked_reopen_file = false;
static bool hooked_setstacksize = false;

/* INFO: Helper function to add to PLT hook list */
static bool plt_hook_list_add(const char *lib_path, const char *symbol, void *new_func, void **backup, uint32_t group_id) {
  struct plt_hook_entry *new_plt_hook_list = realloc(plt_hook_list, (plt_hook_list_count + 1) * sizeof(struct plt_hook_entry));
  if (!new_plt_hook_list) {
    LOGE("Failed to reallocate buffer for PLT hook list");

    return false;
  }
  plt_hook_list = new_plt_hook_list;

  plt_hook_list[plt_hook_list_count].lib_path = lib_path;
  plt_hook_list[plt_hook_list_count].symbol = symbol;
  plt_hook_list[plt_hook_list_count].new_func = new_func;
  plt_hook_list[plt_hook_list_count].backup = backup;
  plt_hook_list[plt_hook_list_count].group_id = group_id;
  plt_hook_list_count++;

  return true;
}

static bool update_mnt_ns(enum mount_namespace_state mns_state, bool dry_run) {
  char ns_path[PATH_MAX];
  if (!rezygiskd_update_mns(mns_state, ns_path, sizeof(ns_path))) {
    PLOGE("Failed to update mount namespace");

    return false;
  }

  if (dry_run) return true;

  int updated_ns = open(ns_path, O_RDONLY | O_CLOEXEC);
  if (updated_ns == -1) {
    PLOGE("Failed to open mount namespace [%s]", ns_path);

    return false;
  }

  char *mns_state_str = "unknown";
  if (mns_state == Clean) mns_state_str = "clean";
  if (mns_state == Mounted) mns_state_str = "mounted";

  LOGD("set mount namespace to [%s] fd=[%d]: %s", ns_path, updated_ns, mns_state_str);

  if (setns(updated_ns, CLONE_NEWNS) == -1) {
    PLOGE("Failed to set mount namespace [%s]", ns_path);

    close(updated_ns);

    return false;
  }

  close(updated_ns);

  return true;
}

/* INFO: Hook function declarations */
#define DCL_HOOK_FUNC(ret, func, ...) \
  ret (*old_##func)(__VA_ARGS__);     \
  ret new_##func(__VA_ARGS__)

/* INFO: ReZygisk already performs a fork in zygisk_context::fork_pre, because of that,
           we avoid duplicate fork in nativeForkAndSpecialize and nativeForkSystemServer
           by caching the pid in fork_pre function and only performing fork if the pid
           is non-0, or in other words, if we (libzygisk.so) already forked.
*/
static void sync_art_pages(void);
DCL_HOOK_FUNC(int, fork) {
  if (g_ctx && g_ctx->forked) return g_ctx->pid;

  /* INFO: Sync ART pages so the forked child doesn't inherit stale pages */
  sync_art_pages();

  int pid = old_fork();
  if (pid == 0) {
    atomic_store_explicit(&active_unloader_calls, 0, memory_order_release);
  }

  return pid;
}

/* INFO: file_path is a std::string in the actual class. We represent it as opaque bytes. */
#ifdef __LP64__
  #define STD_STRING_SIZE 24
#else
  #define STD_STRING_SIZE 12
#endif

struct FileDescriptorInfo {
  const int fd;
  const struct stat stat;
  /* INFO: std::string, actually */
  char file_path_storage[STD_STRING_SIZE];
  const int open_flags;
  const int fd_flags;
  const int fs_flags;
  const off_t offset;
  const bool is_sock;
};

/* INFO: This hook avoids that umounted overlays made by root modules lead to Zygote
           to Abort its operation as it cannot open anymore.

   SOURCES:
     - https://android.googlesource.com/platform/frameworks/base/+/refs/tags/android-14.0.0_r1/core/jni/fd_utils.cpp#346
     - https://android.googlesource.com/platform/frameworks/base/+/refs/tags/android-14.0.0_r1/core/jni/fd_utils.cpp#544
     - https://android.googlesource.com/platform/frameworks/base/+/refs/tags/android-14.0.0_r1/core/jni/com_android_internal_os_Zygote.cpp#2329
*/
DCL_HOOK_FUNC(bool, _ZNK18FileDescriptorInfo14ReopenOrDetach, void *_this, void *fail_fn) {
  const int fd = *(const int *)((uintptr_t)_this + offsetof(struct FileDescriptorInfo, fd));
  const void *file_path_std_string = (const void *)((uintptr_t)_this + offsetof(struct FileDescriptorInfo, file_path_storage));
  const char *file_path = read_std_string(file_path_std_string);
  const bool is_sock = *(const bool *)((uintptr_t)_this + offsetof(struct FileDescriptorInfo, is_sock));

  if (is_sock || !file_path)
    goto bypass_fd_check;

  if (strncmp(file_path, "/memfd:", strlen("/memfd:")) == 0)
    goto bypass_fd_check;

  if (access(file_path, F_OK) == -1) {
    LOGD("Failed to open file %s, detaching it", file_path);

    close(fd);

    return true;
  }

  bypass_fd_check:
    return old__ZNK18FileDescriptorInfo14ReopenOrDetach(_this, fail_fn);
}

/* INFO: Android 18 split ReopenOrDetach into ReopenFile (skips O_PATH) and DetachSocket. */
DCL_HOOK_FUNC(void, _ZNK18FileDescriptorInfo10ReopenFile, void *_this, void *fail_fn) {
  const int fd = *(const int *)((uintptr_t)_this + offsetof(struct FileDescriptorInfo, fd));
  const void *file_path_std_string = (const void *)((uintptr_t)_this + offsetof(struct FileDescriptorInfo, file_path_storage));
  const char *file_path = read_std_string(file_path_std_string);
  const int open_flags = *(const int *)((uintptr_t)_this + offsetof(struct FileDescriptorInfo, open_flags));

  if ((open_flags & O_PATH) || !file_path)
    goto bypass_fd_check;

  if (strncmp(file_path, "/memfd:", strlen("/memfd:")) == 0)
    goto bypass_fd_check;

  if (access(file_path, F_OK) == -1) {
    LOGD("Failed to open file %s, detaching it", file_path);

    close(fd);

    return;
  }

  bypass_fd_check:
    old__ZNK18FileDescriptorInfo10ReopenFile(_this, fail_fn);
}

static void unhook_functions(void);
/* INFO: Self-unloading is not a direct task, it requires the utilization of tail
           optimization, which requires the signature to be the same as munmap, or
           else munmap will be executed and will try to reach our code, leading to
           a segmentation fault.

         To counter that, we hook pthread_attr_setstacksize, which is called around
           when the VM daemon starts, to allow this to happen before the app can
           execute code.
*/
DCL_HOOK_FUNC(int, pthread_attr_setstacksize, void *target, size_t size) {
  atomic_fetch_add_explicit(&active_unloader_calls, 1, memory_order_acq_rel);

  int res = old_pthread_attr_setstacksize((pthread_attr_t *)target, size);
  LOGV("Call pthread_attr_setstacksize in [tid, pid]: %d, %d", gettid(), getpid());

  if (!atomic_load_explicit(&enable_unloader, memory_order_acquire) || gettid() != getpid() || res != 0) {
    atomic_fetch_sub_explicit(&active_unloader_calls, 1, memory_order_acq_rel);
    return res;
  }

  if (!atomic_exchange_explicit(&enable_unloader, false, memory_order_acq_rel)) {
    atomic_fetch_sub_explicit(&active_unloader_calls, 1, memory_order_acq_rel);
    return res;
  }

  unhook_functions();
  csoloader_deinit();

  /* INFO: Modules might use libzygisk.so after postAppSpecialize. We can only
             free it when we are really before our unmap. */
  free(zygisk_modules);
  zygisk_modules = NULL;
  zygisk_module_length = 0;

  plti_deinit(&plti_ctx);

  for (int spin = 0; spin < 1000 && atomic_load_explicit(&active_unloader_calls, memory_order_acquire) > 1; spin++) {
    sched_yield();
  }
  if (atomic_load_explicit(&active_unloader_calls, memory_order_acquire) > 1) {
    should_unmap_zygisk = false;
  }

  if (!should_unmap_zygisk) {
    LOGW("Skipping munmap of libzygisk.so");
    atomic_fetch_sub_explicit(&active_unloader_calls, 1, memory_order_acq_rel);
    return res;
  }

  LOGD("unmap libzygisk.so loaded at %p with size %zu", start_addr, block_size);

  [[clang::musttail]] return munmap(start_addr, block_size);
}

static void initialize_jni_hook(void);

DCL_HOOK_FUNC(char *, strdup, const char *str) {
  if (str && strcmp(str, "com.android.internal.os.ZygoteInit") == 0) {
    LOGV("strdup %s", str);

    initialize_jni_hook();
  }

  return old_strdup(str);
}

static void hook_unloader(void);
/*
  INFO: Our goal is to get called after libart.so is loaded, but before ART actually starts running.
          If we are too early, we won't find libart.so in maps, and if we are too late, we could make other
          threads crash if they try to use the PLT while we are in the process of hooking it.
          For this task, hooking property_get was chosen as there are lots of calls to this, so it's
          relatively unlikely to break.

        After we succeed in getting called at a point where libart.so is already loaded, we will ignore
          the rest of the property_get calls.
  SOURCES:
   - https://github.com/aosp-mirror/platform_frameworks_base/blob/1cdfff555f4a21f71ccc978290e2e212e2f8b168/core/jni/AndroidRuntime.cpp#L1266
   - https://github.com/aosp-mirror/platform_frameworks_base/blob/1cdfff555f4a21f71ccc978290e2e212e2f8b168/core/jni/AndroidRuntime.cpp#L791
*/
DCL_HOOK_FUNC(int, property_get, const char *key, char *value, const char *default_value) {
  hook_unloader();

  return old_property_get(key, value, default_value);
}

#undef DCL_HOOK_FUNC

static bool stash_art_page(uintptr_t addr) {
  size_t pagesize = (size_t)getpagesize();
  uintptr_t page = addr & ~(pagesize - 1);

  for (size_t i = 0; i < jni_hook_list_count; i++) {
    if (jni_hook_list[i].orig == page) return true;
  }

  struct jni_hook_entry *tmp_jni_hook_list = realloc(jni_hook_list, (jni_hook_list_count + 1) * sizeof(struct jni_hook_entry));
  if (!tmp_jni_hook_list) {
    LOGE("Failed to reallocate buffer for JNI hook list");

    return false;
  }
  jni_hook_list = tmp_jni_hook_list;

  /* INFO: Reserve in the highest free address below the stack (past stack_guard_gap)
             so moving the backup VMA back never leaves a VMA gap. */
  void *backup = MAP_FAILED;
  struct rlimit stack_limit;
  if (getrlimit(RLIMIT_STACK, &stack_limit) == 0 && stack_limit.rlim_cur != RLIM_INFINITY) {
    uintptr_t sp_page = (uintptr_t)&stack_limit & ~(pagesize - 1);
    uintptr_t guard = pagesize * 257;

    if (stack_limit.rlim_cur < (rlim_t)sp_page && sp_page - (uintptr_t)stack_limit.rlim_cur > guard) {
      uintptr_t hint = (sp_page - (uintptr_t)stack_limit.rlim_cur - guard) & ~(pagesize - 1);
      uintptr_t lowest = 0;
      for (int tries = 0; tries < 256 && hint > lowest; tries++) {
        void *base = mmap((void *)hint, pagesize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (base == MAP_FAILED) break;

        if ((uintptr_t)base == hint) {
          backup = base;

          break;
        }

        if (!lowest && (uintptr_t)base < hint) lowest = (uintptr_t)base;
        munmap(base, pagesize);

        if (hint < pagesize) break;
        hint -= pagesize;
      }
    }
  }

  if (backup == MAP_FAILED) {
    backup = mmap(NULL, pagesize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  }

  if (backup == MAP_FAILED) {
    LOGE("Failed to allocate backup page for ART page at %p", (void *)page);

    return false;
  }

  if (mremap((void *)page, pagesize, pagesize, MREMAP_FIXED | MREMAP_MAYMOVE, backup) == MAP_FAILED) {
    PLOGE("Failed to move ART page at %p to backup", (void *)page);

    munmap(backup, pagesize);

    return false;
  }

  if (mmap((void *)page, pagesize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
    PLOGE("Failed to map anonymous ART page at %p", (void *)page);

    mremap(backup, pagesize, pagesize, MREMAP_FIXED | MREMAP_MAYMOVE, (void *)page);

    return false;
  }

  memcpy((void *)page, backup, pagesize);
  jni_hook_list[jni_hook_list_count++] = (struct jni_hook_entry){ .orig = page, .backup = (uintptr_t)backup };

  return true;
}

static bool can_hook_jni = false;
static jint MODIFIER_NATIVE = 0;
static jmethodID member_getModifiers = NULL;

static void hook_jni_methods_internal(JNIEnv *env, const char *clz, JNINativeMethod *methods, int numMethods, bool stash_pages) {
  if (!can_hook_jni || !env || !clz || !methods || numMethods <= 0) return;

  size_t num_methods = (size_t)numMethods;
  if (num_methods > SIZE_MAX / sizeof(JNINativeMethod)) return;

  jclass clazz = (*env)->FindClass(env, clz);
  if (!clazz) {
    (*env)->ExceptionClear(env);

    memset(methods, 0, num_methods * sizeof(JNINativeMethod));

    return;
  }

  JNINativeMethod stack_hooks[32];
  JNINativeMethod *hooks = stack_hooks;
  if (numMethods > 32) {
    hooks = malloc(num_methods * sizeof(JNINativeMethod));
    if (!hooks) {
      LOGE("Failed to allocate JNI hook array for %d methods", numMethods);
      memset(methods, 0, num_methods * sizeof(JNINativeMethod));
      (*env)->DeleteLocalRef(env, clazz);
      return;
    }
  }
  size_t hooks_count = 0;

  for (int i = 0; i < numMethods; i++) {
    bool is_static = false;

    JNINativeMethod *nm = &methods[i];
    if (!nm->name || !nm->signature || !nm->fnPtr) {
      nm->fnPtr = NULL;

      continue;
    }

    jmethodID mid = (*env)->GetMethodID(env, clazz, nm->name, nm->signature);
    if (!mid) {
      (*env)->ExceptionClear(env);
      mid = (*env)->GetStaticMethodID(env, clazz, nm->name, nm->signature);
      is_static = true;
    }

    if (!mid) {
      (*env)->ExceptionClear(env);
      nm->fnPtr = NULL;

      continue;
    }

    jobject method = (*env)->ToReflectedMethod(env, clazz, mid, is_static);
    if (!method) {
      (*env)->ExceptionClear(env);
      nm->fnPtr = NULL;

      continue;
    }

    jint modifier = (*env)->CallIntMethod(env, method, member_getModifiers);
    if ((*env)->ExceptionCheck(env) || (modifier & MODIFIER_NATIVE) == 0) {
      (*env)->ExceptionClear(env);
      nm->fnPtr = NULL;

      (*env)->DeleteLocalRef(env, method);

      continue;
    }

    void *art_method = amethod_from_reflected_method(env, method);
    if (!art_method) {
      if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
      nm->fnPtr = NULL;
      (*env)->DeleteLocalRef(env, method);

      continue;
    }

    if (stash_pages && !stash_art_page((uintptr_t)art_method + data_offset)) {
      art_pages_all_stashed = false;
    }

    void *orig = amethod_get_data((uintptr_t)art_method);
    if (!orig) {
      nm->fnPtr = NULL;
      (*env)->DeleteLocalRef(env, method);

      continue;
    }

    hooks[hooks_count++] = *nm;
    nm->fnPtr = orig;

    LOGV("replaced %s %s orig %p: %s", clz, nm->name, orig, nm->signature);

    (*env)->DeleteLocalRef(env, method);
  }

  if (hooks_count > 0) {
    if ((*env)->RegisterNatives(env, clazz, hooks, (jint)hooks_count) != JNI_OK || (*env)->ExceptionCheck(env)) {
      (*env)->ExceptionClear(env);
      LOGE("RegisterNatives failed for %s", clz);
      for (int i = 0; i < numMethods; i++) {
        methods[i].fnPtr = NULL;
      }
    }
  }

  if (hooks != stack_hooks) free(hooks);
  (*env)->DeleteLocalRef(env, clazz);
}

void hook_jni_methods(JNIEnv *env, const char *clz, JNINativeMethod *methods, int numMethods) {
  hook_jni_methods_internal(env, clz, methods, numMethods, false);
}

/* INFO: JNI method hook definitions */
#include "jni_hooks.h"

/* INFO: Sync non-ReZygisk ART mutations into backup so forked children/USAPs inherit
           an up-to-date page. */
static void sync_art_pages(void) {
  if (!jni_hook_list_count) return;

  size_t pagesize = (size_t)getpagesize();
  uintptr_t self_start = (uintptr_t)start_addr;
  uintptr_t self_end = self_start + block_size;

  for (size_t i = 0; i < jni_hook_list_count; i++) {
    struct jni_hook_entry *entry = &jni_hook_list[i];

    for (size_t offset = 0; offset < pagesize; offset += sizeof(uintptr_t)) {
      uintptr_t orig_val = *(uintptr_t *)(entry->orig + offset);
      uintptr_t backup_val = *(uintptr_t *)(entry->backup + offset);
      if (orig_val == backup_val) continue;

      if (self_start && orig_val >= self_start && orig_val < self_end) {
        continue;
      }

      *(uintptr_t *)(entry->backup + offset) = orig_val;
    }
  }
}

static bool stat_dl_path(const char *path, dev_t *dev, ino_t *ino) {
  /* INFO: The device and inode belong to the container when the library lives
             inside of an APK (e.g. /data/app/.../base.apk!/lib/arm64-v8a/x.so). */
  struct stat st;
  *dev = 0;
  *ino = 0;

  const char *zip = strstr(path, "!/");
  if (zip) {
    char *container = strndup(path, (size_t)(zip - path));
    if (!container) return false;
    bool ok = (stat(container, &st) == 0);
    free(container);
    if (!ok) return false;
    *dev = st.st_dev;
    *ino = st.st_ino;
    return true;
  }

  if (stat(path, &st) != 0) return false;
  *dev = st.st_dev;
  *ino = st.st_ino;
  return true;
}

struct dl_collect_ctx {
  struct maps_info *maps;
  size_t capacity;
};

/* INFO: Collect candidate libraries across Bionic, ReZygisk, and loaded modules without procfs */
static int collect_dl_libs(struct dl_phdr_info *info, size_t size, void *data) {
  (void) size;

  struct dl_collect_ctx *ctx = (struct dl_collect_ctx *)data;
  struct maps_info *maps = ctx->maps;
  if (!info->dlpi_name || info->dlpi_name[0] == '\0') return 0;

  for (ElfW(Half) i = 0; i < info->dlpi_phnum; i++) {
    const ElfW(Phdr) *phdr = &info->dlpi_phdr[i];
    if (phdr->p_type != PT_LOAD || phdr->p_offset != 0 || !(phdr->p_flags & PF_R)) continue;

    if (maps->length >= ctx->capacity) {
      size_t new_cap = ctx->capacity ? ctx->capacity * 2 : 128;
      struct map_entry *new_maps = realloc(maps->maps, new_cap * sizeof(struct map_entry));
      if (!new_maps) {
        LOGE("Failed to reallocate memory for maps");

        return 0;
      }
      maps->maps = new_maps;
      ctx->capacity = new_cap;
    }

    char *path_copy = strdup(info->dlpi_name);
    if (!path_copy) {
      LOGE("Failed to duplicate path for %s", info->dlpi_name);

      return 0;
    }

    dev_t dev = 0;
    ino_t ino = 0;
    stat_dl_path(info->dlpi_name, &dev, &ino);

    maps->maps[maps->length++] = (struct map_entry){
      .start = (uintptr_t)info->dlpi_addr + phdr->p_vaddr,
      .end = (uintptr_t)info->dlpi_addr + phdr->p_vaddr + phdr->p_memsz,
      .offset = 0,
      .dev = dev,
      .inode = ino,
      .perms = PROT_READ,
      .is_private = true,
      .path = path_copy
    };

    break;
  }

  return 0;
}

struct dl_v4_register_ctx {
  dev_t dev;
  ino_t ino;
  const char *symbol;
  void *fn;
  void **backup;
  uint32_t group_id;
  size_t matched;
};

static void register_v4_match(struct dl_v4_register_ctx *ctx, const char *lib_path, uintptr_t lib_start) {
  char *lib_path_copy = strdup(lib_path);
  if (!lib_path_copy) {
    LOGE("Failed to duplicate library path for hook %s", ctx->symbol);
    return;
  }

  if (!plti_add_manual_lib(&plti_ctx, lib_path_copy, lib_start)) {
    LOGE("Failed to add manual library for hook %s: %s", ctx->symbol, lib_path_copy);
    free(lib_path_copy);
    return;
  }

  char *symbol_copy = strdup(ctx->symbol);
  if (!symbol_copy) {
    LOGE("Failed to duplicate symbol name for hook %s in %s", ctx->symbol, lib_path_copy);
    free(lib_path_copy);
    return;
  }

  if (!plt_hook_list_add(lib_path_copy, symbol_copy, ctx->fn, ctx->backup, ctx->group_id)) {
    LOGE("Failed to add plt_hook entry for %s in %s", ctx->symbol, lib_path_copy);
    free(lib_path_copy);
    free(symbol_copy);
    return;
  }

  ctx->matched++;
}

static int register_v4_dl_cb(struct dl_phdr_info *info, size_t size, void *data) {
  (void) size;

  struct dl_v4_register_ctx *ctx = (struct dl_v4_register_ctx *)data;
  if (!info->dlpi_name || info->dlpi_name[0] == '\0') return 0;

  for (ElfW(Half) i = 0; i < info->dlpi_phnum; i++) {
    const ElfW(Phdr) *phdr = &info->dlpi_phdr[i];
    if (phdr->p_type != PT_LOAD || phdr->p_offset != 0 || !(phdr->p_flags & PF_R)) continue;

    dev_t dev = 0;
    ino_t ino = 0;
    if (stat_dl_path(info->dlpi_name, &dev, &ino) && dev == ctx->dev && ino == ctx->ino) {
      register_v4_match(ctx, info->dlpi_name, (uintptr_t)info->dlpi_addr + phdr->p_vaddr);
    }

    break;
  }

  return 0;
}

static struct maps_info *get_loaded_libraries(void) {
  struct maps_info *maps = calloc(1, sizeof(struct maps_info));
  if (!maps) return NULL;

  struct dl_collect_ctx dl_ctx = { .maps = maps, .capacity = 0 };

  /* INFO: 1.: Libraries loaded by system linker */
  dl_iterate_phdr(collect_dl_libs, &dl_ctx);

  /* INFO: 2.: ReZygisk itself (loaded via RCSOLoader) */
  if (start_addr && block_size > 0 && self_dev) {
    if (maps->length >= dl_ctx.capacity) {
      size_t new_cap = dl_ctx.capacity ? dl_ctx.capacity * 2 : 16;
      struct map_entry *new_maps = realloc(maps->maps, new_cap * sizeof(struct map_entry));
      if (!new_maps) {
        LOGE("Failed to reallocate memory for maps");

        free_maps(maps);

        return NULL;
      }
      maps->maps = new_maps;
      dl_ctx.capacity = new_cap;
    }

    char *self_path = strdup("/data/adb/modules/rezygisk/lib" LP_SELECT("", "64") "/libzygisk.so");
    if (!self_path) {
      LOGE("Failed to duplicate path for ReZygisk");

      free_maps(maps);

      return NULL;
    }

    maps->maps[maps->length++] = (struct map_entry) {
      .start = (uintptr_t)start_addr,
      .end = (uintptr_t)start_addr + block_size,
      .offset = 0,
      .dev = self_dev,
      .inode = self_ino,
      .perms = PROT_READ,
      .is_private = true,
      .path = self_path
    };
  }

  /* INFO: 3.: Zygisk modules loaded via CSOLoader */
  for (size_t i = 0; i < zygisk_module_length; i++) {
    struct rezygisk_module *map = &zygisk_modules[i];
    if (!map->lib.lib_path || !map->lib.img || !map->lib.img->base) continue;

    if (maps->length >= dl_ctx.capacity) {
      size_t new_cap = dl_ctx.capacity ? dl_ctx.capacity * 2 : 16;
      struct map_entry *new_maps = realloc(maps->maps, new_cap * sizeof(struct map_entry));
      if (!new_maps) {
        LOGE("Failed to reallocate memory for maps");

        continue;
      }
      maps->maps = new_maps;
      dl_ctx.capacity = new_cap;
    }

    char *mod_path = strdup(map->lib.lib_path);
    if (!mod_path) {
      LOGE("Failed to duplicate path for module %s", map->lib.lib_path);

      continue;
    }

    maps->maps[maps->length++] = (struct map_entry) {
      .start = (uintptr_t)map->lib.img->base,
      .end = (uintptr_t)map->lib.img->base + map->lib.img->size,
      .offset = 0,
      .dev = map->dev,
      .inode = map->ino,
      .perms = PROT_READ,
      .is_private = true,
      .path = mod_path
    };
  }

  if (maps->length == 0) {
    LOGE("Failed to find any loaded library");

    free_maps(maps);

    return NULL;
  }

  return maps;
}

static void *nativePreFork_orig = NULL;
static jmethodID system_gc_mid = NULL;
static bool zygote_heap_dirty = false;

typedef jlong (*nativePreFork_fn)(JNIEnv *, jclass);

static jlong nativePreFork_hook(JNIEnv *env, jclass clazz) {
  if (zygote_heap_dirty) {
    zygote_heap_dirty = false;
    if (system_gc_mid) {
      jclass sys_cls = (*env)->FindClass(env, "java/lang/System");
      if (sys_cls) {
        (*env)->CallStaticVoidMethod(env, sys_cls, system_gc_mid);
        (*env)->DeleteLocalRef(env, sys_cls);
      }
      if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    }
  }

  return ((nativePreFork_fn)nativePreFork_orig)(env, clazz);
}

static void hook_zygote_prefork(JNIEnv *env) {
  jclass sys_cls = (*env)->FindClass(env, "java/lang/System");
  if (!sys_cls) {
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    return;
  }
  jmethodID gc_mid = (*env)->GetStaticMethodID(env, sys_cls, "gc", "()V");
  (*env)->DeleteLocalRef(env, sys_cls);
  if (!gc_mid) {
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    return;
  }

  system_gc_mid = gc_mid;

  JNINativeMethod method = { "nativePreFork", "()J", (void *)&nativePreFork_hook };
  hook_jni_methods_internal(env, "dalvik/system/ZygoteHooks", &method, 1, true);
  if (!method.fnPtr) {
    system_gc_mid = NULL;
    return;
  }

  nativePreFork_orig = method.fnPtr;
}

static void initialize_jni_hook(void) {
  if (can_hook_jni) return;

  jint (*get_created_java_vms)(JavaVM **, jsize, jsize *) = (jint (*)(JavaVM **, jsize, jsize *))dlsym(RTLD_DEFAULT, "JNI_GetCreatedJavaVMs");
  if (!get_created_java_vms) {
    struct maps_info *maps = get_loaded_libraries();
    if (!maps) {
      LOGE("Failed to get loaded libraries for plt_hook_register_v4");

      return;
    }

    for (size_t i = 0; i < maps->length; i++) {
      struct map_entry *map = &maps->maps[i];
      if (!map->path || !strstr(map->path, "/libnativehelper.so")) continue;

      /* TODO: Add RTLD_NOLOAD? */
      void *handle = dlopen(map->path, RTLD_LAZY);
      if (!handle) {
        LOGE("Failed to dlopen %s: %s", map->path, dlerror());

        break;
      }

      get_created_java_vms = (jint (*)(JavaVM **, jsize, jsize *))dlsym(handle, "JNI_GetCreatedJavaVMs");
      dlclose(handle);

      break;
    }

    free_maps(maps);

    if (!get_created_java_vms) {
      LOGE("Failed to find JNI_GetCreatedJavaVMs");

      return;
    }
  }

  JavaVM *vm = NULL;
  jsize num = 0;
  jint res = get_created_java_vms(&vm, 1, &num);
  if (res != JNI_OK || !vm) return;

  JNIEnv *env = NULL;
  res = (*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6);
  if (res != JNI_OK || !env) return;

  jclass classMember = (*env)->FindClass(env, "java/lang/reflect/Member");
  if (classMember) member_getModifiers = (*env)->GetMethodID(env, classMember, "getModifiers", "()I");
  if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);

  jclass classModifier = (*env)->FindClass(env, "java/lang/reflect/Modifier");
  if (classModifier) {
    jfieldID fieldId = (*env)->GetStaticFieldID(env, classModifier, "NATIVE", "I");
    if (fieldId) MODIFIER_NATIVE = (*env)->GetStaticIntField(env, classModifier, fieldId);
  }
  if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);

  if (classMember) (*env)->DeleteLocalRef(env, classMember);
  if (classModifier) (*env)->DeleteLocalRef(env, classModifier);

  if (!member_getModifiers || MODIFIER_NATIVE == 0) return;

  if (!amethod_init(env)) {
    LOGE("failed to init amethod");

    return;
  }

  if (!hooked_fork || !old_fork) {
    LOGE("fork PLT hook unavailable, skipping JNI hook init");

    return;
  }

  can_hook_jni = true;
  do_hook_zygote(env);
  hook_zygote_prefork(env);

  /* INFO: ART leaks through libc strings from ReZygisk. We immediately
             clear them here. */
  registers_clear();
}

/* INFO: Module registration and API functions */
static void api_plt_hook_register(const char *regex, const char *symbol, void *fn, void **backup) {
  if (!g_ctx || !regex || !symbol || !fn) return;

  regex_t re;
  if (regcomp(&re, regex, REG_EXTENDED | REG_NOSUB) != 0) return;

  char *sym_copy = strdup(symbol);
  if (!sym_copy) {
    regfree(&re);
    return;
  }

  pthread_mutex_lock(&g_ctx->hook_info_lock);

  if (g_ctx->register_info_count >= MAX_REGISTER_INFO) {
    pthread_mutex_unlock(&g_ctx->hook_info_lock);
    regfree(&re);
    free(sym_copy);
    return;
  }

  g_ctx->register_info[g_ctx->register_info_count].regex = re;
  g_ctx->register_info[g_ctx->register_info_count].symbol = sym_copy;
  g_ctx->register_info[g_ctx->register_info_count].callback = fn;
  g_ctx->register_info[g_ctx->register_info_count].backup = backup;
  g_ctx->register_info_count++;

  pthread_mutex_unlock(&g_ctx->hook_info_lock);
}

static void api_plt_hook_exclude(const char *regex, const char *symbol) {
  if (!g_ctx || !regex) return;

  regex_t re;
  if (regcomp(&re, regex, REG_EXTENDED | REG_NOSUB) != 0) return;

  char *sym_copy = symbol ? strdup(symbol) : NULL;
  if (symbol && !sym_copy) {
    regfree(&re);
    return;
  }

  pthread_mutex_lock(&g_ctx->hook_info_lock);

  if (g_ctx->ignore_info_count >= MAX_IGNORE_INFO) {
    pthread_mutex_unlock(&g_ctx->hook_info_lock);
    regfree(&re);
    free(sym_copy);
    return;
  }

  g_ctx->ignore_info[g_ctx->ignore_info_count].regex = re;
  g_ctx->ignore_info[g_ctx->ignore_info_count].symbol = sym_copy;
  g_ctx->ignore_info_count++;

  pthread_mutex_unlock(&g_ctx->hook_info_lock);
}

static bool api_plt_hook_commit(void) {
  if (!g_ctx) return false;

  pthread_mutex_lock(&g_ctx->hook_info_lock);

  if (g_ctx->register_info_count == 0) {
    pthread_mutex_unlock(&g_ctx->hook_info_lock);

    return false;
  }

  struct maps_info *map_infos = get_loaded_libraries();
  if (!map_infos) {
    LOGE("Failed to scan maps for self");

    pthread_mutex_unlock(&g_ctx->hook_info_lock);

    return false;
  }

  bool reg_matched[MAX_REGISTER_INFO] = { false };
  bool reg_hooked[MAX_REGISTER_INFO] = { false };
  bool any_failed = false;
  for (size_t i = 0; i < map_infos->length; i++) {
    struct map_entry *map = &map_infos->maps[i];
    if (!map->path || map->offset != 0 || !map->is_private || !(map->perms & PROT_READ)) continue;
    if (map->end <= map->start || (size_t)(map->end - map->start) < sizeof(ElfW(Ehdr)) ||
        memcmp((const void *)map->start, ELFMAG, SELFMAG) != 0) continue;

    for (size_t r = 0; r < g_ctx->register_info_count; r++) {
      struct register_info *reg = &g_ctx->register_info[r];
      if (regexec(&reg->regex, map->path, 0, NULL, 0) != 0) continue;

      bool ignored = false;
      for (size_t ig = 0; ig < g_ctx->ignore_info_count; ig++) {
        struct ignore_info *ign = &g_ctx->ignore_info[ig];
        if (regexec(&ign->regex, map->path, 0, NULL, 0) != 0) continue;
        if (ign->symbol && strcmp(ign->symbol, reg->symbol) != 0) continue;

        ignored = true;

        break;
      }

      if (!ignored) {
        reg_matched[r] = true;
        if (!plti_add_manual_lib(&plti_ctx, map->path, map->start)) {
          LOGE("Failed to register manual lib %s for PLT hook %s", map->path, reg->symbol);
          any_failed = true;
        } else if (plti_add_hook(&plti_ctx, map->path, reg->symbol, reg->callback, reg->backup)) {
          reg_hooked[r] = true;
        } else {
          LOGD("PLT hook %s not registered in %s", reg->symbol, map->path);
        }
      }
    }
  }

  for (size_t r = 0; r < g_ctx->register_info_count; r++) {
    if (reg_matched[r] && !reg_hooked[r]) {
      LOGE("Failed to register PLT hook for %s in any matched library", g_ctx->register_info[r].symbol);
      any_failed = true;
    }
  }

  free_maps(map_infos);

  /* INFO: Clear register_info and ignore_info */
  for (size_t i = 0; i < g_ctx->register_info_count; i++) {
    regfree(&g_ctx->register_info[i].regex);
    free(g_ctx->register_info[i].symbol);
  }
  g_ctx->register_info_count = 0;

  for (size_t i = 0; i < g_ctx->ignore_info_count; i++) {
    regfree(&g_ctx->ignore_info[i].regex);
    free(g_ctx->ignore_info[i].symbol);
  }
  g_ctx->ignore_info_count = 0;

  pthread_mutex_unlock(&g_ctx->hook_info_lock);

  return !any_failed;
}

static uint32_t next_v4_group_id = 1;

static void api_plt_hook_register_v4(dev_t dev, ino_t inode, const char *symbol, void *fn, void **backup) {
  if (!g_ctx || !symbol || !fn || (dev == 0 && inode == 0)) return;

  pthread_mutex_lock(&g_ctx->hook_info_lock);

  uint32_t group_id = next_v4_group_id++;
  struct dl_v4_register_ctx ctx = {
    .dev = dev,
    .ino = inode,
    .symbol = symbol,
    .fn = fn,
    .backup = backup,
    .group_id = group_id,
    .matched = 0
  };

  if (start_addr && block_size > 0 && self_dev && self_dev == dev && self_ino == inode) {
    register_v4_match(&ctx, "/data/adb/modules/rezygisk/lib" LP_SELECT("", "64") "/libzygisk.so", (uintptr_t)start_addr);
  }

  for (size_t i = 0; i < zygisk_module_length; i++) {
    struct rezygisk_module *m = &zygisk_modules[i];
    if (!m->lib.lib_path || !m->lib.img || !m->lib.img->base) continue;
    if (m->dev == dev && m->ino == inode) {
      register_v4_match(&ctx, m->lib.lib_path, (uintptr_t)m->lib.img->base);
    }
  }

  dl_iterate_phdr(register_v4_dl_cb, &ctx);

  if (ctx.matched == 0) {
    LOGE("Failed to find library with dev %zu and inode %zu for hook %s", (size_t)dev, (size_t)inode, symbol);
  }

  pthread_mutex_unlock(&g_ctx->hook_info_lock);
}

static void api_exempt_fd(int fd) {
  if (!g_ctx) return;

  if (FLAG_GET(g_ctx, POST_SPECIALIZE) || FLAG_GET(g_ctx, SKIP_FD_SANITIZATION)) return;
  if (!FLAG_GET(g_ctx, APP_FORK_AND_SPECIALIZE)) return;
  if (g_ctx->exempted_fds_count >= MAX_EXEMPTED_FDS) return;

  g_ctx->exempted_fds[g_ctx->exempted_fds_count++] = fd;

  return;
}

static bool api_plt_hook_commit_v4(void) {
  if (!g_ctx) return false;

  pthread_mutex_lock(&g_ctx->hook_info_lock);

  bool any_failed = false;
  size_t i = 0;
  while (i < plt_hook_list_count) {
    uint32_t gid = plt_hook_list[i].group_id;
    bool group_ok = false;

    size_t j = i;
    while (j < plt_hook_list_count && plt_hook_list[j].group_id == gid) {
      struct plt_hook_entry *entry = &plt_hook_list[j];
      if (plti_add_hook(&plti_ctx, entry->lib_path, entry->symbol, entry->new_func, entry->backup)) {
        group_ok = true;
      } else {
        LOGD("plt_hook \"%s\" not registered in %s", entry->symbol, entry->lib_path);
      }
      j++;
    }

    if (!group_ok) {
      LOGE("Failed to register plt_hook \"%s\" with PLTI", plt_hook_list[i].symbol);

      any_failed = true;
    }

    i = j;
  }

  if (plt_hook_list) {
    for (size_t k = 0; k < plt_hook_list_count; k++) {
      free((void *)plt_hook_list[k].lib_path);
      free((void *)plt_hook_list[k].symbol);
    }

    free(plt_hook_list);
    plt_hook_list = NULL;
    plt_hook_list_count = 0;
  }

  pthread_mutex_unlock(&g_ctx->hook_info_lock);

  return !any_failed;
}

/* INFO: Avoid common mistakes of not utilizing implementation member (impl) when calling
           any Zygisk API functions by logging that error. */
#define RZID_MAGIC ('R' + 'Z' + 'I' + 'D')
#define ENCODE_ID(id) ((void *)((size_t)(id) + RZID_MAGIC))
#define DECODE_ID(ptr) ((size_t)(ptr) - RZID_MAGIC)

static int api_connect_companion(void *id) {
  if (!g_ctx) return -1;

  if ((size_t)id < RZID_MAGIC || (size_t)id >= RZID_MAGIC + zygisk_module_length) {
    LOGE("Invalid (encoded) module id %zu", (size_t)id);

    return -1;
  }

  return rezygiskd_connect_companion(zygisk_modules[DECODE_ID(id)].daemon_id);
}

static void api_set_option(void *id, enum rezygisk_options opt) {
  if (!g_ctx) return;

  if ((size_t)id < RZID_MAGIC || (size_t)id >= RZID_MAGIC + zygisk_module_length) {
    LOGE("Invalid (encoded) module id %zu", (size_t)id);

    return;
  }

  switch (opt) {
    case FORCE_DENYLIST_UNMOUNT: {
      FLAG_SET(g_ctx, DO_REVERT_UNMOUNT);

      break;
    }
    case DLCLOSE_MODULE_LIBRARY: {
      struct rezygisk_module *m_lib = &zygisk_modules[DECODE_ID(id)];
      m_lib->unload = true;

      break;
    }
  }
}

static int api_get_module_dir(void *id) {
  if (!g_ctx) return -1;

  if ((size_t)id < RZID_MAGIC || (size_t)id >= RZID_MAGIC + zygisk_module_length) {
    LOGE("Invalid (encoded) module id %zu", (size_t)id);

    return -1;
  }

  return rezygiskd_get_module_dir(zygisk_modules[DECODE_ID(id)].daemon_id);
}

static uint32_t api_get_flags(void) {
  if (!g_ctx) return 0;

  return (g_ctx->info_flags & ~PRIVATE_MASK);
}

bool rezygisk_module_register(struct rezygisk_api *api, struct rezygisk_abi const *target_module) {
  if (!g_ctx || !api || !target_module ||
      target_module->api_version < 1 || target_module->api_version > REZYGISK_API_VERSION)
    return false;

  if ((size_t)api->impl < RZID_MAGIC || (size_t)api->impl >= RZID_MAGIC + zygisk_module_length) {
    LOGE("Invalid (encoded) module id %zu", (size_t)api->impl);

    return false;
  }

  LOGD("Registering module with API version %ld", target_module->api_version);

  struct rezygisk_module *m = &zygisk_modules[DECODE_ID(api->impl)];
  m->abi = *target_module;
  m->api = *api;

  api->hook_jni_native_methods = hook_jni_methods;
  if (target_module->api_version >= 4) {
    api->plt_hook_register_v4 = api_plt_hook_register_v4;
    api->exempt_fd = api_exempt_fd;
    api->plt_hook_commit = api_plt_hook_commit_v4;
  } else {
    api->plt_hook_register = api_plt_hook_register;
    api->plt_hook_exclude = api_plt_hook_exclude;
    api->plt_hook_commit = api_plt_hook_commit;
  }

  api->connect_companion = api_connect_companion;
  api->set_option = api_set_option;

  if (target_module->api_version >= 2) {
    api->get_module_dir = api_get_module_dir;
    api->get_flags = api_get_flags;
  }

  return true;
}

/* INFO: Signal mask helper */
static int sigmask(int how, int signum) {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, signum);

  return sigprocmask(how, &set, NULL);
}

static bool load_modules_only(void);

static void rz_fork_pre(struct zygisk_context *ctx) {
  /* INFO: Do our own fork before loading any 3rd party code.
              First block SIGCHLD, unblock after original fork is done.
  */
  sigmask(SIG_BLOCK, SIGCHLD);
  ctx->pid = new_fork();
  ctx->forked = true;
  if (ctx->pid != 0 || FLAG_GET(ctx, SKIP_FD_SANITIZATION)) return;

  /* INFO: Record all open fds */
  DIR *dir = opendir("/proc/self/fd");
  if (!dir) {
    PLOGE("Failed to open /proc/self/fd");
    FLAG_SET(ctx, SKIP_FD_SANITIZATION);

    return;
  }

  int dfd = dirfd(dir);
  struct dirent *entry;
  while ((entry = readdir(dir))) {
    int fd = parse_int(entry->d_name);
    if (fd < 0 || fd == dfd || fd >= MAX_FD_SIZE) continue;

    FD_ALLOWED_SET(ctx, fd);
  }

  closedir(dir);
}

static void mark_fds_allowed(struct zygisk_context *ctx, JNIEnv *env, jintArray fdsArray) {
  if (!fdsArray) return;

  jint *arr = (*env)->GetIntArrayElements(env, fdsArray, NULL);
  if (!arr) {
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    return;
  }

  jint len = (*env)->GetArrayLength(env, fdsArray);

  for (jint i = 0; i < len; ++i) {
    int fd = arr[i];
    if (fd >= 0 && fd < MAX_FD_SIZE) FD_ALLOWED_SET(ctx, fd);
  }

  (*env)->ReleaseIntArrayElements(env, fdsArray, arr, JNI_ABORT);
}

static void rz_sanitize_fds(struct zygisk_context *ctx) {
  if (FLAG_GET(ctx, SKIP_FD_SANITIZATION)) return;

  for (size_t i = 0; i < ctx->exempted_fds_count; i++) {
    int fd = ctx->exempted_fds[i];
    if (fd >= 0 && fd < MAX_FD_SIZE) FD_ALLOWED_SET(ctx, fd);
  }

  if (FLAG_GET(ctx, APP_FORK_AND_SPECIALIZE) && ctx->args.app->fds_to_ignore) {
    jintArray fdsToIgnore = *ctx->args.app->fds_to_ignore;
    mark_fds_allowed(ctx, ctx->env, fdsToIgnore);

    if (ctx->exempted_fds_count > 0) {
      jint len = fdsToIgnore ? (*ctx->env)->GetArrayLength(ctx->env, fdsToIgnore) : 0;
      jintArray newArray = (*ctx->env)->NewIntArray(ctx->env, (jsize)(len + ctx->exempted_fds_count));
      if (newArray) {
        bool copied = true;
        if (fdsToIgnore && len > 0) {
          jint *arr = (*ctx->env)->GetIntArrayElements(ctx->env, fdsToIgnore, NULL);
          if (arr) {
            (*ctx->env)->SetIntArrayRegion(ctx->env, newArray, 0, len, arr);
            (*ctx->env)->ReleaseIntArrayElements(ctx->env, fdsToIgnore, arr, JNI_ABORT);
          } else {
            if ((*ctx->env)->ExceptionCheck(ctx->env)) (*ctx->env)->ExceptionClear(ctx->env);
            copied = false;
          }
        }

        if (copied) {
          (*ctx->env)->SetIntArrayRegion(ctx->env, newArray, len, (jsize)ctx->exempted_fds_count, ctx->exempted_fds);
          *ctx->args.app->fds_to_ignore = newArray;
          FLAG_SET(ctx, SKIP_FD_SANITIZATION);
        } else {
          (*ctx->env)->DeleteLocalRef(ctx->env, newArray);
        }
      } else if ((*ctx->env)->ExceptionCheck(ctx->env)) {
        (*ctx->env)->ExceptionClear(ctx->env);
      }
    }
  }

  if (ctx->pid != 0) return;

  /* INFO: Close all forbidden fds to prevent crashing */
  DIR *dir = opendir("/proc/self/fd");
  if (!dir) {
    PLOGE("Failed to open /proc/self/fd");

    return;
  }

  int dfd = dirfd(dir);
  struct dirent *entry;
  while ((entry = readdir(dir))) {
    int fd = parse_int(entry->d_name);
    if (fd < 0 || fd >= MAX_FD_SIZE || fd == dfd || FD_ALLOWED_GET(ctx, fd)) continue;

    close(fd);

    LOGW("Closed leaked fd: %d", fd);
  }

  closedir(dir);
}

static void rz_fork_post(struct zygisk_context *ctx __attribute__((unused))) {
  sigmask(SIG_UNBLOCK, SIGCHLD);
  g_ctx = NULL;
}

static bool load_modules_only(void) {
  struct zygisk_modules ms;
  if (!rezygiskd_read_modules(&ms)) {
    LOGE("Failed to read modules from ReZygiskd");

    return false;
  }

  if (ms.modules_count == 0) {
    free_modules(&ms);

    return true;
  }

  zygisk_modules = (struct rezygisk_module *)calloc(ms.modules_count, sizeof(struct rezygisk_module));
  if (!zygisk_modules) {
    LOGE("Failed to allocate memory for modules");

    free_modules(&ms);

    return false;
  }

  zygisk_module_length = 0;
  size_t daemon_idx = 0;
  for (size_t i = 0; i < ms.modules_count; i++) {
    const char *lib_path = ms.modules[i];

    if (!csoloader_load(&zygisk_modules[zygisk_module_length].lib, lib_path)) {
      LOGE("Failed to load module [%s]", lib_path);

      /* INFO: In case a module failed to load, update the list of available modules
           in ReZygiskd to avoid a mismatch between the loaded modules in ReZygisk
           Zygote library and the available modules in ReZygiskd. */
      if (!rezygiskd_remove_module(daemon_idx)) daemon_idx++;

      continue;
    }

    struct stat st;
    if (stat(lib_path, &st) != 0) {
      PLOGE("Failed to stat module [%s]", lib_path);

      csoloader_unload(&zygisk_modules[zygisk_module_length].lib);

      if (!rezygiskd_remove_module(daemon_idx)) daemon_idx++;

      continue;
    }

    zygisk_modules[zygisk_module_length].dev = st.st_dev;
    zygisk_modules[zygisk_module_length].ino = st.st_ino;

    void *entry = csoloader_get_symbol(&zygisk_modules[zygisk_module_length].lib, "zygisk_module_entry");
    if (!entry) {
      LOGE("Failed to find entry point in module [%s]", lib_path);

      csoloader_unload(&zygisk_modules[zygisk_module_length].lib);

      if (!rezygiskd_remove_module(daemon_idx)) daemon_idx++;

      continue;
    }

    zygisk_modules[zygisk_module_length].daemon_id = daemon_idx++;
    zygisk_modules[zygisk_module_length].api.register_module = rezygisk_module_register;
    zygisk_modules[zygisk_module_length].api.impl = ENCODE_ID((void *)zygisk_module_length);
    zygisk_modules[zygisk_module_length].zygisk_module_entry = (void (*)(void *, void *))entry;

    LOGD("Loaded module [%s]. Entry: %p", lib_path, entry);

    zygisk_modules[zygisk_module_length].unload = false;
    zygisk_module_length++;
  }

  free_modules(&ms);

  return true;
}

static void rz_run_modules_pre(struct zygisk_context *ctx) {
  for (size_t i = 0; i < zygisk_module_length; i++) {
    rz_module_call_on_load(&zygisk_modules[i], ctx->env);

    if (FLAG_GET(ctx, APP_SPECIALIZE)) rz_module_call_pre_app_specialize(&zygisk_modules[i], ctx->args.app);
    else if (FLAG_GET(ctx, SERVER_FORK_AND_SPECIALIZE)) rz_module_call_pre_server_specialize(&zygisk_modules[i], ctx->args.server);
  }
}

static void rz_run_modules_post(struct zygisk_context *ctx) {
  FLAG_SET(ctx, POST_SPECIALIZE);

  size_t modules_unloaded = 0;
  for (size_t i = 0; i < zygisk_module_length; i++) {
    struct rezygisk_module *m = &zygisk_modules[i];

    if (FLAG_GET(ctx, APP_SPECIALIZE)) rz_module_call_post_app_specialize(m, ctx->args.app);
    else if (FLAG_GET(ctx, SERVER_FORK_AND_SPECIALIZE)) rz_module_call_post_server_specialize(m, ctx->args.server);

    if (!m->unload) {
      LOGD("Abandoning module library at %p", &m->lib);

      csoloader_abandon(&m->lib);

      continue;
    }

    if (!csoloader_unload(&m->lib)) {
      LOGE("Failed to unload module library");

      continue;
    }

    modules_unloaded++;
  }

  if (zygisk_module_length > 0)
    LOGD("Modules unloaded: %zu/%zu", modules_unloaded, zygisk_module_length);
}

static void rz_app_specialize_pre(struct zygisk_context *ctx) {
  FLAG_SET(ctx, APP_SPECIALIZE);

  /* INFO: Isolated services have different UIDs than the main apps. Because
              numerous root implementations base themselves in the UID of the
              app, we need to ensure that the UID sent to ReZygiskd to search
              is the app's and not the isolated service, or else it will be
              able to bypass DenyList.

           All apps, and isolated processes, of *third-party* applications will
             have their app_data_dir set. The system applications might not have
             one, however it is unlikely they will create an isolated process,
             and even if so, it should not impact in detections, performance or
             any area.
  */
  uid_t uid = *ctx->args.app->uid;
  if (IS_ISOLATED_SERVICE(uid) && ctx->args.app->app_data_dir && *ctx->args.app->app_data_dir) {
    /* INFO: If the app is an isolated service, we use the UID of the
               app's process data directory, which is the UID of the
               app itself, which root implementations actually use.
    */
    const char *data_dir = (*ctx->env)->GetStringUTFChars(ctx->env, *ctx->args.app->app_data_dir, NULL);
    if (data_dir) {
      struct stat st;
      if (stat(data_dir, &st) == 0) {
        uid = st.st_uid;
        LOGD("Isolated service being related to UID %d, app data dir: %s", uid, data_dir);
      } else {
        PLOGE("Failed to stat app data directory [%s]", data_dir);
      }

      (*ctx->env)->ReleaseStringUTFChars(ctx->env, *ctx->args.app->app_data_dir, data_dir);
    } else {
      if ((*ctx->env)->ExceptionCheck(ctx->env)) (*ctx->env)->ExceptionClear(ctx->env);
      LOGE("Failed to get app data directory");
    }
  }

  ctx->info_flags = rezygiskd_get_process_flags(uid, ctx->process);
  /* INFO: To ensure we are really using a clean mount namespace, we use
              the first process it as reference for clean mount namespace,
              before it even does something, so that it will be clean yet
              with expected mounts.

           To avoid duplication, we will bypass this update_mnt_ns if we
             are going to execute it later, as the app will be in the
             denylist.
  */
  if ((ctx->info_flags & PROCESS_IS_FIRST_STARTED) == PROCESS_IS_FIRST_STARTED &&
      (ctx->info_flags & PROCESS_ON_DENYLIST) == 0 &&
      (ctx->info_flags & PROCESS_IS_MANAGER) == 0
  ) {
    update_mnt_ns(Clean, true);
  }

  if ((ctx->info_flags & PROCESS_IS_MANAGER) == PROCESS_IS_MANAGER) {
    LOGD("Manager process detected. Notifying that Zygisk has been enabled.");


    /* INFO: This environment variable is related to Magisk Zygisk/Manager. It
               it used by Magisk's Zygisk to communicate to Magisk Manager whether
               Zygisk is working or not, allowing Zygisk modules to both work properly
               and for the manager to mark Zygisk as enabled.

             However, to enhance capabilities of root managers, it is also set for
               any other supported manager, so that, if they wish, they can recognize
               if Zygisk is enabled.
    */
    setenv("ZYGISK_ENABLED", "1", 1);
  }

  /* INFO: Modules only have two "start off" points from Zygisk, preSpecialize and
             postSpecialize. In preSpecialize, the process still has privileged
             permissions, and therefore can execute mount/umount/setns functions.
             If we update the mount namespace AFTER executing them, any mounts made
             will be lost, and the process will not have access to them anymore.

           In postSpecialize, while still could have its mounts modified with the
             assistance of a Zygisk companion, it will already have the mount
             namespace switched by then, so there won't be issues.

           Knowing this, we update the mns before execution, so that they can still
             make changes to mounts in DenyListed processes without being reverted.
  */
  bool in_denylist = (ctx->info_flags & PROCESS_ON_DENYLIST) == PROCESS_ON_DENYLIST;
  if (in_denylist) {
    FLAG_SET(ctx, DO_REVERT_UNMOUNT);
    update_mnt_ns(Clean, false);
  }

  /* INFO: Executed after setns to ensure a module can update the mounts of an
              application without worrying about it being overwritten by setns.
  */
  rz_run_modules_pre(ctx);

  /* INFO: The modules may request that although the process is NOT in
              the DenyList, it has its mount namespace switched to the clean
              one.

              So to ensure this behavior happens, we must also check after the
              modules are loaded and executed, so that the modules can have
              the chance to request it.
  */
  if (!in_denylist && FLAG_GET(ctx, DO_REVERT_UNMOUNT))
    update_mnt_ns(Clean, false);
}

static void rz_app_specialize_post(struct zygisk_context *ctx) {
  rz_run_modules_post(ctx);

  /* INFO: Allow the process name string to be released */
  if (ctx->process && ctx->process_jstr) {
    (*ctx->env)->ReleaseStringUTFChars(ctx->env, ctx->process_jstr, ctx->process);
    ctx->process = NULL;
    ctx->process_jstr = NULL;
  }
  g_ctx = NULL;
}

static void rz_nativeSpecializeAppProcess_pre(struct zygisk_context *ctx) {
  if (ctx->args.app->nice_name && *ctx->args.app->nice_name) {
    ctx->process_jstr = *ctx->args.app->nice_name;
    ctx->process = (*ctx->env)->GetStringUTFChars(ctx->env, ctx->process_jstr, NULL);
    if (!ctx->process && (*ctx->env)->ExceptionCheck(ctx->env)) {
      (*ctx->env)->ExceptionClear(ctx->env);
    }
  }
  LOGV("pre specialize [%s]", ctx->process ? ctx->process : "(null)");

  FLAG_SET(ctx, SKIP_FD_SANITIZATION);
  rz_app_specialize_pre(ctx);
}

static void rz_nativeSpecializeAppProcess_post(struct zygisk_context *ctx) {
  LOGV("post specialize [%s]", ctx->process ? ctx->process : "(null)");
  rz_app_specialize_post(ctx);
}

static void rz_nativeForkSystemServer_pre(struct zygisk_context *ctx) {
  LOGV("pre forkSystemServer");
  FLAG_SET(ctx, SERVER_FORK_AND_SPECIALIZE);

  rz_fork_pre(ctx);
  if (!is_zygote_child(ctx)) return;

  rz_run_modules_pre(ctx);

  rz_sanitize_fds(ctx);
}

static void rz_nativeForkSystemServer_post(struct zygisk_context *ctx) {
  if (ctx->pid == 0) {
    LOGV("post forkSystemServer");

    rz_run_modules_post(ctx);
  }

  rz_fork_post(ctx);
}

static void rz_nativeForkAndSpecialize_pre(struct zygisk_context *ctx) {
  if (ctx->args.app->nice_name && *ctx->args.app->nice_name) {
    ctx->process_jstr = *ctx->args.app->nice_name;
    ctx->process = (*ctx->env)->GetStringUTFChars(ctx->env, ctx->process_jstr, NULL);
    if (!ctx->process && (*ctx->env)->ExceptionCheck(ctx->env)) {
      (*ctx->env)->ExceptionClear(ctx->env);
    }
  }
  LOGV("pre forkAndSpecialize [%s]", ctx->process ? ctx->process : "(null)");
  FLAG_SET(ctx, APP_FORK_AND_SPECIALIZE);

  rz_fork_pre(ctx);
  if (!is_zygote_child(ctx)) {
    if (ctx->args.app && ctx->args.app->uid && *ctx->args.app->uid >= 10000) {
      zygote_heap_dirty = true;
    }
    return;
  }

  rz_app_specialize_pre(ctx);
  rz_sanitize_fds(ctx);
}

static void rz_nativeForkAndSpecialize_post(struct zygisk_context *ctx) {
  if (ctx->pid == 0) {
    LOGV("post forkAndSpecialize [%s]", ctx->process ? ctx->process : "(null)");
    rz_app_specialize_post(ctx);
  } else if (ctx->process && ctx->process_jstr) {
    (*ctx->env)->ReleaseStringUTFChars(ctx->env, ctx->process_jstr, ctx->process);
    ctx->process = NULL;
    ctx->process_jstr = NULL;
  }

  rz_fork_post(ctx);
}

static void rz_init(struct zygisk_context *ctx, JNIEnv *env, void *args) {
  memset(ctx, 0, sizeof(struct zygisk_context));

  ctx->env = env;
  ctx->args.ptr = args;
  ctx->pid = -1;
  pthread_mutex_init(&ctx->hook_info_lock, NULL);

  g_ctx = ctx;
}

static void rz_cleanup(struct zygisk_context *ctx) {
  g_ctx = NULL;

  if (!is_zygote_child(ctx)) {
    pthread_mutex_destroy(&ctx->hook_info_lock);
    return;
  }

  should_unmap_zygisk = art_pages_all_stashed;

  /* INFO: Restore all ART pages that were stashed by ReZygisk before restoring the JNI hooks. */
  sync_art_pages();

  if (jni_hook_list) {
    size_t pagesize = (size_t)getpagesize();

    for (size_t i = 0; i < jni_hook_list_count; i++) {
      if (mremap((void *)jni_hook_list[i].backup, pagesize, pagesize, MREMAP_FIXED | MREMAP_MAYMOVE, (void *)jni_hook_list[i].orig) == MAP_FAILED) {
        PLOGE("Failed to restore stashed ART page");

        should_unmap_zygisk = false;
      }
    }

    free(jni_hook_list);
    jni_hook_list = NULL;
    jni_hook_list_count = 0;
  }

  for (size_t i = 0; i < ctx->register_info_count; i++) {
    regfree(&ctx->register_info[i].regex);
    free(ctx->register_info[i].symbol);
  }
  ctx->register_info_count = 0;

  for (size_t i = 0; i < ctx->ignore_info_count; i++) {
    regfree(&ctx->ignore_info[i].regex);
    free(ctx->ignore_info[i].symbol);
  }
  ctx->ignore_info_count = 0;

  if (plt_hook_list) {
    for (size_t i = 0; i < plt_hook_list_count; i++) {
      free((void *)plt_hook_list[i].lib_path);
      free((void *)plt_hook_list[i].symbol);
    }

    free(plt_hook_list);
    plt_hook_list = NULL;
    plt_hook_list_count = 0;
  }

  /* INFO: Strip out all API function pointers */
  for (size_t i = 0; i < zygisk_module_length; i++) {
    memset(&zygisk_modules[i], 0, sizeof(zygisk_modules[i]));
  }

  atomic_store_explicit(&enable_unloader, true, memory_order_release);
  pthread_mutex_destroy(&ctx->hook_info_lock);
  registers_clear();
}

/* INFO: PLT hook commit helper */

static bool hook_register(const char *lib_name, const char *symbol, bool is_prefix, void *new_func, void **backup) {
  if (!(is_prefix ? plti_add_hook_by_prefix : plti_add_hook)(&plti_ctx, lib_name, symbol, new_func, backup)) {
    LOGE("Failed to register plt_hook \"%s\" with PLTI", symbol);

    return false;
  }

  LOGD("Registered plt_hook for symbol \"%s\" in library \"%s\"", symbol, lib_name);

  return true;
}

static bool hook_unregister(const char *lib_name, const char *symbol, bool is_prefix, void **backup) {
  if (!(is_prefix ? plti_remove_hook_by_prefix : plti_remove_hook)(&plti_ctx, lib_name, symbol, backup)) {
    LOGE("Failed to unregister plt_hook \"%s\" with PLTI", symbol);

    should_unmap_zygisk = false;

    return false;
  }

  LOGD("Unregistered plt_hook for symbol \"%s\" in library \"%s\"", symbol, lib_name);

  return true;
}

#define PLT_HOOK_REGISTER_SYM(LIB, SYM, NAME, IS_PREFIX)                       \
  hook_register(LIB, SYM, IS_PREFIX, (void *)new_##NAME, (void **)&old_##NAME)

#define PLT_HOOK_REGISTER(LIB, SYM, IS_PREFIX)     \
  PLT_HOOK_REGISTER_SYM(LIB, #SYM, SYM, IS_PREFIX)

#define PLT_HOOK_UNREGISTER_SYM(LIB, SYM, NAME, IS_PREFIX)   \
  hook_unregister(LIB, SYM, IS_PREFIX, (void **)&old_##NAME)

#define PLT_HOOK_UNREGISTER(LIB, SYM, IS_PREFIX)     \
  PLT_HOOK_UNREGISTER_SYM(LIB, #SYM, SYM, IS_PREFIX)

void hook_functions(void) {
  plti_init(&plti_ctx);

  plti_add_lib(&plti_ctx, "libandroid_runtime.so");

  hooked_fork = PLT_HOOK_REGISTER("libandroid_runtime.so", fork, false);
  hooked_strdup = PLT_HOOK_REGISTER("libandroid_runtime.so", strdup, false);
  hooked_property_get = PLT_HOOK_REGISTER("libandroid_runtime.so", property_get, false);

  hooked_reopen_or_detach = PLT_HOOK_REGISTER("libandroid_runtime.so", _ZNK18FileDescriptorInfo14ReopenOrDetach, true);
  if (!hooked_reopen_or_detach)
    hooked_reopen_file = PLT_HOOK_REGISTER("libandroid_runtime.so", _ZNK18FileDescriptorInfo10ReopenFile, true);
}

static void hook_unloader(void) {
  if (atomic_flag_test_and_set_explicit(&unloader_hooked, memory_order_acq_rel)) return;

  if (!plti_add_lib(&plti_ctx, "libart.so")) {
    LOGE("Failed to add libart.so to PLTI");
    atomic_flag_clear_explicit(&unloader_hooked, memory_order_release);

    return;
  }

  hooked_setstacksize = PLT_HOOK_REGISTER("libart.so", pthread_attr_setstacksize, false);

  if (hooked_property_get && PLT_HOOK_UNREGISTER("libandroid_runtime.so", property_get, false)) {
    hooked_property_get = false;
  }

  /* INFO: Load modules early on (before system server fork) to spread through all Zygotes */
  if (!load_modules_only()) {
    LOGE("Failed to load modules in hook_unloader");
  }

  LOGD("ReZygisk unloader hooked successfully");
}

static void unhook_functions(void) {
  if (hooked_fork)
    PLT_HOOK_UNREGISTER("libandroid_runtime.so", fork, false);
  if (hooked_strdup)
    PLT_HOOK_UNREGISTER("libandroid_runtime.so", strdup, false);
  if (hooked_property_get)
    PLT_HOOK_UNREGISTER("libandroid_runtime.so", property_get, false);
  if (hooked_reopen_or_detach)
    PLT_HOOK_UNREGISTER("libandroid_runtime.so", _ZNK18FileDescriptorInfo14ReopenOrDetach, true);
  else if (hooked_reopen_file)
    PLT_HOOK_UNREGISTER("libandroid_runtime.so", _ZNK18FileDescriptorInfo10ReopenFile, true);
  if (hooked_setstacksize)
    PLT_HOOK_UNREGISTER("libart.so", pthread_attr_setstacksize, false);
}
