// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <errno.h>
#include <sys/wait.h>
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

static void record_lock(int fd, const char *path) {
  struct flock lock = {.l_type = F_RDLCK, .l_whence = SEEK_SET};
  assert(!fcntl(fd, F_SETLK, &lock));
  int second = open(path, O_SHLOCK | O_RDONLY);
  assert(second >= 0);
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    lock.l_type = F_WRLCK;
    assert(!fcntl(fd, F_GETLK, &lock));
    assert(lock.l_type == F_RDLCK && lock.l_pid == getppid());
    _exit(0);
  }
  int status;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
  close(second);
}

static void *fifo_reader(void *name) {
  int fd = open(name, O_RDONLY | O_SHLOCK);
  assert(fd >= 0);
  close(fd);
  return NULL;
}

int main(void) {
  char path[] = "/tmp/openlock.XXXXXX", other[] = "/tmp/other.XXXXXX";
  int reader = mkstemp(path), source = mkstemp(other);
  assert(reader >= 0 && source >= 0);
  unlink(other);
  assert(write(reader, "old", 3) == 3 && write(source, "keep", 4) == 4);
  record_lock(reader, path);
  assert(flock(reader, LOCK_SH) == 0);
  int next = dup(source);
  assert(next >= 0);
  close(next);
  pthread_t thread;
  assert(pthread_create(&thread, NULL, writer, path) == 0);
  // Give the writer a chance to enter flock. Whether it has started or
  // not, replacing the next free number must never redirect its truncate.
  usleep(50000);
  int replaced = dup2(source, next);
  assert(replaced == next || (replaced < 0 && errno == EBADF));
  assert(flock(reader, LOCK_UN) == 0);
  assert(pthread_join(thread, NULL) == 0);
  assert(opened >= 0 && (replaced < 0 || opened != next) && (fcntl(opened, F_GETFD) & FD_CLOEXEC));
  struct stat st;
  assert(fstat(reader, &st) == 0 && st.st_size == 0);
  char buf[4];
  assert(pread(source, buf, 4, 0) == 4 && !memcmp(buf, "keep", 4));
  close(opened);
  if (replaced >= 0) close(next);
  close(reader);
  unlink(path);
  if (mkfifo(path, 0600) == 0) {
    alarm(5);
    assert(!pthread_create(&thread, NULL, fifo_reader, path));
    usleep(20000);
    assert(!close(source));
    int peer = open(path, O_WRONLY | O_SHLOCK);
    assert(peer >= 0 && !pthread_join(thread, NULL));
    close(peer);
    alarm(0);
    puts("FIFO rendezvous and independent close: ok");
    unlink(path);
  } else {
    assert(errno == EACCES || errno == EPERM);
    close(source);
  }
  puts("done");
}
