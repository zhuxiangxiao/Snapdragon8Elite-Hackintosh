#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pack a directory tree of .nmir3 shader cache blobs into a single sorted NMAIRPK1 file."""
from __future__ import annotations

import argparse
import hashlib
import os
import struct
import sys
from pathlib import Path

NMAC_MAGIC = 0x43414D4E
FLATPACK_MAGIC = b"NMAIRFP1"
FLATPACK_REC_MAGIC = 0x5250464E
PACK_MAGIC = b"NMAIRPK1"
K_PACK_MAX_ENTRIES = 1 << 20
K_MAX_CACHE_FILE_BYTES = 64 * 1024 * 1024
K_PACK_MAX_FILE_BYTES = 256 * 1024 * 1024


def _ingest_nmac_blob(entries: dict[bytes, bytes], blob: bytes, src_label: str) -> None:
    if len(blob) < 128 or len(blob) > K_MAX_CACHE_FILE_BYTES:
        raise ValueError(f"Out-of-range .nmir3 entry: {src_label} ({len(blob)} bytes)")
    magic = struct.unpack_from("<I", blob, 0)[0]
    if magic != NMAC_MAGIC:
        raise ValueError(f"Bad NMAC magic in {src_label}: 0x{magic:08x}")
    key = blob[64:96]
    if key in entries and entries[key] != blob:
        raise ValueError(f"Conflicting duplicate key for {src_label}")
    entries[key] = blob


def _ingest_flatpack_file(entries: dict[bytes, bytes], fp_path: Path) -> None:
    raw = fp_path.read_bytes()
    if len(raw) < 16 or raw[:8] != FLATPACK_MAGIC:
        return
    ver, rsv = struct.unpack_from("<II", raw, 8)
    if ver != 1 or rsv != 0:
        return
    off = 16
    while off + 40 <= len(raw):
        rmagic, blen = struct.unpack_from("<II", raw, off)
        aligned = (blen + 7) & ~7
        if rmagic != FLATPACK_REC_MAGIC or blen < 128 or blen > K_MAX_CACHE_FILE_BYTES or off + 40 + aligned > len(raw):
            break
        rec_key = raw[off + 8 : off + 40]
        blob = raw[off + 40 : off + 40 + blen]
        if blob[64:96] == rec_key:
            _ingest_nmac_blob(entries, blob, f"{fp_path}@{off}")
        off += 40 + aligned


def pack_dir(stage_dir: Path, out_path: Path) -> tuple[int, int, str]:
    entries: dict[bytes, bytes] = {}
    for p in sorted(stage_dir.rglob("*.nmir3")):
        if p.is_file():
            _ingest_nmac_blob(entries, p.read_bytes(), str(p))
    for p in sorted(stage_dir.rglob("functions*.data")):
        if p.is_file():
            _ingest_flatpack_file(entries, p)

    keys = sorted(entries.keys())
    count = len(keys)
    if count == 0 or count > K_PACK_MAX_ENTRIES:
        raise ValueError(f"Invalid .nmir3 entry count {count} under {stage_dir} (max {K_PACK_MAX_ENTRIES})")

    table_end = 16 + count * 48
    total_bytes = table_end + sum(len(entries[k]) for k in keys)
    if total_bytes > K_PACK_MAX_FILE_BYTES:
        raise ValueError(f"Pack size {total_bytes} exceeds limit {K_PACK_MAX_FILE_BYTES}")
    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = out_path.with_suffix(out_path.suffix + f".tmp.{os.getpid()}")
    h = hashlib.sha256()
    with tmp_path.open("wb") as f:
        hdr = PACK_MAGIC + struct.pack("<II", count, 0)
        f.write(hdr)
        h.update(hdr)
        offset = table_end
        for key in keys:
            sz = len(entries[key])
            rec = key + struct.pack("<QQ", offset, sz)
            f.write(rec)
            h.update(rec)
            offset += sz
        for key in keys:
            blob = entries[key]
            f.write(blob)
            h.update(blob)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp_path, out_path)
    return count, out_path.stat().st_size, h.hexdigest()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--stage-dir", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()
    count, size, sha = pack_dir(args.stage_dir, args.out)
    print(f"Packed {count} .nmir3 shaders -> {args.out} ({size / (1024 * 1024):.2f} MiB, sha256={sha})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
