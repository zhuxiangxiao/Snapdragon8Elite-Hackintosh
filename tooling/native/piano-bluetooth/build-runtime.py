#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang. All rights reserved.
"""Build the locked macOS Bluetooth runtime outside every Git checkout.

This builds files only. It does not mount disks, run bluetoothd, access a
controller, alter the image recipe, or install anything on the host/tablet.

On Linux (or with --linux) the same runtime is cross-built with
metal-v2/bin/darwin-a830-cc and signed/verified in pure Python with
tooling/k27/sign_macho_4k.py: zero xcrun, zero lipo, zero codesign, and a
report.json schema identical on both paths.
"""
from __future__ import annotations

import argparse
import hashlib
import importlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import struct
import subprocess
import sys

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
PIN = 'effe4ec5c57cd400a5f818b21c9903fef237edbc'
BUILD = '26C5035r'
TARGET = 'arm64e-apple-macos27.0'
LINUX = sys.platform != 'darwin'   # --linux forces it on any host; on Linux this is the only path
sys.dont_write_bytecode = True
sys.path.insert(0, str(HERE / 'patcher'))
native = importlib.import_module('native_macos27')

_SIGNER = None


def signer():
    """tooling/k27/sign_macho_4k.py as a module: the pure-Python 4 KiB signer and verifier the Linux path uses."""
    global _SIGNER
    if _SIGNER is None:
        sys.path.insert(0, str(REPO / 'tooling/k27'))
        _SIGNER = importlib.import_module('sign_macho_4k')
    return _SIGNER


def signature_linux(path):
    """The 40-hex CDHash + identifier of a Linux-signed Mach-O (verify_macho_4k checks slots and code page hashes)."""
    meta = signer().verify_macho_4k(Path(path).read_bytes())
    return {'cdhash': meta['cdhash'], 'identifier': meta['identifier']}


def input_signature_linux(path):
    """The identifier + CDHash of the original Apple thin input. The unpatched daemon is 16 KiB-signed
    (pageSize shift=14), so the read goes through extract_signature_metadata() — which parses the
    CodeDirectory without the page-size gate; verify_macho_4k()'s 4 KiB (shift=12) enforcement stays on
    our re-signed output (sign() -> signature_linux), never on the input."""
    data = Path(path).read_bytes()
    mod = signer()
    meta = mod.extract_signature_metadata(data)
    info = mod.parse_macho(data)
    cs = info['cs']
    if cs is None:
        raise ValueError('input has no LC_CODE_SIGNATURE')
    _, blobs = mod._parse_superblob(data, cs['dataoff'], cs['datasize'])
    cd = blobs.get(mod.CSSLOT_CODEDIRECTORY)
    if cd is None or len(cd) < mod.CD_HDR_SIZE:
        raise ValueError('input has no valid CodeDirectory')
    return {'cdhash': hashlib.sha256(cd).hexdigest()[:40], 'identifier': meta['identifier']}


def entitlements_linux(path):
    """The signed entitlements of a Mach-O as a dict (the codesign --display --entitlements path's Linux equivalent)."""
    meta = signer().extract_signature_metadata(Path(path).read_bytes())
    for slot, decode in (('ent_xml_blob', plistlib.loads), ('ent_der_blob', signer().decode_der_entitlements)):
        blob = meta.get(slot)
        if blob is not None and len(blob) > 8:
            return decode(blob[8:])
    return {}


def _auto_sdk():
    """The Linux path's default SDK: --sdk, then $MACOS_SDK, then the usual /opt/unixnu-linux locations."""
    for cand in (Path('/opt/unixnu-linux/sdks/MacOSX.sdk'), Path('/opt/unixnu-linux/sdks/MacOSX26.1.sdk')):
        if cand.is_dir():
            return str(cand)
    raise ValueError('no macOS SDK: pass --sdk, set $MACOS_SDK, or install /opt/unixnu-linux/sdks/MacOSX*.sdk')


def extract_arm64e_slice(src, dst):
    """The arm64e thin slice of a Mach-O file at dst, pure Python (the lipo replacement the Linux path needs): a thin
    0xFEEDFACF file is copied; a FAT (0xCAFEBABE / 0xCAFEBABF) yields its CPU_TYPE_ARM64 (0x0100000C) slice whose
    cpusubtype low byte is 2 (CPU_SUBTYPE_ARM64E)."""
    src, dst = Path(src), Path(dst)
    data = src.read_bytes()
    magic = data[:4]
    if magic == b'\xcf\xfa\xed\xfe':
        dst.write_bytes(data)
        return
    if magic in (b'\xca\xfe\xba\xbe', b'\xca\xfe\xba\xbf'):
        fat64 = magic == b'\xca\xfe\xba\xbf'
        count, = struct.unpack_from('>I', data, 4)
        width = 32 if fat64 else 20
        for index in range(count):
            at = 8 + index * width
            if at + width > len(data):
                raise ValueError(f'{src}: truncated fat header')
            cputype, cpusubtype = struct.unpack_from('>II', data, at)
            if cputype != 0x0100000C or (cpusubtype & 0xFF) != 2:
                continue
            offset, size = (struct.unpack_from('>QQ', data, at + 8) if fat64
                            else struct.unpack_from('>II', data, at + 8))
            if offset + size > len(data):
                raise ValueError(f'{src}: the arm64e slice runs past the end of the file')
            dst.write_bytes(data[offset:offset + size])
            return
        raise ValueError(f'{src}: no arm64e slice')
    raise ValueError(f'{src}: not a Mach-O')


def command(argv, **kwargs):
    return subprocess.run([str(a) for a in argv], check=True, timeout=120, **kwargs)


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def signature(path):
    if LINUX:
        return signature_linux(path)
    command(['codesign', '--verify', '--strict', path], capture_output=True)
    detail = command(['codesign', '--display', '--verbose=4', path], capture_output=True, text=True).stderr
    cdhash = re.search(r'^CDHash=([0-9a-f]{40})$', detail, re.M)
    identifier = re.search(r'^Identifier=(.+)$', detail, re.M)
    if not cdhash or not identifier:
        raise ValueError('Missing code signature identity: ' + path.name)
    return {'cdhash': cdhash[1], 'identifier': identifier[1]}


def entitlements(path):
    if LINUX:
        return entitlements_linux(path)
    data = command(['codesign', '--display', '--entitlements', ':-', path], capture_output=True).stdout
    return plistlib.loads(data) if data.strip() else {}


def sign(path, identifier=None, entitlement=None, preserve=False, preserve_from=None):
    if LINUX:
        signed, _cdhash = signer().sign_macho_4k(
            Path(path).read_bytes(), identifier,
            entitlements=Path(entitlement).read_bytes() if entitlement else None,
            preserve_from=Path(preserve_from).read_bytes() if preserve_from else None)
        Path(path).write_bytes(signed)
        Path(path).chmod(0o755)
        return signature_linux(path)
    args = ['codesign', '--force', '--sign', '-', '--pagesize', '4096']
    if identifier:
        args += ['--identifier', identifier]
    if entitlement:
        args += ['--entitlements', entitlement]
    if preserve:
        args += ['--preserve-metadata=identifier,entitlements,flags']
    command(args + [path], capture_output=True)
    return signature(path)


def external_output(path):
    path = path.expanduser().resolve()
    for parent in (path, *path.parents):
        if (parent / '.git').exists():
            raise ValueError('Apple runtime output must be outside every Git checkout')
    if path == Path('/') or path == Path.home():
        raise ValueError('Use a dedicated external output directory')
    return path


def compile_program(source, output, *, sdk, extra=()):
    if LINUX:
        cc = Path(os.environ.get('DARWIN_CC') or (REPO / 'metal-v2/bin/darwin-a830-cc'))
        env = {**os.environ, 'MACOS_SDK': str(sdk),
               'LLVM_BIN': os.environ.get('LLVM_BIN', '/opt/unixnu-linux/llvm/bin')}
        args = [str(cc), '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-deprecated-declarations',
                '-fstack-protector-strong', *extra, str(HERE / source), '-o', str(output)]
        subprocess.run(args, check=True, timeout=600, capture_output=True, env=env)
        return
    args = ['xcrun', '--sdk', 'macosx', 'clang', '-target', TARGET, '-isysroot', sdk,
            '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-deprecated-declarations',
            '-fstack-protector-strong', *extra, HERE / source, '-o', output]
    command(args, capture_output=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bluetoothd', required=True, type=Path, help='External, original macOS 27.3 daemon')
    parser.add_argument('--output', required=True, type=Path, help='External directory; runtime/ is created inside it')
    parser.add_argument('--sdk', type=Path, help='macOS SDK, default xcrun macosx')
    parser.add_argument('--linux', action='store_true', help='force the pure-Linux cross-build path on any host')
    args = parser.parse_args()
    global LINUX
    LINUX = args.linux or LINUX
    out = external_output(args.output)
    runtime = out / 'runtime'
    build = out / 'build'
    for directory in (build, runtime, *(runtime / d for d in ('bin', 'lib', 'helpers', 'scripts', 'launchd'))):
        if directory.is_symlink():
            raise ValueError('Output directories must not be symlinks')
        external_output(directory)
        directory.mkdir(parents=True, exist_ok=True)
    if any(path.is_symlink() for path in runtime.rglob('*')):
        raise ValueError('Existing runtime output contains a symlink')
    if any(path.is_symlink() for path in build.rglob('*')):
        raise ValueError('Existing build output contains a symlink')
    # A failed partial invocation must never leave an apparently usable report.
    (runtime / 'report.json').unlink(missing_ok=True)
    source = args.bluetoothd.expanduser().resolve(strict=True)
    thin = build / 'bluetoothd.arm64e'
    if LINUX:
        extract_arm64e_slice(source, thin)
    elif source.read_bytes()[:4] == b'\xcf\xfa\xed\xfe':
        shutil.copyfile(source, thin)
    else:
        command(['lipo', source, '-thin', 'arm64e', '-output', thin], capture_output=True)
    image = native.NativeImage(thin)  # Hash, UUID, CPU ABI, cave and tables checked here.
    original_entitlements = entitlements(thin)
    original_signature = input_signature_linux(thin) if LINUX else signature(thin)
    if LINUX:
        sdk = str(args.sdk or os.environ.get('MACOS_SDK') or _auto_sdk())
    else:
        sdk = str(args.sdk or command(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], capture_output=True, text=True).stdout.strip())
    header = build / 'qbt_macos27_layout.h'
    header.write_text(native.layout_header())
    type0 = runtime / 'lib/QcaBTType0.dylib'
    compile_program('userland/Type0.c', type0, sdk=sdk,
                    extra=['-dynamiclib', '-install_name', native.NATIVE_DYLIB.decode(), '-fvisibility=hidden',
                           '-I', str(build), '-DQBT_LAYOUT_HEADER="qbt_macos27_layout.h"'])
    sign(type0, 'com.unixnu.piano.bluetooth.Type0')
    blue = runtime / 'bin/BlueTool'
    compile_program('userland/BlueTool.c', blue, sdk=sdk, extra=['-fblocks'])
    own_entitlements = build / 'no-container.plist'
    own_entitlements.write_bytes(plistlib.dumps({'com.apple.private.security.no-container': True}))
    sign(blue, 'com.unixnu.piano.bluetooth.BlueTool', own_entitlements)
    patched = image.vendor_routing().volatile_root_keys().h4_shutdown().capability_adapter()
    daemon = runtime / 'bin/bluetoothd'
    daemon.write_bytes(patched.data)
    daemon.chmod(0o755)
    signed = sign(daemon, preserve=True, preserve_from=thin)
    if entitlements(daemon) != original_entitlements or signed['identifier'] != original_signature['identifier']:
        raise ValueError('Original daemon entitlements or identifier changed')
    final = native.ios._inspect.Image(daemon)
    if final.uuid != native.ORIGINAL_UUID or final.subtype != 0x80000002:
        raise ValueError('Signed daemon ABI or UUID changed')
    if final.data.count(native.NATIVE_DYLIB + b'\0') != 1:
        raise ValueError('Capability-library load command differs')
    mount = runtime / 'helpers/piano-bt-runtime-mount'
    compile_program('mount-runtime.c', mount, sdk=sdk)
    mount_entitlements = build / 'mount-entitlements.plist'
    mount_entitlements.write_bytes(plistlib.dumps({'com.apple.private.security.no-container': True,
                                                  'com.apple.private.bindfs-allow': True}))
    sign(mount, 'com.unixnu.piano.bluetooth.mount', mount_entitlements)
    di_mount = runtime / 'helpers/piano-di-mount'
    compile_program('mount-di.c', di_mount, sdk=sdk)
    di_entitlements = build / 'di-mount-entitlements.plist'
    di_entitlements.write_bytes(plistlib.dumps({'com.apple.private.security.no-container': True,
                                                  'com.apple.private.bindfs-allow': True}))
    sign(di_mount, 'com.unixnu.piano-dynamic-island.mount', di_entitlements)
    probe = runtime / 'helpers/piano-bt-probe'
    compile_program('probe.m', probe, sdk=sdk,
                    extra=['-fobjc-arc', '-fblocks', '-framework', 'Foundation', '-framework', 'IOBluetooth', '-framework', 'CoreBluetooth'])
    # This boot's explicitly authorized scan must not wait for an unattended TCC
    # dialog. Scope the grant to this signed discovery probe and the precise
    # service requested by CBManager, without changing a user's TCC database.
    probe_entitlements = build / 'probe-entitlements.plist'
    probe_entitlements.write_bytes(plistlib.dumps({'com.apple.private.security.no-container': True,
                                                  'com.apple.private.tcc.allow': ['kTCCServiceBluetoothAlways']}))
    sign(probe, 'com.unixnu.piano.bluetooth.probe', probe_entitlements)
    for src, dest in (('start-runtime.sh', 'scripts/piano-bluetooth-start'),
                      ('com.unixnu.piano-bluetooth-path1.plist', 'launchd/com.unixnu.piano-bluetooth-path1.plist'),
                      ('com.unixnu.piano-dynamic-island.plist', 'launchd/com.unixnu.piano-dynamic-island.plist')):
        target = runtime / dest
        shutil.copyfile(HERE / src, target)
        target.chmod(0o755 if dest.startswith('scripts/') else 0o644)
    code_names = ('bin/bluetoothd', 'bin/BlueTool', 'lib/QcaBTType0.dylib',
                  'helpers/piano-bt-runtime-mount', 'helpers/piano-bt-probe', 'helpers/piano-di-mount')
    files = {}
    for name in code_names:
        path = runtime / name
        path.chmod(0o755)
        files[name] = dict(signature(path), sha256=sha(path), bytes=path.stat().st_size,
                           entitlement_count=len(entitlements(path)))
    marker = runtime / 'bin/PianoBluetooth.runtime'
    marker.write_text(json.dumps({'format': 1, 'build': BUILD, 'native_input_sha256': native.ORIGINAL_SHA256,
                                 'files': {n: files[n]['sha256'] for n in code_names[:3]}}, sort_keys=True) + '\n')
    marker.chmod(0o644)
    checked = (*code_names[:3], 'bin/PianoBluetooth.runtime')
    (runtime / 'runtime.sha256').write_text(''.join(f'{sha(runtime / n)}  {n}\n' for n in checked))
    for name in ('bin/PianoBluetooth.runtime', 'runtime.sha256', 'scripts/piano-bluetooth-start',
                 'launchd/com.unixnu.piano-bluetooth-path1.plist',
                 'launchd/com.unixnu.piano-dynamic-island.plist'):
        path = runtime / name
        files[name] = {'sha256': sha(path), 'bytes': path.stat().st_size}
    inputs = {str(p.relative_to(HERE)): sha(p) for p in sorted(HERE.rglob('*'))
              if p.is_file() and '__pycache__' not in p.parts and p.suffix != '.pyc'}
    commit = command(['git', '-C', REPO, 'rev-parse', 'HEAD'], capture_output=True, text=True).stdout.strip()
    report = {'format': 1, 'build': BUILD, 'target': TARGET, 'upstream_commit': PIN, 'source_commit': commit,
              'native_input_sha256': native.ORIGINAL_SHA256, 'native_uuid': native.ORIGINAL_UUID,
              'native_entitlements_preserved': True, 'native_entitlement_count': len(original_entitlements),
              'hardware_verified': False, 'files': files, 'inputs': inputs, 'patch': patched.report()}
    (runtime / 'report.json').write_text(json.dumps(report, indent=2, sort_keys=True) + '\n')
    print('piano-bt-path1 runtime built: ' + str(runtime))
    print('version=' + BUILD + ' signed_machos=6 hardware_verified=false')
    return 0


if __name__ == '__main__':
    try:
        raise SystemExit(main())
    except subprocess.CalledProcessError as error:
        detail = error.stderr.decode(errors='replace') if isinstance(error.stderr, bytes) else error.stderr or ''
        raise SystemExit(f'Build command failed ({error.returncode}): {detail.strip()}') from None
    except (OSError, ValueError, subprocess.TimeoutExpired) as error:
        raise SystemExit(str(error)) from None
