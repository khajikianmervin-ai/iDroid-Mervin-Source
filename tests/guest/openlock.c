// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

static int opened;
static void *writer(void *name) {
  opened = open(name, O_RDWR | O_EXLOCK | O_TRUNC | O_CLOEXEC);
  return NULL;
}

int main(void) {
  char path[] = "/tmp/openlock.XXXXXX", other[] = "/tmp/other.XXXXXX";
  int reader = mkstemp(path), source = mkstemp(other);
  assert(reader >= 0 && source >= 0);
  unlink(other);
  assert(write(reader, "old", 3) == 3 && write(source, "keep", 4) == 4);
  assert(flock(reader, LOCK_SH) == 0);
  int next = dup(source);
  assert(next >= 0);
  close(next);
  pthread_t thread;
  assert(pthread_create(&thread, NULL, writer, path) == 0);
  // Give the writer a chance to enter flock. Whether it has started or
  // not, replacing the next free number must never redirect its truncate.
  usleep(50000);
  assert(dup2(source, next) == next);
  assert(flock(reader, LOCK_UN) == 0);
  assert(pthread_join(thread, NULL) == 0);
  assert(opened >= 0 && opened != next && (fcntl(opened, F_GETFD) & FD_CLOEXEC));
  struct stat st;
  assert(fstat(reader, &st) == 0 && st.st_size == 0);
  char buf[4];
  assert(pread(next, buf, 4, 0) == 4 && !memcmp(buf, "keep", 4));
  close(opened);
  close(next);
  close(reader);
  close(source);
  unlink(path);
  puts("done");
}
