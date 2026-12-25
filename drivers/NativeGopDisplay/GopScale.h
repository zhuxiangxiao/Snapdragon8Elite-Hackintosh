// SPDX-License-Identifier: BSD-2-Clause-Patent
// Source/destination validation, presentation policy and integer bilinear CPU fallback.
#pragma once
#include "GopCompose.h"

namespace gopscale {

using gopcompose::BaseGeometry;
using gopcompose::Plan;
using gopcompose::Rect;
using gopcompose::RowSource;
using gopcompose::Tables;

inline BaseGeometry resolve(BaseGeometry g, uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh)
{
  if (g.source.empty()) g.source = gopcompose::makeRect(0, 0, sw, sh);
  else g.source = gopcompose::intersect(g.source, gopcompose::makeRect(0, 0, sw, sh));
  if (g.destination.empty()) g.destination = gopcompose::panelRect(dw, dh);
  else g.destination = gopcompose::intersect(g.destination, gopcompose::panelRect(dw, dh));
  if (g.source.empty() || g.destination.empty()) return {};
  return g;
}

inline bool identity(const BaseGeometry &g, uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh)
{
  return sw >= dw && sh >= dh && g.source == gopcompose::panelRect(dw, dh) && g.destination == g.source;
}

inline Rect mapSourceRect(const Rect &src, const BaseGeometry &g, const Rect &whole)
{
  if (src.empty() || g.source.empty() || g.destination.empty())
    return {};
  const Rect s = gopcompose::intersect(src, g.source);
  if (s.empty())
    return {};
  const int64_t x0 = int64_t(g.destination.x) +
                     (int64_t(s.x - g.source.x) * g.destination.w) / g.source.w;
  const int64_t y0 = int64_t(g.destination.y) +
                     (int64_t(s.y - g.source.y) * g.destination.h) / g.source.h;
  const int64_t x1 = int64_t(g.destination.x) +
                     (int64_t(s.right() - g.source.x) * g.destination.w + g.source.w - 1) / g.source.w;
  const int64_t y1 = int64_t(g.destination.y) +
                     (int64_t(s.bottom() - g.source.y) * g.destination.h + g.source.h - 1) / g.source.h;
  // Pad by 1 px for the bilinear filter footprint, then clamp to destination and panel.
  const Rect mapped = gopcompose::makeRect(x0 - 1, y0 - 1, x1 + 1, y1 + 1);
  return gopcompose::intersect(gopcompose::intersect(mapped, g.destination), whole);
}

inline Plan plan(const gopcompose::PanelState &panel, const gopcompose::Job &job,
                 const BaseGeometry &geometry, const Rect &cursor, const Rect &whole,
                 bool scaled, bool flipEnabled, bool retryPending, bool damageOk, bool hwCursorOk = false)
{
  if (!scaled)
    return gopcompose::planJob(panel, job, cursor, whole, damageOk, hwCursorOk);
  // A refresh of an already-presented hardware-scaled surface needs no copy or cache clean.
  // A newer frame delayed by a GPU fence timeout (retryPending) still retries hardware scanout.
  if (panel.flipped && job.refresh && !retryPending)
    return Plan{};
  Plan draw;
  if (job.kind == gopcompose::Job::kNone)
    return draw;
  const bool fullJob = job.kind == gopcompose::Job::kFull;
  if (fullJob || panel.flipped || (!panel.current && job.base) || retryPending) {
    if (panel.flipped && !fullJob && !retryPending) {
      if (hwCursorOk) {
        draw.onlyHwCursor = true;
        draw.rect[0] = whole;
        draw.count = 1;
        draw.full = true;
        draw.bootBack = true;
        return draw;
      }
      if (cursor.empty())
        return draw;
    }
    const bool canFlip = flipEnabled && job.base && (cursor.empty() || hwCursorOk) && geometry.destination == whole;
    // Try DPU scaling on swaps and post-fence-timeout retries, never on post-fallback VBL refreshes.
    if (canFlip && ((!job.refresh && job.flip && fullJob) || (job.refresh && retryPending))) {
      draw.tryFlip = true;
      draw.tryHwCursor = hwCursorOk && !cursor.empty();
    }
    draw.cursorForced = (job.flip || (flipEnabled && retryPending)) && !cursor.empty() && !hwCursorOk;
    if (damageOk && !draw.tryFlip && !draw.tryHwCursor && fullJob && !job.frameAll &&
        panel.current && !panel.flipped && !retryPending && job.base && !job.refresh &&
        !geometry.source.empty() && !geometry.destination.empty()) {
      draw.damage = true;
      draw.frameRect = mapSourceRect(job.frameDamage, geometry, whole);
      gopcompose::addRect(draw, draw.frameRect);
      if (job.overlayChanged || !(panel.cursor == cursor)) {
        const gopcompose::Damage d = gopcompose::cursorDamage(panel.cursor, cursor);
        for (unsigned i = 0; i < d.count; ++i)
          gopcompose::addRect(draw, d.rect[i]);
      }
      return draw;
    }
    draw.rect[0] = whole;
    draw.count = 1;
    draw.full = true;
    draw.bootBack = job.flip || panel.flipped || (flipEnabled && retryPending);
    return draw;
  }
  const gopcompose::Damage damage = gopcompose::cursorDamage(panel.cursor, cursor);
  draw.count = damage.count;
  for (unsigned i = 0; i < damage.count; ++i)
    draw.rect[i] = damage.rect[i];
  return draw;
}

struct Axis {
  uint32_t lo = 0, hi = 0, weight = 0;
};

inline Axis axis(int32_t d, int32_t origin, int32_t length, int32_t start, int32_t count)
{
  const int64_t p = (int64_t(d - origin) * 2 + 1) * count * 256 / (int64_t(length) * 2) - 128;
  if (p <= 0)
    return {uint32_t(start), uint32_t(start), 0};
  if (p >= int64_t(count - 1) * 256)
    return {uint32_t(start + count - 1), uint32_t(start + count - 1), 0};
  const uint32_t lo = uint32_t(start + p / 256);
  return {lo, lo + 1, uint32_t(p & 255)};
}

inline uint32_t lerp(uint32_t a, uint32_t b, uint32_t w)
{
  const uint32_t rb = ((((a & 0x00ff00ffu) * (256 - w) + (b & 0x00ff00ffu) * w + 0x00800080u) >> 8) & 0x00ff00ffu);
  const uint32_t gg = ((((a & 0x0000ff00u) * (256 - w) + (b & 0x0000ff00u) * w + 0x00008000u) >> 8) & 0x0000ff00u);
  return 0xff000000u | rb | gg;
}

struct Rows {
  uint32_t *a = nullptr, *b = nullptr;
  int32_t ya = -1, yb = -1;
};

inline void loadRow(uint32_t *out, void *raw, const RowSource &s, uint32_t y, const Tables &t)
{
  const size_t n = size_t(s.width) * gopcompose::bytesPerPixel(s.format);
  memcpy(raw, s.bytes + uint64_t(y) * s.rowBytes, n);
  gopcompose::convertSpan(s.format, raw, out, s.width, t);
}

// xmap is indexed by panel x and prepared once per worker; raw holds s.width * 8 bytes.
// Rows are retained across output rows so an upscaled source row is not re-read for each output row.
inline void row(uint32_t *out, void *raw, int32_t y, int32_t x0, int32_t x1, const RowSource &s,
                const BaseGeometry &g, const Axis *xmap, Rows &cache, const Tables &t)
{
  for (int32_t x = x0; x < x1; ++x)
    out[x] = gopcompose::kBlack;
  if (y < g.destination.y || y >= g.destination.bottom())
    return;
  const int32_t left = int32_t(gopcompose::max64(x0, g.destination.x));
  const int32_t right = int32_t(gopcompose::min64(x1, g.destination.right()));
  if (right <= left)
    return;
  const Axis yy = axis(y, g.destination.y, g.destination.h, g.source.y, g.source.h);
  if (cache.ya != int32_t(yy.lo)) {
    if (cache.yb == int32_t(yy.lo)) {
      auto *p = cache.a;
      cache.a = cache.b;
      cache.b = p;
      const int32_t q = cache.ya;
      cache.ya = cache.yb;
      cache.yb = q;
    } else {
      loadRow(cache.a, raw, s, yy.lo, t);
      cache.ya = int32_t(yy.lo);
    }
  }
  const uint32_t *second = cache.a;
  if (yy.hi != yy.lo) {
    if (cache.yb != int32_t(yy.hi)) {
      loadRow(cache.b, raw, s, yy.hi, t);
      cache.yb = int32_t(yy.hi);
    }
    second = cache.b;
  }
  for (int32_t x = left; x < right; ++x) {
    const Axis xx = xmap[x];
    out[x] = lerp(lerp(cache.a[xx.lo], cache.a[xx.hi], xx.weight),
                  lerp(second[xx.lo], second[xx.hi], xx.weight), yy.weight);
  }
}

} // namespace gopscale
