#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline APFS container grow/resize helper with Windows (#37) & protected-partition hard guards.

Resizes the `NXSB` container superblock (`nx_block_count`) to fill an expanded container image
or explicit target byte/block boundary, recomputes the APFS Fletcher-64 checksum (`o_cksum`),
and verifies the result with `apfsck`.
"""
from __future__ import annotations

import argparse
import importlib.util
import os
import struct
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent


def _load_add_volumes():
    spec = importlib.util.spec_from_file_location("apfs_add_volumes", HERE / "apfs-add-volumes.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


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

    with image.open("r+b" if not dry_run else "rb") as fp:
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
        if file_size < new_blocks * bs:
            fp.truncate(new_blocks * bs)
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


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("image", type=Path, help="offline APFS container image or authorized macos partition")
    p.add_argument("--target-bytes", type=lambda v: int(v, 0), default=None,
                   help="target container size in bytes (default: current image size)")
    p.add_argument("--apfsck", type=Path, default=None, help="path to patched apfsck binary")
    p.add_argument("--partition-name", default="macos", help="GPT partition name guard (default: macos)")
    p.add_argument("--type-guid", default="", help="GPT partition type GUID guard")
    p.add_argument("--confirm-tablet", action="store_true", help="allow block device target (explicitly authorized)")
    p.add_argument("--dry-run", action="store_true", help="compute resize plan without modifying image")
    a = p.parse_args()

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
