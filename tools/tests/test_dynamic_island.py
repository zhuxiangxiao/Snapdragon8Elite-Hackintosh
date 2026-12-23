#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Synthetic-fixture unit tests for the dynamic-island toolchain
# (tooling/native/dynamic-island/), adapted from the sqlsec/
# Snapdragon-Hackintosh dynamic-island test approach (MIT). Pure Python:
# no Apple binary is needed or committed — a 2-slice fat fixture and a
# synthetic trustcache stand in for the real artifacts.
import hashlib
import json
import struct
import sys
import tempfile
import unittest
from pathlib import Path

_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(_ROOT / "tooling" / "native" / "dynamic-island"))
sys.path.insert(0, str(_ROOT / "tooling" / "k27"))

import dynamic_island as di          # noqa: E402
import trustcache_append as ta       # noqa: E402
import sign_macho_4k as sm4k         # noqa: E402

PINS_JSON = _ROOT / "tooling" / "native" / "dynamic-island" / "pins-26c5035r.json"

SLICE_BYTES = 64
FAT_HEADER = 64


def _thin_slice(subtype: int, body: bytes) -> bytes:
    assert len(body) == SLICE_BYTES - 16
    return struct.pack("<IIII", di.MH_MAGIC_64, di.FAT_CPU, subtype, 2) + body


def make_fat(subtypes=(2, 12), body_a=None, body_b=None):
    """Build a synthetic CAFEBABE two-slice fat with the given slice bodies."""
    body_a = body_a if body_a is not None else bytes(SLICE_BYTES - 16)
    body_b = body_b if body_b is not None else bytes(SLICE_BYTES - 16)
    slice_a = _thin_slice(subtypes[0], body_a)
    slice_b = _thin_slice(subtypes[1], body_b)
    off_a, off_b = FAT_HEADER, FAT_HEADER + SLICE_BYTES
    header = struct.pack(">II", di.FAT_MAGIC, 2)
    header += struct.pack(">5I", di.FAT_CPU, subtypes[0], off_a, SLICE_BYTES, 0x1000)
    header += struct.pack(">5I", di.FAT_CPU, subtypes[1], off_b, SLICE_BYTES, 0x1000)
    header += b"\0" * (FAT_HEADER - len(header))
    return header + slice_a + slice_b


def pin_entry(subtype: int, file_offset: int, method: str, orig: bytes,
              new: bytes, context: bytes, vaddr: int = 0x100000000):
    return {
        "slice_cpusubtype": subtype,
        "slice_offset": file_offset - (FAT_HEADER if subtype == 2 else FAT_HEADER + SLICE_BYTES),
        "method": method,
        "vaddr": vaddr,
        "file_offset": file_offset,
        "orig_word": orig.hex(),
        "new_word": new.hex(),
        "context_16b_hex": context.hex(),
    }


def write_table(methods: dict, pins: list) -> str:
    tmp = tempfile.NamedTemporaryFile("w", suffix=".json", delete=False)
    json.dump({"methods": methods, "pins": pins}, tmp)
    tmp.close()
    return tmp.name


def make_trustcache(segments, version: int = 2):
    """segments: list of lists of 20-byte CDHashes -> synthetic v2 trustcache."""
    count = len(segments)
    header_size = 4 + 4 * count
    bodies = []
    for idx, recs in enumerate(segments):
        uuid_bytes = bytes([(idx + 1) & 0xFF] * 16)
        hdr = struct.pack("<I16sI", version, uuid_bytes, len(recs))
        bodies.append(hdr + b"".join(ta.build_record(h) for h in recs))
    offsets, cursor = [], header_size
    for body in bodies:
        offsets.append(cursor)
        cursor += len(body)
    return struct.pack(f"<I{count}I", count, *offsets) + b"".join(bodies)


def segment_records(data: bytes, index: int):
    _count, _offsets, segments = ta.parse_table(data)
    start, end = segments[index]
    _ver, _uuid, records = ta.parse_module(data[start:end], index=index)
    return records


class TestSliceValidation(unittest.TestCase):
    def test_ok(self):
        fat = make_fat()
        slices = di.validate_package(fat, size=len(fat),
                                     sha256=hashlib.sha256(fat).hexdigest())
        self.assertEqual(set(slices), {2, 12})
        self.assertEqual(slices[2], (FAT_HEADER, FAT_HEADER + SLICE_BYTES))

    def test_size_mismatch(self):
        fat = make_fat()
        with self.assertRaises(di.PinError):
            di.validate_package(fat, size=len(fat) + 1, sha256=None)

    def test_sha_mismatch(self):
        fat = make_fat()
        with self.assertRaises(di.PinError):
            di.validate_package(fat, size=None, sha256="0" * 64)

    def test_bad_magic(self):
        fat = bytearray(make_fat())
        struct.pack_into(">I", fat, 0, 0xFEEDFACE)
        with self.assertRaises(di.PinError):
            di.validate_package(bytes(fat), size=len(fat), sha256=None)

    def test_wrong_subtypes(self):
        fat = make_fat(subtypes=(2, 3))
        with self.assertRaises(di.PinError):
            di.validate_package(fat, size=len(fat), sha256=None)


class TestApplyPins(unittest.TestCase):
    def setUp(self):
        # Method ranges: slice 2 -> file [80, 112), slice 12 -> file [144, 176).
        # Orig words: body offset 8 -> file 88 (slice 2); body offset 4 ->
        # file 148 (slice 12). The context window is the real 16 bytes around
        # the patch point (word included), so window uniqueness implies word
        # uniqueness — exactly the production invariant.
        filler_a = bytearray(SLICE_BYTES - 16)
        filler_a[8:12] = struct.pack("<I", 0xDEADBEEF)
        filler_b = bytearray(SLICE_BYTES - 16)
        filler_b[4:8] = struct.pack("<I", 0x12345678)
        self.fat = bytearray(make_fat(body_a=bytes(filler_a), body_b=bytes(filler_b)))
        self.slices = {2: (FAT_HEADER, FAT_HEADER + SLICE_BYTES),
                       12: (FAT_HEADER + SLICE_BYTES, FAT_HEADER + 2 * SLICE_BYTES)}
        self.methods = {"m": {"2": [80, 112], "12": [144, 176]}}
        self.ctx_a = bytes(self.fat[80:96])
        self.ctx_b = bytes(self.fat[144:160])

    def entry(self, subtype, offset, orig, new, ctx):
        return pin_entry(subtype, offset, "m", orig, new, ctx)

    def test_ok_dual_slice_and_size_unchanged(self):
        pins = [
            self.entry(2, 88, struct.pack("<I", 0xDEADBEEF), struct.pack("<I", 1), self.ctx_a),
            self.entry(12, 148, struct.pack("<I", 0x12345678), struct.pack("<I", 2), self.ctx_b),
        ]
        size_before = len(self.fat)
        patched = di.apply_pins(self.fat, self.slices, pins, self.methods)
        self.assertEqual(patched, {2, 12})
        self.assertEqual(len(self.fat), size_before)   # dual-slice size unchanged
        self.assertEqual(struct.unpack_from("<I", self.fat, 88)[0], 1)
        self.assertEqual(struct.unpack_from("<I", self.fat, 148)[0], 2)

    def test_orig_word_miss_fail_closed(self):
        pins = [self.entry(2, 88, struct.pack("<I", 0x00000000), struct.pack("<I", 1), self.ctx_a),
                self.entry(12, 148, struct.pack("<I", 0x12345678), struct.pack("<I", 2), self.ctx_b)]
        with self.assertRaises(di.PinError):
            di.apply_pins(self.fat, self.slices, pins, self.methods)

    def test_context_missing_rejected(self):
        pins = [self.entry(2, 88, struct.pack("<I", 0xDEADBEEF), struct.pack("<I", 1), b"E" * 16),
                self.entry(12, 148, struct.pack("<I", 0x12345678), struct.pack("<I", 2), self.ctx_b)]
        with self.assertRaises(di.PinError):
            di.apply_pins(self.fat, self.slices, pins, self.methods)

    def test_context_count_gt_one_rejected(self):
        # Rebuild slice 2 with the same 16B window twice inside a wider method
        # range -> count == 2 -> refuse (the word itself stays intact at 88).
        body = bytearray(SLICE_BYTES - 16)
        body[8:12] = struct.pack("<I", 0xDEADBEEF)
        body[16:32] = b"Z" * 16
        body[32:48] = b"Z" * 16
        fat = bytearray(make_fat(body_a=bytes(body)))
        slices = {2: (64, 128), 12: (128, 192)}
        methods = {"m": {"2": [80, 128], "12": [144, 176]}}
        pins = [pin_entry(2, 88, "m", struct.pack("<I", 0xDEADBEEF),
                          struct.pack("<I", 1), b"Z" * 16)]
        with self.assertRaises(di.PinError) as ctx:
            di.apply_pins(fat, slices, pins, methods)
        self.assertIn("not unique", str(ctx.exception))

    def test_dual_coverage_required(self):
        pins = [self.entry(2, 88, struct.pack("<I", 0xDEADBEEF), struct.pack("<I", 1), self.ctx_a)]
        with self.assertRaises(di.PinError):
            di.apply_pins(self.fat, self.slices, pins, self.methods)

    def test_pin_outside_method_range_rejected(self):
        pins = [self.entry(2, 112, struct.pack("<I", 0), struct.pack("<I", 1), self.ctx_a),
                self.entry(12, 148, struct.pack("<I", 0x12345678), struct.pack("<I", 2), self.ctx_b)]
        with self.assertRaises(di.PinError):
            di.apply_pins(self.fat, self.slices, pins, self.methods)


class TestStageAndSign(unittest.TestCase):
    def test_end_to_end_injected_signer(self):
        filler_a = bytearray(SLICE_BYTES - 16)
        filler_a[8:12] = struct.pack("<I", 0xDEADBEEF)
        filler_b = bytearray(SLICE_BYTES - 16)
        filler_b[4:8] = struct.pack("<I", 0x12345678)
        fat = make_fat(body_a=bytes(filler_a), body_b=bytes(filler_b))
        data = hashlib.sha256(fat).hexdigest()
        methods = {"m": {"2": [80, 112], "12": [144, 176]}}
        pins = [
            pin_entry(2, 88, "m", struct.pack("<I", 0xDEADBEEF), struct.pack("<I", 1), fat[80:96]),
            pin_entry(12, 148, "m", struct.pack("<I", 0x12345678), struct.pack("<I", 2), fat[144:160]),
        ]
        table = write_table(methods, pins)
        calls = []

        def fake_signer(thin, orig):
            calls.append((len(thin), len(orig)))
            return "a" * 40

        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "MenuBarAgent"
            binary.write_bytes(fat)
            patched, cdhashes = di.stage_and_sign(
                binary, pins_path=table, signer=fake_signer,
                package_size=len(fat), package_sha256=data)
        self.assertEqual(len(patched), len(fat))          # size unchanged
        self.assertEqual(set(cdhashes), {2, 12})          # both slices signed
        self.assertEqual(len(calls), 2)
        Path(table).unlink()


class TestTrustModuleBytes(unittest.TestCase):
    def test_byte_order_and_layout(self):
        h1, h2 = bytes(range(20)), bytes(range(100, 120))
        module = di.trust_module_bytes([h2.hex(), h1.hex()])
        magic, uuid_bytes, count = struct.unpack_from("<I16sI", module, 0)
        self.assertEqual(magic, 2)
        self.assertEqual(len(uuid_bytes), 16)
        self.assertEqual(count, 2)
        self.assertEqual(len(module), 24 + 2 * ta.RECORD_SIZE)
        rec1, rec2 = module[24:24 + ta.RECORD_SIZE], module[24 + ta.RECORD_SIZE:]
        # ascending CDHash order (h1 < h2) and type byte 2 at offset 20
        self.assertEqual(rec1[:20], h1)
        self.assertEqual(rec2[:20], h2)
        self.assertEqual(rec1[20], 2)
        self.assertEqual(rec1[21:], b"\0" * 3)

    def test_rejects_wrong_hash_count(self):
        with self.assertRaises(di.PinError):
            di.trust_module_bytes([bytes(20)])


class TestTrustcacheAppend(unittest.TestCase):
    def test_unsorted_to_ascending(self):
        hi, mid, lo = bytes([9] * 20), bytes([5] * 20), bytes([1] * 20)
        data = make_trustcache([[hi, lo, mid]])
        new1, new2 = bytes([7] * 20), bytes([3] * 20)
        patched = ta.append_records(data, [new1.hex(), new2.hex()], segment=0)
        records = segment_records(patched, 0)
        digests = [r[:20] for r in records]
        self.assertEqual(digests, sorted(digests))        # ascending rewrite
        self.assertEqual(digests, sorted([lo, mid, hi, new1, new2]))

    def test_idempotent_dedup(self):
        rec = bytes([4] * 20)
        data = make_trustcache([[rec]])
        patched = ta.append_records(data, [rec.hex()], segment=0)
        records = segment_records(patched, 0)
        self.assertEqual(len(records), 1)                # duplicate absorbed
        self.assertEqual(records[0][:20], rec)

    def test_full_table_rewrite_multisegment(self):
        s0 = [bytes([2] * 20), bytes([1] * 20)]
        s1 = [bytes([8] * 20)]
        data = make_trustcache([s0, s1])
        before0 = segment_records(data, 0)
        new = bytes([6] * 20)
        patched = ta.append_records(data, [new.hex()], segment=1)
        count, offsets, segments = ta.parse_table(patched)
        self.assertEqual(count, 2)
        self.assertEqual(offsets[0], 4 + 4 * count)     # rewritten table, contiguous
        self.assertEqual(segment_records(patched, 0), before0)   # other segment untouched
        digests = [r[:20] for r in segment_records(patched, 1)]
        self.assertEqual(digests, sorted([new, bytes([8] * 20)]))

    def test_self_check_parity_and_floor(self):
        keep = bytes([1] * 20)
        data = make_trustcache([[keep]])
        new = bytes([2] * 20)
        patched = ta.append_records(data, [new.hex()], segment=0)
        entries = ta.self_check(patched, expected_present=[keep.hex(), new.hex()], min_entries=2)
        self.assertEqual(entries, 2)
        with self.assertRaises(ta.TrustError):
            ta.self_check(patched, expected_present=[bytes([3] * 20).hex()], min_entries=1)
        with self.assertRaises(ta.TrustError):
            ta.self_check(patched, min_entries=100)

    def test_bad_stride_rejected(self):
        data = make_trustcache([[bytes([1] * 20)]])
        start, end = ta.parse_table(data)[2][0]
        broken = data[:end - 1] + data[end:]           # break the 24B stride
        with self.assertRaises(ta.TrustError):
            ta.append_records(broken, [bytes([2] * 20).hex()], segment=0)

    def test_header_preserved_and_num_entries_updated_even_for_zero_cdhash(self):
        # A CDHash starting with 0x00 (< version 2 header 0x02000000) must never
        # displace the 24-byte module header, and num_entries must track count.
        orig = bytes([0xBC] * 20)
        low = bytes([0x00] * 20)
        data = make_trustcache([[orig]])
        patched = ta.append_records(data, [low.hex()], segment=0)
        start, end = ta.parse_table(patched)[2][0]
        body = patched[start:end]
        ver, uuid_bytes, nent = struct.unpack_from("<I16sI", body, 0)
        self.assertEqual(ver, 2)
        self.assertEqual(uuid_bytes, bytes([1] * 16))
        self.assertEqual(nent, 2)
        self.assertEqual(len(body), 24 + 2 * 24)
        self.assertEqual([r[:20] for r in segment_records(patched, 0)], [low, orig])
        self.assertEqual(
            ta.self_check(patched, expected_present=[low.hex(), orig.hex()], min_entries=2),
            2,
        )

    def test_header_num_entries_mismatch_rejected(self):
        data = make_trustcache([[bytes([1] * 20)]])
        start, end = ta.parse_table(data)[2][0]
        # Corrupt num_entries in the 24-byte module header (claim 2 when only 1 exists)
        bad = bytearray(data)
        struct.pack_into("<I", bad, start + 20, 2)
        with self.assertRaises(ta.TrustError):
            ta.self_check(bytes(bad), min_entries=1)
        with self.assertRaises(ta.TrustError):
            ta.append_records(bytes(bad), [bytes([2] * 20).hex()], segment=0)


class TestSubtypeMasking(unittest.TestCase):
    def test_high_bit_subtypes_pass_validation(self):
        # Real fat binaries carry the ABI bit: 0x80000002 arm64e, 0x8000000c
        # arm64e.x1. The Mach-O slice header keeps the raw subtype; the slice
        # map is indexed by the masked value.
        fat = make_fat(subtypes=(0x80000002, 0x8000000C))
        slices = di.validate_package(fat, size=len(fat), sha256=None)
        self.assertEqual(set(slices), {2, 12})
        self.assertEqual(slices[2], (FAT_HEADER, FAT_HEADER + SLICE_BYTES))

    def test_wrong_high_bit_subtype_still_rejected(self):
        fat = make_fat(subtypes=(0x80000002, 0x80000003))   # 3 is not arm64e.x1
        with self.assertRaises(di.PinError):
            di.validate_package(fat, size=len(fat), sha256=None)


class TestReassembleSignedFat(unittest.TestCase):
    def test_signer_growth_reassembled_with_raw_subtypes(self):
        body_a = bytearray(SLICE_BYTES - 16)
        body_a[8:12] = struct.pack("<I", 0xDEADBEEF)
        body_b = bytearray(SLICE_BYTES - 16)
        body_b[4:8] = struct.pack("<I", 0x12345678)
        fat = make_fat(subtypes=(0x80000002, 0x8000000C),
                       body_a=bytes(body_a), body_b=bytes(body_b))
        data = hashlib.sha256(fat).hexdigest()
        methods = {"m": {"2": [80, 112], "12": [144, 176]}}
        # contexts read back from the fixture itself (window includes the word)
        ctx_a = fat[80:96]
        ctx_b = fat[144:160]
        pins = [
            pin_entry(2, 88, "m", struct.pack("<I", 0xDEADBEEF), struct.pack("<I", 1), ctx_a),
            pin_entry(12, 148, "m", struct.pack("<I", 0x12345678), struct.pack("<I", 2), ctx_b),
        ]
        table = write_table(methods, pins)

        def growing_signer(thin_path, orig_path):
            thin_path.write_bytes(thin_path.read_bytes() + b"\0" * 64)
            return "c" * 40

        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            binary = out / "MenuBarAgent"
            binary.write_bytes(fat)
            patched, cdhashes = di.stage_and_sign(
                binary, pins_path=table, output_dir=out, signer=growing_signer,
                package_size=len(fat), package_sha256=data)
            signed0 = (out / "MenuBarAgent.arm64e.macho").read_bytes()
            signed1 = (out / "MenuBarAgent.arm64e.x1.macho").read_bytes()

        # reassembled fat parses as CAFEBABE with the raw high-bit subtypes
        magic, nfat = struct.unpack_from(">II", patched, 0)
        self.assertEqual((magic, nfat), (di.FAT_MAGIC, 2))
        cpu0, sub0, off0, size0, align0 = struct.unpack_from(">5I", patched, 8)
        cpu1, sub1, off1, size1, align1 = struct.unpack_from(">5I", patched, 28)
        self.assertEqual((cpu0, sub0), (di.FAT_CPU, 0x80000002))
        self.assertEqual((cpu1, sub1), (di.FAT_CPU, 0x8000000C))
        self.assertEqual((align0, align1), (14, 14))     # 0x1000 clamped to 16 KiB
        self.assertEqual(off0, 0x4000)                   # max(align_bytes, 0x4000)
        self.assertEqual(off1, (off0 + len(signed0) + (1 << 14) - 1) // (1 << 14) * (1 << 14))
        # slice bytes equal the signer-grown thin slices, verbatim
        self.assertEqual(size0, len(signed0))
        self.assertEqual(patched[off0:off0 + size0], signed0)
        self.assertEqual(size1, len(signed1))
        self.assertEqual(patched[off1:off1 + size1], signed1)
        self.assertEqual(set(cdhashes), {2, 12})
        Path(table).unlink()


def _synthetic_macho_with_slots(slot1: bytes, slot3: bytes) -> bytes:
    """Minimal 64-bit Mach-O whose LC_CODE_SIGNATURE CodeDirectory carries
    non-zero slot -1 / slot -3 (SHA-256, n_spec=3). Pure synthesis: no Apple
    binary involved."""
    ident = b"com.test.fixture\0"
    n_spec = 3
    hash_off = sm4k.CD_HDR_SIZE + len(ident) + n_spec * 32
    n_code = 1
    cd_len = hash_off + n_code * 32
    cd = struct.pack(">9I4B4I4Q",
                     sm4k.CSMAGIC_CODEDIRECTORY, cd_len, 0x20400, 0,
                     hash_off, sm4k.CD_HDR_SIZE, n_spec, n_code, 0,
                     32, 2, 0, 12,
                     0, 0, 0, 0,
                     0, 0x1000, 0x1000, 0x2)
    cd += ident + slot3 + bytes(32) + slot1 + bytes(32)
    assert len(cd) == cd_len
    sb_len = 12 + 8 + len(cd)
    sb = (struct.pack(">3I", sm4k.CSMAGIC_EMBEDDED_SIGNATURE, sb_len, 1)
          + struct.pack(">2I", sm4k.CSSLOT_CODEDIRECTORY, 12 + 8) + cd)

    def segment(name: bytes, vmaddr: int, fileoff: int) -> bytes:
        return (struct.pack("<2I", sm4k.LC_SEGMENT_64, 72) + name.ljust(16, b"\0")
                + struct.pack("<4Q4I", vmaddr, 0x1000, fileoff, 0x1000, 7, 5, 0, 0))

    sizeofcmds = 72 + 72 + 16
    header = struct.pack("<8I", sm4k.MH_MAGIC_64, di.FAT_CPU, 2, 2, 3, sizeofcmds, 0, 0)
    body = (header + segment(b"__TEXT", 0x100000000, 0x1000)
            + segment(b"__LINKEDIT", 0x100001000, 0x2000)
            + struct.pack("<2I", sm4k.LC_CODE_SIGNATURE, 16) + struct.pack("<2I", 0x3000, sb_len))
    assert len(body) <= 0x3000
    return body + b"\0" * (0x3000 - len(body)) + sb


class TestPreserveFromSlots(unittest.TestCase):
    def test_extract_and_sign_preserve_slot1_and_slot3(self):
        slot1 = hashlib.sha256(b"info-plist-fixture").digest()
        slot3 = hashlib.sha256(b"code-resources-fixture").digest()
        raw = _synthetic_macho_with_slots(slot1, slot3)

        meta = sm4k.extract_signature_metadata(raw)
        self.assertEqual(meta["info_plist_hash"], slot1)
        self.assertEqual(meta["code_res_hash"], slot3)
        self.assertEqual(meta["identifier"], "com.test.fixture")

        signed, cdhash = sm4k.sign_macho_4k(raw, preserve_from=raw)
        verified = sm4k.verify_macho_4k(signed)
        self.assertEqual(verified["cdhash"], cdhash)

        info = sm4k.parse_macho(signed)
        _sb_len, blobs = sm4k._parse_superblob(signed, info["cs"]["dataoff"], info["cs"]["datasize"])
        cd = blobs[sm4k.CSSLOT_CODEDIRECTORY]
        (_magic, _len, _ver, _flags, hash_off, _ident_off, n_spec,
         _n_code, _cl32) = struct.unpack_from(">9I", cd, 0)
        self.assertEqual(n_spec, 3)                      # slot -3 kept -> n_spec 3
        self.assertEqual(cd[hash_off - 32:hash_off], slot1)
        self.assertEqual(cd[hash_off - 96:hash_off - 64], slot3)

    def test_zero_slots_fall_back_to_zeros(self):
        raw = _synthetic_macho_with_slots(bytes(32), bytes(32))
        meta = sm4k.extract_signature_metadata(raw)
        self.assertIsNone(meta["info_plist_hash"])
        self.assertIsNone(meta["code_res_hash"])


class TestRepoPinTable(unittest.TestCase):
    def test_loads_ten_pins_covering_both_slices(self):
        pins, methods = di.load_pin_table(str(PINS_JSON))
        self.assertEqual(len(pins), 10)
        self.assertEqual({p["slice_cpusubtype"] for p in pins}, {2, 12})
        self.assertIn("CenterHUDSensorCoveringViewComponent", methods)
        self.assertIn("CenterHUDPrimaryInertZoneModelComponent", methods)
        for entry in pins:
            self.assertEqual(len(entry["orig_word"]), 8)
            self.assertEqual(len(entry["new_word"]), 8)
            self.assertEqual(len(entry["context_16b_hex"]), 32)


if __name__ == "__main__":
    unittest.main()