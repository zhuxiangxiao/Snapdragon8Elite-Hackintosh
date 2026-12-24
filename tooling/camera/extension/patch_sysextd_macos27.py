#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Version-locked macOS 27.3 (26C5035r) sysextd policy alignment patch.

Pins exact stock SHA-256, UUID, Mach-O segment mappings, and original AArch64 opcodes
at three `_csr_check(1)` policy gates so `sysextd` behaves consistently when the
kernel CSR bit `CSR_ALLOW_UNTRUSTED_KEXTS` (bit 0) is not forced in ADT:
  1. `0x10004c9e8` (`0x10004c954` requirement builder -> `SecRequirementCreateWithString` -> `SecStaticCodeCheckValidity`):
     takes the built-in `cbz w0, 0x10004ca30` (`"always"`) branch while keeping
     full `SecStaticCodeCheckValidity(..., kSecCSStrictValidate, "always")` bundle/CodeResources
     validation and AMFI/kernel trustcache CDHash checks active.
  2. `0x10001f8f4` (`systemextensionsctl uninstall` primary CSR policy check).
  3. `0x100020700` (`systemextensionsctl uninstall` secondary CSR policy check).
"""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import struct

ORIGINAL_SHA256 = "51bbf7f3184a9cbab422cb223abab9e14edd28613b5be5ce8729c47d11dfb757"
ORIGINAL_UUID = "20A87400-D053-39F2-BFBA-1DC7AB5DEA7A"
MOV_W0_0 = 0x52800000  # mov w0, #0

PATCH_SITES = (
    {
        "name": "requirement_csr_check",
        "va": 0x10004C9E8,
        "expected_word": 0x94014C04,  # bl 0x10009f9f8 (_csr_check)
        "patched_word": MOV_W0_0,
        "expected_insn": "bl 0x10009f9f8 ; _csr_check",
        "patched_insn": "mov w0, #0x0",
        "guards": (
            (0x10004C9E4, 0x52800020, "mov w0, #0x1"),
            (0x10004C9EC, 0x34000220, "cbz w0, 0x10004ca30"),
        ),
    },
    {
        "name": "uninstall_csr_check_primary",
        "va": 0x10001F8F4,
        "expected_word": 0x94020041,  # bl 0x10009f9f8 (_csr_check)
        "patched_word": MOV_W0_0,
        "expected_insn": "bl 0x10009f9f8 ; _csr_check",
        "patched_insn": "mov w0, #0x0",
        "guards": (
            (0x10001F8F0, 0x52800020, "mov w0, #0x1"),
            (0x10001F8F8, 0x34002200, "cbz w0, 0x10001fd38"),
        ),
    },
    {
        "name": "uninstall_csr_check_secondary",
        "va": 0x100020700,
        "expected_word": 0x9401FCBE,  # bl 0x10009f9f8 (_csr_check)
        "patched_word": MOV_W0_0,
        "expected_insn": "bl 0x10009f9f8 ; _csr_check",
        "patched_insn": "mov w0, #0x0",
        "guards": (
            (0x1000206FC, 0x52800020, "mov w0, #0x1"),
            (0x10002070C, 0x34002120, "cbz w0, 0x100020b30"),
        ),
    },
)


def parse_macho_segments(raw: bytes) -> tuple[str, list[dict]]:
    if len(raw) < 32:
        raise ValueError("Input shorter than Mach-O header")
    magic, cputype, cpusubtype, filetype, ncmds, _, _, _ = struct.unpack_from("<8I", raw, 0)
    if magic != 0xFEEDFACF or cputype != 0x0100000C or cpusubtype != 0x80000002 or filetype != 2:
        raise ValueError(f"Expected thin arm64e MH_EXECUTE, got magic={hex(magic)} cpu={hex(cputype)} sub={hex(cpusubtype)} type={filetype}")
    off = 32
    uuid_str = None
    segs = []
    for _ in range(ncmds):
        cmd, csz = struct.unpack_from("<2I", raw, off)
        if cmd == 0x19:  # LC_SEGMENT_64
            name = raw[off + 8 : off + 24].split(b"\0", 1)[0].decode("ascii", "replace")
            va, vs, fo, fs = struct.unpack_from("<4Q", raw, off + 24)
            segs.append({"name": name, "vmaddr": va, "vmsize": vs, "fileoff": fo, "filesize": fs})
        elif cmd == 0x1B and csz >= 24:
            u = raw[off + 8 : off + 24].hex().upper()
            uuid_str = f"{u[:8]}-{u[8:12]}-{u[12:16]}-{u[16:20]}-{u[20:]}"
        off += csz
    if uuid_str != ORIGINAL_UUID:
        raise ValueError(f"UUID mismatch: expected {ORIGINAL_UUID}, got {uuid_str}")
    return uuid_str, segs


def va_to_fileoff(segs: list[dict], va: int) -> int:
    for seg in segs:
        if seg["vmaddr"] <= va < seg["vmaddr"] + seg["filesize"]:
            return seg["fileoff"] + (va - seg["vmaddr"])
    raise ValueError(f"Virtual address {hex(va)} not mapped in any Mach-O file segment")


def ensure_external_output(path: Path) -> Path:
    resolved = path.expanduser().resolve()
    for parent in (resolved, *resolved.parents):
        if (parent / ".git").exists():
            raise SystemExit(f"Patched Apple binary output must be outside every Git checkout: {resolved}")
    return resolved


def patch_sysextd(src: Path, out: Path) -> dict:
    raw = src.read_bytes()
    sha = hashlib.sha256(raw).hexdigest()
    if sha != ORIGINAL_SHA256:
        raise SystemExit(f"Input SHA-256 mismatch: expected {ORIGINAL_SHA256}, got {sha}")
    uuid_str, segs = parse_macho_segments(raw)

    buf = bytearray(raw)
    applied = []
    for site in PATCH_SITES:
        for gva, gword, gdesc in site["guards"]:
            goff = va_to_fileoff(segs, gva)
            actual_g = struct.unpack_from("<I", buf, goff)[0]
            if actual_g != gword:
                raise SystemExit(
                    f"Guard mismatch at {hex(gva)} (off {hex(goff)}, {gdesc}): "
                    f"expected {hex(gword)}, got {hex(actual_g)}"
                )
        foff = va_to_fileoff(segs, site["va"])
        actual = struct.unpack_from("<I", buf, foff)[0]
        if actual != site["expected_word"]:
            raise SystemExit(
                f"Opcode mismatch at {hex(site['va'])} (off {hex(foff)}, {site['name']}): "
                f"expected {hex(site['expected_word'])}, got {hex(actual)}"
            )
        struct.pack_into("<I", buf, foff, site["patched_word"])
        applied.append({
            "name": site["name"],
            "va": hex(site["va"]),
            "fileoff": hex(foff),
            "old_word": f"0x{site['expected_word']:08x}",
            "new_word": f"0x{site['patched_word']:08x}",
            "old_insn": site["expected_insn"],
            "new_insn": site["patched_insn"],
        })

    out.parent.mkdir(parents=True, exist_ok=True)
    tmp = out.with_name(f".{out.name}.tmp")
    tmp.write_bytes(bytes(buf))
    tmp.chmod(0o755)
    tmp.replace(out)

    return {
        "input_sha256": sha,
        "uuid": uuid_str,
        "output_path": str(out),
        "patched_sha256": hashlib.sha256(bytes(buf)).hexdigest(),
        "sites": applied,
    }


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("input_sysextd", type=Path, help="Thin arm64e stock sysextd binary (26C5035r)")
    ap.add_argument("--output", required=True, type=Path, help="Output path outside every Git checkout")
    ap.add_argument("--report", type=Path, default=None, help="Optional JSON report path outside Git")
    args = ap.parse_args(argv)

    out = ensure_external_output(args.output)
    report = patch_sysextd(args.input_sysextd.expanduser().resolve(strict=True), out)
    if args.report is not None:
        rep = ensure_external_output(args.report)
        rep.parent.mkdir(parents=True, exist_ok=True)
        rep.write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
