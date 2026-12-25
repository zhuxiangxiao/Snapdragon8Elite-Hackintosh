#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Strictly read-only stock Android partition extractor for piano installer.img.

Reads stock UFS partitions (`super`, `dsp_a`, `persist`) strictly read-only
(O_RDONLY, blockdev --setro, mount -o ro,noload) to extract:
  - Novatek NT36532E touch firmware + thp_config calibration (BOE invert_y=true)
    generating /run/piano/thp-calibration.json & 452-byte PTCHCAL1 touch_cal.bin
    (with clean TOUCH-002 fallback when thp_config is absent)
  - PianoKeyboard MCU_Upgrade.bin
  - Wi-Fi ath12k + bdwlan BDF firmware
  - GPU gen80000_{gmu.bin,sqe.fw,aqe.fw,zap.mbn}
  - Video vpu35_4v.mbn & Audio fs19xx.fsm
  - Hexagon V79 CDSP runtime from dsp_a via tooling/cdsp-npu/extract_dsp_ext4.py
  - Sensor registry & redacted Wi-Fi/BT MACs from persist (never logged in plaintext)
"""
from __future__ import annotations

import argparse
import configparser
import hashlib
import importlib.util
import io
import json
import os
import re
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

# ---------------------------------------------------------------------------
# Constants: Android liblp, EROFS, EXT4, PTCHCAL1
# ---------------------------------------------------------------------------
LP_PARTITION_RESERVED_BYTES = 4096
LP_METADATA_GEOMETRY_SIZE = 4096
LP_METADATA_GEOMETRY_MAGIC = 0x616C4467
LP_METADATA_HEADER_MAGIC = 0x414C5030
LP_SECTOR_SIZE = 512
UFS_BLOCK_SIZE = 4096

LP_TARGET_TYPE_LINEAR = 0
LP_TARGET_TYPE_ZERO = 1

GEOMETRY_STRUCT = struct.Struct("<II32sIII")          # 52 bytes
HEADER_PREFIX_STRUCT = struct.Struct("<IHHI32sI32s")  # 80 bytes
TABLE_DESC_STRUCT = struct.Struct("<III")             # 12 bytes
PARTITION_STRUCT = struct.Struct("<36sIIII")          # 52 bytes
EXTENT_STRUCT = struct.Struct("<QIQI")                # 24 bytes
GROUP_STRUCT = struct.Struct("<36sIQ")                # 48 bytes
BLOCKDEV_STRUCT = struct.Struct("<QIIQ36sI")          # 64 bytes

EROFS_SUPER_OFFSET = 1024
EROFS_SUPER_MAGIC_V1 = 0xE0F5E1E2
EROFS_SLOT_SIZE = 32
EROFS_INODE_FLAT_PLAIN = 0
EROFS_INODE_COMPRESSED_FULL = 1
EROFS_INODE_FLAT_INLINE = 2
EROFS_INODE_COMPRESSED_COMPACT = 3
EROFS_INODE_CHUNK_BASED = 4

PTCHCAL_MAGIC = b"PTCHCAL1"
PTCHCAL_STRUCT = struct.Struct("<8sII40i60i8iI")  # 452 bytes exact (448 + crc32)
assert PTCHCAL_STRUCT.size == 452

TOUCH_ROWS = 40
TOUCH_COLS = 60
TOUCH_UNITS = 10
VENDOR_BOE = 26
VENDOR_CSOT = 4

MAC_RE = re.compile(rb"(?<![0-9A-Fa-f:])(?:[0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}(?![0-9A-Fa-f:])")
MAC_HEX12_RE = re.compile(rb"\b([0-9A-Fa-f]{12})\b")

WANTED_FIRMWARE = {
    "novatek_nt36532_piano_fw_boe.bin": ("PianoTouch", "novatek_nt36532_piano_fw_boe.bin"),
    "novatek_nt36532_piano_fw_csot.bin": ("PianoTouch", "novatek_nt36532_piano_fw_csot.bin"),
    "mcu_upgrade.bin": ("PianoKeyboard", "MCU_Upgrade.bin"),
    "gen80000_gmu.bin": ("PianoA830", "gen80000_gmu.bin"),
    "gen80000_sqe.fw": ("PianoA830", "gen80000_sqe.fw"),
    "gen80000_aqe.fw": ("PianoA830", "gen80000_aqe.fw"),
    "gen80000_zap.mbn": ("PianoA830", "gen80000_zap.mbn"),
    "vpu35_4v.mbn": ("PianoVideo", "vpu35_4v.mbn"),
    "fs19xx.fsm": ("PianoAudio", "fs19xx.fsm"),
}

CDSP_FILES = (
    "fastrpc_shell_unsigned_3",
    "libc++.so.1",
    "libc++abi.so.1",
    "fastrpc_shell_3",
)


# ---------------------------------------------------------------------------
# Strict read-only helpers
# ---------------------------------------------------------------------------
def open_ro(path: str | Path) -> io.BufferedReader:
    """Open a file or block device strictly read-only via os.O_RDONLY."""
    fd = os.open(os.fspath(path), os.O_RDONLY)
    return os.fdopen(fd, "rb")


def ensure_blockdev_ro(path: str | Path) -> bool:
    """Set read-only flag on Linux block devices via blockdev --setro."""
    p = Path(path)
    try:
        st = p.stat()
    except OSError:
        return False
    if not stat.S_ISBLK(st.st_mode):
        return False
    blockdev = shutil.which("blockdev")
    if not blockdev:
        return False
    res = subprocess.run([blockdev, "--setro", str(p)], capture_output=True, text=True)
    return res.returncode == 0


# ---------------------------------------------------------------------------
# Pure-Python Android super (liblp) parser
# ---------------------------------------------------------------------------
def _parse_geometry(buf: bytes) -> dict:
    if len(buf) < GEOMETRY_STRUCT.size:
        raise ValueError("liblp geometry buffer truncated")
    magic, struct_size, checksum, max_size, slot_count, lba_size = GEOMETRY_STRUCT.unpack_from(buf, 0)
    if magic != LP_METADATA_GEOMETRY_MAGIC:
        raise ValueError(f"bad liblp geometry magic: {magic:#x}")
    if struct_size < GEOMETRY_STRUCT.size or struct_size > len(buf):
        raise ValueError(f"invalid liblp geometry struct_size: {struct_size}")
    chk_buf = bytearray(buf[:struct_size])
    chk_buf[8:40] = b"\x00" * 32
    if hashlib.sha256(chk_buf).digest() != checksum:
        raise ValueError("liblp geometry SHA-256 checksum mismatch")
    if lba_size == 0 or max_size == 0 or slot_count == 0:
        raise ValueError("invalid liblp geometry parameters")
    return {
        "struct_size": struct_size,
        "metadata_max_size": max_size,
        "metadata_slot_count": slot_count,
        "logical_block_size": lba_size,
    }


def _read_geometry(f) -> dict:
    errors = []
    for offset in (
        LP_PARTITION_RESERVED_BYTES,
        LP_PARTITION_RESERVED_BYTES + LP_METADATA_GEOMETRY_SIZE,
    ):
        f.seek(offset)
        raw = f.read(LP_METADATA_GEOMETRY_SIZE)
        try:
            return _parse_geometry(raw)
        except ValueError as exc:
            errors.append(str(exc))
    raise ValueError(f"no valid liblp geometry found: {'; '.join(errors)}")


def parse_liblp(f, slot: str = "a") -> dict:
    """Parse Android super liblp metadata and return slot-resolved partitions & extents."""
    geom = _read_geometry(f)
    slot_idx = 0 if slot in ("a", "_a", "0", 0) else 1
    if slot_idx >= geom["metadata_slot_count"]:
        slot_idx = 0

    meta_base = (
        LP_PARTITION_RESERVED_BYTES
        + LP_METADATA_GEOMETRY_SIZE * 2
        + slot_idx * geom["metadata_max_size"]
    )
    f.seek(meta_base)
    hdr_raw = f.read(256)
    if len(hdr_raw) < HEADER_PREFIX_STRUCT.size + TABLE_DESC_STRUCT.size * 4:
        raise ValueError("liblp metadata header truncated")

    magic, maj, min_ver, hdr_size, hdr_csum, tables_size, tables_csum = HEADER_PREFIX_STRUCT.unpack_from(hdr_raw, 0)
    if magic != LP_METADATA_HEADER_MAGIC:
        raise ValueError(f"bad liblp header magic: {magic:#x}")
    if hdr_size < 128 or hdr_size > 256:
        raise ValueError(f"unexpected liblp header_size: {hdr_size}")

    f.seek(meta_base)
    hdr_full = bytearray(f.read(hdr_size))
    if len(hdr_full) != hdr_size:
        raise ValueError("liblp header short read")
    hdr_zeroed = bytearray(hdr_full)
    hdr_zeroed[12:44] = b"\x00" * 32
    if hashlib.sha256(hdr_zeroed).digest() != hdr_csum:
        raise ValueError("liblp header SHA-256 checksum mismatch")

    descs = []
    for i in range(4):
        off, count, esz = TABLE_DESC_STRUCT.unpack_from(hdr_full, HEADER_PREFIX_STRUCT.size + i * 12)
        descs.append({"offset": off, "num_entries": count, "entry_size": esz})

    f.seek(meta_base + hdr_size)
    tables = f.read(tables_size)
    if len(tables) != tables_size:
        raise ValueError("liblp tables short read")
    if hashlib.sha256(tables).digest() != tables_csum:
        raise ValueError("liblp tables SHA-256 checksum mismatch")

    def read_table(idx: int, st: struct.Struct):
        d = descs[idx]
        if d["num_entries"] and d["entry_size"] < st.size:
            raise ValueError(f"liblp table {idx} entry_size {d['entry_size']} < {st.size}")
        rows = []
        for i in range(d["num_entries"]):
            pos = d["offset"] + i * d["entry_size"]
            rows.append(st.unpack_from(tables, pos))
        return rows

    raw_parts = read_table(0, PARTITION_STRUCT)
    raw_extents = read_table(1, EXTENT_STRUCT)
    raw_groups = read_table(2, GROUP_STRUCT)
    raw_bdevs = read_table(3, BLOCKDEV_STRUCT)

    extents = [
        {
            "num_sectors": e[0],
            "target_type": e[1],
            "target_data": e[2],
            "target_source": e[3],
            "byte_offset": e[2] * LP_SECTOR_SIZE if e[1] == LP_TARGET_TYPE_LINEAR else 0,
            "byte_length": e[0] * LP_SECTOR_SIZE,
        }
        for e in raw_extents
    ]
    groups = [
        {
            "name": g[0].split(b"\x00", 1)[0].decode("ascii", errors="replace"),
            "flags": g[1],
            "maximum_size": g[2],
        }
        for g in raw_groups
    ]
    block_devices = [
        {
            "first_logical_sector": b[0],
            "alignment": b[1],
            "alignment_offset": b[2],
            "size": b[3],
            "partition_name": b[4].split(b"\x00", 1)[0].decode("ascii", errors="replace"),
            "flags": b[5],
        }
        for b in raw_bdevs
    ]

    partitions = {}
    for p_name_raw, attrs, first_ext, num_ext, grp_idx in raw_parts:
        name = p_name_raw.split(b"\x00", 1)[0].decode("ascii", errors="replace")
        part_exts = extents[first_ext:first_ext + num_ext] if num_ext else []
        total_bytes = sum(e["byte_length"] for e in part_exts)
        partitions[name] = {
            "name": name,
            "attributes": attrs,
            "group_index": grp_idx,
            "group": groups[grp_idx]["name"] if grp_idx < len(groups) else "",
            "extents": part_exts,
            "size_bytes": total_bytes,
            "ufs_block_aligned": all(
                (e["byte_offset"] % UFS_BLOCK_SIZE == 0 and e["byte_length"] % UFS_BLOCK_SIZE == 0)
                for e in part_exts if e["target_type"] == LP_TARGET_TYPE_LINEAR
            ),
        }

    return {
        "geometry": geom,
        "version": (maj, min_ver),
        "slot": "a" if slot_idx == 0 else "b",
        "block_devices": block_devices,
        "groups": groups,
        "partitions": partitions,
    }


class ExtentReader:
    """Read-only file-like view across linear/zero liblp extents."""

    def __init__(self, backing, extents: list[dict]):
        self._f = backing
        self._pos = 0
        self._segments: list[tuple[int, int, int, int]] = []
        logical = 0
        for ext in extents:
            length = int(ext["byte_length"])
            if length <= 0:
                continue
            self._segments.append((logical, length, int(ext["target_type"]), int(ext["byte_offset"])))
            logical += length
        self.size = logical

    def seek(self, offset: int, whence: int = io.SEEK_SET) -> int:
        if whence == io.SEEK_SET:
            target = offset
        elif whence == io.SEEK_CUR:
            target = self._pos + offset
        elif whence == io.SEEK_END:
            target = self.size + offset
        else:
            raise ValueError(f"invalid whence: {whence}")
        if target < 0:
            raise ValueError("negative seek")
        if target > self.size:
            raise ValueError(f"seek beyond extent size ({target} > {self.size})")
        self._pos = target
        return self._pos

    def tell(self) -> int:
        return self._pos

    def read(self, size: int = -1) -> bytes:
        if size == 0:
            return b""
        if size < 0:
            remaining = self.size - self._pos
        else:
            if self._pos > self.size or self._pos + size > self.size:
                raise EOFError(
                    f"truncated extent read at {self._pos}: requested {size} bytes, "
                    f"only {max(0, self.size - self._pos)} available"
                )
            remaining = size
        out = bytearray()
        while remaining > 0:
            hit = None
            for log_start, seg_len, ttype, phys_off in self._segments:
                if log_start <= self._pos < log_start + seg_len:
                    hit = (log_start, seg_len, ttype, phys_off)
                    break
            if hit is None:
                raise EOFError(f"unmapped extent offset {self._pos} (size={self.size})")
            log_start, seg_len, ttype, phys_off = hit
            within = self._pos - log_start
            take = min(remaining, seg_len - within)
            if ttype == LP_TARGET_TYPE_ZERO:
                out.extend(b"\x00" * take)
            elif ttype == LP_TARGET_TYPE_LINEAR:
                self._f.seek(phys_off + within)
                chunk = self._f.read(take)
                if len(chunk) != take:
                    raise EOFError(
                        f"truncated linear extent backing read at {phys_off + within}: "
                        f"expected {take} bytes, got {len(chunk)}"
                    )
                out.extend(chunk)
            else:
                raise ValueError(f"unsupported liblp extent target_type: {ttype}")
            self._pos += take
            remaining -= take
        return bytes(out)


# ---------------------------------------------------------------------------
# Pure-Python read-only EROFS & EXT4 readers
# ---------------------------------------------------------------------------
class ErofsReader:
    """Pure-Python read-only EROFS reader (FLAT_PLAIN and FLAT_INLINE layouts)."""

    def __init__(self, f):
        self.f = f
        f.seek(EROFS_SUPER_OFFSET)
        sb = f.read(128)
        if len(sb) < 84:
            raise ValueError("EROFS superblock truncated")
        magic = struct.unpack_from("<I", sb, 0)[0]
        if magic != EROFS_SUPER_MAGIC_V1:
            raise ValueError(f"not an EROFS image (magic={magic:#x})")
        blkszbits = sb[12]
        if blkszbits < 9 or blkszbits > 16:
            raise ValueError(f"invalid EROFS blkszbits={blkszbits}")
        self.block_size = 1 << blkszbits
        self.root_nid = struct.unpack_from("<H", sb, 14)[0]
        self.meta_blkaddr = struct.unpack_from("<I", sb, 40)[0]

    def _read_inode(self, nid: int) -> dict:
        off = self.meta_blkaddr * self.block_size + nid * EROFS_SLOT_SIZE
        self.f.seek(off)
        head = self.f.read(32)
        if len(head) < 32:
            raise ValueError(f"EROFS inode nid={nid} truncated")
        i_format, i_xattr_icount, i_mode, i_nlink, i_size_32, _rsv, i_u, i_ino, _uid, _gid, _rsv2 = (
            struct.unpack_from("<HHHHIIIIHHI", head, 0)
        )
        version = i_format & 1
        datalayout = (i_format >> 1) & 0x7
        if version == 0:
            inode_size = 32
            i_size = i_size_32
        else:
            self.f.seek(off)
            ext = self.f.read(64)
            if len(ext) < 64:
                raise ValueError(f"EROFS extended inode nid={nid} truncated")
            inode_size = 64
            i_format, i_xattr_icount, i_mode, _rsv, i_size, i_u, i_ino = struct.unpack_from("<HHHHQII", ext, 0)
            datalayout = (i_format >> 1) & 0x7
        xattr_size = 0 if i_xattr_icount == 0 else 12 + (i_xattr_icount - 1) * 4
        return {
            "nid": nid,
            "offset": off,
            "inode_size": inode_size,
            "xattr_size": xattr_size,
            "datalayout": datalayout,
            "mode": i_mode,
            "size": i_size,
            "raw_blkaddr": i_u,
            "ino": i_ino,
        }

    def read_inode_bytes(self, inode: dict) -> bytes:
        size = inode["size"]
        if size == 0:
            return b""
        layout = inode["datalayout"]
        if layout == EROFS_INODE_FLAT_PLAIN:
            self.f.seek(inode["raw_blkaddr"] * self.block_size)
            data = self.f.read(size)
            if len(data) != size:
                raise EOFError(
                    f"truncated EROFS FLAT_PLAIN inode nid={inode['nid']}: "
                    f"expected {size} bytes, got {len(data)}"
                )
            return data
        if layout == EROFS_INODE_FLAT_INLINE:
            full_blocks = size // self.block_size
            tail = size % self.block_size
            out = bytearray()
            if full_blocks:
                want = full_blocks * self.block_size
                self.f.seek(inode["raw_blkaddr"] * self.block_size)
                chunk = self.f.read(want)
                if len(chunk) != want:
                    raise EOFError(
                        f"truncated EROFS FLAT_INLINE blocks nid={inode['nid']}: "
                        f"expected {want} bytes, got {len(chunk)}"
                    )
                out.extend(chunk)
            if tail:
                inline_off = inode["offset"] + inode["inode_size"] + inode["xattr_size"]
                self.f.seek(inline_off)
                chunk = self.f.read(tail)
                if len(chunk) != tail:
                    raise EOFError(
                        f"truncated EROFS FLAT_INLINE tail nid={inode['nid']}: "
                        f"expected {tail} bytes, got {len(chunk)}"
                    )
                out.extend(chunk)
            if len(out) != size:
                raise EOFError(
                    f"truncated EROFS FLAT_INLINE inode nid={inode['nid']}: "
                    f"expected {size} bytes, got {len(out)}"
                )
            return bytes(out)
        raise RuntimeError(f"EROFS compressed/chunked datalayout={layout} requires Linux kernel erofs mount")

    def list_dir(self, nid: int) -> list[tuple[str, int, int]]:
        inode = self._read_inode(nid)
        data = self.read_inode_bytes(inode)
        entries = []
        pos = 0
        while pos < len(data):
            blk = data[pos:pos + self.block_size]
            pos += self.block_size
            if len(blk) < 12:
                break
            _nid0, nameoff0, _ftype0, _rsv0 = struct.unpack_from("<QHBB", blk, 0)
            if nameoff0 < 12 or nameoff0 > len(blk) or nameoff0 % 12 != 0:
                break
            count = nameoff0 // 12
            dirents = [struct.unpack_from("<QHBB", blk, i * 12) for i in range(count)]
            for idx, (child_nid, nameoff, ftype, _rsv) in enumerate(dirents):
                end = dirents[idx + 1][1] if idx + 1 < count else len(blk)
                if nameoff > len(blk) or end > len(blk) or end <= nameoff:
                    continue
                raw_name = blk[nameoff:end].split(b"\x00", 1)[0]
                if not raw_name:
                    continue
                entries.append((raw_name.decode("utf-8", errors="replace"), child_nid, ftype))
        return entries

    def walk(self, nid: int | None = None, prefix: str = ""):
        if nid is None:
            nid = self.root_nid
        for name, child_nid, _ftype in self.list_dir(nid):
            if name in (".", ".."):
                continue
            rel = f"{prefix}/{name}" if prefix else name
            inode = self._read_inode(child_nid)
            ftype = stat.S_IFMT(inode["mode"])
            if ftype == stat.S_IFDIR:
                yield from self.walk(child_nid, rel)
            elif ftype == stat.S_IFREG:
                yield rel, inode


class Ext4RoReader:
    """Read-only ext4 reader accepting any seekable file-like object."""

    def __init__(self, f):
        self.f = f
        f.seek(1024)
        sb = f.read(1024)
        if len(sb) < 1024:
            raise ValueError("ext4 superblock truncated")
        magic = struct.unpack_from("<H", sb, 0x38)[0]
        if magic != 0xEF53:
            raise ValueError(f"not an ext4 image (magic={magic:#x})")
        self.log_block_size = struct.unpack_from("<I", sb, 0x18)[0]
        self.block_size = 1024 << self.log_block_size
        self.inodes_per_group = struct.unpack_from("<I", sb, 0x28)[0]
        self.inode_size = struct.unpack_from("<H", sb, 0x58)[0] or 128
        self.incompat = struct.unpack_from("<I", sb, 0x60)[0]
        self.desc_size = struct.unpack_from("<H", sb, 0xFE)[0] if (self.incompat & 0x80) else 32
        if self.desc_size < 32:
            self.desc_size = 32
        self.gdt_offset = 2048 if self.block_size == 1024 else self.block_size

    def read_block(self, blk: int) -> bytes:
        self.f.seek(blk * self.block_size)
        data = self.f.read(self.block_size)
        if len(data) != self.block_size:
            raise EOFError(
                f"truncated ext4 block {blk}: expected {self.block_size} bytes, got {len(data)}"
            )
        return data

    def read_inode(self, ino: int) -> bytes:
        if ino <= 0:
            raise ValueError(f"invalid ext4 inode number: {ino}")
        grp = (ino - 1) // self.inodes_per_group
        idx = (ino - 1) % self.inodes_per_group
        self.f.seek(self.gdt_offset + grp * self.desc_size)
        gd = self.f.read(self.desc_size)
        if len(gd) != self.desc_size:
            raise EOFError(
                f"truncated ext4 group descriptor {grp}: expected {self.desc_size} bytes, got {len(gd)}"
            )
        itable_lo = struct.unpack_from("<I", gd, 8)[0]
        itable_hi = struct.unpack_from("<I", gd, 40)[0] if self.desc_size >= 64 else 0
        itable = itable_lo | (itable_hi << 32)
        self.f.seek(itable * self.block_size + idx * self.inode_size)
        inode = self.f.read(self.inode_size)
        if len(inode) != self.inode_size:
            raise EOFError(
                f"truncated ext4 inode {ino}: expected {self.inode_size} bytes, got {len(inode)}"
            )
        return inode

    def inode_size_bytes(self, inode: bytes) -> int:
        lo = struct.unpack_from("<I", inode, 4)[0]
        hi = struct.unpack_from("<I", inode, 108)[0]
        return lo | (hi << 32)

    def inode_mode(self, inode: bytes) -> int:
        return struct.unpack_from("<H", inode, 0)[0]

    def _collect_extents(self, node: bytes) -> list[tuple[int, int, int]]:
        magic, entries, _max, depth = struct.unpack_from("<HHHH", node, 0)
        if magic != 0xF30A:
            raise ValueError(f"bad ext4 extent magic={magic:#x}")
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
        if size == 0:
            return b""
        flags = struct.unpack_from("<I", inode, 32)[0]
        if not (flags & 0x80000):
            raise ValueError("non-extent ext4 inode unsupported")
        extents = self._collect_extents(inode[40:100])
        if not extents:
            raise ValueError("non-empty ext4 inode has no extents")
        buf = bytearray(size)
        covered = 0
        for logical, length, phys in extents:
            if length == 0:
                continue
            for k in range(length):
                dst_off = (logical + k) * self.block_size
                if dst_off >= size:
                    break
                take = min(self.block_size, size - dst_off)
                if phys != 0:
                    chunk = self.read_block(phys + k)
                    if len(chunk) < take:
                        raise EOFError(
                            f"truncated ext4 extent block {phys + k}: expected {take} bytes, got {len(chunk)}"
                        )
                    buf[dst_off:dst_off + take] = chunk[:take]
                covered = max(covered, dst_off + take)
        if covered < size:
            raise EOFError(
                f"truncated ext4 extents: covered {covered} bytes < inode size {size}"
            )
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
        for name, child_ino, _ftype in self.list_dir(ino):
            if name in (".", ".."):
                continue
            rel = f"{prefix}/{name}" if prefix else name
            inode = self.read_inode(child_ino)
            mode = stat.S_IFMT(self.inode_mode(inode))
            if mode == stat.S_IFDIR:
                yield from self.walk(child_ino, rel)
            elif mode == stat.S_IFREG:
                yield rel, inode


def detect_fs_type(f) -> str:
    pos = f.tell()
    try:
        f.seek(1024)
        sb = f.read(1024)
        if len(sb) >= 4 and struct.unpack_from("<I", sb, 0)[0] == EROFS_SUPER_MAGIC_V1:
            return "erofs"
        if len(sb) >= 0x3A and struct.unpack_from("<H", sb, 0x38)[0] == 0xEF53:
            return "ext4"
        return "unknown"
    finally:
        f.seek(pos)


# ---------------------------------------------------------------------------
# Touch calibration (thp_config -> thp-calibration.json + 452B PTCHCAL1)
# ---------------------------------------------------------------------------
def _parse_int_list(raw: str) -> list[int]:
    return [int(tok, 0) for tok in re.split(r"[\s,;]+", raw.strip()) if tok]


def default_touch_calibration(vendor_id: int = -1, invert_y: bool | None = None) -> dict:
    """TOUCH-002 linear fallback calibration (present=False for touch_cal.bin)."""
    row_max = 21360
    col_max = 32000
    row_map = [int((i + 0.5) * (row_max / TOUCH_UNITS) / TOUCH_ROWS) for i in range(TOUCH_ROWS)]
    col_map = [int((i + 0.5) * (col_max / TOUCH_UNITS) / TOUCH_COLS) for i in range(TOUCH_COLS)]
    if invert_y is None:
        inv = True if vendor_id == VENDOR_BOE else (False if vendor_id == VENDOR_CSOT else True)
    else:
        inv = bool(invert_y)
    return {
        "schema": 1,
        "rows": TOUCH_ROWS,
        "columns": TOUCH_COLS,
        "units_per_pixel": TOUCH_UNITS,
        "project_vendor_id": vendor_id,
        "invert_y": inv,
        "present": False,
        "source": "TOUCH-002-fallback",
        "calibration": {
            "row_map": row_map,
            "column_map": col_map,
            "row_maximum": row_max,
            "column_maximum": col_max,
            "edge_base": 2700,
            "edge_size": 600,
            "edge_gain": 4350,
        },
    }


def parse_thp_config(text: str, panel_hint: str = "auto") -> dict:
    """Parse vendor thp_config INI/JSON into schema-1 calibration dict.

    Rule: project_vendor_id == 26 (BOE) -> invert_y = True unless explicitly overridden;
    project_vendor_id == 4 (CSOT) -> invert_y = False unless explicitly overridden.
    """
    stripped = text.strip()
    if stripped.startswith("{"):
        doc = json.loads(stripped)
        cal = doc.get("calibration", doc)
        vendor_id = int(doc.get("project_vendor_id", -1))
        inv = doc.get("invert_y")
        if inv is None:
            inv = True if vendor_id == VENDOR_BOE else False
        return {
            "schema": 1,
            "rows": TOUCH_ROWS,
            "columns": TOUCH_COLS,
            "units_per_pixel": TOUCH_UNITS,
            "project_vendor_id": vendor_id,
            "invert_y": bool(inv),
            "present": True,
            "source": "thp_config.json",
            "calibration": {
                "row_map": [int(x) for x in cal["row_map"]],
                "column_map": [int(x) for x in cal["column_map"]],
                "row_maximum": int(cal["row_maximum"]),
                "column_maximum": int(cal["column_maximum"]),
                "edge_base": int(cal["edge_base"]),
                "edge_size": int(cal["edge_size"]),
                "edge_gain": int(cal["edge_gain"]),
            },
        }

    # Parse INI (with or without [section] headers)
    kv: dict[str, str] = {}
    cp = configparser.ConfigParser(interpolation=None, strict=False)
    try:
        cp.read_string(text if "[" in text else "[thp]\n" + text)
        for sec in cp.sections():
            for k, v in cp.items(sec):
                kv[k.strip().lower()] = v.strip()
    except configparser.Error:
        pass
    for line in text.splitlines():
        line = line.split("#", 1)[0].split(";", 1)[0].strip()
        if "=" in line:
            k, v = line.split("=", 1)
            kv.setdefault(k.strip().lower(), v.strip())

    vendor_id = -1
    for key in ("project_vendor_id", "vendor_id", "panel_vendor_id"):
        if key in kv:
            vendor_id = int(kv[key], 0)
            break
    if vendor_id < 0:
        if panel_hint == "boe":
            vendor_id = VENDOR_BOE
        elif panel_hint == "csot":
            vendor_id = VENDOR_CSOT

    def get_int(keys, default=None):
        for k in keys:
            if k in kv:
                return int(kv[k], 0)
        return default

    row_map = []
    for key in ("row_map", "rx_map", "y_map"):
        if key in kv:
            row_map = _parse_int_list(kv[key])
            break
    col_map = []
    for key in ("column_map", "col_map", "tx_map", "x_map"):
        if key in kv:
            col_map = _parse_int_list(kv[key])
            break

    if len(row_map) != TOUCH_ROWS or len(col_map) != TOUCH_COLS:
        fb = default_touch_calibration(vendor_id)
        if len(row_map) != TOUCH_ROWS:
            row_map = fb["calibration"]["row_map"]
        if len(col_map) != TOUCH_COLS:
            col_map = fb["calibration"]["column_map"]

    row_max = get_int(("row_maximum", "row_max", "y_max"), 21360)
    col_max = get_int(("column_maximum", "col_maximum", "col_max", "x_max"), 32000)
    edge_base = get_int(("edge_base",), 2700)
    edge_size = get_int(("edge_size",), 600)
    edge_gain = get_int(("edge_gain",), 4350)

    if "invert_y" in kv:
        inv_raw = kv["invert_y"].strip().lower()
        invert_y = inv_raw in ("1", "true", "yes")
    elif vendor_id == VENDOR_BOE:
        invert_y = True
    elif vendor_id == VENDOR_CSOT:
        invert_y = False
    else:
        invert_y = (panel_hint == "boe")

    return {
        "schema": 1,
        "rows": TOUCH_ROWS,
        "columns": TOUCH_COLS,
        "units_per_pixel": TOUCH_UNITS,
        "project_vendor_id": vendor_id,
        "invert_y": bool(invert_y),
        "present": True,
        "source": "thp_config.ini",
        "calibration": {
            "row_map": row_map,
            "column_map": col_map,
            "row_maximum": row_max,
            "column_maximum": col_max,
            "edge_base": edge_base,
            "edge_size": edge_size,
            "edge_gain": edge_gain,
        },
    }


def pack_touch_cal_bin(cal_doc: dict, invert_y_override: int = -1) -> bytes:
    """Pack calibration dict into exact 452-byte PTCHCAL1 struct with IEEE CRC32."""
    cal = cal_doc["calibration"]
    row_map = [int(v) for v in cal["row_map"]]
    col_map = [int(v) for v in cal["column_map"]]
    if len(row_map) != TOUCH_ROWS or len(col_map) != TOUCH_COLS:
        raise ValueError(f"expected {TOUCH_ROWS}x{TOUCH_COLS} electrode maps")
    present_flag = 1 if cal_doc.get("present", True) else 0
    vendor_id = int(cal_doc.get("project_vendor_id", -1))
    inv_y = cal_doc.get("invert_y")
    inv_val = -1 if inv_y is None else (1 if inv_y else 0)
    body = struct.pack(
        "<8sII40i60i8i",
        PTCHCAL_MAGIC,
        1,
        present_flag,
        *row_map,
        *col_map,
        int(cal["row_maximum"]),
        int(cal["column_maximum"]),
        int(cal["edge_base"]),
        int(cal["edge_size"]),
        int(cal["edge_gain"]),
        vendor_id,
        inv_val,
        int(invert_y_override),
    )
    assert len(body) == 448
    crc = zlib.crc32(body) & 0xFFFFFFFF
    blob = body + struct.pack("<I", crc)
    assert len(blob) == 452
    return blob


def write_touch_calibration_outputs(cal_doc: dict, out_dir: Path) -> tuple[Path, Path]:
    out_dir.mkdir(parents=True, exist_ok=True)
    json_path = out_dir / "thp-calibration.json"
    bin_path = out_dir / "touch_cal.bin"
    json_payload = {
        "schema": 1,
        "rows": TOUCH_ROWS,
        "columns": TOUCH_COLS,
        "units_per_pixel": TOUCH_UNITS,
        "project_vendor_id": cal_doc["project_vendor_id"],
        "invert_y": bool(cal_doc["invert_y"]),
        "present": bool(cal_doc.get("present", True)),
        "source": cal_doc.get("source", "thp_config"),
        "calibration": cal_doc["calibration"],
    }
    json_path.write_text(json.dumps(json_payload, indent=2) + "\n")
    bin_path.write_bytes(pack_touch_cal_bin(cal_doc))
    return json_path, bin_path


# ---------------------------------------------------------------------------
# Partition extractors (super, dsp_a, persist)
# ---------------------------------------------------------------------------
def _copy_if_matched(rel: str, data: bytes, fw_root: Path, extracted: list[str], thp_configs: dict[str, str]):
    low = rel.lower()
    base = os.path.basename(low)
    if base in WANTED_FIRMWARE:
        kext, fname = WANTED_FIRMWARE[base]
        dst = fw_root / kext / fname
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(data)
        extracted.append(f"{kext}/{fname}")
        return
    if "ath12k" in low or base.startswith("bdwlan"):
        idx = low.find("ath12k/")
        sub = rel[idx:] if idx >= 0 else f"ath12k/{os.path.basename(rel)}"
        dst = fw_root / sub
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(data)
        extracted.append(sub)
        return
    if "thp_config" in base or ("thp" in base and "cal" in base and base.endswith((".ini", ".json"))):
        thp_configs[rel] = data.decode("utf-8", errors="replace")


def _extract_fs_reader(reader, fw_root: Path, extracted: list[str], thp_configs: dict[str, str]):
    if isinstance(reader, ErofsReader):
        for rel, inode in reader.walk():
            data = reader.read_inode_bytes(inode)
            _copy_if_matched(rel, data, fw_root, extracted, thp_configs)
    else:
        for rel, inode in reader.walk():
            data = reader.read_file_bytes(inode)
            _copy_if_matched(rel, data, fw_root, extracted, thp_configs)


def _extract_mounted_tree(mount_dir: Path, fw_root: Path, extracted: list[str], thp_configs: dict[str, str]):
    for p in sorted(mount_dir.rglob("*")):
        if not p.is_file() or p.is_symlink():
            continue
        rel = p.relative_to(mount_dir).as_posix()
        _copy_if_matched(rel, p.read_bytes(), fw_root, extracted, thp_configs)


def _try_linux_mount_erofs(super_path: Path, part_info: dict, fw_root: Path, extracted: list[str], thp_configs: dict[str, str]) -> bool:
    """Fallback on Linux when EROFS uses LZ4/LZMA compressed extents."""
    if sys.platform != "linux" or os.geteuid() != 0:
        return False
    extents = [e for e in part_info["extents"] if e["target_type"] == LP_TARGET_TYPE_LINEAR]
    if len(extents) != 1:
        return False
    losetup = shutil.which("losetup")
    mount = shutil.which("mount")
    umount = shutil.which("umount")
    if not (losetup and mount and umount):
        return False
    ext = extents[0]
    with tempfile.TemporaryDirectory(prefix="piano-erofs-") as mnt:
        loop_res = subprocess.run(
            [losetup, "--find", "--show", "--read-only", "--offset", str(ext["byte_offset"]),
             "--sizelimit", str(ext["byte_length"]), str(super_path)],
            capture_output=True, text=True,
        )
        if loop_res.returncode != 0:
            return False
        loop_dev = loop_res.stdout.strip()
        try:
            mnt_res = subprocess.run([mount, "-t", "erofs", "-o", "ro", loop_dev, mnt], capture_output=True, text=True)
            if mnt_res.returncode != 0:
                return False
            try:
                _extract_mounted_tree(Path(mnt), fw_root, extracted, thp_configs)
                return True
            finally:
                subprocess.run([umount, mnt], check=False)
        finally:
            subprocess.run([losetup, "-d", loop_dev], check=False)


def extract_super(super_path: Path, out_dir: Path, slot: str = "a", panel: str = "auto") -> dict:
    ensure_blockdev_ro(super_path)
    fw_root = out_dir / "firmware"
    fw_root.mkdir(parents=True, exist_ok=True)
    extracted: list[str] = []
    thp_configs: dict[str, str] = {}
    parsed_parts: list[str] = []

    with open_ro(super_path) as f:
        meta = parse_liblp(f, slot=slot)
        targets = [f"odm_{meta['slot']}", f"vendor_{meta['slot']}"]
        for pname in targets:
            pinfo = meta["partitions"].get(pname)
            if not pinfo or not pinfo["extents"]:
                continue
            parsed_parts.append(pname)
            reader_view = ExtentReader(f, pinfo["extents"])
            fs_type = detect_fs_type(reader_view)
            if fs_type == "erofs":
                try:
                    _extract_fs_reader(ErofsReader(reader_view), fw_root, extracted, thp_configs)
                except RuntimeError:
                    if not _try_linux_mount_erofs(super_path, pinfo, fw_root, extracted, thp_configs):
                        raise
            elif fs_type == "ext4":
                _extract_fs_reader(Ext4RoReader(reader_view), fw_root, extracted, thp_configs)

    # Choose thp_config matching panel hint if multiple exist
    chosen_cfg = None
    if thp_configs:
        for rel, body in sorted(thp_configs.items()):
            if panel != "auto" and panel in rel.lower():
                chosen_cfg = body
                break
        if chosen_cfg is None:
            # Prefer BOE config when available on auto
            for rel, body in sorted(thp_configs.items()):
                if "boe" in rel.lower():
                    chosen_cfg = body
                    break
        if chosen_cfg is None:
            chosen_cfg = next(iter(thp_configs.values()))
        cal_doc = parse_thp_config(chosen_cfg, panel_hint=panel)
    else:
        hint_vendor = VENDOR_BOE if panel == "boe" else (VENDOR_CSOT if panel == "csot" else -1)
        cal_doc = default_touch_calibration(vendor_id=hint_vendor)

    json_path, bin_path = write_touch_calibration_outputs(cal_doc, out_dir)
    return {
        "slot": meta["slot"],
        "partitions": parsed_parts,
        "firmware_files": sorted(set(extracted)),
        "thp_calibration_json": str(json_path),
        "touch_cal_bin": str(bin_path),
        "touch_cal_bytes": bin_path.stat().st_size,
        "project_vendor_id": cal_doc["project_vendor_id"],
        "invert_y": cal_doc["invert_y"],
        "calibration_present": cal_doc.get("present", False),
    }


def extract_dsp(dsp_path: Path, out_dir: Path) -> dict:
    """Extract CDSP runtime files from dsp_a using tooling/cdsp-npu/extract_dsp_ext4.py."""
    ensure_blockdev_ro(dsp_path)
    dsp_out = out_dir / "dsp"
    dsp_out.mkdir(parents=True, exist_ok=True)
    helper = Path(__file__).resolve().parents[2] / "tooling/cdsp-npu/extract_dsp_ext4.py"
    if helper.is_file():
        spec = importlib.util.spec_from_file_location("piano_extract_dsp_ext4", helper)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        reader = mod.Ext4Reader(str(dsp_path))
        found = {}
        for rel, _ino, inode in reader.walk():
            base = os.path.basename(rel)
            if base in CDSP_FILES and ("cdsp" in rel.lower() or base not in found):
                data = reader.read_file_bytes(inode)
                dst = dsp_out / base
                dst.write_bytes(data)
                os.chmod(dst, 0o644)
                found[base] = len(data)
        reader.f.close()
    else:
        found = {}
        with open_ro(dsp_path) as f:
            reader = Ext4RoReader(f)
            for rel, inode in reader.walk():
                base = os.path.basename(rel)
                if base in CDSP_FILES and ("cdsp" in rel.lower() or base not in found):
                    data = reader.read_file_bytes(inode)
                    dst = dsp_out / base
                    dst.write_bytes(data)
                    os.chmod(dst, 0o644)
                    found[base] = len(data)
    return {"files": sorted(found.keys()), "bytes": found, "out_dir": str(dsp_out)}


def _extract_macs_from_bytes(data: bytes) -> list[str]:
    macs = []
    for m in MAC_RE.finditer(data):
        norm = m.group(0).decode("ascii").replace("-", ":").lower()
        if norm not in ("00:00:00:00:00:00", "ff:ff:ff:ff:ff:ff"):
            macs.append(norm)
    if not macs:
        for m in MAC_HEX12_RE.finditer(data):
            raw = m.group(1).decode("ascii").lower()
            if raw not in ("000000000000", "ffffffffffff"):
                macs.append(":".join(raw[i:i + 2] for i in range(0, 12, 2)))
    return list(dict.fromkeys(macs))


def extract_persist(persist_path: Path, out_dir: Path) -> dict:
    """Strictly RO persist extraction (sensor registry + redacted MAC file)."""
    ensure_blockdev_ro(persist_path)
    persist_out = out_dir / "persist"
    reg_out = persist_out / "sensors" / "registry"
    reg_out.mkdir(parents=True, exist_ok=True)

    registry_count = 0
    wifi_macs: list[str] = []
    bt_macs: list[str] = []

    def handle_entry(rel: str, data: bytes):
        nonlocal registry_count
        low = rel.lower().lstrip("/")
        if low.startswith("sensors/registry/") or "/sensors/registry/" in low:
            sub = low.split("sensors/registry/", 1)[1]
            dst = reg_out / sub
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(data)
            os.chmod(dst, 0o600)
            registry_count += 1
        base = os.path.basename(low)
        if any(tok in base for tok in ("wlan_mac", "wifi_mac", "qca_mac", "macaddr")):
            wifi_macs.extend(_extract_macs_from_bytes(data))
        elif any(tok in base for tok in ("bdaddr", "bt_nv", "bt_mac", "bluetooth")):
            bt_macs.extend(_extract_macs_from_bytes(data))

    mounted = False
    if sys.platform == "linux" and os.geteuid() == 0:
        st = Path(persist_path).stat()
        if stat.S_ISBLK(st.st_mode):
            mount = shutil.which("mount")
            umount = shutil.which("umount")
            if mount and umount:
                with tempfile.TemporaryDirectory(prefix="piano-persist-") as mnt:
                    res = subprocess.run([mount, "-t", "ext4", "-o", "ro,noload", str(persist_path), mnt],
                                         capture_output=True, text=True)
                    if res.returncode == 0:
                        mounted = True
                        try:
                            for p in sorted(Path(mnt).rglob("*")):
                                if p.is_file() and not p.is_symlink():
                                    handle_entry(p.relative_to(mnt).as_posix(), p.read_bytes())
                        finally:
                            subprocess.run([umount, mnt], check=False)

    if not mounted:
        with open_ro(persist_path) as f:
            reader = Ext4RoReader(f)
            for rel, inode in reader.walk():
                handle_entry(rel, reader.read_file_bytes(inode))

    macs_path = persist_out / "macs.json"
    macs_doc = {
        "wifi_macs": list(dict.fromkeys(wifi_macs)),
        "bt_macs": list(dict.fromkeys(bt_macs)),
    }
    fd = os.open(str(macs_path), os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as fh:
        json.dump(macs_doc, fh, indent=2)
        fh.write("\n")

    # Never log plaintext MAC addresses — only return counts!
    return {
        "registry_files": registry_count,
        "wifi_mac_count": len(macs_doc["wifi_macs"]),
        "bt_mac_count": len(macs_doc["bt_macs"]),
        "macs_file": str(macs_path),
    }


def _default_part(name: str) -> Path | None:
    p = Path("/dev/disk/by-partlabel") / name
    return p if p.exists() else None


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--super", dest="super_img", type=Path, help="path to super partition or image")
    ap.add_argument("--dsp", dest="dsp_img", type=Path, help="path to dsp_a partition or image")
    ap.add_argument("--persist", dest="persist_img", type=Path, help="path to persist partition or image")
    ap.add_argument("--out", type=Path, default=Path("/run/piano"), help="output runtime directory (default /run/piano)")
    ap.add_argument("--slot", choices=("a", "b"), default="a", help="super slot to extract (default a)")
    ap.add_argument("--panel", choices=("auto", "boe", "csot"), default="auto")
    ap.add_argument("--dry-run", action="store_true", help="validate targets without writing files")
    ap.add_argument("--json", action="store_true", help="print redacted JSON summary")
    args = ap.parse_args(argv)

    super_p = args.super_img or _default_part("super")
    dsp_p = args.dsp_img or _default_part(f"dsp_{args.slot}")
    persist_p = args.persist_img or _default_part("persist")

    if args.dry_run:
        summary = {
            "dry_run": True,
            "super": str(super_p) if super_p else None,
            "dsp": str(dsp_p) if dsp_p else None,
            "persist": str(persist_p) if persist_p else None,
            "out": str(args.out),
            "slot": args.slot,
        }
        print(json.dumps(summary, indent=2))
        return 0

    args.out.mkdir(parents=True, exist_ok=True)
    report: dict = {"slot": args.slot, "out": str(args.out)}
    if super_p and super_p.exists():
        report["super"] = extract_super(super_p, args.out, slot=args.slot, panel=args.panel)
    else:
        # Ensure TOUCH-002 fallback calibration exists even without super
        cal_doc = default_touch_calibration()
        jp, bp = write_touch_calibration_outputs(cal_doc, args.out)
        report["super"] = {
            "skipped": True,
            "thp_calibration_json": str(jp),
            "touch_cal_bin": str(bp),
            "calibration_present": False,
        }
    if dsp_p and dsp_p.exists():
        report["dsp"] = extract_dsp(dsp_p, args.out)
    if persist_p and persist_p.exists():
        report["persist"] = extract_persist(persist_p, args.out)

    manifest = args.out / "extract-manifest.json"
    manifest.write_text(json.dumps(report, indent=2) + "\n")
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        fw_n = len(report.get("super", {}).get("firmware_files", []))
        dsp_n = len(report.get("dsp", {}).get("files", []))
        reg_n = report.get("persist", {}).get("registry_files", 0)
        print(f"extract-stock: slot={args.slot} fw={fw_n} dsp={dsp_n} persist_reg={reg_n} (macs redacted)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
