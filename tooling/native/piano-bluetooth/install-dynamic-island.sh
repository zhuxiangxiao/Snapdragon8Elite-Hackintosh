#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Stage the re-pinned, re-signed MenuBarAgent for the bindfs overlay: validate the pin table
# fail-closed, re-pin and re-sign through dynamic_island.py (which signs each thin slice with
# tooling/k27/sign_macho_4k.py --preserve-from), then land BIN (0755 0:0) and the 64-hex MAN
# (0400 0:0) that /usr/local/libexec/piano-di-mount verifies at boot. The bindfs route never
# calls trustcache_append.py: that stays the offline mirror-case tool only (no dual write).
set -euo pipefail

D=$(cd "$(dirname "$0")/../../.." && pwd)
PINS=$D/tooling/native/dynamic-island/pins-26c5035r.json
MODE=bindfs
BINARY=
BASE=/private/var/piano
STAGE=$BASE/dynamic-island
SRC=$STAGE/MacOS
BIN=$SRC/MenuBarAgent
MAN=$STAGE/MenuBarAgent.sha256
DST=/System/Library/CoreServices/MenuBarAgent.app/Contents/MacOS

usage() { echo 'usage: install-dynamic-island.sh --binary PATH [--pins PATH] [--mode bindfs]'; }
while (($#)); do
  case $1 in
    --binary) BINARY=$2; shift 2 ;;
    --pins) PINS=$2; shift 2 ;;
    --mode) MODE=$2; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done
[[ -n $BINARY && -f $BINARY ]] || { echo 'missing --binary: the staged original MenuBarAgent (out of repo; never commit it)' >&2; exit 2; }
[[ $MODE == bindfs ]] || { echo "mode '$MODE' is not wired here: bindfs only (trustcache_append.py stays the offline mirror case)" >&2; exit 2; }
[[ $(id -u) -eq 0 ]] || { echo "root required: lands 0:0 files and may umount $DST" >&2; exit 2; }

# 1. Pin-table gate (fail-closed before populate): every integer field converged, every word hex.
python3 - "$PINS" <<'PYEOF'
import json, sys
path = sys.argv[1]
try:
    table = json.loads(open(path).read())
except (OSError, ValueError) as error:
    sys.exit(f'pin table unreadable: {path}: {error}')
methods = table.get('methods')
if not isinstance(methods, dict) or not methods:
    sys.exit('pin table needs a non-empty "methods" section')
for name, ranges in methods.items():
    if not isinstance(ranges, dict):
        sys.exit(f'methods[{name}]: expected a slice map')
    for key, span in ranges.items():
        shape = key in ("2", "12") and isinstance(span, list) and len(span) == 2
        shape = shape and all(isinstance(v, int) and not isinstance(v, bool) for v in span)
        if not shape:
            sys.exit(f'methods[{name}][{key}]: expected [start, end] integers for slice 2/12')
pins = table.get('pins')
if not isinstance(pins, list) or not pins:
    sys.exit('pin table needs a non-empty "pins" list (run locate_26c5035r.py on a staged binary)')
keys = ("slice_cpusubtype", "slice_offset", "method", "vaddr", "file_offset",
        "orig_word", "new_word", "context_16b_hex")
for index, entry in enumerate(pins):
    missing = [k for k in keys if k not in entry]
    if missing:
        sys.exit(f'pin entry {index} missing keys {missing}')
    for k in ("slice_cpusubtype", "slice_offset", "vaddr", "file_offset"):
        if not isinstance(entry[k], int) or isinstance(entry[k], bool):
            sys.exit(f'pin entry {index}: {k} is not a converged integer')
    for k, width in (("orig_word", 8), ("new_word", 8), ("context_16b_hex", 32)):
        word = entry[k]
        hexy = isinstance(word, str) and len(word) == width
        hexy = hexy and all(c in "0123456789abcdefABCDEF" for c in word)
        if not hexy:
            sys.exit(f'pin entry {index}: {k} is not {width}-character hex')
print(f'pin table OK: {len(pins)} pins, {len(methods)} method ranges')
PYEOF

# 2. --mode bindfs: never stack on an existing mount at DST.
if mount | awk '{print $3}' | grep -Fqx -- "$DST"; then
  echo "umounting the existing mount at $DST (anti-stacking)"
  umount "$DST"
fi

# 3. Re-pin + re-sign (dynamic_island.py signs each thin slice with sign_macho_4k.py --preserve-from),
#    then land BIN 0755 0:0 and the 64-hex MAN 0400 0:0.
STAGING=$(mktemp -d "${TMPDIR:-/tmp}/piano-di.XXXXXX")
trap 'rm -rf "$STAGING"' EXIT
python3 "$D/tooling/native/dynamic-island/dynamic_island.py" --binary "$BINARY" --pins "$PINS" --output-dir "$STAGING"
mkdir -p "$SRC"
chown 0:0 "$BASE" "$STAGE" "$SRC"
chmod 0755 "$BASE" "$STAGE" "$SRC"
cp "$STAGING/MenuBarAgent.patched" "$BIN"
chmod 0755 "$BIN"
chown 0:0 "$BIN"
python3 -c 'import hashlib, sys; sys.stdout.write(hashlib.sha256(open(sys.argv[1], "rb").read()).hexdigest())' "$BIN" > "$MAN"
chmod 0400 "$MAN"
chown 0:0 "$MAN"
echo "installed $BIN (0755 0:0) + $MAN (0400 0:0)"
