#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline unit tests for M2: pins/installer.lock.toml, tools/installer-build,
boot/installer/extract-stock.py, piano-self-image, piano-net, device, server, init.
"""
from __future__ import annotations

import contextlib
import gzip
import hashlib
import importlib.machinery
import importlib.util
import io
import json
import os
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
BOOT_INSTALLER = REPO / "boot/installer"


def load_py_module(name: str, path: Path):
    loader = importlib.machinery.SourceFileLoader(name, str(path))
    spec = importlib.util.spec_from_loader(name, loader)
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    return mod


extract_stock = load_py_module("extract_stock", BOOT_INSTALLER / "extract-stock.py")
installer_build = load_py_module("installer_build", REPO / "tools/installer-build")
self_image = load_py_module("piano_self_image", BOOT_INSTALLER / "piano-self-image")
acm_server = load_py_module("piano_acm_server", BOOT_INSTALLER / "server")


# ---------------------------------------------------------------------------
# Synthetic filesystem & super (liblp) builders for offline testing
# ---------------------------------------------------------------------------
def build_synthetic_ext4(files: dict[str, bytes], block_size: int = 4096) -> bytes:
    """Build a minimal valid extent-based ext4 filesystem image in memory."""
    # Layout (blocks): 0: sb(at +1024), 1: gdt, 2..9: inode table (64 inodes * 256B = 16KB = 4 blocks), 10+: data
    total_blocks = 512
    img = bytearray(total_blocks * block_size)
    inodes_per_group = 64
    inode_size = 256
    itable_blk = 2
    next_data_blk = 10

    # Superblock at offset 1024
    sb_off = 1024
    struct.pack_into("<I", img, sb_off + 0x00, inodes_per_group)       # s_inodes_count
    struct.pack_into("<I", img, sb_off + 0x04, total_blocks)           # s_blocks_count_lo
    struct.pack_into("<I", img, sb_off + 0x18, 2)                      # s_log_block_size -> 4096
    struct.pack_into("<I", img, sb_off + 0x20, 8192)                   # s_blocks_per_group
    struct.pack_into("<I", img, sb_off + 0x28, inodes_per_group)       # s_inodes_per_group
    struct.pack_into("<H", img, sb_off + 0x38, 0xEF53)                 # s_magic
    struct.pack_into("<I", img, sb_off + 0x4C, 1)                      # s_rev_level
    struct.pack_into("<H", img, sb_off + 0x58, inode_size)             # s_inode_size
    struct.pack_into("<I", img, sb_off + 0x60, 0x42)                   # s_feature_incompat (FILETYPE|EXTENTS)

    # Group descriptor 0 at block 1 (offset 4096)
    struct.pack_into("<I", img, block_size + 8, itable_blk)

    # Build directory tree structure
    dirs: dict[str, dict[str, object]] = {"": {}}
    for rel, content in sorted(files.items()):
        parts = [p for p in rel.strip("/").split("/") if p]
        cur = dirs[""]
        for idx, part in enumerate(parts):
            if idx == len(parts) - 1:
                cur[part] = content
            else:
                cur = cur.setdefault(part, {})

    next_ino = 11
    inode_map: dict[int, tuple[int, bytes]] = {}  # ino -> (mode, data)

    def alloc_tree(node: dict[str, object], ino: int, parent_ino: int):
        nonlocal next_ino
        dir_entries = [(".", ino, 2), ("..", parent_ino, 2)]
        for name, val in sorted(node.items()):
            child_ino = next_ino
            next_ino += 1
            if isinstance(val, dict):
                dir_entries.append((name, child_ino, 2))
                alloc_tree(val, child_ino, ino)
            else:
                dir_entries.append((name, child_ino, 1))
                inode_map[child_ino] = (0x81A4, val)
        dir_buf = bytearray()
        for idx, (name, child_ino, ftype) in enumerate(dir_entries):
            nb = name.encode("utf-8")
            rec_len = ((8 + len(nb) + 3) // 4) * 4
            if idx == len(dir_entries) - 1:
                # Pad last entry to fill block
                used = len(dir_buf) % block_size
                rec_len = block_size - used
            dir_buf += struct.pack("<IHBB", child_ino, rec_len, len(nb), ftype)
            dir_buf += nb
            dir_buf += b"\x00" * (rec_len - 8 - len(nb))
        inode_map[ino] = (0x41ED, bytes(dir_buf))

    alloc_tree(dirs[""], 2, 2)

    for ino, (mode, payload) in inode_map.items():
        nblocks = max(1, (len(payload) + block_size - 1) // block_size) if payload else 0
        start_blk = next_data_blk
        next_data_blk += nblocks
        if payload:
            img[start_blk * block_size:start_blk * block_size + len(payload)] = payload
        ino_off = itable_blk * block_size + (ino - 1) * inode_size
        struct.pack_into("<H", img, ino_off + 0, mode)
        struct.pack_into("<I", img, ino_off + 4, len(payload) & 0xFFFFFFFF)
        struct.pack_into("<I", img, ino_off + 32, 0x80000)  # EXT4_EXTENTS_FL
        struct.pack_into("<I", img, ino_off + 108, len(payload) >> 32)
        # Extent header + 1 extent at inode+40
        if nblocks:
            struct.pack_into("<HHHH", img, ino_off + 40, 0xF30A, 1, 4, 0)
            struct.pack_into("<IHHI", img, ino_off + 52, 0, nblocks, start_blk >> 32, start_blk & 0xFFFFFFFF)
        else:
            struct.pack_into("<HHHH", img, ino_off + 40, 0xF30A, 0, 4, 0)

    return bytes(img)


def build_synthetic_erofs(files: dict[str, bytes], block_size: int = 4096) -> bytes:
    """Build a minimal valid FLAT_PLAIN uncompressed EROFS image in memory."""
    meta_blkaddr = 1
    meta_off = meta_blkaddr * block_size
    data_blk = 16
    img = bytearray(256 * block_size)

    dirs: dict[str, dict[str, object]] = {"": {}}
    for rel, content in sorted(files.items()):
        parts = [p for p in rel.strip("/").split("/") if p]
        cur = dirs[""]
        for idx, part in enumerate(parts):
            if idx == len(parts) - 1:
                cur[part] = content
            else:
                cur = cur.setdefault(part, {})

    inode_records: list[tuple[int, int, bytes]] = []  # (nid, mode, payload)
    next_nid = 1

    def alloc_node(node: dict[str, object], nid: int, parent_nid: int):
        nonlocal next_nid
        children = [(".", nid, 2), ("..", parent_nid, 2)]
        for name, val in sorted(node.items()):
            cnid = next_nid
            next_nid += 1
            if isinstance(val, dict):
                children.append((name, cnid, 2))
                alloc_node(val, cnid, nid)
            else:
                children.append((name, cnid, 1))
                inode_records.append((cnid, stat.S_IFREG | 0o644, val))

        # Encode single-block directory
        nameoff_base = len(children) * 12
        names_buf = bytearray()
        dirents_buf = bytearray()
        for name, cnid, ftype in children:
            nb = name.encode("utf-8")
            nameoff = nameoff_base + len(names_buf)
            dirents_buf += struct.pack("<QHBB", cnid, nameoff, ftype, 0)
            names_buf += nb + b"\x00"
        dir_bytes = bytes(dirents_buf + names_buf)
        assert len(dir_bytes) <= block_size
        inode_records.append((nid, stat.S_IFDIR | 0o755, dir_bytes))

    root_nid = 0
    alloc_node(dirs[""], root_nid, root_nid)

    for nid, mode, payload in inode_records:
        nblks = max(1, (len(payload) + block_size - 1) // block_size) if payload else 0
        raw_blk = data_blk
        data_blk += nblks
        if payload:
            img[raw_blk * block_size:raw_blk * block_size + len(payload)] = payload
        off = meta_off + nid * 32
        # Compact 32-byte inode, datalayout=0 (FLAT_PLAIN)
        struct.pack_into("<HHHHIIIIHHI", img, off, 0, 0, mode, 1, len(payload), 0, raw_blk, nid + 1, 0, 0, 0)

    # Superblock at offset 1024
    sb = 1024
    struct.pack_into("<I", img, sb + 0x00, 0xE0F5E1E2)
    img[sb + 0x0C] = 12  # 4096 bytes
    struct.pack_into("<H", img, sb + 0x0E, root_nid)
    struct.pack_into("<I", img, sb + 0x24, data_blk)
    struct.pack_into("<I", img, sb + 0x28, meta_blkaddr)
    return bytes(img[:data_blk * block_size])


def build_synthetic_super(partitions_data: dict[str, list[bytes]]) -> bytes:
    """Build a valid Android super.img with liblp geometry, header, and multi-extent UFS 4K blocks."""
    lba_size = 4096
    meta_max_size = 65536
    slot_count = 2
    data_start_byte = 4096 + 4096 * 2 + meta_max_size * slot_count  # aligned to 4096

    # Allocate non-contiguous blocks to exercise multi-extent UFS block resolution
    extents_raw = bytearray()
    parts_raw = bytearray()
    data_chunks: list[tuple[int, bytes]] = []
    cur_off = data_start_byte
    ext_idx = 0

    for pname, pieces in partitions_data.items():
        first_ext = ext_idx
        for piece in pieces:
            # Pad each extent piece to 4096-byte UFS block size
            padded_len = ((len(piece) + lba_size - 1) // lba_size) * lba_size
            padded = piece + b"\x00" * (padded_len - len(piece))
            data_chunks.append((cur_off, padded))
            num_sectors_512 = padded_len // 512
            target_sector_512 = cur_off // 512
            extents_raw += struct.pack("<QIQI", num_sectors_512, 0, target_sector_512, 0)
            ext_idx += 1
            # Leave a 4096-byte gap between extents to verify non-contiguous handling
            cur_off += padded_len + lba_size
        pname_b = pname.encode("ascii").ljust(36, b"\x00")
        parts_raw += struct.pack("<36sIIII", pname_b, 1, first_ext, len(pieces), 0)

    groups_raw = struct.pack("<36sIQ", b"qti_dynamic_partitions\x00".ljust(36, b"\x00"), 0, cur_off)
    bdevs_raw = struct.pack("<QIIQ36sI", data_start_byte // 512, lba_size, 0, cur_off, b"super\x00".ljust(36, b"\x00"), 0)

    tables = bytes(parts_raw + extents_raw + groups_raw + bdevs_raw)
    tables_csum = hashlib.sha256(tables).digest()

    off_parts = 0
    off_exts = len(parts_raw)
    off_groups = off_exts + len(extents_raw)
    off_bdevs = off_groups + len(groups_raw)

    hdr = bytearray(256)
    struct.pack_into("<IHHI", hdr, 0, 0x414C5030, 10, 2, 256)
    struct.pack_into("<I32s", hdr, 44, len(tables), tables_csum)
    struct.pack_into("<III", hdr, 80, off_parts, len(partitions_data), 52)
    struct.pack_into("<III", hdr, 92, off_exts, ext_idx, 24)
    struct.pack_into("<III", hdr, 104, off_groups, 1, 48)
    struct.pack_into("<III", hdr, 116, off_bdevs, 1, 64)
    hdr_csum = hashlib.sha256(hdr).digest()
    hdr[12:44] = hdr_csum

    geom = bytearray(52)
    struct.pack_into("<II", geom, 0, 0x616C4467, 52)
    struct.pack_into("<III", geom, 40, meta_max_size, slot_count, lba_size)
    geom[8:40] = hashlib.sha256(geom).digest()

    img = bytearray(cur_off)
    img[4096:4096 + 52] = geom
    img[8192:8192 + 52] = geom
    slot0_base = 12288
    img[slot0_base:slot0_base + 256] = hdr
    img[slot0_base + 256:slot0_base + 256 + len(tables)] = tables
    for off, blob in data_chunks:
        img[off:off + len(blob)] = blob
    return bytes(img)


def make_synthetic_thp_ini(vendor_id: int = 26) -> str:
    rows = " ".join(str(27 + i * 53) for i in range(40))
    cols = " ".join(str(26 + i * 53) for i in range(60))
    return (
        "[thp_calibration]\n"
        f"project_vendor_id = {vendor_id}\n"
        f"row_map = {rows}\n"
        f"column_map = {cols}\n"
        "row_maximum = 21360\n"
        "column_maximum = 32000\n"
        "edge_base = 2700\n"
        "edge_size = 600\n"
        "edge_gain = 4350\n"
    )


def build_synthetic_rootfs(root: Path) -> None:
    for rel in (
        "init",
        "bin/sh",
        "usr/sbin/sgdisk",
        "usr/sbin/mkfs.fat",
        "usr/sbin/mkfs.apfs",
        "usr/sbin/apfsck",
        "usr/bin/zstd",
        "usr/sbin/wpa_supplicant",
        "usr/local/bin/piano-thp",
        "usr/bin/piano-installer-ui",
        "boot/installer/piano-net",
        "boot/installer/piano-self-image",
        "tooling/installer/piano-setup",
        "tooling/installer/setup_server.py",
        "tooling/linux/gpt-layout.py",
        "tooling/switch/pack-selector.py",
        "tools/check-kc-gates.py",
        "usr/local/bin/ipsw",
        "usr/local/bin/lzfse",
        "usr/bin/dtc",
        "usr/bin/fdtput",
        "lib/modules/7.4.0-piano/extra/apfs.ko",
    ):
        p = root / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(b"#!/bin/sh\necho ok\n")
        p.chmod(0o755)
    for link_rel, target_rel in (
        ("usr/local/bin/piano-setup", "../../../tooling/installer/piano-setup"),
        ("usr/local/bin/piano-self-image", "../../../boot/installer/piano-self-image"),
        ("usr/local/bin/piano-net", "../../../boot/installer/piano-net"),
    ):
        lp = root / link_rel
        if lp.is_symlink() or lp.exists():
            lp.unlink()
        os.symlink(target_rel, lp)


# ---------------------------------------------------------------------------
# Test cases
# ---------------------------------------------------------------------------
class TestLockfile(unittest.TestCase):
    def test_installer_lock_toml_valid(self):
        lock = installer_build.load_and_validate_lock(REPO / "pins/installer.lock.toml")
        self.assertEqual(lock["meta"]["max_image_bytes"], 100663296)
        self.assertEqual(lock["kernel"]["mainline"]["linux_version"], "7.4")
        self.assertEqual(lock["tools"]["avbtool"]["version"], "1.3.0")
        for pkg in (
            "busybox-static", "gdisk", "e2fsprogs", "dosfstools", "util-linux",
            "device-tree-compiler", "wpasupplicant", "zstd", "tar", "cpio",
            "ca-certificates", "python3.12-minimal", "python3-cryptography",
        ):
            self.assertIn(pkg, lock["ubuntu"]["packages"])
            self.assertIn("sha256", lock["ubuntu"]["packages"][pkg])


class TestExtractStock(unittest.TestCase):
    def test_liblp_and_ro_erofs_ext4_extraction_boe_ptchcal1(self):
        odm_erofs = build_synthetic_erofs({
            "etc/firmware/novatek_nt36532_piano_fw_boe.bin": b"BOE_FW" * 100,
            "etc/firmware/novatek_nt36532_piano_fw_csot.bin": b"CSOT_FW" * 100,
            "etc/thp/piano_nova_boe_thp_config.ini": make_synthetic_thp_ini(26).encode("utf-8"),
            "firmware/MCU_Upgrade.bin": b"MCU_BIN" * 50,
            "firmware/vpu35_4v.mbn": b"VPU35" * 40,
            "firmware/fs19xx.fsm": b"FS19XX" * 40,
        })
        # Split odm_a across 2 non-contiguous extents aligned to 4096B UFS blocks
        mid = (len(odm_erofs) // 2) & ~4095
        odm_pieces = [odm_erofs[:mid], odm_erofs[mid:]]

        vendor_ext4 = build_synthetic_ext4({
            "firmware/ath12k/WCN7850/hw2.0/amss.bin": b"AMSS_WIFI",
            "firmware/ath12k/bdwlan.elf": b"BDWLAN_ELF",
            "firmware/qcom/gen80000_gmu.bin": b"GMU",
            "firmware/qcom/gen80000_sqe.fw": b"SQE",
            "firmware/qcom/gen80000_aqe.fw": b"AQE",
            "firmware/qcom/gen80000_zap.mbn": b"ZAP",
        })
        super_blob = build_synthetic_super({
            "odm_a": odm_pieces,
            "vendor_a": [vendor_ext4],
            "odm_b": [b"\x00" * 4096],
        })

        dsp_blob = build_synthetic_ext4({
            "dsp/cdsp/fastrpc_shell_unsigned_3": b"CDSP.HT.1.0\x00unsigned",
            "dsp/cdsp/fastrpc_shell_3": b"signed_shell",
            "dsp/cdsp/libc++.so.1": b"libcxx",
            "dsp/cdsp/libc++abi.so.1": b"libcxxabi",
        })

        fake_wifi_mac = ":".join(["02", "1a", "2b", "3c", "4d", "5e"])
        fake_bt_mac = ":".join(["02", "6f", "70", "81", "92", "a3"])
        persist_blob = build_synthetic_ext4({
            "sensors/registry/registry/sensors_registry": b"reg_payload",
            "sensors/registry/sns_reg_version": b"version=1\n",
            "wlan_mac.bin": f"Intf0MacAddress={fake_wifi_mac}\n".encode("ascii"),
            "bluetooth/bdaddr.txt": f"{fake_bt_mac}\n".encode("ascii"),
        })

        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            super_p = td_p / "super.img"
            dsp_p = td_p / "dsp_a.img"
            persist_p = td_p / "persist.img"
            out_dir = td_p / "run-piano"

            super_p.write_bytes(super_blob)
            dsp_p.write_bytes(dsp_blob)
            persist_p.write_bytes(persist_blob)
            # Enforce read-only permissions (0o444) to prove strictly RO reading
            for p in (super_p, dsp_p, persist_p):
                p.chmod(0o444)

            buf_out = io.StringIO()
            buf_err = io.StringIO()
            with contextlib.redirect_stdout(buf_out), contextlib.redirect_stderr(buf_err):
                rc = extract_stock.main([
                    "--super", str(super_p),
                    "--dsp", str(dsp_p),
                    "--persist", str(persist_p),
                    "--out", str(out_dir),
                    "--slot", "a",
                    "--json",
                ])
            self.assertEqual(rc, 0)
            combined_logs = buf_out.getvalue() + buf_err.getvalue()
            # MACs must NEVER be logged in plaintext
            self.assertNotIn(fake_wifi_mac, combined_logs)
            self.assertNotIn(fake_bt_mac, combined_logs)

            # Verify extracted firmware files
            self.assertTrue((out_dir / "firmware/PianoTouch/novatek_nt36532_piano_fw_boe.bin").is_file())
            self.assertTrue((out_dir / "firmware/PianoTouch/novatek_nt36532_piano_fw_csot.bin").is_file())
            self.assertTrue((out_dir / "firmware/PianoKeyboard/MCU_Upgrade.bin").is_file())
            self.assertTrue((out_dir / "firmware/ath12k/bdwlan.elf").is_file())
            self.assertTrue((out_dir / "firmware/ath12k/WCN7850/hw2.0/amss.bin").is_file())
            for g in ("gen80000_gmu.bin", "gen80000_sqe.fw", "gen80000_aqe.fw", "gen80000_zap.mbn"):
                self.assertTrue((out_dir / "firmware/PianoA830" / g).is_file())
            self.assertTrue((out_dir / "firmware/PianoVideo/vpu35_4v.mbn").is_file())
            self.assertTrue((out_dir / "firmware/PianoAudio/fs19xx.fsm").is_file())

            # Verify BOE invert_y=true calibration JSON + 452-byte PTCHCAL1 binary
            cal_json = json.loads((out_dir / "thp-calibration.json").read_text())
            self.assertEqual(cal_json["project_vendor_id"], 26)
            self.assertIs(cal_json["invert_y"], True)
            self.assertEqual(len(cal_json["calibration"]["row_map"]), 40)
            self.assertEqual(len(cal_json["calibration"]["column_map"]), 60)

            cal_bin = (out_dir / "touch_cal.bin").read_bytes()
            self.assertEqual(len(cal_bin), 452)
            self.assertEqual(cal_bin[:8], b"PTCHCAL1")
            ver, flags = struct.unpack_from("<II", cal_bin, 8)
            self.assertEqual(ver, 1)
            self.assertEqual(flags, 1)
            vendor_id, invert_y, inv_override, crc = struct.unpack_from("<iiiI", cal_bin, 436)
            self.assertEqual(vendor_id, 26)
            self.assertEqual(invert_y, 1)
            self.assertEqual(inv_override, -1)
            self.assertEqual(crc, zlib.crc32(cal_bin[:448]) & 0xFFFFFFFF)

            # Verify CDSP runtime files
            for c in ("fastrpc_shell_unsigned_3", "libc++.so.1", "libc++abi.so.1", "fastrpc_shell_3"):
                self.assertTrue((out_dir / "dsp" / c).is_file())

            # Verify persist sensor registry + private 0600 macs.json
            self.assertTrue((out_dir / "persist/sensors/registry/registry/sensors_registry").is_file())
            macs_path = out_dir / "persist/macs.json"
            self.assertEqual(stat.S_IMODE(macs_path.stat().st_mode), 0o600)
            macs_doc = json.loads(macs_path.read_text())
            self.assertIn(fake_wifi_mac, macs_doc["wifi_macs"])
            self.assertIn(fake_bt_mac, macs_doc["bt_macs"])

    def test_touch_002_fallback_when_thp_config_absent(self):
        odm_erofs = build_synthetic_erofs({
            "etc/firmware/novatek_nt36532_piano_fw_boe.bin": b"BOE_FW",
        })
        super_blob = build_synthetic_super({"odm_a": [odm_erofs]})
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            super_p = td_p / "super.img"
            out_dir = td_p / "out"
            super_p.write_bytes(super_blob)
            res = extract_stock.extract_super(super_p, out_dir, slot="a", panel="boe")
            self.assertFalse(res["calibration_present"])
            cal_bin = (out_dir / "touch_cal.bin").read_bytes()
            self.assertEqual(len(cal_bin), 452)
            self.assertEqual(cal_bin[:8], b"PTCHCAL1")
            ver, flags = struct.unpack_from("<II", cal_bin, 8)
            self.assertEqual(ver, 1)
            self.assertEqual(flags, 0)
            crc = struct.unpack_from("<I", cal_bin, 448)[0]
            self.assertEqual(crc, zlib.crc32(cal_bin[:448]) & 0xFFFFFFFF)

    def test_open_ro_rejects_missing_and_liblp_bad_magic(self):
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "bad.img"
            p.write_bytes(b"\x00" * 16384)
            with extract_stock.open_ro(p) as fh:
                with self.assertRaises(ValueError):
                    extract_stock.parse_liblp(fh)

    def test_truncated_erofs_and_ext4_extents_fail_loudly(self):
        # 1. ExtentReader seek beyond size & short backing read must raise
        backing = io.BytesIO(b"A" * 4096)
        er = extract_stock.ExtentReader(
            backing,
            [{"byte_length": 8192, "target_type": extract_stock.LP_TARGET_TYPE_LINEAR, "byte_offset": 0}],
        )
        with self.assertRaises(ValueError):
            er.seek(8193)
        er.seek(0)
        with self.assertRaises(EOFError):
            er.read(8192)  # backing only has 4096 bytes
        er.seek(4096)
        with self.assertRaises(EOFError):
            er.read(4097)  # exceeds extent size

        # 2. Truncated EROFS extent in super.img must raise rather than writing a 0-byte file
        odm_erofs = build_synthetic_erofs({
            "etc/firmware/novatek_nt36532_piano_fw_boe.bin": b"BOE_FW" * 1000,
        })
        # Truncate EROFS before the firmware file's data block
        odm_truncated = odm_erofs[:8192]
        super_erofs_trunc = build_synthetic_super({"odm_a": [odm_truncated]})
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            sp = td_p / "super-erofs-trunc.img"
            sp.write_bytes(super_erofs_trunc)
            out_dir = td_p / "out-erofs"
            with self.assertRaises((ValueError, EOFError)):
                extract_stock.extract_super(sp, out_dir, slot="a")
            self.assertFalse((out_dir / "firmware/PianoTouch/novatek_nt36532_piano_fw_boe.bin").exists())

        # 3. Truncated EXT4 extent in super.img must raise rather than writing a 0-byte/NUL-padded file
        vendor_ext4 = build_synthetic_ext4({
            "firmware/qcom/gen80000_sqe.fw": b"SQE_REAL_DATA" * 400,
        })
        # Keep superblock, GDT, inode table, and block 10, but truncate inside file's second block (block 11)
        vendor_truncated = vendor_ext4[:11 * 4096]
        super_ext4_trunc = build_synthetic_super({"vendor_a": [vendor_truncated]})
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            sp = td_p / "super-ext4-trunc.img"
            sp.write_bytes(super_ext4_trunc)
            out_dir = td_p / "out-ext4"
            with self.assertRaises((ValueError, EOFError)):
                extract_stock.extract_super(sp, out_dir, slot="a")
            self.assertFalse((out_dir / "firmware/PianoA830/gen80000_sqe.fw").exists())

        # 4. Raw ErofsReader and Ext4RoReader also fail loudly on truncated backing streams
        erofs_reader = extract_stock.ErofsReader(io.BytesIO(odm_erofs))
        reg_inodes = list(erofs_reader.walk())
        self.assertTrue(reg_inodes)
        trunc_erofs_reader = extract_stock.ErofsReader(io.BytesIO(odm_erofs[:8192]))
        with self.assertRaises(EOFError):
            trunc_erofs_reader.read_inode_bytes(reg_inodes[0][1])

        ext4_reader = extract_stock.Ext4RoReader(io.BytesIO(vendor_ext4))
        ext4_regs = list(ext4_reader.walk())
        self.assertTrue(ext4_regs)
        trunc_ext4_reader = extract_stock.Ext4RoReader(io.BytesIO(vendor_ext4[:11 * 4096]))
        with self.assertRaises(EOFError):
            trunc_ext4_reader.read_file_bytes(ext4_regs[0][1])


class TestInstallerBuildGates(unittest.TestCase):
    def test_size_gate_96mib_boundary_and_breakdown(self):
        ok, rep_ok = installer_build.check_size_gate(
            100663296,
            components={"kernel_gz_padded": 20_000_000, "initramfs_padded": 80_000_000},
        )
        self.assertTrue(ok)
        self.assertEqual(rep_ok["headroom_bytes"], 0)

        with tempfile.TemporaryDirectory() as td:
            rootfs = Path(td)
            build_synthetic_rootfs(rootfs)
            (rootfs / "big.blob").write_bytes(b"X" * 4096)
            bad, rep_bad = installer_build.check_size_gate(
                100663297,
                components={"kernel_gz_padded": 20_000_000, "initramfs_padded": 80_663_297},
                rootfs_dir=rootfs,
            )
            self.assertFalse(bad)
            self.assertEqual(rep_bad["excess_bytes"], 1)
            msg = installer_build.format_size_failure(rep_bad)
            self.assertIn("initramfs_padded", msg)
            self.assertIn("kernel_gz_padded", msg)
            self.assertIn("/big.blob", msg)

    def test_binary_probe_gate_pass_and_rejections(self):
        with tempfile.TemporaryDirectory() as td:
            rootfs = Path(td) / "rootfs"
            build_synthetic_rootfs(rootfs)
            res = installer_build.probe_rootfs(rootfs)
            self.assertTrue(res["ok"], res)

            # Missing required binary
            (rootfs / "usr/local/bin/ipsw").unlink()
            res_missing = installer_build.probe_rootfs(rootfs)
            self.assertFalse(res_missing["ok"])
            self.assertIn("ipsw", res_missing["missing"])
            (rootfs / "usr/local/bin/ipsw").write_bytes(b"ipsw")

            # Missing /bin/sh rejected
            (rootfs / "bin/sh").unlink()
            res_nosh = installer_build.probe_rootfs(rootfs)
            self.assertFalse(res_nosh["ok"])
            self.assertIn("/bin/sh", res_nosh["missing"])
            (rootfs / "bin/sh").write_bytes(b"#!/bin/sh\necho ok\n")
            (rootfs / "bin/sh").chmod(0o755)

            # Minimal 64-bit LE ELF with missing PT_INTERP and DT_NEEDED rejected
            elf = bytearray(4096)
            elf[0:4] = b"\x7fELF"
            elf[4] = 2  # ELFCLASS64
            elf[5] = 1  # ELFDATA2LSB
            struct.pack_into("<HHIQQQIHHHHHH", elf, 16, 3, 183, 1, 0, 64, 0, 0, 64, 56, 3, 0, 0, 0)
            interp_b = b"/lib/ld-linux-aarch64.so.1\x00"
            strtab_b = b"\x00libmissing.so.99\x00"
            dyn_b = struct.pack("<qQ", 5, 0x300) + struct.pack("<qQ", 1, 1) + struct.pack("<qQ", 0, 0)
            elf[0x200:0x200 + len(interp_b)] = interp_b
            elf[0x300:0x300 + len(strtab_b)] = strtab_b
            elf[0x400:0x400 + len(dyn_b)] = dyn_b
            # PT_LOAD (covering entire file at vaddr==offset)
            struct.pack_into("<IIQQQQQQ", elf, 64, 1, 5, 0, 0, 0, len(elf), len(elf), 4096)
            # PT_INTERP
            struct.pack_into("<IIQQQQQQ", elf, 64 + 56, 3, 4, 0x200, 0x200, 0x200, len(interp_b), len(interp_b), 1)
            # PT_DYNAMIC
            struct.pack_into("<IIQQQQQQ", elf, 64 + 112, 2, 6, 0x400, 0x400, 0x400, len(dyn_b), len(dyn_b), 8)
            elf_p = rootfs / "usr/bin/dyn-test"
            elf_p.write_bytes(elf)
            elf_p.chmod(0o755)
            res_elf = installer_build.probe_rootfs(rootfs)
            self.assertFalse(res_elf["ok"])
            self.assertTrue(any("ld-linux-aarch64.so.1" in m for m in res_elf["missing"]), res_elf["missing"])
            self.assertTrue(any("libmissing.so.99" in m for m in res_elf["missing"]), res_elf["missing"])
            elf_p.unlink()

            # Broken piano-setup copy in /usr/local/bin (not resolving to /tooling/installer/piano-setup) rejected
            setup_link = rootfs / "usr/local/bin/piano-setup"
            setup_link.unlink()
            setup_link.write_bytes(b"#!/usr/bin/env python3\n")
            res_bad_setup = installer_build.probe_rootfs(rootfs)
            self.assertFalse(res_bad_setup["ok"])
            self.assertTrue(any("piano-setup" in m for m in res_bad_setup["missing"]))
            setup_link.unlink()
            os.symlink("../../../tooling/installer/piano-setup", setup_link)

            # Desktop bloat rejected (gcc / llvm / .debug)
            (rootfs / "usr/bin/aarch64-linux-gnu-gcc").write_bytes(b"gcc")
            (rootfs / "usr/lib/debug").mkdir(parents=True)
            (rootfs / "usr/lib/debug/foo.debug").write_bytes(b"dbg")
            res_bloat = installer_build.probe_rootfs(rootfs)
            self.assertFalse(res_bloat["ok"])
            self.assertTrue(any("gcc" in p for p in res_bloat["prohibited_bloat"]))
            self.assertTrue(any("debug" in p for p in res_bloat["prohibited_bloat"]))
            (rootfs / "usr/bin/aarch64-linux-gnu-gcc").unlink()
            (rootfs / "usr/lib/debug/foo.debug").unlink()

            # Proprietary firmware / private key rejected
            (rootfs / "lib/firmware/gen80000_sqe.fw").parent.mkdir(parents=True, exist_ok=True)
            (rootfs / "lib/firmware/gen80000_sqe.fw").write_bytes(b"SQE")
            (rootfs / "etc/avb.pem").parent.mkdir(parents=True, exist_ok=True)
            (rootfs / "etc/avb.pem").write_bytes(b"PEM")
            res_blobs = installer_build.probe_rootfs(rootfs)
            self.assertFalse(res_blobs["ok"])
            self.assertTrue(any("gen80000_sqe.fw" in p for p in res_blobs["prohibited_blobs"]))
            self.assertTrue(any("avb.pem" in p for p in res_blobs["prohibited_blobs"]))

    def test_build_boot_img_v2_and_cli_check_only(self):
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            rootfs = td_p / "rootfs"
            build_synthetic_rootfs(rootfs)
            kernel = td_p / "Image"
            dtb = td_p / "piano.dtb"
            out = td_p / "installer.img"
            kernel.write_bytes(b"ARM64_IMAGE" * 100)
            dtb.write_bytes(b"\xd0\x0d\xfe\xed" + b"\x00" * 252)

            rc = installer_build.main(["--check-only", "--rootfs-dir", str(rootfs)])
            self.assertEqual(rc, 0)

            rc = installer_build.main([
                "--out", str(out),
                "--kernel", str(kernel),
                "--dtb", str(dtb),
                "--rootfs-dir", str(rootfs),
                "--allow-unpinned",
            ])
            self.assertEqual(rc, 0)
            raw = out.read_bytes()
            self.assertLessEqual(len(raw), 100663296)
            self.assertEqual(raw[:8], b"ANDROID!")
            page_size, hdr_ver = struct.unpack_from("<II", raw, 36)
            self.assertEqual(page_size, 4096)
            self.assertEqual(hdr_ver, 2)
            # Kernel section at offset 4096 is gzip compressed
            self.assertEqual(raw[4096:4098], b"\x1f\x8b")

    def test_stage_repo_runtime_symlinks_and_isolated_imports(self):
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            rootfs = td_p / "rootfs"
            build_synthetic_rootfs(rootfs)
            installer_build.stage_repo_runtime(rootfs)
            installer_build.strip_python_bloat(rootfs, ["__pycache__"])

            # Verify symlinks resolve relatively (works in both host rootfs and initramfs /)
            self.assertTrue((rootfs / "usr/local/bin/piano-setup").is_symlink())
            self.assertEqual(os.readlink(rootfs / "usr/local/bin/piano-setup"), "../../../tooling/installer/piano-setup")
            self.assertTrue((rootfs / "usr/local/bin/piano-self-image").is_symlink())
            self.assertEqual(os.readlink(rootfs / "usr/local/bin/piano-self-image"), "../../../boot/installer/piano-self-image")
            self.assertTrue((rootfs / "usr/local/bin/piano-net").is_symlink())
            self.assertEqual(os.readlink(rootfs / "usr/local/bin/piano-net"), "../../../boot/installer/piano-net")

            # Verify all runtime scripts and configs are staged
            expected_staged = (
                "boot/installer/extract-stock.py",
                "boot/installer/piano-self-image",
                "boot/installer/piano-net",
                "tooling/installer/piano-setup",
                "tooling/installer/layout.py",
                "tooling/installer/boot_slot.py",
                "tooling/installer/identity.py",
                "tooling/installer/stage_release.py",
                "tooling/installer/patch_userland.py",
                "tooling/installer/setup_server.py",
                "tooling/linux/gpt-layout.py",
                "tooling/linux/deploy-esp-multiboot.py",
                "tooling/switch/pack-selector.py",
                "tooling/apfs-tools/apfs-add-volumes.py",
                "tooling/apfs-tools/grow-data-store.py",
                "tooling/adt/make-piano-adt.py",
                "tooling/adt/boot_args.py",
                "tooling/adt/profile_args.py",
                "tooling/adt/set-identity.py",
                "tooling/adt/nvv3.py",
                "tooling/adt/adt_extra_ram.py",
                "tooling/k27/sign_macho_4k.py",
                "tooling/k27/trust_helpers.py",
                "tooling/k27/coalesce-weak.py",
                "tooling/k273/decrypt-aea.py",
                "tooling/k273/decompress-kernelcache.py",
                "tooling/k273/make-trust.py",
                "tooling/repro/fetch-ipsw.py",
                "tooling/cdsp-npu/extract_dsp_ext4.py",
                "tooling/camera/extension/bake-sysext.py",
                "tools/check-kc-gates.py",
                "tools/gen-identity.py",
                "configs/profiles/piano-120hz-v2.toml",
                "configs/k273-adt.toml",
                "configs/k27-native-kexts.txt",
                "configs/k27-identity/piano.toml",
            )
            for rel in expected_staged:
                self.assertTrue((rootfs / rel).is_file(), f"missing staged runtime file: {rel}")

            probe = installer_build.probe_rootfs(rootfs)
            self.assertTrue(probe["ok"], probe)

            # Isolated import test: invoke via staged symlink with PYTHONPATH cleared and cwd=/tmp
            clean_env = {k: v for k, v in os.environ.items() if k not in ("PYTHONPATH", "PIANO_REPO_ROOT")}
            setup_link = rootfs / "usr/local/bin/piano-setup"
            probe_code = (
                "import json, sys\n"
                "from pathlib import Path\n"
                f"entry = Path({str(setup_link)!r})\n"
                "repo_root = entry.resolve().parents[2]\n"
                "sys.path.insert(0, str(repo_root))\n"
                "from tooling.installer import layout, boot_slot, stage_release, setup_server\n"
                "print(json.dumps({\n"
                "  'repo_root': str(repo_root),\n"
                "  'layout': layout.__file__,\n"
                "  'boot_slot': boot_slot.__file__,\n"
                "  'stage_release': stage_release.__file__,\n"
                "  'setup_server': setup_server.__file__,\n"
                "}))\n"
            )
            res = subprocess.run(
                [sys.executable, "-I", "-c", probe_code],
                cwd=td_p,
                env=clean_env,
                capture_output=True,
                text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            imported = json.loads(res.stdout)
            self.assertEqual(Path(imported["repo_root"]).resolve(), rootfs.resolve())
            for mod_key in ("layout", "boot_slot", "stage_release", "setup_server"):
                self.assertTrue(
                    Path(imported[mod_key]).resolve().is_relative_to(rootfs.resolve()),
                    f"{mod_key} imported from outside staged rootfs: {imported[mod_key]}",
                )

            # Also verify staged piano-self-image symlink runs cleanly and resolves REPO inside rootfs
            self_img_link = rootfs / "usr/local/bin/piano-self-image"
            res_si = subprocess.run(
                [sys.executable, "-I", str(self_img_link), "--help"],
                cwd=td_p,
                env=clean_env,
                capture_output=True,
                text=True,
            )
            self.assertEqual(res_si.returncode, 0, res_si.stderr)


class TestSelfImageAndRuntimeScripts(unittest.TestCase):
    def test_piano_self_image_split_sha256_and_menu(self):
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            img = td_p / "installer.img"
            esp = td_p / "esp"
            (esp / "EFI/UniXNU").mkdir(parents=True)
            k_orig = b"RAW_LINUX_IMAGE_PAYLOAD"
            r_bytes = b"COMPRESSED_INITRAMFS_BYTES"
            d_bytes = b"\xd0\x0d\xfe\xed" + b"\x00" * 124

            installer_build.build_boot_img_v2(
                kernel_gz=gzip.compress(k_orig, mtime=0),
                initramfs_compressed=r_bytes,
                dtb_bytes=d_bytes,
                out_path=img,
                cmdline="console=tty0 piano-installer=1",
            )
            good_sha = hashlib.sha256(img.read_bytes()).hexdigest()

            # Dry-run must not write files
            rc_dry = self_image.main([
                "--installer-img", str(img),
                "--esp-mount", str(esp),
                "--sha256", good_sha,
                "--dry-run",
            ])
            self.assertEqual(rc_dry, 0)
            self.assertFalse((esp / "EFI/piano-installer/Image").exists())

            # Bad sha256 must fail
            with self.assertRaises(ValueError):
                self_image.main([
                    "--installer-img", str(img),
                    "--esp-mount", str(esp),
                    "--sha256", "0" * 64,
                ])

            # Real split
            rc = self_image.main([
                "--installer-img", str(img),
                "--esp-mount", str(esp),
                "--sha256", good_sha,
            ])
            self.assertEqual(rc, 0)
            inst_dir = esp / "EFI/piano-installer"
            self.assertEqual((inst_dir / "Image").read_bytes(), k_orig)
            self.assertEqual((inst_dir / "initramfs.img").read_bytes(), r_bytes)
            self.assertEqual((inst_dir / "piano.dtb").read_bytes(), d_bytes)
            self.assertIn("piano-installer=1", (inst_dir / "cmdline").read_text())
            want_line = f"{hashlib.sha256(r_bytes).hexdigest()}  initramfs.img\n"
            self.assertEqual((inst_dir / "installer.initrd_sha256").read_text(), want_line)
            toml_text = (esp / "EFI/UniXNU/unixnu.toml").read_text()
            self.assertIn('id = "installer"', toml_text)
            self.assertIn("../piano-installer/initramfs.img", toml_text)

            # Deploy-script delegation when --installer-dir is supported
            deploy_mock = td_p / "deploy_mock.py"
            marker = td_p / "deploy_called.json"
            deploy_mock.write_text(
                "import argparse, json, sys\n"
                "p = argparse.ArgumentParser()\n"
                "p.add_argument('--esp-mount')\n"
                "p.add_argument('--installer-dir')\n"
                "p.add_argument('--dry-run', action='store_true')\n"
                "a = p.parse_args()\n"
                f"open({str(marker)!r}, 'w').write(json.dumps({{'esp': a.esp_mount, 'inst': a.installer_dir}}))\n"
            )
            rc_del = self_image.main([
                "--installer-img", str(img),
                "--esp-mount", str(esp),
                "--deploy-script", str(deploy_mock),
            ])
            self.assertEqual(rc_del, 0)
            self.assertTrue(marker.is_file())
            called = json.loads(marker.read_text())
            self.assertEqual(Path(called["inst"]).name, "piano-installer")

    def test_shell_scripts_syntax_and_helpers(self):
        for name in ("init", "piano-net", "device"):
            res = subprocess.run(["bash", "-n", str(BOOT_INSTALLER / name)], capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, f"bash -n {name}: {res.stderr}")

        init_text = (BOOT_INSTALLER / "init").read_text(encoding="utf-8")
        self.assertIn("--esp-mount /mnt/esp --lun0 /dev/sda --confirm-tablet", init_text)

        # piano-net rejects SOCKS proxies and supports sync-time --dry-run
        res_socks = subprocess.run(
            [str(BOOT_INSTALLER / "piano-net"), "sync-time", "--proxy", "socks5://127.0.0.1:1080", "--dry-run"],
            capture_output=True, text=True,
        )
        self.assertNotEqual(res_socks.returncode, 0)
        res_http = subprocess.run(
            [str(BOOT_INSTALLER / "piano-net"), "sync-time", "--proxy", "http://proxy.example:8080", "--dry-run"],
            capture_output=True, text=True,
        )
        self.assertEqual(res_http.returncode, 0, res_http.stderr)
        self.assertIn("http://proxy.example:8080", res_http.stdout)

        # device sdam-show against synthetic nvmem fixture
        with tempfile.TemporaryDirectory() as td:
            sdam = Path(td) / "nvmem"
            buf = bytearray(256)
            buf[73] = 0xA6
            sdam.write_bytes(buf)
            env = {**os.environ, "PIANO_BOOTFLAG_NVMEM": str(sdam)}
            res_dev = subprocess.run([str(BOOT_INSTALLER / "device"), "sdam-show"], env=env, capture_output=True, text=True)
            self.assertEqual(res_dev.returncode, 0, res_dev.stderr)
            self.assertIn("0xa6", res_dev.stdout)

    def test_acm_server_stdio_ipc(self):
        in_buf = io.StringIO(json.dumps({"cmd": "ping"}) + "\n")
        out_buf = io.StringIO()
        rc = acm_server.serve_streams(
            in_buf, out_buf, BOOT_INSTALLER / "device", BOOT_INSTALLER / "piano-net", Path("/tmp"), once=True
        )
        self.assertEqual(rc, 0)
        reply = json.loads(out_buf.getvalue().strip())
        self.assertTrue(reply["ok"])
        self.assertEqual(reply["service"], "piano-installer-acm")

        # Verify read-only diag command returns logs/devices/cmdline/uname
        with tempfile.TemporaryDirectory() as td:
            run_dir = Path(td)
            (run_dir / "init.log").write_text("[piano-init] boot ok\n", encoding="utf-8")
            in_diag = io.StringIO(json.dumps({"cmd": "diag"}) + "\n")
            out_diag = io.StringIO()
            rc_d = acm_server.serve_streams(
                in_diag, out_diag, BOOT_INSTALLER / "device", BOOT_INSTALLER / "piano-net", run_dir, once=True
            )
            self.assertEqual(rc_d, 0)
            diag_rep = json.loads(out_diag.getvalue().strip())
            self.assertTrue(diag_rep["ok"])
            self.assertIn("boot ok", diag_rep["logs"]["init.log"])
            self.assertIn("dri", diag_rep["devices"])
            self.assertIn("fb", diag_rep["devices"])


if __name__ == "__main__":
    unittest.main()
