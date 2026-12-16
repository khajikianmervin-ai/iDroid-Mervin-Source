// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <errno.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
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

static void record_lock(int fd, const char *path, int source) {
  int second = open(path, O_SHLOCK | O_RDONLY);
  assert(second >= 0);
  struct flock lock = {.l_type = F_RDLCK, .l_whence = SEEK_SET, .l_start = 64, .l_len = 32};
  assert(!fcntl(fd, F_SETLK, &lock));
  int ready[2], done[2];
  assert(!pipe(ready) && !pipe(done));
  pid_t child = fork();
  assert(child >= 0);
  char byte;
  if (!child) {
    lock.l_start = 0;
    assert(!fcntl(fd, F_SETLK, &lock));
    assert(write(ready[1], "r", 1) == 1 && read(done[0], &byte, 1) == 1);
    lock.l_start = 64;
    lock.l_type = F_WRLCK;
    assert(!fcntl(fd, F_GETLK, &lock));
    assert(lock.l_type == F_RDLCK && lock.l_pid == getppid());
    _exit(0);
  }
  assert(read(ready[0], &byte, 1) == 1);
  int slot = dup(source);
  assert(slot >= 0 && !close(slot));
  for (int i = 0; i < 4; ++i) {
    assert(open(path, O_RDWR | O_EXLOCK | O_NONBLOCK) < 0 && errno == EWOULDBLOCK);
    assert(write(slot, "x", 1) < 0 && errno == EBADF);
    assert(dup2(source, slot) == slot && !close(slot));
  }
  lock.l_start = 0;
  lock.l_type = F_WRLCK;
  assert(!fcntl(fd, F_GETLK, &lock));
  assert(lock.l_type == F_RDLCK && lock.l_pid == child);
  assert(write(done[1], "d", 1) == 1);
  int status;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
  close(second);
  for (int i = 0; i < 2; ++i) {
    close(ready[i]);
    close(done[i]);
  }
}

static void *fifo_reader(void *name) {
  int fd = open(name, O_RDONLY | O_SHLOCK);
  assert(fd >= 0);
  close(fd);
  return NULL;
}

extern char **environ;

static void setexec_race(const char *program, char *path, int source) {
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    alarm(5);
    int dest = dup(source);
    assert(dest >= 0);
    close(dest);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, writer, path));
    usleep(50000);
    pid_t group = getpgrp();
    assert(group != getpid());
    posix_spawn_file_actions_t actions;
    assert(!posix_spawn_file_actions_init(&actions));
    assert(!posix_spawn_file_actions_adddup2(&actions, source, dest));
    posix_spawnattr_t attr;
    assert(!posix_spawnattr_init(&attr));
    assert(!posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETEXEC | POSIX_SPAWN_SETPGROUP));
    assert(!posix_spawnattr_setpgroup(&attr, 0));
    char *args[] = {(char *)program, "unexpected", NULL};
    pid_t pid;
    int error = posix_spawn(&pid, program, &actions, &attr, args, environ);
    _exit(error == EBUSY && getpgrp() == group ? 0 : 1);
  }
  int status;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
}

int main(int argc, char **argv) {
  if (argc > 1) return 1;
  char path[] = "/tmp/openlock.XXXXXX", other[] = "/tmp/other.XXXXXX";
  int reader = mkstemp(path), source = mkstemp(other);
  assert(reader >= 0 && source >= 0);
  unlink(other);
  assert(write(reader, "old", 3) == 3 && write(source, "keep", 4) == 4);
  record_lock(reader, path, source);
  assert(flock(reader, LOCK_SH) == 0);
  setexec_race(argv[0], path, source);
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
    // A fork while the second reader waits must not carry its
    // eventual shared lock into the child.
    int holder = open(path, O_RDWR | O_EXLOCK);
    assert(holder >= 0);
    assert(!pthread_create(&thread, NULL, fifo_reader, path));
    int gate[2];
    assert(!pipe(gate));
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
      close(holder);
      close(gate[1]);
      char byte;
      assert(read(gate[0], &byte, 1) == 1);
      _exit(0);
    }
    close(gate[0]);
    assert(!flock(holder, LOCK_UN));
    assert(!pthread_join(thread, NULL));
    assert(!flock(holder, LOCK_EX | LOCK_NB));
    close(holder);
    assert(write(gate[1], "x", 1) == 1);
    close(gate[1]);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    alarm(0);
    puts("FIFO rendezvous and independent close: ok");
    unlink(path);
  } else {
    assert(errno == EACCES || errno == EPERM);
    close(source);
  }
  puts("done");
}
