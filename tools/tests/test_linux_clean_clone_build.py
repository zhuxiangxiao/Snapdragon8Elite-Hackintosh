#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Regression gates for a clean Linux clone build: the flags, exec bits and paths a fresh
checkout needs before the kext builds and host tests can run (link wrappers, submodule
recursion, the Linux CommonCrypto shim, exec bits on the run suites the kext builds invoke,
the retired package/ layout, the verified-block-only globals, the C host tests' portability,
the build scripts' Linux toolchain resolution and Metal bundle paths, and the CI gates that
keep all of it honest).

Run: python3 -m unittest discover -s tools/tests -v
"""

import importlib.util
import re
import shutil
import subprocess
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
TOOLS = REPO / "tools"


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


parity = load_module("check_oss_parity", TOOLS / "check-oss-parity.py")


def git_modes(rel):
    out = subprocess.run(["git", "-C", str(REPO), "ls-files", "--stage", "--", rel],
                         capture_output=True, text=True, check=True).stdout
    return {line.split("\t")[0].split()[0] for line in out.splitlines() if "\t" in line}


class TestLinkWrappersFuseLld(unittest.TestCase):
    """Clang's Darwin driver only forwards -platform_version when the link goes through lld
    explicitly (-fuse-ld=lld); --ld-path alone leaves it off and ld64.lld refuses."""

    def test_link_branches_fuse_lld_before_ld_path(self):
        for name in ("darwin-a830-cc", "darwin-a830-cxx"):
            text = (REPO / "metal-v2" / "bin" / name).read_text()
            link_lines = [line for line in text.splitlines() if "--ld-path" in line]
            self.assertEqual(len(link_lines), 1, name)
            line = link_lines[0]
            self.assertIn("-fuse-ld=lld", line, name)
            self.assertLess(line.index("-fuse-ld=lld"), line.index("--ld-path"), name)


class TestFrame2FixtureGeneration(unittest.TestCase):
    """build.rs embeds the local Metal -> ir3 fixtures when they exist; the generated include
    path must carry the assets/ segment so both a fixture-full tree and a clean clone compile."""

    def test_generated_include_path_uses_the_assets_dir(self):
        text = (REPO / "metal-v2" / "unixnu-nativemetal" / "rust" / "harness-host" / "build.rs").read_text()
        self.assertIn('/assets/{rel}', text)
        self.assertIn('F2_FRAME2_ASSETS_PRESENT', text)


class TestFirmwareSubmodulesAreRecursive(unittest.TestCase):
    def test_setup_mu_updates_submodules_recursively(self):
        text = (REPO / "tooling" / "firmware" / "setup-mu.sh").read_text()
        self.assertRegex(text, r"submodule update[^\n]*--init --recursive")


class TestLinuxCommonCryptoShim(unittest.TestCase):
    SHIM = REPO / "drivers" / "include" / "linux-host" / "CommonCrypto" / "CommonDigest.h"

    def test_shim_exists_and_covers_the_used_surface(self):
        self.assertTrue(self.SHIM.is_file())
        text = self.SHIM.read_text()
        for symbol in ("CC_SHA256_DIGEST_LENGTH", "CC_SHA256_CTX", "CC_SHA256_Init",
                       "CC_SHA256_Update", "CC_SHA256_Final", "CC_SHA256", "CC_LONG"):
            self.assertIn(symbol, text, symbol)
        self.assertIn("#include <openssl/sha.h>", text)
        self.assertIn("OPENSSL_SUPPRESS_DEPRECATED", text)

    def test_no_references_to_the_untracked_include_dir(self):
        names = subprocess.run(["git", "-C", str(REPO), "ls-files"],
                               capture_output=True, text=True, check=True).stdout.splitlines()
        for name in names:
            if not name.endswith((".sh", ".py")):
                continue
            if name == "tools/tests/test_linux_clean_clone_build.py":
                continue          # this gate quotes the forbidden path in its own source
            text = (REPO / name).read_text(errors="replace")
            self.assertNotIn("out/linux-host-include", text, name)

    def test_video_builds_point_at_the_tracked_shim(self):
        builder = (REPO / "tooling" / "k27" / "build-native-piano-video.sh").read_text()
        runner = (REPO / "drivers" / "PianoVideo" / "tests" / "run-bringup-host.sh").read_text()
        self.assertIn('-I "$D/drivers/include/linux-host"', builder)
        self.assertIn("-I drivers/include/linux-host", runner)


class TestRunSuitesAreExecutable(unittest.TestCase):
    """A clean clone must be able to run the host suites the kext builds invoke directly."""

    REQUIRED = ("drivers/common/tests/run.sh", "drivers/PianoDwc3/tests/run.sh")

    def test_run_suites_tracked_as_755(self):
        targets = set(self.REQUIRED)
        for script in sorted((REPO / "tooling" / "k27").glob("build-native-*.sh")):
            base = None
            for line in script.read_text().splitlines():
                if line.lstrip().startswith("#"):
                    continue          # prose, not a command
                for match in re.finditer(r'\$D/([A-Za-z0-9_./-]*run[A-Za-z0-9_-]*\.sh)', line):
                    targets.add(match.group(1))
                assign = re.match(r'\s*(?:P|D)=\$D/([A-Za-z0-9_./-]+)\s*$', line)
                if assign:
                    base = assign.group(1)
                if base:
                    for match in re.finditer(r'\$(?:P)/([A-Za-z0-9_./-]*run[A-Za-z0-9_-]*\.sh)', line):
                        targets.add(f"{base}/{match.group(1)}")
        for rel in sorted(targets):
            self.assertTrue((REPO / rel).is_file(), rel)
            self.assertEqual(git_modes(rel), {"100755"}, f"{rel}: git modes {git_modes(rel)}")


class TestNoStalePackagePaths(unittest.TestCase):
    REPORTED = ("drivers/include/tests/region0_allow_check.py",
                "drivers/PianoIR/tests/run-ir-host.sh",
                "drivers/common/tests/run-firmware-tests.py",
                "drivers/PianoBluetooth/tests/run-firmware-host.py")

    def test_reported_files_have_no_package_refs(self):
        for rel in self.REPORTED:
            self.assertNotIn("package/", (REPO / rel).read_text(), rel)

    def test_build_scripts_have_no_functional_package_refs(self):
        self.assertEqual(parity.find_stale_package_refs(REPO), [])


class TestVerifiedOnlyGlobalsAndDeadVariables(unittest.TestCase):
    def test_native_ufs_root_globals_guarded(self):
        text = (REPO / "drivers" / "NativeUfs" / "NativeUfs.cpp").read_text()
        idx = text.index("static uint32_t gRootObjects;")
        guard = text.rfind("#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK", 0, idx)
        self.assertGreater(guard, -1)
        # every use sits behind the same guard
        self.assertEqual(text.count("gRootObjects = layout->objects;"), 1)

    def test_piano_dp_has_no_write_only_counter(self):
        self.assertNotIn("gLoads", (REPO / "drivers" / "PianoDp" / "PianoDp.cpp").read_text())

    def test_kext_build_appends_to_caller_ccc_overrides(self):
        text = (REPO / "tooling" / "k27" / "build-native-kext.py").read_text()
        self.assertIn("os.environ.get('CCC_OVERRIDE_OPTIONS')", text)


C_TESTS = (
    "drivers/PianoAudio/tests/pcm_host.c",
    "drivers/PianoAudio/tests/live_host.c",
    "drivers/PianoAudio/tests/session_host.c",
    "drivers/PianoSensors/tests/orient.c",
    "drivers/PianoSensors/tests/load.c",
    "drivers/PianoSensors/tests/bringup.c",
)


@unittest.skipUnless(shutil.which("cc"), "no C compiler")
class TestHostCTestPortability(unittest.TestCase):
    def test_syntax_under_c11_werror(self):
        for rel in C_TESTS:
            result = subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsyntax-only",
                                     str(REPO / rel)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, f"{rel}: {result.stderr}")

    def test_no_comment_backslash_hazards_in_driver_sources(self):
        # A trailing backslash in a // comment is a -Wcomment multi-line-comment hazard under
        # GCC -Werror (clang stays quiet, so only a gcc-built host test ever sees it).
        for ext in ("*.c", "*.h", "*.cpp", "*.mm"):
            for path in sorted((REPO / "drivers").rglob(ext)):
                for i, line in enumerate(path.read_text(errors="replace").splitlines(), 1):
                    self.assertNotRegex(line, r"^\s*//.*\\$",
                                        f"{path.relative_to(REPO)}:{i} ends a // comment with a backslash")

    def test_feature_and_math_guards_present(self):
        load = (REPO / "drivers" / "PianoSensors" / "tests" / "load.c").read_text()
        self.assertLess(load.index("_POSIX_C_SOURCE"), load.index("#include"))
        for rel in ("drivers/PianoAudio/tests/pcm_host.c", "drivers/PianoAudio/tests/live_host.c",
                    "drivers/PianoSensors/tests/orient.c"):
            text = (REPO / rel).read_text()
            self.assertIn("#define M_PI", text, rel)
            self.assertLess(text.index("_POSIX_C_SOURCE"), text.index("#include <math.h>"), rel)
        bringup = (REPO / "drivers" / "PianoSensors" / "tests" / "bringup.c").read_text()
        self.assertRegex(bringup, r"if \(length\)\s*(?:/\*[^*]*\*/\s*)?memcpy\(copy, blob, length\)")


class TestLinuxPortabilityOfBuildScripts(unittest.TestCase):
    """The kext/image build scripts must run on a clean Linux clone: no unguarded xcrun, no
    BSD-only cp -c without a fallback, no unguarded Homebrew paths, no stale kernel tag, and
    the F1 Metal V2 bundle path next to the legacy Turnip one (the real-user Linux build
    breakpoints), plus the CI gates that keep all of it honest."""

    VIDEO = REPO / "tooling" / "k27" / "build-native-piano-video.sh"
    A830 = REPO / "tooling" / "k27" / "build-native-piano-a830.sh"
    XHCI = REPO / "tooling" / "k27" / "build-native-piano-xhcihost.sh"
    IMAGE = REPO / "tooling" / "k27" / "build-native-image.sh"
    KC = REPO / "tooling" / "kc" / "build-kc-k27.sh"
    PREPARE = REPO / "tooling" / "k273" / "prepare-k27-tree.sh"

    def _assert_every_xcrun_is_guarded(self, path):
        """Every xcrun mention (prose included) must sit near a platform guard: a Darwin test,
        a `command -v xcrun` probe, or macOS-specific wording (the actionable error messages
        that tell macOS users the SDK is found automatically)."""
        lines = path.read_text().splitlines()
        guards = ("Darwin", "command -v xcrun", "macOS", "Xcode")
        for i, line in enumerate(lines):
            if "xcrun" in line and not line.lstrip().startswith("#"):
                window = "\n".join(lines[max(0, i - 12):i + 1])
                self.assertTrue(any(g in window for g in guards),
                                f"{path.name}:{i + 1} uses xcrun outside a guarded context")

    def test_video_serializer_tests_resolve_host_cxx(self):
        text = self.VIDEO.read_text()
        self.assertIn("HOST_CXX", text)
        self.assertIn('elif [ "$(uname)" = Darwin ]; then', text)
        self.assertIn('"${HOST_CXX[@]}" -std=c++20 -O2', text)
        self._assert_every_xcrun_is_guarded(self.VIDEO)

    def test_a830_sdk_resolution_is_actionable_on_linux(self):
        text = self.A830.read_text()
        self.assertIn("PIANO_MACOS_SDK", text)
        self.assertIn("/opt/macos-sdk", text)
        self.assertIn("command -v xcrun", text)
        self.assertIn("Error: MACOS_SDK is unset", text)
        self._assert_every_xcrun_is_guarded(self.A830)

    def test_xhci_thunks_compiler_chain(self):
        text = self.XHCI.read_text()
        self.assertIn("DARWIN_CC", text)
        self.assertIn("metal-v2/bin/darwin-a830-cc", text)
        self.assertIn("command -v xcrun", text)
        # xcrun needs the tool name before its options: the bare-Darwin fallback must be
        # `xcrun clang -arch arm64e`, never `xcrun -arch ...` (which xcrun rejects).
        self.assertIn("THUNK_FLAGS=(clang -arch arm64e)", text)
        self._assert_every_xcrun_is_guarded(self.XHCI)

    def test_kc_script_resolves_llvm_nm_without_homebrew_assumption(self):
        text = self.KC.read_text()
        self.assertIn("LLVM_NM", text)
        self.assertIn("LLVM_BIN", text)
        for name in ("llvm-nm-23", "llvm-nm-22", "llvm-nm-21", "llvm-nm-20", "llvm-nm-19", "llvm-nm-18"):
            self.assertIn(name, text, name)
        lines = text.splitlines()
        for i, line in enumerate(lines):
            if "/opt/homebrew" in line or "/usr/local/opt/llvm" in line:
                window = "\n".join(lines[max(0, i - 12):i + 1])
                self.assertIn("Darwin", window,
                              f"{self.KC.name}:{i + 1} Homebrew path outside a Darwin guard")

    def test_tree_prepare_falls_back_off_apfs_clone(self):
        text = self.PREPARE.read_text()
        self.assertIn("cp -a --reflink=auto", text)   # GNU cp on Linux
        self.assertRegex(text, r'cp -c -R .*2>\s*/dev/null \|\| \{ rm -rf .*; cp -a ')

    def test_image_script_has_no_stale_kernel_tag_and_offers_both_bundle_paths(self):
        text = self.IMAGE.read_text()
        self.assertNotIn("kernel-k27-0059", text)
        self.assertIn("K27_TREE_TOP:-0066", text)
        self.assertIn("PIANO_METAL_V2_BUNDLE", text)
        self.assertIn("build-bundle-f1-a830-debian.sh", text)
        self.assertIn(".cache/mesa-work", text)   # the legacy Turnip tree guard
        self.assertIn("PIANO_PROFILE", text)
        # an explicitly set PIANO_PROFILE passes through to the image builder; unset keeps
        # the bare call (the builder's own defaults stay authoritative).
        self.assertIn('COMMON+=(--profile "$PIANO_PROFILE")', text)

    def test_ci_carries_the_new_linux_gates(self):
        text = (REPO / ".github" / "workflows" / "ci.yml").read_text()
        self.assertIn("run_pm4_a830_flex_tests", text)
        self.assertIn("gop_host.cpp", text)
        self.assertIn("bash -n", text)
        self.assertIn("clean-ubuntu-e2e-synthesis", text)
        self.assertIn("fetch-pins.py --only UniXNU,UniXNU-sm8750-common", text)
        self.assertIn("gate6a_adt_boot_properties", text)
        self.assertIn("load_profile", text)
        self.assertIn("sync-runtime.sh --root", text)
        # Gate 6A runs on the packing-synthesized ADT: the profile's movable tail goes
        # through boot_args.fit + with_set (/chosen/piano-boot-args-ram) before the check,
        # exactly like build-ram-images.py does during image packing.
        self.assertIn("boot_args.fit(args, \"ram\", reserve=len(\" sheng-smp=1\"))", text)
        self.assertIn('boot_args.with_set(adt, "ram", tail)', text)
        # GitHub Actions does not expose the `runner` context inside workflow- or job-level
        # `env:` blocks; referencing `${{ runner.* }}` there fails workflow parsing before any
        # job starts. Keep UNIXNU_RESEARCH exported from a step via $GITHUB_ENV instead.
        self.assertIn('UNIXNU_RESEARCH=$RUNNER_TEMP/unixnu-research', text)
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
                self.assertNotIn("runner.", line,
                                 f".github/workflows/ci.yml:{lineno} uses runner context inside job-level env:")


class TestRunnerPlatformGuards(unittest.TestCase):
    def test_audio_control_host_is_darwin_only(self):
        text = (REPO / "drivers" / "PianoAudio" / "tests" / "run-audio-host.sh").read_text()
        self.assertRegex(text, r'if \[ "\$\(uname -s\)" = Darwin \]; then\s*\n\s*run_test control_host')
        self.assertIn("SKIP control_host", text)

    def test_firmware_tests_skip_the_darwin_chain_off_macos(self):
        text = (REPO / "drivers" / "common" / "tests" / "run-firmware-tests.py").read_text()
        self.assertIn("sys.platform == 'darwin'", text)
        self.assertIn("SKIP firmware_host", text)
        self.assertIn("SKIP kernel-constraint compile", text)

    def test_sensors_runner_defaults_asan_off_leaks_on_linux(self):
        text = (REPO / "drivers" / "PianoSensors" / "tests" / "run-host-tests.py").read_text()
        self.assertRegex(text, r"sys\.platform != 'darwin'")
        self.assertIn("detect_leaks=0", text)


class TestK273Patch0022TrustCacheChain(unittest.TestCase):
    """0022 adds the 27.3 secondary loadable trust-cache chain to Types.h: the
    kTCQueryTypeSecondaryLoadable query type and the secondaryLoadableTCHead field
    after loadableTCHead; prepare-k27-tree.sh applies patches/k273 by glob, so the
    file only needs to parse and carry both."""

    PATCH = REPO / "k27" / "patches" / "k273" / "0022-trustcache-secondary-loadable-chain.patch"
    README = REPO / "k27" / "patches" / "k273" / "README.md"

    def test_patch_parses_and_carries_the_chain(self):
        self.assertTrue(self.PATCH.is_file())
        text = self.PATCH.read_text()
        self.assertIn("diff --git a/EXTERNAL_HEADERS/TrustCache/Types.h "
                      "b/EXTERNAL_HEADERS/TrustCache/Types.h", text)
        self.assertRegex(text, r"(?m)^@@ -249,6 \+249,9 @@")
        self.assertRegex(text, r"(?m)^@@ -294,6 \+297,8 @@")
        added = [ln for ln in text.splitlines()
                 if ln.startswith("+") and not ln.startswith("+++")]
        self.assertEqual(len(added), 5, added)
        self.assertIn("+    kTCQueryTypeSecondaryLoadable = 0x03,", text)
        self.assertIn(" TrustCache_t *loadableTCHead;", text)
        self.assertIn("+    TrustCache_t *secondaryLoadableTCHead;", text)
        self.assertGreater(text.index("+    TrustCache_t *secondaryLoadableTCHead;"),
                           text.index(" TrustCache_t *loadableTCHead;"))

    def test_readme_registers_0022(self):
        self.assertIn("0022-trustcache-secondary-loadable-chain.patch",
                      self.README.read_text())


class TestD18LinuxBuildScriptFixes(unittest.TestCase):
    """The clean-clone audit's build-script fixes: build-native-kext.py's fakeroot include and
    warning suppressions, build-piano-rotated.sh's pure-Linux toolchain, and self-tests.py's
    Linux clang mapping."""

    def test_build_native_kext_fakeroot_and_suppressions(self):
        text = (REPO / "tooling/k27/build-native-kext.py").read_text()
        self.assertIn("if (X / 'fakeroot/usr/include').is_dir():", text)
        self.assertIn("'-Wno-unknown-warning-option'", text)
        self.assertIn("'-Wno-unused-but-set-global'", text)

    def test_piano_rotated_is_pure_linux(self):
        text = (REPO / "tooling/k27/build-piano-rotated.sh").read_text()
        for gone in ("xcrun", "plutil", "codesign"):
            self.assertNotIn(gone, text)
        self.assertIn("darwin-a830-cc", text)
        self.assertIn("sign_macho_4k.py", text)
        self.assertIn("plistlib.loads", text)

    def test_self_tests_linux_clang_mapping(self):
        text = (REPO / "scripts/ci/self-tests.py").read_text()
        self.assertIn("_LINUX_CLANG = sys.platform.startswith('linux')", text)
        self.assertIn("+-Wno-error=missing-designated-field-initializers", text)
        self.assertIn(r"re.sub(r'^(cc)(?=\s)', r'clang', line, count=1)", text)


if __name__ == "__main__":
    unittest.main()
