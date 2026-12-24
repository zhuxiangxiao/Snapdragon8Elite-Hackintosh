// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "DirectDisk.h"

// Adapted from RamBlock 525abe5's caller-thread servicing, stage pool, range exclusion and separate commit.
// Env supplies the disk gate and its sleep/wakeup, plus a separate bitmap publication mutex.
struct DirectAdmission {
  static constexpr unsigned kDepth = 8;
  enum : int { kOffline = -1, kSerial = -2, kNoStage = -3 };

  struct Request {
    uint64_t first, last;
    bool write, exclusive;
    Request *next = nullptr;
    Request(uint64_t offset, uint64_t length, bool out, bool force = false)
      : first(offset / persist::kBlock), last((offset + length - 1) / persist::kBlock), write(out), exclusive(force) {}
    bool conflicts(const Request &other) const {
      return exclusive || other.exclusive || ((write || other.write) && first <= other.last && other.first <= last);
    }
  };

  unsigned depth = 0, inflight = 0, peak = 0, waiting = 0, quarantined = 0;
  unsigned queued = 0;
  uint64_t waits = 0;
  bool online = false, parallel = false, held = false, fenced = false;

  void configure(unsigned count, bool startParallel) {
    depth = count;
    online = true;
    parallel = startParallel;
  }

  // Called with the gate. Stage waiters never hold a page range or an inflight slot.
  template<class Env> int take(Env &env, Request &request) {
    if (!online) return kOffline;
    if (!fenced && !held && !parallel) return kSerial;
    append(request);
    ++waiting;
    int slot;
    bool waited = false;
    for (;;) {
      if (!online) { slot = kOffline; break; }
      if (!fenced && !held) {
        if (!parallel) { slot = kSerial; break; }
        if (quarantined == (1U << depth) - 1) { slot = kNoStage; break; }
        slot = freeSlot((1U << depth) - 1);
        if (slot >= 0 && eligible() == &request) {
          activate(request, slot);
          break;
        }
      }
      if (!waited) { ++waits; waited = true; }
      env.wait();
    }
    unlink(request);
    --waiting;
    if (waiting || !online) env.wake();
    return slot;
  }

  // The caller has reserved a record and checked that admission is open. After acceptance,
  // workers dispatch these requests even while a fence or stop is draining the queue.
  template<class Env> void accept(Env &env, Request &request) {
    append(request);
    ++queued;
    env.wake();
  }

  template<class Env> int dispatch(Env &env, bool write, unsigned stages, Request *&request) {
    request = nullptr;
    const int slot = freeSlot(stages);
    if (slot < 0 && (stages & ~quarantined)) return kNoStage;
    request = eligible(write ? 1 : 0);
    if (!request) return kNoStage;
    if (slot >= 0) activate(*request, slot);
    unlink(*request);
    --queued;
    env.wake();
    return slot;
  }

  template<class Env> void give(Env &env, unsigned slot, bool liveDMA) {
    if (liveDMA) quarantined |= 1U << slot;
    active[slot] = nullptr;
    --inflight;
    if (waiting || queued || fenced || !online) env.wake();
  }

  // Admission stays closed until the owner reopens it. Wait releases the gate so requests can finish.
  template<class Env> bool beginFence(Env &env) {
    while (online && fenced) env.wait();
    if (!online) return false;
    fenced = true;
    while (inflight || queued) env.wait();
    if (online) return true;
    endFence(env);
    return false;
  }
  template<class Env> void endFence(Env &env) { fenced = false; env.wake(); }

  // A read failure can degrade the store without latching a write failure or losing a DMA stage.
  bool modeChangeAllowed(bool enable, bool degraded) const {
    return !quarantined && (!enable || parallel || !degraded);
  }

  template<class Env> void stop(Env &env) {
    online = false;
    env.wake();
    while (inflight || waiting || queued || fenced) env.wait();
  }

private:
  Request *head = nullptr, *tail = nullptr;
  Request *active[kDepth] = {};

  void append(Request &request) {
    request.next = nullptr;
    if (tail) tail->next = &request; else head = &request;
    tail = &request;
  }
  void unlink(Request &request) {
    Request *previous = nullptr;
    for (auto *it = head; it != &request; it = it->next) previous = it;
    if (previous) previous->next = request.next; else head = request.next;
    if (tail == &request) tail = previous;
  }
  void activate(Request &request, unsigned slot) {
    active[slot] = &request;
    if (++inflight > peak) peak = inflight;
  }
  int freeSlot(unsigned stages) const {
    for (unsigned k = 0; k < depth; ++k)
      if (!active[k] && (stages & ~quarantined & (1U << k))) return static_cast<int>(k);
    return kNoStage;
  }
  Request *eligible(int write = -1) const {
    for (auto *it = head; it; it = it->next) {
      if (write >= 0 && it->write != (write != 0)) continue;
      bool conflict = false;
      for (auto *request : active)
        if (request && it->conflicts(*request)) { conflict = true; break; }
      if (conflict) continue;
      // A later matching read must not overtake an earlier waiting writer.
      for (auto *older = head; older != it; older = older->next)
        if (it->conflicts(*older)) { conflict = true; break; }
      if (!conflict) return it;
    }
    return nullptr;
  }
};

struct DirectWriteState {
  bool failed() const { return __atomic_load_n(&broken, __ATOMIC_ACQUIRE); }
  void fail() { __atomic_store_n(&broken, true, __ATOMIC_RELEASE); }
  bool dirty() const { return __atomic_load_n(&cached, __ATOMIC_ACQUIRE); }
  // Mark before submission. An unsuccessful command might already have changed the cache.
  void markCached() { __atomic_store_n(&cached, true, __ATOMIC_RELEASE); }
  // Clear the cached mark once a deferred flush confirmed the data and the bitmap blocks durable.
  void clearCached() { __atomic_store_n(&cached, false, __ATOMIC_RELEASE); }

  // Called with admission closed and all earlier I/O drained.
  template<class Store> bool flush(Store &store) {
    if (failed()) return false;
    if (!store.sync()) { fail(); return false; }
    __atomic_store_n(&cached, false, __ATOMIC_RELEASE);
    return true;
  }
private:
  bool broken = false, cached = false;
};

static inline bool directPagePresent(const persist::Overlay &overlay, uint64_t page) {
  return __atomic_load_n(&overlay.bitmap[page >> 3], __ATOMIC_ACQUIRE) >> (page & 7) & 1;
}

// Used only under exclusive ownership of the request's whole page range. Mixed requests
// keep FUA even for the runs that happen to contain only previously present pages.
template<class Store> struct CachedOverwrite {
  const persist::Overlay &overlay;
  Store &store;

  bool eligible(const DirectAdmission::Request &range) const {
    if (!range.write || range.exclusive) return false;
    for (uint64_t page = range.first; page <= range.last; ++page)
      if (!directPagePresent(overlay, page)) return false;
    return true;
  }
  bool has(uint64_t page) const { return directPagePresent(overlay, page); }
  bool write(uint64_t first, uint32_t count, const void *data) {
    return store.writeCached(persist::pageBlock(overlay.pages, first), count, data);
  }
};

struct DirectCommitQueue {
  unsigned pending = 0;   // guarded by the admission gate

  template<class Env, class Store>
  bool commit(Env &env, persist::Overlay &overlay, Store &store, uint8_t *scratch, uint64_t first, uint32_t count) {
    Run run{first, first + count - 1};
    env.lock();
    if (tail) tail->next = &run; else head = &run;
    tail = &run;
    ++pending;
    env.unlock();

    env.lockCommit();
    if (!run.done) {
      env.lock();
      auto *ready = head;
      head = tail = nullptr;
      pending = 0;
      env.unlock();
      // Only combine data runs already durable and waiting for the mutex. The leader's data
      // stage is now free to hold the snapshot, and stays private until the bitmap FUA returns.
      publish(overlay, store, scratch, ready);
    }
    env.unlockCommit();
    return run.ok;
  }

private:
  static constexpr uint64_t kPagesPerBitmap = 8ULL * persist::kBlock;
  struct Run {
    uint64_t first, last;
    Run *next = nullptr;
    bool done = false, ok = true;
  };
  Run *head = nullptr, *tail = nullptr;

  template<class Store>
  static void publish(persist::Overlay &overlay, Store &store, uint8_t *scratch, Run *runs) {
    while (true) {
      uint64_t block = UINT64_MAX;
      for (auto *run = runs; run; run = run->next)
        if (!run->done && run->first / kPagesPerBitmap < block) block = run->first / kPagesPerBitmap;
      if (block == UINT64_MAX) return;
      const uint64_t base = block * kPagesPerBitmap, limit = base + kPagesPerBitmap;
      auto *bits = overlay.bitmap + block * persist::kBlock;
      // All other accesses during the copy are reads. The commit mutex excludes every bitmap writer.
      memcpy(scratch, bits, persist::kBlock);
      uint64_t gained = 0;
      for (auto *run = runs; run; run = run->next) {
        if (run->done || run->first >= limit) continue;
        for (uint64_t page = run->first - base; page < kPagesPerBitmap && page <= run->last - base; ++page) {
          const uint8_t mask = 1U << (page & 7);
          auto &byte = scratch[page >> 3];
          if (!(byte & mask)) { byte |= mask; ++gained; }
        }
      }
      const bool ok = !gained || store.write(1 + block, 1, scratch);
      if (ok && gained) {
        for (unsigned i = 0; i < persist::kBlock; ++i)
          if (scratch[i] != bits[i]) __atomic_store_n(&bits[i], scratch[i], __ATOMIC_RELEASE);
        overlay.present += gained;
        store.published(overlay.present);
      }
      for (auto *run = runs; run; run = run->next) {
        if (run->done) continue;
        if (!ok) { run->ok = false; run->done = true; }
        else if (run->first < limit) {
          if (run->last < limit) run->done = true;
          else run->first = limit;
        }
      }
    }
  }
};

template<class Env, class Store> struct ConcurrentDirect {
  persist::Overlay &overlay;
  DirectCommitQueue &commits;
  Env &env;
  Store &store;
  uint8_t *scratch;

  bool has(uint64_t page) const {
    return directPagePresent(overlay, page);
  }
  bool write(uint64_t first, uint32_t count, const void *data) {
    if (!store.write(persist::pageBlock(overlay.pages, first), count, data)) return false;
    for (uint64_t page = first; page < first + count; ++page)
      if (!has(page)) return commits.commit(env, overlay, store, scratch, first, count);
    return true;
  }
};

// ---- The concurrent engine's async helpers (the store's zero-copy fast path and its staging fallback) -----------
// Async submission result codes shared by NativeUfs (native_ufs_store_{read,write}_async) and the concurrent path.
enum : int {
  kDirectAsyncIoError = 0,     // transport/store I/O failure (sets *storeError)
  kDirectAsyncSubmitted = 1,   // command accepted; completion callback will fire once
  kDirectAsyncRefused = -1,    // rejected before submission (e.g. non-contiguous > kDataMax or alloc); fall back to sync
};

static constexpr unsigned kDirectMaxBatchCmds = 8;
static constexpr unsigned kDirectMaxBatch = 4;
static constexpr uint32_t directBatchChunkPages(uint32_t totalPages)
{
  return (totalPages > 256U && totalPages <= 1024U) ? 128U : 256U;
}
static constexpr unsigned directBatchCmdCount(uint32_t totalPages)
{
  const uint32_t chunk = directBatchChunkPages(totalPages);
  return static_cast<unsigned>((totalPages + chunk - 1U) / chunk);
}

// Acquire an optional extra staging buffer for multi-chunk pipelining without starving
// queued or incoming fallback I/Os: refuses whenever another fallback I/O is queued
// or taking a stage would leave zero free stages in the pool.
static inline int directTryTakeExtraStage(uint32_t &stageFree, unsigned fallbackQueued)
{
  if (fallbackQueued > 0 || __builtin_popcount(stageFree) <= 1) return -1;
  const unsigned idx = static_cast<unsigned>(__builtin_ctz(stageFree));
  stageFree &= ~(1U << idx);
  return static_cast<int>(idx);
}

// Non-blocking multi-command async request coordinator for zero-copy physical-page I/O.
// Tracks sub-command completion with a submitter guard (+1) for multi-command batches so
// partial submissions or early sub-command completions never race or drop failure/live flags.
// Guarantees:
//   - Single-command requests (expectedCmds == 1): pending starts at 1; after submit returns 1,
//     the submitter never touches the state and the completion callback owns finish().
//   - Multi-command requests (expectedCmds > 1): pending starts at expectedCmds + 1;
//     onSubDone() returns true iff it dropped pending to 0 (completion thread finishes);
//     finishMultiSubmit() drops (1 + unsubmitted) and returns true iff it dropped pending to 0
//     (rare preemption case: caller must defer finish() to a clean thread, never caller stack).
struct DirectAsyncBatch {
  uint32_t expectedCmds = 0;
  uint32_t pending = 0;
  uint32_t failed = 0;
  uint32_t anyLive = 0;

  void init(uint32_t cmds) {
    expectedCmds = cmds;
    pending = (cmds > 1U) ? (cmds + 1U) : cmds;
    failed = 0;
    anyLive = 0;
  }

  bool onSubDone(int ok, bool live) {
    if (!ok) __atomic_store_n(&failed, 1U, __ATOMIC_RELEASE);
    if (live) __atomic_store_n(&anyLive, 1U, __ATOMIC_RELEASE);
    return __atomic_sub_fetch(&pending, 1U, __ATOMIC_ACQ_REL) == 0;
  }

  bool finishMultiSubmit(uint32_t submitted) {
    if (submitted < expectedCmds) {
      __atomic_store_n(&failed, 1U, __ATOMIC_RELEASE);
    }
    const uint32_t drop = 1U + (expectedCmds > submitted ? (expectedCmds - submitted) : 0U);
    return __atomic_sub_fetch(&pending, drop, __ATOMIC_ACQ_REL) == 0;
  }

  bool isFailed() const { return __atomic_load_n(&failed, __ATOMIC_ACQUIRE) != 0; }
  bool isLive() const { return __atomic_load_n(&anyLive, __ATOMIC_ACQUIRE) != 0; }
};

// Concurrent direct-mode I/O with write-back data writes, deferred in-memory bitmap updates,
// and multi-chunk async pipelining for transfers spanning more than one stage buffer.
// Pre-submission async refusals (kDirectAsyncRefused) fall back cleanly to the single-stage
// synchronous path without setting *storeError; only kDirectAsyncIoError or a failed completion
// sets *storeError. The FUA rule per write chunk: force or write-back off -> FUA (the data is
// durable before the callback); write-back on and no force goes cached, marked cached before the
// submit -- new pages included, because the deferred bitmap persists only through syncDeferred()'s
// SYNCHRONIZE CACHE-then-FUA-write order, so a crash before that flush exposes nothing unflushed.
// A subcommand that was rung and did not complete (live) quarantines its stage for good
// (the device may still own its pages); the presence bitmap is updated only for chunks whose
// data subcommand completed successfully.
template<class Seed, class Env>
static uint64_t directDiskIOConcurrent(const Seed &seed, const persist::Overlay &ov, Env &env,
                                       unsigned primaryStage, bool write, bool writeBack, bool force,
                                       uint64_t offset, uint64_t length, bool *storeError)
{
  static const uint8_t zero[4096] = {};
  *storeError = false;
  if (!length || offset > seed.bytes || length > seed.bytes - offset) return 0;
  if (!ov.active || (write && ov.readOnly)) return 0;
  const uint64_t lastIndex = (offset + length - 1) / 4096;
  if (lastIndex >= ov.pages) return 0;
  uint64_t done = 0;

  struct BatchWait;
  struct BatchItem {
    unsigned stageIdx;
    uint64_t doneOff;
    uint64_t pageIndex;
    uint32_t pages;
    bool fua;
    bool live;
    BatchWait *wait;
  };
  struct BatchWait {
    Env *env;
    unsigned pending;
    bool failed;
    static void onDone(void *ctx, int ok, bool live) {
      auto *item = static_cast<BatchItem *>(ctx);
      BatchWait &w = *item->wait;
      w.env->lockWait();
      item->live = live;
      if (!ok) w.failed = true;
      if (w.pending) --w.pending;
      if (!w.pending) w.env->wakeWait(&w);
      w.env->unlockWait();
    }
  };

  bool batchDisabled = false;
  bool skipBatchOnce = false;

  while (done < length) {
    const uint64_t at = offset + done;
    const uint64_t index = at / 4096;
    const uint64_t skip = at & 4095;

    // Multi-chunk async pipeline for aligned whole-page reads/writes spanning >1 stage (e.g. 4 MiB QD1).
    if (!batchDisabled && !skipBatchOnce && skip == 0 &&
        length - done > static_cast<uint64_t>(env.stagePages(primaryStage)) * 4096 && env.canAsyncBatch()) {
      BatchItem batch[kDirectMaxBatch];
      unsigned count = 0;
      uint64_t cursorDone = done;
      uint64_t cursorIndex = index;
      bool canBatch = true;

      while (count < kDirectMaxBatch && length - cursorDone >= 4096) {
        unsigned stIdx = count == 0 ? primaryStage : 0;
        if (count > 0) {
          int extra = env.tryTakeExtraStage();
          if (extra < 0) break;
          stIdx = static_cast<unsigned>(extra);
        }
        const uint32_t maxP = env.stagePages(stIdx);
        uint32_t n = 0;
        if (!write) {
          while (n < maxP && cursorIndex + n <= lastIndex &&
                 (cursorDone + static_cast<uint64_t>(n + 1) * 4096) <= length &&
                 ov.has(cursorIndex + n)) ++n;
          if (!n) {
            if (count > 0) env.returnExtraStage(stIdx);
            if (count == 0) canBatch = false;
            break;
          }
        } else {
          while (n < maxP && (cursorDone + static_cast<uint64_t>(n + 1) * 4096) <= length) ++n;
          if (!n) {
            if (count > 0) env.returnExtraStage(stIdx);
            break;
          }
          if (env.readBuf(cursorDone, env.stageBuf(stIdx), static_cast<uint64_t>(n) * 4096) !=
              static_cast<uint64_t>(n) * 4096) {
            if (count > 0) env.returnExtraStage(stIdx);
            canBatch = false;
            break;
          }
        }
        batch[count++] = { stIdx, cursorDone, cursorIndex, n, false, false, nullptr };
        cursorDone += static_cast<uint64_t>(n) * 4096;
        cursorIndex += n;
      }

      if (canBatch && count > 1) {
        BatchWait wait = { &env, count, false };
        unsigned submitted = 0;
        bool refused = false;
        for (unsigned i = 0; i < count; ++i) {
          batch[i].wait = &wait;
          const uint64_t blk = persist::pageBlock(ov.pages, batch[i].pageIndex);
          bool fua = false;
          if (write) {
            fua = force || !writeBack;
            if (!fua) env.markCached();
          }
          batch[i].fua = fua;
          const int rc = env.submitAsync(write, fua, blk, batch[i].pages, env.stageBuf(batch[i].stageIdx),
                                         BatchWait::onDone, &batch[i]);
          if (rc != kDirectAsyncSubmitted) {
            env.lockWait();
            if (rc == kDirectAsyncRefused) refused = true;
            else wait.failed = true;
            wait.pending -= (count - submitted);
            env.unlockWait();
            break;
          }
          ++submitted;
        }
        env.lockWait();
        while (wait.pending) env.sleepWait(&wait);
        const bool asyncFailed = wait.failed;
        env.unlockWait();

        // A subcommand that was rung and did not complete (live): its stage may still be the
        // device's, so it is quarantined for good rather than returned to the pool.
        bool liveError = false;
        bool quarantined[kDirectMaxBatch] = {};
        for (unsigned i = 0; i < count; ++i)
          if (batch[i].live) {
            env.quarantineStage(batch[i].stageIdx);
            quarantined[i] = true;
            liveError = true;
          }

        bool batchError = asyncFailed || liveError || (!refused && submitted != count);
        bool copyError = false;
        if (!batchError) {
          for (unsigned i = 0; i < submitted; ++i) {
            const uint64_t chunkBytes = static_cast<uint64_t>(batch[i].pages) * 4096;
            if (!write) {
              env.accountLoaded(batch[i].pages);
              if (env.writeBuf(batch[i].doneOff, env.stageBuf(batch[i].stageIdx), chunkBytes) != chunkBytes) {
                copyError = true;
                break;
              }
            } else {
              if (!env.markPresent(batch[i].pageIndex, batch[i].pages)) {
                *storeError = true;
                batchError = true;
                break;
              }
            }
            done += chunkBytes;
          }
        } else {
          *storeError = true;
        }
        for (unsigned i = 1; i < count; ++i) if (!quarantined[i]) env.returnExtraStage(batch[i].stageIdx);
        if (batchError || copyError) break;
        if (refused) {
          if (submitted == 0) {
            batchDisabled = true;
          } else {
            skipBatchOnce = true;
            continue;
          }
        } else {
          continue;
        }
      } else {
        for (unsigned i = 1; i < count; ++i) env.returnExtraStage(batch[i].stageIdx);
      }
    }
    skipBatchOnce = false;

    uint8_t *stBuf = env.stageBuf(primaryStage);
    const uint32_t stPages = env.stagePages(primaryStage);
    if (!write) {
      if (ov.has(index)) {
        uint32_t n = 1;
        while (n < stPages && index + n <= lastIndex && ov.has(index + n)) ++n;
        env.accountLoaded(n);
        bool live = false;
        if (!env.readSync(persist::pageBlock(ov.pages, index), n, stBuf, &live)) {
          if (live) env.quarantineStage(primaryStage);
          *storeError = true;
          break;
        }
        uint64_t avail = static_cast<uint64_t>(n) * 4096 - skip;
        if (avail > length - done) avail = length - done;
        const uint64_t got = env.writeBuf(done, stBuf + skip, avail);
        done += got;
        if (got != avail) break;
        continue;
      }
      uint64_t n = 4096 - skip;
      if (n > length - done) n = length - done;
      const uint8_t *page = ov.selfContained ? nullptr : seed.find(index);
      const uint64_t got = env.writeBuf(done, (page ? page : zero) + skip, n);
      done += got;
      if (got != n) break;
      continue;
    }

    if (skip == 0 && length - done >= 4096) {
      uint32_t n = 0;
      while (n < stPages && static_cast<uint64_t>(n + 1) * 4096 <= length - done) ++n;
      const uint64_t chunkBytes = static_cast<uint64_t>(n) * 4096;
      if (env.readBuf(done, stBuf, chunkBytes) != chunkBytes) break;
      const bool fua = force || !writeBack;
      if (!fua) env.markCached();
      bool live = false;
      if (!env.writeSync(persist::pageBlock(ov.pages, index), n, stBuf, fua, &live)) {
        if (live) env.quarantineStage(primaryStage);
        *storeError = true;
        break;
      }
      if (!env.markPresent(index, n)) { *storeError = true; break; }
      done += chunkBytes;
      continue;
    }

    uint64_t n = 4096 - skip;
    if (n > length - done) n = length - done;
    if (ov.has(index)) {
      env.accountLoaded(1);
      bool live = false;
      if (!env.readSync(persist::pageBlock(ov.pages, index), 1, stBuf, &live)) {
        if (live) env.quarantineStage(primaryStage);
        *storeError = true;
        break;
      }
    } else {
      const uint8_t *page = ov.selfContained ? nullptr : seed.find(index);
      memcpy(stBuf, page ? page : zero, 4096);
    }
    if (env.readBuf(done, stBuf + skip, n) != n) break;
    const bool fua = force || !writeBack;
    if (!fua) env.markCached();
    bool live = false;
    if (!env.writeSync(persist::pageBlock(ov.pages, index), 1, stBuf, fua, &live)) {
      if (live) env.quarantineStage(primaryStage);
      *storeError = true;
      break;
    }
    if (!env.markPresent(index, 1)) { *storeError = true; break; }
    done += n;
  }
  return done;
}
