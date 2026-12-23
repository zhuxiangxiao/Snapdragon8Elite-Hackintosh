// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "SwapChainTimeline.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

#define CHECK(cond)                                                                                    \
    do {                                                                                               \
        if (!(cond)) {                                                                                 \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            std::abort();                                                                              \
        }                                                                                              \
    } while (0)

namespace {

using namespace gopswap;

constexpr uint64_t kVblank120HzNs = 8333333ULL;

void testTripleBuffered120Hz()
{
    SwapChainTimeline tl;
    uint32_t drawableSwap[3] = {0, 0, 0};

    const uint32_t skyLightOptions[] = {
        kSwapWaitBufferReleased,
        kSwapWaitNonBlocking | kSwapWaitBufferReleased,
        kSwapWaitCompleted,
        kSwapWaitNonBlocking | kSwapWaitCompleted,
        kSwapWaitAllCompleted,
        kSwapWaitNonBlocking | kSwapWaitAllCompleted,
        kSwapWaitForVblank,
        kSwapWaitNonBlocking | kSwapWaitForVblank,
        kSwapWaitForVblank | kSwapWaitCompleted,
        kSwapWaitNonBlocking | kSwapWaitForVblank | kSwapWaitAllCompleted,
    };

    uint64_t nowNs = 100000000ULL;
    for (uint32_t frame = 1; frame <= 1200; ++frame) {
        const uint32_t slot = frame % 3u;
        const uint32_t prevSwapOnSlot = drawableSwap[slot];

        if (prevSwapOnSlot != 0) {
            for (uint32_t opt : skyLightOptions) {
                const auto d = tl.evaluate(prevSwapOnSlot, opt, 0, tl.vblankCount, /*queueActive=*/true);
                CHECK(d.verdict == WaitVerdict::CompleteNow);
            }
        }

        tl.noteSubmit(frame);
        drawableSwap[slot] = frame;

        for (uint32_t baseMode : {kSwapWaitBufferReleased, kSwapWaitCompleted, kSwapWaitAllCompleted, kSwapWaitForVblank}) {
            const auto nb = tl.evaluate(frame, kSwapWaitNonBlocking | baseMode, 0, tl.vblankCount, /*queueActive=*/true);
            CHECK(nb.verdict == WaitVerdict::NonBlockingBusy);

            const auto blk = tl.evaluate(frame, baseMode, 0, tl.vblankCount, /*queueActive=*/true);
            CHECK(blk.verdict == WaitVerdict::BlockForRetirement);
            CHECK(blk.waitBudgetNs == kMaxInFlightWaitNs);
        }

        if (tl.hasCompleted) {
            for (uint32_t opt : skyLightOptions) {
                const auto latestDone = tl.evaluate(tl.completedSwapID, opt, 0, tl.vblankCount, /*queueActive=*/true);
                CHECK(latestDone.verdict == WaitVerdict::CompleteNow);
            }
        }

        nowNs += kVblank120HzNs;
        tl.noteVblank(frame, nowNs);
        if (frame >= 2) {
            tl.noteComplete(frame - 1, nowNs);
            CHECK(tl.lastVblankTimestampNs == nowNs);
            CHECK(tl.vblankCount == frame);
        }
    }

    nowNs += kVblank120HzNs;
    tl.noteVblank(1201, nowNs);
    tl.noteComplete(1200, nowNs);
    for (uint32_t opt : skyLightOptions) {
        const auto d = tl.evaluate(1200, opt, 0, tl.vblankCount - 1, /*queueActive=*/false);
        CHECK(d.verdict == WaitVerdict::CompleteNow);
    }
}

void testWraparoundAndRollback()
{
    SwapChainTimeline tl;
    const uint32_t seq[] = {0xfffffffdu, 0xfffffffeu, 0xffffffffu, 1u, 2u, 3u};

    tl.noteSubmit(seq[0]);
    tl.noteComplete(seq[0], 1000ULL);
    tl.noteSubmit(seq[1]);
    tl.noteComplete(seq[1], 2000ULL);
    tl.noteSubmit(seq[2]);
    tl.noteSubmit(seq[3]);

    CHECK(tl.evaluate(0xfffffffdu, kSwapWaitNonBlocking | kSwapWaitAllCompleted, 0, 0, true).verdict ==
          WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(0xfffffffeu, kSwapWaitNonBlocking | kSwapWaitBufferReleased, 0, 0, true).verdict ==
          WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(0xffffffffu, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict ==
          WaitVerdict::NonBlockingBusy);
    CHECK(tl.evaluate(1u, kSwapWaitCompleted, 100, 0, true).verdict == WaitVerdict::BlockForRetirement);

    tl.noteComplete(1u, 3000ULL);
    for (uint32_t retired : {0xfffffffdu, 0xfffffffeu, 0xffffffffu, 1u}) {
        const auto d = tl.evaluate(retired, kSwapWaitNonBlocking | kSwapWaitForVblank, 0, 0, false);
        CHECK(d.verdict == WaitVerdict::CompleteNow);
    }

    CHECK(tl.evaluate(2u, kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::CompleteNow);

    const uint32_t prevSub = tl.submittedSwapID;
    const bool prevHad = tl.hasSubmitted;
    tl.noteSubmit(seq[4]);
    CHECK(tl.submittedSwapID == 2u);
    tl.rollbackSubmit(seq[4], prevSub, prevHad);
    CHECK(tl.submittedSwapID == 1u);

    tl.noteSubmit(seq[4]);
    tl.noteSubmit(seq[5]);
    tl.rollbackSubmit(seq[4], 1u, true);
    CHECK(tl.submittedSwapID == 3u);
}

void testAbortSwapAndDrainedQueueReconciliation()
{
    SwapChainTimeline tl;
    tl.noteSubmit(10u);
    tl.noteComplete(10u, 10000ULL);
    tl.noteSubmit(11u);
    tl.noteSubmit(12u);
    tl.noteSubmit(13u);

    // 1. Abort middle swap (12) while 11 (in kCurrentSwap) and 13 (in kFenceQueueFirst) remain active:
    //    swap 12 immediately retires without stalling 25 ms, while 11 and 13 remain in-flight!
    tl.onAbortSwap(12u, /*queueStillActive=*/true);
    CHECK(tl.evaluate(12u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict ==
          WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(12u, kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(11u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict ==
          WaitVerdict::NonBlockingBusy);
    CHECK(tl.evaluate(13u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict ==
          WaitVerdict::NonBlockingBusy);

    // 2. Abort newest swap (13) while 11 remains active: 13 steps back out of submittedSwapID and succeeds at once.
    tl.onAbortSwap(13u, /*queueStillActive=*/true);
    CHECK(tl.evaluate(13u, kSwapWaitNonBlocking | kSwapWaitBufferReleased, 0, 0, true).verdict ==
          WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(11u, kSwapWaitNonBlocking | kSwapWaitBufferReleased, 0, 0, true).verdict ==
          WaitVerdict::NonBlockingBusy);

    // 3. Abort last remaining swap (11), draining all queues (kCurrentSwap / kSwapQueueFirst / kFenceQueueFirst empty):
    //    both swap_wait(11) and swap_wait(0, kSwapWaitAllCompleted) succeed immediately without getting stuck Busy.
    tl.onAbortSwap(11u, /*queueStillActive=*/false);
    CHECK(tl.hasCompleted && tl.completedSwapID == tl.submittedSwapID);
    CHECK(tl.evaluate(11u, kSwapWaitNonBlocking | kSwapWaitBufferReleased, 0, 0, false).verdict ==
          WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(0u, kSwapWaitNonBlocking | kSwapWaitAllCompleted, 0, 0, false).verdict ==
          WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(0u, kSwapWaitAllCompleted, 0, 0, false).verdict == WaitVerdict::CompleteNow);

    // 4. Even if an untracked queue drop left submittedSwapID > completedSwapID, !queueActive prevents permanent Busy.
    tl.noteSubmit(20u);
    CHECK(tl.evaluate(20u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, /*queueActive=*/false).verdict ==
          WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(0u, kSwapWaitNonBlocking | kSwapWaitAllCompleted, 0, 0, /*queueActive=*/false).verdict ==
          WaitVerdict::CompleteNow);

    // 5. Wraparound abort at UINT32_MAX -> 1 boundary.
    tl.reset();
    tl.noteSubmit(0xffffffffu);
    tl.noteComplete(0xffffffffu, 20000ULL);
    tl.noteSubmit(1u);
    tl.noteSubmit(2u);
    tl.onAbortSwap(1u, /*queueStillActive=*/true);   // oldest in-flight across wraparound
    CHECK(tl.completedSwapID == 1u);
    CHECK(tl.evaluate(1u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict ==
          WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(2u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict ==
          WaitVerdict::NonBlockingBusy);
    tl.onAbortSwap(2u, /*queueStillActive=*/false);
    CHECK(tl.completedSwapID == 2u);
}

void testOptionsAndBudgetBounds()
{
    SwapChainTimeline tl;
    tl.noteSubmit(10u);
    tl.noteComplete(9u, 50000ULL);

    for (uint32_t opt : {kSwapWaitPowerOn, kSwapWaitPowerOff,
                         kSwapWaitNonBlocking | kSwapWaitPowerOn,
                         kSwapWaitNonBlocking | kSwapWaitPowerOff}) {
        CHECK(tl.evaluate(0u, opt, 5000, 0, true).verdict == WaitVerdict::DelegatePowerState);
        CHECK(tl.evaluate(10u, opt, 5000, 0, true).verdict == WaitVerdict::DelegatePowerState);
    }

    const auto dDefault = tl.evaluate(10u, kSwapWaitCompleted, 0, 0, true);
    CHECK(dDefault.verdict == WaitVerdict::BlockForRetirement && dDefault.waitBudgetNs == 25000000ULL);

    const auto dLong = tl.evaluate(10u, kSwapWaitCompleted, 5000, 0, true);
    CHECK(dLong.verdict == WaitVerdict::BlockForRetirement && dLong.waitBudgetNs == 25000000ULL);

    const auto dShort = tl.evaluate(10u, kSwapWaitCompleted, 8, 0, true);
    CHECK(dShort.verdict == WaitVerdict::BlockForRetirement && dShort.waitBudgetNs == 8000000ULL);

    CHECK(tl.evaluate(0u, kSwapWaitNonBlocking | kSwapWaitAllCompleted, 0, 0, true).verdict ==
          WaitVerdict::NonBlockingBusy);
    CHECK(tl.evaluate(0u, kSwapWaitAllCompleted, 0, 0, true).verdict == WaitVerdict::BlockForRetirement);

    const uint64_t entryVbl = tl.vblankCount;
    CHECK(tl.evaluate(0u, kSwapWaitForVblank, 0, entryVbl, false).verdict == WaitVerdict::BlockForRetirement);
    tl.noteVblank(1, 58333333ULL);
    CHECK(tl.evaluate(0u, kSwapWaitForVblank, 0, entryVbl, false).verdict == WaitVerdict::CompleteNow);

    tl.noteComplete(10u, 58333333ULL);
    CHECK(tl.evaluate(0u, kSwapWaitNonBlocking | kSwapWaitAllCompleted, 0, entryVbl, false).verdict ==
          WaitVerdict::CompleteNow);
}

void testCursorOvertakesFencedFrame()
{
    SwapChainTimeline tl;
    tl.setDeferRelbuf(true);
    const auto poll = [&](uint32_t id, uint32_t mode) {
        return tl.evaluate(id, kSwapWaitNonBlocking | mode, 0, 0, true).verdict;
    };
    tl.noteSubmit(12177);
    tl.noteSubmit(12178);
    tl.noteComplete(12178);
    tl.syncCompleted(12178);
    CHECK(poll(12178, 1) == WaitVerdict::CompleteNow);
    CHECK(poll(12177, 0) == WaitVerdict::NonBlockingBusy);
    CHECK(poll(12177, 1) == WaitVerdict::NonBlockingBusy);
    CHECK(tl.evaluate(12177, 1, 8, 0, true).waitBudgetNs == 8000000ULL);
    tl.setActiveScanout(12177);
    tl.noteComplete(12177);
    CHECK(poll(12177, 1) == WaitVerdict::CompleteNow);
    CHECK(poll(12177, 0) == WaitVerdict::NonBlockingBusy);
    tl.setActiveScanout(12179);
    CHECK(poll(12177, 0) == WaitVerdict::CompleteNow);
    tl.noteSubmit(12180);
    tl.noteSubmit(12181);
    tl.noteComplete(12181);
    tl.onAbortSwap(12180, true);
    CHECK(poll(12180, 0) == WaitVerdict::CompleteNow);
    tl.noteSubmit(12182);
    tl.rollbackSubmit(12182, 12181, true);
    CHECK(!tl.isPending(12182));
    tl.reset();
    tl.setDeferRelbuf(true);
    tl.noteSubmit(UINT32_MAX);
    tl.noteSubmit(1);
    tl.noteComplete(1);
    CHECK(poll(UINT32_MAX, 0) == WaitVerdict::NonBlockingBusy);
    tl.noteComplete(UINT32_MAX);
    CHECK(poll(UINT32_MAX, 1) == WaitVerdict::CompleteNow);
    for (unsigned i = 2; i <= SwapChainTimeline::kMaxPending + 2; ++i)
        tl.noteSubmit(i);
    CHECK(tl.pendingOverflow);
    tl.syncCompleted(100);
    CHECK(poll(2, 0) == WaitVerdict::NonBlockingBusy);
    tl.reconcileIdleQueue();
    CHECK(!tl.pendingOverflow && tl.pendingCount == 0);
    CHECK(poll(2, 0) == WaitVerdict::CompleteNow);
}

void testConcurrentInFlightWakeup()
{
    std::mutex lock;
    std::condition_variable cv;
    SwapChainTimeline tl;
    bool queueActive = true;

    tl.noteVblank(100, 800000000ULL);
    tl.noteComplete(40u, 800000000ULL);
    tl.noteSubmit(41u);
    tl.noteSubmit(42u);

    uint64_t observedVblank = 0;
    uint64_t observedTsNs = 0;

    std::thread waiter([&] {
        std::unique_lock<std::mutex> g(lock);
        const uint64_t entryVbl = tl.vblankCount;
        std::chrono::steady_clock::time_point deadline;
        bool hasDeadline = false;
        for (;;) {
            const auto decision = tl.evaluate(42u, kSwapWaitForVblank | kSwapWaitCompleted, 0, entryVbl, queueActive);
            if (decision.verdict == WaitVerdict::CompleteNow) {
                observedVblank = decision.vblankCount;
                observedTsNs = decision.vblankTimestampNs;
                break;
            }
            CHECK(decision.verdict == WaitVerdict::BlockForRetirement);
            if (!hasDeadline) {
                deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(decision.waitBudgetNs);
                hasDeadline = true;
            }
            if (cv.wait_until(g, deadline) == std::cv_status::timeout)
                break;
        }
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    {
        std::lock_guard<std::mutex> g(lock);
        tl.noteVblank(101, 808333333ULL);
        tl.noteComplete(41u, 808333333ULL);
    }
    cv.notify_all();

    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    {
        std::lock_guard<std::mutex> g(lock);
        tl.noteVblank(102, 816666666ULL);
        tl.noteComplete(42u, 816666666ULL);
        queueActive = false;
    }
    cv.notify_all();

    waiter.join();
    CHECK(observedVblank == 102ULL);
    CHECK(observedTsNs == 816666666ULL);
}

}  // namespace

int main()
{
    testTripleBuffered120Hz();
    testWraparoundAndRollback();
    testAbortSwapAndDrainedQueueReconciliation();
    testOptionsAndBudgetBounds();
    testCursorOvertakesFencedFrame();
    testConcurrentInFlightWakeup();
    return 0;
}
