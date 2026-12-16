// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>

namespace idroid::iosurface {

// Shared, zero-initialized storage, used only under Table::lock. Chains contain
// slot + 1 (zero ends a chain), so deletion never leaves tombstones behind.
template <size_t Slots, size_t Buckets>
struct SurfaceIndex {
  static_assert(Slots > 0 && Slots < 65536 && Buckets > 0 && (Buckets & (Buckets - 1)) == 0);
  uint16_t heads[Buckets];
  uint16_t next[Slots];
  uint32_t ids[Slots];

  int find(uint32_t id) const {
    if (!id) return -1;
    for (uint16_t at = heads[id & (Buckets - 1)]; at; at = next[at - 1])
      if (ids[at - 1] == id) return at - 1;
    return -1;
  }
  void insert(size_t slot, uint32_t id) {
    ids[slot] = id;
    auto& head = heads[id & (Buckets - 1)];
    next[slot] = head;
    head = static_cast<uint16_t>(slot + 1);
  }
  void erase(size_t slot) {
    const uint32_t id = ids[slot];
    if (!id) return;
    uint16_t* link = &heads[id & (Buckets - 1)];
    while (*link && *link != slot + 1) link = &next[*link - 1];
    if (*link) *link = next[slot];
    ids[slot] = 0;
    next[slot] = 0;
  }
};

}  // namespace idroid::iosurface
