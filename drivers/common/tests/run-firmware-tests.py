#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests of the run-time firmware loader (drivers/include/PianoFirmware.h, drivers/common/PianoFirmware*.c) and its tools
(tooling/persist/firmware.py), end to end on synthetic files:

  stage    firmware.py stage writes the pins and the embedded symbols (a pinned file and a bare one, which becomes private)
  loader   firmware_host (ASan/UBSan): the pins, an ESP-like FAT32 image made by mtools as build-esp.py formats the ESP, the
           embedded check, the NGPUADD2 addon that firmware.py addon makes from the pins it finds in the test binary itself (as the
           RAM image builder finds them in a kernel collection), damaged containers, zlib through the loader's allocator
  shared   one container with PianoSensors' pack entry (its tools/sensor_addon.py) and the firmware entries, as build-ram-images.py
           makes it with PIANO_SENSOR_PACK: PianoSensors' SensorsAddon.c and the loader both accept it
  pins     pins_in on noise, duplicates, conflicts; check and dump-addon
  adt      the /chosen/memory-map GpuAddon slot added to a synthetic ADT and to out/adt/piano-k27.adt when present, the rest
           unchanged, as DarwinBoot walks it
  c++      pins.h and PianoFirmware.h in C++20 (the kexts' language)
  kernel   PianoFirmwareCore.c and FatVolume.c compile freestanding, AArch64 general registers only

Run by the kexts' build scripts that use the loader, and by hand: python3 drivers/common/tests/run-firmware-tests.py"""
import hashlib
import importlib.util
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
COMMON = HERE.parent
REPO = COMMON.parents[1]
INCLUDE = REPO / 'drivers/include'
FAT = REPO / 'drivers/PianoPower'          # FatVolume.c, the copy the loader's users compile
TOOL = REPO / 'tooling/persist/firmware.py'
CFLAGS = ['-std=c11', '-Wall', '-Wextra', '-Werror', '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']


def module(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


def run(*command, **kw):
    return subprocess.run([str(c) for c in command], check=True, **kw)


def mtools(*command):
    env = dict(os.environ, MTOOLS_SKIP_CHECK='1', TZ='UTC', SOURCE_DATE_EPOCH='1262304000')
    run(*command, env=env, capture_output=True)


def fake_adt(fw, extra=()):
    """A minimal ADT: / -> chosen -> memory-map (RAMDisk, TrustCache, EXTRA), and a sibling after chosen."""
    def prop(name, value):
        return name.encode().ljust(32, b'\0') + struct.pack('<I', len(value)) + value + bytes(-len(value) % 4)

    def node(props, children=()):
        return struct.pack('<II', len(props), len(children)) + b''.join(prop(n, v) for n, v in props) + b''.join(children)
    mmap = node([('name', b'memory-map\0'), ('RAMDisk', bytes(16)), ('TrustCache', bytes(16)), *extra])
    chosen = node([('name', b'chosen\0'), ('bootp', b'x\0')], [mmap, node([('name', b'manifest-properties\0')])])
    return node([('name', b'device-tree\0'), ('compatible', b'piano\0')], [chosen, node([('name', b'cpus\0'), ('n', b'\1\0\0\0')])])


def darwinboot_walk(data):
    """DarwinBoot's AdtNode() acceptance (DarwinBoot.c): names NUL-terminated in 32 bytes, lengths in bounds, 4-byte padding; the
    tree covers the blob exactly. Returns the memory-map's slot names."""
    slots = []

    def walk(at, depth, path):
        nprops, nchildren = struct.unpack_from('<II', data, at)
        at += 8
        name = None
        names = []
        for _ in range(nprops):
            assert b'\0' in data[at:at + 32]
            pname = data[at:at + 32].split(b'\0')[0].decode()
            length, = struct.unpack_from('<I', data, at + 32)
            at += 36
            assert length <= len(data) - at
            if pname == 'name':
                name = data[at:at + length].rstrip(b'\0').decode()
            names.append((pname, length))
            at = (at + length + 3) // 4 * 4
            assert at <= len(data)
        here = path + [name]
        if here[1:] == ['chosen', 'memory-map']:
            slots.extend(n for n, length in names if n != 'name' and length == 16)
        for _ in range(nchildren):
            at = walk(at, depth + 1, here)
        return at
    assert walk(0, 0, []) == len(data)
    return slots


def main():
    for tool in ('mformat', 'mmd', 'mcopy'):
        if not shutil.which(tool):
            print(f'SKIP firmware loader: no {tool} (brew install mtools)')
            return
    fw = module(TOOL, 'piano_firmware')
    dump = module(REPO / 'tooling/adt/adt-dump.py', 'adt_dump')
    rng = random.Random(8750)
    with tempfile.TemporaryDirectory(prefix='piano-fw-') as scratch:
        t = Path(scratch)
        src = t / 'src'
        src.mkdir()
        good = bytes(rng.getrandbits(8) for _ in range(70000))                   # 18 clusters of 4 KiB
        big = (bytes(range(256)) * 600 + bytes(rng.getrandbits(8) for _ in range(150000)))[:300000]
        unit = bytes(rng.getrandbits(8) for _ in range(1000))
        for name, data in (('good.bin', good), ('big.bin', big), ('unit.bin', unit)):
            (src / name).write_bytes(data)
        pinned = [f'{src / n}={len(d)}:{hashlib.sha256(d).hexdigest()}' for n, d in (('good.bin', good), ('big.bin', big))]
        staged = t / 'staged'
        # stage: a wrong pin and placeholder pins are refused, then the real ones
        bad = subprocess.run([sys.executable, TOOL, 'stage', '--kext', 'PianoTest', '--header', t / 'x.h', '--source', t / 'x.c',
                              '--dir', staged, f'{src / "good.bin"}=70000:' + '1' * 64], capture_output=True, text=True)
        assert bad.returncode and 'not the pinned file' in bad.stderr, bad.stderr
        for bad_sha in ('0' * 64, fw.EMPTY_SHA256):
            ph = subprocess.run([sys.executable, TOOL, 'stage', '--kext', 'PianoTest', '--header', t / 'x.h', '--source', t / 'x.c',
                                 '--dir', staged, f'{src / "good.bin"}=70000:{bad_sha}'], capture_output=True, text=True)
            assert ph.returncode and 'placeholder/empty SHA-256 refused' in ph.stderr, ph.stderr
        out = subprocess.run([sys.executable, TOOL, 'stage', '--kext', 'PianoTest', '--header', t / 'pins.h', '--source', t / 'symbols.c',
                              '--embed', '--dir', staged, *pinned, src / 'unit.bin'], check=True, capture_output=True, text=True).stderr
        assert '(private)' in out and hashlib.sha256(unit).hexdigest() not in out, out
        assert (staged / 'PianoTest/good.bin').read_bytes() == good
        header = (t / 'pins.h').read_text()
        assert 'PIANO_FW_PRIVATE' in header and header.count('PIANO_FW_PIN(') == 3
        # a pinned file this host lacks: its pin all the same, size 0 inside, nothing staged; a bare missing file is refused
        absent = subprocess.run([sys.executable, TOOL, 'stage', '--kext', 'PianoTest', '--header', t / 'y.h', '--source', t / 'y.c',
                                 '--embed', '--dir', t / 'staged-y', f'{src / "absent.bin"}=4096:' + 'ab' * 32],
                                check=True, capture_output=True, text=True).stderr
        assert 'NOT STAGED' in absent and '"PianoTest/absent.bin", 4096, 0, 0xab' in (t / 'y.h').read_text(), absent
        assert '.quad 0' in (t / 'y.c').read_text() and '.incbin' not in (t / 'y.c').read_text()
        assert not (t / 'staged-y/PianoTest/absent.bin').exists()
        refused = subprocess.run([sys.executable, TOOL, 'stage', '--kext', 'PianoTest', '--header', t / 'z.h', '--source', t / 'z.c',
                                  '--dir', t / 'staged-z', src / 'absent.bin'], capture_output=True, text=True)
        assert refused.returncode and 'missing' in refused.stderr
        print('PASS stage: 3 files pinned (one private: no hash printed), copied, the embedded symbols written; a wrong pin refused; '
              'a pinned file the host lacks keeps its pin, size 0 inside')

        # the ESP-like volume
        image = t / 'esp.img'
        mtools('mformat', '-C', '-F', '-S', '5', '-M', '4096', '-T', '70000', '-h', '1', '-s', '1', '-c', '1', '-i', image, '::')
        mtools('mmd', '-i', image, '::/EFI', '::/EFI/UniXNU', '::/EFI/UniXNU/firmware', '::/EFI/UniXNU/firmware/PianoTest',
               '::/EFI/UniXNU/firmware/PianoTest/dir')
        (src / 'short.bin').write_bytes(good[:-1])
        flipped = bytearray(good)
        flipped[12345] ^= 0x20
        (src / 'flipped.bin').write_bytes(bytes(flipped))
        for path in [*(staged / 'PianoTest').iterdir(), src / 'short.bin', src / 'flipped.bin']:
            mtools('mcopy', '-i', image, path, f'::/EFI/UniXNU/firmware/PianoTest/{path.name}')

        if sys.platform == 'darwin':
            # the loader, then the addon of the pins in the test binary itself
            exe = t / 'firmware_host'
            run(os.environ.get('CC', 'cc'), *CFLAGS, '-I', INCLUDE, '-I', COMMON, '-I', FAT, '-I', t, HERE / 'firmware_host.c',
                COMMON / 'PianoFirmwareCore.c', COMMON / 'PianoFirmwareZlib.c', FAT / 'FatVolume.c', t / 'symbols.c', '-lz', '-o', exe)
            pins = fw.kc_pins(exe)
            assert [p['path'] for p in pins] == ['PianoTest/big.bin', 'PianoTest/good.bin', 'PianoTest/unit.bin'], pins
            assert [p['private'] for p in pins] == [False, False, True]
            found, problems = fw.staged(pins, staged)
            assert len(found) == 3 and not problems
            addon = t / 'addon.bin'
            run(sys.executable, TOOL, 'addon', exe, addon, '--dir', staged, capture_output=True)
            entries = fw.parse_addon(addon.read_bytes())
            assert [(n, len(d)) for n, _, d in entries] == [('EFI/UniXNU/firmware/PianoTest/big.bin', len(big)),
                                                            ('EFI/UniXNU/firmware/PianoTest/good.bin', len(good)),
                                                            ('EFI/UniXNU/firmware/PianoTest/unit.bin', len(unit))]
            result = subprocess.run([exe, image, addon], capture_output=True, text=True)
            print((result.stdout + result.stderr).strip())
            if result.returncode:
                sys.exit('FAIL: firmware_host')

            # one addon for every user: PianoSensors' pack entry (its own tool's) and the firmware entries in one container, as
            # build-ram-images.py makes it, accepted by PianoSensors' reader and by the loader
            sensors = REPO / 'drivers/PianoSensors'
            if (sensors / 'SensorsAddon.c').is_file() and (sensors / 'tools/sensor_addon.py').is_file():
                tool = module(sensors / 'tools/sensor_addon.py', 'sensor_addon')
                pack = b'SSCPACK1' + bytes(8) + struct.pack('<Q', 4096) + bytes(4096 - 24)
                shared = t / 'shared.addon'
                shared.write_bytes(fw.container(fw.parse_addon(tool.addon_bytes(pack)) + fw.firmware_entries(found)))
                check_exe = t / 'shared_addon_host'
                run(os.environ.get('CC', 'cc'), *CFLAGS, '-I', INCLUDE, '-I', COMMON, '-I', FAT, '-I', sensors, HERE / 'shared_addon_host.c',
                    sensors / 'SensorsAddon.c', COMMON / 'PianoFirmwareCore.c', FAT / 'FatVolume.c', '-o', check_exe)
                result = subprocess.run([check_exe, shared, 'EFI/UniXNU/firmware/PianoTest/good.bin'], capture_output=True, text=True)
                print((result.stdout + result.stderr).strip())
                if result.returncode:
                    sys.exit('FAIL: shared_addon_host')

            # pins: noise, duplicates, multi-version per path, placeholder rejections; check and dump-addon
            raw = exe.read_bytes()
            one = raw[raw.find(fw.MAGIC):raw.find(fw.MAGIC) + fw.PIN.size]
            assert len(fw.pins_in(b'PianoFw1' + bytes(200) + one + one + b'PianoFw1junk')) == 1
            other = bytearray(one)
            other[-1] ^= 1
            multi = fw.pins_in(one + bytes(8) + bytes(other))
            assert len(multi) == 2 and len(fw.pins_by_path(multi)) == 1
            # Placeholder pins (all-zero or SHA256("") or size==0) are rejected
            zero_pin = bytearray(one)
            zero_pin[-32:] = b'\x00' * 32
            empty_hash_pin = bytearray(one)
            empty_hash_pin[-32:] = bytes.fromhex(fw.EMPTY_SHA256)
            zero_size_pin = bytearray(one)
            struct.pack_into('<I', zero_size_pin, 96, 0)
            for bad_pin in (zero_pin, empty_hash_pin, zero_size_pin):
                assert fw.parse_pin(bytes(bad_pin)) is None
                assert fw.pins_in(bytes(bad_pin)) == []
            # Multi-version staging succeeds when disk file matches either version
            v1_pin = fw.parse_pin(one)
            v2_data = b'V2' + good[2:]
            v2_pin = {'path': v1_pin['path'], 'size': len(v2_data), 'flags': 0, 'private': False,
                      'sha256': hashlib.sha256(v2_data).hexdigest()}
            multi_dir = t / 'staged-multi'
            (multi_dir / v1_pin['path']).parent.mkdir(parents=True, exist_ok=True)
            (multi_dir / v1_pin['path']).write_bytes(v2_data)
            m_found, m_problems = fw.staged([v1_pin, v2_pin], multi_dir)
            assert len(m_found) == 1 and not m_problems and m_found[0][0] == v2_pin, (m_found, m_problems)
            (staged / 'PianoTest/good.bin').write_bytes(good[:-2])
            check = subprocess.run([sys.executable, TOOL, 'check', exe, '--dir', staged], capture_output=True, text=True)
            assert check.returncode == 1 and 'PianoTest/good.bin' in check.stdout, check.stdout
            listing = subprocess.run([sys.executable, TOOL, 'dump-addon', addon], check=True, capture_output=True, text=True).stdout
            assert listing.count('EFI/UniXNU/firmware/PianoTest/') == 3
            print('PASS pins: multi-version pins per path, placeholder pin rejection, duplicates merged, check reports mismatches')
        else:
            print('SKIP firmware_host, shared_addon_host and the binary pins: CommonCrypto/CommonDigest.h and the '
                  'Mach-O __TEXT,__const embedded symbols are Darwin-only (stage, ADT and C++ pin checks ran)')

        # the ADT slot
        plain = fake_adt(fw)
        assert not fw.adt_slot(plain) and darwinboot_walk(plain) == ['RAMDisk', 'TrustCache']
        slotted = fw.adt_with_slot(plain)
        assert fw.adt_slot(slotted) and darwinboot_walk(slotted) == ['RAMDisk', 'TrustCache', 'GpuAddon']
        assert fw.adt_with_slot(slotted) == slotted
        lines = lambda blob: (dump.walk(dump.parse(blob)[0], None, True, out := []), sorted(out))[1]   # noqa: E731
        added = set(lines(slotted)) - set(lines(plain))
        assert set(lines(plain)) <= set(lines(slotted)) and len(added) == 1 and 'GpuAddon' in added.pop()
        real = REPO / 'out/adt/piano-k27.adt'
        note = ''
        if real.is_file():
            data = real.read_bytes()
            if not fw.adt_slot(data):
                with_slot = fw.adt_with_slot(data)
                assert darwinboot_walk(with_slot)[-1] == 'GpuAddon' and len(with_slot) == len(data) + 52
                assert set(lines(with_slot)) - set(lines(data)) == {'/chosen/memory-map  GpuAddon = ' + '00' * 16}
                assert set(lines(data)) <= set(lines(with_slot))
                note = f', and to {real.name} ({len(data)} bytes)'
        print(f'PASS adt: the GpuAddon slot added to a synthetic ADT{note}, the rest unchanged, idempotent, as DarwinBoot walks it')

        cpp = t / 'pins.cpp'
        cpp.write_text('#include <cstddef>\n#include "pins.h"\n#include <PianoEspFind.h>\n'
                       'static_assert(sizeof(PianoFirmwarePin) == 136);\n'
                       'static_assert(offsetof(PianoFirmwarePin, size) == 96 && offsetof(PianoFirmwarePin, sha256) == 104);\n'
                       'const PianoFirmwarePin *use() {return &piano_fw_pianotest_good_pin;}\n')
        run(os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror', '-I', INCLUDE, '-I', t, '-c', cpp, '-o', t / 'pins.o')
        print('PASS c++: the pins and PianoEspFind.h compile in C++20 against the staged header')

        # Wave 1 M0 C host tests: pfw_pin_ok / pfw_pins_ok / pfw_check_any / pfw_from_fat_any / pfw_from_addon_any + PianoEspFind.h
        m0_c = t / 'm0_host.c'
        m0_c.write_text(r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
#include <CommonCrypto/CommonDigest.h>
#include "PianoFirmwareCore.h"
#include "PianoEspFind.h"

static void *h_alloc(void *ctx, size_t n) { (void)ctx; return calloc(1, n); }
static void h_free(void *ctx, void *p, size_t n) { (void)ctx; (void)n; free(p); }
static void h_sha(void *ctx, const void *d, size_t n, uint8_t out[32]) { (void)ctx; CC_SHA256(d, (CC_LONG)n, out); }
static int h_inf(void *ctx, uint8_t *to, size_t to_bytes, const uint8_t *from, size_t from_bytes) {
    (void)ctx;
    uLongf dst = (uLongf)to_bytes;
    return uncompress(to, &dst, from, (uLong)from_bytes) == Z_OK && dst == to_bytes ? 0 : -1;
}

static uint8_t g_disk[8][128][4096];
static const char *g_match_name = NULL;
static int mock_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks) {
    if (g_match_name && strcmp(name, g_match_name) == 0) {
        *lun = 2; *first = 42; *blocks = 512;
        return 1;
    }
    return 0;
}
static int mock_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst) {
    if (lun >= 8 || lba + blocks > 128) return 0;
    memcpy(dst, g_disk[lun][lba], blocks * 4096u);
    return 1;
}
static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void put_le64(uint8_t *p, uint64_t v) {
    put_le32(p, (uint32_t)v); put_le32(p + 4, (uint32_t)(v >> 32));
}

int main(void) {
    PianoFwOps ops = {NULL, h_alloc, h_free, h_sha, h_inf};
    const uint8_t v1[] = {1, 2, 3, 4, 5};
    const uint8_t v2[] = {9, 8, 7, 6, 5, 4, 3};
    uint8_t d1[32], d2[32], d_empty[32];
    CC_SHA256(v1, sizeof v1, d1);
    CC_SHA256(v2, sizeof v2, d2);
    CC_SHA256("", 0, d_empty);

    static const char kMagic[8] = PIANO_FW_PIN_MAGIC_INIT;
    PianoFirmwarePin pins[2] = {0};
    memcpy(pins[0].magic, kMagic, 8);
    strcpy(pins[0].path, "PianoTest/multi.bin");
    pins[0].size = sizeof v1;
    memcpy(pins[0].sha256, d1, 32);

    memcpy(pins[1].magic, kMagic, 8);
    strcpy(pins[1].path, "PianoTest/multi.bin");
    pins[1].size = sizeof v2;
    memcpy(pins[1].sha256, d2, 32);

    assert(pfw_pins_ok(pins, 2) == 1);
    uint32_t idx = 99;
    assert(pfw_check_any(pins, 2, v1, sizeof v1, &ops, &idx) == PIANO_FW_OK && idx == 0);
    assert(pfw_check_any(pins, 2, v2, sizeof v2, &ops, &idx) == PIANO_FW_OK && idx == 1);
    assert(pfw_check_any(pins, 2, (const uint8_t *)"bad", 3, &ops, &idx) == PIANO_FW_SIZE);
    const uint8_t bad_hash[5] = {1, 2, 3, 4, 9};
    assert(pfw_check_any(pins, 2, bad_hash, sizeof bad_hash, &ops, &idx) == PIANO_FW_HASH);

    /* Reject mismatched path, zero size, empty sha256, zero sha256, unknown flag */
    PianoFirmwarePin bad_path = pins[1];
    strcpy(bad_path.path, "PianoTest/other.bin");
    PianoFirmwarePin mix[2] = {pins[0], bad_path};
    assert(pfw_pins_ok(mix, 2) == 0);
    PianoFirmwarePin zero_sha = pins[0];
    memset(zero_sha.sha256, 0, 32);
    assert(pfw_pin_ok(&zero_sha) == 0);
    PianoFirmwarePin empty_sha = pins[0];
    memcpy(empty_sha.sha256, d_empty, 32);
    assert(pfw_pin_ok(&empty_sha) == 0);
    PianoFirmwarePin bad_flags = pins[0];
    bad_flags.flags = 2;
    assert(pfw_pin_ok(&bad_flags) == 0);

    /* ESP search priority + GPT fallback across LUN 0..5 */
    uint8_t scratch[4096];
    uint32_t lun = 0; uint64_t first = 0, blocks = 0;
    const char *label = NULL;
    g_match_name = "macos_esp";
    assert(piano_find_esp_partition(mock_part_find, mock_part_read, scratch, &lun, &first, &blocks, &label) == 1);
    assert(strcmp(label, "macos_esp") == 0 && lun == 2 && first == 42);
    g_match_name = "esp";
    assert(piano_find_esp_partition(mock_part_find, mock_part_read, scratch, &lun, &first, &blocks, &label) == 1);
    assert(strcmp(label, "esp") == 0);
    g_match_name = "sunuefi_esp";
    assert(piano_find_esp_partition(mock_part_find, mock_part_read, scratch, &lun, &first, &blocks, &label) == 1);
    assert(strcmp(label, "sunuefi_esp") == 0);

    /* GPT fallback on LUN 3 when no partition label matches */
    g_match_name = NULL;
    memset(g_disk, 0, sizeof g_disk);
    memcpy(g_disk[3][1], "EFI PART", 8);
    put_le64(g_disk[3][1] + 72, 2);
    put_le32(g_disk[3][1] + 80, 4);
    put_le32(g_disk[3][1] + 84, 128);
    static const uint8_t efi_guid[16] = {
        0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
        0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B
    };
    uint8_t *ent = g_disk[3][2] + 128;
    memcpy(ent, efi_guid, 16);
    put_le64(ent + 32, 1000);
    put_le64(ent + 40, 2023);
    assert(piano_find_esp_partition(mock_part_find, mock_part_read, scratch, &lun, &first, &blocks, &label) == 1);
    assert(strcmp(label, PIANO_ESP_GPT_GUID_STR) == 0 && lun == 3 && first == 1000 && blocks == 1024);

    /* No ESP anywhere */
    memset(g_disk, 0, sizeof g_disk);
    assert(piano_find_esp_partition(mock_part_find, mock_part_read, scratch, &lun, &first, &blocks, &label) == 0);
    printf("PASS m0_host: multi-version pins + placeholder rejection + PianoEspFind.h priority/GPT fallback\n");
    return 0;
}
''')
        if sys.platform == 'darwin':
            m0_exe = t / 'm0_host'
            run(os.environ.get('CC', 'cc'), *CFLAGS, '-I', INCLUDE, '-I', COMMON, '-I', FAT, m0_c,
                COMMON / 'PianoFirmwareCore.c', FAT / 'FatVolume.c', '-lz', '-o', m0_exe)
            result = subprocess.run([m0_exe], check=True, capture_output=True, text=True)
            print(result.stdout.strip())
        if sys.platform == 'darwin':
            for source in (COMMON / 'PianoFirmwareCore.c', FAT / 'FatVolume.c'):
                run(os.environ.get('CC', 'cc'), '-std=c11', '-target', 'arm64-apple-macos13', '-ffreestanding', '-fno-builtin',
                    '-mgeneral-regs-only', '-Wall', '-Wextra', '-Werror', '-I', INCLUDE, '-I', COMMON, '-I', FAT, '-c', source,
                    '-o', t / 'k.o')
            print('PASS kernel constraints: PianoFirmwareCore.c and FatVolume.c freestanding, general registers only')
        else:
            print('SKIP kernel-constraint compile: PianoFirmwareCore.c and FatVolume.c freestanding check uses Apple clang '
                  '(-target arm64-apple-macos13 -mgeneral-regs-only)')
    print('PASS firmware loader host tests')


if __name__ == '__main__':
    main()
