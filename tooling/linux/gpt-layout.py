#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read-only UFS GPT parser & universal 256 GB / 512 GB / 1 TB macOS partition planner.

Eliminates all hardcoded single-unit LBA offsets (such as 71789568) by reading the live
block device or a raw GPT dump, selecting the macOS target partition dynamically
(`macos` first, then `linux_data`, or an explicit `--partition`), verifying zero overlap
with the PersistOverlay Data store window, and strictly refusing to target any Android,
firmware, bootloader, or reserved `windows` partition.

Pure Python stdlib, read-only (never writes to any block device or partition table).

Usage:
  tooling/linux/gpt-layout.py --device /dev/sda [--partition macos] [--root-bytes N] [--seed-pages N]
  tooling/linux/gpt-layout.py --gpt-file lun0-gpt.bin [--lba-bytes 4096] [--json | --shell-env]
  tooling/linux/gpt-layout.py --device /dev/sda --partition macos --auto-data --shell-env
      (--auto-data: plan the persistent Data volume from the actual target-partition
       capacity; --data-gib N: manual GiB override, bounds-checked; both add PIANO_DATA_*
       plan outputs and override --seed-pages)
"""
from __future__ import annotations

import argparse
import json
import os
import re
import struct
import sys
import uuid
import zlib
from pathlib import Path

DEFAULT_LBA_BYTES = 4096
PERSIST_PAGE_BYTES = 4096
# NativeUfs log-reserve at the end of the target partition: 1024 MiB (1 GiB), matching
# tooling/persist/common.py RESERVE_BLOCKS = 1024 * 256 (at 4096-byte LBAs).
RESERVE_BYTES = 1024 << 20
DEFAULT_SEED_PAGES = 3145728  # 12 GiB sparse Data seed (3,145,728 * 4 KiB)

GIB_BYTES = 1 << 30
# --auto-data / --data-gib planning reserves: the root.img footprint (real root.img is
# ~23.5 GiB; 26 GiB is a safe integer default, or the caller's --root-bytes) plus a tail
# reserve covering the 1 GiB NativeUfs log window with 1 GiB of margin. Below MIN_DATA_GIB
# the planner fails closed (a 40 GiB partition is the documented minimum: 26+12+2).
DEFAULT_DATA_ROOT_GIB = 26
DEFAULT_DATA_TAIL_RESERVE_GIB = 2
MIN_DATA_GIB = 12
SEED_PAGES_PER_GIB = 256 * 1024  # 4 KiB pages per GiB (PIANO_DATA_SEED_PAGES = gib * 256 * 1024)

MICROSOFT_BASIC_DATA_GUID = 'EBD0A0A2-B9E5-4433-87C0-68B6B72699C7'
MICROSOFT_RESERVED_GUID = 'E3C9E316-0B5C-4DB8-817D-F92DF00215AE'
WINDOWS_RECOVERY_GUID = 'DE94BBA4-06D1-4D40-A16A-BFD50179D6AC'
EFI_SYSTEM_GUID = 'C12A7328-F81F-11D2-BA4B-00A0C93EC93B'
LINUX_FS_GUID = '0FC63DAF-8483-4772-8E79-3D69D8477DE4'
WINDOWS_TYPE_GUIDS = frozenset({
    MICROSOFT_RESERVED_GUID,
    WINDOWS_RECOVERY_GUID,
})

FORBIDDEN_EXACT = frozenset({
    'userdata', 'super', 'metadata', 'persist', 'misc', 'frp', 'devinfo',
    'rawdump', 'storsec', 'cache', 'recovery', 'fsc', 'fsg', 'modemst1',
    'modemst2', 'ddr', 'cdt', 'ssd', 'keystore', 'limits', 'logfs',
    'windows', 'win', 'win11', 'win10', 'winpe', 'winre', 'msr',
    'esp', 'efi', 'macos_esp', 'sunuefi_esp', 'sunuefi_root', 'linux_rootfs',
})

FORBIDDEN_PREFIXES = (
    'boot_', 'vendor_boot', 'init_boot', 'dtbo', 'vbmeta', 'abl', 'xbl',
    'tz', 'hyp', 'aop', 'devcfg', 'dsp', 'modem', 'bluetooth', 'qupfw',
    'uefisecapp', 'keymaster', 'shrm', 'cpucp', 'featenabler', 'imagefv',
    'multiimgoem', 'qweslicstore', 'vm-bootsys', 'mi_ext', 'cust', 'rescue',
    'win',
)

DEFAULT_CANDIDATES = ('macos', 'linux_data')


def guid_from_mixed_endian(raw: bytes) -> str:
    return str(uuid.UUID(bytes_le=raw)).upper()


def is_protected_partition(name: str, type_guid: str) -> tuple[bool, str]:
    """Return (is_protected, reason). Any Android, firmware, EFI, or Windows partition is forbidden."""
    low = name.strip().lower()
    tguid = type_guid.upper()
    if tguid == EFI_SYSTEM_GUID:
        return True, f'EFI System Partition type GUID ({tguid})'
    if tguid in WINDOWS_TYPE_GUIDS:
        return True, f'Windows system partition type GUID ({tguid})'
    if tguid == MICROSOFT_BASIC_DATA_GUID and (low == 'windows' or low.startswith('win')):
        return True, f'reserved Windows Basic Data partition ({name})'
    if low in FORBIDDEN_EXACT:
        return True, f'protected partition name ({name})'
    for pref in FORBIDDEN_PREFIXES:
        if low.startswith(pref):
            return True, f'protected partition prefix {pref!r} ({name})'
    return False, ''


def detect_lba_bytes(path: Path) -> int:
    """Detect logical block size from sysfs for a Linux block device, else default 4096."""
    name = path.resolve().name
    sysfs = Path(f'/sys/block/{name}/queue/logical_block_size')
    if sysfs.is_file():
        return int(sysfs.read_text().strip())
    return DEFAULT_LBA_BYTES


def parse_gpt_bytes(data: bytes, lba_bytes: int | None = None) -> dict:
    """Parse a primary GPT header + entry array from raw bytes.

    Auto-probes LBA size (4096 first for UFS, then 512) when lba_bytes is None.
    """
    candidates = [lba_bytes] if lba_bytes is not None else [4096, 512]
    chosen_lba = None
    hdr = None
    for cand in candidates:
        if len(data) >= 2 * cand and data[cand:cand + 8] == b'EFI PART':
            chosen_lba = cand
            hdr = data[cand:cand + 92]
            break
    if chosen_lba is None or hdr is None:
        raise ValueError(f'no valid EFI PART signature found at LBA 1 (tried block sizes {candidates})')

    rev, hdr_size, hdr_crc, _reserved = struct.unpack_from('<IIII', hdr, 8)
    if hdr_size < 92 or hdr_size > chosen_lba:
        raise ValueError(f'invalid GPT header size {hdr_size}')
    full_hdr = bytearray(data[chosen_lba:chosen_lba + hdr_size])
    struct.pack_into('<I', full_hdr, 16, 0)
    calc_hdr_crc = zlib.crc32(full_hdr) & 0xFFFFFFFF
    if calc_hdr_crc != hdr_crc:
        raise ValueError(f'GPT header CRC32 mismatch ({calc_hdr_crc:#x} != {hdr_crc:#x})')

    current_lba, backup_lba, first_usable, last_usable = struct.unpack_from('<QQQQ', hdr, 24)
    disk_guid = guid_from_mixed_endian(hdr[56:72])
    entries_lba, num_entries, entry_size, entries_crc = struct.unpack_from('<QIII', hdr, 72)
    if entry_size < 128 or num_entries == 0 or num_entries > 4096:
        raise ValueError(f'invalid GPT entry table (count={num_entries}, size={entry_size})')

    table_off = entries_lba * chosen_lba
    table_len = num_entries * entry_size
    if table_off + table_len > len(data):
        raise ValueError(f'GPT entry array truncated (need {table_off + table_len} bytes, got {len(data)})')
    table = data[table_off:table_off + table_len]
    calc_entries_crc = zlib.crc32(table) & 0xFFFFFFFF
    if calc_entries_crc != entries_crc:
        raise ValueError(f'GPT entry array CRC32 mismatch ({calc_entries_crc:#x} != {entries_crc:#x})')

    partitions = []
    zero_guid = bytes(16)
    for idx in range(num_entries):
        raw = table[idx * entry_size:(idx + 1) * entry_size]
        if raw[0:16] == zero_guid:
            continue
        type_guid = guid_from_mixed_endian(raw[0:16])
        part_guid = guid_from_mixed_endian(raw[16:32])
        first_lba, last_lba, attrs = struct.unpack_from('<QQQ', raw, 32)
        name_raw = raw[56:128]
        # UTF-16LE NUL-terminated partition name
        name_utf16 = name_raw.decode('utf-16-le', errors='replace')
        name = name_utf16.split('\x00', 1)[0]
        blocks = last_lba - first_lba + 1
        protected, reason = is_protected_partition(name, type_guid)
        partitions.append({
            'number': idx + 1,
            'name': name,
            'type_guid': type_guid,
            'part_guid': part_guid,
            'first_lba': first_lba,
            'last_lba': last_lba,
            'blocks': blocks,
            'size_bytes': blocks * chosen_lba,
            'attributes': attrs,
            'protected': protected,
            'protected_reason': reason,
        })

    total_blocks = backup_lba + 1
    return {
        'lba_bytes': chosen_lba,
        'revision': rev,
        'disk_guid': disk_guid,
        'current_lba': current_lba,
        'backup_lba': backup_lba,
        'total_blocks': total_blocks,
        'total_bytes': total_blocks * chosen_lba,
        'first_usable_lba': first_usable,
        'last_usable_lba': last_usable,
        'partitions': partitions,
    }


def read_gpt(path: Path, lba_bytes: int | None = None) -> dict:
    """Read only the leading GPT header + partition array (up to 1 MiB) from a block device or dump file."""
    eff_lba = lba_bytes
    if eff_lba is None and path.is_block_device():
        eff_lba = detect_lba_bytes(path)
    with path.open('rb') as f:
        # 256 KiB comfortably covers LBA 0 + LBA 1 + 128*128B entries at both 512B and 4096B LBA sizes
        raw = f.read(256 << 10)
    return parse_gpt_bytes(raw, lba_bytes=eff_lba)


def persist_store_blocks(seed_pages: int, lba_bytes: int) -> int:
    """Compute PersistOverlay store window size in device LBAs.

    Bit-identical to PersistOverlay.h windowBlocks and tooling/persist/common.py store_blocks():
      pages_4k = 1 + ceil(seed_pages / (8 * 4096)) + seed_pages
    Scaled by (4096 // lba_bytes) when device LBA is 512 bytes.
    """
    if lba_bytes not in (512, 4096):
        raise ValueError(f'unsupported lba_bytes={lba_bytes} (expected 512 or 4096)')
    pages_4k = 1 + (seed_pages + 8 * PERSIST_PAGE_BYTES - 1) // (8 * PERSIST_PAGE_BYTES) + seed_pages
    return pages_4k * (PERSIST_PAGE_BYTES // lba_bytes)


def partition_device_node(device_path: Path | None, part_number: int, part_name: str) -> dict:
    """Return safe partition-scoped write targets (never whole-disk seek arithmetic)."""
    by_label = f'/dev/disk/by-partlabel/{part_name}'
    node = None
    if device_path is not None:
        dev_str = str(device_path)
        if re.search(r'[0-9]$', dev_str):
            node = f'{dev_str}p{part_number}'
        else:
            node = f'{dev_str}{part_number}'
    return {
        'by_partlabel': by_label,
        'partition_node': node,
    }


def _capacity_tier(total_bytes: int) -> str:
    """Classify storage capacity cleanly for user display."""
    total_gb = total_bytes / 1e9
    if total_gb >= 800:
        return '1TB'
    if total_gb >= 400:
        return '512GB'
    if total_gb >= 200:
        return '256GB'
    return f'{total_gb:.0f}GB'


def _part_summary(part: dict) -> dict:
    return {
        'number': part['number'],
        'name': part['name'],
        'type_guid': part['type_guid'],
        'first_lba': part['first_lba'],
        'last_lba': part['last_lba'],
        'size_bytes': part['size_bytes'],
    }


def detect_multiboot_partitions(gpt: dict) -> dict:
    """Read-only summary of ESP, Linux root, Windows, and macOS partition roles."""
    parts = gpt['partitions']
    by_low = {p['name'].strip().lower(): p for p in parts}

    esp = None
    for cand in ('macos_esp', 'sunuefi_esp', 'esp', 'efi'):
        if cand in by_low:
            esp = by_low[cand]
            break
    if esp is None:
        esp = next((p for p in parts if p['type_guid'].upper() == EFI_SYSTEM_GUID), None)

    macos = next((p for p in parts if p['name'].strip().lower() == 'macos'), None)
    if macos is None and 'linux_data' in by_low:
        macos = by_low['linux_data']
    macos_num = macos['number'] if macos else None

    linux_root = None
    for cand in ('sunuefi_root', 'linux_rootfs', 'linux_data'):
        if cand in by_low and by_low[cand]['number'] != macos_num:
            linux_root = by_low[cand]
            break
    if linux_root is None:
        linux_root = next(
            (p for p in parts
             if p['type_guid'].upper() == LINUX_FS_GUID
             and p['number'] != macos_num
             and p['name'].strip().lower() not in ('macos', 'userdata')),
            None,
        )

    windows = next(
        (p for p in parts
         if p['name'].strip().lower() in ('windows', 'win', 'win11', 'win10')
         or (p['type_guid'].upper() == MICROSOFT_BASIC_DATA_GUID
             and p['name'].strip().lower().startswith('win'))),
        None,
    )

    return {
        'esp': _part_summary(esp) if esp else None,
        'linux_root': _part_summary(linux_root) if linux_root else None,
        'windows': _part_summary(windows) if windows else None,
        'macos': _part_summary(macos) if macos else None,
    }


def multiboot_wizard(gpt: dict) -> dict:
    """Read-only adaptive 3/4-OS partition layout recommendation (never modifies disk)."""
    total_bytes = gpt['total_bytes']
    tier = _capacity_tier(total_bytes)
    roles = detect_multiboot_partitions(gpt)

    if tier == '256GB':
        recommended_os_count = 3
        layout = [
            {'role': 'userdata', 'label': 'userdata', 'recommended_gib': 80, 'notes': 'Android'},
            {'role': 'esp', 'label': 'esp', 'recommended_gib': 1, 'notes': 'Shared FAT32 EFI System Partition'},
            {'role': 'linux', 'label': 'linux_rootfs', 'recommended_gib': 32, 'notes': 'Linux rootfs'},
            {'role': 'macos', 'label': 'macos', 'recommended_gib': 96, 'notes': 'macOS root + persistent Data'},
        ]
        notes = [
            '256GB storage is best suited for a 3-OS layout (Android + Linux + macOS).',
            'A 4-OS layout with Windows is tight on 256GB and would require shrinking Android/Linux/macOS below comfortable minimums.',
        ]
    elif tier == '512GB':
        recommended_os_count = 4
        layout = [
            {'role': 'userdata', 'label': 'userdata', 'recommended_gib': 128, 'notes': 'Android'},
            {'role': 'esp', 'label': 'esp', 'recommended_gib': 1, 'notes': 'Shared FAT32 EFI System Partition'},
            {'role': 'linux', 'label': 'linux_rootfs', 'recommended_gib': 64, 'notes': 'Linux rootfs'},
            {'role': 'windows', 'label': 'windows', 'recommended_gib': 100, 'optional': True, 'notes': 'Optional Windows partition'},
            {'role': 'macos', 'label': 'macos', 'recommended_gib': 180, 'notes': 'macOS root + persistent Data'},
        ]
        notes = ['512GB storage comfortably supports 3-OS or 4-OS (Android + Linux + optional Windows + macOS).']
    elif tier == '1TB':
        recommended_os_count = 4
        layout = [
            {'role': 'userdata', 'label': 'userdata', 'recommended_gib': 200, 'notes': 'Android'},
            {'role': 'esp', 'label': 'esp', 'recommended_gib': 1, 'notes': 'Shared FAT32 EFI System Partition'},
            {'role': 'linux', 'label': 'linux_rootfs', 'recommended_gib': 128, 'notes': 'Linux rootfs'},
            {'role': 'windows', 'label': 'windows', 'recommended_gib': 200, 'optional': True, 'notes': 'Optional Windows partition'},
            {'role': 'macos', 'label': 'macos', 'recommended_gib': 400, 'notes': 'macOS root + persistent Data'},
        ]
        notes = ['1TB storage supports a roomy 4-OS layout (Android + Linux + optional Windows + macOS).']
    else:
        recommended_os_count = 2
        layout = [
            {'role': 'userdata', 'label': 'userdata', 'recommended_gib': None, 'notes': 'Keep Android intact'},
            {'role': 'esp', 'label': 'esp', 'recommended_gib': 1, 'notes': 'Shared FAT32 EFI System Partition'},
            {'role': 'macos', 'label': 'macos', 'recommended_gib': 64, 'notes': 'Minimum macOS root + Data'},
        ]
        notes = [f'Detected {tier} capacity; review available space carefully before adding Linux or Windows.']

    return {
        'read_only': True,
        'capacity_tier': tier,
        'total_bytes': total_bytes,
        'lba_bytes': gpt['lba_bytes'],
        'recommended_os_count': recommended_os_count,
        'detected_roles': roles,
        'recommended_layout': layout,
        'notes': notes,
        'warning': 'Read-only suggestion only. Never modify partition tables automatically; back up all data before repartitioning.',
    }


def plan_macos_layout(
    gpt: dict,
    *,
    partition_name: str | None = None,
    root_bytes: int | None = None,
    seed_pages: int = DEFAULT_SEED_PAGES,
    device_path: Path | None = None,
    auto_data: bool = False,
    data_gib: int | None = None,
) -> dict:
    """Select target macOS partition, guard protected partitions, and compute root + data_store_lba plan."""
    lba_bytes = gpt['lba_bytes']
    parts = gpt['partitions']
    by_name = {p['name']: p for p in parts}

    protected = [
        {'number': p['number'], 'name': p['name'], 'first_lba': p['first_lba'],
         'last_lba': p['last_lba'], 'reason': p['protected_reason']}
        for p in parts if p['protected']
    ]

    target = None
    if partition_name:
        target = by_name.get(partition_name)
        if target is None:
            raise SystemExit(
                f'FAIL: partition {partition_name!r} not found in GPT '
                f'(present: {", ".join(p["name"] for p in parts)})'
            )
    else:
        for cand in DEFAULT_CANDIDATES:
            if cand in by_name:
                target = by_name[cand]
                break
        if target is None:
            raise SystemExit(
                f'FAIL: none of the default macOS partitions ({", ".join(DEFAULT_CANDIDATES)}) found in GPT. '
                f'Create a `macos` partition (recommended >= 64 GiB) first, or pass --partition <NAME>.'
            )

    # Hard partition safety gate: refuse any protected Android/firmware/Windows partition
    if target['protected']:
        raise SystemExit(
            f'REFUSED: target partition {target["name"]!r} (#{target["number"]}) is protected: '
            f'{target["protected_reason"]}. Never touch Android or Windows partitions.'
        )

    # Verify target does not overlap any protected partition's LBA range
    for p in parts:
        if p['number'] == target['number']:
            continue
        if not (target['last_lba'] < p['first_lba'] or target['first_lba'] > p['last_lba']):
            raise SystemExit(
                f'REFUSED: target partition {target["name"]!r} overlaps partition #{p["number"]} ({p["name"]!r})'
            )

    if auto_data or data_gib is not None:
        root_eff = root_bytes if root_bytes is not None else DEFAULT_DATA_ROOT_GIB * GIB_BYTES
        tail_bytes = DEFAULT_DATA_TAIL_RESERVE_GIB * GIB_BYTES
        avail_gib = (target['size_bytes'] - root_eff - tail_bytes) // GIB_BYTES
        if data_gib is not None:
            if data_gib < MIN_DATA_GIB:
                raise SystemExit(
                    f'FAIL: --data-gib {data_gib} is below the {MIN_DATA_GIB} GiB minimum '
                    f'for a persistent Data store'
                )
            if data_gib > avail_gib:
                raise SystemExit(
                    f'FAIL: --data-gib {data_gib} exceeds the {avail_gib} GiB available on '
                    f'partition {target["name"]!r} ({target["size_bytes"]} B) after reserving '
                    f'root ({root_eff} B) + tail ({tail_bytes} B)'
                )
            gib = data_gib
        else:
            if avail_gib < MIN_DATA_GIB:
                raise SystemExit(
                    f'FAIL: --auto-data on partition {target["name"]!r} '
                    f'({target["size_bytes"]} B): only {avail_gib} GiB available after reserving '
                    f'root ({root_eff} B) + tail ({tail_bytes} B); a persistent Data store needs '
                    f'>= {MIN_DATA_GIB} GiB'
                )
            gib = avail_gib
            # Exact metadata-aware clamp for very large (>1 TiB) partitions where persist_store_blocks()
            # bitmap/table overhead can exceed the coarse 1 GiB tail margin.
            reserve_blocks_est = RESERVE_BYTES // lba_bytes
            while (
                gib >= MIN_DATA_GIB
                and root_eff + (reserve_blocks_est + persist_store_blocks(gib * SEED_PAGES_PER_GIB, lba_bytes)) * lba_bytes
                > target['size_bytes']
            ):
                gib -= 1
            if gib < MIN_DATA_GIB:
                raise SystemExit(
                    f'FAIL: --auto-data on partition {target["name"]!r} '
                    f'({target["size_bytes"]} B): cannot fit minimum {MIN_DATA_GIB} GiB Data store + metadata + reserve'
                )
        seed_pages = gib * SEED_PAGES_PER_GIB

    reserve_blocks = RESERVE_BYTES // lba_bytes
    store_blocks = persist_store_blocks(seed_pages, lba_bytes)
    data_store_lba = target['last_lba'] + 1 - reserve_blocks - store_blocks
    data_store_last_lba = data_store_lba + store_blocks - 1

    root_blocks = ((root_bytes + lba_bytes - 1) // lba_bytes) if root_bytes is not None else 0
    root_last_lba = (target['first_lba'] + root_blocks - 1) if root_blocks else target['first_lba']

    if root_blocks and root_blocks > target['blocks']:
        raise SystemExit(
            f'FAIL: root.img ({root_bytes} B / {root_blocks} LBAs) exceeds partition '
            f'{target["name"]!r} ({target["size_bytes"]} B / {target["blocks"]} LBAs)'
        )

    persist_fits = data_store_lba > target['first_lba'] and (
        not root_blocks or root_last_lba < data_store_lba
    )

    if root_bytes is not None and not persist_fits:
        min_bytes = (root_blocks + store_blocks + reserve_blocks) * lba_bytes
        raise SystemExit(
            f'FAIL: partition {target["name"]!r} ({target["size_bytes"] / (1 << 30):.2f} GiB) cannot fit '
            f'both root.img ({root_bytes / (1 << 30):.2f} GiB) and a {seed_pages * 4096 / (1 << 30):.1f} GiB '
            f'Data store + 1 GiB reserve without overlap (need >= {min_bytes / (1 << 30):.2f} GiB; '
            f'root_last_lba={root_last_lba}, data_store_lba={data_store_lba})'
        )

    # Classify capacity tier cleanly for user display
    capacity_tier = _capacity_tier(gpt['total_bytes'])

    dev_nodes = partition_device_node(device_path, target['number'], target['name'])
    plan = {
        'capacity_tier': capacity_tier,
        'lba_bytes': lba_bytes,
        'total_blocks': gpt['total_blocks'],
        'total_bytes': gpt['total_bytes'],
        'partition': target['name'],
        'partition_number': target['number'],
        'partition_guid': target['part_guid'],
        'partition_first_lba': target['first_lba'],
        'partition_last_lba': target['last_lba'],
        'partition_blocks': target['blocks'],
        'partition_size_bytes': target['size_bytes'],
        'device_nodes': dev_nodes,
        'root_bytes': root_bytes,
        'root_blocks': root_blocks,
        'root_first_lba': target['first_lba'],
        'root_last_lba': root_last_lba,
        'seed_pages': seed_pages,
        'reserve_blocks': reserve_blocks,
        'store_blocks': store_blocks,
        'data_store_lba': data_store_lba,
        'data_store_last_lba': data_store_last_lba,
        'persist_fits': persist_fits,
        'boot_args_fragment': f'native-ufs-root-part={target["name"]} data-store-lba={data_store_lba}',
        'protected_partitions': protected,
        'multiboot': detect_multiboot_partitions(gpt),
    }
    if auto_data or data_gib is not None:
        plan['PIANO_DATA_GIB'] = gib
        plan['PIANO_DATA_SIZE_MIB'] = gib * 1024
        plan['PIANO_DATA_SEED_PAGES'] = seed_pages
        plan['PIANO_DATA_STORE_LBA'] = plan['data_store_lba']
        plan['PIANO_MACOS_PART_LAST'] = plan['partition_last_lba']
    return plan


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    src = ap.add_mutually_exclusive_group(required=True)
    src.add_argument('--device', type=Path, help='Block device (e.g. /dev/sda) to inspect read-only')
    src.add_argument('--gpt-file', type=Path, help='Raw GPT dump file to inspect read-only')
    ap.add_argument('--lba-bytes', type=int, choices=(512, 4096), default=None,
                    help='Override logical block size (default: auto-detect 4096/512)')
    ap.add_argument('--partition', default=None,
                    help='Explicit GPT partition label (default: auto-select `macos`, else `linux_data`)')
    ap.add_argument('--root-bytes', type=int, default=None,
                    help='Size of root.img in bytes (checks capacity and non-overlap with data_store_lba)')
    ap.add_argument('--seed-pages', type=int, default=DEFAULT_SEED_PAGES,
                    help=f'Data seed logical pages of 4 KiB (default: {DEFAULT_SEED_PAGES} = 12 GiB)')
    ap.add_argument('--auto-data', action='store_true',
                    help='plan the persistent Data volume from the actual target-partition '
                         'capacity (largest safe integer GiB; overrides --seed-pages; fails '
                         'closed below 12 GiB)')
    ap.add_argument('--data-gib', type=int, default=None, metavar='N',
                    help='manual Data-volume size in GiB (override; still bounds-checked '
                         'against the partition capacity)')
    ap.add_argument('--wizard', action='store_true',
                    help='Read-only adaptive 3/4-OS partition layout wizard (never modifies disk)')
    fmt = ap.add_mutually_exclusive_group()
    fmt.add_argument('--json', action='store_true', help='Output JSON (default)')
    fmt.add_argument('--shell-env', action='store_true', help='Output export KEY=VALUE lines for source')
    args = ap.parse_args(argv)

    target_path = args.device or args.gpt_file
    if not target_path.exists():
        raise SystemExit(f'{target_path}: not found')

    gpt = read_gpt(target_path, lba_bytes=args.lba_bytes)
    if args.wizard:
        print(json.dumps(multiboot_wizard(gpt), indent=2))
        return 0
    plan = plan_macos_layout(
        gpt,
        partition_name=args.partition,
        root_bytes=args.root_bytes,
        seed_pages=args.seed_pages,
        device_path=args.device,
        auto_data=args.auto_data,
        data_gib=args.data_gib,
    )

    if args.shell_env:
        print(f'export GPT_CAPACITY_TIER={plan["capacity_tier"]}')
        print(f'export GPT_LBA_BYTES={plan["lba_bytes"]}')
        print(f'export GPT_PARTITION={plan["partition"]}')
        print(f'export GPT_PARTITION_NUMBER={plan["partition_number"]}')
        print(f'export GPT_PARTITION_FIRST_LBA={plan["partition_first_lba"]}')
        print(f'export GPT_PARTITION_LAST_LBA={plan["partition_last_lba"]}')
        print(f'export GPT_PARTITION_BLOCKS={plan["partition_blocks"]}')
        print(f'export GPT_DATA_STORE_LBA={plan["data_store_lba"]}')
        print(f'export GPT_STORE_BLOCKS={plan["store_blocks"]}')
        print(f'export GPT_BY_PARTLABEL={plan["device_nodes"]["by_partlabel"]}')
        if plan['device_nodes']['partition_node']:
            print(f'export GPT_PARTITION_NODE={plan["device_nodes"]["partition_node"]}')
        if 'PIANO_DATA_GIB' in plan:
            print(f'export PIANO_DATA_GIB={plan["PIANO_DATA_GIB"]}')
            print(f'export PIANO_DATA_SIZE_MIB={plan["PIANO_DATA_SIZE_MIB"]}')
            print(f'export PIANO_DATA_SEED_PAGES={plan["PIANO_DATA_SEED_PAGES"]}')
            print(f'export PIANO_DATA_STORE_LBA={plan["PIANO_DATA_STORE_LBA"]}')
            print(f'export PIANO_MACOS_PART_LAST={plan["PIANO_MACOS_PART_LAST"]}')
    else:
        print(json.dumps(plan, indent=2))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
