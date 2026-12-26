#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit & end-to-end simulation tests for Milestone M4:
tools/installer-pack, tooling/installer/patch_userland.py,
tooling/installer/stage_release.py, and tablet.py stage_hook integration.
"""
from __future__ import annotations

import hashlib
import importlib.machinery
import importlib.util
import json
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
import zlib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tooling.installer import (  # noqa: E402
    avbtool,
    boot_slot,
    identity,
    layout,
    patch_userland,
    stage_release,
    tablet,
)
from tools.tests.test_installer_boot_slot import (  # noqa: E402
    BOOT_PART,
    LBA,
    make_gpt_disk_image,
    make_synthetic_arm64_kernel,
    make_synthetic_selector,
    make_v4_boot_img,
)
from tools.tests.test_installer_layout import make_synthetic_disk  # noqa: E402


def _load_mod(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    if spec is None or spec.loader is None:
        loader = importlib.machinery.SourceFileLoader(name, str(path))
        spec = importlib.util.spec_from_loader(name, loader)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


sign4k = _load_mod("test_sign_macho_4k", REPO_ROOT / "tooling/k27/sign_macho_4k.py")
installer_pack = _load_mod("test_installer_pack", REPO_ROOT / "tools/installer-pack")
apfs_tools = _load_mod("test_apfs_add_volumes", REPO_ROOT / "tooling/apfs-tools/apfs-add-volumes.py")
kc_gates = _load_mod("test_check_kc_gates", REPO_ROOT / "tools/check-kc-gates.py")
boot_args_mod = _load_mod("test_boot_args", REPO_ROOT / "tooling/adt/boot_args.py")
nvv3_mod = _load_mod("test_nvv3", REPO_ROOT / "tooling/adt/nvv3.py")


def make_minimal_thin_macho(
    *,
    identifier: str = "com.example.test",
    entitlements: dict | None = None,
    cpusubtype: int = 0x80000002,
    code_bytes: bytes | None = None,
) -> tuple[bytes, str]:
    """Build a valid 64-bit little-endian Mach-O and 4K-sign it via sign_macho_4k."""
    hdr_size = 32
    seg_cmd_size = 72
    uuid_cmd_size = 24
    # Leave generous headerpad (>= 64 bytes) before __TEXT payload at 0x1000
    sizeofcmds = seg_cmd_size * 2 + uuid_cmd_size
    text_off = 0x1000
    payload = code_bytes or (b"\x00\x00\x80\xd2\xc0\x03\x5f\xd6" + b"\x1f\x20\x03\xd5" * 16)
    text_size = max(0x1000, ((len(payload) + 0xFFF) // 0x1000) * 0x1000)
    le_off = text_off + text_size
    le_size = 0x1000

    buf = bytearray(le_off + le_size)
    struct.pack_into(
        "<8I",
        buf,
        0,
        0xFEEDFACF,
        0x0100000C,
        cpusubtype,
        2,  # MH_EXECUTE
        3,  # ncmds
        sizeofcmds,
        0,
        0,
    )
    # __TEXT
    off = hdr_size
    struct.pack_into(
        "<II16s4Q4I",
        buf,
        off,
        0x19,
        seg_cmd_size,
        b"__TEXT".ljust(16, b"\x00"),
        0x100000000,
        text_off + text_size,
        0,
        le_off,
        5,
        5,
        0,
        0,
    )
    # __LINKEDIT
    off += seg_cmd_size
    struct.pack_into(
        "<II16s4Q4I",
        buf,
        off,
        0x19,
        seg_cmd_size,
        b"__LINKEDIT".ljust(16, b"\x00"),
        0x100000000 + le_off,
        0x4000,
        le_off,
        le_size,
        1,
        1,
        0,
        0,
    )
    # LC_UUID
    off += seg_cmd_size
    struct.pack_into("<II16s", buf, off, 0x1B, uuid_cmd_size, uuid.uuid4().bytes)
    buf[text_off : text_off + len(payload)] = payload
    return sign4k.sign_macho_4k(bytes(buf), identifier, entitlements=entitlements)


def make_fat_macho(slice2: bytes, slice12: bytes) -> bytes:
    """Assemble a CAFEBABE two-slice fat Mach-O (arm64e subtype 2 + arm64e.x1 subtype 12)."""
    off0 = 0x4000
    sz0 = len(slice2)
    off1 = ((off0 + sz0 + 0x3FFF) // 0x4000) * 0x4000
    sz1 = len(slice12)
    out = bytearray(off1 + sz1)
    struct.pack_into(">II", out, 0, 0xCAFEBABE, 2)
    struct.pack_into(">5I", out, 8, 0x0100000C, 0x80000002, off0, sz0, 14)
    struct.pack_into(">5I", out, 28, 0x0100000C, 0x8000000C, off1, sz1, 14)
    out[off0 : off0 + sz0] = slice2
    out[off1 : off1 + sz1] = slice12
    return bytes(out)


def make_synthetic_release_bundle(root: Path, *, repo: Path = REPO_ROOT) -> tuple[Path, str]:
    """Build a complete synthetic precompiled Release bundle via tools/installer-pack."""
    inputs = root / "pack-inputs"
    k273_tree = inputs / "k273-tree"
    (k273_tree / "out/k27").mkdir(parents=True)
    (k273_tree / "k27").mkdir(parents=True)
    (k273_tree / "scripts").mkdir(parents=True)
    (k273_tree / "configs").mkdir(parents=True)

    kernel_p = k273_tree / "out/k27/kernel-k273-0082-native.macho"
    kernel_p.write_bytes(b"\xcf\xfa\xed\xfe" + b"\x00" * 128)
    for rel_s in (
        "k27/kc-build273-piano.py",
        "scripts/kc-build.py",
        "scripts/fileset_kc.py",
        "scripts/kc_native.py",
    ):
        (k273_tree / rel_s).write_text("#!/usr/bin/env python3\n", encoding="utf-8")
    (k273_tree / "configs/kc-keep.txt").write_text("com.apple.driver.AppleKeyStore\n", encoding="utf-8")
    (k273_tree / "k27/segaddrs.json").write_text(
        json.dumps({"kexts_base": "@OUT@/native-kexts", "seg": "0x1000"}),
        encoding="utf-8",
    )

    nk_dir = inputs / "native-kexts"
    for kname in installer_pack.load_kext_list(repo):
        if kname in ("PianoUsbHostStack", "PianoUsbHostStackA2"):
            continue
        kd = nk_dir / kname
        kd.mkdir(parents=True)
        obj_p = kd / f"{kname}.o"
        obj_p.write_bytes(b"\xcf\xfa\xed\xfe" + b"\x00" * 64)
        (kd / "objects.json").write_text(json.dumps([str(obj_p)]), encoding="utf-8")

    fd_p = inputs / "piano-uefi-A-bundled.fd"
    fd_p.write_bytes(b"UEFIFD" + b"\x00" * 4096)
    uefi_boot_p = inputs / "UEFI_BOOT.img"
    uefi_boot_p.write_bytes(make_v4_boot_img(b"MZ" + b"\xAA" * (128 * 1024)))
    sel_p = inputs / "selector.bin"
    sel_p.write_bytes(make_synthetic_selector())

    # Precompiled 4K-signed userland
    metal_dir = inputs / "NativeAdrenoMetalV2.bundle"
    (metal_dir / "Contents/MacOS").mkdir(parents=True)
    metal_bin, metal_cd = make_minimal_thin_macho(identifier="org.unixnu.NativeAdrenoMetalV2")
    (metal_dir / "Contents/MacOS/NativeAdrenoMetalV2").write_bytes(metal_bin)
    (metal_dir / "Contents/Info.plist").write_bytes(plistlib.dumps({"CFBundleIdentifier": "org.unixnu.NativeAdrenoMetalV2"}))

    status_dir = inputs / "PianoStatus.app"
    (status_dir / "Contents/MacOS").mkdir(parents=True)
    st_bin, _ = make_minimal_thin_macho(identifier="com.unixnu.piano-status")
    (status_dir / "Contents/MacOS/PianoStatus").write_bytes(st_bin)
    (status_dir / "Contents/Info.plist").write_bytes(plistlib.dumps({"CFBundleIdentifier": "com.unixnu.piano-status"}))

    npu_dir = inputs / "cdsp-npu"
    npu_dir.mkdir(parents=True)
    for nm in ("piano-npud", "piano-aned", "libcdsprpc.dylib"):
        b, _ = make_minimal_thin_macho(identifier=f"com.piano.{nm}")
        (npu_dir / nm).write_bytes(b)

    cam_dir = inputs / "camera"
    host_bin, host_cd = make_minimal_thin_macho(identifier="com.unixnu.PianoCamera")
    ext_bin, ext_cd = make_minimal_thin_macho(identifier="com.unixnu.PianoCamera.Extension")
    cap_bin, cap_cd = make_minimal_thin_macho(identifier="com.unixnu.PianoCameraCapture")
    msx_bin, _ = make_minimal_thin_macho(
        identifier="com.unixnu.piano-camera-sysextd-mount",
        entitlements={"com.apple.private.bindfs-allow": True},
    )
    host_app = cam_dir / "PianoCamera.app"
    ext_app = host_app / "Contents/Library/SystemExtensions/com.unixnu.PianoCamera.Extension.systemextension"
    cap_app = cam_dir / "PianoCameraCapture.app"
    for p, content in (
        (host_app / "Contents/MacOS/PianoCamera", host_bin),
        (host_app / "Contents/Info.plist", plistlib.dumps({"CFBundleIdentifier": "com.unixnu.PianoCamera"})),
        (
            ext_app / "Contents/MacOS/com.unixnu.PianoCamera.Extension",
            ext_bin,
        ),
        (
            ext_app / "Contents/Info.plist",
            plistlib.dumps({
                "CFBundleIdentifier": "com.unixnu.PianoCamera.Extension",
                "CFBundleExecutable": "com.unixnu.PianoCamera.Extension",
                "CFBundleShortVersionString": "1.1",
                "CFBundleVersion": "2",
                "CMIOExtension": {"CMIOExtensionMachServiceName": "VAELT5D9YC.com.unixnu.PianoCamera.Extension.service"},
            }),
        ),
        (cap_app / "Contents/MacOS/PianoCameraCapture", cap_bin),
        (cap_app / "Contents/Info.plist", plistlib.dumps({"CFBundleIdentifier": "com.unixnu.PianoCameraCapture"})),
        (cam_dir / "libexec/piano-camera-sysextd-mount", msx_bin),
        (cam_dir / "libexec/piano-camera-sysextd-start", b"#!/bin/sh\nexit 0\n"),
        (cam_dir / "plists/com.unixnu.piano-camera-sysextd.plist", plistlib.dumps({"Label": "com.unixnu.piano-camera-sysextd"})),
    ):
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(content)

    bt_dir = inputs / "bt-helpers"
    for rel_b, ident in (
        ("lib/QcaBTType0.dylib", "com.unixnu.piano.bluetooth.Type0"),
        ("bin/BlueTool", "com.unixnu.piano.bluetooth.BlueTool"),
        ("helpers/piano-bt-runtime-mount", "com.unixnu.piano.bluetooth.mount"),
        ("helpers/piano-bt-probe", "com.unixnu.piano.bluetooth.probe"),
        ("helpers/piano-di-mount", "com.unixnu.piano.dynamic-island.mount"),
    ):
        p = bt_dir / rel_b
        p.parent.mkdir(parents=True, exist_ok=True)
        mb, _ = make_minimal_thin_macho(identifier=ident)
        p.write_bytes(mb)

    tools_dir = inputs / "userland-tools"
    (tools_dir / "bin").mkdir(parents=True)
    tool_bin, _ = make_minimal_thin_macho(identifier="com.unixnu.piano-custom-tool")
    (tools_dir / "bin/piano-custom-tool").write_bytes(tool_bin)

    out_bundle = root / "release-bundle"
    res = installer_pack.pack_release(
        repo=repo,
        out_dir=out_bundle,
        k273_tree=k273_tree,
        native_kexts_dir=nk_dir,
        metal_bundle=metal_dir,
        uefi_fd=fd_p,
        uefi_boot=uefi_boot_p,
        selector_bin=sel_p,
        status_app=status_dir,
        cdsp_npu_dir=npu_dir,
        camera_pkg=cam_dir,
        bt_helpers_dir=bt_dir,
        userland_tools_dir=tools_dir,
        allow_missing_built=False,
    )
    return out_bundle, metal_cd


def make_synthetic_273_adt(
    *,
    serial: str = "C02PIANO01",
    udid: bytes | None = None,
    boot_args_ram: str = "piano-gpu=2 piano-dpu-modes=120",
    touch_cal_bytes: bytes | None = None,
    nvram_bank: bytes | None = None,
) -> bytes:
    """Build a valid Mac17,11 27.3 ADT passing Gate 6A checks."""
    def prop(name: str, val: bytes, *, placeholder: bool = False) -> bytes:
        word = len(val) | (0x80000000 if placeholder else 0)
        pad = (-len(val)) % 4
        return name.encode("ascii").ljust(32, b"\x00") + struct.pack("<I", word) + val + b"\x00" * pad

    def node(props_list: list[bytes], children: list[bytes] = ()) -> bytes:
        return struct.pack("<II", len(props_list), len(children)) + b"".join(props_list) + b"".join(children)

    fixups = b"".join(
        s.encode("ascii") + b"\x00"
        for s in ("Storage,13b760,3e230194,000080d2", "PlistFile,bfe5c,e0090034,4f000014")
    )
    if nvram_bank is None:
        nvram_bank = nvv3_mod.build(mlb="C0200000000000001", rom=bytes.fromhex("021122334455"))
    chosen_props = [
        prop("name", b"chosen\x00"),
        prop("unique-device-id", udid or bytes.fromhex("11223344556677889900aabbccddeeff")),
        prop("text-fixups", fixups),
        prop("root-matching", b"<dict><key>IOProviderClass</key><string>IOMedia</string></dict>\x00"),
        prop("piano-boot-args-ram", boot_args_ram.encode("ascii") + b"\x00"),
        prop("darwinboot-memory-excluded", bytes(256), placeholder=True),
        prop("nvram-proxy-data", nvram_bank),
        prop("nvram-raw", struct.pack("<I", 0)),
    ]
    if touch_cal_bytes is not None:
        chosen_props.append(prop("piano-touch-calibration", touch_cal_bytes))
    chosen_n = node(chosen_props)
    defaults_n = node([
        prop("name", b"defaults\x00"),
        prop("no-effaceable-storage", struct.pack("<I", 1)),
    ])
    root_props = [
        prop("name", b"device-tree\x00"),
        prop("model", b"Mac17,11\x00"),
        prop("serial-number", serial.encode("ascii").ljust(32, b"\x00")),
    ]
    return node(root_props, [chosen_n, defaults_n])


def make_oss_gate_kc(*, pins: list[tuple[str, bytes]], extra_payload: bytes = b"") -> bytes:
    """Build a synthetic KC passing Gates 1, 2, 3 (OSS runtime pins), and 4 (29+ bundles)."""
    parts = [
        b"AppleKeyStore" * 24,
        b"NativeAdrenoMetalV2" * 5,
        b"NativeAdrenoMetalV2Device" * 2,
        b"piano_gpu_v2_ws" * 4,
        b"ArmDTPlatform\x00('options')\x00",
    ]
    bundles = sorted(kc_gates.MANDATORY_BUNDLES) + [f"Extra{i}" for i in range(16)]
    for b in bundles:
        parts.append(f"com.unixnu.driver.{b}".encode("ascii"))
    plist_doc = plistlib.dumps({
        "KMBuildVersion": "test",
        "_PrelinkInfoDictionary": [
            {
                "CFBundleIdentifier": "com.unixnu.driver.ARMPlatformStandIn",
                "IOKitPersonalities": {"AppleKeyStore": {}},
            }
        ],
    })
    parts.append(plist_doc)
    for rel_path, blob in pins:
        digest = hashlib.sha256(blob).digest()
        parts.append(
            struct.pack(
                "<8s88sII32s",
                b"PianoFw1",
                rel_path.encode("ascii").ljust(88, b"\x00"),
                len(blob),
                0,
                digest,
            )
        )
    if extra_payload:
        parts.append(extra_payload)
    return b"\x00".join(parts)


class _SimulatedStageBackend(stage_release.StageBackend):
    """Host-runnable backend executing real identity/boot_args/make-trust/deploy-esp/check-kc-gates."""

    def __init__(
        self,
        repo: Path,
        *,
        firmware_blobs: dict[str, bytes],
        metal_cdhash: str,
        kc_pins: list[tuple[str, bytes]] | None = None,
    ):
        super().__init__(repo)
        self.firmware_blobs = firmware_blobs
        self.metal_cdhash = metal_cdhash
        self.kc_pins = kc_pins if kc_pins is not None else [
            ("PianoA830/gen80000_sqe.fw", firmware_blobs["PianoA830/gen80000_sqe.fw"]),
            ("PianoTouch/novatek_nt36532_piano_fw_boe.bin", firmware_blobs["PianoTouch/novatek_nt36532_piano_fw_boe.bin"]),
            ("PianoKeyboard/MCU_Upgrade.bin", firmware_blobs["PianoKeyboard/MCU_Upgrade.bin"]),
        ]
        self.events: list[str] = []
        self.scratch_root: Path | None = None
        self.stock_dir: Path | None = None
        self.sys_mount: Path | None = None
        self.data_mount: Path | None = None

    def create_front_apfs_and_tail_scratch(self, macos_target: Path, ws_plan: dict, scratch_mount: Path, *, confirm_tablet: bool = False) -> dict:
        self.events.append("stage1:create_front_apfs_and_tail_scratch")
        self.scratch_root = scratch_mount
        scratch_mount.mkdir(parents=True, exist_ok=True)
        return {
            "front_loop": str(macos_target),
            "tail_loop": "sim-tail-loop",
            "scratch_mount": str(scratch_mount),
            "system_uuid": str(uuid.uuid4()).upper(),
        }

    def fetch_and_decrypt_ipsw(self, scratch_root: Path, cfg: stage_release.StageConfig) -> dict[str, Path]:
        self.events.append("stage1:fetch_and_decrypt_ipsw")
        m_dir = scratch_root / "ipsw/26C5035r"
        kc_dir = scratch_root / "ipsw/kc"
        m_dir.mkdir(parents=True, exist_ok=True)
        kc_dir.mkdir(parents=True, exist_ok=True)

        # Simulate AEA download -> decrypt -> immediate .aea unlink
        for name in ("141-22233-021.dmg", "141-22145-021.dmg"):
            aea = m_dir / f"{name}.aea"
            aea.write_bytes(b"AEA1_DUMMY")
            (m_dir / name).write_bytes(b"PLAIN_DMG")
            aea.unlink()

        (m_dir / "141-22106-021.dmg").write_bytes(b"APP_DMG")
        kc_base = kc_dir / "kc273-mac17j.bin"
        kc_base.write_bytes(b"\xcf\xfa\xed\xfe" + b"\x00" * 128)

        # Build 3 valid TrustCache v2 IM4P modules (total >= 10000 entries for Gate 5)
        th = _load_mod("sim_th", self.repo / "tooling/k27/trust_helpers.py")

        def make_im4p_tc(count: int, seed_byte: int, out_p: Path) -> Path:
            hashes = [hashlib.sha256(struct.pack("<BI", seed_byte, i)).digest()[:20] for i in range(count)]
            mod = th.make_v2_module(hashes, namespace_tag=f"sim-{seed_byte}")
            # DER: SEQUENCE { IA5String "IM4P", IA5String "trst", IA5String "desc", OCTET STRING mod }
            def tlv(tag: int, body: bytes) -> bytes:
                n = len(body)
                if n < 0x80:
                    lb = bytes([n])
                else:
                    raw_n = n.to_bytes((n.bit_length() + 7) // 8, "big")
                    lb = bytes([0x80 | len(raw_n)]) + raw_n
                return bytes([tag]) + lb + body

            seq = tlv(0x16, b"IM4P") + tlv(0x16, b"trst") + tlv(0x16, b"sim") + tlv(0x04, mod)
            out_p.write_bytes(tlv(0x30, seq))
            return out_p

        static_tc = make_im4p_tc(10002, 1, m_dir / "141-22233-021.dmg.aea.trustcache")
        system_tc = make_im4p_tc(4, 2, m_dir / "141-22145-021.dmg.aea.trustcache")
        app_tc = make_im4p_tc(4, 3, m_dir / "141-22106-021.dmg.trustcache")
        return {
            "os_dmg": m_dir / "141-22233-021.dmg",
            "sys_dmg": m_dir / "141-22145-021.dmg",
            "app_dmg": m_dir / "141-22106-021.dmg",
            "kc_base": kc_base,
            "static_tc": static_tc,
            "system_tc": system_tc,
            "app_tc": app_tc,
        }

    def mount_ro(self, dmg_path: Path, mount_dir: Path) -> str:
        mount_dir.mkdir(parents=True, exist_ok=True)
        if "141-22233-021" in dmg_path.name:
            # Populate synthetic Apple OS.dmg binaries (stock Mach-Os) + sbin/mount + Templates/Data
            bt_b, _ = make_minimal_thin_macho(identifier="com.apple.bluetoothd")
            s2, _ = make_minimal_thin_macho(identifier="com.apple.MenuBarAgent", cpusubtype=0x80000002)
            s12, _ = make_minimal_thin_macho(identifier="com.apple.MenuBarAgent", cpusubtype=0x8000000C)
            di_b = make_fat_macho(s2, s12)
            sx_b, _ = make_minimal_thin_macho(identifier="com.apple.sysextd")
            for rel, blob in (
                (patch_userland.OS_REL_BLUETOOTHD, bt_b),
                (patch_userland.OS_REL_MENUBAR_AGENT, di_b),
                (patch_userland.OS_REL_SYSEXTD, sx_b),
                ("sbin/mount", b"#!/bin/sh\nexit 0\n"),
            ):
                p = mount_dir / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(blob)
            tmpl = mount_dir / "System/Library/Templates/Data"
            for rel_t, content in (
                ("System/Library/Assets/asset.dat", b"asset"),
                ("System/Library/AssetsV2/v2.dat", b"v2"),
                ("System/Library/PreinstalledAssets/pa.dat", b"pa"),
                ("System/Library/PreinstalledAssetsV2/pav2.dat", b"pav2"),
                ("System/Library/Speech/voice.dat", b"voice"),
                ("System/Library/CoreServices/CoreTypes.bundle/Contents/Library/types.dat", b"types"),
                ("usr/libexec/cups/filter", b"cups"),
                ("usr/share/snmp/mib.txt", b"snmp"),
                ("Library/Apple/apple.dat", b"apple"),
                ("Library/Application Support/Apple/support.dat", b"appsup"),
                ("Library/Documentation/doc.txt", b"doc"),
                ("Library/WebServer/index.html", b"web"),
                ("private/etc/hosts", b"127.0.0.1 localhost\n"),
                ("Library/User Template/Non_localized/Desktop/.keep", b""),
            ):
                tp = tmpl / rel_t
                tp.parent.mkdir(parents=True, exist_ok=True)
                tp.write_bytes(content)
            for grp in ("admin", "staff"):
                gp = tmpl / "private/var/db/dslocal/nodes/Default/groups" / f"{grp}.plist"
                gp.parent.mkdir(parents=True, exist_ok=True)
                gp.write_bytes(plistlib.dumps({"users": ["root"], "groupmembers": []}, fmt=plistlib.FMT_BINARY))
        elif "141-22145-021" in dmg_path.name:
            sv = mount_dir / "System/Library/CoreServices/SystemVersion.plist"
            sv.parent.mkdir(parents=True, exist_ok=True)
            sv.write_bytes(plistlib.dumps({"ProductBuildVersion": "26C5035r"}))
        elif "141-22106-021" in dmg_path.name:
            app_p = mount_dir / "System/Applications/Safari.app/Contents/Info.plist"
            app_p.parent.mkdir(parents=True, exist_ok=True)
            app_p.write_bytes(plistlib.dumps({"CFBundleIdentifier": "com.apple.Safari"}))
        return "sim-loop"

    def umount_and_detach(self, mount_dir: Path, loop_dev: str | None) -> None:
        self.events.append(f"umount:{mount_dir.name}")

    def mount_apfs_vg_rw(self, front_loop: str, sys_mnt: Path, data_mnt: Path) -> None:
        self.events.append("stage2:mount_apfs_vg_rw")
        sys_mnt.mkdir(parents=True, exist_ok=True)
        data_mnt.mkdir(parents=True, exist_ok=True)
        self.sys_mount = sys_mnt
        self.data_mount = data_mnt

    def configure_volume_group(self, target_dev: Path, *, confirm_tablet: bool = False) -> dict:
        self.events.append("stage2:configure_volume_group")
        return {"volgroup_uuid": str(uuid.uuid4()).upper(), "apfsck": "PASS"}

    def remove_tail_scratch(self, scratch_mount: Path, tail_loop: str, macos_target: Path, tail_offset: int) -> None:
        self.events.append("stage2:remove_tail_scratch")
        shutil.rmtree(scratch_mount, ignore_errors=True)

    def grow_data_store(self, macos_target: Path, target_bytes: int, *, confirm_tablet: bool = False) -> dict:
        self.events.append("stage2:grow_data_store_and_apfsck")
        return {"new_bytes": target_bytes, "apfsck": "PASS"}

    def verify_apfs_container(self, target_dev: Path) -> dict:
        self.events.append("stage2:apfsck")
        return {"apfsck": "PASS"}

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
        self.events.append("stage2:build_adt")
        pa = stage_release._profile_args_mod()
        full_args = pa.load_profile(release_dir / "configs/profiles/piano-120hz-v2.toml", {"PIANO_RAM_GB": str(ram_gb)})
        full_args = pa.merge_args(full_args, ["piano-mem-mode=adopted", f"native-ufs-root-part={root_part}"])
        line_args, tail_args = boot_args_mod.fit(full_args, "ram", force=True)

        cal_bytes = touch_cal_bin.read_bytes() if (touch_cal_bin and touch_cal_bin.is_file()) else None
        adt_bytes = make_synthetic_273_adt(
            boot_args_ram=" ".join(tail_args),
            touch_cal_bytes=cal_bytes,
        )
        out_adt.write_bytes(adt_bytes)
        fitted_profile = out_adt.with_name("fitted-profile.toml")
        fitted_profile.write_text(
            "format = 1\n"
            'name = "piano-120hz-v2-installed"\n'
            "refresh_hz = 120\n"
            f"args = {json.dumps(line_args)}\n",
            encoding="utf-8",
        )
        return out_adt, fitted_profile

    def link_kc(self, *, release_dir: Path, kc_base: Path, out_kc: Path, kc_log: Path) -> tuple[Path, Path]:
        self.events.append("stage2:link_kc")
        out_kc.write_bytes(make_oss_gate_kc(pins=self.kc_pins))
        kc_log.write_text(
            "vtable check: 0 problem slots\nkeeping 76 kexts\n",
            encoding="utf-8",
        )
        return out_kc, kc_log


class TestReleaseAssetsM4(unittest.TestCase):
    def test_installer_pack_manifest_out_rewrite_and_zero_blob_gate(self) -> None:
        with tempfile.TemporaryDirectory(prefix="piano-m4-pack-") as td:
            root = Path(td)
            # Check-only & allow-missing-built
            miss_dir = root / "missing-ok"
            doc_miss = installer_pack.pack_release(
                repo=REPO_ROOT,
                out_dir=miss_dir,
                allow_missing_built=True,
            )
            self.assertTrue(doc_miss["zero_native_ram_block"])
            self.assertTrue(doc_miss["zero_proprietary_blobs"])
            self.assertTrue((miss_dir / "manifest.json").is_file())
            self.assertTrue((miss_dir / "release.json").is_file())
            # Verify @OUT@ rewritten in kexts descriptors
            a830_desc = json.loads((miss_dir / "kexts/PianoA830.json").read_text())
            self.assertEqual(a830_desc["objects"], "native-kexts/PianoA830/objects.json")
            self.assertFalse((miss_dir / "kexts/NativeRamBlock.json").exists())

            # Full synthetic bundle without --allow-missing-built
            bundle, metal_cd = make_synthetic_release_bundle(root)
            rel_json = json.loads((bundle / "release.json").read_text())
            self.assertEqual(rel_json["metal_cdhash"], metal_cd)
            self.assertTrue(rel_json["zero_native_ram_block"])
            self.assertIn("PianoCdsp", json.loads((bundle / "manifest.json").read_text())["kexts"])
            self.assertIn("PianoSensors", json.loads((bundle / "manifest.json").read_text())["kexts"])
            seg = json.loads((bundle / "kc-builder/k27/segaddrs.json").read_text())
            self.assertEqual(seg["kexts_base"], "native-kexts")

            # Strict mode must fail when built artifacts are missing
            with self.assertRaises(SystemExit):
                installer_pack.pack_release(
                    repo=REPO_ROOT,
                    out_dir=root / "should-fail",
                    k273_tree=root / "absent",
                    allow_missing_built=False,
                )

            # Zero proprietary blob enforcement
            for bad_rel in (
                "userland/bluetoothd",
                "userland/sysextd",
                "firmware/PianoA830/gen80000_sqe.fw",
                "firmware/PianoVideo/vpu35_4v.mbn",
                "firmware/PianoAudio/fs19xx.fsm",
                "firmware/PianoTouch/novatek_nt36532_piano_fw_boe.bin",
                "random/other.bin",
                "ipsw/OS.dmg.aea",
                "keys/private.pem",
                "kexts/NativeRamBlock.json",
            ):
                bad_p = bundle / bad_rel
                bad_p.parent.mkdir(parents=True, exist_ok=True)
                bad_p.write_bytes(b"BAD")
                hits = installer_pack.scan_forbidden_blobs(bundle)
                self.assertTrue(any(bad_rel in h for h in hits), f"{bad_rel} not flagged: {hits}")
                bad_p.unlink()

            # First-party compiled kext object Fs19xx.o must not be flagged as firmware
            fs19xx_obj = bundle / "native-kexts/PianoAudio/Fs19xx.o"
            existed_dir = fs19xx_obj.parent.exists()
            fs19xx_obj.parent.mkdir(parents=True, exist_ok=True)
            fs19xx_obj.write_bytes(b"OBJ")
            self.assertEqual(installer_pack.scan_forbidden_blobs(bundle), [])
            fs19xx_obj.unlink()
            if not existed_dir:
                try:
                    fs19xx_obj.parent.rmdir()
                except OSError:
                    pass

            # Optional .tar.zst when zstd is installed
            if shutil.which("zstd"):
                tar_zst = root / "release.tar.zst"
                sha_zst = installer_pack.create_release_tar_zst(bundle, tar_zst)
                self.assertTrue(tar_zst.is_file())
                self.assertEqual(len(sha_zst), 64)

    def test_patch_userland_pure_python_and_bake_sysext(self) -> None:
        with tempfile.TemporaryDirectory(prefix="piano-m4-patch-") as td:
            root = Path(td)
            bundle, _ = make_synthetic_release_bundle(root)

            # Build synthetic OS.dmg extracted binaries
            os_root = root / "os_root"
            bt_bin, bt_orig_cd = make_minimal_thin_macho(
                identifier="com.apple.bluetoothd",
                entitlements={"com.apple.bluetooth.internal": True},
            )
            sx_bin, sx_orig_cd = make_minimal_thin_macho(
                identifier="com.apple.sysextd",
                entitlements={"com.apple.developer.system-extension.install": True},
            )

            # Create dual-slice MenuBarAgent fat with known unique 16B context in a method window
            ctx_hex = "000102030405060708090a0b0c0d0e0f"
            orig_w = "11223344"
            new_w = "00008052"
            code_blob = bytes.fromhex(ctx_hex) + bytes.fromhex(orig_w) + b"\x00" * 64
            s2_raw, _ = make_minimal_thin_macho(identifier="com.apple.MenuBarAgent", cpusubtype=0x80000002, code_bytes=code_blob)
            s12_raw, _ = make_minimal_thin_macho(identifier="com.apple.MenuBarAgent", cpusubtype=0x8000000C, code_bytes=code_blob)
            di_fat = make_fat_macho(s2_raw, s12_raw)
            fat_off0 = 0x4000
            fat_off1 = ((0x4000 + len(s2_raw) + 0x3FFF) // 0x4000) * 0x4000
            off_in_s2 = s2_raw.index(bytes.fromhex(orig_w))
            off_in_s12 = s12_raw.index(bytes.fromhex(orig_w))
            m0_start = fat_off0 + s2_raw.index(bytes.fromhex(ctx_hex))
            m1_start = fat_off1 + s12_raw.index(bytes.fromhex(ctx_hex))
            pins_file = root / "di-pins.json"
            pins_file.write_text(
                json.dumps({
                    "methods": {"testMethod": {"2": [m0_start, m0_start + 64], "12": [m1_start, m1_start + 64]}},
                    "pins": [
                        {
                            "slice_cpusubtype": 2,
                            "slice_offset": fat_off0,
                            "method": "testMethod",
                            "vaddr": "0x100001000",
                            "file_offset": fat_off0 + off_in_s2,
                            "orig_word": orig_w,
                            "new_word": new_w,
                            "context_16b_hex": ctx_hex,
                        },
                        {
                            "slice_cpusubtype": 12,
                            "slice_offset": fat_off1,
                            "method": "testMethod",
                            "vaddr": "0x100001000",
                            "file_offset": fat_off1 + off_in_s12,
                            "orig_word": orig_w,
                            "new_word": new_w,
                            "context_16b_hex": ctx_hex,
                        },
                    ],
                }),
                encoding="utf-8",
            )

            for rel, blob in (
                (patch_userland.OS_REL_BLUETOOTHD, bt_bin),
                (patch_userland.OS_REL_MENUBAR_AGENT, di_fat),
                (patch_userland.OS_REL_SYSEXTD, sx_bin),
            ):
                p = os_root / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(blob)

            def _noop_flip_patch(thin_p: Path, out_p: Path) -> dict:
                b = bytearray(thin_p.read_bytes())
                b[0x1000] ^= 0x01  # mutate text byte so CDHash changes and re-sign is forced
                out_p.write_bytes(bytes(b))
                return {"patched": True}

            data_mount = root / "data_mnt"
            data_mount.mkdir()
            res = patch_userland.patch_all_userland(
                os_root=os_root,
                release_dir=bundle,
                out_dir=root / "patched",
                data_mount=data_mount,
                bt_patcher_fn=_noop_flip_patch,
                di_pins_path=pins_file,
                di_package_size=len(di_fat),
                di_package_sha256=hashlib.sha256(di_fat).hexdigest(),
                sysextd_patcher_fn=_noop_flip_patch,
            )

            # Verify 4K signatures & preserved entitlements
            bt_meta = sign4k.verify_macho_4k(Path(res["bluetoothd"]["output"]).read_bytes())
            self.assertEqual(bt_meta["identifier"], "com.apple.bluetoothd")
            self.assertEqual(bt_meta["entitlements"], {"com.apple.bluetooth.internal": True})
            self.assertNotEqual(bt_meta["cdhash"], bt_orig_cd)

            sx_meta = sign4k.verify_macho_4k(Path(res["sysextd"]["output"]).read_bytes())
            self.assertEqual(sx_meta["identifier"], "com.apple.sysextd")
            self.assertEqual(sx_meta["entitlements"], {"com.apple.developer.system-extension.install": True})
            self.assertNotEqual(sx_meta["cdhash"], sx_orig_cd)

            # Verify MenuBarAgent.sha256 & sysextd.sha256
            di_sha_f = root / "patched/di-runtime/MenuBarAgent.sha256"
            self.assertEqual(len(di_sha_f.read_text()), 64)
            self.assertEqual(os.stat(di_sha_f).st_mode & 0o777, 0o400)

            # Verify bake-sysext seeded /Library/SystemExtensions/db.plist + .systemextension
            db_plist = data_mount / "Library/SystemExtensions/db.plist"
            self.assertTrue(db_plist.is_file())
            db_doc = plistlib.loads(db_plist.read_bytes())
            self.assertEqual(db_doc["extensions"][0]["state"], "activated_enabled")
            self.assertEqual(db_doc["extensions"][0]["identifier"], "com.unixnu.PianoCamera.Extension")
            staged_ext = data_mount / res["sysextd"]["seed_record"]["staged_path"].lstrip("/") / "Contents/MacOS/com.unixnu.PianoCamera.Extension"
            self.assertTrue(staged_ext.is_file())

    def test_two_stage_workspace_oom_guard_and_iomem_detection(self) -> None:
        ws = stage_release.plan_two_stage_workspace(40 * (1 << 30))
        self.assertEqual(ws["front_apfs_bytes"], 14 * (1 << 30))
        self.assertEqual(ws["tail_scratch_bytes"], 26 * (1 << 30))
        self.assertEqual(ws["tmpfs_payload_bytes"], 0)

        with self.assertRaises(stage_release.StageError):
            stage_release.plan_two_stage_workspace(39 * (1 << 30))
        with self.assertRaises(stage_release.StageError):
            stage_release.plan_two_stage_workspace(150 * (1 << 30), partition_name="windows")
        with self.assertRaises(stage_release.StageError):
            stage_release.assert_disk_backed_scratch(Path("/run/piano/ipsw"), allow_test_temp=False)
        with self.assertRaises(stage_release.StageError):
            stage_release.assert_disk_backed_scratch(Path("/tmp/ipsw"), allow_test_temp=False)

        with tempfile.TemporaryDirectory(prefix="piano-iomem-") as td:
            iomem = Path(td) / "iomem"
            iomem.write_text("80000000-ffffffff : System RAM\n8c0000000-9ffffffff : System RAM\n")
            self.assertEqual(stage_release.detect_ram_gb_from_iomem(iomem), 8)
            iomem.write_text("80000000-ffffffff : System RAM\n8c0000000-dffffffff : System RAM\n")
            self.assertEqual(stage_release.detect_ram_gb_from_iomem(iomem), 24)

    def test_end_to_end_stage_release_and_tablet_gate_6_of_6(self) -> None:
        with tempfile.TemporaryDirectory(prefix="piano-m4-e2e-") as td:
            root = Path(td)
            bundle, metal_cd = make_synthetic_release_bundle(root)

            # Prepare /run/piano/firmware + /run/piano/dsp + /run/piano/touch_cal.bin
            run_piano = root / "run_piano"
            fw_blobs = {
                "PianoA830/gen80000_sqe.fw": b"SQE_FW_PAYLOAD" * 512,
                "PianoTouch/novatek_nt36532_piano_fw_boe.bin": b"TOUCH_BOE_FW" * 512,
                "PianoKeyboard/MCU_Upgrade.bin": b"KB_MCU_FW" * 256,
                "PianoAudio/fs19xx.fsm": b"AUDIO_FSM" * 64,
                "PianoVideo/vpu35_4v.mbn": b"VIDEO_VPU" * 128,
            }
            for rel_fw, data in fw_blobs.items():
                p = run_piano / "firmware" / rel_fw
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(data)
            (run_piano / "dsp").mkdir(parents=True)
            (run_piano / "dsp/fastrpc_shell_unsigned_3").write_bytes(b"\x7fELF" + b"\x00" * 64)

            cal_body = struct.pack("<8sII40i60i8i", b"PTCHCAL1", 1, 1, *range(40), *range(60), 21360, 32000, 2700, 600, 4350, 26, 1, -1)
            (run_piano / "touch_cal.bin").write_bytes(cal_body + struct.pack("<I", zlib.crc32(cal_body) & 0xFFFFFFFF))

            # Synthetic GPT disks (LUN0 with 40 GiB macos + LUN4 with boot_a)
            total_gib = 512
            total_blocks_0 = (total_gib * (1 << 30)) // LBA
            last_usable_0 = total_blocks_0 - 1 - 4 - 1
            parts0 = [
                (1, "xbl_a", 64, 1023, layout.LINUX_FS_GUID),
                (2, "super", 1024, 2_000_000, layout.LINUX_FS_GUID),
                (3, "userdata", 2_000_001, last_usable_0, layout.LINUX_FS_GUID),
            ]
            prim0, bkup0, _, b_ent_off_0 = make_synthetic_disk(parts0, total_gib=total_gib)
            lun0_file = root / "lun0.img"
            with lun0_file.open("wb") as fh:
                fh.truncate(total_blocks_0 * LBA)
                fh.seek(0)
                fh.write(prim0)
                fh.seek(b_ent_off_0)
                fh.write(bkup0)
            lun_devices = {
                "lun0": {
                    "device": lun0_file,
                    "lba_bytes": LBA,
                    "primary_bytes": len(prim0),
                    "backup_offset_bytes": b_ent_off_0,
                    "backup_bytes": len(bkup0),
                }
            }
            for i in range(1, 6):
                p_list = [(13, "boot_a", 50, 59, layout.LINUX_FS_GUID)] if i == 4 else [(1, f"p{i}", 50, 100, layout.LINUX_FS_GUID)]
                raw_d, be_off, _ = make_gpt_disk_image(p_list, total_lbas=256)
                lf = root / f"lun{i}.img"
                lf.write_bytes(raw_d)
                lun_devices[f"lun{i}"] = {
                    "device": lf,
                    "lba_bytes": LBA,
                    "primary_bytes": 6 * LBA,
                    "backup_offset_bytes": be_off,
                    "backup_bytes": len(raw_d) - be_off,
                }

            esp = root / "esp"
            (esp / "EFI").mkdir(parents=True)
            avb_key = identity.ensure_avb_key(esp)
            boot_a_p = root / "boot_a.img"
            stock_boot = make_v4_boot_img(make_synthetic_arm64_kernel(), ramdisk=os.urandom(16384))
            boot_a_p.write_bytes(stock_boot)
            avbtool.add_hash_footer(
                image_path=boot_a_p,
                partition_name="boot",
                partition_size=BOOT_PART,
                key_path=avb_key,
                rollback_index=1769904000,
                props={"com.android.build.boot.security_patch": "2026-02-01"},
            )
            init_boot_p = root / "init_boot_a.img"
            init_boot_p.write_bytes(b"INITBOOT" * 512)
            vendor_boot_p = root / "vendor_boot_a.img"
            vendor_boot_p.write_bytes(b"VENDORBOOT" * 512)
            sdam_p = root / "sdam"
            sdam_p.write_bytes(bytes(256))

            # Sparse 44 GiB macos partition backing file
            macos_file = root / "macos_part.img"
            with macos_file.open("wb") as fh:
                fh.truncate(44 * (1 << 30))

            # Synthetic installer.img for piano-self-image
            inst_img = root / "installer.img"
            inst_img.write_bytes(make_v4_boot_img(b"MZ" + b"\x00" * 4096, ramdisk=b"INITRAMFS" * 64))
            # Convert v4 header to v2 minimal for piano-self-image
            from tools import __dict__ as _unused  # noqa: F401
            ib_mod = _load_mod("test_ib", REPO_ROOT / "tools/installer-build")
            ib_mod.build_boot_img_v2(
                kernel_gz=ib_mod.compress_kernel_gzip(b"LINUX_IMAGE" * 128),
                initramfs_compressed=b"INITRAMFS_ZST" * 64,
                dtb_bytes=b"DTB_BLOB" * 32,
                out_path=inst_img,
            )

            iomem_p = root / "iomem"
            iomem_p.write_text("80000000-ffffffff : System RAM\n8c0000000-9ffffffff : System RAM\n")

            disk = tablet.DiskTarget(
                esp_root=esp,
                lun_devices=lun_devices,
                partition_devices={
                    "boot_a": boot_a_p,
                    "init_boot_a": init_boot_p,
                    "vendor_boot_a": vendor_boot_p,
                    "macos": macos_file,
                },
                sdam_nvmem=sdam_p,
                work_dir=root / "work",
                release_dir=bundle,
                macos_device=macos_file,
                installer_img=inst_img,
                run_piano_dir=run_piano,
                iomem_file=iomem_p,
            )
            telem = tablet.TelemetrySnapshot(
                battery_pct=92,
                ac_online=True,
                unlocked=True,
                slot="a",
                esp_free_bytes=1024 * (1 << 20),
                esp_total_bytes=1024 * (1 << 20),
            )

            backend = _SimulatedStageBackend(REPO_ROOT, firmware_blobs=fw_blobs, metal_cdhash=metal_cd)

            # Monkeypatch patch_userland.patch_all_userland cleanly via hook wrapper for synthetic OS binaries
            orig_patch_all = patch_userland.patch_all_userland
            pins_di = root / "sim-di-pins.json"
            s2_b, _ = make_minimal_thin_macho(identifier="com.apple.MenuBarAgent", cpusubtype=0x80000002)
            s12_b, _ = make_minimal_thin_macho(identifier="com.apple.MenuBarAgent", cpusubtype=0x8000000C)
            di_fat_ref = make_fat_macho(s2_b, s12_b)

            def _sim_patch_all(**kw):
                os_r = kw["os_root"]
                # Write compatible thin/fat fixtures for our test
                ctx = "000102030405060708090a0b0c0d0e0f"
                ow, nw = "11223344", "00008052"
                cb = bytes.fromhex(ctx) + bytes.fromhex(ow) + b"\x00" * 64
                sa, _ = make_minimal_thin_macho(identifier="com.apple.MenuBarAgent", cpusubtype=0x80000002, code_bytes=cb)
                sb, _ = make_minimal_thin_macho(identifier="com.apple.MenuBarAgent", cpusubtype=0x8000000C, code_bytes=cb)
                fat_b = make_fat_macho(sa, sb)
                (os_r / patch_userland.OS_REL_MENUBAR_AGENT).write_bytes(fat_b)
                off1 = ((0x4000 + len(sa) + 0x3FFF) // 0x4000) * 0x4000
                m0 = 0x4000 + sa.index(bytes.fromhex(ctx))
                m1 = off1 + sb.index(bytes.fromhex(ctx))
                pins_di.write_text(json.dumps({
                    "methods": {"m": {"2": [m0, m0 + 64], "12": [m1, m1 + 64]}},
                    "pins": [
                        {"slice_cpusubtype": 2, "slice_offset": 0x4000, "method": "m", "vaddr": "0x1", "file_offset": 0x4000 + sa.index(bytes.fromhex(ow)), "orig_word": ow, "new_word": nw, "context_16b_hex": ctx},
                        {"slice_cpusubtype": 12, "slice_offset": off1, "method": "m", "vaddr": "0x1", "file_offset": off1 + sb.index(bytes.fromhex(ow)), "orig_word": ow, "new_word": nw, "context_16b_hex": ctx},
                    ],
                }))

                def _mut(tp: Path, op: Path) -> dict:
                    d = bytearray(tp.read_bytes())
                    d[0x1000] ^= 1
                    op.write_bytes(bytes(d))
                    return {"ok": True}

                return orig_patch_all(
                    os_root=os_r,
                    release_dir=kw["release_dir"],
                    out_dir=kw["out_dir"],
                    data_mount=kw.get("data_mount"),
                    bt_patcher_fn=_mut,
                    di_pins_path=pins_di,
                    di_package_size=len(fat_b),
                    di_package_sha256=hashlib.sha256(fat_b).hexdigest(),
                    sysextd_patcher_fn=_mut,
                )

            patch_userland.patch_all_userland = _sim_patch_all
            try:
                orch = tablet.InstallerOrchestrator(
                    disk,
                    telem,
                    stage_hook=stage_release.make_stage_hook(backend=backend, allow_test_temp=True),
                )
                # Verify tablet.py auto-resolved selector_bin and uefi_boot from release_dir
                self.assertEqual(disk.selector_bin, bundle / "firmware/selector/selector.bin")
                self.assertEqual(disk.uefi_boot, bundle / "firmware/uefi/UEFI_BOOT.img")

                res = orch.execute_install(mode="clean_install", preset="macos_hyperos", macos_gib=44, confirm=True)
            finally:
                patch_userland.patch_all_userland = orig_patch_all

            self.assertEqual(res["status"], "ok")
            self.assertTrue(res["assemble"]["kc_gates"]["pass"])
            self.assertEqual(res["assemble"]["kc_gates"]["exit_code"], 0)
            self.assertIn("ALL GATES PASS", res["assemble"]["kc_gates"]["output"])

            # Verify Volume Group creation precedes mount_apfs_vg_rw, and final apfsck follows grow_data_store
            self.assertLess(
                backend.events.index("stage2:configure_volume_group"),
                backend.events.index("stage2:mount_apfs_vg_rw"),
            )
            self.assertLess(
                backend.events.index("stage2:grow_data_store_and_apfsck"),
                backend.events.index("stage2:apfsck"),
            )

            # Verify PianoSystem (S) layout: SystemOS + App cryptex + OS symlink + RO firmlink targets + DroidVMData + /sbin/mount.real + symlinks
            sys_m = backend.sys_mount
            self.assertIsNotNone(sys_m)
            self.assertTrue((sys_m / "System/Library/CoreServices/SystemVersion.plist").is_file())
            self.assertTrue((sys_m / "System/Volumes/Preboot/Cryptexes/App/System/Applications/Safari.app/Contents/Info.plist").is_file())
            self.assertEqual(os.readlink(sys_m / "System/Volumes/Preboot/Cryptexes/OS"), "/")
            for ro_file in (
                "System/Library/Assets/asset.dat",
                "System/Library/AssetsV2/v2.dat",
                "System/Library/PreinstalledAssets/pa.dat",
                "System/Library/PreinstalledAssetsV2/pav2.dat",
                "System/Library/Speech/voice.dat",
                "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/types.dat",
                "usr/libexec/cups/filter",
                "usr/share/snmp/mib.txt",
            ):
                self.assertTrue((sys_m / ro_file).is_file(), f"missing SystemOS firmlink target {ro_file}")
            for dvm_file in (
                "Library/Apple/apple.dat",
                "Library/Application Support/Apple/support.dat",
                "Library/Documentation/doc.txt",
                "Library/WebServer/index.html",
            ):
                self.assertTrue((sys_m / "System/Library/DroidVMData" / dvm_file).is_file())
            self.assertTrue((sys_m / "sbin/mount.real").is_file())
            self.assertEqual(os.readlink(sys_m / "var"), "private/var")
            self.assertEqual(os.readlink(sys_m / "etc"), "private/etc")
            self.assertEqual(os.readlink(sys_m / "tmp"), "private/tmp")
            for empty_d in ("Library", "Users", "Applications", "Volumes", "cores", "opt", "pkg", "usr/local", "System/Volumes/Data"):
                self.assertTrue((sys_m / empty_d).is_dir())

            # Verify Data (D) layout: template + DroidVMData symlinks + .AppleSetupDone + user piano + launchd + ALL Release userland
            data_m = backend.data_mount
            self.assertTrue((data_m / "private/var/db/.AppleSetupDone").is_file())
            self.assertTrue((data_m / "private/var/db/dslocal/nodes/Default/users/piano.plist").is_file())
            admin_grp = plistlib.loads((data_m / "private/var/db/dslocal/nodes/Default/groups/admin.plist").read_bytes())
            self.assertIn("piano", admin_grp["users"])
            self.assertTrue((data_m / "Users/piano/.skipbuddy").is_file())
            self.assertTrue((data_m / "private/var/settime.sh").is_file())
            self.assertTrue((data_m / "Library/LaunchDaemons/org.droidvm.run.0.plist").is_file())
            self.assertTrue((data_m / "private/var/db/com.apple.xpc.launchd/disabled.plist").is_file())
            self.assertTrue((data_m / "private/var/db/com.apple.xpc.launchd/disabled.501.plist").is_file())
            self.assertEqual(os.readlink(data_m / "System/Cryptexes"), "/System/Cryptexes")
            for rel_ro in stage_release.DROIDVM_DATA_PATHS:
                lp = data_m / rel_ro
                self.assertTrue(lp.is_symlink(), f"{rel_ro} must be symlink to DroidVMData")
                self.assertEqual(os.readlink(lp), f"/System/Library/DroidVMData/{rel_ro}")
            self.assertTrue((data_m / "usr/local/lib/dsp/fastrpc_shell_unsigned_3").is_file())
            self.assertTrue((data_m / "Library/GPUBundles/NativeAdrenoMetalV2.bundle/Contents/MacOS/NativeAdrenoMetalV2").is_file())
            self.assertTrue((data_m / "Applications/PianoStatus.app/Contents/MacOS/PianoStatus").is_file())
            self.assertTrue((data_m / "Library/SystemExtensions/db.plist").is_file())
            # userland/bt + patched bluetoothd
            self.assertTrue((data_m / "private/var/piano/bluetooth-path1/bin/bluetoothd").is_file())
            self.assertTrue((data_m / "private/var/piano/bluetooth-path1/bin/BlueTool").is_file())
            self.assertTrue((data_m / "private/var/piano/bluetooth-path1/lib/QcaBTType0.dylib").is_file())
            self.assertTrue((data_m / "usr/local/libexec/piano-bt-runtime-mount").is_file())
            self.assertTrue((data_m / "usr/local/libexec/piano-bt-probe").is_file())
            # Dynamic Island patched MenuBarAgent + helper
            self.assertTrue((data_m / "private/var/piano/dynamic-island/MacOS/MenuBarAgent").is_file())
            self.assertTrue((data_m / "private/var/piano/dynamic-island/MenuBarAgent.sha256").is_file())
            self.assertTrue((data_m / "usr/local/libexec/piano-di-mount").is_file())
            self.assertTrue((data_m / "Library/LaunchDaemons/com.unixnu.piano-dynamic-island.plist").is_file())
            # userland/camera + patched sysextd
            self.assertTrue((data_m / "Applications/PianoCamera.app/Contents/MacOS/PianoCamera").is_file())
            self.assertTrue((data_m / "Applications/PianoCameraCapture.app/Contents/MacOS/PianoCameraCapture").is_file())
            self.assertTrue((data_m / "private/var/piano/camera-sysextd/Helpers/sysextd").is_file())
            self.assertTrue((data_m / "usr/local/libexec/piano-camera-sysextd-mount").is_file())
            # userland/cdsp-npu + disabled com.piano.aned.plist
            self.assertTrue((data_m / "usr/local/lib/libcdsprpc.dylib").is_file())
            self.assertTrue((data_m / "usr/local/libexec/piano-npud").is_file())
            self.assertTrue((data_m / "usr/local/libexec/piano-aned").is_file())
            aned_plist = plistlib.loads((data_m / "Library/LaunchDaemons/com.piano.aned.plist").read_bytes())
            self.assertTrue(aned_plist.get("Disabled"))
            # userland/tools
            self.assertTrue((data_m / "usr/local/bin/piano-custom-tool").is_file())

            # Verify ALL staged userland Mach-O CDHashes entered ESP kernel.macho.trustcache
            th_mod = _load_mod("verify_th", REPO_ROOT / "tooling/k27/trust_helpers.py")
            tc_file = esp / "EFI/UniXNU/kernel.macho.trustcache"
            self.assertTrue(tc_file.is_file())
            trusted_bytes = set()
            for mod_bytes in th_mod.unpack_bundle(tc_file.read_bytes()):
                cnt = struct.unpack_from("<I", mod_bytes, 20)[0]
                for idx in range(cnt):
                    off = 24 + idx * 24
                    trusted_bytes.add(mod_bytes[off : off + 20])
            expected_machos = [
                data_m / "Library/GPUBundles/NativeAdrenoMetalV2.bundle/Contents/MacOS/NativeAdrenoMetalV2",
                data_m / "Applications/PianoStatus.app/Contents/MacOS/PianoStatus",
                data_m / "private/var/piano/bluetooth-path1/bin/bluetoothd",
                data_m / "private/var/piano/bluetooth-path1/bin/BlueTool",
                data_m / "private/var/piano/bluetooth-path1/lib/QcaBTType0.dylib",
                data_m / "usr/local/libexec/piano-bt-runtime-mount",
                data_m / "usr/local/libexec/piano-bt-probe",
                data_m / "usr/local/libexec/piano-di-mount",
                data_m / "private/var/piano/dynamic-island/MacOS/MenuBarAgent",
                data_m / "private/var/piano/camera-sysextd/Helpers/sysextd",
                data_m / "Applications/PianoCamera.app/Contents/MacOS/PianoCamera",
                data_m / "Applications/PianoCamera.app/Contents/Library/SystemExtensions/com.unixnu.PianoCamera.Extension.systemextension/Contents/MacOS/com.unixnu.PianoCamera.Extension",
                data_m / "Applications/PianoCameraCapture.app/Contents/MacOS/PianoCameraCapture",
                data_m / "usr/local/libexec/piano-camera-sysextd-mount",
                data_m / "usr/local/lib/libcdsprpc.dylib",
                data_m / "usr/local/libexec/piano-npud",
                data_m / "usr/local/libexec/piano-aned",
                data_m / "usr/local/bin/piano-custom-tool",
            ]
            for mpath in expected_machos:
                cds = stage_release._extract_macho_cdhashes(mpath, th_mod, mpath.name)
                self.assertTrue(cds, f"expected Mach-O CDHash for {mpath}")
                for cd_hex in cds:
                    self.assertIn(bytes.fromhex(cd_hex), trusted_bytes, f"{mpath.name} CDHash {cd_hex} missing from trustcache")

            self.assertTrue((esp / "EFI/UniXNU/firmware/PianoA830/gen80000_sqe.fw").is_file())
            self.assertTrue((esp / "EFI/piano-installer/Image").is_file())
            unixnu_toml = (esp / "EFI/UniXNU/unixnu.toml").read_text()
            self.assertNotIn("data-persist=", unixnu_toml)
            self.assertNotIn("data-store-lba=", unixnu_toml)
            self.assertEqual(res["slot"]["attr_byte"], "0x7f")

            # Verify fail-closed gate block: Gate 3 failure blocks Stage 5 boot_a write
            boot_a_p.write_bytes(stock_boot)
            avbtool.add_hash_footer(
                image_path=boot_a_p,
                partition_name="boot",
                partition_size=BOOT_PART,
                key_path=avb_key,
                rollback_index=1769904000,
                props={"com.android.build.boot.security_patch": "2026-02-01"},
            )
            boot_a_before = boot_a_p.read_bytes()
            backend.kc_pins = []  # missing required OSS PianoFw1 pins -> Gate 3 FAIL
            with self.assertRaises(tablet.TransactionError) as ctx_err:
                patch_userland.patch_all_userland = _sim_patch_all
                try:
                    orch.execute_install(mode="reinstall", preset="macos_hyperos", macos_gib=44, confirm=True)
                finally:
                    patch_userland.patch_all_userland = orig_patch_all
            self.assertEqual(ctx_err.exception.stage, "Assemble")
            self.assertEqual(boot_a_p.read_bytes(), boot_a_before)


if __name__ == "__main__":
    unittest.main()
