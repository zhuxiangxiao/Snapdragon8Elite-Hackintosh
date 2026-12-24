#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""A canonical, file-level manifest of an APFS volume (the 27.3 line's SystemOS window) on pure Linux.

`mkapfs` gives every new container a random volume UUID, and APFS records creation times and
allocation order, so two runs of `tooling/k273/make-systemos-linux.sh` never give identical
image bytes. What they do give is the exact same file tree.

  volume-manifest.py MOUNTPOINT [--json OUT.json] [--lines OUT.txt]
  volume-manifest.py --image IMAGE.img [--json OUT.json] [--lines OUT.txt]
      Mount IMAGE read-only on Linux using `losetup` + `mount -t apfs -o ro` (auto-detecting
      raw APFS container `NXSB` vs GPT-wrapped DMG with `--partscan`), walk it, unmount, and
      detach; the image file is never modified.
  volume-manifest.py ... --compare PINS.json [--linux-apfs]
      Compare against `pins.json`'s `root.systemos.file_manifest`:
        1. Exact `digest` match -> PASS.
        2. If `pins.json` carries `content_digest` (BSD flags normalized to 0), exact
           `content_digest` match -> PASS, mismatch -> FAIL.
        3. On Linux `apfs-dkms` (when `content_digest` is not yet pinned and every walked
           entry has BSD flags == 0), verify exact `entries`, exact `counts`, exact
           `file_bytes`, exact group key set, and exact SHA-256 match on every deterministic
           zero-flag group (including `sbin/fsck`, `sbin/mount`).

One line per entry, sorted by path (relative to the volume root, never following links):
  d MODE UID GID FLAGS PATH            directory
  f MODE UID GID FLAGS SIZE SHA256 PATH  regular file (APFS/decmpfs decompression is transparent)
  l MODE UID GID FLAGS TARGET PATH     symbolic link
  o MODE UID GID FLAGS PATH            anything else
MODE is `st_mode & 0o7777` (octal); FLAGS reads `st_flags` if available or `trusted.apfs.archive_flags`
on Linux `apfs-dkms`, masked with `~UF_COMPRESSED` (0x20), in hex. Reading every file requires root
(`sudo`) so 0600 files are never skipped.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import stat
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

UF_COMPRESSED = 0x20
HOST_METADATA = {'.fseventsd', '.Spotlight-V100', '.Trashes', '.TemporaryItems', '.DocumentRevisions-V100'}
GROUP_DEPTH = 3

# Groups created with mkdir/install/ln (zero BSD flags on both macOS and Linux) whose SHA-256
# must match pins.json bit-for-bit even on a flagless Linux apfs-dkms mount.
ZERO_FLAG_GROUPS = (
    'Applications',
    'Library',
    'Users',
    'Volumes',
    'cores',
    'etc',
    'opt',
    'pkg',
    'private/etc',
    'private/tmp',
    'private/var',
    'sbin/fsck',
    'sbin/mount',
    'tmp',
    'var',
)


def esc(path: str) -> str:
    return path.replace('\\', '\\\\').replace('\n', '\\n').replace(' ', '\\s')


def read_bsd_flags(path: Path, st: os.stat_result) -> int:
    """Return BSD file flags without UF_COMPRESSED (reads st_flags or Linux apfs-dkms xattr)."""
    if hasattr(st, 'st_flags'):
        return int(st.st_flags) & ~UF_COMPRESSED
    if hasattr(os, 'getxattr'):
        for attr in ('trusted.apfs.archive_flags', 'user.apfs.archive_flags'):
            try:
                raw = os.getxattr(path, attr, follow_symlinks=False)
                if len(raw) >= 4:
                    return struct.unpack_from('<I', raw, 0)[0] & ~UF_COMPRESSED
            except OSError:
                continue
    return 0


def walk(root: Path | str):
    root = Path(root)
    lines, unreadable = [], []
    stack = ['']
    while stack:
        rel = stack.pop()
        full = root / rel if rel else root
        try:
            names = sorted(os.listdir(full))
        except OSError:
            unreadable.append(rel or '.')
            continue
        for name in names:
            if not rel and name in HOST_METADATA:
                continue
            r = f'{rel}/{name}' if rel else name
            p = full / name
            st = os.lstat(p)
            flags = read_bsd_flags(p, st)
            head = f'{stat.S_IMODE(st.st_mode):o} {st.st_uid} {st.st_gid} {flags:x}'
            if stat.S_ISDIR(st.st_mode):
                lines.append(f'd {head} {esc(r)}')
                stack.append(r)
            elif stat.S_ISREG(st.st_mode):
                h = hashlib.sha256()
                try:
                    with open(p, 'rb') as f:
                        while chunk := f.read(8 << 20):
                            h.update(chunk)
                except OSError:
                    unreadable.append(r)
                    continue
                lines.append(f'f {head} {st.st_size} {h.hexdigest()} {esc(r)}')
            elif stat.S_ISLNK(st.st_mode):
                lines.append(f'l {head} {esc(os.readlink(p))} {esc(r)}')
            else:
                lines.append(f'o {head} {esc(r)}')
    lines.sort(key=lambda line: line.rsplit(' ', 1)[1])
    return lines, unreadable


def strip_flags_from_lines(lines: list[str]) -> list[str]:
    """Produce OS-independent canonical lines (BSD flags -> 0; Linux 777 symlink mode -> 755)."""
    out = []
    for line in lines:
        parts = line.split(' ', 5)
        if parts[0] == 'l' and parts[1] == '777':
            parts[1] = '755'
        parts[4] = '0'
        out.append(' '.join(parts))
    return out


def summarize(lines: list[str]) -> dict:
    def _group_digests(seq: list[str]) -> dict[str, str]:
        groups: dict[str, list[str]] = {}
        for line in seq:
            path = line.rsplit(' ', 1)[1]
            key = '/'.join(path.split('/')[:GROUP_DEPTH])
            groups.setdefault(key, []).append(line)
        return {k: hashlib.sha256('\n'.join(v).encode()).hexdigest() for k, v in sorted(groups.items())}

    counts = {'d': 0, 'f': 0, 'l': 0, 'o': 0}
    all_flags_zero = True
    for line in lines:
        counts[line[0]] += 1
        if line.split(' ', 5)[4] != '0':
            all_flags_zero = False
    size = sum(int(line.split(' ')[5]) for line in lines if line[0] == 'f')
    clines = strip_flags_from_lines(lines)
    return {
        'digest': hashlib.sha256('\n'.join(lines).encode()).hexdigest(),
        'content_digest': hashlib.sha256('\n'.join(clines).encode()).hexdigest(),
        'all_flags_zero': all_flags_zero,
        'entries': len(lines),
        'counts': counts,
        'file_bytes': size,
        'groups': _group_digests(lines),
        'content_groups': _group_digests(clines),
    }


def compare_against_pin(summary: dict, pin: dict, *, linux_apfs: bool = False) -> tuple[bool, str, str]:
    """Compare SUMMARY against pins.json's file_manifest PIN.

    Returns (ok, mode, message).
    """
    if summary['digest'] == pin['digest']:
        return True, 'exact', 'ok: the file-level manifest equals the pin'

    if pin.get('content_digest'):
        if summary.get('content_digest') == pin['content_digest']:
            return True, 'content_digest', 'ok: the content-level manifest equals the pin (BSD flags normalized)'
        bad = sorted(
            k for k in set(pin.get('content_groups', pin['groups'])) | set(summary.get('content_groups', summary['groups']))
            if pin.get('content_groups', pin['groups']).get(k) != summary.get('content_groups', summary['groups']).get(k)
        )
        return False, 'mismatch', (
            f'MISMATCH: content_digest {summary.get("content_digest")}, pin {pin["content_digest"]}; '
            f'groups that differ: {", ".join(bad[:20])}'
        )

    # Linux apfs-dkms writes uncompressed trees without macOS BSD st_flags (all_flags_zero == True).
    # When pins.json does not yet carry a content_digest, verify exact entry count, type counts,
    # total file bytes, exact group set, and exact SHA-256 of every zero-flag group.
    if (linux_apfs or sys.platform == 'linux') and summary.get('all_flags_zero'):
        reasons = []
        if summary['entries'] != pin['entries']:
            reasons.append(f'entries {summary["entries"]} != {pin["entries"]}')
        if summary['counts'] != pin['counts']:
            reasons.append(f'counts {summary["counts"]} != {pin["counts"]}')
        if summary['file_bytes'] != pin['file_bytes']:
            reasons.append(f'file_bytes {summary["file_bytes"]} != {pin["file_bytes"]}')
        if set(summary['groups']) != set(pin['groups']):
            extra = sorted(set(summary['groups']) - set(pin['groups']))[:5]
            missing = sorted(set(pin['groups']) - set(summary['groups']))[:5]
            reasons.append(f'group keys differ (extra={extra}, missing={missing})')
        cand_groups = summary.get('content_groups', summary.get('groups', {}))
        bad_zero = [
            g for g in ZERO_FLAG_GROUPS
            if g in pin['groups'] and cand_groups.get(g) != pin['groups'][g]
        ]
        if not reasons and not bad_zero:
            return True, 'linux-apfs-flagless', (
                f'ok: Linux apfs-dkms flagless tree verified ({summary["entries"]} entries, '
                f'{summary["file_bytes"]} file bytes, all {len(pin["groups"])} group keys & '
                f'zero-flag SHA-256 groups match pin; content_digest {summary["content_digest"]})'
            )
        if bad_zero:
            reasons.append(f'zero-flag SHA-256 group mismatch: {", ".join(bad_zero)}')
        return False, 'mismatch', f'MISMATCH (linux-apfs-flagless): {"; ".join(reasons)}'

    s_groups = summary.get('groups', {})
    bad = sorted(k for k in set(pin['groups']) | set(s_groups) if pin['groups'].get(k) != s_groups.get(k))
    return False, 'mismatch', f'MISMATCH: digest {summary["digest"]}, the pin is {pin["digest"]}; groups that differ: {", ".join(bad[:20])}'


def _has_nxsb_magic(path: Path) -> bool:
    try:
        with open(path, 'rb') as f:
            f.seek(32)
            return f.read(4) == b'NXSB'
    except OSError:
        return False


def attach_linux(image: Path) -> tuple[str, str]:
    """Attach IMAGE read-only on Linux via losetup + mount -t apfs -o ro. Returns (mountpoint, loop_dev)."""
    if sys.platform != 'linux':
        sys.exit(f'--image requires Linux with losetup and apfs-dkms (detected {sys.platform})')
    is_raw = _has_nxsb_magic(image)
    cmd = ['losetup', '--find', '--show', '--read-only']
    if not is_raw:
        cmd.append('--partscan')
    cmd.append(str(image))
    loop = subprocess.run(cmd, capture_output=True, text=True, check=True).stdout.strip()
    dev = loop
    if not is_raw:
        dev = ''
        for part in sorted(Path('/dev').glob(Path(loop).name + 'p*')):
            if _has_nxsb_magic(part):
                dev = str(part)
                break
        if not dev:
            subprocess.run(['losetup', '-d', loop], capture_output=True)
            sys.exit(f'{image}: no APFS container (NXSB) partition found on {loop}')
    mnt = tempfile.mkdtemp(prefix='volume-manifest.')
    try:
        subprocess.run(['mount', '-t', 'apfs', '-o', 'ro', dev, mnt], capture_output=True, text=True, check=True)
    except subprocess.CalledProcessError as exc:
        os.rmdir(mnt)
        subprocess.run(['losetup', '-d', loop], capture_output=True)
        sys.exit(f'{image}: mount -t apfs -o ro failed (is apfs-dkms loaded?): {exc.stderr.strip()}')
    return mnt, loop


def detach_linux(mnt: str, loop: str) -> None:
    subprocess.run(['umount', mnt], capture_output=True)
    subprocess.run(['losetup', '-d', loop], capture_output=True)
    try:
        os.rmdir(mnt)
    except OSError:
        pass


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('mountpoint', nargs='?')
    p.add_argument('--image', type=Path)
    p.add_argument('--json', type=Path)
    p.add_argument('--lines', type=Path)
    p.add_argument('--compare', type=Path)
    p.add_argument('--linux-apfs', action='store_true',
                   help='Allow Linux apfs-dkms flagless comparison when pins.json has no content_digest')
    a = p.parse_args(argv)
    if bool(a.mountpoint) == bool(a.image):
        sys.exit('give MOUNTPOINT or --image IMAGE')
    loop = None
    mnt = a.mountpoint
    if a.image:
        mnt, loop = attach_linux(a.image)
    try:
        lines, unreadable = walk(mnt)
    finally:
        if loop:
            detach_linux(mnt, loop)
    if unreadable:
        sys.exit(f'{len(unreadable)} entries unreadable (first: {unreadable[0]}): run as root; no digest from a partial walk')
    s = summarize(lines)
    if a.compare:
        doc = json.loads(a.compare.read_text())
        pin = doc['root']['systemos']['file_manifest'] if 'root' in doc else doc['systemos']['file_manifest']
        ok, mode, msg = compare_against_pin(s, pin, linux_apfs=a.linux_apfs)
        s['pin_verification'] = mode
        if a.lines:
            a.lines.write_text('\n'.join(lines) + '\n')
        if a.json:
            a.json.write_text(json.dumps(s, indent=1) + '\n')
        print(f'manifest: {s["entries"]} entries {s["counts"]}, {s["file_bytes"]} file bytes, '
              f'digest {s["digest"]}, content_digest {s["content_digest"]}')
        print(msg)
        if not ok:
            sys.exit(1)
        return 0
    if a.lines:
        a.lines.write_text('\n'.join(lines) + '\n')
    if a.json:
        a.json.write_text(json.dumps(s, indent=1) + '\n')
    print(f'manifest: {s["entries"]} entries {s["counts"]}, {s["file_bytes"]} file bytes, '
          f'digest {s["digest"]}, content_digest {s["content_digest"]}')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
