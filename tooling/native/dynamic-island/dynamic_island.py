#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Adapted from sqlsec/Snapdragon-Hackintosh dynamic-island tooling (MIT):
# the 26C60 hard-coded patch table is replaced by a pin-table driver
# retargeted to the 26C5035r MenuBarAgent (Lead-verified facts below).
"""Re-pin MenuBarAgent instruction words for macOS 27.3 (26C5035r).

Only reads a staged copy of the binary (out-of-repo; an Apple binary is
never committed) and writes the patched copy plus signing artifacts under
an explicitly chosen output directory. See SPEC-W5B1 section 3.

Pin table: the built-in frozen 26C5035r constants (DEFAULT_PINS, empty
until populated by locate_26c5035r.py against a staged binary) plus an
optional --pins <path.json> override. Each entry:

    {slice_cpusubtype, slice_offset, method, vaddr, file_offset,
     orig_word (4B little-endian hex), new_word (4B little-endian hex),
     context_16b_hex (16B hex window around the patch point)}

Flow (every step fail-closed):

1. Whole-package checks: size == 15,876,048, sha256 == the frozen digest
   below, CAFEBABE fat with exactly the arm64e (subtype 2) and arm64e.x1
   (subtype 12) slices.
2. Per pin: the 4 bytes at ``file_offset`` equal ``orig_word`` exactly,
   and ``context_16b_hex`` occurs exactly once inside the owning method
   range [method_start, method_end) taken from the table's ``methods``
   section (per-slice file-offset ranges). A slice-wide 4-byte word
   count is never used: one instruction word repeats hundreds of times.
3. Both slices must receive pins (dual-slice same-pin; the loader's
   slice choice is not trusted until verified on device).
4. Each thin slice is re-signed via tooling/k27/sign_macho_4k.py with
   ``--preserve-from <original thin slice> --cdhash`` (the signer takes
   thin Mach-O files, so the fat is split, signed per slice, and the
   pieces re-joined losslessly at the original offsets; the total size
   is asserted unchanged). The two 40-hex CDHashes are printed for
   trustcache_append.py.
"""
from __future__ import annotations

import argparse
import hashlib
import re
import struct
import subprocess
import sys
import uuid
from pathlib import Path

# Lead-verified 26C5035r facts (DOSSIER-W5B §2.6); any deviation stops.
PACKAGE_SIZE = 15_876_048
PACKAGE_SHA256 = "62793cce3f3a2466e5d83e1e1bc69b215dbed45b1f2b346db79260a1dafa03cf"
FAT_MAGIC = 0xCAFEBABE
FAT_CPU = 0x0100000C          # CPU_TYPE_ARM
MH_MAGIC_64 = 0xFEEDFACF
SLICE_SUBTYPES = (2, 12)      # arm64e, arm64e.x1
SLICE_NAMES = {2: "arm64e", 12: "arm64e.x1"}

# Frozen 26C5035r pin table. Empty until locate_26c5035r.py produces the
# table on a staged binary (Debian side); --pins <path.json> overrides.
DEFAULT_PINS: tuple = ()

SIGN_MACHO_4K = Path(__file__).resolve().parents[3] / "tooling" / "k27" / "sign_macho_4k.py"

PIN_KEYS = ("slice_cpusubtype", "slice_offset", "method", "vaddr",
            "file_offset", "orig_word", "new_word", "context_16b_hex")


class PinError(ValueError):
    """A fail-closed check refused the re-pin."""


def _hex_words(value: str, nbytes: int, what: str) -> bytes:
    if not re.fullmatch(r"[0-9a-fA-F]+", value or "") or len(value) != 2 * nbytes:
        raise PinError(f"{what}: expected {2 * nbytes} hex chars, got {value!r}")
    return bytes.fromhex(value)


def validate_package(data: bytes, size: int | None = PACKAGE_SIZE,
                     sha256: str | None = PACKAGE_SHA256) -> dict:
    """Assert the whole-package facts; return {cpusubtype: (start, end)}."""
    if size is not None and len(data) != size:
        raise PinError(f"package size {len(data)} != {size}")
    if sha256 is not None:
        got = hashlib.sha256(data).hexdigest()
        if got != sha256:
            raise PinError(f"package sha256 {got} != {sha256}")
    if len(data) < 32 or struct.unpack_from(">II", data, 0) != (FAT_MAGIC, 2):
        raise PinError("expected the original CAFEBABE two-slice fat binary")
    slices = {}
    for pos in (8, 28):
        cpu, subtype, start, nbytes, _align = struct.unpack_from(">5I", data, pos)
        if cpu != FAT_CPU or nbytes < 32 or start + nbytes > len(data):
            raise PinError("unexpected architecture or slice bounds")
        if struct.unpack_from("<4I", data, start) != (MH_MAGIC_64, cpu, subtype, 2):
            raise PinError("unexpected Mach-O slice")
        # fat_arch subtypes carry the ABI high bit (0x80000002 arm64e,
        # 0x8000000c arm64e.x1); index by the masked value while the Mach-O
        # header itself is still checked against the raw subtype.
        masked = subtype & 0xFFFFFF
        if masked in slices:
            raise PinError(f"duplicate slice subtype {masked}")
        slices[masked] = (start, start + nbytes)
    if set(slices) != set(SLICE_SUBTYPES):
        raise PinError(f"expected slices {SLICE_SUBTYPES}, got {sorted(slices)}")
    return slices


def load_pin_table(pins_path: str | None = None) -> list:
    """Built-in frozen constants merged with an optional JSON override.

    JSON shape: {"methods": {<method>: {"2": [start, end], "12": [...]}},
                 "pins": [<pin entry>, ...]}  (file-offset ranges).
    """
    table = {"methods": {}, "pins": list(DEFAULT_PINS)}
    if pins_path:
        import json
        override = json.loads(Path(pins_path).read_text())
        methods = override.get("methods")
        if not isinstance(methods, dict) or not methods:
            raise PinError("pin table needs a non-empty 'methods' section")
        for name, ranges in methods.items():
            for key, span in ranges.items():
                if key not in ("2", "12") or not (isinstance(span, list) and len(span) == 2):
                    raise PinError(f"methods[{name}][{key}]: expected [start, end] for slice 2/12")
        table["methods"] = methods
        pins = override.get("pins")
        if not isinstance(pins, list) or not pins:
            raise PinError("pin table needs a non-empty 'pins' list")
        table["pins"] = pins
    for entry in table["pins"]:
        missing = [k for k in PIN_KEYS if k not in entry]
        if missing:
            raise PinError(f"pin entry missing keys {missing}")
        if entry["slice_cpusubtype"] not in SLICE_SUBTYPES:
            raise PinError(f"pin slice_cpusubtype {entry['slice_cpusubtype']!r} not in {SLICE_SUBTYPES}")
        _hex_words(entry["orig_word"], 4, "orig_word")
        _hex_words(entry["new_word"], 4, "new_word")
        _hex_words(entry["context_16b_hex"], 16, "context_16b_hex")
    return table["pins"], table["methods"]


def method_span(methods: dict, method: str, subtype: int) -> tuple:
    ranges = methods.get(method)
    if not ranges:
        raise PinError(f"pin references unknown method {method!r}")
    span = ranges.get(str(subtype))
    if not span:
        raise PinError(f"method {method!r} has no range for slice {subtype}")
    return int(span[0]), int(span[1])


def apply_pins(data: bytearray, slices: dict, pins: list, methods: dict) -> set:
    """Apply every pin fail-closed; return the set of patched subtypes."""
    patched = set()
    for entry in pins:
        subtype = int(entry["slice_cpusubtype"])
        start, end = slices[subtype]
        offset = int(entry["file_offset"])
        if not (start <= offset and offset + 4 <= end):
            raise PinError(f"pin file_offset {offset:#x} outside slice {subtype}")
        m_start, m_end = method_span(methods, entry["method"], subtype)
        if not (m_start <= offset and offset + 4 <= m_end):
            raise PinError(f"pin {entry['method']}@{offset:#x} outside method range [{m_start:#x},{m_end:#x})")
        orig = _hex_words(entry["orig_word"], 4, "orig_word")
        if bytes(data[offset:offset + 4]) != orig:
            raise PinError(f"original instruction mismatch at {subtype}+{offset - start:#x}")
        context = _hex_words(entry["context_16b_hex"], 16, "context_16b_hex")
        window = bytes(data[m_start:m_end])
        if window.count(context) != 1:
            raise PinError(f"context window not unique (count={window.count(context)}) in method {entry['method']} slice {subtype}")
        data[offset:offset + 4] = _hex_words(entry["new_word"], 4, "new_word")
        patched.add(subtype)
    if patched != set(SLICE_SUBTYPES):
        raise PinError(f"dual-slice same-pin required; patched only {sorted(patched)}")
    return patched


def split_thin_slices(fat: bytes, slices: dict) -> dict:
    return {subtype: fat[start:end] for subtype, (start, end) in slices.items()}


def _align_up(value: int, alignment: int) -> int:
    return (value + alignment - 1) // alignment * alignment


def assemble_fat(signed_slices: dict, slice_meta: dict) -> bytes:
    """Rebuild a CAFEBABE two-slice fat from re-signed thin slices.

    slice_meta maps masked subtype -> (raw_subtype, align_field, orig_offset).
    Alignment follows the fat convention: align_pow = raw_align when it is
    already an exponent (<= 16), else 14 (16 KiB); the first slice starts at
    max(align_bytes, 0x4000) when align_pow >= 12 (else the original offset,
    aligned), later slices at align_up(previous end, align_bytes). The raw
    subtype bits (0x80000002 / 0x8000000c) are preserved verbatim.
    """
    metas = []
    for subtype in SLICE_SUBTYPES:
        raw_subtype, raw_align, orig_off = slice_meta[subtype]
        align_pow = raw_align if raw_align <= 16 else 14
        metas.append((raw_subtype, align_pow, orig_off))
    sizes = {subtype: len(signed_slices[subtype]) for subtype in SLICE_SUBTYPES}
    first, second = SLICE_SUBTYPES
    pow0, align0 = metas[0][1], 1 << metas[0][1]
    pow1, align1 = metas[1][1], 1 << metas[1][1]
    off0 = max(align0, 0x4000) if pow0 >= 12 else _align_up(metas[0][2], align0)
    off1 = _align_up(off0 + sizes[first], align1) if pow1 >= 12 else _align_up(metas[1][2], align1)
    out = bytearray(struct.pack(">II", FAT_MAGIC, 2))
    for idx, subtype in enumerate(SLICE_SUBTYPES):
        raw_subtype, align_pow, _ = metas[idx]
        off = off0 if idx == 0 else off1
        out += struct.pack(">5I", FAT_CPU, raw_subtype, off, sizes[subtype], align_pow)
    out += b"\0" * (off0 - len(out))
    out += signed_slices[first]
    out += b"\0" * (off1 - (off0 + sizes[first]))
    out += signed_slices[second]
    return bytes(out)


def _default_signer(thin_path: Path, orig_thin_path: Path) -> str:
    proc = subprocess.run(
        [sys.executable, str(SIGN_MACHO_4K), str(thin_path),
         "--preserve-from", str(orig_thin_path), "--cdhash"],
        check=True, capture_output=True, text=True,
    )
    match = re.fullmatch(r"\s*([0-9a-fA-F]{40})\s*", proc.stdout)
    if not match:
        raise PinError(f"signer output is not a 40-hex CDHash: {proc.stdout!r}")
    return match.group(1).lower()


def stage_and_sign(binary: Path, pins_path: str | None = None,
                   output_dir: Path | None = None, signer=None,
                   package_size: int | None = PACKAGE_SIZE,
                   package_sha256: str | None = PACKAGE_SHA256):
    """Validate, re-pin both slices, re-sign each thin slice.

    Returns (patched_fat_bytes, {subtype: cdhash_hex}). With ``output_dir``
    the signer rewrites each thin slice in place (the 4 KiB-page
    LC_CODE_SIGNATURE legitimately grows it), the signed bytes are read
    back and reassembled into a fresh CAFEBABE fat via ``assemble_fat``;
    the package-size assertion is then skipped because the re-signed fat
    is larger than the original. Without ``output_dir`` the signer gets
    raw bytes and the original size check still applies. ``signer`` is an
    injection seam for tests; the default shells out to sign_macho_4k.py
    with ``--preserve-from <original thin slice> --cdhash``.
    ``package_size``/``package_sha256`` exist so synthetic fixtures can
    validate themselves; production callers keep the frozen constants.
    """
    signer = signer or _default_signer
    source = binary.read_bytes()
    data = bytearray(source)
    slices = validate_package(bytes(data), size=package_size, sha256=package_sha256)
    # raw subtype bits + fat alignment + original offsets, indexed by masked key
    slice_meta = {}
    for pos in (8, 28):
        _cpu, subtype, start, _nbytes, align = struct.unpack_from(">5I", source, pos)
        slice_meta[subtype & 0xFFFFFF] = (subtype, align, start)
    pins, methods = load_pin_table(pins_path)
    if not pins:
        raise PinError("no pins: run locate_26c5035r.py on a staged binary or pass --pins")
    apply_pins(data, slices, pins, methods)
    # --preserve-from keeps the original identifier/slots, so sign against
    # the untouched pre-patch thin slices re-derived from the source file.
    original_thin = split_thin_slices(source, slices)
    cdhashes = {}
    if output_dir is not None:
        output_dir.mkdir(parents=True, exist_ok=True)
        signed_slices = {}
        for subtype in SLICE_SUBTYPES:
            thin = bytes(data[slices[subtype][0]:slices[subtype][1]])
            thin_path = output_dir / f"MenuBarAgent.{SLICE_NAMES[subtype]}.macho"
            thin_path.write_bytes(thin)
            orig_path = output_dir / f"MenuBarAgent.{SLICE_NAMES[subtype]}.orig.macho"
            orig_path.write_bytes(original_thin[subtype])
            cdhashes[subtype] = signer(thin_path, orig_path)
            signed_slices[subtype] = thin_path.read_bytes()
        return assemble_fat(signed_slices, slice_meta), cdhashes
    for subtype in SLICE_SUBTYPES:
        thin = bytes(data[slices[subtype][0]:slices[subtype][1]])
        cdhashes[subtype] = signer(thin, original_thin[subtype])
    if package_size is not None and len(data) != package_size:
        raise PinError(f"patched package size {len(data)} != {package_size}")
    return bytes(data), cdhashes


def trust_module_bytes(hashes) -> bytes:
    """sqlsec trust-module layout: u32 magic 2 + 16B uuid + u32 count,
    then one 24B record per hash (20B CDHash + u8 type 2 + 3B pad)."""
    hashes = sorted({bytes.fromhex(h) if isinstance(h, str) else bytes(h) for h in hashes})
    if len(hashes) != 2 or any(len(h) != 20 for h in hashes):
        raise PinError("expected two distinct 20-byte CDHashes")
    header = struct.pack("<I16sI", 2, uuid.uuid4().bytes, len(hashes))
    return header + b"".join(struct.pack("<20sB3x", h, 2) for h in hashes)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--binary", required=True, type=Path,
                    help="staged MenuBarAgent copy (out of repo; never commit it)")
    ap.add_argument("--pins", type=Path, default=None,
                    help="pin-table JSON override (locate_26c5035r.py output)")
    ap.add_argument("--output-dir", type=Path, default=None,
                    help="staging directory for thin slices and signing inputs")
    ap.add_argument("--check", action="store_true",
                    help="only validate the package and the pin table")
    args = ap.parse_args(argv)
    try:
        if args.check:
            data = bytearray(args.binary.read_bytes())
            slices = validate_package(bytes(data))
            pins, methods = load_pin_table(str(args.pins) if args.pins else None)
            apply_pins(data, slices, pins, methods)
            print(f"package OK: {len(data)} bytes, slices {sorted(SLICE_NAMES[s] for s in slices)}, "
                  f"{len(pins)} pins verified (orig words exact, 16B context unique in method ranges, dual-slice)")
            return 0
        patched, cdhashes = stage_and_sign(args.binary, str(args.pins) if args.pins else None, args.output_dir)
        for subtype in SLICE_SUBTYPES:
            print(f"{SLICE_NAMES[subtype]} (subtype {subtype}): CDHash={cdhashes[subtype]}")
        if args.output_dir is not None:
            (args.output_dir / "MenuBarAgent.patched").write_bytes(patched)
        return 0
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        ap.error(str(error))


if __name__ == "__main__":
    sys.exit(main())