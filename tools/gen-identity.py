#!/usr/bin/env python3
# MIT License
#
# Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors
# Copyright (c) 2026 mccding and the Snapdragon8Elite-Hackintosh contributors
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in all
# copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.

"""Generate a fresh, per-machine macOS identity into config/machine.env.

Ported from sqlsec/Snapdragon-Hackintosh's tools/gen-identity.py (MIT, see
header). Every install must have its own values: never copy someone else's
machine.env, and never publish yours. Values are random and only need the
right *format*; they are not registered with Apple.

Piano fields:

    PIANO_SERIAL          10-char Apple randomized serial (2021+ alphabet)
    PIANO_MLB             17-char Crockford Base32 logic board serial
    PIANO_ROM             6-byte locally-administered unicast Wi-Fi MAC as
                          12 lowercase hex chars: PIANO_MAC_PREFIX + 2 random
                          bytes
    PIANO_MAC_PREFIX      4-byte locally-administered unicast MAC prefix
    PIANO_PLATFORM_UUID   uppercase RFC 4122 UUIDv4

tooling/adt/make-piano-adt.py reads this file (--machine-env; the default when
present) and the PIANO_* environment: PIANO_SERIAL becomes the ADT root
serial-number, PIANO_MLB the root mlb-serial-number, PIANO_ROM
/chosen/mac-address-wifi0 plus a valid-CRC32 64 KiB 'NVV3'
/chosen/nvram-proxy-data carrying 4D1EDE05-...:{MLB,ROM}. Without them the ADT
keeps the public toml defaults.

    tools/gen-identity.py            # create config/machine.env from the example
    tools/gen-identity.py --force    # replace an existing identity
    tools/gen-identity.py --print    # only print a new identity, change nothing
    tools/gen-identity.py --serial SERIAL --mlb MLB --rom ROM [--uuid UUID]
    tools/gen-identity.py --interactive
"""

import argparse
import secrets
import shutil
import sys
import uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_ENV = ROOT / "config" / "machine.env"
EXAMPLE = ROOT / "config" / "machine.env.example"
# Apple's randomized 10-character serials (2021+) avoid vowels and look-alikes.
SERIAL_ALPHABET = "CDFGHJKLMNPQRTVWXY0123456789"
# Crockford Base32, the alphabet the M3 identity packer and DRID v2 use for MLB.
CROCKFORD_ALPHABET = "0123456789ABCDEFGHJKMNPQRSTVWXYZ"
ALNUM_UPPER = frozenset("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ")
KEYS = ("PIANO_SERIAL", "PIANO_MLB", "PIANO_ROM", "PIANO_MAC_PREFIX", "PIANO_PLATFORM_UUID")


def normalize_serial(value: str) -> str:
    """Validate and normalize PIANO_SERIAL (10-12 uppercase ASCII alphanumeric chars)."""
    token = value.strip().upper()
    if len(token) not in (10, 11, 12) or any(ch not in ALNUM_UPPER for ch in token):
        raise ValueError("PIANO_SERIAL must be 10-12 uppercase ASCII alphanumeric characters")
    return token


def normalize_mlb(value: str) -> str:
    """Validate and normalize PIANO_MLB (17 uppercase ASCII alphanumeric chars)."""
    token = value.strip().upper()
    if len(token) != 17 or any(ch not in ALNUM_UPPER for ch in token):
        raise ValueError("PIANO_MLB must be 17 uppercase ASCII alphanumeric characters")
    return token


def normalize_rom(value: str) -> tuple[str, str]:
    """Validate and normalize PIANO_ROM (6-byte unicast non-zero MAC); returns (rom_hex, mac_prefix)."""
    compact = value.strip().replace(":", "").replace("-", "").lower()
    if len(compact) != 12 or any(ch not in "0123456789abcdef" for ch in compact):
        raise ValueError("PIANO_ROM must be 12 hex characters (optional ':' or '-' separators)")
    raw = bytes.fromhex(compact)
    if raw[0] & 1 or raw in (bytes(6), b"\xff" * 6):
        raise ValueError("PIANO_ROM must be a unicast non-zero, non-broadcast MAC address")
    prefix = ":".join(f"{b:02x}" for b in raw[:4])
    return compact, prefix


def normalize_uuid(value: str) -> str:
    """Validate and normalize PIANO_PLATFORM_UUID (uppercase RFC 4122 UUID)."""
    try:
        parsed = uuid.UUID(value.strip())
    except ValueError as exc:
        raise ValueError("PIANO_PLATFORM_UUID must be a valid RFC 4122 UUID") from exc
    return str(parsed).upper()


def new_identity() -> dict:
    mac = [secrets.randbits(8) for _ in range(4)]
    mac[0] = (mac[0] & 0xFC) | 0x02  # locally administered, unicast
    rom = bytes(mac) + bytes(secrets.randbits(8) for _ in range(2))
    return {
        "PIANO_SERIAL": "".join(secrets.choice(SERIAL_ALPHABET) for _ in range(10)),
        "PIANO_MLB": "".join(secrets.choice(CROCKFORD_ALPHABET) for _ in range(17)),
        "PIANO_ROM": rom.hex(),
        "PIANO_MAC_PREFIX": ":".join(f"{b:02x}" for b in mac),
        "PIANO_PLATFORM_UUID": str(uuid.uuid4()).upper(),
    }


def apply_overrides(ident: dict, *, serial=None, mlb=None, rom=None, platform_uuid=None) -> dict:
    """Return a copy of ident with any user-supplied 3-code overrides validated and applied."""
    merged = dict(ident)
    if serial is not None:
        merged["PIANO_SERIAL"] = normalize_serial(serial)
    if mlb is not None:
        merged["PIANO_MLB"] = normalize_mlb(mlb)
    if rom is not None:
        rom_hex, mac_prefix = normalize_rom(rom)
        merged["PIANO_ROM"] = rom_hex
        merged["PIANO_MAC_PREFIX"] = mac_prefix
    if platform_uuid is not None:
        merged["PIANO_PLATFORM_UUID"] = normalize_uuid(platform_uuid)
    return merged


def _parse_env(text):
    current = {}
    for line in text.splitlines():
        if "=" in line and not line.lstrip().startswith("#"):
            key, value = line.split("=", 1)
            current[key] = value
    return current


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    ap.add_argument("--force", action="store_true",
                    help="overwrite an identity that is already set")
    ap.add_argument("--print", action="store_true",
                    help="print a new identity and exit")
    ap.add_argument("--env-file", metavar="PATH",
                    help="write to PATH instead of the default config/machine.env")
    ap.add_argument("--serial", metavar="SERIAL",
                    help="use a custom 10-12 char serial number (PIANO_SERIAL)")
    ap.add_argument("--mlb", metavar="MLB",
                    help="use a custom 17-char logic board serial (PIANO_MLB)")
    ap.add_argument("--rom", metavar="ROM",
                    help="use a custom 6-byte unicast Wi-Fi MAC / ROM (12 hex chars, ':'/'-' allowed)")
    ap.add_argument("--uuid", dest="platform_uuid", metavar="UUID",
                    help="use a custom RFC 4122 platform UUID (PIANO_PLATFORM_UUID)")
    ap.add_argument("-i", "--interactive", action="store_true",
                    help="prompt interactively for Serial / MLB / ROM / UUID (Enter = random)")
    args = ap.parse_args(argv)

    env_path = Path(args.env_file) if args.env_file else DEFAULT_ENV
    ident = new_identity()
    serial_in = args.serial
    mlb_in = args.mlb
    rom_in = args.rom
    uuid_in = args.platform_uuid
    if args.interactive:
        print("Enter your 3-codes (leave blank and press Enter to auto-generate):")
        if serial_in is None:
            serial_in = input(f"  Serial (10-12 chars) [{ident['PIANO_SERIAL']}]: ").strip() or None
        if mlb_in is None:
            mlb_in = input(f"  MLB (17 chars)       [{ident['PIANO_MLB']}]: ").strip() or None
        if rom_in is None:
            rom_in = input(f"  ROM / Wi-Fi MAC      [{ident['PIANO_ROM']}]: ").strip() or None
        if uuid_in is None:
            uuid_in = input(f"  Platform UUID        [{ident['PIANO_PLATFORM_UUID']}]: ").strip() or None
    try:
        ident = apply_overrides(
            ident,
            serial=serial_in,
            mlb=mlb_in,
            rom=rom_in,
            platform_uuid=uuid_in,
        )
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    if args.print:
        print("\n".join(f"{k}={v}" for k, v in ident.items()))
        return 0
    if env_path.exists():
        if any(_parse_env(env_path.read_text()).get(k) for k in KEYS) and not args.force:
            print(f"{env_path} already has an identity; use --force to replace it",
                  file=sys.stderr)
            return 1
        lines = env_path.read_text().splitlines()
    else:
        template = env_path.with_name("machine.env.example")
        if not template.exists():
            template = EXAMPLE
        if template.exists():
            env_path.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(template, env_path)
            lines = env_path.read_text().splitlines()
        else:
            env_path.parent.mkdir(parents=True, exist_ok=True)
            lines = []
    out = []
    seen = set()
    for line in lines:
        key = line.split("=", 1)[0] if "=" in line and not line.lstrip().startswith("#") else None
        if key in ident:
            out.append(f"{key}={ident[key]}")
            seen.add(key)
        else:
            out.append(line)
    for key in KEYS:
        if key not in seen:
            out.append(f"{key}={ident[key]}")
    env_path.write_text("\n".join(out) + "\n")
    env_path.chmod(0o600)
    print(f"wrote new identity to {env_path}:")
    print("\n".join(f"  {k}={v}" for k, v in ident.items()))
    return 0


if __name__ == "__main__":
    sys.exit(main())
