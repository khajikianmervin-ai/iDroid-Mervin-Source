// SPDX-License-Identifier: GPL-3.0-or-later

// Every process has a responsible process (libquarantine's
// responsibility_get_pid_responsible_for_pid, __mac_syscall "Quarantine" 180): Chromium
// PCHECKs the answer when an Electron app starts. Which one it is depends on who started
// the test (on a Mac, the terminal app), so only that there is one is recorded.
#include "abi.h"
#include <errno.h>

extern pid_t responsibility_get_pid_responsible_for_pid(pid_t);

int main(void) {
  pid_t self = getpid();
  errno = 0;
  pid_t r = responsibility_get_pid_responsible_for_pid(self);
  REC("self", "%s", r > 0 ? "a process" : "error");
  REC("self errno", "%d", r < 0 ? errno : 0);
  ABI_END();
  return 0;
}
