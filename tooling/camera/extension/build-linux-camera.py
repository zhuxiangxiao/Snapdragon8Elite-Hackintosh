#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build and sign the PianoCamera bundles on Linux (zero-cert 4K ad-hoc default, optional --p12 rcodesign or --sysextd overlay)."""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile

SOURCE = Path(__file__).resolve().parent
REPO = SOURCE.parents[2]
TEAM = "VAELT5D9YC"
HOST = "com.unixnu.PianoCamera"
EXT = HOST + ".Extension"
CAPTURE = HOST + "Capture"
GROUP = TEAM + "." + HOST
SERVICE = GROUP + ".Extension.service"

INSTALL = "com.apple.developer.system-extension.install"
GROUPS = "com.apple.security.application-groups"
SANDBOX = "com.apple.security.app-sandbox"
IOKIT = "com.apple.security.temporary-exception.iokit-user-client-class"
TRANSPORT = "com.unixnu.piano-camera.client"
CAMERA = "com.apple.security.device.camera"

ENTITLEMENTS = {
    HOST: {INSTALL: True, GROUPS: [GROUP]},
    EXT: {SANDBOX: True, GROUPS: [GROUP], IOKIT: ["PianoCameraUserClient"], TRANSPORT: True},
    CAPTURE: {CAMERA: True},
}

TOOLCHAIN = Path("/opt/unixnu-linux")
DARWIN_CC_WRAPPER = REPO / "metal-v2/bin" / "darwin-a830-cc"


def _default_bin_dir():
    """Repo-local cross tools first, the installed toolchain second - never a personal build directory."""
    for cand in (REPO / "metal-v2/bin", TOOLCHAIN / "bin"):
        if cand.is_dir():
            return cand
    return REPO / "metal-v2/bin"


def _default_sdk():
    """$MACOS_SDK first, then the usual /opt/unixnu-linux SDK locations (the build-runtime.py probe order)."""
    env = os.environ.get("MACOS_SDK")
    if env and Path(env).is_dir():
        return Path(env)
    for cand in (TOOLCHAIN / "sdks/MacOSX.sdk", TOOLCHAIN / "sdks/MacOSX26.1.sdk"):
        if cand.is_dir():
            return cand
    return TOOLCHAIN / "sdks/MacOSX.sdk"


def _default_cc():
    """$DARWIN_CC or metal-v2's darwin-a830-cc: the wrapper carries -target/-isysroot/-B/-fuse-ld=lld itself
    through its MACOS_SDK/LLVM_BIN env contract - repeating them there breaks the ObjC __objc_const relocations."""
    env = os.environ.get("DARWIN_CC")
    return Path(env) if env else DARWIN_CC_WRAPPER


DEFAULT_BIN_DIR = _default_bin_dir()
DEFAULT_SDK = _default_sdk()
DEFAULT_SIGN4K = REPO / "tooling/k27/sign_macho_4k.py"


def _load_sign4k(path: Path):
    spec = importlib.util.spec_from_file_location("sign_macho_4k", path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"Cannot load sign_macho_4k module at {path}")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"Cannot load {name} module at {path}")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _load_slicer():
    """build-runtime.py's pure-Python arm64e slicer (the lipo replacement the Linux path needs)."""
    return _load_module("piano_bt_build_runtime", REPO / "tooling/native/piano-bluetooth/build-runtime.py").extract_arm64e_slice


def _load_patcher():
    return _load_module("patch_sysextd_macos27", SOURCE / "patch_sysextd_macos27.py")


def _load_trust_helpers():
    return _load_module("trust_helpers", REPO / "tooling/k27/trust_helpers.py")


def _file_record(path: Path, th) -> dict:
    cd = th.cdhash(path)
    return {"sha256": hashlib.sha256(path.read_bytes()).hexdigest(),
            "cdhash": cd.hex() if cd else None}


def package_sysextd(package: Path, sysextd_src: Path, sign4k_path: Path) -> str:
    """Thin-slice the stock 27.3 sysextd to arm64e, patch its CSR guards, re-sign 4K preserving Apple's
    identity and entitlement slots, and write the manifest mount-sysextd.c verifies. Returns the input SHA-256."""
    sysextd_src = Path(sysextd_src)
    if not sysextd_src.is_file():
        raise SystemExit(f"--sysextd: no {sysextd_src}")
    input_sha = hashlib.sha256(sysextd_src.read_bytes()).hexdigest()
    helpers = package / "camera-sysextd" / "Helpers"
    helpers.mkdir(parents=True, exist_ok=True)
    patched = helpers / "sysextd"
    slicer = _load_slicer()
    patcher = _load_patcher()
    with tempfile.TemporaryDirectory() as tmp:
        thin = Path(tmp) / "sysextd.thin"
        slicer(sysextd_src, thin)
        patcher.patch_sysextd(thin, patched)
        cdhash = subprocess.run(
            [sys.executable, str(sign4k_path), str(patched), "--preserve-from", str(thin), "--cdhash"],
            capture_output=True, text=True, check=True).stdout.strip()
        subprocess.run([sys.executable, str(sign4k_path), str(patched), "--verify"], check=True)
    if len(cdhash) != 40:
        raise SystemExit(f"sysextd re-sign produced an unexpected CDHash: {cdhash!r}")
    patched.chmod(0o755)
    manifest = package / "camera-sysextd" / "sysextd.sha256"
    manifest.write_text(f"{hashlib.sha256(patched.read_bytes()).hexdigest()}  Helpers/sysextd\n")
    manifest.chmod(0o400)
    return input_sha


def write_camera_report(package: Path, sysextd_input_sha256: str) -> None:
    """report.json for stage.py's add_camera_linux_runtime: every staged file's sha256 + CDHash (None off-Mach-O)."""
    th = _load_trust_helpers()
    files = {}
    for bundle in ("PianoCamera.app", "PianoCameraCapture.app"):
        for path in sorted((package / bundle).rglob("*")):
            if not path.is_file() or path.is_symlink():
                continue
            files[path.relative_to(package).as_posix()] = _file_record(path, th)
    for key in ("camera-sysextd/Helpers/sysextd", "camera-sysextd/sysextd.sha256",
                "libexec/piano-camera-sysextd-mount", "libexec/piano-camera-sysextd-start",
                "plists/com.unixnu.piano-camera-sysextd.plist"):
        path = package / key
        if not path.is_file():
            raise SystemExit(f"camera report needs {key} (built by the tools step)")
        files[key] = _file_record(path, th)
    report = {"format": 1, "build": "26C5035r", "source_commit": source_commit(),
              "sysextd_input_sha256": sysextd_input_sha256, "files": files}
    (package / "report.json").write_text(json.dumps(report, indent=2, sort_keys=True) + "\n")


def ensure_external_output(path: Path) -> Path:
    resolved = path.expanduser().resolve()
    for parent in (resolved, *resolved.parents):
        if (parent / ".git").exists():
            raise SystemExit(f"Camera build output must be outside every Git checkout: {resolved}")
    return resolved


def entries(package: Path):
    app = package / "PianoCamera.app"
    extension = app / "Contents/Library/SystemExtensions" / (EXT + ".systemextension")
    capture = package / "PianoCameraCapture.app"
    return (
        (EXT, extension, EXT, "PianoCameraExtension.m"),
        (HOST, app, "PianoCamera", "PianoCameraApp.m"),
        (CAPTURE, capture, "PianoCameraCapture", "PianoCameraCapture.m"),
    )


def setup_bundle(bundle: Path, identifier: str, executable: str, version: str, build: str) -> None:
    contents = bundle / "Contents"
    (contents / "MacOS").mkdir(parents=True, exist_ok=True)
    info = {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleExecutable": executable,
        "CFBundleIdentifier": identifier,
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleName": executable,
        "CFBundlePackageType": "SYSX" if identifier == EXT else "APPL",
        "CFBundleShortVersionString": version,
        "CFBundleVersion": build,
        "LSMinimumSystemVersion": "14.0",
    }
    if identifier == EXT:
        info.update(
            CFBundleDisplayName="Piano Camera Extension",
            CMIOExtension={"CMIOExtensionMachServiceName": SERVICE},
            NSSystemExtensionUsageDescription="Publishes the front and rear cameras of the Xiaomi Pad 8 Pro.",
        )
    else:
        info["LSUIElement"] = True
        info["CFBundleDisplayName"] = "Piano Camera" if identifier == HOST else "Piano Camera Capture"
        if identifier == HOST:
            info["NSSystemExtensionUsageDescription"] = "Installs the Piano camera system extension."
        else:
            info["NSCameraUsageDescription"] = "Captures and saves test frames from the Piano cameras."
    (contents / "Info.plist").write_bytes(plistlib.dumps(info))


def build_code_resources(contents: Path, executable: str) -> bytes:
    """Build standard macOS CodeResources v2 plist matching BundleDiskRep::defaultResourceRules()."""
    rules = {
        "^Resources/": True,
        "^Resources/.*\\.lproj/": {"optional": True, "weight": 1000.0},
        "^Resources/.*\\.lproj/locversion.plist$": {"omit": True, "weight": 1100.0},
        "^Resources/Base\\.lproj/": {"weight": 1010.0},
        "^version.plist$": True,
    }
    rules2 = {
        ".*\\.dSYM($|/)": {"weight": 11.0},
        "^(.*/)?\\.DS_Store$": {"omit": True, "weight": 2000.0},
        "^(Frameworks|SharedFrameworks|PlugIns|Plug-ins|XPCServices|Helpers|MacOS|Library/(Automator|Spotlight|LoginItems))/": {
            "nested": True,
            "weight": 10.0,
        },
        "^.*": True,
        "^Info\\.plist$": {"omit": True, "weight": 20.0},
        "^PkgInfo$": {"omit": True, "weight": 20.0},
        "^Resources/": {"weight": 20.0},
        "^Resources/.*\\.lproj/": {"optional": True, "weight": 1000.0},
        "^Resources/.*\\.lproj/locversion.plist$": {"omit": True, "weight": 1100.0},
        "^Resources/Base\\.lproj/": {"weight": 1010.0},
        "^[^/]+$": {"nested": True, "weight": 10.0},
        "^embedded\\.provisionprofile$": {"weight": 20.0},
        "^version\\.plist$": {"weight": 20.0},
    }
    files2 = {}
    exec_rel = f"MacOS/{executable}"
    for fpath in sorted(contents.rglob("*"), key=lambda x: x.relative_to(contents).as_posix()):
        if not fpath.is_file() or fpath.is_symlink():
            continue
        rel = fpath.relative_to(contents).as_posix()
        if rel.startswith("_CodeSignature/") or rel in ("Info.plist", "PkgInfo", exec_rel):
            continue
        data = fpath.read_bytes()
        files2[rel] = {
            "hash": hashlib.sha1(data).digest(),
            "hash2": hashlib.sha256(data).digest(),
        }
    return plistlib.dumps({"files": {}, "files2": files2, "rules": rules, "rules2": rules2})


def has_der(data: bytes) -> bool:
    return has_entitlement_slots(data, require_xml=True, require_der=True)


def has_entitlement_slots(data: bytes, *, require_xml: bool = True, require_der: bool = True) -> bool:
    _, cpu, subtype, _, cmds, _, _, _ = struct.unpack_from("<8I", data)
    if cpu != 0x100000C or (subtype & 0xFF) not in (0, 2):
        return False
    offset = 32
    for _ in range(cmds):
        kind, length = struct.unpack_from("<2I", data, offset)
        if kind == 0x1D:
            start, size = struct.unpack_from("<2I", data, offset + 8)
            magic, total, count = struct.unpack_from(">3I", data, start)
            if magic != 0xFADE0CC0 or total > size:
                return False
            saw_xml = False
            saw_der = False
            for index in range(count):
                slot, child = struct.unpack_from(">2I", data, start + 12 + index * 8)
                if slot == 5:
                    bmagic, blength = struct.unpack_from(">2I", data, start + child)
                    if bmagic == 0xFADE7171 and 8 < blength <= total - child:
                        saw_xml = True
                elif slot == 7:
                    bmagic, blength = struct.unpack_from(">2I", data, start + child)
                    if bmagic == 0xFADE7172 and 8 < blength <= total - child:
                        saw_der = True
            return (not require_xml or saw_xml) and (not require_der or saw_der)
        offset += length
    return False


def _compile_cmd(cc: Path, sdk: Path, bin_dir: Path, out_path: Path, src_path: Path, *, objc: bool):
    """One target's compile line + env. darwin-a830-cc (the default entry) carries -target/-isysroot/-B/
    -fuse-ld=lld itself through its MACOS_SDK/LLVM_BIN env contract - repeating them there breaks the ObjC
    __objc_const relocations; an explicitly requested bare clang keeps the legacy flags."""
    base = ["-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter"]
    if objc:
        base.append("-fobjc-arc")
    tail = ["-Wl,-headerpad_max_install_names", *base, "-o", str(out_path), str(src_path)]
    if cc.name == "darwin-a830-cc":
        env = {**os.environ, "MACOS_SDK": str(sdk),
               "LLVM_BIN": os.environ.get("LLVM_BIN", "/opt/unixnu-linux/llvm/bin")}
        return [str(cc), *tail], env
    return [str(cc), "-target", "arm64e-apple-macos14.0", "-isysroot", str(sdk), f"-B{bin_dir}",
            "-fuse-ld=lld", *tail], None


def compile_targets(package: Path, version: str, build: str, *, cc: Path, sdk: Path, bin_dir: Path) -> None:
    frameworks = {
        HOST: ("Foundation", "SystemExtensions"),
        EXT: ("Foundation", "CoreMediaIO", "CoreMedia", "CoreVideo", "IOSurface", "IOKit", "CoreGraphics"),
        CAPTURE: ("AppKit", "AVFoundation", "CoreMedia", "CoreVideo", "CoreImage", "CoreGraphics"),
    }
    for identifier, bundle, executable, src_name in entries(package):
        setup_bundle(bundle, identifier, executable, version, build)
        out_bin = bundle / "Contents/MacOS" / executable
        cmd, env = _compile_cmd(cc, sdk, bin_dir, out_bin, SOURCE / src_name, objc=True)
        for fw in frameworks[identifier]:
            cmd.extend(("-framework", fw))
        subprocess.run(cmd, check=True, env=env)
        out_bin.chmod(0o755)


def sign_zero_cert(package: Path, sign4k_path: Path) -> None:
    sm = _load_sign4k(sign4k_path)
    recorded_cdhashes: dict[str, str] = {}
    with tempfile.TemporaryDirectory() as tmp:
        tmp_p = Path(tmp)
        for identifier, bundle, executable, _ in entries(package):
            contents = bundle / "Contents"
            info_path = contents / "Info.plist"
            cs_dir = contents / "_CodeSignature"
            cs_dir.mkdir(parents=True, exist_ok=True)
            res_path = cs_dir / "CodeResources"
            res_bytes = build_code_resources(contents, executable)
            res_path.write_bytes(res_bytes)
            res_path.chmod(0o644)

            ent_path = tmp_p / f"{identifier}.entitlements.plist"
            ent_path.write_bytes(plistlib.dumps(ENTITLEMENTS[identifier]))
            bin_path = contents / "MacOS" / executable

            cmd = [
                sys.executable,
                str(sign4k_path),
                str(bin_path),
                "--identifier", identifier,
                "--info-plist", str(info_path),
                "--code-resources", str(res_path),
                "--entitlements", str(ent_path),
                "--cdhash",
            ]
            if identifier == CAPTURE:
                cmd.extend(("--options", "runtime"))
            out = subprocess.run(cmd, capture_output=True, text=True, check=True)
            cdhash = out.stdout.strip()
            bin_path.chmod(0o755)
            meta = sm.verify_macho_4k(bin_path.read_bytes(), info_plist=info_path.read_bytes(), code_res=res_bytes)
            if meta["cdhash"] != cdhash:
                raise SystemExit(f"{identifier}: CDHash mismatch after signing")
            recorded_cdhashes[identifier] = cdhash


def sign_with_rcodesign(package: Path, p12_path: Path, p12_password: str | None) -> None:
    rcodesign = shutil.which("rcodesign")
    if not rcodesign:
        raise SystemExit("--p12 / PIANO_CAMERA_SIGN_P12 requested, but `rcodesign` was not found in PATH")
    with tempfile.TemporaryDirectory() as tmp:
        tmp_p = Path(tmp)
        for identifier, bundle, executable, _ in entries(package):
            ent_path = tmp_p / f"{identifier}.entitlements.plist"
            ent_path.write_bytes(plistlib.dumps(ENTITLEMENTS[identifier]))
            cmd = [
                rcodesign,
                "sign",
                "--p12-file", str(p12_path),
                "--code-signature-flags", "runtime" if identifier == CAPTURE else "none",
                "--entitlements-xml-path", str(ent_path),
                str(bundle),
            ]
            env = dict(os.environ)
            if p12_password is not None:
                pw_file = tmp_p / "p12.pw"
                pw_file.write_text(p12_password)
                pw_file.chmod(0o600)
                cmd.extend(("--p12-password-file", str(pw_file)))
            subprocess.run(cmd, env=env, check=True)
            (bundle / "Contents/MacOS" / executable).chmod(0o755)


def verify_package(package: Path, sign4k_path: Path) -> list[dict]:
    sm = _load_sign4k(sign4k_path)
    manifest = []
    for identifier, bundle, executable, _ in entries(package):
        contents = bundle / "Contents"
        info_bytes = (contents / "Info.plist").read_bytes()
        info = plistlib.loads(info_bytes)
        if info.get("CFBundleIdentifier") != identifier or info.get("CFBundleExecutable") != executable:
            raise SystemExit(f"{identifier}: Info.plist bundle metadata mismatch")
        if identifier == EXT:
            if (info.get("CFBundlePackageType") != "SYSX"
                    or "NSCameraUsageDescription" in info
                    or info.get("CMIOExtension", {}).get("CMIOExtensionMachServiceName") != SERVICE):
                raise SystemExit(f"{identifier}: SYSX / CMIOExtension Info.plist contract failed")
        if identifier == CAPTURE and not info.get("NSCameraUsageDescription"):
            raise SystemExit(f"{identifier}: missing NSCameraUsageDescription")

        res_path = contents / "_CodeSignature/CodeResources"
        if not res_path.is_file():
            raise SystemExit(f"{identifier}: missing _CodeSignature/CodeResources")
        res_bytes = res_path.read_bytes()
        bin_path = contents / "MacOS" / executable
        data = bin_path.read_bytes()
        if data[:4] != b"\xcf\xfa\xed\xfe" or not has_der(data):
            raise SystemExit(f"{identifier}: invalid Mach-O header or missing XML (0xFADE7171) / DER (0xFADE7172) entitlements")

        _, _, mach_subtype = struct.unpack_from("<3I", data, 0)
        arch_name = "arm64e" if (mach_subtype & 0xFF) == 2 else "arm64"
        if (meta_sub := subprocess.run(
            [sys.executable, str(sign4k_path), str(bin_path), "--verify",
             "--info-plist", str(contents / "Info.plist"), "--code-resources", str(res_path)],
            capture_output=True, text=True
        )).returncode != 0:
            raise SystemExit(f"{identifier}: sign_macho_4k.py --verify failed: {meta_sub.stderr or meta_sub.stdout}")
        meta = sm.verify_macho_4k(data, info_plist=info_bytes, code_res=res_bytes)
        if meta["identifier"] != identifier:
            raise SystemExit(f"{identifier}: CodeDirectory identifier mismatch ({meta['identifier']})")
        if meta["entitlements"] != ENTITLEMENTS[identifier]:
            raise SystemExit(f"{identifier}: entitlements mismatch")
        if identifier == CAPTURE and not (meta["flags"] & sm.CS_RUNTIME):
            raise SystemExit(f"{identifier}: missing CS_RUNTIME flag")

        manifest.append({
            "identifier": identifier,
            "team": None if (meta["flags"] & sm.CS_ADHOC) else TEAM,
            "signing_mode": "adhoc-4k" if (meta["flags"] & sm.CS_ADHOC) else "p12",
            "arch": arch_name,
            "cdhash": meta["cdhash"],
            "flags": hex(meta["flags"]),
            "sha256": hashlib.sha256(data).hexdigest(),
            "path": bin_path.relative_to(package).as_posix(),
        })
    return manifest




TOOL_SPECS = (
    ("bin/piano-camera-default", "camera-default.m", "com.unixnu.piano-camera-default", ("Foundation", "AVFoundation"), None, False),
    ("bin/piano-coreimage-compat", "coreimage-compat.m", "com.unixnu.piano-coreimage-compat", ("Foundation",), None, False),
    ("libexec/piano-camera-sysextd-mount", "mount-sysextd.c", "com.unixnu.piano-camera-sysextd-mount", (), {"com.apple.private.bindfs-allow": True}, False),
    ("bin/piano-camera-runtime", "runtime-cdhash.c", "com.unixnu.piano-camera-runtime", (), None, False),
)

PLIST_FILES = (
    "com.unixnu.piano-camera-default.plist",
    "com.unixnu.piano-camera-sysextd.plist",
    "com.unixnu.piano-coreimage-compat.plist",
    "com.unixnu.piano-coreimage-restore.plist",
)


def build_and_sign_tools(package: Path, *, cc: Path, sdk: Path, bin_dir: Path, sign4k_path: Path) -> list[dict]:
    sm = _load_sign4k(sign4k_path)
    tools_manifest = []
    with tempfile.TemporaryDirectory() as tmp:
        tmp_p = Path(tmp)
        for rel_out, src_name, ident, frameworks, ents, is_objc in TOOL_SPECS:
            out_path = package / rel_out
            out_path.parent.mkdir(parents=True, exist_ok=True)
            src_path = SOURCE / src_name
            cmd, env = _compile_cmd(cc, sdk, bin_dir, out_path, src_path, objc=src_name.endswith(".m"))
            for fw in frameworks:
                cmd.extend(("-framework", fw))
            subprocess.run(cmd, check=True, env=env)
            out_path.chmod(0o755)
            sign_cmd = [sys.executable, str(sign4k_path), str(out_path), "--identifier", ident, "--cdhash"]
            if ents is not None:
                ent_path = tmp_p / f"{ident}.entitlements.plist"
                ent_path.write_bytes(plistlib.dumps(ents))
                sign_cmd.extend(("--entitlements", str(ent_path)))
            cdhash = subprocess.run(sign_cmd, capture_output=True, text=True, check=True).stdout.strip()
            subprocess.run([sys.executable, str(sign4k_path), str(out_path), "--verify"], check=True)
            data = out_path.read_bytes()
            if ents is not None and not has_der(data):
                raise SystemExit(f"{ident}: missing XML (0xFADE7171) / DER (0xFADE7172) entitlements")
            meta = sm.verify_macho_4k(data)
            tools_manifest.append({
                "identifier": ident,
                "arch": "arm64e",
                "cdhash": cdhash,
                "flags": hex(meta["flags"]),
                "sha256": hashlib.sha256(data).hexdigest(),
                "path": rel_out,
                "entitlements": ents,
            })
    shutil.copy2(SOURCE / "start-sysextd.sh", package / "libexec/piano-camera-sysextd-start")
    (package / "libexec/piano-camera-sysextd-start").chmod(0o755)
    plist_dir = package / "plists"
    plist_dir.mkdir(parents=True, exist_ok=True)
    for pf in PLIST_FILES:
        dst = plist_dir / pf
        shutil.copy2(SOURCE / pf, dst)
        if shutil.which("plutil"):
            subprocess.run(["plutil", "-lint", str(dst)], check=True)
    for plist_path in sorted(package.rglob("*.plist")):
        if shutil.which("plutil"):
            subprocess.run(["plutil", "-lint", str(plist_path)], check=True)
    return tools_manifest


def source_commit() -> str:
    return subprocess.check_output(["git", "-C", str(REPO), "rev-parse", "HEAD"], text=True).strip()


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("package", type=Path, help="Output package directory (must be outside Git)")
    ap.add_argument("--verify", action="store_true", help="Verify an already-built camera package")
    ap.add_argument("--with-tools", action="store_true", help="Also cross-compile and 4K-sign standalone camera tools and lint plists")
    ap.add_argument("--build", default="2")
    ap.add_argument("--version", default="1.1")
    ap.add_argument("--clang", type=Path, default=None,
                    help="compiler override (default: $DARWIN_CC or metal-v2/bin/darwin-a830-cc; a bare clang keeps the legacy flags)")
    ap.add_argument("--sdk", type=Path, default=DEFAULT_SDK)
    ap.add_argument("--bin-dir", type=Path, default=DEFAULT_BIN_DIR)
    ap.add_argument("--sign4k", type=Path, default=DEFAULT_SIGN4K)
    ap.add_argument("--sysextd", type=Path, default=None, help="Stock 27.3 sysextd (extracted from systemos.img): thin-slice arm64e, patch the CSR guards, re-sign 4K preserving Apple slots, and write the camera-sysextd overlay + report.json (needs --with-tools)")
    ap.add_argument("--p12", type=Path, default=None, help="Optional PKCS#12 identity for rcodesign (overrides PIANO_CAMERA_SIGN_P12)")
    ap.add_argument("--p12-password", default=None, help="Optional PKCS#12 password (defaults to PIANO_CAMERA_SIGN_P12_PASSWORD)")
    args = ap.parse_args(argv)
    cc = args.clang or _default_cc()

    package = ensure_external_output(args.package)
    if args.verify:
        manifest = {"source_commit": source_commit(), "executables": verify_package(package, args.sign4k)}
        recorded = json.loads((package / "cdhashes.json").read_text())
        if manifest != recorded:
            raise SystemExit("Camera package executables differ from cdhashes.json")
        if args.with_tools:
            sm = _load_sign4k(args.sign4k)
            tools_rec = json.loads((package / "tools-cdhashes.json").read_text())
            for item in tools_rec["tools"]:
                tpath = package / item["path"]
                tdata = tpath.read_bytes()
                subprocess.run([sys.executable, str(args.sign4k), str(tpath), "--verify"], check=True)
                if item.get("entitlements") is not None and not has_der(tdata):
                    raise SystemExit(f"{item['identifier']}: missing XML/DER entitlements")
                tmeta = sm.verify_macho_4k(tdata)
                if tmeta["cdhash"] != item["cdhash"] or hashlib.sha256(tdata).hexdigest() != item["sha256"]:
                    raise SystemExit(f"{item['identifier']}: tool digest mismatch")
            for plist_path in sorted(package.rglob("*.plist")):
                if shutil.which("plutil"):
                    subprocess.run(["plutil", "-lint", str(plist_path)], check=True)
        print(f"Verified {len(manifest['executables'])} camera bundles in {package}")
        return 0

    p12_env = os.environ.get("PIANO_CAMERA_SIGN_P12")
    p12_path = args.p12 or (Path(p12_env) if p12_env else None)
    p12_pw = args.p12_password if args.p12_password is not None else os.environ.get("PIANO_CAMERA_SIGN_P12_PASSWORD")

    if args.sysextd is not None and not args.with_tools:
        raise SystemExit("--sysextd needs --with-tools: the mount helper, start hook and job plist come from the tools step")

    package.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".camera-", dir=package.parent) as tmp:
        working = Path(tmp) / "package"
        compile_targets(working, args.version, args.build, cc=cc, sdk=args.sdk, bin_dir=args.bin_dir)
        if p12_path is not None:
            sign_with_rcodesign(working, p12_path.expanduser().resolve(strict=True), p12_pw)
        else:
            sign_zero_cert(working, args.sign4k)
        manifest = {"source_commit": source_commit(), "executables": verify_package(working, args.sign4k)}
        (working / "cdhashes.json").write_text(json.dumps(manifest, indent=2) + "\n")
        if args.with_tools:
            tools_manifest = build_and_sign_tools(working, cc=cc, sdk=args.sdk, bin_dir=args.bin_dir, sign4k_path=args.sign4k)
            (working / "tools-cdhashes.json").write_text(json.dumps({"source_commit": manifest["source_commit"], "tools": tools_manifest}, indent=2) + "\n")
        if args.sysextd is not None:
            input_sha = package_sysextd(working, args.sysextd, args.sign4k)
            write_camera_report(working, input_sha)
        if package.exists():
            shutil.rmtree(package)
        working.rename(package)
    print(package / "cdhashes.json")
    if args.sysextd is not None:
        print(package / "report.json")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
