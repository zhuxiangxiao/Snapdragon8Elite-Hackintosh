// SPDX-License-Identifier: BSD-2-Clause-Patent
// A stage-1 identity map of the memory XNU manages, for an SMMU context bank whose master must reach nothing else: firmware
// carveouts, the ramoops region and MMIO stay unmapped, so a stray DMA address takes a context fault in the SMMU (and the master
// a bus error) instead of landing in another owner's memory. Linux maps only the buffers handed to the DMA API
// (drivers/iommu/dma-iommu.c); a kext without an IOMMU mapper gets closest with a fixed map of all of XNU's memory.
// On piano's prebuilt XNU kernels, gPhysBase, gPhysSize and pmap_valid_page enumerate every managed 4 KiB page inside the kernel's
// physical window [gPhysBase, gPhysBase + gPhysSize) via collectValidSpan; collect() remains available for host tests.
// The tables: VMSAv8-64, 4 KiB granule, 36-bit input (TCR.T0SZ 28: the walk starts at level 1), a block wherever a whole 1 GiB or
// 2 MiB is memory and pages elsewhere, with the attributes of Linux's io-pgtable-arm (drivers/iommu/io-pgtable-arm.c,
// ARM_LPAE_PTE_*): normal write-back memory (MAIR index 0), inner shareable, read/write, access flag set.
#pragma once
#include <stdint.h>

namespace smmudram {
constexpr uint64_t kPage = 1ull << 12, kL2Block = 1ull << 21, kL1Block = 1ull << 30, kInputLimit = 1ull << 36;
constexpr uint64_t kTableDesc = 0x3, kBlockDesc = 0x741, kPageDesc = 0x743;   // AF | SH inner | AP[1] | AttrIndx 0 | type

// Sorted, disjoint, page-aligned runs [base, end) below kInputLimit.
struct Map {
  static constexpr unsigned kMaxRuns = 128;
  struct Run { uint64_t base, end; } runs[kMaxRuns];
  unsigned count = 0;
  bool overflow = false;

  // Whole pages only.
  void add(uint64_t base, uint64_t end)
  {
    base = (base + kPage - 1) & ~(kPage - 1);
    end = (end < kInputLimit ? end : kInputLimit) & ~(kPage - 1);
    if (base >= end) return;
    unsigned lo = 0;
    while (lo < count && runs[lo].end < base) ++lo;
    unsigned hi = lo;
    for (; hi < count && runs[hi].base <= end; ++hi) {
      if (runs[hi].base < base) base = runs[hi].base;
      if (runs[hi].end > end) end = runs[hi].end;
    }
    if (hi == lo) {
      if (count == kMaxRuns) { overflow = true; return; }
      for (unsigned i = count++; i > lo; --i) runs[i] = runs[i - 1];
    } else {
      for (unsigned i = hi; i < count; ++i) runs[i - (hi - lo - 1)] = runs[i];
      count -= hi - lo - 1;
    }
    runs[lo] = {base, end};
  }
  // Every page the hole touches.
  void subtract(uint64_t base, uint64_t end)
  {
    base &= ~(kPage - 1);
    end = (end + kPage - 1) & ~(kPage - 1);
    for (unsigned i = 0; i < count; ++i) {
      const Run r = runs[i];
      if (r.end <= base || r.base >= end) continue;
      if (r.base < base && r.end > end) {   // split
        if (count == kMaxRuns) { overflow = true; return; }
        for (unsigned j = count++; j > i + 1; --j) runs[j] = runs[j - 1];
        runs[i].end = base;
        runs[i + 1] = {end, r.end};
        return;
      }
      if (r.base < base) runs[i].end = base;
      else if (r.end > end) runs[i].base = end;
      else {
        for (unsigned j = i + 1; j < count; ++j) runs[j - 1] = runs[j];
        --count;
        --i;
      }
    }
  }
  bool covers(uint64_t pa, uint64_t bytes) const
  {
    if (overflow || !bytes || pa >= kInputLimit || bytes > kInputLimit - pa) return false;
    for (unsigned i = 0; i < count && runs[i].base <= pa; ++i)
      if (pa + bytes <= runs[i].end) return true;
    return false;
  }
  bool intersects(uint64_t base, uint64_t end) const
  {
    for (unsigned i = 0; i < count && runs[i].base < end; ++i)
      if (runs[i].end > base) return true;
    return false;
  }
  uint64_t bytes() const
  {
    uint64_t n = 0;
    for (unsigned i = 0; i < count; ++i) n += runs[i].end - runs[i].base;
    return n;
  }
};

// Excluded(pa, &base, &end): the first excluded range that ends above pa; Outside(i, &base, &end): the i-th run outside the window;
// Valid(pa): XNU manages that page.
template <class Excluded, class Outside, class Valid>
void collect(Map &m, uint64_t base, uint64_t size, Excluded excluded, Outside outside, Valid valid)
{
  m.count = 0;
  m.overflow = false;
  m.add(base, base + size);
  uint64_t from = 0, to = 0;
  for (uint64_t pa = base; excluded(pa, &from, &to) && to > pa; pa = to) m.subtract(from, to);
  for (unsigned i = 0; outside(i, &from, &to); ++i) {
    uint64_t run = 0;
    bool in = false;
    for (uint64_t pa = from & ~(kPage - 1); pa < to; pa += kPage) {
      const bool v = valid(pa);
      if (v && !in) run = pa;
      if (!v && in) m.add(run, pa);
      in = v;
    }
    if (in) m.add(run, to);
  }
}

// Valid(pa): XNU manages that 4 KiB page inside [base, min(base + size, kInputLimit)). Merges into m without clearing it.
template <class Valid>
void appendValidSpan(Map &m, uint64_t base, uint64_t size, Valid valid)
{
  if (!size || base >= kInputLimit) return;
  const uint64_t end = (size <= kInputLimit - base ? base + size : kInputLimit) & ~(kPage - 1);
  uint64_t pa = (base + kPage - 1) & ~(kPage - 1);
  if (pa >= end) return;
  uint64_t run = 0;
  bool in = false;
  for (; pa < end; pa += kPage) {
    const bool v = valid(pa);
    if (v && !in) run = pa;
    if (!v && in) m.add(run, pa);
    in = v;
  }
  if (in) m.add(run, end);
}

// Valid(pa): XNU manages that 4 KiB page inside [base, min(base + size, kInputLimit)).
template <class Valid>
void collectValidSpan(Map &m, uint64_t base, uint64_t size, Valid valid)
{
  m.count = 0;
  m.overflow = false;
  appendValidSpan(m, base, size, valid);
}

// The tables for m in `pages` (page 0 the level-1 table, page i at physical address pa + i * kPage); returns the pages they take,
// 0 when m is unusable or they need more than max. With pages null it only counts.
inline unsigned buildTables(const Map &m, uint64_t *pages, uint64_t pa, unsigned max)
{
  if (m.overflow || !m.count) return 0;
  unsigned used = 0;
  const auto table = [&](uint64_t *&t) {
    const unsigned i = used++;
    t = pages && i < max ? pages + 512 * i : nullptr;
    for (unsigned e = 0; t && e < 512; ++e) t[e] = 0;
    return (pa + i * kPage) | kTableDesc;
  };
  const auto put = [](uint64_t *t, uint64_t index, uint64_t d) { if (t) t[index] = d; };
  uint64_t *l1, *l2, *l3;
  table(l1);
  for (uint64_t a1 = 0; a1 < kInputLimit; a1 += kL1Block) {
    if (!m.intersects(a1, a1 + kL1Block)) continue;
    if (m.covers(a1, kL1Block)) { put(l1, a1 / kL1Block, a1 | kBlockDesc); continue; }
    put(l1, a1 / kL1Block, table(l2));
    for (uint64_t a2 = a1; a2 < a1 + kL1Block; a2 += kL2Block) {
      if (!m.intersects(a2, a2 + kL2Block)) continue;
      if (m.covers(a2, kL2Block)) { put(l2, (a2 - a1) / kL2Block, a2 | kBlockDesc); continue; }
      put(l2, (a2 - a1) / kL2Block, table(l3));
      for (uint64_t a3 = a2; a3 < a2 + kL2Block; a3 += kPage)
        if (m.covers(a3, kPage)) put(l3, (a3 - a2) / kPage, a3 | kPageDesc);
    }
  }
  return used <= max ? used : 0;
}
}  // namespace smmudram

#ifdef KERNEL
extern "C" {
extern uint64_t gPhysBase, gPhysSize;
boolean_t pmap_valid_address(uint64_t pa);
boolean_t pmap_valid_page(ppnum_t pn);
}
namespace smmudram {
inline void collectXnu(Map &m)
{
  collectValidSpan(m, gPhysBase, gPhysSize,
                   [](uint64_t pa) { return pmap_valid_page(ppnum_t(pa / kPage)) != 0; });
  auto validExtra = [](uint64_t pa) {
    return pmap_valid_address(pa) && pmap_valid_page(ppnum_t(pa / kPage)) != 0;
  };
  // SM8750 non-primary DRAM banks: adopted Region 1 (0x880000000..0x8c0000000) and Region 0 (0x80000000..0x100000000).
  appendValidSpan(m, 0x880000000ull, 0x40000000ull, validExtra);
  appendValidSpan(m, 0x80000000ull, 0x80000000ull, validExtra);
}
}  // namespace smmudram
#endif
