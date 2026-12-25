// SPDX-License-Identifier: BSD-2-Clause-Patent
// The async engine (UfsAsyncQueue.h) and the CPU QoS hold (UfsCpuQos.h) against a minimal register-and-port
// model: the 31+1 slot pool, out-of-order completions, the direct-wait wake (zero hop), the OCS re-read, the
// timeout watchdog (never a clean-doorbell write), the fatal reap and requeue, the callback delivery outside the
// interrupt lock, the QoS state machine and its Quiesce-vs-End race. Standalone: the engine is freestanding, so
// the test supplies its own registers and port rather than the full device model.
#include "../UfsAsyncQueue.h"
#include "../UfsCpuQos.h"
#include <cassert>
#include <cstdint>
#include <vector>

// The controller's registers the engine touches: IS (0x20, write-one-to-clear), IE (0x24), the doorbells (0x58)
// and the clean-doorbell register (0x78, which a timeout must never write).
struct MockMmio {
  uint32_t regs[64] = {};
  std::vector<unsigned> writes;   // every write32 offset, in order
  uint32_t read32 (unsigned offset) { return regs[offset / 4]; }
  void write32 (unsigned offset, uint32_t value)
  {
    writes.push_back (offset);
    if (offset == 0x20) regs[0x20 / 4] &= ~value;   // IS: write-one-to-clear
    else if (offset == 0x58) regs[0x58 / 4] |= value;   // UTRLDBR: write-one-to-set
    else regs[offset / 4] = value;
  }
  bool wroteClean () const { for (unsigned o : writes) if (o == 0x78) return true; return false; }
};
static MockMmio mmio;

// The engine's port: a test clock, the OCS the model reports per slot (optionally invalid on the first read, to
// exercise the re-read), and the recorded wakes / deliveries / timeouts / recoveries / requeue preps. The lock
// depth lets a test assert a delivery landed outside the interrupt lock while the OCS read ran inside it.
struct MockPort {
  uint64_t clock = 1000;
  uint32_t ocs[kUfsMaxSlots] = {};
  bool ocsFirstInvalid[kUfsMaxSlots] = {};
  bool locked = false;
  unsigned readOcsInIrq = 0;
  std::vector<unsigned> wakes;
  std::vector<int> wakeStatus;
  unsigned deliveries = 0;
  uint64_t armedTimeout = 0;
  unsigned cancels = 0;
  unsigned recoveries = 0;
  std::vector<unsigned> requeues;
  void lockIrq () { locked = true; }
  void unlockIrq () { locked = false; }
  uint64_t now () { return clock; }
  uint32_t readOcs (unsigned slot)
  {
    if (locked) ++readOcsInIrq;
    if (ocsFirstInvalid[slot]) { ocsFirstInvalid[slot] = false; return kUfsOcsInvalid; }
    return ocs[slot];
  }
  void wakeDirect (unsigned slot, int status, uint32_t ocs, bool live)
  {
    assert (!locked && "a direct wake landed inside the interrupt lock");
    (void) ocs; (void) live;
    wakes.push_back (slot);
    wakeStatus.push_back (status);
  }
  void scheduleDelivery (unsigned count) { assert (!locked); deliveries += count; }
  void armTimeout (uint64_t deadline) { assert (!locked); armedTimeout = deadline; }
  void cancelTimeout () { assert (!locked); ++cancels; }
  void lockTimeout () {}
  void unlockTimeout () {}
  void scheduleRecovery () { assert (!locked); ++recoveries; }
  void prepareRequeue (unsigned slot) { assert (!locked); requeues.push_back (slot); }
};
static MockPort port;

// The CPU QoS hold's port: a test clock (1 tick per us), a hold handle, and the recorded arm / cancel. The locks
// are no-ops (the state machine is exercised single-threaded, with the interleavings played out by hand).
struct MockQosPort {
  uint64_t clock = 1000;
  int nextHandle = 0;
  bool held = false;
  int heldHandle = -1;
  bool armed = false;
  uint64_t armedAt = 0;
  unsigned cancels = 0;
  uint64_t now () { return clock; }
  uint64_t ticks (uint32_t us) { return uint64_t (us); }
  int hold (uint32_t limitUs) { (void) limitUs; held = true; heldHandle = nextHandle++; return heldHandle; }
  void release (int handle) { assert (handle == heldHandle); held = false; heldHandle = -1; }
  bool wanted () { return true; }
  void arm (uint64_t delayTicks) { armed = true; armedAt = clock + delayTicks; }
  void cancel () { ++cancels; armed = false; }
  void lock () {}
  void unlock () {}
};

static UfsSdbQueue<MockMmio> queue (mmio);
static UfsAsyncEngine<UfsSdbQueue<MockMmio>, MockPort> engine (queue, port);

// A callback-mode completion: the caller's callback runs in the deferred delivery, recorded here.
struct CallbackRecord { int slot; int status; uint32_t ocs; bool live; };
static std::vector<CallbackRecord> callbacks;
static void testCallback (void *ctx, int status, uint32_t ocs, bool live)
{
  CallbackRecord r; r.slot = static_cast<int*> (ctx)[0]; r.status = status; r.ocs = ocs; r.live = live;
  callbacks.push_back (r);
}

int main ()
{
  // ---- The slot pool: 31 normal slots + 1 recovery slot -----------------------------------------------
  {
    UfsSlotPool pool;
    pool.init (32);
    assert (pool.count == 32 && pool.recoverySlot == 31 && pool.poolCount () == 31);
    assert (pool.freeCount () == 31);
    // The normal pool hands out slots 0..30; the 32nd (the recovery slot) is never handed out.
    for (unsigned i = 0; i < 31; ++i) assert (pool.tryAlloc () == int (i));
    assert (pool.tryAlloc () == -1 && pool.freeCount () == 0);
    assert (pool.peak == 31);
    for (unsigned i = 0; i < 31; ++i) assert (pool.free (i));
    assert (pool.isIdle ());
    // A batch is all-or-nothing: 3 slots at once, or none; more than free, or held, refuses.
    unsigned batch[3] = {};
    assert (pool.tryAllocBatch (3, batch) && batch[0] == 0 && batch[1] == 1 && batch[2] == 2);
    assert (pool.freeCount () == 28);
    unsigned one[1];
    assert (!pool.tryAllocBatch (29, one) && pool.freeCount () == 28);   // more than free: nothing taken
    assert (!pool.tryAllocBatch (1, one, true) && pool.freeCount () == 28);   // held: refused
    assert (pool.tryAlloc (true) == -1);
    assert (pool.free (0) && pool.free (31) == false);   // the recovery slot is not in the normal pool
  }

  // ---- Out-of-order direct-wait completion across 31 slots ----------------------------------------------
  {
    engine.reset (32);
    mmio.regs[0x58 / 4] = 0; mmio.regs[0x20 / 4] = 0;
    port.wakes.clear (); port.wakeStatus.clear ();
    for (unsigned s = 0; s < 31; ++s) {
      port.ocs[s] = 0;
      assert (engine.submitDirect (s, s, port.clock + 1000));   // entry == slot for the test
    }
    assert (engine.outstandingMask () == (1U << 31) - 1);
    // Complete in descending order: the wakes must arrive in completion order, not submit order.
    for (unsigned s = 30; s < 31; --s) {
      mmio.regs[0x58 / 4] &= ~(1U << s);   // the controller clears the doorbell
      mmio.regs[0x20 / 4] |= kUfsIrqUtrcs;
      assert (engine.handleInterrupt () == 1);
    }
    assert (port.wakes.size () == 31);
    for (unsigned i = 0; i < 31; ++i) {
      assert (port.wakes[i] == 30 - i && port.wakeStatus[i] == kUfsAsyncOk);
    }
    assert (engine.outstandingMask () == 0 && engine.completions == 31);
    assert (port.readOcsInIrq > 0);   // the OCS read ran inside the interrupt lock
  }

  // ---- The OCS re-read: an invalid first answer, a good second -------------------------------------------
  {
    engine.reset (32);
    mmio.regs[0x58 / 4] = 0; mmio.regs[0x20 / 4] = 0;
    port.wakes.clear (); port.wakeStatus.clear ();
    port.ocs[3] = 0;
    port.ocsFirstInvalid[3] = true;
    assert (engine.submitDirect (3, 3, port.clock + 1000));
    mmio.regs[0x58 / 4] &= ~(1U << 3);
    mmio.regs[0x20 / 4] |= kUfsIrqUtrcs;
    assert (engine.handleInterrupt () == 1);
    assert (port.wakes.size () == 1 && port.wakes[0] == 3);
    assert (port.wakeStatus[0] == kUfsAsyncOk);   // the re-read turned the invalid into a success
    assert (!port.ocsFirstInvalid[3]);
  }

  // ---- Callback mode: the completion waits on the ready ring, drained by the delivery ---------------------
  {
    engine.reset (32);
    mmio.regs[0x58 / 4] = 0; mmio.regs[0x20 / 4] = 0;
    callbacks.clear ();
    int slotArg = 7;
    port.ocs[7] = 0;
    assert (engine.submit (7, 7, port.clock + 1000, testCallback, &slotArg));
    mmio.regs[0x58 / 4] &= ~(1U << 7);
    mmio.regs[0x20 / 4] |= kUfsIrqUtrcs;
    assert (engine.handleInterrupt () == 1);
    assert (callbacks.empty () && port.deliveries == 1);   // scheduled, not yet run (outside the lock)
    assert (engine.drainCompletions () == 1);
    assert (callbacks.size () == 1 && callbacks[0].slot == 7 && callbacks[0].status == kUfsAsyncOk);
  }

  // ---- The timeout watchdog: a recovery, and never a clean-doorbell write ---------------------------------
  {
    engine.reset (32);
    mmio.regs[0x58 / 4] = 0; mmio.regs[0x20 / 4] = 0;
    port.wakes.clear (); port.recoveries = 0; port.cancels = 0;
    assert (engine.submitDirect (2, 2, port.clock + 100));
    const uint64_t past = port.clock + 500;
    assert (engine.checkTimeouts (past) == 0);
    assert (engine.isRecovering () && port.recoveries == 1 && port.cancels >= 1);
    assert (!mmio.wroteClean ());   // a timeout never writes UTRLCLR (0x78)
    assert (engine.timeouts == 1);
    // The taken-back command is held, not completed.
    assert (engine.outstandingMask () == 0);
  }

  // ---- A fatal interrupt: the completed ones finish, the rest are taken back, then requeued -----------------
  {
    engine.reset (32);
    mmio.regs[0x58 / 4] = 0; mmio.regs[0x20 / 4] = 0;
    port.wakes.clear (); port.requeues.clear (); port.recoveries = 0;
    port.ocs[0] = 0; port.ocs[1] = 0;
    assert (engine.submitDirect (0, 0, port.clock + 1000));
    assert (engine.submitDirect (1, 1, port.clock + 1000));
    // The controller completes slot 0, then a fatal status arrives.
    mmio.regs[0x58 / 4] &= ~(1U << 0);
    mmio.regs[0x20 / 4] |= kUfsIrqFatal;
    assert (engine.handleInterrupt () == 1);
    assert (port.wakes.size () == 1 && port.wakes[0] == 0 && port.wakeStatus[0] == kUfsAsyncOk);
    assert (engine.isRecovering () && engine.fatalCount == 1 && port.recoveries == 1);
    assert (engine.outstandingMask () == 0);   // slot 1 taken back (held), slot 0 completed
    // The reset brought the controller back: the taken-back command is prepped and rung again.
    assert (engine.finishRecovery (true, false) == 1);
    assert (port.requeues.size () == 1 && port.requeues[0] == 1);
    assert (engine.recoveredCount == 1 && !engine.isRecovering ());
    assert ((engine.outstandingMask () & (1U << 1)) != 0);   // rung again
  }

  // ---- The CPU QoS state machine: 44 us hold, 10 ms linger -------------------------------------------------
  {
    assert (kUfsCpuQosLimitUs == 44U && kUfsCpuQosLingerUs == 10000U);
    MockQosPort qos;
    UfsCpuQos q;
    ufsCpuQosBegin (qos, q);
    assert (q.inflight == 1 && q.handle >= 0 && qos.held);
    ufsCpuQosEnd (qos, q);
    assert (q.inflight == 0 && qos.armed && qos.armedAt == qos.clock + kUfsCpuQosLingerUs);   // linger armed
    qos.clock += kUfsCpuQosLingerUs;
    ufsCpuQosTimer (qos, q);
    assert (!qos.held && q.handle == -1 && !q.armed);   // released once idle for the linger
    // Two in flight: the first completion does not arm; the last does.
    qos.clock = 1000; qos.held = false; qos.armed = false; q = UfsCpuQos {};
    ufsCpuQosBegin (qos, q);
    ufsCpuQosBegin (qos, q);
    assert (q.inflight == 2);
    ufsCpuQosEnd (qos, q);
    assert (q.inflight == 1 && !qos.armed);   // still one in flight: no arm
    ufsCpuQosEnd (qos, q);
    assert (q.inflight == 0 && qos.armed);
  }

  // ---- The Quiesce-vs-End race: a quiesce landing before the arm suppresses the stray timer ----------------
  {
    MockQosPort qos;
    UfsCpuQos q;
    ufsCpuQosBegin (qos, q);                 // inflight 1, hold taken
    ufsCpuQosQuiesce (qos, q);               // sleep starts: quiesced, hold released, timer cancelled
    assert (q.quiesced && !qos.held && qos.cancels == 1);
    ufsCpuQosEnd (qos, q);                   // the last completion lands after the quiesce
    assert (q.inflight == 0 && !qos.armed);  // the in-lock check (!quiesced) suppressed the arm: no stray timer
    // Resume allows holds again.
    ufsCpuQosResume (qos, q);
    assert (!q.quiesced);
    ufsCpuQosBegin (qos, q);
    assert (qos.held && q.handle >= 0);      // a new command re-takes the hold
  }

  // ---- Several callbacks in one interrupt: the delivery count is the batch's, and the ring never drops --------
  {
    engine.reset (32);
    mmio.regs[0x58 / 4] = 0; mmio.regs[0x20 / 4] = 0;
    callbacks.clear ();
    port.deliveries = 0;
    int a = 9, b = 10;
    port.ocs[9] = 0;
    port.ocs[10] = 0;
    assert (engine.submit (9, 9, port.clock + 1000, testCallback, &a));
    assert (engine.submit (10, 10, port.clock + 1000, testCallback, &b));
    mmio.regs[0x58 / 4] &= ~((1U << 9) | (1U << 10));   // the controller clears both doorbells
    mmio.regs[0x20 / 4] |= kUfsIrqUtrcs;
    assert (engine.handleInterrupt () == 2);            // both reaped in the one interrupt
    assert (port.deliveries == 2);                      // scheduleDelivery got the batch count (the workers share it)
    assert (engine.readyDrops == 0);                    // the ready ring never dropped a completion
    assert (engine.drainCompletions () == 2);
    assert (callbacks.size () == 2 && callbacks[0].slot == 9 && callbacks[1].slot == 10);
  }

  // ---- ufsCpuQosTimer re-arm vs Quiesce: a partial linger re-arms under the lock, a quiesce suppresses it -----
  {
    MockQosPort qos;
    UfsCpuQos q;
    ufsCpuQosBegin (qos, q);
    ufsCpuQosEnd (qos, q);                       // arms the 10 ms linger
    qos.clock += kUfsCpuQosLingerUs / 2;          // only half the linger has elapsed
    ufsCpuQosTimer (qos, q);                     // partial: re-arm for the remainder (the hold stays taken)
    assert (qos.armed && qos.held);
    ufsCpuQosQuiesce (qos, q);                   // the sleep: quiesced, hold released, timer cancelled
    assert (q.quiesced && !qos.armed && qos.cancels >= 1);
    ufsCpuQosTimer (qos, q);                     // fires after the quiesce: quiesced suppresses any re-arm
    assert (!qos.armed);
  }

  // ---- Default construction + bind: the kext's deferred-init path submits and reaps ------------------------
  {
    UfsSdbQueue<MockMmio> sdb;
    UfsAsyncEngine<UfsSdbQueue<MockMmio>, MockPort> bound;
    sdb.bind (&mmio);
    bound.bind (&sdb, &port);
    mmio.regs[0x58 / 4] = 0; mmio.regs[0x20 / 4] = 0;
    port.wakes.clear (); port.wakeStatus.clear ();
    port.ocs[5] = 0;
    assert (bound.submitDirect (5, 5, port.clock + 1000));
    mmio.regs[0x58 / 4] &= ~(1U << 5);   // the controller clears the doorbell
    mmio.regs[0x20 / 4] |= kUfsIrqUtrcs;
    assert (bound.handleInterrupt () == 1);
    assert (port.wakes.size () == 1 && port.wakes[0] == 5 && port.wakeStatus[0] == kUfsAsyncOk);
  }

  // ---- Per-slot UfsStoreAsync callback race: slot reuse inside releaseSlot must not clobber done/ctx -------
  {
    engine.reset (32);
    mmio.regs[0x58 / 4] = 0; mmio.regs[0x20 / 4] = 0;
    UfsSlotPool pool;
    pool.init (32);
    UfsStoreAsync storeSlots[kUfsMaxSlots] = {};

    struct ReqState {
      unsigned id = 0;
      unsigned deliveries = 0;
      int lastOk = -1;
      bool lastLive = false;
    };
    auto onStoreDone = [] (void *ctx, int ok, bool live) {
      auto *r = static_cast<ReqState *> (ctx);
      ++r->deliveries;
      r->lastOk = ok;
      r->lastLive = live;
    };

    // Saturate all 31 data slots so the freed slot is deterministically the only slot available for immediate reuse.
    ReqState initialReqs[31] = {};
    for (unsigned s = 0; s < 31; ++s) {
      const int taken = pool.tryAlloc ();
      assert (taken == int (s));
      initialReqs[s].id = s;
      port.ocs[s] = 0;
      storeSlots[s].slot = s;
      storeSlots[s].done = onStoreDone;
      storeSlots[s].ctx = &initialReqs[s];
      assert (engine.submit (s, s, port.clock + 1000,
                             [] (void *ref, int status, uint32_t, bool live) {
                               auto *sa = static_cast<UfsStoreAsync *> (ref);
                               // Driven by the harness hook below.
                               (void) sa; (void) status; (void) live;
                             },
                             &storeSlots[s]));
    }
    assert (pool.freeCount () == 0);

    // Re-bind slot 7 with a real delivery handler that simulates another CPU immediately taking slot 7 inside
    // releaseSlot() and overwriting storeSlots[7] with replacementReq before the completion callback runs.
    mmio.regs[0x58 / 4] &= ~(1U << 7);
    mmio.regs[0x20 / 4] |= kUfsIrqUtrcs;
    assert (engine.handleInterrupt () == 1);
    assert (engine.drainCompletions () == 1);

    static UfsSlotPool *gRacePool = nullptr;
    static UfsStoreAsync *gRaceSlots = nullptr;
    static ReqState *gReplacementReq = nullptr;
    static void (*gOnStoreDone) (void *, int, bool) = nullptr;

    ReqState oldReq { 100, 0, -1, false };
    ReqState replacementReq { 200, 0, -1, false };
    gRacePool = &pool;
    gRaceSlots = storeSlots;
    gReplacementReq = &replacementReq;
    gOnStoreDone = onStoreDone;

    auto raceEngineCb = +[] (void *ref, int status, uint32_t, bool live) {
      auto *sa = static_cast<UfsStoreAsync *> (ref);
      const unsigned s = sa->slot;
      const int ok = (status == kUfsAsyncOk) ? 1 : 0;
      ufsStoreReleaseAndDeliver (*sa, ok, live, [&] () {
        assert (gRacePool->free (s));
        // Another core immediately takes the freed slot and overwrites gStoreAsync[s] before done() fires!
        if (gReplacementReq) {
          ReqState *next = gReplacementReq;
          gReplacementReq = nullptr;
          const int retaken = gRacePool->tryAlloc ();
          assert (retaken == int (s));
          gRaceSlots[s].slot = s;
          gRaceSlots[s].done = gOnStoreDone;
          gRaceSlots[s].ctx = next;
          assert (engine.submit (s, s, port.clock + 2000,
                                 +[] (void *r2, int st2, uint32_t, bool lv2) {
                                   auto *sa2 = static_cast<UfsStoreAsync *> (r2);
                                   const unsigned s2 = sa2->slot;
                                   ufsStoreReleaseAndDeliver (*sa2, st2 == kUfsAsyncOk ? 1 : 0, lv2, [&] () {
                                     assert (gRacePool->free (s2));
                                   });
                                 },
                                 &gRaceSlots[s]));
        }
      });
    };

    storeSlots[7].slot = 7;
    storeSlots[7].done = onStoreDone;
    storeSlots[7].ctx = &oldReq;
    assert (engine.submit (7, 7, port.clock + 1000, raceEngineCb, &storeSlots[7]));
    mmio.regs[0x58 / 4] &= ~(1U << 7);
    mmio.regs[0x20 / 4] |= kUfsIrqUtrcs;
    assert (engine.handleInterrupt () == 1);
    assert (engine.drainCompletions () == 1);

    // oldReq MUST receive its completion once; replacementReq MUST still be in flight (0 premature deliveries).
    assert (oldReq.deliveries == 1 && oldReq.lastOk == 1 && !oldReq.lastLive);
    assert (replacementReq.deliveries == 0);
    assert ((engine.outstandingMask () & (1U << 7)) != 0);

    // Complete replacementReq on slot 7 and confirm it delivers independently to replacementReq.
    mmio.regs[0x58 / 4] &= ~(1U << 7);
    mmio.regs[0x20 / 4] |= kUfsIrqUtrcs;
    assert (engine.handleInterrupt () == 1);
    assert (engine.drainCompletions () == 1);
    assert (oldReq.deliveries == 1);
    assert (replacementReq.deliveries == 1 && replacementReq.lastOk == 1);

    // Also verify the requeue-abort failure path under immediate slot overwrite.
    ReqState abortedReq { 300, 0, -1, false };
    ReqState afterAbortReq { 400, 0, -1, false };
    assert (pool.tryAlloc () == 7);
    storeSlots[7].slot = 7;
    storeSlots[7].done = onStoreDone;
    storeSlots[7].ctx = &abortedReq;
    ufsStoreReleaseAndDeliver (storeSlots[7], 0, false, [&] () {
      assert (pool.free (7));
      assert (pool.tryAlloc () == 7);
      storeSlots[7].slot = 7;
      storeSlots[7].done = onStoreDone;
      storeSlots[7].ctx = &afterAbortReq;
    });
    assert (abortedReq.deliveries == 1 && abortedReq.lastOk == 0);
    assert (afterAbortReq.deliveries == 0 && storeSlots[7].ctx == &afterAbortReq);
    assert (pool.free (7));

    // Drain remaining 30 saturated slots cleanly.
    for (unsigned s = 0; s < 31; ++s) {
      if (s == 7) continue;
      mmio.regs[0x58 / 4] &= ~(1U << s);
      mmio.regs[0x20 / 4] |= kUfsIrqUtrcs;
      assert (engine.handleInterrupt () == 1);
      assert (engine.drainCompletions () == 1);
      assert (pool.free (s));
    }
    assert (pool.isIdle () && engine.outstandingMask () == 0);
  }

  return 0;
}
