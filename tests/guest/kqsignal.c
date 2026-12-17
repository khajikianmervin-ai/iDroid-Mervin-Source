// SPDX-License-Identifier: GPL-3.0-or-later
// EVFILT_SIGNAL on SIGCHLD: every dead child is told, with the signal's action left alone, and
// can be waited for at once.
#include <signal.h>
#include <stdio.h>
#include <sys/event.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void) {
  int kq = kqueue();
  struct kevent ev;
  EV_SET(&ev, SIGCHLD, EVFILT_SIGNAL, EV_ADD, 0, 0, 0);
  if (kevent(kq, &ev, 1, 0, 0, 0) != 0) return perror("kevent"), 1;
  int bad = 0;
  for (int i = 0; i < 50; ++i) {
    pid_t pid = fork();
    if (pid == 0) _exit(i);
    struct timespec ts = {5, 0};
    int n = kevent(kq, 0, 0, &ev, 1, &ts), st = 0;
    if (n != 1 || ev.filter != EVFILT_SIGNAL || ev.ident != SIGCHLD || ev.data < 1) {
      printf("child %d: no event (%d)\n", i, n);
      ++bad;
    }
    pid_t r = waitpid(-1, &st, WNOHANG);
    if (r != pid || WEXITSTATUS(st) != i) {
      printf("child %d: wait %d, status %#x\n", i, r, st);
      ++bad;
      waitpid(pid, &st, 0);
    }
  }
  struct timespec none = {0, 100000000};
  if (kevent(kq, 0, 0, &ev, 1, &none) != 0) printf("an event with no child\n"), ++bad;
  printf("kqsignal: %s\n", bad ? "FAIL" : "ok");
  return bad != 0;
}
