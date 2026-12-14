// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of Mach-O embedded signature parsing (kernel/codesign_parse.h): verifies valid
// thin and fat arm64e signatures (ident, team, cdhash, entitlements) as well as malformed
// and truncated inputs (cmdsize == 0 infinite loop, short headers, wrapping offsets, and
// oversized SuperBlob counts).
//   scripts/test-host.sh
#include <cstdio>
#include <cstring>
#include <vector>

#include "../../kernel/codesign_parse.h"

namespace {

using idroid::trap::codesign_detail::ParsedSig;
using idroid::trap::codesign_detail::free_parsed_sig;
using idroid::trap::codesign_detail::load_macho_sig;

int failures = 0;

void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

void put_le32(uint8_t* p, uint32_t v) { memcpy(p, &v, 4); }

void put_be32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v >> 24);
  p[1] = static_cast<uint8_t>(v >> 16);
  p[2] = static_cast<uint8_t>(v >> 8);
  p[3] = static_cast<uint8_t>(v);
}

bool parse_buf(const std::vector<uint8_t>& buf, ParsedSig* out) {
  auto read_at = [&buf](uint64_t off, void* dst, size_t len) {
    if (off > buf.size() || len > buf.size() - static_cast<size_t>(off)) return false;
    if (len) memcpy(dst, buf.data() + off, len);
    return true;
  };
  return load_macho_sig(read_at, out);
}

std::vector<uint8_t> make_code_dir(const char* ident, const char* team, bool nul_terminate = true) {
  const size_t ilen = strlen(ident) + (nul_terminate ? 1 : 0);
  const size_t tlen = team ? strlen(team) + (nul_terminate ? 1 : 0) : 0;
  const uint32_t hdr_size = 52;
  const uint32_t ioff = hdr_size;
  const uint32_t toff = team ? static_cast<uint32_t>(ioff + ilen) : 0;
  const uint32_t blen = static_cast<uint32_t>(hdr_size + ilen + tlen);
  std::vector<uint8_t> b(blen, 0);
  put_be32(&b[0], 0xfade0c02);
  put_be32(&b[4], blen);
  put_be32(&b[8], 0x20200);
  put_be32(&b[20], ioff);
  b[37] = 2;  // SHA-256
  if (team) put_be32(&b[48], toff);
  memcpy(&b[ioff], ident, ilen);
  if (team) memcpy(&b[toff], team, tlen);
  return b;
}

std::vector<uint8_t> make_blob(uint32_t magic, const char* payload) {
  const size_t plen = strlen(payload);
  const uint32_t blen = static_cast<uint32_t>(8 + plen);
  std::vector<uint8_t> b(blen, 0);
  put_be32(&b[0], magic);
  put_be32(&b[4], blen);
  memcpy(&b[8], payload, plen);
  return b;
}

std::vector<uint8_t> make_superblob(const std::vector<std::pair<uint32_t, std::vector<uint8_t>>>& entries) {
  const uint32_t hdr = static_cast<uint32_t>(12 + entries.size() * 8);
  uint32_t total = hdr;
  for (const auto& e : entries) total += static_cast<uint32_t>(e.second.size());
  std::vector<uint8_t> sb(total, 0);
  put_be32(&sb[0], 0xfade0cc0);
  put_be32(&sb[4], total);
  put_be32(&sb[8], static_cast<uint32_t>(entries.size()));
  uint32_t off = hdr;
  for (size_t i = 0; i < entries.size(); ++i) {
    put_be32(&sb[12 + i * 8], entries[i].first);
    put_be32(&sb[16 + i * 8], off);
    memcpy(&sb[off], entries[i].second.data(), entries[i].second.size());
    off += static_cast<uint32_t>(entries[i].second.size());
  }
  return sb;
}

std::vector<uint8_t> make_thin_macho(const std::vector<uint8_t>& superblob) {
  const uint32_t dataoff = 64;
  std::vector<uint8_t> m(dataoff + superblob.size(), 0);
  put_le32(&m[0], 0xFEEDFACF);
  put_le32(&m[4], 0x0100000C);
  put_le32(&m[8], 2);
  put_le32(&m[12], 2);
  put_le32(&m[16], 1);   // ncmds
  put_le32(&m[20], 16);  // sizeofcmds
  put_le32(&m[32], 0x1d);  // LC_CODE_SIGNATURE
  put_le32(&m[36], 16);
  put_le32(&m[40], dataoff);
  put_le32(&m[44], static_cast<uint32_t>(superblob.size()));
  if (!superblob.empty()) memcpy(&m[dataoff], superblob.data(), superblob.size());
  return m;
}

}  // namespace

int main() {
  // 1. Valid thin arm64e Mach-O with CodeDirectory, XML ents, and DER ents.
  {
    auto cd = make_code_dir("com.example.app", "TEAM123456");
    auto xml = make_blob(0xfade7171, "<plist><dict></dict></plist>");
    auto der = make_blob(0xfade7172, "DER");
    auto sb = make_superblob({{0, cd}, {5, xml}, {7, der}});
    auto macho = make_thin_macho(sb);
    ParsedSig sig{};
    check(parse_buf(macho, &sig), "valid thin macho parses");
    check(strcmp(sig.ident, "com.example.app") == 0, "thin ident matches");
    check(strcmp(sig.team, "TEAM123456") == 0, "thin team matches");
    check(sig.has_cdhash, "thin has cdhash");
    check(sig.slice_offset == 0, "thin slice_offset is 0");
    check(sig.superblob != nullptr && sig.superblob_len == sb.size(), "thin superblob copied");
    check(sig.ents != nullptr && sig.ents_len == xml.size() &&
          memcmp(sig.ents, xml.data(), xml.size()) == 0, "thin xml ents copied");
    check(sig.der != nullptr && sig.der_len == der.size() &&
          memcmp(sig.der, der.data(), der.size()) == 0, "thin der ents copied");
    free_parsed_sig(&sig);
  }

  // 2. Valid fat Mach-O with arm64e slice at offset 0x100.
  {
    auto sb = make_superblob({{0, make_code_dir("com.example.fat", nullptr)}});
    auto slice = make_thin_macho(sb);
    std::vector<uint8_t> fat(0x100 + slice.size(), 0);
    put_be32(&fat[0], 0xCAFEBABE);
    put_be32(&fat[4], 1);
    put_be32(&fat[8], 0x0100000C);
    put_be32(&fat[12], 2);
    put_be32(&fat[16], 0x100);
    put_be32(&fat[20], static_cast<uint32_t>(slice.size()));
    memcpy(&fat[0x100], slice.data(), slice.size());
    ParsedSig sig{};
    check(parse_buf(fat, &sig), "valid fat macho parses");
    check(strcmp(sig.ident, "com.example.fat") == 0, "fat ident matches");
    check(sig.slice_offset == 0x100, "fat slice_offset is 0x100");
    free_parsed_sig(&sig);
  }

  // 3. Empty and short (< 32 byte) files.
  {
    ParsedSig sig{};
    check(!parse_buf({}, &sig), "empty file rejected");
    std::vector<uint8_t> tiny(16, 0xff);
    check(!parse_buf(tiny, &sig), "short file rejected");
    free_parsed_sig(&sig);
  }

  // 4. Truncated fat slice (offset past EOF).
  {
    std::vector<uint8_t> fat(64, 0);
    put_be32(&fat[0], 0xCAFEBABE);
    put_be32(&fat[4], 1);
    put_be32(&fat[8], 0x0100000C);
    put_be32(&fat[12], 2);
    put_be32(&fat[16], 0x1000);
    put_be32(&fat[20], 0x100);
    ParsedSig sig{};
    check(!parse_buf(fat, &sig), "truncated fat slice rejected");
    free_parsed_sig(&sig);
  }

  // 5. Malformed cmdsize == 0 on an otherwise valid signed Mach-O (must reject, not repeat).
  {
    auto sb = make_superblob({{0, make_code_dir("com.example.zero", nullptr)}});
    auto m = make_thin_macho(sb);
    put_le32(&m[16], 2);  // ncmds
    put_le32(&m[36], 0);  // cmdsize == 0
    ParsedSig sig{};
    check(!parse_buf(m, &sig), "cmdsize == 0 terminates and fails");
    check(sig.ident[0] == 0 && sig.superblob == nullptr, "cmdsize == 0 extracts no signature");
    free_parsed_sig(&sig);
  }

  // 6. LC_CODE_SIGNATURE with cmdsize == 8 (< 16).
  {
    std::vector<uint8_t> m(48, 0);
    put_le32(&m[0], 0xFEEDFACF);
    put_le32(&m[16], 1);
    put_le32(&m[20], 8);
    put_le32(&m[32], 0x1d);
    put_le32(&m[36], 8);
    ParsedSig sig{};
    check(!parse_buf(m, &sig), "undersized LC_CODE_SIGNATURE rejected");
    free_parsed_sig(&sig);
  }

  // 7. SuperBlob with huge count and wrapping boff + blen.
  {
    std::vector<uint8_t> sb(28, 0);
    put_be32(&sb[0], 0xfade0cc0);
    put_be32(&sb[4], 28);
    put_be32(&sb[8], 0x10000000);  // huge count
    put_be32(&sb[12], 0);
    put_be32(&sb[16], 20);
    put_be32(&sb[20], 0xfade0c02);
    put_be32(&sb[24], 0xfffffff0);  // wrapping blen
    auto m = make_thin_macho(sb);
    ParsedSig sig{};
    check(!parse_buf(m, &sig), "huge count and wrapping blen rejected");
    free_parsed_sig(&sig);
  }

  // 8. CodeDirectory with non-NUL-terminated ident.
  {
    auto cd = make_code_dir("nonul", nullptr, false);
    auto sb = make_superblob({{0, cd}});
    auto m = make_thin_macho(sb);
    ParsedSig sig{};
    check(parse_buf(m, &sig), "bounded non-NUL ident parses safely");
    check(strcmp(sig.ident, "nonul") == 0, "non-NUL ident bounded to blen");
    check(sig.team[0] == 0, "absent team stays empty");
    free_parsed_sig(&sig);
  }

  // 9. CodeDirectory declaring version 0x20200 with length < 52 bytes (blen >= 52 guard).
  {
    std::vector<uint8_t> cd(28, 0);
    put_be32(&cd[0], 0xfade0c02);
    put_be32(&cd[4], 28);
    put_be32(&cd[8], 0x20200);
    put_be32(&cd[20], 24);
    memcpy(&cd[24], "ab", 3);
    auto sb = make_superblob({{0, cd}});
    auto m = make_thin_macho(sb);
    ParsedSig sig{};
    check(parse_buf(m, &sig), "short v0x20200 CodeDirectory parses safely");
    check(strcmp(sig.ident, "ab") == 0, "short v0x20200 ident matches");
    check(sig.team[0] == 0, "short v0x20200 leaves team empty");
    free_parsed_sig(&sig);
  }

  if (failures) return 1;
  printf("all codesigntest checks passed\n");
  return 0;
}
