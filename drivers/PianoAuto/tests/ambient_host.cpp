// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// c++ -std=c++20 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -x c++ -I.. -I../../PianoSensors -I../../include -I../../PianoBacklight ambient_host.cpp ../AutoStream.c ../AutoLight.c ../../PianoSensors/SensorsPolicy.c ../../PianoSensors/SensorsOrient.c ../../PianoSensors/SensorsFixed.c -o /tmp/piano-ambient-host && /tmp/piano-ambient-host
// Host tests of AmbientBacklight.h (PianoBacklight's automatic mode, docs/drivers/sensors.md section 5a), synthetic inputs only:
//   ladder   its shift is PianoBacklight's own step ladder (Ktz8866.h's Steps, included read only from package/PianoBacklight): linear and
//            exponential mapping, the floor
//   modes    off without piano-backlight-auto, manual until a target, automatic, the keys as an offset (always a visible step unless at
//            an end), the user's explicit level, leaving and re-entering, the sensor leaving
//   chain    lux -> AutoLight (SensorsPolicy's curve and smoothing) -> targets -> codes: monotonic, the floor in the dark, full scale in
//            daylight, the offset kept, a display off/on (the code kept while dark, the room's level at once at wake)
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include "Ktz8866.h"
#include "AmbientBacklight.h"
extern "C" {
#include "AutoLight.h"
}

static unsigned checks;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } ++checks; } while (0)

using pianoauto::Ambient;
using pianoauto::Mode;

static uint32_t bits(float f)
{
  uint32_t b;
  std::memcpy(&b, &f, 4);
  return b;
}

static void test_ladder()
{
  for (uint16_t floor : {uint16_t(32), uint16_t(128), uint16_t(400)}) {
    pianobacklight::Steps linear;
    linear.build(floor, false);
    const unsigned n = linear.count();
    for (unsigned k = 0; k + 1 < n; ++k) CHECK(Ambient::shift(2047, -int(k), floor, false) == linear.at(n - 1 - k));
    CHECK(Ambient::shift(2047, -int(n - 1), floor, false) == floor);     // the ladder ends at the floor
    pianobacklight::Steps exponential;
    exponential.build(floor, true);
    for (unsigned i = 0; i < exponential.count(); ++i) CHECK(Ambient::shift(floor, int(i), floor, true) == exponential.at(i));
  }
  // one step up then down comes back within rounding; the ends hold
  for (uint16_t code = 128; code < 1600; code += 37) {   // below the clamp at full scale
    const uint16_t up = Ambient::shift(code, 1, 128, false), back = Ambient::shift(up, -1, 128, false);
    CHECK(up > code && (back + 1 >= code && back <= code + 1));
  }
  CHECK(Ambient::shift(2047, 3, 128, false) == 2047 && Ambient::shift(128, -3, 128, false) == 128);
  CHECK(Ambient::codeForPermille(0, 128) == 128 && Ambient::codeForPermille(40, 128) == 128 && Ambient::codeForPermille(500, 128) == 1024 &&
        Ambient::codeForPermille(1000, 128) == 2047 && Ambient::codeForPermille(5000, 128) == 2047);
  std::printf("PASS ladder: the shift is PianoBacklight's step ladder (linear and exponential, three floors), round trips, the ends\n");
}

static void test_modes()
{
  Ambient a;
  a.configure(false, 128, false, 12);
  CHECK(a.mode() == Mode::off && !a.target(370, 300) && !a.step(1) && !a.setAutomatic(true) && a.targets() == 0);
  a.configure(true, 128, false, 12);
  CHECK(a.mode() == Mode::manual && !a.step(1));                 // no target yet: the keys step as today
  CHECK(a.target(370, 300) && a.automatic() && a.code() == 757 && a.lastLux() == 300);
  CHECK(a.step(1) && a.offset() == 1 && a.code() == 954);
  CHECK(a.step(-2) && a.offset() == -1 && a.code() == 601);
  CHECK(a.target(1000, 10000) && a.code() == 1625);              // daylight with the user's -1: one step under full scale
  CHECK(a.step(1) && a.offset() == 0 && a.code() == 2047);
  CHECK(a.step(1) && a.offset() == 0 && a.code() == 2047);       // at full scale: nothing (the offset does not creep)
  CHECK(a.target(40, 0) && a.code() == 128);                     // dark: the floor
  CHECK(a.step(-1) && a.offset() == 0 && a.code() == 128);
  CHECK(a.step(1) && a.offset() == 1 && a.code() == 161);
  // an offset the floor hides is skipped: one press is always a visible step
  CHECK(a.target(370, 300) && a.step(-3) && a.offset() == -2 && a.code() == 477);
  CHECK(a.target(40, 0) && a.code() == 128);
  CHECK(a.step(1) && a.offset() == 1 && a.code() == 161);
  // the offset is bounded by the ladder
  for (int i = 0; i < 40; ++i) a.step(1);
  CHECK(a.offset() <= 12 && a.code() == 2047);
  // an explicit level: manual, targets only recorded; piano-backlight-auto=1 again: the last target at once with the offset
  a.configure(true, 128, false, 12);
  CHECK(a.target(500, 400) && a.code() == 1024 && a.step(-1) && a.code() == 813);
  a.manual();
  CHECK(a.mode() == Mode::manual && !a.target(600, 600) && !a.step(1) && a.lastTarget() == -1 && !a.requested());
  CHECK(!a.setAutomatic(true) && a.requested() && !a.valid());
  CHECK(a.target(600, 600) && a.automatic() && a.code() == Ambient::shift(Ambient::codeForPermille(600, 128), -1, 128, false));
  CHECK(!a.setAutomatic(false) && !a.target(700, 700) && a.mode() == Mode::manual);
  CHECK(!a.setAutomatic(true) && a.requested() && !a.valid());
  CHECK(a.target(700, 700) && a.automatic());
  // the sensor leaves (-1): manual with the code as it is; its next target returns to automatic
  CHECK(!a.target(-1, 0) && a.mode() == Mode::manual && a.lastTarget() == -1 && !a.step(1));
  CHECK(!a.setAutomatic(true) && a.mode() == Mode::manual);       // nothing to apply until a target comes
  CHECK(a.target(450, 500) && a.automatic());
  a.invalidate(true);
  CHECK(a.requested() && !a.valid() && a.faulted());
  CHECK(!a.setAutomatic(true) && !a.target(900, 5000) && !a.automatic());
  // exponential mapping: 1/16 of the range per press
  a.configure(true, 128, true, 16);
  CHECK(a.target(500, 400) && a.step(1) && a.code() == 1024 + 120);
  std::printf("PASS modes: off, manual until a target, automatic, keys as an offset (visible steps, bounded), explicit levels, "
              "leaving and re-entering, the sensor leaving\n");
}

static PalLight light;

static int32_t first_target(float lux, uint64_t t)
{
  PasConfig c;
  pas_defaults(&c);
  pal_init(&light, &c);
  pal_conditions(&light, 1, 1, 1, t);
  pas_sent(&light.stream, pas_action(&light.stream, t), t);
  pas_response(&light.stream, 1, t + 5);
  return pal_event(&light, bits(lux), t + 10);
}

static void test_chain()
{
  // the curve's points as first samples: codes rise with the light, the floor in the dark, full scale in daylight; an offset of -1
  // keeps every code one step lower (or at the floor)
  static const float lux[] = {0, 5, 20, 50, 100, 200, 400, 800, 1500, 3000, 6000, 10000, 50000};
  Ambient plain, darker;
  plain.configure(true, 128, false, 12);
  darker.configure(true, 128, false, 12);
  CHECK(darker.target(500, 400) && darker.step(-1) && darker.offset() == -1);   // the user's "one step darker", once
  uint16_t last = 0;
  for (float l : lux) {
    const int32_t target = first_target(l, 0);
    CHECK(target >= 0 && plain.target(target, light.lux) && darker.target(target, light.lux));
    CHECK(plain.code() >= last && darker.code() <= plain.code() && darker.code() >= 128 && darker.offset() == -1);
    CHECK(plain.code() == 128 || darker.code() < plain.code());
    last = plain.code();
  }
  CHECK(Ambient::codeForPermille(uint32_t(first_target(0, 0)), 128) == 128 && last == 2047);
  // a session: 300 lux, a lamp on (1000 lux) smoothed up; the display sleeps (the code kept), wakes in the dark: the floor at once
  Ambient a;
  a.configure(true, 128, false, 12);
  CHECK(a.target(first_target(300, 0), light.lux) && a.code() == 757);
  uint16_t previous = a.code();
  const int32_t lamp = pal_event(&light, bits(1000.0f), 1000);
  if (lamp >= 0) {
    CHECK(a.target(lamp, light.lux) && a.code() > previous);
    previous = a.code();
  }
  for (uint64_t t = 1250; light.tick_at && t < 20000; t = light.tick_at) {
    const int32_t target = pal_tick(&light, light.tick_at);
    if (target >= 0) {
      CHECK(a.target(target, light.lux) && a.code() > previous);
      previous = a.code();
    }
  }
  CHECK(a.code() == Ambient::codeForPermille(574, 128));
  pal_conditions(&light, 1, 0, 1, 30000);                             // display off: the stream goes off, nothing comes
  pas_sent(&light.stream, pas_action(&light.stream, 30000), 30000);
  CHECK(pal_event(&light, bits(0.0f), 30001) == -1 && a.code() == Ambient::codeForPermille(574, 128));
  pas_response(&light.stream, 1, 30010);
  pal_conditions(&light, 1, 1, 1, 90000);                             // wake
  pas_sent(&light.stream, pas_action(&light.stream, 90000), 90000);
  pas_response(&light.stream, 1, 90010);
  const int32_t wake = pal_event(&light, bits(0.0f), 90020);
  CHECK(wake == 40 && a.target(wake, light.lux) && a.code() == 128);
  std::printf("PASS chain: lux to codes through the light policy, the offset kept, display off/on with the room's level at wake\n");
}

// 2026-11-22 (AUTO-BRIGHT.md): the user's slider level while automatic mode is requested: automatic mode stays and the level is the
// curve's trim (exponential: codes added, bounded by the range; linear: a ratio); kept across invalidation, manual and re-entry;
// a level before the session's first target waits for it; nothing while not requested or faulted.
static void test_trim()
{
  Ambient a;
  a.configure(true, PA_SDR_MIN_CODE, true, 16, PA_SDR_MAX_CODE);   // the bounded SDR adapter of the installed system
  CHECK(!a.adjust(1000) && a.pendingLevel() == 1000 && a.trim() == 0);   // requested, no target yet: waits
  CHECK(a.target(651, 27) && a.automatic() && a.trim() == 1000 - 1333 && a.code() == 1000 && a.pendingLevel() == 0);
  CHECK(a.adjust(1216) && a.automatic() && a.code() == 1216 && a.trim() == 1216 - 1333);
  CHECK(a.target(450, 3) && a.code() == Ambient::codeForPermille(450, PA_SDR_MIN_CODE) + (1216 - 1333));
  CHECK(a.target(1000, 11165) && a.code() == PA_SDR_MAX_CODE + (1216 - 1333));   // daylight: the ceiling, the trim under it
  CHECK(a.target(40, 0) && a.code() == PA_SDR_MIN_CODE);                         // the floor holds
  CHECK(a.adjust(PA_SDR_MAX_CODE) && a.code() == PA_SDR_MAX_CODE && a.trim() == PA_SDR_MAX_CODE - PA_SDR_MIN_CODE);   // bounded
  CHECK(a.target(651, 27) && a.code() == PA_SDR_MAX_CODE);
  CHECK(a.adjust(5000) && a.code() == PA_SDR_MAX_CODE && a.adjust(0) && a.code() == PA_SDR_MIN_CODE);   // clamped levels
  CHECK(a.trim() == PA_SDR_MIN_CODE - 1333);
  // the keys' offset and the trim add up (one press is still a visible step)
  CHECK(a.adjust(1200) && a.step(1) && a.offset() == 1 && a.code() > 1200);
  CHECK(a.step(-1) && a.offset() == 0 && a.code() == 1200);
  // kept: invalidation (display off, a new session), a manual level and re-entry
  const int trim = a.trim();
  a.invalidate();
  CHECK(a.requested() && !a.valid() && a.trim() == trim && a.target(651, 27) && a.code() == 1200);
  a.manual();
  CHECK(!a.adjust(1500) && a.pendingLevel() == 0 && a.trim() == trim);   // not requested: the caller's manual level
  CHECK(!a.setAutomatic(true) && a.target(651, 27) && a.code() == 1200);
  a.invalidate();
  CHECK(!a.adjust(700) && a.pendingLevel() == 700);
  a.manual();                                                             // a pending level does not outlive the user's manual word
  CHECK(a.pendingLevel() == 0 && !a.setAutomatic(true) && a.target(651, 27) && a.code() == 1200);
  a.invalidate(true);                                                     // a latched fault: nothing
  CHECK(!a.adjust(900) && a.pendingLevel() == 0 && a.trim() == trim);
  // the linear mapping: a ratio
  Ambient l;
  l.configure(true, 128, false, 12);
  CHECK(l.target(500, 400) && l.code() == 1024 && l.adjust(512) && l.trim() == -512 && l.code() == 512);
  CHECK(l.target(1000, 10000) && l.code() == 1024 && l.target(250, 50) && l.code() == 256 && l.target(40, 0) && l.code() == 128);
  CHECK(l.target(500, 400) && l.adjust(2047) && l.code() == 2047 && l.target(250, 50) && l.code() == 1024);
  // off: nothing
  Ambient off;
  off.configure(false, 128, false, 12);
  CHECK(!off.adjust(500) && off.pendingLevel() == 0 && off.trim() == 0);
  // A new session applies a pending slider level before deferred key presses. Both stop at the configured ceiling.
  Ambient resumed;
  resumed.configure(true, 100, true, 3, 900);
  CHECK(!resumed.adjust(750));
  resumed.deferSteps(INT32_MAX);
  CHECK(resumed.target(300, 40) && resumed.code() == 900 && resumed.offset() == 3 && !resumed.pendingLevel());
  CHECK(resumed.target(250, 20) && resumed.code() == 798);
  resumed.invalidate(true);
  resumed.deferSteps(INT32_MIN);
  CHECK(!resumed.adjust(200) && !resumed.target(400, 80) && resumed.offset() == 3);
  std::printf("PASS trim: the user's level keeps automatic mode as the curve's trim (exponential codes, linear ratio, bounds, keys, "
              "kept across invalidation and re-entry, pending before a target, none while manual, faulted or off)\n");
}

static void test_android_brightness()
{
  // 1. Verify IEEE CRC-32 of serialized little-endian (DBV, code) pairs matches PA_SDR_MAP_CRC.
  uint32_t crc = 0xffffffffu;
  const size_t nPoints = sizeof(pa_sdr_points) / sizeof(pa_sdr_points[0]);
  for (size_t i = 0; i < nPoints; ++i) {
    if (i > 0) {
      CHECK(pa_sdr_points[i][0] > pa_sdr_points[i - 1][0]);
      CHECK(pa_sdr_points[i][1] >= pa_sdr_points[i - 1][1]);
    }
    const uint8_t raw[4] = {
      uint8_t(pa_sdr_points[i][0] & 0xffu), uint8_t(pa_sdr_points[i][0] >> 8),
      uint8_t(pa_sdr_points[i][1] & 0xffu), uint8_t(pa_sdr_points[i][1] >> 8),
    };
    for (uint8_t b : raw) {
      crc ^= b;
      for (int bit = 0; bit < 8; ++bit)
        crc = (crc >> 1) ^ ((crc & 1u) ? 0xedb88320u : 0u);
    }
  }
  CHECK((crc ^ 0xffffffffu) == PA_SDR_MAP_CRC);

  // 2. Endpoint clamping and monotonicity across 0..650 nits (16.16 fixed point) and 0..2047 codes.
  CHECK(pa_sdr_code(0) == PA_SDR_MIN_CODE && pa_sdr_code(2u << 16) == PA_SDR_MIN_CODE);
  CHECK(pa_sdr_code(PA_SDR_MAX_FIXED) == PA_SDR_MAX_CODE && pa_sdr_code(650u << 16) == PA_SDR_MAX_CODE);
  CHECK(pa_full_code(0) == PA_SDR_MIN_CODE && pa_full_code(2u << 16) == PA_SDR_MIN_CODE);
  CHECK(pa_full_code(PA_SDR_MAX_FIXED) == PA_HBM_MAX_CODE && pa_full_code(650u << 16) == PA_HBM_MAX_CODE);

  uint16_t prevSdr = 0, prevFull = 0;
  for (uint32_t fixed = 0; fixed <= (620u << 16); fixed += 1024u) {
    const uint16_t sc = pa_sdr_code(fixed);
    const uint16_t fc = pa_full_code(fixed);
    CHECK(sc >= prevSdr && sc >= PA_SDR_MIN_CODE && sc <= PA_SDR_MAX_CODE);
    CHECK(fc >= prevFull && fc >= PA_SDR_MIN_CODE && fc <= PA_HBM_MAX_CODE);
    prevSdr = sc;
    prevFull = fc;
  }

  uint32_t prevSdrFixed = 0, prevFullFixed = 0, prevLinSdr = 0, prevLinFull = 0;
  for (uint16_t code = 0; code <= PA_HBM_MAX_CODE; ++code) {
    const uint32_t sf = pa_sdr_fixed_for_code(code);
    const uint32_t ff = pa_full_fixed_for_code(code);
    const uint32_t ls = pa_sdr_linear_fixed(PA_SDR_MIN_CODE, code);
    const uint32_t lf = pa_full_linear_fixed(PA_SDR_MIN_CODE, code);
    CHECK(sf >= prevSdrFixed && ff >= prevFullFixed && ls >= prevLinSdr && lf >= prevLinFull);
    prevSdrFixed = sf;
    prevFullFixed = ff;
    prevLinSdr = ls;
    prevLinFull = lf;
    if (code >= PA_SDR_MIN_CODE && code <= PA_HBM_MAX_CODE) {
      const uint16_t rtFull = pa_full_code(ff);
      // Upstream quantized pa_full_code maps flat low-nits LUT steps (<= 19 codes) idempotently.
      CHECK((rtFull > code ? rtFull - code : code - rtFull) <= 19);
      CHECK(pa_full_code(pa_full_fixed_for_code(rtFull)) == rtFull);
    }
  }
  CHECK(pa_sdr_linear_fixed(PA_SDR_MIN_CODE, PA_SDR_MAX_CODE) == PA_SDR_MAX_FIXED);
  CHECK(pa_full_linear_fixed(PA_SDR_MIN_CODE, PA_HBM_MAX_CODE) == PA_SDR_MAX_FIXED);
  std::printf("PASS AndroidBrightness: CRC %#x, SDR/HBM monotonicity, round-trip and linear bounds\n", PA_SDR_MAP_CRC);
}

int main()
{
  test_android_brightness();
  test_ladder();
  test_modes();
  test_chain();
  test_trim();
  const pianoauto::AmbientVersion oldCurve{42, 1, PS_ALS_REFERENCE}, current{43, 2, PS_ALS_LEGACY};
  CHECK(!oldCurve.newer(2, PS_ALS_LEGACY, 0));
  CHECK(!current.newer(2, PS_ALS_REFERENCE, 0));
  CHECK(current.newer(2, PS_ALS_LEGACY, 42));
  CHECK(!current.newer(2, PS_ALS_LEGACY, 43));  // the poll and callback share one applied sequence
  Ambient bounded;
  bounded.configure(true, 921, true, 16, PA_SDR_MAX_CODE);
  CHECK(bounded.target(pa_sdr_permille(1952), 11165) && bounded.code() == 1952);
  bounded.manual();
  CHECK(!bounded.target(450, 0) && !bounded.requested());
  CHECK(!bounded.setAutomatic(true) && !bounded.valid());
  bounded.invalidate(true);
  CHECK(!bounded.target(950, 11165) && bounded.faulted());
  std::printf("PASS AmbientBacklight host tests (%u checks)\n", checks);
  return 0;
}
