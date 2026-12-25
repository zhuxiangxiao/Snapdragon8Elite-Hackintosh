#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Single-line JSON stdin/stdout IPC server aligning 100% with piano-installer-ui (ui.c / main.c)."""
from __future__ import annotations

import argparse
import json
import os
import struct
import subprocess
import sys
from pathlib import Path
from typing import Callable

from . import layout, tablet, transport

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_PIANO_NET = REPO_ROOT / "boot" / "installer" / "piano-net"


class SetupServer:
    """Line-delimited JSON IPC server driving InstallerOrchestrator for piano-installer-ui."""

    def __init__(
        self,
        orchestrator: tablet.InstallerOrchestrator,
        *,
        out_stream=None,
        net_helper: Path = DEFAULT_PIANO_NET,
        wifi_scanner: Callable[[], list[dict]] | None = None,
        wifi_connector: Callable[[str, str, str], dict] | None = None,
    ):
        self.orch = orchestrator
        self.out = out_stream if out_stream is not None else sys.stdout
        self.net_helper = net_helper
        self.wifi_scanner = wifi_scanner
        self.wifi_connector = wifi_connector

        self.mode = "clean_install"
        self.preset = "macos_hyperos"
        self.macos_gib = 64
        self.linux_gib = layout.LINUX_ROOTFS_MIN_GIB
        self.last_action: dict | None = None

    def emit(self, payload: dict) -> None:
        line = json.dumps(payload, separators=(",", ":"))
        self.out.write(line + "\n")
        self.out.flush()

    def _emit_log(self, level: str, line: str) -> None:
        self.emit({"event": "log", "level": level, "line": transport.sanitize_text(line)})

    def _scan_wifi(self) -> list[dict]:
        if self.wifi_scanner is not None:
            return self.wifi_scanner()
        if self.net_helper.is_file() and os.geteuid() == 0:
            res = subprocess.run([str(self.net_helper), "scan"], capture_output=True, text=True)
            if res.returncode == 0:
                nets = []
                for ln in res.stdout.splitlines():
                    ln = ln.strip()
                    if not ln or ln.startswith("bssid"):
                        continue
                    cols = ln.split("\t")
                    if len(cols) >= 5:
                        nets.append({
                            "ssid": cols[4],
                            "rssi": int(cols[2]) if cols[2].lstrip("-").isdigit() else -60,
                            "secured": "WPA" in cols[3] or "RSN" in cols[3],
                        })
                    else:
                        nets.append({"ssid": ln, "rssi": -60, "secured": True})
                return nets
        return []

    def _connect_wifi(self, ssid: str, password: str, proxy: str) -> dict:
        norm_proxy = transport.normalize_http_proxy(proxy) or ""
        if self.wifi_connector is not None:
            return self.wifi_connector(ssid, password, norm_proxy)
        if self.orch.disk.dry_run:
            return {
                "event": "wifi_status",
                "connected": True,
                "ssid": ssid,
                "ip": "0.0.0.0",
                "proxy": norm_proxy,
                "clock_synced": True,
                "date": "dry-run",
            }
        if not self.net_helper.is_file():
            raise transport.TransportError(f"piano-net helper missing: {self.net_helper}")
        cmd = [str(self.net_helper), "connect", "--ssid", ssid]
        if password:
            cmd.extend(["--psk", password])
        if norm_proxy:
            cmd.extend(["--proxy", norm_proxy])
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            raise transport.TransportError(res.stderr.strip() or f"piano-net connect failed ({res.returncode})")
        st_res = subprocess.run([str(self.net_helper), "status"], capture_output=True, text=True)
        st = json.loads(st_res.stdout) if st_res.returncode == 0 else {}
        return {
            "event": "wifi_status",
            "connected": bool(st.get("ip")),
            "ssid": ssid,
            "ip": st.get("ip", ""),
            "proxy": norm_proxy,
            "clock_synced": True,
            "date": st.get("utc", ""),
        }

    def handle_command(self, msg: dict) -> None:
        cmd = msg.get("cmd")
        if cmd == "probe":
            self.emit(self.orch.probe_state())
            return

        if cmd == "set_mode":
            self.mode = str(msg.get("mode") or self.mode)
            self.preset = str(msg.get("preset") or self.preset)
            if msg.get("macos_gib") is not None:
                self.macos_gib = int(msg["macos_gib"])
            if msg.get("linux_gib") is not None and int(msg["linux_gib"]) > 0:
                self.linux_gib = int(msg["linux_gib"])
            try:
                plan_ev = self.orch.preview_plan(
                    mode=self.mode,
                    preset=self.preset,
                    macos_gib=self.macos_gib,
                    linux_gib=self.linux_gib,
                )
                self.emit({
                    "event": "plan",
                    "summary": plan_ev["summary"],
                    "actions": plan_ev["actions"],
                    "backup_target": plan_ev["backup_target"],
                })
            except Exception as exc:
                self.emit({
                    "event": "plan",
                    "summary": f"Invalid plan: {exc}",
                    "actions": [],
                    "backup_target": "EFI/piano-installer/backup/",
                })
            return

        if cmd == "plan_preview":
            try:
                plan_ev = self.orch.preview_plan(
                    mode=self.mode,
                    preset=self.preset,
                    macos_gib=self.macos_gib,
                    linux_gib=self.linux_gib,
                )
                self.emit({
                    "event": "plan",
                    "summary": plan_ev["summary"],
                    "actions": plan_ev["actions"],
                    "backup_target": plan_ev["backup_target"],
                })
            except Exception as exc:
                self.emit({
                    "event": "error",
                    "stage": "Preflight",
                    "code": "E_PLAN",
                    "message": str(exc),
                    "can_retry": False,
                    "can_restore": False,
                })
            return

        if cmd == "wifi_scan":
            try:
                nets = self._scan_wifi()
                self.emit({"event": "wifi_list", "networks": nets})
            except Exception as exc:
                self.emit({
                    "event": "error",
                    "stage": "Download",
                    "code": "E_WIFI",
                    "message": str(exc),
                    "can_retry": True,
                    "can_restore": False,
                })
            return

        if cmd == "wifi_connect":
            ssid = str(msg.get("ssid") or "")
            password = str(msg.get("password") or "")
            proxy = str(msg.get("proxy") or "")
            try:
                status = self._connect_wifi(ssid, password, proxy)
                self.emit(status)
            except Exception as exc:
                self.emit({
                    "event": "error",
                    "stage": "Download",
                    "code": "E_WIFI",
                    "message": transport.sanitize_text(str(exc)),
                    "can_retry": True,
                    "can_restore": False,
                })
            return

        if cmd == "install":
            self.last_action = dict(msg)
            self.mode = str(msg.get("mode") or self.mode)
            self.preset = str(msg.get("preset") or self.preset)
            if msg.get("macos_gib") is not None:
                self.macos_gib = int(msg["macos_gib"])
            confirm = bool(msg.get("confirm", False))
            try:
                self.orch.execute_install(
                    mode=self.mode,
                    preset=self.preset,
                    macos_gib=self.macos_gib,
                    linux_gib=self.linux_gib,
                    confirm=confirm,
                    progress_cb=self.emit,
                    log_cb=self._emit_log,
                )
                self.emit({
                    "event": "done",
                    "mode": self.mode,
                    "message": "macOS 27.3 installed & self-signed boot_a ready.",
                })
            except tablet.TransactionError as exc:
                self.emit({
                    "event": "error",
                    "stage": exc.stage,
                    "code": exc.code,
                    "message": transport.sanitize_text(str(exc)),
                    "can_retry": exc.can_retry,
                    "can_restore": exc.can_restore,
                })
            return

        if cmd == "restore_android":
            self.last_action = dict(msg)
            confirm = bool(msg.get("confirm", False))
            try:
                self.orch.execute_restore_android(
                    confirm=confirm,
                    progress_cb=self.emit,
                    log_cb=self._emit_log,
                )
                self.emit({
                    "event": "done",
                    "mode": "restore_android",
                    "message": "Stock boot_a and GPT restored; sdam@7100 cleared.",
                })
            except tablet.TransactionError as exc:
                self.emit({
                    "event": "error",
                    "stage": exc.stage,
                    "code": exc.code,
                    "message": transport.sanitize_text(str(exc)),
                    "can_retry": exc.can_retry,
                    "can_restore": exc.can_restore,
                })
            return

        if cmd == "retry":
            if self.last_action is not None:
                self.handle_command(self.last_action)
            else:
                self.emit({
                    "event": "error",
                    "stage": "Preflight",
                    "code": "E_RETRY",
                    "message": "nothing to retry",
                    "can_retry": False,
                    "can_restore": False,
                })
            return

        self.emit({
            "event": "error",
            "stage": "Preflight",
            "code": "E_CMD",
            "message": f"unknown command: {cmd!r}",
            "can_retry": False,
            "can_restore": False,
        })

    def serve(self, in_stream=None) -> int:
        stream = in_stream if in_stream is not None else sys.stdin
        for raw in stream:
            line = raw.strip()
            if not line:
                continue
            try:
                msg = json.loads(line)
                if not isinstance(msg, dict):
                    raise ValueError("JSON command must be an object")
            except Exception as exc:
                self.emit({
                    "event": "error",
                    "stage": "Preflight",
                    "code": "E_JSON",
                    "message": str(exc),
                    "can_retry": False,
                    "can_restore": False,
                })
                continue
            self.handle_command(msg)
        return 0


DEFAULT_LUN_DEVS = {
    "lun0": Path("/dev/sda"),
    "lun1": Path("/dev/sdb"),
    "lun2": Path("/dev/sdc"),
    "lun3": Path("/dev/sdd"),
    "lun4": Path("/dev/sde"),
    "lun5": Path("/dev/sdf"),
}


def _blockdev_size_bytes(fh) -> int:
    try:
        fh.seek(0, os.SEEK_END)
        sz = fh.tell()
        if sz > 0:
            return sz
    except OSError:
        pass
    try:
        import fcntl
        # BLKGETSIZE64 on Linux (0x80081272)
        buf = fcntl.ioctl(fh.fileno(), 0x80081272, b"\x00" * 8)
        return struct.unpack("<Q", buf)[0]
    except Exception:
        return 0


def probe_lun_geometry(dev_path: Path, lba_bytes: int = layout.DEFAULT_LBA_BYTES) -> dict:
    """Inspect a LUN device/image GPT header to compute primary_bytes and backup_offset_bytes."""
    default_primary = 36 * lba_bytes
    default_backup = 34 * lba_bytes
    try:
        with dev_path.open("rb") as fh:
            hdr_buf = fh.read(2 * lba_bytes)
            if len(hdr_buf) >= 2 * lba_bytes and hdr_buf[lba_bytes:lba_bytes + 8] == b"EFI PART":
                backup_lba = struct.unpack_from("<Q", hdr_buf, lba_bytes + 32)[0]
                p_entries_lba, num_entries, entry_size = struct.unpack_from("<QII", hdr_buf, lba_bytes + 72)
                if entry_size >= 128 and 0 < num_entries <= 4096 and backup_lba > 2:
                    table_lbas = (num_entries * entry_size + lba_bytes - 1) // lba_bytes
                    primary_bytes = (p_entries_lba + table_lbas) * lba_bytes
                    b_entries_lba = backup_lba - table_lbas
                    try:
                        fh.seek(backup_lba * lba_bytes)
                        bhdr = fh.read(lba_bytes)
                        if len(bhdr) == lba_bytes and bhdr[:8] == b"EFI PART":
                            cand_ent = struct.unpack_from("<Q", bhdr, 72)[0]
                            if 0 < cand_ent < backup_lba:
                                b_entries_lba = cand_ent
                    except OSError:
                        pass
                    return {
                        "device": str(dev_path),
                        "lba_bytes": lba_bytes,
                        "primary_bytes": primary_bytes,
                        "backup_offset_bytes": b_entries_lba * lba_bytes,
                        "backup_bytes": (backup_lba - b_entries_lba + 1) * lba_bytes,
                    }

            dev_size = _blockdev_size_bytes(fh)
            if dev_size > lba_bytes * 2:
                b_off = max(lba_bytes, dev_size - default_backup)
                return {
                    "device": str(dev_path),
                    "lba_bytes": lba_bytes,
                    "primary_bytes": default_primary,
                    "backup_offset_bytes": b_off,
                    "backup_bytes": min(default_backup, dev_size - b_off),
                }
    except OSError:
        pass

    return {
        "device": str(dev_path),
        "lba_bytes": lba_bytes,
        "primary_bytes": default_primary,
        "backup_offset_bytes": None,
        "backup_bytes": default_backup,
    }


def _discover_sdam_nvmem(sys_root: Path = Path("/sys")) -> Path | None:
    env_p = os.environ.get("PIANO_BOOTFLAG_NVMEM")
    if env_p:
        return Path(env_p)
    nv_dir = sys_root / "bus" / "nvmem" / "devices"
    if nv_dir.is_dir():
        for dev in sorted(nv_dir.iterdir()):
            of_node = dev / "of_node"
            try:
                if of_node.exists() and of_node.resolve().name == "sdam@7100":
                    cand = dev / "nvmem"
                    if cand.exists():
                        return cand
            except OSError:
                continue
    return None


def build_default_orchestrator(
    *,
    esp_mount: Path,
    lun_devs: dict[str, Path] | None = None,
    lun0_dev: Path | None = None,
    lun1_dev: Path | None = None,
    lun2_dev: Path | None = None,
    lun3_dev: Path | None = None,
    lun4_dev: Path | None = None,
    lun5_dev: Path | None = None,
    boot_a_dev: Path | None = None,
    init_boot_a_dev: Path | None = None,
    vendor_boot_a_dev: Path | None = None,
    release_dir: Path | None = None,
    macos_device: Path | None = None,
    installer_img: Path | None = None,
    sdam_nvmem: Path | None = None,
    selector_bin: Path | None = None,
    uefi_boot: Path | None = None,
    dry_run: bool = False,
    confirm_tablet: bool = False,
    run_root: Path = Path("/run/piano"),
    partlabel_dir: Path = Path("/dev/disk/by-partlabel"),
    sys_root: Path = Path("/sys"),
    proc_root: Path = Path("/proc"),
) -> tablet.InstallerOrchestrator:
    resolved_luns = dict(DEFAULT_LUN_DEVS)
    if lun_devs:
        for k, v in lun_devs.items():
            if v is not None:
                resolved_luns[k] = Path(v)
    for k, v in (
        ("lun0", lun0_dev),
        ("lun1", lun1_dev),
        ("lun2", lun2_dev),
        ("lun3", lun3_dev),
        ("lun4", lun4_dev),
        ("lun5", lun5_dev),
    ):
        if v is not None:
            resolved_luns[k] = Path(v)

    luns = {
        lun_name: probe_lun_geometry(dev_path, layout.DEFAULT_LBA_BYTES)
        for lun_name, dev_path in resolved_luns.items()
    }

    if release_dir is None and (run_root / "release").is_dir():
        release_dir = run_root / "release"
    if macos_device is None and (partlabel_dir / "macos").exists():
        macos_device = partlabel_dir / "macos"
    if installer_img is None and (run_root / "installer.img").is_file():
        installer_img = run_root / "installer.img"
    if sdam_nvmem is None:
        sdam_nvmem = _discover_sdam_nvmem(sys_root)

    if selector_bin is None and release_dir is not None:
        for cand in (release_dir / "firmware/selector/selector.bin", release_dir / "selector.bin"):
            if cand.is_file():
                selector_bin = cand
                break
    if uefi_boot is None and release_dir is not None:
        for cand in (
            release_dir / "firmware/uefi/UEFI_BOOT.img",
            release_dir / "UEFI_BOOT.img",
            release_dir / "UEFI_BOOT",
            release_dir / "uefi_boot.img",
            release_dir / "boot/UEFI_BOOT.img",
        ):
            if cand.is_file():
                uefi_boot = cand
                break

    parts = {}
    if boot_a_dev is not None:
        parts["boot_a"] = boot_a_dev
    if init_boot_a_dev is not None:
        parts["init_boot_a"] = init_boot_a_dev
    if vendor_boot_a_dev is not None:
        parts["vendor_boot_a"] = vendor_boot_a_dev

    disk = tablet.DiskTarget(
        esp_root=esp_mount,
        lun_devices=luns,
        partition_devices=parts,
        sdam_nvmem=sdam_nvmem,
        selector_bin=selector_bin,
        uefi_boot=uefi_boot,
        release_dir=release_dir,
        macos_device=macos_device,
        installer_img=installer_img,
        confirm_tablet=confirm_tablet,
        dry_run=dry_run,
    )
    telem = tablet.probe_sysfs_telemetry(sys_root=sys_root, proc_root=proc_root)
    return tablet.InstallerOrchestrator(disk, telem)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--esp-mount", type=Path, default=Path("/mnt/esp"))
    ap.add_argument("--lun0", type=Path, default=DEFAULT_LUN_DEVS["lun0"])
    ap.add_argument("--lun1", type=Path, default=DEFAULT_LUN_DEVS["lun1"])
    ap.add_argument("--lun2", type=Path, default=DEFAULT_LUN_DEVS["lun2"])
    ap.add_argument("--lun3", type=Path, default=DEFAULT_LUN_DEVS["lun3"])
    ap.add_argument("--lun4", type=Path, default=DEFAULT_LUN_DEVS["lun4"])
    ap.add_argument("--lun5", type=Path, default=DEFAULT_LUN_DEVS["lun5"])
    ap.add_argument("--boot-a", type=Path, default=Path("/dev/disk/by-partlabel/boot_a"))
    ap.add_argument("--init-boot-a", type=Path, default=Path("/dev/disk/by-partlabel/init_boot_a"))
    ap.add_argument("--vendor-boot-a", type=Path, default=Path("/dev/disk/by-partlabel/vendor_boot_a"))
    ap.add_argument("--release-dir", type=Path, default=None)
    ap.add_argument("--macos-dev", type=Path, default=None)
    ap.add_argument("--sdam-nvmem", type=Path, default=None)
    ap.add_argument("--installer-img", type=Path, default=None)
    ap.add_argument("--selector", type=Path, default=None)
    ap.add_argument("--uefi-boot", type=Path, default=None)
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--confirm-tablet", action="store_true")
    args = ap.parse_args(argv)

    orch = build_default_orchestrator(
        esp_mount=args.esp_mount,
        lun0_dev=args.lun0,
        lun1_dev=args.lun1,
        lun2_dev=args.lun2,
        lun3_dev=args.lun3,
        lun4_dev=args.lun4,
        lun5_dev=args.lun5,
        boot_a_dev=args.boot_a,
        init_boot_a_dev=args.init_boot_a,
        vendor_boot_a_dev=args.vendor_boot_a,
        release_dir=args.release_dir,
        macos_device=args.macos_dev,
        installer_img=args.installer_img,
        sdam_nvmem=args.sdam_nvmem,
        selector_bin=args.selector,
        uefi_boot=args.uefi_boot,
        dry_run=args.dry_run,
        confirm_tablet=args.confirm_tablet,
    )
    srv = SetupServer(orch)
    return srv.serve()


if __name__ == "__main__":
    raise SystemExit(main())
