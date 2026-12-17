// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of GPU client teardown on exec and exit (kernel/gpu.cpp):
//   - gpu::reset() disconnects the host client, closes cached g_ram_fd, and drops open state.
//   - gpu::event_method() enforces require_open across tell_gone_ports() (no TOCTOU re-open).
//   - POSIX_SPAWN_SETEXEC ordering under RLIMIT_NOFILE <= 2000 avoids closing/aliasing low g_ram_fd.
//   - gpu::begin_setexec() drains active SurfaceRam borrows and blocks repopulation until reset().
//   - gpu::begin_setexec() retains returning/kAttach sockets until mappings are revoked, drains
//     in-flight busy sockets before returning, preserves surface cleanup + gone-port queues, and
//     rolls back cleanly if mapping revocation fails.
//   - gpu::reset_on_exit(), begin_setexec(), and reset() revoke MAP_SHARED blocks before disconnect.
//   - gpu::reset_on_exit() aborts in-flight calls, blocks re-opens, and avoids g_lock deadlock.
//   scripts/test-host.sh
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
namespace vm {
uint64_t allocate(uint64_t len, uint64_t, uint64_t) {
  void* p = mmap(nullptr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  return p == MAP_FAILED ? 0 : reinterpret_cast<uint64_t>(p);
}
void release(uint64_t addr, uint64_t len) {
  if (addr) munmap(reinterpret_cast<void*>(addr), len);
}
}  // namespace vm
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
constexpr uint32_t kRgfxSelOpenContext = 0x100;
constexpr uint32_t kTestSelMapBlock = 0x101;
constexpr uint64_t kRamSize = 64 * 1024;
constexpr uint64_t kRegionSize = 16ull << 20;
constexpr uint64_t kRegionBackingSize = 64 * 1024;
constexpr uint64_t kTestBlockOffset = 16 * 1024;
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
  std::atomic<int> surface_ram_count{0}, surface_gone_count{0};
  std::atomic<int> region_byte_on_close{-1};
  std::atomic<uint32_t> pause_op{0}, pause_op2{0};
  std::atomic<int> pause_hit{0}, pause_release{0};
  std::atomic<int> pause_hit2{0}, pause_release2{0};
  std::atomic<uint64_t> drop_unname_target{0};
  std::atomic<int> unname_count{0};
  std::atomic<uint64_t> unname_log[16]{};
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
          }
          break;
        case gpulink::kSurfaceRam:
          st->surface_ram_count.fetch_add(1, std::memory_order_release);
          rp.scalars_out = 1;
          rp.out[0] = kRamSize;
          pass_fd = ram_fd;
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
    bound_child(parent_pid, 20);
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
                       +[] { check(gpu::begin_setexec(), "begin_setexec returns true on valid revocation"); },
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

  std::atomic<bool> setexec_started{false}, setexec_done{false}, setexec_ok{false};
  std::thread execer([&] {
    setexec_started.store(true, std::memory_order_release);
    setexec_ok.store(gpu::begin_setexec(), std::memory_order_release);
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
  check(setexec_ok.load(std::memory_order_acquire) &&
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

  std::atomic<bool> setexec_done{false}, setexec_ok{false};
  std::thread execer([&] {
    setexec_ok.store(gpu::begin_setexec(), std::memory_order_release);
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
  check(setexec_ok.load(std::memory_order_acquire) &&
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
  check(gpu::begin_setexec(), "cleanup child enters SETEXEC");
  const int ram_before = st->surface_ram_count.load(std::memory_order_acquire);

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
  usleep(30000);
  check(!cleanup_done.load(std::memory_order_acquire) &&
            st->surface_ram_count.load(std::memory_order_acquire) == ram_before,
        "wait_for_exec acquire_surface_ram waits without repopulating g_ram_fd during SETEXEC");

  // surface_gone() must continue working during SETEXEC without stranding GPU surface slots.
  const int gone_before = st->surface_gone_count.load(std::memory_order_acquire);
  check(gpu::surface_gone(42) &&
            st->surface_gone_count.load(std::memory_order_acquire) == gone_before + 1 &&
            st->surface_ram_count.load(std::memory_order_acquire) == ram_before,
        "gpu::surface_gone succeeds during SETEXEC without repopulating surface RAM");

  // gpu::reset() clears the SETEXEC block and wakes waiting final cleanup.
  gpu::reset();
  cleaner.join();
  check(cleanup_done.load(std::memory_order_acquire) && cleanup_ok.load(std::memory_order_acquire) &&
            st->surface_ram_count.load(std::memory_order_acquire) == ram_before + 1,
        "wait_for_exec acquire_surface_ram completes cleanly after gpu::reset()");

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

void test_setexec_revoke_failure(SharedState* st) {
  if (!rlimit_as_fails_map_fixed()) {
    // Emulators such as qemu-user ignore RLIMIT_AS; verify begin_setexec() failure and
    // rollback via an unclosed busy worker timing out the SETEXEC drain instead.
    check(gpu::open(gpu::kBundleClient) == 0 && call_method() == 0 &&
              st->active_clients.load(std::memory_order_acquire) == 1,
          "drain-timeout child opens host client");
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

    const bool failed_ok = gpu::begin_setexec();
    bool ram_recovered = false;
    {
      auto ram = gpu::acquire_surface_ram();
      ram_recovered = static_cast<bool>(ram) && ram.size == kRamSize;
    }
    check(!failed_ok && ram_recovered && gpu::open(gpu::kBundleClient) == 0,
          "begin_setexec returns false and rolls back block when busy drain times out");

    st->pause_release.store(1, std::memory_order_release);
    st->pause_op.store(0, std::memory_order_release);
    g_sig_release.store(1, std::memory_order_release);
    worker.join();
    sigaction(SIGUSR1, &old_sa, nullptr);
    check(worker_ret.load() == kIOReturnAborted && gpu::begin_setexec(),
          "begin_setexec succeeds once stalled worker closes its busy socket");
    gpu::reset();
    return;
  }

  uint64_t window = 0, block = 0;
  check(map_test_block(&window, &block) && st->active_clients.load(std::memory_order_acquire) == 1,
        "revoke-failure child maps block on active host client");
  {
    auto ram = gpu::acquire_surface_ram();
    check(static_cast<bool>(ram), "revoke-failure child caches surface RAM before failure");
  }

  // Unmap the tail of the block and clamp RLIMIT_AS so both per-block and whole-window
  // PROT_NONE MAP_FIXED replacements fail with ENOMEM on VMA expansion.
  check(munmap(reinterpret_cast<void*>(block + 4096), kTestBlockSize - 4096) == 0,
        "revoke-failure child creates hole inside mapped block");
  struct rlimit saved_as{};
  check(getrlimit(RLIMIT_AS, &saved_as) == 0, "revoke-failure child reads RLIMIT_AS");
  struct rlimit tight_as = saved_as;
  tight_as.rlim_cur = 1;
  check(setrlimit(RLIMIT_AS, &tight_as) == 0, "revoke-failure child clamps RLIMIT_AS");

  const bool failed_ok = gpu::begin_setexec();
  check(setrlimit(RLIMIT_AS, &saved_as) == 0, "revoke-failure child restores RLIMIT_AS");

  char perms_still[5] = {};
  bool ram_recovered = false;
  {
    auto ram = gpu::acquire_surface_ram();
    ram_recovered = static_cast<bool>(ram) && ram.size == kRamSize;
  }
  check(!failed_ok && st->active_clients.load(std::memory_order_acquire) == 1 &&
            mapping_perms(block, perms_still) && strcmp(perms_still, "rw-s") == 0 &&
            ram_recovered && call_method() == 0,
        "begin_setexec returns false, keeps client open, and rolls back block on revocation failure");

  // Once RLIMIT_AS is restored, a retry of begin_setexec succeeds and revokes cleanly.
  char perms_after[5] = {};
  check(gpu::begin_setexec() &&
            wait_until([&] { return st->active_clients.load(std::memory_order_acquire) == 0; }) &&
            mapping_perms(block, perms_after) && strcmp(perms_after, "---p") == 0,
        "subsequent begin_setexec succeeds after revocation failure rollback");
  munmap(reinterpret_cast<void*>(window), kRegionSize);
  gpu::reset();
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
  check(gpu::begin_setexec(), "SETEXEC pre-file-action begin_setexec() returns true");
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

  std::atomic<bool> setexec_started{false}, setexec_done{false}, setexec_ok{false};
  std::thread execer([&] {
    setexec_started.store(true, std::memory_order_release);
    setexec_ok.store(gpu::begin_setexec(), std::memory_order_release);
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
            setexec_ok.load(std::memory_order_acquire) && fcntl(fd_held, F_GETFD) == -1 && errno == EBADF,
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

}  // namespace

int main() {
  alarm(60);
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
    bound_child(parent_pid, 60);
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
  //    returning/kAttach retention, busy fd drain, cleanup + gone-port queues, and revocation failure.
  check(run_in_child(test_revoke_blocks_on_exit, st) == 0, "exit MAP_SHARED block revocation child passed");
  check(run_in_child(test_revoke_blocks_on_exec, st) == 0, "exec MAP_SHARED block revocation child passed");
  check(run_in_child(test_setexec_retains_returning_and_attach, st) == 0,
        "SETEXEC retains returning and kAttach sockets child passed");
  check(run_in_child(test_setexec_drains_busy_fds, st) == 0,
        "SETEXEC drains busy GPU sockets child passed");
  check(run_in_child(test_setexec_cleanup_and_gone_ports, st) == 0,
        "SETEXEC surface cleanup and gone-port retention child passed");
  check(run_in_child(test_setexec_revoke_failure, st) == 0,
        "SETEXEC revocation failure rollback child passed");

  // 5. gpu::reset_on_exit() in-flight teardown and contended g_lock.
  check(run_in_child(test_reset_on_exit_inflight, st) == 0, "reset_on_exit in-flight child passed");
  check(run_in_child(test_reset_on_exit_contended, st) == 0, "reset_on_exit contended child passed");

  st->host_stop.store(1, std::memory_order_release);
  int host_status = 0;
  while (waitpid(host_pid, &host_status, 0) < 0 && errno == EINTR) {}
  munmap(st, sizeof(SharedState));
  printf(failures ? "FAILED\n" : "done\n");
  return failures != 0;
}
