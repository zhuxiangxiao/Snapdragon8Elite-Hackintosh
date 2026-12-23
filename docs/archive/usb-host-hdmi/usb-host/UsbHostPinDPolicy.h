// SPDX-License-Identifier: GPL-2.0-or-later
// Pin D (DP2 + USB3 simultaneous) QMP combo PHY policy, SM8750 DWC3 host-mode quirks, and eUSB2 repeater tuning helpers
// for Xiaomi Pad 8 Pro (piano, SM8750). Pure freestanding C++ for both PianoUsbHost.kext and host unit tests.
#pragma once
#ifndef PIANO_USBHOST_PIN_D_POLICY_H
#define PIANO_USBHOST_PIN_D_POLICY_H
#include <stddef.h>
#include <stdint.h>

namespace pianousbhost {

namespace pind_const {
// QMP DP_COM_PHY_MODE_CTRL (offset +0x00 inside phy@88e8000): bits [1:0].
constexpr uint32_t kModeOff = 0u;
constexpr uint32_t kModeUsb3 = 1u << 0;
constexpr uint32_t kModeDp = 1u << 1;
constexpr uint32_t kModePinD = kModeUsb3 | kModeDp;   // 0x3: USB3 + 2-lane DP concurrent

// DP_COM_TYPEC_CTRL (+0x10) & DP_COM_POWER_DOWN_CTRL (+0x08) & DP_COM_RESET_OVRD_CTRL (+0x1c).
constexpr uint32_t kTypecVal = 1u << 0;               // 0 = normal (CC1), 1 = reverse (CC2)
constexpr uint32_t kTypecMux = 1u << 1;               // software port-select override active
constexpr uint32_t kComSwPwrdn = 1u << 0;             // DP_COM SW_PWRDN = 1 (active/powered up)
constexpr uint32_t kResetDp = 1u << 0;
constexpr uint32_t kResetDpMux = 1u << 1;
constexpr uint32_t kResetUsb3 = 1u << 2;
constexpr uint32_t kResetUsb3Mux = 1u << 3;

// PianoUsbComboLease word bits (include/PianoUsbComboLease.h).
constexpr uint32_t kLeaseUsb3Normal = 1u << 0;
constexpr uint32_t kLeaseUsb3Flip = 1u << 1;
constexpr uint32_t kLeaseUsb3Mask = kLeaseUsb3Normal | kLeaseUsb3Flip;
constexpr uint32_t kLeaseDp = 1u << 2;
constexpr uint32_t kLeaseUsb2Host = 1u << 3;

// SM8750 DWC3 host-mode quirk bits (GUSB2PHYCFG +0xc200, GUSB3PIPECTL +0xc2c0, GCTL +0xc110, GUCTL +0xc12c).
constexpr uint32_t kGctlDsblClkGtngBit = 1u << 0;
constexpr uint32_t kGusb2SusphyBit = 1u << 6;
constexpr uint32_t kGusb2EnblslpmBit = 1u << 8;
constexpr uint32_t kGuctlAutoRetryBit = 1u << 14;
constexpr uint32_t kGusb3SusphyBit = 1u << 17;
constexpr uint32_t kGusb3UxExitPxBit = 1u << 27;      // DWC3_GUSB3PIPECTL_UX_EXIT_IN_PX (u2exit LFPS in Px)
constexpr uint32_t kGusb3DisRxDetP3Bit = 1u << 28;    // DWC3_GUSB3PIPECTL_DISRXDETINP3 (drop P3 -> P2 before RxDet)

// PMIH0108 eUSB2 repeater tuning offsets & SM8750 host values (UsbHostHw.h:250-255).
struct RepeaterTuneReg {
  uint8_t reg;
  uint8_t hostValue;
};
constexpr RepeaterTuneReg kHostRepeaterTune[4] = {
    {0x51, 0x0f},
    {0x54, 0x01},
    {0x56, 0x03},
    {0x57, 0x05},
};
}   // namespace pind_const

enum class QmpComMode : uint8_t {
  off = 0,
  usb3Only = 1,
  dp4Only = 2,
  pinDUsb3PlusDp2 = 3,
};

constexpr QmpComMode decodeComMode(uint32_t dpComPhyModeWord)
{
  return static_cast<QmpComMode>(dpComPhyModeWord & pind_const::kModePinD);
}

// Plan for QMP USB3 bring-up alongside potential live DP2 common block.
// Preserves b7f996ae USB3-only behavior verbatim when !dpActive, and protects DP2 when dpActive.
struct QmpPinDPlan {
  bool dpActive = false;               // DP claim active in lease word or DP_COM_PHY_MODE has kModeDp
  bool pinDRequested = false;          // Concurrent DP2 + USB3 mode (0x3) requested or already live
  bool pulseDpBcr = true;              // True only when DP is NOT running (never reset live DP PHY BCR)
  bool forceDpResetOvrd = true;        // True only when DP is NOT running (never assert kResetDpMux|kResetDp)
  bool writeComPowerAndReset = true;   // True only when DP is NOT running (preserve DP_COM_POWER_DOWN/SWI/SW_RESET/TYPEC)
  bool orientationConflict = false;    // True if live DP already latched opposite CC polarity in DP_COM_TYPEC
  bool allowed = true;
  uint32_t targetPhyMode = pind_const::kModeUsb3;     // 0x1 when USB3 starts first, 0x3 when DP2 is already live
  uint32_t fallbackPhyMode = pind_const::kModeUsb3;   // 0x2 when DP2 stays alive on UTMI fallback
};

constexpr QmpPinDPlan planQmpPinD(uint32_t leaseWord, uint32_t dpComPhyModeBefore, uint32_t dpComTypecBefore, bool flipped,
                                  bool allowPinD = true)
{
  QmpPinDPlan p;
  const bool dpInLease = (leaseWord & pind_const::kLeaseDp) != 0;
  const bool dpInCom = (dpComPhyModeBefore & pind_const::kModeDp) != 0;
  p.dpActive = dpInLease || dpInCom;
  p.pinDRequested = allowPinD && p.dpActive;
  if (!p.dpActive) {
    // Plain USB3 bring-up (0x1): if DP2 attaches afterwards, DpComboPhy::begin() promotes 0x1 -> 0x3 cleanly.
    return p;
  }
  if (!allowPinD) {
    p.allowed = false;
    return p;
  }
  // Never steal/flip a live DP2 orientation lane mux.
  if (dpInCom && (dpComTypecBefore & pind_const::kTypecMux) != 0) {
    const bool comFlipped = (dpComTypecBefore & pind_const::kTypecVal) != 0;
    if (comFlipped != flipped) {
      p.orientationConflict = true;
      p.allowed = false;
    }
  }
  p.pulseDpBcr = false;
  p.forceDpResetOvrd = false;
  p.writeComPowerAndReset = false;
  p.targetPhyMode = pind_const::kModePinD;
  p.fallbackPhyMode = pind_const::kModeDp;
  return p;
}

// Live Pin D session state across USB3 bring-up, steady-state Pin D, SS->UTMI fallback, and DP2-pinned teardown.
struct QmpPinDState {
  bool usb3Requested = false;
  bool usb3Locked = false;
  bool ssFallbackToUtmi = false;
  bool dp2Pinned = false;
  bool sharedCom = false;
  bool dpBcrSkipped = false;
  bool dp2Preserved = false;
  uint32_t dpComModeAtEntry = 0;
  uint32_t dpComModeNow = 0;

  constexpr bool canResetDpCommon() const { return !dp2Pinned && !sharedCom; }

  constexpr void onEnter(const QmpPinDPlan &plan, uint32_t comModeBefore)
  {
    usb3Requested = plan.allowed;
    usb3Locked = false;
    ssFallbackToUtmi = false;
    dp2Pinned = plan.dpActive;
    sharedCom = plan.pinDRequested;
    dpBcrSkipped = !plan.pulseDpBcr;
    dp2Preserved = plan.dpActive;
    dpComModeAtEntry = comModeBefore & pind_const::kModePinD;
    dpComModeNow = plan.targetPhyMode;
  }

  constexpr void onLockOutcome(bool locked, bool fallbackVerified, uint32_t leaseWord, uint32_t comModeReadback)
  {
    usb3Locked = locked;
    ssFallbackToUtmi = !locked && fallbackVerified;
    dp2Pinned = (leaseWord & pind_const::kLeaseDp) != 0 && ((leaseWord & pind_const::kLeaseUsb3Mask) != 0 || sharedCom);
    dp2Preserved = dp2Pinned ? ((comModeReadback & pind_const::kModeDp) != 0) : false;
    dpComModeNow = comModeReadback & pind_const::kModePinD;
  }

  constexpr void onLeaseUpdate(uint32_t leaseWord, uint32_t comModeReadback)
  {
    const bool dpNow = (leaseWord & pind_const::kLeaseDp) != 0;
    const bool usb3Now = (leaseWord & pind_const::kLeaseUsb3Mask) != 0;
    dp2Pinned = dpNow && usb3Now;
    sharedCom = dpNow && (usb3Now || ssFallbackToUtmi || ((comModeReadback & pind_const::kModePinD) == pind_const::kModePinD));
    dpComModeNow = comModeReadback & pind_const::kModePinD;
    if (dpNow) dp2Preserved = (comModeReadback & pind_const::kModeDp) != 0;
  }
};

// Pin D teardown decision when USB host ends while DP2 may still be live.
enum class PinDTeardownAction : uint8_t {
  holdNotStopped = 0,            // xHCI stop unconfirmed: never touch QMP or reclaim controller
  holdDp2PinsUsb3Route = 1,      // b7f996ae contract: DP pins USB3 route, defer device reclaim until DP lets go
  parkUsb3PcsKeepDp2Alive = 2,   // Shut down only USB3 PCS + PIPE->TCXO + UTMI + SS_DISABLE + DP_COM_PHY_MODE=0x2
  fullQmpDown = 3,               // Safe for normal full QMP power-down + device reclaim
};

constexpr PinDTeardownAction decidePinDTeardown(bool xhciStopped, uint32_t leaseWord, bool usb3Running, bool keepDp2AliveOnPark)
{
  if (!xhciStopped) return PinDTeardownAction::holdNotStopped;
  const bool dpInLease = (leaseWord & pind_const::kLeaseDp) != 0;
  const bool usb3InLease = (leaseWord & pind_const::kLeaseUsb3Mask) != 0;
  if (dpInLease && (usb3InLease || usb3Running)) {
    return keepDp2AliveOnPark ? PinDTeardownAction::parkUsb3PcsKeepDp2Alive : PinDTeardownAction::holdDp2PinsUsb3Route;
  }
  return PinDTeardownAction::fullQmpDown;
}

// SM8750 DWC3 host quirks for USB2 HS hubs/HID/DAC and USB3 SS hubs/MSC/NVMe enclosures.
struct Dwc3HostQuirks {
  bool disU2Susphy = true;       // snps,dis_u2_susphy_quirk (GUSB2PHYCFG bit 6 = 0)
  bool disEnblslpm = true;       // snps,dis_enblslpm_quirk (GUSB2PHYCFG bit 8 = 0)
  bool disU3Susphy = true;       // GUSB3PIPECTL bit 17 = 0
  bool uxExitInPx = true;        // DWC3_GUSB3PIPECTL_UX_EXIT_IN_PX (bit 27 = 1; safe U1/U2/U3 LFPS exit on QMP v8)
  bool disRxDetInP3 = true;      // DWC3_GUSB3PIPECTL_DISRXDETINP3 (bit 28 = 1; prevents P3 RxDetect stalls)
  bool hstInAutoRetry = true;    // GUCTL.HSTINAUTORETRY (bit 14 = 1; resilient HS/SS IN retries)
  bool dsblClkGtng = false;      // GCTL.DSBLCLKGTNG (bit 0; opt-in diagnostic only)
};

constexpr uint32_t applyGusb2PhyCfgQuirks(uint32_t before, const Dwc3HostQuirks &q)
{
  uint32_t clear = 0;
  if (q.disU2Susphy) clear |= pind_const::kGusb2SusphyBit;
  if (q.disEnblslpm) clear |= pind_const::kGusb2EnblslpmBit;
  return before & ~clear;
}

constexpr uint32_t applyGusb3PipeCtlQuirks(uint32_t before, const Dwc3HostQuirks &q)
{
  uint32_t v = before;
  if (q.disU3Susphy) v &= ~pind_const::kGusb3SusphyBit;
  if (q.uxExitInPx) v |= pind_const::kGusb3UxExitPxBit;
  if (q.disRxDetInP3) v |= pind_const::kGusb3DisRxDetP3Bit;
  return v;
}

constexpr uint32_t applyGctlQuirks(uint32_t before, const Dwc3HostQuirks &q)
{
  return q.dsblClkGtng ? (before | pind_const::kGctlDsblClkGtngBit) : before;
}

constexpr uint32_t applyGuctlQuirks(uint32_t before, const Dwc3HostQuirks &q)
{
  return q.hstInAutoRetry ? (before | pind_const::kGuctlAutoRetryBit) : before;
}

// SM8750 PMIH0108 eUSB2 repeater TX/RX signal-integrity host tuning (0x51/0x54/0x56/0x57 -> 0f/01/03/05).
// Preserves original firmware/device values per register and restores strictly with readback confirmation.
class Eusb2RepeaterTune {
 public:
  static constexpr size_t kRegCount = 4;

  bool pending() const
  {
    for (size_t i = 0; i < kRegCount; ++i)
      if (dirty_[i]) return true;
    return false;
  }

  template <class Bus> bool enter(bool enabled, Bus &bus)
  {
    if (!enabled) return true;
    if (pending()) return false;
    for (size_t i = 0; i < kRegCount; ++i) {
      const auto &entry = pind_const::kHostRepeaterTune[i];
      if (!bus.read(entry.reg, saved_[i])) {
        restore(bus);
        return false;
      }
      dirty_[i] = true;
      if (saved_[i] == entry.hostValue) continue;
      uint8_t actual = 0;
      if (!bus.write(entry.reg, entry.hostValue) || !bus.read(entry.reg, actual) || actual != entry.hostValue) {
        restore(bus);
        return false;
      }
    }
    return true;
  }

  template <class Bus> bool restore(Bus &bus)
  {
    bool allOk = true;
    for (size_t i = kRegCount; i > 0; --i) {
      const size_t idx = i - 1;
      if (!dirty_[idx]) continue;
      const uint8_t reg = pind_const::kHostRepeaterTune[idx].reg;
      uint8_t current = 0;
      if (!bus.read(reg, current)) {
        allOk = false;
        continue;
      }
      if (current != saved_[idx]) {
        uint8_t actual = 0;
        if (!bus.write(reg, saved_[idx]) || !bus.read(reg, actual) || actual != saved_[idx]) {
          allOk = false;
          continue;
        }
      }
      dirty_[idx] = false;
    }
    return allOk;
  }

  uint8_t savedAt(size_t idx) const { return idx < kRegCount ? saved_[idx] : 0; }
  bool dirtyAt(size_t idx) const { return idx < kRegCount ? dirty_[idx] : false; }

 private:
  uint8_t saved_[kRegCount] = {};
  bool dirty_[kRegCount] = {};
};

}   // namespace pianousbhost
#endif   // PIANO_USBHOST_PIN_D_POLICY_H
