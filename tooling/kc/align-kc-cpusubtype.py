#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Align the com.apple.kernel fileset entry's cpusubtype to the fileset root's.

The KC builder can leave the com.apple.kernel entry's mach_header_64 cpusubtype off
the collection root's (both live at header+8; the root is authoritative -- the loader
dispatches on it). This finds the entry through its LC_FILESET_ENTRY load command --
the same walk tooling/k27/kc-space.py and the k27 tree's scripts/fileset_kc.py do
('<QQI' va/fileoff/name_at at cmd+8, the bundle name at cmd+name_at, NUL-terminated)
-- never a hardcoded file offset, compares the two subtypes, and rewrites the entry's
in place (atomic tmp + rename) when they disagree.

    align-kc-cpusubtype.py KC.bin

Exit 0: already consistent, or aligned in place (logged). Exit 2: not an MH_FILESET
or no com.apple.kernel entry -- a KC this cannot read is not a KC (fail-closed).
"""
import os
import struct
import sys
from pathlib import Path

MH_MAGIC_64 = 0xfeedfacf
MH_FILESET = 12                      # filetype of an MH_FILESET kernel collection
LC_FILESET_ENTRY = 0x80000035
KERNEL_BUNDLE = b"com.apple.kernel"


def find_kernel_entry(data):
    """(fileoff of the com.apple.kernel entry's mach_header_64, root cpusubtype),
    or (None, None) when this MH_FILESET's load commands carry no such entry."""
    _magic, _cpu, root_cpusubtype, _kind, count, _sizeofcmds = struct.unpack_from("<6I", data, 0)
    offset = 32
    for _ in range(count):
        if offset + 8 > len(data):
            break
        cmd, size = struct.unpack_from("<II", data, offset)
        if size == 0:
            break
        if cmd == LC_FILESET_ENTRY and offset + 28 <= len(data) and size >= 28:
            _va, fileoff, name_at = struct.unpack_from("<QQI", data, offset + 8)
            start = offset + name_at
            if 0 <= start <= offset + size:
                name = data[start:offset + size].split(b"\0", 1)[0]
                if name == KERNEL_BUNDLE and fileoff + 12 <= len(data):
                    return fileoff, root_cpusubtype
        offset += size
    return None, None


def main(path):
    path = Path(path)
    data = path.read_bytes()
    if len(data) < 32 or struct.unpack_from("<I", data, 0)[0] != MH_MAGIC_64:
        print(f"align-kc-cpusubtype: {path}: not an MH_MAGIC_64 Mach-O -- fail-closed",
              file=sys.stderr)
        return 2
    _magic, root_cpu, root_cpusubtype, filetype, _count, _sizeofcmds = struct.unpack_from("<6I", data, 0)
    if filetype != MH_FILESET:
        print(f"align-kc-cpusubtype: {path}: filetype {filetype:#x} is not MH_FILESET -- fail-closed",
              file=sys.stderr)
        return 2
    fileoff, _root = find_kernel_entry(data)
    if fileoff is None:
        print(f"align-kc-cpusubtype: {path}: no {KERNEL_BUNDLE.decode()} LC_FILESET_ENTRY -- fail-closed",
              file=sys.stderr)
        return 2
    entry_magic, entry_cpu, entry_cpusubtype = struct.unpack_from("<3I", data, fileoff)
    if (entry_magic, entry_cpu) != (MH_MAGIC_64, root_cpu):
        print(f"align-kc-cpusubtype: {path}: {KERNEL_BUNDLE.decode()} entry header "
              f"(magic=0x{entry_magic:x}, cpu=0x{entry_cpu:x}) mismatches root (cpu=0x{root_cpu:x}) -- fail-closed",
              file=sys.stderr)
        return 2
    if entry_cpusubtype == root_cpusubtype:
        print(f"align-kc-cpusubtype: {path}: {KERNEL_BUNDLE.decode()} cpusubtype "
              f"already 0x{root_cpusubtype:x} (fileset root)")
        return 0
    patched = bytearray(data)
    struct.pack_into("<I", patched, fileoff + 8, root_cpusubtype)
    tmp = path.with_name(path.name + ".align-tmp")
    tmp.write_bytes(patched)
    os.replace(tmp, path)
    print(f"align-kc-cpusubtype: {path}: {KERNEL_BUNDLE.decode()} cpusubtype "
          f"0x{entry_cpusubtype:x} -> 0x{root_cpusubtype:x} (aligned to the fileset root)")
    return 0


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print(f"usage: {Path(sys.argv[0]).name} KC.bin", file=sys.stderr)
        sys.exit(2)
    sys.exit(main(sys.argv[1]))