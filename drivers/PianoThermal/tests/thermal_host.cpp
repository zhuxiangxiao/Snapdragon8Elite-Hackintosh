// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of PianoThermal's portable parts:
//   - Tsens.h: the TSENS v2 status/threshold/version/ctrl decode (sign, units, VALID), the deci-degree text, the sensor map's shape,
//     the poll against a register model (VALID retries, implausible readings, stale stand-ins, unmapped controllers, hottest);
//   - Policy.h: the protection state machine (thresholds from the stock trips, hysteresis, the critical debounce, unknown);
//   - Scmi.h: the message header, the shared-memory transport and the perf protocol against a model of the CPUCP (v4 with level
//     indexing and v3 with scaled values, paged DESCRIBE_LEVELS, LEVEL_GET/SET, busy/timeout/error/wrong-answer channels);
//   - Governor.h: fixed and governor modes, hispeed, down hysteresis, battery/power caps, floor, the thermal limit; the load window
//     without PianoThermal's own work and without the clock measurement's window (P9, 2026-11-12).
//   - Cluster.h: a cluster against its stock trips and against the 90 C ceiling (capped at each zone's stock trip), the near-trip
//     test, the poll tiers (the fast-clock rule fast only when warm); Tsens.h's interrupt encoders and the suspend mask.
//   thermal_host         run the tests
//   thermal_host --map   print the sensor map for tooling/k27/check-thermal-map.py
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. thermal_host.cpp -o /tmp/thermal_host && /tmp/thermal_host
#include "Cluster.h"
#include "Governor.h"
#include "Perf.h"
#include "Policy.h"
#include "Scmi.h"
#include "PianoMemlat.h"
#include "Tsens.h"
#include <cstdio>
#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace pianothermal;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// ------------------------------------------------------------------------------------------------------------- decode
static uint32_t statusWord(int32_t deci, bool valid) { return (uint32_t(deci) & 0xfff) | (valid ? kStatusValid : 0); }

static void testDecode()
{
  int32_t d = 0;
  CHECK(decodeStatus(kStatusValid | 0x1e2, d) && d == 482);           // 48.2 C
  CHECK(decodeStatus(kStatusValid | 0xffb, d) && d == -5);            // -0.5 C: 12-bit two's complement
  CHECK(decodeStatus(kStatusValid | 0x800, d) && d == -2048);         // the most negative code
  CHECK(decodeStatus(kStatusValid | 0x7ff, d) && d == 2047);
  CHECK(!decodeStatus(0x1e2, d) && d == 482);                         // VALID clear: decoded, but not valid
  CHECK(decodeStatus(kStatusValid | kStatusUpper | kStatusMax | 0x3e8, d) && d == 1000);   // status bits do not leak into the value
  const Thresholds t = decodeThresholds(uint32_t(1200) << 12 | (uint32_t(-50) & 0xfff), 1250);
  CHECK(t.upperDeci == 1200 && t.lowerDeci == -50 && t.criticalDeci == 1250);
  const Version v = decodeVersion(0x20050001);
  CHECK(v.major == 2 && v.minor == 5 && v.step == 1);
  const Ctrl c = decodeCtrl(kCtrlEnable | (0x7fffu << kCtrlSensorShift) | kCtrlResultTemp);
  CHECK(c.enabled && popcount(c.sensorMask) == 15 && c.temperatureFormat);
  CHECK(!decodeCtrl(0).enabled && !decodeCtrl(0).temperatureFormat);
  char s[16];
  deciText(482, s, sizeof s); CHECK(!strcmp(s, "48.2"));
  deciText(-5, s, sizeof s); CHECK(!strcmp(s, "-0.5"));
  deciText(0, s, sizeof s); CHECK(!strcmp(s, "0.0"));
  deciText(1250, s, sizeof s); CHECK(!strcmp(s, "125.0"));
  deciText(-2048, s, sizeof s); CHECK(!strcmp(s, "-204.8"));
  deciText(1250, s, 4); CHECK(!strcmp(s, "125"));                      // truncated, still terminated
}

static void testMap()
{
  const unsigned dtCount[kControllers] = {15, 7, 16, 9};   // #qcom,sensors of the four DT nodes
  std::set<std::string> names;
  for (unsigned c = 0; c < kControllers; ++c) {
    CHECK(kMap[c].count == dtCount[c]);
    CHECK(kMap[c].count <= kMaxSensors);
    CHECK((kMap[c].tm & 0xfff) == 0 && (kMap[c].srot & 0xfff) == 0);
    for (unsigned s = 0; s < kMap[c].count; ++s) {
      const Sensor &sn = kMap[c].sensors[s];
      CHECK(names.insert(sn.name).second);
      CHECK(sn.criticalDeci == 1250);
      CHECK(passiveOf(sn) >= 1050 && passiveOf(sn) <= 1180);
      CHECK(passiveOf(sn) < sn.criticalDeci - 50);
    }
  }
  CHECK(!strcmp(kMap[0].sensors[1].name, "cpu-0-0-0") && kMap[0].sensors[1].passiveDeci == 1050);
  CHECK(!strcmp(kMap[0].sensors[2].name, "cpu-0-0-1") && kMap[0].sensors[2].passiveDeci == 1180 && kMap[0].sensors[2].passiveHystDeci == 80);
  CHECK(!strcmp(kMap[1].sensors[4].name, "cpu-1-1-1") && kMap[1].sensors[4].passiveDeci == 1050);
  CHECK(!strcmp(kMap[2].sensors[1].name, "gpuss0") && kMap[2].sensors[8].passiveDeci == 1050 && !kMap[2].sensors[8].hotDeci);
  CHECK(!strcmp(kMap[3].sensors[8].name, "ddr") && passiveOf(kMap[3].sensors[8]) == 1050 && kMap[3].sensors[8].hotDeci == 1200);
  CHECK(kMap[0].cpuFirst == 1 && kMap[0].cpuLast == 12 && kMap[1].cpuFirst == 1 && kMap[1].cpuLast == 4);
  CHECK(!strcmp(kMap[0].sensors[12].name, "cpu-0-5-1") && !strcmp(kMap[1].sensors[4].name, "cpu-1-1-1"));
  CHECK(kMap[2].tm == 0x0c22a000 && kMap[2].srot == 0x0c224000);
}

// ------------------------------------------------------------------------------------------------------------- poll
struct TsensModel {
  bool mapped[kControllers] = {true, true, true, true};
  uint32_t status[kControllers][kMaxSensors] = {};
  unsigned clearFirst[kControllers][kMaxSensors] = {};   // reads that return VALID clear before the word
  unsigned reads = 0;
  std::vector<uint32_t> offsets;
  static uint32_t read(void *ctx, unsigned c, uint32_t off)
  {
    TsensModel &m = *static_cast<TsensModel *>(ctx);
    ++m.reads;
    m.offsets.push_back(off);
    const unsigned s = (off - kTmStatus) / 4;
    if (m.clearFirst[c][s]) {
      --m.clearFirst[c][s];
      return m.status[c][s] & ~kStatusValid;
    }
    return m.status[c][s];
  }
  static bool isMapped(void *ctx, unsigned c) { return static_cast<TsensModel *>(ctx)->mapped[c]; }
  TsensIo io() { return {this, read, isMapped}; }
  void all(int32_t deci)
  {
    for (unsigned c = 0; c < kControllers; ++c)
      for (unsigned s = 0; s < kMap[c].count; ++s) status[c][s] = statusWord(deci, true);
  }
};

static void testPoll()
{
  TsensModel model;
  model.all(400);
  model.status[1][3] = statusWord(523, true);
  model.clearFirst[1][3] = 2;                               // VALID only on the third read
  model.status[2][5] = statusWord(2047, true);              // 204.7 C: implausible
  model.status[3][2] = statusWord(410, false);              // never VALID
  const TsensIo io = model.io();
  Monitor m;
  m.poll(io);
  for (uint32_t off : model.offsets) CHECK(off >= kTmStatus && off < kTmStatus + 4 * kMaxSensors && !(off & 3));
  CHECK(m.implausible() == 1);
  CHECK(m.usable(1, 3) && m.deci(1, 3) == 523);
  CHECK(!m.usable(2, 5) && !m.usable(3, 2));
  CHECK(m.invalidReads() == 2 + kReadTries);                // two retries of [1][3], every try of [3][2]
  int32_t d = 0;
  unsigned c = 0, s = 0;
  CHECK(m.hottestAll(d, c, s) && d == 523 && c == 1 && s == 3);
  CHECK(m.hottest(1, d, s, 1, 4) && d == 523 && s == 3);
  CHECK(m.hottest(0, d, s) && d == 400);
  // stale: [1][3] loses VALID for good: it stands in for kStalePolls polls, then it is out
  model.status[1][3] &= ~kStatusValid;
  for (unsigned i = 0; i < kStalePolls; ++i) {
    m.poll(io);
    CHECK(m.usable(1, 3) && m.deci(1, 3) == 523 && !(m.freshMask(1) & (1u << 3)));
  }
  m.poll(io);
  CHECK(!m.usable(1, 3));
  CHECK(m.staleUses() == kStalePolls);
  // an unmapped controller: no load at all, nothing usable
  model.mapped[0] = false;
  model.offsets.clear();
  const unsigned before = model.reads;
  m.poll(io);
  CHECK(!m.usableMask(0) && m.usableMask(2));
  CHECK(model.reads - before == (7 - 1 + kReadTries) + 16 + (9 - 1 + kReadTries));   // [1][3] and [3][2] retried
  // nothing mapped: nothing usable
  for (bool &b : model.mapped) b = false;
  m.poll(io);
  CHECK(!m.anyUsable());
}

// ------------------------------------------------------------------------------------------------------------- policy
struct Scene {
  TsensModel model;
  Monitor m;
  Policy p;
  uint64_t now = 100000, stepMs = 1000;
  Scene() { model.all(450); }
  PolicyEvent step(unsigned c, unsigned s, int32_t deci)
  {
    model.all(450);
    model.status[c][s] = statusWord(deci, true);
    m.poll(model.io());
    now += stepMs;
    return p.update(m, now);
  }
};

static void testPolicy()
{
  Scene x;
  PolicyEvent e = x.step(0, 1, 500);
  CHECK(e.after == State::normal && !e.changed());
  e = x.step(1, 2, 850);                                   // warm at 85.0
  CHECK(e.after == State::warm && e.changed() && e.controller == 1 && e.sensor == 2 && e.deci == 850);
  CHECK(x.step(1, 2, 801).after == State::warm);          // held down to 80.0 (5 C hysteresis)
  CHECK(x.step(1, 2, 800).after == State::warm);
  CHECK(x.step(1, 2, 799).after == State::normal);
  CHECK(x.step(0, 2, 1060).after == State::warm);         // cpu-0-0-1 passes at 118 (capped to 110 by the critical 115)
  CHECK(x.step(0, 1, 1050).after == State::passive);      // cpu-0-0-0 passes at 105
  CHECK(x.step(0, 1, 1000).after == State::passive);      // held to 100.0
  CHECK(x.step(0, 1, 999).after == State::warm);
  CHECK(x.step(0, 2, 1099).after == State::warm);
  CHECK(x.step(0, 2, 1100).after == State::passive);
  CHECK(x.step(0, 2, 1020).after == State::passive);      // 110 - 8 = 102: held
  CHECK(x.step(0, 2, 1019).after == State::warm);
  CHECK(x.step(3, 8, 1049).after == State::warm);         // ddr has no passive trip: the SoC's lowest (105) counts
  CHECK(x.step(3, 8, 1050).after == State::passive);
  CHECK(x.step(3, 8, 999).after == State::warm);
  // critical: 125 - 10 = 115, for 1 s and two updates in a row
  e = x.step(2, 3, 1150);
  CHECK(e.after == State::passive && e.criticalPending);
  e = x.step(2, 3, 1149);                                  // the streak breaks
  CHECK(e.after == State::passive && !e.criticalPending);
  e = x.step(2, 3, 1150);
  CHECK(e.after == State::passive && e.criticalPending);
  e = x.step(2, 3, 1160);
  CHECK(e.after == State::critical && e.controller == 2 && e.sensor == 3 && e.deci == 1160 && !e.criticalPending);
  CHECK(x.step(2, 3, 1100).after == State::critical);     // held to 110.0
  CHECK(x.step(2, 3, 1099).after == State::passive);      // gpuss2 passes at 105: still passive
  CHECK(x.step(2, 3, 999).after == State::warm);
  CHECK(x.step(2, 3, 600).after == State::normal);
  CHECK(x.p.peak() == State::critical);
  // straight to critical from normal after two updates 1 s apart (no stop in between)
  Scene y;
  CHECK(y.step(1, 1, 1300).after == State::passive);
  CHECK(y.step(1, 1, 1300).after == State::critical);
  // fast updates (20 ms): the critical threshold must hold for 1 s, not for two updates
  Scene f;
  f.stepMs = 20;
  for (unsigned i = 0; i < 50; ++i) {
    e = f.step(1, 1, 1200);
    CHECK(e.after == State::passive && e.criticalPending);
  }
  CHECK(f.step(1, 1, 1200).after == State::critical);      // 50 x 20 ms after the first
  // unknown: no usable sensor for 5 s (and two updates); the state is kept meanwhile
  Scene z;
  CHECK(z.step(0, 5, 900).after == State::warm);
  for (bool &b : z.model.mapped) b = false;
  for (unsigned i = 0; i < 5; ++i) {
    z.m.poll(z.model.io());
    z.now += 1000;
    e = z.p.update(z.m, z.now);
    CHECK(!e.unknownAfter && e.after == State::warm);
  }
  z.m.poll(z.model.io());
  z.now += 1000;
  e = z.p.update(z.m, z.now);
  CHECK(e.unknownAfter && e.changed() && e.after == State::warm);
  for (bool &b : z.model.mapped) b = true;
  e = z.step(0, 5, 500);
  CHECK(!e.unknownAfter && e.unknownBefore && e.after == State::normal);
  // a custom configuration: warm at 70, margin 20 (critical at 105 for every sensor)
  PolicyConfig pc;
  pc.warmDeci = 700;
  pc.criticalMarginDeci = 200;
  Scene w;
  w.p = Policy(pc);
  CHECK(w.step(0, 13, 700).after == State::warm);
  CHECK(w.step(0, 13, 999).after == State::warm);
  CHECK(w.step(0, 13, 1000).after == State::passive);      // cpuss-0-0: passive 105 capped to 5 C under the critical 105
  CHECK(w.step(0, 13, 1050).after == State::passive);      // critical (125 - 20) pending
  CHECK(w.step(0, 13, 1050).after == State::critical);
}

// ------------------------------------------------------------------------------------------------------------- SCMI
struct Cpucp {
  uint32_t mem[scmi::kShmemBytes / 4] = {};
  uint64_t now = 0;
  uint32_t version = 0x40000;
  bool indexing = true, neverFree = false, neverAnswer = false, errorBit = false, wrongHeader = false;
  unsigned page = 8, rings = 0;
  uint32_t current[2] = {3, 15};
  std::vector<uint32_t> khz[2];
  std::vector<uint32_t> headers;
  std::map<uint32_t, uint32_t> writes;   // offset -> count
  int32_t setStatus = 0;
  Cpucp()
  {
    khz[0] = {384000, 556800, 748800, 960000, 1132800, 1324800, 1516800, 1708800, 1900800, 2112000, 2323200, 2534400, 2745600,
              2956800, 3168000, 3532800};
    khz[1] = {1017600, 1228800, 1440000, 1651200, 1862400, 2073600, 2284800, 2496000, 2707200, 2918400, 3129600, 3340800, 3552000,
              3763200, 4089600, 4320000};
    mem[scmi::kChanStatus / 4] = scmi::kStatusFree;
  }
  static uint32_t rd(void *c, uint32_t off) { return static_cast<Cpucp *>(c)->mem[off / 4]; }
  static void wr(void *c, uint32_t off, uint32_t v)
  {
    Cpucp &m = *static_cast<Cpucp *>(c);
    m.mem[off / 4] = v;
    ++m.writes[off];
  }
  static uint64_t nowUs(void *c) { return static_cast<Cpucp *>(c)->now; }
  static void pause(void *c, uint32_t us) { static_cast<Cpucp *>(c)->now += us; }
  static void ring(void *c) { static_cast<Cpucp *>(c)->serve(); }
  scmi::Io io() { return {this, rd, wr, ring, nowUs, pause}; }
  void reply(int32_t status, std::initializer_list<uint32_t> values)
  {
    mem[scmi::kPayload / 4] = uint32_t(status);
    unsigned i = 1;
    for (uint32_t v : values) mem[scmi::kPayload / 4 + i++] = v;
    mem[scmi::kLength / 4] = 4 + 4 * i;
  }
  void serve()
  {
    ++rings;
    now += 5;
    if (neverAnswer) return;
    const uint32_t h = mem[scmi::kHeader / 4];
    headers.push_back(h);
    const scmi::Header hd = scmi::decodeHeader(h);
    const uint32_t *in = &mem[scmi::kPayload / 4];
    const uint32_t a0 = in[0], a1 = in[1];
    if (hd.protocol != scmi::kProtocolPerf || hd.type != 0 || mem[scmi::kLength / 4] < 4) {
      reply(-10, {});
    } else if (hd.message == scmi::kVersion) {
      reply(0, {version});
    } else if (hd.message == scmi::kAttributes) {
      reply(0, {2, 0, 0, 0});
    } else if (hd.message == scmi::kDomainAttributes) {
      if (a0 > 1) reply(-4, {});
      else {
        const uint32_t attr = scmi::kDomSetLevel | (indexing ? scmi::kDomLevelIndexing : 0);
        const char *n = a0 ? "NCC1" : "NCC0";
        uint32_t name[4] = {};
        memcpy(name, n, 4);
        // v3: the level values are in units of 1/10 MHz here, so khz = value x sustainedKhz / sustainedLevel = value x 100
        reply(0, {attr, 1000, a0 ? 4089600u : 3532800u, version >= 0x40000 ? (a0 ? 15u : 15u) : (a0 ? 40896u : 35328u), name[0],
                  name[1], name[2], name[3]});
      }
    } else if (hd.message == scmi::kDescribeLevels) {
      if (a0 > 1) {
        reply(-4, {});
      } else {
        const std::vector<uint32_t> &k = khz[a0];
        const unsigned n = a1 >= k.size() ? 0 : std::min<unsigned>(page, unsigned(k.size() - a1));
        mem[scmi::kPayload / 4] = 0;
        mem[scmi::kPayload / 4 + 1] = n | uint32_t(k.size() - a1 - n) << 16;
        unsigned w = 2;
        for (unsigned i = 0; i < n; ++i) {
          const unsigned idx = a1 + i;
          if (version >= 0x40000) {
            // reverse order inside a page: the parser must sort
            const unsigned j = a1 + (n - 1 - i);
            mem[scmi::kPayload / 4 + w++] = 100 + j;   // perf value (opaque in indexing mode)
            mem[scmi::kPayload / 4 + w++] = 1000 + 37 * j;   // power cost
            mem[scmi::kPayload / 4 + w++] = 30;        // latency
            mem[scmi::kPayload / 4 + w++] = k[j];
            mem[scmi::kPayload / 4 + w++] = j;
          } else {
            mem[scmi::kPayload / 4 + w++] = k[idx] / 100;
            mem[scmi::kPayload / 4 + w++] = 0;
            mem[scmi::kPayload / 4 + w++] = 30;
          }
        }
        mem[scmi::kLength / 4] = 4 + 4 * w;
      }
    } else if (hd.message == scmi::kLevelGet) {
      if (a0 > 1) reply(-4, {});
      else reply(0, {keyOf(a0, current[a0])});
    } else if (hd.message == scmi::kLevelSet) {
      if (setStatus) {
        reply(setStatus, {});
      } else {
        int found = -1;
        for (unsigned i = 0; i < khz[a0 & 1].size(); ++i)
          if (keyOf(a0 & 1, i) == a1) found = int(i);
        if (a0 > 1 || found < 0) reply(-5, {});
        else {
          current[a0] = unsigned(found);
          reply(0, {});
        }
      }
    } else {
      reply(-1, {});
    }
    if (wrongHeader) mem[scmi::kHeader / 4] ^= 1u << 18;
    mem[scmi::kChanStatus / 4] = neverFree ? 0 : scmi::kStatusFree | (errorBit ? scmi::kStatusError : 0);
  }
  uint32_t keyOf(unsigned d, unsigned i) const
  {
    if (version >= 0x40000 && indexing) return i;
    if (version >= 0x40000) return 100 + i;
    return khz[d][i] / 100;
  }
};

static void testScmi()
{
  CHECK(scmi::header(scmi::kLevelSet, scmi::kProtocolPerf, 0x3ff) == (0x7u | 0x13u << 10 | 0x3ffu << 18));
  const scmi::Header h = scmi::decodeHeader(scmi::header(0x8, 0x13, 0x405));   // the token wraps at 10 bits
  CHECK(h.message == 8 && h.protocol == 0x13 && h.type == 0 && h.token == 5);
  CHECK(scmi::kDoorbell == 0x104 && scmi::kPayloadWords == 121);

  for (int v = 0; v < 3; ++v) {
    Cpucp cp;
    cp.version = v == 2 ? 0x30000 : 0x40000;
    cp.indexing = v == 0;
    scmi::Channel ch;
    ch.io = cp.io();
    scmi::Protocol p;
    CHECK(!scmi::queryProtocol(ch, p) && p.version == cp.version && p.domains == 2);
    for (unsigned d = 0; d < 2; ++d) {
      scmi::Domain dom;
      CHECK(!scmi::describeDomain(ch, p.version, d, dom));
      CHECK(dom.count == 16 && dom.canSet && dom.indexing == (v == 0) && dom.rateLimitUs == 1000);
      CHECK(!strcmp(dom.name, d ? "NCC1" : "NCC0"));
      for (unsigned i = 0; i < dom.count; ++i) {
        CHECK(dom.levels[i].khz == cp.khz[d][i]);
        CHECK(dom.levels[i].key == cp.keyOf(d, i));
        CHECK(dom.levels[i].latencyUs == 30);
        if (cp.version >= 0x40000) CHECK(dom.levels[i].power == 1000 + 37 * i);   // the power cost follows its level through the sort
        if (i) CHECK(dom.levels[i].khz > dom.levels[i - 1].khz);
      }
      // sustained: 3532.8 / 4089.6 MHz -> the fastest level at or under it
      CHECK(dom.levels[dom.sustained].khz == (d ? 4089600u : 3532800u));
      int idx = -1;
      CHECK(!scmi::levelGet(ch, dom, d, idx) && idx == int(cp.current[d]));
      CHECK(!scmi::levelSet(ch, dom, d, 5) && cp.current[d] == 5);
      CHECK(!scmi::levelGet(ch, dom, d, idx) && idx == 5);
      CHECK(scmi::levelSet(ch, dom, d, 16) == -2);           // out of the table: refused before any message
      CHECK(scmi::fastestAtMost(dom, 2000000) == (d ? 4u : 8u));
      CHECK(scmi::slowestAtLeast(dom, 2000000) == (d ? 5u : 9u));
      CHECK(scmi::fastestAtMost(dom, 1) == 0 && scmi::slowestAtLeast(dom, 9000000) == 15);
    }
    // the tokens count up, every message is protocol 0x13 and a command
    for (size_t i = 0; i < cp.headers.size(); ++i) {
      const scmi::Header hd = scmi::decodeHeader(cp.headers[i]);
      CHECK(hd.protocol == 0x13 && hd.type == 0 && hd.token == (i & 0x3ff));
    }
    CHECK(cp.rings == cp.headers.size() && ch.messages == cp.rings && !ch.failures && !ch.lastError);
    CHECK(cp.writes[scmi::kChanFlags] == ch.messages);     // polled: flags written (0) on every message
  }
  // an SCMI error status is returned as is and is not a transport failure
  {
    Cpucp cp;
    scmi::Channel ch;
    ch.io = cp.io();
    scmi::Domain dom;
    CHECK(scmi::describeDomain(ch, 0x40000, 2, dom) == -4 && !ch.lastError);
    CHECK(!scmi::describeDomain(ch, 0x40000, 1, dom));
    cp.setStatus = -3;
    CHECK(scmi::levelSet(ch, dom, 1, 2) == -3 && !ch.lastError && ch.failures == 2);
  }
  // transport failures, bounded in (virtual) time and sticky
  struct Case {
    bool neverFree, neverAnswer, errorBit, wrongHeader;
    int32_t expect;
  } cases[] = {
      {false, true, false, false, scmi::kErrTimeout},
      {false, false, true, false, scmi::kErrChannel},
      {false, false, false, true, scmi::kErrWrongAnswer},
  };
  for (const Case &k : cases) {
    Cpucp cp;
    cp.neverAnswer = k.neverAnswer;
    cp.errorBit = k.errorBit;
    cp.wrongHeader = k.wrongHeader;
    scmi::Channel ch;
    ch.io = cp.io();
    uint32_t out[2];
    unsigned n = 2;
    CHECK(ch.call(scmi::kVersion, nullptr, 0, out, &n) == k.expect && n == 0 && ch.lastError == k.expect);
    CHECK(cp.now <= ch.freeWaitUs + ch.replyWaitUs + 100);
  }
  {
    Cpucp cp;
    cp.mem[scmi::kChanStatus / 4] = 0;   // someone else's message in flight: never free
    scmi::Channel ch;
    ch.io = cp.io();
    uint32_t out[1];
    unsigned n = 1;
    CHECK(ch.call(scmi::kVersion, nullptr, 0, out, &n) == scmi::kErrBusy && cp.rings == 0 && cp.writes.empty());
    CHECK(cp.now >= ch.freeWaitUs && cp.now <= ch.freeWaitUs + 20);
  }
  {
    scmi::Channel ch;   // no io
    unsigned n = 0;
    CHECK(ch.call(scmi::kVersion, nullptr, 0, nullptr, &n) == scmi::kErrNoChannel);
  }
  // a malformed DESCRIBE_LEVELS (more entries claimed than words) is not trusted
  {
    scmi::Domain dom{};
    uint32_t out[4] = {5, 1, 2, 3};
    uint32_t remaining = 0;
    CHECK(scmi::parseLevels(dom, 0x40000, out, 4, remaining) == -1 && !dom.count);
  }
}

// ------------------------------------------------------------------------------------------------------------- governor
static const uint32_t kNcc1[16] = {1017600, 1228800, 1440000, 1651200, 1862400, 2073600, 2284800, 2496000,
                                   2707200, 2918400, 3129600, 3340800, 3552000, 3763200, 4089600, 4320000};

static TickInput tick(uint32_t busy, PowerSource p = PowerSource::battery) { return {busy, p}; }
static ThermalInput cool() { return {true, -300, -250, false}; }        // 75 C on a 105 C trip
static ThermalInput hot() { return {true, 0, 50, false}; }             // at the trip
static ThermalInput between() { return {true, -20, 30, false}; }       // 103 C: under the trip, over the release point
static ThermalInput cut() { return {true, 150, 200, true}; }

// P9 (2026-11-12): the load window leaves PianoThermal's own time out, and the window with the clock measurement makes no decision.
static void testLoadWindow()
{
  CHECK(busyPermilleExcluding(100, 25, 0) == 750 && busyPermilleExcluding(100, 25, 25) == 500);
  CHECK(busyPermilleExcluding(100, 25, 75) == 0 && busyPermilleExcluding(100, 25, 200) == 0);   // own time >= used: 0, no wrap
  CHECK(busyPermilleExcluding(100, 100, 5) == 0 && busyPermilleExcluding(0, 0, 0) == 0);
  const uint64_t ms = 1000000;
  CoreLoad c;
  CHECK(c.read(0, 0, 0, false) == -1);                               // the first reading only starts the window
  // a core idle but for the governor's own 10 ms polls (100 us each over 100 ms: 1 ms): 0 busy, not 1 %
  CHECK(c.read(100 * ms, 99 * ms, 1 * ms, false) == 0);
  // the same core with a spinner for half the window, plus the polls: 50 %, the polls not counted
  CHECK(c.read(200 * ms, 99 * ms + 49 * ms, 2 * ms, false) == 500);
  // the clock measurement ran on every core (2 ms of adds here, outside the own-time count): the window is dropped
  CHECK(c.read(300 * ms, 147 * ms + 98 * ms, 2 * ms, true) == -1);
  CHECK(c.read(400 * ms, 245 * ms + 100 * ms, 2 * ms, false) == 0);   // the next window is a normal one again
  // a failed reading: the next reading starts a window instead of spanning the gap
  c.fail();
  CHECK(c.read(500 * ms, 345 * ms + 10 * ms, 2 * ms, false) == -1 && c.read(600 * ms, 355 * ms + 100 * ms, 2 * ms, false) == 0);
  // the 10 ms scheduler-tick quantisation of the idle time (PianoThermal.cpp idleNs) shows as up to 10 % on an idle core; no wrap when
  // a later reading's idle exceeds the wall time
  CHECK(c.read(700 * ms, 455 * ms + 90 * ms, 2 * ms, false) == 100 && c.read(800 * ms, 545 * ms + 110 * ms, 2 * ms, false) == 0);
  // the governor: a tick without a busy figure is no decision (enforce only); the old code made it a 0 % tick, a step down
  GovernorConfig gv;
  gv.externalKhz = capKhz(4089);
  Governor g;
  g.init(CpuMode::govern, gv, kNcc1, 16, 14, 14);
  for (int i = 0; i < 2; ++i) CHECK(g.enforce(PowerSource::external) == 14);
  CHECK(g.tick({1000, PowerSource::external}) == 14 && g.level() == 14);
}

static void testGovernor()
{
  CHECK(busyPermille(100, 25) == 750 && busyPermille(100, 100) == 0 && busyPermille(100, 150) == 0 && busyPermille(0, 0) == 0);
  CHECK(capKhz(1785) == 1785999 && capKhz(0) == 0);
  GovernorConfig gc;
  gc.capKhz = capKhz(1958);
  Governor g;
  // fixed: the fastest level <= 1958 MHz (1862.4 here), whatever the load or the power source
  g.init(CpuMode::fixed, gc, kNcc1, 16, 14, 15);
  CHECK(g.tick(tick(0)) == 4 && g.tick(tick(1000, PowerSource::external)) == 4 && g.enforce(PowerSource::battery) == 4);
  // the thermal limit: at the trip one level down per stepMs (20 ms), under the release point up one per riseMs (1 s)
  uint64_t t = 1000;
  CHECK(g.thermal(hot(), t) && g.limit() == 14);
  CHECK(!g.thermal(hot(), t + 5) && g.limit() == 14);           // 5 ms later: not yet (one step per 10 ms)
  t += 20;
  for (int i = 0; i < 9; ++i, t += 20) g.thermal(hot(), t);
  CHECK(g.limit() == 5 && g.enforce(PowerSource::battery) == 4);
  g.thermal(hot(), t);
  t += 20;
  g.thermal(hot(), t);
  CHECK(g.limit() == 3 && g.enforce(PowerSource::battery) == 3);
  CHECK(!g.thermal(between(), t += 20) && g.limit() == 3);     // in between: held
  CHECK(!g.thermal(cool(), t += 20) && g.limit() == 3);        // the cool spell starts
  CHECK(!g.thermal(cool(), t += 500) && g.limit() == 3);
  CHECK(g.thermal(cool(), t += 500) && g.limit() == 4 && g.enforce(PowerSource::battery) == 4);
  CHECK(!g.thermal(between(), t += 20));                        // the spell breaks: the next rise is 1 s after the next cool
  CHECK(!g.thermal(cool(), t += 20) && !g.thermal(cool(), t += 990) && g.thermal(cool(), t += 10) && g.limit() == 5);
  CHECK(g.thermal(cut(), t += 1) && g.limit() == 0 && g.enforce(PowerSource::battery) == 0);
  ThermalInput none{false, 0, 0, false};
  g.thermal(cool(), t += 2000);
  g.thermal(cool(), t += 2000);
  CHECK(g.limit() == 1 && g.thermal(none, t += 1) && g.limit() == 0);   // no reading: the slowest at once
  // report: never moves
  g.init(CpuMode::report, gc, kNcc1, 16, 14, 15);
  g.thermal(cut(), 5000);
  CHECK(g.tick(tick(1000)) == 15 && g.enforce(PowerSource::battery) == 15);

  // the governor with Ubuntu's caps: Power Saver on battery (1958.4 on cluster 1), Balanced on power (4089.6, the sustained level)
  GovernorConfig gv;
  gv.batteryKhz = capKhz(1958);
  gv.externalKhz = capKhz(4089);
  gv.hispeedKhz = 1800000;
  g.init(CpuMode::govern, gv, kNcc1, 16, 14, 15);
  CHECK(g.ceiling(PowerSource::battery) == 4 && g.ceiling(PowerSource::unknown) == 4 && g.ceiling(PowerSource::external) == 14);
  CHECK(g.tick(tick(0)) == 4);            // the boot level (4320, boost) is above the battery cap: down to it at once
  CHECK(g.tick(tick(0)) == 4);
  CHECK(g.tick(tick(0)) == 0);            // idle: the slowest after downTicks (3) ticks that wanted it
  CHECK(g.tick(tick(950)) == 4);          // saturated at 1017.6: hispeed (the slowest >= 1800 = 1862.4), also the battery cap
  CHECK(g.tick(tick(950, PowerSource::external)) == 6);    // 1862.4 x 0.95 / 0.8 = 2211.6 -> 2284.8
  CHECK(g.tick(tick(1000, PowerSource::external)) == 9);   // 2284.8 x 1.25 = 2856 -> 2918.4
  CHECK(g.tick(tick(1000, PowerSource::external)) == 13);  // 3648 -> 3763.2
  CHECK(g.tick(tick(1000, PowerSource::external)) == 14);  // 4704 -> capped at the sustained 4089.6 (no boost)
  // down hysteresis: two low ticks and one at the current need: no drop
  g.tick(tick(100, PowerSource::external));
  g.tick(tick(100, PowerSource::external));
  CHECK(g.level() == 14);
  CHECK(g.tick(tick(800, PowerSource::external)) == 14);   // 80 % busy wants exactly the current level
  // three low ticks: down to the fastest of what they wanted
  g.tick(tick(300, PowerSource::external));                // 4089.6 x 0.3 / 0.8 = 1533.6 -> 1651.2
  g.tick(tick(600, PowerSource::external));                // 3067.2 -> 3129.6 (10)
  CHECK(g.level() == 14);
  CHECK(g.tick(tick(100, PowerSource::external)) == 10);
  // the power source back to battery while above its cap: at once, by tick or by enforce
  CHECK(g.enforce(PowerSource::battery) == 4);
  g.tick(tick(1000, PowerSource::external));
  CHECK(g.level() > 4 && g.tick(tick(1000, PowerSource::battery)) == 4);
  // the floor
  GovernorConfig gf = gv;
  gf.floorKhz = 1400000;
  g.init(CpuMode::govern, gf, kNcc1, 16, 14, 0);
  CHECK(g.tick(tick(0)) == 2);
  for (int i = 0; i < 5; ++i) g.tick(tick(0));
  CHECK(g.level() == 2);
  // thermal on top of the governor: at the trip the limit steps down every 20 ms even under full load; cut at once; up 1 s a level
  g.init(CpuMode::govern, gv, kNcc1, 16, 14, 0);
  for (int i = 0; i < 5; ++i) g.tick(tick(1000, PowerSource::external));
  CHECK(g.level() == 14);
  t = 50000;
  for (int i = 0; i < 10; ++i, t += 20) g.thermal(hot(), t);
  CHECK(g.limit() == 5 && g.enforce(PowerSource::external) == 5 && g.tick(tick(1000, PowerSource::external)) == 5);
  CHECK(g.thermal(cut(), t) && g.enforce(PowerSource::external) == 0);
  g.thermal(cool(), t += 20);
  g.thermal(cool(), t += 1000);
  CHECK(g.limit() == 1 && g.tick(tick(1000, PowerSource::external)) == 1);
  // a refused level: the bookkeeping follows the caller
  g.setLevel(0);
  CHECK(g.level() == 0);
  // no cap at all: the sustained level is the top (Linux: boost off)
  GovernorConfig none2;
  g.init(CpuMode::govern, none2, kNcc1, 16, 14, 0);
  for (int i = 0; i < 20; ++i) g.tick(tick(1000));
  CHECK(g.level() == 14);
}

// ------------------------------------------------------------------------------------------------------------- profile, sleep
// PianoPolicy's profile (docs/policy.md 5.2): what the governor is handed as its power source, and so its ceiling; the fixed level
// ignores it. The sleep plan: what kOff and kOn do, once each.
// piano-cpufreq-boost (2026-11-14): the sustained level in every mode until the end, the thermal limit on top, a cap if given; the
// step machine boosts until endMs, ends once, then nothing; 0 = off. Its own thermal back-off (2026-11-15, ufs5r3): the hottest
// CPU reading steps a sticky cap one level down at 88 C, ends the boost at 90 C, and never raises the cap again this boot.
static void testBoost()
{
  GovernorConfig gc;
  Governor g;
  g.init(CpuMode::report, gc, kNcc1, 16, 14, 0);   // report mode at the slowest level (cluster 1 as the boot stages leave it)
  CHECK(g.sustained() == 14 && g.boostLevel(0) == 14);                    // 4089.6 MHz, not the 4320 boost level
  CHECK(g.boostLevel(capKhz(3000)) == 9 && g.boostLevel(capKhz(1000)) == 0);   // 2918.4 MHz; under the slowest: the slowest
  CHECK(g.tick(tick(1000)) == 0 && g.enforce(PowerSource::external) == 0);   // report mode itself never moves
  uint64_t t = 1000;
  g.thermal(hot(), t);
  CHECK(g.limit() == 14 && g.boostLevel(0) == 14);
  for (int i = 0; i < 4; ++i) g.thermal(hot(), t += 20);
  CHECK(g.limit() == 10 && g.boostLevel(0) == 10 && g.boostLevel(capKhz(2100)) == 5);   // the thermal limit wins
  g.thermal(cut(), t += 1);
  CHECK(g.boostLevel(0) == 0);
  Governor f;
  gc.capKhz = capKhz(1958);
  f.init(CpuMode::fixed, gc, kNcc1, 16, 14, 4);
  CHECK(f.boostLevel(0) == 14 && f.tick(tick(0)) == 4);   // the boost ignores the mode's cap; after it the fixed level again
  CHECK(boostStep(0, 0, false) == BoostStep::none);          // off
  CHECK(boostStep(500, 60000, false) == BoostStep::boost && boostStep(59999, 60000, false) == BoostStep::boost);
  CHECK(boostStep(60000, 60000, false) == BoostStep::end && boostStep(90000, 60000, false) == BoostStep::end);
  CHECK(boostStep(60000, 60000, true) == BoostStep::none && boostStep(100, 60000, true) == BoostStep::none);   // ended: never again

  // the boost's own thermal back-off (2026-11-15, ufs5r3: the ufs5 rerun's 120-s boost peaked at 97.3 C against the 92 C line):
  // the hottest CPU reading steps the boost's cap one level down per stepMs at 88 C, ends it at 90 C, and no reading touches it
  BoostBackoff bb;                                          // 88.0 / 90.0 C, one step per 10 ms
  uint64_t bt = 100000;
  CHECK(boostBackoff(bb, 500, bt) == BoostBackoffEvent::none);       // 50 C: nothing
  CHECK(boostBackoff(bb, -1, bt) == BoostBackoffEvent::none);        // no reading: nothing
  CHECK(boostBackoff(bb, 879, bt) == BoostBackoffEvent::none);       // just under the step
  CHECK(boostBackoff(bb, 880, bt) == BoostBackoffEvent::step);       // at the step: one level down
  CHECK(boostBackoff(bb, 884, bt + 5) == BoostBackoffEvent::none);   // 5 ms later: not yet
  CHECK(boostBackoff(bb, 884, bt + 10) == BoostBackoffEvent::step);  // one per stepMs, as the cluster limit steps
  CHECK(boostBackoff(bb, 700, bt + 20) == BoostBackoffEvent::none);  // cooler: held (the caller's cap only steps down)
  CHECK(boostBackoff(bb, 899, bt + 30) == BoostBackoffEvent::step);  // still under the end: still stepping
  CHECK(!bb.ended);
  CHECK(boostBackoff(bb, 900, bt + 40) == BoostBackoffEvent::end && bb.ended && bb.endedDeci == 900);
  CHECK(boostBackoff(bb, 950, bt + 50) == BoostBackoffEvent::none);  // ended: never again this boot
  CHECK(boostBackoff(bb, 500, bt + 60) == BoostBackoffEvent::none);
  BoostBackoff b0;
  b0.stepDeci = 0;                                         // stepping off: the end alone
  CHECK(boostBackoff(b0, 850, 100) == BoostBackoffEvent::none);
  CHECK(boostBackoff(b0, 900, 110) == BoostBackoffEvent::end);
  // the cap those events step (boostLevel's maxLevel): under the sustained level and the -cap, still under the thermal limit,
  // and sticky — the cluster limit releases under hot - 5, the boost cap must not follow it up again
  Governor cg;
  cg.init(CpuMode::report, GovernorConfig{}, kNcc1, 16, 14, 0);
  CHECK(cg.boostLevel(0) == cg.boostLevel(0, 15) && cg.boostLevel(0, 10) == 10);   // no cap given: the same; else the cap's level
  CHECK(cg.boostLevel(capKhz(3000), 20) == 9 && cg.boostLevel(capKhz(3000), 5) == 5);   // the tighter of -cap and the cap
  cg.thermal(hot(), 1000);
  for (int i = 0; i < 9; ++i) cg.thermal(hot(), 1020 + i * 20);
  CHECK(cg.limit() == 5 && cg.boostLevel(0, 10) == 5);       // the thermal limit below the cap still wins
  uint64_t ct = 100000;
  cg.thermal(cool(), ct);
  cg.thermal(cool(), ct + 1000);
  cg.thermal(cool(), ct + 2000);
  CHECK(cg.limit() > 5 && cg.boostLevel(0, 6) == 6);         // the limit released; the sticky cap holds the boost at 6
  // cpuHottest (Cluster.h): the CPU zones of BOTH clusters, never the GPU/NSP ones; false when none is usable
  TsensModel model;
  model.all(400);                                           // 40 C everywhere
  model.status[2][5] = statusWord(950, true);               // a GPU sensor at 95 C: not a CPU zone
  model.status[0][7] = statusWord(872, true);               // cpu-0-3-0 at 87.2 C
  model.status[1][3] = statusWord(886, true);               // cpu-1-1-1 at 88.6 C: the hottest CPU zone
  Monitor mon;
  mon.poll(model.io());
  int32_t hd = -32768;
  CHECK(cpuHottest(mon, hd) && hd == 886);
  TsensModel cold;
  for (unsigned mc = 0; mc < kControllers; ++mc)
    for (unsigned ms = 0; ms < kMaxSensors; ++ms) cold.status[mc][ms] = statusWord(0, false);   // nothing VALID
  Monitor m2;
  m2.poll(cold.io());
  int32_t h2 = -32768;
  CHECK(!cpuHottest(m2, h2) && h2 == -32768);               // no usable reading: false, deci untouched
}

static void testProfileAndSleep()
{
  CHECK(profileValid(0) && profileValid(1) && profileValid(2) && profileValid(3) && !profileValid(4) && !profileValid(~uintptr_t(0)));
  CHECK(kProfileMax == 3 && !strcmp(profileName(Profile::performance), "High Power"));
  const PowerSource sources[3] = {PowerSource::unknown, PowerSource::battery, PowerSource::external};
  for (PowerSource p : sources) {
    CHECK(profilePower(p, Profile::bySource) == p);
    CHECK(profilePower(p, Profile::saver) == PowerSource::battery);
    CHECK(profilePower(p, Profile::balanced) == PowerSource::external);
    CHECK(profilePower(p, Profile::performance) == PowerSource::external);   // High Power: the external caps on battery too
  }
  GovernorConfig gv;
  gv.batteryKhz = capKhz(1958);
  gv.externalKhz = capKhz(4089);
  gv.hispeedKhz = 1800000;
  Governor g;
  g.init(CpuMode::govern, gv, kNcc1, 16, 14, 0);
  // on external power: Balanced by the source; Power Saver forces the battery cap at once (enforce), Balanced lifts it again
  for (int i = 0; i < 5; ++i) g.tick(tick(1000, profilePower(PowerSource::external, Profile::bySource)));
  CHECK(g.level() == 14);
  CHECK(g.enforce(profilePower(PowerSource::external, Profile::saver)) == 4);
  CHECK(g.ceiling(profilePower(PowerSource::external, Profile::saver)) == 4);
  for (int i = 0; i < 5; ++i) g.tick(tick(1000, profilePower(PowerSource::external, Profile::saver)));
  CHECK(g.level() == 4);
  // on battery with Balanced: the external caps
  for (int i = 0; i < 5; ++i) g.tick(tick(1000, profilePower(PowerSource::battery, Profile::balanced)));
  CHECK(g.level() == 14 && g.ceiling(profilePower(PowerSource::unknown, Profile::balanced)) == 14);
  // back to the source on battery: the battery cap at once
  CHECK(g.enforce(profilePower(PowerSource::battery, Profile::bySource)) == 4);
  // the fixed level: no power caps, the profile changes nothing
  GovernorConfig gc;
  gc.capKhz = capKhz(1958);
  g.init(CpuMode::fixed, gc, kNcc1, 16, 14, 15);
  for (Profile pr : {Profile::bySource, Profile::saver, Profile::balanced})
    CHECK(g.enforce(profilePower(PowerSource::external, pr)) == 4 && g.tick(tick(1000, profilePower(PowerSource::battery, pr))) == 4);
  CHECK(!strcmp(profileName(Profile::saver), "Power Saver") && !strcmp(profileName(Profile::balanced), "Balanced"));

  {   // the default: park on off, unpark on on, no TSENS write either way
    SleepPlan s;
    const SleepSteps first = s.on();   // the power tree's first kOn
    CHECK(!first.park && !first.mask && !first.finish && !first.unpark && !s.asleep());
    const SleepSteps off = s.off();
    CHECK(off.park && !off.mask && !off.finish && !off.unpark && s.asleep());
    const SleepSteps again = s.off();
    CHECK(!again.park && !again.mask);
    const SleepSteps on = s.on();
    CHECK(on.unpark && !on.finish && !on.park && !s.asleep() && s.wakes() == 1);
    CHECK(!s.on().unpark && s.wakes() == 1);
  }
  {   // piano-thermal-sleep-mask=1: masked at off, put back at on, every cycle
    SleepPlan s(true);
    for (int cycle = 0; cycle < 3; ++cycle) {
      const SleepSteps off = s.off();
      CHECK(off.park && off.mask);
      s.maskResult(4);
      const SleepSteps on = s.on();
      CHECK(on.finish && on.unpark);
    }
    CHECK(s.wakes() == 3);
    // another caller prepared first (-1): not ours to finish
    CHECK(s.off().mask);
    s.maskResult(-1);
    const SleepSteps on = s.on();
    CHECK(!on.finish && on.unpark);
    // a mask that found no controller (0) is still finished (finish restores only what prepare saved)
    CHECK(s.off().mask);
    s.maskResult(0);
    CHECK(s.on().finish);
  }
}

// ------------------------------------------------------------------------------------------------------------- cluster
static void testCluster()
{
  TsensModel model;
  model.all(450);
  Monitor m;
  ClusterTrips trips;
  m.poll(model.io());
  ThermalInput in = clusterThermal(m, 0, trips, false);
  CHECK(in.valid && in.hotExcessDeci == 450 - 1050 && in.releaseExcessDeci == 450 - 1000 && !in.cut);
  CHECK(!nearTrip(m, trips));
  // cpu-0-0-1 (118 C, hysteresis 8) at 112: under its trip, over its release point (110)
  model.status[0][2] = statusWord(1120, true);
  m.poll(model.io());
  in = clusterThermal(m, 0, trips, false);
  CHECK(in.hotExcessDeci == -60 && in.releaseExcessDeci == 20 && !in.cut);
  CHECK(nearTrip(m, trips));
  // cpu-0-0-0 (105 C) at 105: at its trip; cpuss-0-0 (sensor 13) does not count for the cluster
  model.all(450);
  model.status[0][1] = statusWord(1050, true);
  model.status[0][13] = statusWord(1140, true);
  m.poll(model.io());
  in = clusterThermal(m, 0, trips, false);
  CHECK(in.hotExcessDeci == 0 && !in.cut);
  CHECK(clusterThermal(m, 1, trips, false).hotExcessDeci == 450 - 1050);
  // the critical threshold (125 - 10) on a cluster sensor, or PianoThermal's critical state
  model.status[1][4] = statusWord(1150, true);
  m.poll(model.io());
  CHECK(clusterThermal(m, 1, trips, false).cut && !clusterThermal(m, 0, trips, false).cut);
  CHECK(clusterThermal(m, 0, trips, true).cut);
  // overrides (absolute): hot 85, release 80, cut 95
  ClusterTrips o;
  o.hotDeci = 850;
  o.releaseDeci = 800;
  o.cutDeci = 950;
  model.all(860);
  m.poll(model.io());
  in = clusterThermal(m, 0, o, false);
  CHECK(in.hotExcessDeci == 10 && in.releaseExcessDeci == 60 && !in.cut);
  // no reading on the cluster's sensors
  model.mapped[1] = false;
  m.poll(model.io());
  CHECK(!clusterThermal(m, 1, trips, false).valid);
  // near: a GPU sensor 10 C under its 105 C trip
  model.all(450);
  model.mapped[1] = true;
  model.status[2][3] = statusWord(949, true);
  m.poll(model.io());
  CHECK(!nearTrip(m, trips));
  model.status[2][3] = statusWord(950, true);
  m.poll(model.io());
  CHECK(nearTrip(m, trips));

  // The 90 C ceiling (PianoThermal.cpp's default piano-cpufreq-hot since 2026-11-12, P9): one cpu-* sensor at 90 C trips the
  // cluster; the release point 85 C; the cut still 115 C. The stock trips are only the ceiling's upper bound.
  ClusterTrips ceiling;
  ceiling.hotDeci = kCeilingDeci;
  model.all(450);
  model.status[0][5] = statusWord(899, true);
  m.poll(model.io());
  in = clusterThermal(m, 0, ceiling, false);
  CHECK(in.hotExcessDeci == -1 && in.releaseExcessDeci == 899 - 850 && !in.cut);
  CHECK(nearTrip(m, ceiling) && !nearTrip(m, trips));                 // 80 C and up is near the ceiling, not near 105 C
  model.status[0][5] = statusWord(900, true);
  m.poll(model.io());
  CHECK(clusterThermal(m, 0, ceiling, false).hotExcessDeci == 0);
  model.status[0][5] = statusWord(849, true);
  m.poll(model.io());
  CHECK(clusterThermal(m, 0, ceiling, false).releaseExcessDeci < 0);   // under the release point: the limit may rise again
  model.status[0][5] = statusWord(799, true);
  m.poll(model.io());
  CHECK(!nearTrip(m, ceiling));
  // a ceiling above a zone's stock trip is capped at that trip: 110 C asked, the 105 C zones trip at 105 (release 100), the 118 C
  // zone cpu-0-0-1 at 110 (release 105)
  ClusterTrips high;
  high.hotDeci = 1100;
  model.all(450);
  model.status[0][1] = statusWord(1050, true);                        // cpu-0-0-0, stock 105 C
  m.poll(model.io());
  in = clusterThermal(m, 0, high, false);
  CHECK(in.hotExcessDeci == 0 && in.releaseExcessDeci == 50);
  CHECK(sensorHot(kMap[0].sensors[1], high) == 1050 && sensorRelease(kMap[0].sensors[1], high) == 1000);
  CHECK(sensorHot(kMap[0].sensors[2], high) == 1100 && sensorRelease(kMap[0].sensors[2], high) == 1050);
  // the stock trips (piano-cpufreq-hot=0) and a ceiling with its own release point
  CHECK(sensorHot(kMap[0].sensors[2], trips) == 1180 && sensorRelease(kMap[0].sensors[2], trips) == 1100);
  ClusterTrips own;
  own.hotDeci = 900;
  own.releaseDeci = 870;
  CHECK(sensorHot(kMap[1].sensors[1], own) == 900 && sensorRelease(kMap[1].sensors[1], own) == 870);
  own.releaseDeci = 950;                                              // a release point at or above the trip: the zone's hysteresis
  CHECK(sensorRelease(kMap[1].sensors[1], own) == 850);
  // the governor on the ceiling: a cluster at its top level with a sensor at 91 C steps down one level per 10 ms
  GovernorConfig gv;
  gv.externalKhz = capKhz(3532);
  gv.stepMs = 10;
  Governor g;
  g.init(CpuMode::govern, gv, kNcc1, 16, 14, 14);
  model.all(450);
  model.status[1][2] = statusWord(910, true);
  m.poll(model.io());
  uint64_t t = 10000;
  for (int i = 0; i < 5; ++i, t += 10) g.thermal(clusterThermal(m, 1, ceiling, false), t);
  CHECK(g.limit() == 10 && g.enforce(PowerSource::external) == 10);
  // with the stock trips the same reading changes nothing (the old behaviour)
  Governor old;
  old.init(CpuMode::govern, gv, kNcc1, 16, 14, 14);
  for (int i = 0; i < 5; ++i, t += 10) old.thermal(clusterThermal(m, 1, trips, false), t);
  CHECK(old.limit() == 15);
}

// ------------------------------------------------------------------------------------------------------------- interrupts, polling
static void testInterruptsAndPolling()
{
  CHECK(lowerIntBits(15) == 0x7fff && lowerIntBits(16) == 0xffff && lowerIntBits(7) == 0x7f && upperIntBits(9) == 0x1ff0000);
  const uint32_t ul = encodeUpperLower(700, 850);
  const Thresholds th = decodeThresholds(ul, 0);
  CHECK(th.lowerDeci == 700 && th.upperDeci == 850 && (ul >> 24) == 0);
  CHECK(decodeThresholds(encodeUpperLower(-50, 1200), 0).lowerDeci == -50);
  // suspend: every lower interrupt masked (and the upper ones while nothing services them), other bits kept, all pulsed clear
  SuspendMask sm = suspendMask(0, 15, false);
  CHECK(sm.mask == 0x7fff && sm.clear == 0x7fff);
  sm = suspendMask(0x00030000, 7, true);
  CHECK(sm.mask == (0x7fu | 0x7f0000u) && sm.clear == (0x7fu | 0x7f0000u));
  sm = suspendMask(0x80000001u, 9, false);
  CHECK(sm.mask == (0x80000000u | 0x1ffu) && sm.clear == 0x1ff);
  // poll tiers
  TsensModel model;
  model.all(450);
  Monitor m;
  ClusterTrips trips;
  m.poll(model.io());
  CHECK(pollTier(m, trips, false, false, 700) == Poll::base);
  CHECK(pollTier(m, trips, true, false, 700) == Poll::fast);    // a cluster thermally limited
  // a cluster above the fast-poll clock: every 100 ms while every sensor is under the fast-poll temperature (P9: before 2026-11-12
  // this was the 10 ms tier at any temperature), 10 ms from it up
  CHECK(pollTier(m, trips, false, true, 700) == Poll::clock && pollTier(m, trips, false, true, 700, 700) == Poll::clock);
  model.status[2][6] = statusWord(700, true);
  m.poll(model.io());
  CHECK(pollTier(m, trips, false, false, 700) == Poll::warm);
  CHECK(pollTier(m, trips, false, true, 700) == Poll::fast && pollTier(m, trips, false, true, 700, 750) == Poll::clock);
  model.status[1][1] = statusWord(950, true);                   // 10 C under cpu-1-0-0's 105 C trip
  m.poll(model.io());
  CHECK(pollTier(m, trips, false, false, 700) == Poll::fast);
  // the 90 C ceiling: fast from 80 C on a cpu-* sensor
  ClusterTrips ceiling;
  ceiling.hotDeci = kCeilingDeci;
  model.all(450);
  model.status[0][3] = statusWord(800, true);
  m.poll(model.io());
  CHECK(pollTier(m, ceiling, false, false, 900) == Poll::fast && pollTier(m, trips, false, false, 900) == Poll::base);
  // no reading at all with a fast cluster: fast (blind is not cool)
  model.all(450);
  for (unsigned c = 0; c < kControllers; ++c) model.mapped[c] = false;
  m.poll(model.io());
  CHECK(pollTier(m, trips, false, true, 700) == Poll::fast);
  CHECK(pollPeriodMs(Poll::base, 1000, 250, 10) == 1000 && pollPeriodMs(Poll::warm, 1000, 250, 10) == 250);
  CHECK(pollPeriodMs(Poll::warm, 100, 250, 10) == 100 && pollPeriodMs(Poll::fast, 100, 250, 10) == 10);
  CHECK(pollPeriodMs(Poll::fast, 5, 250, 10) == 5);
  CHECK(pollPeriodMs(Poll::clock, 100, 250, 10) == 100 && pollPeriodMs(Poll::clock, 1000, 250, 10) == 100);   // the governor's tick
  CHECK(pollPeriodMs(Poll::clock, 1000, 250, 10, 50) == 50 && pollPeriodMs(Poll::clock, 20, 250, 10) == 20);
  CHECK(!strcmp(pollName(Poll::clock), "clock") && !strcmp(pollName(Poll::fast), "fast") && kPollTiers == 4);
}

static void testSensorFaults()
{
  Scene scene;
  CHECK(scene.step(0, 1, 1120).after == State::passive);
  GovernorConfig config;
  Governor g;
  g.init(CpuMode::govern, config, kNcc1, 16, 14, 14);
  for (unsigned fault = 0; fault < 3; ++fault) {
    scene.model.all(450);
    scene.m.poll(scene.model.io());
    scene.p.update(scene.m, scene.now += 1000);
    scene.model.mapped[0] = fault != 2;
    scene.model.status[0][1] = statusWord(fault == 1 ? 2047 : 450, fault == 1);
    for (unsigned i = 0; i <= kStalePolls + 1; ++i) {
      scene.m.poll(scene.model.io());
      CHECK(scene.p.update(scene.m, scene.now).gpuLimited());
      CHECK(!clusterThermal(scene.m, 0, {}, false).valid);
      CHECK(clusterThermal(scene.m, 1, {}, false).valid);
      g.thermal(clusterThermal(scene.m, 0, {}, false), scene.now += 1000);
      g.setRuntimeCaps(false, 0, capKhz(4320), true);
      g.setBoostFloor(capKhz(4320));
      CHECK(g.tick({1000, PowerSource::external}) == 0);
    }
    scene.model.mapped[0] = true;
  }
  CHECK(!scene.step(0, 1, 450).gpuLimited());
  CHECK(!g.thermal(clusterThermal(scene.m, 0, {}, false), scene.now));
  CHECK(!g.thermal(clusterThermal(scene.m, 0, {}, false), scene.now + 999));
  CHECK(g.thermal(clusterThermal(scene.m, 0, {}, false), scene.now + 1000) && g.limit() == 1);

  Scene hot;
  CHECK(hot.step(2, 3, 1150).criticalPending);
  hot.model.status[2][3] = statusWord(1150, false);
  for (unsigned i = 0; i <= kStalePolls; ++i) {
    hot.m.poll(hot.model.io());
    const PolicyEvent e = hot.p.update(hot.m, hot.now += 1000);
    CHECK(e.after == State::passive && !e.criticalPending);
  }
  CHECK(hot.step(2, 3, 1150).criticalPending);
  CHECK(hot.step(2, 3, 1150).after == State::critical);
}

static void printMap()
{
  for (unsigned c = 0; c < kControllers; ++c)
    for (unsigned s = 0; s < kMap[c].count; ++s) {
      const Sensor &sn = kMap[c].sensors[s];
      std::printf("%llx %u %u %s %d %d %d %d\n", (unsigned long long)kMap[c].tm, kMap[c].count, s, sn.name, sn.passiveDeci,
                  sn.passiveHystDeci, sn.hotDeci, sn.criticalDeci);
    }
}

static void testAndroidCpuStep()
{
  const uint32_t little[] = {384000, 1785600, 2400000, 2745600, 3532800};
  const uint32_t prime[] = {1017600, 1958400, 2438400, 2649600, 4089600, 4320000};
  CHECK(!androidCpuArmed(CpuMode::fixed, 2400, 2438));
  CHECK(!androidCpuArmed(CpuMode::govern, 2300, 2438));
  CHECK(androidCpuArmed(CpuMode::govern, 2400, 2438));
  CHECK(androidCpuRequestValid(0) && androidCpuRequestValid(1) && !androidCpuRequestValid(2) && !androidCpuRequestValid(-1));
  CHECK(androidCpuLpmValue(32, 0) == 0 && androidCpuLpmValue(32, 1) == 1);
  CHECK(androidCpuLpmValue(0, 0) < 0 && androidCpuLpmValue(64, 1) < 0 && androidCpuLpmValue(32, 2) < 0);

  GovernorConfig config{};
  config.capKhz = capKhz(2400);
  config.batteryKhz = 1785999;
  config.externalKhz = 3532999;
  Governor g;
  g.init(CpuMode::govern, config, little, 5, 4, 2);
  AndroidCpuInput in{true, false, true, true, false, false, PowerSource::external, Profile::bySource, 0};
  auto selection = [&] {
    const auto s = androidCpuSelection(in);  // Profile 0 with PianoPolicy's independently published LPM input.
    g.selectAndroidCap(s.enabled ? kAndroidNextKhz[0] : 0);
    return s;
  };
  CHECK(!selection().enabled && g.ceiling(PowerSource::external) == 2);
  in.requested = true;
  CHECK(selection().enabled && g.tick(tick(1000, PowerSource::external)) == 3);
  in.lpm = 1;
  auto selected = selection();
  CHECK(!selected.enabled && g.enforce(selected.power) == 1);
  in.lpm = 0;
  CHECK(selection().enabled);
  for (unsigned t = 0; t < 3; ++t) g.tick(tick(1000, PowerSource::external));
  CHECK(g.level() == 3);
  in.requested = false;
  CHECK(!selection().enabled && g.enforce(PowerSource::external) == 2);
  in.requested = true;
  in.lpm = -1;
  CHECK(!selection().enabled);
  in.lpm = 0;
  in.source = PowerSource::battery;
  in.profile = Profile::balanced;
  selected = selection();
  CHECK(!selected.enabled && selected.power == PowerSource::battery);
  in.armed = false;
  CHECK(selection().power == PowerSource::external);  // unchanged legacy profile behavior
  in.armed = true;
  in.source = PowerSource::external;
  in.boost = true;
  CHECK(!selection().enabled);
  in.boost = false;
  in.sleeping = true;
  CHECK(!selection().enabled);
  in.sleeping = false;
  in.valid = false;
  CHECK(!selection().enabled);
  in.valid = true;
  in.domains = false;
  CHECK(!selection().enabled);
  in.domains = true;
  in.profile = Profile::saver;
  selected = selection();
  CHECK(!selected.enabled && selected.power == PowerSource::battery);
  in.profile = Profile::bySource;
  g.thermal(cut(), 1000);
  CHECK(selection().enabled && g.ceiling(PowerSource::external) == 0 && g.limit() == 0);
  config.capKhz = capKhz(2438);
  config.externalKhz = 2438999;
  g.init(CpuMode::govern, config, prime, 6, 4, 2);
  g.selectAndroidCap(kAndroidNextKhz[1]);
  CHECK(g.khz(g.ceiling(PowerSource::external)) == 2438400);   // explicit source cap wins
  config.externalKhz = 0;
  g.init(CpuMode::govern, config, prime, 6, 2, 2);
  g.selectAndroidCap(kAndroidNextKhz[1]);
  CHECK(g.khz(g.ceiling(PowerSource::external)) == 2438400);   // firmware sustained cap wins
  g.init(CpuMode::govern, config, prime, 6, 4, 2);
  g.selectAndroidCap(kAndroidNextKhz[1]);
  CHECK(g.khz(g.tick(tick(1000, PowerSource::external))) == 2649600);

  Cpucp firmware;
  firmware.khz[0].assign(little, little + 5);
  firmware.khz[1].assign(prime, prime + 6);
  scmi::Channel channel;
  channel.io = firmware.io();
  for (unsigned d = 0; d < 2; ++d) {
    firmware.current[d] = 2;
    scmi::Domain domain;
    CHECK(!scmi::describeDomain(channel, firmware.version, d, domain) && domain.indexing);
    uint32_t frequencies[scmi::kMaxLevels]{};
    for (unsigned i = 0; i < domain.count; ++i) frequencies[i] = domain.levels[i].khz;
    config.capKhz = capKhz(d ? 2438 : 2400);
    g.init(CpuMode::govern, config, frequencies, domain.count, domain.sustained, firmware.current[d]);
    g.selectAndroidCap(kAndroidNextKhz[d]);
    const unsigned want = g.tick(tick(1000, PowerSource::external));
    CHECK(frequencies[want] == kAndroidNextKhz[d] && domain.levels[want].key == 3);
    firmware.setStatus = -3;
    CHECK(scmi::levelSet(channel, domain, d, want) == -3);
    int actual = -1;
    CHECK(!scmi::levelGet(channel, domain, d, actual) && actual == 2);
    firmware.setStatus = 0;
    CHECK(!scmi::levelSet(channel, domain, d, want));
    CHECK(!scmi::levelGet(channel, domain, d, actual) && actual == int(want));
    g.selectAndroidCap(0);
    CHECK(!scmi::levelSet(channel, domain, d, g.enforce(PowerSource::external)));
    CHECK(!scmi::levelGet(channel, domain, d, actual) && frequencies[actual] == kAndroidBaseKhz[d]);
  }
}

// The stock-level policy (Perf.h, 2026-11-22): the virtual skin, the step tables with hysteresis, the onset burst, and the
// Governor's runtime caps (machdep.piano_cpufreq_perf 0 = the v13.1x caps, 1 = profile + perf cap).
static void testPerf()
{
  using namespace pianothermal::perf;
  // Virtual skin uses the stock sum, with a specific exception for the DSP-owned charger pin.
  int32_t in[kSkinInputs] = {30000, 30000, 30000, 30000, 30000};
  Skin s = virtualSkin(in, 0x1f);
  CHECK(s.valid && s.milliC == 30000 * 943 / 1000 + 1600 && s.used == 0x1f);
  CHECK(!virtualSkin(in, 0x1e).valid);                     // no battery
  CHECK(!virtualSkin(in, (1u << kSkinBattery) | (1u << kSkinWifi)).valid);   // no skin thermistor
  const uint32_t pinHeldMask = kSkinMask & ~(1u << kSkinCharger);
  s = virtualSkin(in, pinHeldMask, true);
  CHECK(s.valid && s.used == pinHeldMask && s.milliC == 30000 * 943 / 1000 + 1600);
  CHECK(!virtualSkin(in, pinHeldMask, false).valid);
  CHECK(!virtualSkin(in, pinHeldMask & ~(1u << kSkinQuiet), true).valid);
  int32_t stock[kSkinInputs] = {35000, 38000, 36000, 40000, 42000};   // the stock arithmetic: weighted sum / 1000 + 1.6 C
  CHECK(virtualSkin(stock, 0x1f).milliC == (500 * 35000 + 131 * 38000 - 9 * 36000 + 89 * 40000 + 232 * 42000) / 1000 + 1600);
  // step tables: below 15 C no cap; 15 C -> 2745.6 / 3072; up the triggers at once, down only under the clear point
  SkinCap c0, c1;
  CHECK(c0.update(kCluster0, kCluster0Steps, true, 14000) == 0 && c0.step() == -1);
  CHECK(c0.update(kCluster0, kCluster0Steps, true, 15000) == 3532800);
  CHECK(c1.update(kCluster1, kCluster1Steps, true, 30000) == 4089600);
  CHECK(c1.update(kCluster1, kCluster1Steps, true, 44000) == 3801600);
  CHECK(c1.update(kCluster1, kCluster1Steps, true, 41000) == 3801600);   // above the 41 C clear point: held
  CHECK(c1.update(kCluster1, kCluster1Steps, true, 40900) == 4089600);
  CHECK(c0.update(kCluster0, kCluster0Steps, true, 52000) == 1555200 && c0.step() == int(kCluster0Steps) - 1);
  CHECK(c0.update(kCluster0, kCluster0Steps, false, 0) == 1555200);       // no reading: the step stays
  SkinCap cold;
  CHECK(cold.update(kCluster1, kCluster1Steps, false, 0) == skinFaultCap(1));
  CHECK(c0.update(kCluster0, kCluster0Steps, true, 47000) == 2745600);   // 52 -> 47: down to the step whose clear point holds (48.5 C, clear 45.5)
  CHECK(c0.update(kCluster0, kCluster0Steps, true, 45400) == 3072000);
  // the tables are ordered and every clear point under its trigger
  for (unsigned i = 0; i < kCluster0Steps; ++i) CHECK(kCluster0[i].clrMilli < kCluster0[i].trigMilli && (!i || kCluster0[i].trigMilli > kCluster0[i - 1].trigMilli));
  for (unsigned i = 0; i < kCluster1Steps; ++i) CHECK(kCluster1[i].clrMilli < kCluster1[i].trigMilli && (!i || kCluster1[i].trigMilli > kCluster1[i - 1].trigMilli));
  // burst: opens at an onset only, ends after the window, needs the gap and a new onset; never from the skin limit; not on saver
  BurstConfig bc;
  bc.khz = 4089999;
  Burst b;
  CHECK(!b.tick(bc, 0, false, true, true, 30000));
  CHECK(b.tick(bc, 20, true, true, true, 30000) && b.windows() == 1);    // onset
  CHECK(b.tick(bc, 1000, true, true, true, 30000));
  CHECK(!b.tick(bc, 1520, true, true, true, 30000));                     // 1.5 s: over
  CHECK(!b.tick(bc, 3000, true, true, true, 30000));                     // sustained load: no new onset, no new burst
  CHECK(!b.tick(bc, 3020, false, true, true, 30000));
  CHECK(b.tick(bc, 3040, true, true, true, 30000) && b.windows() == 2);  // a new onset after the gap
  CHECK(!b.tick(bc, 3060, false, true, true, 30000));                    // the load went: closed
  CHECK(!b.tick(bc, 3080, true, true, true, 30000));                     // an onset inside the 500 ms gap: refused
  CHECK(!b.tick(bc, 3700, false, true, true, 30000) && b.tick(bc, 3720, true, true, true, 30000));
  CHECK(!b.tick(bc, 3740, true, true, true, 51000));                     // the skin limit closes it
  Burst missing;
  CHECK(!missing.tick(bc, 0, true, true, false, 0));
  CHECK(!missing.tick(bc, 10, false, true, true, 30000));
  CHECK(missing.tick(bc, 20, true, true, true, 30000));
  CHECK(!missing.tick(bc, 30, true, true, false, 0));
  CHECK(!missing.tick(bc, 600, true, true, true, 30000));
  Burst saver;
  CHECK(!saver.tick(bc, 0, false, false, true, 30000) && !saver.tick(bc, 20, true, false, true, 30000));
  CHECK(perfCapKhz(3072000, false, 4089999) == 3072000 && perfCapKhz(3072000, true, 4089999) == 4089999);
  CHECK(perfCapKhz(0, true, 4089999) == 0 && perfCapKhz(1017600, true, 4089999) == 4089999);
  CHECK(downTicksFor(100, 20) == 5 && downTicksFor(300, 100) == 3 && downTicksFor(0, 20) == 1 && downTicksFor(110, 20) == 6);
  // the Governor's runtime caps on NCC1's table: v13.1x = hard 2438.4 on power; perf = profile caps + the perf cap
  const uint32_t ncc1[] = {1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600, 2841600, 3072000, 3283200,
                           3513600, 3801600, 4089600, 4204800, 4320000};
  GovernorConfig gc;
  gc.batteryKhz = capKhz(1958);
  gc.externalKhz = capKhz(4089);
  gc.hispeedKhz = 1800000;
  Governor g;
  g.init(CpuMode::govern, gc, ncc1, 16, 13, 0);
  g.setRuntimeCaps(true, capKhz(2438), 0);
  CHECK(g.khz(g.ceiling(PowerSource::external)) == 2438400 && g.khz(g.ceiling(PowerSource::battery)) == 1958400);
  g.setRuntimeCaps(false, 0, perfCapKhz(3072000, false, capKhz(4089)));
  CHECK(g.khz(g.ceiling(PowerSource::external)) == 3072000);
  g.setRuntimeCaps(false, 0, perfCapKhz(3072000, true, capKhz(4089)));
  CHECK(g.khz(g.ceiling(PowerSource::external)) == 4089600 && g.khz(g.ceiling(PowerSource::battery)) == 1958400);
  CHECK(g.khz(g.ceilingFor(PowerSource::external, 3072000)) == 3072000);
  // a burst of load from the floor: hispeed at once, the burst ceiling next; the raw want says "more than the 3072 ceiling"
  g.setRuntimeCaps(false, 0, 3072000);
  g.setDownTicks(5);
  CHECK(g.khz(g.tick({1000, PowerSource::external})) == 1958400);
  CHECK(g.khz(g.tick({1000, PowerSource::external})) == 2649600);
  CHECK(g.khz(g.tick({1000, PowerSource::external})) == 3072000 && g.rawWant() > g.ceilingFor(PowerSource::external, 3072000));
  // downs held 5 ticks
  for (int i = 0; i < 4; ++i) CHECK(g.khz(g.tick({0, PowerSource::external})) == 3072000);
  CHECK(g.khz(g.tick({0, PowerSource::external})) == 1017600);
  // the thermal limit stays on top of the burst
  ThermalInput hot{true, 1, 1, false};
  g.setRuntimeCaps(false, 0, capKhz(4089));
  g.thermal(hot, 1000);
  CHECK(g.limit() == 14 && g.khz(g.ceiling(PowerSource::external)) == 4089600);   // limit 14 = 4204.8 >= sustained: no change yet
  for (uint64_t ms = 1010; ms < 1100; ms += 10) g.thermal(hot, ms);
  CHECK(g.khz(g.ceiling(PowerSource::external)) < 4089600);
  // mode 2: over sustained only while asked, still under the power cap and the thermal limit
  GovernorConfig g2c = gc;
  g2c.externalKhz = capKhz(4320);
  Governor g2;
  g2.init(CpuMode::govern, g2c, ncc1, 16, 13, 0);
  g2.setRuntimeCaps(false, 0, 0, false);
  CHECK(g2.khz(g2.ceiling(PowerSource::external)) == 4089600);
  g2.setRuntimeCaps(false, 0, capKhz(4320), false);
  CHECK(g2.khz(g2.ceiling(PowerSource::external)) == 4089600);   // not asked: sustained stays the top
  g2.setRuntimeCaps(false, 0, capKhz(4320), true);
  CHECK(g2.khz(g2.ceiling(PowerSource::external)) == 4320000);
  CHECK(g2.khz(g2.ceiling(PowerSource::battery)) == 1958400);
  g2.setRuntimeCaps(true, capKhz(2438), capKhz(4320), true);
  CHECK(g2.khz(g2.ceiling(PowerSource::external)) == 2438400);   // a hard cap still wins
  g2.setRuntimeCaps(false, 0, capKhz(4320), true);
  g2.thermal(hot, 5000);
  CHECK(g2.limit() == 14 && g2.khz(g2.ceiling(PowerSource::external)) == 4204800);
  // High Power (Profile::performance, docs/policy.md 12): the top level as the perf cap, over sustained, on battery too (the
  // external caps); a load from the floor reaches the top; the firmware's refusal keeps sustained; a hard cap and the thermal
  // limit stay on top; the cluster whose sustained level is its top (NCC0 3532.8) is not lifted past it.
  GovernorConfig hc = gc;
  hc.externalKhz = capKhz(4320);
  Governor h;
  h.init(CpuMode::govern, hc, ncc1, 16, 13, 0);
  const PowerSource hpPower = profilePower(PowerSource::battery, Profile::performance);
  HighPowerCap hp = highPowerCap(capKhz(4320), false);
  CHECK(hp.aboveSustained && hp.khz == 4320999);
  h.setRuntimeCaps(false, 0, hp.khz, hp.aboveSustained);
  CHECK(h.khz(h.ceiling(hpPower)) == 4320000);
  h.setDownTicks(5);
  for (int i = 0; i < 6; ++i) h.tick({1000, hpPower});
  CHECK(h.khz(h.level()) == 4320000);
  hp = highPowerCap(capKhz(4320), true);   // the firmware refused a level over sustained this boot
  CHECK(!hp.aboveSustained);
  h.setRuntimeCaps(false, 0, hp.khz, hp.aboveSustained);
  CHECK(h.khz(h.ceiling(hpPower)) == 4089600 && h.khz(h.enforce(hpPower)) <= 4089600);
  h.setRuntimeCaps(true, capKhz(2438), capKhz(4320), true);
  CHECK(h.khz(h.ceiling(hpPower)) == 2438400);   // a hard cap given still wins
  h.setRuntimeCaps(false, 0, capKhz(4320), true);
  for (uint64_t ms = 6000; ms < 6200; ms += 10) h.thermal(hot, ms);
  CHECK(h.khz(h.ceiling(hpPower)) < 4089600 && h.khz(h.enforce(hpPower)) < 4089600);   // the thermal limit acts on High Power too
  const uint32_t ncc0[] = {384000, 556800, 748800, 960000, 1152000, 1363200, 1555200, 1785600, 1996800, 2227200, 2400000, 2745600,
                           2918400, 3072000, 3321600, 3532800};
  GovernorConfig hc0 = hc;
  hc0.externalKhz = capKhz(3532);
  Governor h0;
  h0.init(CpuMode::govern, hc0, ncc0, 16, 15, 0);
  h0.setRuntimeCaps(false, 0, capKhz(3532), true);
  CHECK(h0.khz(h0.ceiling(hpPower)) == 3532800);
}

// The launch / input boosts (Perf.h, 2026-11-22): the exec path filter, the app name, which boost holds, and the Governor's floor.
static void testBoosts()
{
  using namespace pianothermal::perf;
  CHECK(isAppLaunchPath("/System/Applications/Calculator.app/Contents/MacOS/Calculator"));
  CHECK(isAppLaunchPath("/Applications/Safari.app/Contents/MacOS/Safari"));
  CHECK(!isAppLaunchPath("/usr/bin/open"));
  CHECK(!isAppLaunchPath("/System/Library/Frameworks/WebKit.framework/Versions/A/XPCServices/com.apple.WebKit.WebContent.xpc/Contents/MacOS/com.apple.WebKit.WebContent"));
  CHECK(!isAppLaunchPath("/Applications/X.app/Contents/XPCServices/Y.xpc/Contents/MacOS/Y"));
  CHECK(!isAppLaunchPath(nullptr));
  char n[40];
  appName("/System/Applications/Utilities/Activity Monitor.app/Contents/MacOS/Activity Monitor", n, sizeof n);
  CHECK(!strcmp(n, "Activity Monitor"));
  appName("/usr/bin/true", n, sizeof n);
  CHECK(!n[0]);
  appName("/Applications/A.app/Contents/MacOS/A", n, 2);
  CHECK(!strcmp(n, "A"));
  // launch wins over input; windows end; an event stamped after now counts as now
  CHECK(boostAt(10000000000ull, 9000000000ull, 1500, 9990000000ull, 200) == BoostKind::launch);
  CHECK(boostAt(10600000000ull, 9000000000ull, 1500, 10500000000ull, 200) == BoostKind::input);
  CHECK(boostAt(10800000000ull, 9000000000ull, 1500, 10500000000ull, 200) == BoostKind::none);
  CHECK(boostAt(10000000000ull, 10000000500ull, 1500, 0, 200) == BoostKind::launch);
  CHECK(boostAt(10000000000ull, 0, 1500, 0, 200) == BoostKind::none);
  CHECK(boostAt(10000000000ull, 9000000000ull, 0, 0, 200) == BoostKind::none);
  // the Governor's boost floor: applied at once by enforce, under the ceiling and the thermal limit, gone when cleared
  const uint32_t ncc1[] = {1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600, 2841600, 3072000, 3283200,
                           3513600, 3801600, 4089600, 4204800, 4320000};
  GovernorConfig gc;
  gc.batteryKhz = capKhz(1958);
  gc.externalKhz = capKhz(4089);
  Governor g;
  g.init(CpuMode::govern, gc, ncc1, 16, 13, 0);
  g.setRuntimeCaps(false, 0, 3072000);
  CHECK(g.khz(g.enforce(PowerSource::external)) == 1017600);
  g.setBoostFloor(1958000);
  CHECK(g.khz(g.enforce(PowerSource::external)) == 1958400);              // the input floor at once
  CHECK(g.khz(g.tick({0, PowerSource::external})) == 1958400);            // an idle decision keeps it
  g.setRuntimeCaps(false, 0, capKhz(4089));
  g.setBoostFloor(4089000);
  CHECK(g.khz(g.enforce(PowerSource::external)) == 4089600);              // the launch pin
  g.setRuntimeCaps(false, 0, 1689600);
  CHECK(g.khz(g.enforce(PowerSource::external)) == 1689600);              // a lower ceiling wins over the floor
  g.setBoostFloor(0);
  g.setRuntimeCaps(false, 0, 3072000);
  g.setDownTicks(2);
  CHECK(g.khz(g.tick({0, PowerSource::external})) == 1689600);
  CHECK(g.khz(g.tick({0, PowerSource::external})) == 1017600);            // without the floor it falls after the hold
  ThermalInput hot{true, 1, 1, false};
  g.setBoostFloor(4089000);
  g.setRuntimeCaps(false, 0, capKhz(4089));
  for (uint64_t ms = 0; ms < 60; ms += 10) g.thermal(hot, 1 + ms);
  CHECK(g.khz(g.enforce(PowerSource::external)) == g.khz(g.limit()) && g.limit() < 13);   // the thermal limit caps the pin
  Governor legacy;
  legacy.init(CpuMode::fixed, gc, ncc1, 16, 13, 0);
  legacy.setBoostFloor(4089000);
  CHECK(legacy.boostFloorKhz() == 0);                                     // not in fixed mode
}

// The full table (Perf.h fullopp, 2026-11-22 22:43): the stock scenes (normal, nolimits) and their boost limits, the battery limit,
// the scene cap with the battery limit on top, the WALT-like demand, the Governor's demand decision, the thermal limit's release
// rate, and the sweep pin (floor = ceiling, over sustained, the thermal limit on top).
static void testFullopp()
{
  using namespace pianothermal::perf;
  const SceneTable normal = sceneTable(perf::Scene::normal), nolimits = sceneTable(perf::Scene::nolimits);
  CHECK(normal.steps[0] == kCluster0 && normal.count[1] == kCluster1Steps && normal.boostLimitMilli == 51000 && !strcmp(normal.name, "normal"));
  CHECK(nolimits.count[0] == 1 && nolimits.count[1] == 1 && nolimits.boostLimitMilli == 51000 && !strcmp(nolimits.name, "nolimits"));
  CHECK(sceneFor(true) == perf::Scene::nolimits && sceneFor(false) == perf::Scene::normal);
  // nolimits: no cap (the whole table) up to 51 C, then 748.8 / 1017.6, cleared under 50 C
  SkinCap n0, n1;
  CHECK(n0.update(nolimits.steps[0], 1, true, 50900) == 0 && n1.update(nolimits.steps[1], 1, true, 45000) == 0);
  CHECK(n0.update(nolimits.steps[0], 1, true, 51000) == 748800 && n1.update(nolimits.steps[1], 1, true, 51000) == 1017600);
  CHECK(n0.update(nolimits.steps[0], 1, true, 50100) == 748800 && n0.update(nolimits.steps[0], 1, true, 49900) == 0);
  CHECK(n1.update(nolimits.steps[1], 1, false, 0) == 1017600);   // no reading: the step stays
  // the same 40 C virtual skin: normal caps cpu6-7 at 1401.6 (the installed v13.1y6 picture), nolimits not at all
  SkinCap w1, w2;
  CHECK(w1.update(normal.steps[1], normal.count[1], true, 40300) == 4089600 && w2.update(nolimits.steps[1], 1, true, 40300) == 0);
  // the battery limit: <= 3 % -> 1785.6 / 1401.6, <= 1 % -> 1363.2 / 1401.6; down only at 2 % / 4 %; no reading keeps it
  SocLimit b;
  CHECK(b.update(78) == 0 && b.khz(0) == 0 && b.khz(1) == 0);
  CHECK(b.update(3) == 1 && b.khz(0) == 1785600 && b.khz(1) == 1401600);
  CHECK(b.update(1) == 2 && b.khz(0) == 1363200);
  CHECK(b.update(-1) == 2);
  CHECK(b.update(2) == 1 && b.update(3) == 1 && b.update(4) == 0);
  CHECK(b.update(0) == 2 && b.update(5) == 0);
  CHECK(fullCapKhz(3072000, 0) == 3072000 && fullCapKhz(0, 1785600) == 1785600 && fullCapKhz(3072000, 1401600) == 1401600 &&
        fullCapKhz(1017600, 1401600) == 1017600 && fullCapKhz(0, 0) == 0);
  // WALT-like demand: max(latest, mean of the history), kHz-equivalent
  CHECK(workKhz(500, 2000000) == 1000000 && workKhz(1000, 4320000) == 4320000 && workKhz(0, 3000000) == 0);
  WaltCore wc;
  CHECK(wc.push(1000000) == 1000000);                 // one window: itself
  CHECK(wc.push(0) == 500000);                        // idle window: the mean holds half
  CHECK(wc.push(3000000) == 3000000);                 // a burst: the latest wins at once
  CHECK(wc.push(0) == 1000000 && wc.push(0) == 800000);
  CHECK(wc.push(0) == 600000);                        // the history is 5 windows: the first (1 GHz) dropped
  wc.reset();
  CHECK(wc.push(200000) == 200000);
  // the Governor on the demand: need = demand / 0.8; hispeed still at >= 90 % busy
  const uint32_t ncc1[] = {1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600, 2841600, 3072000, 3283200,
                           3513600, 3801600, 4089600, 4204800, 4320000};
  GovernorConfig gc;
  gc.externalKhz = capKhz(4320);
  gc.hispeedKhz = 1800000;
  Governor g;
  g.init(CpuMode::govern, gc, ncc1, 16, 13, 0);
  g.setRuntimeCaps(false, 0, capKhz(4320), true);
  CHECK(g.khz(g.tick({100, PowerSource::external, 2000000})) == 2649600);   // 2.0 GHz of work / 0.8 = 2.5 GHz -> 2649.6
  CHECK(g.khz(g.tick({950, PowerSource::external, 1000000})) == 2649600);   // a lower want waits for the down hold
  g.setDownTicks(1);
  CHECK(g.khz(g.tick({100, PowerSource::external, 800000})) == 1958400);   // down to the fastest the held ticks wanted (hispeed)
  CHECK(g.khz(g.tick({100, PowerSource::external, 800000})) == 1017600);   // 1.0 GHz -> 1017.6
  CHECK(g.khz(g.tick({950, PowerSource::external, 800000})) == 1958400);   // >= 90 % busy: at least hispeed (1800 -> 1958.4)
  CHECK(g.khz(g.tick({1000, PowerSource::external, 4320000})) == 4320000);  // the full table: over sustained, to the top
  CHECK(g.khz(g.tick({0, PowerSource::external, 0})) == 1017600);           // no demand: the busy path (0 % -> the slowest)
  // the release rate: the stock rule's faster release (riseMs 100) against the 1 s default
  Governor r;
  r.init(CpuMode::govern, gc, ncc1, 16, 13, 15);
  ThermalInput hot{true, 1, 1, false}, cool{true, -100, -10, false};
  for (uint64_t ms = 10; ms <= 50; ms += 10) r.thermal(hot, ms);
  const unsigned low = r.limit();
  CHECK(low == 10);
  r.setRiseMs(100);
  r.thermal(cool, 100);
  CHECK(!r.thermal(cool, 150) && r.thermal(cool, 200) && r.limit() == low + 1);
  CHECK(r.thermal(cool, 300) && r.limit() == low + 2);
  // the sweep pin: floor = ceiling = the level (over sustained when asked), the thermal limit on top, the power cap on top
  Governor p;
  p.init(CpuMode::govern, gc, ncc1, 16, 13, 0);
  p.setBoostFloor(4204800);
  p.setRuntimeCaps(false, 0, 4204800, true);
  CHECK(p.khz(p.enforce(PowerSource::external)) == 4204800 && p.khz(p.tick({0, PowerSource::external})) == 4204800);
  p.setBoostFloor(2438400);
  p.setRuntimeCaps(false, 0, 2438400, false);
  CHECK(p.khz(p.enforce(PowerSource::external)) == 2438400 && p.khz(p.tick({1000, PowerSource::external})) == 2438400);
  for (uint64_t ms = 10; ms <= 100; ms += 10) p.thermal(hot, ms);
  CHECK(p.khz(p.enforce(PowerSource::external)) == p.khz(p.limit()) && p.khz(p.limit()) < 2438400);   // 95 C still wins over the pin
  GovernorConfig saver = gc;
  saver.batteryKhz = capKhz(1958);
  Governor q;
  q.init(CpuMode::govern, saver, ncc1, 16, 13, 0);
  q.setBoostFloor(4320000);
  q.setRuntimeCaps(false, 0, 4320000, true);
  CHECK(q.khz(q.enforce(PowerSource::battery)) == 1958400);   // the power cap (Power Saver) stays on top of a pin
}


static void testMemlat()
{
  using namespace pianothermal;
  struct MemlatSim {
    uint32_t mem[scmi::kShmemBytes / 4]{};
    bool supports0x80 = true;
    uint32_t configuredMask = 0;
    bool running = false;
    uint32_t sampleMs = 0;
    uint32_t legacyMethod = 0;
    uint32_t monitorsSet = 0;
    uint32_t freqMaps = 0;
    static uint32_t r(void *c, uint32_t o) { return static_cast<MemlatSim *>(c)->mem[o / 4]; }
    static void w(void *c, uint32_t o, uint32_t v) { static_cast<MemlatSim *>(c)->mem[o / 4] = v; }
    static void ringCb(void *c) { static_cast<MemlatSim *>(c)->handle(); }
    static uint64_t now(void *) { return 100; }
    static void pause(void *, uint32_t) {}
    scmi::Io io() {
      mem[scmi::kChanStatus / 4] = scmi::kStatusFree;
      return {this, r, w, ringCb, now, pause};
    }
    void reply(uint32_t h, const uint32_t *wds, unsigned n) {
      mem[scmi::kHeader / 4] = h;
      mem[scmi::kLength / 4] = 4u + 4u * n;
      for (unsigned i = 0; i < n; ++i) mem[scmi::kPayload / 4 + i] = wds[i];
      mem[scmi::kChanStatus / 4] = scmi::kStatusFree;
    }
    void handle() {
      const uint32_t h = mem[scmi::kHeader / 4];
      const scmi::Header hd = scmi::decodeHeader(h);
      if (hd.protocol == scmi::kProtocolBase && hd.message == scmi::kBaseDiscoverListProtocols) {
        const uint32_t protos = supports0x80 ? (0x13u | (0x80u << 8)) : 0x13u;
        const uint32_t out[3] = {0u, supports0x80 ? 2u : 1u, protos};
        reply(h, out, 3);
        return;
      }
      if (hd.protocol == scmi::kProtocolQcomGeneric) {
        if (!supports0x80) {
          const uint32_t out[1] = {uint32_t(-1)};
          reply(h, out, 1);
          return;
        }
        if (hd.message == memlat::kMsgVersion) {
          const uint32_t out[2] = {0u, 0x10000u};
          reply(h, out, 2);
          return;
        }
        const uint32_t param = mem[scmi::kPayload / 4 + 3];
        if (hd.message == memlat::kMsgSetParam) {
          const uint32_t *p = &mem[scmi::kPayload / 4 + 4];
          if (param == memlat::kParamSetMemGroup) {
            const uint32_t hw = p[1];
            if (p[0] != memlat::kAllCpuMask) { const uint32_t out[1] = {uint32_t(-2)}; reply(h, out, 1); return; }
            if (configuredMask & (1u << hw)) { const uint32_t out[1] = {uint32_t(-6)}; reply(h, out, 1); return; }
            configuredMask |= (1u << hw);
          } else if (param == memlat::kParamSetMonitor) {
            ++monitorsSet;
          } else if (param == memlat::kParamSetFreqMap) {
            ++freqMaps;
          } else if (param == memlat::kParamSetSampleMs) {
            sampleMs = p[0];
          } else if (param == memlat::kParamSetLegacyFreqMethod) {
            legacyMethod = p[0];
          }
          const uint32_t out[1] = {0u};
          reply(h, out, 1);
          return;
        }
        if (hd.message == memlat::kMsgGetParam && param == memlat::kParamGetCurFreq) {
          const uint32_t hw = mem[scmi::kPayload / 4 + 4];
          const uint32_t out[2] = {0u, hw == memlat::kHwDdr ? 2092000u : hw == memlat::kHwLlcc ? 806000u : 1u};
          reply(h, out, 2);
          return;
        }
        if (hd.message == memlat::kMsgStartActivity) {
          running = true;
          const uint32_t out[1] = {0u};
          reply(h, out, 1);
          return;
        }
        if (hd.message == memlat::kMsgStopActivity) {
          running = false;
          const uint32_t out[1] = {0u};
          reply(h, out, 1);
          return;
        }
      }
      const uint32_t out[1] = {uint32_t(-1)};
      reply(h, out, 1);
    }
  };

  // Case 1: SM8750 0x80 supported — configures DDR (0x03f+0x0c0+0x0ff) + LLCC (0x03f+0x0c0), toggles cleanly without -6, then upgrades to QoS
  {
    MemlatSim sim;
    scmi::Channel ch;
    ch.io = sim.io();
    memlat::State st{};
    CHECK(memlat::probeVersion(ch, st) == 0 && st.has0x80 && st.protoVer == 0x10000u);
    CHECK(memlat::startSm8750(ch, st, false) == 0 && st.running && sim.running);
    CHECK(st.configuredMask == 0x3u && sim.configuredMask == 0x3u && sim.monitorsSet == 5u && sim.freqMaps == 5u);
    CHECK(sim.sampleMs == 4u && sim.legacyMethod == 1u);
    CHECK(memlat::queryAllCurFreqs(ch, st, false) == 0 && st.ddrKhz[0] == 2092000u && st.llccKhz[1] == 806000u);
    CHECK(memlat::stopSm8750(ch, st) == 0 && !st.running && !sim.running);
    // Restarting must reuse START_TIMER without re-sending SET_MEM_GROUP (-6), and upgrade group 2 only when enableQos=true
    CHECK(memlat::startSm8750(ch, st, true) == 0 && st.running && st.configuredMask == 0x7u && sim.monitorsSet == 7u);
    CHECK(memlat::queryAllCurFreqs(ch, st, true) == 0 && st.qosVal[0] == 1u && ch.lastError == 0);
  }
  // Case 2: 0x80 unsupported (-1) — NEVER poisons ch.lastError for 0x13 cpufreq!
  {
    MemlatSim sim;
    sim.supports0x80 = false;
    scmi::Channel ch;
    ch.io = sim.io();
    memlat::State st{};
    CHECK(memlat::startSm8750(ch, st, false) == -1 && !st.has0x80 && st.failedStep == 1u && ch.lastError == 0);
  }
}

int main(int argc, char **argv)
{
  if (argc > 1 && !strcmp(argv[1], "--map")) {
    printMap();
    return 0;
  }
  testDecode();
  testMap();
  testPoll();
  testPolicy();
  testScmi();
  testLoadWindow();
  testGovernor();
  testAndroidCpuStep();
  testBoost();
  testProfileAndSleep();
  testCluster();
  testSensorFaults();
  testInterruptsAndPolling();
  testPerf();
  testBoosts();
  testFullopp();
  testMemlat();
  {
    PolicyConfig cfg;
    cfg.warmDeci = 850;
    cfg.warmHystDeci = 50;
    cfg.warmHoldMs = 500;
    TsensModel model;
    model.all(450);
    Monitor m;
    Policy p(cfg);
    auto stepAt = [&](uint64_t tMs, int32_t deci) {
      model.all(450);
      model.status[1][0] = statusWord(deci, true);
      m.poll(model.io());
      return p.update(m, tMs);
    };
    // Brief 10 ms spikes to 88.8 C (< 500 ms dwell) must NOT enter State::warm:
    CHECK(stepAt(1000, 888).after == State::normal);
    CHECK(stepAt(1200, 888).after == State::normal);
    CHECK(stepAt(1490, 888).after == State::normal);
    // Dropping back below 85.0 C resets the streak:
    CHECK(stepAt(1495, 840).after == State::normal);
    CHECK(stepAt(1600, 888).after == State::normal);
    CHECK(stepAt(2050, 888).after == State::normal);
    // Sustained >= 500 ms enters State::warm and holds until < 80.0 C (warmDeci - warmHystDeci):
    CHECK(stepAt(2100, 888).after == State::warm);
    CHECK(stepAt(2120, 810).after == State::warm);
    CHECK(stepAt(2140, 799).after == State::normal);
  }
  if (failures) {
    std::printf("thermal_host: %d FAILED\n", failures);
    return 1;
  }
  std::printf("thermal_host: all passed\n");
  return 0;
}
