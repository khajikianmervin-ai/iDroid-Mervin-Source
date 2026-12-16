// SPDX-License-Identifier: GPL-3.0-or-later

// Host tests for GPU private descriptor promotion, protection, and fork cleanup (kernel/gpu.cpp).
//   scripts/test-host.sh
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "../../kernel/fileport.h"
#include "../../kernel/gpu.h"
#include "../../kernel/gpu_link.h"
#include "../../kernel/iosurface.h"
#include "../../kernel/log.h"
#include "../../kernel/memobj.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

namespace idroid {
char g_exe_path[1024] = "/usr/bin/gpufdtest";
uint32_t g_log_mask = 0;

void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}

[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}

namespace path {
const char* root() { return ""; }
}  // namespace path

namespace vm {
uint64_t allocate(uint64_t size, uint64_t, uint64_t) {
  void* p = mmap(nullptr, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return p == MAP_FAILED ? 0 : reinterpret_cast<uint64_t>(p);
}
void release(uint64_t addr, uint64_t size) {
  if (addr && size) munmap(reinterpret_cast<void*>(addr), size);
}
}  // namespace vm

namespace iosurface {
bool pages_for_gpu(uint32_t, uint64_t, uint64_t, uint64_t*, uint64_t*) { return false; }
}  // namespace iosurface

namespace shm {
// Room for GonePorts (4104 bytes) in both parent and low-rlimit use_host() child test.
alignas(16) static uint8_t g_arena[16384];
static size_t g_arena_at = 0;
void* alloc(size_t n) {
  const size_t at = (g_arena_at + 15) & ~size_t{15};
  if (at + n > sizeof g_arena) return nullptr;
  g_arena_at = at + n;
  return g_arena + at;
}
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
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

int make_memfd(size_t len) {
  int fd = static_cast<int>(syscall(SYS_memfd_create, "gpufdtest", MFD_CLOEXEC));
  if (fd >= 0 && ftruncate(fd, static_cast<off_t>(len)) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

bool send_reply(int fd, const gpulink::Reply& rp, const void* extra, size_t extra_len, int pass_fd) {
  iovec iov[2] = {{const_cast<gpulink::Reply*>(&rp), sizeof rp},
                  {const_cast<void*>(extra), extra_len}};
  alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(int))] = {};
  msghdr msg{};
  msg.msg_iov = iov;
  msg.msg_iovlen = extra_len ? 2 : 1;
  if (pass_fd >= 0) {
    msg.msg_control = ctrl;
    msg.msg_controllen = sizeof ctrl;
    cmsghdr* cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &pass_fd, sizeof(int));
  }
  return sendmsg(fd, &msg, MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof rp + extra_len);
}

struct MockRecord {
  uint32_t magic;
  uint32_t wire_version;
  uint64_t region_size;
  uint64_t features;
  uint64_t taken;
  uint32_t features_ext;
  uint32_t device_info_size;
  uint32_t video_caps_size;
  uint32_t reserved;
};
static_assert(sizeof(MockRecord) == 48);

struct ServerState {
  std::atomic<uint32_t> hello_calls{0};
  std::atomic<uint32_t> surface_ram_calls{0};
  std::atomic<uint32_t> open_calls{0};
  std::atomic<uint32_t> present_calls{0};
  std::atomic<uint32_t> event_wait_calls{0};
  std::atomic<uint32_t> event_signal_calls{0};
  std::atomic<uint32_t> event_port_calls{0};
  std::atomic<uint32_t> event_unname_calls{0};
  std::atomic<uint32_t> surface_lock_calls{0};
  std::atomic<uint32_t> surface_gone_calls{0};
  std::atomic<bool> refuse_surface_ram{false};
  std::atomic<bool> drop_surface_ram_once{false};
  std::atomic<bool> hold_open{false};
  std::atomic<bool> in_open{false};
  std::atomic<bool> hold_surface_gone{false};
  std::atomic<bool> in_surface_gone{false};
};

std::vector<int> list_open_internal_private_fds(int span = 128) {
  std::vector<int> out;
  for (int fd = fileport::kPrivate; fd < fileport::kPrivate + span; ++fd)
    if (fcntl(fd, F_GETFD) >= 0 && gpu::is_internal_fd(fd)) out.push_back(fd);
  return out;
}

std::vector<int> find_new_fds(const std::vector<int>& before, const std::vector<int>& after) {
  std::vector<int> added;
  for (int fd : after)
    if (std::find(before.begin(), before.end(), fd) == before.end()) added.push_back(fd);
  return added;
}

bool has_unexpected_low_fd(const bool* baseline, int limit = fileport::kPrivate) {
  for (int fd = 3; fd < limit; ++fd)
    if (!baseline[fd] && fcntl(fd, F_GETFD) >= 0) return true;
  return false;
}

void run_mock_server(int listen_fd, int stop_rd, int ram_backing, int region_backing, ServerState* state) {
  std::atomic<bool> stopping{false};
  std::mutex clients_lock;
  std::vector<int> clients;
  std::vector<std::thread> workers;

  for (;;) {
    pollfd pfds[2] = {{listen_fd, POLLIN, 0}, {stop_rd, POLLIN, 0}};
    const int pr = poll(pfds, 2, -1);
    if (pr < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) break;
    if (!(pfds[0].revents & POLLIN)) continue;
    const int c = accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
    if (c < 0) {
      if (errno == EINTR || errno == EAGAIN) continue;
      break;
    }
    {
      std::lock_guard<std::mutex> hold(clients_lock);
      clients.push_back(c);
    }
    workers.emplace_back([&, c] {
      for (;;) {
        gpulink::Request rq{};
        const ssize_t n = recv(c, &rq, sizeof rq, 0);
        if (n < static_cast<ssize_t>(sizeof rq)) break;
        gpulink::Reply rp{};
        if (rq.op == gpulink::kHello) {
          state->hello_calls.fetch_add(1, std::memory_order_relaxed);
          struct {
            MockRecord rec;
            uint8_t info[16];
          } payload{};
          payload.rec.magic = 0x56444749;
          payload.rec.wire_version = 3;
          payload.rec.region_size = 8ull << 20;
          payload.rec.device_info_size = sizeof payload.info;
          rp.struct_out_size = sizeof payload;
          send_reply(c, rp, &payload, sizeof payload, -1);
        } else if (rq.op == gpulink::kSurfaceRam) {
          state->surface_ram_calls.fetch_add(1, std::memory_order_relaxed);
          if (state->drop_surface_ram_once.exchange(false, std::memory_order_acq_rel)) break;
          if (state->refuse_surface_ram.load(std::memory_order_acquire)) {
            rp.result = -1;
            send_reply(c, rp, nullptr, 0, -1);
          } else {
            rp.scalars_out = 1;
            rp.out[0] = 1024 * 1024;
            send_reply(c, rp, nullptr, 0, ram_backing);
          }
        } else if (rq.op == gpulink::kOpen) {
          state->open_calls.fetch_add(1, std::memory_order_relaxed);
          if (state->hold_open.load(std::memory_order_acquire)) {
            state->in_open.store(true, std::memory_order_release);
            while (state->hold_open.load(std::memory_order_acquire) &&
                   !stopping.load(std::memory_order_acquire)) {
              std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
          }
          rp.client = 1;
          rp.key = 1;
          send_reply(c, rp, nullptr, 0, region_backing);
        } else if (rq.op == gpulink::kPresent) {
          state->present_calls.fetch_add(1, std::memory_order_relaxed);
          rp.scalars_out = 1;
          rp.out[0] = 1;
          send_reply(c, rp, nullptr, 0, -1);
        } else if (rq.op == gpulink::kEventWait) {
          state->event_wait_calls.fetch_add(1, std::memory_order_relaxed);
          send_reply(c, rp, nullptr, 0, -1);
        } else if (rq.op == gpulink::kEventSignal) {
          state->event_signal_calls.fetch_add(1, std::memory_order_relaxed);
          send_reply(c, rp, nullptr, 0, -1);
        } else if (rq.op == gpulink::kEventPort) {
          state->event_port_calls.fetch_add(1, std::memory_order_relaxed);
          rp.scalars_out = 1;
          rp.out[0] = 42;
          send_reply(c, rp, nullptr, 0, -1);
        } else if (rq.op == gpulink::kEventUnname) {
          state->event_unname_calls.fetch_add(1, std::memory_order_relaxed);
          send_reply(c, rp, nullptr, 0, -1);
        } else if (rq.op == gpulink::kSurfaceLock) {
          state->surface_lock_calls.fetch_add(1, std::memory_order_relaxed);
          send_reply(c, rp, nullptr, 0, -1);
        } else if (rq.op == gpulink::kSurfaceGone) {
          state->surface_gone_calls.fetch_add(1, std::memory_order_relaxed);
          if (state->hold_surface_gone.load(std::memory_order_acquire)) {
            state->in_surface_gone.store(true, std::memory_order_release);
            while (state->hold_surface_gone.load(std::memory_order_acquire) &&
                   !stopping.load(std::memory_order_acquire)) {
              std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
          }
          send_reply(c, rp, nullptr, 0, -1);
        } else {
          rp.scalars_out = rq.scalars_out;
          send_reply(c, rp, nullptr, 0, -1);
        }
      }
      std::lock_guard<std::mutex> hold(clients_lock);
      std::erase(clients, c);
      close(c);
    });
  }

  stopping.store(true, std::memory_order_release);
  {
    std::lock_guard<std::mutex> hold(clients_lock);
    for (int c : clients) shutdown(c, SHUT_RDWR);
  }
  // Join every worker thread before closing listen_fd or backing memfds.
  for (auto& w : workers) w.join();
  close(listen_fd);
  close(stop_rd);
  close(ram_backing);
  close(region_backing);
}

}  // namespace

int main() {
  rlimit rl{};
  if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < static_cast<rlim_t>(fileport::kPrivate + 256)) {
    const rlim_t want = static_cast<rlim_t>(fileport::kPrivate + 256);
    rl.rlim_cur = rl.rlim_max < want ? rl.rlim_max : want;
    setrlimit(RLIMIT_NOFILE, &rl);
  }
  if (getrlimit(RLIMIT_NOFILE, &rl) != 0 || rl.rlim_cur <= static_cast<rlim_t>(fileport::kPrivate + 32)) {
    fprintf(stderr, "skip: RLIMIT_NOFILE (%llu) too small for kPrivate=%d\n",
            (unsigned long long)rl.rlim_cur, fileport::kPrivate);
    return 0;
  }

  const int ram_backing = make_memfd(1024 * 1024);
  const int region_backing = make_memfd(64 * 1024);
  check(ram_backing >= 0 && region_backing >= 0, "create mock memfds");
  if (ram_backing < 0 || region_backing < 0) return 1;

  const std::string sock_name = "@idroid-gpufdtest-" + std::to_string(getpid());
  const int listen_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  memcpy(addr.sun_path, sock_name.data(), sock_name.size());
  addr.sun_path[0] = 0;
  const socklen_t alen = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + sock_name.size());
  check(listen_fd >= 0 && bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), alen) == 0 &&
            listen(listen_fd, 32) == 0,
        "listen on mock GPU host socket");

  int stop_pipe[2] = {-1, -1};
  check(pipe2(stop_pipe, O_CLOEXEC) == 0, "create mock server stop pipe");

  auto* state = static_cast<ServerState*>(
      mmap(nullptr, sizeof(ServerState), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
  check(state != MAP_FAILED, "allocate shared mock server state");
  if (state == MAP_FAILED) return 1;
  new (state) ServerState();

  // Run the mock host in a dedicated child process so its accepted sockets never pollute the
  // test process's guest fd range and later forks stay single-threaded.
  const pid_t server_pid = fork();
  if (server_pid == 0) {
    close(stop_pipe[1]);
    run_mock_server(listen_fd, stop_pipe[0], ram_backing, region_backing, state);
    _exit(0);
  }
  check(server_pid > 0, "fork mock GPU host process");
  close(listen_fd);
  close(stop_pipe[0]);
  close(ram_backing);
  close(region_backing);
  if (server_pid < 0) return 1;

  bool baseline_low[fileport::kPrivate] = {};
  for (int fd = 3; fd < fileport::kPrivate; ++fd) baseline_low[fd] = fcntl(fd, F_GETFD) >= 0;

  check(gpu::use_host(sock_name.c_str()) && state->hello_calls.load() == 1,
        "gpu::use_host connects to mock host");
  check(!has_unexpected_low_fd(baseline_low), "use_host leaves no open fd in guest range");

  int ram_fd = -1;
  uint64_t ram_size = 0;
  check(gpu::surface_ram(&ram_fd, &ram_size), "gpu::surface_ram succeeds");
  check(ram_fd >= fileport::kPrivate && ram_size == 1024 * 1024,
        "surface_ram fd is promoted above fileport::kPrivate");
  check((fcntl(ram_fd, F_GETFD) & FD_CLOEXEC) != 0, "surface_ram fd keeps FD_CLOEXEC");
  check(gpu::is_internal_fd(ram_fd) && !gpu::is_internal_fd(0),
        "is_internal_fd marks surface_ram fd and ignores guest fds");

  check(gpu::open(gpu::kBundleClient) == 0, "open RGFX client");
  std::vector<uint64_t> out(1, 0);
  std::vector<uint8_t> sout;
  check(gpu::method(gpu::kBundleClient, 3, {}, "", 0, out, sout) == 0, "call RGFX method over host link");
  auto after_client = list_open_internal_private_fds();
  check(after_client.size() >= 3,
        "surface_ram, region_fd, and client socket are all private internal fds");

  // display_call() (g_display_fd) via present_surface / event_wait / event_signal.
  bool copied = false;
  check(gpu::present_surface(1, &copied) && copied && state->present_calls.load() == 1,
        "present_surface opens display connection");
  check(gpu::event_wait(7, 1, 10) && state->event_wait_calls.load() == 1,
        "event_wait reuses display connection");
  gpu::event_signal(7, 2);
  check(state->event_signal_calls.load() == 1, "event_signal reuses display connection");
  auto after_display = list_open_internal_private_fds();
  auto display_added = find_new_fds(after_client, after_display);
  const int display_fd = display_added.size() == 1 ? display_added[0] : -1;
  check(display_fd >= fileport::kPrivate && (fcntl(display_fd, F_GETFD) & FD_CLOEXEC) != 0 &&
            gpu::is_internal_fd(display_fd),
        "g_display_fd is a single private FD_CLOEXEC internal descriptor");

  // take_plain() (g_plain_all) and g_gone drain via event_port_gone + event_port_open + surface_*.
  gpu::event_port_gone(99);
  const uint64_t ev_port = gpu::event_port_open();
  check(ev_port == 42 && state->event_port_calls.load() == 1 && state->event_unname_calls.load() == 1,
        "event_port_open drains GonePorts and uses plain host connection");
  gpu::surface_lock(1, true);
  check(gpu::surface_gone(1) && state->surface_lock_calls.load() == 1 &&
            state->surface_gone_calls.load() == 1,
        "surface_lock and surface_gone reuse plain host connection");
  auto after_plain = list_open_internal_private_fds();
  auto plain_added = find_new_fds(after_display, after_plain);
  const int plain_fd = plain_added.size() == 1 ? plain_added[0] : -1;
  check(plain_fd >= fileport::kPrivate && (fcntl(plain_fd, F_GETFD) & FD_CLOEXEC) != 0 &&
            gpu::is_internal_fd(plain_fd),
        "take_plain socket is a private FD_CLOEXEC internal descriptor");

  check(!has_unexpected_low_fd(baseline_low),
        "no unexpected open fd leaked in guest range [3, kPrivate)");
  check(fcntl(ram_fd, F_GETFD) >= 0, "surface_ram fd stays valid");

  // before_fork() / after_fork(true) must drop inherited g_plain_all in the child immediately.
  gpu::before_fork();
  const pid_t pid_plain = fork();
  gpu::after_fork(pid_plain == 0);
  if (pid_plain == 0) {
    const bool closed = fcntl(plain_fd, F_GETFD) < 0 && errno == EBADF;
    const bool cleared = !gpu::is_internal_fd(plain_fd);
    _exit((closed && cleared) ? 0 : 1);
  }
  int st = 0;
  check(pid_plain > 0 && waitpid(pid_plain, &st, 0) == pid_plain && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0,
        "after_fork(true) closes and untracks inherited plain sockets in child");
  check(fcntl(plain_fd, F_GETFD) >= 0 && gpu::is_internal_fd(plain_fd),
        "parent plain socket stays open and tracked after child fork");

  // Child after fork: reset_after_fork() must close all inherited GPU fds (ram, display, plain,
  // client), clear is_internal_fd(), allow clean re-fetch, and keep is_internal_fd() lock-free
  // while take_connection() blocks in kOpen holding g_lock.
  const pid_t pid = fork();
  if (pid == 0) {
    gpu::reset_after_fork();
    const bool ram_closed = fcntl(ram_fd, F_GETFD) < 0 && errno == EBADF && !gpu::is_internal_fd(ram_fd);
    const bool disp_closed =
        fcntl(display_fd, F_GETFD) < 0 && errno == EBADF && !gpu::is_internal_fd(display_fd);
    const bool plain_closed =
        fcntl(plain_fd, F_GETFD) < 0 && errno == EBADF && !gpu::is_internal_fd(plain_fd);

    // Pause kOpen on the mock server to verify is_internal_fd() neither stalls behind g_lock
    // nor misses the in-flight socket before kOpen finishes.
    bool lockfree_ok = false;
    bool open_ok = false;
    if (gpu::open(gpu::kBundleClient) == 0) {
      state->in_open.store(false, std::memory_order_release);
      state->hold_open.store(true, std::memory_order_release);
      int32_t mr = -1;
      std::thread caller([&] {
        std::vector<uint64_t> mout(1, 0);
        std::vector<uint8_t> msout;
        mr = gpu::method(gpu::kBundleClient, 3, {}, "", 0, mout, msout);
      });
      for (int i = 0; i < 2000 && !state->in_open.load(std::memory_order_acquire); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      if (state->in_open.load(std::memory_order_acquire)) {
        auto inflight = list_open_internal_private_fds();
        lockfree_ok = !inflight.empty();
      }
      state->hold_open.store(false, std::memory_order_release);
      caller.join();
      open_ok = (mr == 0) && (list_open_internal_private_fds().size() >= 2);
    }

    int child_ram = -1;
    uint64_t child_size = 0;
    const bool refetched = gpu::surface_ram(&child_ram, &child_size) &&
                           child_ram >= fileport::kPrivate && gpu::is_internal_fd(child_ram) &&
                           gpu::present_surface(2) && gpu::event_port_open() == 42;
    const bool no_low = !has_unexpected_low_fd(baseline_low);
    _exit((ram_closed && disp_closed && plain_closed && lockfree_ok && open_ok && refetched && no_low)
              ? 0
              : 1);
  }
  st = 0;
  check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0,
        "reset_after_fork closes all inherited fds, is_internal_fd is lock-free during kOpen, and child re-fetches");

  // Transient EMFILE on promote_private_fd(file) in surface_ram(): occupy high fds up to
  // rlim_cur - 1 (leaving 1 private slot for link, 0 for file), verify failure without leak,
  // free 1 slot, and verify retry succeeds.
  const pid_t pid_emfile = fork();
  if (pid_emfile == 0) {
    gpu::reset_after_fork();
    rlimit cur{};
    if (getrlimit(RLIMIT_NOFILE, &cur) != 0) _exit(2);
    cur.rlim_cur = static_cast<rlim_t>(fileport::kPrivate + 32);
    if (setrlimit(RLIMIT_NOFILE, &cur) != 0) _exit(3);

    const int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (devnull < 0) _exit(4);
    std::vector<int> fillers;
    for (;;) {
      const int dup_fd = fcntl(devnull, F_DUPFD_CLOEXEC, fileport::kPrivate);
      if (dup_fd < 0) break;
      fillers.push_back(dup_fd);
    }
    close(devnull);
    if (fillers.size() < 2) _exit(5);
    // Leave 1 private slot for dial()'s link and 0 for promote_private_fd(file).
    close(fillers.back());
    fillers.pop_back();

    const uint32_t calls_before = state->surface_ram_calls.load(std::memory_order_relaxed);
    int fd_fail = -1;
    uint64_t sz_fail = 0;
    const bool first_ok = gpu::surface_ram(&fd_fail, &sz_fail);
    const uint32_t calls_after_fail = state->surface_ram_calls.load(std::memory_order_relaxed);
    const bool no_low_after_fail = !has_unexpected_low_fd(baseline_low);

    // Free one more high slot so both link and file can live in the private range.
    close(fillers.back());
    fillers.pop_back();
    int fd_retry = -1;
    uint64_t sz_retry = 0;
    const bool retry_ok = gpu::surface_ram(&fd_retry, &sz_retry);
    const uint32_t calls_after_retry = state->surface_ram_calls.load(std::memory_order_relaxed);
    const bool good_retry = retry_ok && fd_retry >= fileport::kPrivate && sz_retry == 1024 * 1024 &&
                            gpu::is_internal_fd(fd_retry) && !has_unexpected_low_fd(baseline_low);
    for (int f : fillers) close(f);
    _exit((!first_ok && calls_after_fail == calls_before + 1 && no_low_after_fail && good_retry &&
           calls_after_retry == calls_before + 2)
              ? 0
              : 1);
  }
  st = 0;
  check(pid_emfile > 0 && waitpid(pid_emfile, &st, 0) == pid_emfile && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0,
        "surface_ram recovers cleanly after transient EMFILE in promote_private_fd(file)");

  // Transient EMFILE on promote_private_fd(region) in take_connection(): 1 private slot for
  // dial(), 0 for region; verify kOpen fails cleanly without leaking fds, then succeeds on retry.
  const pid_t pid_region_emfile = fork();
  if (pid_region_emfile == 0) {
    gpu::reset_after_fork();
    rlimit cur{};
    if (getrlimit(RLIMIT_NOFILE, &cur) != 0) _exit(2);
    cur.rlim_cur = static_cast<rlim_t>(fileport::kPrivate + 32);
    if (setrlimit(RLIMIT_NOFILE, &cur) != 0) _exit(3);
    const int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (devnull < 0) _exit(4);
    std::vector<int> fillers;
    for (;;) {
      const int dup_fd = fcntl(devnull, F_DUPFD_CLOEXEC, fileport::kPrivate);
      if (dup_fd < 0) break;
      fillers.push_back(dup_fd);
    }
    close(devnull);
    if (fillers.size() < 2) _exit(5);
    close(fillers.back());
    fillers.pop_back();

    const bool opened = gpu::open(gpu::kBundleClient) == 0;
    const uint32_t open_before = state->open_calls.load(std::memory_order_relaxed);
    std::vector<uint64_t> mout(1, 0);
    std::vector<uint8_t> msout;
    const int32_t r1 = gpu::method(gpu::kBundleClient, 3, {}, "", 0, mout, msout);
    const uint32_t open_after_fail = state->open_calls.load(std::memory_order_relaxed);
    const bool no_low_after_fail = !has_unexpected_low_fd(baseline_low);

    close(fillers.back());
    fillers.pop_back();
    const int32_t r2 = gpu::method(gpu::kBundleClient, 3, {}, "", 0, mout, msout);
    const uint32_t open_after_retry = state->open_calls.load(std::memory_order_relaxed);
    const bool no_low_after_retry = !has_unexpected_low_fd(baseline_low);
    const bool tracked = list_open_internal_private_fds().size() >= 2;
    for (int f : fillers) close(f);
    _exit((opened && r1 != 0 && open_after_fail == open_before + 1 && no_low_after_fail &&
           r2 == 0 && open_after_retry == open_before + 2 && no_low_after_retry && tracked)
              ? 0
              : 1);
  }
  st = 0;
  check(pid_region_emfile > 0 && waitpid(pid_region_emfile, &st, 0) == pid_region_emfile &&
            WIFEXITED(st) && WEXITSTATUS(st) == 0,
        "take_connection recovers cleanly after transient EMFILE in promote_private_fd(region)");

  // Transient MSG_CTRUNC in exchange(): occupy every fd slot except one private slot so dial()
  // succeeds (using that slot) and recvmsg() truncates SCM_RIGHTS; verify retry succeeds once
  // slots free up.
  const pid_t pid_ctrunc = fork();
  if (pid_ctrunc == 0) {
    gpu::reset_after_fork();
    rlimit cur{};
    if (getrlimit(RLIMIT_NOFILE, &cur) != 0) _exit(2);
    cur.rlim_cur = static_cast<rlim_t>(fileport::kPrivate + 16);
    if (setrlimit(RLIMIT_NOFILE, &cur) != 0) _exit(3);

    const int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (devnull < 0) _exit(4);
    std::vector<int> fillers{devnull};
    for (;;) {
      const int dup_fd = fcntl(devnull, F_DUPFD_CLOEXEC, 0);
      if (dup_fd < 0) break;
      fillers.push_back(dup_fd);
    }
    auto max_it = std::max_element(fillers.begin(), fillers.end());
    if (max_it == fillers.end() || *max_it < fileport::kPrivate) _exit(5);
    // Free only the highest fd (>= kPrivate) so socket() lands there and 0 slots remain for recvmsg.
    close(*max_it);
    fillers.erase(max_it);

    const uint32_t calls_before = state->surface_ram_calls.load(std::memory_order_relaxed);
    int fd_fail = -1;
    uint64_t sz_fail = 0;
    const bool first_ok = gpu::surface_ram(&fd_fail, &sz_fail);
    const uint32_t calls_after_fail = state->surface_ram_calls.load(std::memory_order_relaxed);

    // Free all fillers and verify surface_ram() did not latch -2 on MSG_CTRUNC.
    for (int f : fillers) close(f);
    fillers.clear();
    int fd_retry = -1;
    uint64_t sz_retry = 0;
    const bool retry_ok = gpu::surface_ram(&fd_retry, &sz_retry) &&
                          fd_retry >= fileport::kPrivate && gpu::is_internal_fd(fd_retry) &&
                          !has_unexpected_low_fd(baseline_low);
    _exit((!first_ok && calls_after_fail == calls_before + 1 && retry_ok) ? 0 : 1);
  }
  st = 0;
  check(pid_ctrunc > 0 && waitpid(pid_ctrunc, &st, 0) == pid_ctrunc && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0,
        "exchange() catches MSG_CTRUNC and surface_ram() retries cleanly");

  // Transient exchange() failure stays retryable; explicit host refusal latches g_ram_fd = -2.
  const pid_t pid_drop = fork();
  if (pid_drop == 0) {
    gpu::reset_after_fork();
    state->drop_surface_ram_once.store(true, std::memory_order_release);
    int fd1 = -1, fd2 = -1;
    uint64_t sz1 = 0, sz2 = 0;
    const bool first_ok = gpu::surface_ram(&fd1, &sz1);
    const bool second_ok =
        gpu::surface_ram(&fd2, &sz2) && fd2 >= fileport::kPrivate && gpu::is_internal_fd(fd2);
    _exit((!first_ok && second_ok) ? 0 : 1);
  }
  st = 0;
  check(pid_drop > 0 && waitpid(pid_drop, &st, 0) == pid_drop && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0,
        "surface_ram retries after transient exchange() failure");

  const pid_t pid_refuse = fork();
  if (pid_refuse == 0) {
    gpu::reset_after_fork();
    state->refuse_surface_ram.store(true, std::memory_order_release);
    const uint32_t before = state->surface_ram_calls.load(std::memory_order_relaxed);
    int fd1 = -1, fd2 = -1;
    uint64_t sz1 = 0, sz2 = 0;
    const bool first_ok = gpu::surface_ram(&fd1, &sz1);
    const uint32_t after_first = state->surface_ram_calls.load(std::memory_order_relaxed);
    state->refuse_surface_ram.store(false, std::memory_order_release);
    const bool second_ok = gpu::surface_ram(&fd2, &sz2);
    const uint32_t after_second = state->surface_ram_calls.load(std::memory_order_relaxed);
    _exit((!first_ok && !second_ok && after_first == before + 1 && after_second == after_first) ? 0 : 1);
  }
  st = 0;
  check(pid_refuse > 0 && waitpid(pid_refuse, &st, 0) == pid_refuse && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0,
        "surface_ram latches refusal when host explicitly returns no surface RAM");

  // Child calling display_call() without reset_after_fork(): exercises the g_display_pid != pid
  // replacement path (must clear g_display_fd before closing and re-dial a private fd).
  const pid_t pid_disp = fork();
  if (pid_disp == 0) {
    const uint32_t before = state->present_calls.load(std::memory_order_relaxed);
    const bool ok = gpu::present_surface(3);
    const uint32_t after = state->present_calls.load(std::memory_order_relaxed);
    const bool has_private = !list_open_internal_private_fds().empty();
    const bool no_low = !has_unexpected_low_fd(baseline_low);
    _exit((ok && after == before + 1 && has_private && no_low) ? 0 : 1);
  }
  st = 0;
  check(pid_disp > 0 && waitpid(pid_disp, &st, 0) == pid_disp && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0,
        "display_call replaces inherited g_display_fd on pid change with a private fd");

  // Permanent EINVAL low-rlimit: use_host() transient kHello probe must still work,
  // surface_ram() latches permanent EINVAL, display_call() fails without leaking, and one-shot
  // plain calls (event_port_open/surface_lock/surface_gone) succeed via protected uncached
  // fallback without leaving any low fd open afterward.
  const pid_t pid_low = fork();
  if (pid_low == 0) {
    gpu::reset_after_fork();
    rlimit orig{};
    if (getrlimit(RLIMIT_NOFILE, &orig) != 0) _exit(2);
    rlimit low{256, orig.rlim_max};
    if (setrlimit(RLIMIT_NOFILE, &low) != 0) _exit(3);
    const bool hello_ok = gpu::use_host(sock_name.c_str());
    const uint32_t ram_before = state->surface_ram_calls.load(std::memory_order_relaxed);
    int low_ram = -1;
    uint64_t low_size = 0;
    const bool ram1 = gpu::surface_ram(&low_ram, &low_size);
    const bool disp_ok = gpu::present_surface(1);
    const uint64_t plain_port = gpu::event_port_open();
    const uint32_t lock_before = state->surface_lock_calls.load(std::memory_order_relaxed);
    gpu::surface_lock(7, true);
    const bool lock_ok = state->surface_lock_calls.load(std::memory_order_relaxed) == lock_before + 1;
    const bool gone_ok = gpu::surface_gone(7);
    const bool no_low = !has_unexpected_low_fd(baseline_low, 256);
    // Restore soft limit: because EINVAL latched g_ram_fd = -2, surface_ram() stays disabled.
    if (setrlimit(RLIMIT_NOFILE, &orig) != 0) _exit(4);
    const bool ram2 = gpu::surface_ram(&low_ram, &low_size);
    const uint32_t ram_after = state->surface_ram_calls.load(std::memory_order_relaxed);
    _exit((hello_ok && !ram1 && !ram2 && ram_after == ram_before && !disp_ok && plain_port == 42 &&
           lock_ok && gone_ok && no_low)
              ? 0
              : 1);
  }
  st = 0;
  check(pid_low > 0 && waitpid(pid_low, &st, 0) == pid_low && WIFEXITED(st) && WEXITSTATUS(st) == 0,
        "low RLIMIT_NOFILE keeps use_host and one-shot plain fallback working while latching EINVAL on surface_ram");

  // Transient private-range exhaustion: occupy every fd >= kPrivate so plain promotion fails
  // with EMFILE while low slots remain free; verify in-flight surface_gone() uses a tracked,
  // protected low socket (is_internal_fd == true), succeeds, and closes it immediately without
  // caching a low fd.
  const pid_t pid_plain_fallback = fork();
  if (pid_plain_fallback == 0) {
    gpu::reset_after_fork();
    rlimit cur{};
    if (getrlimit(RLIMIT_NOFILE, &cur) != 0) _exit(2);
    cur.rlim_cur = static_cast<rlim_t>(fileport::kPrivate + 16);
    if (setrlimit(RLIMIT_NOFILE, &cur) != 0) _exit(3);
    const int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (devnull < 0) _exit(4);
    std::vector<int> fillers;
    for (;;) {
      const int dup_fd = fcntl(devnull, F_DUPFD_CLOEXEC, fileport::kPrivate);
      if (dup_fd < 0) break;
      fillers.push_back(dup_fd);
    }
    close(devnull);
    if (fillers.empty()) _exit(5);

    state->in_surface_gone.store(false, std::memory_order_release);
    state->hold_surface_gone.store(true, std::memory_order_release);
    bool gone_ok = false;
    std::thread t([&] { gone_ok = gpu::surface_gone(99); });
    for (int i = 0; i < 2000 && !state->in_surface_gone.load(std::memory_order_acquire); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    int tracked_low = -1;
    for (int fd = 3; fd < fileport::kPrivate; ++fd) {
      if (!baseline_low[fd] && fcntl(fd, F_GETFD) >= 0 && gpu::is_internal_fd(fd)) {
        tracked_low = fd;
        break;
      }
    }
    state->hold_surface_gone.store(false, std::memory_order_release);
    t.join();
    const bool closed_after = tracked_low >= 0 && fcntl(tracked_low, F_GETFD) < 0 &&
                              !gpu::is_internal_fd(tracked_low);
    const uint32_t lock_before = state->surface_lock_calls.load(std::memory_order_relaxed);
    gpu::surface_lock(99, false);
    const bool lock_ok = state->surface_lock_calls.load(std::memory_order_relaxed) == lock_before + 1;
    const bool no_low_after = !has_unexpected_low_fd(baseline_low);
    for (int f : fillers) close(f);
    _exit((tracked_low >= 0 && gone_ok && closed_after && lock_ok && no_low_after) ? 0 : 1);
  }
  st = 0;
  check(pid_plain_fallback > 0 && waitpid(pid_plain_fallback, &st, 0) == pid_plain_fallback &&
            WIFEXITED(st) && WEXITSTATUS(st) == 0,
        "private-range exhaustion uses protected uncached low fallback for surface_gone and surface_lock");

  // FdGuard serializes descriptor promotion with guest close/dup2/dup3 checks.
  const pid_t pid_guard = fork();
  if (pid_guard == 0) {
    gpu::reset_after_fork();
    std::atomic<bool> done{false};
    std::atomic<bool> started{false};
    int32_t mr = -1;
    std::thread worker;
    bool blocked_while_held = false;
    {
      gpu::FdGuard guard;
      worker = std::thread([&] {
        started.store(true, std::memory_order_release);
        gpu::open(gpu::kBundleClient);
        std::vector<uint64_t> mout(1, 0);
        std::vector<uint8_t> msout;
        mr = gpu::method(gpu::kBundleClient, 3, {}, "", 0, mout, msout);
        done.store(true, std::memory_order_release);
      });
      for (int i = 0; i < 200 && !started.load(std::memory_order_acquire); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      blocked_while_held = !done.load(std::memory_order_acquire) &&
                           list_open_internal_private_fds().empty();
    }
    worker.join();
    const bool finished_ok = done.load(std::memory_order_acquire) && mr == 0 &&
                             list_open_internal_private_fds().size() >= 2;
    _exit((blocked_while_held && finished_ok) ? 0 : 1);
  }
  st = 0;
  check(pid_guard > 0 && waitpid(pid_guard, &st, 0) == pid_guard && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0,
        "FdGuard blocks concurrent GPU descriptor promotion until released");

  // Concurrent before_fork()/fork()/after_fork()/reset_after_fork() during socket creation and
  // SCM_RIGHTS receipt must never leak an untracked low or private fd into a child.
  const pid_t pid_fork_race = fork();
  if (pid_fork_race == 0) {
    gpu::reset_after_fork();
    std::atomic<bool> stop_race{false};
    std::thread dialer([&] {
      while (!stop_race.load(std::memory_order_acquire)) {
        (void)gpu::event_port_open();
        (void)gpu::present_surface(4);
      }
    });
    std::thread ram_asker([&] {
      while (!stop_race.load(std::memory_order_acquire)) {
        int rfd = -1;
        uint64_t rsz = 0;
        (void)gpu::surface_ram(&rfd, &rsz);
      }
    });
    bool all_children_clean = true;
    for (int i = 0; i < 20 && all_children_clean; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      gpu::before_fork();
      const pid_t c = fork();
      gpu::after_fork(c == 0);
      if (c == 0) {
        gpu::reset_after_fork();
        bool clean = !has_unexpected_low_fd(baseline_low);
        for (int fd = fileport::kPrivate; clean && fd < fileport::kPrivate + 128; ++fd) {
          if (fcntl(fd, F_GETFD) >= 0 || gpu::is_internal_fd(fd)) clean = false;
        }
        _exit(clean ? 0 : 1);
      }
      int cst = 0;
      if (c < 0 || waitpid(c, &cst, 0) != c || !WIFEXITED(cst) || WEXITSTATUS(cst) != 0)
        all_children_clean = false;
    }
    stop_race.store(true, std::memory_order_release);
    dialer.join();
    ram_asker.join();
    _exit(all_children_clean ? 0 : 1);
  }
  st = 0;
  check(pid_fork_race > 0 && waitpid(pid_fork_race, &st, 0) == pid_fork_race && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0,
        "concurrent fork during dial and SCM_RIGHTS receipt leaves zero untracked fds in child");

  // Explicit gpu::reset() (SETEXEC) closes RGFX client & region fds while keeping ram, display,
  // and plain fds open and tracked.
  const pid_t pid_reset = fork();
  if (pid_reset == 0) {
    gpu::reset_after_fork();
    int r_ram = -1;
    uint64_t r_sz = 0;
    const bool setup_ok = gpu::surface_ram(&r_ram, &r_sz) && gpu::present_surface(5) &&
                          gpu::event_port_open() == 42;
    auto before_client = list_open_internal_private_fds();
    const bool open_ok = gpu::open(gpu::kBundleClient) == 0;
    std::vector<uint64_t> mout(1, 0);
    std::vector<uint8_t> msout;
    const bool method_ok = gpu::method(gpu::kBundleClient, 3, {}, "", 0, mout, msout) == 0;
    auto after_client = list_open_internal_private_fds();
    auto client_fds = find_new_fds(before_client, after_client);
    gpu::reset();
    bool client_closed = client_fds.size() >= 2;
    for (int fd : client_fds) {
      if (fcntl(fd, F_GETFD) >= 0 || gpu::is_internal_fd(fd)) client_closed = false;
    }
    bool kept_ok = before_client.size() >= 3;
    for (int fd : before_client) {
      if (fcntl(fd, F_GETFD) < 0 || !gpu::is_internal_fd(fd)) kept_ok = false;
    }
    _exit((setup_ok && open_ok && method_ok && client_closed && kept_ok) ? 0 : 1);
  }
  st = 0;
  check(pid_reset > 0 && waitpid(pid_reset, &st, 0) == pid_reset && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0,
        "gpu::reset closes RGFX client fds while retaining ram, display, and plain private fds");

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
