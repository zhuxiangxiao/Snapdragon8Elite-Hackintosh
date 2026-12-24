// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Output-only geometry, pixel format negotiation (32BGRA / 420v / 420f at 15..30 fps), and pacing.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum {
  kPianoNativeFps = 15,
  kPianoCompatMaxFps = 30,
  kPianoCompatWidth = 640,
  kPianoCompatHeight = 480,
  kPianoHdWidth = 1280,
  kPianoHdHeight = 720,
};
enum { kPianoOutputFormatCount = 7 };
enum {
  kPianoFourccBGRA = 0x42475241u,   // 'BGRA'
  kPianoFourcc420v = 0x34323076u,   // '420v'
  kPianoFourcc420f = 0x34323066u,   // '420f'
};
#define PIANO_OUTPUT_MAX_SOURCE_AGE_NS UINT64_C(250000000)

// Buffers a client may hold from one delivery pool at once. VideoToolbox H.264 holds ~15 inputs before emitting.
enum { kPianoDeliveryBuffers = 24 };

typedef struct {
  uint32_t width, height;
  int minFps, maxFps;
  uint32_t fourcc;
} PianoOutputFormat;

typedef struct {
  uint32_t x, y, width, height;
} PianoOutputRect;

static inline PianoOutputFormat pianoOutputFormat(uint32_t nativeWidth, uint32_t nativeHeight, unsigned index)
{
  PianoOutputFormat f = {nativeWidth, nativeHeight, kPianoNativeFps, kPianoCompatMaxFps, kPianoFourccBGRA};
  switch (index) {
  case 0: break;
  case 1: f.width = kPianoCompatWidth; f.height = kPianoCompatHeight; f.fourcc = kPianoFourcc420v; break;
  case 2: f.width = kPianoCompatWidth; f.height = kPianoCompatHeight; f.fourcc = kPianoFourcc420f; break;
  case 3: f.width = kPianoCompatWidth; f.height = kPianoCompatHeight; f.fourcc = kPianoFourccBGRA; break;
  case 4: f.width = kPianoHdWidth;     f.height = kPianoHdHeight;     f.fourcc = kPianoFourcc420v; break;
  case 5: f.width = kPianoHdWidth;     f.height = kPianoHdHeight;     f.fourcc = kPianoFourcc420f; break;
  case 6: f.width = kPianoHdWidth;     f.height = kPianoHdHeight;     f.fourcc = kPianoFourccBGRA; break;
  default: break;
  }
  return f;
}

static inline int pianoOutputDurationValid(unsigned index, int64_t value, int32_t timescale)
{
  if (index >= kPianoOutputFormatCount || value <= 0 || timescale <= 0) return 0;
  return (__int128)value * kPianoCompatMaxFps >= timescale && (__int128)value * kPianoNativeFps <= timescale;
}

static inline int pianoOutputDurationPositive(int64_t value, int32_t timescale)
{
  return value > 0 && timescale > 0;
}

static inline int pianoOutputCompareDurations(int64_t v1, int32_t t1, int64_t v2, int32_t t2)
{
  const __int128 lhs = (__int128)v1 * t2;
  const __int128 rhs = (__int128)v2 * t1;
  return lhs < rhs ? -1 : (lhs > rhs ? 1 : 0);
}

static inline void pianoOutputClampDuration(int64_t *value, int32_t *timescale)
{
  if (!value || !timescale || !pianoOutputDurationPositive(*value, *timescale)) return;
  if ((__int128)*value * kPianoCompatMaxFps < *timescale) {
    *value = 1;
    *timescale = kPianoCompatMaxFps;
  } else if ((__int128)*value * kPianoNativeFps > *timescale) {
    *value = 1;
    *timescale = kPianoNativeFps;
  }
}

static inline int pianoOutputSourceFresh(uint64_t now, uint64_t source)
{
  return source && now >= source && now - source <= PIANO_OUTPUT_MAX_SOURCE_AGE_NS;
}

// Fit the entire source, rounding at most half a pixel, then center black letterboxing.
static inline PianoOutputRect pianoOutputFit(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh)
{
  PianoOutputRect r = {0, 0, 0, 0};
  if (!sw || !sh || !dw || !dh) return r;
  if ((uint64_t)dw * sh <= (uint64_t)dh * sw) {
    r.width = dw;
    r.height = (uint32_t)(((uint64_t)sh * dw + sw / 2) / sw);
    if (!r.height) r.height = 1;
  } else {
    r.height = dh;
    r.width = (uint32_t)(((uint64_t)sw * dh + sh / 2) / sh);
    if (!r.width) r.width = 1;
  }
  r.x = (dw - r.width) / 2;
  r.y = (dh - r.height) / 2;
  return r;
}

static inline int pianoOutputRowsValid(size_t stride, uint64_t rowBytes, uint32_t height)
{
  return rowBytes && rowBytes <= stride && height && stride <= SIZE_MAX / height;
}

// Source is immutable BGRA. Pixel-center nearest sampling avoids any temporary frame allocation.
static inline int pianoOutputScaleBGRA(const uint8_t *src, uint32_t sw, uint32_t sh, size_t ss,
                                       uint8_t *dst, uint32_t dw, uint32_t dh, size_t ds)
{
  if (!src || !dst || !pianoOutputRowsValid(ss, (uint64_t)sw * 4, sh) ||
      !pianoOutputRowsValid(ds, (uint64_t)dw * 4, dh)) return 0;
  const PianoOutputRect r = pianoOutputFit(sw, sh, dw, dh);
  if (sw == dw && sh == dh) {
    for (uint32_t y = 0; y < dh; ++y) memcpy(dst + y * ds, src + y * ss, (size_t)dw * 4);
    return 1;
  }
  for (uint32_t y = 0; y < dh; ++y) {
    uint8_t *row = dst + y * ds;
    for (size_t x = 0; x < dw; ++x) {
      row[x * 4] = row[x * 4 + 1] = row[x * 4 + 2] = 0;
      row[x * 4 + 3] = 255;
    }
    if (y < r.y || y >= r.y + r.height) continue;
    const uint32_t sy = (uint32_t)(((uint64_t)(y - r.y) * sh + sh / 2) / r.height);
    for (uint32_t x = 0; x < r.width; ++x) {
      const uint32_t sx = (uint32_t)(((uint64_t)x * sw + sw / 2) / r.width);
      memcpy(row + (size_t)(r.x + x) * 4, src + sy * ss + (size_t)sx * 4, 4);
    }
  }
  return 1;
}

static inline uint8_t pianoClampU8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

// BT.709 video-range NV12 (16..235 Y, 16..240 UV).
static inline int pianoOutputBGRAto420v(const uint8_t *src, uint32_t w, uint32_t h, size_t ss,
                                       uint8_t *ys, size_t yStride, uint8_t *uv, size_t uvStride)
{
  if (!src || !ys || !uv || (w & 1) || (h & 1) || !pianoOutputRowsValid(ss, (uint64_t)w * 4, h) ||
      !pianoOutputRowsValid(yStride, w, h) || !pianoOutputRowsValid(uvStride, w, h / 2)) return 0;
  for (uint32_t y = 0; y < h; y += 2) {
    for (uint32_t x = 0; x < w; x += 2) {
      int r = 0, g = 0, b = 0;
      for (unsigned dy = 0; dy < 2; ++dy) {
        for (unsigned dx = 0; dx < 2; ++dx) {
          const uint8_t *p = src + (y + dy) * ss + (size_t)(x + dx) * 4;
          ys[(y + dy) * yStride + x + dx] =
              (uint8_t)(16 + (11966 * p[2] + 40254 * p[1] + 4064 * p[0] + 32768) / 65536);
          b += p[0]; g += p[1]; r += p[2];
        }
      }
      uint8_t *chroma = uv + (y / 2) * uvStride + x;
      chroma[0] = (uint8_t)((128 * 262144 - 6596 * r - 22188 * g + 28784 * b + 131072) / 262144);
      chroma[1] = (uint8_t)((128 * 262144 + 28784 * r - 26145 * g - 2639 * b + 131072) / 262144);
    }
  }
  return 1;
}

// BT.709 full-range NV12 (0..255 Y, 0..255 UV) for Vision / RecognizeMe / AVFoundation full-range clients.
static inline int pianoOutputBGRAto420f(const uint8_t *src, uint32_t w, uint32_t h, size_t ss,
                                       uint8_t *ys, size_t yStride, uint8_t *uv, size_t uvStride)
{
  if (!src || !ys || !uv || (w & 1) || (h & 1) || !pianoOutputRowsValid(ss, (uint64_t)w * 4, h) ||
      !pianoOutputRowsValid(yStride, w, h) || !pianoOutputRowsValid(uvStride, w, h / 2)) return 0;
  for (uint32_t y = 0; y < h; y += 2) {
    for (uint32_t x = 0; x < w; x += 2) {
      int r = 0, g = 0, b = 0;
      for (unsigned dy = 0; dy < 2; ++dy) {
        for (unsigned dx = 0; dx < 2; ++dx) {
          const uint8_t *p = src + (y + dy) * ss + (size_t)(x + dx) * 4;
          ys[(y + dy) * yStride + x + dx] =
              pianoClampU8((13933 * p[2] + 46871 * p[1] + 4732 * p[0] + 32768) / 65536);
          b += p[0]; g += p[1]; r += p[2];
        }
      }
      uint8_t *chroma = uv + (y / 2) * uvStride + x;
      chroma[0] = pianoClampU8((128 * 262144 - 7509 * r - 25259 * g + 32768 * b + 131072) / 262144);
      chroma[1] = pianoClampU8((128 * 262144 + 32768 * r - 29763 * g - 3005 * b + 131072) / 262144);
    }
  }
  return 1;
}

static inline uint32_t pianoOutputDiscontinuity(int configurationChanged, uint64_t lastPresentationNs,
                                                uint64_t presentationNs, uint64_t intervalNs)
{
  if (configurationChanged) return 1;
  if (!lastPresentationNs || presentationNs <= lastPresentationNs) return 0;
  return intervalNs <= UINT64_MAX - PIANO_OUTPUT_MAX_SOURCE_AGE_NS && presentationNs - lastPresentationNs > PIANO_OUTPUT_MAX_SOURCE_AGE_NS + intervalNs;
}
