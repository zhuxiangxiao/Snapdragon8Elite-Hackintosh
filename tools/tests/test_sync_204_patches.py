#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Regression gates for the Line A 204 live XNU / k27-tree zero-drift sync.

The new series — k273/0023-0028, k27/0082 and k273-kc/0002 — must carry clean unified diffs
(well-formed a/<relpath> b/<relpath> headers, self-consistent hunk line counts) with 0 NUL bytes,
0 .bak files, 0 host paths in the path headers and 0 leakage of #8's unmerged 0021 VM
outside-dram/excluded-holes symbols. The mac_vfs open hunk in 0028 is stripped to the piano_ck
structure that k27/0078's open hunk then completes (so 0028 precedes 0078 with zero fuzz); 0082
carries only the non-0021 pmap CTR diagnostic and machine_routines SDAM hunks. prepare-k27-tree.sh
must apply patches/k27-kc before patches/k273-kc (idempotent) with the GPU-tier WC default on, and
k273-kc/0002 must carry the cover-personality / codeless-preservation / collection-subtype family.

Run: python3 -m unittest discover -s tools/tests -v
"""

import re
import subprocess
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]

K273 = REPO / "k27/patches/k273"
NEW_K273 = [
    "0023-iokit-sandbox-adreno-userclient-map-grant.patch",
    "0024-vfs-union-lower-inode-tag-isolation.patch",
    "0025-bindfs-vget-path-from-id-and-nullfs.patch",
    "0026-kqueue-workloop-discover-only-macos27.patch",
    "0027-vm-16k-aslr-user-map-align-and-arm64e-pac.patch",
    "0028-mac-cloudkit-homed-sandbox-and-exec-cryptex-path.patch",
]
NEW_K27 = ["0082-k27-pmap-ctr-diag.patch"]
NEW_K273_KC = ["0002-kc-build-cover-mt2-codeless-and-subtype.patch"]

PREPARE = REPO / "tooling/k273/prepare-k27-tree.sh"

# #8's unmerged 0021 (VM outside-dram / excluded-region-1 holes) symbol set — none may leak.
SYMBOLS_0021 = [
    "outside_dram", "vm_outside", "arm_vm_excluded", "arm_vm_outside",
    "pmap_page_is_excluded", "pmap_adopt_outside_page", "pai_to_pa",
    "ml_memory_probe", "ml_outside_memory", "ml_adopt_outside_memory",
    "ml_verify_allocated_page", "adopt_outside",
]

HUNK_RE = re.compile(r"^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@")


def parse_patch(text):
    """-> list of (path, hunk_dict, ok); ok is False when the header's line counts
    disagree with the body (ctx + minus == a_hdr, ctx + plus == b_hdr)."""
    lines = text.split("\n")
    if lines and lines[-1] == "":
        lines.pop()  # trailing-newline artifact, not a blank context line
    out = []
    path = None
    cur = None
    for line in lines:
        if line.startswith("diff --git "):
            m = re.match(r"diff --git a/(\S+) b/(\S+)$", line)
            assert m and m.group(1) == m.group(2), "bad diff --git: %r" % line
            path = m.group(1)
            cur = None
        elif path is not None and line.startswith("@@"):
            m = HUNK_RE.match(line)
            assert m, "bad hunk header: %r" % line
            cur = {"header": line,
                   "a_hdr": int(m.group(2)) if m.group(2) is not None else 1,
                   "b_hdr": int(m.group(4)) if m.group(4) is not None else 1,
                   "ctx": 0, "minus": 0, "plus": 0}
            out.append((path, cur))
        elif cur is not None:
            if line.startswith("\\"):
                continue  # "\ No newline at end of file"
            if line.startswith("+"):
                cur["plus"] += 1
            elif line.startswith("-"):
                cur["minus"] += 1
            else:
                cur["ctx"] += 1  # context lines (leading space) and blank lines
    result = []
    for path, h in out:
        ok = (h["ctx"] + h["minus"] == h["a_hdr"] and h["ctx"] + h["plus"] == h["b_hdr"])
        result.append((path, h, ok))
    return result


def read(rel):
    return (REPO / rel).read_text()


class TestSync204Patches(unittest.TestCase):
    def _all_new_patches(self):
        for name in NEW_K273:
            yield K273 / name
        for name in NEW_K27:
            yield REPO / "k27/patches/k27" / name
        for name in NEW_K273_KC:
            yield REPO / "k27/patches/k273-kc" / name

    def test_files_exist(self):
        for p in self._all_new_patches():
            self.assertTrue(p.is_file(), "missing patch %s" % p)

    def test_valid_unified_diff_headers_and_counts(self):
        for p in self._all_new_patches():
            text = p.read_text()
            entries = parse_patch(text)
            self.assertTrue(entries, "%s: no hunks parsed" % p.name)
            for path, h, ok in entries:
                self.assertTrue(ok, "%s: hunk %s counts disagree (a_hdr=%d b_hdr=%d)"
                                % (p.name, h["header"], h["a_hdr"], h["b_hdr"]))

    def test_zero_nul_bytes(self):
        for p in self._all_new_patches():
            self.assertNotIn("\x00", p.read_text(), "%s: NUL byte" % p.name)

    def test_zero_bak_files(self):
        for p in self._all_new_patches():
            text = p.read_text()
            for line in text.split("\n"):
                if line.startswith(("diff --git ", "--- ", "+++ ")):
                    self.assertNotIn(".bak", line, "%s: .bak in %r" % (p.name, line))
                    self.assertNotIn(".fix12bak", line, "%s: .fix12bak in %r" % (p.name, line))
            self.assertNotIn(".fix12bak", text, "%s: .fix12bak token" % p.name)

    def test_zero_host_paths_in_headers(self):
        for p in self._all_new_patches():
            for line in p.read_text().split("\n"):
                if line.startswith(("diff --git ", "--- ", "+++ ")):
                    self.assertNotIn("/home/", line, "%s: host path in %r" % (p.name, line))
                    self.assertNotIn("/Volumes/", line, "%s: host path in %r" % (p.name, line))

    def test_zero_0021_symbol_leakage(self):
        for p in self._all_new_patches():
            text = p.read_text()
            for sym in SYMBOLS_0021:
                self.assertNotIn(sym, text, "%s: 0021 symbol leak %r" % (p.name, sym))

    def test_k273_numbering_reserved(self):
        # 0021 (v0.7.2 outside-dram / excluded-holes) and 0022 (TrustCache secondary chain) are both merged
        names = {q.name for q in K273.glob("0*.patch")}
        for name in NEW_K273:
            self.assertIn(name, names)
        self.assertIn("0021-vm-adopt-outside-dram-and-excluded-region1-holes.patch", names)
        self.assertIn("0022-trustcache-secondary-loadable-chain.patch", names)

    def test_0028_open_hunk_stripped_for_0078(self):
        text = read("k27/patches/k273/0028-mac-cloudkit-homed-sandbox-and-exec-cryptex-path.patch")
        self.assertIn("@@ -1899,8 +2420,24 @@", text, "mac_vfs open hunk not stripped to b=24")
        # the gpu_bundle_ok block belongs to k27/0078, not 0028
        open_hunk = text.split("@@ -1899,8 +2420,24 @@")[1].split("\n@@ ")[0]
        self.assertNotIn("gpu_bundle_ok", open_hunk, "open hunk still carries gpu_bundle_ok")
        self.assertIn("MAC_POLICY_ITERATE", open_hunk)
        self.assertIn("piano_ck_sandbox_allow", open_hunk)

    def test_0082_carries_only_pmap_ctr_diag(self):
        text = read("k27/patches/k27/0082-k27-pmap-ctr-diag.patch")
        self.assertIn("@@ -2325,6 +2330,16 @@", text, "pmap CTR hunk missing")
        # machine_routines.c must NOT be in 0082 (preserves k27/0081 SDAM spinlock & atomic failure path)
        self.assertNotIn("machine_routines.c", text, "stale machine_routines hunk must not revert SDAM lock")
        self.assertNotIn("s_sdam_write_lock", text, "SDAM lock removal must not appear in 0082")
        self.assertNotIn("fix13", text, "internal fix13 tag must not appear in 0082")
        # the 0021 pmap hunks must be gone
        for dropped in ("@@ -539", "@@ -7939", "@@ -11953"):
            self.assertNotIn(dropped, text, "0021 pmap hunk %s leaked" % dropped)

    def test_kc0002_content(self):
        text = read("k27/patches/k273-kc/0002-kc-build-cover-mt2-codeless-and-subtype.patch")
        self.assertIn("cover_personality", text)
        self.assertIn("collection_subtype", text)
        self.assertIn("PianoKeyboardHID", text)
        self.assertIn("AppleTopCaseDriverV2", text)

    def test_prepare_applies_kc_before_k273kc_with_wc_default(self):
        text = PREPARE.read_text()
        i_kc = text.find('for p in "$D"/k27/patches/k27-kc/*.patch')
        i_k273kc = text.find('for p in "$D"/k27/patches/k273-kc/*.patch')
        self.assertNotEqual(i_kc, -1, "k27-kc loop missing from prepare-k27-tree.sh")
        self.assertNotEqual(i_k273kc, -1, "k273-kc loop missing from prepare-k27-tree.sh")
        self.assertLess(i_kc, i_k273kc, "k27-kc loop must run before k273-kc loop")
        # both loops are idempotent
        self.assertIn("apply --reverse --check", text)
        # GPU-tier WC default on (0077), =0 opt-out kept
        self.assertIn("PIANO_K27_GPU_TIER_WC:-1", text, "WC default must be 1")

    def test_prepare_bash_syntax(self):
        proc = subprocess.run(["bash", "-n", str(PREPARE)],
                              capture_output=True, text=True)
        self.assertEqual(proc.returncode, 0, "bash -n failed: %s" % proc.stderr)

    def test_0078_open_hunk_aligned_to_post0028(self):
        # k27/0078's mac_vnode_check_open hunk must lead with the piano_ck structure
        # 0028 produces — not the stale `cred = vfs_context_ucred(ctx);` context line
        # that made git apply reject it — and its context must be a subset of 0028's
        # open-hunk b-side so the 0028 -> 0078 order applies with zero fuzz / zero diff.
        p78 = REPO / "k27/patches/k27/0078-k27-macos-gpu-bundles-sandbox-map.patch"
        p28 = K273 / "0028-mac-cloudkit-homed-sandbox-and-exec-cryptex-path.patch"
        m = re.search(r"(?ms)^@@ -\d+,\d+ \+\d+,\d+ @@ mac_vnode_check_open\(.*?(?=^@@ |\Z)",
                      p78.read_text())
        self.assertIsNotNone(m, "0078 mac_vnode_check_open hunk not found")
        body = [l for l in m.group(0).split("\n")[1:] if l and not l.startswith("\\")]
        ctx = [l[1:] for l in body if l.startswith(" ")]
        self.assertTrue(ctx, "no context lines in 0078 open hunk")
        self.assertEqual(ctx[0], "\tif (!mac_cred_check_enforce(cred)) {",
                         "open hunk must lead with the piano_ck guard, not `cred = ...`")
        self.assertNotIn("\tcred = vfs_context_ucred(ctx);", ctx,
                         "stale cred context line still present")
        self.assertIn("\t\t\t    piano_ck_is_sandbox_policy(mpc) &&", ctx,
                         "trailing post-0028 context line missing")
        m28 = re.search(r"(?ms)^@@ -1899,8 \+2420,24 @@.*?(?=^@@ |\Z)", p28.read_text())
        self.assertIsNotNone(m28, "0028 open hunk not found")
        lines28 = set(l[1:] for l in m28.group(0).split("\n") if l[:1] in (" ", "+"))
        for c in ctx:
            self.assertIn(c, lines28, "0078 open-hunk context not in 0028 b-side: %r" % c)

    def test_0024_bit62_sealed_apfs_round_trip(self):
        # Sealed APFS OS-volume inodes are 0x0fffffff_xxxxxxxx: the high word's
        # bit 24 (full-value bit 56) is already 1 there, and bits 60..63 are
        # guaranteed 0, so the union tag bit must be 62 -- a bit-56 tag would
        # collide with every sealed inode and silently fail to isolate lower
        # entries.
        text = (K273 / "0024-vfs-union-lower-inode-tag-isolation.patch").read_text()
        self.assertIn("#define VIRT_UNION_LOWER_INO_BIT (1ULL << 62)", text)
        self.assertNotIn("#define VIRT_UNION_LOWER_INO_BIT (1ULL << 56)", text)
        bit = 1 << 62

        def tag(ino):
            return (ino | bit) if ino > 2 and not (ino & bit) else ino

        def untag(inop):
            return inop & ~bit

        sealed = 0x0fffffff00003ed1
        self.assertEqual(tag(sealed), 0x4fffffff00003ed1)
        self.assertEqual(untag(tag(sealed)), sealed)

    def test_prepare_three_phase_patch_order(self):
        # prepare-k27-tree.sh applies k27 patches up to 0076 first (0074's
        # kern_exec.c must exist before 0028's context), then all of k273, then
        # the remaining k27 patches (0077..0082) on top of 0028.
        text = PREPARE.read_text()
        self.assertIn("apply_k27_patch()", text,
                      "idempotent apply_k27_patch helper missing")
        i_phase1 = text.find("-le 0076")
        i_k273 = text.find("patches/k273/*.patch")
        i_phase3 = text.find("-gt 0076")
        self.assertNotEqual(i_phase1, -1, "phase-1 k27 <= 0076 filter missing")
        self.assertNotEqual(i_k273, -1, "k273 loop missing")
        self.assertNotEqual(i_phase3, -1, "phase-3 k27 > 0076 filter missing")
        self.assertLess(i_phase1, i_k273,
                        "k27 patches <= 0076 must be applied before k273")
        self.assertLess(i_k273, i_phase3,
                        "k273 must be applied before k27 patches > 0076")


if __name__ == "__main__":
    unittest.main()