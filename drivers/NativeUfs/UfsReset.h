// SPDX-License-Identifier: BSD-2-Clause-Patent
// The controller reset and re-establishment sequence, written from the JEDEC UFSHCI v3.0/v4.0 register model
// (the host controller reset HCE 0 then 1; the UIC DME commands including DME_LINKSTARTUP; NOP OUT; TEST UNIT
// READY) and the SM8750's public UFS vendor register offsets. Nothing else is referenced: the sequence runs on
// the same operations the bring-up already uses in this driver (the request list start, the NOP OUT, the
// device's queries), so the reset re-establishes exactly what the bring-up established. The boot firmware's
// QMP PHY table is the firmware's: it is neither captured nor rewritten.
//
// Port (the driver's reset port and the host test's model implement it; every operation is one the bring-up
// already has):
//   uint32_t read32 (unsigned offset);               // controller register, ordered
//   void write32 (unsigned offset, uint32_t value);  // controller register, ordered
//   bool waitReg (unsigned offset, uint32_t mask, uint32_t value, uint32_t timeoutMs);   // bounded wait
//   bool dmeGet (uint32_t attribute, uint32_t selector, uint32_t *value);   // UIC DME_GET
//   bool dmeSet (uint32_t attribute, uint32_t selector, uint32_t value);    // UIC DME_SET
//   bool linkStartup ();                            // UIC DME_LINKSTARTUP (0x16)
//   bool waitPowerMode ();                          // the power-mode switch settled (IS.UPMS; HCS.UPMCRS PWR_LOCAL)
//   bool startQueue ();                             // the request list back (RootQueue.h's hostStartQueue)
//   bool nopOut (uint32_t timeoutUs);               // NOP OUT (RootCommands.h's hostNop's command)
//   bool deviceInit (uint32_t timeoutMs);           // the device's init queries (RootDevice.h's reads)
//   bool unitReady ();                             // TEST UNIT READY; false while a Unit Attention stands
//   void delayUs (uint32_t us); void sleepMs (uint32_t ms);
#pragma once
#include <stdint.h>

namespace ufs_reset {

// The controller's vendor configuration the reset clears: read once while the link is static (AHIT reads 0),
// written back around the link startup. SM8750 UFS controller offsets (public).
enum : unsigned {
  kVendorRegCount = 9,
};
static constexpr uint32_t kVendorRegs[kVendorRegCount] = { 0xc0, 0xc4, 0xd0, 0xd8, 0xdc, 0xe0, 0xf8, 0xfc, 0x284c };

// The bounded budgets of the sequence.
static constexpr unsigned kHostResets = 5;
static constexpr unsigned kLinkStartups = 3;
static constexpr unsigned kNops = 10;
static constexpr uint32_t kNopTimeoutUs = 50000;
static constexpr uint32_t kDeviceInitMs = 1500;
static constexpr uint32_t kHceStopMs = 10;
static constexpr uint32_t kHceStartDelayUs = 100;
static constexpr uint32_t kHceStartMs = 1000;
static constexpr unsigned kUnitAttentions = 3;

enum : uint32_t {
  kDmeTxLaneFsm = 0x41U,            // TX lane FSM state — the attribute the bring-up's link check reads
  kCapturePowerMode = 0xffffffffU,   // the power-mode capture slot: the port answers it with the device's
                                     // current power mode (the value the bring-up's state line reads)
};

// The UniPro attributes the reset captures while the link is static and replays with DME_SET after the link
// startup, so the controller comes back at the gear, lane count and power mode it ran (not the slow PWM-G1 the
// startup alone leaves). UniPro attribute IDs (public).
enum : uint32_t {
  kDmePaActiveTxDataLanes = 0x1560U,
  kDmePaTxGear = 0x1568U,
  kDmePaTxTermination = 0x1569U,
  kDmePaHsSeries = 0x156AU,
  kDmePaActiveRxDataLanes = 0x1580U,
  kDmePaRxGear = 0x1583U,
  kDmePaRxTermination = 0x1584U,
  kDmePaPwrMode = 0x1571U,
  kDmePaTActivate = 0x15A8U,
  kDmePaHibern8Time = 0x15A7U,
};
static constexpr unsigned kResetCaptureCount = 10;
static constexpr uint32_t kResetAttributes[kResetCaptureCount] = {
  kDmePaActiveTxDataLanes, kDmePaTxGear, kDmePaTxTermination, kDmePaHsSeries,
  kDmePaActiveRxDataLanes, kDmePaRxGear, kDmePaRxTermination,
  kDmePaTActivate, kDmePaHibern8Time, kDmePaPwrMode,
};

// One DME capture, replayed with DME_SET when the link comes back.
struct DmeCapture {
  uint32_t attribute = 0;
  uint32_t selector = 0;
  uint32_t value = 0;
  bool valid = false;
};

// The link's static state, captured while AHIT reads 0 (nothing in flight, auto-hibernate off — the caller's
// moment, before the runtime timer starts): the vendor configuration above, and the UniPro attributes the link
// startup would otherwise leave at PWM-G1. A capture the device refuses stays invalid and is not replayed.
struct Snapshot {
  uint32_t vendor[kVendorRegCount] = {};
  DmeCapture captures[kResetCaptureCount] = {};
  unsigned captureCount = 0;
  bool valid = false;
};

// Capture the static state. The vendor registers are always read; each UniPro attribute is marked valid only
// when the device answers it.
template <class Port>
static inline Snapshot take (Port &port)
{
  Snapshot snap;
  for (unsigned i = 0; i < kVendorRegCount; ++i) snap.vendor[i] = port.read32 (kVendorRegs[i]);
  snap.captureCount = kResetCaptureCount;
  for (unsigned i = 0; i < kResetCaptureCount; ++i) {
    DmeCapture &cap = snap.captures[i];
    cap.attribute = kResetAttributes[i];
    cap.selector = 0;
    uint32_t value = 0;
    if (port.dmeGet (cap.attribute, 0, &value)) { cap.value = value; cap.valid = true; }
  }
  snap.valid = true;
  return snap;
}

// Replay the valid captures with DME_SET, in order. False when the device refuses one.
template <class Port>
static inline bool replay (Port &port, const DmeCapture *caps, unsigned count)
{
  for (unsigned i = 0; i < count; ++i) {
    if (!caps[i].valid) continue;
    if (!port.dmeSet (caps[i].attribute, caps[i].selector, caps[i].value)) return false;
  }
  return true;
}

template <class Port>
static inline void writeVendor (Port &port, const Snapshot &snap)
{
  for (unsigned i = 0; i < kVendorRegCount; ++i) port.write32 (kVendorRegs[i], snap.vendor[i]);
}

// The reset, per the spec's host controller reset and the driver's own link path: HCE 0 and wait the clear, a
// short quiesce, HCE 1 and wait the set; the vendor configuration back; DME_LINKSTARTUP (bounded); the captured
// UniPro attributes back (DME_SET) and the power-mode switch waited to settle; the vendor configuration back
// again; the request list; NOP OUT (bounded); the device's init queries and TEST UNIT READY clearing the Unit
// Attention (bounded). The whole chain is tried up to kHostResets times; false when every try failed.
template <class Port>
static inline bool recover (Port &port, const Snapshot &snap)
{
  if (!snap.valid) return false;
  for (unsigned attempt = 0; attempt < kHostResets; ++attempt) {
    port.write32 (0x34, 0);                                  // HCE: stop
    if (!port.waitReg (0x34, 1, 0, kHceStopMs)) continue;
    port.delayUs (kHceStartDelayUs);
    port.write32 (0x34, 1);                                  // HCE: start
    if (!port.waitReg (0x34, 1, 1, kHceStartMs)) continue;
    writeVendor (port, snap);
    bool linked = false;
    for (unsigned i = 0; i < kLinkStartups; ++i)
      if (port.linkStartup ()) { linked = true; break; }
    if (!linked) continue;
    // The gear, lanes and power mode the startup left at PWM-G1, back as captured; then wait the power-mode
    // switch to settle on PWR_LOCAL before the vendor configuration and the request list go back.
    if (!replay (port, snap.captures, snap.captureCount)) continue;
    bool pwrRequested = false;
    for (unsigned i = 0; i < snap.captureCount; ++i)
      if (snap.captures[i].valid && snap.captures[i].attribute == kDmePaPwrMode) pwrRequested = true;
    if (pwrRequested && !port.waitPowerMode ()) continue;
    writeVendor (port, snap);
    if (!port.startQueue ()) continue;
    bool nop = false;
    for (unsigned i = 0; i < kNops; ++i)
      if (port.nopOut (kNopTimeoutUs)) { nop = true; break; }
    if (!nop) continue;
    if (!port.deviceInit (kDeviceInitMs)) continue;
    bool ready = false;
    for (unsigned i = 0; i < kUnitAttentions; ++i)
      if (port.unitReady ()) { ready = true; break; }
    if (!ready) continue;
    return true;
  }
  return false;
}

}  // namespace ufs_reset
