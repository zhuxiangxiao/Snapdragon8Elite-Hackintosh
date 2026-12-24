#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check a locally rebuilt 27.3 root image (tooling/k273/make-root-image.sh: OUT/root.img, root.json, manifest/) against
tooling/repro/pins.json. The root image is never shipped: every user rebuilds it from the pinned IPSW.

Supports the primary pure-Linux layout (SystemOS = 10240 MiB = 10,737,418,240 B -> root.img = 25,231,884,288 B)
as well as the legacy compressed reference layout (SystemOS = 6144 MiB = 6,442,450,944 B -> root.img = 20,936,916,992 B):

  - the OS window is Apple's decrypted System volume container, byte for byte: its sha256 IS pinned (40d8282e...);
  - the SystemOS window is not byte-reproducible (mkapfs random volume UUID + allocation order): its own record
    (systemos.img.json) names its sha256 and volume UUID, and its file-level manifest is checked via
    tooling/repro/volume-manifest.py --compare (as root, or passed via --manifest-json);
  - the SHNGROOT manifest at block 0 is recomputed from the two windows' names, offsets, sizes, and sha256s;
  - the SHA-256 of the full image, including padding, must match root.json.

  verify-root.py [ROOT_DIR] [--pins PINS.json] [--quick] [--manifest-json SYSTEMOS-MANIFEST.json]
Exit 0 with PASS, 1 with the first FAIL.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path

D = Path(__file__).resolve().parents[2]
MIB = 1 << 20


def fail(message):
    print(f'FAIL: {message}')
    sys.exit(1)


def ok(message):
    print(f'ok    {message}', flush=True)


def hash_bytes(stream, size, *hashes):
    while size > 0:
        chunk = stream.read(min(16 << 20, size))
        if not chunk:
            fail('root.img ended while hashing')
        for digest in hashes:
            digest.update(chunk)
        size -= len(chunk)


def manifest_bytes(windows):
    """The SHNGROOT header tooling/native/make-root-manifest.py writes for WINDOWS [{name, offset, size, sha256}]."""
    header = bytearray(4096)
    header[0:8] = b'SHNGROOT'
    total = windows[-1]['offset'] + (windows[-1]['size'] + MIB - 1) // MIB * MIB
    struct.pack_into('<IIQ', header, 8, 1, len(windows), total)
    for i, w in enumerate(windows):
        struct.pack_into('<32sQQII32s40s', header, 24 + 128 * i, w['name'].encode(), w['offset'], w['size'], 512, 1,
                         bytes.fromhex(w['sha256']), bytes(40))
    header[4064:4096] = hashlib.sha256(bytes(header[:4064])).digest()
    return bytes(header), total


def allowed_systemos_sizes(sw: dict) -> list[int]:
    sizes = [sw['size']]
    for extra in sw.get('allowed_sizes', []):
        if extra not in sizes:
            sizes.append(extra)
    return sizes


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('root', nargs='?', type=Path, default=D / 'out/inputs/k273/root')
    p.add_argument('--pins', type=Path, default=D / 'tooling/repro/pins.json')
    p.add_argument('--quick', action='store_true')
    p.add_argument('--manifest-json', type=Path)
    a = p.parse_args(argv)
    pins = json.loads(a.pins.read_text())['root']
    r = a.root
    for name in ('root.img', 'root.json', 'systemos.img.json', 'manifest/manifest.bin'):
        if not (r / name).is_file():
            fail(f'no {r / name} (run tooling/k273/make-systemos-linux.sh, then make-root-image.sh)')
    record = json.loads((r / 'root.json').read_text())
    sysos = json.loads((r / 'systemos.img.json').read_text())
    osw, sw = pins['os_window'], pins['systemos']
    valid_sizes = allowed_systemos_sizes(sw)
    sysos_size = sysos.get('size')
    if sysos_size not in valid_sizes:
        fail(f'systemos.img.json size {sysos_size}, expected one of {valid_sizes} (make-systemos-linux.sh default SIZE_MIB=10240)')
    windows = [
        {'name': 'OS', 'offset': osw['offset'], 'size': osw['size'], 'sha256': osw['sha256']},
        {'name': 'SystemOS', 'offset': sw['offset'], 'size': sysos_size, 'sha256': sysos['sha256']},
    ]
    if osw['offset'] < 4096 or osw['size'] <= 0 or sysos_size <= 0 or osw['offset'] + osw['size'] > sw['offset']:
        fail('the pinned root windows overlap or lie outside the image layout')
    expect, total = manifest_bytes(windows)
    expected_image_sizes = [pins['image']['size'], *pins['image'].get('allowed_sizes', [])]
    if total not in expected_image_sizes:
        fail(f'computed root image size {total} is not in allowed pin sizes {expected_image_sizes}')
    got = [{k: w[k] for k in ('name', 'offset', 'size', 'sha256')} for w in record.get('windows', [])]
    if got != windows:
        fail(f'root.json windows {got} are not the pinned layout with this SystemOS ({windows})')
    ok('root.json: the pinned OS window and this build\'s SystemOS window, pinned offsets and sizes')
    if record.get('os_volume_uuid') != osw['volume_uuid']:
        fail(f'root.json os_volume_uuid {record.get("os_volume_uuid")}, Apple\'s is {osw["volume_uuid"]}')
    if record.get('systemos_volume_uuid') != sysos.get('volume_uuid'):
        fail(f'root.json systemos_volume_uuid {record.get("systemos_volume_uuid")} differs from systemos.img.json\'s '
             f'{sysos.get("volume_uuid")}')
    ok(f'volume UUIDs: OS {osw["volume_uuid"]} (Apple\'s), SystemOS {sysos["volume_uuid"]} (this build\'s own)')
    image = r / 'root.img'
    if image.stat().st_size != total:
        fail(f'root.img is {image.stat().st_size} bytes, expected {total}')
    if record.get('image_bytes') != total:
        fail(f'root.json image_bytes differs from the expected size {total}')
    if (r / 'manifest/manifest.bin').read_bytes() != expect:
        fail('manifest/manifest.bin differs from the manifest recomputed from the windows')
    with open(image, 'rb') as f:
        if f.read(4096) != expect:
            fail('root.img block 0 is not the recomputed SHNGROOT manifest')
    if hashlib.sha256(expect).hexdigest() != record.get('manifest_sha256'):
        fail('root.json manifest_sha256 is not the recomputed manifest\'s')
    ok(f'manifest at block 0 recomputed and equal (sha256 {hashlib.sha256(expect).hexdigest()[:16]}...)')
    if a.manifest_json:
        import importlib.util
        vm_spec = importlib.util.spec_from_file_location('volume_manifest', Path(__file__).resolve().with_name('volume-manifest.py'))
        vm_mod = importlib.util.module_from_spec(vm_spec)
        vm_spec.loader.exec_module(vm_mod)
        m = json.loads(a.manifest_json.read_text())
        fm = sw['file_manifest']
        matched, _mode, msg = vm_mod.compare_against_pin(
            m, fm, linux_apfs=(m.get('pin_verification') == 'linux-apfs-flagless'),
        )
        if not matched:
            fail(msg)
        ok(msg)
    else:
        print('note  SystemOS file-level manifest not checked here: sudo python3 tooling/repro/volume-manifest.py --image '
              f'{r / "systemos.img"} --compare {a.pins}')
    if a.quick:
        print('PASS (quick: structure only)')
        return 0
    full_hash = hashlib.sha256()
    with image.open('rb') as f:
        for w in windows:
            hash_bytes(f, w['offset'] - f.tell(), full_hash)
            window_hash = hashlib.sha256()
            hash_bytes(f, w['size'], full_hash, window_hash)
            digest = window_hash.hexdigest()
            if digest != w['sha256']:
                fail(f'root.img window {w["name"]} at {w["offset"]:#x}: sha256 {digest}, expected {w["sha256"]}')
            ok(f'root.img window {w["name"]}: sha256 {digest[:16]}...')
        hash_bytes(f, total - f.tell(), full_hash)
    whole = full_hash.hexdigest()
    if whole != record.get('image_sha256'):
        fail('root.json image_sha256 differs from the SHA-256 of root.img')
    print(f'PASS: root image {whole} (this build\'s own; reference was {pins["image"]["reference_build"]["sha256"][:16]}...)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
