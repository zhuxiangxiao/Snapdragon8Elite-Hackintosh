#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for Milestone M3: identity, AVB RSA-4096, boot_slot 0x7F, restore-android, transport, and setup_server."""
from __future__ import annotations

import hashlib
import http.server
import io
import json
import os
import struct
import sys
import tempfile
import threading
import unittest
import uuid
import zlib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tooling.installer import (  # noqa: E402
    avbtool,
    boot_slot,
    identity,
    layout,
    main as installer_main,
    setup_server,
    tablet,
    transport,
)

LBA = 4096
BOOT_PART = boot_slot.BOOT_PARTITION_BYTES


def _align(n: int, a: int = 4096) -> int:
    return ((n + a - 1) // a) * a


def make_synthetic_selector() -> bytes:
    """Build a valid synthetic selector.bin passing pack-selector.py validation."""
    code = bytearray(128)
    m_off = len(code)
    meta = bytearray(96)
    meta[0:16] = b"PIANO-UEFI-SEL1\0"
    meta[80:96] = b"PIANO-SW-SEL-V1\0"
    args = b"bootmonitor.bootmode=recovery\0bootmonitor.bootmode=poweroff_cg\0"
    pre_stack = code + meta + args
    pad = bytes((-len(pre_stack)) % 16)
    stack = bytes(8192 + 16)
    return bytes(pre_stack + pad + stack)


def make_synthetic_arm64_kernel(size: int = 256 * 1024, image_size: int | None = None) -> bytes:
    k = bytearray(size)
    k[0:2] = b"MZ"
    k[56:60] = b"ARMd"
    # Branch to offset 64: imm = (64 - 4) // 4 = 15 -> 0x1400000F
    code1 = 0x1400000F
    eff_img_sz = image_size if image_size is not None else (size + 65536)
    struct.pack_into("<IQQQ", k, 4, code1, 0, eff_img_sz, 0x0A)
    return bytes(k)


def make_v4_boot_img(kernel: bytes, ramdisk: bytes = b"") -> bytes:
    hdr = bytearray(1584)
    hdr[:8] = b"ANDROID!"
    struct.pack_into("<4I", hdr, 8, len(kernel), len(ramdisk), 0, 1584)
    struct.pack_into("<I", hdr, 40, 4)
    hdr[44:50] = b"piano!"
    out = bytes(hdr) + bytes(4096 - len(hdr))
    for part in (kernel, ramdisk):
        out += part + bytes((-len(part)) % 4096)
    return out


def make_gpt_disk_image(
    partitions: list[tuple[int, str, int, int, str]],
    *,
    total_lbas: int = 512,
    lba_bytes: int = LBA,
    num_entries: int = 128,
) -> tuple[Path, int, int]:
    """Create a full sparse-sized GPT disk image on disk and return (bytes, backup_entries_lba, backup_hdr_lba)."""
    entry_size = 128
    table_bytes = num_entries * entry_size
    table_lbas = (table_bytes + lba_bytes - 1) // lba_bytes
    first_usable = 2 + table_lbas
    backup_lba = total_lbas - 1
    backup_entries_lba = backup_lba - table_lbas
    last_usable = backup_entries_lba - 1

    entries = bytearray(table_bytes)
    for num, name, fl, ll, tguid in partitions:
        off = (num - 1) * entry_size
        entries[off:off + 16] = uuid.UUID(tguid).bytes_le
        entries[off + 16:off + 32] = uuid.uuid4().bytes_le
        struct.pack_into("<QQQ", entries, off + 32, fl, ll, 0)
        enc = name.encode("utf-16-le")
        entries[off + 56:off + 56 + len(enc)] = enc

    entries_crc = zlib.crc32(entries) & 0xFFFFFFFF
    dguid = uuid.uuid4().bytes_le

    def make_hdr(cur: int, alt: int, ent: int) -> bytes:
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
            cur,
            alt,
            first_usable,
            last_usable,
            dguid,
            ent,
            num_entries,
            entry_size,
            entries_crc,
        )
        struct.pack_into("<I", hdr, 16, zlib.crc32(hdr[:92]) & 0xFFFFFFFF)
        return bytes(hdr)

    disk = bytearray(total_lbas * lba_bytes)
    disk[510:512] = b"\x55\xaa"
    disk[lba_bytes:2 * lba_bytes] = make_hdr(1, backup_lba, 2)
    disk[2 * lba_bytes:2 * lba_bytes + table_bytes] = entries
    disk[backup_entries_lba * lba_bytes:backup_entries_lba * lba_bytes + table_bytes] = entries
    disk[backup_lba * lba_bytes:(backup_lba + 1) * lba_bytes] = make_hdr(backup_lba, 1, backup_entries_lba)
    return disk, backup_entries_lba * lba_bytes, backup_lba * lba_bytes


class TestInstallerBootSlot(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._td = tempfile.TemporaryDirectory(prefix="piano-m3-keys-")
        cls.esp_for_keys = Path(cls._td.name) / "esp"
        cls.esp_for_keys.mkdir(parents=True)
        cls.avb_key = identity.ensure_avb_key(cls.esp_for_keys)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._td.cleanup()

    def test_identity_3codes_and_rsa4096_key(self) -> None:
        with tempfile.TemporaryDirectory(prefix="piano-id-") as td:
            env_p = Path(td) / "machine.env"
            id1 = identity.ensure_device_identity(env_p)
            self.assertEqual(len(id1["PIANO_SERIAL"]), 10)
            self.assertEqual(len(id1["PIANO_MLB"]), 17)
            self.assertEqual(len(id1["PIANO_ROM"]), 12)
            self.assertEqual(os.stat(env_p).st_mode & 0o777, 0o600)
            # Idempotent re-read
            id2 = identity.ensure_device_identity(env_p)
            self.assertEqual(id1, id2)

        self.assertEqual(os.stat(self.avb_key).st_mode & 0o777, 0o600)
        n, e = identity.extract_rsa4096_numbers(self.avb_key)
        self.assertGreater(n.bit_length(), 3072)
        self.assertEqual(e, 65537)

    def test_avb_sign_verify_combined_boot_a_and_95mib_gate(self) -> None:
        with tempfile.TemporaryDirectory(prefix="piano-boota-") as td:
            root = Path(td)
            sel_path = root / "selector.bin"
            sel_path.write_bytes(make_synthetic_selector())

            uefi_path = root / "uefi_boot.img"
            uefi_path.write_bytes(make_v4_boot_img(b"MZ" + os.urandom(128 * 1024)))

            stock_unsigned = make_v4_boot_img(make_synthetic_arm64_kernel(), ramdisk=os.urandom(32768))
            stock_path = root / "stock_boot_a.img"
            stock_path.write_bytes(stock_unsigned)
            props = {
                "com.android.build.boot.os_version": "15",
                "com.android.build.boot.security_patch": "2026-02-01",
            }
            avbtool.add_hash_footer(
                image_path=stock_path,
                partition_name="boot",
                partition_size=BOOT_PART,
                key_path=self.avb_key,
                rollback_index=1769904000,
                props=props,
            )
            ver_stock = avbtool.verify_image(stock_path, key_path=self.avb_key, expected_partition_size=BOOT_PART)
            self.assertEqual(ver_stock["props"], props)

            # Build & self-sign combined boot_a
            signed_out = root / "combined_boot_a.img"
            res = boot_slot.build_and_sign_boot_a(
                stock_boot_a=stock_path,
                selector_bin=sel_path,
                uefi_boot=uefi_path,
                key_path=self.avb_key,
                out_signed=signed_out,
            )
            self.assertLessEqual(res["unsigned_bytes"], boot_slot.UNSIGNED_LIMIT)
            self.assertEqual(res["signed_bytes"], BOOT_PART)
            self.assertEqual(res["props"], props)
            self.assertEqual(res["rollback_index"], 1769904000)

            # Tampering must fail verification
            tampered = bytearray(signed_out.read_bytes())
            tampered[4096 + 64] ^= 0xFF
            tampered_p = root / "tampered.img"
            tampered_p.write_bytes(tampered)
            with self.assertRaises(avbtool.AvbError):
                avbtool.verify_image(tampered_p, key_path=self.avb_key)

            # 95 MiB OTA gate refusal: stock kernel + ramdisk > 95 MiB fails before signing
            huge_ramdisk = b"\xAA" * (95 * 1024 * 1024)
            huge_unsigned = make_v4_boot_img(make_synthetic_arm64_kernel(), ramdisk=huge_ramdisk)
            huge_path = root / "huge_boot_a.img"
            # Note: huge_unsigned already exceeds UNSIGNED_LIMIT; wrap with stock footer structure > 95 MiB
            if len(huge_unsigned) < BOOT_PART - 8192:
                huge_path.write_bytes(huge_unsigned)
                avbtool.add_hash_footer(
                    image_path=huge_path,
                    partition_name="boot",
                    partition_size=BOOT_PART,
                    key_path=self.avb_key,
                    rollback_index=1769904000,
                    props=props,
                )
                with self.assertRaises(boot_slot.BootSlotError):
                    boot_slot.build_and_sign_boot_a(
                        stock_boot_a=huge_path,
                        selector_bin=sel_path,
                        uefi_boot=uefi_path,
                        key_path=self.avb_key,
                        out_signed=root / "never.img",
                    )

    def test_stock_backup_non_overwrite_and_zstd(self) -> None:
        with tempfile.TemporaryDirectory(prefix="piano-bkup-") as td:
            esp = Path(td) / "esp"
            esp.mkdir()
            luns = {
                f"lun{i}": {"primary": os.urandom(8192), "backup": os.urandom(8192)}
                for i in range(6)
            }
            parts = {
                "boot_a": b"BOOT_A_ORIG" * 512,
                "init_boot_a": b"INIT_BOOT_A_ORIG" * 256,
                "vendor_boot_a": b"VENDOR_BOOT_A_ORIG" * 256,
            }
            r1 = boot_slot.backup_stock(esp, lun_gpts=luns, partitions=parts, compress_zstd=True)
            self.assertEqual(r1["status"], "created")
            manifest_p = esp / "EFI/piano-installer/backup/manifest.json"
            self.assertTrue(manifest_p.is_file())
            self.assertTrue((esp / "EFI/piano-installer/backup/boot_a.img.zst").is_file())

            # Second call with different bytes MUST NOT overwrite initial stock backup
            modified_parts = dict(parts, boot_a=b"MODIFIED_NEW" * 512)
            r2 = boot_slot.backup_stock(esp, lun_gpts=luns, partitions=modified_parts, compress_zstd=True)
            self.assertEqual(r2["status"], "preserved_existing")
            self.assertEqual(
                r2["manifest"]["files"]["boot_a.img.zst"]["raw_sha256"],
                boot_slot.sha256_bytes(parts["boot_a"]),
            )

    def test_o_direct_slot_a_0x7f_and_restore_android(self) -> None:
        with tempfile.TemporaryDirectory(prefix="piano-slot-") as td:
            root = Path(td)
            esp = root / "esp"
            esp.mkdir()

            # Create 6 synthetic LUN disk images (LUN4 carries boot_a)
            lun_targets = {}
            lun_blobs = {}
            for i in range(6):
                if i == 4:
                    parts = [
                        (12, "boot_b", 50, 59, layout.LINUX_FS_GUID),
                        (13, "boot_a", 60, 69, layout.LINUX_FS_GUID),
                        (14, "vendor_boot_a", 70, 79, layout.LINUX_FS_GUID),
                    ]
                else:
                    parts = [(1, f"p{i}", 50, 100, layout.LINUX_FS_GUID)]
                raw_disk, b_ent_off, b_hdr_off = make_gpt_disk_image(parts, total_lbas=256)
                dpath = root / f"lun{i}.img"
                dpath.write_bytes(raw_disk)
                lun_targets[f"lun{i}"] = {"device": dpath, "backup_offset_bytes": b_ent_off}
                lun_blobs[f"lun{i}"] = {
                    "primary": bytes(raw_disk[:(2 + 4) * LBA]),
                    "backup": bytes(raw_disk[b_ent_off:]),
                }

            part_files = {}
            orig_bytes = {}
            for pname in ("boot_a", "init_boot_a", "vendor_boot_a"):
                p = root / f"{pname}.bin"
                data = (pname.encode() * 1024)[:4096]
                p.write_bytes(data)
                part_files[pname] = p
                orig_bytes[pname] = data

            # Back up initial stock state (zstd compressed)
            boot_slot.backup_stock(esp, lun_gpts=lun_blobs, partitions=orig_bytes, compress_zstd=True)

            # Mark slot A 0x7F on LUN4
            slot_res = boot_slot.mark_slot_a_active_successful(lun_targets["lun4"]["device"], lba_bytes=LBA)
            self.assertEqual(slot_res["attr_byte"], "0x7f")
            self.assertEqual(slot_res["boot_a_index"], 13)

            # Verify BOTH primary and backup GPT entries have attribute byte 0x7F & valid CRC32
            lun4_bytes = lun_targets["lun4"]["device"].read_bytes()
            parsed = layout.parse_gpt_bytes(lun4_bytes, lba_bytes=LBA)
            boot_a_entry = next(p for p in parsed["partitions"] if p["name"] == "boot_a")
            self.assertEqual((boot_a_entry["attributes"] >> 48) & 0xFF, 0x7F)
            b_ent_off = lun_targets["lun4"]["backup_offset_bytes"]
            self.assertEqual(lun4_bytes[b_ent_off + 12 * 128 + 54], 0x7F)

            # Mutate boot_a partition file & set sdam@7100 flag to 0xA5 (default Android + once Android)
            part_files["boot_a"].write_bytes(b"COMBINED" * 512)
            sdam = root / "sdam_nvmem"
            sdam_buf = bytearray(256)
            sdam_buf[0x49] = 0xA5
            sdam.write_bytes(sdam_buf)

            # Restore Android
            rest = boot_slot.restore_android(
                esp,
                partition_targets=part_files,
                lun_targets=lun_targets,
                sdam_nvmem=sdam,
                lba_bytes=LBA,
            )
            self.assertEqual(part_files["boot_a"].read_bytes(), orig_bytes["boot_a"])
            self.assertEqual(len(rest["restored_luns"]), 6)
            self.assertEqual(sdam.read_bytes()[0x49], 0x00)
            # LUN4 boot_a attributes restored back to 0x00
            reparsed_after = layout.read_gpt(lun_targets["lun4"]["device"], lba_bytes=LBA)
            boot_a_after = next(p for p in reparsed_after["partitions"] if p["name"] == "boot_a")
            self.assertEqual((boot_a_after["attributes"] >> 48) & 0xFF, 0x00)

            # Foreign sdam byte (not ours) must be refused
            sdam_buf[0x49] = 0x5A
            sdam.write_bytes(sdam_buf)
            with self.assertRaises(boot_slot.BootSlotError):
                boot_slot.clear_sdam_bootflag(sdam)

            # Real /dev/* guard without confirm_tablet
            with self.assertRaises(layout.ProtectedPartitionError):
                boot_slot.mark_slot_a_active_successful(Path("/dev/sde"), confirm_tablet=False)

    def test_transport_resumable_download_proxy_date_and_sanitize(self) -> None:
        self.assertIn("<redacted>", transport.sanitize_text("http://user:pass123@proxy.example:8080"))  # privacy-scan: ok
        self.assertIn("<MAC>", transport.sanitize_text("mac 02:11:22:33:44:55"))  # privacy-scan: ok
        with self.assertRaises(transport.TransportError):
            transport.normalize_http_proxy("socks5://127.0.0.1:1080")
        self.assertEqual(transport.normalize_http_proxy("127.0.0.1:8080"), "http://127.0.0.1:8080")

        payload = b"0123456789ABCDEF" * 1024

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, fmt, *args):
                pass

            def do_HEAD(self):
                self.send_response_only(200)
                self.send_header("Date", "Fri, 25 Dec 2026 12:34:56 GMT")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()

            def do_GET(self):
                rng = self.headers.get("Range")
                if rng and rng.startswith("bytes="):
                    start = int(rng.split("=", 1)[1].split("-", 1)[0])
                    part = payload[start:]
                    self.send_response(206)
                    self.send_header("Content-Range", f"bytes {start}-{len(payload) - 1}/{len(payload)}")
                    self.send_header("Content-Length", str(len(part)))
                    self.end_headers()
                    self.wfile.write(part)
                else:
                    self.send_response(200)
                    self.send_header("Content-Length", str(len(payload)))
                    self.end_headers()
                    self.wfile.write(payload)

        srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        try:
            url = f"http://127.0.0.1:{srv.server_address[1]}/test.bin"
            clk = transport.sync_clock_from_http_date(url)
            self.assertTrue(clk["clock_synced"])
            self.assertEqual(clk["date"], "2026-12-25T12:34:56Z")

            with tempfile.TemporaryDirectory(prefix="piano-dl-") as td:
                dest = Path(td) / "test.bin"
                # Seed partial file to exercise Range resume
                dest.with_name("test.bin.part").write_bytes(payload[:4096])
                dl = transport.download_resumable(
                    url,
                    dest,
                    expected_sha256=hashlib.sha256(payload).hexdigest(),
                )
                self.assertEqual(dl["resumed_from"], 4096)
                self.assertEqual(dest.read_bytes(), payload)
        finally:
            srv.shutdown()
            srv.server_close()

    def test_setup_server_ipc_protocol_and_end_to_end_transaction(self) -> None:
        with tempfile.TemporaryDirectory(prefix="piano-e2e-") as td:
            root = Path(td)
            esp = root / "esp"
            esp.mkdir()

            # Build synthetic LUN0 (Mode B with windows + macos + esp so it fits in small test image) + LUN4
            total_lbas_0 = 32768  # 128 MiB header geometry test, macos size overridden via mock/small check?
            # Use Mode A on synthetic 512 GiB sparse file (0 bytes on disk thanks to truncate!)
            total_gib = 512
            total_blocks_0 = (total_gib * (1 << 30)) // LBA
            last_usable_0 = total_blocks_0 - 1 - 4 - 1
            parts0 = [
                (1, "xbl_a", 64, 1023, layout.LINUX_FS_GUID),
                (2, "super", 1024, 2_000_000, layout.LINUX_FS_GUID),
                (3, "userdata", 2_000_001, last_usable_0, layout.LINUX_FS_GUID),
            ]
            # Build header/backup blobs directly without allocating 512 GiB RAM
            from tools.tests.test_installer_layout import make_synthetic_disk

            prim0, bkup0, _, b_ent_off_0 = make_synthetic_disk(parts0, total_gib=total_gib)
            lun_devices = {}
            lun0_file = root / "lun0.img"
            with lun0_file.open("wb") as fh:
                fh.truncate(total_blocks_0 * LBA)
                fh.seek(0)
                fh.write(prim0)
                fh.seek(b_ent_off_0)
                fh.write(bkup0)
            lun_devices["lun0"] = {
                "device": lun0_file,
                "lba_bytes": LBA,
                "primary_bytes": len(prim0),
                "backup_offset_bytes": b_ent_off_0,
                "backup_bytes": len(bkup0),
            }
            for i in range(1, 6):
                p_list = (
                    [(13, "boot_a", 50, 59, layout.LINUX_FS_GUID)]
                    if i == 4
                    else [(1, f"p{i}", 50, 100, layout.LINUX_FS_GUID)]
                )
                raw_d, be_off, _ = make_gpt_disk_image(p_list, total_lbas=256)
                lf = root / f"lun{i}.img"
                lf.write_bytes(raw_d)
                lun_devices[f"lun{i}"] = {
                    "device": lf,
                    "lba_bytes": LBA,
                    "primary_bytes": 6 * LBA,
                    "backup_offset_bytes": be_off,
                    "backup_bytes": len(raw_d) - be_off,
                }

            sel_p = root / "selector.bin"
            sel_p.write_bytes(make_synthetic_selector())
            uefi_p = root / "uefi_boot.img"
            uefi_p.write_bytes(make_v4_boot_img(b"MZ" + os.urandom(128 * 1024)))

            boot_a_p = root / "boot_a.img"
            stock_boot = make_v4_boot_img(make_synthetic_arm64_kernel(), ramdisk=os.urandom(16384))
            boot_a_p.write_bytes(stock_boot)
            avbtool.add_hash_footer(
                image_path=boot_a_p,
                partition_name="boot",
                partition_size=BOOT_PART,
                key_path=self.avb_key,
                rollback_index=1769904000,
                props={"com.android.build.boot.security_patch": "2026-02-01"},
            )
            init_boot_p = root / "init_boot_a.img"
            init_boot_p.write_bytes(b"INITBOOT" * 512)
            vendor_boot_p = root / "vendor_boot_a.img"
            vendor_boot_p.write_bytes(b"VENDORBOOT" * 512)
            sdam_p = root / "sdam"
            sdam_p.write_bytes(bytes(256))

            disk = tablet.DiskTarget(
                esp_root=esp,
                lun_devices=lun_devices,
                partition_devices={
                    "boot_a": boot_a_p,
                    "init_boot_a": init_boot_p,
                    "vendor_boot_a": vendor_boot_p,
                },
                sdam_nvmem=sdam_p,
                selector_bin=sel_p,
                uefi_boot=uefi_p,
                work_dir=root / "work",
            )
            telem = tablet.TelemetrySnapshot(
                battery_pct=88,
                ac_online=True,
                unlocked=True,
                slot="a",
                esp_free_bytes=1024 * (1 << 20),
                esp_total_bytes=1024 * (1 << 20),
            )
            orch = tablet.InstallerOrchestrator(disk, telem)
            out_buf = io.StringIO()
            srv = setup_server.SetupServer(
                orch,
                out_stream=out_buf,
                wifi_scanner=lambda: [{"ssid": "TestNet", "rssi": -45, "secured": True}],
                wifi_connector=lambda s, p, prx: {
                    "event": "wifi_status",
                    "connected": True,
                    "ssid": s,
                    "ip": "192.0.2.10",
                    "proxy": prx,
                    "clock_synced": True,
                    "date": "2026-12-25T12:00:00Z",
                },
            )

            cmds = [
                {"cmd": "probe"},
                {"cmd": "set_mode", "mode": "clean_install", "preset": "macos_hyperos", "macos_gib": 64},
                {"cmd": "wifi_scan"},
                {"cmd": "wifi_connect", "ssid": "TestNet", "password": "example_pass", "proxy": "127.0.0.1:8080"},  # privacy-scan: ok
                {"cmd": "plan_preview"},
                # Missing confirm must emit error, not write
                {"cmd": "install", "mode": "clean_install", "preset": "macos_hyperos", "macos_gib": 64, "confirm": False},
                {"cmd": "install", "mode": "clean_install", "preset": "macos_hyperos", "macos_gib": 64, "confirm": True},
                {"cmd": "restore_android", "confirm": True},
            ]
            srv.serve(io.StringIO("\n".join(json.dumps(c) for c in cmds) + "\n"))

            events = [json.loads(ln) for ln in out_buf.getvalue().splitlines() if ln.strip()]
            ev_names = [e["event"] for e in events]
            self.assertIn("state", ev_names)
            self.assertIn("wifi_list", ev_names)
            self.assertIn("wifi_status", ev_names)
            self.assertIn("plan", ev_names)
            self.assertIn("error", ev_names)  # confirm=False error
            self.assertEqual(ev_names.count("done"), 2)
            # Confirm restore_android restored stock boot_a exactly
            self.assertEqual(boot_a_p.read_bytes()[:len(stock_boot)], stock_boot)

    def test_cli_preflight_and_dry_run_slot(self) -> None:
        self.assertEqual(installer_main.main(["preflight", "--slot", "a", "--unlocked", "yes", "--battery", "50"]), 0)
        self.assertEqual(installer_main.main(["preflight", "--slot", "b", "--unlocked", "yes", "--battery", "50"]), 1)
        self.assertEqual(installer_main.main(["mark-slot-a", "--lun", "/dev/sde", "--dry-run"]), 0)

    def test_piano_setup_subprocess_and_ui_ipc(self) -> None:
        import subprocess
        from tools.tests.test_installer_layout import make_synthetic_disk

        ui_bin = REPO_ROOT / "out" / "installer-ui" / "host" / "piano-installer-ui"
        piano_setup = REPO_ROOT / "tooling" / "installer" / "piano-setup"
        self.assertTrue(os.access(piano_setup, os.X_OK))

        with tempfile.TemporaryDirectory(prefix="piano-setup-ui-") as td:
            root = Path(td)
            esp = root / "esp"
            esp.mkdir()
            total_gib = 512
            total_blocks = (total_gib * (1 << 30)) // LBA
            last_usable = total_blocks - 1 - 4 - 1
            parts = [
                (1, "xbl_a", 64, 1023, layout.LINUX_FS_GUID),
                (2, "super", 1024, 2_000_000, layout.LINUX_FS_GUID),
                (3, "userdata", 2_000_001, last_usable, layout.LINUX_FS_GUID),
            ]
            prim, bkup, _, b_ent_off = make_synthetic_disk(parts, total_gib=total_gib)
            lun0 = root / "lun0.img"
            with lun0.open("wb") as fh:
                fh.truncate(total_blocks * LBA)
                fh.seek(0)
                fh.write(prim)
                fh.seek(b_ent_off)
                fh.write(bkup)

            # Direct subprocess test of piano-setup (and symlinked via PIANO_REPO_ROOT)
            symlink_setup = root / "piano-setup-link"
            symlink_setup.symlink_to(piano_setup)
            env = dict(os.environ, PIANO_REPO_ROOT=str(REPO_ROOT))
            proc = subprocess.run(
                [sys.executable, str(symlink_setup), "--esp-mount", str(esp), "--lun0", str(lun0), "--dry-run"],
                input='{"cmd":"probe"}\n{"cmd":"plan_preview"}\n',
                capture_output=True,
                text=True,
                env=env,
                check=True,
            )
            lines = [json.loads(ln) for ln in proc.stdout.splitlines() if ln.strip()]
            self.assertEqual([ln["event"] for ln in lines], ["state", "plan"])

            # Live IPC handshake with real compiled piano-installer-ui if present
            if ui_bin.is_file():
                script = root / "actions.jsonl"
                actions = [
                    {"action": "wait_ipc", "event": "state"},
                    {"action": "click", "target": "btn_next"},
                    {"action": "click", "target": "btn_next"},
                    {"action": "click", "target": "btn_next"},
                    {"action": "wait_ipc", "event": "plan"},
                ]
                script.write_text("\n".join(json.dumps(a) for a in actions) + "\n", encoding="utf-8")
                ipc_cmd = f"{sys.executable} {piano_setup} --esp-mount {esp} --lun0 {lun0} --dry-run"
                subprocess.run(
                    [
                        str(ui_bin),
                        "--host",
                        "--backend",
                        "headless",
                        "--headless-script",
                        str(script),
                        "--ipc-cmd",
                        ipc_cmd,
                    ],
                    check=True,
                )

    def test_build_default_orchestrator_six_luns_and_auto_discovery(self) -> None:
        with tempfile.TemporaryDirectory(prefix="piano-orch-def-") as td:
            root = Path(td)
            esp = root / "esp"
            esp.mkdir()
            run_root = root / "run_piano"
            rel_dir = run_root / "release"
            (rel_dir / "firmware" / "selector").mkdir(parents=True)
            (rel_dir / "firmware" / "uefi").mkdir(parents=True)
            (rel_dir / "firmware" / "selector" / "selector.bin").write_bytes(b"sel")
            (rel_dir / "firmware" / "uefi" / "UEFI_BOOT.img").write_bytes(b"uefi")
            (run_root / "installer.img").write_bytes(b"inst")

            partlabel_dir = root / "by-partlabel"
            partlabel_dir.mkdir()
            macos_dev = partlabel_dir / "macos"
            macos_dev.write_bytes(b"")

            lun_devs = {}
            expected_offsets = {}
            for i in range(6):
                raw_d, be_off, _ = make_gpt_disk_image([(1, f"p{i}", 50, 100, layout.LINUX_FS_GUID)], total_lbas=256)
                lf = root / f"lun{i}.img"
                lf.write_bytes(raw_d)
                lun_devs[f"lun{i}"] = lf
                expected_offsets[f"lun{i}"] = be_off

            orch = setup_server.build_default_orchestrator(
                esp_mount=esp,
                lun_devs=lun_devs,
                run_root=run_root,
                partlabel_dir=partlabel_dir,
            )
            self.assertEqual(set(orch.disk.lun_devices.keys()), {f"lun{i}" for i in range(6)})
            for lun_name, expected_off in expected_offsets.items():
                got_off = orch.disk.lun_devices[lun_name]["backup_offset_bytes"]
                self.assertEqual(got_off, expected_off)
                self.assertGreater(got_off, 0)
            self.assertEqual(orch.disk.release_dir, rel_dir)
            self.assertEqual(orch.disk.macos_device, macos_dev)
            self.assertEqual(orch.disk.installer_img, run_root / "installer.img")
            self.assertEqual(orch.disk.selector_bin, rel_dir / "firmware" / "selector" / "selector.bin")
            self.assertEqual(orch.disk.uefi_boot, rel_dir / "firmware" / "uefi" / "UEFI_BOOT.img")

            # Raw unreadable-GPT image falls back to dev_size - 34*lba (non-zero)
            raw_no_gpt = root / "raw_lun.img"
            raw_no_gpt.write_bytes(bytes(100 * LBA))
            geo = setup_server.probe_lun_geometry(raw_no_gpt, LBA)
            self.assertEqual(geo["backup_offset_bytes"], (100 - 34) * LBA)

    def test_corrupted_pem_raises_avb_error(self) -> None:
        from types import SimpleNamespace
        from unittest.mock import patch

        with tempfile.TemporaryDirectory(prefix="piano-badpem-") as td:
            root = Path(td)
            bad_pem = root / "bad.pem"
            bad_pem.write_text("CORRUPTED NOT A PEM KEY\n", encoding="utf-8")
            img = root / "boot.img"
            img.write_bytes(make_v4_boot_img(make_synthetic_arm64_kernel()))
            avbtool.add_hash_footer(
                image_path=img,
                partition_name="boot",
                partition_size=BOOT_PART,
                key_path=self.avb_key,
                rollback_index=1,
            )

            with self.assertRaises(avbtool.AvbError):
                avbtool.verify_image(img, key_path=bad_pem)
            self.assertEqual(avbtool.main(["verify_image", "--image", str(img), "--key", str(bad_pem)]), 1)

            # Simulate cryptography installed and throwing ValueError on load_pem_private_key
            def _raise_val(_data, password=None):
                raise ValueError("Could not deserialize key data")

            fake_crypto = SimpleNamespace(
                hazmat=SimpleNamespace(
                    primitives=SimpleNamespace(
                        serialization=SimpleNamespace(
                            load_pem_private_key=_raise_val,
                            load_pem_public_key=_raise_val,
                        ),
                        hashes=SimpleNamespace(SHA256=lambda: None),
                        asymmetric=SimpleNamespace(
                            rsa=SimpleNamespace(RSAPrivateKey=object, RSAPublicKey=object),
                            padding=SimpleNamespace(PKCS1v15=lambda: None),
                        ),
                    )
                )
            )
            with patch.dict(sys.modules, {
                "cryptography": fake_crypto,
                "cryptography.hazmat": fake_crypto.hazmat,
                "cryptography.hazmat.primitives": fake_crypto.hazmat.primitives,
                "cryptography.hazmat.primitives.serialization": fake_crypto.hazmat.primitives.serialization,
                "cryptography.hazmat.primitives.hashes": fake_crypto.hazmat.primitives.hashes,
                "cryptography.hazmat.primitives.asymmetric": fake_crypto.hazmat.primitives.asymmetric,
            }):
                with self.assertRaises(avbtool.AvbError):
                    avbtool._load_key_modulus(bad_pem)
                with self.assertRaises(avbtool.AvbError):
                    avbtool._sign_pkcs1v15_sha256(bad_pem, b"payload")


if __name__ == "__main__":
    unittest.main()
