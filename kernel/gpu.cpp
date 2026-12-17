// SPDX-License-Identifier: GPL-3.0-or-later

#include "gpu.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <initializer_list>
#include <map>
#include <mutex>
#include <new>
#include <shared_mutex>

#include "fileport.h"
#include "gpu_link.h"
#include "iosurface.h"
#include "log.h"
#include "memobj.h"
#include "path.h"
#include "shm.h"
#include "vm.h"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::gpu {
namespace {

constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xE00002C2);
constexpr int32_t kIOReturnUnsupported = static_cast<int32_t>(0xE00002C7);
constexpr int32_t kIOReturnNoMemory = static_cast<int32_t>(0xE00002BD);
constexpr int32_t kIOReturnNoResources = static_cast<int32_t>(0xE00002BE);
constexpr int32_t kIOReturnNotOpen = static_cast<int32_t>(0xE00002CD);
constexpr int32_t kIOReturnExclusiveAccess = static_cast<int32_t>(0xE00002C5);
constexpr int32_t kIOReturnNotReady = static_cast<int32_t>(0xE00002D8);
constexpr int32_t kIOReturnAborted = static_cast<int32_t>(0xE00002EB);

// ---- the two interfaces, as their clients speak them ---------------------------------------------
//
// Apple's IOGPU device client (IOGPUDeviceCreateWithOptions in IOGPU.framework, iOS 27.2.1):
// opened with type 1 | options << 16; selector 2 is the device's info (0x218 bytes out),
// selector 0 its configuration (0x40 bytes out), each with no input and at its exact size,
// or there is no device; selector 4 (0x20 bytes out) may fail.
constexpr uint32_t kIOGPUDeviceClient = 1;
constexpr uint32_t kIOGPUSelConfig = 0, kIOGPUSelDeviceInfo = 2;
constexpr uint32_t kIOGPUConfigSize = 0x40, kIOGPUDeviceInfoSize = 0x218;
constexpr uint32_t kIOGPUConfigSharedMemory = 0x20;  // u64: the shared memory's size

// reims-vgpu's own client (its guest/kext/src/RgfxUserClientABI.hpp, selector map 1, and the
// wire's version 3 in crates/reims-vgpu-graphics/include/reims_graphics_wire.h).
constexpr uint32_t kRgfxClient = 0x52474658;  // 'RGFX'
constexpr uint32_t kRgfxSelectorMap = 1;
constexpr uint32_t kRgfxSelFeatures = 3;
constexpr uint32_t kRgfxSelOpenContext = 0x100;
constexpr uint32_t kRgfxSelFree = 0x102;
constexpr uint32_t kRgfxSelWaitCompletions = 0x107;
constexpr uint32_t kRgfxSelSurfaceBlock = 0x109;
constexpr uint32_t kRgfxSelDeviceInfo = 0x10b;
constexpr uint32_t kRgfxWireVersion = 3;
constexpr uint64_t kRgfxAllocationsOffset = 4ull << 20;
constexpr uint32_t kRgfxContextObjIdShift = 40;
constexpr uint64_t kRgfxContextVaBase = 1ull << 46;
constexpr uint64_t kRgfxContextVaSpan = 1ull << 41;
// The feature bits the host acts on as it offers them; from bit 3 a bit holds only where
// the guest's driver took it, and this one takes none.
constexpr uint64_t kRgfxFeaturesUnasked = 7;
// Contexts whose bundle takes no span from the kext hold kRgfxContextVaSpan each of the
// guest's GPU addresses, [1 << 46, 1 << 47): 32 of them.
constexpr uint32_t kContexts = 32;

// ---- the recorded device -------------------------------------------------------------------------

struct Record {
  uint32_t magic;  // "IGDV"
  uint32_t wire_version;
  uint64_t region_size;
  uint64_t features;  // as the host offers them
  uint64_t taken;     // as it read back from a driver that took none
  uint32_t features_ext;
  uint32_t device_info_size;
  uint32_t video_caps_size;
  uint32_t reserved;
};
static_assert(sizeof(Record) == 48);
constexpr uint32_t kRecordMagic = 0x56444749;

// Set before the first fork, and so the same in every process.
bool g_present = false;
// The programs that find no accelerator (--gpu-not), set before the first fork.
constexpr int kMaxKept = 16;
char g_kept[kMaxKept][64];
int g_nkept = 0;
const char* g_allowed[kMaxKept];
int g_nallowed = 0;
Record g_record;
std::vector<uint8_t> g_info;  // the device info, then the video caps

// IOSurface's own alignment of the bytes per row it works out, and the most a host may ask
// for: a page (reims-vgpu's guest/kext/src/RgfxSurfaceRows.hpp).
constexpr uint32_t kSurfaceRowsLeast = 64;
constexpr uint32_t kSurfaceRowsMost = 4096;
// RgfxDeviceInfo (reims_graphics_wire.h, device info version 3): its `version` word at 0, and its
// `linear_row_alignment` word at 0x454, which the host writes where it offers the surfaces'
// pages to every guest, else 0.
constexpr uint32_t kDeviceInfoVersion = 3;
constexpr size_t kDeviceInfoRowAlignmentAt = 0x454;
// From the device info, at adopt (before the first fork).
uint32_t g_surface_rows = kSurfaceRowsLeast;

// The alignment the device info asks IOSurface for, as the guest kext reads it.
uint32_t row_alignment_of(const std::vector<uint8_t>& info, uint32_t info_size) {
  uint32_t version = 0, host = 0;
  if (info_size < kDeviceInfoRowAlignmentAt + sizeof host || info.size() < info_size) return kSurfaceRowsLeast;
  memcpy(&version, info.data(), sizeof version);
  memcpy(&host, info.data() + kDeviceInfoRowAlignmentAt, sizeof host);
  const bool power = host != 0 && (host & (host - 1)) == 0;
  if (version != kDeviceInfoVersion || !power || host <= kSurfaceRowsLeast || host > kSurfaceRowsMost)
    return kSurfaceRowsLeast;
  return host;
}

// ---- contexts ------------------------------------------------------------------------------------

// Who holds each context, by host pid (0: free), in the arena: a number and a range of
// GPU addresses are one process's among all of them.
struct Table {
  shm::Lock lock;
  int32_t holder[kContexts];
};
Table* g_table = nullptr;

// This process's context: slot + 1 is its number.
std::mutex g_lock;
int g_slot = -1;
uint64_t g_window = 0;
// Bumped at the context's close, which lets its waiters go.
std::atomic<uint32_t> g_closes{0};

void give_back() {
  if (g_slot < 0) return;
  shm::Hold hold(g_table->lock);
  if (g_table->holder[g_slot] == getpid()) g_table->holder[g_slot] = 0;
  g_slot = -1;
}

// Takes the device of a record's bytes. `from` names where they came from, for the log.
bool adopt(const char* from, const std::vector<uint8_t>& bytes) {
  Record r{};
  bool ok = bytes.size() >= sizeof r;
  if (ok) {
    memcpy(&r, bytes.data(), sizeof r);
    ok = r.magic == kRecordMagic && r.device_info_size != 0 && r.device_info_size <= (1u << 20) &&
         r.video_caps_size <= (1u << 20) &&
         bytes.size() == sizeof r + r.device_info_size + r.video_caps_size;
  }
  if (!ok) {
    logf("ikernel: %s: not a device record", from);
    return false;
  }
  if (r.wire_version != kRgfxWireVersion) {
    logf("ikernel: %s: the device speaks wire version %u, this kernel %u", from, r.wire_version,
         kRgfxWireVersion);
    return false;
  }
  if (r.region_size < kRgfxAllocationsOffset || (r.region_size & (r.region_size - 1)) != 0 ||
      r.region_size > (4ull << 30)) {
    logf("ikernel: %s: a region of %llu bytes", from, (unsigned long long)r.region_size);
    return false;
  }
  g_record = r;
  g_info.assign(bytes.begin() + sizeof r, bytes.end());
  g_present = true;
  g_surface_rows = row_alignment_of(g_info, r.device_info_size);
  if (g_surface_rows > kSurfaceRowsLeast)
    logf("ikernel: IOSurface aligns the bytes per row and plane offsets it works out to %u, as the "
         "GPU's host takes linear images in place", g_surface_rows);
  return true;
}

// ---- the host (--gpu SOCKET) ---------------------------------------------------------------------
//
// With a host, this process's client lives there (kernel/gpu_link.h): its calls go as they
// are, each on a connection of its own while it is in flight, and what is done here is the
// client's window, the range of this process where the blocks it is given lie, each mapped
// out of the region's file at its region offset.

// The host's socket, "" for none. Set before the first fork.
std::string g_host;
std::atomic<bool> g_has_host{false};

// Connections of no client's, for surface and shared event calls from any thread: one a call
// or batch in flight, kept for the next. A fork's child has none of its parent's.
std::mutex g_plain_lock;
std::vector<int> g_plain;      // idle
std::vector<int> g_plain_all;  // includes sockets being connected or waiting for a reply
uint32_t g_plain_generation = 0;  // bumped on exec so in-flight plain sockets close on return

// The surface RAM's file here: -1 before the first ask, -2 where the host has none.
std::mutex g_ram_lock;
int g_ram_fd = -1;
uint64_t g_ram_size = 0;

// The display's connection to the host.
std::mutex g_display_lock;
int g_display_fd = -1;
int g_display_pid = 0;

// Tracks live internal GPU descriptors so is_internal_fd() can answer lock-freely without
// stalling behind blocking host RPCs. Private descriptors (>= fileport::kPrivate) use the
// bitset; descriptors outside that window (including protected one-shot low fallbacks) use
// g_private_overflow with -1 meaning empty. g_fd_lock is a leaf lock held only around
// non-blocking fd syscalls and tracking updates, never across blocking host I/O.
constexpr int kTrackedPrivateFds = 32768;
constexpr size_t kTrackedWords = kTrackedPrivateFds / 64;
constexpr size_t kOverflowPrivateFds = 64;
struct OverflowSlot {
  std::atomic<int> fd{-1};
};
// Shared by guest close/dup/spawn guards; held exclusively for non-blocking GPU fd
// creation/promotion/close and across fork().
std::shared_mutex g_fd_lock;
std::atomic<uint64_t> g_private_bits[kTrackedWords]{};
OverflowSlot g_private_overflow[kOverflowPrivateFds];
std::atomic<uint32_t> g_overflow_count{0};

enum class FdFail { kNone, kSocket, kPromote, kTrack, kConnect };

// Cap per-process fd failure logs so EMFILE retry storms cannot flood ikernel.log.
constexpr uint32_t kFdFailLogLimit = 32;
std::atomic<uint32_t> g_fd_fails_logged{0};

void log_fd_failure(const char* what, FdFail fail, int err) {
  if (fail == FdFail::kNone) return;
  const uint32_t n = g_fd_fails_logged.fetch_add(1, std::memory_order_relaxed) + 1;
  if (n > kFdFailLogLimit) return;
  const char* suffix = n == kFdFailLogLimit ? " (no more of these from this process)" : "";
  switch (fail) {
    case FdFail::kSocket:
      logf("ikernel: could not open %s socket: %s (errno %d)%s", what, strerror(err), err, suffix);
      break;
    case FdFail::kPromote:
      logf("ikernel: could not move %s fd to %d+: %s (errno %d)%s", what, fileport::kPrivate,
           strerror(err), err, suffix);
      break;
    case FdFail::kTrack:
      logf("ikernel: could not track %s fd: internal fd table full (errno %d)%s", what, err, suffix);
      break;
    case FdFail::kConnect:
    case FdFail::kNone:
      break;
  }
}

bool needs_fd_guard(int fd) {
  return fd >= 0 && g_has_host.load(std::memory_order_acquire);
}

bool track_internal_fd_locked(int fd) {
  if (fd < 0) return false;
  if (fd >= fileport::kPrivate && fd - fileport::kPrivate < kTrackedPrivateFds) {
    const int off = fd - fileport::kPrivate;
    g_private_bits[off / 64].fetch_or(1ull << (off % 64), std::memory_order_release);
    return true;
  }
  std::atomic<int>* empty = nullptr;
  for (auto& slot : g_private_overflow) {
    const int cur = slot.fd.load(std::memory_order_relaxed);
    if (cur == fd) return true;
    if (cur < 0 && !empty) empty = &slot.fd;
  }
  if (!empty) return false;
  empty->store(fd, std::memory_order_release);
  g_overflow_count.fetch_add(1, std::memory_order_release);
  return true;
}

void untrack_internal_fd_locked(int fd) {
  if (fd < 0) return;
  if (fd >= fileport::kPrivate && fd - fileport::kPrivate < kTrackedPrivateFds) {
    const int off = fd - fileport::kPrivate;
    g_private_bits[off / 64].fetch_and(~(1ull << (off % 64)), std::memory_order_release);
    return;
  }
  for (auto& slot : g_private_overflow) {
    if (slot.fd.load(std::memory_order_relaxed) == fd) {
      slot.fd.store(-1, std::memory_order_release);
      g_overflow_count.fetch_sub(1, std::memory_order_release);
      return;
    }
  }
}

void close_private_fd_locked(int fd) {
  if (fd < 0) return;
  const int saved = errno;
  // Clear tracking before close while holding g_fd_lock exclusively so once Linux can
  // recycle fd to a guest syscall, is_internal_fd(fd) is already false while guarded
  // guest close/dup2/dup3 calls cannot race the close.
  untrack_internal_fd_locked(fd);
  ::close(fd);
  errno = saved;
}

void close_private_fd(int fd) {
  if (fd < 0) return;
  std::unique_lock<std::shared_mutex> hold(g_fd_lock);
  close_private_fd_locked(fd);
}

void close_all_tracked_private_fds() {
  for (size_t w = 0; w < kTrackedWords; ++w) {
    uint64_t bits = g_private_bits[w].exchange(0, std::memory_order_acq_rel);
    while (bits) {
      const unsigned bit = static_cast<unsigned>(__builtin_ctzll(bits));
      ::close(fileport::kPrivate + static_cast<int>(w * 64 + bit));
      bits &= bits - 1;
    }
  }
  for (auto& slot : g_private_overflow) {
    const int fd = slot.fd.exchange(-1, std::memory_order_acq_rel);
    if (fd >= 0) ::close(fd);
  }
  g_overflow_count.store(0, std::memory_order_release);
}

// This process's client at the host (g_lock).
uint64_t g_client = 0, g_key = 0;
int g_region_fd = -1;
std::vector<int> g_idle, g_busy;  // its connections
uint32_t g_generation = 0;        // bumped at the client's end: a connection of before is stale
std::map<uint64_t, uint64_t> g_blocks;  // region offset -> bytes, mapped in the window
int g_opens = 0;  // the 'RGFX' connections this process holds

// --log frames: this process's calls to the host. The completion thread's sleep is
// left out. Keep the lock off the log write, and out of a fork's child.
struct CallStats {
  uint64_t since_us = 0, calls = 0, calls_us = 0, submits = 0, submits_us = 0, longest_us = 0, failed = 0;
  uint32_t longest_selector = 0;
};
std::mutex g_calls_lock;
CallStats g_calls;

void note_call(uint32_t selector, int32_t result, uint64_t now_us, uint64_t us) {
  CallStats report;
  {
    std::lock_guard<std::mutex> hold(g_calls_lock);
    auto& s = g_calls;
    if (!s.since_us) s.since_us = now_us;
    ++s.calls;
    s.calls_us += us;
    if (result != 0) ++s.failed;
    if (selector == 0x105) ++s.submits, s.submits_us += us;  // object creates and destroys
    if (s.calls == 1 || us > s.longest_us) {
      s.longest_us = us;
      s.longest_selector = selector;
    }
    // Threads sample the clock before taking this lock, so an older call can arrive late.
    // 乱序样本也要计数，先比较时间再做无符号减法。
    if (now_us < s.since_us || now_us - s.since_us < 1000000) return;
    report = s;
    s = {};
    s.since_us = now_us;
  }
  logf("gpu calls: %llu in %llu ms took %.1f ms (longest %.1f); of them %llu creates and destroys, %.1f ms; "
       "host pid %d, longest selector %#x, %llu failed",
       (unsigned long long)report.calls, (unsigned long long)((now_us - report.since_us) / 1000),
       report.calls_us / 1e3, report.longest_us / 1e3, (unsigned long long)report.submits,
       report.submits_us / 1e3, getpid(), report.longest_selector, (unsigned long long)report.failed);
}

bool connect_host(int fd) {
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  const size_t len = g_host.size();
  memcpy(addr.sun_path, g_host.data(), len);
  if (g_host[0] == '@') addr.sun_path[0] = 0;  // the abstract namespace
  return connect(fd, reinterpret_cast<sockaddr*>(&addr),
                 static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + len)) == 0;
}

// Moves a GPU descriptor into the private range (>= fileport::kPrivate) and marks it
// internal while holding g_fd_lock. When allow_low_fallback is set and private slots are
// exhausted, keeps the low descriptor tracked as internal and records the promotion error.
// Always closes `fd` on failure and preserves errno.
int promote_private_fd_locked(int fd, bool allow_low_fallback = false, FdFail* fail = nullptr,
                              int* err_out = nullptr) {
  if (fd < 0) return -1;
  if (fd >= fileport::kPrivate) {
    if (!track_internal_fd_locked(fd)) {
      ::close(fd);
      if (fail) *fail = FdFail::kTrack;
      if (err_out) *err_out = ENOMEM;
      errno = ENOMEM;
      return -1;
    }
    return fd;
  }
  const int high = fcntl(fd, F_DUPFD_CLOEXEC, fileport::kPrivate);
  if (high >= 0) {
    if (!track_internal_fd_locked(high)) {
      ::close(high);
      ::close(fd);
      if (fail) *fail = FdFail::kTrack;
      if (err_out) *err_out = ENOMEM;
      errno = ENOMEM;
      return -1;
    }
    ::close(fd);
    return high;
  }
  const int err = errno;
  if (allow_low_fallback) {
    if (track_internal_fd_locked(fd)) {
      if (fail) *fail = FdFail::kPromote;
      if (err_out) *err_out = err;
      return fd;
    }
    ::close(fd);
    if (fail) *fail = FdFail::kTrack;
    if (err_out) *err_out = ENOMEM;
    errno = ENOMEM;
    return -1;
  }
  ::close(fd);
  if (fail) *fail = FdFail::kPromote;
  if (err_out) *err_out = err;
  errno = err;
  return -1;
}

// Creates a host link socket atomically with private promotion and internal-fd tracking under
// g_fd_lock so concurrent fork() never inherits an untracked low socket.
int create_gpu_socket(bool private_fd, bool allow_low_fallback = false, FdFail* fail = nullptr,
                      int* err_out = nullptr) {
  if (fail) *fail = FdFail::kNone;
  if (err_out) *err_out = 0;
  if (!private_fd) {
    const int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) {
      if (fail) *fail = FdFail::kSocket;
      if (err_out) *err_out = errno;
    }
    return fd;
  }
  std::unique_lock<std::shared_mutex> hold(g_fd_lock);
  const int raw = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (raw < 0) {
    const int err = errno;
    if (fail) *fail = FdFail::kSocket;
    if (err_out) *err_out = err;
    errno = err;
    return -1;
  }
  return promote_private_fd_locked(raw, allow_low_fallback, fail, err_out);
}

int dial(bool private_fd = true, FdFail* fail = nullptr, int* err_out = nullptr) {
  const int fd = create_gpu_socket(private_fd, false, fail, err_out);
  if (fd < 0) return -1;
  if (!connect_host(fd)) {
    const int err = errno;
    if (private_fd) close_private_fd(fd);
    else ::close(fd);
    if (fail) *fail = FdFail::kConnect;
    if (err_out) *err_out = err;
    errno = err;
    return -1;
  }
  return fd;
}

// One request and its reply. The reply's bytes past its header land in `bytes`. When `passed`
// is non-null, polls outside g_fd_lock and runs non-blocking recvmsg + private-fd promotion
// atomically under g_fd_lock so concurrent fork() cannot inherit an untracked SCM_RIGHTS fd;
// a promotion or tracking failure leaves *passed == -1 and sets *fail / *fail_err.
bool exchange(int fd, const gpulink::Request& rq, const void* struct_in, gpulink::Reply& rp,
              std::vector<uint8_t>& bytes, int* passed = nullptr, FdFail* fail = nullptr,
              int* fail_err = nullptr) {
  if (passed) *passed = -1;
  if (fail) *fail = FdFail::kNone;
  if (fail_err) *fail_err = 0;
  iovec out[2] = {{const_cast<gpulink::Request*>(&rq), sizeof rq},
                  {const_cast<void*>(struct_in), rq.struct_in_size}};
  msghdr msg{};
  msg.msg_iov = out;
  msg.msg_iovlen = rq.struct_in_size ? 2 : 1;
  ssize_t n;
  do n = sendmsg(fd, &msg, MSG_NOSIGNAL);
  while (n < 0 && errno == EINTR);
  if (n != static_cast<ssize_t>(sizeof rq + rq.struct_in_size)) return false;
  const bool small_reply = rq.op != gpulink::kHello && rq.struct_out_max <= 256;
  alignas(gpulink::Reply) uint8_t small_buf[sizeof rp + 256];
  uint8_t* recv_buf = small_buf;
  size_t recv_cap = sizeof small_buf;
  if (!small_reply) {
    static thread_local std::vector<uint8_t> tls_large_buf;
    constexpr size_t want = sizeof rp + gpulink::kStructMax;
    if (tls_large_buf.size() < want) tls_large_buf.resize(want);
    recv_buf = tls_large_buf.data();
    recv_cap = want;
  }
  iovec in = {recv_buf, recv_cap};
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))];
  bool ok = false;
  if (passed) {
    while (true) {
      pollfd pfd{fd, POLLIN, 0};
      int pr;
      do pr = poll(&pfd, 1, -1);
      while (pr < 0 && errno == EINTR);
      if (pr < 0) return false;
      std::unique_lock<std::shared_mutex> hold(g_fd_lock);
      msghdr reply{};
      reply.msg_iov = &in;
      reply.msg_iovlen = 1;
      reply.msg_control = control;
      reply.msg_controllen = sizeof control;
      n = recvmsg(fd, &reply, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
      if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
      if (n < 0) return false;
      int got = -1;
      for (cmsghdr* cm = CMSG_FIRSTHDR(&reply); cm; cm = CMSG_NXTHDR(&reply, cm))
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS &&
            cm->cmsg_len >= CMSG_LEN(sizeof got))
          memcpy(&got, CMSG_DATA(cm), sizeof got);
      ok = n >= static_cast<ssize_t>(sizeof rp) && (reply.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) == 0;
      if (ok) {
        memcpy(&rp, recv_buf, sizeof rp);
        ok = sizeof rp + rp.struct_out_size == static_cast<size_t>(n) && rp.scalars_out <= gpulink::kScalars;
      }
      if (ok && got >= 0) {
        const int promoted = promote_private_fd_locked(got, false, fail, fail_err);
        if (promoted >= 0) *passed = promoted;
      } else if (got >= 0) {
        ::close(got);
      }
      break;
    }
  } else {
    msghdr reply{};
    reply.msg_iov = &in;
    reply.msg_iovlen = 1;
    do n = recvmsg(fd, &reply, MSG_CMSG_CLOEXEC);
    while (n < 0 && errno == EINTR);
    if (n < 0) return false;
    ok = n >= static_cast<ssize_t>(sizeof rp) && (reply.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) == 0;
    if (ok) {
      memcpy(&rp, recv_buf, sizeof rp);
      ok = sizeof rp + rp.struct_out_size == static_cast<size_t>(n) && rp.scalars_out <= gpulink::kScalars;
    }
  }
  if (ok) {
    if (rp.struct_out_size) bytes.assign(recv_buf + sizeof rp, recv_buf + n);
    else bytes.clear();
  }
  return ok;
}

// A connection of this process's client for one call, the client opened at the first.
// When require_open is true, returns -2 if the shared client has no open contexts (g_opens == 0).
int take_connection(uint32_t* generation, bool require_open = false) {
  std::lock_guard<std::mutex> hold(g_lock);
  if (require_open && g_opens == 0) return -2;
  *generation = g_generation;
  if (!g_idle.empty()) {
    int fd = g_idle.back();
    g_idle.pop_back();
    g_busy.push_back(fd);
    return fd;
  }
  FdFail fail = FdFail::kNone;
  int err = 0;
  int fd = dial(true, &fail, &err);
  if (fd < 0) {
    if (fail == FdFail::kConnect)
      logf("ikernel: the GPU's host at %s is gone (errno %d)", g_host.c_str(), err);
    else
      log_fd_failure("GPU client link", fail, err);
    return -1;
  }
  const bool opening = g_client == 0;
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = opening ? gpulink::kOpen : gpulink::kAttach;
  rq.client = g_client;
  rq.key = g_key;
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  int region = -1;
  FdFail recv_fail = FdFail::kNone;
  int recv_err = 0;
  if (!exchange(fd, rq, nullptr, rp, bytes, opening ? &region : nullptr,
                opening ? &recv_fail : nullptr, opening ? &recv_err : nullptr) ||
      rp.result != 0 || (opening && region < 0)) {
    if (region >= 0) close_private_fd(region);
    close_private_fd(fd);
    if (recv_fail != FdFail::kNone) log_fd_failure("GPU region", recv_fail, recv_err);
    return -1;
  }
  if (opening) {
    g_client = rp.client;
    g_key = rp.key;
    g_region_fd = region;
  }
  g_busy.push_back(fd);
  return fd;
}

void give_connection(int fd, uint32_t generation, bool good) {
  std::lock_guard<std::mutex> hold(g_lock);
  auto it = std::find(g_busy.begin(), g_busy.end(), fd);
  if (it != g_busy.end()) {
    *it = g_busy.back();
    g_busy.pop_back();
  }
  // One of a client that has ended since, or that failed, is not used again. A failed one
  // ends the client at the host, as any of its connections' ends does, so live attached sockets
  // stay pooled in g_idle rather than closing overflow ones.
  if (good && generation == g_generation) g_idle.push_back(fd);
  else close_private_fd(fd);
}

// The client's end here (g_lock held): its connections closed, which is its close at the
// host, the calls in flight on them let go. The window's range is the caller's to drop.
void end_client() {
  while (!g_idle.empty()) {
    const int fd = g_idle.back();
    g_idle.pop_back();
    close_private_fd(fd);
  }
  // A call in flight holds its connection, and closes it as it returns.
  for (int fd : g_busy) shutdown(fd, SHUT_RDWR);
  const int region = g_region_fd;
  g_region_fd = -1;
  if (region >= 0) close_private_fd(region);
  g_client = g_key = 0;
  g_blocks.clear();
  g_generation++;
}

// The shared events' ports no process holds any more, which the host has yet to hear of
// (in the arena: the process that let go of the last right may be one that is ending).
struct GonePorts {
  shm::Lock lock;
  uint32_t count;
  uint64_t names[512];
};
GonePorts* g_gone = nullptr;

// A request of no client's, on `fd`: the reply's result, kIOReturnNotReady where the host is
// gone.
int32_t plain_call(int fd, gpulink::Op op, std::initializer_list<uint64_t> in, uint64_t* out0 = nullptr) {
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = op;
  for (uint64_t v : in) rq.in[rq.scalars_in++] = v;
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  if (!exchange(fd, rq, nullptr, rp, bytes)) return kIOReturnNotReady;
  if (out0) *out0 = rp.out[0];
  return rp.result;
}

void close_plain_locked() {
  for (int fd : g_plain_all) close_private_fd_locked(fd);
  g_plain_all.clear();
  g_plain.clear();
}

// Each idle clientless socket holds a gpu-client-* thread in gpu-host, so keep at most one warm
// socket per guest process and close burst overflow sockets on return.
constexpr size_t kMaxIdlePlain = 1;

void give_plain(int fd, uint32_t generation, bool good) {
  std::lock_guard<std::mutex> hold(g_plain_lock);
  // Never cache a stale or low one-shot fallback socket in the idle pool.
  if (good && generation == g_plain_generation && fd >= fileport::kPrivate &&
      g_plain.size() < kMaxIdlePlain) {
    g_plain.push_back(fd);
    return;
  }
  std::erase(g_plain_all, fd);
  close_private_fd(fd);
}

int take_plain(uint32_t* generation) {
  int fd;
  FdFail fail = FdFail::kNone;
  int err = 0;
  {
    std::lock_guard<std::mutex> hold(g_plain_lock);
    *generation = g_plain_generation;
    if (!g_plain.empty()) {
      fd = g_plain.back();
      g_plain.pop_back();
      return fd;
    }
    // Track every plain socket under g_plain_lock + g_fd_lock before connecting so fork sees
    // in-flight connections while keeping blocking host I/O outside both locks. Under private
    // slot exhaustion, keep a protected uncached low socket so one-shot surface_lock/surface_gone
    // calls still complete instead of skipping sync or stranding surface RAM.
    fd = create_gpu_socket(/*private_fd=*/true, /*allow_low_fallback=*/true, &fail, &err);
    if (fd >= 0) g_plain_all.push_back(fd);
  }
  if (fail != FdFail::kNone) log_fd_failure("GPU plain link", fail, err);
  if (fd < 0) return -1;
  if (connect_host(fd)) return fd;
  give_plain(fd, *generation, false);
  return -1;
}

int32_t any_call(gpulink::Op op, std::initializer_list<uint64_t> in, uint64_t* out0 = nullptr) {
  if (g_host.empty()) return kIOReturnUnsupported;
  uint32_t generation = 0;
  const int fd = take_plain(&generation);
  if (fd < 0) return kIOReturnNotReady;
  const int32_t r = plain_call(fd, op, in, out0);
  // 断链时主机可能已经分配了事件名，不可重发同一请求。
  give_plain(fd, generation, r != kIOReturnNotReady);
  return r;
}

// Tells the host of the ports that went since the last call.
void tell_gone_ports() {
  if (!g_gone) return;
  std::vector<uint64_t> names;
  {
    shm::Hold hold(g_gone->lock);
    if (!g_gone->count) return;
    names.assign(g_gone->names, g_gone->names + g_gone->count);
    g_gone->count = 0;
  }
  // Keep one connection for the batch. On a broken link, resume with the next name.
  int fd = -1;
  uint32_t generation = 0;
  for (uint64_t name : names) {
    if (fd < 0) fd = take_plain(&generation);
    if (fd < 0) return;
    if (plain_call(fd, gpulink::kEventUnname, {name}) == kIOReturnNotReady) {
      give_plain(fd, generation, false);
      fd = -1;
    }
  }
  if (fd >= 0) give_plain(fd, generation, true);
}

int32_t host_method(uint32_t selector, const std::vector<uint64_t>& in, const std::string& struct_in,
                    uint64_t struct_out_max, std::vector<uint64_t>& out,
                    std::vector<uint8_t>& struct_out, gpulink::Op op = gpulink::kMethod,
                    bool require_open = false) {
  const bool bad_args = in.size() > gpulink::kScalars || out.size() > gpulink::kScalars ||
                        struct_in.size() > gpulink::kStructMax;
  const bool need_surface_prep =
      !bad_args && selector == kRgfxSelSurfaceBlock && in.size() == 6 && op == gpulink::kMethod;
  if (require_open && (bad_args || need_surface_prep)) {
    std::lock_guard<std::mutex> hold(g_lock);
    if (g_opens == 0) return kIOReturnNotOpen;
  }
  if (bad_args) return kIOReturnBadArgument;
  if (need_surface_prep) {
    // A surface's block in place (base, length, size, 1, IOSurfaceID, cacheable): the host
    // hears where the surface's pixels lie in the surface RAM. One that lies in none is copied.
    uint64_t at = 0, length = 0;
    if (!iosurface::pages_for_gpu(static_cast<uint32_t>(in[4]), in[0], in[1], &at, &length))
      return kIOReturnUnsupported;
    std::vector<uint64_t> more(in);
    more.push_back(at);
    more.push_back(length);
    return host_method(selector, more, struct_in, struct_out_max, out, struct_out, op, require_open);
  }
  if (selector == kRgfxSelFree && in.size() == 1) {
    // The block leaves the process before the host learns of its release.
    std::lock_guard<std::mutex> hold(g_lock);
    if (require_open && g_opens == 0) return kIOReturnNotOpen;
    auto it = g_blocks.find(in[0]);
    if (it != g_blocks.end()) {
      if (g_window) {
        mmap(reinterpret_cast<void*>(g_window + it->first), it->second, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
        memobj::bump_maps_gen();
      }
      g_blocks.erase(it);
    }
  }
  uint32_t generation = 0;
  int fd = take_connection(&generation, require_open);
  if (fd == -2) return kIOReturnNotOpen;
  if (fd < 0) return kIOReturnNotReady;
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = op;
  rq.selector = selector;
  rq.scalars_in = static_cast<uint32_t>(in.size());
  rq.scalars_out = static_cast<uint32_t>(out.size());
  rq.struct_in_size = static_cast<uint32_t>(struct_in.size());
  rq.struct_out_max = struct_out_max;
  for (size_t i = 0; i < in.size(); ++i) rq.in[i] = in[i];
  gpulink::Reply rp{};
  const bool answered = exchange(fd, rq, struct_in.data(), rp, struct_out);
  give_connection(fd, generation, answered);
  if (!answered) {
    // The client ended under the call (its close here, or the host's end).
    struct_out.clear();
    return selector == kRgfxSelWaitCompletions ? kIOReturnNotOpen : kIOReturnAborted;
  }
  for (size_t i = 0; i < out.size(); ++i) out[i] = rp.out[i];
  if (struct_out.size() > struct_out_max) struct_out.resize(struct_out_max);
  if (rp.result != 0) return rp.result;
  if (selector != kRgfxSelOpenContext && rp.map_size == 0) return 0;
  std::lock_guard<std::mutex> hold(g_lock);
  if (generation != g_generation) return kIOReturnNotOpen;
  if (selector == kRgfxSelOpenContext) {
    // The window: the region's size of this process's addresses, nothing of it mapped yet.
    if (!g_window) g_window = vm::allocate(g_record.region_size);
    if (!g_window) return kIOReturnNoMemory;
    if (out.size() > 4) {
      out[3] = g_window;
      out[4] = g_record.region_size;
    }
  }
  if (rp.map_size != 0) {
    if (!g_window || rp.map_offset > g_record.region_size ||
        rp.map_size > g_record.region_size - rp.map_offset ||
        mmap(reinterpret_cast<void*>(g_window + rp.map_offset), rp.map_size, PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_FIXED, g_region_fd, static_cast<off_t>(rp.map_offset)) == MAP_FAILED) {
      logf("ikernel: no mapping of the GPU region's block at %#llx (%llu bytes, errno %d)",
           (unsigned long long)rp.map_offset, (unsigned long long)rp.map_size, errno);
      return kIOReturnNoMemory;
    }
    g_blocks[rp.map_offset] = rp.map_size;
    memobj::bump_maps_gen();
  }
  return 0;
}

}  // namespace

bool use_record(const char* host_path) {
  int fd = ::open(host_path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    logf("ikernel: --gpu-record %s: errno %d", host_path, errno);
    return false;
  }
  std::vector<uint8_t> bytes((2u << 20) + sizeof(Record) + 1);
  ssize_t n = read(fd, bytes.data(), bytes.size());
  ::close(fd);
  bytes.resize(n > 0 ? static_cast<size_t>(n) : 0);
  if (!adopt(host_path, bytes)) return false;
  g_table = shm::make<Table>();
  return true;
}

bool use_host(const char* socket_path) {
  g_host = socket_path;
  if (g_host.empty() || g_host.size() >= sizeof(sockaddr_un{}.sun_path)) {
    logf("ikernel: --gpu %s: not a socket's name", socket_path);
    g_host.clear();
    g_has_host.store(false, std::memory_order_release);
    return false;
  }
  // Transient kHello probe closed before any guest starts; allow low-rlimit environments.
  int fd = dial(/*private_fd=*/false);
  if (fd < 0) {
    logf("ikernel: --gpu %s: no host there (errno %d)", socket_path, errno);
    g_host.clear();
    g_has_host.store(false, std::memory_order_release);
    return false;
  }
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = gpulink::kHello;
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  const bool ok = exchange(fd, rq, nullptr, rp, bytes) && rp.result == 0 && adopt(socket_path, bytes);
  ::close(fd);
  if (!ok) {
    logf("ikernel: --gpu %s: the host gave no device", socket_path);
    g_host.clear();
    g_has_host.store(false, std::memory_order_release);
  } else {
    g_gone = shm::make<GonePorts>();
    g_has_host.store(true, std::memory_order_release);
  }
  return ok;
}

bool present() { return g_present; }

uint32_t surface_row_alignment() { return g_surface_rows; }

void write_corevideo_alignment() {
  const char* root = path::root();
  if (!root || !*root) return;
  char dir[path::kMax], file[path::kMax + 64], fresh[path::kMax + 80];
  snprintf(dir, sizeof dir, "%s/private/var/preferences", root);
  snprintf(file, sizeof file, "%s/com.apple.corevideo.plist", dir);
  snprintf(fresh, sizeof fresh, "%s.new", file);
  char plist[512];
  const int n = snprintf(plist, sizeof plist,
                         "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                         "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                         "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                         "<plist version=\"1.0\">\n<dict>\n"
                         "\t<key>corevideo_minimum_alignment</key>\n\t<integer>%u</integer>\n"
                         "</dict>\n</plist>\n",
                         g_surface_rows);
  // The same file already there: nothing to write.
  if (int fd = ::open(file, O_RDONLY | O_CLOEXEC); fd >= 0) {
    char have[sizeof plist];
    const ssize_t got = read(fd, have, sizeof have);
    ::close(fd);
    if (got == n && memcmp(have, plist, n) == 0) return;
  }
  mkdir(dir, 0755);
  int fd = ::open(fresh, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  bool ok = fd >= 0 && write(fd, plist, n) == n;
  if (fd >= 0) ok = ::close(fd) == 0 && ok;
  if (ok) ok = rename(fresh, file) == 0;
  if (!ok) {
    logf("ikernel: cannot write %s (errno %d)", file, errno);
    unlink(fresh);
    return;
  }
  logf("ikernel: CoreVideo aligns its buffers' rows to %u bytes (corevideo_minimum_alignment)",
       g_surface_rows);
}

void keep_from(const char* program) {
  if (g_nkept < kMaxKept) snprintf(g_kept[g_nkept++], sizeof g_kept[0], "%s", program);
}

void allow_only(const char* program) {
  if (g_nallowed < kMaxKept) g_allowed[g_nallowed++] = program;
}

bool restricted() { return g_nallowed != 0; }

bool kept_from(const char* program) {
  for (int i = 0; i < g_nkept; ++i)
    if (strcmp(g_kept[i], program) == 0) return true;
  for (int i = 0; i < g_nallowed; ++i)
    if (strcmp(g_allowed[i], program) == 0) return false;
  return restricted();
}

bool kept_from_here() {
  const char* base = strrchr(g_exe_path, '/');
  return kept_from(base ? base + 1 : g_exe_path);
}

int32_t open(uint32_t type) {
  if (!g_present) return kIOReturnUnsupported;
  if (type == kRgfxClient) {
    std::lock_guard<std::mutex> hold(g_lock);
    g_opens++;
    return 0;
  }
  if ((type & 0xffff) == kIOGPUDeviceClient || (type & 0xffff) == 5) return 0;
  return kIOReturnUnsupported;
}

void close(uint32_t type) {
  if (type != kRgfxClient) return;
  std::lock_guard<std::mutex> hold(g_lock);
  if (g_opens > 0) g_opens--;
  if (!g_host.empty()) {
    // The process's connections share its one client at the host, which the last ends.
    if (g_opens > 0) return;
    end_client();
    if (g_window) vm::release(g_window, g_record.region_size);
    g_window = 0;
    return;
  }
  if (g_slot < 0) return;
  give_back();
  if (g_window) vm::release(g_window, g_record.region_size);
  g_window = 0;
  g_closes.fetch_add(1);
  shm::wake_all(&g_closes);
}

void reset() {
  {
    std::lock_guard<std::mutex> hold(g_calls_lock);
    g_calls = {};
  }
  g_fd_fails_logged.store(0, std::memory_order_relaxed);
  std::lock_guard<std::mutex> hold(g_lock);
  g_opens = 0;
  g_window = 0;  // vm::reset dropped it
  if (!g_host.empty()) {
    end_client();
    return;
  }
  give_back();
}

void before_fork() {
  g_plain_lock.lock();
  g_fd_lock.lock();
}

void after_fork(bool child) {
  if (child) {
    // Reinitialize both locks in place instead of unlocking: libc++'s std::shared_mutex uses
    // an internal mutex that a concurrent parent waiter can hold across fork().
    close_plain_locked();
    new (&g_fd_lock) std::shared_mutex();
    new (&g_plain_lock) std::mutex();
    return;
  }
  g_fd_lock.unlock();
  g_plain_lock.unlock();
}

void reset_after_fork() {
  // The parent's client is the parent's: its connections are only closed here, which ends
  // nothing while the parent holds them, and its window's range is free again.
  new (&g_lock) std::mutex();
  new (&g_plain_lock) std::mutex();
  new (&g_ram_lock) std::mutex();
  new (&g_display_lock) std::mutex();
  new (&g_calls_lock) std::mutex();
  new (&g_fd_lock) std::shared_mutex();
  g_calls = {};
  g_fd_fails_logged.store(0, std::memory_order_relaxed);
  // Placement-new unlocked containers rather than .clear() so a concurrent fork cannot
  // walk torn parent pointers inside g_idle/g_busy/g_blocks.
  new (&g_plain_all) std::vector<int>();
  new (&g_plain) std::vector<int>();
  g_plain_generation = 0;
  if (g_host.empty()) {
    g_slot = -1;  // the parent's, by its pid in the table
  } else {
    new (&g_idle) std::vector<int>();
    new (&g_busy) std::vector<int>();
    g_region_fd = -1;
    g_ram_fd = -1;
    g_ram_size = 0;
    g_display_fd = -1;
    g_display_pid = 0;
    g_client = g_key = 0;
    new (&g_blocks) std::map<uint64_t, uint64_t>();
  }
  // Every live GPU host fd is in the tracked set frozen under g_fd_lock across fork;
  // closing only tracked fds avoids double-closing a stale entry from an unlocked container.
  close_all_tracked_private_fds();
  if (g_window) vm::release(g_window, g_record.region_size);
  g_window = 0;
  g_opens = 0;
}

void reset_on_exec() {
  // execve runs in place while sibling threads may still hold GPU locks, so acquire
  // each live lock before g_fd_lock instead of reconstructing mutexes.
  {
    std::lock_guard<std::mutex> hold(g_calls_lock);
    g_calls = {};
  }
  g_fd_fails_logged.store(0, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> hold(g_plain_lock);
    if (!g_plain.empty()) {
      std::unique_lock<std::shared_mutex> fd_hold(g_fd_lock);
      for (int fd : g_plain) {
        std::erase(g_plain_all, fd);
        close_private_fd_locked(fd);
      }
      g_plain.clear();
    }
    // Let in-flight clientless calls (such as kSurfaceGone) finish; bumping the generation
    // makes give_plain() close their sockets on return instead of pooling them.
    g_plain_generation++;
  }
  // Keep g_ram_fd open and tracked across in-place execve: it is the global surface RAM
  // file in the private range, and sibling threads in iosurface.cpp may still hold a
  // borrowed fd until exec_image() finishes.
  {
    std::lock_guard<std::mutex> hold(g_display_lock);
    const int disp = g_display_fd;
    g_display_fd = -1;
    g_display_pid = 0;
    if (disp >= 0) close_private_fd(disp);
  }
  {
    std::lock_guard<std::mutex> hold(g_lock);
    g_opens = 0;
    // Unmap the shared GPU window before disconnecting so gpu-host cannot reassign
    // blocks while a sibling thread still has a writable mapping.
    if (g_window) {
      vm::release(g_window, g_record.region_size);
      g_window = 0;
    }
    if (!g_host.empty()) {
      end_client();
    } else {
      give_back();
      g_closes.fetch_add(1);
      shm::wake_all(&g_closes);
    }
  }
}

int32_t method(uint32_t type, uint32_t selector, const std::vector<uint64_t>& in,
               const std::string& struct_in, uint64_t struct_out_max, std::vector<uint64_t>& out,
               std::vector<uint8_t>& struct_out) {
  struct_out.clear();
  if (!g_present) return kIOReturnUnsupported;

  if (type != kRgfxClient) {
    // The IOGPU base's device client.
    if (!in.empty() || !out.empty() || !struct_in.empty()) return kIOReturnUnsupported;
    if (selector == kIOGPUSelDeviceInfo && struct_out_max == kIOGPUDeviceInfoSize) {
      // All zero: its u32 at 0x14 counts a table the base reads, and this device has none.
      struct_out.assign(kIOGPUDeviceInfoSize, 0);
      return 0;
    }
    if (selector == kIOGPUSelConfig && struct_out_max == kIOGPUConfigSize) {
      // No memory of the GPU's own (0x10); the shared memory is the region's.
      struct_out.assign(kIOGPUConfigSize, 0);
      memcpy(struct_out.data() + kIOGPUConfigSharedMemory, &g_record.region_size, 8);
      return 0;
    }
    return kIOReturnUnsupported;
  }

  if (!g_host.empty()) {
    if (!log_on(Log::kFrames) || selector == kRgfxSelWaitCompletions)
      return host_method(selector, in, struct_in, struct_out_max, out, struct_out, gpulink::kMethod,
                         true);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    const int32_t r =
        host_method(selector, in, struct_in, struct_out_max, out, struct_out, gpulink::kMethod, true);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const uint64_t us = static_cast<uint64_t>((t1.tv_sec - t0.tv_sec) * 1000000ll + (t1.tv_nsec - t0.tv_nsec) / 1000);
    const uint64_t now_us = static_cast<uint64_t>(t1.tv_sec) * 1000000ull + static_cast<uint64_t>(t1.tv_nsec) / 1000;
    note_call(selector, r, now_us, us);
    return r;
  }

  switch (selector) {
    case kRgfxSelFeatures:
      // The device's feature word, the kext's own (none of its optional calls are here),
      // and the selector map these numbers are of.
      if (!in.empty() || out.size() != 3) return kIOReturnBadArgument;
      out[0] = (g_record.features & kRgfxFeaturesUnasked) | (g_record.taken & ~kRgfxFeaturesUnasked);
      out[1] = 0;
      out[2] = kRgfxSelectorMap;
      return 0;
    case kRgfxSelDeviceInfo:
      // The device info alone, or with the video caps after it, at its exact size.
      if (!in.empty() || !struct_in.empty()) return kIOReturnBadArgument;
      if (struct_out_max != g_record.device_info_size && struct_out_max != g_info.size())
        return kIOReturnBadArgument;
      struct_out.assign(g_info.begin(), g_info.begin() + static_cast<ptrdiff_t>(struct_out_max));
      return 0;
    case kRgfxSelOpenContext: {
      // The context's number, its object-id and GPU-address bases, and its window: the
      // range of this process where its parts of the region lie, nothing of it mapped yet.
      // Five outputs: a client that asks for the span or a doorbell page reads a kext
      // feature this one does not offer.
      if (!in.empty() || out.size() != 5) return kIOReturnBadArgument;
      std::lock_guard<std::mutex> hold(g_lock);
      if (g_slot >= 0) return kIOReturnExclusiveAccess;
      int slot = -1;
      {
        shm::Hold table(g_table->lock);
        for (uint32_t i = 0; i < kContexts && slot < 0; ++i) {
          int32_t pid = g_table->holder[i];
          // A holder that is gone (killed, or ended without a close) left its slot.
          if (pid == 0 || (kill(pid, 0) != 0 && errno == ESRCH)) slot = static_cast<int>(i);
        }
        if (slot >= 0) g_table->holder[slot] = getpid();
      }
      if (slot < 0) return kIOReturnNoResources;
      g_slot = slot;
      g_window = vm::allocate(g_record.region_size);
      if (!g_window) {
        give_back();
        return kIOReturnNoMemory;
      }
      const uint64_t number = static_cast<uint64_t>(slot) + 1;
      out[0] = number;
      out[1] = number << kRgfxContextObjIdShift;
      out[2] = kRgfxContextVaBase + static_cast<uint64_t>(slot) * kRgfxContextVaSpan;
      out[3] = g_window;
      out[4] = g_record.region_size;
      return 0;
    }
    case kRgfxSelWaitCompletions: {
      // Returns when the count of completions is no longer the one given. With no host
      // nothing completes, so only the context's close ends the wait.
      if (in.empty() || out.size() != 1) return kIOReturnBadArgument;
      uint32_t closes;
      {
        std::lock_guard<std::mutex> hold(g_lock);
        if (g_slot < 0) return kIOReturnNotOpen;
        closes = g_closes.load();
      }
      while (g_closes.load() == closes) shm::wait(&g_closes, closes, -1);
      return kIOReturnNotOpen;
    }
    default:
      return kIOReturnUnsupported;
  }
}

// ---- shared events' ports ------------------------------------------------------------------------

uint64_t event_port_open() {
  if (g_host.empty()) return 0;
  tell_gone_ports();
  uint64_t name = 0;
  return any_call(gpulink::kEventPort, {}, &name) == 0 ? name : 0;
}

int32_t event_method(uint64_t name, uint32_t selector, const std::vector<uint64_t>& in,
                     std::vector<uint64_t>& out) {
  // reims-vgpu's kRgfxSharedEventMethodExport and kRgfxSharedEventMethodImport: the context,
  // the event's id and its listen queue's in; the device's status out, and the value for an
  // import.
  constexpr uint32_t kExport = 10, kImport = 11;
  if (g_host.empty()) return kIOReturnUnsupported;
  const bool exporting = selector == kExport;
  if ((!exporting && selector != kImport) || in.size() != 3 || out.size() != (exporting ? 1u : 2u))
    return kIOReturnUnsupported;
  {
    // The caller's context is its client's, which it has open.
    std::lock_guard<std::mutex> hold(g_lock);
    if (g_opens == 0) return kIOReturnBadArgument;
  }
  tell_gone_ports();
  std::vector<uint8_t> none;
  return host_method(0, {name, in[0], in[1], in[2]}, std::string(), 0, out, none,
                     exporting ? gpulink::kEventExport : gpulink::kEventImport);
}

void event_port_gone(uint64_t name) {
  if (!g_gone) return;
  shm::Hold hold(g_gone->lock);
  if (g_gone->count < sizeof g_gone->names / sizeof g_gone->names[0]) g_gone->names[g_gone->count++] = name;
}

namespace {
int32_t display_call(gpulink::Op op, std::initializer_list<uint64_t> in, uint64_t* out0 = nullptr) {
  if (g_host.empty()) return kIOReturnUnsupported;
  std::lock_guard<std::mutex> hold(g_display_lock);
  const int pid = getpid();
  if (g_display_pid != pid) {  // a fork's child: the parent's connection is not its own
    const int old = g_display_fd;
    g_display_fd = -1;
    g_display_pid = pid;
    if (old >= 0) close_private_fd(old);
  }
  if (g_display_fd < 0) {
    FdFail fail = FdFail::kNone;
    int err = 0;
    g_display_fd = dial(true, &fail, &err);
    if (g_display_fd < 0 && fail != FdFail::kConnect) log_fd_failure("GPU display link", fail, err);
  }
  if (g_display_fd < 0) return kIOReturnNotReady;
  const int32_t r = plain_call(g_display_fd, op, in, out0);
  if (r == kIOReturnNotReady) {  // no answer, or the port names no event
    const int old = g_display_fd;
    g_display_fd = -1;
    close_private_fd(old);
  }
  return r;
}
}  // namespace

bool event_wait(uint64_t name, uint64_t value, uint32_t timeout_ms) {
  return display_call(gpulink::kEventWait, {name, value, timeout_ms}) == 0;
}

void event_signal(uint64_t name, uint64_t value) { display_call(gpulink::kEventSignal, {name, value}); }

gpulink::SwapResult swap_surface(uint32_t surface, uint64_t since_ns, uint64_t period_ns,
                                 uint64_t wait_name, uint64_t wait_value, uint32_t timeout_ms,
                                 uint64_t signal_name, uint64_t signal_value) {
  uint64_t out = 0;
  const int32_t result = display_call(gpulink::kSwap, {surface, since_ns, period_ns, wait_name,
                                                       wait_value, timeout_ms, signal_name, signal_value}, &out);
  if (result == kIOReturnUnsupported) return gpulink::SwapResult::Separate;
  // A lost reply may follow a completed present. Do not replay it.
  if (result != 0 || !out) {
    // Recheck the producer before the panel reads the surface.
    event_wait(wait_name, wait_value, timeout_ms);
    return gpulink::SwapResult::Panel;
  }
  return static_cast<gpulink::SwapResult>(out);
}

bool present_surface(uint32_t surface, bool* copied, uint64_t since_ns, uint64_t period_ns) {
  uint64_t out = 0;
  const bool shown = display_call(gpulink::kPresent, {surface, since_ns, period_ns}, &out) == 0;
  if (copied) *copied = shown && out == 1;
  return shown;
}

bool surface_ram(int* fd, uint64_t* size) {
  if (g_host.empty()) return false;
  std::lock_guard<std::mutex> hold(g_ram_lock);
  if (g_ram_fd == -1) {
    FdFail fail = FdFail::kNone;
    int err = 0;
    const int link = dial(true, &fail, &err);
    if (link >= 0) {
      gpulink::Request rq{};
      rq.magic = gpulink::kMagic;
      rq.op = gpulink::kSurfaceRam;
      gpulink::Reply rp{};
      std::vector<uint8_t> bytes;
      int file = -1;
      FdFail recv_fail = FdFail::kNone;
      int recv_err = 0;
      if (exchange(link, rq, nullptr, rp, bytes, &file, &recv_fail, &recv_err)) {
        if (rp.result != 0 || rp.out[0] == 0) {
          if (file >= 0) close_private_fd(file);
          g_ram_fd = -2;
        } else if (file >= 0) {
          g_ram_fd = file;
          g_ram_size = rp.out[0];
        } else if (recv_fail != FdFail::kNone) {
          if (recv_fail == FdFail::kPromote && recv_err == EINVAL) {
            logf("ikernel: could not move surface RAM fd to %d+: %s (errno %d)", fileport::kPrivate,
                 strerror(recv_err), recv_err);
            g_ram_fd = -2;
          } else {
            log_fd_failure("surface RAM", recv_fail, recv_err);
          }
        }
      }
      close_private_fd(link);
    } else if (fail == FdFail::kPromote && err == EINVAL) {
      logf("ikernel: could not move surface RAM host link to %d+: %s (errno %d)", fileport::kPrivate,
           strerror(err), err);
      g_ram_fd = -2;
    } else if (fail != FdFail::kConnect) {
      log_fd_failure("surface RAM host link", fail, err);
    }
  }
  if (g_ram_fd < 0) return false;
  *fd = g_ram_fd;
  *size = g_ram_size;
  return true;
}

bool has_host() { return g_has_host.load(std::memory_order_acquire); }

FdGuard::FdGuard(int fd) : locked_(needs_fd_guard(fd)) {
  if (locked_) g_fd_lock.lock_shared();
}

FdGuard::FdGuard(int fd1, int fd2) : locked_(needs_fd_guard(fd1) || needs_fd_guard(fd2)) {
  if (locked_) g_fd_lock.lock_shared();
}

FdGuard::~FdGuard() {
  if (locked_) g_fd_lock.unlock_shared();
}

bool is_internal_fd(int fd) {
  if (fd < 0 || !has_host()) return false;
  if (fd >= fileport::kPrivate && fd - fileport::kPrivate < kTrackedPrivateFds) {
    const int off = fd - fileport::kPrivate;
    return (g_private_bits[off / 64].load(std::memory_order_acquire) & (1ull << (off % 64))) != 0;
  }
  if (g_overflow_count.load(std::memory_order_acquire) == 0) return false;
  for (const auto& slot : g_private_overflow)
    if (slot.fd.load(std::memory_order_acquire) == fd) return true;
  return false;
}

void surface_lock(uint32_t id, bool read_only) { any_call(gpulink::kSurfaceLock, {id, read_only ? 1u : 0u}); }

bool surface_gone(uint32_t id) { return any_call(gpulink::kSurfaceGone, {id}) == 0; }

}  // namespace idroid::gpu
