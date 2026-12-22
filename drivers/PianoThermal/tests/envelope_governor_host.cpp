// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Schedutil.h"
#include "ThermalEnvelope.h"

#include <chrono>
#include <cmath>
#include <initializer_list>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <mutex>

#define CHECK(cond)                                                                                    \
    do {                                                                                               \
        if (!(cond)) {                                                                                 \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            std::abort();                                                                              \
        }                                                                                              \
    } while (0)

namespace {

using namespace pianothermal;
using namespace pianothermal::envelope;

constexpr uint32_t kPerfOpps[16] = {
    384000,  556800,  748800,  960000,  1152000, 1363200, 1555200, 1785600,
    1996800, 2227200, 2400000, 2745600, 2918400, 3072000, 3321600, 3532800,
};
constexpr uint32_t kPrimeOpps[16] = {
    1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600,
    2745600, 2841600, 3072000, 3321600, 3532800, 3801600, 4089600, 4320000,
};

scmi::Domain makeDomain(const uint32_t (&table)[16])
{
    scmi::Domain d{};
    d.count = 16;
    d.canSet = true;
    for (unsigned i = 0; i < 16; ++i) {
        d.levels[i].khz = table[i];
        d.levels[i].key = i;
        d.levels[i].latencyUs = 30;
    }
    return d;
}

void testUncappedBelow80C()
{
    const scmi::Domain perf = makeDomain(kPerfOpps);
    const scmi::Domain prime = makeDomain(kPrimeOpps);
    DomainEnvelope env;

    for (int t = -200; t < cpuFairEnter; t += 5) {
        env.update(t);
        CHECK(env.stage == Stage::Nominal);
        CHECK(!env.hardClamp);
        CHECK(env.ceilingPermille == 1000u);
        CHECK(env.ceilingLevel(perf) == 15u);
        CHECK(env.ceilingLevel(prime) == 15u);
        CHECK(perf.levels[env.ceilingLevel(perf)].khz == 3532800u);
        CHECK(prime.levels[env.ceilingLevel(prime)].khz == 4320000u);
        CHECK(iopmThermalWarningLevel(env.stage) == 0u);
        CHECK(cpuSpeedLimitPercent(env.ceilingPermille, prime.levels[0].khz, prime.levels[15].khz) == 100u);
    }
}

void testProportionalMonotonicityAndHysteresis()
{
    const scmi::Domain perf = makeDomain(kPerfOpps);
    const scmi::Domain prime = makeDomain(kPrimeOpps);
    DomainEnvelope env;

    uint32_t prevPermille = 1000u;
    unsigned prevPrimeLevel = 15u;
    Stage prevStage = Stage::Nominal;

    EnvelopeConfig staticCfg{};
    staticCfg.coolDecayDiv = 1;
    staticCfg.releaseHoldTicks = 0;
    staticCfg.maxUpSlewPermille = 1000;

    // Heating sweep from 25.0 C to 118.0 C: monotonic non-increasing ceiling, exact 4-stage thresholds.
    for (int t = 250; t <= 1180; t += 5) {
        env.update(t);
        const unsigned primeLevel = env.ceilingLevel(prime);
        CHECK(static_cast<uint8_t>(env.stage) >= static_cast<uint8_t>(prevStage));
        CHECK(env.ceilingPermille <= prevPermille);
        CHECK(primeLevel <= prevPrimeLevel);

        if (t < cpuFairEnter) {
            CHECK(env.stage == Stage::Nominal && env.ceilingPermille == 1000u);
        } else if (t < cpuSeriousEnter) {
            CHECK(env.stage == Stage::Fair);
            CHECK(env.ceilingPermille >= 950u && env.ceilingPermille <= 980u);
            // Steps down smoothly on Prime (4089.6 - 4204.8 MHz).
            CHECK(prime.levels[primeLevel].khz <= 4204800u && prime.levels[primeLevel].khz >= 4089600u);
        } else if (t < cpuCriticalEnter) {
            CHECK(env.stage == Stage::Serious);
            CHECK(env.ceilingPermille >= 780u && env.ceilingPermille <= 880u);
            CHECK(prime.levels[primeLevel].khz <= 3801600u && prime.levels[primeLevel].khz >= 3321600u);
        } else if (t < cpuClampEnter) {
            CHECK(env.stage == Stage::Critical && !env.hardClamp);
            CHECK(env.ceilingPermille >= 450u && env.ceilingPermille <= 650u);
        } else {
            CHECK(env.stage == Stage::Critical && env.hardClamp);
            CHECK(env.ceilingPermille == 0u);
            CHECK(primeLevel == 0u && env.ceilingLevel(perf) == 0u);
        }

        prevStage = env.stage;
        prevPermille = env.ceilingPermille;
        prevPrimeLevel = primeLevel;
    }

    // Static cooling sweep: verify hysteresis bands at 102->99 C, 95->91.5 C, 88->85 C, and 80->77 C.
    env.update(995, staticCfg);
    CHECK(env.stage == Stage::Critical && env.hardClamp && env.ceilingPermille == 0u);
    env.update(989, staticCfg);
    CHECK(env.stage == Stage::Critical && !env.hardClamp && env.ceilingPermille > 0u);

    env.update(920, staticCfg);
    CHECK(env.stage == Stage::Critical);
    env.update(914, staticCfg);
    CHECK(env.stage == Stage::Serious);

    env.update(855, staticCfg);
    CHECK(env.stage == Stage::Serious);
    env.update(849, staticCfg);
    CHECK(env.stage == Stage::Fair);

    env.update(775, staticCfg);
    CHECK(env.stage == Stage::Fair);
    env.update(769, staticCfg);
    CHECK(env.stage == Stage::Nominal && env.ceilingPermille == 1000u && env.ceilingLevel(prime) == 15u);

    // Anti-chatter test: +/- 1.5 C (+/- 15 dC) ripple around EVERY center temperature 75.0..108.0 C
    // must settle in 1 cycle and produce ZERO stage or OPP oscillation over 40 cycles.
    for (int center = 750; center <= 1080; center += 5) {
        for (int damped = 0; damped < 2; ++damped) {
            const EnvelopeConfig &cfg = damped ? EnvelopeConfig{} : staticCfg;
            DomainEnvelope rippleEnv;
            rippleEnv.update(center - 15, cfg);
            rippleEnv.update(center + 15, cfg);
            rippleEnv.update(center - 15, cfg);
            const Stage settledStage = rippleEnv.stage;
            const uint32_t settledPermille = rippleEnv.ceilingPermille;
            const unsigned settledLevel = rippleEnv.ceilingLevel(prime);

            for (int cycle = 0; cycle < 40; ++cycle) {
                rippleEnv.update(center + 15, cfg);
                CHECK(rippleEnv.stage == settledStage);
                CHECK(rippleEnv.ceilingPermille == settledPermille);
                CHECK(rippleEnv.ceilingLevel(prime) == settledLevel);

                rippleEnv.update(center - 15, cfg);
                CHECK(rippleEnv.stage == settledStage);
                CHECK(rippleEnv.ceilingPermille == settledPermille);
                CHECK(rippleEnv.ceilingLevel(prime) == settledLevel);
            }
        }
    }
}

void testDynamicSiliconHotspotDampingAndRecovery()
{
    const scmi::Domain prime = makeDomain(kPrimeOpps);
    DomainEnvelope env;

    // Calibrated from hardware telemetry on SM8750 Oryon under 8-thread compute load:
    //   100% OPP (4.32 GHz) -> ~103.5 C within one 100 ms tick;
    //   24-36% OPP (1.02-1.55 GHz) -> ~72.9 C within one 100 ms tick;
    //   83% OPP (~3.55 GHz) -> ~91.2 C steady state (< 95.0 C Critical).
    auto junctionTempDeciC = [&](uint32_t permille) -> int {
        const double eff = (permille == 0u) ? 0.236 : (static_cast<double>(permille) / 1000.0);
        return 680 + static_cast<int>(std::lround(355.0 * std::pow(eff, 2.25)));
    };

    Stage prevStage = env.stage;
    unsigned transitions = 0;
    for (unsigned tick = 0; tick < 200; ++tick) {
        const int tj = junctionTempDeciC(env.ceilingPermille);
        env.update(tj);
        if (env.stage != prevStage) {
            // Must never bang-bang jump directly from Stage 3 Critical to Stage 0 Nominal!
            CHECK(!(prevStage == Stage::Critical && env.stage == Stage::Nominal));
            ++transitions;
            prevStage = env.stage;
        }
        if (tick == 0) {
            // Instant 1-tick protective clamp when bursting past 115 C at 4.32 GHz.
            CHECK(env.stage == Stage::Critical && env.hardClamp && env.ceilingPermille == 0u);
        }
        if (tick >= 30) {
            // Settled steady-state equilibrium: Stage 2 Serious (~78-88% OPP, < 110.0 C), zero oscillation!
            CHECK(env.stage == Stage::Serious);
            CHECK(env.ceilingPermille >= 780u && env.ceilingPermille <= 880u);
            CHECK(tj < cpuCriticalEnter);
        }
    }
    // Settles into steady-state equilibrium with <= 5 total damped transitions and zero steady-state chatter.
    CHECK(transitions >= 2u && transitions <= 5u);

    // Post-load cooldown to 45.0 C idle: monotonic single-stage step-down 2 -> 1 -> 0 back to 100% OPP.
    unsigned recoverTicks = 0;
    while (env.stage != Stage::Nominal || env.ceilingPermille < 1000u) {
        const Stage before = env.stage;
        env.update(450);
        CHECK(static_cast<int>(before) - static_cast<int>(env.stage) <= 1);
        CHECK(static_cast<int>(env.stage) <= static_cast<int>(before));
        ++recoverTicks;
        CHECK(recoverTicks <= 30u);
    }
    CHECK(env.stage == Stage::Nominal && env.ceilingPermille == 1000u && env.ceilingLevel(prime) == 15u);
}

void testSystemStageAndIopmBridgeMappings()
{
    CHECK(combineSystemStage(Stage::Nominal, Stage::Nominal, Stage::Nominal, 0) == Stage::Nominal);
    CHECK(combineSystemStage(Stage::Fair, Stage::Nominal, Stage::Nominal, 0) == Stage::Fair);
    CHECK(combineSystemStage(Stage::Nominal, Stage::Serious, Stage::Nominal, 0) == Stage::Serious);
    CHECK(combineSystemStage(Stage::Critical, Stage::Fair, Stage::Nominal, 0) == Stage::Critical);
    CHECK(combineSystemStage(Stage::Nominal, Stage::Nominal, Stage::Serious, 0) == Stage::Serious);
    CHECK(combineSystemStage(Stage::Nominal, Stage::Nominal, Stage::Nominal, 1) == Stage::Fair);
    CHECK(combineSystemStage(Stage::Nominal, Stage::Nominal, Stage::Nominal, 2) == Stage::Serious);
    CHECK(combineSystemStage(Stage::Critical, Stage::Nominal, Stage::Serious, 2) == Stage::Critical);

    CHECK(iopmThermalWarningLevel(Stage::Nominal) == 0u);
    CHECK(iopmThermalWarningLevel(Stage::Fair) == 5u);
    CHECK(iopmThermalWarningLevel(Stage::Serious) == 5u);
    CHECK(iopmThermalWarningLevel(Stage::Critical) == 10u);
    const Stage allStages[] = {Stage::Nominal, Stage::Fair, Stage::Serious, Stage::Critical};
    for (Stage s : allStages) {
        CHECK(iopmThermalWarningLevel(s) < 100u);
    }

    // Cross-cluster Stage 3 package coupling clamps peer cluster when either CPU cluster reaches Critical.
    DomainEnvelope c0, c1;
    c0.update(820);    // Stage 1 Fair (~972 permille)
    c1.update(960);    // Stage 3 Critical (< 650 permille)
    CHECK(c0.stage == Stage::Fair && c1.stage == Stage::Critical);
    CHECK(packageCoupledPermille(c0, c1) == c1.ceilingPermille);
    CHECK(packageCoupledPermille(c1, c0) == c1.ceilingPermille);

    CHECK(cpuSpeedLimitPercent(1000u, 1017600u, 4320000u) == 100u);
    CHECK(cpuSpeedLimitPercent(900u, 1017600u, 4320000u) == 90u);
    CHECK(cpuSpeedLimitPercent(780u, 1017600u, 4320000u) == 78u);
    CHECK(cpuSpeedLimitPercent(550u, 1017600u, 4320000u) == 55u);
    CHECK(cpuSpeedLimitPercent(0u, 1017600u, 4320000u) == 24u);
}

GpuScan scanGpu(int hot, bool valid = true)
{
    GpuScan scan;
    for (unsigned s = 1; s <= kGpuPassiveSensors; ++s)
        scan.sample(s == 1 ? hot : 250, s != 1 || valid);
    return scan;
}

void testGpuPowerBudget()
{
    GpuEnvelope gpu;
    const unsigned top = 1100;  // Sample selected bin, in MHz.
    unsigned previous = top * 1000;
    for (int t = 250; t <= gpuTrip; ++t) {
        gpu.update(scanGpu(t));
        const unsigned cap = gpu.ceilingKhz(top, 0);
        CHECK((t < 950) == (cap == 0));
        CHECK(cap <= previous);
        if (cap) previous = cap;
        if (t == 950) CHECK(cap == 1012000);
        if (t == 1000) CHECK(cap == 902000);
        if (t == 1050) CHECK(cap == 660000);
        if (t == 1119) CHECK(cap > lowestGpuKhz);
        CHECK(gpu.cpuCeiling(1000) == (t >= 1050 ? 750u : 1000u));
    }
    CHECK(gpu.passiveTrip && gpu.ceilingKhz(top, 0) == 160000);
    CHECK(gpu.ceilingKhz(0, 1) == 160000 && gpu.pressure() == Stage::Serious);
    for (const auto &cluster : {makeDomain(kPerfOpps), makeDomain(kPrimeOpps)}) {
        DomainEnvelope own, peer;
        own.update(700);
        peer.update(700);
        const unsigned coupled = gpu.cpuCeiling(packageCoupledPermille(own, peer));
        CHECK(cluster.levels[ceilingLevelForPermille(cluster, coupled)].khz <=
              cluster.levels[cluster.count - 1].khz * 3u / 4u);
        CHECK(ceilingLevelForPermille(cluster, coupled, 2) == 0);
        own.update(950);
        CHECK(gpu.cpuCeiling(packageCoupledPermille(own, peer)) == own.ceilingPermille);
        CHECK(gpu.cpuCeiling(packageCoupledPermille(peer, own)) == own.ceilingPermille);
        own.update(1020);
        CHECK(gpu.cpuCeiling(packageCoupledPermille(peer, own)) == 0);
    }

    for (int i = 0; i < 100; ++i) gpu.update(scanGpu(1050));
    CHECK(gpu.passiveTrip && gpu.ceilingKhz(top, 0) == 160000);
    for (int i = 0; i < 100; ++i) gpu.update(scanGpu(1049));
    CHECK(!gpu.passiveTrip && !gpu.domain.hardClamp && gpu.ceilingKhz(top, 0) > 160000);
    for (const auto boundary : {1000, 950, 900}) {
        const auto held = gpu.domain.stage;
        for (int i = 0; i < 100; ++i) gpu.update(scanGpu(boundary));
        CHECK(gpu.domain.stage == held);
        for (int i = 0; i < 100; ++i) gpu.update(scanGpu(boundary - 1));
        CHECK(unsigned(gpu.domain.stage) + 1 == unsigned(held));
    }
    CHECK(gpu.cpuCeiling(1000) == 1000 && gpu.ceilingKhz(top, 0) == 0);
    CHECK(gpu.ceilingKhz(top, 1) == xoGpuKhz);
    gpu.update(scanGpu(1010));
    CHECK(gpu.ceilingKhz(top, 1) == xoGpuKhz);
    CHECK(gpu.ceilingKhz(900, 1) == 725400);
}

void testGpuUnconfirmedSamples()
{
    GpuEnvelope held;
    held.update(scanGpu(1120));
    for (unsigned i = 0; i < gpuConfig().releaseHoldTicks; ++i) held.update(scanGpu(250));
    CHECK(held.domain.hardClamp && !held.domain.holdTicks);
    for (int t = 900; t <= 1040; ++t) {
        held.update(scanGpu(t, false));
        CHECK(held.domain.hardClamp && held.ceilingKhz(1100, 0) == 160000);
    }

    GpuEnvelope gpu;
    gpu.update({});
    CHECK(gpu.ceilingKhz(0, 0) == 160000 && !gpu.passiveTrip);
    gpu.update(scanGpu(1120, false));  // Stable hot reading with VALID clear.
    CHECK(gpu.passiveTrip);
    for (int i = 0; i < 100; ++i) {
        gpu.update(scanGpu(250, false));
        gpu.update(scanGpu(-2048));  // Saturated negative reading on the missing hotspot.
        CHECK(gpu.passiveTrip && gpu.ceilingKhz(1100, 0) == 160000);
    }
    for (int i = 0; i < 150; ++i) gpu.update(scanGpu(250));
    CHECK(!gpu.passiveTrip && gpu.ceilingKhz(1100, 0) == 0);
    gpu.update(scanGpu(1060, false));
    CHECK(gpu.domain.stage == Stage::Critical && gpu.ceilingKhz(0, 0) == 160000);
    gpu.update({});
    CHECK(gpu.ceilingKhz(1100, 0) == 160000 && !gpu.passiveTrip);
}

void testGpuVoteFailures()
{
    GpuVote slot;
    bool online = false;
    unsigned checks = 0, votes = 0, requiredKhz = 0;
    auto vote = [&](unsigned) { ++votes; return online; };
    auto parkIfAbove = [&](unsigned required) {
        ++checks;
        requiredKhz = required;
    };
    slot.update(525000, 0, vote, parkIfAbove);
    CHECK(votes == 1 && !checks && !slot.acceptedKhz);
    slot.update(160000, 160000, vote, parkIfAbove);
    CHECK(votes == 2 && checks == 1 && requiredKhz == 160000 && !slot.acceptedKhz);
    online = true;  // GPU service starts after the emergency park found no live DCVS.
    slot.update(160000, 160000, vote, parkIfAbove);
    CHECK(slot.acceptedKhz == 160000 && votes == 3);
    online = false;
    slot.update(734000, 734000, vote, parkIfAbove);
    CHECK(checks == 2 && slot.acceptedKhz == 160000 && requiredKhz == 734000);
    slot.update(0, 0, vote, parkIfAbove);
    CHECK(slot.acceptedKhz == 160000);
    online = true;
    slot.update(0, 0, vote, parkIfAbove);
    slot.update(0, 0, vote, parkIfAbove);
    CHECK(votes == 6 && checks == 2 && !slot.acceptedKhz);
    online = false;
    slot.update(734000, 734000, vote, parkIfAbove);
    CHECK(checks == 3 && requiredKhz == 734000);
}

void testMultiThreadContinuityAndSubordinateInteractiveFloor()
{
    const scmi::Domain perf = makeDomain(kPerfOpps);
    const uint32_t maxKhz = perf.levels[15].khz;
    constexpr uint64_t kUs = 192ULL;

    schedutil::Tracker tr;
    tr.halfLife = 32000ULL * kUs;
    tr.base = 0;

    // 4 short pipeline threads (WindowServer, Metal encoder, IPC worker, driver workloop) rotating on CPU 0
    // every 400 us with zero idle time. Each individual thread only runs 25% of wall time (~0.25 PELT),
    // which previously dropped core.slot on every contextSwitch and starved CPU->GPU submission!
    schedutil::ThreadLoad pipeline[4]{};
    uint64_t now = 1000ULL * kUs;
    uint32_t curKhz = perf.levels[4].khz;   // start low (1.15 GHz)
    tr.contextSwitch(0, now, nullptr, &pipeline[0], curKhz, maxKhz);
    for (unsigned step = 1; step <= 400; ++step) {
        now += 400ULL * kUs;   // 400 us slice -> 160 ms total continuous 4-thread handoff
        schedutil::ThreadLoad *off = &pipeline[(step - 1) % 4];
        schedutil::ThreadLoad *on = &pipeline[step % 4];
        tr.contextSwitch(0, now, off, on, curKhz, maxKhz);
        const uint32_t req = tr.domainDemandKhz(1ULL << 0, now, curKhz, maxKhz);
        curKhz = perf.levels[scmi::slowestAtLeast(perf, req)].khz;
    }
    // Individual thread PELT is ~25%, yet per-CPU runqueue continuity drives the domain to 100% max OPP!
    CHECK(pipeline[0].util < (schedutil::kUtilOne * 40) / 100);
    CHECK(curKhz == maxKhz);

    // Interactive burst floor test on CPU 1: two short threads briefly hand off (total busy < 1.2 ms),
    // activating the ~1.69 GHz interactive floor even before PELT builds high utilization.
    schedutil::ThreadLoad uiA{}, uiB{};
    // Pre-age both threads so their individual PELT utilization is near zero (< 5%).
    uiA.stamp = 100ULL * kUs;
    uiA.util = schedutil::kUtilOne / 32;
    uiA.fiUtil = schedutil::kUtilOne / 32;
    uiB.stamp = 100ULL * kUs;
    uiB.util = schedutil::kUtilOne / 32;
    uiB.fiUtil = schedutil::kUtilOne / 32;

    uint64_t t1 = 500000ULL * kUs;
    const uint32_t lowCur = perf.levels[0].khz;   // 384 MHz
    tr.contextSwitch(1, t1, nullptr, &uiA, lowCur, maxKhz);
    t1 += 200ULL * kUs;
    tr.contextSwitch(1, t1, &uiA, &uiB, lowCur, maxKhz);
    t1 += 200ULL * kUs;
    tr.contextSwitch(1, t1, &uiB, &uiA, lowCur, maxKhz);

    CHECK(tr.coreInteractiveFloorKhz(1, t1) == schedutil::kInteractiveFloorKhz);
    const uint32_t boostedReq = tr.domainDemandKhz(1ULL << 1, t1, lowCur, maxKhz);
    CHECK(boostedReq >= schedutil::kInteractiveFloorKhz);
    // When interactiveFloorCapKhz == 0 (Balanced/Saver), brief handoffs must not pin to kInteractiveFloorKhz.
    CHECK(tr.domainDemandKhz(1ULL << 1, t1, lowCur, maxKhz, 0u, 0u) < schedutil::kInteractiveFloorKhz);

    // Thermal ceiling strictly dominates interactive floor!
    CHECK(tr.domainDemandKhz(1ULL << 1, t1, lowCur, maxKhz, 1152000u) == 1152000u);
    CHECK(tr.domainDemandKhz(1ULL << 1, t1, lowCur, maxKhz, 384000u) == 384000u);
    CHECK(schedutil::effectiveTargetKhz(960000u, 2400000u, schedutil::kInteractiveFloorKhz) == 960000u);
    CHECK(schedutil::effectiveTargetKhz(2400000u, 748800u, schedutil::kInteractiveFloorKhz) ==
          schedutil::kInteractiveFloorKhz);

    // Enter idle and let 300 ms pass: interactive floor decays to 0 and Perf drops back to 384 MHz minimum OPP!
    t1 += 100ULL * kUs;
    tr.contextSwitch(1, t1, &uiA, nullptr, lowCur, maxKhz);
    const uint64_t idleLater = t1 + 300000ULL * kUs;
    CHECK(tr.coreInteractiveFloorKhz(1, idleLater) == 0u);
    const uint32_t idleReq = tr.domainDemandKhz(1ULL << 1, idleLater, lowCur, maxKhz);
    CHECK(scmi::slowestAtLeast(perf, idleReq) == 0u);
    CHECK(perf.levels[scmi::slowestAtLeast(perf, idleReq)].khz == 384000u);
}

void testUninterruptedQuantumRise()
{
    const auto domain = makeDomain(kPerfOpps);
    schedutil::Tracker tracker;
    tracker.halfLife = 32000;
    schedutil::SchedutilDomain policy;
    policy.upRateLimitAbs = schedutil::rateLimitUs(domain);
    policy.maxLevel = domain.count - 1;
    uint32_t reg = domain.levels[0].key;
    scmi::FastChannel channel{&reg};

    // An established worker just below the existing 80% target resumes at the lowest OPP.
    constexpr uint64_t dispatch = 1000000;
    schedutil::ThreadLoad worker{dispatch, schedutil::kUtilOne * 25 / 32, schedutil::kUtilOne / 16, 0, 0};
    tracker.contextSwitch(0, dispatch, nullptr, &worker, kPerfOpps[0], kPerfOpps[15]);
    const auto target = [&](uint64_t now) {
        return scmi::slowestAtLeast(domain, tracker.domainDemandKhz(1, now, kPerfOpps[0], kPerfOpps[15]));
    };
    CHECK(target(dispatch) == 0u);
    CHECK(target(dispatch + 500) == 0u);  // A short wake does not cross an OPP.

    // XNU's normal AMP timeslice is 10 ms (sched_amp.c initial_quantum_size, sched_prim.c).
    const uint64_t quantum = dispatch + 10000;
    const unsigned requested = target(quantum);
    uint64_t now = quantum;
    const auto clock = [&] { return now; };
    const auto rise = [&](unsigned level) {
        return policy.commitFast(channel, domain, level, clock, schedutil::FastRequest::RiseOnly);
    };
    CHECK(requested == 1u);
    CHECK(rise(requested) == 1 && reg == domain.levels[1].key);
    CHECK(tracker.coreInteractiveFloorKhz(0, quantum) == 0u);
    now += policy.upRateLimitAbs - 1;
    CHECK(rise(2) < 0);

    // The preceding candidate is stale by the time this writer owns the shared domain.
    ++now;
    CHECK(policy.commitFast(channel, domain, 3, clock) == 3);
    now += policy.upRateLimitAbs;
    CHECK(rise(requested) < 0);
    policy.maxLevel = 2;
    CHECK(rise(4) < 0);
}

void testDelayedSecondDomainWrite()
{
    const auto dom = makeDomain(kPrimeOpps);
    schedutil::SchedutilDomain policy[2]{};
    for (auto &ds : policy) {
        ds.upRateLimitAbs = 100;
        ds.downRateLimitAbs = 100;
        ds.maxLevel = dom.count - 1;
    }
    uint32_t reg[2]{};
    const scmi::FastChannel fc0{&reg[0]}, fc1{&reg[1]};
    constexpr uint64_t pollSample = 1000;
    CHECK(policy[0].commitFast(fc0, dom, 1, [] { return pollSample; }) == 1);

    // Both domains share the load sample, but domain 0's telemetry delays domain 1.
    // Its write is issued at 1300 and completes at 1310, after the register changes.
    CHECK(policy[1].commitFast(fc1, dom, 2, [&] { return reg[1] == dom.levels[2].key ? 1310 : 1300; }) == 2);
    CHECK(policy[1].lastUpdate == 1310);
    uint64_t now = 1311;
    const auto clock = [&] { return now; };
    const auto rise = [&] { return policy[1].commitFast(fc1, dom, 3, clock, schedutil::FastRequest::RiseOnly); };
    CHECK(rise() < 0 && reg[1] == dom.levels[2].key);
    now = 1409;
    CHECK(rise() < 0 && policy[1].lastUpdate == 1310);
    ++now;
    CHECK(rise() == 3 && reg[1] == dom.levels[3].key && policy[1].lastUpdate == 1410);

    ++now;
    CHECK(policy[1].commitFast(fc1, dom, 1, clock, schedutil::FastRequest::SetUnknown) < 0);
    policy[1].maxLevel = 1;
    CHECK(policy[1].commitFast(fc1, dom, 1, clock, schedutil::FastRequest::Clamp) == 1);
    CHECK(reg[1] == dom.levels[1].key && policy[1].lastUpdate == now);
    now += 100;
    CHECK(policy[1].commitFast({}, dom, 0, clock) < 0 && policy[1].lastUpdate == 1411);
}

void testIdleReleaseAndPeriodicDaemonWakeDropsToMinOpp()
{
    const scmi::Domain perf = makeDomain(kPerfOpps);
    const uint32_t maxKhz = perf.levels[15].khz;
    const uint32_t minKhz = perf.levels[0].khz;
    constexpr uint64_t kUs = 192ULL;

    schedutil::Tracker tr;
    tr.halfLife = 32000ULL * kUs;
    tr.base = 0;

    // 1. Trigger 1.69 GHz interactive floor with continuous UI handoff, then enter idle immediately:
    //    coreInteractiveFloorKhz must drop to 0 on the thread->idle switch without waiting 16-300 ms.
    schedutil::ThreadLoad uiA{}, uiB{};
    uiA.stamp = 100ULL * kUs;
    uiA.util = schedutil::kUtilOne / 32;
    uiA.fiUtil = schedutil::kUtilOne / 32;
    uiB.stamp = 100ULL * kUs;
    uiB.util = schedutil::kUtilOne / 32;
    uiB.fiUtil = schedutil::kUtilOne / 32;

    uint64_t now = 100000ULL * kUs;
    tr.contextSwitch(0, now, nullptr, &uiA, minKhz, maxKhz);
    now += 200ULL * kUs;
    tr.contextSwitch(0, now, &uiA, &uiB, minKhz, maxKhz);
    now += 200ULL * kUs;
    tr.contextSwitch(0, now, &uiB, &uiA, minKhz, maxKhz);
    CHECK(tr.coreInteractiveFloorKhz(0, now) == schedutil::kInteractiveFloorKhz);

    now += 50ULL * kUs;
    tr.contextSwitch(0, now, &uiA, nullptr, schedutil::kInteractiveFloorKhz, maxKhz);
    CHECK(tr.coreInteractiveFloorKhz(0, now) == 0u);
    CHECK(scmi::slowestAtLeast(perf, tr.domainDemandKhz(0x3FULL, now, schedutil::kInteractiveFloorKhz, maxKhz)) == 0u);

    // 2. Periodic background daemon wakeups (2.5 ms idle, brief 150 us double-thread work, idle) across 6 cores
    //    must not latch the cluster at 1.69 GHz across sleep gaps.
    schedutil::ThreadLoad bgA{}, bgB{};
    bgA.stamp = now;
    bgA.util = schedutil::kUtilOne / 64;
    bgA.fiUtil = schedutil::kUtilOne / 64;
    bgB.stamp = now;
    bgB.util = schedutil::kUtilOne / 64;
    bgB.fiUtil = schedutil::kUtilOne / 64;

    uint64_t t = now + 5000ULL * kUs;
    for (unsigned round = 0; round < 12; ++round) {
        const unsigned cpu = round % 6u;
        tr.contextSwitch(cpu, t, nullptr, &bgA, minKhz, maxKhz);
        t += 150ULL * kUs;
        tr.contextSwitch(cpu, t, &bgA, &bgB, minKhz, maxKhz);
        t += 150ULL * kUs;
        tr.contextSwitch(cpu, t, &bgB, nullptr, minKhz, maxKhz);
        CHECK(tr.domainInteractiveFloorKhz(0x3FULL, t) == 0u);
        t += 3000ULL * kUs;
    }
}

#include "registered_callbacks.inc"

}  // namespace

int main()
{
    testUncappedBelow80C();
    testProportionalMonotonicityAndHysteresis();
    testDynamicSiliconHotspotDampingAndRecovery();
    testSystemStageAndIopmBridgeMappings();
    testGpuPowerBudget();
    testGpuUnconfirmedSamples();
    testGpuVoteFailures();
    testMultiThreadContinuityAndSubordinateInteractiveFloor();
    testUninterruptedQuantumRise();
    registered_callbacks::testRegisteredQuantum();
    registered_callbacks::testUnregister(false);
    registered_callbacks::testUnregister(true);
    registered_callbacks::testUnregister(true, true);   // Secondary CPU with IPIs disabled
    registered_callbacks::testOldDispatchAfterRestart();
    testDelayedSecondDomainWrite();
    testIdleReleaseAndPeriodicDaemonWakeDropsToMinOpp();

    // Asymmetric schedutil rate limits: a rise waits on the up limit, the fall on the wider down
    // limit, and FastRequest::Clamp bypasses both (thermal/cap drops land immediately).
    {
        const auto domain = makeDomain(kPerfOpps);
        schedutil::SchedutilDomain sd{};
        sd.upRateLimitAbs = 100;
        sd.downRateLimitAbs = 5000;
        sd.maxLevel = domain.count - 1;
        uint32_t reg = domain.levels[0].key;
        scmi::FastChannel ch{&reg};
        uint64_t now = 1000;
        const auto clk = [&] { return now; };
        CHECK(sd.commitFast(ch, domain, 10, clk) == 10);
        now += 4999;
        CHECK(sd.commitFast(ch, domain, 4, clk) < 0 && reg == domain.levels[10].key);
        now += 1;
        CHECK(sd.commitFast(ch, domain, 4, clk) == 4);
        now += 99;
        CHECK(sd.commitFast(ch, domain, 9, clk) < 0);
        sd.maxLevel = 8;
        CHECK(sd.commitFast(ch, domain, 9, clk, schedutil::FastRequest::Clamp) == 8);
    }

    // The immediate fastchannel input boost: OPP 13 (3072 MHz Perf / 3801.6 MHz Prime) through the
    // registered-callback rig, with the thermal maxLevel clamp winning over the input floor.
    {
        registered_callbacks::TestDomain hw;
        auto &ds0 = registered_callbacks::schedState.sched[0];
        auto &dom0 = registered_callbacks::schedState.domains[0];
        registered_callbacks::schedState.inputBoostDurationAbs = 200000;
        registered_callbacks::clockNow = 1000;
        registered_callbacks::boostInputNow();
        CHECK(hw.mmio == dom0.levels[13].key && registered_callbacks::schedState.curKhz[0] == 3072000u);
        CHECK(registered_callbacks::schedState.levelChanges[0] == 1);
        CHECK(registered_callbacks::tracker.inputBoostActive(1000));
        // Domain 1 (Prime): the rig prepares domain 0 only, so set the second channel up like the driver does.
        registered_callbacks::schedState.domains[1] = makeDomain(kPrimeOpps);
        registered_callbacks::schedState.sched[1].maxLevel = 15;
        registered_callbacks::IOSimpleLock lock1;
        uint32_t mmio1 = 0;
        registered_callbacks::schedState.fcLock[1] = &lock1;
        registered_callbacks::schedState.fcSet[1].chan = &mmio1;
        registered_callbacks::clockNow = 2000;
        registered_callbacks::boostInputNow();
        CHECK(mmio1 == registered_callbacks::schedState.domains[1].levels[13].key &&
              registered_callbacks::schedState.curKhz[1] == 3801600u);
        CHECK(registered_callbacks::schedState.levelChanges[1] == 1);
        // The thermal ceiling wins over the input floor.
        ds0.maxLevel = 10;
        ds0.nextLevel = 0;
        ds0.lastUpdate = 0;
        hw.mmio = dom0.levels[0].key;
        registered_callbacks::clockNow = 3000;
        registered_callbacks::boostInputNow();
        CHECK(hw.mmio == dom0.levels[10].key && registered_callbacks::schedState.curKhz[0] == 2400000u);
    }

    // Verify boostFloor minLevel support & strict subordination to thermal/policy maxLevel
    {
        schedutil::SchedutilDomain sd{};
        sd.maxLevel = 12;
        sd.minLevel = 6;
        CHECK(sd.clampLevel(2) == 6);
        CHECK(sd.clampLevel(9) == 9);
        CHECK(sd.clampLevel(15) == 12);
        sd.maxLevel = 4;  // thermal cap drops below floor -> cap wins
        CHECK(sd.clampLevel(2) == 4);
        CHECK(sd.clampLevel(8) == 4);
    }

    // Verify c1 20 ms high-OPP downHoldAbs prevents brief demand dips while FastRequest::Clamp bypasses immediately
    {
        const auto domain = makeDomain(kPerfOpps);
        schedutil::SchedutilDomain sd{};
        sd.upRateLimitAbs = 10;
        sd.downRateLimitAbs = 10;
        sd.maxLevel = domain.count - 1;
        sd.downHoldAbs = 20000;
        sd.highFloorLevel = domain.count - 2;  // e.g. 4089 / 4320 MHz band
        uint32_t reg = domain.levels[0].key;
        scmi::FastChannel ch{&reg};
        uint64_t now = 1000;
        const auto clk = [&] { return now; };
        CHECK(sd.commitFast(ch, domain, domain.count - 1, clk) == int(domain.count - 1));
        now += 5000;  // 5 ms < 20 ms downHoldAbs
        CHECK(sd.shouldHoldDown(sd.nextLevel, now));
        now += 15000; // >= 20 ms elapsed
        CHECK(!sd.shouldHoldDown(sd.nextLevel, now));
        // Step down cleanly after hold expires, re-enter high band, then verify thermal Clamp bypasses immediately
        CHECK(sd.commitFast(ch, domain, 2, clk) == 2);
        now += 20;
        CHECK(sd.commitFast(ch, domain, domain.count - 1, clk) == int(domain.count - 1));
        now += 1000;
        CHECK(sd.shouldHoldDown(sd.nextLevel, now));
        sd.maxLevel = 2;
        CHECK(sd.commitFast(ch, domain, 2, clk, schedutil::FastRequest::Clamp) == 2);
        CHECK(!sd.shouldHoldDown(sd.nextLevel, now));
        // Zero-floor guard: highFloorLevel == 0 must never hold down even if downHoldAbs > 0 & highSinceAbs > 0.
        sd.downHoldAbs = 20000;
        sd.highFloorLevel = 0;
        sd.highSinceAbs = now;
        CHECK(!sd.shouldHoldDown(sd.nextLevel, now + 1000));
    }
    // Verify domainActiveCount, conditional >=3-core c0 mtFloorLevel gating (active & thermal), c0 downHoldAbs, and clampLevel precedence
    {
        registered_callbacks::TestDomain hw;
        auto &domain = registered_callbacks::schedState.domains[0];
        auto &ds = registered_callbacks::schedState.sched[0];
        auto &tr = registered_callbacks::tracker;
        registered_callbacks::schedState.domainMask[0] = 0x3FULL;
        ds.upRateLimitAbs = 100;
        ds.downRateLimitAbs = 100;
        ds.maxLevel = 15;
        ds.downHoldAbs = 16000;
        ds.highFloorLevel = 14;   // 3321 MHz
        ds.mtFloorLevel = 14;
        ds.mtFloorThermalOk = 1;
        CHECK(tr.domainActiveCount(0x3FULL) == 0u);

        registered_callbacks::clockNow = 5000000;
        schedutil::ThreadLoad low0{5000000, schedutil::kUtilOne / 16, schedutil::kUtilOne / 16, 0, 0};
        schedutil::ThreadLoad low1{5000000, schedutil::kUtilOne / 16, schedutil::kUtilOne / 16, 0, 0};
        schedutil::ThreadLoad low2{5000000, schedutil::kUtilOne / 16, schedutil::kUtilOne / 16, 0, 0};
        registered_callbacks::perfcontrol_thread_data w0{registered_callbacks::PERFCONTROL_CLASS_NONUI, &low0};
        registered_callbacks::perfcontrol_thread_data w1{registered_callbacks::PERFCONTROL_CLASS_NONUI, &low1};
        registered_callbacks::perfcontrol_thread_data w2{registered_callbacks::PERFCONTROL_CLASS_NONUI, &low2};
        registered_callbacks::perfcontrol_thread_data idle{registered_callbacks::PERFCONTROL_CLASS_IDLE, nullptr};

        // 1 & 2 active cores: ST/light load must NOT trigger mtFloorLevel
        registered_callbacks::installed.csw(registered_callbacks::CONTEXT_SWITCH, 0, 5000000, 0, &idle, &w0, nullptr, nullptr);
        CHECK(tr.domainActiveCount(0x3FULL) == 1u && ds.nextLevel < 14u);
        registered_callbacks::clockNow += 200;
        registered_callbacks::installed.csw(registered_callbacks::CONTEXT_SWITCH, 1, registered_callbacks::clockNow, 0, &idle, &w1, nullptr, nullptr);
        CHECK(tr.domainActiveCount(0x3FULL) == 2u && ds.nextLevel < 14u);

        // 3rd active core with mtFloorThermalOk == 1: raises immediately to mtFloorLevel (14 = 3321 MHz)
        registered_callbacks::clockNow += 200;
        registered_callbacks::installed.csw(registered_callbacks::CONTEXT_SWITCH, 2, registered_callbacks::clockNow, 0, &idle, &w2, nullptr, nullptr);
        CHECK(tr.domainActiveCount(0x3FULL) == 3u && ds.nextLevel == 14u && hw.mmio == domain.levels[14].key);

        // Core 2 goes idle (<3 active), but within 16 ms downHoldAbs -> holds at level 14
        registered_callbacks::clockNow += 5000;
        registered_callbacks::installed.csw(registered_callbacks::CONTEXT_SWITCH, 2, registered_callbacks::clockNow, 0, &w2, &idle, nullptr, nullptr);
        CHECK(tr.domainActiveCount(0x3FULL) == 2u && ds.nextLevel == 14u);

        // After >=16 ms downHoldAbs expires, idle count change lets level drop below 14
        registered_callbacks::clockNow += 12000;
        registered_callbacks::installed.csw(registered_callbacks::CONTEXT_SWITCH, 0, registered_callbacks::clockNow, 0, &w0, &idle, nullptr, nullptr);
        CHECK(tr.domainActiveCount(0x3FULL) == 1u && ds.nextLevel < 14u);

        // mtFloorThermalOk == 0 (>=95 C) blocks mtFloorLevel even when all 6 cores are active
        ds.mtFloorThermalOk = 0;
        schedutil::ThreadLoad lowExtra[6]{};
        registered_callbacks::perfcontrol_thread_data wExtra[6]{};
        for (unsigned i = 0; i < 6; ++i) {
            lowExtra[i] = {registered_callbacks::clockNow, schedutil::kUtilOne / 16, schedutil::kUtilOne / 16, 0, 0};
            wExtra[i] = {registered_callbacks::PERFCONTROL_CLASS_NONUI, &lowExtra[i]};
            registered_callbacks::clockNow += 200;
            registered_callbacks::installed.csw(registered_callbacks::CONTEXT_SWITCH, i, registered_callbacks::clockNow, 0, nullptr, &wExtra[i], nullptr, nullptr);
        }
        CHECK(tr.domainActiveCount(0x3FULL) == 6u && ds.nextLevel < 14u);

        // Thermal clamp (maxLevel < mtFloorLevel) strictly caps target even when mtFloorThermalOk == 1
        ds.mtFloorThermalOk = 1;
        ds.maxLevel = 5;
        registered_callbacks::clockNow += 200;
        registered_callbacks::installed.csw(registered_callbacks::CONTEXT_SWITCH, 0, registered_callbacks::clockNow, 0, nullptr, &wExtra[0], nullptr, nullptr);
        CHECK(ds.nextLevel == 5u && hw.mmio == domain.levels[5].key);

        // Wave 4 K-P0-2: when ALL active cores in the cluster go idle (domainActiveCount == 0),
        // Schedutil bypasses the 5 ms downRateLimitAbs + downHoldAbs and drops to minLevel after >= 500 us upRateLimitAbs!
        ds.maxLevel = 15;
        for (unsigned i = 0; i < 6; ++i) {
            registered_callbacks::clockNow += 600;
            registered_callbacks::installed.csw(registered_callbacks::CONTEXT_SWITCH, i, registered_callbacks::clockNow, 0, &wExtra[i], &idle, nullptr, nullptr);
        }
        CHECK(tr.domainActiveCount(0x3FULL) == 0u);
        CHECK(ds.nextLevel == 0u && hw.mmio == domain.levels[0].key);

        // Foreground threads retain Linux UTIL_EST (fiEst) across sleep for <= 1.5 ms post-idle burst response
        // while fiUtil decays; BACKGROUND/UTILITY threads decay fiEst across sleep and never trigger burst/max OPP.
        schedutil::ThreadLoad sleptLoad{registered_callbacks::clockNow, schedutil::kUtilOne, schedutil::kUtilOne, schedutil::kUtilOne, 0};
        registered_callbacks::perfcontrol_thread_data fgSlept{registered_callbacks::PERFCONTROL_CLASS_NONUI, &sleptLoad};
        registered_callbacks::clockNow += tr.halfLife * 4;
        registered_callbacks::installed.csw(registered_callbacks::CONTEXT_SWITCH, 0, registered_callbacks::clockNow, 0, &idle, &fgSlept, nullptr, nullptr);
        CHECK(sleptLoad.fiUtil < schedutil::kUtilOne / 8 && sleptLoad.fiEst == schedutil::kUtilOne);
        registered_callbacks::clockNow += 600;
        registered_callbacks::installed.csw(registered_callbacks::CONTEXT_SWITCH, 0, registered_callbacks::clockNow, 0, &fgSlept, &idle, nullptr, nullptr);

        schedutil::ThreadLoad bgLoad{registered_callbacks::clockNow, schedutil::kUtilOne, schedutil::kUtilOne, schedutil::kUtilOne, 0};
        registered_callbacks::perfcontrol_thread_data bgThread{registered_callbacks::PERFCONTROL_CLASS_BACKGROUND, &bgLoad};
        registered_callbacks::clockNow += tr.halfLife * 4;
        registered_callbacks::installed.csw(registered_callbacks::CONTEXT_SWITCH, 0, registered_callbacks::clockNow, 0, &idle, &bgThread, nullptr, nullptr);
        CHECK((bgLoad.flags & schedutil::kThreadFlagBackground) != 0u);
        CHECK(bgLoad.fiEst < schedutil::kUtilOne / 4);
        CHECK(tr.coreInteractiveFloorKhz(0, registered_callbacks::clockNow) == 0u);
        CHECK(ds.nextLevel < 15u);
    }
    std::puts("envelope_governor_host: all passed");
    return 0;
}
