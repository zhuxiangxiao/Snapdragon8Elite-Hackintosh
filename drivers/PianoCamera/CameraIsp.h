// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoCamera software ISP: RAW10 MIPI-packed -> 8-bit sRGB / BGRA.
// Plain C (C99, C++ and Objective-C compatible), zero heap allocations (caller-supplied work buffer).
// Preserves legacy pianoIsp() for host/diagnostic compatibility and provides pianoIspPreviewBGRA()
// with black-level subtraction, 4096-entry sRGB LUT, highlight-excluded neutral-patch gray-world AWB
// with temporal EMA, calibrated row-normalized 3x3 CCMs (S5KJN1 / OV32D40), mid-luma AE with soft
// highlight rolloff, and post-demosaic 180-deg rotation for upside-down rear sensor mounting.
#pragma once
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct {
  float mean[3];      // the linear means above black before the gains (R, G, B)
  float gain[3];      // the white balance gains
  float digital;      // the digital gain
  uint32_t width, height;
} PianoIspStats;

typedef struct {
  uint32_t scale;     // 2x2 Bayer quads per output pixel axis (typically 2)
  uint32_t black;     // 10-bit black level (typically 64)
  int sensor;         // 1=rear (s5kjn1), 2=front (ov32d40), 0=identity CCM
  int rotate180;      // 1=rotate output 180 deg post-demosaic (rear), 0=upright (front)
  float targetLuma;   // linear target luma in [0.05..0.5], <=0 uses default 0.195 (~sRGB 121)
  float ccm[9];       // optional custom 3x3 row-major CCM; all-zero selects sensor default
} PianoIspConfig;

typedef struct {
  int initialized;
  float awbGain[3];
  float digitalGain;
  PianoIspStats stats;
} PianoIspState;

// One 10-bit pixel of a MIPI-packed RAW10 line.
static inline uint32_t pianoRaw10(const uint8_t *line, uint32_t x)
{
  const uint8_t *g = line + (size_t)(x / 4) * 5;
  const uint32_t k = x & 3u;
  return (uint32_t)g[k] << 2 | ((uint32_t)(g[4] >> (2 * k)) & 3u);
}

// The channel (0 R, 1 G, 2 B) at row y, column x (PianoCameraABI.h: 0 RGGB, 1 GRBG, 2 GBRG, 3 BGGR).
static inline int pianoBayerChannel(uint32_t bayer, uint32_t y, uint32_t x)
{
  static const int order[4][4] = {{0, 1, 1, 2}, {1, 0, 2, 1}, {1, 2, 0, 1}, {2, 1, 1, 0}};
  return order[bayer & 3u][(y & 1u) * 2 + (x & 1u)];
}

static inline uint8_t pianoSrgb8(float v)
{
  if (!(v > 0.f)) return 0;  // Also maps NaN to black before the integer conversion.
  if (v >= 1.f) return 255;
  const float s = v <= 0.0031308f ? 12.92f * v : 1.055f * powf(v, 1.f / 2.4f) - 0.055f;
  return (uint8_t)(s * 255.f + 0.5f);
}

static inline const uint8_t *pianoSrgbLut4096(void)
{
  static uint8_t lut[4097];
  static int ready = 0;
  static int initLock = 0;
  if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) {
    while (__atomic_test_and_set(&initLock, __ATOMIC_ACQUIRE)) {}
    if (!ready) {
      for (unsigned i = 0; i <= 4096u; ++i) lut[i] = pianoSrgb8((float)i / 4096.f);
      __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
    }
    __atomic_clear(&initLock, __ATOMIC_RELEASE);
  }
  return lut;
}

static inline uint8_t pianoSrgb8Fast(float v, const uint8_t *lut)
{
  if (!(v > 0.f)) return 0;
  if (v >= 1.f) return 255;
  const uint32_t idx = (uint32_t)(v * 4096.f + 0.5f);
  return lut[idx > 4096u ? 4096u : idx];
}

typedef struct {
  uint32_t width, height;
  size_t samples;  // elements in each output, with three channels per pixel
} PianoIspLayout;

static inline int pianoIspLayout(uint32_t width, uint32_t height, uint32_t stride, size_t rawBytes,
                                 uint32_t scale, PianoIspLayout *out)
{
  const uint64_t packed = (uint64_t)(width / 4) * 5;
  // Complete RAW10 groups per row and at least one complete output pixel.
  // Incomplete Bayer quads/scale blocks at the bottom or right are cropped.
  if (!out || !scale || (width & 3u) || scale > width / 2 || scale > height / 2 || packed > stride ||
      (uint64_t)stride * (height - 1) + packed > rawBytes) return -1;
  const uint32_t ow = width / 2 / scale, oh = height / 2 / scale;
  const uint64_t pixels = (uint64_t)ow * oh;
  if (pixels > UINT32_MAX || pixels > SIZE_MAX / 3 / sizeof(float)) return -1;
  out->width = ow;
  out->height = oh;
  out->samples = (size_t)pixels * 3;
  return 0;
}

// `workCount` is in floats and `rgbBytes` is in bytes. Returns -1 before accessing invalid buffers or geometry.
static inline int pianoIsp(const uint8_t *raw, size_t rawBytes, uint32_t width, uint32_t height, uint32_t stride,
                           uint32_t bayer, uint32_t black, uint32_t scale, float *work, size_t workCount,
                           uint8_t *rgb, size_t rgbBytes, PianoIspStats *st)
{
  PianoIspLayout layout;
  if (!raw || !work || !rgb || !st || bayer > 3 || black >= 1023 ||
      pianoIspLayout(width, height, stride, rawBytes, scale, &layout) ||
      workCount < layout.samples || rgbBytes < layout.samples) return -1;
  const uint32_t ow = layout.width, oh = layout.height;
  const float area = (float)((uint64_t)scale * scale);
  const float full = (float)(1023u - black);
  const uint8_t *lut = pianoSrgbLut4096();
  double sum[3] = {0, 0, 0};
  for (uint32_t oy = 0; oy < oh; ++oy)
    for (uint32_t ox = 0; ox < ow; ++ox) {
      float c[3] = {0, 0, 0};
      for (uint32_t qy = 0; qy < scale; ++qy) {
        const uint32_t y = (oy * scale + qy) * 2;
        const uint8_t *l0 = raw + (uint64_t)y * stride, *l1 = l0 + stride;
        for (uint32_t qx = 0; qx < scale; ++qx) {
          const uint32_t x = (ox * scale + qx) * 2;
          const uint32_t v[4] = {pianoRaw10(l0, x), pianoRaw10(l0, x + 1), pianoRaw10(l1, x), pianoRaw10(l1, x + 1)};
          for (uint32_t k = 0; k < 4; ++k) {
            const float a = v[k] > black ? (float)(v[k] - black) : 0.f;
            const int ch = pianoBayerChannel(bayer, k / 2, k % 2);
            c[ch] += ch == 1 ? a * 0.5f : a;
          }
        }
      }
      float *w = work + ((uint64_t)oy * ow + ox) * 3;
      for (int ch = 0; ch < 3; ++ch) {
        w[ch] = c[ch] / area;
        sum[ch] += w[ch];
      }
    }
  const uint64_t n = (uint64_t)ow * oh;
  for (int ch = 0; ch < 3; ++ch) st->mean[ch] = (float)(sum[ch] / n);
  for (int ch = 0; ch < 3; ++ch) {
    float g = st->mean[ch] > 0.01f ? st->mean[1] / st->mean[ch] : 1.f;
    st->gain[ch] = g < 0.25f ? 0.25f : g > 4.f ? 4.f : g;
  }
  st->gain[1] = 1.f;
  // the 99th percentile of luma after white balance, from a histogram of 1024 bins over full scale
  uint32_t hist[1024];
  memset(hist, 0, sizeof hist);
  for (uint64_t i = 0; i < n; ++i) {
    const float *w = work + i * 3;
    const float y = 0.2126f * w[0] * st->gain[0] + 0.7152f * w[1] + 0.0722f * w[2] * st->gain[2];
    uint32_t b = (uint32_t)(y / full * 1023.f);
    hist[b > 1023 ? 1023 : b]++;
  }
  const uint64_t at = n - n / 100;  // Nearest rank, ceil(0.99 * n).
  uint64_t acc = 0;
  uint32_t p99 = 1023;
  for (uint32_t b = 0; b < 1024; ++b)
    if ((acc += hist[b]) >= at) {
      p99 = b;
      break;
    }
  float k = 0.92f * 1023.f / (float)(p99 + 1);
  st->digital = k < 1.f ? 1.f : k > 16.f ? 16.f : k;
  for (uint64_t i = 0; i < n; ++i)
    for (int ch = 0; ch < 3; ++ch) rgb[i * 3 + ch] = pianoSrgb8Fast(work[i * 3 + ch] * st->gain[ch] * st->digital / full, lut);
  st->width = ow;
  st->height = oh;
  return 0;
}

// Default row-normalized D65 Color Correction Matrices (rows sum to 1.00 so neutral grays stay R=G=B).
static inline void pianoIspSelectCcm(const PianoIspConfig *cfg, float ccmOut[9])
{
  static const float kRearCcm[9] = {
    1.38f, -0.26f, -0.12f,
   -0.14f,  1.28f, -0.14f,
   -0.06f, -0.29f,  1.35f,
  };
  static const float kFrontCcm[9] = {
    1.32f, -0.22f, -0.10f,
   -0.12f,  1.25f, -0.13f,
   -0.08f, -0.24f,  1.32f,
  };
  static const float kIdCcm[9] = {
    1.f, 0.f, 0.f,
    0.f, 1.f, 0.f,
    0.f, 0.f, 1.f,
  };
  if (cfg && (cfg->ccm[0] != 0.f || cfg->ccm[4] != 0.f || cfg->ccm[8] != 0.f)) {
    memcpy(ccmOut, cfg->ccm, sizeof(float) * 9);
    return;
  }
  const float *src = (cfg && cfg->sensor == 1) ? kRearCcm : (cfg && cfg->sensor == 2) ? kFrontCcm : kIdCcm;
  memcpy(ccmOut, src, sizeof(float) * 9);
}

// Upgraded preview ISP directly writing 8-bit sRGB BGRA (with optional post-demosaic 180-deg rotation).
// Crops at most a few pixels cleanly when outW <= ow && outH <= oh (e.g. 816x459 -> 816x458 even output).
static inline int pianoIspPreviewBGRA(const uint8_t *raw, size_t rawBytes, uint32_t width, uint32_t height, uint32_t stride,
                                      uint32_t bayer, const PianoIspConfig *cfg, PianoIspState *state,
                                      float *work, size_t workCount, uint8_t *bgra, size_t bgraBytes,
                                      uint32_t bgraStride, uint32_t outW, uint32_t outH)
{
  const uint32_t scale = cfg && cfg->scale ? cfg->scale : 2u;
  const uint32_t black = cfg ? cfg->black : 64u;
  PianoIspLayout layout;
  if (!raw || !work || !bgra || bayer > 3 || black >= 1023 ||
      pianoIspLayout(width, height, stride, rawBytes, scale, &layout) ||
      workCount < layout.samples) return -1;
  const uint32_t ow = layout.width, oh = layout.height;
  if (!outW) outW = ow;
  if (!outH) outH = oh;
  if (outW > ow || outH > oh || bgraStride < (uint64_t)outW * 4u ||
      (uint64_t)bgraStride * outH > bgraBytes) return -1;

  const float full = (float)(1023u - black);
  const float area = (float)((uint64_t)scale * scale);
  const uint8_t *lut = pianoSrgbLut4096();
  const int bch[4] = {
    pianoBayerChannel(bayer, 0, 0), pianoBayerChannel(bayer, 0, 1),
    pianoBayerChannel(bayer, 1, 0), pianoBayerChannel(bayer, 1, 1),
  };

  double sumAll[3] = {0, 0, 0}, sumValid[3] = {0, 0, 0}, sumNeut[3] = {0, 0, 0};
  uint64_t countValid = 0, countNeut = 0;
  const float loThresh = 0.02f * full, hiThresh = 0.90f * full;

  if (scale == 2u) {
    for (uint32_t oy = 0; oy < oh; ++oy) {
      const uint8_t *r0 = raw + (uint64_t)(oy * 4u) * stride;
      const uint8_t *r1 = r0 + stride, *r2 = r1 + stride, *r3 = r2 + stride;
      float *wRow = work + (uint64_t)oy * ow * 3u;
      for (uint32_t ox = 0; ox < ow; ++ox) {
        const size_t goff = (size_t)ox * 5u;
        const uint8_t *g0 = r0 + goff, *g1 = r1 + goff, *g2 = r2 + goff, *g3 = r3 + goff;
        const uint32_t lsb0 = g0[4], lsb1 = g1[4], lsb2 = g2[4], lsb3 = g3[4];
        const uint32_t q[16] = {
          ((uint32_t)g0[0] << 2) | (lsb0 & 3u),        ((uint32_t)g0[1] << 2) | ((lsb0 >> 2) & 3u),
          ((uint32_t)g1[0] << 2) | (lsb1 & 3u),        ((uint32_t)g1[1] << 2) | ((lsb1 >> 2) & 3u),
          ((uint32_t)g0[2] << 2) | ((lsb0 >> 4) & 3u), ((uint32_t)g0[3] << 2) | ((lsb0 >> 6) & 3u),
          ((uint32_t)g1[2] << 2) | ((lsb1 >> 4) & 3u), ((uint32_t)g1[3] << 2) | ((lsb1 >> 6) & 3u),
          ((uint32_t)g2[0] << 2) | (lsb2 & 3u),        ((uint32_t)g2[1] << 2) | ((lsb2 >> 2) & 3u),
          ((uint32_t)g3[0] << 2) | (lsb3 & 3u),        ((uint32_t)g3[1] << 2) | ((lsb3 >> 2) & 3u),
          ((uint32_t)g2[2] << 2) | ((lsb2 >> 4) & 3u), ((uint32_t)g2[3] << 2) | ((lsb2 >> 6) & 3u),
          ((uint32_t)g3[2] << 2) | ((lsb3 >> 4) & 3u), ((uint32_t)g3[3] << 2) | ((lsb3 >> 6) & 3u),
        };
        uint32_t acc[3] = {0, 0, 0};
        for (unsigned j = 0; j < 16u; ++j) {
          const uint32_t val = q[j] > black ? (q[j] - black) : 0u;
          acc[bch[j & 3u]] += val;
        }
        const float r = (float)acc[0] * 0.25f;
        const float g = (float)acc[1] * 0.125f;
        const float b = (float)acc[2] * 0.25f;
        float *w = wRow + (size_t)ox * 3u;
        w[0] = r; w[1] = g; w[2] = b;
        sumAll[0] += r; sumAll[1] += g; sumAll[2] += b;
        if (g > loThresh && r < hiThresh && g < hiThresh && b < hiThresh) {
          sumValid[0] += r; sumValid[1] += g; sumValid[2] += b;
          ++countValid;
          if (r >= 0.5f * g && r <= 2.0f * g && b >= 0.5f * g && b <= 2.0f * g) {
            sumNeut[0] += r; sumNeut[1] += g; sumNeut[2] += b;
            ++countNeut;
          }
        }
      }
    }
  } else {
    for (uint32_t oy = 0; oy < oh; ++oy) {
      for (uint32_t ox = 0; ox < ow; ++ox) {
        float c[3] = {0, 0, 0};
        for (uint32_t qy = 0; qy < scale; ++qy) {
          const uint32_t y = (oy * scale + qy) * 2u;
          const uint8_t *l0 = raw + (uint64_t)y * stride, *l1 = l0 + stride;
          for (uint32_t qx = 0; qx < scale; ++qx) {
            const uint32_t x = (ox * scale + qx) * 2u;
            const uint32_t v[4] = {pianoRaw10(l0, x), pianoRaw10(l0, x + 1u), pianoRaw10(l1, x), pianoRaw10(l1, x + 1u)};
            for (uint32_t k = 0; k < 4u; ++k) {
              const float a = v[k] > black ? (float)(v[k] - black) : 0.f;
              const int ch = bch[k];
              c[ch] += ch == 1 ? a * 0.5f : a;
            }
          }
        }
        const float r = c[0] / area, g = c[1] / area, b = c[2] / area;
        float *w = work + ((uint64_t)oy * ow + ox) * 3u;
        w[0] = r; w[1] = g; w[2] = b;
        sumAll[0] += r; sumAll[1] += g; sumAll[2] += b;
        if (g > loThresh && r < hiThresh && g < hiThresh && b < hiThresh) {
          sumValid[0] += r; sumValid[1] += g; sumValid[2] += b;
          ++countValid;
          if (r >= 0.5f * g && r <= 2.0f * g && b >= 0.5f * g && b <= 2.0f * g) {
            sumNeut[0] += r; sumNeut[1] += g; sumNeut[2] += b;
            ++countNeut;
          }
        }
      }
    }
  }

  const uint64_t n = (uint64_t)ow * oh;
  PianoIspStats localStats;
  memset(&localStats, 0, sizeof localStats);
  for (int ch = 0; ch < 3; ++ch) localStats.mean[ch] = (float)(sumAll[ch] / (double)n);

  const int useValid = countValid >= n / 20u;
  const int useNeut = countNeut >= n / 40u;
  const double *awbAll = useValid ? sumValid : sumAll;
  float candGain[3] = {1.f, 1.f, 1.f};
  for (int ch = 0; ch < 3; ch += 2) {
    float gGlobal = awbAll[ch] > 0.01 ? (float)(awbAll[1] / awbAll[ch]) : 1.f;
    float gRatio = gGlobal;
    if (useNeut && sumNeut[ch] > 0.01) {
      const float gNeut = (float)(sumNeut[1] / sumNeut[ch]);
      gRatio = 0.70f * gNeut + 0.30f * gGlobal;
    }
    if (gRatio < 0.35f) gRatio = 0.35f;
    if (gRatio > 3.20f) gRatio = 3.20f;
    candGain[ch] = gRatio;
  }
  if (state && state->initialized) {
    localStats.gain[0] = 0.30f * candGain[0] + 0.70f * state->awbGain[0];
    localStats.gain[1] = 1.f;
    localStats.gain[2] = 0.30f * candGain[2] + 0.70f * state->awbGain[2];
  } else {
    localStats.gain[0] = candGain[0];
    localStats.gain[1] = 1.f;
    localStats.gain[2] = candGain[2];
  }

  // Luma histogram & mean for damped mid-luma AE + highlight preservation.
  uint32_t hist[1024];
  memset(hist, 0, sizeof hist);
  double ySum = 0.0;
  const float wR = 0.2126f * localStats.gain[0], wG = 0.7152f, wB = 0.0722f * localStats.gain[2];
  for (uint64_t i = 0; i < n; ++i) {
    const float *w = work + i * 3u;
    const float y = (wR * w[0] + wG * w[1] + wB * w[2]) / full;
    ySum += (double)y;
    const int bi = (int)(y * 1023.f);
    hist[bi < 0 ? 0 : bi > 1023 ? 1023 : bi]++;
  }
  const float meanY = (float)(ySum / (double)n);
  const uint64_t at = n - n / 100u;
  uint64_t accH = 0;
  uint32_t p99 = 1023;
  for (uint32_t b = 0; b < 1024u; ++b)
    if ((accH += hist[b]) >= at) {
      p99 = b;
      break;
    }
  const float targetLuma = (cfg && cfg->targetLuma > 0.05f && cfg->targetLuma <= 0.5f) ? cfg->targetLuma : 0.195f;
  float candDigital = meanY > 0.005f ? (targetLuma / meanY) : 2.0f;
  const float p99Lin = (float)(p99 + 1u) / 1024.f;
  const float hiCap = 1.15f / p99Lin;
  if (candDigital > hiCap) candDigital = hiCap;
  if (candDigital < 1.0f) candDigital = 1.0f;
  if (candDigital > 4.0f) candDigital = 4.0f;

  if (state && state->initialized) {
    localStats.digital = 0.35f * candDigital + 0.65f * state->digitalGain;
  } else {
    localStats.digital = candDigital;
  }

  float ccm[9];
  pianoIspSelectCcm(cfg, ccm);
  const float s0 = localStats.gain[0] * localStats.digital / full;
  const float s1 = localStats.gain[1] * localStats.digital / full;
  const float s2 = localStats.gain[2] * localStats.digital / full;
  const float m00 = ccm[0] * s0, m01 = ccm[1] * s1, m02 = ccm[2] * s2;
  const float m10 = ccm[3] * s0, m11 = ccm[4] * s1, m12 = ccm[5] * s2;
  const float m20 = ccm[6] * s0, m21 = ccm[7] * s1, m22 = ccm[8] * s2;

  const int rot = cfg && cfg->rotate180;
  for (uint32_t oy = 0; oy < outH; ++oy) {
    const uint32_t dstY = rot ? (outH - 1u - oy) : oy;
    uint8_t *dstRow = bgra + (size_t)dstY * bgraStride;
    const float *wRow = work + (uint64_t)oy * ow * 3u;
    for (uint32_t ox = 0; ox < outW; ++ox) {
      const float *w = wRow + (size_t)ox * 3u;
      float r = m00 * w[0] + m01 * w[1] + m02 * w[2];
      float g = m10 * w[0] + m11 * w[1] + m12 * w[2];
      float b = m20 * w[0] + m21 * w[1] + m22 * w[2];
      if (r > 0.80f) { const float t = r - 0.80f; r = 0.80f + (0.20f * t) / (0.20f + t); }
      if (g > 0.80f) { const float t = g - 0.80f; g = 0.80f + (0.20f * t) / (0.20f + t); }
      if (b > 0.80f) { const float t = b - 0.80f; b = 0.80f + (0.20f * t) / (0.20f + t); }
      const uint32_t dstX = rot ? (outW - 1u - ox) : ox;
      uint8_t *px = dstRow + (size_t)dstX * 4u;
      px[0] = pianoSrgb8Fast(b, lut);
      px[1] = pianoSrgb8Fast(g, lut);
      px[2] = pianoSrgb8Fast(r, lut);
      px[3] = 255u;
    }
  }

  localStats.width = outW;
  localStats.height = outH;
  if (state) {
    state->initialized = 1;
    state->awbGain[0] = localStats.gain[0];
    state->awbGain[1] = 1.f;
    state->awbGain[2] = localStats.gain[2];
    state->digitalGain = localStats.digital;
    state->stats = localStats;
  }
  return 0;
}

// A box-averaged thumbnail of an RGB image (tw x th, RGB bytes).
static inline void pianoThumb(const uint8_t *rgb, uint32_t w, uint32_t h, uint32_t tw, uint32_t th, uint8_t *out)
{
  const uint64_t pixels = (uint64_t)w * h;
  if (!rgb || !out || !pixels || pixels > SIZE_MAX / 3 || pixels > UINT64_MAX / 255 ||
      (uint64_t)tw * th > SIZE_MAX / 3) return;
  for (uint32_t ty = 0; ty < th; ++ty)
    for (uint32_t tx = 0; tx < tw; ++tx) {
      const uint32_t x0 = (uint64_t)tx * w / tw, x1 = (uint64_t)(tx + 1) * w / tw,
                     y0 = (uint64_t)ty * h / th, y1 = (uint64_t)(ty + 1) * h / th;
      uint64_t s[3] = {0, 0, 0}, c = 0;
      for (uint32_t y = y0; y < y1; ++y)
        for (uint32_t x = x0; x < x1; ++x, ++c)
          for (int ch = 0; ch < 3; ++ch) s[ch] += rgb[((uint64_t)y * w + x) * 3 + ch];
      for (int ch = 0; ch < 3; ++ch) out[((uint64_t)ty * tw + tx) * 3 + ch] = (uint8_t)(c ? s[ch] / c : 0);
    }
}
