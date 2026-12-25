#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pure-Python on-device userland patcher + 4K Mach-O signer + camera sysext baker.

Patches Apple stock binaries extracted from OS.dmg on the tablet with ZERO C compiler:
  1. bluetoothd   -> arm64e slice + native_macos27 patches + 4K sign (--preserve-from)
  2. MenuBarAgent -> dual-slice fat re-pin + per-slice 4K sign (--preserve-from)
  3. sysextd      -> arm64e slice + patch_sysextd_macos27 CSR guard patch + 4K sign
                     + bake-sysext.py prepare_linux_runtime (/Library/SystemExtensions/db.plist
                     & PianoCameraExtension.systemextension)
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
import shutil
import struct
import sys
import tempfile
from pathlib import Path
from typing import Callable

REPO_ROOT = Path(__file__).resolve().parents[2]
BUILD_TAG = "26C5035r"

OS_REL_BLUETOOTHD = "usr/sbin/bluetoothd"
OS_REL_MENUBAR_AGENT = "System/Library/CoreServices/MenuBarAgent.app/Contents/MacOS/MenuBarAgent"
OS_REL_SYSEXTD = "System/Library/Frameworks/SystemExtensions.framework/Versions/A/Helpers/sysextd"

CAMERA_EXT_REL = (
    "PianoCamera.app/Contents/Library/SystemExtensions/"
    "com.unixnu.PianoCamera.Extension.systemextension"
)


def _load_mod(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load module {name} at {path}")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while chunk := fh.read(1 << 20):
            h.update(chunk)
    return h.hexdigest()


def extract_arm64e_slice(src: Path, dst: Path) -> None:
    """Pure-Python arm64e thin slicer (mirrors lipo -thin arm64e without Darwin tools)."""
    data = src.read_bytes()
    magic = data[:4]
    dst.parent.mkdir(parents=True, exist_ok=True)
    if magic == b"\xcf\xfa\xed\xfe":
        dst.write_bytes(data)
        return
    if magic in (b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf"):
        fat64 = magic == b"\xca\xfe\xba\xbf"
        (count,) = struct.unpack_from(">I", data, 4)
        width = 32 if fat64 else 20
        for idx in range(count):
            at = 8 + idx * width
            if at + width > len(data):
                raise ValueError(f"{src}: truncated fat header")
            cputype, cpusubtype = struct.unpack_from(">II", data, at)
            if cputype != 0x0100000C or (cpusubtype & 0xFF) != 2:
                continue
            offset, size = (
                struct.unpack_from(">QQ", data, at + 8)
                if fat64
                else struct.unpack_from(">II", data, at + 8)
            )
            if offset + size > len(data):
                raise ValueError(f"{src}: arm64e slice out of bounds")
            dst.write_bytes(data[offset : offset + size])
            return
        raise ValueError(f"{src}: no arm64e slice found in fat Mach-O")
    raise ValueError(f"{src}: not a valid thin or fat Mach-O")


def _sign4k_mod(repo: Path = REPO_ROOT):
    return _load_mod("piano_sign_macho_4k", repo / "tooling/k27/sign_macho_4k.py")


def _trust_helpers_mod(repo: Path = REPO_ROOT):
    return _load_mod("piano_trust_helpers", repo / "tooling/k27/trust_helpers.py")


def _bake_sysext_mod(repo: Path = REPO_ROOT):
    return _load_mod("piano_bake_sysext", repo / "tooling/camera/extension/bake-sysext.py")


def patch_bluetoothd(
    stock_bluetoothd: Path,
    bt_release_dir: Path,
    out_runtime_dir: Path,
    *,
    repo: Path = REPO_ROOT,
    patcher_fn: Callable[[Path, Path], dict] | None = None,
) -> dict:
    """Patch stock bluetoothd in pure Python, 4K-sign with --preserve-from, and stage BT runtime."""
    sign4k = _sign4k_mod(repo)
    out_runtime_dir = out_runtime_dir.resolve()
    for sub in ("bin", "lib", "helpers", "scripts", "launchd"):
        (out_runtime_dir / sub).mkdir(parents=True, exist_ok=True)

    # Copy precompiled OSS C/ObjC helpers from Release bundle
    if bt_release_dir.is_dir():
        for sub in ("lib", "bin", "helpers", "scripts", "launchd"):
            src_sub = bt_release_dir / sub
            if src_sub.is_dir():
                for item in sorted(src_sub.rglob("*")):
                    if item.is_file() and not item.is_symlink():
                        rel = item.relative_to(src_sub)
                        dst = out_runtime_dir / sub / rel
                        dst.parent.mkdir(parents=True, exist_ok=True)
                        shutil.copy2(item, dst)
                        dst.chmod(0o755 if sub in ("bin", "lib", "helpers", "scripts") else 0o644)

    with tempfile.TemporaryDirectory(prefix="piano-bt-patch-") as td:
        td_p = Path(td)
        thin = td_p / "bluetoothd.arm64e"
        extract_arm64e_slice(stock_bluetoothd, thin)
        orig_thin_bytes = thin.read_bytes()

        patched_raw = td_p / "bluetoothd.patched"
        if patcher_fn is not None:
            patch_meta = patcher_fn(thin, patched_raw)
        else:
            patcher_dir = repo / "tooling/native/piano-bluetooth/patcher"
            if str(patcher_dir) not in sys.path:
                sys.path.insert(0, str(patcher_dir))
            native = _load_mod("native_macos27", patcher_dir / "native_macos27.py")
            img = native.NativeImage(thin).vendor_routing().volatile_root_keys().h4_shutdown().capability_adapter()
            patched_raw.write_bytes(img.data)
            patch_meta = img.report()

        signed_bytes, cdhash = sign4k.sign_macho_4k(
            patched_raw.read_bytes(),
            preserve_from=orig_thin_bytes,
        )
        ver_meta = sign4k.verify_macho_4k(signed_bytes)
        if ver_meta["cdhash"] != cdhash:
            raise RuntimeError("bluetoothd 4K CDHash mismatch after signing")

    daemon_out = out_runtime_dir / "bin/bluetoothd"
    daemon_out.write_bytes(signed_bytes)
    daemon_out.chmod(0o755)

    # Refresh runtime marker & runtime.sha256
    file_hashes = {}
    cdhashes = [cdhash]
    for rel_p in ("bin/bluetoothd", "bin/BlueTool", "lib/QcaBTType0.dylib"):
        p = out_runtime_dir / rel_p
        if p.is_file():
            file_hashes[rel_p] = sha256_file(p)
            if rel_p != "bin/bluetoothd":
                raw = p.read_bytes()
                if raw[:4] == b"\xcf\xfa\xed\xfe":
                    cdhashes.append(sign4k.verify_macho_4k(raw)["cdhash"])
    for rel_h in ("helpers/piano-bt-runtime-mount", "helpers/piano-bt-probe", "helpers/piano-di-mount"):
        hp = out_runtime_dir / rel_h
        if hp.is_file() and hp.read_bytes()[:4] == b"\xcf\xfa\xed\xfe":
            cdhashes.append(sign4k.verify_macho_4k(hp.read_bytes())["cdhash"])

    marker = out_runtime_dir / "bin/PianoBluetooth.runtime"
    marker.write_text(
        json.dumps(
            {
                "format": 1,
                "build": BUILD_TAG,
                "native_input_sha256": sha256_file(stock_bluetoothd),
                "files": file_hashes,
            },
            sort_keys=True,
        )
        + "\n",
        encoding="utf-8",
    )
    marker.chmod(0o644)

    checked = [k for k in ("bin/bluetoothd", "bin/BlueTool", "lib/QcaBTType0.dylib") if (out_runtime_dir / k).is_file()]
    checked.append("bin/PianoBluetooth.runtime")
    (out_runtime_dir / "runtime.sha256").write_text(
        "".join(f"{sha256_file(out_runtime_dir / rel_n)}  {rel_n}\n" for rel_n in checked),
        encoding="utf-8",
    )
    return {
        "component": "bluetoothd",
        "output": str(daemon_out),
        "cdhash": cdhash,
        "cdhashes": sorted(set(cdhashes)),
        "sha256": sha256_bytes(signed_bytes),
        "identifier": ver_meta["identifier"],
        "patch": patch_meta,
    }


def patch_menubar_agent(
    stock_menubar_agent: Path,
    bt_release_dir: Path,
    out_runtime_dir: Path,
    *,
    repo: Path = REPO_ROOT,
    pins_path: Path | None = None,
    package_size: int | None = None,
    package_sha256: str | None = None,
) -> dict:
    """Patch fat MenuBarAgent (both arm64e slices), 4K-sign each slice, and stage DI runtime."""
    sign4k = _sign4k_mod(repo)
    di_dir = repo / "tooling/native/dynamic-island"
    di = _load_mod("piano_dynamic_island", di_dir / "dynamic_island.py")
    pins = pins_path or (di_dir / "pins-26c5035r.json")

    out_runtime_dir = out_runtime_dir.resolve()
    for sub in ("MacOS", "helpers", "launchd"):
        (out_runtime_dir / sub).mkdir(parents=True, exist_ok=True)

    # Copy precompiled piano-di-mount & launchd plist
    di_mount_src = bt_release_dir / "helpers/piano-di-mount"
    di_mount_dst = out_runtime_dir / "helpers/piano-di-mount"
    extra_cdhashes: list[str] = []
    if di_mount_src.is_file():
        shutil.copy2(di_mount_src, di_mount_dst)
        di_mount_dst.chmod(0o755)
        if di_mount_dst.read_bytes()[:4] == b"\xcf\xfa\xed\xfe":
            extra_cdhashes.append(sign4k.verify_macho_4k(di_mount_dst.read_bytes())["cdhash"])

    plist_src = bt_release_dir / "launchd/com.unixnu.piano-dynamic-island.plist"
    if not plist_src.is_file():
        plist_src = repo / "tooling/native/piano-bluetooth/com.unixnu.piano-dynamic-island.plist"
    if plist_src.is_file():
        plist_dst = out_runtime_dir / "launchd/com.unixnu.piano-dynamic-island.plist"
        shutil.copy2(plist_src, plist_dst)
        plist_dst.chmod(0o644)

    def _py_signer(thin_path: Path, orig_thin_path: Path) -> str:
        signed_b, cd = sign4k.sign_macho_4k(
            thin_path.read_bytes(),
            preserve_from=orig_thin_path.read_bytes(),
        )
        sign4k.verify_macho_4k(signed_b)
        thin_path.write_bytes(signed_b)
        return cd

    with tempfile.TemporaryDirectory(prefix="piano-di-patch-") as td:
        kwargs = {
            "binary": stock_menubar_agent,
            "pins_path": str(pins),
            "output_dir": Path(td),
            "signer": _py_signer,
        }
        if package_size is not None or package_sha256 is not None:
            kwargs["package_size"] = package_size
            kwargs["package_sha256"] = package_sha256
        patched_fat, slice_cdhashes = di.stage_and_sign(**kwargs)

    agent_out = out_runtime_dir / "MacOS/MenuBarAgent"
    agent_out.write_bytes(patched_fat)
    agent_out.chmod(0o755)

    # mount-di.c reads exactly 64 hex chars, no trailing newline, mode 0400
    agent_sha = sha256_bytes(patched_fat)
    hash_file = out_runtime_dir / "MenuBarAgent.sha256"
    hash_file.write_text(agent_sha, encoding="utf-8")
    hash_file.chmod(0o400)

    slice_cd_list = [slice_cdhashes[s] for s in sorted(slice_cdhashes)]
    return {
        "component": "MenuBarAgent",
        "output": str(agent_out),
        "sha256": agent_sha,
        "slice_cdhashes": {di.SLICE_NAMES.get(k, str(k)): v for k, v in slice_cdhashes.items()},
        "cdhashes": sorted(set(slice_cd_list + extra_cdhashes)),
    }


def patch_sysextd_and_bake(
    stock_sysextd: Path,
    camera_release_dir: Path,
    out_runtime_dir: Path,
    *,
    repo: Path = REPO_ROOT,
    data_mount: Path | None = None,
    team_id: str = "",
    patcher_fn: Callable[[Path, Path], dict] | None = None,
) -> dict:
    """Patch stock sysextd in pure Python, 4K-sign, and bake /Library/SystemExtensions/db.plist via bake-sysext.py."""
    sign4k = _sign4k_mod(repo)
    th = _trust_helpers_mod(repo)
    bake = _bake_sysext_mod(repo)

    out_runtime_dir = out_runtime_dir.resolve()
    out_runtime_dir.mkdir(parents=True, exist_ok=True)

    # Copy precompiled OSS camera bundles + tools from Release bundle
    for sub in ("PianoCamera.app", "PianoCameraCapture.app", "libexec", "bin", "plists"):
        src_sub = camera_release_dir / sub
        if src_sub.is_dir():
            dst_sub = out_runtime_dir / sub
            if dst_sub.exists():
                shutil.rmtree(dst_sub)
            shutil.copytree(src_sub, dst_sub)

    helpers_dir = out_runtime_dir / "camera-sysextd/Helpers"
    helpers_dir.mkdir(parents=True, exist_ok=True)
    sysextd_out = helpers_dir / "sysextd"

    with tempfile.TemporaryDirectory(prefix="piano-sysextd-patch-") as td:
        td_p = Path(td)
        thin = td_p / "sysextd.arm64e"
        extract_arm64e_slice(stock_sysextd, thin)
        orig_thin_bytes = thin.read_bytes()

        patched_raw = td_p / "sysextd.patched"
        if patcher_fn is not None:
            patch_meta = patcher_fn(thin, patched_raw)
        else:
            patch_mod = _load_mod(
                "patch_sysextd_macos27",
                repo / "tooling/camera/extension/patch_sysextd_macos27.py",
            )
            patch_meta = patch_mod.patch_sysextd(thin, patched_raw)

        signed_bytes, sysextd_cdhash = sign4k.sign_macho_4k(
            patched_raw.read_bytes(),
            preserve_from=orig_thin_bytes,
        )
        ver_meta = sign4k.verify_macho_4k(signed_bytes)
        if ver_meta["cdhash"] != sysextd_cdhash:
            raise RuntimeError("sysextd 4K CDHash mismatch after signing")

    sysextd_out.write_bytes(signed_bytes)
    sysextd_out.chmod(0o755)

    manifest_file = out_runtime_dir / "camera-sysextd/sysextd.sha256"
    manifest_file.write_text(f"{sha256_bytes(signed_bytes)}  Helpers/sysextd\n", encoding="utf-8")
    manifest_file.chmod(0o400)

    # Assemble report.json in the exact schema bake-sysext.py::prepare_linux_runtime expects
    files_report: dict[str, dict] = {}
    trust_cdhashes: list[str] = [sysextd_cdhash]

    for app_dir_name in ("PianoCamera.app", "PianoCameraCapture.app"):
        app_path = out_runtime_dir / app_dir_name
        if not app_path.is_dir():
            continue
        for fpath in sorted(app_path.rglob("*")):
            if not fpath.is_file() or fpath.is_symlink():
                continue
            rel = fpath.relative_to(out_runtime_dir).as_posix()
            raw = fpath.read_bytes()
            cd = th.cdhash_bytes(raw, rel) if raw[:4] == b"\xcf\xfa\xed\xfe" else None
            cd_hex = cd.hex() if cd else None
            files_report[rel] = {"sha256": sha256_bytes(raw), "cdhash": cd_hex}
            if cd_hex:
                # PianoCamera.app + extension + PianoCameraCapture.app (CS_RUNTIME ad-hoc needs trustcache)
                trust_cdhashes.append(cd_hex)

    for rel_key in (
        "camera-sysextd/Helpers/sysextd",
        "camera-sysextd/sysextd.sha256",
        "libexec/piano-camera-sysextd-mount",
        "libexec/piano-camera-sysextd-start",
        "plists/com.unixnu.piano-camera-sysextd.plist",
    ):
        fpath = out_runtime_dir / rel_key
        if fpath.is_file():
            raw = fpath.read_bytes()
            cd = th.cdhash_bytes(raw, rel_key) if raw[:4] == b"\xcf\xfa\xed\xfe" else None
            cd_hex = cd.hex() if cd else None
            files_report[rel_key] = {"sha256": sha256_bytes(raw), "cdhash": cd_hex}
            if cd_hex:
                trust_cdhashes.append(cd_hex)

    report = {
        "format": 1,
        "build": BUILD_TAG,
        "sysextd_input_sha256": sha256_file(stock_sysextd),
        "files": files_report,
    }
    (out_runtime_dir / "report.json").write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8")

    prepared = bake.prepare_linux_runtime(out_runtime_dir, report, team_id=team_id)
    seed_record = None
    if data_mount is not None:
        seed_record = bake.seed(data_mount, prepared)

    return {
        "component": "sysextd",
        "output": str(sysextd_out),
        "cdhash": sysextd_cdhash,
        "cdhashes": sorted(set(trust_cdhashes)),
        "sha256": sha256_bytes(signed_bytes),
        "identifier": ver_meta["identifier"],
        "patch": patch_meta,
        "prepared_bake": prepared,
        "seed_record": seed_record,
    }


def patch_all_userland(
    *,
    os_root: Path,
    release_dir: Path,
    out_dir: Path,
    data_mount: Path | None = None,
    repo: Path = REPO_ROOT,
    bt_patcher_fn: Callable[[Path, Path], dict] | None = None,
    di_pins_path: Path | None = None,
    di_package_size: int | None = None,
    di_package_sha256: str | None = None,
    sysextd_patcher_fn: Callable[[Path, Path], dict] | None = None,
) -> dict:
    """Patch bluetoothd, MenuBarAgent, and sysextd from OS.dmg root and bake camera sysext."""
    os_root = Path(os_root)
    release_dir = Path(release_dir)
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    stock_bt = os_root / OS_REL_BLUETOOTHD
    stock_di = os_root / OS_REL_MENUBAR_AGENT
    stock_sx = os_root / OS_REL_SYSEXTD
    for p in (stock_bt, stock_di, stock_sx):
        if not p.is_file():
            raise FileNotFoundError(f"missing stock macOS binary in OS root: {p}")

    bt_res = patch_bluetoothd(
        stock_bt,
        release_dir / "userland/bt",
        out_dir / "bt-runtime",
        repo=repo,
        patcher_fn=bt_patcher_fn,
    )
    di_res = patch_menubar_agent(
        stock_di,
        release_dir / "userland/bt",
        out_dir / "di-runtime",
        repo=repo,
        pins_path=di_pins_path,
        package_size=di_package_size,
        package_sha256=di_package_sha256,
    )
    cam_res = patch_sysextd_and_bake(
        stock_sx,
        release_dir / "userland/camera",
        out_dir / "camera-runtime",
        repo=repo,
        data_mount=data_mount,
        patcher_fn=sysextd_patcher_fn,
    )

    all_cdhashes = sorted(
        set(bt_res["cdhashes"]) | set(di_res["cdhashes"]) | set(cam_res["cdhashes"])
    )
    return {
        "bluetoothd": bt_res,
        "menubar_agent": di_res,
        "sysextd": {k: v for k, v in cam_res.items() if k != "prepared_bake"},
        "prepared_bake": cam_res["prepared_bake"],
        "cdhashes": all_cdhashes,
    }


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--os-root", type=Path, required=True, help="read-only mounted Apple OS.dmg root")
    ap.add_argument("--release-dir", type=Path, required=True, help="unpacked pure-OSS release bundle")
    ap.add_argument("--out-dir", type=Path, required=True, help="output runtime staging directory")
    ap.add_argument("--data-mount", type=Path, default=None, help="optional mounted Data volume for bake-sysext seed()")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args(argv)

    if args.dry_run:
        plan = {
            "dry_run": True,
            "os_root": str(args.os_root),
            "release_dir": str(args.release_dir),
            "out_dir": str(args.out_dir),
            "targets": [OS_REL_BLUETOOTHD, OS_REL_MENUBAR_AGENT, OS_REL_SYSEXTD],
        }
        print(json.dumps(plan, indent=2))
        return 0

    res = patch_all_userland(
        os_root=args.os_root,
        release_dir=args.release_dir,
        out_dir=args.out_dir,
        data_mount=args.data_mount,
    )
    summary = {k: v for k, v in res.items() if k != "prepared_bake"}
    print(json.dumps(summary, indent=2))
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (ValueError, RuntimeError, OSError) as exc:
        print(f"patch_userland: error: {exc}", file=sys.stderr)
        raise SystemExit(1) from None
