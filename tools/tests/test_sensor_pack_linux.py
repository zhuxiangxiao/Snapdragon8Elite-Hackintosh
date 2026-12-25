#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pure-Python unit tests for out-of-the-box auto-brightness sensor pack integration."""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
BUILD_ALL = REPO / "tooling/linux/build-all-linux.sh"
MAKE_PACK = REPO / "drivers/PianoSensors/tools/make-sensor-pack.py"
SENSORS_LOAD_H = REPO / "drivers/PianoSensors/SensorsLoad.h"
SENSORS_CPP = REPO / "drivers/PianoSensors/PianoSensors.cpp"


class TestSensorPackLinux(unittest.TestCase):
    def _make_repo(self, root: Path) -> Path:
        dst = root / "tooling/linux/build-all-linux.sh"
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(BUILD_ALL.read_bytes())
        dst.chmod(0o755)
        return root

    def _run_dry_image(self, repo: Path, extra_env=None):
        env = os.environ.copy()
        for key in (
            "PIANO_SENSOR_PACK", "PIANO_DATA_PERSIST", "PIANO_SEED",
            "PIANO_INSTALLED_SEED", "PIANO_BOOTARGS_LIVE_DIR",
            "PIANO_MACOS_PART_LAST", "K273_TREE", "PIANO_K27_TREE",
            "PARITY_OUT", "MACOS_SDK", "UNIXNU_RESEARCH",
        ):
            env.pop(key, None)
        if extra_env:
            env.update(extra_env)
        return subprocess.run(
            ["bash", str(repo / "tooling/linux/build-all-linux.sh"), "--dry-run", "image"],
            capture_output=True, text=True, env=env, timeout=30,
        )

    def test_no_pack_skips_with_note(self):
        with tempfile.TemporaryDirectory() as td:
            repo = self._make_repo(Path(td))
            proc = self._run_dry_image(repo)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertNotIn("PIANO_SENSOR_PACK=", proc.stdout)
            if "auto-brightness degrades to manual 600 nits" not in proc.stdout:
                # Host may have /usr/share/piano/sensors installed; ensure it still exits cleanly.
                self.assertIn("make-sensor-pack.py", proc.stdout)

    def test_auto_detects_existing_pack(self):
        with tempfile.TemporaryDirectory() as td:
            repo = self._make_repo(Path(td))
            pack = repo / "out/sensors/piano-sensors.pack"
            pack.parent.mkdir(parents=True)
            pack.write_bytes(b"SSCPACK1")
            proc = self._run_dry_image(repo)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn(f"PIANO_SENSOR_PACK={pack}", proc.stdout)

    def test_explicit_none_disables_auto_detect(self):
        with tempfile.TemporaryDirectory() as td:
            repo = self._make_repo(Path(td))
            pack = repo / "out/sensors/piano-sensors.pack"
            pack.parent.mkdir(parents=True)
            pack.write_bytes(b"SSCPACK1")
            for val in ("none", "0"):
                proc = self._run_dry_image(repo, {"PIANO_SENSOR_PACK": val})
                self.assertEqual(proc.returncode, 0, proc.stderr)
                self.assertNotIn("PIANO_SENSOR_PACK=", proc.stdout)

    def test_explicit_missing_path_fails_fast(self):
        with tempfile.TemporaryDirectory() as td:
            repo = self._make_repo(Path(td))
            missing = repo / "private/missing.pack"
            proc = self._run_dry_image(repo, {"PIANO_SENSOR_PACK": str(missing)})
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("PIANO_SENSOR_PACK missing", proc.stderr)

    def test_sensors_load_alt_and_timeout_wake(self):
        hdr = SENSORS_LOAD_H.read_text()
        self.assertIn('#define SL_PARTITION "esp"', hdr)
        self.assertIn('#define SL_PARTITION_ALT "sunuefi_esp"', hdr)
        cpp = SENSORS_CPP.read_text()
        load_pack = cpp.split("void loadPack()", 1)[1].split("if (part) IOFreeType", 1)[0]
        self.assertIn("native_ufs_part_find(SL_PARTITION,", load_pack)
        self.assertIn("native_ufs_part_find(SL_PARTITION_ALT,", load_pack)
        self.assertIn("waited >= 20", load_pack)
        timeout_block = load_pack.split("if (waited >= 20)", 1)[1].split("IOSleep(1000);", 1)[0]
        self.assertIn("wake(&gRpcEvents, kEvPack);", timeout_block)

    def test_make_sensor_pack_ubuntu_dir_private_and_symlink_refusal(self):
        out_dir = REPO / "out/host-tests"
        out_dir.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory() as td, tempfile.TemporaryDirectory(dir=out_dir) as od:
            udir = Path(td) / "ubuntu"
            (udir / "vendor").mkdir(parents=True)
            (udir / "odm/config").mkdir(parents=True)
            (udir / "registry-private/registry").mkdir(parents=True)
            (udir / "vendor/sns_reg_config").write_bytes(b"version=1\n")
            (udir / "odm/config/json.lst").write_bytes(b"a.json\n")
            (udir / "registry-private/sns_reg_version").write_bytes(b"1\n")
            (udir / "registry-private/registry/private_unit_file").write_bytes(b"cal")
            pack_out = Path(od) / "piano-sensors.pack"
            proc = subprocess.run(
                ["python3", str(MAKE_PACK), "--ubuntu-dir", str(udir), "--out", str(pack_out), "--list"],
                capture_output=True, text=True, timeout=30,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            probe = Path(od) / ".mode_probe"
            probe.write_bytes(b"")
            probe.chmod(0o600)
            if (probe.stat().st_mode & 0o077) == 0:
                self.assertEqual(pack_out.stat().st_mode & 0o077, 0)
            self.assertIn("persist registry: 2 files", proc.stdout)
            self.assertNotIn("private_unit_file", proc.stdout + proc.stderr)
            blob = pack_out.read_bytes()
            self.assertIn(b"/vendor/etc/sensors/sns_reg_config\0", blob)
            self.assertIn(b"/odm/etc/sensors/config/json.lst\0", blob)
            self.assertIn(b"/mnt/vendor/persist/sensors/registry/registry/private_unit_file\0", blob)

            (udir / "vendor/badlink").symlink_to("/etc/passwd")
            bad_out = Path(od) / "bad.pack"
            proc_bad = subprocess.run(
                ["python3", str(MAKE_PACK), "--ubuntu-dir", str(udir), "--out", str(bad_out)],
                capture_output=True, text=True, timeout=30,
            )
            self.assertNotEqual(proc_bad.returncode, 0)
            self.assertIn("symlink", proc_bad.stderr)
            self.assertFalse(bad_out.exists())

    def test_make_sensor_pack_ubuntu_dir_default_registry(self):
        out_dir = REPO / "out/host-tests"
        out_dir.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory() as td, tempfile.TemporaryDirectory(dir=out_dir) as od:
            udir = Path(td) / "ubuntu"
            (udir / "vendor").mkdir(parents=True)
            (udir / "odm/config").mkdir(parents=True)
            (udir / "registry/registry").mkdir(parents=True)
            (udir / "vendor/sns_reg_config").write_bytes(b"version=1\n")
            (udir / "odm/config/json.lst").write_bytes(b"a.json\n")
            (udir / "registry/sns_reg_version").write_bytes(b"1\n")
            (udir / "registry/registry/default_item").write_bytes(b"def")
            pack_out = Path(od) / "default.pack"
            proc = subprocess.run(
                ["python3", str(MAKE_PACK), "--ubuntu-dir", str(udir), "--out", str(pack_out)],
                capture_output=True, text=True, timeout=30,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("generic default", proc.stdout)

    def test_piano_als_service_static_contracts(self):
        import json

        hid_h = (REPO / "drivers/PianoSensors/IOKit/hid/IOHIDEvent.h").read_text()
        self.assertIn("kIOHIDEventTypeAmbientLightSensor = 12", hid_h)
        self.assertIn("ambientLightSensorEvent", hid_h)

        desc = json.loads((REPO / "tooling/k27/kext/PianoSensors.json").read_text())
        self.assertEqual(desc["libraries"].get("com.apple.iokit.IOHIDFamily"), "2.0.0")
        self.assertEqual(desc["libraries"].get("com.unixnu.driver.ARMPlatformStandIn"), "1.0.0")
        self.assertNotIn("ErhaiAdsp", json.dumps(desc))
        self.assertEqual(desc["vtable"]["class"], "PianoAlsService")
        self.assertEqual(desc["vtable"]["base"], "IOHIDEventService")
        self.assertEqual(desc["vtable"]["slots"], 326)
        self.assertEqual(desc["vtable"]["ignore_slots"], [16])

        build_sh = (REPO / "tooling/k27/build-native-piano-sensors.sh").read_text()
        self.assertIn("HID=$K/out/x12377/inc-hid", build_sh)
        self.assertLess(build_sh.index('-I "$P"'), build_sh.index('-I "$HID"'))
        self.assertIn("-D U:TARGET_OS_OSX -D TARGET_OS_OSX=1", build_sh)
        for prefix in ("__ZN17IOHIDEventService", "__ZN10IOHIDEvent", "_sm8750_apps_smmu_owner"):
            self.assertIn(prefix, build_sh)

        cpp = SENSORS_CPP.read_text()
        for marker in (
            "class PianoAlsService : public IOHIDEventService",
            "UInt32 PianoAlsService::getPrimaryUsagePage() { return 65280u; }",
            "UInt32 PianoAlsService::getPrimaryUsage() { return 4u; }",
            '"CurrentLuxValue"',
            "void syncAlsService()",
            "void stopAlsService()",
            "!gEngine->ch[SS_LIGHT].found",
            "Sm8750AppsSmmuGuard",
            "gAlsService && gAlsService->isOpen()",
        ):
            self.assertIn(marker, cpp)
        for banned in ("ErhaiKeyboard", "ErhaiAdsp", "PS_SMMU_BASE"):
            self.assertNotIn(banned, cpp)


if __name__ == "__main__":
    unittest.main()
