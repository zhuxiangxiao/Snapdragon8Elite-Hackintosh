// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <IOKit/IOBSD.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <libkern/crypto/sha2.h>
#include <mach/machine.h>
#include <machine/machine_routines.h>
#include <mach/vm_param.h>   // max_mem: the RAM window line in start()
#include <vm/vm_kern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <libkern/libkern.h>
#include "SparseDisk.h"
#include "PersistOverlay.h"
#include "DirectAsync.h"
#include "BlockBarrier.h"
#include "VolatileDisk.h"
#include "VolatilePool.h"
#include <IOKit/storage/IOStorage.h>
#include "PowerHold.h"
#include <PianoPowerContract.h>   // UniXNU-piano: the Data disk's part of a system sleep (native-ufs-suspend=1, PowerHold.h)
#include <PianoDiskIdentity.h>    // UniXNU-piano: the Data disk as an internal disk to diskutil (piano-disk-identity)

extern "C" {
extern unsigned long gPhysBase, gPhysSize;
extern uint64_t gDramBase, gDramSize;   // the ADT's /chosen dram-base, dram-size (arm_init)
int native_ram_block_volume_device(const char *, dev_t *, char *, size_t);
volatile uint32_t native_ram_block_ready = 0;
volatile uint64_t native_ram_block_bytes = 0;
volatile uint64_t native_ram_block_reads = 0;
volatile uint64_t native_ram_block_writes = 0;
volatile uint64_t native_ram_block_failures = 0;
volatile uint64_t native_ram_block_resident_bytes = 0;
volatile uint32_t native_ram_block_sparse = 0;
uint8_t native_ram_block_seed_sha256[32];
// Optional persistence of the changed pages through a board-provided store window (see PersistOverlay.h). All weak: a build
// without the provider keeps the volatile disk.
unsigned native_ufs_store_mode(void);
int native_ufs_store_open(uint64_t, uint64_t *, const char **);
int native_ufs_store_read(uint64_t, uint32_t, void *);
int native_ufs_store_write(uint64_t, uint32_t, const void *);
int native_ufs_store_sync(void);
int native_ufs_store_read_tracked(uint64_t, uint32_t, void *, bool *);
int native_ufs_store_read_queued(uint64_t, uint32_t, void *, bool *);
int native_ufs_store_write_tracked(uint64_t, uint32_t, const void *, bool *);
int native_ufs_store_write_cached_tracked(uint64_t, uint32_t, const void *, bool *);
unsigned native_ufs_store_data_slots(void);
void native_ufs_slot_stats(uint32_t *, uint32_t *, uint64_t *);
unsigned native_ufs_store_gpt_check(void);
// The store's async counterparts (NativeUfs): one command each through the engine, the callback running outside the
// interrupt exactly once. 1: submitted; 0: the transport or the window is not usable now; -1: refused before the
// doorbell (the caller falls back to the chunked synchronous path). The batch submit takes the request's
// IOMemoryDescriptor and walks its physical segments (the zero-copy fast path).
int native_ufs_store_read_async(uint64_t, uint32_t, void *, void (*)(void *, int, bool), void *);
int native_ufs_store_write_async(uint64_t, uint32_t, const void *, bool, void (*)(void *, int, bool), void *);
int native_ufs_store_sync_async(void (*)(void *, int, bool), void *);
int native_ufs_store_submit_pages_batch_async(int, int, uint64_t, uint32_t, void *, uint64_t,
                                              void (*)(void *, int, bool), void *);
int native_ufs_store_register_ready_cb(void (*)(void *), void *);
int native_ufs_store_register_power_cb(bool (*)(void *), void (*)(void *), void *);
// NativeUfs's store window commands (count, mach ticks, the longest single call), reported in machdep.piano_data_io
// (UniXNU-piano 2026-11-25, disk-speed lane: the device side of a Data request, without the gate/stage wait above it).
extern volatile uint64_t native_ufs_store_rd_ops, native_ufs_store_rd_ticks, native_ufs_store_wr_ops, native_ufs_store_wr_ticks,
                         native_ufs_store_sync_ops, native_ufs_store_sync_ticks, native_ufs_store_max_ticks;
// UniXNU-piano (NativeUfs, native-ufs-suspend=1): the Data disk's power parent (nullptr: no part in a system sleep), and the veto a
// failed store sync sends it (its suspend then leaves the link up).
IOService *native_ufs_power_parent(void);
void native_ufs_power_veto(const char *who);
// Diagnostics. state: 0 off, 1 blank (read-only probe), 2 resumed, 3 fresh, 4 refused/failed, 5 degraded after an I/O error,
// 6 resumed read-only (probe), 7 kept (another seed's store, untouched; Data volatile). header: persist::checkHeader result.
// flags: the header's extension flags (1 self-contained); store_tag: the first 4 bytes of the store's seed digest;
// flattened: pages data-store-flatten wrote this boot; volatile_bytes: RAM held by the volatile disk's written pages.
volatile uint32_t native_data_persist_state = 0, native_data_persist_header = 9, native_data_persist_gpt = 0xff, native_data_persist_gpt_after = 0xff,
                  native_data_persist_flags = 0, native_data_persist_store_tag = 0;
volatile uint64_t native_data_persist_pages = 0, native_data_persist_loaded = 0, native_data_persist_writes = 0,
                  native_data_persist_syncs = 0, native_data_persist_errors = 0, native_data_persist_first_lba = 0,
                  native_data_persist_present = 0, native_data_persist_flattened = 0, native_ram_block_volatile_bytes = 0;
}

SYSCTL_DECL(_machdep);

// UniXNU-piano (2026-11-11, docs/forensics-2026-11-11.md): native-ram-trace=1 prints a short console line before and after each step
// of the Data store's set-up: the waits for IOBSD and for NativeUfs's root layout, the GPT check, the window, the header and bitmap
// I/O, the cache syncs, the disk's registration. Each line carries the milliseconds since the publish thread started, so a set-up
// that stops names the step it stopped in and how long the steps before it took. Without the argument nothing is printed and the
// set-up is unchanged (the same I/O in the same order; the trace only observes it).
namespace {
bool gStoreTrace;
uint64_t gStoreTraceStart;
__attribute__((format(printf, 1, 2))) void storeTrace(const char *format, ...)
{
  if (!gStoreTrace) return;
  char line[200];
  va_list ap;
  va_start(ap, format);
  vsnprintf(line, sizeof line, format, ap);
  va_end(ap);
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time() - gStoreTraceStart, &ns);
  IOLog("NativeRamBlock: store +%llu ms: %s\n", ns / 1000000, line);
}
// One store call of the set-up, before (done false) or after it (done true, ok its result). The header block is described once read;
// the bitmap gets a line at its first block, every 32nd and its last; the page area its first call; every failure its own line.
void storeTraceIo(char op, uint64_t block, uint32_t count, uint64_t bitmapBlocks, bool done, bool ok, const void *data)
{
  if (!gStoreTrace) return;
  const char *what = op == 'r' ? "read" : "write";
  if (done && !ok) {
    storeTrace("%s of block %llu (%u blocks) FAILED", what, block, count);
    return;
  }
  if (block == 0) {
    if (!done) {
      storeTrace("%s the header (block 0)", op == 'r' ? "reading" : "writing");
    } else if (op == 'w') {
      storeTrace("header written");
    } else {
      persist::HeaderInfo info;
      const int parsed = data ? persist::parseHeader(static_cast<const uint8_t *>(data), &info) : 1;
      if (parsed == 1) storeTrace("header read: no store header (blank or foreign)");
      else if (parsed == 2) storeTrace("header read: damaged (version, size or CRC)");
      else
        storeTrace("header read: SHNGDATA v1, %llu pages, seed %08x, generation %llu, flags %u", info.pages, persist::seedTag(info.seed),
                   info.generation, info.flags);
    }
    return;
  }
  if (block <= bitmapBlocks) {
    if (!done && block == 1)
      storeTrace(op == 'r' ? "reading the bitmap (%llu blocks)" : "clearing the bitmap (%llu blocks, one FUA write each)", bitmapBlocks);
    else if (done && block == bitmapBlocks)
      storeTrace(op == 'r' ? "bitmap read (%llu blocks)" : "bitmap cleared (%llu blocks)", bitmapBlocks);
    else if (done && block % 32 == 0)
      storeTrace("bitmap block %llu of %llu %s", block, bitmapBlocks, op == 'r' ? "read" : "written");
    return;
  }
  static bool pagesSeen;
  if (!pagesSeen) {
    if (done) pagesSeen = true;
    storeTrace("%s page area block %llu (%u blocks)%s", what, block, count, done ? ": done (later page calls get no line)" : "");
  }
}
}  // namespace

class NativeRamBlock : public IOBlockStorageDevice {
  OSDeclareDefaultStructors(NativeRamBlock)
  IOLock *gate = nullptr;
  uint8_t *memory = nullptr;
  uint64_t capacity = 0;
  bool online = false;
  // UniXNU-piano: the IOMedia's and diskutil's name (PianoDiskIdentity.h): "UFS 4.0 Data" with the store on UFS (data-persist), "RAM
  // Data" without; nullptr with piano-disk-identity=0 (the old "Native Owned RAM block storage").
  const char *product = nullptr;
  RamSparseDisk sparse = {};
  // A disk above 2 GiB keeps only the nonzero pages of its seed (SeedDisk.h), in memory proportional to the content, and is served by the
  // direct (store-backed) path when the persistent store is open read-write; otherwise (UniXNU-piano) by the volatile disk below.
  SeedDisk big = {};
  bool isBig = false;
  // UniXNU-piano: the volatile disk of a large seed (VolatileDisk.h), set up by attachStore whenever the store is not open read-write.
  // Its pages come from `pool` (VolatilePool.h), which a refill thread fills in chunks (2 MiB, smaller ones when those fail) and which
  // takes the boot reservation (data-volatile-reserve-mib) at once; the I/O path never allocates.
  VolatileDisk vol = {};
  VolatilePool pool;
  bool refillStop = false, unmapOn = false;        // the refill thread's backoff sleeps on &refillStop: only stop() wakes it
  uint8_t spareEvent = 0;                          // writers wait on &spareEvent, the refill thread on &pool
  uint64_t statusShown = ~0ULL, refusalsShown = 0, statusAt = 0, refillStartedAt = 0;
  bool reserveShown = false;
  static constexpr uint32_t kAdmitMs = 10000;      // the longest a write waits for pages before it is refused (an I/O error)
  static uint64_t volatileBudgetPages() {
    uint32_t mib = 0;
    if (PE_parse_boot_argn("data-volatile-mib", &mib, sizeof mib) && mib >= 64 && mib <= 65536) return mib * 256ULL;
    uint64_t pages = gPhysSize / 4 / 4096;          // a quarter of the memory this kernel manages
    // At most 2 GiB until k27 0065 is in the kernel: with the 13 GiB window kmem's private data range is 2611 MiB, and a budget
    // past it sends chunks into the shared range, where a failed contiguous allocation leaks gobbled pages (0065, bringup-debugging.md §6).
    return pages < 65536 ? 65536 : pages > 524288 ? 524288 : pages;   // 256 MiB .. 2 GiB
  }
  // The boot reservation, taken by the refill thread as soon as the disk is set up, before the GPU and the desktop take memory and
  // the kernel's address ranges (2026-11-12: at 1080 MiB held no 2 MiB was left in the range IOMallocAligned uses). Default a sixth of
  // the memory this kernel manages, at most 512 MiB and the budget: reserving 2 GiB up front exhausts KMA_DATA (~1896 MiB) before the
  // desktop boots. Its pages are wired for the whole boot. Past it the pool grows on demand as Data is written, from kmem's private
  // data range first (not the GPU's) and smaller chunks when 2 MiB fail.
  // data-volatile-reserve-mib=N: N MiB (up to the budget; 0: none, the pool grows from the start).
  static uint64_t volatileReservePages(uint64_t budget) {
    uint64_t pages = gPhysSize / 6 / 4096;
    if (pages > 131072) pages = 131072;
    uint32_t mib = 0;
    if (PE_parse_boot_argn("data-volatile-reserve-mib", &mib, sizeof mib) && mib <= 65536) pages = mib * 256ULL;
    return pages < budget ? pages : budget;
  }
  // The refill thread's allocators, in the order it tries them at each chunk size (VolatilePool.h kinds): 0 IOMallocData, kmem's
  // private data range (kalloc_large: KMA_DATA); 1 IOMallocAligned, the shared data range (KMA_DATA_SHARED, where the GPU's kernel
  // buffers are); 2 IOMalloc, the default heap (kmem's pointer ranges; a zone for a single page). All wired, none from the I/O path.
  static constexpr uint32_t kChunkKinds = 3;
  static uint8_t *volatileAllocChunk(uint32_t pages, uint32_t kind) {
    const vm_size_t bytes = (vm_size_t) pages * 4096;
    if (kind == 0) return static_cast<uint8_t *>(IOMallocData(bytes));
    if (kind == 1) return static_cast<uint8_t *>(IOMallocAligned(bytes, 4096));
    return static_cast<uint8_t *>(IOMalloc(bytes));
  }
  static void volatileFreeChunk(uint8_t *chunk, uint32_t pages, uint32_t kind) {
    const vm_size_t bytes = (vm_size_t) pages * 4096;
    if (kind == 0) IOFreeData(chunk, bytes);
    else if (kind == 1) IOFreeAligned(chunk, bytes);
    else IOFree(chunk, bytes);
  }
  static void volatileRefillThread(void *argument, wait_result_t);
  void volatileStatus(bool always);
  void volatileReserveShown();
  uint8_t seedHash[32] = {};
  persist::Overlay overlay;
  uint8_t *overlayBits = nullptr, *stage = nullptr;   // stage: kStagePages pages, one write or read run
  static constexpr uint32_t kStagePages = 32;
  bool storeAttached = false;
  // UniXNU-piano: a system sleep (native-ufs-suspend=1): off syncs the store and holds new requests, on releases them (PowerHold.h).
  DataPowerHold power;
  bool powerJoined = false, powerSeenOn = false;   // powerSeenOn: the first on came (an off before it is no system sleep)
  uint64_t powerWaits = 0;
  // Direct mode (the store is open read-write): changed pages live in the store window only, never in RAM; reads of them go to the
  // window. A failed store write stops all further writes (a page the system was told is written must be on the medium).
  bool direct = false, directFailed = false;
  bool concurrentArmed = false, writeBack = false;
  DirectAdmission admission;
  DirectCommitQueue commits;
  DirectWriteState writeState;
  IOLock *commitGate = nullptr;  // non-null only when the boot opted in and setup acquired a pool
  uint8_t *stages[DirectAdmission::kDepth] = {};
  bool keepLegacyBitmap = false;  // a tracked serial write may still DMA from the live bitmap
  uint64_t bitmapPublications = 0;
  uint64_t fuaWrites = 0, cachedWrites = 0, fuaTicks = 0, cachedTicks = 0, flushes = 0, barriers = 0, forcedWrites = 0;
  // ---- The concurrent engine (the store's zero-copy fast path + its staging fallback) ----------------------------
  static constexpr unsigned kDirectAsyncReqs = 31;        // the store's data slots (native_ufs_store_data_slots)
  static constexpr unsigned kDirectStages = 5;            // the staging fallback pool
  static constexpr uint32_t kDirectStageMaxPages = 256;   // 1 MiB per stage (the store's per-command maximum)
  static constexpr unsigned kMaxActiveRanges = kDirectAsyncReqs + kDirectStages;   // 36 <= 63
  struct DirectStage { IOBufferMemoryDescriptor *desc = nullptr; uint8_t *buf = nullptr; uint32_t pages = 0; };
  struct DirectAsyncReq {
    NativeRamBlock *disk = nullptr;
    uint64_t firstPage = 0, lastPage = 0;
    bool write = false;
    IOMemoryDescriptor *buffer = nullptr;
    IOStorageCompletion completion = {};
    uint64_t reqSeq = 0;
    unsigned reqIdx = 0, rangeIdx = 0;
    DirectAsyncBatch batch;
  };
  struct DirectRangeSlot { uint64_t first = 0, last = 0; bool write = false, exclusive = false, occupied = false; };
  struct DirectWaiter { uint64_t reqSeq = 0; uint64_t first = 0, last = 0; bool write = false, exclusive = false; DirectWaiter *next = nullptr; };   // a fallback queue node (the request itself stays on its thread's stack)
  BlockBarrier directBarrier;
  IOLock *bitmapLock = nullptr, *asyncWaitLock = nullptr;
  uint8_t *overlayDirtyBits = nullptr;
  DirectStage directStages[kDirectStages] = {};
  unsigned directStageCount = 0;
  uint32_t directStageFree = 0, directStageQuarantined = 0;
  DirectAsyncReq directAsyncRecords[kDirectAsyncReqs] = {};
  uint32_t directAsyncFree = 0;
  DirectRangeSlot activeRanges[kMaxActiveRanges] = {};
  uint64_t activeRangeMask = 0;
  unsigned directActive = 0, directPeak = 0;
  unsigned directFallbackQueued = 0;
  DirectWaiter *directWaitHead = nullptr, *directWaitTail = nullptr;
  bool powerBarrierHeld = false;
  bool directConcurrentReady = false;
  DirectAsyncReq *deferredItems[kDirectAsyncReqs] = {};
  unsigned deferredCount = 0;
  using AsyncQueue = DirectAsync<IOMemoryDescriptor, IOStorageCompletion>;
  AsyncQueue *async = nullptr;
  bool asyncEnabled = false, asyncEnding = false;
  unsigned asyncStages[2] = {};
  uint64_t queueAccepted = 0, queueFull = 0, queueFinished = 0, queueCallbacks = 0;
  uint64_t queueWaitTicks = 0, queueIOTicks = 0, queueCompletionTicks = 0;
  struct sysctl_oid modeOid = {}, statsOid = {};
  bool sysctlsRegistered = false;

  struct DirectEnv {
    NativeRamBlock &disk;
    void lock() { IOLockLock(disk.gate); }
    void unlock() { IOLockUnlock(disk.gate); }
    void wait() { IOLockSleep(disk.gate, &disk.admission, THREAD_UNINT); }
    void wake() { IOLockWakeup(disk.gate, &disk.admission, false); }
    void lockCommit() { IOLockLock(disk.commitGate); }
    void unlockCommit() { IOLockUnlock(disk.commitGate); }
  };
  void configureDirect();
  void registerDirectSysctls();
  static int directModeSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
  static int directStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
  IOReturn serveExperiment(IOMemoryDescriptor *, uint64_t, uint64_t, bool, IOStorageCompletion *);
  struct DirectResult { IOReturn status; uint64_t actual; };
  DirectResult executeDirect(DirectEnv &, DirectAdmission::Request &, int, IOMemoryDescriptor *, uint64_t, uint64_t);
  void configureAsync();
  IOReturn submitAsync(DirectEnv &, IOMemoryDescriptor *, uint64_t, uint64_t, bool, const IOStorageCompletion &);
  void runAsync(bool);
  static void readWorker(void *, wait_result_t);
  static void writeWorker(void *, wait_result_t);
  static void completionWorker(void *, wait_result_t);
  IOReturn synchronizeDirect(IOOptionBits);
  bool flushWriteBack();
  IOReturn experimentPower(unsigned long);
  // The concurrent engine's entry points (doAsyncReadWrite's routing) and its pieces.
  enum : int { kDirectTryFallback = -2, kDirectTryError = -3 };
  int tryDirectAsync(IOMemoryDescriptor *, uint64_t, uint64_t, bool, bool, IOStorageCompletion *);
  IOReturn serveDirectFallback(IOMemoryDescriptor *, uint64_t, uint64_t, bool, bool, IOStorageCompletion *);
  void finishDirectAsync(DirectAsyncReq *);
  static void onDirectAsyncSubDone(void *, int, bool);
  static void deferredWorkThread(void *, wait_result_t);
  bool directMarkPresent(uint64_t, uint64_t);
  bool flushDirectStore(bool forceSync = false);
  bool drainEngineBarrier();
  static bool onUfsPowerSuspend(void *);
  static void onUfsPowerResume(void *);
  bool hasRangeConflictLocked(bool, bool, uint64_t, uint64_t) const;
  bool hasOlderWaiterConflictLocked(const DirectWaiter *) const;
  void directWriteAccounting(uint64_t actual, bool cached) {
    __atomic_fetch_add(&native_data_persist_writes, (actual + 4095) / 4096, __ATOMIC_RELAXED);
    if (!cached) __atomic_fetch_add(&native_data_persist_syncs, 1, __ATOMIC_RELAXED);
  }
  struct StoreOps {
    // UniXNU-piano: the set-up's calls get native-ram-trace=1's lines (attachStore sets traceBitmap to the bitmap's size); 0: none.
    uint64_t traceBitmap = 0, runtimeBitmap = 0;
    uint64_t *bitmapPublications = nullptr;
    bool read(uint64_t b, uint32_t n, void *d) {
      __atomic_fetch_add(&native_data_persist_loaded, n, __ATOMIC_RELAXED);
      if (!traceBitmap) return native_ufs_store_read(b, n, d);
      storeTraceIo('r', b, n, traceBitmap, false, false, nullptr);
      const bool ok = native_ufs_store_read(b, n, d);
      storeTraceIo('r', b, n, traceBitmap, true, ok, d);
      return ok;
    }
    bool write(uint64_t b, uint32_t n, const void *s) {
      if (!traceBitmap) {
        const bool ok = native_ufs_store_write(b, n, s);
        if (ok && b && b <= runtimeBitmap) __atomic_fetch_add(bitmapPublications, 1, __ATOMIC_RELAXED);
        return ok;
      }
      storeTraceIo('w', b, n, traceBitmap, false, false, nullptr);
      const bool ok = native_ufs_store_write(b, n, s);
      storeTraceIo('w', b, n, traceBitmap, true, ok, s);
      return ok;
    }
    bool sync() {
      if (!traceBitmap) return native_ufs_store_sync();
      storeTrace("cache sync");
      const bool ok = native_ufs_store_sync();
      storeTrace(ok ? "synced" : "cache sync FAILED");
      return ok;
    }
  };
  void persistFailed() { overlay.active = false; native_data_persist_state = 5; __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED); }
public:
  // Called once, before the Data volume is mounted (native_ram_block_volume_seed): open the store window, put the pages that
  // earlier boots changed back into the sparse disk, and from then on write changed pages through. The seed identity
  // (seedHash) is not affected. Any refusal or error leaves the disk volatile, exactly as without persistence.
  // Boot arguments (docs/data-store.md):
  //   sheng-data-reset=1|2   start the store over, whatever it holds (the old pages are dropped, not applied); 2 also asks for Setup
  //                          (BootWatchdogPolicy.c)
  //   data-store-replace=1   UniXNU-piano: replace a store made for another seed. Without it such a store is kept untouched and Data
  //                          runs volatile for this boot (state 7). =0x<8 hex>: only the store whose seed begins with those digits.
  //   data-store-flatten=1   UniXNU-piano: write every seed page the store lacks into it, then mark it self-contained (resumable)
  static bool discardRequested() { uint32_t v = 0; return PE_parse_boot_argn("sheng-data-reset", &v, sizeof v) && (v == 1 || v == 2); }
  static uint32_t replaceRequested() { uint32_t v = 0; return PE_parse_boot_argn("data-store-replace", &v, sizeof v) ? v : 0; }
  static bool flattenRequested() { uint32_t v = 0; return PE_parse_boot_argn("data-store-flatten", &v, sizeof v) && v == 1; }
  //   data-store-lba=N       UniXNU-piano (2026-11-13, a second store: docs/k273-line.md): the store window must start at LBA N
  //                          (NativeUfs refuses another place) and the store must be bound to it (PersistOverlay.h kBound): a valid
  //                          store not bound to N is kept as another seed's; a new store is bound to N. 0 or absent: as before.
  static uint64_t bindRequested() { uint64_t v = 0; return PE_parse_boot_argn("data-store-lba", &v, sizeof v) ? v : 0; }
  static void seedText(const uint8_t digest[32], char out[9]) { snprintf(out, 9, "%08x", persist::seedTag(digest)); }
  static constexpr uint32_t kFlattenPages = 256;   // 1 MiB per flatten run
  // data-store-flatten (PersistOverlay.h flatten): only this seed's store, open read-write. Runs before the disk is published.
  void flattenStore() {
    char ours[9], theirs[9];
    seedText(seedHash, ours);
    seedText(overlay.storeSeed, theirs);
    if (!direct || !overlay.active || overlay.readOnly) {
      IOLog("NativeRamBlock: data-store-flatten=1: the store is not open read-write this boot (state %u); nothing flattened\n",
            native_data_persist_state);
      return;
    }
    if (overlay.selfContained) {
      IOLog("NativeRamBlock: data-store-flatten=1: the store is self-contained already (made with seed %s); nothing to do\n", theirs);
      return;
    }
    uint8_t *buffer = static_cast<uint8_t *>(IOMallocZero(kFlattenPages * persist::kBlock));
    const uint32_t runPages = buffer ? kFlattenPages : kStagePages;
    const uint64_t before = overlay.present;
    uint64_t written = 0;
    IOLog("NativeRamBlock: flatten: seed %s, %llu of %llu pages present; writing the seed's other pages into the store\n",
          ours, overlay.present, overlay.pages);
    StoreOps ops;
    int result = isBig ? overlay.flatten(ops, big, buffer ? buffer : stage, runPages, &written)
                       : overlay.flatten(ops, sparse, buffer ? buffer : stage, runPages, &written);
    if (buffer) IOFree(buffer, kFlattenPages * persist::kBlock);
    native_data_persist_flattened = written;
    native_data_persist_present = overlay.present;
    native_data_persist_flags = overlay.flags;
    if (result > 0) {
      IOLog("NativeRamBlock: flatten done: %llu seed pages written now (%llu present before, %llu now); the store is self-contained: "
            "any seed boots it from now on, a seed only starts a new store\n", written, before, overlay.present);
    } else {
      // Every run that reached the medium carries its bits; what is on the medium is still this seed's valid store.
      directFailed = true;
      native_data_persist_state = 5;
      __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
      IOLog("NativeRamBlock: flatten stopped by a store error after %llu pages: the store stays seed %s's and valid; Data writes are off "
            "this boot; data-store-flatten=1 again resumes it\n", written, ours);
    }
  }
  void attachStore() {
    if (!gate) return;
    IOLockLock(gate);
    if (storeAttached || !online) { IOLockUnlock(gate); return; }
    storeAttached = true;
    char ours[9], theirs[9] = "-";
    seedText(seedHash, ours);
    unsigned mode = &native_ufs_store_mode ? native_ufs_store_mode() : 0;
    storeTrace("set-up: data-persist=%u, seed %s, %s disk", mode, ours, isBig ? "large" : sparse.pages ? "sparse" : "flat");
    if (mode && (sparse.pages || isBig) && &native_ufs_store_open && &native_ufs_store_read && &native_ufs_store_write &&
        &native_ufs_store_sync && &native_ufs_store_gpt_check) {
      uint64_t pages = (isBig ? big.bytes : sparse.bytes) / 4096, first = 0;
      const char *why = "";
      native_data_persist_pages = pages;
      storeTrace("GPT check");
      native_data_persist_gpt = native_ufs_store_gpt_check();
      storeTrace("GPT check: %u; opening the window (%llu blocks)", native_data_persist_gpt, persist::windowBlocks(pages));
      if (!native_ufs_store_open(persist::windowBlocks(pages), &first, &why)) {
        native_data_persist_state = 4;
        storeTrace("window refused: %s", why);
        IOLog("NativeRamBlock: persistent store refused: %s\n", why);
      } else {
        native_data_persist_first_lba = first;
        uint64_t bb = persist::bitmapBlocks(pages);
        overlayBits = static_cast<uint8_t *>(IOMallocZero(bb * persist::kBlock));
        stage = static_cast<uint8_t *>(IOMallocZero(kStagePages * persist::kBlock));
        StoreOps ops;
        if (gStoreTrace) ops.traceBitmap = bb;
        storeTrace("window open at LBA %llu; opening the store (%s, data-store-replace %#x, sheng-data-reset %d)", first,
                   mode == 1 ? "read only" : "read-write", replaceRequested(), discardRequested() ? 1 : 0);
        const uint64_t bind = bindRequested();
        persist::Open result = overlayBits && stage ? overlay.open(ops, pages, seedHash, mode == 1, overlayBits, discardRequested(),
                                                                   replaceRequested(), bind)
                                                    : persist::Open::Failed;
        if (bind)
          IOLog("NativeRamBlock: data-store-lba=%llu: window at LBA %llu, store %s\n", bind, first,
                overlay.boundElsewhere ? (overlay.boundLba ? "bound to another window: kept" : "not bound to a window: kept")
                : result == persist::Open::Fresh ? "new, bound to it" : overlay.boundLba == bind ? "bound to it" : "-");
        storeTrace("store opened: %s (header check %d, generation %llu, present %llu)",
                   result == persist::Open::Resumed ? "resumed" : result == persist::Open::Fresh ? "fresh"
                   : result == persist::Open::Blank ? "blank" : result == persist::Open::Kept ? "kept" : "FAILED",
                   overlay.header, overlay.generation, overlay.present);
        native_data_persist_header = static_cast<uint32_t>(overlay.header);
        native_data_persist_flags = overlay.flags;
        native_data_persist_store_tag = persist::seedTag(overlay.storeSeed);
        if (overlay.header == 0 || overlay.header == 3) seedText(overlay.storeSeed, theirs);
        if (result == persist::Open::Failed) {
          native_data_persist_state = 4;
          overlay.active = false;
        } else if (result == persist::Open::Blank) {
          native_data_persist_state = 1;
        } else if (result == persist::Open::Kept) {
          // UniXNU-piano store guard: another seed's store (a test image, a rebuilt seed) is never replaced without being asked to.
          native_data_persist_state = 7;
          overlay.active = false;
          IOLog("NativeRamBlock: the store belongs to seed %s (this seed %s): kept; Data is volatile this boot; data-store-replace=1 starts over\n",
                theirs, ours);
        } else if (result == persist::Open::Fresh) {
          native_data_persist_state = 3;
          direct = mode == 2;
          if (overlay.replaced)
            IOLog("NativeRamBlock: the store was started over on request (data-store-replace or sheng-data-reset): a new store for seed %s, "
                  "generation %llu\n", ours, overlay.generation);
        } else if (mode == 2) {
          // Resumed read-write: nothing is copied into RAM. The window answers for every page whose bit is set.
          direct = true;
          native_data_persist_state = 2;
        } else if (isBig) {
          // A large disk has no RAM copy to load the store into (the loader below would need sparse.pages): the probe proves the
          // header and bitmap and leaves them alone.
          native_data_persist_state = 6;
          overlay.active = false;
          IOLog("NativeRamBlock: read-only probe: the store's %llu pages are not applied to a large disk; Data is the seed's this boot\n",
                overlay.present);
        } else {
          if (overlay.selfContained && !overlay.sameSeed) {
            // The store holds every page of its own seed; this seed's pages must not show through its clear bits.
            for (uint64_t i = 0; i < sparse.bytes / 4096; ++i)
              if (sparse.pages[i]) { IOFree(sparse.pages[i], 4096); sparse.pages[i] = nullptr; sparse.resident -= 4096; }
          }
          struct Loader {
            NativeRamBlock *self;
            bool operator()(uint64_t i, const uint8_t *page) {
              if (i >= self->sparse.bytes / 4096) return false;
              if (!self->sparse.pages[i]) {
                uint8_t *fresh = static_cast<uint8_t *>(IOMallocZero(4096));
                if (!fresh) return false;
                self->sparse.pages[i] = fresh;
                self->sparse.resident += 4096;
              }
              memcpy(self->sparse.pages[i], page, 4096);
              __atomic_fetch_add(&native_data_persist_loaded, 1, __ATOMIC_RELAXED);
              return true;
            }
          } load = { this };
          if (overlay.forEachPresent(ops, load, stage, kStagePages)) {
            native_data_persist_state = mode == 1 ? 6 : 2;
            native_ram_block_resident_bytes = sparse.resident;
          } else {
            // A partly restored disk would be worse than a volatile one, but the pages already copied are consistent
            // overlay content; stop writing back and let the system decide what it can mount.
            native_data_persist_state = 4;
            overlay.active = false;
          }
        }
        if (result == persist::Open::Resumed && overlay.selfContained)
          IOLog("NativeRamBlock: self-contained store (made with seed %s, %llu pages flattened; this seed %s): the seed is not read\n",
                theirs, overlay.flattened, ours);
        if (flattenRequested()) {
          if (result == persist::Open::Kept)
            IOLog("NativeRamBlock: data-store-flatten=1: the store is seed %s's and flattens only under that seed; nothing written\n", theirs);
          else flattenStore();
        }
        native_data_persist_present = overlay.present;
        native_data_persist_gpt_after = native_ufs_store_gpt_check();
      }
    }
    if (isBig && !direct) {
      // UniXNU-piano: a large seed without the store open read-write runs volatile (VolatileDisk.h) instead of refusing writes, its
      // pages from a budgeted pool that a refill thread fills (VolatilePool.h): the I/O path never allocates.
      vol.bytes = big.bytes;
      pool.budgetPages = volatileBudgetPages();
      pool.prefillPages = volatileReservePages(pool.budgetPages);
      pool.chunkCapacity = VolatilePool::capacityFor(pool.budgetPages);
      pool.chunks = static_cast<VolatileChunk *>(IOMallocZero(pool.chunkCapacity * sizeof(VolatileChunk)));
      refillStartedAt = mach_absolute_time();
      vol.dir = static_cast<uint8_t ***>(IOMallocZero(VolatileDisk::entries(vol.bytes) * sizeof(uint8_t **)));
      thread_t refill = nullptr;
      if (vol.dir && pool.chunks) {
        retain();                                     // the refill thread's; released when it ends (stop())
        if (kernel_thread_start(volatileRefillThread, this, &refill) != KERN_SUCCESS) { release(); refill = nullptr; }
        else thread_deallocate(refill);
      }
      if (!refill) {
        if (vol.dir) IOFree(vol.dir, VolatileDisk::entries(vol.bytes) * sizeof(uint8_t **));
        if (pool.chunks) IOFree(pool.chunks, pool.chunkCapacity * sizeof(VolatileChunk));
        vol.dir = nullptr; pool.chunks = nullptr; pool.chunkCapacity = 0;
        IOLog("NativeRamBlock: the volatile disk could not be set up: Data writes are refused this boot\n");
      } else {
        // Unmap (TRIM) gives APFS's freed blocks back to the pool, so the disk holds about the live data, not every block ever written.
        uint32_t unmap = 1;
        PE_parse_boot_argn("data-volatile-unmap", &unmap, sizeof unmap);
        unmapOn = unmap != 0;
        if (unmapOn) {
          if (OSDictionary *features = OSDictionary::withCapacity(1)) {
            features->setObject(kIOStorageFeatureUnmap, kOSBooleanTrue);
            setProperty(kIOStorageFeaturesKey, features);
            features->release();
          }
        }
        IOLog("NativeRamBlock: volatile: budget %llu MiB (data-volatile-mib), %llu MiB reserved at start (data-volatile-reserve-mib), "
              "chunks of 2 MiB down to a page; a write past the budget (no space) or after %u ms without pages (no memory) fails as an "
              "I/O error; unmap %s\n",
              pool.budgetPages / 256, pool.prefillPages / 256, kAdmitMs, unmapOn ? "on" : "off (data-volatile-unmap=0)");
      }
    }
    if (!direct)
      IOLog("NativeRamBlock: Data is volatile this boot (state %u, data-persist=%u): its changes stay in RAM and are gone at the next boot\n",
            native_data_persist_state, mode);
    // generation and present (the store's, as found or made): a boot after a kept one shows the same two numbers if nothing wrote.
    IOLog("NativeRamBlock: Data store state %u (1 blank, 2 resumed, 3 fresh, 4 failed, 7 kept), header %u, first LBA %llu, %llu pages, "
          "direct %d, seed %s, store seed %s, flags %u, generation %llu, present %llu\n",
          native_data_persist_state, native_data_persist_header, native_data_persist_first_lba, native_data_persist_pages, direct,
          ours, theirs, native_data_persist_flags, overlay.generation, overlay.present);
    configureDirect();
    registerDirectSysctls();
    IOLog("NativeRamBlock: Data I/O mode %s depth %u\n",
          admission.parallel ? "concurrent" : direct ? "single-gate" : "volatile",
          admission.parallel ? admission.depth : 1);
    storeTrace("set-up done");
    IOLockUnlock(gate);
  }

  bool available() const { return online && (memory || sparse.pages || isBig) && capacity; }
  bool seedInfo(uint64_t *base,uint64_t *bytes,uint8_t hash[32]) {
    if(!gate || !base || !bytes || !hash)return false;
    IOLockLock(gate);bool ready=available();
    if(ready){*base=(sparse.pages||isBig)?0:reinterpret_cast<uint64_t>(memory);*bytes=capacity*512;memcpy(hash,seedHash,32);}
    IOLockUnlock(gate);return ready;
  }
  bool start(IOService *) override;
  void stop(IOService *) override;
  void free() override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
  void joinPower();
  IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
  UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
  char *getVendorString() override { return const_cast<char *>(product ? pianodisk::kVendor : "Native"); }
  char *getProductString() override { return const_cast<char *>(product ? product : "Owned RAM block storage"); }
  char *getRevisionString() override { return const_cast<char *>("1.0"); }
  char *getAdditionalDeviceInfoString() override { return const_cast<char *>("volatile storage; no persistent trust claim"); }
  IOReturn reportBlockSize(UInt64 *value) override { *value = 512; return kIOReturnSuccess; }
  IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock(UInt64 *value) override { *value = capacity - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState(bool *present, bool *changed) override {
    *present = __atomic_load_n(&online, __ATOMIC_RELAXED); if (changed) *changed = false; return kIOReturnSuccess;
  }
  IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn doSynchronizeCache() override;
  IOReturn doSynchronize(UInt64, UInt64, IOOptionBits options) override { return synchronizeDirect(options); }
  IOReturn getWriteCacheState(bool *value) override { *value = writeBack; return kIOReturnSuccess; }
  IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
  IOReturn doAsyncReadWrite(IOMemoryDescriptor *, UInt64, UInt64, IOStorageAttributes *, IOStorageCompletion *) override;
  IOReturn doUnmap(IOBlockStorageDeviceExtent *, UInt32, IOStorageUnmapOptions) override;
};
OSDefineMetaClassAndStructors(NativeRamBlock, IOBlockStorageDevice)

#include <kern/thread.h>
extern "C" int native_ufs_store_ready(void);   // NativeUfs
// UniXNU-piano (UPSTREAM): publish once IOResources has matched IOBSD
static void publishWhenBSDMatched(void *argument, wait_result_t)
{
  NativeRamBlock *ram = static_cast<NativeRamBlock *>(argument);
  uint32_t trace = 0;   // UniXNU-piano: native-ram-trace=1, the set-up's lines (storeTrace above)
  gStoreTrace = PE_parse_boot_argn("native-ram-trace", &trace, sizeof trace) && trace == 1;
  gStoreTraceStart = mach_absolute_time();
  storeTrace("publish thread: waiting for IOBSD");
  if (OSDictionary *matching = IOService::resourceMatching(kIOBSDKey)) {
    if (IOService *resources = IOService::waitForMatchingService(matching)) resources->release();
    matching->release();
  }
  // UniXNU-piano: the store is part of NativeUfs's root layout: wait for it (60 s at most), open the store, then publish the disk,
  // so APFS never reads Data before its changed pages are attached.
  if (native_ufs_store_mode()) {
    storeTrace("IOBSD matched; waiting for NativeUfs's root layout (data-persist=%u)", native_ufs_store_mode());
    // UniXNU-piano: the event-driven wait on the store's ready callback (the 60 s poll stays as the fallback
    // against a lost wakeup). The wait record is heap-allocated: the engine consumes the callback once it fires
    // (its own exchange), so the record is freed after the fire is observed; if the root layout never completes
    // the record and its lock stay allocated for the engine's stored copy (a valid pointer, never a dangling
    // one -- the store's ready callback refuses a null unregister).
    struct ReadyWait { IOLock *lock; bool done; };
    struct ReadyFire {
      static void fire(void *ctx) {
        auto *w = static_cast<ReadyWait *>(ctx);
        IOLockLock(w->lock);
        w->done = true;
        IOLockWakeup(w->lock, w, false);
        IOLockUnlock(w->lock);
      }
    };
    IOLock *readyLock = IOLockAlloc();
    auto *ready = readyLock ? static_cast<ReadyWait *>(IOMallocZero(sizeof(ReadyWait))) : nullptr;
    if (ready) {
      ready->lock = readyLock;
      // No provider linked: the callback never registers; the poll below still proves readiness.
      if (&native_ufs_store_register_ready_cb)
        native_ufs_store_register_ready_cb(ReadyFire::fire, ready);   // fires at once when the store is already ready
      unsigned waited = 0;
      IOLockLock(readyLock);
      while (!ready->done && waited < 600 && !native_ufs_store_ready()) {
        ++waited;
        AbsoluteTime deadline;
        clock_interval_to_deadline(100, kMillisecondScale, &deadline);
        IOLockSleepDeadline(readyLock, ready, deadline, THREAD_UNINT);
      }
      const bool fired = ready->done;
      IOLockUnlock(readyLock);
      storeTrace("root layout: ready %d after %u ms", native_ufs_store_ready(), waited * 100);
      if (fired) {
        IOFree(ready, sizeof(ReadyWait));
        IOLockFree(readyLock);
      }
    } else {
      unsigned waited = 0;
      for (; waited < 600 && !native_ufs_store_ready(); ++waited) IOSleep(100);
      storeTrace("root layout: ready %d after %u ms", native_ufs_store_ready(), waited * 100);
    }
  } else {
    storeTrace("IOBSD matched; data-persist=0: no store to open");
  }
  ram->attachStore();
  ram->joinPower();   // UniXNU-piano: native-ufs-suspend=1 with the store open read-write (PowerHold.h); else nothing
  storeTrace("registering the disk");
  ram->registerService();
  storeTrace("disk registered");
  ram->release();
}

bool NativeRamBlock::start(IOService *provider)
{
  if (!IOBlockStorageDevice::start(provider)) return false;
  // UniXNU-piano: the RAM window XNU got (DarwinBoot's boot_args PhysicalBase/MemorySize, configs/k27-adt.toml owned_memory_size)
  // in the ADT's DRAM range, once a boot: "grep 'RAM window'" in any console log says which window a run had.
  IOLog("NativeRamBlock: RAM window 0x%lx..0x%lx (%lu MiB) in DRAM 0x%llx..0x%llx; max_mem %llu MiB\n", gPhysBase,
        gPhysBase + gPhysSize, gPhysSize >> 20, gDramBase, gDramBase + gDramSize, (unsigned long long)(max_mem >> 20));
  IORegistryEntry *map = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
  if (!map) return false;
  OSData *packed = OSDynamicCast(OSData, map->getProperty("PackedRAMDisk"));
  OSData *range = OSDynamicCast(OSData, map->getProperty("RAMDisk"));
  if(packed && range){map->release();return false;}
  if(packed)range=packed;
  bool packedInput=packed!=nullptr;
  uint64_t physical = 0, bytes = 0;
  if (range && range->getLength() == 16) {
    memcpy(&physical, range->getBytesNoCopy(), 8);
    memcpy(&bytes, static_cast<const uint8_t *>(range->getBytesNoCopy()) + 8, 8);
  }
  map->release();
  // Boot memory belongs to the loader/kernel; never allocate or free it here.
  if (!bytes || bytes > 0x80000000 || (physical & 4095) || (!packedInput && (bytes & 4095)) ||
      physical < gPhysBase || bytes > gPhysSize || physical - gPhysBase > gPhysSize - bytes) return false;
  memory = reinterpret_cast<uint8_t *>(ml_static_ptovirt(physical));
  if (!memory || !(gate = IOLockAlloc())) return false;
  uint64_t logical=bytes;
  if(packedInput){
    if(!ramPackedLayout(memory,bytes,&logical))return false;
    struct ImportOps {uint8_t *allocate(){return static_cast<uint8_t *>(IOMallocZero(4096));}} ops;
    if(logical>0x80000000ULL){
      uint64_t nonzero=0;
      if(!seedCountNonzero(memory,bytes,&nonzero))return false;
      big.bytes=logical;big.capacity=nonzero;
      big.index=static_cast<uint64_t *>(IOMallocZero((nonzero?nonzero:1)*sizeof(uint64_t)));
      big.page=static_cast<uint8_t **>(IOMallocZero((nonzero?nonzero:1)*sizeof(uint8_t *)));
      if(!big.index||!big.page||!seedImportSparse(big,memory,bytes,ops))return false;
      isBig=true;sparse.bytes=logical;
    }else{
      sparse.bytes=logical;
      sparse.pages=static_cast<uint8_t **>(IOMallocZero((logical/4096)*sizeof(uint8_t *)));
      if(!ramSparseImport(sparse,memory,bytes,ops))return false;
    }
  }
  capacity = logical / 512;
  SHA256_CTX context;
  SHA256_Init(&context);
  if(isBig){
    seedIdentity(big,context,[](SHA256_CTX &c){SHA256_Init(&c);},[](SHA256_CTX &c,const void *p,size_t n){SHA256_Update(&c,p,n);},
                 [](SHA256_CTX &c,uint8_t *out){SHA256_Final(out,&c);},seedHash);
    memory=nullptr;
  }else{
  if(sparse.pages){
    static const uint8_t zero[4096]={};
    for(uint64_t i=0;i<logical/4096;++i)SHA256_Update(&context,sparse.pages[i]?sparse.pages[i]:zero,4096);
    memory=nullptr;
  }else SHA256_Update(&context, memory, bytes);
  SHA256_Final(seedHash, &context);
  }
  memcpy(native_ram_block_seed_sha256,seedHash,32);
  native_ram_block_bytes = logical;
  native_ram_block_sparse=(sparse.pages||isBig)?1:0;
  native_ram_block_resident_bytes=isBig?big.resident:sparse.pages?sparse.resident:logical;
  __atomic_store_n(&online, true, __ATOMIC_RELAXED);
  native_ram_block_ready = 1;
  {   // UniXNU-piano: internal, solid state, Xiaomi's (PianoDiskIdentity.h); before the publish thread registers the disk
    const char *name = (&native_ufs_store_mode && native_ufs_store_mode()) ? "UFS 4.0 Data" : "RAM Data";
    if (pianodisk::publish(this, name, "1.0")) product = name;
  }
  retain();
  thread_t thread;
  if (kernel_thread_start(publishWhenBSDMatched, this, &thread) != KERN_SUCCESS) {
    release();
    return false;
  }
  thread_deallocate(thread);
  return true;
}

// Store setup precedes publication. Reuse the setup stage in slot zero; even cap one
// can exercise the concurrent path. A failed lock allocation leaves the original path in use.
void NativeRamBlock::configureDirect()
{
  if (!direct) return;
  uint32_t requested = 0, cache = 0;
  PE_parse_boot_argn("data-store-concurrent", &requested, sizeof requested);
  PE_parse_boot_argn("data-store-write-back", &cache, sizeof cache);
  const bool arm = requested == 1 || requested == 2;
  if (!arm && cache != 1) return;
  auto *lock = IOLockAlloc();
  if (!lock) return;
  stages[0] = stage;
  unsigned count = 1;
  for (; arm && count < DirectAdmission::kDepth; ++count) {
    stages[count] = static_cast<uint8_t *>(IOMallocZero(kStagePages * persist::kBlock));
    if (!stages[count]) break;
  }
  // Arm the live switch without parallel I/O during the initial mount and serial control.
  const bool startParallel = requested == 1;
  admission.configure(count, startParallel);
  concurrentArmed = arm;
  writeBack = cache == 1;
  if (writeBack) setProperty(kIOBlockStorageDeviceWriteCacheStateKey, kOSBooleanTrue);
  // Publish 8 MiB read/write max-IO limits aligned with reportBlockSize() == 512 (16384 blocks).
  constexpr uint64_t kDirectMaxIoBytes = 8ULL << 20;
  constexpr uint64_t kMediaBlockSize = 512ULL;
  setProperty(kIOMaximumByteCountReadKey, kDirectMaxIoBytes, 64);
  setProperty(kIOMaximumBlockCountReadKey, kDirectMaxIoBytes / kMediaBlockSize, 64);
  setProperty(kIOMaximumByteCountWriteKey, kDirectMaxIoBytes, 64);
  setProperty(kIOMaximumBlockCountWriteKey, kDirectMaxIoBytes / kMediaBlockSize, 64);
  if (directFailed) writeState.fail();  // a prepublication flatten may have failed
  __atomic_store_n(&commitGate, lock, __ATOMIC_RELEASE);
  // The concurrent engine (the store's zero-copy fast path + its staging fallback): the deferred dirty bitmap
  // and its lock, the async wait lock, the 5-stage pool (1 MiB chunks, physically contiguous when the heap gives
  // them, the set-up's own buffer as the last resort), the 31 async request slots and the 36 range slots, the
  // deferred finish thread and the cross-kext S2R power callbacks. Any failure leaves the engine off and the
  // paths above exactly as they were.
  if (direct && overlay.active && !overlay.readOnly) {
    overlayDirtyBits = static_cast<uint8_t *>(IOMallocZero(persist::dirtyBitmapBytes(overlay.pages)));
    if (overlayDirtyBits) overlay.setDirtyBitmap(overlayDirtyBits);
    bitmapLock = IOLockAlloc();
    asyncWaitLock = IOLockAlloc();
    const uint64_t stageBytes = uint64_t(kDirectStageMaxPages) * persist::kBlock;
    for (unsigned i = 0; i < kDirectStages; ++i) {
      DirectStage &st = directStages[i];
      st.desc = IOBufferMemoryDescriptor::inTaskWithOptions(
          kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
              static_cast<IOOptionBits>(kIOMemoryMapperNone),
          stageBytes, 4096);
      st.buf = st.desc ? static_cast<uint8_t *>(st.desc->getBytesNoCopy()) : nullptr;
      if (st.buf) st.pages = kDirectStageMaxPages;
      else {
        st.buf = static_cast<uint8_t *>(IOMallocAligned(stageBytes, 4096));
        if (st.buf) st.pages = kDirectStageMaxPages;
      }
      if (st.buf) ++directStageCount;
    }
    if (!directStageCount && stage) {
      directStages[0].buf = stage;   // the set-up's own buffer (kStagePages pages) keeps the pool usable
      directStages[0].pages = kStagePages;
      ++directStageCount;
    }
    if (directStageCount && bitmapLock && asyncWaitLock && overlayDirtyBits) {
      directStageFree = (1U << directStageCount) - 1U;
      directAsyncFree = (1U << kDirectAsyncReqs) - 1U;
      thread_t deferred = nullptr;
      retain();
      if (kernel_thread_start(deferredWorkThread, this, &deferred) == KERN_SUCCESS) {
        thread_deallocate(deferred);
        directConcurrentReady = true;
        if (&native_ufs_store_register_power_cb)
          native_ufs_store_register_power_cb(onUfsPowerSuspend, onUfsPowerResume, this);
        IOLog("NativeRamBlock: Data concurrent engine armed: %u async slots, %u staging stages, %u range slots, S2R power hooks registered\n",
              kDirectAsyncReqs, directStageCount, kMaxActiveRanges);
      } else {
        release();
      }
    }
  }
  if (arm && !startParallel) IOLog("NativeRamBlock: Data concurrency armed at depth %u; starting in single-gate mode\n", count);
  if (writeBack) IOLog("NativeRamBlock: Data write-back enabled for already-present pages\n");
  uint32_t queue = 0;
  if (PE_parse_boot_argn("data-store-queue", &queue, sizeof queue) && queue == 1) configureAsync();
}

// Called with the gate before publication. Bound writers to the ordinary UFS
// slots minus one, when possible, and give reads their own workers and stages.
void NativeRamBlock::configureAsync()
{
  if (!concurrentArmed || admission.depth < 2) {
    IOLog("NativeRamBlock: Data queue requires armed concurrency and at least two stages\n");
    return;
  }
  void *storage = IOMalloc(sizeof(AsyncQueue));
  if (!storage) {
    IOLog("NativeRamBlock: Data queue record allocation failed\n");
    return;
  }
  async = new (storage) AsyncQueue;
  async->initialize();
  auto launch = [&](void (*entry)(void *, wait_result_t)) {
    thread_t thread;
    retain();
    if (kernel_thread_start(entry, this, &thread) != KERN_SUCCESS) {
      release();
      return false;
    }
    thread_deallocate(thread);
    return true;
  };
  const unsigned slots = native_ufs_store_data_slots();
  const unsigned maxReaders = IOMin(slots, (admission.depth + 1) / 2);
  unsigned readers = 0, writers = 0;
  if (launch(completionWorker)) {
    while (readers < maxReaders && launch(readWorker)) ++readers;
    if (readers) {
      const unsigned maxWriters = IOMin(admission.depth - readers, slots > 1 ? slots - 1 : 1);
      while (writers < maxWriters && launch(writeWorker)) ++writers;
    }
  }
  if (!readers || !writers) {
    asyncEnding = true;
    DirectEnv{*this}.wake();
    IOLog("NativeRamBlock: Data queue worker startup failed\n");
    return;
  }
  asyncStages[0] = (1U << readers) - 1;
  asyncStages[1] = ((1U << writers) - 1) << readers;
  asyncEnabled = true;
  IOLog("NativeRamBlock: Data queue armed: %u read workers, %u write workers, %u UFS data slots\n", readers, writers, slots);
}

IOReturn NativeRamBlock::submitAsync(DirectEnv &env, IOMemoryDescriptor *buffer, uint64_t offset, uint64_t length, bool force,
                                    const IOStorageCompletion &completion)
{
  const bool write = buffer->getDirection() == kIODirectionOut;
  auto *record = async->reserve(write);
  if (!record) {
    ++queueFull;
    return kIOReturnNoResources;
  }
  retain();
  buffer->retain();
  static_cast<DirectAdmission::Request &>(*record) = DirectAdmission::Request(offset, length, write, writeBack && write && force);
  record->buffer = buffer;
  record->completion = completion;
  record->offset = offset;
  record->length = length;
  record->accepted = mach_absolute_time();
  ++queueAccepted;
  admission.accept(env, *record);
  return kIOReturnSuccess;
}

void NativeRamBlock::readWorker(void *context, wait_result_t) { static_cast<NativeRamBlock *>(context)->runAsync(false); }
void NativeRamBlock::writeWorker(void *context, wait_result_t) { static_cast<NativeRamBlock *>(context)->runAsync(true); }

void NativeRamBlock::runAsync(bool write)
{
  DirectEnv env{*this};
  env.lock();
  while (!asyncEnding) {
    DirectAdmission::Request *range;
    const int slot = admission.dispatch(env, write, asyncStages[write], range);
    if (!range) { env.wait(); continue; }
    auto &record = *static_cast<AsyncQueue::Record *>(range);
    record.started = mach_absolute_time();
    const auto result = executeDirect(env, record, slot, record.buffer, record.offset, record.length);
    record.finished = mach_absolute_time();
    record.actual = result.actual;
    record.status = result.status;
    ++queueFinished;
    queueWaitTicks += record.started - record.accepted;
    queueIOTicks += record.finished - record.started;
    async->complete(record);
    env.wake();
  }
  env.unlock();
  release();
}

void NativeRamBlock::completionWorker(void *context, wait_result_t)
{
  auto &disk = *static_cast<NativeRamBlock *>(context);
  DirectEnv env{disk};
  env.lock();
  for (;;) {
    auto *record = disk.async->nextCompletion();
    if (!record) {
      if (disk.asyncEnding) break;
      env.wait();
      continue;
    }
    disk.queueCompletionTicks += mach_absolute_time() - record->finished;
    ++disk.queueCallbacks;
    env.unlock();
    // Workers can still drain I/O if a completion reenters submission, sync or stop.
    record->completion.action(record->completion.target, record->completion.parameter, record->status, record->actual);
    record->buffer->release();
    disk.release();  // the request's reference; the worker still owns its own
    env.lock();
    disk.async->reclaim(*record);
  }
  env.unlock();
  disk.release();
}

int NativeRamBlock::directModeSysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
  auto &disk = *static_cast<NativeRamBlock *>(arg);
  DirectEnv env{disk};
  env.lock();
  int value = disk.admission.parallel;
  env.unlock();
  int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (value != 0 && value != 1) return EINVAL;

  env.lock();
  if (!disk.concurrentArmed) error = ENOTSUP;
  else if (!disk.admission.beginFence(env)) error = ENXIO;
  else {
    const bool degraded = __atomic_load_n(&native_data_persist_state, __ATOMIC_RELAXED) == 5;
    if (disk.writeState.failed() || !disk.admission.modeChangeAllowed(value != 0, degraded)) error = EIO;
    else if (disk.admission.parallel != (value != 0)) {
      // The engine's drain + flush before the switch: the barrier quiesces the engine and the store's cache and
      // dirty bitmap blocks are confirmed durable before the mode changes. The barrier is released either way --
      // a failed switch must not strand the waiters on a closed barrier.
      const bool engine = disk.directConcurrentReady;
      const bool drained = engine && disk.drainEngineBarrier();
      bool ok = !engine || drained;
      if (ok && engine && !disk.flushDirectStore()) ok = false;
      if (ok && disk.writeBack && disk.writeState.dirty() && !disk.flushWriteBack()) ok = false;
      if (ok) {
        __atomic_store_n(&disk.admission.parallel, value != 0, __ATOMIC_RELEASE);
        disk.admission.peak = 0;
        disk.admission.waits = 0;
        __atomic_store_n(&disk.bitmapPublications, 0, __ATOMIC_RELAXED);
      } else {
        error = EIO;
      }
      if (drained) {
        disk.directBarrier.leave();
        IOLockWakeup(disk.gate, &disk.directBarrier, false);
        IOLockWakeup(disk.gate, &disk.activeRanges, false);
      }
    }
    disk.admission.endFence(env);
  }
  env.unlock();
  return error;
}

int NativeRamBlock::directStatsSysctl(struct sysctl_oid *, void *arg, int, struct sysctl_req *req)
{
  auto &disk = *static_cast<NativeRamBlock *>(arg);
  DirectEnv env{disk};
  env.lock();
  const bool direct = disk.direct, parallel = disk.admission.parallel;
  const uint64_t generation = disk.overlay.generation, boundLba = disk.overlay.boundLba;
  const uint32_t flags = disk.overlay.flags;
  unsigned depth = parallel ? disk.admission.depth : 1;
  unsigned peak = disk.admission.peak;
  // The engine's own depth (the 31 async slots) and peak while it is armed and serving.
  if (disk.directConcurrentReady && parallel) {
    depth = kDirectAsyncReqs;
    peak = disk.directPeak;
  }
  const uint64_t waits = disk.admission.waits;
  const uint64_t pubs = __atomic_load_n(&disk.bitmapPublications, __ATOMIC_RELAXED);
  const bool queued = parallel && disk.asyncEnabled;
  const unsigned readers = __builtin_popcount(disk.asyncStages[0]), writers = __builtin_popcount(disk.asyncStages[1]);
  const unsigned pending = disk.admission.queued;
  const uint64_t accepted = disk.queueAccepted, full = disk.queueFull, queueTicks = disk.queueWaitTicks,
                 finished = disk.queueFinished, callbacks = disk.queueCallbacks, ioTicks = disk.queueIOTicks,
                 callbackTicks = disk.queueCompletionTicks;
  const unsigned dActive = disk.directActive, dFbQueued = disk.directFallbackQueued;
  const unsigned bAct = disk.directBarrier.active ? 1u : 0u;
  const unsigned bWait = disk.directBarrier.waiting ? 1u : 0u;
  const unsigned bInflight = disk.directBarrier.inFlight;
  const uint32_t asyncFree = disk.directAsyncFree, stageFree = disk.directStageFree,
                 stageQ = disk.directStageQuarantined;
  const unsigned deferred = disk.deferredCount;
  const unsigned dirtyBm = disk.overlay.hasDirtyBitmap() ? 1u : 0u;
  env.unlock();
  uint32_t ufsSlots = 0, ufsPeak = 0;
  uint64_t ufsWaits = 0;
  if (direct) native_ufs_slot_stats(&ufsSlots, &ufsPeak, &ufsWaits);
  // Read-only qualification evidence from the effective kernel arguments, including the ADT tail.
  char selector[16] = {}, part[32] = {}, root[32] = {}, resetTo[16] = {};
  uint32_t qual = 0, resetAfter = 0;
  PE_parse_boot_arg_str("piano-boot-args", selector, sizeof selector);
  PE_parse_boot_arg_str("data-store-part", part, sizeof part);
  PE_parse_boot_arg_str("native-ufs-root-part", root, sizeof root);
  PE_parse_boot_arg_str("piano-reset-to", resetTo, sizeof resetTo);
  PE_parse_boot_argn("piano-durability", &qual, sizeof qual);
  PE_parse_boot_argn("piano-reset-after", &resetAfter, sizeof resetAfter);
  const bool scratch = !strcmp(part, "linux_rootfs") && !strcmp(root, "linux_rootfs") &&
                       boundLba && bindRequested() == boundLba &&
                       !replaceRequested() && !discardRequested() && !flattenRequested();
  const unsigned state = __atomic_load_n(&native_data_persist_state, __ATOMIC_RELAXED);
  const uint64_t readTicks = __atomic_load_n(&native_ufs_store_rd_ticks, __ATOMIC_RELAXED);
  const uint64_t syncTicks = __atomic_load_n(&native_ufs_store_sync_ticks, __ATOMIC_RELAXED);
  auto us = [](uint64_t ticks) { uint64_t ns = 0; absolutetime_to_nanoseconds(ticks, &ns); return ns / 1000; };
  char line[2048];
  snprintf(line, sizeof(line), "mode=%s depth=%u inflight_max=%u waits=%llu bitmap_publications=%llu "
           "write_back=%u dirty=%u fua=%llu cached=%llu fua_ticks=%llu cached_ticks=%llu flushes=%llu barriers=%llu forced=%llu "
           "queue=%u readers=%u writers=%u pending=%u accepted=%llu full=%llu finished=%llu callbacks=%llu "
           "queue_ticks=%llu worker_ticks=%llu callback_ticks=%llu "
           "direct_active=%u fb_queued=%u bar_act=%u bar_wait=%u bar_inflight=%u "
           "async_free=0x%x stage_free=0x%x stage_q=0x%x deferred=%u dirty_bm=%u "
           "ufs_slots=%u ufs_peak=%u ufs_waits=%llu "
           "store_rd_ticks=%llu store_sync_ticks=%llu "
           "ram=%u qual=%u scratch=%u persist=%u state=%u lba=%llu pages=%llu bound=%llu generation=%llu flags=%u "
           "seed=%08x store_seed=%08x errors=%llu reset_after=%u reset_fastboot=%u "
           "store_rd=%llu/%lluus store_wr=%llu/%lluus store_sync=%llu/%lluus store_max=%lluus store_state=%u",
           parallel ? "concurrent" : direct ? "single-gate" : "volatile", depth, peak, waits, pubs,
           disk.writeBack, disk.writeState.dirty(), __atomic_load_n(&disk.fuaWrites, __ATOMIC_RELAXED),
           __atomic_load_n(&disk.cachedWrites, __ATOMIC_RELAXED), __atomic_load_n(&disk.fuaTicks, __ATOMIC_RELAXED),
           __atomic_load_n(&disk.cachedTicks, __ATOMIC_RELAXED), __atomic_load_n(&disk.flushes, __ATOMIC_RELAXED),
           __atomic_load_n(&disk.barriers, __ATOMIC_RELAXED), __atomic_load_n(&disk.forcedWrites, __ATOMIC_RELAXED),
           queued, readers, writers, pending, accepted, full, finished, callbacks, queueTicks, ioTicks, callbackTicks,
           dActive, dFbQueued, bAct, bWait, bInflight, asyncFree, stageFree, stageQ, deferred, dirtyBm,
           ufsSlots, ufsPeak, ufsWaits, readTicks, syncTicks,
           !strcmp(selector, "ram"), qual == 1, scratch, &native_ufs_store_mode ? native_ufs_store_mode() : 0,
           state, native_data_persist_first_lba,
           native_data_persist_pages, boundLba, generation, flags, persist::seedTag(disk.seedHash),
           native_data_persist_store_tag, __atomic_load_n(&native_data_persist_errors, __ATOMIC_RELAXED),
           resetAfter, !strcmp(resetTo, "bootloader"),
           __atomic_load_n(&native_ufs_store_rd_ops, __ATOMIC_RELAXED), us(readTicks),
           __atomic_load_n(&native_ufs_store_wr_ops, __ATOMIC_RELAXED),
           us(__atomic_load_n(&native_ufs_store_wr_ticks, __ATOMIC_RELAXED)),
           __atomic_load_n(&native_ufs_store_sync_ops, __ATOMIC_RELAXED), us(syncTicks),
           us(__atomic_load_n(&native_ufs_store_max_ticks, __ATOMIC_RELAXED)), state);
  return SYSCTL_OUT(req, line, strlen(line) + 1);
}

void NativeRamBlock::registerDirectSysctls()
{
  // Assign the handler and parent at run time for arm64e pointer authentication.
  auto install = [this](struct sysctl_oid &oid, const char *name, int kind, const char *fmt, const char *desc,
                        int (*handler)(struct sysctl_oid *, void *, int, struct sysctl_req *)) {
    oid.oid_parent = &sysctl__machdep_children;
    oid.oid_number = OID_AUTO;
    oid.oid_kind = kind | CTLFLAG_OID2 | CTLFLAG_LOCKED;
    oid.oid_arg1 = this;
    oid.oid_name = name;
    oid.oid_handler = handler;
    oid.oid_fmt = fmt;
    oid.oid_descr = desc;
    oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&oid);
  };
  if (commitGate)
    install(modeOid, "piano_data_concurrent", CTLTYPE_INT | CTLFLAG_RW, "I", "Direct Data mode (boot opt-in required)",
            directModeSysctl);
  install(statsOid, "piano_data_io", CTLTYPE_STRING | CTLFLAG_RD, "A", "Direct Data I/O mode and counters",
          directStatsSysctl);
  sysctlsRegistered = true;
}

IOReturn NativeRamBlock::doSynchronizeCache()
{
  return synchronizeDirect(0);
}

bool NativeRamBlock::flushWriteBack()
{
  if (writeState.failed()) return false;
  // The engine's store flush carries the deferred dirty bitmap through the same four-step order (cache sync,
  // dirty bitmap blocks, cached mark cleared); the path below only syncs the cache.
  if (directConcurrentReady) return flushDirectStore(/*forceSync=*/true);
  struct Store {
    bool sync() { return native_ufs_store_sync(); }
  } store;
  __atomic_fetch_add(&flushes, 1, __ATOMIC_RELAXED);
  if (writeState.flush(store)) {
    __atomic_fetch_add(&native_data_persist_syncs, 1, __ATOMIC_RELAXED);
    return true;
  }
  __atomic_store_n(&native_data_persist_state, 5, __ATOMIC_RELAXED);
  __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
  IOLog("NativeRamBlock: Data write-back cache sync failed\n");
  return false;
}

IOReturn NativeRamBlock::synchronizeDirect(IOOptionBits options)
{
  if (!gate) return kIOReturnNotReady;
  DirectEnv env{*this};
  env.lock();
  // With a single gate, taking it drains the writer in progress. Its FUA
  // writes are already durable, so an extra device flush is unnecessary.
  if (!commitGate) {
    const IOReturn status = !online ? kIOReturnNotReady : directFailed ? kIOReturnIOError : kIOReturnSuccess;
    env.unlock();
    return status;
  }
  if (directConcurrentReady) {
    // The engine's quiescence: the barrier's ticket drains the in-flight requests (a queued fallback that
    // predates the barrier is waited for too; a suspend hold blocks the drain until the resume leaves it),
    // then the store's flush -- cache sync plus the deferred dirty bitmap -- runs outside the gate. The
    // barrier is released either way: a failed flush must not strand the waiters on a closed barrier.
    if (!online) { env.unlock(); return kIOReturnNotReady; }
    if (options & kIOStorageSynchronizeOptionBarrier) __atomic_fetch_add(&barriers, 1, __ATOMIC_RELAXED);
    const bool drained = drainEngineBarrier();
    if (!drained) { env.unlock(); return kIOReturnNotReady; }
    const bool alreadyHeld = powerBarrierHeld || admission.held;
    bool ok;
    if (!alreadyHeld) {
      env.unlock();
      ok = !writeState.failed() && flushDirectStore(/*forceSync=*/true);
      env.lock();
    } else {
      ok = !writeState.failed();   // a suspend hold owns the flush: the barrier stays closed across the sleep
    }
    directBarrier.leave();
    IOLockWakeup(gate, &directBarrier, false);
    IOLockWakeup(gate, &activeRanges, false);
    env.unlock();
    return ok ? kIOReturnSuccess : kIOReturnIOError;
  }
  if (!admission.beginFence(env)) { env.unlock(); return kIOReturnNotReady; }
  if (options & kIOStorageSynchronizeOptionBarrier) __atomic_fetch_add(&barriers, 1, __ATOMIC_RELAXED);
  const bool ok = !writeState.failed() && (!writeBack || admission.held || flushWriteBack());
  admission.endFence(env);
  env.unlock();
  return ok ? kIOReturnSuccess : kIOReturnIOError;
}

// Entered with gate held. Both completion and release run without driver locks.
IOReturn NativeRamBlock::serveExperiment(IOMemoryDescriptor *buffer, uint64_t offset, uint64_t bytes, bool force,
                                      IOStorageCompletion *completion)
{
  DirectEnv env{*this};
  retain();
  buffer->retain();
  const bool write = buffer->getDirection() == kIODirectionOut;
  DirectAdmission::Request request(offset, bytes, write, writeBack && write && force);
  const int slot = admission.take(env, request);
  if (slot == DirectAdmission::kOffline) {
    env.unlock();
    buffer->release();
    release();
    return kIOReturnNotReady;
  }
  const auto result = executeDirect(env, request, slot, buffer, offset, bytes);
  env.unlock();
  completion->action(completion->target, completion->parameter, result.status, result.actual);
  buffer->release();
  release();
  return kIOReturnSuccess;
}

// Enter and leave with the gate. A parallel request owns its range and stage
// while the gate is released for I/O, and gives both back before completion.
NativeRamBlock::DirectResult NativeRamBlock::executeDirect(DirectEnv &env, DirectAdmission::Request &request,
                                                           int slot, IOMemoryDescriptor *buffer,
                                                           uint64_t offset, uint64_t bytes)
{
  const bool serial = slot == DirectAdmission::kSerial, write = request.write;
  if (slot >= 0) env.unlock();

  struct BufferOps {
    IOMemoryDescriptor *buffer;
    uint64_t read(uint64_t at, void *p, uint64_t n) { return buffer->readBytes(at, p, n); }
    uint64_t copy(uint64_t at, const void *p, uint64_t n) { return buffer->writeBytes(at, p, n); }
  } bops{buffer};
  struct TrackedStore {
    NativeRamBlock &disk;
    bool writeRequest, serial, liveDMA = false, liveBitmap = false;
    bool read(uint64_t block, uint32_t n, void *dst) {
      __atomic_fetch_add(&native_data_persist_loaded, n, __ATOMIC_RELAXED);
      const bool preferred = disk.asyncEnabled && !serial && !writeRequest;
      const bool ok = preferred ? native_ufs_store_read_queued(block, n, dst, &liveDMA)
                                : native_ufs_store_read_tracked(block, n, dst, &liveDMA);
      if (!ok && (writeRequest || disk.writeBack)) disk.writeState.fail();
      return ok;
    }
    bool write(uint64_t block, uint32_t n, const void *src) {
      if (disk.writeState.failed()) return false;
      const uint64_t start = mach_absolute_time();
      const bool ok = native_ufs_store_write_tracked(block, n, src, &liveDMA);
      __atomic_fetch_add(&disk.fuaWrites, 1, __ATOMIC_RELAXED);
      __atomic_fetch_add(&disk.fuaTicks, mach_absolute_time() - start, __ATOMIC_RELAXED);
      if (!ok) disk.writeState.fail();
      if (serial && block <= persist::bitmapBlocks(disk.overlay.pages)) {
        liveBitmap = liveDMA;
        if (ok) __atomic_fetch_add(&disk.bitmapPublications, 1, __ATOMIC_RELAXED);
      }
      return ok;
    }
    bool writeCached(uint64_t block, uint32_t n, const void *src) {
      if (disk.writeState.failed()) return false;
      disk.writeState.markCached();
      const uint64_t start = mach_absolute_time();
      const bool ok = native_ufs_store_write_cached_tracked(block, n, src, &liveDMA);
      __atomic_fetch_add(&disk.cachedWrites, 1, __ATOMIC_RELAXED);
      __atomic_fetch_add(&disk.cachedTicks, mach_absolute_time() - start, __ATOMIC_RELAXED);
      if (!ok) disk.writeState.fail();
      return ok;
    }
    void published(uint64_t present) {
      __atomic_store_n(&native_data_persist_present, present, __ATOMIC_RELAXED);
      __atomic_fetch_add(&disk.bitmapPublications, 1, __ATOMIC_RELAXED);
    }
  } store{*this, write, serial};

  uint64_t actual = 0;
  bool storeError = false, cachedWrite = false;
  if (request.exclusive) {
    __atomic_fetch_add(&forcedWrites, 1, __ATOMIC_RELAXED);
    if (slot != DirectAdmission::kNoStage && writeState.dirty()) flushWriteBack();
  }
  if (slot != DirectAdmission::kNoStage && (!write || !writeState.failed()) &&
      (!serial || !(admission.quarantined & 1))) {
    uint8_t *scratch = serial ? stage : stages[slot];
    CachedOverwrite<TrackedStore> cached{overlay, store};
    cachedWrite = writeBack && cached.eligible(request);
    auto serve = [&](const auto &seed) {
      if (cachedWrite)
        return directDiskIOWithPolicy(seed, overlay, store, scratch, kStagePages, write, offset, bytes, bops, &storeError, cached);
      if (serial)
        return directDiskIO(seed, overlay, store, scratch, kStagePages, write, offset, bytes, bops, &storeError);
      ConcurrentDirect<DirectEnv, TrackedStore> path{overlay, commits, env, store, scratch};
      return directDiskIOWithPolicy(seed, overlay, store, scratch, kStagePages, write, offset, bytes, bops, &storeError, path);
    };
    actual = isBig ? serve(big) : serve(sparse);
  }
  if (writeBack && write && actual != bytes) {
    writeState.fail();
    storeError = true;
  }
  if (storeError) {
    __atomic_store_n(&native_data_persist_state, 5, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
  }
  if (write && actual) directWriteAccounting(actual, cachedWrite);
  __atomic_fetch_add(write ? &native_ram_block_writes : &native_ram_block_reads, 1, __ATOMIC_RELAXED);
  const IOReturn status = actual == bytes ? kIOReturnSuccess : kIOReturnIOError;
  if (status) __atomic_fetch_add(&native_ram_block_failures, 1, __ATOMIC_RELAXED);

  if (serial) {
    admission.peak = 1;
    if (store.liveDMA && !store.liveBitmap) admission.quarantined |= 1;
    if (store.liveBitmap) keepLegacyBitmap = true;
    if (write && actual) __atomic_store_n(&native_data_persist_present, overlay.present, __ATOMIC_RELAXED);
  } else if (slot >= 0) {
    env.lock();
    admission.give(env, slot, store.liveDMA);
  }
  return {status, actual};
}

// ---- The concurrent engine (the store's zero-copy fast path + its staging fallback) -------------------------------
// The fast path (tryDirectAsync): a 4 KiB-aligned, whole-page request over the store's window goes straight to the
// store's batch physical-page submit -- the request's own pages DMA, no staging, no copy. Everything else (unaligned,
// seed holes, range conflicts, a closed barrier, a held pool, the coherent-DMA fallback) takes serveDirectFallback:
// the staging pool's chunks through the store's async singles, queued on the barrier's ticket so a sync or a suspend
// drains it first. The barrier's drain (drainEngineBarrier) is shared by the sync, the suspend and the mode switch;
// every drain is paired with a release (leave + wake) so no waiter is stranded on a closed barrier.

// Called with the gate held: a range conflict against the occupied range slots -- read/write overlap serialised,
// writes exclusive against anything in flight, an exclusive (forced) request against everything.
bool NativeRamBlock::hasRangeConflictLocked(bool write, bool exclusive, uint64_t first, uint64_t last) const
{
  for (unsigned i = 0; i < kMaxActiveRanges; ++i) {
    const DirectRangeSlot &slot = activeRanges[i];
    if (!slot.occupied) continue;
    if (exclusive || slot.exclusive) return true;
    if ((write || slot.write) && first <= slot.last && slot.first <= last) return true;
  }
  return false;
}

// Called with the gate held: a conflict against the waiters queued ahead of self -- the same predicate as the
// occupied ranges (exclusive against anything, a write against anything that writes or is exclusive), so a
// full wakeup never lets a later same-page write overtake an earlier one (WAW) or a later read overtake a
// waiting write (RAW, and a starving writer).
bool NativeRamBlock::hasOlderWaiterConflictLocked(const DirectWaiter *self) const
{
  for (const DirectWaiter *older = directWaitHead; older && older != self; older = older->next) {
    if (self->exclusive || older->exclusive ||
        ((self->write || older->write) && self->first <= older->last && older->first <= self->last)) return true;
  }
  return false;
}

// Marks the pages present in the in-memory bitmap and records the affected bitmap blocks as dirty (the deferred
// write-back: no medium bitmap write here -- syncDeferred persists them at flush/suspend/shutdown).
bool NativeRamBlock::directMarkPresent(uint64_t firstPage, uint64_t count)
{
  if (!bitmapLock) return false;
  IOLockLock(bitmapLock);
  const bool ok = overlay.markRangeDirty(firstPage, count);
  if (ok) __atomic_store_n(&native_data_persist_present, overlay.present, __ATOMIC_RELAXED);
  IOLockUnlock(bitmapLock);
  return ok;
}

// The store's flush: SYNCHRONIZE CACHE first (every cached volatile write on the medium before any bitmap block),
// then every dirty bitmap block as an FUA write, then the cached mark cleared. A failure latches the write state,
// degrades the store and vetoes a pending suspend.
bool NativeRamBlock::flushDirectStore(bool forceSync)
{
  if (!bitmapLock) {
    if (writeState.failed()) return false;
    if (!writeState.dirty() && !overlay.hasDirtyBitmap()) {
      if (!forceSync) return true;
      if (native_ufs_store_sync() != 0) {
        __atomic_fetch_add(&flushes, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&native_data_persist_syncs, 1, __ATOMIC_RELAXED);
        return true;
      }
      writeState.fail();
      directFailed = true;
      __atomic_store_n(&native_data_persist_state, 5, __ATOMIC_RELAXED);
      __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
      if (&native_ufs_power_veto) native_ufs_power_veto("NativeRamBlock: Data store sync failed");
      return false;
    }
    struct Sops {
      bool sync() { return native_ufs_store_sync() != 0; }
      bool write(uint64_t b, uint32_t n, const void *s) { return native_ufs_store_write(b, n, s) != 0; }
    } sops;
    return overlay.syncDeferred(sops);
  }
  IOLockLock(bitmapLock);
  if (writeState.failed()) { IOLockUnlock(bitmapLock); return false; }
  if (!writeState.dirty() && !overlay.hasDirtyBitmap()) {
    IOLockUnlock(bitmapLock);
    if (!forceSync) return true;
    if (native_ufs_store_sync() != 0) {
      __atomic_fetch_add(&flushes, 1, __ATOMIC_RELAXED);
      __atomic_fetch_add(&native_data_persist_syncs, 1, __ATOMIC_RELAXED);
      return true;
    }
    writeState.fail();
    directFailed = true;
    __atomic_store_n(&native_data_persist_state, 5, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
    if (&native_ufs_power_veto) native_ufs_power_veto("NativeRamBlock: Data store sync failed");
    return false;
  }
  struct Sops {
    bool sync() { return native_ufs_store_sync() != 0; }
    bool write(uint64_t b, uint32_t n, const void *s) { return native_ufs_store_write(b, n, s) != 0; }
  } sops;
  const bool ok = overlay.syncDeferred(sops);
  if (ok) {
    writeState.clearCached();
    __atomic_fetch_add(&flushes, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_data_persist_syncs, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&bitmapPublications, 1, __ATOMIC_RELAXED);
  } else {
    writeState.fail();
    __atomic_store_n(&native_data_persist_state, 5, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
    if (&native_ufs_power_veto) native_ufs_power_veto("NativeRamBlock: the Data store's flush failed");
  }
  IOLockUnlock(bitmapLock);
  return ok;
}

// Called with the gate held: quiesce the concurrent engine on the barrier's ticket (a queued fallback request that
// predates the barrier is waited for too). True once the barrier owns exclusive quiescence; false when the disk
// went offline mid-drain (the caller then must not leave a barrier it never entered).
bool NativeRamBlock::drainEngineBarrier()
{
  if (!online) return false;
  const uint64_t ticket = directBarrier.takeTicket();
  for (;;) {
    const bool hasQueued = directWaitHead != nullptr;
    if (!online) return false;
    if (directBarrier.tryEnter(ticket, hasQueued, hasQueued ? directWaitHead->reqSeq : 0)) return true;
    // A 100 ms backstop covers state changes from paths that do not know this event; the explicit wakes on the
    // release paths make the common cases prompt.
    AbsoluteTime deadline;
    clock_interval_to_deadline(100, kMillisecondScale, &deadline);
    IOLockSleepDeadline(gate, &directBarrier, deadline, THREAD_UNINT);
  }
}

void NativeRamBlock::onDirectAsyncSubDone(void *ctx, int ok, bool live)
{
  auto *req = static_cast<DirectAsyncReq *>(ctx);
  if (req->batch.onSubDone(ok, live)) req->disk->finishDirectAsync(req);
}

// The batch's finish: the bookkeeping (range slot, async slot, barrier, active count) is freed under the gate, the
// completion and the references run outside it. A live subcommand (the device may still own the pages) latches the
// failure and keeps the buffer wired and prepared -- never completed or released back to the pool -- while still
// reporting an I/O error once, so the caller never waits on a completion that never comes (the store's fault
// circuit breaker has lowered live where it could). A failed write latches the write state and stops further
// writes; a completed write marks its pages present (the in-memory bitmap and the deferred dirty bitmap) before
// the range slot goes away.
void NativeRamBlock::finishDirectAsync(DirectAsyncReq *req)
{
  const bool failed = req->batch.isFailed();
  const bool live = req->batch.isLive();
  const uint64_t firstPage = req->firstPage;
  const uint64_t totalPages = req->lastPage - firstPage + 1;
  const uint64_t bytes = totalPages * 4096;
  const bool isWrite = req->write;
  const IODirection dir = isWrite ? kIODirectionOut : kIODirectionIn;
  IOMemoryDescriptor *const buf = req->buffer;
  const IOStorageCompletion comp = req->completion;
  const unsigned rangeIdx = req->rangeIdx;
  const unsigned reqIdx = req->reqIdx;
  if (live) {
    // The device may still own the pages: the veto goes in first, the buffer stays wired and prepared (never
    // completed or released back to the pool), and the request still reports EIO -- a dropped completion would
    // strand the caller in biowait() forever.
    if (&native_ufs_power_veto) native_ufs_power_veto("NativeRamBlock: live async DMA quarantined");
    writeState.fail();
    directFailed = true;
    __atomic_store_n(&native_data_persist_state, 5, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_ram_block_failures, 1, __ATOMIC_RELAXED);
    DirectEnv env{*this};
    env.lock();
    activeRangeMask &= ~(1ULL << rangeIdx);
    activeRanges[rangeIdx] = {};
    directAsyncFree |= 1U << reqIdx;
    directBarrier.finishRequest();
    --directActive;
    IOLockWakeup(gate, &directBarrier, false);
    IOLockWakeup(gate, &activeRanges, false);
    env.unlock();
    if (isWrite) __atomic_fetch_add(&native_ram_block_writes, 1, __ATOMIC_RELAXED);
    else __atomic_fetch_add(&native_ram_block_reads, 1, __ATOMIC_RELAXED);
    comp.action(comp.target, comp.parameter, kIOReturnIOError, 0);
    release();
    return;
  }
  if (!failed && isWrite) directMarkPresent(firstPage, totalPages);
  if (failed) {
    if (isWrite) { writeState.fail(); directFailed = true; }
    __atomic_store_n(&native_data_persist_state, 5, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
  }
  DirectEnv env{*this};
  env.lock();
  activeRangeMask &= ~(1ULL << rangeIdx);
  activeRanges[rangeIdx] = {};
  directAsyncFree |= 1U << reqIdx;
  directBarrier.finishRequest();
  --directActive;
  IOLockWakeup(gate, &directBarrier, false);
  IOLockWakeup(gate, &activeRanges, false);
  env.unlock();
  const IOReturn status = failed ? kIOReturnIOError : kIOReturnSuccess;
  buf->complete(dir);
  comp.action(comp.target, comp.parameter, status, failed ? 0 : bytes);
  if (isWrite && !failed) __atomic_fetch_add(&native_data_persist_writes, totalPages, __ATOMIC_RELAXED);
  if (isWrite) __atomic_fetch_add(&native_ram_block_writes, 1, __ATOMIC_RELAXED);
  else __atomic_fetch_add(&native_ram_block_reads, 1, __ATOMIC_RELAXED);
  if (failed) __atomic_fetch_add(&native_ram_block_failures, 1, __ATOMIC_RELAXED);
  buf->release();
  release();
}

// The deferred finish thread: a multi-command batch whose every subcommand completed before the submitter finished
// its bookkeeping is finished here, never on the submitter's stack.
void NativeRamBlock::deferredWorkThread(void *context, wait_result_t)
{
  auto &disk = *static_cast<NativeRamBlock *>(context);
  DirectEnv env{disk};
  env.lock();
  for (;;) {
    DirectAsyncReq *req = nullptr;
    if (disk.deferredCount) {
      req = disk.deferredItems[--disk.deferredCount];
      IOLockWakeup(disk.gate, &disk.directBarrier, false);   // stop()'s drain wait re-checks (the count moved)
    } else if (!disk.online) {
      IOLockWakeup(disk.gate, &disk.directBarrier, false);   // stop()'s drain wait sees the thread gone
      break;                                                 // the single env.unlock() below owns the gate
    } else {
      env.wait();
      continue;
    }
    env.unlock();
    disk.finishDirectAsync(req);
    env.lock();
  }
  env.unlock();
  disk.release();
}

// The fast path's entry qualification and reservation (the gate released for the submit): returns 1 when the batch
// went down (the callbacks fire the completion), kDirectTryFallback when the request or the pool cannot take it now
// (the caller runs the staging fallback), kDirectTryError when the transport itself refused (latched).
int NativeRamBlock::tryDirectAsync(IOMemoryDescriptor *buffer, uint64_t offset, uint64_t bytes, bool write, bool force,
                                   IOStorageCompletion *completion)
{
  const uint64_t firstPage = offset / 4096, lastPage = (offset + bytes - 1) / 4096;
  const uint64_t totalPages = lastPage - firstPage + 1;
  const bool exclusive = writeBack && write && force;
  if ((offset | bytes) & 4095) return kDirectTryFallback;
  if (totalPages > kDirectMaxBatchCmds * 256) return kDirectTryFallback;
  if (!overlay.active) return kDirectTryFallback;
  if (lastPage >= overlay.pages) return kDirectTryFallback;   // past the store window: the staging path (the serial route reports it)
  if (write && (overlay.readOnly || writeState.failed())) return kDirectTryFallback;
  if (!write && !overlay.hasRange(firstPage, totalPages)) return kDirectTryFallback;   // a seed hole: the staging path
  retain();
  buffer->retain();
  // The buffer is prepared before the gate (a page fault inside a lock is a deadlock).
  const IODirection dir = write ? kIODirectionOut : kIODirectionIn;
  if (buffer->prepare(dir) != kIOReturnSuccess) {
    buffer->release();
    release();
    return kDirectTryFallback;
  }
  DirectEnv env{*this};
  env.lock();
  const uint64_t freeRanges = ~activeRangeMask & ((1ULL << kMaxActiveRanges) - 1);
  // admission.parallel is re-checked under the gate: the mode switch's tail window must not let a fast-path
  // submit collide with the serial path (the caller then runs the staging fallback, which hands off to serial).
  const bool open = online && !powerBarrierHeld && !admission.held && !directBarrier.active && !directBarrier.waiting &&
      !directFallbackQueued && admission.parallel && directAsyncFree && freeRanges &&
      !hasRangeConflictLocked(write, exclusive, firstPage, lastPage);
  if (!open) {
    env.unlock();
    buffer->complete(dir);
    buffer->release();
    release();
    return kDirectTryFallback;
  }
  const unsigned reqIdx = static_cast<unsigned>(__builtin_ctz(directAsyncFree));
  directAsyncFree &= ~(1U << reqIdx);
  const unsigned rangeIdx = static_cast<unsigned>(__builtin_ctzll(freeRanges));
  activeRangeMask |= 1ULL << rangeIdx;
  activeRanges[rangeIdx] = { firstPage, lastPage, write, exclusive, true };
  const uint64_t reqSeq = directBarrier.assignSeq();
  directBarrier.startRequest();
  ++directActive;
  if (directActive > directPeak) directPeak = directActive;
  if (directActive > admission.peak) admission.peak = directActive;
  DirectAsyncReq &req = directAsyncRecords[reqIdx];
  req.disk = this;
  req.firstPage = firstPage;
  req.lastPage = lastPage;
  req.write = write;
  req.buffer = buffer;
  req.completion = *completion;
  req.reqSeq = reqSeq;
  req.reqIdx = reqIdx;
  req.rangeIdx = rangeIdx;
  const unsigned expectedCmds = directBatchCmdCount(static_cast<uint32_t>(totalPages));
  req.batch.init(expectedCmds);
  env.unlock();
  // The deferred write-back engine persists bitmap blocks only in flushDirectStore() after SYNCHRONIZE CACHE,
  // so newly written pages stay invisible across a crash until flushed; cached writes stay crash-consistent
  // and unlock WriteBooster unless forced or write-back is off.
  const bool fua = write && (force || !writeBack);
  if (write && !fua) writeState.markCached();
  int rc = -1;   // no provider linked: refused before the doorbell (the caller runs the staging fallback)
  if (&native_ufs_store_submit_pages_batch_async)
    rc = native_ufs_store_submit_pages_batch_async(write ? 1 : 0, fua ? 1 : 0,
        persist::pageBlock(overlay.pages, firstPage), static_cast<uint32_t>(totalPages), buffer, 0,
        onDirectAsyncSubDone, &req);
  if (rc <= 0) {
    // Nothing usable went down: undo the reservation, latch the transport error (rc == 0), and hand back.
    env.lock();
    activeRangeMask &= ~(1ULL << rangeIdx);
    activeRanges[rangeIdx] = {};
    directAsyncFree |= 1U << reqIdx;
    directBarrier.finishRequest();
    --directActive;
    IOLockWakeup(gate, &directBarrier, false);
    IOLockWakeup(gate, &activeRanges, false);
    env.unlock();
    buffer->complete(dir);
    buffer->release();
    release();
    if (rc == 0) {
      if (write) writeState.fail();
      directFailed = true;
      __atomic_store_n(&native_data_persist_state, 5, __ATOMIC_RELAXED);
      __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
      return kDirectTryError;
    }
    return kDirectTryFallback;
  }
  // The engine's write telemetry (the serial path's counters, per request): a forced write counts as forced,
  // a durable (FUA) submit also counts as a sync, a cached submit counts as cached.
  if (write) {
    if (exclusive) __atomic_fetch_add(&forcedWrites, 1, __ATOMIC_RELAXED);
    if (fua) {
      __atomic_fetch_add(&fuaWrites, 1, __ATOMIC_RELAXED);
      __atomic_fetch_add(&native_data_persist_syncs, 1, __ATOMIC_RELAXED);
    } else {
      __atomic_fetch_add(&cachedWrites, 1, __ATOMIC_RELAXED);
    }
  }
  // Submitted (rc commands; each runs its callback exactly once). A multi-command batch whose every subcommand
  // already completed before the submitter finished its bookkeeping is finished on the deferred thread, never on
  // this stack.
  if (expectedCmds > 1 && req.batch.finishMultiSubmit(static_cast<uint32_t>(rc))) {
    env.lock();
    if (deferredCount < kDirectAsyncReqs) {
      deferredItems[deferredCount++] = &req;
      env.wake();
      env.unlock();
    } else {
      env.unlock();
      finishDirectAsync(&req);   // defensive: the queue cannot overflow (each queued request holds its own slot)
    }
  }
  return 1;
}

// The staging fallback: queue on the barrier's ticket (its head's sequence is what a draining sync or suspend
// checks), wait for a stage and a free range slot, then run the concurrent chunked I/O on this thread. The
// completion fires here; the stage goes back unless a live subcommand quarantined it.
IOReturn NativeRamBlock::serveDirectFallback(IOMemoryDescriptor *buffer, uint64_t offset, uint64_t bytes, bool write,
                                             bool force, IOStorageCompletion *completion)
{
  const uint64_t firstPage = offset / 4096, lastPage = (offset + bytes - 1) / 4096;
  const bool exclusive = writeBack && write && force;
  // The engine's write policy for this request (the same rule directDiskIOConcurrent applies per chunk):
  // force or write-back off -> FUA; write-back on and no force goes cached, new pages included (the
  // deferred bitmap persists only through syncDeferred()'s SYNCHRONIZE CACHE-then-FUA-write order).
  const bool fua = write && (force || !writeBack);
  retain();
  buffer->retain();
  DirectEnv env{*this};
  env.lock();
  if (!online) {
    env.unlock();
    buffer->release();
    release();
    return kIOReturnNotReady;
  }
  DirectWaiter waiter;
  waiter.reqSeq = directBarrier.assignSeq();
  waiter.first = firstPage;
  waiter.last = lastPage;
  waiter.write = write;
  waiter.exclusive = exclusive;
  waiter.next = nullptr;
  if (directWaitTail) directWaitTail->next = &waiter; else directWaitHead = &waiter;
  directWaitTail = &waiter;
  ++directFallbackQueued;
  unsigned stageIdx = ~0U, rangeIdx = ~0U;
  bool serialHandoff = false;
  for (;;) {
    const uint64_t freeStages = directStageFree & ~static_cast<uint64_t>(directStageQuarantined);
    const uint64_t freeRanges = ~activeRangeMask & ((1ULL << kMaxActiveRanges) - 1);
    if (!online) break;
    if (!admission.parallel) { serialHandoff = true; break; }   // the mode switched back to serial while queued
    if (!powerBarrierHeld && !admission.held && directBarrier.canStart(waiter.reqSeq) && freeStages && freeRanges &&
        !hasRangeConflictLocked(write, exclusive, firstPage, lastPage) && !hasOlderWaiterConflictLocked(&waiter)) {
      stageIdx = static_cast<unsigned>(__builtin_ctzll(freeStages));
      directStageFree &= ~static_cast<uint32_t>(1ULL << stageIdx);
      rangeIdx = static_cast<unsigned>(__builtin_ctzll(freeRanges));
      activeRangeMask |= 1ULL << rangeIdx;
      activeRanges[rangeIdx] = { firstPage, lastPage, write, exclusive, true };
      directBarrier.startRequest();
      ++directActive;
      if (directActive > directPeak) directPeak = directActive;
      if (directActive > admission.peak) admission.peak = directActive;
      break;
    }
    // A 100 ms backstop covers state changes from paths that do not know this event; the explicit wakes on the
    // release paths make the common cases prompt.
    AbsoluteTime deadline;
    clock_interval_to_deadline(100, kMillisecondScale, &deadline);
    IOLockSleepDeadline(gate, &directBarrier, deadline, THREAD_UNINT);
  }
  DirectWaiter *previous = nullptr;
  for (DirectWaiter *it = directWaitHead; it; it = it->next) {
    if (it == &waiter) break;
    previous = it;
  }
  if (previous) previous->next = waiter.next; else directWaitHead = waiter.next;
  if (directWaitTail == &waiter) directWaitTail = previous;
  --directFallbackQueued;
  IOLockWakeup(gate, &directBarrier, false);
  const bool started = stageIdx != ~0U;
  if (serialHandoff) {
    // The mode switched back to serial while this request was queued: the serial path takes it with the gate
    // held (zero window between the re-check and the handoff), the engine's own references given back first.
    IOLockWakeup(gate, &activeRanges, false);
    buffer->release();
    release();
    return serveExperiment(buffer, offset, bytes, force, completion);
  }
  env.unlock();
  if (!started) {
    buffer->release();
    release();
    return kIOReturnNotReady;
  }
  struct FallbackEnv {
    NativeRamBlock &disk;
    IOMemoryDescriptor *buffer;
    bool write, writeBack, force;
    uint32_t stagePages(unsigned idx) const { return disk.directStages[idx].pages; }
    uint8_t *stageBuf(unsigned idx) { return disk.directStages[idx].buf; }
    bool canAsyncBatch() const { return true; }
    int tryTakeExtraStage() {
      DirectEnv e{disk};
      e.lock();
      const int idx = directTryTakeExtraStage(disk.directStageFree, disk.directFallbackQueued);
      e.unlock();
      return idx;
    }
    void returnExtraStage(unsigned idx) {
      DirectEnv e{disk};
      e.lock();
      if (!(disk.directStageQuarantined & (1U << idx))) disk.directStageFree |= 1U << idx;
      IOLockWakeup(disk.gate, &disk.directBarrier, false);
      e.unlock();
    }
    void quarantineStage(unsigned idx) {
      DirectEnv e{disk};
      e.lock();
      disk.directStageQuarantined |= 1U << idx;
      e.unlock();
    }
    void lockWait() { IOLockLock(disk.asyncWaitLock); }
    void unlockWait() { IOLockUnlock(disk.asyncWaitLock); }
    void sleepWait(void *w) { IOLockSleep(disk.asyncWaitLock, w, THREAD_UNINT); }
    void wakeWait(void *w) { IOLockWakeup(disk.asyncWaitLock, w, false); }
    void accountLoaded(uint32_t n) { __atomic_fetch_add(&native_data_persist_loaded, n, __ATOMIC_RELAXED); }
    uint64_t readBuf(uint64_t at, void *p, uint64_t n) { return buffer->readBytes(at, p, n); }
    uint64_t writeBuf(uint64_t at, const void *p, uint64_t n) { return buffer->writeBytes(at, p, n); }
    int submitAsync(bool out, bool fua, uint64_t blk, uint32_t pages, void *buf, void (*cb)(void *, int, bool), void *ctx) {
      // No provider linked: refused before the doorbell (the chunked path runs the write or read synchronously).
      if (out) return &native_ufs_store_write_async ? native_ufs_store_write_async(blk, pages, buf, fua, cb, ctx) : -1;
      return &native_ufs_store_read_async ? native_ufs_store_read_async(blk, pages, buf, cb, ctx) : -1;
    }
    bool writeSync(uint64_t blk, uint32_t pages, void *buf, bool fua, bool *live) {
      const bool ok = (fua ? native_ufs_store_write_tracked(blk, pages, buf, live)
                           : native_ufs_store_write_cached_tracked(blk, pages, buf, live)) != 0;
      if (!ok) disk.writeState.fail();
      return ok;
    }
    bool readSync(uint64_t blk, uint32_t pages, void *buf, bool *live) {
      const bool ok = native_ufs_store_read_tracked(blk, pages, buf, live) != 0;
      if (!ok && writeBack) disk.writeState.fail();
      return ok;
    }
    void markCached() { disk.writeState.markCached(); }
    bool markPresent(uint64_t pageIndex, uint32_t pages) { return disk.directMarkPresent(pageIndex, pages); }
  } env2{*this, buffer, write, writeBack, force};
  bool storeError = false;
  const uint64_t actual = isBig ? directDiskIOConcurrent(big, overlay, env2, stageIdx, write, writeBack, force, offset, bytes, &storeError)
                                : directDiskIOConcurrent(sparse, overlay, env2, stageIdx, write, writeBack, force, offset, bytes, &storeError);
  {
    DirectEnv e{*this};
    e.lock();
    if (!(directStageQuarantined & (1U << stageIdx))) directStageFree |= 1U << stageIdx;
    activeRangeMask &= ~(1ULL << rangeIdx);
    activeRanges[rangeIdx] = {};
    directBarrier.finishRequest();
    --directActive;
    IOLockWakeup(gate, &directBarrier, false);
    IOLockWakeup(gate, &activeRanges, false);
    e.unlock();
  }
  if (storeError) {
    __atomic_store_n(&native_data_persist_state, 5, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
    if (write) { writeState.fail(); directFailed = true; }
  }
  // The engine's write telemetry (the serial path's counters, per request): a forced write counts as forced,
  // a durable (FUA) request also counts as a sync, a cached one counts as cached.
  if (write) {
    if (exclusive) __atomic_fetch_add(&forcedWrites, 1, __ATOMIC_RELAXED);
    if (fua) __atomic_fetch_add(&fuaWrites, 1, __ATOMIC_RELAXED);
    else __atomic_fetch_add(&cachedWrites, 1, __ATOMIC_RELAXED);
  }
  if (write && actual && fua) __atomic_fetch_add(&native_data_persist_syncs, 1, __ATOMIC_RELAXED);
  if (write && actual) __atomic_fetch_add(&native_data_persist_writes, (actual + 4095) / 4096, __ATOMIC_RELAXED);
  if (write) __atomic_fetch_add(&native_ram_block_writes, 1, __ATOMIC_RELAXED);
  else __atomic_fetch_add(&native_ram_block_reads, 1, __ATOMIC_RELAXED);
  const IOReturn status = actual == bytes && !storeError ? kIOReturnSuccess : kIOReturnIOError;
  if (status) __atomic_fetch_add(&native_ram_block_failures, 1, __ATOMIC_RELAXED);
  completion->action(completion->target, completion->parameter, status, actual);
  buffer->release();
  release();
  return kIOReturnSuccess;
}

// UniXNU-piano: the Data disk's part of a system sleep, from NativeUfs's power hooks (RootPower.h calls them before
// the link goes down and after it is back): drain the engine on the barrier, flush the store outside the gate, and
// hold it closed across the sleep until the resume. A failed flush vetoes the suspend -- and the barrier is
// paired-released (leave + wake) so no waiter is stranded on a closed barrier after the cancel.
bool NativeRamBlock::onUfsPowerSuspend(void *ctx)
{
  auto &disk = *static_cast<NativeRamBlock *>(ctx);
  DirectEnv env{disk};
  env.lock();
  if (disk.powerBarrierHeld) { env.unlock(); return true; }   // idempotent: a second suspend without a resume changes nothing
  const bool drained = disk.drainEngineBarrier();
  const bool latched = drained && !disk.writeState.failed() && !disk.directStageQuarantined && !disk.admission.quarantined;
  env.unlock();
  if (!drained) return false;   // the disk went offline mid-drain
  const bool flushed = latched && disk.flushDirectStore(/*forceSync=*/true);
  if (!flushed) {
    if (&native_ufs_power_veto) native_ufs_power_veto("NativeRamBlock: the Data store's sleep flush failed");
    env.lock();
    disk.powerBarrierHeld = false;
    disk.directBarrier.leave();
    IOLockWakeup(disk.gate, &disk.directBarrier, false);
    IOLockWakeup(disk.gate, &disk.activeRanges, false);
    env.unlock();
    return false;
  }
  env.lock();
  disk.powerBarrierHeld = true;   // the barrier stays closed (active) across the sleep
  env.unlock();
  return true;
}

void NativeRamBlock::onUfsPowerResume(void *ctx)
{
  auto &disk = *static_cast<NativeRamBlock *>(ctx);
  DirectEnv env{disk};
  env.lock();
  if (disk.powerBarrierHeld) {
    disk.powerBarrierHeld = false;
    disk.directBarrier.leave();
    IOLockWakeup(disk.gate, &disk.directBarrier, false);
    IOLockWakeup(disk.gate, &disk.activeRanges, false);
    IOLog("NativeRamBlock: S2R resume: the Data engine's barrier reopened\n");
  }
  env.unlock();
}

IOReturn NativeRamBlock::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
    IOStorageAttributes *attributes, IOStorageCompletion *completion)
{
  if (!buffer || !completion || !completion->action || !count || block >= capacity ||
      count > capacity - block || buffer->getLength() < count * 512 ||
      (buffer->getDirection() != kIODirectionIn && buffer->getDirection() != kIODirectionOut)) return kIOReturnBadArgument;
  if (!gate) return kIOReturnNotReady;
  const uint64_t bytes = count * 512;
  const bool write = buffer->getDirection() == kIODirectionOut;
  const bool force = attributes && (attributes->options & kIOStorageOptionForceUnitAccess);
  // The concurrent engine's entry routing (the gate-protected state is re-checked inside tryDirectAsync and
  // serveDirectFallback, so a stale read here costs at most one request's routing).
  if (commitGate && directConcurrentReady && __atomic_load_n(&admission.parallel, __ATOMIC_ACQUIRE)) {
    const int rc = tryDirectAsync(buffer, block * 512, bytes, write, force, completion);
    if (rc == kDirectTryFallback) return serveDirectFallback(buffer, block * 512, bytes, write, force, completion);
    return rc == kDirectTryError ? kIOReturnIOError : kIOReturnSuccess;
  }
  IOLockLock(gate);
  if (commitGate) {
    if (asyncEnabled) {
      DirectEnv env{*this};
      if (admission.online && (admission.fenced || admission.held)) {
        ++admission.waiting;
        ++admission.waits;
        do { env.wait(); } while (admission.online && (admission.fenced || admission.held));
        --admission.waiting;
        env.wake();
      }
      if (!admission.online || admission.parallel) {
        const IOReturn status = admission.online ? submitAsync(env, buffer, block * 512, bytes, force, *completion)
                                                 : kIOReturnNotReady;
        env.unlock();
        return status;
      }
    }
    return serveExperiment(buffer, block * 512, bytes, force, completion);
  }
  // UniXNU-piano: a system sleep holds new requests from the store's sync until the UFS link is back (PowerHold.h).
  while (power.held) { ++powerWaits; IOLockSleep(gate, &power, THREAD_UNINT); }
  if (!online) { IOLockUnlock(gate); return kIOReturnNotReady; }
  uint64_t actual;bool noMemory=false;IOReturn refused=kIOReturnSuccess;
  if(isBig && !direct && !vol.dir) {
    // Before the store is attached (APFS probes the disk for its volume UUID long before the kernel asks for the Data volume, which is what
    // attaches the store) a disk this size is read from its seed alone, and writes wait. (UniXNU-piano publishes the disk only after
    // attachStore, which sets up the volatile disk whenever the store is not open read-write; this stays for a failed allocation.)
    if(buffer->getDirection()==kIODirectionIn) {
      struct SeedReadOps {
        IOMemoryDescriptor *buffer;
        uint64_t copy(uint64_t at,const void *p,uint64_t n){return buffer->writeBytes(at,p,n);}
      } rops={buffer};
      static const uint8_t zero[4096]={};
      uint64_t done=0,offset=block*512;
      while(done<bytes) {
        uint64_t at=offset+done,index=at/4096,skip=at&4095,n=4096-skip;
        if(n>bytes-done)n=bytes-done;
        const uint8_t *page=big.find(index);
        uint64_t got=rops.copy(done,(page?page:zero)+skip,n);
        done+=got;if(got!=n)break;
      }
      __atomic_fetch_add(&native_ram_block_reads,1,__ATOMIC_RELAXED);
      IOReturn early=done==bytes?kIOReturnSuccess:kIOReturnIOError;
      if(early)__atomic_fetch_add(&native_ram_block_failures,1,__ATOMIC_RELAXED);
      IOLockUnlock(gate);
      completion->action(completion->target,completion->parameter,early,done);
      return kIOReturnSuccess;
    }
    IOLockUnlock(gate);return kIOReturnNotReady;
  }
  if(isBig && !direct){
    // Volatile large disk (VolatileDisk.h): the pages written this boot in RAM, every other page from the seed; the store is not used.
    // A write first admits the pages it may take from the pool (VolatilePool.h): refused past the budget, or after kAdmitMs of waiting
    // for the refill thread (the gate released while it sleeps). volatileDiskIO then only takes pages that are there. A refused or
    // short write completes with kIOReturnIOError (EIO), what a disk that could not store the data says, never as written; the reason
    // is in the pool's counts (the status line). 2026-11-12: after kIOReturnNoMemory (ENOMEM) refusals APFS read those blocks back
    // as zeros (container corruption). Under the boot reservation a write never waits; past it the pool's fallbacks (other ranges,
    // smaller chunks) and the 10 s deadline keep a refusal to real exhaustion of memory, or the budget.
    struct VolatileOps {
      IOMemoryDescriptor *buffer;VolatilePool *pool;
      uint8_t *allocate(){return pool->take();}
      uint64_t read(uint64_t at,void *p,uint64_t n){return buffer->readBytes(at,p,n);}
      uint64_t copy(uint64_t at,const void *p,uint64_t n){return buffer->writeBytes(at,p,n);}
    } vops={buffer,&pool};
    bool write=buffer->getDirection()==kIODirectionOut;
    if(write){
      struct AdmitEnv {
        NativeRamBlock *self;uint64_t deadline,offset,length;
        uint64_t need(){return self->online?volatileNeed(self->vol,offset,length):0;}
        void wakeRefill(){IOLockWakeup(self->gate,&self->pool,false);}
        bool sleep(){return IOLockSleepDeadline(self->gate,&self->spareEvent,deadline,THREAD_UNINT)!=THREAD_TIMED_OUT;}
      } env={this,0,block*512,bytes};
      clock_interval_to_deadline(kAdmitMs,kMillisecondScale,&env.deadline);
      VolatileAdmit admit=volatileAdmit(pool,env);
      if(admit!=VolatileAdmit::Ok)refused=kIOReturnIOError;
      if(!online){IOLockUnlock(gate);return kIOReturnNotReady;}   // it may have slept
    }
    actual=refused?0:volatileDiskIO(big,vol,write,block*512,bytes,vops,vops,noMemory);
    if(noMemory){refused=kIOReturnIOError;++pool.refusedNoMemory;}   // a page missing after the admit (a bug): an I/O error as well
    if(refused)IOLockWakeup(gate,&pool,false);   // the status line says it within a second
    if(write)__atomic_fetch_add(&native_ram_block_writes,1,__ATOMIC_RELAXED);
    else __atomic_fetch_add(&native_ram_block_reads,1,__ATOMIC_RELAXED);
    native_ram_block_volatile_bytes=vol.resident;
    native_ram_block_resident_bytes=big.resident+pool.heldBytes();
  }else if(sparse.pages||isBig){
    struct Operations {
      IOMemoryDescriptor *buffer;
      uint8_t *allocate(){return static_cast<uint8_t *>(IOMallocZero(4096));}
      uint64_t read(uint64_t at,void *p,uint64_t n){return buffer->readBytes(at,p,n);}
      uint64_t copy(uint64_t at,const void *p,uint64_t n){return buffer->writeBytes(at,p,n);}
    } ops={buffer};
    bool write=buffer->getDirection()==kIODirectionOut;
    if(direct){
      struct BufferOps {
        IOMemoryDescriptor *buffer;
        uint64_t read(uint64_t at,void *p,uint64_t n){return buffer->readBytes(at,p,n);}
        uint64_t copy(uint64_t at,const void *p,uint64_t n){return buffer->writeBytes(at,p,n);}
      } bops={buffer};
      StoreOps store;bool storeError=false;
      admission.peak = 1;
      store.runtimeBitmap = persist::bitmapBlocks(overlay.pages);
      store.bitmapPublications = &bitmapPublications;
      if(write && directFailed)actual=0;
      else actual=isBig?directDiskIO(big,overlay,store,stage,kStagePages,write,block*512,bytes,bops,&storeError)
                       :directDiskIO(sparse,overlay,store,stage,kStagePages,write,block*512,bytes,bops,&storeError);
      if(storeError){
        if(write)directFailed=true;
        native_data_persist_state=5;__atomic_fetch_add(&native_data_persist_errors,1,__ATOMIC_RELAXED);
      }
      if(write && actual){__atomic_fetch_add(&native_data_persist_writes,(actual+4095)/4096,__ATOMIC_RELAXED);__atomic_fetch_add(&native_data_persist_syncs,1,__ATOMIC_RELAXED);native_data_persist_present=overlay.present;}
    } else {
    actual=ramSparseIO(sparse,write,block*512,bytes,ops,noMemory);
    }
    if(!direct && write && actual==bytes && overlay.active && !overlay.readOnly){
      StoreOps store;
      uint64_t firstPage=block*512/4096,lastPage=(block*512+bytes-1)/4096;
      for(uint64_t i=firstPage;i<=lastPage && overlay.active;){
        uint32_t n=0;
        while(n<kStagePages && i+n<=lastPage && sparse.pages[i+n]){memcpy(stage+(uint64_t)n*persist::kBlock,sparse.pages[i+n],persist::kBlock);++n;}
        if(!n || !overlay.writeRun(store,i,n,stage)){persistFailed();break;}
        __atomic_fetch_add(&native_data_persist_writes,n,__ATOMIC_RELAXED);
        __atomic_fetch_add(&native_data_persist_syncs,1,__ATOMIC_RELAXED);   // one run = one durable commit
        native_data_persist_present=overlay.present;
        i+=n;
      }
    }
    if(write)__atomic_fetch_add(&native_ram_block_writes,1,__ATOMIC_RELAXED);
    else __atomic_fetch_add(&native_ram_block_reads,1,__ATOMIC_RELAXED);
    native_ram_block_resident_bytes=isBig?big.resident:sparse.resident;
  }else if (buffer->getDirection() == kIODirectionIn) {
    actual = buffer->writeBytes(0, memory + block * 512, bytes);
    __atomic_fetch_add(&native_ram_block_reads, 1, __ATOMIC_RELAXED);
  } else {
    actual = buffer->readBytes(0, memory + block * 512, bytes);
    __atomic_fetch_add(&native_ram_block_writes, 1, __ATOMIC_RELAXED);
  }
  IOReturn status = refused ? refused : actual == bytes ? kIOReturnSuccess : noMemory ? kIOReturnNoMemory : kIOReturnIOError;
  if (status) __atomic_fetch_add(&native_ram_block_failures, 1, __ATOMIC_RELAXED);
  IOLockUnlock(gate);
  completion->action(completion->target, completion->parameter, status, actual);
  return kIOReturnSuccess;
}

void NativeRamBlock::stop(IOService *provider)
{
  // Unhook the engine's power callbacks before the store goes down (a late suspend would find a half-torn disk).
  if (directConcurrentReady && &native_ufs_store_register_power_cb)
    native_ufs_store_register_power_cb(nullptr, nullptr, nullptr);
  if (gate) {
    DirectEnv env{*this};
    env.lock();
    if (commitGate) {
      __atomic_store_n(&online, false, __ATOMIC_RELAXED);
      admission.stop(env);
      asyncEnding = true;
      env.wake();
      if (directConcurrentReady) {
        // The engine's shutdown: wake its waiters (they see !online and leave), wait for every in-flight
        // request, queued fallback and deferred finish to drain, then give the store the same flush the sync
        // and the suspend run -- outside the gate, like both of them.
        IOLockWakeup(gate, &directBarrier, false);
        IOLockWakeup(gate, &activeRanges, false);
        while (directActive || directFallbackQueued || deferredCount)
          IOLockSleep(gate, &directBarrier, THREAD_UNINT);
        if (!powerBarrierHeld && !admission.held && (writeState.dirty() || overlay.hasDirtyBitmap())) {
          env.unlock();
          flushDirectStore(/*forceSync=*/true);
          env.lock();
        }
      }
      if (writeBack && writeState.dirty() && !admission.held && !flushWriteBack())
        IOLog("NativeRamBlock: stopped with an unconfirmed Data write-back epoch\n");
    } else if (!storeAttached) {
      // Prevent the publish thread from setting up new admission during an early stop.
      __atomic_store_n(&online, false, __ATOMIC_RELAXED);
    }
    env.unlock();
  }
  if (powerJoined) { PMstop(); powerJoined = false; }
  if (gate) {
    IOLockLock(gate);
    __atomic_store_n(&online, false, __ATOMIC_RELAXED);
    if (power.on()) IOLockWakeup(gate, &power, false);   // held requests see !online and fail
    refillStop = true;                                   // the refill thread ends (and releases its reference)
    IOLockWakeup(gate, &pool, false);
    IOLockWakeup(gate, &refillStop, false);              // its backoff
    IOLockWakeup(gate, &spareEvent, false);              // waiting writers see !online and fail
    IOLockUnlock(gate);
  }
  if (sysctlsRegistered) {
    if (commitGate) sysctl_unregister_oid(&modeOid);
    sysctl_unregister_oid(&statsOid);
    sysctlsRegistered = false;
  }
  IOBlockStorageDevice::stop(provider);
}

// UniXNU-piano: the volatile disk's refill thread (VolatilePool.h volatileRefill): first the boot reservation, then chunks as the
// pool wants them (its reserve, a waiting write's need) up to the budget, all with no lock held: 2 MiB, smaller when those fail, over
// kChunkKinds allocators. The status line at most every 10 s when it changed (also while it backs off), the reservation's once.
void NativeRamBlock::volatileRefillThread(void *argument, wait_result_t)
{
  NativeRamBlock *self = static_cast<NativeRamBlock *>(argument);
  struct Env {
    NativeRamBlock *self;
    bool stopping() { return self->refillStop; }
    void idle() {
      self->volatileReserveShown();
      AbsoluteTime deadline;
      clock_interval_to_deadline(10, kSecondScale, &deadline);
      IOLockSleepDeadline(self->gate, &self->pool, deadline, THREAD_UNINT);
      self->volatileStatus(false);
    }
    void unlock() { IOLockUnlock(self->gate); }
    void lock() { IOLockLock(self->gate); }
    uint32_t kinds() { return kChunkKinds; }
    uint8_t *allocChunk(uint32_t pages, uint32_t kind) { return volatileAllocChunk(pages, kind); }
    void freeChunk(uint8_t *chunk, uint32_t pages, uint32_t kind) { volatileFreeChunk(chunk, pages, kind); }
    VolatileChunk *allocRecords(uint64_t n) { return static_cast<VolatileChunk *>(IOMallocZero(n * sizeof(VolatileChunk))); }
    void freeRecords(VolatileChunk *records, uint64_t n) { IOFree(records, n * sizeof(VolatileChunk)); }
    void wakeWriters() { IOLockWakeup(self->gate, &self->spareEvent, false); }
    void backoff(uint32_t ms) {   // on an event the writers do not signal: a waiting write cannot turn this into a busy loop
      AbsoluteTime deadline;
      clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
      IOLockSleepDeadline(self->gate, &self->refillStop, deadline, THREAD_UNINT);
      self->volatileStatus(false);
    }
  } env = { self };
  IOLockLock(self->gate);
  volatileRefill(self->pool, env);
  IOLockUnlock(self->gate);
  self->release();
}

// "NativeRamBlock: volatile: N pages, M MiB resident ..." (called with the gate held, from the refill thread only: never from I/O).
// At most every 10 s, and only when the numbers moved; a refusal shows at once.
void NativeRamBlock::volatileStatus(bool always)
{
  const uint64_t refusals = pool.refusedNoSpace + pool.refusedNoMemory;
  const uint64_t pages = vol.resident / 4096;
  uint64_t now = mach_absolute_time(), since = 0;
  absolutetime_to_nanoseconds(now - statusAt, &since);
  const bool due = statusAt == 0 || since >= 10000000000ULL;                       // 10 s
  const bool refusedNow = refusals != refusalsShown && (statusAt == 0 || since >= 1000000000ULL);   // new refusals: 1 s
  if (!always && !refusedNow && !(due && pages != statusShown)) return;
  statusAt = now;
  statusShown = pages;
  refusalsShown = refusals;
  const uint64_t held = pool.heldBytes() >> 20, budget = pool.budgetPages / 256, peak = pool.peak / 256;
  const uint64_t noSpace = pool.refusedNoSpace, noMemory = pool.refusedNoMemory, waits = pool.waits, failures = pool.chunkFailures;
  const uint64_t unmapped = pool.unmapped, fallbacks = pool.fallbackChunks, exhausted = pool.exhaustedRounds;
  const uint64_t ready = pool.available() / 256, reserve = pool.reservePages / 256;
  IOLockUnlock(gate);   // IOLog without the disk's lock
  IOLog("NativeRamBlock: volatile: %llu pages, %llu MiB resident (%llu MiB held in chunks, peak %llu MiB, budget %llu MiB); "
        "%llu pages unmapped; writes refused: %llu no space, %llu no memory; %llu waits, %llu chunk failures; %llu MiB ready "
        "(reserve %llu MiB), %llu fallback chunks, %llu rounds with nothing to be had\n",
        pages, pages / 256, held, peak, budget, unmapped, noSpace, noMemory, waits, failures, ready, reserve, fallbacks, exhausted);
  IOLockLock(gate);
}

// "NativeRamBlock: volatile: N MiB reserved at start in T ms ..." once, when the boot reservation is complete (called with the gate
// held, from the refill thread).
void NativeRamBlock::volatileReserveShown()
{
  if (reserveShown || !pool.prefilled()) return;
  reserveShown = true;
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time() - refillStartedAt, &ns);
  const uint64_t held = pool.heldBytes() >> 20, chunks = pool.chunkCount, fallbacks = pool.fallbackChunks, failures = pool.chunkFailures;
  IOLockUnlock(gate);
  IOLog("NativeRamBlock: volatile: %llu MiB reserved at start in %llu ms (%llu chunks, %llu of them fallbacks, %llu failed "
        "allocations): writes under it never wait for memory\n", held, ns / 1000000, chunks, fallbacks, failures);
  IOLockLock(gate);
}

// UniXNU-piano: unmap (TRIM, advertised only for the volatile disk): the pages APFS freed go back to the pool. Never allocates.
IOReturn NativeRamBlock::doUnmap(IOBlockStorageDeviceExtent *extents, UInt32 extentsCount, IOStorageUnmapOptions)
{
  if (!gate) return kIOReturnNotReady;
  if (!extents && extentsCount) return kIOReturnBadArgument;
  IOLockLock(gate);
  if (!online || !isBig || direct || !vol.dir || !unmapOn) { IOLockUnlock(gate); return kIOReturnUnsupported; }
  struct Give { VolatilePool *pool; void operator()(uint8_t *page) { pool->give(page); } } give = { &pool };
  for (UInt32 k = 0; k < extentsCount; ++k) {
    const uint64_t first = extents[k].blockStart, count = extents[k].blockCount;
    if (first >= capacity || count > capacity - first) continue;   // outside the disk: nothing to give back
    pool.unmapped += volatileUnmap(vol, first * 512, count * 512, give);
  }
  native_ram_block_volatile_bytes = vol.resident;
  IOLockUnlock(gate);
  return kIOReturnSuccess;
}

// UniXNU-piano: native-ufs-suspend=1. With the store open read-write the disk joins the power tree below NativeUfs (its power parent),
// so a system sleep takes it to off before the UFS link goes into Hibern8 and back on after the link is up. Without the argument, or
// with Data volatile or read only (nothing of the disk is written to UFS), it takes no part, as before.
void NativeRamBlock::joinPower()
{
  if (!gate || powerJoined || !overlay.active || overlay.readOnly) return;
  IOService *parent = native_ufs_power_parent();
  if (!parent) return;
  PMinit();
  parent->addPowerChild(this);
  const IOReturn r = registerPowerDriver(this, pianopower::powerStates(), pianopower::kStateCount);
  if (r != kIOReturnSuccess) {
    IOLog("NativeRamBlock: power: registerPowerDriver failed (%#x): the Data disk takes no part in a system sleep\n", r);
    PMstop();
    return;
  }
  changePowerStateTo(pianopower::kOn);
  powerJoined = true;
  IOLog("NativeRamBlock: power: native-ufs-suspend=1: the Data disk is NativeUfs's power child (a sleep syncs its store and holds "
        "its requests before the link goes down, and releases them once the link is back)\n");
}

IOReturn NativeRamBlock::setPowerState(unsigned long state, IOService *)
{
  if (!powerJoined || !gate) return kIOPMAckImplied;
  if (commitGate) return experimentPower(state);
  struct Store {
    bool sync() { return native_ufs_store_sync(); }
    void veto(const char *who) { if (&native_ufs_power_veto) native_ufs_power_veto(who); }
  } store;
  IOLockLock(gate);   // waits for the request in progress: none is half done below
  if (state != pianopower::kOff) powerSeenOn = true;
  if (state == pianopower::kOff && !powerSeenOn) {
    IOLog("NativeRamBlock: power: an off before the first on (not a system sleep): ignored\n");
  } else if (state == pianopower::kOff) {
    const bool wasHeld = power.held;
    const uint64_t t0 = mach_absolute_time();
    const bool held = power.off(store, overlay.active && !overlay.readOnly);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    if (!wasHeld && held)
      IOLog("NativeRamBlock: suspend %u: store synced in %llu us (state %u, generation %llu, %llu pages present); new requests held\n",
            power.holds, ns / 1000, native_data_persist_state, overlay.generation, overlay.present);
    else if (!held)
      IOLog("NativeRamBlock: suspend: the store's cache sync FAILED (%llu us): the Data disk keeps running and NativeUfs leaves the "
            "link up for this sleep\n", ns / 1000);
  } else if (power.on()) {
    IOLockWakeup(gate, &power, false);
    IOLog("NativeRamBlock: resume %u: requests released (%llu waits across the sleep)\n", power.holds, powerWaits);
  }
  IOLockUnlock(gate);
  return kIOPMAckImplied;
}

IOReturn NativeRamBlock::experimentPower(unsigned long state)
{
  // The engine's suspend order: drain the engine and flush the store on the barrier before the admission fence
  // closes -- a queued fallback waiter would otherwise be stranded behind the closed fence while the barrier
  // waits for it to start (the parent's own suspend hook then finds the barrier held and returns idempotently).
  // A failed flush vetoed the sleep and released the barrier: nothing is held, the ack stands.
  if (state == pianopower::kOff && powerSeenOn && directConcurrentReady && !onUfsPowerSuspend(this))
    return kIOPMAckImplied;
  DirectEnv env{*this};
  env.lock();
  if (!admission.beginFence(env)) { env.unlock(); return kIOPMAckImplied; }

  if (state != pianopower::kOff) {
    powerSeenOn = true;
    admission.held = false;
    IOLockWakeup(gate, &directBarrier, false);   // the engine's waiters re-check (the barrier itself opens in onUfsPowerResume below)
    IOLockWakeup(gate, &activeRanges, false);
    if (power.on())
      IOLog("NativeRamBlock: resume %u: Data I/O released (%llu admission waits)\n", power.holds, admission.waits);
  } else if (powerSeenOn && !admission.held) {
    struct Store {
      NativeRamBlock &disk;
      bool sync() {
        if (disk.writeState.failed() || disk.admission.quarantined) return false;
        return disk.writeBack ? disk.flushWriteBack() : native_ufs_store_sync();
      }
      void veto(const char *who) { if (&native_ufs_power_veto) native_ufs_power_veto(who); }
    } store{*this};
    // The fence stays closed across the command, while callers can sleep on the gate.
    env.unlock();
    const uint64_t started = mach_absolute_time();
    const bool held = power.off(store, true);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - started, &ns);
    env.lock();
    admission.held = held;
    if (held)
      IOLog("NativeRamBlock: suspend %u: Data I/O drained and store synced in %llu us (generation %llu, %llu pages present)\n",
            power.holds, ns / 1000, overlay.generation, overlay.present);
    else
      IOLog("NativeRamBlock: suspend: Data store sync FAILED (%llu us); Data admission reopened and UFS suspend vetoed\n", ns / 1000);
  }

  admission.endFence(env);
  env.unlock();
  if (state != pianopower::kOff && directConcurrentReady) onUfsPowerResume(this);   // idempotent: releases the barrier the suspend held
  return kIOPMAckImplied;
}

void NativeRamBlock::free()
{
  if (overlayBits && !keepLegacyBitmap) IOFree(overlayBits, persist::bitmapBlocks(sparse.bytes / 4096) * persist::kBlock);
  // A stage the controller may still own stays wired until reboot, like the transport's poisoned slots.
  if (stage && !(admission.quarantined & 1)) IOFree(stage, kStagePages * persist::kBlock);
  for (unsigned i = 1; i < admission.depth; ++i)
    if (!(admission.quarantined & (1U << i))) IOFree(stages[i], kStagePages * persist::kBlock);
  // The engine's staging stages: a descriptor's bytes go back with it, the aligned fallback with IOFreeAligned; a
  // quarantined stage (the device may still own it) and the reused set-up stage stay wired, like the poisoned slots.
  for (unsigned i = 0; i < directStageCount; ++i) {
    DirectStage &st = directStages[i];
    if (directStageQuarantined & (1U << i)) continue;
    if (st.desc) st.desc->release();
    else if (st.buf && st.buf != stage) IOFreeAligned(st.buf, kDirectStageMaxPages * persist::kBlock);
  }
  if (overlayDirtyBits) IOFree(overlayDirtyBits, persist::dirtyBitmapBytes(overlay.pages));
  if (bitmapLock) IOLockFree(bitmapLock);
  if (asyncWaitLock) IOLockFree(asyncWaitLock);
  if (commitGate) IOLockFree(commitGate);
  if (async) {
    async->~AsyncQueue();
    IOFree(async, sizeof(AsyncQueue));
  }
  // The volatile disk's pages and leaves all live in the pool's chunks (the refill thread, which holds a reference, is gone by now).
  if (pool.chunks) {
    struct Release { void operator()(uint8_t *chunk, uint32_t pages, uint32_t kind) { volatileFreeChunk(chunk, pages, kind); } } release;
    pool.release(release);
    IOFree(pool.chunks, pool.chunkCapacity * sizeof(VolatileChunk));
    pool.chunks = nullptr;
  }
  if (vol.dir) {
    IOFree(vol.dir, VolatileDisk::entries(vol.bytes) * sizeof(uint8_t **));
    vol = {};
  }
  if (isBig) {
    for (uint64_t k = 0; k < big.count; ++k) IOFree(big.page[k], 4096);
    if (big.index) IOFree(big.index, (big.capacity ? big.capacity : 1) * sizeof(uint64_t));
    if (big.page) IOFree(big.page, (big.capacity ? big.capacity : 1) * sizeof(uint8_t *));
    big = {}; isBig = false;
  }
  if (gate) { IOLockFree(gate); gate = nullptr; }
  if(sparse.pages){
    for(uint64_t i=0;i<sparse.bytes/4096;++i)if(sparse.pages[i])IOFree(sparse.pages[i],4096);
    IOFree(sparse.pages,(sparse.bytes/4096)*sizeof(uint8_t *));sparse={};
  }
  // Dense boot allocation and packed input remain owned until reboot.
  IOBlockStorageDevice::free();
}

static int selectVolumeSeed(const char *uuid, dev_t *device, char *path, size_t size,
    uint64_t *seedBase,uint64_t *seedBytes,uint8_t seedDigest[32])
{
  if (!uuid || strlen(uuid) != 36 || !device || !path || size < 6) return 0;
  *device = NODEV;
  path[0] = 0;
  OSDictionary *matching = IOService::serviceMatching("IOMedia");
  OSDictionary *properties = OSDictionary::withCapacity(1);
  OSString *wanted = OSString::withCString(uuid);
  if (!matching || !properties || !wanted) {
    OSSafeReleaseNULL(wanted); OSSafeReleaseNULL(properties); OSSafeReleaseNULL(matching);
    return 0;
  }
  bool ready = properties->setObject("UUID", wanted) && matching->setObject("IOPropertyMatch", properties);
  wanted->release(); properties->release();
  OSIterator *iterator = ready ? IOService::getMatchingServices(matching) : nullptr;
  matching->release();
  if (!iterator) return 0;
  bool selected = false;
  unsigned matches = 0;
  dev_t candidate = NODEV;
  char candidatePath[64] = {};
  uint64_t base=0,bytes=0;uint8_t hash[32]={};
  while (OSObject *object = iterator->getNextObject()) {
    IOService *media = OSDynamicCast(IOService, object);
    if (!media) continue;
    if (++matches != 1) { selected = false; break; }
    OSString *identity = OSDynamicCast(OSString, media->getProperty("UUID"));
    OSString *name = OSDynamicCast(OSString, media->getProperty(kIOBSDNameKey));
    OSNumber *mjr = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMajorKey));
    OSNumber *mnr = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMinorKey));
    if (!identity || strcmp(identity->getCStringNoCopy(), uuid) || !name || !mjr || !mnr ||
        !name->getLength() || name->getLength() >= sizeof(candidatePath) - 6 || name->getLength() >= size - 6 ||
        mjr->unsigned64BitValue() > 255 || mnr->unsigned64BitValue() > 0xffffff) continue;
    unsigned depth = 0;
    for (IOService *provider = media; provider && depth++ < 64; provider = provider->getProvider()) {
      NativeRamBlock *ram = OSDynamicCast(NativeRamBlock, provider);
      if (!ram) continue;
      ram->attachStore();
      if (!ram->seedInfo(&base,&bytes,hash)) continue;
      candidate = static_cast<dev_t>(makedev(mjr->unsigned32BitValue(), mnr->unsigned32BitValue()));
      snprintf(candidatePath, sizeof(candidatePath), "/dev/%s", name->getCStringNoCopy());
      selected = true;
      break;
    }
  }
  iterator->release();
  if (!selected || matches != 1) return 0;
  *device = candidate;
  strlcpy(path, candidatePath, size);
  if(seedBase)*seedBase=base;
  if(seedBytes)*seedBytes=bytes;
  if(seedDigest)memcpy(seedDigest,hash,32);
  return 1;
}

extern "C" int native_ram_block_volume_device(const char *uuid,dev_t *device,char *path,size_t size) {
  return selectVolumeSeed(uuid,device,path,size,nullptr,nullptr,nullptr);
}
extern "C" int native_ram_block_volume_seed(const char *uuid,dev_t *device,char *path,size_t size,
    uint64_t *base,uint64_t *bytes,uint8_t digest[32]) {
  if(!base || !bytes || !digest)return 0;
  *base=0;*bytes=0;memset(digest,0,32);
  return selectVolumeSeed(uuid,device,path,size,base,bytes,digest);
}
