from __future__ import annotations

import glob
import importlib.util
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

try:
    import tomllib
except ModuleNotFoundError:
    from pip._vendor import tomli as tomllib


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


# A clearly synthetic Data store window start LBA (>= 116748032, the SHNGROOT-clear floor); the real
# value is this device's macos partition end minus the reserve and the store blocks (PIANO_DATA_STORE_LBA).
SYNTHETIC_LBA = '130000000'


class ProfileTests(unittest.TestCase):
    def test_public_profile_safety_and_bootargs_limits(self):
        profile = ROOT / 'configs/profiles/piano-120hz-v2.toml'
        raw = profile.read_text()
        values = tomllib.loads(raw)
        self.assertEqual(values['refresh_hz'], 120)
        for token in ('piano-dpu-modes=120', 'piano-metal-v2-ws=1', 'piano-wifi-awdl=1',
                      'piano-video=6', 'piano-video-vt=1', 'piano-aks-ui=1', 'piano-bt=5',
                      'piano-audio=10', 'piano-keyboard-mt2=1', 'native-gop-display-dyn-refresh=1',
                      'piano-backlight-full-range=1', 'data-persist=2', 'native-ufs-root-part=macos',
                      'piano-gpu-pt-2m=1', 'piano-outside-pil=1'):
            self.assertIn(token, values['args'])
        self.assertNotIn('piano-dpu-modes=60', values['args'])
        self.assertNotIn('piano-gpu-pt-2m=0', values['args'])
        for forbidden in ('piano-reset-after', 'data-store-lba=', 'bluetoothd', 'MLB', 'serial-number',
                          'piano-wifi-country=', 'debug='):
            self.assertNotIn(forbidden, raw)
        helper = load_module('profile_args_test', ROOT / 'tooling/adt/profile_args.py')
        args = helper.load_profile(profile, {'PIANO_DATA_STORE_LBA': SYNTHETIC_LBA})
        self.assertIn(f'data-store-lba={SYNTHETIC_LBA}', args)
        self.assertEqual(sum(x.startswith('data-persist=') for x in args), 1)
        merged = helper.merge_args(['x=1', 'piano-dpu-modes=120'], ['x=2', 'z=3'])
        self.assertEqual(merged, ['x=2', 'piano-dpu-modes=120', 'z=3'])

    def test_cool_profile_params_and_cmdline_budget(self):
        # The cool-idle profile. CPU: piano-cpufreq-perf=1 with piano-cpufreq-fullopp=0 -- without
        # the explicit fullopp=0 the PianoThermal fullopp default (1) shadows perf=1 into the
        # above-sustained path (4320 MHz P-core overdrive, 75/85 C silicon boost gate disabled), so
        # perf=1 alone is a runtime no-op; with it, the stock step table governs (Perf.h kCluster0/1:
        # 15C -> 3532.8/4089.6 MHz ... 52C -> 1555.2/1689.6 MHz, sustained ceiling + hysteresis) and
        # walt=1 keeps on-demand instant ramp. No boot boost lock. GPU: the explicit idle DDR
        # override 8 = the dual-DSI 120 Hz minimum (matching the OnePlus erhai board floor),
        # piano-dpu-underrun=1 as the backstop. cpuidle: 3 = ret + cl5 + ss3;
        # piano-llcc-island-live=1 pre-reserves the LLCC island slice (SCID 12) at early XNU boot so
        # piano_cpuidle_init() does not refuse level 3 and clamp piano_cpuidle_max to 2 for the whole
        # boot (piano-llcc-island=4 alone programs it seconds later, inside kext start). Period 60 s
        # prints deep-sleep residency stats. The 120 Hz / display / wifi / power keys survive untouched.
        profile = ROOT / 'configs/profiles/piano-120hz-v2.toml'
        values = tomllib.loads(profile.read_text())
        for token in ('piano-cpufreq-perf=1', 'piano-cpufreq-fullopp=0', 'piano-cpuidle=3',
                      'piano-cpuidle-period=60', 'piano-llcc-island=4', 'piano-llcc-island-live=1',
                      'piano-dpu-modes=120', 'piano-metal-v2-ws=1', 'data-persist=2',
                      'piano-wifi-en0=1', 'piano-wifi-en0-name=0', 'piano-wifi-awdl=1',
                      'native-gop-display-flip=1', 'native-gop-display-flip-lossless=1',
                      'piano-dpu-flip=4', 'piano-dpu-underrun=1', 'piano-gpu-idle=2',
                      'piano-gpu-idle-ddr=8', 'piano-cpufreq-walt=1'):
            self.assertIn(token, values['args'])
        # Key-level absence (any future value or comment cannot slip past or false-fail).
        arg_keys = {a.split('=', 1)[0] for a in values['args']}
        self.assertNotIn('piano-cpufreq-boost', arg_keys)
        self.assertNotIn('piano-backlight-auto', arg_keys)
        for gone in ('piano-cpufreq-perf=2', 'piano-cpuidle=1', 'piano-cpuidle-period=0'):
            self.assertNotIn(gone, values['args'])
        # The composed 8-CPU loader line stays inside the 1013-byte refusal budget; the split
        # leaves no overflow line (prefix and merged tails stay inside their budgets).
        helper = load_module('profile_args_test', ROOT / 'tooling/adt/profile_args.py')
        builder = load_module('ram_builder_test', ROOT / 'tooling/bootimg/build-ram-images.py')
        boot = load_module('boot_args_test', ROOT / 'tooling/adt/boot_args.py')
        args = helper.load_profile(profile, {'PIANO_DATA_STORE_LBA': SYNTHETIC_LBA})
        base = builder.deny_exec(helper.merge_args(args, []), (), [])
        base = [x for x in base if x.split('=', 1)[0] != 'data-persist'] + ['data-persist=2',
                                                                             'droidvm-utc=20261220120000']
        one, smp, tail = builder.boot_entry_args(boot, base)
        self.assertLessEqual(len(smp.encode()), 1013)
        merged_bytes = len(smp.encode()) + (1 + len(' '.join(tail).encode()) if tail else 0)
        self.assertLessEqual(merged_bytes, 4095)

    def test_profile_boot_entry_args_fit_the_budgets(self):
        # The builder's --profile composition: the profile's own arguments merged with PIANO_EXTRA_ARGS
        # (here empty), the managed data-persist token, and droidvm-utc -- never the K27_ARGS bringup set.
        helper = load_module('profile_args_test', ROOT / 'tooling/adt/profile_args.py')
        builder = load_module('ram_builder_test', ROOT / 'tooling/bootimg/build-ram-images.py')
        boot = load_module('boot_args_test', ROOT / 'tooling/adt/boot_args.py')
        profile = ROOT / 'configs/profiles/piano-120hz-v2.toml'
        args = helper.load_profile(profile, {'PIANO_DATA_STORE_LBA': SYNTHETIC_LBA})
        extra = helper.merge_args(args, [])
        base = builder.deny_exec(extra, (), [])
        base = [x for x in base if x.split('=', 1)[0] != 'data-persist'] + ['data-persist=2',
                                                                             'droidvm-utc=20261220120000']
        one, smp, tail = builder.boot_entry_args(boot, base)
        # The loader lines (each with its CPU entry suffix) and the merged boot-args stay inside their budgets.
        self.assertLessEqual(len(one.encode()), 1008)
        self.assertLessEqual(len(smp.encode()), 1008)
        merged_bytes = len(smp.encode()) + (1 + len(' '.join(tail).encode()) if tail else 0)
        self.assertLessEqual(merged_bytes, 4095)
        # Zero duplicate keys across the whole composed list.
        names = [x.split('=', 1)[0] for x in base]
        self.assertEqual(len(names), len(set(names)))
        # The K27_ARGS bringup tokens never leak into a profile build (exact tokens, not substrings).
        tokens = set(base) | set(tail)
        for leak in ('-v', 'debug=0x14e', 'droidvm-tz=Asia/Singapore', 'native-ufs-diagnostics=1',
                     'piano-reset-after=45', 'piano-reset-to=bootloader'):
            self.assertNotIn(leak, tokens)

    def test_profile_with_optional_env_still_fits(self):
        # PIANO_WIFI_COUNTRY and PIANO_DEBUG_FLAGS are the profile's optional local overrides; even
        # with both set the loader line and the merged boot-args stay inside their budgets.
        helper = load_module('profile_args_test', ROOT / 'tooling/adt/profile_args.py')
        builder = load_module('ram_builder_test', ROOT / 'tooling/bootimg/build-ram-images.py')
        boot = load_module('boot_args_test', ROOT / 'tooling/adt/boot_args.py')
        profile = ROOT / 'configs/profiles/piano-120hz-v2.toml'
        args = helper.load_profile(profile, {'PIANO_DATA_STORE_LBA': SYNTHETIC_LBA,
                                             'PIANO_WIFI_COUNTRY': 'US',
                                             'PIANO_DEBUG_FLAGS': 'debug=0x14e'})
        self.assertIn('piano-wifi-country=US', args)
        self.assertIn('debug=0x14e', args)
        base = builder.deny_exec(helper.merge_args(args, []), (), [])
        base = [x for x in base if x.split('=', 1)[0] != 'data-persist'] + ['data-persist=2',
                                                                             'droidvm-utc=20261220120000']
        one, smp, tail = builder.boot_entry_args(boot, base)
        self.assertLessEqual(len(smp.encode()), 1008)
        merged_bytes = len(smp.encode()) + (1 + len(' '.join(tail).encode()) if tail else 0)
        self.assertLessEqual(merged_bytes, 4095)

    def test_adopted_pil_and_debug_still_fit(self):
        # The memory-management keys: piano-gpu-pt-2m=1 and piano-outside-pil=1
        # ship in the default profile (piano-outside-pil=1 is a no-op on
        # legacy21g); stacked with piano-mem-mode=adopted (the --memory-adoption
        # build path), the US wifi country and the debug flags, the loader lines
        # and the merged boot-args stay inside their budgets with no duplicate key.
        profile = ROOT / 'configs/profiles/piano-120hz-v2.toml'
        values = tomllib.loads(profile.read_text())
        self.assertIn('piano-gpu-pt-2m=1', values['args'])
        self.assertIn('piano-outside-pil=1', values['args'])
        helper = load_module('profile_args_test', ROOT / 'tooling/adt/profile_args.py')
        builder = load_module('ram_builder_test', ROOT / 'tooling/bootimg/build-ram-images.py')
        boot = load_module('boot_args_test', ROOT / 'tooling/adt/boot_args.py')
        args = helper.load_profile(profile, {'PIANO_DATA_STORE_LBA': SYNTHETIC_LBA,
                                             'PIANO_WIFI_COUNTRY': 'US',
                                             'PIANO_DEBUG_FLAGS': 'debug=0x14e'})
        self.assertIn('piano-wifi-country=US', args)
        self.assertIn('debug=0x14e', args)
        args = helper.merge_args(args, ['piano-mem-mode=adopted'])
        base = builder.deny_exec(args, (), [])
        base = [x for x in base if x.split('=', 1)[0] != 'data-persist'] + ['data-persist=2',
                                                                             'droidvm-utc=20261220120000']
        one, smp, tail = builder.boot_entry_args(boot, base)
        self.assertLessEqual(len(one.encode()), 1008)
        self.assertLessEqual(len(smp.encode()), 1008)
        merged_bytes = len(smp.encode()) + (1 + len(' '.join(tail).encode()) if tail else 0)
        self.assertLessEqual(merged_bytes, 4095)
        names = [x.split('=', 1)[0] for x in base]
        self.assertEqual(len(names), len(set(names)))

    def test_long_argument_split_still_fits(self):
        boot = load_module('boot_args_test', ROOT / 'tooling/adt/boot_args.py')
        long_args = ['debug=0x14e'] + [f'piano-test-{i}=' + ('x' * 45) for i in range(55)]
        prefix, tail = boot.fit(long_args + ['piano-long-boot-args=1'], 'ram')
        self.assertLessEqual(len(' '.join(prefix).encode()), 1008)
        self.assertLessEqual(len(' '.join(prefix).encode()) + 1 + len(' '.join(tail).encode()), 4095)

    def test_display_key_moves_to_the_adt_tail(self):
        # native-gop-display-dyn-refresh=1 is a display key: not piano-*, yet the long layout moves
        # it into the ADT tail (this is what keeps the loader prefix inside its budget).
        boot = load_module('boot_args_test', ROOT / 'tooling/adt/boot_args.py')
        self.assertIn('native-gop-display-dyn-refresh', boot.ADT_DISPLAY_KEYS)
        args = ['kt_fixed_zones=120', 'native-gop-display-dyn-refresh=1', 'piano-long-boot-args=1']
        prefix, tail = boot.fit(args, 'ram', force=True)
        self.assertEqual(tail, ['native-gop-display-dyn-refresh=1'])
        self.assertIn('piano-boot-args=ram', prefix)
        self.assertNotIn('native-gop-display-dyn-refresh=1', prefix)

    def test_memory_window_tiers(self):
        check = load_module('ram_window_test', ROOT / 'tooling/adt/check-ram-window.py')
        self.assertEqual(check.WINDOW_TIERS, (0x240000000, 0x340000000, 0x540000000))
        self.assertEqual(tuple(x - check.BLOCK for x in check.WINDOW_TIERS),
                         (0x23fe00000, 0x33fe00000, 0x53fe00000))
        self.assertEqual(check.VALID_ADT_TIERS, (0x23fe00000, 0x33fe00000, 0x53fe00000))
        for value in check.VALID_ADT_TIERS:
            self.assertTrue(check.valid_window(value, check.WINDOW_TIERS[-1]))
        self.assertFalse(check.valid_window(check.VALID_ADT_TIERS[-1], check.WINDOW_TIERS[1]))
        self.assertEqual(check.DARWIN_WINDOW_MAX, 0x540000000)
        self.assertEqual(check.BLOCK, 0x200000)

    def test_21g_adt_sizing_logic(self):
        # The 21 GiB tier grows the temporary dtb's /memory node and the config's payload dram_size;
        # the 9/13 GiB windows (and the 13 GiB default) keep the DTS/board's 13 GiB range untouched.
        adt = load_module('make_piano_adt_test', ROOT / 'tooling/adt/make-piano-adt.py')
        self.assertIsNone(adt.dram_size_for(0x23fe00000))
        self.assertIsNone(adt.dram_size_for(0x33fe00000))
        self.assertEqual(adt.dram_size_for(0x53fe00000), '0x540000000')
        self.assertEqual(adt.dram_grow_command(Path('/tmp/x.hw.dtb')),
                         ['fdtput', '-t', 'x', '/tmp/x.hw.dtb', '/memory@8c0000000',
                          'reg', '8', 'c0000000', '5', '40000000'])


class UserlandTests(unittest.TestCase):
    def test_every_nonplanned_source_and_input_exists(self):
        config = tomllib.loads((ROOT / 'configs/userland.toml').read_text())
        self.assertNotIn('package/', (ROOT / 'configs/userland.toml').read_text())
        for unit in config['unit']:
            if unit.get('status') == 'planned':
                continue
            for item in unit.get('file', []):
                if 'source' in item:
                    self.assertTrue((ROOT / item['source']).is_file(), item['source'])
                for pattern in item.get('inputs', []):
                    hits = glob.glob(str(ROOT / pattern), recursive=True)
                    self.assertTrue(hits, pattern)
                    for hit in hits:
                        self.assertTrue(Path(hit).is_file(), hit)

    @staticmethod
    def snapshot(root):
        result = {}
        for path in root.rglob('*'):
            rel = str(path.relative_to(root))
            if path.is_symlink():
                result[rel] = ('link', os.readlink(path))
            elif path.is_file():
                result[rel] = ('file', path.read_bytes(), path.stat().st_mode & 0o777)
            elif path.is_dir():
                result[rel] = ('dir', path.stat().st_mode & 0o777)
        return result

    def test_runtime_sync_is_dry_by_default_and_idempotent(self):
        installer = ROOT / 'tooling/userland/sync-runtime.sh'
        self.assertTrue(os.access(installer, os.X_OK))
        with tempfile.TemporaryDirectory(prefix='piano-sync-test-') as name:
            root = Path(name)
            source = root / 'System/Volumes/SystemOS/Library/Apple'
            source.mkdir(parents=True)
            (source / 'system-data').write_text('preserved')
            (source).chmod(0o750)
            (root / 'Library').mkdir()
            (root / 'Library/Apple').symlink_to('/System/Volumes/SystemOS/Library/Apple')
            bundle = root / 'input/NativeAdrenoMetalV2.bundle'
            (bundle / 'Contents/MacOS').mkdir(parents=True)
            binary = bundle / 'Contents/MacOS/NativeAdrenoMetalV2'
            binary.write_bytes(b'fixture bundle payload')
            binary.chmod(0o775)
            before = self.snapshot(root)
            preview = subprocess.run([str(installer), '--root', str(root), '--fix-apple-dir',
                                      '--gpu-bundle', str(bundle)],
                                     check=True, text=True, capture_output=True)
            self.assertIn('mode=dry-run', preview.stdout)
            self.assertEqual(self.snapshot(root), before)
            first = subprocess.run([str(installer), '--root', str(root), '--apply', '--fix-apple-dir',
                                    '--gpu-bundle', str(bundle)],
                                   check=True, text=True, capture_output=True)
            self.assertIn('mode=apply', first.stdout)
            self.assertTrue((root / 'Library/Apple/system-data').is_file())
            self.assertFalse((root / 'Library/Apple').is_symlink())
            self.assertEqual((root / 'Library/Apple').stat().st_mode & 0o777, 0o750)
            installed_gpu = root / 'Library/GPUBundles/NativeAdrenoMetalV2.bundle/Contents/MacOS/NativeAdrenoMetalV2'
            self.assertEqual(installed_gpu.read_bytes(), b'fixture bundle payload')
            self.assertFalse(installed_gpu.stat().st_mode & 0o022)
            receipt = root / 'private/var/db/piano-userland/receipt.tsv'
            self.assertTrue(receipt.is_file())
            old = receipt.read_bytes()
            second = subprocess.run([str(installer), '--root', str(root), '--apply', '--fix-apple-dir',
                                     '--gpu-bundle', str(bundle)],
                                    check=True, text=True, capture_output=True)
            self.assertIn('changes=0', second.stdout)
            self.assertEqual(receipt.read_bytes(), old)

    def test_unknown_apple_symlink_target_is_refused(self):
        installer = ROOT / 'tooling/userland/sync-runtime.sh'
        with tempfile.TemporaryDirectory(prefix='piano-sync-refuse-') as name:
            root = Path(name)
            (root / 'Library').mkdir()
            (root / 'Library/Apple').symlink_to('/private/var/piano-unknown-target')
            result = subprocess.run([str(installer), '--root', str(root), '--apply', '--fix-apple-dir'],
                                    text=True, capture_output=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('refusing unknown', result.stderr)
            self.assertTrue((root / 'Library/Apple').is_symlink())

    def test_clean_legacy_gpu_floor_strips_the_clause_and_is_idempotent(self):
        installer = ROOT / 'tooling/userland/sync-runtime.sh'
        plist_xml = '''<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key><string>org.droidvm.run.0</string>
  <key>ProgramArguments</key>
  <array>
    <string>sh</string>
    <string>/private/var/settime.sh; /usr/sbin/sysctl -w machdep.piano_gpu_input_floor=607</string>
  </array>
</dict>
</plist>
'''
        with tempfile.TemporaryDirectory(prefix='piano-sync-floor-') as name:
            root = Path(name)
            (root / 'Library/LaunchDaemons').mkdir(parents=True)
            legacy = root / 'Library/LaunchDaemons/org.droidvm.run.0.plist'
            legacy.write_text(plist_xml)
            legacy.chmod(0o644)
            before = self.snapshot(root)
            preview = subprocess.run([str(installer), '--root', str(root), '--clean-legacy-gpu-floor'],
                                     check=True, text=True, capture_output=True)
            self.assertIn('would remove exact legacy gpu_input_floor=607 override', preview.stdout)
            self.assertEqual(self.snapshot(root), before)
            first = subprocess.run([str(installer), '--root', str(root), '--apply', '--clean-legacy-gpu-floor'],
                                   check=True, text=True, capture_output=True)
            self.assertIn('mode=apply', first.stdout)
            text = legacy.read_text()
            self.assertNotIn('machdep.piano_gpu_input_floor=607', text)
            self.assertIn('/private/var/settime.sh', text)
            self.assertIn('org.droidvm.run.0', text)
            self.assertEqual(legacy.stat().st_mode & 0o777, 0o644)
            if shutil.which('plutil'):   # the lint is a Darwin tool; the stripped XML stands on its own elsewhere
                lint = subprocess.run(['plutil', '-lint', str(legacy)], capture_output=True, text=True)
                self.assertEqual(lint.returncode, 0, lint.stderr)
            receipt = root / 'private/var/db/piano-userland/receipt.tsv'
            self.assertIn('clean-legacy-gpu-floor', receipt.read_text())
            old_receipt = receipt.read_bytes()
            second = subprocess.run([str(installer), '--root', str(root), '--apply', '--clean-legacy-gpu-floor'],
                                    check=True, text=True, capture_output=True)
            self.assertIn('changes=0', second.stdout)
            self.assertIn('legacy GPU floor override absent', second.stdout)
            self.assertEqual(receipt.read_bytes(), old_receipt)
            self.assertEqual(legacy.read_text(), text)


class UserlandStatusTests(unittest.TestCase):
    def test_piano_status_is_planned(self):
        values = tomllib.loads((ROOT / 'configs/userland.toml').read_text())
        unit = next(u for u in values['unit'] if u.get('name') == 'piano-status')
        self.assertEqual(unit.get('status'), 'planned')


if __name__ == '__main__':
    unittest.main()
