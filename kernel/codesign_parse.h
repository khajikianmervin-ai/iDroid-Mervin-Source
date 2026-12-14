// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Embedded Mach-O code-signature parser for ikernel (codesign.cpp) and host tests.
// Layouts and constants follow Darwin's mach-o/loader.h, mach-o/fat.h, and
// CS_SuperBlob / CS_CodeDirectory (Security/CSCommon.h, kern/cs_blobs.h).

#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace idroid::trap::codesign_detail {

inline uint32_t be32(const uint8_t* p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

inline uint32_t le32(const uint8_t* p) {
  uint32_t v;
  memcpy(&v, p, 4);
  return v;
}

// Minimal SHA-256 (FIPS 180-4) for computing CS_OPS_CDHASH from CodeDirectory blobs.
inline void sha256(const uint8_t* data, size_t len, uint8_t out[32]) {
  static constexpr uint32_t kK[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
      0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
      0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
      0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
      0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
      0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
  };
  auto rotr = [](uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); };
  uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  auto compress = [&](const uint8_t blk[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = be32(blk + i * 4);
    for (int i = 16; i < 64; ++i) {
      uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
      uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      uint32_t ch = (e & f) ^ ((~e) & g);
      uint32_t t1 = hh + S1 + ch + kK[i] + w[i];
      uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      uint32_t t2 = S0 + maj;
      hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
  };
  size_t off = 0;
  for (; off + 64 <= len; off += 64) compress(data + off);
  uint8_t tail[128] = {};
  size_t rem = len - off;
  if (rem) memcpy(tail, data + off, rem);
  tail[rem] = 0x80;
  size_t total = (rem < 56) ? 64 : 128;
  uint64_t bits = static_cast<uint64_t>(len) * 8;
  for (int i = 0; i < 8; ++i) tail[total - 1 - i] = static_cast<uint8_t>(bits >> (i * 8));
  compress(tail);
  if (total == 128) compress(tail + 64);
  for (int i = 0; i < 8; ++i) {
    out[i * 4 + 0] = static_cast<uint8_t>(h[i] >> 24);
    out[i * 4 + 1] = static_cast<uint8_t>(h[i] >> 16);
    out[i * 4 + 2] = static_cast<uint8_t>(h[i] >> 8);
    out[i * 4 + 3] = static_cast<uint8_t>(h[i]);
  }
}

struct ParsedSig {
  char ident[256]{};
  char team[64]{};
  uint64_t slice_offset = 0;
  uint8_t cdhash[20]{};
  bool has_cdhash = false;
  uint8_t* superblob = nullptr;  // CS_SuperBlob (0xfade0cc0) for CS_OPS_BLOB
  uint32_t superblob_len = 0;
  uint8_t* ents = nullptr;       // XML entitlements blob, with its header
  uint32_t ents_len = 0;
  uint8_t* der = nullptr;        // DER entitlements blob, with its header
  uint32_t der_len = 0;
};

inline void free_parsed_sig(ParsedSig* s) {
  free(s->superblob);
  free(s->ents);
  free(s->der);
  *s = {};
}

inline void copy_bounded_str(char* dst, size_t dst_cap, const uint8_t* src, size_t max_src) {
  size_t n = strnlen(reinterpret_cast<const char*>(src), max_src);
  if (n >= dst_cap) n = dst_cap - 1;
  memcpy(dst, src, n);
  dst[n] = 0;
}

inline bool parse_superblob(const uint8_t* blob, uint32_t datasize, ParsedSig* s) {
  if (datasize < 12 || be32(blob) != 0xfade0cc0) return false;
  uint32_t slen = be32(blob + 4);
  if (slen >= 12 && slen <= datasize && !s->superblob) {
    s->superblob = static_cast<uint8_t*>(malloc(slen));
    if (s->superblob) {
      memcpy(s->superblob, blob, slen);
      s->superblob_len = slen;
    }
  }
  uint32_t count = be32(blob + 8);
  uint32_t max_entries = (datasize - 12) / 8;
  if (count > max_entries) count = max_entries;
  bool best_sha256 = false;
  bool ok = false;
  for (uint32_t k = 0; k < count; ++k) {
    uint32_t type = be32(blob + 12 + k * 8), boff = be32(blob + 16 + k * 8);
    if (boff > datasize - 8) continue;
    const uint8_t* b = blob + boff;
    uint32_t magic = be32(b), blen = be32(b + 4);
    if (blen < 8 || blen > datasize - boff) continue;
    if (magic == 0xfade0c02 && (type == 0 || (type >= 0x1000 && type < 0x1005))) {
      uint8_t htype = blen > 37 ? b[37] : 0;
      if (type == 0 && blen >= 24) {
        uint32_t version = be32(b + 8), ioff = be32(b + 20);
        if (ioff < blen) copy_bounded_str(s->ident, sizeof s->ident, b + ioff, blen - ioff);
        if (version >= 0x20200 && blen >= 52) {
          uint32_t toff = be32(b + 48);
          if (toff && toff < blen) copy_bounded_str(s->team, sizeof s->team, b + toff, blen - toff);
        }
        ok = true;
      }
      if (htype == 2 && (!s->has_cdhash || !best_sha256)) {
        uint8_t digest[32];
        sha256(b, blen, digest);
        memcpy(s->cdhash, digest, 20);
        s->has_cdhash = true;
        best_sha256 = true;
      }
    } else if (magic == 0xfade7171 && !s->ents) {
      s->ents = static_cast<uint8_t*>(malloc(blen));
      if (s->ents) {
        memcpy(s->ents, b, blen);
        s->ents_len = blen;
      }
    } else if (magic == 0xfade7172 && !s->der) {
      s->der = static_cast<uint8_t*>(malloc(blen));
      if (s->der) {
        memcpy(s->der, b, blen);
        s->der_len = blen;
      }
    }
  }
  return ok;
}

// Reads the signature of a (thin or fat) arm64e Mach-O using `read_at(off, dst, len)`.
template <typename ReadAt>
bool load_macho_sig(ReadAt&& read_at, ParsedSig* s) {
  uint8_t h[32] = {};
  uint64_t base = 0;
  if (!read_at(0, h, 32)) return false;
  if (be32(h) == 0xCAFEBABE) {  // fat: pick arm64
    uint32_t n = be32(h + 4);
    bool found_arm64 = false;
    for (uint32_t i = 0; i < n && i < 8; ++i) {
      uint8_t a[20];
      if (!read_at(8 + static_cast<uint64_t>(i) * 20, a, 20)) break;
      if (be32(a) == 0x0100000C) {
        base = be32(a + 8);
        found_arm64 = true;
        if ((be32(a + 4) & 0xff) == 2) break;
      }
    }
    if (!found_arm64 || !read_at(base, h, 32)) return false;
  }
  if (le32(h) != 0xFEEDFACF) return false;
  s->slice_offset = base;
  uint32_t ncmds = le32(h + 16), sz = le32(h + 20);
  constexpr uint32_t kMaxCmds = 16u * 1024u * 1024u;
  if (sz < 8 || sz > kMaxCmds) return false;
  uint8_t* cmds = static_cast<uint8_t*>(malloc(sz));
  if (!cmds) return false;
  bool ok = false;
  if (read_at(base + 32, cmds, sz)) {
    for (uint32_t i = 0, off = 0; i < ncmds && off <= sz - 8; ++i) {
      uint32_t cmd = le32(cmds + off), csz = le32(cmds + off + 4);
      if (csz < 8 || csz > sz - off) break;
      if (cmd == 0x1d && csz >= 16) {  // LC_CODE_SIGNATURE
        uint32_t dataoff = le32(cmds + off + 8), datasize = le32(cmds + off + 12);
        constexpr uint32_t kMaxSig = 32u * 1024u * 1024u;
        if (datasize >= 12 && datasize <= kMaxSig) {
          uint8_t* blob = static_cast<uint8_t*>(malloc(datasize));
          if (blob) {
            if (read_at(base + dataoff, blob, datasize)) {
              ok = parse_superblob(blob, datasize, s) || ok;
            }
            free(blob);
          }
        }
      }
      off += csz;
    }
  }
  free(cmds);
  return ok;
}

}  // namespace idroid::trap::codesign_detail
