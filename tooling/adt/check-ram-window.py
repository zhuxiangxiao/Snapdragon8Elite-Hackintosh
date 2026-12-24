#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline check of XNU's RAM window for an image's inputs: what the patched DarwinBoot (firmware/patches/darwinboot/) will place, against
the ADT's DRAM range, the FD's bound and the k27 kernel's limits. No device is touched.

    check-ram-window.py --adt ADT --kc KC [--fd FD]

DarwinBoot takes the first free run that holds the request at the kernel collection's offset in its 2 MiB block. It supports
9/13/21 GiB windows on the 24 GiB board and keeps the 13 GiB ADT as the default. Exit 1 when the window cannot be what the ADT says.
"""
import argparse
import importlib.util
import struct
import sys
from pathlib import Path

DEVICE = Path(__file__).resolve().parents[2]
RUN = (0x8c0000000, 0xe00000000)           # 9/13/21 GiB tiers on the 24 GiB board
RUN_ADOPTED = (0x880000000, 0xe00000000)          # the 22 GiB adopted window on the 24 GiB board
ADOPTED_WINDOW_MAX = 0x580000000                  # DARWIN_WINDOW_MAX after darwinboot 0005
REGION0_BASE, REGION0_END = 0x80000000, 0x100000000
# Region1's three hard-coded holes (not 2 MiB aligned; the adopted window is
# allocated around them and XNU excludes them).
REGION1_HOLES = ((0x8af6fd000, 0x8b0000000), (0x8b5500000, 0x8b5700000),
                 (0x8b7500000, 0x8c0000000))
# Region0's static black list (mirrors MemoryAdoption.h's DarwinPianoRegion0Blacklist):
# the boot artifacts and firmware carves never adopted.
REGION0_BLACKLIST = (
    (0x80000000, 0x89e00000), (0x9b000000, 0x9ee00000), (0xa3400000, 0xa7000000),
    (0xb8000000, 0xbd980000), (0xd4e00000, 0xd4f00000), (0xd7f00000, 0xd8000000),
    (0xd8000000, 0xe3800000), (0xf3800000, 0x100000000),
)
BLOCK = 0x200000
WINDOW_TIERS = (0x240000000, 0x340000000, 0x540000000)
DARWIN_WINDOW_MAX, OLD_MAX = WINDOW_TIERS[-1], 0x200000000
BOOTSTRAP_PAGES = 48                        # k27 0051: BOOTSTRAP_TABLE_SIZE, 2 + 2 x (1 GiB regions) used
VALID_ADT_TIERS = tuple(value - BLOCK for value in WINDOW_TIERS)


def valid_window(request, bound=DARWIN_WINDOW_MAX):
    """True when an ADT request fits the FD bound and the supported aligned size range."""
    return (request % BLOCK == 0 and 0x10000000 <= request <= bound and
            request <= bound)



def validate_region0_outside_runs(runs, reserved_envelope=()):
    """True when every (base, size) candidate run is 4 KiB aligned, inside
    [REGION0_BASE, REGION0_END), and overlaps neither the static black list nor the
    optional live DT /reserved-memory envelope (0 bytes)."""
    for base, size in runs:
        if size == 0:
            continue
        if base % 0x1000 or size % 0x1000:
            return False
        if base < REGION0_BASE or base + size > REGION0_END:
            return False
        end = base + size
        for lo, hi in REGION0_BLACKLIST:
            if lo < end and base < hi:
                return False
        for lo, hi in reserved_envelope:
            if lo < end and base < hi:
                return False
    return True


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def chosen(adt_path):
    adt = load('adt_dump', DEVICE / 'tooling/adt/adt-dump.py')
    _, children = adt.parse_tree(Path(adt_path).read_bytes())
    keys = ('dram-base', 'dram-size', 'darwinboot-memory-size')
    for props, _ in children:
        named = dict(props)
        if named.get('name', b'').rstrip(b'\0') == b'chosen':
            values = {k: named[k] for k in keys if k in named}
            if not all(k in values for k in keys[:2]) or any(len(v) != 8 for v in values.values()):
                raise ValueError(f'{adt_path}: missing or invalid /chosen DRAM window properties')
            out = {k: struct.unpack('<Q', v)[0] for k, v in values.items()}
            excluded = named.get('darwinboot-memory-excluded')
            if excluded is not None:
                if len(excluded) != 256:
                    raise ValueError(f'{adt_path}: /chosen darwinboot-memory-excluded is not 256 bytes')
                out['adopted'] = True
            return out
    raise ValueError(f'{adt_path}: no /chosen')


def kc_span(kc_path):
    segments = []
    with Path(kc_path).open('rb') as stream:
        header = stream.read(32)
        if len(header) != 32:
            raise ValueError(f'{kc_path}: truncated Mach-O header')
        magic, count, commands_size = struct.unpack('<I12xII8x', header)
        if magic != 0xfeedfacf:
            raise ValueError(f'{kc_path}: expected a 64-bit Mach-O')
        offset, end = 32, 32 + commands_size
        if end > stream.seek(0, 2) or count > commands_size // 8:
            raise ValueError(f'{kc_path}: truncated Mach-O load commands')
        for _ in range(count):
            stream.seek(offset)
            command = stream.read(8)
            if len(command) != 8 or end - offset < 8:
                raise ValueError(f'{kc_path}: truncated Mach-O load command header')
            cmd, size = struct.unpack('<II', command)
            if size < 8 or size % 8 or size > end - offset:
                raise ValueError(f'{kc_path}: invalid Mach-O load command size')
            if cmd == 0x19:
                segment = stream.read(64) if size >= 72 else b''
                if len(segment) != 64:
                    raise ValueError(f'{kc_path}: short LC_SEGMENT_64')
                vmaddr, vmsize = struct.unpack_from('<QQ', segment, 16)
                if vmaddr + vmsize >= 1 << 64:
                    raise ValueError(f'{kc_path}: LC_SEGMENT_64 address overflow')
                if vmsize:
                    segments.append((vmaddr, vmaddr + vmsize))
            offset += size
    if offset != end:
        raise ValueError(f'{kc_path}: Mach-O load commands do not fill the declared size')
    if not segments:
        raise ValueError(f'{kc_path}: no nonempty LC_SEGMENT_64')
    return min(s for s, _ in segments), max(e for _, e in segments)


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--adt', type=Path, required=True)
    p.add_argument('--kc', type=Path, required=True)
    p.add_argument('--fd', type=Path)
    a = p.parse_args()
    try:
        c = chosen(a.adt)
        base, end = kc_span(a.kc)
    except (OSError, ValueError) as error:
        sys.exit(str(error))
    request = c.get('darwinboot-memory-size', 0x10000000)
    dram = (c['dram-base'], c['dram-base'] + c['dram-size'])
    adopted = c.get('adopted', False)
    run = RUN_ADOPTED if adopted else RUN
    window_max = ADOPTED_WINDOW_MAX if adopted else DARWIN_WINDOW_MAX
    start = (run[0] + BLOCK - 1) // BLOCK * BLOCK + (base & (BLOCK - 1))
    avail = run[1] - start
    if avail >= request:
        window = request
    elif request > OLD_MAX and avail // BLOCK * BLOCK >= OLD_MAX:
        window = avail // BLOCK * BLOCK
    else:
        window = 0
    bound = OLD_MAX
    if a.fd:
        bound = load('persist_common', DEVICE / 'tooling/persist/common.py').fd_ram_window(a.fd)
    regions = (start + window - 1) // (1 << 30) - start // (1 << 30) + 1 if window else 0
    problems = []
    if not valid_window(request, window_max):
        problems.append(f'request {request:#x} is outside DarwinBoot\'s bound or not in 2 MiB steps')
    if request > bound:
        problems.append(f'request {request:#x} is past the FD\'s DarwinBoot bound {bound:#x}: that DarwinBoot refuses the ADT')
    if not window:
        problems.append('no window: DarwinBoot would draw NO WINDOW')
    if window and not (dram[0] <= start and start + window <= dram[1]):
        problems.append(f'window {start:#x}..{start + window:#x} is outside the ADT\'s DRAM {dram[0]:#x}..{dram[1]:#x}')
    if window and end - base > window - BLOCK:
        problems.append('the kernel collection alone does not fit the window')
    if 2 + 2 * regions > BOOTSTRAP_PAGES:
        problems.append(f'{2 + 2 * regions} bootstrap table pages needed, the kernel has {BOOTSTRAP_PAGES}')
    print(f'ADT: request {request:#x} ({request >> 20} MiB), DRAM {dram[0]:#x}..{dram[1]:#x}; FD bound {bound:#x}; '
          f'KC {base:#x} (block offset {base & (BLOCK - 1):#x}), {(end - base) >> 20} MiB')
    print(f'window with the run whole: {start:#x}..{start + window:#x} ({window >> 20} MiB), {2 + 2 * regions} of {BOOTSTRAP_PAGES} '
          f'bootstrap table pages; the console line to expect: NativeRamBlock: RAM window {start:#x}..{start + window:#x} '
          f'({window >> 20} MiB)')
    for problem in problems:
        print('PROBLEM: ' + problem)
    sys.exit(1 if problems else 0)


if __name__ == '__main__':
    main()
