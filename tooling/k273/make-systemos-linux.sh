#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Pure-Linux builder for the 27.3 line's SystemOS APFS window (zero macOS / zero Xcode).
#
# Assembles the read-only SystemOS volume union-mounted over / (/chosen owner-systemos-uuid)
# using mkapfs + apfs-dkms + losetup + tar --numeric-owner:
#   - SystemOS cryptex contents at /
#   - App cryptex contents at /System/Volumes/Preboot/Cryptexes/App
#   - Read-only firmlink targets from OS Data template (Assets*, Speech, CoreTypes, cups, snmp)
#   - Bulky read-only /Library trees under /System/Library/DroidVMData
#   - Empty directories for writable firmlinks, Data mount point, and cryptexd state
#   - Boot shims from $PIANO_K27_TREE/overlay/systemos-shims (fsck, mount; original /sbin/mount -> /sbin/mount.real)
#   - /var, /etc, /tmp symlinks
#
# Because Linux apfs-dkms writes uncompressed files (8.21 GiB payload, 27,352 entries),
# the default SIZE_MIB is 10240 (10 GiB = 10,737,418,240 bytes, ~2.5 GiB headroom).
#
# Usage:
#   sudo tooling/k273/make-systemos-linux.sh OS.dmg SYSTEMOS_CRYPTEX.dmg APP_CRYPTEX.dmg OUT.img [SIZE_MIB]
#   tooling/k273/make-systemos-linux.sh --dry-run OS.dmg SYSTEMOS_CRYPTEX.dmg APP_CRYPTEX.dmg OUT.img [SIZE_MIB]
#
# Outputs:
#   OUT.img       raw APFS container image (4 KiB / 1 MiB aligned)
#   OUT.img.json  {"volume_uuid": "...", "size": N, "sha256": "...", "layout": "linux-10240"}
set -euo pipefail
umask 0022
export PATH="/usr/sbin:/sbin:/usr/bin:/bin:$PATH"

DRY_RUN=0
if [ "${1:-}" = "--dry-run" ]; then
  DRY_RUN=1
  shift
fi

if [ $# -lt 4 ] || [ $# -gt 5 ]; then
  echo "Usage: $0 [--dry-run] OS.dmg SYSTEMOS_CRYPTEX.dmg APP_CRYPTEX.dmg OUT.img [SIZE_MIB]" >&2
  exit 2
fi

OS=$1
CX=$2
APP=$3
OUT=$4
SIZE_MIB=${5:-10240}

D=$(cd "$(dirname "$0")/../.." && pwd)
# shellcheck source=tooling/lib/portable.sh
. "$D/tooling/lib/portable.sh"

if [ "$DRY_RUN" = 1 ]; then
  echo "dry-run: make-systemos-linux.sh"
  echo "  OS=$OS"
  echo "  SYSTEMOS_CRYPTEX=$CX"
  echo "  APP_CRYPTEX=$APP"
  echo "  OUT=$OUT (SIZE_MIB=$SIZE_MIB -> $((SIZE_MIB * 1048576)) bytes)"
  echo "  tools: mkapfs + apfs-dkms + losetup + tar --numeric-owner"
  exit 0
fi

[ "$(uname -s)" = "Linux" ] || { echo "Error: make-systemos-linux.sh runs on Linux with apfs-dkms + mkapfs" >&2; exit 1; }

# Canonicalize paths before optional sudo re-exec
resolve_path() {
  python3 -c 'import os,sys; print(os.path.abspath(sys.argv[1]))' "$1"
}
OS=$(resolve_path "$OS")
CX=$(resolve_path "$CX")
APP=$(resolve_path "$APP")
OUT=$(resolve_path "$OUT")

if [ -z "${PIANO_K27_TREE:-}" ]; then
  # shellcheck source=tooling/k27/k27-tree.sh
  . "$D/tooling/k27/k27-tree.sh"
fi
export PIANO_K27_TREE
SHIMS="$PIANO_K27_TREE/overlay/systemos-shims"
[ -d "$SHIMS/sbin" ] || { echo "Error: missing boot shims at $SHIMS/sbin (check PIANO_K27_TREE)" >&2; exit 1; }

for src in "$OS" "$CX" "$APP"; do
  [ -f "$src" ] || { echo "Error: missing input image $src" >&2; exit 1; }
done
[ ! -e "$OUT" ] || { echo "Error: $OUT already exists (remove it first to rebuild)" >&2; exit 1; }

if [ "$(id -u)" -ne 0 ]; then
  exec sudo \
    PIANO_K27_TREE="$PIANO_K27_TREE" \
    VOLUME_UUID="${VOLUME_UUID:-}" \
    MKAPFS_BIN="${MKAPFS_BIN:-}" \
    "$0" "$OS" "$CX" "$APP" "$OUT" "$SIZE_MIB"
fi

# Resolve mkapfs across Debian/Ubuntu/custom install paths
MKAPFS="${MKAPFS_BIN:-}"
if [ -z "$MKAPFS" ]; then
  for cand in "$(command -v mkapfs 2>/dev/null || true)" /sbin/mkapfs /usr/sbin/mkapfs /usr/local/sbin/mkapfs; do
    if [ -n "$cand" ] && [ -x "$cand" ]; then
      MKAPFS=$cand
      break
    fi
  done
fi
[ -n "$MKAPFS" ] && [ -x "$MKAPFS" ] || { echo "Error: mkapfs not found (install apfsprogs)" >&2; exit 1; }

if ! grep -q '^apfs ' /proc/modules; then
  modprobe apfs || { echo "Error: failed to load apfs kernel module (install apfs-dkms)" >&2; exit 1; }
fi

OUT_DIR=$(dirname "$OUT")
mkdir -p "$OUT_DIR"
# Always stage working mount points & temp image on the destination filesystem, never /tmp tmpfs
WORK="$OUT_DIR/.systemos-work.$$"
rm -rf "$WORK"
mkdir -p "$WORK/mnt" "$WORK/os" "$WORK/cx" "$WORK/app"
LOOPS=()
MOUNTS=()

cleanup() {
  set +e
  local m l
  for ((i=${#MOUNTS[@]}-1; i>=0; i--)); do
    m=${MOUNTS[$i]}
    mountpoint -q "$m" && umount "$m" 2>/dev/null || true
  done
  for ((i=${#LOOPS[@]}-1; i>=0; i--)); do
    l=${LOOPS[$i]}
    losetup -d "$l" 2>/dev/null || true
  done
  rm -rf "$WORK"
}
trap cleanup EXIT

# Detect whether an input DMG is a raw APFS container (magic 'NXSB' at offset 32)
# or a GPT-wrapped disk image requiring losetup --partscan + APFS partition selection.
mount_apfs_ro() {
  local img=$1 target=$2
  local is_raw loop dev part
  is_raw=$(python3 - "$img" <<'PY'
import sys
with open(sys.argv[1], 'rb') as f:
    f.seek(32)
    print('1' if f.read(4) == b'NXSB' else '0')
PY
  )
  if [ "$is_raw" = "1" ]; then
    loop=$(losetup --find --show --read-only "$img")
    LOOPS+=("$loop")
    dev=$loop
  else
    loop=$(losetup --find --show --read-only --partscan "$img")
    LOOPS+=("$loop")
    dev=""
    for part in "${loop}"p*; do
      [ -b "$part" ] || continue
      if python3 - "$part" <<'PY'
import sys
with open(sys.argv[1], 'rb') as f:
    f.seek(32)
    sys.exit(0 if f.read(4) == b'NXSB' else 1)
PY
      then
        dev=$part
        break
      fi
    done
    [ -n "$dev" ] || { echo "Error: no APFS container partition (NXSB) found in $img ($loop)" >&2; exit 1; }
  fi
  mount -t apfs -o ro "$dev" "$target"
  MOUNTS+=("$target")
}

copy_tree() {
  local src=$1 dst=$2
  mkdir -p "$dst"
  tar --numeric-owner -C "$src" -cpf - . | tar --numeric-owner -C "$dst" -xpf -
}

echo "Mounting 27.3 IPSW APFS containers read-only..."
mount_apfs_ro "$OS" "$WORK/os"
mount_apfs_ro "$CX" "$WORK/cx"
mount_apfs_ro "$APP" "$WORK/app"

TEMPLATE="$WORK/os/System/Library/Templates/Data"
[ -d "$TEMPLATE/private/var" ] || { echo "Error: $OS is missing System/Library/Templates/Data/private/var" >&2; exit 1; }

UUID=${VOLUME_UUID:-$(python3 -c 'import uuid; print(str(uuid.uuid4()).upper())')}
TMP_OUT="$WORK/systemos.img"
echo "Creating ${SIZE_MIB} MiB APFS SystemOS volume (UUID $UUID)..."
truncate -s "${SIZE_MIB}M" "$TMP_OUT"
"$MKAPFS" -L SystemOS -u "$UUID" "$TMP_OUT"

OUT_LOOP=$(losetup --find --show "$TMP_OUT")
LOOPS+=("$OUT_LOOP")
mount -t apfs -o readwrite "$OUT_LOOP" "$WORK/mnt"
MOUNTS+=("$WORK/mnt")
M="$WORK/mnt"
chown 0:0 "$M"
chmod 0755 "$M"

echo "Copying SystemOS cryptex..."
copy_tree "$WORK/cx" "$M"

echo "Copying App cryptex..."
mkdir -p "$M/System/Volumes/Preboot/Cryptexes/App"
ln -sfn / "$M/System/Volumes/Preboot/Cryptexes/OS"
chown -h 0:0 "$M/System/Volumes/Preboot/Cryptexes/OS"
copy_tree "$WORK/app" "$M/System/Volumes/Preboot/Cryptexes/App"

echo "Copying read-only firmlink targets from OS Data template..."
for path in \
  System/Library/Assets \
  System/Library/AssetsV2 \
  System/Library/PreinstalledAssets \
  System/Library/PreinstalledAssetsV2 \
  System/Library/Speech \
  System/Library/CoreServices/CoreTypes.bundle/Contents/Library \
  usr/libexec/cups \
  usr/share/snmp; do
  if [ -d "$TEMPLATE/$path" ]; then
    copy_tree "$TEMPLATE/$path" "$M/$path"
  elif [ -e "$TEMPLATE/$path" ]; then
    mkdir -p "$M/$(dirname "$path")"
    tar --numeric-owner -C "$TEMPLATE/$(dirname "$path")" -cpf - "$(basename "$path")" \
      | tar --numeric-owner -C "$M/$(dirname "$path")" -xpf -
  fi
done

echo "Copying bulky read-only /Library directories to /System/Library/DroidVMData..."
for path in Library/Apple "Library/Application Support/Apple" Library/Documentation Library/WebServer; do
  if [ -d "$TEMPLATE/$path" ]; then
    copy_tree "$TEMPLATE/$path" "$M/System/Library/DroidVMData/$path"
  elif [ -e "$TEMPLATE/$path" ]; then
    mkdir -p "$M/System/Library/DroidVMData/$(dirname "$path")"
    tar --numeric-owner -C "$TEMPLATE/$(dirname "$path")" -cpf - "$(basename "$path")" \
      | tar --numeric-owner -C "$M/System/Library/DroidVMData/$(dirname "$path")" -xpf -
  fi
done

for path in Library Users Applications Volumes cores opt pkg usr/local \
  System/Library/Caches System/Volumes/Hardware System/Volumes/Data \
  System/Volumes/Preboot/com.apple.security.cryptexd/Cryptexes \
  sbin private/var private/etc private/tmp; do
  mkdir -p "$M/$path"
  chown 0:0 "$M/$path"
  chmod 0755 "$M/$path"
done

echo "Installing boot shims ($SHIMS/sbin) and /sbin/mount.real..."
install -m 0755 -o 0 -g 0 "$WORK/os/sbin/mount" "$M/sbin/mount.real"
for f in "$SHIMS"/sbin/*; do
  [ -f "$f" ] || continue
  install -m 0755 -o 0 -g 0 "$f" "$M/sbin/$(basename "$f")"
done

ln -sfn private/var "$M/var"
ln -sfn private/etc "$M/etc"
ln -sfn private/tmp "$M/tmp"
chown -h 0:0 "$M/var" "$M/etc" "$M/tmp"

du -sh "$M" | awk '{print "SystemOS used: " $1}'
sync

# Unmount and detach before hashing
umount "$M"
losetup -d "$OUT_LOOP"
# Remove last mount/loop from cleanup lists
unset 'MOUNTS[${#MOUNTS[@]}-1]'
unset 'LOOPS[${#LOOPS[@]}-1]'

mv -f "$TMP_OUT" "$OUT"
SIZE_BYTES=$(stat -c %s "$OUT")
SHA=$(piano_sha256_file "$OUT")
LAYOUT="linux-${SIZE_MIB}"
printf '{"volume_uuid": "%s", "size": %s, "sha256": "%s", "layout": "%s"}\n' \
  "$UUID" "$SIZE_BYTES" "$SHA" "$LAYOUT" > "$OUT.json"

if [ -n "${SUDO_UID:-}" ] && [ -n "${SUDO_GID:-}" ]; then
  chown "$SUDO_UID:$SUDO_GID" "$OUT" "$OUT.json"
fi
cat "$OUT.json"
