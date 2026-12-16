#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/xattr.h>

#include <linux/limits.h>
#include <sched.h>
#include <unistd.h>

#include "root_impl/common.h"
#include "root_impl/kernelsu.h"

#include "utils.h"

bool switch_mount_namespace(pid_t pid) {
  char path[PATH_MAX];
  snprintf(path, sizeof(path), "/proc/%d/ns/mnt", pid);

  int nsfd = open(path, O_RDONLY | O_CLOEXEC);
  if (nsfd == -1) {
    LOGE("Failed to open nsfd: %s", strerror(errno));

    return false;
  }

  if (setns(nsfd, CLONE_NEWNS) == -1) {
    LOGE("Failed to setns: %s", strerror(errno));

    close(nsfd);

    return false;
  }

  close(nsfd);

  return true;
}

int __system_property_get(const char *, char *);

void get_property(const char *restrict name, char *restrict output) {
  __system_property_get(name, output);
}

static bool write_sockcreate_path(const char *path, const char *context) {
  int fd = open(path, O_WRONLY | O_CLOEXEC);
  if (fd == -1) return false;

  size_t len = strlen(context);
  ssize_t ret;
  do {
    ret = write(fd, context, len);
  } while (ret == -1 && errno == EINTR);

  int saved_errno = errno;
  close(fd);
  errno = saved_errno;

  return ret == (ssize_t)len;
}

void set_socket_create_context(const char *restrict context) {
  if (write_sockcreate_path("/proc/thread-self/attr/sockcreate", context)) return;

  LOGE("Failed to write to sockcreate with %d: %s. Retrying with tid.", errno, strerror(errno));

  char path[PATH_MAX];
  snprintf(path, PATH_MAX, "/proc/self/task/%d/attr/sockcreate", gettid());

  if (!write_sockcreate_path(path, context)) {
    LOGE("Failed to write to tid sockcreate with %d: %s", errno, strerror(errno));
  }
}

static bool get_current_attr(char *restrict output, size_t size) {
  if (size == 0) return false;

  FILE *current = fopen("/proc/self/attr/current", "r");
  if (current == NULL) {
    LOGE("fopen: %s", strerror(errno));

    return false;
  }

  size_t ret = fread(output, 1, size - 1, current);
  if (ferror(current)) {
    LOGE("fread: %s", strerror(errno));

    fclose(current);

    return false;
  }

  output[ret] = '\0';

  fclose(current);

  return true;
}

void unix_datagram_sendto(const char *restrict path, const void *restrict buf, size_t len) {
  char current_attr[PATH_MAX];
  bool has_attr = get_current_attr(current_attr, sizeof(current_attr));
  if (has_attr) {
    set_socket_create_context(current_attr);
  }

  struct sockaddr_un addr = {
    .sun_family = AF_UNIX
  };
  strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);

  int socket_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (socket_fd == -1) {
    LOGE("socket: %s", strerror(errno));

    if (has_attr) set_socket_create_context("u:r:zygote:s0");

    return;
  }

  if (connect(socket_fd, (struct sockaddr *)&addr, sizeof(addr)) == -1) {
    LOGE("connect: %s", strerror(errno));

    close(socket_fd);

    if (has_attr) set_socket_create_context("u:r:zygote:s0");

    return;
  }

  ssize_t sent;
  do {
    sent = send(socket_fd, buf, len, 0);
  } while (sent == -1 && errno == EINTR);
  if (sent == -1) {
    LOGE("send: %s", strerror(errno));
  }

  if (has_attr) set_socket_create_context("u:r:zygote:s0");

  close(socket_fd);
}

int chcon(const char *restrict path, const char *context) {
  return lsetxattr(path, "security.selinux", context, strlen(context) + 1, 0);
}

int unix_listener_from_path(const char *restrict path) {
  if (remove(path) == -1 && errno != ENOENT) {
    LOGE("remove: %s", strerror(errno));

    return -1;
  }

  int socket_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (socket_fd == -1) {
    LOGE("socket: %s", strerror(errno));

    return -1;
  }

  struct sockaddr_un addr = {
    .sun_family = AF_UNIX
  };
  strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);

  if (bind(socket_fd, (struct sockaddr *)&addr, sizeof(struct sockaddr_un)) == -1) {
    LOGE("bind: %s", strerror(errno));

    close(socket_fd);

    return -1;
  }

  if (listen(socket_fd, 2) == -1) {
    LOGE("listen: %s", strerror(errno));

    close(socket_fd);

    return -1;
  }

  if (chcon(path, "u:object_r:zygisk_file:s0") == -1)
    LOGW("chcon (non-fatal): %s", strerror(errno));

  return socket_fd;
}

ssize_t write_fd(int fd, int sendfd) {
  union {
    struct cmsghdr align;
    char buf[CMSG_SPACE(sizeof(int))];
  } cmsgbuf;
  memset(&cmsgbuf, 0, sizeof(cmsgbuf));

  char buf[1] = { 0 };

  struct iovec iov = {
    .iov_base = buf,
    .iov_len = sizeof(buf)
  };

  struct msghdr msg = {
    .msg_iov = &iov,
    .msg_iovlen = 1,
    .msg_control = cmsgbuf.buf,
    .msg_controllen = sizeof(cmsgbuf.buf)
  };

  struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
  cmsg->cmsg_len = CMSG_LEN(sizeof(int));
  cmsg->cmsg_level = SOL_SOCKET;
  cmsg->cmsg_type = SCM_RIGHTS;

  memcpy(CMSG_DATA(cmsg), &sendfd, sizeof(int));

  ssize_t ret;
  do {
    ret = sendmsg(fd, &msg, 0);
  } while (ret == -1 && errno == EINTR);
  if (ret == -1) {
    LOGE("sendmsg: %s", strerror(errno));

    return -1;
  }

  return ret;
}

int read_fd(int fd) {
  union {
    struct cmsghdr align;
    char buf[CMSG_SPACE(sizeof(int))];
  } cmsgbuf;
  memset(&cmsgbuf, 0, sizeof(cmsgbuf));

  char buf[1] = { 0 };
  struct iovec iov = {
    .iov_base = buf,
    .iov_len = sizeof(buf)
  };

  struct msghdr msg = {
    .msg_iov = &iov,
    .msg_iovlen = 1,
    .msg_control = cmsgbuf.buf,
    .msg_controllen = sizeof(cmsgbuf.buf)
  };

  ssize_t ret;
  do {
    ret = recvmsg(fd, &msg, MSG_WAITALL | MSG_CMSG_CLOEXEC);
  } while (ret == -1 && errno == EINTR);
  if (ret == -1) {
    LOGE("recvmsg: %s", strerror(errno));

    return -1;
  }

  struct cmsghdr *cmsg;
  int sendfd = -1;

  for (cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
    if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS || cmsg->cmsg_len < CMSG_LEN(sizeof(int))) continue;

    memcpy(&sendfd, CMSG_DATA(cmsg), sizeof(int));

    break;
  }

  if (sendfd == -1) {
    LOGE("Failed to receive fd: No valid fd found in ancillary data.");

    return -1;
  }

  return sendfd;
}

static ssize_t write_loop(int fd, const void *buf, size_t count) {
  size_t written = 0;
  while (written < count) {
    ssize_t ret;
    do {
      ret = write(fd, (const char *)buf + written, count - written);
    } while (ret == -1 && errno == EINTR);

    if (ret == -1) return -1;
    if (ret == 0) return (ssize_t)written;

    written += (size_t)ret;
  }

  return (ssize_t)written;
}

static ssize_t read_loop(int fd, void *buf, size_t count) {
  size_t read_bytes = 0;
  while (read_bytes < count) {
    ssize_t ret;
    do {
      ret = read(fd, (char *)buf + read_bytes, count - read_bytes);
    } while (ret == -1 && errno == EINTR);

    if (ret == -1) return -1;
    if (ret == 0) return (ssize_t)read_bytes;

    read_bytes += (size_t)ret;
  }

  return (ssize_t)read_bytes;
}

#define write_func(type)                        \
  ssize_t write_## type(int fd, type val) {     \
    return write_loop(fd, &val, sizeof(type));  \
  }

#define read_func(type)                         \
  ssize_t read_## type(int fd, type *val) {     \
    return read_loop(fd, val, sizeof(type));    \
  }

write_func(size_t)
read_func(size_t)

write_func(uint32_t)
read_func(uint32_t)

write_func(uint8_t)
read_func(uint8_t)

ssize_t write_string(int fd, const char *restrict str) {
  size_t str_len = strlen(str);
  ssize_t written_bytes = write_loop(fd, &str_len, sizeof(size_t));
  if (written_bytes != (ssize_t)sizeof(size_t)) {
    LOGE("Failed to write string length: Not all bytes were written (%zd != %zu).", written_bytes, sizeof(size_t));

    return -1;
  }

  written_bytes = write_loop(fd, str, str_len);
  if (written_bytes != (ssize_t)str_len) {
    LOGE("Failed to write string: Not all bytes were written.");

    return -1;
  }

  return written_bytes;
}

ssize_t read_string(int fd, char *restrict buf, size_t buf_size) {
  if (buf_size == 0) return -1;

  size_t str_len = 0;
  ssize_t read_bytes = read_loop(fd, &str_len, sizeof(size_t));
  if (read_bytes != (ssize_t)sizeof(size_t)) {
    LOGE("Failed to read string length: Not all bytes were read (%zd != %zu).", read_bytes, sizeof(size_t));

    return -1;
  }

  if (str_len > buf_size - 1) {
    LOGE("Failed to read string: Buffer is too small (%zu > %zu - 1).", str_len, buf_size);

    return -1;
  }

  read_bytes = read_loop(fd, buf, str_len);
  if (read_bytes != (ssize_t)str_len) {
    LOGE("Failed to read string: Promised bytes doesn't exist (%zd != %zu).", read_bytes, str_len);

    return -1;
  }

  buf[str_len] = '\0';

  return read_bytes;
}

/* INFO: Cannot use restrict here as execv does not have restrict */
bool exec_command(char *restrict buf, size_t len, const char *restrict file, const char *const argv[]) {
  if (len == 0) return false;

  int link[2];
  pid_t pid;

  if (pipe2(link, O_CLOEXEC) == -1) {
    LOGE("pipe2: %s", strerror(errno));

    return false;
  }

  if ((pid = fork()) == -1) {
    LOGE("fork: %s", strerror(errno));

    close(link[0]);
    close(link[1]);

    return false;
  }

  if (pid == 0) {
    dup2(link[1], STDOUT_FILENO);
    if (link[0] != STDOUT_FILENO) close(link[0]);
    if (link[1] != STDOUT_FILENO) close(link[1]);

    /* NOTE: Sonarlint complains about a const qualifier drop here (c:S859),
               but this cast is deliberate and unavoidable.
    */
    execv(file, (char *const *)argv);

    LOGE("execv failed: %s", strerror(errno));
    _exit(1);
  } else {
    close(link[1]);

    size_t total = 0;
    while (total < len - 1) {
      ssize_t nbytes;
      do {
        nbytes = read(link[0], buf + total, (len - 1) - total);
      } while (nbytes == -1 && errno == EINTR);

      if (nbytes <= 0) break;
      total += (size_t)nbytes;
    }

    while (total > 0 && (buf[total - 1] == '\n' || buf[total - 1] == '\r')) {
      total--;
    }
    buf[total] = '\0';

    close(link[0]);

    int status = 0;
    pid_t waited;
    do {
      waited = waitpid(pid, &status, 0);
    } while (waited == -1 && errno == EINTR);

    return waited != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
  }
}

bool check_unix_socket(int fd, bool block) {
  struct pollfd pfd = {
    .fd = fd,
    .events = POLLIN,
    .revents = 0
  };

  int timeout = block ? -1 : 0;
  int ret;
  do {
    ret = poll(&pfd, 1, timeout);
  } while (ret == -1 && errno == EINTR);

  if (ret == -1) {
    LOGE("poll: %s", strerror(errno));

    return false;
  }

  return pfd.revents & ~POLLIN ? false : true;
}

/* INFO: Cannot use restrict here as execv does not have restrict */
bool non_blocking_execv(const char *restrict file, char *const argv[]) {
  pid_t pid = fork();
  if (pid == -1) {
    LOGE("fork: %s", strerror(errno));

    return false;
  }

  if (pid == 0) {
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull != -1) {
      dup2(devnull, STDOUT_FILENO);
      if (devnull != STDOUT_FILENO) close(devnull);
    }

    execv(file, argv);

    _exit(1);
  }

  return true;
}

void stringify_root_impl_name(struct root_impl impl, char *restrict output) {
  switch (impl.impl) {
    case None: {
      strcpy(output, "None");

      break;
    }
    case Multiple: {
      strcpy(output, "Multiple");

      break;
    }
    case KernelSU: {
      if (impl.variant == KOfficial) strcpy(output, "KernelSU");
      else strcpy(output, "KernelSU Next");

      break;
    }
    case APatch: {
      strcpy(output, "APatch");

      break;
    }
    case Magisk: {
      strcpy(output, "Magisk");

      break;
    }
  }
}

struct mountinfo {
  unsigned int id;
  unsigned int parent;
  dev_t device;
  char *root;
  char *target;
  char *vfs_option;
  struct {
      unsigned int shared;
      unsigned int master;
      unsigned int propagate_from;
  } optional;
  char *type;
  char *source;
  char *fs_option;
};

struct mountinfos {
  struct mountinfo *mounts;
  size_t length;
};

static unsigned int parse_opt_uint(const char *s, size_t len, const char *key) {
  size_t key_len = strlen(key);
  if (len < key_len) return 0;

  for (size_t pos = 0; pos + key_len <= len; pos++) {
    if (memcmp(s + pos, key, key_len) == 0) {
      return (unsigned int)atoi(s + pos + key_len);
    }
  }

  return 0;
}

static char *unescape_mountinfo(const char *src, size_t len) {
  char *out = malloc(len + 1);
  if (out == NULL) return NULL;

  size_t w = 0;
  for (size_t r = 0; r < len; r++) {
    if (src[r] == '\\' && r + 3 < len &&
        src[r + 1] >= '0' && src[r + 1] <= '3' &&
        src[r + 2] >= '0' && src[r + 2] <= '7' &&
        src[r + 3] >= '0' && src[r + 3] <= '7') {
      unsigned int val = (unsigned int)((src[r + 1] - '0') * 64 + (src[r + 2] - '0') * 8 + (src[r + 3] - '0'));
      out[w++] = (char)val;
      r += 3;
    } else {
      out[w++] = src[r];
    }
  }
  out[w] = '\0';

  return out;
}

void free_mounts(struct mountinfos *restrict mounts) {
  for (size_t i = 0; i < mounts->length; i++) {
    free(mounts->mounts[i].root);
    free(mounts->mounts[i].target);
    free(mounts->mounts[i].vfs_option);
    free(mounts->mounts[i].type);
    free(mounts->mounts[i].source);
    free(mounts->mounts[i].fs_option);
  }

  free(mounts->mounts);
}

bool parse_mountinfo(const char *restrict pid, struct mountinfos *restrict mounts) {
  char path[PATH_MAX];
  snprintf(path, PATH_MAX, "/proc/%s/mountinfo", pid);

  FILE *mountinfo = fopen(path, "r");
  if (mountinfo == NULL) {
    LOGE("fopen: %s", strerror(errno));

    return false;
  }

  char line[PATH_MAX];
  size_t i = 0;

  mounts->mounts = NULL;
  mounts->length = 0;

  while (fgets(line, sizeof(line), mountinfo) != NULL) {
    int root_start = 0, root_end = -1;
    int target_start = 0, target_end = -1;
    int vfs_option_start = 0, vfs_option_end = -1;
    int type_start = 0, type_end = -1;
    int source_start = 0, source_end = -1;
    int fs_option_start = 0, fs_option_end = -1;
    int optional_start = 0, optional_end = -1;
    unsigned int id, parent, maj, min;
    if (sscanf(line,
      "%u "           /* INFO: id */
      "%u "           /* INFO: parent id */
      "%u:%u "        /* INFO: maj:min */
      "%n%*s%n "      /* INFO: mountroot */
      "%n%*s%n "      /* INFO:target */
      "%n%*s%n"       /* INFO: vfs options (fs-independent) */
      "%n%*[^-]%n - " /* INFO: optional fields */
      "%n%*s%n "      /* INFO: FS type */
      "%n%*s%n "      /* INFO: source */
      "%n%*s%n",      /* INFO: fs options (fs specific) */
      &id, &parent, &maj, &min, &root_start, &root_end, &target_start,
      &target_end, &vfs_option_start, &vfs_option_end,
      &optional_start, &optional_end, &type_start, &type_end,
      &source_start, &source_end, &fs_option_start, &fs_option_end) < 4 ||
      fs_option_end < 0 ||
      root_end <= root_start || target_end <= target_start ||
      vfs_option_end <= vfs_option_start || optional_end < optional_start ||
      type_end <= type_start || source_end <= source_start ||
      fs_option_end < fs_option_start) {
      continue;
    }

    struct mountinfo *tmp_mounts = (struct mountinfo *)realloc(mounts->mounts, (i + 1) * sizeof(struct mountinfo));
    if (!tmp_mounts) {
      LOGE("Failed to allocate memory for mounts->mounts");

      goto cleanup_mount_allocs;
    }
    mounts->mounts = tmp_mounts;

    size_t optional_len = (size_t)(optional_end - optional_start);
    unsigned int shared = parse_opt_uint(line + optional_start, optional_len, "shared:");
    unsigned int master = parse_opt_uint(line + optional_start, optional_len, "master:");
    unsigned int propagate_from = parse_opt_uint(line + optional_start, optional_len, "propagate_from:");

    mounts->mounts[i].id = id;
    mounts->mounts[i].parent = parent;
    mounts->mounts[i].device = (dev_t)(makedev(maj, min));
    mounts->mounts[i].root = unescape_mountinfo(line + root_start, (size_t)(root_end - root_start));
    if (mounts->mounts[i].root == NULL) {
      LOGE("Failed to allocate memory for root");

      goto cleanup_mount_allocs;
    }
    mounts->mounts[i].target = unescape_mountinfo(line + target_start, (size_t)(target_end - target_start));
    if (mounts->mounts[i].target == NULL) {
      LOGE("Failed to allocate memory for target");

      goto cleanup_root;
    }
    mounts->mounts[i].vfs_option = strndup(line + vfs_option_start, (size_t)(vfs_option_end - vfs_option_start));
    if (mounts->mounts[i].vfs_option == NULL) {
      LOGE("Failed to allocate memory for vfs_option");

      goto cleanup_target;
    }
    mounts->mounts[i].optional.shared = shared;
    mounts->mounts[i].optional.master = master;
    mounts->mounts[i].optional.propagate_from = propagate_from;
    mounts->mounts[i].type = strndup(line + type_start, (size_t)(type_end - type_start));
    if (mounts->mounts[i].type == NULL) {
      LOGE("Failed to allocate memory for type");

      goto cleanup_vfs_option;
    }
    mounts->mounts[i].source = unescape_mountinfo(line + source_start, (size_t)(source_end - source_start));
    if (mounts->mounts[i].source == NULL) {
      LOGE("Failed to allocate memory for source");

      goto cleanup_type;
    }
    mounts->mounts[i].fs_option = strndup(line + fs_option_start, (size_t)(fs_option_end - fs_option_start));
    if (mounts->mounts[i].fs_option == NULL) {
      LOGE("Failed to allocate memory for fs_option");

      goto cleanup_source;
    }

    i++;

    continue;

    cleanup_source:
      free(mounts->mounts[i].source);
    cleanup_type:
      free(mounts->mounts[i].type);
    cleanup_vfs_option:
      free(mounts->mounts[i].vfs_option);
    cleanup_target:
      free(mounts->mounts[i].target);
    cleanup_root:
      free(mounts->mounts[i].root);
    cleanup_mount_allocs:
      fclose(mountinfo);

      mounts->length = i;
      free_mounts(mounts);

      return false;
  }

  fclose(mountinfo);

  mounts->length = i;

  return true;
}

bool umount_root(struct root_impl impl) {
  /* INFO: We are already in the target pid mount namespace, so actually,
             when we use self here, we meant its pid.
  */
  struct mountinfos mounts;
  if (!parse_mountinfo("self", &mounts)) {
    LOGE("Failed to parse mountinfo");

    return false;
  }

  const char *source_name = "magisk";
  if (impl.impl == KernelSU) source_name = "KSU";
  else if (impl.impl == APatch) source_name = "APatch";

  LOGI("[%s] Unmounting root", source_name);

  char **targets_to_unmount = NULL;
  size_t num_targets = 0;

  for (size_t i = 0; i < mounts.length; i++) {
    struct mountinfo mount = mounts.mounts[i];

    bool should_unmount = false;
    if (strcmp(mount.source, source_name) == 0 || (impl.impl == Magisk && strcmp(mount.source, "worker") == 0)) should_unmount = true;
    size_t modules_prefix_len = strlen("/data/adb/modules");
    if (strncmp(mount.target, "/data/adb/modules", modules_prefix_len) == 0 &&
        (mount.target[modules_prefix_len] == '\0' || mount.target[modules_prefix_len] == '/')) should_unmount = true;
    if (strncmp(mount.root, "/adb/modules/", strlen("/adb/modules/")) == 0) should_unmount = true;

    if (!should_unmount) continue;

    char **tmp_targets = realloc(targets_to_unmount, (num_targets + 1) * sizeof(char*));
    if (tmp_targets == NULL) {
      LOGE("[%s] Failed to allocate memory for targets_to_unmount", source_name);

      free(targets_to_unmount);

      free_mounts(&mounts);

      return false;
    }
    targets_to_unmount = tmp_targets;

    num_targets++;

    targets_to_unmount[num_targets - 1] = mount.target;
  }

  for (size_t i = num_targets; i > 0; i--) {
    const char *target = targets_to_unmount[i - 1];
    if (umount2(target, MNT_DETACH) == -1) {
      LOGE("[%s] Failed to unmount %s: %s", source_name, target, strerror(errno));

      continue;
    }

    LOGI("[%s] Unmounted %s", source_name, target);
  }

  free(targets_to_unmount);

  free_mounts(&mounts);

  return true;
}

static int clean_namespace_fd = -1;
static int mounted_namespace_fd = -1;

void reset_mns_fds(void) {
  if (clean_namespace_fd != -1) {
    close(clean_namespace_fd);
    clean_namespace_fd = -1;
  }
  if (mounted_namespace_fd != -1) {
    close(mounted_namespace_fd);
    mounted_namespace_fd = -1;
  }
}

int save_mns_fd(int pid, enum MountNamespaceState mns_state, struct root_impl impl) {
  if (mns_state != Clean && mns_state != Mounted) {
    LOGE("Invalid mount namespace state: %d", (int)mns_state);

    return -1;
  }

  if (mns_state == Clean && clean_namespace_fd != -1) return clean_namespace_fd;
  if (mns_state == Mounted && mounted_namespace_fd != -1) return mounted_namespace_fd;

  int sockets[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == -1) {
    LOGE("socketpair: %s", strerror(errno));

    return -1;
  }

  int socket_parent = sockets[0];
  int socket_child = sockets[1];

  pid_t fork_pid = fork();
  if (fork_pid < 0) {
    LOGE("fork: %s", strerror(errno));

    close(socket_parent);
    close(socket_child);

    return -1;
  }

  if (fork_pid == 0) {
    close(socket_parent);

    if (switch_mount_namespace(pid) == false) {
      LOGE("Failed to switch mount namespace");

      if (write_uint8_t(socket_child, 0) == -1)
        LOGE("Failed to write to socket_child: %s", strerror(errno));

      goto finalize_mns_fork;
    }

    if (mns_state == Clean) {
      if (unshare(CLONE_NEWNS) == -1) {
        LOGE("unshare CLONE_NEWNS: %s", strerror(errno));

        if (write_uint8_t(socket_child, 0) == -1)
          LOGE("Failed to write to socket_child: %s", strerror(errno));

        goto finalize_mns_fork;
      }

      /* INFO: Prevent umount2 from propagating back into Zygote or init shared mounts */
      if (mount(NULL, "/", NULL, MS_REC | MS_SLAVE, NULL) == -1) {
        LOGE("mount MS_SLAVE: %s", strerror(errno));

        if (write_uint8_t(socket_child, 0) == -1)
          LOGE("Failed to write to socket_child: %s", strerror(errno));

        goto finalize_mns_fork;
      }

      if (!umount_root(impl)) {
        LOGE("Failed to umount root");

        if (write_uint8_t(socket_child, 0) == -1)
          LOGE("Failed to write to socket_child: %s", strerror(errno));

        goto finalize_mns_fork;
      }
    }

    if (write_uint8_t(socket_child, 1) == -1) {
      LOGE("Failed to write to socket_child: %s", strerror(errno));

      close(socket_child);

      _exit(1);
    }

    uint8_t has_opened = 0;
    if (read_uint8_t(socket_child, &has_opened) == -1)
      LOGE("Failed to read from socket_child: %s", strerror(errno));

    finalize_mns_fork:
      close(socket_child);

      _exit(0);
  }

  close(socket_child);

  int ns_fd = -1;
  pid_t waited = -1;
  uint8_t has_succeeded = 0;
  if (read_uint8_t(socket_parent, &has_succeeded) != (ssize_t)sizeof(uint8_t)) {
    LOGE("Failed to read from socket_parent: %s", strerror(errno));

    goto fail_parent;
  }

  if (!has_succeeded) {
    LOGE("Failed to umount root");

    goto fail_parent;
  }

  char ns_path[PATH_MAX];
  snprintf(ns_path, PATH_MAX, "/proc/%d/ns/mnt", fork_pid);

  ns_fd = open(ns_path, O_RDONLY | O_CLOEXEC);
  if (ns_fd == -1) {
    LOGE("open: %s", strerror(errno));

    goto fail_parent;
  }

  /* INFO: Avoid fd 0 since protocol uses 0 as error sentinel */
  if (ns_fd == 0) {
    int moved = fcntl(ns_fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    if (moved == -1) {
      LOGE("fcntl F_DUPFD_CLOEXEC: %s", strerror(errno));

      goto fail_parent;
    }
    close(ns_fd);
    ns_fd = moved;
  }

  uint8_t opened_signal = 1;
  if (write_uint8_t(socket_parent, opened_signal) != (ssize_t)sizeof(uint8_t)) {
    LOGE("Failed to write to socket_parent: %s", strerror(errno));

    goto fail_parent;
  }

  close(socket_parent);
  socket_parent = -1;

  do {
    waited = waitpid(fork_pid, NULL, 0);
  } while (waited == -1 && errno == EINTR);
  if (waited == -1) {
    LOGE("waitpid: %s", strerror(errno));

    close(ns_fd);

    return -1;
  }

  if (mns_state == Clean) clean_namespace_fd = ns_fd;
  else if (mns_state == Mounted) mounted_namespace_fd = ns_fd;

  return ns_fd;

fail_parent:
  if (ns_fd != -1) close(ns_fd);
  if (socket_parent != -1) close(socket_parent);
  do {
    waited = waitpid(fork_pid, NULL, 0);
  } while (waited == -1 && errno == EINTR);

  return -1;
}
