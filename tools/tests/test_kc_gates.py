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
        # --allow-no-usbhost allows legacy non-A2 fixtures (>= 29 / keeping >= 60).
        bundles = sorted(gates.MANDATORY_BUNDLES_BASE) + [f"Legacy{i}" for i in range(15)]
        kc = make_kc(bundles=bundles)
        self.assertFalse(gates.gate4_kext_integrity(kc)[0])
        log = "vtable check A vs B: 0 problem slots\nkeeping 60 kexts\n"
        ok, detail = gates.gate4_kext_integrity(kc, log, allow_no_usbhost=True)
        self.assertTrue(ok, detail)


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


if __name__ == "__main__":
    unittest.main()
