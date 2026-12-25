#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Milestone M1 unit tests: Native APFS Volume Group, NativeRamBlock retirement,
RAM-SKU scaling, Touch calibration ADT injection, and tooling/apfs-tools safety."""
from __future__ import annotations

import importlib.util
import os
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
import zlib
from pathlib import Path
from unittest import mock

try:
    import tomllib
except ModuleNotFoundError:
    from pip._vendor import tomli as tomllib

ROOT = Path(__file__).resolve().parents[2]


def load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


def make_synthetic_apfs_container(path: Path, blocks: int = 128, *, two_volumes: bool = True) -> None:
    """Create an offline 4 KiB-block APFS container fixture with valid Fletcher-64 checksums."""
    av = load_module("apfs_add_volumes_fixture", ROOT / "tooling/apfs-tools/apfs-add-volumes.py")
    bs = 4096
    buf = bytearray(blocks * bs)

    def build_nx() -> bytearray:
        nx = bytearray(bs)
        struct.pack_into("<QQQII", nx, 0, 0, 1, 1, av.OBJ_TYPE_NX_SUPERBLOCK, 0)
        struct.pack_into("<IIQ", nx, 0x20, av.NX_MAGIC, bs, blocks)
        nx[0x48:0x58] = uuid.uuid4().bytes
        struct.pack_into("<QQ", nx, 0x58, 0x402 if two_volumes else 0x401, 2)
        struct.pack_into("<I", nx, 0xB0, 100)
        struct.pack_into("<Q", nx, 0xB8, 0x400)
        if two_volumes:
            struct.pack_into("<Q", nx, 0xB8 + 8, 0x401)
        av.stamp_apfs_cksum(nx)
        return nx

    def build_apsb(oid: int, idx: int, name: str, base_blk: int) -> bytearray:
        sb = bytearray(bs)
        struct.pack_into("<QQQII", sb, 0, 0, oid, 1, av.OBJ_TYPE_FS_SUPERBLOCK, 0)
        struct.pack_into("<IIQQQ", sb, 0x20, av.APFS_MAGIC, idx, 0x09, 0, 0x01)
        struct.pack_into(
            "<IIIQQQQ",
            sb,
            0x74,
            av.OBJECT_TYPE_BTREE,
            av.OBJ_PHYSICAL | av.OBJECT_TYPE_BTREE,
            av.OBJ_PHYSICAL | av.OBJECT_TYPE_BTREE,
            base_blk,
            oid + 0x100,
            base_blk + 1,
            base_blk + 2,
        )
        sb[0xF0:0x100] = uuid.uuid4().bytes
        enc = name.encode("utf-8") + b"\x00"
        sb[0x2C0:0x3C0] = enc.ljust(256, b"\x00")
        av.stamp_apfs_cksum(sb)
        return sb

    buf[0:bs] = build_nx()
    buf[2 * bs:3 * bs] = build_apsb(0x400, 0, "OldRoot", 10)
    if two_volumes:
        buf[3 * bs:4 * bs] = build_apsb(0x401, 1, "OldData", 20)
    path.write_bytes(bytes(buf))


class TestNativeUfsM1(unittest.TestCase):
    def test_native_ufs_supports_raw_and_inner_gpt_apfs_and_unmap(self):
        root_layout = (ROOT / "drivers/NativeUfs/RootLayout.h").read_text()
        self.assertIn("kApfsNxMagic", root_layout)
        self.assertIn("0x4253584EU", root_layout)
        self.assertIn("rootDetectApfsLayout", root_layout)
        self.assertIn("isInnerGpt", root_layout)

        root_pub = (ROOT / "drivers/NativeUfs/RootPublication.h").read_text()
        self.assertIn("ufsIsPartitionWritable", root_pub)
        self.assertIn("ufsIsProtectedPartitionName", root_pub)
        self.assertIn("ufsBuildScsiUnmap", root_pub)

        cpp = (ROOT / "drivers/NativeUfs/NativeUfs.cpp").read_text()
        for sym in (
            "doUnmap",
            "kIOStorageFeatureUnmap",
            "PianoUfsReadErrors",
            "PianoUfsWriteErrors",
            "PianoUfsBytesRead",
            "PianoUfsBytesWritten",
            "PianoUfsUnmapCount",
            "hostStoreSubmitPagesBatchAsync",
        ):
            self.assertIn(sym, cpp)
        # Preserve STORAGE-002 slot-release ordering guarantee.
        self.assertIn("hostSlotGive (slot, true);", cpp)
        # Verify doUnmap validates bounds (totalSectors + hostInWindow) before ufsBuildScsiUnmap.
        unmap_fn = cpp.split("IOReturn NativeUfsBlock::doUnmap", 1)[1].split("IOReturn NativeUfsBlock::writeWindow", 1)[0]
        self.assertLess(unmap_fn.index("hostInWindow"), unmap_fn.index("ufsBuildScsiUnmap"))


class TestNativeRamBlockRetirement(unittest.TestCase):
    def test_kext_list_and_reference_sources(self):
        kexts = [
            line.split("#", 1)[0].strip()
            for line in (ROOT / "configs/k27-native-kexts.txt").read_text().splitlines()
            if line.split("#", 1)[0].strip()
        ]
        self.assertNotIn("NativeRamBlock", kexts)
        self.assertIn("NativeUfs", kexts)
        # Keep NativeRamBlock reference directory in-tree.
        self.assertTrue((ROOT / "drivers/NativeRamBlock/NativeRamBlock.cpp").is_file())

    def test_profile_and_k273_adt_config(self):
        profile = tomllib.loads((ROOT / "configs/profiles/piano-120hz-v2.toml").read_text())
        self.assertEqual(profile["refresh_hz"], 120)
        self.assertNotIn("PIANO_DATA_STORE_LBA", profile.get("optional_env", []))
        arg_keys = {tok.split("=", 1)[0] for tok in profile["args"]}
        for retired in (
            "data-persist",
            "data-store-lba",
            "data-volatile-mib",
            "data-volatile-reserve-mib",
            "data-store-concurrent",
            "data-store-write-back",
        ):
            self.assertNotIn(retired, arg_keys)

        adt_cfg = tomllib.loads((ROOT / "configs/k273-adt.toml").read_text())
        self.assertIs(adt_cfg["payload"]["adt"]["packed_data_ramdisk"], False)
        self.assertIs(adt_cfg["payload"]["adt"]["persistent_data"], True)

        # Ensure boot-args prefix stays strictly below the 1023-byte legacy limit.
        boot_args = load_module("boot_args_m1", ROOT / "tooling/adt/boot_args.py")
        profile_args = load_module("profile_args_m1", ROOT / "tooling/adt/profile_args.py")
        loaded = profile_args.load_profile(ROOT / "configs/profiles/piano-120hz-v2.toml")
        line, _tail = boot_args.fit(loaded, "ram")
        self.assertLess(len(" ".join(line).encode()), 1023)

    def test_build_ram_images_optional_seed_omits_scratch_data(self):
        builder = load_module("build_ram_images_m1", ROOT / "tooling/bootimg/build-ram-images.py")
        boot_args = load_module("boot_args_m1_b", ROOT / "tooling/adt/boot_args.py")
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            kc = work / "kernel.macho"
            kc.write_bytes(boot_args.KC_MARKER + boot_args.MERGED_SYSCTL_MARKER)
            trust = work / "trustcache"
            trust.write_bytes(b"TRST")
            adt = work / "piano.adt"
            adt.write_bytes(boot_args.tiny_adt())

            def fake_payload(stage, image, label, size_mib):
                image.write_bytes(b"FAT32")

            with mock.patch.object(builder, "boot_args_module", return_value=boot_args), \
                 mock.patch.object(builder, "sensor_pack_addon", return_value=(None, None)), \
                 mock.patch.object(builder, "firmware_addon", return_value=(None, None)), \
                 mock.patch.object(builder, "payload", side_effect=fake_payload), \
                 mock.patch.object(boot_args, "staged_readers", return_value=set(boot_args.MERGED_READERS)):
                _img, info = builder.macos_payload(
                    work,
                    kc,
                    trust,
                    None,
                    adt,
                    20261225000000,
                    extra_ram=False,
                    profile=ROOT / "configs/profiles/piano-120hz-v2.toml",
                )

            payload_dir = work / "macos-stage/EFI/UniXNU/Payloads"
            self.assertFalse((payload_dir / "scratch-data.img").exists())
            toml_text = (work / "macos-stage/EFI/UniXNU/unixnu.toml").read_text()
            self.assertNotIn("scratch-data.img", toml_text)
            self.assertNotIn("initrd =", toml_text)
            combined = info["cmdline_1cpu"] + " " + info["cmdline_8cpu"]
            if info["boot_args"]:
                combined += " " + info["boot_args"]["tail"]
            for retired in ("data-persist=", "data-store-lba="):
                self.assertNotIn(retired, combined)


class TestK273PatchSeries(unittest.TestCase):
    def test_single_volume_patch_and_readme_provenance(self):
        patch = (ROOT / "k27/patches/k273/0002-k27-single-volume-pianosystem.patch").read_text()
        self.assertIn("PianoSystem", patch)
        self.assertIn("owner-systemos-uuid", patch)
        self.assertIn("single_vol", patch)
        readme = (ROOT / "k27/patches/k273/README.md").read_text()
        self.assertIn("0002-k27-single-volume-pianosystem.patch", readme)
        self.assertIn("PianoSystem (S)", readme)
        self.assertIn("Data (D)", readme)


class TestRamScalingAndTouchCalibration(unittest.TestCase):
    def test_ram_tier_policies_and_adt_windows(self):
        pa = load_module("profile_args_tiers", ROOT / "tooling/adt/profile_args.py")
        mpa = load_module("make_piano_adt_tiers", ROOT / "tooling/adt/make-piano-adt.py")

        self.assertEqual(mpa.ram_window_for_gb(8), (0x8C0000000, 0x140000000, 0x13FE00000))
        self.assertEqual(mpa.ram_window_for_gb(12), (0x8C0000000, 0x240000000, 0x23FE00000))
        self.assertEqual(mpa.ram_window_for_gb(16), (0x8C0000000, 0x340000000, 0x33FE00000))
        self.assertEqual(mpa.ram_window_for_gb(24), (0x8C0000000, 0x540000000, 0x53FE00000))
        self.assertEqual(mpa.ram_window_for_gb(24, memory_adoption=True), (0x880000000, 0x580000000, 0x57FE00000))

        # Preserve dram_size_for existing invariants.
        self.assertIsNone(mpa.dram_size_for(0x23FE00000))
        self.assertIsNone(mpa.dram_size_for(0x33FE00000))
        self.assertEqual(mpa.dram_size_for(0x53FE00000), "0x540000000")
        self.assertEqual(mpa.dram_size_for(0x57FE00000), "0x580000000")

        cmd8 = mpa.memory_reg_command(Path("t.dtb"), 0x8C0000000, 0x140000000)
        self.assertEqual(cmd8[-4:], ["8", "c0000000", "1", "40000000"])

        args8 = dict(t.split("=", 1) for t in pa.ram_tier_boot_args(8))
        args12 = dict(t.split("=", 1) for t in pa.ram_tier_boot_args(12))
        args24 = dict(t.split("=", 1) for t in pa.ram_tier_boot_args(24))
        self.assertEqual(int(args8["piano-gpu-mem-proc-cap-mib"]), 2048)
        self.assertEqual(int(args12["piano-gpu-mem-proc-cap-mib"]), 3072)
        self.assertEqual(int(args24["piano-gpu-mem-proc-cap-mib"]), 5632)
        self.assertLess(int(args8["vm_compression_limit"]), 1572864)
        self.assertLess(int(args12["vm_compression_limit"]), 1572864)

    def test_iomem_parser(self):
        mpa = load_module("make_piano_adt_iomem", ROOT / "tooling/adt/make-piano-adt.py")
        with tempfile.TemporaryDirectory() as tmp:
            iomem = Path(tmp) / "iomem"
            iomem.write_text(
                "80000000-8fffffff : System RAM\n"
                "8c0000000-9ffffffff : System RAM\n"
                "a00000000-affffffff : System RAM\n"
            )
            base, span, owned = mpa.parse_iomem_high_ram(iomem)
            self.assertEqual(base, 0x8C0000000)
            self.assertEqual(span, 0x240000000)
            self.assertEqual(owned, 0x23FE00000)

            low_only = Path(tmp) / "iomem_low"
            low_only.write_text("80000000-8fffffff : System RAM\n")
            with self.assertRaises(ValueError):
                mpa.parse_iomem_high_ram(low_only)

    def test_touch_calibration_ptchcal1_injection(self):
        mpa = load_module("make_piano_adt_touch", ROOT / "tooling/adt/make-piano-adt.py")
        boot_args = load_module("boot_args_touch", ROOT / "tooling/adt/boot_args.py")
        row_map = list(range(40))
        col_map = list(range(60))
        body = struct.pack(
            "<8sII40i60i8i",
            b"PTCHCAL1",
            1,
            0,
            *row_map,
            *col_map,
            1919,
            1199,
            32,
            16,
            2,
            0x424F,
            1,
            0,
        )
        crc = zlib.crc32(body) & 0xFFFFFFFF
        cal = body + struct.pack("<I", crc)
        self.assertEqual(len(cal), 452)

        adt_out = mpa.inject_touch_calibration(boot_args.tiny_adt(), cal)
        root = boot_args.load(adt_out)
        chosen = boot_args.chosen(root)
        props = {name: val for name, _ln, val, _pad in chosen[0]}
        self.assertEqual(props["piano-touch-calibration"], cal)

        bad_cal = bytearray(cal)
        bad_cal[20] ^= 0xFF
        with self.assertRaises(ValueError):
            mpa.inject_touch_calibration(boot_args.tiny_adt(), bytes(bad_cal))


class TestApfsTools(unittest.TestCase):
    def test_zero_binaries_and_dry_run_builders(self):
        apfs_dir = ROOT / "tooling/apfs-tools"
        for p in apfs_dir.rglob("*"):
            if p.is_file():
                self.assertNotEqual(p.suffix, ".ko", f"kernel module must not be tracked: {p}")
                self.assertNotEqual(p.read_bytes()[:4], b"\x7fELF", f"ELF binary must not be tracked: {p}")

        for script, extra in (
            (apfs_dir / "build-apfsprogs.sh", ["--src", "/tmp/apfsprogs", "--out", "/tmp/out", "--dry-run"]),
            (apfs_dir / "build-linux-apfs-rw.sh", ["--kdir", "/tmp/kdir", "--src", "/tmp/apfs-rw", "--out", "/tmp/out", "--dry-run"]),
        ):
            res = subprocess.run(["bash", str(script), *extra], capture_output=True, text=True, check=True)
            self.assertIn("[dry-run]", res.stdout)

    def test_apfs_add_volumes_and_apfsck_gate(self):
        av = load_module("apfs_add_volumes_test", ROOT / "tooling/apfs-tools/apfs-add-volumes.py")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            img = root / "macos.img"
            make_synthetic_apfs_container(img, blocks=128, two_volumes=True)

            ok_ck = root / "apfsck_ok.sh"
            ok_ck.write_text("#!/usr/bin/env bash\nexit 0\n")
            ok_ck.chmod(0o755)

            vg_uuid = uuid.UUID("11223344-5566-4777-8888-99AABBCCDDEE")
            res = av.configure_volume_group(img, volgroup_uuid=vg_uuid, apfsck_bin=ok_ck)
            self.assertEqual(res["apfsck"], "PASS")

            raw = img.read_bytes()
            nx = av.parse_nx_superblock(raw[:4096])
            self.assertTrue(nx["cksum_valid"])
            sys_vol = av.parse_apfs_volume(raw[2 * 4096:3 * 4096])
            data_vol = av.parse_apfs_volume(raw[3 * 4096:4 * 4096])
            self.assertTrue(sys_vol["cksum_valid"])
            self.assertTrue(data_vol["cksum_valid"])
            self.assertEqual(sys_vol["volname"], "PianoSystem")
            self.assertEqual(data_vol["volname"], "Data")
            self.assertEqual(sys_vol["role"], av.APFS_VOL_ROLE_SYSTEM)
            self.assertEqual(data_vol["role"], av.APFS_VOL_ROLE_DATA)
            self.assertEqual(sys_vol["volgroup_id"], str(vg_uuid))
            self.assertEqual(data_vol["volgroup_id"], str(vg_uuid))
            self.assertTrue(sys_vol["features"] & av.APFS_FEATURE_VOLGRP_SYSTEM_INO_SPACE)
            self.assertTrue(data_vol["features"] & av.APFS_FEATURE_VOLGRP_SYSTEM_INO_SPACE)

            # apfsck non-zero must fail closed.
            bad_ck = root / "apfsck_bad.sh"
            bad_ck.write_text("#!/usr/bin/env bash\nexit 1\n")
            bad_ck.chmod(0o755)
            with self.assertRaises(SystemExit):
                av.configure_volume_group(img, volgroup_uuid=vg_uuid, apfsck_bin=bad_ck)

            # Protected partition (#37 windows) must always be refused.
            with self.assertRaises(SystemExit):
                av.configure_volume_group(img, apfsck_bin=ok_ck, partition_name="windows")
            with self.assertRaises(SystemExit):
                av.configure_volume_group(
                    img,
                    apfsck_bin=ok_ck,
                    partition_name="p37",
                    type_guid="EBD0A0A2-B9E5-4433-87C0-68B6B72699C7",
                )

    def test_apfs_init_data_apsb_allocates_distinct_trees_and_patch_hygiene(self):
        apfsck_patch = (ROOT / "tooling/apfs-tools/patches/apfsprogs/0001-apfsck-weird-compressed-metadata.patch").read_text()
        self.assertIn("APFS_FEATURE_VOLGRP_SYSTEM_INO_SPACE\t0x00000010ULL", apfsck_patch)
        self.assertIn("~(APFS_SUPPORTED_FEATURES_MASK | APFS_FEATURE_VOLGRP_SYSTEM_INO_SPACE)", apfsck_patch)
        self.assertNotIn("!(features & APFS_FEATURE_VOLGRP_SYSTEM_INO_SPACE)", apfsck_patch)

        abi_patch = (ROOT / "tooling/apfs-tools/patches/linux-apfs-rw/0001-linux-7.4-abi-compat.patch").read_text()
        self.assertIn("MODULE_DESCRIPTION", abi_patch)
        self.assertNotIn("APFS_HAVE_NOP_MNT_IDMAP", abi_patch)
        vg_patch = (ROOT / "tooling/apfs-tools/patches/linux-apfs-rw/0002-apfs-volume-group-flags-and-block-accounting.patch").read_text()
        self.assertIn("APFS_FEATURE_VOLGRP_SYSTEM_INO_SPACE\t0x00000010ULL", vg_patch)

        av = load_module("apfs_add_volumes_init", ROOT / "tooling/apfs-tools/apfs-add-volumes.py")
        self.assertEqual(av.APFS_FEATURE_VOLGRP_SYSTEM_INO_SPACE, 0x10)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            img = root / "single.img"
            make_synthetic_apfs_container(img, blocks=128, two_volumes=False)

            ok_ck = root / "apfsck_ok.sh"
            ok_ck.write_text("#!/usr/bin/env bash\nexit 0\n")
            ok_ck.chmod(0o755)

            vg_uuid = uuid.UUID("A1B2C3D4-E5F6-4777-8888-99AABBCCDDEE")
            res = av.configure_volume_group(img, volgroup_uuid=vg_uuid, apfsck_bin=ok_ck, init_data_apsb=True)
            self.assertEqual(res["apfsck"], "PASS")

            raw = img.read_bytes()
            nx = av.parse_nx_superblock(raw[:4096])
            self.assertTrue(nx["cksum_valid"])
            self.assertEqual(len(nx["fs_oids"]), 2)

            sys_blk = res["system_volume"]["block"]
            data_blk = res["data_volume"]["block"]
            self.assertNotEqual(sys_blk, data_blk)

            sys_vol = av.parse_apfs_volume(raw[sys_blk * 4096:(sys_blk + 1) * 4096])
            data_vol = av.parse_apfs_volume(raw[data_blk * 4096:(data_blk + 1) * 4096])
            self.assertTrue(sys_vol["cksum_valid"])
            self.assertTrue(data_vol["cksum_valid"])
            self.assertEqual(sys_vol["volgroup_id"], str(vg_uuid))
            self.assertEqual(data_vol["volgroup_id"], str(vg_uuid))
            self.assertNotEqual(sys_vol["vol_uuid"], data_vol["vol_uuid"])

            # Strictly distinct, non-zero OMAP/B-tree OIDs between PianoSystem and Data.
            for field in ("omap_oid", "root_tree_oid", "extentref_tree_oid", "snap_meta_tree_oid"):
                self.assertNotEqual(data_vol[field], 0, field)
                self.assertNotEqual(sys_vol[field], data_vol[field], field)

            # Verify Fletcher-64 checksums of all 5 newly allocated Data metadata blocks.
            omap_blk = data_vol["omap_oid"]
            omap_hdr = raw[omap_blk * 4096:(omap_blk + 1) * 4096]
            self.assertTrue(av.verify_apfs_block_cksum(omap_hdr))
            om_tree_blk = struct.unpack_from("<Q", omap_hdr, 0x30)[0]
            self.assertNotEqual(om_tree_blk, 0)
            omap_tree = raw[om_tree_blk * 4096:(om_tree_blk + 1) * 4096]
            self.assertTrue(av.verify_apfs_block_cksum(omap_tree))
            # OMAP tree maps data_vol["root_tree_oid"] -> root_paddr
            toc_len = struct.unpack_from("<H", omap_tree, 0x2A)[0]
            root_paddr = struct.unpack_from("<Q", omap_tree, 4096 - 40 - 16 + 8)[0]
            self.assertEqual(toc_len, 4)
            alloc_blocks = {data_blk, omap_blk, om_tree_blk, root_paddr,
                            data_vol["extentref_tree_oid"], data_vol["snap_meta_tree_oid"]}
            self.assertEqual(len(alloc_blocks), 6)
            self.assertTrue(av.verify_apfs_block_cksum(raw[root_paddr * 4096:(root_paddr + 1) * 4096]))
            self.assertTrue(av.verify_apfs_block_cksum(raw[data_vol["extentref_tree_oid"] * 4096:(data_vol["extentref_tree_oid"] + 1) * 4096]))
            self.assertTrue(av.verify_apfs_block_cksum(raw[data_vol["snap_meta_tree_oid"] * 4096:(data_vol["snap_meta_tree_oid"] + 1) * 4096]))

    def test_grow_data_store_and_windows_guard(self):
        av = load_module("apfs_add_volumes_grow", ROOT / "tooling/apfs-tools/apfs-add-volumes.py")
        grow = load_module("grow_data_store_test", ROOT / "tooling/apfs-tools/grow-data-store.py")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            img = root / "macos.img"
            make_synthetic_apfs_container(img, blocks=128, two_volumes=True)

            ok_ck = root / "apfsck_ok.sh"
            ok_ck.write_text("#!/usr/bin/env bash\nexit 0\n")
            ok_ck.chmod(0o755)

            dry = grow.grow_container(img, target_bytes=256 * 4096, dry_run=True)
            self.assertEqual(dry["old_blocks"], 128)
            self.assertEqual(dry["new_blocks"], 256)
            self.assertEqual(img.stat().st_size, 128 * 4096)

            res = grow.grow_container(img, target_bytes=256 * 4096, apfsck_bin=ok_ck)
            self.assertEqual(res["apfsck"], "PASS")
            self.assertEqual(img.stat().st_size, 256 * 4096)
            nx = av.parse_nx_superblock(img.read_bytes()[:4096])
            self.assertTrue(nx["cksum_valid"])
            self.assertEqual(nx["block_count"], 256)

            with self.assertRaises(SystemExit):
                grow.grow_container(img, target_bytes=64 * 4096, apfsck_bin=ok_ck)
            with self.assertRaises(SystemExit):
                grow.grow_container(img, target_bytes=512 * 4096, apfsck_bin=ok_ck, partition_name="windows")
            with self.assertRaises(SystemExit):
                grow.grow_container(
                    img,
                    target_bytes=512 * 4096,
                    apfsck_bin=ok_ck,
                    partition_name="part37",
                    type_guid="EBD0A0A2-B9E5-4433-87C0-68B6B72699C7",
                )


class TestLiveRegressionProbeM1(unittest.TestCase):
    def test_probe_checks_sku_ram_and_native_ufs_vg(self):
        probe_path = ROOT / "tools/live-regression-probe.sh"
        text = probe_path.read_text()
        self.assertIn("piano-ram-gb=", text)
        self.assertIn("NativeUfsBlock", text)
        self.assertIn("PianoUfsReadErrors", text)
        self.assertIn("PianoUfsWriteErrors", text)
        self.assertIn("vfs.generic.apfs.rosp", text)
        self.assertIn("PianoSystem", text)
        self.assertNotIn("NativeRamBlock", text)
        subprocess.run(["bash", "-n", str(probe_path)], check=True)


if __name__ == "__main__":
    unittest.main()
