#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Geometry and contract checks for the 22 GiB adopted window.

Mirrors firmware/patches/darwinboot/0005-*.patch's MemoryAdoption.h in pure
Python (the C header is checked for byte/value identity against the mirror),
then exercises the tooling chain end to end on synthetic ADTs:
adt_extra_ram.add_memory_adoption_placeholders, make-piano-adt.dram_size_for /
dram_grow_22g_command, check-ram-window.validate_region0_outside_runs /
valid_window, and check-kc-gates.gate6a_adt_boot_properties. Also checks the
k273 0021 patch's adoption-mechanism markers and the zero-internal-label rule.

Run: python3 -m unittest tools/tests/test_memory_adoption_geometry.py -q
"""
import importlib.util
import re
import struct
import sys
import tempfile
import unittest
from pathlib import Path

DEVICE = Path(__file__).resolve().parents[2]
PATCH_0005 = DEVICE / "firmware/patches/darwinboot/0005-DarwinBoot-22g-excluded-and-region0-outside-adoption.patch"
PATCH_0021 = DEVICE / "k27/patches/k273/0021-vm-adopt-outside-dram-and-excluded-region1-holes.patch"
PATCH_0029 = DEVICE / "k27/patches/k273/0029-vm-memwired-booter-size-accounting.patch"
PATCH_0030 = DEVICE / "k27/patches/k273/0030-vm-preserve-transient-shared-cache-page-faults.patch"


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


adt_extra_ram = load_module("adt_extra_ram_geo", DEVICE / "tooling/adt/adt_extra_ram.py")
make_piano_adt = load_module("make_piano_adt_geo", DEVICE / "tooling/adt/make-piano-adt.py")
check_ram_window = load_module("check_ram_window_geo", DEVICE / "tooling/adt/check-ram-window.py")
kc_gates = load_module("check_kc_gates_geo", DEVICE / "tools/check-kc-gates.py")

MiB = 1 << 20
GiB = 1 << 30

# --- the mirror of MemoryAdoption.h's data (checked for identity below) ---
REGION0_BASE = 0x80000000
REGION0_END = 0x100000000
REGION1_BASE = 0x880000000
REGION1_END = 0x8c0000000
REGION2_END = 0xe00000000
WINDOW_22G = 0x580000000

BLACKLIST = (
    (0x80000000, 0x89e00000),
    (0x9b000000, 0xa7000000),
    (0xb8000000, 0xbd980000),
    (0xd4e00000, 0xd4f00000),
    (0xd7f00000, 0xd8000000),
    (0xd8000000, 0xe3800000),
    (0xf3800000, 0x100000000),
)
HOLES = (
    (0x8af6fd000, 0x8b0000000),
    (0x8b5500000, 0x8b5700000),
    (0x8b7500000, 0x8c0000000),
)
BANKS = (
    (0x80000000, 0x80000000),
    (0x880000000, 0x180000000),
    (0xa00000000, 0x400000000),
)
PIL = (
    (0x89e00000, 0x11200000),
)
# The post-EBS reclaimable Kernel staging window (piano-outside-kernel=1,
# default 1): mirror of DARWIN_KERNEL_REGION_BASE/END in the 0005 patch.
KERNEL_REGION_BASE = 0xa8000000
KERNEL_REGION_END = 0xb8000000
ADOPTED_RUNS = (
    (REGION1_BASE, 0x8af6fd000),
    (0x8b0000000, 0x8b5500000),
    (0x8b5700000, 0x8b7500000),
    (REGION1_END, REGION2_END),
)

ADOPTED_MAX_RUNS = 17
EXCLUDED_MAX_RUNS = 16
LEGACY_WINDOW_MAX = 0x540000000
BLOCK_ALIGN = 0x200000

EFI_RESERVED = 0
EFI_LOADER_CODE = 1
EFI_LOADER_DATA = 2
EFI_BS_CODE = 3
EFI_BS_DATA = 4
EFI_CONVENTIONAL = 7
EFI_RUNTIME_ATTR = 0x8000000000000000


def excluded_reserve(window_size):
    """Mirror of DarwinMemExcludedReserve: the span's 1/64, at least 32 MiB."""
    return max(window_size // 64, 32 * MiB)


def check_reserve_fits(window_base, top_of_kernel_data, window_size, first_hole_base):
    """Mirror of DarwinMemCheckReserveFits."""
    return (top_of_kernel_data > window_base and
            top_of_kernel_data + excluded_reserve(window_size) <= first_hole_base)


def plan_adopted_window(regions, kernel_block_offset, requested_window, boot_used_bytes,
                        max_runs=ADOPTED_MAX_RUNS, max_holes=EXCLUDED_MAX_RUNS):
    """Pure mirror of DarwinMemPlanAdoptedWindow. Returns
    (runs, holes, window_base, window_size) or None fail-closed."""
    if not regions or max_runs == 0 or max_holes == 0:
        return None
    if kernel_block_offset >= BLOCK_ALIGN or (kernel_block_offset & 0xfff) != 0:
        return None
    if (requested_window <= LEGACY_WINDOW_MAX or requested_window > WINDOW_22G or
            (requested_window & (BLOCK_ALIGN - 1)) != 0):
        return None
    if boot_used_bytes == 0 or boot_used_bytes > requested_window:
        return None
    window_base = REGION1_BASE + kernel_block_offset
    max_window_end = min(window_base + requested_window, REGION2_END)
    if max_window_end <= window_base:
        return None
    for base, size, _, _ in regions:
        if size == 0 or base > (1 << 64) - 1 - size:
            return None
    runs = []
    cursor = window_base
    while cursor < max_window_end:
        conv = False
        blocked = False
        nxt = max_window_end
        for base, size, rtype, attr in regions:
            rend = base + size
            if rend <= cursor or base >= max_window_end:
                continue
            if base > cursor:
                nxt = min(nxt, base)
                continue
            nxt = min(nxt, rend)
            if rtype == EFI_CONVENTIONAL and not (attr & EFI_RUNTIME_ATTR):
                conv = True
            else:
                blocked = True
        if conv and not blocked:
            seg_s = (cursor + 0xfff) & ~0xfff
            seg_e = nxt & ~0xfff
            if seg_s < seg_e:
                if runs and runs[-1][1] == seg_s:
                    runs[-1] = (runs[-1][0], seg_e)
                elif len(runs) < max_runs:
                    runs.append((seg_s, seg_e))
                else:
                    return None
        if nxt <= cursor:
            return None
        cursor = nxt
    if not runs or runs[0][0] != window_base or runs[-1][1] <= window_base:
        return None
    avail_span = (runs[-1][1] - window_base) & ~(BLOCK_ALIGN - 1)
    wsize = requested_window if avail_span >= requested_window else avail_span
    if wsize <= LEGACY_WINDOW_MAX:
        return None
    wend = window_base + wsize
    while runs and runs[-1][0] >= wend:
        runs.pop()
    if not runs:
        return None
    if runs[-1][1] > wend:
        runs[-1] = (runs[-1][0], wend)
    first_hole = runs[0][1] if len(runs) > 1 else min(runs[0][1], wend)
    if boot_used_bytes > wend - window_base:
        return None
    if not check_reserve_fits(window_base, window_base + boot_used_bytes, wsize, first_hole):
        return None
    holes = []
    total_excluded = 0
    for i in range(len(runs) - 1):
        gap = runs[i + 1][0] - runs[i][1]
        if len(holes) >= max_holes:
            return None
        holes.append((runs[i][1], gap))
        total_excluded += gap
    if runs[-1][1] < wend:
        gap = wend - runs[-1][1]
        if len(holes) >= max_holes:
            return None
        holes.append((runs[-1][1], gap))
        total_excluded += gap
    if total_excluded >= wsize or (wsize - total_excluded) <= LEGACY_WINDOW_MAX:
        return None
    return runs, holes, window_base, wsize


def reclaimable(type_, attr):
    """Mirror of DarwinMemReclaimableEfiType."""
    if attr & EFI_RUNTIME_ATTR:
        return False
    return type_ in (EFI_CONVENTIONAL, EFI_BS_CODE, EFI_BS_DATA, EFI_LOADER_CODE, EFI_LOADER_DATA)


def _map_walk(base, end, entries, accept):
    """Segment walk over the map entries; yields kept (base, end) segments."""
    cursor = base
    while cursor < end:
        present = False
        held = False
        nxt = end
        for entry_base, entry_size, entry_type, entry_attr in entries:
            if entry_size == 0:
                continue
            start = entry_base
            dend = start + entry_size
            if dend <= cursor:
                continue
            if start >= end:
                nxt = min(nxt, start)
                continue
            if start > cursor:
                nxt = min(nxt, start)
                continue
            present = True
            if not accept(entry_type, entry_attr):
                held = True
            nxt = min(nxt, dend)
        if present and not held:
            yield cursor, nxt
        if nxt <= cursor:
            nxt = cursor + 1
        cursor = nxt


def finalize_outside(abl_memory, abl_reserved, allow_pil, entries, max_pairs=64,
                     allow_kernel=False):
    """Pure mirror of DarwinMemFinalizeOutside; returns sorted (base, size)
    pairs (4 KiB aligned, merged) or raises OverflowError on a full table."""
    if not abl_memory:
        return []
    candidates = []
    for base, end in abl_memory:
        lo = max(base, REGION0_BASE)
        hi = min(end, REGION0_END)
        if lo < hi:
            candidates.append((lo, hi))
    for lo, hi in list(abl_reserved) + list(BLACKLIST):
        kept = []
        for base, end in candidates:
            if end <= lo or base >= hi:
                kept.append((base, end))
                continue
            if base < lo:
                kept.append((base, lo))
            if end > hi:
                kept.append((hi, end))
        candidates = kept
        if len(candidates) > max_pairs * 2:
            raise OverflowError("candidate table full")
    pil_ok = []
    if allow_pil:
        for base, size in PIL:
            end = base + size
            covered = _fully_covered(abl_memory, base, end)
            overlaps = any(lo < end and base < hi for lo, hi in BLACKLIST)
            reserved_overlap = any(lo < end and base < hi for lo, hi in abl_reserved)
            if not covered or overlaps or reserved_overlap:
                continue
            ok = True
            # the PIL candidate needs the whole range covered by reserved,
            # non-runtime entries only. Atomic interval shrink: next starts
            # at end and only moves down, so an out-of-order or overlapping
            # runtime / non-reserved entry is never crossed.
            cursor = base
            while cursor < end and ok:
                present = False
                nxt = end
                for entry_base, entry_size, entry_type, entry_attr in entries:
                    if entry_size == 0:
                        continue
                    start = entry_base
                    dend = start + entry_size
                    if dend <= cursor or start >= end:
                        continue
                    if start > cursor:
                        nxt = min(nxt, start)
                        continue
                    present = True
                    if entry_type != EFI_RESERVED or (entry_attr & EFI_RUNTIME_ATTR):
                        ok = False
                        break
                    nxt = min(nxt, dend)
                if not ok:
                    break
                if not present or nxt <= cursor:
                    ok = False
                    break
                cursor = nxt
            if ok:
                pil_ok.append((base, end))
    kernel_ok = []
    if allow_kernel:
        base, end = KERNEL_REGION_BASE, KERNEL_REGION_END
        covered = _fully_covered(abl_memory, base, end)
        overlaps = any(lo < end and base < hi for lo, hi in BLACKLIST)
        reserved_overlap = any(lo < end and base < hi for lo, hi in abl_reserved)
        if covered and not overlaps and not reserved_overlap:
            ok = True
            # the Kernel window needs every segment covered by non-runtime
            # EfiReservedMemoryType or reclaimable entries only (atomic
            # interval shrink, as the C header's walk).
            cursor = base
            while cursor < end and ok:
                present = False
                nxt = end
                for entry_base, entry_size, entry_type, entry_attr in entries:
                    if entry_size == 0:
                        continue
                    start = entry_base
                    dend = start + entry_size
                    if dend <= cursor or start >= end:
                        continue
                    if start > cursor:
                        nxt = min(nxt, start)
                        continue
                    present = True
                    if entry_attr & EFI_RUNTIME_ATTR or (
                            entry_type != EFI_RESERVED and not reclaimable(entry_type, entry_attr)):
                        ok = False
                        break
                    nxt = min(nxt, dend)
                if not ok:
                    break
                if not present or nxt <= cursor:
                    ok = False
                    break
                cursor = nxt
            if ok:
                kernel_ok.append((base, end))
    kept = []
    for base, end in candidates:
        for seg_base, seg_end in _map_walk(base, end, entries, reclaimable):
            # online merge of adjacent segments, as the C header does
            if kept and kept[-1][1] == seg_base:
                kept[-1] = (kept[-1][0], seg_end)
            elif len(kept) < max_pairs * 2:
                kept.append((seg_base, seg_end))
            else:
                raise OverflowError("kept table full")
    # validated PIL and Kernel candidates join whole; the reclaimable walk
    # above is for the conventional envelope pieces only
    joined = pil_ok + kernel_ok
    if joined:
        if len(kept) + len(joined) > max_pairs * 2:
            raise OverflowError("kept table full")
        kept.extend(joined)
    kept.sort()
    pairs = []
    for base, end in kept:
        base = (base + 0xfff) & ~0xfff
        end = end & ~0xfff
        if base >= end:
            continue
        if pairs and base <= pairs[-1][0] + pairs[-1][1]:
            prev_base, prev_size = pairs[-1]
            pairs[-1] = (prev_base, max(prev_base + prev_size, end) - prev_base)
            continue
        if len(pairs) >= max_pairs:
            raise OverflowError("pair table full")
        pairs.append((base, end - base))
    return pairs


def _fully_covered(ranges, base, end):
    cursor = base
    while cursor < end:
        found = False
        nxt = cursor
        for r_base, r_end in ranges:
            if r_end <= cursor or r_base >= end:
                continue
            found = True
            nxt = max(nxt, r_end)
        if not found or nxt <= cursor:
            return False
        cursor = min(nxt, end)
    return True


def patch_lines(path):
    return path.read_text().split("\n")


def patch_block(text, marker):
    """The patch's added lines from `marker` up to the next blank-ish anchor."""
    lines = text.split("\n")
    start = None
    for i, ln in enumerate(lines):
        if marker in ln:
            start = i
            break
    if start is None:
        return []
    out = []
    for ln in lines[start:]:
        if ln.startswith("+") and ln.rstrip().endswith(("};", "}")) and out:
            out.append(ln)
            break
        out.append(ln)
    return out


def parse_pairs_from_patch(text, block_marker):
    """Extract (base, end/size) ULL pairs from the patch's added lines of a
    block introduced by block_marker."""
    block = patch_block(text, block_marker)
    pairs = []
    for ln in block:
        m = re.search(r"\+\s*\{(0x[0-9a-f]+)ULL,\s*(0x[0-9a-f]+)ULL\}", ln)
        if m:
            pairs.append((int(m.group(1), 16), int(m.group(2), 16)))
    return pairs


def pack(node):
    """One ADT node: (props, children) with props = [(name, value)]."""
    props, children = node
    out = struct.pack("<II", len(props), len(children))
    for name, value in props:
        out += name.encode().ljust(32, b"\0")
        out += struct.pack("<I", len(value))
        out += value + bytes(((-len(value)) & 3))
    for child in children:
        out += pack(child)
    return out


SYNTHETIC_UDID = bytes.fromhex("0123456789abcdef0123456789abcdef")


def synth_adt(extra_chosen=(), boot_args=b"piano-dpu-modes=120", dram_base=0x8c0000000,
              dram_size=0x340000000, request=0x53fe00000):
    chosen = [("name", b"chosen\0"),
              ("dram-base", struct.pack("<Q", dram_base)),
              ("dram-size", struct.pack("<Q", dram_size)),
              ("unique-device-id", SYNTHETIC_UDID),
              ("text-fixups", b"<dict><key>Storage,/PlistFile,</key><string>/System/Library/Extensions</string></dict>"),
              ("root-matching", b"<dict><key>IOProviderClass</key><string>IOMedia</string></dict>"),
              ("piano-boot-args-ram", boot_args)]
    if request is not None:
        chosen.append(("darwinboot-memory-size", struct.pack("<Q", request)))
    chosen += list(extra_chosen)
    root = [("name", b"\0"), ("model", b"Mac17,11\0"),
            ("serial-number", b"DVMPIANO001".ljust(32, b"\0")),
            ("#address-cells", struct.pack("<I", 2)),
            ("#size-cells", struct.pack("<I", 2))]
    defaults = [("name", b"defaults\0"), ("no-effaceable-storage", struct.pack("<I", 1))]
    return pack((root, [(chosen, []), (defaults, [])]))


# The synthetic final map over region0 used by the simulation tests: the four
# conventional fragments, EfiReservedMemoryType over the two PIL candidates.
TEST_MAP = (
    (0xa7000000, 0x11000000, EFI_CONVENTIONAL, 0),
    (0xbd980000, 0x17480000, EFI_CONVENTIONAL, 0),
    (0xd4f00000, 0x3000000, EFI_CONVENTIONAL, 0),
    (0xe3800000, 0x10000000, EFI_CONVENTIONAL, 0),
    (0x89e00000, 0x11200000, EFI_RESERVED, 0),
    (0x9ee00000, 0x4600000, EFI_RESERVED, 0),
)
ABL_MEMORY = ((REGION0_BASE, REGION0_END),)


class TestBlacklistMirror(unittest.TestCase):
    def test_mirror_shape(self):
        self.assertEqual(len(BLACKLIST), 7)
        prev_end = None
        for base, end in BLACKLIST:
            self.assertGreaterEqual(base, REGION0_BASE)
            self.assertLessEqual(end, REGION0_END)
            self.assertLess(base, end)
            self.assertEqual(base % 0x1000, 0)
            self.assertEqual(end % 0x1000, 0)
            if prev_end is not None:
                self.assertLessEqual(prev_end, base)
            prev_end = end

    def test_adsp_overlap_sealed(self):
        base, end = BLACKLIST[2]
        self.assertEqual(base, 0xb8000000)
        self.assertEqual(end, 0xbd980000)
        self.assertGreaterEqual(0xbd930000, base)
        self.assertLessEqual(0xbd980000, end)
        self.assertEqual(0xbd980000 - 0xbd930000, 0x50000)   # 320 KiB
        # pil-tail (0x9ee00000..0xa3400000, 70 MiB) is sealed inside entry 1 for DSP DMA.
        self.assertLessEqual(BLACKLIST[1][0], 0x9ee00000)
        self.assertGreaterEqual(BLACKLIST[1][1], 0xa3400000)

    def test_patch_byte_identity(self):
        text = PATCH_0005.read_text()
        pairs = parse_pairs_from_patch(text, "DarwinPianoRegion0Blacklist[7]")
        self.assertEqual(pairs, list(BLACKLIST))
        self.assertNotIn("DarwinPianoRegion1Holes", text)
        self.assertNotIn("DarwinPianoAdoptedRuns", text)
        self.assertIn("DarwinMemPlanAdoptedWindow", text)
        banks = parse_pairs_from_patch(text, "DarwinPianoDramBanks[3]")
        self.assertEqual(banks, list(BANKS))
        pil = parse_pairs_from_patch(text, "DarwinPianoPilCandidates[1]")
        self.assertEqual(pil, list(PIL))


class TestDynamicAdoptedWindow(unittest.TestCase):
    OS405_MAP = (
        (0x880000000, 754 * MiB, EFI_CONVENTIONAL, 0),
        (0x8b0000000, 20 * MiB, EFI_CONVENTIONAL, 0),
        (0x8b1800000, 28 * MiB, EFI_CONVENTIONAL, 0),
        (0x8c0000000, 21 * GiB, EFI_CONVENTIONAL, 0),
    )
    LEGACY_3HOLE_MAP = (
        (0x880000000, 0x2f6fd000, EFI_CONVENTIONAL, 0),
        (0x8b0000000, 0x5500000, EFI_CONVENTIONAL, 0),
        (0x8b5700000, 0x1e00000, EFI_CONVENTIONAL, 0),
        (0x8c0000000, 21 * GiB, EFI_CONVENTIONAL, 0),
    )

    def test_os405_live_layout(self):
        plan = plan_adopted_window(self.OS405_MAP, 0, 0x57fe00000, 0x10000000)
        self.assertIsNotNone(plan)
        runs, holes, wbase, wsize = plan
        self.assertEqual(wbase, REGION1_BASE)
        self.assertEqual(wsize, 0x57fe00000)
        self.assertEqual(len(runs), 4)
        self.assertEqual(holes, [
            (0x8af200000, 14 * MiB),
            (0x8b1400000, 4 * MiB),
            (0x8b3400000, 204 * MiB),
        ])
        excluded = sum(sz for _, sz in holes)
        self.assertEqual(excluded, 222 * MiB)
        main_net = wsize - excluded
        self.assertAlmostEqual(main_net / GiB, 21.78, delta=0.01)
        self.assertAlmostEqual((main_net + 948 * MiB + MiB // 2) / GiB, 22.71, delta=0.01)
        self.assertAlmostEqual((main_net + 1222 * MiB + MiB // 2) / GiB, 22.97, delta=0.01)

    def test_legacy_three_hole_layout(self):
        plan = plan_adopted_window(self.LEGACY_3HOLE_MAP, 0, 0x57fe00000, 0x10000000)
        self.assertIsNotNone(plan)
        runs, holes, _, wsize = plan
        self.assertEqual(len(runs), 4)
        self.assertEqual(holes, [(b, e - b) for b, e in HOLES])
        self.assertEqual(sum(sz for _, sz in holes), 0x9603000)
        self.assertEqual(wsize, 0x57fe00000)

    def test_zero_hole_full_22g(self):
        plan = plan_adopted_window(
            ((REGION1_BASE, WINDOW_22G, EFI_CONVENTIONAL, 0),),
            0, WINDOW_22G, 0x10000000)
        self.assertIsNotNone(plan)
        runs, holes, wbase, wsize = plan
        self.assertEqual(runs, [(REGION1_BASE, REGION2_END)])
        self.assertEqual(holes, [])
        self.assertEqual(wbase, REGION1_BASE)
        self.assertEqual(wsize, WINDOW_22G)

    def test_nonzero_kernel_offset_clamps_region2_end(self):
        plan = plan_adopted_window(self.OS405_MAP, 0x4000, WINDOW_22G, 0x10000000)
        self.assertIsNotNone(plan)
        runs, holes, wbase, wsize = plan
        self.assertEqual(wbase, REGION1_BASE + 0x4000)
        self.assertEqual(wsize, 0x57fe00000)
        self.assertEqual(runs[0][0], REGION1_BASE + 0x4000)
        self.assertEqual(runs[-1][1], wbase + wsize)
        self.assertEqual(len(holes), 3)

    def test_fragmented_200_adjacent_merge(self):
        frags = tuple((REGION1_BASE + i * MiB, MiB, EFI_CONVENTIONAL, 0) for i in range(200))
        rest = (
            (REGION1_BASE + 200 * MiB, 554 * MiB, EFI_CONVENTIONAL, 0),
            (0x8b0000000, 20 * MiB, EFI_CONVENTIONAL, 0),
            (0x8b1800000, 28 * MiB, EFI_CONVENTIONAL, 0),
            (0x8c0000000, 21 * GiB, EFI_CONVENTIONAL, 0),
        )
        plan = plan_adopted_window(frags + rest, 0, 0x57fe00000, 0x10000000)
        self.assertIsNotNone(plan)
        runs, holes, _, _ = plan
        self.assertEqual(len(runs), 4)
        self.assertEqual(runs[0], (REGION1_BASE, 0x8af200000))
        self.assertEqual(len(holes), 3)

    def test_top_of_dram_reserved_trim(self):
        trimmed = (
            (0x880000000, 754 * MiB, EFI_CONVENTIONAL, 0),
            (0x8b0000000, 20 * MiB, EFI_CONVENTIONAL, 0),
            (0x8b1800000, 28 * MiB, EFI_CONVENTIONAL, 0),
            (0x8c0000000, 21 * GiB - 6 * MiB, EFI_CONVENTIONAL, 0),
            (0xdffa00000, 6 * MiB, EFI_RESERVED, 0),
        )
        plan = plan_adopted_window(trimmed, 0, 0x57fe00000, 0x10000000)
        self.assertIsNotNone(plan)
        _, holes, _, wsize = plan
        self.assertEqual(wsize, WINDOW_22G - 6 * MiB)
        self.assertEqual(len(holes), 3)

    def test_fail_closed_edge_cases(self):
        # >16 holes fails closed
        many = [(REGION1_BASE, 700 * MiB, EFI_CONVENTIONAL, 0)]
        for i in range(16):
            many.append((0x8b0000000 + i * 2 * MiB, MiB, EFI_CONVENTIONAL, 0))
        many.append((0x8c0000000, 21 * GiB, EFI_CONVENTIONAL, 0))
        self.assertIsNone(plan_adopted_window(tuple(many), 0, 0x57fe00000, 0x10000000))

        # reserve does not fit (first hole at +400 MiB, boot_used 100 MiB + 352 MiB reserve)
        tight = (
            (REGION1_BASE, 400 * MiB, EFI_CONVENTIONAL, 0),
            (0x8c0000000, 21 * GiB, EFI_CONVENTIONAL, 0),
        )
        self.assertIsNone(plan_adopted_window(tight, 0, 0x57fe00000, 100 * MiB))

        # net usable <= 21 GiB fails closed (1.25 GiB hole inside 22 GiB window)
        huge_hole = (
            (REGION1_BASE, 768 * MiB, EFI_CONVENTIONAL, 0),
            (0x900000000, 20 * GiB, EFI_CONVENTIONAL, 0),
        )
        self.assertIsNone(plan_adopted_window(huge_hole, 0, 0x57fe00000, 0x10000000))

        # overlapping reserved or runtime descriptor punches a hole
        overlap = (
            (REGION1_BASE, WINDOW_22G, EFI_CONVENTIONAL, 0),
            (0x8af200000, 14 * MiB, EFI_RESERVED, 0),
            (0x8c1000000, 2 * MiB, EFI_CONVENTIONAL, EFI_RUNTIME_ATTR),
        )
        plan = plan_adopted_window(overlap, 0, 0x57fe00000, 0x10000000)
        self.assertIsNotNone(plan)
        runs, holes, _, _ = plan
        self.assertEqual(len(runs), 3)
        self.assertEqual(holes, [(0x8af200000, 14 * MiB), (0x8c1000000, 2 * MiB)])


class TestHolesAndReserve(unittest.TestCase):
    def test_hole_sizes(self):
        self.assertEqual(HOLES[0][1] - HOLES[0][0], 0x903000)     # 9.01 MiB
        self.assertEqual(HOLES[1][1] - HOLES[1][0], 0x200000)     # 2.00 MiB
        self.assertEqual(HOLES[2][1] - HOLES[2][0], 0x8b00000)    # 139.00 MiB

    def test_hole_alignment(self):
        for base, end in HOLES:
            self.assertEqual(base % 0x1000, 0)                    # 4 KiB aligned
            self.assertNotEqual(base % 0x200000, 0)               # not 2 MiB aligned
            self.assertGreaterEqual(base, REGION1_BASE)
            self.assertLessEqual(end, REGION1_END)

    def test_reserve_math(self):
        self.assertEqual(excluded_reserve(WINDOW_22G), 352 * MiB)
        self.assertEqual(excluded_reserve(0x540000000), 336 * MiB)
        self.assertEqual(excluded_reserve(0x10000000), 32 * MiB)
        clearance = HOLES[0][0] - REGION1_BASE
        self.assertEqual(clearance, 0x2f6fd000)
        self.assertAlmostEqual(clearance / MiB, 758.988, places=2)
        self.assertGreater(clearance, excluded_reserve(WINDOW_22G))

    def test_reserve_fits(self):
        self.assertTrue(check_reserve_fits(REGION1_BASE, REGION1_BASE + 0x10000000,
                                           WINDOW_22G, HOLES[0][0]))
        self.assertFalse(check_reserve_fits(REGION1_BASE, REGION1_BASE,
                                            WINDOW_22G, HOLES[0][0]))
        self.assertFalse(check_reserve_fits(REGION1_BASE,
                                            HOLES[0][0] - excluded_reserve(WINDOW_22G) + 1,
                                            WINDOW_22G, HOLES[0][0]))

    def test_adopted_runs_span(self):
        runs = sum(end - base for base, end in ADOPTED_RUNS)
        holes = sum(end - base for base, end in HOLES)
        self.assertEqual(runs + holes, REGION2_END - REGION1_BASE)
        self.assertEqual(ADOPTED_RUNS[0], (REGION1_BASE, HOLES[0][0]))
        self.assertEqual(ADOPTED_RUNS[3], (REGION1_END, REGION2_END))

    def test_bootstrap_pages(self):
        # the adopted 22 GiB window from the aligned base spans 22 one-GiB
        # regions: 2 + 2 * 22 = 46 <= 48
        regions = (REGION1_BASE + WINDOW_22G - 1) // GiB - REGION1_BASE // GiB + 1
        self.assertEqual(regions, 22)
        self.assertLessEqual(2 + 2 * regions, 48)


class TestReclaimableMirror(unittest.TestCase):
    def test_types(self):
        self.assertTrue(reclaimable(EFI_CONVENTIONAL, 0))
        self.assertTrue(reclaimable(EFI_BS_CODE, 0))
        self.assertTrue(reclaimable(EFI_BS_DATA, 0))
        self.assertTrue(reclaimable(EFI_LOADER_CODE, 0))
        self.assertTrue(reclaimable(EFI_LOADER_DATA, 0))
        self.assertFalse(reclaimable(EFI_RESERVED, 0))
        self.assertFalse(reclaimable(5, 0))
        self.assertFalse(reclaimable(6, 0))
        self.assertFalse(reclaimable(8, 0))
        self.assertFalse(reclaimable(9, 0))
        self.assertFalse(reclaimable(EFI_CONVENTIONAL, EFI_RUNTIME_ATTR))
        self.assertFalse(reclaimable(EFI_BS_DATA, EFI_RUNTIME_ATTR))


class TestFinalizeSimulation(unittest.TestCase):
    def test_default_net_adoptable(self):
        pairs = finalize_outside(ABL_MEMORY, (), False, TEST_MAP)
        total = sum(size for _, size in pairs)
        self.assertEqual(total, 948 * MiB + MiB // 2)
        self.assertEqual(pairs, [
            (0xa7000000, 0x11000000),
            (0xbd980000, 0x17480000),
            (0xd4f00000, 0x3000000),
            (0xe3800000, 0x10000000),
        ])

    def test_pil_enables_candidates(self):
        pairs = finalize_outside(ABL_MEMORY, (), True, TEST_MAP)
        total = sum(size for _, size in pairs)
        self.assertEqual(total, 1222 * MiB + MiB // 2)
        self.assertEqual(pairs[0], (0x89e00000, 0x11200000))       # modem 274 MiB
        for base, size in pairs:
            self.assertFalse(0x9ee00000 < base + size and base < 0xa3400000)

    def test_pil_out_of_order_runtime_excluded(self):
        # A runtime sub-segment listed before the covering reserved entry:
        # the atomic-shrink walk rejects the modem candidate whole; pil-tail
        # remains excluded by the blacklist.
        entries = (
            (0x8a200000, 0x200000, EFI_RESERVED, EFI_RUNTIME_ATTR),
            (0x89e00000, 0x11200000, EFI_RESERVED, 0),
            (0x9ee00000, 0x4600000, EFI_RESERVED, 0),
        ) + TEST_MAP[:4]
        pairs = finalize_outside(ABL_MEMORY, (), True, entries)
        self.assertEqual(len(pairs), 4)
        self.assertEqual(sum(size for _, size in pairs), 948 * MiB + MiB // 2)
        self.assertNotIn((0x89e00000, 0x11200000), pairs)
        for base, size in pairs:
            self.assertFalse(0x9ee00000 < base + size and base < 0xa3400000)

    def test_fragmented_map_online_merge(self):
        # 272 adjacent 1 MiB conventional descriptors tile the first fragment
        # (the DXE_Heap fragmentation shape): the online merge keeps one pair
        # and the kept table never overflows.
        frags = tuple((0xa7000000 + i * 0x100000, 0x100000, EFI_CONVENTIONAL, 0)
                      for i in range(272))
        entries = frags + TEST_MAP[1:]
        pairs = finalize_outside(ABL_MEMORY, (), False, entries)
        self.assertEqual(pairs[0], (0xa7000000, 0x11000000))
        self.assertEqual(len(pairs), 4)
        self.assertEqual(sum(size for _, size in pairs), 948 * MiB + MiB // 2)

    def test_totals_gib(self):
        holes = sum(end - base for base, end in HOLES)
        default_total = WINDOW_22G - holes + 948 * MiB + MiB // 2
        pil_total = WINDOW_22G - holes + 1222 * MiB + MiB // 2
        self.assertAlmostEqual(default_total / GiB, 22.78, delta=0.01)
        self.assertAlmostEqual(pil_total / GiB, 23.04, delta=0.01)

    def test_missing_abl_fail_closed(self):
        self.assertEqual(finalize_outside((), (), True, TEST_MAP), [])

    def test_runtime_disqualifies(self):
        entries = TEST_MAP + ((0xa7000000, 0x11000000, EFI_CONVENTIONAL, EFI_RUNTIME_ATTR),)
        pairs = finalize_outside(ABL_MEMORY, (), False, entries)
        self.assertEqual(sum(size for _, size in pairs), 676 * MiB + MiB // 2)
        self.assertNotIn((0xa7000000, 0x11000000), pairs)

    def test_reserved_envelope_subtracted(self):
        pairs = finalize_outside(ABL_MEMORY, ((0xe3800000, 0xf3800000),), False, TEST_MAP)
        self.assertEqual(sum(size for _, size in pairs), 692 * MiB + MiB // 2)

    def test_blacklist_never_adopted(self):
        pairs = finalize_outside(ABL_MEMORY, (), True, TEST_MAP)
        for base, size in pairs:
            for lo, hi in BLACKLIST:
                self.assertFalse(lo < base + size and base < hi)
            # the DXE_Heap overlap window stays sealed
            self.assertFalse(0xbd930000 < base + size and base < 0xbd980000)

    def test_uncovered_fail_closed(self):
        # a map that says nothing about region0 adopts nothing
        self.assertEqual(finalize_outside(ABL_MEMORY, (), False, ()), [])


# The real pianoPkg MemoryMapLib.c Region 0 layout the v0.7.2 live map shows:
# PIL_Reserved 0x89E00000+274 MiB and 0x9EE00000+70 MiB EfiReserved, the 16 MiB
# boot FD window 0xA7000000..0xA8000000 BsData around 4 KiB Info_Blk + 32 KiB
# Log_Buffer RtData(6), the 256 MiB Kernel staging window EfiReserved, and the
# 256 MiB CMA pool Conventional.
PIANO_MAP = (
    (0x89e00000, 0x11200000, EFI_RESERVED, 0),           # PIL_Reserved modem
    (0x9ee00000, 0x4600000, EFI_RESERVED, 0),            # PIL_Reserved tail
    (0xa7000000, 0x1000, 6, 0),                          # FD Info_Blk RtData
    (0xa7001000, 0xff7000, EFI_BS_DATA, 0),              # FD body BsData
    (0xa7ff8000, 0x8000, 6, 0),                          # FD Log_Buffer RtData
    (KERNEL_REGION_BASE, 0x10000000, EFI_RESERVED, 0),   # Kernel staging
    (0xe3800000, 0x10000000, EFI_CONVENTIONAL, 0),       # CMA pool
)
# 272 MiB - 36 KiB: the FD body (16 MiB less the two RtData pieces) + CMA, the
# exact v0.7.2 live adoption (15.96 MiB + 256 MiB).
PIANO_BASE_BYTES = 272 * MiB - 0x9000


class TestPianoRealMemoryMapMirror(unittest.TestCase):
    def test_v072_live_baseline(self):
        # piano-outside-kernel=0: the v0.7.2 live result, fail closed on the
        # EfiReserved Kernel window and the two EfiReserved PIL candidates.
        pairs = finalize_outside(ABL_MEMORY, (), False, PIANO_MAP)
        self.assertEqual(pairs, [(0xa7001000, 0xff7000), (0xe3800000, 0x10000000)])
        self.assertEqual(sum(sz for _, sz in pairs), PIANO_BASE_BYTES)

    def test_kernel_opt_in(self):
        # piano-outside-kernel=1: +256 MiB Kernel staging window (528 MiB - 36 KiB).
        pairs = finalize_outside(ABL_MEMORY, (), False, PIANO_MAP, allow_kernel=True)
        self.assertEqual(pairs, [(0xa7001000, 0xff7000), (KERNEL_REGION_BASE, 0x10000000),
                                 (0xe3800000, 0x10000000)])
        self.assertEqual(sum(sz for _, sz in pairs), PIANO_BASE_BYTES + 256 * MiB)

    def test_pil_and_kernel_full(self):
        # piano-outside-pil=1 piano-outside-kernel=1: +274 MiB modem PIL + 256 MiB Kernel
        # = +530 MiB (802 MiB - 36 KiB), all four runs sorted ascending; pil-tail stays blacklisted.
        pairs = finalize_outside(ABL_MEMORY, (), True, PIANO_MAP, allow_kernel=True)
        self.assertEqual(len(pairs), 4)
        self.assertEqual(sum(sz for _, sz in pairs), PIANO_BASE_BYTES + 530 * MiB)
        self.assertEqual(pairs[0], (0x89e00000, 0x11200000))
        self.assertEqual(pairs[1], (0xa7001000, 0xff7000))
        self.assertEqual(pairs[2], (KERNEL_REGION_BASE, 0x10000000))
        self.assertEqual(pairs[3], (0xe3800000, 0x10000000))
        for base, size in pairs:
            self.assertFalse(0x9ee00000 < base + size and base < 0xa3400000)

    def test_abl_reserved_rejects_modem_alone(self):
        # An active ABL /reserved-memory over the modem candidate rejects it
        # alone; the FD body, Kernel and CMA runs survive, pil-tail stays blacklisted.
        pairs = finalize_outside(ABL_MEMORY, ((0x89e00000, 0x9b000000),), True, PIANO_MAP,
                                 allow_kernel=True)
        self.assertEqual(len(pairs), 3)
        self.assertEqual(sum(sz for _, sz in pairs), PIANO_BASE_BYTES + 256 * MiB)
        self.assertNotIn((0x89e00000, 0x11200000), pairs)
        self.assertEqual(pairs[0], (0xa7001000, 0xff7000))
        for base, size in pairs:
            self.assertFalse(0x9ee00000 < base + size and base < 0xa3400000)

    def test_abl_reserved_rejects_kernel_alone(self):
        # An active ABL /reserved-memory over the Kernel window rejects it
        # alone; the modem PIL candidate, FD body and CMA survive.
        pairs = finalize_outside(ABL_MEMORY, ((KERNEL_REGION_BASE, KERNEL_REGION_END),), True,
                                 PIANO_MAP, allow_kernel=True)
        self.assertEqual(len(pairs), 3)
        self.assertEqual(sum(sz for _, sz in pairs), PIANO_BASE_BYTES + 274 * MiB)
        self.assertNotIn((KERNEL_REGION_BASE, 0x10000000), pairs)

    def test_runtime_kernel_fails_closed(self):
        # EFI_MEMORY_RUNTIME anywhere in the Kernel window fails the whole
        # region closed: only the FD body and CMA remain.
        entries = (PIANO_MAP[:5]
                   + ((KERNEL_REGION_BASE, 0x10000000, EFI_RESERVED, EFI_RUNTIME_ATTR),)
                   + PIANO_MAP[6:])
        pairs = finalize_outside(ABL_MEMORY, (), False, entries, allow_kernel=True)
        self.assertEqual(pairs, [(0xa7001000, 0xff7000), (0xe3800000, 0x10000000)])

    def test_rtdat_kernel_fails_closed(self):
        # An RtData(6) segment inside the Kernel window fails the whole region
        # closed as well.
        entries = (PIANO_MAP[:5]
                   + ((KERNEL_REGION_BASE, 0x1000000, 6, 0),
                      (0xa9000000, 0xf000000, EFI_RESERVED, 0))
                   + PIANO_MAP[6:])
        pairs = finalize_outside(ABL_MEMORY, (), False, entries, allow_kernel=True)
        self.assertEqual(pairs, [(0xa7001000, 0xff7000), (0xe3800000, 0x10000000)])


class TestModeParsingMirror(unittest.TestCase):
    @staticmethod
    def mode_adopted(cmdline):
        key = b"piano-mem-mode="
        adopted = 0
        if cmdline is None:
            return 0
        for tok in cmdline.split(b" "):
            if not tok.startswith(key) or len(tok) <= len(key):
                continue
            adopted = 1 if tok[len(key):] == b"adopted" else 0
        return adopted

    @staticmethod
    def pil_enabled(cmdline):
        key = b"piano-outside-pil="
        enabled = 0
        if cmdline is None:
            return 0
        for tok in cmdline.split(b" "):
            if not tok.startswith(key) or len(tok) <= len(key):
                continue
            value = tok[len(key):]
            enabled = 1 if value.isdigit() and int(value) != 0 else 0
        return enabled

    @staticmethod
    def kernel_enabled(cmdline):
        # Mirror of DarwinOutsideKernelEnabled: default 1, last occurrence
        # wins, a non-numeric value fails closed to 0.
        key = b"piano-outside-kernel="
        enabled = 1
        if cmdline is None:
            return 1
        for tok in cmdline.split(b" "):
            if not tok.startswith(key) or len(tok) <= len(key):
                continue
            value = 0
            digits = False
            for ch in tok[len(key):]:
                if not (48 <= ch <= 57):
                    break
                digits = True
                if value < 1000000:
                    value = value * 10 + (ch - 48)
            enabled = 1 if digits and value != 0 else 0
        return enabled

    def test_mode(self):
        self.assertEqual(self.mode_adopted(None), 0)
        self.assertEqual(self.mode_adopted(b""), 0)
        self.assertEqual(self.mode_adopted(b"piano-mem-mode=legacy21g"), 0)
        self.assertEqual(self.mode_adopted(b"piano-mem-mode=adopted"), 1)
        self.assertEqual(self.mode_adopted(b"-v piano-mem-mode=adopted console=com5"), 1)
        self.assertEqual(self.mode_adopted(b"piano-mem-mode=adopted piano-mem-mode=legacy21g"), 0)
        self.assertEqual(self.mode_adopted(b"piano-mem-mode=legacy21g piano-mem-mode=adopted"), 1)

    def test_pil(self):
        self.assertEqual(self.pil_enabled(None), 0)
        self.assertEqual(self.pil_enabled(b"piano-outside-pil=0"), 0)
        self.assertEqual(self.pil_enabled(b"piano-outside-pil=1"), 1)
        self.assertEqual(self.pil_enabled(b"x piano-outside-pil=0 y piano-outside-pil=1"), 1)

    def test_kernel(self):
        self.assertEqual(self.kernel_enabled(None), 1)
        self.assertEqual(self.kernel_enabled(b""), 1)
        self.assertEqual(self.kernel_enabled(b"piano-outside-kernel=0"), 0)
        self.assertEqual(self.kernel_enabled(b"piano-outside-kernel=abc"), 0)
        self.assertEqual(self.kernel_enabled(b"piano-outside-kernel=1"), 1)
        self.assertEqual(self.kernel_enabled(b"x piano-outside-kernel=0 y piano-outside-kernel=1"), 1)
        self.assertEqual(self.kernel_enabled(b"x piano-outside-kernel=1 y piano-outside-kernel=0"), 0)

    def test_patch_carries_the_keys(self):
        text = PATCH_0005.read_text()
        self.assertIn("piano-mem-mode=", text)
        self.assertIn("piano-outside-pil=", text)
        self.assertIn("piano-outside-kernel=", text)


class TestWbwWcExclusion(unittest.TestCase):
    def test_adopted_skips_and_zeroes_extra_ram(self):
        text = PATCH_0005.read_text()
        self.assertIn("if (ExtraOffset != MAX_UINTN && !AdoptedWindow) {", text)
        self.assertIn("ZeroMem (ExtraProp, sizeof (ExtraProp));", text)
        self.assertIn("AdoptedWindow = TRUE;", text)
        # the legacy path is intact under the guard
        self.assertIn("Status = AllocateWindow (&Kernel, &WindowSize, &Address);", text)
        # legacy21g keeps piano-extra-ram: the else branch only zeroes when a
        # placeholder exists AND the adopted window took it over
        self.assertIn("else if (ExtraOffset != MAX_UINTN) {", text)

    def test_fail_path_releases_runs_not_holes(self):
        text = PATCH_0005.read_text()
        self.assertIn("if (AdoptedCount != 0) {", text)
        self.assertIn("mAdoptedRuns[Index].end - mAdoptedRuns[Index].base", text)
        self.assertNotIn("FreePages (mAdoptedHoles", text)


class TestPatch0021Completeness(unittest.TestCase):
    def test_markers(self):
        text = PATCH_0021.read_text()
        self.assertIn("#define ARM_VM_OUTSIDE_RANGES 128", text)
        self.assertNotIn("#define ARM_VM_OUTSIDE_RANGES 16\n", text)
        self.assertIn("memory-outside", text)
        self.assertIn("outside_memory", text)
        self.assertIn("ml_memory_probe_fault(get_saved_state_pc(state), far)", text)
        self.assertIn("outside_memory_pages", text)
        self.assertIn("outside_memory_refused", text)
        self.assertIn("pages_excluded", text)
        self.assertIn("arm_vm_excluded_range(seg_pa", text)
        self.assertIn("pmap_adopt_outside_page", text)
        self.assertIn("ml_adopt_outside_memory", text)
        self.assertIn("darwinboot-dram-banks", text)
        self.assertIn("arm_is_dram_address", text)
        self.assertIn("arm_aperture_contains_pa", text)
        # The full-table and oversize-span paths log and truncate/skip instead
        # of panicking the boot.
        self.assertNotIn("panic(\"outside memory range table full\")", text)
        self.assertIn("range table full (%u); truncating remaining outside memory", text)
        self.assertIn("exceeds 4 GiB limit; skipping outside memory", text)

    def test_dram_bank_filter_and_first_pnum(self):
        # the zero-slot bank filter and the first_dram_pa-based pmap_first_pnum
        # replaced the gDramBase-only comparisons
        text = PATCH_0021.read_text()
        self.assertNotIn("base < gDramBase", text)
        self.assertIn("bank_size == 0", text)
        self.assertIn("pmap_first_pnum = (ppnum_t)atop(first_dram_pa);", text)

    def test_0005_darwinboot_c_safety_invariants(self):
        # Guard against regressions in HOB FDT lookup, ABL FDT parsing, dynamic window planning, and mode isolation.
        text = PATCH_0005.read_text()
        self.assertIn("0x7739f24c", text)                      # mHobListGuid (gEfiHobListGuid)
        self.assertIn("0xdaee82e6", text)                      # mEntryArgumentHobGuid (gSiliciumEntryArgHobGuid)
        self.assertIn("0xb1b621d5", text)                      # gFdtTableGuid fallback
        self.assertNotIn("0x7ba3f02d", text)
        self.assertIn(".VendorTable;", text)
        self.assertNotIn(".Table;", text)
        self.assertIn("DarwinMemHobScanSize", text)
        self.assertIn("DarwinMemHobValue", text)
        self.assertIn("DarwinMemParseAblFdt", text)
        self.assertIn("DarwinMemFdtNameIsMemory", text)
        self.assertIn("DarwinMemFdtNameIsReservedMemory", text)
        self.assertIn("#define DARWIN_ABL_FDT_MAX    (4u * 1024u * 1024u)", text)
        self.assertIn("#define DARWIN_ABL_MAX_RANGES 256u", text)
        self.assertIn("#define DARWIN_ABL_MAX_DEPTH   32u", text)
        self.assertIn("#define DARWIN_ABL_MAP_MAX   1024u", text)
        self.assertIn("if (size == 0) { continue; }", text)
        self.assertIn("if (base > ~0ULL - size) { return 0; }", text)
        self.assertIn("if (size == 0 || addr > ~0ULL - size) { return 0; }", text)
        self.assertIn("if (!child_disabled && (child_no_map || !child_reusable))", text)
        self.assertIn("DarwinMemFdtStatusDisabled", text)
        self.assertIn("DarwinOutsideKernelEnabled", text)
        self.assertIn("#define DARWIN_KERNEL_REGION_BASE 0xa8000000ULL", text)
        self.assertIn("#define DARWIN_KERNEL_REGION_END  0xb8000000ULL", text)
        self.assertIn("Kernel.Base & (BLOCK_SIZE - 1)", text)
        self.assertIn("DarwinMemPlanAdoptedWindow", text)
        self.assertIn("STATIC DARWIN_MEM_RANGE  mAdoptedRuns[DARWIN_ADOPTED_MAX_RUNS];", text)
        self.assertIn("STATIC DARWIN_MEM_PAIR   mAdoptedHoles[DARWIN_EXCLUDED_MAX_RUNS];", text)
        self.assertNotIn("DarwinPianoAdoptedRuns", text)
        self.assertNotIn("DarwinMapIsConventional", text)
        self.assertGreaterEqual(text.count("if (AdoptedWindow)"), 3)
        self.assertIn("STATIC DARWIN_EFI_REGION mAblRegions[DARWIN_ABL_MAP_MAX];", text)
        self.assertIn("ASM_FUNC(DarwinFlush)", text)
        self.assertIn("VOID EFIAPI DarwinFlush (UINT64 Memory, UINT64 Size);", text)
        self.assertIn("DarwinFlush (mAdoptedRuns[Index].base,", text)
        self.assertIn("mAdoptedRuns[0].base, mAdoptedRuns[0].end - mAdoptedRuns[0].base,", text)
        self.assertIn("Args->MemorySizeActual = WindowSize - ExcludedBytes;", text)
        self.assertIn("abl-fdt src=%a pa=0x%lx", text)
        self.assertIn("testHobLookup();", text)
        self.assertIn("testAblFdtParser();", text)
        # Region0 diagnostics and the EBS retry ladder added with the Kernel region.
        self.assertIn("DARWINBOOT: r0-hold 0x%lx+0x%lx type=%u attr=0x%lx", text)
        self.assertIn("(HoldPrinted < 12)", text)
        self.assertIn("for (Attempt = 0; Attempt < 16; Attempt++)", text)
        self.assertIn("testPianoRealMemoryMap();", text)
        self.assertGreaterEqual(
            text.count("Run->NumberOfPages > ((MAX_UINT64 - start) >> EFI_PAGE_SHIFT)"), 2)

    def test_hob_and_sm8750_abl_fdt_end_to_end(self):
        # Mirror Mu-Silicium relocated HOB lookup + SM8750 ABL FDT parsing
        # (including trailing zero /memory slot, reusable-only CMA at 0xe3800000,
        # and no-map carveouts) feeding into finalize_outside().
        entry_guid = struct.pack("<IHH8B", 0xdaee82e6, 0x8090, 0x4e72,
                                 0xbf, 0xb9, 0x78, 0xc1, 0x3c, 0xd4, 0xe3, 0x59)
        # Verify GUID matches firmware/patches/mu-silicium/0001-sec-entry-arg-hob.patch
        sec_patch = (DEVICE / "firmware/patches/mu-silicium/0001-sec-entry-arg-hob.patch").read_text()
        self.assertIn("0xDAEE82E6, 0x8090, 0x4E72, { 0xBF, 0xB9, 0x78, 0xC1, 0x3C, 0xD4, 0xE3, 0x59 }", sec_patch)

        # Build synthetic relocated HOB list: PHIT(56) + GUID HOB(32) + END(8)
        phit = bytearray(56)
        struct.pack_into("<HHI", phit, 0, 1, 56, 0)
        struct.pack_into("<I", phit, 8, 9)
        struct.pack_into("<Q", phit, 48, 0x11110000)           # stale relocated end
        guid_hob = struct.pack("<HHI", 4, 32, 0) + entry_guid + struct.pack("<Q", 0x9fa00000)
        end_hob = struct.pack("<HHI", 0xFFFF, 8, 0)
        hob_blob = bytes(phit) + guid_hob + end_hob

        # Scan HOB blob (mirrors DarwinMemHobScanSize + DarwinMemHobValue)
        off = struct.unpack_from("<H", hob_blob, 2)[0]
        found_pa = None
        while off + 8 <= len(hob_blob):
            htype, hlen = struct.unpack_from("<HH", hob_blob, off)
            if htype == 0xFFFF:
                break
            if htype == 4 and hlen >= 32 and hob_blob[off + 8:off + 24] == entry_guid:
                found_pa = struct.unpack_from("<Q", hob_blob, off + 24)[0]
            off += hlen
        self.assertEqual(found_pa, 0x9fa00000)

        # Synthetic SM8750 ABL FDT: region0 in /memory with trailing (0,0) slot,
        # no-map gunyah@80000000, reusable-only CMA at 0xe3800000..0xf3800000.
        abl_mem = ((0x80000000, 0x100000000),)
        abl_rsv_no_cma = ((0x80000000, 0x81200000), (0xd4e00000, 0xd4f00000))
        pairs_default = finalize_outside(abl_mem, abl_rsv_no_cma, False, TEST_MAP)
        self.assertEqual(sum(sz for _, sz in pairs_default), 948 * MiB + MiB // 2)
        pairs_pil = finalize_outside(abl_mem, abl_rsv_no_cma, True, TEST_MAP)
        self.assertEqual(sum(sz for _, sz in pairs_pil), 1222 * MiB + MiB // 2)
        # If reusable CMA had been wrongly put in abl_reserved, 256 MiB would be lost:
        pairs_if_cma_blocked = finalize_outside(
            abl_mem, abl_rsv_no_cma + ((0xe3800000, 0xf3800000),), False, TEST_MAP)
        self.assertEqual(sum(sz for _, sz in pairs_if_cma_blocked), 692 * MiB + MiB // 2)

    def test_adopted_cache_flush_never_touches_excluded_holes(self):
        # Regression guard for post-EBS DC CIVAC across unmapped/XPU-fenced holes:
        # DarwinEnter flushes run 0 and DarwinFlush flushes runs 1..N-1 individually.
        plan = plan_adopted_window(
            TestDynamicAdoptedWindow.OS405_MAP, 0x4000, 0x57fe00000, 0x10000000)
        self.assertIsNotNone(plan)
        runs, holes, wbase, wsize = plan
        flushed_total = 0
        for rbase, rend in runs:
            self.assertGreater(rend, rbase)
            flushed_total += rend - rbase
            for hbase, hsize in holes:
                self.assertFalse(rbase < hbase + hsize and hbase < rend,
                                 f"flush run [{rbase:#x},{rend:#x}) overlaps hole [{hbase:#x},{hbase+hsize:#x})")
        excluded_total = sum(hsize for _, hsize in holes)
        self.assertEqual(flushed_total, wsize - excluded_total)
        self.assertEqual(runs[0][0], wbase)
        self.assertEqual(runs[0][1], holes[0][0])

    def test_0004_and_22g_tooling_caps(self):
        p0004 = (DEVICE / "firmware/patches/darwinboot/0004-DarwinBoot-window-up-to-21-GiB.patch").read_text()
        self.assertNotIn("No newline at end of file", p0004)
        self.assertIn("  for(unsigned i=0;i<sizeof(yes)/sizeof(yes[0]);++i)", p0004)
        unixnu0002 = (DEVICE / "firmware/patches/unixnu/0002-devicetree-owned-memory-up-to-13-GiB.patch").read_text()
        self.assertIn("min(0x580000000, dram_size)", unixnu0002)
        build_fd = (DEVICE / "tooling/firmware/build-fd.sh").read_text()
        self.assertIn("#define DARWIN_WINDOW_MAX   0x580000000ULL", build_fd)
        boot_args = load_module("boot_args_geo", DEVICE / "tooling/adt/boot_args.py")
        self.assertIn("piano-mem-mode", boot_args.KEEP)
        self.assertIn("piano-outside-pil", boot_args.KEEP)
        self.assertIn("piano-outside-kernel", boot_args.KEEP)
        smmu_c = (DEVICE / "drivers/PianoA830/kits/ArmSmmu4K/ArmSmmu4KPaged.c").read_text()
        self.assertIn("if(x->tables_new)--x->tables_new;give_back(", smmu_c)

    def test_zero_internal_labels(self):
        for path in (PATCH_0021, PATCH_0005, PATCH_0029, PATCH_0030):
            labels = re.findall(
                r"\b(M0|M1a|M1b|M2a|M2b|M3a|M3b|M4|Batch|Wave|Carbon|mem-research|"
                r"mem-dev|mem-reviewer|P0|P1|P2)\b", path.read_text())
            self.assertEqual(labels, [], f"{path.name}: {sorted(set(labels))}")


class TestPatch0029And0030Completeness(unittest.TestCase):
    def _assert_hunks_closed(self, text):
        """Every hunk header's counts match its body (context+minus / context+plus)."""
        lines = text.split("\n")
        if lines and lines[-1] == "":
            lines = lines[:-1]
        hdr = re.compile(r"^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@")
        hunks = 0
        for i, ln in enumerate(lines):
            m = hdr.match(ln)
            if not m:
                continue
            o_c = int(m.group(2) or 1)
            n_c = int(m.group(4) or 1)
            body_old = body_new = 0
            j = i + 1
            while j < len(lines) and not hdr.match(lines[j]) and not lines[j].startswith("diff "):
                c = lines[j][:1]
                if c == " " or lines[j] == "":
                    body_old += 1
                    body_new += 1
                elif c == "-":
                    body_old += 1
                elif c == "+":
                    body_new += 1
                else:
                    break
                j += 1
            self.assertEqual(body_old, o_c, f"hunk at line {i + 1}: old count")
            self.assertEqual(body_new, n_c, f"hunk at line {i + 1}: new count")
            hunks += 1
        self.assertGreater(hunks, 0)

    def test_0029_booter_size_guard(self):
        text = PATCH_0029.read_text()
        self.assertIn("--- a/osfmk/arm/machine_routines_common.c", text)
        self.assertIn("@@ -1274,6 +1274,15 @@", text)
        self.assertIn("if (BootArgs->memSizeActual != 0 && size < BootArgs->memSize) {", text)
        self.assertIn("+\t\treturn 0;", text)
        self._assert_hunks_closed(text)

    def test_0030_transient_fault_guard(self):
        text = PATCH_0030.read_text()
        self.assertIn("--- a/osfmk/vm/vm_shared_region_pager.c", text)
        # The pre-image is the pager state after the release-the-source-page
        # patch (0bafe6f); the post-image is e567037.
        self.assertIn("index 0bafe6f..e567037 100644", text)
        self.assertIn("struct vm_object_fault_info local_fault;", text)
        self.assertIn("local_fault = *fault_info;", text)
        self.assertIn("struct vm_object_fault_info window_fault = fault_info;", text)
        self.assertIn("case VM_FAULT_BUSY:", text)
        self.assertIn("return KERN_ALREADY_WAITING;", text)
        self.assertIn("OS_FALLTHROUGH;", text)
        self.assertIn("kr == MACH_SEND_INTERRUPTED || kr == KERN_ALREADY_WAITING", text)
        self._assert_hunks_closed(text)


class TestToolingEndToEnd(unittest.TestCase):
    def test_placeholders_injected(self):
        tree = synth_adt()
        out = adt_extra_ram.add_memory_adoption_placeholders(tree)
        props = kc_gates.adt_properties(out)
        self.assertEqual(len(props[("/chosen", "darwinboot-memory-excluded")]), 256)
        self.assertEqual(len(props[("/chosen", "darwinboot-memory-outside")]), 1024)
        self.assertEqual(len(props[("/chosen", "darwinboot-dram-banks")]), 256)
        for name, size in (("darwinboot-memory-excluded", 256),
                           ("darwinboot-memory-outside", 1024),
                           ("darwinboot-dram-banks", 256)):
            self.assertEqual(props[("/chosen", name)], b"\0" * size)

    def test_placeholders_duplicate_raises(self):
        tree = adt_extra_ram.add_memory_adoption_placeholders(synth_adt())
        with self.assertRaises(ValueError):
            adt_extra_ram.add_memory_adoption_placeholders(tree)

    def test_coexists_with_extra_ram(self):
        tree = adt_extra_ram.add_extra_ram(synth_adt())
        out = adt_extra_ram.add_memory_adoption_placeholders(tree)
        props = kc_gates.adt_properties(out)
        self.assertEqual(len(props[("/chosen", "piano-extra-ram")]), 384)
        self.assertEqual(len(props[("/chosen", "darwinboot-memory-excluded")]), 256)
        ok, _ = kc_gates.gate6a_adt_boot_properties(out)
        self.assertTrue(ok)

    def test_dram_size_for(self):
        self.assertIsNone(make_piano_adt.dram_size_for(0x340000000))
        self.assertEqual(make_piano_adt.dram_size_for(0x340000001), make_piano_adt.DRAM_21G)
        self.assertEqual(make_piano_adt.dram_size_for(0x540000000), make_piano_adt.DRAM_21G)
        self.assertEqual(make_piano_adt.dram_size_for(0x540000001), make_piano_adt.DRAM_22G)
        self.assertEqual(make_piano_adt.DRAM_22G, "0x580000000")
        self.assertEqual(make_piano_adt.DRAM_21G_INT, 0x540000000)

    def test_dram_grow_22g_command(self):
        cmd = make_piano_adt.dram_grow_22g_command(Path("tmp.dtb"))
        self.assertEqual(cmd, ["fdtput", "-t", "x", "tmp.dtb", "/memory@8c0000000",
                               "reg", "8", "80000000", "5", "80000000"])

    def test_validate_region0_outside_runs(self):
        valid = [(0xa7000000, 0x11000000), (0xbd980000, 0x17480000)]
        self.assertTrue(check_ram_window.validate_region0_outside_runs(valid))
        self.assertTrue(check_ram_window.validate_region0_outside_runs(()))
        self.assertTrue(check_ram_window.validate_region0_outside_runs([(0xa7000000, 0)]))
        # 0x89e00000..0x9b000000 sits in the gap between blacklist entries:
        # adjacent boundaries do not overlap, so the run is valid; the overlap
        # case is a run that touches an entry:
        self.assertTrue(check_ram_window.validate_region0_outside_runs(
            [(0x89e00000, 0x11200000)]))
        self.assertFalse(check_ram_window.validate_region0_outside_runs(
            [(0x89e00000, 0x12200000)]))                     # runs into blacklist[1]
        self.assertFalse(check_ram_window.validate_region0_outside_runs(
            [(0xa7000001, 0x11000000)]))                     # not 4 KiB aligned
        self.assertFalse(check_ram_window.validate_region0_outside_runs(
            [(REGION0_BASE - 0x1000, 0x2000)]))              # below region0
        self.assertFalse(check_ram_window.validate_region0_outside_runs(
            [(0xf3800000, 0x1000000)]))                      # into blacklist[7]
        self.assertFalse(check_ram_window.validate_region0_outside_runs(
            valid, reserved_envelope=((0xbd980000, 0xd4e00000),)))

    def test_valid_window_adopted_bound(self):
        self.assertTrue(check_ram_window.valid_window(0x53fe00000))
        self.assertFalse(check_ram_window.valid_window(0x57fe00000))     # default bound
        self.assertTrue(check_ram_window.valid_window(0x57fe00000,
                                                     check_ram_window.ADOPTED_WINDOW_MAX))
        self.assertEqual(check_ram_window.ADOPTED_WINDOW_MAX, 0x580000000)
        self.assertEqual(check_ram_window.RUN_ADOPTED, (0x880000000, 0xe00000000))
        self.assertEqual(check_ram_window.REGION1_HOLES, HOLES)
        self.assertEqual(check_ram_window.REGION0_BLACKLIST, BLACKLIST)

    def test_adopted_window_math(self):
        # the adopted window from the aligned base with a 0x57fe00000 request
        # spans 22 one-GiB regions: 2 + 2 * 22 = 46 <= 48 bootstrap pages
        start = REGION1_BASE
        window = 0x57fe00000
        regions = (start + window - 1) // GiB - start // GiB + 1
        self.assertEqual(regions, 22)
        self.assertLessEqual(2 + 2 * regions, 48)

    def test_gate6a_placeholders(self):
        plain = synth_adt()
        ok, _ = kc_gates.gate6a_adt_boot_properties(plain)
        self.assertTrue(ok)                                   # no placeholders: unchanged
        injected = adt_extra_ram.add_memory_adoption_placeholders(plain)
        ok, _ = kc_gates.gate6a_adt_boot_properties(injected)
        self.assertTrue(ok)                                   # right sizes: pass
        bad = synth_adt(extra_chosen=[("darwinboot-memory-excluded", bytes(128))])
        ok, detail = kc_gates.gate6a_adt_boot_properties(bad)
        self.assertFalse(ok)
        self.assertIn("darwinboot-memory-excluded", detail)
        nonzero = synth_adt(extra_chosen=[("darwinboot-memory-outside", b"\xff" * 1024)])
        ok, detail = kc_gates.gate6a_adt_boot_properties(nonzero)
        self.assertFalse(ok)
        self.assertIn("darwinboot-memory-outside", detail)

    def test_gate6a_adopted_mode_requires_placeholder(self):
        adopted_args = b"piano-mem-mode=adopted"
        ok, detail = kc_gates.gate6a_adt_boot_properties(
            synth_adt(boot_args=adopted_args))
        self.assertFalse(ok)                                  # adopted without placeholder
        self.assertIn("piano-mem-mode=adopted", detail)
        injected = adt_extra_ram.add_memory_adoption_placeholders(
            synth_adt(boot_args=adopted_args))
        ok, _ = kc_gates.gate6a_adt_boot_properties(injected)
        self.assertTrue(ok)                                   # adopted with placeholder

    def test_chosen_reads_adopted_flag(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "plain.adt"
            path.write_bytes(synth_adt())
            plain = check_ram_window.chosen(path)
            self.assertNotIn("adopted", plain)
            path2 = Path(tmp) / "adopted.adt"
            path2.write_bytes(adt_extra_ram.add_memory_adoption_placeholders(synth_adt()))
            adopted = check_ram_window.chosen(path2)
            self.assertTrue(adopted.get("adopted"))


class TestPatchSyntax(unittest.TestCase):
    def test_0005_structure(self):
        text = PATCH_0005.read_text()
        self.assertNotIn(b"\0", PATCH_0005.read_bytes())
        for rel in ("DarwinBootPkg/Driver/Entry.S",
                    "DarwinBootPkg/Driver/WindowSize.h",
                    "DarwinBootPkg/Driver/MemoryAdoption.h",
                    "DarwinBootPkg/Driver/DarwinBoot.c",
                    "Test/window-size.c",
                    "Test/memory-adoption.c"):
            self.assertIn(f"diff --git a/{rel} b/{rel}", text)
        self.assertIn("BSD-2-Clause-Patent", text)
        self.assertIn("#define DARWIN_WINDOW_MAX   0x580000000ULL", text)
        self.assertIn("0x57fe00000ULL,0x580000000ULL};", text)
        self.assertIn("0x580200000ULL", text)

    def test_0021_no_nul(self):
        self.assertNotIn(b"\0", PATCH_0021.read_bytes())


if __name__ == "__main__":
    unittest.main()