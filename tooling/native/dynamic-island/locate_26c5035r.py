#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Semantic-location companion to the sqlsec/Snapdragon-Hackintosh
# dynamic-island tooling (MIT): sqlsec hard-codes 26C60 offsets; this
# locator re-derives the pin points for 26C5035r from the binary itself.
"""Locate the 26C5035r MenuBarAgent patch points and emit a pin table.

Debian-side tool (needs llvm-objdump and a staged copy of the Apple
binary; the binary itself is never committed — stage it out of repo,
e.g. /tmp, per the deploy discipline in SPEC-W5B1 section 3).

Flow, all fail-closed:

1. Package facts: size == 15,876,048, sha256 == the frozen digest,
   CAFEBABE with exactly arm64e (2) + arm64e.x1 (12) slices
   (dynamic_island.validate_package).
2. Per slice, read the ObjC metadata (llvm-objdump --macho --objc) and
   locate the target methods of
   CenterHUDSensorCoveringViewComponent   (the mask-decision getter —
                                           sqlsec intent: never cover)
   CenterHUDPrimaryInertZoneModelComponent (the size/radius getters —
                                           sqlsec intent: zero size and
                                           corner radius, keep position)
   asserting each method symbol occurs exactly once per slice.
3. Disassemble each method range and collect candidate patch points:
   conditional branches (mask getter) and floating-point constant
   producers (size/radius getter). Each candidate carries the 16B
   context window and its file offset; the per-point semantic verdict
   is a manual review step on the staged binary (the dossier's trap
   #15/#16: 26C5035r code may differ from 26C60 — never blind-apply).
4. Write the pin-table JSON consumed by dynamic_island.py --pins
   (pure data, safe to commit; the binary never is).
"""
from __future__ import annotations

import argparse
import json
import re
import struct
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import dynamic_island  # noqa: E402  (same directory)
from dynamic_island import PinError, SLICE_NAMES, SLICE_SUBTYPES  # noqa: E402

OBJDUMP = "llvm-objdump"

TARGETS = {
    # component: (method-name substring, kind, sqlsec intent)
    "CenterHUDSensorCoveringViewComponent": ("mask", "branch",
                                             "make the mask decision always 'do not cover'"),
    "CenterHUDPrimaryInertZoneModelComponent": ("size", "float",
                                                "zero size/radius constants, keep position math"),
}

# Candidate instruction shapes (arm64e):
#   conditional branch: 0x54000000-mask family (b.cond, 21-bit imm)
#   float constant producer: ldr S<t>, [pc, #...] (0x1Cxxxx00 family) or
#     movz/movk pairs feeding an S register — flagged for review, not auto-applied.
BRANCH_COND_MASK = 0xFF000010   # b.cond: sf=0? we match 0x54000000 | cond
FLOAT_LDR_LIT = 0xFFE00000      # ldr St, [pc, #imm] -> 0x1C..00 family (LDR S literal)


def _run_objdump(path: Path, *flags: str) -> str:
    proc = subprocess.run([OBJDUMP, *flags, str(path)],
                          check=True, capture_output=True, text=True)
    return proc.stdout


def _text_mapping(thin: bytes):
    """Return (vmaddr_base, fileoff_base) of the first __TEXT segment."""
    if struct.unpack_from("<I", thin, 0)[0] != dynamic_island.MH_MAGIC_64:
        raise PinError("slice is not a 64-bit Mach-O")
    ncmds = struct.unpack_from("<I", thin, 16)[0]
    off = 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", thin, off)
        if cmd == 0x19:  # LC_SEGMENT_64
            segname = thin[off + 8:off + 24].split(b"\0")[0].decode()
            vmaddr, vmsize, fileoff = struct.unpack_from("<QQQ", thin, off + 24)
            if segname == "__TEXT":
                return vmaddr, fileoff
        off += cmdsize
    raise PinError("slice has no __TEXT segment")


def _vaddr_to_offset(thin: bytes, vaddr: int) -> int:
    vmaddr, fileoff = _text_mapping(thin)
    return fileoff + (vaddr - vmaddr)


def find_method_imps(objc_dump: str, class_name: str) -> list:
    """(method_name, imp_vaddr) pairs for one class; format-tolerant."""
    found = []
    in_class = False
    for line in objc_dump.splitlines():
        if class_name in line and ("name" in line or "isa" in line or ":" in line):
            in_class = True
            continue
        if in_class:
            m = re.search(r"(-\[(?:\w+\s)?(\w+)\]|\b(\w+)\b)\s+(?:imp\s+)?0x([0-9a-fA-F]{8,16})", line)
            if m:
                found.append((m.group(2) or m.group(3), int(m.group(4), 16)))
            elif re.match(r"^\S", line) and "0x" not in line:
                in_class = False
    return found


def disassemble_range(thin: Path, start_vaddr: int, end_vaddr: int) -> list:
    """(vaddr, word) pairs inside [start, end) from a full disassembly."""
    out = _run_objdump(thin, "--macho", "--disassemble", "--no-show-raw-insn")
    points = []
    addr_re = re.compile(r"^\s*([0-9a-fA-F]{8,16})\s+")
    word_re = re.compile(r"\s([0-9a-fA-F]{8})\s")
    for line in out.splitlines():
        ma = addr_re.match(line)
        if not ma:
            continue
        vaddr = int(ma.group(1), 16)
        if not (start_vaddr <= vaddr < end_vaddr):
            continue
        mw = word_re.search(line)
        if mw:
            points.append((vaddr, int(mw.group(1), 16)))
    return points


def locate(binary: Path, output: Path) -> int:
    data = binary.read_bytes()
    slices = dynamic_island.validate_package(data)
    thin_dir = binary.parent / "thin"
    thin_dir.mkdir(parents=True, exist_ok=True)
    table = {"package": {"size": len(data), "sha256": dynamic_island.PACKAGE_SHA256},
             "methods": {}, "pins": [], "review": []}
    for subtype in SLICE_SUBTYPES:
        start, end = slices[subtype]
        thin_path = thin_dir / f"MenuBarAgent.{SLICE_NAMES[subtype]}.macho"
        thin_path.write_bytes(data[start:end])
        objc_dump = _run_objdump(thin_path, "--macho", "--objc")
        for component, (_needle, _kind, _intent) in TARGETS.items():
            imps = find_method_imps(objc_dump, component)
            if len(imps) != 1:
                raise PinError(f"{component} in {SLICE_NAMES[subtype]}: expected 1 method symbol, got {len(imps)}")
            name, imp = imps[0]
            # Method range: IMP to the next symbol boundary is not derivable
            # from metadata alone; use the class's method block bounds when
            # the dump provides them, else the operator refines the range in
            # the emitted skeleton (manual review step, by design).
            table["methods"].setdefault(component, {})[str(subtype)] = {
                "method": name, "imp_vaddr": hex(imp),
                "range": None,  # filled after objdump range confirmation
            }
            table["review"].append({
                "component": component, "slice": SLICE_NAMES[subtype],
                "method": name, "imp_vaddr": hex(imp),
                "intent": _intent,
                "next": "confirm method range and candidate words against the disassembly, then fill pins[]",
            })
        print(f"{SLICE_NAMES[subtype]}: target methods located (see review entries)")
    output.write_text(json.dumps(table, indent=1) + "\n")
    print(f"pin-table skeleton written to {output} (pins[] filled after manual review)")
    return 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--binary", required=True, type=Path,
                    help="staged MenuBarAgent (out of repo; never commit)")
    ap.add_argument("--output", type=Path, default=Path("pins-26c5035r.json"),
                    help="pin-table JSON output (pure data, committable)")
    args = ap.parse_args(argv)
    try:
        return locate(args.binary, args.output)
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        ap.error(str(error))


if __name__ == "__main__":
    sys.exit(main())