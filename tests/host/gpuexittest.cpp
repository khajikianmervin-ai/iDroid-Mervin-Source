// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of GPU client teardown on exec and exit (kernel/gpu.cpp):
//   - gpu::reset() disconnects the host client, closes cached g_ram_fd, and drops open state.
//   - gpu::event_method() enforces require_open across tell_gone_ports() (no TOCTOU re-open).
//   - POSIX_SPAWN_SETEXEC ordering under RLIMIT_NOFILE <= 2000 avoids closing/aliasing low g_ram_fd.
//   - gpu::reset_on_exit() aborts in-flight calls, blocks re-opens, and avoids g_lock deadlock.
//   scripts/test-host.sh
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "../../kernel/fileport.h"
#include "../../kernel/gpu.h"
#include "../../kernel/gpu_link.h"
#include "../../kernel/iosurface.h"
#include "../../kernel/path.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

namespace idroid {
char g_exe_path[1024] = "/usr/bin/gpuexittest";
uint32_t g_log_mask = 0;
void logf(const char*, ...) {}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
  fputc('\n', stderr); abort();
}
namespace iosurface { bool pages_for_gpu(uint32_t, uint64_t, uint64_t, uint64_t*, uint64_t*) { return false; } }
namespace path { const char* root() { return ""; } }
namespace vm { uint64_t allocate(uint64_t, uint64_t, uint64_t) { return 0; } void release(uint64_t, uint64_t) {} }
namespace shm {
alignas(16) static uint8_t g_arena[65536];
static std::atomic<size_t> g_arena_off{0};
void* alloc(size_t size) {
  const size_t n = (size + 15u) & ~size_t{15};
  const size_t at = g_arena_off.fetch_add(n, std::memory_order_relaxed);
  if (at + n > sizeof g_arena) fatal("gpuexittest: shm arena exhausted");
  memset(g_arena + at, 0, n);
  return g_arena + at;
}
void Lock::lock() {
  for (uint32_t exp = 0; !s_.compare_exchange_weak(exp, 1, std::memory_order_acquire, std::memory_order_relaxed); exp = 0)
    sched_yield();
}
void Lock::unlock() { s_.store(0, std::memory_order_release); }
void wake_all(std::atomic<uint32_t>*) {}
bool wait(std::atomic<uint32_t>*, uint32_t, int64_t, bool*) { return false; }
}  // namespace shm
}  // namespace idroid

using namespace idroid;

namespace {

constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xE00002C2);
constexpr int32_t kIOReturnNotOpen = static_cast<int32_t>(0xE00002CD);
constexpr int32_t kIOReturnAborted = static_cast<int32_t>(0xE00002EB);
constexpr uint64_t kRamSize = 64 * 1024;
constexpr uint64_t kRegionSize = 16ull << 20;

struct DeviceRecord {
  uint32_t magic, wire_version;
  uint64_t region_size, features, taken;
  uint32_t features_ext, device_info_size, video_caps_size, reserved;
};
static_assert(sizeof(DeviceRecord) == 48);

struct SharedState {
  std::atomic<int> host_ready{0}, host_stop{0};
  std::atomic<int> open_count{0}, active_clients{0};
  std::atomic<uint32_t> pause_op{0};
  std::atomic<int> pause_hit{0}, pause_release{0};
  dev_t ram_dev{0};
  ino_t ram_ino{0};
};

int failures = 0;
void check(bool ok, const char* what) {
  if (!ok) { fprintf(stderr, "FAIL %s\n", what); ++failures; }
  else { printf("ok   %s\n", what); }
}

template <class Pred>
bool wait_until(Pred pred, int timeout_ms = 2000) {
  for (int i = 0; i < timeout_ms; ++i) { if (pred()) return true; usleep(1000); }
  return pred();
}

int32_t call_method() {
  std::vector<uint64_t> out(1);
  std::vector<uint8_t> so;
  return gpu::method(gpu::kBundleClient, 3, {}, "", 0, out, so);
}

int make_backing_file(size_t bytes) {
  const char* dir = getenv("TMPDIR");
  if (!dir || !*dir) dir = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char tmpl[512];
  snprintf(tmpl, sizeof tmpl, "%s/gpuexittest-XXXXXX", dir);
  int fd = mkstemp(tmpl);
  if (fd < 0) return -1;
  unlink(tmpl);
  if (ftruncate(fd, static_cast<off_t>(bytes)) != 0) { close(fd); return -1; }
  return fd;
}

bool send_reply(int fd, const gpulink::Reply& rp, const void* extra, size_t len, int pass_fd = -1) {
  iovec iov[2] = {{const_cast<gpulink::Reply*>(&rp), sizeof rp}, {const_cast<void*>(extra), len}};
  msghdr msg{};
  msg.msg_iov = iov;
  msg.msg_iovlen = len ? 2 : 1;
  alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(int))] = {};
  if (pass_fd >= 0) {
    msg.msg_control = ctrl;
    msg.msg_controllen = sizeof ctrl;
    cmsghdr* cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &pass_fd, sizeof(int));
  }
  ssize_t n;
  do n = sendmsg(fd, &msg, MSG_NOSIGNAL); while (n < 0 && errno == EINTR);
  return n == static_cast<ssize_t>(sizeof rp + len);
}

struct FakeGpuHost {
  SharedState* st = nullptr;
  std::string sock_name;
  int listen_fd = -1, region_fd = -1, ram_fd = -1;
  std::atomic<uint64_t> next_client{1};
  std::vector<std::thread> workers;

  void run(SharedState* shared, const char* name) {
    st = shared;
    sock_name = name;
    region_fd = make_backing_file(4096);
    ram_fd = make_backing_file(kRamSize);
    struct stat ram_st{};
    if (region_fd < 0 || ram_fd < 0 || fstat(ram_fd, &ram_st) != 0) {
      st->host_ready.store(-1, std::memory_order_release);
      cleanup();
      return;
    }
    st->ram_dev = ram_st.st_dev;
    st->ram_ino = ram_st.st_ino;
    listen_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (listen_fd < 0) {
      st->host_ready.store(-1, std::memory_order_release);
      cleanup();
      return;
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, sock_name.data(), sock_name.size());
    addr.sun_path[0] = 0;
    const socklen_t len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + sock_name.size());
    if (bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), len) != 0 || listen(listen_fd, 32) != 0) {
      st->host_ready.store(-1, std::memory_order_release);
      cleanup();
      return;
    }
    st->host_ready.store(1, std::memory_order_release);
    while (!st->host_stop.load(std::memory_order_acquire)) {
      pollfd p{listen_fd, POLLIN, 0};
      if (poll(&p, 1, 20) <= 0) continue;
      int fd = accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd >= 0) workers.emplace_back([this, fd] { serve(fd); });
    }
    cleanup();
  }

  void cleanup() {
    if (listen_fd >= 0) shutdown(listen_fd, SHUT_RDWR);
    for (auto& t : workers) if (t.joinable()) t.join();
    if (listen_fd >= 0) close(listen_fd);
    if (region_fd >= 0) close(region_fd);
    if (ram_fd >= 0) close(ram_fd);
  }

  void serve(int fd) {
    bool is_client = false;
    while (!st->host_stop.load(std::memory_order_acquire)) {
      pollfd p{fd, POLLIN, 0};
      if (poll(&p, 1, 20) <= 0) continue;
      gpulink::Request rq{};
      ssize_t n;
      do n = recv(fd, &rq, sizeof rq, 0); while (n < 0 && errno == EINTR);
      if (n < static_cast<ssize_t>(sizeof rq)) break;
      if (rq.op == gpulink::kOpen) {
        is_client = true;
        st->open_count.fetch_add(1, std::memory_order_release);
        st->active_clients.fetch_add(1, std::memory_order_release);
      }
      if (rq.op != 0 && rq.op == st->pause_op.load(std::memory_order_acquire)) {
        st->pause_hit.fetch_add(1, std::memory_order_release);
        bool dropped = false;
        while (!st->pause_release.load(std::memory_order_acquire) &&
               !st->host_stop.load(std::memory_order_acquire)) {
          char c;
          pollfd hp{fd, POLLIN, 0};
          if (poll(&hp, 1, 0) > 0) {
            ssize_t r = recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) { dropped = true; break; }
          }
          usleep(1000);
        }
        if (dropped) break;
      }
      gpulink::Reply rp{};
      std::vector<uint8_t> extra;
      int pass_fd = -1;
      switch (rq.op) {
        case gpulink::kHello: {
          DeviceRecord rec{0x56444749u, 3, kRegionSize, 0, 0, 0, 64, 0, 0};
          extra.assign(sizeof rec + rec.device_info_size, 0);
          memcpy(extra.data(), &rec, sizeof rec);
          rp.struct_out_size = static_cast<uint32_t>(extra.size());
          break;
        }
        case gpulink::kOpen:
          rp.client = next_client.fetch_add(1, std::memory_order_relaxed);
          rp.key = 0x55aa1234ull;
          pass_fd = region_fd;
          break;
        case gpulink::kSurfaceRam:
          rp.scalars_out = 1;
          rp.out[0] = kRamSize;
          pass_fd = ram_fd;
          break;
        default: rp.scalars_out = rq.scalars_out; break;
      }
      if (!send_reply(fd, rp, extra.data(), extra.size(), pass_fd)) break;
    }
    close(fd);
    if (is_client) st->active_clients.fetch_sub(1, std::memory_order_release);
  }
};

int run_in_child(void (*fn)(SharedState*), SharedState* st) {
  fflush(stdout); fflush(stderr);
  gpu::before_fork();
  pid_t pid = fork();
  gpu::after_fork(pid == 0);
  if (pid < 0) return -1;
  if (pid == 0) {
    gpu::reset_after_fork();
    failures = 0;
    fn(st);
    fflush(stdout); fflush(stderr);
    _exit(failures != 0);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
}

void test_setexec_low_nofile(SharedState* st) {
  struct rlimit rl{};
  if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
    rl.rlim_cur = (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < 1024) ? rl.rlim_max : 1024;
    check(setrlimit(RLIMIT_NOFILE, &rl) == 0, "setexec lowers RLIMIT_NOFILE <= 2000");
  }
  int ram1 = -1;
  uint64_t sz1 = 0;
  check(gpu::surface_ram(&ram1, &sz1) && ram1 >= 0 && ram1 < 1024 && sz1 == kRamSize,
        "surface_ram uses low fd when RLIMIT_NOFILE <= 2000");
  check(gpu::open(gpu::kBundleClient) == 0 && call_method() == 0 && st->active_clients.load() == 1,
        "setexec opens host GPU client");

  // POSIX_SPAWN_SETEXEC runs gpu::reset() before file actions / CLOEXEC_DEFAULT.
  gpu::reset();
  check(wait_until([&] { return st->active_clients.load() == 0; }) &&
            fcntl(ram1, F_GETFD) == -1 && errno == EBADF,
        "SETEXEC pre-file-action gpu::reset() disconnects client and closes low g_ram_fd");

  int pipefd[2] = {-1, -1};
  const char msg[] = "guest";
  const bool pipe_ok = pipe(pipefd) == 0;
  int rfd = pipefd[0], wfd = pipefd[1];
  if (pipe_ok && wfd == ram1) { wfd = dup(wfd); close(pipefd[1]); }
  if (pipe_ok && rfd != ram1 && dup2(rfd, ram1) == ram1) { close(rfd); rfd = ram1; }
  check(pipe_ok && rfd == ram1 && wfd >= 0 && write(wfd, msg, sizeof msg) == static_cast<ssize_t>(sizeof msg),
        "spawn file action reuses old g_ram_fd slot");
  if (wfd >= 0) close(wfd);

  // exec_image() calls gpu::reset() again before iosurface::reset(): must leave ram1 intact.
  gpu::reset();
  int ram2 = -1;
  uint64_t sz2 = 0;
  struct stat ram2_st{};
  char buf[sizeof msg] = {};
  check(fcntl(ram1, F_GETFD) >= 0 && gpu::surface_ram(&ram2, &sz2) && ram2 >= 0 && ram2 != ram1 &&
            sz2 == kRamSize && fstat(ram2, &ram2_st) == 0 && ram2_st.st_dev == st->ram_dev &&
            ram2_st.st_ino == st->ram_ino && read(ram1, buf, sizeof buf) == static_cast<ssize_t>(sizeof msg) &&
            memcmp(buf, msg, sizeof msg) == 0,
        "post-exec surface_ram reacquires backing fd while reused guest fd stays intact");
  close(ram1);
  gpu::reset();
}

void test_reset_on_exit_inflight(SharedState* st) {
  check(gpu::open(gpu::kBundleClient) == 0 && call_method() == 0 && st->active_clients.load() == 1,
        "exit child opens host client");
  const int opens_before = st->open_count.load();
  st->pause_hit = 0; st->pause_release = 0;
  st->pause_op.store(gpulink::kMethod, std::memory_order_release);
  std::atomic<int32_t> ret{0};
  std::thread worker([&] { ret.store(call_method(), std::memory_order_release); });
  check(wait_until([&] { return st->pause_hit.load(std::memory_order_acquire) >= 1; }),
        "in-flight method reaches fake gpu-host");

  gpu::reset_on_exit();
  worker.join();
  st->pause_op.store(0, std::memory_order_release);
  std::vector<uint64_t> eout(1);
  check(ret.load() == kIOReturnAborted && wait_until([&] { return st->active_clients.load() == 0; }) &&
            gpu::open(gpu::kBundleClient) == kIOReturnNotOpen && call_method() == kIOReturnNotOpen &&
            gpu::event_method(1, 10, {1, 2, 3}, eout) == kIOReturnNotOpen &&
            st->open_count.load() == opens_before,
        "reset_on_exit aborts in-flight call, disconnects client, and blocks re-opens");
}

void test_reset_on_exit_contended(SharedState* st) {
  check(gpu::open(gpu::kBundleClient) == 0, "contended child marks RGFX open");
  const int opens_before = st->open_count.load();
  st->pause_hit = 0; st->pause_release = 0;
  st->pause_op.store(gpulink::kOpen, std::memory_order_release);
  std::atomic<int32_t> ret{0};
  std::thread worker([&] { ret.store(call_method(), std::memory_order_release); });
  check(wait_until([&] { return st->pause_hit.load(std::memory_order_acquire) >= 1; }),
        "worker holds g_lock inside stalled kOpen");

  gpu::reset_on_exit();
  st->pause_release.store(1, std::memory_order_release);
  st->pause_op.store(0, std::memory_order_release);
  worker.join();
  check(ret.load() == kIOReturnNotOpen && wait_until([&] { return st->active_clients.load() == 0; }) &&
            gpu::open(gpu::kBundleClient) == kIOReturnNotOpen && st->open_count.load() == opens_before + 1,
        "contended reset_on_exit avoids deadlock and stalled kOpen drops client");
}

}  // namespace

int main() {
  alarm(30);
  struct rlimit rl{};
  bool can_promote = false;
  if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
    if (rl.rlim_cur <= static_cast<rlim_t>(fileport::kPrivate) &&
        (rl.rlim_max == RLIM_INFINITY || rl.rlim_max > static_cast<rlim_t>(fileport::kPrivate))) {
      rl.rlim_cur = (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < 4096) ? rl.rlim_max : 4096;
      setrlimit(RLIMIT_NOFILE, &rl);
    }
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0)
      can_promote = rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur > static_cast<rlim_t>(fileport::kPrivate);
  }

  auto* st = static_cast<SharedState*>(
      mmap(nullptr, sizeof(SharedState), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
  if (st == MAP_FAILED) { perror("mmap"); return 2; }
  new (st) SharedState();
  char sock_name[96];
  snprintf(sock_name, sizeof sock_name, "@idroid-gpuexittest-%d", static_cast<int>(getpid()));
  // Fork the fake GPU host before spawning any threads so every fork() in main() happens
  // while the parent process is single-threaded.
  fflush(stdout); fflush(stderr);
  pid_t host_pid = fork();
  if (host_pid < 0) { perror("fork"); return 2; }
  if (host_pid == 0) {
    FakeGpuHost host;
    host.run(st, sock_name);
    _exit(0);
  }
  if (!wait_until([&] { return st->host_ready.load(std::memory_order_acquire) != 0; }) ||
      st->host_ready.load(std::memory_order_acquire) < 0) {
    st->host_stop.store(1, std::memory_order_release);
    int hst = 0;
    while (waitpid(host_pid, &hst, 0) < 0 && errno == EINTR) {}
    fprintf(stderr, "FAIL start fake gpu-host\n");
    munmap(st, sizeof(SharedState));
    return 2;
  }
  check(gpu::use_host(sock_name), "gpu::use_host connects");

  // 1. gpu::reset() disconnects client, closes g_ram_fd, and lets fresh opens recover.
  int ram_fd = -1, ram_fd2 = -1;
  uint64_t ram_sz = 0, ram_sz2 = 0;
  check(gpu::surface_ram(&ram_fd, &ram_sz) && ram_fd >= 0 && ram_sz == kRamSize, "surface_ram fetches fd");
  if (can_promote) check(ram_fd >= fileport::kPrivate, "surface_ram promotes g_ram_fd >= kPrivate");
  check(gpu::open(gpu::kBundleClient) == 0 && call_method() == 0 &&
            st->open_count.load() == 1 && st->active_clients.load() == 1,
        "first method opens host client");
  gpu::reset();
  check(wait_until([&] { return st->active_clients.load() == 0; }) && fcntl(ram_fd, F_GETFD) == -1 &&
            errno == EBADF && call_method() == kIOReturnNotOpen && st->open_count.load() == 1,
        "gpu::reset() disconnects client, closes g_ram_fd, and blocks method until re-open");
  check(gpu::open(gpu::kBundleClient) == 0 && call_method() == 0 && st->open_count.load() == 2 &&
            gpu::surface_ram(&ram_fd2, &ram_sz2) && ram_fd2 >= 0,
        "post-reset open/method/surface_ram recover cleanly");
  gpu::reset();
  check(wait_until([&] { return st->active_clients.load() == 0; }), "second gpu::reset() disconnects");

  // 2. event_method() require_open (closed + TOCTOU teardown inside tell_gone_ports()).
  std::vector<uint64_t> eout(1);
  const int opens_before = st->open_count.load();
  check(gpu::event_method(7, 10, {1, 2, 3}, eout) == kIOReturnBadArgument &&
            st->open_count.load() == opens_before,
        "event_method when closed returns kIOReturnBadArgument without dialing");
  check(gpu::open(gpu::kBundleClient) == 0, "open client for event_method require_open test");
  gpu::event_port_gone(77);
  st->pause_hit = 0; st->pause_release = 0;
  st->pause_op.store(gpulink::kEventUnname, std::memory_order_release);
  std::atomic<int32_t> event_ret{0};
  std::thread caller([&] {
    std::vector<uint64_t> out(1);
    event_ret.store(gpu::event_method(7, 10, {1, 2, 3}, out), std::memory_order_release);
  });
  check(wait_until([&] { return st->pause_hit.load(std::memory_order_acquire) >= 1; }),
        "event_method pauses inside tell_gone_ports()");
  gpu::close(gpu::kBundleClient);
  st->pause_release.store(1, std::memory_order_release);
  st->pause_op.store(0, std::memory_order_release);
  caller.join();
  check(event_ret.load() == kIOReturnNotOpen && st->open_count.load() == opens_before &&
            st->active_clients.load() == 0,
        "event_method require_open refuses re-open after concurrent close");

  // 3. POSIX_SPAWN_SETEXEC ordering under RLIMIT_NOFILE <= 2000.
  check(run_in_child(test_setexec_low_nofile, st) == 0, "POSIX_SPAWN_SETEXEC ordering child passed");

  // 4. gpu::reset_on_exit() in-flight teardown and contended g_lock.
  check(run_in_child(test_reset_on_exit_inflight, st) == 0, "reset_on_exit in-flight child passed");
  check(run_in_child(test_reset_on_exit_contended, st) == 0, "reset_on_exit contended child passed");

  st->host_stop.store(1, std::memory_order_release);
  int host_status = 0;
  while (waitpid(host_pid, &host_status, 0) < 0 && errno == EINTR) {}
  munmap(st, sizeof(SharedState));
  printf(failures ? "FAILED\n" : "done\n");
  return failures != 0;
}
