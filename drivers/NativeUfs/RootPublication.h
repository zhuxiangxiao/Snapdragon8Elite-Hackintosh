// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Shared production lifecycle decisions; adapters own IOKit objects and waits.

static bool ufsAsciiEqIgnoreCase (const char *a, const char *b)
{
  if (!a || !b) return false;
  for (; *a && *b; ++a, ++b) {
    char ca = (*a >= 'A' && *a <= 'Z') ? char (*a + 32) : *a;
    char cb = (*b >= 'A' && *b <= 'Z') ? char (*b + 32) : *b;
    if (ca != cb) return false;
  }
  return *a == 0 && *b == 0;
}

static bool ufsAsciiStartsWithIgnoreCase (const char *s, const char *prefix)
{
  if (!s || !prefix) return false;
  for (; *prefix; ++s, ++prefix) {
    if (!*s) return false;
    char cs = (*s >= 'A' && *s <= 'Z') ? char (*s + 32) : *s;
    char cp = (*prefix >= 'A' && *prefix <= 'Z') ? char (*prefix + 32) : *prefix;
    if (cs != cp) return false;
  }
  return true;
}

// Hard partition write-protection: windows (#37 / win*), Android firmware/OS, EFI, and Linux partitions
// must never be published writable. Only a verified `macos` APFS container may be published read-write.
static bool ufsIsProtectedPartitionName (const char *name)
{
  if (!name || !name[0]) return true;
  static const char *const kExact[] = {
    "windows", "win", "win10", "win11", "winpe", "winre", "msr",
    "esp", "efi", "macos_esp", "sunuefi_esp", "sunuefi_root",
    "linux_rootfs", "linux_data",
    "userdata", "super", "metadata", "persist", "misc", "frp", "devinfo",
    "rawdump", "storsec", "cache", "recovery", "fsc", "fsg", "modemst1",
    "modemst2", "ddr", "cdt", "ssd", "keystore", "limits", "logfs"
  };
  for (const char *p : kExact) {
    if (ufsAsciiEqIgnoreCase (name, p)) return true;
  }
  static const char *const kPrefixes[] = {
    "win", "boot_", "vendor_boot", "init_boot", "dtbo", "vbmeta", "abl", "xbl",
    "tz", "hyp", "aop", "devcfg", "dsp", "modem", "bluetooth", "qupfw",
    "uefisecapp", "keymaster", "shrm", "cpucp", "featenabler", "imagefv",
    "multiimgoem", "qweslicstore", "vm-bootsys", "mi_ext", "cust", "rescue"
  };
  for (const char *pref : kPrefixes) {
    if (ufsAsciiStartsWithIgnoreCase (name, pref)) return true;
  }
  return false;
}

static bool ufsIsPartitionWritable (const char *partitionName, bool verifiedApfsNxsb)
{
  if (!verifiedApfsNxsb || !partitionName) return false;
  if (ufsIsProtectedPartitionName (partitionName)) return false;
  return strcmp (partitionName, "macos") == 0;
}

struct UfsRootPlan { unsigned count = 0, order[4] = {}; };
static bool ufsBuildRootPlan (const char *const *names, unsigned count, UfsRootPlan &plan, bool allowSingleApfs = false)
{
  plan = {};
  if (!names) return false;
  if (allowSingleApfs && count == 1) {
    if (!names[0] || !names[0][0]) return false;
    plan.order[0] = 0;
    plan.count = 1;
    return true;
  }
  if (count < 2 || count > 4) return false;
  unsigned system = count, os = count;
  for (unsigned i = 0; i < count; ++i) {
    if (!names[i] || !names[i][0]) return false;
    for (unsigned j = 0; j < i; ++j) if (!strcmp (names[i], names[j])) return false;
    if (!strcmp (names[i], "SystemOS")) system = i;
    if (!strcmp (names[i], "OS")) os = i;
  }
  if (system == count || os == count) return false;
  plan.order[0] = system;
  unsigned position = 1;
  for (unsigned i = 0; i < count; ++i) if (i != system && i != os) plan.order[position++] = i;
  plan.order[position] = os;
  plan.count = count;
  return true;
}
enum class UfsRootPhase { Complete, Prepare, Identity, Schedule, Start, Media };
struct UfsRootPublicationResult {
  UfsRootPhase phase;
  unsigned index;
  unsigned published;
};
template <class Ops> static void ufsDiscardPrepared (Ops &ops, unsigned count)
{
  while (count) ops.discard (--count);
}
template <class Ops>
static UfsRootPublicationResult ufsPrepareRootWindows (Ops &ops, unsigned count, bool allowSingleApfs = false)
{
  if (allowSingleApfs ? (count < 1 || count > 4) : (count < 2 || count > 4)) return { UfsRootPhase::Prepare, 0, 0 };
  for (unsigned i = 0; i < count; ++i) {
    if (!ops.prepare (i)) {
      // Include a partially allocated/initialized current object.
      ufsDiscardPrepared (ops, i + 1);
      return { UfsRootPhase::Prepare, i, 0 };
    }
  }
  if (!ops.validate ()) {
    ufsDiscardPrepared (ops, count);
    return { UfsRootPhase::Identity, count, 0 };
  }
  if (!ops.schedule ()) {
    ufsDiscardPrepared (ops, count);
    return { UfsRootPhase::Schedule, count, 0 };
  }
  return { UfsRootPhase::Complete, count, 0 };
}
template <class Ops>
static UfsRootPublicationResult ufsPublishRootWindows (Ops &ops, const UfsRootPlan &plan)
{
  unsigned published = 0;
  for (unsigned position = 0; position < plan.count; ++position) {
    unsigned index = plan.order[position];
    bool started = ops.start (index);
    if (!started || !ops.wait (index)) {
      // Keep already-started objects alive: their asynchronous clients may
      // still own I/O. Only discard windows that have never been published.
      unsigned first = position + (started ? 1 : 0);
      for (unsigned p = plan.count; p > first; --p) ops.discard (plan.order[p - 1]);
      return { started ? UfsRootPhase::Media : UfsRootPhase::Start, index, published + (started ? 1U : 0U) };
    }
    ++published;
  }
  return { UfsRootPhase::Complete, plan.count, published };
}
// A same-UUID IOMedia is ready only when its parent traversal reaches the
// actual verified window. An invalid or overlong iterator fails closed.
template <class Iterator, class Entry>
static bool ufsMediaHasAncestor (Iterator &iterator, Entry *window)
{
  for (unsigned steps = 0; steps < 256 && iterator.isValid (); ++steps) {
    auto *entry = iterator.getNextObject ();
    if (!entry) return false;
    if (entry == window) return iterator.isValid ();
  }
  return false;
}

// ---- Concurrent write queue ordering, drain barriers & SCSI UNMAP (ported from NativeRamBlock) ----
struct UfsWriteBarrier {
  uint64_t nextSeq = 0;
  uint64_t nextTicket = 0;
  uint64_t finishedTicket = 0;
  uint64_t fenceSeq = 0;
  unsigned inFlight = 0;
  bool waiting = false;
  bool active = false;

  uint64_t assignSeq () { return ++nextSeq; }

  bool canStart (uint64_t reqSeq) const
  {
    if (active) return false;
    if (waiting && reqSeq > fenceSeq) return false;
    return true;
  }

  void startRequest () { ++inFlight; }
  void finishRequest () { if (inFlight) --inFlight; }
  uint64_t takeTicket () { return ++nextTicket; }

  bool tryEnter (uint64_t ticket, bool hasQueued, uint64_t headSeq)
  {
    if (active || ticket != finishedTicket + 1) return false;
    if (!waiting) {
      waiting = true;
      fenceSeq = nextSeq;
    }
    if (inFlight > 0) return false;
    if (hasQueued && headSeq <= fenceSeq) return false;
    waiting = false;
    active = true;
    return true;
  }

  void leave ()
  {
    active = false;
    ++finishedTicket;
  }
};

struct UfsRangeSlot {
  uint64_t first = 0;
  uint64_t last = 0;
  bool write = false;
  bool exclusive = false;
  bool occupied = false;
};

struct UfsWriteWaiter {
  uint64_t reqSeq = 0;
  uint64_t first = 0;
  uint64_t last = 0;
  bool write = false;
  bool exclusive = false;
  UfsWriteWaiter *next = nullptr;
};

static inline bool ufsRangeConflicts (const UfsRangeSlot *slots, unsigned maxSlots,
                                      bool write, bool exclusive, uint64_t first, uint64_t last)
{
  for (unsigned i = 0; i < maxSlots; ++i) {
    const UfsRangeSlot &s = slots[i];
    if (!s.occupied) continue;
    if (exclusive || s.exclusive) return true;
    if ((write || s.write) && first <= s.last && s.first <= last) return true;
  }
  return false;
}

static inline bool ufsOlderWaiterConflicts (const UfsWriteWaiter *head, const UfsWriteWaiter *self)
{
  for (const UfsWriteWaiter *older = head; older && older != self; older = older->next) {
    if (self->exclusive || older->exclusive ||
        ((self->write || older->write) && self->first <= older->last && older->first <= self->last)) {
      return true;
    }
  }
  return false;
}

// Convert a 512-byte sector extent inside an APFS container at `windowAbsBytes` (`windowBytes` long)
// into a 4096-byte-aligned UFS LBA extent and build the 10-byte SCSI UNMAP (0x42) CDB + 24-byte
// parameter list. Partial 4K edges are trimmed inward so unaligned neighbors are never discarded.
// Returns true and sets *outLba / *outLbaBlocks / *outParamLen (24) when >= 1 full 4K block qualifies.
static inline bool ufsBuildScsiUnmap (uint64_t windowAbsBytes, uint64_t windowBytes,
                                      uint64_t blockStart512, uint64_t blockCount512,
                                      uint8_t cdbOut[10], uint8_t paramOut[24],
                                      uint64_t *outLba = nullptr, uint32_t *outLbaBlocks = nullptr)
{
  if (!cdbOut || !paramOut || !blockCount512 || (windowAbsBytes & 4095ULL) || (windowBytes & 4095ULL)) return false;
  const uint64_t totalSectors = windowBytes / 512ULL;
  if (blockStart512 >= totalSectors || blockCount512 > totalSectors - blockStart512) return false;
  const uint64_t byteStart = windowAbsBytes + blockStart512 * 512ULL;
  const uint64_t byteEnd = byteStart + blockCount512 * 512ULL;
  const uint64_t alignedStart = (byteStart + 4095ULL) & ~4095ULL;
  const uint64_t alignedEnd = byteEnd & ~4095ULL;
  if (alignedEnd <= alignedStart) return false;
  const uint64_t lba = alignedStart / 4096ULL;
  const uint64_t blocks = (alignedEnd - alignedStart) / 4096ULL;
  if (!blocks || blocks > 0xffffffffULL) return false;
  const uint32_t blk32 = static_cast<uint32_t> (blocks);
  // 24-byte UNMAP parameter list: 8-byte header + one 16-byte block descriptor.
  memset (paramOut, 0, 24);
  paramOut[0] = 0x00; paramOut[1] = 22;   // UNMAP DATA LENGTH = 24 - 2
  paramOut[2] = 0x00; paramOut[3] = 16;   // UNMAP BLOCK DESCRIPTOR DATA LENGTH = 16
  for (unsigned i = 0; i < 8; ++i) paramOut[8 + i] = static_cast<uint8_t> (lba >> (56 - i * 8));
  for (unsigned i = 0; i < 4; ++i) paramOut[16 + i] = static_cast<uint8_t> (blk32 >> (24 - i * 8));
  memset (cdbOut, 0, 10);
  cdbOut[0] = 0x42;   // SCSI UNMAP
  cdbOut[7] = 0x00;
  cdbOut[8] = 24;     // PARAMETER LIST LENGTH = 24
  if (outLba) *outLba = lba;
  if (outLbaBlocks) *outLbaBlocks = blk32;
  return true;
}
