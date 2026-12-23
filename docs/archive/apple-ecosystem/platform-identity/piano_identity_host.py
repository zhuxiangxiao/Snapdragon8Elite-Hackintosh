#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host test suite for DRID v2, RFC 4122 platform-uuid, V3/CHRP NVRAM, C11 cross-check, and isolated ADT smoke tests."""

from __future__ import annotations

import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import piano_identity_gen as pig  # noqa: E402


def _check(cond: bool, msg: str) -> None:
    if not cond:
        raise AssertionError(msg)


def _expect_error(fn, *args, **kwargs) -> Exception:
    try:
        fn(*args, **kwargs)
    except (pig.IdentityError, ValueError) as exc:
        return exc
    raise AssertionError(f"Expected error from {fn.__name__}, succeeded unexpectedly")


def test_drid_v2_and_invariance(checks: list[int]) -> None:
    def ok(cond: bool, msg: str) -> None:
        checks[0] += 1
        _check(cond, msg)

    # 1. Deterministic generation & round-trip unpack
    b1 = pig.generate_drid_v2(seed="piano-unit-test-seed-001")
    b2 = pig.generate_drid_v2(seed="piano-unit-test-seed-001")
    b3 = pig.generate_drid_v2(seed="piano-unit-test-seed-002")
    ok(len(b1) == 64 and b1 == b2, "deterministic DRID v2 reproducible")
    ok(b1 != b3, "different seeds yield distinct DRID v2")
    info = pig.unpack_drid_v2(b1)
    ok(info["version"] == 2, "version == 2")
    ok(len(info["serial"]) == 10 and all(c in pig.CROCKFORD_ALPHABET for c in info["serial"]), "10-char Crockford serial")
    ok(len(info["mlb"]) == 17 and all(c in pig.CROCKFORD_ALPHABET for c in info["mlb"]), "17-char Crockford MLB")
    ok(not (info["wifi_mac"][0] & 1) and (info["wifi_mac"][0] & 2), "locally administered unicast MAC")
    ok(info["wifi_mac"] != pig.PLACEHOLDER_WIFI_MAC, "not placeholder MAC")

    # 2. Random CSPRNG generation
    r1 = pig.generate_drid_v2()
    r2 = pig.generate_drid_v2()
    ok(len(r1) == 64 and r1 != r2, "random DRID v2 distinct")
    pig.unpack_drid_v2(r1)
    pig.unpack_drid_v2(r2)

    # 3. Byte-by-byte corruption rejection across all 64 bytes
    for idx in range(64):
        mut = bytearray(b1)
        mut[idx] ^= 0x01
        _expect_error(pig.unpack_drid_v2, bytes(mut))
        checks[0] += 1

    # 4. Field-level validation checks (even with recomputed CRC-32)
    def re_crc(buf: bytearray) -> bytes:
        struct.pack_into("<I", buf, 60, zlib.crc32(buf[:60]) & 0xFFFFFFFF)
        return bytes(buf)

    for mutate in (
        lambda m: m.__setitem__(0, ord("X")),
        lambda m: struct.pack_into("<H", m, 4, 1),
        lambda m: m.__setitem__(22, 1),
        lambda m: m.__setitem__(55, 1),
        lambda m: m.__setitem__(slice(8, 16), b"\x00" * 8),
        lambda m: m.__setitem__(16, m[16] | 1),
        lambda m: m.__setitem__(slice(16, 22), b"\x00" * 6),
        lambda m: m.__setitem__(28, ord("a")),
        lambda m: m.__setitem__(38, ord("-")),
    ):
        m = bytearray(b1)
        mutate(m)
        _expect_error(pig.unpack_drid_v2, re_crc(m))
        checks[0] += 1

    # 5. V1 -> V2 upgrade preserves ECID & MAC
    v1_body = b"DRID" + struct.pack("<HH", 1, 0) + info["ecid"] + info["wifi_mac"] + bytes(6)
    v1 = v1_body + struct.pack("<I", pig.crc32_ieee(v1_body))
    upgraded = pig.ensure_drid_v2(v1)
    up_info = pig.unpack_drid_v2(upgraded)
    ok(up_info["ecid"] == info["ecid"] and up_info["wifi_mac"] == info["wifi_mac"], "v1->v2 preserves ECID & MAC")

    # 6. CLI Invariance Guard
    with tempfile.TemporaryDirectory() as td:
        id_path = Path(td) / "IDENTITY.BIN"
        rc = pig.main(["generate", "--out", str(id_path), "--seed", "inv-guard-unit"])
        ok(rc == 0 and id_path.is_file(), "initial generate succeeds")
        orig = id_path.read_bytes()

        # Refuses overwrite without --force-regenerate
        raised = False
        try:
            pig.main(["generate", "--out", str(id_path), "--seed", "different-seed"])
        except SystemExit:
            raised = True
        ok(raised and id_path.read_bytes() == orig, "invariance guard blocks overwrite without --force-regenerate")

        # --ensure preserves valid v2 unchanged
        rc_ens = pig.main(["generate", "--out", str(id_path), "--ensure", "--seed", "different-seed"])
        ok(rc_ens == 0 and id_path.read_bytes() == orig, "--ensure keeps existing valid v2 byte-identical")

        # --ensure refuses corrupt existing file
        id_path.write_bytes(b"corrupt")
        rc_bad = pig.main(["generate", "--out", str(id_path), "--ensure"])
        ok(rc_bad == 1, "--ensure refuses corrupt identity file")

        # --force-regenerate explicitly overwrites
        rc_force = pig.main(["generate", "--out", str(id_path), "--force-regenerate", "--seed", "forced-new"])
        ok(rc_force == 0 and id_path.read_bytes() != orig, "--force-regenerate overwrites")
        pig.unpack_drid_v2(id_path.read_bytes())


def test_platform_uuid(checks: list[int]) -> None:
    def ok(cond: bool, msg: str) -> None:
        checks[0] += 1
        _check(cond, msg)

    ecid = bytes.fromhex("0102030405060708")
    pb1, ps1 = pig.derive_piano_platform_uuid(ecid)
    pb2, ps2 = pig.derive_piano_platform_uuid("0x0807060504030201")
    ok(pb1 == pb2 and ps1 == ps2 and len(pb1) == 16, "piano platform-uuid deterministic across ecid representations")
    u_p = uuid.UUID(bytes=pb1)
    ok(u_p.version == 5 and u_p.variant == uuid.RFC_4122, "piano platform-uuid is RFC 4122 v5")

    xb1, xs1 = pig.derive_xnu_arm64_platform_uuid(ecid, chip_id=0x6050)
    xb2, xs2 = pig.derive_xnu_arm64_platform_uuid(ecid, chip_id=0x6050)
    ok(xb1 == xb2 and xs1 == xs2 and xb1 != pb1, "XNU ARM64 IOPlatformUUID deterministic & domain-separated")
    u_x = uuid.UUID(bytes=xb1)
    ok(u_x.version == 5 and u_x.variant == uuid.RFC_4122, "XNU ARM64 IOPlatformUUID is RFC 4122 v5")


def test_nvram_v3_and_chrp(checks: list[int]) -> None:
    def ok(cond: bool, msg: str) -> None:
        checks[0] += 1
        _check(cond, msg)

    # 1. V3 ('NVV3') round-trip
    mlb = "C02PIANOUNITM3MLB"
    mac = bytes.fromhex("0200ff100042")
    nv3 = pig.v3_pack_identity(mlb=mlb, wifi_mac=mac)
    ok(len(nv3) == 65536 and struct.unpack_from("<I", nv3, 0)[0] == 0x4E565633, "NVV3 header sig 0x4E565633")
    nv3 = pig.v3_set_var(nv3, "boot-args", b"-v keepsyms=1")
    nv3 = pig.v3_set_var(nv3, "backlight-level", b"\x01\x00\xff\x42")
    parsed = pig.parse_nvram_auto(nv3)
    ok(parsed["format"] == "nvv3" and len(parsed["entries"]) == 4, "NVV3 parsed 4 variables")
    by_key = {(e["guid"], e["name"]): e for e in parsed["entries"]}
    efi_g = str(pig.EFI_GLOBAL_GUID).upper()
    sys_g = str(pig.APPLE_SYSTEM_GUID).upper()
    com_g = str(pig.APPLE_COMMON_GUID).upper()
    ok(by_key[(efi_g, "MLB")]["data"] == mlb.encode("ascii") and not by_key[(efi_g, "MLB")]["system"], "NVV3 MLB routed to EFI GUID common")
    ok(by_key[(efi_g, "ROM")]["data"] == mac and not by_key[(efi_g, "ROM")]["system"], "NVV3 ROM routed to EFI GUID common")
    ok(by_key[(sys_g, "boot-args")]["system"] and by_key[(sys_g, "boot-args")]["data"] == b"-v keepsyms=1", "NVV3 boot-args routed to system")
    ok(not by_key[(com_g, "backlight-level")]["system"] and by_key[(com_g, "backlight-level")]["data"] == b"\x01\x00\xff\x42", "NVV3 backlight-level common")

    # Replace/grow/shrink idempotency
    nv3_big = pig.v3_set_var(nv3, f"{efi_g}:MLB", b"C02LONGERMLB0123456789")
    nv3_restored = pig.v3_set_var(nv3_big, f"{efi_g}:MLB", mlb.encode("ascii"))
    ok(pig.v3_parse_vars(nv3_restored)["common_used"] == parsed["common_used"], "NVV3 grow+shrink restores exact used bytes")

    # CRC corruption detection (byte 65 is inside MLB variable data; header=24B + var_hdr=36B + "MLB\0"=4B -> data starts at 64)
    bad_nv3 = bytearray(nv3)
    bad_nv3[65] ^= 0x01
    _expect_error(pig.v3_parse_vars, bytes(bad_nv3))
    checks[0] += 1

    # 2. CHRP round-trip + empty_nvram_proxy parity
    chrp = pig.chrp_pack_empty()
    ok(len(chrp) == 8192 and chrp[0] == 0x70 and chrp[4:9] == b"nvram", "CHRP empty bank valid")
    chrp2 = pig.chrp_set_var(chrp, "ROM", mac)
    chrp2 = pig.chrp_set_var(chrp2, "MLB", mlb.encode("ascii"))
    c_parsed = pig.parse_nvram_auto(chrp2)
    ok(c_parsed["format"] == "chrp" and len(c_parsed["entries"]) == 2, "CHRP parsed 2 variables")
    c_map = {e["name"]: e["data"] for e in c_parsed["entries"]}
    ok(c_map["ROM"] == mac and c_map["MLB"] == mlb.encode("ascii"), "CHRP unescaped 0x00/0xFF ROM and MLB match")
    bad_chrp = bytearray(chrp2)
    bad_chrp[36] ^= 0x01
    _expect_error(pig.chrp_parse_vars, bytes(bad_chrp))
    checks[0] += 1


def test_c11_cross_compat(c_bin: Path, checks: list[int]) -> None:
    checks[0] += 1
    with tempfile.TemporaryDirectory() as td:
        td_p = Path(td)
        id_p = td_p / "IDENTITY.BIN"
        nv_empty_p = td_p / "nvv3_empty.bin"
        nv_exp_p = td_p / "nvv3_expected.bin"

        blob = pig.generate_drid_v2(seed="cross-lang-c11-python-v2")
        id_p.write_bytes(blob)
        info = pig.unpack_drid_v2(blob)

        nv_empty = pig.v3_pack_empty()
        nv_exp = pig.v3_pack_identity(mlb=info["mlb"], wifi_mac=info["wifi_mac"])
        nv_empty_p.write_bytes(nv_empty)
        nv_exp_p.write_bytes(nv_exp)

        cmd = [
            str(c_bin),
            "--cross",
            str(id_p),
            str(nv_empty_p),
            str(nv_exp_p),
            info["ecid_hex"],
            info["wifi_mac"].hex(),
            info["serial"],
            info["mlb"],
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        _check(res.returncode == 0, f"C11 cross-check failed (rc={res.returncode}): {res.stderr}\n{res.stdout}")
        _check("cross=byte-identical" in res.stdout, f"unexpected C11 output: {res.stdout}")
        print(f"  [C11] {res.stdout.strip()}")


def _adt_prop_map(adt_bytes: bytes):
    # Minimal standalone ADT parser matching boot_args.parse()
    def parse_node(buf, at=0):
        nprops, nkids = struct.unpack_from("<II", buf, at)
        at += 8
        props = {}
        for _ in range(nprops):
            name = buf[at : at + 32].split(b"\x00", 1)[0].decode("ascii")
            word = struct.unpack_from("<I", buf, at + 32)[0]
            sz = word & 0x7FFFFFFF
            val = buf[at + 36 : at + 36 + sz]
            _check(name not in props, f"duplicate ADT property: {name}")
            props[name] = val
            at += 36 + ((sz + 3) & ~3)
        kids = []
        for _ in range(nkids):
            kn, at = parse_node(buf, at)
            kids.append(kn)
        return (props, kids), at

    root, end = parse_node(adt_bytes, 0)
    _check(end == len(adt_bytes), f"ADT length mismatch {end} != {len(adt_bytes)}")
    children = {k_props["name"].rstrip(b"\x00").decode("ascii"): (k_props, k_kids) for k_props, k_kids in root[1]}
    return root[0], children


def test_isolated_adt_smoke(src_root: Path, research_root: Path, checks: list[int]) -> None:
    m3_patch = HERE / "adt_per_unit_identity_m3.patch"
    m2_patch = HERE.parent / "wifi-p2p-awdl" / "piano_wifi_erhai_identity_skywalk.patch"
    _check(m3_patch.is_file(), f"missing patch: {m3_patch}")

    with tempfile.TemporaryDirectory(prefix="piano-m3-smoke-") as td:
        stage = Path(td) / "src"
        (stage / "configs").mkdir(parents=True)
        (stage / "tooling" / "adt").mkdir(parents=True)
        shutil.copyfile(src_root / "board.toml", stage / "board.toml")
        os.symlink(src_root / "dts", stage / "dts")
        for p in (src_root / "configs").iterdir():
            if p.name == "k273-adt.toml":
                shutil.copyfile(p, stage / "configs" / p.name)
            else:
                os.symlink(p, stage / "configs" / p.name)
        for p in (src_root / "tooling" / "adt").iterdir():
            if p.name == "make-piano-adt.py":
                shutil.copyfile(p, stage / "tooling" / "adt" / p.name)
            else:
                os.symlink(p, stage / "tooling" / "adt" / p.name)

        subprocess.run(["patch", "-d", str(stage), "-p1", "-i", str(m3_patch)], check=True, capture_output=True)

        env = dict(os.environ, UNIXNU_RESEARCH=str(research_root))
        make_adt = stage / "tooling" / "adt" / "make-piano-adt.py"
        check_syscfg = stage / "tooling" / "adt" / "check-syscfg.py"

        # Case 1: Backward-compatible legacy invocation (no M3 flags)
        adt_legacy = Path(td) / "legacy.adt"
        subprocess.run(
            [sys.executable, str(make_adt), str(adt_legacy), "--unique-chip-id", "47554e5941480001", "--identity", "configs/k273-adt.toml", "--data", "--trust"],
            env=env,
            check=True,
            capture_output=True,
        )
        subprocess.run([sys.executable, str(check_syscfg), str(adt_legacy)], env=env, check=True, capture_output=True)
        r_props, r_kids = _adt_prop_map(adt_legacy.read_bytes())
        ch_props, _ = r_kids["chosen"]
        pr_props, _ = r_kids["product"]
        _check(r_props["serial-number"] == b"DVMPIANO001\x00", "legacy serial preserved")
        _check("mlb-serial-number" not in r_props, "legacy has no mlb-serial-number")
        _check(struct.unpack("<I", pr_props["udid-version"])[0] == 2, "k273-adt.toml sets udid-version = 2")
        _check(len(ch_props["nvram-proxy-data"]) == 8192 and ch_props["nvram-proxy-data"][0] == 0x70, "legacy keeps 8192B CHRP NVRAM")
        checks[0] += 4

        # Case 2: M3 per-unit --identity-bin + --platform-uuid auto + --extra-ram + --addon
        id_file = Path(td) / "IDENTITY.BIN"
        id_blob = pig.generate_drid_v2(seed="smoke-adt-unit-01")
        id_file.write_bytes(id_blob)
        id_info = pig.unpack_drid_v2(id_blob)
        exp_pu_bytes, _ = pig.derive_piano_platform_uuid(id_info["ecid"])

        adt_m3 = Path(td) / "unit_m3.adt"
        subprocess.run(
            [
                sys.executable, str(make_adt), str(adt_m3),
                "--identity", "configs/k273-adt.toml",
                "--identity-bin", str(id_file),
                "--platform-uuid", "auto",
                "--data", "--trust", "--addon", "--extra-ram",
            ],
            env=env,
            check=True,
            capture_output=True,
        )
        subprocess.run([sys.executable, str(check_syscfg), str(adt_m3)], env=env, check=True, capture_output=True)
        r_props, r_kids = _adt_prop_map(adt_m3.read_bytes())
        ch_props, _ = r_kids["chosen"]
        pr_props, _ = r_kids["product"]
        _check(r_props["serial-number"] == id_info["serial"].encode("ascii") + b"\x00", "M3 ADT /serial-number mismatch")
        _check(r_props["mlb-serial-number"] == id_info["mlb"].encode("ascii") + b"\x00", "M3 ADT /mlb-serial-number mismatch")
        _check(struct.unpack("<I", pr_props["udid-version"])[0] == 2, "M3 ADT /product/udid-version != 2")
        _check(ch_props["unique-chip-id"] == id_info["ecid"], "M3 ADT /chosen/unique-chip-id mismatch")
        _check(ch_props["mac-address-wifi0"] == id_info["wifi_mac"], "M3 ADT /chosen/mac-address-wifi0 mismatch")
        _check(ch_props["platform-uuid"] == exp_pu_bytes, "M3 ADT /chosen/platform-uuid mismatch")
        _check(struct.unpack("<I", ch_props["nvram-bank-size"])[0] == 65536, "M3 ADT nvram-bank-size != 65536")
        _check(struct.unpack("<I", ch_props["nvram-raw"])[0] == 0, "M3 ADT missing /chosen/nvram-raw == 0")
        _check("piano-extra-ram" in ch_props and len(ch_props["piano-extra-ram"]) == 384, "M3 ADT missing --extra-ram")

        nv_parsed = pig.v3_parse_vars(ch_props["nvram-proxy-data"])
        nv_map = {(e["guid"], e["name"]): e["data"] for e in nv_parsed["entries"]}
        efi_g = str(pig.EFI_GLOBAL_GUID).upper()
        _check(nv_map[(efi_g, "MLB")] == id_info["mlb"].encode("ascii"), "M3 ADT NVV3 MLB mismatch")
        _check(nv_map[(efi_g, "ROM")] == id_info["wifi_mac"], "M3 ADT NVV3 ROM mismatch")
        checks[0] += 11
        print(f"  [ADT M3] unit={id_info['serial']} mlb={id_info['mlb']} ecid={id_info['ecid_hex']} nvram=NVV3({len(ch_props['nvram-proxy-data'])}B) PASS")

        # Case 3: Stack M2's make-piano-adt.py hunk on top of M3 and test combined CLI flags
        if m2_patch.is_file():
            m2_text = m2_patch.read_text()
            m2_start = m2_text.index("diff --git a/tooling/adt/make-piano-adt.py")
            m2_end = m2_text.index("diff --git a/tooling/k27/")
            m2_adt_patch = Path(td) / "m2_adt.patch"
            m2_adt_patch.write_text(m2_text[m2_start:m2_end])
            subprocess.run(["patch", "-d", str(stage), "-p1", "-i", str(m2_adt_patch)], check=True, capture_output=True)

            wifi_file = Path(td) / "wifi.mac"
            wifi_file.write_text("02:aa:bb:cc:dd:ee\n")
            adt_stack = Path(td) / "stacked.adt"
            subprocess.run(
                [
                    sys.executable, str(make_adt), str(adt_stack),
                    "--identity", "configs/k273-adt.toml",
                    "--identity-bin", str(id_file),
                    "--wifi-address-file", str(wifi_file),
                    "--no-bt-address",
                    "--data", "--trust",
                ],
                env=env,
                check=True,
                capture_output=True,
            )
            subprocess.run([sys.executable, str(check_syscfg), str(adt_stack)], env=env, check=True, capture_output=True)
            _, s_kids = _adt_prop_map(adt_stack.read_bytes())
            s_ch, _ = s_kids["chosen"]
            exp_mac = bytes.fromhex("02aabbccddee")
            _check(s_ch["mac-address-wifi0"] == exp_mac, "stacked --wifi-address-file must override IDENTITY.BIN MAC")
            s_nv = {(e["guid"], e["name"]): e["data"] for e in pig.v3_parse_vars(s_ch["nvram-proxy-data"])["entries"]}
            _check(s_nv[(efi_g, "ROM")] == exp_mac, "stacked NVV3 ROM must follow --wifi-address-file")
            _check("mac-address-bluetooth0" not in s_ch, "stacked --no-bt-address respected")
            checks[0] += 3
            print("  [ADT M2+M3 Stacked] PASS")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--c-host-bin", type=Path, default=None, help="Path to compiled identity_v2_nvram_host binary")
    ap.add_argument("--src", type=Path, default=Path("~/piano-macos-build/Snapdragon8Elite-Hackintosh"))
    ap.add_argument("--research", type=Path, default=Path(os.environ.get("UNIXNU_RESEARCH", "~/piano-macos-build/unixnu-research")))
    ap.add_argument("--skip-adt-smoke", action="store_true")
    args = ap.parse_args()

    checks = [0]
    test_drid_v2_and_invariance(checks)
    test_platform_uuid(checks)
    test_nvram_v3_and_chrp(checks)

    c_bin = args.c_host_bin
    if c_bin is None:
        cand = HERE / "identity_v2_nvram_host"
        if cand.is_file() and os.access(cand, os.X_OK):
            c_bin = cand
    if c_bin is not None:
        test_c11_cross_compat(c_bin, checks)

    if not args.skip_adt_smoke and (args.src / "tooling/adt/make-piano-adt.py").is_file() and shutil.which("dtc"):
        test_isolated_adt_smoke(args.src, args.research, checks)

    print(f"piano_identity_host: PASS checks={checks[0]}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
