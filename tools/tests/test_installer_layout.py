#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for Milestone M3: Dual-Mode GPT planner, preflight gate, and ESP guardrails."""
from __future__ import annotations

import importlib.util
import json
import struct
import sys
import tempfile
import unittest
import uuid
import zlib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tooling.installer import layout  # noqa: E402

LBA = 4096
GIB = 1 << 30
MIB = 1 << 20


def _load_gpt_layout():
    spec = importlib.util.spec_from_file_location(
        "gpt_layout_test", REPO_ROOT / "tooling" / "linux" / "gpt-layout.py"
    )
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


gpt_layout = _load_gpt_layout()


def make_synthetic_disk(
    partitions: list[tuple[int, str, int, int, str]],
    *,
    total_gib: int = 512,
    lba_bytes: int = LBA,
    num_entries: int = 128,
) -> tuple[bytearray, int]:
    """Build a synthetic UFS LUN0 byte image with valid primary & backup GPTs."""
    total_blocks = (total_gib * GIB) // lba_bytes
    entry_size = 128
    table_bytes = num_entries * entry_size
    table_lbas = (table_bytes + lba_bytes - 1) // lba_bytes
    first_usable = 2 + table_lbas
    backup_lba = total_blocks - 1
    backup_entries_lba = backup_lba - table_lbas
    last_usable = backup_entries_lba - 1

    entries = bytearray(table_bytes)
    for num, name, first_lba, last_lba, type_guid in partitions:
        off = (num - 1) * entry_size
        entries[off:off + 16] = uuid.UUID(type_guid).bytes_le
        entries[off + 16:off + 32] = uuid.uuid4().bytes_le
        struct.pack_into("<QQQ", entries, off + 32, first_lba, last_lba, 0)
        enc = name.encode("utf-16-le")
        entries[off + 56:off + 56 + len(enc)] = enc

    entries_crc = zlib.crc32(entries) & 0xFFFFFFFF
    disk_guid = uuid.uuid4().bytes_le

    def make_hdr(cur_lba: int, alt_lba: int, ent_lba: int) -> bytes:
        hdr = bytearray(lba_bytes)
        struct.pack_into(
            "<8sIIIIQQQQ16sQIII",
            hdr,
            0,
            b"EFI PART",
            0x00010000,
            92,
            0,
            0,
            cur_lba,
            alt_lba,
            first_usable,
            last_usable,
            disk_guid,
            ent_lba,
            num_entries,
            entry_size,
            entries_crc,
        )
        struct.pack_into("<I", hdr, 16, zlib.crc32(hdr[:92]) & 0xFFFFFFFF)
        return bytes(hdr)

    mbr = bytearray(lba_bytes)
    mbr[510:512] = b"\x55\xaa"

    primary_blob = bytes(mbr) + make_hdr(1, backup_lba, 2) + bytes(entries)
    backup_blob = bytes(entries) + make_hdr(backup_lba, 1, backup_entries_lba)
    return bytearray(primary_blob), bytearray(backup_blob), total_blocks, backup_entries_lba * lba_bytes


def make_stock_partitions(total_gib: int = 512) -> tuple[list[tuple[int, str, int, int, str]], int]:
    total_blocks = (total_gib * GIB) // LBA
    last_usable = total_blocks - 1 - 4 - 1
    parts = [
        (1, "xbl_a", 64, 1023, layout.LINUX_FS_GUID),
        (2, "super", 1024, 2_000_000, layout.LINUX_FS_GUID),
        (3, "metadata", 2_000_001, 2_010_000, layout.LINUX_FS_GUID),
        (4, "persist", 2_010_001, 2_030_000, layout.LINUX_FS_GUID),
        (5, "userdata", 2_030_001, last_usable, layout.LINUX_FS_GUID),
    ]
    return parts, total_blocks


class TestInstallerLayout(unittest.TestCase):
    def test_gpt_layout_recognizes_macos_esp_and_protects_it(self) -> None:
        prot, _ = gpt_layout.is_protected_partition("macos_esp", layout.LINUX_FS_GUID)
        self.assertTrue(prot)
        parts = [
            (1, "macos_esp", 100, 100 + 262143, layout.EFI_SYSTEM_GUID),
            (2, "esp", 262244, 262244 + 65535, layout.EFI_SYSTEM_GUID),
            (3, "macos", 327780, 327780 + (45 * GIB // LBA) - 1, layout.APFS_TYPE_GUID),
        ]
        prim, _, _, _ = make_synthetic_disk(parts, total_gib=256)
        parsed = gpt_layout.parse_gpt_bytes(bytes(prim), lba_bytes=LBA)
        roles = gpt_layout.detect_multiboot_partitions(parsed)
        self.assertEqual(roles["esp"]["name"], "macos_esp")
        self.assertEqual(roles["macos"]["name"], "macos")

    def test_preflight_gates(self) -> None:
        self.assertTrue(layout.check_preflight(current_slot="a", unlocked="yes", battery_pct=30, ac_online=False)["ok"])
        self.assertTrue(layout.check_preflight(current_slot="_a", unlocked=True, battery_pct=10, ac_online=True)["ok"])

        for bad in (
            dict(current_slot="b", unlocked="yes", battery_pct=80, ac_online=True),
            dict(current_slot="a", unlocked="no", battery_pct=80, ac_online=True),
            dict(current_slot="a", unlocked="yes", battery_pct=29, ac_online=False),
        ):
            res = layout.check_preflight(**bad)
            self.assertFalse(res["ok"], bad)
            with self.assertRaises(layout.PreflightError):
                layout.require_preflight(**bad)

    def test_mode_a_all_presets_across_256g_512g_1tb(self) -> None:
        for total_gib in (256, 512, 1024):
            parts, _ = make_stock_partitions(total_gib)
            prim, bkup, total_blocks, bkup_off = make_synthetic_disk(parts, total_gib=total_gib)
            gpt = layout.parse_gpt_bytes(bytes(prim), lba_bytes=LBA)

            # Preset 1: macOS + HyperOS
            p1 = layout.plan_layout(gpt, preset="macos_hyperos", macos_gib=64)
            self.assertEqual(p1["mode"], "mode_a")
            self.assertTrue(p1["gpt_writable"])
            self.assertEqual([x["name"] for x in p1["new_partitions"]], ["macos_esp", "macos"])
            self.assertEqual(p1["esp_partition"]["size_mib"], 1024)
            self.assertEqual(p1["macos_partition"]["size_gib"], 64)

            # Preset 2: macOS + HyperOS + Linux (linux_rootfs >= 60 GiB)
            p2 = layout.plan_layout(gpt, preset="macos_hyperos_linux", macos_gib=48, linux_rootfs_gib=64)
            self.assertEqual(
                [x["name"] for x in p2["new_partitions"]],
                ["macos_esp", "macos", "linux_rootfs", "linux_data"],
            )
            self.assertEqual(p2["macos_partition"]["size_gib"], 48)
            self.assertEqual(p2["linux_rootfs_gib"], 64)

            # Preset 3: Pure macOS (supports Chinese alias)
            p3 = layout.plan_layout(gpt, preset="纯 macOS")
            self.assertEqual(p3["preset"], "pure_macos")
            self.assertGreaterEqual(p3["macos_gib"], total_gib - 20)
            self.assertEqual(p3["esp_partition"]["size_mib"], 1024)

            # Bounds check (<40 GiB macos, <60 GiB linux_rootfs rejected)
            with self.assertRaises(layout.LayoutError):
                layout.plan_layout(gpt, preset="macos_hyperos", macos_gib=39)
            with self.assertRaises(layout.LayoutError):
                layout.plan_layout(gpt, preset="macos_hyperos_linux", macos_gib=40, linux_rootfs_gib=59)

            # Binary GPT mutation + backup-before-primary write order + CRC32 verification
            new_p, new_b = layout.build_repartitioned_gpt(bytes(prim), bytes(bkup), p2, lba_bytes=LBA)
            with tempfile.TemporaryDirectory(prefix="piano-gpt-write-") as td:
                disk_file = Path(td) / "lun0.img"
                # Sparse backing file covering primary + backup
                with disk_file.open("wb") as fh:
                    fh.truncate(total_blocks * LBA)
                    fh.seek(0)
                    fh.write(prim)
                    fh.seek(bkup_off)
                    fh.write(bkup)

                trace: list[str] = []
                layout.write_gpt_pair(
                    disk_file,
                    new_p,
                    new_b,
                    backup_offset_bytes=bkup_off,
                    lba_bytes=LBA,
                    trace=trace,
                )
                self.assertEqual(trace, ["write_backup", "write_primary"])
                reparsed = layout.read_gpt(disk_file, lba_bytes=LBA)
                names = [p["name"] for p in reparsed["partitions"]]
                self.assertEqual(
                    names,
                    ["xbl_a", "super", "metadata", "persist", "userdata", "macos_esp", "macos", "linux_rootfs", "linux_data"],
                )
                # Verify partitions before userdata stayed byte-for-byte identical in entry table
                self.assertEqual(new_p[2 * LBA:2 * LBA + 4 * 128], bytes(prim[2 * LBA:2 * LBA + 4 * 128]))

    def test_mode_b_windows_hard_lock_and_small_esp_degradation(self) -> None:
        mac_blocks = 50 * GIB // LBA
        parts = [
            (1, "xbl_a", 64, 1023, layout.LINUX_FS_GUID),
            (2, "super", 1024, 2_000_000, layout.LINUX_FS_GUID),
            (3, "userdata", 2_000_001, 20_000_000, layout.LINUX_FS_GUID),
            (4, "esp", 20_000_001, 20_000_001 + (260 * MIB // LBA) - 1, layout.EFI_SYSTEM_GUID),
            (5, "windows", 21_000_000, 21_000_000 + (150 * GIB // LBA) - 1, layout.MICROSOFT_BASIC_DATA_GUID),
            (6, "macos", 65_000_000, 65_000_000 + mac_blocks - 1, layout.APFS_TYPE_GUID),
        ]
        prim, bkup, _, _ = make_synthetic_disk(parts, total_gib=512)
        gpt = layout.parse_gpt_bytes(bytes(prim), lba_bytes=LBA)

        # Even if Pure macOS is requested, presence of windows forces Mode B RO GPT
        plan = layout.plan_layout(gpt, preset="pure_macos", esp_free_bytes=220 * MIB)
        self.assertEqual(plan["mode"], "mode_b")
        self.assertFalse(plan["gpt_writable"])
        self.assertEqual(plan["esp_budget"]["backup_compression"], "zstd")
        # 220 MiB free: core(88 MiB) + zstd_backup(96 MiB) = 184 MiB -> fits core, drops --keep-prev & piano-self-image
        self.assertFalse(plan["esp_budget"]["keep_prev"])
        self.assertFalse(plan["esp_budget"]["self_image"])
        self.assertEqual(plan["esp_budget"]["dropped_features"], ["--keep-prev", "piano-self-image"])

        with self.assertRaises(layout.ProtectedPartitionError):
            layout.build_repartitioned_gpt(bytes(prim), bytes(bkup), plan, lba_bytes=LBA)

        # Moderately tight ESP (260 MiB): keeps --keep-prev (64 MiB), drops piano-self-image (96 MiB)
        plan_mid = layout.plan_layout(gpt, preset="macos_hyperos", esp_free_bytes=260 * MIB)
        self.assertTrue(plan_mid["esp_budget"]["keep_prev"])
        self.assertFalse(plan_mid["esp_budget"]["self_image"])
        self.assertEqual(plan_mid["esp_budget"]["dropped_features"], ["piano-self-image"])

        # Too small ESP (< core + firmware + zstd backup) must fail closed
        with self.assertRaises(layout.InsufficientEspSpaceError):
            layout.plan_layout(gpt, preset="macos_hyperos", esp_free_bytes=120 * MIB)

    def test_esp_sandbox_and_real_device_confirm_guard(self) -> None:
        with tempfile.TemporaryDirectory(prefix="piano-esp-sb-") as td:
            esp = Path(td)
            self.assertEqual(
                layout.assert_esp_write_allowed(esp, "EFI/UniXNU/kernel.macho"),
                (esp / "EFI/UniXNU/kernel.macho").resolve(),
            )
            self.assertEqual(
                layout.assert_esp_write_allowed(esp, "EFI/piano-installer/backup/boot_a.img"),
                (esp / "EFI/piano-installer/backup/boot_a.img").resolve(),
            )
            for forbidden in (
                "EFI/Microsoft/Boot/bootmgfw.efi",
                "efi/ubuntu/grubaa64.efi",
                "EFI/debian/shim.efi",
                "EFI/systemd/systemd-bootaa64.efi",
                "loader/loader.conf",
                "../escape.txt",
            ):
                with self.assertRaises(layout.ProtectedPartitionError, msg=forbidden):
                    layout.assert_esp_write_allowed(esp, forbidden)

        with self.assertRaises(layout.ProtectedPartitionError):
            layout.write_gpt_pair(
                Path("/dev/sda"),
                b"x",
                b"y",
                backup_offset_bytes=0,
                confirm_tablet=False,
            )

    def test_write_gpt_pair_partial_write_loop_and_blockdev_toggle(self) -> None:
        from types import SimpleNamespace
        from unittest.mock import patch

        parts, total_blocks = make_stock_partitions(512)
        prim, bkup, _, bkup_off = make_synthetic_disk(parts, total_gib=512)
        gpt = layout.parse_gpt_bytes(bytes(prim), lba_bytes=LBA)
        plan = layout.plan_layout(gpt, preset="macos_hyperos", macos_gib=64)
        new_p, new_b = layout.build_repartitioned_gpt(bytes(prim), bytes(bkup), plan, lba_bytes=LBA)

        with tempfile.TemporaryDirectory(prefix="piano-partial-") as td:
            disk_file = Path(td) / "lun0.img"
            with disk_file.open("wb") as fh:
                fh.truncate(total_blocks * LBA)
                fh.seek(0)
                fh.write(prim)
                fh.seek(bkup_off)
                fh.write(bkup)

            orig_write = layout.os.write

            def short_write(fd: int, data) -> int:
                # Force partial 512-byte writes to verify _write_all loops to completion
                mv = memoryview(data)
                return orig_write(fd, mv[:min(512, len(mv))])

            with patch.object(layout.os, "write", side_effect=short_write):
                layout.write_gpt_pair(
                    disk_file,
                    new_p,
                    new_b,
                    backup_offset_bytes=bkup_off,
                    lba_bytes=LBA,
                )
            reparsed = layout.read_gpt(disk_file, lba_bytes=LBA)
            self.assertEqual([p["name"] for p in reparsed["partitions"]][-2:], ["macos_esp", "macos"])

            # Verify blockdev --setrw and --rereadpt are invoked when _is_block_device is True & confirm_tablet=True
            sub_calls: list[list[str]] = []

            def fake_sub(cmd, **kwargs):
                sub_calls.append(list(cmd))
                return SimpleNamespace(returncode=0, stdout="", stderr="")

            with (
                patch.object(layout, "_is_block_device", return_value=True),
                patch.object(layout.subprocess, "run", side_effect=fake_sub),
            ):
                layout.write_gpt_pair(
                    disk_file,
                    new_p,
                    new_b,
                    backup_offset_bytes=bkup_off,
                    lba_bytes=LBA,
                    confirm_tablet=True,
                )
            self.assertEqual(sub_calls[0][:2], ["blockdev", "--setrw"])
            self.assertEqual(sub_calls[1][:2], ["blockdev", "--rereadpt"])


if __name__ == "__main__":
    unittest.main()
