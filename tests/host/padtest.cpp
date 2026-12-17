// SPDX-License-Identifier: GPL-3.0-or-later
// The Magic Trackpad's frames (kernel/magic_trackpad.h), read back as MultitouchSupport reads them.
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "../../kernel/magic_trackpad.h"

using idroid::trackpad::Pad;

#define CHECK(x) \
  do { if (!(x)) { printf("padtest: line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

struct Finger { int x, y, state, id, pressure; };
struct Frame { uint32_t time; bool button; std::vector<Finger> fingers; };

static int bits(int v, int n) { return v << (32 - n) >> (32 - n); }

int main() {
  std::vector<Frame> got;
  auto out = [&](const uint8_t* p, size_t n) {
    CHECK(n >= 4 && (n - 4) % 9 == 0 && p[0] == 0x31);
    Frame f{static_cast<uint32_t>(p[1] >> 3 | p[2] << 5 | p[3] << 13), (p[1] & 1) != 0, {}};
    for (const uint8_t* b = p + 4; b < p + n; b += 9)
      f.fingers.push_back({bits((b[1] & 0x1f) << 8 | b[0], 13), bits((b[3] & 3) << 11 | b[2] << 3 | b[1] >> 5, 13),
                           b[3] >> 5, b[8] & 15, b[7] & 63});
    got.push_back(f);
  };
  Pad pad;
  pad.touch(0, 1, 0.5f, 0.5f, 99, out);  // a move of no finger
  CHECK(got.empty());
  pad.touch(0, 0, 0.5f, 0.5f, 100, out);
  CHECK(got.size() == 1 && got[0].time == 100 && !got[0].button && got[0].fingers.size() == 1);
  CHECK(got[0].fingers[0].x == 0 && got[0].fingers[0].y == 0 && got[0].fingers[0].state == 4 && got[0].fingers[0].id == 1);
  pad.touch(1, 0, 1.f, 0.f, 100, out);  // the top right, at the same time: a later frame
  CHECK(got.size() == 2 && got[1].time == 101 && got[1].fingers.size() == 2);
  CHECK(got[1].fingers[1].x == 4067 && got[1].fingers[1].y == 2603 && got[1].fingers[1].id == 2);
  // Two fingers' moves are one frame.
  pad.touch(0, 1, 0.f, 1.f, 110, out);
  pad.touch(1, 1, 7.f, -7.f, 110, out);
  CHECK(got.size() == 2);
  pad.commit(false, 110, out);
  CHECK(got.size() == 3 && got[2].time == 110);
  CHECK(got[2].fingers[0].x == -4067 && got[2].fingers[0].y == -2603);
  CHECK(got[2].fingers[1].x == 4067 && got[2].fingers[1].y == 2603);
  // A finger's end: stopped, then none, then no longer there.
  got.clear();
  pad.touch(1, 2, 0.f, 0.f, 120, out);
  CHECK(got.size() == 2 && got[0].fingers.size() == 2 && got[0].fingers[1].state == 7);
  CHECK(got[1].fingers.size() == 2 && got[1].fingers[1].state == 0 && got[1].time > got[0].time);
  pad.commit(true, 130, out);
  CHECK(got.size() == 3 && got[2].fingers.size() == 1 && got[2].button);
  // The panel goes away with the button held and a finger down.
  got.clear();
  pad.clear(140, out);
  CHECK(!got.empty() && !got.back().button && got.back().fingers[0].state == 0);
  pad.commit(false, 150, out);
  CHECK(got.back().fingers.empty());
  uint8_t reg[64];
  CHECK(Pad::reg(0xd9, reg) == 16 && (reg[0] | reg[1] << 8) == 16000 && (reg[4] | reg[5] << 8) == 11490);
  CHECK(Pad::reg(0x00, reg) == 0);
  puts("padtest: all ok");
}
