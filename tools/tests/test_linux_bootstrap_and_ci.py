#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pure-Python unit tests for the Linux k27 bootstrap, portable shell toolchain helpers,
doctor --mode build, Containerfile, and GitHub Actions artifact workflows."""

from __future__ import annotations

import hashlib
import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]


class TestLinuxK27BootstrapAndPatch0003(unittest.TestCase):
    PATCH = REPO / "k27/patches/k27-tree/0003-build-k27-piano-linux-toolchain-and-optional-kdk.patch"
    BOOTSTRAP = REPO / "tooling/linux/bootstrap-k27-linux.sh"
    PORTABLE = REPO / "tooling/lib/portable.sh"

    def test_k27_tree_patch_0003_and_lock_pin(self):
        self.assertTrue(self.PATCH.is_file())
        ptxt = self.PATCH.read_text()
        for anchor in ("UNIXNU_TOOLCHAIN", "K27_HEADERS_ONLY", "libcc_kext.a", "KDK_ARG"):
            self.assertIn(anchor, ptxt, anchor)
        lock = (REPO / "configs/unixnu.lock").read_text()
        self.assertIn('tree = "5b65418d8360b5f56ff19c146a83b95fd567f096"', lock)

    def test_bootstrap_script_syntax_and_dry_run(self):
        self.assertTrue(self.BOOTSTRAP.is_file())
        self.assertTrue(os.access(self.BOOTSTRAP, os.X_OK), "bootstrap-k27-linux.sh must be executable")
        if (REPO / ".git").exists():
            out = subprocess.run(
                ["git", "-C", str(REPO), "ls-files", "--stage", "--", "tooling/linux/bootstrap-k27-linux.sh"],
                capture_output=True, text=True, check=True,
            ).stdout
            modes = {ln.split("\t")[0].split()[0] for ln in out.splitlines() if "\t" in ln}
            self.assertEqual(modes, {"100755"}, f"bootstrap-k27-linux.sh git mode must be 100755, got {modes}")
        for script in (self.BOOTSTRAP, self.PORTABLE,
                       REPO / "metal-v2/bin/darwin-a830-ld",
                       REPO / "metal-v2/bin/darwin-a830-cc",
                       REPO / "metal-v2/bin/darwin-a830-cxx",
                       REPO / "tooling/linux/install-host-deps.sh",
                       REPO / "tooling/linux/build-all-linux.sh",
                       REPO / "tooling/k273/make-systemos-linux.sh",
                       REPO / "tooling/ci/build-kexts.sh",
                       REPO / "tools/doctor.sh"):
            proc = subprocess.run(["bash", "-n", str(script)], capture_output=True, text=True)
            self.assertEqual(proc.returncode, 0, f"bash -n failed on {script}: {proc.stderr}")
        for sh_script in (self.PORTABLE, REPO / "tools/doctor.sh"):
            proc = subprocess.run(["sh", "-n", str(sh_script)], capture_output=True, text=True)
            self.assertEqual(proc.returncode, 0, f"sh -n failed on {sh_script}: {proc.stderr}")

        proc = subprocess.run(["bash", str(self.BOOTSTRAP), "--dry-run"],
                              cwd=str(REPO), capture_output=True, text=True, timeout=30)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        for marker in ("libcc_kext.a", "libfirehose_kernel.a", "inc-net-piano", "kernel-k27-native.macho"):
            self.assertIn(marker, proc.stdout, marker)

    def test_all_pinned_commit_shas_are_exact_40_hex_and_consistent(self):
        pat = re.compile(r"\b([A-Z0-9_]+_COMMIT)=([0-9a-fA-F]+)\b")
        per_file: dict[str, dict[str, str]] = {}
        for rel in (
            "tooling/linux/bootstrap-k27-linux.sh",
            "container/Containerfile",
        ):
            commits: dict[str, str] = {}
            for lineno, line in enumerate((REPO / rel).read_text().splitlines(), 1):
                for m in pat.finditer(line):
                    name, sha = m.group(1), m.group(2)
                    self.assertRegex(
                        sha,
                        r"^[0-9a-f]{40}$",
                        f"{rel}:{lineno} {name}={sha!r} is not a 40-char lowercase SHA-1",
                    )
                    commits[name] = sha
            self.assertTrue(commits, f"no *_COMMIT constants found in {rel}")
            per_file[rel] = commits

        for key in ("XNU_COMMIT", "DISPATCH_COMMIT", "PLATFORM_COMMIT", "AVAIL_COMMIT"):
            self.assertIn(key, per_file["tooling/linux/bootstrap-k27-linux.sh"])

    def test_portable_sha256_matches_hashlib(self):
        with tempfile.TemporaryDirectory() as tmp:
            sample = Path(tmp) / "sample.bin"
            payload = b"snapdragon8elite-hackintosh-portable-sha256-test\n"
            sample.write_bytes(payload)
            want = hashlib.sha256(payload).hexdigest()
            proc = subprocess.run(
                ["bash", "-c",
                 f'. "{self.PORTABLE}" && piano_sha256_file "{sample}" && '
                 f'piano_sha256_stdin < "{sample}"'],
                capture_output=True, text=True, check=True,
            )
            lines = [ln.strip() for ln in proc.stdout.splitlines() if ln.strip()]
            self.assertEqual(lines, [want, want])

    def test_darwin_a830_ld_uses_portable_probe(self):
        ld_script = (REPO / "metal-v2/bin/darwin-a830-ld").read_text()
        self.assertIn("piano_find_darwin_lld", ld_script)
        self.assertNotIn("${DARWIN_LLD:-ld64.lld-24}", ld_script)

    def test_bootstrap_includes_upstream_pin_verify_stage(self):
        text = self.BOOTSTRAP.read_text()
        self.assertIn("stage_verify()", text)
        self.assertFalse((REPO / "tooling/ci/k27-kernel.sh").exists())

    def test_build_kexts_supports_ci_no_firmware_mode(self):
        text = (REPO / "tooling/ci/build-kexts.sh").read_text()
        for token in ("PIANO_CI_NO_FIRMWARE", "PIANO_GPU_NO_FIRMWARE=1",
                      "PIANO_TOUCH_NO_FIRMWARE=1", "PIANO_KEYBOARD_NO_FIRMWARE=1"):
            self.assertIn(token, text, token)

    def test_seed_script_treats_untracked_v9_tools_and_wallpaper_as_optional(self):
        text = (REPO / "tooling/userland/make-k273-data-seed-linux.sh").read_text()
        self.assertIn("skipping optional USB shell daemon", text)
        self.assertIn("skipping optional GPU pixel probe", text)
        self.assertIn("skipping optional login wallpaper pre-seed", text)
        self.assertIn("skipping optional desktop wallpaper store pre-seed", text)


class TestDoctorBuildMode(unittest.TestCase):
    def test_doctor_build_mode_succeeds_without_adb_or_fastboot(self):
        with tempfile.TemporaryDirectory() as tmp:
            # Build a minimal PATH with core POSIX utilities + python3 + git, excluding adb/fastboot.
            fake_bin = Path(tmp) / "bin"
            fake_bin.mkdir()
            for cmd in ("python3", "git", "df", "awk", "uname", "sh", "bash", "dirname", "sed", "grep", "printf"):
                resolved = shutil.which(cmd)
                if resolved and Path(resolved).exists():
                    os.symlink(resolved, fake_bin / cmd)
            env = dict(os.environ, PATH=str(fake_bin))
            proc = subprocess.run(
                ["sh", str(REPO / "tools/doctor.sh"), "--mode", "build"],
                cwd=str(REPO), env=env, capture_output=True, text=True, timeout=60,
            )
            self.assertNotIn("adb not found", proc.stdout)
            self.assertNotIn("fastboot not found", proc.stdout)
            self.assertIn("UNIXNU_TOOLCHAIN", proc.stdout)


class TestContainerAndArtifactWorkflows(unittest.TestCase):
    CONTAINER = REPO / "container/Containerfile"
    BUILD_CONTAINER = REPO / ".github/workflows/build-container.yml"
    BUILD_ARTIFACTS = REPO / ".github/workflows/build-artifacts.yml"
    CI = REPO / ".github/workflows/ci.yml"

    def test_containerfile_pins_unixnu_setup_toolchain(self):
        self.assertTrue(self.CONTAINER.is_file())
        text = self.CONTAINER.read_text()
        self.assertIn("d830d23b0d19c9322d906c21afeca1d6c54aeffe", text)
        self.assertIn("scripts/linux/setup-toolchain.py /opt/unixnu-linux", text)
        self.assertIn("lld-20", text)
        self.assertIn("rust-src", text)

    def test_workflows_exist_and_keep_redistribution_guard(self):
        for wf in (self.BUILD_CONTAINER, self.BUILD_ARTIFACTS, self.CI):
            self.assertTrue(wf.is_file(), wf)
            text = wf.read_text()
            self.assertIn("SPDX-License-Identifier:", text, wf.name)
            # No GitHub Actions runner context inside workflow/job-level env: blocks.
            in_job_env = False
            for lineno, line in enumerate(text.splitlines(), 1):
                stripped = line.lstrip()
                indent = len(line) - len(stripped)
                if stripped == "env:" and indent <= 4:
                    in_job_env = True
                    continue
                if in_job_env and stripped and not stripped.startswith("#") and indent <= 4:
                    in_job_env = False
                if in_job_env:
                    self.assertNotIn("runner.", line, f"{wf.name}:{lineno} uses runner context in job env:")

        art = self.BUILD_ARTIFACTS.read_text()
        self.assertIn("NativeAdrenoMetalV2-bundle", art)
        self.assertIn("kernel-k27-linux", art)
        self.assertIn("tooling/linux/bootstrap-k27-linux.sh", art)
        self.assertIn("AUTO_FETCH_MESA=1", art)
        self.assertIn("rustup default nightly", art)
        self.assertIn("scripts/repo_manifest.py", art)
        self.assertIn("tooling/k27/k27-tree.sh", art)
        self.assertIn("-print -quit", art)
        self.assertIn("proprietary file detected", art)
        self.assertNotIn("scratch-data.img", art.split("upload-artifact")[1])
        f1_script = (REPO / "metal-v2/build-bundle-f1-a830-debian.sh").read_text()
        self.assertIn("COPYFILE_DISABLE=1 tar ", f1_script)
        self.assertIn("metal_v2_runner:", art)
        self.assertIn("kernel-k27-linux-logs-", art)
        self.assertIn("NativeAdrenoMetalV2-logs-", art)
        self.assertNotIn("brew install meson ninja bison flex llvm lld rustup", art)
        self.assertIn("brew install --force-bottle bison", art)
        self.assertIn("49405e75fbe7ad6f8139a33f59ec8c5112b75b3027405c7b92d19f4c6f02c78a", art)
        self.assertIn("actions/cache@v4", art)
        self.assertIn("smoke_arm64e_link", art)
        self.assertIn("--no-modify-path", art)
        self.assertNotIn("llvm@18", art)
        boot_sh = (REPO / "tooling/linux/bootstrap-k27-linux.sh").read_text()
        self.assertIn("bsd/DEVELOPMENT/bsd_init.o.json", boot_sh)
        self.assertIn("kernel-pass1.log errors", boot_sh)
        self.assertIn("XNU_DRIVERKIT_COMMIT", boot_sh)
        self.assertIn("XNU_TRUSTCACHE_COMMIT", boot_sh)
        self.assertIn("EXTERNAL_HEADERS/TrustCache/API.h", boot_sh)
        self.assertIn("EXTERNAL_HEADERS/CoreEntitlements/V2/API.h", boot_sh)
        kext_py = (REPO / "tooling/k27/build-native-kext.py").read_text()
        self.assertIn("needed_suffixes", kext_py)
        # Anti-script-injection gate: never interpolate inputs.* directly inside shell run: blocks.
        for wf in (self.BUILD_CONTAINER, self.BUILD_ARTIFACTS):
            in_run = False
            run_indent = 0
            for lineno, line in enumerate(wf.read_text().splitlines(), 1):
                stripped = line.lstrip()
                indent = len(line) - len(stripped)
                if stripped.startswith("run:"):
                    in_run = True
                    run_indent = indent
                    if "${{ inputs." in stripped:
                        self.fail(f"{wf.name}:{lineno} interpolates inputs.* directly in run:")
                    continue
                if in_run and stripped and indent <= run_indent:
                    in_run = False
                if in_run and "${{ inputs." in line:
                    self.fail(f"{wf.name}:{lineno} interpolates inputs.* directly inside run: block")

        ci = self.CI.read_text()
        self.assertIn("tooling/k27/fetch-k27-tree.sh", ci)
        self.assertIn("tooling/linux/bootstrap-k27-linux.sh --dry-run", ci)


class TestK27TreePatch0004KcKeep(unittest.TestCase):
    """0004 de-spaces 0001's driverkit.serial line and appends the seven root piano
    input/security kexts to configs/kc-keep.txt; the lock's tree pin must be the tree
    base abcbc18 + 0001-0004 gives, and the fetch script must keep globbing numbered
    patches (never a hardcoded list)."""

    PATCH = REPO / "k27/patches/k27-tree/0004-kc-keep-topcase-bt-hid-acm-fairplay.patch"
    FETCH = REPO / "tooling/k27/fetch-k27-tree.sh"
    LOCK = REPO / "configs/unixnu.lock"

    def test_patch_de_spaces_and_adds_the_seven_root_kexts(self):
        self.assertTrue(self.PATCH.is_file())
        text = self.PATCH.read_text()
        self.assertIn("diff --git a/configs/kc-keep.txt b/configs/kc-keep.txt", text)
        self.assertRegex(text, r"(?m)^@@ -\d+(?:,\d+)? \+\d+(?:,\d+)? @@")
        added = [ln for ln in text.splitlines() if ln.startswith("+com.apple.driver.")]
        self.assertEqual(len(added), 8, added)
        for kext in ("AppleCredentialManager", "AppleTopCaseDriverV2",
                     "AppleTopCaseHIDEventDriver", "AppleActuatorDriver",
                     "AppleBluetoothMultitouch", "IOBluetoothHIDDriver",
                     "FairPlayIOKit"):
            self.assertIn(f"com.apple.driver.{kext}", text)
        self.assertNotIn("+com.apple.driver.AppleUSBTopCaseDriver", text)
        self.assertNotIn("+com.apple.driver.AppleHIDKeyboard", text)

    def test_fetch_script_globs_numbered_patches(self):
        script = self.FETCH.read_text()
        self.assertIn('patches=("$D/$PATCH_DIR"/0*.patch)', script)

    def test_lock_pins_the_tree_with_0004(self):
        lock = self.LOCK.read_text()
        self.assertIn('tree = "5b65418d8360b5f56ff19c146a83b95fd567f096"', lock)


if __name__ == "__main__":
    unittest.main()
