// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared production command path. Included inside the root transport namespace.
// The host harness replaces only MMIO, DMA synchronization, clock and lock primitives.
// UniXNU-piano: timing of the command path for native-ufs-perf=1 (the port's hostPerfNow/hostPerfSpan/hostPerfDepth; hostPerfNow is 0
// and the others return at once while it is off, so nothing here changes what a command does). Kinds of span:
enum : unsigned {
  kUfsPerfTake,        // waiting for a command slot
  kUfsPerfClean,       // the data buffer's clean and invalidate before the doorbell
  kUfsPerfDevice,      // doorbell to the completion seen (the device's time plus the poll's granularity)
  kUfsPerfInval,       // the data buffer's invalidate after the completion
  kUfsPerfSlotCopy,    // memcpy out of the slot's data area (a read that did not qualify for zero copy)
  kUfsPerfCommand,     // one hostRead4k command through the slot's data area, retries included
  kUfsPerfCommandZc,   // one hostRead4k command straight into the caller's buffer (zero copy)
  kUfsPerfCommandDirect,   // one hostReadPrd command into a window client's physical pages (native-ufs-direct)
  kUfsPerfCommandKinds
};
// One command slot (RootTransportLayout.h): its request list entry, command descriptor and data area.
struct UfsSlot {
  unsigned index;
  uint32_t entry, bit;     // request list entry and its doorbell bit
  uint8_t *utrd, *ucd, *data;
  uint64_t ucdPhys, dataPhys;
};
// The geometry of every slot, set once at bring-up (hostSlotGeometry), and the request list's form: in a cached region (each entry
// cleaned and invalidated by its own line) or on its own write-combined page (no cache maintenance).
static UfsSlot gSlotGeom[kSlots];
static bool gListUncached = false;
// The storage stream's DMA is stage-1 coherent (the SMMU's stage-1 table and the CPU's kernel mapping both Normal WB
// RWA ISH): the per-command cache maintenance is replaced by the two barriers below. False (the fallback) keeps the
// per-line cacheCivac/cacheInvalidate exactly as before.
static bool gUfsCoherent = false;
#if defined(__aarch64__)
static inline void ufsDmaWmb (void) { __asm__ volatile ("dmb oshst" ::: "memory"); }
static inline void ufsDmaRmb (void) { __asm__ volatile ("dmb oshld" ::: "memory"); }
#else
static inline void ufsDmaWmb (void) { __atomic_thread_fence (__ATOMIC_RELEASE); }
static inline void ufsDmaRmb (void) { __atomic_thread_fence (__ATOMIC_ACQUIRE); }
#endif
// The last `key=<value>` of a space-separated boot-argument string wins: PE_parse_boot_argn takes the first match, so
// an emergency override appended later (PIANO_EXTRA_ARGS) would be shadowed by the profile's own token. Values are
// unsigned decimal or 0x hexadecimal; a value whose front is not a number is not a match, and trailing characters are
// ignored. The whole string is scanned, so the last occurrence always wins.
static bool ufsParseLastBootArgU32 (const char *bootArgs, const char *key, uint32_t *out)
{
  if (!bootArgs || !key || !*key || !out) return false;
  bool found = false;
  uint32_t value = 0;
  const char *cursor = bootArgs;
  for (;;) {
    while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' || *cursor == '\n') ++cursor;
    if (!*cursor) break;
    const char *token = cursor, *rest = key;
    while (*rest && *token == *rest) { ++rest; ++token; }
    if (!*rest && *token == '=') {
      const char *digits = token + 1;
      uint32_t parsed = 0;
      bool any = false, hex = false;
      if (digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X')) { digits += 2; hex = true; }
      for (; *digits; ++digits) {
        unsigned digit;
        if (*digits >= '0' && *digits <= '9') digit = static_cast<unsigned> (*digits - '0');
        else if (hex && ((*digits >= 'a' && *digits <= 'f') || (*digits >= 'A' && *digits <= 'F')))
          digit = static_cast<unsigned> ((*digits | 32) - 'a') + 10;
        else break;
        parsed = parsed * (hex ? 16U : 10U) + digit;
        any = true;
      }
      if (any) { found = true; value = parsed; }
    }
    while (*cursor && *cursor != ' ' && *cursor != '\t' && *cursor != '\r' && *cursor != '\n') ++cursor;
  }
  if (found) *out = value;
  return found;
}
static int8_t gEntrySlot[32] = { -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                                 -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 };
// Doorbell bits of the commands rung and not yet seen complete (read by the completion interrupt), and per slot the completions the
// interrupt has seen (what a waiting command sleeps on).
static volatile uint32_t gOutstanding = 0;
static volatile uint32_t gSlotGen[kSlots] = {};

static void hostSlotGeometry (unsigned index, uint8_t *utrd, uint32_t entry, uint8_t *ucd, uint64_t ucdPhys, uint8_t *data,
                              uint64_t dataPhys)
{
  UfsSlot &slot = gSlotGeom[index];
  slot.index = index; slot.entry = entry; slot.bit = 1U << entry;
  slot.utrd = utrd; slot.ucd = ucd; slot.data = data; slot.ucdPhys = ucdPhys; slot.dataPhys = dataPhys;
  gEntrySlot[entry] = static_cast<int8_t> (index);
}

// Slots 0..count-1 of region A with the request list at its offset 0 (entry 2s).
static void hostSlotGeometryRegionA (unsigned count)
{
  for (unsigned e = 0; e < 32; ++e) gEntrySlot[e] = -1;
  gListUncached = false;
  for (unsigned s = 0; s < count && s < kRegionSlots; ++s)
    hostSlotGeometry (s, gHost.virt + ufsSlotUtrdOffset (s), ufsSlotEntry (s), gHost.virt + ufsSlotUcdOffset (s),
                      gHost.phys + ufsSlotUcdOffset (s), gHost.virt + ufsSlotDataOffset (s), gHost.phys + ufsSlotDataOffset (s));
}

static UfsSlot ufsSlot (unsigned index) { return gSlotGeom[index]; }

// Completion waits (hostWaitCompletion, supplied by the port): between two polls of a command, a port with the controller's interrupt
// sleeps until the interrupt sees this slot complete (or a short timeout) instead of spinning. `seen` is the slot's completion count
// read before the doorbell was polled, so a completion between that poll and the sleep is not missed.
struct HardwareTransferPort {
  const UfsSlot &slot;
  uint64_t deadline;
  uint32_t seen = 0;
  uint64_t started = mach_absolute_time ();   // when the wait began: the port polls first and sleeps only past its spin budget
  uint32_t doorbell () { seen = hostCompletionCount (slot.index); return (read32 (gHost.hc, 0x58) & slot.bit) ? 1U : 0U; }
  uint32_t interrupt () { return read32 (gHost.hc, 0x20); }
  uint32_t completedOcs () {
    if (gUfsCoherent) ufsDmaRmb ();
    else if (!gListUncached) cacheInvalidate (reinterpret_cast<const uint8_t *> (reinterpret_cast<uintptr_t> (slot.utrd) & ~uintptr_t (63)), 64);
    return *reinterpret_cast<volatile uint32_t *> (slot.utrd + 8) & 0xff;
  }
  bool expired () { return mach_absolute_time () >= deadline; }
  void delay () { hostWaitCompletion (slot.index, seen, started); }
};

static void putBe32 (uint8_t *at, uint32_t value)
{
  at[0] = static_cast<uint8_t> (value >> 24);
  at[1] = static_cast<uint8_t> (value >> 16);
  at[2] = static_cast<uint8_t> (value >> 8);
  at[3] = static_cast<uint8_t> (value);
}

static uint32_t loadBe32 (const uint8_t *at)
{
  return (uint32_t (at[0]) << 24) | (uint32_t (at[1]) << 16) | (uint32_t (at[2]) << 8) | at[3];
}

// Issue the UPIU already placed in the slot's command descriptor through its request list entry. `direction` is
// the UTRD data direction (0 none, 1 from host, 2 to host). Direction 1 is reachable only through hostWrite4k, which
// confines it to the persistent store window. Returns the overall command status
// (0 = completed) in *ocs. Timeout/fatal status quarantines the allocation. Commands of different slots run concurrently:
// each touches only its own entry, descriptor and data area, and rings only its own doorbell bit (writing 0 bits has no effect).
// hostSubmit's halves: hostIssue rings the doorbell (*deadline: when the command times out); hostAwait polls for its completion.
// One caller may have commands of several slots outstanding between them.
// Zero copy (Linux ufshcd and Apple's storage drivers DMA straight into the request's pages): a physical region description table
// built from the caller's buffer (hostBuildPrdsToTable) instead of the slot's data area. Up to kMaxPrds entries of up to 256 KiB each,
// at most kXferMax per command; the caller's buffer gets the cache maintenance the data area otherwise gets.
struct UfsPrd { uint64_t addr; uint32_t bytes; };
static constexpr unsigned kMaxPrds = 256;
static constexpr uint32_t kXferMax = 1U << 20, kPrdMax = 256U << 10;
static_assert (kPrdtOffset + kMaxPrds * 16 <= kUcdStride, "PRDT table exceeds UCD stride");
static_assert (kMaxPrds >= kXferMax / 4096, "PRDT table must cover worst-case 4 KiB pages of kXferMax");
static bool gZeroCopy = true;
static UfsRootDiagnostics gRpmbDiagnostic;

static IOReturn recordCommandTransport (bool poison, IOReturn result, uint32_t ocs)
{
  if (poison) return recordTransport (result, ocs);
  gRpmbDiagnostic.result = static_cast<uint32_t> (result);
  gRpmbDiagnostic.ocs = ocs;
  return result;
}

// The batch physical-page submit (hostStoreSubmitPagesBatchAsync below): at most kMaxBatchCmds commands per batch, and
// one kMaxPrds-entry PRDT table per slot -- the driver allocates them once (IOMallocZero over kSlots) and frees them
// at stop; null (the allocation failed) refuses the batch before the doorbell, so its caller falls back to the
// chunked path.
static constexpr unsigned kMaxBatchCmds = 8;
// Batch chunk size in 4 KiB blocks: keep <= 1 MiB transfers in a single slot (preserving 31 concurrent slots
// under multi-thread load), slice 1..4 MiB transfers into 512 KiB chunks (up to 8 parallel slots for 4 MiB QD8),
// and slice 4..8 MiB transfers into 1 MiB chunks (up to 8 parallel slots for 8 MiB QD8).
static constexpr uint32_t ufsBatchChunkBlocks (uint32_t totalBlocks)
{
  const uint32_t maxBlocks = kXferMax / 4096;
  return (totalBlocks > maxBlocks && totalBlocks <= 1024U) ? 128U : maxBlocks;
}
static UfsPrd (*gSlotPrds)[kMaxPrds] = nullptr;
// The storage stream's DMA reach (from the SMMU's bypass width and the controller's addressing, set at bring-up; 0
// until then, so no zero copy). hostDmaAddress (the port's) and the batch submit's segment walks are bounded by it.
static uint64_t gDmaLimit = 0;
// Defined below, after the slot geometry: hostIssue's zero-copy branch fills the command descriptor's table with it.
static unsigned hostBuildPrdsToTable (const void *buffer, uint64_t bytes, uint32_t *table);

// ---- Async engine hooks ---------------------------------------------------------------------------------------
// The port supplies them: the driver defines the real ones after this header (NativeUfs.cpp), the host harness
// defines empty ones (tests/UfsModel.h), so the poll path below stays the only path there. Thread context only --
// never in the primary interrupt, never under the engine's IOSimpleLock.
static bool hostAsyncSubmitDirect (const UfsSlot &slot, uint64_t deadline);
static bool hostAsyncWaitDirect (const UfsSlot &slot, uint64_t deadline, uint32_t *ocs, IOReturn *result, bool *live);
static void hostCpuQosBegin (void);
static void hostCpuQosEnd (void);
// physPages (the batch physical-page submit): the PRDTs were filled from the caller's physical segments into
// gSlotPrds (dataSynced) -- buffer is null and the slot's data area is not used.
static bool hostAsyncStoreSubmit (const UfsSlot &slot, uint8_t opcode, bool fua, uint64_t lba, uint32_t blocks,
                                  unsigned prds, const void *buffer, void (*done) (void *ctx, int ok, bool live), void *ctx,
                                  bool physPages = false);
// The error handler's own thread (gRecoverOwner == current_thread()): its commands ring raw and poll on the
// reserved slot, never riding the engine the reset is restarting, and a single failed attempt is the handler's
// to weigh (finishRecovery decides), not a quarantined transport. The system sleep's drain turns the engine's
// lazy watchdog off.
static bool hostRecoverOwner (void);
static bool hostAsyncOwned (void);
static void hostAsyncDisarmTimeout (void);

// hostIssue's descriptor half: the request fields, the PRDT table and the cache maintenance, with the doorbell
// left to the caller (the async store path rings through the engine instead). `interrupt` sets the completion's
// I bit. False when the table was malformed. The caller has validated and cleared the descriptor.
static bool hostPrepareCommand (const UfsSlot &slot, uint32_t direction, uint32_t dataBytes, const UfsPrd *prd, unsigned prds,
                                const void *buffer, bool dataSynced, bool interrupt)
{
  uint8_t *utrd = slot.utrd;
  uint64_t ucdPhys = slot.ucdPhys;
  uint32_t *words = reinterpret_cast<uint32_t *> (utrd);
  for (unsigned index = 0; index < 8; index++) {
    words[index] = 0;
  }
  // I (bit 24): the completion sets IS.UTRCS and raises the interrupt (UFSHCI UTRD dword 0; Linux ufshcd UTP_REQ_DESC_INT_CMD).
  words[0] = 0x10000000U | (direction << 25) | (interrupt ? 1U << 24 : 0U);
  words[2] = 0x0fU;
  words[4] = static_cast<uint32_t> (ucdPhys);
  words[5] = static_cast<uint32_t> (ucdPhys >> 32);
  words[6] = (512U >> 2) | ((kRspOffset >> 2) << 16);
  const unsigned entries = dataBytes ? (prds ? prds : 1U) : 0U;
  words[7] = entries | ((kPrdtOffset >> 2) << 16);
  if (dataBytes) {
    uint32_t *table = reinterpret_cast<uint32_t *> (slot.ucd + kPrdtOffset);
    if (prds && !prd) {
      // Zero copy from the caller's buffer (hostRead4k/hostWrite4k's chunks): the table is built here, not from a caller array.
      if (hostBuildPrdsToTable (buffer, dataBytes, table) != prds) return false;
    } else {
      uint64_t sum = 0;
      for (unsigned i = 0; i < entries; ++i) {
        const uint64_t address = prds ? prd[i].addr : slot.dataPhys;
        const uint32_t bytes = prds ? prd[i].bytes : dataBytes;
        if (!bytes || bytes > kPrdMax || (bytes & 3) || (address & 3)) return false;
        table[4 * i] = static_cast<uint32_t> (address);
        table[4 * i + 1] = static_cast<uint32_t> (address >> 32);
        table[4 * i + 2] = 0;
        table[4 * i + 3] = bytes - 1;
        sum += bytes;
      }
      if (sum != dataBytes) return false;
    }
  }
  if (gUfsCoherent) {
    ufsDmaWmb ();
  } else {
    if (!gListUncached) cacheCivac (slot.utrd, 32);
    cacheCivac (slot.ucd, kPrdtOffset + 16 * (entries ? entries : 1U));
    if (dataBytes && !dataSynced) {
      const uint64_t cleanStart = hostPerfNow ();
      cacheCivac (prds ? buffer : slot.data, dataBytes);
      hostPerfSpan (kUfsPerfClean, cleanStart, dataBytes);
    }
  }
  return true;
}

// UniXNU-piano: dataSynced (native-ufs-direct's reads, hostReadPrd only): the PRDT names physical pages the caller cleans before and
// invalidates after the command itself (they have no single kernel address), so the data's cache maintenance here is skipped.
static IOReturn hostIssue (const UfsSlot &slot, uint32_t direction, uint32_t dataBytes, uint32_t timeoutUs, uint64_t *deadline,
                           uint32_t *ocs, const UfsPrd *prd = nullptr, unsigned prds = 0, const void *buffer = nullptr,
                           bool dataSynced = false, bool poison = true)
{
  *ocs = 15;
  if (prds > kMaxPrds || (prds && !buffer && !dataSynced) || (dataSynced && (!prds || buffer || direction != 2)) ||
      (dataSynced && !prd))
    return kIOReturnBadArgument;
  if (!timeoutUs || dataBytes > (prds ? kXferMax : kDataMax) || (dataBytes & 3) ||
      (dataBytes ? (direction != 1 && direction != 2) : direction != 0)) return kIOReturnBadArgument;
  // The error handler's own commands run on its reserved slot, ringing raw and polling: a single failed attempt
  // is the handler's to weigh (finishRecovery decides at the end), not a quarantined transport, so they neither
  // poison the controller nor ride the engine the reset is restarting. Non-quarantining RPMB commands (poison=false)
  // also stay off the async engine so an RPMB timeout isolates only its slot instead of resetting/quarantining root.
  const bool recoverOwner = hostRecoverOwner ();
  const bool asyncOwned = !recoverOwner && poison && hostAsyncOwned ();
  const bool mayPoison = poison && !recoverOwner;
  if (gHost.poisoned && !recoverOwner) return kIOReturnNotReady;
  if (!asyncOwned) {
    if (read32 (gHost.hc, 0x58) & slot.bit) {
      if (mayPoison) {
        gHost.poisoned = true;
        gHost.ready = false;
      }
      return recordCommandTransport (poison, kIOReturnBusy, *ocs);
    }
    if (read32 (gHost.hc, 0x20) & kUfsFatalStatus) {
      if (mayPoison) {
        gHost.poisoned = true;
        gHost.ready = false;
      }
      return recordCommandTransport (poison, kIOReturnIOError, *ocs);
    }
  }
  UfsRootDiagnostics &diag = poison ? gRootDiagnostic : gRpmbDiagnostic;
  diag.command.increment ();
  diag.type = slot.ucd[0];
  diag.lun = slot.ucd[2];
  diag.opcode = slot.ucd[slot.ucd[0] == 1 ? 16 : 12];
  diag.scsi = 0xffff;
  diag.response = 0;
  diag.protocol = 0;
  diag.residual = 0;
  diag.sense = 0;
  if (!hostPrepareCommand (slot, direction, dataBytes, prd, prds, buffer, dataSynced,
                           hostInterruptMode () && !recoverOwner && poison))
    return kIOReturnBadArgument;
  clock_interval_to_deadline (timeoutUs, kMicrosecondScale, deadline);
  if (asyncOwned) {
    hostCpuQosBegin ();
    if (hostAsyncSubmitDirect (slot, *deadline)) {
      hostPerfDepth (1);
      return kIOReturnSuccess;
    }
    hostCpuQosEnd ();
    return recordCommandTransport (poison, kIOReturnNotReady, *ocs);
  }
  if (!hostInterruptMode () || recoverOwner) hostWrite (0x20, 1);  // Acknowledge completion only; preserve error evidence. With interrupts the handler does -- except the handler's own polled command, which clears UTRCS before ringing raw.
  __atomic_or_fetch (&gOutstanding, slot.bit, __ATOMIC_RELEASE);
  hostWrite (0x58, slot.bit);
  hostPerfDepth (1);
  return kIOReturnSuccess;
}

// *live (when given): set when this command was rung and did not complete (a timeout or a transfer error): the controller may still
// own its data pages. The only such case; a refusal before the doorbell or a completed command with a bad response leaves it false.
static IOReturn hostAwait (const UfsSlot &slot, uint32_t dataBytes, uint64_t deadline, uint32_t *ocs, const void *buffer = nullptr,
                           bool dataSynced = false, bool *live = nullptr, bool poison = true)
{
  const uint64_t deviceStart = hostPerfNow ();
  UfsRootDiagnostics &diag = poison ? gRootDiagnostic : gRpmbDiagnostic;
  bool asyncDone = false;
  if (poison && !hostRecoverOwner () && hostInterruptMode ()) {
    // The engine's direct-wait completion: the interrupt woke this thread (or the engine's failure verdict
    // arrived); the cache maintenance below runs here, in the waiting thread, never in the interrupt.
    IOReturn asyncResult = kIOReturnIOError;
    bool asyncLive = false;
    if (hostAsyncWaitDirect (slot, deadline, ocs, &asyncResult, &asyncLive)) {
      asyncDone = true;
      hostCpuQosEnd ();
      hostPerfDepth (-1);
      hostPerfSpan (kUfsPerfDevice, deviceStart, dataBytes);
      if (asyncResult != kIOReturnSuccess) {
        if (live) *live = asyncLive;
        return recordCommandTransport (poison, asyncResult, *ocs);
      }
    }
  }
  if (!asyncDone) {
    HardwareTransferPort port = { slot, deadline, 0 };
    UfsTransferPoll state;
    UfsTransferEnd end = pollUfsTransfer (port, state);
    hostPerfDepth (-1);
    hostPerfSpan (kUfsPerfDevice, deviceStart, dataBytes);
    if (end == UfsTransferEnd::Completed) __atomic_and_fetch (&gOutstanding, ~slot.bit, __ATOMIC_RELEASE);
    diag.polls = state.polls;
    diag.dbSeen = state.doorbellSeen;
    diag.isSeen = state.interruptSeen;
    *ocs = state.ocs;
    if (end != UfsTransferEnd::Completed) {
      // No cancel/reset/retry: the controller may still own the buffer, even
      // with DB=0. Keep it allocated and prohibit all subsequent CPU writes. The error handler's own command is
      // the handler's to weigh (finishRecovery decides), so a single failed attempt does not quarantine it.
      if (live) *live = true;
      if (poison && !hostRecoverOwner ()) {
        gHost.poisoned = true;
        gHost.ready = false;
      }
      return recordCommandTransport (poison, end == UfsTransferEnd::Timeout ? kIOReturnTimeout : kIOReturnIOError, *ocs);
    }
  }
  if (gUfsCoherent) {
    ufsDmaRmb ();
  } else {
    cacheInvalidate (slot.ucd, kPrdtOffset);
    if (dataBytes && !dataSynced) {
      const uint64_t invalidateStart = hostPerfNow ();
      cacheInvalidate (buffer ? buffer : slot.data, dataBytes);
      hostPerfSpan (kUfsPerfInval, invalidateStart, dataBytes);
    }
  }
  diag.response = loadBe32 (slot.ucd + kRspOffset);
  return recordCommandTransport (poison, *ocs == 0 ? kIOReturnSuccess : kIOReturnIOError, *ocs);
}

static IOReturn hostSubmit (const UfsSlot &slot, uint32_t direction, uint32_t dataBytes, uint32_t timeoutUs, uint32_t *ocs)
{
  uint64_t deadline = 0;
  IOReturn result = hostIssue (slot, direction, dataBytes, timeoutUs, &deadline, ocs);
  return result != kIOReturnSuccess ? result : hostAwait (slot, dataBytes, deadline, ocs);
}

static bool hostClearUcd (const UfsSlot &slot, bool poison = true)
{
  if (gHost.poisoned) return false;
  // Check before touching the command/response area, not just before ringing.
  if (read32 (gHost.hc, 0x58) & slot.bit) {
    if (poison) {
      gHost.poisoned = true;
      gHost.ready = false;
    }
    recordCommandTransport (poison, kIOReturnBusy, 15);
    return false;
  }
  if (read32 (gHost.hc, 0x20) & kUfsFatalStatus) {
    if (poison) {
      gHost.poisoned = true;
      gHost.ready = false;
    }
    recordCommandTransport (poison, kIOReturnIOError, 15);
    return false;
  }
  uint32_t *words = reinterpret_cast<uint32_t *> (slot.ucd);
  for (unsigned index = 0; index < (kPrdtOffset + 16) / 4; index++) {
    words[index] = 0;
  }
  return true;
}

static IOReturn hostProtocolError (uint32_t reason)
{
  gRootDiagnostic.protocol = reason;
  gHost.ready = false;
  gHost.poisoned = true;
  // Response validation runs only after a successful transfer (OCS zero).
  return recordTransport (kIOReturnIOError, 0);
}

// Validate a completed response before interpreting zero-filled status bytes.
// Protocol codes: 1 type, 2 task tag, 3 LUN, 4 length/EHS, 5 query echo,
// 6 short/overrun transfer, 7 nonzero NOP result.
static IOReturn hostResponseHeader (const UfsSlot &slot, uint8_t type, uint8_t lun, uint8_t tag)
{
  const uint8_t *rsp = slot.ucd + kRspOffset;
  if (rsp[0] != type) return hostProtocolError (1);
  if (rsp[3] != tag) return hostProtocolError (2);
  if (rsp[2] != lun) return hostProtocolError (3);
  unsigned length = (unsigned (rsp[10]) << 8) | rsp[11];
  if (rsp[8] || length > 512 - 32) return hostProtocolError (4);
  return kIOReturnSuccess;
}

// Bring-up commands (NOP, query, the wake-up SCSI commands) run on slot 0 before any other command can start;
// the error handler's own commands run on the reserved slot (gSlotCount - 1) so taken-back business descriptors
// in slots 0..gSlotCount-2 stay untouched for prepareRequeue.
static UfsSlot hostControlSlot (void);

static IOReturn hostNop (void)
{
  const UfsSlot slot = hostControlSlot ();
  if (!hostClearUcd (slot)) return kIOReturnNotReady;
  slot.ucd[3] = 1;
  uint32_t ocs = 15;
  IOReturn result = hostSubmit (slot, 0, 0, 200000, &ocs);
  if (result != kIOReturnSuccess) return result;
  result = hostResponseHeader (slot, 0x20, 0, 1);
  if (result != kIOReturnSuccess) return result;
  const uint8_t *rsp = slot.ucd + kRspOffset;
  if (rsp[10] || rsp[11]) return hostProtocolError (4);
  if (rsp[6] || rsp[7]) return hostProtocolError (7);
  return kIOReturnSuccess;
}

// Run a SCSI command. direction 0: no data, 1: host -> device from the DMA data area (already filled by the caller), 2: device
// -> host into the DMA data area. Callers other than hostWrite4k never pass direction 1.
// The task tag is the slot's request list entry, unique among the commands in flight. hostScsiIssue builds and rings the command,
// hostScsiAwait waits for it and checks its response; hostScsiDir runs both.
static IOReturn hostScsiIssue (const UfsSlot &slot, uint8_t lun, const uint8_t *cdb, unsigned cdbLength, unsigned direction,
                               uint32_t dataBytes, uint32_t timeoutUs, uint64_t *deadline, uint32_t *scsiStatus,
                               const UfsPrd *prd = nullptr, unsigned prds = 0, const void *buffer = nullptr, bool dataSynced = false,
                               bool poison = true)
{
  *scsiStatus = 0xffff;
  if (!cdb || !cdbLength || cdbLength > 16 || dataBytes > (prds ? kXferMax : kDataMax) || direction > 2 ||
      (dataBytes & 3) || (dataBytes ? !direction : direction)) return kIOReturnBadArgument;
  if (!hostClearUcd (slot, poison)) return kIOReturnNotReady;
  uint8_t *ucd = slot.ucd;
  const uint8_t tag = static_cast<uint8_t> (slot.entry);
  ucd[0] = 0x01;                      // COMMAND UPIU
  ucd[1] = direction == 2 ? 0x40 : direction == 1 ? 0x20 : 0x00;   // R: data in, W: data out
  ucd[2] = lun;
  ucd[3] = tag;
  putBe32 (ucd + 12, dataBytes);
  for (unsigned index = 0; index < cdbLength; index++) {
    ucd[16 + index] = cdb[index];
  }
  uint32_t ocs = 0xf;
  return hostIssue (slot, direction ? direction : 0U, dataBytes, timeoutUs, deadline, &ocs, prd, prds, buffer, dataSynced, poison);
}

static IOReturn hostScsiAwait (const UfsSlot &slot, uint8_t lun, uint32_t dataBytes, uint64_t deadline, uint32_t *scsiStatus,
                               const void *buffer = nullptr, bool dataSynced = false, bool *live = nullptr)
{
  *scsiStatus = 0xffff;
  uint32_t ocs = 0xf;
  IOReturn status = hostAwait (slot, dataBytes, deadline, &ocs, buffer, dataSynced, live);
  if (status != kIOReturnSuccess) return status;
  const uint8_t tag = static_cast<uint8_t> (slot.entry);
  status = hostResponseHeader (slot, 0x21, lun, tag);
  if (status != kIOReturnSuccess) return status;
  const uint8_t *rsp = slot.ucd + kRspOffset;
  *scsiStatus = (uint32_t (rsp[6]) << 8) | rsp[7];
  gRootDiagnostic.scsi = *scsiStatus;
  const uint32_t residual = loadBe32 (rsp + 12);
  gRootDiagnostic.residual = residual;
  unsigned length = (unsigned (rsp[10]) << 8) | rsp[11];
  if (length) {
    unsigned senseLength = (unsigned (rsp[32]) << 8) | rsp[33];
    if (length < 2 || senseLength > length - 2) return hostProtocolError (4);
    const uint8_t *sense = rsp + 34;
    if (senseLength >= 14 && ((sense[0] & 0x7f) == 0x70 || (sense[0] & 0x7f) == 0x71))
      gRootDiagnostic.sense = (uint32_t (sense[2] & 15) << 16) | (uint32_t (sense[12]) << 8) | sense[13];
    else if (senseLength >= 4 && ((sense[0] & 0x7f) == 0x72 || (sense[0] & 0x7f) == 0x73))
      gRootDiagnostic.sense = (uint32_t (sense[1] & 15) << 16) | (uint32_t (sense[2]) << 8) | sense[3];
  }
  if (!*scsiStatus && ((rsp[1] & 0x60) || residual)) return hostProtocolError (6);
  IOReturn result = *scsiStatus == 0 ? kIOReturnSuccess : kIOReturnNotReady;
  gRootDiagnostic.result = static_cast<uint32_t> (result);
  return result;
}

static IOReturn hostScsiDir (const UfsSlot &slot, uint8_t lun, const uint8_t *cdb, unsigned cdbLength, unsigned direction,
                             uint32_t dataBytes, uint32_t timeoutUs, uint32_t *scsiStatus,
                             const UfsPrd *prd = nullptr, unsigned prds = 0, const void *buffer = nullptr, bool dataSynced = false,
                             bool *live = nullptr)
{
  uint64_t deadline = 0;
  IOReturn status = hostScsiIssue (slot, lun, cdb, cdbLength, direction, dataBytes, timeoutUs, &deadline, scsiStatus, prd, prds, buffer,
                                   dataSynced);
  return status != kIOReturnSuccess ? status : hostScsiAwait (slot, lun, dataBytes, deadline, scsiStatus, prds ? buffer : nullptr,
                                                              dataSynced, live);
}

// The original read-only entry point: data, when present, always flows device -> host.
static IOReturn hostScsi (uint8_t lun, const uint8_t *cdb, unsigned cdbLength, bool toHost, uint32_t dataBytes,
                          uint32_t timeoutUs, uint32_t *scsiStatus)
{
  if (dataBytes && !toHost) { *scsiStatus = 0xffff; return kIOReturnBadArgument; }
  return hostScsiDir (hostControlSlot (), lun, cdb, cdbLength, dataBytes ? 2U : 0U, dataBytes, timeoutUs, scsiStatus);
}

// Query request on slot 0 at bring-up (or the reserved recovery slot for hostRecoverOwner). Opcodes 0x03 READ ATTRIBUTE / 0x05 READ FLAG as a standard
// read request (function 0x01); UniXNU-piano 2026-11-25: 0x06 SET FLAG / 0x07 CLEAR FLAG as a standard write request (function
// 0x81, as Linux ufshcd_query_flag) and the index field (RootDevice.h). Returns the value field (a flag: its value byte). A
// response code other than 0 (an IDN the device does not have, a flag it refuses) is kIOReturnError and leaves the transport as
// it was; a malformed response quarantines it as every other command does.
static IOReturn hostQuery (uint8_t opcode, uint8_t idn, uint8_t index, uint32_t *value)
{
  const bool write = opcode == 6 || opcode == 7;
  if (!value || (opcode != 3 && opcode != 5 && !write)) return kIOReturnBadArgument;
  const UfsSlot slot = hostControlSlot ();
  if (!hostClearUcd (slot)) return kIOReturnNotReady;
  uint8_t *ucd = slot.ucd;
  ucd[0] = 0x16;                      // QUERY REQUEST
  ucd[3] = 1;
  ucd[5] = write ? 0x81 : 0x01;       // standard write / read request (header dword 1, byte 1)
  ucd[12] = opcode;
  ucd[13] = idn;
  ucd[14] = index;
  uint32_t ocs = 0xf;
  IOReturn status = hostSubmit (slot, 0, 0, 200000, &ocs);
  if (status != kIOReturnSuccess) {
    return status;
  }
  status = hostResponseHeader (slot, 0x36, 0, 1);
  if (status != kIOReturnSuccess) return status;
  const uint8_t *rsp = ucd + kRspOffset;
  if (rsp[10] || rsp[11]) return hostProtocolError (4);
  if (rsp[12] != opcode || rsp[13] != idn || rsp[14] != index || rsp[15]) return hostProtocolError (5);
  if (rsp[6] != 0) {
    gRootDiagnostic.result = static_cast<uint32_t> (kIOReturnError);
    return kIOReturnError;
  }
  *value = loadBe32 (rsp + 20);
  return kIOReturnSuccess;
}

// The original read-only entry point (index 0).
static IOReturn hostQueryRead (uint8_t opcode, uint8_t idn, uint32_t *value)
{
  if (opcode != 3 && opcode != 5) return kIOReturnBadArgument;
  return hostQuery (opcode, idn, 0, value);
}

// ---- Command slots ------------------------------------------------------------------------------------------------
// gSlotCount slots exist (hostSlotsInit: what the DMA region and the request list hold). With more than one, the last is kept for
// the panic path, which must not wait, and the others form the pool that block I/O takes a slot from for one command.
static unsigned gSlotCount = 1;
static uint32_t gSlotFree = 1;
static IOLock *gSlotLock = nullptr;
static UfsSlot hostControlSlot (void)
{
  return (gSlotCount > 1 && hostRecoverOwner ()) ? ufsSlot (gSlotCount - 1) : ufsSlot (0);
}
// Pool statistics (under gSlotLock): slots taken now, the most taken at once, takes that had to wait for a slot.
static uint32_t gSlotsBusy = 0, gSlotsPeak = 0;
static uint64_t gSlotWaits = 0;
// With the pool empty, takers queue in arrival order. On a one-slot host an eligible
// queued Data read may pass the head at a command boundary, at most once per head.
struct UfsSlotWaiter { UfsSlotWaiter *next; int slot; bool preferred, bypassed; };
static UfsSlotWaiter *gSlotWaitHead = nullptr, *gSlotWaitTail = nullptr;
static unsigned gSlotPreferred = 0;
// Set once by the panic path (native_ufs_log_panic). The CPUs that still run may hold a slot forever, so with one slot it is tried for
// 200 ms and then used anyway. Commands only poll (TransferPoll.h), so they also run with interrupts masked.
static UfsAtomicField<bool> gHostPanic;
// UniXNU-piano: the queue hold of a system sleep (RootPower.h, native-ufs-suspend=1; under gSlotLock). While it is set no command
// takes a slot: a taker waits (counted in gHoldWaits) until the link is back and the hold released, so nothing reaches the
// controller with the link in Hibern8. The panic path does not wait. Never set without native-ufs-suspend=1.
static bool gHostHeld = false;
static uint64_t gHoldWaits = 0;

static void hostSlotsInit (unsigned count, IOLock *lock)
{
  gSlotCount = count < 1 ? 1 : count > kSlots ? kSlots : count;
  gSlotFree = gSlotCount > 1 ? (1U << (gSlotCount - 1)) - 1 : 1;
  gSlotLock = lock;
}

// Returns the slot to use; *pooled says whether it must be given back.
static UfsSlot hostSlotTake (bool *pooled, bool preferRead = false)
{
  *pooled = false;
  if (gHostPanic) {
    if (gSlotCount > 1) return ufsSlot (gSlotCount - 1);
    for (unsigned tries = 0; tries < 200000; tries++) {
      if (IOLockTryLock (gSlotLock)) {
        const bool free = gSlotFree & 1;
        if (free) gSlotFree = 0;
        IOLockUnlock (gSlotLock);
        if (free) { *pooled = true; break; }
      }
      IODelay (1);
    }
    return ufsSlot (0);
  }
  // The error handler's own commands take the reserved slot (not the business pool, not blocked by the sleep
  // hold): the reset's transfers never wait on a pool the recovery has every slot held.
  if (gSlotCount > 1 && hostRecoverOwner ()) return ufsSlot (gSlotCount - 1);   // *pooled stays false
  IOLockLock (gSlotLock);
  while (gHostHeld) {
    ++gHoldWaits;
    IOLockSleep (gSlotLock, &gHostHeld, THREAD_UNINT);
  }
  unsigned index;
  if (gSlotFree) {
    index = static_cast<unsigned> (__builtin_ctz (gSlotFree));
    gSlotFree &= ~(1U << index);
  } else {
    ++gSlotWaits;
    UfsSlotWaiter waiter = { nullptr, -1, preferRead && gSlotCount == 1, false };
    if (waiter.preferred) ++gSlotPreferred;
    if (gSlotWaitTail) gSlotWaitTail->next = &waiter; else gSlotWaitHead = &waiter;
    gSlotWaitTail = &waiter;
    while (waiter.slot < 0) IOLockSleep (gSlotLock, &waiter, THREAD_UNINT);
    index = static_cast<unsigned> (waiter.slot);
  }
  if (++gSlotsBusy > gSlotsPeak) gSlotsPeak = gSlotsBusy;
  IOLockUnlock (gSlotLock);
  *pooled = true;
  return ufsSlot (index);
}

static void hostSlotGive (const UfsSlot &slot, bool pooled)
{
  if (!pooled) return;
  if (gHostPanic) { gSlotFree |= 1U << slot.index; return; }   // no sleeper wakes in a panic
  IOLockLock (gSlotLock);
  --gSlotsBusy;
  if (UfsSlotWaiter *waiter = gSlotWaitHead) {
    UfsSlotWaiter *previous = nullptr;
    if (gSlotPreferred && !waiter->preferred && !waiter->bypassed) {
      for (auto *it = waiter; it->next; it = it->next) {
        if (!it->next->preferred) continue;
        waiter->bypassed = true;
        previous = it;
        waiter = it->next;
        break;
      }
    }
    if (previous) previous->next = waiter->next; else gSlotWaitHead = waiter->next;
    if (gSlotWaitTail == waiter) gSlotWaitTail = previous;
    if (waiter->preferred) --gSlotPreferred;
    waiter->slot = static_cast<int> (slot.index);
    IOLockWakeup (gSlotLock, waiter, true);
  } else {
    gSlotFree |= 1U << slot.index;
  }
  IOLockUnlock (gSlotLock);
}

// The async path's non-blocking take: -1 when the pool is empty or the sleep hold is up (the caller falls back
// or reports; nothing waits here). The slot comes back with hostSlotGive, from the delivery context.
static int hostSlotTryTake ()
{
  IOLockLock (gSlotLock);
  const int index = gHostHeld || !gSlotFree ? -1 : static_cast<int> (__builtin_ctz (gSlotFree));
  if (index >= 0) {
    gSlotFree &= ~(1U << index);
    if (++gSlotsBusy > gSlotsPeak) gSlotsPeak = gSlotsBusy;
  }
  IOLockUnlock (gSlotLock);
  return index;
}

// The batch path's non-blocking take: all `wanted` slots or none (outSlots receives their indices; nothing waits
// here, and a batch never cuts the queue of takers that is already waiting). The reserved recovery slot is not in
// gSlotFree. The slots come back with hostSlotGive, from the delivery context.
static bool hostSlotTryTakeBatch (unsigned wanted, unsigned *outSlots)
{
  if (!wanted) return false;
  IOLockLock (gSlotLock);
  const unsigned available = gHostHeld || gSlotWaitHead ? 0 : gSlotFree;
  if (static_cast<unsigned> (__builtin_popcount (available)) < wanted) {
    IOLockUnlock (gSlotLock);
    return false;
  }
  unsigned freeMask = available;
  for (unsigned i = 0; i < wanted; ++i) {
    const unsigned index = static_cast<unsigned> (__builtin_ctz (freeMask));
    outSlots[i] = index;
    freeMask &= ~(1U << index);
  }
  gSlotFree = freeMask;
  gSlotsBusy += wanted;
  if (gSlotsBusy > gSlotsPeak) gSlotsPeak = gSlotsBusy;
  IOLockUnlock (gSlotLock);
  return true;
}

// A command the device refused for now: BUSY (0x08) or TASK SET FULL (0x28), as when more commands are queued than it accepts. It is
// sent again after a short pause, up to kBusyRetries times; any other status is final.
static constexpr unsigned kBusyRetries = 50;
static bool hostRetryable (IOReturn status, uint32_t scsi, unsigned attempt)
{
  if (status != kIOReturnNotReady || (scsi != 0x08 && scsi != 0x28) || attempt >= kBusyRetries) return false;
  IODelay (attempt < 4 ? 50U << attempt : 1000U);
  return true;
}

// The PRDT of a buffer for zero copy: its pages' DMA addresses (hostDmaAddress, supplied by the port; 0 = not reachable), adjacent
// pages merged, written straight into the command descriptor's table when one is given (no caller stack array). 0 when the buffer
// does not qualify (not page aligned, a partial page, longer than kXferMax, an unreachable page, more than kMaxPrds entries): the
// caller then uses the slot's data area. A null table counts and validates only.
static unsigned hostBuildPrdsToTable (const void *buffer, uint64_t bytes, uint32_t *table)
{
  if (!gZeroCopy || (reinterpret_cast<uintptr_t> (buffer) & 4095) || !bytes || (bytes & 4095) || bytes > kXferMax) return 0;
  unsigned count = 0;
  uint64_t previous = 0, previousBytes = 0;
  for (uint64_t at = 0; at < bytes; at += 4096) {
    const uint64_t address = hostDmaAddress (static_cast<const uint8_t *> (buffer) + at);
    if (!address || (address & 4095)) return 0;
    if (count && previous + previousBytes == address && previousBytes + 4096 <= kPrdMax) {
      previousBytes += 4096;
      if (table) table[4 * (count - 1) + 3] = static_cast<uint32_t> (previousBytes - 1);
    } else {
      if (count == kMaxPrds) return 0;
      if (table) {
        table[4 * count] = static_cast<uint32_t> (address);
        table[4 * count + 1] = static_cast<uint32_t> (address >> 32);
        table[4 * count + 2] = 0;
        table[4 * count + 3] = 4095;
      }
      previous = address;
      previousBytes = 4096;
      ++count;
    }
  }
  return count;
}

// Read `blocks` 4096-byte blocks of LUN `lun` starting at `lba` into dst: one command of up to kXferMax straight into dst when it
// qualifies for zero copy, else commands of up to kDataMax through the slot's data area. Iterative, not recursive: no caller stack
// table; a chunk that was rung and did not complete ORs the caller's live flag in (the entry reset happens once, never per chunk).
static IOReturn hostRead4k (uint8_t lun, uint64_t lba, uint32_t blocks, void *dst, bool *live = nullptr, bool preferRead = false)
{
  if (live) *live = false;
  if (!gHost.ready || !dst || !blocks || lba > 0xffffffffULL - (blocks - 1)) {
    return kIOReturnBadArgument;
  }
  // Only callers that can quarantine their buffer may lend it to the controller.
  uint32_t done = 0;
  while (done < blocks) {
    uint32_t rem = blocks - done;
    uint32_t chunk = rem > kXferMax / 4096 ? kXferMax / 4096 : rem;
    uint8_t *curDst = static_cast<uint8_t *> (dst) + uint64_t (done) * 4096;
    unsigned prds = live ? hostBuildPrdsToTable (curDst, uint64_t (chunk) * 4096, nullptr) : 0;
    if (!prds && chunk > kDataMax / 4096) {
      // Beyond one command's data area: pieces of kDataMax through it (each still tried for zero copy).
      chunk = kDataMax / 4096;
      prds = live ? hostBuildPrdsToTable (curDst, uint64_t (chunk) * 4096, nullptr) : 0;
    }
    bool pooled;
    const uint64_t takeStart = hostPerfNow ();
    const UfsSlot slot = hostSlotTake (&pooled, preferRead);
    hostPerfSpan (kUfsPerfTake, takeStart, 0);
    const uint64_t commandStart = hostPerfNow ();
    gRootDiagnostic.lba = lba + done;
    uint8_t cdb[10] = { 0x28, 0, uint8_t ((lba + done) >> 24), uint8_t ((lba + done) >> 16), uint8_t ((lba + done) >> 8),
                        uint8_t (lba + done), 0, uint8_t (chunk >> 8), uint8_t (chunk), 0 };
    uint32_t scsi = 0;
    bool chunkLive = false;
    IOReturn status;
    for (unsigned attempt = 0;; ++attempt) {
      status = hostScsiDir (slot, lun, cdb, 10, 2, chunk * 4096U, 1000000, &scsi, nullptr, prds, prds ? curDst : nullptr, false,
                            prds ? &chunkLive : nullptr);
      if (!hostRetryable (status, scsi, attempt)) break;
    }
    if (live && chunkLive) *live = true;
    if (status == kIOReturnSuccess && !prds) {
      const uint64_t copyStart = hostPerfNow ();
      memcpy (curDst, slot.data, chunk * 4096U);
      hostPerfSpan (kUfsPerfSlotCopy, copyStart, chunk * 4096U);
    }
    hostSlotGive (slot, pooled);
    hostPerfSpan (prds ? kUfsPerfCommandZc : kUfsPerfCommand, commandStart, chunk * 4096U);
    if (status != kIOReturnSuccess) return status;
    done += chunk;
  }
  return kIOReturnSuccess;
}

// UniXNU-piano, native-ufs-direct=1: a window read DMAs straight into the client's pages. hostPrdsFromSegments builds the PRDT of
// `bytes` at `offset` of a client buffer from its physical segments (segments(at, &length): the address of byte `at` and how many bytes
// follow contiguously; 0: none). It qualifies only when every segment starts on a page and every piece is whole pages (so the caller's
// cache maintenance never shares a line with other data), every address is below `limit` (the stream's reach) and the table fits
// kMaxPrds entries of at most kPrdMax; 0 otherwise (the caller then reads through its bounce). Adjacent segments merge.
template <class Segments>
static unsigned hostPrdsFromSegments (Segments &segments, uint64_t offset, uint64_t bytes, UfsPrd *prd, uint64_t limit)
{
  if (!bytes || (bytes & 4095) || bytes > kXferMax) return 0;
  unsigned count = 0;
  for (uint64_t at = 0; at < bytes;) {
    uint64_t length = 0;
    const uint64_t address = segments (offset + at, &length);
    if (!address || (address & 4095) || length < 4096) return 0;
    if (length > bytes - at) length = bytes - at;
    if ((length & 4095) || address >= limit || limit - address < length) return 0;
    for (uint64_t done = 0; done < length;) {
      const uint64_t piece = length - done;
      if (count && prd[count - 1].addr + prd[count - 1].bytes == address + done && prd[count - 1].bytes < kPrdMax) {
        const uint64_t room = kPrdMax - prd[count - 1].bytes, take = piece < room ? piece : room;
        prd[count - 1].bytes += static_cast<uint32_t> (take);
        done += take;
      } else {
        if (count == kMaxPrds) return 0;
        const uint64_t take = piece < kPrdMax ? piece : kPrdMax;
        prd[count].addr = address + done;
        prd[count].bytes = static_cast<uint32_t> (take);
        ++count;
        done += take;
      }
    }
    at += length;
  }
  return count;
}

// READ(10) of `blocks` 4096-byte blocks into the physical pages of `prd` (hostPrdsFromSegments): one command, busy retries as
// hostRead4k. The caller cleans the pages before and invalidates them after (dataSynced); nothing is copied.
// *live (when given): set when the read's own command was rung and did not complete (hostAwait): its pages may still be the
// controller's (review H1, 2026-11-14: only then may a caller hold them).
static IOReturn hostReadPrd (uint8_t lun, uint64_t lba, uint32_t blocks, const UfsPrd *prd, unsigned prds, bool *live)
{
  if (live) *live = false;
  if (!gHost.ready || !live || !prd || !prds || prds > kMaxPrds || !blocks || blocks > kXferMax / 4096 || lba > 0xffffffffULL - (blocks - 1))
    return kIOReturnBadArgument;
  uint64_t sum = 0;
  for (unsigned i = 0; i < prds; ++i) sum += prd[i].bytes;
  if (sum != uint64_t (blocks) * 4096) return kIOReturnBadArgument;
  bool pooled;
  const uint64_t takeStart = hostPerfNow ();
  const UfsSlot slot = hostSlotTake (&pooled);
  hostPerfSpan (kUfsPerfTake, takeStart, 0);
  const uint64_t commandStart = hostPerfNow ();
  gRootDiagnostic.lba = lba;
  uint8_t cdb[10] = { 0x28, 0, uint8_t (lba >> 24), uint8_t (lba >> 16), uint8_t (lba >> 8), uint8_t (lba),
                      0, uint8_t (blocks >> 8), uint8_t (blocks), 0 };
  uint32_t scsi = 0;
  IOReturn status;
  for (unsigned attempt = 0;; ++attempt) {
    status = hostScsiDir (slot, lun, cdb, 10, 2, blocks * 4096U, 1000000, &scsi, prd, prds, nullptr, true, live);
    if (!hostRetryable (status, scsi, attempt)) break;
  }
  hostSlotGive (slot, pooled);
  hostPerfSpan (kUfsPerfCommandDirect, commandStart, blocks * 4096U);
  return status;
}

// ---- Persistent store and log windows ------------------------------------------------------------------------------
// The only place this driver writes. At most two windows of 4096-byte LBAs on LUN 0 (the Data store and the diagnostic log),
// each opened once by its integration after it has proved that the window lies inside the userdata partition and clear of the
// root image; every write is checked against them again here, so nothing outside them can be written even if a caller is wrong.
static bool gStoreOpen = false, gLogOpen = false;
static uint64_t gStoreFirst = 0, gStoreBlocks = 0, gLogFirst = 0, gLogBlocks = 0;

static bool hostLogOpen (uint64_t first, uint64_t blocks)
{
  if (gLogOpen || !blocks || first > 0xffffffffULL || blocks > 0xffffffffULL - first) return false;
  if (gStoreOpen && first < gStoreFirst + gStoreBlocks && gStoreFirst < first + blocks) return false;
  gLogFirst = first;
  gLogBlocks = blocks;
  gLogOpen = true;
  return true;
}

#if defined(NATIVE_UFS_UNVERIFIED_ROOT) && NATIVE_UFS_UNVERIFIED_ROOT
// UniXNU-piano development build: the root windows are written in place, as k27's virtio disks are in the VM.
struct UfsDevWritable { uint64_t first, blocks; };
static UfsDevWritable gDevWritable[4];
static unsigned gDevWritableCount = 0;
static bool hostDevWritableOpen (uint64_t first, uint64_t blocks)
{
  if (gDevWritableCount >= 4 || !blocks || first > 0xffffffffULL || blocks > 0xffffffffULL - first) return false;
  gDevWritable[gDevWritableCount++] = { first, blocks };
  return true;
}
#endif

static bool hostInWindow (uint64_t lba, uint32_t blocks)
{
#if defined(NATIVE_UFS_UNVERIFIED_ROOT) && NATIVE_UFS_UNVERIFIED_ROOT
  for (unsigned i = 0; i < gDevWritableCount; ++i)
    if (lba >= gDevWritable[i].first && lba - gDevWritable[i].first < gDevWritable[i].blocks &&
        blocks <= gDevWritable[i].blocks - (lba - gDevWritable[i].first)) return true;
#endif
  if (gStoreOpen && lba >= gStoreFirst && lba - gStoreFirst < gStoreBlocks && blocks <= gStoreBlocks - (lba - gStoreFirst)) return true;
  return gLogOpen && lba >= gLogFirst && lba - gLogFirst < gLogBlocks && blocks <= gLogBlocks - (lba - gLogFirst);
}

static bool hostStoreOpen (uint64_t first, uint64_t blocks)
{
  if (gStoreOpen || !blocks || first > 0xffffffffULL || blocks > 0xffffffffULL - first) return false;
  if (gLogOpen && first < gLogFirst + gLogBlocks && gLogFirst < first + blocks) return false;
  gStoreFirst = first;
  gStoreBlocks = blocks;
  gStoreOpen = true;
  return true;
}

// WRITE(10) of `blocks` 4096-byte blocks from src to lba on LUN 0; the range must lie inside one open window. Iterative, not
// recursive: chunks of up to kXferMax zero copy when the caller's buffer qualifies, else of up to kDataMax through the slot's data
// area; a chunk that was rung and did not complete ORs the caller's live flag in (the entry reset happens once, never per chunk).
static IOReturn hostWrite4k (uint8_t lun, uint64_t lba, uint32_t blocks, const void *src, bool fua = false, bool *live = nullptr)
{
  if (live) *live = false;
  if (!gHost.ready || !src || !blocks || lun != 0 || lba > 0xffffffffULL - (blocks - 1) || !hostInWindow (lba, blocks)) {
    return kIOReturnBadArgument;
  }
  uint32_t done = 0;
  while (done < blocks) {
    uint32_t rem = blocks - done;
    uint32_t chunk = rem > kXferMax / 4096 ? kXferMax / 4096 : rem;
    const uint8_t *curSrc = static_cast<const uint8_t *> (src) + uint64_t (done) * 4096;
    unsigned prds = live ? hostBuildPrdsToTable (curSrc, uint64_t (chunk) * 4096, nullptr) : 0;
    if (!prds && chunk > kDataMax / 4096) {
      chunk = kDataMax / 4096;
      prds = live ? hostBuildPrdsToTable (curSrc, uint64_t (chunk) * 4096, nullptr) : 0;
    }
    bool pooled;
    const UfsSlot slot = hostSlotTake (&pooled);
    gRootDiagnostic.lba = lba + done;
    if (!prds) {
      // The transport may have been quarantined while this writer waited.
      if (!hostClearUcd (slot)) {
        hostSlotGive (slot, pooled);
        return kIOReturnNotReady;
      }
      memcpy (slot.data, curSrc, chunk * 4096U);
    }
    uint8_t cdb[10] = { 0x2a, uint8_t (fua ? 0x08 : 0), uint8_t ((lba + done) >> 24), uint8_t ((lba + done) >> 16),
                        uint8_t ((lba + done) >> 8), uint8_t (lba + done), 0, uint8_t (chunk >> 8), uint8_t (chunk), 0 };
    uint32_t scsi = 0;
    bool chunkLive = false;
    IOReturn status;
    for (unsigned attempt = 0;; ++attempt) {
      status = hostScsiDir (slot, 0, cdb, 10, 1, chunk * 4096U, 2000000, &scsi, nullptr, prds, prds ? curSrc : nullptr, false,
                            prds ? &chunkLive : nullptr);
      if (!hostRetryable (status, scsi, attempt)) break;
    }
    if (live && chunkLive) *live = true;
    hostSlotGive (slot, pooled);
    if (status != kIOReturnSuccess) return status;
    done += chunk;
  }
  return kIOReturnSuccess;
}

// Whether any window of LUN 0 takes writes (the store, the log, the development build's root windows): what a cache sync is for.
static bool hostAnyWritable (void)
{
#if defined(NATIVE_UFS_UNVERIFIED_ROOT) && NATIVE_UFS_UNVERIFIED_ROOT
  return gStoreOpen || gLogOpen || gDevWritableCount;
#else
  return gStoreOpen || gLogOpen;
#endif
}

// SYNCHRONIZE CACHE(10) for the whole LUN through `slot`, with the busy retries (RootPower.h's suspend uses slot 0 directly: the
// pool is held and drained then).
static IOReturn hostSyncOn (const UfsSlot &slot)
{
  uint8_t cdb[10] = { 0x35 };
  uint32_t scsi = 0;
  IOReturn status;
  for (unsigned attempt = 0;; ++attempt) {
    status = hostScsiDir (slot, 0, cdb, 10, 0, 0, 10000000, &scsi);
    if (!hostRetryable (status, scsi, attempt)) break;
  }
  return status;
}

// SYNCHRONIZE CACHE(10) for the whole LUN: every write that completed before this call is on the medium when it returns.
static IOReturn hostSyncCache (void)
{
  if (!gHost.ready || !hostAnyWritable ()) return kIOReturnNotReady;
  bool pooled;
  const UfsSlot slot = hostSlotTake (&pooled);
  const IOReturn status = hostSyncOn (slot);
  hostSlotGive (slot, pooled);
  return status;
}

// The COMMAND UPIU header and the CDB of a store command (hostScsiIssue's descriptor half for the store path:
// the async path fills it the same way before the request fields). `opcode` 0x28 READ / 0x2a WRITE / 0x35 SYNC.
static void hostStoreDescriptor (const UfsSlot &slot, uint8_t opcode, bool fua, uint64_t lba, uint32_t blocks)
{
  uint8_t *ucd = slot.ucd;
  ucd[0] = 0x01;                                                       // COMMAND UPIU
  ucd[1] = opcode == 0x28 ? 0x40 : opcode == 0x2a ? 0x20 : 0x00;       // data in / out / none
  ucd[2] = 0;                                                          // LUN 0
  ucd[3] = static_cast<uint8_t> (slot.entry);                          // the task tag is the entry
  putBe32 (ucd + 12, blocks * 4096);
  const uint8_t cdb[10] = { opcode, uint8_t (opcode == 0x2a && fua ? 0x08 : 0), uint8_t (lba >> 24),
                            uint8_t (lba >> 16), uint8_t (lba >> 8), uint8_t (lba), 0,
                            uint8_t (blocks >> 8), uint8_t (blocks), 0 };
  for (unsigned index = 0; index < 10; index++) ucd[16 + index] = cdb[index];
}

// ---- The store windows' async counterparts (for the export path's callbacks) ------------------------------------
// One command each, zero copy only: a buffer that does not qualify for hostBuildPrdsToTable, a range over the
// transfer maximum, an empty or held pool is refused before the doorbell (the caller falls back to the chunked
// synchronous path). The submission rides the port's engine; the callback runs outside the interrupt with the
// command's outcome. False: refused.
static bool hostStoreReadAsync (uint64_t lba, uint32_t blocks, void *dst, void (*done) (void *ctx, int ok, bool live), void *ctx)
{
  if (gHostPanic || !gHost.ready || gHost.poisoned || !done || !blocks || blocks > kXferMax / 4096) return false;
  if (lba > 0xffffffffULL - (blocks - 1)) return false;
  const uint32_t bytes = blocks * 4096;
  const unsigned prds = hostBuildPrdsToTable (dst, bytes, nullptr);
  if (!prds) return false;
  const int index = hostSlotTryTake ();
  if (index < 0) return false;
  const UfsSlot slot = ufsSlot (static_cast<unsigned> (index));
  if (!hostClearUcd (slot)) { hostSlotGive (slot, true); return false; }
  hostStoreDescriptor (slot, 0x28, false, lba, blocks);
  if (!hostPrepareCommand (slot, 2, bytes, nullptr, prds, dst, false, hostInterruptMode ())) { hostSlotGive (slot, true); return false; }
  if (!hostAsyncStoreSubmit (slot, 0x28, false, lba, blocks, prds, dst, done, ctx)) { hostSlotGive (slot, true); return false; }
  return true;
}

static bool hostStoreWriteAsync (uint64_t lba, uint32_t blocks, const void *src, bool fua,
                                 void (*done) (void *ctx, int ok, bool live), void *ctx)
{
  if (gHostPanic || !gHost.ready || gHost.poisoned || !done || !src || !blocks || blocks > kXferMax / 4096) return false;
  if (lba > 0xffffffffULL - (blocks - 1) || !hostInWindow (lba, blocks)) return false;
  const uint32_t bytes = blocks * 4096;
  const unsigned prds = hostBuildPrdsToTable (src, bytes, nullptr);
  if (!prds) return false;
  const int index = hostSlotTryTake ();
  if (index < 0) return false;
  const UfsSlot slot = ufsSlot (static_cast<unsigned> (index));
  if (!hostClearUcd (slot)) { hostSlotGive (slot, true); return false; }
  hostStoreDescriptor (slot, 0x2a, fua, lba, blocks);
  if (!hostPrepareCommand (slot, 1, bytes, nullptr, prds, src, false, hostInterruptMode ())) { hostSlotGive (slot, true); return false; }
  if (!hostAsyncStoreSubmit (slot, 0x2a, fua, lba, blocks, prds, src, done, ctx)) { hostSlotGive (slot, true); return false; }
  return true;
}

static bool hostStoreSyncAsync (void (*done) (void *ctx, int ok, bool live), void *ctx)
{
  if (gHostPanic || !gHost.ready || gHost.poisoned || !done || !hostAnyWritable ()) return false;
  const int index = hostSlotTryTake ();
  if (index < 0) return false;
  const UfsSlot slot = ufsSlot (static_cast<unsigned> (index));
  if (!hostClearUcd (slot)) { hostSlotGive (slot, true); return false; }
  hostStoreDescriptor (slot, 0x35, false, 0, 0);
  if (!hostPrepareCommand (slot, 0, 0, nullptr, 0, nullptr, false, hostInterruptMode ())) { hostSlotGive (slot, true); return false; }
  if (!hostAsyncStoreSubmit (slot, 0x35, false, 0, 0, 0, nullptr, done, ctx)) { hostSlotGive (slot, true); return false; }
  return true;
}

// The batch physical-page submit (the Data store's zero-copy fast path): totalBlocks blocks of LUN 0 at baseLba over
// the caller's physical segments (segments(at, &length), as hostPrdsFromSegments takes them; baseOffset the first
// byte of data in the descriptor), sliced into at most kMaxBatchCmds commands of at most kXferMax each. Every
// slot's PRDT table is filled in gSlotPrds before the first doorbell and each command rides the engine with
// dataSynced (the pages are the caller's; its cache maintenance runs around the batch). More than 0: that many
// commands submitted -- each runs its callback exactly once; 0: the transport is not usable now; -1: refused before
// the doorbell (not the coherent engine, no tables, over the batch maximum, the pool full or held) -- the caller
// falls back to the chunked synchronous path.
template <class Segments>
static int hostStoreSubmitPagesBatchAsync (bool write, bool fua, uint64_t baseLba, uint32_t totalBlocks,
                                           Segments &segments, uint64_t baseOffset,
                                           void (*done) (void *ctx, int ok, bool live), void *ctx)
{
  if (gHostPanic || !gHost.ready || gHost.poisoned || !done || !totalBlocks || baseLba > 0xffffffffULL - (totalBlocks - 1) ||
      (write && !hostInWindow (baseLba, totalBlocks)))
    return 0;
  // The zero-copy physical-page path runs only on the stage-1 coherent stream: the fallback's per-command cache
  // maintenance has no single buffer to hang on here (the pages are the caller's), so it refuses before the
  // doorbell and the caller takes its staging path instead.
  if (!gUfsCoherent || !hostInterruptMode () || !gDmaLimit || !gSlotPrds) return -1;
  const uint32_t maxBlocks = ufsBatchChunkBlocks (totalBlocks);
  const uint32_t numCmds = (totalBlocks + maxBlocks - 1) / maxBlocks;
  if (!numCmds || numCmds > kMaxBatchCmds) return -1;
  unsigned slotIdx[kMaxBatchCmds];
  if (!hostSlotTryTakeBatch (numCmds, slotIdx)) return -1;
  const uint8_t opcode = write ? 0x2a : 0x28;
  const uint32_t direction = write ? 1 : 2;
  unsigned prdCounts[kMaxBatchCmds] = {};
  uint32_t doneBlocks = 0;
  for (unsigned c = 0; c < numCmds; ++c) {
    const uint32_t n = totalBlocks - doneBlocks > maxBlocks ? maxBlocks : totalBlocks - doneBlocks;
    const unsigned prds = hostPrdsFromSegments (segments, baseOffset + uint64_t (doneBlocks) * 4096, uint64_t (n) * 4096,
                                                gSlotPrds[slotIdx[c]], gDmaLimit);
    if (!prds) {
      for (unsigned k = 0; k < numCmds; ++k) hostSlotGive (ufsSlot (slotIdx[k]), true);
      return -1;
    }
    prdCounts[c] = prds;
    doneBlocks += n;
  }
  // Ring the prepared commands. A command that cannot be cleared, prepared or submitted leaves the rest of the batch
  // on the pool (the failed command included -- it was never rung): the submitted ones still run their callbacks, so
  // the count above the doorbell is what the caller reconciles against its expected command count.
  uint32_t submitted = 0;
  doneBlocks = 0;
  for (unsigned c = 0; c < numCmds; ++c) {
    const UfsSlot slot = ufsSlot (slotIdx[c]);
    const uint32_t n = totalBlocks - doneBlocks > maxBlocks ? maxBlocks : totalBlocks - doneBlocks;
    if (!hostClearUcd (slot)) {
      for (unsigned k = c; k < numCmds; ++k) hostSlotGive (ufsSlot (slotIdx[k]), true);
      break;
    }
    hostStoreDescriptor (slot, opcode, fua, baseLba + doneBlocks, n);
    if (!hostPrepareCommand (slot, direction, n * 4096U, gSlotPrds[slotIdx[c]], prdCounts[c], nullptr, true,
                             hostInterruptMode ()) ||
        !hostAsyncStoreSubmit (slot, opcode, fua, baseLba + doneBlocks, n, prdCounts[c], nullptr, done, ctx, true)) {
      for (unsigned k = c; k < numCmds; ++k) hostSlotGive (ufsSlot (slotIdx[k]), true);
      break;
    }
    ++submitted;
    doneBlocks += n;
  }
  if (submitted) return static_cast<int> (submitted);
  return gHost.ready && !gHost.poisoned ? -1 : 0;
}

// ---- RPMB well-known LU (0xC4, non-quarantining) --------------------------------------------------------------
// Relays RPMB frames between QTEE devauth and well-known LU 0xC4. An RPMB failure fails only the caller and never
// poisons the root UFS host; a stuck slot stays held via gRpmbState == 2 without breaking root block I/O.
static constexpr uint8_t kRpmbLun = 0xc4;
static constexpr uint32_t kRpmbTimeoutUs = 2000000;
static constexpr uint8_t kRpmbDescriptorMax = 255;
static volatile uint32_t gRpmbState = 0;   // 0 idle, 1 active, 2 disabled (slot held)

static uint32_t rpmbHeaderFault (const uint8_t *rsp, uint8_t type, uint8_t lun, uint8_t tag)
{
  if (rsp[0] != type) return 1;
  if (rsp[3] != tag) return 2;
  if (rsp[2] != lun) return 3;
  if (rsp[8] || ((unsigned (rsp[10]) << 8) | rsp[11]) > 512 - 32) return 4;
  return 0;
}

static IOReturn rpmbReject (uint32_t reason)
{
  gRpmbDiagnostic.protocol = reason;
  return recordCommandTransport (false, kIOReturnIOError, gRpmbDiagnostic.ocs);
}

static IOReturn rpmbDescriptor (const UfsSlot &slot, uint8_t idn, uint8_t index, unsigned need, const uint8_t **desc)
{
  if (!hostClearUcd (slot, false)) return kIOReturnNotReady;
  uint8_t *ucd = slot.ucd;
  const uint8_t tag = static_cast<uint8_t> (slot.entry);
  ucd[0] = 0x16;                      // QUERY REQUEST
  ucd[3] = tag;
  ucd[5] = 0x01;                      // standard read request
  ucd[12] = 0x01;                     // READ DESCRIPTOR
  ucd[13] = idn;
  ucd[14] = index;
  ucd[19] = kRpmbDescriptorMax;       // LENGTH (big endian; byte 18 stays 0)
  uint64_t deadline = 0;
  uint32_t ocs = 0xf;
  IOReturn status = hostIssue (slot, 0, 0, kRpmbTimeoutUs, &deadline, &ocs, nullptr, 0, nullptr, false, false);
  if (status == kIOReturnSuccess) status = hostAwait (slot, 0, deadline, &ocs, nullptr, false, nullptr, false);
  if (status != kIOReturnSuccess) return status;
  const uint8_t *rsp = ucd + kRspOffset;
  if (uint32_t reason = rpmbHeaderFault (rsp, 0x36, 0, tag)) return rpmbReject (reason);
  if (rsp[12] != 0x01 || rsp[13] != idn || rsp[14] != index || rsp[15]) return rpmbReject (5);
  if (rsp[6]) {
    gRpmbDiagnostic.result = static_cast<uint32_t> (kIOReturnError);
    return kIOReturnError;
  }
  const unsigned length = (unsigned (rsp[10]) << 8) | rsp[11];
  if (length < need || length > kRpmbDescriptorMax || rsp[32] < need || rsp[33] != idn) return rpmbReject (8);
  *desc = rsp + 32;
  return kIOReturnSuccess;
}

static IOReturn rpmbScsiOnce (const UfsSlot &slot, const uint8_t *cdb, unsigned cdbLength, unsigned direction, uint32_t dataBytes,
                              bool *attention, uint32_t *scsiStatus)
{
  *attention = false;
  uint64_t deadline = 0;
  uint32_t &scsi = *scsiStatus;
  uint32_t ocs = 0xf;
  scsi = 0xffff;
  IOReturn status = hostScsiIssue (slot, kRpmbLun, cdb, cdbLength, direction, dataBytes, kRpmbTimeoutUs, &deadline, &scsi,
                                   nullptr, 0, nullptr, false, false);
  if (status == kIOReturnSuccess) status = hostAwait (slot, dataBytes, deadline, &ocs, nullptr, direction != 2, nullptr, false);
  if (status != kIOReturnSuccess) return status;
  const uint8_t *rsp = slot.ucd + kRspOffset;
  if (uint32_t reason = rpmbHeaderFault (rsp, 0x21, kRpmbLun, static_cast<uint8_t> (slot.entry))) return rpmbReject (reason);
  scsi = (uint32_t (rsp[6]) << 8) | rsp[7];
  gRpmbDiagnostic.scsi = scsi;
  gRpmbDiagnostic.residual = loadBe32 (rsp + 12);
  unsigned key = 0;
  const unsigned length = (unsigned (rsp[10]) << 8) | rsp[11];
  if (length) {
    const unsigned senseLength = (unsigned (rsp[32]) << 8) | rsp[33];
    if (length < 2 || senseLength > length - 2) return rpmbReject (4);
    const uint8_t *sense = rsp + 34;
    if (senseLength >= 14 && ((sense[0] & 0x7f) == 0x70 || (sense[0] & 0x7f) == 0x71)) {
      key = static_cast<unsigned> (sense[2] & 15);
      gRpmbDiagnostic.sense = (uint32_t (key) << 16) | (uint32_t (sense[12]) << 8) | sense[13];
    } else if (senseLength >= 4 && ((sense[0] & 0x7f) == 0x72 || (sense[0] & 0x7f) == 0x73)) {
      key = static_cast<unsigned> (sense[1] & 15);
      gRpmbDiagnostic.sense = (uint32_t (key) << 16) | (uint32_t (sense[2]) << 8) | sense[3];
    }
  }
  if (!scsi && ((rsp[1] & 0x60) || gRpmbDiagnostic.residual)) return rpmbReject (6);
  if (!scsi) return kIOReturnSuccess;
  *attention = scsi == 0x02 && key == 6;
  gRpmbDiagnostic.result = static_cast<uint32_t> (kIOReturnNotReady);
  return kIOReturnNotReady;
}

static IOReturn rpmbScsi (const UfsSlot &slot, const uint8_t *cdb, unsigned cdbLength, unsigned direction, uint32_t dataBytes,
                          bool *attention)
{
  IOReturn status;
  uint32_t scsi = 0xffff;
  for (unsigned attempt = 0;; ++attempt) {
    status = rpmbScsiOnce (slot, cdb, cdbLength, direction, dataBytes, attention, &scsi);
    if (!hostRetryable (status, scsi, attempt)) break;
  }
  return status;
}

static IOReturn rpmbBegin (void)
{
  if (gHost.poisoned || !gHost.ready || gHostPanic || gSlotCount < 3) return kIOReturnNotReady;
  uint32_t idle = 0;
  if (!__atomic_compare_exchange_n (&gRpmbState, &idle, 1U, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
    return idle == 2 ? kIOReturnNotReady : kIOReturnBusy;
  }
  return kIOReturnSuccess;
}

static void rpmbEnd (const UfsSlot &slot, bool pooled)
{
  const bool held = (__atomic_load_n (&gOutstanding, __ATOMIC_ACQUIRE) & slot.bit) || (read32 (gHost.hc, 0x58) & slot.bit);
  if (!held) hostSlotGive (slot, pooled);
  __atomic_store_n (&gRpmbState, held ? 2U : 0U, __ATOMIC_RELEASE);
}

static IOReturn hostRpmbInfo (uint32_t *sectors512, uint32_t *relWrCount)
{
  if (!sectors512 || !relWrCount) return kIOReturnBadArgument;
  IOReturn status = rpmbBegin ();
  if (status != kIOReturnSuccess) return status;
  bool pooled;
  const UfsSlot slot = hostSlotTake (&pooled);
  const uint8_t *desc = nullptr;
  uint32_t spec = 0, rel = 0;
  uint64_t sectors = 0;
  status = rpmbDescriptor (slot, 0x00, 0, 18, &desc);
  if (status == kIOReturnSuccess) {
    spec = (uint32_t (desc[16]) << 8) | desc[17];
    status = rpmbDescriptor (slot, 0x07, 0, 24, &desc);
  }
  if (status == kIOReturnSuccess) {
    rel = desc[23];
    status = rpmbDescriptor (slot, 0x02, kRpmbLun, spec < 0x300 ? 19 : 20, &desc);
  }
  if (status == kIOReturnSuccess) {
    const uint64_t lbcSectors = ((uint64_t (loadBe32 (desc + 11)) << 32) | loadBe32 (desc + 15)) / 2;
    const uint64_t regionSectors = spec < 0x300 ? 0 : uint64_t (desc[19]) * 256;
    sectors = (spec < 0x300 || regionSectors == 0) ? lbcSectors : regionSectors;
    if (!rel || !sectors || sectors > 0xffffffffULL) status = rpmbReject (8);
  }
  if (status == kIOReturnSuccess) {
    const uint8_t tur[6] = {};
    bool attention = true;
    for (unsigned attempt = 0; attempt < 3 && attention; ++attempt) status = rpmbScsi (slot, tur, 6, 0, 0, &attention);
  }
  if (status == kIOReturnSuccess) {
    *sectors512 = static_cast<uint32_t> (sectors);
    *relWrCount = rel;
  }
  rpmbEnd (slot, pooled);
  return status;
}

static IOReturn hostRpmbTransfer (bool toDevice, void *buf, uint32_t frames)
{
  if (!buf || frames < 1 || frames > kDataMax / 512) return kIOReturnBadArgument;
  IOReturn status = rpmbBegin ();
  if (status != kIOReturnSuccess) return status;
  bool pooled;
  const UfsSlot slot = hostSlotTake (&pooled);
  // Enforce host quarantine/busy invariant before touching shared DMA memory.
  if (!hostClearUcd (slot, false)) {
    rpmbEnd (slot, pooled);
    return kIOReturnNotReady;
  }
  const uint32_t bytes = frames * 512;
  if (toDevice) memcpy (slot.data, buf, bytes);
  const uint8_t cdb[12] = { static_cast<uint8_t> (toDevice ? 0xb5 : 0xa2), 0xec, 0x00, 0x01, 0, 0, uint8_t (bytes >> 24),
                            uint8_t (bytes >> 16), uint8_t (bytes >> 8), uint8_t (bytes), 0, 0 };
  bool attention = false;
  for (unsigned attempt = 0; attempt < 2; ++attempt) {
    status = rpmbScsi (slot, cdb, 12, toDevice ? 1U : 2U, bytes, &attention);
    if (!attention) break;
  }
  if (status == kIOReturnSuccess && !toDevice) memcpy (buf, slot.data, bytes);
  rpmbEnd (slot, pooled);
  return status;
}

