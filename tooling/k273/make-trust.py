#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The 27.3 line's trust bundle (DarwinBoot's kernel.macho.trustcache sidecar: u32 count, u32 offsets[count], modules).

Two modes:
  1. Standalone pure-Linux mode (recommended for clean builds with zero 27.0.1 artifacts):
     make-trust.py --standalone STATIC.trustcache SYSTEM.trustcache APP.trustcache OUTPUT
                   [--scan-dir DIR]... [--extra-cdhash HEX40]...

     Builds an own TrustCache v2 module (deduplicated and strictly sorted in ascending
     lexicographical byte order) from any Mach-Os found in --scan-dir (e.g.
     $PIANO_K27_TREE/overlay/systemos-shims) plus explicit --extra-cdhash values, followed
     by the three 27.3 IPSW IM4P trust caches.

  2. Legacy 5-argument base-bundle mode (when preserving an existing 27.0.1 bundle's own modules):
     make-trust.py BASE_BUNDLE STATIC.trustcache SYSTEM.trustcache APP.trustcache OUTPUT

The staging tool (tooling/userland/stage.py) prepends its own module in front of these.
"""
from __future__ import annotations

import argparse
import hashlib
import struct
import sys
from pathlib import Path

D = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(D / 'tooling/k27'))
import trust_helpers  # noqa: E402


def der(data: bytes, at: int):
    tag, size = data[at], data[at + 1]
    at += 2
    if size & 128:
        count = size & 127
        size = int.from_bytes(data[at:at + count], 'big')
        at += count
    return tag, data[at:at + size], at + size


def im4p_module(path: Path | str) -> bytes:
    data = Path(path).read_bytes()
    tag, sequence, _end = der(data, 0)
    fields, cursor = [], 0
    while cursor < len(sequence):
        kind, value, cursor = der(sequence, cursor)
        fields.append((kind, value))
    if tag != 0x30 or not fields or fields[0][1] != b'IM4P' or len(fields) < 4:
        sys.exit(f'{path}: not an IM4P')
    return trust_helpers.check_v2_module(fields[3][1], str(path))


def check(module: bytes, what: str) -> bytes:
    return trust_helpers.check_v2_module(module, what)


def modules_of(bundle: bytes) -> list[bytes]:
    return trust_helpers.unpack_bundle(bundle)


def scan_macho_cdhashes(dirs: list[Path]) -> list[bytes]:
    found: list[bytes] = []
    for root in dirs:
        if not root.is_dir():
            sys.exit(f'--scan-dir {root}: directory not found')
        for p in sorted(root.rglob('*')):
            if not p.is_file() or p.is_symlink():
                continue
            head = p.read_bytes()[:4]
            if head == b'\xcf\xfa\xed\xfe':
                h = trust_helpers.cdhash(p)
                if h is not None:
                    found.append(h)
    return found


def build_standalone(
    static_tc: Path,
    system_tc: Path,
    app_tc: Path,
    output: Path,
    *,
    scan_dirs: list[Path] = (),
    extra_cdhashes: list[str] = (),
) -> bytes:
    own_hashes: list[bytes] = []
    if scan_dirs:
        own_hashes.extend(scan_macho_cdhashes(list(scan_dirs)))
    for hx in extra_cdhashes:
        cleaned = hx.strip().lower()
        if len(cleaned) != 40:
            sys.exit(f'--extra-cdhash {hx!r}: expected 40-char hex (20 bytes)')
        try:
            own_hashes.append(bytes.fromhex(cleaned))
        except ValueError:
            sys.exit(f'--extra-cdhash {hx!r}: invalid hex')

    ipsw = [im4p_module(p) for p in (static_tc, system_tc, app_tc)]
    modules = ([trust_helpers.make_v2_module(own_hashes, namespace_tag='unixnu-piano-k273-standalone')]
               if own_hashes else []) + ipsw
    bundle = trust_helpers.pack_bundle(modules)
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(bundle)
    entries = [struct.unpack_from('<I', m, 20)[0] for m in modules]
    own_count = 1 if own_hashes else 0
    print(f'{output}: {len(modules)} modules ({own_count} own, entries {entries}), '
          f'sha256 {hashlib.sha256(bundle).hexdigest()}')
    return bundle


def main(argv=None):
    args = sys.argv[1:] if argv is None else list(argv)
    # Preserve exact 5-positional-arg legacy invocation when --standalone is not used
    if args and not args[0].startswith('-') and len(args) == 5:
        base = modules_of(Path(args[0]).read_bytes())
        if len(base) < 3:
            sys.exit('the base bundle has fewer than three modules')
        own = base[:-3]
        ipsw = [im4p_module(p) for p in args[1:4]]
        modules = own + ipsw
        bundle = trust_helpers.pack_bundle(modules)
        Path(args[4]).write_bytes(bundle)
        entries = [struct.unpack_from('<I', m, 20)[0] for m in modules]
        print(f'{args[4]}: {len(modules)} modules ({len(own)} own, entries {entries}), '
              f'sha256 {hashlib.sha256(bundle).hexdigest()}')
        return 0

    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--standalone', action='store_true', required=True,
                    help='Build a standalone 27.3 trust bundle without a legacy 27.0.1 base bundle')
    ap.add_argument('static_tc', type=Path, help='27.3 StaticTrustCache IM4P')
    ap.add_argument('system_tc', type=Path, help='27.3 Cryptex1,SystemTrustCache IM4P')
    ap.add_argument('app_tc', type=Path, help='27.3 Cryptex1,AppTrustCache IM4P')
    ap.add_argument('output', type=Path, help='Output kernel.macho.trustcache path')
    ap.add_argument('--scan-dir', action='append', default=[], type=Path,
                    help='Directory to recursively scan for signed Mach-Os (e.g. overlay/systemos-shims)')
    ap.add_argument('--extra-cdhash', action='append', default=[],
                    help='Additional 40-char hex CDHash to include in the own TrustCache v2 module')
    a = ap.parse_args(args)
    build_standalone(
        a.static_tc, a.system_tc, a.app_tc, a.output,
        scan_dirs=a.scan_dir, extra_cdhashes=a.extra_cdhash,
    )
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
