#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Link and verify an APFS Volume Group (PianoSystem [S] + Data [D]) in an offline container image.

Safety:
  - Refuses protected partitions (`windows` #37 / Microsoft Basic Data / ESP / Android / Linux),
    matching `tooling/linux/gpt-layout.py`.
  - Refuses raw block devices (`/dev/*`) unless `--confirm-tablet` is explicitly supplied.
  - Recomputes genuine APFS 64-bit Fletcher-64 (`obj_phys_t.o_cksum`) checksums for every
    modified superblock (`NXSB` and `APSB`).
  - Runs `apfsck` unconditionally after mutating the container image and fails closed if missing
    or non-zero.
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import stat
import struct
import subprocess
import sys
import uuid
from pathlib import Path

NX_MAGIC = 0x4253584E  # 'NXSB'
APFS_MAGIC = 0x42535041  # 'APSB'
OBJ_TYPE_NX_SUPERBLOCK = 0x80000001
OBJ_TYPE_FS_SUPERBLOCK = 0x4000000D

APFS_FEATURE_VOLGRP_SYSTEM_INO_SPACE = 0x00000010
APFS_VOL_ROLE_SYSTEM = 0x0001
APFS_VOL_ROLE_DATA = 0x0040

OBJECT_TYPE_BTREE = 0x00000002
OBJECT_TYPE_OMAP = 0x0000000B
OBJECT_TYPE_FSTREE = 0x0000000E
OBJECT_TYPE_BLOCKREFTREE = 0x0000000F
OBJECT_TYPE_SNAPMETATREE = 0x00000010
OBJ_VIRTUAL = 0x00000000
OBJ_PHYSICAL = 0x80000000
OBJ_NONPERSISTENT = 0x40000000  # virtual in some headers; APFS spec uses 0x00000000=virtual, 0x40000000=ephemeral, 0x80000000=physical
OBJ_TYPE_VIRTUAL_BTREE = 0x40000002
BTNODE_ROOT = 0x0001
BTNODE_LEAF = 0x0002
BTNODE_FIXED_KV_SIZE = 0x0004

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


def is_protected_partition(name: str, type_guid: str = "") -> bool:
    low = (name or "").strip().lower()
    if low in FORBIDDEN_EXACT:
        return True
    if any(low.startswith(p) for p in FORBIDDEN_PREFIXES):
        return True
    if (type_guid or "").strip().upper() in WINDOWS_TYPE_GUIDS:
        return True
    return False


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
    magic, block_size, block_count = struct.unpack_from("<III", block, 0x20)[:2] + (
        struct.unpack_from("<Q", block, 0x28)[0],
    )
    if magic != NX_MAGIC:
        raise ValueError(f"expected NXSB magic {NX_MAGIC:#x}, got {magic:#x}")
    nx_uuid = uuid.UUID(bytes=block[0x48:0x58])
    next_oid, next_xid = struct.unpack_from("<QQ", block, 0x58)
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
        "max_fs": max_fs,
        "fs_oids": fs_oids,
    }


def parse_apfs_volume(block: bytes) -> dict:
    """Parse key fields of `apfs_superblock_t` (`APSB` at `0x20`)."""
    if len(block) < 0x400:
        raise ValueError("APSB block truncated")
    cksum, oid, xid, otype, subtype = struct.unpack_from("<QQQII", block, 0)
    (magic, fs_index, features, ro_compat, incompat) = struct.unpack_from("<IIQQQ", block, 0x20)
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
    # Keep deterministic order by fs_oids when available, else block index.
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
    # Reject GPT-protected targets if someone accidentally passes a whole disk with windows #37.
    if partition_name == "" and not is_blk:
        # Check if raw file starts with GPT header at LBA 1 ("EFI PART") instead of raw NXSB.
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
    """Build a valid single-node root+leaf APFS B-tree block with Fletcher-64 checksum."""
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
        0,  # btn_level
        len(entries),
        0,  # btn_table_space.off
        toc_len,
        free_off,
        free_len,
        0,
        0,
        0,
        0,
    )
    struct.pack_into(
        "<IIIIIIQQ",
        blk,
        info_off,
        bt_flags,
        bs,
        key_size,
        val_size,
        max_k,
        max_v,
        len(entries),
        1,
    )
    return stamp_apfs_cksum(blk)


def _build_fresh_data_trees(
    bs: int,
    *,
    first_free: int,
    base_oid: int,
    xid: int,
) -> dict:
    """Allocate fresh, unaliased OMAP + B-tree blocks for a newly created Data volume."""
    data_blk = first_free
    omap_blk = first_free + 1
    omap_tree_blk = first_free + 2
    root_blk = first_free + 3
    ext_blk = first_free + 4
    snap_blk = first_free + 5

    data_vol_oid = base_oid
    data_root_oid = base_oid + 1

    # (a) OMAP header (omap_phys_t)
    omap_hdr = bytearray(bs)
    struct.pack_into("<QQQII", omap_hdr, 0, 0, omap_blk, xid, OBJ_PHYSICAL | OBJECT_TYPE_OMAP, 0)
    struct.pack_into("<IIIIQQQQQ", omap_hdr, 0x20, 0, 0, OBJ_PHYSICAL | OBJECT_TYPE_BTREE, 0, omap_tree_blk, 0, 0, 0, 0)
    stamp_apfs_cksum(omap_hdr)

    # (b) OMAP B-tree leaf node mapping data_root_oid -> root_blk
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

    # (c) FS root B-tree leaf node with root directory (CNID=2) inode
    root_ino_hdr = (3 << 60) | 2  # APFS_TYPE_INODE=3, ROOT_DIR_INO_NUM=2
    ino_key = struct.pack("<Q", root_ino_hdr)
    ino_val = struct.pack(
        "<QQQQQQQIQIIIIHHQ",
        1,          # parent_id (ROOT_DIR_PARENT)
        2,          # private_id
        0, 0, 0, 0, # create/mod/change/access timestamps
        0,          # internal_flags
        0,          # nchildren
        0,          # default_protection_class
        0,          # write_generation_counter
        0,          # bsd_flags
        0,          # uid
        0,          # gid
        0o040755,   # mode (S_IFDIR | 0755)
        0,          # pad1
        0,          # uncompressed_size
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

    # (d) Empty Extentref B-tree leaf node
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

    # (e) Empty Snap Meta B-tree leaf node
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
    """Scan container metadata blocks so freshly allocated Data trees never collide with existing ones."""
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


def configure_volume_group(
    image: Path,
    *,
    system_name: str = "PianoSystem",
    data_name: str = "Data",
    volgroup_uuid: uuid.UUID | None = None,
    apfsck_bin: Path | None = None,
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
                # Pick first distinct volume from sys_blk
                for blk, info in vols:
                    if blk != sys_blk:
                        data_blk, data_info = blk, info
                        break
        elif init_data_apsb:
            # Allocate fresh physical blocks and OIDs for Data's own OMAP + B-trees so it never aliases PianoSystem.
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
            # Fresh volume UUID + root tree types + next_obj_id for Data volume.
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
            # Write fresh Data B-tree/OMAP blocks + Data APSB, then update NXSB xid/next_oid/fs_oid[1].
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


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("image", type=Path, help="offline APFS container image or authorized macos slice")
    p.add_argument("--system-name", default="PianoSystem", help="System volume name (default: PianoSystem)")
    p.add_argument("--data-name", default="Data", help="Data volume name (default: Data)")
    p.add_argument("--volgroup-uuid", type=uuid.UUID, default=None, help="explicit APFS Volume Group UUID")
    p.add_argument("--apfsck", type=Path, default=None, help="path to patched apfsck binary")
    p.add_argument("--init-data-apsb", action="store_true",
                   help="create a second Data APSB superblock when only 1 volume exists in a container")
    p.add_argument("--partition-name", default="macos", help="GPT partition name guard (default: macos)")
    p.add_argument("--type-guid", default="", help="GPT partition type GUID guard")
    p.add_argument("--confirm-tablet", action="store_true", help="allow block device target (explicitly authorized)")
    p.add_argument("--dry-run", action="store_true", help="inspect container and plan changes without writing")
    a = p.parse_args()

    res = configure_volume_group(
        a.image,
        system_name=a.system_name,
        data_name=a.data_name,
        volgroup_uuid=a.volgroup_uuid,
        apfsck_bin=a.apfsck,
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
