// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoCamera level 3 (piano-camera=3): RAW10 frames from one sensor through CSIPHY -> CSID-lite0 -> TFE-lite0's RDI0 write master
// into one physically contiguous buffer, a bounded number of them, one frame's statistics logged, everything down again in
// reverse. No ISP. Portable over level 2's ops class O (CameraPower.h), which adds for this level:
//   int mmBus(bool on);                          MM1 (the camera NoC) through the shared multimedia votes (PianoMmVotes.h)
//   bool dmaAlloc(uint64_t bytes, bool tables, Dma &d);  void dmaFree(Dma &d);   the frame buffer (and the window's table pages)
//   void cacheClean(const void *p, uint64_t n);  void cacheInvalidate(const void *p, uint64_t n);   to/from the point of coherency
//   uint64_t nowUs();
// Every store goes through put()/putQuiet(), which refuse an address outside level 3's allowlist (writable(): GCC's camera HF AXI
// branch; CAMCC PLL0 and the stream's clock sources and branches; the sensor's CSIPHY; CSID-lite0; TFE-lite0's bus words and write
// master 0; the SMMU words of the route's own group and bank and the global TLB invalidate); level 2's Session keeps its own
// allowlist for the sensor's power and bus. Every wait is bounded; the stream has a hard deadline.
//
// The sequence (Linux's order: camss.c, camss-csiphy-3ph-1-0.c, camss-csid-980.c, camss-vfe-gen4.c, the sensor drivers; facts in
// CameraHw.h, the PHY's lane table and the sensors' tables data in data/camera):
//   300 the sensor powered and its chip ID read (level 2's steps 201-230, with TITAN_TOP and the camera AHB for either bus, CAMCC's
//       domains voted at 201; the rear's MCLK at 24 MHz); refused if TITAN_TOP was already on (someone else's CAMSS)
//   301 MM1 on (the shared votes)                           302 GCC's camera HF AXI branch (halt check skipped, as Linux)
//   303 CAMCC PLL0: Linux's configuration when not running (a PLL0 found running must be at L 0x3e), RUN, LOCK_DET <= 1.5 ms,
//       its outputs, OUTCTRL                                 304 the clock sources (cphy_rx, the PHY's timer, ife_lite and its CSID
//       at 400 MHz, camnoc_rt_axi at 200 MHz; each switched with its root forced on) and the eleven branches
//   305 CSID-lite0's and TFE-lite0's HW_VERSION              306 the SMMU route of stream 0x1c00 (CameraSmmu.h: our bounded window)
//   307 the frame buffer: the mode's stride x height + a guard of at least 256 KiB (a canary), 2 MiB aligned; the window applied
//   308 CSID-lite0 reset (RST_DONE <= 500 ms)                309 write master 0: frame mode, the frame increment, the address
//   310 CSID-lite0: RX (4 lanes, the PHY, the lane map), RDI0 (RAW10, payload only, MIPI packing), the interrupt masks, the
//       register updates (AUP, RUP, twice), RDI0 start       311 the CSIPHY: reset, version, lanes, the 103-entry table with the
//       settle count, interrupts masked                       312 the sensor's start/init/mode tables, the rear's controls (test
//       pattern, orientation, exposure, gain, frame length), stream on last
//   320 the stream: the four status words read and cleared just before stream-on (logged: what was set before any frame), then
//       BUF_DONE polled (first frame <= 1 s, each next <= 200 ms, all <= piano-camera-timeout-ms); a BUF_DONE less than 1 ms after
//       stream-on or after the previous frame is counted as stale, not as a frame; the write master re-armed with the same buffer
//       after each frame; per frame the times of SOF, EOF and BUF_DONE; the first CSI2 RX and RDI error words with their times; the
//       CSIPHY's status words at the first frame and at the end
//   330 stop: write master off, RDI0 stopped, the sensor's off table, PHY lanes off and reset, late frames counted, CSID reset
//   331 the statistics (min/max/mean and an 8-bin histogram per Bayer position, eight vertical bands, the written extent, the guard,
//       the first rows' bytes); everything level 3 found is logged here, before the power-down (c3rp/c3r, 2026-11-12: an abort in
//       the old power-down lost every line of the report, the chip ID's included)
//   340 down, nothing touched after its clock, power or vote is gone (c3rp/c3r): the SMMU route first, while MM1, GCC's HF AXI and
//       the camera NoC's clocks still run (its TLB maintenance reaches the camera's TBU, inferred); then the branches, the clock
//       sources (before PLL0), PLL0, HF AXI, MM1; level 2's power-down (the sensor's bus, TITAN_TOP, the MCLK, the rails, GCC,
//       CAMCC's domains last); the buffer freed only once the write master read back stopped, its clock off and the route released
#pragma once
#include <stdint.h>
#include <string.h>
#include "CameraPower.h"
#include "CameraSmmu.h"
#include "CameraTables.h"   // generated from data/camera (tooling/camera/sensor-tables.py header)

namespace pianocamera {

struct StreamOptions {
  unsigned frames = 2;            // BUF_DONEs to collect (piano-camera-frames, 1..8)
  bool live = false;              // one private DMA address queued at a time, until the owner cancels
  unsigned liveProbeFrames = 0;   // a bounded live run keeps its frames out of the client ring
  bool liveDiagnostics = false;
  bool pattern = true;            // the rear's colour bars (piano-camera-pattern; 0: the scene)
  unsigned timeoutMs = 3000;      // the stream's hard bound from stream-on (piano-camera-timeout-ms, 500..10000)
  unsigned firstFrameMs = 1000, frameMs = 200, pollUs = 100, lateMs = 100;
  unsigned staleUs = 1000;        // a BUF_DONE this soon after stream-on or the previous frame is stale, not a frame (30 fps: 33 ms)
  unsigned gain = 64;             // the rear's analogue gain code with its colour bars (32 = 1x; piano-camera-gain)
  int stopAt = 0;                 // piano-camera-stop: power down after this step (300..331)
  // The exposure loop (the scene: the front always, the rear without its colour bars; piano-camera-ae=0 leaves it out): from the
  // driver's defaults, a sample of every frame after a change, exposure x gain scaled toward aeTarget above black, aeSteps samples
  // at most, aeSettle frames after each change before its sample (the sensors apply a new exposure a frame or two later).
  bool ae = true;
  unsigned aeTarget = 160, aeSteps = 8, aeSettle = 2;
};

// One exposure-loop sample: rows in pairs (all four Bayer positions) spread over the frame.
struct AeStep {
  uint32_t exposure = 0, gain = 0;
  uint32_t mean[4] = {};          // per Bayer position, with the black level
  uint32_t above = 0;             // the mean of all four less the black level (0 at or below it)
  uint32_t hist[8] = {};          // all samples, 128 a bin
  uint32_t satPermille = 0;       // samples at or above kRawSaturated, per mille
  uint32_t samples = 0;
};
enum class AeVerdict : uint8_t { none, converged, dark, dim, bright, noResponse, steps, failed };
inline const char *aeVerdictName(AeVerdict v)
{
  switch (v) {
  case AeVerdict::none: return "not run";
  case AeVerdict::converged: return "converged (the mean within a quarter of the target)";
  case AeVerdict::dark: return "DARK at the longest exposure and the highest gain (no light reaches the sensor, or its analogue path is off)";
  case AeVerdict::bright: return "saturated at the shortest exposure and the lowest gain";
  case AeVerdict::noResponse: return "the mean does NOT follow exposure x gain (the controls do not reach the pixels)";
  case AeVerdict::steps: return "not converged within its steps";
  case AeVerdict::failed: return "a control write failed";
  case AeVerdict::dim: return "below the target at the longest exposure and the highest gain (a dim scene)";
  }
  return "?";
}
inline const char *aeVerdictShort(AeVerdict v)
{
  static const char *const names[] = {"off", "converged", "DARK", "dim", "saturated", "NO RESPONSE", "not converged", "write failed"};
  return unsigned(v) < sizeof names / sizeof names[0] ? names[unsigned(v)] : "?";
}

// The loop's rule, after a sample at exposure x gain `ev` (the sample before at `prevEv`, when there was one): a verdict that ends
// the loop, or none and the next exposure x gain in `next`. Converged within a quarter of the target with under 5 % saturated; more
// than a quarter saturated: a quarter of it; no signal (under 4 above black): 8 times it; else scaled to the target, by 8 at most
// either way; within the sensor's range. A change of 1.4 times or more that moved a mean of 8 or more by under 10 % is no response.
inline AeVerdict aeRule(const AeStep &s, const AeStep *prev, uint64_t ev, uint64_t prevEv, uint64_t evMin, uint64_t evMax,
                        unsigned target, uint64_t &next)
{
  const uint32_t m = s.above, sat = s.satPermille;
  next = ev;
  if (m >= target - target / 4 && m <= uint64_t(target) + target / 4 && sat < 50) return AeVerdict::converged;
  if (prev && prev->above >= 8 && m >= 8 && sat < 900 && prev->satPermille < 900) {
    const uint64_t low = ev < prevEv ? ev : prevEv, high = ev < prevEv ? prevEv : ev;
    const bool moved = high > low && (unsigned __int128)high * 5 >= (unsigned __int128)low * 7;
    const bool still = uint64_t(m) * 10 < uint64_t(prev->above) * 11 && uint64_t(prev->above) * 10 < uint64_t(m) * 11;
    if (moved && still) return AeVerdict::noResponse;
  }
  const uint64_t up = ev > UINT64_MAX / 8 ? UINT64_MAX : ev * 8;
  uint64_t n;
  if (sat > 250) {
    n = ev / 4;
  } else if (m < 4) {
    n = up;
  } else {
    // Split the quotient so only 64-bit division is needed in the kext.
    const uint64_t whole = ev / m, tail = ev % m * target / m;
    n = target && whole > (UINT64_MAX - tail) / target ? UINT64_MAX : whole * target + tail;
    if (n > up) n = up;
    if (n < ev / 8) n = ev / 8;
  }
  if (n < evMin) n = evMin;
  if (n > evMax) n = evMax;
  if (n == ev) {
    if (ev >= evMax) return m < 4 ? AeVerdict::dark : AeVerdict::dim;
    if (ev <= evMin) return AeVerdict::bright;
    return AeVerdict::steps;
  }
  next = n;
  return AeVerdict::none;
}
// Exposure x gain as the two controls: the exposure first (as long as the frame allows, at the lowest gain), then the gain.
inline bool aeSplit(const ExposureFacts &f, uint32_t eMax, uint64_t ev, uint32_t &e, uint32_t &g)
{
  if (!f.gMin || f.gMax < f.gMin || !f.eMin || eMax < f.eMin) return false;
  uint64_t x = ev / f.gMin;
  if (x > eMax) x = eMax;
  if (x < f.eMin) x = f.eMin;
  uint64_t y = ev / x + (ev % x >= (x + 1) / 2);
  if (y < f.gMin) y = f.gMin;
  if (y > f.gMax) y = f.gMax;
  e = uint32_t(x);
  g = uint32_t(y);
  return true;
}

enum : int {
  kStepL3Sensor = 300, kStepL3Bus = 301, kStepL3Axi = 302, kStepL3Pll = 303, kStepL3Clocks = 304, kStepL3Versions = 305,
  kStepL3Smmu = 306, kStepL3Memory = 307, kStepL3CsidReset = 308, kStepL3Wm = 309, kStepL3Csid = 310, kStepL3Phy = 311,
  kStepL3Sensor2 = 312, kStepL3Stream = 320, kStepL3Stop = 330, kStepL3Stats = 331, kStepL3Down = 340,
};

enum class StreamFailure : uint8_t {
  none, sensor, refused, allowlist, votes, pll, rcg, branch, smmu, memory, csidReset, table, noFrame, frameTimeout, stopped, guard,
};
inline const char *streamFailureName(StreamFailure f)
{
  switch (f) {
  case StreamFailure::none: return "none";
  case StreamFailure::sensor: return "the sensor did not power up or answer (level 2)";
  case StreamFailure::refused: return "refused";
  case StreamFailure::allowlist: return "a store outside the allowlist";
  case StreamFailure::votes: return "MM1 was not voted";
  case StreamFailure::pll: return "CAMCC PLL0 did not lock (or runs at another rate)";
  case StreamFailure::rcg: return "a clock source did not update";
  case StreamFailure::branch: return "a clock branch did not run";
  case StreamFailure::smmu: return "the SMMU route could not be set up";
  case StreamFailure::memory: return "no frame buffer";
  case StreamFailure::csidReset: return "CSID-lite0 did not reset";
  case StreamFailure::table: return "a sensor table write failed";
  case StreamFailure::noFrame: return "no frame arrived";
  case StreamFailure::frameTimeout: return "the frames stopped (or the stream's deadline passed)";
  case StreamFailure::stopped: return "stopped (piano-camera-stop)";
  case StreamFailure::guard: return "the write master changed the DMA guard";
  }
  return "?";
}

// The owner's buffer: non-contiguous 4 KiB physical pages mapped into a virtually contiguous cacheable kernel view;
// with `tables`, L1 + L2 + L3 4 KiB table pages covering the arena.
struct Dma {
  uint64_t pa = 0, bytes = 0;                     // pa: first 4 KiB page PA (for diagnostics/logging)
  uint8_t *cpu = nullptr;
  uint64_t *pagePas = nullptr;                    // pageCount physical 4 KiB addresses of the frame buffer
  uint32_t pageCount = 0;
  uint64_t tablePa = 0;                           // L1 table page PA (TTBR0)
  uint64_t *tables = nullptr;                     // tablePages x 512 descriptors (L1, L2, L3...)
  uint64_t tablePagePa[iova::kMaxTablePages] = {};
  unsigned tablePages = 0;
  uint64_t tableBytes = 0;
  void *cookie = nullptr;
  void *tableCookie = nullptr;
};

struct ChannelStats {
  uint32_t min = 1023, max = 0;
  uint64_t sum = 0, count = 0;
  uint32_t hist[8] = {};
  uint32_t mean() const { return count ? uint32_t(sum / count) : 0; }
};
struct FrameStats {
  bool done = false;
  unsigned width = 0, height = 0;
  uint32_t bpl = 0, stride = 0;
  ChannelStats ch[4];           // Bayer positions (row 0 col 0), (0, 1), (1, 0), (1, 1)
  uint32_t band[8][4] = {};     // each position's mean in eight vertical bands
  uint64_t written = 0;         // one past the last byte that is not the fill (0x00), rounded up to 16 bytes
  bool guardIntact = false;
  uint32_t guardFirstBad = 0;   // offset into the guard of its first changed byte (when not intact)
  uint8_t head[32] = {};
  // The first rows' bytes (rows 0..3 and the last, at the stride found): each row's first 16 bytes and how many of its bytes per line
  // (bpl) are not the fill: a row the write master never reached reads 0 of bpl.
  unsigned rowIndex[5] = {};
  uint8_t rowHead[5][16] = {};
  uint32_t rowNonzero[5] = {};
};

struct StreamResult {
  bool attempted = false, streamed = false, ok = false, cleanOff = false, bufferFreed = false, wmStopped = false;
  Sensor which = Sensor::rear;
  int failedStep = 0;
  StreamFailure failure = StreamFailure::none;
  const char *why = nullptr;
  Route route = Route::refused;
  const char *routeWhy = nullptr;
  uint64_t busAddr = 0, pa = 0, bytes = 0;
  uint32_t frameBytes = 0, width = 0, height = 0;
  uint32_t csidVersion = 0, tfeVersion = 0, phyVersion = 0;
  uint8_t settle = 0;
  unsigned tableWrites = 0, controlWrites = 0, phyWritten = 0, phySkipped = 0;
  unsigned bufDone = 0, sof = 0, eof = 0, rupDone = 0, lateFrames = 0, polls = 0, staleBufDone = 0;
  uint32_t topOr = 0, bufOr = 0, rxOr = 0, rdiOr = 0;
  uint32_t preTop = 0, preBuf = 0, preRx = 0, preRdi = 0;   // the status words just before stream-on (then cleared)
  // Per frame (up to kFrameLog): the time from stream-on of its SOF, EOF and BUF_DONE (the poll that saw them; 0: not seen), the
  // RDI0 and CSI2 RX words seen since the previous frame.
  static constexpr unsigned kFrameLog = 8;
  uint64_t sofUs[kFrameLog] = {}, eofUs[kFrameLog] = {}, bufUs[kFrameLog] = {};
  uint32_t frameRdi[kFrameLog] = {}, frameRx[kFrameLog] = {};
  uint32_t rxFirst = 0, rdiErrFirst = 0;       // the first nonzero CSI2 RX word and the first RDI0 error bits
  uint64_t rxFirstUs = 0, rdiErrFirstUs = 0;
  bool phyFirstRead = false;
  uint32_t phyStatusFirst[11] = {};            // the CSIPHY's status words at the first frame (or the stream's end without one)
  uint32_t phyStatus[11] = {};
  uint64_t firstFrameUs = 0, lastIntervalUs = 0, streamUs = 0;
  unsigned writes = 0, quietWrites = 0, refusedStores = 0, offWarnings = 0;
  uint32_t lastValue = 0;
  iova::Fault fault;            // the window's bank before its release (FSR nonzero: the write master went outside the buffer)
  bool faultRead = false;
  Release release;              // what the window's release kept (CameraSmmu.h)
  FrameStats stats;
  // The exposure loop: its samples, the verdict, the controls the final frames had, and what the sensor read back after the first.
  static constexpr unsigned kAeLog = 8;
  AeStep ae[kAeLog];
  unsigned aeCount = 0, aeFrames = 0, aeWrites = 0;
  AeVerdict aeVerdict = AeVerdict::none;
  uint32_t exposure = 0, gain = 0;
  bool readBack = false;
  uint32_t readExposure = 0, readGain = 0;
  SensorResult sensor;
};

struct StreamUndo {
  bool mm1 = false, hfAxi = false, pll = false, pllConfigured = false;
  bool rcg[kL3RcgCount] = {};
  uint32_t rcgCfg[kL3RcgCount] = {};
  bool branch[kL3BranchCount] = {};
  bool route = false, dma = false, wm = false, csid = false, phy = false, streaming = false;
};

struct FrameLayout {
  uint32_t packed = 0, stride = 0, payload = 0, arena = 0;
};

constexpr bool frameLayout(uint32_t width, uint32_t height, FrameLayout &layout)
{
  layout = {};
  if (!width || (width & 3u) || !height) return false;
  constexpr uint32_t guard = 256u << 10;
  const uint64_t packed = uint64_t(width / 4) * 5, stride = (packed + 15) & ~15ull;
  if (stride > (kMaxCameraArenaBytes - guard) / height) return false;
  const uint32_t payload = uint32_t(stride * height);
  const uint64_t arena = (uint64_t(payload) + guard + kIovaBlockBytes - 1) & ~uint64_t(kIovaBlockBytes - 1);
  if (arena > kMaxCameraArenaBytes) return false;
  layout = {uint32_t(packed), uint32_t(stride), payload, uint32_t(arena)};
  return true;
}

constexpr bool activeL3ModesFitArena()
{
  FrameLayout rear{}, front{};
  return frameLayout(kRearL3Width, kRearL3Height, rear) && rear.arena == kMaxCameraArenaBytes &&
         frameLayout(kFrontL3Width, kFrontL3Height, front) && front.arena <= kMaxCameraArenaBytes;
}
static_assert(activeL3ModesFitArena(), "kMaxCameraArenaBytes must cover piano active rear/front L3 modes");

// One frame's statistics: RAW10 MIPI-packed (4 pixels in 5 bytes: the 8 high bits of each, then a byte of their 2 low bits, pixel 0
// in bits 1:0); the line stride is the packed line rounded up to 16 bytes when the written extent says so (frame mode's padding is
// what the first dump settles), else the packed line.
inline void frameStats(const uint8_t *buf, uint64_t bytes, uint32_t frameBytes, unsigned width, unsigned height, FrameStats &s)
{
  renew(s);
  FrameLayout layout;
  if (!buf || !frameLayout(width, height, layout) || frameBytes < uint64_t(layout.packed) * height ||
      frameBytes > layout.payload || bytes < frameBytes || bytes > layout.arena) return;
  s.width = width;
  s.height = height;
  s.bpl = layout.packed;
  uint64_t last = 0;
  for (uint64_t i = frameBytes; i-- > 0;)
    if (buf[i]) {
      last = i + 1;
      break;
    }
  s.written = (last + 15u) & ~uint64_t(15);   // in 16-byte units (a pixel group may end in a zero byte)
  s.stride = last > uint64_t(s.bpl) * height ? layout.stride : s.bpl;
  if (uint64_t(height) * s.stride > frameBytes) return;
  s.guardIntact = true;
  for (uint64_t i = frameBytes; i < bytes; ++i)
    if (buf[i] != 0xa5) {
      s.guardIntact = false;
      s.guardFirstBad = uint32_t(i - frameBytes);
      break;
    }
  memcpy(s.head, buf, frameBytes < sizeof s.head ? frameBytes : sizeof s.head);
  for (unsigned k = 0; k < 5; ++k) {
    const unsigned y = k < 4 ? k : (height ? height - 1 : 0);
    s.rowIndex[k] = y;
    if (y >= height) continue;
    const uint64_t at = uint64_t(y) * s.stride;
    if (at + s.bpl > frameBytes) continue;
    memcpy(s.rowHead[k], buf + at, s.bpl < 16 ? s.bpl : 16);
    for (uint32_t i = 0; i < s.bpl; ++i) s.rowNonzero[k] += buf[at + i] != 0;
  }
  uint64_t bandSum[8][4] = {}, bandCount[8][4] = {};
  for (unsigned y = 0; y < height; ++y) {
    const uint8_t *line = buf + uint64_t(y) * s.stride;
    if (uint64_t(y) * s.stride + s.bpl > frameBytes) break;
    for (unsigned x = 0; x + 3 < width; x += 4) {
      const uint8_t *g = line + x / 4 * 5;
      for (unsigned k = 0; k < 4; ++k) {
        const uint32_t v = uint32_t(g[k]) << 2 | ((g[4] >> (2 * k)) & 3u);
        const unsigned px = x + k, pos = (y & 1u) * 2 + (px & 1u), band = px * 8 / width;
        ChannelStats &c = s.ch[pos];
        if (v < c.min) c.min = v;
        if (v > c.max) c.max = v;
        c.sum += v;
        ++c.count;
        ++c.hist[v >> 7];
        bandSum[band][pos] += v;
        ++bandCount[band][pos];
      }
    }
  }
  for (unsigned b = 0; b < 8; ++b)
    for (unsigned p = 0; p < 4; ++p) s.band[b][p] = bandCount[b][p] ? uint32_t(bandSum[b][p] / bandCount[b][p]) : 0;
  s.done = true;
}

// The sensor tables' sections (the generated header).
inline const CameraTableSection *tableSection(const char *sensor, const char *kind, const char *name)
{
  for (const CameraTableSection &t : kCameraTableSections)
    if (!strcmp(t.sensor, sensor) && !strcmp(t.kind, kind) && (!name || !strcmp(t.name, name))) return &t;
  return nullptr;
}
inline const CameraTableMode *tableMode(const char *sensor, unsigned width, unsigned height)
{
  for (const CameraTableMode &m : kCameraTableModes)
    if (!strcmp(m.sensor, sensor) && m.width == width && m.height == height) return &m;
  return nullptr;
}

// Bytes as hex digits (no printf in the portable part: the kernel and the host tests format the rest).
inline const char *hexBytes(char *out, const uint8_t *p, unsigned n)
{
  static const char digits[] = "0123456789abcdef";
  for (unsigned i = 0; i < n; ++i) {
    out[2 * i] = digits[p[i] >> 4];
    out[2 * i + 1] = digits[p[i] & 15u];
  }
  out[2 * n] = 0;
  return out;
}

// Everything level 3 found, through ops.note: Stream::run logs it after the statistics and before its power-down, so that a fault in
// the power-down cannot lose it (c3rp/c3r, 2026-11-12, lost every line, the chip ID's too); the kernel adds the power-down's lines.
template <class O>
inline void reportStream(O &ops, const StreamResult &r, bool pattern, unsigned gain)
{
  const SensorFacts &f = kSensors[r.which == Sensor::rear ? 0 : 1];
  const uint32_t bpl = raw10Bytes(r.width), padded = (bpl + 15u) & ~15u;
  if (r.failedStep)
    ops.note("level 3 (before the power-down): %s %s %ux%u RAW10: FAILED at step %d: %s%s%s", f.name, f.part, r.width, r.height,
             -r.failedStep, streamFailureName(r.failure), r.why ? ": " : "", r.why ? r.why : "");
  else
    ops.note("level 3 (before the power-down): %s %s %ux%u RAW10: %u frame(s) collected", f.name, f.part, r.width, r.height, r.bufDone);
  ops.note("route: %s (%s); bus %#llx -> pa %#llx, %llu bytes (frame %u = %u x %u + a guard)", routeName(r.route), r.routeWhy ? r.routeWhy : "-",
           (unsigned long long)r.busAddr, (unsigned long long)r.pa, (unsigned long long)r.bytes, r.frameBytes, padded, r.height);
  ops.note("versions: csid-lite0 %08x tfe-lite0 %08x csiphy%u %08x; settle %u; lane table %u written, %u skipped; sensor %u table writes, "
           "%u controls (pattern %u, gain %u)",
           r.csidVersion, r.tfeVersion, f.csiphy, r.phyVersion, r.settle, r.phyWritten, r.phySkipped, r.tableWrites, r.controlWrites,
           pattern ? 1u : 0u, gain);
  if (!r.streamed) return;
  if (r.aeVerdict != AeVerdict::none)
    ops.note("ae: %u sample(s) over %u frames, %u control writes: %s; the frames below at exposure %u gain %u", r.aeCount, r.aeFrames,
             r.aeWrites, aeVerdictName(r.aeVerdict), r.exposure, r.gain);
  ops.note("stream: before stream-on: top %08x buf-done %08x csi2-rx %08x rdi0 %08x (cleared)", r.preTop, r.preBuf, r.preRx, r.preRdi);
  ops.note("stream: %u frame(s) (BUF_DONE) in %llu us: the first after %llu us, the last interval %llu us; SOF %u EOF %u RUP_DONE %u; "
           "stale BUF_DONE %u; late %u; %u polls",
           r.bufDone, (unsigned long long)r.streamUs, (unsigned long long)r.firstFrameUs, (unsigned long long)r.lastIntervalUs, r.sof,
           r.eof, r.rupDone, r.staleBufDone, r.lateFrames, r.polls);
  for (unsigned i = 0; i < r.bufDone && i < StreamResult::kFrameLog; ++i)
    ops.note("stream: frame %u: SOF +%llu us, EOF +%llu us, BUF_DONE +%llu us; rdi0 %08x csi2-rx %08x since the frame before", i + 1,
             (unsigned long long)r.sofUs[i], (unsigned long long)r.eofUs[i], (unsigned long long)r.bufUs[i], r.frameRdi[i], r.frameRx[i]);
  ops.note("irq seen: top %08x buf-done %08x csi2-rx %08x rdi0 %08x (error bits %08x); first csi2-rx word %08x at +%llu us, first rdi0 "
           "error %08x at +%llu us",
           r.topOr, r.bufOr, r.rxOr, r.rdiOr, r.rdiOr & kRdiErrors, r.rxFirst, (unsigned long long)r.rxFirstUs, r.rdiErrFirst,
           (unsigned long long)r.rdiErrFirstUs);
  for (unsigned k = 0; k < 2; ++k) {
    const uint32_t *w = k ? r.phyStatus : r.phyStatusFirst;
    if (!k && !r.phyFirstRead) continue;
    ops.note("csiphy%u status 0-10 %s: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x", f.csiphy,
             k ? "at the end" : "at the first frame", w[0] & 0xff, w[1] & 0xff, w[2] & 0xff, w[3] & 0xff,
             w[4] & 0xff, w[5] & 0xff, w[6] & 0xff, w[7] & 0xff, w[8] & 0xff, w[9] & 0xff, w[10] & 0xff);
  }
  if (r.faultRead)
    ops.note("smmu: the window's bank FSR %08x FAR %08x%08x FSYNR0 %08x GFSR %08x (%s)", r.fault.fsr, r.fault.farHi, r.fault.farLo,
             r.fault.fsynr0, r.fault.gfsr, (r.fault.fsr & iova::kFsrFaults) ? "a fault: the write master left the buffer" : "no fault");
  const FrameStats &s = r.stats;
  if (!s.done) return;
  ops.note("frame: written %llu bytes (%u unpadded, %u padded lines), stride %u; guard %s", (unsigned long long)s.written, bpl * r.height,
           padded * r.height, s.stride, s.guardIntact ? "intact" : "DAMAGED");
  if (!s.guardIntact) ops.note("frame: the guard's first changed byte at +%u: the write master wrote past the frame", s.guardFirstBad);
  static const char *const pos[4] = {"r0c0", "r0c1", "r1c0", "r1c1"};
  for (unsigned p = 0; p < 4; ++p)
    ops.note("frame: %s min %u mean %u max %u; histogram (128 a bin) %u %u %u %u %u %u %u %u", pos[p], s.ch[p].min, s.ch[p].mean(), s.ch[p].max,
             s.ch[p].hist[0], s.ch[p].hist[1], s.ch[p].hist[2], s.ch[p].hist[3], s.ch[p].hist[4], s.ch[p].hist[5], s.ch[p].hist[6],
             s.ch[p].hist[7]);
  // (each line under 240 characters: the console cuts a line at 255 with its prefix, and loses its newline: c3r's camcc lines)
  ops.note("frame: bands r0c0/r0c1/r1c0/r1c1: b0 %u/%u/%u/%u b1 %u/%u/%u/%u b2 %u/%u/%u/%u b3 %u/%u/%u/%u "
           "b4 %u/%u/%u/%u b5 %u/%u/%u/%u b6 %u/%u/%u/%u b7 %u/%u/%u/%u",
           s.band[0][0], s.band[0][1], s.band[0][2], s.band[0][3], s.band[1][0], s.band[1][1], s.band[1][2], s.band[1][3], s.band[2][0],
           s.band[2][1], s.band[2][2], s.band[2][3], s.band[3][0], s.band[3][1], s.band[3][2], s.band[3][3], s.band[4][0], s.band[4][1],
           s.band[4][2], s.band[4][3], s.band[5][0], s.band[5][1], s.band[5][2], s.band[5][3], s.band[6][0], s.band[6][1], s.band[6][2],
           s.band[6][3], s.band[7][0], s.band[7][1], s.band[7][2], s.band[7][3]);
  char hex[2 * 32 + 1];
  ops.note("frame: first %u bytes %s", unsigned(sizeof s.head), hexBytes(hex, s.head, sizeof s.head));
  for (unsigned k = 0; k < 5; ++k)
    ops.note("frame: row %u: %u of %u bytes not the fill; first 16 %s", s.rowIndex[k], s.rowNonzero[k], s.bpl, hexBytes(hex, s.rowHead[k], 16));
}

template <class O>
class Stream {
 public:
  Stream(O &ops, Session<O> &session, const StreamOptions &opt) : ops(ops), s(session), opt(opt) {}
  O &ops;
  Session<O> &s;
  StreamOptions opt;

  // The result is the stream's own (valid while it lives; a StreamResult is 1.5 KiB, never copied onto the camera thread's stack).
  const StreamResult &run(Sensor which, const Loader &loader, const Pmic &pmic, const SurveyOptions &so, Survey &survey)
  {
    if (u_.dma || quarantined_) return r_;   // an unsafe previous stop still owns this DMA
    renew(r_);
    renew(u_);
    renew(d_);
    renew(plan_);
    renew(window_);
    rup_ = 0;
    wmEver_ = false;
    mode_ = nullptr;
    aeStride_ = 0;
    sofTicks_ = sequence_ = completedSequence_ = 0;
    liveGuardIntact_ = true;
    targetPending_ = quarantined_ = false;
    guardBadValue_ = 0xa5;
    r_.attempted = true;
    r_.which = which;
    if (which != Sensor::rear && which != Sensor::front) {
      fail(kStepL3Sensor, StreamFailure::refused, "unknown sensor");
      r_.cleanOff = true;
      return r_;
    }
    rear_ = which == Sensor::rear;
    f_ = &kSensors[rear_ ? 0 : 1];
    r_.width = rear_ ? kRearL3Width : kFrontL3Width;
    r_.height = rear_ ? kRearL3Height : kFrontL3Height;
    mode_ = tableMode(rear_ ? "s5kjn1" : "ov32d40", r_.width, r_.height);
    if (!mode_) {
      fail(kStepL3Sensor2, StreamFailure::table, "the mode's parameters are missing");
      r_.cleanOff = true;
      return r_;
    }
    if (up(which, loader, pmic, so, survey)) {
      stream();
      if (!quarantined_) stop();
      if (opt.live) {
        if (!quarantined_ && r_.wmStopped) checkLiveDma(kStepL3Stats);
      } else if (!quarantined_) {
        statistics();
      }
    } else if (u_.streaming || u_.wm) {
      stop();
    }
    if (u_.route && !quarantined_) {   // preserve the first fault across quarantine
      readDmaFault();
      if (opt.live && (r_.fault.fsr & iova::kFsrFaults)) {
        quarantineDma();
        fail(kStepL3Stats, StreamFailure::smmu, "live DMA translation fault; resources quarantined");
      } else if (opt.liveDiagnostics && r_.streamed && r_.wmStopped) {
        ops.note("dma final sensor=%u phase=%s frames=%u guard=intact fsr=%08x", rear_ ? 1 : 2,
                 livePhase(), r_.bufDone, r_.fault.fsr);
      }
    }
    if (!quarantined_) {
      if (r_.stats.done && r_.stats.guardIntact && !r_.failedStep && !(r_.fault.fsr & iova::kFsrFaults))
        ops.frameReady(d_.cpu, r_);
      reportStream(ops, r_, opt.pattern, opt.gain);
      down();
    } else {
      // Keep the translating bank, tables, DMA lease, clocks and rails pinned.
      // No speculative clock/power teardown with unconfirmed bus ownership.
      ops.note("dma quarantine sensor=%u pending=%u wm-stopped=%u bytes=%llu policy=live-dma-fence-v1", rear_ ? 1 : 2,
               targetPending_, r_.wmStopped, (unsigned long long)r_.bytes);
    }
    r_.sensor = s.result();
    r_.ok = !r_.failedStep && !(r_.fault.fsr & iova::kFsrFaults) && r_.cleanOff &&
            (opt.live ? liveGuardIntact_ : r_.bufDone >= opt.frames && r_.stats.done && r_.stats.guardIntact);
    return r_;
  }

  // ------------------------------------------------------------------------------------------------------ the allowlist
  bool writable(uint64_t pa) const
  {
    if (pa == kGcc + kGccCameraHfAxi) return true;
    if (pa >= kCamCc + kCcPll0 && pa <= kCamCc + kCcPll0 + 0x30 && !(pa & 3)) return true;
    for (unsigned i = 0; i < kL3RcgCount; ++i) {
      const uint64_t base = kCamCc + rcgOf(i);
      if (pa == base || pa == base + kRcgCfg) return true;
    }
    for (unsigned i = 0; i < kL3BranchCount; ++i)
      if (pa == kCamCc + branchOf(i)) return true;
    const uint64_t phy = csiphyBase(f_->csiphy);
    if (pa >= phy && pa < phy + kCsiphyBytes && !(pa & 3)) return true;
    if (pa >= kCsidLite0 && pa < kCsidLite0 + kCsidLiteBytes && !(pa & 3)) return true;
    if (pa == kTfeLite0 + kTfeCgcOverride || pa == kTfeLite0 + kTfeTestBus) return true;
    if (pa >= kTfeLite0 + kWm0 && pa < kTfeLite0 + kWm0 + 0x100 && !(pa & 3)) return true;
    if (pa >= kSmmu && pa < kSmmu + kSmmuBytes) return smmuWritable(plan_, uint32_t(pa - kSmmu));
    return false;
  }
  const RoutePlan &routePlan() const { return plan_; }

 private:
  // --------------------------------------------------------------------------------------------------------- stores
  bool put(uint64_t pa, uint32_t v, const char *what)
  {
    if (!writable(pa)) {
      ++r_.refusedStores;
      ops.note("REFUSED store %08x to %#llx (%s): not on level 3's allowlist", v, (unsigned long long)pa, what);
      return false;
    }
    ++r_.writes;
    ops.wr(pa, v, what);
    return true;
  }
  bool putQuiet(uint64_t pa, uint32_t v)
  {
    if (!writable(pa)) {
      ++r_.refusedStores;
      return false;
    }
    ++r_.quietWrites;
    ops.wrQuiet(pa, v);
    return true;
  }
  bool poll(uint64_t pa, uint32_t mask, uint32_t want, unsigned us)
  {
    for (unsigned waited = 0;; ++waited) {
      r_.lastValue = ops.rd(pa);
      if ((r_.lastValue & mask) == want) return true;
      if (waited >= us) return false;
      ops.udelay(1);
    }
  }
  bool fail(int step, StreamFailure f, const char *why = nullptr)
  {
    if (!r_.failedStep) {
      r_.failedStep = -step;
      r_.failure = f;
      r_.why = why;
      ops.note("stream failed step=%d reason=%s detail=%s last=%08x", step, streamFailureName(f), why ? why : "-", r_.lastValue);
    }
    return false;
  }
  bool stopHere(int step)
  {
    checkpoint(step);
    if (opt.live && ops.liveCancelled()) return true;
    return opt.stopAt && step >= opt.stopAt ? !fail(step, StreamFailure::stopped) : false;
  }

  void checkpoint(int step)
  {
    const unsigned sensor = rear_ ? 1 : 2;
    switch (step) {
    case kStepL3Sensor:
      ops.note("checkpoint step=%d sensor=%u id=%04x mclk-hz=%u", step, sensor, s.result().id, s.result().mclkHz);
      break;
    case kStepL3Bus:
    case kStepL3Axi:
      ops.note("checkpoint step=%d sensor=%u mm1=%u hf-axi=%08x", step, sensor, u_.mm1, ops.rd(kGcc + kGccCameraHfAxi));
      break;
    case kStepL3Pll:
      ops.note("checkpoint step=%d sensor=%u pll-mode=%08x opmode=%08x l=%08x", step, sensor,
               ops.rd(kCamCc + kCcPll0), ops.rd(kCamCc + kCcPll0 + kPllOpmode), ops.rd(kCamCc + kCcPll0 + kTaycanL));
      break;
    case kStepL3Clocks:
      ops.note("checkpoint step=%d sensor=%u ife-lite=%08x csid=%08x phy=%08x timer-cfg=%08x", step, sensor,
               ops.rd(kCamCc + kCcIfeLite), ops.rd(kCamCc + kCcIfeLiteCsid),
               ops.rd(kCamCc + csiphyBranch(f_->csiphy)), ops.rd(kCamCc + csiTimerRcg(f_->csiphy) + kRcgCfg));
      break;
    case kStepL3Versions:
      ops.note("checkpoint step=%d sensor=%u csid-version=%08x tfe-version=%08x", step, sensor, r_.csidVersion, r_.tfeVersion);
      break;
    case kStepL3Smmu:
    case kStepL3Memory:
      ops.note("checkpoint step=%d sensor=%u group=%u smr=%08x s2cr=%08x bus=%#llx pa=%#llx bytes=%llu", step, sensor, plan_.slot,
               ops.rd(kSmmu + iova::smrOffset(plan_.slot)), ops.rd(kSmmu + iova::s2crOffset(plan_.slot)),
               (unsigned long long)r_.busAddr, (unsigned long long)d_.pa, (unsigned long long)d_.bytes);
      break;
    case kStepL3CsidReset:
      ops.note("checkpoint step=%d sensor=%u csid-top=%08x", step, sensor, ops.rd(kCsidLite0 + kCsidTopStatus));
      break;
    case kStepL3Wm:
      ops.note("checkpoint step=%d sensor=%u wm-cfg=%08x addr=%08x incr=%08x", step, sensor,
               ops.rd(kTfeLite0 + kWm0 + kWmCfg), ops.rd(kTfeLite0 + kWm0 + kWmImageAddr), ops.rd(kTfeLite0 + kWm0 + kWmFrameIncr));
      break;
    case kStepL3Csid:
      ops.note("checkpoint step=%d sensor=%u rx-cfg0=%08x rdi-cfg0=%08x cfg1=%08x ctrl=%08x", step, sensor,
               ops.rd(kCsidLite0 + kCsidRxCfg0), ops.rd(kCsidLite0 + kCsidRdiCfg0),
               ops.rd(kCsidLite0 + kCsidRdiCfg1), ops.rd(kCsidLite0 + kCsidRdiCtrl));
      break;
    case kStepL3Phy:
      ops.note("checkpoint step=%d sensor=%u phy=%u version=%08x ctrl5=%08x ctrl6=%08x settle=%u writes=%u", step, sensor,
               f_->csiphy, r_.phyVersion, ops.rd(ctrl(5)), ops.rd(ctrl(6)), r_.settle, r_.phyWritten);
      break;
    case kStepL3Sensor2:
      ops.note("checkpoint step=%d sensor=%u table-writes=%u controls=%u readback=%u exposure=%u gain=%u", step, sensor,
               r_.tableWrites, r_.controlWrites, r_.readBack, r_.readExposure, r_.readGain);
      break;
    }
  }

  uint32_t rcgOf(unsigned i) const { return i == kL3RcgTimer ? csiTimerRcg(f_->csiphy) : kL3Rcgs[i].off; }
  uint32_t branchOf(unsigned i) const
  {
    return i == kL3BranchPhy ? csiphyBranch(f_->csiphy) : i == kL3BranchTimer ? csiTimerBranch(f_->csiphy) : kL3Branches[i].off;
  }
  uint64_t common() const { return csiphyBase(f_->csiphy) + kCsiphyTableCommon; }
  uint64_t ctrl(unsigned n) const { return common() + 4u * n; }
  uint64_t status(unsigned n) const { return common() + kCsiphyTableStatus + 4u * n; }

  // The shared-RCG switch (level 2's rcgSet): the root forced on, CFG, UPDATE, the root released.
  bool rcgSet(uint64_t base, uint32_t cfg, const char *what)
  {
    if (!put(base, ops.rd(base) | kRcgRootEn, "RCG CMD: ROOT_EN (forced on for the switch)")) return false;
    bool ok = poll(base, kRcgRootOff, 0, kRcgUpdatePolls);
    if (ok) {
      ok = put(base + kRcgCfg, (ops.rd(base + kRcgCfg) & ~kRcgCfgMask) | cfg, what);
      ok = ok && put(base, ops.rd(base) | kRcgUpdate, "RCG CMD: UPDATE");
      ok = ok && poll(base, kRcgUpdate, 0, kRcgUpdatePolls);
    }
    put(base, ops.rd(base) & ~kRcgRootEn, "RCG CMD: ROOT_EN released");
    return ok;
  }

  // --------------------------------------------------------------------------------------------------------------- up
  bool up(Sensor which, const Loader &loader, const Pmic &pmic, const SurveyOptions &so, Survey &survey)
  {
    ops.step(kStepL3Sensor, "the sensor: level 2's power-up and chip ID (TITAN_TOP, CAMCC's domains, the rear's MCLK at 24 MHz)");
    if (!s.begin(which, loader, pmic, so, survey)) return fail(kStepL3Sensor, StreamFailure::sensor, failureName(s.result().failure));
    {   // the chip ID now (level 2's line comes after the power-down: c3rp/c3r never printed it)
      const SensorResult &id = s.result();
      ops.note("%s %s: chip ID %#06x (expected %#06x): OK over %s after %u tr%s; MCLK %u Hz", f_->name, f_->part, id.id, f_->idValue, id.bus,
               id.tries, id.tries == 1 ? "y" : "ies", id.mclkHz);
    }
    if (!s.ownsTitan()) return fail(kStepL3Sensor, StreamFailure::refused, "TITAN_TOP was already on (someone else's CAMSS)");
    if (stopHere(kStepL3Sensor)) return false;

    ops.step(kStepL3Bus, "MM1 on (the camera NoC; the shared multimedia votes)");
    if (ops.mmBus(true)) return fail(kStepL3Bus, StreamFailure::votes);
    u_.mm1 = true;
    checkpoint(kStepL3Bus);
    ops.step(kStepL3Axi, "GCC camera HF AXI on (where off; halt check skipped, as Linux)");
    const uint32_t axi = ops.rd(kGcc + kGccCameraHfAxi);
    if (!branchEnabled(axi)) {
      ops.gccLock(true);
      const bool ok = put(kGcc + kGccCameraHfAxi, axi | kCbcrEnable, "GCC camera HF AXI: CLK_ENABLE");
      ops.gccLock(false);
      if (!ok) return fail(kStepL3Axi, StreamFailure::allowlist);
      u_.hfAxi = true;
    }
    if (stopHere(kStepL3Axi)) return false;

    ops.step(kStepL3Pll, "CAMCC PLL0 1200 MHz (Linux's configuration when not running), RUN, LOCK_DET, outputs, OUTCTRL");
    if (!pll0On()) return false;
    if (stopHere(kStepL3Pll)) return false;

    ops.step(kStepL3Clocks, "the clock sources (cphy_rx, the PHY timer, ife_lite, ife_lite_csid 400 MHz; camnoc_rt_axi 200 MHz), the branches");
    for (unsigned i = 0; i < kL3RcgCount; ++i) {
      const uint64_t base = kCamCc + rcgOf(i);
      const uint32_t cfg = ops.rd(base + kRcgCfg);
      if ((cfg & kRcgCfgMask) == kL3Rcgs[i].cfg) continue;
      u_.rcg[i] = true;
      u_.rcgCfg[i] = cfg;
      if (!rcgSet(base, kL3Rcgs[i].cfg, kL3Rcgs[i].name)) return fail(kStepL3Clocks, StreamFailure::rcg, kL3Rcgs[i].name);
    }
    for (unsigned i = 0; i < kL3BranchCount; ++i) {
      const uint64_t cbcr = kCamCc + branchOf(i);
      const uint32_t v = ops.rd(cbcr);
      if (branchEnabled(v) && (branchRunning(v) || !kL3Branches[i].halt)) continue;
      u_.branch[i] = true;
      if (!put(cbcr, v | kCbcrEnable, kL3Branches[i].name)) return fail(kStepL3Clocks, StreamFailure::allowlist);
      if (kL3Branches[i].halt && !poll(cbcr, kCbcrClkOff, 0, kBranchPollUs))
        return fail(kStepL3Clocks, StreamFailure::branch, kL3Branches[i].name);
    }
    if (stopHere(kStepL3Clocks)) return false;

    ops.step(kStepL3Versions, "CSID-lite0 and TFE-lite0 HW_VERSION");
    r_.csidVersion = ops.rd(kCsidLite0);
    r_.tfeVersion = ops.rd(kTfeLite0);
    ops.note("csid-lite0 HW_VERSION %08x, tfe-lite0 HW_VERSION %08x", r_.csidVersion, r_.tfeVersion);
    if (stopHere(kStepL3Versions)) return false;

    ops.step(kStepL3Smmu, "the SMMU route of stream 0x1c00 on apps_smmu 0x15000000 (as the boot chain left it, else our window)");
    plan_ = planRoute(kSmmuBytes, [this](uint32_t off) { return ops.rd(kSmmu + off); });
    r_.route = plan_.route;
    r_.routeWhy = plan_.why;
    if (plan_.route == Route::window) {   // what the release puts back (CameraSmmu.h: only what this SMMU accepts)
      ops.note("smmu: window: group %u (found smr %08x s2cr %08x%s), bank %u of %u (found sctlr %08x cbar %08x%s cba2r %08x; tcr %08x "
               "ttbr0 %08x%08x mair0 %08x)",
               plan_.slot, plan_.foundSmr, plan_.foundS2cr, s2crRestorable(plan_.foundS2cr, plan_.window.banks) ? "" : ": not restorable",
               plan_.bank, plan_.window.banks, plan_.foundSctlr, plan_.foundCbar, cbarRestorable(plan_.foundCbar, plan_.window.idr0) ? "" : ": not restorable",
               plan_.foundCba2r, plan_.foundBank[1], plan_.foundBank[3], plan_.foundBank[2], plan_.foundBank[7]);
    } else {
      ops.note("smmu: route %s (%s): group %u smr %08x s2cr %08x", routeName(plan_.route), plan_.why ? plan_.why : "-", plan_.slot,
               plan_.smr, plan_.s2cr);
    }
    if (plan_.route != Route::window)
      return fail(kStepL3Smmu, StreamFailure::refused,
                  plan_.route == Route::bypass ? "RAW DMA requires a bounded translating window" : plan_.why);
    if (stopHere(kStepL3Smmu)) return false;

    ops.step(kStepL3Memory, "the frame buffer (stride x height + a guard, 4 KiB L3 pages), filled, cleaned to the PoC; the window applied");
    FrameLayout layout;
    if (!frameLayout(r_.width, r_.height, layout))
      return fail(kStepL3Memory, StreamFailure::memory, "the mode does not fit the guarded RAW10 window");
    r_.frameBytes = layout.payload;
    r_.bytes = layout.arena;
    if (!ops.dmaAlloc(r_.bytes, true, d_)) return fail(kStepL3Memory, StreamFailure::memory);
    u_.dma = true;
    const uint32_t needPages = uint32_t(r_.bytes / kIovaPageBytes);
    const unsigned needTablePages = iova::tablePagesForRange(kIovaWindowBase, uint32_t(r_.bytes));
    if (!d_.cpu || !d_.pagePas || d_.pageCount < needPages || d_.bytes < r_.bytes ||
        !d_.tables || !d_.tablePa || (d_.tablePa & 0xfffu) || d_.tablePages < needTablePages ||
        d_.tableBytes < uint64_t(needTablePages) * kIovaPageBytes)
      return fail(kStepL3Memory, StreamFailure::memory, "invalid DMA allocation");
    const uint64_t paLimit = 1ull << iova::kPaBits[plan_.window.pasize];
    r_.pa = d_.pagePas[0];
    memset(d_.cpu, 0, r_.frameBytes);
    memset(d_.cpu + r_.frameBytes, 0xa5, size_t(r_.bytes - r_.frameBytes));
    ops.cacheClean(d_.cpu, r_.bytes);
    {
      if (!iova::buildPageWindow(window_, d_.tables, d_.tablePagePa, d_.tablePages, d_.pagePas, needPages,
                                 kIovaWindowBase, paLimit))
        return fail(kStepL3Memory, StreamFailure::smmu, "the window's table does not translate the buffer");
      for (uint32_t i = 0; i < needPages; ++i) {
        if (iova::translate(window_, uint64_t(kIovaWindowBase) + uint64_t(i) * kIovaPageBytes) != d_.pagePas[i])
          return fail(kStepL3Memory, StreamFailure::smmu, "the window's table does not translate every page");
      }
      if (iova::translate(window_, kIovaWindowBase - kIovaPageBytes) != 0 ||
          iova::translate(window_, kIovaWindowBase + r_.bytes - 1) != d_.pagePas[needPages - 1] + (kIovaPageBytes - 1) ||
          iova::translate(window_, kIovaWindowBase + r_.bytes) != 0)
        return fail(kStepL3Memory, StreamFailure::smmu, "the window's guard bounds failed");
      ops.cacheClean(d_.tables, d_.tableBytes);
      u_.route = true;
      unsigned spins = 0;
      const char *e = iova::apply(plan_.window, kCamStream, window_.tablePa, [this](uint32_t off) { return ops.rd(kSmmu + off); },
                                  [this](uint32_t off, uint32_t v) { put(kSmmu + off, v, "SMMU: the window"); },
                                  [this, &spins]() {
                                    ops.udelay(1);
                                    return ++spins > 10000;
                                  });
      if (opt.liveDiagnostics)
        ops.note("dma context sensor=%u phase=%s bank=%u sctlr=%08x policy=terminate-poll applied=%u", rear_ ? 1 : 2,
                 livePhase(), plan_.bank, ops.rd(kSmmu + plan_.window.cb + iova::kCbSctlr), !e);
      if (e) return fail(kStepL3Memory, StreamFailure::smmu, e);
      r_.busAddr = kIovaWindowBase;
    }
    if (stopHere(kStepL3Memory)) return false;

    ops.step(kStepL3CsidReset, "CSID-lite0 reset (RST_DONE within 500 ms)");
    const uint64_t c = kCsidLite0;
    if (!resetCsid()) return fail(kStepL3CsidReset, StreamFailure::csidReset);
    if (stopHere(kStepL3CsidReset)) return false;

    ops.step(kStepL3Wm, "TFE-lite0 write master 0: frame mode, the frame increment, the buffer's address");
    const uint64_t t = kTfeLite0, wm = kTfeLite0 + kWm0;
    u_.wm = true;
    wmEver_ = true;
    put(t + kTfeCgcOverride, kWmCgcAll, "TFE bus CGC override: all");
    put(t + kTfeTestBus, 0, "TFE bus test bus: off");
    put(wm + kWmFrameIncr, r_.frameBytes >> 8, "WM0 FRAME_INCR: stride x height >> 8");
    put(wm + kWmImageCfg0, 0xffff, "WM0 IMAGE_CFG_0: the default width");
    put(wm + kWmImageCfg2, 0xffff, "WM0 IMAGE_CFG_2: the default stride");
    put(wm + kWmPacker, 0, "WM0 PACKER_CFG: 0");
    put(wm + kWmSubPeriod, 0, "WM0 IRQ subsample period 0");
    put(wm + kWmSubPattern, 1, "WM0 IRQ subsample pattern 1");
    put(wm + kWmPrefetch, 1, "WM0 MMU prefetch on");
    put(wm + kWmPrefetchMax, 0xffffffffu, "WM0 MMU prefetch max offset");
    put(wm + kWmCfg, kWmEnable | kWmFrameMode, "WM0 CFG: enable, frame mode");
    put(wm + kWmImageAddr, uint32_t(r_.busAddr >> 8), "WM0 IMAGE_ADDR: the buffer >> 8");
    if (stopHere(kStepL3Wm)) return false;

    u_.csid = true;
    ops.step(kStepL3Csid, "CSID-lite0: RX (4 lanes, the PHY, lane map 3210), RDI0 RAW10 payload-only MIPI-packed, masks, AUP/RUP x2, start");
    put(c + kCsidRxCfg0, csidRxCfg0(f_->lanes, f_->csiphy), "CSID RX_CFG0: lanes - 1, lane map, PHY + 1");
    put(c + kCsidRxCfg1, 1, "CSID RX_CFG1: ECC correction");
    put(c + kCsidRdiCfg0, kRdiCfg0Base, "CSID RDI0 CFG0: RAW10 (0x2b), payload only, VC 0, timestamps");
    if (opt.liveDiagnostics)
      put(c + kCsidRdiMeasureCtrl, ops.rd(c + kCsidRdiMeasureCtrl) & ~kRdiMeasureCompare, "CSID RDI0: disable dimension comparisons");
    put(c + kCsidRdiCfg1, kRdiCfg1Mipi | (opt.liveDiagnostics ? kRdiMeasureEnable : 0), "CSID RDI0 CFG1: MIPI packing");
    put(c + kCsidRdiCtrl, 0, "CSID RDI0 CTRL: 0");
    put(c + kCsidRdiCfg0, ops.rd(c + kCsidRdiCfg0) | kRdiCfg0Enable, "CSID RDI0 CFG0: enable");
    put(c + kCsidRxMask, 0xffffffffu, "CSID CSI2 RX IRQ mask: all (polled; no interrupt is attached)");
    put(c + kCsidRdiMask, kRdiMaskL3, "CSID RDI0 IRQ mask: SOF/EOF/RUP_DONE/errors (polled)");
    if (opt.live) {
      // Queue exactly one target. Repeating the AUP would permit hardware to
      // write the same address again while CPU consumption is in progress.
      put(c + kCsidRupAup, kCsidAupRdi0, "CSID RUP_AUP: single private DMA target");
      targetPending_ = true;
      put(c + kCsidRupAup, kCsidRupRdi0, "CSID RUP_AUP: RUP RDI0");
      put(c + kCsidRupAup, kCsidRupRdi0, "CSID RUP_AUP: RUP RDI0");
    } else for (unsigned k = 0; k < 2; ++k) {
      rup_ |= kCsidAupRdi0;
      put(c + kCsidRupAup, rup_, "CSID RUP_AUP: AUP RDI0");
      rup_ |= kCsidRupRdi0;
      put(c + kCsidRupAup, rup_, "CSID RUP_AUP: RUP RDI0");
    }
    put(c + kCsidRdiCtrl, 1, "CSID RDI0 CTRL: start");
    if (stopHere(kStepL3Csid)) return false;

    ops.step(kStepL3Phy, "the CSIPHY: reset, version, lanes, the lane table with the settle count, interrupts masked");
    u_.phy = true;
    put(ctrl(0), 1, "CSIPHY CTRL0: reset");
    ops.udelay(kCsiphyResetUs);
    put(ctrl(0), 0, "CSIPHY CTRL0: out of reset");
    put(ctrl(6), kCsiphyShowRevId, "CSIPHY CTRL6: SHOW_REV_ID");
    r_.phyVersion = (ops.rd(status(12)) & 0xffu) | (ops.rd(status(13)) & 0xffu) << 8 | (ops.rd(status(14)) & 0xffu) << 16 |
                    (ops.rd(status(15)) & 0xffu) << 24;
    r_.settle = csiphySettle(f_->linkHz, kL3Rcgs[kL3RcgTimer].hz);
    put(ctrl(5), csiphyLaneMask(f_->lanes), "CSIPHY CTRL5: clock enable, data lanes 0-3");
    put(ctrl(6), kCsiphyPwrdnB, "CSIPHY CTRL6: COMMON_PWRDN_B");
    put(ctrl(7), kCsiphyCtrl7, "CSIPHY CTRL7: 2");
    put(ctrl(0), 0, "CSIPHY CTRL0: 0");
    const uint64_t phy = csiphyBase(f_->csiphy);
    for (const CsiphyLaneReg &e : kCsiphyLaneRegs) {
      if (e.kind == 4 || e.kind == 7) {   // dnp, skew calibration: not written (as the driver)
        ++r_.phySkipped;
        continue;
      }
      if (!putQuiet(phy + e.offset, e.kind == 2 ? r_.settle : e.value)) return fail(kStepL3Phy, StreamFailure::allowlist);
      ++r_.phyWritten;
      if (e.delayUs) ops.udelay(e.delayUs);
    }
    for (unsigned n = 11; n <= 21; ++n) putQuiet(ctrl(n), 0);
    ops.note("csiphy%u: version %08x; the lane table: %u entries written (settle %u for %u Hz), %u skipped (skew calibration); "
             "interrupts masked",
             f_->csiphy, r_.phyVersion, r_.phyWritten, r_.settle, f_->linkHz, r_.phySkipped);
    if (stopHere(kStepL3Phy)) return false;

    ops.step(kStepL3Sensor2, rear_ ? "the S5KJN1's tables (start, init, mode 4080x3072), its controls, stream on"
                                   : "the OV32D40's tables (start, init, mode 3264x1836), stream on");
    if (!sensorTables()) return false;
    return true;
  }

  bool pll0On()
  {
    const uint64_t p = kCamCc + kCcPll0;
    const uint32_t mode = ops.rd(p), opmode = ops.rd(p + kPllOpmode);
    if (pllRunning(mode, opmode)) {
      if ((ops.rd(p + kTaycanL) & 0xffffu) != (kPll0LVal & 0xffffu))
        return fail(kStepL3Pll, StreamFailure::pll, "PLL0 runs at another rate (someone else's)");
      ops.note("pll0: found running at Linux's rate: used as it is");
      return true;
    }
    if (ops.rd(p + kTaycanUserCtl) & (1u << 25)) return fail(kStepL3Pll, StreamFailure::pll, "PLL0 in FSM vote mode");
    put(p + kTaycanL, kPll0LVal, "PLL0 L_VAL: 0x3e, CAL_L 0x44");
    put(p + kTaycanAlpha, kPll0Alpha, "PLL0 ALPHA: 0x8000 (1200 MHz)");
    put(p + kTaycanConfigCtl, kPll0ConfigCtl, "PLL0 CONFIG_CTL");
    put(p + kTaycanConfigCtlU, kPll0ConfigCtlU, "PLL0 CONFIG_CTL_U");
    put(p + kTaycanConfigCtlU1, kPll0ConfigCtlU1, "PLL0 CONFIG_CTL_U1");
    put(p + kTaycanUserCtl, kPll0UserCtl, "PLL0 USER_CTL: even /2, odd /3");
    put(p + kTaycanUserCtlU, kPll0UserCtlU, "PLL0 USER_CTL_U");
    put(p, ops.rd(p) & ~kPllOutctrl, "PLL0 MODE: OUTCTRL off");
    put(p + kPllOpmode, 0, "PLL0 OPMODE: standby");
    put(p, ops.rd(p) | kPllResetN, "PLL0 MODE: RESET_N");
    u_.pllConfigured = true;
    u_.pll = true;
    put(p, ops.rd(p) | kPllResetN, "PLL0 MODE: RESET_N");
    put(p + kPllOpmode, 1, "PLL0 OPMODE: run");
    if (!poll(p, kPllLockDet, kPllLockDet, kPllLockUs)) return fail(kStepL3Pll, StreamFailure::pll, "no LOCK_DET within 1.5 ms");
    put(p + kTaycanUserCtl, ops.rd(p + kTaycanUserCtl) | kPllOutputs, "PLL0 USER_CTL: outputs on");
    put(p, ops.rd(p) | kPllOutctrl, "PLL0 MODE: OUTCTRL");
    return true;
  }
  void pll0Off()
  {
    if (!u_.pll) return;
    const uint64_t p = kCamCc + kCcPll0;
    put(p, ops.rd(p) & ~kPllOutctrl, "PLL0 MODE: OUTCTRL off");
    put(p + kTaycanUserCtl, ops.rd(p + kTaycanUserCtl) & ~kPllOutputs, "PLL0 USER_CTL: outputs off");
    put(p + kPllOpmode, 0, "PLL0 OPMODE: standby");
    u_.pll = false;
  }

  // The off table attempts every write, including stream-off itself, after a bus error.
  bool section(const char *kind, const char *name, bool soft = false)
  {
    const CameraTableSection *t = tableSection(rear_ ? "s5kjn1" : "ov32d40", kind, name);
    if (!t) return soft ? false : fail(kStepL3Sensor2, StreamFailure::table, "a table section is missing");
    bool ok = true;
    for (uint32_t k = t->first; k < t->first + t->words; k += 2) {
      const uint32_t a = kCameraTableWords[k], v = kCameraTableWords[k + 1];
      if ((a >> 16) == 0xffffu) {
        ops.udelay(v);
        continue;
      }
      if (s.sensorWrite(uint16_t(a & 0xffffu), a >> 30, v)) ++r_.tableWrites;
      else if (!soft) return fail(kStepL3Sensor2, StreamFailure::table, kind);
      else ok = false;
    }
    return ok;
  }
  bool control(uint16_t reg, unsigned bytes, uint32_t value)
  {
    if (!s.sensorWrite(reg, bytes, value)) return fail(kStepL3Sensor2, StreamFailure::table, "a control");
    ++r_.controlWrites;
    return true;
  }
  bool sensorTables()
  {
    const CameraTableMode *m = mode_;
    if (!section("start", nullptr) || !section("init", nullptr) || !section("mode", m->name)) return false;
    // The controls (CameraHw.h ExposureFacts): the rear's exposure (the mode's default lines), analogue gain (its colour bars: the
    // option's; the scene: the driver's default, where the exposure loop starts), frame length, native orientation, the test pattern;
    // the front's exposure and gain at its driver's defaults and its test pattern off, as its driver's control setup writes them.
    const ExposureFacts &f = xf();
    r_.exposure = rear_ ? m->c : f.eDefault;
    r_.gain = rear_ && !aeOn() ? opt.gain : f.gDefault;
    if (rear_) {
      if (!control(kS5kOrientation, 1, 0) || !control(f.eReg, f.eBytes, r_.exposure) || !control(f.gReg, f.gBytes, r_.gain) ||
          !control(0x0340, 2, m->b) || !control(kS5kTestPattern, 2, opt.pattern ? 2u : 0u))
        return false;
    } else {
      if (!control(f.eReg, f.eBytes, r_.exposure) || !control(f.gReg, f.gBytes, r_.gain) || !control(kOvPatternCtl, 1, kOvPatternCtlOff) ||
          !control(kOvTestPattern, 1, 0))
        return false;
    }
    {   // what the sensor holds now (a register the sensor does not keep reads back otherwise)
      uint8_t e[3] = {}, g[2] = {};
      r_.readBack = s.sensorRead(f.eReg, e, f.eBytes) && s.sensorRead(f.gReg, g, f.gBytes);
      for (unsigned i = 0; i < f.eBytes; ++i) r_.readExposure = r_.readExposure << 8 | e[i];
      for (unsigned i = 0; i < f.gBytes; ++i) r_.readGain = r_.readGain << 8 | g[i];
      ops.note("controls: exposure %u (%#x) gain %u (%#x) written; read back %s: exposure %u gain %u", r_.exposure, f.eReg, r_.gain, f.gReg,
               r_.readBack ? "ok" : "FAILED", r_.readExposure, r_.readGain);
    }
    if (stopHere(kStepL3Sensor2)) {
      ops.note("stopped before stream-on (piano-camera-stop=%d): the tables and controls written, the stream-on table not", opt.stopAt);
      return false;
    }
    // What CSID-lite0 holds before any frame (a BUF_DONE or error set now is not the sensor's), logged and cleared, so the stream
    // counts only what comes after stream-on.
    const uint64_t c = kCsidLite0;
    r_.preTop = ops.rd(c + kCsidTopStatus);
    r_.preBuf = ops.rd(c + kCsidBufStatus);
    r_.preRx = ops.rd(c + kCsidRxStatus);
    r_.preRdi = ops.rd(c + kCsidRdiStatus);
    if (r_.preTop | r_.preBuf | r_.preRx | r_.preRdi) {
      putQuiet(c + kCsidTopClear, r_.preTop);
      putQuiet(c + kCsidBufClear, r_.preBuf);
      putQuiet(c + kCsidRxClear, r_.preRx);
      putQuiet(c + kCsidRdiClear, r_.preRdi);
      putQuiet(c + kCsidIrqCmd, 1);
    }
    u_.streaming = true;
    if (!section("on", nullptr)) return false;
    r_.streamed = true;
    uint8_t on = 0;
    const bool readOn = s.sensorRead(0x0100, &on, 1);
    ops.note("checkpoint step=312 sensor=%u event=stream-on reg0100=%02x readback=%u", rear_ ? 1 : 2, on, readOn);
    return true;
  }

  // ------------------------------------------------------------------------------------------------------------- stream
  // The exposure loop first when it runs (the scene: exposureLoop), then opt.frames frames (waitFrame).
  void stream()
  {
    ops.step(kStepL3Stream, "the stream: SOF/EOF/BUF_DONE polled, the write master re-armed after each frame");
    ops.note("checkpoint step=320 sensor=%u event=poll-start top=%08x buf=%08x rx=%08x rdi=%08x wm=%08x", rear_ ? 1 : 2,
             ops.rd(kCsidLite0 + kCsidTopStatus), ops.rd(kCsidLite0 + kCsidBufStatus),
             ops.rd(kCsidLite0 + kCsidRxStatus), ops.rd(kCsidLite0 + kCsidRdiStatus), ops.rd(kTfeLite0 + kWm0 + kWmCfg));
    t0_ = ops.nowUs();
    // the exposure loop's frames on top of the stream's own bound
    const uint64_t loopUs = !opt.live && aeOn() ? uint64_t(opt.aeSteps) * (opt.aeSettle + 1) * opt.frameMs * 1000 : 0;
    deadline_ = t0_ + uint64_t(opt.timeoutMs) * 1000 + loopUs;
    frameDeadline_ = t0_ + uint64_t(opt.firstFrameMs) * 1000;
    last_ = t0_;
    rdiSince_ = rxSince_ = 0;
    sofLogged_ = eofLogged_ = 0;
    if (opt.live)
      streamLive();
    else if (!aeOn() || exposureLoop())
      while (r_.bufDone < opt.frames && waitFrame(true)) {
      }
    r_.streamUs = ops.nowUs() - t0_;
    if (!quarantined_) readPhyStatus(r_.phyStatus);
  }

  bool guardIntact()
  {
    ops.cacheInvalidate(d_.cpu + r_.frameBytes, r_.bytes - r_.frameBytes);
    for (uint64_t i = r_.frameBytes; i < r_.bytes; ++i)
      if (d_.cpu[i] != 0xa5) {
        r_.stats.guardFirstBad = uint32_t(i - r_.frameBytes);
        guardBadValue_ = d_.cpu[i];
        return false;
      }
    return true;
  }

  const char *livePhase() const { return opt.liveProbeFrames ? "bounded" : "app"; }

  void readDmaFault()
  {
    r_.fault = iova::fault(plan_.window, [this](uint32_t off) { return ops.rd(kSmmu + off); });
    r_.faultRead = true;
  }

  void traceLiveFrame()
  {
    const uint64_t c = kCsidLite0, wm = kTfeLite0 + kWm0;
    const uint32_t measure = ops.rd(c + kCsidRdiMeasure0);
    const uint32_t ping = ops.rd(c + kCsidRdiBytesPing), pong = ops.rd(c + kCsidRdiBytesPong);
    ops.note("dma frame sensor=%u phase=%s n=%u bus=%#llx payload=%u window=%llu wm=%08x addr=%08x incr=%08x size0=%08x size2=%08x "
             "consumed=%08x last=%08x fifo=%08x current=%08x",
             rear_ ? 1 : 2, livePhase(), r_.bufDone, (unsigned long long)r_.busAddr, r_.frameBytes, (unsigned long long)r_.bytes,
             ops.rd(wm + kWmCfg), ops.rd(wm + kWmImageAddr), ops.rd(wm + kWmFrameIncr), ops.rd(wm + kWmImageCfg0),
             ops.rd(wm + kWmImageCfg2), ops.rd(wm + kWmLastConsumed), ops.rd(wm + kWmLastFrame), ops.rd(wm + kWmFifoCount),
             ops.rd(wm + kWmCurrentAddr));
    ops.note("dma rdi sensor=%u phase=%s n=%u lines=%u measure=%08x bytes-ping=%08x bytes-pong=%08x", rear_ ? 1 : 2,
             livePhase(), r_.bufDone, measure >> 16, measure, ping, pong);
  }

  // Called on the detecting thread before any error log, sensor transaction or
  // power teardown. A CFG readback alone is not a posted-write drain. Fault the
  // owned stream as well, and retain its mapping and backing memory until reboot.
  void quarantineDma()
  {
    putQuiet(kTfeLite0 + kWm0 + kWmCfg, 0);
    r_.wmStopped = !(ops.rd(kTfeLite0 + kWm0 + kWmCfg) & kWmEnable);
    u_.wm = !r_.wmStopped;
    quarantined_ = true;
    if (!u_.route) return;
    putQuiet(kSmmu + iova::s2crOffset(plan_.slot), kS2crFault);
    if (!(r_.fault.fsr & iova::kFsrFaults)) readDmaFault();
    ops.note("dma fault sensor=%u fsr=%08x far=%08x%08x fsynr=%08x gfsr=%08x phase=%s frame=%u", rear_ ? 1 : 2,
             r_.fault.fsr, r_.fault.farHi, r_.fault.farLo, r_.fault.fsynr0, r_.fault.gfsr, livePhase(), r_.bufDone);
    const uint32_t blocked = ops.rd(kSmmu + iova::s2crOffset(plan_.slot));
    ops.note("dma fence sensor=%u wm-stopped=%u s2cr=%08x pending=%u guard-offset=%u value=%02x", rear_ ? 1 : 2,
             r_.wmStopped, blocked, targetPending_, r_.stats.guardFirstBad, guardBadValue_);
  }

  // A poll reads only the fault status: the guard is a scan of the arena's tail, and an overrun stays inside it until
  // the frame's BUF_DONE, where it is checked before the CPU takes the frame.
  bool checkLiveDma(int step, bool guard = true)
  {
    if (!opt.live || !u_.route || !u_.dma) return true;
    if (ops.rd(kSmmu + plan_.window.cb + iova::kCbFsr) & iova::kFsrFaults) {
      readDmaFault();
      quarantineDma();
      return fail(step, StreamFailure::smmu, "live DMA translation fault; resources quarantined");
    }
    if (guard && !guardIntact()) {
      liveGuardIntact_ = false;
      quarantineDma();
      return fail(step, StreamFailure::guard, "live DMA guard changed; resources quarantined");
    }
    return true;
  }

  void streamLive()
  {
    uint64_t nextPublish = 0;
    AeStep current, previous;
    bool havePrevious = false;
    unsigned nextAe = 1;
    ops.note("abi2 live %s mode %ux%u RAW10 stride %u", f_->name, r_.width, r_.height, r_.frameBytes / r_.height);
    while (waitFrame(true)) {
      // BUF_DONE consumed the single queued address. The private DMA target
      // stays unarmed during cache synchronization, copy and AE sampling.
      if (!checkLiveDma(kStepL3Stream) || ops.liveCancelled()) break;
      if (opt.liveDiagnostics && r_.bufDone <= 20) traceLiveFrame();
      if (opt.liveProbeFrames) {
        if (r_.bufDone >= opt.liveProbeFrames) break;
      } else if (sofTicks_ && sequence_ > completedSequence_) {
        const uint64_t missing = sequence_ - completedSequence_ - 1;
        const uint64_t at = captureUs_;
        const bool publish = !nextPublish || at + 2000 >= nextPublish;
        if (publish) {
          if (!nextPublish || at > nextPublish + 66667) nextPublish = at;
          nextPublish += 66667;
          ops.cacheInvalidate(d_.cpu, r_.frameBytes);
          ops.liveFrame(d_.cpu, r_, sequence_, sofTicks_, missing);
        } else {
          ops.livePaced(missing);
        }
        completedSequence_ = sequence_;
      } else {
        ops.livePaced(1);
      }
      sofTicks_ = 0;
      if (aeOn() && r_.bufDone >= nextAe) {
        current = AeStep{};
        current.exposure = r_.exposure;
        current.gain = r_.gain;
        aeSample(current);
        const auto &f = xf();
        uint64_t ev = uint64_t(current.exposure) * current.gain, next = ev;
        const uint64_t prevEv = uint64_t(previous.exposure) * previous.gain;
        r_.aeVerdict = aeRule(current, havePrevious ? &previous : nullptr, ev, prevEv, uint64_t(f.eMin) * f.gMin,
                              uint64_t(eMax()) * f.gMax, opt.aeTarget, next);
        ++r_.aeCount;
        if (r_.aeVerdict == AeVerdict::none) {
          uint32_t e, g;
          if (!aeSplit(f, eMax(), next, e, g) || !aeApply(e, g)) {
            fail(kStepL3Stream, StreamFailure::table, "continuous exposure control failed");
            break;
          }
        }
        previous = current;
        havePrevious = true;
        nextAe = r_.bufDone + 6;
      }
      if (ops.liveCancelled()) break;
      if (opt.liveProbeFrames && ops.nowUs() >= deadline_) {
        fail(kStepL3Stream, StreamFailure::frameTimeout, "bounded live stream deadline");
        break;
      }
      putQuiet(kTfeLite0 + kWm0 + kWmImageAddr, uint32_t(r_.busAddr >> 8));
      putQuiet(kCsidLite0 + kCsidRupAup, kCsidAupRdi0);
      targetPending_ = true;
    }
  }

  // One frame (a BUF_DONE of RDI0 at least opt.staleUs after stream-on and after the previous frame), re-arming the write master
  // with the same buffer after it: `final` frames are the stream's (counted, timed, the last one not re-armed: only it is
  // analysed); the exposure loop's are counted apart and always re-armed. Every poll reads the four status words (each cleared once
  // seen), so nothing set between polls is lost. False (and the stream failed) when no frame came in time: the first within
  // firstFrameMs, each next within frameMs, all within the stream's bound.
  bool waitFrame(bool final)
  {
    const uint64_t c = kCsidLite0, wm = kTfeLite0 + kWm0;
    for (;;) {
      // Cancellation revokes future submissions, not the in-flight target.
      // Drain that target to BUF_DONE under the same bounded deadline first.
      if (opt.live && ops.liveCancelled() && !targetPending_) return false;
      if (!checkLiveDma(kStepL3Stream, false)) return false;
      ++r_.polls;
      const uint32_t top = ops.rd(c + kCsidTopStatus), buf = ops.rd(c + kCsidBufStatus), rx = ops.rd(c + kCsidRxStatus),
                     rdi = ops.rd(c + kCsidRdiStatus);
      const uint64_t now = ops.nowUs(), at = now - t0_;
      r_.topOr |= top;
      r_.bufOr |= buf;
      r_.rxOr |= rx;
      r_.rdiOr |= rdi;
      rdiSince_ |= rdi;
      rxSince_ |= rx;
      if (rx && !r_.rxFirst) {
        r_.rxFirst = rx;
        r_.rxFirstUs = at;
      }
      if ((rdi & kRdiErrors) && !r_.rdiErrFirst) {
        r_.rdiErrFirst = rdi & kRdiErrors;
        r_.rdiErrFirstUs = at;
      }
      if (final && (rdi & kRdiInputSof)) {
        if (opt.live) {
          ++sequence_;
          sofTicks_ = ops.hostTicks();
          captureUs_ = now;
        }
        ++r_.sof;
        if (sofLogged_ < StreamResult::kFrameLog && sofLogged_ <= r_.bufDone) r_.sofUs[sofLogged_++] = at;
      }
      if (final && (rdi & kRdiInputEof)) {
        ++r_.eof;
        if (eofLogged_ < StreamResult::kFrameLog && eofLogged_ <= r_.bufDone) r_.eofUs[eofLogged_++] = at;
      }
      if (rdi & kRdiRupDone) {
        ++r_.rupDone;
        rup_ &= ~(kCsidRupRdi0 | kCsidAupRdi0);   // the hardware consumed them (the driver clears its copy here)
      }
      if (top | buf | rx | rdi) {
        putQuiet(c + kCsidTopClear, top);
        putQuiet(c + kCsidBufClear, buf);
        putQuiet(c + kCsidRxClear, rx);
        putQuiet(c + kCsidRdiClear, rdi);
        putQuiet(c + kCsidIrqCmd, 1);
      }
      if (buf & kCsidBufRdi0) {
        if (now - last_ < opt.staleUs) {   // too soon after stream-on or the last frame: not a frame of the sensor's
          ++r_.staleBufDone;
        } else {
          if (!r_.firstFrameUs) {
            ops.note("checkpoint step=320 sensor=%u event=first-done top=%08x buf=%08x rx=%08x rdi=%08x after-us=%llu", rear_ ? 1 : 2,
                     top, buf, rx, rdi, (unsigned long long)at);
            r_.firstFrameUs = at;
            readPhyStatus(r_.phyStatusFirst);
            r_.phyFirstRead = true;
          } else {
            r_.lastIntervalUs = now - last_;
          }
          bool rearm = true;
          if (opt.live) targetPending_ = false;
          if (final) {
            const unsigned i = r_.bufDone++;
            if (i < StreamResult::kFrameLog) {
              r_.bufUs[i] = at;
              r_.frameRdi[i] = rdiSince_;
              r_.frameRx[i] = rxSince_;
            }
            if (sofLogged_ < r_.bufDone) sofLogged_ = r_.bufDone;   // keep the per-frame columns aligned when an SOF was not seen
            if (eofLogged_ < r_.bufDone) eofLogged_ = r_.bufDone;
            rearm = !opt.live && r_.bufDone < opt.frames;   // the same buffer again (only the last frame is analysed)
          } else {
            ++r_.aeFrames;
          }
          rdiSince_ = rxSince_ = 0;
          last_ = now;
          frameDeadline_ = now + uint64_t(opt.frameMs) * 1000;
          if (rearm) {
            putQuiet(wm + kWmImageAddr, uint32_t(r_.busAddr >> 8));
            rup_ |= kCsidAupRdi0;
            putQuiet(c + kCsidRupAup, rup_);
          }
          return true;
        }
      }
      if (now >= frameDeadline_ || ((!opt.live || opt.liveProbeFrames) && now >= deadline_)) {
        if (opt.live && targetPending_) quarantineDma();
        ops.note("checkpoint step=320 sensor=%u event=timeout top=%08x buf=%08x rx=%08x rdi=%08x wm=%08x polls=%u", rear_ ? 1 : 2,
                 top, buf, rx, rdi, ops.rd(wm + kWmCfg), r_.polls);
        fail(kStepL3Stream, r_.bufDone || r_.aeFrames ? StreamFailure::frameTimeout : StreamFailure::noFrame);
        return false;
      }
      ops.udelay(opt.pollUs);
    }
  }

  // ------------------------------------------------------------------------------------------------------- exposure loop
  bool aeOn() const { return opt.ae && (!rear_ || !opt.pattern); }
  const ExposureFacts &xf() const { return rear_ ? kRearExposure : kFrontExposure; }
  uint32_t eMax() const { return mode_ ? (rear_ ? mode_->b : mode_->c) - xf().eMargin : xf().eDefault; }
  bool aeApply(uint32_t e, uint32_t g)
  {
    const ExposureFacts &f = xf();
    if (!s.sensorWrite(f.eReg, f.eBytes, e) || !s.sensorWrite(f.gReg, f.gBytes, g)) return false;
    r_.aeWrites += 2;
    r_.exposure = e;
    r_.gain = g;
    return true;
  }
  // The line stride the write master uses, from where the first frame ends (the buffer was zeroed; the statistics' rule): the
  // packed line, or rounded up to 16 bytes when the frame runs past packed lines (the tablet's rear: 5104).
  uint32_t aeStride()
  {
    const uint32_t bpl = raw10Bytes(r_.width), padded = (bpl + 15u) & ~15u;
    if (padded == bpl || !aeStride_) {
      if (padded == bpl) return aeStride_ = bpl;
      const uint64_t from = r_.frameBytes > 65536 ? r_.frameBytes - 65536 : 0;
      ops.cacheInvalidate(d_.cpu + from, r_.frameBytes - from);
      uint64_t last = 0;
      for (uint64_t i = r_.frameBytes; i-- > from;)
        if (d_.cpu[i]) {
          last = i + 1;
          break;
        }
      aeStride_ = last > uint64_t(bpl) * r_.height ? padded : bpl;
    }
    return aeStride_;
  }
  // Rows in pairs at 64 places down the frame (all four Bayer positions), every pixel of them, from the buffer the last frame was
  // written to (invalidated from the caches first).
  void aeSample(AeStep &st)
  {
    const uint32_t bpl = raw10Bytes(r_.width), stride = aeStride();
    uint64_t sum[4] = {}, count[4] = {};
    uint32_t sat = 0;
    for (unsigned k = 0; k < 64; ++k) {
      const unsigned y0 = (k * (r_.height / 2) / 64) * 2;
      for (unsigned dy = 0; dy < 2; ++dy) {
        const unsigned y = y0 + dy;
        if (uint64_t(y) * stride + bpl > r_.frameBytes) break;
        const uint8_t *line = d_.cpu + uint64_t(y) * stride;
        ops.cacheInvalidate(line, bpl);
        for (unsigned x = 0; x + 3 < r_.width; x += 4) {
          const uint8_t *g = line + x / 4 * 5;
          for (unsigned j = 0; j < 4; ++j) {
            const uint32_t v = uint32_t(g[j]) << 2 | ((g[4] >> (2 * j)) & 3u);
            const unsigned pos = (y & 1u) * 2 + ((x + j) & 1u);
            sum[pos] += v;
            ++count[pos];
            ++st.hist[v >> 7];
            sat += v >= kRawSaturated;
          }
        }
      }
    }
    uint64_t all = 0, n = 0;
    for (unsigned p = 0; p < 4; ++p) {
      st.mean[p] = count[p] ? uint32_t(sum[p] / count[p]) : 0;
      all += sum[p];
      n += count[p];
    }
    st.samples = uint32_t(n);
    const uint32_t mean = n ? uint32_t(all / n) : 0;
    st.above = mean > kRawBlack ? mean - kRawBlack : 0;
    st.satPermille = n ? uint32_t(uint64_t(sat) * 1000 / n) : 0;
  }
  // From the driver's defaults: each sample (the first after stream-on, then aeSettle frames after each change and the next one)
  // logged as it is taken; the loop's rule (aeRule) gives the next exposure x gain or its verdict. The last controls stay for the
  // stream's frames. False when the stream failed.
  bool exposureLoop()
  {
    const ExposureFacts &f = xf();
    const uint64_t evMin = uint64_t(f.eMin) * f.gMin, evMax = uint64_t(eMax()) * f.gMax;
    ops.note("ae: the exposure loop: target %u above black (%u), at most %u samples, %u frames after each change; exposure %u..%u, "
             "gain %u..%u (%u = 1x)",
             opt.aeTarget, kRawBlack, opt.aeSteps, opt.aeSettle, f.eMin, eMax(), f.gMin, f.gMax, f.gUnit);
    unsigned wait = 1;
    for (unsigned k = 0; k < opt.aeSteps; ++k) {
      for (unsigned i = 0; i < wait; ++i)
        if (!waitFrame(false)) return false;
      AeStep &st = r_.ae[r_.aeCount < StreamResult::kAeLog ? r_.aeCount : StreamResult::kAeLog - 1];
      st = AeStep();
      st.exposure = r_.exposure;
      st.gain = r_.gain;
      aeSample(st);
      const AeStep *prev = r_.aeCount ? &r_.ae[r_.aeCount - 1] : nullptr;
      if (r_.aeCount < StreamResult::kAeLog) ++r_.aeCount;
      const uint64_t ev = uint64_t(st.exposure) * st.gain, prevEv = prev ? uint64_t(prev->exposure) * prev->gain : 0;
      uint64_t next = ev;
      AeVerdict v = aeRule(st, prev, ev, prevEv, evMin, evMax, opt.aeTarget, next);
      if (v == AeVerdict::none && k + 1 == opt.aeSteps) v = AeVerdict::steps;
      ops.note("ae %u: exposure %u gain %u (%u.%02ux): means %u/%u/%u/%u, %u above black; histogram %u %u %u %u %u %u %u %u; "
               "saturated %u.%u %%%s%s",
               k + 1, st.exposure, st.gain, st.gain / f.gUnit, st.gain % f.gUnit * 100 / f.gUnit, st.mean[0], st.mean[1], st.mean[2],
               st.mean[3], st.above, st.hist[0], st.hist[1], st.hist[2], st.hist[3], st.hist[4], st.hist[5], st.hist[6], st.hist[7],
               st.satPermille / 10, st.satPermille % 10, v == AeVerdict::none ? "" : ": ", v == AeVerdict::none ? "" : aeVerdictShort(v));
      if (v != AeVerdict::none) {
        r_.aeVerdict = v;
        return true;
      }
      uint32_t e = 0, g = 0;
      if (!aeSplit(f, eMax(), next, e, g) || !aeApply(e, g)) {
        r_.aeVerdict = AeVerdict::failed;
        ops.note("ae: a control write failed (exposure %u gain %u): the stream goes on with the last controls", e, g);
        return true;
      }
      wait = opt.aeSettle + 1;
    }
    return true;
  }
  void readPhyStatus(uint32_t *w)
  {
    for (unsigned n = 0; n < 11; ++n) w[n] = ops.rd(status(n));
  }

  bool resetCsid()
  {
    const uint64_t c = kCsidLite0;
    put(c + kCsidTopClear, kCsidRstDone | kCsidTopBufDone, "CSID TOP_IRQ_CLEAR: RST_DONE, BUF_DONE");
    put(c + kCsidTopMask, kCsidRstDone | kCsidTopBufDone, "CSID TOP_IRQ_MASK: RST_DONE, BUF_DONE");
    put(c + kCsidBufClear, kCsidBufRdi0, "CSID BUF_DONE_IRQ_CLEAR: RDI0");
    put(c + kCsidBufMask, kCsidBufRdi0, "CSID BUF_DONE_IRQ_MASK: RDI0");
    put(c + kCsidIrqCmd, 1, "CSID IRQ_CMD: clear");
    put(c + kCsidRstCfg, kCsidRstValue, "CSID RST_CFG: mode, location");
    put(c + kCsidRstCmd, kCsidRstCmdValue, "CSID RST_CMD: hardware and IRQ reset");
    bool reset = false;
    for (unsigned ms = 0; ms <= kCsidResetMs && !reset; ++ms) {
      reset = (ops.rd(c + kCsidTopStatus) & kCsidRstDone) != 0;
      if (!reset) ops.msleep(1);
    }
    if (!reset) return false;
    put(c + kCsidTopClear, kCsidRstDone, "CSID TOP_IRQ_CLEAR: RST_DONE");
    put(c + kCsidIrqCmd, 1, "CSID IRQ_CMD: clear");
    return true;
  }

  // Stop delivery first, then stop the sensor and reset the receiver while its clocks and mapping are still live.
  void stop()
  {
    ops.step(kStepL3Stop, "stop: write master and RDI0 off, sensor off, CSIPHY and CSID reset");
    const uint64_t c = kCsidLite0, wm = kTfeLite0 + kWm0;
    if (u_.wm) {
      put(wm + kWmCfg, 0, "WM0 CFG: off");
      r_.wmStopped = (ops.rd(wm + kWmCfg) & kWmEnable) == 0;
      u_.wm = !r_.wmStopped;
      if (!r_.wmStopped) {
        quarantineDma();
        fail(kStepL3Stop, StreamFailure::refused, "WM disable unconfirmed; resources quarantined");
        return;
      }
    } else {
      r_.wmStopped = true;
    }
    if (!checkLiveDma(kStepL3Stop)) return;
    if (u_.csid) {
      put(c + kCsidRdiCtrl, 0, "CSID RDI0 CTRL: stop");
      put(c + kCsidRdiCfg0, ops.rd(c + kCsidRdiCfg0) & ~kRdiCfg0Enable, "CSID RDI0 CFG0: disable");
    }
    if (u_.streaming) {
      if (!section("off", nullptr, true)) {
        ++r_.offWarnings;
        s.assertReset();
        fail(kStepL3Stop, StreamFailure::table, "sensor stream-off");
      }
      u_.streaming = false;
    }
    if (u_.phy) {
      put(ctrl(5), 0, "CSIPHY CTRL5: 0 (lanes off)");
      put(ctrl(6), 0, "CSIPHY CTRL6: 0 (powered down)");
      put(ctrl(0), 1, "CSIPHY CTRL0: reset");
      ops.udelay(kCsiphyResetUs);
      put(ctrl(0), 0, "CSIPHY CTRL0: out of reset");
      u_.phy = false;
    }
    if (u_.csid) {
      for (unsigned ms = 0; ms < opt.lateMs; ++ms) {
        if (!checkLiveDma(kStepL3Stop)) return;
        const uint32_t buf = ops.rd(c + kCsidBufStatus);
        if (buf & kCsidBufRdi0) {
          ++r_.lateFrames;
          putQuiet(c + kCsidBufClear, buf);
          putQuiet(c + kCsidIrqCmd, 1);
        }
        ops.msleep(1);
      }
      if (!resetCsid()) {
        quarantineDma();
        fail(kStepL3Stop, StreamFailure::csidReset, "receiver reset unconfirmed; resources quarantined");
        return;
      }
      u_.csid = false;
      targetPending_ = false;
    }
    ops.note("checkpoint step=330 sensor=%u wm=%08x stopped=%u rdi-ctrl=%08x phy-ctrl5=%08x late=%u", rear_ ? 1 : 2,
             ops.rd(wm + kWmCfg), r_.wmStopped, ops.rd(c + kCsidRdiCtrl), ops.rd(ctrl(5)), r_.lateFrames);
  }

  void statistics()
  {
    if (!r_.bufDone || !u_.dma || !r_.wmStopped) return;
    ops.step(kStepL3Stats, "the frame's statistics (the buffer invalidated from the caches first)");
    ops.cacheInvalidate(d_.cpu, r_.bytes);
    frameStats(d_.cpu, r_.bytes, r_.frameBytes, r_.width, r_.height, r_.stats);
  }

  // ---------------------------------------------------------------------------------------------------------------- down
  // Nothing is touched after its clock, power or vote is gone (c3rp/c3r): the SMMU window first, while the camera NoC is still voted
  // (MM1) and clocked (GCC's HF AXI, the CAMNOC branches): its release ends with the TLB invalidate and sync, which reach the camera's
  // TBU (inferred); stop() has stopped the sensor and write master and reset CSIPHY/CSID. Then the clocks in reverse,
  // PLL0, HF AXI, MM1; then level 2's power-down (the sensor's bus, TITAN_TOP collapsed, the MCLK, the rails, GCC, CAMCC's domains).
  void down()
  {
    ops.step(kStepL3Down, "power down: the SMMU window first (MM1 and the camera NoC's clocks on), the clocks, PLL0, HF AXI, MM1, then "
                          "level 2's");
    if (u_.route) {
      unsigned spins = 0;
      r_.release = releaseRoute(plan_, [this](uint32_t off) { return ops.rd(kSmmu + off); },
                                [this](uint32_t off, uint32_t v) { put(kSmmu + off, v, "SMMU: the window released"); },
                                [this, &spins]() {
                                  ops.udelay(1);
                                  return ++spins > 10000;
                                });
      if (r_.release.s2crKept)
        ops.note("smmu: group %u's S2CR left at fault (%08x): the found %08x is not a configuration of this SMMU (%u banks)", plan_.slot,
                 r_.release.s2cr, plan_.foundS2cr, plan_.window.banks);
      if (r_.release.cbarKept)
        ops.note("smmu: bank %u's CBAR/CBA2R left at %08x/%08x (stage 1, translation off): the found %08x/%08x is a context type "
                 "this SMMU lacks (IDR0 %08x)",
                 plan_.bank, r_.release.cbar, r_.release.cba2r, plan_.foundCbar, plan_.foundCba2r, plan_.window.idr0);
      if (r_.release.error) {
        ++r_.offWarnings;
        ops.note("smmu: release: %s", r_.release.error);
      } else {
        u_.route = false;
      }
    }
    bool ifeLiteOff = true;
    for (unsigned i = kL3BranchCount; i-- > 0;) {
      if (!u_.branch[i]) continue;
      const uint64_t cbcr = kCamCc + branchOf(i);
      put(cbcr, ops.rd(cbcr) & ~kCbcrEnable, kL3Branches[i].name);
      if (kL3Branches[i].halt && !poll(cbcr, kCbcrClkOff, kCbcrClkOff, kBranchPollUs)) {
        ++r_.offWarnings;
        if (branchOf(i) == kCcIfeLite) ifeLiteOff = false;
      }
      u_.branch[i] = false;
    }
    for (unsigned i = kL3RcgCount; i-- > 0;) {   // back to their sources as found, before PLL0 stops
      if (!u_.rcg[i]) continue;
      if (!rcgSet(kCamCc + rcgOf(i), u_.rcgCfg[i] & kRcgCfgMask, "RCG CFG: as found")) ++r_.offWarnings;
      u_.rcg[i] = false;
    }
    pll0Off();
    if (u_.hfAxi) {
      ops.gccLock(true);
      put(kGcc + kGccCameraHfAxi, ops.rd(kGcc + kGccCameraHfAxi) & ~kCbcrEnable, "GCC camera HF AXI: off (as found)");
      ops.gccLock(false);
      u_.hfAxi = false;
    }
    if (u_.mm1) {
      if (ops.mmBus(false)) ++r_.offWarnings;
      else u_.mm1 = false;
    }
    s.end();   // level 2's power-down: the sensor, its bus, TITAN_TOP collapsed, the MCLK, the rails, GCC, CAMCC's domains
    if (u_.dma) {
      if ((!wmEver_ || r_.wmStopped) && ifeLiteOff && !u_.route) {
        ops.dmaFree(d_);
        u_.dma = false;
        r_.bufferFreed = true;
      } else {
        ops.note("dma: the frame buffer %#llx (%llu bytes) is KEPT: the write master was not confirmed stopped or its route not released",
                 (unsigned long long)d_.pa, (unsigned long long)d_.bytes);
      }
    }
    r_.cleanOff = s.result().cleanOff && !u_.mm1 && !u_.hfAxi && !u_.pll && !u_.route && !u_.dma && !u_.streaming && !u_.phy && !u_.wm;
    for (bool b : u_.branch) r_.cleanOff = r_.cleanOff && !b;
    for (bool b : u_.rcg) r_.cleanOff = r_.cleanOff && !b;
    ops.note("checkpoint step=340 sensor=%u route-released=%u dma-returned=%u clean=%u hf-axi=%08x", rear_ ? 1 : 2,
             !u_.route, r_.bufferFreed, r_.cleanOff, ops.rd(kGcc + kGccCameraHfAxi));
  }

  StreamResult r_;
  StreamUndo u_;
  Dma d_;
  RoutePlan plan_;
  iova::Window window_;
  uint32_t rup_ = 0;
  bool wmEver_ = false;
  bool rear_ = true;
  const SensorFacts *f_ = &kSensors[0];
  const CameraTableMode *mode_ = nullptr;
  uint32_t aeStride_ = 0;
  uint64_t sofTicks_ = 0, captureUs_ = 0, sequence_ = 0, completedSequence_ = 0;
  bool liveGuardIntact_ = true;
  bool targetPending_ = false, quarantined_ = false;
  uint8_t guardBadValue_ = 0xa5;
  // the stream's clock and its per-frame bookkeeping (waitFrame)
  uint64_t t0_ = 0, deadline_ = 0, frameDeadline_ = 0, last_ = 0;
  uint32_t rdiSince_ = 0, rxSince_ = 0;
  unsigned sofLogged_ = 0, eofLogged_ = 0;
};

}  // namespace pianocamera
