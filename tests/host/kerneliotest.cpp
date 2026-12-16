// SPDX-License-Identifier: GPL-3.0-or-later

// Portable scratch/index regressions: native Windows or Linux, no guest or device.
// g++ -std=c++20 -O2 tests/host/kerneliotest.cpp -o kerneliotest
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include "../../kernel/inline_buffer.h"
#include "../../kernel/surface_index.h"

static size_t allocations;
void* operator new(size_t n) {
  ++allocations;
  if (void* p = std::malloc(n ? n : 1)) return p;
  std::abort();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }

static int failures;
static void check(bool ok, const char* what) {
  std::printf("%s %s", ok ? "ok  " : "FAIL", what);
  std::puts("");
  if (!ok) ++failures;
}

int main() {
  {
    uint64_t scalars[17];
    for (size_t i = 0; i < 17; ++i) scalars[i] = 0x1234567800000000ull + i;
    char bytes[4097];
    std::memset(bytes, 0x83, sizeof bytes);
    idroid::InlineBuffer<uint64_t, 16> input;
    idroid::InlineBuffer<char, 4096> structure;
    idroid::InlineBuffer<uint8_t, 4096> output;
    const size_t before = allocations;
    input.assign(scalars, 16);
    structure.assign(bytes, 4096);
    output.resize(4096);
    check(allocations == before, "16 scalars and 4096-byte input/output allocate zero times");
    check(input.size() == 16 && input[15] == scalars[15] && structure[4095] == bytes[4095],
          "exact stack boundaries preserve every input byte");
    bool zero = true;
    for (auto b : output.view()) zero &= b == 0;
    check(zero, "inline output starts zero-filled");
    input.assign(scalars, 17);
    structure.assign(bytes, 4097);
    check(allocations == before + 2 && input.size() == 17 && input[16] == scalars[16] &&
              structure.size() == 4097 && structure[4096] == bytes[4096],
          "oversized inputs retain count/content through heap fallback");
    input.resize(2);
    input.resize(18);
    zero = true;
    for (size_t i = 2; i < input.size(); ++i) zero &= input[i] == 0;
    check(input[0] == scalars[0] && input[1] == scalars[1] && zero,
          "heap-stack-heap resize preserves prefix and zeroes new elements");
    input.assign(nullptr, 0);
    structure.assign(nullptr, 0);
    check(input.view().empty() && structure.size() == 0, "empty input needs no source pointer");
  }
  {
    using Index = idroid::iosurface::SurfaceIndex<4096, 8192>;
    Index index{};
    const size_t before = allocations;
    for (size_t i = 0; i < 4096; ++i) index.insert(i, static_cast<uint32_t>(1 + i * 8192));
    bool ok = index.find(0) == -1 && index.find(2) == -1;
    for (size_t i = 0; i < 4096; ++i) ok &= index.find(static_cast<uint32_t>(1 + i * 8192)) == static_cast<int>(i);
    check(ok, "full table resolves even adversarial same-bucket collisions");
    index.erase(4095);  // chain head
    index.erase(2048);  // middle
    index.erase(0);     // tail
    check(index.find(1 + 4095 * 8192) == -1 && index.find(1 + 2048 * 8192) == -1 &&
              index.find(1) == -1 && index.find(1 + 2047 * 8192) == 2047,
          "erase head/middle/tail keeps neighboring colliders reachable");
    for (size_t i = 0; i < 4096; ++i) index.erase(i);
    for (uint32_t id = 1; id <= 100000; ++id) {
      size_t slot = id % 4096;
      index.insert(slot, id);
      ok &= index.find(id) == static_cast<int>(slot);
      index.erase(slot);
      ok &= index.find(id) == -1;
    }
    check(ok, "100000 create/drop/recycle operations leave no stale ids");
    index.insert(0, UINT32_MAX);
    index.insert(1, 1);
    check(index.find(UINT32_MAX) == 0 && index.find(1) == 1 && index.find(0) == -1,
          "uint32 boundary ids remain distinct and zero stays invalid");
    const Index child_snapshot = index;
    check(child_snapshot.find(UINT32_MAX) == 0 && child_snapshot.find(1) == 1,
          "inherited shared index retains live ids");
    index = {};
    check(index.find(UINT32_MAX) == -1 && index.find(1) == -1, "fresh arena has no old entries");
    check(allocations == before, "index lookup/insert/erase never allocate");
  }
  std::puts(failures ? "kerneliotest: FAILED" : "kerneliotest: all ok");
  return failures != 0;
}
