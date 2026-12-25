# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Load a public boot profile and merge caller overrides by boot-argument name."""
from pathlib import Path
import re

try:
    import tomllib
except ModuleNotFoundError:
    try:
        import tomli as tomllib
    except ModuleNotFoundError:
        from pip._vendor import tomli as tomllib

MANAGED = {"piano-boot-args", "sheng-smp"}
RETIRED_RAMBLOCK_ARGS = (
    "data-persist",
    "data-store-lba",
    "data-volatile-mib",
    "data-volatile-reserve-mib",
    "data-store-concurrent",
    "data-store-write-back",
)
FORBIDDEN = re.compile(
    r"^(?:piano-reset-after|droidvm-disable-jobs|"
    + "|".join(re.escape(x) for x in RETIRED_RAMBLOCK_ARGS)
    + r")(?:=|$)"
)

# Per-SKU RAM tier policy: caps GPU per-process budget and VM compressor pool on
# lower-memory SKUs while leaving 16 GiB+ headroom generous.
RAM_TIER_POLICIES = {
    8: {
        "piano-ram-gb": 8,
        "piano-gpu-mem-proc-cap-mib": 2048,
        "vm_compression_limit": 786432,
    },
    12: {
        "piano-ram-gb": 12,
        "piano-gpu-mem-proc-cap-mib": 3072,
        "vm_compression_limit": 1048576,
    },
    16: {
        "piano-ram-gb": 16,
        "piano-gpu-mem-proc-cap-mib": 4096,
        "vm_compression_limit": 1572864,
    },
    24: {
        "piano-ram-gb": 24,
        "piano-gpu-mem-proc-cap-mib": 5632,
        "vm_compression_limit": 1572864,
    },
}


def ram_tier_boot_args(ram_gb):
    """Return boot-arg tokens scaling GPU and VM compressor budgets for `ram_gb`."""
    try:
        gb = int(ram_gb)
    except (TypeError, ValueError) as exc:
        raise ValueError(f"unsupported RAM tier {ram_gb!r}; expected one of {sorted(RAM_TIER_POLICIES)}") from exc
    if gb not in RAM_TIER_POLICIES:
        raise ValueError(f"unsupported RAM tier {gb}; expected one of {sorted(RAM_TIER_POLICIES)}")
    policy = RAM_TIER_POLICIES[gb]
    return [f"{k}={v}" for k, v in policy.items()]


def apply_ram_tier(args, ram_gb):
    """Merge RAM-tier boot-arg scaling overrides into `args`."""
    return merge_args(args, ram_tier_boot_args(ram_gb))


def load_profile(path, environ=None):
    environ = environ or {}
    data = tomllib.loads(Path(path).read_text())
    args = data.get("args", [])
    if not isinstance(args, list) or any(not isinstance(x, str) or not x for x in args):
        raise ValueError(f"{path}: args must be an array of nonempty strings")
    if data.get("refresh_hz") != 120 or "piano-dpu-modes=120" not in args:
        raise ValueError(f"{path}: only a 120 Hz profile is accepted")
    if any(FORBIDDEN.match(x) for x in args):
        raise ValueError(f"{path}: contains a forbidden, retired NativeRamBlock, or machine-specific argument")
    ram_gb = (environ.get("PIANO_RAM_GB") or "").strip()
    if ram_gb:
        args = apply_ram_tier(args, ram_gb)
    country = environ.get("PIANO_WIFI_COUNTRY", "").strip()
    if country:
        if not re.fullmatch(r"[A-Z]{2}", country):
            raise ValueError("PIANO_WIFI_COUNTRY must be two uppercase ASCII letters")
        args.append(f"piano-wifi-country={country}")
    debug = environ.get("PIANO_DEBUG_FLAGS", "").split()
    if any(not re.fullmatch(r"debug=[A-Za-z0-9x]+", x) for x in debug):
        raise ValueError("PIANO_DEBUG_FLAGS must contain only debug= hexadecimal-style tokens")
    args.extend(debug)
    return args

def merge_args(*groups):
    """Keep one token per key, with the rightmost group's value taking precedence."""
    result, positions = [], {}
    for group in groups:
        for token in group:
            key = token.split("=", 1)[0]
            if key in MANAGED:
                continue
            if key in positions:
                result[positions[key]] = token
            else:
                positions[key] = len(result)
                result.append(token)
    return result
