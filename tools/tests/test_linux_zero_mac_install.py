#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pure-Python unit tests for the pure-Linux zero-Mac install & build toolchain:

  - tooling/linux/extract-macos-sdk.py (synthetic XAR + pbzx + odc CPIO, recursive <file>,
    per-stream NULLcanary hardlinks, symlinks, .dmg fail-fast hint, zero-Apple-ID
    --fetch-apple-cdn sucatalog selection with malicious-URL rejection)
  - tooling/linux/gpt-layout.py (256 GB / 512 GB / 1 TB 4096B & 512B LBA GPTs, dynamic macos
    vs linux_data selection, Android/misc/windows hard refusal, PersistOverlay store_blocks parity)
  - tooling/k273/decrypt-aea.py (pure-Linux `ipsw fw aea` same-FS staging, sha256 check, --remove)
  - tooling/k273/decompress-kernelcache.py (IM4P DER + Linux `lzfse -decode` thin & fat arm64 Mach-O)
  - tooling/k273/make-trust.py --standalone & tooling/k27/trust_helpers.py (dedup, ascending sort,
    systemos-shims Mach-O scanning, round-trip through trust_bundle)
  - tooling/linux/install-host-deps.sh, tooling/linux/build-all-linux.sh, tooling/k273/make-systemos-linux.sh
  - Anti-regression gate verifying all 16 legacy Mac-only host scripts remain absent
"""
from __future__ import annotations

import hashlib
import importlib.util
import io
import json
import lzma
import os
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
import zlib
from contextlib import redirect_stdout
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]


def load_mod(name: str, rel: str):
    spec = importlib.util.spec_from_file_location(name, REPO / rel)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


sdk_mod = load_mod('extract_macos_sdk', 'tooling/linux/extract-macos-sdk.py')
gpt_mod = load_mod('gpt_layout', 'tooling/linux/gpt-layout.py')
aea_mod = load_mod('decrypt_aea', 'tooling/k273/decrypt-aea.py')
kc_mod = load_mod('decompress_kc', 'tooling/k273/decompress-kernelcache.py')
trust_mod = load_mod('make_trust', 'tooling/k273/make-trust.py')
th_mod = load_mod('trust_helpers', 'tooling/k27/trust_helpers.py')
persist_common = load_mod('persist_common', 'tooling/persist/common.py')


# ---- Synthetic archive / Mach-O / GPT builders ----

def odc_entry(name: str, mode: int, data: bytes = b'', *, dev: int = 1, ino: int = 1, nlink: int = 1) -> bytes:
    name_b = name.encode('utf-8') + b'\x00'
    hdr = (
        f'070707'
        f'{dev & 0o777777:06o}'
        f'{ino & 0o777777:06o}'
        f'{mode & 0o777777:06o}'
        f'{0:06o}{0:06o}'
        f'{nlink & 0o777777:06o}'
        f'{0:06o}{0:011o}'
        f'{len(name_b):06o}'
        f'{len(data):011o}'
    ).encode('ascii')
    assert len(hdr) == 76
    return hdr + name_b + data


def build_pbzx(raw_cpio: bytes, *, split_at: int | None = None) -> bytes:
    """Wrap raw CPIO bytes in a pbzx stream (optionally split across XZ + raw chunks)."""
    parts = [raw_cpio] if split_at is None else [raw_cpio[:split_at], raw_cpio[split_at:]]
    out = bytearray(b'pbzx')
    out.extend(struct.pack('>Q', 1 << 24))
    for i, part in enumerate(parts):
        # First chunk XZ-compressed, second chunk raw (tests both pbzx chunk modes)
        payload = lzma.compress(part) if i == 0 else part
        # Non-final chunks keep bit 24 set so reader continues to next chunk
        flags = (1 << 24) if i < len(parts) - 1 else 0
        out.extend(struct.pack('>QQ', flags, len(payload)))
        out.extend(payload)
    return bytes(out)


def build_xar(payloads: list[tuple[str, str, bytes]]) -> bytes:
    """Build a minimal valid XAR archive with nested <file> directories (pkg_dir, filename, content)."""
    heap = bytearray()
    entries_xml = []
    for pkg_dir, fname, blob in payloads:
        off = len(heap)
        heap.extend(blob)
        entries_xml.append(
            f'<file id="{pkg_dir}"><type>directory</type><name>{pkg_dir}</name>'
            f'<file id="{pkg_dir}_{fname}"><type>file</type><name>{fname}</name>'
            f'<data><offset>{off}</offset><length>{len(blob)}</length><size>{len(blob)}</size></data>'
            f'</file></file>'
        )
    toc_xml = (f'<?xml version="1.0" encoding="UTF-8"?><xar><toc>{"".join(entries_xml)}</toc></xar>').encode('utf-8')
    toc_comp = zlib.compress(toc_xml)
    hdr = b'xar!' + struct.pack('>HHQQI', 28, 1, len(toc_comp), len(toc_xml), 1)
    return hdr + toc_comp + bytes(heap)


def build_signed_macho(seed_byte: bytes) -> tuple[bytes, bytes]:
    """Create a minimal thin 64-bit Mach-O with a valid LC_CODE_SIGNATURE SHA-256 CodeDirectory."""
    cd_body = bytearray(48)
    struct.pack_into('>II', cd_body, 0, 0xFADE0C02, len(cd_body))
    cd_body[37] = 2  # CS_HASHTYPE_SHA256
    cd_body[40:48] = (seed_byte * 8)[:8]
    cd = bytes(cd_body)
    expected_cdhash = hashlib.sha256(cd).digest()[:20]

    superblob_hdr = struct.pack('>III', 0xFADE0CC0, 20 + len(cd), 1) + struct.pack('>II', 0, 20)
    sig_blob = superblob_hdr + cd
    sig_offset = 64
    macho_hdr = struct.pack('<8I', 0xFEEDFACF, 0x0100000C, 0x80000002, 2, 1, 16, 0, 0)
    lc_cs = struct.pack('<4I', 0x1D, 16, sig_offset, len(sig_blob))
    pad = bytes(sig_offset - len(macho_hdr) - len(lc_cs))
    return macho_hdr + lc_cs + pad + sig_blob, expected_cdhash


def build_der_im4p(fourcc: bytes, payload: bytes) -> bytes:
    def der_item(tag: int, body: bytes) -> bytes:
        n = len(body)
        if n < 0x80:
            lb = bytes([n])
        else:
            eb = n.to_bytes((n.bit_length() + 7) // 8, 'big')
            lb = bytes([0x80 | len(eb)]) + eb
        return bytes([tag]) + lb + body

    seq = (
        der_item(0x16, b'IM4P')
        + der_item(0x16, fourcc)
        + der_item(0x16, b'desc')
        + der_item(0x04, payload)
    )
    return der_item(0x30, seq)


def build_gpt(parts: list[tuple[int, str, int, int, str]], total_blocks: int, lba_bytes: int = 4096) -> bytes:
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


# ---- Unit Test Suites ----

class TestExtractMacosSdk(unittest.TestCase):
    def test_xar_pbzx_cpio_multi_payload_and_per_stream_nullcanary(self):
        # Two sub-packages reuse identical (dev=1, ino=42) to verify per-stream hardlink isolation.
        cpio1 = b''.join([
            odc_entry('./Library/Developer/CommandLineTools/SDKs/MacOSX26.1.sdk', 0o040755),
            odc_entry('./Library/Developer/CommandLineTools/SDKs/MacOSX26.1.sdk/SDKSettings.json', 0o100644, b'{"Version":"26.1"}\n'),
            odc_entry('./Library/Developer/CommandLineTools/SDKs/MacOSX26.1.sdk/usr/include', 0o040755),
            # First link carries NULLcanary, second link carries real bytes
            odc_entry('./Library/Developer/CommandLineTools/SDKs/MacOSX26.1.sdk/usr/include/a.h', 0o100644,
                      sdk_mod.NULL_CANARY, dev=1, ino=42, nlink=2),
            odc_entry('./Library/Developer/CommandLineTools/SDKs/MacOSX26.1.sdk/usr/include/b.h', 0o100644,
                      b'#define FROM_PKG1 1\n', dev=1, ino=42, nlink=2),
            odc_entry('./Library/Developer/CommandLineTools/SDKs/MacOSX26.1.sdk/usr/include/link.h', 0o120777, b'b.h'),
            odc_entry('TRAILER!!!', 0, b''),
        ])
        cpio2 = b''.join([
            odc_entry('./Library/Developer/CommandLineTools/SDKs/MacOSX26.1.sdk/usr/include/c.h', 0o100644,
                      sdk_mod.NULL_CANARY, dev=1, ino=42, nlink=2),
            odc_entry('./Library/Developer/CommandLineTools/SDKs/MacOSX26.1.sdk/usr/include/d.h', 0o100644,
                      b'#define FROM_PKG2 2\n', dev=1, ino=42, nlink=2),
            odc_entry('TRAILER!!!', 0, b''),
        ])
        xar_bytes = build_xar([
            ('CLTools_SDK_macOS26.pkg', 'Payload', build_pbzx(cpio1, split_at=len(cpio1) // 2)),
            ('CLTools_SDK_macOS26_Extra.pkg', 'Payload', build_pbzx(cpio2)),
        ])
        with tempfile.TemporaryDirectory() as td:
            pkg = Path(td) / 'CommandLineTools.pkg'
            out = Path(td) / 'sdks'
            pkg.write_bytes(xar_bytes)
            with redirect_stdout(io.StringIO()) as buf:
                rc = sdk_mod.main([str(pkg), '--out', str(out), '--dry-run'])
            self.assertEqual(rc, 0)
            self.assertIn('CLTools_SDK_macOS26.pkg/Payload', buf.getvalue())
            self.assertFalse(out.exists())

            with redirect_stdout(io.StringIO()) as buf:
                rc = sdk_mod.main([str(pkg), '--out', str(out), '--jobs', '2'])
            self.assertEqual(rc, 0)
            self.assertIn('PASS: extracted MacOSX26.1.sdk', buf.getvalue())
            inc = out / 'MacOSX26.1.sdk/usr/include'
            self.assertEqual((inc / 'a.h').read_text(), '#define FROM_PKG1 1\n')
            self.assertEqual((inc / 'b.h').read_text(), '#define FROM_PKG1 1\n')
            self.assertEqual((inc / 'c.h').read_text(), '#define FROM_PKG2 2\n')
            self.assertEqual((inc / 'd.h').read_text(), '#define FROM_PKG2 2\n')
            self.assertEqual(os.readlink(inc / 'link.h'), 'b.h')
            self.assertEqual(os.readlink(out / 'MacOSX.sdk'), 'MacOSX26.1.sdk')

    def test_reextract_symlink_does_not_wipe_framework_versions_and_small_pbzx_block(self):
        # Regression: re-extracting Versions/Current -> A must NOT dereference into Versions/A
        # and delete it, and absolute symlink targets must not fail out_root containment checks.
        cpio = b''.join([
            odc_entry('./SDKs/MacOSX26.1.sdk', 0o040755),
            odc_entry('./SDKs/MacOSX26.1.sdk/SDKSettings.json', 0o100644, b'{"Version":"26.1"}\n'),
            odc_entry('./SDKs/MacOSX26.1.sdk/usr/include', 0o040755),
            odc_entry('./SDKs/MacOSX26.1.sdk/System/Library/Frameworks/Foo.framework/Versions/A/Headers', 0o040755),
            odc_entry('./SDKs/MacOSX26.1.sdk/System/Library/Frameworks/Foo.framework/Versions/A/Headers/foo.h',
                      0o100644, b'#define FOO_HEADER 1\n'),
            odc_entry('./SDKs/MacOSX26.1.sdk/System/Library/Frameworks/Foo.framework/Versions/Current',
                      0o120777, b'A'),
            odc_entry('./SDKs/MacOSX26.1.sdk/usr/include/abs.h', 0o120777, b'/usr/include/stdio.h'),
            odc_entry('TRAILER!!!', 0, b''),
        ])
        # Build pbzx using < 16 MiB chunk uncomp_len (e.g., 0x00800000 = 8 MiB, bit 24 NOT set!)
        part1, part2 = cpio[:len(cpio) // 2], cpio[len(cpio) // 2:]
        pbzx_small = (
            b'pbzx'
            + struct.pack('>Q', 0x00800000)
            + struct.pack('>QQ', len(part1), len(lzma.compress(part1))) + lzma.compress(part1)
            + struct.pack('>QQ', len(part2), len(part2)) + part2
        )
        xar_bytes = build_xar([('CLTools_SDK_macOS26.pkg', 'Payload', pbzx_small)])
        with tempfile.TemporaryDirectory() as td:
            pkg = Path(td) / 'CLT.pkg'
            out = Path(td) / 'sdks'
            pkg.write_bytes(xar_bytes)
            # Extract TWICE into the same output directory
            for _ in range(2):
                with redirect_stdout(io.StringIO()):
                    self.assertEqual(sdk_mod.main([str(pkg), '--out', str(out), '--jobs', '2']), 0)
            foo_h = out / 'MacOSX26.1.sdk/System/Library/Frameworks/Foo.framework/Versions/A/Headers/foo.h'
            cur = out / 'MacOSX26.1.sdk/System/Library/Frameworks/Foo.framework/Versions/Current'
            self.assertEqual(foo_h.read_text(), '#define FOO_HEADER 1\n')
            self.assertTrue(cur.is_symlink())
            self.assertEqual(os.readlink(cur), 'A')
            self.assertEqual(os.readlink(out / 'MacOSX26.1.sdk/usr/include/abs.h'), '/usr/include/stdio.h')

    def test_truncated_cpio_without_trailer_fails_closed(self):
        truncated = odc_entry('./SDKs/MacOSX26.1.sdk/SDKSettings.json', 0o100644, b'{}\n')
        with tempfile.TemporaryDirectory() as td, self.assertRaisesRegex(ValueError, 'missing TRAILER'):
            sdk_mod.extract_odc_cpio_stream([truncated], Path(td))

    def test_dmg_input_gives_clear_7z_hint(self):
        with tempfile.TemporaryDirectory() as td:
            dmg = Path(td) / 'Command_Line_Tools_for_Xcode_26.dmg'
            dmg.write_bytes(b'not-a-xar')
            with self.assertRaises(SystemExit) as ctx:
                sdk_mod.main([str(dmg), '--out', str(Path(td) / 'out')])
            self.assertIn('7z x', str(ctx.exception))


class TestFetchAppleCdnSdk(unittest.TestCase):
    """Zero-Apple-ID Apple Software Update CDN fetch: selection, rejection, and CLI wiring."""

    @staticmethod
    def _product(post_date: str, url: str, size: int) -> dict:
        return {'PostDate': post_date, 'Packages': [{'URL': url, 'Size': size}]}

    def test_is_allowed_apple_url_strict_https_and_apple_hosts_only(self):
        self.assertTrue(sdk_mod._is_allowed_apple_url(
            'https://swscan.apple.com/content/catalogs/others/index-26-15-14-13-12-10.16-10.15-10.14-10.13-10.12-10.11-10.10-10.9-mountainlion-lion-snowleopard-leopard.merged-1.sucatalog.gz'))
        self.assertTrue(sdk_mod._is_allowed_apple_url('https://swcdn.apple.com/content/downloads/33/33333/CLTools_macOSNMOS_SDK.pkg'))
        self.assertTrue(sdk_mod._is_allowed_apple_url('https://apple.com/x'))
        self.assertFalse(sdk_mod._is_allowed_apple_url('http://swscan.apple.com/x'))
        self.assertFalse(sdk_mod._is_allowed_apple_url('ftp://swcdn.apple.com/x'))
        self.assertFalse(sdk_mod._is_allowed_apple_url('https://apple.com.evil.example/x'))
        self.assertFalse(sdk_mod._is_allowed_apple_url('https://swcdn.apple.com.attacker.net/x'))
        self.assertFalse(sdk_mod._is_allowed_apple_url('https:///x'))

    def test_select_prefers_nmos_tier_and_newest_postdate_within_tier(self):
        catalog = {'Products': {
            '031-NMOS-OLD': self._product('2025-06-01T00:00:00Z',
                                          'https://swcdn.apple.com/content/downloads/11/11111/CLTools_macOSNMOS_SDK.pkg', 1001),
            '031-NMOS-NEW': self._product('2026-11-20T00:00:00Z',
                                          'https://swcdn.apple.com/content/downloads/33/33333/CLTools_macOSNMOS_SDK.pkg', 2002),
            '031-LMOS-NEWEST': self._product('2026-12-20T00:00:00Z',
                                             'https://swcdn.apple.com/content/downloads/55/55555/CLTools_macOSLMOS_SDK.pkg', 3003),
        }}
        sel = sdk_mod.select_apple_cdn_sdk_pkg(catalog)
        self.assertEqual(sel['product_id'], '031-NMOS-NEW')
        self.assertEqual(sel['filename'], 'CLTools_macOSNMOS_SDK.pkg')
        self.assertEqual(sel['size'], 2002)
        self.assertEqual(sel['post_date'], '2026-11-20T00:00:00Z')
        self.assertEqual(sel['url'], 'https://swcdn.apple.com/content/downloads/33/33333/CLTools_macOSNMOS_SDK.pkg')

        lmos_only = {'Products': {'031-LMOS-ONLY': self._product(
            '2026-12-01T00:00:00Z',
            'https://swcdn.apple.com/content/downloads/77/77777/CLTools_macOSLMOS_SDK.pkg', 4004)}}
        sel = sdk_mod.select_apple_cdn_sdk_pkg(lmos_only)
        self.assertEqual(sel['product_id'], '031-LMOS-ONLY')
        self.assertEqual(sel['filename'], 'CLTools_macOSLMOS_SDK.pkg')

    def test_select_rejects_non_apple_urls_and_keeps_glob_fallback(self):
        evil = {'Products': {'031-EVIL': {'PostDate': '2026-12-01T00:00:00Z', 'Packages': [
            {'URL': 'https://swcdn.apple.com.evil.example/CLTools_macOSNMOS_SDK.pkg', 'Size': 1},
            {'URL': 'https://attacker.net/CLTools_macOSNMOS_SDK.pkg', 'Size': 1},
        ]}}}
        with self.assertRaises(SystemExit):
            sdk_mod.select_apple_cdn_sdk_pkg(evil)

        mixed = {'Products': {'031-MIXED': {'PostDate': '2026-12-01T00:00:00Z', 'Packages': [
            {'URL': 'https://apple.com.evil.example/CLTools_macOSNMOS_SDK.pkg', 'Size': 1},
            {'URL': 'https://swcdn.apple.com/content/downloads/99/99999/CLTools_macOSNMOS_SDK.pkg', 'Size': 5},
        ]}}}
        sel = sdk_mod.select_apple_cdn_sdk_pkg(mixed)
        self.assertEqual(sel['url'], 'https://swcdn.apple.com/content/downloads/99/99999/CLTools_macOSNMOS_SDK.pkg')

        legacy = {'Products': {'031-LEGACY': self._product(
            '2026-10-01T00:00:00Z',
            'https://swcdn.apple.com/content/downloads/88/88888/CLTools_SDK_macOS26.pkg', 6006)}}
        sel = sdk_mod.select_apple_cdn_sdk_pkg(legacy)
        self.assertEqual(sel['filename'], 'CLTools_SDK_macOS26.pkg')

    def test_fetch_apple_cdn_dry_run_json_outputs_selected_without_download(self):
        catalog = {'Products': {'031-NEW': self._product(
            '2026-12-20T00:00:00Z',
            'https://swcdn.apple.com/content/downloads/33/33333/CLTools_macOSNMOS_SDK.pkg', 2002)}}
        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / 'sdks'
            orig = sdk_mod.fetch_apple_sucatalog
            sdk_mod.fetch_apple_sucatalog = lambda *a, **k: catalog
            try:
                with redirect_stdout(io.StringIO()) as buf:
                    rc = sdk_mod.main(['--fetch-apple-cdn', '--dry-run', '--json', '--out', str(out)])
            finally:
                sdk_mod.fetch_apple_sucatalog = orig
            self.assertEqual(rc, 0)
            data = json.loads(buf.getvalue())
            self.assertTrue(data['dry_run'])
            self.assertTrue(data['fetch_apple_cdn'])
            self.assertEqual(data['selected']['product_id'], '031-NEW')
            self.assertEqual(data['selected']['filename'], 'CLTools_macOSNMOS_SDK.pkg')
            self.assertEqual(data['selected']['size'], 2002)
            self.assertFalse(out.exists())

    def test_fetch_apple_cdn_full_flow_extracts_and_repoints_macos_sdk_symlink(self):
        cpio = b''.join([
            odc_entry('./Library/Developer/CommandLineTools/SDKs/MacOSX26.1.sdk', 0o040755),
            odc_entry('./Library/Developer/CommandLineTools/SDKs/MacOSX26.1.sdk/SDKSettings.json', 0o100644, b'{"Version":"26.1"}\n'),
            odc_entry('./Library/Developer/CommandLineTools/SDKs/MacOSX26.1.sdk/usr/include', 0o040755),
            odc_entry('./Library/Developer/CommandLineTools/SDKs/MacOSX26.1.sdk/usr/include/foo.h', 0o100644, b'#define FOO 1\n'),
            odc_entry('TRAILER!!!', 0, b''),
        ])
        xar_bytes = build_xar([('CLTools_SDK_macOS26.pkg', 'Payload', build_pbzx(cpio))])
        catalog = {'Products': {'031-NEW': self._product(
            '2026-12-20T00:00:00Z',
            'https://swcdn.apple.com/content/downloads/33/33333/CLTools_macOSNMOS_SDK.pkg', len(xar_bytes))}}

        def fake_download(info, dest, timeout=120):
            self.assertEqual(info['filename'], 'CLTools_macOSNMOS_SDK.pkg')
            Path(dest).write_bytes(xar_bytes)
            return Path(dest)

        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / 'sdks'
            out.mkdir()
            # A stale MacOSX.sdk symlink must be re-pointed at the freshly extracted SDK.
            os.symlink('MacOSX99.9.sdk', out / 'MacOSX.sdk')
            orig_fetch = sdk_mod.fetch_apple_sucatalog
            orig_download = sdk_mod.download_sdk_pkg
            sdk_mod.fetch_apple_sucatalog = lambda *a, **k: catalog
            sdk_mod.download_sdk_pkg = fake_download
            try:
                with redirect_stdout(io.StringIO()) as buf:
                    rc = sdk_mod.main(['--fetch-apple-cdn', '--out', str(out)])
            finally:
                sdk_mod.fetch_apple_sucatalog = orig_fetch
                sdk_mod.download_sdk_pkg = orig_download
            self.assertEqual(rc, 0)
            self.assertIn('PASS: extracted MacOSX26.1.sdk', buf.getvalue())
            self.assertEqual((out / 'MacOSX26.1.sdk/usr/include/foo.h').read_text(), '#define FOO 1\n')
            self.assertTrue((out / 'MacOSX.sdk').is_symlink())
            self.assertEqual(os.readlink(out / 'MacOSX.sdk'), 'MacOSX26.1.sdk')

    def test_cli_requires_exactly_one_input_mode(self):
        with self.assertRaises(SystemExit) as ctx:
            sdk_mod.main(['--out', '/tmp/unused-sdk-out'])
        self.assertIn('exactly one input', str(ctx.exception))
        with tempfile.TemporaryDirectory() as td:
            pkg = Path(td) / 'x.pkg'
            pkg.write_bytes(b'x')
            with self.assertRaises(SystemExit) as ctx:
                sdk_mod.main([str(pkg), '--fetch-apple-cdn', '--out', str(Path(td) / 'out')])
            self.assertIn('exactly one input', str(ctx.exception))

    def test_catalog_url_must_be_apple_https_before_any_download(self):
        with self.assertRaises(SystemExit) as ctx:
            sdk_mod.main(['--fetch-apple-cdn', '--catalog-url', 'https://catalog.evil.example/x.sucatalog.gz',
                          '--out', '/tmp/unused-sdk-out'])
        self.assertIn('apple.com', str(ctx.exception))

    def test_build_all_linux_dry_run_sdk_uses_fetch_apple_cdn_without_clt_pkg(self):
        with tempfile.TemporaryDirectory() as td:
            env = {k: v for k, v in os.environ.items() if k not in ('CLT_PKG', 'MACOS_SDK')}
            env['UNIXNU_TOOLCHAIN'] = td
            proc = subprocess.run(['bash', str(REPO / 'tooling/linux/build-all-linux.sh'), '--dry-run', 'sdk'],
                                  capture_output=True, text=True, env=env, timeout=60)
            self.assertEqual(proc.returncode, 0, proc.stderr[-500:])
            self.assertIn('would run: python3 -I tooling/linux/extract-macos-sdk.py --fetch-apple-cdn', proc.stdout)
            self.assertNotIn('Error: MACOS_SDK not found', proc.stdout)

            env_clt = dict(env, CLT_PKG='/tmp/fake-clt.pkg')
            proc = subprocess.run(['bash', str(REPO / 'tooling/linux/build-all-linux.sh'), '--dry-run', 'sdk'],
                                  capture_output=True, text=True, env=env_clt, timeout=60)
            self.assertEqual(proc.returncode, 0, proc.stderr[-500:])
            self.assertIn('would run: python3 -I tooling/linux/extract-macos-sdk.py /tmp/fake-clt.pkg --out', proc.stdout)
            self.assertNotIn('--fetch-apple-cdn', proc.stdout)


class TestCleanCloneBlockerFixes(unittest.TestCase):
    """Offline regression guards for the clean-clone build-chain blocker fixes."""

    def _read(self, rel):
        return (REPO / rel).read_text()

    def test_install_host_deps_packages_ipsw_filter_and_sdk_warn(self):
        txt = self._read('tooling/linux/install-host-deps.sh')
        block = txt.split('APT_PACKAGES=(')[1].split('\n)')[0]
        pkgs = [ln.strip() for ln in block.splitlines()]
        for pkg in ('pahole', 'libelf-dev', 'bc'):
            self.assertIn(pkg, pkgs)
        self.assertIn("if name.startswith('ipsw_') and f'linux_{arch}.tar.gz' in name and 'extras' not in name:", txt)
        self.assertIn('extract-macos-sdk.py --fetch-apple-cdn --out $TOOLCHAIN/sdks', txt)
        self.assertNotIn('<CLT.pkg>', txt)
        zh = self._read('docs/zh-CN/build-and-install.md')
        self.assertIn('bash tooling/linux/install-host-deps.sh --toolchain', zh)
        self.assertIn('bash tooling/linux/install-host-deps.sh --check', zh)

    def test_volume_manifest_zero_flag_groups_exclude_sip_flagged(self):
        vm = load_mod('volume_manifest_fixes', 'tooling/repro/volume-manifest.py')
        expected = {'Applications', 'Library', 'Users', 'Volumes', 'cores', 'etc', 'opt', 'pkg',
                    'private/etc', 'private/tmp', 'private/var', 'sbin/fsck', 'sbin/mount', 'tmp', 'var'}
        self.assertEqual(set(vm.ZERO_FLAG_GROUPS), expected)
        for gone in ('System/Library/Caches', 'System/Volumes/Data', 'System/Volumes/Hardware',
                     'sbin/mount.real', 'usr/local'):
            self.assertNotIn(gone, vm.ZERO_FLAG_GROUPS)
        self.assertNotIn('sbin/mount.real', vm.__doc__)

    def test_data_seed_exports_piano_repo_root(self):
        lines = self._read('tooling/userland/make-k273-data-seed-linux.sh').splitlines()
        idx = [i for i, ln in enumerate(lines) if ln.startswith('P="${PIANO_REPO_ROOT:-')]
        self.assertEqual(len(idx), 1)
        self.assertEqual(lines[idx[0] + 1], 'export PIANO_REPO_ROOT="$P"')

    def test_0078_patch_layers_cleanly_over_0028_piano_ck(self):
        txt = self._read('k27/patches/k27/0078-k27-macos-gpu-bundles-sandbox-map.patch')
        p28 = self._read('k27/patches/k273/0028-mac-cloudkit-homed-sandbox-and-exec-cryptex-path.patch')
        self.assertIn('piano_ck_sandbox_allow', p28)
        self.assertIn('bool gpu_bundle_ok = (acc_mode & (FWRITE | O_APPEND | O_TRUNC)) == 0 &&', txt)
        self.assertIn('@@ -2179,10 +2409,21 @@ mac_vnode_check_open(vfs_context_t ctx, struct vnode *vp, int acc_mode)', txt)
        self.assertIn('\t\tMAC_CHECK_SKIP_SANDBOX(vnode_check_access, cred, vp, mac_vnode_label(vp), mask);', txt)
        self.assertIn('\t\tMAC_CHECK_SKIP_SANDBOX(vnode_check_readdir, cred, dvp, mac_vnode_label(dvp));', txt)

    def test_prepare_k27_tree_identity_flags_and_obj_reset(self):
        txt = self._read('tooling/k273/prepare-k27-tree.sh')
        self.assertIn('GIT_COMMIT_ID=(-c user.name="piano-build" -c user.email="build@localhost")', txt)
        self.assertEqual(txt.count('"${GIT_COMMIT_ID[@]}" commit -q -m'), 1)
        self.assertIn('FRESH_CLONE=0', txt)
        self.assertIn('PATCHES_APPLIED=0', txt)
        self.assertEqual(txt.count('PATCHES_APPLIED=1;'), 1)
        self.assertIn('kernel-k27-0066-native.macho', txt)
        self.assertIn('TAG=0066', txt)
        rm_idx = txt.index('rm -rf "$T/out/x12377/build/xnu/k27-native-obj"')
        build_idx = txt.index('./build-k27-piano.sh')
        self.assertLess(rm_idx, build_idx)
        # K273_TREE may point outside the repo ($RUNNER_TEMP/k273-tree), so
        # $D/out/k273 must exist before the kernel-relink.log redirect.
        mkdir_idx = txt.index('mkdir -p "$D/out/k273"')
        relink_idx = txt.index('kernel-relink.log')
        self.assertLess(mkdir_idx, relink_idx)
        clone_block = txt.split('if [ ! -d "$T" ]; then')[1].split('\nfi')[0]
        self.assertIn('FRESH_CLONE=1', clone_block)

    def test_a830_host_tests_pins_file_env_override(self):
        # P1-5: the pins path honours PIANO_GPU_PINS_FILE so a redirected
        # firmware tree can be tested without touching the package default.
        txt = self._read('tooling/k27/run-a830-host-tests.py')
        self.assertIn(
            "Path(os.environ['PIANO_GPU_PINS_FILE']) if os.environ.get('PIANO_GPU_PINS_FILE') "
            "else (PACKAGE / 'board/piano-gpu-firmware.json')", txt)

    def test_pianoauto_defaults_to_clang_on_linux(self):
        # P1-8b: with CC/CXX unset on Linux, fall back to clang/clang++ when
        # they are on PATH (host GCC breaks the -Werror / ASan host tests).
        txt = self._read('drivers/PianoAuto/tests/run-host-tests.py')
        self.assertIn('import shutil', txt)
        self.assertIn("if sys.platform.startswith('linux') and shutil.which('clang'):", txt)
        self.assertIn("if sys.platform.startswith('linux') and shutil.which('clang++'):", txt)
        self.assertIn('def cxx():', txt)
        self.assertNotIn("os.environ.get('CXX', 'c++')", txt)

    def test_rotated_signing_sets_identifier(self):
        # P1-9: the rotated helper must sign with its own bundle identifier.
        txt = self._read('tooling/k27/build-piano-rotated.sh')
        self.assertIn('--identifier com.unixnu.piano-rotated', txt)

    def test_mkbootimg_pin_matches_tracked_script(self):
        # P1-11: the embedded SHA-256 must track the mkbootimg.py in this repo,
        # otherwise every clean clone dies at the ram-image guard.
        expected = hashlib.sha256(
            (REPO / 'tooling/bootimg/mkbootimg.py').read_bytes()).hexdigest()
        txt = self._read('tooling/bootimg/build-ram-images.py')
        self.assertIn("MKBOOTIMG_SHA256 = '%s'" % expected, txt)

    def test_live_bootargs_guard_respects_replace_and_scratch(self):
        # P1-12d: `live` must not be set for replace/scratch data stores --
        # those are not the persistent-install layout check_userland(live=True)
        # verifies.
        txt = self._read('tooling/bootimg/build-ram-images.py')
        self.assertIn(
            "live = resumes and not store_record.get('replace') "
            "and not store_record.get('scratch')", txt)

    def _run_stage(self, mod, argv):
        old = sys.argv
        sys.argv = ['stage-piano-gpu-firmware.py'] + argv
        try:
            with redirect_stdout(io.StringIO()) as buf:
                mod.main()
        finally:
            sys.argv = old
        return buf.getvalue()

    def test_generate_pins_writes_template_schema_and_fails_on_missing(self):
        mod = load_mod('stage_piano_gpu_firmware_fixes', 'tooling/k27/stage-piano-gpu-firmware.py')
        template = json.loads((REPO / 'drivers/PianoA830/board/piano-gpu-firmware.json').read_text())['firmware']['files']
        self.assertEqual(len(template), 4)
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / 'fw'
            (src / 'qcom').mkdir(parents=True)
            payloads = {}
            for name, entry in template.items():
                # gmu/sqe/aqe sit at the template's own qcom/<name> source; the ZAP template source
                # (a deep vendor path) is absent here, so the qcom/<name> fallback tier must win.
                rel = entry['source'] if name != 'gen80000_zap.mbn' else f'qcom/{name}'
                data = f'{name}-payload'.encode()
                (src / rel).write_bytes(data)
                payloads[name] = (rel, data)
            pins_out = Path(td) / 'nested' / 'gpu-pins.json'
            out = self._run_stage(mod, ['--source', str(src), '--generate-pins', '--pins-file', str(pins_out)])
            self.assertIn('--generate-pins wrote', out)
            self.assertTrue(pins_out.is_file())  # parent dirs auto-created
            files = json.loads(pins_out.read_text())['firmware']['files']
            self.assertEqual(set(files), set(template))
            for name, entry in files.items():
                rel, data = payloads[name]
                self.assertEqual(entry['source'], rel)
                self.assertEqual(entry['bytes'], len(data))
                self.assertEqual(entry['sha256'], hashlib.sha256(data).hexdigest())
                self.assertEqual(entry['symbol'], template[name]['symbol'])
                self.assertEqual(entry['header'], template[name]['header'])
            # The bare-name tier also wins when qcom/<name> is absent.
            src2 = Path(td) / 'fw2'
            src2.mkdir()
            for name in template:
                (src2 / name).write_bytes(b'bare')
            pins2 = Path(td) / 'pins2.json'
            self._run_stage(mod, ['--source', str(src2), '--generate-pins', '--pins-file', str(pins2)])
            files2 = json.loads(pins2.read_text())['firmware']['files']
            self.assertTrue(all(files2[n]['source'] == n for n in template))
            # A missing image fails closed with the stage prefix.
            src3 = Path(td) / 'empty'
            src3.mkdir()
            with self.assertRaises(SystemExit) as ctx:
                self._run_stage(mod, ['--source', str(src3), '--generate-pins', '--pins-file', str(Path(td) / 'x.json')])
            self.assertIn('gen80000_gmu.bin', str(ctx.exception))
            # --generate-pins without --pins-file is a usage error.
            with self.assertRaises(SystemExit):
                self._run_stage(mod, ['--source', str(src), '--generate-pins'])
            # A custom profile is allowed with --generate-pins + --pins-file alone.
            pins3 = Path(td) / 'pins3.json'
            self._run_stage(mod, ['--source', str(src), '--generate-pins', '--profile', 'custom', '--pins-file', str(pins3)])
            self.assertTrue(pins3.is_file())
            # The original gate still holds: a custom profile without generate/auto is refused.
            with self.assertRaises(SystemExit):
                self._run_stage(mod, ['--profile', 'custom'])

    def test_generate_pins_with_auto_pins_stages_via_generated_file(self):
        mod = load_mod('stage_piano_gpu_firmware_autopins', 'tooling/k27/stage-piano-gpu-firmware.py')
        template = json.loads((REPO / 'drivers/PianoA830/board/piano-gpu-firmware.json').read_text())['firmware']['files']
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / 'fw'
            (src / 'qcom').mkdir(parents=True)
            for name, entry in template.items():
                rel = entry['source'] if name != 'gen80000_zap.mbn' else f'qcom/{name}'
                (src / rel).write_bytes(f'{name}-payload'.encode())
            out_root = Path(td) / 'out'
            pins_out = Path(td) / 'gpu-pins.json'
            old_out = mod.OUT
            mod.OUT = out_root
            try:
                out = self._run_stage(mod, ['--source', str(src), '--generate-pins', '--auto-pins',
                                            '--profile', 'custom', '--pins-file', str(pins_out)])
            finally:
                mod.OUT = old_out
            self.assertIn('--auto-pins custom: 4 pinned images staged', out)
            gen = out_root / 'gen'
            header = (gen / 'PianoGpuFirmwarePins.h').read_text()
            self.assertIn('PIANO_GPU_FW_GMU_SHA256', header)
            self.assertIn('PIANO_GPU_FW_ZAP_SHA256', header)
            c_src = (gen / 'PianoA830Firmware.c').read_text()
            self.assertIn('.incbin', c_src)
            gmu = out_root / 'firmware' / 'gen80000_gmu.bin'
            self.assertEqual(gmu.read_bytes(), b'gen80000_gmu.bin-payload')
            report = json.loads((out_root / 'firmware-report.json').read_text())
            self.assertEqual(report['gen80000_gmu.bin']['sha256'],
                             hashlib.sha256(b'gen80000_gmu.bin-payload').hexdigest())

    def test_0004_darwinboot_patch_two_space_context_and_trailing_newline(self):
        raw = (REPO / 'firmware/patches/darwinboot/0004-DarwinBoot-window-up-to-21-GiB.patch').read_bytes()
        self.assertTrue(raw.endswith(b'\n'), '0004 patch must end with a trailing newline')
        self.assertNotIn(b'\x00', raw)
        for_line = [ln for ln in raw.decode('utf-8').split('\n') if 'for(' in ln]
        self.assertEqual(len(for_line), 2)
        for ln in for_line:
            self.assertTrue(ln.startswith('  for('), f'context line must carry two-space indent: {ln!r}')


class TestGptLayout(unittest.TestCase):
    LINUX_GUID = '0FC63DAF-8483-4772-8E79-3D69D8477DE4'
    WIN_BASIC_GUID = gpt_mod.MICROSOFT_BASIC_DATA_GUID

    def test_universal_256g_512g_1tb_and_store_blocks_parity(self):
        # Verify exact parity with tooling/persist/common.py at 4096-byte LBA and 8x scaling at 512-byte LBA
        pages = persist_common.INSTALLED_STORE_PAGES
        self.assertEqual(gpt_mod.persist_store_blocks(pages, 4096), persist_common.store_blocks(pages))
        self.assertEqual(gpt_mod.persist_store_blocks(pages, 512), persist_common.store_blocks(pages) * 8)

        root_bytes = 25_231_884_288  # 10240 MiB SystemOS + 14.49 GB OS
        tiers = [
            ('256GB', 62_500_000, 10_000_000, 35_000_000),
            ('512GB', 124_552_192, 56_000_000, 95_000_000),
            ('1TB', 249_000_000, 100_000_000, 200_000_000),
        ]
        for tier, total_blocks, first_lba, last_lba in tiers:
            with self.subTest(tier=tier), tempfile.TemporaryDirectory() as td:
                parts = [
                    (1, 'userdata', 100, 5_000_000, self.LINUX_GUID),
                    (2, 'misc', 5_000_001, 5_001_000, self.LINUX_GUID),
                    (3, 'windows', 5_001_001, 9_000_000, self.WIN_BASIC_GUID),
                    (4, 'macos', first_lba, last_lba, self.LINUX_GUID),
                ]
                gpt_path = Path(td) / f'{tier}.bin'
                gpt_path.write_bytes(build_gpt(parts, total_blocks, lba_bytes=4096))
                gpt = gpt_mod.read_gpt(gpt_path)
                plan = gpt_mod.plan_macos_layout(gpt, root_bytes=root_bytes, device_path=Path('/dev/sda'))
                self.assertEqual(plan['capacity_tier'], tier)
                self.assertEqual(plan['partition'], 'macos')
                self.assertEqual(plan['data_store_lba'], persist_common.store_first(last_lba, persist_common.store_blocks(pages)))
                self.assertEqual(plan['device_nodes']['by_partlabel'], '/dev/disk/by-partlabel/macos')
                self.assertEqual(plan['device_nodes']['partition_node'], '/dev/sda4')
                self.assertTrue(plan['persist_fits'])
                protected_names = {p['name'] for p in plan['protected_partitions']}
                self.assertTrue({'userdata', 'misc', 'windows'} <= protected_names)

    def test_refuses_android_misc_and_windows_partitions(self):
        parts = [
            (1, 'userdata', 100, 10_000_000, self.LINUX_GUID),
            (2, 'super', 10_000_001, 15_000_000, self.LINUX_GUID),
            (3, 'boot_a', 15_000_001, 15_050_000, self.LINUX_GUID),
            (4, 'misc', 15_050_001, 15_060_000, self.LINUX_GUID),
            (5, 'frp', 15_060_001, 15_061_000, self.LINUX_GUID),
            (6, 'devinfo', 15_061_001, 15_062_000, self.LINUX_GUID),
            (7, 'windows', 16_000_000, 60_000_000, self.WIN_BASIC_GUID),
            (8, 'win11_data', 60_000_001, 90_000_000, self.WIN_BASIC_GUID),
            (9, 'linux_data', 90_000_001, 120_000_000, self.LINUX_GUID),
        ]
        gpt = gpt_mod.parse_gpt_bytes(build_gpt(parts, 124_552_192, lba_bytes=4096))
        for bad in ('userdata', 'super', 'boot_a', 'misc', 'frp', 'devinfo', 'windows', 'win11_data'):
            with self.subTest(bad=bad), self.assertRaises(SystemExit) as ctx:
                gpt_mod.plan_macos_layout(gpt, partition_name=bad)
            self.assertIn('REFUSED', str(ctx.exception))
        # Auto-select falls back cleanly to linux_data when macos is absent
        plan = gpt_mod.plan_macos_layout(gpt)
        self.assertEqual(plan['partition'], 'linux_data')


class TestPureLinuxIpswAndTrust(unittest.TestCase):
    def test_decrypt_aea_uses_same_fs_workdir_and_verifies_sha(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            archive = root / 'test.dmg.aea'
            archive.write_bytes(b'fake-aea-bytes')
            origin_sha = hashlib.sha256(archive.read_bytes()).hexdigest()
            (root / 'test.dmg.aea.json').write_text(json.dumps({'member': 'test.dmg.aea', 'sha256': origin_sha}))

            # Fake `ipsw` executable that validates `fw aea <archive> --output <same-fs-dir>`
            fake_ipsw = root / 'fake-ipsw'
            fake_ipsw.write_text(
                '#!/usr/bin/env python3\n'
                'import pathlib, sys\n'
                'assert sys.argv[1:3] == ["fw", "aea"] and sys.argv[4] == "--output"\n'
                'out_dir = pathlib.Path(sys.argv[5])\n'
                'assert out_dir.parent == pathlib.Path(sys.argv[3]).parent, "workdir must stay on same FS"\n'
                '(out_dir / "test.dmg").write_bytes(b"plain-apfs-bytes")\n'
            )
            fake_ipsw.chmod(0o755)
            old_env = os.environ.get('IPSW_BIN')
            os.environ['IPSW_BIN'] = str(fake_ipsw)
            try:
                with redirect_stdout(io.StringIO()):
                    aea_mod.main([str(archive), '--remove'])
            finally:
                if old_env is None:
                    os.environ.pop('IPSW_BIN', None)
                else:
                    os.environ['IPSW_BIN'] = old_env

            self.assertFalse(archive.exists())
            plain = root / 'test.dmg'
            self.assertEqual(plain.read_bytes(), b'plain-apfs-bytes')
            rec = json.loads((root / 'test.dmg.json').read_text())
            self.assertEqual(rec['sha256'], hashlib.sha256(b'plain-apfs-bytes').hexdigest())

    def test_decompress_kernelcache_uses_linux_lzfse(self):
        macho = struct.pack('<8I', 0xFEEDFACF, 0x0100000C, 0, 12, 0, 0, 0, 0) + b'kernel-fileset-payload'
        expected_sha = hashlib.sha256(macho).hexdigest()
        im4p = build_der_im4p(b'krnl', b'compressed-lzfse-stream')

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            inp = root / 'kc.im4p'
            out = root / 'kc.bin'
            inp.write_bytes(im4p)
            fake_lzfse = root / 'fake-lzfse'
            fake_lzfse.write_text(
                f'#!/usr/bin/env python3\n'
                f'import pathlib, sys\n'
                f'assert sys.argv[1] == "-decode" and sys.argv[2] == "-i" and sys.argv[4] == "-o"\n'
                f'pathlib.Path(sys.argv[5]).write_bytes({macho!r})\n'
            )
            fake_lzfse.chmod(0o755)
            old_env = os.environ.get('LZFSE_BIN')
            os.environ['LZFSE_BIN'] = str(fake_lzfse)
            try:
                with redirect_stdout(io.StringIO()):
                    kc_mod.main([str(inp), str(out), '--sha256', expected_sha])
            finally:
                if old_env is None:
                    os.environ.pop('LZFSE_BIN', None)
                else:
                    os.environ['LZFSE_BIN'] = old_env
            self.assertEqual(out.read_bytes(), macho)

    def test_standalone_trustcache_sorts_dedups_and_roundtrips_with_stage(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            shims = root / 'systemos-shims/sbin'
            shims.mkdir(parents=True)
            m1, h1 = build_signed_macho(b'\xAA')
            m2, h2 = build_signed_macho(b'\x11')
            (shims / 'mount').write_bytes(m1)
            (shims / 'fsck').write_bytes(m2)
            (shims / 'README.txt').write_text('ignored non-macho')

            static_tc = root / 'static.tc'
            system_tc = root / 'system.tc'
            app_tc = root / 'app.tc'
            static_tc.write_bytes(build_der_im4p(b'trst', th_mod.make_v2_module([b'\x01' * 20], 'static')))
            system_tc.write_bytes(build_der_im4p(b'trst', th_mod.make_v2_module([b'\x02' * 20], 'system')))
            app_tc.write_bytes(build_der_im4p(b'trst', th_mod.make_v2_module([b'\x03' * 20], 'app')))

            extra_hi = 'ff' * 20
            extra_lo = '00' * 20
            out = root / 'kernel.macho.trustcache'
            with redirect_stdout(io.StringIO()):
                trust_mod.main([
                    '--standalone', str(static_tc), str(system_tc), str(app_tc), str(out),
                    '--scan-dir', str(root / 'systemos-shims'),
                    '--extra-cdhash', extra_hi,
                    '--extra-cdhash', extra_lo,
                    '--extra-cdhash', h1.hex(),  # duplicate of scanned Mach-O
                ])
            mods = th_mod.unpack_bundle(out.read_bytes())
            self.assertEqual(len(mods), 4)
            own = mods[0]
            count = struct.unpack_from('<I', own, 20)[0]
            self.assertEqual(count, 4)  # deduped: extra_lo, h1, h2, extra_hi
            extracted = [own[24 + 24 * i:24 + 24 * i + 20] for i in range(count)]
            self.assertEqual(extracted, sorted(set(extracted)))
            self.assertEqual(set(extracted), {bytes.fromhex(extra_lo), bytes.fromhex(extra_hi), h1, h2})

            # Round-trip through trust_helpers.trust_bundle() (as stage.py does for Metal V2)
            metal_h = hashlib.sha256(b'NativeAdrenoMetalV2').digest()[:20]
            staged = th_mod.trust_bundle([metal_h], out.read_bytes())
            staged_mods = th_mod.unpack_bundle(staged)
            self.assertEqual(len(staged_mods), 5)
            self.assertEqual(staged_mods[0][24:44], metal_h)


class TestLegacyCleanupAndScripts(unittest.TestCase):
    DELETED_LEGACY_MAC_SCRIPTS = (
        'tooling/k273/make-systemos.sh',
        'tooling/k273/make-systemos-variant.sh',
        'tooling/k273/disk-of.py',
        'tooling/repro/check-host.sh',
        'tooling/repro/fetch-and-build.sh',
        'tooling/ci/k27-kernel.sh',
        'tooling/k27/compact-seed.py',
        'tooling/k27/stage-soft-metal.py',
        'tooling/k27/stage-boot-run.py',
        'tooling/k27/warm-seed.py',
        'tooling/k27/test-warm-seed.py',
        'tooling/k27/build-desktop-images.sh',
        'tooling/k27/build-gfx-test-images.sh',
        'tooling/k27/build-p9-test-images.sh',
        'tooling/pool/fidelity-proof.sh',
        'tooling/pool/rehearse-capture-archive.sh',
    )

    def test_all_16_legacy_mac_scripts_deleted(self):
        for rel in self.DELETED_LEGACY_MAC_SCRIPTS:
            self.assertFalse((REPO / rel).exists(), f'legacy Mac-only script still exists: {rel}')

    def test_new_linux_scripts_executable_and_dry_run(self):
        for rel in (
            'tooling/linux/install-host-deps.sh',
            'tooling/linux/build-all-linux.sh',
            'tooling/linux/extract-macos-sdk.py',
            'tooling/linux/gpt-layout.py',
            'tooling/k273/make-systemos-linux.sh',
        ):
            p = REPO / rel
            self.assertTrue(p.is_file(), rel)
            self.assertTrue(os.access(p, os.X_OK), f'{rel} must be executable')

        deps = subprocess.run(['bash', str(REPO / 'tooling/linux/install-host-deps.sh'), '--print-only'],
                              capture_output=True, text=True, check=True)
        for pkg in ('apfs-dkms', 'apfsprogs', 'nasm', 'acpica-tools', 'lld', 'python3-pefile', 'setup-toolchain.py'):
            self.assertIn(pkg, deps.stdout)

        sysos = subprocess.run(['bash', str(REPO / 'tooling/k273/make-systemos-linux.sh'), '--dry-run',
                                'os.dmg', 'cx.dmg', 'app.dmg', 'out.img'],
                               capture_output=True, text=True, check=True)
        self.assertIn('SIZE_MIB=10240', sysos.stdout)
        self.assertIn('10737418240', sysos.stdout)

        # Verify install-host-deps.sh does not use bash `local tmp` + RETURN trap (unbound variable under set -u)
        ihd_txt = (REPO / 'tooling/linux/install-host-deps.sh').read_text()
        self.assertNotIn("trap 'rm -rf \"$tmp\"' RETURN", ihd_txt)
        self.assertIn("scripts/fetch-pins.py\n", ihd_txt.replace('"', '').replace("'", ''))

    def test_volume_manifest_linux_apfs_flagless_verification(self):
        vm_mod = load_mod('volume_manifest', 'tooling/repro/volume-manifest.py')
        real_pins = json.loads((REPO / 'tooling/repro/pins.json').read_text())['root']['systemos']['file_manifest']
        # Verify Linux symlink mode 777 normalizes to macOS 755 and matches real pins.json hashes for var/etc/tmp
        linux_symlink_lines = [
            'l 777 0 0 0 private/etc etc',
            'l 777 0 0 0 private/tmp tmp',
            'l 777 0 0 0 private/var var',
        ]
        sym_summary = vm_mod.summarize(linux_symlink_lines)
        for name in ('etc', 'tmp', 'var'):
            self.assertEqual(
                sym_summary['content_groups'][name],
                real_pins['groups'][name],
                f'normalized Linux symlink group {name!r} must match pins.json',
            )
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / 'sbin').mkdir()
            (root / 'sbin/mount').write_text('shim')
            os.chmod(root / 'sbin/mount', 0o755)
            (root / 'System/Library').mkdir(parents=True)
            (root / 'System/Library/data.bin').write_bytes(b'hello')
            os.symlink('private/var', root / 'var')
            os.symlink('private/etc', root / 'etc')
            os.symlink('private/tmp', root / 'tmp')
            lines, unreadable = vm_mod.walk(root)
            self.assertEqual(unreadable, [])
            # Simulate Linux 777 symlink lines + uid/gid 0:0 (as walked on Linux root mount)
            linux_lines = []
            for ln in lines:
                parts = ln.split(' ', 5)
                parts[2], parts[3] = '0', '0'
                if parts[0] == 'l':
                    parts[1] = '777'
                linux_lines.append(' '.join(parts))
            summary = vm_mod.summarize(linux_lines)
            fake_pin = {
                'digest': '0' * 64,
                'entries': summary['entries'],
                'counts': summary['counts'],
                'file_bytes': summary['file_bytes'],
                'groups': dict(summary['content_groups']),
            }
            fake_pin['groups']['System/Library/data.bin'] = 'f' * 64
            # Ensure real pins.json hashes are used for etc/tmp/var
            for name in ('etc', 'tmp', 'var'):
                self.assertEqual(fake_pin['groups'][name], real_pins['groups'][name])
            ok, mode, _ = vm_mod.compare_against_pin(summary, fake_pin, linux_apfs=True)
            self.assertTrue(ok)
            self.assertEqual(mode, 'linux-apfs-flagless')
            # Tampering with a zero-flag group (sbin/mount) MUST fail closed
            fake_pin['groups']['sbin/mount'] = 'e' * 64
            ok2, _, _ = vm_mod.compare_against_pin(summary, fake_pin, linux_apfs=True)
            self.assertFalse(ok2)

    def test_zero_darwin_host_commands_in_rewritten_linux_tools(self):
        forbidden = ('/usr/bin/aea', '/usr/bin/compression_tool', 'hdiutil', 'newfs_apfs', 'diskutil')
        for rel in (
            'tooling/k273/decrypt-aea.py',
            'tooling/k273/decompress-kernelcache.py',
            'tooling/k273/make-systemos-linux.sh',
            'tooling/k273/make-root-image.sh',
            'tooling/repro/volume-manifest.py',
            'tooling/repro/fetch-ipsw.py',
            'tooling/userland/stage.py',
        ):
            txt = (REPO / rel).read_text()
            for tok in forbidden:
                # Allow explanatory docstrings noting "without /usr/bin/aea" etc.; ban actual invocation tokens
                for lineno, line in enumerate(txt.splitlines(), 1):
                    stripped = line.strip()
                    if stripped.startswith('#') or 'without ' in stripped or 'zero macOS' in stripped:
                        continue
                    self.assertNotIn(tok, line, f'{rel}:{lineno} still references Darwin host tool {tok!r}')


if __name__ == '__main__':
    unittest.main()
