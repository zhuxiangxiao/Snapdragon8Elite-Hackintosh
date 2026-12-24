// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of BlockBarrier.h (the drain barrier the Data engine's flush/suspend path rides):
//   1. Single-threaded out-of-order concurrent requests with a one-shot barrier drain
//      (assignSeq / canStart / takeTicket / tryEnter / leave).
//   2. Concurrent doSynchronizeCache()-style callers strictly serialized by FIFO ticket order:
//      while normal I/O is in flight every caller is held (never a permanent NotReady/Busy), and
//      once the I/O drains the entries happen in ascending ticket order.
//   3. Multi-threaded randomized concurrent read/write traffic with periodic barriers: zero
//      ordering violations, zero deadlocks, every request accounted for.
#include "../BlockBarrier.h"
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace {

static void testSingleThreadedOutOfOrderDrain ()
{
  BlockBarrier b;
  const uint64_t r1 = b.assignSeq ();
  const uint64_t r2 = b.assignSeq ();
  const uint64_t r3 = b.assignSeq ();
  assert (b.canStart (r1) && b.canStart (r2) && b.canStart (r3));

  // R1 and R2 run concurrently.
  b.startRequest ();
  b.startRequest ();
  assert (b.inFlight == 2);

  // Flush F1 arrives while R1, R2 are in flight and R3 is queued.
  const uint64_t f1 = b.takeTicket ();
  assert (!b.tryEnter (f1, true, r3));
  assert (b.waiting && b.fenceSeq == r3);

  // R4 submitted after F1 must be held, while R3 (<= fenceSeq) may still start.
  const uint64_t r4 = b.assignSeq ();
  assert (b.canStart (r3));
  assert (!b.canStart (r4));

  // R3 starts; R1, R2, R3 finish out of order (R2, R3, R1).
  b.startRequest ();
  b.finishRequest ();
  assert (!b.tryEnter (f1, true, r4));
  b.finishRequest ();
  assert (!b.tryEnter (f1, true, r4));
  b.finishRequest ();
  assert (b.inFlight == 0);

  // Now F1 enters exclusively; R4 still held.
  assert (b.tryEnter (f1, true, r4));
  assert (b.active && !b.waiting);
  assert (!b.canStart (r4));

  // Second barrier F2 arrives while F1 is active -> must wait.
  const uint64_t f2 = b.takeTicket ();
  assert (!b.tryEnter (f2, true, r4));

  // F1 leaves -> R4 may start; F2 still waits for R4 (which was assigned before F2 became head).
  b.leave ();
  assert (!b.active);
  assert (b.canStart (r4));
  assert (!b.tryEnter (f2, true, r4));
  assert (b.waiting && b.fenceSeq == r4);

  b.startRequest ();
  b.finishRequest ();
  assert (b.tryEnter (f2, false, 0));
  b.leave ();
}

// Concurrent doSynchronizeCache() callers. Normal I/O is held in flight up front, so every
// synchronizer's first attempts are refused (it waits -- it never gets a permanent Busy); once the
// I/O drains, the entries happen in strictly ascending ticket order (FIFO serialization).
static void testConcurrentSynchronizersSerializeStrictly ()
{
  BlockBarrier b;
  std::mutex mu;
  std::atomic<unsigned> firstAttempts { 0 };   // synchronizers that have made >=1 (refused) attempt
  std::atomic<unsigned> entered { 0 };
  std::vector<uint64_t> entryTickets;          // guarded by mu

  // Hold a batch of normal I/O in flight so the synchronizers are genuinely held at first.
  constexpr unsigned kInFlight = 8;
  for (unsigned i = 0; i < kInFlight; ++i) {
    b.assignSeq ();
    b.startRequest ();
  }
  assert (b.inFlight == kInFlight);

  // Concurrent synchronizer callers: take a ticket under the queue lock, then loop tryEnter (the
  // engine's drain loop) until it owns exclusive quiescence.
  constexpr unsigned kCallers = 8;
  std::vector<std::thread> syncs;
  for (unsigned k = 0; k < kCallers; ++k) {
    syncs.emplace_back ([&] {
      uint64_t ticket;
      {
        std::lock_guard<std::mutex> lk (mu);
        ticket = b.takeTicket ();
      }
      bool attempted = false;
      for (;;) {
        bool enter;
        {
          std::lock_guard<std::mutex> lk (mu);
          enter = b.tryEnter (ticket, false, 0);
        }
        if (enter) {
          {
            std::lock_guard<std::mutex> lk (mu);
            // Exclusive quiescence: nothing in flight.
            assert (b.inFlight == 0);
            entryTickets.push_back (ticket);
            entered.fetch_add (1, std::memory_order_release);
          }
          // Simulate the flush's device work while holding exclusivity.
          std::this_thread::yield ();
          {
            std::lock_guard<std::mutex> lk (mu);
            b.leave ();
          }
          break;
        }
        if (!attempted) {
          attempted = true;
          firstAttempts.fetch_add (1, std::memory_order_release);
        }
        std::this_thread::yield ();
      }
    });
  }

  // Wait until every synchronizer has been held at least once (all are blocked by the in-flight I/O,
  // since tryEnter refuses while inFlight > 0 regardless of ticket order).
  while (firstAttempts.load (std::memory_order_acquire) < kCallers) std::this_thread::yield ();

  // Drain the held I/O; the synchronizers can now proceed, strictly in ticket order.
  {
    std::lock_guard<std::mutex> lk (mu);
    for (unsigned i = 0; i < kInFlight; ++i) b.finishRequest ();
  }
  assert (b.inFlight == 0);

  for (auto &t : syncs) t.join ();

  assert (entered.load (std::memory_order_acquire) == kCallers);
  // Strict FIFO: entries happened in exactly ascending ticket order 1..kCallers.
  assert (entryTickets.size () == static_cast<size_t> (kCallers));
  for (size_t i = 0; i < entryTickets.size (); ++i) assert (entryTickets[i] == i + 1);
  assert (b.finishedTicket == kCallers);
}

// Multi-threaded randomized concurrent read/write traffic with periodic barriers. The barrier
// contract: while any request assigned before the barrier is in flight or queued at/below the
// fence, the barrier waits; once it owns quiescence nothing may be in flight; requests assigned
// after the fence hold until the barrier leaves. Zero ordering violations, zero deadlocks.
static void testRandomizedConcurrentTrafficAndBarriers ()
{
  std::mutex mu;
  std::condition_variable cvWork, cvBarrier;
  BlockBarrier b;
  struct Item {
    uint64_t seq;
    bool isWrite;
  };
  std::deque<Item> queue;
  bool stop = false;
  std::atomic<uint64_t> medium { 0 };            // a trivial shared "medium" the workers read/write
  std::atomic<uint64_t> completed { 0 };
  std::atomic<uint64_t> maxConcurrent { 0 };
  std::atomic<unsigned> orderingViolations { 0 };
  std::atomic<unsigned> barrierHits { 0 };

  // Deterministic per-run PRNG, used only by the producer thread (no shared-RNG race).
  uint64_t rngState = 0x9E3779B97F4A7C15ULL;
  auto nextRandom = [&] () {
    rngState ^= rngState << 13;
    rngState ^= rngState >> 7;
    rngState ^= rngState << 17;
    return rngState;
  };

  std::vector<std::thread> workers;
  for (unsigned w = 0; w < 8; ++w) {
    workers.emplace_back ([&] {
      for (;;) {
        Item item {};
        {
          std::unique_lock<std::mutex> lk (mu);
          cvWork.wait (lk, [&] {
            return (stop && queue.empty ()) || (!queue.empty () && b.canStart (queue.front ().seq));
          });
          if (stop && queue.empty ()) return;
          item = queue.front ();
          queue.pop_front ();
          b.startRequest ();
          uint64_t cur = b.inFlight;
          uint64_t prev = maxConcurrent.load (std::memory_order_relaxed);
          while (cur > prev && !maxConcurrent.compare_exchange_weak (prev, cur)) {}
        }
        // Simulated read or write work of per-item duration (derived from the item, no shared RNG).
        const unsigned spins = static_cast<unsigned> (item.seq & 3ULL);
        for (unsigned s = 0; s < spins; ++s) std::this_thread::yield ();
        if (item.isWrite) medium.store (item.seq, std::memory_order_release);
        else (void) medium.load (std::memory_order_acquire);
        completed.fetch_add (1, std::memory_order_release);
        {
          std::lock_guard<std::mutex> lk (mu);
          // Ordering invariant: a barrier is never active while a request is still in flight.
          if (b.active) orderingViolations.fetch_add (1, std::memory_order_relaxed);
          b.finishRequest ();
          if (b.waiting) cvBarrier.notify_all ();
        }
      }
    });
  }

  // Producer: random batch sizes between barriers; each barrier drains everything assigned so far.
  constexpr unsigned kTotalReqs = 1000;
  constexpr unsigned kMinBarrierGap = 20;
  constexpr unsigned kMaxBarrierGap = 60;
  std::thread producer ([&] {
    unsigned sinceBarrier = 0;
    unsigned gap = kMinBarrierGap + static_cast<unsigned> (nextRandom () % (kMaxBarrierGap - kMinBarrierGap + 1));
    for (unsigned i = 0; i < kTotalReqs; ++i) {
      {
        std::lock_guard<std::mutex> lk (mu);
        const Item item { b.assignSeq (), (nextRandom () & 1ULL) != 0 };
        queue.push_back (item);
      }
      cvWork.notify_one ();
      ++sinceBarrier;
      if (sinceBarrier >= gap || i + 1 == kTotalReqs) {
        std::unique_lock<std::mutex> lk (mu);
        const uint64_t ticket = b.takeTicket ();
        cvBarrier.wait (lk, [&] {
          return b.tryEnter (ticket, !queue.empty (), queue.empty () ? 0 : queue.front ().seq);
        });
        // While the barrier owns quiescence: nothing in flight, everything assigned so far done.
        assert (b.inFlight == 0);
        assert (completed.load (std::memory_order_acquire) == i + 1);
        barrierHits.fetch_add (1, std::memory_order_relaxed);
        sinceBarrier = 0;
        gap = kMinBarrierGap + static_cast<unsigned> (nextRandom () % (kMaxBarrierGap - kMinBarrierGap + 1));
        b.leave ();
        cvWork.notify_all ();
        cvBarrier.notify_all ();
      }
    }
    {
      std::lock_guard<std::mutex> lk (mu);
      stop = true;
    }
    cvWork.notify_all ();
  });

  producer.join ();
  for (auto &t : workers) t.join ();

  assert (completed.load (std::memory_order_acquire) == kTotalReqs);
  assert (orderingViolations.load (std::memory_order_relaxed) == 0);
  const unsigned maxBarriers = kTotalReqs / kMinBarrierGap;
  const unsigned hits = barrierHits.load (std::memory_order_relaxed);
  assert (hits >= 1 && hits <= maxBarriers);
  assert (maxConcurrent.load (std::memory_order_relaxed) > 1);
}

} // namespace

int main ()
{
  testSingleThreadedOutOfOrderDrain ();
  testConcurrentSynchronizersSerializeStrictly ();
  testRandomizedConcurrentTrafficAndBarriers ();
  std::printf ("block-barrier: all tests passed\n");
  return 0;
}
