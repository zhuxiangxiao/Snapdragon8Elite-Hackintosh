// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for Option A DramStage1.h: collect(), collectValidSpan() over piano's 0x8c0000000..0xe00000000 (21 GiB) physical window
// with carveouts, < kInputLimit clamping, and VMSAv8-64 stage-1 page table build/walk verification.
#include "DramStage1.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <memory>
#include <vector>

using namespace smmudram;

struct Range { uint64_t base, end; };

static uint64_t walk(const std::vector<uint64_t> &pages, uint64_t pa0, uint64_t iova)
{
  auto entry = [&](uint64_t table, uint64_t index) { return pages[(table - pa0) / 8 + index]; };
  uint64_t d = entry(pa0, iova >> 30);
  if ((d & 3) == 1) return (d & ~0xfffull) | (iova & (kL1Block - 1));
  if ((d & 3) != 3) return ~0ull;
  d = entry(d & ~0xfffull, (iova >> 21) & 511);
  if ((d & 3) == 1) return (d & ~0xfffull) | (iova & (kL2Block - 1));
  if ((d & 3) != 3) return ~0ull;
  d = entry(d & ~0xfffull, (iova >> 12) & 511);
  return (d & 3) == 3 ? (d & ~0xfffull) | (iova & (kPage - 1)) : ~0ull;
}

static void testCollectModel()
{
  static const std::vector<Range> granted = {
    {0x81960000, 0x81a00000}, {0x81a40000, 0x81c00000}, {0x81cf4000, 0x81d00000}, {0x82460000, 0x824a0000},
    {0x84800000, 0x84a00000}, {0x89d80000, 0x8ba00000}, {0x9b09c000, 0x9b0a0000}, {0x9eb80000, 0x9ec00000},
    {0xa3e80000, 0xb8000000}, {0xb81c0000, 0xbd930000}, {0xbe360000, 0xd4e23000}, {0xd5100000, 0xd8000000},
    {0xe3720000, 0xf3800000}, {0xfc800000, 0xff800000}, {0x880000000, 0x8af6fd000}, {0x8b0000000, 0x8b5500000},
    {0x8c0000000, 0xc00000000}
  };
  static const std::vector<Range> reserved = {{0xfc800000, 0xff300000}, {0xafff00000, 0xb00000000}};

  const uint64_t base = 0x880000000, end = 0xc00000000;
  std::vector<Range> holes;
  for (size_t i = 15; i < granted.size(); ++i) holes.push_back({granted[i - 1].end, granted[i].base});
  holes.push_back(reserved[1]);
  std::sort(holes.begin(), holes.end(), [](Range a, Range b) { return a.base < b.base; });
  auto excluded = [&](uint64_t pa, uint64_t *b, uint64_t *e) {
    for (const Range &h : holes) if (pa < h.end) { *b = h.base; *e = h.end; return true; }
    return false;
  };
  auto outside = [](unsigned i, uint64_t *b, uint64_t *e) { *b = 0x81000000; *e = 0x100000000; return i == 0; };
  auto valid = [](uint64_t pa) {
    for (const Range &r : reserved) if (pa >= r.base && pa < r.end) return false;
    for (const Range &r : granted) if (pa >= r.base && pa < r.end) return true;
    return false;
  };
  auto m = std::make_unique<Map>();
  collect(*m, base, end - base, excluded, outside, valid);
  assert(!m->overflow);
  uint64_t want = 0;
  for (const Range &r : granted) want += r.end - r.base;
  for (const Range &r : reserved) want -= r.end - r.base;
  assert(m->bytes() == want);

  const unsigned n = buildTables(*m, nullptr, 0, ~0u);
  const uint64_t pa0 = 0x8d0000000;
  std::vector<uint64_t> pages(512 * n, ~0ull);
  assert(n && buildTables(*m, pages.data(), pa0, n) == n && buildTables(*m, pages.data(), pa0, n - 1) == 0);
  for (const Range &r : granted)
    for (uint64_t pa = r.base; pa < r.end; pa += kPage) assert(walk(pages, pa0, pa) == (valid(pa) ? pa : ~0ull));
  for (uint64_t pa : {0x0ull, 0x0a600000ull, 0x80000000ull, 0x81a00000ull, 0xafffa0000ull, 0x8af700000ull, 0xbffffffffull + 1,
                      0xfffffffffull})
    assert(walk(pages, pa0, pa) == ~0ull);
  assert(pages[0x8c0000000 >> 30] == (0x8c0000000 | kBlockDesc));
}

static void testPiano21GiBValidSpan()
{
  // piano physical DRAM span: 0x8c0000000..0xe00000000 (21 GiB), plus carveout holes & >kInputLimit clamp test.
  constexpr uint64_t kBase = 0x8c0000000ull;   // 35 GiB
  constexpr uint64_t kEnd  = 0xe00000000ull;   // 56 GiB (21 GiB total)
  static const Range carveouts[] = {
    {0x9c0000000ull, 0x9c0204000ull},   // 2 MiB + 16 KiB carveout splitting a 1 GiB L1 and 2 MiB L2
    {0xbfff00000ull, 0xc00000000ull},   // 1 MiB ramoops-like carveout at boundary
    {0xd40000000ull, 0xd40001000ull},   // single 4 KiB page hole
  };
  auto m = std::make_unique<Map>();
  // Verify < kInputLimit clamping when span crosses 64 GiB.
  collectValidSpan(*m, 0xf80000000ull, 0x200000000ull, [](uint64_t) { return true; });
  assert(!m->overflow && m->count == 1 && m->runs[0].base == 0xf80000000ull && m->runs[0].end == kInputLimit);
  assert(!m->covers(kInputLimit, kPage));

  // Verify exact 21 GiB window with carveouts using collectValidSpan.
  collectValidSpan(*m, kBase, kEnd - kBase, [](uint64_t pa) {
    for (const Range &h : carveouts)
      if (pa >= h.base && pa < h.end) return false;
    return true;
  });
  assert(!m->overflow && m->count == 4);
  uint64_t expectedBytes = kEnd - kBase;
  for (const Range &h : carveouts) expectedBytes -= (h.end - h.base);
  assert(m->bytes() == expectedBytes);
  assert(!m->covers(0x9c0000000ull, kPage));
  assert(!m->covers(0x9c0203000ull, kPage));
  assert(m->covers(0x9c0204000ull, kPage));
  assert(!m->covers(0xbfff00000ull, kPage));
  assert(!m->covers(0xd40000000ull, kPage));
  assert(m->covers(0xd40001000ull, kPage));

  const unsigned n = buildTables(*m, nullptr, 0, ~0u);
  const uint64_t pa0 = 0x8c0000000ull;
  std::vector<uint64_t> pages(512 * n, ~0ull);
  assert(n && buildTables(*m, pages.data(), pa0, n) == n);
  // Spot-check untouched 1 GiB blocks (0x8c0000000, 0xa00000000) and carved regions.
  assert(pages[0x8c0000000 >> 30] == (0x8c0000000 | kBlockDesc));
  assert(pages[0xa00000000 >> 30] == (0xa00000000 | kBlockDesc));
  for (const uint64_t good : {0x8c0000000ull, 0x9bffff000ull, 0x9c0204000ull, 0xbfefff000ull, 0xc00000000ull, 0xd3ffff000ull,
                              0xd40001000ull, 0xdfffff000ull})
    assert(walk(pages, pa0, good) == good);
  static const uint64_t bads[] = {0x0ull, 0x0a600000ull, 0x80000000ull, 0x8bffff000ull, 0x9c0000000ull, 0x9c0200000ull,
                                  0x9c0203000ull, 0xbfff00000ull, 0xbfffff000ull, 0xd40000000ull, 0xe00000000ull, kInputLimit};
  for (const uint64_t bad : bads)
    assert(walk(pages, pa0, bad) == ~0ull);

  // Split, subtract, empty, and overflow edge cases.
  auto s = std::make_unique<Map>();
  s->add(0x80000000, 0x80400000);
  s->subtract(0x80100800, 0x80200000);
  assert(s->count == 2 && s->covers(0x80000000, 0x100000) && !s->covers(0x80100000, kPage) && s->covers(0x80200000, 0x200000));
  s->subtract(0x80000000, 0x80100000);
  assert(s->count == 1 && s->runs[0].base == 0x80200000);

  auto empty = std::make_unique<Map>();
  collectValidSpan(*empty, kBase, 0, [](uint64_t) { return true; });
  assert(empty->count == 0 && !empty->overflow);
  collectValidSpan(*empty, kInputLimit, 0x100000, [](uint64_t) { return true; });
  assert(empty->count == 0 && !empty->overflow);

  auto o = std::make_unique<Map>();
  for (unsigned i = 0; i <= Map::kMaxRuns; ++i) o->add(uint64_t(i) * 2 * kPage, uint64_t(i) * 2 * kPage + kPage);
  assert(o->overflow && !o->covers(0, kPage) && buildTables(*o, nullptr, 0, ~0u) == 0);
  std::printf("PASS: 21 GiB span %llu MiB in %u table pages; holes and >kInputLimit unmapped\n",
              (unsigned long long)(m->bytes() >> 20), n);
}

static void testAdoptedAppendValidSpan()
{
  auto m = std::make_unique<Map>();
  collectValidSpan(*m, 0x8c0000000ull, 0x40000000ull, [](uint64_t) { return true; });
  // Append adopted Region 1 (0x880000000..0x8b7500000) while leaving the hole 0x8b7500000..0x8c0000000 unmapped.
  appendValidSpan(*m, 0x880000000ull, 0x40000000ull,
                  [](uint64_t pa) { return pa >= 0x880000000ull && pa < 0x8b7500000ull; });
  assert(!m->overflow && m->count == 2);
  assert(m->covers(0x880000000ull, 64));
  assert(!m->covers(0x8b7500000ull, 64));
  assert(m->covers(0x8c0000000ull, 64));
  const unsigned n = buildTables(*m, nullptr, 0, ~0u);
  const uint64_t pa0 = 0x8c0000000ull;
  std::vector<uint64_t> pages(512 * n, ~0ull);
  assert(n && buildTables(*m, pages.data(), pa0, n) == n);
  assert(walk(pages, pa0, 0x880000000ull) == 0x880000000ull);
  assert(walk(pages, pa0, 0x8b74ff000ull) == 0x8b74ff000ull);
  assert(walk(pages, pa0, 0x8b7500000ull) == ~0ull);
  assert(walk(pages, pa0, 0x8bffff000ull) == ~0ull);
  assert(walk(pages, pa0, 0x8c0000000ull) == 0x8c0000000ull);
}

int main()
{
  testCollectModel();
  testPiano21GiBValidSpan();
  testAdoptedAppendValidSpan();
  return 0;
}
