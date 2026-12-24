#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the Dynamic Island runtime outside every Git checkout.

Stages the re-pinned MenuBarAgent bindfs overlay (tooling/native/dynamic-island/dynamic_island.py's output) plus the
piano-di-mount helper and its launchd job, ready for tooling/userland/stage.py's PIANO_DI_RUNTIME. This builds files
only: it does not mount disks, run the agent, or install anything on the host/tablet.

On Linux the mount helper is cross-built with metal-v2/bin/darwin-a830-cc and signed in pure Python with
tooling/k27/sign_macho_4k.py; on macOS it uses xcrun + codesign (both through build-runtime.py's helpers). report.json
carries every staged file's sha256 and, for the fat MenuBarAgent, the CDHash of BOTH thin slices (the trust cache
takes each slice's CDHash on its own).
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import struct
import subprocess
import sys

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
BT_DIR = HERE.parent / 'piano-bluetooth'
BUILD = '26C5035r'
DEFAULT_PINS = HERE / 'pins-26c5035r.json'
DI_PLIST = BT_DIR / 'com.unixnu.piano-dynamic-island.plist'
MOUNT_ID = 'com.unixnu.piano-dynamic-island.mount'
SLICE_NAMES = {2: 'arm64e', 12: 'arm64e.x1'}
sys.dont_write_bytecode = True


def _load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


_BT = None


def bt_builder():
    """tooling/native/piano-bluetooth/build-runtime.py as a module: its cross-build + sign helpers (LINUX-aware)."""
    global _BT
    if _BT is None:
        _BT = _load('piano_bt_build_runtime', BT_DIR / 'build-runtime.py')
    return _BT


def trust_helpers():
    return _load('trust_helpers', REPO / 'tooling/k27/trust_helpers.py')


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def rel(path):
    path = Path(path).resolve()
    return path.relative_to(REPO).as_posix() if path.is_relative_to(REPO) else str(path)


def external_output(path):
    path = path.expanduser().resolve()
    for parent in (path, *path.parents):
        if (parent / '.git').exists():
            raise ValueError('Dynamic Island runtime output must be outside every Git checkout')
    if path == Path('/') or path == Path.home():
        raise ValueError('Use a dedicated external output directory')
    return path


def fat_arm64_slices(data):
    """[(slice name, bytes)] of every CPU_TYPE_ARM64 entry of a FAT MenuBarAgent, in fat order."""
    if data[:4] not in (b'\xca\xfe\xba\xbe', b'\xca\xfe\xba\xbf'):
        raise ValueError('MenuBarAgent is not a fat Mach-O')
    fat64 = data[:4] == b'\xca\xfe\xba\xbf'
    count, = struct.unpack_from('>I', data, 4)
    width = 32 if fat64 else 20
    slices = []
    for index in range(count):
        at = 8 + index * width
        if at + width > len(data):
            raise ValueError('truncated fat header')
        cputype, cpusubtype = struct.unpack_from('>II', data, at)
        if cputype != 0x0100000C:
            continue
        offset, size = (struct.unpack_from('>QQ', data, at + 8) if fat64
                        else struct.unpack_from('>II', data, at + 8))
        if offset + size > len(data):
            raise ValueError('an arm64 slice runs past the end of the file')
        name = SLICE_NAMES.get(cpusubtype & 0xFF, f'subtype{cpusubtype & 0xFF}')
        slices.append((name, data[offset:offset + size]))
    if not slices:
        raise ValueError('the fat MenuBarAgent has no arm64 slice')
    return slices


def resolve_sdk(args):
    if args.sdk:
        return str(args.sdk)
    env = os.environ.get('MACOS_SDK')
    if env:
        return env
    bt = bt_builder()
    if bt.LINUX:
        return bt._auto_sdk()
    return bt.command(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], capture_output=True, text=True).stdout.strip()


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--menubar-agent', required=True, type=Path,
                        help='the original macOS 27.3 MenuBarAgent extracted from the SystemOS image')
    parser.add_argument('--output', required=True, type=Path, help='external directory; runtime/ is created inside it')
    parser.add_argument('--pins', type=Path, default=DEFAULT_PINS, help='pin table JSON (default: pins-26c5035r.json)')
    parser.add_argument('--di-mount', type=Path,
                        help='reuse an already-built & signed helpers/piano-di-mount (else compile mount-di.c here)')
    parser.add_argument('--sdk', type=Path, help='macOS SDK (default: $MACOS_SDK, then the usual locations)')
    args = parser.parse_args()
    bt = bt_builder()
    out = external_output(args.output)
    runtime = out / 'runtime'
    build = out / 'build'
    for directory in (build, runtime, *(runtime / d for d in ('MacOS', 'helpers', 'launchd'))):
        if directory.is_symlink():
            raise ValueError('Output directories must not be symlinks')
        external_output(directory)
        directory.mkdir(parents=True, exist_ok=True)
    if any(path.is_symlink() for path in runtime.rglob('*')) or any(path.is_symlink() for path in build.rglob('*')):
        raise ValueError('Existing output contains a symlink')
    (runtime / 'report.json').unlink(missing_ok=True)
    menubar = args.menubar_agent.expanduser().resolve(strict=True)
    if not menubar.is_file():
        raise ValueError(f'--menubar-agent {menubar}: not a file')
    pins = args.pins.expanduser().resolve()
    if not pins.is_file():
        raise ValueError(f'--pins {pins}: not a file')
    sdk = resolve_sdk(args)

    # 1. Re-pin both slices and re-sign them per thin slice (dynamic_island.py validates the pinned package facts).
    result = subprocess.run([sys.executable, str(HERE / 'dynamic_island.py'), '--binary', str(menubar),
                             '--pins', str(pins), '--output-dir', str(build)],
                            timeout=600, capture_output=True, text=True)
    if result.returncode:
        detail = (result.stderr or result.stdout).strip().splitlines()[-5:]
        raise ValueError('dynamic_island.py failed:\n  ' + '\n  '.join(detail))
    patched = build / 'MenuBarAgent.patched'
    if not patched.is_file():
        raise ValueError('dynamic_island.py produced no MenuBarAgent.patched')

    # 2. Stage the agent + its hash file (mount-di.c reads exactly 64 hex chars, no newline; root 0400).
    agent = runtime / 'MacOS/MenuBarAgent'
    agent.write_bytes(patched.read_bytes())
    agent.chmod(0o755)
    hash_file = runtime / 'MenuBarAgent.sha256'
    hash_file.write_text(hashlib.sha256(agent.read_bytes()).hexdigest())
    hash_file.chmod(0o400)

    # 3. The mount helper: reused from the Bluetooth runtime, or compiled + signed here.
    mount = runtime / 'helpers/piano-di-mount'
    if args.di_mount:
        source = args.di_mount.expanduser().resolve(strict=True)
        if source.is_symlink() or not source.is_file():
            raise ValueError(f'--di-mount {source}: not a regular file')
        mount.write_bytes(source.read_bytes())
    else:
        bt.compile_program('mount-di.c', mount, sdk=sdk)
        entitlements = build / 'di-mount-entitlements.plist'
        entitlements.write_bytes(plistlib.dumps({'com.apple.private.security.no-container': True,
                                                 'com.apple.private.bindfs-allow': True}))
        bt.sign(mount, MOUNT_ID, entitlements)
    mount.chmod(0o755)

    # 4. The launchd job (byte for byte from the Bluetooth runtime's copy).
    job = runtime / 'launchd/com.unixnu.piano-dynamic-island.plist'
    job.write_bytes(DI_PLIST.read_bytes())
    job.chmod(0o644)

    # 5. The report: every staged file's sha256, the fat agent's BOTH slice CDHashes, the helper's CDHash.
    cdhashes = {}
    for name, data in fat_arm64_slices(agent.read_bytes()):
        cd = trust_helpers().cdhash_bytes(data, f'MenuBarAgent {name}')
        if cd is None:
            raise ValueError(f'MenuBarAgent {name}: not a thin Mach-O')
        cdhashes[name] = cd.hex()
    mount_cd = trust_helpers().cdhash(mount)
    files = {
        'MacOS/MenuBarAgent': {'sha256': sha(agent), 'bytes': agent.stat().st_size, 'cdhashes': cdhashes},
        'MenuBarAgent.sha256': {'sha256': sha(hash_file), 'bytes': hash_file.stat().st_size},
        'helpers/piano-di-mount': {'sha256': sha(mount), 'bytes': mount.stat().st_size,
                                   'cdhash': mount_cd.hex() if mount_cd else None},
        'launchd/com.unixnu.piano-dynamic-island.plist': {'sha256': sha(job), 'bytes': job.stat().st_size},
    }
    inputs = {rel(p): sha(p) for p in (HERE / 'dynamic_island.py', pins, BT_DIR / 'mount-di.c', DI_PLIST)}
    commit = bt.command(['git', '-C', str(REPO), 'rev-parse', 'HEAD'], capture_output=True, text=True).stdout.strip()
    report = {'format': 1, 'build': BUILD, 'source_commit': commit, 'pins_sha256': sha(pins),
              'files': files, 'inputs': inputs}
    (runtime / 'report.json').write_text(json.dumps(report, indent=2, sort_keys=True) + '\n')
    print('piano-dynamic-island runtime built: ' + str(runtime))
    for name, cd in cdhashes.items():
        print(f'{name} (slice): CDHash={cd}')
    return 0


if __name__ == '__main__':
    try:
        raise SystemExit(main())
    except (OSError, ValueError, subprocess.TimeoutExpired) as error:
        raise SystemExit(str(error)) from None