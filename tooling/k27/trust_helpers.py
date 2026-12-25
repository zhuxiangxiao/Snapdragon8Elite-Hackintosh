#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""OS-agnostic Mach-O CDHash, TrustCache v2 bundle, boot job, and packed_ramdisk helpers.

Used by tooling/userland/stage.py, tooling/k273/make-trust.py, and Linux staging
scripts so none of them depend on Darwin-only host tooling.
"""
from __future__ import annotations

import hashlib
import importlib.util
import os
import plistlib
import struct
import sys
import uuid
from pathlib import Path

D = Path(__file__).resolve().parents[2]

LC_CODE_SIGNATURE = 0x1D
CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CSMAGIC_CODEDIRECTORY = 0xFADE0C02
CS_HASHTYPE_SHA256 = 2

GPU_BUNDLES = 'Library/GPUBundles'
BOOT_JOB = 'Library/LaunchDaemons/org.droidvm.run.0.plist'
SETTIME = 'sh /private/var/settime.sh'

# Accessibility's Reduce transparency, as managed preferences for the computer and for each
# user with a home, written by the boot job as root before anything else in it.
REDUCE_TRANSPARENCY = (
    "mp='/Library/Managed Preferences'; "
    "rt='<?xml version=\"1.0\" encoding=\"UTF-8\"?><plist version=\"1.0\"><dict>"
    "<key>reduceTransparency</key><true/></dict></plist>'; "
    'mkdir -p "$mp"; printf "%s\\n" "$rt" > "$mp/com.apple.universalaccess.plist"; '
    'for u in /Users/*; do n=${u##*/}; [ "$n" = Shared ] && continue; mkdir -p "$mp/$n"; '
    'printf "%s\\n" "$rt" > "$mp/$n/com.apple.universalaccess.plist"; done; chmod -R go-w,a+rX "$mp"; '
    'defaults write /Library/Preferences/com.apple.universalaccess reduceTransparency -bool true; '
    'defaults write com.apple.universalaccess reduceTransparency -bool true'
)

_PACKED_RAMDISK: dict[tuple[str, str], object] = {}


def load_packed_ramdisk():
    """Load DarwinBoot's packed_ramdisk.py from explicit UNIXNU_RESEARCH, configured k27 tree, or local unixnu-research."""
    cache_key = (
        os.environ.get('PIANO_K27_TREE', '').strip(),
        os.environ.get('UNIXNU_RESEARCH', '').strip(),
    )
    cached = _PACKED_RAMDISK.get(cache_key)
    if cached is not None:
        return cached
    candidates: list[Path] = []
    env_ur = cache_key[1]
    if env_ur:
        ur = Path(env_ur).expanduser()
        candidates.extend([
            ur / 'DarwinBoot/Test/packed_ramdisk.py',
            ur / 'k27-tree/sources/UniXNU/drivers/DarwinBoot/Test/packed_ramdisk.py',
            ur / 'UniXNU/drivers/DarwinBoot/Test/packed_ramdisk.py',
        ])
    try:
        sys.path.insert(0, str(D / 'tooling/k27'))
        from k27_tree import k27_tree
        candidates.append(k27_tree() / 'sources/UniXNU/drivers/DarwinBoot/Test/packed_ramdisk.py')
    except SystemExit:
        pass
    candidates.extend([
        D / 'unixnu-research/DarwinBoot/Test/packed_ramdisk.py',
        D / 'unixnu-research/k27-tree/sources/UniXNU/drivers/DarwinBoot/Test/packed_ramdisk.py',
        D / 'unixnu-research/UniXNU/drivers/DarwinBoot/Test/packed_ramdisk.py',
    ])
    for cand in candidates:
        if cand.is_file():
            spec = importlib.util.spec_from_file_location('packed_ramdisk', cand)
            mod = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(mod)
            _PACKED_RAMDISK[cache_key] = mod
            return mod
    tried = ', '.join(str(c) for c in candidates)
    raise SystemExit(
        f'packed_ramdisk.py not found (tried: {tried}); run `python3 scripts/fetch-pins.py` first'
    )


def cdhash_bytes(data: bytes, label: str = '<memory>') -> bytes | None:
    """Return the 20-byte SHA-256 CDHash of a thin 64-bit little-endian Mach-O, or None if not Mach-O."""
    if len(data) < 32 or data[:4] != b'\xcf\xfa\xed\xfe':
        return None
    count, = struct.unpack_from('<I', data, 16)
    at = 32
    for _ in range(count):
        if at + 8 > len(data):
            raise SystemExit(f'{label}: truncated Mach-O load commands')
        command, size = struct.unpack_from('<II', data, at)
        if size < 8 or at + size > len(data):
            raise SystemExit(f'{label}: malformed Mach-O load command')
        if command == LC_CODE_SIGNATURE:
            offset, length = struct.unpack_from('<II', data, at + 8)
            blob = data[offset:offset + length]
            if len(blob) < 12:
                raise SystemExit(f'{label}: truncated LC_CODE_SIGNATURE blob')
            magic, _, blobs = struct.unpack_from('>III', blob, 0)
            if magic != CSMAGIC_EMBEDDED_SIGNATURE:
                raise SystemExit(f'{label}: no embedded signature')
            for index in range(blobs):
                if 12 + 8 * (index + 1) > len(blob):
                    break
                _, start = struct.unpack_from('>II', blob, 12 + 8 * index)
                if start + 40 > len(blob):
                    continue
                cd_magic, cd_length = struct.unpack_from('>II', blob, start)
                if cd_magic == CSMAGIC_CODEDIRECTORY and blob[start + 37] == CS_HASHTYPE_SHA256:
                    if start + cd_length > len(blob):
                        raise SystemExit(f'{label}: truncated CodeDirectory')
                    return hashlib.sha256(blob[start:start + cd_length]).digest()[:20]
            raise SystemExit(f'{label}: no SHA-256 CodeDirectory')
        at += size
    raise SystemExit(f'{label}: Mach-O is not signed (missing LC_CODE_SIGNATURE)')


def cdhash(path: Path | str) -> bytes | None:
    """Return the 20-byte SHA-256 CDHash of a thin Mach-O file, or None if not a Mach-O."""
    p = Path(path)
    return cdhash_bytes(p.read_bytes(), str(p))


def make_v2_module(hashes: list[bytes] | set[bytes], namespace_tag: str = 'unixnu-piano-trust') -> bytes:
    """Build a canonical Apple TrustCache v2 module (24-byte header + sorted unique 24-byte entries).

    XNU binary-searches entries by their 20-byte CDHash; entries MUST be deduplicated and
    strictly sorted in ascending lexicographical byte order.
    """
    unique: list[bytes] = []
    seen: set[bytes] = set()
    for h in hashes:
        raw = bytes.fromhex(h) if isinstance(h, str) else bytes(h)
        if len(raw) != 20:
            raise ValueError(f'CDHash must be 20 bytes, got {len(raw)}')
        if raw not in seen:
            seen.add(raw)
            unique.append(raw)
    unique.sort()
    identifier = uuid.uuid5(uuid.NAMESPACE_URL, f'{namespace_tag}:' + ''.join(h.hex() for h in unique))
    header = struct.pack('<I16sI', 2, identifier.bytes, len(unique))
    entries = b''.join(h + bytes([2, 0, 0, 0]) for h in unique)
    return header + entries


def check_v2_module(module: bytes, what: str = 'module') -> bytes:
    """Validate a TrustCache v2 module's header, length, and strictly ascending CDHashes."""
    if len(module) < 24:
        raise SystemExit(f'{what}: truncated trust cache module ({len(module)} bytes)')
    version, _, count = struct.unpack_from('<I16sI', module, 0)
    if version != 2 or len(module) != 24 + count * 24:
        raise SystemExit(f'{what}: not a complete version-2 trust cache (version={version}, count={count}, len={len(module)})')
    return module


def pack_bundle(modules: list[bytes]) -> bytes:
    """Pack TrustCache v2 modules into DarwinBoot's sidecar bundle (u32 count, u32 offsets[count], modules)."""
    for idx, mod in enumerate(modules):
        check_v2_module(mod, f'module {idx}')
    offsets: list[int] = []
    cursor = 4 + 4 * len(modules)
    for mod in modules:
        offsets.append(cursor)
        cursor += len(mod)
    return struct.pack(f'<{len(modules) + 1}I', len(modules), *offsets) + b''.join(modules)


def unpack_bundle(bundle: bytes) -> list[bytes]:
    """Unpack DarwinBoot's sidecar trust bundle into validated TrustCache v2 modules."""
    if len(bundle) < 4:
        raise SystemExit('trust bundle is truncated')
    count, = struct.unpack_from('<I', bundle, 0)
    if len(bundle) < 4 + 4 * count:
        raise SystemExit('trust bundle offset table is truncated')
    starts = list(struct.unpack_from(f'<{count}I', bundle, 4)) + [len(bundle)]
    return [check_v2_module(bundle[starts[i]:starts[i + 1]], f'module {i}') for i in range(count)]


def trust_bundle(hashes: list[bytes], original: bytes) -> bytes:
    """Prepend a new TrustCache v2 module containing HASHES before ORIGINAL's modules."""
    originals = unpack_bundle(original)
    own = make_v2_module(hashes, namespace_tag='unixnu-piano-soft-metal')
    return pack_bundle([own, *originals])


def set_boot_commands(job: Path, commands: list[str], early: tuple[str, ...] | list[str] = ()) -> str:
    """Rewrite the seed's boot job in place (preserving ownership): EARLY, settime.sh, then COMMANDS."""
    if not job.is_file():
        raise SystemExit(f'{job}: the seed has no boot job to extend; launchd refuses a non-root plist')
    record = plistlib.loads(job.read_bytes())
    arguments = record.get('ProgramArguments', [])
    if len(arguments) != 3 or arguments[0] != '/bin/sh' or SETTIME not in arguments[2]:
        raise SystemExit(f'{job}: not the expected boot job ({arguments}); check it by hand')
    script = '; '.join([*early, SETTIME, *commands])
    record['ProgramArguments'] = ['/bin/sh', '-c', script]
    job.write_bytes(plistlib.dumps(record, fmt=plistlib.FMT_XML))
    return script
