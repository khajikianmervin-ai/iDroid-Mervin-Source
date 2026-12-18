// SPDX-License-Identifier: GPL-3.0-or-later

// getrusage and wait4's rusage count what a process and its waited-for children used: the
// shell's `time` prints them. Only relations are recorded (CPU time spent shows, the
// maximum resident size is in bytes), not values.
#include "abi.h"
#include <errno.h>
#include <stdint.h>
#include <sys/resource.h>
#include <sys/time.h>

static volatile uint64_t sink;

static void burn(void) {
  struct timeval t0, t;
  gettimeofday(&t0, 0);
  do {
    for (int i = 0; i < 100000; i++) sink += i * 7;
    gettimeofday(&t, 0);
  } while ((t.tv_sec - t0.tv_sec) * 1000000 + (t.tv_usec - t0.tv_usec) < 200000);
}

static double secs(struct timeval tv) { return tv.tv_sec + tv.tv_usec / 1e6; }

int main(void) {
  burn();
  struct rusage ru;
  REC("self", "%d", getrusage(RUSAGE_SELF, &ru));
  REC("self user time shows", "%d", secs(ru.ru_utime) >= 0.1);
  REC("self usec in range", "%d", ru.ru_utime.tv_usec >= 0 && ru.ru_utime.tv_usec < 1000000);
  REC("self maxrss in bytes", "%d", ru.ru_maxrss > (1 << 20) && ru.ru_maxrss < (1ll << 40));

  pid_t pid = fork();
  if (pid == 0) {
    burn();
    _exit(0);
  }
  struct rusage child;
  int st;
  REC("wait4", "%d", wait4(pid, &st, 0, &child) == pid);
  REC("wait4 child user time shows", "%d", secs(child.ru_utime) >= 0.1);
  REC("children", "%d", getrusage(RUSAGE_CHILDREN, &ru));
  REC("children user time shows", "%d", secs(ru.ru_utime) >= 0.1);
  errno = 0;
  REC("bad who", "%d errno %d", getrusage(5, &ru), errno);
  ABI_END();
  return 0;
}
