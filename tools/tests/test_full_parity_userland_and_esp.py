"""Full-parity userland staging + Pure UniXNU ESP multiboot: offline, zero compilers, synthetic Mach-Os only."""
from __future__ import annotations

import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
import zlib
from contextlib import redirect_stdout
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
INSTALL_SH = ROOT / 'tooling/userland/install.sh'
BUILD_RUNTIME = ROOT / 'tooling/native/piano-bluetooth/build-runtime.py'
DEPLOY_ESP = ROOT / 'tooling/linux/deploy-esp-multiboot.py'
DI_PLIST = ROOT / 'tooling/native/piano-bluetooth/com.unixnu.piano-dynamic-island.plist'
GPT_LAYOUT = ROOT / 'tooling/linux/gpt-layout.py'
STAGE_PY = ROOT / 'tooling/userland/stage.py'
BUILD_AND_INSTALL_DOC = ROOT / 'docs/zh-CN/build-and-install.md'
CAMERA_BUILDER = ROOT / 'tooling/camera/extension/build-linux-camera.py'
PATCH_SYSEXTD = ROOT / 'tooling/camera/extension/patch_sysextd_macos27.py'
CAMERA_SYSEXTD_PLIST = ROOT / 'tooling/camera/extension/com.unixnu.piano-camera-sysextd.plist'
BUILD_ALL_LINUX = ROOT / 'tooling/linux/build-all-linux.sh'
STAGE_FULL_PARITY = ROOT / 'tooling/linux/stage-full-parity-linux.sh'
BUILD_NATIVE_IMAGE = ROOT / 'tooling/k27/build-native-image.sh'
GITIGNORE = ROOT / '.gitignore'


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


stage = load_module('stage_full_parity_under_test', ROOT / 'tooling/userland/stage.py')
build_runtime = load_module('piano_bt_build_runtime_under_test', BUILD_RUNTIME)
deploy = load_module('deploy_esp_under_test', DEPLOY_ESP)
trust_helpers = load_module('trust_helpers_under_test', ROOT / 'tooling/k27/trust_helpers.py')
gpt_layout = load_module('gpt_layout_under_test', GPT_LAYOUT)
camera_builder = load_module('camera_builder_under_test', CAMERA_BUILDER)
patch_sysextd_mod = load_module('patch_sysextd_under_test', PATCH_SYSEXTD)


def git_head():
    return subprocess.run(['git', '-C', str(ROOT), 'rev-parse', 'HEAD'],
                          capture_output=True, text=True, check=True).stdout.strip()


def build_signed_macho(seed_byte):
    """A minimal thin 64-bit Mach-O with a valid SHA-256 CodeDirectory (the repo's synthetic-Mach-O discipline)."""
    cd_body = bytearray(48)
    struct.pack_into('>II', cd_body, 0, 0xFADE0C02, len(cd_body))
    cd_body[37] = 2  # CS_HASHTYPE_SHA256
    cd_body[40:48] = bytes([seed_byte]) * 8
    cd = bytes(cd_body)
    expected = hashlib.sha256(cd).digest()[:20]
    superblob = struct.pack('>III', 0xFADE0CC0, 20 + len(cd), 1) + struct.pack('>II', 0, 20)
    sig = superblob + cd
    header = struct.pack('<8I', 0xFEEDFACF, 0x0100000C, 0x80000002, 2, 1, 16, 0, 0)
    lc = struct.pack('<4I', 0x1D, 16, 64, len(sig))
    return header + lc + bytes(64 - len(header) - len(lc)) + sig, expected


def build_fat(slices, magic=0xCAFEBABE):
    """A fat Mach-O of (cpusubtype, bytes) slices; 32-bit entries unless magic is the 64-bit one."""
    fat64 = magic == 0xCAFEBABF
    width, pack = (32, '>IIQQII') if fat64 else (20, '>IIIII')
    out = bytearray(struct.pack('>II', magic, len(slices)))
    offset = 8 + width * len(slices)
    entries, blobs = bytearray(), bytearray()
    for cpusubtype, data in slices:
        if fat64:
            entries += struct.pack(pack, 0x0100000C, cpusubtype, offset, len(data), 14, 0)
        else:
            entries += struct.pack(pack, 0x0100000C, cpusubtype, offset, len(data), 14)
        blobs += data
        offset += len(data)
    return bytes(out + entries + blobs)


def menu_bar_agent():
    """The fat MenuBarAgent the Dynamic Island runtime stages: arm64e + arm64e.x1, each slice signed."""
    slice_e, cd_e = build_signed_macho(0x11)
    slice_x, cd_x = build_signed_macho(0x22)
    return build_fat([(0x80000002, slice_e), (0x8000000C, slice_x)]), [cd_e.hex(), cd_x.hex()]


class ExtractArm64eSliceTests(unittest.TestCase):
    def test_thin_copied_verbatim(self):
        with tempfile.TemporaryDirectory() as tmp:
            src, dst = Path(tmp) / 'thin', Path(tmp) / 'out'
            data, _ = build_signed_macho(1)
            src.write_bytes(data)
            build_runtime.extract_arm64e_slice(src, dst)
            self.assertEqual(dst.read_bytes(), data)

    def test_fat_picks_the_arm64e_slice(self):
        with tempfile.TemporaryDirectory() as tmp:
            src, dst = Path(tmp) / 'fat', Path(tmp) / 'out'
            fat = build_fat([(0x80000001, b'arm64-all'), (0x80000002, b'arm64e-slice'),
                             (0x8000000C, b'arm64e-x1-slice')])
            src.write_bytes(fat)
            build_runtime.extract_arm64e_slice(src, dst)
            self.assertEqual(dst.read_bytes(), b'arm64e-slice')

    def test_fat64_header(self):
        with tempfile.TemporaryDirectory() as tmp:
            src, dst = Path(tmp) / 'fat64', Path(tmp) / 'out'
            src.write_bytes(build_fat([(0x80000002, b'e')], magic=0xCAFEBABF))
            build_runtime.extract_arm64e_slice(src, dst)
            self.assertEqual(dst.read_bytes(), b'e')

    def test_fat_without_arm64e_refused(self):
        with tempfile.TemporaryDirectory() as tmp:
            src, dst = Path(tmp) / 'fat', Path(tmp) / 'out'
            src.write_bytes(build_fat([(0x01000007, b'x86_64')]))
            with self.assertRaises(ValueError) as caught:
                build_runtime.extract_arm64e_slice(src, dst)
            self.assertIn('no arm64e slice', str(caught.exception))

    def test_not_a_macho_refused(self):
        with tempfile.TemporaryDirectory() as tmp:
            src, dst = Path(tmp) / 'junk', Path(tmp) / 'out'
            src.write_bytes(b'not a macho at all!!')
            with self.assertRaises(ValueError) as caught:
                build_runtime.extract_arm64e_slice(src, dst)
            self.assertIn('not a Mach-O', str(caught.exception))


class MachoCdhashesTests(unittest.TestCase):
    def test_thin_signed(self):
        data, want = build_signed_macho(7)
        self.assertEqual(stage.macho_cdhashes(data, 'thin'), [want.hex()])

    def test_fat_returns_both_slice_cdhashes(self):
        fat, wanted = menu_bar_agent()
        self.assertEqual(stage.macho_cdhashes(fat, 'MenuBarAgent'), wanted)

    def test_fat_with_unsigned_slice_refused(self):
        thin, _ = build_signed_macho(3)
        fat = build_fat([(0x80000002, thin), (0x8000000C, b'unsigned')])
        with self.assertRaises(SystemExit) as caught:
            stage.macho_cdhashes(fat, 'MenuBarAgent')
        self.assertIn('not a thin Mach-O', str(caught.exception))

    def test_unsigned_thin_refused(self):
        header = struct.pack('<8I', 0xFEEDFACF, 0x0100000C, 2, 2, 0, 0, 0, 0)
        with self.assertRaises(SystemExit) as caught:
            stage.macho_cdhashes(header, 'unsigned')
        self.assertIn('not signed', str(caught.exception))


def dynamic_island_root(tmp, head):
    """A complete PIANO_DI_RUNTIME tree: the fat agent + its hash file + the mount helper + the job + its report."""
    root = tmp / 'di-runtime'
    (root / 'MacOS').mkdir(parents=True)
    (root / 'helpers').mkdir()
    (root / 'launchd').mkdir()
    fat, cdhashes = menu_bar_agent()
    agent = root / 'MacOS/MenuBarAgent'
    agent.write_bytes(fat)
    agent.chmod(0o755)
    hash_file = root / 'MenuBarAgent.sha256'
    hash_file.write_text(hashlib.sha256(fat).hexdigest())
    hash_file.chmod(0o400)
    mount, _ = build_signed_macho(5)
    (root / 'helpers/piano-di-mount').write_bytes(mount)
    (root / 'helpers/piano-di-mount').chmod(0o755)
    job = root / 'launchd/com.unixnu.piano-dynamic-island.plist'
    job.write_bytes(DI_PLIST.read_bytes())
    job.chmod(0o644)
    names = {'MacOS/MenuBarAgent': agent, 'MenuBarAgent.sha256': hash_file,
             'helpers/piano-di-mount': root / 'helpers/piano-di-mount',
             'launchd/com.unixnu.piano-dynamic-island.plist': job}
    report = {'format': 1, 'build': '26C5035r', 'source_commit': head, 'pins_sha256': '0' * 64,
              'files': {name: {'sha256': hashlib.sha256(path.read_bytes()).hexdigest(),
                               'bytes': path.stat().st_size} for name, path in names.items()},
              'inputs': {}}
    (root / 'report.json').write_text(json.dumps(report))
    return root, cdhashes


def camera_linux_root(tmp, head):
    """A complete PIANO_CAMERA_LINUX_RUNTIME tree: both camera app bundles (synthetic signed executables),
    the re-pinned sysextd overlay + its manifest, the mount helper, the start hook, the job and its report."""
    root = tmp / 'camera-runtime'
    ext = 'com.unixnu.PianoCamera.Extension'
    execs = {'Contents/MacOS/PianoCamera', 'Contents/MacOS/PianoCameraCapture',
             f'Contents/Library/SystemExtensions/{ext}.systemextension/Contents/MacOS/{ext}'}
    bundles = {
        'PianoCamera.app': ['Contents/Info.plist', 'Contents/PkgInfo',
                            'Contents/Resources/AppIcon.icns', 'Contents/MacOS/PianoCamera',
                            'Contents/_CodeSignature/CodeResources',
                            f'Contents/Library/SystemExtensions/{ext}.systemextension/Contents/Info.plist',
                            f'Contents/Library/SystemExtensions/{ext}.systemextension/Contents/MacOS/{ext}',
                            f'Contents/Library/SystemExtensions/{ext}.systemextension/Contents/_CodeSignature/CodeResources'],
        'PianoCameraCapture.app': ['Contents/Info.plist', 'Contents/MacOS/PianoCameraCapture',
                                   'Contents/_CodeSignature/CodeResources'],
    }
    names = {}
    seed = 11
    for bundle, rels in bundles.items():
        for rel in rels:
            path = root / bundle / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            if rel in execs:
                seed += 1
                path.write_bytes(build_signed_macho(seed)[0])
                path.chmod(0o755)
            else:
                path.write_bytes(b'<synthetic/>')
                path.chmod(0o644)
            names[(root / bundle / rel).relative_to(root).as_posix()] = path
    sysextd = root / 'camera-sysextd/Helpers/sysextd'
    sysextd.parent.mkdir(parents=True)
    sysextd.write_bytes(build_signed_macho(77)[0])
    sysextd.chmod(0o755)
    names['camera-sysextd/Helpers/sysextd'] = sysextd
    manifest = root / 'camera-sysextd/sysextd.sha256'
    manifest.write_text(hashlib.sha256(sysextd.read_bytes()).hexdigest() + '  Helpers/sysextd\n')
    manifest.chmod(0o400)
    names['camera-sysextd/sysextd.sha256'] = manifest
    mount = root / 'libexec/piano-camera-sysextd-mount'
    mount.parent.mkdir(parents=True)
    mount.write_bytes(build_signed_macho(88)[0])
    mount.chmod(0o755)
    names['libexec/piano-camera-sysextd-mount'] = mount
    start = root / 'libexec/piano-camera-sysextd-start'
    start.write_bytes(b'#!/bin/bash\nexit 0\n')
    start.chmod(0o755)
    names['libexec/piano-camera-sysextd-start'] = start
    job = root / 'plists/com.unixnu.piano-camera-sysextd.plist'
    job.parent.mkdir(parents=True)
    job.write_bytes(CAMERA_SYSEXTD_PLIST.read_bytes())
    job.chmod(0o644)
    names['plists/com.unixnu.piano-camera-sysextd.plist'] = job
    files = {}
    for name, path in names.items():
        cd = trust_helpers.cdhash(path)
        files[name] = {'sha256': hashlib.sha256(path.read_bytes()).hexdigest(),
                       'cdhash': cd.hex() if cd else None}
    report = {'format': 1, 'build': '26C5035r', 'source_commit': head,
              'sysextd_input_sha256': '0' * 64, 'files': files}
    (root / 'report.json').write_text(json.dumps(report))
    return root


class DynamicIslandRuntimeTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='di-runtime-test-')
        self.addCleanup(self.tmp.cleanup)
        self.base = Path(self.tmp.name)
        self.head = git_head()

    def add(self, root):
        with mock.patch.dict(os.environ, {'PIANO_DI_RUNTIME': str(root)}):
            plan = {'units': []}
            return stage.add_dynamic_island_runtime(plan), plan

    def test_unit_and_destinations(self):
        root, _ = dynamic_island_root(self.base, self.head)
        _, plan = self.add(root)
        unit = next(u for u in plan['units'] if u['name'] == 'piano-dynamic-island')
        self.assertTrue(unit['on'] and unit['default_on'] and unit['pinned'])
        got = {f['dest']: (f['mode'], f['trust'], f['kind']) for f in unit['files']}
        self.assertEqual(got, {
            '/private/var/piano/dynamic-island/MacOS/MenuBarAgent': ('0755', True, 'file'),
            '/private/var/piano/dynamic-island/MenuBarAgent.sha256': ('0400', False, 'file'),
            '/usr/local/libexec/piano-di-mount': ('0755', True, 'file'),
            '/Library/LaunchDaemons/com.unixnu.piano-dynamic-island.plist': ('0644', False, 'daemon'),
        })
        self.assertEqual(stage.dest_kind('/private/var/piano/dynamic-island/MacOS/MenuBarAgent'), 'file')

    def test_inactive_when_env_unset(self):
        root, _ = dynamic_island_root(self.base, self.head)
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop('PIANO_DI_RUNTIME', None)
            plan = {'units': []}
            stage.add_dynamic_island_runtime(plan)
        self.assertEqual(plan['units'], [])

    def test_git_checkout_refused(self):
        with mock.patch.dict(os.environ, {'PIANO_DI_RUNTIME': str(ROOT)}):
            with self.assertRaises(SystemExit) as caught:
                stage.add_dynamic_island_runtime({'units': []})
        self.assertIn('outside every Git checkout', str(caught.exception))

    def test_provenance_refused(self):
        root, _ = dynamic_island_root(self.base, 'f' * 40)
        with self.assertRaises(SystemExit) as caught:
            self.add(root)
        self.assertIn('provenance differs', str(caught.exception))

    def test_changed_file_refused(self):
        root, _ = dynamic_island_root(self.base, self.head)
        hash_file = root / 'MenuBarAgent.sha256'
        hash_file.chmod(0o644)
        hash_file.write_bytes(b'0' * 64)
        with self.assertRaises(SystemExit) as caught:
            self.add(root)
        self.assertIn('file missing or changed', str(caught.exception))

    def test_symlink_refused(self):
        root, _ = dynamic_island_root(self.base, self.head)
        target = root / 'MacOS/MenuBarAgent'
        target.unlink()
        target.symlink_to('/etc/hosts')
        with self.assertRaises(SystemExit) as caught:
            self.add(root)
        self.assertIn('file missing or changed', str(caught.exception))

    def test_build_all_trusts_both_fat_slices(self):
        root, wanted = dynamic_island_root(self.base, self.head)
        _, plan = self.add(root)
        built = stage.build_all(plan, self.base / 'build')
        agent = next(f for f, _ in built if f['dest'].endswith('/MenuBarAgent'))
        self.assertEqual(sorted(agent['cdhashes']), sorted(wanted))
        self.assertIn(agent['cdhash'], wanted)
        mount = next(f for f, _ in built if f['dest'] == '/usr/local/libexec/piano-di-mount')
        self.assertIsNotNone(mount['cdhash'])
        hash_file = next(f for f, _ in built if f['dest'].endswith('MenuBarAgent.sha256'))
        self.assertIsNone(hash_file['cdhash'])
        job = next(f for f, _ in built if f['kind'] == 'daemon')
        self.assertEqual(job['label'], 'com.unixnu.piano-dynamic-island')


def piano_status_app(tmp):
    """A built PianoStatus.app: the five files the manifest's piano-status agent job runs."""
    app = tmp / 'PianoStatus.app'
    (app / 'Contents/MacOS').mkdir(parents=True)
    (app / 'Contents/Resources/en.lproj').mkdir(parents=True)
    (app / 'Contents/Resources/zh-Hans.lproj').mkdir(parents=True)
    exe, _ = build_signed_macho(9)
    (app / 'Contents/MacOS/PianoStatus').write_bytes(exe)
    (app / 'Contents/Info.plist').write_bytes(b'<?xml version="1.0"?><plist version="1.0"><dict/></plist>')
    (app / 'Contents/Resources/AppIcon.icns').write_bytes(b'icon')
    (app / 'Contents/Resources/en.lproj/Localizable.strings').write_bytes(b'"en" = "en";')
    (app / 'Contents/Resources/zh-Hans.lproj/Localizable.strings').write_bytes(b'"zh" = "zh";')
    return app


class PianoStatusAppTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='piano-status-test-')
        self.addCleanup(self.tmp.cleanup)
        self.base = Path(self.tmp.name)

    def add(self, supplied=None):
        env = {} if supplied is None else {'PIANO_STATUS_APP': str(supplied)}
        with mock.patch.dict(os.environ, env, clear=False):
            if supplied is None:
                os.environ.pop('PIANO_STATUS_APP', None)
            plan = {'units': []}
            stage.add_piano_status_app(plan, supplied)
        return plan

    def test_unit_and_destinations(self):
        app = piano_status_app(self.base)
        plan = self.add(app)
        unit = next(u for u in plan['units'] if u['name'] == 'piano-status-app')
        self.assertTrue(unit['on'] and unit['default_on'])
        self.assertNotIn('pinned', unit)
        rows = {f['dest']: (f['mode'], f['trust']) for f in unit['files']}
        self.assertEqual(rows, {
            '/Applications/PianoStatus.app/Contents/Info.plist': ('0644', False),
            '/Applications/PianoStatus.app/Contents/MacOS/PianoStatus': ('0755', True),
            '/Applications/PianoStatus.app/Contents/Resources/AppIcon.icns': ('0644', False),
            '/Applications/PianoStatus.app/Contents/Resources/en.lproj/Localizable.strings': ('0644', False),
            '/Applications/PianoStatus.app/Contents/Resources/zh-Hans.lproj/Localizable.strings': ('0644', False),
        })
        staged = [f['staged'] for f in unit['files']]
        self.assertEqual(len(staged), len(set(staged)))
        for dest in rows:
            self.assertTrue(stage.PIANO_STATUS_BUNDLE_FILE.fullmatch(dest), dest)
            self.assertEqual(stage.dest_kind(dest), 'file')

    def test_inactive_when_unset(self):
        plan = self.add(None)
        self.assertEqual(plan['units'], [])

    def test_unplans_manifest_piano_status_unit(self):
        app = piano_status_app(self.base)
        plan = {'units': [{'name': 'piano-status', 'planned': True, 'files': []}]}
        stage.add_piano_status_app(plan, app)
        self.assertFalse(plan['units'][0]['planned'])
        self.assertEqual(plan['units'][1]['name'], 'piano-status-app')

    def test_flag_beats_a_broken_env(self):
        app = piano_status_app(self.base)
        with mock.patch.dict(os.environ, {'PIANO_STATUS_APP': '/nonexistent/PianoStatus.app'}):
            plan = {'units': []}
            stage.add_piano_status_app(plan, app)
        self.assertEqual([u['name'] for u in plan['units']], ['piano-status-app'])

    def test_missing_file_refused(self):
        app = piano_status_app(self.base)
        (app / 'Contents/Info.plist').unlink()
        with self.assertRaises(SystemExit) as caught:
            self.add(app)
        self.assertIn('layout', str(caught.exception))

    def test_symlink_refused(self):
        app = piano_status_app(self.base)
        icon = app / 'Contents/Resources/AppIcon.icns'
        icon.unlink()
        icon.symlink_to('/etc/hosts')
        with self.assertRaises(SystemExit) as caught:
            self.add(app)
        self.assertIn('layout', str(caught.exception))

    def test_wrong_name_refused(self):
        app = piano_status_app(self.base)
        other = self.base / 'PianoStatusCopy.app'
        app.rename(other)
        with self.assertRaises(SystemExit) as caught:
            self.add(other)
        self.assertIn('named PianoStatus.app', str(caught.exception))

    def test_unsigned_or_fat_executable_refused(self):
        app = piano_status_app(self.base)
        exe = app / 'Contents/MacOS/PianoStatus'
        exe.write_bytes(struct.pack('<8I', 0xFEEDFACF, 0x0100000C, 2, 2, 0, 0, 0, 0))
        with self.assertRaises(SystemExit) as caught:
            self.add(app)
        self.assertIn('not signed', str(caught.exception))
        exe.write_bytes(build_fat([(0x80000002, b'e')]))
        with self.assertRaises(SystemExit) as caught:
            self.add(app)
        self.assertIn('not a thin arm64 Mach-O', str(caught.exception))


PROFILE = '''format = 1
name = "test"
args = ["kt_fixed_zones=120", "native-ufs-root-part=old", "data-persist=2", "smp=1"]
'''


def run_deploy(args, cwd=None):
    return subprocess.run([sys.executable, str(DEPLOY_ESP), *map(str, args)],
                          capture_output=True, text=True, timeout=120, cwd=cwd)


class DeployEspTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='esp-deploy-test-')
        self.addCleanup(self.tmp.cleanup)
        self.base = Path(self.tmp.name)
        self.profile = self.base / 'profile.toml'
        self.profile.write_text(PROFILE)
        self.payloads = {}
        for role in ('kc', 'adt', 'trust', 'seed'):
            path = self.base / f'{role}.bin'
            path.write_bytes(f'{role}-payload'.encode())
            self.payloads[role] = path

    def base_args(self):
        return ['--profile', self.profile,
                '--kc', self.payloads['kc'], '--adt', self.payloads['adt'],
                '--trust', self.payloads['trust'], '--seed', self.payloads['seed']]

    def test_dry_run_prints_the_plan(self):
        r = run_deploy([*self.base_args(), '--root-part', 'linux_data', '--data-store-lba', '999', '--dry-run'])
        self.assertEqual(r.returncode, 0, r.stderr)
        for token in ('native-ufs-root-part=linux_data', 'data-persist=2 data-store-lba=999',
                      'id = "macos"', 'id = "android"', 'title = "HyperOS"', 'action = "android"',
                      'id = "fastboot"', 'title = "Reboot to Bootloader"', 'action = "fastboot"',
                      'timeout = 5', 'default = "macos"', 'connect_all = true',
                      'title = "Xiaomi Pad 8 Pro"', 'layout = "landscape"', 'boot_splash = true',
                      'splash_hold_ms = 0', 'autoload = false'):
            self.assertIn(token, r.stdout)
        self.assertNotIn('native-ufs-root-part=old', r.stdout)
        for banned in ('piano-multiboot', 'SKI-NIGHT'):
            self.assertNotIn(banned, r.stdout)

    def esp_fixture(self):
        esp = self.base / 'esp'
        (esp / 'EFI/UniXNU/Linux-yz').mkdir(parents=True)
        (esp / 'EFI/Microsoft/BOOT').mkdir(parents=True)
        (esp / 'loader').mkdir(parents=True)
        sentinels = {'EFI/Microsoft/BOOT/BCD': b'microsoft-bcd', 'loader/entries': b'loader-entries'}
        for rel, data in sentinels.items():
            (esp / rel).write_bytes(data)
        (esp / 'EFI/UniXNU/Linux-yz/vmlinuz').write_bytes(b'linux-kernel')
        (esp / 'EFI/UniXNU/Linux-yz/vmlinuz.dtb').write_bytes(b'linux-dtb')
        (esp / 'EFI/UniXNU/unixnu.toml').write_text('old toml\n')
        return esp, sentinels

    def firmware_dir(self):
        fw = self.base / 'firmware'
        (fw / 'PianoAudio').mkdir(parents=True)
        (fw / 'PianoVideo').mkdir(parents=True)
        (fw / 'PianoAudio/fs19xx.fsm').write_bytes(b'amp-firmware')
        (fw / 'PianoVideo/video.bin').write_bytes(b'video-firmware')
        return fw

    def test_deploy_to_a_temp_esp(self):
        esp, sentinels = self.esp_fixture()
        fw = self.firmware_dir()
        logo = self.base / 'logo.bmp'
        logo.write_bytes(b'BM-fixture')
        r = run_deploy([*self.base_args(), '--esp-mount', esp, '--firmware-dir', fw,
                        '--logo-bmp', logo, '--data-store-lba', '123456'])
        self.assertEqual(r.returncode, 0, r.stderr)
        for rel, data in sentinels.items():
            self.assertEqual((esp / rel).read_bytes(), data, f'{rel} was touched')
        for role, name in (('kc', 'kernel.macho'), ('adt', 'kernel.macho.adt'),
                           ('trust', 'kernel.macho.trustcache'), ('seed', 'scratch-data.img')):
            dest = esp / 'EFI/UniXNU' / name
            self.assertTrue(dest.is_file(), name)
            self.assertEqual(dest.read_bytes(), self.payloads[role].read_bytes())
        self.assertEqual((esp / 'EFI/UniXNU/Payloads/PianoAudio/fs19xx.fsm').read_bytes(), b'amp-firmware')
        self.assertEqual((esp / 'EFI/UniXNU/Payloads/PianoVideo/video.bin').read_bytes(), b'video-firmware')
        self.assertEqual((esp / 'EFI/UniXNU/logo.bmp').read_bytes(), b'BM-fixture')
        toml = (esp / 'EFI/UniXNU/unixnu.toml').read_text()
        for token in ('id = "macos"', 'id = "android"', 'id = "linux"', 'id = "fastboot"',
                      'path = "Linux-yz/vmlinuz"', 'dtb = "Linux-yz/vmlinuz.dtb"', 'root = "linux_data"',
                      'logo_bmp = "logo.bmp"', 'data-persist=2 data-store-lba=123456',
                      'native-ufs-root-part=macos'):
            self.assertIn(token, toml)
        self.assertNotIn('piano-multiboot', toml)
        backups = sorted((esp / 'EFI/UniXNU').glob('unixnu.toml.bak-*'))
        self.assertEqual(len(backups), 1)
        self.assertEqual(backups[0].read_bytes(), b'old toml\n')

    def test_keep_prev_rolls_back_the_previous_payload(self):
        esp, _ = self.esp_fixture()
        first = run_deploy([*self.base_args(), '--esp-mount', esp])
        self.assertEqual(first.returncode, 0, first.stderr)
        kernel = (esp / 'EFI/UniXNU/kernel.macho').read_bytes()
        second = run_deploy([*self.base_args(), '--esp-mount', esp, '--keep-prev'])
        self.assertEqual(second.returncode, 0, second.stderr)
        prev = esp / 'EFI/UniXNU/Payloads/previous/kernel.macho'
        self.assertTrue(prev.is_file())
        self.assertEqual(prev.read_bytes(), kernel)
        toml = (esp / 'EFI/UniXNU/unixnu.toml').read_text()
        self.assertIn('id = "macos-prev"', toml)
        self.assertIn('path = "Payloads/previous/kernel.macho"', toml)
        third = run_deploy([*self.base_args(), '--esp-mount', esp])
        self.assertEqual(third.returncode, 0, third.stderr)
        third_toml = (esp / 'EFI/UniXNU/unixnu.toml').read_text()
        self.assertNotIn('macos-prev', third_toml)
        for token in ('id = "macos"', 'id = "android"', 'id = "fastboot"'):
            self.assertIn(token, third_toml)

    def test_esp_mount_required_without_dry_run(self):
        r = run_deploy(self.base_args())
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('--esp-mount is required', r.stdout + r.stderr)

    def test_ram_dir_needs_its_build_record(self):
        empty = self.base / 'ram'
        empty.mkdir()
        r = run_deploy([*self.base_args(), '--ram-dir', empty, '--dry-run'])
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('build-A-bundled.json', r.stdout + r.stderr)

    def test_script_source_carries_no_deprecated_naming(self):
        source = DEPLOY_ESP.read_text()
        for banned in ('piano-multiboot', 'SKI-NIGHT'):
            self.assertNotIn(banned, source)


STUBS = {
    'uname': "#!/bin/sh\nprintf '%s\\n' \"${STUB_UNAME:-Darwin}\"\n",
    'launchctl': '#!/bin/sh\nexit 0\n',
    'logger': '#!/bin/sh\nexit 0\n',
    'chown': '#!/bin/sh\nprintf \'%s\\n\' "$*" >> "$CHOWN_LOG"\n',
    'chflags': '#!/bin/sh\nprintf \'%s\\n\' "$*" >> "$CHFLAGS_LOG"\n',
    'killall': '#!/bin/sh\nprintf \'%s\\n\' "$*" >> "$KILLALL_LOG"\n',
    'stat': '#!/bin/sh\n'
            '[ "$1" = -f ] || exit 1\nshift\nfmt=$1; shift\n'
            'case "$fmt" in\n'
            "  '%Su:%Sg 0%Lp') printf '%s 0%s\\n' \"${STUB_OWNER:-root:wheel}\" \"${STUB_MODE:-755}\" ;;\n"
            "  '%Su:%Sg') printf '%s\\n' \"${STUB_OWNER:-root:wheel}\" ;;\n"
            "  '%Sf') printf '%s\\n' \"${STUB_FLAGS-restricted}\" ;;\n"
            "  '%u') printf '0\\n' ;;\n"
            '  *) exit 1 ;;\nesac\n',
    'install': '#!/bin/sh\n'
               'do_dir=0; mode=755; src=; dst=\n'
               'while [ $# -gt 0 ]; do\n'
               '  case "$1" in\n'
               '    -d) do_dir=1; shift ;;\n'
               '    -m) mode=$2; shift 2 ;;\n'
               '    -S) shift ;;\n'
               '    -o|-g) shift 2 ;;\n'
               '    -*) shift ;;\n'
               '    *) if [ -z "$src" ]; then src=$1; else dst=$1; fi; shift ;;\n'
               '  esac\n'
               'done\n'
               'if [ "$do_dir" = 1 ]; then mkdir -p "$src" && chmod "$mode" "$src"; exit $?; fi\n'
               '[ -n "$dst" ] || exit 2\n'
               'cp "$src" "$dst" && chmod "$mode" "$dst"\n',
}


class InstallShGpuRestrictTests(unittest.TestCase):
    """install.sh's GPU-bundle restricted flag + /Applications directory hygiene on a mocked Darwin host."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='install-restrict-test-')
        self.addCleanup(self.tmp.cleanup)
        self.base = Path(self.tmp.name)
        self.stage = self.base / 'stage'
        self.root = self.base / 'root'
        self.bin = self.base / 'bin'
        for d in (self.stage, self.root, self.bin):
            d.mkdir(parents=True)
        for name, text in STUBS.items():
            path = self.bin / name
            path.write_text(text)
            path.chmod(0o755)
        self.chown_log = self.base / 'chown.log'
        self.chflags_log = self.base / 'chflags.log'
        self.killall_log = self.base / 'killall.log'

    def manifest(self, rows):
        """rows: [(unit, mode, dest, staged_bytes)] -> a manifest.tsv + its staged files; returns the rows' shas."""
        header = '# unit\tkind\ton\tmode\towner\tgroup\tsha256\tstaged\tdest\tlabel\n'
        lines = [header]
        shas = {}
        for unit, mode, dest, data in rows:
            staged = f'files/{unit}/{Path(dest).name}'
            (self.stage / staged).parent.mkdir(parents=True, exist_ok=True)
            (self.stage / staged).write_bytes(data)
            digest = hashlib.sha256(data).hexdigest()
            shas[dest] = digest
            lines.append(f'{unit}\tfile\t1\t{mode}\troot\twheel\t{digest}\t{staged}\t{dest}\t-\n')
        (self.stage / 'manifest.tsv').write_text(''.join(lines))
        return shas

    def run_install(self, mode='--boot', nochown='0', stub_env=None):
        env = {**os.environ, 'PATH': f'{self.bin}:{os.environ["PATH"]}',
               'PIANO_USERLAND_ROOT': str(self.root), 'PIANO_USERLAND_NOCHOWN': nochown,
               'PIANO_USERLAND_STAGE': str(self.stage),
               'CHOWN_LOG': str(self.chown_log), 'CHFLAGS_LOG': str(self.chflags_log),
               'KILLALL_LOG': str(self.killall_log)}
        env.update(stub_env or {})
        r = subprocess.run(['/bin/sh', str(INSTALL_SH), mode], env=env, capture_output=True, text=True, timeout=120)
        return r.returncode, r.stdout + r.stderr

    def gpu_rows(self):
        return [('gpu', '0755', '/Library/GPUBundles/T.bundle/Contents/MacOS/T', b'#!/bin/sh\necho T\n')]

    def test_boot_ensures_owner_and_restricted_flag(self):
        self.manifest(self.gpu_rows())
        code, out = self.run_install('--boot', stub_env={'STUB_FLAGS': ''})
        self.assertEqual(code, 0, out)
        self.assertIn('/Library/GPUBundles/T.bundle: ensured root:wheel + restricted flag', out)
        chflags = self.chflags_log.read_text()
        self.assertIn('-R restricted', chflags)
        self.assertIn('T.bundle', chflags)
        chown = self.chown_log.read_text()
        self.assertIn('-R root:wheel', chown)
        # the parent /Library/GPUBundles itself is re-stamped in place (plain chown/chflags, no -R)
        # so the bundles' SF_RESTRICTED is enforced from the directory down (XNU 0078)
        self.assertRegex(chflags, r'(?m)^restricted .*/Library/GPUBundles$')
        self.assertRegex(chown, r'(?m)^root:wheel .*/Library/GPUBundles$')
        self.assertIn('GPUBundles restricted newly applied; kicked WindowServer SecurityAgent loginwindow once for login Metal V2', out)
        kick = self.killall_log.read_text()
        self.assertIn('-9 WindowServer', kick)
        self.assertIn('SecurityAgent', kick)
        self.assertIn('loginwindow', kick)

    def test_boot_with_the_flag_present_never_kicks(self):
        # The flag (and the parent's root:wheel + restricted stamp) are already set (a later
        # boot): no chown/chflags, no kick.
        self.manifest(self.gpu_rows())
        code, out = self.run_install('--boot')
        self.assertEqual(code, 0, out)
        self.assertNotIn('ensured root:wheel', out)
        self.assertNotIn('kicked WindowServer', out)
        self.assertFalse(self.killall_log.exists())

    def test_nochown_boot_never_kicks(self):
        self.manifest(self.gpu_rows())
        code, out = self.run_install('--boot', nochown='1', stub_env={'STUB_FLAGS': ''})
        self.assertEqual(code, 0, out)
        self.assertNotIn('ensured root:wheel', out)
        self.assertNotIn('kicked WindowServer', out)
        self.assertFalse(self.killall_log.exists())

    def test_check_mode_never_kicks(self):
        self.manifest(self.gpu_rows())
        dest = self.root / 'Library/GPUBundles/T.bundle/Contents/MacOS/T'
        dest.parent.mkdir(parents=True)
        dest.write_bytes(b'#!/bin/sh\necho T\n')
        code, out = self.run_install('--check', stub_env={'STUB_FLAGS': ''})
        self.assertEqual(code, 1)
        self.assertIn('missing restricted', out)
        self.assertNotIn('kicked WindowServer', out)

    def test_check_passes_with_the_flag_present(self):
        shas = self.manifest(self.gpu_rows())
        dest = self.root / 'Library/GPUBundles/T.bundle/Contents/MacOS/T'
        dest.parent.mkdir(parents=True)
        dest.write_bytes(b'#!/bin/sh\necho T\n')
        code, out = self.run_install('--check')
        self.assertEqual(code, 0, out)
        self.assertNotIn('missing restricted', out)

    def test_check_reports_a_missing_flag(self):
        self.manifest(self.gpu_rows())
        dest = self.root / 'Library/GPUBundles/T.bundle/Contents/MacOS/T'
        dest.parent.mkdir(parents=True)
        dest.write_bytes(b'#!/bin/sh\necho T\n')
        code, out = self.run_install('--check', stub_env={'STUB_FLAGS': ''})
        self.assertEqual(code, 1)
        self.assertIn('/Library/GPUBundles/T.bundle: missing restricted flag (SF_RESTRICTED required by XNU 0078)', out)

    def test_nochown_skips_cleanly(self):
        self.manifest(self.gpu_rows())
        code, out = self.run_install('--boot', nochown='1')
        self.assertEqual(code, 0, out)
        self.assertNotIn('ensured root:wheel', out)
        self.assertNotIn('missing restricted', out)
        code, out = self.run_install('--check', nochown='1',
                                     stub_env={'STUB_FLAGS': ''})
        self.assertEqual(code, 0, out)
        self.assertNotIn('missing restricted', out)

    def test_app_bundle_directories_get_the_same_hygiene_and_stop_at_the_app(self):
        rows = [('apps', '0755', '/Applications/PianoStatus.app/Contents/MacOS/PianoStatus', b'#!/bin/sh\necho app\n')]
        self.manifest(rows)
        code, out = self.run_install('--boot', stub_env={'STUB_MODE': '700'})
        self.assertEqual(code, 0, out)
        self.assertIn('/Applications/PianoStatus.app: directory', out)
        self.assertNotIn('/Applications: directory', out)
        chowned = self.chown_log.read_text() if self.chown_log.exists() else ''
        self.assertIn('PianoStatus.app', chowned)
        self.assertNotIn(' /Applications\n', chowned)


if __name__ == '__main__':
    unittest.main()


LINUX_FS_GUID = '0FC63DAF-8483-4772-8E79-3D69D8477DE4'


def build_gpt(parts: list[tuple[int, str, int, int, str]], total_blocks: int, lba_bytes: int = 4096) -> bytes:
    """A synthetic primary GPT (header + 128-entry table, CRC-verified by the parser under test)."""
    entries = bytearray(128 * 128)
    for num, name, first, last, type_guid in parts:
        e = bytearray(128)
        e[0:16] = uuid.UUID(type_guid).bytes_le
        e[16:32] = uuid.uuid4().bytes_le
        struct.pack_into('<QQQ', e, 32, first, last, 0)
        enc = name.encode('utf-16-le')
        e[56:56 + len(enc)] = enc
        entries[128 * (num - 1):128 * num] = e
    hdr = bytearray(92)
    hdr[0:8] = b'EFI PART'
    struct.pack_into('<IIII', hdr, 8, 0x00010000, 92, 0, 0)
    struct.pack_into('<QQQQ', hdr, 24, 1, total_blocks - 1, 6, total_blocks - 6)
    hdr[56:72] = uuid.uuid4().bytes_le
    struct.pack_into('<QIII', hdr, 72, 2, 128, 128, zlib.crc32(entries) & 0xFFFFFFFF)
    struct.pack_into('<I', hdr, 16, zlib.crc32(hdr) & 0xFFFFFFFF)
    buf = bytearray(max(6 * lba_bytes, 2 * lba_bytes + len(entries)))
    buf[lba_bytes:lba_bytes + 92] = hdr
    buf[2 * lba_bytes:2 * lba_bytes + len(entries)] = entries
    return bytes(buf)


def macos_gpt(gib: int, lba_bytes: int = 4096):
    """A GPT whose only partition is `macos` of exactly `gib` GiB; returns (blob, first_lba, last_lba)."""
    blocks = gib * (1 << 30) // lba_bytes
    first = 24
    last = first + blocks - 1
    return build_gpt([(1, 'macos', first, last, LINUX_FS_GUID)], last + 8, lba_bytes=lba_bytes), first, last


class GptLayoutAutoDataTests(unittest.TestCase):
    def run_main(self, gib, *flags):
        blob, _, last = macos_gpt(gib)
        with tempfile.TemporaryDirectory() as td:
            fixture = Path(td) / 'gpt.bin'
            fixture.write_bytes(blob)
            buf = io.StringIO()
            with redirect_stdout(buf):
                rc = gpt_layout.main(['--gpt-file', str(fixture), '--partition', 'macos', *flags])
        self.assertEqual(rc, 0)
        return buf.getvalue(), last

    @staticmethod
    def parse_env(raw):
        env = {}
        for line in raw.splitlines():
            line = line.removeprefix('export ')
            if '=' in line:
                key, value = line.split('=', 1)
                env[key] = value
        return env

    def test_shell_env_lines_are_exported(self):
        # source out/gpt-plan.env must export the keys to child processes (tooling/persist/common.py).
        raw, _ = self.run_main(717, '--auto-data', '--shell-env')
        lines = [line for line in raw.splitlines() if line.strip()]
        self.assertTrue(lines)
        self.assertTrue(all(line.startswith('export ') for line in lines), raw)

    def run_exit(self, gib, *flags):
        blob, _, _ = macos_gpt(gib)
        with tempfile.TemporaryDirectory() as td:
            fixture = Path(td) / 'gpt.bin'
            fixture.write_bytes(blob)
            with redirect_stdout(io.StringIO()):
                with self.assertRaises(SystemExit) as ctx:
                    gpt_layout.main(['--gpt-file', str(fixture), '--partition', 'macos', *flags])
        return str(ctx.exception)

    def assert_plan(self, env, gib, last):
        self.assertEqual(env['PIANO_DATA_GIB'], str(gib))
        self.assertEqual(env['PIANO_DATA_SIZE_MIB'], str(gib * 1024))
        self.assertEqual(env['PIANO_DATA_SEED_PAGES'], str(gib * 256 * 1024))
        lba = int(env['PIANO_DATA_STORE_LBA'])
        self.assertGreater(lba, 0)
        self.assertEqual(lba, int(env['GPT_DATA_STORE_LBA']))
        self.assertEqual(env['PIANO_MACOS_PART_LAST'], str(last))
        self.assertEqual(env['GPT_PARTITION_LAST_LBA'], str(last))

    def test_auto_data_capacity_table_sizes(self):
        # 50 / 265 / 717 GiB are the tutorial capacity-table `macos` partitions; 561 GiB is the
        # owner's real-device `macos` partition (561.5 GiB window in INPUT-INVENTORY.md). The
        # planner reserves 26 GiB root + 2 GiB tail, so avail = gib - 28.
        for gib, want in ((50, 22), (265, 237), (561, 533), (717, 689)):
            with self.subTest(gib=gib):
                raw, last = self.run_main(gib, '--auto-data', '--shell-env')
                self.assert_plan(self.parse_env(raw), want, last)

    def test_auto_data_fail_closed_below_40g_partition(self):
        # 26 + 12 + 2 = 40 GiB is the documented minimum partition; below it the planner fails closed.
        message = self.run_exit(39, '--auto-data', '--shell-env')
        self.assertIn('12 GiB', message)

    def test_auto_data_boundary_40g_partition_gives_12g(self):
        raw, _ = self.run_main(40, '--auto-data', '--shell-env')
        self.assertEqual(self.parse_env(raw)['PIANO_DATA_GIB'], '12')

    def test_data_gib_override_and_fail_closed_bounds(self):
        raw, _ = self.run_main(717, '--data-gib', '100', '--shell-env')
        env = self.parse_env(raw)
        self.assertEqual(env['PIANO_DATA_GIB'], '100')
        self.assertEqual(env['PIANO_DATA_SIZE_MIB'], '102400')
        self.assertIn('below the 12 GiB minimum',
                      self.run_exit(717, '--data-gib', '5', '--shell-env'))
        self.assertIn('exceeds the 689 GiB',
                      self.run_exit(717, '--data-gib', '690', '--shell-env'))
        raw, _ = self.run_main(717, '--data-gib', '689', '--shell-env')  # exact maximum accepted
        self.assertEqual(self.parse_env(raw)['PIANO_DATA_GIB'], '689')

    def test_root_bytes_override_is_honored(self):
        # the real root.img size (25,231,884,288 B = 25.2 GB) replaces the 26 GiB default reserve
        root_bytes = 25_231_884_288
        expected = (717 * (1 << 30) - root_bytes - 2 * (1 << 30)) // (1 << 30)
        self.assertEqual(expected, 691)
        raw, _ = self.run_main(717, '--root-bytes', str(root_bytes), '--auto-data', '--shell-env')
        self.assertEqual(self.parse_env(raw)['PIANO_DATA_GIB'], '691')

    def test_backward_compatible_without_planning_flags(self):
        raw, _ = self.run_main(717, '--shell-env')
        self.assertIn('GPT_PARTITION=macos', raw)
        self.assertNotIn('PIANO_', raw)
        blob, _, _ = macos_gpt(50)
        with tempfile.TemporaryDirectory() as td:
            fixture = Path(td) / 'gpt.bin'
            fixture.write_bytes(blob)
            buf = io.StringIO()
            with redirect_stdout(buf):
                rc = gpt_layout.main(['--gpt-file', str(fixture), '--partition', 'macos', '--json'])
        self.assertEqual(rc, 0)
        plan = json.loads(buf.getvalue())
        self.assertEqual(plan['partition'], 'macos')
        self.assertFalse(any(key.startswith('PIANO_') for key in plan))

    def test_json_mode_carries_piano_keys_when_planning(self):
        blob, _, _ = macos_gpt(265)
        with tempfile.TemporaryDirectory() as td:
            fixture = Path(td) / 'gpt.bin'
            fixture.write_bytes(blob)
            buf = io.StringIO()
            with redirect_stdout(buf):
                rc = gpt_layout.main(['--gpt-file', str(fixture), '--partition', 'macos',
                                      '--auto-data', '--json'])
        self.assertEqual(rc, 0)
        plan = json.loads(buf.getvalue())
        self.assertEqual(plan['PIANO_DATA_GIB'], 237)
        self.assertEqual(plan['PIANO_DATA_SIZE_MIB'], 237 * 1024)
        self.assertEqual(plan['PIANO_DATA_SEED_PAGES'], 237 * 256 * 1024)
        self.assertEqual(plan['PIANO_DATA_STORE_LBA'], plan['data_store_lba'])
        self.assertEqual(plan['PIANO_MACOS_PART_LAST'], plan['partition_last_lba'])


class StageCliPlanTests(unittest.TestCase):
    def test_bare_plan_cli_exits_zero(self):
        # Regression for the paren misplacement that sent a.piano_status_app into
        # add_dynamic_island_runtime() (one positional param), killing every CLI call.
        proc = subprocess.run([sys.executable, str(STAGE_PY), '--plan'],
                              capture_output=True, text=True, cwd=str(ROOT))
        self.assertEqual(proc.returncode, 0, proc.stderr[-2000:])
        self.assertNotIn('TypeError', proc.stdout + proc.stderr)

    def test_plan_cli_with_camera_runtime_env_exits_zero(self):
        tmp = tempfile.TemporaryDirectory(prefix='camera-env-plan-')
        self.addCleanup(tmp.cleanup)
        root = camera_linux_root(Path(tmp.name), git_head())
        proc = subprocess.run([sys.executable, str(STAGE_PY), '--plan'],
                              capture_output=True, text=True, cwd=str(ROOT),
                              env={**os.environ, 'PIANO_CAMERA_LINUX_RUNTIME': str(root)})
        self.assertEqual(proc.returncode, 0, proc.stderr[-2000:])
        self.assertNotIn('TypeError', proc.stdout + proc.stderr)


class BuildAndInstallDocsTests(unittest.TestCase):
    def test_forbidden_legacy_paths_absent(self):
        text = BUILD_AND_INSTALL_DOC.read_text()
        self.assertNotIn('out/ram-images/', text)
        self.assertNotIn('--from-root', text)
        self.assertNotIn('piano-multiboot', text.lower())
        self.assertNotIn('SKI-NIGHT', text)

    def test_required_adaptive_and_esp_content_present(self):
        text = BUILD_AND_INSTALL_DOC.read_text()
        self.assertIn('--auto-data', text)
        self.assertIn('PIANO_TOUCH_CALIBRATION', text)
        self.assertIn('deploy-esp-multiboot.py', text)
        self.assertIn('第 8 章', text)

    def test_camera_default_content_present(self):
        text = BUILD_AND_INSTALL_DOC.read_text()
        self.assertIn('camera-sysextd', text)
        self.assertIn('PianoCamera.app', text)
        self.assertIn('Photo Booth', text)
        self.assertIn('QuickTime', text)


class PatchSysextdTests(unittest.TestCase):
    def test_short_input_rejected(self):
        with self.assertRaises(ValueError):
            patch_sysextd_mod.parse_macho_segments(b'\xcf\xfa\xed\xfe')

    def test_non_arm64e_rejected(self):
        header = struct.pack('<8I', 0xFEEDFACF, 0x0100000C, 0x00000000, 2, 0, 0, 0, 0)
        with self.assertRaises(ValueError) as caught:
            patch_sysextd_mod.parse_macho_segments(header)
        self.assertIn('Expected thin arm64e', str(caught.exception))

    def test_uuid_mismatch_rejected(self):
        header = struct.pack('<8I', 0xFEEDFACF, 0x0100000C, 0x80000002, 2, 0, 0, 0, 0)
        with self.assertRaises(ValueError) as caught:
            patch_sysextd_mod.parse_macho_segments(header)
        self.assertIn('UUID mismatch', str(caught.exception))

    def test_wrong_sha_rejected(self):
        tmp = tempfile.TemporaryDirectory(prefix='patch-sysextd-')
        self.addCleanup(tmp.cleanup)
        src = Path(tmp.name) / 'sysextd'
        src.write_bytes(b'not the stock binary')
        with self.assertRaises(SystemExit) as caught:
            patch_sysextd_mod.patch_sysextd(src, Path(tmp.name) / 'out')
        self.assertIn('Input SHA-256 mismatch', str(caught.exception))


class CameraBuilderTests(unittest.TestCase):
    def test_no_personal_build_paths(self):
        text = CAMERA_BUILDER.read_text()
        self.assertNotIn('/home' + '/piano', text)  # parts so the literal itself does not trip the privacy scan
        self.assertEqual(camera_builder.DEFAULT_SIGN4K, ROOT / 'tooling/k27/sign_macho_4k.py')
        self.assertIn(camera_builder.DEFAULT_BIN_DIR, (ROOT / 'metal-v2/bin', Path('/opt/unixnu-linux/bin')))

    def test_sdk_probe_order(self):
        tmp = tempfile.TemporaryDirectory(prefix='sdk-probe-')
        self.addCleanup(tmp.cleanup)
        with mock.patch.dict(os.environ, {'MACOS_SDK': tmp.name}):
            self.assertEqual(camera_builder._default_sdk(), Path(tmp.name))
        with mock.patch.dict(os.environ, {}, clear=True):
            self.assertEqual(camera_builder._default_sdk(), Path('/opt/unixnu-linux/sdks/MacOSX.sdk'))

    def test_default_compiler_and_isp_header(self):
        text = CAMERA_BUILDER.read_text()
        self.assertIn('darwin-a830-cc', text)
        with mock.patch.dict(os.environ, {}, clear=True):
            self.assertEqual(camera_builder._default_cc(), ROOT / 'metal-v2/bin/darwin-a830-cc')
        isp = (ROOT / 'drivers/PianoCamera/CameraIsp.h').read_text()
        self.assertIn('pianoIspPreviewBGRA', isp)
        self.assertIn('PianoIspConfig', isp)
        self.assertIn('PianoIspState', isp)


class CameraLinuxRuntimeTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='camera-runtime-test-')
        self.addCleanup(self.tmp.cleanup)
        self.base = Path(self.tmp.name)
        self.head = git_head()

    def add(self, root):
        with mock.patch.dict(os.environ, {'PIANO_CAMERA_LINUX_RUNTIME': str(root)}):
            plan = {'units': []}
            return stage.add_camera_linux_runtime(plan), plan

    def test_unit_and_destinations(self):
        root = camera_linux_root(self.base, self.head)
        _, plan = self.add(root)
        unit = next(u for u in plan['units'] if u['name'] == 'piano-camera-sysextd')
        self.assertTrue(unit['on'] and unit['default_on'] and unit['pinned'])
        got = {f['dest']: (f['mode'], f['trust'], f['kind']) for f in unit['files']}
        self.assertEqual(got, {
            '/private/var/piano/camera-sysextd/Helpers/sysextd': ('0755', True, 'file'),
            '/private/var/piano/camera-sysextd/sysextd.sha256': ('0400', False, 'file'),
            '/usr/local/libexec/piano-camera-sysextd-mount': ('0755', True, 'file'),
            '/usr/local/libexec/piano-camera-sysextd-start': ('0755', False, 'file'),
            '/Library/LaunchDaemons/com.unixnu.piano-camera-sysextd.plist': ('0644', False, 'daemon'),
            '/Applications/PianoCamera.app/Contents/Info.plist': ('0644', False, 'file'),
            '/Applications/PianoCamera.app/Contents/PkgInfo': ('0644', False, 'file'),
            '/Applications/PianoCamera.app/Contents/Resources/AppIcon.icns': ('0644', False, 'file'),
            '/Applications/PianoCamera.app/Contents/MacOS/PianoCamera': ('0755', True, 'file'),
            '/Applications/PianoCamera.app/Contents/_CodeSignature/CodeResources': ('0644', False, 'file'),
            '/Applications/PianoCamera.app/Contents/Library/SystemExtensions/com.unixnu.PianoCamera.Extension.systemextension/Contents/Info.plist': ('0644', False, 'file'),
            '/Applications/PianoCamera.app/Contents/Library/SystemExtensions/com.unixnu.PianoCamera.Extension.systemextension/Contents/MacOS/com.unixnu.PianoCamera.Extension': ('0755', True, 'file'),
            '/Applications/PianoCamera.app/Contents/Library/SystemExtensions/com.unixnu.PianoCamera.Extension.systemextension/Contents/_CodeSignature/CodeResources': ('0644', False, 'file'),
            '/Applications/PianoCameraCapture.app/Contents/Info.plist': ('0644', False, 'file'),
            '/Applications/PianoCameraCapture.app/Contents/MacOS/PianoCameraCapture': ('0755', False, 'file'),
            '/Applications/PianoCameraCapture.app/Contents/_CodeSignature/CodeResources': ('0644', False, 'file'),
        })
        self.assertEqual(stage.dest_kind('/private/var/piano/camera-sysextd/Helpers/sysextd'), 'file')

    def test_inactive_when_env_unset(self):
        root = camera_linux_root(self.base, self.head)
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop('PIANO_CAMERA_LINUX_RUNTIME', None)
            plan = {'units': []}
            stage.add_camera_linux_runtime(plan)
        self.assertEqual(plan['units'], [])

    def test_git_checkout_refused(self):
        with mock.patch.dict(os.environ, {'PIANO_CAMERA_LINUX_RUNTIME': str(ROOT)}):
            with self.assertRaises(SystemExit) as caught:
                stage.add_camera_linux_runtime({'units': []})
        self.assertIn('outside every Git checkout', str(caught.exception))

    def test_provenance_refused(self):
        root = camera_linux_root(self.base, 'f' * 40)
        with self.assertRaises(SystemExit) as caught:
            self.add(root)
        self.assertIn('provenance differs', str(caught.exception))

    def test_changed_file_refused(self):
        root = camera_linux_root(self.base, self.head)
        manifest = root / 'camera-sysextd/sysextd.sha256'
        manifest.chmod(0o644)
        manifest.write_bytes(b'0' * 64 + b'  Helpers/sysextd\n')
        with self.assertRaises(SystemExit) as caught:
            self.add(root)
        self.assertIn('file missing or changed', str(caught.exception))

    def test_symlink_refused(self):
        root = camera_linux_root(self.base, self.head)
        target = root / 'PianoCamera.app/Contents/MacOS/PianoCamera'
        target.unlink()
        target.symlink_to('/etc/hosts')
        with self.assertRaises(SystemExit) as caught:
            self.add(root)
        self.assertIn('file missing or changed', str(caught.exception))

    def test_unknown_key_refused(self):
        root = camera_linux_root(self.base, self.head)
        extra = root / 'extras/thing'
        extra.parent.mkdir()
        extra.write_bytes(b'x')
        report_path = root / 'report.json'
        report = json.loads(report_path.read_text())
        report['files']['extras/thing'] = {'sha256': hashlib.sha256(b'x').hexdigest(), 'cdhash': None}
        report_path.write_text(json.dumps(report))
        with self.assertRaises(SystemExit) as caught:
            self.add(root)
        self.assertIn('no destination', str(caught.exception))

    def test_trustcache_cdhashes(self):
        root = camera_linux_root(self.base, self.head)
        _, plan = self.add(root)
        unit = next(u for u in plan['units'] if u['name'] == 'piano-camera-sysextd')
        report = json.loads((root / 'report.json').read_text())
        macho_seen = 0
        for name, record in report['files'].items():
            path = root / name
            cd = trust_helpers.cdhash(path)
            if cd is not None:
                macho_seen += 1
                self.assertEqual(record['cdhash'], cd.hex())
            else:
                self.assertIsNone(record['cdhash'])
        self.assertGreaterEqual(macho_seen, 5)
        trusted = {f['dest'] for f in unit['files'] if f['trust']}
        self.assertEqual(trusted, {
            '/private/var/piano/camera-sysextd/Helpers/sysextd',
            '/usr/local/libexec/piano-camera-sysextd-mount',
            '/Applications/PianoCamera.app/Contents/MacOS/PianoCamera',
            '/Applications/PianoCamera.app/Contents/Library/SystemExtensions/com.unixnu.PianoCamera.Extension.systemextension/Contents/MacOS/com.unixnu.PianoCamera.Extension',
        })
        for dest in ('/usr/local/libexec/piano-camera-sysextd-start',
                     '/Library/LaunchDaemons/com.unixnu.piano-camera-sysextd.plist',
                     '/Applications/PianoCamera.app/Contents/Info.plist',
                     '/Applications/PianoCamera.app/Contents/PkgInfo',
                     '/Applications/PianoCamera.app/Contents/Resources/AppIcon.icns',
                     '/Applications/PianoCamera.app/Contents/_CodeSignature/CodeResources',
                     '/Applications/PianoCameraCapture.app/Contents/MacOS/PianoCameraCapture'):
            self.assertNotIn(dest, trusted)


class StillWallpaperOptInTests(unittest.TestCase):
    """The still wallpaper defaults on as the login-window guard: a brand-new blank Data seed gets
    its login picture (no grey SecurityAgent window), while the desktop's Index.plist stays the
    user's macOS 27.3 liquid/dynamic wallpaper unless PIANO_STILL_DESKTOP_WALLPAPER=1."""

    def test_userland_toml_still_wallpaper_is_default_on_login_only(self):
        text = (ROOT / 'configs/userland.toml').read_text()
        unit = text.split('name = "piano-still-wallpaper"', 1)[1].split('\n[[unit]]', 1)[0]
        self.assertIn('default_on = true', unit)
        self.assertIn('PIANO_STILL_DESKTOP_WALLPAPER', unit)
        self.assertIn('/private/var/db/Wallpapers/', unit)

    def test_still_wallpaper_sh_gates_the_desktop_store_write(self):
        text = (ROOT / 'tooling/k27/still-wallpaper.sh').read_text()
        self.assertIn('if [ "${PIANO_STILL_DESKTOP_WALLPAPER:-0}" = 1 ]; then', text)
        self.assertIn("store='skipped (dynamic desktop default)'", text)
        self.assertIn('login picture', text)   # the login-window put() path is intact

    def test_install_sh_covers_parent_restricted_and_full_login_stack_restart(self):
        text = (ROOT / 'tooling/userland/install.sh').read_text()
        self.assertIn('gparent=$(dirname "$g")', text)
        self.assertIn('chown root:wheel "$R$gparent" && chflags restricted "$R$gparent"', text)
        self.assertIn('killall -9 WindowServer SecurityAgent loginwindow', text)


class BuildRuntimeInputSignatureTests(unittest.TestCase):
    """The unpatched Apple bluetoothd thin input is 16 KiB-signed (pageSize shift=14): the input
    metadata read must not go through verify_macho_4k's 4 KiB gate, which stays enforced on the
    re-signed output."""

    @staticmethod
    def apple_thin(identifier=b'com.apple.bluetoothd', pshift=14):
        """A synthetic thin Mach-O (the __TEXT/__LINKEDIT segments parse_macho requires) whose
        CodeDirectory carries the given page-size shift — the Apple input's shape at shift=14.
        Returns (bytes, expected 40-hex CDHash)."""
        ident = identifier + b'\0'
        ident += b'\0' * ((-len(ident)) % 4)
        ident_off = 88
        hash_off = ident_off + len(ident)
        cd_body = bytearray(88)
        struct.pack_into('>9I4B4I4Q', cd_body, 0,
                         0xFADE0C02, 88 + len(ident), 0x20400, 0, hash_off, ident_off, 0, 0, 0,
                         32, 2, 1, pshift,
                         0, 0, 0, 0,
                         0, 0, 0, 0)
        cd_body += ident
        cd = bytes(cd_body)
        expected = hashlib.sha256(cd).hexdigest()[:40]
        superblob = struct.pack('>III', 0xFADE0CC0, 20 + len(cd), 1) + struct.pack('>II', 0, 20)
        sig = superblob + cd
        seg_text = struct.pack('<II16s4Q4I', 0x19, 72, b'__TEXT', 0x100000000, 0x2000, 0, 0x2000, 7, 5, 0, 0)
        seg_le = struct.pack('<II16s4Q4I', 0x19, 72, b'__LINKEDIT', 0x100200000, 0x1000, 0x2000, 0x1000, 1, 1, 0, 0)
        header = struct.pack('<8I', 0xFEEDFACF, 0x0100000C, 0x80000002, 2, 3, 160, 0, 0)
        lc = struct.pack('<4I', 0x1D, 16, 192, len(sig))
        return header + seg_text + seg_le + lc + sig, expected

    def test_input_signature_reads_the_16k_signed_input(self):
        data, expected = self.apple_thin()
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / 'bluetoothd.arm64e'
            path.write_bytes(data)
            meta = build_runtime.input_signature_linux(path)
        self.assertEqual(meta['identifier'], 'com.apple.bluetoothd')
        self.assertEqual(meta['cdhash'], expected)

    def test_verify_macho_4k_still_rejects_the_16k_shift(self):
        data, _ = self.apple_thin()
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / 'bluetoothd.arm64e'
            path.write_bytes(data)
            with self.assertRaisesRegex(ValueError, 'shift=12'):
                build_runtime.signature_linux(path)

    def test_main_wires_the_input_read_away_from_the_4k_gate(self):
        self.assertIn('original_signature = input_signature_linux(thin) if LINUX else signature(thin)',
                      BUILD_RUNTIME.read_text())


class StageCcBuildWrapperTests(unittest.TestCase):
    """On Linux the cc build path routes Darwin builds through darwin-a830-cc's MACOS_SDK/LLVM_BIN
    env contract (no repeated -target/-isysroot); a bare compiler keeps the legacy flags."""

    def build_call(self, cc):
        f = {'build': 'cc', 'unit': 'u', 'name': 'T', 'arch': 'arm64', 'min_os': '14.0',
             'cflags': [], 'sources': ['tooling/userland/stage.py'], 'inputs': [],
             'frameworks': [], 'dest': '/usr/local/bin/T'}
        def fake_sh(command, **kw):
            Path(command[command.index('-o') + 1]).write_bytes(b'stub output')
            return mock.Mock(returncode=0)
        with tempfile.TemporaryDirectory() as td:
            with mock.patch.object(sys, 'platform', 'linux'), \
                 mock.patch.object(stage, '_resolve_cc_wrapper', return_value=list(cc)), \
                 mock.patch.object(stage, '_resolve_macos_sdk', return_value='/sdk'), \
                 mock.patch.object(stage, 'toolchain', return_value='stub'), \
                 mock.patch.object(stage, 'sh', side_effect=fake_sh) as sh_mock:
                stage.build_file(f, Path(td))
        calls = sh_mock.call_args_list
        self.assertEqual(len(calls), 1)
        return calls[0]

    def test_wrapper_mode_uses_the_env_contract_without_repeated_flags(self):
        wrapper = str(ROOT / 'metal-v2/bin/darwin-a830-cc')
        call = self.build_call([wrapper])
        command, kwargs = call.args[0], call.kwargs
        self.assertEqual(command[0], wrapper)
        self.assertNotIn('-target', command)
        self.assertNotIn('-isysroot', command)
        self.assertEqual(kwargs['env']['MACOS_SDK'], '/sdk')
        self.assertIn('LLVM_BIN', kwargs['env'])

    def test_bare_compiler_keeps_the_legacy_flags(self):
        call = self.build_call(['clang'])
        command, kwargs = call.args[0], call.kwargs
        self.assertEqual(command[1], '-target')
        self.assertEqual(command[2], 'arm64-apple-macos14.0')
        self.assertIsNone(kwargs.get('env'))


class CleanCloneBuildScriptsTests(unittest.TestCase):
    """The clean-clone build chain's fixes, asserted at the source level (these scripts run real
    builds on the tablet's Debian; the offline gate is their text)."""

    def test_ram_windows_are_2mib_aligned(self):
        src = BUILD_ALL_LINUX.read_text()
        self.assertIn('24) RAM_WINDOW=0x53fe00000 ;;', src)
        self.assertIn('16) RAM_WINDOW=0x33fe00000 ;;', src)
        self.assertIn('12) RAM_WINDOW=0x200000000 ;;', src)

    def test_systemos_passes_k27_tree_through_sudo_env(self):
        src = BUILD_ALL_LINUX.read_text()
        self.assertIn('"${SUDO_CMD[@]}" env "PIANO_K27_TREE=$RESEARCH/k27-tree" bash tooling/k273/make-systemos-linux.sh', src)

    def test_fd_fetches_pins_before_building(self):
        src = BUILD_ALL_LINUX.read_text()
        fetch = src.index('run env "UNIXNU_RESEARCH=$RESEARCH" python3 scripts/fetch-pins.py')
        fd = src.index('bash tooling/firmware/build-fd.sh')
        self.assertLess(fetch, fd)

    def test_kexts_extracts_dtb_and_warns_about_camera_manifest(self):
        src = BUILD_ALL_LINUX.read_text()
        self.assertIn('python3 tooling/repro/boot-dtb.py', src)
        self.assertIn('out/inputs/piano-boot.dtb', src)
        self.assertIn('data/camera/MANIFEST', src)
        self.assertIn('sensor-tables.py', src)

    def test_gates_prefer_the_native_kexts_firmware_dir(self):
        src = BUILD_ALL_LINUX.read_text()
        self.assertIn('out/native-kexts/PianoA830/firmware', src)
        self.assertIn('--firmware-dir "$fw_dir"', src)

    def test_parity_mounts_the_os_dmg_not_systemos(self):
        src = STAGE_FULL_PARITY.read_text()
        self.assertIn('PIANO_OS_DMG', src)
        self.assertIn('141-22233-021.dmg', src)
        self.assertIn('losetup -f --show -r -P', src)
        self.assertIn('NXSB', src)
        self.assertIn('mount -t apfs -o ro', src)
        self.assertIn('losetup -d', src)
        self.assertIn('udevadm settle', src)
        self.assertIn('for part in "${OS_LOOP}"p* "$OS_LOOP"; do', src)
        self.assertIn('"${SUDO_CMD[@]}" python3 - "$part"', src)
        self.assertIn('elif [ -d "$I/26C5035r" ]; then', src)
        self.assertIn("sed -n '1p'", src)
        self.assertNotIn('SYSTEMOS_IMG', src)

    def test_parity_dry_run_succeeds_without_26c5035r_dir(self):
        # A clean clone without 26C5035r/ must not die on the top-level find pipeline
        # (set -euo pipefail + unbound PIANO_OS_DMG); --dry-run stays rc 0 either way.
        with tempfile.TemporaryDirectory() as td:
            env = {**os.environ, 'K273_INPUTS': td}
            env.pop('PIANO_OS_DMG', None)
            r = subprocess.run(['bash', str(STAGE_FULL_PARITY), '--dry-run'],
                               cwd=str(ROOT), env=env, capture_output=True, text=True, timeout=120)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn('would mount', r.stdout)
            r = subprocess.run(['bash', str(STAGE_FULL_PARITY), '--dry-run', '--systemos-mount', td],
                               cwd=str(ROOT), env=env, capture_output=True, text=True, timeout=120)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_native_image_skips_restage_with_explicit_seed_and_trust(self):
        src = BUILD_NATIVE_IMAGE.read_text()
        self.assertIn('if [ -n "${PIANO_SEED:-}" ] && [ -n "${PIANO_TRUST:-}" ]; then', src)

    def test_gitignore_covers_clean_clone_artifacts(self):
        src = GITIGNORE.read_text()
        for entry in ('metal-v2/build-mesa-cross.ini', 'metal-v2/mesa/', 'private/',
                      'unixnu-research/', 'data/camera/'):
            self.assertIn(entry, src)

