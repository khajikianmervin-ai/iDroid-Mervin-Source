// SPDX-License-Identifier: GPL-3.0-or-later

// Host tests for GPU private descriptor promotion, protection, and fork cleanup (kernel/gpu.cpp).
//   scripts/test-host.sh
#include <climits>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "../../kernel/fileport.h"
#include "../../kernel/gpu.h"
#include "../../kernel/iosurface.h"
#include "../../kernel/log.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

namespace idroid {
char g_exe_path[1024] = "/usr/bin/gpufdtest";
uint32_t g_log_mask = 0;
void logf(const char* fmt, ...) { va_list a; va_start(a, fmt); vfprintf(stderr, fmt, a); va_end(a); fputc('\n', stderr); }
[[noreturn]] void fatal(const char* fmt, ...) { va_list a; va_start(a, fmt); vfprintf(stderr, fmt, a); va_end(a); fputc('\n', stderr); abort(); }
namespace path { const char* root() { return ""; } }
namespace vm {
uint64_t allocate(uint64_t sz, uint64_t, uint64_t) {
  void* p = mmap(nullptr, sz, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return p == MAP_FAILED ? 0 : reinterpret_cast<uint64_t>(p);
}
void release(uint64_t a, uint64_t sz) { if (a && sz) munmap(reinterpret_cast<void*>(a), sz); }
}  // namespace vm
namespace iosurface { bool pages_for_gpu(uint32_t, uint64_t, uint64_t, uint64_t*, uint64_t*) { return false; } }
namespace shm {
alignas(16) static uint8_t g_arena[16384];
static size_t g_at = 0;
void* alloc(size_t n) { const size_t a = (g_at + 15) & ~size_t{15}; if (a + n > sizeof g_arena) return nullptr; g_at = a + n; return g_arena + a; }
void wake_all(std::atomic<uint32_t>*) {}
bool wait(std::atomic<uint32_t>*, uint32_t, int64_t, bool*) { return true; }
void Lock::lock() {}
void Lock::unlock() {}
}  // namespace shm
}  // namespace idroid

using namespace idroid;

namespace {

int failures = 0;
void check(bool ok, const char* what) {
  if (!ok) { fprintf(stderr, "FAIL %s\n", what); ++failures; }
  else printf("ok %s\n", what);
}

template <typename Fn>
void run_child(const char* what, Fn&& fn) {
  fflush(stdout); fflush(stderr);
  const pid_t pid = fork();
  if (pid == 0) _exit(fn() ? 0 : 1);
  int st = 0;
  check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0, what);
}

template <typename... Args>
bool guard_locks(Args... args) { gpu::FdGuard g(args...); return g.locked(); }

bool is_priv_cloexec(int fd) {
  const int fl = fcntl(fd, F_GETFD);
  return fd >= fileport::kPrivate && fl >= 0 && (fl & FD_CLOEXEC) != 0 && gpu::is_internal_fd(fd);
}

struct FdFiller {
  std::vector<int> fds;
  ~FdFiller() { clear(); }
  void clear() { for (int fd : fds) close(fd); fds.clear(); }
  bool fill(int min_fd, int slack) {
    rlimit cur{};
    if (getrlimit(RLIMIT_NOFILE, &cur) != 0) return false;
    cur.rlim_cur = static_cast<rlim_t>(fileport::kPrivate + slack);
    if (setrlimit(RLIMIT_NOFILE, &cur) != 0) return false;
    const int dn = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (dn < 0) return false;
    if (min_fd == 0) fds.push_back(dn);
    for (int d; (d = fcntl(dn, F_DUPFD_CLOEXEC, min_fd)) >= 0;) fds.push_back(d);
    if (min_fd != 0) close(dn);
    return !fds.empty();
  }
  bool release_one() { if (fds.empty()) return false; close(fds.back()); fds.pop_back(); return true; }
  bool release_highest() {
    auto it = std::max_element(fds.begin(), fds.end());
    if (it == fds.end() || *it < fileport::kPrivate) return false;
    close(*it); fds.erase(it); return true;
  }
};

struct MockRecord {
  uint32_t magic, wire_version;
  uint64_t region_size, features, taken;
  uint32_t features_ext, device_info_size, video_caps_size, reserved;
};
static_assert(sizeof(MockRecord) == 48);

struct ServerState {
  std::atomic<uint32_t> calls[16]{};
  std::atomic<bool> refuse_ram{false}, drop_ram_once{false}, close_after_present{false};
  std::atomic<bool> hold_open{false}, in_open{false}, hold_gone{false}, in_gone{false};
  uint32_t count(gpulink::Op op) const { return calls[op].load(std::memory_order_relaxed); }
};

int make_memfd(size_t len) {
  int fd = static_cast<int>(syscall(SYS_memfd_create, "gpufdtest", 1 /*MFD_CLOEXEC*/));
  if (fd >= 0 && ftruncate(fd, static_cast<off_t>(len)) != 0) { close(fd); return -1; }
  return fd;
}

bool send_reply(int fd, const gpulink::Reply& rp, const void* extra = nullptr, size_t len = 0, int pass = -1) {
  iovec iov[2] = {{const_cast<gpulink::Reply*>(&rp), sizeof rp}, {const_cast<void*>(extra), len}};
  alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(int))] = {};
  msghdr msg{};
  msg.msg_iov = iov; msg.msg_iovlen = len ? 2 : 1;
  if (pass >= 0) {
    msg.msg_control = ctrl; msg.msg_controllen = sizeof ctrl;
    cmsghdr* cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &pass, sizeof(int));
  }
  return sendmsg(fd, &msg, MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof rp + len);
}

int32_t call_rgfx() {
  std::vector<uint64_t> out(1, 0);
  std::vector<uint8_t> sout;
  return gpu::method(gpu::kBundleClient, 3, {}, "", 0, out, sout);
}

bool wait_flag(const std::atomic<bool>& flag, int ms = 2000) {
  for (int i = 0; i < ms && !flag.load(std::memory_order_acquire); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  return flag.load(std::memory_order_acquire);
}

std::vector<int> private_fds(int span = 128) {
  std::vector<int> out;
  for (int fd = fileport::kPrivate; fd < fileport::kPrivate + span; ++fd)
    if (fcntl(fd, F_GETFD) >= 0 && gpu::is_internal_fd(fd)) out.push_back(fd);
  return out;
}

std::vector<int> added_fds(const std::vector<int>& before, const std::vector<int>& after) {
  std::vector<int> out;
  for (int fd : after) if (std::find(before.begin(), before.end(), fd) == before.end()) out.push_back(fd);
  return out;
}

bool has_low_fd(const bool* baseline, int limit = fileport::kPrivate) {
  for (int fd = 3; fd < limit; ++fd) if (!baseline[fd] && fcntl(fd, F_GETFD) >= 0) return true;
  return false;
}

void run_mock_server(int listen_fd, int stop_rd, int ram_fd, int reg_fd, ServerState* st) {
  struct Worker {
    std::atomic<bool> done{false};
    std::thread thread;
  };
  std::atomic<bool> stopping{false};
  std::mutex lock;
  std::vector<int> clients;
  std::vector<std::unique_ptr<Worker>> workers;
  auto reap_workers = [&] {
    for (auto it = workers.begin(); it != workers.end();) {
      if ((*it)->done.load(std::memory_order_acquire)) {
        if ((*it)->thread.joinable()) (*it)->thread.join();
        it = workers.erase(it);
      } else {
        ++it;
      }
    }
  };
  auto hold_if = [&](std::atomic<bool>& flag, std::atomic<bool>& entered) {
    if (!flag.load(std::memory_order_acquire)) return;
    entered.store(true, std::memory_order_release);
    while (flag.load(std::memory_order_acquire) && !stopping.load(std::memory_order_acquire))
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
  };
  for (;;) {
    reap_workers();
    pollfd pfds[2] = {{listen_fd, POLLIN, 0}, {stop_rd, POLLIN, 0}};
    const int pr = poll(pfds, 2, 50);
    if (pr < 0) { if (errno == EINTR) continue; break; }
    if (pr == 0) continue;
    if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) break;
    if (!(pfds[0].revents & POLLIN)) continue;
    const int c = accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
    if (c < 0) { if (errno == EINTR || errno == EAGAIN) continue; break; }
    { std::lock_guard<std::mutex> h(lock); clients.push_back(c); }
    auto w = std::make_unique<Worker>();
    Worker* wp = w.get();
    wp->thread = std::thread([&, c, wp] {
      for (;;) {
        gpulink::Request rq{};
        if (recv(c, &rq, sizeof rq, 0) < static_cast<ssize_t>(sizeof rq)) break;
        if (rq.op < std::size(st->calls)) st->calls[rq.op].fetch_add(1, std::memory_order_relaxed);
        gpulink::Reply rp{};
        switch (rq.op) {
          case gpulink::kHello: {
            struct { MockRecord rec; uint8_t info[16]; } p{};
            p.rec = {0x56444749, 3, 8ull << 20, 0, 0, 0, sizeof p.info, 0, 0};
            rp.struct_out_size = sizeof p; send_reply(c, rp, &p, sizeof p); break;
          }
          case gpulink::kSurfaceRam:
            if (st->drop_ram_once.exchange(false, std::memory_order_acq_rel)) goto done;
            if (st->refuse_ram.load(std::memory_order_acquire)) { rp.result = -1; send_reply(c, rp); }
            else { rp.scalars_out = 1; rp.out[0] = 1024 * 1024; send_reply(c, rp, nullptr, 0, ram_fd); }
            break;
          case gpulink::kOpen:
            hold_if(st->hold_open, st->in_open);
            rp.client = rp.key = 1; send_reply(c, rp, nullptr, 0, reg_fd); break;
          case gpulink::kPresent:
            rp.scalars_out = 1; rp.out[0] = 1; send_reply(c, rp);
            if (st->close_after_present.load(std::memory_order_acquire)) goto done;
            break;
          case gpulink::kEventPort:
            rp.scalars_out = 1; rp.out[0] = 42; send_reply(c, rp); break;
          case gpulink::kSurfaceGone:
            hold_if(st->hold_gone, st->in_gone); send_reply(c, rp); break;
          default:
            rp.scalars_out = rq.scalars_out; send_reply(c, rp); break;
        }
      }
    done:
      { std::lock_guard<std::mutex> h(lock); std::erase(clients, c); close(c); }
      wp->done.store(true, std::memory_order_release);
    });
    workers.push_back(std::move(w));
  }
  stopping.store(true, std::memory_order_release);
  { std::lock_guard<std::mutex> h(lock); for (int c : clients) shutdown(c, SHUT_RDWR); }
  for (auto& w : workers) if (w->thread.joinable()) w->thread.join();
  close(listen_fd); close(stop_rd); close(ram_fd); close(reg_fd);
}

}  // namespace

int main() {
  check(!gpu::has_host() && !gpu::is_internal_fd(-1) && !gpu::is_internal_fd(INT_MIN) &&
            !gpu::is_internal_fd(0) && !gpu::is_internal_fd(fileport::kPrivate) &&
            !gpu::is_internal_fd(INT_MAX) && !guard_locks(-1) && !guard_locks(0) &&
            !guard_locks(fileport::kPrivate) && !guard_locks(0, fileport::kPrivate),
        "non-GPU boot skips FdGuard locking and handles boundary fd values");

  rlimit rl{};
  if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < static_cast<rlim_t>(fileport::kPrivate + 256)) {
    const rlim_t want = static_cast<rlim_t>(fileport::kPrivate + 256);
    rl.rlim_cur = rl.rlim_max < want ? rl.rlim_max : want;
    setrlimit(RLIMIT_NOFILE, &rl);
  }
  if (getrlimit(RLIMIT_NOFILE, &rl) != 0 || rl.rlim_cur <= static_cast<rlim_t>(fileport::kPrivate + 32)) {
    fprintf(stderr, "skip: RLIMIT_NOFILE (%llu) too small\n", (unsigned long long)rl.rlim_cur);
    return 0;
  }

  const int ram_backing = make_memfd(1024 * 1024), reg_backing = make_memfd(64 * 1024);
  const std::string sock_name = "@idroid-gpufdtest-" + std::to_string(getpid());
  const int listen_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  memcpy(addr.sun_path, sock_name.data(), sock_name.size());
  addr.sun_path[0] = 0;
  const socklen_t alen = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + sock_name.size());
  int stop_pipe[2] = {-1, -1};
  auto* state = static_cast<ServerState*>(
      mmap(nullptr, sizeof(ServerState), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
  check(ram_backing >= 0 && reg_backing >= 0 && listen_fd >= 0 &&
            bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), alen) == 0 &&
            listen(listen_fd, 32) == 0 && pipe2(stop_pipe, O_CLOEXEC) == 0 && state != MAP_FAILED,
        "set up mock GPU host IPC");
  if (failures) return 1;
  new (state) ServerState();

  const pid_t server_pid = fork();
  if (server_pid == 0) {
    close(stop_pipe[1]); run_mock_server(listen_fd, stop_pipe[0], ram_backing, reg_backing, state); _exit(0);
  }
  close(listen_fd); close(stop_pipe[0]); close(ram_backing); close(reg_backing);
  if (server_pid < 0) return 1;

  bool baseline[fileport::kPrivate] = {};
  for (int fd = 3; fd < fileport::kPrivate; ++fd) baseline[fd] = fcntl(fd, F_GETFD) >= 0;

  check(gpu::use_host(sock_name.c_str()) && gpu::has_host() && state->count(gpulink::kHello) == 1 &&
            !has_low_fd(baseline) && !gpu::is_internal_fd(INT_MIN) && !gpu::is_internal_fd(INT_MAX) &&
            !guard_locks(-1) && !guard_locks(-1, -1) && guard_locks(0) && guard_locks(3, 10) &&
            guard_locks(fileport::kPrivate) && guard_locks(3, fileport::kPrivate),
        "use_host connects cleanly, keeps boundary checks safe, and guards all valid fds");

  int ram_fd = -1; uint64_t ram_size = 0; bool copied = false;
  check(gpu::surface_ram(&ram_fd, &ram_size) && ram_size == 1024 * 1024 && is_priv_cloexec(ram_fd) &&
            !gpu::is_internal_fd(0) && gpu::open(gpu::kBundleClient) == 0 && call_rgfx() == 0,
        "surface_ram and RGFX client promote and track private FD_CLOEXEC fds");
  auto after_client = private_fds();
  check(after_client.size() >= 3 && gpu::present_surface(1, &copied) && copied && gpu::event_wait(7, 1, 10),
        "surface_ram, region, client, and display connections succeed");
  gpu::event_signal(7, 2);
  auto after_display = private_fds();
  auto disp_added = added_fds(after_client, after_display);
  const int display_fd = disp_added.size() == 1 ? disp_added[0] : -1;
  gpu::event_port_gone(99);
  const uint64_t ev_port = gpu::event_port_open();
  gpu::surface_lock(1, true);
  const bool gone_ok = gpu::surface_gone(1);
  auto plain_added = added_fds(after_display, private_fds());
  const int plain_fd = plain_added.size() == 1 ? plain_added[0] : -1;
  check(is_priv_cloexec(display_fd) && state->count(gpulink::kEventSignal) == 1 && ev_port == 42 &&
            gone_ok && state->count(gpulink::kEventUnname) == 1 &&
            state->count(gpulink::kSurfaceLock) == 1 && is_priv_cloexec(plain_fd) && !has_low_fd(baseline),
        "display and plain connections stay private FD_CLOEXEC internal fds");

  fflush(stdout);
  gpu::before_fork();
  const pid_t pid_plain = fork();
  gpu::after_fork(pid_plain == 0);
  if (pid_plain == 0)
    _exit((fcntl(plain_fd, F_GETFD) < 0 && errno == EBADF && !gpu::is_internal_fd(plain_fd)) ? 0 : 1);
  int st = 0;
  check(pid_plain > 0 && waitpid(pid_plain, &st, 0) == pid_plain && WIFEXITED(st) && WEXITSTATUS(st) == 0 &&
            is_priv_cloexec(plain_fd),
        "after_fork(true) closes plain sockets in child without affecting parent");

  run_child("reset_after_fork closes inherited fds, keeps is_internal_fd lock-free in kOpen, and re-fetches", [&] {
    gpu::reset_after_fork();
    const bool closed = fcntl(ram_fd, F_GETFD) < 0 && !gpu::is_internal_fd(ram_fd) &&
                        fcntl(display_fd, F_GETFD) < 0 && !gpu::is_internal_fd(display_fd) &&
                        fcntl(plain_fd, F_GETFD) < 0 && !gpu::is_internal_fd(plain_fd);
    bool lockfree = false, open_ok = false;
    if (gpu::open(gpu::kBundleClient) == 0) {
      state->in_open.store(false, std::memory_order_release);
      state->hold_open.store(true, std::memory_order_release);
      int32_t mr = -1;
      std::thread caller([&] { mr = call_rgfx(); });
      if (wait_flag(state->in_open)) lockfree = !private_fds().empty();
      state->hold_open.store(false, std::memory_order_release);
      caller.join();
      open_ok = (mr == 0) && private_fds().size() >= 2;
    }
    int rfd = -1; uint64_t rsz = 0;
    return closed && lockfree && open_ok && gpu::surface_ram(&rfd, &rsz) && is_priv_cloexec(rfd) &&
           gpu::present_surface(2) && gpu::event_port_open() == 42 && !has_low_fd(baseline);
  });

  run_child("transient EMFILE in surface_ram and take_connection recovers without leaks", [&] {
    gpu::reset_after_fork();
    FdFiller f;
    if (!f.fill(fileport::kPrivate, 32) || f.fds.size() < 4) return false;
    f.release_one();  // 1 private slot for dial(), 0 for received file
    const uint32_t ram0 = state->count(gpulink::kSurfaceRam);
    int fd1 = -1, fd2 = -1; uint64_t sz1 = 0, sz2 = 0;
    if (gpu::surface_ram(&fd1, &sz1) || state->count(gpulink::kSurfaceRam) != ram0 + 1 || has_low_fd(baseline))
      return false;
    f.release_one();  // surface_ram keeps ram_fd and closes link, leaving 1 slot
    if (!gpu::surface_ram(&fd2, &sz2) || !is_priv_cloexec(fd2) ||
        state->count(gpulink::kSurfaceRam) != ram0 + 2 || has_low_fd(baseline)) return false;
    const uint32_t open0 = state->count(gpulink::kOpen);
    if (gpu::open(gpu::kBundleClient) != 0 || call_rgfx() == 0 ||
        state->count(gpulink::kOpen) != open0 + 1 || has_low_fd(baseline)) return false;
    f.release_one();  // 2 slots left: dial() + region_fd both fit
    return call_rgfx() == 0 && state->count(gpulink::kOpen) == open0 + 2 &&
           private_fds().size() >= 3 && !has_low_fd(baseline);
  });

  run_child("MSG_CTRUNC, transient drop, and explicit refusal on surface_ram behave accurately", [&] {
    gpu::reset_after_fork();
    FdFiller f;
    if (!f.fill(0, 16) || !f.release_highest()) return false;
    const uint32_t c0 = state->count(gpulink::kSurfaceRam);
    int fd1 = -1, fd2 = -1; uint64_t sz1 = 0, sz2 = 0;
    if (gpu::surface_ram(&fd1, &sz1) || state->count(gpulink::kSurfaceRam) != c0 + 1) return false;
    f.clear();
    if (!gpu::surface_ram(&fd2, &sz2) || !is_priv_cloexec(fd2)) return false;
    gpu::reset_after_fork();
    state->drop_ram_once.store(true, std::memory_order_release);
    if (gpu::surface_ram(&fd1, &sz1) || !gpu::surface_ram(&fd2, &sz2)) return false;
    gpu::reset_after_fork();
    state->refuse_ram.store(true, std::memory_order_release);
    const uint32_t c1 = state->count(gpulink::kSurfaceRam);
    const bool r1 = gpu::surface_ram(&fd1, &sz1);
    state->refuse_ram.store(false, std::memory_order_release);
    return !r1 && !gpu::surface_ram(&fd2, &sz2) && state->count(gpulink::kSurfaceRam) == c1 + 1 &&
           !has_low_fd(baseline);
  });

  run_child("display_call replaces inherited g_display_fd on pid change with a private fd", [&] {
    const uint32_t before = state->count(gpulink::kPresent);
    struct stat st_before{};
    if (fstat(display_fd, &st_before) != 0) return false;
    auto before_fds = private_fds();
    if (!gpu::present_surface(3) || state->count(gpulink::kPresent) != before + 1) return false;
    auto after_fds = private_fds();
    auto added = added_fds(before_fds, after_fds);
    int new_fd = added.size() == 1 ? added[0] : display_fd;
    struct stat st_after{};
    return fstat(new_fd, &st_after) == 0 && st_after.st_ino != st_before.st_ino &&
           is_priv_cloexec(new_fd) && !has_low_fd(baseline);
  });

  run_child("low RLIMIT_NOFILE keeps use_host and uncached plain fallback working while latching EINVAL", [&] {
    gpu::reset_after_fork();
    rlimit orig{};
    if (getrlimit(RLIMIT_NOFILE, &orig) != 0) return false;
    rlimit low{256, orig.rlim_max};
    if (setrlimit(RLIMIT_NOFILE, &low) != 0) return false;
    const bool hello = gpu::use_host(sock_name.c_str());
    const uint32_t ram0 = state->count(gpulink::kSurfaceRam), lock0 = state->count(gpulink::kSurfaceLock);
    int rfd = -1; uint64_t rsz = 0;
    const bool ram1 = gpu::surface_ram(&rfd, &rsz), disp = gpu::present_surface(1);
    const uint64_t port = gpu::event_port_open();
    gpu::surface_lock(7, true);
    const bool gone = gpu::surface_gone(7), low_guarded = guard_locks(3), no_low = !has_low_fd(baseline, 256);
    if (setrlimit(RLIMIT_NOFILE, &orig) != 0) return false;
    return hello && !ram1 && !gpu::surface_ram(&rfd, &rsz) && state->count(gpulink::kSurfaceRam) == ram0 &&
           !disp && port == 42 && state->count(gpulink::kSurfaceLock) == lock0 + 1 && gone &&
           low_guarded && no_low;
  });

  run_child("private-range exhaustion uses tracked uncached low fallback for plain calls", [&] {
    gpu::reset_after_fork();
    FdFiller f;
    if (!f.fill(fileport::kPrivate, 16)) return false;
    state->in_gone.store(false, std::memory_order_release);
    state->hold_gone.store(true, std::memory_order_release);
    bool gone = false;
    std::thread t([&] { gone = gpu::surface_gone(99); });
    int tracked = -1;
    if (wait_flag(state->in_gone))
      for (int fd = 3; fd < fileport::kPrivate; ++fd)
        if (!baseline[fd] && fcntl(fd, F_GETFD) >= 0 && gpu::is_internal_fd(fd)) { tracked = fd; break; }
    const bool locked_low = tracked >= 0 && guard_locks(tracked);
    state->hold_gone.store(false, std::memory_order_release);
    t.join();
    const uint32_t lock0 = state->count(gpulink::kSurfaceLock);
    gpu::surface_lock(99, false);
    return tracked >= 0 && locked_low && gone && fcntl(tracked, F_GETFD) < 0 && !gpu::is_internal_fd(tracked) &&
           state->count(gpulink::kSurfaceLock) == lock0 + 1 && !has_low_fd(baseline);
  });

  run_child("FdGuard shares across guest callers and blocks low-fd GPU descriptor promotion", [&] {
    gpu::reset_after_fork();
    if (gpu::open(gpu::kBundleClient) != 0) return false;
    std::atomic<bool> done{false}, started{false}, peer_ok{false};
    int32_t mr = -1;
    std::thread worker, peer;
    bool blocked = false;
    {
      gpu::FdGuard guard(3);
      if (!guard.locked()) return false;
      peer = std::thread([&] {
        gpu::FdGuard g2(5);
        peer_ok.store(g2.locked(), std::memory_order_release);
      });
      peer.join();
      worker = std::thread([&] {
        started.store(true, std::memory_order_release);
        mr = call_rgfx();
        done.store(true, std::memory_order_release);
      });
      wait_flag(started, 200);
      std::this_thread::sleep_for(std::chrono::milliseconds(40));
      blocked = !done.load(std::memory_order_acquire) && private_fds().empty();
    }
    worker.join();
    return peer_ok.load(std::memory_order_acquire) && blocked &&
           done.load(std::memory_order_acquire) && mr == 0 && private_fds().size() >= 2;
  });

  run_child("concurrent fork during live dial, SCM_RIGHTS, plain calls, and FdGuard leaves zero fds in child", [&] {
    gpu::reset_after_fork();
    const uint32_t opens0 = state->count(gpulink::kOpen), presents0 = state->count(gpulink::kPresent);
    const uint32_t locks0 = state->count(gpulink::kSurfaceLock);
    state->close_after_present.store(true, std::memory_order_release);
    std::atomic<bool> stop{false};
    // Repeated open -> method (dial + kOpen SCM_RIGHTS) -> close (end_client) avoids caching.
    std::thread client_cycler([&] {
      while (!stop.load(std::memory_order_acquire))
        if (gpu::open(gpu::kBundleClient) == 0) { (void)call_rgfx(); gpu::close(gpu::kBundleClient); }
    });
    std::thread display_cycler([&] {
      while (!stop.load(std::memory_order_acquire)) (void)gpu::present_surface(4);
    });
    std::thread plain_cycler([&] {
      while (!stop.load(std::memory_order_acquire)) gpu::surface_lock(7, true);
    });
    std::thread guard_cycler([&] {
      while (!stop.load(std::memory_order_acquire)) {
        gpu::FdGuard g(3);
        (void)g.locked();
      }
    });
    bool clean_all = true;
    for (int i = 0; i < 20 && clean_all; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      gpu::before_fork();
      const pid_t c = fork();
      gpu::after_fork(c == 0);
      if (c == 0) {
        alarm(10);
        gpu::reset_after_fork();
        bool clean = !has_low_fd(baseline);
        for (int fd = fileport::kPrivate; clean && fd < fileport::kPrivate + 128; ++fd)
          if (fcntl(fd, F_GETFD) >= 0 || gpu::is_internal_fd(fd)) clean = false;
        _exit(clean ? 0 : 1);
      }
      int cst = 0;
      if (c < 0 || waitpid(c, &cst, 0) != c || !WIFEXITED(cst) || WEXITSTATUS(cst) != 0) clean_all = false;
    }
    for (int w = 0; w < 2000 && (state->count(gpulink::kOpen) < opens0 + 5 ||
                                 state->count(gpulink::kPresent) < presents0 + 5 ||
                                 state->count(gpulink::kSurfaceLock) < locks0 + 5); ++w)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    stop.store(true, std::memory_order_release);
    state->close_after_present.store(false, std::memory_order_release);
    client_cycler.join(); display_cycler.join(); plain_cycler.join(); guard_cycler.join();
    return clean_all && state->count(gpulink::kOpen) >= opens0 + 5 &&
           state->count(gpulink::kPresent) >= presents0 + 5 &&
           state->count(gpulink::kSurfaceLock) >= locks0 + 5;
  });

  run_child("gpu::reset closes RGFX client fds while keeping ram, display, and plain fds", [&] {
    gpu::reset_after_fork();
    int rfd = -1; uint64_t rsz = 0;
    if (!gpu::surface_ram(&rfd, &rsz) || !gpu::present_surface(5) || gpu::event_port_open() != 42) return false;
    auto before = private_fds();
    if (gpu::open(gpu::kBundleClient) != 0 || call_rgfx() != 0) return false;
    auto client = added_fds(before, private_fds());
    gpu::reset();
    bool ok = client.size() >= 2 && before.size() >= 3;
    for (int fd : client) if (fcntl(fd, F_GETFD) >= 0 || gpu::is_internal_fd(fd)) ok = false;
    for (int fd : before) if (fcntl(fd, F_GETFD) < 0 || !gpu::is_internal_fd(fd)) ok = false;
    return ok;
  });

  run_child("open_lock before gpu::before_fork avoids AB-BA deadlock with empty-slot FdGuard", [&] {
    alarm(15);
    gpu::reset_after_fork();
    const int empty_fd = fileport::kPrivate - 1;
    if (fcntl(empty_fd, F_GETFD) >= 0) return false;
    std::mutex open_lock;
    std::atomic<bool> stop{false};
    std::atomic<uint32_t> empty_ops{0};
    const uint32_t locks0 = state->count(gpulink::kSurfaceLock);
    std::thread empty_closer([&] {
      while (!stop.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> open_hold(open_lock);
        if (fcntl(empty_fd, F_GETFD) < 0) {
          gpu::FdGuard g(empty_fd);
          if (!gpu::is_internal_fd(empty_fd)) (void)close(empty_fd);
        }
        empty_ops.fetch_add(1, std::memory_order_relaxed);
      }
    });
    std::thread plain_cycler([&] {
      while (!stop.load(std::memory_order_acquire)) gpu::surface_lock(7, true);
    });
    bool clean_all = true;
    for (int i = 0; i < 25 && clean_all; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      // Mirror fork_guest(): open_before_fork() -> gpu::before_fork() -> fork -> reverse.
      open_lock.lock();
      gpu::before_fork();
      const pid_t c = fork();
      gpu::after_fork(c == 0);
      open_lock.unlock();
      if (c == 0) {
        alarm(10);
        gpu::reset_after_fork();
        bool clean = !has_low_fd(baseline);
        for (int fd = fileport::kPrivate; clean && fd < fileport::kPrivate + 128; ++fd)
          if (fcntl(fd, F_GETFD) >= 0 || gpu::is_internal_fd(fd)) clean = false;
        _exit(clean ? 0 : 1);
      }
      int cst = 0;
      if (c < 0 || waitpid(c, &cst, 0) != c || !WIFEXITED(cst) || WEXITSTATUS(cst) != 0) clean_all = false;
    }
    for (int w = 0; w < 2000 && (empty_ops.load(std::memory_order_relaxed) < 20 ||
                                 state->count(gpulink::kSurfaceLock) < locks0 + 5); ++w)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    stop.store(true, std::memory_order_release);
    empty_closer.join();
    plain_cycler.join();
    return clean_all && empty_ops.load(std::memory_order_relaxed) >= 20 &&
           state->count(gpulink::kSurfaceLock) >= locks0 + 5;
  });

  run_child("reset_on_exec closes GPU fds under live locks concurrently with FdGuard and GPU calls", [&] {
    alarm(15);
    gpu::reset_after_fork();
    int rfd = -1; uint64_t rsz = 0;
    std::vector<uint64_t> ctx_out(5, 0);
    std::vector<uint8_t> ctx_sout;
    if (!gpu::surface_ram(&rfd, &rsz) || !gpu::present_surface(5) || gpu::event_port_open() != 42 ||
        gpu::open(gpu::kBundleClient) != 0 || call_rgfx() != 0 ||
        gpu::method(gpu::kBundleClient, 0x100, {}, "", 0, ctx_out, ctx_sout) != 0 || ctx_out[3] == 0)
      return false;
    auto before = private_fds();
    if (before.size() < 5) return false;
    gpu::reset_on_exec();
    bool closed_others = is_priv_cloexec(rfd) && !has_low_fd(baseline);
    for (int fd : before) {
      if (fd == rfd) continue;
      if (fcntl(fd, F_GETFD) >= 0 || gpu::is_internal_fd(fd)) closed_others = false;
    }
    if (!closed_others || private_fds() != std::vector<int>{rfd}) return false;

    state->close_after_present.store(true, std::memory_order_release);
    std::atomic<bool> stop{false};
    std::atomic<uint32_t> guard_ops{0}, plain_ops{0}, disp_ops{0}, client_ops{0}, ram_ops{0};
    std::thread guard_worker([&] {
      while (!stop.load(std::memory_order_acquire)) {
        gpu::FdGuard g(3);
        if (g.locked()) guard_ops.fetch_add(1, std::memory_order_relaxed);
      }
    });
    std::thread plain_worker([&] {
      while (!stop.load(std::memory_order_acquire)) {
        gpu::surface_lock(7, true);
        plain_ops.fetch_add(1, std::memory_order_relaxed);
      }
    });
    std::thread disp_worker([&] {
      while (!stop.load(std::memory_order_acquire)) {
        (void)gpu::present_surface(4);
        disp_ops.fetch_add(1, std::memory_order_relaxed);
      }
    });
    std::thread client_worker([&] {
      while (!stop.load(std::memory_order_acquire)) {
        if (gpu::open(gpu::kBundleClient) == 0) {
          (void)call_rgfx();
          gpu::close(gpu::kBundleClient);
        }
        client_ops.fetch_add(1, std::memory_order_relaxed);
      }
    });
    std::thread ram_worker([&] {
      while (!stop.load(std::memory_order_acquire)) {
        int fd = -1; uint64_t sz = 0;
        (void)gpu::surface_ram(&fd, &sz);
        ram_ops.fetch_add(1, std::memory_order_relaxed);
      }
    });
    for (int i = 0; i < 25; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      gpu::reset_on_exec();
    }
    for (int w = 0; w < 2000 && (guard_ops.load(std::memory_order_relaxed) < 20 ||
                                 plain_ops.load(std::memory_order_relaxed) < 5 ||
                                 disp_ops.load(std::memory_order_relaxed) < 5 ||
                                 client_ops.load(std::memory_order_relaxed) < 5 ||
                                 ram_ops.load(std::memory_order_relaxed) < 5); ++w)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    stop.store(true, std::memory_order_release);
    state->close_after_present.store(false, std::memory_order_release);
    guard_worker.join(); plain_worker.join(); disp_worker.join(); client_worker.join(); ram_worker.join();
    gpu::reset_on_exec();
    const bool drained = private_fds() == std::vector<int>{rfd} && is_priv_cloexec(rfd) && !has_low_fd(baseline);

    // An in-flight surface_gone across reset_on_exec() must finish cleanly and close its socket on return.
    state->in_gone.store(false, std::memory_order_release);
    state->hold_gone.store(true, std::memory_order_release);
    bool gone_ok = false;
    std::thread gone_worker([&] { gone_ok = gpu::surface_gone(77); });
    const bool reached_gone = wait_flag(state->in_gone);
    auto during_gone = private_fds();
    gpu::reset_on_exec();
    state->hold_gone.store(false, std::memory_order_release);
    gone_worker.join();
    const bool gone_closed_after = reached_gone && gone_ok && during_gone.size() == 2 &&
                                   private_fds() == std::vector<int>{rfd} && !has_low_fd(baseline);

    int rfd2 = -1; uint64_t rsz2 = 0;
    const bool works_after = gpu::surface_ram(&rfd2, &rsz2) && rfd2 == rfd && is_priv_cloexec(rfd2) &&
                             gpu::present_surface(6) && gpu::open(gpu::kBundleClient) == 0 &&
                             call_rgfx() == 0 && gpu::event_port_open() == 42 && !has_low_fd(baseline);
    return drained && gone_closed_after && works_after &&
           guard_ops.load(std::memory_order_relaxed) >= 20 &&
           plain_ops.load(std::memory_order_relaxed) >= 5 &&
           disp_ops.load(std::memory_order_relaxed) >= 5 &&
           client_ops.load(std::memory_order_relaxed) >= 5 &&
           ram_ops.load(std::memory_order_relaxed) >= 5;
  });

  run_child("releasing FdGuard for live guest close/dup2 lets GPU descriptor ops proceed concurrently", [&] {
    alarm(15);
    gpu::reset_after_fork();
    int pfd[2] = {-1, -1};
    if (pipe2(pfd, O_CLOEXEC) != 0) return false;
    const int live_fd = pfd[0];
    const int src_fd = pfd[1];
    const int empty_fd = fileport::kPrivate - 1;
    if (fcntl(empty_fd, F_GETFD) >= 0) { close(live_fd); close(src_fd); return false; }

    // Mirror close_guest_slot(): live non-GPU fd drops FdGuard before a lingering close().
    std::atomic<bool> lingering{false}, finish_close{false};
    bool close_ok = false;
    std::thread closer([&] {
      bool close_outside = false;
      {
        gpu::FdGuard g(live_fd);
        if (!gpu::is_internal_fd(live_fd) && fcntl(live_fd, F_GETFD) >= 0) close_outside = true;
      }
      if (!close_outside) return;
      lingering.store(true, std::memory_order_release);
      wait_flag(finish_close, 5000);
      close_ok = (close(live_fd) == 0);
    });
    if (!wait_flag(lingering)) {
      finish_close.store(true, std::memory_order_release);
      closer.join();
      close(src_fd);
      return false;
    }
    int rfd = -1; uint64_t rsz = 0;
    const bool gpu_during_close = gpu::surface_ram(&rfd, &rsz) && is_priv_cloexec(rfd) &&
                                  gpu::open(gpu::kBundleClient) == 0 && call_rgfx() == 0 &&
                                  gpu::present_surface(6) && gpu::event_port_open() == 42;
    gpu::surface_lock(8, true);
    const bool still_live = fcntl(live_fd, F_GETFD) >= 0 && !gpu::is_internal_fd(live_fd);
    finish_close.store(true, std::memory_order_release);
    closer.join();

    // Mirror replace_guest_slot(): live both-fds drops FdGuard before a lingering dup2().
    const int dst_fd = dup(src_fd);
    if (dst_fd < 0) { close(src_fd); return false; }
    std::atomic<bool> dup_lingering{false}, finish_dup{false};
    bool dup_ok = false;
    std::thread replacer([&] {
      bool replace_outside = false;
      {
        gpu::FdGuard g(src_fd, dst_fd);
        if (!gpu::is_internal_fd(src_fd) && !gpu::is_internal_fd(dst_fd) &&
            fcntl(src_fd, F_GETFD) >= 0 && fcntl(dst_fd, F_GETFD) >= 0)
          replace_outside = true;
      }
      if (!replace_outside) return;
      dup_lingering.store(true, std::memory_order_release);
      wait_flag(finish_dup, 5000);
      dup_ok = (dup2(src_fd, dst_fd) == dst_fd);
    });
    if (!wait_flag(dup_lingering)) {
      finish_dup.store(true, std::memory_order_release);
      replacer.join();
      close(dst_fd); close(src_fd);
      return false;
    }
    gpu::reset_on_exec();
    int rfd2 = -1; uint64_t rsz2 = 0;
    const bool gpu_during_dup = gpu::surface_ram(&rfd2, &rsz2) && is_priv_cloexec(rfd2) &&
                                gpu::present_surface(7) && gpu::event_port_open() == 42;
    gpu::surface_lock(9, false);
    const bool dst_still_live = fcntl(dst_fd, F_GETFD) >= 0 && !gpu::is_internal_fd(dst_fd);
    finish_dup.store(true, std::memory_order_release);
    replacer.join();

    // Empty slots still fail fast with EBADF under FdGuard, and GPU fds stay rejected.
    int empty_r = 0, empty_err = 0;
    bool internal_rejected = false;
    {
      gpu::FdGuard g(empty_fd);
      if (!gpu::is_internal_fd(empty_fd) && fcntl(empty_fd, F_GETFD) < 0) {
        empty_r = close(empty_fd);
        empty_err = errno;
      }
    }
    {
      gpu::FdGuard g(rfd2, dst_fd);
      internal_rejected = gpu::is_internal_fd(rfd2);
    }
    close(dst_fd);
    close(src_fd);
    return gpu_during_close && still_live && close_ok &&
           gpu_during_dup && dst_still_live && dup_ok &&
           empty_r == -1 && empty_err == EBADF && internal_rejected && !has_low_fd(baseline);
  });

  gpu::close(gpu::kBundleClient);
  check(gpu::is_internal_fd(ram_fd) && gpu::is_internal_fd(display_fd) && gpu::is_internal_fd(plain_fd),
        "closing RGFX client keeps ram, display, and plain private fds tracked");

  const char byte = 1;
  check(write(stop_pipe[1], &byte, 1) == 1, "signal mock GPU host shutdown");
  close(stop_pipe[1]);
  st = 0;
  check(waitpid(server_pid, &st, 0) == server_pid && WIFEXITED(st) && WEXITSTATUS(st) == 0,
        "mock GPU host process shuts down cleanly");
  munmap(state, sizeof(ServerState));
  return failures ? 1 : 0;
}
