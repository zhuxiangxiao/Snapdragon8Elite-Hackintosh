#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The public-repo ecosystem defaults: the bring-up K27_ARGS and the 120 Hz
profile never disable the iCloud/Bluetooth daemons, the profile carries the
Wi-Fi/AWDL/BT/en0 keys, the ADT tool defaults to the 27.3 identity table with a
fail-closed --require-identity, the Data seed deploys the AirDrop line without
disabling the ecosystem daemons, sync-runtime honours PIANO_BT_RUNTIME_DIR, and
the docs tell the identity/injection truth."""

from __future__ import annotations

import contextlib
import importlib.util
import io
import os
import plistlib
import re
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

try:
    import tomllib
except ModuleNotFoundError:
    from pip._vendor import tomli as tomllib

# The GUID XNU publishes 4D1EDE05-...:{MLB,ROM} under (IONVRAMV3Handler).
EFI_GUID = '4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14'


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


def pack(node):
    """One ADT node: (props, children) with props = [(name, value)]."""
    props, children = node
    out = struct.pack('<II', len(props), len(children))
    for name, value in props:
        out += name.encode().ljust(32, b'\0')
        out += struct.pack('<I', len(value))
        out += value + bytes((-len(value)) & 3)
    for child in children:
        out += pack(child)
    return out


def synth_273_adt(fixups_bytes, bank):
    """A Mac17,11 ADT carrying the 27.3 required properties + an NVV3 bank."""
    chosen = ([('name', b'chosen\0'),
               ('unique-device-id', bytes.fromhex('0123456789abcdef0123456789abcdef')),
               ('text-fixups', fixups_bytes),
               ('root-matching', b'<dict><key>IOProviderClass</key><string>IOMedia</string></dict>'),
               ('piano-boot-args-ram', b'piano-dpu-modes=120'),
               ('nvram-bank-size', struct.pack('<I', len(bank))),
               ('nvram-proxy-data', bank),
               ('nvram-raw', struct.pack('<I', 0))], [])
    defaults = ([('name', b'defaults\0'),
                 ('no-effaceable-storage', struct.pack('<I', 1)),
                 ('fp-identity-scrambler-version', struct.pack('<I', 2))], [])
    product = ([('name', b'product\0'),
                ('product-soc-name', b'Snapdragon 8 Elite\0')], [])
    return pack(([('model', b'Mac17,11\0'),
                  ('serial-number', b'DVMPIANO001'.ljust(32, b'\0'))],
                 [chosen, defaults, product]))


class EcosystemK27ArgsAndProfile(unittest.TestCase):
    def setUp(self):
        self.builder = load_module('ram_builder_eco_test', ROOT / 'tooling/bootimg/build-ram-images.py')
        profile = ROOT / 'configs/profiles/piano-120hz-v2.toml'
        self.profile_values = tomllib.loads(profile.read_text())

    def test_k27_args_never_disable_the_ecosystem_daemons(self):
        disable_jobs = [x for x in self.builder.K27_ARGS if x.startswith('droidvm-disable-jobs=')]
        self.assertEqual(len(disable_jobs), 1)
        value = disable_jobs[0].split('=', 1)[1]
        # The crash-looping / hardware-less jobs stay; the ecosystem daemons do not.
        self.assertIn('com.apple.watchdogd', value)
        for job in ('com.apple.identityservicesd', 'com.apple.bluetoothd'):
            self.assertNotIn(job, value)
        for token in self.builder.K27_ARGS:
            self.assertNotIn('com.apple.identityservicesd', token)
            self.assertNotIn('com.apple.bluetoothd', token)

    def test_profile_carries_the_ecosystem_keys(self):
        args = self.profile_values['args']
        for token in ('piano-wifi-awdl=1', 'piano-wifi-en0=1', 'piano-wifi-en0-name=0',
                      'piano-bt=5', 'piano-aks-ui=1', 'piano-dpu-modes=120',
                      'piano-usb-irq=1', 'piano-usb-handoff=1', 'piano-usb-smmu=2',
                      'piano-usbhost=4', 'piano-usbhost-handoff=6', 'piano-usbhost-a2=1',
                      'piano-usbhost-smmu=2', 'piano-usbhost-back=0', 'piano-usbhost-utmi=0',
                      'piano-usbhost-sinkhost=1', 'piano-power-own-bus=1'):
            self.assertIn(token, args)
        for token in args:
            self.assertNotIn('com.apple.identityservicesd', token)
            self.assertNotIn('com.apple.bluetoothd', token)

    def test_profile_retires_ramblock_args(self):
        args = self.profile_values['args']
        arg_keys = {a.split('=', 1)[0] for a in args}
        for retired in ('data-persist', 'data-store-lba', 'data-volatile-mib',
                        'data-volatile-reserve-mib', 'data-store-concurrent',
                        'data-store-write-back'):
            self.assertNotIn(retired, arg_keys)
        # Keep NativeRamBlock reference source intact in-tree even after retirement from KC.
        src = (ROOT / 'drivers/NativeRamBlock/NativeRamBlock.cpp').read_text()
        body = src.split('static uint64_t volatileReservePages(', 1)[1].split('\n  }\n', 1)[0]
        self.assertIn('if (pages > 131072) pages = 131072;', body)

    def test_default_build_points_at_the_public_profile(self):
        source = (ROOT / 'tooling/bootimg/build-ram-images.py').read_text()
        # A bare build defaults to the daily-driver profile; --legacy-k27-args is the
        # explicit bring-up opt-out; a profile without PIANO_DATA_STORE_LBA exits cleanly.
        self.assertIn("'--legacy-k27-args'", source)
        self.assertIn("configs' / 'profiles' / 'piano-120hz-v2.toml'", source)
        self.assertIn('raise SystemExit(f\'--profile {profile}: {exc}\')', source)
        # The seed-driven and test lines keep their previous behaviour: volatile, soft-metal
        # and non-installed-seed calls stay on the K27_ARGS set.
        self.assertIn("persist_env == '0'", source)
        self.assertIn('PIANO_SOFT_METAL', source)
        self.assertIn('_seed_can_persist(a.seed, a.kc)', source)


class ProfileLbaScoping(unittest.TestCase):
    """load_profile no longer emits data-persist= / data-store-lba= and rejects retired NativeRamBlock args."""

    def setUp(self):
        self.helper = load_module('profile_args_lba_test', ROOT / 'tooling/adt/profile_args.py')
        self.profile = ROOT / 'configs/profiles/piano-120hz-v2.toml'

    def test_profile_loads_without_lba(self):
        args = self.helper.load_profile(self.profile, {})
        self.assertIn('piano-dpu-modes=120', args)
        self.assertFalse(any(x.startswith(('data-store-lba=', 'data-persist=')) for x in args))

    def test_ram_tier_scaling_via_env(self):
        args8 = self.helper.load_profile(self.profile, {'PIANO_RAM_GB': '8'})
        self.assertIn('piano-gpu-mem-proc-cap-mib=2048', args8)
        self.assertIn('vm_compression_limit=786432', args8)
        args12 = self.helper.load_profile(self.profile, {'PIANO_RAM_GB': '12'})
        self.assertIn('piano-gpu-mem-proc-cap-mib=3072', args12)
        self.assertIn('vm_compression_limit=1048576', args12)

    def test_retired_ramblock_arg_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            bad = Path(tmp) / 'bad.toml'
            bad.write_text('refresh_hz = 120\nargs = ["piano-dpu-modes=120", "data-persist=2"]\n')
            with self.assertRaises(ValueError):
                self.helper.load_profile(bad, {})


class SyncRuntimeStandalone(unittest.TestCase):
    """The installed /usr/local/bin/piano-sync-runtime (no repo tree beside it) runs its
    runtime repairs; a repo-checkout invocation still installs the four base files."""

    SCRIPT = ROOT / 'tooling/userland/sync-runtime.sh'

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        base = Path(self._tmp.name)
        self.root = base / 'sim'
        sc = self.root / 'Library/Preferences/SystemConfiguration'
        sc.mkdir(parents=True)
        self.ni = sc / 'NetworkInterfaces.plist'
        self.write_ni({'Interfaces': [
            # A stale PianoNullEthernet claim on en0 and the built-in Wi-Fi sitting on en1.
            {'BSD Name': 'en0', 'IOBuiltin': True, 'IOInterfaceNamePrefix': 'en',
             'IOInterfaceType': 6, 'IOInterfaceUnit': 0,
             'IOMACAddress': bytes.fromhex('025049414e01'),
             'IOPathMatch': 'PciRoot(0x0)/PianoNullEthernet/en0',
             'SCNetworkInterfaceType': 'Ethernet'},
            {'BSD Name': 'en1', 'IOBuiltin': False, 'IOInterfaceNamePrefix': 'en',
             'IOInterfaceType': 6, 'IOInterfaceUnit': 1,
             'IOMACAddress': bytes.fromhex('02abcdef0102'),
             'IOClass': 'IO80211Interface',
             'IOPathMatch': 'PciRoot(0x0)/PianoWifiEthernet/en1',
             'SCNetworkInterfaceType': 'Ethernet'},
        ], 'Model': 'Mac17,11', '__VERSION__': 1})

    def write_ni(self, table):
        with open(self.ni, 'wb') as fh:
            plistlib.dump(table, fh, fmt=plistlib.FMT_BINARY)

    def read_ni(self):
        with open(self.ni, 'rb') as fh:
            return plistlib.load(fh)

    def test_standalone_install_fixes_wifi_en0(self):
        bin_dir = Path(self._tmp.name) / 'usr/local/bin'
        bin_dir.mkdir(parents=True)
        installed = bin_dir / 'piano-sync-runtime'
        installed.write_bytes(self.SCRIPT.read_bytes())
        installed.chmod(0o755)
        proc = subprocess.run([str(installed), '--root', str(self.root), '--apply', '--fix-wifi-en0'],
                              capture_output=True, text=True, timeout=120)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        interfaces = self.read_ni()['Interfaces']
        wifi = [i for i in interfaces if 'PianoWifiEthernet' in i.get('IOPathMatch', '')]
        self.assertEqual(len(wifi), 1)
        self.assertEqual(wifi[0]['BSD Name'], 'en0')
        self.assertEqual(wifi[0]['IOInterfaceUnit'], 0)
        # The stale en0 claimant is gone; nothing else drifted onto en0.
        self.assertEqual(sum(1 for i in interfaces if i.get('BSD Name') == 'en0'), 1)

    def test_repo_invocation_still_installs_the_base_files(self):
        proc = subprocess.run(['bash', str(self.SCRIPT), '--root', str(self.root), '--apply'],
                              capture_output=True, text=True, timeout=120)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertTrue((self.root / 'usr/local/libexec/piano-persist').is_file())
        self.assertTrue((self.root / 'Library/LaunchDaemons/org.piano.persist.plist').is_file())


class IdentityDefaults(unittest.TestCase):
    def setUp(self):
        self.gen = load_module('gen_identity_eco_test', ROOT / 'tools/gen-identity.py')
        self.nvv3 = load_module('nvv3_eco_test', ROOT / 'tooling/adt/nvv3.py')
        self.gates = load_module('check_kc_gates_eco_test', ROOT / 'tools/check-kc-gates.py')

    def test_adt_tool_defaults_to_the_273_table(self):
        source = (ROOT / 'tooling/adt/make-piano-adt.py').read_text()
        self.assertIn("DEVICE / 'configs/k273-adt.toml'", source)
        self.assertIn('--require-identity', source)
        self.assertTrue((ROOT / 'configs/k273-adt.toml').is_file())

    def test_gen_identity_feeds_a_crc_valid_nvv3_that_gate6a_accepts(self):
        with tempfile.TemporaryDirectory() as tmp:
            env_file = Path(tmp) / 'machine.env'
            with contextlib.redirect_stdout(io.StringIO()):  # gen-identity prints the fresh fields
                self.assertEqual(self.gen.main(['--env-file', str(env_file)]), 0)
            values = {}
            for line in env_file.read_text().splitlines():
                if '=' in line and not line.startswith('#'):
                    key, _, value = line.partition('=')
                    values[key.strip()] = value.strip()
            # The five fields gen-identity.py writes, straight into the bank builder.
            bank = self.nvv3.build(mlb=values['PIANO_MLB'], rom=bytes.fromhex(values['PIANO_ROM']))
            self.assertEqual(len(bank), 65536)
            variables = self.nvv3.variables(bank)  # CRC32-validated parse
            self.assertEqual(variables.get((EFI_GUID, 'MLB')), values['PIANO_MLB'].encode('ascii'))
            self.assertEqual(variables.get((EFI_GUID, 'ROM')), bytes.fromhex(values['PIANO_ROM']))
            # The same bank inside a 27.3 ADT passes Gate 6A's required-property checks.
            config = tomllib.loads((ROOT / 'configs/k273-adt.toml').read_text())
            fixups = config['adt']['chosen']['strings']['text-fixups']
            fixups_bytes = b''.join(x.encode('ascii') + b'\x00' for x in fixups)
            self.assertEqual(len(fixups_bytes), 465)
            ok, detail = self.gates.gate6a_adt_boot_properties(
                synth_273_adt(fixups_bytes, bank))
            self.assertTrue(ok, detail)


class SeedScriptEcosystem(unittest.TestCase):
    def setUp(self):
        self.script = (ROOT / 'tooling/userland/make-k273-data-seed-linux.sh').read_text()

    def test_disabled_plist_keeps_the_ecosystem_daemons(self):
        match = re.search(r"write_root\('private/var/db/com\.apple\.xpc\.launchd/disabled\.plist', "
                          r"\{(.*?)\}, 0o644\)", self.script, re.S)
        self.assertIsNotNone(match)
        block = match.group(1)
        for job in ('com.apple.fairplayd', 'com.apple.identityservicesd',
                    'com.apple.bluetoothd', 'com.apple.sharingd',
                    'com.apple.filesystems.fskitd'):
            self.assertNotIn(job, block)

    def test_seed_deploys_the_airdrop_line(self):
        self.assertIn('piano-airportd-kick', self.script)
        self.assertIn('piano-sync-runtime', self.script)
        # The compiled Wi-Fi units deploy only from explicitly supplied executables.
        for env in ('PIANO_WIFI_CONTROLS_BIN', 'PIANO_WIFI_SUPPLICANT_BIN', 'PIANO_WIFI_JOIN_BIN'):
            self.assertIn(env, self.script)

    def test_sudo_reexec_forwards_the_per_unit_env(self):
        # sudo's env_reset drops the PIANO_* inputs: the script canonicalises them before the
        # id -u branch and carries them across explicitly. Run the script's real normalisation
        # block in bash with relative paths: a directory and a file (the BINs) must both come
        # out as non-empty absolute paths -- feeding a file to `cd` used to wipe the variable.
        self.assertIn('SEED_PASSTHROUGH=(PIANO_REPO_ROOT PIANO_WIFI_CONTROLS_BIN '
                      'PIANO_WIFI_SUPPLICANT_BIN', self.script)
        for env in ('PIANO_THERMALD_BIN', 'PIANO_WIFI_JOIN_BIN'):
            self.assertIn(env, self.script)
        self.assertLess(self.script.index('SEED_PASSTHROUGH=('),
                        self.script.index('exec sudo "${SUDO_ENV[@]}"'))
        self.assertIn('SUDO_ENV+=("$_var=${!_var}")', self.script)
        block = self.script[self.script.index('SEED_PASSTHROUGH=('):
                            self.script.index('if [ "$(id -u)" -ne 0 ]; then')]
        with tempfile.TemporaryDirectory() as tmp:
            parent = Path(tmp)
            repo = parent / 'repo'
            (repo / 'tooling').mkdir(parents=True)
            bins = repo / 'bins'
            bins.mkdir()
            names = ('piano-wifi-controls', 'piano-wifi-supplicant', 'piano-thermald',
                     'piano-wifi-join')
            for name in names:
                (bins / name).write_text('#!/bin/sh\n')
            supplied = {'PIANO_REPO_ROOT': 'repo',
                        'PIANO_WIFI_CONTROLS_BIN': f'repo/bins/{names[0]}',
                        'PIANO_WIFI_SUPPLICANT_BIN': f'repo/bins/{names[1]}',
                        'PIANO_THERMALD_BIN': f'repo/bins/{names[2]}',
                        'PIANO_WIFI_JOIN_BIN': f'repo/bins/{names[3]}'}
            probe = (block + '\nfor _v in "${SEED_PASSTHROUGH[@]}"; do '
                     "printf '%s\\t%s\\n' \"$_v\" \"${!_v:-}\"; done\n")
            proc = subprocess.run(['bash', '-c', probe], cwd=str(parent),
                                  env=dict(os.environ, **supplied),
                                  capture_output=True, text=True, timeout=60)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertEqual(proc.stderr, '')
            got = dict(line.split('\t', 1) for line in proc.stdout.splitlines() if '\t' in line)
            self.assertEqual(set(got), set(supplied))
            expected = {'PIANO_REPO_ROOT': repo.resolve()}
            expected.update({var: (bins / name).resolve()
                             for var, name in zip(('PIANO_WIFI_CONTROLS_BIN',
                                                   'PIANO_WIFI_SUPPLICANT_BIN',
                                                   'PIANO_THERMALD_BIN',
                                                   'PIANO_WIFI_JOIN_BIN'), names)})
            for var, want in expected.items():
                value = got.get(var, '')
                self.assertTrue(value, f'{var} came out empty')
                self.assertTrue(Path(value).is_absolute(), f'{var} is not absolute: {value}')
                self.assertEqual(Path(value), want)

    def test_airportd_kick_exits_cleanly_without_the_join_helper(self):
        kick = (ROOT / 'tooling/userland/piano-airportd-kick/piano-airportd-kick.sh').read_text()
        guard = kick.index('if [ ! -f /Library/LaunchDaemons/com.unixnu.piano-wifi-join.plist ]; then')
        loop = kick.index('while [ "$i" -lt 30 ]; do')
        self.assertLess(guard, loop)
        segment = kick[guard:loop]
        self.assertIn('helper=absent', segment)
        self.assertIn('exit 0', segment)


class RuntimeSyncEnv(unittest.TestCase):
    def test_bt_runtime_dir_env_fallback(self):
        source = (ROOT / 'tooling/userland/sync-runtime.sh').read_text()
        self.assertIn('BT_RUNTIME_DIR=${PIANO_BT_RUNTIME_DIR:-}', source)


class DocsTruth(unittest.TestCase):
    def test_install_md_tells_the_identity_truth(self):
        text = (ROOT / 'docs/zh-CN/install.md').read_text()
        self.assertNotIn('没有 MLB', text)
        self.assertNotIn('不生成这两项', text)
        for needle in ('PIANO_SERIAL', 'PIANO_MLB', 'PIANO_ROM', 'PIANO_MAC_PREFIX',
                       'PIANO_PLATFORM_UUID', 'NVV3', 'make-piano-adt.py'):
            self.assertIn(needle, text)

    def test_build_guide_carries_the_end_to_end_chain(self):
        text = (ROOT / 'docs/BUILD-GUIDE.md').read_text()
        for needle in ('--profile configs/profiles/piano-120hz-v2.toml',
                       '--identity configs/k273-adt.toml',
                       'gen-identity.py',
                       '--fix-wifi-en0'):
            self.assertIn(needle, text)



class UsbHostDefaultBuildWiring(unittest.TestCase):
    def test_k273_image_defaults_to_usbhost_a2_and_routes_ir0(self):
        k273_img = (ROOT / 'tooling/k273/build-k273-image.sh').read_text()
        self.assertIn('PIANO_KEXT_PROFILE=${PIANO_KEXT_PROFILE:-usbhost-a2}', k273_img)
        native_img = (ROOT / 'tooling/k27/build-native-image.sh').read_text()
        self.assertIn("''|none) ;;", native_img)
        self.assertIn('xhci-abi.py" route-ir0', native_img)
        self.assertIn('gen-xhci-abi.py', native_img)
        xhci_sh = (ROOT / 'tooling/k27/build-native-piano-xhcihost.sh').read_text()
        self.assertIn('gen-xhci-abi.py', xhci_sh)
        self.assertTrue((ROOT / 'tooling/k27/gen-xhci-abi.py').is_file())


class FirmwareBdsSkipEspLoader(unittest.TestCase):
    def test_patch_0003_and_bds_guid_gate(self):
        patch = (ROOT / 'firmware/patches/0003-pianoPkg-bds-unixnu-skip-esp-loader.patch').read_text()
        self.assertIn('DeviceBootManager.c', patch)
        self.assertIn('-  StartEspLoader ();', patch)
        self.assertIn('-  StartFvApp (&mAndroidBootFileGuid, L"Android");', patch)
        build_fd = (ROOT / 'tooling/firmware/build-fd.sh').read_text()
        self.assertIn('BdsDxe.efi', build_fd)
        self.assertIn('28732ac11ff8d211ba4b00a0c93ec93b', build_fd)
        self.assertIn('4e1a6c2f3d8b574ca1e96d0b7f3c5a21', build_fd)

if __name__ == '__main__':
    unittest.main()
