#!/usr/bin/env python3
"""Verify mandatory Piano Pad 8 Pro ADT invariants on a .adt or packed boot-*.img.

Checks all 5 hard release invariants so an 8 Pro template/stock ADT regression
(wrong root disk UUID, Settings '?' missing Serial/MLB, or en1 dummy Wi-Fi MAC)
can never ship again:
  1. /  serial-number          == $PIANO_SERIAL
  2. /  mlb-serial-number      == $PIANO_MLB
  3. /chosen mac-address-wifi0 == $PIANO_WIFI0_MAC
  4. /chosen owner-systemos-uuid == 00000000-0000-0000-0000-000000000000
  5. /chosen root-matching contains $PIANO_ROOT_UUID (or default legacy/ADR-001 root UUIDs)

Identity expectations (1-3) come from the environment (config/machine.env
loaded by the caller, or PIANO_SERIAL / PIANO_MLB / PIANO_WIFI0_MAC).
When they are unset, checks 1-3 are skipped with a warning instead of
failing against a placeholder.

Exit codes:
  0 = PASS (all 5 invariants satisfied)
  1 = FAIL (invariant violation or invalid ADT)
"""

from __future__ import annotations

import hashlib
import os
import struct
import sys
from pathlib import Path

EXPECTED_SERIAL = os.environ.get("PIANO_SERIAL")
EXPECTED_MLB = os.environ.get("PIANO_MLB")
_wifi0_mac = os.environ.get("PIANO_WIFI0_MAC")
EXPECTED_WIFI0_MAC = (
    bytes.fromhex(_wifi0_mac.replace(":", "")) if _wifi0_mac else None
)
EXPECTED_OWNER_SYSOS_UUID = "00000000-0000-0000-0000-000000000000"
EXPECTED_ROOT_UUIDS = (
    "54F9EA64-FF63-466F-B480-8406EF108E21",  # legacy partition root
    "44862903-2EB4-4C18-9221-7F2DA976B285",  # ADR-001 macos-vg APFS volume group root
)
EXPECTED_ROOT_UUID = os.environ.get("PIANO_ROOT_UUID") or EXPECTED_ROOT_UUIDS[0]


def parse_adt_node(buf: bytes, offset: int = 0, depth: int = 0):
    """Parse one flattened ADT node recursively without mutating buf."""
    if depth > 64 or not (0 <= offset <= len(buf) - 8):
        raise ValueError("invalid ADT node header or nesting depth")
    nprops, nchildren = struct.unpack_from("<II", buf, offset)
    if nprops == 0 or nprops > 256 or nchildren > 256:
        raise ValueError(f"implausible ADT counts ({nprops}, {nchildren}) at {hex(offset)}")
    offset += 8
    props = []
    for _ in range(nprops):
        if len(buf) - offset < 36:
            raise ValueError("truncated ADT property header")
        raw_name = buf[offset : offset + 32]
        name = raw_name.split(b"\0", 1)[0].decode("ascii")
        size = struct.unpack_from("<I", buf, offset + 32)[0] & 0x7FFFFFFF
        if size > 16 * 1024 * 1024:
            raise ValueError(f"implausible ADT property size {size}")
        end = offset + 36 + ((size + 3) & ~3)
        if end > len(buf):
            raise ValueError("truncated ADT property value or padding")
        value = buf[offset + 36 : offset + 36 + size]
        offset = end
        props.append((name, value))
    children = []
    for _ in range(nchildren):
        child, offset = parse_adt_node(buf, offset, depth + 1)
        children.append(child)
    return (props, children), offset


def extract_adt_bytes(data: bytes):
    """Extract raw ADT slice from a standalone .adt or packed boot-*.img."""
    # Try offset 0 first for standalone .adt files
    try:
        tree, end = parse_adt_node(data, 0)
        if end == len(data) and dict(tree[0]).get("name", b"").rstrip(b"\0") == b"device-tree":
            return data, tree, 0
    except (ValueError, UnicodeDecodeError):
        pass

    # For packed boot images, scan 4-byte offsets preceding each "device-tree\0" hit
    start_search = 0
    while True:
        hit = data.find(b"device-tree\0", start_search)
        if hit < 0:
            break
        lo = max(0, (hit - 256) & ~3)
        for off in range(lo, hit, 4):
            try:
                tree, end = parse_adt_node(data, off)
                if dict(tree[0]).get("name", b"").rstrip(b"\0") == b"device-tree":
                    return data[off:end], tree, off
            except (ValueError, UnicodeDecodeError):
                continue
        start_search = hit + 12

    raise ValueError("no valid embedded or standalone ADT (root name='device-tree') found")


def decode_cstr(raw: bytes | None) -> str:
    if raw is None:
        return "<missing>"
    return raw.rstrip(b"\0").decode("utf-8", errors="replace")


def check_invariants(path: Path) -> int:
    data = path.read_bytes()
    adt_bytes, tree, offset = extract_adt_bytes(data)
    adt_sha = hashlib.sha256(adt_bytes).hexdigest()

    root_props = dict(tree[0])
    chosen_nodes = [
        dict(cprops)
        for cprops, _ in tree[1]
        if dict(cprops).get("name", b"").rstrip(b"\0") == b"chosen"
    ]

    failures = []
    if len(chosen_nodes) != 1:
        failures.append(f"/chosen node count={len(chosen_nodes)} (expected 1)")
        chosen = {}
    else:
        chosen = chosen_nodes[0]

    serial = decode_cstr(root_props.get("serial-number"))
    mlb = decode_cstr(root_props.get("mlb-serial-number"))
    wifi_mac = chosen.get("mac-address-wifi0")
    owner_uuid = decode_cstr(chosen.get("owner-systemos-uuid"))
    root_matching = decode_cstr(chosen.get("root-matching"))

    if EXPECTED_SERIAL and serial != EXPECTED_SERIAL:
        failures.append(f"/ serial-number={serial!r} (expected {EXPECTED_SERIAL!r})")
    if EXPECTED_MLB and mlb != EXPECTED_MLB:
        failures.append(f"/ mlb-serial-number={mlb!r} (expected {EXPECTED_MLB!r})")
    if EXPECTED_WIFI0_MAC and wifi_mac != EXPECTED_WIFI0_MAC:
        got_hex = wifi_mac.hex() if wifi_mac is not None else "<missing>"
        failures.append(
            f"/chosen mac-address-wifi0={got_hex} (expected {EXPECTED_WIFI0_MAC.hex()})"
        )
    if not (EXPECTED_SERIAL and EXPECTED_MLB and EXPECTED_WIFI0_MAC):
        print(
            f"WARN [{path}]: PIANO_SERIAL/PIANO_MLB/PIANO_WIFI0_MAC not set; "
            "identity checks 1-3 skipped",
            file=sys.stderr,
        )
    if owner_uuid != EXPECTED_OWNER_SYSOS_UUID:
        failures.append(
            f"/chosen owner-systemos-uuid={owner_uuid!r} (expected {EXPECTED_OWNER_SYSOS_UUID!r})"
        )
    env_root = os.environ.get("PIANO_ROOT_UUID")
    expected_roots = (env_root,) if env_root else EXPECTED_ROOT_UUIDS
    matched_root = next((u for u in expected_roots if u in root_matching), None)
    if matched_root is None:
        failures.append(
            f"/chosen root-matching={root_matching!r} (expected one of {expected_roots!r})"
        )

    loc = "standalone" if offset == 0 else f"offset {hex(offset)}"
    if failures:
        print(f"FAIL [{path}] ({loc}, adt_bytes={len(adt_bytes)}, adt_sha256={adt_sha}):")
        for f in failures:
            print(f"  - {f}")
        return 1

    wifi_str = wifi_mac.hex() if wifi_mac is not None else "<missing>"
    print(
        f"PASS [{path}] ({loc}, adt_bytes={len(adt_bytes)}, adt_sha256={adt_sha}): "
        f"serial={serial} mlb={mlb} wifi0={wifi_str} "
        f"owner-systemos-uuid={owner_uuid} root-uuid={matched_root}"
    )
    return 0


def main(argv: list[str]) -> int:
    if len(argv) < 2:
        print("usage: check-piano-adt-invariants.py <adt-or-boot-img> [...]", file=sys.stderr)
        return 2
    rc = 0
    for arg in argv[1:]:
        try:
            rc |= check_invariants(Path(arg))
        except (OSError, ValueError) as exc:
            print(f"FAIL [{arg}]: {exc}", file=sys.stderr)
            rc = 1
    return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv))
