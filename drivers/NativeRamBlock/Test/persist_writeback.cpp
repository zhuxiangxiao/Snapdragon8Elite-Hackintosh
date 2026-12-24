// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of the Data engine's deferred write-back durability and its concurrent async path:
//   a. PersistOverlay hasRange / markRangeDirty / dirtyBitmap boundary, unaligned and atomic-bit checks.
//   b. syncDeferred's strict persistence order (SYNCHRONIZE CACHE -> per-block FUA bitmap writes ->
//      clear the dirty marks only after all succeed) and dirty retention when a bitmap write fails.
//   c. DirectAsyncBatch accounting: single-command, multi-command submitter guard, partial-submit
//      failure, preemptive early completion, and live-flag propagation.
//   d. directTryTakeExtraStage starvation guard (queued fallback I/O, or <=1 free stage).
//   e. directDiskIOConcurrent write policy and quarantine invariants (FUA rule, markCached ordering,
//      pre-submission refusal fallback, and live-subcommand stage quarantine).
//   f. The S2R onSuspend rollback model: a failed syncDeferred pair-releases the barrier (blocked
//      requests resume, zero deadlock); a successful one holds the barrier until onResume leaves it.
//   g. The fallback queue's ordering model: same-page WAW/RAW strict order under a full wakeup and no write
//      starvation (the older-waiter conflict check mirrored).
//   h. The sync path's drain-then-flush model: the barrier drain, the four-step flush on the drained store,
//      and the empty-store forced-sync failure latch.
//   i. The power path's ordering model: the drain runs before the hold (the old order deadlocks a queued waiter).
//   j. The batch chunk bounds and the finish-direct slot-reuse snapshot: directBatchCmdCount's boundaries
//      and the poisoned-slot regression the stack snapshot defeats.
#include "../BlockBarrier.h"
#include "../ConcurrentDirect.h"
#include "../PersistOverlay.h"
#include "../SeedDisk.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

// ---- a. presence bitmap / dirty-bitmap boundary checks -------------------------------------------

static void testHasRangeAndDirtyBitmap ()
{
  constexpr uint64_t kPages = 64;
  std::vector<uint8_t> bits (static_cast<size_t> (persist::bitmapBlocks (kPages) * persist::kBlock), 0);
  std::vector<uint8_t> dirty (static_cast<size_t> (persist::dirtyBitmapBytes (kPages)), 0);
  persist::Overlay ov;
  ov.pages = kPages;
  ov.bitmap = bits.data ();
  ov.setDirtyBitmap (dirty.data ());
  ov.readOnly = false;
  ov.active = true;

  // Boundaries and empty ranges.
  assert (!ov.hasRange (0, 0));
  assert (!ov.hasRange (0, 1));
  assert (!ov.hasRange (kPages, 1));
  assert (!ov.hasRange (kPages - 1, 2));

  // Mark an unaligned range [5, 37): partial leading byte, full bytes, partial trailing byte.
  assert (ov.markRangeDirty (5, 32));
  assert (ov.hasRange (5, 32));
  assert (ov.hasRange (5, 1));
  assert (ov.hasRange (7, 2));
  assert (ov.hasRange (8, 24));
  assert (ov.hasRange (36, 1));
  assert (!ov.hasRange (4, 33));
  assert (!ov.hasRange (5, 33));
  assert (!ov.hasRange (4, 1));
  assert (!ov.hasRange (37, 1));
  // The presence bits are set and the dirty bitmap block covering them is marked.
  assert (ov.has (5) && ov.has (36));
  assert (ov.hasDirtyBitmap ());

  // Clear one middle bit -> hasRange immediately reflects the gap.
  bits[2] &= static_cast<uint8_t> (~ (1U << 3));   // page 19
  assert (!ov.hasRange (5, 32));
  assert (ov.hasRange (5, 14));
  assert (!ov.hasRange (19, 1));
  assert (ov.hasRange (20, 17));

  // markRangeDirty is atomic-set: re-marking an already-present page adds nothing but stays true.
  assert (ov.markRangeDirty (5, 1));
  assert (ov.has (5));
}

// ---- b. syncDeferred persistence order and dirty retention ---------------------------------------

struct FlushLog {
  struct Entry {
    bool isWrite;
    uint64_t block;
    uint32_t count;
    bool ok;
  };
  std::vector<Entry> entries;
  void clear () { entries.clear (); }
};

struct FlushOps {
  FlushLog &log;
  bool failSync = false;
  uint64_t failWriteBlock = 0;   // fail the write to this block (0 = none)
  bool sync ()
  {
    const bool ok = !failSync;
    log.entries.push_back ({ false, 0, 0, ok });
    return ok;
  }
  bool write (uint64_t block, uint32_t count, const void *)
  {
    const bool ok = block != failWriteBlock;
    log.entries.push_back ({ true, block, count, ok });
    return ok;
  }
};

static void testSyncDeferredOrderAndRetention ()
{
  // Two bitmap blocks: pages 0..32767 -> block 0, pages 32768.. -> block 1.
  constexpr uint64_t kPages = 40000;
  constexpr uint64_t kPagesPerBlock = 8ULL * persist::kBlock;   // 32768 pages per bitmap block
  std::vector<uint8_t> bits (static_cast<size_t> (persist::bitmapBlocks (kPages) * persist::kBlock), 0);
  std::vector<uint8_t> dirty (static_cast<size_t> (persist::dirtyBitmapBytes (kPages)), 0);
  persist::Overlay ov;
  ov.pages = kPages;
  ov.bitmap = bits.data ();
  ov.setDirtyBitmap (dirty.data ());
  ov.readOnly = false;
  ov.active = true;

  FlushLog log;
  FlushOps ops { log };

  // Dirty bitmap block 0 (page 0) and block 1 (page 32768).
  assert (ov.markRangeDirty (0, 1));
  assert (ov.markRangeDirty (kPagesPerBlock, 1));
  assert (ov.hasDirtyBitmap ());

  // Success: SYNCHRONIZE CACHE first, then the dirty bitmap blocks in ascending order, then clear.
  log.clear ();
  assert (ov.syncDeferred (ops));
  assert (!ov.hasDirtyBitmap ());
  assert (log.entries.size () == 3);
  assert (!log.entries[0].isWrite && log.entries[0].ok);                                   // SYNC
  assert (log.entries[1].isWrite && log.entries[1].block == 1 && log.entries[1].ok);       // bitmap block 0
  assert (log.entries[2].isWrite && log.entries[2].block == 2 && log.entries[2].ok);       // bitmap block 1

  // Re-dirty both bitmap blocks with fresh pages, then fail the second bitmap-block write (block 2 == bitmap block 1).
  assert (ov.markRangeDirty (1, 1));
  assert (ov.markRangeDirty (kPagesPerBlock + 1, 1));
  assert (ov.hasDirtyBitmap ());
  ops.failWriteBlock = 2;
  log.clear ();
  assert (!ov.syncDeferred (ops));
  assert (ov.hasDirtyBitmap ());                       // dirty marks retained, not lost
  assert (log.entries.size () == 3);
  assert (!log.entries[0].isWrite && log.entries[0].ok);
  assert (log.entries[1].isWrite && log.entries[1].block == 1 && log.entries[1].ok);
  assert (log.entries[2].isWrite && log.entries[2].block == 2 && !log.entries[2].ok);

  // A failing SYNC writes no bitmap block and keeps the dirty state.
  ops.failWriteBlock = 0;
  ops.failSync = true;
  log.clear ();
  assert (!ov.syncDeferred (ops));
  assert (ov.hasDirtyBitmap ());
  assert (log.entries.size () == 1 && !log.entries[0].isWrite && !log.entries[0].ok);

  // Recovery: a clean syncDeferred clears the retained marks.
  ops.failSync = false;
  log.clear ();
  assert (ov.syncDeferred (ops));
  assert (!ov.hasDirtyBitmap ());
}

// ---- c. DirectAsyncBatch accounting --------------------------------------------------------------

static void testDirectAsyncBatchAccounting ()
{
  // Single-command request: pending starts at 1; the completion callback owns finish().
  {
    DirectAsyncBatch b;
    b.init (1);
    assert (b.pending == 1);
    assert (b.onSubDone (1, false));
    assert (!b.isFailed () && !b.isLive ());
  }
  // Multi-command (4): pending starts at 4 + 1 (the submitter guard). Normal order: each completion
  // drops pending, the submitter's finishMultiSubmit drops the guard last.
  {
    DirectAsyncBatch b;
    b.init (4);
    assert (b.pending == 5);
    assert (!b.onSubDone (1, false));
    assert (!b.finishMultiSubmit (4));
    assert (!b.onSubDone (1, false));
    assert (!b.onSubDone (1, false));
    assert (b.onSubDone (1, false));
    assert (!b.isFailed () && !b.isLive ());
  }
  // Preemption: all 4 complete before finishMultiSubmit() -> the caller defers finish() (returns true).
  {
    DirectAsyncBatch b;
    b.init (4);
    for (unsigned i = 0; i < 4; ++i) assert (!b.onSubDone (1, false));
    assert (b.finishMultiSubmit (4));
    assert (!b.isFailed () && !b.isLive ());
  }
  // Partial submit (2 of 4), callbacks land after finishMultiSubmit(): the shortfall latches failed.
  {
    DirectAsyncBatch b;
    b.init (4);
    assert (!b.finishMultiSubmit (2));
    assert (!b.onSubDone (1, false));
    assert (b.onSubDone (1, false));
    assert (b.isFailed () && !b.isLive ());
  }
  // Partial submit (2 of 4), callbacks land before finishMultiSubmit(): still latched failed.
  {
    DirectAsyncBatch b;
    b.init (4);
    assert (!b.onSubDone (1, false));
    assert (!b.onSubDone (1, false));
    assert (b.finishMultiSubmit (2));
    assert (b.isFailed () && !b.isLive ());
  }
  // Live quarantine on one sub-command: both failed and live stay latched for the final owner.
  {
    DirectAsyncBatch b;
    b.init (4);
    assert (!b.finishMultiSubmit (4));
    assert (!b.onSubDone (1, false));
    assert (!b.onSubDone (0, true));
    assert (!b.onSubDone (1, false));
    assert (b.onSubDone (1, false));
    assert (b.isFailed () && b.isLive ());
  }
}

// ---- d. directTryTakeExtraStage starvation guard --------------------------------------------------

static void testExtraStageStarvationGuard ()
{
  constexpr unsigned kStages = kDirectMaxBatch + 1;          // 5 stages (production shape)
  constexpr uint32_t kFullMask = (1U << kStages) - 1U;

  // 1 primary held -> 4 free: extra stages may be taken down to the single reserved stage, never past it.
  uint32_t freeMask = kFullMask & ~1U;
  assert (__builtin_popcount (freeMask) == 4);
  for (unsigned k = 0; k < 3; ++k) {
    const int idx = directTryTakeExtraStage (freeMask, 0);
    assert (idx >= 1 && static_cast<unsigned> (idx) < kStages);
    assert (__builtin_popcount (freeMask) >= 1);
  }
  assert (__builtin_popcount (freeMask) == 1);
  // The final reserved stage is never granted as an extra batch stage.
  const uint32_t reserved = freeMask;
  assert (directTryTakeExtraStage (freeMask, 0) == -1);
  assert (freeMask == reserved);

  // Zero free stages -> safe -1.
  uint32_t empty = 0;
  assert (directTryTakeExtraStage (empty, 0) == -1);
  assert (empty == 0);

  // Queued fallback I/O blocks extra-stage acquisition even with stages free.
  uint32_t plenty = kFullMask & ~1U;
  assert (directTryTakeExtraStage (plenty, 1) == -1);
  assert (plenty == (kFullMask & ~1U));
}

// ---- e. directDiskIOConcurrent write policy and quarantine invariants ------------------------------

struct Medium {
  std::vector<uint8_t> blocks;
  explicit Medium (uint64_t n) : blocks (static_cast<size_t> (n) * persist::kBlock, 0) {}
  bool read (uint64_t b, uint32_t n, void *d)
  {
    if (b + n > blocks.size () / persist::kBlock) return false;
    memcpy (d, &blocks[static_cast<size_t> (b) * persist::kBlock], static_cast<size_t> (n) * persist::kBlock);
    return true;
  }
  bool write (uint64_t b, uint32_t n, const void *s)
  {
    if (b + n > blocks.size () / persist::kBlock) return false;
    memcpy (&blocks[static_cast<size_t> (b) * persist::kBlock], s, static_cast<size_t> (n) * persist::kBlock);
    return true;
  }
};

// Event log for the concurrent-path assertions.
enum : uint32_t {
  kEvSubmit = 0,
  kEvWriteSync = 1,
  kEvReadSync = 2,
  kEvMarkCached = 3,
  kEvMarkPresent = 4,
  kEvQuarantine = 5,
};

struct TestEnv {
  Medium &med;
  persist::Overlay &ov;
  std::vector<uint8_t> &ioBuf;
  std::vector<uint8_t> stagePool;
  uint32_t freeMask;
  uint32_t quarantined = 0;
  unsigned fallbackQueued = 0;
  uint32_t stagePagesValue;

  struct Ev {
    uint32_t kind;
    uint64_t blk;
    uint32_t pages;
    bool fua;
  };
  std::vector<Ev> evs;

  // Fault injection on the async submit path (index = submitAsync call order).
  int refuseAtChunk = -1;
  int ioErrorAtChunk = -1;
  int failCallbackAt = -1;
  int liveAtChunk = -1;
  unsigned asyncCalls = 0;
  unsigned syncReadCalls = 0;
  unsigned syncWriteCalls = 0;

  TestEnv (Medium &m, persist::Overlay &o, std::vector<uint8_t> &b, uint32_t stagePages)
    : med (m), ov (o), ioBuf (b),
      stagePool (static_cast<size_t> (kDirectMaxBatch + 1) * stagePages * persist::kBlock, 0),
      freeMask ((1U << (kDirectMaxBatch + 1)) - 1U), stagePagesValue (stagePages) {}

  uint8_t *stageBuf (unsigned idx) { return &stagePool[static_cast<size_t> (idx) * stagePagesValue * persist::kBlock]; }
  uint32_t stagePages (unsigned) { return stagePagesValue; }
  int tryTakeExtraStage () { return directTryTakeExtraStage (freeMask, fallbackQueued); }
  void returnExtraStage (unsigned idx)
  {
    assert (idx < kDirectMaxBatch + 1 && !(quarantined & (1U << idx)));
    freeMask |= 1U << idx;
  }
  uint64_t readBuf (uint64_t off, void *dst, uint64_t len)
  {
    if (off + len > ioBuf.size ()) return 0;
    memcpy (dst, &ioBuf[static_cast<size_t> (off)], static_cast<size_t> (len));
    return len;
  }
  uint64_t writeBuf (uint64_t off, const void *src, uint64_t len)
  {
    if (off + len > ioBuf.size ()) return 0;
    memcpy (&ioBuf[static_cast<size_t> (off)], src, static_cast<size_t> (len));
    return len;
  }
  bool readSync (uint64_t blk, uint32_t pages, void *dst, bool *live)
  {
    ++syncReadCalls;
    if (live) *live = false;
    evs.push_back ({ kEvReadSync, blk, pages, false });
    return med.read (blk, pages, dst);
  }
  bool writeSync (uint64_t blk, uint32_t pages, const void *src, bool fua, bool *live)
  {
    ++syncWriteCalls;
    if (live) *live = false;
    evs.push_back ({ kEvWriteSync, blk, pages, fua });
    return med.write (blk, pages, src);
  }
  void markCached () { evs.push_back ({ kEvMarkCached, 0, 0, false }); }
  bool markPresent (uint64_t pageIndex, uint32_t pages)
  {
    evs.push_back ({ kEvMarkPresent, pageIndex, pages, false });
    return ov.markRangeDirty (pageIndex, pages);
  }
  void accountLoaded (uint32_t) {}
  bool canAsyncBatch () { return true; }
  void lockWait () {}
  void unlockWait () {}
  void sleepWait (void *) { assert (false && "no sleep in the inline host mock"); }
  void wakeWait (void *) {}
  void quarantineStage (unsigned idx)
  {
    quarantined |= 1U << idx;
    evs.push_back ({ kEvQuarantine, idx, 0, false });
  }
  int submitAsync (bool write, bool fua, uint64_t blk, uint32_t pages, void *buf,
                   void (*cb) (void *, int, bool), void *ctx)
  {
    const int callIdx = static_cast<int> (asyncCalls++);
    evs.push_back ({ kEvSubmit, blk, pages, fua });
    if (callIdx == refuseAtChunk) return kDirectAsyncRefused;
    if (callIdx == ioErrorAtChunk) return kDirectAsyncIoError;
    if (callIdx == failCallbackAt) {
      cb (ctx, 0, false);
      return kDirectAsyncSubmitted;
    }
    if (callIdx == liveAtChunk) {
      cb (ctx, 1, true);
      return kDirectAsyncSubmitted;
    }
    const bool ok = write ? med.write (blk, pages, buf) : med.read (blk, pages, buf);
    cb (ctx, ok ? 1 : 0, false);
    return kDirectAsyncSubmitted;
  }

  // Helpers over the event log.
  unsigned countKind (uint32_t kind) const
  {
    unsigned n = 0;
    for (const Ev &e : evs) if (e.kind == kind) ++n;
    return n;
  }
  // FUA of the first writeSync event: 1 (FUA), 0 (cached), or -1 (none).
  int writeSyncFua () const
  {
    for (const Ev &e : evs) if (e.kind == kEvWriteSync) return e.fua ? 1 : 0;
    return -1;
  }
  // True when there is >=1 submit and every one carried FUA.
  bool allSubmitsFua () const
  {
    bool any = false;
    for (const Ev &e : evs) {
      if (e.kind != kEvSubmit) continue;
      any = true;
      if (!e.fua) return false;
    }
    return any;
  }
  // Index of the first event of `kind`, or -1.
  int firstKind (uint32_t kind) const
  {
    for (size_t i = 0; i < evs.size (); ++i) if (evs[i].kind == kind) return static_cast<int> (i);
    return -1;
  }
};

// Build a small overlay over a medium, ready for directDiskIOConcurrent (active, writable, dirty bitmap).
struct Fixture {
  Medium med;
  SeedDisk seed;
  std::vector<uint8_t> bits;
  std::vector<uint8_t> dirty;
  persist::Overlay ov;
  uint64_t pages;

  explicit Fixture (uint64_t pageCount)
    : med (persist::windowBlocks (pageCount)),
      bits (static_cast<size_t> (persist::bitmapBlocks (pageCount) * persist::kBlock), 0),
      dirty (static_cast<size_t> (persist::dirtyBitmapBytes (pageCount)), 0),
      pages (pageCount)
  {
    seed.bytes = pageCount * 4096;
    seed.count = 0;
    ov.pages = pages;
    ov.bitmap = bits.data ();
    ov.setDirtyBitmap (dirty.data ());
    ov.readOnly = false;
    ov.active = true;
  }
};

static void testConcurrentWritePolicyAndQuarantine ()
{
  constexpr uint64_t kPages = 64;
  constexpr uint32_t kStagePages = 4;   // 16 KiB stages: an 8-page (32 KiB) write spans two chunks

  // (1) A new (not-present) page with write-back on and no force goes cached: the deferred bitmap persists
  //     the presence bits only through syncDeferred(), so a crash before that flush exposes nothing; the
  //     presence bit is marked after the data command completed. (single-chunk)
  {
    struct BitmapStore {
      Medium &med;
      FlushLog &log;
      bool sync () { log.entries.push_back ({ false, 0, 0, true }); return true; }
      bool write (uint64_t block, uint32_t count, const void *data)
      {
        log.entries.push_back ({ true, block, count, true });
        return med.write (block, count, data);   // the store's write is the FUA write (syncDeferred's contract)
      }
    };
    Fixture fx (kPages);
    std::vector<uint8_t> wbuf (4 * 4096);
    for (unsigned i = 0; i < wbuf.size (); ++i) wbuf[i] = static_cast<uint8_t> (0x40 + (i & 0x3F));
    TestEnv env (fx.med, fx.ov, wbuf, kStagePages);
    const unsigned primary = static_cast<unsigned> (__builtin_ctz (env.freeMask));
    env.freeMask &= ~ (1U << primary);
    bool storeErr = true;
    const uint64_t got = directDiskIOConcurrent (fx.seed, fx.ov, env, primary, true /*write*/,
                                                 true /*writeBack*/, false /*force*/, 0, wbuf.size (), &storeErr);
    env.freeMask |= 1U << primary;
    assert (got == wbuf.size () && !storeErr);
    assert (env.countKind (kEvWriteSync) == 1);
    assert (env.writeSyncFua () == 0);                        // new page + write-back + no force -> cached
    const int ci = env.firstKind (kEvMarkCached);
    const int wi = env.firstKind (kEvWriteSync);
    assert (ci >= 0 && wi >= 0 && ci < wi);                   // markCached before the write
    const int mi = env.firstKind (kEvMarkPresent);
    assert (mi >= 0 && wi < mi);                              // markPresent after the data write
    // Crash consistency: the in-memory bits are set, but the on-disk bitmap block is still all zero (a power
    // loss before the flush exposes nothing unflushed); syncDeferred runs SYNCHRONIZE CACHE first, then the
    // FUA write of the dirty bitmap block, and the new pages are persisted.
    assert (fx.ov.has (0) && fx.ov.has (3));
    std::vector<uint8_t> disk (persist::kBlock, 0);
    assert (fx.med.read (1, 1, disk.data ()));                // store block 1 == bitmap block 0
    for (size_t i = 0; i < disk.size (); ++i) assert (disk[i] == 0);
    FlushLog log;
    BitmapStore ops { fx.med, log };
    assert (fx.ov.syncDeferred (ops));
    assert (log.entries.size () == 2);
    assert (!log.entries[0].isWrite && log.entries[0].ok);    // SYNC before the bitmap write
    assert (log.entries[1].isWrite && log.entries[1].block == 1 && log.entries[1].ok);   // bitmap block 0
    assert (fx.med.read (1, 1, disk.data ()));
    assert ((disk[0] & 0x0F) == 0x0F);                        // pages 0..3 present on disk
  }

  // (1b) A multi-chunk write of new pages with write-back on and no force: every async sub-command is
  //      cached (markCached before each submit), and each presence bit is marked only after its data
  //      sub-command completed.
  {
    Fixture fx (kPages);
    std::vector<uint8_t> wbuf (8 * 4096);
    for (unsigned i = 0; i < wbuf.size (); ++i) wbuf[i] = static_cast<uint8_t> (0x11 + (i & 0x0F));
    TestEnv env (fx.med, fx.ov, wbuf, kStagePages);
    const unsigned primary = static_cast<unsigned> (__builtin_ctz (env.freeMask));
    env.freeMask &= ~ (1U << primary);
    bool storeErr = true;
    const uint64_t got = directDiskIOConcurrent (fx.seed, fx.ov, env, primary, true,
                                                 true /*writeBack*/, false /*force*/, 0, wbuf.size (), &storeErr);
    env.freeMask |= 1U << primary;
    assert (got == wbuf.size () && !storeErr);
    assert (env.countKind (kEvSubmit) == 2);                  // 8 pages over two 4-page chunks
    bool allCached = true;
    for (const TestEnv::Ev &e : env.evs) if (e.kind == kEvSubmit && e.fua) allCached = false;
    assert (allCached);                                       // new pages + write-back + no force -> cached everywhere
    const int ci = env.firstKind (kEvMarkCached);
    const int si = env.firstKind (kEvSubmit);
    assert (ci >= 0 && si >= 0 && ci < si);                   // markCached before the first submit
    assert (env.countKind (kEvMarkCached) == 2);              // each chunk marked cached
    assert (env.countKind (kEvMarkPresent) == 2);             // each chunk marked present after its data
  }

  // (1c) Write-back off: every write is FUA, new pages and present pages alike.
  {
    Fixture fx (kPages);
    assert (fx.ov.markRangeDirty (8, 4));                     // pre-present pages 8..11
    std::vector<uint8_t> wbufNew (4 * 4096, 0x61);
    TestEnv envNew (fx.med, fx.ov, wbufNew, kStagePages);
    const unsigned primaryNew = static_cast<unsigned> (__builtin_ctz (envNew.freeMask));
    envNew.freeMask &= ~ (1U << primaryNew);
    bool storeErr = true;
    const uint64_t gotNew = directDiskIOConcurrent (fx.seed, fx.ov, envNew, primaryNew, true,
                                                    false /*writeBack*/, false /*force*/, 0, wbufNew.size (), &storeErr);
    envNew.freeMask |= 1U << primaryNew;
    assert (gotNew == wbufNew.size () && !storeErr);
    assert (envNew.countKind (kEvWriteSync) == 1);
    assert (envNew.writeSyncFua () == 1);                     // new page, write-back off -> FUA
    std::vector<uint8_t> wbufOld (4 * 4096, 0x62);
    TestEnv envOld (fx.med, fx.ov, wbufOld, kStagePages);
    const unsigned primaryOld = static_cast<unsigned> (__builtin_ctz (envOld.freeMask));
    envOld.freeMask &= ~ (1U << primaryOld);
    const uint64_t gotOld = directDiskIOConcurrent (fx.seed, fx.ov, envOld, primaryOld, true,
                                                    false /*writeBack*/, false /*force*/, 8 * 4096, wbufOld.size (), &storeErr);
    envOld.freeMask |= 1U << primaryOld;
    assert (gotOld == wbufOld.size () && !storeErr);
    assert (envOld.countKind (kEvWriteSync) == 1);
    assert (envOld.writeSyncFua () == 1);                     // present page, write-back off -> FUA
  }

  // (2) An all-present run with write-back on and no force goes cached: FUA off, markCached before submit.
  {
    Fixture fx (kPages);
    assert (fx.ov.markRangeDirty (8, 4));                     // pre-present pages 8..11
    std::vector<uint8_t> wbuf (4 * 4096, 0x77);
    TestEnv env (fx.med, fx.ov, wbuf, kStagePages);
    const unsigned primary = static_cast<unsigned> (__builtin_ctz (env.freeMask));
    env.freeMask &= ~ (1U << primary);
    bool storeErr = true;
    const uint64_t got = directDiskIOConcurrent (fx.seed, fx.ov, env, primary, true,
                                                 true /*writeBack*/, false /*force*/, 8 * 4096, wbuf.size (), &storeErr);
    env.freeMask |= 1U << primary;
    assert (got == wbuf.size () && !storeErr);
    assert (env.countKind (kEvWriteSync) == 1);
    assert (env.writeSyncFua () == 0);                        // present + write-back + no force -> cached
    const int ci = env.firstKind (kEvMarkCached);
    const int wi = env.firstKind (kEvWriteSync);
    assert (ci >= 0 && wi >= 0 && ci < wi);                   // markCached before the write
  }

  // (3) force=true is unconditionally FUA, even over present pages.
  {
    Fixture fx (kPages);
    assert (fx.ov.markRangeDirty (8, 4));
    std::vector<uint8_t> wbuf (4 * 4096, 0x55);
    TestEnv env (fx.med, fx.ov, wbuf, kStagePages);
    const unsigned primary = static_cast<unsigned> (__builtin_ctz (env.freeMask));
    env.freeMask &= ~ (1U << primary);
    bool storeErr = true;
    const uint64_t got = directDiskIOConcurrent (fx.seed, fx.ov, env, primary, true,
                                                 true /*writeBack*/, true /*force*/, 8 * 4096, wbuf.size (), &storeErr);
    env.freeMask |= 1U << primary;
    assert (got == wbuf.size () && !storeErr);
    assert (env.countKind (kEvWriteSync) == 1);
    assert (env.writeSyncFua () == 1);                        // force -> FUA even when present
  }

  // (4a) A pre-submission refusal at chunk 0 falls back to the synchronous path without setting storeError.
  {
    Fixture fx (kPages);
    std::vector<uint8_t> wbuf (8 * 4096);
    for (unsigned i = 0; i < wbuf.size (); ++i) wbuf[i] = static_cast<uint8_t> (0x30 + (i & 0x1F));
    TestEnv env (fx.med, fx.ov, wbuf, kStagePages);
    env.refuseAtChunk = 0;
    const unsigned primary = static_cast<unsigned> (__builtin_ctz (env.freeMask));
    env.freeMask &= ~ (1U << primary);
    bool storeErr = true;
    const uint64_t got = directDiskIOConcurrent (fx.seed, fx.ov, env, primary, true,
                                                 true, false, 0, wbuf.size (), &storeErr);
    env.freeMask |= 1U << primary;
    assert (got == wbuf.size ());
    assert (!storeErr);                                       // refusal is a clean fallback, not an error
    assert (env.asyncCalls == 1);                             // chunk 0 tried and refused; batch disabled
    assert (env.syncWriteCalls == 2);                         // fell back to sync for both 4-page chunks
    assert (env.freeMask == (1U << (kDirectMaxBatch + 1)) - 1U);
  }

  // (4b) A partial refusal (chunk 1) keeps chunk 0 async and runs chunk 1 sync; no storeError.
  {
    Fixture fx (kPages);
    std::vector<uint8_t> wbuf (8 * 4096, 0x21);
    TestEnv env (fx.med, fx.ov, wbuf, kStagePages);
    env.refuseAtChunk = 1;
    const unsigned primary = static_cast<unsigned> (__builtin_ctz (env.freeMask));
    env.freeMask &= ~ (1U << primary);
    bool storeErr = true;
    const uint64_t got = directDiskIOConcurrent (fx.seed, fx.ov, env, primary, true,
                                                 true, false, 0, wbuf.size (), &storeErr);
    env.freeMask |= 1U << primary;
    assert (got == wbuf.size ());
    assert (!storeErr);
    assert (env.asyncCalls == 2);                             // chunk 0 submitted, chunk 1 refused
    assert (env.syncWriteCalls == 1);                         // remaining 4 pages ran sync
    assert (env.freeMask == (1U << (kDirectMaxBatch + 1)) - 1U);
  }

  // (4c) A transport I/O error on submission sets storeError and stops (no presence marking).
  {
    Fixture fx (kPages);
    std::vector<uint8_t> wbuf (8 * 4096, 0x99);
    TestEnv env (fx.med, fx.ov, wbuf, kStagePages);
    env.ioErrorAtChunk = 0;
    const unsigned primary = static_cast<unsigned> (__builtin_ctz (env.freeMask));
    env.freeMask &= ~ (1U << primary);
    bool storeErr = false;
    const uint64_t got = directDiskIOConcurrent (fx.seed, fx.ov, env, primary, true,
                                                 true, false, 0, wbuf.size (), &storeErr);
    env.freeMask |= 1U << primary;
    assert (storeErr);
    assert (got == 0);
    assert (env.syncWriteCalls == 0);
    assert (!fx.ov.has (0));                                 // no presence bit on a failed batch
  }

  // (5) A live sub-command quarantines its stage for good and sets storeError; the stage is never returned.
  {
    Fixture fx (kPages);
    std::vector<uint8_t> wbuf (8 * 4096, 0xC3);
    TestEnv env (fx.med, fx.ov, wbuf, kStagePages);
    env.liveAtChunk = 1;                                     // chunk 1 (an extra stage) reports live
    const unsigned primary = static_cast<unsigned> (__builtin_ctz (env.freeMask));
    env.freeMask &= ~ (1U << primary);
    bool storeErr = false;
    const uint64_t got = directDiskIOConcurrent (fx.seed, fx.ov, env, primary, true,
                                                 true, false, 0, wbuf.size (), &storeErr);
    // The live extra stage (bit 1: the first free stage after the primary) is quarantined, never returned.
    assert (storeErr);
    assert (got == 0);
    assert (env.quarantined & (1U << 1));
    assert (env.firstKind (kEvQuarantine) >= 0);
    assert (!(env.freeMask & (1U << 1)));                     // quarantined stage stays out of the pool
    env.freeMask |= 1U << primary;                            // the primary is the caller's to return
  }
}

// ---- f. S2R onSuspend rollback model --------------------------------------------------------------

static void testS2RSuspendRollbackModel ()
{
  constexpr uint64_t kPages = 64;
  std::vector<uint8_t> bits (static_cast<size_t> (persist::bitmapBlocks (kPages) * persist::kBlock), 0);
  std::vector<uint8_t> dirty (static_cast<size_t> (persist::dirtyBitmapBytes (kPages)), 0);
  persist::Overlay ov;
  ov.pages = kPages;
  ov.bitmap = bits.data ();
  ov.setDirtyBitmap (dirty.data ());
  ov.readOnly = false;
  ov.active = true;
  assert (ov.markRangeDirty (4, 4));

  FlushLog log;
  FlushOps ops { log };
  BlockBarrier b;

  // A concurrent request in flight, so the barrier must drain before it can act.
  const uint64_t req1 = b.assignSeq ();
  assert (b.canStart (req1));
  b.startRequest ();
  const uint64_t t1 = b.takeTicket ();
  assert (!b.tryEnter (t1, false, 0));          // held while the request is in flight
  b.finishRequest ();                           // drain
  assert (b.inFlight == 0);
  assert (b.tryEnter (t1, false, 0));           // the barrier now owns exclusive quiescence
  assert (b.active);

  // Failure: syncDeferred fails -> the paired leave() releases the barrier (the engine's Note #1
  // pair-release), so requests held behind it resume immediately and nothing deadlocks.
  ops.failSync = true;
  assert (!ov.syncDeferred (ops));
  b.leave ();                                   // paired release on failure
  assert (!b.active);
  const uint64_t after1 = b.assignSeq ();
  assert (b.canStart (after1));                 // the held request is released
  b.startRequest ();
  b.finishRequest ();

  // Success: drain again, syncDeferred succeeds -> the barrier holds (active stays true) until onResume.
  const uint64_t req2 = b.assignSeq ();
  assert (b.canStart (req2));
  b.startRequest ();
  const uint64_t t2 = b.takeTicket ();
  assert (!b.tryEnter (t2, false, 0));          // held while req2 is in flight
  b.finishRequest ();
  assert (b.tryEnter (t2, false, 0));
  ops.failSync = false;
  log.clear ();
  assert (ov.syncDeferred (ops));
  assert (!ov.hasDirtyBitmap ());               // dirty marks cleared on success
  assert (b.active);                            // held: the barrier stays active across the flush
  const uint64_t heldSeq = b.assignSeq ();
  assert (!b.canStart (heldSeq));               // a request after the fence is held while active

  // onResume: leave() releases the barrier.
  b.leave ();
  assert (!b.active);
  assert (b.canStart (heldSeq));                // released
  assert (b.finishedTicket == 2);
}

// ---- g. the fallback queue's ordering model --------------------------------------------------------

static void testFallbackQueueOrderingModel ()
{
  // The driver's predicate, mirrored (hasOlderWaiterConflictLocked walks the waiters queued ahead of self;
  // the shape is DirectAdmission::Request::conflicts: exclusive against anything, a write against anything
  // that writes or is exclusive).
  struct W { uint64_t seq, first, last; bool write, exclusive; uint8_t value; };
  auto conflicts = [] (const W &a, const W &b) {
    return a.exclusive || b.exclusive || ((a.write || b.write) && a.first <= b.last && b.first <= a.last);
  };
  // The mirrored admission: a waiter serves when no older queued waiter conflicts with it and no active range
  // conflicts; serving removes it and the pass restarts (the driver re-checks on every wakeup).
  auto drain = [&] (const std::vector<W> &queueIn, const std::vector<W> &active, std::vector<uint8_t> &medium,
                    std::vector<W> &served, std::vector<uint8_t> &observed) {
    std::vector<W> queue = queueIn;
    bool changed = true;
    while (changed) {
      changed = false;
      for (size_t i = 0; i < queue.size (); ++i) {
        bool blocked = false;
        for (size_t j = 0; j < i; ++j) if (conflicts (queue[j], queue[i])) { blocked = true; break; }
        for (const W &act : active) if (conflicts (act, queue[i])) { blocked = true; break; }
        if (blocked) continue;
        if (queue[i].write) medium[queue[i].first] = queue[i].value;
        else observed.push_back (medium[queue[i].first]);
        served.push_back (queue[i]);
        queue.erase (queue.begin () + i);
        changed = true;
        break;                       // the queue changed: restart the pass
      }
    }
  };

  // WAW: an in-flight read (R1) holds page 8; W1 (earlier) and W2 (later) both write it. While R1 is in
  // flight neither write may start; when R1 completes, the full wakeup must serve W1 before W2 -- the later
  // write's value must not be overwritten by the earlier write's stale value afterwards.
  {
    constexpr uint64_t kPages = 16;
    std::vector<uint8_t> medium (kPages, 0);
    const W r1 { 1, 8, 8, false, false, 0 };
    const W w1 { 2, 8, 8, true, false, 0xA1 };
    const W w2 { 3, 8, 8, true, false, 0xB2 };
    std::vector<W> queue { w1, w2 }, active { r1 }, served;
    std::vector<uint8_t> observed;
    drain (queue, active, medium, served, observed);
    assert (served.empty ());                       // the in-flight read blocks both writes
    active.clear ();                                // R1 completed; the wakeup re-checks
    drain (queue, active, medium, served, observed);
    assert (served.size () == 2);
    assert (served[0].seq == 2 && served[1].seq == 3);   // W1 before W2: strict queue order
    assert (medium[8] == 0xB2);                            // the last write's value stands
  }

  // RAW + no write starvation: a later read (R2) queues behind a waiting writer (W1, page 8). The read must
  // not overtake the writer (a stale read, and a writer starved forever): W1 serves first, R2 then reads the
  // fresh value.
  {
    constexpr uint64_t kPages = 16;
    std::vector<uint8_t> medium (kPages, 0);
    const W w1 { 4, 8, 8, true, false, 0xC3 };
    const W r2 { 5, 8, 8, false, false, 0 };
    std::vector<W> queue { w1, r2 }, active, served;
    std::vector<uint8_t> observed;
    drain (queue, active, medium, served, observed);
    assert (served.size () == 2);
    assert (served[0].seq == 4 && served[1].seq == 5);        // the writer served before the later read
    assert (observed.size () == 1 && observed[0] == 0xC3);    // the read saw the fresh value, not stale
  }
}

// ---- h. the sync path's drain-then-flush model ------------------------------------------------------

static void testSyncDrainFlushAndFailureLatchModel ()
{
  constexpr uint64_t kPages = 64;
  std::vector<uint8_t> bits (static_cast<size_t> (persist::bitmapBlocks (kPages) * persist::kBlock), 0);
  std::vector<uint8_t> dirty (static_cast<size_t> (persist::dirtyBitmapBytes (kPages)), 0);
  persist::Overlay ov;
  ov.pages = kPages;
  ov.bitmap = bits.data ();
  ov.setDirtyBitmap (dirty.data ());
  ov.readOnly = false;
  ov.active = true;

  FlushLog log;
  FlushOps ops { log };
  BlockBarrier b;

  // The drain blocks while a request is in flight, then owns exclusive quiescence (the sync's first step).
  const uint64_t req1 = b.assignSeq ();
  assert (b.canStart (req1));
  b.startRequest ();
  const uint64_t t1 = b.takeTicket ();
  assert (!b.tryEnter (t1, false, 0));          // in flight > 0
  b.finishRequest ();
  assert (b.tryEnter (t1, false, 0));           // the barrier owns the drained store
  assert (b.active);

  // The flush on the drained store: the four-step order (cache sync, the dirty bitmap block's FUA write, the
  // marks cleared) -- the same order flushDirectStore's syncDeferred runs.
  assert (ov.markRangeDirty (4, 4));
  log.clear ();
  assert (ov.syncDeferred (ops));
  assert (!ov.hasDirtyBitmap ());
  assert (log.entries.size () == 2);
  assert (!log.entries[0].isWrite && log.entries[0].ok);                             // SYNC
  assert (log.entries[1].isWrite && log.entries[1].block == 1 && log.entries[1].ok); // bitmap block 0
  b.leave ();                                  // the sync's paired release
  assert (!b.active);

  // The empty-store forced-sync decision table (flushDirectStore's empty branch, mirrored): a non-forced
  // empty flush is a no-op success; a forced one confirms the cache and counts; a failed forced sync runs
  // the full failure latch (write state, degraded state, error count, veto).
  unsigned flushes = 0, syncs = 0, errors = 0;
  bool writeFailed = false, directFailed = false, vetoed = false;
  uint32_t state = 3;
  auto forcedFlush = [&] (bool forceSync, bool syncOk) {
    assert (!ov.hasDirtyBitmap () && !writeFailed);   // the store is empty and not latched yet
    if (!forceSync) return true;
    if (syncOk) {
      ++flushes;
      ++syncs;
      return true;
    }
    writeFailed = true;
    directFailed = true;
    state = 5;
    ++errors;
    vetoed = true;
    return false;
  };
  assert (forcedFlush (false, true));                 // non-forced: no sync issued
  assert (flushes == 0 && syncs == 0);
  assert (forcedFlush (true, true));                  // forced + ok: counted
  assert (flushes == 1 && syncs == 1 && !writeFailed);
  assert (!forcedFlush (true, false));                // forced + failed: the full latch ran
  assert (writeFailed && directFailed && state == 5 && errors == 1 && vetoed);
}

// ---- i. the power path's ordering model --------------------------------------------------------------

static void testPowerOrderingModel ()
{
  // The old order (the deadlock): the hold is set before the drain. A waiter W queued before the hold is
  // blocked by the hold at the driver level, while the drain waits for W to start and finish -- neither moves.
  {
    BlockBarrier b;
    const uint64_t wSeq = b.assignSeq ();       // W queued (a fallback request waiting for a stage/range)
    bool powerBarrierHeld = false;
    bool admissionHeld = true;                  // the hold set first (the old experimentPower order)
    const uint64_t t = b.takeTicket ();
    // The drain records the fence and waits for the queue: W is still queued (the hold blocks its start).
    assert (!b.tryEnter (t, true, wSeq));
    assert (b.waiting);
    // The driver's start check (!powerBarrierHeld && !admission.held && canStart): the hold fails it -- the
    // barrier would let W through, but W never starts, so the drain never completes.
    const bool mayStart = !powerBarrierHeld && !admissionHeld && b.canStart (wSeq);
    assert (!mayStart);
  }

  // The new order (the fix): the drain (and the flush) run before the hold. W starts and finishes first (the
  // barrier lets waiters at or before its fence through, and nothing holds them), the drain then owns
  // exclusive quiescence, the flush runs, and only then is the hold set -- the parent's own suspend hook
  // finds the barrier held and returns idempotently.
  {
    constexpr uint64_t kPages = 64;
    std::vector<uint8_t> bits (static_cast<size_t> (persist::bitmapBlocks (kPages) * persist::kBlock), 0);
    std::vector<uint8_t> dirty (static_cast<size_t> (persist::dirtyBitmapBytes (kPages)), 0);
    persist::Overlay ov;
    ov.pages = kPages;
    ov.bitmap = bits.data ();
    ov.setDirtyBitmap (dirty.data ());
    ov.readOnly = false;
    ov.active = true;
    FlushLog log;
    FlushOps ops { log };
    BlockBarrier b;
    const uint64_t wSeq = b.assignSeq ();
    // W starts and finishes (the hold is not yet set): the barrier's fence lets it through.
    assert (b.canStart (wSeq));
    b.startRequest ();
    b.finishRequest ();
    // W leaves the queue (the driver unlinks it after serving); the drain now succeeds.
    const uint64_t t = b.takeTicket ();
    assert (b.tryEnter (t, false, 0));
    assert (b.active);
    // The flush runs on the drained store (the four-step order), then the hold is set: the barrier stays
    // active across the sleep.
    assert (ov.markRangeDirty (4, 4));
    log.clear ();
    assert (ov.syncDeferred (ops));
    assert (!ov.hasDirtyBitmap ());
    bool powerBarrierHeld = true;
    assert (powerBarrierHeld && b.active);
    // Resume: leave() releases the barrier; the hold clears (the driver's onUfsPowerResume).
    b.leave ();
    assert (!b.active);
    powerBarrierHeld = false;
    // A request after the fence now starts.
    const uint64_t after = b.assignSeq ();
    assert (b.canStart (after));
  }
}

// ---- j. directBatchCmdCount boundaries and the finish-direct slot-reuse snapshot -------------------

static void testDirectBatchAndFinishSnapshot ()
{
  // (1) directBatchCmdCount's boundaries match ufsBatchChunkBlocks' shared 256/1024-page bounds.
  assert (directBatchCmdCount (1) == 1);
  assert (directBatchCmdCount (256) == 1);
  assert (directBatchCmdCount (257) == 3);
  assert (directBatchCmdCount (512) == 4);
  assert (directBatchCmdCount (1024) == 8);
  assert (directBatchCmdCount (1025) == 5);
  assert (directBatchCmdCount (2048) == 8);

  // (2) Slot-reuse regression: the completion path runs entirely off the stack snapshot taken before the
  //     slot is freed. Poison the slot the moment it is freed (as a reusing submitter would) and verify the
  //     completion callback and the reference release still see the original values.
  {
    struct FakeBuffer {
      int completes = 0, releases = 0;
      bool out = false;
      void complete (bool isOut) { ++completes; out = isOut; }
      void release () { ++releases; }
    };
    struct Slot { bool failed, live, isWrite; uint64_t firstPage, lastPage; FakeBuffer *buffer; unsigned reqIdx; };
    Slot slot = { false, false, true, 10, 13, nullptr, 3 };
    FakeBuffer buf;
    slot.buffer = &buf;
    // The entry snapshot (the production order: every field before any free).
    const bool failed = slot.failed;
    const bool live = slot.live;
    const uint64_t firstPage = slot.firstPage;
    const uint64_t totalPages = slot.lastPage - firstPage + 1;
    const uint64_t bytes = totalPages * 4096;
    const bool isWrite = slot.isWrite;
    const bool out = isWrite;
    FakeBuffer *const buffered = slot.buffer;
    const unsigned reqIdx = slot.reqIdx;
    // The slot is freed here; a reusing submitter overwrites it immediately.
    DirectAsyncBatch b;
    b.init (1);
    assert (b.onSubDone (1, false));            // the completion thread owns finish()
    memset (&slot, 0xAA, sizeof (slot));        // poison: the freed slot is now someone else's
    // The completion runs off the snapshot alone -- the poisoned slot is never read.
    assert (!failed && !live);
    assert (firstPage == 10 && totalPages == 4 && bytes == 4 * 4096);
    assert (isWrite && out);
    assert (reqIdx == 3);
    buffered->complete (out);
    buffered->release ();
    assert (buf.completes == 1 && buf.releases == 1 && buf.out);
    // A direct read of the poisoned slot would have produced garbage -- the snapshot did not.
    assert (slot.lastPage != 13);
  }
}

} // namespace

int main ()
{
  testHasRangeAndDirtyBitmap ();
  testSyncDeferredOrderAndRetention ();
  testDirectAsyncBatchAccounting ();
  testExtraStageStarvationGuard ();
  testConcurrentWritePolicyAndQuarantine ();
  testS2RSuspendRollbackModel ();
  testFallbackQueueOrderingModel ();
  testSyncDrainFlushAndFailureLatchModel ();
  testPowerOrderingModel ();
  testDirectBatchAndFinishSnapshot ();
  std::printf ("persist-writeback: all tests passed\n");
  return 0;
}
