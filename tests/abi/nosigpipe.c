// SPDX-License-Identifier: GPL-3.0-or-later

// FigRemoteQueue sets F_SETNOSIGPIPE on a nonblocking pipe before passing video frames.
#include "abi.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/uio.h>

static void broken(void) {
  signal(SIGPIPE, SIG_DFL);
  int p[2];
  if (pipe(p)) _exit(1);
  int other = dup(p[1]);
  REC("default", "%d", fcntl(p[1], F_GETNOSIGPIPE));
  REC("set", "%d", fcntl(p[1], F_SETNOSIGPIPE, 1));
  REC("alias", "%d", fcntl(other, F_GETNOSIGPIPE));
  REC("other end", "%d", fcntl(p[0], F_GETNOSIGPIPE));
  fcntl(other, F_SETFL, O_NONBLOCK);
  REC("after F_SETFL", "%d", fcntl(p[1], F_GETNOSIGPIPE));
  close(p[0]);
  char byte = 0;
  struct iovec v = {&byte, 1};
  ssize_t n = write(p[1], &byte, 1);
  REC("write", "%zd errno %d", n, n < 0 ? errno : 0);
  n = writev(other, &v, 1);
  REC("writev", "%zd errno %d", n, n < 0 ? errno : 0);
  REC("clear", "%d", fcntl(other, F_SETNOSIGPIPE, 0));
  REC("after clear", "%d", fcntl(p[1], F_GETNOSIGPIPE));
  write(p[1], &byte, 1);
}

int main(void) {
  abi_child("write after clear", broken);
  ABI_END();
  return 0;
}
