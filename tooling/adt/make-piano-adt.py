#!/usr/bin/env python3
"""The piano ADT for the k27 kernel collection, made by UniXNU's own generator (scripts/unixnu/devicetree.py generate):
hardware from dts/piano.dts (+ UniXNU-sm8750-common's sm8750.dtsi), identity from configs/k273-adt.toml (the 27.3
native line; --identity or PIANO_ADT_IDENTITY still selects another table), the rest of board.toml as it is.

  make-piano-adt.py OUTPUT.adt --unique-chip-id HEX [--data] [--trust] [--addon] [--dtb-out FILE] [--psci-method smc|hvc] [--no-gop-display]
                    [--bt-address-file FILE | --no-bt-address] [--machine-env FILE] [--soc-name NAME]
                    [--require-identity]

--data / --trust: the payload carries a Data seed / trust cache (their /chosen/memory-map slots).
--addon: the payload carries Payloads/kernel.macho.gpuaddon (the /chosen/memory-map GpuAddon slot DarwinBoot fills): a RAM test image
  with the sensor pack (PIANO_SENSOR_PACK, docs/drivers/sensors.md section 5b). DarwinBoot refuses a slot without the file and a file
  without the slot, so an ADT with it is never the installed system's (build-esp.py refuses it).
--psci-method: override /psci method (default: the DTS's, "smc"; "hvc" only for a test inside the VM).
The [arm-io.*] nodes of configs/k27-gop-display.toml go under /arm-io: /arm-io/gop-display, the display nub of NativeGopDisplay on
  the boot framebuffer (docs/drivers/native-gop-display.md). --no-gop-display leaves them out (the ADT without a display).
--bt-address-file FILE: the unit's Bluetooth address (one line, six hex pairs separated by colons, most significant first), private:
  by default private/bluetooth-address when that file exists (never committed: .gitignore), --no-bt-address none. It goes into
  /arm-io/piano-bt as the six-byte property bt-address, which PianoBluetooth's level 4 writes to the controller
  (docs/drivers/bluetooth.md section 8.3). No driver matches that node; the value is never printed.
--machine-env FILE: the per-unit identity file (tools/gen-identity.py writes it; default PIANO_MACHINE_ENV, else config/machine.env
  when present, never committed). PIANO_SERIAL overrides the root serial-number, PIANO_MLB the root mlb-serial-number, PIANO_ROM
  /chosen/mac-address-wifi0 plus a 64 KiB 'NVV3' /chosen/nvram-proxy-data carrying 4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:{MLB,ROM}
  (paired with /chosen/nvram-raw = 0, which IONVRAMV3Handler requires), PIANO_SOC_NAME (environment or this file) or
  --soc-name overrides product-soc-name.
  The exported PIANO_* environment wins over the file; values are never printed and the public tomls keep their defaults.
Environment: UNIXNU_RESEARCH (default the repository's unixnu-research/, i.e. DEVICE / 'unixnu-research').
"""
import argparse
import contextlib
import hashlib
import os
import re
import struct
import subprocess
import sys
import uuid
import zlib
from pathlib import Path

try:
    import tomllib
except ModuleNotFoundError:
    try:
        import tomli as tomllib
    except ModuleNotFoundError:
        from pip._vendor import tomli as tomllib
    # UniXNU's generator imports tomllib from its config module.
    sys.modules['tomllib'] = tomllib

DEVICE = Path(__file__).resolve().parents[2]
RESEARCH = Path(os.environ.get('UNIXNU_RESEARCH', DEVICE / 'unixnu-research'))

# The DRAM ranges: dts/piano.dts and configs/board.toml carry the 13 GiB run 0x8c0000000..0xc00000000; generate() caps an
# owned-memory request at min(0x540000000, payload dram_size), so the 21 GiB tier needs both grown to 0x540000000.
DRAM_13G = 0x340000000
DRAM_21G = '0x540000000'
DRAM_21G_INT = 0x540000000
DRAM_22G = '0x580000000'
MIB_2 = 0x200000
HIGH_RAM_BASE = 0x8c0000000
TOUCH_CAL_SIZE = 452
TOUCH_CAL_MAGIC = b'PTCHCAL1'

SKU_MEMORY_WINDOWS = {
    8: (HIGH_RAM_BASE, 0x140000000, 0x13fe00000),
    12: (HIGH_RAM_BASE, 0x240000000, 0x23fe00000),
    16: (HIGH_RAM_BASE, 0x340000000, 0x33fe00000),
    24: (HIGH_RAM_BASE, 0x540000000, 0x53fe00000),
}


def ram_window_for_gb(ram_gb, memory_adoption=False):
    """Return `(base, span, owned_memory_size)` for an SM8750 Pad 8 Pro SKU RAM tier."""
    gb = int(ram_gb)
    if gb not in SKU_MEMORY_WINDOWS:
        raise ValueError(f'unsupported --ram-gb {ram_gb!r}; expected one of {sorted(SKU_MEMORY_WINDOWS)}')
    if gb == 24 and memory_adoption:
        return (0x880000000, 0x580000000, 0x57fe00000)
    return SKU_MEMORY_WINDOWS[gb]


def parse_iomem_high_ram(path):
    """Parse `/proc/iomem` System RAM spans >= 0x8c0000000 and return `(base, span, owned_memory_size)`."""
    text = Path(path).read_text(encoding='utf-8', errors='replace')
    spans = []
    for raw in text.splitlines():
        line = raw.strip()
        if not line:
            continue
        m = re.match(r'^([0-9a-fA-F]+)-([0-9a-fA-F]+)\s*:\s*System RAM\s*$', line)
        if not m:
            continue
        start = int(m.group(1), 16)
        end = int(m.group(2), 16)
        if end < HIGH_RAM_BASE:
            continue
        start = max(start, HIGH_RAM_BASE)
        if end <= start:
            continue
        spans.append((start, end))
    if not spans:
        raise ValueError(f'{path}: no System RAM region found >= {hex(HIGH_RAM_BASE)}')
    spans.sort()
    merged = [spans[0]]
    for start, end in spans[1:]:
        prev_start, prev_end = merged[-1]
        if start <= prev_end + 1:
            merged[-1] = (prev_start, max(prev_end, end))
        else:
            merged.append((start, end))
    base, end = merged[0]
    span = ((end + 1 - base) // MIB_2) * MIB_2
    if span < 0x10000000:
        raise ValueError(f'{path}: high System RAM span {hex(span)} is smaller than 256 MiB')
    owned = span - MIB_2
    return (base, span, owned)


def memory_reg_command(dtb, base, size):
    """fdtput setting `/memory@8c0000000` reg to `(base, size)` as four 32-bit hex cells."""
    return [
        'fdtput', '-t', 'x', str(dtb), '/memory@8c0000000', 'reg',
        f'{base >> 32:x}', f'{base & 0xffffffff:x}',
        f'{size >> 32:x}', f'{size & 0xffffffff:x}',
    ]


def ram_tier_boot_args(ram_gb):
    """Return boot-arg scaling tokens for `ram_gb` (delegating to tooling/adt/profile_args.py)."""
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import profile_args
    return profile_args.ram_tier_boot_args(ram_gb)


def validate_touch_cal_bin(data):
    """Validate the 452-byte `PTCHCAL1` binary calibration structure emitted by extract-stock.py."""
    if len(data) != TOUCH_CAL_SIZE:
        raise ValueError(f'touch calibration binary must be {TOUCH_CAL_SIZE} bytes, got {len(data)}')
    magic, version = struct.unpack_from('<8sI', data, 0)
    if magic != TOUCH_CAL_MAGIC:
        raise ValueError(f'touch calibration magic mismatch: {magic!r} != {TOUCH_CAL_MAGIC!r}')
    if version != 1:
        raise ValueError(f'unsupported touch calibration version: {version}')
    expected_crc = zlib.crc32(data[:448]) & 0xffffffff
    (actual_crc,) = struct.unpack_from('<I', data, 448)
    if actual_crc != expected_crc:
        raise ValueError(f'touch calibration CRC32 mismatch: {actual_crc:#x} != {expected_crc:#x}')
    return data


def inject_touch_calibration(tree, cal_bytes):
    """Inject validated 452-byte PTCHCAL1 payload into `/chosen/piano-touch-calibration`."""
    cal_bytes = validate_touch_cal_bin(cal_bytes)
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import boot_args
    root = boot_args.load(tree)
    chosen = boot_args.chosen(root)
    for prop in chosen[0]:
        if prop[0] == 'piano-touch-calibration':
            prop[1], prop[2] = len(cal_bytes), cal_bytes
            return boot_args.serialize(root)
    chosen[0].append(['piano-touch-calibration', len(cal_bytes), cal_bytes, None])
    return boot_args.serialize(root)


def dram_size_for(owned_memory_size):
    """The payload dram_size an owned-memory request needs: None keeps the DTS/board's 13 GiB range (a 9 or 13 GiB window
    fits inside it unchanged); above it, the whole 0x540000000 range."""
    if owned_memory_size > DRAM_21G_INT:
        return DRAM_22G
    return DRAM_21G if owned_memory_size > DRAM_13G else None


def dram_grow_command(dtb):
    """fdtput growing the temporary dtb's /memory@8c0000000 to 0x8c0000000 + 0x540000000 (two-cell size)."""
    return ['fdtput', '-t', 'x', str(dtb), '/memory@8c0000000', 'reg', '8', 'c0000000', '5', '40000000']



def dram_grow_22g_command(dtb):
    """fdtput growing the temporary dtb's /memory@8c0000000 to 0x880000000 + 0x580000000
    (two-cell size; the adopted 22 GiB window's base and span)."""
    return ['fdtput', '-t', 'x', str(dtb), '/memory@8c0000000', 'reg', '8', '80000000', '5', '80000000']


def unixnu_modules():
    """UniXNU's generator modules (imported here so loading this file needs no research tree; the tools run from main())."""
    sys.path.insert(0, str(RESEARCH / 'UniXNU/scripts'))
    from unixnu.config import load_toml  # noqa: E402
    from unixnu import devicetree  # noqa: E402
    from unixnu.devicetree import generate  # noqa: E402
    from unixnu.profiles import merge  # noqa: E402
    return load_toml, devicetree, generate, merge


@contextlib.contextmanager
def arm_io_children(devicetree, extra):
    """generate() with more /arm-io children: UniXNU's generator makes /arm-io from the DTS's unixnu,adt-name entries only, through
    its module-level node(), which this wraps for the duration."""
    original = devicetree.node

    def node(name, properties=(), children=()):
        return original(name, properties, [*children, *extra] if name == 'arm-io' else children)
    devicetree.node = node
    try:
        yield
    finally:
        devicetree.node = original


def bt_address(path, required):
    """The six bytes of a private address file (most significant first), or None when there is none and none was asked for. The
    value never appears in a message."""
    if not path.exists():
        if required:
            raise SystemExit(f'{path}: no such file')
        return None
    parts = path.read_text().strip().split(':')
    try:
        raw = bytes(int(x, 16) for x in parts) if len(parts) == 6 and all(len(x) == 2 for x in parts) else b''
    except ValueError:
        raw = b''
    if len(raw) != 6 or raw[0] & 1 or raw in (bytes(6), b'\xff' * 6):
        raise SystemExit(f'{path}: not a unicast Bluetooth address written as six hex pairs separated by colons')
    return raw


# The per-machine identity (--machine-env / PIANO_* environment): the keys tools/gen-identity.py writes into the
# git-ignored config/machine.env (0600, never committed), plus the optional PIANO_ROOT_VOLUME_UUID override. Values
# never appear in a message.
ALNUM_UPPER = frozenset('0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ')
IDENTITY_KEYS = ('PIANO_SERIAL', 'PIANO_MLB', 'PIANO_ROM', 'PIANO_MAC_PREFIX', 'PIANO_PLATFORM_UUID',
                 'PIANO_ROOT_VOLUME_UUID', 'PIANO_UNIQUE_DEVICE_ID')


def machine_env_path(explicit, environ=None):
    """The machine-env file: the explicit --machine-env, else PIANO_MACHINE_ENV, else config/machine.env when it exists
    (the private/bluetooth-address pattern: a public tree without the file injects nothing)."""
    environ = os.environ if environ is None else environ
    if explicit:
        return Path(explicit)
    env = environ.get('PIANO_MACHINE_ENV')
    if env:
        return Path(env)
    default = DEVICE / 'config' / 'machine.env'
    return default if default.exists() else None


def strip_quotes(value):
    """One matching pair of outer quotes ("..." or '...') stripped; anything else stays verbatim."""
    if len(value) >= 2 and value[0] == value[-1] and value[0] in ('"', "'"):
        return value[1:-1]
    return value


def read_machine_env(path):
    """KEY=VALUE lines of a machine-env file (comments and blanks skipped; one matching pair of outer
    quotes stripped); the same shape gen-identity.py writes, plus the optional PIANO_SOC_NAME (gen-identity.py
    does not write it, but a unit may keep it here)."""
    values = {}
    for line in Path(path).read_text().splitlines():
        if '=' in line and not line.lstrip().startswith('#'):
            key, value = line.split('=', 1)
            if key.strip() in IDENTITY_KEYS or key.strip() == 'PIANO_SOC_NAME':
                values[key.strip()] = strip_quotes(value.strip())
    return values


def check_token(value, lengths, label):
    """An uppercase-ASCII-alphanumeric token of one of the given lengths (the M3/DRID v2 rules)."""
    raw = value.encode('ascii', 'ignore')
    if len(raw) not in lengths or any(chr(b) not in ALNUM_UPPER for b in raw):
        raise SystemExit(f'{label}: must be uppercase ASCII alphanumeric (length {lengths})')
    return value


def parse_rom(text, label='PIANO_ROM'):
    """Twelve lowercase hex characters: the six bytes of a locally-administered unicast Wi-Fi MAC."""
    t = text.strip()
    if len(t) != 12 or any(c not in '0123456789abcdef' for c in t):
        raise SystemExit(f'{label}: must be 12 lowercase hex characters')
    try:
        raw = bytes.fromhex(t)
    except ValueError:
        raise SystemExit(f'{label}: invalid hex') from None
    if raw[0] & 1 or raw in (bytes(6), b'\xff' * 6):
        raise SystemExit(f'{label}: must be a unicast non-zero MAC')
    return raw


def parse_prefix(text, label='PIANO_MAC_PREFIX'):
    """The four-byte MAC prefix (colon-separated or bare hex), for the ROM-prefix agreement check."""
    t = text.strip().replace(':', '')
    if len(t) != 8 or any(c not in '0123456789abcdefABCDEF' for c in t):
        raise SystemExit(f'{label}: must be four bytes of hex')
    return bytes.fromhex(t.lower())


def identity_values(args, environ=None):
    """The per-unit identity for this ADT: the machine-env file's keys, then the PIANO_* environment over them
    (an exported variable wins over the file); PIANO_SOC_NAME follows the same order behind --soc-name.
    Returns (serial, mlb, rom, soc, prefix) with every value validated; each is None when unset.
    The rom/prefix pair must agree when both are set."""
    environ = os.environ if environ is None else environ
    values = {}
    path = machine_env_path(args.machine_env, environ)
    if path is not None:
        if not path.exists():
            raise SystemExit(f'{path}: no such machine-env file')
        values = read_machine_env(path)
    for key in ('PIANO_SERIAL', 'PIANO_MLB', 'PIANO_ROM', 'PIANO_MAC_PREFIX'):
        if environ.get(key):
            values[key] = environ[key]
    serial = check_token(values['PIANO_SERIAL'], (10, 11, 12), 'PIANO_SERIAL') if values.get('PIANO_SERIAL') else None
    mlb = check_token(values['PIANO_MLB'], (17,), 'PIANO_MLB') if values.get('PIANO_MLB') else None
    rom = parse_rom(values['PIANO_ROM']) if values.get('PIANO_ROM') else None
    prefix = parse_prefix(values['PIANO_MAC_PREFIX']) if values.get('PIANO_MAC_PREFIX') else None
    if rom is not None and prefix is not None and not rom.startswith(prefix):
        raise SystemExit('PIANO_ROM must start with the PIANO_MAC_PREFIX bytes (gen-identity.py keeps them together)')
    # --soc-name, then the exported variable, then the identity file's own PIANO_SOC_NAME; the toml default wins over none.
    soc = args.soc_name or environ.get('PIANO_SOC_NAME') or values.get('PIANO_SOC_NAME') or None
    return serial, mlb, rom, soc, prefix


def root_volume_uuid(args, environ=None):
    """The root volume UUID for this build, highest priority first: the
    --root-volume-uuid flag, then the PIANO_ROOT_VOLUME_UUID environment,
    then the machine-env file's PIANO_ROOT_VOLUME_UUID, else None -- the
    identity toml's root_match_volume_uuid default stands. The value is
    validated as an RFC 4122 UUID and normalised to upper case; an invalid
    value exits without echoing it (it may name a per-unit volume)."""
    environ = os.environ if environ is None else environ
    raw = args.root_volume_uuid or environ.get('PIANO_ROOT_VOLUME_UUID')
    if not raw:
        path = machine_env_path(args.machine_env, environ)
        if path is not None and path.exists():
            raw = read_machine_env(path).get('PIANO_ROOT_VOLUME_UUID')
    if not raw:
        return None
    try:
        return str(uuid.UUID(raw.strip())).upper()
    except ValueError:
        raise SystemExit('PIANO_ROOT_VOLUME_UUID: must be a valid RFC 4122 UUID')


def parse_unique_device_id(text, label='PIANO_UNIQUE_DEVICE_ID'):
    """Sixteen non-zero bytes written as 32 hex characters (optional 0x prefix). Never echoes the value."""
    t = text.strip()
    if t.startswith(('0x', '0X')):
        t = t[2:]
    if len(t) != 32 or any(c not in '0123456789abcdefABCDEF' for c in t):
        raise SystemExit(f'{label}: must be 32 hex characters (16 non-zero bytes)')
    raw = bytes.fromhex(t)
    if raw == bytes(16):
        raise SystemExit(f'{label}: must not be all-zero')
    return raw


def unique_device_id_override(args, environ=None):
    """Explicit 16-byte /chosen/unique-device-id override, highest priority first:
    --unique-device-id > PIANO_UNIQUE_DEVICE_ID environment > machine.env PIANO_UNIQUE_DEVICE_ID > None."""
    environ = os.environ if environ is None else environ
    explicit = getattr(args, 'unique_device_id', None)
    if explicit:
        return parse_unique_device_id(explicit, '--unique-device-id')
    if environ.get('PIANO_UNIQUE_DEVICE_ID'):
        return parse_unique_device_id(environ['PIANO_UNIQUE_DEVICE_ID'], 'PIANO_UNIQUE_DEVICE_ID')
    path = machine_env_path(args.machine_env, environ)
    if path is not None and path.exists():
        from_file = read_machine_env(path).get('PIANO_UNIQUE_DEVICE_ID')
        if from_file:
            return parse_unique_device_id(from_file, 'PIANO_UNIQUE_DEVICE_ID')
    return None


def derive_unique_device_id(chip_id_hex, unique_chip_id_hex):
    """Deterministic 16-byte /chosen/unique-device-id matching the bo-lifetime-r5 baseline:
    sha256(b'piano-fairplay-udid-v1' + struct.pack('<IQ', chip_id, unique_chip_id))[:16]."""
    try:
        chip_id_int = int(str(chip_id_hex).strip(), 16)
        unique_id_int = int(str(unique_chip_id_hex).strip(), 16)
    except ValueError:
        raise SystemExit('unique-device-id: chip_id and --unique-chip-id must be valid hex integers') from None
    if not (0 < chip_id_int < (1 << 32)) or not (0 < unique_id_int < (1 << 64)):
        raise SystemExit('unique-device-id needs a nonzero u32 chip-id and u64 unique-chip-id')
    return hashlib.sha256(
        b'piano-fairplay-udid-v1' + struct.pack('<IQ', chip_id_int, unique_id_int)
    ).digest()[:16]


def finalize_adt_identity_bytes(config, *, unique_chip_id, unique_device_id=None, bt_addr=None):
    """Convert root serial-number to fixed 32-byte NUL-padded OSData, inject 16-byte /chosen/unique-device-id,
    and mirror any private 6-byte Bluetooth MAC onto /chosen/mac-address-bluetooth0."""
    root_cfg = config.setdefault('adt', {}).setdefault('root', {})
    serial_str = root_cfg.get('string', {}).pop('serial-number', None)
    if serial_str is not None:
        try:
            serial_raw = (serial_str.encode('ascii') if isinstance(serial_str, str) else bytes(serial_str)).rstrip(b'\x00')
        except UnicodeEncodeError:
            raise SystemExit('root /serial-number must be printable ASCII') from None
        if not (1 <= len(serial_raw) <= 31) or any(not 0x20 <= b <= 0x7e for b in serial_raw):
            raise SystemExit('root /serial-number must be 1..31 printable ASCII bytes for 32-byte NUL-padded OSData')
        root_cfg.setdefault('bytes', {})['serial-number'] = serial_raw.ljust(32, b'\x00').hex()

    if unique_device_id is not None:
        udid = bytes(unique_device_id)
        if len(udid) != 16 or udid == bytes(16):
            raise SystemExit('unique-device-id override must be 16 non-zero bytes')
    else:
        chip_id_hex = config.get('payload', {}).get('adt', {}).get('chip_id', '0')
        udid = derive_unique_device_id(chip_id_hex, unique_chip_id)

    chosen_bytes = config.setdefault('adt', {}).setdefault('chosen', {}).setdefault('bytes', {})
    chosen_bytes['unique-device-id'] = udid.hex()
    if bt_addr is not None:
        bt_raw = bytes(bt_addr)
        if len(bt_raw) != 6 or bt_raw[0] & 1 or bt_raw in (bytes(6), b'\xff' * 6):
            raise SystemExit('mac-address-bluetooth0 must be a 6-byte unicast non-zero MAC')
        chosen_bytes['mac-address-bluetooth0'] = bt_raw.hex()


def apply_identity(config, serial=None, mlb=None, rom=None, soc=None):
    """The identity overrides on the merged ADT config, exactly where the generator reads them: the root
    serial-number / mlb-serial-number strings, the /chosen mac-address-wifi0 bytes (hex), and the
    product-soc-name string. The public tomls keep their truthful defaults; nothing here is written back."""
    root = config.setdefault('adt', {}).setdefault('root', {}).setdefault('string', {})
    if serial is not None:
        root['serial-number'] = serial
    if mlb is not None:
        root['mlb-serial-number'] = mlb
    if rom is not None:
        config['adt']['chosen'].setdefault('bytes', {})['mac-address-wifi0'] = rom.hex()
    if soc is not None:
        config['adt']['product'].setdefault('string', {})['product-soc-name'] = soc


CPU_FREQ_E_HZ = 3532800000
CPU_FREQ_P_HZ = 4320000000


def inject_cpu_clock_frequencies(tree):
    """Inject u64 little-endian clock-frequency on /cpus/cpu0..cpu7 (3.5328 GHz for E cluster cpu0..5,
    4.32 GHz for P cluster cpu6..7) so XNU populates gPEClockFrequencyInfo and hw.cpufrequency*."""
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import boot_args
    root = boot_args.load(tree)
    for top in root[1]:
        tname = next((p[2].rstrip(b'\0') for p in top[0] if p[0] == 'name'), b'')
        if tname != b'cpus':
            continue
        for cpu in top[1]:
            cname = next((p[2].rstrip(b'\0').decode('ascii', 'replace') for p in cpu[0] if p[0] == 'name'), '')
            if not cname.startswith('cpu'):
                continue
            ctype = next((p[2].rstrip(b'\0') for p in cpu[0] if p[0] == 'cluster-type'), b'')
            if ctype == b'P' or cname in ('cpu6', 'cpu7'):
                hz = CPU_FREQ_P_HZ
            else:
                hz = CPU_FREQ_E_HZ
            val = struct.pack('<Q', hz)
            updated = False
            for prop in cpu[0]:
                if prop[0] == 'clock-frequency':
                    prop[1], prop[2] = len(val), val
                    updated = True
                    break
            if not updated:
                cpu[0].append(['clock-frequency', len(val), val, None])
    return boot_args.serialize(root)


def inject_nvram(tree, mlb=None, rom=None):
    """Swap /chosen to the 64 KiB 'NVV3' proxy carrying this machine's MLB/ROM, paired with
    /chosen/nvram-raw = <u32 0> (without it IONVRAMV3Handler creation fails and XNU panics; see
    docs/apple-ecosystem/platform-identity/PLATFORM-IDENTITY-DESIGN.md §1.2)."""
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import boot_args
    import nvv3
    bank = nvv3.build(mlb=mlb, rom=rom)
    root = boot_args.load(tree)
    chosen = boot_args.chosen(root)
    updates = {'nvram-bank-size': struct.pack('<I', len(bank)),
               'nvram-proxy-data': bank,
               'nvram-raw': struct.pack('<I', 0)}
    seen = set()
    for prop in chosen[0]:
        if prop[0] in updates:
            prop[1], prop[2] = len(updates[prop[0]]), updates[prop[0]]
            seen.add(prop[0])
    for key, value in updates.items():
        if key not in seen:
            chosen[0].append([key, len(value), value, None])
    return boot_args.serialize(root)


def main():
    load_toml, devicetree, generate, merge = unixnu_modules()
    p = argparse.ArgumentParser()
    p.add_argument('output', type=Path)
    p.add_argument('--unique-chip-id', required=True)
    p.add_argument('--data', action='store_true')
    p.add_argument('--trust', action='store_true')
    p.add_argument('--addon', action='store_true', help='the GpuAddon slot (a RAM test image carrying the sensor pack)')
    p.add_argument('--dtb-out', type=Path)
    p.add_argument('--psci-method', choices=('smc', 'hvc'))
    p.add_argument('--no-gop-display', dest='gop_display', action='store_false', help='leave out /arm-io/gop-display')
    p.add_argument('--gop-display', dest='gop_display', action='store_true', help=argparse.SUPPRESS)   # the default; kept for old commands
    # A test ADT's /defaults vmm-present (configs/k27-adt.toml has 1; see its note). 0 is the truthful value natively: Core Animation then
    # gives WindowServer 8-bit framebuffers instead of the half-float ones of a virtual machine (docs/drivers/soft-metal.md §9).
    p.add_argument('--vmm-present', type=int, choices=(0, 1))
    # XNU's RAM window (/chosen darwinboot-memory-size) instead of configs/k27-adt.toml's owned_memory_size: 0x200000000 for an image
    # or ESP booted by an FD whose DarwinBoot lacks firmware/patches/darwinboot/0001 (it refuses more than 8 GiB).
    p.add_argument('--ram-window', type=lambda v: int(v, 0), help='bytes, 2 MiB steps, 256 MiB to 21 GiB')
    p.add_argument('--ram-gb', type=int, choices=(8, 12, 16, 24),
                   help='device physical RAM SKU in GiB (scales /memory@8c0000000 and owned_memory_size)')
    p.add_argument('--iomem-file', type=Path,
                   help='parse Linux /proc/iomem System RAM >= 0x8c0000000 to size /memory@8c0000000')
    p.add_argument('--touch-cal-bin', type=Path,
                   help='452-byte PTCHCAL1 binary file to inject into /chosen/piano-touch-calibration')
    p.add_argument('--extra-ram', action='store_true',
                   help='add the 384-byte /chosen/piano-extra-ram placeholder for DarwinBoot GPU and region0 pools')
    p.add_argument('--memory-adoption', action='store_true',
                   help='inject the three /chosen darwinboot adoption placeholders (the 22 GiB adopted window)')
    p.add_argument('--bt-address-file', type=Path, help='the unit Bluetooth address (default: private/bluetooth-address if present)')
    p.add_argument('--no-bt-address', action='store_true', help='no /arm-io/piano-bt node')
    # The OS line's identity table: configs/k273-adt.toml is the 27.3 native line's (Mac17,11 -- the default;
    # --identity or PIANO_ADT_IDENTITY still selects another, e.g. configs/k27-adt.toml for the 27.0.1 line). Its root
    # and SystemOS volume UUIDs can be given here for a root image other than the table's.
    p.add_argument('--identity', type=Path, default=Path(os.environ.get('PIANO_ADT_IDENTITY', DEVICE / 'configs/k273-adt.toml')))
    p.add_argument('--require-identity', action='store_true',
                   help='fail closed when the per-unit identity (PIANO_SERIAL / PIANO_MLB / PIANO_ROM) is incomplete')
    p.add_argument('--root-volume-uuid', default=None)
    p.add_argument('--systemos-uuid', default=os.environ.get('PIANO_SYSTEMOS_UUID'))
    p.add_argument('--unique-device-id', default=None,
                   help='explicit 16-byte /chosen/unique-device-id as 32 hex chars (default: PIANO_UNIQUE_DEVICE_ID or deterministic SHA-256)')
    # The per-unit identity (tools/gen-identity.py writes config/machine.env; the PIANO_* environment overrides the file):
    # PIANO_SERIAL -> root serial-number, PIANO_MLB -> root mlb-serial-number, PIANO_ROM -> /chosen mac-address-wifi0 and
    # the 'NVV3' /chosen/nvram-proxy-data (paired with /chosen/nvram-raw = 0), PIANO_SOC_NAME (environment or the identity
    # file) or --soc-name -> product-soc-name.
    p.add_argument('--machine-env', type=Path, help='the per-unit identity file (default: PIANO_MACHINE_ENV, else config/machine.env when present)')
    p.add_argument('--soc-name', default=None, help="override product-soc-name (default: the PIANO_SOC_NAME environment or the identity file's, else the identity toml's)")
    a = p.parse_args()
    dtb = a.dtb_out or a.output.with_suffix('.hw.dtb')
    dtb.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(['dtc', '-q', '-I', 'dts', '-O', 'dtb', '-i', str(RESEARCH / 'UniXNU-sm8750-common/dts'),
                    '-o', str(dtb), str(DEVICE / 'dts/piano.dts')], check=True)
    if a.psci_method:
        subprocess.run(['fdtput', '-t', 's', str(dtb), '/psci', 'method', a.psci_method], check=True)
    board = load_toml(DEVICE / 'configs/board.toml')
    board.pop('adt', None)
    board.get('payload', {}).pop('adt', None)
    identity = a.identity if a.identity.is_absolute() else DEVICE / a.identity
    config = merge(board, load_toml(identity))
    root_uuid = root_volume_uuid(a)
    if root_uuid:
        config['payload']['adt']['root_match_volume_uuid'] = root_uuid.upper()
    if a.systemos_uuid:
        config['adt']['chosen']['string']['owner-systemos-uuid'] = a.systemos_uuid.upper()
    if a.vmm_present is not None:
        config['adt']['defaults']['u32']['vmm-present'] = a.vmm_present
    explicit_mem_region = None
    if a.iomem_file is not None:
        base, span, iomem_owned = parse_iomem_high_ram(a.iomem_file)
        explicit_mem_region = (base, span)
        if a.ram_window is None:
            config['payload']['adt']['owned_memory_size'] = hex(iomem_owned)
    elif a.ram_gb is not None:
        base, span, sku_owned = ram_window_for_gb(a.ram_gb, a.memory_adoption)
        explicit_mem_region = (base, span)
        if a.ram_window is None:
            config['payload']['adt']['owned_memory_size'] = hex(sku_owned)
    if a.ram_window is not None:
        if a.memory_adoption:
            if not 0x10000000 <= a.ram_window <= 0x57fe00000 or a.ram_window % 0x200000:
                raise SystemExit('--ram-window must be 256 MiB to 22 GiB minus 2 MiB in 2 MiB steps')
        else:
            if not 0x10000000 <= a.ram_window <= 0x53fe00000 or a.ram_window % 0x200000:
                raise SystemExit('--ram-window must be 256 MiB to 21 GiB minus 2 MiB in 2 MiB steps')
        config['payload']['adt']['owned_memory_size'] = hex(a.ram_window)
    # The per-unit identity overrides (None keeps the toml's truthful defaults: DVMPIANO001, Snapdragon 8 Elite, Mac17,11).
    serial, mlb, rom, soc, _prefix = identity_values(a)
    # iCloud / Apple ID need the whole per-unit identity; without it the ADT silently carries the
    # toml's defaults and the ecosystem stays broken -- say so (or fail closed with --require-identity).
    missing = [name for name, value in (('PIANO_SERIAL', serial), ('PIANO_MLB', mlb), ('PIANO_ROM', rom))
               if value is None]
    if missing:
        if a.require_identity:
            raise SystemExit(f'--require-identity: missing {", ".join(missing)}: run python3 tools/gen-identity.py '
                             f'(writes config/machine.env) or export the PIANO_* environment')
        print(f'warning: incomplete per-unit identity ({", ".join(missing)}): run python3 tools/gen-identity.py '
              f'(or export the PIANO_* environment) -- iCloud / Apple ID stay unavailable without it', file=sys.stderr)
    apply_identity(config, serial=serial, mlb=mlb, rom=rom, soc=soc)
    udid_override = unique_device_id_override(a)
    # The 21 GiB tier: generate() caps the request at min(0x540000000, the dtb's /memory size == payload dram_size), and
    # dts/piano.dts + configs/board.toml carry the 13 GiB range. Grow the temporary dtb's /memory node and the config's
    # dram_size so the request passes; 9/13 GiB (and the 13 GiB default) keep the range untouched.
    owned = config.get('payload', {}).get('adt', {}).get('owned_memory_size')
    if explicit_mem_region is not None:
        base, span = explicit_mem_region
        subprocess.run(memory_reg_command(dtb, base, span), check=True)
        config['payload']['dram_size'] = hex(span)
    elif owned:
        grown = dram_size_for(int(owned, 0) if isinstance(owned, str) else int(owned))
        if grown:
            if grown == DRAM_22G:
                subprocess.run(dram_grow_22g_command(dtb), check=True)
            else:
                subprocess.run(dram_grow_command(dtb), check=True)
            config['payload']['dram_size'] = grown
    extra = []
    if a.gop_display:
        nodes = load_toml(DEVICE / 'configs/k27-gop-display.toml').get('arm-io', {})
        extra = [devicetree.platform_node(name, table) for name, table in nodes.items()]
    address = None if a.no_bt_address else bt_address(a.bt_address_file or DEVICE / 'private/bluetooth-address', a.bt_address_file)
    finalize_adt_identity_bytes(config, unique_chip_id=a.unique_chip_id,
                                unique_device_id=udid_override, bt_addr=address)
    if address:
        extra.append(devicetree.node('piano-bt', [('bt-address', address)]))
    # macOS H4 metadata. The opt-in PianoBluetooth worker supplies the same private
    # address to this node and its registered IOService; no Apple UART driver matches it.
    extra.append(devicetree.node('bluetooth', [('device_type', b'bluetooth\0'),
                                              ('transport-encoding', struct.pack('<I', 1)),
                                              ('transport-speed', struct.pack('<I', 3200000))]))
    with arm_io_children(devicetree, extra):
        tree = generate(dtb, config, unique_chip_id=a.unique_chip_id, data=a.data, trust=a.trust, addon=a.addon)
    tree = inject_cpu_clock_frequencies(tree)
    if mlb is not None or rom is not None:
        tree = inject_nvram(tree, mlb=mlb, rom=rom)
    if a.extra_ram:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        from adt_extra_ram import add_extra_ram
        tree = add_extra_ram(tree)
    if a.memory_adoption:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        from adt_extra_ram import add_memory_adoption_placeholders
        tree = add_memory_adoption_placeholders(tree)
    if a.touch_cal_bin is not None:
        try:
            tree = inject_touch_calibration(tree, a.touch_cal_bin.read_bytes())
        except ValueError as exc:
            raise SystemExit(f'--touch-cal-bin {a.touch_cal_bin}: {exc}') from exc
    a.output.parent.mkdir(parents=True, exist_ok=True)
    a.output.write_bytes(tree)
    injected = ([what for what, on in (('root serial-number', serial is not None),
                                       ('root mlb-serial-number', mlb is not None),
                                       ('/chosen mac-address-wifi0', rom is not None),
                                       ("'NVV3' /chosen/nvram-proxy-data + /chosen/nvram-raw", mlb is not None or rom is not None),
                                       ('product-soc-name override', soc is not None)) if on]
                if (serial is not None or mlb is not None or rom is not None or soc is not None) else [])
    print(f'{a.output}: {len(tree)} bytes (hardware {dtb}, identity {identity.name}){", with /arm-io/gop-display" if a.gop_display else ""}'
          f'{", with the GpuAddon slot" if a.addon else ""}'
          f'{", with /arm-io/piano-bt (a private Bluetooth address)" if address else ""}'
          f'{", with /chosen piano-extra-ram" if a.extra_ram else ""}'
          f'{", with the /chosen darwinboot adoption placeholders" if a.memory_adoption else ""}'
          f'{", with /chosen/piano-touch-calibration" if a.touch_cal_bin else ""}'
          f'{", with per-unit identity (" + ", ".join(injected) + ")" if injected else ""}')


if __name__ == '__main__':
    main()
