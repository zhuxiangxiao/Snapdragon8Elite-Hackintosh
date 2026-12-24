#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The 27.3 line's KC base on pure Linux: kernelcache.release.mac17j (IM4P, LZFSE) -> arm64e MH_FILESET Mach-O.

  decompress-kernelcache.py IN.im4p OUT.bin [--sha256 PIN]

The pin is the UniXNU macOS 27.3 profile's [kernel.prelink] kernelcache_sha256 (the decompressed Mach-O).
Extracts the IM4P DER payload, decompresses LZFSE using Linux `lzfse` (from /opt/unixnu-linux/bin/lzfse
or PATH; zero macOS /usr/bin/compression_tool), selects the arm64 slice of a fat Mach-O, and verifies SHA-256.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

PIN = 'd1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9'


def der(data: bytes, at: int):
    tag, length = data[at], data[at + 1]
    at += 2
    if length & 0x80:
        count = length & 0x7F
        length = int.from_bytes(data[at:at + count], 'big')
        at += count
    return tag, at, length


def im4p_payload(data: bytes) -> bytes:
    tag, start, length = der(data, 0)
    if tag != 0x30:
        sys.exit('not an IM4P')
    at, items = start, []
    while at < start + length:
        _, body, size = der(data, at)
        items.append(data[body:body + size])
        at = body + size
    if len(items) < 4 or items[0] != b'IM4P':
        sys.exit('not an IM4P')
    return items[3]


def find_lzfse() -> str:
    toolchain = os.environ.get('UNIXNU_TOOLCHAIN', '/opt/unixnu-linux')
    for cand in (
        os.environ.get('LZFSE_BIN', ''),
        shutil.which('lzfse') or '',
        str(Path(toolchain) / 'bin/lzfse'),
        '/usr/local/bin/lzfse',
    ):
        if cand and os.path.isfile(cand) and os.access(cand, os.X_OK):
            return cand
    sys.exit(
        'lzfse CLI not found (needed for pure-Linux kernelcache decompression).\n'
        'Install /opt/unixnu-linux via `sudo tooling/linux/install-host-deps.sh` or set LZFSE_BIN.'
    )


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('input', type=Path)
    p.add_argument('output', type=Path)
    p.add_argument('--sha256', default=PIN)
    a = p.parse_args(argv)
    payload = im4p_payload(a.input.read_bytes())
    lzfse_bin = find_lzfse()
    with tempfile.TemporaryDirectory() as tmp:
        packed, raw = Path(tmp) / 'kc.lzfse', Path(tmp) / 'kc.raw'
        packed.write_bytes(payload)
        result = subprocess.run([lzfse_bin, '-decode', '-i', str(packed), '-o', str(raw)],
                                capture_output=True, text=True)
        if result.returncode:
            sys.exit(f'lzfse -decode failed: {(result.stderr or result.stdout).strip()[-300:]}')
        data = raw.read_bytes()
    if data[:4] == b'\xca\xfe\xba\xbe':
        count = struct.unpack('>I', data[4:8])[0]
        slices = [struct.unpack('>5I', data[8 + 20 * i:28 + 20 * i]) for i in range(count)]
        arm64 = [s for s in slices if s[0] == 0x0100000C]
        if len(arm64) != 1:
            sys.exit('expected one arm64 slice')
        data = data[arm64[0][2]:arm64[0][2] + arm64[0][3]]
    if data[:4] != b'\xcf\xfa\xed\xfe':
        sys.exit('not a 64-bit Mach-O')
    digest = hashlib.sha256(data).hexdigest()
    if a.sha256 and digest != a.sha256:
        sys.exit(f'sha256 {digest} differs from the pin {a.sha256}')
    a.output.parent.mkdir(parents=True, exist_ok=True)
    a.output.write_bytes(data)
    kind, = struct.unpack_from('<I', data, 12)
    print(f'{a.output}: {len(data)} bytes, filetype {kind} ({"MH_FILESET" if kind == 12 else "?"}), sha256 {digest}')


if __name__ == '__main__':
    main()
