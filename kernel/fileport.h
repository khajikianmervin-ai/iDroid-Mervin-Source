// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <sys/resource.h>
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <cstdint>

namespace idroid::fileport {

// High host descriptors must fit before log initialization and the first fork.
inline constexpr int kPrivate = 2000;
inline constexpr int kProtectedMin = 900;
inline constexpr rlim_t kOpenFiles = 32768;
bool raise_open_files(rlimit& was, rlimit& now);
// Lowest descriptor for kernel-owned descriptors under the current RLIMIT_NOFILE:
// kPrivate when attainable, else the protected high range or top slot; -1 if none.
inline int private_fd_floor() {
  struct rlimit rl{};
  if (getrlimit(RLIMIT_NOFILE, &rl) != 0 || rl.rlim_cur == RLIM_INFINITY ||
      rl.rlim_cur > static_cast<rlim_t>(kPrivate))
    return kPrivate;
  if (rl.rlim_cur > static_cast<rlim_t>(kProtectedMin)) return kProtectedMin;
  if (rl.rlim_cur > 4) return static_cast<int>(rl.rlim_cur) - 1;
  return -1;
}

// Duplicates fd to a free descriptor >= floor not named in avoid[]. Returns -1 with errno.
inline int duplicate_private_fd(int fd, int floor, const int* avoid, size_t avoid_count) {
  int minimum = floor < 0 ? 0 : floor;
  for (;;) {
    const int high = fcntl(fd, F_DUPFD, minimum);
    if (high < 0) return -1;
    bool blocked = false;
    for (size_t i = 0; i < avoid_count; ++i) {
      if (avoid[i] == high) {
        blocked = true;
        break;
      }
    }
    if (!blocked) return high;
    close(high);
    if (high == INT_MAX) {
      errno = EMFILE;
      return -1;
    }
    minimum = high + 1;
  }
}

bool is_endpoint(int fd);
bool is_internal_fd(int fd);

// Called once before the first guest fork. Pidfd hosts need no relay.
void init(bool try_pidfd = true);
void before_fork();
void after_fork(bool child);
void collect();

// Keep an open file description for a Mach fileport, or return 0 with errno set.
uint64_t keep(int fd);
int copy(uint64_t key);
void port_gone(uint64_t key);

}  // namespace idroid::fileport
