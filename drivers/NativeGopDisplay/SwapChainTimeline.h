// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

namespace gopswap {

// IOMobileFramebufferLegacy::swap_wait_gated / IOMobileFramebufferAP::swap_wait options ABI:
// bit 31 requests a non-blocking poll; low mode values 0..4 and SkyLight VBlank/completion flag bits.
constexpr uint32_t kSwapWaitNonBlocking = 1u << 31;
constexpr uint32_t kSwapWaitModeMask = ~kSwapWaitNonBlocking;
constexpr uint32_t kSwapWaitBufferReleased = 0u;
// IOMobileFramebufferLegacy::swap_wait_gated completion modes 1..2 and power-on mode 3.
constexpr uint32_t kSwapWaitCompleted = 1u;
constexpr uint32_t kSwapWaitAllCompleted = 2u;
constexpr uint32_t kSwapWaitPowerOn = 3u;
// IOMobileFramebufferLegacy::swap_wait_gated power-off mode (4) and SkyLight VBlank sync bitflag (1 << 3).
constexpr uint32_t kSwapWaitPowerOff = 4u;
constexpr uint32_t kSwapWaitForVblank = 1u << 3;

// Linux drivers/gpu/drm/panel/panel-novatek-nt36536.c csot_xn242_modes: 120 Hz VBlank = 8.33 ms (3 VBlanks = 25 ms).
constexpr uint64_t kMaxInFlightWaitNs = 25000000ULL;

constexpr bool isPowerWaitOption(uint32_t options)
{
    const uint32_t mode = options & kSwapWaitModeMask;
    return mode == kSwapWaitPowerOn || mode == kSwapWaitPowerOff;
}

// Wrap-safe 32-bit sequence ordering across IOMobileFramebufferLegacy::swap_start_gated wraparound (UINT32_MAX -> 1).
constexpr bool seqAtLeast(uint32_t a, uint32_t b)
{
    return static_cast<int32_t>(a - b) >= 0;
}

constexpr bool seqAfter(uint32_t a, uint32_t b)
{
    return static_cast<int32_t>(a - b) > 0;
}

enum class WaitVerdict : uint8_t {
    CompleteNow,
    NonBlockingBusy,
    BlockForRetirement,
    DelegatePowerState,
};

struct WaitDecision {
    WaitVerdict verdict = WaitVerdict::CompleteNow;
    uint64_t waitBudgetNs = 0;
    uint64_t vblankCount = 0;
    uint64_t vblankTimestampNs = 0;
};

struct SwapChainTimeline {
    uint32_t submittedSwapID = 0;
    uint32_t completedSwapID = 0;
    uint32_t activeScanoutSwapID = 0;
    bool deferRelbuf = false;
    uint64_t vblankCount = 0;
    uint64_t lastVblankTimestampNs = 0;
    uint32_t abortedIDs[4]{};
    uint8_t abortedWrite = 0;
    bool hasSubmitted = false;
    bool hasCompleted = false;

    // A cursor swap can complete while an older frame is still in the fence queue.
    // The family's last-completed ID is a high water mark, not a contiguous prefix.
    // Keep exact IDs under fSwapWaitLock. Never evict an older outstanding frame.
    static constexpr unsigned kMaxPending = 64;
    uint32_t pendingIDs[kMaxPending]{};
    unsigned pendingCount = 0;
    bool pendingOverflow = false;

    constexpr bool isPending(uint32_t id) const
    {
        for (unsigned i = 0; i < pendingCount; ++i)
            if (pendingIDs[i] == id)
                return true;
        return false;
    }

    constexpr void forgetPending(uint32_t id)
    {
        for (unsigned i = 0; i < pendingCount; ++i) {
            if (pendingIDs[i] == id) {
                --pendingCount;
                pendingIDs[i] = pendingIDs[pendingCount];
                return;
            }
        }
    }

    constexpr void reset()
    {
        *this = SwapChainTimeline{};
    }

    constexpr void setActiveScanout(uint32_t swapID)
    {
        activeScanoutSwapID = swapID;
    }

    constexpr void setDeferRelbuf(bool enabled)
    {
        deferRelbuf = enabled;
    }

    constexpr bool isAborted(uint32_t swapID) const
    {
        if (!swapID)
            return false;
        for (uint32_t id : abortedIDs) {
            if (id == swapID)
                return true;
        }
        return false;
    }

    constexpr void noteSubmit(uint32_t swapID)
    {
        if (!swapID)
            return;
        for (uint32_t &id : abortedIDs) {
            if (id == swapID)
                id = 0;
        }
        if (deferRelbuf && !isPending(swapID)) {
            if (pendingCount < kMaxPending)
                pendingIDs[pendingCount++] = swapID;
            else
                pendingOverflow = true;  // conservative until all family queues drain
        }
        if (!hasSubmitted || seqAfter(swapID, submittedSwapID)) {
            submittedSwapID = swapID;
            hasSubmitted = true;
        }
    }

    constexpr void rollbackSubmit(uint32_t failedSwapID, uint32_t prevSubmitted, bool prevHadSubmitted)
    {
        forgetPending(failedSwapID);
        if (failedSwapID && hasSubmitted && submittedSwapID == failedSwapID) {
            submittedSwapID = prevSubmitted;
            hasSubmitted = prevHadSubmitted;
        }
    }

    constexpr void syncCompleted(uint32_t familyLastCompleted)
    {
        if (!familyLastCompleted)
            return;
        if (!hasCompleted || seqAfter(familyLastCompleted, completedSwapID)) {
            completedSwapID = familyLastCompleted;
            hasCompleted = true;
        }
        if (!hasSubmitted || seqAfter(completedSwapID, submittedSwapID)) {
            submittedSwapID = completedSwapID;
            hasSubmitted = true;
        }
        for (uint32_t &id : abortedIDs) {
            if (id && seqAtLeast(completedSwapID, id))
                id = 0;
        }
    }

    constexpr void reconcileIdleQueue()
    {
        pendingCount = 0;
        pendingOverflow = false;
        if (hasSubmitted && (!hasCompleted || seqAfter(submittedSwapID, completedSwapID))) {
            completedSwapID = submittedSwapID;
            hasCompleted = true;
        }
        for (uint32_t &id : abortedIDs)
            id = 0;
    }

    // Reconcile swap_cancel / swap_cancel_all / abort_swap_gated removals from kSwapQueueFirst or kFenceQueueFirst,
    // which do not invoke swap_complete_gated or advance kLastCompletedSwap.
    constexpr void onAbortSwap(uint32_t abortedID, bool queueStillActive)
    {
        forgetPending(abortedID);
        if (!queueStillActive) {
            if (hasSubmitted)
                reconcileIdleQueue();
            else if (abortedID)
                syncCompleted(abortedID);
            return;
        }
        if (!abortedID)
            return;
        const uint32_t nextAfterCompleted =
            hasCompleted ? (completedSwapID == UINT32_MAX ? 1u : completedSwapID + 1u) : 0u;
        if (hasCompleted && abortedID == nextAfterCompleted) {
            syncCompleted(abortedID);
            return;
        }
        if (hasSubmitted && abortedID == submittedSwapID) {
            if (!hasCompleted) {
                submittedSwapID = 0;
                hasSubmitted = false;
            } else if (seqAfter(submittedSwapID, completedSwapID)) {
                submittedSwapID = (submittedSwapID == 1u) ? UINT32_MAX : (submittedSwapID - 1u);
            }
            return;
        }
        abortedIDs[abortedWrite++ & 3u] = abortedID;
    }

    constexpr void noteComplete(uint32_t swapID, uint64_t latchTimestampNs = 0)
    {
        forgetPending(swapID);
        if (latchTimestampNs > lastVblankTimestampNs)
            lastVblankTimestampNs = latchTimestampNs;
        syncCompleted(swapID);
    }

    constexpr void noteVblank(uint64_t hwSeq, uint64_t edgeTimestampNs)
    {
        if (hwSeq > vblankCount)
            vblankCount = hwSeq;
        else
            ++vblankCount;
        if (edgeTimestampNs > lastVblankTimestampNs)
            lastVblankTimestampNs = edgeTimestampNs;
    }

    // Linux drivers/gpu/drm/panel/panel-novatek-nt36536.c csot_xn242_modes: cap in-flight wait to 25 ms (3 VBlanks at 120 Hz).
    static constexpr uint64_t computeWaitBudgetNs(uint32_t timeoutMs)
    {
        if (timeoutMs == 0)
            return kMaxInFlightWaitNs;
        const uint64_t requestedNs = static_cast<uint64_t>(timeoutMs) * 1000000ULL;
        return requestedNs < kMaxInFlightWaitNs ? requestedNs : kMaxInFlightWaitNs;
    }

    constexpr WaitDecision evaluate(uint32_t targetSwapID, uint32_t options, uint32_t timeoutMs,
                                    uint64_t entryVblankCount, bool queueActive) const
    {
        WaitDecision out{};
        out.vblankCount = vblankCount;
        out.vblankTimestampNs = lastVblankTimestampNs;

        if (isPowerWaitOption(options)) {
            out.verdict = WaitVerdict::DelegatePowerState;
            return out;
        }

        const bool nonBlocking = (options & kSwapWaitNonBlocking) != 0;
        const uint32_t mode = options & kSwapWaitModeMask;

        if (targetSwapID != 0) {
            // A higher completed ID (including a VBlank snapshot) cannot retire this
            // exact request. Check both release and completion polls before the watermark.
            if (deferRelbuf && queueActive && (isPending(targetSwapID) || pendingOverflow) &&
                !isAborted(targetSwapID)) {
                out.verdict = nonBlocking ? WaitVerdict::NonBlockingBusy : WaitVerdict::BlockForRetirement;
                if (!nonBlocking)
                    out.waitBudgetNs = computeWaitBudgetNs(timeoutMs);
                return out;
            }
            // Zero-copy flip keeps the currently latched surface on DPU scanout for the full frame: defer buffer-release
            // retirement (mode 0) until replaced by the next flip, forcing WindowServer into triple buffering while
            // letting completion queries (mode 1/2) and retired swaps proceed immediately.
            if (deferRelbuf && activeScanoutSwapID != 0 && targetSwapID == activeScanoutSwapID &&
                mode == kSwapWaitBufferReleased && !isAborted(targetSwapID)) {
                if (nonBlocking) {
                    out.verdict = WaitVerdict::NonBlockingBusy;
                    return out;
                }
                out.verdict = WaitVerdict::BlockForRetirement;
                out.waitBudgetNs = computeWaitBudgetNs(timeoutMs);
                return out;
            }
            // Any retired or aborted swapID succeeds at once across all SkyLight option modes and flag bits.
            if ((hasCompleted && seqAtLeast(completedSwapID, targetSwapID)) || isAborted(targetSwapID)) {
                out.verdict = WaitVerdict::CompleteNow;
                return out;
            }
            const bool inFlight = queueActive && (!hasSubmitted || seqAtLeast(submittedSwapID, targetSwapID));
            if (inFlight) {
                if (nonBlocking) {
                    out.verdict = WaitVerdict::NonBlockingBusy;
                    return out;
                }
                out.verdict = WaitVerdict::BlockForRetirement;
                out.waitBudgetNs = computeWaitBudgetNs(timeoutMs);
                return out;
            }
            out.verdict = WaitVerdict::CompleteNow;
            return out;
        }

        const bool pipelineIdle = !queueActive;
        if (mode == kSwapWaitAllCompleted) {
            if (pipelineIdle) {
                out.verdict = WaitVerdict::CompleteNow;
                return out;
            }
            if (nonBlocking) {
                out.verdict = WaitVerdict::NonBlockingBusy;
                return out;
            }
            out.verdict = WaitVerdict::BlockForRetirement;
            out.waitBudgetNs = computeWaitBudgetNs(timeoutMs);
            return out;
        }

        if (mode > kSwapWaitPowerOff) {
            if (nonBlocking) {
                out.verdict = pipelineIdle ? WaitVerdict::CompleteNow : WaitVerdict::NonBlockingBusy;
                return out;
            }
            if (vblankCount > entryVblankCount) {
                out.verdict = WaitVerdict::CompleteNow;
                return out;
            }
            out.verdict = WaitVerdict::BlockForRetirement;
            out.waitBudgetNs = computeWaitBudgetNs(timeoutMs);
            return out;
        }

        out.verdict = WaitVerdict::CompleteNow;
        return out;
    }
};

}  // namespace gopswap
