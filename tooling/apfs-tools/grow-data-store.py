#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Adapted from Droid-VM/macOS-DroidVM and yzddmr6/onepluspad-2pro-macos (image/apfs-tools/scripts/grow-data-store.py)
# with Windows (#37) & protected-partition hard guards for Xiaomi Pad 8 Pro (piano).
"""Grow an offline APFS container in place and verify it with apfsck.

  grow-data-store.py grow CONTAINER [--target-bytes BYTES] [--apfsck PATH]
  grow-data-store.py CONTAINER [--target-bytes BYTES] [--apfsck PATH]

Safety:
  - Refuses protected partitions (`windows` #37 / Microsoft Basic Data / ESP / Android / Linux).
  - Refuses block devices (`/dev/*`) unless `--confirm-tablet` is supplied.
  - Updates `NXSB` (latest checkpoint + block 0), `spaceman_phys_t`, `cib` blocks, and the
    contiguous internal pool for genuine APFS containers, and verifies unconditionally with `apfsck`.
"""
from __future__ import annotations

import argparse
import importlib.util
import mmap
import os
import struct
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
PAGE = 4096
NXSB, SPACEMAN, CIB, CHECKPOINT_MAP = 0x1, 0x5, 0x7, 0xC


def _load_add_volumes():
    spec = importlib.util.spec_from_file_location("apfs_add_volumes", HERE / "apfs-add-volumes.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def fletcher64(data: bytes) -> bytes:
    lo = hi = 0
    for (word,) in struct.iter_unpack("<I", data):
        lo = (lo + word) % 0xFFFFFFFF
        hi = (hi + lo) % 0xFFFFFFFF
    c0 = 0xFFFFFFFF - ((lo + hi) % 0xFFFFFFFF)
    c1 = 0xFFFFFFFF - ((lo + c0) % 0xFFFFFFFF)
    return struct.pack("<II", c0, c1)


def spaceman_expect(block_size: int, blocks: int) -> dict:
    """Space manager layout APFS expects for a container of `blocks` blocks."""
    per_chunk = 8 * block_size
    per_cib = (block_size - 40) >> 5
    per_cab = (block_size - 40) >> 3
    chunks = (blocks + per_chunk - 1) // per_chunk
    cibs = (chunks + per_cib - 1) // per_cib
    cabs = (cibs + per_cab - 1) // per_cab
    cabs = 0 if cabs == 1 else cabs
    ip_blocks = 3 * (cibs + chunks + cabs)
    ip_bm_blocks = (((ip_blocks + 63) >> 3 & ~7) + block_size - 1) // block_size
    unit = (block_size - 96) & 0xFFFF
    per_node = (block_size - 96 - ((((18725 * (unit >> 2)) >> 15) & 0x3FFC) + 28 & 0x7FE0)) // 0x30
    cap = 0x200000 // block_size
    rounding, shift = (15, 4) if blocks >= 0x100000 else (31, 5) if blocks >= 0x40000 else (63, 6)

    def node_limit(entries: int) -> int:
        limit = min((per_node - 1 + entries) // per_node, cap)
        return 3 if limit == 2 else limit

    main_limit = node_limit((blocks + rounding) >> shift)
    ip_entries = (ip_blocks + 15) >> 4 if blocks >> 20 else (ip_blocks + 31) >> 5 if blocks >> 18 else (ip_blocks + 63) >> 6
    return {
        "per_chunk": per_chunk,
        "per_cib": per_cib,
        "per_cab": per_cab,
        "chunks": chunks,
        "cibs": cibs,
        "cabs": cabs,
        "ip_blocks": ip_blocks,
        "ip_bm_blocks": ip_bm_blocks,
        "ip_fq_node_limit": node_limit(ip_entries),
        "main_fq_node_limit": main_limit,
    }


def max_volumes(size: int) -> int:
    """apfsprogs `get_max_volumes`: one volume per 512 MiB, rounded up, capped at 100."""
    volumes = (size + 512 * 1024 * 1024 - 1) // (512 * 1024 * 1024)
    return min(max(volumes, 1), 100)


class Image:
    def __init__(self, path: str | Path, offset: int = 0, length: int | None = None):
        self.handle = open(path, "r+b")
        if length is None:
            length = os.lseek(self.handle.fileno(), 0, os.SEEK_END) - offset
        self.map = mmap.mmap(self.handle.fileno(), length, offset=offset)
        self.changed: set[int] = set()

    def block(self, number: int, kind: int | None = None) -> bytearray:
        data = bytearray(self.map[number * PAGE:(number + 1) * PAGE])
        if fletcher64(bytes(data[8:])) != data[:8]:
            raise SystemExit(f"checksum mismatch at block {number}")
        if kind is not None and struct.unpack_from("<I", data, 24)[0] & 0xFFFF != kind:
            raise SystemExit(f"block {number}: not object type {kind:#x}")
        return data

    def put(self, number: int, data: bytearray) -> None:
        data[:8] = fletcher64(bytes(data[8:]))
        self.map[number * PAGE:(number + 1) * PAGE] = bytes(data)
        self.changed.add(number)

    def close(self) -> None:
        try:
            self.map.flush()
        finally:
            self.map.close()
            self.handle.close()


class Checkpoint:
    """Latest checkpoint of the APFS container in `image`."""

    def __init__(self, image: Image):
        self.block0 = image.block(0, NXSB)
        desc_blocks, = struct.unpack_from("<I", self.block0, 104)
        desc_base, = struct.unpack_from("<q", self.block0, 112)
        if desc_blocks & 0x80000000:
            raise SystemExit("checkpoint descriptor area not contiguous: unsupported")
        latest = None
        for index in range(desc_blocks):
            data = bytearray(image.map[(desc_base + index) * PAGE:(desc_base + index + 1) * PAGE])
            if data[32:36] == b"NXSB" and fletcher64(bytes(data[8:])) == data[:8]:
                xid, = struct.unpack_from("<Q", data, 16)
                if latest is None or xid > latest[0]:
                    latest = (xid, desc_base + index, data)
        if latest is None:
            raise SystemExit("no valid NXSB found in checkpoint descriptor area")
        self.xid, self.sb_block, self.sb = latest
        desc_index, desc_len = struct.unpack_from("<II", self.sb, 136)
        self.maps: dict[int, tuple[int, int]] = {}
        for k in range(desc_len):
            cpm = image.block(desc_base + (desc_index + k) % desc_blocks)
            if struct.unpack_from("<I", cpm, 24)[0] & 0xFFFF != CHECKPOINT_MAP:
                continue
            count, = struct.unpack_from("<I", cpm, 36)
            for e in range(count):
                _, _, size, _, _, oid, paddr = struct.unpack_from("<IIIIQQQ", cpm, 40 + 40 * e)
                self.maps[oid] = (paddr, size)

    def put_superblock(self, image: Image) -> None:
        image.put(self.sb_block, self.sb)
        self.block0[:] = self.sb
        image.put(0, self.block0)


def bit(data: bytearray | bytes | memoryview, index: int, value: int | None = None):
    if value is None:
        return data[index // 8] >> (index % 8) & 1
    if value:
        data[index // 8] |= 1 << (index % 8)
    else:
        data[index // 8] &= ~(1 << (index % 8)) & 0xFF
    return value


def grow_internal_pool(image: Image, sm: bytearray, cibs: list, maps: dict, first_new_chunk: int, entries: int) -> None:
    per_chunk, per_cib = struct.unpack_from("<II", sm, 36)
    old_count, = struct.unpack_from("<Q", sm, 152)
    bm_size, _bm_blocks, bm_base, old_base = struct.unpack_from("<IIQQ", sm, 160)
    need = 3 * entries
    new = [entry for entry in cibs if entry[0] is None]
    if old_count >= need and not new:
        return
    if old_count >= need or old_count + 1 + len(new) > need:
        raise SystemExit(f"internal pool of {old_count} blocks for {need}, {len(new)} new: unsupported")
    if bm_size != 1 or need > 8 * PAGE or need >= per_chunk:
        raise SystemExit(f"internal pool of {need} blocks: unsupported")

    def info(chunk: int):
        return cibs[chunk // per_cib][1], 40 + 32 * (chunk % per_cib)

    new_base = first_new_chunk * per_chunk
    shift = new_base - old_base
    moved = lambda addr: addr + shift if old_base <= addr < old_base + old_count else addr  # noqa: E731

    fq_oid, = struct.unpack_from("<Q", sm, 200 + 8)
    fq_block, fq_size = maps[fq_oid]
    node = image.block(fq_block)
    flags, level, nkeys = struct.unpack_from("<HHI", node, 32)
    toc_off, toc_len = struct.unpack_from("<HH", node, 40)
    if fq_size != PAGE or flags & 7 != 7 or level:
        raise SystemExit(f"internal-pool free queue node flags {flags:#x} level {level}: unsupported")
    keys = 56 + toc_off + toc_len
    for index in range(nkeys):
        k, _ = struct.unpack_from("<HH", node, 56 + toc_off + 4 * index)
        _xid, paddr = struct.unpack_from("<QQ", node, keys + k)
        struct.pack_into("<Q", node, keys + k + 8, moved(paddr))
    image.put(fq_block, node)

    for offset in range(old_count):
        image.map[(new_base + offset) * PAGE:(new_base + offset + 1) * PAGE] = (
            image.map[(old_base + offset) * PAGE:(old_base + offset + 1) * PAGE]
        )
        image.changed.add(new_base + offset)
    for entry in cibs:
        if entry[0] is not None:
            entry[0] = moved(entry[0])
        data = entry[1]
        for i in range(struct.unpack_from("<I", data, 36)[0]):
            at = 40 + 32 * i
            struct.pack_into("<Q", data, at + 24, moved(struct.unpack_from("<Q", data, at + 24)[0]))

    bm_index, = struct.unpack_from("<H", sm, struct.unpack_from("<I", sm, 328)[0])
    pool_bitmap = bytearray(image.map[(bm_base + bm_index) * PAGE:(bm_base + bm_index + 1) * PAGE])
    chunk_bitmap = new_base + old_count
    bit(pool_bitmap, old_count, 1)
    for i, entry in enumerate(new):
        entry[0] = chunk_bitmap + 1 + i
        bit(pool_bitmap, old_count + 1 + i, 1)
    image.map[(bm_base + bm_index) * PAGE:(bm_base + bm_index + 1) * PAGE] = bytes(pool_bitmap)
    image.changed.add(bm_base + bm_index)

    cib_xid, = struct.unpack_from("<Q", cibs[0][1], 16)
    old_chunk, new_chunk = old_base // per_chunk, first_new_chunk
    if (old_base + old_count - 1) // per_chunk != old_chunk:
        raise SystemExit("the old internal pool spans chunks: unsupported")
    cib, at = info(old_chunk)
    _, _, _, free, bitmap_addr = struct.unpack_from("<QQIIQ", cib, at)
    data = bytearray(image.map[bitmap_addr * PAGE:(bitmap_addr + 1) * PAGE])
    for b in range(old_base, old_base + old_count):
        if not bit(data, b - old_chunk * per_chunk):
            raise SystemExit(f"block {b} of the internal pool is free in its chunk")
        bit(data, b - old_chunk * per_chunk, 0)
    image.map[bitmap_addr * PAGE:(bitmap_addr + 1) * PAGE] = bytes(data)
    image.changed.add(bitmap_addr)
    struct.pack_into("<Q", cib, at, cib_xid)
    struct.pack_into("<I", cib, at + 20, free + old_count)

    data = bytearray(PAGE)
    for b in range(need):
        bit(data, b, 1)
    image.map[chunk_bitmap * PAGE:(chunk_bitmap + 1) * PAGE] = bytes(data)
    image.changed.add(chunk_bitmap)
    cib, at = info(new_chunk)
    _, _, count, free, _ = struct.unpack_from("<QQIIQ", cib, at)
    struct.pack_into("<QQIIQ", cib, at, cib_xid, new_chunk * per_chunk, count, free - need, chunk_bitmap)
    dev_free, = struct.unpack_from("<Q", sm, 48 + 24)
    struct.pack_into("<Q", sm, 48 + 24, dev_free + old_count - need)
    struct.pack_into("<Q", sm, 152, need)
    struct.pack_into("<Q", sm, 176, new_base)


def grow_container_checkpoint(image: Image, blocks: int) -> set[int]:
    """Grow a real checkpoint/spaceman APFS container in place to `blocks` 4 KiB blocks."""
    cp = Checkpoint(image)
    _xid, sb_block, sb, maps, block0 = cp.xid, cp.sb_block, cp.sb, cp.maps, cp.block0
    old_blocks, = struct.unpack_from("<Q", sb, 40)
    if blocks <= old_blocks:
        raise SystemExit(f"REFUSED: the container already has {old_blocks} blocks (requested {blocks})")
    spaceman_oid, = struct.unpack_from("<Q", sb, 152)
    spaceman_block, size = maps.get(spaceman_oid, (None, 0))
    if spaceman_block is None or size != PAGE:
        raise SystemExit(f"space manager: {spaceman_block} of {size} bytes: unsupported")
    sm = image.block(spaceman_block, SPACEMAN)
    block_size, per_chunk, per_cib = struct.unpack_from("<III", sm, 32)
    dev_blocks, dev_chunks, cib_count, cab_count, dev_free, addr_offset = struct.unpack_from("<QQIIQI", sm, 48)
    if block_size != PAGE or dev_blocks != old_blocks or cab_count:
        raise SystemExit(f"space manager layout unsupported: bs {block_size} blocks {dev_blocks} cabs {cab_count}")
    chunks = (blocks + per_chunk - 1) // per_chunk
    new_cib_count = (chunks + per_cib - 1) // per_cib
    if new_cib_count != cib_count and addr_offset + 8 * new_cib_count > PAGE:
        raise SystemExit(f"{chunks} chunks need {new_cib_count} chunk-info blocks: no room for their addresses")

    cibs = [[block, image.block(block, CIB)] for block in struct.unpack_from(f"<{cib_count}Q", sm, addr_offset)]
    cib_xid, = struct.unpack_from("<Q", cibs[-1][1], 16)
    cibs += [[None, bytearray(PAGE)] for _ in range(new_cib_count - cib_count)]
    added = 0
    if old_blocks % per_chunk:
        last = dev_chunks - 1
        cib, at = cibs[last // per_cib][1], 40 + 32 * (last % per_cib)
        _, addr, count, free, bitmap = struct.unpack_from("<QQIIQ", cib, at)
        grown = min(per_chunk, blocks - addr)
        if bitmap:
            data = image.map[bitmap * PAGE:(bitmap + 1) * PAGE]
            if any(bit(data, b) for b in range(count, grown)):
                raise SystemExit(f"chunk {last}: blocks past its end marked used")
        struct.pack_into("<QQIIQ", cib, at, cib_xid, addr, grown, free + grown - count, bitmap)
        added += grown - count
    for chunk in range(dev_chunks, chunks):
        count = min(per_chunk, blocks - chunk * per_chunk)
        struct.pack_into("<QQIIQ", cibs[chunk // per_cib][1], 40 + 32 * (chunk % per_cib), cib_xid, chunk * per_chunk, count, count, 0)
        added += count
    for number, (_, data) in enumerate(cibs):
        if number >= cib_count:
            struct.pack_into("<QII", data, 16, cib_xid, 0x40000000 | CIB, 0)
        struct.pack_into("<II", data, 32, number, min(per_cib, chunks - number * per_cib))
    struct.pack_into("<QQI", sm, 48, blocks, chunks, new_cib_count)

    tier2_cibs, tier2_cabs = struct.unpack_from("<II", sm, 96 + 16)
    tier2_offset, = struct.unpack_from("<I", sm, 96 + 32)
    if tier2_offset < addr_offset + 8 * new_cib_count:
        if tier2_cibs or tier2_cabs or addr_offset + 8 * new_cib_count > PAGE:
            raise SystemExit(f"no room for {new_cib_count} chunk-info addresses before tier-2 array at {tier2_offset}")
        struct.pack_into("<I", sm, 96 + 32, addr_offset + 8 * new_cib_count)
    struct.pack_into("<Q", sm, 48 + 24, dev_free + added)

    expect = spaceman_expect(block_size, blocks)
    if (expect["chunks"], expect["cibs"], expect["cabs"], expect["per_chunk"], expect["per_cib"]) != (
        chunks, new_cib_count, 0, per_chunk, per_cib
    ):
        raise SystemExit(f"APFS expects {expect}: unsupported")
    struct.pack_into("<H", sm, 200 + 24, expect["ip_fq_node_limit"])
    struct.pack_into("<H", sm, 200 + 40 + 24, expect["main_fq_node_limit"])
    grow_internal_pool(image, sm, cibs, maps, dev_chunks, chunks + new_cib_count)

    ip_count, = struct.unpack_from("<Q", sm, 152)
    ip_bm_size, = struct.unpack_from("<I", sm, 160)
    if ip_count != expect["ip_blocks"] or ip_bm_size != expect["ip_bm_blocks"]:
        raise SystemExit(f"internal pool {ip_count} blocks, bitmap {ip_bm_size}: APFS expects {expect}")
    for number, (block, data) in enumerate(cibs):
        struct.pack_into("<Q", data, 8, block)
        struct.pack_into("<Q", sm, addr_offset + 8 * number, block)
        image.put(block, data)
    for number, data in ((sb_block, sb), (0, block0)):
        struct.pack_into("<Q", data, 40, blocks)
        struct.pack_into("<I", data, 180, max_volumes(blocks * PAGE))
        image.put(number, data)
    image.put(spaceman_block, sm)
    return image.changed


def grow_container(
    image: Path,
    *,
    target_bytes: int | None = None,
    apfsck_bin: Path | None = None,
    dry_run: bool = False,
    partition_name: str = "macos",
    type_guid: str = "",
    confirm_tablet: bool = False,
) -> dict:
    av = _load_add_volumes()
    av._guard_target(image, partition_name, type_guid, confirm_tablet)

    with image.open("rb") as fp:
        fp.seek(0, os.SEEK_END)
        file_size = fp.tell()
        fp.seek(0)
        nx_raw = fp.read(4096)
        nx = av.parse_nx_superblock(nx_raw)
        if not nx["cksum_valid"]:
            raise SystemExit(f"{image}: NXSB Fletcher-64 checksum invalid; refusing resize")
        bs = nx["block_size"]
        if bs != 4096:
            fp.seek(0)
            nx_raw = fp.read(bs)
            nx = av.parse_nx_superblock(nx_raw)

    desired_bytes = file_size if target_bytes is None else target_bytes
    if desired_bytes % bs != 0:
        raise SystemExit(f"target size {desired_bytes} is not aligned to APFS block size {bs}")
    new_blocks = desired_bytes // bs
    old_blocks = nx["block_count"]
    if new_blocks < old_blocks:
        raise SystemExit(
            f"REFUSED: offline grow_container cannot shrink container ({new_blocks} < {old_blocks} blocks)"
        )

    plan = {
        "image": str(image),
        "block_size": bs,
        "old_blocks": old_blocks,
        "new_blocks": new_blocks,
        "old_bytes": old_blocks * bs,
        "new_bytes": new_blocks * bs,
        "dry_run": dry_run,
    }
    if dry_run:
        return plan

    apfsck = av.find_apfsck(apfsck_bin)
    if new_blocks > old_blocks:
        if file_size < new_blocks * bs:
            with image.open("r+b") as fp:
                fp.truncate(new_blocks * bs)
        desc_blocks = struct.unpack_from("<I", nx_raw, 104)[0]
        if desc_blocks > 0:
            if bs != PAGE:
                raise SystemExit(f"unsupported APFS block size {bs} for checkpoint grow")
            img_obj = Image(image)
            try:
                changed = grow_container_checkpoint(img_obj, new_blocks)
                plan["changed_blocks"] = sorted(changed)
            finally:
                img_obj.close()
        else:
            # Minimal single-block synthetic container fixture (no checkpoint descriptor area)
            with image.open("r+b") as fp:
                nx_mut = bytearray(nx_raw)
                struct.pack_into("<Q", nx_mut, 0x28, new_blocks)
                av.stamp_apfs_cksum(nx_mut)
                fp.seek(0)
                fp.write(bytes(nx_mut))
                fp.flush()

    proc = subprocess.run([str(apfsck), str(image)], capture_output=True, text=True)
    if proc.returncode != 0:
        raise SystemExit(
            f"apfsck failed (exit {proc.returncode}) after resize on {image}:\n{proc.stdout}\n{proc.stderr}"
        )
    plan["apfsck"] = "PASS"
    return plan


def main(argv: list[str] | None = None) -> None:
    raw_argv = list(sys.argv[1:] if argv is None else argv)
    if raw_argv and raw_argv[0] == "grow":
        raw_argv = raw_argv[1:]

    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("image", type=Path, help="offline APFS container image or authorized macos partition")
    p.add_argument("--target-bytes", type=lambda v: int(v, 0), default=None,
                   help="target container size in bytes (default: current image size)")
    p.add_argument("--apfsck", type=Path, default=None, help="path to patched apfsck binary")
    p.add_argument("--partition-name", default="macos", help="GPT partition name guard (default: macos)")
    p.add_argument("--type-guid", default="", help="GPT partition type GUID guard")
    p.add_argument("--confirm-tablet", action="store_true", help="allow block device target (explicitly authorized)")
    p.add_argument("--dry-run", action="store_true", help="compute resize plan without modifying image")
    a = p.parse_args(raw_argv)

    res = grow_container(
        a.image,
        target_bytes=a.target_bytes,
        apfsck_bin=a.apfsck,
        dry_run=a.dry_run,
        partition_name=a.partition_name,
        type_guid=a.type_guid,
        confirm_tablet=a.confirm_tablet,
    )
    print(
        f"{res['image']}: {res['old_blocks']} -> {res['new_blocks']} blocks "
        f"({res['old_bytes']} -> {res['new_bytes']} bytes)"
        + (" [dry-run]" if res["dry_run"] else f" [apfsck={res['apfsck']}]")
    )


if __name__ == "__main__":
    main()
