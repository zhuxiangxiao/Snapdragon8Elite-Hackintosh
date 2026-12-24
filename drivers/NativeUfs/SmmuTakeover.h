// SPDX-License-Identifier: BSD-2-Clause-Patent
// The storage stream's apps-SMMU takeover, self-contained so the kext and the host tests share one planner without
// pulling in XNU or SoC-kit headers. Plan before any SMMU write. Interface register facts: ARM SMMUv2.
#pragma once
#include <stdint.h>
#include "SmmuAsid.h"

// The SMMU window the planner may use: the kext maps 0x15000000 for this many bytes (1 MiB apps-SMMU on SM8750); a host test passes its own.
static constexpr uint64_t kUfsSmmuMapBytes = 0x100000ULL;
struct UfsSmmuPlan {
  unsigned slot = 0xffffffffU, bank = 0, pages = 0;
  uint32_t smr = 0, s2cr = 0;
  bool reuse = false; // The existing stream already selects the candidate bank.
  const char *error = nullptr;
};
// ARM SMMUv2 (IHI 0062D.c): with TCR2.AS=0 (8-bit ASID) and shared ASID space (ASIDPNE=0 on this apps SMMU),
// assign each stage-1 bank its own bank index.
static constexpr uint32_t ufsSmmuAsid (unsigned bank) { return bank & 0xffU; }
static constexpr uint32_t ufsSmmuTtbr0Hi (uint64_t tablePhys, unsigned bank)
{
  return (static_cast<uint32_t> (tablePhys >> 32) & 0xffffU) | (ufsSmmuAsid (bank) << 16);
}
static constexpr uint32_t ufsSmmuTtbr1Hi (unsigned bank) { return ufsSmmuAsid (bank) << 16; }
// ARM IHI 0062D.c sections 1.6 and 3.7: VA64=0 still rejects inputs above 32 bits with SCTLR.M=0. With VA64=1 the
// bypass range is bounded by all three hardware widths, not TCR2.PASize (which only limits translation).
static unsigned ufsSmmuAddressBits (unsigned code)
{
  switch (code) {
    case 0: return 32; case 1: return 36; case 2: return 40;
    case 3: return 42; case 4: return 44; case 5: return 48;
    default: return 0;
  }
}
// 1 GiB stage-1 block descriptor: AF=1, SH=3 (ISH), AP=01, AttrIndx=0 (MAIR0 Normal WB RWA), block.
static constexpr uint64_t kSmmuStage1Block = 0x741ULL;
// S2CR type FAULT: the hardware cut-off for a stream whose controller reset ended unrecovered (reserved for the
// recovery path).
static constexpr uint32_t kSmmuS2crFault = 2U << 16;

// One attempt with a given context bank (counted from the top). The caller falls back to lower banks when this one
// is held by another stream.
template <class Read>
static UfsSmmuPlan planUfsSmmuBank (uint16_t stream, uint64_t dma, uint64_t bytes, Read read, unsigned bankFromTop,
                                    uint64_t smmuMapBytes = kUfsSmmuMapBytes)
{
  UfsSmmuPlan p;
  uint32_t idr0 = read (0x20), idr2 = read (0x28);
  unsigned count = idr0 & 255;
  if (!(idr0 & (1U << 30)) || !(idr2 & (1U << 12))) {
    p.error = "SMMU AArch64 stage 1 unsupported"; return p;
  }
  for (unsigned shift = 0; shift <= 8; shift += 4) {
    unsigned bits = ufsSmmuAddressBits ((idr2 >> shift) & 15);
    if (!bits || !bytes || dma >= (1ULL << bits) || bytes > (1ULL << bits) - dma) {
      p.error = "DMA exceeds SMMU address width"; return p;
    }
  }
  uint32_t idr1 = read (0x24);
  unsigned banks = idr1 & 255;
  p.pages = 1U << (((idr1 >> 28) & 7) + 1);
  if ((idr1 >> 31) || !count || p.pages > 128 || banks < 2 || banks > 128 ||
      (p.pages + banks) * 4096 > smmuMapBytes) {
    p.error = "unsupported SMMU geometry"; return p;
  }
  // Qualcomm qcom_smmu_cfg_probe: extra groups have non-architectural behavior.
  if (count > 128) count = 128;
  if (bankFromTop >= banks - 1) {p.error = "no free context bank"; return p;}
  p.bank = banks - 1 - bankFromTop;
  unsigned matches = 0;
  for (unsigned i = 0; i < count; ++i) {
    uint32_t smr = read (0x800 + 4 * i);
    if (!(smr & 0x80000000U)) {
      if (!matches) p.slot = i;
      continue;
    }
    uint32_t s2cr = read (0xc00 + 4 * i);
    uint32_t mask = (smr >> 16) & 0x7fff;
    bool match = ((smr ^ stream) & 0xffff & ~mask) == 0;
    bool ourBank = ((s2cr >> 16) & 3) == 0 && (s2cr & 255) == p.bank;
    if (match) {
      ++matches;
      // A unique exact route belongs to this host. Preserve its match slot and old bank while preparing an
      // exclusive successor bank: any bank index the hardware knows is transferable, so a mapping the firmware
      // left behind (e.g. the storage SID sitting on a non-zero bank) migrates instead of being disguised.
      const bool transferable = s2cr < banks;
      if (matches > 1 || mask || !transferable) {
        p.slot = i; p.smr = smr; p.s2cr = s2cr;
        p.error = "conflicting UFS stream mapping"; return p;
      }
      p.reuse = ourBank; p.slot = i; p.smr = smr; p.s2cr = s2cr;
    } else if (ourBank) {
      p.slot = i; p.smr = smr; p.s2cr = s2cr;
      p.error = "reserved context bank already used"; return p;
    }
  }
  uint32_t sctlr = read ((p.pages + p.bank) * 4096);
  if ((sctlr & 1) || (p.reuse && (sctlr || read (0x1000 + 4 * p.bank) != 0x10000 ||
                                (read (0x1800 + 4 * p.bank) & ~1U)))) {
    p.error = "reserved context bank not bypass"; return p;
  }
  if (p.slot == 0xffffffffU) { p.error = "no free stream-match group"; return p; }
  // The shared ASID space (ASIDPNE=0) makes another active stage-1 bank's ASID a collision, not a curiosity.
  if (sm8750smmu::smmuAsidInUse (p.pages, banks, p.bank, ufsSmmuAsid (p.bank), read)) {
    p.error = "ASID held by active S1 bank"; return p;
  }
  return p;
}

// The stream's context bank: the top bank first. A stream mapping left behind by an earlier run (or by another OS
// that used the SMMU before a warm reset) can still point another stream at that bank; rather than refuse to boot,
// the next banks down are tried, each held to the same checks (no other valid stream maps it, translation off, ASID
// free). Any other refusal (a conflicting mapping of our own stream, no free group, unsupported geometry) is final.
// If all attempts fail, prefer our stream's conflict over another stream's occupied bank.
template <class Read>
static UfsSmmuPlan planUfsSmmu (uint16_t stream, uint64_t dma, uint64_t bytes, Read read,
                                uint64_t smmuMapBytes = kUfsSmmuMapBytes)
{
  enum {kBankAttempts = 8};
  UfsSmmuPlan first = planUfsSmmuBank (stream, dma, bytes, read, 0, smmuMapBytes);
  if (!first.error) return first;
  // "conflicting" is retried too: our own stream may already sit on a lower bank from an earlier run that had to fall back.
  auto retryable = [](const char *e) {
    return !__builtin_strcmp (e, "reserved context bank already used") || !__builtin_strcmp (e, "reserved context bank not bypass") ||
           !__builtin_strcmp (e, "conflicting UFS stream mapping") || !__builtin_strcmp (e, "ASID held by active S1 bank");
  };
  if (!retryable (first.error)) return first;
  UfsSmmuPlan failure = first;
  for (unsigned attempt = 1; attempt < kBankAttempts; ++attempt) {
    UfsSmmuPlan next = planUfsSmmuBank (stream, dma, bytes, read, attempt, smmuMapBytes);
    if (!next.error) return next;
    // Report our stream's conflict rather than an unrelated occupied top bank.
    if (!__builtin_strcmp (next.error, "conflicting UFS stream mapping")) failure = next;
    if (!retryable (next.error)) break;
  }
  return failure;
}

// The caller must first quiesce the queue. The planner refuses other streams sharing this bank and enabled
// translation; no live context is disabled here. Write callbacks must complete an MMIO barrier before return.
template <class Read, class Write>
static const char *prepareUfsContext (const UfsSmmuPlan &p, Read read, Write write)
{
  if (p.error) return p.error;
  unsigned cb = (p.pages + p.bank) * 4096;
  if (!p.reuse) write (cb, 0);
  if (read (cb) != 0) return "SMMU bypass disable readback";
  // Set VA64 before exposing a newly allocated stream. Repair an exclusive existing 32-bit bypass too; do not
  // silently reuse the faulty state.
  if (read (0x1800 + 4 * p.bank) != 1) write (0x1800 + 4 * p.bank, 1);
  if (!p.reuse) write (0x1000 + 4 * p.bank, 0x10000);
  if (read (0x1800 + 4 * p.bank) != 1 || read (0x1000 + 4 * p.bank) != 0x10000 || read (cb) != 0)
    return "SMMU VA64 bypass readback";
  return nullptr;
}

// Attach only after the new stage-1 table and context have been enabled.
template <class Read, class Write>
static const char *attachUfsStream (const UfsSmmuPlan &p, uint16_t stream, Read read, Write write)
{
  if (!p.reuse) {
    write (0xc00 + 4 * p.slot, p.bank);
    if (read (0xc00 + 4 * p.slot) != p.bank) return "SMMU stream context readback";
    if (!p.smr) write (0x800 + 4 * p.slot, 0x80000000U | stream);
  }
  if (read (0x800 + 4 * p.slot) != (0x80000000U | stream) || read (0xc00 + 4 * p.slot) != p.bank)
    return "SMMU stream mapping readback";
  return nullptr;
}

// The bypass path (the fallback stream and the other owners of this SMMU): prepare the bank, then attach the
// stream — the same two steps the stage-1 path runs around its own table programming.
template <class Read, class Write>
static const char *configureUfsSmmu (const UfsSmmuPlan &p, uint16_t stream, Read read, Write write)
{
  if (const char *failure = prepareUfsContext (p, read, write)) return failure;
  return attachUfsStream (p, stream, read, write);
}

// Complete firmware-era non-secure TLB invalidation before restarting the stream. Write callbacks include the MMIO
// barrier; the caller supplies a bounded deadline.
template <class Read, class Write, class Expired>
static bool syncUfsSmmu (Read read, Write write, Expired expired, uint32_t &status)
{
  // Qualcomm's trapped MMIO handling requires a non-WZR value (Linux QCOM_DUMMY_VAL).
  write (0x68, 0xffffffffU); // TLBIALLNSNH: preserve stream mappings and page tables.
  write (0x70, 0xffffffffU); // sTLBGSYNC
  do {
    status = read (0x74); // sTLBGSTATUS.GSACTIVE
    if (!(status & 1)) return true;
  } while (!expired());
  return false;
}

// Fill a 2-page (8 KiB) stage-1 identity table strictly compliant with VMSAv8-64:
// Page 0: pure L0 table (entry[0] -> Page 1 table descriptor, entry[1..511] = 0).
// Page 1: pure L1 table (512 x 1 GiB WB-RWA ISH block descriptors, 0x741ULL).
// Returns the TTBR0 base: tablePhys for IAS > 39 (L0 start), tablePhys + 4096 for IAS <= 39 (L1 start).
static inline uint64_t buildUfsStage1IdentityTable (uint64_t *pages, uint64_t tablePhys, unsigned ias)
{
  pages[0] = (tablePhys + 4096ULL) | 3ULL;
  for (unsigned i = 1; i < 512; ++i) pages[i] = 0ULL;
  for (unsigned i = 0; i < 512; ++i) pages[512 + i] = (uint64_t (i) << 30) | kSmmuStage1Block;
  return ias > 39 ? tablePhys : (tablePhys + 4096ULL);
}
