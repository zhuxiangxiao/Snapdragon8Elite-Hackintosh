#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host USB ACM client, preflight checker, dual-mode GPT planner, and boot_a CLI."""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

from . import boot_slot, identity, layout, transport


def cmd_acm(args: argparse.Namespace) -> int:
    chan = transport.AcmChannel.open_device(args.device)
    try:
        resp = chan.request({"cmd": args.acm_cmd})
        print(json.dumps(resp, indent=2))
        return 0 if resp.get("ok", True) else 1
    finally:
        chan.close()


def cmd_preflight(args: argparse.Namespace) -> int:
    res = layout.check_preflight(
        current_slot=args.slot,
        unlocked=args.unlocked,
        battery_pct=args.battery,
        ac_online=args.ac,
    )
    print(json.dumps(res, indent=2))
    return 0 if res["ok"] else 1


def cmd_plan(args: argparse.Namespace) -> int:
    gpt = layout.read_gpt(args.gpt_file, lba_bytes=args.lba_bytes)
    esp_free = (args.esp_free_mib << 20) if args.esp_free_mib is not None else None
    plan = layout.plan_layout(
        gpt,
        preset=args.preset,
        macos_gib=args.macos_gib,
        linux_rootfs_gib=args.linux_gib,
        macos_esp_mib=args.esp_mib,
        esp_free_bytes=esp_free,
        keep_prev=not args.no_keep_prev,
        self_image=not args.no_self_image,
    )
    print(json.dumps(plan, indent=2))
    return 0


def cmd_sign_boot(args: argparse.Namespace) -> int:
    key_path = args.key
    if key_path is None:
        if args.esp_mount is None:
            raise SystemExit("pass --key or --esp-mount")
        key_path = identity.ensure_avb_key(args.esp_mount)
    res = boot_slot.build_and_sign_boot_a(
        stock_boot_a=args.stock_boot,
        selector_bin=args.selector,
        uefi_boot=args.uefi_boot,
        key_path=key_path,
        out_signed=args.out,
    )
    print(json.dumps(res, indent=2))
    return 0


def cmd_mark_slot_a(args: argparse.Namespace) -> int:
    if args.dry_run:
        print(json.dumps({"dry_run": True, "lun": str(args.lun), "attr_byte": "0x7f"}))
        return 0
    res = boot_slot.mark_slot_a_active_successful(
        args.lun,
        lba_bytes=args.lba_bytes,
        confirm_tablet=args.confirm_tablet,
    )
    print(json.dumps(res, indent=2))
    return 0


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="subcmd", required=True)

    p_acm = sub.add_parser("acm", help="Query installer.img /dev/ttyGS0 ACM server")
    p_acm.add_argument("--device", default="/dev/ttyACM0")
    p_acm.add_argument(
        "acm_cmd",
        choices=("ping", "device_info", "preflight", "extract_status", "net_status", "iomem_spans"),
    )
    p_acm.set_defaults(func=cmd_acm)

    p_pre = sub.add_parser("preflight", help="Verify slot A, unlock, and battery/AC preflight")
    p_pre.add_argument("--slot", required=True)
    p_pre.add_argument("--unlocked", required=True)
    p_pre.add_argument("--battery", type=int, required=True)
    p_pre.add_argument("--ac", action="store_true")
    p_pre.set_defaults(func=cmd_preflight)

    p_plan = sub.add_parser("plan", help="Run read-only Mode A / Mode B GPT layout planner")
    p_plan.add_argument("--gpt-file", type=Path, required=True)
    p_plan.add_argument("--lba-bytes", type=int, default=layout.DEFAULT_LBA_BYTES)
    p_plan.add_argument("--preset", default="macos_hyperos")
    p_plan.add_argument("--macos-gib", type=int, default=None)
    p_plan.add_argument("--linux-gib", type=int, default=None)
    p_plan.add_argument("--esp-mib", type=int, default=layout.MACOS_ESP_DEFAULT_MIB)
    p_plan.add_argument("--esp-free-mib", type=int, default=None)
    p_plan.add_argument("--no-keep-prev", action="store_true")
    p_plan.add_argument("--no-self-image", action="store_true")
    p_plan.set_defaults(func=cmd_plan)

    p_sign = sub.add_parser("sign-boot", help="Pack & self-sign combined boot_a with 95 MiB OTA gate")
    p_sign.add_argument("--stock-boot", type=Path, required=True)
    p_sign.add_argument("--selector", type=Path, required=True)
    p_sign.add_argument("--uefi-boot", type=Path, required=True)
    p_sign.add_argument("--key", type=Path, default=None)
    p_sign.add_argument("--esp-mount", type=Path, default=None)
    p_sign.add_argument("--out", type=Path, required=True)
    p_sign.set_defaults(func=cmd_sign_boot)

    p_slot = sub.add_parser("mark-slot-a", help="Mark boot_a attribute byte 0x7F in dual GPTs")
    p_slot.add_argument("--lun", type=Path, required=True)
    p_slot.add_argument("--lba-bytes", type=int, default=layout.DEFAULT_LBA_BYTES)
    p_slot.add_argument("--dry-run", action="store_true")
    p_slot.add_argument("--confirm-tablet", action="store_true")
    p_slot.set_defaults(func=cmd_mark_slot_a)

    return ap


def main(argv: list[str] | None = None) -> int:
    ap = build_parser()
    args = ap.parse_args(argv)
    try:
        return args.func(args)
    except (layout.LayoutError, boot_slot.BootSlotError, transport.TransportError) as exc:
        print(f"piano-installer: error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
