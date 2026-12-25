#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Two-stage on-device disk staging & pure-Python macOS 27.3 assembly (Milestone M4).

Runs on the tablet (8 GiB+ RAM, macos >= 40 GiB) with ZERO C compiler and ZERO
multi-GiB tmpfs staging:
  Stage 1: Initial APFS container at front of `macos` + tail `ext4` scratch at end
           of `macos` for downloading/decrypting OS.dmg.aea + SystemOS.dmg.aea
           (decrypt-aea.py -> ipsw) and kernelcache (decompress-kernelcache.py ->
           lzfse), deleting raw .aea files immediately after decryption.
  Stage 2: Populate PianoSystem (S) + Data (D) via apfs-add-volumes.py, extract &
           pure-Python patch bluetoothd/MenuBarAgent/sysextd + bake sysext, stage
           /usr/local/lib/dsp from /run/piano/dsp/, build per-device identity +
           ADT (make-piano-adt.py + boot_args.py) + KC (kc-build273-piano.py) +
           TrustCache (make-trust.py) + ESP (deploy-esp-multiboot.py +
           piano-self-image), remove tail ext4 scratch, run grow-data-store.py +
           apfsck, and pass tools/check-kc-gates.py 6/6 before touching boot_a.
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
import plistlib
import re
import shlex
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import uuid
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable

from . import identity, patch_userland

REPO_ROOT = Path(__file__).resolve().parents[2]
GIB = 1 << 30
MIB = 1 << 20
MIN_MACOS_BYTES = 40 * GIB
MIN_SCRATCH_BYTES = 25 * GIB
DEFAULT_FRONT_APFS_BYTES = 14 * GIB
TMPFS_PREFIXES = ("/run", "/tmp", "/private/tmp", "/dev/shm")


class StageError(RuntimeError):
    """Raised when two-stage disk staging, pure-Python assembly, or KC gates fail."""


def _load_mod(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    if spec is None or spec.loader is None:
        raise StageError(f"cannot load {name} at {path}")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _apfs_tools():
    return _load_mod("apfs_add_volumes", REPO_ROOT / "tooling/apfs-tools/apfs-add-volumes.py")


def _grow_tools():
    return _load_mod("grow_data_store", REPO_ROOT / "tooling/apfs-tools/grow-data-store.py")


def _boot_args_mod():
    return _load_mod("piano_boot_args", REPO_ROOT / "tooling/adt/boot_args.py")


def _profile_args_mod():
    return _load_mod("piano_profile_args", REPO_ROOT / "tooling/adt/profile_args.py")


def _trust_helpers():
    return _load_mod("piano_trust_helpers", REPO_ROOT / "tooling/k27/trust_helpers.py")


SYSTEMOS_RO_FIRMLINK_PATHS = (
    "System/Library/Assets",
    "System/Library/AssetsV2",
    "System/Library/PreinstalledAssets",
    "System/Library/PreinstalledAssetsV2",
    "System/Library/Speech",
    "System/Library/CoreServices/CoreTypes.bundle/Contents/Library",
    "usr/libexec/cups",
    "usr/share/snmp",
)

DROIDVM_DATA_PATHS = (
    "Library/Apple",
    "Library/Application Support/Apple",
    "Library/Documentation",
    "Library/WebServer",
)

SYSTEMOS_EMPTY_DIRS = (
    "Library",
    "Users",
    "Applications",
    "Volumes",
    "cores",
    "opt",
    "pkg",
    "usr/local",
    "System/Library/Caches",
    "System/Volumes/Hardware",
    "System/Volumes/Data",
    "System/Volumes/Preboot/com.apple.security.cryptexd/Cryptexes",
    "sbin",
    "private/var",
    "private/etc",
    "private/tmp",
)

DATA_TOPLEVEL_COPY_PATHS = (
    "Library",
    "Users",
    "Applications",
    "Volumes",
    "cores",
    "opt",
    "usr/local",
    "System/Library/Caches",
    "System/Volumes/Hardware",
    "private/etc",
)

SKIP_SETUP_ITEMS = [
    "Accessibility", "AdditionalPrivacySettings", "Appearance", "AppleID", "AppStore", "Biometric",
    "Diagnostics", "DisplayTone", "EnableLockdownMode", "FileVault", "iCloudDiagnostics", "iCloudStorage",
    "Intelligence", "Location", "OSShowcase", "Privacy", "Restore", "Safety", "ScreenTime", "Siri",
    "SoftwareUpdate", "TermsOfAddress", "TextSize", "TOS", "TouchIDPrompt", "UnlockWithWatch",
    "Wallpaper", "Welcome",
]

DISABLED_SYSTEM_DAEMONS = {
    "com.apple.watchdogd": True,
    "com.apple.mobileactivationd": True,
    "com.apple.security.xprotectd": True,
    "com.apple.PerfPowerServices": True,
    "com.apple.AppSSODaemon": True,
    "com.apple.security.cryptexd": True,
}

DISABLED_501_AGENTS = {
    "com.apple.passd": True,
    "com.apple.routined": True,
}

SETTIME_SCRIPT = """#!/bin/sh
args=$(sysctl -n kern.bootargs 2>/dev/null || true)
tz=
utc=
for w in $args; do
  case "$w" in
    droidvm-tz=*) tz=${w#droidvm-tz=} ;;
    droidvm-utc=*) utc=${w#droidvm-utc=} ;;
  esac
done
if [ -n "$tz" ] && [ -f "/usr/share/zoneinfo/$tz" ]; then
  ln -sf "/usr/share/zoneinfo/$tz" /private/etc/localtime 2>/dev/null || true
fi
now=$(date +%s 2>/dev/null || echo 0)
if [ -n "$utc" ] && [ "$now" -lt 1700000000 ]; then
  ts=$(date -u -r "$utc" +%m%d%H%M%Y.%S 2>/dev/null || true)
  [ -n "$ts" ] && date -u "$ts" >/dev/null 2>&1 || true
fi
"""


def _chown_if_root(path: Path, uid: int = 0, gid: int = 0, *, follow_symlinks: bool = False) -> None:
    if os.geteuid() != 0:
        return
    if follow_symlinks:
        os.chown(path, uid, gid)
    else:
        os.lchown(path, uid, gid)


def _chown_tree_if_root(root: Path, uid: int, gid: int) -> None:
    if os.geteuid() != 0 or not root.exists():
        return
    _chown_if_root(root, uid, gid, follow_symlinks=False)
    for item in root.rglob("*"):
        _chown_if_root(item, uid, gid, follow_symlinks=False)


def _write_root_file(root: Path, rel: str | Path, payload: bytes, mode: int, *, uid: int = 0, gid: int = 0) -> Path:
    target = root / rel
    cur = root
    for part in Path(rel).parent.parts:
        cur = cur / part
        if not cur.exists():
            cur.mkdir(parents=True, exist_ok=True)
            _chown_if_root(cur, 0, 0)
            os.chmod(cur, 0o755)
    target.write_bytes(payload)
    _chown_if_root(target, uid, gid)
    os.chmod(target, mode)
    return target


def _ensure_symlink(link_path: Path, target: str) -> None:
    cur = link_path.parent
    cur.mkdir(parents=True, exist_ok=True)
    if link_path.is_symlink() or link_path.is_file():
        link_path.unlink()
    elif link_path.is_dir():
        shutil.rmtree(link_path)
    os.symlink(target, link_path)
    _chown_if_root(link_path, 0, 0, follow_symlinks=False)


def _copy_tree_preserve(src: Path, dst: Path, *, excludes: tuple[str, ...] = ()) -> None:
    if not src.is_dir():
        return
    dst.mkdir(parents=True, exist_ok=True)
    if os.geteuid() == 0:
        exc_flags = " ".join(f"--exclude={shlex.quote('./' + e)}" for e in excludes)
        cmd = (
            f"tar --numeric-owner {exc_flags} -C {shlex.quote(str(src))} -cpf - . "
            f"| tar --numeric-owner -C {shlex.quote(str(dst))} -xpf -"
        )
        subprocess.run(["sh", "-c", cmd], check=True, capture_output=True, text=True)
        return
    exc_norm = {e.strip("./") for e in excludes}
    for dirpath, dirnames, filenames in os.walk(src, followlinks=False):
        rel_dir = Path(dirpath).relative_to(src)
        rel_str = "" if rel_dir == Path(".") else rel_dir.as_posix()
        kept_dirs = []
        for dname in dirnames:
            sub_rel = f"{rel_str}/{dname}".lstrip("/")
            if sub_rel in exc_norm or any(sub_rel.startswith(ex + "/") for ex in exc_norm):
                continue
            d_src = Path(dirpath) / dname
            d_dst = dst / sub_rel
            if d_src.is_symlink():
                _ensure_symlink(d_dst, os.readlink(d_src))
            else:
                d_dst.mkdir(parents=True, exist_ok=True)
                os.chmod(d_dst, stat.S_IMODE(d_src.stat().st_mode))
                kept_dirs.append(dname)
        dirnames[:] = kept_dirs
        for fname in filenames:
            f_rel = f"{rel_str}/{fname}".lstrip("/")
            if f_rel in exc_norm or any(f_rel.startswith(ex + "/") for ex in exc_norm):
                continue
            f_src = Path(dirpath) / fname
            f_dst = dst / f_rel
            f_dst.parent.mkdir(parents=True, exist_ok=True)
            if f_src.is_symlink():
                _ensure_symlink(f_dst, os.readlink(f_src))
            elif f_src.is_file():
                shutil.copy2(f_src, f_dst)


def _copy_entry_or_tree(src_root: Path, dst_root: Path, rel_path: str) -> None:
    src = src_root / rel_path
    dst = dst_root / rel_path
    if src.is_dir() and not src.is_symlink():
        _copy_tree_preserve(src, dst)
    elif src.is_symlink():
        _ensure_symlink(dst, os.readlink(src))
    elif src.exists():
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dst)
        _chown_if_root(dst, 0, 0)


def _extract_macho_cdhashes(path: Path, th, label: str) -> list[str]:
    if path.is_symlink() or not path.is_file():
        return []
    try:
        data = path.read_bytes()
    except OSError:
        return []
    if len(data) < 4:
        return []
    magic = data[:4]
    if magic == b"\xcf\xfa\xed\xfe":
        cd = th.cdhash_bytes(data, label)
        return [cd.hex()] if cd else []
    if magic in (b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf"):
        fat64 = magic == b"\xca\xfe\xba\xbf"
        if len(data) < 8:
            return []
        (count,) = struct.unpack_from(">I", data, 4)
        width = 32 if fat64 else 20
        hashes: list[str] = []
        for idx in range(count):
            at = 8 + idx * width
            if at + width > len(data):
                break
            cputype, _cpusubtype = struct.unpack_from(">II", data, at)
            if cputype != 0x0100000C:
                continue
            offset, size = (
                struct.unpack_from(">QQ", data, at + 8)
                if fat64
                else struct.unpack_from(">II", data, at + 8)
            )
            if offset + size > len(data):
                continue
            cd = th.cdhash_bytes(data[offset : offset + size], f"{label}[{idx}]")
            if cd:
                hashes.append(cd.hex())
        return hashes
    return []


def _collect_tree_cdhashes(tree_root: Path, th, out_list: list[str]) -> None:
    if not tree_root.is_dir():
        return
    for item in sorted(tree_root.rglob("*")):
        if item.is_file() and not item.is_symlink():
            out_list.extend(_extract_macho_cdhashes(item, th, item.relative_to(tree_root).as_posix()))


def _copy_stage_file(src: Path, dst: Path, mode: int, th, cdhashes: list[str], *, uid: int = 0, gid: int = 0) -> None:
    if src.is_symlink() or not src.is_file():
        return
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.exists() or dst.is_symlink():
        dst.unlink()
    shutil.copy2(src, dst)
    _chown_if_root(dst, uid, gid)
    os.chmod(dst, mode)
    cdhashes.extend(_extract_macho_cdhashes(dst, th, dst.name))


def plan_two_stage_workspace(
    macos_bytes: int,
    *,
    partition_name: str = "macos",
    type_guid: str = "",
) -> dict:
    """Compute non-overlapping Stage 1 (front APFS + tail ext4 scratch) and Stage 2 grow bounds."""
    av = _apfs_tools()
    if av.is_protected_partition(partition_name, type_guid):
        raise StageError(
            f"REFUSED: partition {partition_name!r} is protected (windows #37 and Android/Linux/ESP untouched)"
        )
    if macos_bytes < MIN_MACOS_BYTES:
        raise StageError(
            f"macos partition is {macos_bytes / GIB:.2f} GiB (< 40 GiB minimum for two-stage staging)"
        )

    front_apfs = min(16 * GIB, max(13 * GIB, macos_bytes - 26 * GIB))
    front_apfs = (front_apfs // 4096) * 4096
    tail_scratch = ((macos_bytes - front_apfs) // 4096) * 4096
    if tail_scratch < MIN_SCRATCH_BYTES:
        raise StageError(
            f"tail ext4 scratch {tail_scratch / GIB:.2f} GiB < 25 GiB minimum on {macos_bytes / GIB:.2f} GiB macos"
        )
    return {
        "partition": partition_name,
        "total_bytes": macos_bytes,
        "front_apfs_offset": 0,
        "front_apfs_bytes": front_apfs,
        "tail_scratch_offset": front_apfs,
        "tail_scratch_bytes": tail_scratch,
        "stage2_final_apfs_bytes": macos_bytes,
        "tmpfs_payload_bytes": 0,
    }


def assert_disk_backed_scratch(path: Path, *, allow_test_temp: bool = False) -> None:
    """Verify multi-GiB IPSW/DMG scratch path never lives on tmpfs/ramfs (/run, /tmp, /dev/shm)."""
    if allow_test_temp:
        return
    resolved = str(path.resolve())
    for raw_p in (str(path), resolved):
        for pfx in TMPFS_PREFIXES:
            if raw_p == pfx or raw_p.startswith(pfx + "/"):
                raise StageError(
                    f"OOM GUARD REFUSED: multi-GiB scratch {raw_p} sits under tmpfs prefix {pfx}; "
                    "must live on disk-backed tail ext4 scratch"
                )
    mounts_p = Path("/proc/mounts")
    if mounts_p.is_file():
        best_mp = ""
        best_fs = ""
        for line in mounts_p.read_text(errors="ignore").splitlines():
            cols = line.split()
            if len(cols) >= 3:
                mp, fstype = cols[1], cols[2]
                if (resolved == mp or resolved.startswith(mp.rstrip("/") + "/")) and len(mp) > len(best_mp):
                    best_mp = mp
                    best_fs = fstype
        if best_fs in ("tmpfs", "ramfs"):
            raise StageError(
                f"OOM GUARD REFUSED: {resolved} is mounted on {best_fs} ({best_mp}), not disk-backed ext4"
            )


def detect_ram_gb_from_iomem(iomem_file: Path) -> int:
    """Infer physical RAM SKU (8, 12, 16, or 24 GiB) from Linux /proc/iomem."""
    if not iomem_file.is_file():
        return 8
    total_bytes = 0
    for raw in iomem_file.read_text(errors="ignore").splitlines():
        m = re.match(r"^\s*([0-9a-fA-F]+)-([0-9a-fA-F]+)\s*:\s*System RAM\s*$", raw)
        if m:
            start = int(m.group(1), 16)
            end = int(m.group(2), 16)
            if end >= start:
                total_bytes += end - start + 1
    gib = total_bytes / GIB
    if gib >= 19.0:
        return 24
    if gib >= 13.5:
        return 16
    if gib >= 9.5:
        return 12
    return 8


def _block_size_bytes(path: Path) -> int:
    if not path.exists():
        raise StageError(f"missing macos target: {path}")
    st = path.stat()
    if stat.S_ISREG(st.st_mode):
        return st.st_size
    if stat.S_ISBLK(st.st_mode):
        fd = os.open(str(path), os.O_RDONLY)
        try:
            return os.lseek(fd, 0, os.SEEK_END)
        finally:
            os.close(fd)
    raise StageError(f"unsupported macos target type: {path}")


@dataclass
class StageConfig:
    macos_target: Path
    esp_mount: Path
    release_dir: Path
    run_piano_dir: Path = Path("/run/piano")
    machine_env: Path | None = None
    iomem_file: Path = Path("/proc/iomem")
    ram_gb: int | None = None
    unique_chip_id: str = "47554e5941480001"
    installer_img: Path | None = None
    ipsw_source_dir: Path | None = None
    scratch_mount: Path | None = None
    work_dir: Path | None = None
    keep_prev: bool = False
    self_image: bool = True
    confirm_tablet: bool = False
    dry_run: bool = False
    allow_test_temp: bool = False
    proxy: str | None = None


class StageBackend:
    """Default Linux on-device backend; subclassed or overridden in host unit tests."""

    def __init__(self, repo: Path = REPO_ROOT):
        self.repo = repo

    def _run(self, cmd: list[str], *, env: dict[str, str] | None = None, cwd: Path | None = None) -> subprocess.CompletedProcess:
        return subprocess.run(cmd, check=True, env=env, cwd=cwd, capture_output=True, text=True)

    def create_front_apfs_and_tail_scratch(
        self,
        macos_target: Path,
        ws_plan: dict,
        scratch_mount: Path,
        *,
        confirm_tablet: bool = False,
    ) -> dict:
        if str(macos_target).startswith("/dev/") and not confirm_tablet:
            raise StageError(f"REFUSED: mutating {macos_target} requires confirm_tablet=True")
        front_bytes = ws_plan["front_apfs_bytes"]
        tail_off = ws_plan["tail_scratch_offset"]
        tail_bytes = ws_plan["tail_scratch_bytes"]

        front_loop = self._run(
            ["losetup", "--find", "--show", "--sizelimit", str(front_bytes), str(macos_target)]
        ).stdout.strip()
        tail_loop = self._run(
            ["losetup", "--find", "--show", "--offset", str(tail_off), "--sizelimit", str(tail_bytes), str(macos_target)]
        ).stdout.strip()
        sys_uuid = str(os.urandom(16))
        try:
            import uuid
            sys_uuid = str(uuid.uuid4()).upper()
            self._run(["mkapfs", "-L", "PianoSystem", "-u", sys_uuid, front_loop])
            self._run(["mkfs.ext4", "-F", "-q", "-L", "piano-scratch", tail_loop])
            scratch_mount.mkdir(parents=True, exist_ok=True)
            self._run(["mount", "-t", "ext4", tail_loop, str(scratch_mount)])
        except Exception:
            self._run(["losetup", "-d", front_loop]) if front_loop else None
            self._run(["losetup", "-d", tail_loop]) if tail_loop else None
            raise
        return {
            "front_loop": front_loop,
            "tail_loop": tail_loop,
            "scratch_mount": str(scratch_mount),
            "system_uuid": sys_uuid,
        }

    def fetch_and_decrypt_ipsw(self, scratch_root: Path, cfg: StageConfig) -> dict[str, Path]:
        ipsw_dir = scratch_root / "ipsw"
        m_dir = ipsw_dir / "26C5035r"
        kc_dir = ipsw_dir / "kc"
        m_dir.mkdir(parents=True, exist_ok=True)
        kc_dir.mkdir(parents=True, exist_ok=True)

        if cfg.ipsw_source_dir is not None:
            for item in cfg.ipsw_source_dir.iterdir():
                if item.is_file():
                    shutil.copy2(item, m_dir / item.name)
        else:
            env = {**os.environ}
            if cfg.proxy:
                env["HTTP_PROXY"] = cfg.proxy
                env["HTTPS_PROXY"] = cfg.proxy
            self._run(
                [sys.executable, "-I", str(self.repo / "tooling/repro/fetch-ipsw.py"), "--inputs", str(ipsw_dir), "--remove-aea"],
                env=env,
            )

        # Sequential AEA decrypt -> plain DMG + immediate raw .aea deletion (keeps peak <= ~24.2 GiB on 26 GiB scratch)
        for aea_name in ("141-22233-021.dmg.aea", "141-22145-021.dmg.aea"):
            aea_p = m_dir / aea_name
            plain_p = m_dir / aea_name.removesuffix(".aea")
            if aea_p.is_file() and not plain_p.is_file():
                self._run([sys.executable, "-I", str(self.repo / "tooling/k273/decrypt-aea.py"), str(aea_p), "--remove"])
            elif aea_p.is_file() and plain_p.is_file():
                aea_p.unlink()

        kc_im4p = m_dir / "kernelcache.release.mac17j"
        kc_bin = kc_dir / "kc273-mac17j.bin"
        if not kc_bin.is_file():
            self._run([sys.executable, "-I", str(self.repo / "tooling/k273/decompress-kernelcache.py"), str(kc_im4p), str(kc_bin)])

        return {
            "os_dmg": m_dir / "141-22233-021.dmg",
            "sys_dmg": m_dir / "141-22145-021.dmg",
            "app_dmg": m_dir / "141-22106-021.dmg",
            "kc_base": kc_bin,
            "static_tc": m_dir / "141-22233-021.dmg.aea.trustcache",
            "system_tc": m_dir / "141-22145-021.dmg.aea.trustcache",
            "app_tc": m_dir / "141-22106-021.dmg.trustcache",
        }

    def mount_ro(self, dmg_path: Path, mount_dir: Path) -> str:
        mount_dir.mkdir(parents=True, exist_ok=True)
        loop = self._run(["losetup", "--find", "--show", "--read-only", "--partscan", str(dmg_path)]).stdout.strip()
        dev = loop
        for cand in sorted(Path("/dev").glob(f"{Path(loop).name}p*")):
            with cand.open("rb") as fh:
                fh.seek(32)
                if fh.read(4) == b"NXSB":
                    dev = str(cand)
                    break
        self._run(["mount", "-t", "apfs", "-o", "ro", dev, str(mount_dir)])
        return loop

    def umount_and_detach(self, mount_dir: Path, loop_dev: str | None) -> None:
        subprocess.run(["umount", str(mount_dir)], check=False)
        if loop_dev:
            subprocess.run(["losetup", "-d", loop_dev], check=False)

    def mount_apfs_vg_rw(self, front_loop: str, sys_mnt: Path, data_mnt: Path) -> None:
        sys_mnt.mkdir(parents=True, exist_ok=True)
        data_mnt.mkdir(parents=True, exist_ok=True)
        self._run(["mount", "-t", "apfs", "-o", "readwrite,vol=0", front_loop, str(sys_mnt)])
        self._run(["mount", "-t", "apfs", "-o", "readwrite,vol=1", front_loop, str(data_mnt)])

    def configure_volume_group(self, target_dev: Path, *, confirm_tablet: bool = False) -> dict:
        av = _apfs_tools()
        return av.configure_volume_group(
            target_dev,
            system_name="PianoSystem",
            data_name="Data",
            init_data_apsb=True,
            confirm_tablet=confirm_tablet,
        )

    def grow_data_store(self, macos_target: Path, target_bytes: int, *, confirm_tablet: bool = False) -> dict:
        gt = _grow_tools()
        return gt.grow_container(
            macos_target,
            target_bytes=target_bytes,
            confirm_tablet=confirm_tablet,
        )

    def verify_apfs_container(self, target_dev: Path) -> dict:
        av = _apfs_tools()
        apfsck = av.find_apfsck(None)
        proc = subprocess.run([str(apfsck), str(target_dev)], capture_output=True, text=True)
        if proc.returncode != 0:
            raise StageError(
                f"apfsck failed (exit {proc.returncode}) on {target_dev}:\n{proc.stdout}\n{proc.stderr}"
            )
        return {"apfsck": "PASS", "binary": str(apfsck)}

    def remove_tail_scratch(self, scratch_mount: Path, tail_loop: str, macos_target: Path, tail_offset: int) -> None:
        self.umount_and_detach(scratch_mount, tail_loop)
        # Zero ext4 superblock at tail_offset + 1024 so stale ext4 signature never survives
        fd = os.open(str(macos_target), os.O_RDWR)
        try:
            os.lseek(fd, tail_offset + 1024, os.SEEK_SET)
            os.write(fd, b"\x00" * 1024)
            os.fsync(fd)
        finally:
            os.close(fd)

    def populate_volumes(
        self,
        *,
        os_mnt: Path,
        sys_dmg_mnt: Path,
        app_dmg_mnt: Path,
        sys_out_mnt: Path,
        data_out_mnt: Path,
        release_dir: Path,
        dsp_src_dir: Path,
        patched_res: dict,
    ) -> list[str]:
        """Populate PianoSystem (S) + Data (D) matching make-systemos-linux.sh & make-k273-data-seed-linux.sh."""
        th = _trust_helpers()
        cdhashes: list[str] = list(patched_res.get("cdhashes") or [])
        rel_meta_path = release_dir / "release.json"
        if rel_meta_path.is_file():
            rel_meta = json.loads(rel_meta_path.read_text(encoding="utf-8"))
            if rel_meta.get("metal_cdhash"):
                cdhashes.append(rel_meta["metal_cdhash"])
            for rec in (rel_meta.get("userland") or {}).values():
                if isinstance(rec, dict) and rec.get("cdhash"):
                    cdhashes.append(rec["cdhash"])

        tmpl = os_mnt / "System/Library/Templates/Data"

        # ------------------------------------------------------------------
        # 1. Populate PianoSystem (S) — make-systemos-linux.sh parity
        # ------------------------------------------------------------------
        sys_out_mnt.mkdir(parents=True, exist_ok=True)
        _chown_if_root(sys_out_mnt, 0, 0)
        os.chmod(sys_out_mnt, 0o755)

        if sys_dmg_mnt.is_dir():
            _copy_tree_preserve(sys_dmg_mnt, sys_out_mnt)
        if app_dmg_mnt.is_dir():
            _copy_tree_preserve(app_dmg_mnt, sys_out_mnt / "System/Volumes/Preboot/Cryptexes/App")
        _ensure_symlink(sys_out_mnt / "System/Volumes/Preboot/Cryptexes/OS", "/")

        if tmpl.is_dir():
            for rel_p in SYSTEMOS_RO_FIRMLINK_PATHS:
                _copy_entry_or_tree(tmpl, sys_out_mnt, rel_p)
            for rel_p in DROIDVM_DATA_PATHS:
                _copy_entry_or_tree(tmpl, sys_out_mnt / "System/Library/DroidVMData", rel_p)

        for rel_d in SYSTEMOS_EMPTY_DIRS:
            d_p = sys_out_mnt / rel_d
            d_p.mkdir(parents=True, exist_ok=True)
            _chown_if_root(d_p, 0, 0)
            os.chmod(d_p, 0o755)

        mount_orig = os_mnt / "sbin/mount"
        if mount_orig.is_file():
            mount_real = sys_out_mnt / "sbin/mount.real"
            shutil.copy2(mount_orig, mount_real)
            _chown_if_root(mount_real, 0, 0)
            os.chmod(mount_real, 0o755)

        for shim_dir in (
            release_dir / "systemos-shims/sbin",
            self.repo / "k27/overlay/systemos-shims/sbin",
        ):
            if shim_dir.is_dir():
                for shim_f in sorted(shim_dir.iterdir()):
                    if shim_f.is_file() and not shim_f.is_symlink():
                        dst_shim = sys_out_mnt / "sbin" / shim_f.name
                        shutil.copy2(shim_f, dst_shim)
                        _chown_if_root(dst_shim, 0, 0)
                        os.chmod(dst_shim, 0o755)
                        cdhashes.extend(_extract_macho_cdhashes(dst_shim, th, f"sbin/{shim_f.name}"))
                break

        _ensure_symlink(sys_out_mnt / "var", "private/var")
        _ensure_symlink(sys_out_mnt / "etc", "private/etc")
        _ensure_symlink(sys_out_mnt / "tmp", "private/tmp")

        # ------------------------------------------------------------------
        # 2. Populate Data (D) — make-k273-data-seed-linux.sh & stage.py parity
        # ------------------------------------------------------------------
        data_out_mnt.mkdir(parents=True, exist_ok=True)
        _chown_if_root(data_out_mnt, 0, 0)
        os.chmod(data_out_mnt, 0o755)

        if tmpl.is_dir() and (tmpl / "private/var").is_dir():
            _copy_tree_preserve(tmpl / "private/var", data_out_mnt / "private/var")
        for sub_var in (
            "private/var/tmp",
            "private/var/log",
            "private/var/run",
            "private/var/vm",
            "private/var/folders",
            "private/var/db/dslocal/nodes/Default/users",
            "private/var/db/dslocal/nodes/Default/groups",
            "private/var/db/com.apple.xpc.launchd",
            "private/tmp",
        ):
            vp = data_out_mnt / sub_var
            vp.mkdir(parents=True, exist_ok=True)
            _chown_if_root(vp, 0, 0)
        os.chmod(data_out_mnt / "private/var/tmp", 0o1777)
        os.chmod(data_out_mnt / "private/tmp", 0o1777)

        for rel_top in DATA_TOPLEVEL_COPY_PATHS:
            dst_top = data_out_mnt / rel_top
            dst_top.mkdir(parents=True, exist_ok=True)
            _chown_if_root(dst_top, 0, 0)
            if tmpl.is_dir():
                src_top = tmpl / rel_top
                if src_top.is_dir():
                    exc = ("Apple", "Application Support/Apple", "Documentation", "WebServer") if rel_top == "Library" else ()
                    _copy_tree_preserve(src_top, dst_top, excludes=exc)
                elif src_top.exists():
                    _copy_entry_or_tree(tmpl, data_out_mnt, rel_top)

        for rel_ro in DROIDVM_DATA_PATHS:
            link_p = data_out_mnt / rel_ro
            if link_p.exists() and not link_p.is_symlink():
                raise StageError(f"READONLY DroidVMData path {link_p} exists as non-symlink directory")
            _ensure_symlink(link_p, f"/System/Library/DroidVMData/{rel_ro}")

        _ensure_symlink(data_out_mnt / "System/Cryptexes", "/System/Cryptexes")
        if (data_out_mnt / "Volumes").is_dir():
            os.chmod(data_out_mnt / "Volumes", 0o1777)

        # settime.sh + org.droidvm.run.0.plist + .AppleSetupDone + SetupAssistant
        _write_root_file(data_out_mnt, "private/var/settime.sh", SETTIME_SCRIPT.encode("utf-8"), 0o755)
        _write_root_file(
            data_out_mnt,
            "Library/LaunchDaemons/org.droidvm.run.0.plist",
            plistlib.dumps(
                {
                    "Label": "org.droidvm.run.0",
                    "RunAtLoad": True,
                    "ProgramArguments": ["/bin/sh", "-c", "sh /private/var/settime.sh"],
                },
                fmt=plistlib.FMT_XML,
            ),
            0o644,
        )
        _write_root_file(data_out_mnt, "private/var/db/.AppleSetupDone", b"", 0o444)
        _write_root_file(
            data_out_mnt,
            "Library/Managed Preferences/com.apple.SetupAssistant.managed.plist",
            plistlib.dumps({"SkipSetupItems": SKIP_SETUP_ITEMS}, fmt=plistlib.FMT_XML),
            0o644,
        )

        # Local admin user 'piano' (uid 501, gid 20) + groups admin/staff
        dslocal = data_out_mnt / "private/var/db/dslocal/nodes/Default"
        user_name = "piano"
        salt = os.urandom(32)
        iterations = 50000
        entropy = hashlib.pbkdf2_hmac("sha512", b"piano123456", salt, iterations, 128)
        shadow = plistlib.dumps(
            {"SALTED-SHA512-PBKDF2": {"entropy": entropy, "iterations": iterations, "salt": salt}},
            fmt=plistlib.FMT_BINARY,
        )
        user_guid = str(uuid.uuid4()).upper()
        _write_root_file(
            data_out_mnt,
            f"private/var/db/dslocal/nodes/Default/users/{user_name}.plist",
            plistlib.dumps(
                {
                    "name": [user_name],
                    "realname": [user_name],
                    "uid": ["501"],
                    "gid": ["20"],
                    "home": [f"/Users/{user_name}"],
                    "shell": ["/bin/zsh"],
                    "generateduid": [user_guid],
                    "passwd": ["********"],
                    "authentication_authority": [
                        ";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>",
                        ";DisabledTags;SecureToken",
                    ],
                    "ShadowHashData": [shadow],
                    "_writers_passwd": [user_name],
                    "_writers_realname": [user_name],
                    "_writers_hint": [user_name],
                },
                fmt=plistlib.FMT_BINARY,
            ),
            0o600,
        )
        for grp in ("admin", "staff"):
            gp = dslocal / "groups" / f"{grp}.plist"
            if gp.is_file():
                rec = plistlib.loads(gp.read_bytes())
                rec["users"] = [u for u in rec.get("users", []) if u != user_name] + [user_name]
                rec["groupmembers"] = [g for g in rec.get("groupmembers", []) if g != user_guid] + [user_guid]
                _write_root_file(
                    data_out_mnt,
                    f"private/var/db/dslocal/nodes/Default/groups/{grp}.plist",
                    plistlib.dumps(rec, fmt=plistlib.FMT_BINARY),
                    0o600,
                )

        # Target user home directory with .skipbuddy + keyboardtype + disabled launchd daemons
        user_tmpl = tmpl / "Library/User Template"
        if not (user_tmpl / "Non_localized").is_dir():
            user_tmpl = os_mnt / "System/Library/User Template"
        home_dir = data_out_mnt / "Users" / user_name
        home_dir.mkdir(parents=True, exist_ok=True)
        for part in ("Non_localized", "English.lproj"):
            if (user_tmpl / part).is_dir():
                _copy_tree_preserve(user_tmpl / part, home_dir)
        (home_dir / ".skipbuddy").write_bytes(b"")
        _chown_tree_if_root(home_dir, 501, 20)
        os.chmod(home_dir, 0o750)
        for priv in ("Desktop", "Documents", "Downloads", "Library", "Movies", "Music", "Pictures"):
            if (home_dir / priv).is_dir():
                os.chmod(home_dir / priv, 0o700)

        _write_root_file(
            data_out_mnt,
            "Library/Preferences/com.apple.keyboardtype.plist",
            plistlib.dumps({"keyboardtype": {"20555-6900-0": 40, "20565-6900-0": 40, "4178-6900-0": 40}}, fmt=plistlib.FMT_XML),
            0o644,
        )
        _write_root_file(
            data_out_mnt,
            "private/var/db/com.apple.xpc.launchd/disabled.plist",
            plistlib.dumps(DISABLED_SYSTEM_DAEMONS, fmt=plistlib.FMT_XML),
            0o644,
        )
        _write_root_file(
            data_out_mnt,
            "private/var/db/com.apple.xpc.launchd/disabled.501.plist",
            plistlib.dumps(DISABLED_501_AGENTS, fmt=plistlib.FMT_XML),
            0o644,
        )

        # Repo userland launchd scripts (login-front, policy-agent, persist, slim-session, lw-quiet, keyboard-type, airportd-kick, sync-runtime)
        for src_rel, dst_rel, mode in (
            ("tooling/userland/piano-login-front/piano-login-front.sh", "usr/local/libexec/piano-login-front", 0o755),
            ("tooling/userland/piano-login-front/com.unixnu.piano-login-front.plist", "Library/LaunchAgents/com.unixnu.piano-login-front.plist", 0o644),
            ("tooling/native/piano-policy-agent/piano-policy-agent.sh", "usr/local/libexec/piano-policy-agent", 0o755),
            ("tooling/native/piano-policy-agent/com.unixnu.piano-policy-agent.plist", "Library/LaunchDaemons/com.unixnu.piano-policy-agent.plist", 0o644),
            ("tooling/native/piano-persist/piano-persist.sh", "usr/local/libexec/piano-persist", 0o755),
            ("tooling/native/piano-persist/org.piano.persist.plist", "Library/LaunchDaemons/org.piano.persist.plist", 0o644),
            ("tooling/native/piano-policy-agent/com.unixnu.piano-slim-session.plist", "Library/LaunchAgents/com.unixnu.piano-slim-session.plist", 0o644),
            ("tooling/native/piano-lw-quiet/piano-lw-quiet.sh", "usr/local/libexec/piano-lw-quiet", 0o755),
            ("tooling/native/piano-lw-quiet/com.unixnu.piano-lw-quiet.plist", "Library/LaunchDaemons/com.unixnu.piano-lw-quiet.plist", 0o644),
            ("tooling/userland/piano-keyboard-type.sh", "usr/local/libexec/piano-keyboard-type", 0o755),
            ("tooling/userland/com.unixnu.piano-keyboard-type.plist", "Library/LaunchDaemons/com.unixnu.piano-keyboard-type.plist", 0o644),
            ("tooling/userland/piano-airportd-kick/piano-airportd-kick.sh", "usr/local/libexec/piano-airportd-kick", 0o755),
            ("tooling/userland/piano-airportd-kick/com.unixnu.piano-airportd-kick.plist", "Library/LaunchDaemons/com.unixnu.piano-airportd-kick.plist", 0o644),
            ("tooling/userland/sync-runtime.sh", "usr/local/bin/piano-sync-runtime", 0o755),
        ):
            cand = (release_dir / src_rel) if (release_dir / src_rel).is_file() else (self.repo / src_rel)
            if cand.is_file():
                _write_root_file(data_out_mnt, dst_rel, cand.read_bytes(), mode)

        # NPU/DSP runtime libraries from /run/piano/dsp/
        dsp_dst = data_out_mnt / "usr/local/lib/dsp"
        dsp_dst.mkdir(parents=True, exist_ok=True)
        _chown_if_root(dsp_dst, 0, 0)
        if dsp_src_dir.is_dir():
            for item in sorted(dsp_src_dir.iterdir()):
                if item.is_file() and not item.is_symlink():
                    shutil.copy2(item, dsp_dst / item.name)
                    _chown_if_root(dsp_dst / item.name, 0, 0)
                    os.chmod(dsp_dst / item.name, 0o644)

        # Precompiled NativeAdrenoMetalV2.bundle -> /Library/GPUBundles/
        metal_src = release_dir / "userland/metal/NativeAdrenoMetalV2.bundle"
        if metal_src.is_dir():
            metal_dst = data_out_mnt / "Library/GPUBundles/NativeAdrenoMetalV2.bundle"
            if metal_dst.exists():
                shutil.rmtree(metal_dst)
            _copy_tree_preserve(metal_src, metal_dst)
            _chown_tree_if_root(metal_dst, 0, 0)
            _collect_tree_cdhashes(metal_dst, th, cdhashes)

        # Precompiled PianoStatus.app -> /Applications/PianoStatus.app
        status_src = release_dir / "userland/status/PianoStatus.app"
        if status_src.is_dir():
            status_dst = data_out_mnt / "Applications/PianoStatus.app"
            if status_dst.exists():
                shutil.rmtree(status_dst)
            _copy_tree_preserve(status_src, status_dst)
            _chown_tree_if_root(status_dst, 0, 0)
            _collect_tree_cdhashes(status_dst, th, cdhashes)
        status_plist = release_dir / "userland/status/com.unixnu.piano-status.plist"
        if status_plist.is_file():
            _copy_stage_file(status_plist, data_out_mnt / "Library/LaunchAgents/com.unixnu.piano-status.plist", 0o644, th, cdhashes)

        # Patched camera sysext tree (/Library/SystemExtensions/db.plist + staged .systemextension)
        bake_mod = patch_userland._bake_sysext_mod(self.repo)
        if "prepared_bake" in patched_res:
            sysext_dir = data_out_mnt / "Library/SystemExtensions"
            if sysext_dir.exists():
                shutil.rmtree(sysext_dir)
            bake_mod.seed(data_out_mnt, patched_res["prepared_bake"])

        # Patched Bluetooth Path 1 runtime + Release userland/bt helpers
        bt_rel_dir = release_dir / "userland/bt"
        bt_out = patched_res.get("bluetoothd", {}).get("output")
        bt_runtime_dir = Path(bt_out).parents[1] if bt_out else bt_rel_dir
        for src_base in (bt_rel_dir, bt_runtime_dir):
            if not src_base.is_dir():
                continue
            for src_rel, dst_rel, mode in (
                ("bin/bluetoothd", "private/var/piano/bluetooth-path1/bin/bluetoothd", 0o755),
                ("bin/BlueTool", "private/var/piano/bluetooth-path1/bin/BlueTool", 0o755),
                ("bin/PianoBluetooth.runtime", "private/var/piano/bluetooth-path1/bin/PianoBluetooth.runtime", 0o644),
                ("lib/QcaBTType0.dylib", "private/var/piano/bluetooth-path1/lib/QcaBTType0.dylib", 0o755),
                ("runtime.sha256", "private/var/piano/bluetooth-path1/runtime.sha256", 0o400),
                ("helpers/piano-bt-runtime-mount", "usr/local/libexec/piano-bt-runtime-mount", 0o755),
                ("helpers/piano-bt-probe", "usr/local/libexec/piano-bt-probe", 0o755),
                ("helpers/piano-di-mount", "usr/local/libexec/piano-di-mount", 0o755),
                ("scripts/piano-bluetooth-start", "usr/local/libexec/piano-bluetooth-start", 0o755),
                ("launchd/com.unixnu.piano-bluetooth-path1.plist", "Library/LaunchDaemons/com.unixnu.piano-bluetooth-path1.plist", 0o644),
                ("launchd/com.unixnu.piano-dynamic-island.plist", "Library/LaunchDaemons/com.unixnu.piano-dynamic-island.plist", 0o644),
            ):
                sp = src_base / src_rel
                if sp.is_file():
                    _copy_stage_file(sp, data_out_mnt / dst_rel, mode, th, cdhashes)

        # Patched Dynamic Island runtime (MenuBarAgent + MenuBarAgent.sha256 + helper + plist)
        di_out = patched_res.get("menubar_agent", {}).get("output")
        if di_out:
            di_runtime_dir = Path(di_out).parents[1]
            for src_rel, dst_rel, mode in (
                ("MacOS/MenuBarAgent", "private/var/piano/dynamic-island/MacOS/MenuBarAgent", 0o755),
                ("MenuBarAgent.sha256", "private/var/piano/dynamic-island/MenuBarAgent.sha256", 0o400),
                ("helpers/piano-di-mount", "usr/local/libexec/piano-di-mount", 0o755),
                ("launchd/com.unixnu.piano-dynamic-island.plist", "Library/LaunchDaemons/com.unixnu.piano-dynamic-island.plist", 0o644),
            ):
                sp = di_runtime_dir / src_rel
                if sp.is_file():
                    _copy_stage_file(sp, data_out_mnt / dst_rel, mode, th, cdhashes)

        # Patched Camera runtime + Release userland/camera apps & tools
        cam_rel_dir = release_dir / "userland/camera"
        sx_out = patched_res.get("sysextd", {}).get("output")
        cam_runtime_dir = Path(sx_out).parents[2] if sx_out else cam_rel_dir
        for src_base in (cam_rel_dir, cam_runtime_dir):
            if not src_base.is_dir():
                continue
            for app_name in ("PianoCamera.app", "PianoCameraCapture.app"):
                app_src = src_base / app_name
                if app_src.is_dir():
                    app_dst = data_out_mnt / "Applications" / app_name
                    if app_dst.exists():
                        shutil.rmtree(app_dst)
                    _copy_tree_preserve(app_src, app_dst)
                    _chown_tree_if_root(app_dst, 0, 0)
                    _collect_tree_cdhashes(app_dst, th, cdhashes)
            for src_rel, dst_rel, mode in (
                ("camera-sysextd/Helpers/sysextd", "private/var/piano/camera-sysextd/Helpers/sysextd", 0o755),
                ("camera-sysextd/sysextd.sha256", "private/var/piano/camera-sysextd/sysextd.sha256", 0o400),
            ):
                sp = src_base / src_rel
                if sp.is_file():
                    _copy_stage_file(sp, data_out_mnt / dst_rel, mode, th, cdhashes)
            for sub, dst_dir, mode in (
                ("libexec", "usr/local/libexec", 0o755),
                ("bin", "usr/local/bin", 0o755),
                ("plists", "Library/LaunchDaemons", 0o644),
            ):
                sd = src_base / sub
                if sd.is_dir():
                    for item in sorted(sd.iterdir()):
                        if item.is_file() and not item.is_symlink():
                            _copy_stage_file(item, data_out_mnt / dst_dir / item.name, mode, th, cdhashes)

        # Release userland/cdsp-npu (piano-npud, piano-aned, libcdsprpc.dylib, tools, skel, launchd plists)
        npu_dir = release_dir / "userland/cdsp-npu"
        if npu_dir.is_dir():
            for src_rel, dst_rel, mode in (
                ("libcdsprpc.dylib", "usr/local/lib/libcdsprpc.dylib", 0o755),
                ("piano-npud", "usr/local/libexec/piano-npud", 0o755),
                ("piano-aned", "usr/local/libexec/piano-aned", 0o755),
                ("piano-cdsp-ctl", "usr/local/bin/piano-cdsp-ctl", 0o755),
                ("piano-ane-stat", "usr/local/bin/piano-ane-stat", 0o755),
                ("piano-cdsp-bench", "usr/local/bin/piano-cdsp-bench", 0o755),
                ("libpiano_npu_skel.so", "usr/local/lib/dsp/libpiano_npu_skel.so", 0o644),
                ("ane_system/piano-npud-start.sh", "usr/local/libexec/piano-npud-start", 0o755),
                ("ane_system/com.piano.npud.plist", "Library/LaunchDaemons/com.piano.npud.plist", 0o644),
                ("ane_system/piano-ane-bootstrap.sh", "usr/local/libexec/piano-ane-bootstrap", 0o755),
                ("ane_system/com.piano.ane-bootstrap.plist", "Library/LaunchDaemons/com.piano.ane-bootstrap.plist", 0o644),
                ("ane_system/rollback-aned.sh", "usr/local/libexec/piano-ane-rollback", 0o755),
            ):
                sp = npu_dir / src_rel
                if sp.is_file():
                    _copy_stage_file(sp, data_out_mnt / dst_rel, mode, th, cdhashes)
            aned_plist = npu_dir / "ane_system/com.piano.aned.plist"
            if aned_plist.is_file():
                doc = plistlib.loads(aned_plist.read_bytes())
                doc["Disabled"] = True  # unit piano-aned starts disabled until HMX bootstrap enables it
                _write_root_file(
                    data_out_mnt,
                    "Library/LaunchDaemons/com.piano.aned.plist",
                    plistlib.dumps(doc, fmt=plistlib.FMT_XML),
                    0o644,
                )

        # Release userland/tools (structured bin/libexec/lib/LaunchDaemons/LaunchAgents or flat binaries)
        tools_dir = release_dir / "userland/tools"
        if tools_dir.is_dir():
            sub_map = {
                "bin": ("usr/local/bin", 0o755),
                "libexec": ("usr/local/libexec", 0o755),
                "lib": ("usr/local/lib", 0o755),
                "LaunchDaemons": ("Library/LaunchDaemons", 0o644),
                "LaunchAgents": ("Library/LaunchAgents", 0o644),
            }
            for item in sorted(tools_dir.iterdir()):
                if item.is_symlink():
                    continue
                if item.is_dir() and item.name in sub_map:
                    dst_base, mode = sub_map[item.name]
                    for sub_f in sorted(item.rglob("*")):
                        if sub_f.is_file() and not sub_f.is_symlink():
                            _copy_stage_file(sub_f, data_out_mnt / dst_base / sub_f.relative_to(item), mode, th, cdhashes)
                elif item.is_file():
                    if item.suffix == ".plist":
                        _copy_stage_file(item, data_out_mnt / "Library/LaunchDaemons" / item.name, 0o644, th, cdhashes)
                    elif item.suffix == ".dylib":
                        _copy_stage_file(item, data_out_mnt / "usr/local/lib" / item.name, 0o755, th, cdhashes)
                    else:
                        _copy_stage_file(item, data_out_mnt / "usr/local/bin" / item.name, 0o755, th, cdhashes)

        return sorted({c for c in cdhashes if c})

    def build_adt(
        self,
        *,
        out_adt: Path,
        ram_gb: int,
        iomem_file: Path,
        touch_cal_bin: Path | None,
        machine_env: Path,
        unique_chip_id: str,
        system_uuid: str,
        release_dir: Path,
        root_part: str = "macos",
    ) -> tuple[Path, Path]:
        """Build kernel.macho.adt (with memory-adoption + touch_cal + piano-boot-args-ram) & fitted profile."""
        cmd = [
            sys.executable,
            str(self.repo / "tooling/adt/make-piano-adt.py"),
            str(out_adt),
            "--unique-chip-id",
            unique_chip_id,
            "--trust",
            "--ram-gb",
            str(ram_gb),
            "--iomem-file",
            str(iomem_file),
            "--memory-adoption",
            "--machine-env",
            str(machine_env),
            "--root-volume-uuid",
            system_uuid,
            "--systemos-uuid",
            "00000000-0000-0000-0000-000000000000",
            "--no-bt-address",
        ]
        if touch_cal_bin is not None and touch_cal_bin.is_file():
            cmd.extend(["--touch-cal-bin", str(touch_cal_bin)])
        self._run(cmd)

        pa = _profile_args_mod()
        ba = _boot_args_mod()
        profile_src = release_dir / "configs/profiles/piano-120hz-v2.toml"
        if not profile_src.is_file():
            profile_src = self.repo / "configs/profiles/piano-120hz-v2.toml"
        full_args = pa.load_profile(profile_src, {"PIANO_RAM_GB": str(ram_gb)})
        full_args = pa.merge_args(full_args, ["piano-mem-mode=adopted", f"native-ufs-root-part={root_part}"])
        line_args, tail_args = ba.fit(full_args, "ram", force=True)
        out_adt.write_bytes(ba.with_set(out_adt.read_bytes(), "ram", tail_args))

        fitted_profile = out_adt.with_name("fitted-profile.toml")
        fitted_profile.write_text(
            "format = 1\n"
            'name = "piano-120hz-v2-installed"\n'
            "refresh_hz = 120\n"
            f"args = {json.dumps(line_args)}\n",
            encoding="utf-8",
        )
        return out_adt, fitted_profile

    def link_kc(
        self,
        *,
        release_dir: Path,
        kc_base: Path,
        out_kc: Path,
        kc_log: Path,
    ) -> tuple[Path, Path]:
        """Link kernel.macho using Release bundle's kc-builder & @OUT@-rewritten descriptors."""
        kc_builder = release_dir / "kc-builder/k27/kc-build273-piano.py"
        kernel = release_dir / "kernel/kernel-k273-native.macho"
        keep_txt = release_dir / "kc-builder/configs/kc-keep.txt"
        descs = sorted((release_dir / "kexts").glob("*.json"))
        if not kc_builder.is_file() or not kernel.is_file():
            raise StageError("release bundle missing kc-build273-piano.py or kernel-k273-native.macho")
        norm_input = out_kc.with_suffix(".input.bin")
        self._run([
            sys.executable,
            str(self.repo / "tooling/k27/normalize-bluetooth-codeless.py"),
            str(kc_base),
            str(norm_input),
        ])
        keep_args = keep_txt.read_text().split() if keep_txt.is_file() else []
        di_args = [
            "com.apple.driver.DiskImages",
            "com.apple.driver.DiskImages.FileBackingStore",
            "com.apple.driver.DiskImages.KernelBacked",
            "com.apple.driver.DiskImages.RAMBackingStore",
            "com.apple.driver.DiskImages.ReadWriteDiskImage",
            "com.apple.driver.DiskImages.UDIFDiskImage",
        ]
        cmd = [
            sys.executable,
            str(kc_builder),
            str(norm_input),
            str(kernel),
            str(out_kc),
            "--keep",
            *keep_args,
            *di_args,
            "--native",
            *(str(d) for d in descs),
        ]
        proc = subprocess.run(cmd, cwd=release_dir, capture_output=True, text=True)
        kc_log.write_text((proc.stdout or "") + (proc.stderr or ""), encoding="utf-8")
        if proc.returncode != 0:
            raise StageError(f"kc-build273-piano.py failed ({proc.returncode}): {kc_log.read_text()[-400:]}")
        self._run([sys.executable, str(self.repo / "tooling/kc/align-kc-cpusubtype.py"), str(out_kc)])
        compact = out_kc.with_suffix(".compact")
        self._run([sys.executable, str(self.repo / "tooling/k273/compact-kc-linkedit.py"), str(out_kc), str(compact)])
        os.replace(compact, out_kc)
        return out_kc, kc_log

    def build_trustcache(
        self,
        *,
        static_tc: Path,
        system_tc: Path,
        app_tc: Path,
        out_trust: Path,
        extra_cdhashes: list[str],
    ) -> Path:
        cmd = [
            sys.executable,
            str(self.repo / "tooling/k273/make-trust.py"),
            "--standalone",
            str(static_tc),
            str(system_tc),
            str(app_tc),
            str(out_trust),
        ]
        for cd in sorted(set(extra_cdhashes)):
            if cd:
                cmd.extend(["--extra-cdhash", cd])
        self._run(cmd)
        return out_trust

    def deploy_esp(
        self,
        *,
        esp_mount: Path,
        kc_path: Path,
        adt_path: Path,
        trust_path: Path,
        fitted_profile: Path,
        firmware_dir: Path,
        root_part: str = "macos",
        installer_img: Path | None = None,
        keep_prev: bool = False,
        self_image: bool = True,
    ) -> None:
        if self_image and installer_img is not None and installer_img.is_file():
            self._run([
                sys.executable,
                str(self.repo / "boot/installer/piano-self-image"),
                "--installer-img",
                str(installer_img),
                "--esp-mount",
                str(esp_mount),
                "--no-menu",
            ])
        cmd = [
            sys.executable,
            str(self.repo / "tooling/linux/deploy-esp-multiboot.py"),
            "--esp-mount",
            str(esp_mount),
            "--kc",
            str(kc_path),
            "--adt",
            str(adt_path),
            "--trust",
            str(trust_path),
            "--profile",
            str(fitted_profile),
            "--root-part",
            root_part,
        ]
        if firmware_dir.is_dir():
            cmd.extend(["--firmware-dir", str(firmware_dir)])
        if keep_prev:
            cmd.append("--keep-prev")
        if self_image and (esp_mount / "EFI/piano-installer/Image").is_file():
            cmd.extend(["--installer-dir", str(esp_mount / "EFI/piano-installer")])
        self._run(cmd)

    def run_kc_gates(self, *, esp_dir: Path, kc_log: Path, expect_bundle_cdhash: str) -> tuple[int, str]:
        proc = subprocess.run(
            [
                sys.executable,
                str(self.repo / "tools/check-kc-gates.py"),
                "--esp-dir",
                str(esp_dir),
                "--kc-log",
                str(kc_log),
                "--expect-bundle-cdhash",
                expect_bundle_cdhash,
                "--json",
            ],
            capture_output=True,
            text=True,
        )
        return proc.returncode, (proc.stdout or "") + (proc.stderr or "")


def run_two_stage_release(
    cfg: StageConfig,
    *,
    plan: dict | None = None,
    backend: StageBackend | None = None,
    progress_cb: Callable[[int, str], None] | None = None,
) -> dict:
    """Execute Two-Stage Disk Staging + Pure-Python Assembly + 6/6 check-kc-gates."""
    def prog(pct: int, msg: str) -> None:
        if progress_cb is not None:
            progress_cb(pct, msg)

    be = backend or StageBackend(REPO_ROOT)
    release_dir = cfg.release_dir.resolve()
    release_meta = json.loads((release_dir / "release.json").read_text(encoding="utf-8"))
    metal_cdhash = release_meta.get("metal_cdhash")
    if not metal_cdhash:
        raise StageError("release.json missing metal_cdhash")

    macos_bytes = _block_size_bytes(cfg.macos_target)
    ws_plan = plan_two_stage_workspace(macos_bytes)
    ram_gb = cfg.ram_gb or detect_ram_gb_from_iomem(cfg.iomem_file)

    esp_budget = (plan or {}).get("esp_budget") or {}
    keep_prev = bool(cfg.keep_prev and esp_budget.get("keep_prev", True))
    self_image = bool(cfg.self_image and esp_budget.get("self_image", True))

    scratch_mount = cfg.scratch_mount or (cfg.work_dir / "scratch-ext4" if cfg.work_dir else Path("/mnt/piano-scratch"))
    assert_disk_backed_scratch(scratch_mount, allow_test_temp=cfg.allow_test_temp)

    if cfg.dry_run:
        return {
            "dry_run": True,
            "workspace": ws_plan,
            "ram_gb": ram_gb,
            "metal_cdhash": metal_cdhash,
            "scratch_mount": str(scratch_mount),
            "keep_prev": keep_prev,
            "self_image": self_image,
        }

    # Stage 1: Front APFS + Tail ext4 scratch + IPSW download/decrypt (immediate .aea cleanup)
    prog(5, "Stage 1: Creating initial APFS container & tail ext4 scratch...")
    st1 = be.create_front_apfs_and_tail_scratch(
        cfg.macos_target, ws_plan, scratch_mount, confirm_tablet=cfg.confirm_tablet
    )
    system_uuid = st1["system_uuid"]
    front_loop = st1["front_loop"]
    tail_loop = st1["tail_loop"]

    prog(20, "Stage 1: Fetching & decrypting macOS 27.3 IPSW payloads on disk scratch...")
    ipsw = be.fetch_and_decrypt_ipsw(scratch_mount, cfg)

    # Verify raw .aea files were removed after decryption
    for aea_left in ("141-22233-021.dmg.aea", "141-22145-021.dmg.aea"):
        if (scratch_mount / "ipsw/26C5035r" / aea_left).exists():
            raise StageError(f"raw .aea archive {aea_left} was not deleted after decryption")

    # Stage 2: Link APFS Volume Group (S + D) BEFORE mounting VG RW, populate, patch userland,
    # assemble ESP, grow APFS container + apfsck, and pass 6/6 check-kc-gates.
    prog(35, "Stage 2: Creating APFS Volume Group (PianoSystem + Data) & running apfsck...")
    vg_res = be.configure_volume_group(Path(front_loop), confirm_tablet=cfg.confirm_tablet)

    prog(40, "Stage 2: Mounting APFS Volume Group & populating PianoSystem (S) + Data (D)...")
    mnt_base = (cfg.work_dir / "mnt") if cfg.work_dir else Path("/mnt/piano-stage")
    os_mnt = mnt_base / "os"
    sys_dmg_mnt = mnt_base / "systemos"
    app_dmg_mnt = mnt_base / "appos"
    sys_out_mnt = mnt_base / "out_sys"
    data_out_mnt = mnt_base / "out_data"

    l_os = l_sys = l_app = None
    try:
        l_os = be.mount_ro(ipsw["os_dmg"], os_mnt)
        l_sys = be.mount_ro(ipsw["sys_dmg"], sys_dmg_mnt)
        l_app = be.mount_ro(ipsw["app_dmg"], app_dmg_mnt)
        be.mount_apfs_vg_rw(front_loop, sys_out_mnt, data_out_mnt)

        patched_res = patch_userland.patch_all_userland(
            os_root=os_mnt,
            release_dir=release_dir,
            out_dir=scratch_mount / "patched-userland",
        )
        extra_cdhashes = be.populate_volumes(
            os_mnt=os_mnt,
            sys_dmg_mnt=sys_dmg_mnt,
            app_dmg_mnt=app_dmg_mnt,
            sys_out_mnt=sys_out_mnt,
            data_out_mnt=data_out_mnt,
            release_dir=release_dir,
            dsp_src_dir=cfg.run_piano_dir / "dsp",
            patched_res=patched_res,
        )
    finally:
        be.umount_and_detach(data_out_mnt, None)
        be.umount_and_detach(sys_out_mnt, None)
        be.umount_and_detach(app_dmg_mnt, l_app)
        be.umount_and_detach(sys_dmg_mnt, l_sys)
        be.umount_and_detach(os_mnt, l_os)

    prog(60, "Stage 2: Generating per-device identity, ADT & linking KC...")
    env_path = cfg.machine_env or (cfg.esp_mount / "EFI/piano-installer/machine.env")
    identity.ensure_device_identity(env_path)

    asm_dir = scratch_mount / "assemble"
    asm_dir.mkdir(parents=True, exist_ok=True)
    touch_cal = cfg.run_piano_dir / "touch_cal.bin"
    adt_path, fitted_profile = be.build_adt(
        out_adt=asm_dir / "kernel.macho.adt",
        ram_gb=ram_gb,
        iomem_file=cfg.iomem_file,
        touch_cal_bin=touch_cal if touch_cal.is_file() else None,
        machine_env=env_path,
        unique_chip_id=cfg.unique_chip_id,
        system_uuid=system_uuid,
        release_dir=release_dir,
        root_part=ws_plan["partition"],
    )

    kc_path, kc_log = be.link_kc(
        release_dir=release_dir,
        kc_base=ipsw["kc_base"],
        out_kc=asm_dir / "kernel.macho",
        kc_log=asm_dir / "kc-build.log",
    )

    all_cdhashes = sorted(set(extra_cdhashes) | {metal_cdhash})
    trust_path = be.build_trustcache(
        static_tc=ipsw["static_tc"],
        system_tc=ipsw["system_tc"],
        app_tc=ipsw["app_tc"],
        out_trust=asm_dir / "kernel.macho.trustcache",
        extra_cdhashes=all_cdhashes,
    )

    prog(75, "Stage 2: Deploying EFI/UniXNU & firmware to ESP...")
    be.deploy_esp(
        esp_mount=cfg.esp_mount,
        kc_path=kc_path,
        adt_path=adt_path,
        trust_path=trust_path,
        fitted_profile=fitted_profile,
        firmware_dir=cfg.run_piano_dir / "firmware",
        root_part=ws_plan["partition"],
        installer_img=cfg.installer_img,
        keep_prev=keep_prev,
        self_image=self_image,
    )

    # Persist kc-build.log on ESP before removing tail ext4 scratch
    esp_kc_log = cfg.esp_mount / "EFI/piano-installer/kc-build.log"
    esp_kc_log.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(kc_log, esp_kc_log)

    prog(85, "Stage 2: Reclaiming tail ext4 scratch & growing APFS Volume Group + apfsck...")
    be.umount_and_detach(Path("/dev/null"), front_loop)
    be.remove_tail_scratch(scratch_mount, tail_loop, cfg.macos_target, ws_plan["tail_scratch_offset"])
    grow_res = be.grow_data_store(cfg.macos_target, ws_plan["stage2_final_apfs_bytes"], confirm_tablet=cfg.confirm_tablet)
    apfsck_res = be.verify_apfs_container(cfg.macos_target)

    prog(95, "Stage 2: Running tools/check-kc-gates.py 6/6 gate...")
    rc, gate_out = be.run_kc_gates(
        esp_dir=cfg.esp_mount / "EFI/UniXNU",
        kc_log=esp_kc_log,
        expect_bundle_cdhash=metal_cdhash,
    )
    if rc != 0:
        raise StageError(f"check-kc-gates.py FAILED (exit {rc}) — blocking boot_a write:\n{gate_out}")

    prog(100, "Stage 2 complete (APFS VG + ESP + 6/6 gates PASS).")
    return {
        "status": "ok",
        "workspace": ws_plan,
        "ram_gb": ram_gb,
        "system_uuid": system_uuid,
        "volume_group": vg_res,
        "grow": grow_res,
        "apfsck": apfsck_res,
        "metal_cdhash": metal_cdhash,
        "kc_gates": {"pass": True, "exit_code": rc, "output": gate_out},
    }


def make_stage_hook(
    *,
    backend: StageBackend | None = None,
    allow_test_temp: bool = False,
) -> Callable[[dict, Any, Callable[[int, str], None]], dict]:
    """Return a stage_hook callback matching tablet.InstallerOrchestrator's contract."""
    def _hook(plan: dict, disk: Any, progress_cb: Callable[[int, str], None]) -> dict:
        if disk.release_dir is None:
            raise StageError("DiskTarget.release_dir is required for M4 stage_release")
        macos_target = disk.macos_device or disk.partition_devices.get("macos")
        if macos_target is None:
            macos_target = Path("/dev/disk/by-partlabel/macos")
        cfg = StageConfig(
            macos_target=Path(macos_target),
            esp_mount=disk.esp_root,
            release_dir=Path(disk.release_dir),
            run_piano_dir=Path(getattr(disk, "run_piano_dir", Path("/run/piano"))),
            machine_env=getattr(disk, "machine_env", None),
            iomem_file=Path(getattr(disk, "iomem_file", Path("/proc/iomem"))),
            ram_gb=getattr(disk, "ram_gb", None),
            unique_chip_id=getattr(disk, "unique_chip_id", "47554e5941480001"),
            installer_img=getattr(disk, "installer_img", None),
            ipsw_source_dir=getattr(disk, "ipsw_dir", None),
            scratch_mount=(disk.work_dir / "scratch-ext4") if disk.work_dir else None,
            work_dir=disk.work_dir,
            confirm_tablet=disk.confirm_tablet,
            dry_run=disk.dry_run,
            allow_test_temp=allow_test_temp,
        )
        return run_two_stage_release(cfg, plan=plan, backend=backend, progress_cb=progress_cb)

    return _hook


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--macos-target", type=Path, required=True, help="macos partition block device or image")
    ap.add_argument("--esp-mount", type=Path, required=True, help="mounted FAT32 ESP")
    ap.add_argument("--release-dir", type=Path, required=True, help="unpacked pure-OSS release bundle")
    ap.add_argument("--run-piano-dir", type=Path, default=Path("/run/piano"))
    ap.add_argument("--iomem-file", type=Path, default=Path("/proc/iomem"))
    ap.add_argument("--ram-gb", type=int, choices=(8, 12, 16, 24), default=None)
    ap.add_argument("--installer-img", type=Path, default=None)
    ap.add_argument("--scratch-mount", type=Path, default=Path("/mnt/piano-scratch"))
    ap.add_argument("--proxy", default=None)
    ap.add_argument("--confirm-tablet", action="store_true")
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args(argv)

    cfg = StageConfig(
        macos_target=args.macos_target,
        esp_mount=args.esp_mount,
        release_dir=args.release_dir,
        run_piano_dir=args.run_piano_dir,
        iomem_file=args.iomem_file,
        ram_gb=args.ram_gb,
        installer_img=args.installer_img,
        scratch_mount=args.scratch_mount,
        proxy=args.proxy,
        confirm_tablet=args.confirm_tablet,
        dry_run=args.dry_run,
    )
    res = run_two_stage_release(cfg)
    print(json.dumps(res, indent=2))
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (StageError, ValueError, OSError) as exc:
        print(f"stage_release: error: {exc}", file=sys.stderr)
        raise SystemExit(1) from None
