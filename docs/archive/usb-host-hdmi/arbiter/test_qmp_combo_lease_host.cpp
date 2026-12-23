/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests (C++17 + ASan/UBSan) for Pin D QmpComboArbiter & DIO4485/QMP COM refcounting. */

#include "QmpComboArbiter.h"
#include "PianoUsbComboLease.h"

#include <atomic>
#include <cstdio>
#include <thread>
#include <vector>

using namespace pianousbc;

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

struct FakeQmpComHal {
    uint32_t phyMode = 0;
    uint32_t swReset = 1;
    uint32_t powerDown = 0;
    uint32_t swiCtrl = 0;
    uint32_t typecCtrl = 0;
    uint32_t resetOvrd = 0x0fu;
    bool clockOn = true;

    unsigned swResetPulses = 0;
    unsigned modeWrites = 0;
    unsigned typecWrites = 0;
    unsigned powerDownWrites = 0;

    bool clockReady() const { return clockOn; }

    uint32_t rd(uint64_t addr) const
    {
        if (!clockOn || addr < kQmpComBase) return UINT32_MAX;
        switch (uint32_t(addr - kQmpComBase)) {
            case kDpComPhyModeCtrl: return phyMode;
            case kDpComSwReset: return swReset;
            case kDpComPowerDownCtrl: return powerDown;
            case kDpComSwiCtrl: return swiCtrl;
            case kDpComTypecCtrl: return typecCtrl;
            case kDpComResetOvrdCtrl: return resetOvrd;
            default: return UINT32_MAX;
        }
    }

    void wr(uint64_t addr, uint32_t val)
    {
        if (!clockOn || addr < kQmpComBase) return;
        switch (uint32_t(addr - kQmpComBase)) {
            case kDpComPhyModeCtrl:
                phyMode = val;
                ++modeWrites;
                break;
            case kDpComSwReset:
                if ((val & 1u) != 0) ++swResetPulses;
                swReset = val;
                break;
            case kDpComPowerDownCtrl:
                powerDown = val;
                ++powerDownWrites;
                break;
            case kDpComSwiCtrl:
                swiCtrl = val;
                break;
            case kDpComTypecCtrl:
                typecCtrl = val;
                ++typecWrites;
                break;
            case kDpComResetOvrdCtrl:
                resetOvrd = val;
                break;
            default:
                break;
        }
    }
};

static void testBitCompatibilityWithC0()
{
    CHECK(qmplease::kUsb3Normal == PianoUsbComboLease::kUsb3Mask - 2);
    CHECK(qmplease::kUsb3Reverse == 2u);
    CHECK(qmplease::kUsb3Mask == PianoUsbComboLease::kUsb3Mask);
    CHECK(qmplease::kDp == PianoUsbComboLease::kDp);
    CHECK(qmplease::kUsb2Host == PianoUsbComboLease::kUsb2Host);

    /* Verify patched PianoUsbComboLease Pin D wrapper methods preserve C0 word() & share refcount */
    PianoUsbComboLease lease;
    auto dpPlan = lease.enterPinDDp2(false, true);
    CHECK(dpPlan.admitted && dpPlan.comAction == QmpComAction::BringUp && dpPlan.refcount == 1);
    CHECK(lease.pinDActive() && lease.comRefCount() == 1);
    CHECK((lease.word() & PianoUsbComboLease::kDp) == PianoUsbComboLease::kDp);
    CHECK(!lease.claimDp(false, false)); /* already claimed */
    CHECK(!lease.enterPinDUsb3(true, true).admitted); /* orientation mismatch refused */
    auto usbPlan = lease.enterPinDUsb3(false, true);
    CHECK(usbPlan.admitted && usbPlan.comAction == QmpComAction::AttachPeer && !usbPlan.pulseSwReset);
    CHECK(lease.comRefCount() == 2);
    CHECK((lease.word() & (PianoUsbComboLease::kDp | 1u)) == (PianoUsbComboLease::kDp | 1u));
    CHECK(!lease.claimUsb2Host()); /* USB3 excludes UTMI */
    auto dpOut = lease.leavePinDDp2(true);
    CHECK(dpOut.ok && dpOut.comAction == QmpTeardownAction::DepartKeepCom && lease.comRefCount() == 1);
    auto usbOut = lease.leavePinDUsb3(false, true);
    CHECK(usbOut.ok && usbOut.comAction == QmpTeardownAction::PowerDownCom && lease.comRefCount() == 0);
    CHECK(lease.word() == 0u && lease.comWord() == 0u);
}

static void testPinDDpFirstThenUsb3()
{
    QmpComboArbiter arb;
    FakeQmpComHal hal;

    /* 1. DP2 enters first in normal orientation (0 -> 1) */
    auto dpIn = arb.enterDp2(false, true);
    CHECK(dpIn.admitted);
    CHECK(dpIn.comAction == QmpComAction::BringUp);
    CHECK(dpIn.phyMode == kQmpPhyModePinD);
    CHECK(dpIn.typecCtrl == kQmpTypecMux);
    CHECK(dpIn.pulseSwReset);
    CHECK(dpIn.pulseBcr);
    CHECK(dpIn.refcount == 1);
    CHECK(dpIn.dioEnable == 0xf8u);
    CHECK(dpIn.dioSelect == 0x18u);
    CHECK(arb.applyComEntry(hal, dpIn));
    CHECK(arb.comResetDone());
    CHECK(hal.swResetPulses == 1);
    CHECK(hal.phyMode == 0x3u);
    CHECK(hal.powerDown == 1u);
    CHECK(hal.swReset == 0u);
    CHECK(hal.resetOvrd == kQmpOvrdUsbMask); /* DP unmasked, USB3 still held in reset */

    /* 2. USB3 enters second (1 -> 2): MUST attach without pulsing DP_COM_SW_RESET or touching TYPEC/POWER_DOWN */
    auto usbIn = arb.enterUsb3(false, true);
    CHECK(usbIn.admitted);
    CHECK(usbIn.comAction == QmpComAction::AttachPeer);
    CHECK(usbIn.phyMode == kQmpPhyModePinD);
    CHECK(!usbIn.pulseSwReset);
    CHECK(!usbIn.pulseBcr);
    CHECK(!usbIn.writePowerDown);
    CHECK(!usbIn.writeTypec);
    CHECK(!usbIn.writeMode);
    CHECK(usbIn.clearUsb3Reset);
    CHECK(usbIn.refcount == 2);
    const unsigned modeW = hal.modeWrites;
    const unsigned typecW = hal.typecWrites;
    const unsigned pwrW = hal.powerDownWrites;
    CHECK(arb.applyComEntry(hal, usbIn));
    CHECK(hal.swResetPulses == 1); /* Zero extra SW reset pulses! */
    CHECK(hal.modeWrites == modeW);
    CHECK(hal.typecWrites == typecW);
    CHECK(hal.powerDownWrites == pwrW);
    CHECK(hal.resetOvrd == 0u);
    CHECK(arb.refcount() == 2);

    /* Duplicate DP2 or USB3 while running is refused */
    CHECK(!arb.enterDp2(false, true).admitted);
    CHECK(!arb.enterUsb3(false, true).admitted);
    CHECK(!arb.enterDp4(false, true).admitted);

    /* 3. Partial teardown: USB3 departs first (2 -> 1), DP2 keeps running */
    auto usbOut = arb.leaveUsb3(false, true);
    CHECK(usbOut.ok && usbOut.peerActive && !usbOut.held);
    CHECK(usbOut.comAction == QmpTeardownAction::DepartKeepCom);
    CHECK(usbOut.refcount == 1);
    CHECK(usbOut.dioEnable == 0xf8u && usbOut.dioSelect == 0x18u);
    CHECK(arb.applyComTeardown(hal, QmpEntrant::Usb3, usbOut));
    CHECK(hal.powerDown == 1u);
    CHECK(hal.phyMode == 0x3u);
    CHECK(hal.resetOvrd == kQmpOvrdUsbMask); /* ONLY USB3 held in reset; DP2 uninterrupted! */

    /* 4. Final teardown: DP2 departs (1 -> 0), powers down DP_COM */
    auto dpOut = arb.leaveDp2(true);
    CHECK(dpOut.ok && !dpOut.peerActive);
    CHECK(dpOut.comAction == QmpTeardownAction::PowerDownCom);
    CHECK(dpOut.refcount == 0);
    CHECK(arb.applyComTeardown(hal, QmpEntrant::Dp2, dpOut));
    CHECK(hal.powerDown == 0u);
    CHECK(hal.phyMode == 0u);
    CHECK(hal.swReset == 1u);
    CHECK(hal.resetOvrd == (kQmpOvrdDpMask | kQmpOvrdUsbMask));
    CHECK(arb.word() == 0u);
}

static void testPinDUsb3FirstAndUpgrade()
{
    /* Subcase A: USB3 starts directly in Pin D mode (0x3) reversed, DP2 attaches */
    {
        QmpComboArbiter arb;
        FakeQmpComHal hal;

        auto usbIn = arb.enterUsb3(true, true);
        CHECK(usbIn.admitted && usbIn.comAction == QmpComAction::BringUp);
        CHECK(usbIn.phyMode == kQmpPhyModePinD);
        CHECK(usbIn.typecCtrl == (kQmpTypecMux | kQmpTypecVal));
        CHECK(arb.applyComEntry(hal, usbIn));
        CHECK(hal.swResetPulses == 1);
        CHECK(hal.resetOvrd == kQmpOvrdDpMask);

        /* Mismatched normal DP2 MUST be refused */
        CHECK(!arb.enterDp2(false, true).admitted);

        /* Matching reversed DP2 attaches cleanly without pulsing SW_RESET */
        auto dpIn = arb.enterDp2(true, false);
        CHECK(dpIn.admitted && dpIn.comAction == QmpComAction::AttachPeer);
        CHECK(!dpIn.pulseSwReset);
        CHECK(dpIn.refcount == 2);
        CHECK(dpIn.dioEnable == 0xf8u && dpIn.dioSelect == 0x78u); /* reverse SBU + USB D+/D- */
        CHECK(arb.applyComEntry(hal, dpIn));
        CHECK(hal.swResetPulses == 1);
        CHECK(hal.resetOvrd == 0u);

        /* DP2 departs first (2 -> 1), USB3 stays alive */
        auto dpOut = arb.leaveDp2(true);
        CHECK(dpOut.ok && dpOut.peerActive && dpOut.comAction == QmpTeardownAction::DepartKeepCom);
        CHECK(arb.applyComTeardown(hal, QmpEntrant::Dp2, dpOut));
        CHECK(hal.powerDown == 1u && hal.resetOvrd == kQmpOvrdDpMask);

        /* USB3 departs last (1 -> 0) */
        auto usbOut = arb.leaveUsb3(true, true);
        CHECK(usbOut.ok && !usbOut.peerActive && usbOut.comAction == QmpTeardownAction::PowerDownCom);
        CHECK(arb.applyComTeardown(hal, QmpEntrant::Usb3, usbOut));
        CHECK(hal.powerDown == 0u && arb.word() == 0u);
    }

    /* Subcase B: USB3 started early in 0x1 before DP2 PAN, DP2 promotes 0x1 -> 0x3 cleanly */
    {
        QmpComboArbiter arb;
        FakeQmpComHal hal;

        auto usbIn = arb.enterUsb3(true, false);
        CHECK(usbIn.admitted && usbIn.phyMode == kQmpPhyModeUsb3);
        CHECK(arb.applyComEntry(hal, usbIn));
        CHECK(hal.phyMode == 0x1u && hal.swResetPulses == 1);

        auto dpIn = arb.enterDp2(true, true);
        CHECK(dpIn.admitted && dpIn.comAction == QmpComAction::UpgradeUsb3ToPinD);
        CHECK(dpIn.phyMode == kQmpPhyModePinD);
        CHECK(dpIn.writeMode && !dpIn.pulseSwReset);
        CHECK(arb.applyComEntry(hal, dpIn));
        CHECK(hal.swResetPulses == 1); /* zero reset pulse during upgrade! */
        CHECK(hal.phyMode == 0x3u);
        CHECK(hal.resetOvrd == 0u);
        CHECK(arb.refcount() == 2);

        CHECK(arb.leaveUsb3(true, true).comAction == QmpTeardownAction::DepartKeepCom);
        CHECK(arb.leaveDp2(true).comAction == QmpTeardownAction::PowerDownCom);
        CHECK(arb.word() == 0u);
    }
}

static void testDp4ExclusionsDioAndHolds()
{
    QmpComboArbiter arb;
    FakeQmpComHal hal;

    /* 1. Pin C/E DP4 with dio_usb=1 preserves D+/D- and allows USB2HOST via UTMI */
    auto dp4 = arb.enterDp4(true, true);
    CHECK(dp4.admitted && dp4.phyMode == kQmpPhyModeDp4);
    CHECK(dp4.dioEnable == 0xf8u && dp4.dioSelect == 0x78u);
    CHECK(arb.applyComEntry(hal, dp4));
    CHECK(arb.enterUsb2Host());
    CHECK(!arb.enterUsb3(true, true).admitted); /* Strictly excluded beside DP4 & USB2HOST */
    CHECK(!arb.enterDp2(true, true).admitted);
    arb.leaveUsb2Host();
    auto dp4Out = arb.leaveDp4(true);
    CHECK(dp4Out.ok && dp4Out.comAction == QmpTeardownAction::PowerDownCom);
    CHECK(arb.applyComTeardown(hal, QmpEntrant::Dp4, dp4Out));
    CHECK(arb.word() == 0u);

    /* 2. Pin C/E DP4 with dio_usb=0 disables D+/D- (0xe0/0x60) */
    uint8_t en = 0, sel = 0;
    computeDioRoute(true, false, false, false, en, sel);
    CHECK(en == 0xe0u && sel == 0x00u);
    computeDioRoute(true, false, false, true, en, sel);
    CHECK(en == 0xe0u && sel == 0x60u);

    /* 3. USB2HOST excludes USB3, coexists with Pin D DP2 */
    CHECK(arb.enterUsb2Host());
    CHECK(!arb.enterUsb3(false, true).admitted);
    auto dp2 = arb.enterDp2(false, true);
    CHECK(dp2.admitted && dp2.refcount == 1);
    CHECK(!arb.enterUsb3(false, true).admitted);
    arb.leaveUsb2Host();
    CHECK(arb.enterUsb3(false, true).admitted); /* Now USB3 can attach as DP2 peer! */
    CHECK(!arb.enterUsb2Host());               /* Refused while USB3 active */

    /* 4. Unverified USB3 teardown holds ONLY USB3; DP2 stays active & DP_COM stays powered */
    auto holdUsb = arb.leaveUsb3(false, false);
    CHECK(holdUsb.ok && holdUsb.held && holdUsb.peerActive);
    CHECK(holdUsb.comAction == QmpTeardownAction::None);
    CHECK(!arb.enterUsb3(false, true).admitted); /* Held USB3 cannot re-enter */
    auto dpLeave = arb.leaveDp2(true);
    CHECK(dpLeave.ok && dpLeave.comAction == QmpTeardownAction::DepartKeepCom); /* Held peer prevents powerdown! */
    CHECK(!arb.enterDp2(false, true).admitted); /* Held USB3 still blocks Pin D DP2 */

    /* 5. Clock-lost guard refuses MMIO */
    QmpComboArbiter arb2;
    FakeQmpComHal noClk;
    noClk.clockOn = false;
    auto dpIn = arb2.enterDp2(false, true);
    CHECK(dpIn.admitted);
    CHECK(!arb2.applyComEntry(noClk, dpIn));
}

static void testConcurrentCasStress()
{
    QmpComboArbiter arb;
    std::atomic<bool> stop{false};

    auto checkInvariants = [&]() {
        const uint32_t w = arb.word();
        const bool hasUsb3 = (w & qmplease::kUsb3Mask) != 0;
        const bool hasBothUsb3 = (w & qmplease::kUsb3Mask) == qmplease::kUsb3Mask;
        const bool hasUsb2 = (w & qmplease::kUsb2Host) != 0;
        const bool hasDp = (w & qmplease::kDp) != 0;
        const bool isPinD = (w & qmplease::kPinD) != 0;
        CHECK(!hasBothUsb3);
        CHECK(!(hasUsb3 && hasUsb2));
        CHECK(!(hasUsb3 && hasDp && !isPinD));
    };

    std::thread tDp([&]() {
        for (int i = 0; i < 4000; ++i) {
            if (i % 3 == 0) {
                if (arb.enterDp4(i & 1, true).admitted) arb.leaveDp4(true);
            } else {
                if (arb.enterDp2((i & 1) != 0, true).admitted) arb.leaveDp2(true);
            }
            checkInvariants();
        }
    });
    std::thread tUsb3([&]() {
        for (int i = 0; i < 4000; ++i) {
            const bool rev = (i & 1) != 0;
            if (arb.enterUsb3(rev, (i % 2) == 0).admitted) arb.leaveUsb3(rev, true);
            checkInvariants();
        }
    });
    std::thread tUsb2([&]() {
        for (int i = 0; i < 4000; ++i) {
            if (arb.enterUsb2Host()) arb.leaveUsb2Host();
            checkInvariants();
        }
    });
    std::thread tObs([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            checkInvariants();
        }
    });

    tDp.join();
    tUsb3.join();
    tUsb2.join();
    stop.store(true, std::memory_order_relaxed);
    tObs.join();
    CHECK(arb.word() == 0u);
    CHECK(arb.refcount() == 0u);
}

int main()
{
    testBitCompatibilityWithC0();
    testPinDDpFirstThenUsb3();
    testPinDUsb3FirstAndUpgrade();
    testDp4ExclusionsDioAndHolds();
    testConcurrentCasStress();
    std::printf("test_qmp_combo_lease_host: %u checks, %u failures\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
