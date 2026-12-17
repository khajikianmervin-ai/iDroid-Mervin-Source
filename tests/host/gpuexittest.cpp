// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of GPU client teardown on exec and exit (kernel/gpu.cpp, kernel/proc.cpp):
//   - gpu::reset() disconnects the host client, closes cached g_ram_fd, and drops open state.
//   - gpu::event_method() enforces require_open across tell_gone_ports() (no TOCTOU re-open).
//   - POSIX_SPAWN_SETEXEC ordering under RLIMIT_NOFILE <= 2000 avoids closing/aliasing low g_ram_fd.
//   - gpu::begin_setexec() drains active SurfaceRam borrows and blocks repopulation until reset().
//   - gpu::begin_setexec() retains returning/kAttach sockets until mappings are revoked, drains
//     in-flight client and clientless sockets before returning, blocks new clientless sockets
//     during SETEXEC, preserves surface cleanup + gone-port queues, avoids self-deadlock on
//     the SETEXEC thread's own port-action surface cleanup, unblocks cleanup on fatal exit,
//     synchronizes surface_lock across recoverable SETEXEC and fails it on exit, distinguishes
//     intact vs broken failures, and runs before SETEXEC mutates process identity or Mach ports.
//   - gpu::reset_on_exit(), begin_setexec(), and reset() revoke MAP_SHARED blocks before disconnect.
//   - gpu::reset_on_exit() aborts in-flight calls, blocks re-opens, and avoids g_lock deadlock.
//   scripts/test-host.sh
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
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
#include <map>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "../../kernel/fileport.h"
#include "../../kernel/gpu.h"
#include "../../kernel/gpu_link.h"
#include "../../kernel/iosurface.h"
#include "../../kernel/memobj.h"
#include "../../kernel/path.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"
#if defined(__aarch64__)
#include "../../kernel/battery.h"
#include "../../kernel/bsd_aio.h"
#include "../../kernel/commpage.h"
#include "../../kernel/darwin.h"
#include "../../kernel/hostlink.h"
#include "../../kernel/identity.h"
#include "../../kernel/iokit.h"
#include "../../kernel/ipc.h"
#include "../../kernel/kevent.h"
#include "../../kernel/loader.h"
#include "../../kernel/proc.h"
#include "../../kernel/signals.h"
#include "../../kernel/threads.h"
#include "../../kernel/torch.h"
#include "../../kernel/trap.h"
#include "../../kernel/wifi.h"
#endif

namespace idroid {
char g_exe_path[1024] = "/usr/bin/gpuexittest";
uint32_t g_log_mask = 0;
void logf(const char*, ...) {}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
  fputc('\n', stderr); abort();
}
namespace iosurface {
bool pages_for_gpu(uint32_t, uint64_t, uint64_t, uint64_t*, uint64_t*) { return false; }
#if defined(__aarch64__)
void before_fork() {}
void after_fork(bool) {}
void reset_after_fork() {}
void finish_fork_cleanup() {}
void reset() {}
#endif
}  // namespace iosurface
namespace path {
const char* root() { return ""; }
size_t root_len() { return 0; }
#if defined(__aarch64__)
const char* cwd() { return "/"; }
const char* process_cwd() { return "/"; }
int chdir(const char*, bool) { return 0; }
void fork_child() {}
int resolve(const char* guest, bool, char* host_out, char* guest_out, const char*, bool) {
  if (!guest || !*guest) return darwin::ENOENT_;
  if (host_out) snprintf(host_out, kMax, "%s", guest);
  if (guest_out) snprintf(guest_out, kMax, "%s", guest);
  return 0;
}
#endif
}  // namespace path
namespace vm {
uint64_t allocate(uint64_t len, uint64_t, uint64_t) {
  void* p = mmap(nullptr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  return p == MAP_FAILED ? 0 : reinterpret_cast<uint64_t>(p);
}
void release(uint64_t addr, uint64_t len) {
  if (addr) munmap(reinterpret_cast<void*>(addr), len);
}
#if defined(__aarch64__)
void before_fork() {}
void after_fork() {}
#endif
}  // namespace vm
namespace shm {
void* alloc(size_t size) {
  void* p = calloc(1, size ? size : 16);
  if (!p) fatal("gpuexittest: shm alloc failed");
  return p;
}
void Lock::lock() {
  for (uint32_t exp = 0; !s_.compare_exchange_weak(exp, 1, std::memory_order_acquire, std::memory_order_relaxed); exp = 0)
    sched_yield();
}
void Lock::unlock() { s_.store(0, std::memory_order_release); }
void wake_all(std::atomic<uint32_t>*) {}
bool wait(std::atomic<uint32_t>*, uint32_t, int64_t, bool*) { return false; }
#if defined(__aarch64__)
void reset_after_fork() {}
void quiesce_others() {}
#endif
}  // namespace shm
#if defined(__aarch64__)
char g_log_only[256] = {};
void log_program(const char*) {}
void probes_before_fork() {}
void probes_after_fork() {}
void probes_enable(bool) {}
bool guest_sigchld_autoreap() { return false; }
void guest_signals_on_fork(ThreadHost*) {}
void guest_signals_reset_default(uint32_t) {}
void guest_signals_set_mask(ThreadHost*, uint32_t) {}
void guest_signals_on_exec(ThreadHost*) {}
ThreadHost* current_thread() { return nullptr; }
ThreadHost* thread_prepare() { return nullptr; }
namespace commpage {
uint64_t absolute_time() { return 0; }
void install() {}
}  // namespace commpage
namespace identity {
bool mac() { return false; }
bool phone() { return false; }
bool watch() { return false; }
}  // namespace identity
namespace battery {
void before_fork() {}
void after_fork(bool) {}
}  // namespace battery
namespace hostlink {
void battery_before_fork() {}
void battery_after_fork(bool) {}
void volume_before_fork() {}
void volume_after_fork(bool) {}
void torch_before_fork() {}
void torch_after_fork(bool) {}
void wifi_before_fork() {}
void wifi_after_fork(bool) {}
}  // namespace hostlink
namespace torch {
void before_fork() {}
void after_fork(bool) {}
void on_process_exit() {}
void release_process(int32_t) {}
}  // namespace torch
namespace wifi {
void before_fork() {}
void after_fork(bool) {}
}  // namespace wifi
namespace fileport {
void before_fork() {}
void after_fork(bool) {}
bool is_endpoint(int) { return false; }
}  // namespace fileport
namespace iokit {
void reset_after_fork() {}
}  // namespace iokit
namespace bsd_aio {
void reset() {}
}  // namespace bsd_aio
namespace kevent {
void watch_processes() {}
void reset_after_fork() {}
void fd_gone(int) {}
void fd_duplicated(int, int) {}
}  // namespace kevent
namespace threads {
void reset_after_fork() {}
void kill_others() {}
}  // namespace threads
namespace loader {
const char* shared_cache_dir() { return ""; }
void reset_and_map_shared_cache(const char*) {}
int map_executable(const char*, Image*) { return ENOEXEC; }
uint64_t build_stack(const Image&, const char*, int, const char* const*, const char* const*,
                     uint64_t*, uint64_t*, uint32_t) {
  return 0;
}
int map_dylinker(const char*, Image*) { return ENOEXEC; }
}  // namespace loader

static std::atomic<int> g_open_exec_depth{0};
static std::atomic<int> g_open_exec_begins{0};
static std::atomic<int> g_open_exec_ends{0};
static std::atomic<int> g_special_port_set_calls{0};
static std::atomic<int> g_registered_set_calls{0};
static std::atomic<int> g_close_guest_slot_calls{0};
static std::atomic<int> g_guest_crashed_calls{0};
static std::atomic<int> g_task_destroy_calls{0};
static std::atomic<bool> g_expect_broken_crash{false};
static std::atomic<bool> g_task_destroy_cleanup_ok{true};
static void (*g_port_action_hook)(bool is_registered) = nullptr;
static void (*g_file_action_hook)(int fd) = nullptr;
static void (*g_task_destroy_hook)() = nullptr;

namespace ipc {
int current_task() { return 0; }
void set_task_comm(int, const char*) {}
int task_create_for_spawn(int32_t, int, bool) { return -1; }
void become_task(int) {}
void task_destroy(int, int32_t) {
  g_task_destroy_calls.fetch_add(1, std::memory_order_relaxed);
  if (g_task_destroy_hook) g_task_destroy_hook();
}
void set_reclaim_buffer(uint64_t, uint64_t) {}
int special_port_set(int, int, uint32_t) {
  g_special_port_set_calls.fetch_add(1, std::memory_order_relaxed);
  if (g_port_action_hook) g_port_action_hook(false);
  return 0;
}
int registered_set(int, int, uint32_t) {
  g_registered_set_calls.fetch_add(1, std::memory_order_relaxed);
  if (g_port_action_hook) g_port_action_hook(true);
  return 0;
}
mig::Kobj kobject_of(uint32_t port, uint64_t* data) {
  if (port == 0x703u) {
    if (data) *data = 777777;
    return mig::Kobj::kAuditSession;
  }
  return mig::Kobj::kNone;
}
void kobject_destroy(uint32_t) {}
int port_deallocate(uint32_t) { return 0; }
uint32_t kobject_port(mig::Kobj, uint64_t) { return 0; }
}  // namespace ipc

namespace trap {
bool entitlement(const char*, const char*, char*, size_t) { return false; }
bool begin_open_exec() {
  if (g_open_exec_depth.fetch_add(1, std::memory_order_acq_rel) != 0) {
    g_open_exec_depth.fetch_sub(1, std::memory_order_acq_rel);
    return false;
  }
  g_open_exec_begins.fetch_add(1, std::memory_order_relaxed);
  return true;
}
void end_open_exec() {
  g_open_exec_depth.fetch_sub(1, std::memory_order_acq_rel);
  g_open_exec_ends.fetch_add(1, std::memory_order_relaxed);
}
[[noreturn]] void guest_crashed(int sig) {
  g_guest_crashed_calls.fetch_add(1, std::memory_order_relaxed);
  if (g_expect_broken_crash.load(std::memory_order_acquire)) {
    const bool clean_before_crash =
        sig == SIGKILL &&
        g_open_exec_depth.load(std::memory_order_acquire) == 0 &&
        g_special_port_set_calls.load(std::memory_order_acquire) == 0 &&
        g_registered_set_calls.load(std::memory_order_acquire) == 0 &&
        g_close_guest_slot_calls.load(std::memory_order_acquire) == 0 &&
        proc::persona_of_pid(proc::self_pid()) == proc::kNoPersona &&
        !proc::sandboxed(proc::self_pid());
    proc::on_exit(proc::linux_signal_to_darwin(sig));
    const bool exit_ran = g_task_destroy_calls.load(std::memory_order_acquire) == 1 &&
                          g_task_destroy_cleanup_ok.load(std::memory_order_acquire);
    _exit((clean_before_crash && exit_ran) ? 77 : 78);
  }
  _exit(128 + sig);
}
void open_before_fork() {}
void open_after_fork(bool) {}
void reset_fd_slots_after_fork() {}
void reset_sync_after_fork() {}
void necp_before_fork() {}
void necp_after_fork() {}
void necp_reset(NecpReset) {}
void necp_duplicated(int, int, bool, bool) {}
void net_fd_closed(int) {}
int spawn_open(const char*, int, unsigned) { return -1; }
int replace_guest_slot(int, int, int) { return -1; }
int close_guest_slot(int fd) {
  g_close_guest_slot_calls.fetch_add(1, std::memory_order_relaxed);
  if (g_file_action_hook) g_file_action_hook(fd);
  return 0;
}
}  // namespace trap
#endif
}  // namespace idroid

#if defined(__aarch64__)
extern "C" void idroid_enter_guest_regs(const uint64_t*) __attribute__((noreturn));
extern "C" void idroid_enter_guest_regs(const uint64_t*) { _exit(99); }
#endif

using namespace idroid;

namespace {

constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xE00002C2);
constexpr int32_t kIOReturnNotOpen = static_cast<int32_t>(0xE00002CD);
constexpr int32_t kIOReturnAborted = static_cast<int32_t>(0xE00002EB);
constexpr uint32_t kRgfxSelOpenContext = 0x100;
constexpr uint32_t kTestSelMapBlock = 0x101;
constexpr uint32_t kTestSelMapBlock2 = 0x103;
constexpr uint64_t kRamSize = 64 * 1024;
constexpr uint64_t kRegionSize = 16ull << 20;
constexpr uint64_t kRegionBackingSize = 64 * 1024;
constexpr uint64_t kTestBlockOffset = 16 * 1024;
constexpr uint64_t kTestBlock2Offset = 32 * 1024;
constexpr uint64_t kTestBlockSize = 16 * 1024;

struct DeviceRecord {
  uint32_t magic, wire_version;
  uint64_t region_size, features, taken;
  uint32_t features_ext, device_info_size, video_caps_size, reserved;
};
static_assert(sizeof(DeviceRecord) == 48);

struct SharedState {
  std::atomic<int> host_ready{0}, host_stop{0};
  std::atomic<int> open_count{0}, attach_count{0}, active_clients{0};
  std::atomic<int> surface_ram_count{0}, surface_lock_count{0}, surface_gone_count{0};
  std::atomic<int> region_byte_on_close{-1};
  std::atomic<uint32_t> pause_op{0}, pause_op2{0};
  std::atomic<int> pause_hit{0}, pause_release{0};
  std::atomic<int> pause_hit2{0}, pause_release2{0};
  std::atomic<uint64_t> drop_unname_target{0};
  std::atomic<int> unname_count{0};
  std::atomic<uint64_t> unname_log[16]{};
  std::atomic<int> port_action_ok_count{0};
  std::atomic<int> file_action_fds_clean{0};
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

void bound_child(pid_t parent_pid, unsigned seconds) {
  prctl(PR_SET_PDEATHSIG, SIGKILL);
  if (getppid() != parent_pid) _exit(1);
  alarm(seconds);
}

bool mapping_perms(uint64_t addr, char (&perms)[5]) {
  FILE* f = fopen("/proc/self/maps", "re");
  if (!f) return false;
  char line[512];
  bool found = false;
  while (fgets(line, sizeof line, f)) {
    unsigned long long lo = 0, hi = 0;
    char p[8] = {};
    if (sscanf(line, "%llx-%llx %7s", &lo, &hi, p) == 3 && addr >= lo && addr < hi) {
      memcpy(perms, p, 4);
      perms[4] = '\0';
      found = true;
      break;
    }
  }
  fclose(f);
  return found;
}

int32_t call_method() {
  std::vector<uint64_t> out(1);
  std::vector<uint8_t> so;
  return gpu::method(gpu::kBundleClient, 3, {}, "", 0, out, so);
}

bool map_test_block(uint64_t* window_out, uint64_t* block_out) {
  if (gpu::open(gpu::kBundleClient) != 0) return false;
  std::vector<uint64_t> ctx_out(5, 0);
  std::vector<uint8_t> so;
  if (gpu::method(gpu::kBundleClient, kRgfxSelOpenContext, {}, "", 0, ctx_out, so) != 0 ||
      ctx_out[3] == 0 || ctx_out[4] != kRegionSize)
    return false;
  std::vector<uint64_t> alloc_out(1, 0);
  if (gpu::method(gpu::kBundleClient, kTestSelMapBlock, {}, "", 0, alloc_out, so) != 0) return false;
  *window_out = ctx_out[3];
  *block_out = ctx_out[3] + kTestBlockOffset;
  return true;
}

bool map_second_test_block(uint64_t window, uint64_t* block2_out) {
  std::vector<uint64_t> alloc_out(1, 0);
  std::vector<uint8_t> so;
  if (gpu::method(gpu::kBundleClient, kTestSelMapBlock2, {}, "", 0, alloc_out, so) != 0) return false;
  *block2_out = window + kTestBlock2Offset;
  return true;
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
  struct Client {
    uint64_t id = 0, key = 0;
    bool closed = false;
    int connections = 0;
  };

  SharedState* st = nullptr;
  std::string sock_name;
  int listen_fd = -1, region_fd = -1, ram_fd = -1;
  std::atomic<uint64_t> next_client{1}, next_event{1};
  std::mutex clients_lock;
  std::map<uint64_t, Client> clients;
  std::vector<std::thread> workers;

  void run(SharedState* shared, const char* name) {
    st = shared;
    sock_name = name;
    region_fd = make_backing_file(kRegionBackingSize);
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
    uint64_t client_id = 0;
    auto wait_pause = [&](std::atomic<int>& hit, std::atomic<int>& rel) -> bool {
      hit.fetch_add(1, std::memory_order_release);
      while (!rel.load(std::memory_order_acquire) &&
             !st->host_stop.load(std::memory_order_acquire)) {
        char c;
        pollfd hp{fd, POLLIN, 0};
        if (poll(&hp, 1, 0) > 0) {
          ssize_t r = recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
          if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) return true;
        }
        usleep(1000);
      }
      return false;
    };
    while (!st->host_stop.load(std::memory_order_acquire)) {
      pollfd p{fd, POLLIN, 0};
      if (poll(&p, 1, 20) <= 0) continue;
      gpulink::Request rq{};
      ssize_t n;
      do n = recv(fd, &rq, sizeof rq, 0); while (n < 0 && errno == EINTR);
      if (n < static_cast<ssize_t>(sizeof rq)) break;
      uint64_t opened_id = 0;
      if (rq.op == gpulink::kOpen) {
        opened_id = next_client.fetch_add(1, std::memory_order_relaxed);
        {
          std::lock_guard<std::mutex> hold(clients_lock);
          clients[opened_id] = Client{opened_id, 0x55aa1234ull, false, 1};
        }
        client_id = opened_id;
        st->open_count.fetch_add(1, std::memory_order_release);
        st->active_clients.fetch_add(1, std::memory_order_release);
      }
      if (rq.op != 0 && rq.op == st->pause_op.load(std::memory_order_acquire)) {
        if (wait_pause(st->pause_hit, st->pause_release)) break;
      } else if (rq.op != 0 && rq.op == st->pause_op2.load(std::memory_order_acquire)) {
        if (wait_pause(st->pause_hit2, st->pause_release2)) break;
      }
      gpulink::Reply rp{};
      std::vector<uint8_t> extra;
      int pass_fd = -1;
      bool drop_link = false;
      switch (rq.op) {
        case gpulink::kHello: {
          DeviceRecord rec{0x56444749u, 3, kRegionSize, 0, 0, 0, 64, 0, 0};
          extra.assign(sizeof rec + rec.device_info_size, 0);
          memcpy(extra.data(), &rec, sizeof rec);
          rp.struct_out_size = static_cast<uint32_t>(extra.size());
          break;
        }
        case gpulink::kOpen:
          rp.client = opened_id;
          rp.key = 0x55aa1234ull;
          pass_fd = region_fd;
          break;
        case gpulink::kAttach: {
          std::lock_guard<std::mutex> hold(clients_lock);
          auto it = clients.find(rq.client);
          if (it != clients.end() && it->second.key == rq.key && !it->second.closed) {
            it->second.connections++;
            client_id = it->first;
            st->attach_count.fetch_add(1, std::memory_order_release);
          } else {
            rp.result = kIOReturnNotOpen;
          }
          break;
        }
        case gpulink::kMethod:
          rp.scalars_out = rq.scalars_out;
          if (rq.selector == kTestSelMapBlock) {
            rp.map_offset = kTestBlockOffset;
            rp.map_size = kTestBlockSize;
          } else if (rq.selector == kTestSelMapBlock2) {
            rp.map_offset = kTestBlock2Offset;
            rp.map_size = kTestBlockSize;
          }
          break;
        case gpulink::kSurfaceRam:
          st->surface_ram_count.fetch_add(1, std::memory_order_release);
          rp.scalars_out = 1;
          rp.out[0] = kRamSize;
          pass_fd = ram_fd;
          break;
        case gpulink::kSurfaceLock:
          st->surface_lock_count.fetch_add(1, std::memory_order_release);
          break;
        case gpulink::kSurfaceGone:
          st->surface_gone_count.fetch_add(1, std::memory_order_release);
          break;
        case gpulink::kEventPort:
          rp.scalars_out = 1;
          rp.out[0] = next_event.fetch_add(1, std::memory_order_relaxed);
          break;
        case gpulink::kEventUnname: {
          const uint64_t target = st->drop_unname_target.load(std::memory_order_acquire);
          if (target != 0 && rq.in[0] == target) {
            drop_link = true;
            break;
          }
          const int idx = st->unname_count.fetch_add(1, std::memory_order_acq_rel);
          if (idx >= 0 && idx < 16) st->unname_log[idx].store(rq.in[0], std::memory_order_release);
          break;
        }
        default: rp.scalars_out = rq.scalars_out; break;
      }
      if (drop_link) break;
      if (!send_reply(fd, rp, extra.data(), extra.size(), pass_fd)) break;
    }
    close(fd);
    if (client_id != 0) {
      // Mirror gpu-host.cpp detach(): the first socket disconnect closes the whole client.
      bool closer = false;
      {
        std::lock_guard<std::mutex> hold(clients_lock);
        auto it = clients.find(client_id);
        if (it != clients.end()) {
          if (!it->second.closed) {
            it->second.closed = true;
            closer = true;
          }
          if (--it->second.connections <= 0) clients.erase(it);
        }
      }
      if (closer) {
        uint8_t byte = 0;
        if (pread(region_fd, &byte, 1, static_cast<off_t>(kTestBlockOffset)) == 1)
          st->region_byte_on_close.store(byte, std::memory_order_release);
        st->active_clients.fetch_sub(1, std::memory_order_release);
      }
    }
  }
};

int run_in_child(void (*fn)(SharedState*), SharedState* st) {
  fflush(stdout); fflush(stderr);
  const pid_t parent_pid = getpid();
  gpu::before_fork();
  pid_t pid = fork();
  gpu::after_fork(pid == 0);
  if (pid < 0) return -1;
  if (pid == 0) {
    bound_child(parent_pid, 25);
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

void verify_block_revoked(SharedState* st, uint8_t marker, void (*teardown)(), const char* label) {
  int pfd[2] = {-1, -1};
  if (pipe(pfd) != 0) { check(false, label); return; }
  uint64_t window = 0, block = 0;
  if (!map_test_block(&window, &block)) {
    close(pfd[0]); close(pfd[1]);
    check(false, label);
    return;
  }
  char perms_before[5] = {}, perms_after[5] = {};
  const bool mapped_shared = mapping_perms(block, perms_before) && strcmp(perms_before, "rw-s") == 0;
  const uint8_t in_byte = marker;
  uint8_t out_byte = 0;
  const bool wrote_before = write(pfd[1], &in_byte, 1) == 1 &&
                            read(pfd[0], reinterpret_cast<void*>(block), 1) == 1 &&
                            write(pfd[1], reinterpret_cast<const void*>(block), 1) == 1 &&
                            read(pfd[0], &out_byte, 1) == 1 && out_byte == marker;

  st->region_byte_on_close.store(-1, std::memory_order_release);
  const uint64_t gen_before = memobj::g_maps_gen.load(std::memory_order_acquire);
  teardown();
  const bool disconnected = wait_until([&] { return st->active_clients.load(std::memory_order_acquire) == 0; });
  const bool gen_bumped = memobj::g_maps_gen.load(std::memory_order_acquire) > gen_before;
  const bool backing_saw_marker = st->region_byte_on_close.load(std::memory_order_acquire) == marker;

  const uint8_t corrupt = static_cast<uint8_t>(marker ^ 0xff);
  const bool read_faults = write(pfd[1], reinterpret_cast<const void*>(block), 1) == -1 && errno == EFAULT;
  const bool write_faults = write(pfd[1], &corrupt, 1) == 1 &&
                            read(pfd[0], reinterpret_cast<void*>(block), 1) == -1 && errno == EFAULT;
  uint8_t drain = 0;
  (void)read(pfd[0], &drain, 1);
  const bool perms_none = mapping_perms(block, perms_after) && strcmp(perms_after, "---p") == 0;

  close(pfd[0]); close(pfd[1]);
  munmap(reinterpret_cast<void*>(window), kRegionSize);
  check(mapped_shared && wrote_before && disconnected && gen_bumped && backing_saw_marker &&
            read_faults && write_faults && perms_none,
        label);
}

void test_revoke_blocks_on_exit(SharedState* st) {
  verify_block_revoked(st, 0x5a, &gpu::reset_on_exit,
                       "reset_on_exit revokes MAP_SHARED block to PROT_NONE before disconnect");
}

void test_revoke_blocks_on_exec(SharedState* st) {
  verify_block_revoked(st, 0x6b,
                       +[] {
                         check(gpu::begin_setexec() == gpu::SetexecPrep::kOk,
                               "begin_setexec returns kOk on valid revocation");
                       },
                       "begin_setexec revokes MAP_SHARED block to PROT_NONE before disconnect");
  gpu::reset();
  verify_block_revoked(st, 0x7c, &gpu::reset,
                       "gpu::reset revokes MAP_SHARED block to PROT_NONE before disconnect");
}

std::atomic<int> g_sig_entered{0}, g_sig_release{0};
void sigusr1_pause(int) {
  g_sig_entered.store(1, std::memory_order_release);
  while (!g_sig_release.load(std::memory_order_acquire)) poll(nullptr, 0, 1);
}

void test_setexec_retains_returning_and_attach(SharedState* st) {
  uint64_t window = 0, block = 0;
  check(map_test_block(&window, &block) && st->active_clients.load(std::memory_order_acquire) == 1,
        "retain child maps block on active host client");

  std::atomic<bool> borrower_holding{false}, release_borrower{false};
  std::thread borrower([&] {
    auto ram = gpu::acquire_surface_ram();
    borrower_holding.store(static_cast<bool>(ram), std::memory_order_release);
    while (!release_borrower.load(std::memory_order_acquire)) usleep(1000);
  });
  check(wait_until([&] { return borrower_holding.load(std::memory_order_acquire); }),
        "retain child holds SurfaceRam pin");

  st->pause_hit = 0; st->pause_release = 0;
  st->pause_hit2 = 0; st->pause_release2 = 0;
  st->pause_op.store(gpulink::kMethod, std::memory_order_release);
  st->pause_op2.store(gpulink::kAttach, std::memory_order_release);

  std::atomic<int32_t> ret1{-1}, ret2{-1};
  std::thread worker1([&] { ret1.store(call_method(), std::memory_order_release); });
  check(wait_until([&] { return st->pause_hit.load(std::memory_order_acquire) >= 1; }),
        "worker1 reaches paused kMethod on existing client socket");

  const int attaches_before = st->attach_count.load(std::memory_order_acquire);
  std::thread worker2([&] { ret2.store(call_method(), std::memory_order_release); });
  check(wait_until([&] { return st->pause_hit2.load(std::memory_order_acquire) >= 1; }),
        "worker2 reaches paused kAttach on second socket");

  std::atomic<bool> setexec_started{false}, setexec_done{false};
  std::atomic<gpu::SetexecPrep> setexec_prep{gpu::SetexecPrep::kFailedBroken};
  std::thread execer([&] {
    setexec_started.store(true, std::memory_order_release);
    setexec_prep.store(gpu::begin_setexec(), std::memory_order_release);
    setexec_done.store(true, std::memory_order_release);
  });
  check(wait_until([&] { return setexec_started.load(std::memory_order_acquire); }),
        "retain child starts begin_setexec");
  usleep(30000);

  // Release kAttach while begin_setexec is blocked on SurfaceRam: must pool fd, not close it.
  st->pause_release2.store(1, std::memory_order_release);
  st->pause_op2.store(0, std::memory_order_release);
  worker2.join();
  usleep(20000);
  char perms_mid[5] = {};
  check(ret2.load() == kIOReturnNotOpen &&
            st->attach_count.load(std::memory_order_acquire) == attaches_before + 1 &&
            st->active_clients.load(std::memory_order_acquire) == 1 &&
            !setexec_done.load(std::memory_order_acquire) &&
            mapping_perms(block, perms_mid) && strcmp(perms_mid, "rw-s") == 0,
        "completed kAttach during pending SETEXEC keeps client open until mappings are revoked");

  // Release returning kMethod while begin_setexec is still blocked on SurfaceRam: must not close it.
  st->pause_release.store(1, std::memory_order_release);
  st->pause_op.store(0, std::memory_order_release);
  worker1.join();
  usleep(20000);
  check(ret1.load() == 0 && st->active_clients.load(std::memory_order_acquire) == 1 &&
            !setexec_done.load(std::memory_order_acquire) &&
            mapping_perms(block, perms_mid) && strcmp(perms_mid, "rw-s") == 0,
        "returning GPU call during pending SETEXEC keeps client open until mappings are revoked");

  // Releasing SurfaceRam lets begin_setexec revoke mappings and disconnect all pooled sockets.
  release_borrower.store(true, std::memory_order_release);
  borrower.join();
  execer.join();
  char perms_after[5] = {};
  check(setexec_prep.load(std::memory_order_acquire) == gpu::SetexecPrep::kOk &&
            wait_until([&] { return st->active_clients.load(std::memory_order_acquire) == 0; }) &&
            mapping_perms(block, perms_after) && strcmp(perms_after, "---p") == 0,
        "begin_setexec revokes block and closes pooled returning/kAttach sockets once borrower exits");
  munmap(reinterpret_cast<void*>(window), kRegionSize);
  gpu::reset();
}

void test_setexec_drains_busy_fds(SharedState* st) {
  struct rlimit rl{};
  if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
    rl.rlim_cur = (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < 1024) ? rl.rlim_max : 1024;
    setrlimit(RLIMIT_NOFILE, &rl);
  }
  bool had[1024] = {};
  for (int fd = 0; fd < 1024; ++fd) had[fd] = fcntl(fd, F_GETFD) >= 0;
  check(gpu::open(gpu::kBundleClient) == 0 && call_method() == 0 &&
            st->active_clients.load(std::memory_order_acquire) == 1,
        "drain child opens host client");
  int busy_fd = -1;
  for (int fd = 0; fd < 1024; ++fd) {
    if (had[fd]) continue;
    struct stat fst{};
    if (fstat(fd, &fst) == 0 && S_ISSOCK(fst.st_mode)) { busy_fd = fd; break; }
  }
  check(busy_fd >= 0 && busy_fd < 1024, "drain child locates low client socket fd");
  if (busy_fd < 0) return;

  struct sigaction sa{}, old_sa{};
  sa.sa_handler = sigusr1_pause;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  check(sigaction(SIGUSR1, &sa, &old_sa) == 0, "drain child installs SIGUSR1 pause handler");

  g_sig_entered.store(0, std::memory_order_release);
  g_sig_release.store(0, std::memory_order_release);
  st->pause_hit = 0; st->pause_release = 0;
  st->pause_op.store(gpulink::kMethod, std::memory_order_release);

  std::atomic<int32_t> worker_ret{0};
  std::thread worker([&] { worker_ret.store(call_method(), std::memory_order_release); });
  check(wait_until([&] { return st->pause_hit.load(std::memory_order_acquire) >= 1; }),
        "worker holds busy socket in-flight at fake gpu-host");

  pthread_kill(worker.native_handle(), SIGUSR1);
  check(wait_until([&] { return g_sig_entered.load(std::memory_order_acquire) == 1; }),
        "worker pauses in SIGUSR1 before give_connection closes busy fd");

  std::atomic<bool> setexec_done{false};
  std::atomic<gpu::SetexecPrep> setexec_prep{gpu::SetexecPrep::kFailedBroken};
  std::thread execer([&] {
    setexec_prep.store(gpu::begin_setexec(), std::memory_order_release);
    setexec_done.store(true, std::memory_order_release);
  });
  check(wait_until([&] { return st->active_clients.load(std::memory_order_acquire) == 0; }),
        "begin_setexec shuts down busy socket and disconnects host client");
  usleep(30000);
  check(!setexec_done.load(std::memory_order_acquire) && fcntl(busy_fd, F_GETFD) >= 0,
        "begin_setexec waits until paused worker closes busy socket fd");

  st->pause_release.store(1, std::memory_order_release);
  st->pause_op.store(0, std::memory_order_release);
  g_sig_release.store(1, std::memory_order_release);
  execer.join();
  check(setexec_prep.load(std::memory_order_acquire) == gpu::SetexecPrep::kOk &&
            fcntl(busy_fd, F_GETFD) == -1 && errno == EBADF,
        "busy socket fd is already closed when begin_setexec returns");

  // Simulate a SETEXEC file action reusing busy_fd immediately after begin_setexec returns.
  int pipefd[2] = {-1, -1};
  const char msg[] = "alive";
  const bool pipe_ok = pipe(pipefd) == 0;
  int rfd = pipefd[0], wfd = pipefd[1];
  if (pipe_ok && wfd == busy_fd) { wfd = dup(wfd); close(pipefd[1]); }
  if (pipe_ok && rfd != busy_fd && dup2(rfd, busy_fd) == busy_fd) { close(rfd); rfd = busy_fd; }
  const bool wrote = pipe_ok && rfd == busy_fd && wfd >= 0 &&
                     write(wfd, msg, sizeof msg) == static_cast<ssize_t>(sizeof msg);
  if (wfd >= 0) close(wfd);
  worker.join();
  sigaction(SIGUSR1, &old_sa, nullptr);
  char buf[sizeof msg] = {};
  check(wrote && worker_ret.load() == kIOReturnAborted && fcntl(busy_fd, F_GETFD) >= 0 &&
            read(busy_fd, buf, sizeof buf) == static_cast<ssize_t>(sizeof msg) &&
            memcmp(buf, msg, sizeof msg) == 0,
        "reused SETEXEC file-action fd is never closed by returning GPU worker");
  if (rfd >= 0) close(rfd);
  gpu::reset();
}

void test_setexec_cleanup_and_gone_ports(SharedState* st) {
  st->unname_count.store(0, std::memory_order_release);
  for (int i = 0; i < 16; ++i) st->unname_log[i].store(0, std::memory_order_release);
  check(gpu::begin_setexec() == gpu::SetexecPrep::kOk, "cleanup child enters SETEXEC");
  const int ram_before = st->surface_ram_count.load(std::memory_order_acquire);
  const int gone_before = st->surface_gone_count.load(std::memory_order_acquire);

  // Normal borrow fails immediately during SETEXEC; final cleanup (wait_for_exec=true) waits.
  auto immediate = gpu::acquire_surface_ram();
  check(!immediate && st->surface_ram_count.load(std::memory_order_acquire) == ram_before,
        "normal acquire_surface_ram returns empty during SETEXEC");

  std::atomic<bool> cleanup_done{false}, cleanup_ok{false};
  std::thread cleaner([&] {
    auto ram = gpu::acquire_surface_ram(/*wait_for_exec=*/true);
    struct stat fst{};
    const bool ok = ram && ram.fd >= 0 && ram.size == kRamSize &&
                    fstat(ram.fd, &fst) == 0 && fst.st_dev == st->ram_dev && fst.st_ino == st->ram_ino;
    cleanup_ok.store(ok, std::memory_order_release);
    cleanup_done.store(true, std::memory_order_release);
  });
  std::atomic<bool> gone_done{false}, gone_ok{false};
  std::thread gone_worker([&] {
    gone_ok.store(gpu::surface_gone(42), std::memory_order_release);
    gone_done.store(true, std::memory_order_release);
  });
  // Non-waiting clientless calls must fail fast during SETEXEC and keep gone ports queued.
  gpu::event_port_gone(88);
  const uint64_t ev_during = gpu::event_port_open();
  usleep(30000);
  check(!cleanup_done.load(std::memory_order_acquire) &&
            !gone_done.load(std::memory_order_acquire) &&
            ev_during == 0 &&
            st->unname_count.load(std::memory_order_acquire) == 0 &&
            st->surface_gone_count.load(std::memory_order_acquire) == gone_before &&
            st->surface_ram_count.load(std::memory_order_acquire) == ram_before,
        "surface_gone and final SurfaceRam cleanup wait during SETEXEC while event_port_open stays blocked");

  // gpu::reset() clears the SETEXEC block and wakes waiting final cleanup and surface_gone.
  gpu::reset();
  cleaner.join();
  gone_worker.join();
  check(cleanup_done.load(std::memory_order_acquire) && cleanup_ok.load(std::memory_order_acquire) &&
            gone_done.load(std::memory_order_acquire) && gone_ok.load(std::memory_order_acquire) &&
            st->surface_ram_count.load(std::memory_order_acquire) == ram_before + 1 &&
            st->surface_gone_count.load(std::memory_order_acquire) == gone_before + 1,
        "wait_for_exec acquire_surface_ram and surface_gone complete cleanly after gpu::reset()");
  check(gpu::event_port_open() != 0 &&
            st->unname_count.load(std::memory_order_acquire) == 1 &&
            st->unname_log[0].load(std::memory_order_acquire) == 88,
        "gone ports queued during SETEXEC drain once gpu::reset() clears the block");

  // tell_gone_ports() must restore unsent names when the host link breaks mid-batch.
  st->unname_count.store(0, std::memory_order_release);
  for (int i = 0; i < 16; ++i) st->unname_log[i].store(0, std::memory_order_release);
  st->drop_unname_target.store(102, std::memory_order_release);
  gpu::event_port_gone(101);
  gpu::event_port_gone(102);
  gpu::event_port_gone(103);
  (void)gpu::event_port_open();
  check(st->unname_count.load(std::memory_order_acquire) == 1 &&
            st->unname_log[0].load(std::memory_order_acquire) == 101,
        "tell_gone_ports stops at broken host link after delivering earlier names");

  st->drop_unname_target.store(0, std::memory_order_release);
  check(gpu::event_port_open() != 0 &&
            st->unname_count.load(std::memory_order_acquire) == 3 &&
            st->unname_log[1].load(std::memory_order_acquire) == 102 &&
            st->unname_log[2].load(std::memory_order_acquire) == 103,
        "tell_gone_ports preserves and retries unsent names after link failure");
  gpu::reset();
}

void test_setexec_plain_socket_drain_and_block(SharedState* st) {
  struct rlimit rl{};
  if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
    rl.rlim_cur = (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < 1024) ? rl.rlim_max : 1024;
    setrlimit(RLIMIT_NOFILE, &rl);
  }
  check(gpu::open(gpu::kBundleClient) == 0 && call_method() == 0 &&
            st->active_clients.load(std::memory_order_acquire) == 1,
        "plain-drain child opens host client");

  bool had_before_gone[1024] = {};
  for (int fd = 0; fd < 1024; ++fd) had_before_gone[fd] = fcntl(fd, F_GETFD) >= 0;

  st->pause_hit = 0; st->pause_release = 0;
  st->pause_op.store(gpulink::kSurfaceGone, std::memory_order_release);
  std::atomic<bool> inflight_ok{false}, inflight_done{false};
  std::thread inflight_gone([&] {
    inflight_ok.store(gpu::surface_gone(77), std::memory_order_release);
    inflight_done.store(true, std::memory_order_release);
  });
  check(wait_until([&] { return st->pause_hit.load(std::memory_order_acquire) >= 1; }),
        "in-flight surface_gone reaches paused fake gpu-host");

  int plain_fd = -1;
  for (int fd = 0; fd < 1024; ++fd) {
    if (had_before_gone[fd]) continue;
    struct stat fst{};
    if (fstat(fd, &fst) == 0 && S_ISSOCK(fst.st_mode)) { plain_fd = fd; break; }
  }
  check(plain_fd >= 0 && plain_fd < 1024, "in-flight surface_gone uses low fd when RLIMIT_NOFILE <= 2000");
  if (plain_fd < 0) {
    st->pause_release.store(1, std::memory_order_release);
    st->pause_op.store(0, std::memory_order_release);
    inflight_gone.join();
    return;
  }

  std::atomic<bool> setexec_done{false};
  std::atomic<gpu::SetexecPrep> setexec_prep{gpu::SetexecPrep::kFailedBroken};
  std::thread execer([&] {
    setexec_prep.store(gpu::begin_setexec(), std::memory_order_release);
    setexec_done.store(true, std::memory_order_release);
  });
  // Client disconnect runs before plain-socket drain so gpu-host drops this process's
  // blocks without making kSurfaceGone wait for its 3 s timeout.
  check(wait_until([&] { return st->active_clients.load(std::memory_order_acquire) == 0; }),
        "begin_setexec disconnects host client while in-flight surface_gone is still pending");
  usleep(30000);
  check(!setexec_done.load(std::memory_order_acquire) &&
            !inflight_done.load(std::memory_order_acquire) &&
            fcntl(plain_fd, F_GETFD) >= 0,
        "begin_setexec waits for in-flight low clientless socket without shutting it down");

  st->pause_release.store(1, std::memory_order_release);
  st->pause_op.store(0, std::memory_order_release);
  inflight_gone.join();
  execer.join();
  check(inflight_ok.load(std::memory_order_acquire) &&
            setexec_prep.load(std::memory_order_acquire) == gpu::SetexecPrep::kOk &&
            fcntl(plain_fd, F_GETFD) == -1 && errno == EBADF,
        "in-flight surface_gone succeeds and closes its low fd before begin_setexec returns");

  // Simulate a SETEXEC file action installing a guest pipe at plain_fd.
  int pipefd[2] = {-1, -1};
  const char msg[] = "plain";
  const bool pipe_ok = pipe(pipefd) == 0;
  int rfd = pipefd[0], wfd = pipefd[1];
  if (pipe_ok && wfd == plain_fd) { wfd = dup(wfd); close(pipefd[1]); }
  if (pipe_ok && rfd != plain_fd && dup2(rfd, plain_fd) == plain_fd) { close(rfd); rfd = plain_fd; }
  const bool wrote = pipe_ok && rfd == plain_fd && wfd >= 0 &&
                     write(wfd, msg, sizeof msg) == static_cast<ssize_t>(sizeof msg);
  if (wfd >= 0) close(wfd);

  bool had_during[1024] = {};
  for (int fd = 0; fd < 1024; ++fd) had_during[fd] = fcntl(fd, F_GETFD) >= 0;

  const int gone_before = st->surface_gone_count.load(std::memory_order_acquire);
  const int lock_before = st->surface_lock_count.load(std::memory_order_acquire);
  std::atomic<bool> blocked_done{false}, blocked_ok{false};
  std::thread blocked_gone([&] {
    blocked_ok.store(gpu::surface_gone(78), std::memory_order_release);
    blocked_done.store(true, std::memory_order_release);
  });
  std::atomic<bool> lock_done{false}, lock_ok{false};
  std::thread blocked_lock([&] {
    lock_ok.store(gpu::surface_lock(1, true), std::memory_order_release);
    lock_done.store(true, std::memory_order_release);
  });
  (void)gpu::event_port_open();
  usleep(40000);

  bool allocated_low_fd = false;
  for (int fd = 0; fd < 1024; ++fd) {
    if (!had_during[fd] && fcntl(fd, F_GETFD) >= 0) { allocated_low_fd = true; break; }
  }
  check(wrote && !allocated_low_fd && !blocked_done.load(std::memory_order_acquire) &&
            !lock_done.load(std::memory_order_acquire) &&
            st->surface_gone_count.load(std::memory_order_acquire) == gone_before &&
            st->surface_lock_count.load(std::memory_order_acquire) == lock_before &&
            fcntl(plain_fd, F_GETFD) >= 0,
        "no low clientless socket fd is allocated during blocked SETEXEC interval");

  gpu::reset();
  blocked_gone.join();
  blocked_lock.join();
  char buf[sizeof msg] = {};
  check(blocked_ok.load(std::memory_order_acquire) && lock_ok.load(std::memory_order_acquire) &&
            st->surface_gone_count.load(std::memory_order_acquire) == gone_before + 1 &&
            st->surface_lock_count.load(std::memory_order_acquire) == lock_before + 1 &&
            fcntl(plain_fd, F_GETFD) >= 0 &&
            read(plain_fd, buf, sizeof buf) == static_cast<ssize_t>(sizeof msg) &&
            memcmp(buf, msg, sizeof msg) == 0,
        "blocked surface_gone and surface_lock complete after gpu::reset() while replaced guest fd stays intact");
  if (rfd >= 0) close(rfd);
  gpu::reset();
}

uint64_t current_vm_bytes() {
  FILE* f = fopen("/proc/self/statm", "re");
  if (!f) return 0;
  unsigned long pages = 0;
  const bool ok = fscanf(f, "%lu", &pages) == 1;
  fclose(f);
  const long pg = sysconf(_SC_PAGESIZE);
  return (ok && pg > 0) ? static_cast<uint64_t>(pages) * static_cast<uint64_t>(pg) : 0;
}

bool rlimit_as_fails_map_fixed() {
  void* p = mmap(nullptr, 16384, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (p == MAP_FAILED) return false;
  bool fails = false;
  struct rlimit saved{};
  if (munmap(static_cast<char*>(p) + 4096, 12288) == 0 && getrlimit(RLIMIT_AS, &saved) == 0) {
    struct rlimit tight = saved;
    tight.rlim_cur = 1;
    if (setrlimit(RLIMIT_AS, &tight) == 0) {
      void* q = mmap(p, 16384, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
      fails = (q == MAP_FAILED);
      (void)setrlimit(RLIMIT_AS, &saved);
    }
  }
  munmap(p, 16384);
  return fails;
}

int count_open_fds() {
  DIR* d = opendir("/proc/self/fd");
  if (!d) return -1;
  const int self_fd = dirfd(d);
  int count = 0;
  while (dirent* e = readdir(d)) {
    if (e->d_name[0] == '.') continue;
    char* end = nullptr;
    const long fd = strtol(e->d_name, &end, 10);
    if (end && *end == '\0' && fd != self_fd) ++count;
  }
  closedir(d);
  return count;
}

bool has_open_fd_matching_inode(dev_t dev, ino_t ino) {
  DIR* d = opendir("/proc/self/fd");
  if (!d) return true;
  const int self_fd = dirfd(d);
  bool found = false;
  while (dirent* e = readdir(d)) {
    if (e->d_name[0] == '.') continue;
    char* end = nullptr;
    const long fd = strtol(e->d_name, &end, 10);
    if (!end || *end != '\0' || fd < 0 || fd == self_fd) continue;
    struct stat fst{};
    if (fstat(static_cast<int>(fd), &fst) == 0 && fst.st_dev == dev && fst.st_ino == ino) {
      found = true;
      break;
    }
  }
  closedir(d);
  return found;
}

bool dirty_surface_ram_page(off_t off, uint8_t marker) {
  auto ram = gpu::acquire_surface_ram();
  return ram && pwrite(ram.fd, &marker, 1, off) == 1;
}

bool punch_and_verify_surface_ram(SharedState* st, off_t off, int* fd_out = nullptr) {
  auto ram = gpu::acquire_surface_ram(/*wait_for_exec=*/true);
  if (fd_out) *fd_out = ram.fd;
  if (!ram || ram.fd < 0 || ram.size != kRamSize) return false;
  struct stat fst{};
  uint8_t byte = 0xff;
  return fstat(ram.fd, &fst) == 0 && fst.st_dev == st->ram_dev && fst.st_ino == st->ram_ino &&
         fallocate(ram.fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, off, 4096) == 0 &&
         pread(ram.fd, &byte, 1, off) == 1 && byte == 0;
}

void test_setexec_owner_surface_cleanup(SharedState* st) {
  check(dirty_surface_ram_page(0, 0x5a) && dirty_surface_ram_page(4096, 0x5b),
        "owner-cleanup child seeds dirty surface RAM pages");
  check(gpu::begin_setexec() == gpu::SetexecPrep::kOk, "owner-cleanup child enters SETEXEC");

  const int fds_before = count_open_fds();
  const int gone_before = st->surface_gone_count.load(std::memory_order_acquire);
  const int ram_before = st->surface_ram_count.load(std::memory_order_acquire);

  // Calling surface_gone() and acquire_surface_ram(true) synchronously on the SETEXEC
  // owner thread must not wait for its own later gpu::reset() and must close ephemeral
  // descriptors before file actions run.
  const bool gone_ok = gpu::surface_gone(99);
  const int fds_after_gone = count_open_fds();
  int eph_fd = -1;
  const bool ram_ok = punch_and_verify_surface_ram(st, 0, &eph_fd);
  const bool eph_closed = eph_fd >= 0 && fcntl(eph_fd, F_GETFD) == -1 && errno == EBADF;
  const int fds_after_ram = count_open_fds();

  // Exercise owned SurfaceRam move-construction and move-assignment.
  int moved_fd1 = -1, moved_fd2 = -1;
  bool move_ok = false;
  {
    gpu::SurfaceRam a = gpu::acquire_surface_ram(/*wait_for_exec=*/true);
    moved_fd1 = a.fd;
    gpu::SurfaceRam b(std::move(a));
    const bool ctor_ok = !a && b && b.fd == moved_fd1 && fcntl(moved_fd1, F_GETFD) >= 0;
    gpu::SurfaceRam c = gpu::acquire_surface_ram(/*wait_for_exec=*/true);
    moved_fd2 = c.fd;
    b = std::move(c);
    const bool assign_closes_old =
        !c && b && b.fd == moved_fd2 && fcntl(moved_fd1, F_GETFD) == -1 && errno == EBADF &&
        fcntl(moved_fd2, F_GETFD) >= 0;
    uint8_t byte = 0xff;
    const bool punch_ok =
        fallocate(b.fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 4096, 4096) == 0 &&
        pread(b.fd, &byte, 1, 4096) == 1 && byte == 0;
    move_ok = ctor_ok && assign_closes_old && punch_ok;
  }
  const bool moved2_closed = moved_fd2 >= 0 && fcntl(moved_fd2, F_GETFD) == -1 && errno == EBADF;
  const int fds_after_move = count_open_fds();
  auto normal_ram = gpu::acquire_surface_ram(/*wait_for_exec=*/false);

  check(fds_before >= 0 && gone_ok && fds_after_gone == fds_before && ram_ok && eph_closed &&
            fds_after_ram == fds_before && move_ok && moved2_closed &&
            fds_after_move == fds_before && !has_open_fd_matching_inode(st->ram_dev, st->ram_ino) &&
            !normal_ram && !gpu::surface_lock(99, true) &&
            st->surface_gone_count.load(std::memory_order_acquire) == gone_before + 1 &&
            st->surface_ram_count.load(std::memory_order_acquire) == ram_before + 3,
        "SETEXEC owner thread completes synchronous surface cleanup with zero leaked fds");
  gpu::reset();
}

void test_setexec_exit_cleanup_unblocks(SharedState* st) {
  // 1. Post-begin_setexec() termination (e.g. setpgid failure): allow_exit_cleanup() +
  //    reset_on_exit() unblocks final IOSurface cleanup while keeping client opens blocked.
  {
    const pid_t parent_pid = getpid();
    fflush(stdout); fflush(stderr);
    gpu::before_fork();
    pid_t pid = fork();
    gpu::after_fork(pid == 0);
    if (pid == 0) {
      bound_child(parent_pid, 20);
      gpu::reset_after_fork();
      failures = 0;
      check(dirty_surface_ram_page(0, 0x61), "exit-unblock ok child seeds dirty RAM");
      check(gpu::open(gpu::kBundleClient) == 0 && call_method() == 0,
            "exit-unblock ok child opens GPU client");
      check(gpu::begin_setexec() == gpu::SetexecPrep::kOk, "exit-unblock ok child enters SETEXEC");

      const int gone_before = st->surface_gone_count.load(std::memory_order_acquire);
      const int ram_before = st->surface_ram_count.load(std::memory_order_acquire);
      const int lock_before = st->surface_lock_count.load(std::memory_order_acquire);
      gpu::allow_exit_cleanup();
      gpu::reset_on_exit();

      std::vector<uint64_t> empty_out;
      std::vector<uint8_t> empty_so;
      const bool blocked_ok =
          gpu::open(gpu::kBundleClient) == kIOReturnNotOpen &&
          gpu::method(gpu::kBundleClient, 3, {}, "", 0, empty_out, empty_so) == kIOReturnNotOpen &&
          gpu::event_port_open() == 0 && !gpu::surface_lock(1, true) &&
          !gpu::acquire_surface_ram(/*wait_for_exec=*/false) &&
          st->surface_lock_count.load(std::memory_order_acquire) == lock_before;
      const bool gone_ok = gpu::surface_gone(55);
      const bool ram_ok = punch_and_verify_surface_ram(st, 0);
      check(blocked_ok && gone_ok && ram_ok &&
                st->surface_gone_count.load(std::memory_order_acquire) == gone_before + 1 &&
                st->surface_ram_count.load(std::memory_order_acquire) == ram_before + 1,
            "allow_exit_cleanup + reset_on_exit unblocks final IOSurface cleanup after begin_setexec");
      fflush(stdout); fflush(stderr);
      _exit(failures != 0);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    check(pid > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "post-begin_setexec exit cleanup subchild passed");
  }

  // 2. kFailedBroken termination: reset_on_exit() alone also unblocks final IOSurface cleanup
  //    while keeping GPU client opens permanently blocked.
  {
    const pid_t parent_pid = getpid();
    fflush(stdout); fflush(stderr);
    gpu::before_fork();
    pid_t pid = fork();
    gpu::after_fork(pid == 0);
    if (pid == 0) {
      bound_child(parent_pid, 20);
      gpu::reset_after_fork();
      failures = 0;
      check(dirty_surface_ram_page(0, 0x62), "exit-unblock broken child seeds dirty RAM");
      uint64_t window = 0, block0 = 0, block1 = 0;
      struct rlimit saved_as{};
      bool clamped_as = false;
      std::thread worker;
      struct sigaction old_sa{};
      bool paused_worker = false;
      if (rlimit_as_fails_map_fixed()) {
        check(map_test_block(&window, &block0) && map_second_test_block(window, &block1),
              "exit-unblock broken child maps two blocks");
        check(munmap(reinterpret_cast<void*>(block1 + 4096), kTestBlockSize - 4096) == 0,
              "exit-unblock broken child punches hole in second block");
        const uint64_t vm_now = current_vm_bytes();
        check(vm_now > 0 && getrlimit(RLIMIT_AS, &saved_as) == 0,
              "exit-unblock broken child reads VmSize and RLIMIT_AS");
        struct rlimit tight_as = saved_as;
        tight_as.rlim_cur = static_cast<rlim_t>(vm_now);
        if (saved_as.rlim_max != RLIM_INFINITY && tight_as.rlim_cur > saved_as.rlim_max)
          tight_as.rlim_cur = saved_as.rlim_max;
        clamped_as = setrlimit(RLIMIT_AS, &tight_as) == 0;
        check(clamped_as, "exit-unblock broken child clamps RLIMIT_AS");
      } else {
        check(map_test_block(&window, &block0), "exit-unblock broken child maps one block");
        struct sigaction sa{};
        sa.sa_handler = sigusr1_pause;
        sigemptyset(&sa.sa_mask);
        check(sigaction(SIGUSR1, &sa, &old_sa) == 0, "exit-unblock broken child installs SIGUSR1");
        g_sig_entered.store(0, std::memory_order_release);
        g_sig_release.store(0, std::memory_order_release);
        st->pause_hit = 0; st->pause_release = 0;
        st->pause_op.store(gpulink::kMethod, std::memory_order_release);
        worker = std::thread([] { (void)call_method(); });
        check(wait_until([&] { return st->pause_hit.load(std::memory_order_acquire) >= 1; }),
              "exit-unblock broken child pauses worker");
        pthread_kill(worker.native_handle(), SIGUSR1);
        check(wait_until([&] { return g_sig_entered.load(std::memory_order_acquire) == 1; }),
              "exit-unblock broken child worker enters SIGUSR1");
        paused_worker = true;
      }

      const gpu::SetexecPrep prep = gpu::begin_setexec();
      if (clamped_as) (void)setrlimit(RLIMIT_AS, &saved_as);
      check(prep == gpu::SetexecPrep::kFailedBroken, "exit-unblock broken child gets kFailedBroken");

      const int gone_before = st->surface_gone_count.load(std::memory_order_acquire);
      const int ram_before = st->surface_ram_count.load(std::memory_order_acquire);
      const int lock_before = st->surface_lock_count.load(std::memory_order_acquire);
      gpu::reset_on_exit();

      std::vector<uint64_t> empty_out;
      std::vector<uint8_t> empty_so;
      const bool blocked_ok =
          gpu::open(gpu::kBundleClient) == kIOReturnNotOpen &&
          gpu::method(gpu::kBundleClient, 3, {}, "", 0, empty_out, empty_so) == kIOReturnNotOpen &&
          gpu::event_port_open() == 0 && !gpu::surface_lock(1, true) &&
          !gpu::acquire_surface_ram(/*wait_for_exec=*/false) &&
          st->surface_lock_count.load(std::memory_order_acquire) == lock_before;
      const bool gone_ok = gpu::surface_gone(56);
      const bool ram_ok = punch_and_verify_surface_ram(st, 0);
      check(blocked_ok && gone_ok && ram_ok &&
                st->surface_gone_count.load(std::memory_order_acquire) == gone_before + 1 &&
                st->surface_ram_count.load(std::memory_order_acquire) == ram_before + 1,
            "kFailedBroken + reset_on_exit unblocks final IOSurface cleanup while keeping client opens blocked");

      if (paused_worker) {
        st->pause_release.store(1, std::memory_order_release);
        st->pause_op.store(0, std::memory_order_release);
        g_sig_release.store(1, std::memory_order_release);
        worker.join();
        sigaction(SIGUSR1, &old_sa, nullptr);
      }
      if (window) munmap(reinterpret_cast<void*>(window), kRegionSize);
      fflush(stdout); fflush(stderr);
      _exit(failures != 0);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    check(pid > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "kFailedBroken exit cleanup subchild passed");
  }
}

void test_surface_lock_intact_and_exit(SharedState* st) {
  // 1. Concurrent surface_lock() during a recoverable kFailedIntact preparation must wait
  //    until rollback and then complete kSurfaceLock with gpu-host.
  {
    // Pre-warm plain socket tracking capacity before any RLIMIT_AS clamp.
    check(gpu::surface_lock(1, true), "surface_lock succeeds in normal operation");
    const int lock_before = st->surface_lock_count.load(std::memory_order_acquire);

    uint64_t window = 0, block = 0;
    struct rlimit saved_as{};
    const bool use_rlimit = rlimit_as_fails_map_fixed();
    std::thread stalled_plain;
    std::atomic<bool> plain_ok{false};
    if (use_rlimit) {
      check(map_test_block(&window, &block) && st->active_clients.load(std::memory_order_acquire) == 1,
            "surface_lock intact child maps block");
      check(munmap(reinterpret_cast<void*>(block + 4096), kTestBlockSize - 4096) == 0 &&
                getrlimit(RLIMIT_AS, &saved_as) == 0,
            "surface_lock intact child prepares first-block revocation failure");
    } else {
      st->pause_hit = 0; st->pause_release = 0;
      st->pause_op.store(gpulink::kSurfaceGone, std::memory_order_release);
      stalled_plain = std::thread([&] {
        plain_ok.store(gpu::surface_gone(92), std::memory_order_release);
      });
      check(wait_until([&] { return st->pause_hit.load(std::memory_order_acquire) >= 1; }),
            "surface_lock intact child pauses in-flight surface_gone");
    }

    std::atomic<bool> borrower_holding{false}, release_borrower{false};
    std::atomic<bool> start_exec{false}, exec_started{false}, exec_done{false};
    std::atomic<gpu::SetexecPrep> exec_prep{gpu::SetexecPrep::kFailedBroken};
    std::atomic<bool> locker_warmed{false}, locker_warm_ok{false};
    std::atomic<bool> start_lock{false}, lock_done{false}, lock_ok{false};

    std::thread borrower([&] {
      {
        auto ram = gpu::acquire_surface_ram();
        borrower_holding.store(static_cast<bool>(ram), std::memory_order_release);
        while (!release_borrower.load(std::memory_order_acquire)) usleep(1000);
      }
      while (!exec_done.load(std::memory_order_acquire)) usleep(1000);
    });
    std::thread execer([&] {
      while (!start_exec.load(std::memory_order_acquire)) usleep(1000);
      exec_started.store(true, std::memory_order_release);
      const gpu::SetexecPrep p = gpu::begin_setexec();
      if (use_rlimit) (void)setrlimit(RLIMIT_AS, &saved_as);
      exec_prep.store(p, std::memory_order_release);
      exec_done.store(true, std::memory_order_release);
    });
    std::thread locker([&] {
      // Warm up this thread (and any sanitizer thread-local stacks) before clamping RLIMIT_AS.
      locker_warm_ok.store(gpu::surface_lock(1, true), std::memory_order_release);
      locker_warmed.store(true, std::memory_order_release);
      while (!start_lock.load(std::memory_order_acquire)) usleep(1000);
      lock_ok.store(gpu::surface_lock(7, true), std::memory_order_release);
      lock_done.store(true, std::memory_order_release);
    });

    check(wait_until([&] {
            return borrower_holding.load(std::memory_order_acquire) &&
                   locker_warmed.load(std::memory_order_acquire);
          }) && locker_warm_ok.load(std::memory_order_acquire),
          "surface_lock intact child holds SurfaceRam pin and warms locker thread");
    const int lock_before2 = st->surface_lock_count.load(std::memory_order_acquire);

    start_exec.store(true, std::memory_order_release);
    check(wait_until([&] { return exec_started.load(std::memory_order_acquire); }),
          "surface_lock intact child enters begin_setexec");
    usleep(30000);

    start_lock.store(true, std::memory_order_release);
    usleep(30000);
    check(!lock_done.load(std::memory_order_acquire) &&
              st->surface_lock_count.load(std::memory_order_acquire) == lock_before2,
          "concurrent surface_lock waits during pending SETEXEC instead of returning early");

    if (use_rlimit) {
      struct rlimit tight_as = saved_as;
      tight_as.rlim_cur = 1;
      check(setrlimit(RLIMIT_AS, &tight_as) == 0, "surface_lock intact child clamps RLIMIT_AS");
    }
    release_borrower.store(true, std::memory_order_release);
    execer.join();
    borrower.join();
    locker.join();
    if (!use_rlimit) {
      st->pause_release.store(1, std::memory_order_release);
      st->pause_op.store(0, std::memory_order_release);
      stalled_plain.join();
      check(plain_ok.load(std::memory_order_acquire), "surface_lock intact paused surface_gone completes");
    }
    check(exec_done.load(std::memory_order_acquire) &&
              exec_prep.load(std::memory_order_acquire) == gpu::SetexecPrep::kFailedIntact &&
              lock_done.load(std::memory_order_acquire) && lock_ok.load(std::memory_order_acquire) &&
              st->surface_lock_count.load(std::memory_order_acquire) == lock_before2 + 1 &&
              lock_before2 == lock_before + 1,
          "surface_lock completes kSurfaceLock after kFailedIntact rollback");
    if (window) munmap(reinterpret_cast<void*>(window), kRegionSize);
    gpu::reset();
  }

  // 2. Concurrent surface_lock() during SETEXEC termination and direct calls after exit must
  //    return false without sending kSurfaceLock.
  {
    check(gpu::begin_setexec() == gpu::SetexecPrep::kOk, "surface_lock exit child enters SETEXEC");
    const int lock_before = st->surface_lock_count.load(std::memory_order_acquire);
    std::atomic<bool> lock_done{false}, lock_ok{true};
    std::thread locker([&] {
      lock_ok.store(gpu::surface_lock(8, false), std::memory_order_release);
      lock_done.store(true, std::memory_order_release);
    });
    usleep(30000);
    check(!lock_done.load(std::memory_order_acquire) &&
              st->surface_lock_count.load(std::memory_order_acquire) == lock_before,
          "surface_lock waits while SETEXEC is blocked before exit");

    gpu::allow_exit_cleanup();
    gpu::reset_on_exit();
    locker.join();
    const bool after_exit = gpu::surface_lock(9, true);
    check(lock_done.load(std::memory_order_acquire) && !lock_ok.load(std::memory_order_acquire) &&
              !after_exit && st->surface_lock_count.load(std::memory_order_acquire) == lock_before,
          "surface_lock returns false on SETEXEC termination and during exit");
  }
}

void test_setexec_revoke_failure_intact_and_broken(SharedState* st) {
  if (!rlimit_as_fails_map_fixed()) {
    printf("ok   skipping RLIMIT_AS revocation failure subtests (host ignores RLIMIT_AS)\n");
    return;
  }

  // 1. Single-block failure on the first block mutates nothing -> kFailedIntact.
  {
    int pfd[2] = {-1, -1};
    check(pipe(pfd) == 0, "intact revoke child creates pipe");
    uint64_t window = 0, block = 0;
    check(map_test_block(&window, &block) && st->active_clients.load(std::memory_order_acquire) == 1,
          "intact revoke child maps block on active host client");
    const uint8_t m1 = 0x33;
    uint8_t got = 0;
    check(write(pfd[1], &m1, 1) == 1 && read(pfd[0], reinterpret_cast<void*>(block), 1) == 1,
          "intact revoke child writes initial marker");
    {
      auto ram = gpu::acquire_surface_ram();
      check(static_cast<bool>(ram), "intact revoke child caches surface RAM before failure");
    }

    // Unmap the tail of the block and clamp RLIMIT_AS so both per-block and whole-window
    // PROT_NONE MAP_FIXED replacements fail with ENOMEM on VMA expansion.
    check(munmap(reinterpret_cast<void*>(block + 4096), kTestBlockSize - 4096) == 0,
          "intact revoke child creates hole inside mapped block");
    struct rlimit saved_as{};
    check(getrlimit(RLIMIT_AS, &saved_as) == 0, "intact revoke child reads RLIMIT_AS");
    struct rlimit tight_as = saved_as;
    tight_as.rlim_cur = 1;
    check(setrlimit(RLIMIT_AS, &tight_as) == 0, "intact revoke child clamps RLIMIT_AS");

    const gpu::SetexecPrep prep = gpu::begin_setexec();
    check(setrlimit(RLIMIT_AS, &saved_as) == 0, "intact revoke child restores RLIMIT_AS");

    char perms_still[5] = {};
    bool ram_recovered = false;
    {
      auto ram = gpu::acquire_surface_ram();
      ram_recovered = static_cast<bool>(ram) && ram.size == kRamSize;
    }
    const uint8_t m2 = 0x44;
    const bool rw_intact =
        write(pfd[1], reinterpret_cast<const void*>(block), 1) == 1 &&
        read(pfd[0], &got, 1) == 1 && got == m1 &&
        write(pfd[1], &m2, 1) == 1 &&
        read(pfd[0], reinterpret_cast<void*>(block), 1) == 1 &&
        write(pfd[1], reinterpret_cast<const void*>(block), 1) == 1 &&
        read(pfd[0], &got, 1) == 1 && got == m2;
    check(prep == gpu::SetexecPrep::kFailedIntact &&
              st->active_clients.load(std::memory_order_acquire) == 1 &&
              mapping_perms(block, perms_still) && strcmp(perms_still, "rw-s") == 0 &&
              rw_intact && ram_recovered && gpu::surface_gone(44) && call_method() == 0,
          "first-block revocation failure returns kFailedIntact with mapping and client intact");

    // Once RLIMIT_AS is restored, a retry of begin_setexec succeeds and revokes cleanly.
    char perms_after[5] = {};
    check(gpu::begin_setexec() == gpu::SetexecPrep::kOk &&
              wait_until([&] { return st->active_clients.load(std::memory_order_acquire) == 0; }) &&
              mapping_perms(block, perms_after) && strcmp(perms_after, "---p") == 0,
          "subsequent begin_setexec succeeds after kFailedIntact rollback");
    close(pfd[0]); close(pfd[1]);
    munmap(reinterpret_cast<void*>(window), kRegionSize);
    gpu::reset();
  }

  // 2. Multi-block partial revocation (block 0 revoked to PROT_NONE, block 1 fails) -> kFailedBroken.
  {
    uint64_t window = 0, block0 = 0, block1 = 0;
    check(map_test_block(&window, &block0) && map_second_test_block(window, &block1) &&
              st->active_clients.load(std::memory_order_acquire) == 1,
          "partial revoke child maps two blocks on active host client");
    char p0[5] = {}, p1[5] = {};
    check(mapping_perms(block0, p0) && strcmp(p0, "rw-s") == 0 &&
              mapping_perms(block1, p1) && strcmp(p1, "rw-s") == 0,
          "both blocks start rw-s");

    // Leave block0 whole so its PROT_NONE replacement succeeds with zero VMA expansion at
    // RLIMIT_AS == current VmSize, while block1 (with a 12 KiB hole) and the whole-window
    // fallback both require VMA expansion and fail with ENOMEM.
    check(munmap(reinterpret_cast<void*>(block1 + 4096), kTestBlockSize - 4096) == 0,
          "partial revoke child creates hole inside second block only");
    struct rlimit saved_as{};
    const uint64_t vm_now = current_vm_bytes();
    check(vm_now > 0 && getrlimit(RLIMIT_AS, &saved_as) == 0,
          "partial revoke child reads current VmSize and RLIMIT_AS");
    struct rlimit tight_as = saved_as;
    tight_as.rlim_cur = static_cast<rlim_t>(vm_now);
    if (saved_as.rlim_max != RLIM_INFINITY && tight_as.rlim_cur > saved_as.rlim_max)
      tight_as.rlim_cur = saved_as.rlim_max;
    check(setrlimit(RLIMIT_AS, &tight_as) == 0, "partial revoke child clamps RLIMIT_AS to VmSize");

    const gpu::SetexecPrep prep = gpu::begin_setexec();
    check(setrlimit(RLIMIT_AS, &saved_as) == 0, "partial revoke child restores RLIMIT_AS");

    char p0_after[5] = {}, p1_after[5] = {};
    auto ram_after = gpu::acquire_surface_ram();
    check(prep == gpu::SetexecPrep::kFailedBroken &&
              mapping_perms(block0, p0_after) && strcmp(p0_after, "---p") == 0 &&
              mapping_perms(block1, p1_after) && strcmp(p1_after, "rw-s") == 0 &&
              st->active_clients.load(std::memory_order_acquire) == 1 &&
              !ram_after && gpu::open(gpu::kBundleClient) == kIOReturnNotOpen,
          "multi-block partial revocation returns kFailedBroken without rolling back");

    gpu::reset_on_exit();
    munmap(reinterpret_cast<void*>(window), kRegionSize);
  }
}

void test_setexec_busy_drain_timeout_broken(SharedState* st) {
  uint64_t window = 0, block = 0;
  check(map_test_block(&window, &block) && st->active_clients.load(std::memory_order_acquire) == 1,
        "drain-timeout child maps block on active host client");
  struct sigaction sa{}, old_sa{};
  sa.sa_handler = sigusr1_pause;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  check(sigaction(SIGUSR1, &sa, &old_sa) == 0, "drain-timeout child installs SIGUSR1 handler");
  g_sig_entered.store(0, std::memory_order_release);
  g_sig_release.store(0, std::memory_order_release);
  st->pause_hit = 0; st->pause_release = 0;
  st->pause_op.store(gpulink::kMethod, std::memory_order_release);
  std::atomic<int32_t> worker_ret{0};
  std::thread worker([&] { worker_ret.store(call_method(), std::memory_order_release); });
  check(wait_until([&] { return st->pause_hit.load(std::memory_order_acquire) >= 1; }),
        "drain-timeout worker pauses in-flight at fake gpu-host");
  pthread_kill(worker.native_handle(), SIGUSR1);
  check(wait_until([&] { return g_sig_entered.load(std::memory_order_acquire) == 1; }),
        "drain-timeout worker enters SIGUSR1 pause");

  const gpu::SetexecPrep prep = gpu::begin_setexec();
  char perms_after[5] = {};
  auto ram_after = gpu::acquire_surface_ram();
  check(prep == gpu::SetexecPrep::kFailedBroken &&
            st->active_clients.load(std::memory_order_acquire) == 0 &&
            mapping_perms(block, perms_after) && strcmp(perms_after, "---p") == 0 &&
            !ram_after && gpu::open(gpu::kBundleClient) == kIOReturnNotOpen,
        "post-teardown busy-drain timeout returns kFailedBroken without rolling back");

  st->pause_release.store(1, std::memory_order_release);
  st->pause_op.store(0, std::memory_order_release);
  g_sig_release.store(1, std::memory_order_release);
  worker.join();
  sigaction(SIGUSR1, &old_sa, nullptr);
  gpu::reset_on_exit();
  munmap(reinterpret_cast<void*>(window), kRegionSize);
  check(worker_ret.load() == kIOReturnAborted,
        "stalled worker observes kIOReturnAborted once released after kFailedBroken");
}

void test_setexec_low_nofile(SharedState* st) {
  struct rlimit rl{};
  if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
    rl.rlim_cur = (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < 1024) ? rl.rlim_max : 1024;
    check(setrlimit(RLIMIT_NOFILE, &rl) == 0, "setexec lowers RLIMIT_NOFILE <= 2000");
  }
  int ram1 = -1;
  uint64_t sz1 = 0;
  {
    auto ram = gpu::acquire_surface_ram();
    ram1 = ram.fd;
    sz1 = ram.size;
  }
  check(ram1 >= 0 && ram1 < 1024 && sz1 == kRamSize,
        "acquire_surface_ram uses low fd when RLIMIT_NOFILE <= 2000");
  check(gpu::open(gpu::kBundleClient) == 0 && call_method() == 0 && st->active_clients.load() == 1,
        "setexec opens host GPU client");

  // POSIX_SPAWN_SETEXEC runs gpu::begin_setexec() before file actions / CLOEXEC_DEFAULT.
  check(gpu::begin_setexec() == gpu::SetexecPrep::kOk, "SETEXEC pre-file-action begin_setexec() returns kOk");
  check(wait_until([&] { return st->active_clients.load() == 0; }) &&
            fcntl(ram1, F_GETFD) == -1 && errno == EBADF,
        "SETEXEC pre-file-action begin_setexec() disconnects client and closes low g_ram_fd");

  int pipefd[2] = {-1, -1};
  const char msg[] = "guest";
  const bool pipe_ok = pipe(pipefd) == 0;
  int rfd = pipefd[0], wfd = pipefd[1];
  if (pipe_ok && wfd == ram1) { wfd = dup(wfd); close(pipefd[1]); }
  if (pipe_ok && rfd != ram1 && dup2(rfd, ram1) == ram1) { close(rfd); rfd = ram1; }
  check(pipe_ok && rfd == ram1 && wfd >= 0 && write(wfd, msg, sizeof msg) == static_cast<ssize_t>(sizeof msg),
        "spawn file action reuses old g_ram_fd slot");
  if (wfd >= 0) close(wfd);

  // exec_image() calls gpu::reset() before iosurface::reset(): must leave ram1 intact.
  gpu::reset();
  int ram2 = -1;
  uint64_t sz2 = 0;
  struct stat ram2_st{};
  char buf[sizeof msg] = {};
  bool ram2_ok = false;
  {
    auto ram = gpu::acquire_surface_ram();
    ram2 = ram.fd;
    sz2 = ram.size;
    ram2_ok = ram && ram2 >= 0 && ram2 != ram1 && sz2 == kRamSize &&
              fstat(ram2, &ram2_st) == 0 && ram2_st.st_dev == st->ram_dev &&
              ram2_st.st_ino == st->ram_ino;
  }
  check(fcntl(ram1, F_GETFD) >= 0 && ram2_ok &&
            read(ram1, buf, sizeof buf) == static_cast<ssize_t>(sizeof msg) &&
            memcmp(buf, msg, sizeof msg) == 0,
        "post-exec acquire_surface_ram reacquires backing fd while reused guest fd stays intact");
  close(ram1);
  gpu::reset();
}

void test_setexec_surface_ram_pin(SharedState* st) {
  std::atomic<int> borrowed_fd{-1};
  std::atomic<bool> borrower_holding{false}, release_borrower{false}, borrower_ok{false};
  std::thread borrower([&] {
    auto ram = gpu::acquire_surface_ram();
    if (!ram || ram.size != kRamSize) {
      borrower_holding.store(true, std::memory_order_release);
      return;
    }
    borrowed_fd.store(ram.fd, std::memory_order_release);
    borrower_holding.store(true, std::memory_order_release);
    while (!release_borrower.load(std::memory_order_acquire)) usleep(1000);
    struct stat fst{};
    void* map = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, ram.fd, 0);
    const bool valid = fcntl(ram.fd, F_GETFD) >= 0 && fstat(ram.fd, &fst) == 0 &&
                       fst.st_dev == st->ram_dev && fst.st_ino == st->ram_ino && map != MAP_FAILED;
    if (map != MAP_FAILED) munmap(map, 4096);
    borrower_ok.store(valid, std::memory_order_release);
  });
  check(wait_until([&] { return borrower_holding.load(std::memory_order_acquire); }) &&
            borrowed_fd.load(std::memory_order_acquire) >= 0,
        "borrower holds active SurfaceRam pin");

  std::atomic<bool> setexec_started{false}, setexec_done{false};
  std::atomic<gpu::SetexecPrep> setexec_prep{gpu::SetexecPrep::kFailedBroken};
  std::thread execer([&] {
    setexec_started.store(true, std::memory_order_release);
    setexec_prep.store(gpu::begin_setexec(), std::memory_order_release);
    setexec_done.store(true, std::memory_order_release);
  });
  check(wait_until([&] { return setexec_started.load(std::memory_order_acquire); }),
        "begin_setexec thread enters teardown");
  usleep(30000);
  const int fd_held = borrowed_fd.load(std::memory_order_acquire);
  check(!setexec_done.load(std::memory_order_acquire) && fcntl(fd_held, F_GETFD) >= 0,
        "begin_setexec waits for active SurfaceRam borrower before closing g_ram_fd");

  release_borrower.store(true, std::memory_order_release);
  borrower.join();
  execer.join();
  check(borrower_ok.load(std::memory_order_acquire) && setexec_done.load(std::memory_order_acquire) &&
            setexec_prep.load(std::memory_order_acquire) == gpu::SetexecPrep::kOk &&
            fcntl(fd_held, F_GETFD) == -1 && errno == EBADF,
        "begin_setexec closes g_ram_fd once SurfaceRam borrower releases");

  const int ram_calls_before = st->surface_ram_count.load(std::memory_order_acquire);
  auto during = gpu::acquire_surface_ram();
  check(!during && during.fd == -1 &&
            st->surface_ram_count.load(std::memory_order_acquire) == ram_calls_before &&
            gpu::open(gpu::kBundleClient) == kIOReturnNotOpen,
        "sibling acquire_surface_ram and open are blocked during SETEXEC without dialing host");

  gpu::reset();
  struct stat after_st{};
  bool after_ok = false;
  {
    auto after = gpu::acquire_surface_ram();
    after_ok = after && after.fd >= 0 && after.size == kRamSize &&
               fstat(after.fd, &after_st) == 0 && after_st.st_dev == st->ram_dev &&
               after_st.st_ino == st->ram_ino;
  }
  check(after_ok && st->surface_ram_count.load(std::memory_order_acquire) == ram_calls_before + 1 &&
            gpu::open(gpu::kBundleClient) == 0 && call_method() == 0,
        "post-exec gpu::reset() allows acquire_surface_ram and GPU open again");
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

#if defined(__aarch64__)
struct SpawnFixture {
  char exe_path[256] = {};
  uint8_t attr[32] = {};
  uint8_t fa[8 + 1040] = {};
  uint8_t pa[8 + 3 * 24] = {};
  uint8_t mx[8 + 144] = {};
  uint32_t persona[4] = {42u, 0x30000u, 501u, 501u};
  uint64_t desc[12] = {};
  const char* argv[2] = {};
  const char* envp[2] = {};

  bool init(bool with_setpgroup = true) {
    const char* dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
    snprintf(exe_path, sizeof exe_path, "%s/gpuexittest-bin-XXXXXX", dir);
    int fd = mkstemp(exe_path);
    if (fd < 0) return false;
    close(fd);
    if (chmod(exe_path, 0755) != 0) {
      unlink(exe_path);
      exe_path[0] = '\0';
      return false;
    }
    // POSIX_SPAWN_SETEXEC (0x40), optionally with POSIX_SPAWN_SETPGROUP (0x02) and pgroup 0 on
    // a session leader: calling proc::setpgid before gpu::begin_setexec() would kill the process.
    const int16_t flags = static_cast<int16_t>(with_setpgroup ? (0x40 | 0x02) : 0x40);
    const int32_t pgroup = 0;
    memcpy(attr + 0, &flags, sizeof flags);
    memcpy(attr + 12, &pgroup, sizeof pgroup);

    // File action: CLOSE fd 5.
    const int32_t fa_count = 1, fa_type = 1, fa_fd = 5;
    memcpy(fa + 4, &fa_count, 4);
    memcpy(fa + 8 + 0, &fa_type, 4);
    memcpy(fa + 8 + 4, &fa_fd, 4);

    // Port actions: PSPA_SPECIAL (0), PSPA_AU_SESSION (2), PSPA_REGISTERED_PORTS (4).
    const int32_t pa_count = 3;
    memcpy(pa + 4, &pa_count, 4);
    auto set_pa = [&](int idx, int32_t type, uint32_t port, int32_t which) {
      uint8_t* p = pa + 8 + idx * 24;
      memcpy(p + 0, &type, 4);
      memcpy(p + 8, &port, 4);
      memcpy(p + 20, &which, 4);
    };
    set_pa(0, 0, 0x503u, 4);
    set_pa(1, 2, 0x703u, 0);
    set_pa(2, 4, 0x603u, 0);

    // Sandbox mac policy extension.
    const int32_t mx_count = 1;
    memcpy(mx + 4, &mx_count, 4);
    snprintf(reinterpret_cast<char*>(mx + 8), 128, "Sandbox");

    desc[1] = reinterpret_cast<uint64_t>(attr);
    desc[3] = reinterpret_cast<uint64_t>(fa);
    desc[5] = reinterpret_cast<uint64_t>(pa);
    desc[6] = sizeof mx;
    desc[7] = reinterpret_cast<uint64_t>(mx);
    desc[10] = sizeof persona;
    desc[11] = reinterpret_cast<uint64_t>(persona);

    argv[0] = exe_path;
    argv[1] = nullptr;
    envp[0] = "HOME=/private/var/mobile/Containers/Data/Application/TEST-UUID";
    envp[1] = nullptr;
    return true;
  }

  ~SpawnFixture() {
    if (exe_path[0]) unlink(exe_path);
  }
};

SharedState* g_hook_st = nullptr;
int g_hook_fds_baseline = -1;

void reset_proc_stub_counters() {
  g_open_exec_depth.store(0, std::memory_order_release);
  g_open_exec_begins.store(0, std::memory_order_release);
  g_open_exec_ends.store(0, std::memory_order_release);
  g_special_port_set_calls.store(0, std::memory_order_release);
  g_registered_set_calls.store(0, std::memory_order_release);
  g_close_guest_slot_calls.store(0, std::memory_order_release);
  g_guest_crashed_calls.store(0, std::memory_order_release);
  g_task_destroy_calls.store(0, std::memory_order_release);
  g_expect_broken_crash.store(false, std::memory_order_release);
  g_task_destroy_cleanup_ok.store(true, std::memory_order_release);
  g_port_action_hook = nullptr;
  g_file_action_hook = nullptr;
  g_task_destroy_hook = nullptr;
  g_hook_st = nullptr;
  g_hook_fds_baseline = -1;
}

void verify_task_destroy_surface_cleanup_hook() {
  std::vector<uint64_t> empty_out;
  std::vector<uint8_t> empty_so;
  const bool client_still_blocked =
      gpu::open(gpu::kBundleClient) == kIOReturnNotOpen &&
      gpu::method(gpu::kBundleClient, 3, {}, "", 0, empty_out, empty_so) == kIOReturnNotOpen &&
      !gpu::surface_lock(1, true) && !gpu::acquire_surface_ram(/*wait_for_exec=*/false);
  const bool gone_ok = gpu::surface_gone(61);
  const bool ram_ok = g_hook_st != nullptr && punch_and_verify_surface_ram(g_hook_st, 0);
  g_task_destroy_cleanup_ok.store(client_still_blocked && gone_ok && ram_ok,
                                  std::memory_order_release);
}

void test_proc_setexec_intact_preserves_state(SharedState* st) {
  SpawnFixture fx;
  check(fx.init(), "proc SETEXEC intact test creates dummy executable");
  if (!fx.exe_path[0]) return;
  proc::init_first(100);
  reset_proc_stub_counters();

  uint64_t window = 0, block = 0;
  struct rlimit saved_as{};
  bool used_rlimit = false;
  std::thread stalled_plain;
  std::atomic<bool> plain_ok{false};

  if (rlimit_as_fails_map_fixed()) {
    used_rlimit = true;
    check(map_test_block(&window, &block) && st->active_clients.load(std::memory_order_acquire) == 1,
          "proc SETEXEC intact child maps GPU block");
    check(munmap(reinterpret_cast<void*>(block + 4096), kTestBlockSize - 4096) == 0 &&
              getrlimit(RLIMIT_AS, &saved_as) == 0,
          "proc SETEXEC intact child prepares single-block revocation failure");
    struct rlimit tight_as = saved_as;
    tight_as.rlim_cur = 1;
    check(setrlimit(RLIMIT_AS, &tight_as) == 0, "proc SETEXEC intact child clamps RLIMIT_AS");
  } else {
    // Under qemu-user (where RLIMIT_AS does not fail MAP_FIXED), trigger kFailedIntact via
    // an in-flight clientless socket timeout with no active GPU client.
    st->pause_hit = 0; st->pause_release = 0;
    st->pause_op.store(gpulink::kSurfaceGone, std::memory_order_release);
    stalled_plain = std::thread([&] {
      plain_ok.store(gpu::surface_gone(91), std::memory_order_release);
    });
    check(wait_until([&] { return st->pause_hit.load(std::memory_order_acquire) >= 1; }),
          "proc SETEXEC intact child pauses in-flight surface_gone");
  }

  trap::Ctx ctx{};
  uint64_t args[5] = {
      0,
      reinterpret_cast<uint64_t>(fx.exe_path),
      reinterpret_cast<uint64_t>(fx.desc),
      reinterpret_cast<uint64_t>(fx.argv),
      reinterpret_cast<uint64_t>(fx.envp),
  };
  const trap::Sys r = proc::posix_spawn(ctx, args);

  if (used_rlimit) {
    check(setrlimit(RLIMIT_AS, &saved_as) == 0, "proc SETEXEC intact child restores RLIMIT_AS");
  } else {
    st->pause_release.store(1, std::memory_order_release);
    st->pause_op.store(0, std::memory_order_release);
    stalled_plain.join();
    check(plain_ok.load(std::memory_order_acquire), "stalled surface_gone completes after release");
  }

  char container[512] = {};
  const proc::Cred cr = proc::cred();
  check(r.err == darwin::ENOMEM_ &&
            g_guest_crashed_calls.load(std::memory_order_acquire) == 0 &&
            g_open_exec_begins.load(std::memory_order_acquire) == 1 &&
            g_open_exec_ends.load(std::memory_order_acquire) == 1 &&
            g_open_exec_depth.load(std::memory_order_acquire) == 0 &&
            proc::pgid_of(100) == 100 &&
            proc::persona_of_pid(100) == proc::kNoPersona &&
            cr.ruid == 0 && cr.euid == 0 && cr.rgid == 0 && cr.egid == 0 &&
            !proc::sandboxed(100) &&
            !proc::container_of_pid(100, container, sizeof container) &&
            proc::asid_of_pid(100) == 100000 &&
            g_special_port_set_calls.load(std::memory_order_acquire) == 0 &&
            g_registered_set_calls.load(std::memory_order_acquire) == 0 &&
            g_close_guest_slot_calls.load(std::memory_order_acquire) == 0,
        "posix_spawn SETEXEC leaves pgid, persona, cred, sandbox, container, asid, ports, and fds intact on kFailedIntact");

  if (window) munmap(reinterpret_cast<void*>(window), kRegionSize);
  gpu::reset();
}

void run_proc_broken_case(SharedState* st, bool use_execve, const char* label) {
  SpawnFixture fx;
  // Disable POSIX_SPAWN_SETPGROUP so an unexpectedly succeeding begin_setexec() cannot
  // accidentally terminate via setpgid failure and mask a broken-GPU regression.
  check(fx.init(/*with_setpgroup=*/false), use_execve ? "proc execve broken test creates dummy executable"
                                                      : "proc SETEXEC broken test creates dummy executable");
  if (!fx.exe_path[0]) return;
  const int gone_before = st->surface_gone_count.load(std::memory_order_acquire);
  const int ram_before = st->surface_ram_count.load(std::memory_order_acquire);
  const pid_t parent_pid = getpid();
  fflush(stdout); fflush(stderr);
  gpu::before_fork();
  pid_t pid = fork();
  gpu::after_fork(pid == 0);
  if (pid < 0) { check(false, label); return; }
  if (pid == 0) {
    bound_child(parent_pid, 20);
    gpu::reset_after_fork();
    proc::init_first(101);
    reset_proc_stub_counters();
    g_expect_broken_crash.store(true, std::memory_order_release);
    g_task_destroy_cleanup_ok.store(false, std::memory_order_release);
    g_hook_st = st;
    g_task_destroy_hook = &verify_task_destroy_surface_cleanup_hook;
    if (!dirty_surface_ram_page(0, 0xa5)) _exit(80);

    uint64_t window = 0, block0 = 0, block1 = 0;
    std::thread worker;
    if (rlimit_as_fails_map_fixed()) {
      if (!map_test_block(&window, &block0) || !map_second_test_block(window, &block1)) _exit(81);
      if (munmap(reinterpret_cast<void*>(block1 + 4096), kTestBlockSize - 4096) != 0) _exit(82);
      struct rlimit saved_as{};
      const uint64_t vm_now = current_vm_bytes();
      if (vm_now == 0 || getrlimit(RLIMIT_AS, &saved_as) != 0) _exit(83);
      struct rlimit tight_as = saved_as;
      tight_as.rlim_cur = static_cast<rlim_t>(vm_now);
      if (saved_as.rlim_max != RLIM_INFINITY && tight_as.rlim_cur > saved_as.rlim_max)
        tight_as.rlim_cur = saved_as.rlim_max;
      if (setrlimit(RLIMIT_AS, &tight_as) != 0) _exit(84);
    } else {
      if (!map_test_block(&window, &block0)) _exit(85);
      struct sigaction sa{};
      sa.sa_handler = sigusr1_pause;
      sigemptyset(&sa.sa_mask);
      if (sigaction(SIGUSR1, &sa, nullptr) != 0) _exit(86);
      g_sig_entered.store(0, std::memory_order_release);
      g_sig_release.store(0, std::memory_order_release);
      st->pause_hit = 0; st->pause_release = 0;
      st->pause_op.store(gpulink::kMethod, std::memory_order_release);
      worker = std::thread([] { (void)call_method(); });
      if (!wait_until([&] { return st->pause_hit.load(std::memory_order_acquire) >= 1; })) _exit(87);
      pthread_kill(worker.native_handle(), SIGUSR1);
      if (!wait_until([&] { return g_sig_entered.load(std::memory_order_acquire) == 1; })) _exit(88);
    }

    trap::Ctx ctx{};
    if (use_execve) {
      uint64_t a[3] = {
          reinterpret_cast<uint64_t>(fx.exe_path),
          reinterpret_cast<uint64_t>(fx.argv),
          reinterpret_cast<uint64_t>(fx.envp),
      };
      (void)proc::execve(ctx, a);
    } else {
      uint64_t a[5] = {
          0,
          reinterpret_cast<uint64_t>(fx.exe_path),
          reinterpret_cast<uint64_t>(fx.desc),
          reinterpret_cast<uint64_t>(fx.argv),
          reinterpret_cast<uint64_t>(fx.envp),
      };
      (void)proc::posix_spawn(ctx, a);
    }
    // Must never return to the old guest image after kFailedBroken.
    _exit(89);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  st->pause_release.store(1, std::memory_order_release);
  st->pause_op.store(0, std::memory_order_release);
  check(WIFEXITED(status) && WEXITSTATUS(status) == 77 &&
            st->surface_gone_count.load(std::memory_order_acquire) == gone_before + 1 &&
            st->surface_ram_count.load(std::memory_order_acquire) > ram_before,
        label);
}

void test_proc_setexec_and_execve_broken_terminate(SharedState* st) {
  run_proc_broken_case(st, /*use_execve=*/false,
                       "posix_spawn SETEXEC terminates via SIGKILL and completes surface cleanup on kFailedBroken");
  run_proc_broken_case(st, /*use_execve=*/true,
                       "execve terminates via SIGKILL and completes surface cleanup on kFailedBroken");
}

void test_proc_setexec_setpgid_fail_allows_cleanup(SharedState* st) {
  SpawnFixture fx;
  // POSIX_SPAWN_SETEXEC | POSIX_SPAWN_SETPGROUP with pgroup 0 on session leader pid 101:
  // begin_setexec() succeeds cleanly and then proc::setpgid() fails with EPERM.
  check(fx.init(/*with_setpgroup=*/true), "proc SETEXEC setpgid-fail test creates dummy executable");
  if (!fx.exe_path[0]) return;
  const int gone_before = st->surface_gone_count.load(std::memory_order_acquire);
  const int ram_before = st->surface_ram_count.load(std::memory_order_acquire);
  const pid_t parent_pid = getpid();
  fflush(stdout); fflush(stderr);
  gpu::before_fork();
  pid_t pid = fork();
  gpu::after_fork(pid == 0);
  if (pid < 0) {
    check(false, "proc SETEXEC setpgid failure unblocks final surface cleanup");
    return;
  }
  if (pid == 0) {
    bound_child(parent_pid, 20);
    gpu::reset_after_fork();
    proc::init_first(101);
    reset_proc_stub_counters();
    g_expect_broken_crash.store(true, std::memory_order_release);
    g_task_destroy_cleanup_ok.store(false, std::memory_order_release);
    g_hook_st = st;
    g_task_destroy_hook = &verify_task_destroy_surface_cleanup_hook;
    if (!dirty_surface_ram_page(0, 0xa6)) _exit(80);
    if (gpu::open(gpu::kBundleClient) != 0 || call_method() != 0) _exit(81);

    trap::Ctx ctx{};
    uint64_t a[5] = {
        0,
        reinterpret_cast<uint64_t>(fx.exe_path),
        reinterpret_cast<uint64_t>(fx.desc),
        reinterpret_cast<uint64_t>(fx.argv),
        reinterpret_cast<uint64_t>(fx.envp),
    };
    (void)proc::posix_spawn(ctx, a);
    _exit(89);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  check(WIFEXITED(status) && WEXITSTATUS(status) == 77 &&
            st->active_clients.load(std::memory_order_acquire) == 0 &&
            st->surface_gone_count.load(std::memory_order_acquire) == gone_before + 1 &&
            st->surface_ram_count.load(std::memory_order_acquire) > ram_before,
        "posix_spawn SETEXEC setpgid failure allows final surface cleanup while blocking client opens");
}

void port_action_surface_cleanup_hook(bool is_registered) {
  if (!g_hook_st) return;
  const int fds_entry = count_open_fds();
  if (g_hook_fds_baseline < 0) g_hook_fds_baseline = fds_entry;
  const bool gone_ok = gpu::surface_gone(is_registered ? 124 : 123);
  const int fds_after_gone = count_open_fds();
  int eph_fd = -1;
  const bool ram_ok = punch_and_verify_surface_ram(g_hook_st, is_registered ? 4096 : 0, &eph_fd);
  const bool eph_closed = eph_fd >= 0 && fcntl(eph_fd, F_GETFD) == -1 && errno == EBADF;
  const int fds_after_ram = count_open_fds();
  const bool blocked_ok = !gpu::acquire_surface_ram(/*wait_for_exec=*/false) &&
                          gpu::open(gpu::kBundleClient) == kIOReturnNotOpen;
  if (fds_entry >= 0 && gone_ok && fds_after_gone == fds_entry && ram_ok && eph_closed &&
      fds_after_ram == fds_entry && blocked_ok) {
    g_hook_st->port_action_ok_count.fetch_add(1, std::memory_order_release);
  }
}

void file_action_fds_clean_hook(int) {
  if (!g_hook_st || g_hook_fds_baseline < 0) return;
  const bool clean = count_open_fds() == g_hook_fds_baseline &&
                     !has_open_fd_matching_inode(g_hook_st->ram_dev, g_hook_st->ram_ino);
  g_hook_st->file_action_fds_clean.store(clean ? 1 : -1, std::memory_order_release);
}

void test_proc_setexec_port_action_surface_cleanup(SharedState* st) {
  SpawnFixture fx;
  check(fx.init(/*with_setpgroup=*/false),
        "proc SETEXEC port-action cleanup test creates dummy executable");
  if (!fx.exe_path[0]) return;
  st->port_action_ok_count.store(0, std::memory_order_release);
  st->file_action_fds_clean.store(0, std::memory_order_release);
  const int gone_before = st->surface_gone_count.load(std::memory_order_acquire);
  const pid_t parent_pid = getpid();
  fflush(stdout); fflush(stderr);
  gpu::before_fork();
  pid_t pid = fork();
  gpu::after_fork(pid == 0);
  if (pid < 0) {
    check(false, "proc SETEXEC port-action surface cleanup avoids deadlock");
    return;
  }
  if (pid == 0) {
    bound_child(parent_pid, 20);
    gpu::reset_after_fork();
    proc::init_first(102);
    reset_proc_stub_counters();
    g_hook_st = st;
    g_port_action_hook = &port_action_surface_cleanup_hook;
    g_file_action_hook = &file_action_fds_clean_hook;
    if (!dirty_surface_ram_page(0, 0x71) || !dirty_surface_ram_page(4096, 0x72)) _exit(80);
    if (gpu::open(gpu::kBundleClient) != 0 || call_method() != 0) _exit(81);

    trap::Ctx ctx{};
    uint64_t a[5] = {
        0,
        reinterpret_cast<uint64_t>(fx.exe_path),
        reinterpret_cast<uint64_t>(fx.desc),
        reinterpret_cast<uint64_t>(fx.argv),
        reinterpret_cast<uint64_t>(fx.envp),
    };
    // Reaches port actions, file actions, gpu::reset(), and exits 127 when loader stub returns ENOEXEC.
    (void)proc::posix_spawn(ctx, a);
    _exit(89);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  check(WIFEXITED(status) && WEXITSTATUS(status) == 127 &&
            st->surface_gone_count.load(std::memory_order_acquire) == gone_before + 2 &&
            st->port_action_ok_count.load(std::memory_order_acquire) == 2 &&
            st->file_action_fds_clean.load(std::memory_order_acquire) == 1,
        "posix_spawn SETEXEC port actions complete surface_gone + RAM hole punch with zero open fds before file actions");
}
#endif

}  // namespace

int main() {
  alarm(120);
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
  const pid_t parent_pid = getpid();
  fflush(stdout); fflush(stderr);
  pid_t host_pid = fork();
  if (host_pid < 0) { perror("fork"); return 2; }
  if (host_pid == 0) {
    bound_child(parent_pid, 120);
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
  {
    auto ram = gpu::acquire_surface_ram();
    ram_fd = ram.fd;
    ram_sz = ram.size;
  }
  check(ram_fd >= 0 && ram_sz == kRamSize, "acquire_surface_ram fetches fd");
  if (can_promote) check(ram_fd >= fileport::kPrivate, "acquire_surface_ram promotes g_ram_fd >= kPrivate");
  check(gpu::open(gpu::kBundleClient) == 0 && call_method() == 0 &&
            st->open_count.load() == 1 && st->active_clients.load() == 1,
        "first method opens host client");
  gpu::reset();
  check(wait_until([&] { return st->active_clients.load() == 0; }) && fcntl(ram_fd, F_GETFD) == -1 &&
            errno == EBADF && call_method() == kIOReturnNotOpen && st->open_count.load() == 1,
        "gpu::reset() disconnects client, closes g_ram_fd, and blocks method until re-open");
  {
    auto ram2 = gpu::acquire_surface_ram();
    ram_fd2 = ram2.fd;
    ram_sz2 = ram2.size;
  }
  check(gpu::open(gpu::kBundleClient) == 0 && call_method() == 0 && st->open_count.load() == 2 &&
            ram_fd2 >= 0 && ram_sz2 == kRamSize,
        "post-reset open/method/acquire_surface_ram recover cleanly");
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

  // 3. POSIX_SPAWN_SETEXEC ordering under RLIMIT_NOFILE <= 2000 and SurfaceRam borrow pin.
  check(run_in_child(test_setexec_low_nofile, st) == 0, "POSIX_SPAWN_SETEXEC ordering child passed");
  check(run_in_child(test_setexec_surface_ram_pin, st) == 0, "SETEXEC SurfaceRam pin child passed");

  // 4. MAP_SHARED GPU block revocation before disconnect (exit, begin_setexec, reset),
  //    returning/kAttach retention, busy/plain fd drain, cleanup + gone-port queues, and
  //    intact vs broken failure handling.
  check(run_in_child(test_revoke_blocks_on_exit, st) == 0, "exit MAP_SHARED block revocation child passed");
  check(run_in_child(test_revoke_blocks_on_exec, st) == 0, "exec MAP_SHARED block revocation child passed");
  check(run_in_child(test_setexec_retains_returning_and_attach, st) == 0,
        "SETEXEC retains returning and kAttach sockets child passed");
  check(run_in_child(test_setexec_drains_busy_fds, st) == 0,
        "SETEXEC drains busy GPU sockets child passed");
  check(run_in_child(test_setexec_cleanup_and_gone_ports, st) == 0,
        "SETEXEC surface cleanup and gone-port retention child passed");
  check(run_in_child(test_setexec_plain_socket_drain_and_block, st) == 0,
        "SETEXEC drains and blocks clientless GPU sockets child passed");
  check(run_in_child(test_setexec_owner_surface_cleanup, st) == 0,
        "SETEXEC owner synchronous surface cleanup child passed");
  check(run_in_child(test_setexec_exit_cleanup_unblocks, st) == 0,
        "SETEXEC fatal exit unblocks surface cleanup child passed");
  check(run_in_child(test_surface_lock_intact_and_exit, st) == 0,
        "surface_lock intact wait and exit failure child passed");
  check(run_in_child(test_setexec_revoke_failure_intact_and_broken, st) == 0,
        "SETEXEC single-block intact and multi-block broken revocation child passed");
  check(run_in_child(test_setexec_busy_drain_timeout_broken, st) == 0,
        "SETEXEC post-teardown busy-drain timeout broken child passed");

  // 5. gpu::reset_on_exit() in-flight teardown and contended g_lock.
  check(run_in_child(test_reset_on_exit_inflight, st) == 0, "reset_on_exit in-flight child passed");
  check(run_in_child(test_reset_on_exit_contended, st) == 0, "reset_on_exit contended child passed");

#if defined(__aarch64__)
  // 6. proc::posix_spawn(SETEXEC) and proc::execve() ordering, port-action cleanup, and exit cleanup.
  check(run_in_child(test_proc_setexec_intact_preserves_state, st) == 0,
        "proc posix_spawn SETEXEC kFailedIntact preserves identity and ports child passed");
  check(run_in_child(test_proc_setexec_port_action_surface_cleanup, st) == 0,
        "proc posix_spawn SETEXEC port-action surface cleanup child passed");
  check(run_in_child(test_proc_setexec_setpgid_fail_allows_cleanup, st) == 0,
        "proc posix_spawn SETEXEC setpgid failure surface cleanup child passed");
  check(run_in_child(test_proc_setexec_and_execve_broken_terminate, st) == 0,
        "proc SETEXEC and execve kFailedBroken termination child passed");
#endif

  st->host_stop.store(1, std::memory_order_release);
  int host_status = 0;
  while (waitpid(host_pid, &host_status, 0) < 0 && errno == EINTR) {}
  munmap(st, sizeof(SharedState));
  printf(failures ? "FAILED\n" : "done\n");
  return failures != 0;
}
