#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The 27.3 ADT parity contract and the Gate 6 boot-safety/baseline gates:
the k273 toml's required properties (the 14 text-fixups strings encoding to
exactly 465 bytes, the defaults/product additions), make-piano-adt.py's
PIANO_ROOT_VOLUME_UUID priority, and Gate 6A/6B on synthetic ADTs."""

import importlib.util
import struct
import sys
import tempfile
import types
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
TOOLS = REPO / "tools"


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


try:
    import tomllib
except ModuleNotFoundError:
    from pip._vendor import tomli as tomllib

gates = load_module("check_kc_gates_adt_test", TOOLS / "check-kc-gates.py")
nvv3 = load_module("nvv3_adt_gate_test", REPO / "tooling" / "adt" / "nvv3.py")

# The golden ADT's 14 strings, in order (the golden desktop-booted image).
TEXT_FIXUPS = [
    "Storage,13b760,3e230194,000080d2",
    "Storage,13bef8,58210194,000080d2",
    "Storage,13ce40,861d0194,000080d2",
    "Storage,13dc90,f2190194,000080d2",
    "Storage,2348c0,24190194,000080d2",
    "Storage,23500c,51170194,000080d2",
    "Storage,235ee4,9b130194,000080d2",
    "Storage,236cc4,23100194,000080d2",
    "Storage,11f948,e8170054,bf000014",
    "Storage,2198c0,e8170054,bf000014",
    "Storage,1191d4,080600b4,30000014",
    "Storage,21355c,080600b4,30000014",
    "PlistFile,bfe5c,e0090034,4f000014",
    "PlistFile,17be50,e0090034,4f000014",
]
SYNTHETIC_MLB = "0123456789ABCDEFG"
SYNTHETIC_ROM = bytes.fromhex("02abcdef0102")


def fixups_bytes(strings):
    """The generator's "strings" convention: every entry NUL-terminated."""
    return b"".join(s.encode("ascii") + b"\x00" for s in strings)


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


SYNTHETIC_SERIAL_32B = b"DVMPIANO001".ljust(32, b"\x00")
SYNTHETIC_UDID_16B = bytes.fromhex("0123456789abcdef0123456789abcdef")


def synth_adt(model=b"Mac17,11", fixups=fixups_bytes(TEXT_FIXUPS), no_effaceable=True,
              root_matching=True, boot_args=True, nvram=True, chip_id=None, extra_chosen=(),
              serial=SYNTHETIC_SERIAL_32B, udid=SYNTHETIC_UDID_16B):
    chosen_props = [("name", b"chosen\0")]
    if fixups is not None:
        chosen_props.append(("text-fixups", fixups))
    if root_matching:
        chosen_props.append(("root-matching",
                             b"<dict><key>IOProviderClass</key><string>IOMedia</string></dict>"))
    if boot_args:
        chosen_props.append(("piano-boot-args-ram", b"piano-dpu-modes=120"))
    if nvram:
        bank = nvv3.build(mlb=SYNTHETIC_MLB, rom=SYNTHETIC_ROM)
        chosen_props += [("nvram-bank-size", struct.pack("<I", len(bank))),
                         ("nvram-proxy-data", bank),
                         ("nvram-raw", struct.pack("<I", 0))]
    if udid is not None:
        chosen_props.append(("unique-device-id", udid))
    if chip_id is not None:
        chosen_props.append(("unique-chip-id", chip_id))
    chosen_props += list(extra_chosen)
    defaults_props = [("name", b"defaults\0")]
    if no_effaceable:
        defaults_props.append(("no-effaceable-storage", struct.pack("<I", 1)))
    defaults_props.append(("fp-identity-scrambler-version", struct.pack("<I", 2)))
    product = ([("name", b"product\0"),
                ("product-soc-name", b"Snapdragon 8 Elite\0")], [])
    root_props = [("model", model + b"\0")]
    if serial is not None:
        root_props.append(("serial-number", serial))
    return pack((root_props,
                 [(chosen_props, []), (defaults_props, []), product]))


def build_synth_fat32():
    """A minimal FAT32 image (512B BPB, 1-sector FAT, clusters 2-6): the root
    directory carries a 0x08 volume label plus "."/"..", and
    EFI/UniXNU/Payloads holds an LFN-named 0x01 read-only file. Returns the
    image bytes; the file's payload blob is b"ADT-BYTES-FOR-TEST"."""
    bps, spc = 512, 1
    cluster = bps * spc
    reserved, nfats, fat_size = 1, 1, 1
    fat_offset = reserved * bps
    data_offset = (reserved + nfats * fat_size) * bps
    img = bytearray(data_offset + 5 * cluster)
    struct.pack_into("<H", img, 11, bps)
    img[13] = spc
    struct.pack_into("<H", img, 14, reserved)
    img[16] = nfats
    struct.pack_into("<I", img, 36, fat_size)
    struct.pack_into("<I", img, 44, 2)
    img[54:62] = b"FAT32   "

    def fat_set(c, value):
        struct.pack_into("<I", img, fat_offset + c * 4, value)

    fat_set(0, 0x0FFFFFF8)
    fat_set(1, 0x0FFFFFFF)
    for c in range(2, 7):
        fat_set(c, 0x0FFFFFFF)

    def entry(name, attr, first=0, size=0):
        e = bytearray(32)
        e[0:8] = name.encode().ljust(8)[:8]
        e[8:11] = b"   "
        e[11] = attr
        struct.pack_into("<H", e, 20, (first >> 16) & 0xFFFF)
        struct.pack_into("<H", e, 26, first & 0xFFFF)
        struct.pack_into("<I", e, 28, size)
        return bytes(e)

    def lfn(seq, text):
        e = bytearray(32)
        e[0] = 0x40 | seq
        e[11] = 0x0F
        raw = text.encode("utf-16-le").ljust(26, b"\x00")[:26]
        e[1:11] = raw[:10]
        e[14:26] = raw[10:22]
        e[28:32] = raw[22:26]
        return bytes(e)

    def put(c, data):
        off = data_offset + (c - 2) * cluster
        img[off:off + len(data)] = data

    root = (entry("PIANOESP", 0x08) + entry(".", 0x10, 2) + entry("..", 0x10, 2)
            + entry("EFI", 0x10, 3) + b"\x00" * 32)
    put(2, root)
    put(3, entry("UniXNU", 0x10, 4) + b"\x00" * 32)
    put(4, entry("Payloads", 0x10, 5) + b"\x00" * 32)
    blob = b"ADT-BYTES-FOR-TEST"
    put(5, (lfn(1, "kernel.macho") + lfn(2, ".adt")
            + entry("UNIXNU~1", 0x01, 6, len(blob)) + b"\x00" * 32))
    put(6, blob)
    return bytes(img)


class K273TomlParity(unittest.TestCase):
    def setUp(self):
        self.config = tomllib.loads((REPO / "configs" / "k273-adt.toml").read_text())

    def test_text_fixups_are_the_golden_14_and_encode_to_465_bytes(self):
        fixups = self.config["adt"]["chosen"]["strings"]["text-fixups"]
        self.assertEqual(fixups, TEXT_FIXUPS)
        encoded = fixups_bytes(fixups)
        self.assertEqual(len(encoded), 465)
        self.assertEqual(encoded.count(b"\x00"), 14)

    def test_required_273_defaults_and_product_values(self):
        self.assertEqual(self.config["adt"]["root"]["string"]["model"], "Mac17,11")
        defaults = self.config["adt"]["defaults"]["u32"]
        self.assertEqual(defaults["no-effaceable-storage"], 1)
        self.assertEqual(defaults["fp-identity-scrambler-version"], 2)
        product_str = self.config["adt"]["product"]["string"]
        self.assertEqual(product_str["product-name"], "Xiaomi Pad 8 Pro")
        self.assertEqual(product_str["product-description"], "Xiaomi Pad 8 Pro")
        chosen_bytes = self.config["adt"]["chosen"]["bytes"]
        self.assertEqual(len(bytes.fromhex(chosen_bytes["unique-device-id"])), 16)
        product = self.config["adt"]["product"]["u32"]
        self.assertEqual(product["artwork-device-subtype"], 0x7c2)
        self.assertEqual(product["has-round-cornered-mac-display"], 1)
        self.assertEqual(product["partially-occluded-display"], 1)
        self.assertEqual(product["udid-version"], 2)


class RootVolumeUuidPriority(unittest.TestCase):
    def setUp(self):
        self.mod = load_module("make_piano_adt_uuid_test",
                               REPO / "tooling" / "adt" / "make-piano-adt.py")

    def test_flag_wins_then_machine_env_then_none(self):
        with tempfile.TemporaryDirectory() as tmp:
            env_file = Path(tmp) / "machine.env"
            env_file.write_text("PIANO_ROOT_VOLUME_UUID=84581E99-0000-0000-0000-000000000000\n")
            args = types.SimpleNamespace(machine_env=env_file,
                                         root_volume_uuid="11111111-2222-3333-4444-555555555555")
            self.assertEqual(self.mod.root_volume_uuid(args, environ={}),
                             "11111111-2222-3333-4444-555555555555")
            args = types.SimpleNamespace(machine_env=env_file, root_volume_uuid=None)
            self.assertEqual(self.mod.root_volume_uuid(args, environ={}),
                             "84581E99-0000-0000-0000-000000000000")
            args = types.SimpleNamespace(machine_env=None, root_volume_uuid=None)
            self.mod.DEVICE = Path(tmp) / "no-such-device-dir"
            self.assertIsNone(self.mod.root_volume_uuid(args, environ={}))

    def test_environ_tier_beats_file_and_invalid_value_is_silent(self):
        with tempfile.TemporaryDirectory() as tmp:
            env_file = Path(tmp) / "machine.env"
            env_file.write_text("PIANO_ROOT_VOLUME_UUID=84581E99-0000-0000-0000-000000000000\n")
            # The exported environment beats the machine-env file.
            args = types.SimpleNamespace(machine_env=env_file, root_volume_uuid=None)
            self.assertEqual(
                self.mod.root_volume_uuid(args, environ={
                    "PIANO_ROOT_VOLUME_UUID": "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"}),
                "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE")
            # An invalid value exits without echoing it (it may be private).
            args = types.SimpleNamespace(machine_env=None, root_volume_uuid=None)
            self.mod.DEVICE = Path(tmp) / "no-such-device-dir"
            with self.assertRaises(SystemExit) as ctx:
                self.mod.root_volume_uuid(args, environ={
                    "PIANO_ROOT_VOLUME_UUID": "SEKRIT-NOT-A-UUID"})
            self.assertNotIn("SEKRIT-NOT-A-UUID", str(ctx.exception))

    def test_read_machine_env_accepts_the_new_key(self):
        with tempfile.TemporaryDirectory() as tmp:
            env_file = Path(tmp) / "machine.env"
            env_file.write_text("# comment\nPIANO_ROOT_VOLUME_UUID=abc\nOTHER=1\n")
            values = self.mod.read_machine_env(env_file)
            self.assertEqual(values.get("PIANO_ROOT_VOLUME_UUID"), "abc")
            self.assertNotIn("OTHER", values)


class Gate6aRequiredProperties(unittest.TestCase):
    def test_complete_273_adt_passes(self):
        ok, detail = gates.gate6a_adt_boot_properties(synth_adt())
        self.assertTrue(ok, detail)
        self.assertIn("NVV3 bank CRC-verified", detail)

    def test_missing_text_fixups_fails(self):
        ok, detail = gates.gate6a_adt_boot_properties(synth_adt(fixups=None))
        self.assertFalse(ok)
        self.assertIn("text-fixups", detail)

    def test_missing_no_effaceable_storage_fails(self):
        ok, detail = gates.gate6a_adt_boot_properties(synth_adt(no_effaceable=False))
        self.assertFalse(ok)
        self.assertIn("no-effaceable-storage", detail)

    def test_missing_root_matching_or_boot_args_fails(self):
        ok, detail = gates.gate6a_adt_boot_properties(synth_adt(root_matching=False))
        self.assertFalse(ok)
        self.assertIn("root-matching", detail)
        ok, detail = gates.gate6a_adt_boot_properties(synth_adt(boot_args=False))
        self.assertFalse(ok)
        self.assertIn("piano-boot-args-ram", detail)

    def test_corrupt_nvram_bank_fails(self):
        adt = synth_adt(nvram=False, extra_chosen=[
            ("nvram-bank-size", struct.pack("<I", 65536)),
            ("nvram-proxy-data", b"3VVN" + bytes(65532)),
            ("nvram-raw", struct.pack("<I", 0))])
        # A 65536-byte "3VVN" header with an unparseable body must not pass.
        ok, detail = gates.gate6a_adt_boot_properties(adt)
        self.assertFalse(ok)
        self.assertIn("nvram-proxy-data", detail)

    def test_missing_nvram_raw_fails(self):
        props_bank = nvv3.build(mlb=SYNTHETIC_MLB, rom=SYNTHETIC_ROM)
        adt = synth_adt(nvram=False, extra_chosen=[
            ("nvram-bank-size", struct.pack("<I", len(props_bank))),
            ("nvram-proxy-data", props_bank)])
        ok, detail = gates.gate6a_adt_boot_properties(adt)
        self.assertFalse(ok)
        self.assertIn("nvram-raw", detail)

    def test_unpadded_or_missing_serial_number_fails(self):
        for bad_serial in (None, b"DVMPIANO001\x00", b"\x00" * 32, b"A" * 32,
                           b"DVMPIANO001\x00" + b"X" + b"\x00" * 19):
            ok, detail = gates.gate6a_adt_boot_properties(synth_adt(serial=bad_serial))
            self.assertFalse(ok, f"expected Gate 6A rejection for serial={bad_serial!r}")
            self.assertIn("/:serial-number", detail)

    def test_missing_or_zero_unique_device_id_fails(self):
        for bad_udid in (None, bytes(16), b"\x01" * 15, b"\x01" * 17):
            ok, detail = gates.gate6a_adt_boot_properties(synth_adt(udid=bad_udid))
            self.assertFalse(ok, f"expected Gate 6A rejection for udid len={None if bad_udid is None else len(bad_udid)}")
            self.assertIn("/chosen:unique-device-id", detail)

    def test_non_273_model_skips(self):
        ok, detail = gates.gate6a_adt_boot_properties(synth_adt(model=b"VirtualMac2,1"))
        self.assertTrue(ok)
        self.assertIn("not a 27.3 line", detail)


class Gate6bGoldenBaselineDiff(unittest.TestCase):
    ALLOW = set(gates.DEFAULT_ADT_DIFF_ALLOW)

    def test_allowlisted_identity_only_drift_passes(self):
        base = synth_adt(chip_id=b"\x01\x02\x03\x04\x05\x06\x07\x08")
        new = synth_adt(chip_id=b"\x01\x02\x03\x04\x05\x06\x07\x08",
                        extra_chosen=[("random-seed", bytes(16))])
        base_props = gates.adt_properties(base)
        new_props = gates.adt_properties(new)
        # Emulate the per-machine identity drift through the real diff entry point.
        new_adt = self._rewrite(new_props, {
            ("/", "serial-number"): b"NEW1234567\0",
            ("/", "mlb-serial-number"): b"NEWMLB12345678N\0"})
        base_adt = self._rewrite(base_props, {
            ("/", "serial-number"): b"OLD1234567\0",
            ("/", "mlb-serial-number"): b"OLDMLB12345678N\0"})
        ok, detail = gates.gate6b_baseline_diff(
            new_adt, {"a.txt"}, base_adt, {"a.txt"}, self.ALLOW)
        self.assertTrue(ok, detail)

    def _rewrite(self, props, updates):
        merged = dict(props)
        merged.update(updates)
        # Rebuild a flat single-node ADT carrying exactly these properties.
        node = ([("model", b"Mac17,11\0")] +
                [(k[1], v) for k, v in sorted(merged.items()) if k[0] == "/"])
        children = []
        for path in ("/chosen", "/defaults", "/product"):
            child_props = [("name", path.split("/", 1)[1].encode() + b"\0")]
            child_props += [(k[1], v) for k, v in sorted(merged.items()) if k[0] == path]
            children.append((child_props, []))
        return pack((node, children))

    def test_root_matching_drift_fails_redacted(self):
        base = synth_adt()
        new = synth_adt(extra_chosen=())
        base_props = gates.adt_properties(base)
        base_props[("/chosen", "root-matching")] = b"<dict>IOMedia UUID-7A8B9C</dict>"
        new_props = gates.adt_properties(new)
        new_props[("/chosen", "root-matching")] = b"<dict>IOMedia UUID-1A2B3C</dict>"
        ok, detail = gates.gate6b_baseline_diff(
            self._pack_flat(new_props), {"a"}, self._pack_flat(base_props), {"a"}, self.ALLOW)
        self.assertFalse(ok)
        self.assertIn("root-matching", detail)
        self.assertIn("<redacted", detail)
        self.assertNotIn("UUID-7A8B9C", detail)
        self.assertNotIn("UUID-1A2B3C", detail)

    def test_unique_chip_id_drift_fails_redacted(self):
        base_props = gates.adt_properties(synth_adt(chip_id=b"\x11" * 8))
        new_props = gates.adt_properties(synth_adt(chip_id=b"\x22" * 8))
        ok, detail = gates.gate6b_baseline_diff(
            self._pack_flat(new_props), {"a"}, self._pack_flat(base_props), {"a"}, self.ALLOW)
        self.assertFalse(ok)
        self.assertIn("unique-chip-id", detail)
        self.assertNotIn(b"\x11" * 8, detail.encode("utf-8", "replace"))

    def test_removed_and_added_properties_fail(self):
        base_props = gates.adt_properties(synth_adt())
        new_props = dict(base_props)
        del new_props[("/chosen", "text-fixups")]
        new_props[("/chosen", "mac-address-bluetooth0")] = bytes(6)
        ok, detail = gates.gate6b_baseline_diff(
            self._pack_flat(new_props), {"a"}, self._pack_flat(base_props), {"a"}, self.ALLOW)
        self.assertFalse(ok)
        self.assertIn("text-fixups: removed", detail)
        self.assertIn("mac-address-bluetooth0: added", detail)

    def test_fat32_file_list_drift_fails(self):
        adt = synth_adt()
        props = gates.adt_properties(adt)
        ok, detail = gates.gate6b_baseline_diff(
            self._pack_flat(props), {"a", "b"}, self._pack_flat(props), {"a"}, self.ALLOW)
        self.assertFalse(ok)
        self.assertIn("fat32 files added", detail)

    def test_bluetooth_and_unique_device_drift_redacted(self):
        base = gates.adt_properties(synth_adt())
        new = gates.adt_properties(synth_adt())
        base[("/chosen", "mac-address-bluetooth0")] = b"\xfa\xe5\xcf\x03\x95\xa1"
        base[("/chosen", "bt-address")] = b"\x0a\x0b\x0c\x0d\x0e\x0f"
        base[("/chosen", "unique-device-id")] = bytes(range(16))
        ok, detail = gates.gate6b_baseline_diff(
            self._pack_flat(new), {"a"}, self._pack_flat(base), {"a"}, self.ALLOW)
        self.assertFalse(ok)
        self.assertIn("<redacted 6B>", detail)
        self.assertIn("<redacted 16B>", detail)
        # Zero raw private bytes in the report: no repr escapes of the values.
        for fragment in ("\\xfa", "\\xe5", "\\x0a", "\\x00\\x01"):
            self.assertNotIn(fragment, detail)

    def test_redact_keyword_fallback(self):
        self.assertEqual(gates._redact("mac-address-bluetooth0", bytes(6)), "<redacted 6B>")
        self.assertEqual(gates._redact("bt-address", bytes(6)), "<redacted 6B>")
        self.assertEqual(gates._redact("unique-device-id", bytes(16)), "<redacted 16B>")
        self.assertEqual(gates._redact("board-serial-number", bytes(9)), "<redacted 9B>")
        self.assertEqual(gates._redact("some-future-uuid-prop", bytes(4)), "<redacted 4B>")
        self.assertEqual(gates._redact("nvram-proxy-blob", bytes(8)), "<redacted 8B>")
        # Public values still show; the explicit safe list never redacts.
        self.assertIn("MacBook Pro", gates._redact("product-name", b"MacBook Pro\x00"))
        self.assertIn("2", gates._redact("udid-version", struct.pack("<I", 2)))
        self.assertIn("1", gates._redact("#address-cells", struct.pack("<I", 1)))

    def test_allowlist_override(self):
        base_props = gates.adt_properties(synth_adt())
        new_props = dict(base_props)
        new_props[("/chosen", "root-matching")] = b"<dict>IOMedia changed</dict>"
        ok, _ = gates.gate6b_baseline_diff(
            self._pack_flat(new_props), {"a"}, self._pack_flat(base_props), {"a"},
            {"/chosen:root-matching"})
        self.assertTrue(ok)

    def _pack_flat(self, props):
        return self._rewrite(props, {})


class AdtWalker(unittest.TestCase):
    def test_nested_node_paths_and_name_exclusion(self):
        inner = ([("name", b"memory-map\0"), ("size", b"\x01\x00\x00\x00")], [])
        chosen = ([("name", b"chosen\0"), ("osenvironment", b"main\0")], [inner])
        adt = pack(([("model", b"Mac17,11\0")], [chosen]))
        props = gates.adt_properties(adt)
        self.assertEqual(props[("/", "model")], b"Mac17,11\0")
        self.assertEqual(props[("/chosen", "osenvironment")], b"main\0")
        self.assertEqual(props[("/chosen/memory-map", "size")], b"\x01\x00\x00\x00")
        self.assertNotIn(("/chosen", "name"), props)

    def test_trailing_bytes_rejected(self):
        with self.assertRaises(ValueError):
            gates.adt_properties(synth_adt() + b"\x00")


class Fat32AndAdtBounds(unittest.TestCase):
    def test_file_paths_skips_volume_label_and_uses_lfn(self):
        fat = gates.Fat32(build_synth_fat32())
        self.assertEqual(fat.file_paths(),
                         {"EFI/UniXNU/Payloads/kernel.macho.adt"})

    def test_truncated_bpb_rejected(self):
        with self.assertRaises(ValueError):
            gates.Fat32(b"\x00" * 100)

    def test_truncated_cluster_rejected(self):
        img = build_synth_fat32()
        fat = gates.Fat32(img[:1024])  # BPB + FAT only; data region absent
        with self.assertRaises(ValueError):
            fat.read_chain(2)

    def test_truncated_adt_rejected(self):
        with self.assertRaises(ValueError):
            gates.adt_properties(b"\x01\x00\x00\x00")


class PianoAdtInvariantsAndPatch0020(unittest.TestCase):
    def _build_device_tree_adt(self, root_uuid: str, owner_uuid: str = "00000000-0000-0000-0000-000000000000",
                               include_wifi: bool = True) -> bytes:
        chosen_props = [
            ("name", b"chosen\0"),
            ("owner-systemos-uuid", owner_uuid.encode("ascii") + b"\0"),
            ("root-matching", f"<dict><string>{root_uuid}</string></dict>\0".encode("ascii")),
        ]
        if include_wifi:
            chosen_props.append(("mac-address-wifi0", bytes.fromhex("020011223344")))
        root_props = [
            ("name", b"device-tree\0"),
            ("serial-number", b"SYNTHSERIAL01\0"),
            ("mlb-serial-number", b"SYNTHMLB012345678\0"),
        ]
        return pack((root_props, [(chosen_props, [])]))

    def test_adt_invariants_legacy_and_adr001_and_env_override(self):
        import os
        inv = load_module("check_piano_adt_invariants_test", TOOLS / "check-piano-adt-invariants.py")
        old_env = os.environ.get("PIANO_ROOT_UUID")
        try:
            os.environ.pop("PIANO_ROOT_UUID", None)
            with tempfile.TemporaryDirectory() as td:
                td_path = Path(td)
                legacy_p = td_path / "legacy.adt"
                legacy_p.write_bytes(self._build_device_tree_adt("54F9EA64-FF63-466F-B480-8406EF108E21"))
                self.assertEqual(inv.check_invariants(legacy_p), 0)

                # Packed boot image with ADR-001 macos-vg UUID at non-zero 4-byte aligned offset and missing wifi_mac.
                vg_adt = self._build_device_tree_adt("44862903-2EB4-4C18-9221-7F2DA976B285", include_wifi=False)
                packed_p = td_path / "boot-packed.img"
                packed_p.write_bytes(b"\xaa" * 512 + vg_adt + b"\x55" * 128)
                self.assertEqual(inv.check_invariants(packed_p), 0)

                # Unknown root UUID fails.
                bad_p = td_path / "bad.adt"
                bad_p.write_bytes(self._build_device_tree_adt("11111111-2222-3333-4444-555555555555"))
                self.assertEqual(inv.check_invariants(bad_p), 1)

                # Explicit PIANO_ROOT_UUID override enforces custom UUID and rejects default UUIDs.
                custom_uuid = "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE"
                os.environ["PIANO_ROOT_UUID"] = custom_uuid
                self.assertEqual(inv.check_invariants(legacy_p), 1)
                custom_p = td_path / "custom.adt"
                custom_p.write_bytes(self._build_device_tree_adt(custom_uuid))
                self.assertEqual(inv.check_invariants(custom_p), 0)
        finally:
            if old_env is None:
                os.environ.pop("PIANO_ROOT_UUID", None)
            else:
                os.environ["PIANO_ROOT_UUID"] = old_env

    def test_patch_0020_applies_and_trims_whitespace_with_maxcomlen(self):
        import shutil
        import subprocess
        patch_path = REPO / "k27" / "patches" / "k273" / "0020-k273-native-sandbox-grant-list-and-all.patch"
        self.assertTrue(patch_path.is_file())
        pre_fn = (
            "static bool\n"
            "native_sandbox_grant(IOService * service)\n"
            "{\n"
            "\tOSString * process = OSDynamicCast(OSString, service->getProperty(\"NativeSandboxGrantProcess\"));\n"
            "\tchar name[17] = {};\n"
            "\tif (!process) {\n"
            "\t\treturn false;\n"
            "\t}\n"
            "\tproc_selfname(name, sizeof(name));\n"
            "\treturn 0 == strncmp(name, process->getCStringNoCopy(), sizeof(name) - 1);\n"
            "}\n"
            "\n"
            "kern_return_t\n"
        )
        cxx = shutil.which("c++") or shutil.which("clang++")
        patch_bin = shutil.which("patch")
        self.assertIsNotNone(cxx)
        self.assertIsNotNone(patch_bin)
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            target = td_path / "iokit" / "Kernel" / "IOUserClient.cpp"
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(pre_fn)
            subprocess.run([patch_bin, "-p1", "--silent", "-i", str(patch_path)], cwd=td, check=True)
            patched_body = target.read_text()
            # Drop trailing `kern_return_t` stub line and compile with a standalone test harness.
            patched_fn = patched_body[:patched_body.rindex("kern_return_t")]
            harness = td_path / "test_0020.cpp"
            harness.write_text(
                "#include <cassert>\n"
                "#include <cstring>\n"
                "#include <string>\n"
                "static std::string gSelfName;\n"
                "extern \"C\" void proc_selfname(char *buf, int size) {\n"
                "  if (size <= 0) return;\n"
                "  std::strncpy(buf, gSelfName.c_str(), static_cast<size_t>(size - 1));\n"
                "  buf[size - 1] = '\\0';\n"
                "}\n"
                "struct OSObject { virtual ~OSObject() = default; };\n"
                "struct OSBoolean : OSObject { bool v; explicit OSBoolean(bool b) : v(b) {} };\n"
                "static OSBoolean gTrue(true), gFalse(false);\n"
                "static OSBoolean *const kOSBooleanTrue = &gTrue;\n"
                "struct OSString : OSObject {\n"
                "  std::string s;\n"
                "  explicit OSString(const char *c) : s(c ? c : \"\") {}\n"
                "  bool isEqualTo(const char *c) const { return s == (c ? c : \"\"); }\n"
                "  const char *getCStringNoCopy() const { return s.c_str(); }\n"
                "};\n"
                "struct IOService {\n"
                "  bool grantAll = false;\n"
                "  bool hasProc = false;\n"
                "  OSString proc{\"\"};\n"
                "  OSObject *getProperty(const char *k) {\n"
                "    if (std::strcmp(k, \"NativeSandboxGrantAll\") == 0) return grantAll ? &gTrue : &gFalse;\n"
                "    if (std::strcmp(k, \"NativeSandboxGrantProcess\") == 0 && hasProc) return &proc;\n"
                "    return nullptr;\n"
                "  }\n"
                "};\n"
                "#define OSDynamicCast(T, expr) dynamic_cast<T *>(expr)\n"
                + patched_fn +
                "int main() {\n"
                "  IOService svc;\n"
                "  gSelfName = \"WindowServer\";\n"
                "  assert(!native_sandbox_grant(&svc));\n"
                "  svc.grantAll = true;\n"
                "  assert(native_sandbox_grant(&svc));\n"
                "  svc.grantAll = false; svc.hasProc = true;\n"
                "  svc.proc.s = \"*\";\n"
                "  assert(native_sandbox_grant(&svc));\n"
                "  svc.proc.s = \"foo, * , bar\";\n"
                "  assert(native_sandbox_grant(&svc));\n"
                "  svc.proc.s = \" bluetoothd , \\tWindowServer\\t , PerfPowerServices \";\n"
                "  assert(native_sandbox_grant(&svc));\n"
                "  gSelfName = \"Window\";\n"
                "  assert(!native_sandbox_grant(&svc));\n"
                "  gSelfName = \"WindowServerX\";\n"
                "  assert(!native_sandbox_grant(&svc));\n"
                "  // MAXCOMLEN (16 chars): 17+ char token matches 16-char truncated proc_selfname.\n"
                "  gSelfName = \"PerfPowerService\";\n"
                "  assert(native_sandbox_grant(&svc));\n"
                "  svc.proc.s = \" , \\t , \";\n"
                "  assert(!native_sandbox_grant(&svc));\n"
                "  return 0;\n"
                "}\n"
            )
            exe = td_path / "test_0020_bin"
            subprocess.run([cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", str(harness), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
