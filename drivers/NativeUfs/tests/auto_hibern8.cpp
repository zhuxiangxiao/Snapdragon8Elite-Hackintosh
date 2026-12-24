// SPDX-License-Identifier: BSD-2-Clause-Patent
// The auto-hibernate path: the 150 ms default's AHIT encoding and round trip, the engine's unexpected-Hibern8
// error rule (UHES / UHXS with auto-hibernate on and no manual command, versus a manual Hibern8 that suppresses
// it), and the S2R suspend clearing the runtime timer and the wake putting it back.
#include "UfsModel.h"
#include "../UfsAsyncQueue.h"

// A minimal controller + port for the engine's interrupt handling: the IS / IE / doorbell registers and the
// recorded recovery schedule. (The full device model above drives the S2R path; this only exercises the engine's
// AH8 verdict.)
struct Ah8Mmio {
  uint32_t regs[64] = {};
  uint32_t read32 (unsigned offset) { return regs[offset / 4]; }
  void write32 (unsigned offset, uint32_t value)
  {
    if (offset == 0x20) regs[0x20 / 4] &= ~value;   // IS: write-one-to-clear
    else regs[offset / 4] = value;
  }
};
struct Ah8Port {
  bool locked = false;
  unsigned recoveries = 0;
  void lockIrq () { locked = true; }
  void unlockIrq () { locked = false; }
  uint64_t now () { return 1000; }
  uint32_t readOcs (unsigned) { return 0; }
  void wakeDirect (unsigned, int, uint32_t, bool) {}
  void scheduleDelivery (unsigned) {}
  void armTimeout (uint64_t) {}
  void cancelTimeout () {}
  void lockTimeout () {}
  void unlockTimeout () {}
  void scheduleRecovery () { ++recoveries; }
  void prepareRequeue (unsigned) {}
};
static Ah8Mmio ah8Mmio;
static Ah8Port ah8Port;
static UfsSdbQueue<Ah8Mmio> ah8Queue (ah8Mmio);
static UfsAsyncEngine<UfsSdbQueue<Ah8Mmio>, Ah8Port> ah8Engine (ah8Queue, ah8Port);

int main ()
{
  // ---- The 150 ms default's AHIT encoding and round trip -------------------------------------------------
  assert (ufsAhitEncode (150) == 0xc96);                       // 1 ms scale: (3 << 10) | 150
  assert (ufsAhitMicros (ufsAhitEncode (150)) == 150000);      // the encoded value decodes back to 150 ms
  assert (ufsAhitMicros (0xc96) == 150000);
  assert (ufsAhitEncode (9) == 0 && ufsAhitEncode (100001) == 0);   // outside the bounds: refused

  // ---- The engine's unexpected-Hibern8 error rule ---------------------------------------------------------
  // Auto-hibernate on, no manual command: an unexpected UHES or UHXS is an error.
  assert (ufsAsyncAutoHibern8Error (0x40, true, false));       // UHES (IS bit 6)
  assert (ufsAsyncAutoHibern8Error (0x20, true, false));       // UHXS (IS bit 5)
  // A manual DME_HIBERNATE_ENTER/EXIT in progress: the same bits are the manual command's, not an error.
  assert (!ufsAsyncAutoHibern8Error (0x40, true, true));
  assert (!ufsAsyncAutoHibern8Error (0x20, true, true));
  // Auto-hibernate off: no error either way.
  assert (!ufsAsyncAutoHibern8Error (0x40, false, false));
  // Nothing in IS: no error.
  assert (!ufsAsyncAutoHibern8Error (0, true, false));

  // ---- The engine's interrupt verdict: an unexpected UHES starts a recovery, a manual one does not --------
  ah8Engine.reset (32);
  ah8Port.recoveries = 0;
  ah8Engine.setAutoHibern8 (true);
  ah8Mmio.regs[0x20 / 4] |= 0x40;                              // the timer hibernated the link unexpectedly
  assert (ah8Engine.handleInterrupt () == 0);                  // nothing completed, but...
  assert (ah8Engine.isRecovering () && ah8Port.recoveries == 1 && ah8Engine.fatalCount == 1);
  assert (ah8Engine.finishRecovery (true, false) == 0);        // clear the recovery state
  // A manual hibernate in progress: the same UHES is masked out (the engine drops the Hibern8 bits from its mask).
  ah8Engine.reset (32);
  ah8Port.recoveries = 0;
  ah8Engine.setAutoHibern8 (true);
  ah8Engine.setManualHibern8 (true);
  ah8Mmio.regs[0x20 / 4] |= 0x40;
  assert (ah8Engine.handleInterrupt () == 0 && !ah8Engine.isRecovering () && ah8Port.recoveries == 0);

  // The manual-Hibern8 notice's W1C: a manual enter/exit's residual UHES / UHXS are cleared before the mask
  // lets them raise again, so a wake's Hibern8 exit is not mistaken for an auto-hibernate error.
  ah8Engine.reset (32);
  ah8Port.recoveries = 0;
  ah8Engine.setAutoHibern8 (true);
  ah8Engine.setManualHibern8 (true);
  ah8Mmio.regs[0x20 / 4] |= kUfsIrqHibern8;             // a manual enter/exit left UHES | UHXS set
  ah8Engine.setManualHibern8 (false);                   // clearing the manual flag W1Cs them first
  assert ((ah8Mmio.regs[0x20 / 4] & kUfsIrqHibern8) == 0);   // the residual bits are gone
  assert ((ah8Mmio.regs[0x24 / 4] & kUfsIrqHibern8) != 0);   // IE is back with the Hibern8 bits enabled

  // ---- S2R: the runtime timer is saved and cleared for the sleep, and back on the wake --------------------
  reset ();
  hostAutoHibernateStart (150);
  assert (reg (0x18) == 0xc96 && gPower.ahitRuntime == 0xc96);
  m.events.clear ();
  assert (hostSuspend () && gPower.ahitSaved == 0xc96 && reg (0x18) == 0);   // cleared before the link goes down
  assert (hostResume ());
  assert (reg (0x18) == 0xc96 && gPower.state == UfsPower::On);               // back as it was

  // A suspend that fails after the store froze and the QoS quiesced rolls them back: the abort leaves the
  // transport usable (state On, the queue released), not stuck -- the fatal check is the first step past them.
  reset ();
  hostAutoHibernateStart (150);
  reg (0x20) |= kUfsFatalStatus;             // the controller reports a fatal error
  m.events.clear ();
  assert (!hostSuspend ());                   // aborted at the fatal check (after store-suspend + qos + hold)
  assert (gPower.state == UfsPower::On && gPower.abortKind == UfsAbort::Link);
  assert (!gHostHeld);                        // the queue hold is released by the abort
  return 0;
}
