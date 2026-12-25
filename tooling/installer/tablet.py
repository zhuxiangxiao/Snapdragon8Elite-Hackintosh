#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Tablet-side installation & Android recovery transaction orchestrator."""
from __future__ import annotations

import os
import subprocess
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable

from . import boot_slot, identity, layout, stage_release, transport

STAGES = (
    "Preflight",
    "Backup",
    "Partition",
    "Download",
    "Assemble",
    "Bootloader",
)


class TransactionError(RuntimeError):
    """Raised when a staged installation or recovery step fails."""

    def __init__(self, stage: str, code: str, message: str, *, can_retry: bool = True, can_restore: bool = True):
        super().__init__(message)
        self.stage = stage
        self.code = code
        self.can_retry = can_retry
        self.can_restore = can_restore


@dataclass
class DiskTarget:
    """Target paths for GPT LUNs, boot partitions, ESP mount, and SDAM nvmem."""

    esp_root: Path
    lun_devices: dict[str, dict[str, Any]] = field(default_factory=dict)
    partition_devices: dict[str, Path] = field(default_factory=dict)
    sdam_nvmem: Path | None = None
    selector_bin: Path | None = None
    uefi_boot: Path | None = None
    work_dir: Path | None = None
    release_dir: Path | None = None
    macos_device: Path | None = None
    ipsw_dir: Path | None = None
    installer_img: Path | None = None
    run_piano_dir: Path = Path("/run/piano")
    machine_env: Path | None = None
    ram_gb: int | None = None
    iomem_file: Path = Path("/proc/iomem")
    unique_chip_id: str = "47554e5941480001"
    confirm_tablet: bool = False
    dry_run: bool = False


@dataclass
class TelemetrySnapshot:
    battery_pct: int = 85
    ac_online: bool = True
    unlocked: bool | str = True
    slot: str = "a"
    acm_ready: bool = True
    acm_port: str = "/dev/ttyGS0"
    esp_free_bytes: int | None = None
    esp_total_bytes: int | None = None


def probe_sysfs_telemetry(
    *,
    sys_root: Path = Path("/sys"),
    proc_root: Path = Path("/proc"),
) -> TelemetrySnapshot:
    """Read-only hardware telemetry from Linux sysfs/procfs."""
    cap = -1
    ac = False
    ps_dir = sys_root / "class" / "power_supply"
    if ps_dir.is_dir():
        for ps in sorted(ps_dir.iterdir()):
            if not ps.is_dir():
                continue
            cap_f = ps / "capacity"
            if cap < 0 and cap_f.is_file():
                digits = "".join(ch for ch in cap_f.read_text(errors="ignore") if ch.isdigit())
                if digits:
                    cap = int(digits)
            on_f = ps / "online"
            if on_f.is_file() and on_f.read_text(errors="ignore").strip() == "1":
                ac = True
            st_f = ps / "status"
            if st_f.is_file() and st_f.read_text(errors="ignore").strip() in ("Charging", "Full"):
                ac = True

    slot = "a"
    unlocked = False
    cmdline_f = proc_root / "cmdline"
    if cmdline_f.is_file():
        tokens = cmdline_f.read_text(errors="ignore").split()
        kv = {}
        for tok in tokens:
            if "=" in tok:
                k, v = tok.split("=", 1)
                kv[k] = v
        raw_slot = kv.get("androidboot.slot_suffix") or kv.get("androidboot.slot") or "a"
        slot = raw_slot.lstrip("_") or "a"
        unlocked = (
            kv.get("androidboot.verifiedbootstate") == "orange"
            or kv.get("androidboot.flash.locked") == "0"
        )

    return TelemetrySnapshot(
        battery_pct=cap if cap >= 0 else 80,
        ac_online=ac,
        unlocked=unlocked,
        slot=slot,
        acm_ready=Path("/dev/ttyGS0").exists(),
        acm_port="/dev/ttyGS0",
    )


class InstallerOrchestrator:
    """Stateful transaction coordinator shared by piano-setup and host/synthetic tests."""

    def __init__(
        self,
        disk: DiskTarget,
        telemetry: TelemetrySnapshot,
        *,
        stage_hook: Callable[[dict, DiskTarget, Callable[[int, str], None]], dict] | None = None,
        download_hook: Callable[[dict, DiskTarget, Callable[[int, int, float, int], None]], dict] | None = None,
    ):
        self.disk = disk
        self.telemetry = telemetry
        if stage_hook is None and disk.release_dir is not None:
            stage_hook = stage_release.make_stage_hook()
        if disk.release_dir is not None:
            rel_root = Path(disk.release_dir)
            if self.disk.selector_bin is None:
                cand_sel = rel_root / "firmware/selector/selector.bin"
                if cand_sel.is_file():
                    self.disk.selector_bin = cand_sel
            if self.disk.uefi_boot is None:
                cand_uefi = rel_root / "firmware/uefi/UEFI_BOOT.img"
                if cand_uefi.is_file():
                    self.disk.uefi_boot = cand_uefi
        self.stage_hook = stage_hook
        self.download_hook = download_hook
        self.logger = transport.SanitizedLogger()
        self.last_plan: dict | None = None

    def _read_lun0_gpt(self) -> dict:
        lun0 = self.disk.lun_devices.get("lun0")
        if not lun0:
            raise TransactionError("Preflight", "E_DISK", "lun0 GPT target not configured", can_restore=False)
        dev_path = Path(lun0["device"])
        lba_bytes = int(lun0.get("lba_bytes", layout.DEFAULT_LBA_BYTES))
        return layout.read_gpt(dev_path, lba_bytes=lba_bytes)

    def _read_lun_gpt_blobs(self) -> dict[str, dict[str, bytes]]:
        out: dict[str, dict[str, bytes]] = {}
        for lun in boot_slot.LUN_NAMES:
            info = self.disk.lun_devices.get(lun)
            if not info:
                raise TransactionError("Backup", "E_BACKUP", f"missing {lun} device descriptor", can_restore=False)
            dev_path = Path(info["device"])
            lba_bytes = int(info.get("lba_bytes", layout.DEFAULT_LBA_BYTES))
            primary_bytes = int(info.get("primary_bytes", 36 * lba_bytes))
            backup_off = info.get("backup_offset_bytes")
            if backup_off is None:
                raise TransactionError("Backup", "E_BACKUP", f"missing backup_offset_bytes for {lun}", can_restore=False)
            backup_off = int(backup_off)
            backup_bytes = int(info.get("backup_bytes", 34 * lba_bytes))
            with dev_path.open("rb") as fh:
                fh.seek(0)
                p_blob = fh.read(primary_bytes)
                fh.seek(backup_off)
                b_blob = fh.read(backup_bytes)
            out[lun] = {"primary": p_blob, "backup": b_blob}
        return out

    def probe_state(self) -> dict:
        gpt = self._read_lun0_gpt()
        roles = layout.detect_multiboot_partitions(gpt)
        mode, _ = layout.detect_layout_mode(gpt)
        parts = gpt["partitions"]
        win = roles.get("windows")
        ud = next((p for p in parts if p["name"].strip().lower() == "userdata"), None)
        mac = next((p for p in parts if p["name"].strip().lower() == "macos"), None)
        lin = roles.get("linux_root")

        win_gib = (win["size_bytes"] // layout.GIB_BYTES) if win else 0
        ud_gib = (ud["size_bytes"] // layout.GIB_BYTES) if ud else 0
        lin_gib = (lin["size_bytes"] // layout.GIB_BYTES) if lin else 0
        mac_gib = (mac["size_bytes"] // layout.GIB_BYTES) if mac else 64
        max_gib = max(layout.MACOS_MIN_GIB, ud_gib - 16) if mode == "mode_a" else max(layout.MACOS_MIN_GIB, mac_gib)
        if mac_gib < layout.MACOS_MIN_GIB:
            mac_gib = layout.MACOS_MIN_GIB
        if mac_gib > max_gib:
            mac_gib = max_gib

        return {
            "event": "state",
            "battery_pct": self.telemetry.battery_pct,
            "ac_online": self.telemetry.ac_online,
            "unlocked": bool(
                self.telemetry.unlocked is True
                or str(self.telemetry.unlocked).lower() in ("yes", "true", "1", "orange")
            ),
            "slot": str(self.telemetry.slot).lstrip("_").lower() or "a",
            "has_windows": win is not None,
            "windows_gib": win_gib,
            "android_gib": ud_gib,
            "linux_gib": lin_gib,
            "userdata_free_gib": ud_gib,
            "macos_min_gib": layout.MACOS_MIN_GIB,
            "macos_max_gib": max_gib,
            "macos_gib": mac_gib,
            "acm_ready": self.telemetry.acm_ready,
            "acm_port": self.telemetry.acm_port,
        }

    def preview_plan(
        self,
        *,
        mode: str = "clean_install",
        preset: str = "macos_hyperos",
        macos_gib: int | None = None,
        linux_gib: int | None = None,
    ) -> dict:
        if mode == "restore_android":
            return {
                "event": "plan",
                "mode": "restore_android",
                "summary": "Restore stock boot_a, init_boot_a, vendor_boot_a, 6 LUN GPTs, and clear sdam@7100",
                "actions": [
                    "Verify EFI/piano-installer/backup/ SHA256SUMS",
                    "Restore boot_a / init_boot_a / vendor_boot_a",
                    "Restore LUN0..LUN5 GPTs",
                    "Clear sdam@7100 offset 0x49",
                ],
                "backup_target": "EFI/piano-installer/backup/",
            }

        gpt = self._read_lun0_gpt()
        esp_free = self.telemetry.esp_free_bytes
        esp_total = self.telemetry.esp_total_bytes
        if esp_free is None and self.disk.esp_root.is_dir():
            st = os.statvfs(self.disk.esp_root)
            esp_free = st.f_bavail * st.f_frsize
            esp_total = st.f_blocks * st.f_frsize

        plan = layout.plan_layout(
            gpt,
            preset=preset,
            macos_gib=macos_gib,
            linux_rootfs_gib=linux_gib if preset == "macos_hyperos_linux" else None,
            esp_free_bytes=esp_free,
            esp_total_bytes=esp_total,
        )
        # Reinstall / upgrade modes never mutate GPT even if Mode A would have been possible
        if mode in ("reinstall", "upgrade"):
            plan["gpt_writable"] = False

        self.last_plan = plan
        actions: list[str] = []
        if plan["esp_budget"]["backup_compression"] == "zstd":
            actions.append("Backup stock GPTs + boot_a/init_boot_a/vendor_boot_a (zstd)")
        else:
            actions.append("Backup stock GPTs + boot_a/init_boot_a/vendor_boot_a")

        if plan["mode"] == "mode_a" and plan["gpt_writable"]:
            for np in plan["new_partitions"]:
                size_desc = f"{np['size_mib']} MiB" if "size_mib" in np else f"{np['size_gib']} GiB"
                actions.append(f"Create {np['name']} ({size_desc})")
        else:
            actions.append(
                f"Reuse ESP {plan['esp_partition']['name']} + macos ({plan['macos_partition']['size_gib']} GiB); GPT RO"
            )
            for dropped in plan["esp_budget"]["dropped_features"]:
                actions.append(f"ESP tight: skip {dropped}")

        actions.append("Stage macOS APFS VG (PianoSystem + Data) & EFI/UniXNU/")
        actions.append("Self-sign combined boot_a (RSA-4096) & mark slot A 0x7F")

        summary = (
            f"{plan['mode'].upper()} ({plan['preset']}): macos={plan['macos_gib']} GiB"
            + (
                f", windows protected ({len(plan['protected_partitions'])} protected)"
                if plan["protected_partitions"]
                else ""
            )
        )
        return {
            "event": "plan",
            "mode": plan["mode"],
            "preset": plan["preset"],
            "summary": summary,
            "actions": actions,
            "backup_target": "EFI/piano-installer/backup/",
            "layout_plan": plan,
        }

    def execute_install(
        self,
        *,
        mode: str = "clean_install",
        preset: str = "macos_hyperos",
        macos_gib: int | None = None,
        linux_gib: int | None = None,
        confirm: bool = False,
        progress_cb: Callable[[dict], None] | None = None,
        log_cb: Callable[[str, str], None] | None = None,
    ) -> dict:
        if not confirm:
            raise TransactionError("Preflight", "E_CONFIRM", "install requires explicit confirm=True", can_restore=False)

        def emit_prog(stage_idx: int, pct: int, msg: str, *, speed_mbps: float = 0.0, eta_s: int = 0) -> None:
            if progress_cb is not None:
                progress_cb({
                    "event": "progress",
                    "stage": STAGES[stage_idx],
                    "stage_index": stage_idx,
                    "pct": pct,
                    "speed_mbps": round(speed_mbps, 2),
                    "eta_s": eta_s,
                    "message": msg,
                })

        def emit_log(level: str, msg: str) -> None:
            clean = self.logger.log(level, msg)
            if log_cb is not None:
                log_cb(level, clean)

        # Stage 0: Preflight
        emit_prog(0, 5, "Checking slot, bootloader unlock, and power...")
        try:
            layout.require_preflight(
                current_slot=self.telemetry.slot,
                unlocked=self.telemetry.unlocked,
                battery_pct=self.telemetry.battery_pct,
                ac_online=self.telemetry.ac_online,
            )
            preview = self.preview_plan(mode=mode, preset=preset, macos_gib=macos_gib, linux_gib=linux_gib)
            plan = preview["layout_plan"]
        except layout.LayoutError as exc:
            raise TransactionError("Preflight", "E_PREFLIGHT", str(exc), can_retry=False, can_restore=False) from exc
        emit_log("info", f"Preflight PASS: {preview['summary']}")

        if self.disk.dry_run:
            emit_prog(5, 100, "Dry-run plan verified (no disk writes performed).")
            return {"dry_run": True, "plan": plan}

        # Stage 1: Atomic Stock Backup
        emit_prog(1, 15, "Backing up 6 LUN GPTs and stock boot partitions...")
        try:
            lun_blobs = self._read_lun_gpt_blobs()
            part_srcs = {
                pname: self.disk.partition_devices[pname]
                for pname in boot_slot.BACKUP_PARTITIONS
            }
            backup_res = boot_slot.backup_stock(
                self.disk.esp_root,
                lun_gpts=lun_blobs,
                partitions=part_srcs,
                compress_zstd=(plan["esp_budget"]["backup_compression"] == "zstd"),
            )
            emit_log("info", f"Stock backup status: {backup_res['status']}")
        except Exception as exc:
            raise TransactionError("Backup", "E_BACKUP", str(exc), can_retry=True, can_restore=False) from exc

        # Stage 2: GPT Partitioning (Mode A only; Mode B strictly RO)
        emit_prog(2, 30, "Applying partition layout...")
        if plan["mode"] == "mode_a" and plan["gpt_writable"]:
            try:
                lun0_info = self.disk.lun_devices["lun0"]
                lun0_dev = Path(lun0_info["device"])
                lba_bytes = int(lun0_info.get("lba_bytes", layout.DEFAULT_LBA_BYTES))
                backup_off = int(lun0_info["backup_offset_bytes"])
                new_p, new_b = layout.build_repartitioned_gpt(
                    lun_blobs["lun0"]["primary"],
                    lun_blobs["lun0"]["backup"],
                    plan,
                    lba_bytes=lba_bytes,
                )
                layout.write_gpt_pair(
                    lun0_dev,
                    new_p,
                    new_b,
                    backup_offset_bytes=backup_off,
                    lba_bytes=lba_bytes,
                    confirm_tablet=self.disk.confirm_tablet,
                )
                emit_log("info", f"Mode A GPT updated: macos={plan['macos_gib']} GiB")
            except Exception as exc:
                raise TransactionError("Partition", "E_PARTITION", str(exc), can_retry=False, can_restore=True) from exc
        else:
            emit_log("info", "Mode B: GPT boundaries kept strictly read-only")
            if self.disk.confirm_tablet:
                lun0_dev = Path(self.disk.lun_devices["lun0"]["device"])
                layout.set_blockdev_rw(lun0_dev, True, confirm_tablet=True)

        # Stage 3: Download (optional hook)
        emit_prog(3, 45, "Fetching release & IPSW payloads...")
        download_meta = {}
        if self.download_hook is not None:
            try:
                def _dl_cb(done_b: int, total_b: int, mbps: float, eta_s: int) -> None:
                    pct = 45 + int(25 * (done_b / total_b)) if total_b > 0 else 55
                    emit_prog(3, min(70, pct), f"Downloading ({done_b // (1 << 20)} MiB)...", speed_mbps=mbps, eta_s=eta_s)

                download_meta = self.download_hook(plan, self.disk, _dl_cb)
            except Exception as exc:
                raise TransactionError("Download", "E_NET", str(exc), can_retry=True, can_restore=True) from exc

        # Stage 4: Two-stage Assemble (optional hook for M4)
        emit_prog(4, 72, "Staging APFS Volume Group & UniXNU ESP...")
        assemble_meta = {}
        if self.stage_hook is not None:
            try:
                def _asm_cb(sub_pct: int, msg: str) -> None:
                    emit_prog(4, 72 + int(18 * max(0, min(100, sub_pct)) / 100), msg)

                assemble_meta = self.stage_hook(plan, self.disk, _asm_cb)
            except Exception as exc:
                raise TransactionError("Assemble", "E_ASSEMBLE", str(exc), can_retry=True, can_restore=True) from exc

        # Stage 5: Self-signed combined boot_a + O_DIRECT slot A 0x7F
        emit_prog(5, 92, "Self-signing combined boot_a (RSA-4096) & marking slot A 0x7F...")
        try:
            key_path = identity.ensure_avb_key(self.disk.esp_root)
            work_dir = self.disk.work_dir or (self.disk.esp_root / "EFI/piano-installer/tmp")
            work_dir.mkdir(parents=True, exist_ok=True)
            signed_out = work_dir / "boot_a-signed.img"
            if not (self.disk.selector_bin and self.disk.uefi_boot):
                raise TransactionError(
                    "Bootloader", "E_INPUT", "selector_bin and uefi_boot paths are required", can_retry=False
                )
            sign_res = boot_slot.build_and_sign_boot_a(
                stock_boot_a=self.disk.partition_devices["boot_a"],
                selector_bin=self.disk.selector_bin,
                uefi_boot=self.disk.uefi_boot,
                key_path=key_path,
                out_signed=signed_out,
            )
            rb_sha = boot_slot.write_partition_verified(
                signed_out,
                self.disk.partition_devices["boot_a"],
                confirm_tablet=self.disk.confirm_tablet,
            )
            lun4_key = "lun4" if "lun4" in self.disk.lun_devices else "lun0"
            lun4_info = self.disk.lun_devices[lun4_key]
            slot_res = boot_slot.mark_slot_a_active_successful(
                Path(lun4_info["device"]),
                lba_bytes=int(lun4_info.get("lba_bytes", layout.DEFAULT_LBA_BYTES)),
                confirm_tablet=self.disk.confirm_tablet,
            )
            emit_log("info", f"boot_a written & verified ({rb_sha[:16]}), slot A={slot_res['attr_byte']}")
        except TransactionError:
            raise
        except Exception as exc:
            raise TransactionError("Bootloader", "E_BOOT_SLOT", str(exc), can_retry=True, can_restore=True) from exc

        emit_prog(5, 100, "Installation complete.")
        return {
            "status": "ok",
            "plan": plan,
            "backup": backup_res,
            "download": download_meta,
            "assemble": assemble_meta,
            "boot_a": sign_res,
            "slot": slot_res,
        }

    def execute_restore_android(
        self,
        *,
        confirm: bool = False,
        progress_cb: Callable[[dict], None] | None = None,
        log_cb: Callable[[str, str], None] | None = None,
    ) -> dict:
        if not confirm:
            raise TransactionError("Restore", "E_CONFIRM", "restore_android requires explicit confirm=True")
        if self.disk.dry_run:
            return {"dry_run": True, "restored": True}
        if progress_cb is not None:
            progress_cb({
                "event": "progress",
                "stage": "Bootloader",
                "stage_index": 5,
                "pct": 50,
                "speed_mbps": 0.0,
                "eta_s": 5,
                "message": "Restoring stock boot partitions, GPTs, and sdam@7100...",
            })
        try:
            res = boot_slot.restore_android(
                self.disk.esp_root,
                partition_targets=self.disk.partition_devices,
                lun_targets=self.disk.lun_devices,
                sdam_nvmem=self.disk.sdam_nvmem,
                confirm_tablet=self.disk.confirm_tablet,
            )
            if log_cb is not None:
                log_cb("info", "Restored stock boot_a, 6 LUN GPTs, and cleared sdam@7100")
            if progress_cb is not None:
                progress_cb({
                    "event": "progress",
                    "stage": "Bootloader",
                    "stage_index": 5,
                    "pct": 100,
                    "speed_mbps": 0.0,
                    "eta_s": 0,
                    "message": "Stock Android boot restored.",
                })
            return res
        except Exception as exc:
            raise TransactionError("Restore", "E_RESTORE", str(exc), can_retry=True, can_restore=False) from exc
