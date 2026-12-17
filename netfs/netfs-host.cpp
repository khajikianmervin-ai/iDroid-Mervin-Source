// SPDX-License-Identifier: GPL-3.0-or-later

// The SMB client of the guest's network volumes (kernel/netfs_wire.h), on libsmb2. ikernel
// starts it (--netfs-host) and it ends with the system. It keeps one shadow directory for each
// mounted share, and is asked over a local socket by whichever guest process needs something.
//
// netfs-host SOCKET DIR: listens on SOCKET, keeps the shadows in DIR.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <smb2/smb2.h>
#include <smb2/libsmb2.h>
#include <smb2/libsmb2-raw.h>
#include <smb2/libsmb2-share-enum.h>

#include "netfs_wire.h"

namespace {

void say(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  fputs("netfs-host: ", stderr);
  vfprintf(stderr, fmt, ap);
  fputc('\n', stderr);
  va_end(ap);
}

struct Login {
  std::string server, share, user, password;
  uint32_t port = 0;
};

int64_t ns(const timespec& t) { return t.tv_sec * 1000000000ll + t.tv_nsec; }
int64_t ns_of(const smb2_stat_64& s) {
  return static_cast<int64_t>(s.smb2_mtime) * 1000000000ll + static_cast<int64_t>(s.smb2_mtime_nsec);
}
int64_t now_ms() {
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000ll + t.tv_nsec / 1000000;
}

// Runs the context's socket until *done, or the connection fails.
int pump(smb2_context* c, const std::function<bool()>& done) {
  while (!done()) {
    pollfd p{smb2_get_fd(c), static_cast<short>(smb2_which_events(c)), 0};
    if (p.fd < 0) return -ENOTCONN;
    if (poll(&p, 1, 1000) < 0 && errno != EINTR) return -errno;
    if (smb2_service(c, p.revents) < 0) return -ENOTCONN;
  }
  return 0;
}

// One connection to a share. Not for two threads at once: the caller holds `lock`.
class Link {
 public:
  std::mutex lock;

  explicit Link(Login l) : login_(std::move(l)) {}
  ~Link() { drop(); }

  // 0 or -errno. EACCES: the name or password.
  int up() {
    if (c_) return 0;
    if (failed_ && now_ms() - failed_ < 5000) return -ETIMEDOUT;  // not every caller waits for it
    c_ = smb2_init_context();
    if (!c_) return -ENOMEM;
    smb2_set_timeout(c_, 20);
    smb2_set_security_mode(c_, SMB2_NEGOTIATE_SIGNING_ENABLED);
    smb2_set_authentication(c_, SMB2_SEC_NTLMSSP);
    const bool guest = login_.user.empty();
    // For 3.1.1 libsmb2 signs the first request to a share, also where a guest has no key to sign
    // with, and the server refuses it.
    if (guest) smb2_set_version(c_, SMB2_VERSION_0302);
    // "domain;user" as in an address, or "domain\\user" as on Windows.
    const size_t cut = login_.user.find_first_of(";\\");
    if (cut != std::string::npos) smb2_set_domain(c_, login_.user.substr(0, cut).c_str());
    smb2_set_user(c_, guest ? "guest" : login_.user.c_str() + (cut == std::string::npos ? 0 : cut + 1));
    smb2_set_password(c_, login_.password.c_str());
    std::string server = login_.server;
    if (login_.port) server += ":" + std::to_string(login_.port);
    int r = smb2_connect_share(c_, server.c_str(), login_.share.c_str(), nullptr);
    if (r < 0) {
      const uint32_t nt = static_cast<uint32_t>(smb2_get_nterror(c_));
      say("cannot connect: %s (%#x): %s", strerror(-r), nt, smb2_get_error(c_));
      drop();
      // Refused for who is asking, whichever way the server puts it.
      if (nt == SMB2_STATUS_LOGON_FAILURE || nt == SMB2_STATUS_ACCESS_DENIED || r == -ECONNREFUSED) {
        if (nt) return -EACCES;
      }
      failed_ = now_ms();
      return r;
    }
    failed_ = 0;
    return 0;
  }
  void drop() {
    if (c_) smb2_destroy_context(c_);
    c_ = nullptr;
    ++generation;
  }
  smb2_context* get() { return c_; }

  // Runs `f` (which returns >= 0 or -errno), connecting first, and once more where the
  // connection turns out to be gone.
  template <typename F>
  int run(F f) {
    for (int again = 0;; ++again) {
      int r = up();
      if (r < 0) return r;
      r = f(c_);
      if (r >= 0) return r;
      switch (-r) {
        case EIO:
          if (smb2_get_fd(c_) >= 0 && smb2_echo(c_) >= 0) return r;
          [[fallthrough]];
        case ENOTCONN: case ECONNRESET: case EPIPE: case ETIMEDOUT: case ENETRESET: case ECONNABORTED: case EBADF:
          drop();
          if (again) return r;
          continue;
        default: return r;
      }
    }
  }
  unsigned generation = 0;

 private:
  Login login_;
  smb2_context* c_ = nullptr;
  int64_t failed_ = 0;
};

constexpr uint64_t kChunk = 1 << 20;  // fetched at a time, and the holes' alignment
constexpr int kInFlight = 8;
constexpr uint64_t kKeepFree = 512ull << 20;  // left free on this device

struct Open {  // a file being read, kept open on the server between fetches
  smb2fh* fh = nullptr;
  unsigned generation = 0;
  uint64_t next = 0;   // where the last fetch ended
  uint64_t ahead = kChunk;
  int64_t used = 0;
};

struct Mount {
  std::string dir;  // the shadow
  Link meta, data;
  std::mutex tree;             // the shadow's entries, against a listing
  std::mutex files_lock;       // the maps below
  std::map<std::string, std::shared_ptr<std::mutex>> busy;  // by path: one transfer at a time
  std::map<std::string, Open> open;                         // data.lock
  std::map<std::string, int64_t> dirty;                     // path -> since when, ms
  std::map<std::string, int64_t> mapped;                    // path -> date when last sent

  explicit Mount(const Login& l) : meta(l), data(l) {}
  std::shared_ptr<std::mutex> file(const std::string& p) {
    std::lock_guard<std::mutex> h(files_lock);
    auto& m = busy[p];
    if (!m) m = std::make_shared<std::mutex>();
    return m;
  }
  // The server's name for a host path.
  std::string remote(const std::string& p) const { return p.size() > dir.size() ? p.substr(dir.size() + 1) : ""; }
};

std::mutex g_lock;
std::vector<std::shared_ptr<Mount>> g_mounts;
std::string g_dir;
int g_next = 0;

std::shared_ptr<Mount> mount_of(const std::string& p) {
  std::lock_guard<std::mutex> h(g_lock);
  for (auto& m : g_mounts)
    if (!p.compare(0, m->dir.size(), m->dir) && (p.size() == m->dir.size() || p[m->dir.size()] == '/')) return m;
  return nullptr;
}

bool get_state(const char* p, NetfsState* s) {
  return lgetxattr(p, NETFS_STATE_ATTR, s, sizeof *s) == sizeof *s;
}
bool get_state(int fd, NetfsState* s) { return fgetxattr(fd, NETFS_STATE_ATTR, s, sizeof *s) == sizeof *s; }
int set_state(int fd, uint8_t st, uint64_t size, int64_t mtime) {
  NetfsState s{};
  s.state = st;
  s.size = size;
  s.mtime = mtime;
  return fsetxattr(fd, NETFS_STATE_ATTR, &s, sizeof s, 0) ? -errno : 0;
}
void set_date(int fd, int64_t mtime) {
  timespec t[2] = {{0, UTIME_OMIT}, {static_cast<time_t>(mtime / 1000000000), static_cast<long>(mtime % 1000000000)}};
  futimens(fd, t);
}

void remove_tree(const std::string& p, bool self) {
  if (DIR* d = opendir(p.c_str())) {
    while (dirent* e = readdir(d)) {
      if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
      std::string c = p + "/" + e->d_name;
      struct stat st;
      if (lstat(c.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) remove_tree(c, true);
      else unlink(c.c_str());
    }
    closedir(d);
  }
  if (self) rmdir(p.c_str());
}

// Makes the shadow's entry what the server says it is. A file changed here stays as it is.
int place(const std::string& p, const smb2_stat_64& r) {
  struct stat st;
  bool there = lstat(p.c_str(), &st) == 0;
  if (r.smb2_type == SMB2_TYPE_DIRECTORY) {
    if (there && !S_ISDIR(st.st_mode)) { unlink(p.c_str()); there = false; }
    if (!there) {
      if (mkdir(p.c_str(), 0700) != 0) return -errno;
      timespec t[2] = {{0, UTIME_OMIT}, {static_cast<time_t>(r.smb2_mtime), static_cast<long>(r.smb2_mtime_nsec)}};
      utimensat(AT_FDCWD, p.c_str(), t, 0);
    }
    return 0;
  }
  if (there && S_ISDIR(st.st_mode)) { remove_tree(p, true); there = false; }
  NetfsState s;
  const int64_t mtime = ns_of(r);
  if (there && get_state(p.c_str(), &s) && (s.state == kNetfsDirty || (s.size == r.smb2_size && s.mtime == mtime)))
    return 0;
  int fd = open(p.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0700);
  if (fd < 0) return -errno;
  int e = 0;
  // Marked before it is emptied: whoever reads it meanwhile asks for it.
  if ((e = set_state(fd, r.smb2_size ? kNetfsRemote : kNetfsClean, r.smb2_size, mtime)) == 0 &&
      (ftruncate(fd, 0) != 0 || ftruncate(fd, static_cast<off_t>(r.smb2_size)) != 0))
    e = -errno;
  set_date(fd, mtime);
  close(fd);
  return e;
}

bool hidden_name(const char* n) { return !strcmp(n, ".") || !strcmp(n, "..") || strchr(n, '/') || !*n; }

int list(Mount& m, const std::string& p) {
  struct Entry { std::string name; smb2_stat_64 st; };
  std::vector<Entry> all;
  {
    std::lock_guard<std::mutex> h(m.meta.lock);
    int r = m.meta.run([&](smb2_context* c) {
      all.clear();
      smb2dir* d = smb2_opendir(c, m.remote(p).c_str());
      if (!d) { int e = nterror_to_errno(static_cast<uint32_t>(smb2_get_nterror(c))); return e ? -e : -ENOTCONN; }
      while (smb2dirent* e = smb2_readdir(c, d))
        if (!hidden_name(e->name)) all.push_back({e->name, e->st});
      smb2_closedir(c, d);
      return 0;
    });
    if (r < 0) return r;
  }
  std::lock_guard<std::mutex> h(m.tree);
  std::set<std::string> names;
  for (auto& e : all) {
    names.insert(e.name);
    if (int r = place(p + "/" + e.name, e.st); r < 0) say("cannot make an entry: %s", strerror(-r));
  }
  if (DIR* d = opendir(p.c_str())) {
    while (dirent* e = readdir(d)) {
      if (hidden_name(e->d_name) || names.count(e->d_name)) continue;
      std::string c = p + "/" + e->d_name;
      NetfsState s;
      struct stat st;
      if (lstat(c.c_str(), &st) != 0) continue;
      if (S_ISDIR(st.st_mode)) remove_tree(c, true);
      // No state: being made here right now. Dirty: not sent yet.
      else if (get_state(c.c_str(), &s) && s.state != kNetfsDirty) unlink(c.c_str());
    }
    closedir(d);
  }
  return 0;
}

// Several reads or writes of one file under way together. Held by each of them: a connection
// that fails ends them later than whoever asked.
struct Batch {
  int pending = 0, error = 0;
  std::vector<uint8_t> buf;
};
struct Piece {
  std::shared_ptr<Batch> batch;
  uint32_t want;
};
void piece_done(smb2_context*, int status, void*, void* data) {
  auto* p = static_cast<Piece*>(data);
  --p->batch->pending;
  if (status < 0) p->batch->error = status;
  else if (static_cast<uint32_t>(status) != p->want && !p->batch->error) p->batch->error = -EIO;
  delete p;
}

// Moves [off, end) of the file between the server and fd, as fast as the link allows.
int transfer(smb2_context* c, smb2fh* fh, int fd, uint64_t off, uint64_t end, bool sending) {
  uint32_t most = sending ? smb2_get_max_write_size(c) : smb2_get_max_read_size(c);
  const uint32_t step = static_cast<uint32_t>(std::min<uint64_t>(most ? most : 65536, kChunk));
  auto b = std::make_shared<Batch>();
  auto& buf = b->buf;
  buf.resize(static_cast<size_t>(std::min<uint64_t>(end - off, uint64_t(step) * kInFlight)));
  while (off < end) {
    const uint64_t round = std::min<uint64_t>(end - off, buf.size());
    if (sending)
      for (uint64_t at = 0; at < round;) {
        ssize_t n = pread(fd, buf.data() + at, round - at, static_cast<off_t>(off + at));
        if (n < 0) return -errno;
        if (n == 0) { memset(buf.data() + at, 0, round - at); break; }  // shortened meanwhile
        at += static_cast<uint64_t>(n);
      }
    b->error = 0;
    for (uint64_t at = 0; at < round; at += step) {
      const uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(step, round - at));
      auto* p = new Piece{b, n};
      ++b->pending;
      int r = sending ? smb2_pwrite_async(c, fh, buf.data() + at, n, off + at, piece_done, p)
                      : smb2_pread_async(c, fh, buf.data() + at, n, off + at, piece_done, p);
      if (r < 0) { --b->pending; delete p; b->error = r; break; }
    }
    int r = pump(c, [&] { return b->pending == 0; });
    if (r < 0) return r;
    if (b->error) return b->error;
    if (!sending)
      for (uint64_t at = 0; at < round;) {
        ssize_t n = pwrite(fd, buf.data() + at, round - at, static_cast<off_t>(off + at));
        if (n < 0) return -errno;
        at += static_cast<uint64_t>(n);
      }
    off += round;
  }
  return 0;
}

int failed(smb2_context* c) {
  int e = nterror_to_errno(static_cast<uint32_t>(smb2_get_nterror(c)));
  return e ? -e : smb2_get_fd(c) < 0 ? -ENOTCONN : -EIO;
}

// The date of a file or directory on the server; what else there is to set stays.
int set_remote_date(smb2_context* c, const std::string& name, int64_t mtime, bool dir) {
  smb2_create_request q{};
  q.impersonation_level = SMB2_IMPERSONATION_IMPERSONATION;
  q.desired_access = SMB2_FILE_WRITE_ATTRIBUTES | SMB2_FILE_READ_ATTRIBUTES;
  q.share_access = SMB2_FILE_SHARE_READ | SMB2_FILE_SHARE_WRITE | SMB2_FILE_SHARE_DELETE;
  q.create_disposition = SMB2_FILE_OPEN;
  q.create_options = dir ? SMB2_FILE_DIRECTORY_FILE : SMB2_FILE_NON_DIRECTORY_FILE;
  std::string path = name;
  std::replace(path.begin(), path.end(), '/', '\\');
  q.name = path.c_str();
  struct Out { bool done = false; int status = 0; smb2_file_id id{}; };
  // Held until the call ends, which is after this function where the connection fails.
  auto call = [&](auto make, Out* got) {
    auto out = std::make_shared<Out>();
    auto* hold = new std::shared_ptr<Out>(out);
    smb2_pdu* p = make([](smb2_context*, int status, void* command, void* data) {
      auto* h = static_cast<std::shared_ptr<Out>*>(data);
      (*h)->done = true;
      (*h)->status = status;
      if (status == 0 && command) memcpy((*h)->id, static_cast<smb2_create_reply*>(command)->file_id, sizeof(smb2_file_id));
      delete h;
    }, hold);
    if (!p) { delete hold; return -ENOMEM; }
    smb2_queue_pdu(c, p);
    if (int r = pump(c, [&] { return out->done; }); r < 0) return r;
    if (got) memcpy(got->id, out->id, sizeof out->id);
    return out->status ? -nterror_to_errno(static_cast<uint32_t>(out->status)) : 0;
  };
  Out opened;
  if (int r = call([&](smb2_command_cb cb, void* d) { return smb2_cmd_create_async(c, &q, cb, d); }, &opened); r < 0) return r;
  // Zero on the wire leaves a date alone: 1601.
  const smb2_timeval keep{-11644473600ll, 0};
  smb2_file_basic_info info{};
  info.creation_time = info.last_access_time = info.change_time = keep;
  info.last_write_time.tv_sec = mtime / 1000000000;
  info.last_write_time.tv_usec = mtime % 1000000000 / 1000;
  smb2_set_info_request set{};
  set.info_type = SMB2_0_INFO_FILE;
  set.file_info_class = SMB2_FILE_BASIC_INFORMATION;
  set.input_data = &info;
  memcpy(set.file_id, opened.id, sizeof opened.id);
  // These replies carry no file's id: only their status is taken.
  struct Plain { bool done = false; int status = 0; };
  auto plain = [&](auto make) {
    auto out = std::make_shared<Plain>();
    auto* hold = new std::shared_ptr<Plain>(out);
    smb2_pdu* p = make([](smb2_context*, int status, void*, void* data) {
      auto* h = static_cast<std::shared_ptr<Plain>*>(data);
      (*h)->done = true;
      (*h)->status = status;
      delete h;
    }, hold);
    if (!p) { delete hold; return -ENOMEM; }
    smb2_queue_pdu(c, p);
    if (int r = pump(c, [&] { return out->done; }); r < 0) return r;
    return out->status ? -nterror_to_errno(static_cast<uint32_t>(out->status)) : 0;
  };
  const int r = plain([&](smb2_command_cb cb, void* d) { return smb2_cmd_set_info_async(c, &set, cb, d); });
  if (r == -ENOTCONN) return r;
  smb2_close_request cl{};
  memcpy(cl.file_id, opened.id, sizeof opened.id);
  const int closed = plain([&](smb2_command_cb cb, void* d) { return smb2_cmd_close_async(c, &cl, cb, d); });
  return r < 0 ? r : closed;
}

// data.lock held.
void forget_open(Mount& m, const std::string& p) {
  auto it = m.open.find(p);
  if (it == m.open.end()) return;
  if (it->second.fh && m.data.get() && it->second.generation == m.data.generation) smb2_close(m.data.get(), it->second.fh);
  m.open.erase(it);
}

// Fetches what [off, off+len) lacks. The file's own lock is held.
int fetch(Mount& m, const std::string& p, uint64_t off, uint64_t len, bool whole) {
  int fd = open(p.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) return -errno;
  std::unique_ptr<int, void (*)(int*)> closer(&fd, [](int* f) { close(*f); });
  NetfsState s;
  if (!get_state(fd, &s) || s.state != kNetfsRemote) return 0;
  const uint64_t size = s.size;
  std::lock_guard<std::mutex> h(m.data.lock);
  Open& o = m.open[p];
  uint64_t from = whole ? 0 : std::min(off, size), to = whole ? size : len > size - from ? size : from + len;
  if (!whole) {
    // Read from start to end: fetch further ahead each time.
    if (off <= o.next && off + 4 * kChunk > o.next) o.ahead = std::min<uint64_t>(o.ahead * 2, 16 * kChunk);
    else o.ahead = kChunk;
    to = std::max(to, std::min(size, from + o.ahead));
    from = from / kChunk * kChunk;
    to = std::min(size, (to + kChunk - 1) / kChunk * kChunk);
  }
  struct statvfs fs;
  if (fstatvfs(fd, &fs) == 0 && uint64_t(fs.f_bavail) * fs.f_frsize < kKeepFree + (to - from)) return -ENOSPC;
  int r = 0;
  for (uint64_t at = from; at < to && r == 0;) {
    // The holes are what is missing.
    off_t hole = lseek(fd, static_cast<off_t>(at), SEEK_HOLE);
    if (hole < 0 || static_cast<uint64_t>(hole) >= to) break;
    off_t data = lseek(fd, hole, SEEK_DATA);
    const uint64_t lo = static_cast<uint64_t>(hole), hi = data < 0 ? to : std::min<uint64_t>(to, static_cast<uint64_t>(data));
    r = m.data.run([&](smb2_context* c) {
      if (o.fh && o.generation != m.data.generation) o.fh = nullptr;
      if (!o.fh) {
        o.fh = smb2_open(c, m.remote(p).c_str(), O_RDONLY);
        o.generation = m.data.generation;
        if (!o.fh) return failed(c);
      }
      return transfer(c, o.fh, fd, lo, hi, false);
    });
    at = hi;
  }
  o.next = to;
  o.used = now_ms();
  if (r < 0) { say("cannot read a file: %s", strerror(-r)); return r; }
  // Its date is the server's whatever was written into it here.
  set_date(fd, s.mtime);
  if (off_t hole = lseek(fd, 0, SEEK_HOLE); hole >= 0 && static_cast<uint64_t>(hole) >= size) {
    set_state(fd, kNetfsClean, size, s.mtime);
    forget_open(m, p);
  }
  return 0;
}

// Sends a changed file. The file's own lock is held.
int send_file(Mount& m, const std::string& p) {
  int fd = open(p.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) {
    std::lock_guard<std::mutex> h(m.files_lock);
    m.dirty.erase(p);
    m.mapped.erase(p);
    return errno == ENOENT ? 0 : -errno;
  }
  std::unique_ptr<int, void (*)(int*)> closer(&fd, [](int* f) { close(*f); });
  NetfsState s;
  if (!get_state(fd, &s) || s.state != kNetfsDirty) return 0;
  struct stat st;
  if (fstat(fd, &st) != 0) return -errno;
  const int64_t mtime = ns(st.st_mtim);
  const uint64_t size = static_cast<uint64_t>(st.st_size);
  const std::string name = m.remote(p);
  smb2_stat_64 after{};
  std::lock_guard<std::mutex> h(m.data.lock);
  forget_open(m, p);
  int r = m.data.run([&](smb2_context* c) {
    smb2fh* fh = smb2_open(c, name.c_str(), O_WRONLY | O_CREAT);
    if (!fh) return failed(c);
    int e = size ? transfer(c, fh, fd, 0, size, true) : 0;
    if (e == 0) e = smb2_ftruncate(c, fh, size);
    if (e == -ENOTCONN) return e;
    int closed = smb2_close(c, fh);
    if (e == 0) e = closed;
    if (e < 0) return e;
    set_remote_date(c, name, mtime, false);
    return smb2_stat(c, name.c_str(), &after);
  });
  if (r < 0) { say("cannot send a file: %s", strerror(-r)); return r; }
  if (fstat(fd, &st) != 0 || ns(st.st_mtim) != mtime) return 0;  // changed meanwhile: again later
  set_state(fd, kNetfsClean, after.smb2_size, ns_of(after));
  std::lock_guard<std::mutex> f(m.files_lock);
  m.dirty.erase(p);
  if (auto it = m.mapped.find(p); it != m.mapped.end()) it->second = mtime;
  return 0;
}

int change(Mount& m, const std::string& p, uint32_t flags) {
  if (flags & 1) {
    int fd = open(p.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -errno;
    int r = set_state(fd, kNetfsDirty, 0, 0);
    if (r == 0 && ftruncate(fd, 0) != 0) r = -errno;
    close(fd);
    if (r < 0) return r;
  } else {
    if (int r = fetch(m, p, 0, 0, true); r < 0) return r;
    int fd = open(p.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -errno;
    NetfsState s{};
    get_state(fd, &s);
    int r = set_state(fd, kNetfsDirty, s.size, s.mtime);
    close(fd);
    if (r < 0) return r;
  }
  std::lock_guard<std::mutex> h(m.files_lock);
  m.dirty[p] = now_ms();
  if (flags & 2) m.mapped[p] = 0;
  return 0;
}

int send_all(Mount& m, bool idle_only) {
  std::vector<std::string> todo;
  {
    std::lock_guard<std::mutex> h(m.files_lock);
    for (auto& [p, last] : m.mapped) {
      struct stat st;
      if (stat(p.c_str(), &st) == 0 && ns(st.st_mtim) != last && !m.dirty.count(p)) {
        int fd = open(p.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        NetfsState s{};
        if (fd >= 0) {
          get_state(fd, &s);
          set_state(fd, kNetfsDirty, s.size, s.mtime);
          close(fd);
          m.dirty[p] = now_ms();
        }
      }
    }
    for (auto& [p, since] : m.dirty) {
      struct stat st;
      timespec t;
      clock_gettime(CLOCK_REALTIME, &t);
      // Left by a process that ended without closing it, or still being written.
      if (idle_only && (now_ms() - since < 3000 || (stat(p.c_str(), &st) == 0 && ns(t) - ns(st.st_mtim) < 3000000000ll)))
        continue;
      todo.push_back(p);
    }
  }
  int bad = 0;
  for (auto& p : todo) {
    auto lock = m.file(p);
    std::lock_guard<std::mutex> h(*lock);
    if (int r = send_file(m, p); r < 0) {
      bad = r;
      std::lock_guard<std::mutex> f(m.files_lock);
      if (m.dirty.count(p)) m.dirty[p] = now_ms() + 10000;  // not at once again
    }
  }
  return bad;
}

int shares(const Login& l, std::string* text) {
  Login ipc = l;
  ipc.share = "IPC$";
  Link link(ipc);
  return link.run([&](smb2_context* c) {
    struct Out { bool done; int status; std::string* text; } out{false, 0, text};
    int r = smb2_share_enum_async(c, SMB2_SHARE_INFO_1, [](smb2_context* c, int status, void* command, void* data) {
      auto* o = static_cast<Out*>(data);
      o->done = true;
      o->status = status;
      auto* rep = static_cast<smb2_share_enum_reply*>(command);
      if (status == 0 && rep) {
        for (uint32_t i = 0; i < rep->entries_read; ++i) {
          auto& e = rep->share_info.info_1[i];
          const char* kind = (e.type & 3) == SMB2_SHARE_TYPE_DISKTREE ? "disk" : "other";
          std::string note = e.remark ? e.remark : "";
          for (char& ch : note) if (ch == '\t' || ch == '\n') ch = ' ';
          *o->text += std::string(e.netname) + "\t" + ((e.type & SMB2_SHARE_TYPE_HIDDEN) ? "hidden" : kind) + "\t" + note + "\n";
        }
        smb2_free_data(c, rep);
      }
    }, &out);
    if (r < 0) return r;
    if ((r = pump(c, [&] { return out.done; })) < 0) return r;
    return out.status > 0 ? -out.status : out.status;
  });
}

int do_mount(const Login& l, std::string* text) {
  auto m = std::make_shared<Mount>(l);
  {
    std::lock_guard<std::mutex> h(m->meta.lock);
    if (int r = m->meta.up(); r < 0) return r;
  }
  {
    std::lock_guard<std::mutex> h(g_lock);
    m->dir = g_dir + "/" + std::to_string(++g_next);
  }
  if (mkdir(m->dir.c_str(), 0700) != 0) return -errno;
  if (int r = list(*m, m->dir); r < 0) { remove_tree(m->dir, true); return r; }
  *text = m->dir;
  std::lock_guard<std::mutex> h(g_lock);
  g_mounts.push_back(m);
  say("mounted as %s", m->dir.c_str());
  return 0;
}

int do_unmount(const std::string& dir, bool force) {
  auto m = mount_of(dir);
  if (!m) return -EINVAL;
  if (send_all(*m, false) < 0 && !force) return -EBUSY;
  {
    std::lock_guard<std::mutex> h(g_lock);
    std::erase(g_mounts, m);
  }
  remove_tree(m->dir, true);
  say("unmounted %s", m->dir.c_str());
  return 0;
}

int space(Mount& m, uint64_t* v) {
  std::lock_guard<std::mutex> h(m.meta.lock);
  return m.meta.run([&](smb2_context* c) {
    struct smb2_statvfs s{};
    int r = ::smb2_statvfs(c, "", &s);
    if (r < 0) return r;
    const uint64_t unit = s.f_frsize ? s.f_frsize : s.f_bsize;
    v[0] = s.f_blocks * unit;
    v[1] = s.f_bavail * unit;
    return 0;
  });
}

// -errno or 0.
int serve(const NetfsRequest& q, uint64_t* v, std::string* text) {
  const std::string a = q.s[0], b = q.s[1];
  if (q.op <= kNetfsMount) {
    Login l{a, b, q.s[2], q.s[3], q.port};
    if (q.op == kNetfsMount) return do_mount(l, text);
    if (q.op == kNetfsShares) return shares(l, text);
    l.share = "IPC$";
    Link link(l);
    return link.up();
  }
  if (q.op == kNetfsUnmount) return do_unmount(a, q.flags & 1);
  auto m = mount_of(a);
  if (!m) return -ENODEV;
  const std::string name = m->remote(a);
  auto meta = [&](auto f) {
    std::lock_guard<std::mutex> h(m->meta.lock);
    return m->meta.run(f);
  };
  switch (q.op) {
    case kNetfsList: return list(*m, a);
    case kNetfsSpace: return space(*m, v);
    case kNetfsFetch: {
      auto lock = m->file(a);
      std::lock_guard<std::mutex> h(*lock);
      return fetch(*m, a, q.off, q.len, false);
    }
    case kNetfsChange: {
      auto lock = m->file(a);
      std::lock_guard<std::mutex> h(*lock);
      return change(*m, a, q.flags);
    }
    case kNetfsFlush: {
      auto lock = m->file(a);
      std::lock_guard<std::mutex> h(*lock);
      return send_file(*m, a);
    }
    case kNetfsCreate: {
      std::lock_guard<std::mutex> t(m->tree);
      smb2_stat_64 st{};
      int r = meta([&](smb2_context* c) {
        smb2fh* fh = smb2_open(c, name.c_str(), O_WRONLY | O_CREAT | ((q.flags & 1) ? O_EXCL : 0));
        if (!fh) return failed(c);
        smb2_close(c, fh);
        return smb2_stat(c, name.c_str(), &st);
      });
      return r < 0 ? r : place(a, st);
    }
    case kNetfsMkdir: {
      std::lock_guard<std::mutex> t(m->tree);
      smb2_stat_64 st{};
      int r = meta([&](smb2_context* c) {
        int e = smb2_mkdir(c, name.c_str());
        return e < 0 ? e : smb2_stat(c, name.c_str(), &st);
      });
      return r < 0 ? r : place(a, st);
    }
    case kNetfsRmdir: {
      std::lock_guard<std::mutex> t(m->tree);
      int r = meta([&](smb2_context* c) {
        // Removing one that is not empty is reported as done, and is not.
        smb2dir* d = smb2_opendir(c, name.c_str());
        if (!d) return failed(c);
        bool empty = true;
        while (smb2dirent* e = smb2_readdir(c, d)) empty &= hidden_name(e->name);
        smb2_closedir(c, d);
        return empty ? smb2_rmdir(c, name.c_str()) : -ENOTEMPTY;
      });
      if (r == 0) remove_tree(a, true);
      return r;
    }
    case kNetfsUnlink: {
      {
        std::lock_guard<std::mutex> h(m->data.lock);
        forget_open(*m, a);
      }
      {
        std::lock_guard<std::mutex> h(m->files_lock);
        m->dirty.erase(a);
        m->mapped.erase(a);
      }
      std::lock_guard<std::mutex> t(m->tree);
      int r = meta([&](smb2_context* c) { return smb2_unlink(c, name.c_str()); });
      if (r == 0 || r == -ENOENT) unlink(a.c_str());
      return r;
    }
    case kNetfsRename: {
      // What was changed goes to the server under its old name first.
      send_all(*m, false);
      {
        std::lock_guard<std::mutex> h(m->data.lock);
        while (!m->open.empty()) forget_open(*m, std::string(m->open.begin()->first));
      }
      const std::string to = m->remote(b);
      std::lock_guard<std::mutex> t(m->tree);
      int r = meta([&](smb2_context* c) {
        int r = smb2_rename(c, name.c_str(), to.c_str());
        if (r == -EEXIST && !(q.flags & 1)) {
          // rename(2) replaces; this library's does not.
          smb2_stat_64 st{};
          int e = smb2_stat(c, to.c_str(), &st);
          if (e == 0) e = st.smb2_type == SMB2_TYPE_DIRECTORY ? smb2_rmdir(c, to.c_str()) : smb2_unlink(c, to.c_str());
          if (e < 0) return e;
          r = smb2_rename(c, name.c_str(), to.c_str());
        }
        return r;
      });
      if (r < 0) return r;
      if (rename(a.c_str(), b.c_str()) != 0) { remove_tree(b, true); unlink(b.c_str()); rename(a.c_str(), b.c_str()); }
      // What could not be sent is still to be, under its new name.
      std::lock_guard<std::mutex> f(m->files_lock);
      for (auto* all : {&m->dirty, &m->mapped}) {
        std::map<std::string, int64_t> now;
        for (auto& [p, v] : *all)
          now[!p.compare(0, a.size(), a) && (p.size() == a.size() || p[a.size()] == '/') ? b + p.substr(a.size()) : p] = v;
        all->swap(now);
      }
      return 0;
    }
    case kNetfsSetTime: {
      auto lock = m->file(a);
      std::lock_guard<std::mutex> h(*lock);
      int fd = open(a.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
      if (fd < 0) return -errno;
      struct stat st;
      NetfsState s;
      int r = 0;
      if (fstat(fd, &st) == 0 && !(get_state(fd, &s) && s.state == kNetfsDirty)) {
        smb2_stat_64 after{};
        r = meta([&](smb2_context* c) {
          int e = set_remote_date(c, name, ns(st.st_mtim), S_ISDIR(st.st_mode));
          return e < 0 ? e : smb2_stat(c, name.c_str(), &after);
        });
        if (r == 0 && S_ISREG(st.st_mode) && get_state(fd, &s)) set_state(fd, s.state, after.smb2_size, ns_of(after));
      }
      close(fd);
      return r;
    }
    default: return -ENOSYS;
  }
}

bool all_in(int fd, void* p, size_t n) {
  for (auto* at = static_cast<char*>(p); n;) {
    ssize_t r = recv(fd, at, n, 0);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    at += r;
    n -= static_cast<size_t>(r);
  }
  return true;
}
bool all_out(int fd, const void* p, size_t n) {
  for (auto* at = static_cast<const char*>(p); n;) {
    ssize_t r = send(fd, at, n, MSG_NOSIGNAL);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    at += r;
    n -= static_cast<size_t>(r);
  }
  return true;
}

void talk(int fd) {
  auto q = std::make_unique<NetfsRequest>();
  while (all_in(fd, q.get(), sizeof *q) && q->magic == NETFS_MAGIC) {
    for (auto& s : q->s) s[kNetfsString - 1] = 0;
    NetfsReply a{};
    std::string text;
    a.magic = NETFS_MAGIC;
    a.err = -serve(*q, a.v, &text);
    memset(q->s[3], 0, kNetfsString);
    a.bytes = static_cast<uint32_t>(text.size());
    if (!all_out(fd, &a, sizeof a) || !all_out(fd, text.data(), text.size())) break;
  }
  close(fd);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    fprintf(stderr, "usage: netfs-host SOCKET DIR\n");
    return 2;
  }
  signal(SIGPIPE, SIG_IGN);
  setvbuf(stderr, nullptr, _IOLBF, 0);
  const pid_t parent = getppid();
  g_dir = argv[2];
  mkdir(g_dir.c_str(), 0700);
  char real[4096];
  if (realpath(argv[2], real)) g_dir = real;
  remove_tree(g_dir, false);
  sockaddr_un un{};
  un.sun_family = AF_UNIX;
  if (strlen(argv[1]) >= sizeof un.sun_path) { say("the socket's path is too long"); return 2; }
  strcpy(un.sun_path, argv[1]);
  unlink(argv[1]);
  int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  umask(077);
  if (s < 0 || bind(s, reinterpret_cast<sockaddr*>(&un), sizeof un) != 0 || listen(s, 64) != 0) {
    say("cannot listen: %s", strerror(errno));
    return 1;
  }
  say("listening");
  std::thread([parent] {
    for (;;) {
      std::vector<std::shared_ptr<Mount>> all;
      {
        std::lock_guard<std::mutex> h(g_lock);
        all = g_mounts;
      }
      sleep(all.empty() ? 5 : 1);
      const bool last = getppid() != parent;  // the system has ended
      for (auto& m : all) send_all(*m, !last);
      if (last) {
        remove_tree(g_dir, false);
        _exit(0);
      }
      for (auto& m : all) {
        // Files nobody has read for a while are closed on the server.
        std::unique_lock<std::mutex> h(m->data.lock, std::try_to_lock);
        if (!h) continue;
        std::vector<std::string> old;
        for (auto& [p, o] : m->open) if (now_ms() - o.used > 10000) old.push_back(p);
        for (auto& p : old) forget_open(*m, p);
      }
    }
  }).detach();
  for (;;) {
    int fd = accept4(s, nullptr, nullptr, SOCK_CLOEXEC);
    if (fd < 0) continue;
    ucred peer{};
    socklen_t n = sizeof peer;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &n) != 0 || peer.uid != getuid()) { close(fd); continue; }
    std::thread(talk, fd).detach();
  }
}
