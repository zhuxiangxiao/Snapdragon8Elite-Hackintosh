/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 Leo Zhang. */
/* Stage C1 UCSI Data-Role Swap (DR-Swap) Broker for piano (SM8750, macOS 27.3).
 *
 * Architectural contract:
 *   PianoPower owns the sole UCSI GLINK mailbox (owner 0x800b) whenever the charging policy is active
 *   (fPolicyOn == 1). PianoUsbHost runs in read-only observation mode and PianoDwc3 owns COM4/COM5/COM6
 *   in device mode until an eligible UFP/dock host loan begins. When a powered USB-C dock or hub powers
 *   VBUS (we sink) and presents as DFP (partner == 1, data == 2), PianoPower's C1 broker emits a
 *   bounded UCSI SET_UOR (0x09, connector 1, DFP bit 0x01 << 23) command ONLY when all safety gates hold:
 *     1. drswap == 1 (machdep.piano_usbc.drswap) and dead-man timer not expired;
 *     2. strict == 1 (machdep.piano_usbc.strict);
 *     3. source == 0 (machdep.piano_usbc.source) AND ReverseVbus (SC8541) is NOT owning/sourcing VBUS
 *        AND connector power direction is NOT sourcing (power != 1);
 *     4. host != 0 (machdep.piano_usbc.host == 1 or 2) and USB2HOST is not held in this epoch;
 *     5. connected partner is a powered DFP/dock role mismatch (valid && connected && power == sink (2)
 *        && partner == DFP (1) / dock mismatch) in the current connector epoch;
 *     6. not already swapped in this connection and not Held for this epoch (retry cap <= 2 per epoch).
 *
 *   On epoch change (detach, partner change, power swap, DSP generation reset, transport revoke) or
 *   lease_s dead-man expiry, any in-flight or backed-off DR-swap is immediately cancelled/reset.
 *
 * Portable: no I/O, no locks, no allocation. Serialized by caller (PianoUsbcRelay.cpp under gLock).
 */
#ifndef PIANO_USBC_DRSWAP_BROKER_H
#define PIANO_USBC_DRSWAP_BROKER_H

#include <stdint.h>
#include "PianoUsbcArbiter.h"

#ifdef __cplusplus
namespace pianousbc {

/* UCSI SET_UOR (0x09) wire encoding per UCSI 1.2 / 2.0 and Ucsi.h */
constexpr uint8_t kUcsiCmdSetUor = 0x09u;
constexpr unsigned kUcsiConnectorPrimary = 1u;
constexpr uint64_t kUcsiUorRoleDfpBit = 1ull << 23;     /* bit 0 of USB Operation Role [25:23] = DFP (host) */
constexpr uint64_t kUcsiUorAcceptSwapsBit = 1ull << 25; /* keep 0: do not invite reverse swap after DFP */

/* CCI status bits (UCSI mailbox offset 4) */
constexpr uint32_t kUcsiCciNotSupported = 1u << 25;
constexpr uint32_t kUcsiCciCancelComplete = 1u << 26;
constexpr uint32_t kUcsiCciResetComplete = 1u << 27;
constexpr uint32_t kUcsiCciBusy = 1u << 28;
constexpr uint32_t kUcsiCciAckComplete = 1u << 29;
constexpr uint32_t kUcsiCciError = 1u << 30;
constexpr uint32_t kUcsiCciCommandComplete = 1u << 31;

/* GET_ERROR_STATUS bmErrorInformation bits (Ucsi.h) */
constexpr uint16_t kUcsiErrUnrecognizedCmd = 1u << 0;
constexpr uint16_t kUcsiErrInvalidConnector = 1u << 1;
constexpr uint16_t kUcsiErrInvalidArg = 1u << 2;
constexpr uint16_t kUcsiErrIncompatiblePartner = 1u << 3;
constexpr uint16_t kUcsiErrCcComm = 1u << 4;
constexpr uint16_t kUcsiErrDeadBattery = 1u << 5;
constexpr uint16_t kUcsiErrNegotiationFailed = 1u << 6;
constexpr uint16_t kUcsiErrOvercurrent = 1u << 7;
constexpr uint16_t kUcsiErrPartnerRejectedSwap = 1u << 9;
constexpr uint16_t kUcsiErrHardReset = 1u << 10;
constexpr uint16_t kUcsiErrPolicyConflict = 1u << 11;
constexpr uint16_t kUcsiErrSwapRejected = 1u << 12;

/* Plan status values stored in PianoUsbcPlan::drswap_state (keep compact for 1-byte field) */
enum class DrSwapState : uint8_t {
    Off = 0,
    Armed = 1,
    InFlight = 2,
    Verifying = 3,
    Swapped = 4,
    Held = 5,
};

enum class DrSwapReason : uint8_t {
    None = 0,
    Disabled,
    PolicyExpired,
    StrictOff,
    SourceConflict,
    ReverseVbusActive,
    HostOff,
    NotConnected,
    NotSink,
    AlreadyHostOrUfp,
    NonDataPartner,
    UcsiNotReady,
    FunctionHeld,
    RetryCap,
    Rejected,
    NotSupported,
    TimedOut,
    EpochChanged,
    VerifyTimeout,
    Cancelled,
};

inline const char *drSwapStateName(DrSwapState s)
{
    switch (s) {
        case DrSwapState::Off: return "off";
        case DrSwapState::Armed: return "armed";
        case DrSwapState::InFlight: return "in-flight";
        case DrSwapState::Verifying: return "verifying";
        case DrSwapState::Swapped: return "swapped";
        case DrSwapState::Held: return "held";
        default: return "?";
    }
}

inline const char *drSwapReasonName(DrSwapReason r)
{
    switch (r) {
        case DrSwapReason::None: return "none";
        case DrSwapReason::Disabled: return "drswap-off";
        case DrSwapReason::PolicyExpired: return "dead-man-expired";
        case DrSwapReason::StrictOff: return "strict-off";
        case DrSwapReason::SourceConflict: return "source-conflict";
        case DrSwapReason::ReverseVbusActive: return "reverse-vbus-active";
        case DrSwapReason::HostOff: return "host-off";
        case DrSwapReason::NotConnected: return "not-connected";
        case DrSwapReason::NotSink: return "not-sink";
        case DrSwapReason::AlreadyHostOrUfp: return "already-ufp-or-host";
        case DrSwapReason::NonDataPartner: return "non-dfp-partner";
        case DrSwapReason::UcsiNotReady: return "ucsi-not-ready";
        case DrSwapReason::FunctionHeld: return "usb2host-held";
        case DrSwapReason::RetryCap: return "epoch-retry-cap";
        case DrSwapReason::Rejected: return "swap-rejected";
        case DrSwapReason::NotSupported: return "not-supported";
        case DrSwapReason::TimedOut: return "timeout";
        case DrSwapReason::EpochChanged: return "epoch-changed";
        case DrSwapReason::VerifyTimeout: return "verify-timeout";
        case DrSwapReason::Cancelled: return "cancelled";
        default: return "?";
    }
}

inline uint64_t makeSetUorDfpControl(unsigned connector = kUcsiConnectorPrimary, bool acceptSwaps = false)
{
    return uint64_t(kUcsiCmdSetUor) |
           (uint64_t(connector & 0x7fu) << 16) |
           kUcsiUorRoleDfpBit |
           (acceptSwaps ? kUcsiUorAcceptSwapsBit : 0ull);
}

inline bool isPermanentUorError(uint16_t err)
{
    const uint16_t perm = kUcsiErrUnrecognizedCmd | kUcsiErrInvalidConnector | kUcsiErrInvalidArg |
                          kUcsiErrIncompatiblePartner | kUcsiErrDeadBattery;
    return (err & perm) != 0;
}

struct DrSwapInputs {
    uint64_t nowMs = 0;
    PianoUsbcPlan plan{};
    PianoUsbcPolicy policy{};
    bool ucsiReady = false;
    bool reverseVbusActive = false; /* true when SC8541 reverse VBUS owns/blocks sink */
    bool bootStrict = false;
    bool bootSource = false;
    bool bootHost = false;
    bool bootDrSwap = false;
    bool allowDockMismatch = true;
};

struct DrSwapCommand {
    bool emit = false;
    bool cancel = false;
    uint64_t token = 0;
    uint64_t epoch = 0;
    uint32_t generation = 0;
    uint64_t control = 0;
};

struct DrSwapCompletion {
    uint64_t token = 0;
    uint64_t epoch = 0;
    uint32_t generation = 0;
    uint32_t cci = 0;
    uint16_t errorBits = 0;
    bool timedOut = false;
    bool cancelled = false;
};

class UsbcDrSwapBroker {
 public:
    static constexpr uint8_t kMaxAttemptsPerEpoch = 2u;
    static constexpr uint32_t kDefaultDebounceMs = 100u;
    static constexpr uint32_t kCommandTimeoutMs = 5000u;
    static constexpr uint32_t kBackoffBaseMs = 1000u;
    static constexpr uint32_t kVerifyTimeoutMs = 2500u;

    explicit UsbcDrSwapBroker(uint32_t debounceMs = kDefaultDebounceMs) : debounceMs_(debounceMs) {}

    void setDebounceMs(uint32_t ms) { debounceMs_ = ms; }

    DrSwapState state() const { return state_; }
    DrSwapReason reason() const { return lastReason_; }
    uint64_t epoch() const { return epoch_; }
    uint32_t generation() const { return generation_; }
    uint8_t epochAttempts() const { return epochAttempts_; }
    uint32_t totalAttempts() const { return totalAttempts_; }
    uint32_t totalSuccesses() const { return totalSuccesses_; }
    uint32_t totalCancellations() const { return totalCancellations_; }
    uint16_t lastError() const { return lastError_; }
    uint64_t activeToken() const { return activeToken_; }
    bool swappedThisConnection() const { return swappedThisConnection_; }

    uint64_t nextDeadlineMs() const
    {
        if (state_ == DrSwapState::Armed) return backoffUntilMs_;
        if (state_ == DrSwapState::InFlight) return inFlightSinceMs_ + kCommandTimeoutMs;
        if (state_ == DrSwapState::Verifying) return verifyUntilMs_;
        return 0;
    }

    void reset()
    {
        *this = UsbcDrSwapBroker(debounceMs_);
    }

    DrSwapCommand step(const DrSwapInputs &in)
    {
        DrSwapCommand out;
        lastNowMs_ = in.nowMs;

        // 1. Handle connector epoch or UCSI owner generation transitions first.
        if (in.plan.epoch != epoch_ || in.plan.generation != generation_) {
            const bool sameGen = in.plan.generation && in.plan.generation == generation_;
            const bool transitionToHost = sameGen && in.plan.valid && in.plan.connected &&
                                          in.plan.power == 2 &&
                                          (in.plan.partner == 2 || in.plan.partner == 4 || in.plan.data == 1);
            if ((state_ == DrSwapState::Verifying || state_ == DrSwapState::InFlight) && transitionToHost) {
                swappedThisConnection_ = true;
                ++totalSuccesses_;
                lastReason_ = DrSwapReason::None;
                state_ = DrSwapState::Swapped;
                activeToken_ = 0;
            } else {
                if (state_ == DrSwapState::InFlight || state_ == DrSwapState::Armed || state_ == DrSwapState::Verifying) {
                    if (state_ == DrSwapState::InFlight) {
                        out.cancel = true;
                        out.token = activeToken_;
                        out.epoch = epoch_;
                        out.generation = generation_;
                    }
                    ++totalCancellations_;
                }
                if (in.plan.generation != generation_ || !in.plan.valid || !in.plan.connected) {
                    swappedThisConnection_ = false;
                }
                state_ = swappedThisConnection_ ? DrSwapState::Swapped : DrSwapState::Off;
                lastReason_ = DrSwapReason::EpochChanged;
                activeToken_ = 0;
            }
            epoch_ = in.plan.epoch;
            generation_ = in.plan.generation;
            epochAttempts_ = 0;
            lastError_ = 0;
            backoffUntilMs_ = 0;
            inFlightSinceMs_ = 0;
            verifyUntilMs_ = 0;
            armedSinceMs_ = 0;
            if (out.cancel) {
                return out;
            }
        }

        // 2. Evaluate policy switches (dead-man expiry clears function switches).
        const bool drswapOn = !in.policy.expired &&
                              policyGet(in.policy, PIANO_USBC_SW_DRSWAP, in.bootDrSwap ? 1 : 0) != 0;
        const bool strictOn = policyGet(in.policy, PIANO_USBC_SW_STRICT, in.bootStrict ? 1 : 0) != 0;
        const int32_t sourceSw = policyGet(in.policy, PIANO_USBC_SW_SOURCE, in.bootSource ? 1 : 0);
        const int32_t hostSw = policyGet(in.policy, PIANO_USBC_SW_HOST, in.bootHost ? 1 : 0);

        if (in.policy.expired) {
            return cancelToIdle(out, DrSwapReason::PolicyExpired, false);
        }
        if (!drswapOn) {
            return cancelToIdle(out, DrSwapReason::Disabled, false);
        }
        if (!strictOn) {
            return cancelToIdle(out, DrSwapReason::StrictOff, false);
        }
        if (sourceSw != 0 || in.plan.power == 1) {
            return cancelToIdle(out, DrSwapReason::SourceConflict, false);
        }
        if (in.reverseVbusActive) {
            return cancelToIdle(out, DrSwapReason::ReverseVbusActive, false);
        }
        if (hostSw == 0) {
            return cancelToIdle(out, DrSwapReason::HostOff, false);
        }
        if ((in.plan.held & PIANO_USBC_FN_USB2HOST) != 0) {
            return cancelToIdle(out, DrSwapReason::FunctionHeld, false);
        }
        if (!in.ucsiReady || !in.plan.valid || !in.plan.generation || !in.plan.epoch) {
            return cancelToIdle(out, DrSwapReason::UcsiNotReady, false);
        }
        if (!in.plan.connected) {
            swappedThisConnection_ = false;
            return cancelToIdle(out, DrSwapReason::NotConnected, false);
        }
        if (in.plan.power != 2) {
            return cancelToIdle(out, DrSwapReason::NotSink, false);
        }

        // Already in UFP partner / host data role: no swap needed.
        if (in.plan.partner == 2 || in.plan.partner == 4 || in.plan.data == 1) {
            if (state_ == DrSwapState::InFlight || state_ == DrSwapState::Verifying) {
                swappedThisConnection_ = true;
                ++totalSuccesses_;
                activeToken_ = 0;
            }
            if (swappedThisConnection_) {
                state_ = DrSwapState::Swapped;
                lastReason_ = DrSwapReason::None;
                return out;
            }
            return cancelToIdle(out, DrSwapReason::AlreadyHostOrUfp, false);
        }

        // Only trigger on sink + DFP partner (or dock role mismatch with data == 2).
        const bool dockMismatch = in.allowDockMismatch &&
                                  (in.plan.dp_svid || in.plan.mux == 2 || in.plan.mux == 3) &&
                                  in.plan.data == 2;
        const bool dfpPartner = (in.plan.partner == 1) && (in.plan.data == 2 || in.plan.data == 0);
        if (!dfpPartner && !dockMismatch) {
            return cancelToIdle(out, DrSwapReason::NonDataPartner, false);
        }

        // 3. Respect swapped / held / per-epoch retry cap.
        if (swappedThisConnection_) {
            state_ = DrSwapState::Swapped;
            lastReason_ = DrSwapReason::None;
            return out;
        }
        if (state_ == DrSwapState::Held) {
            return out;
        }
        if (epochAttempts_ >= kMaxAttemptsPerEpoch) {
            state_ = DrSwapState::Held;
            lastReason_ = DrSwapReason::RetryCap;
            return out;
        }

        // 4. Advance active in-flight or verifying timers.
        if (state_ == DrSwapState::InFlight) {
            if (in.nowMs >= inFlightSinceMs_ && in.nowMs - inFlightSinceMs_ >= kCommandTimeoutMs) {
                out.cancel = true;
                out.token = activeToken_;
                out.epoch = epoch_;
                out.generation = generation_;
                activeToken_ = 0;
                lastReason_ = DrSwapReason::TimedOut;
                if (epochAttempts_ >= kMaxAttemptsPerEpoch) {
                    state_ = DrSwapState::Held;
                } else {
                    state_ = DrSwapState::Armed;
                    backoffUntilMs_ = in.nowMs + uint64_t(kBackoffBaseMs) * epochAttempts_;
                }
            }
            return out;
        }
        if (state_ == DrSwapState::Verifying) {
            if (in.nowMs >= verifyUntilMs_) {
                lastReason_ = DrSwapReason::VerifyTimeout;
                if (epochAttempts_ >= kMaxAttemptsPerEpoch) {
                    state_ = DrSwapState::Held;
                } else {
                    state_ = DrSwapState::Armed;
                    backoffUntilMs_ = in.nowMs + uint64_t(kBackoffBaseMs) * epochAttempts_;
                }
            }
            return out;
        }

        // 5. Arm and emit bounded SET_UOR command.
        if (state_ == DrSwapState::Off) {
            state_ = DrSwapState::Armed;
            armedSinceMs_ = in.nowMs;
            lastReason_ = DrSwapReason::None;
            const uint64_t debounced = in.nowMs + debounceMs_;
            if (backoffUntilMs_ < debounced) backoffUntilMs_ = debounced;
        }
        if (state_ == DrSwapState::Armed && in.nowMs >= backoffUntilMs_) {
            ++epochAttempts_;
            ++totalAttempts_;
            activeToken_ = ++nextToken_;
            inFlightSinceMs_ = in.nowMs;
            state_ = DrSwapState::InFlight;
            lastReason_ = DrSwapReason::None;
            out.emit = true;
            out.token = activeToken_;
            out.epoch = epoch_;
            out.generation = generation_;
            out.control = makeSetUorDfpControl(kUcsiConnectorPrimary, false);
        }
        return out;
    }

    void complete(const DrSwapCompletion &c, uint64_t nowMs)
    {
        lastNowMs_ = nowMs;
        if (state_ != DrSwapState::InFlight || c.token == 0 || c.token != activeToken_ ||
            c.epoch != epoch_ || c.generation != generation_) {
            return; // Ignore stale completion from cancelled/old epoch.
        }
        activeToken_ = 0;
        if (c.cancelled) {
            state_ = DrSwapState::Off;
            lastReason_ = DrSwapReason::Cancelled;
            ++totalCancellations_;
            return;
        }
        if (c.timedOut) {
            lastReason_ = DrSwapReason::TimedOut;
            if (epochAttempts_ >= kMaxAttemptsPerEpoch) {
                state_ = DrSwapState::Held;
            } else {
                state_ = DrSwapState::Armed;
                backoffUntilMs_ = nowMs + uint64_t(kBackoffBaseMs) * epochAttempts_;
            }
            return;
        }
        if (!(c.cci & kUcsiCciCommandComplete)) {
            lastReason_ = DrSwapReason::Rejected;
            if (epochAttempts_ >= kMaxAttemptsPerEpoch) {
                state_ = DrSwapState::Held;
            } else {
                state_ = DrSwapState::Armed;
                backoffUntilMs_ = nowMs + uint64_t(kBackoffBaseMs) * epochAttempts_;
            }
            return;
        }
        if (c.cci & kUcsiCciNotSupported) {
            state_ = DrSwapState::Held;
            lastReason_ = DrSwapReason::NotSupported;
            lastError_ = 0;
            return;
        }
        if (c.cci & kUcsiCciError) {
            lastError_ = c.errorBits;
            if (isPermanentUorError(c.errorBits) || epochAttempts_ >= kMaxAttemptsPerEpoch) {
                state_ = DrSwapState::Held;
                lastReason_ = isPermanentUorError(c.errorBits) ? DrSwapReason::Rejected : DrSwapReason::RetryCap;
            } else {
                state_ = DrSwapState::Armed;
                lastReason_ = DrSwapReason::Rejected;
                backoffUntilMs_ = nowMs + uint64_t(kBackoffBaseMs) * epochAttempts_;
            }
            return;
        }
        // Clean COMMAND_COMPLETE: await GET_CONNECTOR_STATUS / epoch bump confirming UFP role.
        state_ = DrSwapState::Verifying;
        verifyUntilMs_ = nowMs + kVerifyTimeoutMs;
        lastError_ = 0;
        lastReason_ = DrSwapReason::None;
    }

 private:
    DrSwapCommand cancelToIdle(DrSwapCommand &out, DrSwapReason why, bool preserveHeld)
    {
        if (state_ == DrSwapState::InFlight) {
            out.cancel = true;
            out.token = activeToken_;
            out.epoch = epoch_;
            out.generation = generation_;
            activeToken_ = 0;
            ++totalCancellations_;
        } else if (state_ == DrSwapState::Armed || state_ == DrSwapState::Verifying) {
            ++totalCancellations_;
        }
        if (!(preserveHeld && state_ == DrSwapState::Held)) {
            state_ = DrSwapState::Off;
        }
        backoffUntilMs_ = 0;
        inFlightSinceMs_ = 0;
        verifyUntilMs_ = 0;
        armedSinceMs_ = 0;
        lastReason_ = why;
        return out;
    }

    uint32_t debounceMs_ = kDefaultDebounceMs;
    DrSwapState state_ = DrSwapState::Off;
    DrSwapReason lastReason_ = DrSwapReason::None;
    uint64_t epoch_ = 0;
    uint32_t generation_ = 0;
    uint8_t epochAttempts_ = 0;
    uint32_t totalAttempts_ = 0;
    uint32_t totalSuccesses_ = 0;
    uint32_t totalCancellations_ = 0;
    uint16_t lastError_ = 0;
    uint64_t nextToken_ = 0;
    uint64_t activeToken_ = 0;
    uint64_t armedSinceMs_ = 0;
    uint64_t backoffUntilMs_ = 0;
    uint64_t inFlightSinceMs_ = 0;
    uint64_t verifyUntilMs_ = 0;
    uint64_t lastNowMs_ = 0;
    bool swappedThisConnection_ = false;
};

} // namespace pianousbc
#endif
#endif
