#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Binary hard gates for a built kernel collection (KC) and RAM image.

Pure Python 3 stdlib. Verifies the six binary properties that every
Round 5 (fix14-21g + R5) build must satisfy, plus an optional git
cleanliness check:

  Gate 1  AppleKeyStore: enough occurrences in the KC and the
          com.unixnu.driver.ARMPlatformStandIn personality present in
          the KC's _PrelinkInfoDictionary plist.
  Gate 2  V2 zero-translation switch markers in the KC.
  Gate 3  GPU firmware pin parity: expected SQE SHA-256 bytes present
          (and forbidden stale-pin bytes absent) in the board object
          and/or the KC. With --firmware-dir, the real gen80000_sqe.fw
          payload bytes (not just the 32-byte pin digest) must be linked
          into the KC followed by their little-endian size constant, so
          --no-firmware pins and uncoalesced weak NativeAdrenoFirmware-
          Defaults defaults cannot pass; a real arm64 Mach-O blob's
          symbol table is scanned for leftover weak definitions, and
          --coalesce-report verifies coalesce-weak.py kept the firmware
          image symbols strong in PianoA830Firmware.o.
  Gate 4  Native kext bundle integrity + kc-build.log vtable/keeping.
  Gate 5  Trustcache contains the target bundle's CDHash.
  Gate 6  ADT boot safety: 6A asserts the 27.3 line's (root model
          Mac17,11) required boot properties in the image's
          kernel.macho.adt (text-fixups, no-effaceable-storage,
          root-matching, piano-boot-args-ram, and a CRC32-verified 64 KiB
          'NVV3' nvram-proxy-data paired with nvram-raw = 0); with
          --baseline-img, 6B diffs the FAT32 file list and every ADT
          property against the previous booted image and fails on any
          drift outside the --allow-adt-diff allowlist (sensitive values
          are redacted in the report). --ram-img runs Gate 6 on top of
          the usual gates; --adt-only runs Gate 6 alone.

With --image, the KC and trustcache are extracted in memory from the
Android boot image's FAT32 ramdisk (EFI/UniXNU/Payloads/) — no mounts.

Exit status: 0 when every gate passes, 1 otherwise. --json prints a
machine-readable report as well.
"""

import argparse
import json
import hashlib
import plistlib
import re
import struct
import subprocess
import sys
from pathlib import Path

# The SHA-256 of 0 bytes: what a placeholder/weak "firmware" default would pin.
# Gate 3 rejects it — a 0-byte file's hash is never a real GPU firmware pin, so a
# missing or emptied gen80000_sqe.fw can no longer slip past the gate as a "pass".
EMPTY_SHA256 = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"

# A real GPU microcode payload is never this small (gen80000_sqe.fw is ~112 KiB):
# anything under this is a placeholder, not firmware.
SQE_PAYLOAD_MIN = 4096
# The firmware image symbols (asm labels; the report may carry either form).
COALESCE_SYMBOLS = ("_native_adreno_sqe_firmware_image",
                    "_native_adreno_sqe_firmware_image_size")
# Mirrors tooling/k27/coalesce-weak.py's nlist filters.
MH_MAGIC_64 = 0xfeedfacf
MH_FILESET = 12
LC_FILESET_ENTRY = 0x80000035
LC_SYMTAB = 2
N_STAB, N_EXT, N_TYPE, N_SECT, N_WEAK_DEF = 0xe0, 0x01, 0x0e, 0x0e, 0x0080

MIN_KEEPING_DEFAULT = 74
MIN_TRUST_ENTRIES = 10000
MIN_BUNDLES_DEFAULT = 30
# Legacy KC profile (only with --allow-no-usbhost explicitly): no USB-Host A2 bundles.
MIN_BUNDLES_LEGACY = 29
MIN_KEEPING_LEGACY = 60
MANDATORY_BUNDLES_BASE = {
    "ARMPlatformStandIn", "PianoA830", "NativeUfs", "NativeRamBlock",
    "PianoDpu", "PianoPower", "PianoWifi", "PianoSensors",
    "PianoAudio", "PianoTouch", "PianoBluetooth", "PianoCamera",
    "PianoVideo", "SoftwareAES",
}
MANDATORY_BUNDLES_USBHOST_A2 = {"PianoXhciHost", "PianoUsbHostStackA2"}
MANDATORY_BUNDLES = MANDATORY_BUNDLES_BASE | MANDATORY_BUNDLES_USBHOST_A2
BUNDLE_ID_RE = re.compile(rb"com\.unixnu\.driver\.([A-Za-z0-9_]+)")


# --------------------------------------------------------------------------
# Android boot image + FAT32 (read-only, in memory)
# --------------------------------------------------------------------------

def parse_android_boot(data):
    """Return (kernel_bytes, ramdisk_bytes) from an Android boot image."""
    if data[:8] != b"ANDROID!":
        raise ValueError("not an Android boot image (bad magic)")
    (kernel_size, _kaddr, ramdisk_size, _raddr,
     second_size, _saddr, _tags, page_size, _ver, _os) = struct.unpack_from(
        "<10I", data, 8)
    if page_size == 0:
        raise ValueError("Android boot header has page_size 0")
    kernel = data[page_size:page_size + kernel_size]
    offset = page_size + ((kernel_size + page_size - 1) // page_size) * page_size
    ramdisk = data[offset:offset + ramdisk_size]
    if len(kernel) != kernel_size or len(ramdisk) != ramdisk_size:
        raise ValueError("truncated Android boot image")
    return kernel, ramdisk


class Fat32:
    """Minimal read-only FAT32 reader over a bytes object."""

    def __init__(self, data):
        self.data = bytes(data)
        if len(self.data) < 512:
            raise ValueError("truncated FAT32 BPB")
        bpb = self.data[:512]
        self.bytes_per_sector = struct.unpack_from("<H", bpb, 11)[0]
        self.sectors_per_cluster = bpb[13]
        self.reserved_sectors = struct.unpack_from("<H", bpb, 14)[0]
        self.num_fats = bpb[16]
        self.fat_size = struct.unpack_from("<I", bpb, 36)[0]
        self.root_cluster = struct.unpack_from("<I", bpb, 44)[0]
        if self.bytes_per_sector == 0 or self.sectors_per_cluster == 0 \
                or self.fat_size == 0:
            raise ValueError("not a FAT32 filesystem")
        self.cluster_size = self.bytes_per_sector * self.sectors_per_cluster
        self.fat_offset = self.reserved_sectors * self.bytes_per_sector
        self.data_offset = (self.reserved_sectors
                            + self.num_fats * self.fat_size) * self.bytes_per_sector
        # The FAT holds one 4-byte entry per cluster; anything past that is
        # not addressable (a corrupt or truncated image must not walk off it).
        self.max_cluster = (self.fat_size * self.bytes_per_sector) // 4
        if self.fat_offset + self.max_cluster * 4 > len(self.data):
            raise ValueError("truncated FAT32 table")

    def _cluster_offset(self, cluster):
        return self.data_offset + (cluster - 2) * self.cluster_size

    def _next_cluster(self, cluster):
        pos = self.fat_offset + cluster * 4
        if not 2 <= cluster < min(self.max_cluster, 0x0FFFFFF8) \
                or pos + 4 > len(self.data):
            raise ValueError("FAT32 cluster out of range")
        return struct.unpack_from("<I", self.data, pos)[0] & 0x0FFFFFFF

    def read_chain(self, first_cluster):
        chunks = []
        cluster = first_cluster
        seen = set()
        while 2 <= cluster < min(self.max_cluster, 0x0FFFFFF8) and cluster not in seen:
            seen.add(cluster)
            pos = self._cluster_offset(cluster)
            if pos + self.cluster_size > len(self.data):
                raise ValueError("truncated FAT32 cluster")
            chunks.append(self.data[pos:pos + self.cluster_size])
            cluster = self._next_cluster(cluster)
        return b"".join(chunks)

    def _read_dir(self, first_cluster):
        """Yield (name, first_cluster, size) for non-deleted entries.

        Long file names (LFN entries, attr 0x0F) preceding a short entry
        are reassembled and preferred over the 8.3 alias.
        """
        raw = self.read_chain(first_cluster)
        lfn_parts = []
        for pos in range(0, len(raw) - 31, 32):
            entry = raw[pos:pos + 32]
            if entry[0] == 0x00:
                break
            if entry[0] == 0xE5:  # deleted
                lfn_parts = []
                continue
            attr = entry[11]
            if attr == 0x0F:  # LFN fragment
                seq = entry[0] & 0x1F
                chars = (entry[1:11] + entry[14:26] + entry[28:32])
                text = chars.decode("utf-16-le", "replace").rstrip("\x00\uffff")
                lfn_parts.append((seq, text))
                continue
            if attr & 0x08:  # volume label: not a file, drop any LFN parts
                lfn_parts = []
                continue
            name = entry[0:8].decode("ascii", "replace").rstrip()
            ext = entry[8:11].decode("ascii", "replace").rstrip()
            full = name + ("." + ext if ext else "")
            if lfn_parts:
                full = "".join(text for _seq, text in sorted(lfn_parts))
                lfn_parts = []
            first = (struct.unpack_from("<H", entry, 20)[0] << 16) \
                | struct.unpack_from("<H", entry, 26)[0]
            size = struct.unpack_from("<I", entry, 28)[0]
            yield full, first, size

    def file_paths(self):
        """The set of '/'-joined file paths in this filesystem (directories,
        volume labels and LFN fragments excluded; long names reassembled)."""
        files = set()

        def walk(cluster, prefix, depth=0):
            if cluster < 2 or depth > 32:
                return
            raw = self.read_chain(cluster)
            lfn_parts = []
            for pos in range(0, len(raw) - 31, 32):
                entry = raw[pos:pos + 32]
                if entry[0] == 0x00:
                    break
                if entry[0] == 0xE5:
                    lfn_parts = []
                    continue
                attr = entry[11]
                if attr == 0x0F:
                    seq = entry[0] & 0x1F
                    chars = entry[1:11] + entry[14:26] + entry[28:32]
                    lfn_parts.append((seq, chars.decode('utf-16-le', 'replace').rstrip('\x00\uffff')))
                    continue
                if attr & 0x08:
                    lfn_parts = []
                    continue
                name = entry[0:8].decode('ascii', 'replace').rstrip()
                ext = entry[8:11].decode('ascii', 'replace').rstrip()
                full = name + ('.' + ext if ext else '')
                if lfn_parts:
                    full = ''.join(text for _seq, text in sorted(lfn_parts))
                    lfn_parts = []
                if full in ('.', '..'):
                    continue
                first = (struct.unpack_from('<H', entry, 20)[0] << 16) \
                    | struct.unpack_from('<H', entry, 26)[0]
                if attr & 0x10:
                    walk(first, prefix + full + '/')
                else:
                    files.add(prefix + full)

        walk(self.root_cluster, '')
        return files

    def extract(self, path):
        """Read a file by '/'-separated path (case-insensitive)."""
        parts = [p for p in path.split("/") if p]
        cluster = self.root_cluster
        for depth, part in enumerate(parts):
            found = None
            for name, first, size in self._read_dir(cluster):
                if name.upper() == part.upper():
                    found = (first, size)
                    break
            if found is None:
                raise FileNotFoundError(f"{path} (missing component {part!r})")
            if depth == len(parts) - 1:
                return self.read_chain(found[0])[:found[1]]
            cluster = found[0]
        raise FileNotFoundError(path)


def extract_from_image(image_path):
    """Return (kc_bytes, trustcache_bytes) from an Android boot image."""
    data = Path(image_path).read_bytes()
    _kernel, ramdisk = parse_android_boot(data)
    fat = Fat32(ramdisk)
    kc = fat.extract("EFI/UniXNU/Payloads/kernel.macho")
    trust = fat.extract("EFI/UniXNU/Payloads/kernel.macho.trustcache")
    return kc, trust


# --------------------------------------------------------------------------
# Gate 6: ADT boot safety + golden-baseline diff (the RAM image's FAT32
# payload carries EFI/UniXNU/Payloads/kernel.macho.adt)
# --------------------------------------------------------------------------

# The ADT properties a per-machine rebuild is allowed to drift on against the
# last booted image (Gate 6B): the injected identity, the boot-args tail and
# the SoC name. Anything else drifting is a regression -- the 2026-12-20
# rebuild booted unread because the public toml had silently lost
# text-fixups/no-effaceable-storage and friends.
DEFAULT_ADT_DIFF_ALLOW = frozenset({
    "/:serial-number",
    "/:mlb-serial-number",
    "/arm-io/piano-bt:bt-address",
    "/chosen:mac-address-wifi0",
    "/chosen:nvram-proxy-data",
    "/chosen:piano-boot-args-ram",
    "/chosen:random-seed",
    "/product:product-soc-name",
    *(f"/cpus/cpu{i}:clock-frequency" for i in range(8)),
})

# Per-unit/private values: the diff report shows their length and a marker,
# never the bytes (privacy scan discipline inside the gate itself).
SENSITIVE_ADT_PROPS = frozenset({
    "serial-number", "mlb-serial-number", "mac-address-wifi0", "unique-chip-id",
    "nvram-proxy-data", "nvram-raw", "random-seed", "platform-uuid",
    "root-match-volume-uuid", "owner-systemos-uuid", "boot-manifest-hash",
    "syscfg-v2-data", "root-matching",
    "mac-address-bluetooth0", "bt-address", "unique-device-id",
    "mac-address-ethernet0", "wifi-mac-address", "bluetooth-dev-addr0",
    "board-serial-number", "system-id", "boot-uuid", "fdr-data",
})

# Property names that look sensitive but are public/generic: never redacted
# by the keyword fallback below.
NON_SENSITIVE_ADDR_PROPS = frozenset({
    "#address-cells", "udid-version", "nvram-bank-size", "nvram-bank-count",
    "nvram-current-bank",
})

# Defensive keyword fallback: any future per-unit property whose name carries
# one of these tokens is redacted even if it is not listed above.
REDACT_TOKENS = ("serial", "mlb", "mac-address", "bt-address", "dev-addr",
                 "uuid", "unique-chip", "unique-device", "nvram-proxy",
                 "random-seed")

# 27.3's required boot properties live under these nodes/keys (Gate 6A).
MAC1711_MODEL = b"Mac17,11"


def _adt_parse_node(data, off, depth=0):
    """One ADT node at `off` as (props, children); props are (name, value) pairs.
    The same layout tooling/adt/boot_args.py parses; read-only and total."""
    if depth > 64 or len(data) - off < 8:
        raise ValueError("truncated or overly deep ADT node")
    nprops, nchildren = struct.unpack_from("<II", data, off)
    off += 8
    props = []
    for _ in range(nprops):
        if len(data) - off < 36:
            raise ValueError("truncated ADT property header")
        name = data[off:off + 32].split(b"\0", 1)[0].decode("utf-8", "replace")
        word, = struct.unpack_from("<I", data, off + 32)
        size = word & 0x7fffffff
        end = off + 36 + ((size + 3) & ~3)
        if end > len(data):
            raise ValueError("truncated ADT property value or padding")
        props.append((name, data[off + 36:off + 36 + size]))
        off = end
    children = []
    for _ in range(nchildren):
        child, off = _adt_parse_node(data, off, depth + 1)
        children.append(child)
    return (props, children), off


def adt_properties(data):
    """{("/node", prop): value bytes} for every property of the ADT except the
    structural "name" ones; the root's properties live under "/"."""
    root, end = _adt_parse_node(bytes(data), 0)
    if end != len(data):
        raise ValueError("trailing bytes after the ADT root")
    out = {}

    def walk(node, disp):
        for name, value in node[0]:
            if name != "name":
                out[(disp, name)] = value
        for child in node[1]:
            cname = "?"
            for name, value in child[0]:
                if name == "name":
                    cname = value.rstrip(b"\0").decode("utf-8", "replace")
            walk(child, disp + "/" + cname if disp != "/" else "/" + cname)

    walk(root, "/")
    return out


def _import_nvv3():
    """tooling/adt/nvv3.py (the repo's CRC32-verified 'NVV3' parser)."""
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tooling" / "adt"))
    import nvv3
    return nvv3


def gate6a_adt_boot_properties(adt):
    """The 27.3 line's required boot properties, hard-checked (Gate 6A)."""
    try:
        props = adt_properties(adt)
    except ValueError as exc:
        return False, f"ADT parse error: {exc}"
    model = props.get(("/", "model"), b"").rstrip(b"\0")
    if model != MAC1711_MODEL:
        return True, (f"not a 27.3 line (model={model.decode('utf-8', 'replace')!r}); "
                      "the Mac17,11 required-property checks do not apply")
    problems = []
    serial = props.get(("/", "serial-number"))
    if serial is None or len(serial) != 32:
        problems.append("/:serial-number missing or not 32-byte fixed-length NUL-padded OSData")
    else:
        serial_prefix = serial.split(b"\x00", 1)[0]
        if (not serial_prefix or len(serial_prefix) >= 32
                or serial != serial_prefix.ljust(32, b"\x00")
                or any(not 0x20 <= b <= 0x7e for b in serial_prefix)):
            problems.append("/:serial-number must be 1..31 printable ASCII bytes NUL-padded to 32 bytes")
    udid = props.get(("/chosen", "unique-device-id"))
    if udid is None or len(udid) != 16 or udid == bytes(16):
        problems.append("/chosen:unique-device-id missing, not 16 bytes, or all-zero placeholder")
    fixups = props.get(("/chosen", "text-fixups"))
    if not fixups or b"Storage," not in fixups or b"PlistFile," not in fixups:
        problems.append("/chosen:text-fixups missing or without Storage,/PlistFile, entries")
    if props.get(("/defaults", "no-effaceable-storage")) != struct.pack("<I", 1):
        problems.append("/defaults:no-effaceable-storage missing or not <u32 1>")
    root_matching = props.get(("/chosen", "root-matching"))
    if not root_matching or b"IOMedia" not in root_matching:
        problems.append("/chosen:root-matching missing or without IOMedia")
    if not props.get(("/chosen", "piano-boot-args-ram")):
        problems.append("/chosen:piano-boot-args-ram missing or empty")
    # The darwinboot adoption placeholders (optional; when present they must be the
    # exact zero-filled sizes; adopted mode requires the excluded one).
    for _name, _size in (("darwinboot-memory-excluded", 256), ("darwinboot-memory-outside", 1024),
                         ("darwinboot-dram-banks", 256)):
        _value = props.get(("/chosen", _name))
        if _value is not None and (len(_value) != _size or _value != bytes(_size)):
            problems.append(f"/chosen:{_name} must be a zero-filled {_size}-byte placeholder")
    _boot_args = props.get(("/chosen", "piano-boot-args-ram"))
    if _boot_args and b"piano-mem-mode=adopted" in _boot_args:
        _excluded = props.get(("/chosen", "darwinboot-memory-excluded"))
        if _excluded is None or len(_excluded) != 256:
            problems.append("piano-mem-mode=adopted requires /chosen:darwinboot-memory-excluded"
                           " to be a 256-byte placeholder")
    nvram = props.get(("/chosen", "nvram-proxy-data"))
    if nvram is not None:
        if len(nvram) != 65536 or nvram[:4] != b"3VVN":
            problems.append("/chosen:nvram-proxy-data is not a 65536-byte '3VVN' bank")
        else:
            try:
                _import_nvv3().parse(nvram)
            except Exception as exc:
                problems.append(f"/chosen:nvram-proxy-data CRC/parse: {exc}")
        if props.get(("/chosen", "nvram-raw")) != struct.pack("<I", 0):
            problems.append("/chosen:nvram-raw missing or not <u32 0> (IONVRAMV3Handler panics without it)")
    if problems:
        return False, "; ".join(problems)
    return True, ("27.3 required properties present (32B serial-number, 16B unique-device-id, "
                  "text-fixups, no-effaceable-storage, root-matching, piano-boot-args-ram"
                  + (", NVV3 bank CRC-verified with nvram-raw = 0" if nvram is not None else "")
                  + ")")


def _redact(prop, value):
    if prop in SENSITIVE_ADT_PROPS:
        return f"<redacted {len(value)}B>"
    if prop not in NON_SENSITIVE_ADDR_PROPS:
        lowered = prop.lower()
        if any(token in lowered for token in REDACT_TOKENS):
            return f"<redacted {len(value)}B>"
    text = repr(value[:60])
    return text + ("..." if len(value) > 60 else "")


def gate6b_baseline_diff(new_adt, new_files, base_adt, base_files, allow):
    """Golden-baseline diff (Gate 6B): the FAT32 file list and every ADT
    property must match the previous booted image, except the allowlisted
    per-machine drift. Sensitive values are redacted in the report."""
    try:
        new_props = adt_properties(new_adt)
        base_props = adt_properties(base_adt)
    except ValueError as exc:
        return False, f"ADT parse error: {exc}"
    violations = []
    allowed = 0
    added_files = sorted(new_files - base_files)
    removed_files = sorted(base_files - new_files)
    if added_files:
        more = f" (+{len(added_files) - 8} more)" if len(added_files) > 8 else ""
        violations.append("fat32 files added: " + ", ".join(added_files[:8]) + more)
    if removed_files:
        more = f" (+{len(removed_files) - 8} more)" if len(removed_files) > 8 else ""
        violations.append("fat32 files removed: " + ", ".join(removed_files[:8]) + more)
    for key in sorted(set(new_props) | set(base_props)):
        node, prop = key
        display = f"{node}:{prop}"
        new_value = new_props.get(key)
        base_value = base_props.get(key)
        if new_value is not None and base_value is not None and new_value == base_value:
            continue
        if display in allow:
            allowed += 1
            continue
        if new_value is None:
            violations.append(f"{display}: removed (baseline {_redact(prop, base_value)})")
        elif base_value is None:
            violations.append(f"{display}: added ({_redact(prop, new_value)})")
        else:
            violations.append(f"{display}: changed ({_redact(prop, base_value)} -> "
                              f"{_redact(prop, new_value)})")
    if violations:
        tail = f"; {allowed} allowlisted change(s) tolerated" if allowed else ""
        return False, f"{len(violations)} unallowed drift(s): " + "; ".join(violations) + tail
    return True, (f"golden baseline clean: {allowed} allowlisted per-machine change(s), "
                  "no other ADT drift, no fat32 file-list drift")


def image_adt_and_files(image_path):
    """(kernel.macho.adt bytes, FAT32 file path set) from a RAM boot image."""
    data = Path(image_path).read_bytes()
    _kernel, ramdisk = parse_android_boot(data)
    fat = Fat32(ramdisk)
    return fat.extract("EFI/UniXNU/Payloads/kernel.macho.adt"), fat.file_paths()


def gate6a_from_image(image_path):
    try:
        adt, _files = image_adt_and_files(image_path)
    except Exception as exc:
        return False, f"image extraction: {exc}"
    return gate6a_adt_boot_properties(adt)


def gate6b_from_images(new_path, base_path, allow):
    try:
        new_adt, new_files = image_adt_and_files(new_path)
        base_adt, base_files = image_adt_and_files(base_path)
    except Exception as exc:
        return False, f"image extraction: {exc}"
    return gate6b_baseline_diff(new_adt, new_files, base_adt, base_files, allow)


# --------------------------------------------------------------------------
# Gates
# --------------------------------------------------------------------------

def gate1_applekeystore(kc):
    count = kc.count(b"AppleKeyStore")
    personality_ok = False
    for match in re.finditer(rb"<plist[^>]*>", kc):
        end = kc.find(b"</plist>", match.start())
        if end < 0:
            continue
        segment = kc[match.start():end + 8]
        if b"_PrelinkInfoDictionary" not in segment:
            continue
        try:
            plist = plistlib.loads(segment)
        except Exception:
            continue
        for entry in plist.get("_PrelinkInfoDictionary", []) or []:
            if isinstance(entry, dict) and \
                    entry.get("CFBundleIdentifier") == \
                    "com.unixnu.driver.ARMPlatformStandIn":
                personalities = entry.get("IOKitPersonalities", {}) or {}
                personality_ok = "AppleKeyStore" in personalities
    ok = count >= 22 and personality_ok
    return ok, f"AppleKeyStore occurrences={count} (need >=22), " \
               f"ARMPlatformStandIn AppleKeyStore personality={personality_ok}"


def gate2_v2_switch(kc):
    counts = {
        "NativeAdrenoMetalV2": kc.count(b"NativeAdrenoMetalV2"),
        "NativeAdrenoMetalV2Device": kc.count(b"NativeAdrenoMetalV2Device"),
        "piano_gpu_v2_ws": kc.count(b"piano_gpu_v2_ws"),
    }
    ok = counts["NativeAdrenoMetalV2"] >= 4 \
        and counts["NativeAdrenoMetalV2Device"] >= 1 \
        and counts["piano_gpu_v2_ws"] >= 3
    detail = ", ".join(f"{k}={v}" for k, v in counts.items()) + \
             " (need >=4 / >=1 / >=3)"
    return ok, detail


def gate3_firmware_pin(blobs, expected_sha256, forbid_sha256=None):
    """blobs: list of (label, bytes). Expected bytes must be present in
    every blob; forbidden bytes must be absent from every blob.

    The expected hash must not be the SHA-256 of 0 bytes (EMPTY_SHA256): that
    is a placeholder/weak firmware default, not a pin, and would "pass" against
    a build that simply carries the empty file's hash."""
    if (expected_sha256 or "").lower() == EMPTY_SHA256:
        return False, ("expected SQE hash is the SHA-256 of 0 bytes: a "
                       "placeholder/weak firmware default, not a pin")
    expected = bytes.fromhex(expected_sha256)
    details = []
    ok = True
    for label, blob in blobs:
        present = expected in blob
        details.append(f"{label}: expected_present={present}")
        ok = ok and present
        if forbid_sha256:
            forbidden = bytes.fromhex(forbid_sha256)
            absent = forbidden not in blob
            details.append(f"{label}: forbidden_absent={absent}")
            ok = ok and absent
    return ok, "; ".join(details)


def gate3_firmware_payload(kc, sqe_bytes):
    """The real firmware payload — not just its 32-byte pin digest — must be linked
    into the KC: the .incbin'd image body followed (within 8-byte alignment, as
    tooling/k27/stage-piano-gpu-firmware.py emits) by its little-endian size
    constant. A --no-firmware staging keeps the pin but links the weak
    NativeAdrenoFirmwareDefaults {0}/size=0 default, which fails this check."""
    n = len(sqe_bytes)
    if n < SQE_PAYLOAD_MIN:
        return False, (f"firmware payload is {n} bytes (< {SQE_PAYLOAD_MIN}): "
                       f"a placeholder, not the GPU firmware")
    idx = kc.find(sqe_bytes)
    if idx < 0:
        return False, ("kc does not contain the gen80000_sqe.fw payload bytes "
                       "(only the pin digest?): the weak NativeAdrenoFirmwareDefaults "
                       "default would be active")
    tail = kc[idx + n: idx + n + 16]
    if struct.pack('<Q', n) not in tail:
        return False, ("kc payload is not followed by its little-endian size "
                       "constant (stage-piano-gpu-firmware emits .p2align 3 + .quad)")
    return True, f"kc contains the {n}-byte payload and its size constant"


def macho_weak_definitions(blob, names):
    """If blob is a real arm64 MH_MAGIC_64 Mach-O, return the subset of `names`
    that still carry a weak definition in its symbol table (what an uncoalesced
    NativeAdrenoFirmwareDefaults default looks like). Returns None for non-Mach-O
    blobs (synthetic fixtures) so callers can skip the scan."""
    if len(blob) < 32 or struct.unpack_from('<I', blob, 0)[0] != MH_MAGIC_64:
        return None
    try:
        ncmds, = struct.unpack_from('<I', blob, 16)
        offset, table = 32, None
        for _ in range(ncmds):
            if offset + 8 > len(blob):
                break
            cmd, size = struct.unpack_from('<II', blob, offset)
            if cmd == LC_SYMTAB and offset + 24 <= len(blob):
                table = struct.unpack_from('<4I', blob, offset + 8)
                break
            offset += size
        if table is None:
            return None
        symoff, nsyms, stroff, strsize = table
        strings = blob[stroff:stroff + strsize]
        weak = set()
        for i in range(nsyms):
            at = symoff + 16 * i
            if at + 16 > len(blob):
                break
            strx, n_type, n_sect, n_desc, _ = struct.unpack_from('<IBBHQ', blob, at)
            if n_type & N_STAB or not n_type & N_EXT or n_type & N_TYPE != N_SECT:
                continue
            if not n_desc & N_WEAK_DEF:
                continue
            if strx >= len(strings):
                continue
            end = strings.find(b'\0', strx)
            name = strings[strx:end if end >= 0 else len(strings)].decode(errors='replace')
            if name in names:
                weak.add(name)
        return weak
    except (struct.error, ValueError):
        return None


def check_coalesce_report(path):
    """--coalesce-report: coalesce-weak.py's coalesce-report.json must show the
    firmware image symbols kept STRONG in PianoA830Firmware.o with the weak
    NativeAdrenoFirmwareDefaults.o default dropped — otherwise the uncoalesced
    weak {0} default can still win references in other translation units."""
    try:
        data = json.loads(Path(path).read_text())
    except (OSError, ValueError) as exc:
        return False, f"coalesce report unreadable: {exc}"
    if not isinstance(data, dict):
        return False, "coalesce report is not a JSON object"
    details, ok = [], True
    for sym in COALESCE_SYMBOLS:
        entry = next((data[k] for k in (sym, sym.lstrip('_')) if k in data), None)
        if entry is None:
            ok = False
            details.append(f"{sym}: no record in the report (an uncoalesced weak "
                           f"default cannot be ruled out)")
            continue
        kept = str(entry.get('kept', ''))
        kind = str(entry.get('kind', ''))
        dropped = [str(d) for d in entry.get('dropped', [])]
        defaults_dropped = any('NativeAdrenoFirmwareDefaults.o' in d for d in dropped)
        good = kind == 'strong' and 'PianoA830Firmware.o' in kept and defaults_dropped
        ok = ok and good
        details.append(f"{sym}: kept={kept or '?'} kind={kind or '?'} "
                       f"defaults_dropped={defaults_dropped}")
    return ok, "; ".join(details)


def _prelink_entry_count(kc):
    for match in re.finditer(rb"<plist[^>]*>", kc):
        end = kc.find(b"</plist>", match.start())
        if end < 0:
            continue
        segment = kc[match.start():end + 8]
        if b"_PrelinkInfoDictionary" not in segment:
            continue
        try:
            return len(plistlib.loads(segment).get("_PrelinkInfoDictionary", []) or [])
        except Exception:
            return None
    return None


def _fileset_kernel_cpusubtype(kc):
    """(root cpusubtype, com.apple.kernel entry cpusubtype) when `kc` is a real
    MH_FILESET collection carrying a com.apple.kernel entry; None for anything else
    (synthetic fixtures) so the caller skips the check. The same '<QQI' walk
    tooling/k27/kc-space.py and the k27 tree's scripts/fileset_kc.py use: the entry
    command's va/fileoff/name_at at cmd+8, the bundle name at cmd+name_at."""
    if len(kc) < 32 or struct.unpack_from('<I', kc, 0)[0] != MH_MAGIC_64:
        return None
    _magic, _cpu, root_cpusubtype, filetype, count, _sizeofcmds = struct.unpack_from('<6I', kc, 0)
    if filetype != MH_FILESET:
        return None
    offset = 32
    for _ in range(count):
        if offset + 8 > len(kc):
            break
        cmd, size = struct.unpack_from('<II', kc, offset)
        if size == 0:
            break
        if cmd == LC_FILESET_ENTRY and offset + 28 <= len(kc) and size >= 28:
            _va, fileoff, name_at = struct.unpack_from('<QQI', kc, offset + 8)
            start = offset + name_at
            if 0 <= start <= offset + size:
                name = kc[start:offset + size].split(b'\0', 1)[0]
                if name == b'com.apple.kernel' and fileoff + 12 <= len(kc):
                    entry_cpusubtype, = struct.unpack_from('<I', kc, fileoff + 8)
                    return root_cpusubtype, entry_cpusubtype
        offset += size
    return None


def gate4_kext_integrity(kc, kc_log_text=None, min_keeping=MIN_KEEPING_DEFAULT, allow_no_usbhost=False):
    mandatory = MANDATORY_BUNDLES
    min_bundles = MIN_BUNDLES_DEFAULT
    if allow_no_usbhost:
        # Legacy KC without the USB-Host A2 bundles: the base-only mandatory
        # list and the legacy counts (--allow-no-usbhost profile).
        mandatory = MANDATORY_BUNDLES_BASE
        min_bundles = MIN_BUNDLES_LEGACY
        min_keeping = MIN_KEEPING_LEGACY
    found = {m.decode() for m in BUNDLE_ID_RE.findall(kc)}
    missing = sorted(mandatory - found)
    details = [f"unique com.unixnu.driver.* bundles={len(found)} (need >={min_bundles}), "
               f"missing_mandatory={missing or 'none'}"]
    ok = len(found) >= min_bundles and not missing
    fileset_cpusubtypes = _fileset_kernel_cpusubtype(kc)
    if fileset_cpusubtypes is not None:
        root_cpusubtype, kernel_cpusubtype = fileset_cpusubtypes
        if root_cpusubtype != kernel_cpusubtype:
            details.append(f"cpusubtype mismatch: expected (fileset root) 0x{root_cpusubtype:x}, "
                           f"actual (com.apple.kernel) 0x{kernel_cpusubtype:x}")
            ok = False
        else:
            details.append(f"cpusubtype aligned (fileset root and com.apple.kernel both "
                           f"0x{root_cpusubtype:x})")
    # ArmDTPlatform::excludeList() must return "('options')" so IODTPlatformExpert
    # does not publish a duplicate IOPlatformDevice at /options that blocks IONVRAM.
    # Synthetic fixtures omit ArmDTPlatform and skip this check.
    if b"ArmDTPlatform" in kc:
        if b"('options')\0" in kc:
            details.append("ArmDTPlatform excludeList includes ('options')")
        else:
            details.append("ArmDTPlatform excludeList missing ('options')\\0 "
                           "(IONVRAM blocked by duplicate /options node)")
            ok = False
    if kc_log_text is not None:
        vtables = [ln for ln in kc_log_text.splitlines() if "vtable check" in ln]
        bad_vtables = [ln for ln in vtables if not re.search(r'\b0 problem slots\b', ln)]
        if not vtables:
            details.append('KC log is missing vtable check output')
            ok = False
        keeping_match = re.search(r"keeping (\d+) kexts", kc_log_text)
        keeping = int(keeping_match.group(1)) if keeping_match else None
        if keeping is None:
            # Some build logs (kc-build*.log) do not echo the keeping line;
            # fall back to the number of entries embedded in the KC's
            # _PrelinkInfoDictionary (all linked kexts, a superset of kept).
            keeping = _prelink_entry_count(kc)
            details.append(f"keeping=None in log; _PrelinkInfoDictionary entries={keeping} "
                           f"(fallback, need >= {min_keeping})")
        else:
            details.append(f"vtable_problem_lines={len(bad_vtables)} "
                           f"(need 0), keeping={keeping} (need >= {min_keeping})")
        ok = ok and not bad_vtables and keeping is not None \
            and keeping >= min_keeping
    return ok, "; ".join(details)


def parse_trustcache(data):
    """Return (entry_count, set_of_cdhash_bytes) for this trustcache layout.

    Header: u32 segment count followed by that many u32 segment offsets;
    segment bodies follow contiguously. Entry count is the total segment
    bytes divided by the 24-byte record stride (a sanity bound; the
    authoritative check is the raw CDHash presence).
    """
    if len(data) < 8:
        raise ValueError("trustcache too small")
    count = struct.unpack_from("<I", data, 0)[0]
    if count == 0 or count > 10000 or 4 + 4 * count > len(data):
        raise ValueError(f"implausible trustcache segment count {count}")
    offsets = struct.unpack_from(f"<{count}I", data, 4)
    total = 0
    for i, start in enumerate(offsets):
        end = offsets[i + 1] if i + 1 < len(offsets) else len(data)
        total += max(0, end - start)
    return total // 24, data


def gate5_trustcache(trustcache, expect_cdhash):
    entries, data = parse_trustcache(trustcache)
    present = bytes.fromhex(expect_cdhash) in data
    ok = present and entries >= MIN_TRUST_ENTRIES
    return ok, f"entries~{entries} (need >= {MIN_TRUST_ENTRIES}), " \
               f"CDHash {expect_cdhash} present={present}"


def check_git_clean(repo_dir):
    proc = subprocess.run(["git", "-C", str(repo_dir), "status", "--porcelain"],
                          capture_output=True, text=True, timeout=60)
    if proc.returncode != 0:
        return False, f"git status failed: {proc.stderr.strip() or proc.returncode}"
    lines = [ln for ln in proc.stdout.splitlines() if ln.strip()]
    if lines:
        return False, f"git status dirty ({len(lines)} entries, e.g. {lines[0]})"
    return True, "git status --porcelain is empty"


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------

def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--kc", help="path to the built KC .bin")
    ap.add_argument("--image", help="path to an Android boot .img (extract KC "
                                    "and trustcache from its FAT ramdisk)")
    ap.add_argument("--trustcache", help="path to kernel.macho.trustcache")
    ap.add_argument("--board-obj", help="path to PianoA830Board.o (Gate 3)")
    ap.add_argument("--expect-sqe-sha256", help="expected SQE firmware SHA-256 (hex)")
    ap.add_argument("--firmware-dir",
                    help="directory containing gen80000_sqe.fw; its SHA-256 "
                         "becomes the expected SQE hash and its payload bytes "
                         "must be linked into the KC")
    ap.add_argument("--coalesce-report",
                    help="coalesce-weak.py's coalesce-report.json; verifies the "
                         "firmware image symbols were kept strong in "
                         "PianoA830Firmware.o with the weak default dropped")
    ap.add_argument("--forbid-sqe-sha256",
                    help="forbidden stale SQE SHA-256 (hex, full or prefix)")
    ap.add_argument("--expect-bundle-cdhash", help="expected bundle CDHash (40 hex)")
    ap.add_argument("--kc-log", help="path to kc-build.log (Gate 4)")
    ap.add_argument("--min-keeping", type=int, default=MIN_KEEPING_DEFAULT)
    ap.add_argument("--allow-no-usbhost", action="store_true",
                    help="legacy KC without the USB-Host A2 bundles (PianoXhciHost/"
                         "PianoUsbHostStackA2): mandatory = MANDATORY_BUNDLES_BASE, "
                         ">= 29 bundles, keeping >= 60")
    ap.add_argument("--check-git-clean", metavar="REPO_DIR")
    ap.add_argument("--json", action="store_true", help="also print JSON report")
    ap.add_argument("--ram-img", help="path to a built RAM boot .img: runs Gate 6 "
                                      "(ADT boot safety; with --baseline-img the golden-baseline diff) "
                                      "on its FAT32 payload's kernel.macho.adt")
    ap.add_argument("--adt-only", action="store_true",
                    help="run only Gate 6 (requires --ram-img)")
    ap.add_argument("--baseline-img", help="previous booted RAM boot .img: Gate 6B diffs its "
                                           "FAT32 file list and ADT properties against --ram-img's")
    ap.add_argument("--allow-adt-diff",
                    help='comma-separated Gate 6B allowlist (e.g. "/:serial-number,'
                         '/chosen:nvram-proxy-data"); replaces the built-in default list')
    args = ap.parse_args(argv)

    allow = ({x.strip() for x in args.allow_adt_diff.split(",") if x.strip()}
             if args.allow_adt_diff else set(DEFAULT_ADT_DIFF_ALLOW))
    results = []

    def run(name, ok, detail):
        results.append({"gate": name, "pass": bool(ok), "detail": detail})
        print(f"{'PASS' if ok else 'FAIL'}  {name}: {detail}")

    def finish():
        overall = all(r["pass"] for r in results)
        print(f"{'ALL GATES PASS' if overall else 'GATES FAILED'}")
        if args.json:
            print(json.dumps({"pass": overall, "results": results}, indent=2))
        return 0 if overall else 1

    if args.adt_only:
        if not args.ram_img:
            print("FAIL  --adt-only needs --ram-img")
            return 1
        run("Gate 6A 27.3 required boot properties", *gate6a_from_image(args.ram_img))
        if args.baseline_img:
            run("Gate 6B golden-baseline diff",
                *gate6b_from_images(args.ram_img, args.baseline_img, allow))
        return finish()

    kc = None
    trustcache = None
    # --ram-img alone must run the full 6/6 in one flag, so it doubles as a
    # KC/trustcache source; --image alone keeps its exact 5-gate behaviour.
    img_for_kc = args.image or args.ram_img
    if img_for_kc:
        try:
            kc, trustcache = extract_from_image(img_for_kc)
        except Exception as exc:
            print(f"FAIL  image extraction: {exc}")
            return 1
    if args.kc:
        kc = Path(args.kc).read_bytes()
    if args.trustcache:
        trustcache = Path(args.trustcache).read_bytes()
    if kc is None:
        print("FAIL  no KC: pass --kc, --image or --ram-img")
        return 1

    expect_sqe = args.expect_sqe_sha256
    sqe_bytes = None
    if args.firmware_dir:
        # A missing, 0-byte or tiny gen80000_sqe.fw must fail here, clearly:
        # hashing it would pin a placeholder and Gate 3 would "pass" on a
        # build with no real GPU firmware (see EMPTY_SHA256 / SQE_PAYLOAD_MIN).
        sqe = Path(args.firmware_dir) / "gen80000_sqe.fw"
        if not sqe.is_file():
            print(f"FAIL  --firmware-dir: no {sqe}")
            return 1
        sqe_bytes = sqe.read_bytes()
        if len(sqe_bytes) == 0:
            print(f"FAIL  --firmware-dir: {sqe} is 0 bytes: a placeholder, "
                  f"not the GPU firmware")
            return 1
        if len(sqe_bytes) < SQE_PAYLOAD_MIN:
            print(f"FAIL  --firmware-dir: {sqe} is {len(sqe_bytes)} bytes "
                  f"(< {SQE_PAYLOAD_MIN}): a placeholder, not the GPU firmware")
            return 1
        expect_sqe = hashlib.sha256(sqe_bytes).hexdigest()
    if expect_sqe and expect_sqe.lower() == EMPTY_SHA256:
        print("FAIL  --expect-sqe-sha256: the SHA-256 of 0 bytes is not a pin")
        return 1

    run("Gate 1 AppleKeyStore", *gate1_applekeystore(kc))
    run("Gate 2 V2 zero-translation switch", *gate2_v2_switch(kc))

    if expect_sqe:
        blobs = [("kc", kc)]
        if args.board_obj:
            blobs.insert(0, ("board-obj", Path(args.board_obj).read_bytes()))
        ok_pin, detail = gate3_firmware_pin(blobs, expect_sqe, args.forbid_sqe_sha256)
        if sqe_bytes is not None:
            # The pin digest alone is not enough: --no-firmware staging compiles
            # the real 32-byte hash into the board object while the weak
            # {0}/size=0 NativeAdrenoFirmwareDefaults default stays linked.
            ok_payload, detail_payload = gate3_firmware_payload(kc, sqe_bytes)
            ok_pin, detail = ok_pin and ok_payload, f"{detail} | {detail_payload}"
        # A real arm64 Mach-O blob must carry no weak definition of the firmware
        # image symbols (an uncoalesced weak default); synthetic blobs skip.
        weak_hits = []
        for label, blob in blobs:
            weak = macho_weak_definitions(blob, COALESCE_SYMBOLS)
            if weak:
                weak_hits.append(f"{label}: weak {', '.join(sorted(weak))}")
        if weak_hits:
            ok_pin = False
            detail += f" | uncoalesced weak defaults: {'; '.join(weak_hits)}"
        if args.coalesce_report:
            ok_coalesce, detail_coalesce = check_coalesce_report(args.coalesce_report)
            ok_pin, detail = ok_pin and ok_coalesce, f"{detail} | {detail_coalesce}"
        run("Gate 3 firmware pin parity", ok_pin, detail)
    else:
        run("Gate 3 firmware pin parity", False,
            "no --expect-sqe-sha256 or --firmware-dir given")

    kc_log_text = None
    if args.kc_log:
        kc_log_text = Path(args.kc_log).read_text(errors="replace")
    if kc_log_text is None:
        run("Gate 4 kext & vtable integrity", False, "no --kc-log given")
    else:
        run("Gate 4 kext & vtable integrity",
            *gate4_kext_integrity(kc, kc_log_text, args.min_keeping, args.allow_no_usbhost))

    if trustcache is not None and args.expect_bundle_cdhash:
        try:
            run("Gate 5 trustcache CDHash parity",
                *gate5_trustcache(trustcache, args.expect_bundle_cdhash))
        except Exception as exc:
            run("Gate 5 trustcache CDHash parity", False, f"parse error: {exc}")
    else:
        run("Gate 5 trustcache CDHash parity", False,
            "no trustcache (pass --trustcache or --image) or no "
            "--expect-bundle-cdhash given")

    if args.ram_img:
        run("Gate 6A 27.3 required boot properties", *gate6a_from_image(args.ram_img))
        if args.baseline_img:
            run("Gate 6B golden-baseline diff",
                *gate6b_from_images(args.ram_img, args.baseline_img, allow))

    if args.check_git_clean:
        run("Git cleanliness", *check_git_clean(args.check_git_clean))

    return finish()


if __name__ == "__main__":
    sys.exit(main())
