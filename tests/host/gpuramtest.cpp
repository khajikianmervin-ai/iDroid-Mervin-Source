// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of GPU surface RAM fd placement under a low RLIMIT_NOFILE: with a hard limit
// of 1024, kPrivate (2000) is unattainable, so the surface RAM descriptor must land in the
// attainable protected range (kProtectedMin) and remain relocatable for guest spawn actions.
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../../kernel/darwin.h"
#include "../../kernel/fileport.h"
#include "../../kernel/gpu.h"
#include "../../kernel/gpu_link.h"
#include "../../kernel/iosurface.h"
#include "../../kernel/log.h"
#include "../../kernel/path.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

namespace idroid {
char g_exe_path[1024] = {};
uint32_t g_log_mask = 0;

void logf(const char*, ...) {}

namespace darwin {
int err(int linux_errno) { return linux_errno; }
}

namespace path {
const char* root() { return ""; }
}

namespace iosurface {
bool pages_for_gpu(uint32_t, uint64_t, uint64_t, uint64_t*, uint64_t*) { return false; }
}

namespace vm {
uint64_t allocate(uint64_t, uint64_t, uint64_t) { return 0; }
void release(uint64_t, uint64_t) {}
void reset() {}
}

namespace shm {
void* alloc(size_t size) { return calloc(1, size); }
void Lock::lock() {
  while (s_.exchange(1, std::memory_order_acquire)) {}
}
void Lock::unlock() { s_.store(0, std::memory_order_release); }
void wake_all(std::atomic<uint32_t>*) {}
bool wait(std::atomic<uint32_t>*, uint32_t, int64_t, bool*) { return false; }
}  // namespace shm
}  // namespace idroid

namespace {

struct DeviceRecord {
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
static_assert(sizeof(DeviceRecord) == 48);

bool send_reply(int fd, const void* header, size_t header_len, const void* data, size_t data_len,
                int pass_fd) {
  iovec iov[2] = {{const_cast<void*>(header), header_len}, {const_cast<void*>(data), data_len}};
  msghdr msg{};
  msg.msg_iov = iov;
  msg.msg_iovlen = data_len ? 2 : 1;
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
  if (pass_fd >= 0) {
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    cmsghdr* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &pass_fd, sizeof(int));
  }
  return sendmsg(fd, &msg, MSG_NOSIGNAL) == static_cast<ssize_t>(header_len + data_len);
}

void serve(int listen_fd, const char* ram_path) {
  for (int i = 0; i < 2; ++i) {
    int fd = accept(listen_fd, nullptr, nullptr);
    if (fd < 0) _exit(2);
    idroid::gpulink::Request rq{};
    if (recv(fd, &rq, sizeof rq, 0) != static_cast<ssize_t>(sizeof rq) ||
        rq.magic != idroid::gpulink::kMagic)
      _exit(3);
    if (i == 0) {
      if (rq.op != idroid::gpulink::kHello) _exit(4);
      DeviceRecord record{0x56444749u, 3, 4ull << 20, 0, 0, 0, 4, 0, 0};
      std::vector<uint8_t> payload(sizeof record + 4, 0);
      memcpy(payload.data(), &record, sizeof record);
      idroid::gpulink::Reply rp{};
      rp.result = 0;
      rp.struct_out_size = static_cast<uint32_t>(payload.size());
      if (!send_reply(fd, &rp, sizeof rp, payload.data(), payload.size(), -1)) _exit(5);
    } else {
      if (rq.op != idroid::gpulink::kSurfaceRam) _exit(6);
      int file = open(ram_path, O_RDWR);
      if (file < 0 || ftruncate(file, 4096) != 0) _exit(7);
      idroid::gpulink::Reply rp{};
      rp.result = 0;
      rp.scalars_out = 1;
      rp.out[0] = 4096;
      if (!send_reply(fd, &rp, sizeof rp, nullptr, 0, file)) _exit(8);
      close(file);
    }
    close(fd);
  }
  _exit(0);
}

}  // namespace

int main() {
  using namespace idroid;
  struct rlimit rl{1024, 1024};
  if (setrlimit(RLIMIT_NOFILE, &rl) != 0) { perror("setrlimit"); return 1; }

  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char dir[512];
  if (snprintf(dir, sizeof dir, "%s/gpuramtest-XXXXXX", tmp) >= static_cast<int>(sizeof dir) ||
      !mkdtemp(dir))
    return 1;
  char sock_path[512], ram_path[512];
  if (snprintf(sock_path, sizeof sock_path, "@gpuramtest-%d", static_cast<int>(getpid())) >=
          static_cast<int>(sizeof sock_path) ||
      snprintf(ram_path, sizeof ram_path, "%s/ram", dir) >= static_cast<int>(sizeof ram_path))
    return 1;

  int ram = open(ram_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
  if (ram < 0 || ftruncate(ram, 4096) != 0) return 1;
  close(ram);

  int listen_fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  const size_t path_len = strlen(sock_path);
  if (listen_fd < 0 || path_len >= sizeof addr.sun_path) return 1;
  memcpy(addr.sun_path, sock_path, path_len);
  addr.sun_path[0] = '\0';  // abstract namespace, allowed for the device shell user
  const socklen_t addr_len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path_len);
  if (bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), addr_len) != 0 || listen(listen_fd, 4) != 0) { perror("bind/listen"); return 1; }

  pid_t server = fork();
  if (server < 0) return 1;
  if (server == 0) {
    serve(listen_fd, ram_path);
    _exit(9);
  }
  close(listen_fd);
  alarm(10);

  bool ok = gpu::use_host(sock_path);
  int fd = -1;
  uint64_t size = 0;
  ok = ok && gpu::surface_ram(&fd, &size) && size == 4096 && fd >= fileport::kProtectedMin &&
       fd < 1024 && gpu::is_internal_fd(fd);
  // A guest SETEXEC action targeting the fallback surface RAM fd must relocate it.
  ok = ok && gpu::evacuate_surface_ram(fd) == 0 && fcntl(fd, F_GETFD) == -1 &&
       errno == EBADF;
  int moved = -1;
  uint64_t moved_size = 0;
  ok = ok && gpu::surface_ram(&moved, &moved_size) && moved >= 0 && moved != fd &&
       moved_size == 4096 && gpu::is_internal_fd(moved);

  int status = 0;
  alarm(0);
  if (server > 0 && waitpid(server, &status, 0) == server && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
    // Server exited cleanly.
  } else {
    ok = false;
  }
  unlink(ram_path);
  rmdir(dir);
  if (!ok) {
    fprintf(stderr, "gpuramtest: failed\n");
    return 1;
  }
  printf("gpuramtest: ok\n");
  return 0;
}
