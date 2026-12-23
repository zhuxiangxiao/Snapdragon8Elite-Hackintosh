/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests (C++17 + ASan/UBSan) for Stage C1 UsbcDrSwapBroker and end-to-end
 * handoff invariants: PianoDwc3 (UsbHandoff) <-> ControllerLoan <-> PianoUsbHost <->
 * PianoDp + ReverseVbus (SC8541).
 */

#include "UsbcDrSwapBroker.h"
#include "PianoUsbcArbiter.h"
#include "PianoUsbComboLease.h"
#include "ControllerLoan.h"
#include "UsbHandoff.h"
#include "ReverseVbus.h"

#include <cstdio>
#include <cstring>

using namespace pianousbc;
using namespace pianousbhost;
using namespace pianousb;
using namespace pianopower;

static unsigned gChecks = 0;
static unsigned gFailures = 0;

#define CHECK(expr)                                                                 \
    do {                                                                            \
        ++gChecks;                                                                  \
        if (!(expr)) {                                                              \
            if (++gFailures <= 30) {                                                \
                std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
            }                                                                       \
        }                                                                           \
    } while (0)

enum Partner : uint8_t {
    kNone = 0,
    kDfp = 1,
    kUfp = 2,
    kCable = 3,
    kCableUfp = 4,
    kDebug = 5,
    kAudio = 6,
};

static PianoUsbcObservation makeObs(uint32_t gen, uint64_t nowMs, bool ready, bool connected,
                                    uint8_t partner, bool provider, bool usb)
{
    PianoUsbcObservation s{};
    s.version = PIANO_USBC_OBSERVATION_VERSION;
    s.owned = 1;
    s.ready = ready ? 1u : 0u;
    s.valid = ready ? 1u : 0u;
    s.generation = gen;
    s.updated_ms = nowMs;
    s.expires_ms = nowMs + 15000u;
    s.connector = 1;
    s.status_bytes = 16;
    uint32_t w = 0;
    if (connected) {
        w |= (1u << 19) | (uint32_t(partner) << 29) | (usb ? (1u << 21) : 0u);
        if (provider) w |= (1u << 20);
    }
    std::memcpy(s.status, &w, sizeof(w));
    return s;
}

static void makePan(uint8_t out[32], uint8_t mux, uint8_t orientation, uint8_t pin, bool hpd)
{
    std::memset(out, 0, 32);
    const uint32_t owner = 0x800cu;
    const uint32_t type = 1u;
    const uint32_t op = 0x16u | (pin ? (0xff01u << 16) : 0u);
    std::memcpy(out, &owner, 4);
    std::memcpy(out + 4, &type, 4);
    std::memcpy(out + 8, &op, 4);
    out[12] = 0;
    out[13] = orientation;
    out[14] = mux;
    out[20] = uint8_t(pin | (hpd ? 0x40u : 0u));
}

/* Minimal bit-banged I2C slave simulator for SC8541 (0x6a) to exercise ReverseVbus directly. */
struct FakeSc8541Bus {
    uint8_t regs[256]{};
    bool sdaOut = true;
    bool sclOut = true;
    bool slaveSdaLow = false;
    bool prevSda = true;
    bool prevScl = true;
    enum State { Idle, Addr, Reg, WriteData, ReadData } st = Idle;
    uint8_t shift = 0;
    uint8_t bits = 0;
    uint8_t ptr = 0;
    bool ackPhase = false;
    bool driveAckOnNextFall = false;
    bool rwRead = false;

    FakeSc8541Bus()
    {
        regs[PIANO_CP_REG_DEVICE] = PIANO_CP_DEVICE_ID;
        regs[ReverseVbus::kGate] = 0;
    }

    static void cbSda(void *ctx, bool release)
    {
        auto *b = static_cast<FakeSc8541Bus *>(ctx);
        const bool oldSda = b->lineSda();
        b->sdaOut = release;
        const bool newSda = b->lineSda();
        if (b->lineScl()) {
            if (oldSda && !newSda) { /* START / repeated START */
                b->st = Addr;
                b->bits = 0;
                b->shift = 0;
                b->ackPhase = false;
                b->driveAckOnNextFall = false;
                b->slaveSdaLow = false;
            } else if (!oldSda && newSda) { /* STOP */
                b->st = Idle;
                b->ackPhase = false;
                b->driveAckOnNextFall = false;
                b->slaveSdaLow = false;
            }
        }
        b->prevSda = newSda;
    }

    static void cbScl(void *ctx, bool release)
    {
        auto *b = static_cast<FakeSc8541Bus *>(ctx);
        const bool oldScl = b->prevScl;
        b->sclOut = release;
        const bool newScl = b->lineScl();
        if (!oldScl && newScl) { /* rising edge: sample bit or process 9th ACK clock */
            if (!b->ackPhase) {
                if (b->st == Addr || b->st == Reg || b->st == WriteData) {
                    b->shift = uint8_t((b->shift << 1) | (b->lineSda() ? 1u : 0u));
                    if (++b->bits == 8) {
                        b->ackPhase = true;
                        b->driveAckOnNextFall = (b->st != Addr) || ((b->shift >> 1) == PIANO_CP_ADDRESS);
                    }
                } else if (b->st == ReadData) {
                    if (++b->bits == 8) {
                        b->ackPhase = true;
                    }
                }
            } else {
                b->ackPhase = false;
                if (b->st == Addr) {
                    const uint8_t addr = b->shift >> 1;
                    b->rwRead = (b->shift & 1u) != 0;
                    if (addr == PIANO_CP_ADDRESS) {
                        b->st = b->rwRead ? ReadData : Reg;
                        b->bits = 0;
                        b->shift = b->rwRead ? b->regs[b->ptr] : 0;
                    } else {
                        b->st = Idle;
                    }
                } else if (b->st == Reg) {
                    b->ptr = b->shift;
                    b->st = WriteData;
                    b->bits = 0;
                    b->shift = 0;
                } else if (b->st == WriteData) {
                    b->regs[b->ptr] = b->shift;
                    ++b->ptr;
                    b->bits = 0;
                    b->shift = 0;
                } else if (b->st == ReadData) {
                    if (!b->lineSda()) {
                        ++b->ptr;
                        b->bits = 0;
                        b->shift = b->regs[b->ptr];
                    } else {
                        b->st = Idle;
                    }
                }
            }
        } else if (oldScl && !newScl) { /* falling edge: update slave SDA */
            b->slaveSdaLow = false;
            if (b->driveAckOnNextFall) {
                b->driveAckOnNextFall = false;
                b->slaveSdaLow = true;
            } else if (b->st == ReadData && !b->ackPhase) {
                b->slaveSdaLow = ((b->shift >> 7) & 1u) == 0;
                b->shift <<= 1;
            }
        }
        b->prevScl = newScl;
    }

    static bool cbReadSda(void *ctx) { return static_cast<FakeSc8541Bus *>(ctx)->lineSda(); }
    static bool cbReadScl(void *ctx) { return static_cast<FakeSc8541Bus *>(ctx)->lineScl(); }
    static void cbDelayUs(void *, unsigned) {}

    bool lineSda() const { return sdaOut && !slaveSdaLow; }
    bool lineScl() const { return sclOut; }

    I2cIo io()
    {
        return I2cIo{this, cbSda, cbScl, cbReadSda, cbReadScl, cbDelayUs};
    }
};

static void testTriggerMatrix()
{
    PolicyStore store;
    Arbiter arb;
    UsbcDrSwapBroker broker(100);
    uint64_t now = 1000;

    /* Connected powered DFP partner (sink + DFP, e.g. dock before DR-swap) */
    arb.ucsi(makeObs(1, now, true, true, kDfp, false, true), now);
    CHECK(arb.plan().connected == 1);
    CHECK(arb.plan().power == 2);
    CHECK(arb.plan().partner == kDfp);
    CHECK(arb.plan().data == 2);

    auto makeIn = [&](uint64_t t, bool revActive = false, bool ucsiReady = true) {
        DrSwapInputs in;
        in.nowMs = t;
        in.plan = arb.plan();
        in.policy = store.snapshot(t);
        in.ucsiReady = ucsiReady;
        in.reverseVbusActive = revActive;
        return in;
    };

    /* 1. drswap=0 -> Off */
    store.write(PIANO_USBC_SW_STRICT, 1, now);
    store.write(PIANO_USBC_SW_HOST, 1, now);
    store.write(PIANO_USBC_SW_SOURCE, 0, now);
    auto cmd = broker.step(makeIn(now + 200));
    CHECK(!cmd.emit && !cmd.cancel);
    CHECK(broker.state() == DrSwapState::Off);
    CHECK(broker.reason() == DrSwapReason::Disabled);

    /* 2. Enable drswap=1, verify strict=0 blocks */
    store.write(PIANO_USBC_SW_DRSWAP, 1, now);
    store.write(PIANO_USBC_SW_STRICT, 0, now);
    cmd = broker.step(makeIn(now + 200));
    CHECK(!cmd.emit && broker.state() == DrSwapState::Off && broker.reason() == DrSwapReason::StrictOff);

    /* 3. strict=1, source=1 blocks */
    store.write(PIANO_USBC_SW_STRICT, 1, now);
    store.write(PIANO_USBC_SW_SOURCE, 1, now);
    cmd = broker.step(makeIn(now + 200));
    CHECK(!cmd.emit && broker.state() == DrSwapState::Off && broker.reason() == DrSwapReason::SourceConflict);

    /* 4. source=0, reverseVbusActive=true blocks */
    store.write(PIANO_USBC_SW_SOURCE, 0, now);
    cmd = broker.step(makeIn(now + 200, true));
    CHECK(!cmd.emit && broker.state() == DrSwapState::Off && broker.reason() == DrSwapReason::ReverseVbusActive);

    /* 5. host=0 blocks */
    store.write(PIANO_USBC_SW_HOST, 0, now);
    cmd = broker.step(makeIn(now + 200));
    CHECK(!cmd.emit && broker.state() == DrSwapState::Off && broker.reason() == DrSwapReason::HostOff);
    store.write(PIANO_USBC_SW_HOST, 1, now);

    /* 6. Already UFP or cable+UFP must NOT emit SET_UOR */
    arb.ucsi(makeObs(1, now + 210, true, true, kUfp, false, true), now + 210);
    cmd = broker.step(makeIn(now + 500));
    CHECK(!cmd.emit && broker.state() == DrSwapState::Off && broker.reason() == DrSwapReason::AlreadyHostOrUfp);

    /* 7. Non-data debug/audio partner must NOT emit SET_UOR */
    arb.ucsi(makeObs(1, now + 510, true, true, kDebug, false, false), now + 510);
    cmd = broker.step(makeIn(now + 800));
    CHECK(!cmd.emit && broker.state() == DrSwapState::Off && broker.reason() == DrSwapReason::NonDataPartner);

    /* 8. Provider power=1 must NOT emit SET_UOR */
    arb.ucsi(makeObs(1, now + 810, true, true, kDfp, true, true), now + 810);
    cmd = broker.step(makeIn(now + 1000));
    CHECK(!cmd.emit && broker.state() == DrSwapState::Off && broker.reason() == DrSwapReason::SourceConflict);

    /* 9. Held USB2HOST blocks drswap */
    arb.ucsi(makeObs(1, now + 1010, true, true, kDfp, false, true), now + 1010);
    arb.report(PIANO_USBC_FN_USB2HOST, arb.epoch(), PIANO_USBC_HOLDER_HELD, 1);
    cmd = broker.step(makeIn(now + 1300));
    CHECK(!cmd.emit && broker.state() == DrSwapState::Off && broker.reason() == DrSwapReason::FunctionHeld);

    /* 10. Clean sink + DFP triggers after 100 ms debounce with exact SET_UOR control word */
    arb.ucsi(makeObs(2, now + 1400, true, true, kDfp, false, true), now + 1400); /* new generation clears hold */
    cmd = broker.step(makeIn(now + 1400));
    CHECK(!cmd.emit && broker.state() == DrSwapState::Armed);
    CHECK(broker.nextDeadlineMs() == now + 1500);
    cmd = broker.step(makeIn(now + 1499));
    CHECK(!cmd.emit && broker.state() == DrSwapState::Armed);
    cmd = broker.step(makeIn(now + 1500));
    CHECK(cmd.emit && !cmd.cancel);
    CHECK(cmd.control == 0x00810009ull);
    CHECK(cmd.control == makeSetUorDfpControl(1, false));
    CHECK(broker.state() == DrSwapState::InFlight);
    CHECK(broker.epochAttempts() == 1);
    CHECK(broker.totalAttempts() == 1);
}

static void testRetriesErrorsAndEpochCaps()
{
    PolicyStore store;
    Arbiter arb;
    UsbcDrSwapBroker broker(50);
    uint64_t now = 2000;

    store.write(PIANO_USBC_SW_STRICT, 1, now);
    store.write(PIANO_USBC_SW_HOST, 1, now);
    store.write(PIANO_USBC_SW_SOURCE, 0, now);
    store.write(PIANO_USBC_SW_DRSWAP, 1, now);
    arb.ucsi(makeObs(10, now, true, true, kDfp, false, true), now);

    auto runStep = [&](uint64_t t) {
        DrSwapInputs in;
        in.nowMs = t;
        in.plan = arb.plan();
        in.policy = store.snapshot(t);
        in.ucsiReady = true;
        return broker.step(in);
    };

    /* Attempt 1 -> transient CC error -> 1000 ms backoff -> Attempt 2 -> error -> Held (cap 2) */
    CHECK(!runStep(now).emit);
    auto cmd1 = runStep(now + 50);
    CHECK(cmd1.emit && broker.epochAttempts() == 1);

    /* Stale token/epoch/gen completions must be ignored cleanly */
    broker.complete(DrSwapCompletion{cmd1.token + 99, cmd1.epoch, cmd1.generation, kUcsiCciCommandComplete, 0, false, false}, now + 60);
    broker.complete(DrSwapCompletion{cmd1.token, cmd1.epoch + 1, cmd1.generation, kUcsiCciCommandComplete, 0, false, false}, now + 60);
    CHECK(broker.state() == DrSwapState::InFlight);

    /* Real failure for Attempt 1 */
    broker.complete(DrSwapCompletion{cmd1.token, cmd1.epoch, cmd1.generation, kUcsiCciCommandComplete | kUcsiCciError, kUcsiErrCcComm, false, false}, now + 100);
    CHECK(broker.state() == DrSwapState::Armed);
    CHECK(broker.reason() == DrSwapReason::Rejected);
    CHECK(broker.lastError() == kUcsiErrCcComm);
    CHECK(broker.nextDeadlineMs() == now + 1100);
    CHECK(!runStep(now + 1099).emit);

    auto cmd2 = runStep(now + 1100);
    CHECK(cmd2.emit && cmd2.token != cmd1.token);
    CHECK(broker.epochAttempts() == 2);

    /* Attempt 2 fails with partner rejected -> RetryCap Hold (<= 2 per epoch) */
    broker.complete(DrSwapCompletion{cmd2.token, cmd2.epoch, cmd2.generation, kUcsiCciCommandComplete | kUcsiCciError, kUcsiErrPartnerRejectedSwap, false, false}, now + 1200);
    CHECK(broker.state() == DrSwapState::Held);
    CHECK(broker.reason() == DrSwapReason::RetryCap);
    CHECK(!runStep(now + 50000).emit);
    CHECK(broker.totalAttempts() == 2);

    /* Next epoch (disconnect then reconnect) resets per-epoch attempt counter */
    arb.ucsi(makeObs(10, now + 50100, true, false, kNone, false, false), now + 50100);
    CHECK(!runStep(now + 50100).emit);
    CHECK(broker.state() == DrSwapState::Off);
    arb.ucsi(makeObs(10, now + 50200, true, true, kDfp, false, true), now + 50200);
    CHECK(!runStep(now + 50200).emit);
    auto cmd3 = runStep(now + 50250);
    CHECK(cmd3.emit && broker.epochAttempts() == 1);

    /* NOT_SUPPORTED immediately holds without wasting attempt 2 */
    broker.complete(DrSwapCompletion{cmd3.token, cmd3.epoch, cmd3.generation, kUcsiCciCommandComplete | kUcsiCciNotSupported, 0, false, false}, now + 50300);
    CHECK(broker.state() == DrSwapState::Held);
    CHECK(broker.reason() == DrSwapReason::NotSupported);
    CHECK(!runStep(now + 60000).emit);

    /* Timeout escalation + cancel emission */
    arb.ucsi(makeObs(11, now + 61000, true, true, kDfp, false, true), now + 61000);
    CHECK(!runStep(now + 61000).emit);
    auto cmd4 = runStep(now + 61050);
    CHECK(cmd4.emit);
    auto toCmd = runStep(now + 61050 + UsbcDrSwapBroker::kCommandTimeoutMs);
    CHECK(toCmd.cancel && !toCmd.emit && toCmd.token == cmd4.token);
    CHECK(broker.state() == DrSwapState::Armed);
    CHECK(broker.reason() == DrSwapReason::TimedOut);

    /* Verify-timeout retry, then clean UFP swap! */
    auto cmd5 = runStep(now + 61050 + UsbcDrSwapBroker::kCommandTimeoutMs + 1000);
    CHECK(cmd5.emit && broker.epochAttempts() == 2);
    broker.complete(DrSwapCompletion{cmd5.token, cmd5.epoch, cmd5.generation, kUcsiCciCommandComplete | kUcsiCciAckComplete, 0, false, false}, now + 68000);
    CHECK(broker.state() == DrSwapState::Verifying);

    /* Simulate UCSI partner transition to UFP (sink + UFP = powered dock after swap) */
    arb.ucsi(makeObs(11, now + 68100, true, true, kUfp, false, true), now + 68100);
    auto doneCmd = runStep(now + 68100);
    CHECK(!doneCmd.emit && !doneCmd.cancel);
    CHECK(broker.state() == DrSwapState::Swapped);
    CHECK(broker.swappedThisConnection());
    CHECK(broker.totalSuccesses() == 1);
}

static void testDeadManAndEpochCancellation()
{
    PolicyStore store;
    Arbiter arb;
    UsbcDrSwapBroker broker(0);
    uint64_t now = 10000;

    store.write(PIANO_USBC_SW_STRICT, 1, now);
    store.write(PIANO_USBC_SW_HOST, 1, now);
    store.write(PIANO_USBC_SW_SOURCE, 0, now);
    store.write(PIANO_USBC_SW_DRSWAP, 1, now);
    store.write(PIANO_USBC_SW_LEASE_S, 10, now); /* 10s dead-man */

    arb.ucsi(makeObs(1, now, true, true, kDfp, false, true), now);
    DrSwapInputs in;
    in.nowMs = now;
    in.plan = arb.plan();
    in.policy = store.snapshot(now);
    in.ucsiReady = true;
    auto cmd = broker.step(in);
    CHECK(cmd.emit && broker.state() == DrSwapState::InFlight);

    /* Dead-man expires mid-flight -> MUST immediately cancel & clear! */
    const uint64_t expiredAt = now + 10001;
    in.nowMs = expiredAt;
    in.policy = store.snapshot(expiredAt);
    CHECK(in.policy.expired == 1);
    auto cancelCmd = broker.step(in);
    CHECK(cancelCmd.cancel && !cancelCmd.emit && cancelCmd.token == cmd.token);
    CHECK(broker.state() == DrSwapState::Off);
    CHECK(broker.reason() == DrSwapReason::PolicyExpired);
    CHECK(broker.totalCancellations() >= 1);

    /* Epoch change mid-flight (partner unplugged) also cancels cleanly */
    store.renew(expiredAt + 100);
    in.nowMs = expiredAt + 100;
    in.policy = store.snapshot(in.nowMs);
    cmd = broker.step(in);
    CHECK(cmd.emit && broker.state() == DrSwapState::InFlight);

    arb.ucsi(makeObs(1, in.nowMs + 20, true, false, kNone, false, false), in.nowMs + 20);
    in.nowMs += 20;
    in.plan = arb.plan();
    cancelCmd = broker.step(in);
    CHECK(cancelCmd.cancel && cancelCmd.token == cmd.token);
    CHECK(broker.state() == DrSwapState::Off);
    CHECK(broker.reason() == DrSwapReason::EpochChanged);
}

static void testFullStackHandoffAndReverseVbus()
{
    PolicyStore store;
    Arbiter arb;
    UsbcDrSwapBroker broker(50);
    PianoUsbComboLease lease;
    ControllerLoan loan;
    volatile uint32_t dwc3Pending = kAskState;
    volatile uint32_t dwc3State = kHoDevice;
    FakeSc8541Bus scBus;
    auto i2cIo = scBus.io();
    I2cBus bus(i2cIo);
    ReverseVbus rev;
    uint64_t now = 100000;

    store.write(PIANO_USBC_SW_LEASE_S, 30, now);
    store.write(PIANO_USBC_SW_STRICT, 1, now);
    store.write(PIANO_USBC_SW_SINKHOST, 1, now);
    store.write(PIANO_USBC_SW_HOST, 2, now);
    store.write(PIANO_USBC_SW_HOST_DEADLINE_S, 60, now);
    store.write(PIANO_USBC_SW_DP, 3, now);
    store.write(PIANO_USBC_SW_DRSWAP, 1, now);

    /* Case 1: Powered Dock connects as sink + DFP, Pin D (mux=3) + HPD=1. */
    arb.ucsi(makeObs(5, now, true, true, kDfp, false, true), now);
    uint8_t panBuf[32];
    makePan(panBuf, 3, 0, 4 /* Pin D */, true);
    CHECK(arb.pan(panBuf, sizeof(panBuf), now + 10));
    arb.refresh(lease.word(), store.snapshot(now + 10));

    /* USB2HOST is NOT admitted before DR-swap, whereas DP is already admitted! */
    CHECK(!(arb.plan().admitted & PIANO_USBC_FN_USB2HOST));
    CHECK((arb.plan().admitted & PIANO_USBC_FN_DP) != 0);
    CHECK(dwc3State == kHoDevice); /* COM4/COM5/COM6 stays on PianoDwc3 */

    /* DP2 claims combo lease BEFORE USB2HOST starts */
    CHECK(lease.claimDp(false, false));

    /* ReverseVbus is idle and permits sink */
    ReverseVbus::Inputs revIdle{};
    rev.step(bus, revIdle);
    CHECK(!rev.ownsHardware() && !rev.blocksSink() && rev.safeForSleep());

    /* Broker debounces 50 ms then fires SET_UOR */
    DrSwapInputs in{now + 100, arb.plan(), store.snapshot(now + 100), true, rev.blocksSink(), false, false, false, false, true};
    auto cmd = broker.step(in);
    CHECK(!cmd.emit && broker.state() == DrSwapState::Armed);
    in.nowMs = now + 150;
    in.policy = store.snapshot(in.nowMs);
    cmd = broker.step(in);
    CHECK(cmd.emit && cmd.control == 0x00810009ull);
    broker.complete(DrSwapCompletion{cmd.token, cmd.epoch, cmd.generation, kUcsiCciCommandComplete, 0, false, false}, now + 180);

    /* UCSI commits UFP role (sink + UFP), new epoch requires fresh PAN on that epoch */
    arb.ucsi(makeObs(5, now + 200, true, true, kUfp, false, true), now + 200);
    CHECK(arb.pan(panBuf, sizeof(panBuf), now + 205));
    in.nowMs = now + 210;
    in.plan = arb.plan();
    in.policy = store.snapshot(in.nowMs);
    CHECK(!broker.step(in).emit && broker.state() == DrSwapState::Swapped);
    arb.reportDrSwap(arb.epoch(), uint8_t(broker.state()), broker.epochAttempts(), broker.lastError());
    CHECK((arb.plan().admitted & PIANO_USBC_FN_USB2HOST) != 0);
    CHECK((arb.plan().admitted & PIANO_USBC_FN_DP) != 0);

    /* Hand off DWC3 controller cleanly from PianoDwc3 -> PianoUsbHost alongside DP2 */
    CHECK(handoffReplaceAsk(dwc3Pending, kAskState, kAskRelease));
    CHECK(handoffDecide(dwc3State, dwc3Pending) == HandoffDo::release);
    dwc3Pending = kReleaseInFlight;
    CHECK(handoffReportedState(dwc3Pending, dwc3State) == kHoReleasing);
    dwc3State = kHoReleased;
    dwc3Pending = kAskState;
    CHECK(handoffCoreFree(true, dwc3State));
    CHECK(loan.begin(now + 170, 60000, false));
    CHECK(lease.claimUsb2Host());
    loan.started();
    CHECK(loan.phase == LoanPhase::host);
    CHECK((lease.word() & (PianoUsbComboLease::kDp | PianoUsbComboLease::kUsb2Host)) ==
          (PianoUsbComboLease::kDp | PianoUsbComboLease::kUsb2Host));

    /* Dead-man expiry after 30 s forces broker off and cleanly reclaims COM4/5/6 to PianoDwc3 */
    const uint64_t tExp = now + 35000;
    const PianoUsbcPolicy pExp = store.snapshot(tExp);
    CHECK(pExp.expired == 1);
    CHECK(policyGet(pExp, PIANO_USBC_SW_HOST, 0) == 0);
    CHECK(policyGet(pExp, PIANO_USBC_SW_DRSWAP, 0) == 0);
    CHECK(policyGet(pExp, PIANO_USBC_SW_DP, 0) == 0);

    in.nowMs = tExp;
    in.policy = pExp;
    broker.step(in);
    CHECK(broker.state() == DrSwapState::Off && broker.reason() == DrSwapReason::PolicyExpired);

    const LoanEnd endWhy = loan.end(tExp, true, true, true, false, false, true, {}, LoanEnd::release);
    CHECK(endWhy == LoanEnd::release);
    CHECK(loan.returning());
    lease.releaseUsb2Host();
    lease.releaseDp(false);
    CHECK(handoffClaimReclaim(dwc3State, dwc3State, kAskReclaim));
    CHECK(dwc3State == kHoReclaiming);
    dwc3State = kHoDevice;
    loan.returned(true, true, true);
    CHECK(loan.phase == LoanPhase::device);

    /* Case 2: SC8541 ReverseVbus hardware sourcing blocks sink + C1 DR-swap completely. */
    store.reset(tExp + 100);
    store.write(PIANO_USBC_SW_STRICT, 1, tExp + 100);
    store.write(PIANO_USBC_SW_HOST, 1, tExp + 100);
    store.write(PIANO_USBC_SW_DRSWAP, 1, tExp + 100);
    ReverseVbus::Inputs revEn{true, true, true, true, false, true, true, true, false, false};
    rev.newRequest();
    rev.step(bus, revEn);
    CHECK(rev.ownsHardware() && rev.permits() && rev.blocksSink());
    arb.ucsi(makeObs(6, tExp + 200, true, true, kDfp, false, true), tExp + 200);
    in.nowMs = tExp + 400;
    in.plan = arb.plan();
    in.policy = store.snapshot(in.nowMs);
    in.reverseVbusActive = rev.blocksSink();
    CHECK(!broker.step(in).emit);
    CHECK(broker.reason() == DrSwapReason::ReverseVbusActive);

    /* Cleanup SC8541 */
    ReverseVbus::Inputs revOff{false, true, true, true, false, true, true, false, false, true};
    rev.step(bus, revOff);
    CHECK(!rev.ownsHardware() && rev.safeForSleep());
}

int main()
{
    testTriggerMatrix();
    testRetriesErrorsAndEpochCaps();
    testDeadManAndEpochCancellation();
    testFullStackHandoffAndReverseVbus();
    std::printf("test_arbiter_c1_host: %u checks, %u failures\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
