// SPDX-License-Identifier: GPL-3.0-or-later
// A Magic Trackpad 2 (vendor 0x05AC, product 0x0265), from Henge's emulation of one
// (devices/xhci.c, github.com/Leviidev/Henge, GPL-2.0-or-later). Henge puts the pad on a
// virtual Mac's USB bus, where Apple's kernel driver takes its reports. There is no such
// driver here: ikernel stands where it does, as the AppleMultitouchDevice that
// MultitouchSupport opens. What the driver hands on of a report is its bytes from the ninth
// on, which is what frame() makes: 0x31, the time and the click, then nine bytes a finger.
// MultitouchSupport reads that (MTParse_CompactV7BinaryPath), and macOS's own
// MultitouchHID.plugin makes the pointer, the scrolling and the gestures of it, by what
// System Settings > Trackpad says.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace idroid::trackpad {

// The sensor, in its own units, and its surface in 0.01 mm (160.0 x 114.9 mm).
inline constexpr int kSensorX = 8134, kSensorY = 5206;
inline constexpr int kSurfaceX = 16000, kSurfaceY = 11490;
inline constexpr int kFingers = 10;
inline constexpr size_t kFrameBytes = 4 + 9 * kFingers;

class Pad {
 public:
  // What became of a finger: 0 down, 1 moved, 2 up, 3 cancelled. x, y are 0..1 across the
  // sensor from its top left. Frames to send now are given to out(bytes, size); a move has
  // none of its own: commit() sends one with every finger that moved, so that a gesture's
  // fingers move together.
  template <class Out>
  void touch(uint32_t finger, uint32_t phase, float x, float y, uint32_t ms, Out&& out) {
    if (finger >= kFingers) return;
    Finger& f = fingers_[finger];
    const int px = scaled(x, kSensorX), py = scaled(y, kSensorY);
    if (phase == 0) {
      if (f.state) lift(f, ms, out);  // the last one's end was lost
      f = {kContact, px, py};         // a touch, not a hover, so that it is tracked at once
      send(ms, out);
    } else if (f.state && phase == 1) {
      f.x = px;
      f.y = py;
    } else if (f.state) {
      lift(f, ms, out);
    }
  }

  template <class Out>
  void commit(bool button, uint32_t ms, Out&& out) {
    button_ = button;
    send(ms, out);
  }

  // Every finger off and the button up: whoever moved them is gone.
  template <class Out>
  void clear(uint32_t ms, Out&& out) {
    bool held = button_;
    button_ = false;
    for (Finger& f : fingers_)
      if (f.state) { lift(f, ms, out); held = false; }
    if (held) send(ms, out);
  }

  bool button() const { return button_; }

  int touching() const {
    int n = 0;
    for (const Finger& f : fingers_) n += f.state != kNone;
    return n;
  }

  // A sensor register (a feature report), without its ID. 0: not one of the pad's.
  static size_t reg(uint8_t id, uint8_t* out) {
    constexpr uint8_t wl = kSurfaceX & 0xff, wh = kSurfaceX >> 8, hl = kSurfaceY & 0xff, hh = kSurfaceY >> 8;
    static constexpr uint8_t family[] = {0x81};
    static constexpr uint8_t grid[] = {0x01, 0x16, 0x1e, 0x03, 0x95, 0x00, 0x14, 0x1e, 0x62, 0x05, 0x00, 0x00};
    static constexpr uint8_t region[] = {0x02, 0x01, 0x00, 0x14, 0x01, 0x00, 0x1e, 0x00,
                                         0x02, 0x14, 0x02, 0x01, 0x0e, 0x02, 0x00};
    static constexpr uint8_t param[] = {0x00, 0x00, 0x05, 0x00, 0xfc, 0x01};
    static constexpr uint8_t surface[] = {wl, wh, 0, 0, hl, hh, 0, 0, 0x44, 0xe3, 0x52, 0xff, 0xbd, 0x1e, 0xe4, 0x26};
    static constexpr uint8_t state[] = {0x00, 0x00, 0x00, 0x00};
    static constexpr uint8_t c8[] = {0x08};
    auto give = [out](const uint8_t* p, size_t n) { memcpy(out, p, n); return n; };
    switch (id) {
      case 0xd1: return give(family, sizeof family);
      case 0xd3: return give(grid, sizeof grid);
      case 0xd0: return give(region, sizeof region);
      case 0xa1: return give(param, sizeof param);
      case 0xd9: return give(surface, sizeof surface);
      case 0x7f: return give(state, sizeof state);
      case 0xc8: return give(c8, sizeof c8);
      default: return 0;
    }
  }

 private:
  enum State : uint8_t { kNone = 0, kContact = 4, kStop = 7 };
  struct Finger { uint8_t state; int x, y; };

  static int scaled(float v, int range) {
    return static_cast<int>((v > 0.f ? v < 1.f ? v : 1.f : 0.f) * static_cast<float>(range));
  }

  template <class Out>
  void lift(Finger& f, uint32_t ms, Out&& out) {
    f.state = kStop;
    send(ms, out);
    gone_ = &f;  // once more, with no touch at all
    f.state = kNone;
    send(ms, out);
    gone_ = nullptr;
  }

  // The frame's time is the touch sample's own, in ms: macOS takes a finger's speed from
  // it. Two with the same time would have one of no time at all between them, so it always
  // goes up.
  template <class Out>
  void send(uint32_t ms, Out&& out) {
    time_ = static_cast<int32_t>(ms - time_) > 0 ? ms : time_ + 1;
    uint8_t b[kFrameBytes] = {0x31, static_cast<uint8_t>(time_ << 3 | 4 | (button_ ? 1 : 0)),
                              static_cast<uint8_t>(time_ >> 5), static_cast<uint8_t>(time_ >> 13)};
    size_t n = 4;
    for (int i = 0; i < kFingers; ++i) {
      const Finger& f = fingers_[i];
      if (!f.state && gone_ != &f) continue;
      // 13 bits each, from the sensor's middle, y upwards; then the finger's kind and state,
      // the touch's axes, size and pressure, and its number and angle (straight).
      const int x = f.x - kSensorX / 2, y = kSensorY / 2 - f.y;
      const bool on = f.state == kContact;
      b[n++] = static_cast<uint8_t>(x);
      b[n++] = static_cast<uint8_t>((x >> 8 & 0x1f) | (y & 7) << 5);
      b[n++] = static_cast<uint8_t>(y >> 3);
      b[n++] = static_cast<uint8_t>((y >> 11 & 3) | (on ? 2 << 2 : 0) | f.state << 5);
      b[n++] = on ? 20 : 0;
      b[n++] = on ? 20 : 0;
      b[n++] = on ? 10 : 0;
      b[n++] = on ? button_ ? 120 : 5 : 0;
      b[n++] = static_cast<uint8_t>((i + 1) | 4 << 5);
    }
    out(b, n);
  }

  Finger fingers_[kFingers] = {};
  const Finger* gone_ = nullptr;
  bool button_ = false;
  uint32_t time_ = 0;
};

}  // namespace idroid::trackpad
