// SPDX-License-Identifier: GPL-3.0-or-later

#include "netfs.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <memory>
#include <new>

#include "darwin.h"
#include "log.h"
#include "netfs_wire.h"
#include "path.h"
#include "shm.h"

namespace d = idroid::darwin;

namespace idroid::netfs {
namespace {

// When each directory was last listed: the path's hash (high 32 bits) and the time in ms.
constexpr size_t kListed = 8192;

struct Shared {
  shm::Lock lock;
  std::atomic<int> count{0};
  std::atomic<uint32_t> generation{1};
  char socket[108]{};
  Volume volumes[kMaxVolumes]{};
  std::atomic<uint64_t> listed[kListed]{};
};
Shared* g;

// A directory's listing serves lookups for this long; one that is read is listed anew sooner.
constexpr uint32_t kLookMs = 5000, kReadMs = 1000;

int64_t now_ms() {
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000ll + t.tv_nsec / 1000000;
}

bool below(const char* p, const char* base, size_t len) {
  return len && !strncmp(p, base, len) && (!p[len] || p[len] == '/');
}

bool all(int fd, void* p, size_t n, bool out) {
  for (auto* at = static_cast<char*>(p); n;) {
    ssize_t r = out ? send(fd, at, n, MSG_NOSIGNAL) : recv(fd, at, n, 0);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    at += r;
    n -= static_cast<size_t>(r);
  }
  return true;
}

// Returns a Linux errno. A connection for each request: nothing to keep over a fork, and
// requests of several threads wait for the server side by side.
int ask_client(NetfsRequest& q, uint64_t* v, char* text, size_t* len) {
  const size_t cap = len ? *len : 0;
  if (len) *len = 0;
  q.magic = NETFS_MAGIC;
  sockaddr_un un{};
  un.sun_family = AF_UNIX;
  memcpy(un.sun_path, g->socket, sizeof un.sun_path);
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return errno;
  NetfsReply a{};
  int e = EIO;
  if (connect(fd, reinterpret_cast<sockaddr*>(&un), sizeof un) == 0 && all(fd, &q, sizeof q, true) &&
      all(fd, &a, sizeof a, false) && a.magic == NETFS_MAGIC) {
    e = a.err;
    if (v) v[0] = a.v[0], v[1] = a.v[1];
    if (text && a.bytes <= cap) {
      if (!all(fd, text, a.bytes, false)) e = EIO;
      else *len = a.bytes;
    } else if (a.bytes && e == 0) {
      e = ERANGE;
    }
  }
  close(fd);
  return e;
}

int ask_path(uint32_t op, const char* a, const char* b, uint32_t flags, uint64_t off = 0, uint64_t len = 0,
             uint64_t* v = nullptr) {
  NetfsRequest q{};
  q.op = op;
  q.flags = flags;
  q.off = off;
  q.len = len;
  if (strlen(a) >= kNetfsString || (b && strlen(b) >= kNetfsString)) return ENAMETOOLONG;
  strcpy(q.s[0], a);
  if (b) strcpy(q.s[1], b);
  return ask_client(q, v, nullptr, nullptr);
}

uint32_t hash(const char* s, size_t n) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < n; ++i) h = (h ^ static_cast<uint8_t>(s[i])) * 16777619u;
  return h ? h : 1;
}

void list(const char* dir, size_t n, uint32_t max_age) {
  const uint32_t h = hash(dir, n), now = static_cast<uint32_t>(now_ms());
  std::atomic<uint64_t>& slot = g->listed[h % kListed];
  const uint64_t was = slot.load(std::memory_order_acquire);
  if (was >> 32 == h && now - static_cast<uint32_t>(was) < max_age) return;
  char p[path::kMax];
  memcpy(p, dir, n);
  p[n] = 0;
  // Failed or not, it is not asked for again at once: what was listed before stays.
  if (int e = ask_path(kNetfsList, p, nullptr, 0)) ILOG(kPath, "netfs: list %s: %d", p, e);
  slot.store(static_cast<uint64_t>(h) << 32 | static_cast<uint32_t>(now_ms()), std::memory_order_release);
}

bool state_of(int fd, NetfsState* s) {
  return fd >= 0 && fgetxattr(fd, NETFS_STATE_ATTR, s, sizeof *s) == static_cast<ssize_t>(sizeof *s);
}

bool path_of(int fd, char* out) {
  char link[40];
  snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
  ssize_t n = readlink(link, out, path::kMax - 1);
  if (n <= 0) return false;
  out[n] = 0;
  return of_host(out) != nullptr;
}

// Whether the part of the file is here: no hole in it. By a description of its own, as a
// search moves the offset.
bool have(int fd, uint64_t off, uint64_t end) {
  char link[40];
  snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
  int own = open(link, O_RDONLY | O_CLOEXEC);
  if (own < 0) return false;
  off_t hole = lseek(own, static_cast<off_t>(off), SEEK_HOLE);
  close(own);
  return hole >= 0 && static_cast<uint64_t>(hole) >= end;
}

// Whether a process of the guest's has a file of the volume open, as XNU asks before it
// unmounts. Directories do not count: Finder watches those (O_EVTONLY), and that holds nothing.
bool in_use(const Volume& v) {
  DIR* procs = opendir("/proc");
  if (!procs) return false;
  bool found = false;
  while (dirent* p = found ? nullptr : readdir(procs)) {
    if (p->d_name[0] < '0' || p->d_name[0] > '9') continue;
    char dir[64];
    snprintf(dir, sizeof dir, "/proc/%.20s/fd", p->d_name);
    DIR* fds = opendir(dir);
    if (!fds) continue;
    while (dirent* f = found ? nullptr : readdir(fds)) {
      char link[path::kMax];
      ssize_t n = readlinkat(dirfd(fds), f->d_name, link, sizeof link - 1);
      if (n <= 0) continue;
      link[n] = 0;
      struct stat st;
      // The client has files open too, in its own name: only while it moves them.
      found = below(link, v.host, v.host_len) && fstatat(dirfd(fds), f->d_name, &st, 0) == 0 && S_ISREG(st.st_mode);
    }
    closedir(fds);
  }
  closedir(procs);
  return found;
}

}  // namespace

void init(const char* program) {
  if (!program) return;
  char home[path::kMax], up[path::kMax];
  snprintf(up, sizeof up, "%s/..", path::root());
  if (!realpath(up, home)) return;
  auto* s = new (shm::alloc(sizeof(Shared))) Shared{};
  if (snprintf(s->socket, sizeof s->socket, "%s/.netfs.sock", home) >= static_cast<int>(sizeof s->socket)) {
    logf("ikernel: no network volumes: %s is too long a path", home);
    return;
  }
  strncat(home, "/.netfs", sizeof home - strlen(home) - 1);
  pid_t pid = fork();
  if (pid == 0) {
    for (int fd = 3; fd < 1024; ++fd) close(fd);
    execl(program, program, s->socket, home, static_cast<char*>(nullptr));
    _exit(127);
  }
  if (pid > 0) g = s;
}

bool enabled() { return g != nullptr; }
bool any() { return g && g->count.load(std::memory_order_relaxed) > 0; }
uint32_t generation() { return g ? g->generation.load(std::memory_order_acquire) : 0; }

const Volume* volume(int i) { return any() && g->volumes[i].used ? &g->volumes[i] : nullptr; }

const Volume* of_guest(const char* guest) {
  if (!any() || !guest) return nullptr;
  for (const Volume& v : g->volumes)
    if (v.used && below(guest, v.on, v.on_len)) return &v;
  return nullptr;
}

const Volume* of_host(const char* host) {
  if (!any() || !host) return nullptr;
  for (const Volume& v : g->volumes)
    if (v.used && below(host, v.host, v.host_len)) return &v;
  return nullptr;
}

int mount(const NetfsMountArgs& m, const char* on, uint32_t flags, uint32_t uid, uint32_t gid) {
  if (!g) return d::ENOTSUP_;
  auto q = std::make_unique<NetfsRequest>();
  q->op = kNetfsMount;
  q->port = m.port;
  const char* from[] = {m.server, m.share, m.user, m.password};
  for (int i = 0; i < kNetfsStrings; ++i) {
    if (!memchr(from[i], 0, kNetfsString)) return d::EINVAL_;
    strcpy(q->s[i], from[i]);
  }
  if (strlen(on) >= sizeof(Volume::on)) return d::ENAMETOOLONG_;
  if (of_guest(on) && !strcmp(of_guest(on)->on, on)) return d::EBUSY_;
  char dir[sizeof(Volume::host)];
  size_t len = sizeof dir - 1;
  int e = ask_client(*q, nullptr, dir, &len);
  wipe(q->s[3], kNetfsString);
  if (e) return d::err(e);
  dir[len] = 0;
  shm::Hold h(g->lock);
  for (int i = 0; i < kMaxVolumes; ++i) {
    Volume& v = g->volumes[i];
    if (v.used) continue;
    strcpy(v.on, on);
    strcpy(v.host, dir);
    snprintf(v.from, sizeof v.from, "//%.200s%s%.400s/%.400s", m.user, m.user[0] ? "@" : "", m.server, m.share);
    v.on_len = strlen(v.on);
    v.host_len = len;
    v.uid = uid;
    v.gid = gid;
    v.flags = flags;
    v.space_at = 0;
    // Never the same twice in a row: whoever remembers a file by its volume's number.
    const uint32_t gen = g->generation.load();
    v.fsid = static_cast<int32_t>(0x1000100u + (gen & 0xFFFF) * kMaxVolumes + static_cast<uint32_t>(i));
    std::atomic_thread_fence(std::memory_order_release);
    v.used = true;
    g->count.fetch_add(1);
    g->generation.fetch_add(1);
    logf("ikernel: network volume on %s", on);
    return 0;
  }
  ask_path(kNetfsUnmount, dir, nullptr, 1);
  return d::ENOSPC_;
}

int unmount(const char* on, bool force) {
  const Volume* found = of_guest(on);
  if (!found || strcmp(found->on, on)) return d::EINVAL_;
  Volume& v = const_cast<Volume&>(*found);
  if (!force && in_use(v)) return d::EBUSY_;
  if (int e = ask_path(kNetfsUnmount, v.host, nullptr, force)) return d::err(e);
  shm::Hold h(g->lock);
  if (v.used) {
    v.used = false;
    g->count.fetch_sub(1);
    g->generation.fetch_add(1);
  }
  logf("ikernel: network volume on %s is gone", v.on);
  // The directory made for it, if it is one of those and empty.
  char point[path::kMax];
  if (!strncmp(v.on, "/Volumes/", 9) && !path::resolve(v.on, false, point)) rmdir(point);
  return 0;
}

int ask(const void* request, char* text, size_t* len) {
  if (!g) return d::ENOTSUP_;
  auto q = std::make_unique<NetfsRequest>();
  memcpy(q.get(), request, sizeof *q);
  if (q->magic != NETFS_MAGIC || (q->op != kNetfsSession && q->op != kNetfsShares)) return d::EINVAL_;
  for (auto& s : q->s)
    if (!memchr(s, 0, sizeof s)) return d::EINVAL_;
  int e = ask_client(*q, nullptr, text, len);
  wipe(q->s[3], kNetfsString);
  return e ? d::err(e) : 0;
}

void look(const char* host) {
  const Volume* v = of_host(host);
  if (!v || !host[v->host_len]) return;
  const char* end = strrchr(host, '/');
  list(host, static_cast<size_t>(end - host), kLookMs);
}

void look_into(const char* host) {
  if (of_host(host)) list(host, strlen(host), kReadMs);
}

int opening(const char* host, int* flags) {
  if (!of_host(host)) return 0;
  struct stat st;
  if (lstat(host, &st) != 0) {
    if (errno != ENOENT || !(*flags & O_CREAT)) return 0;
    int e = ask_path(kNetfsCreate, host, nullptr, (*flags & O_EXCL) ? 1 : 0);
    if (e) return d::err(e);
    *flags &= ~(O_CREAT | O_EXCL);
    return 0;
  }
  if (S_ISDIR(st.st_mode)) look_into(host);
  if ((*flags & O_TRUNC) && (*flags & O_ACCMODE) != O_RDONLY && !((*flags & O_EXCL) && (*flags & O_CREAT)))
    if (int e = ask_path(kNetfsChange, host, nullptr, 1)) return d::err(e);
  return 0;
}

int reading(int fd, int64_t off, uint64_t len) {
  NetfsState s;
  if (!len || !state_of(fd, &s) || s.state != kNetfsRemote) return 0;
  if (off < 0) off = lseek(fd, 0, SEEK_CUR);
  if (off < 0 || static_cast<uint64_t>(off) >= s.size) return 0;
  const uint64_t at = static_cast<uint64_t>(off), end = len > s.size - at ? s.size : at + len;
  if (have(fd, at, end)) return 0;
  char p[path::kMax];
  if (!path_of(fd, p)) return d::EIO_;
  int e = ask_path(kNetfsFetch, p, nullptr, 0, at, end - at);
  return e ? d::err(e) : 0;
}

int changing(int fd, bool mapped, bool empty) {
  NetfsState s;
  if (!state_of(fd, &s) || (s.state == kNetfsDirty && !mapped)) return 0;
  char p[path::kMax];
  if (!path_of(fd, p)) return 0;
  int e = ask_path(kNetfsChange, p, nullptr, (mapped ? 2 : 0) | (empty ? 1 : 0));
  return e ? d::err(e) : 0;
}

int flush(int fd) {
  NetfsState s;
  if (!state_of(fd, &s) || s.state == kNetfsRemote) return 0;
  char p[path::kMax];
  if (s.state == kNetfsClean) {
    // Written as it was being sent: its date says so.
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_mtim.tv_sec * 1000000000ll + st.st_mtim.tv_nsec == s.mtime) return 0;
    if (!path_of(fd, p)) return 0;
    if (int e = ask_path(kNetfsChange, p, nullptr, 0)) return d::err(e);
  } else if (!path_of(fd, p)) {
    return 0;
  }
  int e = ask_path(kNetfsFlush, p, nullptr, 0);
  return e ? d::err(e) : 0;
}

void closing(int fd) {
  const int fl = fcntl(fd, F_GETFL);
  if (fl >= 0 && !(fl & O_PATH) && (fl & O_ACCMODE) != O_RDONLY) flush(fd);
}

int whole(const char* host) {
  if (!of_host(host)) return 0;
  struct stat st;
  if (stat(host, &st) != 0 || !S_ISREG(st.st_mode) || !st.st_size) return 0;
  int e = ask_path(kNetfsFetch, host, nullptr, 0, 0, static_cast<uint64_t>(st.st_size));
  return e ? d::err(e) : 0;
}

void dated(const char* host) {
  if (of_host(host)) ask_path(kNetfsSetTime, host, nullptr, 0);
}
void dated(int fd) {
  char p[path::kMax];
  if (path_of(fd, p)) dated(p);
}

int call(uint32_t op, const char* a, const char* b, uint32_t flags) {
  int e = ask_path(op, a, b, flags);
  return e ? d::err(e) : 0;
}

void space(const Volume& cv, uint64_t* total, uint64_t* avail) {
  Volume& v = const_cast<Volume&>(cv);
  const int64_t now = now_ms();
  if (!v.space_at || now - v.space_at > 10000) {
    uint64_t s[2];
    if (ask_path(kNetfsSpace, v.host, nullptr, 0, 0, 0, s) == 0) v.total = s[0], v.avail = s[1];
    v.space_at = now;
  }
  *total = v.total;
  *avail = v.avail;
}

}  // namespace idroid::netfs
