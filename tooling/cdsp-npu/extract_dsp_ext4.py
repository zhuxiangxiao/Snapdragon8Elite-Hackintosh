#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read-only ext4 extractor for SM8750 dsp_a/b partition dumps.

Extracts matching-slot CDSP runtime files (fastrpc_shell_unsigned_3, libc++.so.1,
libc++abi.so.1, etc.) into /var/run/piano-cdsp/dsp/ without booting Android or
storing proprietary firmware in Git.
"""
import os
import re
import struct
import sys
from pathlib import Path


class Ext4Reader:
    def __init__(self, path: str):
        self.f = open(path, "rb")
        self.f.seek(1024)
        sb = self.f.read(1024)
        magic = struct.unpack_from("<H", sb, 0x38)[0]
        if magic != 0xEF53:
            raise RuntimeError(f"not an ext4 image (magic={magic:#x})")
        self.inodes_count = struct.unpack_from("<I", sb, 0x00)[0]
        self.log_block_size = struct.unpack_from("<I", sb, 0x18)[0]
        self.block_size = 1024 << self.log_block_size
        self.blocks_per_group = struct.unpack_from("<I", sb, 0x20)[0]
        self.inodes_per_group = struct.unpack_from("<I", sb, 0x28)[0]
        self.inode_size = struct.unpack_from("<H", sb, 0x58)[0] or 128
        self.incompat = struct.unpack_from("<I", sb, 0x60)[0]
        self.desc_size = struct.unpack_from("<H", sb, 0xFE)[0] if (self.incompat & 0x80) else 32
        if self.desc_size < 32:
            self.desc_size = 32
        self.gdt_offset = 2048 if self.block_size == 1024 else self.block_size

    def read_block(self, blk: int) -> bytes:
        self.f.seek(blk * self.block_size)
        return self.f.read(self.block_size)

    def read_inode(self, ino: int) -> bytes:
        grp = (ino - 1) // self.inodes_per_group
        idx = (ino - 1) % self.inodes_per_group
        self.f.seek(self.gdt_offset + grp * self.desc_size)
        gd = self.f.read(self.desc_size)
        itable_lo = struct.unpack_from("<I", gd, 8)[0]
        itable_hi = struct.unpack_from("<I", gd, 40)[0] if self.desc_size >= 64 else 0
        itable = itable_lo | (itable_hi << 32)
        self.f.seek(itable * self.block_size + idx * self.inode_size)
        return self.f.read(self.inode_size)

    def inode_size_bytes(self, inode: bytes) -> int:
        lo = struct.unpack_from("<I", inode, 4)[0]
        hi = struct.unpack_from("<I", inode, 108)[0]
        return lo | (hi << 32)

    def inode_mode(self, inode: bytes) -> int:
        return struct.unpack_from("<H", inode, 0)[0]

    def _collect_extents(self, node: bytes) -> list[tuple[int, int, int]]:
        magic, entries, _max, depth = struct.unpack_from("<HHHH", node, 0)
        if magic != 0xF30A:
            raise RuntimeError(f"bad extent header magic={magic:#x}")
        out = []
        if depth == 0:
            for i in range(entries):
                off = 12 + i * 12
                ee_block, ee_len, ee_start_hi, ee_start_lo = struct.unpack_from("<IHHI", node, off)
                uninit = ee_len > 32768
                length = ee_len - 32768 if uninit else ee_len
                phys = ee_start_lo | (ee_start_hi << 32)
                out.append((ee_block, length, 0 if uninit else phys))
        else:
            for i in range(entries):
                off = 12 + i * 12
                _ei_block, leaf_lo, leaf_hi = struct.unpack_from("<IIH", node, off)
                leaf = leaf_lo | (leaf_hi << 32)
                out.extend(self._collect_extents(self.read_block(leaf)))
        return out

    def read_file_bytes(self, inode: bytes) -> bytes:
        size = self.inode_size_bytes(inode)
        flags = struct.unpack_from("<I", inode, 32)[0]
        if not (flags & 0x80000):
            raise RuntimeError("non-extent ext4 inode unsupported")
        extents = self._collect_extents(inode[40:100])
        buf = bytearray(size)
        for logical, length, phys in extents:
            if phys == 0:
                continue
            for k in range(length):
                dst_off = (logical + k) * self.block_size
                if dst_off >= size:
                    break
                chunk = self.read_block(phys + k)
                take = min(self.block_size, size - dst_off)
                buf[dst_off:dst_off + take] = chunk[:take]
        return bytes(buf)

    def list_dir(self, ino: int) -> list[tuple[str, int, int]]:
        inode = self.read_inode(ino)
        data = self.read_file_bytes(inode)
        entries = []
        off = 0
        while off + 8 <= len(data):
            e_ino, rec_len, name_len, ftype = struct.unpack_from("<IHBB", data, off)
            if rec_len < 8 or off + rec_len > len(data):
                break
            if e_ino != 0 and name_len > 0:
                name = data[off + 8:off + 8 + name_len].decode("utf-8", errors="replace")
                entries.append((name, e_ino, ftype))
            off += rec_len
        return entries

    def walk(self, ino: int = 2, prefix: str = ""):
        for name, child_ino, ftype in self.list_dir(ino):
            if name in (".", ".."):
                continue
            rel = f"{prefix}/{name}" if prefix else name
            inode = self.read_inode(child_ino)
            mode = self.inode_mode(inode) & 0xF000
            if mode == 0x4000:
                yield from self.walk(child_ino, rel)
            elif mode == 0x8000:
                yield rel, child_ino, inode


def main():
    if len(sys.argv) < 3:
        print(f"usage: {sys.argv[0]} <dsp_a.img> <out_dir>", file=sys.stderr)
        sys.exit(2)
    img, out_dir = sys.argv[1], Path(sys.argv[2])
    out_dir.mkdir(parents=True, exist_ok=True)
    r = Ext4Reader(img)
    wanted = {
        "fastrpc_shell_unsigned_3",
        "fastrpc_shell_3",
        "libc++.so.1",
        "libc++abi.so.1",
    }
    found = {}
    all_cdsp = []
    for rel, ino, inode in r.walk():
        base = os.path.basename(rel)
        if "cdsp" in rel.lower() or base in wanted:
            all_cdsp.append(rel)
        if base in wanted and ("cdsp" in rel.lower() or base not in found):
            data = r.read_file_bytes(inode)
            dst = out_dir / base
            dst.write_bytes(data)
            os.chmod(dst, 0o644)
            m = re.search(rb"CDSP\.HT\.[0-9A-Za-z._-]+", data)
            tag = m.group(0).decode("ascii", errors="ignore") if m else ""
            found[base] = (rel, len(data), tag)
            print(f"extracted {rel} -> {dst} ({len(data)} bytes) {tag}")
    missing = sorted({"fastrpc_shell_unsigned_3", "libc++.so.1", "libc++abi.so.1"} - set(found))
    if missing:
        print(f"WARNING missing: {missing}; saw cdsp paths: {all_cdsp[:20]}", file=sys.stderr)
        sys.exit(1)
    print("DSP_EXTRACT_OK")


if __name__ == "__main__":
    main()
