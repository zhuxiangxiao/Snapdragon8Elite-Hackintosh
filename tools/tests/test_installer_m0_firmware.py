#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Tests for runtime firmware decoupling and unified ESP firmware staging."""

import hashlib
import importlib.util
import io
import json
import os
import shutil
import subprocess
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]


def load_mod(name, rel_path):
    path = REPO / rel_path
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def find_cxx():
    for cand in ('clang++', 'c++'):
        found = shutil.which(cand)
        if found:
            return found
    return None


class KextDependenciesTests(unittest.TestCase):
    def test_runtime_firmware_kexts_depend_on_native_ufs(self):
        for name in ('PianoTouch.json', 'PianoKeyboard.json', 'PianoA830.json'):
            doc = json.loads((REPO / 'tooling/k27/kext' / name).read_text())
            libs = doc.get('libraries', {})
            self.assertEqual(libs.get('com.unixnu.driver.NativeUfs'), '1.0.0', name)


class TouchRuntimeAndCalibrationTests(unittest.TestCase):
    def test_touch_build_script_removes_prebuilt_gate_and_links_firmware_core(self):
        script = (REPO / 'tooling/k27/build-native-piano-touch.sh').read_text()
        self.assertNotIn('PRESERVE_FW_OBJ', script)
        self.assertNotIn('FW_OBJ_BYTES', script)
        self.assertIn('PianoFirmware.cpp', script)
        self.assertIn('PianoFirmwareCore.c', script)
        self.assertIn('PianoFirmwareZlib.c', script)
        self.assertIn('FatVolume.c', script)
        self.assertIn('--library-prefix _native_ufs_part_', script)

    def test_touch_driver_uses_runtime_pins_and_adt_calibration(self):
        src = (REPO / 'drivers/PianoTouch/PianoTouch.cpp').read_text()
        matrix = (REPO / 'drivers/PianoTouch/TouchMatrix.h').read_text()
        for token in (
            'PianoTouch/novatek_nt36532_piano_fw_boe.bin',
            'PianoTouch/novatek_nt36532_piano_fw_csot.bin',
            'kTouchBoePins',
            'kTouchCsotPins',
            'piano_fw_load_any',
            'piano-touch-calibration',
            'parseTouchAdtCal',
            'TouchPace',
            'matrixReset',
        ):
            self.assertIn(token, src)
        self.assertIn('centroidWindow', matrix)
        self.assertIn('parseTouchAdtCal', matrix)

    def test_touch_adt_calibration_parser_and_host_suite(self):
        cxx = find_cxx()
        if not cxx:
            self.skipTest('no C++ compiler found')
        with tempfile.TemporaryDirectory() as td:
            bin_path = Path(td) / 'touch_host'
            cmd = [
                cxx, '-std=c++20', '-O1', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined',
                '-I', str(REPO / 'drivers/PianoTouch'),
                '-I', str(REPO / 'drivers/PianoDwc3'),
                str(REPO / 'drivers/PianoTouch/tests/touch_host.cpp'),
                '-o', str(bin_path),
            ]
            env = dict(os.environ)
            env.setdefault('ASAN_OPTIONS', 'detect_leaks=0')
            built = subprocess.run(cmd, capture_output=True, text=True, env=env)
            self.assertEqual(built.returncode, 0, built.stderr)
            ran = subprocess.run([str(bin_path)], capture_output=True, text=True, env=env)
            self.assertEqual(ran.returncode, 0, ran.stderr)
            self.assertIn('PASS: PianoTouch host tests', ran.stdout)


class KeyboardRuntimeDegradationTests(unittest.TestCase):
    def test_keyboard_driver_and_build_script_support_runtime_degradation(self):
        src = (REPO / 'drivers/PianoKeyboard/PianoKeyboard.cpp').read_text()
        for token in (
            'PianoKeyboard/MCU_Upgrade.bin',
            'kKeyboardPins',
            'piano_fw_load_any',
            'PIANO_FW_NOT_FOUND',
            'PIANO_FW_NO_ESP',
            'piano-keyboard-degraded',
            'hallOnly()',
        ):
            self.assertIn(token, src)
        script = (REPO / 'tooling/k27/build-native-piano-keyboard.sh').read_text()
        self.assertIn('PianoFirmware.cpp', script)
        self.assertIn('FatVolume.c', script)
        self.assertIn('--library-prefix _native_ufs_part_', script)

    def test_keyboard_host_no_firmware_degradation(self):
        cxx = find_cxx()
        if not cxx:
            self.skipTest('no C++ compiler found')
        with tempfile.TemporaryDirectory() as td:
            bin_path = Path(td) / 'keyboard_host'
            cmd = [
                cxx, '-std=c++20', '-O1', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined',
                '-I', str(REPO / 'drivers/PianoKeyboard'),
                str(REPO / 'drivers/PianoKeyboard/tests/keyboard_host.cpp'),
                '-o', str(bin_path),
            ]
            env = dict(os.environ)
            env.setdefault('ASAN_OPTIONS', 'detect_leaks=0')
            built = subprocess.run(cmd, capture_output=True, text=True, env=env)
            self.assertEqual(built.returncode, 0, built.stderr)
            ran = subprocess.run([str(bin_path), '--no-firmware'], capture_output=True, text=True, env=env)
            self.assertEqual(ran.returncode, 0, ran.stderr)
            self.assertIn('keyboard_host: all passed', ran.stdout)


class AdrenoRuntimeAndPinTests(unittest.TestCase):
    def test_gpu_pins_json_has_versions_and_board_uses_runtime_loader(self):
        doc = json.loads((REPO / 'drivers/PianoA830/board/piano-gpu-firmware.json').read_text())
        files = doc['firmware']['files']
        self.assertEqual(set(files), {
            'gen80000_gmu.bin', 'gen80000_sqe.fw', 'gen80000_aqe.fw', 'gen80000_zap.mbn',
        })
        for name, entry in files.items():
            versions = entry.get('versions', [])
            self.assertGreaterEqual(len(versions), 1, name)
            self.assertEqual(versions[0]['bytes'], entry['bytes'], name)
            self.assertEqual(versions[0]['sha256'], entry['sha256'], name)

        board_src = (REPO / 'drivers/PianoA830/board/PianoA830Board.cpp').read_text()
        for token in (
            'piano_fw_load_any',
            'PIANO_GPU_FW_GMU_PIN_ENTRIES("PianoA830/gen80000_gmu.bin")',
            'PIANO_GPU_FW_SQE_PIN_ENTRIES("PianoA830/gen80000_sqe.fw")',
            'PIANO_GPU_FW_AQE_PIN_ENTRIES("PianoA830/gen80000_aqe.fw")',
            'PIANO_GPU_FW_ZAP_PIN_ENTRIES("PianoA830/gen80000_zap.mbn")',
        ):
            self.assertIn(token, board_src)

        a830_build = (REPO / 'tooling/k27/build-native-piano-a830.sh').read_text()
        self.assertIn('--runtime', a830_build)
        self.assertIn('PianoFirmware.cpp', a830_build)
        self.assertIn('--library-prefix _native_ufs_part_', a830_build)

        start_src = (REPO / 'drivers/PianoA830/adreno830/Adreno830Start.cpp').read_text()
        self.assertIn('zeroHash', start_src)
        self.assertIn('emptyHash', start_src)

    def test_stage_gpu_firmware_runtime_mode_with_and_without_source(self):
        mod = load_mod('stage_piano_gpu_firmware_runtime', 'tooling/k27/stage-piano-gpu-firmware.py')
        template = json.loads((REPO / 'drivers/PianoA830/board/piano-gpu-firmware.json').read_text())['firmware']['files']
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            out_root = root / 'out_a830'
            repo_root = root / 'repo'
            repo_root.mkdir()
            old_out, old_repo = mod.OUT, mod.REPO
            mod.OUT, mod.REPO = out_root, repo_root
            try:
                # 1. Missing --source succeeds in OSS runtime mode: writes header only, no .incbin .c
                old_argv = os.sys.argv
                os.sys.argv = ['stage-piano-gpu-firmware.py', '--runtime', '--source', str(root / 'missing')]
                try:
                    with redirect_stdout(io.StringIO()) as buf:
                        mod.main()
                finally:
                    os.sys.argv = old_argv
                self.assertIn('--runtime: pins header written; 0/4 images staged', buf.getvalue())
                header = (out_root / 'gen/PianoGpuFirmwarePins.h').read_text()
                self.assertIn('PIANO_GPU_FW_GMU_SHA256', header)
                self.assertIn('PIANO_GPU_FW_GMU_PIN_ENTRIES(RELPATH)', header)
                self.assertFalse((out_root / 'gen/PianoA830Firmware.c').exists())

                # 2. Valid multi-version --source stages to out/firmware/PianoA830 without .incbin .c
                src = root / 'fw'
                (src / 'qcom').mkdir(parents=True)
                pins_file = root / 'multi-pins.json'
                files_doc = {}
                payloads = {}
                for name, entry in template.items():
                    v1 = f'{name}-v1'.encode()
                    v2 = f'{name}-v2'.encode()
                    payloads[name] = v2
                    rel = entry['source'] if name != 'gen80000_zap.mbn' else f'qcom/{name}'
                    (src / rel).write_bytes(v2)
                    files_doc[name] = {
                        'source': rel,
                        'bytes': len(v1),
                        'sha256': hashlib.sha256(v1).hexdigest(),
                        'symbol': entry['symbol'],
                        'header': entry['header'],
                        'versions': [
                            {'profile': 'v1', 'bytes': len(v1), 'sha256': hashlib.sha256(v1).hexdigest()},
                            {'profile': 'v2', 'bytes': len(v2), 'sha256': hashlib.sha256(v2).hexdigest()},
                        ],
                    }
                pins_file.write_text(json.dumps({'firmware': {'files': files_doc}}))
                os.sys.argv = [
                    'stage-piano-gpu-firmware.py', '--runtime',
                    '--source', str(src), '--pins-file', str(pins_file), '--profile', 'v2',
                ]
                try:
                    with redirect_stdout(io.StringIO()) as buf:
                        mod.main()
                finally:
                    os.sys.argv = old_argv
                self.assertIn('--runtime: pins header written; 4/4 images staged', buf.getvalue())
                self.assertFalse((out_root / 'gen/PianoA830Firmware.c').exists())
                for name, data in payloads.items():
                    self.assertEqual((repo_root / 'out/firmware/PianoA830' / name).read_bytes(), data)
                    self.assertEqual((out_root / 'firmware' / name).read_bytes(), data)
                multi_hdr = (out_root / 'gen/PianoGpuFirmwarePins.h').read_text()
                self.assertEqual(multi_hdr.count('{ PIANO_FW_PIN_MAGIC_INIT, RELPATH,'), 8)

                # 3. Corrupted image under --source fails closed
                (src / 'qcom/gen80000_gmu.bin').write_bytes(b'corrupt-gmu')
                os.sys.argv = [
                    'stage-piano-gpu-firmware.py', '--runtime',
                    '--source', str(src), '--pins-file', str(pins_file), '--profile', 'v2',
                ]
                try:
                    with self.assertRaises(SystemExit):
                        mod.main()
                finally:
                    os.sys.argv = old_argv
            finally:
                mod.OUT, mod.REPO = old_out, old_repo

    def test_native_adreno_validate_any_multiversion_and_placeholder_rejection(self):
        cxx = find_cxx()
        if not cxx:
            self.skipTest('no C++ compiler found')
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            host_inc = root / 'host-include'
            (host_inc / 'IOKit').mkdir(parents=True)
            (host_inc / 'IOKit/IOTypes.h').write_text(
                '#pragma once\n'
                '#include <stdint.h>\n'
                'typedef int IOReturn;\n'
                'enum {\n'
                '    kIOReturnSuccess = 0,\n'
                '    kIOReturnBadArgument = -536870206,\n'
                '    kIOReturnIOError = -536870186,\n'
                '};\n'
            )
            test_cpp = root / 'test_validate_any.cpp'
            test_cpp.write_text(r'''
#include "NativeAdrenoFirmware.h"
#include "NativeAdrenoSha256.h"
#include <cstdio>
#include <cstring>

static int fail(const char *msg) { std::fprintf(stderr, "FAIL: %s\n", msg); return 1; }

int main() {
    const uint8_t img1[8] = {1,2,3,4,5,6,7,8};
    const uint8_t img2[10] = {9,8,7,6,5,4,3,2,1,0};
    NativeAdrenoFirmwareRules entries[3] = {};
    entries[0].bytes = sizeof(img1); // zero hash placeholder must be rejected
    entries[1].bytes = sizeof(img1);
    NativeAdrenoSha256::hash(img1, sizeof(img1), entries[1].sha256);
    entries[2].bytes = sizeof(img2);
    NativeAdrenoSha256::hash(img2, sizeof(img2), entries[2].sha256);

    NativeAdrenoFirmwareView view{};
    size_t matched = 99;
    if (NativeAdrenoFirmware::validateAny(img2, sizeof(img2), entries, 3, &view, &matched) != kIOReturnSuccess ||
        matched != 2 || view.bytes != img2 || view.length != sizeof(img2)) {
        return fail("valid second version should match index 2");
    }
    uint8_t bad[10];
    std::memcpy(bad, img2, sizeof(img2));
    bad[0] ^= 0xff;
    if (NativeAdrenoFirmware::validateAny(bad, sizeof(bad), entries, 3, &view, &matched) != kIOReturnIOError ||
        view.bytes != nullptr) {
        return fail("corrupt image should fail with kIOReturnIOError");
    }
    if (NativeAdrenoFirmware::validateAny(img1, sizeof(img1), entries, 1, &view, &matched) != kIOReturnBadArgument) {
        return fail("all-zero placeholder rule must be rejected");
    }
    std::puts("PASS: NativeAdrenoFirmware::validateAny");
    return 0;
}
''')
            bin_path = root / 'test_validate_any'
            cmd = [
                cxx, '-std=c++20', '-O1', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined',
                '-DADRENO830_HOST_TEST',
                '-I', str(host_inc),
                '-I', str(REPO / 'drivers/PianoA830/adreno830'),
                str(test_cpp),
                str(REPO / 'drivers/PianoA830/adreno830/NativeAdrenoFirmware.cpp'),
                str(REPO / 'drivers/PianoA830/adreno830/NativeAdrenoSha256.cpp'),
                '-o', str(bin_path),
            ]
            env = dict(os.environ)
            env.setdefault('ASAN_OPTIONS', 'detect_leaks=0')
            built = subprocess.run(cmd, capture_output=True, text=True, env=env)
            self.assertEqual(built.returncode, 0, built.stderr)
            ran = subprocess.run([str(bin_path)], capture_output=True, text=True, env=env)
            self.assertEqual(ran.returncode, 0, ran.stderr)
            self.assertIn('PASS: NativeAdrenoFirmware::validateAny', ran.stdout)

    def test_piano_a830_board_compiles_with_runtime_pins_header(self):
        cxx = find_cxx()
        if not cxx:
            self.skipTest('no C++ compiler found')
        mod = load_mod('stage_piano_gpu_firmware_compile', 'tooling/k27/stage-piano-gpu-firmware.py')
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            out_root = root / 'out_a830'
            repo_root = root / 'repo'
            repo_root.mkdir()
            old_out, old_repo = mod.OUT, mod.REPO
            mod.OUT, mod.REPO = out_root, repo_root
            old_argv = os.sys.argv
            os.sys.argv = ['stage-piano-gpu-firmware.py', '--runtime', '--source', str(root / 'missing')]
            try:
                with redirect_stdout(io.StringIO()):
                    mod.main()
            finally:
                os.sys.argv = old_argv
                mod.OUT, mod.REPO = old_out, old_repo

            stub = root / 'stub'
            for sub in ('IOKit', 'pexpert', 'mach'):
                (stub / sub).mkdir(parents=True)
            (stub / 'IOKit/IOTypes.h').write_text(
                '#pragma once\n'
                '#include <stdint.h>\n'
                'typedef int IOReturn;\n'
                'typedef uintptr_t IOVirtualAddress;\n'
                'enum { kIOReturnSuccess = 0, kIOReturnBusy = -1 };\n'
            )
            (stub / 'IOKit/IOLib.h').write_text('#pragma once\n#include <stdio.h>\n#include <stddef.h>\n')
            (stub / 'IOKit/IOMemoryDescriptor.h').write_text(
                '#pragma once\n'
                '#include <IOKit/IOTypes.h>\n'
                'enum { kIOMapAnywhere = 0, kIOMapInhibitCache = 0 };\n'
                'class IOMemoryMap { public: IOVirtualAddress getVirtualAddress(); void release(); };\n'
            )
            (stub / 'IOKit/IODeviceMemory.h').write_text(
                '#pragma once\n'
                '#include <IOKit/IOMemoryDescriptor.h>\n'
                'class IODeviceMemory { public:\n'
                '  static IODeviceMemory *withRange(uint64_t, uint64_t);\n'
                '  IOMemoryMap *map(unsigned);\n'
                '  void release();\n'
                '};\n'
            )
            (stub / 'pexpert/pexpert.h').write_text(
                '#pragma once\nbool PE_parse_boot_argn(const char *, void *, int);\n'
            )
            (stub / 'mach/vm_param.h').write_text('#pragma once\n#include <stdint.h>\nextern uint64_t max_mem;\n')

            obj = root / 'PianoA830Board.o'
            cmd = [
                cxx, '-std=c++20', '-O1', '-Wall', '-Wextra', '-Werror',
                '-c', str(REPO / 'drivers/PianoA830/board/PianoA830Board.cpp'),
                '-I', str(stub),
                '-I', str(out_root / 'gen'),
                '-I', str(REPO / 'drivers/include'),
                '-I', str(REPO / 'drivers/PianoA830/adreno830'),
                '-I', str(REPO / 'drivers/PianoA830/adreno830/platform/sm8750'),
                '-I', str(REPO / 'drivers/PianoA830/board'),
                '-o', str(obj),
            ]
            built = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr)
            self.assertTrue(obj.is_file())


class EspUnifiedFirmwareStagingTests(unittest.TestCase):
    def test_deploy_esp_multiboot_stages_all_firmware_under_efi_unixnu_firmware(self):
        script = REPO / 'tooling/linux/deploy-esp-multiboot.py'
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            esp = base / 'esp'
            (esp / 'EFI/BOOT').mkdir(parents=True)
            (esp / 'EFI/BOOT/BOOTAA64.EFI').write_bytes(b'uefi')
            kc = base / 'kernel.macho'
            adt = base / 'kernel.macho.adt'
            trust = base / 'kernel.macho.trustcache'
            seed = base / 'scratch-data.img'
            for p, d in ((kc, b'kc'), (adt, b'adt'), (trust, b'trust'), (seed, b'seed')):
                p.write_bytes(d)

            fw = base / 'fw'
            files = {
                'PianoAudio/fs19xx.fsm': b'amp-fw',
                'PianoVideo/vpu35_4v.mbn': b'vpu-fw',
                'PianoTouch/novatek_nt36532_piano_fw_boe.bin': b'touch-boe-fw',
                'PianoKeyboard/MCU_Upgrade.bin': b'kbd-fw',
                'PianoA830/gen80000_gmu.bin': b'gpu-gmu-fw',
                'PianoA830/gen80000_sqe.fw': b'gpu-sqe-fw',
                'PianoA830/gen80000_aqe.fw': b'gpu-aqe-fw',
                'PianoA830/gen80000_zap.mbn': b'gpu-zap-fw',
            }
            for rel, data in files.items():
                p = fw / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(data)

            common_args = [
                'python3', str(script),
                '--kc', str(kc), '--adt', str(adt), '--trust', str(trust), '--seed', str(seed),
                '--firmware-dir', str(fw), '--data-store-lba', '65536',
            ]
            dry = subprocess.run([*common_args, '--dry-run'], capture_output=True, text=True)
            self.assertEqual(dry.returncode, 0, dry.stderr)
            self.assertIn('EFI/UniXNU/firmware/', dry.stdout)

            run = subprocess.run([*common_args, '--esp-mount', str(esp)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)
            for rel, data in files.items():
                dst = esp / 'EFI/UniXNU/firmware' / rel
                self.assertTrue(dst.is_file(), rel)
                self.assertEqual(dst.read_bytes(), data, rel)
            self.assertFalse((esp / 'EFI/UniXNU/Payloads/PianoAudio').exists())
            self.assertFalse((esp / 'EFI/UniXNU/Payloads/PianoVideo').exists())


if __name__ == '__main__':
    unittest.main()
