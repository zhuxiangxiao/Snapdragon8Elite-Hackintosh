// SPDX-License-Identifier: BSD-2-Clause-Patent
// CPU demand of an SCMI performance domain: context-switch PELT + per-CPU runqueue continuity + 1.69 GHz interactive floor.
#pragma once
#include <stdint.h>
#include "Scmi.h"

namespace pianothermal::schedutil {

constexpr unsigned kFracBits = 30;
constexpr uint64_t kOneFrac = uint64_t(1) << kFracBits;
constexpr uint32_t kUtilOne = 1u << 20;   // thread utilisation 1.0
constexpr uint32_t kSlotOne = 1u << 10;   // per-core snapshot 1.0

// Interactive burst activity floor (~1.69 GHz Oryon Prime OPP 3 / 1.79 GHz Perf OPP 7),
// decaying with halfLife/2 (16 ms) back to 384 MHz idle minimum and strictly subordinate to thermalCapKhz.
constexpr uint32_t kInteractiveFloorKhz = 1689600;
constexpr uint32_t kInteractiveThreshold = 512;
constexpr uint32_t kInteractiveMax = 1024;
constexpr uint32_t kHandoffBoost = 384;
constexpr uint32_t kRapidWakeBoost = 256;

// Per-domain touch/keyboard/trackpad/mouse input boost (SM8750 SCMI OPP 13: 3072 MHz Perf / 3801.6 MHz Prime,
// 200 ms window), strictly subordinate to thermalCapKhz / maxLevel.
constexpr uint32_t kInputBoostFloorPerfKhz = 3072000;
constexpr uint32_t kInputBoostFloorPrimeKhz = 3801600;
constexpr uint32_t kInputBoostDurationMs = 200;

constexpr uint32_t inputBoostTargetKhz(unsigned domain)
{
  return domain ? kInputBoostFloorPrimeKhz : kInputBoostFloorPerfKhz;
}

constexpr uint32_t effectiveTargetKhz(uint32_t thermalCapKhz, uint32_t utilFreqKhz, uint32_t interactiveFloorKhz)
{
  const uint32_t demand = utilFreqKhz > interactiveFloorKhz ? utilFreqKhz : interactiveFloorKhz;
  return (thermalCapKhz && demand > thermalCapKhz) ? thermalCapKhz : demand;
}

// 2^(-k/32), 2^(-k/1024) and 2^(-k/32768) in Q30, k = 0..31.
constexpr uint32_t kHalf32[32] = {
  1073741824, 1050733751, 1028218693, 1006186087, 984625594, 963527098, 942880699, 922676710,
  902905651, 883558244, 864625413, 846098274, 827968132, 810226483, 792865000, 775875538,
  759250125, 742980960, 727060411, 711481005, 696235434, 681316545, 666717336, 652430958,
  638450708, 624770026, 611382493, 598281827, 585461881, 572916640, 560640218, 548626854};
constexpr uint32_t kHalf1024[32] = {
  1073741824, 1073015252, 1072289173, 1071563584, 1070838486, 1070113879, 1069389763, 1068666136,
  1067942999, 1067220351, 1066498193, 1065776523, 1065055341, 1064334647, 1063614442, 1062894723,
  1062175491, 1061456746, 1060738488, 1060020715, 1059303428, 1058586627, 1057870310, 1057154479,
  1056439131, 1055724268, 1055009888, 1054295992, 1053582579, 1052869649, 1052157201, 1051445235};
constexpr uint32_t kHalf32768[32] = {
  1073741824, 1073719111, 1073696399, 1073673687, 1073650976, 1073628265, 1073605554, 1073582844,
  1073560135, 1073537426, 1073514718, 1073492010, 1073469302, 1073446595, 1073423888, 1073401182,
  1073378477, 1073355772, 1073333067, 1073310363, 1073287659, 1073264956, 1073242253, 1073219551,
  1073196849, 1073174148, 1073151447, 1073128747, 1073106047, 1073083348, 1073060649, 1073037950};

// What remains after dt of something that halves every halfLife (same units), in Q30.
inline uint64_t remains(uint64_t dt, uint64_t halfLife)
{
  if (!halfLife) return 0;
  uint64_t halvings = dt / halfLife;
  if (halvings >= kFracBits) return 0;
  uint64_t step = ((dt - halvings * halfLife) * 32768 + halfLife / 2) / halfLife;
  if (step >= 32768) { step = 0; ++halvings; }
  uint64_t f = kHalf32[step >> 10];
  f = (f * kHalf1024[(step >> 5) & 31] + kOneFrac / 2) >> kFracBits;
  f = (f * kHalf32768[step & 31] + kOneFrac / 2) >> kFracBits;
  return f >> halvings;
}

inline uint32_t grow(uint32_t util, uint32_t one, uint64_t f)
{
  return one - uint32_t((uint64_t(one - util) * f + kOneFrac / 2) >> kFracBits);
}
inline uint32_t fade(uint32_t util, uint64_t f)
{
  return uint32_t((uint64_t(util) * f + kOneFrac / 2) >> kFracBits);
}
inline uint32_t moveToward(uint32_t util, uint32_t target, uint64_t f)
{
  const uint64_t num = uint64_t(util) * f + uint64_t(target) * (kOneFrac - f) + kOneFrac / 2;
  return uint32_t(num >> kFracBits);
}

// Hardware rate limit matching Linux drivers/cpufreq/scmi-cpufreq.c + drivers/cpufreq/cpufreq.c
// cpufreq_policy_transition_delay_us(): FC rate_limit if nonzero, else SCMI domain rate_limit_us
// if nonzero, else 1.5x max-OPP transition latency (defaulting to CPUFREQ_DEFAULT_TRANSITION_LATENCY_NS = 1000 us).
constexpr uint32_t kDefaultLatencyUs = 1000;
inline uint32_t rateLimitUs(const scmi::Domain &dom, uint32_t fcRateLimitUs = 0)
{
  if (fcRateLimitUs) return fcRateLimitUs;
  if (dom.rateLimitUs) return dom.rateLimitUs;
  const uint32_t latUs = (dom.count && dom.levels[dom.count - 1].latencyUs)
                             ? dom.levels[dom.count - 1].latencyUs
                             : kDefaultLatencyUs;
  const uint32_t delayUs = latUs + (latUs >> 1);
  return delayUs ? delayUs : kDefaultLatencyUs;
}

// Asymmetric schedutil rate limits (Linux cpufreq_schedutil up/down_rate_limit_us):
// 500 us ramp-up keeps burst/input response immediate while cutting 45 us SCMI doorbell churn;
// 5000 us (5 ms) ramp-down avoids inter-frame dips within an 8.33 ms 120 Hz frame.
constexpr uint32_t kMinUpRateLimitUs = 500;
constexpr uint32_t kDownRateLimitUs = 5000;

inline uint32_t upRateLimitUs(const scmi::Domain &dom, uint32_t fcRateLimitUs = 0)
{
  const uint32_t hw = rateLimitUs(dom, fcRateLimitUs);
  return hw > kMinUpRateLimitUs ? hw : kMinUpRateLimitUs;
}

inline uint32_t downRateLimitUs(const scmi::Domain &dom, uint32_t fcRateLimitUs = 0)
{
  const uint32_t hw = rateLimitUs(dom, fcRateLimitUs);
  return hw > kDownRateLimitUs ? hw : kDownRateLimitUs;
}

constexpr uint32_t kThreadFlagBackground = 1u << 0;

// Kept in the thread's perfcontrol state (<= 64 B); only the core switching the thread touches it.
struct ThreadLoad {
  uint64_t stamp;    // last update; 0 before the first switch seen
  uint32_t util;     // wall-clock PELT, kUtilOne = always running
  uint32_t fiUtil;   // frequency-invariant PELT (kernel/sched/pelt.c), kUtilOne = 100% at max OPP
  uint32_t fiEst;    // UTIL_EST EWMA of fiUtil (kernel/sched/fair.c util_est_update)
  uint32_t flags;    // bit 0: PERFCONTROL_CLASS_UTILITY / PERFCONTROL_CLASS_BACKGROUND
};

// One core. slot/fiSlot = (stamp - base) << 12 | running << 11 | utilisation in kSlotOne units.
struct CoreLoad {
  uint64_t slot;
  uint64_t fiSlot;
  uint64_t burstSlot;      // (stamp - base) << 12 | interactive burst score (0..1024)
  uint64_t rqStamp;        // single-writer (core csw): last runqueue busy update
  uint64_t lastIdleStamp;  // single-writer (core csw): timestamp when core entered idle
  uint32_t rqUtil;         // single-writer (core csw): decaying per-CPU busy wall util (kUtilOne)
  uint32_t rqFiUtil;       // single-writer (core csw): decaying per-CPU busy freq-invariant util (kUtilOne)
  uint32_t peak;           // kSlotOne units
  uint32_t idleCalls;      // incremented when entering idle (sugov_hold_freq)
  bool rqRunning;          // single-writer (core csw): whether a non-idle thread was running
};

constexpr unsigned kTargetPermille = 800, kBoostPermille = 900;

class Tracker {
 public:
  static constexpr unsigned kCores = 64;
  uint64_t halfLife = 0;   // timestamp units
  uint64_t base = 0;       // a timestamp before the first switch
  uint64_t inputBoostUntilAbs = 0;
  CoreLoad cores[kCores]{};

  // A switch on core `cpu` at `now`; nullptr for the idle thread.
  void contextSwitch(unsigned cpu, uint64_t now, ThreadLoad *off, ThreadLoad *on,
                     uint32_t curKhz = 0, uint32_t maxKhz = 0)
  {
    if (cpu >= kCores) return;
    CoreLoad &core = cores[cpu];
    const uint32_t scale =
        (maxKhz && curKhz) ? (curKhz >= maxKhz ? kUtilOne : uint32_t(uint64_t(kUtilOne) * curKhz / maxKhz))
                           : kUtilOne;

    // Update decaying per-CPU runqueue busy utilisation before switching threads so multi-thread
    // handoffs (WindowServer -> Metal -> worker) preserve core busy demand instead of resetting.
    if (core.rqStamp && now > core.rqStamp) {
      const uint64_t rf = remains(now - core.rqStamp, halfLife);
      if (off != nullptr || core.rqRunning) {
        core.rqUtil = grow(core.rqUtil, kUtilOne, rf);
        core.rqFiUtil = moveToward(core.rqFiUtil, scale, rf);
      } else {
        core.rqUtil = fade(core.rqUtil, rf);
        core.rqFiUtil = fade(core.rqFiUtil, rf);
      }
    }
    core.rqStamp = now;
    core.rqRunning = (on != nullptr);
    const uint32_t rqWallSlot = core.rqUtil >> 10;
    const uint32_t rqFiSlot = core.rqFiUtil >> 10;

    uint32_t leftWall = 0, leftFi = 0;
    if (off) {
      if (off->stamp && now > off->stamp) {
        const uint64_t f = remains(now - off->stamp, halfLife);
        off->util = grow(off->util, kUtilOne, f);
        off->fiUtil = moveToward(off->fiUtil, scale, f);
      }
      off->stamp = now;
      if (off->fiUtil >= off->fiEst) {
        off->fiEst = off->fiUtil;
      } else {
        const uint32_t diff = off->fiEst - off->fiUtil;
        if (diff >= kUtilOne / 100) off->fiEst -= diff >> 2;
      }
      leftWall = off->util >> 10;
      leftFi = off->fiUtil >> 10;
      const uint32_t peakWall = leftWall > rqWallSlot ? leftWall : rqWallSlot;
      uint32_t seen = __atomic_load_n(&core.peak, __ATOMIC_RELAXED);
      while (peakWall > seen &&
             !__atomic_compare_exchange_n(&core.peak, &seen, peakWall, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
      }
    }

    const uint64_t since = now > base ? now - base : 0;
    const uint64_t prevBurstSlot = __atomic_load_n(&core.burstSlot, __ATOMIC_RELAXED);
    const uint64_t bStamp = base + (prevBurstSlot >> 12);
    uint32_t burst = uint32_t(prevBurstSlot & 2047u);
    if (!off && on && halfLife && core.lastIdleStamp && now >= core.lastIdleStamp &&
        (now - core.lastIdleStamp) >= (halfLife >> 4)) {
      // Clear stale burst history when waking from >= 2 ms idle so periodic background timers
      // across the 6-core cluster cannot accumulate into a permanent 1.69 GHz cluster floor.
      burst = 0;
    } else if (halfLife && now > bStamp) {
      burst = fade(burst, remains(now - bStamp, halfLife >> 2));
    }
    const bool onBg = on && (on->flags & kThreadFlagBackground) != 0;
    if (!onBg) {
      if (off && on) {
        burst += kHandoffBoost;
      } else if (!off && on && halfLife && core.lastIdleStamp && now >= core.lastIdleStamp &&
                 (now - core.lastIdleStamp) < (halfLife >> 5)) {
        burst += kRapidWakeBoost;
      }
    }
    if (burst > kInteractiveMax) burst = kInteractiveMax;
    __atomic_store_n(&core.burstSlot, (since << 12) | burst, __ATOMIC_RELAXED);

    const uint32_t idleWall = rqWallSlot > leftWall ? rqWallSlot : leftWall;
    const uint32_t idleFi = rqFiSlot > leftFi ? rqFiSlot : leftFi;
    uint64_t slot = since << 12 | idleWall;
    uint64_t fiSlot = since << 12 | idleFi;
    if (on) {
      core.lastIdleStamp = 0;
      if (!on->stamp) {
        // Linux post_init_entity_util_avg (kernel/sched/fair.c): new thread starts at half capacity.
        on->util = onBg ? (kUtilOne / 4) : (kUtilOne / 2);
        on->fiUtil = onBg ? (kUtilOne / 4) : (kUtilOne / 2);
      } else if (now > on->stamp) {
        const uint64_t sleepDelta = now - on->stamp;
        const uint64_t f = remains(sleepDelta, halfLife);
        on->util = fade(on->util, f);
        on->fiUtil = fade(on->fiUtil, f);
        if (onBg && halfLife && sleepDelta >= halfLife && on->fiEst) {
          on->fiEst = fade(on->fiEst, f);
        }
      }
      on->stamp = now;
      const uint32_t activeFi = (!onBg && on->fiEst > on->fiUtil) ? on->fiEst : on->fiUtil;
      uint32_t inWallSlot = on->util >> 10;
      uint32_t inFiSlot = activeFi >> 10;
      if (onBg) {
        constexpr uint32_t kBgCapSlot = kSlotOne / 2;
        if (inWallSlot > kBgCapSlot) inWallSlot = kBgCapSlot;
        if (inFiSlot > kBgCapSlot) inFiSlot = kBgCapSlot;
      }
      const uint32_t effWall = onBg ? inWallSlot : (rqWallSlot > inWallSlot ? rqWallSlot : inWallSlot);
      const uint32_t effFi = onBg ? inFiSlot : (rqFiSlot > inFiSlot ? rqFiSlot : inFiSlot);
      slot = since << 12 | 1u << 11 | effWall;
      fiSlot = since << 12 | 1u << 11 | effFi;
    } else {
      core.lastIdleStamp = now;
      __atomic_fetch_add(&core.idleCalls, 1u, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&core.slot, slot, __ATOMIC_RELAXED);
    __atomic_store_n(&core.fiSlot, fiSlot, __ATOMIC_RELAXED);
  }

  uint32_t idleCount(unsigned cpu) const
  {
    return cpu < kCores ? __atomic_load_n(&cores[cpu].idleCalls, __ATOMIC_RELAXED) : 0;
  }

  // The core's task demand at `now`, kSlotOne units; starts the next peak window.
  uint32_t sample(unsigned cpu, uint64_t now)
  {
    if (cpu >= kCores) return 0;
    CoreLoad &core = cores[cpu];
    const uint64_t slot = __atomic_load_n(&core.slot, __ATOMIC_RELAXED);
    const uint32_t peak = __atomic_exchange_n(&core.peak, 0, __ATOMIC_RELAXED);
    const uint64_t stamp = base + (slot >> 12);
    const uint32_t util = uint32_t(slot & 2047);
    const uint64_t f = now > stamp ? remains(now - stamp, halfLife) : kOneFrac;
    const uint32_t current = (slot >> 11 & 1) ? grow(util, kSlotOne, f) : fade(util, f);
    return current > peak ? current : peak;
  }

  // Non-destructive per-core frequency request at `now` matching schedutil's max(util_avg, util_est)
  // with 25% headroom (get_next_freq) and saturation jump.
  uint32_t liveKhz(unsigned cpu, uint64_t now, uint32_t curKhz, uint32_t maxKhz) const
  {
    if (cpu >= kCores || !maxKhz) return 0;
    const CoreLoad &core = cores[cpu];
    const uint64_t slot = __atomic_load_n(&core.slot, __ATOMIC_RELAXED);
    const uint64_t fiSlot = __atomic_load_n(&core.fiSlot, __ATOMIC_RELAXED);

    const uint64_t wStamp = base + (slot >> 12);
    const uint32_t wUtil0 = uint32_t(slot & 2047);
    const uint64_t wf = now > wStamp ? remains(now - wStamp, halfLife) : kOneFrac;
    const uint32_t wall = (slot >> 11 & 1) ? grow(wUtil0, kSlotOne, wf) : fade(wUtil0, wf);
    if (wall * 1000u >= kBoostPermille * kSlotOne) return maxKhz;

    const uint32_t effCur = curKhz ? curKhz : maxKhz;
    const uint32_t wallKhz = uint32_t(uint64_t(effCur) * wall * 1000u / (uint64_t(kTargetPermille) * kSlotOne));

    const uint64_t fStamp = base + (fiSlot >> 12);
    const uint32_t fUtil0 = uint32_t(fiSlot & 2047);
    const uint64_t ff = now > fStamp ? remains(now - fStamp, halfLife) : kOneFrac;
    uint32_t fi = 0;
    if (fiSlot >> 11 & 1) {
      const uint32_t scaleSlot =
          curKhz ? (curKhz >= maxKhz ? kSlotOne : uint32_t(uint64_t(kSlotOne) * curKhz / maxKhz)) : kSlotOne;
      const uint32_t moved = moveToward(fUtil0, scaleSlot, ff);
      fi = moved > fUtil0 ? moved : fUtil0;
    } else {
      fi = fade(fUtil0, ff);
    }
    const uint32_t fiKhz = uint32_t(uint64_t(maxKhz) * fi * 1000u / (uint64_t(kTargetPermille) * kSlotOne));
    const uint32_t req = wallKhz > fiKhz ? wallKhz : fiKhz;
    return req > maxKhz ? maxKhz : req;
  }

  uint32_t coreInteractiveFloorKhz(unsigned cpu, uint64_t now) const
  {
    if (cpu >= kCores || !halfLife) return 0;
    // Only actively running cores may request the interactive floor; entering idle releases the
    // domain immediately to 384 MHz / 1.018 GHz instead of holding 1.69 GHz across quiet gaps.
    const uint64_t slot = __atomic_load_n(&cores[cpu].slot, __ATOMIC_RELAXED);
    if (!(slot >> 11 & 1)) return 0u;
    const uint64_t bSlot = __atomic_load_n(&cores[cpu].burstSlot, __ATOMIC_RELAXED);
    uint32_t burst = uint32_t(bSlot & 2047u);
    if (!burst) return 0;
    const uint64_t bStamp = base + (bSlot >> 12);
    if (now > bStamp) burst = fade(burst, remains(now - bStamp, halfLife >> 2));
    return burst >= kInteractiveThreshold ? kInteractiveFloorKhz : 0u;
  }

  uint32_t domainInteractiveFloorKhz(uint64_t coreMask, uint64_t now) const
  {
    for (uint64_t m = coreMask; m; m &= m - 1) {
      const unsigned cpu = unsigned(__builtin_ctzll(m));
      if (coreInteractiveFloorKhz(cpu, now)) return kInteractiveFloorKhz;
    }
    return 0u;
  }

  // The input-boost window: noteInputBoost only ever extends it (monotone CAS), the thermal
  // side clears it when boosts stop being allowed.
  void noteInputBoost(uint64_t untilAbs)
  {
    uint64_t prev = __atomic_load_n(&inputBoostUntilAbs, __ATOMIC_RELAXED);
    while (untilAbs > prev &&
           !__atomic_compare_exchange_n(&inputBoostUntilAbs, &prev, untilAbs, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
    }
  }

  void clearInputBoost()
  {
    __atomic_store_n(&inputBoostUntilAbs, 0ULL, __ATOMIC_RELEASE);
  }

  bool inputBoostActive(uint64_t now) const
  {
    const uint64_t until = __atomic_load_n(&inputBoostUntilAbs, __ATOMIC_ACQUIRE);
    return until != 0 && now < until;
  }

  // Max requested frequency across all cores in a shared-clock domain (sugov_next_freq_shared),
  // incorporating the interactive burst floor while staying strictly subordinate to thermalCapKhz.
  // The optional inputFloorKhz raises the floor for the input-boost window only.
  uint32_t domainDemandKhz(uint64_t coreMask, uint64_t now, uint32_t curKhz, uint32_t maxKhz,
                           uint32_t thermalCapKhz = 0,
                           uint32_t interactiveFloorCapKhz = kInteractiveFloorKhz,
                           uint32_t inputFloorKhz = 0) const
  {
    uint32_t peak = 0;
    for (uint64_t m = coreMask; m; m &= m - 1) {
      const unsigned cpu = unsigned(__builtin_ctzll(m));
      const uint32_t req = liveKhz(cpu, now, curKhz, maxKhz);
      if (req > peak) peak = req;
    }
    uint32_t floorKhz =
        (interactiveFloorCapKhz && domainInteractiveFloorKhz(coreMask, now)) ? interactiveFloorCapKhz : 0u;
    if (inputFloorKhz > floorKhz && inputBoostActive(now)) floorKhz = inputFloorKhz;
    const uint32_t cap = thermalCapKhz ? thermalCapKhz : maxKhz;
    return effectiveTargetKhz(cap, peak, floorKhz);
  }

  unsigned domainActiveCount(uint64_t coreMask) const
  {
    unsigned count = 0;
    for (uint64_t m = coreMask; m; m &= m - 1) {
      const unsigned cpu = unsigned(__builtin_ctzll(m));
      if (cpu >= kCores) continue;
      if ((__atomic_load_n(&cores[cpu].slot, __ATOMIC_RELAXED) >> 11) & 1u) ++count;
    }
    return count;
  }
};

// The level for a load (permille of the current level's time); 25% headroom as Linux schedutil,
// a saturated domain goes straight to its fastest level.
inline unsigned loadLevel(const scmi::Domain &dom, unsigned current, unsigned permille)
{
  if (!dom.count) return 0;
  if (permille >= kBoostPermille || current >= dom.count) return dom.count - 1;
  return scmi::slowestAtLeast(dom, uint32_t(uint64_t(dom.levels[current].khz) * permille / kTargetPermille));
}

// r8 (Worker B): the measured busy share of the poll (XNU idle time over the 20 ms tick, per mille of the busiest core) as a
// demand floor, as the Governor.h hispeed rule: >= 90 % busy -> the fastest level, else current x busy / 80 %. -1 adds nothing.
inline uint32_t busyFloorKhz(const scmi::Domain &dom, unsigned current, int busyPermille)
{
  if (busyPermille < 0 || !dom.count) return 0;
  return dom.levels[loadLevel(dom, current, unsigned(busyPermille))].khz;
}

enum class FastRequest { Demand, RiseOnly, SetUnknown, Clamp, IdleDrop };

// Per-domain schedutil state shared between IRQ-disabled csw fast-switch and the 100 ms poll loop.
struct SchedutilDomain {
  uint64_t upRateLimitAbs = 0;
  uint64_t downRateLimitAbs = 0;
  uint64_t lastUpdate = 0;
  uint32_t nextLevel = 0;
  uint32_t maxLevel = 0;   // atomic upper OPP ceiling (thermal / cap* / fixed* / envelope)
  uint32_t minLevel = 0;   // atomic lower OPP floor (boostFloor), strictly subordinate to maxLevel
  uint32_t savedIdle[Tracker::kCores]{};
  uint64_t downHoldAbs = 0;
  uint64_t highSinceAbs = 0;
  uint32_t highFloorLevel = 0;
  uint32_t mtFloorLevel = 0;
  uint32_t mtFloorThermalOk = 1;
  uint32_t interactiveFloorKhz = 0;

  bool shouldUpdate(uint64_t now, bool rising = true) const
  {
    const uint64_t prev = __atomic_load_n(&lastUpdate, __ATOMIC_ACQUIRE);
    const uint64_t limit = rising ? upRateLimitAbs : downRateLimitAbs;
    return !prev || (now >= prev && now - prev >= limit);
  }

  unsigned clampLevel(unsigned target) const
  {
    const uint32_t cap = __atomic_load_n(&maxLevel, __ATOMIC_ACQUIRE);
    const uint32_t floor = __atomic_load_n(&minLevel, __ATOMIC_ACQUIRE);
    const uint32_t effFloor = floor > cap ? cap : floor;
    if (target < effFloor) target = effFloor;
    return target > cap ? cap : target;
  }

  // sugov_hold_freq: maintain current OPP when reducing frequency without an intervening idle.
  bool holdFreq(unsigned cpu, uint32_t idleNow)
  {
    if (cpu >= Tracker::kCores) return false;
    const uint32_t prev = __atomic_exchange_n(&savedIdle[cpu], idleNow, __ATOMIC_RELAXED);
    return idleNow == prev;
  }

  // High-OPP down-hold: keep >= highFloorLevel for downHoldAbs against brief barrier dips.
  bool shouldHoldDown(unsigned current, uint64_t now) const
  {
    const uint64_t hold = __atomic_load_n(&downHoldAbs, __ATOMIC_ACQUIRE);
    const uint32_t floor = __atomic_load_n(&highFloorLevel, __ATOMIC_ACQUIRE);
    if (!hold || !floor || current < floor) return false;
    const uint64_t since = __atomic_load_n(&highSinceAbs, __ATOMIC_ACQUIRE);
    return since && now >= since && (now - since) < hold;
  }

  // Caller holds the domain lock. Measure the firmware interval from the completed
  // register/doorbell write, even when the load sample originated much earlier.
  template <typename Clock>
  int commitFast(const scmi::FastChannel &fc, const scmi::Domain &dom, unsigned target,
                 Clock clock, FastRequest request = FastRequest::Demand)
  {
    target = clampLevel(target);
    const unsigned current = __atomic_load_n(&nextLevel, __ATOMIC_RELAXED);
    const bool rising = target > current;
    const bool useFastLimit = rising || request == FastRequest::IdleDrop;
    if ((request == FastRequest::RiseOnly && !rising) ||
        ((request == FastRequest::Demand || request == FastRequest::IdleDrop) && target == current) ||
        (request != FastRequest::Clamp && !shouldUpdate(clock(), useFastLimit)) ||
        !scmi::fastLevelSet(fc, dom, target)) return -1;
    const uint64_t doneAt = clock();
    __atomic_store_n(&lastUpdate, doneAt, __ATOMIC_RELEASE);
    __atomic_store_n(&nextLevel, uint32_t(target), __ATOMIC_RELEASE);
    const uint32_t hFloor = __atomic_load_n(&highFloorLevel, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&downHoldAbs, __ATOMIC_ACQUIRE) && hFloor && target >= hFloor)
      __atomic_store_n(&highSinceAbs, doneAt, __ATOMIC_RELEASE);
    return int(target);
  }
};

}  // namespace pianothermal::schedutil
