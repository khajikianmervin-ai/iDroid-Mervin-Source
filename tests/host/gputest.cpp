// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of GPU client teardown and surface RAM descriptor handling across fork/exit
// (kernel/gpu.cpp + kernel/iosurface.cpp) against an in-process AF_UNIX SOCK_SEQPACKET
// mock gpu-host:
//  1. gpu::reset_after_fork() closes and resets cached g_ram_fd (both high and low
//     RLIMIT_NOFILE fds) so POSIX_SPAWN_CLOEXEC_DEFAULT cannot leave a child with a
//     closed or reassigned descriptor.
//  2. gpu::reset_on_exit() returns false immediately when another thread holds g_lock
//     (and true when uncontended), deferring on-GPU IOSurface cleanup to the parent's
//     iosurface::reap_deferred() after the exiting child terminates and releases its
//     GPU sockets.
//   scripts/test-host.sh
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "../../kernel/fileport.h"
#include "../../kernel/gpu.h"
#include "../../kernel/gpu_link.h"
#include "../../kernel/iosurface.h"
#include "../../kernel/ipc.h"
#include "../../kernel/path.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

namespace idroid {
char g_exe_path[1024] = "gputest";
uint32_t g_log_mask = 0;
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc(10, stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc(10, stderr);
  abort();
}
namespace path {
static char g_shm_dir[256];
const char* shm_dir() { return g_shm_dir; }
const char* root() { return ""; }
}  // namespace path
namespace vm {
std::mutex g_vm_lock;
std::vector<std::pair<uint64_t, uint64_t>> g_live_maps;
uint64_t allocate(uint64_t len, uint64_t, uint64_t) {
  void* p = mmap(nullptr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return 0;
  const uint64_t addr = reinterpret_cast<uint64_t>(p);
  std::lock_guard<std::mutex> hold(g_vm_lock);
  g_live_maps.emplace_back(addr, len);
  return addr;
}
void release(uint64_t addr, uint64_t len) {
  {
    std::lock_guard<std::mutex> hold(g_vm_lock);
    for (size_t i = 0; i < g_live_maps.size(); ++i) {
      if (g_live_maps[i].first == addr) {
        g_live_maps[i] = g_live_maps.back();
        g_live_maps.pop_back();
        break;
      }
    }
  }
  munmap(reinterpret_cast<void*>(addr), len);
}
void release_all_stub_maps() {
  std::vector<std::pair<uint64_t, uint64_t>> maps;
  {
    std::lock_guard<std::mutex> hold(g_vm_lock);
    maps.swap(g_live_maps);
  }
  for (const auto& [addr, len] : maps) munmap(reinterpret_cast<void*>(addr), len);
}
}  // namespace vm
namespace ipc {
std::atomic<int> g_cur_task{-1};
std::atomic<int32_t> g_cur_pid{0};
int current_task() { return g_cur_task.load(std::memory_order_acquire); }
int32_t pid_of_task(int t) {
  return t == g_cur_task.load(std::memory_order_acquire) ? g_cur_pid.load(std::memory_order_acquire) : -1;
}
mig::Kobj kobject_of(uint32_t, uint64_t*) { return mig::Kobj::kNone; }
uint32_t kobject_port(mig::Kobj, uint64_t) { return 0; }
}  // namespace ipc
}  // namespace idroid

using namespace idroid;

static int failures;

static void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

static int64_t mono_ms() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000ll + ts.tv_nsec / 1000000ll;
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

// Shared between parent (mock server + coordinator) and forked test children.
struct SharedState {
  std::atomic<uint32_t> ram_requests;
  std::atomic<uint32_t> open_requests;
  std::atomic<uint32_t> client_disconnected;
  std::atomic<uint32_t> surface_gone_requests;
  std::atomic<uint32_t> last_surface_gone_id;
  std::atomic<bool> stall_open;
  std::atomic<bool> open_stalled;
  std::atomic<bool> require_disconnect_before_gone;
  std::atomic<uint32_t> child_surface_id;
  std::atomic<int64_t> child_pixel_offset;
};

struct MockHost {
  int listen_fd = -1;
  int ram_fd = -1;
  int region_fd = -1;
  uint64_t ram_size = 256 * 1024;
  std::atomic<bool> stop{false};
  std::atomic<uint64_t> next_client{1};
  SharedState* st = nullptr;
  pthread_t accept_th{};
};

static bool send_reply(int fd, const gpulink::Reply& rp, const void* extra, size_t extra_len, int pass_fd = -1) {
  iovec iov[2] = {{const_cast<gpulink::Reply*>(&rp), sizeof rp}, {const_cast<void*>(extra), extra_len}};
  msghdr msg{};
  msg.msg_iov = iov;
  msg.msg_iovlen = extra_len ? 2 : 1;
  alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(int))];
  if (pass_fd >= 0) {
    memset(cbuf, 0, sizeof cbuf);
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof cbuf;
    cmsghdr* cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &pass_fd, sizeof pass_fd);
  }
  ssize_t n;
  do n = sendmsg(fd, &msg, MSG_NOSIGNAL);
  while (n < 0 && errno == EINTR);
  return n == static_cast<ssize_t>(sizeof rp + extra_len);
}

struct ConnArg {
  MockHost* host;
  int fd;
};

static void* conn_thread(void* vp) {
  auto* arg = static_cast<ConnArg*>(vp);
  MockHost* h = arg->host;
  const int fd = arg->fd;
  delete arg;
  bool was_client = false;
  std::vector<uint8_t> buf(sizeof(gpulink::Request) + gpulink::kStructMax);
  while (true) {
    ssize_t n;
    do n = recv(fd, buf.data(), buf.size(), 0);
    while (n < 0 && errno == EINTR);
    if (n < static_cast<ssize_t>(sizeof(gpulink::Request))) break;
    gpulink::Request rq{};
    memcpy(&rq, buf.data(), sizeof rq);
    gpulink::Reply rp{};
    std::vector<uint8_t> payload;
    int pass_fd = -1;
    switch (rq.op) {
      case gpulink::kHello: {
        MockRecord rec{};
        rec.magic = 0x56444749u;
        rec.wire_version = 3;
        rec.region_size = 4ull << 20;
        rec.device_info_size = 0x460;
        payload.assign(sizeof rec + rec.device_info_size, 0);
        memcpy(payload.data(), &rec, sizeof rec);
        uint32_t ver = 3;
        memcpy(payload.data() + sizeof rec, &ver, sizeof ver);
        rp.result = 0;
        rp.struct_out_size = static_cast<uint32_t>(payload.size());
        break;
      }
      case gpulink::kSurfaceRam:
        h->st->ram_requests.fetch_add(1, std::memory_order_acq_rel);
        rp.result = 0;
        rp.scalars_out = 1;
        rp.out[0] = h->ram_size;
        pass_fd = h->ram_fd;
        break;
      case gpulink::kOpen: {
        was_client = true;
        h->st->open_requests.fetch_add(1, std::memory_order_acq_rel);
        bool peer_closed = false;
        if (h->st->stall_open.load(std::memory_order_acquire)) {
          h->st->open_stalled.store(true, std::memory_order_release);
          while (h->st->stall_open.load(std::memory_order_acquire) && !h->stop.load(std::memory_order_acquire)) {
            pollfd pfd{fd, POLLIN | POLLHUP | POLLERR, 0};
            if (poll(&pfd, 1, 5) > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLIN))) {
              char peek = 0;
              ssize_t pr = recv(fd, &peek, 1, MSG_PEEK | MSG_DONTWAIT);
              if (pr == 0 || (pr < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                peer_closed = true;
                break;
              }
            }
          }
        }
        if (peer_closed || h->stop.load(std::memory_order_acquire)) {
          h->st->client_disconnected.fetch_add(1, std::memory_order_acq_rel);
          close(fd);
          return nullptr;
        }
        rp.result = 0;
        rp.client = h->next_client.fetch_add(1, std::memory_order_relaxed);
        rp.key = 1;
        pass_fd = h->region_fd;
        break;
      }
      case gpulink::kMethod:
        rp.result = 0;
        rp.scalars_out = rq.scalars_out;
        break;
      case gpulink::kSurfaceGone: {
        h->st->surface_gone_requests.fetch_add(1, std::memory_order_acq_rel);
        h->st->last_surface_gone_id.store(static_cast<uint32_t>(rq.in[0]), std::memory_order_release);
        if (h->st->require_disconnect_before_gone.load(std::memory_order_acquire)) {
          const int64_t deadline = mono_ms() + 1000;
          while (h->st->client_disconnected.load(std::memory_order_acquire) == 0 && mono_ms() < deadline)
            usleep(2000);
          rp.result = h->st->client_disconnected.load(std::memory_order_acquire) > 0
                          ? 0
                          : static_cast<int32_t>(0xE00002D6);  // kIOReturnTimeout
        } else {
          rp.result = 0;
        }
        break;
      }
      default:
        rp.result = static_cast<int32_t>(0xE00002C7);  // kIOReturnUnsupported
        break;
    }
    if (!send_reply(fd, rp, payload.data(), payload.size(), pass_fd)) break;
  }
  if (was_client) h->st->client_disconnected.fetch_add(1, std::memory_order_acq_rel);
  close(fd);
  return nullptr;
}

static void* accept_thread(void* vp) {
  auto* h = static_cast<MockHost*>(vp);
  while (!h->stop.load(std::memory_order_acquire)) {
    pollfd pfd{h->listen_fd, POLLIN, 0};
    if (poll(&pfd, 1, 20) <= 0) continue;
    int cfd = accept4(h->listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
    if (cfd < 0) continue;
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    auto* arg = new ConnArg{h, cfd};
    if (pthread_create(&th, &attr, conn_thread, arg) != 0) {
      delete arg;
      close(cfd);
    }
    pthread_attr_destroy(&attr);
  }
  return nullptr;
}

static int64_t find_ram_offset(int fd, uint64_t bytes, uint64_t pix_addr, uint64_t sentinel) {
  memcpy(reinterpret_cast<void*>(pix_addr), &sentinel, sizeof sentinel);
  for (uint64_t off = vm::kPage; off < bytes; off += vm::kPage) {
    uint64_t got = 0;
    if (pread(fd, &got, sizeof got, static_cast<off_t>(off)) == static_cast<ssize_t>(sizeof got) &&
        got == sentinel) {
      return static_cast<int64_t>(off);
    }
  }
  return -1;
}

int main() {
  const char* base = getenv("TMPDIR");
  if (!base) base = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  snprintf(path::g_shm_dir, sizeof path::g_shm_dir, "%s/gputest.%d", base, getpid());
  mkdir(path::g_shm_dir, 0777);

  shm::init();
  SharedState* st = shm::make<SharedState>();
  iosurface::init();

  char ram_path[320] = {}, reg_path[320] = {};
  snprintf(ram_path, sizeof ram_path, "%s/ram.bin", path::g_shm_dir);
  snprintf(reg_path, sizeof reg_path, "%s/region.bin", path::g_shm_dir);
  MockHost host{};
  host.st = st;
  host.ram_fd = open(ram_path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  host.region_fd = open(reg_path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  check(host.ram_fd >= 0 && ftruncate(host.ram_fd, static_cast<off_t>(host.ram_size)) == 0 &&
            host.region_fd >= 0 && ftruncate(host.region_fd, 4 * 1024 * 1024) == 0,
        "create mock surface RAM and GPU region backing files");
  const uint8_t marker = 0x42;
  check(pwrite(host.ram_fd, &marker, 1, 0) == 1, "write marker byte to mock surface RAM");

  char sock_name[64];
  snprintf(sock_name, sizeof sock_name, "@idroid-gputest-%d", getpid());
  host.listen_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  const size_t slen = strlen(sock_name);
  memcpy(addr.sun_path, sock_name, slen);
  addr.sun_path[0] = 0;  // abstract namespace
  check(host.listen_fd >= 0 &&
            bind(host.listen_fd, reinterpret_cast<sockaddr*>(&addr),
                 static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + slen)) == 0 &&
            listen(host.listen_fd, 32) == 0,
        "bind mock gpu-host SEQPACKET socket");

  check(pthread_create(&host.accept_th, nullptr, accept_thread, &host) == 0, "start mock gpu-host thread");
  check(gpu::use_host(sock_name), "gpu::use_host connects to mock gpu-host");

  // 1. gpu::reset_after_fork() closes cached g_ram_fd and reacquires a fresh fd in the child.
  {
    int fd1 = -1;
    uint64_t sz1 = 0;
    check(gpu::surface_ram(&fd1, &sz1) && fd1 >= 0 && sz1 == host.ram_size,
          "parent acquires surface RAM fd from mock gpu-host");
    uint8_t b = 0;
    check(pread(fd1, &b, 1, 0) == 1 && b == marker, "parent surface RAM fd reads backing file");
    const uint32_t reqs_before = st->ram_requests.load(std::memory_order_acquire);

    fflush(stdout);
    fflush(stderr);
    gpu::before_fork();
    pid_t child = ::fork();
    gpu::after_fork(child == 0);
    if (child == 0) {
      shm::reset_after_fork();
      gpu::reset_after_fork();
      const bool closed_old = (fcntl(fd1, F_GETFD) < 0 && errno == EBADF);
      int fd2 = -1;
      uint64_t sz2 = 0;
      uint8_t cb = 0;
      const bool reacquired = gpu::surface_ram(&fd2, &sz2) && fd2 >= 0 && sz2 == host.ram_size &&
                              pread(fd2, &cb, 1, 0) == 1 && cb == marker;
      _exit((closed_old && reacquired) ? 0 : 1);
    }
    int wst = 0;
    waitpid(child, &wst, 0);
    check(WIFEXITED(wst) && WEXITSTATUS(wst) == 0 &&
              st->ram_requests.load(std::memory_order_acquire) == reqs_before + 1,
          "reset_after_fork closes inherited g_ram_fd and child reacquires a valid fd");
    b = 0;
    check(pread(fd1, &b, 1, 0) == 1 && b == marker, "parent g_ram_fd remains intact after child fork");
  }

  // 2. Even with RLIMIT_NOFILE=1024 (forcing a low g_ram_fd < 1024), reset_after_fork()
  //    drops the inherited low fd before POSIX_SPAWN_CLOEXEC_DEFAULT closes fds < 1024
  //    and guest file actions reassign that fd number.
  {
    fflush(stdout);
    fflush(stderr);
    gpu::before_fork();
    pid_t mid = ::fork();
    gpu::after_fork(mid == 0);
    if (mid == 0) {
      shm::reset_after_fork();
      gpu::reset_after_fork();
      close(host.listen_fd);
      close(host.ram_fd);
      close(host.region_fd);
      rlimit rl{1024, 1024};
      if (setrlimit(RLIMIT_NOFILE, &rl) != 0) _exit(2);
      int low_fd = -1;
      uint64_t sz = 0;
      if (!gpu::surface_ram(&low_fd, &sz) || low_fd < 0 || low_fd >= 1024) _exit(3);
      gpu::before_fork();
      pid_t grand = ::fork();
      gpu::after_fork(grand == 0);
      if (grand == 0) {
        shm::reset_after_fork();
        gpu::reset_after_fork();
        if (fcntl(low_fd, F_GETFD) >= 0 || errno != EBADF) _exit(4);
        // Simulate POSIX_SPAWN_CLOEXEC_DEFAULT closing fds < 1024 and reassigning low_fd.
        for (int fd = 3; fd < 1024; ++fd) close(fd);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull < 0) _exit(5);
        int fresh_fd = -1;
        uint64_t sz2 = 0;
        uint8_t gb = 0;
        const bool ok = gpu::surface_ram(&fresh_fd, &sz2) && fresh_fd >= 0 && fresh_fd != devnull &&
                        sz2 == host.ram_size && pread(fresh_fd, &gb, 1, 0) == 1 && gb == marker;
        _exit(ok ? 0 : 6);
      }
      int gst = 0;
      waitpid(grand, &gst, 0);
      _exit(WIFEXITED(gst) && WEXITSTATUS(gst) == 0 ? 0 : 7);
    }
    int mst = 0;
    waitpid(mid, &mst, 0);
    check(WIFEXITED(mst) && WEXITSTATUS(mst) == 0,
          "low-RLIMIT_NOFILE child survives reset_after_fork + CLOEXEC_DEFAULT + fd reassignment");
  }

  // 3. gpu::reset_on_exit() returns false immediately under g_lock contention, and true
  //    once uncontended (disconnecting the client at gpu-host).
  {
    st->stall_open.store(true, std::memory_order_release);
    st->open_stalled.store(false, std::memory_order_release);
    st->client_disconnected.store(0, std::memory_order_release);

    fflush(stdout);
    fflush(stderr);
    gpu::before_fork();
    pid_t child = ::fork();
    gpu::after_fork(child == 0);
    if (child == 0) {
      shm::reset_after_fork();
      gpu::reset_after_fork();
      close(host.listen_fd);
      close(host.ram_fd);
      close(host.region_fd);
      if (gpu::open(gpu::kBundleClient) != 0) _exit(2);
      auto worker = +[](void*) -> void* {
        std::vector<uint64_t> out(3, 0);
        std::vector<uint8_t> sout;
        gpu::method(gpu::kBundleClient, 3, {}, "", 0, out, sout);
        return nullptr;
      };
      pthread_t th;
      if (pthread_create(&th, nullptr, worker, nullptr) != 0) _exit(3);
      const int64_t wait_dl = mono_ms() + 2000;
      while (!st->open_stalled.load(std::memory_order_acquire) && mono_ms() < wait_dl) usleep(1000);
      if (!st->open_stalled.load(std::memory_order_acquire)) _exit(4);

      // Sibling holds g_lock inside take_connection(): reset_on_exit() must return false quickly.
      const int64_t t0 = mono_ms();
      const bool contended_res = gpu::reset_on_exit();
      const int64_t dt = mono_ms() - t0;
      st->stall_open.store(false, std::memory_order_release);
      pthread_join(th, nullptr);
      if (contended_res || dt >= 200) _exit(5);

      // Once uncontended, reset_on_exit() must return true and disconnect the client.
      if (!gpu::reset_on_exit()) _exit(6);
      const int64_t disc_dl = mono_ms() + 2000;
      while (st->client_disconnected.load(std::memory_order_acquire) == 0 && mono_ms() < disc_dl)
        usleep(1000);
      _exit(st->client_disconnected.load(std::memory_order_acquire) > 0 ? 0 : 7);
    }
    int wst = 0;
    waitpid(child, &wst, 0);
    check(WIFEXITED(wst) && WEXITSTATUS(wst) == 0,
          "gpu::reset_on_exit returns false immediately under g_lock contention and true when free");
  }

  // 4. End-to-end exit under g_lock contention: child defers on-GPU IOSurface cleanup so exit
  //    never stalls on gpu::surface_gone(), and parent's reap_deferred() frees the RAM slot
  //    once the child exits and the OS closes its GPU sockets.
  {
    st->stall_open.store(true, std::memory_order_release);
    st->open_stalled.store(false, std::memory_order_release);
    st->client_disconnected.store(0, std::memory_order_release);
    st->surface_gone_requests.store(0, std::memory_order_release);
    st->last_surface_gone_id.store(0, std::memory_order_release);
    st->require_disconnect_before_gone.store(true, std::memory_order_release);
    st->child_surface_id.store(0, std::memory_order_release);
    st->child_pixel_offset.store(-1, std::memory_order_release);

    fflush(stdout);
    fflush(stderr);
    gpu::before_fork();
    iosurface::before_fork();
    pid_t child = ::fork();
    iosurface::after_fork(child == 0);
    gpu::after_fork(child == 0);
    if (child == 0) {
      shm::reset_after_fork();
      gpu::reset_after_fork();
      close(host.listen_fd);
      close(host.ram_fd);
      close(host.region_fd);
      ipc::g_cur_task.store(1, std::memory_order_release);
      ipc::g_cur_pid.store(2001, std::memory_order_release);
      iosurface::reset_after_fork();

      iosurface::Props p{};
      p.width = p.height = 16;
      p.pixel_format = 0x42475241;
      std::vector<uint64_t> out;
      std::vector<uint8_t> made;
      if (iosurface::method(0, {}, "", &p, out, made) != 0 || made.size() < 0x1c) _exit(2);
      uint32_t sid = 0;
      uint64_t pix = 0;
      memcpy(&sid, made.data() + 0x18, 4);
      memcpy(&pix, made.data() + 0x00, 8);
      int rfd = -1;
      uint64_t rsz = 0;
      if (!gpu::surface_ram(&rfd, &rsz)) _exit(3);
      const int64_t off = find_ram_offset(rfd, rsz, pix, 0x13572468ace01357ull);
      if (off < static_cast<int64_t>(vm::kPage)) _exit(4);
      uint64_t gpu_at = 0, gpu_len = 0;
      if (!iosurface::pages_for_gpu(sid, pix, vm::kPage, &gpu_at, &gpu_len)) _exit(5);
      st->child_surface_id.store(sid, std::memory_order_release);
      st->child_pixel_offset.store(off, std::memory_order_release);

      if (gpu::open(gpu::kBundleClient) != 0) _exit(6);
      auto worker = +[](void*) -> void* {
        std::vector<uint64_t> wout(3, 0);
        std::vector<uint8_t> wsout;
        gpu::method(gpu::kBundleClient, 3, {}, "", 0, wout, wsout);
        return nullptr;
      };
      pthread_t th;
      if (pthread_create(&th, nullptr, worker, nullptr) != 0) _exit(7);
      const int64_t wait_dl = mono_ms() + 2000;
      while (!st->open_stalled.load(std::memory_order_acquire) && mono_ms() < wait_dl) usleep(1000);
      if (!st->open_stalled.load(std::memory_order_acquire)) _exit(8);

      // Run the real proc::on_exit() teardown ordering while g_lock is contended.
      const int64_t t0 = mono_ms();
      const bool gpu_disc = gpu::reset_on_exit();
      iosurface::begin_exit(gpu_disc);
      iosurface::task_gone(1, 2001);
      const int64_t dt = mono_ms() - t0;
      const bool ok = !gpu_disc && dt < 200 &&
                      st->surface_gone_requests.load(std::memory_order_acquire) == 0;
      // Exit immediately: OS closes the child's GPU socket, letting mock gpu-host release it.
      _exit(ok ? 0 : 9);
    }

    int wst = 0;
    waitpid(child, &wst, 0);
    const uint32_t child_sid = st->child_surface_id.load(std::memory_order_acquire);
    const int64_t child_off = st->child_pixel_offset.load(std::memory_order_acquire);
    check(WIFEXITED(wst) && WEXITSTATUS(wst) == 0 && child_sid != 0 &&
              child_off >= static_cast<int64_t>(vm::kPage) &&
              st->surface_gone_requests.load(std::memory_order_acquire) == 0,
          "contended exiting child skips gpu::surface_gone and exits promptly");

    // Parent reaps deferred on-GPU surface after child death closed its GPU sockets.
    iosurface::reap_deferred(static_cast<int32_t>(child));
    check(st->surface_gone_requests.load(std::memory_order_acquire) == 1 &&
              st->last_surface_gone_id.load(std::memory_order_acquire) == child_sid,
          "parent reap_deferred completes gpu::surface_gone once child exits");

    // Next surface created in parent must reuse the freed surface RAM offset.
    ipc::g_cur_task.store(2, std::memory_order_release);
    ipc::g_cur_pid.store(2002, std::memory_order_release);
    iosurface::reset_after_fork();
    std::vector<uint64_t> out;
    std::vector<uint8_t> looked, made;
    check(iosurface::method(4, {child_sid}, "", nullptr, out, looked) == static_cast<int32_t>(0xe00002f0),
          "reaped on-GPU surface is gone from lookup");
    iosurface::Props p{};
    p.width = p.height = 16;
    p.pixel_format = 0x42475241;
    check(iosurface::method(0, {}, "", &p, out, made) == 0 && made.size() >= 0x1c,
          "parent creates new in-RAM surface after reap_deferred");
    if (made.size() >= 0x1c) {
      uint32_t next_sid = 0;
      uint64_t next_pix = 0;
      memcpy(&next_sid, made.data() + 0x18, 4);
      memcpy(&next_pix, made.data() + 0x00, 8);
      const int64_t next_off = find_ram_offset(host.ram_fd, host.ram_size, next_pix, 0x2468ace013572468ull);
      check(next_off == child_off, "reap_deferred reclaims surface RAM offset without stranding");
      const uint64_t rel[6] = {next_sid};
      check(iosurface::trap(5, rel) == 0, "release parent s_next");
    }
    vm::release_all_stub_maps();
    st->stall_open.store(false, std::memory_order_release);
    st->require_disconnect_before_gone.store(false, std::memory_order_release);
  }

  host.stop.store(true, std::memory_order_release);
  pthread_join(host.accept_th, nullptr);
  close(host.listen_fd);
  close(host.ram_fd);
  close(host.region_fd);
  unlink(ram_path);
  unlink(reg_path);
  rmdir(path::g_shm_dir);

  if (failures) {
    fprintf(stderr, "gputest: %d failed\n", failures);
    return 1;
  }
  printf("gputest: all ok\n");
  return 0;
}
