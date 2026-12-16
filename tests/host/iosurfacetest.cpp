// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of iosurface::layout (kernel/iosurface.cpp): callers (such as cameracaptured's
// LUT/curve buffers) may size an IOSurface to the end of the last row's elements without
// trailing stride padding ((rows - 1) * stride + row_bytes, or row_bytes for a 1-row surface),
// while omitted sizes still derive full rows * stride and short strides/sizes are refused.
//   scripts/test-host.sh
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "../../kernel/gpu.h"
#include "../../kernel/iosurface.h"
#include "../../kernel/ipc.h"
#include "../../kernel/path.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

namespace idroid {
char g_exe_path[1024] = "iosurfacetest";
uint32_t g_log_mask = 0;
std::atomic<uint32_t> g_task_ref_full_logs{0};
std::atomic<uint32_t> g_surface_table_full_logs{0};
std::atomic<uint32_t> g_tearing_down_logs{0};
std::atomic<uint32_t> g_owner_lookup_failed_logs{0};
std::atomic<uint32_t> g_not_isolated_logs{0};
void logf(const char* fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  if (strstr(buf, "task-ref table full")) g_task_ref_full_logs.fetch_add(1, std::memory_order_relaxed);
  if (strstr(buf, "surface table full")) g_surface_table_full_logs.fetch_add(1, std::memory_order_relaxed);
  if (strstr(buf, "task tearing down")) g_tearing_down_logs.fetch_add(1, std::memory_order_relaxed);
  if (strstr(buf, "owner lookup failed")) g_owner_lookup_failed_logs.fetch_add(1, std::memory_order_relaxed);
  if (strstr(buf, "could not be isolated")) g_not_isolated_logs.fetch_add(1, std::memory_order_relaxed);
  fputs(buf, stderr);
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
static char g_shm_dir[256];  // of this run alone (main)
const char* shm_dir() { return g_shm_dir; }
}  // namespace path
namespace shm {
static std::mutex g_shm_lock_mtx;
void* alloc(size_t n) { return calloc(1, n); }
void Lock::lock() { g_shm_lock_mtx.lock(); }
void Lock::unlock() { g_shm_lock_mtx.unlock(); }
}  // namespace shm
namespace vm {
std::mutex g_vm_lock;
std::vector<std::pair<uint64_t, uint64_t>> g_live_maps;
std::atomic<bool> g_fail_alloc{false};
std::atomic<uint32_t> g_releases{0};
uint64_t allocate(uint64_t len, uint64_t, uint64_t) {
  if (g_fail_alloc.load(std::memory_order_acquire)) return 0;
  void* p = mmap(nullptr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return 0;
  const uint64_t addr = reinterpret_cast<uint64_t>(p);
  std::lock_guard<std::mutex> hold(g_vm_lock);
  g_live_maps.emplace_back(addr, len);
  return addr;
}
void release(uint64_t addr, uint64_t len) {
  g_releases.fetch_add(1, std::memory_order_relaxed);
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
uint32_t g_next_port = 0;
std::atomic<int> g_cur_task{-1};
std::atomic<int32_t> g_cur_pid{0};
std::atomic<uint32_t> g_pid_lookups{0};
int current_task() { return g_cur_task.load(std::memory_order_acquire); }
int32_t pid_of_task(int t) {
  g_pid_lookups.fetch_add(1, std::memory_order_relaxed);
  return t == g_cur_task.load(std::memory_order_acquire)
             ? g_cur_pid.load(std::memory_order_acquire)
             : -1;
}
mig::Kobj kobject_of(uint32_t, uint64_t*) { return mig::Kobj::kNone; }
uint32_t kobject_port(mig::Kobj, uint64_t) { return g_next_port; }
}  // namespace ipc
namespace gpu {
// The GPU host's alignment of linear images' rows, as the device info gives it (64: none).
uint32_t g_rows = 64;
int g_ram_fd = -1;
uint64_t g_ram_size = 0;
std::atomic<uint32_t> g_surface_gone_calls{0};
std::atomic<bool> g_surface_gone_ret{true};
uint32_t surface_row_alignment() { return g_rows; }
bool surface_ram(int* fd, uint64_t* size) {
  if (g_ram_fd < 0) return false;
  *fd = g_ram_fd;
  *size = g_ram_size;
  return true;
}
bool surface_gone(uint32_t) {
  g_surface_gone_calls.fetch_add(1, std::memory_order_relaxed);
  return g_surface_gone_ret.load(std::memory_order_acquire);
}
void surface_lock(uint32_t, bool) {}
}  // namespace gpu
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

int main() {
  // 514x514 RGBA with 32-byte aligned stride (2080) and tight last-row alloc_size (513*2080 + 514*4).
  {
    iosurface::Props p{};
    p.width = 514;
    p.height = 514;
    p.pixel_format = 0x52474241;  // 'RGBA'
    p.bytes_per_row = 2080;
    p.alloc_size = 0x105028;
    check(iosurface::layout(p), "514x514 RGBA tight last row accepted");
    check(p.bytes_per_element == 4 && p.bytes_per_row == 2080, "514x514 RGBA keeps bpe/bpr");
    check(p.alloc_size == vm::round_up(0x105028), "514x514 RGBA page-rounded alloc_size");
  }
  {
    iosurface::Props p{};
    p.width = 514;
    p.height = 514;
    p.pixel_format = 0x52474241;
    p.bytes_per_row = 2080;
    p.alloc_size = 0x105027;  // 1 byte short of last row
    check(!iosurface::layout(p), "514x514 RGBA 1 byte short refused");
  }

  // 360x1 A008 with omitted stride (derived 384) and exact single-row alloc_size 0x168 (360).
  {
    iosurface::Props p{};
    p.width = 360;
    p.height = 1;
    p.pixel_format = 0x41303038;  // 'A008'
    p.alloc_size = 0x168;
    check(iosurface::layout(p), "360x1 A008 tight single row accepted");
    check(p.bytes_per_element == 1 && p.bytes_per_row == 384, "360x1 A008 derives bpe=1 bpr=384");
    check(p.alloc_size == vm::kPage, "360x1 A008 rounds alloc_size to page");
  }
  {
    iosurface::Props p{};
    p.width = 360;
    p.height = 1;
    p.pixel_format = 0x41303038;
    p.alloc_size = 0x167;  // 1 byte short
    check(!iosurface::layout(p), "360x1 A008 1 byte short refused");
  }

  // Explicit stride narrower than a row's elements must be refused.
  {
    iosurface::Props p{};
    p.width = 514;
    p.height = 514;
    p.pixel_format = 0x52474241;
    p.bytes_per_row = 2052;  // < 514 * 4 = 2056
    p.alloc_size = 0x200000;
    check(!iosurface::layout(p), "stride narrower than row_bytes refused");
  }

  // Omitted alloc_size still derives full rows * stride (including tiled elements).
  {
    iosurface::Props p{};
    p.width = 35;
    p.height = 33;
    p.plane_count = 1;
    p.planes[0] = {35, 33, 0, 0, 0, 2048, 16, 16};
    check(iosurface::layout(p), "tiled plane derives full extent");
    check(p.planes[0].bytes_per_row == 3 * 2048 && p.planes[0].size == 3 * 3 * 2048,
          "tiled plane stride and size");
    check(p.alloc_size == vm::round_up(3 * 3 * 2048), "tiled plane alloc_size");
  }

  // Multi-plane surface with tight last-row plane sizes keeps explicit offsets.
  {
    iosurface::Props p{};
    p.width = 100;
    p.height = 2;
    p.plane_count = 2;
    p.planes[0] = {100, 2, 0, 128, 128 + 100, 1, 1, 1};
    p.planes[1] = {50, 1, 256, 128, 100, 2, 1, 1};
    p.alloc_size = 256 + 100;
    check(iosurface::layout(p), "multi-plane tight last rows accepted");
    check(p.alloc_size == vm::kPage, "multi-plane alloc_size rounded to page");
  }

  // Raw 1D alloc_size-only surface (0x0 dimensions).
  {
    iosurface::Props p{};
    p.alloc_size = 4096;
    check(iosurface::layout(p), "0x0 alloc_size-only surface accepted");
    check(p.alloc_size == vm::kPage, "0x0 alloc_size rounded to page");
  }

  // Overflow in row_bytes or rows * stride must be refused.
  {
    iosurface::Props p{};
    p.width = std::numeric_limits<uint64_t>::max();
    p.height = 2;
    p.bytes_per_element = 4;
    check(!iosurface::layout(p), "overflowing width * bpe refused");
  }
  {
    iosurface::Props p{};
    p.width = 16;
    p.height = std::numeric_limits<uint64_t>::max();
    p.bytes_per_element = 4;
    p.bytes_per_row = 64;
    check(!iosurface::layout(p), "overflowing rows * stride refused");
  }

  // A tight size whose last row ends on a page boundary is backed to the end of that row's
  // padding: the GPU's copy of the surface moves whole rows at their stride.
  {
    iosurface::Props p{};
    p.width = 128;
    p.height = 43;
    p.pixel_format = 0x42475241;  // 'BGRA'
    p.bytes_per_row = 768;
    p.alloc_size = 32768;  // 42 * 768 + 128 * 4: two pages exactly
    check(iosurface::layout(p), "128x43 BGRA tight to a page boundary accepted");
    check(p.alloc_size >= 43 * 768 && p.alloc_size == vm::round_up(43 * 768),
          "128x43 BGRA backed to full rows");
  }
  {
    iosurface::Props p{};
    p.plane_count = 1;
    p.planes[0] = {128, 43, 0, 768, 32768, 4, 1, 1};
    p.alloc_size = 32768;
    check(iosurface::layout(p) && p.alloc_size == vm::round_up(43 * 768),
          "tight plane to a page boundary backed to full rows");
  }

  // A format whose element size is a guess keeps the creator's stride, held to full rows.
  {
    iosurface::Props p{};
    p.width = 640;
    p.height = 2;
    p.pixel_format = 0x00000018;  // 24-bit RGB: 3 bytes an element, not the guessed 4
    p.bytes_per_row = 1920;
    p.alloc_size = 3840;
    check(iosurface::layout(p) && p.bytes_per_row == 1920, "640x2 24RGB keeps its 1920-byte stride");
  }
  {
    iosurface::Props p{};
    p.width = 640;
    p.height = 2;
    p.pixel_format = 0x00000018;
    p.bytes_per_row = 1920;
    p.alloc_size = 3839;
    check(!iosurface::layout(p), "640x2 24RGB short of full rows refused");
  }
  // A GPU host whose linear images take rows of 256 bytes in place (Turnip, RADV): the rows and
  // plane offsets IOSurface works out are multiples of 256, as the bundle's placeInPlace needs.
  gpu::g_rows = 256;
  {
    iosurface::Props p{};
    p.width = 1179;  // a phone's full width: 4716 bytes of BGRA a row
    p.height = 10;
    p.pixel_format = 0x42475241;  // 'BGRA'
    check(iosurface::layout(p), "1179x10 BGRA at 256");
    check(p.bytes_per_row == 4864 && p.alloc_size == vm::round_up(4864 * 10),
          "1179x10 BGRA rows aligned to 256");
  }
  {
    iosurface::Props p{};
    p.width = 100;
    p.height = 3;
    p.pixel_format = 0x34323076;  // '420v'
    check(iosurface::layout(p), "100x3 420v at 256");
    check(p.planes[0].bytes_per_row == 256 && p.planes[1].bytes_per_row == 256 &&
              p.planes[1].offset == 768,
          "420v rows and second plane's offset aligned to 256");
  }
  {
    // A creator's own stride is kept, aligned or not.
    iosurface::Props p{};
    p.width = 514;
    p.height = 514;
    p.pixel_format = 0x52474241;
    p.bytes_per_row = 2080;
    p.alloc_size = 0x105028;
    check(iosurface::layout(p) && p.bytes_per_row == 2080, "explicit stride kept at 256");
  }
  {
    // A single row sized to its elements still fits a wider derived stride.
    iosurface::Props p{};
    p.width = 360;
    p.height = 1;
    p.pixel_format = 0x41303038;  // 'A008'
    p.alloc_size = 0x168;
    check(iosurface::layout(p) && p.bytes_per_row == 512, "360x1 A008 derives bpr=512 at 256");
  }
  // A layout that fits at 64 bytes but not at the host's wider rows keeps its 64-byte layout
  // (the surface is then a copy for the GPU), never refused and never overlapping.
  {
    // A first plane with its stride left out before a second plane at an offset the creator gave:
    // 256-byte rows would run the first plane's second row into the second plane.
    iosurface::Props p{};
    p.plane_count = 2;
    p.planes[0] = {128, 2, 0, 0, 0, 1, 1, 1};
    p.planes[1] = {64, 1, 256, 0, 0, 1, 1, 1};
    check(iosurface::layout(p), "explicit second plane offset at 256");
    check(p.planes[0].bytes_per_row == 128 && p.planes[0].size == 256 && p.planes[1].offset == 256,
          "first plane keeps 64-byte rows before an explicit offset");
  }
  {
    // Two rows sized to the last row's elements at 64-byte rows: 128 + 100.
    iosurface::Props p{};
    p.width = 100;
    p.height = 2;
    p.pixel_format = 0x41303038;  // 'A008'
    p.alloc_size = 228;
    check(iosurface::layout(p) && p.bytes_per_row == 128, "100x2 A008 of 228 bytes keeps 64-byte rows");
  }
  {
    // A whole surface's size the creator gave for two planes at 64-byte rows.
    iosurface::Props p{};
    p.plane_count = 2;
    p.planes[0] = {100, 2, 0, 0, 0, 1, 1, 1};
    p.planes[1] = {50, 1, 0, 0, 0, 2, 1, 1};
    p.alloc_size = 384;  // 2 * 128, then 128
    check(iosurface::layout(p) && p.planes[0].bytes_per_row == 128 && p.planes[1].offset == 256,
          "two planes in 384 bytes keep 64-byte rows");
  }
  {
    // A single row sized to its elements fits 256-byte rows: no fallback needed.
    iosurface::Props p{};
    p.width = 128;
    p.height = 1;
    p.pixel_format = 0x41303038;
    p.alloc_size = 128;
    check(iosurface::layout(p) && p.bytes_per_row == 256, "128x1 A008 of 128 bytes at 256");
  }
  gpu::g_rows = 64;

  // Lossless-compression formats arrive from the guest with 16x16 compressed-tile plane
  // geometry and a compressed size estimate; they are served as their linear equivalents
  // with linear strides/element sizes (#949, #1045).
  {
    iosurface::Props p{};
    p.width = 1088;
    p.height = 1984;
    p.pixel_format = 0x26424741;  // '&BGA'
    p.plane_count = 1;
    p.planes[0] = {1088, 1984, 0, 0, 0x85cf40, 1024, 16, 16};
    p.alloc_size = 0x85cf40;
    check(iosurface::layout(p) && p.pixel_format == 0x42475241 && p.plane_count == 0 &&
              p.bytes_per_element == 4 && p.element_width == 1 && p.element_height == 1 &&
              p.bytes_per_row == 1088 * 4,
          "&BGA strips 16x16 tile geometry and serves linear BGRA");
  }
  {
    iosurface::Props p{};
    p.width = 576;
    p.height = 2048;
    p.pixel_format = 0x26526841;  // '&RhA'
    p.plane_count = 1;
    p.planes[0] = {576, 2048, 0, 0, 0x910040, 2048, 16, 16};
    p.alloc_size = 0x910040;
    check(iosurface::layout(p) && p.pixel_format == 0x52476841 && p.plane_count == 0 &&
              p.bytes_per_element == 8 && p.element_width == 1 && p.element_height == 1 &&
              p.bytes_per_row == 576 * 8,
          "&RhA strips 16x16 tile geometry and serves linear RGhA");
  }
  {
    iosurface::Props p{};
    p.width = 1536;
    p.height = 1536;
    p.pixel_format = 0x26773372;  // '&w3r'
    p.plane_count = 1;
    p.planes[0] = {1536, 1536, 0, 98304, 9584640, 1024, 16, 16};
    p.alloc_size = 9584640;
    check(iosurface::layout(p) && p.pixel_format == 0x77333072 && p.plane_count == 0 &&
              p.bytes_per_element == 4 && p.element_width == 1 && p.element_height == 1 &&
              p.bytes_per_row == 1536 * 4,
          "&w3r strips 16x16 tile geometry (98304 -> 6144 bpr) and serves linear w30r");
  }
  {
    // The reported #1045 request (1488x2266, alloc estimate 0xd25d28): linear stride
    // pads 5952 -> 6144 at 256-byte host alignment.
    iosurface::Props p{};
    p.width = 1488;
    p.height = 2266;
    p.pixel_format = 0x26773372;  // '&w3r'
    p.plane_count = 1;
    p.planes[0] = {1488, 2266, 0, 95232, 0xd25d28, 1024, 16, 16};
    p.alloc_size = 0xd25d28;
    check(iosurface::layout(p) && p.pixel_format == 0x77333072 && p.bytes_per_row == 5952 &&
              p.alloc_size == vm::round_up(5952ull * 2266),
          "&w3r 1488x2266 derives 5952 bpr at 64-byte alignment");
    gpu::g_rows = 256;
    iosurface::Props q{};
    q.width = 1488;
    q.height = 2266;
    q.pixel_format = 0x26773372;  // '&w3r'
    q.plane_count = 1;
    q.planes[0] = {1488, 2266, 0, 95232, 0xd25d28, 1024, 16, 16};
    q.alloc_size = 0xd25d28;
    check(iosurface::layout(q) && q.pixel_format == 0x77333072 && q.bytes_per_row == 6144 &&
              q.alloc_size == vm::round_up(6144ull * 2266),
          "&w3r 1488x2266 derives 6144 bpr at 256-byte alignment");
    gpu::g_rows = 64;
  }
  {
    // '&b38' as WebKit's GPU process asks for it on device: two planes in
    // compressed 16x16 tiles (1024/256 bytes per element), the whole alloc the
    // compressed estimate.
    iosurface::Props p{};
    p.width = 1170;
    p.height = 2097;
    p.pixel_format = 0x26623338;  // '&b38'
    p.plane_count = 2;
    p.planes[0] = {1170, 2097, 0, 0, 10264576, 1024, 16, 16};
    p.planes[1] = {1170, 2097, 10264576, 0, 2762752, 256, 16, 16};
    p.alloc_size = 0xc6e608;
    check(iosurface::layout(p) && p.pixel_format == 0x62336138 && p.plane_count == 2 &&
              p.planes[0].bytes_per_element == 4 && p.planes[1].bytes_per_element == 1 &&
              p.planes[0].element_width == 1 && p.planes[1].element_width == 1 &&
              p.planes[0].bytes_per_row == 4736 && p.planes[1].bytes_per_row == 1216 &&
              p.alloc_size == vm::round_up(4736ull * 2097 + 1216ull * 2097),
          "&b38 strips 16x16 tile geometry and serves linear two-plane b3a8");
  }
  {
    // '&20h' as PhotosPosterProvider asks for it (#2131): one plane in 16x16
    // compressed tiles of 1024 bytes (4 a pixel), the whole alloc the compressed
    // estimate. Its linear equivalent is 2C0h, two 16-bit half components.
    iosurface::Props p{};
    p.width = 1024;
    p.height = 1536;
    p.pixel_format = 0x26323068;  // '&20h'
    p.plane_count = 1;
    p.planes[0] = {1024, 1536, 0, 0, 0x610900, 1024, 16, 16};
    p.alloc_size = 0x610900;
    check(iosurface::layout(p) && p.pixel_format == 0x32433068 && p.plane_count == 0 &&
              p.bytes_per_element == 4 && p.element_width == 1 && p.element_height == 1 &&
              p.bytes_per_row == 1024 * 4,
          "&20h strips 16x16 tile geometry and serves linear 2C0h");
  }
  {
    // Unmapped '&8v0' with an alloc too small for generic layout: method() must answer
    // Unsupported (the retry-as-linear signal), not BadArgument from layout.
    iosurface::Props p{};
    p.width = 1170;
    p.height = 2097;
    p.pixel_format = 0x26387630;  // '&8v0'
    p.plane_count = 2;
    p.planes[0] = {1170, 2097, 0, 0, 0, 1024, 16, 16};
    p.planes[1] = {585, 1049, 0, 0, 0, 512, 16, 16};
    p.alloc_size = 1;
    std::vector<uint64_t> out;
    std::vector<uint8_t> struct_out;
    check(iosurface::method(0, {}, "", &p, out, struct_out) == static_cast<int32_t>(0xe00002c7),
          "unmapped &8v0 answers Unsupported before layout");
  }

  // Extended-border 4K 10-bit 'x420' surface (VideoToolbox HEVC Main 10 pattern):
  // IOSurfacePlaneBase is the backing start (including top/left extended pixels) while
  // IOSurfacePlaneOffset points to visible pixel (0, 0) and IOSurfacePlaneSize covers the
  // full extended plane starting at base.
  {
    iosurface::Props p{};
    p.width = 3840;
    p.height = 2160;
    p.pixel_format = 0x78343230;  // 'x420'
    p.bytes_per_row = 12612;
    p.bytes_per_element = 1;
    p.alloc_size = 0x19fae00;
    p.plane_count = 2;
    p.planes[0] = {3840, 2160, 0x7c280, 7936, 0x1151000, 2, 1, 1, 0x200, true};
    p.planes[1] = {1920, 1080, 0x118f280, 7936, 0x8a8800, 4, 1, 1, 0x1151200, true};
    gpu::g_rows = 256;
    check(iosurface::layout(p), "4K x420 with extended borders and IOSurfacePlaneBase accepted");
    check(p.planes[0].base == 0x200 && p.planes[0].offset == 0x7c280 &&
              p.planes[1].base == 0x1151200 && p.planes[1].offset == 0x118f280,
          "4K x420 keeps plane bases and visible offsets");
    gpu::g_rows = 64;
  }
  {
    // Plane base after plane offset must be refused.
    iosurface::Props p{};
    p.plane_count = 1;
    p.planes[0] = {64, 64, 0x100, 128, 0x4000, 2, 1, 1, 0x200, true};
    p.alloc_size = 0x8000;
    check(!iosurface::layout(p), "plane base > plane offset refused");
  }
  {
    // Plane size too small for (offset - base) + visible rows must be refused.
    iosurface::Props p{};
    p.plane_count = 1;
    p.planes[0] = {64, 4, 0x200, 128, 0x100 + 3 * 128 + 127, 2, 1, 1, 0x100, true};
    p.alloc_size = 0x4000;
    check(!iosurface::layout(p), "plane size short of lead + visible rows refused");
  }
  {
    // Plane base == 0 with non-zero offset (border starting at byte 0).
    iosurface::Props p{};
    p.plane_count = 1;
    p.planes[0] = {64, 4, 0x100, 128, 0x100 + 4 * 128, 2, 1, 1, 0, true};
    p.alloc_size = 0x100 + 4 * 128;
    check(iosurface::layout(p), "plane base=0 with non-zero offset accepted");
  }
  {
    // Single-plane surface with extended pixels (non-zero IOSurfaceOffset).
    iosurface::Props p{};
    p.width = 640;
    p.height = 360;
    p.pixel_format = 0x42475241;  // 'BGRA'
    p.bytes_per_row = 3072;
    p.bytes_per_element = 4;
    p.offset = 0x30100;
    p.alloc_size = 0x16e040;
    check(iosurface::layout(p) && p.offset == 0x30100, "single-plane BGRA with IOSurfaceOffset accepted");
  }
  {
    // Single-plane surface with IOSurfaceOffset exceeding alloc_size must be refused.
    iosurface::Props p{};
    p.width = 640;
    p.height = 360;
    p.pixel_format = 0x42475241;
    p.bytes_per_row = 3072;
    p.bytes_per_element = 4;
    p.offset = 0x30100;
    p.alloc_size = 0x30100 + 359 * 3072 + 640 * 4 - 1;
    check(!iosurface::layout(p), "single-plane BGRA short of offset + visible rows refused");
  }
  {
    // Second plane with explicit IOSurfacePlaneBase == 0 aliasing plane 0 must be refused
    // under both default (64B) and wider host (256B) alignment.
    for (uint64_t align : {64ull, 256ull}) {
      iosurface::Props p{};
      p.plane_count = 2;
      p.planes[0] = {16, 4, 0, 64, 256, 1, 1, 1, 0, true};
      p.planes[1] = {16, 4, 0, 64, 256, 1, 1, 1, 0, true};
      p.alloc_size = 512;
      gpu::g_rows = align;
      check(!iosurface::layout(p), "explicit zero base on second plane aliasing plane 0 refused");
    }
    gpu::g_rows = 64;
  }
  {
    // Planar surfaces ignore top-level IOSurfaceOffset so reply() never publishes an
    // unchecked out-of-bounds offset.
    iosurface::Props p{};
    p.width = 64;
    p.height = 64;
    p.pixel_format = 0x78343230;  // 'x420'
    p.offset = 0xdead0000;
    p.plane_count = 2;
    p.planes[0] = {64, 64, 0, 128, 64 * 128, 2, 1, 1, 0, false};
    p.planes[1] = {32, 32, 64 * 128, 128, 32 * 128, 4, 1, 1, 0, false};
    check(iosurface::layout(p) && p.offset == 0,
          "planar surface clears unchecked top-level IOSurfaceOffset");
  }

  {
    // Bulk attachments: only the fields of the mask change, and together they are all there is.
    uint8_t at[iosurface::kBulkAttachments], from[sizeof at];
    auto differ = [&](uint64_t have, uint64_t changed) {
      memset(at, 0xaa, sizeof at);
      memset(from, 0x55, sizeof from);
      iosurface::set_bulk_attachments(at, from, have, changed);
      std::string which;
      for (size_t i = 0; i < sizeof at; ++i)
        if (at[i] == 0x55) which += std::to_string(i) + " ";
      return which;
    };
    check(differ(sizeof at, 0x4000) == "100 ", "0x4000 sets the byte that says how alpha is meant, alone");
    check(differ(sizeof at, 0x2) == "32 33 34 35 36 37 38 39 40 41 42 43 44 45 46 47 ", "0x2 sets 16 bytes at 32");
    check(differ(sizeof at, 0).empty(), "no field changed: none is set");
    check(differ(100, 0x4000).empty(), "a field past what the caller has is left");
    check(differ(sizeof at, ~0ull << 22).empty(), "bits that stand for no field set none");
    differ(sizeof at, 0x3fffff);
    int left = 0;
    for (uint8_t b : at) left += b != 0x55;
    check(left == 1 && at[103] == 0xaa, "all of them: every byte but the padding at 103");
  }

  {
    // The same on a surface: a client sets some (method 27), takes one away (trap 9) and sets
    // another, which does not bring the first one back.
    const char* base = getenv("TMPDIR");
    if (!base) base = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
    snprintf(path::g_shm_dir, sizeof path::g_shm_dir, "%s/iosurfacetest.%d", base, getpid());
    iosurface::init();
    iosurface::Props p{};
    p.width = p.height = 16;
    p.pixel_format = 0x42475241;  // 'BGRA'
    std::vector<uint64_t> out;
    std::vector<uint8_t> made, none;
    check(iosurface::method(0, {}, "", &p, out, made) == 0 && made.size() >= 0x1c, "a surface to set attachments of");
    uint64_t state = 0;
    uint32_t id = 0;
    if (made.size() >= 0x1c) {
      memcpy(&state, made.data() + 0x08, 8);
      memcpy(&id, made.data() + 0x18, 4);
    }
    auto set = [&](uint8_t value, uint64_t changed) {
      std::string arg(0xa0, '\0');
      const uint64_t have = iosurface::kBulkAttachments;
      memset(arg.data(), value, have);
      memcpy(arg.data() + 0x88, &have, 8);
      memcpy(arg.data() + 0x90, &changed, 8);
      memcpy(arg.data() + 0x98, &id, 4);
      return iosurface::method(27, {}, arg, nullptr, out, none);
    };
    auto take = [&](uint32_t of, uint64_t which) {
      const uint64_t a[6] = {of, which};
      return static_cast<uint32_t>(iosurface::trap(9, a));
    };
    if (state) {
      const auto* at = reinterpret_cast<const uint8_t*>(state + 0x34);  // where clients read them
      check(set(1, 0x4000 | 0x8) == 0 && at[100] == 1 && at[56] == 1, "attachments set on a surface are in its state page");
      check(take(id, 0x4000) == 0 && at[100] == 0 && at[56] == 1, "one taken away is zero again, the other stays");
      check(set(2, 0x10) == 0 && at[57] == 2 && at[100] == 0, "another one set later does not bring it back");
      check(take(id, 0x3fffff) == 0 && at[56] == 0 && at[57] == 0, "all of them taken away");
      check(take(id + 1, 0x4000) != 0, "there is none to take from a surface that does not exist");

      // Key-value attachments (selectors 9, 10, 11) coexist with bulk attachments (method 27 / trap 9)
      // and clean up ios-<id>-kv when the surface's last reference is dropped.
      auto push_u32 = [](std::string& s, uint32_t w) {
        s.append(reinterpret_cast<const char*>(&w), 4);
      };
      auto push_str_tok = [&](std::string& s, uint32_t type, bool end, const char* text) {
        size_t n = strlen(text) + 1;
        push_u32(s, (end ? 0x80000000u : 0u) | (type << 24) | static_cast<uint32_t>(n));
        s.append(text, n);
        while (s.size() & 3u) s.push_back('\0');
      };
      auto kv_hdr = [&](uint32_t surf_id) {
        std::string s(12, '\0');
        memcpy(s.data(), &surf_id, 4);
        return s;
      };
      auto kv_get = [&](uint32_t surf_id, const char* key, std::vector<uint8_t>& reply) {
        std::string arg = kv_hdr(surf_id);
        arg.append(key, strlen(key) + 1);
        reply.clear();
        return iosurface::method(10, {}, arg, nullptr, out, reply);
      };
      auto kv_remove = [&](uint32_t surf_id, const char* key, std::vector<uint8_t>& reply) {
        std::string arg = kv_hdr(surf_id);
        arg.append(key, strlen(key) + 1);
        reply.clear();
        return iosurface::method(11, {}, arg, nullptr, out, reply);
      };
      auto st_word = [&](uint64_t off) {
        uint32_t w = 0;
        memcpy(&w, reinterpret_cast<const uint8_t*>(state + off), 4);
        return w;
      };

      // Single-key set_value ([value, key]) and bulk attachment coexist cleanly.
      check(set(3, 0x4000) == 0 && at[100] == 3, "bulk attachment still active before KV writes");
      std::string set1 = kv_hdr(id);
      push_u32(set1, 0x000000d3u);
      push_u32(set1, 0x80000000u | (2u << 24) | 2u);
      push_str_tok(set1, 9, false, "Val1");
      push_str_tok(set1, 8, true, "Key1");
      std::vector<uint8_t> reply;
      check(iosurface::method(9, {}, set1, nullptr, out, reply) == 0 && reply.size() == 4,
            "selector 9 sets single KV attachment");
      uint32_t seed1 = 0;
      if (reply.size() == 4) memcpy(&seed1, reply.data(), 4);
      check(seed1 != 0 && st_word(0x20) == seed1 && st_word(0x28) > 0 && at[100] == 3,
            "KV set updates kStAttachSeed/kStAttachSize without disturbing kStBulk");
      check(kv_get(id, "Key1", reply) == 0 && reply.size() > 16, "selector 10 retrieves stored key");
      uint32_t got_seed = 0, got_magic = 0;
      if (reply.size() >= 16) {
        memcpy(&got_seed, reply.data(), 4);
        memcpy(&got_magic, reply.data() + 12, 4);
      }
      check(got_seed == seed1 && got_magic == 0x000000d3u &&
                std::string(reinterpret_cast<const char*>(reply.data() + 12), reply.size() - 12).find("Val1") !=
                    std::string::npos,
            "selector 10 reply carries matching seed and OSSerializeBinary value");
      check(kv_get(id, "Missing", reply) == 0 && reply.empty(), "selector 10 returns empty for missing key");

      // Dict set_value with shared kOSSerializeObject (type 12) reference survives removing first key.
      std::string set_dict = kv_hdr(id);
      push_u32(set_dict, 0x000000d3u);
      push_u32(set_dict, 0x80000000u | (1u << 24) | 2u);  // objs[0]: dict
      push_str_tok(set_dict, 8, false, "SharedA");         // objs[1]
      push_str_tok(set_dict, 9, false, "SharedVal");       // objs[2]
      push_str_tok(set_dict, 8, false, "SharedB");         // objs[3]
      push_u32(set_dict, 0x80000000u | (12u << 24) | 2u);  // ref -> objs[2]
      reply.clear();
      check(iosurface::method(9, {}, set_dict, nullptr, out, reply) == 0 && reply.size() == 4,
            "selector 9 accepts dict with kOSSerializeObject ref");
      check(kv_remove(id, "SharedA", reply) == 0 && reply.size() == 4, "selector 11 removes SharedA");
      check(kv_get(id, "SharedA", reply) == 0 && reply.empty(), "removed SharedA is absent");
      check(kv_get(id, "SharedB", reply) == 0 && reply.size() > 16 &&
                std::string(reinterpret_cast<const char*>(reply.data() + 12), reply.size() - 12).find("SharedVal") !=
                    std::string::npos,
            "SharedB stays intact after removing SharedA");
      check(kv_get(id, "", reply) == 0 && reply.size() > 20, "selector 10 empty key returns all attachments dict");
      check(kv_remove(id, "", reply) == 0 && st_word(0x28) == 0, "selector 11 empty key clears all and zeros size");
      // Leave one key present before trap(5) so rmdir(g_shm_dir) verifies drop_global unlinks ios-<id>-kv.
      check(iosurface::method(9, {}, set1, nullptr, out, reply) == 0 && at[100] == 3,
            "KV re-set before release leaves bulk attachment intact");
      check(take(id, 0x4000) == 0 && at[100] == 0 && st_word(0x28) > 0,
            "trap 9 clears bulk attachment without clearing KV store");

      const uint64_t a[6] = {id};
      iosurface::trap(5, a);  // its last reference, and its files (ios-<id> and ios-<id>-kv)
    }

    // method(35) failing to allocate a port must not leak a global surface reference.
    {
      iosurface::Props p{};
      p.width = p.height = 16;
      p.pixel_format = 0x42475241;
      std::vector<uint64_t> out(1, 0);
      std::vector<uint8_t> made, looked;
      check(iosurface::method(0, {}, "", &p, out, made) == 0 && made.size() >= 0x1c,
            "create surface for port-failure check");
      if (made.size() >= 0x1c) {
        uint32_t pid = 0;
        memcpy(&pid, made.data() + 0x18, 4);
        ipc::g_next_port = 0;
        check(iosurface::method(35, {pid}, "", nullptr, out, looked) == static_cast<int32_t>(0xe00002bd),
              "method 35 returns kIOReturnNoMemory when kobject_port fails");
        const uint64_t rel[6] = {pid};
        check(iosurface::trap(5, rel) == 0, "trap 5 releases sole remaining reference");
        check(iosurface::method(4, {pid}, "", nullptr, out, looked) == static_cast<int32_t>(0xe00002f0),
              "surface is gone after failed port creation and single trap 5");
      }
    }

    // Concurrent trap 5 on the last local reference must drop the global ref at most once.
    {
      bool conc_ok = true;
      for (int round = 0; round < 200 && conc_ok; ++round) {
        iosurface::Props p{};
        p.width = p.height = 16;
        p.pixel_format = 0x42475241;
        std::vector<uint64_t> out(1, 0);
        std::vector<uint8_t> made, looked;
        if (iosurface::method(0, {}, "", &p, out, made) != 0 || made.size() < 0x1c) {
          conc_ok = false;
          break;
        }
        uint32_t cid = 0;
        memcpy(&cid, made.data() + 0x18, 4);
        ipc::g_next_port = 7;
        if (iosurface::method(35, {cid}, "", nullptr, out, looked) != 0 || out[0] != 7) {
          conc_ok = false;
          break;
        }
        ipc::g_next_port = 0;

        pthread_barrier_t bar;
        pthread_barrier_init(&bar, nullptr, 2);
        struct Arg {
          pthread_barrier_t* bar;
          uint32_t id;
          uint64_t rc;
        } a0{&bar, cid, 0}, a1{&bar, cid, 0};
        auto fn = +[](void* vp) -> void* {
          auto* a = static_cast<Arg*>(vp);
          const uint64_t tp[6] = {a->id};
          pthread_barrier_wait(a->bar);
          a->rc = iosurface::trap(5, tp);
          return nullptr;
        };
        pthread_t t0, t1;
        pthread_create(&t0, nullptr, fn, &a0);
        pthread_create(&t1, nullptr, fn, &a1);
        pthread_join(t0, nullptr);
        pthread_join(t1, nullptr);
        pthread_barrier_destroy(&bar);

        constexpr uint64_t kNotFound = 0xe00002f0u;
        const bool one_ok = (a0.rc == 0 && a1.rc == kNotFound) || (a1.rc == 0 && a0.rc == kNotFound);
        if (!one_ok || iosurface::method(4, {cid}, "", nullptr, out, looked) != 0) conc_ok = false;
        const uint64_t rel[6] = {cid};
        if (iosurface::trap(5, rel) != 0) conc_ok = false;
        iosurface::port_gone(cid);
        if (iosurface::method(4, {cid}, "", nullptr, out, looked) != static_cast<int32_t>(0xe00002f0))
          conc_ok = false;
      }
      check(conc_ok, "concurrent trap 5 never double-drops global surface reference");
    }

    // Concurrent trap 1 use-count decrements must saturate at zero without underflow.
    {
      iosurface::Props p{};
      p.width = p.height = 16;
      p.pixel_format = 0x42475241;
      std::vector<uint64_t> out;
      std::vector<uint8_t> made;
      check(iosurface::method(0, {}, "", &p, out, made) == 0 && made.size() >= 0x1c,
            "create surface for trap 1 underflow check");
      if (made.size() >= 0x1c) {
        uint64_t st = 0;
        uint32_t uid = 0;
        memcpy(&st, made.data() + 0x08, 8);
        memcpy(&uid, made.data() + 0x18, 4);
        if (st) {
          auto* use_count = reinterpret_cast<std::atomic<uint64_t>*>(st + 0x18);
          const uint64_t tp[6] = {uid};
          check(iosurface::trap(1, tp) == 0 && use_count->load() == 0,
                "trap 1 at zero use count remains zero");
          bool u_ok = true;
          for (int round = 0; round < 500 && u_ok; ++round) {
            if (iosurface::trap(0, tp) != 0 || use_count->load() != 1) {
              u_ok = false;
              break;
            }
            pthread_barrier_t bar;
            pthread_barrier_init(&bar, nullptr, 2);
            struct Arg {
              pthread_barrier_t* bar;
              uint32_t id;
            } a0{&bar, uid}, a1{&bar, uid};
            auto fn = +[](void* vp) -> void* {
              auto* a = static_cast<Arg*>(vp);
              const uint64_t p0[6] = {a->id};
              pthread_barrier_wait(a->bar);
              iosurface::trap(1, p0);
              return nullptr;
            };
            pthread_t t0, t1;
            pthread_create(&t0, nullptr, fn, &a0);
            pthread_create(&t1, nullptr, fn, &a1);
            pthread_join(t0, nullptr);
            pthread_join(t1, nullptr);
            pthread_barrier_destroy(&bar);
            if (use_count->load() != 0) u_ok = false;
          }
          check(u_ok, "concurrent trap 1 decrements saturate at zero without underflow");
          iosurface::trap(5, tp);
        }
      }
    }
    // Dead-task cleanup (task_gone), teardown isolation, Mach port survival, hold/unhold,
    // rollback, fork/exec lifecycle, full-table fallback, and concurrency stress.
    {
      constexpr int32_t kNoMem = static_cast<int32_t>(0xe00002bd);
      constexpr int32_t kNotFound = static_cast<int32_t>(0xe00002f0);
      auto set_task = [](int t, int32_t pid) {
        ipc::g_cur_task.store(t, std::memory_order_release);
        ipc::g_cur_pid.store(pid, std::memory_order_release);
      };
      auto make_one = [](uint32_t* id_out, uint64_t* state_out = nullptr,
                         uint64_t* pixels_out = nullptr) -> bool {
        iosurface::Props p{};
        p.width = p.height = 16;
        p.pixel_format = 0x42475241;
        std::vector<uint64_t> out;
        std::vector<uint8_t> made;
        if (iosurface::method(0, {}, "", &p, out, made) != 0 || made.size() < 0x1c) return false;
        memcpy(id_out, made.data() + 0x18, 4);
        if (state_out) memcpy(state_out, made.data() + 0x08, 8);
        if (pixels_out) memcpy(pixels_out, made.data() + 0x00, 8);
        return true;
      };
      auto open_ram = [](const char* name, uint64_t bytes, char* path_out, size_t cap) -> int {
        mkdir(path::g_shm_dir, 0777);
        snprintf(path_out, cap, "%s/%s", path::g_shm_dir, name);
        int fd = open(path_out, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0 || ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
          if (fd >= 0) close(fd);
          return -1;
        }
        gpu::g_ram_fd = fd;
        gpu::g_ram_size = bytes;
        return fd;
      };
      auto close_ram = [](int& fd, const char* path_in) {
        gpu::g_ram_fd = -1;
        gpu::g_ram_size = 0;
        if (fd >= 0) {
          close(fd);
          fd = -1;
        }
        if (path_in && *path_in) unlink(path_in);
      };

      std::vector<uint64_t> out;
      std::vector<uint8_t> looked;

      // (a) task_gone() with uninitialized g_owner / pid_of_task(t) == -1 and slot-reuse PID mismatch.
      {
        set_task(1, 1001);
        iosurface::reset_after_fork();
        uint32_t s_priv = 0, s_shared = 0;
        check(make_one(&s_priv) && make_one(&s_shared), "task 1 creates private and shared surfaces");

        set_task(2, 1002);
        iosurface::reset_after_fork();
        vm::release_all_stub_maps();
        check(iosurface::method(4, {s_shared}, "", nullptr, out, looked) == 0, "task 2 looks up shared surface");

        // A stale task_gone with the wrong pid must not drop task 1's refs.
        iosurface::task_gone(1, 9999);
        check(iosurface::method(4, {s_priv}, "", nullptr, out, looked) == 0,
              "task_gone with mismatched pid spares live task's surface");
        const uint64_t rel_tmp[6] = {s_priv};
        check(iosurface::trap(5, rel_tmp) == 0, "drop temporary lookup ref on s_priv");

        // Clear g_owner (uninitialized) and simulate a dead IPC task slot (pid_of_task == -1).
        set_task(-1, 0);
        iosurface::reset_after_fork();
        vm::release_all_stub_maps();
        set_task(1, -1);

        // Dead task (task >= 0, pid <= 0) must be rejected, never silently treated as untracked.
        const uint32_t owner_fail_before = g_owner_lookup_failed_logs.load(std::memory_order_relaxed);
        const uint32_t td_before_dead = g_tearing_down_logs.load(std::memory_order_relaxed);
        const uint32_t full_before_dead = g_surface_table_full_logs.load(std::memory_order_relaxed);
        uint32_t dead_id = 0;
        check(!make_one(&dead_id), "dead task (pid_of_task == -1) cannot create a surface");
        check(g_owner_lookup_failed_logs.load(std::memory_order_relaxed) == owner_fail_before + 1 &&
                  g_tearing_down_logs.load(std::memory_order_relaxed) == td_before_dead &&
                  g_surface_table_full_logs.load(std::memory_order_relaxed) == full_before_dead,
              "dead task rejection logs 'owner lookup failed' rather than 'task tearing down'");
        check(iosurface::method(4, {s_shared}, "", nullptr, out, looked) == kNoMem,
              "dead task (pid_of_task == -1) cannot look up a surface");
        iosurface::Props dead_lay{};
        void* dead_base = nullptr;
        check(!iosurface::hold(s_shared, &dead_lay, &dead_base),
              "dead task (pid_of_task == -1) cannot hold a surface");

        // task_gone() must never call ipc::pid_of_task(), even with uninitialized g_owner.
        const uint32_t lookups_before = ipc::g_pid_lookups.load(std::memory_order_relaxed);
        iosurface::task_gone(1, 1001);
        check(ipc::g_pid_lookups.load(std::memory_order_relaxed) == lookups_before,
              "task_gone never calls ipc::pid_of_task");

        set_task(2, 1002);
        iosurface::reset_after_fork();
        check(iosurface::method(4, {s_priv}, "", nullptr, out, looked) == kNotFound,
              "task_gone frees unfreed private surface");
        check(iosurface::method(4, {s_shared}, "", nullptr, out, looked) == 0,
              "task_gone preserves surface still referenced by task 2");
        const uint64_t rel_sh[6] = {s_shared};
        check(iosurface::trap(5, rel_sh) == 0, "drop temporary lookup ref on s_shared");
        iosurface::task_gone(2, 1002);
        check(iosurface::method(4, {s_shared}, "", nullptr, out, looked) == kNoMem,
              "self task_gone sets g_tearing_down and rejects subsequent lookup");
        set_task(3, 1003);
        iosurface::reset_after_fork();
        check(iosurface::method(4, {s_shared}, "", nullptr, out, looked) == kNotFound,
              "s_shared is freed once task 2 also ends");
        vm::release_all_stub_maps();
      }

      // (b) Eager g_owner + g_tearing_down rejecting create/lookup/hold and distinguishing log reason.
      {
        set_task(1, 1001);
        iosurface::reset_after_fork();
        uint32_t s_td = 0;
        check(make_one(&s_td), "task 1 creates surface for teardown rejection checks");
        set_task(2, 1002);
        iosurface::reset_after_fork();
        vm::release_all_stub_maps();
        check(iosurface::method(4, {s_td}, "", nullptr, out, looked) == 0, "task 2 retains s_td");

        // Re-enter task 1 (eagerly populating g_owner) and attach s_td.
        set_task(1, 1001);
        iosurface::reset_after_fork();
        vm::release_all_stub_maps();
        check(iosurface::method(4, {s_td}, "", nullptr, out, looked) == 0, "task 1 re-attaches s_td");

        // Simulate ipc::task_destroy() clearing tk.used before calling task_gone().
        set_task(1, -1);
        const uint32_t pid_lookups_before = ipc::g_pid_lookups.load(std::memory_order_relaxed);
        iosurface::task_gone(1, 1001);
        check(ipc::g_pid_lookups.load(std::memory_order_relaxed) == pid_lookups_before,
              "self task_gone uses eagerly cached g_owner without querying IPC");

        // Restore live pid in stub so rejection comes solely from g_tearing_down.
        set_task(1, 1001);
        const uint32_t full_before = g_surface_table_full_logs.load(std::memory_order_relaxed);
        const uint32_t td_before = g_tearing_down_logs.load(std::memory_order_relaxed);
        const uint32_t owner_before = g_owner_lookup_failed_logs.load(std::memory_order_relaxed);
        iosurface::Props p{};
        p.width = p.height = 16;
        p.pixel_format = 0x42475241;
        std::vector<uint8_t> made;
        check(iosurface::method(0, {}, "", &p, out, made) == kNoMem,
              "g_tearing_down rejects create");
        check(g_surface_table_full_logs.load(std::memory_order_relaxed) == full_before &&
                  g_owner_lookup_failed_logs.load(std::memory_order_relaxed) == owner_before &&
                  g_tearing_down_logs.load(std::memory_order_relaxed) == td_before + 1,
              "teardown rejection logs 'task tearing down' rather than 'owner lookup failed' or 'surface table full'");
        check(iosurface::method(4, {s_td}, "", nullptr, out, looked) == kNoMem,
              "g_tearing_down rejects lookup");
        iosurface::Props lay{};
        void* base = nullptr;
        check(!iosurface::hold(s_td, &lay, &base), "g_tearing_down rejects hold");

        // Late trap 5 after self task_gone finds local mappings cleared and never steals task 2's ref.
        const uint64_t rel_td[6] = {s_td};
        check(iosurface::trap(5, rel_td) == static_cast<uint32_t>(kNotFound),
              "late trap 5 after self task_gone sees cleared local mappings");

        // begin_exit() also marks g_tearing_down before task_destroy() runs.
        set_task(2, 1002);
        iosurface::reset_after_fork();
        vm::release_all_stub_maps();
        iosurface::begin_exit();
        check(iosurface::method(0, {}, "", &p, out, made) == kNoMem &&
                  iosurface::method(4, {s_td}, "", nullptr, out, looked) == kNoMem &&
                  !iosurface::hold(s_td, &lay, &base),
              "begin_exit rejects create, lookup, and hold before task_destroy");
        iosurface::task_gone(2, 1002);

        set_task(3, 1003);
        iosurface::reset_after_fork();
        check(iosurface::method(4, {s_td}, "", nullptr, out, looked) == kNotFound,
              "s_td is freed after task 2 exits");
        vm::release_all_stub_maps();
      }

      // (c) Mach port survival: method(35) -> creator task_gone() -> lives -> port_gone() frees it.
      {
        set_task(1, 1001);
        iosurface::reset_after_fork();
        uint32_t s_port = 0;
        check(make_one(&s_port), "task 1 creates surface for Mach port survival");
        out.assign(1, 0);
        ipc::g_next_port = 42;
        check(iosurface::method(35, {s_port}, "", nullptr, out, looked) == 0 && out[0] == 42,
              "method 35 creates Mach port reference on surface");
        ipc::g_next_port = 0;
        iosurface::task_gone(1, 1001);

        set_task(2, 1002);
        iosurface::reset_after_fork();
        vm::release_all_stub_maps();
        check(iosurface::method(4, {s_port}, "", nullptr, out, looked) == 0,
              "surface survives creator task_gone while Mach port reference is live");
        const uint64_t rel_p[6] = {s_port};
        check(iosurface::trap(5, rel_p) == 0, "drop task 2 temporary lookup ref on s_port");
        iosurface::port_gone(s_port);
        check(iosurface::method(4, {s_port}, "", nullptr, out, looked) == kNotFound,
              "port_gone frees surface once last Mach port send right drops");
        vm::release_all_stub_maps();
      }

      // (d) hold/unhold cleanup + attach() failure rollback.
      {
        set_task(1, 1001);
        iosurface::reset_after_fork();
        uint32_t s_h1 = 0, s_h2 = 0, s_rb = 0;
        check(make_one(&s_h1) && make_one(&s_h2) && make_one(&s_rb),
              "task 1 creates surfaces for hold/unhold and attach rollback");

        set_task(2, 1002);
        iosurface::reset_after_fork();
        vm::release_all_stub_maps();
        iosurface::Props lay{};
        void* base1 = nullptr;
        void* base2 = nullptr;
        check(iosurface::hold(s_h1, &lay, &base1) && base1 != nullptr &&
                  iosurface::hold(s_h2, &lay, &base2) && base2 != nullptr,
              "task 2 holds s_h1 and s_h2");
        iosurface::unhold(s_h2);

        // attach() rollback on create, lookup, and hold must not leak surface slots or refs.
        vm::g_fail_alloc.store(true, std::memory_order_release);
        uint32_t s_fail = 0;
        check(!make_one(&s_fail), "create fails when attach/vm::allocate fails");
        check(iosurface::method(4, {s_rb}, "", nullptr, out, looked) == kNoMem,
              "lookup fails when attach/vm::allocate fails");
        void* fail_base = nullptr;
        check(!iosurface::hold(s_rb, &lay, &fail_base), "hold fails when attach/vm::allocate fails");
        vm::g_fail_alloc.store(false, std::memory_order_release);

        // Task 1 ends: s_h2 (unheld) and s_rb (rollback left no task 2 refs) must both be freed;
        // s_h1 stays alive until task 2 ends.
        iosurface::task_gone(1, 1001);
        check(iosurface::method(4, {s_h2}, "", nullptr, out, looked) == kNotFound,
              "unhold drops tracked ref so creator task_gone frees s_h2");
        check(iosurface::method(4, {s_rb}, "", nullptr, out, looked) == kNotFound,
              "failed lookup and hold roll back refs cleanly without leaking s_rb");
        check(iosurface::method(4, {s_h1}, "", nullptr, out, looked) == 0,
              "live hold in task 2 keeps s_h1 alive after creator task_gone");
        const uint64_t rel_h1[6] = {s_h1};
        check(iosurface::trap(5, rel_h1) == 0, "drop temporary lookup ref on s_h1");

        // Task 2 ends without calling unhold(s_h1): task_gone must drain hold refs too.
        iosurface::task_gone(2, 1002);
        set_task(3, 1003);
        iosurface::reset_after_fork();
        check(iosurface::method(4, {s_h1}, "", nullptr, out, looked) == kNotFound,
              "task_gone frees surface kept alive only by hold()");
        vm::release_all_stub_maps();
      }

      // Fork (before_fork / after_fork / reset_after_fork) and exec (reset).
      {
        set_task(3, 1003);
        iosurface::reset_after_fork();
        uint32_t s_fork = 0;
        check(make_one(&s_fork), "task 3 creates surface before fork");

        // Parent path across fork keeps local mapping intact.
        iosurface::before_fork();
        iosurface::after_fork(false);
        const uint64_t chk_fk[6] = {s_fork};
        check(iosurface::trap(4, chk_fk) == 0, "after_fork(false) preserves parent local mapping");

        // Child path clears local mappings without calling vm::release() or dropping parent's ref.
        const uint32_t rel_before = vm::g_releases.load(std::memory_order_relaxed);
        iosurface::before_fork();
        iosurface::after_fork(true);
        set_task(4, 1004);
        iosurface::reset_after_fork();
        check(vm::g_releases.load(std::memory_order_relaxed) == rel_before,
              "after_fork/reset_after_fork does not call vm::release before sync reset");
        check(iosurface::trap(5, chk_fk) == static_cast<uint32_t>(kNotFound),
              "child does not inherit parent local mapping entries");
        check(iosurface::method(4, {s_fork}, "", nullptr, out, looked) == 0,
              "reset_after_fork does not drop parent's global surface reference");
        check(iosurface::trap(5, chk_fk) == 0, "drop task 4 lookup ref on s_fork");

        // exec (iosurface::reset) drains old image's refs and allows the new image to create again.
        set_task(3, 1003);
        iosurface::reset();
        check(iosurface::method(4, {s_fork}, "", nullptr, out, looked) == kNotFound,
              "iosurface::reset drains old image's surface refs on exec");
        uint32_t s_after_exec = 0;
        check(make_one(&s_after_exec), "new image in same task can create surfaces after reset");
        const uint64_t rel_ex[6] = {s_after_exec};
        check(iosurface::trap(5, rel_ex) == 0, "release post-exec surface");
        vm::release_all_stub_maps();
      }

      // (e) MAP_FIXED|MAP_PRIVATE|MAP_ANONYMOUS remap on self-task_gone() and reset() prevents
      // dying sibling writes from corrupting a new surface reusing the same surface RAM range.
      {
        char ram_path[320] = {};
        int ram_fd = open_ram("surface-ram-isolate.bin", 256 * 1024, ram_path, sizeof ram_path);
        check(ram_fd >= 0, "open temporary surface RAM backing file");
        if (ram_fd >= 0) {
          set_task(1, 1001);
          iosurface::reset_after_fork();
          uint32_t s1 = 0;
          uint64_t st1 = 0, pix1 = 0;
          check(make_one(&s1, &st1, &pix1) && st1 != 0 && pix1 != 0, "task 1 creates in-RAM surface s1");
          auto* p1 = reinterpret_cast<uint8_t*>(pix1);
          auto* sp1 = reinterpret_cast<uint8_t*>(st1);
          memset(p1, 0x11, 64);

          // Self-teardown remaps s1's range to private anonymous scratch pages before freeing offset 0.
          iosurface::task_gone(1, 1001);

          set_task(2, 1002);
          iosurface::reset_after_fork();
          uint32_t s2 = 0;
          uint64_t st2 = 0, pix2 = 0;
          check(make_one(&s2, &st2, &pix2) && st2 != 0 && pix2 != 0,
                "task 2 creates in-RAM surface s2 reusing freed RAM offset");
          auto* p2 = reinterpret_cast<uint8_t*>(pix2);
          memset(p2, 0x22, 64);

          // Simulate dying sibling thread in task 1 writing into old s1 pointers.
          memset(p1, 0xdd, 64);
          memset(sp1, 0xee, 16);
          uint64_t rid2 = 0;
          memcpy(&rid2, reinterpret_cast<const void*>(st2), 8);
          check(p1[0] == 0xdd && p2[0] == 0x22 && p2[63] == 0x22 && rid2 == 0x100001000ull + s2,
                "self task_gone remaps in-RAM mapping so old pointer writes do not corrupt reused surface RAM");

          // Verify the same isolation on exec (iosurface::reset).
          iosurface::reset();
          uint32_t s3 = 0;
          uint64_t st3 = 0, pix3 = 0;
          check(make_one(&s3, &st3, &pix3) && st3 != 0 && pix3 != 0,
                "post-exec surface s3 reuses freed RAM offset");
          auto* p3 = reinterpret_cast<uint8_t*>(pix3);
          memset(p3, 0x33, 64);
          memset(p2, 0xcc, 64);
          check(p2[0] == 0xcc && p3[0] == 0x33 && p3[63] == 0x33,
                "iosurface::reset remaps in-RAM mapping before freeing surface RAM");
          const uint64_t rel_s3[6] = {s3};
          check(iosurface::trap(5, rel_s3) == 0, "release s3");
          vm::release_all_stub_maps();
          close_ram(ram_fd, ram_path);
        }
      }

      // (f.1) Full-table untracked fallback (no spurious NoMemory) + full hash-table drain.
      {
        char ram_path[320] = {};
        int ram_fd = open_ram("surface-ram-full.bin", 2 * 1024 * 1024, ram_path, sizeof ram_path);
        check(ram_fd >= 0, "open temporary surface RAM for full-table fallback test");
        if (ram_fd >= 0) {
          constexpr int kSurfs = 64;
          constexpr int kFirstTask = 10;
          constexpr int kNumTasks = 384;  // 384 * 64 = 24576 == kTaskRefMaxLoad
          uint32_t ids[kSurfs] = {};
          set_task(kFirstTask, 2000 + kFirstTask);
          iosurface::reset_after_fork();
          bool created_all = true;
          for (int k = 0; k < kSurfs; ++k) {
            if (!make_one(&ids[k])) created_all = false;
          }
          check(created_all, "create 64 surfaces to saturate task-ref hash table");
          iosurface::reset_after_fork();
          vm::release_all_stub_maps();

          bool filled_all = true;
          for (int t = kFirstTask + 1; t < kFirstTask + kNumTasks && filled_all; ++t) {
            set_task(t, 2000 + t);
            iosurface::reset_after_fork();
            for (int k = 0; k < kSurfs; ++k) {
              if (iosurface::method(4, {ids[k]}, "", nullptr, out, looked) != 0) {
                filled_all = false;
                break;
              }
            }
            iosurface::reset_after_fork();
            vm::release_all_stub_maps();
          }
          check(filled_all, "fill all 24576 task-ref hash table entries");

          // Table is full: create, lookup, and hold must fall back to untracked refs (not NoMemory)
          // and log once.
          set_task(450, 2450);
          iosurface::reset_after_fork();
          const uint32_t full_log_before = g_task_ref_full_logs.load(std::memory_order_relaxed);
          uint32_t s_over = 0;
          check(make_one(&s_over), "create succeeds via untracked fallback when task-ref table is full");
          check(iosurface::method(4, {ids[0]}, "", nullptr, out, looked) == 0,
                "lookup succeeds via untracked fallback when task-ref table is full");
          iosurface::Props lay{};
          void* base = nullptr;
          check(iosurface::hold(ids[1], &lay, &base) && base != nullptr,
                "hold succeeds via untracked fallback when task-ref table is full");
          check(g_task_ref_full_logs.load(std::memory_order_relaxed) == full_log_before + 1,
                "task-ref table full warning is logged once");

          // Rollback and clean release of untracked fallback refs must drop global refs cleanly
          // (ids[2] is not yet in task 450's g_local, so attach() exercises vm::allocate()).
          vm::g_fail_alloc.store(true, std::memory_order_release);
          uint32_t s_over_fail = 0;
          check(!make_one(&s_over_fail),
                "untracked fallback create fails cleanly when attach fails");
          check(iosurface::method(4, {ids[2]}, "", nullptr, out, looked) == kNoMem,
                "untracked fallback lookup fails cleanly when attach fails");
          void* over_fail_base = nullptr;
          check(!iosurface::hold(ids[2], &lay, &over_fail_base),
                "untracked fallback hold fails cleanly when attach fails");
          vm::g_fail_alloc.store(false, std::memory_order_release);
          const uint64_t rel_over[6] = {s_over};
          const uint64_t rel_id0[6] = {ids[0]};
          check(iosurface::trap(5, rel_over) == 0, "trap 5 releases untracked fallback surface");
          check(iosurface::method(4, {s_over}, "", nullptr, out, looked) == kNotFound,
                "untracked fallback surface is freed with zero ref leak");
          check(iosurface::trap(5, rel_id0) == 0, "trap 5 releases untracked fallback lookup ref");
          iosurface::unhold(ids[1]);

          // Drain all 384 tasks via task_gone and verify every surface is freed cleanly.
          for (int t = kFirstTask; t < kFirstTask + kNumTasks; ++t) iosurface::task_gone(t, 2000 + t);
          bool all_freed = true;
          for (int k = 0; k < kSurfs; ++k) {
            if (iosurface::method(4, {ids[k]}, "", nullptr, out, looked) != kNotFound) {
              all_freed = false;
              break;
            }
          }
          check(all_freed, "draining all 24576 hash-table entries frees every surface cleanly");
          vm::release_all_stub_maps();
          close_ram(ram_fd, ram_path);
        }
      }

      // (f.2) Multi-threaded concurrency stress: concurrent create/lookup/hold/trap5 racing
      // begin_exit() + task_gone() in the same process.
      {
        char ram_path[320] = {};
        int ram_fd = open_ram("surface-ram-mt.bin", 1024 * 1024, ram_path, sizeof ram_path);
        check(ram_fd >= 0, "open temporary surface RAM for concurrency stress test");
        if (ram_fd >= 0) {
          set_task(20, 3020);
          iosurface::reset_after_fork();
          uint32_t s_keep = 0;
          uint64_t st_keep = 0, pix_keep = 0;
          check(make_one(&s_keep, &st_keep, &pix_keep) && pix_keep != 0,
                "bystander task 20 creates surface s_keep");
          memset(reinterpret_cast<void*>(pix_keep), 0x5a, 64);
          iosurface::reset_after_fork();
          vm::release_all_stub_maps();

          bool mt_ok = true;
          for (int round = 0; round < 40 && mt_ok; ++round) {
            set_task(10, 3010);
            iosurface::reset_after_fork();

            pthread_barrier_t bar;
            pthread_barrier_init(&bar, nullptr, 5);
            std::mutex ids_mtx;
            std::vector<uint32_t> created_ids;

            struct WorkerArg {
              pthread_barrier_t* bar;
              uint32_t s_keep;
              int role;
              int round;
              std::mutex* ids_mtx;
              std::vector<uint32_t>* created_ids;
            };

            auto worker_fn = +[](void* vp) -> void* {
              auto* a = static_cast<WorkerArg*>(vp);
              pthread_barrier_wait(a->bar);
              if (a->role == 0 || a->role == 1) {
                for (int i = 0; i < 24; ++i) {
                  iosurface::Props p{};
                  p.width = p.height = 16;
                  p.pixel_format = 0x42475241;
                  std::vector<uint64_t> wout;
                  std::vector<uint8_t> wmade;
                  if (iosurface::method(0, {}, "", &p, wout, wmade) == 0 && wmade.size() >= 0x1c) {
                    uint32_t id = 0;
                    uint64_t pix = 0;
                    memcpy(&id, wmade.data() + 0x18, 4);
                    memcpy(&pix, wmade.data() + 0x00, 8);
                    // Simulate guest thread writing pixels immediately after create returns.
                    if (pix) *reinterpret_cast<volatile uint8_t*>(pix) = 0xab;
                    {
                      std::lock_guard<std::mutex> hold(*a->ids_mtx);
                      a->created_ids->push_back(id);
                    }
                    if ((i & 1) == 0) {
                      const uint64_t tp[6] = {id};
                      iosurface::trap(5, tp);
                    }
                  }
                }
              } else if (a->role == 2) {
                for (int i = 0; i < 32; ++i) {
                  std::vector<uint64_t> wout;
                  std::vector<uint8_t> wlook;
                  if (iosurface::method(4, {a->s_keep}, "", nullptr, wout, wlook) == 0) {
                    const uint64_t tp[6] = {a->s_keep};
                    iosurface::trap(5, tp);
                  }
                }
              } else if (a->role == 3) {
                for (int i = 0; i < 32; ++i) {
                  iosurface::Props lay{};
                  void* base = nullptr;
                  if (iosurface::hold(a->s_keep, &lay, &base)) iosurface::unhold(a->s_keep);
                }
              } else {
                usleep(static_cast<useconds_t>((a->round % 7) * 40));
                iosurface::begin_exit();
                iosurface::task_gone(10, 3010);
              }
              return nullptr;
            };

            WorkerArg args[5] = {
                {&bar, s_keep, 0, round, &ids_mtx, &created_ids},
                {&bar, s_keep, 1, round, &ids_mtx, &created_ids},
                {&bar, s_keep, 2, round, &ids_mtx, &created_ids},
                {&bar, s_keep, 3, round, &ids_mtx, &created_ids},
                {&bar, s_keep, 4, round, &ids_mtx, &created_ids},
            };
            pthread_t th[5];
            for (int i = 0; i < 5; ++i) pthread_create(&th[i], nullptr, worker_fn, &args[i]);
            for (int i = 0; i < 5; ++i) pthread_join(th[i], nullptr);
            pthread_barrier_destroy(&bar);

            vm::release_all_stub_maps();
            set_task(20, 3020);
            iosurface::reset_after_fork();
            for (uint32_t cid : created_ids) {
              if (iosurface::method(4, {cid}, "", nullptr, out, looked) != kNotFound) {
                mt_ok = false;
                break;
              }
            }
            iosurface::Props lay{};
            void* keep_base = nullptr;
            if (!iosurface::hold(s_keep, &lay, &keep_base) || !keep_base ||
                static_cast<const uint8_t*>(keep_base)[0] != 0x5a ||
                static_cast<const uint8_t*>(keep_base)[63] != 0x5a) {
              mt_ok = false;
            } else {
              iosurface::unhold(s_keep);
            }
          }
          check(mt_ok, "multi-threaded create/lookup/hold/trap5 racing begin_exit+task_gone is race-free");
          iosurface::task_gone(20, 3020);
          set_task(21, 3021);
          iosurface::reset_after_fork();
          check(iosurface::method(4, {s_keep}, "", nullptr, out, looked) == kNotFound,
                "bystander s_keep is freed once task 20 ends");
          vm::release_all_stub_maps();
          close_ram(ram_fd, ram_path);
        }
      }

      // (g) isolate_local_mappings() failure fallback: keep in_ram dead surfaces dying/unreused
      // while still draining task_refs and freeing file-backed surfaces cleanly.
      {
        char ram_path[320] = {};
        constexpr uint64_t kRamBytes = 256 * 1024;
        int ram_fd = open_ram("surface-ram-iso-fail.bin", kRamBytes, ram_path, sizeof ram_path);
        check(ram_fd >= 0, "open temporary surface RAM for isolation-failure fallback test");
        if (ram_fd >= 0) {
          // (g.1) Failure via t_holding_local_lock already set on the exiting thread.
          set_task(30, 4030);
          iosurface::reset_after_fork();
          uint32_t s_ram = 0, s_file = 0;
          uint64_t st_ram = 0, pix_ram = 0;
          check(make_one(&s_ram, &st_ram, &pix_ram) && pix_ram != 0,
                "task 30 creates in-RAM surface before lock-held crash exit");
          memset(reinterpret_cast<void*>(pix_ram), 0x11, 64);

          gpu::g_ram_fd = -1;
          gpu::g_ram_size = 0;
          check(make_one(&s_file), "task 30 creates file-backed surface alongside in-RAM surface");
          gpu::g_ram_fd = ram_fd;
          gpu::g_ram_size = kRamBytes;

          char fpath[320] = {};
          snprintf(fpath, sizeof fpath, "%s/ios-%u", path::g_shm_dir, s_file);
          check(access(fpath, F_OK) == 0, "file-backed surface backing file exists before teardown");

          const uint32_t iso_logs_before = g_not_isolated_logs.load(std::memory_order_relaxed);
          iosurface::before_fork();  // sets t_holding_local_lock and acquires g_local_lock
          iosurface::begin_exit();
          iosurface::task_gone(30, 4030);
          iosurface::after_fork(false);

          check(g_not_isolated_logs.load(std::memory_order_relaxed) == iso_logs_before + 1,
                "failed isolation logs once for the in-RAM surface only");
          check(access(fpath, F_OK) != 0 && errno == ENOENT,
                "file-backed surface is unlinked cleanly even when local isolation fails");

          set_task(31, 4031);
          iosurface::reset_after_fork();
          check(iosurface::method(4, {s_file}, "", nullptr, out, looked) == kNotFound,
                "file-backed surface is gone after failed-isolation task_gone");
          check(iosurface::method(4, {s_ram}, "", nullptr, out, looked) == kNotFound,
                "in-RAM surface is marked dying (not findable) after failed-isolation task_gone");

          uint32_t s_next = 0;
          uint64_t st_next = 0, pix_next = 0;
          check(make_one(&s_next, &st_next, &pix_next) && pix_next != 0,
                "task 31 creates new in-RAM surface after failed-isolation teardown");
          memset(reinterpret_cast<void*>(pix_next), 0x22, 64);
          // Old un-isolated pointer still maps offset vm::kPage of ram_fd; writing it must not
          // touch s_next because s_ram stayed dying and its RAM range was not reused.
          memset(reinterpret_cast<void*>(pix_ram), 0xdd, 64);
          uint8_t raw_pix[64] = {};
          const ssize_t nread = pread(ram_fd, raw_pix, sizeof raw_pix, static_cast<off_t>(vm::kPage));
          const auto* p_next = reinterpret_cast<const uint8_t*>(pix_next);
          check(nread == static_cast<ssize_t>(sizeof raw_pix) && raw_pix[0] == 0xdd &&
                    p_next[0] == 0x22 && p_next[63] == 0x22,
                "t_holding_local_lock fallback keeps in-RAM surface dying so old writes never corrupt new surface");
          const uint64_t rel_next[6] = {s_next};
          check(iosurface::trap(5, rel_next) == 0, "release s_next");

          // (g.2) Failure via 50 ms lock timeout while a sibling thread holds g_local_lock.
          set_task(32, 4032);
          iosurface::reset_after_fork();
          uint32_t s_ram2 = 0, s_file2 = 0;
          uint64_t st_ram2 = 0, pix_ram2 = 0;
          check(make_one(&s_ram2, &st_ram2, &pix_ram2) && pix_ram2 != 0,
                "task 32 creates in-RAM surface before lock-timeout exit");
          memset(reinterpret_cast<void*>(pix_ram2), 0x33, 64);

          gpu::g_ram_fd = -1;
          gpu::g_ram_size = 0;
          check(make_one(&s_file2), "task 32 creates file-backed surface before lock-timeout exit");
          gpu::g_ram_fd = ram_fd;
          gpu::g_ram_size = kRamBytes;

          char fpath2[320] = {};
          snprintf(fpath2, sizeof fpath2, "%s/ios-%u", path::g_shm_dir, s_file2);
          check(access(fpath2, F_OK) == 0, "second file-backed surface exists before timeout teardown");

          struct LockHolder {
            std::atomic<bool> locked{false};
            std::atomic<bool> release{false};
          } holder;
          auto hold_fn = +[](void* vp) -> void* {
            auto* h = static_cast<LockHolder*>(vp);
            iosurface::before_fork();
            h->locked.store(true, std::memory_order_release);
            while (!h->release.load(std::memory_order_acquire)) usleep(1000);
            iosurface::after_fork(false);
            return nullptr;
          };
          pthread_t holder_th;
          pthread_create(&holder_th, nullptr, hold_fn, &holder);
          while (!holder.locked.load(std::memory_order_acquire)) usleep(500);

          const uint32_t iso_logs_before2 = g_not_isolated_logs.load(std::memory_order_relaxed);
          iosurface::task_gone(32, 4032);
          holder.release.store(true, std::memory_order_release);
          pthread_join(holder_th, nullptr);

          check(g_not_isolated_logs.load(std::memory_order_relaxed) == iso_logs_before2 + 1,
                "lock-timeout isolation failure logs once for the in-RAM surface");
          check(access(fpath2, F_OK) != 0 && errno == ENOENT,
                "file-backed surface is still unlinked on lock-timeout isolation failure");

          set_task(33, 4033);
          iosurface::reset_after_fork();
          check(iosurface::method(4, {s_file2}, "", nullptr, out, looked) == kNotFound &&
                    iosurface::method(4, {s_ram2}, "", nullptr, out, looked) == kNotFound,
                "both surfaces are drained from lookup after lock-timeout task_gone");

          uint32_t s_next2 = 0;
          uint64_t st_next2 = 0, pix_next2 = 0;
          check(make_one(&s_next2, &st_next2, &pix_next2) && pix_next2 != 0,
                "task 33 creates new in-RAM surface after lock-timeout teardown");
          memset(reinterpret_cast<void*>(pix_next2), 0x44, 64);
          memset(reinterpret_cast<void*>(pix_ram2), 0xee, 64);
          const auto* p_next2 = reinterpret_cast<const uint8_t*>(pix_next2);
          check(p_next2[0] == 0x44 && p_next2[63] == 0x44,
                "lock-timeout fallback keeps in-RAM surface dying so old writes never corrupt new surface");
          const uint64_t rel_next2[6] = {s_next2};
          check(iosurface::trap(5, rel_next2) == 0, "release s_next2");

          vm::release_all_stub_maps();
          close_ram(ram_fd, ram_path);
        }
      }

      // (h) Per-task ref count accounting and task_ref_count[task] == 0 fast-skip in task_gone().
      {
        set_task(40, 5040);
        iosurface::reset_after_fork();
        uint32_t s_busy = 0;
        check(make_one(&s_busy), "task 40 creates live surface so global task_ref_total stays nonzero");

        // Partial drops (2 refs on one surface + 1 ref on another) and mismatched-pid task_gone
        // must keep task_ref_count[41] accurate until the final slot is drained.
        set_task(41, 5041);
        iosurface::reset_after_fork();
        vm::release_all_stub_maps();
        uint32_t s_a = 0, s_b = 0;
        check(make_one(&s_a) && make_one(&s_b), "task 41 creates two surfaces");
        check(iosurface::method(4, {s_a}, "", nullptr, out, looked) == 0, "task 41 takes second ref on s_a");
        const uint64_t rel_a[6] = {s_a};
        const uint64_t rel_b[6] = {s_b};
        check(iosurface::trap(5, rel_a) == 0 && iosurface::trap(5, rel_b) == 0,
              "task 41 drops one ref on s_a and sole ref on s_b");
        iosurface::task_gone(41, 9999);
        check(iosurface::method(4, {s_a}, "", nullptr, out, looked) == 0 && iosurface::trap(5, rel_a) == 0,
              "mismatched-pid task_gone keeps s_a alive and preserves task_ref_count");
        iosurface::task_gone(41, 5041);
        iosurface::task_gone(41, 5041);  // second call hits task_ref_count[41] == 0 fast-skip

        // Self task_gone with 0 refs still sets g_tearing_down before fast-skipping the scan.
        set_task(42, 5042);
        iosurface::reset_after_fork();
        vm::release_all_stub_maps();
        uint32_t s_tmp = 0;
        check(make_one(&s_tmp), "task 42 creates temporary surface");
        const uint64_t rel_tmp[6] = {s_tmp};
        check(iosurface::trap(5, rel_tmp) == 0, "task 42 drops its only surface so task_ref_count returns to 0");
        iosurface::task_gone(42, 5042);
        check(iosurface::method(4, {s_busy}, "", nullptr, out, looked) == kNoMem,
              "self task_gone with 0 tracked refs still sets g_tearing_down");

        set_task(43, 5043);
        iosurface::reset_after_fork();
        check(iosurface::method(4, {s_a}, "", nullptr, out, looked) == kNotFound &&
                  iosurface::method(4, {s_b}, "", nullptr, out, looked) == kNotFound &&
                  iosurface::method(4, {s_tmp}, "", nullptr, out, looked) == kNotFound,
              "drained surfaces of tasks 41 and 42 are freed cleanly");

        // Compare task_gone() on a 0-ref task (fast-skip) vs a 1-ref task with mismatched pid
        // (full 32k-slot scan) while global task_ref_total > 0.
        auto mono_ns = []() -> int64_t {
          timespec ts{};
          clock_gettime(CLOCK_MONOTONIC, &ts);
          return static_cast<int64_t>(ts.tv_sec) * 1000000000ll + ts.tv_nsec;
        };
        int64_t min_fast = std::numeric_limits<int64_t>::max();
        int64_t min_scan = std::numeric_limits<int64_t>::max();
        constexpr int kIters = 512;
        for (int trial = 0; trial < 3; ++trial) {
          const int64_t t0 = mono_ns();
          for (int i = 0; i < kIters; ++i) iosurface::task_gone(44, 5044);
          const int64_t dt_fast = mono_ns() - t0;
          const int64_t t1 = mono_ns();
          for (int i = 0; i < kIters; ++i) iosurface::task_gone(40, 9999);
          const int64_t dt_scan = mono_ns() - t1;
          if (dt_fast < min_fast) min_fast = dt_fast;
          if (dt_scan < min_scan) min_scan = dt_scan;
        }
        check(min_fast * 10 < min_scan,
              "task_ref_count == 0 fast-skips 32k-slot scan when another task holds refs");

        check(iosurface::method(4, {s_busy}, "", nullptr, out, looked) == 0,
              "bystander task 40 surface survives fast-skip and mismatched-pid calls");
        const uint64_t rel_busy[6] = {s_busy};
        check(iosurface::trap(5, rel_busy) == 0, "drop task 43 lookup ref on s_busy");
        iosurface::task_gone(40, 5040);
        check(iosurface::method(4, {s_busy}, "", nullptr, out, looked) == kNotFound,
              "task 40 surface is freed once task 40 ends");
        vm::release_all_stub_maps();
      }

      // (i) Real execve ordering (prepare_exec before reset) with a concurrent writer:
      // in-RAM mappings must be isolated before task refs are drained and surface RAM is reused.
      auto find_ram_offset = [](int fd, uint64_t bytes, uint64_t pix_addr, uint64_t sentinel) -> int64_t {
        memcpy(reinterpret_cast<void*>(pix_addr), &sentinel, sizeof sentinel);
        for (uint64_t off = vm::kPage; off < bytes; off += vm::kPage) {
          uint64_t got = 0;
          if (pread(fd, &got, sizeof got, static_cast<off_t>(off)) == static_cast<ssize_t>(sizeof got) &&
              got == sentinel) {
            return static_cast<int64_t>(off);
          }
        }
        return -1;
      };
      {
        char ram_path[320] = {};
        constexpr uint64_t kRamBytes = 256 * 1024;
        int ram_fd = open_ram("surface-ram-execve.bin", kRamBytes, ram_path, sizeof ram_path);
        check(ram_fd >= 0, "open temporary surface RAM for execve isolation test");
        if (ram_fd >= 0) {
          set_task(50, 6050);
          iosurface::reset_after_fork();
          uint32_t s1 = 0;
          uint64_t st1 = 0, pix1 = 0;
          check(make_one(&s1, &st1, &pix1) && st1 != 0 && pix1 != 0,
                "task 50 creates in-RAM surface before execve");
          const int64_t off1 = find_ram_offset(ram_fd, kRamBytes, pix1, 0x1122334455667788ull);
          check(off1 >= static_cast<int64_t>(vm::kPage), "locate s1 pixel offset in surface RAM");
          auto* p1 = reinterpret_cast<volatile uint8_t*>(pix1);

          struct WriterArg {
            volatile uint8_t* ptr;
            std::atomic<bool> started{false};
            std::atomic<bool> stop{false};
          } warg{p1};
          auto writer_fn = +[](void* vp) -> void* {
            auto* w = static_cast<WriterArg*>(vp);
            w->started.store(true, std::memory_order_release);
            while (!w->stop.load(std::memory_order_acquire)) {
              for (int i = 0; i < 64; ++i) w->ptr[i] = 0xdd;
            }
            return nullptr;
          };
          pthread_t wth;
          pthread_create(&wth, nullptr, writer_fn, &warg);
          while (!warg.started.load(std::memory_order_acquire)) usleep(200);
          usleep(2000);

          // Real execve() calls prepare_exec() before exec_image() calls reset().
          iosurface::prepare_exec();
          check(iosurface::method(4, {s1}, "", nullptr, out, looked) == kNoMem,
                "prepare_exec rejects new lookups before exec_image reset");
          iosurface::reset();
          check(iosurface::method(4, {s1}, "", nullptr, out, looked) == kNotFound,
                "execve prepare_exec + reset drains old image surface");

          uint32_t s2 = 0;
          uint64_t st2 = 0, pix2 = 0;
          check(make_one(&s2, &st2, &pix2) && st2 != 0 && pix2 != 0,
                "new image creates s2 reusing freed surface RAM");
          const int64_t off2 = find_ram_offset(ram_fd, kRamBytes, pix2, 0x2233445566778899ull);
          auto* p2 = reinterpret_cast<uint8_t*>(pix2);
          memset(p2, 0x22, 64);
          usleep(15000);  // let concurrent writer keep hammering old pix1 pointer
          warg.stop.store(true, std::memory_order_release);
          pthread_join(wth, nullptr);

          bool intact = true;
          for (int i = 0; i < 64; ++i)
            if (p2[i] != 0x22) intact = false;
          uint64_t rid2 = 0;
          memcpy(&rid2, reinterpret_cast<const void*>(st2), 8);
          uint8_t raw_pix[64] = {};
          const ssize_t nread = pread(ram_fd, raw_pix, sizeof raw_pix, static_cast<off_t>(off1));
          check(off2 == off1 && intact && rid2 == 0x100001000ull + s2 && p1[0] == 0xdd &&
                    nread == static_cast<ssize_t>(sizeof raw_pix) && raw_pix[0] == 0x22,
                "execve prepare_exec isolates in-RAM mapping against concurrent writer before RAM reuse");

          const uint64_t rel_s2[6] = {s2};
          check(iosurface::trap(5, rel_s2) == 0, "release post-exec s2");
          vm::release_all_stub_maps();
          close_ram(ram_fd, ram_path);
        }
      }

      // (j) Real ::fork() test: after_fork(true) isolates inherited in-RAM mappings so a
      // forked child's retained pointer cannot read or corrupt a new surface reusing that RAM.
      {
        char ram_path[320] = {};
        constexpr uint64_t kRamBytes = 256 * 1024;
        int ram_fd = open_ram("surface-ram-fork.bin", kRamBytes, ram_path, sizeof ram_path);
        check(ram_fd >= 0, "open temporary surface RAM for real fork isolation test");
        if (ram_fd >= 0) {
          set_task(51, 6051);
          iosurface::reset_after_fork();
          uint32_t s1 = 0;
          uint64_t st1 = 0, pix1 = 0;
          check(make_one(&s1, &st1, &pix1) && st1 != 0 && pix1 != 0,
                "parent creates in-RAM surface before real fork");
          const int64_t off1 = find_ram_offset(ram_fd, kRamBytes, pix1, 0x33445566778899aauLL);
          check(off1 >= static_cast<int64_t>(vm::kPage), "locate parent s1 offset in surface RAM");
          memset(reinterpret_cast<void*>(pix1), 0x11, 64);

          int p2c[2] = {-1, -1}, c2p[2] = {-1, -1};
          check(pipe(p2c) == 0 && pipe(c2p) == 0, "create sync pipes for real fork test");
          if (p2c[0] >= 0 && c2p[0] >= 0) {
            fflush(stdout);
            fflush(stderr);
            const uint32_t rel_before = vm::g_releases.load(std::memory_order_relaxed);
            iosurface::before_fork();
            pid_t child = ::fork();
            iosurface::after_fork(child == 0);
            if (child == 0) {
              close(p2c[1]);
              close(c2p[0]);
              set_task(52, 6052);
              iosurface::reset_after_fork();
              const bool no_vm_release = (vm::g_releases.load(std::memory_order_relaxed) == rel_before);
              char ready = no_vm_release ? 'R' : 'V';
              (void)write(c2p[1], &ready, 1);
              char go = 0;
              bool ok = no_vm_release && read(p2c[0], &go, 1) == 1 && go == 'G';
              auto* cpix = reinterpret_cast<volatile uint8_t*>(pix1);
              auto* cst = reinterpret_cast<volatile uint8_t*>(st1);
              // Isolated private anonymous pages must be zeroed and must not reveal parent's s2.
              if (cpix[0] == 0x22 || cpix[63] == 0x22) ok = false;
              for (int i = 0; i < 64; ++i) cpix[i] = 0xdd;
              for (int i = 0; i < 16; ++i) cst[i] = 0xee;
              if (cpix[0] != 0xdd) ok = false;
              char done = ok ? 'D' : 'F';
              (void)write(c2p[1], &done, 1);
              close(p2c[0]);
              close(c2p[1]);
              _exit(ok ? 0 : 1);
            }
            check(child > 0, "fork child process for surface isolation check");
            close(p2c[0]);
            close(c2p[1]);
            char ready = 0;
            check(read(c2p[0], &ready, 1) == 1 && ready == 'R',
                  "forked child isolated mappings without calling vm::release");

            const uint64_t rel_s1[6] = {s1};
            check(iosurface::trap(5, rel_s1) == 0, "parent releases s1 after fork");
            uint32_t s2 = 0;
            uint64_t st2 = 0, pix2 = 0;
            check(make_one(&s2, &st2, &pix2) && st2 != 0 && pix2 != 0,
                  "parent creates s2 reusing freed RAM offset");
            const int64_t off2 = find_ram_offset(ram_fd, kRamBytes, pix2, 0x445566778899aabbuLL);
            auto* p2 = reinterpret_cast<uint8_t*>(pix2);
            memset(p2, 0x22, 64);

            char go = 'G';
            check(write(p2c[1], &go, 1) == 1, "signal forked child to access retained pointer");
            char done = 0;
            const ssize_t got = read(c2p[0], &done, 1);
            int wst = 0;
            waitpid(child, &wst, 0);
            close(p2c[1]);
            close(c2p[0]);

            bool intact = true;
            for (int i = 0; i < 64; ++i)
              if (p2[i] != 0x22) intact = false;
            uint64_t rid2 = 0;
            memcpy(&rid2, reinterpret_cast<const void*>(st2), 8);
            uint8_t raw_pix[64] = {};
            const ssize_t nread = pread(ram_fd, raw_pix, sizeof raw_pix, static_cast<off_t>(off1));
            check(off2 == off1 && got == 1 && done == 'D' && WIFEXITED(wst) && WEXITSTATUS(wst) == 0 &&
                      intact && rid2 == 0x100001000ull + s2 &&
                      nread == static_cast<ssize_t>(sizeof raw_pix) && raw_pix[0] == 0x22,
                  "forked child's retained pointer neither sees nor corrupts reused surface RAM");

            const uint64_t rel_s2[6] = {s2};
            check(iosurface::trap(5, rel_s2) == 0, "parent releases s2");
          }
          vm::release_all_stub_maps();
          close_ram(ram_fd, ram_path);
        }
      }

      // (k) Failed isolation protects in-RAM surfaces even when another task or Mach port
      // still holds a surviving reference until that last holder later releases it.
      {
        char ram_path[320] = {};
        constexpr uint64_t kRamBytes = 256 * 1024;
        int ram_fd = open_ram("surface-ram-surv-ref.bin", kRamBytes, ram_path, sizeof ram_path);
        check(ram_fd >= 0, "open temporary surface RAM for surviving-reference no_ram_reuse test");
        if (ram_fd >= 0) {
          set_task(53, 6053);
          iosurface::reset_after_fork();
          uint32_t s_surv = 0, s_port_surv = 0;
          uint64_t st_surv = 0, pix_surv = 0;
          uint64_t st_ps = 0, pix_ps = 0;
          check(make_one(&s_surv, &st_surv, &pix_surv) && pix_surv != 0 &&
                    make_one(&s_port_surv, &st_ps, &pix_ps) && pix_ps != 0,
                "task 53 creates two in-RAM surfaces for surviving-holder test");
          const int64_t off_surv = find_ram_offset(ram_fd, kRamBytes, pix_surv, 0x5566778899aabbccull);
          const int64_t off_ps = find_ram_offset(ram_fd, kRamBytes, pix_ps, 0x66778899aabbccddull);
          check(off_surv >= static_cast<int64_t>(vm::kPage) && off_ps >= static_cast<int64_t>(vm::kPage) &&
                    off_surv != off_ps,
                "locate surviving-holder surface offsets in surface RAM");
          memset(reinterpret_cast<void*>(pix_surv), 0x11, 64);
          memset(reinterpret_cast<void*>(pix_ps), 0x12, 64);
          out.assign(1, 0);
          ipc::g_next_port = 77;
          check(iosurface::method(35, {s_port_surv}, "", nullptr, out, looked) == 0 && out[0] == 77,
                "attach Mach port ref to s_port_surv");
          ipc::g_next_port = 0;

          // Task 54 takes a surviving client ref on s_surv.
          set_task(54, 6054);
          iosurface::reset_after_fork();
          check(iosurface::method(4, {s_surv}, "", nullptr, out, looked) == 0,
                "task 54 retains surviving ref on s_surv");

          // Task 53 exits with failed isolation while task 54 and the Mach port still hold refs.
          set_task(53, 6053);
          iosurface::reset_after_fork();
          iosurface::before_fork();
          iosurface::begin_exit();
          iosurface::task_gone(53, 6053);
          iosurface::after_fork(false);

          // Both surfaces are still alive because of their surviving holders.
          set_task(54, 6054);
          iosurface::reset_after_fork();
          check(iosurface::method(4, {s_surv}, "", nullptr, out, looked) == 0,
                "s_surv stays alive for surviving task 54");
          const uint64_t rel_tmp[6] = {s_surv};
          check(iosurface::trap(5, rel_tmp) == 0, "drop task 54 temporary lookup ref on s_surv");

          // Now task 54 cleanly exits (its own isolation succeeds) and the Mach port dies:
          // both surfaces must honor no_ram_reuse and leave their RAM slots unused.
          const uint32_t iso_logs_before = g_not_isolated_logs.load(std::memory_order_relaxed);
          iosurface::task_gone(54, 6054);
          iosurface::port_gone(s_port_surv);
          check(g_not_isolated_logs.load(std::memory_order_relaxed) == iso_logs_before + 2,
                "surviving-holder releases honor no_ram_reuse for both task-held and port-held surfaces");

          set_task(55, 6055);
          iosurface::reset_after_fork();
          check(iosurface::method(4, {s_surv}, "", nullptr, out, looked) == kNotFound &&
                    iosurface::method(4, {s_port_surv}, "", nullptr, out, looked) == kNotFound,
                "both surfaces become unfindable once surviving holders release");

          uint32_t s_after = 0;
          uint64_t st_after = 0, pix_after = 0;
          check(make_one(&s_after, &st_after, &pix_after) && pix_after != 0,
                "task 55 allocates new in-RAM surface after surviving-holder releases");
          const int64_t off_after = find_ram_offset(ram_fd, kRamBytes, pix_after, 0x778899aabbccddeeuLL);
          memset(reinterpret_cast<void*>(pix_after), 0x55, 64);
          // Writes through task 53's un-isolated old pointers must land in the reserved old slots,
          // never corrupting s_after.
          memset(reinterpret_cast<void*>(pix_surv), 0xaa, 64);
          memset(reinterpret_cast<void*>(pix_ps), 0xbb, 64);
          uint8_t raw0[64] = {}, raw1[64] = {};
          const ssize_t nread0 = pread(ram_fd, raw0, sizeof raw0, static_cast<off_t>(off_surv));
          const ssize_t nread1 = pread(ram_fd, raw1, sizeof raw1, static_cast<off_t>(off_ps));
          const auto* p_after = reinterpret_cast<const uint8_t*>(pix_after);
          check(off_after != off_surv && off_after != off_ps &&
                    nread0 == static_cast<ssize_t>(sizeof raw0) && raw0[0] == 0xaa &&
                    nread1 == static_cast<ssize_t>(sizeof raw1) && raw1[0] == 0xbb &&
                    p_after[0] == 0x55 && p_after[63] == 0x55,
                "no_ram_reuse keeps surviving-holder RAM slots unallocated after final release");

          const uint64_t rel_after[6] = {s_after};
          check(iosurface::trap(5, rel_after) == 0, "release s_after");
          vm::release_all_stub_maps();
          close_ram(ram_fd, ram_path);
        }
      }

      // (l) Deferred on-GPU cleanup when self-exit could not disconnect GPU sockets:
      // self-teardown skips gpu::surface_gone() and reap_deferred() finishes it after exit.
      {
        char ram_path[320] = {};
        constexpr uint64_t kRamBytes = 256 * 1024;
        int ram_fd = open_ram("surface-ram-defer-gpu.bin", kRamBytes, ram_path, sizeof ram_path);
        check(ram_fd >= 0, "open temporary surface RAM for deferred on-GPU cleanup test");
        if (ram_fd >= 0) {
          set_task(56, 6056);
          iosurface::reset_after_fork();
          uint32_t s_gpu = 0, s_gpu_port = 0;
          uint64_t st_g = 0, pix_g = 0, st_gp = 0, pix_gp = 0;
          check(make_one(&s_gpu, &st_g, &pix_g) && pix_g != 0 &&
                    make_one(&s_gpu_port, &st_gp, &pix_gp) && pix_gp != 0,
                "task 56 creates two in-RAM surfaces for deferred GPU cleanup");
          const int64_t off_gpu = find_ram_offset(ram_fd, kRamBytes, pix_g, 0x8899aabbccddeeffull);
          const int64_t off_gp = find_ram_offset(ram_fd, kRamBytes, pix_gp, 0x99aabbccddeeff00ull);
          check(off_gpu >= static_cast<int64_t>(vm::kPage) && off_gp >= static_cast<int64_t>(vm::kPage) &&
                    off_gpu != off_gp,
                "locate deferred on-GPU surface offsets in surface RAM");
          uint64_t gpu_at = 0, gpu_len = 0;
          check(iosurface::pages_for_gpu(s_gpu, pix_g, vm::kPage, &gpu_at, &gpu_len) &&
                    iosurface::pages_for_gpu(s_gpu_port, pix_gp, vm::kPage, &gpu_at, &gpu_len),
                "mark both surfaces on_gpu via pages_for_gpu");
          out.assign(1, 0);
          ipc::g_next_port = 88;
          check(iosurface::method(35, {s_gpu_port}, "", nullptr, out, looked) == 0 && out[0] == 88,
                "create Mach port ref on s_gpu_port");
          ipc::g_next_port = 0;
          const uint64_t rel_gp[6] = {s_gpu_port};
          check(iosurface::trap(5, rel_gp) == 0, "drop client ref on s_gpu_port leaving Mach port ref");

          const uint32_t gone_before = gpu::g_surface_gone_calls.load(std::memory_order_relaxed);
          iosurface::begin_exit(/*gpu_disconnected=*/false);
          iosurface::port_gone(s_gpu_port);
          iosurface::task_gone(56, 6056);
          check(gpu::g_surface_gone_calls.load(std::memory_order_relaxed) == gone_before,
                "self-exit with gpu_disconnected=false defers gpu::surface_gone for both task and port refs");

          set_task(57, 6057);
          iosurface::reset_after_fork();
          check(iosurface::method(4, {s_gpu}, "", nullptr, out, looked) == kNotFound &&
                    iosurface::method(4, {s_gpu_port}, "", nullptr, out, looked) == kNotFound,
                "deferred on-GPU surfaces are hidden from lookup while awaiting reap");

          // While deferred surfaces are un-reaped, a new surface must not reuse their RAM offsets.
          uint32_t s_hold = 0;
          uint64_t st_h = 0, pix_h = 0;
          check(make_one(&s_hold, &st_h, &pix_h) && pix_h != 0,
                "create s_hold while deferred GPU surfaces still reserve their offsets");
          const int64_t off_hold = find_ram_offset(ram_fd, kRamBytes, pix_h, 0xaabbccddeeff0011ull);
          check(off_hold != off_gpu && off_hold != off_gp,
                "deferred on-GPU surfaces keep their RAM offsets reserved until reaped");
          const uint64_t rel_hold[6] = {s_hold};
          check(iosurface::trap(5, rel_hold) == 0, "release s_hold");

          // Reaping the exited host pid invokes gpu::surface_gone and frees the RAM offsets for reuse.
          iosurface::reap_deferred(static_cast<int32_t>(getpid()));
          check(gpu::g_surface_gone_calls.load(std::memory_order_relaxed) == gone_before + 2,
                "reap_deferred invokes gpu::surface_gone for both deferred surfaces");

          uint32_t s_reused = 0;
          uint64_t st_r = 0, pix_r = 0;
          check(make_one(&s_reused, &st_r, &pix_r) && pix_r != 0,
                "create s_reused after reap_deferred");
          const int64_t off_reused = find_ram_offset(ram_fd, kRamBytes, pix_r, 0xbbccddeeff001122ull);
          check(off_reused == off_gpu,
                "reap_deferred frees surface RAM so next surface reuses s_gpu's offset");
          const uint64_t rel_r[6] = {s_reused};
          check(iosurface::trap(5, rel_r) == 0, "release s_reused");

          vm::release_all_stub_maps();
          close_ram(ram_fd, ram_path);
        }
      }

      set_task(-1, 0);
      iosurface::reset_after_fork();
    }
    check(rmdir(path::g_shm_dir) == 0, "surface release cleans up ios-<id> and ios-<id>-kv");
  }

  if (failures) {
    fprintf(stderr, "iosurfacetest: %d failed\n", failures);
    return 1;
  }
  printf("iosurfacetest: all ok\n");
  return 0;
}
