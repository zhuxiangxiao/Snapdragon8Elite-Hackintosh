#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Dual-mode UFS LUN0 GPT planner, preflight gate, and ESP protection guardrails."""
from __future__ import annotations

import importlib.util
import os
import shutil
import stat
import struct
import subprocess
import uuid
import zlib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
GPT_LAYOUT_PATH = REPO_ROOT / "tooling" / "linux" / "gpt-layout.py"


def _load_gpt_layout():
    spec = importlib.util.spec_from_file_location("piano_gpt_layout_shared", GPT_LAYOUT_PATH)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


_gpt_mod = _load_gpt_layout()

DEFAULT_LBA_BYTES = _gpt_mod.DEFAULT_LBA_BYTES  # 4096
GIB_BYTES = _gpt_mod.GIB_BYTES
MIB_BYTES = 1 << 20
ALIGN_BYTES = 1 << 20  # 1 MiB alignment

EFI_SYSTEM_GUID = _gpt_mod.EFI_SYSTEM_GUID
LINUX_FS_GUID = _gpt_mod.LINUX_FS_GUID
MICROSOFT_BASIC_DATA_GUID = _gpt_mod.MICROSOFT_BASIC_DATA_GUID
MICROSOFT_RESERVED_GUID = _gpt_mod.MICROSOFT_RESERVED_GUID
WINDOWS_RECOVERY_GUID = _gpt_mod.WINDOWS_RECOVERY_GUID
WINDOWS_TYPE_GUIDS = _gpt_mod.WINDOWS_TYPE_GUIDS
FORBIDDEN_EXACT = _gpt_mod.FORBIDDEN_EXACT
FORBIDDEN_PREFIXES = _gpt_mod.FORBIDDEN_PREFIXES
APFS_TYPE_GUID = "7C3457EF-0000-11AA-AA11-00306543ECAC"

is_protected_partition = _gpt_mod.is_protected_partition
parse_gpt_bytes = _gpt_mod.parse_gpt_bytes
read_gpt = _gpt_mod.read_gpt
detect_multiboot_partitions = _gpt_mod.detect_multiboot_partitions

MACOS_ESP_DEFAULT_MIB = 1024  # 1 GiB
MACOS_MIN_GIB = 40
LINUX_ROOTFS_MIN_GIB = 60
LINUX_DATA_MIN_GIB = 8
MIN_USERDATA_GIB_HYBRID = 16
MIN_USERDATA_GIB_PURE = 1
MIN_BATTERY_PCT = 30

PROTECTED_ESP_DIRS = ("EFI/Microsoft", "EFI/ubuntu", "EFI/debian", "EFI/systemd", "loader")
ALLOWED_ESP_PREFIXES = ("efi/unixnu", "efi/piano-installer")

PRESET_ALIASES = {
    "macos_hyperos": "macos_hyperos",
    "macos + hyperos": "macos_hyperos",
    "macos_hyperos_linux": "macos_hyperos_linux",
    "macos + hyperos + linux": "macos_hyperos_linux",
    "pure_macos": "pure_macos",
    "pure macos": "pure_macos",
    "纯 macos": "pure_macos",
}

CUSTOM_PART_NAMES = frozenset({
    "macos", "esp", "macos_esp", "sunuefi_esp", "efi",
    "linux_rootfs", "linux_data", "sunuefi_root",
    "windows", "win", "win11", "win10", "winpe", "winre", "msr",
})


class LayoutError(RuntimeError):
    """Base error for fail-closed partition or ESP layout planning."""


class PreflightError(LayoutError):
    """Raised when device slot, bootloader lock, or power preflight fails."""


class ProtectedPartitionError(LayoutError):
    """Raised when an operation attempts to touch a protected partition or ESP path."""


class InsufficientEspSpaceError(LayoutError):
    """Raised when Mode B ESP cannot hold core boot + runtime firmware + backup."""


def normalize_preset(preset: str) -> str:
    key = preset.strip().lower()
    if key not in PRESET_ALIASES:
        raise LayoutError(f"unsupported layout preset: {preset!r}")
    return PRESET_ALIASES[key]


def guid_to_mixed_endian(guid_str: str) -> bytes:
    return uuid.UUID(guid_str).bytes_le


def align_up_lba(lba: int, align_lbas: int) -> int:
    return ((lba + align_lbas - 1) // align_lbas) * align_lbas


def align_down_lba(lba: int, align_lbas: int) -> int:
    return (lba // align_lbas) * align_lbas


def check_preflight(
    *,
    current_slot: str,
    unlocked: bool | str,
    battery_pct: int,
    ac_online: bool,
) -> dict:
    """Validate slot A, unlocked bootloader, and >=30% battery (or AC connected)."""
    slot_norm = str(current_slot or "").strip().lstrip("_").lower()
    if isinstance(unlocked, bool):
        unlocked_ok = unlocked
    else:
        unlocked_ok = str(unlocked or "").strip().lower() in ("yes", "true", "1", "orange", "unlocked")

    reasons: list[str] = []
    if slot_norm != "a":
        reasons.append(f"current-slot={slot_norm or 'unknown'} (must be 'a')")
    if not unlocked_ok:
        reasons.append("bootloader unlocked != yes")
    if not ac_online and (battery_pct is None or battery_pct < MIN_BATTERY_PCT):
        reasons.append(f"battery={battery_pct}% (< {MIN_BATTERY_PCT}% without AC)")

    return {
        "ok": len(reasons) == 0,
        "slot": slot_norm,
        "unlocked": unlocked_ok,
        "battery_pct": battery_pct,
        "ac_online": bool(ac_online),
        "reasons": reasons,
    }


def require_preflight(**kwargs) -> dict:
    res = check_preflight(**kwargs)
    if not res["ok"]:
        raise PreflightError("; ".join(res["reasons"]))
    return res


def is_windows_partition(part: dict) -> bool:
    low = part["name"].strip().lower()
    tguid = part["type_guid"].upper()
    if tguid in WINDOWS_TYPE_GUIDS:
        return True
    if tguid == MICROSOFT_BASIC_DATA_GUID and (low == "windows" or low.startswith("win")):
        return True
    return low in ("windows", "win", "win11", "win10", "winpe", "winre", "msr") or low.startswith("win")


def detect_layout_mode(gpt: dict) -> tuple[str, list[str]]:
    """Return ('mode_a' | 'mode_b', reasons).

    Any Windows partition or custom macOS / ESP / Linux partition locks Mode B (RO GPT).
    """
    reasons: list[str] = []
    for p in gpt["partitions"]:
        low = p["name"].strip().lower()
        tguid = p["type_guid"].upper()
        if is_windows_partition(p):
            reasons.append(f"windows partition detected: #{p['number']} {p['name']!r}")
        elif low in CUSTOM_PART_NAMES:
            reasons.append(f"custom partition detected: #{p['number']} {p['name']!r}")
        elif tguid == EFI_SYSTEM_GUID:
            reasons.append(f"EFI System Partition detected: #{p['number']} {p['name']!r}")
        elif tguid == APFS_TYPE_GUID:
            reasons.append(f"APFS partition detected: #{p['number']} {p['name']!r}")
    if reasons:
        return "mode_b", reasons
    return "mode_a", ["clean stock GPT (no windows or custom OS partitions)"]


def plan_esp_budget(
    *,
    mode: str,
    esp_free_bytes: int | None,
    esp_total_bytes: int | None = None,
    keep_prev: bool = True,
    self_image: bool = True,
    core_boot_bytes: int = 72 << 20,
    runtime_firmware_bytes: int = 16 << 20,
    raw_backup_bytes: int = 196 << 20,
    zstd_backup_bytes: int = 96 << 20,
    prev_bytes: int = 64 << 20,
    self_image_bytes: int = 96 << 20,
) -> dict:
    """Plan ESP usage, enabling zstd backups and graceful feature degradation in Mode B."""
    compress_backup = mode == "mode_b"
    backup_bytes = zstd_backup_bytes if compress_backup else raw_backup_bytes
    core_required = core_boot_bytes + runtime_firmware_bytes + backup_bytes

    eff_keep_prev = bool(keep_prev)
    eff_self_image = bool(self_image)
    dropped: list[str] = []

    if esp_free_bytes is not None:
        if esp_free_bytes < core_required:
            # Even if Mode A somehow gave a tiny ESP or Mode B has a small existing ESP,
            # try zstd backup first if not already enabled; otherwise fail closed.
            if not compress_backup and esp_free_bytes >= (core_boot_bytes + runtime_firmware_bytes + zstd_backup_bytes):
                compress_backup = True
                backup_bytes = zstd_backup_bytes
                core_required = core_boot_bytes + runtime_firmware_bytes + backup_bytes
            else:
                raise InsufficientEspSpaceError(
                    f"ESP free space {esp_free_bytes} B is below required minimum {core_required} B "
                    f"(core_boot={core_boot_bytes} + firmware={runtime_firmware_bytes} + backup={backup_bytes})"
                )

        remaining = esp_free_bytes - core_required
        if eff_keep_prev:
            if remaining >= prev_bytes:
                remaining -= prev_bytes
            else:
                eff_keep_prev = False
                dropped.append("--keep-prev")
        if eff_self_image:
            if remaining >= self_image_bytes:
                remaining -= self_image_bytes
            else:
                eff_self_image = False
                dropped.append("piano-self-image")

    estimated_total = (
        core_required
        + (prev_bytes if eff_keep_prev else 0)
        + (self_image_bytes if eff_self_image else 0)
    )
    return {
        "backup_compression": "zstd" if compress_backup else "none",
        "keep_prev": eff_keep_prev,
        "self_image": eff_self_image,
        "dropped_features": dropped,
        "core_required_bytes": core_required,
        "estimated_total_bytes": estimated_total,
        "esp_free_bytes": esp_free_bytes,
        "esp_total_bytes": esp_total_bytes,
    }


def _check_no_overlap(partitions: list[dict], first_usable: int, last_usable: int) -> None:
    ordered = sorted(partitions, key=lambda p: (p["first_lba"], p["last_lba"]))
    prev = None
    for p in ordered:
        if p["first_lba"] > p["last_lba"]:
            raise LayoutError(f"partition {p['name']!r} has inverted LBAs {p['first_lba']}..{p['last_lba']}")
        if p["first_lba"] < first_usable or p["last_lba"] > last_usable:
            raise LayoutError(
                f"partition {p['name']!r} ({p['first_lba']}..{p['last_lba']}) "
                f"exceeds usable range {first_usable}..{last_usable}"
            )
        if prev is not None and p["first_lba"] <= prev["last_lba"]:
            raise LayoutError(
                f"partition overlap between {prev['name']!r} (..{prev['last_lba']}) "
                f"and {p['name']!r} ({p['first_lba']}..)"
            )
        prev = p


def plan_layout(
    gpt: dict,
    *,
    preset: str = "macos_hyperos",
    macos_gib: int | None = None,
    linux_rootfs_gib: int | None = None,
    linux_data_gib: int | None = None,
    macos_esp_mib: int = MACOS_ESP_DEFAULT_MIB,
    esp_free_bytes: int | None = None,
    esp_total_bytes: int | None = None,
    keep_prev: bool = True,
    self_image: bool = True,
) -> dict:
    """Plan Mode A (clean repartition) or Mode B (read-only GPT reuse) layout."""
    lba_bytes = gpt["lba_bytes"]
    if lba_bytes != DEFAULT_LBA_BYTES:
        raise LayoutError(f"piano UFS LUN0 requires 4096-byte sectors (got {lba_bytes})")

    preset_norm = normalize_preset(preset)
    mode, mode_reasons = detect_layout_mode(gpt)
    parts = gpt["partitions"]
    first_usable = gpt["first_usable_lba"]
    last_usable = gpt["last_usable_lba"]
    _check_no_overlap(parts, first_usable, last_usable)

    protected = [
        {
            "number": p["number"],
            "name": p["name"],
            "first_lba": p["first_lba"],
            "last_lba": p["last_lba"],
            "type_guid": p["type_guid"],
            "reason": p["protected_reason"],
        }
        for p in parts
        if p["protected"]
    ]

    if mode == "mode_b":
        roles = detect_multiboot_partitions(gpt)
        esp_part = roles.get("esp")
        if esp_part is None:
            raise LayoutError("Mode B requires an existing ESP (macos_esp/esp/sunuefi_esp/EFI GUID)")
        macos_part = next((p for p in parts if p["name"].strip().lower() == "macos"), None)
        if macos_part is None:
            raise LayoutError("Mode B requires an existing 'macos' partition (>= 40 GiB)")
        macos_actual_gib = macos_part["size_bytes"] // GIB_BYTES
        if macos_actual_gib < MACOS_MIN_GIB:
            raise LayoutError(
                f"existing 'macos' partition is {macos_actual_gib} GiB (< {MACOS_MIN_GIB} GiB minimum)"
            )
        if esp_total_bytes is None:
            esp_total_bytes = esp_part["size_bytes"]
        if esp_free_bytes is None:
            esp_free_bytes = esp_part["size_bytes"]

        esp_budget = plan_esp_budget(
            mode="mode_b",
            esp_free_bytes=esp_free_bytes,
            esp_total_bytes=esp_total_bytes,
            keep_prev=keep_prev,
            self_image=self_image,
        )
        return {
            "mode": "mode_b",
            "mode_reasons": mode_reasons,
            "preset": preset_norm,
            "gpt_writable": False,
            "lba_bytes": lba_bytes,
            "total_blocks": gpt["total_blocks"],
            "total_bytes": gpt["total_bytes"],
            "esp_partition": esp_part,
            "macos_partition": {
                "number": macos_part["number"],
                "name": macos_part["name"],
                "first_lba": macos_part["first_lba"],
                "last_lba": macos_part["last_lba"],
                "size_bytes": macos_part["size_bytes"],
                "size_gib": macos_actual_gib,
            },
            "new_partitions": [],
            "userdata_shrink": None,
            "protected_partitions": protected,
            "protected_esp_dirs": list(PROTECTED_ESP_DIRS),
            "esp_budget": esp_budget,
            "macos_min_gib": MACOS_MIN_GIB,
            "macos_max_gib": macos_actual_gib,
            "macos_gib": macos_actual_gib,
        }

    # Mode A: clean stock GPT -> shrink userdata tail
    userdata = next((p for p in parts if p["name"].strip().lower() == "userdata"), None)
    if userdata is None:
        raise LayoutError("Mode A requires a stock 'userdata' partition on LUN0")
    after_userdata = [p for p in parts if p["first_lba"] > userdata["last_lba"]]
    if after_userdata:
        raise LayoutError(
            f"Mode A refused: partitions exist after 'userdata' ({[p['name'] for p in after_userdata]})"
        )

    align_lbas = ALIGN_BYTES // lba_bytes
    gib_lbas = GIB_BYTES // lba_bytes
    esp_lbas = (macos_esp_mib * MIB_BYTES) // lba_bytes
    if macos_esp_mib < 256 or (macos_esp_mib * MIB_BYTES) % lba_bytes != 0:
        raise LayoutError(f"invalid macos_esp_mib={macos_esp_mib}")

    min_ud_gib = MIN_USERDATA_GIB_PURE if preset_norm == "pure_macos" else MIN_USERDATA_GIB_HYBRID
    min_ud_lbas = min_ud_gib * gib_lbas
    tail_end = align_down_lba(last_usable + 1, align_lbas) - 1
    reclaimable_first = align_up_lba(userdata["first_lba"] + min_ud_lbas, align_lbas)
    if reclaimable_first >= tail_end:
        raise LayoutError("insufficient space in 'userdata' for repartitioning")
    reclaimable_lbas = tail_end - reclaimable_first + 1

    linux_root_gib = 0
    linux_data_g = 0
    overhead_lbas = esp_lbas
    if preset_norm == "macos_hyperos_linux":
        linux_root_gib = LINUX_ROOTFS_MIN_GIB if linux_rootfs_gib is None else int(linux_rootfs_gib)
        if linux_root_gib < LINUX_ROOTFS_MIN_GIB:
            raise LayoutError(
                f"linux_rootfs must be >= {LINUX_ROOTFS_MIN_GIB} GiB (got {linux_root_gib})"
            )
        linux_data_g = LINUX_DATA_MIN_GIB if linux_data_gib is None else int(linux_data_gib)
        if linux_data_g < 1:
            raise LayoutError(f"linux_data must be >= 1 GiB (got {linux_data_g})")
        overhead_lbas += (linux_root_gib + linux_data_g) * gib_lbas

    if reclaimable_lbas <= overhead_lbas:
        raise LayoutError("insufficient reclaimable space for ESP / Linux overhead")
    max_macos_gib = (reclaimable_lbas - overhead_lbas) // gib_lbas
    if max_macos_gib < MACOS_MIN_GIB:
        raise LayoutError(
            f"maximum available macos capacity {max_macos_gib} GiB is below {MACOS_MIN_GIB} GiB minimum"
        )

    if macos_gib is None:
        if preset_norm == "pure_macos":
            chosen_macos_gib = max_macos_gib
        else:
            chosen_macos_gib = min(max_macos_gib, max(64, max_macos_gib // 2))
            if chosen_macos_gib < MACOS_MIN_GIB:
                chosen_macos_gib = MACOS_MIN_GIB
    else:
        chosen_macos_gib = int(macos_gib)
        if chosen_macos_gib < MACOS_MIN_GIB:
            raise LayoutError(f"macos partition must be >= {MACOS_MIN_GIB} GiB (got {chosen_macos_gib})")
        if chosen_macos_gib > max_macos_gib:
            raise LayoutError(
                f"requested macos={chosen_macos_gib} GiB exceeds safe maximum {max_macos_gib} GiB"
            )

    macos_lbas = chosen_macos_gib * gib_lbas
    linux_root_lbas = linux_root_gib * gib_lbas
    linux_data_lbas = linux_data_g * gib_lbas

    if preset_norm == "pure_macos":
        # Give macOS maximum safe capacity while shrinking userdata to its minimal floor
        ud_new_last = reclaimable_first - 1
        esp_first = reclaimable_first
        esp_last = esp_first + esp_lbas - 1
        macos_first = esp_last + 1
        macos_last = tail_end
        new_parts = [
            {
                "name": "macos_esp",
                "type_guid": EFI_SYSTEM_GUID,
                "first_lba": esp_first,
                "last_lba": esp_last,
                "blocks": esp_lbas,
                "size_bytes": esp_lbas * lba_bytes,
                "size_mib": macos_esp_mib,
            },
            {
                "name": "macos",
                "type_guid": APFS_TYPE_GUID,
                "first_lba": macos_first,
                "last_lba": macos_last,
                "blocks": macos_last - macos_first + 1,
                "size_bytes": (macos_last - macos_first + 1) * lba_bytes,
                "size_gib": (macos_last - macos_first + 1) * lba_bytes // GIB_BYTES,
            },
        ]
    else:
        total_carve_lbas = esp_lbas + macos_lbas + linux_root_lbas + linux_data_lbas
        carve_start = align_down_lba(tail_end + 1 - total_carve_lbas, align_lbas)
        ud_new_last = carve_start - 1
        if ud_new_last - userdata["first_lba"] + 1 < min_ud_lbas:
            raise LayoutError("userdata shrink violated minimum Android floor")

        cur = carve_start
        esp_first, esp_last = cur, cur + esp_lbas - 1
        cur = esp_last + 1
        macos_first, macos_last = cur, cur + macos_lbas - 1
        cur = macos_last + 1
        new_parts = [
            {
                "name": "macos_esp",
                "type_guid": EFI_SYSTEM_GUID,
                "first_lba": esp_first,
                "last_lba": esp_last,
                "blocks": esp_lbas,
                "size_bytes": esp_lbas * lba_bytes,
                "size_mib": macos_esp_mib,
            },
            {
                "name": "macos",
                "type_guid": APFS_TYPE_GUID,
                "first_lba": macos_first,
                "last_lba": macos_last,
                "blocks": macos_lbas,
                "size_bytes": macos_lbas * lba_bytes,
                "size_gib": chosen_macos_gib,
            },
        ]
        if preset_norm == "macos_hyperos_linux":
            lroot_first, lroot_last = cur, cur + linux_root_lbas - 1
            cur = lroot_last + 1
            ldata_first, ldata_last = cur, tail_end
            new_parts.extend([
                {
                    "name": "linux_rootfs",
                    "type_guid": LINUX_FS_GUID,
                    "first_lba": lroot_first,
                    "last_lba": lroot_last,
                    "blocks": linux_root_lbas,
                    "size_bytes": linux_root_lbas * lba_bytes,
                    "size_gib": linux_root_gib,
                },
                {
                    "name": "linux_data",
                    "type_guid": LINUX_FS_GUID,
                    "first_lba": ldata_first,
                    "last_lba": ldata_last,
                    "blocks": ldata_last - ldata_first + 1,
                    "size_bytes": (ldata_last - ldata_first + 1) * lba_bytes,
                    "size_gib": (ldata_last - ldata_first + 1) * lba_bytes // GIB_BYTES,
                },
            ])

    # Validate resulting partition map for zero overlap
    simulated = []
    next_num = max(p["number"] for p in parts) + 1
    for p in parts:
        cp = dict(p)
        if cp["number"] == userdata["number"]:
            cp["last_lba"] = ud_new_last
            cp["blocks"] = ud_new_last - cp["first_lba"] + 1
            cp["size_bytes"] = cp["blocks"] * lba_bytes
        simulated.append(cp)
    for np in new_parts:
        np["number"] = next_num
        next_num += 1
        simulated.append(np)
    _check_no_overlap(simulated, first_usable, last_usable)

    esp_bytes_total = esp_lbas * lba_bytes
    eff_esp_free = esp_bytes_total if esp_free_bytes is None else esp_free_bytes
    esp_budget = plan_esp_budget(
        mode="mode_a",
        esp_free_bytes=eff_esp_free,
        esp_total_bytes=esp_bytes_total,
        keep_prev=keep_prev,
        self_image=self_image,
    )

    return {
        "mode": "mode_a",
        "mode_reasons": mode_reasons,
        "preset": preset_norm,
        "gpt_writable": True,
        "lba_bytes": lba_bytes,
        "total_blocks": gpt["total_blocks"],
        "total_bytes": gpt["total_bytes"],
        "userdata_shrink": {
            "number": userdata["number"],
            "name": userdata["name"],
            "first_lba": userdata["first_lba"],
            "old_last_lba": userdata["last_lba"],
            "new_last_lba": ud_new_last,
            "new_size_bytes": (ud_new_last - userdata["first_lba"] + 1) * lba_bytes,
        },
        "new_partitions": new_parts,
        "esp_partition": new_parts[0],
        "macos_partition": new_parts[1],
        "protected_partitions": protected,
        "protected_esp_dirs": list(PROTECTED_ESP_DIRS),
        "esp_budget": esp_budget,
        "macos_min_gib": MACOS_MIN_GIB,
        "macos_max_gib": max_macos_gib,
        "macos_gib": new_parts[1]["size_gib"],
        "linux_rootfs_gib": linux_root_gib,
    }


def _recompute_gpt_header_crc(hdr: bytearray, hdr_size: int) -> None:
    struct.pack_into("<I", hdr, 16, 0)
    crc = zlib.crc32(hdr[:hdr_size]) & 0xFFFFFFFF
    struct.pack_into("<I", hdr, 16, crc)


def build_repartitioned_gpt(
    primary_bytes: bytes,
    backup_bytes: bytes,
    plan: dict,
    *,
    lba_bytes: int = DEFAULT_LBA_BYTES,
) -> tuple[bytes, bytes]:
    """Apply a Mode A plan to primary + backup GPT binary blobs and recompute CRCs."""
    if plan.get("mode") != "mode_a" or not plan.get("gpt_writable"):
        raise ProtectedPartitionError("REFUSED: GPT mutation forbidden in Mode B (read-only GPT lock)")

    # Validate incoming primary header & entries
    parsed_primary = parse_gpt_bytes(primary_bytes, lba_bytes=lba_bytes)
    p_hdr_off = lba_bytes
    p_hdr = bytearray(primary_bytes[p_hdr_off:p_hdr_off + lba_bytes])
    hdr_size = struct.unpack_from("<I", p_hdr, 12)[0]
    current_lba, backup_lba, first_usable, last_usable = struct.unpack_from("<QQQQ", p_hdr, 24)
    p_entries_lba, num_entries, entry_size, _ = struct.unpack_from("<QIII", p_hdr, 72)

    table_len = num_entries * entry_size
    p_table_off = p_entries_lba * lba_bytes
    entries = bytearray(primary_bytes[p_table_off:p_table_off + table_len])

    # Validate backup header sits at the end of backup_bytes and entries precede it
    if len(backup_bytes) < table_len + lba_bytes:
        raise LayoutError("backup GPT blob truncated")
    b_hdr_off = len(backup_bytes) - lba_bytes
    b_hdr = bytearray(backup_bytes[b_hdr_off:b_hdr_off + lba_bytes])
    if b_hdr[:8] != b"EFI PART":
        raise LayoutError("backup GPT missing EFI PART signature")
    b_hdr_size = struct.unpack_from("<I", b_hdr, 12)[0]
    b_current_lba = struct.unpack_from("<Q", b_hdr, 24)[0]
    b_entries_lba, b_num_entries, b_entry_size, b_entries_crc = struct.unpack_from("<QIII", b_hdr, 72)
    if (b_num_entries, b_entry_size) != (num_entries, entry_size):
        raise LayoutError("primary and backup GPT table geometry disagree")
    if b_entries_lba >= b_current_lba:
        raise LayoutError("backup GPT entry table LBA must precede backup header LBA")
    b_table_off = b_hdr_off - (b_current_lba - b_entries_lba) * lba_bytes
    if b_table_off < 0 or b_table_off + table_len > b_hdr_off:
        raise LayoutError("backup GPT entry table offset invalid")
    if backup_bytes[b_table_off:b_table_off + table_len] != bytes(entries):
        raise LayoutError("primary and backup GPT partition tables disagree before repartition")
    if (zlib.crc32(entries) & 0xFFFFFFFF) != b_entries_crc:
        raise LayoutError("backup GPT entry table CRC32 mismatch")

    # Apply userdata shrink
    ud = plan["userdata_shrink"]
    ud_idx = ud["number"] - 1
    ud_off = ud_idx * entry_size
    struct.pack_into("<Q", entries, ud_off + 40, ud["new_last_lba"])

    # Ensure target slots for new partitions are currently empty
    for np in plan["new_partitions"]:
        idx = np["number"] - 1
        if idx >= num_entries:
            raise LayoutError(f"partition slot #{np['number']} exceeds GPT entry count {num_entries}")
        off = idx * entry_size
        if any(entries[off:off + entry_size]):
            raise LayoutError(f"GPT slot #{np['number']} is unexpectedly non-empty")
        name_bytes = np["name"].encode("utf-16-le")
        if len(name_bytes) > 72:
            raise LayoutError(f"partition name {np['name']!r} exceeds 36 UTF-16 code units")
        entry = bytearray(entry_size)
        entry[0:16] = guid_to_mixed_endian(np["type_guid"])
        entry[16:32] = uuid.uuid4().bytes_le
        struct.pack_into("<QQQ", entry, 32, np["first_lba"], np["last_lba"], 0)
        entry[56:56 + len(name_bytes)] = name_bytes
        entries[off:off + entry_size] = entry

    new_entries_crc = zlib.crc32(entries) & 0xFFFFFFFF

    new_primary = bytearray(primary_bytes)
    new_primary[p_table_off:p_table_off + table_len] = entries
    struct.pack_into("<I", p_hdr, 88, new_entries_crc)
    _recompute_gpt_header_crc(p_hdr, hdr_size)
    new_primary[p_hdr_off:p_hdr_off + lba_bytes] = p_hdr

    new_backup = bytearray(backup_bytes)
    new_backup[b_table_off:b_table_off + table_len] = entries
    struct.pack_into("<I", b_hdr, 88, new_entries_crc)
    _recompute_gpt_header_crc(b_hdr, b_hdr_size)
    new_backup[b_hdr_off:b_hdr_off + lba_bytes] = b_hdr

    # Re-parse and verify zero overlap before returning
    reparsed = parse_gpt_bytes(bytes(new_primary), lba_bytes=lba_bytes)
    _check_no_overlap(reparsed["partitions"], reparsed["first_usable_lba"], reparsed["last_usable_lba"])
    if len(reparsed["partitions"]) != len(parsed_primary["partitions"]) + len(plan["new_partitions"]):
        raise LayoutError("repartitioned GPT partition count mismatch")

    return bytes(new_primary), bytes(new_backup)


def _is_block_device(path: Path) -> bool:
    if str(path).startswith("/dev/"):
        return True
    try:
        return stat.S_ISBLK(path.stat().st_mode)
    except OSError:
        return False


def _write_all(fd: int, data: bytes) -> None:
    view = memoryview(data)
    written = 0
    while written < len(data):
        n = os.write(fd, view[written:])
        if n <= 0:
            raise LayoutError(f"short write ({written}/{len(data)} bytes written)")
        written += n


def _read_exact(fd: int, count: int) -> bytes:
    chunks: list[bytes] = []
    remaining = count
    while remaining > 0:
        chunk = os.read(fd, remaining)
        if not chunk:
            raise LayoutError(f"unexpected EOF during read-back ({count - remaining}/{count} bytes)")
        chunks.append(chunk)
        remaining -= len(chunk)
    return b"".join(chunks)


def set_blockdev_rw(dev_path: Path, rw: bool, *, confirm_tablet: bool = False) -> None:
    """Toggle blockdev --setrw / --setro on real /dev/* block devices (no-op on image files)."""
    if not _is_block_device(dev_path):
        return
    if not confirm_tablet:
        raise ProtectedPartitionError(
            f"REFUSED: toggling blockdev RW/RO on {dev_path} requires explicit --confirm-tablet"
        )
    flag = "--setrw" if rw else "--setro"
    res = subprocess.run(["blockdev", flag, str(dev_path)], capture_output=True, text=True)
    if res.returncode != 0:
        raise LayoutError(f"blockdev {flag} {dev_path} failed: {(res.stderr or res.stdout).strip()}")


def reread_partition_table(dev_path: Path, *, confirm_tablet: bool = False) -> None:
    """Re-read kernel partition table on real /dev/* block devices (no-op on image files)."""
    if not _is_block_device(dev_path):
        return
    if not confirm_tablet:
        raise ProtectedPartitionError(
            f"REFUSED: rereading partition table on {dev_path} requires explicit --confirm-tablet"
        )
    res = subprocess.run(["blockdev", "--rereadpt", str(dev_path)], capture_output=True, text=True)
    if res.returncode != 0:
        partprobe = shutil.which("partprobe")
        if partprobe:
            res2 = subprocess.run([partprobe, str(dev_path)], capture_output=True, text=True)
            if res2.returncode == 0:
                return
        raise LayoutError(f"blockdev --rereadpt {dev_path} failed: {(res.stderr or res.stdout).strip()}")


def write_gpt_pair(
    disk_path: Path,
    new_primary: bytes,
    new_backup: bytes,
    *,
    backup_offset_bytes: int,
    lba_bytes: int = DEFAULT_LBA_BYTES,
    confirm_tablet: bool = False,
    trace: list[str] | None = None,
) -> None:
    """Write backup GPT BEFORE primary GPT, fsyncing each and verifying read-back."""
    is_blk = _is_block_device(disk_path)
    if is_blk and not confirm_tablet:
        raise ProtectedPartitionError(
            f"REFUSED: writing GPT to real block device {disk_path} requires explicit --confirm-tablet"
        )
    # Verify blobs parse cleanly before writing
    parse_gpt_bytes(new_primary, lba_bytes=lba_bytes)

    if is_blk:
        set_blockdev_rw(disk_path, True, confirm_tablet=confirm_tablet)

    fd = os.open(str(disk_path), os.O_RDWR)
    try:
        os.lseek(fd, backup_offset_bytes, os.SEEK_SET)
        _write_all(fd, new_backup)
        os.fsync(fd)
        if trace is not None:
            trace.append("write_backup")

        os.lseek(fd, 0, os.SEEK_SET)
        _write_all(fd, new_primary)
        os.fsync(fd)
        if trace is not None:
            trace.append("write_primary")

        # Read-back verification
        os.lseek(fd, 0, os.SEEK_SET)
        rb_primary = _read_exact(fd, len(new_primary))
        os.lseek(fd, backup_offset_bytes, os.SEEK_SET)
        rb_backup = _read_exact(fd, len(new_backup))
        if rb_primary != new_primary or rb_backup != new_backup:
            raise LayoutError("GPT read-back verification failed")
        parse_gpt_bytes(rb_primary, lba_bytes=lba_bytes)
    finally:
        os.close(fd)

    if is_blk:
        reread_partition_table(disk_path, confirm_tablet=confirm_tablet)


def assert_esp_write_allowed(esp_root: Path, rel_path: str | Path) -> Path:
    """Enforce ESP write sandbox: forbid EFI/Microsoft, ubuntu, debian, systemd, loader/."""
    esp_resolved = esp_root.resolve()
    rel = Path(rel_path)
    if rel.is_absolute():
        raise ProtectedPartitionError(f"ESP path must be relative: {rel_path}")
    target = (esp_resolved / rel).resolve()
    if not target.is_relative_to(esp_resolved):
        raise ProtectedPartitionError(f"ESP path traversal refused: {rel_path}")

    rel_posix = target.relative_to(esp_resolved).as_posix()
    low = rel_posix.lower()
    for pdir in PROTECTED_ESP_DIRS:
        p_low = pdir.lower()
        if low == p_low or low.startswith(p_low + "/"):
            raise ProtectedPartitionError(f"REFUSED: {rel_posix} is inside protected ESP directory {pdir}")
    if not any(low == pref or low.startswith(pref + "/") for pref in ALLOWED_ESP_PREFIXES):
        raise ProtectedPartitionError(
            f"REFUSED: {rel_posix} is outside allowed installer/UniXNU ESP directories"
        )
    return target
