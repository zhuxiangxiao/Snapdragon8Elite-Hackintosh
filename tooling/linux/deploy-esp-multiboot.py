#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Deploy the Pure UniXNU Multi-OS ESP menu: kernel/ADT/trust/seed payloads, firmware and a clean unixnu.toml.

macOS / HyperOS / Linux / Fastboot switch directly in the UniXNU UEFI menu — our UniXNU UEFI FD with the
firmware/patches/unixnu/0003-UniXNULib-piano-boot-flag-menu-actions menu actions — so the tablet boots without a
PC every day. Pure Python, zero third-party dependencies, safe & idempotent:

  1. NEVER deletes or overwrites EFI/Microsoft, EFI/systemd, EFI/ubuntu, EFI/debian or loader/ (every write is
     under EFI/UniXNU/ and refused elsewhere);
  2. backs up an existing EFI/UniXNU/unixnu.toml to unixnu.toml.bak-<timestamp> before writing;
  3. atomic temp-file write + SHA-256 read-back of every copied payload (kernel.macho, kernel.macho.adt,
     kernel.macho.trustcache, scratch-data.img, firmware files);
  4. generates a clean unixnu.toml (version 1, [boot] timeout 5 default macos connect_all, [ui] landscape splash,
     [kits] autoload false) with macos, optional macos-prev (--keep-prev), android (HyperOS), optional linux and
     fastboot (Reboot to Bootloader) entries;
  5. NEVER writes 3-codes, MACs, serials or personal LBAs (the store LBA only via --data-store-lba).

    deploy-esp-multiboot.py --esp-mount /boot/efi --kc KC --adt ADT --trust TRUST [--seed SEED] [--firmware-dir DIR]
                            [--profile PATH] [--data-store-lba N] [--root-part NAME]
                            [--linux-kernel K] [--linux-dtb D] [--linux-root PART] [--installer-dir DIR]
                            [--logo-bmp BMP] [--keep-prev] [--ram-dir DIR] [--dry-run]
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import sys
import tempfile
import time

try:
    import tomllib
except ModuleNotFoundError:
    try:
        import tomli as tomllib
    except ModuleNotFoundError:
        from pip._vendor import tomli as tomllib

D = Path(__file__).resolve().parents[2]
ROOT = 'EFI/UniXNU'
PAYLOADS = ROOT + '/Payloads'
PREV = 'Payloads/previous'   # the --keep-prev rollback directory, relative to EFI/UniXNU
TOML = ROOT + '/unixnu.toml'
PROTECTED_DIRS = ('EFI/Microsoft', 'EFI/systemd', 'EFI/ubuntu', 'EFI/debian', 'loader')
DEFAULT_PROFILE = D / 'configs/profiles/piano-120hz-v2.toml'
DEFAULT_FIRMWARE = D / 'out/firmware'
# The payload roles and the file names DarwinBoot loads below EFI/UniXNU (tooling/k273/build-k273-esp.py's layout).
REQUIRED_ROLES = (('kc', 'kernel.macho', 0o755), ('adt', 'kernel.macho.adt', 0o644),
                  ('trust', 'kernel.macho.trustcache', 0o644))
OPTIONAL_ROLES = (('seed', 'scratch-data.img', 0o644),)
ROLES = REQUIRED_ROLES + OPTIONAL_ROLES
INSTALLER_REL = 'EFI/piano-installer'
# --ram-dir candidate sources per role, most specific first; verified against build-A-bundled.json's shas.
RAM_CANDIDATES = {
    'kc': ('out/k273/kc-k273-native.bin', 'out/k27/kc-k27-native.bin'),
    'adt': ('out/adt/piano.adt', 'out/adt/piano-k27.adt'),
    'trust': ('out/userland/full-parity/kernel.macho.trustcache', 'out/userland/stage/kernel.macho.trustcache'),
    'seed': ('out/userland/full-parity/scratch-data.img', 'out/userland/stage/scratch-data.img'),
}


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def boot_args(profile_path, root_part, data_store_lba=None, has_seed=False):
    """The macos entry's boot line: the profile's tokens with the root part and optional legacy store binding."""
    profile = tomllib.loads(Path(profile_path).read_text())
    args = [a for a in profile.get('args', [])
            if not a.startswith(('native-ufs-root-part=', 'data-persist=', 'data-store-lba=',
                                 'data-volatile-mib=', 'data-volatile-reserve-mib=',
                                 'data-store-concurrent=', 'data-store-write-back='))]
    args.append(f'native-ufs-root-part={root_part}')
    if data_store_lba is not None:
        args += ['data-persist=2', f'data-store-lba={data_store_lba}']
    elif has_seed:
        args.append('data-persist=0')
    return ' '.join(args)


def entry_text(entry):
    return '[[entry]]\n' + ''.join(f'{k} = {json.dumps(str(v))}\n' for k, v in entry.items())


def toml_text(entries, logo=False):
    ui = ('[ui]\ntitle = "Xiaomi Pad 8 Pro"\nlayout = "landscape"\nboot_splash = true\nsplash_hold_ms = 0\n'
          + ('logo_bmp = "logo.bmp"\n' if logo else ''))
    head = ('# Pure UniXNU Multi-OS menu for Xiaomi Pad 8 Pro (tooling/linux/deploy-esp-multiboot.py).\n'
            '# macOS (this deploy), HyperOS (android), Linux (when present), Installer (when present) and ABL fastboot switch in the UniXNU UEFI menu.\n'
            'version = 1\n[boot]\ntimeout = 5\ndefault = "macos"\nconnect_all = true\n' + ui + '[kits]\nautoload = false\n')
    return head + ''.join(entry_text(e) for e in entries)


def macos_entry(args_line, path='kernel.macho', initrd=None, title='macOS', ident='macos'):
    entry = {'id': ident, 'title': title, 'type': 'xnu', 'path': path}
    if initrd:
        entry['initrd'] = initrd
    entry['args'] = args_line
    return entry


def android_entry():
    return {'id': 'android', 'title': 'HyperOS', 'type': 'action', 'action': 'android'}


def fastboot_entry():
    return {'id': 'fastboot', 'title': 'Reboot to Bootloader', 'type': 'action', 'action': 'fastboot'}


def linux_entry(kernel, dtb, root_part, initrd=None):
    entry = {'id': 'linux', 'title': 'Linux', 'type': 'linux', 'path': kernel, 'dtb': dtb, 'root': root_part}
    if initrd:
        entry['initrd'] = initrd
    return entry


def installer_entry(path='../piano-installer/Image', initrd='../piano-installer/initramfs.img',
                    dtb='../piano-installer/piano.dtb', cmdline=''):
    entry = {
        'id': 'installer',
        'title': 'Piano Installer',
        'type': 'linux',
        'path': path,
        'initrd': initrd,
        'dtb': dtb,
    }
    if cmdline:
        entry['args'] = cmdline
    return entry


def windows_entry(path):
    return {'id': 'windows', 'title': 'Windows', 'type': 'efi', 'path': path}


def find_ci_path(base, parts, require_file=False):
    """Case-insensitive traversal below BASE for FAT32 paths; backtracks across case-colliding dirs."""
    cur = Path(base)
    if not parts:
        return cur
    if not cur.is_dir():
        return None
    want = parts[0].lower()
    matches = [child for child in sorted(cur.iterdir(), key=lambda p: p.name.lower())
               if child.name.lower() == want]
    if len(parts) == 1:
        for child in matches:
            if not require_file or child.is_file():
                return child
        return None
    for child in matches:
        if not child.is_dir():
            continue
        hit = find_ci_path(child, parts[1:], require_file=require_file)
        if hit is not None:
            return hit
    return None


def detect_windows(esp):
    """UEFI backslash path when EFI/Microsoft/Boot/bootmgfw.efi exists (case-insensitive) on ESP."""
    hit = find_ci_path(esp, ('EFI', 'Microsoft', 'Boot', 'bootmgfw.efi'), require_file=True)
    if hit is None:
        return None
    rel = hit.relative_to(esp).parts
    return '\\' + '\\'.join(rel)


def esp_path(path, esp, root_dir):
    """PATH as an entry path UniXNULib resolves below EFI/UniXNU, or None when it is not on the ESP."""
    resolved = Path(path).resolve()
    if resolved.is_relative_to(esp):
        return os.path.relpath(resolved, root_dir)
    return None


def detect_linux(esp, root_dir):
    """(kernel, dtb, initrd_or_none) entry paths in priority order across standard ESP Linux directories."""
    search_dirs = (
        root_dir / 'Linux-yz',
        esp / 'Linux-yz',
        esp / 'EFI/linux',
        esp / 'Linux',
    )
    for candidate_dir in search_dirs:
        if not candidate_dir.is_dir():
            continue
        kernel = candidate_dir / 'vmlinuz'
        if not kernel.is_file():
            continue
        dtb = kernel.with_name(kernel.stem + '.dtb')
        if not dtb.is_file():
            candidates = sorted(candidate_dir.glob('*.dtb'))
            dtb = candidates[0] if candidates else None
        if dtb is None or not dtb.is_file():
            continue
        initrd = None
        for name in ('initrd', 'initrd.img'):
            cand = candidate_dir / name
            if cand.is_file():
                initrd = os.path.relpath(cand, root_dir)
                break
        return (os.path.relpath(kernel, root_dir), os.path.relpath(dtb, root_dir), initrd)
    return None


def detect_installer(esp, root_dir, installer_dir=None, allow_unwritten=False):
    """Detect Piano Installer bundle under EFI/piano-installer or explicit --installer-dir."""
    cand = None
    if installer_dir is not None:
        cand = Path(installer_dir).resolve()
    elif esp is not None:
        cand = find_ci_path(esp, ('EFI', 'piano-installer'))
        if cand is None:
            cand = esp / INSTALLER_REL
    if cand is None:
        return None

    img = cand / 'Image'
    initrd = cand / 'initramfs.img'
    dtb = cand / 'piano.dtb'
    have_all = img.is_file() and initrd.is_file() and dtb.is_file()
    if not have_all:
        if installer_dir is not None and not allow_unwritten:
            raise SystemExit(f'--installer-dir {cand}: missing Image, initramfs.img, or piano.dtb')
        if installer_dir is None:
            return None

    cmdline_file = cand / 'cmdline'
    cmdline = cmdline_file.read_text().strip() if cmdline_file.is_file() else ''
    if esp is not None and root_dir is not None and cand.is_relative_to(esp):
        return installer_entry(
            path=os.path.relpath(cand / 'Image', root_dir),
            initrd=os.path.relpath(cand / 'initramfs.img', root_dir),
            dtb=os.path.relpath(cand / 'piano.dtb', root_dir),
            cmdline=cmdline,
        )
    return installer_entry(cmdline=cmdline)


def upsert_installer_toml(toml_path, entry):
    """Insert or replace [[entry]] id = 'installer' inside an existing or new unixnu.toml."""
    block = entry_text(entry)
    if not toml_path.is_file():
        head = (
            '# Pure UniXNU Multi-OS menu for Xiaomi Pad 8 Pro (tooling/linux/deploy-esp-multiboot.py).\n'
            'version = 1\n[boot]\ntimeout = 5\ndefault = "installer"\nconnect_all = true\n'
            '[kits]\nautoload = false\n'
        )
        return head + block
    text = toml_path.read_text()
    parts = re.split(r'(?=^\[\[entry\]\]\s*$)', text, flags=re.M)
    out_parts, replaced = [], False
    for part in parts:
        if part.lstrip().startswith('[[entry]]') and re.search(r'^\s*id\s*=\s*"installer"\s*$', part, re.M):
            if not replaced:
                out_parts.append(block)
                replaced = True
        else:
            out_parts.append(part)
    if not replaced:
        sep = '' if (not text or text.endswith('\n')) else '\n'
        out_parts.append(sep + block)
    return ''.join(out_parts)


def load_gpt_roles(gpt_device=None, gpt_file=None, partition=None):
    """Read-only call into sibling gpt-layout.py to resolve root_part and linux_root without computing data_store_lba."""
    helper = Path(__file__).resolve().with_name('gpt-layout.py')
    spec = importlib.util.spec_from_file_location('piano_gpt_layout', helper)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    src = gpt_device if gpt_device is not None else gpt_file
    gpt = mod.read_gpt(Path(src))
    roles = mod.detect_multiboot_partitions(gpt)
    mac_role = roles.get('macos')
    linux_role = roles.get('linux_root')
    return {
        'root_part': partition or (mac_role['name'] if mac_role else 'macos'),
        'linux_root': linux_role['name'] if linux_role else 'linux_data',
    }


def load_gpt_plan(gpt_device=None, gpt_file=None, partition=None):
    """Read-only call into sibling gpt-layout.py to resolve data_store_lba, root_part, and linux_root."""
    helper = Path(__file__).resolve().with_name('gpt-layout.py')
    spec = importlib.util.spec_from_file_location('piano_gpt_layout', helper)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    src = gpt_device if gpt_device is not None else gpt_file
    gpt = mod.read_gpt(Path(src))
    plan = mod.plan_macos_layout(gpt, partition_name=partition, device_path=gpt_device)
    roles = plan.get('multiboot') or mod.detect_multiboot_partitions(gpt)
    linux_role = roles.get('linux_root')
    return {
        'root_part': plan['partition'],
        'data_store_lba': plan['data_store_lba'],
        'linux_root': linux_role['name'] if linux_role else 'linux_data',
    }


def ram_dir_sources(ram_dir):
    """role -> path discovered from a RAM build's directory: build-A-bundled.json's shas verified against candidates."""
    ram_dir = Path(ram_dir).resolve()
    record = ram_dir / 'build-A-bundled.json'
    if not record.is_file():
        raise SystemExit(f'--ram-dir {ram_dir}: no build-A-bundled.json (tooling/bootimg/build-ram-images.py writes it)')
    report = json.loads(record.read_text())
    images = report.get('images') or {}
    macos = next((info for name, info in images.items() if name.startswith('boot-piano-macos-ram-')), None)
    if macos is None:
        raise SystemExit(f'{record}: no macOS RAM image record (boot-piano-macos-ram-*): build it first')
    found, tried = {}, []
    for role, _name, _mode in REQUIRED_ROLES:
        want = macos.get(f'{role}_sha256')
        for rel in RAM_CANDIDATES[role]:
            cand = D / rel
            tried.append(str(cand))
            if not cand.is_file():
                continue
            if want and sha256(cand) != want:
                continue
            found[role] = cand
            break
    missing = [role for role, _n, _m in REQUIRED_ROLES if role not in found]
    if missing:
        raise SystemExit(f'--ram-dir {ram_dir}: no candidate matches the record for {", ".join(missing)} '
                         f'(tried: {"; ".join(tried)}); pass --kc/--adt/--trust explicitly')
    seed_want = macos.get('seed_sha256')
    if seed_want:
        for rel in RAM_CANDIDATES['seed']:
            cand = D / rel
            if cand.is_file() and sha256(cand) == seed_want:
                found['seed'] = cand
                break
        if 'seed' not in found:
            raise SystemExit(f'--ram-dir {ram_dir}: seed_sha256 {seed_want[:16]} missing from candidates; '
                             'pass --seed explicitly')
    return found


def atomic_write(dest, data, mode):
    """Temp-file write in dest's directory + os.replace: readers never see a half-written file."""
    dest.parent.mkdir(parents=True, exist_ok=True)
    fd, temporary = tempfile.mkstemp(dir=str(dest.parent), prefix=f'.{dest.name}.')
    try:
        with os.fdopen(fd, 'wb') as handle:
            handle.write(data)
            handle.flush()
            os.fchmod(handle.fileno(), mode)
        os.replace(temporary, dest)
    finally:
        Path(temporary).unlink(missing_ok=True)


def copy_verified(src, dest, mode, guard):
    """Atomic copy + SHA-256 read-back; every destination must be under the guarded directory."""
    src = Path(src)
    if not src.is_file():
        raise SystemExit(f'{src}: no such file')
    if not Path(dest).resolve().is_relative_to(guard):
        raise SystemExit(f'{dest}: refused — only {guard} is ever written')
    data = src.read_bytes()
    atomic_write(dest, data, mode)
    if sha256(dest) != hashlib.sha256(data).hexdigest():
        raise SystemExit(f'{dest}: SHA-256 read-back differs after the copy')
    return hashlib.sha256(data).hexdigest()


def main():
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0], formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--esp-mount', type=Path, help='the mounted FAT32 ESP (e.g. /boot/efi); required unless --dry-run')
    p.add_argument('--kc', type=Path, help='the kernel collection (a 27.3 build)')
    p.add_argument('--adt', type=Path, help='its ADT (the same build)')
    p.add_argument('--trust', type=Path, help='its trust cache (the full-parity staged one covers every Mach-O)')
    p.add_argument('--seed', type=Path, help='optional legacy Data seed (omit for native APFS Volume Group)')
    p.add_argument('--ram-dir', type=Path, help='a RAM build directory: discovers the payloads from build-A-bundled.json')
    p.add_argument('--installer-dir', type=Path,
                   help='standalone or staged Piano Installer directory (Image, initramfs.img, piano.dtb) to register')
    p.add_argument('--firmware-dir', type=Path, help=f'firmware to carry (default: {DEFAULT_FIRMWARE})')
    p.add_argument('--profile', type=Path, default=DEFAULT_PROFILE, help='the boot-args profile (default: piano-120hz-v2.toml)')
    p.add_argument('--data-store-lba', type=int, default=None, metavar='N',
                   help='bind the Data store to LBA N (data-persist=2); unset keeps data-persist=0 volatile-safe')
    p.add_argument('--root-part', default=None, metavar='NAME', help='the root image partition (default: macos, or GPT-detected)')
    gpt_src = p.add_mutually_exclusive_group()
    gpt_src.add_argument('--gpt-device', type=Path, help='read-only block device for automatic root-part/linux-root/data-store-lba')
    gpt_src.add_argument('--gpt-file', type=Path, help='read-only GPT dump file for automatic root-part/linux-root/data-store-lba')
    p.add_argument('--linux-kernel', type=Path, help='a Linux kernel on the ESP to add as an entry')
    p.add_argument('--linux-dtb', type=Path, help='its device tree blob')
    p.add_argument('--linux-root', default=None, metavar='PARTLABEL', help='the Linux entry root partition (default: linux_data, or GPT-detected)')
    win_opt = p.add_mutually_exclusive_group()
    win_opt.add_argument('--windows-efi', default=None, metavar='PATH',
                         help='explicit Windows UEFI loader path (e.g. \\EFI\\Microsoft\\Boot\\bootmgfw.efi)')
    win_opt.add_argument('--no-windows', action='store_true', help='omit the Windows entry even if bootmgfw.efi is present')
    p.add_argument('--logo-bmp', type=Path, help='a boot logo BMP (copied to EFI/UniXNU/logo.bmp)')
    p.add_argument('--keep-prev', action='store_true', help='back the current payloads up to Payloads/previous/ + a macos-prev entry')
    p.add_argument('--dry-run', action='store_true', help='print the full plan and the generated unixnu.toml; write nothing')
    a = p.parse_args()

    if not a.profile.is_file():
        raise SystemExit(f'--profile {a.profile}: not a file')

    esp = a.esp_mount.resolve() if a.esp_mount else None
    root_dir = (esp / ROOT) if esp else None

    sources = {}
    for role, flag in (('kc', a.kc), ('adt', a.adt), ('trust', a.trust), ('seed', a.seed)):
        if flag:
            sources[role] = Path(flag).resolve()
    if a.ram_dir:
        for role, path in ram_dir_sources(a.ram_dir).items():
            sources.setdefault(role, path)

    # Standalone --installer-dir registration path (invoked by boot/installer/piano-self-image).
    if a.installer_dir is not None and not any(r in sources for r in ('kc', 'adt', 'trust')):
        inst = detect_installer(esp, root_dir, installer_dir=a.installer_dir, allow_unwritten=a.dry_run)
        if a.dry_run:
            toml_target = (root_dir / 'unixnu.toml') if root_dir is not None else Path('unixnu.toml')
            print('== dry run: installer entry registration (nothing written) ==')
            print(f'  installer-dir: {a.installer_dir.resolve()}')
            print('--- unixnu.toml ---')
            print(upsert_installer_toml(toml_target, inst), end='')
            return 0
        if esp is None:
            raise SystemExit('--esp-mount is required (or --dry-run)')
        if not esp.is_dir() or not (esp / 'EFI').is_dir():
            raise SystemExit(f'{esp}: no EFI/ — is this the mounted ESP?')
        root_dir.mkdir(parents=True, exist_ok=True)
        toml_path = root_dir / 'unixnu.toml'
        if toml_path.is_file():
            stamp = time.strftime('%Y%m%d-%H%M%S', time.gmtime())
            shutil.copyfile(toml_path, root_dir / f'unixnu.toml.bak-{stamp}')
        new_text = upsert_installer_toml(toml_path, inst)
        atomic_write(toml_path, new_text.encode('utf-8'), 0o644)
        if toml_path.read_text() != new_text:
            raise SystemExit(f'{ROOT}/unixnu.toml: read-back differs after the write')
        print(f'{ROOT}/unixnu.toml: registered installer entry ({inst["path"]})')
        return 0

    has_seed = 'seed' in sources
    gpt_info = None
    if a.gpt_device or a.gpt_file:
        if has_seed:
            gpt_info = load_gpt_plan(gpt_device=a.gpt_device, gpt_file=a.gpt_file, partition=a.root_part)
        else:
            gpt_info = load_gpt_roles(gpt_device=a.gpt_device, gpt_file=a.gpt_file, partition=a.root_part)
    root_part = a.root_part if a.root_part is not None else (gpt_info['root_part'] if gpt_info else 'macos')
    if a.data_store_lba is not None:
        data_store_lba = a.data_store_lba
        lba_source = 'explicit'
    elif has_seed and gpt_info is not None:
        data_store_lba = gpt_info['data_store_lba']
        lba_source = f'auto:gpt ({a.gpt_device or a.gpt_file})'
    else:
        data_store_lba = None
        lba_source = 'none (native APFS Volume Group)' if not has_seed else 'none (volatile data-persist=0)'
    linux_root = a.linux_root if a.linux_root is not None else (gpt_info['linux_root'] if gpt_info else 'linux_data')
    args_line = boot_args(a.profile, root_part, data_store_lba, has_seed=has_seed)
    linux = None
    if a.linux_kernel:
        if not a.linux_kernel.is_file():
            raise SystemExit(f'--linux-kernel {a.linux_kernel}: not a file')
        dtb = a.linux_dtb
        if dtb is None or not dtb.is_file():
            raise SystemExit('--linux-kernel needs a --linux-dtb that exists')
        if esp is None:
            linux = (str(a.linux_kernel), str(dtb), None)   # dry-run without an ESP: print as given
        else:
            kernel = esp_path(a.linux_kernel, esp, root_dir)
            blob = esp_path(dtb, esp, root_dir)
            if kernel is None or blob is None:
                raise SystemExit('--linux-kernel/--linux-dtb must live on the ESP (the menu resolves them below EFI/UniXNU)')
            linux = (kernel, blob, None)
    elif esp is not None and (root_dir.is_dir() or esp.is_dir()):
        linux = detect_linux(esp, root_dir)

    windows = None
    if not a.no_windows:
        if a.windows_efi:
            windows = a.windows_efi
        elif esp is not None and esp.is_dir():
            windows = detect_windows(esp)

    installer = detect_installer(esp, root_dir, installer_dir=a.installer_dir, allow_unwritten=a.dry_run)

    active_roles = REQUIRED_ROLES + (OPTIONAL_ROLES if has_seed else ())

    def entries_with(prev, prev_has_seed=False):
        rows = [macos_entry(args_line, initrd='scratch-data.img' if has_seed else None)]
        if prev:
            rows.append(macos_entry(args_line, path=f'{PREV}/kernel.macho',
                                    initrd=f'{PREV}/scratch-data.img' if prev_has_seed else None,
                                    title='macOS (previous)', ident='macos-prev'))
        rows.append(android_entry())
        if linux:
            rows.append(linux_entry(linux[0], linux[1], linux_root, initrd=linux[2]))
        if installer:
            rows.append(installer)
        if windows:
            rows.append(windows_entry(windows))
        rows.append(fastboot_entry())
        return rows

    if a.dry_run:
        prev = bool(a.keep_prev and esp is not None and (root_dir / 'kernel.macho').is_file())
        prev_has_seed = bool(prev and (root_dir / 'scratch-data.img').is_file())
        missing = [role for role, _n, _m in REQUIRED_ROLES if role not in sources]
        detected_ids = [e['id'] for e in entries_with(prev, prev_has_seed)]
        print('== dry run: nothing is written ==')
        print(f'  entries: {", ".join(detected_ids)}')
        print(f'  data-store-lba: {data_store_lba if data_store_lba is not None else "unset"} ({lba_source})')
        print(f'  protected (untouched): {", ".join(PROTECTED_DIRS)}')
        for role, name, _mode in active_roles:
            src = sources.get(role)
            print(f'  {ROOT}/{name} <- {src}' if src else f'  {ROOT}/{name} <- (no source: {", ".join(missing) or "?"})')
        if a.logo_bmp:
            print(f'  {ROOT}/logo.bmp <- {a.logo_bmp}')
        if a.firmware_dir and a.firmware_dir.is_dir():
            print(f'  {ROOT}/firmware/{{PianoAudio,PianoVideo,PianoTouch,PianoKeyboard,PianoA830}}/* <- {a.firmware_dir}')
        if a.keep_prev:
            print(f'  {PAYLOADS}/previous/ <- the current payloads (rollback via macos-prev)'
                  if prev else '  (note: --keep-prev found no current payloads to back up)')
        if esp is not None and (root_dir / 'unixnu.toml').is_file():
            print(f'  {ROOT}/unixnu.toml.bak-<timestamp> <- the current unixnu.toml')
        print('--- unixnu.toml ---')
        print(toml_text(entries_with(prev, prev_has_seed), logo=bool(a.logo_bmp)), end='')
        return 0

    if esp is None:
        raise SystemExit('--esp-mount is required (or --dry-run)')
    if not esp.is_dir():
        raise SystemExit(f'--esp-mount {esp}: not a directory')
    if not (esp / 'EFI').is_dir():
        raise SystemExit(f'{esp}: no EFI/ — is this the mounted ESP?')
    missing = [role for role, _n, _m in REQUIRED_ROLES if role not in sources]
    if missing:
        raise SystemExit(f'no source for {", ".join(missing)}: pass --kc/--adt/--trust or --ram-dir')
    root_dir.mkdir(parents=True, exist_ok=True)
    guard = root_dir.resolve()

    # --keep-prev first: what is backed up is what the ESP holds NOW, before this run's payloads land.
    backed_prev = False
    prev_has_seed = False
    if a.keep_prev:
        for role, name, mode in ROLES:
            current = root_dir / name
            if current.is_file():
                copy_verified(current, root_dir / PREV / name, mode, guard)
                backed_prev = True
                if role == 'seed':
                    prev_has_seed = True
        if not backed_prev:
            print('note: --keep-prev found no current payloads to back up (fresh ESP)')

    for role, name, mode in active_roles:
        digest = copy_verified(sources[role], root_dir / name, mode, guard)
        print(f'{ROOT}/{name}: {digest[:16]} <- {sources[role]}')

    if a.firmware_dir:
        firmware = Path(a.firmware_dir)
        if firmware.is_dir():
            amp = firmware / 'PianoAudio/fs19xx.fsm'
            if amp.is_file():
                copy_verified(amp, root_dir / 'firmware/PianoAudio/fs19xx.fsm', 0o644, guard)
                print(f'{ROOT}/firmware/PianoAudio/fs19xx.fsm: carried')
            for sub in ('PianoVideo', 'PianoTouch', 'PianoKeyboard', 'PianoA830'):
                sub_dir = firmware / sub
                if sub_dir.is_dir():
                    for path in sorted(sub_dir.rglob('*')):
                        if path.is_file():
                            rel = path.relative_to(sub_dir).as_posix()
                            copy_verified(path, root_dir / 'firmware' / sub / rel, 0o644, guard)
                    print(f'{ROOT}/firmware/{sub}/: carried')
        elif a.firmware_dir != DEFAULT_FIRMWARE:
            raise SystemExit(f'--firmware-dir {firmware}: not a directory')

    if a.logo_bmp:
        if not a.logo_bmp.is_file():
            raise SystemExit(f'--logo-bmp {a.logo_bmp}: not a file')
        copy_verified(a.logo_bmp, root_dir / 'logo.bmp', 0o644, guard)
        print(f'{ROOT}/logo.bmp: carried')

    toml_path = root_dir / 'unixnu.toml'
    if toml_path.is_file():
        stamp = time.strftime('%Y%m%d-%H%M%S', time.gmtime())
        backup = root_dir / f'unixnu.toml.bak-{stamp}'
        shutil.copyfile(toml_path, backup)
        print(f'{ROOT}/{backup.name}: the previous unixnu.toml kept')
    text = toml_text(entries_with(backed_prev, prev_has_seed), logo=bool(a.logo_bmp))
    atomic_write(toml_path, text.encode(), 0o644)
    if toml_path.read_text() != text:
        raise SystemExit(f'{ROOT}/unixnu.toml: read-back differs after the write')
    print(f'{ROOT}/unixnu.toml: written (macos{" + macos-prev" if backed_prev else ""}'
          f' + android{", linux" if linux else ""}{", installer" if installer else ""}{", windows" if windows else ""} + fastboot; '
          f'the UniXNU UEFI menu switches between them)')
    return 0


if __name__ == '__main__':
    try:
        raise SystemExit(main())
    except OSError as error:
        raise SystemExit(str(error)) from None