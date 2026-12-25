#!/usr/bin/env python3
"""Offline unit tests for tools/check-kc-gates.py (synthetic fixtures only).

Run: python3 -m unittest discover -s tools/tests -v
"""

import hashlib
import importlib.util
import json
import os
import plistlib
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
TOOLS = REPO / "tools"


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


gates = load_module("check_kc_gates", TOOLS / "check-kc-gates.py")

SQE_GOOD = "9c8f009bea112d7c06dd2ccb67e889999459e53b92f0f4859f5ea0db067ad6b5"
SQE_STALE = "30ee3301534f95799d4afaf73864f3c369baa5a5dea8481e7f0cb8cc941f396c"
CDHASH = "4d91069d069327297110d7d12266a70c93ca0e28"


def make_plist_segment():
    doc = {
        "KMBuildVersion": "test",
        "_PrelinkInfoDictionary": [
            {"CFBundleIdentifier": "com.apple.iokit.IOStorageFamily",
             "IOKitPersonalities": {"IOBlockStorageDriver": {}}},
            {"CFBundleIdentifier": "com.unixnu.driver.ARMPlatformStandIn",
             "IOKitPersonalities": {"AppleKeyStore": {}, "Diagnostic": {}}},
        ],
    }
    return plistlib.dumps(doc)


def make_kc(applekeystore_count=22, personalities=True, bundles=None,
            metalv2=4, device=1, v2_ws=3, include_sqe=True, include_stale=False):
    parts = [b"AppleKeyStore" * applekeystore_count]
    parts.append(b"NativeAdrenoMetalV2" * metalv2)
    parts.append(b"NativeAdrenoMetalV2Device" * device)
    parts.append(b"piano_gpu_v2_ws" * v2_ws)
    names = bundles if bundles is not None else [
        *gates.MANDATORY_BUNDLES,
        *[f"Extra{i}" for i in range(14)],
    ]
    for name in names:
        parts.append(f"com.unixnu.driver.{name}".encode())
    if personalities:
        parts.append(make_plist_segment())
    if include_sqe:
        parts.append(bytes.fromhex(SQE_GOOD))
    if include_stale:
        parts.append(bytes.fromhex(SQE_STALE))
    return b"\x00" * 16 + b"\x00".join(parts)


def make_trustcache(cdhash_present=True, num_entries=10001):
    """Header: u32 segment count + offsets; body: 24-byte records."""
    records = b""
    for i in range(num_entries):
        records += struct.pack("<I", 2) + bytes([i % 251]) * 20
    if cdhash_present:
        records += struct.pack("<I", 2) + bytes.fromhex(CDHASH)
    body = records
    header = struct.pack("<I", 1) + struct.pack("<I", 4 + 4)
    return header + body


def make_fileset_kc(kernel_cpusubtype, root_cpusubtype=0x2, bundles=None):
    """A synthetic MH_FILESET collection: root header + one LC_FILESET_ENTRY for
    com.apple.kernel (the same '<QQI' va/fileoff/name_at walk kc-space.py and the
    k27 tree's scripts/fileset_kc.py use; the name follows the 28-byte command at
    name_at=28 inside the command's extent), whose entry header carries
    `kernel_cpusubtype`, plus the bundle bytes gate 4 scans."""
    entry_off = 128
    name = b"com.apple.kernel\x00"
    cmdsize = 28 + len(name)
    root = struct.pack("<6I", 0xfeedfacf, 0x100000c, root_cpusubtype, 12, 1, cmdsize)
    root += struct.pack("<II", 0, 0)                       # flags, reserved
    cmd = struct.pack("<II", 0x80000035, cmdsize)
    cmd += struct.pack("<QQI", 0x80000000, entry_off, 28)  # va, fileoff, name_at
    cmd += name
    entry = struct.pack("<6I", 0xfeedfacf, 0x100000c, kernel_cpusubtype, 5, 0, 0)
    entry += struct.pack("<II", 0, 0)                      # flags, reserved
    if bundles is None:
        bundles = [*gates.MANDATORY_BUNDLES, *[f"Extra{i}" for i in range(14)]]
    payload = b"\x00".join(f"com.unixnu.driver.{n}".encode() for n in bundles)
    pad = b"\x00" * (entry_off - len(root) - len(cmd))
    return root + cmd + pad + entry + b"\x00" + payload


class TestGate1(unittest.TestCase):
    def test_pass(self):
        ok, detail = gates.gate1_applekeystore(make_kc())
        self.assertTrue(ok, detail)

    def test_fail_low_count(self):
        ok, _ = gates.gate1_applekeystore(make_kc(applekeystore_count=15))  # plist adds 2 more
        self.assertFalse(ok)

    def test_fail_no_personality(self):
        ok, _ = gates.gate1_applekeystore(make_kc(personalities=False))
        self.assertFalse(ok)


class TestGate2(unittest.TestCase):
    def test_pass(self):
        self.assertTrue(gates.gate2_v2_switch(make_kc())[0])

    def test_fail_each_threshold(self):
        self.assertFalse(gates.gate2_v2_switch(make_kc(metalv2=2))[0])  # +1 from the Device substring
        self.assertFalse(gates.gate2_v2_switch(make_kc(device=0))[0])
        self.assertFalse(gates.gate2_v2_switch(make_kc(v2_ws=2))[0])


class TestGate3(unittest.TestCase):
    def test_pass(self):
        ok, _ = gates.gate3_firmware_pin([("board-obj", bytes.fromhex(SQE_GOOD))],
                                         SQE_GOOD, SQE_STALE)
        self.assertTrue(ok)

    def test_fail_expected_absent(self):
        ok, _ = gates.gate3_firmware_pin([("kc", b"\x00" * 32)], SQE_GOOD)
        self.assertFalse(ok)

    def test_fail_forbidden_present(self):
        blob = bytes.fromhex(SQE_GOOD) + bytes.fromhex(SQE_STALE)
        ok, _ = gates.gate3_firmware_pin([("kc", blob)], SQE_GOOD, SQE_STALE)
        self.assertFalse(ok)

    def test_fail_empty_hash_placeholder(self):
        # The SHA-256 of 0 bytes is a placeholder/weak firmware default, never a pin.
        ok, detail = gates.gate3_firmware_pin([("kc", b"\x00" * 32)], gates.EMPTY_SHA256)
        self.assertFalse(ok)
        self.assertIn("0 bytes", detail)

    def test_payload_pass(self):
        sqe = b"\xa5" * 4096
        kc = b"head" + sqe + b"\x00" * 8 + struct.pack("<Q", len(sqe)) + b"tail"
        ok, detail = gates.gate3_firmware_payload(kc, sqe)
        self.assertTrue(ok, detail)

    def test_payload_fail_pin_only(self):
        # The --no-firmware shape: the 32-byte pin digest is compiled in, but the
        # weak {0}/size=0 NativeAdrenoFirmwareDefaults default stays linked.
        sqe = b"\xa5" * 4096
        kc = bytes.fromhex(hashlib.sha256(sqe).hexdigest()) + b"\x00" * 64
        ok, detail = gates.gate3_firmware_payload(kc, sqe)
        self.assertFalse(ok)
        self.assertIn("payload bytes", detail)

    def test_payload_fail_missing_size_constant(self):
        sqe = b"\xa5" * 4096
        kc = b"head" + sqe + b"\x00" * 64
        ok, detail = gates.gate3_firmware_payload(kc, sqe)
        self.assertFalse(ok)
        self.assertIn("size constant", detail)

    def test_payload_fail_placeholder_size(self):
        ok, detail = gates.gate3_firmware_payload(b"\x00" * 64, b"\xa5" * 100)
        self.assertFalse(ok)
        self.assertIn("placeholder", detail)


def make_macho(symbols):
    """A minimal MH_MAGIC_64 object with one LC_SYMTAB; symbols: (name, weak)."""
    strtab = b"\0"   # strx 0 is undefined; names start at index 1
    offsets = {}
    for name, _ in symbols:
        offsets[name] = len(strtab)
        strtab += name.encode() + b"\0"
    symoff, lc_size = 32 + 24, 24
    stroff = symoff + 16 * len(symbols)
    out = bytearray()
    out += struct.pack("<I", gates.MH_MAGIC_64) + b"\0" * 12
    out += struct.pack("<II", 1, lc_size) + b"\0" * 8
    out += struct.pack("<II", 2, lc_size)
    out += struct.pack("<4I", symoff, len(symbols), stroff, len(strtab))
    n_type = gates.N_EXT | gates.N_SECT
    for name, weak in symbols:
        out += struct.pack("<IBBHQ", offsets[name], n_type, 1,
                           gates.N_WEAK_DEF if weak else 0, 0)
    out += strtab
    return bytes(out)


class TestGate3WeakSymbolScan(unittest.TestCase):
    IMAGE = "_native_adreno_sqe_firmware_image"
    SIZE = "_native_adreno_sqe_firmware_image_size"

    def test_non_macho_skipped(self):
        self.assertIsNone(gates.macho_weak_definitions(b"\x00" * 32, (self.IMAGE,)))

    def test_weak_definition_detected(self):
        blob = make_macho([(self.IMAGE, True), (self.SIZE, False)])
        self.assertEqual(gates.macho_weak_definitions(blob, (self.IMAGE, self.SIZE)),
                         {self.IMAGE})

    def test_strong_only_clean(self):
        blob = make_macho([(self.IMAGE, False), (self.SIZE, False)])
        self.assertEqual(gates.macho_weak_definitions(blob, (self.IMAGE, self.SIZE)), set())


class TestGate3CoalesceReport(unittest.TestCase):
    def _write(self, doc):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        p = Path(tmp.name) / "coalesce-report.json"
        p.write_text(doc if isinstance(doc, str) else json.dumps(doc))
        return p

    def _good(self):
        entry = {"kept": "PianoA830Firmware.o", "kind": "strong",
                 "dropped": ["NativeAdrenoFirmwareDefaults.o"]}
        return {gates.COALESCE_SYMBOLS[0]: dict(entry), gates.COALESCE_SYMBOLS[1]: dict(entry)}

    def test_pass(self):
        ok, detail = gates.check_coalesce_report(self._write(self._good()))
        self.assertTrue(ok, detail)

    def test_fail_missing_symbol(self):
        ok, detail = gates.check_coalesce_report(self._write({}))
        self.assertFalse(ok)
        self.assertIn("no record", detail)

    def test_fail_weak_kind(self):
        doc = self._good()
        doc[gates.COALESCE_SYMBOLS[0]]["kind"] = "weak"
        ok, _ = gates.check_coalesce_report(self._write(doc))
        self.assertFalse(ok)

    def test_fail_wrong_kept_object(self):
        doc = self._good()
        doc[gates.COALESCE_SYMBOLS[0]]["kept"] = "NativeAdrenoFirmwareDefaults.o"
        ok, _ = gates.check_coalesce_report(self._write(doc))
        self.assertFalse(ok)


class TestGate4(unittest.TestCase):
    def test_pass(self):
        ok, _ = gates.gate4_kext_integrity(make_kc())
        self.assertTrue(ok)

    def test_fail_missing_mandatory(self):
        ok, _ = gates.gate4_kext_integrity(
            make_kc(bundles=["ARMPlatformStandIn"] + [f"X{i}" for i in range(30)]))
        self.assertFalse(ok)

    def test_fail_too_few_bundles(self):
        ok, _ = gates.gate4_kext_integrity(make_kc(bundles=["ARMPlatformStandIn"]))
        self.assertFalse(ok)

    def test_log_pass_and_fail(self):
        good = "vtable check A vs B: 0 problem slots\nkeeping 74 kexts\n"
        self.assertTrue(gates.gate4_kext_integrity(make_kc(), good)[0])
        bad = "vtable check A vs B: 1 problem slots\nkeeping 74 kexts\n"
        self.assertFalse(gates.gate4_kext_integrity(make_kc(), bad)[0])
        low = "vtable check A vs B: 0 problem slots\nkeeping 73 kexts\n"
        self.assertFalse(gates.gate4_kext_integrity(make_kc(), low)[0])

    def test_drop_usbhost_a2_bundles_fails_by_default(self):
        # Dropping PianoXhciHost or PianoUsbHostStackA2 FAILS Gate 4 by default.
        for dropped in ("PianoXhciHost", "PianoUsbHostStackA2"):
            bundles = [b for b in sorted(gates.MANDATORY_BUNDLES) if b != dropped]
            bundles += [f"Extra{i}" for i in range(15)]  # >= 30: isolate missing-mandatory
            ok, detail = gates.gate4_kext_integrity(make_kc(bundles=bundles))
            self.assertFalse(ok, detail)
            self.assertIn(dropped, detail)

    def test_keeping_60_fails_by_default(self):
        # "keeping 60 kexts" FAILS Gate 4 by default (need >= 74).
        log = "vtable check A vs B: 0 problem slots\nkeeping 60 kexts\n"
        ok, detail = gates.gate4_kext_integrity(make_kc(), log)
        self.assertFalse(ok)
        self.assertIn("need >= 74", detail)

    def test_allow_no_usbhost_accepts_legacy_fixture(self):
        # --allow-no-usbhost allows legacy non-A2 fixtures (>= 28 / keeping >= 60).
        bundles = sorted(gates.MANDATORY_BUNDLES_BASE) + [f"Legacy{i}" for i in range(15)]
        kc = make_kc(bundles=bundles)
        self.assertFalse(gates.gate4_kext_integrity(kc)[0])
        log = "vtable check A vs B: 0 problem slots\nkeeping 60 kexts\n"
        ok, detail = gates.gate4_kext_integrity(kc, log, allow_no_usbhost=True)
        self.assertTrue(ok, detail)

    def test_m1_bundle_count_29_without_nativeramblock(self):
        self.assertEqual(gates.MIN_BUNDLES_DEFAULT, 29)
        self.assertEqual(gates.MIN_BUNDLES_LEGACY, 28)
        self.assertNotIn("NativeRamBlock", gates.MANDATORY_BUNDLES_BASE)
        self.assertNotIn("NativeRamBlock", gates.MANDATORY_BUNDLES)
        bundles_29 = sorted(gates.MANDATORY_BUNDLES) + [f"Extra{i}" for i in range(14)]
        self.assertEqual(len(bundles_29), 29)
        log = "vtable check A vs B: 0 problem slots\nkeeping 74 kexts\n"
        ok, detail = gates.gate4_kext_integrity(make_kc(bundles=bundles_29), log)
        self.assertTrue(ok, detail)
        bundles_28 = bundles_29[:-1]
        self.assertEqual(len(bundles_28), 28)
        ok_low, _ = gates.gate4_kext_integrity(make_kc(bundles=bundles_28), log)
        self.assertFalse(ok_low)


    def test_no_vtable_evidence_and_nonzero_ending_in_zero_fail(self):
        kc = b' '.join(f'com.unixnu.driver.Test{n}'.encode() for n in range(29))
        kc += b' ' + b' '.join(f'com.unixnu.driver.{name}'.encode() for name in gates.MANDATORY_BUNDLES)
        for lines in ('keeping 60 kexts', 'vtable check sample: 10 problem slots\nkeeping 60 kexts'):
            self.assertFalse(gates.gate4_kext_integrity(kc, lines)[0])

class TestGate5(unittest.TestCase):
    def test_pass(self):
        ok, detail = gates.gate5_trustcache(make_trustcache(), CDHASH)
        self.assertTrue(ok, detail)

    def test_fail_cdhash_absent(self):
        ok, _ = gates.gate5_trustcache(make_trustcache(cdhash_present=False), CDHASH)
        self.assertFalse(ok)

    def test_fail_too_few_entries(self):
        ok, _ = gates.gate5_trustcache(make_trustcache(num_entries=100), CDHASH)
        self.assertFalse(ok)

    def test_fail_short_or_non_40_hex_cdhash(self):
        tc = make_trustcache()
        for bad in ("00", CDHASH[:38], CDHASH + "00", "zz" * 20, ""):
            ok, detail = gates.gate5_trustcache(tc, bad)
            self.assertFalse(ok, f"expected Gate 5 rejection for cdhash={bad!r}")
            self.assertIn("40 hex", detail)


class TestGitClean(unittest.TestCase):
    def _repo(self, dirty):
        tmp = tempfile.TemporaryDirectory()
        subprocess.run(["git", "init", "-q", tmp.name], check=True)
        env = dict(os.environ, GIT_AUTHOR_NAME="t", GIT_AUTHOR_EMAIL="t@t",
                   GIT_COMMITTER_NAME="t", GIT_COMMITTER_EMAIL="t@t")
        if not dirty:
            (Path(tmp.name) / "a.txt").write_text("x")
            subprocess.run(["git", "-C", tmp.name, "add", "."], check=True, env=env)
            subprocess.run(["git", "-C", tmp.name, "commit", "-qm", "init"],
                           check=True, env=env)
        else:
            (Path(tmp.name) / "untracked.txt").write_text("x")
        return tmp

    def test_clean_repo(self):
        with self._repo(False) as repo:
            ok, _ = gates.check_git_clean(repo)
            self.assertTrue(ok)

    def test_dirty_repo(self):
        with self._repo(True) as repo:
            ok, _ = gates.check_git_clean(repo)
            self.assertFalse(ok)


class TestCli(unittest.TestCase):
    def _write_fixtures(self, tmp):
        kc = Path(tmp) / "kc.bin"
        kc.write_bytes(make_kc())
        board = Path(tmp) / "PianoA830Board.o"
        board.write_bytes(bytes.fromhex(SQE_GOOD))
        trust = Path(tmp) / "kernel.macho.trustcache"
        trust.write_bytes(make_trustcache())
        log = Path(tmp) / "kc-build.log"
        log.write_text("vtable check A vs B: 0 problem slots\nkeeping 74 kexts\n")
        return kc, board, trust, log

    def _run(self, *args):
        return subprocess.run(
            [sys.executable, str(TOOLS / "check-kc-gates.py"), *map(str, args)],
            capture_output=True, text=True)

    def test_cli_pass(self):
        with tempfile.TemporaryDirectory() as tmp:
            kc, board, trust, log = self._write_fixtures(tmp)
            proc = self._run("--kc", kc, "--board-obj", board,
                             "--trustcache", trust, "--kc-log", log,
                             "--expect-sqe-sha256", SQE_GOOD,
                             "--forbid-sqe-sha256", SQE_STALE,
                             "--expect-bundle-cdhash", CDHASH)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            for gate in ("Gate 1", "Gate 2", "Gate 3", "Gate 4", "Gate 5"):
                self.assertIn(f"PASS  {gate}", proc.stdout)

    def test_cli_fail_bad_cdhash(self):
        with tempfile.TemporaryDirectory() as tmp:
            kc, board, trust, log = self._write_fixtures(tmp)
            proc = self._run("--kc", kc, "--board-obj", board,
                             "--trustcache", trust, "--kc-log", log,
                             "--expect-sqe-sha256", SQE_GOOD,
                             "--expect-bundle-cdhash", "ff" * 20)
            self.assertEqual(proc.returncode, 1)
            self.assertIn("FAIL  Gate 5", proc.stdout)

    def test_cli_fail_zero_byte_firmware_dir(self):
        with tempfile.TemporaryDirectory() as tmp:
            kc, board, trust, log = self._write_fixtures(tmp)
            fw = Path(tmp) / "fw"
            fw.mkdir()
            (fw / "gen80000_sqe.fw").write_bytes(b"")
            proc = self._run("--kc", kc, "--firmware-dir", fw)
            self.assertEqual(proc.returncode, 1)
            self.assertIn("0 bytes", proc.stdout)

    def test_cli_fail_pin_only_kc_with_firmware_dir(self):
        # The --no-firmware staging shape: the KC carries the real 32-byte pin
        # digest but not the firmware payload — Gate 3 must fail, not pass.
        sqe = b"\xa5" * 4096
        with tempfile.TemporaryDirectory() as tmp:
            kc, board, trust, log = self._write_fixtures(tmp)
            pin_only = (make_kc(include_sqe=False)
                        + bytes.fromhex(hashlib.sha256(sqe).hexdigest()))
            Path(kc).write_bytes(pin_only)
            fw = Path(tmp) / "fw"
            fw.mkdir()
            (fw / "gen80000_sqe.fw").write_bytes(sqe)
            proc = self._run("--kc", kc, "--trustcache", trust, "--kc-log", log,
                             "--firmware-dir", fw)
            self.assertEqual(proc.returncode, 1)
            self.assertIn("FAIL  Gate 3", proc.stdout)
            self.assertIn("payload bytes", proc.stdout)

    def test_cli_pass_with_firmware_dir_payload(self):
        sqe = b"\xa5" * 4096
        with tempfile.TemporaryDirectory() as tmp:
            kc, board, trust, log = self._write_fixtures(tmp)
            linked = (make_kc(include_sqe=False)
                      + bytes.fromhex(hashlib.sha256(sqe).hexdigest())
                      + sqe + b"\x00" * 8 + struct.pack("<Q", len(sqe)))
            Path(kc).write_bytes(linked)
            fw = Path(tmp) / "fw"
            fw.mkdir()
            (fw / "gen80000_sqe.fw").write_bytes(sqe)
            proc = self._run("--kc", kc, "--trustcache", trust, "--kc-log", log,
                             "--expect-bundle-cdhash", CDHASH, "--firmware-dir", fw)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("PASS  Gate 3", proc.stdout)

    def test_cli_fail_tiny_firmware_dir(self):
        with tempfile.TemporaryDirectory() as tmp:
            kc, board, trust, log = self._write_fixtures(tmp)
            fw = Path(tmp) / "fw"
            fw.mkdir()
            (fw / "gen80000_sqe.fw").write_bytes(b"\xa5" * 100)
            proc = self._run("--kc", kc, "--firmware-dir", fw)
            self.assertEqual(proc.returncode, 1)
            self.assertIn("placeholder", proc.stdout)

    def test_cli_coalesce_report_wired(self):
        sqe = b"\xa5" * 4096
        entry = {"kept": "PianoA830Firmware.o", "kind": "strong",
                 "dropped": ["NativeAdrenoFirmwareDefaults.o"]}
        report = {gates.COALESCE_SYMBOLS[0]: dict(entry),
                  gates.COALESCE_SYMBOLS[1]: dict(entry)}
        with tempfile.TemporaryDirectory() as tmp:
            kc, board, trust, log = self._write_fixtures(tmp)
            linked = (make_kc(include_sqe=False)
                      + bytes.fromhex(hashlib.sha256(sqe).hexdigest())
                      + sqe + b"\x00" * 8 + struct.pack("<Q", len(sqe)))
            Path(kc).write_bytes(linked)
            fw = Path(tmp) / "fw"
            fw.mkdir()
            (fw / "gen80000_sqe.fw").write_bytes(sqe)
            good = Path(tmp) / "coalesce-report.json"
            good.write_text(json.dumps(report))
            proc = self._run("--kc", kc, "--trustcache", trust, "--kc-log", log,
                             "--expect-bundle-cdhash", CDHASH, "--firmware-dir", fw,
                             "--coalesce-report", good)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("PASS  Gate 3", proc.stdout)
            self.assertIn("defaults_dropped=True", proc.stdout)
            bad = Path(tmp) / "bad-report.json"
            bad.write_text("{}")
            proc = self._run("--kc", kc, "--trustcache", trust, "--kc-log", log,
                             "--expect-bundle-cdhash", CDHASH, "--firmware-dir", fw,
                             "--coalesce-report", bad)
            self.assertEqual(proc.returncode, 1)
            self.assertIn("FAIL  Gate 3", proc.stdout)

    def test_cli_fail_empty_expect_sqe(self):
        with tempfile.TemporaryDirectory() as tmp:
            kc, board, trust, log = self._write_fixtures(tmp)
            proc = self._run("--kc", kc, "--expect-sqe-sha256", gates.EMPTY_SHA256)
            self.assertEqual(proc.returncode, 1)
            self.assertIn("not a pin", proc.stdout)

    def test_cli_json(self):
        with tempfile.TemporaryDirectory() as tmp:
            kc, board, trust, log = self._write_fixtures(tmp)
            proc = self._run("--kc", kc, "--board-obj", board,
                             "--trustcache", trust, "--kc-log", log,
                             "--expect-sqe-sha256", SQE_GOOD,
                             "--expect-bundle-cdhash", CDHASH, "--json")
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            import json
            report = json.loads(proc.stdout[proc.stdout.index("{"):])
            self.assertTrue(report["pass"])
            self.assertEqual(len(report["results"]), 5)


class TestGate4Cpusubtype(unittest.TestCase):
    """Gate 4 hard-fails when a real MH_FILESET's com.apple.kernel entry carries
    a cpusubtype off the fileset root's; synthetic non-fileset fixtures skip it."""

    def test_drift_fails_with_hex(self):
        kc = make_fileset_kc(kernel_cpusubtype=0x1, root_cpusubtype=0x2)
        ok, detail = gates.gate4_kext_integrity(kc)
        self.assertFalse(ok)
        self.assertIn("cpusubtype mismatch", detail)
        self.assertIn("0x2", detail)
        self.assertIn("0x1", detail)

    def test_aligned_passes(self):
        kc = make_fileset_kc(kernel_cpusubtype=0x2, root_cpusubtype=0x2)
        ok, detail = gates.gate4_kext_integrity(kc)
        self.assertTrue(ok, detail)
        self.assertIn("cpusubtype aligned", detail)

    def test_non_fileset_skipped(self):
        ok, detail = gates.gate4_kext_integrity(make_kc())
        self.assertTrue(ok, detail)
        self.assertNotIn("cpusubtype", detail)


class TestGate4ArmDtOptions(unittest.TestCase):
    """Gate 4 hard-fails when a KC containing ArmDTPlatform omits ('options')\\0
    from excludeList(), blocking IONVRAM; synthetic fixtures without ArmDTPlatform skip it."""

    def test_missing_options_exclude_fails(self):
        kc = make_kc() + b"\x00ArmDTPlatform\x00()\x00"
        ok, detail = gates.gate4_kext_integrity(kc)
        self.assertFalse(ok)
        self.assertIn("('options')", detail)
        self.assertIn("IONVRAM", detail)

    def test_present_options_exclude_passes(self):
        kc = make_kc() + b"\x00ArmDTPlatform\x00('options')\x00"
        ok, detail = gates.gate4_kext_integrity(kc)
        self.assertTrue(ok, detail)
        self.assertIn("ArmDTPlatform excludeList includes ('options')", detail)

    def test_absent_armdt_skipped(self):
        ok, detail = gates.gate4_kext_integrity(make_kc())
        self.assertTrue(ok, detail)
        self.assertNotIn("ArmDTPlatform", detail)


class TestAlignKcCpusubtype(unittest.TestCase):
    """tooling/kc/align-kc-cpusubtype.py: aligns a drifted entry in place, leaves
    a consistent KC untouched, fail-closes on non-filesets and missing entries."""

    def setUp(self):
        self.align = load_module(
            "align_kc_cpusubtype", REPO / "tooling" / "kc" / "align-kc-cpusubtype.py")

    def _write(self, kc):
        fd, path = tempfile.mkstemp(suffix=".bin")
        with os.fdopen(fd, "wb") as f:
            f.write(kc)
        self.addCleanup(os.unlink, path)
        return path

    def test_misaligned_entry_is_fixed_in_place(self):
        path = self._write(make_fileset_kc(kernel_cpusubtype=0x1, root_cpusubtype=0x2))
        self.assertEqual(self.align.main(path), 0)
        data = Path(path).read_bytes()
        fileoff, root_cs = self.align.find_kernel_entry(data)
        self.assertEqual(root_cs, 0x2)
        entry_cs, = struct.unpack_from("<I", data, fileoff + 8)
        self.assertEqual(entry_cs, 0x2)

    def test_consistent_is_untouched(self):
        kc = make_fileset_kc(kernel_cpusubtype=0x2, root_cpusubtype=0x2)
        path = self._write(kc)
        self.assertEqual(self.align.main(path), 0)
        self.assertEqual(Path(path).read_bytes(), kc)

    def test_non_fileset_fails_closed(self):
        path = self._write(make_kc())
        self.assertEqual(self.align.main(path), 2)

    def test_missing_kernel_entry_fails_closed(self):
        kc = bytearray(make_fileset_kc(kernel_cpusubtype=0x2, root_cpusubtype=0x2))
        i = bytes(kc).index(b"com.apple.kernel")
        kc[i:i + 16] = b"com.apple.other\x00"
        path = self._write(bytes(kc))
        self.assertEqual(self.align.main(path), 2)


# --------------------------------------------------------------------------
# M0 Gate 3 OSS Mode, Standalone --esp-dir, and M1 Gate 6A unixnu.toml tests
# --------------------------------------------------------------------------

nvv3 = load_module("nvv3_kc_gates_test", REPO / "tooling" / "adt" / "nvv3.py")


def make_fw_pin(rel_path, size, digest_bytes, flags=0):
    return struct.pack("<8s88sII32s", b"PianoFw1", rel_path.encode("ascii"), size, flags, digest_bytes)


def make_oss_fw_fixtures():
    sqe = b"\x51" * 4096
    boe = b"\x42" * 4096
    kbd = b"\x4b" * 4096
    return {
        "PianoA830/gen80000_sqe.fw": sqe,
        "PianoTouch/novatek_nt36532_piano_fw_boe.bin": boe,
        "PianoKeyboard/MCU_Upgrade.bin": kbd,
    }


def make_oss_kc(fw_files=None, extra_pins=b""):
    if fw_files is None:
        fw_files = make_oss_fw_fixtures()
    pins = b"".join(
        make_fw_pin(rel, len(data), hashlib.sha256(data).digest())
        for rel, data in fw_files.items()
    )
    return make_kc(include_sqe=False) + b"\x00" + pins + extra_pins


def _pack_adt_node(node):
    props, children = node
    out = struct.pack("<II", len(props), len(children))
    for name, value in props:
        out += name.encode().ljust(32, b"\0")
        out += struct.pack("<I", len(value))
        out += value + bytes((-len(value)) & 3)
    for child in children:
        out += _pack_adt_node(child)
    return out


def make_synth_273_adt(serial=b"DVMPIANO001".ljust(32, b"\x00"),
                       boot_args=b"piano-dpu-modes=120"):
    bank = nvv3.build(mlb="0123456789ABCDEFG", rom=bytes.fromhex("02abcdef0102"))
    chosen_props = [
        ("name", b"chosen\0"),
        ("text-fixups", b"Storage,1,2,3\x00PlistFile,4,5,6\x00"),
        ("root-matching", b"<dict><key>IOProviderClass</key><string>IOMedia</string></dict>"),
        ("piano-boot-args-ram", boot_args),
        ("unique-device-id", bytes.fromhex("0123456789abcdef0123456789abcdef")),
        ("nvram-bank-size", struct.pack("<I", len(bank))),
        ("nvram-proxy-data", bank),
        ("nvram-raw", struct.pack("<I", 0)),
    ]
    defaults_props = [
        ("name", b"defaults\0"),
        ("no-effaceable-storage", struct.pack("<I", 1)),
    ]
    product_props = [
        ("name", b"product\0"),
        ("product-soc-name", b"Snapdragon 8 Elite\0"),
    ]
    root_props = [
        ("model", b"Mac17,11\0"),
        ("serial-number", serial),
    ]
    return _pack_adt_node((root_props, [(chosen_props, []), (defaults_props, []), (product_props, [])]))


def make_synth_ram_img(adt_bytes, unixnu_toml_bytes=None):
    """Build a minimal synthetic Android v2 boot image with a FAT32 ramdisk."""
    bps, spc = 512, 1
    cluster = bps * spc
    reserved, nfats, fat_size = 1, 1, 2
    fat_offset = reserved * bps
    data_offset = (reserved + nfats * fat_size) * bps
    # Clusters: 2=root, 3=EFI, 4=UniXNU, 5=Payloads, 6..=adt, then unixnu.toml if present
    adt_clusters = max(1, (len(adt_bytes) + cluster - 1) // cluster)
    toml_clusters = max(1, (len(unixnu_toml_bytes) + cluster - 1) // cluster) if unixnu_toml_bytes is not None else 0
    total_clusters = 4 + adt_clusters + toml_clusters  # clusters 2 .. 2+total_clusters-1
    ramdisk = bytearray(data_offset + total_clusters * cluster)
    struct.pack_into("<H", ramdisk, 11, bps)
    ramdisk[13] = spc
    struct.pack_into("<H", ramdisk, 14, reserved)
    ramdisk[16] = nfats
    struct.pack_into("<I", ramdisk, 36, fat_size)
    struct.pack_into("<I", ramdisk, 44, 2)
    ramdisk[54:62] = b"FAT32   "

    def fat_set(c, val):
        struct.pack_into("<I", ramdisk, fat_offset + c * 4, val)

    fat_set(0, 0x0FFFFFF8)
    fat_set(1, 0x0FFFFFFF)
    for c in (2, 3, 4, 5):
        fat_set(c, 0x0FFFFFFF)

    def put_chain(start_c, data):
        n = max(1, (len(data) + cluster - 1) // cluster)
        for i in range(n):
            c = start_c + i
            fat_set(c, c + 1 if i + 1 < n else 0x0FFFFFFF)
            off = data_offset + (c - 2) * cluster
            chunk = data[i * cluster:(i + 1) * cluster]
            ramdisk[off:off + len(chunk)] = chunk

    def sfn(name8, ext3, attr, first, size):
        e = bytearray(32)
        e[0:8] = name8.encode().ljust(8)[:8]
        e[8:11] = ext3.encode().ljust(3)[:3]
        e[11] = attr
        struct.pack_into("<H", e, 20, (first >> 16) & 0xFFFF)
        struct.pack_into("<H", e, 26, first & 0xFFFF)
        struct.pack_into("<I", e, 28, size)
        return bytes(e)

    def lfn(long_name):
        # Split into 13-char UTF-16LE chunks emitted in reverse order
        chunks = [long_name[i:i + 13] for i in range(0, len(long_name), 13)]
        out = b""
        for idx in range(len(chunks), 0, -1):
            seq = idx | (0x40 if idx == len(chunks) else 0)
            part = chunks[idx - 1]
            # Pad with NUL then 0xFFFF per FAT LFN spec
            u16 = (part.encode("utf-16-le") + b"\x00\x00").ljust(26, b"\xff")[:26]
            e = bytearray(32)
            e[0] = seq
            e[11] = 0x0F
            e[1:11] = u16[:10]
            e[14:26] = u16[10:22]
            e[28:32] = u16[22:26]
            out += bytes(e)
        return out

    def put_dir(c, raw):
        off = data_offset + (c - 2) * cluster
        ramdisk[off:off + len(raw)] = raw

    put_dir(2, sfn("EFI", "", 0x10, 3, 0) + b"\x00" * 32)
    unixnu_entries = sfn("PAYLOADS", "", 0x10, 5, 0)
    adt_start = 6
    put_chain(adt_start, adt_bytes)
    put_dir(5, lfn("kernel.macho.adt") + sfn("KERNEL~1", "ADT", 0x01, adt_start, len(adt_bytes)) + b"\x00" * 32)
    if unixnu_toml_bytes is not None:
        toml_start = adt_start + adt_clusters
        put_chain(toml_start, unixnu_toml_bytes)
        unixnu_entries += lfn("unixnu.toml") + sfn("UNIXNU~1", "TOM", 0x01, toml_start, len(unixnu_toml_bytes))
    put_dir(4, unixnu_entries + b"\x00" * 32)
    put_dir(3, sfn("UNIXNU", "", 0x10, 4, 0) + b"\x00" * 32)

    page_size = 4096
    kernel = b"\x00" * 16
    hdr = bytearray(page_size)
    hdr[:8] = b"ANDROID!"
    struct.pack_into("<10I", hdr, 8, len(kernel), 0, len(ramdisk), 0, 0, 0, 0, page_size, 0, 0)
    k_padded = kernel.ljust(page_size, b"\x00")
    return bytes(hdr) + k_padded + bytes(ramdisk)


class TestGate3OssMode(unittest.TestCase):
    def _run(self, *args):
        return subprocess.run(
            [sys.executable, str(TOOLS / "check-kc-gates.py"), *map(str, args)],
            capture_output=True, text=True)

    def test_oss_mode_passes_with_valid_pins_and_no_payload(self):
        with tempfile.TemporaryDirectory() as tmp:
            kc = Path(tmp) / "kc.bin"
            kc.write_bytes(make_oss_kc())
            trust = Path(tmp) / "kernel.macho.trustcache"
            trust.write_bytes(make_trustcache())
            log = Path(tmp) / "kc-build.log"
            log.write_text("vtable check A vs B: 0 problem slots\nkeeping 74 kexts\n")
            proc = self._run("--kc", kc, "--oss-mode", "--trustcache", trust,
                             "--kc-log", log, "--expect-bundle-cdhash", CDHASH)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            for gate in ("Gate 1", "Gate 2", "Gate 3", "Gate 4", "Gate 5"):
                self.assertIn(f"PASS  {gate}", proc.stdout)

    def test_oss_mode_fails_missing_required_pin(self):
        for omitted in gates.OSS_REQUIRED_PINS:
            fw_files = {k: v for k, v in make_oss_fw_fixtures().items() if k != omitted}
            ok, detail = gates.gate3_oss_runtime_pins(make_oss_kc(fw_files=fw_files))
            self.assertFalse(ok, detail)
            self.assertIn(omitted, detail)

    def test_oss_mode_fails_zero_and_empty_hash_or_zero_size_pins(self):
        base = make_oss_fw_fixtures()
        bad_variants = [
            make_fw_pin("PianoA830/gen80000_sqe.fw", 0, hashlib.sha256(b"x").digest()),
            make_fw_pin("PianoA830/gen80000_sqe.fw", 4096, b"\x00" * 32),
            make_fw_pin("PianoTouch/novatek_nt36532_piano_fw_boe.bin", 4096,
                        bytes.fromhex(gates.EMPTY_SHA256)),
        ]
        for bad_pin in bad_variants:
            kc = make_kc(include_sqe=False) + bad_pin
            ok, detail = gates.gate3_oss_runtime_pins(kc)
            self.assertFalse(ok, detail)
            self.assertIn("invalid PianoFw1 pin", detail)
        # Also verify passing a valid KC plus an invalid pin fails closed.
        kc_mixed = make_oss_kc(fw_files=base, extra_pins=bad_variants[1])
        ok, detail = gates.gate3_oss_runtime_pins(kc_mixed)
        self.assertFalse(ok, detail)

    def test_oss_mode_fails_when_payload_embedded_in_kc(self):
        fw_files = make_oss_fw_fixtures()
        sqe = fw_files["PianoA830/gen80000_sqe.fw"]
        embedded_kc = make_oss_kc(fw_files=fw_files) + sqe + b"\x00" * 4 + struct.pack("<Q", len(sqe))
        ok, detail = gates.gate3_oss_runtime_pins(embedded_kc)
        self.assertFalse(ok, detail)
        self.assertIn("embedded proprietary firmware payload", detail)

    def test_oss_mode_supports_multiversion_pins(self):
        fw_files = make_oss_fw_fixtures()
        boe_v2 = b"\x77" * 8192
        extra = make_fw_pin("PianoTouch/novatek_nt36532_piano_fw_boe.bin",
                            len(boe_v2), hashlib.sha256(boe_v2).digest())
        kc = make_oss_kc(fw_files=fw_files, extra_pins=extra)
        with tempfile.TemporaryDirectory() as tmp:
            esp_uni = Path(tmp) / "EFI/UniXNU"
            fw_dir = esp_uni / "firmware"
            for rel, data in fw_files.items():
                p = fw_dir / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(boe_v2 if rel.endswith("_boe.bin") else data)
            ok, detail = gates.gate3_oss_runtime_pins(kc, esp_root=esp_uni)
            self.assertTrue(ok, detail)


class TestStandaloneEspDir(unittest.TestCase):
    CLEAN_TOML = (
        'version = 1\n'
        '[boot]\ntimeout = 5\ndefault = "macos"\n'
        '[[entry]]\nid = "macos"\ntitle = "macOS"\ntype = "xnu"\n'
        'path = "kernel.macho"\n'
        'args = "kt_fixed_zones=120 native-ufs-root=1 native-ufs-root-part=macos"\n'
    )

    def _stage_esp(self, tmp, *, payloads_subdir=True, toml_text=CLEAN_TOML,
                   fw_files=None, kc_bytes=None, adt_bytes=None):
        esp = Path(tmp) / "esp"
        uni = esp / "EFI" / "UniXNU"
        target_dir = (uni / "Payloads") if payloads_subdir else uni
        target_dir.mkdir(parents=True, exist_ok=True)
        fw_files = fw_files if fw_files is not None else make_oss_fw_fixtures()
        kc_data = kc_bytes if kc_bytes is not None else make_oss_kc(fw_files=fw_files)
        adt_data = adt_bytes if adt_bytes is not None else make_synth_273_adt()
        (target_dir / "kernel.macho").write_bytes(kc_data)
        (target_dir / "kernel.macho.adt").write_bytes(adt_data)
        (target_dir / "kernel.macho.trustcache").write_bytes(make_trustcache())
        if toml_text is not None:
            (uni / "unixnu.toml").write_text(toml_text)
        for rel, data in fw_files.items():
            p = uni / "firmware" / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(data)
        log = Path(tmp) / "kc-build.log"
        log.write_text("vtable check A vs B: 0 problem slots\nkeeping 74 kexts\n")
        return esp, uni, log

    def _run(self, *args):
        return subprocess.run(
            [sys.executable, str(TOOLS / "check-kc-gates.py"), *map(str, args)],
            capture_output=True, text=True)

    def test_esp_dir_passes_both_layouts_and_skips_6b_cleanly(self):
        with tempfile.TemporaryDirectory() as tmp:
            esp, uni, log = self._stage_esp(tmp, payloads_subdir=True)
            # Contract form: --esp-dir <ESP_MOUNT>/EFI/UniXNU
            proc = self._run("--esp-dir", uni, "--kc-log", log,
                             "--expect-bundle-cdhash", CDHASH, "--json")
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            for gate in ("Gate 1", "Gate 2", "Gate 3", "Gate 4", "Gate 5", "Gate 6A"):
                self.assertIn(f"PASS  {gate}", proc.stdout)
            self.assertIn("SKIP  Gate 6B", proc.stdout)
            self.assertIn("N/A", proc.stdout)
            report = json.loads(proc.stdout[proc.stdout.index("{"):])
            self.assertTrue(report["pass"])
            self.assertEqual(len(report["results"]), 6)

        with tempfile.TemporaryDirectory() as tmp:
            esp, _uni, log = self._stage_esp(tmp, payloads_subdir=False)
            # Normalized mount-root form: --esp-dir <ESP_MOUNT> with root-level payloads
            proc = self._run("--esp-dir", esp, "--kc-log", log,
                             "--expect-bundle-cdhash", CDHASH)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("ALL GATES PASS", proc.stdout)

    def test_esp_dir_fail_closed_when_kc_log_or_cdhash_missing(self):
        with tempfile.TemporaryDirectory() as tmp:
            _esp, uni, log = self._stage_esp(tmp)
            no_log = self._run("--esp-dir", uni, "--expect-bundle-cdhash", CDHASH)
            self.assertEqual(no_log.returncode, 1)
            self.assertIn("FAIL  Gate 4", no_log.stdout)

            no_cdhash = self._run("--esp-dir", uni, "--kc-log", log)
            self.assertEqual(no_cdhash.returncode, 1)
            self.assertIn("FAIL  Gate 5", no_cdhash.stdout)

    def test_esp_dir_fail_closed_missing_or_mismatched_firmware(self):
        with tempfile.TemporaryDirectory() as tmp:
            _esp, uni, log = self._stage_esp(tmp)
            (uni / "firmware/PianoKeyboard/MCU_Upgrade.bin").unlink()
            proc = self._run("--esp-dir", uni, "--kc-log", log,
                             "--expect-bundle-cdhash", CDHASH)
            self.assertEqual(proc.returncode, 1)
            self.assertIn("FAIL  Gate 3", proc.stdout)
            self.assertIn("MCU_Upgrade.bin", proc.stdout)

        with tempfile.TemporaryDirectory() as tmp:
            _esp, uni, log = self._stage_esp(tmp)
            (uni / "firmware/PianoTouch/novatek_nt36532_piano_fw_boe.bin").write_bytes(b"corrupt")
            proc = self._run("--esp-dir", uni, "--kc-log", log,
                             "--expect-bundle-cdhash", CDHASH)
            self.assertEqual(proc.returncode, 1)
            self.assertIn("FAIL  Gate 3", proc.stdout)

    def test_esp_dir_detects_raw_embedded_payload_in_kc(self):
        fw_files = make_oss_fw_fixtures()
        raw_embedded = make_oss_kc(fw_files=fw_files) + fw_files["PianoA830/gen80000_sqe.fw"]
        with tempfile.TemporaryDirectory() as tmp:
            _esp, uni, log = self._stage_esp(tmp, fw_files=fw_files, kc_bytes=raw_embedded)
            proc = self._run("--esp-dir", uni, "--kc-log", log,
                             "--expect-bundle-cdhash", CDHASH)
            self.assertEqual(proc.returncode, 1)
            self.assertIn("FAIL  Gate 3", proc.stdout)
            self.assertIn("embedded proprietary firmware payload", proc.stdout)

    def test_esp_dir_with_baseline_runs_gate6b(self):
        with tempfile.TemporaryDirectory() as tmp:
            sub_a = Path(tmp) / "a"
            sub_b = Path(tmp) / "b"
            sub_a.mkdir()
            sub_b.mkdir()
            _esp_a, uni_a, log = self._stage_esp(sub_a, adt_bytes=make_synth_273_adt(
                serial=b"DVMPIANO001".ljust(32, b"\x00")))
            _esp_b, uni_b, _ = self._stage_esp(sub_b, adt_bytes=make_synth_273_adt(
                serial=b"DVMPIANO002".ljust(32, b"\x00")))
            ok_proc = self._run("--esp-dir", uni_a, "--kc-log", log,
                                "--expect-bundle-cdhash", CDHASH,
                                "--baseline-img", uni_b)
            self.assertEqual(ok_proc.returncode, 0, ok_proc.stdout + ok_proc.stderr)
            self.assertIn("PASS  Gate 6B", ok_proc.stdout)

            # Unallowlisted ADT drift fails Gate 6B
            _esp_c, uni_c, _ = self._stage_esp(Path(tmp) / "c", adt_bytes=make_synth_273_adt(
                boot_args=b"piano-dpu-modes=120 piano-extra=1"))
            # Add /:serial-number only is allowed; /chosen:piano-boot-args-ram is also allowed;
            # remove a file from c to verify file-list drift fails 6B.
            (uni_c / "unixnu.toml").write_text(self.CLEAN_TOML)
            (uni_c / "extra.txt").write_bytes(b"drift")
            bad_proc = self._run("--esp-dir", uni_a, "--kc-log", log,
                                 "--expect-bundle-cdhash", CDHASH,
                                 "--baseline-img", uni_c)
            self.assertEqual(bad_proc.returncode, 1)
            self.assertIn("FAIL  Gate 6B", bad_proc.stdout)


class TestGate6aUnixnuToml(unittest.TestCase):
    def _run(self, *args):
        return subprocess.run(
            [sys.executable, str(TOOLS / "check-kc-gates.py"), *map(str, args)],
            capture_output=True, text=True)

    def test_gate6a_rejects_retired_data_persist_and_lba_in_unixnu_toml(self):
        adt = make_synth_273_adt()
        clean = (
            'version = 1\n[[entry]]\nid = "macos"\ntype = "xnu"\n'
            'args = "kt_fixed_zones=120 native-ufs-root-part=macos"\n'
        )
        ok, detail = gates.gate6a_adt_boot_properties(adt, unixnu_toml=clean)
        self.assertTrue(ok, detail)
        self.assertIn("unixnu.toml clean", detail)

        bad_persist = (
            'version = 1\n[[entry]]\nid = "macos"\ntype = "xnu"\n'
            'args = "kt_fixed_zones=120 data-persist=2 native-ufs-root-part=macos"\n'
        )
        ok, detail = gates.gate6a_adt_boot_properties(adt, unixnu_toml=bad_persist)
        self.assertFalse(ok)
        self.assertIn("data-persist=", detail)

        bad_lba = (
            'version = 1\n[[entry]]\nid = "macos"\ntype = "xnu"\n'
            'args = "kt_fixed_zones=120 data-store-lba=130000000"\n'
        )
        ok, detail = gates.gate6a_adt_boot_properties(adt, unixnu_toml=bad_lba)
        self.assertFalse(ok)
        self.assertIn("data-store-lba=", detail)

    def test_ram_img_fat32_unixnu_toml_check(self):
        adt = make_synth_273_adt()
        with tempfile.TemporaryDirectory() as tmp:
            # 1. Existing synthetic --ram-img without unixnu.toml still passes Gate 6A
            no_toml_img = Path(tmp) / "no-toml.img"
            no_toml_img.write_bytes(make_synth_ram_img(adt, None))
            p1 = self._run("--adt-only", "--ram-img", no_toml_img)
            self.assertEqual(p1.returncode, 0, p1.stdout + p1.stderr)

            # 2. --ram-img with clean unixnu.toml passes Gate 6A
            clean_toml = (
                b'version = 1\n[[entry]]\nid = "macos"\ntype = "xnu"\n'
                b'args = "kt_fixed_zones=120 native-ufs-root-part=macos"\n'
            )
            clean_img = Path(tmp) / "clean.img"
            clean_img.write_bytes(make_synth_ram_img(adt, clean_toml))
            p2 = self._run("--adt-only", "--ram-img", clean_img)
            self.assertEqual(p2.returncode, 0, p2.stdout + p2.stderr)
            self.assertIn("unixnu.toml clean", p2.stdout)

            # 3. --ram-img with data-persist= in unixnu.toml fails Gate 6A
            bad_toml = (
                b'version = 1\n[[entry]]\nid = "macos"\ntype = "xnu"\n'
                b'args = "kt_fixed_zones=120 data-persist=2 native-ufs-root-part=macos"\n'
            )
            bad_img = Path(tmp) / "bad.img"
            bad_img.write_bytes(make_synth_ram_img(adt, bad_toml))
            p3 = self._run("--adt-only", "--ram-img", bad_img)
            self.assertEqual(p3.returncode, 1)
            self.assertIn("FAIL  Gate 6A", p3.stdout)
            self.assertIn("data-persist=", p3.stdout)

    def test_esp_dir_rejects_data_persist_in_unixnu_toml(self):
        with tempfile.TemporaryDirectory() as tmp:
            esp = Path(tmp) / "esp"
            uni = esp / "EFI/UniXNU"
            (uni / "Payloads").mkdir(parents=True)
            fw_files = make_oss_fw_fixtures()
            (uni / "Payloads/kernel.macho").write_bytes(make_oss_kc(fw_files=fw_files))
            (uni / "Payloads/kernel.macho.adt").write_bytes(make_synth_273_adt())
            (uni / "Payloads/kernel.macho.trustcache").write_bytes(make_trustcache())
            (uni / "unixnu.toml").write_text(
                'version = 1\n[[entry]]\nid = "macos"\ntype = "xnu"\n'
                'args = "kt_fixed_zones=120 data-persist=2"\n'
            )
            for rel, data in fw_files.items():
                p = uni / "firmware" / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(data)
            log = Path(tmp) / "kc-build.log"
            log.write_text("vtable check A vs B: 0 problem slots\nkeeping 74 kexts\n")
            proc = self._run("--esp-dir", uni, "--kc-log", log,
                             "--expect-bundle-cdhash", CDHASH)
            self.assertEqual(proc.returncode, 1)
            self.assertIn("FAIL  Gate 6A", proc.stdout)
            self.assertIn("data-persist=", proc.stdout)


if __name__ == "__main__":
    unittest.main()
