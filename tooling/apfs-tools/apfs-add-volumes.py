#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Adapted from Droid-VM/macOS-DroidVM and yzddmr6/onepluspad-2pro-macos (image/apfs-tools/scripts/apfs-add-volumes.py)
# with Windows (#37) & protected-partition hard guards and Volume Group helpers for Xiaomi Pad 8 Pro (piano).
"""Add/link APFS Volume Group volumes (PianoSystem [S] + Data [D]) in an offline container image.

  apfs-add-volumes.py info CONTAINER
  apfs-add-volumes.py add CONTAINER [--mkapfs PATH] [--apfsck PATH] [--grow-to BYTES] [--group-with INDEX] VOLUME...

Safety:
  - Refuses protected partitions (`windows` #37 / Microsoft Basic Data / ESP / Android / Linux),
    matching `tooling/linux/gpt-layout.py`.
  - Refuses raw block devices (`/dev/*`) unless `--confirm-tablet` is explicitly supplied.
  - Commits real APFS checkpoints using `mkapfs`-created volumes when operating on real APFS
    containers (`nx_xp_desc_blocks > 0`) and recomputes Fletcher-64 (`obj_phys_t.o_cksum`) checksums.
  - Runs `apfsck` unconditionally after mutating the container and fails closed if missing or non-zero.
"""
from __future__ import annotations

import argparse
import bisect
import importlib.util
import operator
import os
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import uuid
from pathlib import Path

HERE = Path(__file__).resolve().parent

NX_MAGIC = 0x4253584E  # 'NXSB'
APFS_MAGIC = 0x42535041  # 'APSB'
OBJ_TYPE_NX_SUPERBLOCK = 0x80000001
OBJ_TYPE_FS_SUPERBLOCK = 0x4000000D

APFS_FEATURE_VOLGRP_SYSTEM_INO_SPACE = 0x00000010
APFS_VOL_ROLE_SYSTEM = 0x0001
APFS_VOL_ROLE_DATA = 0x0040

OBJECT_TYPE_BTREE = 0x00000002
OBJECT_TYPE_NXSB = 0x1
OBJECT_TYPE_CIB = 0x7
OBJECT_TYPE_OMAP = 0x0000000B
OBJECT_TYPE_CHECKPOINT_MAP = 0xC
OBJECT_TYPE_FS = 0xD
OBJECT_TYPE_FSTREE = 0x0000000E
OBJECT_TYPE_BLOCKREFTREE = 0x0000000F
OBJECT_TYPE_SNAPMETATREE = 0x00000010
OBJ_PHYSICAL = 0x40000000
BTNODE_ROOT = 0x0001
BTNODE_LEAF = 0x0002
BTNODE_FIXED_KV_SIZE = 0x0004
BTNODE_HASHED = 0x0008
BTNODE_NOHEADER = 0x0010

APFS_FS_UNENCRYPTED = 1
OBJ_ID_MASK, TYPE_SHIFT = (1 << 60) - 1, 60
APFS_TYPE_EXTENT, APFS_TYPE_FILE_EXTENT = 2, 8
EXTENT_LEN_MASK = (1 << 56) - 1
CHECKPOINT_MAP_LAST = 1
CPM_ENTRY = 40

APSB_FS_INDEX, APSB_FEATURES, APSB_INCOMPAT, APSB_ALLOC = 36, 40, 56, 88
APSB_OMAP, APSB_ROOT_TREE, APSB_EXTENTREF, APSB_SNAP_META = 128, 136, 144, 152
APSB_SNAPSHOTS, APSB_UUID, APSB_FS_FLAGS, APSB_NAME, APSB_ROLE, APSB_GROUP = 216, 240, 264, 704, 964, 1008
APSB_UNSUPPORTED = {
    976: "er_state_oid",
    1000: "snap_meta_ext_oid",
    1024: "integrity_meta_oid",
    1032: "fext_tree_oid",
    1048: "pfkur_tree_oid",
}
NX_NEXT_OID, NX_NEXT_XID, NX_DESC_BLOCKS, NX_DESC_BASE, NX_DESC_NEXT = 88, 96, 104, 112, 128
NX_SPACEMAN, NX_OMAP, NX_REAPER, NX_MAX_FS, NX_FS_OID = 152, 160, 168, 180, 184
SM_PER_CHUNK, SM_DEV_FREE, SM_DEV_ADDR, SM_IP_COUNT, SM_IP_BM_SIZE, SM_IP_BM_BASE = 36, 72, 80, 152, 160, 168
SM_IP_FREE_HEAD, SM_IP_XID_OFFSET, SM_IP_BITMAP_OFFSET, SM_IP_FREE_NEXT_OFFSET = 320, 324, 328, 332
IP_BM_INDEX_INVALID = 0xFFFF

ROLES = {
    "S": 0x1, "U": 0x2, "R": 0x4, "V": 0x8, "B": 0x10, "I": 0x20,
    "D": 0x40, "E": 0xC0, "X": 0x100, "H": 0x140, "T": 0x180, "Y": 0x240,
}
ROLE_NAMES = {v: k for k, v in ROLES.items()}

PAGE = 4096
FLETCHER = 0xFFFFFFFF
WEIGHTS = range(PAGE // 4 - 2, 0, -1)

WINDOWS_TYPE_GUIDS = frozenset({
    "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7",  # Microsoft Basic Data (Windows #37)
    "E3C9E316-0B5C-4DB8-817D-F92DF00215AE",  # Microsoft Reserved
    "DE94BBA4-06D1-4D40-A16A-BFD50179D6AC",  # Windows Recovery
})
FORBIDDEN_EXACT = frozenset({
    "windows", "esp", "macos_esp", "linux_rootfs", "linux_data",
    "userdata", "super", "metadata", "misc", "persist", "modem", "fsc", "fsg",
})
FORBIDDEN_PREFIXES = (
    "boot_", "init_boot_", "vendor_boot_", "dtbo_", "vbmeta_", "abl_",
    "xbl_", "tz_", "hyp_", "devcfg_", "aop_", "modem_", "bluetooth_", "dsp_",
    "win",
)


def _load_grow():
    spec = importlib.util.spec_from_file_location("grow_data_store", HERE / "grow-data-store.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def is_protected_partition(name: str, type_guid: str = "") -> bool:
    low = (name or "").strip().lower()
    if low in FORBIDDEN_EXACT:
        return True
    if any(low.startswith(p) for p in FORBIDDEN_PREFIXES):
        return True
    if (type_guid or "").strip().upper() in WINDOWS_TYPE_GUIDS:
        return True
    return False


def u64(data: bytes | bytearray, offset: int) -> int:
    return struct.unpack_from("<Q", data, offset)[0]


def checksum(data: bytes | bytearray) -> bytes:
    """Fletcher-64 checksum of a 4 KiB APFS block over `data[8:]`."""
    words = memoryview(bytes(data[8:])).cast("I")
    low = sum(words) % FLETCHER
    high = sum(map(operator.mul, words, WEIGHTS)) % FLETCHER
    c0 = FLETCHER - (low + high) % FLETCHER
    return struct.pack("<II", c0, FLETCHER - (low + c0) % FLETCHER)


def seal(data: bytearray) -> bytearray:
    data[:8] = checksum(data)
    return data


def fletcher64_apfs(block: bytes) -> int:
    """Compute the APFS `obj_phys_t.o_cksum` (Fletcher-64 over `block[8:]` mod 0xffffffff)."""
    if len(block) < 32 or len(block) % 4 != 0:
        raise ValueError(f"invalid APFS block length {len(block)}")
    mod = 0xFFFFFFFF
    sum1 = 0
    sum2 = 0
    for (word,) in struct.iter_unpack("<I", block[8:]):
        sum1 = (sum1 + word) % mod
        sum2 = (sum2 + sum1) % mod
    chk2 = mod - ((sum1 + sum2) % mod)
    chk1 = mod - ((sum1 + chk2) % mod)
    return (chk1 << 32) | chk2


def verify_apfs_block_cksum(block: bytes) -> bool:
    """Verify an APFS metadata block's `o_cksum` against `fletcher64_apfs`."""
    if len(block) < 32 or len(block) % 4 != 0:
        return False
    (stored,) = struct.unpack_from("<Q", block, 0)
    return stored == fletcher64_apfs(block)


def stamp_apfs_cksum(block: bytearray) -> bytes:
    """Update `o_cksum` at offset 0 of `block` in place and return `bytes(block)`."""
    cksum = fletcher64_apfs(bytes(block))
    struct.pack_into("<Q", block, 0, cksum)
    return bytes(block)


def parse_nx_superblock(block: bytes) -> dict:
    """Parse key fields of `nx_superblock_t` (`NXSB` at `0x20`)."""
    if len(block) < 0x100:
        raise ValueError("NXSB block truncated")
    cksum, oid, xid, otype, subtype = struct.unpack_from("<QQQII", block, 0)
    magic, block_size = struct.unpack_from("<II", block, 0x20)
    block_count = struct.unpack_from("<Q", block, 0x28)[0]
    if magic != NX_MAGIC:
        raise ValueError(f"expected NXSB magic {NX_MAGIC:#x}, got {magic:#x}")
    nx_uuid = uuid.UUID(bytes=block[0x48:0x58])
    next_oid, next_xid = struct.unpack_from("<QQ", block, 0x58)
    desc_blocks, data_blocks = struct.unpack_from("<II", block, NX_DESC_BLOCKS)
    max_fs = struct.unpack_from("<I", block, 0xB0)[0]
    fs_oids = [
        oid_val
        for oid_val in struct.unpack_from(f"<{min(max_fs or 100, 100)}Q", block, 0xB8)
        if oid_val != 0
    ]
    return {
        "cksum": cksum,
        "cksum_valid": verify_apfs_block_cksum(block),
        "oid": oid,
        "xid": xid,
        "otype": otype,
        "subtype": subtype,
        "magic": magic,
        "block_size": block_size,
        "block_count": block_count,
        "uuid": str(nx_uuid),
        "next_oid": next_oid,
        "next_xid": next_xid,
        "desc_blocks": desc_blocks,
        "data_blocks": data_blocks,
        "max_fs": max_fs,
        "fs_oids": fs_oids,
    }


def parse_apfs_volume(block: bytes) -> dict:
    """Parse key fields of `apfs_superblock_t` (`APSB` at `0x20`)."""
    if len(block) < 0x400:
        raise ValueError("APSB block truncated")
    cksum, oid, xid, otype, subtype = struct.unpack_from("<QQQII", block, 0)
    magic, fs_index, features, ro_compat, incompat = struct.unpack_from("<IIQQQ", block, 0x20)
    if magic != APFS_MAGIC:
        raise ValueError(f"expected APSB magic {APFS_MAGIC:#x}, got {magic:#x}")
    vol_uuid = uuid.UUID(bytes=block[0xF0:0x100])
    (
        root_tree_type,
        extentref_tree_type,
        snap_meta_tree_type,
        omap_oid,
        root_tree_oid,
        extentref_tree_oid,
        snap_meta_tree_oid,
    ) = struct.unpack_from("<IIIQQQQ", block, 0x74)
    fs_flags = struct.unpack_from("<Q", block, 0x108)[0]
    raw_name = block[0x2C0:0x3C0].split(b"\x00", 1)[0]
    volname = raw_name.decode("utf-8", errors="replace")
    role = struct.unpack_from("<H", block, 0x3C4)[0]
    vg_uuid = uuid.UUID(bytes=block[0x3F0:0x400])
    return {
        "cksum": cksum,
        "cksum_valid": verify_apfs_block_cksum(block),
        "oid": oid,
        "xid": xid,
        "fs_index": fs_index,
        "features": features,
        "ro_compat": ro_compat,
        "incompat": incompat,
        "root_tree_type": root_tree_type,
        "extentref_tree_type": extentref_tree_type,
        "snap_meta_tree_type": snap_meta_tree_type,
        "omap_oid": omap_oid,
        "root_tree_oid": root_tree_oid,
        "extentref_tree_oid": extentref_tree_oid,
        "snap_meta_tree_oid": snap_meta_tree_oid,
        "vol_uuid": str(vol_uuid),
        "fs_flags": fs_flags,
        "volname": volname,
        "role": role,
        "volgroup_id": str(vg_uuid),
    }


def scan_apsb_blocks(fp, block_size: int, total_blocks: int, fs_oids: list[int]) -> list[tuple[int, dict]]:
    """Locate valid `APSB` volume superblock blocks in an offline container image."""
    found: dict[int, tuple[int, dict]] = {}
    scan_limit = min(total_blocks, 4096)
    oid_set = set(fs_oids)
    for blk in range(1, scan_limit):
        fp.seek(blk * block_size)
        buf = fp.read(block_size)
        if len(buf) < block_size:
            break
        if len(buf) >= 0x400 and struct.unpack_from("<I", buf, 0x20)[0] == APFS_MAGIC:
            info = parse_apfs_volume(buf)
            if not info["cksum_valid"]:
                continue
            if oid_set and info["oid"] not in oid_set:
                continue
            prev = found.get(info["oid"])
            if prev is None or info["xid"] >= prev[1]["xid"]:
                found[info["oid"]] = (blk, info)
    ordered = []
    for oid in fs_oids:
        if oid in found:
            ordered.append(found.pop(oid))
    ordered.extend(sorted(found.values(), key=lambda x: x[0]))
    return ordered


def _guard_target(target: Path, partition_name: str, type_guid: str, confirm_tablet: bool) -> None:
    if is_protected_partition(partition_name, type_guid):
        raise SystemExit(
            f"REFUSED: partition {partition_name!r} ({type_guid or 'no-guid'}) is protected "
            "(windows #37 and Android/Linux/ESP partitions may never be modified)"
        )
    if not target.exists():
        raise SystemExit(f"missing container target: {target}")
    mode = target.stat().st_mode
    is_blk = stat.S_ISBLK(mode) or str(target).startswith("/dev/")
    if is_blk and not confirm_tablet:
        raise SystemExit(
            f"REFUSED: {target} is a block device; pass --confirm-tablet only with explicit authorization"
        )
    if partition_name == "" and not is_blk:
        with target.open("rb") as fp:
            sec0 = fp.read(4096)
        if len(sec0) >= 0x24 and struct.unpack_from("<I", sec0, 0x20)[0] != NX_MAGIC:
            if len(sec0) >= 520 and sec0[512:520] == b"EFI PART":
                raise SystemExit(
                    f"REFUSED: {target} looks like a full GPT disk image rather than the macos APFS container slice"
                )


def find_apfsck(explicit: Path | None) -> Path:
    if explicit is not None:
        if not explicit.is_file() or not os.access(explicit, os.X_OK):
            raise SystemExit(f"apfsck binary not executable: {explicit}")
        return explicit
    which = shutil.which("apfsck")
    if which:
        return Path(which)
    repo_out = Path(__file__).resolve().parents[2] / "out/apfs-tools/bin/apfsck"
    if repo_out.is_file() and os.access(repo_out, os.X_OK):
        return repo_out
    raise SystemExit(
        "apfsck is required to verify the APFS container after Volume Group updates "
        "(build with tooling/apfs-tools/build-apfsprogs.sh or pass --apfsck <path>)"
    )


def find_mkapfs(explicit: Path | None) -> Path:
    if explicit is not None:
        if not explicit.is_file() or not os.access(explicit, os.X_OK):
            raise SystemExit(f"mkapfs binary not executable: {explicit}")
        return explicit
    which = shutil.which("mkapfs")
    if which:
        return Path(which)
    for cand in (
        Path(__file__).resolve().parents[2] / "out/apfs-tools/bin/mkapfs",
        Path("/usr/sbin/mkapfs"),
        Path("/sbin/mkapfs"),
    ):
        if cand.is_file() and os.access(cand, os.X_OK):
            return cand
    raise SystemExit(
        "mkapfs is required to create empty APFS volumes "
        "(build with tooling/apfs-tools/build-apfsprogs.sh or pass --mkapfs <path>)"
    )


# ---------- Genuine APFS checkpoint / transaction engine ----------


class Blocks:
    """Blocks of an offline APFS container backed by `Image`."""

    def __init__(self, image):
        self.image = image

    def read(self, numbers):
        return {n: bytes(self.image.map[n * PAGE:(n + 1) * PAGE]) for n in numbers}

    def data(self, start, count):
        return self.image.map[start * PAGE:(start + count) * PAGE]


def object_block(data, number, kind=None):
    data = bytearray(data)
    if checksum(data) != data[:8]:
        raise SystemExit(f"checksum mismatch at block {number}")
    if kind is not None and struct.unpack_from("<I", data, 24)[0] & 0xFFFF != kind:
        raise SystemExit(f"block {number}: not object type {kind:#x}")
    return data


def records(node, fixed):
    flags, level, count = struct.unpack_from("<HHI", node, 32)
    toc_off, toc_len = struct.unpack_from("<HH", node, 40)
    keys = 56 + toc_off + toc_len
    values = PAGE - 40 if flags & BTNODE_ROOT else PAGE
    result = []
    for index in range(count):
        if flags & BTNODE_FIXED_KV_SIZE:
            k, v = struct.unpack_from("<HH", node, 56 + toc_off + 4 * index)
            kl, vl = fixed[0], fixed[1] if level == 0 else 8
        else:
            k, kl, v, vl = struct.unpack_from("<HHHH", node, 56 + toc_off + 8 * index)
        result.append((keys + k, kl, values - v, vl))
    return result


class Node:
    def __init__(self, name, block, data, fixed):
        self.name, self.block, self.data = name, block, data
        self.level = struct.unpack_from("<H", data, 34)[0]
        self.records = records(data, fixed)


def read_tree(source, root, omap=None):
    nodes, names, fixed = [], [root], None
    while names:
        blocks = [omap[n] if omap is not None else n for n in names]
        data = source.read(blocks)
        below = []
        for name, block in zip(names, blocks):
            node = object_block(data[block], block)
            flags, = struct.unpack_from("<H", node, 32)
            if flags & (BTNODE_HASHED | BTNODE_NOHEADER):
                raise SystemExit(f"block {block}: a hashed B-tree node (a sealed volume): unsupported")
            if fixed is None:
                _, _, key_size, value_size = struct.unpack_from("<IIII", node, PAGE - 40)
                fixed = (key_size, value_size)
            nodes.append(Node(name, block, node, fixed))
            if nodes[-1].level:
                below += [u64(node, vo) for _, _, vo, _ in nodes[-1].records]
        names = below
    return nodes


def merge(runs):
    merged = []
    for start, count in sorted(runs):
        if merged and start < merged[-1][0] + merged[-1][1]:
            last = merged[-1]
            merged[-1] = (last[0], max(last[1], start + count - last[0]))
        else:
            merged.append((start, count))
    return merged


class Volume:
    def __init__(self, source, block, apsb, files=False):
        self.source, self.block, self.apsb = source, block, bytearray(apsb)
        name = self.name
        for offset, field in APSB_UNSUPPORTED.items():
            if u64(apsb, offset):
                raise SystemExit(f"volume {name!r} has {field}: unsupported")
        if u64(apsb, APSB_SNAPSHOTS) or not u64(apsb, APSB_FS_FLAGS) & APFS_FS_UNENCRYPTED:
            raise SystemExit(f"volume {name!r} has snapshots or is encrypted: unsupported")
        self.omap_block = u64(apsb, APSB_OMAP)
        omap = object_block(source.read([self.omap_block])[self.omap_block], self.omap_block, OBJECT_TYPE_OMAP)
        if struct.unpack_from("<I", omap, 36)[0] or u64(omap, 56):
            raise SystemExit(f"volume {name!r}: object map with snapshots: unsupported")
        self.omap = omap
        self.omap_nodes = read_tree(source, u64(omap, 48))
        self.objects = {}
        for node in self.omap_nodes:
            if node.level:
                continue
            for ko, _, vo, _ in node.records:
                oid, xid = struct.unpack_from("<QQ", node.data, ko)
                flags, size, paddr = struct.unpack_from("<IIQ", node.data, vo)
                if flags or size != PAGE or oid in self.objects:
                    raise SystemExit(f"volume {name!r}: object {oid:#x} flags {flags:#x} size {size}: unsupported")
                self.objects[oid] = (xid, paddr)
        self.extref_nodes = read_tree(source, u64(apsb, APSB_EXTENTREF))
        self.extents = []
        for node in self.extref_nodes:
            if not node.level:
                for ko, _, vo, _ in node.records:
                    key, length = u64(node.data, ko), u64(node.data, vo)
                    if key >> TYPE_SHIFT != APFS_TYPE_EXTENT:
                        raise SystemExit(f"volume {name!r}: extent-reference record of type {key >> TYPE_SHIFT}: unsupported")
                    self.extents.append((key & OBJ_ID_MASK, length & OBJ_ID_MASK))
        self.snap_nodes = read_tree(source, u64(apsb, APSB_SNAP_META))
        if any(node.records for node in self.snap_nodes):
            raise SystemExit(f"volume {name!r}: snapshot metadata: unsupported")
        self.fs_nodes = None
        if files:
            self.fs_nodes = read_tree(source, u64(apsb, APSB_ROOT_TREE), {oid: b for oid, (_, b) in self.objects.items()})
        if self.blocks() != u64(apsb, APSB_ALLOC):
            raise SystemExit(f"volume {name!r}: {self.blocks()} blocks found, the volume counts {u64(apsb, APSB_ALLOC)}")

    @property
    def name(self):
        return bytes(self.apsb[APSB_NAME:APSB_NAME + 256]).split(b"\0")[0].decode()

    def metadata(self):
        return (
            [self.omap_block]
            + [n.block for n in self.omap_nodes]
            + [b for _, b in self.objects.values()]
            + [n.block for n in self.extref_nodes]
            + [n.block for n in self.snap_nodes]
        )

    def blocks(self):
        return len(self.metadata()) + sum(count for _, count in self.extents)

    def runs(self):
        return merge([(b, 1) for b in self.metadata() + [self.block]] + self.extents)

    def file_extents(self):
        return [
            (u64(n.data, vo + 8), -(-(u64(n.data, vo) & EXTENT_LEN_MASK) // PAGE))
            for n in self.fs_nodes if not n.level
            for ko, _, vo, _ in n.records
            if u64(n.data, ko) >> TYPE_SHIFT == APFS_TYPE_FILE_EXTENT and u64(n.data, vo + 8)
        ]

    def max_xid(self):
        return max(
            [u64(self.apsb, 16), u64(self.omap, 16)]
            + [xid for xid, _ in self.objects.values()]
            + [u64(n.data, 16) for n in self.omap_nodes + self.extref_nodes + self.snap_nodes]
        )


def move_volume(volume, txn, index, oid, oid_base):
    meta = volume.metadata() + [volume.block]
    data = merge(volume.extents + volume.file_extents())
    units = sorted([(b, 1, False) for b in meta] + [(s, n, True) for s, n in data])
    for before, after in zip(units, units[1:]):
        if after[0] < before[0] + before[1]:
            raise SystemExit(f"volume {volume.name!r}: block {after[0]} is both metadata and data")
    targets = txn.place([(s, n) for s, n, _ in units])
    starts = [s for s, _, _ in units]

    def where(block, bound=False):
        i = bisect.bisect_right(starts, block) - 1
        start, count, _ = units[i] if i >= 0 else (block, 0, False)
        if start <= block < start + count:
            return targets[i] + block - start
        if bound and i + 1 < len(units):
            return targets[i + 1]
        raise SystemExit(f"volume {volume.name!r}: block {block} is not the volume's")

    low = min(volume.objects)

    def renumber(old):
        if old not in volume.objects:
            raise SystemExit(f"volume {volume.name!r}: object {old:#x} is not in its object map")
        return old - low + oid_base

    for node in volume.omap_nodes:
        d = node.data
        struct.pack_into("<Q", d, 8, where(node.block))
        for ko, _, vo, _ in node.records:
            struct.pack_into("<Q", d, ko, renumber(u64(d, ko)))
            struct.pack_into("<Q", d, vo if node.level else vo + 8, where(u64(d, vo if node.level else vo + 8)))
        txn.put(where(node.block), d)
    for node in volume.fs_nodes:
        d = node.data
        struct.pack_into("<Q", d, 8, renumber(node.name))
        for ko, _, vo, _ in node.records:
            if node.level:
                struct.pack_into("<Q", d, vo, renumber(u64(d, vo)))
            elif u64(d, ko) >> TYPE_SHIFT == APFS_TYPE_FILE_EXTENT and u64(d, vo + 8):
                struct.pack_into("<Q", d, vo + 8, where(u64(d, vo + 8)))
        txn.put(where(node.block), d)
    for node in volume.extref_nodes:
        d = node.data
        struct.pack_into("<Q", d, 8, where(node.block))
        for ko, _, vo, _ in node.records:
            key = u64(d, ko)
            struct.pack_into("<Q", d, ko, where(key & OBJ_ID_MASK, node.level > 0) | key & ~OBJ_ID_MASK)
            if node.level:
                struct.pack_into("<Q", d, vo, where(u64(d, vo)))
        txn.put(where(node.block), d)
    for node in volume.snap_nodes:
        struct.pack_into("<Q", node.data, 8, where(node.block))
        txn.put(where(node.block), node.data)
    omap = bytearray(volume.omap)
    struct.pack_into("<Q", omap, 8, where(volume.omap_block))
    struct.pack_into("<Q", omap, 48, where(u64(omap, 48)))
    txn.put(where(volume.omap_block), omap)
    apsb = bytearray(volume.apsb)
    struct.pack_into("<QQ", apsb, 8, oid, txn.xid)
    struct.pack_into("<I", apsb, APSB_FS_INDEX, index)
    for offset in (APSB_OMAP, APSB_EXTENTREF, APSB_SNAP_META):
        struct.pack_into("<Q", apsb, offset, where(u64(apsb, offset)))
    struct.pack_into("<Q", apsb, APSB_ROOT_TREE, renumber(u64(apsb, APSB_ROOT_TREE)))
    txn.put(where(volume.block), apsb)
    txn.map_object(oid, where(volume.block))
    struct.pack_into("<Q", txn.sb, NX_FS_OID + 8 * index, oid)
    for (start, count, is_data), target in zip(units, targets):
        if is_data:
            txn.copy(volume.source, start, target, count)
    return max(volume.objects) - low + oid_base + 1


def _bit(data, index, value=None):
    if value is None:
        return data[index // 8] >> (index % 8) & 1
    if value:
        data[index // 8] |= 1 << (index % 8)
    else:
        data[index // 8] &= ~(1 << (index % 8)) & 0xFF
    return value


def set_bits(data, first, count, value):
    end = first + count
    while first < end and first % 8:
        _bit(data, first, value)
        first += 1
    whole = (end - first) // 8
    data[first // 8:first // 8 + whole] = (b"\xff" if value else b"\0") * whole
    first += 8 * whole
    while first < end:
        _bit(data, first, value)
        first += 1


def zero_runs(data, bits):
    free = ~int.from_bytes(data, "little") & ((1 << bits) - 1)
    position = 0
    while free:
        skip = (free & -free).bit_length() - 1
        free >>= skip
        position += skip
        run = (~free & (free + 1)).bit_length() - 1
        yield position, run
        free >>= run
        position += run


def without(runs, held):
    for start, count in runs:
        end = start + count
        for first, length in held:
            if first < end and start < first + length:
                if start < first:
                    yield start, first - start
                start = first + length
        if start < end:
            yield start, end - start


def write_leaf(node, entries):
    toc_off, toc_len = struct.unpack_from("<HH", node, 40)
    if 4 * len(entries) > toc_len:
        raise SystemExit(f"{len(entries)} object-map entries do not fit the node's table of contents ({toc_len} bytes)")
    keys = 56 + toc_off + toc_len
    values_end = PAGE - 40
    space = values_end - keys
    if 32 * len(entries) > space:
        raise SystemExit(f"{len(entries)} object-map entries do not fit one node")
    node[56:values_end] = bytes(values_end - 56)
    for index, (oid, xid, flags, size, paddr) in enumerate(entries):
        struct.pack_into("<HH", node, 56 + toc_off + 4 * index, 16 * index, 16 * (index + 1))
        struct.pack_into("<QQ", node, keys + 16 * index, oid, xid)
        struct.pack_into("<IIQ", node, values_end - 16 * (index + 1), flags, size, paddr)
    struct.pack_into("<I", node, 36, len(entries))
    struct.pack_into("<HH", node, 44, 16 * len(entries), space - 32 * len(entries))
    struct.pack_into("<HHHH", node, 48, 0xFFFF, 0, 0xFFFF, 0)
    struct.pack_into("<Q", node, PAGE - 40 + 24, len(entries))


class Transaction:
    def __init__(self, source, xid_floor=0, held=()):
        self.source, self.held = source, held
        block0 = object_block(source.read([0])[0], 0, OBJECT_TYPE_NXSB)
        self.desc_blocks, self.data_blocks = struct.unpack_from("<II", block0, NX_DESC_BLOCKS)
        self.desc_base, self.data_base = struct.unpack_from("<qq", block0, NX_DESC_BASE)
        if self.desc_blocks & 0x80000000:
            raise SystemExit("checkpoint descriptor area not contiguous: unsupported")
        area = source.read(range(self.desc_base, self.desc_base + self.desc_blocks))
        latest = None
        for number, data in area.items():
            if data[32:36] == b"NXSB" and checksum(data) == data[:8] and (latest is None or u64(data, 16) > u64(latest[1], 16)):
                latest = (number, data)
        if latest is None:
            raise SystemExit("no valid NXSB found in checkpoint descriptor area")
        self.sb = bytearray(latest[1])
        self.old_xid = u64(self.sb, 16)
        self.xid = max(self.old_xid, xid_floor) + 1
        self.desc_next, self.data_next, self.desc_index, self.desc_len, self.data_index, self.data_len = (
            struct.unpack_from("<IIIIII", self.sb, NX_DESC_NEXT)
        )
        self.ephemeral = []
        for k in range(self.desc_len - 1):
            number = self.desc_base + (self.desc_index + k) % self.desc_blocks
            cpm = object_block(area[number], number, OBJECT_TYPE_CHECKPOINT_MAP)
            for e in range(struct.unpack_from("<I", cpm, 36)[0]):
                mapping = bytearray(cpm[40 + CPM_ENTRY * e:40 + CPM_ENTRY * (e + 1)])
                if struct.unpack_from("<I", mapping, 8)[0] != PAGE:
                    raise SystemExit("an ephemeral object of more than one block: unsupported")
                self.ephemeral.append(mapping)
        where = {u64(m, 24): u64(m, 32) for m in self.ephemeral}
        objects = source.read(where.values())
        self.objects = {oid: object_block(objects[b], b) for oid, b in where.items()}
        self.sm = self.objects[u64(self.sb, NX_SPACEMAN)]
        sm = self.sm
        self.per_chunk, = struct.unpack_from("<I", sm, SM_PER_CHUNK)
        cib_count, cab_count = struct.unpack_from("<II", sm, 64)
        if cab_count or struct.unpack_from("<I", sm, SM_IP_BM_SIZE)[0] != 1:
            raise SystemExit("chunk-address blocks or a multi-block internal-pool bitmap: unsupported")
        addresses = struct.unpack_from(f"<{cib_count}Q", sm, struct.unpack_from("<I", sm, SM_DEV_ADDR)[0])
        cibs = source.read(addresses)
        self.cibs = [[a, object_block(cibs[a], a, OBJECT_TYPE_CIB)] for a in addresses]
        self.chunks = []
        for index, (_, cib) in enumerate(self.cibs):
            self.chunks += [[index, 40 + 32 * i] for i in range(struct.unpack_from("<I", cib, 36)[0])]
        self._bitmaps = None
        self.dirty = set()
        self.freed = []
        self.ip_count, = struct.unpack_from("<Q", sm, SM_IP_COUNT)
        self.ip_bm_base, self.ip_base = struct.unpack_from("<QQ", sm, SM_IP_BM_BASE)
        offset = self.sm16(SM_IP_BITMAP_OFFSET, 0)
        ring = self.ip_bm_base + offset
        self.ip_bitmap = bytearray(source.read([ring])[ring])
        self.ip_freed = []
        self.omap_block = u64(self.sb, NX_OMAP)
        self.omap = object_block(source.read([self.omap_block])[self.omap_block], self.omap_block, OBJECT_TYPE_OMAP)
        if struct.unpack_from("<I", self.omap, 36)[0] or u64(self.omap, 56):
            raise SystemExit("container object map with snapshots: unsupported")
        (leaf,) = read_tree(source, u64(self.omap, 48))
        if leaf.level:
            raise SystemExit("container object map of more than one node: unsupported")
        self.leaf = leaf
        self.entries = {}
        for ko, _, vo, _ in leaf.records:
            oid, xid = struct.unpack_from("<QQ", leaf.data, ko)
            if xid <= self.old_xid and (oid not in self.entries or xid > self.entries[oid][0]):
                self.entries[oid] = (xid, u64(leaf.data, vo + 8))
        self.writes = {}
        self.copies = []

    @property
    def bitmaps(self):
        if self._bitmaps is None:
            chunks = [self.chunk(c) for c in range(len(self.chunks))]
            maps = self.source.read([address for *_, address in chunks if address])
            self._bitmaps = [bytearray(maps[address]) if address else bytearray(PAGE) for *_, address in chunks]
            for (_, start, count, free, _), bitmap in zip(chunks, self._bitmaps):
                found = sum(n for _, n in zero_runs(bitmap, count))
                if found != free:
                    raise SystemExit(f"the container counts {free} free blocks from block {start} on and its bitmap has {found}")
            if (total := sum(free for *_, free, _ in chunks)) != u64(self.sm, SM_DEV_FREE):
                raise SystemExit(f"the container counts {u64(self.sm, SM_DEV_FREE)} free blocks and its chunks {total}")
        return self._bitmaps

    def sm16(self, field, index):
        offset, = struct.unpack_from("<I", self.sm, field)
        return struct.unpack_from("<H", self.sm, offset + 2 * index)[0]

    def chunk(self, c):
        cib, at = self.chunks[c]
        return struct.unpack_from("<QQIIQ", self.cibs[cib][1], at)

    def volumes(self):
        slots = struct.unpack_from("<I", self.sb, NX_MAX_FS)[0]
        oids = [(i, u64(self.sb, NX_FS_OID + 8 * i)) for i in range(slots)]
        oids = [(i, oid) for i, oid in oids if oid]
        data = self.source.read([self.entries[oid][1] for _, oid in oids])
        return [(i, oid, self.entries[oid][1], object_block(data[self.entries[oid][1]], self.entries[oid][1], OBJECT_TYPE_FS))
                for i, oid in oids]

    def next_oid(self):
        oid = u64(self.sb, NX_NEXT_OID)
        struct.pack_into("<Q", self.sb, NX_NEXT_OID, oid + 1)
        return oid

    def free_runs(self):
        return without(self.unused_runs(), self.held)

    def unused_runs(self):
        run = None
        for c in range(len(self.chunks)):
            _, address, count, _, _ = self.chunk(c)
            for first, length in zero_runs(self.bitmaps[c], count):
                if run and run[0] + run[1] == address + first:
                    run[1] += length
                else:
                    if run:
                        yield tuple(run)
                    run = [address + first, length]
        if run:
            yield tuple(run)

    def mark(self, start, count, value):
        while count:
            c = start // self.per_chunk
            _, address, _, _, _ = self.chunk(c)
            n = min(count, address + self.per_chunk - start)
            set_bits(self.bitmaps[c], start - address, n, value)
            self.dirty.add(c)
            start += n
            count -= n

    def place(self, units):
        runs = self.free_runs()
        targets, run = [], (0, 0)
        for _, count in units:
            while run[1] < count:
                run = next(runs, None)
                if run is None:
                    raise SystemExit(
                        f"not enough free space in the container: {len(targets)} of {len(units)} runs placed; "
                        f"{sum(n for _, n in units[len(targets):])} more blocks wanted"
                    )
            targets.append(run[0])
            run = (run[0] + count, run[1] - count)
        for (_, count), target in zip(units, targets):
            self.mark(target, count, 1)
        return targets

    def free(self, runs):
        self.freed += runs

    def put(self, block, data):
        self.writes[block] = bytes(seal(data))

    def copy(self, source, start, target, count):
        self.copies.append((source, start, target, count))

    def map_object(self, oid, block):
        self.entries[oid] = (self.xid, block)

    def ip_allocate(self):
        for index in range(self.ip_count):
            if not _bit(self.ip_bitmap, index):
                _bit(self.ip_bitmap, index, 1)
                return self.ip_base + index
        raise SystemExit("the internal pool is full")

    def commit(self):
        xid, sm = self.xid, self.sm
        omap_block, leaf_block = self.place([(0, 1), (0, 1)])
        leaf = bytearray(self.leaf.data)
        write_leaf(leaf, sorted((oid, x, 0, PAGE, b) for oid, (x, b) in self.entries.items()))
        struct.pack_into("<QQ", leaf, 8, leaf_block, xid)
        self.put(leaf_block, leaf)
        omap = bytearray(self.omap)
        struct.pack_into("<QQ", omap, 8, omap_block, xid)
        struct.pack_into("<Q", omap, 48, leaf_block)
        self.put(omap_block, omap)
        self.freed += [(self.omap_block, 1), (self.leaf.block, 1)]
        struct.pack_into("<Q", self.sb, NX_OMAP, omap_block)
        for start, count in self.freed:
            for c in range(start // self.per_chunk, (start + count - 1) // self.per_chunk + 1):
                _, address, _, _, _ = self.chunk(c)
                first, last = max(start, address), min(start + count, address + self.per_chunk)
                used = int.from_bytes(self.bitmaps[c], "little") >> (first - address) & ((1 << (last - first)) - 1)
                if used != (1 << (last - first)) - 1:
                    raise SystemExit(f"blocks {first}..{last - 1} are not all used: not freed")
            self.mark(start, count, 0)
        free_change = 0
        changed_cibs = set()
        for c in sorted(self.dirty):
            _, address, count, free, old = self.chunk(c)
            now = sum(n for _, n in zero_runs(self.bitmaps[c], count))
            free_change += now - free
            new = self.ip_allocate()
            self.writes[new] = bytes(self.bitmaps[c])
            if old:
                self.ip_freed.append(old)
            cib, at = self.chunks[c]
            struct.pack_into("<QQIIQ", self.cibs[cib][1], at, xid, address, count, now, new)
            changed_cibs.add(cib)
        struct.pack_into("<Q", sm, SM_DEV_FREE, u64(sm, SM_DEV_FREE) + free_change)
        addresses, = struct.unpack_from("<I", sm, SM_DEV_ADDR)
        for cib in sorted(changed_cibs):
            old, data = self.cibs[cib]
            new = self.ip_allocate()
            struct.pack_into("<QQ", data, 8, new, xid)
            self.put(new, data)
            self.ip_freed.append(old)
            struct.pack_into("<Q", sm, addresses + 8 * cib, new)
        for block in self.ip_freed:
            _bit(self.ip_bitmap, block - self.ip_base, 0)
        free_next, = struct.unpack_from("<I", sm, SM_IP_FREE_NEXT_OFFSET)
        head, tail = struct.unpack_from("<HH", sm, SM_IP_FREE_HEAD)
        current = self.sm16(SM_IP_BITMAP_OFFSET, 0)
        struct.pack_into("<H", sm, free_next + 2 * tail, current)
        tail = current
        offset, head = head, struct.unpack_from("<H", sm, free_next + 2 * head)[0]
        struct.pack_into("<H", sm, free_next + 2 * offset, IP_BM_INDEX_INVALID)
        struct.pack_into("<HH", sm, SM_IP_FREE_HEAD, head, tail)
        struct.pack_into("<H", sm, struct.unpack_from("<I", sm, SM_IP_BITMAP_OFFSET)[0], offset)
        struct.pack_into("<Q", sm, struct.unpack_from("<I", sm, SM_IP_XID_OFFSET)[0], xid)
        self.writes[self.ip_bm_base + offset] = bytes(self.ip_bitmap)
        count = len(self.ephemeral)
        if count > self.data_blocks - self.data_len or (-(-count // 101) + 1) > self.desc_blocks - self.desc_len:
            raise SystemExit("the checkpoint areas have no room for a second checkpoint")
        for k, mapping in enumerate(self.ephemeral):
            block = self.data_base + (self.data_next + k) % self.data_blocks
            data = self.objects[u64(mapping, 24)]
            struct.pack_into("<Q", data, 16, xid)
            self.put(block, data)
            struct.pack_into("<Q", mapping, 32, block)
        maps = [self.ephemeral[i:i + 101] for i in range(0, count, 101)]
        for k, chunk in enumerate(maps):
            block = self.desc_base + (self.desc_next + k) % self.desc_blocks
            cpm = bytearray(PAGE)
            struct.pack_into("<QQII", cpm, 8, block, xid, OBJ_PHYSICAL | OBJECT_TYPE_CHECKPOINT_MAP, 0)
            struct.pack_into("<II", cpm, 32, CHECKPOINT_MAP_LAST if k == len(maps) - 1 else 0, len(chunk))
            for e, mapping in enumerate(chunk):
                cpm[40 + CPM_ENTRY * e:40 + CPM_ENTRY * (e + 1)] = mapping
            self.put(block, cpm)
        sb = self.sb
        struct.pack_into("<Q", sb, 16, xid)
        struct.pack_into("<Q", sb, NX_NEXT_XID, xid + 1)
        desc_index, data_index = self.desc_next, self.data_next
        struct.pack_into(
            "<IIIIII",
            sb,
            NX_DESC_NEXT,
            (desc_index + len(maps) + 1) % self.desc_blocks,
            (data_index + count) % self.data_blocks,
            desc_index,
            len(maps) + 1,
            data_index,
            count,
        )
        seal(sb)
        commit = {self.desc_base + (desc_index + len(maps)) % self.desc_blocks: bytes(sb), 0: bytes(sb)}
        return self.writes, commit

    def apply(self, image):
        writes, commit = self.commit()
        for source, start, target, count in self.copies:
            image.map[target * PAGE:(target + count) * PAGE] = source.data(start, count)
        for group in (writes, commit):
            for block, data in group.items():
                image.map[block * PAGE:(block + 1) * PAGE] = data
            image.map.flush()


def empty_volume(path: Path, name: str, sensitive: bool, volume_uuid: str, mkapfs_bin: Path):
    """Create an empty volume with `mkapfs` (patched root owner 0:0) and parse its Volume."""
    grow = _load_grow()
    with open(path, "wb") as handle:
        handle.truncate(64 << 20)
    cmd = [str(mkapfs_bin), *(["-s"] if sensitive else []), "-L", name, "-u", volume_uuid, str(path)]
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
    src_img = grow.Image(path)
    try:
        source = Blocks(src_img)
        (_, _, block, apsb), = Transaction(source).volumes()
        vol = Volume(source, block, apsb, files=True)
        # Detach volume data from Image mmap before closing src_img
        vol._backing = src_img
        return vol
    except Exception:
        src_img.close()
        raise


def set_group(apsb: bytearray, group: uuid.UUID, *, role: int | None = None, name: str | None = None) -> None:
    struct.pack_into("<Q", apsb, APSB_FEATURES, u64(apsb, APSB_FEATURES) | APFS_FEATURE_VOLGRP_SYSTEM_INO_SPACE)
    if role is not None:
        struct.pack_into("<H", apsb, APSB_ROLE, role)
    if name is not None:
        encoded = name.encode("utf-8")[:255] + b"\x00"
        apsb[APSB_NAME:APSB_NAME + 256] = encoded.ljust(256, b"\x00")
    apsb[APSB_GROUP:APSB_GROUP + 16] = group.bytes


def add_volumes(
    image_path: Path,
    specs: list[tuple[str, int, bool, str]],
    *,
    grow_to: int | None = None,
    group_with: int | None = None,
    mkapfs_bin: Path | None = None,
    apfsck_bin: Path | None = None,
    system_name: str | None = None,
    partition_name: str = "macos",
    type_guid: str = "",
    confirm_tablet: bool = False,
) -> dict:
    """Add volumes (optionally linked into a Volume Group) to a real checkpoint APFS container."""
    _guard_target(image_path, partition_name, type_guid, confirm_tablet)
    grow = _load_grow()
    mkapfs = find_mkapfs(mkapfs_bin)
    apfsck = find_apfsck(apfsck_bin)

    img = grow.Image(image_path)
    try:
        txn = Transaction(Blocks(img))
        slots = struct.unpack_from("<I", txn.sb, NX_MAX_FS)[0]
        free = [i for i in range(slots) if not u64(txn.sb, NX_FS_OID + 8 * i)] + list(
            range(slots, grow.max_volumes(grow_to) if grow_to else slots)
        )
        if len(free) < len(specs):
            raise SystemExit(f"room for {len(free)} more volumes, {len(specs)} wanted")
        vols_existing = txn.volumes()
        member = [v for v in vols_existing if v[0] == group_with]
        if group_with is not None and not member:
            raise SystemExit(f"no volume at index {group_with}")
        group = None
        if group_with is not None:
            data_specs = [s for s in specs if s[1] == ROLES["D"]]
            if len(data_specs) != 1:
                raise SystemExit("--group-with needs exactly one Data volume (role D)")
            group = uuid.UUID(data_specs[0][3])
    finally:
        img.close()

    if grow_to:
        grow.grow_container(
            image_path,
            target_bytes=grow_to,
            apfsck_bin=apfsck,
            partition_name=partition_name,
            type_guid=type_guid,
            confirm_tablet=confirm_tablet,
        )

    img = grow.Image(image_path)
    added_records = []
    sys_blk = None
    data_blk = None
    try:
        txn = Transaction(Blocks(img))
        if group is not None:
            (_, sys_oid, sys_old_blk, sys_apsb), = [v for v in txn.volumes() if v[0] == group_with]
            cur_role = struct.unpack_from("<H", sys_apsb, APSB_ROLE)[0]
            new_role = ROLES["S"] if cur_role == 0 else cur_role
            set_group(sys_apsb, group, role=new_role, name=system_name)
            struct.pack_into("<Q", sys_apsb, 16, txn.xid)
            new_sys_blk, = txn.place([(0, 1)])
            txn.put(new_sys_blk, sys_apsb)
            txn.map_object(sys_oid, new_sys_blk)
            txn.free([(sys_old_blk, 1)])
            sys_blk = new_sys_blk

        with tempfile.TemporaryDirectory(prefix="apfs-empty-vol-") as scratch:
            scratch_vols = []
            try:
                for number, (name, role, sensitive, volume_uuid) in enumerate(specs):
                    vol = empty_volume(Path(scratch) / f"{number}.img", name, sensitive, volume_uuid, mkapfs)
                    scratch_vols.append(vol)
                    struct.pack_into("<H", vol.apsb, APSB_ROLE, role)
                    if group is not None and role == ROLES["D"]:
                        set_group(vol.apsb, group, role=ROLES["D"])
                    oid = txn.next_oid()
                    index = free[number]
                    next_oid = move_volume(vol, txn, index, oid, u64(txn.sb, NX_NEXT_OID))
                    struct.pack_into("<Q", txn.sb, NX_NEXT_OID, next_oid)
                    v_blk = txn.entries[oid][1]
                    if role == ROLES["D"]:
                        data_blk = v_blk
                    added_records.append({
                        "index": index,
                        "name": name,
                        "role": role,
                        "uuid": volume_uuid,
                        "oid": oid,
                        "block": v_blk,
                    })
                txn.apply(img)
            finally:
                for v in scratch_vols:
                    backing = getattr(v, "_backing", None)
                    if backing is not None:
                        backing.close()
    finally:
        img.close()

    proc = subprocess.run([str(apfsck), str(image_path)], capture_output=True, text=True)
    if proc.returncode != 0:
        raise SystemExit(
            f"apfsck failed (exit {proc.returncode}) on {image_path}:\n{proc.stdout}\n{proc.stderr}"
        )

    return {
        "image": str(image_path),
        "volgroup_uuid": str(group) if group else None,
        "system_volume": {"block": sys_blk, "name": system_name or "PianoSystem", "role": APFS_VOL_ROLE_SYSTEM},
        "data_volume": {"block": data_blk, "name": specs[-1][0], "role": APFS_VOL_ROLE_DATA} if data_blk else None,
        "added": added_records,
        "dry_run": False,
        "apfsck": "PASS",
    }


def container_info(image_path: Path) -> list[dict]:
    grow = _load_grow()
    img = grow.Image(image_path)
    try:
        txn = Transaction(Blocks(img))
        sb, sm = txn.sb, txn.sm
        print(
            f"container xid {txn.old_xid} blocks {u64(sb, 40)} free {u64(sm, SM_DEV_FREE)} "
            f"next_oid {u64(sb, NX_NEXT_OID):#x} object map entries {len(txn.entries)}"
        )
        rows = []
        for index, oid, block, apsb in txn.volumes():
            name = bytes(apsb[APSB_NAME:APSB_NAME + 256]).split(b"\0")[0].decode()
            role, = struct.unpack_from("<H", apsb, APSB_ROLE)
            v_uuid = str(uuid.UUID(bytes=bytes(apsb[APSB_UUID:APSB_UUID + 16])))
            g_uuid = str(uuid.UUID(bytes=bytes(apsb[APSB_GROUP:APSB_GROUP + 16])))
            print(
                f"  {index}: {name!r} role {ROLE_NAMES.get(role, hex(role))} oid {oid:#x} block {block} "
                f"uuid {v_uuid} group {g_uuid} features {u64(apsb, APSB_FEATURES):#x} "
                f"incompat {u64(apsb, APSB_INCOMPAT):#x} alloc {u64(apsb, APSB_ALLOC)}"
            )
            rows.append({
                "index": index,
                "name": name,
                "role": role,
                "oid": oid,
                "block": block,
                "uuid": v_uuid,
                "group": g_uuid,
            })
        return rows
    finally:
        img.close()


# ---------- Direct/synthetic Volume Group helpers (preserve existing unit-test & stage_release contracts) ----------


def update_apsb_volume(
    buf: bytes,
    *,
    name: str,
    role: int,
    volgroup_uuid: uuid.UUID,
    fs_index: int | None = None,
    oid: int | None = None,
    xid: int | None = None,
    omap_oid: int | None = None,
    root_tree_oid: int | None = None,
    extentref_tree_oid: int | None = None,
    snap_meta_tree_oid: int | None = None,
) -> bytes:
    out = bytearray(buf)
    if oid is not None:
        struct.pack_into("<Q", out, 0x08, oid)
    if xid is not None:
        struct.pack_into("<Q", out, 0x10, xid)
    if fs_index is not None:
        struct.pack_into("<I", out, 0x24, fs_index)
    if omap_oid is not None:
        struct.pack_into("<Q", out, 0x80, omap_oid)
    if root_tree_oid is not None:
        struct.pack_into("<Q", out, 0x88, root_tree_oid)
    if extentref_tree_oid is not None:
        struct.pack_into("<Q", out, 0x90, extentref_tree_oid)
    if snap_meta_tree_oid is not None:
        struct.pack_into("<Q", out, 0x98, snap_meta_tree_oid)
    features = struct.unpack_from("<Q", out, 0x28)[0]
    features |= APFS_FEATURE_VOLGRP_SYSTEM_INO_SPACE
    struct.pack_into("<Q", out, 0x28, features)
    encoded = name.encode("utf-8")[:255] + b"\x00"
    out[0x2C0:0x3C0] = encoded.ljust(256, b"\x00")
    struct.pack_into("<H", out, 0x3C4, role)
    out[0x3F0:0x400] = volgroup_uuid.bytes
    return stamp_apfs_cksum(out)


def _build_btree_node(
    bs: int,
    *,
    oid: int,
    xid: int,
    otype: int,
    subtype: int,
    flags: int,
    entries: list[tuple[bytes, bytes]],
    bt_flags: int = 0,
    key_size: int = 0,
    val_size: int = 0,
) -> bytes:
    blk = bytearray(bs)
    info_off = bs - 40
    header_size = 0x38
    toc_entry_size = 4 if (flags & BTNODE_FIXED_KV_SIZE) else 8
    toc_len = len(entries) * toc_entry_size
    key_cursor = header_size + toc_len
    val_cursor = info_off

    max_k = 0
    max_v = 0
    toc = bytearray()
    for k, v in entries:
        k_off = key_cursor - (header_size + toc_len)
        blk[key_cursor:key_cursor + len(k)] = k
        key_cursor += len(k)
        val_cursor -= len(v)
        blk[val_cursor:val_cursor + len(v)] = v
        v_off = info_off - val_cursor
        if flags & BTNODE_FIXED_KV_SIZE:
            toc += struct.pack("<HH", k_off, v_off)
        else:
            toc += struct.pack("<HHHH", k_off, len(k), v_off, len(v))
        max_k = max(max_k, len(k))
        max_v = max(max_v, len(v))

    if key_cursor > val_cursor:
        raise ValueError("B-tree node overflow")

    blk[header_size:header_size + len(toc)] = toc
    free_off = key_cursor - (header_size + toc_len)
    free_len = val_cursor - key_cursor

    struct.pack_into("<QQQII", blk, 0, 0, oid, xid, otype, subtype)
    struct.pack_into(
        "<HHIHHHHHHHH",
        blk,
        0x20,
        flags,
        0,
        len(entries),
        0,
        toc_len,
        free_off,
        free_len,
        0,
        0,
        0,
        0,
    )
    struct.pack_into("<IIIIIIQQ", blk, info_off, bt_flags, bs, key_size, val_size, max_k, max_v, len(entries), 1)
    return stamp_apfs_cksum(blk)


def _build_fresh_data_trees(bs: int, *, first_free: int, base_oid: int, xid: int) -> dict:
    data_blk = first_free
    omap_blk = first_free + 1
    omap_tree_blk = first_free + 2
    root_blk = first_free + 3
    ext_blk = first_free + 4
    snap_blk = first_free + 5

    data_vol_oid = base_oid
    data_root_oid = base_oid + 1

    omap_hdr = bytearray(bs)
    struct.pack_into("<QQQII", omap_hdr, 0, 0, omap_blk, xid, OBJ_PHYSICAL | OBJECT_TYPE_OMAP, 0)
    struct.pack_into("<IIIIQQQQQ", omap_hdr, 0x20, 0, 0, OBJ_PHYSICAL | OBJECT_TYPE_BTREE, 0, omap_tree_blk, 0, 0, 0, 0)
    stamp_apfs_cksum(omap_hdr)

    omap_key = struct.pack("<QQ", data_root_oid, xid)
    omap_val = struct.pack("<IIQ", 0, bs, root_blk)
    omap_tree = _build_btree_node(
        bs,
        oid=omap_tree_blk,
        xid=xid,
        otype=OBJ_PHYSICAL | OBJECT_TYPE_BTREE,
        subtype=OBJECT_TYPE_OMAP,
        flags=BTNODE_ROOT | BTNODE_LEAF | BTNODE_FIXED_KV_SIZE,
        entries=[(omap_key, omap_val)],
        key_size=16,
        val_size=16,
    )

    root_ino_hdr = (3 << 60) | 2
    ino_key = struct.pack("<Q", root_ino_hdr)
    ino_val = struct.pack(
        "<QQQQQQQIQIIIIHHQ",
        1, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0o040755, 0, 0,
    )
    root_tree = _build_btree_node(
        bs,
        oid=data_root_oid,
        xid=xid,
        otype=OBJECT_TYPE_BTREE,
        subtype=OBJECT_TYPE_FSTREE,
        flags=BTNODE_ROOT | BTNODE_LEAF,
        entries=[(ino_key, ino_val)],
    )

    ext_tree = _build_btree_node(
        bs,
        oid=ext_blk,
        xid=xid,
        otype=OBJ_PHYSICAL | OBJECT_TYPE_BTREE,
        subtype=OBJECT_TYPE_BLOCKREFTREE,
        flags=BTNODE_ROOT | BTNODE_LEAF | BTNODE_FIXED_KV_SIZE,
        entries=[],
        key_size=16,
        val_size=16,
    )

    snap_tree = _build_btree_node(
        bs,
        oid=snap_blk,
        xid=xid,
        otype=OBJ_PHYSICAL | OBJECT_TYPE_BTREE,
        subtype=OBJECT_TYPE_SNAPMETATREE,
        flags=BTNODE_ROOT | BTNODE_LEAF,
        entries=[],
    )

    return {
        "data_blk": data_blk,
        "data_vol_oid": data_vol_oid,
        "omap_blk": omap_blk,
        "root_oid": data_root_oid,
        "root_blk": root_blk,
        "ext_blk": ext_blk,
        "snap_blk": snap_blk,
        "blocks": {
            omap_blk: bytes(omap_hdr),
            omap_tree_blk: omap_tree,
            root_blk: root_tree,
            ext_blk: ext_tree,
            snap_blk: snap_tree,
        },
        "last_blk": snap_blk,
        "next_oid": data_root_oid + 1,
    }


def _find_first_free_block(fp, bs: int, total_blocks: int, sys_blk: int, sys_info: dict, nx_raw: bytes) -> int:
    max_used = max(
        sys_blk,
        sys_info.get("omap_oid", 0) if sys_info.get("omap_oid", 0) < total_blocks else 0,
        sys_info.get("extentref_tree_oid", 0) if sys_info.get("extentref_tree_oid", 0) < total_blocks else 0,
        sys_info.get("snap_meta_tree_oid", 0) if sys_info.get("snap_meta_tree_oid", 0) < total_blocks else 0,
    )
    nx_omap_oid = struct.unpack_from("<Q", nx_raw, 0xA0)[0]
    if 0 < nx_omap_oid < total_blocks:
        max_used = max(max_used, nx_omap_oid)
    omap_paddr = sys_info.get("omap_oid", 0)
    if 0 < omap_paddr < total_blocks:
        fp.seek(omap_paddr * bs)
        omap_raw = fp.read(bs)
        if len(omap_raw) >= 0x38 and verify_apfs_block_cksum(omap_raw):
            om_tree_oid = struct.unpack_from("<Q", omap_raw, 0x30)[0]
            if 0 < om_tree_oid < total_blocks:
                max_used = max(max_used, om_tree_oid)
    scan_limit = min(total_blocks, 4096)
    for blk in range(1, scan_limit):
        fp.seek(blk * bs)
        buf = fp.read(bs)
        if len(buf) < bs:
            break
        if any(buf[:64]) and verify_apfs_block_cksum(buf):
            max_used = max(max_used, blk)
    return max_used + 1


def configure_volume_group(
    image: Path,
    *,
    system_name: str = "PianoSystem",
    data_name: str = "Data",
    volgroup_uuid: uuid.UUID | None = None,
    apfsck_bin: Path | None = None,
    mkapfs_bin: Path | None = None,
    init_data_apsb: bool = False,
    dry_run: bool = False,
    partition_name: str = "macos",
    type_guid: str = "",
    confirm_tablet: bool = False,
) -> dict:
    _guard_target(image, partition_name, type_guid, confirm_tablet)
    vg_uuid = volgroup_uuid or uuid.uuid4()

    with image.open("r+b" if not dry_run else "rb") as fp:
        nx_raw = fp.read(4096)
        nx = parse_nx_superblock(nx_raw)
        if not nx["cksum_valid"]:
            raise SystemExit(f"{image}: NXSB Fletcher-64 checksum invalid; refusing to modify")
        bs = nx["block_size"]
        if bs != 4096:
            fp.seek(0)
            nx_raw = fp.read(bs)
            nx = parse_nx_superblock(nx_raw)

        # Genuine checkpoint APFS containers delegate single -> dual VG creation to Transaction + mkapfs.
        if nx["desc_blocks"] > 0 and init_data_apsb and len(nx["fs_oids"]) == 1 and not dry_run:
            return add_volumes(
                image,
                [(data_name, ROLES["D"], False, str(vg_uuid).upper())],
                group_with=0,
                mkapfs_bin=mkapfs_bin,
                apfsck_bin=apfsck_bin,
                system_name=system_name,
                partition_name=partition_name,
                type_guid=type_guid,
                confirm_tablet=confirm_tablet,
            )

        vols = scan_apsb_blocks(fp, bs, nx["block_count"], nx["fs_oids"])
        if not vols:
            raise SystemExit(f"{image}: no valid APSB volume superblocks found in container")

        sys_blk, sys_info = vols[0]
        data_blk = None
        data_info = None
        if len(vols) >= 2:
            for blk, info in vols:
                if info["volname"] == system_name or info["role"] == APFS_VOL_ROLE_SYSTEM:
                    sys_blk, sys_info = blk, info
                elif info["volname"] == data_name or info["role"] == APFS_VOL_ROLE_DATA:
                    data_blk, data_info = blk, info
            if data_blk is None:
                for blk, info in vols:
                    if blk != sys_blk:
                        data_blk, data_info = blk, info
                        break
        elif init_data_apsb:
            first_free = _find_first_free_block(fp, bs, nx["block_count"], sys_blk, sys_info, nx_raw)
            base_oid = max(
                nx["next_oid"],
                sys_info["oid"] + 1,
                sys_info.get("root_tree_oid", 0) + 1,
                0x402,
            )
            new_xid = max(nx["next_xid"], nx["xid"] + 1, sys_info["xid"] + 1)
            trees = _build_fresh_data_trees(bs, first_free=first_free, base_oid=base_oid, xid=new_xid)
            data_blk = trees["data_blk"]
            if trees["last_blk"] >= nx["block_count"]:
                raise SystemExit(
                    f"{image}: insufficient container blocks for unaliased Data volume trees "
                    f"(need block {trees['last_blk']} < {nx['block_count']})"
                )
            fp.seek(sys_blk * bs)
            sys_bytes = fp.read(bs)
            data_bytes = bytearray(update_apsb_volume(
                sys_bytes,
                name=data_name,
                role=APFS_VOL_ROLE_DATA,
                volgroup_uuid=vg_uuid,
                fs_index=1,
                oid=trees["data_vol_oid"],
                xid=new_xid,
                omap_oid=trees["omap_blk"],
                root_tree_oid=trees["root_oid"],
                extentref_tree_oid=trees["ext_blk"],
                snap_meta_tree_oid=trees["snap_blk"],
            ))
            struct.pack_into("<III", data_bytes, 0x74, OBJECT_TYPE_BTREE, OBJ_PHYSICAL | OBJECT_TYPE_BTREE, OBJ_PHYSICAL | OBJECT_TYPE_BTREE)
            struct.pack_into("<Q", data_bytes, 0xA8, 16)
            data_bytes[0xF0:0x100] = uuid.uuid4().bytes
            stamp_apfs_cksum(data_bytes)
            data_info = parse_apfs_volume(bytes(data_bytes))
            fresh_trees = trees
            fresh_xid = new_xid
        else:
            raise SystemExit(
                f"{image}: found only 1 APSB volume ({sys_info['volname']!r}); create the Data volume first "
                "(or pass --init-data-apsb on a single-volume container)"
            )

        result = {
            "image": str(image),
            "volgroup_uuid": str(vg_uuid),
            "system_volume": {"block": sys_blk, "name": system_name, "role": APFS_VOL_ROLE_SYSTEM},
            "data_volume": {"block": data_blk, "name": data_name, "role": APFS_VOL_ROLE_DATA},
            "dry_run": dry_run,
        }
        if dry_run:
            return result

        apfsck = find_apfsck(apfsck_bin)

        fp.seek(sys_blk * bs)
        sys_raw = fp.read(bs)
        sys_new = update_apsb_volume(
            sys_raw,
            name=system_name,
            role=APFS_VOL_ROLE_SYSTEM,
            volgroup_uuid=vg_uuid,
        )
        fp.seek(sys_blk * bs)
        fp.write(sys_new)

        if len(vols) >= 2:
            fp.seek(data_blk * bs)
            data_raw = fp.read(bs)
            data_new = update_apsb_volume(
                data_raw,
                name=data_name,
                role=APFS_VOL_ROLE_DATA,
                volgroup_uuid=vg_uuid,
            )
            fp.seek(data_blk * bs)
            fp.write(data_new)
        else:
            for blk_idx, blk_data in fresh_trees["blocks"].items():
                fp.seek(blk_idx * bs)
                fp.write(blk_data)
            fp.seek(data_blk * bs)
            fp.write(bytes(data_bytes))
            nx_mut = bytearray(nx_raw)
            struct.pack_into("<Q", nx_mut, 0x10, fresh_xid)
            struct.pack_into("<Q", nx_mut, 0x58, fresh_trees["next_oid"])
            struct.pack_into("<Q", nx_mut, 0x60, fresh_xid + 1)
            struct.pack_into("<Q", nx_mut, 0xB8 + 8, data_info["oid"])
            stamp_apfs_cksum(nx_mut)
            fp.seek(0)
            fp.write(bytes(nx_mut))
        fp.flush()

    proc = subprocess.run([str(apfsck), str(image)], capture_output=True, text=True)
    if proc.returncode != 0:
        raise SystemExit(
            f"apfsck failed (exit {proc.returncode}) on {image}:\n{proc.stdout}\n{proc.stderr}"
        )
    result["apfsck"] = "PASS"
    return result


def _parse_volume_spec(text: str) -> tuple[str, int, bool, str]:
    name, role, *options = text.split(":")
    opts = ",".join(options).split(",") if options else []
    if role not in ROLES:
        raise SystemExit(f"{text}: role {role!r} is none of {''.join(ROLES)}")
    volume_uuid = next((o[5:] for o in opts if o.startswith("uuid=")), None) or str(uuid.uuid4()).upper()
    return (name, ROLES[role], "sensitive" in opts, volume_uuid)


def main(argv: list[str] | None = None) -> None:
    raw_argv = list(sys.argv[1:] if argv is None else argv)
    if raw_argv and raw_argv[0] in ("info", "add"):
        p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
        sub = p.add_subparsers(dest="command", required=True)

        p_info = sub.add_parser("info")
        p_info.add_argument("container", type=Path)

        p_add = sub.add_parser("add")
        p_add.add_argument("container", type=Path)
        p_add.add_argument("--grow-to", type=lambda v: int(v, 0), default=None)
        p_add.add_argument("--group-with", type=int, default=None)
        p_add.add_argument("--system-name", default=None)
        p_add.add_argument("--mkapfs", type=Path, default=None)
        p_add.add_argument("--apfsck", type=Path, default=None)
        p_add.add_argument("--partition-name", default="macos")
        p_add.add_argument("--type-guid", default="")
        p_add.add_argument("--confirm-tablet", action="store_true")
        p_add.add_argument("volume", nargs="+")

        a = p.parse_args(raw_argv)
        if a.command == "info":
            container_info(a.container)
            return
        specs = [_parse_volume_spec(v) for v in a.volume]
        res = add_volumes(
            a.container,
            specs,
            grow_to=a.grow_to,
            group_with=a.group_with,
            mkapfs_bin=a.mkapfs,
            apfsck_bin=a.apfsck,
            system_name=a.system_name,
            partition_name=a.partition_name,
            type_guid=a.type_guid,
            confirm_tablet=a.confirm_tablet,
        )
        print(
            f"Volume Group {res['volgroup_uuid'] or '-'}: "
            f"{len(res['added'])} volume(s) added [apfsck={res['apfsck']}]"
        )
        return

    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("image", type=Path, help="offline APFS container image or authorized macos slice")
    p.add_argument("--system-name", default="PianoSystem", help="System volume name (default: PianoSystem)")
    p.add_argument("--data-name", default="Data", help="Data volume name (default: Data)")
    p.add_argument("--volgroup-uuid", type=uuid.UUID, default=None, help="explicit APFS Volume Group UUID")
    p.add_argument("--mkapfs", type=Path, default=None, help="path to patched mkapfs binary")
    p.add_argument("--apfsck", type=Path, default=None, help="path to patched apfsck binary")
    p.add_argument("--init-data-apsb", action="store_true",
                   help="create a second Data APSB superblock when only 1 volume exists in a container")
    p.add_argument("--partition-name", default="macos", help="GPT partition name guard (default: macos)")
    p.add_argument("--type-guid", default="", help="GPT partition type GUID guard")
    p.add_argument("--confirm-tablet", action="store_true", help="allow block device target (explicitly authorized)")
    p.add_argument("--dry-run", action="store_true", help="inspect container and plan changes without writing")
    a = p.parse_args(raw_argv)

    res = configure_volume_group(
        a.image,
        system_name=a.system_name,
        data_name=a.data_name,
        volgroup_uuid=a.volgroup_uuid,
        apfsck_bin=a.apfsck,
        mkapfs_bin=a.mkapfs,
        init_data_apsb=a.init_data_apsb,
        dry_run=a.dry_run,
        partition_name=a.partition_name,
        type_guid=a.type_guid,
        confirm_tablet=a.confirm_tablet,
    )
    print(
        f"Volume Group {res['volgroup_uuid']}: "
        f"{res['system_volume']['name']} (S @ blk {res['system_volume']['block']}) + "
        f"{res['data_volume']['name']} (D @ blk {res['data_volume']['block']})"
        + (" [dry-run]" if res["dry_run"] else f" [apfsck={res['apfsck']}]")
    )


if __name__ == "__main__":
    main()
