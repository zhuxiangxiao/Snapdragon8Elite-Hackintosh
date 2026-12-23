/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 Leo Zhang. */
/* Stage C2 / Pin D QMP Combo PHY Shared-Common Refcount & Lease Arbiter (SM8750 v8).
 *
 * Manages the shared QMP USB3/DP combo PHY common block (DP_COM @ 0x088e8000) and DIO4485 (fsa4480 @ i2c 0x42)
 * arbitration across concurrent entrants:
 *   - Pin D / F (DP_COM_PHY_MODE_CTRL = 0x3): 2-lane DP + 1-lane USB3 SuperSpeed concurrently.
 *       * First entrant (DP2 or USB3) brings up DP_COM with mode 0x3, orientation in DP_COM_TYPEC_CTRL,
 *         and pulses/deasserts DP_COM_SW_RESET ONCE (refcount 0 -> 1).
 *       * Second entrant (peer USB3 or DP2) checks matching orientation and attaches to the already-active
 *         DP_COM WITHOUT pulsing DP_COM_SW_RESET, WITHOUT pulsing GCC BCRs, and WITHOUT clobbering
 *         DP_COM_POWER_DOWN_CTRL or DP_COM_TYPEC_CTRL (refcount 1 -> 2).
 *         (If USB3 entered earlier in 0x1 before DP2 PAN arrived, DP2 promotes 0x1 -> 0x3 without DP_COM_SW_RESET.)
 *       * Partial teardown (refcount 2 -> 1) powers down and resets ONLY the departing half; peer keeps running.
 *       * Final teardown (refcount 1 -> 0) powers down DP_COM and releases QMP clocks/domain.
 *   - Pin C / E (DP_COM_PHY_MODE_CTRL = 0x2, DP4):
 *       * Strictly excludes USB3 SuperSpeed route (USB2HOST via UTMI-as-PIPE is allowed).
 *       * DIO4485 dio_usb=1 keeps D+/D- enabled (ENABLE=0xf8, SELECT=0x18 | (rev ? 0x60 : 0)).
 *
 * Portable: no I/O, no locks, no allocation. Atomic 32-bit CAS lease word matches PianoUsbComboLease.
 */
#ifndef PIANO_QMP_COMBO_ARBITER_H
#define PIANO_QMP_COMBO_ARBITER_H

#include <stdint.h>

#ifdef __cplusplus
namespace pianousbc {

/* Register offsets & bits (SM8750 QMP v8 / DIO4485, matching UsbHostHw.h & DpHw.h) */
constexpr uint64_t kQmpComBase = 0x088e8000ull;
constexpr uint32_t kDpComPhyModeCtrl = 0x00u;
constexpr uint32_t kDpComSwReset = 0x04u;
constexpr uint32_t kDpComPowerDownCtrl = 0x08u;
constexpr uint32_t kDpComSwiCtrl = 0x0cu;
constexpr uint32_t kDpComTypecCtrl = 0x10u;
constexpr uint32_t kDpComResetOvrdCtrl = 0x1cu;

constexpr uint32_t kQmpPhyModeMask = 0x7u;
constexpr uint32_t kQmpPhyModeUsb3 = 0x1u;
constexpr uint32_t kQmpPhyModeDp4 = 0x2u;
constexpr uint32_t kQmpPhyModePinD = 0x3u;

constexpr uint32_t kQmpTypecVal = 1u << 0;
constexpr uint32_t kQmpTypecMux = 1u << 1;
constexpr uint32_t kQmpTypecMask = kQmpTypecVal | kQmpTypecMux;

constexpr uint32_t kQmpSwPwrdn = 1u << 0;
constexpr uint32_t kQmpOvrdDpReset = 1u << 0;
constexpr uint32_t kQmpOvrdDpResetMux = 1u << 1;
constexpr uint32_t kQmpOvrdDpMask = kQmpOvrdDpReset | kQmpOvrdDpResetMux;
constexpr uint32_t kQmpOvrdUsbReset = 1u << 2;
constexpr uint32_t kQmpOvrdUsbResetMux = 1u << 3;
constexpr uint32_t kQmpOvrdUsbMask = kQmpOvrdUsbReset | kQmpOvrdUsbResetMux;

/* DIO4485 (fsa4480 @ 0x42) bits */
constexpr uint8_t kDioRegEnable = 0x04u;
constexpr uint8_t kDioRegSelect = 0x05u;
constexpr uint8_t kDioBitUsb = 0x18u;       /* D+/D- switches */
constexpr uint8_t kDioBitSbu = 0x60u;       /* SBU1/SBU2 switches */
constexpr uint8_t kDioBitDevice = 0x80u;    /* device enable */
constexpr uint8_t kDioSelUsb = 0x18u;
constexpr uint8_t kDioSelSbuReverse = 0x60u;
constexpr uint8_t kDioUsbOnlyEnable = kDioBitDevice | kDioBitUsb; /* 0x98 */
constexpr uint8_t kDioUsbOnlySelect = kDioSelUsb;                 /* 0x18 */

/* Lease word bit definitions (bits 0..3 match stage C0 PianoUsbComboLease; bits 4..11 add Pin D COM refcount) */
namespace qmplease {
constexpr uint32_t kUsb3Normal = 1u << 0;
constexpr uint32_t kUsb3Reverse = 1u << 1;
constexpr uint32_t kUsb3Mask = kUsb3Normal | kUsb3Reverse;
constexpr uint32_t kDp = 1u << 2;
constexpr uint32_t kUsb2Host = 1u << 3;
constexpr uint32_t kPinD = 1u << 4;
constexpr uint32_t kOrientationReverse = 1u << 5;
constexpr uint32_t kComActive = 1u << 6;
constexpr uint32_t kComResetDone = 1u << 7;
constexpr uint32_t kComDp2 = 1u << 8;
constexpr uint32_t kComUsb3 = 1u << 9;
constexpr uint32_t kHeldDp = 1u << 10;
constexpr uint32_t kHeldUsb3 = 1u << 11;

inline constexpr uint32_t usb3Bit(bool reversed) { return reversed ? kUsb3Reverse : kUsb3Normal; }

inline unsigned comRefCount(uint32_t word)
{
    if (!(word & kComActive)) return 0;
    const unsigned halves = ((word & kComDp2) ? 1u : 0u) + ((word & kComUsb3) ? 1u : 0u);
    return halves ? halves : 1u; /* DP4 or USB3-only without COM half bits counts as 1 */
}
} // namespace qmplease

enum class QmpEntrant : uint8_t { Dp4 = 1, Dp2 = 2, Usb3 = 3, Usb2Host = 4 };
enum class QmpComAction : uint8_t { None = 0, BringUp = 1, AttachPeer = 2, UpgradeUsb3ToPinD = 3 };
enum class QmpTeardownAction : uint8_t { None = 0, DepartKeepCom = 1, PowerDownCom = 2 };

struct QmpEntryPlan {
    bool admitted = false;
    const char *why = "";
    QmpComAction comAction = QmpComAction::None;
    uint32_t phyMode = 0;
    uint32_t typecCtrl = 0;
    bool pulseSwReset = false;
    bool pulseBcr = false;
    bool writePowerDown = false;
    bool writeTypec = false;
    bool writeMode = false;
    bool clearDpReset = false;
    bool clearUsb3Reset = false;
    bool keepDpReset = false;
    bool keepUsb3Reset = false;
    uint8_t dioEnable = kDioUsbOnlyEnable;
    uint8_t dioSelect = kDioUsbOnlySelect;
    unsigned refcount = 0;
    uint32_t wordAfter = 0;
};

struct QmpExitPlan {
    bool ok = false;
    const char *why = "";
    QmpTeardownAction comAction = QmpTeardownAction::None;
    bool held = false;
    bool peerActive = false;
    unsigned refcount = 0;
    uint8_t dioEnable = kDioUsbOnlyEnable;
    uint8_t dioSelect = kDioUsbOnlySelect;
    uint32_t wordAfter = 0;
};

inline void computeDioRoute(bool dpActive, bool keepUsb2, bool pinD, bool reversed, uint8_t &enableOut, uint8_t &selectOut)
{
    if (!dpActive) {
        enableOut = kDioUsbOnlyEnable;
        selectOut = kDioUsbOnlySelect;
        return;
    }
    const bool usbOn = pinD || keepUsb2;
    enableOut = uint8_t(kDioBitDevice | kDioBitSbu | (usbOn ? kDioBitUsb : 0u));
    selectOut = uint8_t((usbOn ? kDioSelUsb : 0u) | (reversed ? kDioSelSbuReverse : 0u));
}

class QmpComboArbiter {
 public:
    uint32_t word() const { return __atomic_load_n(&word_, __ATOMIC_ACQUIRE); }
    unsigned refcount() const { return qmplease::comRefCount(word()); }
    bool comActive() const { return (word() & qmplease::kComActive) != 0; }
    bool comResetDone() const { return (word() & qmplease::kComResetDone) != 0; }
    bool pinDActive() const { return (word() & qmplease::kPinD) != 0; }

    /* Pin C/E (4-lane DP): excludes USB3; allows USB2HOST via UTMI PIPE; dio_usb=1 keeps D+/D-. */
    QmpEntryPlan enterDp4(bool reversed, bool dioUsbKeep = true)
    {
        using namespace qmplease;
        QmpEntryPlan p;
        uint32_t now = __atomic_load_n(&word_, __ATOMIC_ACQUIRE);
        for (;;) {
            if (now & (kUsb3Mask | kComUsb3 | kHeldUsb3)) {
                p.why = "Pin C/E DP4 refused: USB3 route or hold active";
                return p;
            }
            if (now & (kDp | kComDp2 | kHeldDp | kComActive)) {
                p.why = "Pin C/E DP4 refused: QMP COM or DP already active/held";
                return p;
            }
            const uint32_t want = now | kDp | kComActive | (reversed ? kOrientationReverse : 0u);
            if (__atomic_compare_exchange_n(&word_, &now, want, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                p.admitted = true;
                p.comAction = QmpComAction::BringUp;
                p.phyMode = kQmpPhyModeDp4;
                p.typecCtrl = kQmpTypecMux | (reversed ? kQmpTypecVal : 0u);
                p.pulseSwReset = true;
                p.pulseBcr = true;
                p.writePowerDown = true;
                p.writeTypec = true;
                p.writeMode = true;
                p.clearDpReset = true;
                p.keepUsb3Reset = true;
                computeDioRoute(true, dioUsbKeep, false, reversed, p.dioEnable, p.dioSelect);
                p.refcount = qmplease::comRefCount(want);
                p.wordAfter = want;
                return p;
            }
        }
    }

    /* Pin D/F (2-lane DP + 1-lane USB3 SS, mode 0x3): DP2 may enter first (0->1) OR join USB3 (1->2). */
    QmpEntryPlan enterDp2(bool reversed, bool dioUsbKeep = true)
    {
        using namespace qmplease;
        (void)dioUsbKeep; /* Pin D/F always routes USB beside DP2, preserving D+/D- */
        QmpEntryPlan p;
        uint32_t now = __atomic_load_n(&word_, __ATOMIC_ACQUIRE);
        for (;;) {
            if (now & (kDp | kComDp2 | kHeldDp)) {
                p.why = "Pin D DP2 refused: DP already active or held";
                return p;
            }
            const bool usb3Live = (now & kUsb3Mask) != 0 || (now & kComUsb3) != 0;
            if ((now & kComActive) && !usb3Live) {
                p.why = "Pin D DP2 refused: non-USB3 DP4 COM already active";
                return p;
            }
            if ((now & kComActive) && (((now & kOrientationReverse) != 0) != reversed)) {
                p.why = "Pin D DP2 refused: orientation mismatch with active USB3";
                return p;
            }
            if (usb3Live && (now & kUsb3Mask) != usb3Bit(reversed)) {
                p.why = "Pin D DP2 refused: USB3 orientation bit mismatch";
                return p;
            }
            if (now & kHeldUsb3) {
                p.why = "Pin D DP2 refused: USB3 teardown held";
                return p;
            }

            const bool first = !(now & kComActive);
            const uint32_t want = (now | kDp | kPinD | kComActive | kComDp2 |
                                   (reversed ? kOrientationReverse : 0u));
            if (__atomic_compare_exchange_n(&word_, &now, want, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                p.admitted = true;
                p.phyMode = kQmpPhyModePinD;
                p.typecCtrl = kQmpTypecMux | (reversed ? kQmpTypecVal : 0u);
                if (first) {
                    p.comAction = QmpComAction::BringUp;
                    p.pulseSwReset = true;
                    p.pulseBcr = true;
                    p.writePowerDown = true;
                    p.writeTypec = true;
                    p.writeMode = true;
                    p.clearDpReset = true;
                    p.keepUsb3Reset = true;
                } else if (now & kPinD) {
                    p.comAction = QmpComAction::AttachPeer;
                    p.clearDpReset = true;
                } else {
                    p.comAction = QmpComAction::UpgradeUsb3ToPinD;
                    p.writeMode = true; /* 0x1 -> 0x3 without pulsing DP_COM_SW_RESET */
                    p.clearDpReset = true;
                }
                computeDioRoute(true, true, true, reversed, p.dioEnable, p.dioSelect);
                p.refcount = qmplease::comRefCount(want);
                p.wordAfter = want;
                return p;
            }
        }
    }

    /* USB3 SuperSpeed on QMP: may enter first (0->1, in 0x3 if Pin D active else 0x1) OR join active DP2 (1->2). */
    QmpEntryPlan enterUsb3(bool reversed, bool pinDRouteActive)
    {
        using namespace qmplease;
        QmpEntryPlan p;
        uint32_t now = __atomic_load_n(&word_, __ATOMIC_ACQUIRE);
        for (;;) {
            if (now & kUsb2Host) {
                p.why = "USB3 refused: UTMI USB2HOST holds the DWC3 PIPE";
                return p;
            }
            if (now & (kUsb3Mask | kComUsb3 | kHeldUsb3)) {
                p.why = "USB3 refused: USB3 already active or held";
                return p;
            }
            if ((now & kDp) && !(now & kPinD)) {
                p.why = "USB3 refused: Pin C/E DP4 owns the QMP PHY";
                return p;
            }
            if ((now & kComActive) && (((now & kOrientationReverse) != 0) != reversed)) {
                p.why = "USB3 refused: orientation mismatch with active DP2";
                return p;
            }
            if (now & kHeldDp) {
                p.why = "USB3 refused: DP teardown held";
                return p;
            }

            const bool first = !(now & kComActive);
            const bool pinD = pinDRouteActive || ((now & kPinD) != 0);
            const uint32_t want = now | usb3Bit(reversed) | kComActive | kComUsb3 |
                                  (pinD ? kPinD : 0u) | (reversed ? kOrientationReverse : 0u);
            if (__atomic_compare_exchange_n(&word_, &now, want, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                p.admitted = true;
                p.phyMode = pinD ? kQmpPhyModePinD : kQmpPhyModeUsb3;
                p.typecCtrl = kQmpTypecMux | (reversed ? kQmpTypecVal : 0u);
                if (first) {
                    p.comAction = QmpComAction::BringUp;
                    p.pulseSwReset = true;
                    p.pulseBcr = true;
                    p.writePowerDown = true;
                    p.writeTypec = true;
                    p.writeMode = true;
                    p.clearUsb3Reset = true;
                    p.keepDpReset = true;
                } else {
                    p.comAction = QmpComAction::AttachPeer;
                    p.clearUsb3Reset = true;
                }
                p.refcount = qmplease::comRefCount(want);
                p.wordAfter = want;
                return p;
            }
        }
    }

    /* USB2HOST on UTMI-as-PIPE: coexists with DP4 and Pin D (when USB3 SS is inactive), excludes USB3. */
    bool enterUsb2Host()
    {
        using namespace qmplease;
        uint32_t now = __atomic_load_n(&word_, __ATOMIC_ACQUIRE);
        for (;;) {
            if (now & (kUsb3Mask | kComUsb3 | kHeldUsb3 | kUsb2Host)) return false;
            const uint32_t want = now | kUsb2Host;
            if (__atomic_compare_exchange_n(&word_, &now, want, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return true;
        }
    }

    void leaveUsb2Host() { __atomic_fetch_and(&word_, ~qmplease::kUsb2Host, __ATOMIC_RELEASE); }

    void markComResetDone() { __atomic_fetch_or(&word_, qmplease::kComResetDone, __ATOMIC_RELEASE); }

    QmpExitPlan leaveDp4(bool verified)
    {
        using namespace qmplease;
        QmpExitPlan p;
        uint32_t now = __atomic_load_n(&word_, __ATOMIC_ACQUIRE);
        for (;;) {
            if (!(now & kDp) || (now & kPinD)) {
                p.why = "DP4 not active";
                return p;
            }
            const uint32_t want = verified
                ? (now & ~(kDp | kComActive | kComResetDone | kOrientationReverse | kHeldDp))
                : (now | kHeldDp);
            if (__atomic_compare_exchange_n(&word_, &now, want, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                p.ok = true;
                p.held = !verified;
                p.comAction = verified ? QmpTeardownAction::PowerDownCom : QmpTeardownAction::None;
                p.refcount = qmplease::comRefCount(want);
                p.wordAfter = want;
                return p;
            }
        }
    }

    QmpExitPlan leaveDp2(bool verified)
    {
        using namespace qmplease;
        QmpExitPlan p;
        uint32_t now = __atomic_load_n(&word_, __ATOMIC_ACQUIRE);
        for (;;) {
            if (!(now & (kDp | kComDp2))) {
                p.why = "DP2 not active";
                return p;
            }
            const bool peer = (now & kComUsb3) != 0;
            const bool heldUsb3 = (now & kHeldUsb3) != 0;
            uint32_t want = now;
            if (!verified) {
                want |= kHeldDp;
            } else {
                want &= ~(kDp | kComDp2 | kHeldDp);
                if (!peer && !heldUsb3) want &= ~(kComActive | kComResetDone | kPinD | kOrientationReverse);
            }
            if (__atomic_compare_exchange_n(&word_, &now, want, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                p.ok = true;
                p.held = !verified;
                p.peerActive = peer;
                p.comAction = !verified ? QmpTeardownAction::None
                                        : (peer || heldUsb3) ? QmpTeardownAction::DepartKeepCom
                                                             : QmpTeardownAction::PowerDownCom;
                p.refcount = qmplease::comRefCount(want);
                p.wordAfter = want;
                return p;
            }
        }
    }

    QmpExitPlan leaveUsb3(bool reversed, bool verified)
    {
        using namespace qmplease;
        QmpExitPlan p;
        uint32_t now = __atomic_load_n(&word_, __ATOMIC_ACQUIRE);
        for (;;) {
            if ((now & kUsb3Mask) != usb3Bit(reversed) || !(now & kComUsb3)) {
                p.why = "USB3 not active with matching orientation";
                return p;
            }
            const bool peer = (now & kComDp2) != 0;
            const bool heldDp = (now & kHeldDp) != 0;
            uint32_t want = now;
            if (!verified) {
                want |= kHeldUsb3;
            } else {
                want &= ~(kUsb3Mask | kComUsb3 | kHeldUsb3);
                if (!peer && !heldDp) want &= ~(kComActive | kComResetDone | kPinD | kOrientationReverse);
            }
            if (__atomic_compare_exchange_n(&word_, &now, want, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                p.ok = true;
                p.held = !verified;
                p.peerActive = peer;
                p.comAction = !verified ? QmpTeardownAction::None
                                        : (peer || heldDp) ? QmpTeardownAction::DepartKeepCom
                                                           : QmpTeardownAction::PowerDownCom;
                if (peer) {
                    const bool dpRev = (want & kOrientationReverse) != 0;
                    computeDioRoute(true, true, true, dpRev, p.dioEnable, p.dioSelect);
                }
                p.refcount = qmplease::comRefCount(want);
                p.wordAfter = want;
                return p;
            }
        }
    }

    /* Execute DP_COM entry sequence over a generic Hal (rd, wr, clockReady). */
    template <class Hal>
    bool applyComEntry(Hal &h, const QmpEntryPlan &plan)
    {
        if (!plan.admitted || !h.clockReady()) return false;
        const auto rd = [&](uint32_t off) { return h.rd(kQmpComBase + off); };
        const auto wr = [&](uint32_t off, uint32_t v) { h.wr(kQmpComBase + off, v); };
        const auto mod = [&](uint32_t off, uint32_t mask, uint32_t val) {
            const uint32_t cur = rd(off);
            if (cur == UINT32_MAX) return false;
            wr(off, (cur & ~mask) | (val & mask));
            return true;
        };

        if (plan.comAction == QmpComAction::BringUp) {
            if (!mod(kDpComPowerDownCtrl, kQmpSwPwrdn, kQmpSwPwrdn)) return false;
            uint32_t ovrd = rd(kDpComResetOvrdCtrl);
            if (ovrd == UINT32_MAX) return false;
            ovrd |= kQmpOvrdDpMask | kQmpOvrdUsbMask;
            wr(kDpComResetOvrdCtrl, ovrd);
            wr(kDpComTypecCtrl, plan.typecCtrl & kQmpTypecMask);
            if (!mod(kDpComPhyModeCtrl, kQmpPhyModeMask, plan.phyMode)) return false;
            if (plan.clearDpReset) ovrd &= ~kQmpOvrdDpMask;
            if (plan.clearUsb3Reset) ovrd &= ~kQmpOvrdUsbMask;
            wr(kDpComResetOvrdCtrl, ovrd);
            if (!mod(kDpComSwiCtrl, 3u, 0u)) return false;
            if (plan.pulseSwReset) {
                /* Assert once if needed, then clear DP_COM_SW_RESET so COM leaves reset cleanly once */
                if (!mod(kDpComSwReset, 1u, 1u) || !mod(kDpComSwReset, 1u, 0u)) return false;
                markComResetDone();
            }
            return (rd(kDpComPhyModeCtrl) & kQmpPhyModeMask) == plan.phyMode &&
                   (rd(kDpComTypecCtrl) & kQmpTypecMask) == (plan.typecCtrl & kQmpTypecMask) &&
                   (rd(kDpComPowerDownCtrl) & kQmpSwPwrdn) == kQmpSwPwrdn &&
                   (rd(kDpComSwReset) & 1u) == 0;
        }

        if (plan.comAction == QmpComAction::UpgradeUsb3ToPinD) {
            /* Second entrant upgrades 0x1 -> 0x3 WITHOUT pulsing DP_COM_SW_RESET or touching TYPEC_CTRL! */
            if (!(rd(kDpComPowerDownCtrl) & kQmpSwPwrdn) || (rd(kDpComSwReset) & 1u)) return false;
            if ((rd(kDpComTypecCtrl) & kQmpTypecMask) != (plan.typecCtrl & kQmpTypecMask)) return false;
            if (!mod(kDpComPhyModeCtrl, kQmpPhyModeMask, kQmpPhyModePinD)) return false;
            if (plan.clearDpReset && !mod(kDpComResetOvrdCtrl, kQmpOvrdDpMask, 0u)) return false;
            return (rd(kDpComPhyModeCtrl) & kQmpPhyModeMask) == kQmpPhyModePinD &&
                   (rd(kDpComResetOvrdCtrl) & kQmpOvrdDpMask) == 0;
        }

        if (plan.comAction == QmpComAction::AttachPeer) {
            /* Second entrant attaches to already-active 0x3 DP_COM: zero writes to SW_RESET, MODE, TYPEC, POWER_DOWN! */
            if (!(rd(kDpComPowerDownCtrl) & kQmpSwPwrdn) || (rd(kDpComSwReset) & 1u)) return false;
            if ((rd(kDpComPhyModeCtrl) & kQmpPhyModeMask) != kQmpPhyModePinD) return false;
            if ((rd(kDpComTypecCtrl) & kQmpTypecMask) != (plan.typecCtrl & kQmpTypecMask)) return false;
            if (plan.clearDpReset && !mod(kDpComResetOvrdCtrl, kQmpOvrdDpMask, 0u)) return false;
            if (plan.clearUsb3Reset && !mod(kDpComResetOvrdCtrl, kQmpOvrdUsbMask, 0u)) return false;
            return true;
        }

        return false;
    }

    template <class Hal>
    bool applyComTeardown(Hal &h, QmpEntrant who, const QmpExitPlan &plan)
    {
        if (!plan.ok || plan.comAction == QmpTeardownAction::None) return plan.ok;
        if (!h.clockReady()) return false;
        const auto rd = [&](uint32_t off) { return h.rd(kQmpComBase + off); };
        const auto wr = [&](uint32_t off, uint32_t v) { h.wr(kQmpComBase + off, v); };
        const auto mod = [&](uint32_t off, uint32_t mask, uint32_t val) {
            const uint32_t cur = rd(off);
            if (cur == UINT32_MAX) return false;
            wr(off, (cur & ~mask) | (val & mask));
            return true;
        };

        if (plan.comAction == QmpTeardownAction::DepartKeepCom) {
            /* Assert ONLY the departing half's reset override; leave DP_COM power/mode/orientation/SW_RESET intact! */
            const uint32_t mask = (who == QmpEntrant::Usb3) ? kQmpOvrdUsbMask : kQmpOvrdDpMask;
            return mod(kDpComResetOvrdCtrl, mask, mask) && (rd(kDpComResetOvrdCtrl) & mask) == mask;
        }

        /* PowerDownCom (refcount 1 -> 0) */
        const uint32_t allOvrd = kQmpOvrdDpMask | kQmpOvrdUsbMask;
        return mod(kDpComResetOvrdCtrl, allOvrd, allOvrd) &&
               mod(kDpComPhyModeCtrl, kQmpPhyModeMask, 0u) &&
               mod(kDpComTypecCtrl, kQmpTypecMask, 0u) &&
               mod(kDpComSwiCtrl, 3u, 0u) &&
               mod(kDpComSwReset, 1u, 1u) &&
               mod(kDpComPowerDownCtrl, kQmpSwPwrdn, 0u);
    }

 private:
    uint32_t word_ = 0;
};

} // namespace pianousbc
#endif
#endif
