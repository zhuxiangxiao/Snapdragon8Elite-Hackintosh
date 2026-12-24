// SPDX-License-Identifier: BSD-2-Clause-Patent
// The clean-room reset (UfsReset.h) and the engine's recovery verdict: the snapshot takes the vendor configuration
// and the three DME phases, the recovery runs HCE 0 -> 1, the link startup, the request list, the NOP and the
// device's init within their bounds, the retries stop at the bound, and a failed recovery fails its held commands
// live when the stream may still move data and dead when the controller is confirmed stopped. Standalone: the
// vendor register 0x284c sits past the device model's register window, so the test supplies its own registers.
#include "../UfsReset.h"
#include "../UfsAsyncQueue.h"
#include "../SmmuTakeover.h"   // the S2CR fault type the reset-failure circuit breaker writes
#include <cassert>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

// The reset port: a register map (sparse, so the vendor's 0x284c fits), the recorded operation order, and the
// failure injection the retry-bound tests use.
struct ResetPort {
  std::map<unsigned, uint32_t> regs;
  std::vector<std::string> ops;
  bool failWait = false;
  bool failLink = false;
  bool failNop = false;
  bool failInit = false;
  bool failUnit = false;
  bool failPower = false;
  unsigned linkCalls = 0, nopCalls = 0, unitCalls = 0, dmeGets = 0, powerModeCalls = 0;
  uint32_t read32 (unsigned offset) { auto it = regs.find (offset); return it == regs.end () ? 0 : it->second; }
  void write32 (unsigned offset, uint32_t value)
  {
    regs[offset] = value;
    ops.push_back (offset == 0x34 && !value ? "hce0" : offset == 0x34 ? "hce1" : "w");
  }
  bool waitReg (unsigned, uint32_t, uint32_t, uint32_t) { ops.push_back ("wait"); return !failWait; }
  bool dmeGet (uint32_t, uint32_t, uint32_t *value) { ++dmeGets; *value = 0x2a; return true; }
  bool dmeSet (uint32_t attribute, uint32_t, uint32_t) { ops.push_back ("dme" + std::to_string (attribute)); return true; }
  bool linkStartup () { ++linkCalls; ops.push_back ("link"); return !failLink; }
  bool waitPowerMode () { ++powerModeCalls; ops.push_back ("pwr"); return !failPower; }
  bool startQueue () { ops.push_back ("queue"); return true; }
  bool nopOut (uint32_t) { ++nopCalls; ops.push_back ("nop"); return !failNop; }
  bool deviceInit (uint32_t) { ops.push_back ("init"); return !failInit; }
  bool unitReady () { ++unitCalls; ops.push_back ("tur"); return !failUnit; }
  void delayUs (uint32_t) { ops.push_back ("delay"); }
  void sleepMs (uint32_t) { ops.push_back ("sleep"); }
  // The index of the first `token`, or the end when it never ran.
  size_t at (const char *token) const
  {
    for (size_t i = 0; i < ops.size (); ++i) if (ops[i] == token) return i;
    return ops.size ();
  }
};

int main ()
{
  // ---- The snapshot: the vendor configuration and the UniPro attributes, captured while the link is static ----
  {
    ResetPort port;
    for (unsigned i = 0; i < ufs_reset::kVendorRegCount; ++i) port.regs[ufs_reset::kVendorRegs[i]] = 0xa0000000u + i;
    const ufs_reset::Snapshot snap = ufs_reset::take (port);
    assert (snap.valid);
    for (unsigned i = 0; i < ufs_reset::kVendorRegCount; ++i) assert (snap.vendor[i] == 0xa0000000u + i);
    assert (port.dmeGets == ufs_reset::kResetCaptureCount);   // the UniPro attributes the startup would lose
    assert (snap.captureCount == ufs_reset::kResetCaptureCount);
    // The gear, lanes, termination, HSSeries, power mode and timers, captured in order.
    static const uint32_t expected[ufs_reset::kResetCaptureCount] = {
      ufs_reset::kDmePaActiveTxDataLanes, ufs_reset::kDmePaTxGear, ufs_reset::kDmePaTxTermination,
      ufs_reset::kDmePaHsSeries, ufs_reset::kDmePaActiveRxDataLanes, ufs_reset::kDmePaRxGear,
      ufs_reset::kDmePaRxTermination, ufs_reset::kDmePaTActivate, ufs_reset::kDmePaHibern8Time, ufs_reset::kDmePaPwrMode,
    };
    for (unsigned i = 0; i < ufs_reset::kResetCaptureCount; ++i)
      assert (snap.captures[i].valid && snap.captures[i].attribute == expected[i]);
  }

  // ---- A healthy recovery runs the whole chain in order and succeeds --------------------------------------
  {
    ResetPort port;
    for (unsigned i = 0; i < ufs_reset::kVendorRegCount; ++i) port.regs[ufs_reset::kVendorRegs[i]] = 0x11;
    const ufs_reset::Snapshot snap = ufs_reset::take (port);
    port.ops.clear ();
    assert (ufs_reset::recover (port, snap));
    // HCE 0 before HCE 1; the link before the attributes; the captured attributes (DME_SET, PA_PWRMode among
    // them) before the power-mode wait; the power-mode wait before the request list; the NOP before the init
    // queries; the init before the unit ready.
    const std::string pwrMode = "dme" + std::to_string (static_cast<uint32_t> (ufs_reset::kDmePaPwrMode));
    assert (port.at ("hce0") < port.at ("hce1"));
    const std::string tAct = "dme" + std::to_string (static_cast<uint32_t> (ufs_reset::kDmePaTActivate));
    const std::string h8Time = "dme" + std::to_string (static_cast<uint32_t> (ufs_reset::kDmePaHibern8Time));
    assert (port.at ("link") < port.at (tAct.c_str ()));
    assert (port.at (tAct.c_str ()) < port.at (pwrMode.c_str ()));
    assert (port.at (h8Time.c_str ()) < port.at (pwrMode.c_str ()));
    assert (port.at (pwrMode.c_str ()) < port.at ("pwr"));
    assert (port.at ("pwr") < port.at ("queue"));                  // the request list after the switch settled
    assert (port.at ("nop") < port.at ("init"));
    assert (port.at ("init") < port.at ("tur"));
    assert (port.linkCalls == 1 && port.nopCalls == 1 && port.unitCalls == 1);
    assert (port.powerModeCalls == 1);                             // the power-mode switch waited once
    // The vendor configuration is written back around the link startup (twice: before and after).
    unsigned vendorWrites = 0;
    for (const std::string &op : port.ops) if (op == "w") ++vendorWrites;
    assert (vendorWrites == 2 * ufs_reset::kVendorRegCount);
  }

  // ---- The retries stop at their bounds --------------------------------------------------------------------
  {
    // The link never comes up: kLinkStartups tries per host reset, kHostResets host resets in all.
    ResetPort port;
    for (unsigned i = 0; i < ufs_reset::kVendorRegCount; ++i) port.regs[ufs_reset::kVendorRegs[i]] = 0x11;
    const ufs_reset::Snapshot snap = ufs_reset::take (port);
    port.failLink = true;
    assert (!ufs_reset::recover (port, snap));
    assert (port.linkCalls == ufs_reset::kLinkStartups * ufs_reset::kHostResets);
    // The host controller reset never takes: no link startup is ever reached.
    ResetPort port2;
    for (unsigned i = 0; i < ufs_reset::kVendorRegCount; ++i) port2.regs[ufs_reset::kVendorRegs[i]] = 0x11;
    const ufs_reset::Snapshot snap2 = ufs_reset::take (port2);
    port2.failWait = true;
    assert (!ufs_reset::recover (port2, snap2));
    assert (port2.linkCalls == 0);
  }

  // ---- The engine's recovery verdict: live when the stream may move, dead when it is confirmed stopped ------
  {
    struct EngMmio {
      uint32_t regs[64] = {};
      uint32_t read32 (unsigned offset) { return regs[offset / 4]; }
      void write32 (unsigned offset, uint32_t value)
      {
        if (offset == 0x20) regs[0x20 / 4] &= ~value;
        else regs[offset / 4] = value;
      }
    };
    struct EngPort {
      bool locked = false;
      std::vector<int> wakeLive;
      void lockIrq () { locked = true; }
      void unlockIrq () { locked = false; }
      uint64_t now () { return 1000; }
      uint32_t readOcs (unsigned) { return 0; }
      void wakeDirect (unsigned, int, uint32_t, bool live) { wakeLive.push_back (live ? 1 : 0); }
      void scheduleDelivery (unsigned) {}
      void armTimeout (uint64_t) {}
      void cancelTimeout () {}
      void lockTimeout () {}
      void unlockTimeout () {}
      void scheduleRecovery () {}
      void prepareRequeue (unsigned) {}
    };
    static EngMmio engMmio;
    static EngPort engPort;
    static UfsSdbQueue<EngMmio> engQueue (engMmio);
    static UfsAsyncEngine<UfsSdbQueue<EngMmio>, EngPort> engine (engQueue, engPort);

    // A fatal status takes the command back; a recovery that could not stop the DMA fails it live (its pages stay
    // with it), and one that confirmed the controller stopped fails it dead.
    engine.reset (32);
    engPort.wakeLive.clear ();
    assert (engine.submitDirect (0, 0, 2000));                   // the port's clock reads 1000
    engMmio.regs[0x20 / 4] |= kUfsIrqFatal;
    assert (engine.handleInterrupt () == 0 && engine.isRecovering ());
    assert (engine.finishRecovery (false, true) == 0);            // dmaStopped: the stream is fenced
    assert (engPort.wakeLive.size () == 1 && engPort.wakeLive[0] == 0);   // live false: no stray DMA
    // The same, with the controller merely erroring (not confirmed stopped): the command stays live.
    engine.reset (32);
    engPort.wakeLive.clear ();
    assert (engine.submitDirect (0, 0, 2000));
    engMmio.regs[0x20 / 4] |= kUfsIrqFatal;
    assert (engine.handleInterrupt () == 0 && engine.isRecovering ());
    assert (engine.finishRecovery (false, false) == 0);           // not stopped: the pages stay with the command
    assert (engPort.wakeLive.size () == 1 && engPort.wakeLive[0] == 1);   // live true
  }

  // ---- The reset-failure circuit breaker's S2CR fault type (the constant it writes) --------------------------
  {
    // S2CR type FAULT: bits 17:16 == 2, the hardware cut-off for a stream whose controller reset ended
    // unrecovered. The breaker writes it to the UFS stream's S2CR register (0xc00 + 4 * slot).
    assert (kSmmuS2crFault == 0x20000U && (kSmmuS2crFault >> 16) == 2U);
    const unsigned slot = 5;                        // a context bank the planner assigned
    std::map<unsigned, uint32_t> s2cr;
    s2cr[0xc00 + 4 * slot] = kSmmuS2crFault;        // the breaker's write
    assert (s2cr.at (0xc00 + 4 * slot) == kSmmuS2crFault);
  }

  return 0;
}
