#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Record layout adapted from sqlsec/Snapdragon-Hackintosh dynamic-island
# trust module (MIT): 24B trust_cache_module header (u32 version, 16B uuid,
# u32 num_entries) followed by num_entries sorted 24B records (20B CDHash +
# u8 type + 3B pad).
"""Extend a golden kernel.macho.trustcache with re-pinned CDHashes.

Container layout (mirrors tools/check-kc-gates.py parse_trustcache): a u32
module count followed by that many u32 module offsets; each module body starts
with a 24-byte Apple trust_cache_module header (`<I16sI`: version 1 or 2,
16-byte UUID, u32 num_entries) followed by `num_entries` 24-byte records.

The append is a full table rewrite, never a byte-tail splice:

1. Parse the outer module offset table and validate the target module header
   (`version in (1, 2)` and `len(body) == 24 + num_entries * 24`).
2. Append the given records (20B CDHash + u8 type 2 + 3B pad) to the target
   module's entry list (strictly after the 24-byte header).
3. Re-sort that module's entries by 20B CDHash ascending and deduplicate
   — the XNU runtime binary-searches each module, so order is a contract,
   and update the header's `num_entries` to match the deduplicated count.
4. Rewrite the outer module count and offset table from scratch.
5. Re-run fail-closed self-check across every module: header version/length
   parity (`len(body) == 24 + num_entries * 24`), sorted entries, every
   pre-existing expected CDHash still present, the new CDHashes present, and
   total entry count >= `min_entries` (10000 by default).

Inputs and outputs are out-of-repo paths chosen by the caller (the
golden trustcache lives in the seed/golden layer, e.g. /Volumes/ExtSSD).
"""
from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

MODULE_HEADER_SIZE = 24   # u32 version + 16B uuid + u32 num_entries
RECORD_SIZE = 24          # 20B CDHash + u8 type + 3B pad
CDHASH_SIZE = 20
TYPE_TRUST = 2
DEFAULT_MIN_ENTRIES = 10000   # == check-kc-gates.py MIN_TRUST_ENTRIES


class TrustError(ValueError):
    """A fail-closed check refused the trustcache edit."""


def parse_table(data: bytes):
    """Return (count, offsets, segments) where segments are (start, end)."""
    if len(data) < 8:
        raise TrustError("trustcache too small")
    count = struct.unpack_from("<I", data, 0)[0]
    if count == 0 or count > 10000 or 4 + 4 * count > len(data):
        raise TrustError(f"implausible trustcache segment count {count}")
    offsets = struct.unpack_from(f"<{count}I", data, 4)
    segments = []
    for i, start in enumerate(offsets):
        end = offsets[i + 1] if i + 1 < count else len(data)
        if end < start or start > len(data):
            raise TrustError(f"segment {i} offsets not monotonic or out of bounds")
        segments.append((start, min(end, len(data))))
    return count, offsets, segments


def parse_module(body: bytes, index: int = 0):
    """Return (version, uuid_bytes, records) for one trust_cache_module."""
    if len(body) < MODULE_HEADER_SIZE:
        raise TrustError(f"module {index} too small ({len(body)} bytes)")
    version, uuid_bytes, num_entries = struct.unpack_from("<I16sI", body, 0)
    if version not in (1, 2):
        raise TrustError(f"module {index} unsupported trustcache version {version}")
    expected_len = MODULE_HEADER_SIZE + num_entries * RECORD_SIZE
    if len(body) != expected_len:
        raise TrustError(
            f"module {index} size mismatch: len={len(body)} != 24 + {num_entries}*24 ({expected_len})"
        )
    entries = body[MODULE_HEADER_SIZE:]
    records = [entries[i:i + RECORD_SIZE] for i in range(0, len(entries), RECORD_SIZE)]
    return version, uuid_bytes, records


def build_record(cdhash: bytes, rec_type: int = TYPE_TRUST) -> bytes:
    if len(cdhash) != CDHASH_SIZE:
        raise TrustError(f"CDHash must be {CDHASH_SIZE} bytes, got {len(cdhash)}")
    return struct.pack("<20sB3x", cdhash, rec_type)


def _cdhash_of(record: bytes) -> bytes:
    return record[:CDHASH_SIZE]


def append_records(data: bytes, cdhashes, segment: int = 0,
                   rec_type: int = TYPE_TRUST) -> bytes:
    """Append records to one module, preserving its 24B header and updating num_entries.

    The whole outer table (count, offset array, bodies) is rebuilt; nothing is
    spliced onto the byte tail.
    """
    count, _offsets, segments = parse_table(data)
    if not (0 <= segment < count):
        raise TrustError(f"segment {segment} outside 0..{count - 1}")
    bodies = [data[start:end] for start, end in segments]

    version, uuid_bytes, existing = parse_module(bodies[segment], index=segment)

    incoming = []
    for h in cdhashes:
        raw = bytes.fromhex(h) if isinstance(h, str) else bytes(h)
        if len(raw) != CDHASH_SIZE:
            raise TrustError(f"CDHash must be {CDHASH_SIZE} bytes, got {len(raw)}")
        incoming.append(build_record(raw, rec_type))

    # XNU binary-search contract: 20B CDHash ascending, no duplicates.
    seen = set()
    ordered = []
    for record in sorted(existing + incoming, key=_cdhash_of):
        digest = _cdhash_of(record)
        if digest in seen:
            continue
        seen.add(digest)
        ordered.append(record)

    header = struct.pack("<I16sI", version, uuid_bytes, len(ordered))
    bodies[segment] = header + b"".join(ordered)

    header_size = 4 + 4 * count
    offsets = []
    cursor = header_size
    for body in bodies:
        offsets.append(cursor)
        cursor += len(body)
    out = struct.pack(f"<I{count}I", count, *offsets)
    out += b"".join(bodies)
    return out


def self_check(data: bytes, expected_present=(), min_entries: int = DEFAULT_MIN_ENTRIES):
    """Fail-closed validation across every module: header/size parity, order, presence, floor."""
    _count, _offsets, segments = parse_table(data)
    total_entries = 0
    all_digests = set()
    for i, (start, end) in enumerate(segments):
        _version, _uuid, records = parse_module(data[start:end], index=i)
        digests = [_cdhash_of(r) for r in records]
        if digests != sorted(digests):
            raise TrustError(f"module {i} entries are not sorted ascending by CDHash")
        total_entries += len(records)
        all_digests.update(digests)
    if total_entries < min_entries:
        raise TrustError(f"entries {total_entries} below minimum {min_entries}")
    for digest in expected_present:
        raw = bytes.fromhex(digest) if isinstance(digest, str) else bytes(digest)
        if raw not in all_digests:
            raise TrustError(f"expected CDHash {digest if isinstance(digest, str) else raw.hex()} not present")
    return total_entries


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--trustcache", required=True, type=Path,
                    help="golden kernel.macho.trustcache (out-of-repo seed/golden layer)")
    ap.add_argument("--cdhash", action="append", required=True,
                    help="40-hex CDHash to register (repeat per hash)")
    ap.add_argument("--segment", type=int, default=0,
                    help="target module index (default 0)")
    ap.add_argument("--output", type=Path, default=None,
                    help="output path (default: <input>.extended)")
    ap.add_argument("--min-entries", type=int, default=DEFAULT_MIN_ENTRIES,
                    help="entry-count floor for the self-check (default 10000)")
    ap.add_argument("--expect-present", action="append", default=[],
                    help="additional 40-hex CDHash that must survive (parity)")
    args = ap.parse_args(argv)
    try:
        data = args.trustcache.read_bytes()
        before_entries = self_check(data, min_entries=args.min_entries)
        patched = append_records(data, args.cdhash, segment=args.segment)
        entries = self_check(patched,
                             expected_present=list(args.expect_present) + list(args.cdhash),
                             min_entries=args.min_entries)
        out = args.output or args.trustcache.with_suffix(args.trustcache.suffix + ".extended")
        out.write_bytes(patched)
        print(f"trustcache extended: entries {before_entries} -> {entries}, wrote {out}")
        return 0
    except (OSError, ValueError, struct.error) as error:
        ap.error(str(error))


if __name__ == "__main__":
    sys.exit(main())
