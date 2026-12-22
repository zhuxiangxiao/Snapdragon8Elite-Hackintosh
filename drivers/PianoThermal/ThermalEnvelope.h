// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>
#include "Tsens.h"
#include "Scmi.h"

namespace pianothermal::envelope {

// 4-stage thermal pressure levels matching NSProcessInfoThermalState (0..3):
//   0 Nominal (< 80.0 C): 100% uncapped hardware OPP
//   1 Fair    (>= 80.0 C, release < 77.0 C): 85-88% max OPP
//   2 Serious (>= 88.0 C, release < 85.0 C): 70-75% max OPP
//   3 Critical(>= 95.0 C, release < 91.5 C; hard clamp >= 102.0 C, release < 99.0 C): 35-50% -> min active OPP
// 4-stage closed-loop CPU thermal envelope (80 / 88 / 95 / 102 C junction limits):
constexpr int cpuFairEnter = 800, cpuFairRelease = 770;
constexpr int cpuSeriousEnter = 880, cpuSeriousRelease = 850;
constexpr int cpuCriticalEnter = 950, cpuCriticalRelease = 915;
constexpr int cpuClampEnter = 1020, cpuClampRelease = 990;
constexpr int gpuTrip = 1120, gpuHyst = 70;
constexpr unsigned kGpuPassiveSensors = 8;
constexpr int xoPassive = 88000, xoUpper = 90000, xoClear = 80000;
constexpr unsigned xoGpuKhz = 734000, lowestGpuKhz = 160000;

enum class Stage : uint8_t {
    Nominal = 0,
    Fair = 1,
    Serious = 2,
    Critical = 3,
};

struct EnvelopeConfig {
    int fairEnter = cpuFairEnter;
    int fairRelease = cpuFairRelease;
    int seriousEnter = cpuSeriousEnter;
    int seriousRelease = cpuSeriousRelease;
    int criticalEnter = cpuCriticalEnter;
    int criticalRelease = cpuCriticalRelease;
    int clampEnter = cpuClampEnter;
    int clampRelease = cpuClampRelease;
    // Require > 3.0 C cooling within an active stage before relaxing the proportional ceiling upward,
    // preventing OPP chatter under +/- 1.5 C (3.0 C peak-to-peak) sensor ripple.
    int relaxDeadbandDeciC = 31;
    // Asymmetric cooling filter divisor (100 ms ticks): heating tracks raw TSENS immediately (0 lag);
    // cooling decays controlDeciC by ceil((controlDeciC - tempDeciC) / coolDecayDiv) per tick (~1.0 s tau).
    uint32_t coolDecayDiv = 4;
    // Minimum 100 ms ticks to hold after any downward ceiling clamp before relaxing upward (200 ms).
    uint32_t releaseHoldTicks = 2;
    // Maximum upward ceiling relaxation per 100 ms tick (100 permille/tick = 100%/s ramp), recovering
    // rapidly after bursts while preventing chatter and keeping downward clamps instant.
    uint32_t maxUpSlewPermille = 100;
    uint32_t fairHiPermille = 980;
    uint32_t fairLoPermille = 950;
    uint32_t seriousHiPermille = 880;
    uint32_t seriousLoPermille = 780;
    uint32_t criticalHiPermille = 650;
    uint32_t criticalLoPermille = 450;
};

constexpr uint32_t lerpDownPermille(int tempDeciC, int tStart, int tEnd, uint32_t hiPermille, uint32_t loPermille)
{
    if (tempDeciC <= tStart)
        return hiPermille;
    if (tempDeciC >= tEnd || tEnd <= tStart)
        return loPermille;
    const uint64_t span = static_cast<uint64_t>(tEnd - tStart);
    const uint64_t pos = static_cast<uint64_t>(tempDeciC - tStart);
    return hiPermille - static_cast<uint32_t>((static_cast<uint64_t>(hiPermille - loPermille) * pos) / span);
}

constexpr uint32_t rawStagePermille(Stage stage, bool hardClamp, int tempDeciC, const EnvelopeConfig &cfg)
{
    switch (stage) {
    case Stage::Nominal:
        return 1000u;
    case Stage::Fair:
        return lerpDownPermille(tempDeciC, cfg.fairEnter, cfg.seriousEnter, cfg.fairHiPermille, cfg.fairLoPermille);
    case Stage::Serious:
        return lerpDownPermille(tempDeciC, cfg.seriousEnter, cfg.criticalEnter,
                                cfg.seriousHiPermille, cfg.seriousLoPermille);
    case Stage::Critical:
        if (hardClamp)
            return 0u;
        return lerpDownPermille(tempDeciC, cfg.criticalEnter, cfg.clampEnter,
                                cfg.criticalHiPermille, cfg.criticalLoPermille);
    }
    return 1000u;
}

constexpr uint32_t stageLoPermille(Stage stage, bool hardClamp, const EnvelopeConfig &cfg)
{
    switch (stage) {
    case Stage::Nominal:
        return 1000u;
    case Stage::Fair:
        return cfg.fairLoPermille;
    case Stage::Serious:
        return cfg.seriousLoPermille;
    case Stage::Critical:
        return hardClamp ? 0u : cfg.criticalLoPermille;
    }
    return 1000u;
}

constexpr bool belowStageRelease(Stage stage, int controlDeciC, const EnvelopeConfig &cfg)
{
    switch (stage) {
    case Stage::Nominal:
        return true;
    case Stage::Fair:
        return controlDeciC < cfg.fairRelease;
    case Stage::Serious:
        return controlDeciC < cfg.seriousRelease;
    case Stage::Critical:
        return controlDeciC < cfg.criticalRelease;
    }
    return false;
}

struct DomainEnvelope {
    Stage stage = Stage::Nominal;
    bool hardClamp = false;
    bool initialized = false;
    uint32_t ceilingPermille = 1000u;
    uint32_t holdTicks = 0u;
    int controlDeciC = 0;
    int anchorDeciC = 0;
    int lastTempDeciC = 0;

    constexpr void reset()
    {
        *this = DomainEnvelope{};
    }

    constexpr void update(int tempDeciC, const EnvelopeConfig &cfg = {}, bool allowRelax = true)
    {
        lastTempDeciC = tempDeciC;
        if (!initialized) {
            initialized = true;
            controlDeciC = tempDeciC;
            if (controlDeciC >= cfg.criticalEnter)
                stage = Stage::Critical;
            else if (controlDeciC >= cfg.seriousEnter)
                stage = Stage::Serious;
            else if (controlDeciC >= cfg.fairEnter)
                stage = Stage::Fair;
            else
                stage = Stage::Nominal;
            hardClamp = (controlDeciC >= cfg.clampEnter);
            ceilingPermille = rawStagePermille(stage, hardClamp, controlDeciC, cfg);
            anchorDeciC = controlDeciC;
            holdTicks = (stage > Stage::Nominal) ? cfg.releaseHoldTicks : 0u;
            return;
        }

        // Instant attack on heating; damped exponential decay on cooling (~1.0 s tau at 100 ms ticks).
        if (tempDeciC >= controlDeciC || cfg.coolDecayDiv <= 1u) {
            controlDeciC = tempDeciC;
        } else {
            const int delta = controlDeciC - tempDeciC;
            const int step = (delta + static_cast<int>(cfg.coolDecayDiv) - 1) / static_cast<int>(cfg.coolDecayDiv);
            controlDeciC -= (step > 0 ? step : 1);
        }

        Stage next = stage;
        if (controlDeciC >= cfg.criticalEnter)
            next = Stage::Critical;
        else if (controlDeciC >= cfg.seriousEnter && next < Stage::Serious)
            next = Stage::Serious;
        else if (controlDeciC >= cfg.fairEnter && next < Stage::Fair)
            next = Stage::Fair;

        bool nextClamp = hardClamp;
        if (controlDeciC >= cfg.clampEnter)
            nextClamp = true;

        const bool escalated = (next > stage) || (nextClamp && !hardClamp);
        const uint32_t curRaw = rawStagePermille(next, nextClamp, controlDeciC, cfg);

        // Immediate downward clamp: zero latency and zero downward slew restriction.
        if (escalated || curRaw < ceilingPermille) {
            stage = next;
            hardClamp = nextClamp;
            if (allowRelax || curRaw < ceilingPermille) ceilingPermille = curRaw;
            anchorDeciC = controlDeciC;
            holdTicks = cfg.releaseHoldTicks;
            return;
        }
        if (!allowRelax) return;
        if (curRaw == ceilingPermille && !hardClamp && !belowStageRelease(stage, controlDeciC, cfg)) {
            if (controlDeciC > anchorDeciC)
                anchorDeciC = controlDeciC;
            return;
        }

        // Hold protective ceiling after any downward clamp before relaxing upward.
        if (holdTicks > 0u) {
            --holdTicks;
            return;
        }

        uint32_t slewBudget = cfg.maxUpSlewPermille ? cfg.maxUpSlewPermille : 1000u;

        if (hardClamp && controlDeciC < cfg.clampRelease) {
            hardClamp = false;
            if (ceilingPermille < cfg.criticalLoPermille) {
                const uint32_t jump = cfg.criticalLoPermille - ceilingPermille;
                ceilingPermille = cfg.criticalLoPermille;
                slewBudget = (slewBudget > jump) ? (slewBudget - jump) : 0u;
            }
        }
        if (hardClamp)
            return;

        const uint32_t stageRaw = rawStagePermille(stage, false, controlDeciC, cfg);
        const bool canRelaxInStage =
            (anchorDeciC - controlDeciC) >= cfg.relaxDeadbandDeciC ||
            belowStageRelease(stage, controlDeciC, cfg) ||
            ceilingPermille < stageLoPermille(stage, false, cfg);
        if (canRelaxInStage && stageRaw > ceilingPermille && slewBudget > 0u) {
            const uint32_t gap = stageRaw - ceilingPermille;
            const uint32_t step = gap < slewBudget ? gap : slewBudget;
            ceilingPermille += step;
            slewBudget -= step;
            if (ceilingPermille >= stageRaw && !belowStageRelease(stage, controlDeciC, cfg))
                anchorDeciC = controlDeciC;
        } else if (!canRelaxInStage && controlDeciC > anchorDeciC) {
            anchorDeciC = controlDeciC;
        }

        // Single-stage step-down once controlDeciC crosses release AND ceiling reached current stage top.
        Stage down = stage;
        if (stage == Stage::Critical && controlDeciC < cfg.criticalRelease &&
            ceilingPermille >= cfg.criticalHiPermille) {
            down = Stage::Serious;
        } else if (stage == Stage::Serious && controlDeciC < cfg.seriousRelease &&
                   ceilingPermille >= cfg.seriousHiPermille) {
            down = Stage::Fair;
        } else if (stage == Stage::Fair && controlDeciC < cfg.fairRelease &&
                   ceilingPermille >= cfg.fairHiPermille) {
            down = Stage::Nominal;
        }

        if (down != stage) {
            stage = down;
            const uint32_t downRaw = rawStagePermille(stage, false, controlDeciC, cfg);
            if (downRaw > ceilingPermille && slewBudget > 0u) {
                const uint32_t gap = downRaw - ceilingPermille;
                const uint32_t step = gap < slewBudget ? gap : slewBudget;
                ceilingPermille += step;
            }
            if (ceilingPermille >= downRaw)
                anchorDeciC = controlDeciC;
        }
    }

    constexpr uint32_t ceilingKhz(uint32_t minKhz, uint32_t maxKhz) const
    {
        if (ceilingPermille >= 1000u)
            return maxKhz;
        if (hardClamp || ceilingPermille == 0u)
            return minKhz;
        const uint32_t scaled = static_cast<uint32_t>((static_cast<uint64_t>(maxKhz) * ceilingPermille) / 1000u);
        return scaled < minKhz ? minKhz : scaled;
    }

    unsigned ceilingLevel(const scmi::Domain &dom) const
    {
        if (!dom.count)
            return 0u;
        if (ceilingPermille >= 1000u)
            return dom.count - 1u;
        if (hardClamp || ceilingPermille == 0u)
            return 0u;
        const uint32_t capKhz = ceilingKhz(dom.levels[0].khz, dom.levels[dom.count - 1u].khz);
        return scmi::fastestAtMost(dom, capKhz);
    }
};

// sm8750.dtsi gpuss0..7 on TSENS2: passive at 105 C with 5 C hysteresis.
// The GPUSS cooling maps target only the GPU. Earlier mitigation uses the board envelope.
constexpr EnvelopeConfig gpuConfig()
{
    EnvelopeConfig cfg{};
    cfg.fairEnter = 950;
    cfg.fairRelease = 900;
    cfg.seriousEnter = 1000;
    cfg.seriousRelease = 950;
    cfg.criticalEnter = 1050;
    cfg.criticalRelease = 1000;
    cfg.clampEnter = gpuTrip;               // 1120 (112.0 C)
    cfg.clampRelease = gpuTrip - gpuHyst;   // 1050 (105.0 C)
    cfg.fairHiPermille = 920;
    cfg.fairLoPermille = 880;
    cfg.seriousHiPermille = 820;
    cfg.seriousLoPermille = 750;
    cfg.criticalHiPermille = 600;
    cfg.criticalLoPermille = 450;
    return cfg;
}

struct GpuScan {
    int peak = -2049;  // Below the signed 12-bit TSENS range.
    unsigned confirmed = 0;

    void sample(int temp, bool valid)
    {
        if (temp > peak) peak = temp;
        // A repeated reading with VALID clear can tighten protection. It cannot
        // prove cooling. Treat the saturated negative endpoint the same way.
        if (valid && temp != -2048) ++confirmed;
    }
};

struct GpuEnvelope {
    DomainEnvelope domain{};
    bool passiveTrip = false;

    void update(const GpuScan &scan)
    {
        const bool complete = scan.confirmed == kGpuPassiveSensors;
        if (scan.peak >= gpuTrip) passiveTrip = true;
        else if (complete && scan.peak < gpuConfig().clampRelease) passiveTrip = false;

        int peak = scan.peak;
        if (!scan.confirmed || (!domain.initialized && !complete)) {
            if (peak < gpuTrip) peak = gpuTrip;
        }
        // A missing probe might have supplied the previous hottest reading.
        if (complete || !domain.initialized || peak > domain.controlDeciC)
            domain.update(peak, gpuConfig(), complete);
    }

    unsigned ceilingKhz(unsigned maxMhz, unsigned xoStage) const
    {
        unsigned cap = domain.ceilingPermille < 1000u
                     ? domain.ceilingKhz(lowestGpuKhz, maxMhz * 1000u) : 0u;
        if (xoStage && (!cap || cap > xoGpuKhz)) cap = xoGpuKhz;
        return cap;
    }

    unsigned cpuCeiling(unsigned cpuPermille) const
    {
        // Board policy shares the 95 C Critical entry and the 70% Serious lower bound with both CPU clusters.
        const unsigned shared = gpuConfig().seriousLoPermille;
        return domain.stage == Stage::Critical && shared < cpuPermille ? shared : cpuPermille;
    }

    Stage pressure() const { return domain.stage == Stage::Critical ? Stage::Serious : domain.stage; }
};

struct GpuVote {
    unsigned acceptedKhz = 0;  // Last accepted thermal slot request, before OPP rounding.

    template <typename Vote, typename ParkIfAbove>
    void update(unsigned cap, unsigned required, Vote vote, ParkIfAbove parkIfAbove)
    {
        if (cap == acceptedKhz) return;
        if (vote(cap)) acceptedKhz = cap;
        else if (required) parkIfAbove(required);
        // Leave failed votes pending on the existing poll. A pre-registration
        // park can be a no-op; a live DCVS park lasts for the boot.
    }
};

// When either CPU cluster enters Stage 3 Critical (>= 95.0 C), share its protective permille ceiling across
// both Oryon domains so sustained 8-core die power converges below 100 C instead of cross-heating.
constexpr uint32_t packageCoupledPermille(const DomainEnvelope &own, const DomainEnvelope &peer)
{
    if (peer.stage == Stage::Critical && peer.ceilingPermille < own.ceilingPermille)
        return peer.ceilingPermille;
    return own.ceilingPermille;
}

inline unsigned ceilingLevelForPermille(const scmi::Domain &dom, uint32_t permille, unsigned xoStage = 0)
{
    if (!dom.count)
        return 0u;
    unsigned level = dom.count - 1u;
    if (permille == 0u) {
        level = 0u;
    } else if (permille < 1000u) {
        const uint32_t minKhz = dom.levels[0].khz;
        const uint32_t maxKhz = dom.levels[dom.count - 1u].khz;
        uint32_t capKhz = static_cast<uint32_t>((static_cast<uint64_t>(maxKhz) * permille) / 1000u);
        if (capKhz < minKhz)
            capKhz = minKhz;
        level = scmi::fastestAtMost(dom, capKhz);
    }
    if (xoStage >= 2u)
        level = 0u;
    else if (xoStage == 1u && level > 0u && permille >= 1000u)
        --level;
    return level;
}

constexpr Stage combineSystemStage(Stage cpu0, Stage cpu1, Stage gpu, unsigned xoStage)
{
    Stage s = cpu0 > cpu1 ? cpu0 : cpu1;
    if (gpu > s) s = gpu;
    if (xoStage >= 2u && s < Stage::Serious)
        s = Stage::Serious;
    else if (xoStage == 1u && s < Stage::Fair)
        s = Stage::Fair;
    return s;
}

// XNU iokit/IOKit/pwr_mgt/IOPM.h & iokit/Kernel/IOPMrootDomain.cpp:8827-8830:
// Levels >= 100 (Warning/Trap) set IOPMrootDomain::thermalWarningState = 1, causing
// checkSystemCanSustainFullWake() to refuse display wake and force idle sleep.
// Keep IOPM thermal levels strictly in the non-sleep-trapping tiers (< 100):
//   Nominal        -> kIOPMThermalLevelNormal   (0)
//   Fair / Serious -> kIOPMThermalLevelDanger   (5; differentiated via CPU_Speed_Limit)
//   Critical       -> kIOPMThermalLevelCritical (10)
constexpr uint32_t iopmThermalWarningLevel(Stage s)
{
    switch (s) {
    case Stage::Nominal:
        return 0u;
    case Stage::Fair:
    case Stage::Serious:
        return 5u;
    case Stage::Critical:
        return 10u;
    }
    return 0u;
}

constexpr uint32_t cpuSpeedLimitPercent(uint32_t effectivePermille, uint32_t minKhz = 0, uint32_t maxKhz = 0)
{
    if (effectivePermille >= 1000u)
        return 100u;
    uint32_t floorPct = 15u;
    if (minKhz && maxKhz && minKhz <= maxKhz) {
        floorPct = static_cast<uint32_t>((static_cast<uint64_t>(minKhz) * 100ULL + maxKhz / 2ULL) / maxKhz);
        if (floorPct < 1u)
            floorPct = 1u;
    }
    if (effectivePermille == 0u)
        return floorPct;
    const uint32_t pct = (effectivePermille + 5u) / 10u;
    return pct < floorPct ? floorPct : (pct > 100u ? 100u : pct);
}

}  // namespace pianothermal::envelope
