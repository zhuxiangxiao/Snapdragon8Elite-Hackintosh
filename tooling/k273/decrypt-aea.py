#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Decrypt an AEA disk image of the 27.3 IPSW beside it (NAME.dmg.aea -> NAME.dmg) on pure Linux.

Uses `ipsw fw aea` (blacktop/ipsw), which fetches the decryption key from the archive header's
key URL and decrypts directly on Linux with zero macOS /usr/bin/aea dependency. The key is never
written to disk or printed. Output is staged in a same-filesystem temporary directory beside the
archive (never /tmp tmpfs, avoiding cross-FS EXDEV rename failures and tmpfs exhaustion) and
atomically renamed into place. Records NAME.dmg.json {member, aea_sha256, size, sha256}.

  decrypt-aea.py FILE.dmg.aea [--remove]      --remove deletes the archive once plain image is hashed

The archive's sha256 must match the one tooling/k273/ipsw-members.py recorded (FILE.dmg.aea.json).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open('rb') as f:
        while chunk := f.read(16 << 20):
            h.update(chunk)
    return h.hexdigest()


def find_ipsw() -> str:
    toolchain = os.environ.get('UNIXNU_TOOLCHAIN', '/opt/unixnu-linux')
    for cand in (
        os.environ.get('IPSW_BIN', ''),
        shutil.which('ipsw') or '',
        str(Path(toolchain) / 'bin/ipsw'),
        '/usr/local/bin/ipsw',
    ):
        if cand and os.path.isfile(cand) and os.access(cand, os.X_OK):
            return cand
    sys.exit(
        'ipsw CLI not found (needed for pure-Linux AEA decryption: `ipsw fw aea`).\n'
        'Install blacktop/ipsw via `sudo tooling/linux/install-host-deps.sh` or set IPSW_BIN.'
    )


def decrypt_aea_linux(archive: Path, plain: Path, ipsw_bin: str) -> None:
    """Decrypt ARCHIVE into PLAIN using `ipsw fw aea` in a same-filesystem temp directory."""
    plain.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.aea-work-', dir=str(plain.parent)) as workdir:
        work = Path(workdir)
        result = subprocess.run(
            [ipsw_bin, 'fw', 'aea', str(archive), '--output', str(work)],
            capture_output=True,
            text=True,
        )
        if result.returncode:
            detail = (result.stderr or result.stdout).strip()[-400:]
            sys.exit(f'ipsw fw aea failed for {archive.name}: {detail}')
        produced = sorted(
            p for p in work.iterdir()
            if p.is_file() and not p.name.startswith('.')
        )
        if len(produced) != 1:
            names = [p.name for p in produced]
            sys.exit(f'ipsw fw aea produced unexpected files in {work}: {names}')
        os.replace(produced[0], plain)


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('archive', type=Path)
    p.add_argument('--remove', action='store_true')
    a = p.parse_args(argv)
    if a.archive.suffix != '.aea':
        sys.exit('not an .aea file')
    plain = a.archive.with_suffix('')
    record = plain.with_name(plain.name + '.json')
    origin_path = a.archive.with_name(a.archive.name + '.json')
    if not origin_path.is_file():
        sys.exit(f'missing download metadata {origin_path} (run tooling/k273/ipsw-members.py first)')
    origin = json.loads(origin_path.read_text())
    if record.is_file() and plain.is_file() and json.loads(record.read_text()).get('size') == plain.stat().st_size:
        print(f'{plain}: present')
    else:
        digest = sha256(a.archive)
        if digest != origin['sha256']:
            sys.exit(f'{a.archive}: sha256 {digest}, the download recorded {origin["sha256"]}')
        ipsw_bin = find_ipsw()
        decrypt_aea_linux(a.archive, plain, ipsw_bin)
        plain_sha = sha256(plain)
        record.write_text(json.dumps({
            'member': origin['member'],
            'aea_sha256': digest,
            'size': plain.stat().st_size,
            'sha256': plain_sha,
        }, indent=2) + '\n')
        print(f'{plain}: {plain.stat().st_size} bytes, sha256 {plain_sha}')
    if a.remove:
        a.archive.unlink()
        print(f'{a.archive}: removed')


if __name__ == '__main__':
    main()
