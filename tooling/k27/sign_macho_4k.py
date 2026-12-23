#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pure-Python 4 KiB-page Mach-O ad-hoc LC_CODE_SIGNATURE signer matching Apple codesign.

Replaces macOS `codesign -s -` on Linux so AMFI on macOS 27.3 validates every cross-compiled
arm64/arm64e Mach-O binary, dylib, and bundle (`pageSize = 12` / 4096 B, CodeDirectory v0x20400),
including XML + DER entitlements (slots 5 and 7), embedded `__TEXT,__info_plist`, and
`--preserve-from` metadata preservation for patched Apple system binaries.
"""
from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path
import plistlib
import struct
import sys

MH_MAGIC_64 = 0xFEEDFACF
MH_EXECUTE = 0x2
MH_DYLIB = 0x6
MH_BUNDLE = 0x8

LC_SYMTAB = 0x2
LC_DYSYMTAB = 0xB
LC_SEGMENT_64 = 0x19
LC_UUID = 0x1B
LC_CODE_SIGNATURE = 0x1D
LC_DYLD_INFO = 0x22
LC_FUNCTION_STARTS = 0x26
LC_DATA_IN_CODE = 0x29
LC_DYLIB_CODE_SIGN_DRS = 0x2B
LC_LINKER_OPTIMIZATION_HINT = 0x2E
LC_DYLD_INFO_ONLY = 0x80000022
LC_DYLD_EXPORTS_TRIE = 0x80000033
LC_DYLD_CHAINED_FIXUPS = 0x80000034

CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CSMAGIC_CODEDIRECTORY = 0xFADE0C02
CSMAGIC_REQUIREMENTS = 0xFADE0C01
CSMAGIC_BLOBWRAPPER = 0xFADE0B01
CSMAGIC_EMBEDDED_ENTITLEMENTS = 0xFADE7171
CSMAGIC_EMBEDDED_DER_ENTITLEMENTS = 0xFADE7172

CSSLOT_CODEDIRECTORY = 0x0
CSSLOT_INFOSLOT = 0x1
CSSLOT_REQUIREMENTS = 0x2
CSSLOT_RESOURCEDIR = 0x3
CSSLOT_ENTITLEMENTS = 0x5
CSSLOT_DER_ENTITLEMENTS = 0x7
CSSLOT_SIGNATURESLOT = 0x10000

CS_SUPPORTSEXECSEG = 0x20400
CS_VALID = 0x00000001
CS_ADHOC = 0x00000002
CS_GET_TASK_ALLOW = 0x00000004
CS_INSTALLER = 0x00000008
CS_HARD = 0x00000100
CS_KILL = 0x00000200
CS_CHECK_EXPIRATION = 0x00000400
CS_RESTRICT = 0x00000800
CS_ENFORCEMENT = 0x00001000
CS_REQUIRE_LV = 0x00002000
CS_ENTITLEMENTS_VALIDATED = 0x00004000
CS_NVRAM_UNRESTRICTED = 0x00008000
CS_RUNTIME = 0x00010000
CS_LINKER_SIGNED = 0x00020000
CS_KILLED = 0x01000000
CS_NO_UNTRUSTED_HELPERS = 0x02000000
CS_PLATFORM_BINARY = 0x04000000
CS_PLATFORM_PATH = 0x08000000
CS_DEBUGGED = 0x10000000
CS_SIGNED = 0x20000000
CS_DEV_CODE = 0x40000000

# Bits cleared when preserving CodeDirectory flags from an Apple-signed Mach-O into an ad-hoc signature.
CS_PRESERVE_CLEAR_MASK = (
    CS_VALID
    | CS_ENTITLEMENTS_VALIDATED
    | CS_LINKER_SIGNED
    | CS_KILLED
    | CS_NO_UNTRUSTED_HELPERS
    | CS_PLATFORM_BINARY
    | CS_PLATFORM_PATH
    | CS_DEBUGGED
    | CS_SIGNED
    | CS_DEV_CODE
)

CS_EXECSEG_MAIN_BINARY = 0x1

PAGE_SIZE = 4096
PAGE_SHIFT = 12
VM_PAGE_SIZE = 0x4000
CMS_RESERVE_BYTES = 18000
CD_HDR_FORMAT = ">9I4B4I4Q"
CD_HDR_SIZE = struct.calcsize(CD_HDR_FORMAT)  # 88 bytes


def align_up(v: int, a: int) -> int:
    return (v + a - 1) & ~(a - 1)


def _der_len(n: int) -> bytes:
    if n < 0x80:
        return bytes([n])
    b = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return bytes([0x80 | len(b)]) + b


def _der_tlv(tag: int, body: bytes) -> bytes:
    return bytes([tag]) + _der_len(len(body)) + body


def encode_der_val(v) -> bytes:
    """Encode a Python plist value into Apple libDER entitlement ASN.1/DER format."""
    if isinstance(v, bool):
        return _der_tlv(0x01, b"\xFF" if v else b"\x00")
    if isinstance(v, int):
        if v == 0:
            b = b"\x00"
        else:
            bits = v.bit_length() if v >= 0 else (-v - 1).bit_length()
            b = v.to_bytes((bits + 8) // 8, "big", signed=True)
        return _der_tlv(0x02, b)
    if isinstance(v, bytes):
        return _der_tlv(0x04, v)
    if isinstance(v, str):
        return _der_tlv(0x0C, v.encode("utf-8"))
    if isinstance(v, (list, tuple)):
        return _der_tlv(0x30, b"".join(encode_der_val(item) for item in v))
    if isinstance(v, dict):
        items = []
        for k in sorted(v.keys(), key=lambda s: s.encode("utf-8")):
            if not isinstance(k, str):
                raise TypeError(f"DER entitlement dict key must be str, got {type(k)}")
            items.append(_der_tlv(0x30, _der_tlv(0x0C, k.encode("utf-8")) + encode_der_val(v[k])))
        return _der_tlv(0xB0, b"".join(items))
    raise TypeError(f"Unsupported DER entitlement value type: {type(v)}")


def encode_der_entitlements(obj: dict) -> bytes:
    """Encode an entitlements dictionary into Apple slot-7 DER payload bytes (without 8-byte blob header)."""
    if not isinstance(obj, dict):
        raise TypeError(f"Entitlements root must be dict, got {type(obj)}")
    return _der_tlv(0x70, _der_tlv(0x02, b"\x01") + encode_der_val(obj))


def _decode_der_node(data: bytes, off: int = 0) -> tuple[int, bytes, int]:
    if off >= len(data):
        raise ValueError("Truncated DER node")
    tag = data[off]
    off += 1
    if off >= len(data):
        raise ValueError("Truncated DER length")
    lb = data[off]
    off += 1
    if lb < 0x80:
        length = lb
    else:
        nbytes = lb & 0x7F
        if nbytes == 0 or off + nbytes > len(data):
            raise ValueError("Invalid DER long length")
        length = int.from_bytes(data[off : off + nbytes], "big")
        off += nbytes
    if off + length > len(data):
        raise ValueError("DER length exceeds buffer")
    return tag, data[off : off + length], off + length


def decode_der_val(data: bytes) -> object:
    """Decode an Apple libDER entitlement value back into Python objects."""
    tag, body, end = _decode_der_node(data, 0)
    if end != len(data):
        raise ValueError("Trailing bytes in DER value")
    if tag == 0x01:
        if len(body) != 1 or body[0] not in (0x00, 0xFF):
            raise ValueError(f"Invalid DER boolean body {body.hex()}")
        return body[0] == 0xFF
    if tag == 0x02:
        if not body:
            raise ValueError("Empty DER integer")
        return int.from_bytes(body, "big", signed=True)
    if tag == 0x04:
        return body
    if tag == 0x0C:
        return body.decode("utf-8")
    if tag == 0x30:
        out = []
        pos = 0
        while pos < len(body):
            _, _, nxt = _decode_der_node(body, pos)
            # Re-slice full TLV for recursive decode
            t_len = nxt - pos
            out.append(decode_der_val(body[pos : pos + t_len]))
            pos = nxt
        return out
    if tag == 0xB0:
        out = {}
        pos = 0
        while pos < len(body):
            ptag, pbody, nxt = _decode_der_node(body, pos)
            if ptag != 0x30:
                raise ValueError(f"Expected 0x30 kv-pair inside 0xB0 dict, got {hex(ptag)}")
            ktag, kbody, val_pos = _decode_der_node(pbody, 0)
            if ktag != 0x0C:
                raise ValueError(f"Expected UTF8String key in entitlement pair, got {hex(ktag)}")
            out[kbody.decode("utf-8")] = decode_der_val(pbody[val_pos:])
            pos = nxt
        return out
    raise ValueError(f"Unsupported DER entitlement tag {hex(tag)}")


def decode_der_entitlements(payload: bytes) -> dict:
    """Decode Apple slot-7 DER entitlement payload (without 8-byte blob header)."""
    tag, body, end = _decode_der_node(payload, 0)
    if end != len(payload) or tag != 0x70:
        raise ValueError(f"Invalid DER entitlements root tag {hex(tag)}")
    vtag, vbody, pos = _decode_der_node(body, 0)
    if vtag != 0x02 or vbody != b"\x01":
        raise ValueError("Unexpected DER entitlements version")
    val = decode_der_val(body[pos:])
    if not isinstance(val, dict):
        raise ValueError("DER entitlements body is not a dictionary")
    return val


def _max_linkedit_end(d: bytes | bytearray, cmd: int, off: int) -> int:
    if cmd == LC_SYMTAB:
        so, ns, sto, sts = struct.unpack_from("<4I", d, off + 8)
        return max(so + ns * 16 if ns else 0, sto + sts if sts else 0)
    if cmd == LC_DYSYMTAB:
        v = struct.unpack_from("<18I", d, off + 8)
        return max(
            v[6] + v[7] * 8 if v[7] else 0,
            v[8] + v[9] * 56 if v[9] else 0,
            v[10] + v[11] * 4 if v[11] else 0,
            v[12] + v[13] * 4 if v[13] else 0,
            v[14] + v[15] * 8 if v[15] else 0,
            v[16] + v[17] * 8 if v[17] else 0,
        )
    if cmd in (LC_DYLD_INFO, LC_DYLD_INFO_ONLY):
        v = struct.unpack_from("<10I", d, off + 8)
        return max((v[i] + v[i + 1] if v[i + 1] else 0) for i in range(0, 10, 2))
    if cmd in (
        LC_FUNCTION_STARTS,
        LC_DATA_IN_CODE,
        LC_DYLIB_CODE_SIGN_DRS,
        LC_LINKER_OPTIMIZATION_HINT,
        LC_DYLD_EXPORTS_TRIE,
        LC_DYLD_CHAINED_FIXUPS,
    ):
        do, ds = struct.unpack_from("<2I", d, off + 8)
        return do + ds if ds else 0
    return 0


def parse_macho(buf: bytes | bytearray) -> dict:
    if len(buf) < 32:
        raise ValueError("Mach-O buffer shorter than 32-byte header")
    magic, cputype, cpusubtype, ftype, ncmds, scmds, mhflags, _ = struct.unpack_from("<8I", buf, 0)
    if magic != MH_MAGIC_64:
        raise ValueError(f"Expected 64-bit little-endian Mach-O (0xfeedfacf), got {hex(magic)}")
    off = 32
    text = le = cs = None
    embedded_info_plist = None
    macho_uuid = None
    min_sec, max_le = len(buf), 0
    for idx in range(ncmds):
        cmd, csz = struct.unpack_from("<2I", buf, off)
        if cmd == LC_SEGMENT_64:
            name = buf[off + 8 : off + 24].split(b"\0", 1)[0].decode("ascii", "replace")
            va, vs, fo, fs, _, _, ns, _ = struct.unpack_from("<4Q4I", buf, off + 24)
            info = dict(cmd_off=off, vmaddr=va, vmsize=vs, fileoff=fo, filesize=fs)
            if name == "__TEXT":
                text = info
            elif name == "__LINKEDIT":
                le = info
            elif fo > 0 and fs > 0:
                min_sec = min(min_sec, fo)
            for s in range(ns):
                soff = off + 72 + s * 80
                sname = buf[soff : soff + 16].split(b"\0", 1)[0].decode("ascii", "replace")
                sseg = buf[soff + 16 : soff + 32].split(b"\0", 1)[0].decode("ascii", "replace")
                _, sec_sz, sec_off = struct.unpack_from("<QQI", buf, soff + 32)
                if sec_off > 0:
                    min_sec = min(min_sec, sec_off)
                if sseg == "__TEXT" and sname == "__info_plist" and sec_sz > 0:
                    embedded_info_plist = bytes(buf[sec_off : sec_off + sec_sz])
        elif cmd == LC_CODE_SIGNATURE:
            do, ds = struct.unpack_from("<2I", buf, off + 8)
            cs = dict(idx=idx, cmd_off=off, cmdsize=csz, dataoff=do, datasize=ds)
        elif cmd == LC_UUID and csz >= 24:
            u = bytes(buf[off + 8 : off + 24])
            h = u.hex().upper()
            macho_uuid = f"{h[:8]}-{h[8:12]}-{h[12:16]}-{h[16:20]}-{h[20:]}"
        else:
            max_le = max(max_le, _max_linkedit_end(buf, cmd, off))
        off += csz
    if text is None or le is None:
        raise ValueError("Mach-O missing __TEXT or __LINKEDIT segment")
    return dict(
        cputype=cputype,
        cpusubtype=cpusubtype,
        filetype=ftype,
        mhflags=mhflags,
        ncmds=ncmds,
        sizeofcmds=scmds,
        text=text,
        le=le,
        cs=cs,
        embedded_info_plist=embedded_info_plist,
        uuid=macho_uuid,
        min_sec=min_sec,
        max_le=max_le,
    )


def strip_sig(buf: bytearray) -> bytearray:
    info = parse_macho(buf)
    cs = info["cs"]
    if cs is None:
        return buf
    cs_off = cs["dataoff"]
    if cs_off < info["max_le"]:
        raise ValueError("LC_CODE_SIGNATURE precedes __LINKEDIT data")
    end_cmds = 32 + info["sizeofcmds"]
    tail = bytes(buf[cs["cmd_off"] + cs["cmdsize"] : end_cmds])
    buf[cs["cmd_off"] : cs["cmd_off"] + len(tail)] = tail
    buf[cs["cmd_off"] + len(tail) : end_cmds] = b"\0" * cs["cmdsize"]
    struct.pack_into("<2I", buf, 16, info["ncmds"] - 1, info["sizeofcmds"] - cs["cmdsize"])
    le_fs = cs_off - info["le"]["fileoff"]
    struct.pack_into("<Q", buf, info["le"]["cmd_off"] + 32, align_up(le_fs, VM_PAGE_SIZE))
    struct.pack_into("<Q", buf, info["le"]["cmd_off"] + 48, le_fs)
    return bytearray(buf[:cs_off])


def _parse_superblob(raw: bytes, cs_off: int, cs_size: int) -> tuple[int, dict[int, bytes]]:
    if cs_off + 12 > len(raw) or cs_off + cs_size > len(raw):
        raise ValueError("LC_CODE_SIGNATURE out of Mach-O bounds")
    magic, sb_len, blob_count = struct.unpack_from(">3I", raw, cs_off)
    if magic != CSMAGIC_EMBEDDED_SIGNATURE:
        raise ValueError(f"Bad SuperBlob magic {hex(magic)}")
    if sb_len < 12 + blob_count * 8 or sb_len > cs_size:
        raise ValueError(f"Invalid SuperBlob length {sb_len} (datasize={cs_size})")
    blobs: dict[int, bytes] = {}
    for i in range(blob_count):
        slot_type, slot_off = struct.unpack_from(">2I", raw, cs_off + 12 + 8 * i)
        if slot_off + 8 > sb_len:
            raise ValueError(f"Slot {hex(slot_type)} header out of SuperBlob bounds")
        bmagic, blen = struct.unpack_from(">2I", raw, cs_off + slot_off)
        if blen < 8 or slot_off + blen > sb_len:
            raise ValueError(f"Slot {hex(slot_type)} length {blen} (magic={hex(bmagic)}) out of bounds")
        blobs[slot_type] = raw[cs_off + slot_off : cs_off + slot_off + blen]
    return sb_len, blobs


def extract_signature_metadata(orig_raw: bytes) -> dict:
    """Extract CodeDirectory metadata and raw XML/DER entitlement blobs from an existing thin Mach-O."""
    info = parse_macho(orig_raw)
    cs = info["cs"]
    if cs is None:
        raise ValueError("--preserve-from target has no LC_CODE_SIGNATURE")
    _, blobs = _parse_superblob(orig_raw, cs["dataoff"], cs["datasize"])
    cd = blobs.get(CSSLOT_CODEDIRECTORY)
    if cd is None or len(cd) < CD_HDR_SIZE:
        raise ValueError("--preserve-from target missing valid CodeDirectory")
    (
        cd_magic,
        cd_len,
        version,
        orig_flags,
        hash_off,
        ident_off,
        n_spec,
        _n_code,
        _cl32,
        _hsz,
        _htype,
        platform,
        _pshift,
        _spare2,
        _sc_off,
        _team_off,
        _spare3,
        _cl64,
        _exec_off,
        _exec_lim,
        exec_flags,
    ) = struct.unpack_from(CD_HDR_FORMAT, cd, 0)
    if cd_magic != CSMAGIC_CODEDIRECTORY or cd_len != len(cd):
        raise ValueError("--preserve-from target has corrupt CodeDirectory header")
    if version < CS_SUPPORTSEXECSEG:
        exec_flags = CS_EXECSEG_MAIN_BINARY if info["filetype"] == MH_EXECUTE else 0
    # SHA-256 CodeDirectory: carry the original slot -1 (Info.plist) and
    # slot -3 (CodeResources) hashes forward so bundle-bound signatures
    # survive re-signing of a patched thin slice.
    info_plist_hash = None
    code_res_hash = None
    if _hsz == 32:
        if n_spec >= 1:
            slot1 = cd[hash_off - 32:hash_off]
            if len(slot1) == 32 and slot1 != bytes(32):
                info_plist_hash = slot1
        if n_spec >= 3:
            slot3 = cd[hash_off - 96:hash_off - 64]
            if len(slot3) == 32 and slot3 != bytes(32):
                code_res_hash = slot3
    ident_end = hash_off - n_spec * 32
    ident = cd[ident_off:ident_end].split(b"\0", 1)[0].decode("utf-8")
    sanitized_flags = (orig_flags & ~CS_PRESERVE_CLEAR_MASK) | CS_ADHOC

    ent_xml_blob = blobs.get(CSSLOT_ENTITLEMENTS)
    if ent_xml_blob is not None:
        emagic, elen = struct.unpack_from(">2I", ent_xml_blob, 0)
        if emagic != CSMAGIC_EMBEDDED_ENTITLEMENTS or elen != len(ent_xml_blob):
            raise ValueError("--preserve-from slot 5 has invalid magic/length")

    ent_der_blob = blobs.get(CSSLOT_DER_ENTITLEMENTS)
    if ent_der_blob is not None:
        dmagic, dlen = struct.unpack_from(">2I", ent_der_blob, 0)
        if dmagic != CSMAGIC_EMBEDDED_DER_ENTITLEMENTS or dlen != len(ent_der_blob):
            raise ValueError("--preserve-from slot 7 has invalid magic/length")

    return {
        "identifier": ident,
        "flags": sanitized_flags,
        "orig_flags": orig_flags,
        "platform": platform,
        "exec_flags": exec_flags,
        "ent_xml_blob": ent_xml_blob,
        "ent_der_blob": ent_der_blob,
        "info_plist_hash": info_plist_hash,
        "code_res_hash": code_res_hash,
    }


def build_entitlement_blobs(entitlements: bytes | dict) -> tuple[bytes, bytes]:
    """Return full slot-5 (0xFADE7171) XML blob and slot-7 (0xFADE7172) DER blob."""
    if isinstance(entitlements, dict):
        obj = entitlements
        xml_payload = plistlib.dumps(obj, fmt=plistlib.FMT_XML, sort_keys=True)
    elif isinstance(entitlements, (bytes, bytearray)):
        raw_b = bytes(entitlements)
        obj = plistlib.loads(raw_b)
        if not isinstance(obj, dict):
            raise ValueError("Entitlements plist root must be a dictionary")
        xml_payload = raw_b if raw_b.lstrip().startswith(b"<?xml") else plistlib.dumps(obj, fmt=plistlib.FMT_XML, sort_keys=True)
    else:
        raise TypeError(f"Entitlements must be dict or bytes, got {type(entitlements)}")

    der_payload = encode_der_entitlements(obj)
    xml_blob = struct.pack(">2I", CSMAGIC_EMBEDDED_ENTITLEMENTS, 8 + len(xml_payload)) + xml_payload
    der_blob = struct.pack(">2I", CSMAGIC_EMBEDDED_DER_ENTITLEMENTS, 8 + len(der_payload)) + der_payload
    return xml_blob, der_blob


def sign_macho_4k(
    raw: bytes,
    ident: str | None = None,
    info_plist: bytes | None = None,
    code_res: bytes | None = None,
    flags: int | None = None,
    *,
    entitlements: bytes | dict | None = None,
    preserve_from: bytes | None = None,
    platform: int | None = None,
    exec_flags: int | None = None,
) -> tuple[bytes, str]:
    """Attach a 4 KiB-page ad-hoc LC_CODE_SIGNATURE to a 64-bit LE Mach-O image."""
    preserved = extract_signature_metadata(preserve_from) if preserve_from is not None else None

    if ident is None:
        if preserved is None:
            raise ValueError("Signing identifier is required unless --preserve-from is specified")
        ident = preserved["identifier"]
    if flags is None:
        flags = preserved["flags"] if preserved is not None else CS_ADHOC
    if platform is None:
        platform = preserved["platform"] if preserved is not None else 0

    ent_xml_blob = ent_der_blob = None
    if entitlements is not None:
        ent_xml_blob, ent_der_blob = build_entitlement_blobs(entitlements)
    elif preserved is not None:
        ent_xml_blob = preserved["ent_xml_blob"]
        ent_der_blob = preserved["ent_der_blob"]

    buf = strip_sig(bytearray(raw))
    info = parse_macho(buf)
    end_cmds = 32 + info["sizeofcmds"]
    if end_cmds + 16 > info["min_sec"]:
        raise ValueError("Insufficient Mach-O header pad for LC_CODE_SIGNATURE (link with -Wl,-headerpad_max_install_names)")
    cs_off = align_up(len(buf), 16)
    buf.extend(b"\0" * (cs_off - len(buf)))

    if info_plist is None and info["embedded_info_plist"] is not None:
        info_plist = info["embedded_info_plist"]
    if exec_flags is None:
        if preserved is not None:
            exec_flags = preserved["exec_flags"]
        else:
            exec_flags = CS_EXECSEG_MAIN_BINARY if info["filetype"] == MH_EXECUTE else 0

    # Slot -1 / slot -3: explicit input wins, then a preserved non-zero hash
    # from --preserve-from, then zero. Keeping the preserved hashes means a
    # bundle-bound signature (Info.plist / CodeResources) survives re-signing.
    slot1_hash = (hashlib.sha256(info_plist).digest() if info_plist is not None
                  else preserved["info_plist_hash"] if preserved is not None and preserved.get("info_plist_hash")
                  else bytes(32))
    slot3_hash = (hashlib.sha256(code_res).digest() if code_res is not None
                  else preserved["code_res_hash"] if preserved is not None and preserved.get("code_res_hash")
                  else bytes(32))

    if ent_xml_blob is not None or ent_der_blob is not None:
        n_spec = 7
    elif code_res is not None or slot3_hash != bytes(32):
        n_spec = 3
    else:
        n_spec = 2

    ident_b = ident.encode("utf-8") + b"\0"
    n_code = (cs_off + PAGE_SIZE - 1) // PAGE_SIZE
    cd_len = CD_HDR_SIZE + len(ident_b) + (n_spec + n_code) * 32

    req_b = struct.pack(">3I", CSMAGIC_REQUIREMENTS, 12, 0)
    cms_b = struct.pack(">2I", CSMAGIC_BLOBWRAPPER, 8)

    special_hashes = {
        1: slot1_hash,
        2: hashlib.sha256(req_b).digest(),
        3: slot3_hash,
        4: bytes(32),
        5: hashlib.sha256(ent_xml_blob).digest() if ent_xml_blob is not None else bytes(32),
        6: bytes(32),
        7: hashlib.sha256(ent_der_blob).digest() if ent_der_blob is not None else bytes(32),
    }
    extra_slots: list[tuple[int, bytes]] = [(CSSLOT_REQUIREMENTS, req_b)]
    if ent_xml_blob is not None:
        extra_slots.append((CSSLOT_ENTITLEMENTS, ent_xml_blob))
    if ent_der_blob is not None:
        extra_slots.append((CSSLOT_DER_ENTITLEMENTS, ent_der_blob))
    extra_slots.append((CSSLOT_SIGNATURESLOT, cms_b))

    n_blobs = 1 + len(extra_slots)
    hdr_size = 12 + 8 * n_blobs
    sb_len = hdr_size + cd_len + sum(len(b) for _, b in extra_slots)
    cs_size = align_up(sb_len + CMS_RESERVE_BYTES, 16)

    # Update Mach-O load commands and __LINKEDIT bounds before hashing page 0.
    struct.pack_into("<4I", buf, end_cmds, LC_CODE_SIGNATURE, 16, cs_off, cs_size)
    struct.pack_into("<2I", buf, 16, info["ncmds"] + 1, info["sizeofcmds"] + 16)
    le_fs = (cs_off + cs_size) - info["le"]["fileoff"]
    struct.pack_into("<Q", buf, info["le"]["cmd_off"] + 32, align_up(le_fs, VM_PAGE_SIZE))
    struct.pack_into("<Q", buf, info["le"]["cmd_off"] + 48, le_fs)

    specs_bytes = b"".join(special_hashes[slot] for slot in range(n_spec, 0, -1))
    code_h = b"".join(
        hashlib.sha256(bytes(buf[i : min(i + PAGE_SIZE, cs_off)])).digest()
        for i in range(0, cs_off, PAGE_SIZE)
    )
    cl32, cl64 = (cs_off, 0) if cs_off < (1 << 32) else (0, cs_off)
    cd_hdr = struct.pack(
        CD_HDR_FORMAT,
        CSMAGIC_CODEDIRECTORY,
        cd_len,
        CS_SUPPORTSEXECSEG,
        flags,
        CD_HDR_SIZE + len(ident_b) + n_spec * 32,
        CD_HDR_SIZE,
        n_spec,
        n_code,
        cl32,
        32,
        2,
        platform,
        PAGE_SHIFT,
        0,
        0,
        0,
        0,
        cl64,
        info["text"]["fileoff"],
        info["text"]["filesize"],
        exec_flags,
    )
    cd = cd_hdr + ident_b + specs_bytes + code_h
    if len(cd) != cd_len:
        raise AssertionError(f"CodeDirectory size mismatch: {len(cd)} != {cd_len}")
    cdhash = hashlib.sha256(cd).hexdigest()[:40]

    slot_entries: list[tuple[int, bytes]] = [(CSSLOT_CODEDIRECTORY, cd)] + extra_slots
    index_bytes = bytearray()
    cur = hdr_size
    for slot_type, blob in slot_entries:
        index_bytes.extend(struct.pack(">2I", slot_type, cur))
        cur += len(blob)
    sb = (
        struct.pack(">3I", CSMAGIC_EMBEDDED_SIGNATURE, sb_len, n_blobs)
        + bytes(index_bytes)
        + b"".join(blob for _, blob in slot_entries)
    )

    return bytes(buf) + sb + b"\0" * (cs_size - len(sb)), cdhash


def verify_macho_4k(
    raw: bytes,
    *,
    info_plist: bytes | None = None,
    code_res: bytes | None = None,
) -> dict:
    """Verify embedded 4 KiB-page SuperBlob slots, special slots (-7..-1), and code page hashes."""
    info = parse_macho(raw)
    cs = info["cs"]
    if cs is None:
        raise ValueError("Mach-O has no LC_CODE_SIGNATURE")
    sb_off = cs["dataoff"]
    _, blobs = _parse_superblob(raw, sb_off, cs["datasize"])
    cd = blobs.get(CSSLOT_CODEDIRECTORY)
    if cd is None or len(cd) < CD_HDR_SIZE:
        raise ValueError("SuperBlob missing valid CSSLOT_CODEDIRECTORY")
    (
        cd_magic,
        cd_len,
        version,
        flags,
        hash_off,
        ident_off,
        n_spec,
        n_code,
        cl32,
        hash_sz,
        hash_type,
        platform,
        pshift,
        _spare2,
        _sc_off,
        _team_off,
        _spare3,
        cl64,
        _exec_off,
        _exec_lim,
        exec_flags,
    ) = struct.unpack_from(CD_HDR_FORMAT, cd, 0)
    if cd_magic != CSMAGIC_CODEDIRECTORY or cd_len != len(cd):
        raise ValueError(f"Bad CodeDirectory header (magic={hex(cd_magic)}, len={cd_len}/{len(cd)})")
    if version < CS_SUPPORTSEXECSEG:
        raise ValueError(f"Expected CodeDirectory version >= 0x20400, got {hex(version)}")
    if pshift != PAGE_SHIFT:
        raise ValueError(f"Expected 4 KiB pageSize shift=12, got {pshift}")
    if hash_sz != 32 or hash_type != 2:
        raise ValueError(f"Expected SHA-256 (size=32,type=2), got size={hash_sz},type={hash_type}")

    ident_end = hash_off - n_spec * 32
    if ident_off < CD_HDR_SIZE or ident_end <= ident_off or hash_off + n_code * 32 != cd_len:
        raise ValueError("Corrupt CodeDirectory offsets")
    ident = cd[ident_off:ident_end].split(b"\0", 1)[0].decode("utf-8")
    cdhash = hashlib.sha256(cd).hexdigest()[:40]

    # Verify every special slot -n_spec .. -1
    entitlements_dict = None
    expected_info = info_plist if info_plist is not None else info["embedded_info_plist"]
    for idx in range(1, n_spec + 1):
        recorded = cd[hash_off - idx * 32 : hash_off - (idx - 1) * 32]
        if idx == CSSLOT_INFOSLOT:
            if CSSLOT_INFOSLOT in blobs:
                if hashlib.sha256(blobs[CSSLOT_INFOSLOT]).digest() != recorded:
                    raise ValueError("Special slot -1 (info slot) hash mismatch")
            elif expected_info is not None:
                if hashlib.sha256(expected_info).digest() != recorded:
                    raise ValueError("Special slot -1 (Info.plist) hash mismatch")
        elif idx == CSSLOT_REQUIREMENTS:
            req_b = blobs.get(CSSLOT_REQUIREMENTS)
            if req_b is None:
                if recorded != bytes(32):
                    raise ValueError("Special slot -2 non-zero without CSSLOT_REQUIREMENTS")
            elif hashlib.sha256(req_b).digest() != recorded:
                raise ValueError("Special slot -2 (Requirements) hash mismatch")
        elif idx == CSSLOT_RESOURCEDIR:
            if CSSLOT_RESOURCEDIR in blobs:
                if hashlib.sha256(blobs[CSSLOT_RESOURCEDIR]).digest() != recorded:
                    raise ValueError("Special slot -3 (embedded ResourceDir) hash mismatch")
            elif code_res is not None:
                if hashlib.sha256(code_res).digest() != recorded:
                    raise ValueError("Special slot -3 (CodeResources) hash mismatch")
        elif idx == CSSLOT_ENTITLEMENTS:
            eblob = blobs.get(CSSLOT_ENTITLEMENTS)
            if eblob is None:
                if recorded != bytes(32):
                    raise ValueError("Special slot -5 non-zero without CSSLOT_ENTITLEMENTS")
            else:
                emagic, elen = struct.unpack_from(">2I", eblob, 0)
                if emagic != CSMAGIC_EMBEDDED_ENTITLEMENTS or elen != len(eblob):
                    raise ValueError("Slot 5 XML entitlements header invalid")
                if hashlib.sha256(eblob).digest() != recorded:
                    raise ValueError("Special slot -5 (XML entitlements) hash mismatch")
                xml_obj = plistlib.loads(eblob[8:])
                if not isinstance(xml_obj, dict):
                    raise ValueError("Slot 5 XML entitlements root is not dict")
                entitlements_dict = xml_obj
        elif idx == CSSLOT_DER_ENTITLEMENTS:
            dblob = blobs.get(CSSLOT_DER_ENTITLEMENTS)
            if dblob is None:
                if recorded != bytes(32):
                    raise ValueError("Special slot -7 non-zero without CSSLOT_DER_ENTITLEMENTS")
            else:
                dmagic, dlen = struct.unpack_from(">2I", dblob, 0)
                if dmagic != CSMAGIC_EMBEDDED_DER_ENTITLEMENTS or dlen != len(dblob):
                    raise ValueError("Slot 7 DER entitlements header invalid")
                if hashlib.sha256(dblob).digest() != recorded:
                    raise ValueError("Special slot -7 (DER entitlements) hash mismatch")
                der_obj = decode_der_entitlements(dblob[8:])
                if encode_der_entitlements(der_obj) != dblob[8:]:
                    raise ValueError("Slot 7 DER entitlements failed canonical round-trip")
                if entitlements_dict is not None and der_obj != entitlements_dict:
                    raise ValueError("Slot 5 XML and Slot 7 DER entitlements disagree")
                entitlements_dict = der_obj
        else:
            if idx in blobs:
                if hashlib.sha256(blobs[idx]).digest() != recorded:
                    raise ValueError(f"Special slot -{idx} hash mismatch")
            elif recorded != bytes(32):
                raise ValueError(f"Unused special slot -{idx} must be 32 zero bytes, got {recorded.hex()}")

    code_limit = cl64 if cl64 else (cl32 if cl32 else sb_off)
    if code_limit != sb_off:
        raise ValueError(f"CodeDirectory codeLimit {code_limit} != LC_CODE_SIGNATURE offset {sb_off}")
    expected_pages = (code_limit + PAGE_SIZE - 1) // PAGE_SIZE
    if n_code != expected_pages:
        raise ValueError(f"Code slot count mismatch: {n_code} != {expected_pages}")
    for p in range(n_code):
        chunk = raw[p * PAGE_SIZE : min((p + 1) * PAGE_SIZE, code_limit)]
        expected = cd[hash_off + p * 32 : hash_off + (p + 1) * 32]
        actual = hashlib.sha256(chunk).digest()
        if actual != expected:
            raise ValueError(f"Code page {p} SHA-256 mismatch")

    return {
        "identifier": ident,
        "cdhash": cdhash,
        "version": version,
        "flags": flags,
        "platform": platform,
        "exec_flags": exec_flags,
        "page_size": 1 << pshift,
        "n_code_slots": n_code,
        "n_special_slots": n_spec,
        "code_limit": code_limit,
        "slots": sorted(blobs.keys()),
        "entitlements": entitlements_dict,
    }


def _parse_int_flag(value: str) -> int:
    return int(value, 0)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("input_macho", type=Path)
    ap.add_argument("--identifier", help="Code signing identifier")
    ap.add_argument("--info-plist", type=Path, default=None)
    ap.add_argument("--code-resources", type=Path, default=None)
    ap.add_argument("--entitlements", type=Path, default=None, help="XML/binary entitlements plist path (embeds slots 5 + 7)")
    ap.add_argument("--preserve-from", type=Path, default=None, help="Preserve identifier, flags, platform, execFlags, and slots 5/7 from thin Mach-O")
    ap.add_argument("--options", action="append", default=[], help="codesign-style option (currently supports 'runtime')")
    ap.add_argument("--flags", type=_parse_int_flag, default=None, help="Explicit CodeDirectory flags (hex/dec)")
    ap.add_argument("--output", type=Path, default=None)
    ap.add_argument("--verify", action="store_true", help="Verify existing 4 KiB signature instead of signing")
    ap.add_argument("--cdhash", action="store_true", help="Print only the 40-char hex CDHash")
    a = ap.parse_args(argv)

    raw = a.input_macho.read_bytes()
    info_bytes = a.info_plist.read_bytes() if a.info_plist else None
    res_bytes = a.code_resources.read_bytes() if a.code_resources else None

    if a.verify:
        meta = verify_macho_4k(raw, info_plist=info_bytes, code_res=res_bytes)
        print(meta["cdhash"] if a.cdhash else (
            f"OK id={meta['identifier']} cdhash={meta['cdhash']} flags={hex(meta['flags'])} "
            f"plat={meta['platform']} nSpec={meta['n_special_slots']} pages={meta['n_code_slots']} "
            f"slots={[hex(s) for s in meta['slots']]}"
        ))
        return 0

    if not a.identifier and a.preserve_from is None:
        ap.error("--identifier is required unless --preserve-from is specified")

    preserve_bytes = a.preserve_from.read_bytes() if a.preserve_from else None
    ent_bytes = a.entitlements.read_bytes() if a.entitlements else None

    flags = a.flags
    if a.options:
        for opt in ",".join(a.options).split(","):
            opt = opt.strip()
            if not opt:
                continue
            if opt == "runtime":
                base = flags if flags is not None else (
                    extract_signature_metadata(preserve_bytes)["flags"] if preserve_bytes else CS_ADHOC
                )
                flags = base | CS_RUNTIME
            else:
                ap.error(f"Unsupported --options value: {opt!r}")

    signed, cdhash = sign_macho_4k(
        raw,
        a.identifier,
        info_plist=info_bytes,
        code_res=res_bytes,
        flags=flags,
        entitlements=ent_bytes,
        preserve_from=preserve_bytes,
    )
    out = a.output or a.input_macho
    out.parent.mkdir(parents=True, exist_ok=True)
    tmp = out.with_name(f".{out.name}.tmp.{os.getpid()}")
    tmp.write_bytes(signed)
    if out.exists() or a.output is None:
        os.chmod(tmp, a.input_macho.stat().st_mode)
    tmp.replace(out)
    print(cdhash if a.cdhash else f"CDHash: {cdhash}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
