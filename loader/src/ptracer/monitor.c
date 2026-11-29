#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>

#include <fcntl.h>
#include <sched.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/mount.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/system_properties.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/wait.h>

#ifndef __NR_pidfd_open
  #define __NR_pidfd_open 434
#endif
#ifndef SYS_pidfd_open
  #define SYS_pidfd_open __NR_pidfd_open
#endif

#define ZYGOTE_NEXT_PATH "/system/bin/zygote_next"
#define CLEAN_ZYGOTE_NEXT_TOGGLE "/data/adb/rezygisk_clean_zygote_next"
#define AUTO_DETACH_INIT_TOGGLE "/data/adb/rezygisk_auto_detach_init"

#include "daemon.h"
#include "socket_utils.h"
#include "utils.h"

#include "monitor.h"

#define SOCKET_NAME "init_monitor"

#define STOPPED_WITH(sig, event) (WIFSTOPPED(sigchld_status) && (sigchld_status >> 8 == ((sig) | ((event) << 8))))

static bool update_status(const char *message);
static void maybe_auto_detach_init(void);
static void zygote64_exit_callback(void);
static void zygote32_exit_callback(void);
static void zygote_poll_timer_callback(void);
static void soft_reboot_nudge_callback(void);

const char *monitor_stop_reason = NULL;
static bool zygote_next_cleaned = false;
static pid_t zygote_next_pid = -1;
static int zygote_poll_timer_fd = -1;
static int soft_reboot_nudge_fd = -1;

struct environment_information {
  char *root_impl;
  char **modules;
  uint32_t modules_len;
};

static struct environment_information environment_information64;
static struct environment_information environment_information32;

enum ptracer_tracing_state {
  TRACING,
  STOPPING,
  STOPPED,
  EXITING
};

enum ptracer_tracing_state tracing_state = TRACING;

static bool unmount_root_mounts_in_current_ns(void) {
  FILE *fp = fopen("/proc/self/mountinfo", "r");
  if (!fp) return false;

  char **targets = NULL;
  size_t count = 0;
  char line[PATH_MAX];

  while (fgets(line, sizeof(line), fp) != NULL) {
    int root_s = 0, root_e = 0;
    int tgt_s = 0, tgt_e = 0;
    int fstype_s = 0, fstype_e = 0;
    int src_s = 0, src_e = 0;
    int opt_s = 0, opt_e = 0;
    unsigned int id, parent, maj, min;

    sscanf(line,
      "%u %u %u:%u "
      "%n%*s%n "
      "%n%*s%n "
      "%*s"
      "%*[^-] - "
      "%n%*s%n "
      "%n%*s%n "
      "%n%*s%n",
      &id, &parent, &maj, &min,
      &root_s, &root_e, &tgt_s, &tgt_e,
      &fstype_s, &fstype_e, &src_s, &src_e, &opt_s, &opt_e);

    if (tgt_e <= tgt_s) continue;

    size_t root_len = (root_e > root_s) ? (size_t)(root_e - root_s) : 0;
    size_t tgt_len = (size_t)(tgt_e - tgt_s);
    size_t fstype_len = (fstype_e > fstype_s) ? (size_t)(fstype_e - fstype_s) : 0;
    size_t src_len = (src_e > src_s) ? (size_t)(src_e - src_s) : 0;
    size_t opt_len = (opt_e > opt_s) ? (size_t)(opt_e - opt_s) : 0;

    bool should_unmount = false;
    if (root_len >= 5 && strncmp(line + root_s, "/adb/", 5) == 0) should_unmount = true;
    if (tgt_len >= 17 && strncmp(line + tgt_s, "/data/adb/modules", 17) == 0) should_unmount = true;
    if ((src_len == 3 && strncmp(line + src_s, "KSU", 3) == 0) ||
        (src_len == 6 && strncmp(line + src_s, "magisk", 6) == 0) ||
        (src_len == 6 && strncmp(line + src_s, "APatch", 6) == 0) ||
        (src_len == 6 && strncmp(line + src_s, "worker", 6) == 0)) {
      should_unmount = true;
    }
    if (fstype_len == 7 && strncmp(line + fstype_s, "overlay", 7) == 0 && opt_len > 0) {
      if (memmem(line + opt_s, opt_len, "/data/adb", 9) != NULL ||
          memmem(line + opt_s, opt_len, "/adb/", 5) != NULL) {
        should_unmount = true;
      }
    }

    if (!should_unmount) continue;

    char *tgt = strndup(line + tgt_s, tgt_len);
    if (!tgt) continue;

    char **tmp = realloc(targets, (count + 1) * sizeof(char *));
    if (!tmp) {
      free(tgt);
      continue;
    }
    targets = tmp;
    targets[count++] = tgt;
  }

  fclose(fp);

  for (size_t i = count; i > 0; i--) {
    if (umount2(targets[i - 1], MNT_DETACH) == 0) {
      LOGI("zygote_next: unmounted %s", targets[i - 1]);
    }
    free(targets[i - 1]);
  }
  free(targets);

  return true;
}

static bool clean_zygote_next_mount_ns(pid_t pid) {
  if (access(CLEAN_ZYGOTE_NEXT_TOGGLE, F_OK) != 0) return false;

  char pid_str[16];
  snprintf(pid_str, sizeof(pid_str), "%d", pid);

  struct maps_info *map = parse_maps(pid_str);
  if (!map) {
    LOGW("zygote_next: failed to parse maps for %d", pid);
    return false;
  }

  uintptr_t gadget = find_syscall_gadget(pid, map);
  free_maps(map);
  if (!gadget) {
    LOGW("zygote_next: failed to find syscall gadget for %d", pid);
    return false;
  }

  /* INFO: At PTRACE_EVENT_EXEC the tracee is still inside execve() before
             syscall-exit-stop. Advance past execve's exit-stop so
             remote_syscall() sees the injected syscall's entry/exit stops. */
  if (ptrace(PTRACE_SYSCALL, pid, 0, 0) == -1) {
    PLOGE("zygote_next: PTRACE_SYSCALL past execve for %d", pid);
    return false;
  }

  int st = 0;
  if (!wait_for_ptrace_syscall_stop(pid, &st)) {
    LOGW("zygote_next: failed to reach execve syscall-exit-stop for %d", pid);
    return false;
  }

  struct user_regs_struct regs = { 0 };
  if (!get_regs(pid, &regs)) {
    LOGW("zygote_next: failed to get regs for %d", pid);
    return false;
  }

  long args[1] = { CLONE_NEWNS };
  long ret = remote_syscall(pid, &regs, gadget, SYS_unshare, args, 1);

  if (ret != 0) {
    LOGW("zygote_next: remote unshare(CLONE_NEWNS) failed for %d: %ld", pid, ret);
    return false;
  }

  pid_t helper = fork();
  if (helper == 0) {
    int rc = 1;
    char ns_path[64];
    snprintf(ns_path, sizeof(ns_path), "/proc/%d/ns/mnt", pid);
    int ns_fd = open(ns_path, O_RDONLY);
    if (ns_fd >= 0) {
      if (setns(ns_fd, CLONE_NEWNS) == 0) {
        /* INFO: Make root slave so unmounts never propagate back to init,
                   while still receiving future vold/system mounts. Then lock
                   system/apex subtrees private so late root bind mounts cannot
                   propagate into zygote_next. */
        if (mount(NULL, "/", NULL, MS_REC | MS_SLAVE, NULL) == 0) {
          if (unmount_root_mounts_in_current_ns()) {
            static const char *const priv_paths[] = {
              "/apex", "/system", "/vendor", "/product", "/system_ext",
              "/odm", "/oem", "/system_dlkm", "/vendor_dlkm"
            };
            for (size_t i = 0; i < sizeof(priv_paths) / sizeof(priv_paths[0]); i++) {
              mount(NULL, priv_paths[i], NULL, MS_REC | MS_PRIVATE, NULL);
            }
            rc = 0;
          }
        }
      }
      close(ns_fd);
    }
    _exit(rc);
  } else if (helper > 0) {
    int hstatus = 0;
    while (waitpid(helper, &hstatus, 0) == -1 && errno == EINTR) {}
    if (WIFEXITED(hstatus) && WEXITSTATUS(hstatus) == 0) {
      LOGI("zygote_next: cleaned mount namespace for pid %d", pid);
      return true;
    }
    LOGW("zygote_next: helper failed for pid %d (status=0x%x)", pid, hstatus);
    return false;
  } else {
    LOGW("zygote_next: fork helper failed for %d: %s", pid, strerror(errno));
    return false;
  }
}

struct rezygiskd_status {
  bool supported;
  bool zygote_injected;
  bool daemon_running;
  pid_t daemon_pid;
  int daemon_restart_count;
  pid_t zygote_pid;
  int zygote_pidfd;
  char *daemon_info;
  char *daemon_error_info;
};

struct rezygiskd_status status64 = {
  .supported = false,
  .zygote_injected = false,
  .daemon_running = false,
  .daemon_pid = -1,
  .daemon_restart_count = 0,
  .zygote_pid = -1,
  .zygote_pidfd = -1,
  .daemon_info = NULL,
  .daemon_error_info = NULL
};
struct rezygiskd_status status32 = {
  .supported = false,
  .zygote_injected = false,
  .daemon_running = false,
  .daemon_pid = -1,
  .daemon_restart_count = 0,
  .zygote_pid = -1,
  .zygote_pidfd = -1,
  .daemon_info = NULL,
  .daemon_error_info = NULL
};

int monitor_epoll_fd;
bool monitor_events_running = true;
typedef void (*monitor_event_callback_t)();

bool monitor_events_init() {
  monitor_epoll_fd = epoll_create(1);
  if (monitor_epoll_fd == -1) {
    PLOGE("epoll_create");

    return false;
  }

  return true;
}

bool monitor_events_register_event(monitor_event_callback_t event_cb, int fd, uint32_t events) {
  struct epoll_event ev = {
    .data.ptr = (void *)event_cb,
    .events = events
  };

  if (epoll_ctl(monitor_epoll_fd, EPOLL_CTL_ADD, fd, &ev) == -1) {
    PLOGE("epoll_ctl");

    return false;
  }

  return true;
}

void monitor_events_stop() {
  monitor_events_running = false;
}

void monitor_events_loop() {
  struct epoll_event events[8];
  while (monitor_events_running) {
    int nfds = epoll_wait(monitor_epoll_fd, events, 8, -1);
    if (nfds == -1 && errno != EINTR) {
      PLOGE("epoll_wait");

      monitor_events_running = false;

      break;
    }

    for (int i = 0; i < nfds; i++) {
      monitor_event_callback_t cb = (monitor_event_callback_t)events[i].data.ptr;
      if ((events[i].events & (EPOLLERR | EPOLLHUP)) &&
          cb != zygote64_exit_callback && cb != zygote32_exit_callback) {
        LOGE("Failed event on epoll callback %p: events=0x%x", (void *)cb, events[i].events);

        monitor_events_running = false;

        break;
      }

      cb();

      if (!monitor_events_running) break;
    }
  }

  if (monitor_epoll_fd >= 0) close(monitor_epoll_fd);
  monitor_epoll_fd = -1;
}

static void ensure_zygote_poll_timer(void) {
  if (zygote_poll_timer_fd >= 0) return;

  int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
  if (tfd == -1) {
    PLOGE("timerfd_create for zygote poll fallback");
    return;
  }

  struct itimerspec its = {
    .it_interval = { .tv_sec = 1, .tv_nsec = 0 },
    .it_value = { .tv_sec = 1, .tv_nsec = 0 }
  };
  if (timerfd_settime(tfd, 0, &its, NULL) == -1) {
    PLOGE("timerfd_settime for zygote poll fallback");
    close(tfd);
    return;
  }

  if (!monitor_events_register_event(zygote_poll_timer_callback, tfd, EPOLLIN)) {
    close(tfd);
    return;
  }

  zygote_poll_timer_fd = tfd;
  LOGI("Registered 1s timerfd fallback for Zygote exit monitoring");
}

static void unwatch_zygote_pid(struct rezygiskd_status *status) {
  if (status->zygote_pidfd >= 0) {
    if (monitor_epoll_fd >= 0) {
      epoll_ctl(monitor_epoll_fd, EPOLL_CTL_DEL, status->zygote_pidfd, NULL);
    }
    close(status->zygote_pidfd);
    status->zygote_pidfd = -1;
  }
}

static void watch_zygote_pid(struct rezygiskd_status *status, pid_t pid, bool is_64bit) {
  unwatch_zygote_pid(status);
  status->zygote_pid = pid;
  if (pid <= 0) return;

  int pfd = (int)syscall(SYS_pidfd_open, pid, 0);
  if (pfd >= 0) {
    fcntl(pfd, F_SETFD, FD_CLOEXEC);
    monitor_event_callback_t cb = is_64bit ? zygote64_exit_callback : zygote32_exit_callback;
    if (monitor_events_register_event(cb, pfd, EPOLLIN)) {
      status->zygote_pidfd = pfd;
      LOGD("Watching Zygote%s pid %d via pidfd %d", is_64bit ? "64" : "32", pid, pfd);
      return;
    }
    close(pfd);
  } else {
    LOGW("pidfd_open(%d) for Zygote%s failed (%s), falling back to timerfd", pid, is_64bit ? "64" : "32", strerror(errno));
  }

  ensure_zygote_poll_timer();
}

static void maybe_reset_zygote_next_state(void) {
  if (zygote_next_pid <= 0 || (kill(zygote_next_pid, 0) == -1 && errno == ESRCH)) {
    zygote_next_cleaned = false;
    zygote_next_pid = -1;
  }
}

static void cancel_soft_reboot_nudge(void) {
  if (soft_reboot_nudge_fd >= 0) {
    if (monitor_epoll_fd >= 0) {
      epoll_ctl(monitor_epoll_fd, EPOLL_CTL_DEL, soft_reboot_nudge_fd, NULL);
    }
    close(soft_reboot_nudge_fd);
    soft_reboot_nudge_fd = -1;
  }
}

static void schedule_soft_reboot_nudge(void) {
  cancel_soft_reboot_nudge();

  int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
  if (tfd == -1) {
    PLOGE("timerfd_create for soft-reboot nudge");
    return;
  }

  /* One-shot 2s timer: if init forked the new zygote in the 1ms window before
     PTRACE_SEIZE completed, nudge it once while monitor is already tracing init. */
  struct itimerspec its = {
    .it_interval = { .tv_sec = 0, .tv_nsec = 0 },
    .it_value = { .tv_sec = 2, .tv_nsec = 0 }
  };
  if (timerfd_settime(tfd, 0, &its, NULL) == -1) {
    PLOGE("timerfd_settime for soft-reboot nudge");
    close(tfd);
    return;
  }

  if (!monitor_events_register_event(soft_reboot_nudge_callback, tfd, EPOLLIN)) {
    close(tfd);
    return;
  }

  soft_reboot_nudge_fd = tfd;
}

static pid_t find_init_child_by_cmdline(const char *target_name) {
  DIR *dir = opendir("/proc");
  if (!dir) return -1;

  pid_t found = -1;
  struct dirent *de;
  while ((de = readdir(dir)) != NULL) {
    if (!isdigit((unsigned char)de->d_name[0])) continue;
    pid_t pid = (pid_t)atoi(de->d_name);
    if (pid <= 1) continue;

    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) continue;

    char cmd[64] = { 0 };
    ssize_t n = read(fd, cmd, sizeof(cmd) - 1);
    close(fd);
    if (n <= 0 || strcmp(cmd, target_name) != 0) continue;

    /* Confirm direct child of init (PPid == 1) */
    snprintf(path, sizeof(path), "/proc/%d/status", pid);
    FILE *fp = fopen(path, "r");
    if (!fp) continue;
    char line[128];
    bool is_init_child = false;
    while (fgets(line, sizeof(line), fp) != NULL) {
      if (strncmp(line, "PPid:", 5) == 0) {
        is_init_child = (atoi(line + 5) == 1);
        break;
      }
    }
    fclose(fp);

    if (is_init_child) {
      found = pid;
      break;
    }
  }

  closedir(dir);
  return found;
}

static void soft_reboot_nudge_callback(void) {
  uint64_t expirations = 0;
  if (soft_reboot_nudge_fd >= 0) {
    while (read(soft_reboot_nudge_fd, &expirations, sizeof(expirations)) == (ssize_t)sizeof(expirations)) {}
  }
  cancel_soft_reboot_nudge();

  if (tracing_state != TRACING) return;

  if (status64.supported && !status64.zygote_injected && status64.zygote_pid <= 0) {
    pid_t missed = find_init_child_by_cmdline("zygote64");
    if (missed > 0) {
      LOGI("Soft-reboot race: missed zygote64 (pid %d) before PTRACE_SEIZE; restarting it under ptrace", missed);
      kill(missed, SIGKILL);
    }
  }

  if (status32.supported && !status32.zygote_injected && status32.zygote_pid <= 0) {
    pid_t missed = find_init_child_by_cmdline("zygote");
    if (missed > 0) {
      LOGI("Soft-reboot race: missed zygote32 (pid %d) before PTRACE_SEIZE; restarting it under ptrace", missed);
      kill(missed, SIGKILL);
    }
  }
}

static void handle_zygote_exit(struct rezygiskd_status *status, const char *abi_str) {
  pid_t dead_pid = status->zygote_pid;
  unwatch_zygote_pid(status);
  status->zygote_pid = -1;

  if (tracing_state == STOPPED && monitor_stop_reason && strcmp(monitor_stop_reason, "auto-detached") == 0) {
    LOGI("Watched Zygote%s (pid %d) exited while auto-detached, re-seizing init for soft-reboot recovery", abi_str, dead_pid);

    if (ptrace(PTRACE_SEIZE, 1, 0, PTRACE_O_TRACEFORK) == -1) {
      PLOGE("failed to re-seize init after Zygote%s exit", abi_str);
      return;
    }

    status->zygote_injected = false;
    maybe_reset_zygote_next_state();
    monitor_stop_reason = NULL;
    tracing_state = TRACING;

    update_status(NULL);
    schedule_soft_reboot_nudge();
  } else if (tracing_state == STOPPING && monitor_stop_reason && strcmp(monitor_stop_reason, "auto-detached") == 0) {
    LOGI("Watched Zygote%s (pid %d) exited during auto-detach, resuming tracing", abi_str, dead_pid);

    status->zygote_injected = false;
    maybe_reset_zygote_next_state();
    monitor_stop_reason = NULL;
    tracing_state = TRACING;

    update_status(NULL);
    schedule_soft_reboot_nudge();
  } else {
    LOGD("Watched Zygote%s (pid %d) exited (tracing_state=%d)", abi_str, dead_pid, tracing_state);
    status->zygote_injected = false;
  }
}

static void zygote64_exit_callback(void) {
  handle_zygote_exit(&status64, "64");
}

static void zygote32_exit_callback(void) {
  handle_zygote_exit(&status32, "32");
}

static void zygote_poll_timer_callback(void) {
  uint64_t expirations = 0;
  while (read(zygote_poll_timer_fd, &expirations, sizeof(expirations)) == (ssize_t)sizeof(expirations)) {}

  if (status64.zygote_pid > 0 && status64.zygote_pidfd < 0) {
    if (kill(status64.zygote_pid, 0) == -1 && errno == ESRCH) {
      handle_zygote_exit(&status64, "64");
    }
  }
  if (status32.zygote_pid > 0 && status32.zygote_pidfd < 0) {
    if (kill(status32.zygote_pid, 0) == -1 && errno == ESRCH) {
      handle_zygote_exit(&status32, "32");
    }
  }
}

int monitor_sock_fd;

static size_t format_monitor_socket_path(char *out, size_t out_size) {
  static char cached_sid[32];
  static bool sid_checked = false;

  if (!sid_checked) {
    sid_checked = true;
    char sid_path[PATH_MAX];
    snprintf(sid_path, sizeof(sid_path), "%s/.sid", rezygiskd_get_path());
    FILE *fp = fopen(sid_path, "r");
    if (fp) {
      if (fgets(cached_sid, sizeof(cached_sid), fp)) {
        size_t len = strcspn(cached_sid, "\r\n");
        cached_sid[len] = '\0';
      }
      fclose(fp);
    }
  }

  int n;
  if (cached_sid[0] != '\0') {
    n = snprintf(out, out_size, "%s/%s_m", rezygiskd_get_path(), cached_sid);
  } else {
    n = snprintf(out, out_size, "%s/%s", rezygiskd_get_path(), SOCKET_NAME);
  }
  if (n < 0) return 0;
  return (size_t)n < out_size ? (size_t)n : (out_size - 1);
}

bool rezygiskd_listener_init() {
  monitor_sock_fd = socket(PF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (monitor_sock_fd == -1) {
    PLOGE("socket create");

    return false;
  }

  struct sockaddr_un addr = {
    .sun_family = AF_UNIX,
    .sun_path = { 0 }
  };

  size_t sun_path_len = format_monitor_socket_path(addr.sun_path, sizeof(addr.sun_path));

  socklen_t socklen = sizeof(sa_family_t) + sun_path_len;
  if (bind(monitor_sock_fd, (struct sockaddr *)&addr, socklen) == -1) {
    PLOGE("bind socket");

    return false;
  }

  return true;
}

struct rzd_msg_header {
  uint8_t cmd;
  uint32_t len;
  char data[0];
} __attribute__((packed));

#define LONGEST_ROOT_IMPL_NAME sizeof("KernelSU Next")

struct rzd_info_payload {
  char impl[LONGEST_ROOT_IMPL_NAME];
  uint32_t modules_count;
  char data[0];
} __attribute__((packed));

void rezygiskd_listener_callback() {
  while (1) {
    ssize_t dlen = recv(monitor_sock_fd, NULL, 0, MSG_PEEK | MSG_TRUNC);
    if (dlen == -1) {
      if (errno == EINTR || errno == EWOULDBLOCK) break;

      PLOGE("recv socket size");

      continue;
    }

    if ((size_t)dlen < sizeof(struct rzd_msg_header)) {
      LOGE("Failed to receive header of message, datagram size: %zd", dlen);

      /* INFO: Consume the rest of the datagram to not loop */
      char tmp;
      recv(monitor_sock_fd, &tmp, sizeof(tmp), 0);

      continue;
    }

    struct rzd_msg_header *msg = malloc((size_t)dlen);
    if (msg == NULL) {
      PLOGE("malloc datagram");

      /* INFO: Consume the rest of the datagram to not loop */
      char tmp;
      recv(monitor_sock_fd, &tmp, sizeof(tmp), 0);

      continue;
    }

    ssize_t nread = recv(monitor_sock_fd, msg, (size_t)dlen, 0);
    if (nread == -1) {
      if (errno == EINTR || errno == EWOULDBLOCK) {
        free(msg);

        break;
      }

      PLOGE("recv socket");
      free(msg);

      continue;
    }

    if (nread != dlen) {
      LOGE("Failed to receive full datagram, expected %zd, got %zd", dlen, nread);

      free(msg);

      continue;
    }

    switch (msg->cmd) {
      case START: {
        if (tracing_state == STOPPING) {
          LOGI("Continue tracing init");

          tracing_state = TRACING;
          monitor_stop_reason = NULL;
        } else if (tracing_state == STOPPED) {
          LOGI("Start tracing init");

          ptrace(PTRACE_SEIZE, 1, 0, PTRACE_O_TRACEFORK);

          tracing_state = TRACING;
          monitor_stop_reason = NULL;
        }

        update_status(NULL);

        break;
      }
      case STOP: {
        if (tracing_state == TRACING) {
          LOGI("Stop tracing requested");

          tracing_state = STOPPING;
          monitor_stop_reason = "user requested";

          ptrace(PTRACE_INTERRUPT, 1, 0, 0);
          update_status(NULL);
        }

        break;
      }
      case EXIT: {
        LOGI("Prepare for exit ...");

        tracing_state = EXITING;
        monitor_stop_reason = "user requested";

        update_status(NULL);
        monitor_events_stop();

        break;
      }
      case ZYGOTE64_INJECTED:
      case ZYGOTE32_INJECTED: {
        LOGI("Received Zygote%s injected command", msg->cmd == ZYGOTE64_INJECTED ? "64" : "32");

        struct rezygiskd_status *status = msg->cmd == ZYGOTE64_INJECTED ? &status64 : &status32;
        status->zygote_injected = true;

        update_status(NULL);
        maybe_auto_detach_init();

        break;
      }
      case DAEMON64_SET_INFO:
      case DAEMON32_SET_INFO: {
        const char *daemon_name = (msg->cmd == DAEMON64_SET_INFO ? "ReZygiskd64" : "ReZygiskd32");

        LOGD("Received %s info", daemon_name);

        /* INFO: Don't try to parse the data if too small */
        if (msg->len != (size_t)nread - sizeof(struct rzd_msg_header) || msg->len < sizeof(struct rzd_info_payload)) {
          LOGE("truncated %s info", daemon_name);

          break;
        }

        struct environment_information *environment_information = msg->cmd == DAEMON64_SET_INFO ? &environment_information64 : &environment_information32;
        if (environment_information->root_impl) {
          LOGD("freeing old %s root impl", daemon_name);

          free((void *)environment_information->root_impl);
          environment_information->root_impl = NULL;
        }

        struct rzd_info_payload *info = (void *)msg->data;
        environment_information->root_impl = strndup(info->impl, sizeof(info->impl));
        if (environment_information->root_impl == NULL) {
          PLOGE("malloc %s root impl", daemon_name);

          break;
        }

        LOGD("%s root impl: %s", daemon_name, environment_information->root_impl);

        if (environment_information->modules) {
          LOGD("freeing old %s modules", daemon_name);

          for (size_t i = 0; i < environment_information->modules_len; i++) {
            free((void *)environment_information->modules[i]);
          }

          free((void *)environment_information->modules);
          environment_information->modules = NULL;
        }

        environment_information->modules_len = info->modules_count;
        environment_information->modules = info->modules_count > 0 ? malloc(info->modules_count * sizeof(char *)) : NULL;
        if (info->modules_count > 0 && environment_information->modules == NULL) {
          PLOGE("malloc %s modules", daemon_name);

          free((void *)environment_information->root_impl);
          environment_information->root_impl = NULL;

          break;
        }

        char *raw_modules = info->data;
        char *end = (char *)msg + nread;

        /* INFO: Retrieve the list of n NULL-terminated strings, one after the other */
        size_t i;
        for (i = 0; i < environment_information->modules_len; i++) {
          if (raw_modules >= end) {
            LOGE("Found truncated %s modules, expected %u, got %zu", daemon_name, environment_information->modules_len, i);

            goto set_info_modules_cleanup;
          }

          environment_information->modules[i] = strndup(raw_modules, (size_t)(end - raw_modules));
          if (environment_information->modules[i] == NULL) {
            PLOGE("malloc %s module name", daemon_name);

            goto set_info_modules_cleanup;
          }

          LOGD("%s module %zu: %s", daemon_name, i, environment_information->modules[i]);

          raw_modules += strlen(environment_information->modules[i]) + 1;
        }

        update_status(NULL);

        break;

        set_info_modules_cleanup:
          free((void *)environment_information->root_impl);
          environment_information->root_impl = NULL;

          for (size_t j = 0; j < i; j++) {
            free((void *)environment_information->modules[j]);
          }

          free((void *)environment_information->modules);
          environment_information->modules = NULL;

          break;
      }
      case DAEMON64_SET_ERROR_INFO:
      case DAEMON32_SET_ERROR_INFO: {
        const char *daemon_name = (msg->cmd == DAEMON64_SET_ERROR_INFO ? "ReZygiskd64" : "ReZygiskd32");

        LOGD("Received %s error info", daemon_name);

        if (msg->len != (size_t)nread - sizeof(struct rzd_msg_header) || msg->len == 0) {
          LOGE("truncated %s error info", daemon_name);

          break;
        }

        struct rezygiskd_status *status = msg->cmd == DAEMON64_SET_ERROR_INFO ? &status64 : &status32;
        if (status->daemon_error_info) {
          LOGD("freeing old %s error info", daemon_name);

          free(status->daemon_error_info);
          status->daemon_error_info = NULL;
        }

        status->daemon_error_info = strndup(msg->data, msg->len);
        if (status->daemon_error_info == NULL) {
          PLOGE("malloc %s error info", daemon_name);

          break;
        }
        LOGD("%s error info: %s", daemon_name, status->daemon_error_info);

        update_status(NULL);

        break;
      }
    }

    free(msg);
  }
}

void rezygiskd_listener_stop() {
  if (monitor_sock_fd >= 0) close(monitor_sock_fd);
  monitor_sock_fd = -1;
}

#define MAX_RETRY_COUNT 5

#define CREATE_ZYGOTE_START_COUNTER(abi)             \
  struct timespec last_zygote##abi = {               \
    .tv_sec = 0,                                     \
    .tv_nsec = 0                                     \
  };                                                 \
                                                     \
  int count_zygote ## abi = 0;                       \
  bool should_stop_inject ## abi() {                 \
    struct timespec now = {};                        \
    clock_gettime(CLOCK_MONOTONIC, &now);            \
    if (now.tv_sec - last_zygote ## abi.tv_sec < 30) \
      count_zygote ## abi++;                         \
    else                                             \
      count_zygote ## abi = 0;                       \
                                                     \
    last_zygote##abi = now;                          \
                                                     \
    return count_zygote##abi >= MAX_RETRY_COUNT;     \
  }

CREATE_ZYGOTE_START_COUNTER(64)
CREATE_ZYGOTE_START_COUNTER(32)

#define MAX_DAEMON_RESTART_COUNT 5

static bool ensure_daemon_created(bool is_64bit) {
  struct rezygiskd_status *status = is_64bit ? &status64 : &status32;
  if (status->daemon_pid != -1) {
    LOGI("ReZygiskd%s already running", is_64bit ? "64" : "32");

    return status->daemon_running;
  }

  pid_t pid = fork();
  if (pid < 0) {
    PLOGE("create ReZygiskd%s", is_64bit ? "64" : "32");

    return false;
  }

  if (pid == 0) {
    char daemon_name[PATH_MAX] = "./bin/zygiskd";
    strcat(daemon_name, is_64bit ? "64" : "32");

    execl(daemon_name, daemon_name, NULL);

    PLOGE("exec ReZygiskd%s failed", is_64bit ? "64" : "32");

    exit(1);
  }

  status->supported = true;
  status->daemon_pid = pid;
  status->daemon_running = true;
  if (status->daemon_error_info) {
    free(status->daemon_error_info);
    status->daemon_error_info = NULL;
  }

  return true;
}

#define CHECK_DAEMON_EXIT(abi)                                         \
  if (status##abi.supported && pid == status##abi.daemon_pid) {        \
    char status_str[64];                                               \
    parse_status(sigchld_status, status_str, sizeof(status_str));      \
                                                                       \
    LOGW("daemon" #abi " pid %d exited: %s", pid, status_str);         \
    status##abi.daemon_running = false;                                \
                                                                       \
    if (status##abi.daemon_restart_count < MAX_DAEMON_RESTART_COUNT) { \
      status##abi.daemon_pid = -1;                                     \
      status##abi.daemon_restart_count++;                              \
      LOGI("daemon" #abi " eligible for respawn (%d/%d)",              \
           status##abi.daemon_restart_count, MAX_DAEMON_RESTART_COUNT);\
    } else {                                                           \
      LOGE("daemon" #abi " exceeded max restart count (%d)",           \
           MAX_DAEMON_RESTART_COUNT);                                  \
    }                                                                  \
                                                                       \
    if (!status##abi.daemon_error_info) {                              \
      status##abi.daemon_error_info = strdup(status_str);              \
      if (!status##abi.daemon_error_info) {                            \
        LOGE("malloc daemon" #abi " error info failed");               \
                                                                       \
        return;                                                        \
      }                                                                \
    }                                                                  \
                                                                       \
    update_status(NULL);                                               \
    continue;                                                          \
  }

#define APP_PROCESS "/system/bin/app_process"
#define APP_PROCESS_64 APP_PROCESS "64"
#define APP_PROCESS_32 APP_PROCESS "32"

#define PRE_INJECT(abi, is_64)                                        \
  if (strcmp(program, APP_PROCESS_ ## abi) == 0) {                    \
    tracer = "./bin/zygisk-ptrace" # abi;                             \
    is_tango = false;                                                 \
                                                                      \
    if (should_stop_inject ## abi()) {                                \
      LOGW("Zygote" # abi " restart too much times, stop injecting"); \
                                                                      \
      tracing_state = STOPPING;                                       \
      monitor_stop_reason = "Zygote crashed";                         \
      ptrace(PTRACE_INTERRUPT, 1, 0, 0);                              \
                                                                      \
      break;                                                          \
    }                                                                 \
                                                                      \
    if (!ensure_daemon_created(is_64)) {                              \
      LOGW("ReZygiskd " #abi "-bit not running, stop injecting");     \
                                                                      \
      tracing_state = STOPPING;                                       \
      monitor_stop_reason = "ReZygiskd not running";                  \
      ptrace(PTRACE_INTERRUPT, 1, 0, 0);                              \
                                                                      \
      break;                                                          \
    }                                                                 \
  }

#define PRE_INJECT_TANGO                                           \
  if (strcmp(program, "/system_ext/bin/tango_translator") == 0) {  \
    tracer = "./bin/zygisk-ptrace32";                              \
    is_tango = true;                                               \
                                                                   \
    if (should_stop_inject32()) {                                  \
      LOGW("Tango restart too many times, stop injecting");        \
                                                                   \
      tracing_state = STOPPING;                                    \
      monitor_stop_reason = "Zygote crashed";                      \
      ptrace(PTRACE_INTERRUPT, 1, 0, 0);                           \
                                                                   \
      break;                                                       \
    }                                                              \
                                                                   \
    if (!ensure_daemon_created(false)) {                           \
      LOGW("ReZygiskd 32-bit not running, stop injecting");        \
                                                                   \
      tracing_state = STOPPING;                                    \
      monitor_stop_reason = "ReZygiskd not running";               \
      ptrace(PTRACE_INTERRUPT, 1, 0, 0);                           \
                                                                   \
      break;                                                       \
    }                                                              \
  }

int sigchld_signal_fd;
struct signalfd_siginfo sigchld_fdsi;
int sigchld_status;

pid_t *sigchld_process;
size_t sigchld_process_count = 0;

static bool claim_init_tracer() {
  if (ptrace(PTRACE_SEIZE, 1, 0, PTRACE_O_TRACEFORK) == -1) {
    /* INFO: In cases where, for example, 2 ReZygisks were executed, the second
               process won't be able to seize init due to limitations of ptrace.
               In this case, we should just exit the second process to avoid
               conflicts. */
    if (errno == EPERM) {
      LOGW("Another process is already tracing init");

      update_status("❌ Multiple Zygisks functioning");
    } else {
      PLOGE("failed to seize init");
    }

    return false;
  }

  return true;
}

bool sigchld_listener_init() {
  sigchld_process = NULL;

  sigset_t mask;
  sigemptyset(&mask);
  sigaddset(&mask, SIGCHLD);

  if (sigprocmask(SIG_BLOCK, &mask, NULL) == -1) {
    PLOGE("set sigprocmask");

    return false;
  }

  sigchld_signal_fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
  if (sigchld_signal_fd == -1) {
    PLOGE("create signalfd");

    return false;
  }

  return true;
}

void sigchld_listener_callback() {
  while (1) {
    ssize_t s = read(sigchld_signal_fd, &sigchld_fdsi, sizeof(sigchld_fdsi));
    if (s == -1) {
      if (errno == EAGAIN) break;

      PLOGE("read signalfd");

      continue;
    }

    if (s != sizeof(sigchld_fdsi)) {
      LOGE("read %zu != %zu", s, sizeof(sigchld_fdsi));

      continue;
    }

    if (sigchld_fdsi.ssi_signo != SIGCHLD) {
      LOGE("No sigchld received");

      continue;
    }

    int pid;
    while ((pid = waitpid(-1, &sigchld_status, __WALL | WNOHANG)) != 0) {
      if (pid == -1) {
        if (tracing_state == STOPPED && errno == ECHILD) break;
        PLOGE("waitpid");
      }

      if (pid == 1) {
        if (STOPPED_WITH(SIGTRAP, PTRACE_EVENT_FORK)) {
          long child_pid;

          ptrace(PTRACE_GETEVENTMSG, pid, 0, &child_pid);

          LOGV("Forked %ld", child_pid);
        } else if (STOPPED_WITH(SIGTRAP, PTRACE_EVENT_STOP) && tracing_state == STOPPING) {
          if (ptrace(PTRACE_DETACH, 1, 0, 0) == -1) PLOGE("failed to detach init");

          tracing_state = STOPPED;

          LOGI("Stopped tracing init");

          update_status(NULL);

          continue;
        }

        if (WIFSTOPPED(sigchld_status)) {
          if (WPTEVENT(sigchld_status) == 0) {
            if (WSTOPSIG(sigchld_status) != SIGSTOP && WSTOPSIG(sigchld_status) != SIGTSTP && WSTOPSIG(sigchld_status) != SIGTTIN && WSTOPSIG(sigchld_status) != SIGTTOU) {
              LOGW("Injecting signal sent to init: %s %d", sigabbrev_np(WSTOPSIG(sigchld_status)), WSTOPSIG(sigchld_status));

              ptrace(PTRACE_CONT, pid, 0, WSTOPSIG(sigchld_status));

              continue;
            } else {
              LOGW("Suppressing stop signal sent to init: %s %d", sigabbrev_np(WSTOPSIG(sigchld_status)), WSTOPSIG(sigchld_status));
            }
          }

          ptrace(PTRACE_CONT, pid, 0, 0);
        }

        continue;
      }

      CHECK_DAEMON_EXIT(64)
      CHECK_DAEMON_EXIT(32)

      pid_t state = 0;
      for (size_t i = 0; i < sigchld_process_count; i++) {
        if (sigchld_process[i] != pid) continue;

        state = sigchld_process[i];

        break;
      }

      if (state == 0) {
        LOGV("New process %d attached", pid);

        for (size_t i = 0; i < sigchld_process_count; i++) {
          if (sigchld_process[i] != 0) continue;

          sigchld_process[i] = pid;

          goto ptrace_process;
        }

        pid_t *new_sigchld_process = (pid_t *)realloc(sigchld_process, sizeof(pid_t) * (sigchld_process_count + 1));
        if (new_sigchld_process == NULL) {
          PLOGE("realloc sigchld_process");

          continue;
        }
        sigchld_process = new_sigchld_process;

        sigchld_process[sigchld_process_count] = pid;
        sigchld_process_count++;

        ptrace_process:

        ptrace(PTRACE_SETOPTIONS, pid, 0, PTRACE_O_TRACEEXEC);
        ptrace(PTRACE_CONT, pid, 0, 0);

        continue;
      } else {
        if (STOPPED_WITH(SIGTRAP, PTRACE_EVENT_EXEC)) {
          char program[PATH_MAX];
          if (get_program(pid, program, sizeof(program)) == -1) {
            LOGW("failed to get program %d", pid);

            continue;
          }

          LOGV("%d program %s", pid, program);

          const char *tracer = NULL;
          bool is_tango = false;

          do {
            if (tracing_state != TRACING) {
              LOGD("Stopped injecting %d because status is not set to tracing", pid);

              break;
            }

            PRE_INJECT(64, true)
            PRE_INJECT(32, false)
            PRE_INJECT_TANGO

            if (strcmp(program, ZYGOTE_NEXT_PATH) == 0) {
              zygote_next_pid = pid;
              zygote_next_cleaned = false;
              if (clean_zygote_next_mount_ns(pid)) {
                zygote_next_cleaned = true;
              }
              update_status(NULL);
              maybe_auto_detach_init();

              break;
            }

            if (tracer != NULL) {
              LOGD("Stopping %d (program: %s, tracer: %s, tango: %s)", pid, program, tracer, is_tango ? "yes" : "no");

              kill(pid, SIGSTOP);
              ptrace(PTRACE_CONT, pid, 0, 0);
              waitpid(pid, &sigchld_status, __WALL);

              if (!STOPPED_WITH(SIGSTOP, 0)) {
                LOGE("Failed to stop process %d", pid);

                break;
              }

              if (strcmp(program, APP_PROCESS_64) == 0) {
                watch_zygote_pid(&status64, pid, true);
              } else {
                watch_zygote_pid(&status32, pid, false);
              }

              LOGD("Detaching %d", pid);
              ptrace(PTRACE_DETACH, pid, 0, SIGSTOP);

              {
                sigchld_status = 0;
                int p = fork_dont_care();

                if (p == 0) {
                  char pid_str[32];
                  sprintf(pid_str, "%d", pid);

                  LOGI("exec tracer command: %s trace %s --restart%s", tracer, pid_str, is_tango ? " --tango" : "");

                  /* INFO: Only restart companions if it's not the first time */
                  if ((strcmp(program, APP_PROCESS_64) == 0 && count_zygote64 > 1) || ((strcmp(program, APP_PROCESS_32) == 0 || is_tango) && count_zygote32 > 1)) {
                    if (is_tango) {
                      execl(tracer, basename(tracer), "trace", pid_str, "--restart", "--tango", NULL);
                    } else {
                      execl(tracer, basename(tracer), "trace", pid_str, "--restart", NULL);
                    }
                  } else {
                    if (is_tango) {
                      execl(tracer, basename(tracer), "trace", pid_str, "--tango", NULL);
                    } else {
                      execl(tracer, basename(tracer), "trace", pid_str, NULL);
                    }
                  }

                  PLOGE("exec");

                  kill(pid, SIGKILL);
                  exit(1);
                } else if (p == -1) {
                  PLOGE("fork");

                  kill(pid, SIGKILL);
                }
              }
            }
          } while (false);
        } else {
          char status_str[64];
          parse_status(sigchld_status, status_str, sizeof(status_str));

          LOGW("process %d received unknown sigchld_status %s", pid, status_str);
        }

        for (size_t i = 0; i < sigchld_process_count; i++) {
          if (sigchld_process[i] != pid) continue;

          sigchld_process[i] = 0;

          break;
        }

        if (WIFSTOPPED(sigchld_status)) {
          LOGV("detach process %d", pid);

          ptrace(PTRACE_DETACH, pid, 0, 0);
        }
      }
    }
  }
}

void sigchld_listener_stop() {
  if (sigchld_signal_fd >= 0) close(sigchld_signal_fd);
  sigchld_signal_fd = -1;

  if (sigchld_process != NULL) free(sigchld_process);
  sigchld_process = NULL;
  sigchld_process_count = 0;
}

static char pre_section[1024];
static char post_section[1024];

static void maybe_auto_detach_init(void) {
  if (tracing_state != TRACING) return;
  if (access(AUTO_DETACH_INIT_TOGGLE, F_OK) != 0) return;

  char ro_zygote[PROP_VALUE_MAX] = { 0 };
  __system_property_get("ro.zygote", ro_zygote);

  bool expect64 = strstr(ro_zygote, "64") != NULL || status64.supported;
  bool expect32 = strstr(ro_zygote, "32") != NULL || status32.supported;
  if (!expect64 && !expect32) return;

  bool all_injected = (!expect64 || status64.zygote_injected) &&
                      (!expect32 || status32.zygote_injected) &&
                      (status64.zygote_injected || status32.zygote_injected);
  if (!all_injected) return;

  bool wait_zygote_next = (access(CLEAN_ZYGOTE_NEXT_TOGGLE, F_OK) == 0 &&
                           access(ZYGOTE_NEXT_PATH, F_OK) == 0 &&
                           !zygote_next_cleaned);
  if (wait_zygote_next) {
    LOGI("Deferring init auto-detach until zygote_next mount cleanup completes");
    return;
  }

  if (ptrace(PTRACE_INTERRUPT, 1, 0, 0) == -1) {
    PLOGE("failed to interrupt init for auto-detach");
    return;
  }

  LOGI("All supported zygotes injected, auto-detaching from init");
  tracing_state = STOPPING;
  monitor_stop_reason = "auto-detached";
  update_status(NULL);
}

#define WRITE_STATUS_ABI(suffix)                                                       \
  if (status ## suffix.supported) {                                                    \
    strlcat(status_text, ", ReZygisk " # suffix "-bit: ", sizeof(status_text));        \
                                                                                       \
    if (tracing_state == EXITING) strlcat(status_text, "❌", sizeof(status_text));     \
    else if (status ## suffix.zygote_injected && status ## suffix.daemon_running)      \
      strlcat(status_text, "✅", sizeof(status_text));                                 \
    else if (tracing_state != TRACING) strlcat(status_text, "❌", sizeof(status_text));\
    else strlcat(status_text, "⚠️", sizeof(status_text));                               \
                                                                                       \
    if (!status ## suffix.daemon_running) {                                            \
      if (status ## suffix.daemon_error_info) {                                        \
        strlcat(status_text, "(ReZygiskd: ", sizeof(status_text));                     \
        strlcat(status_text, status ## suffix.daemon_error_info, sizeof(status_text)); \
        strlcat(status_text, ")", sizeof(status_text));                                \
      } else {                                                                         \
        strlcat(status_text, "(ReZygiskd: not running)", sizeof(status_text));         \
      }                                                                                \
    }                                                                                  \
  }

static bool update_status(const char *message) {
  FILE *prop = fopen("/data/adb/modules/rezygisk/module.prop", "w");
  if (prop == NULL) {
    PLOGE("failed to open prop");

    return false;
  }

  if (message) {
    fprintf(prop, "%s[%s] %s", pre_section, message, post_section);
    fclose(prop);

    return true;
  }

  char status_text[256] = "Monitor: ";
  switch (tracing_state) {
    case TRACING: {
      strlcat(status_text, "✅", sizeof(status_text));

      break;
    }
    case STOPPING: [[fallthrough]];
    case STOPPED: {
      if (monitor_stop_reason && strcmp(monitor_stop_reason, "auto-detached") == 0) {
        strlcat(status_text, "✅(detached)", sizeof(status_text));
      } else {
        strlcat(status_text, "⛔", sizeof(status_text));
      }

      break;
    }
    case EXITING: {
      strlcat(status_text, "❌", sizeof(status_text));

      break;
    }
  }

  WRITE_STATUS_ABI(64)
  WRITE_STATUS_ABI(32)

  fprintf(prop, "%s[%s] %s", pre_section, status_text, post_section);
  fclose(prop);

  if (environment_information64.root_impl || environment_information32.root_impl) {
    FILE *json = fopen("/data/adb/rezygisk/state.json", "w");
    if (json == NULL) {
      PLOGE("failed to open state.json");

      return false;
    }

    fprintf(json, "{\n");
    fprintf(json, "  \"root\": \"%s\",\n", environment_information64.root_impl ? environment_information64.root_impl : environment_information32.root_impl);

    fprintf(json, "  \"monitor\": {\n");
    fprintf(json, "    \"state\": \"%d\"", tracing_state);
    if (monitor_stop_reason) fprintf(json, ",\n    \"reason\": \"%s\"\n", monitor_stop_reason);
    else fprintf(json, "\n");
    fprintf(json, "  },\n");

    if (status64.supported || status32.supported) {
      fprintf(json, "  \"rezygiskd\": {\n");
      if (status64.supported) {
        fprintf(json, "    \"64\": {\n");
        fprintf(json, "      \"state\": %d,\n", status64.daemon_running);
        if (status64.daemon_error_info) fprintf(json, "      \"reason\": \"%s\",\n", status64.daemon_error_info);
        fprintf(json, "      \"modules\": [");

        if (environment_information64.modules) for (uint32_t i = 0; i < environment_information64.modules_len; i++) {
          if (i > 0) fprintf(json, ", ");
          fprintf(json, "\"%s\"", environment_information64.modules[i]);
        }

        fprintf(json, "]\n");
        fprintf(json, "    }");
        if (status32.supported) fprintf(json, ",\n");
        else fprintf(json, "\n");
      }

      if (status32.supported) {
        fprintf(json, "    \"32\": {\n");
        fprintf(json, "      \"state\": %d,\n", status32.daemon_running);
        if (status32.daemon_error_info) fprintf(json, "      \"reason\": \"%s\",\n", status32.daemon_error_info);
        fprintf(json, "      \"modules\": [");

        if (environment_information32.modules) for (uint32_t i = 0; i < environment_information32.modules_len; i++) {
          if (i > 0) fprintf(json, ", ");
          fprintf(json, "\"%s\"", environment_information32.modules[i]);
        }

        fprintf(json, "]\n");
        fprintf(json, "    }\n");
      }

      fprintf(json, "  },\n");

      fprintf(json, "  \"zygote\": {\n");
      if (status64.supported) {
        fprintf(json, "    \"64\": %d", status64.zygote_injected);
        if (status32.supported && status32.zygote_injected) fprintf(json, ",\n");
        else fprintf(json, "\n");
      }
      if (status32.supported && status32.zygote_injected) {
        fprintf(json, "    \"32\": %d\n", status32.zygote_injected);
      }
      fprintf(json, "  },\n");
    }

    fprintf(json, "  \"zygote_next\": {\n");
    fprintf(json, "    \"pid\": %d,\n", (int)zygote_next_pid);
    fprintf(json, "    \"cleaned\": %d\n", zygote_next_cleaned ? 1 : 0);
    fprintf(json, "  }\n");

    fprintf(json, "}\n");

    fclose(json);
  } else {
    if (remove("/data/adb/rezygisk/state.json") == -1) {
      PLOGE("failed to remove state.json");
    }
  }

  LOGI("status updated: %s", status_text);

  return true;
}

static bool prepare_environment() {
  FILE *orig_prop = fopen("/data/adb/modules/rezygisk/module.prop", "r");
  if (orig_prop == NULL) {
    PLOGE("failed to open orig prop");

    return false;
  }

  bool after_description = false;

  char line[1024];
  while (fgets(line, sizeof(line), orig_prop) != NULL) {
    if (strncmp(line, "description=", strlen("description=")) == 0) {
      strlcat(pre_section, "description=", sizeof(pre_section));
      strlcat(post_section, line + strlen("description="), sizeof(post_section));
      after_description = true;

      continue;
    }

    if (after_description) strlcat(post_section, line, sizeof(post_section));
    else strlcat(pre_section, line, sizeof(pre_section));
  }

  fclose(orig_prop);

  return true;
}

void init_monitor() {
  LOGI("ReZygisk %s", ZKSU_VERSION);

  if (!prepare_environment()) exit(1);

  if (!claim_init_tracer()) exit(1);

  monitor_events_init();

  if (!rezygiskd_listener_init()) {
    LOGE("failed to create socket");

    close(monitor_epoll_fd);

    exit(1);
  }

  monitor_events_register_event(rezygiskd_listener_callback, monitor_sock_fd, EPOLLIN | EPOLLET);

  if (sigchld_listener_init() == false) {
    LOGE("failed to create signalfd");

    rezygiskd_listener_stop();
    close(monitor_epoll_fd);

    exit(1);
  }

  monitor_events_register_event(sigchld_listener_callback, sigchld_signal_fd, EPOLLIN | EPOLLET);

  monitor_events_loop();

  /* INFO: Once it stops the loop, we cannot access the epool data, so we
             either manually call the stops or save to a structure. */
  rezygiskd_listener_stop();
  sigchld_listener_stop();
  unwatch_zygote_pid(&status64);
  unwatch_zygote_pid(&status32);
  cancel_soft_reboot_nudge();
  if (zygote_poll_timer_fd >= 0) {
    close(zygote_poll_timer_fd);
    zygote_poll_timer_fd = -1;
  }

  if (status64.daemon_info) free(status64.daemon_info);
  if (status64.daemon_error_info) free(status64.daemon_error_info);
  if (status32.daemon_info) free(status32.daemon_info);
  if (status32.daemon_error_info) free(status32.daemon_error_info);

  if (environment_information64.root_impl) free((void *)environment_information64.root_impl);
  if (environment_information64.modules) {
    for (uint32_t i = 0; i < environment_information64.modules_len; i++) {
      free((void *)environment_information64.modules[i]);
    }
    free((void *)environment_information64.modules);
  }

  if (environment_information32.root_impl) free((void *)environment_information32.root_impl);
  if (environment_information32.modules) {
    for (uint32_t i = 0; i < environment_information32.modules_len; i++) {
      free((void *)environment_information32.modules[i]);
    }
    free((void *)environment_information32.modules);
  }

  LOGI("Terminating ReZygisk monitor");
}

int send_control_command(enum rezygiskd_command cmd) {
  int sockfd = socket(PF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (sockfd == -1) return -1;

  struct sockaddr_un addr = {
    .sun_family = AF_UNIX,
    .sun_path = { 0 }
  };

  size_t sun_path_len = format_monitor_socket_path(addr.sun_path, sizeof(addr.sun_path));

  socklen_t socklen = sizeof(sa_family_t) + sun_path_len;

  struct rzd_msg_header msg = {
    .cmd = cmd,
    .len = 0
  };
  ssize_t nsend = sendto(sockfd, (void *)&msg, sizeof(msg), 0, (struct sockaddr *)&addr, socklen);

  close(sockfd);

  return nsend != sizeof(struct rzd_msg_header) ? -1 : 0;
}
