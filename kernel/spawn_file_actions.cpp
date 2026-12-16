// SPDX-License-Identifier: GPL-3.0-or-later

#include "spawn_file_actions.h"

#include <fcntl.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>

#include "darwin.h"
#include "fileport.h"
#include "kevent.h"
#include "log.h"
#include "path.h"
#include "proc.h"
#include "trap.h"

namespace idroid::spawn {
namespace {

namespace d = idroid::darwin;

// XNU's _posix_spawn_file_actions and _psfa_action_t: the allocation and action counts,
// then per action its type, descriptor and arguments (a path is PATH_MAX bytes).
constexpr int kActionSize = 1040;
constexpr int kMaxActions = 256;  // a job's list is short; the rest would be a runaway guest
constexpr int kMaxFd = 1024;

enum : int {
  kOpen = 0,
  kClose = 1,
  kDup2 = 2,
  kInherit = 3,
  kFileportDup2 = 4,
  kChdir = 5,
  kFchdir = 6,
};

}  // namespace

void apply_file_actions(const void* actions, bool cloexec_default, int log_fd, bool setexec) {
  bool keep[kMaxFd] = {};
  if (actions) {
    int count;
    memcpy(&count, static_cast<const uint8_t*>(actions) + 4, 4);
    for (int i = 0; i < count && i < kMaxActions; ++i) {
      const uint8_t* act = static_cast<const uint8_t*>(actions) + 8 + i * kActionSize;
      int type, fd;
      memcpy(&type, act, 4);
      memcpy(&fd, act + 4, 4);
      if (type >= 0 && type <= 3 && (fileport::is_endpoint(fd) || proc::is_image_fd(fd))) continue;
      // What the action names for inheritance: the descriptor it creates or hands on.
      // XNU marks open's, dup2's new one and inherit's; close closes one, and chdir and
      // fchdir only use theirs (kern_exec.c: "Although PSFA_FCHDIR does have a file
      // descriptor, it is not *creating* one, thus we do not automatically mark it for
      // inheritance"). Marking by the union's descriptor instead would keep whatever a
      // chdir action leaves there - its path is the union's other member - and leak
      // that descriptor into the child.
      switch (type) {
        case kOpen:
        case kInherit:
          if (fd >= 0 && fd < kMaxFd) keep[fd] = true;
          break;
        case kDup2: {
          int nfd;
          memcpy(&nfd, act + 8, 4);
          if (fileport::is_endpoint(nfd) || proc::is_image_fd(nfd)) continue;
          if (nfd >= 0 && nfd < kMaxFd) keep[nfd] = true;
          break;
        }
        default: break;
      }
      switch (type) {
        case kOpen: {
          int oflag;
          uint16_t mode;
          memcpy(&oflag, act + 8, 4);
          memcpy(&mode, act + 12, 2);
          char hp[path::kMax];
          const char* gpth = reinterpret_cast<const char*>(act + 14);
          if (path::resolve(gpth, !(oflag & (d::O_NOFOLLOW_ | d::O_SYMLINK_)), hp) == 0) {
            int lflags = d::open_flags_to_linux(oflag, hp);
            if (path::has_nofollow_prefix(gpth)) lflags |= O_NOFOLLOW;
            int nfd = open(hp, lflags, mode);
            if (nfd >= 0 && nfd != fd) {
              if (dup2(nfd, fd) >= 0) {
                if (setexec) kevent::fd_gone(fd);
                trap::net_fd_closed(fd);
              }
              close(nfd);
            }
          }
          break;
        }
        case kClose:
          if (setexec) kevent::fd_gone(fd);
          trap::net_fd_closed(fd);
          close(fd);
          break;
        case kDup2: {
          int nfd;
          memcpy(&nfd, act + 8, 4);
          if (dup2(fd, nfd) >= 0 && fd != nfd) {
            if (setexec) kevent::fd_duplicated(fd, nfd);
            trap::net_fd_closed(nfd);
            trap::necp_duplicated(fd, nfd);
          }
          break;
        }
        case kInherit: {
          int fl = fcntl(fd, F_GETFD);
          if (fl >= 0) fcntl(fd, F_SETFD, fl & ~FD_CLOEXEC);
          break;
        }
        case kChdir: path::chdir(reinterpret_cast<const char*>(act + 8)); break;
        default: ILOG(kMissing, "posix_spawn file action %d", type); break;
      }
    }
  }
  if (!cloexec_default) return;
  for (int fd = 0; fd < kMaxFd; ++fd)
    if (!keep[fd] && fd != log_fd) {
      if (setexec) kevent::fd_gone(fd);
      trap::net_fd_closed(fd);
      close(fd);
    }
}

}  // namespace idroid::spawn
