// SPDX-License-Identifier: GPL-3.0-or-later

// Run the guest callbacks against a decoder that withholds every frame
// until a drain. No firmware, Android codec or display is involved.
#include "../../kernel/avc.cpp"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {
using namespace idroid::avc;

enum Sample { Unmarked, Key, Delta, Partial, Dependent };
Ref notSync = &notSync, partial = &partial, depends = &depends, cfFalse = &cfFalse;
unsigned opens, emitted, nextTag, lastTag;

Ref resolve(Ref, const char* name) {
  if (!strcmp(name, "CMBaseObjectGetDerivedStorage"))
    return reinterpret_cast<Ref>(+[](Ref obj) { return static_cast<Video*>(obj); });
  if (!strcmp(name, "CMSampleBufferGetSampleAttachmentsArray"))
    return reinterpret_cast<Ref>(+[](Ref s, uint8_t create) -> Ref {
      assert(!create);
      return *static_cast<Sample*>(s) == Unmarked ? nullptr : s;
    });
  if (!strcmp(name, "CFArrayGetCount")) return reinterpret_cast<Ref>(+[](Ref) { return 1L; });
  if (!strcmp(name, "CFArrayGetValueAtIndex")) return reinterpret_cast<Ref>(+[](Ref s, long) { return s; });
  if (!strcmp(name, "kCMSampleAttachmentKey_NotSync")) return &notSync;
  if (!strcmp(name, "kCMSampleAttachmentKey_PartialSync")) return &partial;
  if (!strcmp(name, "kCMSampleAttachmentKey_DependsOnOthers")) return &depends;
  if (!strcmp(name, "kCFBooleanFalse")) return &cfFalse;
  if (!strcmp(name, "CFDictionaryGetValue"))
    return reinterpret_cast<Ref>(+[](Ref dict, Ref key) -> Ref {
      auto s = *static_cast<Sample*>(dict);
      if (s == Key && key == notSync) return cfFalse;
      if ((s == Delta && key == notSync) || (s == Partial && key == partial) ||
          (s == Dependent && key == depends)) return dict;
      return nullptr;
    });
  // No out-of-band codec configuration. sendRecord probes the remaining
  // symbols for availability but never calls them when there are no atoms.
  if (!strcmp(name, "CMFormatDescriptionGetExtension"))
    return reinterpret_cast<Ref>(+[](Ref, Ref) -> Ref { return nullptr; });
  return &cfFalse;
}

void seek(unsigned codec, bool preview, Sample after, unsigned expected) {
  opens = emitted = nextTag = lastTag = 0;
  Video v{};
  v.fd = 1;
  v.codec = codec;
  v.format = &v;
  v.api.malloc = malloc;
  v.api.free = free;
  v.api.CFRelease = [](Ref) {};
  v.api.open = [](const char*, int) { ++opens; return 2; };
  v.api.close = [](int) { return 0; };
  v.api.send = [](int, const void*, Size n, int) { return static_cast<long>(n); };
  v.api.read = [](int, void* dst, Size n) {
    // Configuration and ordinary replies return zero. A drain returns
    // the pending tags, each followed by a 2x2 NV12 image, then zero.
    memset(dst, 0, n);
    if (n == 4 && nextTag && nextTag <= lastTag)
      static_cast<uint8_t*>(dst)[3] = static_cast<uint8_t>(nextTag++);
    return static_cast<long>(n);
  };
  v.api.CMVideoFormatDescriptionGetDimensions = [](Ref) { return Dimensions{2, 2}; };
  v.api.CMSampleBufferGetDataBuffer = [](Ref s) { return s; };
  v.api.CMBlockBufferGetDataLength = [](Ref) { return 1UL; };
  v.api.CMBlockBufferCopyDataBytes = [](Ref s, Size, Size, Ref b) {
    *static_cast<uint8_t*>(b) = *static_cast<Sample*>(s);
    return 0;
  };
  v.api.VTDecoderSessionEmitDecodedFrame = [](Ref, Ref, int rc, unsigned, Ref) { ++emitted; return rc; };
  assert(v.configure());
  auto push = [&](Sample s) { return decode(&v, &v, &s, kDoNotOutput, nullptr); };
  auto drain = [&]() {
    nextTag = 1;
    lastTag = v.submitted;
    assert(finish(&v) == 0 && v.fd < 0);
  };
  assert(push(Unmarked) == 0);
  if (!preview) assert(push(Delta) == 0);
  unsigned before = v.submitted;
  drain();
  assert(emitted == before);
  if (expected) {
    assert(push(after) == 0 && opens == 1 && v.submitted == expected);
    drain();
    assert(emitted == before + 1);  // no callback for a replayed preview
  } else {
    assert(push(after) == kFailed && opens == 0);
  }
  finalize(&v);
}
// Run the iOS parameter-set and sample conversions without a system codec.
struct Format {
  int length;
  std::vector<std::vector<uint8_t>> sets;
};
Size parameterBytes;
bool parameters(Video& v, Format& f) {
  v.format = &f;
  v.api.getParameterSet = [](Ref p, Size i, const uint8_t** data, Size* size, Size* count, int* length) {
    auto& format = *static_cast<Format*>(p);
    if (i >= format.sets.size()) return -1;
    *length = format.length;
    *count = format.sets.size();
    *data = format.sets[i].data();
    *size = format.sets[i].size();
    return 0;
  };
  v.api.send = [](int, const void*, Size n, int) { parameterBytes += n; return static_cast<long>(n); };
  parameterBytes = 0;
  return v.sendParameters();
}

void lengths(unsigned codec, int length) {
  Video v{};
  v.codec = codec;
  v.api.malloc = malloc;
  v.api.free = free;
  v.api.CMBlockBufferCopyDataBytes = [](Ref src, Size, Size n, Ref dst) {
    memcpy(dst, src, n);
    return 0;
  };
  bool hevc = codec == kHevc;
  Format f{length, {{0x67, 1}, {0x68, 1}, {0x67, 1}}};
  if (hevc) f.sets = {{0x40, 1, 1}, {0x42, 1, 2}, {0x44, 1, 3}, {0x4e, 1, 4}, {0x42, 1, 2}};
  assert(parameters(v, f) && parameterBytes == (hevc ? 21 : 12));
  f.sets.back().back()++;
  assert(!parameters(v, f) && parameterBytes == 0);
  f.sets.pop_back();
  assert(parameters(v, f));
  std::vector<uint8_t> src, expected;
  for (unsigned size : {3u, length == 1 ? 255u : 513u}) {
    for (int i = length - 1; i >= 0; --i) src.push_back(static_cast<uint8_t>(size >> (8 * i)));
    std::vector<uint8_t> nal(size, 1);
    nal[0] = hevc ? 0x26 : 0x65;
    src.insert(src.end(), nal.begin(), nal.end());
    expected.insert(expected.end(), {0, 0, 0, 1});
    expected.insert(expected.end(), nal.begin(), nal.end());
  }
  auto convert = [&] {
    Size n = src.size();
    Picture picture = Picture::Other;
    unsigned temporal = 0;
    if (copySample(v, src.data(), n) || !annexB(v.bytes, n, hevc, picture, temporal)) return false;
    assert(picture == Picture::Idr && temporal == (hevc ? 1u : 0u));
    assert(n == expected.size() && !memcmp(v.bytes, expected.data(), n));
    return true;
  };
  assert(convert());
  auto storage = v.bytes;
  assert(convert() && v.bytes == storage);
  src.pop_back();
  assert(!convert());
  src.assign(length, 0);
  assert(!convert());
  if (length == 1) {
    src.assign(kMaxBytes / 2, 1);
    Size n = src.size();
    assert(copySample(v, src.data(), n) == kBadData);
  }
  free(v.bytes);
}
}  // namespace

int main() {
  active.resolve = reinterpret_cast<uintptr_t>(resolve);
  for (unsigned codec : {kAvc, kHevc}) {
    for (int length : {1, 2, 4}) lengths(codec, length);
    Video v{};
    v.codec = codec;
    Format invalid{3, {{0x67, 1}, {0x68, 1}}};
    assert(!parameters(v, invalid));
  }
  puts("ok AVC/HEVC lengths and repeated parameter sets");
  for (unsigned codec : {kVp9, kAv1}) {
    seek(codec, false, Key, 1);
    seek(codec, false, Unmarked, 1);
    for (Sample s : {Delta, Partial, Dependent}) seek(codec, false, s, 0);
    seek(codec, true, Key, 1);
    seek(codec, true, Delta, 2);
    seek(codec, true, Unmarked, 2);
  }
  puts("ok packet seek after drain");
}
