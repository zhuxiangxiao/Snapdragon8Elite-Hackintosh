#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Per-unit DRID v2 identity, RFC 4122 platform-uuid, and V3/CHRP NVRAM packer for piano-macos.

Pure Python 3 stdlib tool compatible with:
  - onepluspad-2pro-macos/boot/darwin/DarwinBundle.c (darwin_identity_parse, darwin_nvram_set_var)
  - XNU iokit/Kernel/IONVRAM.cpp + IONVRAMV3Handler.cpp + IONVRAMCHRPHandler.cpp
  - XNU iokit/Kernel/IOPlatformExpert.cpp (IOPlatformExpertDevice::generatePlatformUUID)
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import secrets
import struct
import sys
import uuid
import zlib
from pathlib import Path

DRID_FILE = "EFI/DARWIN/IDENTITY.BIN"
DRID_MAGIC = b"DRID"
DRID_VERSION = 2
DRID_VERSION_V1 = 1
DRID_V2_BYTES = 64
DRID_V1_BYTES = 32
SERIAL_LEN = 10
MLB_LEN = 17
MAC_LEN = 6

# Crockford Base32 alphabet (32 unambiguous uppercase ASCII chars, no I/L/O/U).
CROCKFORD_ALPHABET = "0123456789ABCDEFGHJKMNPQRSTVWXYZ"
_VALID_UPPER_ALNUM = frozenset(b"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ")
PLACEHOLDER_WIFI_MAC = bytes.fromhex("025049414e01")

# XNU NVRAM GUIDs (iokit/Kernel/IONVRAM.cpp:189-197 and DarwinBundle.c:217-223).
APPLE_SYSTEM_GUID = uuid.UUID("40A0DDD2-77F8-4392-B4A3-1E7304206516")
APPLE_COMMON_GUID = uuid.UUID("7C436110-AB2A-4BBB-A880-FE41995C9F82")
EFI_GLOBAL_GUID = uuid.UUID("4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14")
APPLE_WIFI_GUID = uuid.UUID("36C28AB5-6566-4C50-9EBD-CBB920F83843")

# IONVRAMSystemVariableList (XNU iokit/IOKit/IOKitKeysPrivate.h:170-190 / DarwinBundle.c:174-196).
SYSTEM_VARIABLES = frozenset({
    "allow-root-hash-mismatch",
    "auto-boot",
    "auto-boot-halt-stage",
    "base-system-path",
    "boot-args",
    "boot-command",
    "boot-image",
    "bootdelay",
    "com.apple.System.boot-nonce",
    "darkboot",
    "emu",
    "one-time-boot-command",
    "policy-nonce-digests",
    "prevent-restores",
    "prev-lang:kbd",
    "root-live-fs",
    "sep-debug-args",
    "StartupMute",
    "SystemAudioVolume",
    "SystemAudioVolumeExtension",
    "SystemAudioVolumeSaved",
})

# XNU IOPlatformExpertDevice::generatePlatformUUID() ARM64 UUIDv5 namespace (IOPlatformExpert.cpp:2295).
XNU_ARM64_PLATFORM_UUID_NS = uuid.UUID("A6DD4CCB-B5E8-4AF5-ACDD-B6DC6A0542B8")
# Piano domain-separated UUIDv5 namespace for deterministic per-unit platform-uuid generation.
PIANO_PLATFORM_UUID_NS = uuid.uuid5(uuid.NAMESPACE_DNS, "piano.unixnu.org")

# Apple Silicon V3 NVRAM constants (IONVRAMV3Handler.cpp:31-76).
NVRAM_V3_SIGNATURE = 0x4E565633  # 'NVV3' (little-endian u32 -> b"3VVN" in memory)
NVRAM_V3_VERSION = 1
NVRAM_V3_STORE_HDR_BYTES = 24
NVRAM_V3_VAR_HDR_BYTES = 36
NVRAM_V3_VAR_DATA = 0x55AA
NVRAM_V3_VAR_ADDED = 0x7F
NVRAM_V3_DEFAULT_BANK_SIZE = 0x10000
NVRAM_V3_DEFAULT_SYSTEM_SIZE = 0x4000

# Apple CHRP NVRAM constants (IONVRAMCHRPHandler.cpp:31-55 / devicetree.py:empty_nvram_proxy).
NVRAM_CHRP_SIG = 0x70
NVRAM_CHRP_BLOCK_SIZE = 16
NVRAM_CHRP_APPLE_HDR_BYTES = 32
NVRAM_CHRP_PART_HDR_BYTES = 16
NVRAM_CHRP_DEFAULT_BANK_SIZE = 8192
NVRAM_CHRP_DEFAULT_COMMON_SIZE = 2048


class IdentityError(ValueError):
    """Raised when identity or NVRAM input fails structural or cryptographic validation."""


def crc32_ieee(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def parse_ecid(ecid_value: bytes | int | str) -> bytes:
    """Normalize ECID into 8-byte little-endian non-zero bytes."""
    if isinstance(ecid_value, (bytes, bytearray, memoryview)):
        raw = bytes(ecid_value)
        if len(raw) != 8:
            raise IdentityError(f"ECID must be 8 bytes, got {len(raw)}")
    elif isinstance(ecid_value, int):
        if not 0 < ecid_value < (1 << 64):
            raise IdentityError("ECID integer must be nonzero u64")
        raw = ecid_value.to_bytes(8, "little")
    elif isinstance(ecid_value, str):
        s = ecid_value.strip()
        if s.lower().startswith("0x"):
            s = s[2:]
        if not s or len(s) > 16:
            raise IdentityError(f"Invalid ECID hex string: {ecid_value!r}")
        try:
            val = int(s, 16)
        except ValueError as exc:
            raise IdentityError(f"Invalid ECID hex string: {ecid_value!r}") from exc
        if not 0 < val < (1 << 64):
            raise IdentityError("ECID must be nonzero u64")
        raw = val.to_bytes(8, "little")
    else:
        raise IdentityError(f"Unsupported ECID type: {type(ecid_value).__name__}")
    if not any(raw):
        raise IdentityError("ECID must not be all zeros")
    return raw


def ecid_to_hex(ecid: bytes) -> str:
    """Format 8-byte little-endian ECID as 16-char lowercase hex u64 string."""
    raw = parse_ecid(ecid)
    return f"{int.from_bytes(raw, 'little'):016x}"


def parse_mac(mac_value: bytes | str, *, allow_placeholder: bool = True) -> bytes:
    """Normalize Wi-Fi MAC/ROM into 6 unicast non-zero bytes."""
    if isinstance(mac_value, (bytes, bytearray, memoryview)):
        raw = bytes(mac_value)
    elif isinstance(mac_value, str):
        s = mac_value.strip()
        if ":" in s or "-" in s:
            sep = ":" if ":" in s else "-"
            parts = s.split(sep)
            if len(parts) != 6 or not all(len(p) == 2 for p in parts):
                raise IdentityError(f"Invalid MAC string: {mac_value!r}")
            try:
                raw = bytes(int(p, 16) for p in parts)
            except ValueError as exc:
                raise IdentityError(f"Invalid MAC string: {mac_value!r}") from exc
        else:
            if len(s) != 12:
                raise IdentityError(f"Invalid MAC hex string: {mac_value!r}")
            try:
                raw = bytes.fromhex(s)
            except ValueError as exc:
                raise IdentityError(f"Invalid MAC hex string: {mac_value!r}") from exc
    else:
        raise IdentityError(f"Unsupported MAC type: {type(mac_value).__name__}")

    if len(raw) != MAC_LEN:
        raise IdentityError(f"MAC must be 6 bytes, got {len(raw)}")
    if raw[0] & 1:
        raise IdentityError("MAC must be unicast (LSB of first byte must be 0)")
    if not any(raw) or raw == b"\xff" * MAC_LEN:
        raise IdentityError("MAC must not be all zeros or broadcast")
    if not allow_placeholder and raw == PLACEHOLDER_WIFI_MAC:
        raise IdentityError("MAC must not be the shared placeholder 02:50:49:41:4e:01")
    return raw


def format_mac(mac: bytes) -> str:
    raw = parse_mac(mac)
    return ":".join(f"{b:02x}" for b in raw)


def check_token(value: str | bytes, length: int, label: str) -> bytes:
    raw = value.encode("ascii") if isinstance(value, str) else bytes(value)
    if len(raw) != length or any(b not in _VALID_UPPER_ALNUM for b in raw):
        raise IdentityError(f"{label} must be {length} uppercase ASCII alphanumeric characters")
    return raw


def _random_crockford(length: int) -> str:
    return "".join(secrets.choice(CROCKFORD_ALPHABET) for _ in range(length))


def _deterministic_crockford(seed_digest: bytes, domain: bytes, length: int) -> str:
    out = []
    counter = 0
    while len(out) < length:
        block = hashlib.sha256(b"piano-token:" + domain + b":" + seed_digest + struct.pack("<I", counter)).digest()
        for b in block:
            if b < 224:  # rejection sampling: 224 = 7 * 32, zero modulo bias
                out.append(CROCKFORD_ALPHABET[b & 31])
                if len(out) == length:
                    break
        counter += 1
    return "".join(out)


def pack_drid_v2(ecid: bytes | int | str, wifi_mac: bytes | str, serial: str | bytes, mlb: str | bytes) -> bytes:
    """Pack a 64-byte DRID v2 IDENTITY.BIN record matching DarwinBundle.c::darwin_identity_parse()."""
    ecid_b = parse_ecid(ecid)
    mac_b = parse_mac(wifi_mac)
    serial_b = check_token(serial, SERIAL_LEN, "serial")
    mlb_b = check_token(mlb, MLB_LEN, "MLB")
    body = (
        DRID_MAGIC
        + struct.pack("<HH", DRID_VERSION, 0)
        + ecid_b
        + mac_b
        + bytes(6)
        + serial_b
        + mlb_b
        + bytes(5)
    )
    assert len(body) == 60
    return body + struct.pack("<I", crc32_ieee(body))


def unpack_drid_v2(data: bytes | bytearray | memoryview) -> dict:
    """Parse and validate a 64-byte DRID v2 IDENTITY.BIN record."""
    raw = bytes(data)
    if len(raw) != DRID_V2_BYTES:
        raise IdentityError(f"size: expected {DRID_V2_BYTES} bytes, got {len(raw)}")
    if raw[:4] != DRID_MAGIC:
        raise IdentityError("format: invalid magic")
    ver, res = struct.unpack_from("<HH", raw, 4)
    if ver != DRID_VERSION or res != 0:
        raise IdentityError(f"format: unsupported version/reserved ({ver}, {res})")
    expected_crc = crc32_ieee(raw[:60])
    actual_crc = struct.unpack_from("<I", raw, 60)[0]
    if expected_crc != actual_crc:
        raise IdentityError(f"checksum: expected 0x{expected_crc:08x}, got 0x{actual_crc:08x}")
    if any(raw[22:28]) or any(raw[55:60]):
        raise IdentityError("format: reserved padding must be zero")
    ecid_b = parse_ecid(raw[8:16])
    mac_b = parse_mac(raw[16:22])
    serial_s = check_token(raw[28:38], SERIAL_LEN, "serial").decode("ascii")
    mlb_s = check_token(raw[38:55], MLB_LEN, "MLB").decode("ascii")
    return {
        "version": DRID_VERSION,
        "ecid": ecid_b,
        "ecid_u64": int.from_bytes(ecid_b, "little"),
        "ecid_hex": ecid_to_hex(ecid_b),
        "wifi_mac": mac_b,
        "wifi_mac_str": format_mac(mac_b),
        "serial": serial_s,
        "mlb": mlb_s,
        "crc32": actual_crc,
    }


def _unpack_drid_v1(data: bytes) -> tuple[bytes, bytes]:
    if len(data) != DRID_V1_BYTES or data[:4] != DRID_MAGIC:
        raise IdentityError("format: not a v1 identity file")
    ver, res = struct.unpack_from("<HH", data, 4)
    if ver != DRID_VERSION_V1 or res != 0 or any(data[22:28]):
        raise IdentityError("format: invalid v1 header or padding")
    if struct.unpack_from("<I", data, 28)[0] != crc32_ieee(data[:28]):
        raise IdentityError("checksum: v1 identity checksum mismatch")
    return parse_ecid(data[8:16]), parse_mac(data[16:22])


def generate_drid_v2(
    *,
    seed: str | bytes | None = None,
    ecid: bytes | int | str | None = None,
    wifi_mac: bytes | str | None = None,
    serial: str | None = None,
    mlb: str | None = None,
    deterministic: bool = False,
) -> bytes:
    """Generate a 64-byte DRID v2 IDENTITY.BIN (random CSPRNG or deterministic from seed/ecid)."""
    seed_digest = None
    if seed is not None:
        seed_raw = seed.encode("utf-8") if isinstance(seed, str) else bytes(seed)
        seed_digest = hashlib.sha256(b"piano-drid-v2-seed:" + seed_raw).digest()
        deterministic = True

    if ecid is not None:
        ecid_b = parse_ecid(ecid)
        if seed_digest is None and deterministic:
            seed_digest = hashlib.sha256(b"piano-drid-v2-ecid:" + ecid_b).digest()
    elif seed_digest is not None:
        ctr = 0
        ecid_b = bytes(8)
        while not any(ecid_b) or ecid_b == b"\xff" * 8:
            ecid_b = hashlib.sha256(seed_digest + b":ecid:" + struct.pack("<I", ctr)).digest()[:8]
            ctr += 1
    else:
        ecid_b = bytes(8)
        while not any(ecid_b) or ecid_b == b"\xff" * 8:
            ecid_b = secrets.token_bytes(8)

    if wifi_mac is not None:
        mac_b = parse_mac(wifi_mac, allow_placeholder=False)
    elif seed_digest is not None:
        ctr = 0
        while True:
            cand = bytearray(hashlib.sha256(seed_digest + b":mac:" + struct.pack("<I", ctr)).digest()[:6])
            cand[0] = (cand[0] | 0x02) & ~0x01
            mac_b = bytes(cand)
            if any(mac_b) and mac_b != b"\xff" * 6 and mac_b != PLACEHOLDER_WIFI_MAC:
                break
            ctr += 1
    else:
        while True:
            cand = bytearray(secrets.token_bytes(6))
            cand[0] = (cand[0] | 0x02) & ~0x01
            mac_b = bytes(cand)
            if any(mac_b) and mac_b != b"\xff" * 6 and mac_b != PLACEHOLDER_WIFI_MAC:
                break

    if serial is not None:
        serial_s = check_token(serial, SERIAL_LEN, "serial").decode("ascii")
    elif seed_digest is not None:
        serial_s = _deterministic_crockford(seed_digest, b"serial", SERIAL_LEN)
    else:
        serial_s = _random_crockford(SERIAL_LEN)

    if mlb is not None:
        mlb_s = check_token(mlb, MLB_LEN, "MLB").decode("ascii")
    elif seed_digest is not None:
        mlb_s = _deterministic_crockford(seed_digest, b"mlb", MLB_LEN)
    else:
        mlb_s = _random_crockford(MLB_LEN)

    return pack_drid_v2(ecid_b, mac_b, serial_s, mlb_s)


def ensure_drid_v2(existing: bytes | None = None, **gen_kwargs) -> bytes:
    """Return valid 64-byte DRID v2 bytes while enforcing ECID invariance on existing files."""
    if existing is None:
        return generate_drid_v2(**gen_kwargs)
    raw = bytes(existing)
    if len(raw) == DRID_V2_BYTES:
        unpack_drid_v2(raw)
        return raw
    if len(raw) == DRID_V1_BYTES:
        ecid_b, mac_b = _unpack_drid_v1(raw)
        return generate_drid_v2(ecid=ecid_b, wifi_mac=mac_b, **gen_kwargs)
    raise IdentityError(f"Existing identity file has unrecognized size {len(raw)}; refusing silent regeneration")


def derive_piano_platform_uuid(ecid: bytes | int | str) -> tuple[bytes, str]:
    """Derive deterministic RFC 4122 UUIDv5 from ECID + 'piano' domain separator."""
    ecid_b = parse_ecid(ecid)
    digest = bytearray(hashlib.sha1(PIANO_PLATFORM_UUID_NS.bytes + b"piano\x00" + ecid_b).digest()[:16])
    digest[6] = (digest[6] & 0x0F) | 0x50
    digest[8] = (digest[8] & 0x3F) | 0x80
    u = uuid.UUID(bytes=bytes(digest))
    return u.bytes, str(u).upper()


def derive_xnu_arm64_platform_uuid(ecid: bytes | int | str, chip_id: int = 0x6050) -> tuple[bytes, str]:
    """Mirror live XNU IOPlatformExpertDevice::generatePlatformUUID() for ARM64."""
    ecid_b = parse_ecid(ecid)
    if not 0 < chip_id < (1 << 32):
        raise IdentityError("chip_id must be nonzero u32")
    digest = bytearray(
        hashlib.sha1(
            XNU_ARM64_PLATFORM_UUID_NS.bytes + ecid_b + struct.pack("<I", chip_id)
        ).digest()[:16]
    )
    digest[6] = (digest[6] & 0x0F) | 0x50
    digest[8] = (digest[8] & 0x3F) | 0x80
    u = uuid.UUID(bytes=bytes(digest))
    return u.bytes, str(u).upper()


def parse_nvram_key(name: str, default_guid: uuid.UUID = APPLE_COMMON_GUID) -> tuple[uuid.UUID, str]:
    """Mirror XNU IONVRAM.cpp parseVariableName()."""
    if not name or "=" in name:
        raise IdentityError(f"Invalid NVRAM variable name: {name!r}")
    if len(name) > 37 and name[36] == ":":
        try:
            parsed = uuid.UUID(name[:36])
            sub = name[37:]
            if sub:
                return parsed, sub
        except ValueError:
            pass
    return default_guid, name


def v3_pack_empty(
    bank_size: int = NVRAM_V3_DEFAULT_BANK_SIZE,
    system_size: int = NVRAM_V3_DEFAULT_SYSTEM_SIZE,
    generation: int = 1,
) -> bytes:
    """Create an empty Apple Silicon V3 ('NVV3') NVRAM image."""
    if bank_size < NVRAM_V3_STORE_HDR_BYTES or bank_size > 0xFFFFFFFF:
        raise IdentityError(f"Invalid V3 NVRAM bank size: {bank_size}")
    if system_size < 0 or system_size > bank_size:
        raise IdentityError(f"Invalid V3 system_size {system_size} for bank_size {bank_size}")
    common_raw = bank_size - system_size
    if common_raw < NVRAM_V3_STORE_HDR_BYTES:
        raise IdentityError(f"V3 common region raw size {common_raw} < {NVRAM_V3_STORE_HDR_BYTES}")
    buf = bytearray(b"\xff" * bank_size)
    struct.pack_into(
        "<IIIBBBBII",
        buf,
        0,
        NVRAM_V3_SIGNATURE,
        bank_size,
        generation,
        0,
        0,
        NVRAM_V3_VERSION,
        0,
        system_size,
        common_raw,
    )
    return bytes(buf)


def v3_parse_vars(image: bytes) -> dict:
    """Parse and validate an Apple Silicon V3 ('NVV3') NVRAM image."""
    if len(image) < NVRAM_V3_STORE_HDR_BYTES:
        raise IdentityError("V3 NVRAM image truncated")
    sig, sz, gen, state, flags, ver, _res, sys_cap, com_raw = struct.unpack_from("<IIIBBBBII", image, 0)
    if sig != NVRAM_V3_SIGNATURE or ver != NVRAM_V3_VERSION or sz != len(image):
        raise IdentityError(f"Invalid V3 store header (sig=0x{sig:08x}, ver={ver}, size={sz} vs {len(image)})")
    if com_raw < NVRAM_V3_STORE_HDR_BYTES or sys_cap > sz or sys_cap + com_raw != sz:
        raise IdentityError("Invalid V3 system/common capacities")
    com_cap = com_raw - NVRAM_V3_STORE_HDR_BYTES

    off = NVRAM_V3_STORE_HDR_BYTES
    sys_used = 0
    com_used = 0
    entries = []
    seen = set()

    while off < sz:
        if image[off] == 0xFF:
            if any(b != 0xFF for b in image[off:]):
                raise IdentityError(f"V3 NVRAM non-0xFF byte in free tail starting at {off}")
            break
        if sz - off <= NVRAM_V3_VAR_HDR_BYTES:
            raise IdentityError(f"V3 NVRAM truncated variable header at {off}")
        start_id, vstate, _vres, attrs, nsz, dsz, guid_b, crc = struct.unpack_from("<HBBIII16sI", image, off)
        if start_id != NVRAM_V3_VAR_DATA or vstate != NVRAM_V3_VAR_ADDED:
            raise IdentityError(f"V3 NVRAM invalid variable header at {off} (startId=0x{start_id:04x}, state=0x{vstate:02x})")
        if nsz < 2 or nsz > sz - off - NVRAM_V3_VAR_HDR_BYTES or dsz > sz - off - NVRAM_V3_VAR_HDR_BYTES - nsz:
            raise IdentityError(f"V3 NVRAM invalid variable lengths at {off}")
        name_off = off + NVRAM_V3_VAR_HDR_BYTES
        name_raw = image[name_off : name_off + nsz]
        if name_raw[-1] != 0 or b"\x00" in name_raw[:-1] or b"=" in name_raw[:-1]:
            raise IdentityError(f"V3 NVRAM malformed variable name at {off}")
        vname = name_raw[:-1].decode("utf-8", "strict")
        vdata = image[name_off + nsz : name_off + nsz + dsz]
        if crc32_ieee(vdata) != crc:
            raise IdentityError(f"V3 NVRAM CRC-32 mismatch on {vname}")

        vlen = NVRAM_V3_VAR_HDR_BYTES + nsz + dsz
        guid_obj = uuid.UUID(bytes=guid_b)
        in_sys = (sys_cap != 0) and (guid_obj == APPLE_SYSTEM_GUID)
        if in_sys:
            sys_used += vlen
            if sys_used > sys_cap:
                raise IdentityError("V3 NVRAM system region capacity exceeded")
        else:
            com_used += vlen
            if com_used > com_cap:
                raise IdentityError("V3 NVRAM common region capacity exceeded")
        key = (str(guid_obj).upper(), vname)
        if key in seen:
            raise IdentityError(f"V3 NVRAM duplicate variable {key[0]}:{key[1]}")
        seen.add(key)
        entries.append(
            {
                "offset": off,
                "length": vlen,
                "attributes": attrs,
                "guid": key[0],
                "name": vname,
                "data": vdata,
                "system": in_sys,
            }
        )
        off += vlen

    return {
        "format": "nvv3",
        "size": sz,
        "generation": gen,
        "state": state,
        "flags": flags,
        "system_cap": sys_cap,
        "common_cap": com_cap,
        "system_used": sys_used,
        "common_used": com_used,
        "used_end": off,
        "entries": entries,
    }


def v3_set_var(image: bytes | bytearray, name: str, value: bytes) -> bytes:
    """Insert or replace a variable in an Apple Silicon V3 NVRAM image (matching DarwinBundle.c)."""
    parsed = v3_parse_vars(bytes(image))
    sz = parsed["size"]
    sys_cap = parsed["system_cap"]
    com_cap = parsed["common_cap"]

    raw_guid, var_name = parse_nvram_key(name, APPLE_COMMON_GUID)
    var_name_b = var_name.encode("utf-8")
    if not var_name_b or len(var_name_b) + 1 > sz - NVRAM_V3_VAR_HDR_BYTES:
        raise IdentityError("V3 NVRAM variable name too long")
    if len(value) > sz - NVRAM_V3_VAR_HDR_BYTES - (len(var_name_b) + 1):
        raise IdentityError("V3 NVRAM variable value too large")

    is_sys_var = (raw_guid == APPLE_SYSTEM_GUID) or (var_name in SYSTEM_VARIABLES)
    if sys_cap != 0:
        dest_guid = APPLE_SYSTEM_GUID if is_sys_var else raw_guid
    else:
        dest_guid = APPLE_COMMON_GUID if is_sys_var else raw_guid
    dest_is_sys = (sys_cap != 0) and is_sys_var
    dest_guid_str = str(dest_guid).upper()

    existing = next((e for e in parsed["entries"] if e["guid"] == dest_guid_str and e["name"] == var_name), None)
    match_off = existing["offset"] if existing else parsed["used_end"]
    match_len = existing["length"] if existing else 0
    new_len = NVRAM_V3_VAR_HDR_BYTES + len(var_name_b) + 1 + len(value)

    cap = sys_cap if dest_is_sys else com_cap
    used = parsed["system_used"] if dest_is_sys else parsed["common_used"]
    if new_len > cap - (used - match_len):
        raise IdentityError("V3 NVRAM target region out of space")

    buf = bytearray(image)
    used_end = parsed["used_end"]
    if existing and new_len != match_len:
        tail = bytes(buf[match_off + match_len : used_end])
        buf[match_off + new_len : match_off + new_len + len(tail)] = tail

    struct.pack_into(
        "<HBBIII16sI",
        buf,
        match_off,
        NVRAM_V3_VAR_DATA,
        NVRAM_V3_VAR_ADDED,
        0,
        0,
        len(var_name_b) + 1,
        len(value),
        dest_guid.bytes,
        crc32_ieee(value),
    )
    name_pos = match_off + NVRAM_V3_VAR_HDR_BYTES
    buf[name_pos : name_pos + len(var_name_b) + 1] = var_name_b + b"\x00"
    val_pos = name_pos + len(var_name_b) + 1
    if value:
        buf[val_pos : val_pos + len(value)] = value
    new_used_end = used_end - match_len + new_len
    buf[new_used_end:] = b"\xff" * (sz - new_used_end)
    return bytes(buf)


def v3_pack_identity(
    *,
    mlb: str | None = None,
    wifi_mac: bytes | str | None = None,
    bank_size: int = NVRAM_V3_DEFAULT_BANK_SIZE,
    system_size: int = NVRAM_V3_DEFAULT_SYSTEM_SIZE,
    extra_vars: dict[str, bytes] | None = None,
) -> bytes:
    """Create a V3 NVRAM image seeded with 4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:{MLB,ROM}."""
    nv = v3_pack_empty(bank_size=bank_size, system_size=system_size)
    if mlb is not None:
        mlb_b = check_token(mlb, MLB_LEN, "MLB")
        nv = v3_set_var(nv, f"{str(EFI_GLOBAL_GUID).upper()}:MLB", mlb_b)
    if wifi_mac is not None:
        mac_b = parse_mac(wifi_mac)
        nv = v3_set_var(nv, f"{str(EFI_GLOBAL_GUID).upper()}:ROM", mac_b)
    if extra_vars:
        for k, v in extra_vars.items():
            nv = v3_set_var(nv, k, v)
    return nv


def _chrp_header(name: bytes, total_size: int) -> bytes:
    if total_size < NVRAM_CHRP_PART_HDR_BYTES or total_size % NVRAM_CHRP_BLOCK_SIZE:
        raise IdentityError(f"CHRP partition size {total_size} must be >= 16 and 16-byte aligned")
    raw = bytearray(struct.pack("<BBH12s", NVRAM_CHRP_SIG, 0, total_size // NVRAM_CHRP_BLOCK_SIZE, name))
    cksum = sum(raw)
    while cksum > 0xFF:
        cksum = (cksum & 0xFF) + (cksum >> 8)
    raw[1] = cksum & 0xFF
    return bytes(raw)


def _chrp_checksum(hdr: bytes) -> int:
    s = hdr[0] + sum(hdr[2:16])
    while s > 0xFF:
        s = (s & 0xFF) + (s >> 8)
    return s & 0xFF


def chrp_escape(data: bytes) -> bytes:
    """Escape 0x00 and 0xFF runs per IONVRAMCHRPHandler::escapeDataToData() (without trailing NUL)."""
    out = bytearray()
    i = 0
    n = len(data)
    while i < n:
        b = data[i]
        if b in (0x00, 0xFF):
            run = 1
            while i + run < n and run < 0x7F and data[i + run] == b:
                run += 1
            out.append(0xFF)
            out.append((b & 0x80) | run)
            i += run
        else:
            out.append(b)
            i += 1
    return bytes(out)


def chrp_unescape(escaped: bytes) -> bytes:
    """Unescape CHRP OSData encoding per IONVRAMCHRPHandler::unescapeBytesToData()."""
    out = bytearray()
    i = 0
    n = len(escaped)
    while i < n:
        b = escaped[i]
        i += 1
        if b == 0xFF:
            if i >= n:
                raise IdentityError("CHRP escaped data truncated after 0xFF")
            code = escaped[i]
            i += 1
            if code == 0:
                raise IdentityError("CHRP invalid 0xFF 0x00 escape sequence")
            count = code & 0x7F
            val = 0xFF if (code & 0x80) else 0x00
            out.extend([val] * count)
        else:
            out.append(b)
    return bytes(out)


def chrp_pack_empty(
    bank_size: int = NVRAM_CHRP_DEFAULT_BANK_SIZE,
    common_data_size: int = NVRAM_CHRP_DEFAULT_COMMON_SIZE,
    system_data_size: int = 0,
    generation: int = 0,
) -> bytes:
    """Create a CHRP NVRAM bank compatible with devicetree.py::empty_nvram_proxy() and IONVRAMCHRPHandler."""
    if bank_size < 64 or bank_size % NVRAM_CHRP_BLOCK_SIZE:
        raise IdentityError(f"CHRP bank size {bank_size} must be >= 64 and 16-byte aligned")
    if common_data_size <= 0 or common_data_size % NVRAM_CHRP_BLOCK_SIZE:
        raise IdentityError("CHRP common_data_size must be positive and 16-byte aligned")
    if system_data_size < 0 or system_data_size % NVRAM_CHRP_BLOCK_SIZE:
        raise IdentityError("CHRP system_data_size must be >= 0 and 16-byte aligned")

    common_total = NVRAM_CHRP_PART_HDR_BYTES + common_data_size
    system_total = (NVRAM_CHRP_PART_HDR_BYTES + system_data_size) if system_data_size > 0 else 0
    used_before_free = NVRAM_CHRP_APPLE_HDR_BYTES + common_total + system_total
    if used_before_free + NVRAM_CHRP_PART_HDR_BYTES > bank_size:
        raise IdentityError("CHRP bank_size too small for requested partitions")

    image = bytearray(bank_size)
    image[0:16] = _chrp_header(b"nvram", NVRAM_CHRP_APPLE_HDR_BYTES)
    struct.pack_into("<I", image, 20, generation)

    off = NVRAM_CHRP_APPLE_HDR_BYTES
    image[off : off + 16] = _chrp_header(b"common", common_total)
    off += common_total
    if system_total:
        image[off : off + 16] = _chrp_header(b"system", system_total)
        off += system_total
    image[off : off + 16] = _chrp_header(b"free", bank_size - off)
    struct.pack_into("<I", image, 16, zlib.adler32(image[20:]) & 0xFFFFFFFF)
    return bytes(image)


def chrp_parse_vars(image: bytes) -> dict:
    """Parse and verify a CHRP NVRAM bank (matching IONVRAMCHRPHandler.cpp)."""
    if len(image) < NVRAM_CHRP_APPLE_HDR_BYTES or len(image) % NVRAM_CHRP_BLOCK_SIZE:
        raise IdentityError("CHRP NVRAM image size invalid")
    if image[0] != NVRAM_CHRP_SIG or image[4:9] != b"nvram":
        raise IdentityError("CHRP header missing 'nvram' signature")
    if image[1] != _chrp_checksum(image[:16]):
        raise IdentityError("CHRP header checksum mismatch")
    hdr_adler, gen = struct.unpack_from("<II", image, 16)
    calc_adler = zlib.adler32(image[20:]) & 0xFFFFFFFF
    if hdr_adler != calc_adler:
        raise IdentityError(f"CHRP Adler-32 mismatch: header=0x{hdr_adler:08x}, calc=0x{calc_adler:08x}")

    off = 0
    common_span = None
    system_span = None
    while off < len(image):
        if off + NVRAM_CHRP_PART_HDR_BYTES > len(image):
            raise IdentityError("CHRP truncated partition header")
        part_hdr = image[off : off + 16]
        if part_hdr[0] != NVRAM_CHRP_SIG or part_hdr[1] != _chrp_checksum(part_hdr):
            raise IdentityError(f"CHRP invalid partition header at {off}")
        plen = struct.unpack_from("<H", part_hdr, 2)[0] * NVRAM_CHRP_BLOCK_SIZE
        if plen < NVRAM_CHRP_PART_HDR_BYTES or off + plen > len(image):
            raise IdentityError(f"CHRP invalid partition length at {off}")
        pname = part_hdr[4:16].split(b"\x00", 1)[0]
        if pname in (b"common", b"2common"):
            common_span = (off + 16, plen - 16)
        elif pname in (b"system", b"2system"):
            system_span = (off + 16, plen - 16)
        off += plen

    if common_span is None:
        raise IdentityError("CHRP image missing common partition")

    def parse_region(start: int, size: int, is_sys: bool):
        region = image[start : start + size]
        pos = 0
        items = []
        while pos < size and region[pos] != 0:
            eq = region.find(b"=", pos)
            if eq < 0:
                raise IdentityError("CHRP missing '=' in variable entry")
            nul = region.find(b"\x00", eq + 1)
            if nul < 0:
                raise IdentityError("CHRP missing NUL terminator in variable entry")
            key = region[pos:eq].decode("utf-8", "strict")
            raw_val = chrp_unescape(region[eq + 1 : nul])
            items.append({"name": key, "data": raw_val, "system": is_sys, "raw_len": nul - pos + 1})
            pos = nul + 1
        return items, pos

    com_items, com_used = parse_region(*common_span, False)
    sys_items, sys_used = parse_region(*system_span, True) if system_span else ([], 0)
    return {
        "format": "chrp",
        "size": len(image),
        "generation": gen,
        "common_span": common_span,
        "system_span": system_span,
        "common_used": com_used,
        "system_used": sys_used,
        "entries": com_items + sys_items,
    }


def chrp_set_var(image: bytes, name: str, value: bytes) -> bytes:
    """Insert or replace a raw OSData variable in a CHRP NVRAM image."""
    if not name or "=" in name:
        raise IdentityError(f"Invalid CHRP variable name: {name!r}")
    parsed = chrp_parse_vars(image)
    is_sys = parsed["system_span"] is not None and name in SYSTEM_VARIABLES
    span = parsed["system_span"] if is_sys else parsed["common_span"]
    existing = [e for e in parsed["entries"] if e["system"] == is_sys]
    updated = [e for e in existing if e["name"] != name]
    updated.append({"name": name, "data": value, "system": is_sys})

    encoded = bytearray()
    for e in updated:
        encoded += e["name"].encode("utf-8") + b"=" + chrp_escape(e["data"]) + b"\x00"
    start, size = span
    if len(encoded) > size:
        raise IdentityError(f"CHRP partition out of space ({len(encoded)} > {size})")
    buf = bytearray(image)
    buf[start : start + size] = encoded + bytes(size - len(encoded))
    struct.pack_into("<I", buf, 16, zlib.adler32(buf[20:]) & 0xFFFFFFFF)
    return bytes(buf)


def parse_nvram_auto(image: bytes) -> dict:
    """Detect NVRAM format ('NVV3' vs CHRP) mirroring IODTNVRAM::initImageFormat()."""
    if len(image) >= NVRAM_V3_STORE_HDR_BYTES:
        sig, _, _, _, _, ver, _, _, _ = struct.unpack_from("<IIIBBBBII", image, 0)
        if sig == NVRAM_V3_SIGNATURE and ver == NVRAM_V3_VERSION:
            return v3_parse_vars(image)
    return chrp_parse_vars(image)


def _atomic_write_bytes(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f".{path.name}.tmp.{os.getpid()}")
    tmp.write_bytes(data)
    tmp.replace(path)


def _identity_summary(info: dict, chip_id: int = 0x6050) -> dict:
    piano_uuid_b, piano_uuid_s = derive_piano_platform_uuid(info["ecid"])
    xnu_uuid_b, xnu_uuid_s = derive_xnu_arm64_platform_uuid(info["ecid"], chip_id=chip_id)
    return {
        "version": info["version"],
        "ecid_hex": info["ecid_hex"],
        "wifi_mac": info["wifi_mac_str"],
        "serial": info["serial"],
        "mlb": info["mlb"],
        "crc32": f"0x{info['crc32']:08x}",
        "piano_platform_uuid": piano_uuid_s,
        "piano_platform_uuid_hex": piano_uuid_b.hex(),
        "xnu_arm64_platform_uuid": xnu_uuid_s,
        "xnu_arm64_platform_uuid_hex": xnu_uuid_b.hex(),
    }


def _cmd_generate(args: argparse.Namespace) -> int:
    out_path: Path = args.out
    if out_path.exists() and not args.force_regenerate:
        if args.ensure:
            existing = out_path.read_bytes()
            blob = ensure_drid_v2(
                existing,
                seed=args.seed,
                ecid=args.ecid,
                wifi_mac=args.wifi_mac,
                serial=args.serial,
                mlb=args.mlb,
                deterministic=args.deterministic,
            )
            if blob != existing:
                _atomic_write_bytes(out_path, blob)
                action = "upgraded_v1_to_v2"
            else:
                action = "preserved_existing_v2"
            info = unpack_drid_v2(blob)
            summary = _identity_summary(info, chip_id=args.chip_id)
            summary["action"] = action
            summary["path"] = str(out_path)
            print(json.dumps(summary, indent=2))
            return 0
        raise SystemExit(
            f"INVARIANCE GUARD: refusing to overwrite existing {out_path} without --force-regenerate "
            "(changing ECID invalidates IOPlatformUUID, Bluetooth keys, Keychain, and FairPlay/ADI state)"
        )

    blob = generate_drid_v2(
        seed=args.seed,
        ecid=args.ecid,
        wifi_mac=args.wifi_mac,
        serial=args.serial,
        mlb=args.mlb,
        deterministic=args.deterministic,
    )
    _atomic_write_bytes(out_path, blob)
    info = unpack_drid_v2(blob)
    summary = _identity_summary(info, chip_id=args.chip_id)
    summary["action"] = "generated"
    summary["path"] = str(out_path)
    print(json.dumps(summary, indent=2))
    return 0


def _cmd_inspect(args: argparse.Namespace) -> int:
    info = unpack_drid_v2(args.input.read_bytes())
    summary = _identity_summary(info, chip_id=args.chip_id)
    print(json.dumps(summary, indent=2))
    return 0


def _cmd_platform_uuid(args: argparse.Namespace) -> int:
    ecid_b = parse_ecid(args.ecid)
    p_b, p_s = derive_piano_platform_uuid(ecid_b)
    x_b, x_s = derive_xnu_arm64_platform_uuid(ecid_b, chip_id=args.chip_id)
    print(
        json.dumps(
            {
                "ecid_hex": ecid_to_hex(ecid_b),
                "chip_id": f"0x{args.chip_id:04x}",
                "piano_platform_uuid": p_s,
                "piano_platform_uuid_hex": p_b.hex(),
                "xnu_arm64_platform_uuid": x_s,
                "xnu_arm64_platform_uuid_hex": x_b.hex(),
            },
            indent=2,
        )
    )
    return 0


def _cmd_nvram_pack(args: argparse.Namespace) -> int:
    mlb = args.mlb
    wifi_mac = args.wifi_mac
    if args.identity_bin:
        info = unpack_drid_v2(args.identity_bin.read_bytes())
        mlb = mlb or info["mlb"]
        wifi_mac = wifi_mac or info["wifi_mac"]

    if args.format == "v3":
        nv = v3_pack_identity(mlb=mlb, wifi_mac=wifi_mac, bank_size=args.bank_size or NVRAM_V3_DEFAULT_BANK_SIZE)
        for item in args.var:
            k, v = item.split("=", 1)
            nv = v3_set_var(nv, k, v.encode("utf-8"))
    else:
        nv = chrp_pack_empty(bank_size=args.bank_size or NVRAM_CHRP_DEFAULT_BANK_SIZE)
        if mlb is not None:
            nv = chrp_set_var(nv, "MLB", check_token(mlb, MLB_LEN, "MLB"))
        if wifi_mac is not None:
            nv = chrp_set_var(nv, "ROM", parse_mac(wifi_mac))
        for item in args.var:
            k, v = item.split("=", 1)
            nv = chrp_set_var(nv, k, v.encode("utf-8"))

    _atomic_write_bytes(args.out, nv)
    parsed = parse_nvram_auto(nv)
    print(json.dumps({"path": str(args.out), "format": parsed["format"], "size": parsed["size"], "vars": len(parsed["entries"])}, indent=2))
    return 0


def _cmd_nvram_inspect(args: argparse.Namespace) -> int:
    parsed = parse_nvram_auto(args.input.read_bytes())
    out = {
        "format": parsed["format"],
        "size": parsed["size"],
        "generation": parsed["generation"],
        "common_used": parsed["common_used"],
        "system_used": parsed["system_used"],
        "entries": [
            {
                "guid": e.get("guid", str(APPLE_SYSTEM_GUID if e["system"] else APPLE_COMMON_GUID).upper()),
                "name": e["name"],
                "len": len(e["data"]),
                "data_hex": e["data"].hex(),
                "system": e["system"],
            }
            for e in parsed["entries"]
        ],
    }
    print(json.dumps(out, indent=2))
    return 0


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)

    g = sub.add_parser("generate", help="Generate or ensure a 64-byte DRID v2 IDENTITY.BIN")
    g.add_argument("--out", type=Path, required=True)
    g.add_argument("--seed", help="Deterministic generation seed string")
    g.add_argument("--deterministic", action="store_true", help="Derive omitted fields deterministically from --ecid/--seed")
    g.add_argument("--ecid", help="8-byte hex ECID (u64)")
    g.add_argument("--wifi-mac", help="6-byte unicast Wi-Fi MAC (xx:xx:xx:xx:xx:xx or 12 hex)")
    g.add_argument("--serial", help="10-char uppercase alphanumeric serial")
    g.add_argument("--mlb", help="17-char uppercase alphanumeric MLB")
    g.add_argument("--chip-id", type=lambda s: int(s, 0), default=0x6050)
    g.add_argument("--ensure", action="store_true", help="Keep valid v2 unchanged or upgrade valid v1 in-place")
    g.add_argument("--force-regenerate", action="store_true", help="Bypass invariance guard and overwrite existing file")
    g.set_defaults(func=_cmd_generate)

    ins = sub.add_parser("inspect", help="Validate and inspect a 64-byte DRID v2 IDENTITY.BIN")
    ins.add_argument("input", type=Path)
    ins.add_argument("--chip-id", type=lambda s: int(s, 0), default=0x6050)
    ins.set_defaults(func=_cmd_inspect)

    ver = sub.add_parser("verify", help="Verify a 64-byte DRID v2 IDENTITY.BIN (exit 0 if valid)")
    ver.add_argument("input", type=Path)
    ver.add_argument("--chip-id", type=lambda s: int(s, 0), default=0x6050)
    ver.set_defaults(func=_cmd_inspect)

    pu = sub.add_parser("platform-uuid", help="Compute deterministic RFC 4122 platform-uuid from ECID")
    pu.add_argument("--ecid", required=True)
    pu.add_argument("--chip-id", type=lambda s: int(s, 0), default=0x6050)
    pu.set_defaults(func=_cmd_platform_uuid)

    npk = sub.add_parser("nvram-pack", help="Pack Apple Silicon V3 ('NVV3') or CHRP NVRAM proxy bank")
    npk.add_argument("--out", type=Path, required=True)
    npk.add_argument("--format", choices=("v3", "chrp"), default="v3")
    npk.add_argument("--bank-size", type=lambda s: int(s, 0), default=None)
    npk.add_argument("--identity-bin", type=Path, help="Read MLB and ROM from DRID v2 IDENTITY.BIN")
    npk.add_argument("--mlb", help="17-char MLB string")
    npk.add_argument("--wifi-mac", help="6-byte Wi-Fi MAC / NVRAM ROM")
    npk.add_argument("--var", action="append", default=[], help="Extra KEY=VALUE (UTF-8) entry")
    npk.set_defaults(func=_cmd_nvram_pack)

    nin = sub.add_parser("nvram-inspect", help="Validate and dump V3 or CHRP NVRAM proxy image")
    nin.add_argument("input", type=Path)
    nin.set_defaults(func=_cmd_nvram_inspect)
    return p


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except IdentityError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
