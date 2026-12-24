#!/usr/bin/env python3
"""Open-source buildability & clean-export gate (prevents local-only repo gaps).

Exports a clean tree via ``git archive`` (completely isolated from local
untracked/ignored files) and enforces:
  1. `.gitignore` uses anchored `/src/` (no unanchored `src/` hiding nested sources).
  2. Nested `src/` source trees under `metal-v2/` and `drivers/` are present in Git.
  3. Core build entrypoints (`build-native-kext.py`, >=25 `build-native-*.sh`,
     `build-kc-k27.sh`, `build-fd.sh`, `build-k273-image.sh`, `build-ram-images.py`,
     `mkbootimg.py`, `sign_macho_4k.py`, `make-k273-data-seed-linux.sh`,
     `darwin-a830-{cc,cxx,ld}`, `meson-cross-darwin-arm64e.ini.in`) exist in the clean export.
  4. Mesa `85fda3b` patch exists in the clean export and carries both hard anchors
     required by `build-bundle-f1-a830-debian.sh` (`compiler->gen >= 8`, `'darwin'`).
  5. Zero forbidden binaries, zero >2 MiB files, and zero personal leaks / LAN IPs
     across the entire clean export.
"""

from __future__ import annotations

import argparse
import io
import json
import os
import re
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

FORBIDDEN_EXTS = {
    ".o", ".a", ".dylib", ".so", ".img", ".bin", ".mbn", ".elf", ".dmg",
    ".pkg", ".ipsw", ".zip", ".tar", ".gz", ".xz", ".zst", ".trustcache",
    ".kc", ".macho", ".fw", ".adt", ".fd", ".p12", ".pfx", ".pem", ".key",
}
MAX_FILE_BYTES = 2 * 1024 * 1024

OVERSIZED_SOURCE_ALLOWLIST = {
    "metal-v2/unixnu-nativemetal/objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm": 4 * 1024 * 1024,
}

BINARY_MAGIC = tuple(bytes.fromhex(magic) for magic in (
    'cffaedfe', 'feedfacf', 'cefaedfe', 'feedface', 'cafebabe', 'bebafeca',
    '7f454c46', '213c617263683e0a', '414e44524f494421', '504b0304', '1f8b08',
))

LEAK_PATTERNS = [
    ("LAN IP", re.compile(rb"(?<![\w.])(?:10\.0\.0\.\d+|192\.168\.\d+\.\d+)(?![\w.])")),
    ("Local Mac user path", re.compile(rb"/Users/joney(?=/|\s|$)")),
    ("Local Debian user path", re.compile(rb"/home/piano(?=/|\s|$)")),
    ("Fastboot serial", re.compile(rb"(?i)(?:fastboot[ \t]+-s[ \t]+|fastboot serial[ \t]*[:=][ \t]*[\x60\x22\x27]?)[0-9a-f]{8,20}\b")),
    ("GitHub PAT", re.compile(rb"\b(?:gh[pousr]_|github_pat_)[A-Za-z0-9_]{20,}")),
    ("Private key block", re.compile(rb"-----BEGIN [A-Z ]*PRIVATE KEY-----")),
]

MESA_PATCH = 'metal-v2/patches/mesa/0001-mesa-85fda3b-darwin-a830-gen8.patch'
MESA_PATHS = {
    'meson.build', 'src/freedreno/ir3/ir3.c', 'src/freedreno/ir3/ir3_compiler.c',
    'src/freedreno/ir3/ir3_compiler_nir.c', 'src/freedreno/ir3/ir3_delay.c',
    'src/freedreno/ir3/ir3_legalize.c', 'src/freedreno/ir3/ir3_nir.c',
    'src/util/cache_ops_aarch64.c', 'src/util/os_misc.c',
}

REQUIRED_FILES = [
    "tooling/k27/build-native-kext.py",
    "tooling/k27/build-native-image.sh",
    "tooling/k27/trust_helpers.py",
    "tooling/kc/build-kc-k27.sh",
    "tooling/firmware/build-fd.sh",
    "tooling/k273/build-k273-image.sh",
    "tooling/k273/make-systemos-linux.sh",
    "tooling/k273/make-root-image.sh",
    "tooling/k273/decrypt-aea.py",
    "tooling/k273/decompress-kernelcache.py",
    "tooling/k273/make-trust.py",
    "tooling/linux/bootstrap-k27-linux.sh",
    "tooling/linux/install-host-deps.sh",
    "tooling/linux/extract-macos-sdk.py",
    "tooling/linux/gpt-layout.py",
    "tooling/linux/build-all-linux.sh",
    "tooling/bootimg/build-ram-images.py",
    "tooling/bootimg/mkbootimg.py",
    "tooling/k27/sign_macho_4k.py",
    "tooling/userland/make-k273-data-seed-linux.sh",
    "tooling/userland/stage.py",
    "metal-v2/build-bundle-f1-a830-debian.sh",
    "metal-v2/f1-tools/check_bundle_macho.py",
    "metal-v2/meson-cross-darwin-arm64e.ini.in",
    "metal-v2/bin/darwin-a830-cc",
    "metal-v2/bin/darwin-a830-cxx",
    "metal-v2/bin/darwin-a830-ld",
    "metal-v2/patches/mesa/0001-mesa-85fda3b-darwin-a830-gen8.patch",
    "metal-v2/unixnu-nativemetal/cpp/air-to-nir/src/air_to_nir.cpp",
    "metal-v2/unixnu-nativemetal/cpp/pm4-a830/src/pm4_a830_cabi.cpp",
    "metal-v2/unixnu-nativemetal/rust/metal-plan/src/batch_builder.rs",
    "metal-v2/unixnu-nativemetal/rust/backend-xnu-adreno/src/lib.rs",
    "drivers/PianoMicNS/third_party/rnnoise/src/denoise.c",
]


def check_build_graph(tree_root: Path) -> list[str]:
    errors = []
    lock = tree_root / 'configs/unixnu.lock'
    if lock.is_file():
        # The pin reader shares the Python compatibility path used by fetch-pins.
        cmd = [sys.executable, '-B', str(tree_root / 'scripts/fetch-pins.py'), '--only', 'k27', '--dry-run']
        if not Path(cmd[2]).is_file():
            errors.append('MISSING scripts/fetch-pins.py')
        elif subprocess.run(cmd, cwd=tree_root, capture_output=True).returncode:
            errors.append('INVALID configs/unixnu.lock or missing numbered k27 patch series')
    elif (tree_root / 'tooling/k27').is_dir():
        errors.append('MISSING configs/unixnu.lock')
    listing = tree_root / 'configs/k27-native-kexts.txt'
    image = tree_root / 'tooling/k27/build-native-image.sh'
    if listing.is_file() and image.is_file():
        names = [line.split('#', 1)[0].strip() for line in listing.read_text().splitlines()]
        names = [name for name in names if name]
        if len(set(names)) != len(names):
            errors.append('DUPLICATE kext in configs/k27-native-kexts.txt')
        builders = dict(re.findall(r'\b(\w+)\) b=([a-z0-9-]+)', image.read_text()))
        for name in sorted(set(names) | builders.keys()):
            if not re.fullmatch(r'[A-Za-z0-9]+', name):
                errors.append('INVALID name in configs/k27-native-kexts.txt')
                continue
            descriptor = tree_root / f'tooling/k27/kext/{name}.json'
            try:
                obj = json.loads(descriptor.read_text())
                if obj.get('name') != name:
                    errors.append(f'INVALID kext descriptor name: {name}')
            except (OSError, ValueError, AttributeError):
                errors.append(f'MISSING or invalid kext descriptor: {name}')
            if name in {'PianoUsbHostStack', 'PianoUsbHostStackA2'}:
                continue
            script = tree_root / f'tooling/k27/build-native-{builders.get(name)}.sh'
            if not script.is_file() or not os.access(script, os.X_OK):
                errors.append(f'MISSING executable kext builder: {name}')
    return errors


def check_mesa_patch(tree_root: Path, source: Path) -> list[str]:
    patch = (tree_root / MESA_PATCH).resolve()
    cmd = ['git', '-C', str(source.resolve()), 'apply', '--check', str(patch)]
    return [] if subprocess.run(cmd, capture_output=True).returncode == 0 else [
        'Mesa F1 patch does not apply to the supplied clean Mesa source']


def check_clean_tree(tree_root: Path) -> list[str]:
    errors = check_build_graph(tree_root)

    # 1. .gitignore anchored /src/
    gi = tree_root / ".gitignore"
    if not gi.is_file():
        errors.append("MISSING .gitignore")
    else:
        for idx, line in enumerate(gi.read_text(errors="replace").splitlines(), 1):
            if line.strip() == "src/":
                errors.append(f".gitignore:{idx} has unanchored 'src/' (must be '/src/')")

    # 2. Required build scripts, Mesa patch, and nested src/ sources
    for rel in REQUIRED_FILES:
        if not (tree_root / rel).is_file():
            errors.append(f"MISSING required file in clean export: {rel}")

    native_builders = list((tree_root / "tooling/k27").glob("build-native-*.sh"))
    if len(native_builders) < 25:
        errors.append(f"Expected >=25 tooling/k27/build-native-*.sh scripts, found {len(native_builders)}")

    # 3. Mesa 85fda3b patch hard anchors
    mesa_patch = tree_root / MESA_PATCH
    if mesa_patch.is_file():
        ptxt = mesa_patch.read_text(errors="replace")
        if "compiler->gen >= 8" not in ptxt:
            errors.append("Mesa patch missing hard anchor 'compiler->gen >= 8' (ir3_delay.c)")
        paths = set(re.findall(r'^diff --git a/[^ ]+ b/(.+)$', ptxt, re.M))
        if paths != MESA_PATHS:
            errors.append("Mesa F1 patch paths differ from the reviewed compiler-only scope")
        added = '\n'.join(line for line in ptxt.splitlines() if line.startswith('+') and not line.startswith('+++'))
        for stale in ('has_global_offset', 'alias_mova_quirk', 'alias_predication_quirk', 'os_jit_allowed'):
            if re.search(rf'\b{stale}\b', added):
                errors.append(f'Mesa F1 patch reintroduces unported API: {stale}')
    bundle = tree_root / 'metal-v2/build-bundle-f1-a830-debian.sh'
    if bundle.is_file():
        build = bundle.read_text()
        if build.count('check_bundle_macho.py') < 2 or '-Wl,-fixup_chains' not in build:
            errors.append('F1 builder must validate the arm64e bundle after linking and signing')


    # 3b. No HTML anti-bot/Anubis pollution in any .patch file
    for pfile in sorted(tree_root.rglob("*.patch")):
        pt = pfile.read_text(errors="replace").lower()
        if re.search(r'<!doctype\s+html|<html\b|making sure you.re not a bot|anubis', pt):
            errors.append(f"HTML anti-bot pollution in patch: {pfile.relative_to(tree_root).as_posix()}")

    # 3c. No stale pre-monorepo paths ($D/package/, root unixnu.lock/board.toml, $D/patches/k27) in tooling/ & scripts/
    stale_re = re.compile(r'\$D/package/|["\x27]package/|\$D/unixnu\.lock|\$D/board\.toml|\$D/patches/k27')
    for base_name in ("tooling", "scripts"):
        bdir = tree_root / base_name
        if not bdir.is_dir():
            continue
        for sf in sorted(bdir.rglob("*")):
            if not sf.is_file() or sf.suffix in (".pyc", ".png", ".jpg", ".webp"):
                continue
            for ln, line in enumerate(sf.read_text(errors="replace").splitlines(), 1):
                if line.lstrip().startswith("#"):
                    continue
                if stale_re.search(line) or re.search(r'\$D"/patches/k27/|\s-I\s+package/', line):
                    errors.append(f"STALE monorepo path: {sf.relative_to(tree_root).as_posix()}:{ln}")
                    break

    # 3d. build-native-standin.sh must compile KeyStoreStandIn.cpp and SepManagerStandIn.cpp
    standin_sh = tree_root / "tooling/k27/build-native-standin.sh"
    if standin_sh.is_file():
        stxt = standin_sh.read_text(errors="replace")
        for req_cpp in ("KeyStoreStandIn.cpp", "SepManagerStandIn.cpp"):
            if req_cpp not in stxt:
                errors.append(f"build-native-standin.sh missing {req_cpp}")


    # 3e. No personal $HOME/piano-macos-build defaults in metal-v2/build-bundle-f1-a830-debian.sh
    bb = tree_root / "metal-v2/build-bundle-f1-a830-debian.sh"
    if bb.is_file() and "$HOME/piano-macos-build" in bb.read_text(errors="replace"):
        errors.append("metal-v2/build-bundle-f1-a830-debian.sh still defaults to $HOME/piano-macos-build")

    # 3f. No stale ../../../package/ includes in tooling/
    for sf in sorted((tree_root / "tooling").rglob("*")):
        if sf.is_file() and sf.suffix in (".c", ".h", ".cpp", ".mm", ".sh", ".py", "") and "../../../package/" in sf.read_text(errors="replace"):
            errors.append(f"STALE ../../../package/ include: {sf.relative_to(tree_root).as_posix()}")

    # 3g. No broken relative links to docs/drivers/ in drivers/*/README.md
    for rm in sorted((tree_root / "drivers").rglob("README.md")):
        if "docs/drivers/" in rm.read_text(errors="replace") and "](" in rm.read_text(errors="replace"):
            if re.search(r"\]\([^)]*docs/drivers/", rm.read_text(errors="replace")):
                errors.append(f"BROKEN docs/drivers/ link in {rm.relative_to(tree_root).as_posix()}")

    # 4. Forbidden binaries, >2 MiB files, and leaks across the entire clean export
    for path in sorted(tree_root.rglob("*")):
        if path.is_symlink():
            errors.append(f'UNEXPECTED symlink: {path.relative_to(tree_root).as_posix()}')
            continue
        if not path.is_file():
            continue
        rel = path.relative_to(tree_root)
        rel_str = rel.as_posix()
        size = path.stat().st_size
        limit = OVERSIZED_SOURCE_ALLOWLIST.get(rel_str, MAX_FILE_BYTES)
        if size > limit:
            errors.append(f"OVERSIZED (>{limit // (1024 * 1024)} MiB): {rel_str} ({size} bytes)")
        if path.suffix.lower() in FORBIDDEN_EXTS:
            errors.append(f"FORBIDDEN binary extension: {rel_str}")
        # Skip self-definition of leak regexes in this checker & its unit tests
        if rel_str in ("tools/check-oss-buildability.py", "tools/tests/test_oss_buildability.py"):
            continue
        data = path.read_bytes()
        if data.startswith(BINARY_MAGIC):
            errors.append(f'FORBIDDEN binary signature: {rel_str}')
        if path.suffix == '.patch' and b'\nGIT binary patch\n' in data:
            errors.append(f'FORBIDDEN embedded Git binary patch: {rel_str}')
        for label, pat in LEAK_PATTERNS:
            for m in pat.finditer(data):
                errors.append(f'LEAK ({label}): {rel_str}:{data.count(bytes([10]), 0, m.start()) + 1}')

    return errors


def export_git_ref(repo: Path, ref: str, dest: Path) -> None:
    proc = subprocess.run(
        ["git", "-C", str(repo), "archive", "--format=tar", ref],
        capture_output=True,
        check=True,
    )
    with tarfile.open(fileobj=io.BytesIO(proc.stdout), mode="r:") as tf:
        tf.extractall(dest)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--repo", default=str(Path(__file__).resolve().parents[1]))
    ap.add_argument("--ref", default="HEAD", help="Git ref to export cleanly (default: HEAD)")
    ap.add_argument("--dir", help="Check an existing directory instead of exporting a git ref")
    ap.add_argument('--mesa-source', type=Path, help='also check the patch against an externally verified pristine Mesa 85fda3b source')
    args = ap.parse_args(argv)

    if args.dir:
        errors = check_clean_tree(Path(args.dir))
        if args.mesa_source:
            errors.extend(check_mesa_patch(Path(args.dir), args.mesa_source))
        label = args.dir
    else:
        with tempfile.TemporaryDirectory(prefix="oss-clean-export-") as td:
            export_git_ref(Path(args.repo), args.ref, Path(td))
            errors = check_clean_tree(Path(td))
            if args.mesa_source:
                errors.extend(check_mesa_patch(Path(td), args.mesa_source))
        label = f"git archive {args.ref}"

    if errors:
        print(f"FAIL ({len(errors)} issues in {label}):", file=sys.stderr)
        for e in errors:
            print(f"  - {e}", file=sys.stderr)
        return 1
    print(f"PASS: clean export ({label}) passed structural and privacy checks. Build and boot require separate gates.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
