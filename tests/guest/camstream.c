// SPDX-License-Identifier: GPL-3.0-or-later

// /dev/idroid-camera-telephoto-stream: read preview frames from the phone's telephoto
// straight from the kernel device (the camera provider's path, without AVFoundation).
// The device sends four u32 dimensions (preview w, h, still w, h), then frames of
// 1-byte tag + 8-byte timestamp + NV12; reports each frame's luma statistics.
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int fail(const char* msg) {
  fprintf(stderr, "camstream: FAIL %s (errno=%d)\n", msg, errno);
  return 1;
}

int main(int argc, char** argv) {
  const char* dev = argc > 1 ? argv[1] : "/dev/idroid-camera-telephoto-stream";
  struct stat st;
  if (stat(dev, &st) != 0) return fail("stat");
  if (!S_ISCHR(st.st_mode)) return fail("not a char device");
  int fd = open(dev, O_RDWR | O_CLOEXEC);
  if (fd < 0) return fail("open");

  uint32_t dims[4];
  size_t got = 0;
  while (got < sizeof dims) {
    ssize_t r = read(fd, (uint8_t*)dims + got, sizeof dims - got);
    if (r <= 0) return fail("dimensions read");
    got += (size_t)r;
  }
  uint32_t pw = dims[0], ph = dims[1], sw = dims[2], sh = dims[3];
  printf("camstream: %s preview %ux%u still %ux%u\n", dev, pw, ph, sw, sh);
  if (pw < 16 || ph < 16 || pw > 4096 || ph > 4096) return fail("bad preview size");

  size_t max_payload = (size_t)(pw * ph > sw * sh ? pw * ph : sw * sh) * 3 / 2;
  uint8_t* buf = malloc(9 + max_payload);
  if (!buf) return fail("malloc");
  int frames = 0;
  for (int i = 0; i < 5; i++) {
    size_t need = 9 + (size_t)pw * ph * 3 / 2;
    got = 0;
    while (got < need) {
      ssize_t r = read(fd, buf + got, need - got);
      if (r <= 0) break;
      got += (size_t)r;
    }
    if (got < need) {
      printf("camstream: frame %d incomplete (%zu/%zu)\n", i, got, need);
      break;
    }
    uint8_t tag = buf[0];
    int64_t ts = 0;
    memcpy(&ts, buf + 1, 8);
    const uint8_t* y = buf + 9;
    double sum = 0, sq = 0;
    int n = 0;
    for (uint32_t row = 0; row < ph; row += 16) {
      for (uint32_t col = 0; col < pw; col += 16) {
        double v = y[(size_t)row * pw + col];
        sum += v;
        sq += v * v;
        n++;
      }
    }
    double mean = n ? sum / n : 0, var = n ? sq / n - mean * mean : 0;
    printf("camstream: frame %d tag=%u ts=%lld mean=%.1f std=%.1f\n", i, tag,
           (long long)ts, mean, sqrt(var > 0 ? var : 0));
    frames++;
  }
  close(fd);
  free(buf);
  if (frames < 1) {
    printf("camstream: RESULT FAIL no frames\n");
    return 1;
  }
  printf("camstream: RESULT OK %d frames\n", frames);
  printf("done\n");
  return 0;
}
