#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The per-machine identity chain and the Wi-Fi en0 takeover: the profile token, gen-identity.py's
five fields, the 'NVV3' bank builder, make-piano-adt.py's identity overrides and NVRAM injection,
and sync-runtime.sh --fix-wifi-en0 on the real macOS NetworkInterfaces.plist schema in a temp --root."""

from __future__ import annotations

import importlib.util
import hashlib
import os
import plistlib
import re
import stat
import struct
import subprocess
import sys
import tempfile
import types
import unittest
from unittest import mock
import uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
try:
    import tomllib
except ModuleNotFoundError:
    from pip._vendor import tomli as tomllib

# The repo's existing serial contract (tools/tests/test_repro_tools.py enforces the same alphabet).
SERIAL_RE = re.compile(r'^[CDFGHJKLMNPQRTVWXY0123456789]{10}$')
CROCKFORD = frozenset('0123456789ABCDEFGHJKMNPQRSTVWXYZ')
# Synthetic, clearly-not-a-machine values: 17 Crockford characters and a 6-byte locally-administered
# unicast MAC (the ROM the generator produces is prefix + two random bytes).
SYNTHETIC_MLB = '0123456789ABCDEFG'
SYNTHETIC_ROM = bytes.fromhex('02abcdef0102')
SYNTHETIC_LBA = '130000000'
# The GUID XNU publishes 4D1EDE05-...:{MLB,ROM} under (IONVRAMV3Handler unserializeVariables).
EFI_GUID = str(uuid.UUID('4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14')).upper()


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


class ProfileEn0Tests(unittest.TestCase):
    def test_profile_en0_takeover_token_and_budgets(self):
        profile = ROOT / 'configs/profiles/piano-120hz-v2.toml'
        raw = profile.read_text()
        values = tomllib.loads(raw)
        # piano-wifi-en0=1 arms PianoWifiEthernet's built-in en0 takeover (PianoNullEthernet stands
        # down); piano-wifi-en0-name=0 keeps the pre-registration naming off so IONetworkStack assigns
        # en0 itself (a preassigned name leaves IOInterfaceState stuck at 0, Wi-Fi forced Off).
        self.assertIn('piano-wifi-en0=1', values['args'])
        self.assertIn('piano-wifi-en0-name=0', values['args'])
        # The composed loader line and the merged boot-args stay inside their budgets.
        helper = load_module('profile_args_en0_test', ROOT / 'tooling/adt/profile_args.py')
        builder = load_module('ram_builder_en0_test', ROOT / 'tooling/bootimg/build-ram-images.py')
        boot = load_module('boot_args_en0_test', ROOT / 'tooling/adt/boot_args.py')
        args = helper.load_profile(profile, {'PIANO_DATA_STORE_LBA': SYNTHETIC_LBA})
        self.assertIn('piano-wifi-en0=1', args)
        base = builder.deny_exec(helper.merge_args(args, []), (), [])
        base = [x for x in base if x.split('=', 1)[0] != 'data-persist'] + ['data-persist=2',
                                                                            'droidvm-utc=20261220120000']
        one, smp, tail = builder.boot_entry_args(boot, base)
        self.assertLessEqual(len(one.encode()), 1008)
        self.assertLessEqual(len(smp.encode()), 1008)
        merged_bytes = len(smp.encode()) + (1 + len(' '.join(tail).encode()) if tail else 0)
        self.assertLessEqual(merged_bytes, 4095)
        names = [x.split('=', 1)[0] for x in base]
        self.assertEqual(len(names), len(set(names)))

    def test_wifi_ethernet_defaults_en0_name_off(self):
        # The real-machine bug: a default-on preassignment writes "BSD Name"="en0" before
        # IONetworkStack registers the interface, leaving IOInterfaceState stuck at 0 and the
        # interface missing from ifconfig -l with Wi-Fi forced Off.
        text = (ROOT / 'drivers/PianoWifi/PianoWifiEthernet.cpp').read_text()
        self.assertIn('uint32_t en0Name = 0;', text)
        self.assertNotIn('uint32_t en0Name = 1;', text)
        self.assertIn('PE_parse_boot_argn("piano-wifi-en0-name"', text)


class GenIdentityTests(unittest.TestCase):
    def setUp(self):
        self.gen = load_module('gen_identity_en0_test', ROOT / 'tools/gen-identity.py')

    def test_new_identity_has_all_five_valid_fields(self):
        ident = self.gen.new_identity()
        self.assertEqual(sorted(ident), sorted(self.gen.KEYS))
        self.assertTrue(SERIAL_RE.match(ident['PIANO_SERIAL']), ident['PIANO_SERIAL'])
        self.assertEqual(len(ident['PIANO_MLB']), 17)
        self.assertTrue(set(ident['PIANO_MLB']) <= CROCKFORD, ident['PIANO_MLB'])
        rom = ident['PIANO_ROM']
        self.assertEqual(len(rom), 12)
        self.assertTrue(re.match(r'^[0-9a-f]{12}$', rom), rom)
        raw = bytes.fromhex(rom)
        self.assertEqual(len(raw), 6)
        self.assertFalse(raw[0] & 1)          # unicast
        self.assertTrue(raw[0] & 0x02)        # locally administered
        prefix = ident['PIANO_MAC_PREFIX']
        self.assertTrue(re.match(r'^[0-9a-f]{2}(:[0-9a-f]{2}){3}$', prefix), prefix)
        self.assertTrue(rom.startswith(prefix.replace(':', '')))   # ROM = prefix + 2 random bytes
        parsed = uuid.UUID(ident['PIANO_PLATFORM_UUID'])
        self.assertEqual(parsed.version, 4)
        self.assertEqual(ident['PIANO_PLATFORM_UUID'], ident['PIANO_PLATFORM_UUID'].upper())

    def test_print_writes_and_force_flow(self):
        with tempfile.TemporaryDirectory() as tmp:
            env = Path(tmp) / 'machine.env'
            rc = self.gen.main(['--print', '--env-file', str(env)])
            self.assertEqual(rc, 0)
            self.assertFalse(env.exists())
            rc = self.gen.main(['--env-file', str(env)])
            self.assertEqual(rc, 0)
            text = env.read_text()
            for key in self.gen.KEYS:
                self.assertIsNotNone(re.search(rf'^{key}=\S+$', text, re.MULTILINE), text)
            self.assertEqual(stat.S_IMODE(env.stat().st_mode), 0o600)
            # An existing identity is kept unless --force.
            self.assertEqual(self.gen.main(['--env-file', str(env)]), 1)
            after = env.read_text()
            self.assertEqual(self.gen.main(['--env-file', str(env), '--force']), 0)
            self.assertNotEqual(env.read_text(), after)
            self.assertEqual(stat.S_IMODE(env.stat().st_mode), 0o600)

    def test_custom_three_codes_and_validation(self):
        with tempfile.TemporaryDirectory() as tmp:
            env = Path(tmp) / 'machine.env'
            rom_colon = ':'.join(('02', 'AA', 'BB', 'CC', 'DD', 'EE'))
            rom_mcast = ':'.join(('03', 'aa', 'bb', 'cc', 'dd', 'ee'))
            rom_dash = '-'.join(('02', '11', '22', '33', '44', '55'))
            rc = self.gen.main([
                '--env-file', str(env),
                '--serial', 'dvmtest12345',
                '--mlb', '0000000000000000a',
                '--rom', rom_colon,
                '--uuid', '11111111-2222-4333-8444-555555555555',
            ])
            self.assertEqual(rc, 0)
            text = env.read_text()
            self.assertIn('PIANO_SERIAL=DVMTEST12345\n', text)
            self.assertIn('PIANO_MLB=0000000000000000A\n', text)
            self.assertIn('PIANO_ROM=02aabbccddee\n', text)
            self.assertIn('PIANO_MAC_PREFIX=02:aa:bb:cc\n', text)
            self.assertIn('PIANO_PLATFORM_UUID=11111111-2222-4333-8444-555555555555\n', text)
            self.assertEqual(stat.S_IMODE(env.stat().st_mode), 0o600)
            # Invalid multicast ROM, empty CLI overrides, and bad lengths must fail with exit code 2.
            self.assertEqual(self.gen.main(['--print', '--rom', rom_mcast]), 2)
            self.assertEqual(self.gen.main(['--print', '--mlb', 'SHORT']), 2)
            self.assertEqual(self.gen.main(['--print', '--serial', 'BAD']), 2)
            self.assertEqual(self.gen.main(['--print', '--serial', '']), 2)
            self.assertEqual(self.gen.main(['--print', '--mlb', '   ']), 2)
            # Interactive mode accepts custom values and falls back to generated defaults on blank input.
            env2 = Path(tmp) / 'machine-interactive.env'
            answers = iter(['DVMINTER1234', '', rom_dash, ''])
            with mock.patch('builtins.input', side_effect=lambda _prompt: next(answers)):
                self.assertEqual(self.gen.main(['--env-file', str(env2), '--interactive']), 0)
            text2 = env2.read_text()
            self.assertIn('PIANO_SERIAL=DVMINTER1234\n', text2)
            self.assertIn('PIANO_ROM=021122334455\n', text2)
            self.assertIn('PIANO_MAC_PREFIX=02:11:22:33\n', text2)
            self.assertRegex(text2, r'(?m)^PIANO_MLB=[0-9A-Z]{17}$')


class Nvv3Tests(unittest.TestCase):
    def setUp(self):
        self.nvv3 = load_module('nvv3_test', ROOT / 'tooling/adt/nvv3.py')

    def test_build_round_trip(self):
        bank = self.nvv3.build(mlb=SYNTHETIC_MLB, rom=SYNTHETIC_ROM)
        self.assertEqual(len(bank), 0x10000)
        self.assertEqual(bank[:4], b'3VVN')
        info = self.nvv3.parse(bank)
        self.assertEqual(info['size'], 0x10000)
        self.assertEqual(len(info['entries']), 2)
        variables = self.nvv3.variables(bank)
        self.assertEqual(variables[(EFI_GUID, 'MLB')], SYNTHETIC_MLB.encode('ascii'))
        self.assertEqual(variables[(EFI_GUID, 'ROM')], SYNTHETIC_ROM)

    def test_single_variable_banks(self):
        self.assertEqual(len(self.nvv3.variables(self.nvv3.build(mlb=SYNTHETIC_MLB))), 1)
        self.assertEqual(len(self.nvv3.variables(self.nvv3.build(rom=SYNTHETIC_ROM))), 1)
        self.assertEqual(len(self.nvv3.variables(self.nvv3.build())), 0)
        with self.assertRaises(self.nvv3.Nvv3Error):
            self.nvv3.build(rom=SYNTHETIC_ROM[:4])          # the ROM must be exactly 6 bytes
        with self.assertRaises(self.nvv3.Nvv3Error):
            self.nvv3.build(rom=SYNTHETIC_ROM + b'\x00')

    def test_crc_corruption_is_caught(self):
        bank = bytearray(self.nvv3.build(mlb=SYNTHETIC_MLB, rom=SYNTHETIC_ROM))
        entry = self.nvv3.parse(bytes(bank))['entries'][0]
        bank[entry['offset'] + self.nvv3.VAR_HDR_BYTES + len('MLB') + 1] ^= 0x01
        with self.assertRaises(self.nvv3.Nvv3Error):
            self.nvv3.parse(bytes(bank))

    def test_reference_packer_byte_parity(self):
        reference = ROOT / 'docs/archive/apple-ecosystem/platform-identity/piano_identity_gen.py'
        if not reference.exists():
            self.skipTest('the reference packer is not in this tree')
        pig = load_module('piano_identity_gen_parity_test', reference)
        self.assertEqual(pig.v3_pack_identity(mlb=SYNTHETIC_MLB, wifi_mac=SYNTHETIC_ROM),
                         self.nvv3.build(mlb=SYNTHETIC_MLB, rom=SYNTHETIC_ROM))
        self.assertEqual(pig.v3_pack_empty(), self.nvv3.empty())


class MakePianoAdtIdentityTests(unittest.TestCase):
    def setUp(self):
        self.mod = load_module('make_piano_adt_identity_test', ROOT / 'tooling/adt/make-piano-adt.py')
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        # Isolate the config/machine.env auto-detection from the real tree and the shell.
        self.mod.DEVICE = Path(self._tmp.name)
        self.boot = load_module('boot_args_identity_test', ROOT / 'tooling/adt/boot_args.py')

    def args(self, machine_env=None, soc_name=None):
        return types.SimpleNamespace(machine_env=machine_env, soc_name=soc_name)

    def test_environment_only_values(self):
        serial, mlb, rom, soc, prefix = self.mod.identity_values(
            self.args(),
            environ={'PIANO_SERIAL': 'ABCD123456', 'PIANO_MLB': SYNTHETIC_MLB,
                    'PIANO_ROM': SYNTHETIC_ROM.hex(), 'PIANO_MAC_PREFIX': '02:ab:cd:ef'})
        self.assertEqual(serial, 'ABCD123456')
        self.assertEqual(mlb, SYNTHETIC_MLB)
        self.assertEqual(rom, SYNTHETIC_ROM)
        self.assertEqual(prefix, bytes.fromhex('02abcdef'))
        self.assertIsNone(soc)

    def test_file_values_with_environment_override(self):
        env_file = Path(self._tmp.name) / 'machine.env'
        env_file.write_text(f'# a comment\nPIANO_SERIAL=ZZZZZZZZZZ\nPIANO_MLB={SYNTHETIC_MLB}\n'
                            f'PIANO_ROM={SYNTHETIC_ROM.hex()}\nPIANO_MAC_PREFIX=02:ab:cd:ef\n')
        values = self.mod.read_machine_env(env_file)
        self.assertEqual(values['PIANO_SERIAL'], 'ZZZZZZZZZZ')
        serial, mlb, rom, _soc, _prefix = self.mod.identity_values(
            self.args(machine_env=env_file),
            environ={'PIANO_SERIAL': 'ABCD123456'})
        self.assertEqual(serial, 'ABCD123456')          # the exported variable wins
        self.assertEqual(mlb, SYNTHETIC_MLB)            # the file keeps the rest
        self.assertEqual(rom, SYNTHETIC_ROM)

    def test_machine_env_strips_one_matching_quote_pair(self):
        env_file = Path(self._tmp.name) / 'machine-quoted.env'
        env_file.write_text('PIANO_SERIAL="ABCD123456"\n'
                            "PIANO_MLB='0123456789ABCDEFG'\n"
                            'PIANO_ROM=02abcdef0102\n'
                            'PIANO_MAC_PREFIX="02:ab:cd:ef\n'
                            'PIANO_SOC_NAME=""\n')
        values = self.mod.read_machine_env(env_file)
        self.assertEqual(values['PIANO_SERIAL'], 'ABCD123456')        # one matching pair stripped
        self.assertEqual(values['PIANO_MLB'], '0123456789ABCDEFG')    # single quotes too
        self.assertEqual(values['PIANO_ROM'], '02abcdef0102')         # unquoted stays verbatim
        self.assertEqual(values['PIANO_MAC_PREFIX'], '"02:ab:cd:ef')  # unclosed quote stays
        self.assertEqual(values['PIANO_SOC_NAME'], '')                # empty pair -> empty

    def test_soc_name_priority_chain(self):
        # --soc-name > the exported PIANO_SOC_NAME > the identity file's PIANO_SOC_NAME > the toml default (None).
        env_file = Path(self._tmp.name) / 'machine.env'
        env_file.write_text(f'PIANO_MLB={SYNTHETIC_MLB}\nPIANO_SOC_NAME=SOC-FROM-FILE\n')
        _s, _m, _r, soc, _p = self.mod.identity_values(self.args(machine_env=env_file), environ={})
        self.assertEqual(soc, 'SOC-FROM-FILE')                       # the file's own value is read
        _s, _m, _r, soc, _p = self.mod.identity_values(self.args(machine_env=env_file),
                                                       environ={'PIANO_SOC_NAME': 'SOC-FROM-ENV'})
        self.assertEqual(soc, 'SOC-FROM-ENV')                        # the exported variable wins
        _s, _m, _r, soc, _p = self.mod.identity_values(self.args(machine_env=env_file, soc_name='SOC-FROM-FLAG'),
                                                       environ={'PIANO_SOC_NAME': 'SOC-FROM-ENV'})
        self.assertEqual(soc, 'SOC-FROM-FLAG')                       # the flag wins
        bare = Path(self._tmp.name) / 'machine-bare.env'
        bare.write_text(f'PIANO_MLB={SYNTHETIC_MLB}\n')
        _s, _m, _r, soc, _p = self.mod.identity_values(self.args(machine_env=bare), environ={})
        self.assertIsNone(soc)                                      # nothing set: the toml default stays

    def test_default_machine_env_auto_detection(self):
        config_dir = Path(self._tmp.name) / 'config'
        config_dir.mkdir()
        (config_dir / 'machine.env').write_text(f'PIANO_MLB={SYNTHETIC_MLB}\n')
        serial, mlb, _rom, _soc, _prefix = self.mod.identity_values(self.args(), environ={})
        self.assertIsNone(serial)
        self.assertEqual(mlb, SYNTHETIC_MLB)

    def test_invalid_values_are_refused(self):
        with self.assertRaises(SystemExit):
            self.mod.identity_values(self.args(), environ={'PIANO_SERIAL': 'SHORT123'})       # 8 chars
        with self.assertRaises(SystemExit):
            self.mod.identity_values(self.args(), environ={'PIANO_MLB': 'TOO_SHORT_MLB'})     # 13 chars
        with self.assertRaises(SystemExit):
            self.mod.identity_values(self.args(), environ={'PIANO_MLB': '0123456789abcdefg'})  # lowercase
        with self.assertRaises(SystemExit):
            self.mod.identity_values(self.args(), environ={'PIANO_ROM': '02ABCDEF0102'})      # uppercase hex
        with self.assertRaises(SystemExit):
            self.mod.identity_values(self.args(), environ={'PIANO_ROM': '01abcdef0102'})      # multicast bit
        with self.assertRaises(SystemExit):
            self.mod.identity_values(self.args(), environ={'PIANO_ROM': '02abcdef0102',
                                                           'PIANO_MAC_PREFIX': 'ff:ff:ff:ff'})  # prefix disagreement
        with self.assertRaises(SystemExit):
            self.mod.identity_values(self.args(machine_env=Path(self._tmp.name) / 'missing.env'), environ={})

    def test_apply_identity_overrides(self):
        config = {'adt': {'root': {'string': {'serial-number': 'DVMPIANO001', 'model': 'Mac17,11'}},
                          'chosen': {'string': {'osenvironment': 'main'}},
                          'product': {'string': {'product-soc-name': 'Snapdragon 8 Elite'}}}}
        self.mod.apply_identity(config)
        self.assertEqual(config['adt']['root']['string']['serial-number'], 'DVMPIANO001')
        self.mod.apply_identity(config, serial='ABCD123456', mlb=SYNTHETIC_MLB, rom=SYNTHETIC_ROM,
                                soc='Test SoC')
        root = config['adt']['root']['string']
        self.assertEqual(root['serial-number'], 'ABCD123456')
        self.assertEqual(root['mlb-serial-number'], SYNTHETIC_MLB)
        self.assertEqual(root['model'], 'Mac17,11')
        self.assertEqual(config['adt']['chosen']['bytes']['mac-address-wifi0'], SYNTHETIC_ROM.hex())
        self.assertEqual(config['adt']['product']['string']['product-soc-name'], 'Test SoC')
        self.assertEqual(config['adt']['chosen']['string']['osenvironment'], 'main')

    def test_inject_nvram_replaces_the_chrp_proxy(self):
        def prop(name, value):
            return [name, len(value), value, None]

        chosen = [prop('name', b'chosen\0'),
                  prop('nvram-bank-size', struct.pack('<I', 8192)),
                  prop('nvram-bank-count', struct.pack('<I', 1)),
                  prop('nvram-current-bank', struct.pack('<I', 0)),
                  prop('nvram-proxy-data', b'\x70' + bytes(15))]
        tree = self.boot.serialize([[], [[chosen, []]]])
        out = self.mod.inject_nvram(tree, mlb=SYNTHETIC_MLB, rom=SYNTHETIC_ROM)
        root = self.boot.load(out)
        chosen_node = self.boot.chosen(root)
        props = {p[0]: p[2] for p in chosen_node[0]}
        self.assertEqual(props['nvram-bank-size'], struct.pack('<I', 0x10000))
        self.assertEqual(props['nvram-bank-count'], struct.pack('<I', 1))
        self.assertEqual(props['nvram-current-bank'], struct.pack('<I', 0))
        self.assertEqual(len(props['nvram-proxy-data']), 0x10000)
        self.assertEqual(props['nvram-proxy-data'][:4], b'3VVN')
        self.assertEqual(props['nvram-raw'], struct.pack('<I', 0))
        nvv3 = load_module('nvv3_inject_test', ROOT / 'tooling/adt/nvv3.py')
        variables = nvv3.variables(props['nvram-proxy-data'])
        self.assertEqual(variables[(EFI_GUID, 'MLB')], SYNTHETIC_MLB.encode('ascii'))
        self.assertEqual(variables[(EFI_GUID, 'ROM')], SYNTHETIC_ROM)

    def test_inject_nvram_rom_only(self):
        def prop(name, value):
            return [name, len(value), value, None]

        chosen = [prop('name', b'chosen\0'), prop('nvram-bank-size', struct.pack('<I', 8192)),
                  prop('nvram-proxy-data', b'\x70' + bytes(15))]
        tree = self.boot.serialize([[], [[chosen, []]]])
        out = self.mod.inject_nvram(tree, rom=SYNTHETIC_ROM)
        props = {p[0]: p[2] for p in self.boot.chosen(self.boot.load(out))[0]}
        nvv3 = load_module('nvv3_inject_rom_test', ROOT / 'tooling/adt/nvv3.py')
        variables = nvv3.variables(props['nvram-proxy-data'])
        self.assertEqual(list(variables), [(EFI_GUID, 'ROM')])

    def test_finalize_adt_identity_bytes_32b_serial_16b_udid_and_dual_bt(self):
        config = {
            'payload': {'adt': {'chip_id': '6050'}},
            'adt': {
                'root': {'string': {'serial-number': 'ABCD123456', 'model': 'Mac17,11'}},
                'chosen': {'bytes': {'unique-device-id': '00' * 16}},
            },
        }
        bt_mac = bytes.fromhex('021122334455')
        self.mod.finalize_adt_identity_bytes(
            config, unique_chip_id='47554e5941480001', bt_addr=bt_mac)
        self.assertNotIn('serial-number', config['adt']['root']['string'])
        serial_bytes = bytes.fromhex(config['adt']['root']['bytes']['serial-number'])
        self.assertEqual(len(serial_bytes), 32)
        self.assertEqual(serial_bytes, b'ABCD123456' + b'\x00' * 22)
        self.assertEqual(serial_bytes.split(b'\x00', 1)[0], b'ABCD123456')

        udid_bytes = bytes.fromhex(config['adt']['chosen']['bytes']['unique-device-id'])
        expected_udid = hashlib.sha256(
            b'piano-fairplay-udid-v1' + struct.pack('<IQ', 0x6050, 0x47554e5941480001)
        ).digest()[:16]
        self.assertEqual(len(udid_bytes), 16)
        self.assertEqual(udid_bytes, expected_udid)
        self.assertNotEqual(udid_bytes, bytes(16))
        self.assertEqual(bytes.fromhex(config['adt']['chosen']['bytes']['mac-address-bluetooth0']),
                         bt_mac)

    def test_unique_device_id_override_priority_and_redaction(self):
        env_file = Path(self._tmp.name) / 'machine.env'
        file_hex = '112233445566778899aabbccddeeff00'
        env_hex = 'aabbccddeeff00112233445566778899'
        flag_hex = 'fedcba9876543210fedcba9876543210'
        env_file.write_text(f'PIANO_UNIQUE_DEVICE_ID={file_hex}\n')

        ns_file = types.SimpleNamespace(machine_env=env_file, unique_device_id=None)
        self.assertEqual(self.mod.unique_device_id_override(ns_file, environ={}),
                         bytes.fromhex(file_hex))
        self.assertEqual(self.mod.unique_device_id_override(
            ns_file, environ={'PIANO_UNIQUE_DEVICE_ID': env_hex}), bytes.fromhex(env_hex))
        ns_flag = types.SimpleNamespace(machine_env=env_file, unique_device_id=flag_hex)
        self.assertEqual(self.mod.unique_device_id_override(
            ns_flag, environ={'PIANO_UNIQUE_DEVICE_ID': env_hex}), bytes.fromhex(flag_hex))

        # Invalid or all-zero overrides must fail closed without echoing private input.
        ns_none = types.SimpleNamespace(machine_env=None, unique_device_id=None)
        for bad in ('SEKRIT-BAD-UDID-VALUE', '00' * 16):
            with self.assertRaises(SystemExit) as ctx:
                self.mod.unique_device_id_override(
                    ns_none, environ={'PIANO_UNIQUE_DEVICE_ID': bad})
            self.assertNotIn('SEKRIT', str(ctx.exception))


class SyncRuntimeEn0Tests(unittest.TestCase):
    """--fix-wifi-en0 against the REAL macOS NetworkInterfaces.plist schema (a top-level dict
    whose "Interfaces" list sits next to "Model"/"__VERSION__", per the desk-dev capture) and the
    preferences.plist NetworkServices DeviceName follow-through."""

    SCRIPT = ROOT / 'tooling/userland/sync-runtime.sh'
    NI_RELPATH = 'Library/Preferences/SystemConfiguration/NetworkInterfaces.plist'
    PREFS_RELPATH = 'Library/Preferences/SystemConfiguration/preferences.plist'

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.root = Path(self._tmp.name)
        sc = self.root / 'Library/Preferences/SystemConfiguration'
        sc.mkdir(parents=True)
        self.ni = sc / 'NetworkInterfaces.plist'
        self.prefs = sc / 'preferences.plist'

    # Synthetic entries in the real capture's shape (the Ethernet-side placeholder MACs are the
    # published 02:50:49:41:4e:0N values, never a machine's real ones).
    @staticmethod
    def null_en0():
        return {'BSD Name': 'en0', 'IOBuiltin': True, 'IOInterfaceNamePrefix': 'en',
                'IOInterfaceType': 6, 'IOInterfaceUnit': 0,
                'IOMACAddress': bytes.fromhex('025049414e01'),
                'IOPathMatch': 'PciRoot(0x0)/PianoNullEthernet/en0',
                'SCNetworkInterfaceType': 'Ethernet'}

    @staticmethod
    def usbnet_en1():
        return {'BSD Name': 'en1', 'IOBuiltin': False, 'IOInterfaceNamePrefix': 'en',
                'IOInterfaceType': 6, 'IOInterfaceUnit': 1,
                'IOMACAddress': bytes.fromhex('025049414e02'),
                'IOPathMatch': 'PciRoot(0x0)/PianoUsbNet/en1',
                'SCNetworkInterfaceType': 'Ethernet'}

    @staticmethod
    def wifi_ieee80211(unit, bsd):
        return {'BSD Name': bsd, 'IOBuiltin': False, 'IOInterfaceNamePrefix': 'en',
                'IOInterfaceType': 6, 'IOInterfaceUnit': unit,
                'IOMACAddress': bytes.fromhex('02abcdef0102'),
                'IOClass': 'IO80211Interface',
                'IOPathMatch': 'PciRoot(0x0)/PianoWifiEthernet/' + bsd,
                'SCNetworkInterfaceType': 'Ethernet'}

    @staticmethod
    def wifi_ethernet_backed(unit, bsd):
        # ETHER-BACKED PianoWifiEthernet: no '80211' string anywhere -- 'pianowifi' inside the
        # IOPathMatch is the only marker, and it must still match.
        return {'BSD Name': bsd, 'IOBuiltin': False, 'IOInterfaceNamePrefix': 'en',
                'IOInterfaceType': 6, 'IOInterfaceUnit': unit,
                'IOMACAddress': bytes.fromhex('02abcdef0102'),
                'IOPathMatch': 'PciRoot(0x0)/PianoWifiEthernet/' + bsd,
                'SCNetworkInterfaceType': 'Ethernet'}

    @staticmethod
    def bridge0():
        return {'BSD Name': 'bridge0', 'IOInterfaceNamePrefix': 'bridge',
                'IOInterfaceUnit': 0, 'SCNetworkInterfaceType': 'Bridge'}

    def table(self, interfaces):
        return {'Interfaces': interfaces, 'Model': 'Mac17,11', '__VERSION__': 1}

    def write_ni(self, table, fmt=plistlib.FMT_XML):
        with open(self.ni, 'wb') as fh:
            plistlib.dump(table, fh, fmt=fmt)
        self.digest_before = self.digest()

    def write_prefs(self, services):
        with open(self.prefs, 'wb') as fh:
            plistlib.dump({'NetworkServices': services}, fh)

    def read_ni(self):
        with open(self.ni, 'rb') as fh:
            return plistlib.load(fh)

    def read_prefs(self):
        with open(self.prefs, 'rb') as fh:
            return plistlib.load(fh)

    def run_sync(self, *extra):
        return subprocess.run(['bash', str(self.SCRIPT), '--root', str(self.root), *extra],
                              capture_output=True, text=True, timeout=120)

    def digest(self):
        return hashlib.sha256(self.ni.read_bytes()).hexdigest()

    def test_stale_null_ethernet_and_wifi_en1(self):
        self.write_ni(self.table([self.null_en0(), self.wifi_ieee80211(1, 'en1'), self.bridge0()]))
        dry = self.run_sync('--fix-wifi-en0')
        self.assertEqual(dry.returncode, 0, dry.stderr)
        self.assertIn('would fix:', dry.stdout)
        self.assertIn('stale en0 claimant Ethernet on en0', dry.stdout)
        self.assertIn('remapped the active Wi-Fi en1 to en0', dry.stdout)
        self.assertEqual(self.digest(), self.digest_before)          # dry-run touches nothing
        applied = self.run_sync('--fix-wifi-en0', '--apply')
        self.assertEqual(applied.returncode, 0, applied.stderr)
        self.assertIn('fixed:', applied.stdout)
        fixed = self.read_ni()
        self.assertEqual(fixed['Model'], 'Mac17,11')                 # top-level keys preserved
        self.assertEqual(fixed['__VERSION__'], 1)
        self.assertEqual(len(fixed['Interfaces']), 2)                # bridge0 kept, stale en0 gone
        wifi = next(e for e in fixed['Interfaces'] if e.get('IOClass') == 'IO80211Interface')
        self.assertEqual(wifi['BSD Name'], 'en0')
        self.assertEqual(wifi['IOInterfaceUnit'], 0)
        self.assertEqual(wifi['IOInterfaceNamePrefix'], 'en')
        self.assertTrue(wifi['IOBuiltin'])
        self.assertEqual(wifi['IOPathMatch'], 'PciRoot(0x0)/PianoWifiEthernet/en0')
        self.assertEqual(wifi['IOMACAddress'], bytes.fromhex('02abcdef0102'))  # data values survive
        backups = list((self.root / 'private/var/db/piano-userland/backups').glob('*/NetworkInterfaces.plist'))
        self.assertEqual(len(backups), 1)

    def test_ethernet_backed_wifi_matches_pianowifi_only(self):
        self.write_ni(self.table([self.null_en0(), self.wifi_ethernet_backed(1, 'en1')]))
        applied = self.run_sync('--fix-wifi-en0', '--apply')
        self.assertEqual(applied.returncode, 0, applied.stderr)
        fixed = self.read_ni()
        self.assertEqual(len(fixed['Interfaces']), 1)
        self.assertEqual(fixed['Interfaces'][0]['BSD Name'], 'en0')
        self.assertEqual(fixed['Interfaces'][0]['IOPathMatch'], 'PciRoot(0x0)/PianoWifiEthernet/en0')

    def test_usbnet_holds_en1_wifi_lands_on_en2(self):
        self.write_ni(self.table([self.null_en0(), self.usbnet_en1(),
                                  self.wifi_ieee80211(2, 'en2'), self.bridge0()]))
        applied = self.run_sync('--fix-wifi-en0', '--apply')
        self.assertEqual(applied.returncode, 0, applied.stderr)
        self.assertIn('remapped the active Wi-Fi en2 to en0', applied.stdout)
        fixed = self.read_ni()
        entries = {(e.get('BSD Name'), e.get('IOInterfaceUnit')) for e in fixed['Interfaces']}
        self.assertIn(('en0', 0), entries)                          # the remapped Wi-Fi
        self.assertIn(('en1', 1), entries)                          # PianoUsbNet kept on en1
        self.assertIn(('bridge0', 0), entries)                      # bridge0 kept
        self.assertNotIn(('en2', 2), entries)
        wifi = next(e for e in fixed['Interfaces'] if e.get('IOClass') == 'IO80211Interface')
        self.assertEqual(wifi['IOPathMatch'], 'PciRoot(0x0)/PianoWifiEthernet/en0')

    def test_binary_plist_round_trip(self):
        self.write_ni(self.table([self.null_en0(), self.wifi_ieee80211(1, 'en1')]),
                      fmt=plistlib.FMT_BINARY)
        self.assertTrue(self.ni.read_bytes().startswith(b'bplist00'))
        applied = self.run_sync('--fix-wifi-en0', '--apply')
        self.assertEqual(applied.returncode, 0, applied.stderr)
        self.assertTrue(self.ni.read_bytes().startswith(b'bplist00'))   # format preserved
        fixed = self.read_ni()
        self.assertEqual(len(fixed['Interfaces']), 1)
        self.assertEqual(fixed['Interfaces'][0]['BSD Name'], 'en0')
        self.assertEqual(fixed['Model'], 'Mac17,11')

    def test_already_en0_drops_leftover_non_wifi_duplicate(self):
        wifi = self.wifi_ieee80211(0, 'en0')
        wifi['IOBuiltin'] = True
        self.write_ni(self.table([wifi, self.null_en0()]))
        applied = self.run_sync('--fix-wifi-en0', '--apply')
        self.assertEqual(applied.returncode, 0, applied.stderr)
        self.assertIn('dropped the stale non-Wi-Fi en0 duplicate Ethernet on en0', applied.stdout)
        fixed = self.read_ni()
        self.assertEqual(len(fixed['Interfaces']), 1)
        self.assertEqual(fixed['Interfaces'][0]['IOClass'], 'IO80211Interface')

    def test_preferences_devicename_follows_the_remap(self):
        self.write_ni(self.table([self.null_en0(), self.wifi_ieee80211(1, 'en1')]))
        self.write_prefs({'Wi-Fi': {'Interface': {'DeviceName': 'en1'}},
                          'Ethernet': {'Interface': {'DeviceName': 'en0'}}})
        applied = self.run_sync('--fix-wifi-en0', '--apply')
        self.assertEqual(applied.returncode, 0, applied.stderr)
        self.assertIn('preferences.plist: 1 NetworkService(s) DeviceName en1 -> en0', applied.stdout)
        services = self.read_prefs()['NetworkServices']
        self.assertEqual(services['Wi-Fi']['Interface']['DeviceName'], 'en0')
        self.assertEqual(services['Ethernet']['Interface']['DeviceName'], 'en0')  # untouched
        backups = sorted(p.name for p in (self.root / 'private/var/db/piano-userland/backups').glob('*/*'))
        self.assertIn('NetworkInterfaces.plist', backups)
        self.assertIn('preferences.plist', backups)

    def test_second_apply_is_idempotent(self):
        self.write_ni(self.table([self.null_en0(), self.wifi_ieee80211(1, 'en1')]))
        first = self.run_sync('--fix-wifi-en0', '--apply')
        self.assertEqual(first.returncode, 0, first.stderr)
        fixed = self.digest()
        again = self.run_sync('--fix-wifi-en0', '--apply')
        self.assertEqual(again.returncode, 0, again.stderr)
        self.assertIn('Wi-Fi en0 identity already correct', again.stdout)
        self.assertEqual(self.digest(), fixed)

    def test_missing_interfaces_array_is_an_error(self):
        with open(self.ni, 'wb') as fh:
            plistlib.dump({'Model': 'Mac17,11'}, fh)
        result = self.run_sync('--fix-wifi-en0')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('no Interfaces array', result.stderr)

    def test_missing_plist_is_not_an_error(self):
        result = self.run_sync('--fix-wifi-en0')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('NetworkInterfaces.plist absent', result.stdout)


if __name__ == '__main__':
    unittest.main()
