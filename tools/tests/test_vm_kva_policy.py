#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The KVA-bounded compressor policy contract: pure-Python mirrors of
tooling/k27/vm-kva-policy/vm_compressor_kva_policy.h (byte-identical to the
copy embedded in k273 patch 0020) with the 24 GiB no-swap budget math, the
segment-cap invariants, the overflow guards, and the k273 patch-series
syntax/provenance checks (no duplicate numbering, no NUL bytes, valid diff
headers, 0020's MASTER context matching the post-0007/0016 state)."""

import re
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
POLICY = REPO / "tooling" / "k27" / "vm-kva-policy" / "vm_compressor_kva_policy.h"
K273 = REPO / "k27" / "patches" / "k273"

P0018 = K273 / "0018-vm-4k-free-page-and-compressor-reserve-parity.patch"
P0019 = K273 / "0019-vm-share-authenticated-cache-mappings-fixed-pac.patch"
P0020 = K273 / "0020-vm-desktop-sizing-and-kva-bounded-compressor.patch"

GiB = 1 << 30
MiB = 1 << 20
KiB = 1 << 10
UINT32_MAX = (1 << 32) - 1
UINT64_MAX = (1 << 64) - 1


# ---- pure-Python mirrors of vm_compressor_kva_policy.h --------------------

def kva_round_page(val, map_page_size):
    mask = map_page_size - 1
    if val > UINT64_MAX - mask:
        return UINT64_MAX
    return (val + mask) & ~mask


def kva_total_size(segments, seg_allocsize, entry_size, fixed_overhead, map_page_size):
    if map_page_size == 0 or (map_page_size & (map_page_size - 1)) != 0:
        return UINT64_MAX
    arr = kva_round_page(entry_size * segments, map_page_size)
    bufs = kva_round_page(seg_allocsize * segments, map_page_size)
    if arr > UINT64_MAX - bufs:
        return UINT64_MAX
    total = arr + bufs
    if total > UINT64_MAX - fixed_overhead:
        return UINT64_MAX
    return total + fixed_overhead


def kva_budget(avail_va, swap_active):
    kmem_floor = 2 * GiB
    noswap_cap = 6 * GiB
    half = avail_va // 2
    if swap_active:
        return half
    if avail_va <= (4 * GiB):
        return half
    candidate = avail_va - kmem_floor
    if candidate > noswap_cap:
        candidate = noswap_cap
    return candidate if candidate > half else half


def kva_cap_segments(avail_va, swap_active, current_segments, seg_allocsize,
                     entry_size, fixed_overhead, map_page_size):
    budget = kva_budget(avail_va, swap_active)
    if current_segments == 0 or seg_allocsize == 0 or \
            map_page_size == 0 or (map_page_size & (map_page_size - 1)) != 0:
        return 0
    if kva_total_size(current_segments, seg_allocsize, entry_size,
                      fixed_overhead, map_page_size) <= budget:
        return current_segments
    if budget <= fixed_overhead:
        return 0
    per_seg = seg_allocsize + entry_size
    est = (budget - fixed_overhead) // per_seg
    capped = current_segments if est > current_segments else est
    while capped > 0 and kva_total_size(capped, seg_allocsize, entry_size,
                                        fixed_overhead, map_page_size) > budget:
        capped -= 1
    return capped


class TestKvaBudget(unittest.TestCase):
    """The documented expectations: 24 GiB main=22G avail 7.7 GiB no-swap
    -> 5.70 GiB (never the 3.85 GiB half), main=21G avail 8.7 GiB -> 6.00 GiB
    (the cap), 16 GiB swap avail 17.2 GiB -> 8.60 GiB (half), and the
    tight/zero boundaries."""

    def test_24g_main22g_avail77g_noswap_is_570_not_half(self):
        avail = int(7.7 * GiB)
        got = kva_budget(avail, swap_active=False)
        self.assertEqual(got, avail - 2 * GiB)          # candidate path
        self.assertEqual(got, int(5.7 * GiB))           # exactly 5.70 GiB
        self.assertGreater(got, avail // 2)             # never the 3.85 GiB half
        self.assertLessEqual(got, 6 * GiB)              # under the no-swap cap

    def test_24g_main21g_avail87g_noswap_clamps_to_6g(self):
        avail = int(8.7 * GiB)
        got = kva_budget(avail, swap_active=False)
        self.assertEqual(got, 6 * GiB)
        self.assertEqual(got, 6442450944)

    def test_16g_swap_avail172g_is_half_860(self):
        avail = int(17.2 * GiB)
        got = kva_budget(avail, swap_active=True)
        self.assertEqual(got, avail // 2)
        self.assertAlmostEqual(got / GiB, 8.6, places=2)

    def test_tight_3g_noswap_is_half(self):
        self.assertEqual(kva_budget(3 * GiB, swap_active=False), 3 * GiB // 2)
        self.assertEqual(kva_budget(3 * GiB, swap_active=False), 1610612736)

    def test_4g_boundary_noswap_is_half(self):
        # avail <= 4 GiB (inclusive) keeps the half split
        self.assertEqual(kva_budget(4 * GiB, swap_active=False), 2 * GiB)

    def test_just_over_4g_uses_floor_and_cap(self):
        avail = 4 * GiB + 1
        got = kva_budget(avail, swap_active=False)
        self.assertEqual(got, avail - 2 * GiB)

    def test_zero_and_tiny(self):
        self.assertEqual(kva_budget(0, swap_active=False), 0)
        self.assertEqual(kva_budget(0, swap_active=True), 0)
        self.assertEqual(kva_budget(1024, swap_active=False), 512)

    def test_cap_binds_only_while_above_half(self):
        # the formula is max(half, min(avail - floor, cap)): the 6 GiB cap
        # binds while it stays above half (avail < 12 GiB); beyond that the
        # 50/50 half dominates in both modes
        self.assertEqual(kva_budget(8 * GiB, swap_active=False), 6 * GiB)
        self.assertEqual(kva_budget(100 * GiB, swap_active=False), 50 * GiB)
        self.assertEqual(kva_budget(100 * GiB, swap_active=True), 50 * GiB)


class TestKvaCapSegments(unittest.TestCase):
    SEG = 2 * MiB          # c_seg_allocsize-class segment size
    ENTRY = 64             # sizeof(union c_segu)-class entry size
    PAGE = 4096

    def test_invalid_inputs_return_zero(self):
        self.assertEqual(kva_cap_segments(100 * GiB, True, 0, self.SEG, self.ENTRY, 0, self.PAGE), 0)
        self.assertEqual(kva_cap_segments(100 * GiB, True, 100, 0, self.ENTRY, 0, self.PAGE), 0)
        self.assertEqual(kva_cap_segments(100 * GiB, True, 100, self.SEG, self.ENTRY, 0, 0), 0)
        self.assertEqual(kva_cap_segments(100 * GiB, True, 100, self.SEG, self.ENTRY, 0, 3000), 0)

    def test_keeps_current_when_it_fits(self):
        avail = 100 * GiB
        got = kva_cap_segments(avail, True, 100, self.SEG, self.ENTRY, 128 * KiB, self.PAGE)
        self.assertEqual(got, 100)

    def test_shrink_invariants(self):
        avail = 5 * GiB                       # no-swap: budget = 3 GiB
        budget = kva_budget(avail, swap_active=False)
        self.assertEqual(budget, 3 * GiB)
        current = 1600
        capped = kva_cap_segments(avail, False, current, self.SEG, self.ENTRY, 0, self.PAGE)
        self.assertLess(capped, current)
        self.assertGreater(capped, 0)
        self.assertLessEqual(kva_total_size(capped, self.SEG, self.ENTRY, 0, self.PAGE), budget)
        self.assertGreater(kva_total_size(capped + 1, self.SEG, self.ENTRY, 0, self.PAGE), budget)

    def test_budget_below_overhead_returns_zero(self):
        got = kva_cap_segments(3 * GiB, False, 100, self.SEG, self.ENTRY, 4 * GiB, self.PAGE)
        self.assertEqual(got, 0)

    def test_overflow_bounded(self):
        # UINT32_MAX segments with a 2 MiB segment size must not wrap. At
        # 8 GiB no-swap avail the budget is exactly the 6 GiB cap -> at most
        # 3072 segments; at 100 GiB the budget is the 50 GiB half -> still
        # finite and far below UINT32_MAX, with total(capped) <= budget.
        capped = kva_cap_segments(8 * GiB, False, UINT32_MAX, self.SEG, self.ENTRY, 0, self.PAGE)
        self.assertLessEqual(capped, 3072)
        self.assertLess(capped, UINT32_MAX)
        budget = kva_budget(8 * GiB, swap_active=False)
        self.assertEqual(budget, 6 * GiB)
        self.assertLessEqual(kva_total_size(capped, self.SEG, self.ENTRY, 0, self.PAGE), budget)
        capped = kva_cap_segments(100 * GiB, False, UINT32_MAX, self.SEG, self.ENTRY, 0, self.PAGE)
        self.assertLess(capped, UINT32_MAX)
        budget = kva_budget(100 * GiB, swap_active=False)
        self.assertLessEqual(kva_total_size(capped, self.SEG, self.ENTRY, 0, self.PAGE), budget)

    def test_total_size_overflow_paths(self):
        # both products near UINT64_MAX -> the sum check trips
        self.assertEqual(kva_total_size(UINT32_MAX, UINT32_MAX, UINT32_MAX, 0, self.PAGE), UINT64_MAX)
        # fixed overhead near UINT64_MAX -> the overhead check trips
        self.assertEqual(kva_total_size(1, self.PAGE, self.ENTRY, UINT64_MAX, self.PAGE), UINT64_MAX)
        # invalid page size short-circuits
        self.assertEqual(kva_total_size(1, self.PAGE, self.ENTRY, 0, 0), UINT64_MAX)
        self.assertEqual(kva_total_size(1, self.PAGE, self.ENTRY, 0, 3000), UINT64_MAX)

    def test_round_page_overflow(self):
        self.assertEqual(kva_round_page(UINT64_MAX, self.PAGE), UINT64_MAX)
        self.assertEqual(kva_round_page(UINT64_MAX - 8, self.PAGE), UINT64_MAX)


class TestPolicyHeaderParity(unittest.TestCase):
    """The tooling copy and the 0020-embedded copy are byte-identical."""

    def test_embedded_copy_matches_tooling_copy(self):
        text = P0020.read_text()
        marker = "diff --git a/osfmk/vm/vm_compressor_kva_policy.h b/osfmk/vm/vm_compressor_kva_policy.h"
        self.assertIn(marker, text)
        section = text[text.index(marker) + len(marker):]
        section = section.split("\ndiff --git ", 1)[0]
        added = []
        in_hunk = False
        for line in section.splitlines():
            if line.startswith("@@"):
                in_hunk = True
                continue
            if not in_hunk:
                continue
            if line.startswith("+"):
                added.append(line[1:])
        embedded = "".join(l + "\n" for l in added)
        if re.search(r"^\\ No newline at end of file", section, re.M):
            embedded = embedded[:-1]
        self.assertEqual(embedded, POLICY.read_text())

    def test_tooling_copy_has_the_budget_functions(self):
        text = POLICY.read_text()
        self.assertIn("vm_compressor_kva_budget(uint64_t avail_va, bool swap_active)", text)
        self.assertIn("vm_compressor_kva_cap_segments(uint64_t avail_va, bool swap_active", text)
        self.assertIn("SPDX-License-Identifier: APSL-2.0", text)


class TestPatchSeriesSyntax(unittest.TestCase):
    """Every k273 patch: no NUL bytes, valid diff structure, unique number."""

    PATCHES = (P0018, P0019, P0020)

    def test_no_nul_bytes(self):
        for p in self.PATCHES:
            self.assertNotIn(b"\0", p.read_bytes(), f"NUL byte in {p.name}")

    def test_diff_structure(self):
        for p in self.PATCHES:
            text = p.read_text()
            self.assertTrue(re.search(r"^diff --git a/\S+ b/\S+", text, re.M), p.name)
            # every hunk header is well formed; every file section has ---/+++
            sections = re.split(r"^diff --git ", text, flags=re.M)[1:]
            self.assertGreater(len(sections), 0, p.name)
            for sec in sections:
                self.assertTrue(re.search(r"^a/\S+ b/\S+", sec, re.M), p.name)
                self.assertTrue(re.search(r"^--- ", sec, re.M), p.name)
                self.assertTrue(re.search(r"^\+\+\+ ", sec, re.M), p.name)
            self.assertTrue(re.search(r"^@@ -\d+(?:,\d+)? \+\d+(?:,\d+)? @@", text, re.M), p.name)

    def test_no_duplicate_numbers_in_k273(self):
        nums = [p.name.split("-", 1)[0] for p in sorted(K273.glob("*.patch"))]
        dupes = {n for n in nums if nums.count(n) > 1}
        self.assertEqual(dupes, set())

    def test_0018_markers(self):
        text = P0018.read_text()
        self.assertIn("page_scale", text)
        self.assertIn("((PAGE_SHIFT == 12) ? 512 : 128)", text)
        self.assertIn("osfmk/vm/vm_pageout.c", text)
        self.assertIn("osfmk/vm/vm_compressor_xnu.h", text)

    def test_0019_markers(self):
        text = P0019.read_text()
        self.assertIn('TUNABLE(int, vm_shared_auth_enable, "vm_shared_auth", 1);', text)
        self.assertIn("if (vm_shared_auth_enable && use_ptr_auth && task->jop_pid == ml_default_jop_pid()) {", text)
        self.assertIn("pager_jop_key = (vm_shared_auth_enable && si->si_ptrauth) ? ml_default_jop_pid() : 0;", text)
        self.assertIn("bsd/vm/vm_unix.c", text)
        self.assertIn("osfmk/vm/vm_shared_region.c", text)
        self.assertIn("+#if defined(BCM2837) && !HAS_PARAVIRTUALIZED_PAC", text)
        self.assertNotIn("!XNU_VM_GUEST", text)

    def test_0020_master_context_matches_post_0007_0016_state(self):
        text = P0020.read_text()
        # the KERNEL_DEV documentation line (post-0016) carries no mach_assert
        # or proc_ref_debug anywhere in the patch
        for line in text.splitlines():
            if "KERNEL_DEV" in line:
                self.assertNotIn("mach_assert", line)
                self.assertNotIn("proc_ref_debug", line)
        # the desktop-sizing swaps, as removed/added documentation lines
        self.assertTrue(re.search(r"^-#  KERNEL_BASE =.*xsmall msgb_small", text, re.M))
        self.assertTrue(re.search(r"^\+#  KERNEL_BASE =.*medium msgb_large", text, re.M))
        self.assertTrue(re.search(r"^-#  VM_BASE =.*jetsam freeze", text, re.M))
        self.assertTrue(re.search(r"^\+#  VM_BASE =.*encrypted_swap", text, re.M))

    def test_0020_other_markers(self):
        text = P0020.read_text()
        self.assertIn("#if defined(XNU_VM_GUEST) && !defined(ARM_LARGE_MEMORY)", text)
        self.assertIn("vm_compressor_fit_kva", text)
        self.assertIn("VM_CONFIG_SWAP_IS_ACTIVE", text)
        self.assertIn("assert(compressor_size <= vm_compressor_kva_budget(avail_va, VM_CONFIG_SWAP_IS_ACTIVE));", text)
        self.assertIn("memorystatus_respond_to_compressor_exhaustion();", text)
        self.assertNotIn("vm_compressor_backing_store.c", text)
        self.assertIn("-#define ZONE_MAP_VA_SIZE        (12ULL << 30)", text)
        self.assertIn("+#define ZONE_MAP_VA_SIZE        (8ULL << 30)", text)


if __name__ == "__main__":
    unittest.main()