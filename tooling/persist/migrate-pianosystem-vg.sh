#!/bin/bash
# migrate-pianosystem-vg.sh — ADR-001 single-volume PianoSystem (S) + Data (D) APFS Volume Group.
#
# Runs as root on the live tablet. Detects the mounted Data volume (/System/Volumes/Data, diskXs1)
# and its APFS container (diskX), then — under --apply — assigns the Data role, creates a merged
# single System volume "PianoSystem" (role S) linked to Data in the same container, populates it
# from the merged read-only / tree (minus the bulky / transient / mount subtrees), records it in
# /etc/fstab and prints the export line the unified single-volume RAM boot image consumes
# (tooling/k273/build-k273-image.sh PIANO_SINGLE_VOLUME_UUID). PianoOS and PianoSystemOS are left
# untouched, so v13.18 stays instantly bootable (docs/archive/adr/ADR-001-apfs-volume-group.md).
#
#   --dry-run   (default) print the plan and the detected volumes; change nothing
#   --apply     perform the migration (idempotent: an existing PianoSystem volume group is reported
#               and the script exits 0 with its UUID)
#
# Conventions follow tooling/pool/pool-device.sh (DISKUTIL/PLUTIL plist parsing, volumes_of, the
# "UUID=... none apfs ro,noauto" fstab lines). Pure macOS bash 3.2; no CLT stubs.
set -euo pipefail

DISKUTIL=${PIANO_DISKUTIL:-/usr/sbin/diskutil}
PLUTIL=${PIANO_PLUTIL:-/usr/bin/plutil}
MOUNT=${PIANO_MOUNT:-/sbin/mount}
UMOUNT=${PIANO_UMOUNT:-/sbin/umount}
DITTO=/usr/bin/ditto
FIND=/usr/bin/find
FSTAB=${PIANO_FSTAB:-/etc/fstab}
DATA_MOUNT=${PIANO_DATA_MOUNT:-/System/Volumes/Data}
ROOT=${PIANO_MERGED_ROOT:-/}
VG_NAME=PianoSystem
MIN_FREE_BYTES=$((32 * 1024 * 1024 * 1024))   # >= 32 GiB free in the container before we touch it

# rp REL: a path under the merged root without a double slash when ROOT is "/"
rp() { if [ "$ROOT" = "/" ]; then echo "/$1"; else echo "$ROOT/$1"; fi; }

MODE=dry-run
case "${1:---dry-run}" in
  --dry-run) MODE=dry-run ;;
  --apply)   MODE=apply ;;
  -h|--help)
    echo "usage: migrate-pianosystem-vg.sh [--dry-run|--apply]" >&2
    exit 0 ;;
  *)
    echo "usage: migrate-pianosystem-vg.sh [--dry-run|--apply]" >&2
    exit 2 ;;
esac

log() { echo "migrate-pianosystem-vg: $*"; }
die() { echo "migrate-pianosystem-vg: $*" >&2; exit 1; }
is_uuid() { [[ "$1" =~ ^[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}$ ]]; }

# plist TARGET KEY: one value of `diskutil info -plist TARGET` (pool-device.sh convention)
plist() {
  "$DISKUTIL" info -plist "$1" 2> /dev/null | "$PLUTIL" -extract "$2" raw -o - - 2> /dev/null
}

# volumes_of CONTAINER: tab-separated DISK/UUID/NAME for every volume of a container
# (diskutil apfs list, text; a NAME may contain spaces, so consumers split on \t, not whitespace)
volumes_of() {
  "$DISKUTIL" apfs list "$1" 2> /dev/null | awk '
    BEGIN { OFS = "\t" }
    /APFS Volume Disk \(Role\):/ { if (d != "") print d, u, n; d = $5; u = ""; n = "" }
    /Volume UUID:/ { u = $NF }
    /Name:/ { sub(/^.*Name:[ ]*/, ""); sub(/[ ]*\(Case-.*$/, ""); n = $0 }
    END { if (d != "") print d, u, n }'
}

# fstab_add LINE: append LINE to /etc/fstab unless an identical line is already there (idempotent)
fstab_add() {
  if grep -qxF "$1" "$FSTAB" 2> /dev/null; then log "fstab: already present: $1"; return 0; fi
  printf '%s\n' "$1" >> "$FSTAB"
  log "fstab: added $1"
}

# verify_root DIR: the single-volume read-only root essentials — the five mountpoint dirs
# populate() excludes from the copy, SystemVersion.plist and the dyld cache. The idempotent
# existing-PianoSystem branch checks the same caliber.
verify_root() {
  local req
  for req in dev Volumes System/Volumes/Data private/var/vm private/tmp; do
    [ -d "$1/$req" ] || return 1
  done
  [ -f "$1/System/Library/CoreServices/SystemVersion.plist" ] || return 1
  [ -e "$1/private/preboot/System/Library/Caches/com.apple.dyld" ] || return 1
  return 0
}

# ---------------------------------------------------------------- detection
[ -d "$DATA_MOUNT" ] || die "$DATA_MOUNT is not mounted (run on the live tablet)"
dev_node=$("$DISKUTIL" info "$DATA_MOUNT" 2> /dev/null | awk -F': ' '/Device Node/ { print $2 }' | tr -d '[:space:]')
[ -n "$dev_node" ] || die "cannot read the Device Node of $DATA_MOUNT"
DATA_DEV=${dev_node#/dev/}
CONTAINER=$(plist "$DATA_MOUNT" APFSContainerReference)
[[ "$CONTAINER" =~ ^disk[0-9]+$ ]] || die "invalid APFS container for $DATA_MOUNT: '$CONTAINER'"
DATA_UUID=$(plist "$DATA_MOUNT" VolumeUUID)
log "Data volume $DATA_DEV ($DATA_UUID) lives in container $CONTAINER"

# legacy_uuid NAME: the UUID of the container volume whose Name is NAME (empty when absent)
legacy_uuid() { volumes_of "$CONTAINER" | awk -F'\t' -v n="$1" '$3 == n { print $2; exit }'; }

# ---------------------------------------------------------------- idempotent refusal
existing_line=$(volumes_of "$CONTAINER" | awk -F'\t' -v n="$VG_NAME" '$3 == n { print; exit }')
if [ -n "$existing_line" ]; then
  # An existing $VG_NAME volume counts as "in place" only once its read-only root is whole:
  # mount it read-only and check the same caliber as the verify section (verify_root) before
  # exporting its UUID — a half-made volume from an interrupted earlier --apply must not
  # masquerade as a finished migration.
  IFS=$'\t' read -r existing_dev existing_uuid _rest <<< "$existing_line"
  log "a $VG_NAME volume already exists in $CONTAINER (/dev/$existing_dev) — verifying its read-only root before reusing it"
  VCHK=$(mktemp -d /tmp/piano-system-verify-XXXXXX)
  vchk_ok=no
  if "$MOUNT" -t apfs -r "/dev/$existing_dev" "$VCHK" > /dev/null 2>&1; then
    verify_root "$VCHK" && vchk_ok=yes
    "$UMOUNT" "$VCHK" > /dev/null 2>&1 || "$DISKUTIL" unmount "$VCHK" > /dev/null 2>&1 || true
  fi
  rmdir "$VCHK" > /dev/null 2>&1 || true
  if [ "$vchk_ok" = yes ]; then
    log "$VG_NAME verified complete — Volume Group in place, nothing to do"
    echo "export PIANO_SINGLE_VOLUME_UUID=$existing_uuid"
    exit 0
  fi
  die "the existing $VG_NAME volume (/dev/$existing_dev) is incomplete (a mountpoint dir, SystemVersion.plist or the dyld cache is missing) — check it manually (re-populate it, or diskutil apfs deleteVolume /dev/$existing_dev) before re-running --apply; refusing to export an unbootable UUID"
fi

# ---------------------------------------------------------------- free-space gate
free=$("$DISKUTIL" apfs list -plist "$CONTAINER" 2> /dev/null | "$PLUTIL" -extract Containers.0.CapacityFree raw -o - - 2> /dev/null)
case "$free" in ''|*[!0-9]*) die "cannot read the container $CONTAINER free space" ;; esac
[ "$free" -ge "$MIN_FREE_BYTES" ] ||
  die "container $CONTAINER has $free bytes free; need at least $MIN_FREE_BYTES (32 GiB) for $VG_NAME"
log "container $CONTAINER free: $free bytes (>= $MIN_FREE_BYTES required)"

if [ "$MODE" = dry-run ]; then
  log "dry-run plan:"
  log "  1. $DISKUTIL apfs changeVolumeRole $DATA_DEV D"
  log "  2. $DISKUTIL apfs addVolume $CONTAINER APFS $VG_NAME -role S -groupWith $DATA_DEV -nomount"
  log "  3. mount $VG_NAME, ditto the merged $ROOT tree (excluding $(rp System/Volumes/Data), $(rp dev), $(rp Volumes), $(rp private/var/vm), $(rp private/tmp)), create the 5 excluded mountpoint dirs, verify them + SystemVersion.plist + the dyld cache, unmount"
  log "  4. fstab: UUID=<new $VG_NAME uuid> none apfs ro,noauto (+ legacy SystemOS / Macintosh HD if absent)"
  log "  5. $DISKUTIL apfs listVolumeGroups + print export PIANO_SINGLE_VOLUME_UUID=<uuid>"
  exit 0
fi

# ---------------------------------------------------------------- 1. Data role
log "assigning the Data role to $DATA_DEV"
"$DISKUTIL" apfs changeVolumeRole "$DATA_DEV" D || die "changeVolumeRole $DATA_DEV D failed"

# ---------------------------------------------------------------- 2. create PianoSystem (S) grouped with Data
# The rollback trap goes up BEFORE addVolume: a half-made volume (addVolume/mount/ditto/verify
# failure or a signal between here and MIGRATION_COMPLETE=1) must not survive for the next
# --apply to mistake it for a finished migration. cleanup() only ever deletes $CREATED_PS_DISK
# — never $DATA_DEV or any pre-existing volume.
CREATED_PS_DISK=""
MIGRATION_COMPLETE=0
MNT=""
cleanup() {
  if [ -n "$MNT" ] && [ -d "$MNT" ]; then
    "$UMOUNT" "$MNT" > /dev/null 2>&1 || "$DISKUTIL" unmount "$MNT" > /dev/null 2>&1 || true
    rmdir "$MNT" > /dev/null 2>&1 || true
  fi
  if [ -n "$CREATED_PS_DISK" ] && [ "$MIGRATION_COMPLETE" != 1 ]; then
    log "rolling back the half-made $VG_NAME volume /dev/$CREATED_PS_DISK (deleteVolume; $DATA_DEV and the existing volumes stay untouched)"
    "$DISKUTIL" apfs deleteVolume "/dev/$CREATED_PS_DISK" > /dev/null 2>&1 ||
      log "note: deleteVolume /dev/$CREATED_PS_DISK failed — check it manually before re-running --apply"
  fi
}
trap cleanup EXIT

log "creating $VG_NAME (role S) in $CONTAINER grouped with $DATA_DEV"
out=$("$DISKUTIL" apfs addVolume "$CONTAINER" APFS "$VG_NAME" -role S -groupWith "$DATA_DEV" -nomount 2>&1) ||
  die "addVolume failed: $out"
# the new volume's device token; diskutil may wrap it in parentheses, so both forms parse
PS_DISK=$(echo "$out" | sed -n 's/^Created new APFS Volume \((\)\{0,1\}\(disk[0-9]*s[0-9]*\).*/\2/p' | tail -1)
[ -n "$PS_DISK" ] || die "addVolume printed no new volume: $out"
CREATED_PS_DISK="$PS_DISK"
PS_UUID=$(plist "/dev/$PS_DISK" VolumeUUID)
is_uuid "$PS_UUID" || die "the new $PS_DISK has an unreadable UUID: '$PS_UUID'"
log "created $VG_NAME as $PS_DISK ($PS_UUID)"

# ---------------------------------------------------------------- 3. populate from the merged / tree
# ditto has no exclude, so we walk the top level and the two parents that hide an excluded child
# ($ROOT/System -> Volumes/Data, $ROOT/private -> var/vm + tmp) and ditto everything else wholesale.
MNT=$(mktemp -d /tmp/piano-system-XXXXXX)

# ditto_here SRC DST SKIP_NAMES: ditto every entry of SRC into DST except the named children
ditto_here() {
  local src=$1 dst=$2 skip=" $3 " entry name
  mkdir -p "$dst" || return 1
  while IFS= read -r entry; do
    name=${entry##*/}
    case "$skip" in *" $name "*) continue ;; esac
    "$DITTO" "$entry" "$dst/$name" || return 1
  done < <("$FIND" "$src" -mindepth 1 -maxdepth 1)
}
copy_system() {   # /System minus Volumes/Data (Volumes is copied, minus Data)
  local mnt=$1 entry name
  mkdir -p "$mnt" || return 1
  while IFS= read -r entry; do
    name=${entry##*/}
    if [ "$name" = Volumes ]; then ditto_here "$(rp System/Volumes)" "$mnt/Volumes" "Data" || return 1
    else "$DITTO" "$entry" "$mnt/$name" || return 1; fi
  done < <("$FIND" "$(rp System)" -mindepth 1 -maxdepth 1)
}
copy_private() {  # /private minus tmp and var/vm
  local mnt=$1 entry name
  mkdir -p "$mnt" || return 1
  while IFS= read -r entry; do
    name=${entry##*/}
    if [ "$name" = var ]; then ditto_here "$(rp private/var)" "$mnt/var" "vm" || return 1
    elif [ "$name" = tmp ]; then continue
    else "$DITTO" "$entry" "$mnt/$name" || return 1; fi
  done < <("$FIND" "$(rp private)" -mindepth 1 -maxdepth 1)
}
populate() {      # the merged / tree minus dev, Volumes, System/Volumes/Data, private/var/vm, private/tmp
  local mnt=$1 entry name
  mkdir -p "$mnt" || return 1
  while IFS= read -r entry; do
    name=${entry##*/}
    case "$name" in
      dev|Volumes) continue ;;
      System)      copy_system "$mnt/System" || return 1 ;;
      private)     copy_private "$mnt/private" || return 1 ;;
      *)           "$DITTO" "$entry" "$mnt/$name" || return 1 ;;
    esac
  done < <("$FIND" "$ROOT" -mindepth 1 -maxdepth 1)
}

log "mounting /dev/$PS_DISK at $MNT"
"$MOUNT" -t apfs "/dev/$PS_DISK" "$MNT" || die "mount /dev/$PS_DISK at $MNT failed"
log "copying the merged $ROOT tree into $VG_NAME (excluding Data, dev, Volumes, var/vm, tmp)"
populate "$MNT" || die "populating $VG_NAME from $ROOT failed"

# populate() excludes these from the copy, but the read-only root still needs them as empty
# mountpoints: without them the kernel fails namei ENOENT on devfs_kernel_mount("/dev") and
# the Data mount at single-volume boot (and /tmp -> private/tmp would dangle).
mkdir -p "$MNT/dev" "$MNT/Volumes" "$MNT/System/Volumes/Data" "$MNT/private/var/vm" "$MNT/private/tmp" ||
  die "creating the $VG_NAME mountpoint dirs failed"
chmod 0755 "$MNT/dev" "$MNT/Volumes" "$MNT/System/Volumes/Data" "$MNT/private/var/vm" ||
  die "chmod 0755 on the $VG_NAME mountpoint dirs failed"
chmod 1777 "$MNT/private/tmp" ||
  die "chmod 1777 on $VG_NAME/private/tmp failed"

# the shims the merged tree carries must survive the copy
[ -e "$MNT/sbin/mount" ] && [ -e "$MNT/sbin/fsck" ] || log "note: /sbin/mount or /sbin/fsck shim missing in the copy"
verify_root "$MNT" ||
  die "$VG_NAME failed verification: dev, Volumes, System/Volumes/Data, private/var/vm, private/tmp, /System/Library/CoreServices/SystemVersion.plist and /private/preboot/System/Library/Caches/com.apple.dyld must all be present"
log "$VG_NAME verified: the 5 mountpoint dirs + SystemVersion.plist + the dyld cache are present"

# unmount before the fstab step; the trap stays armed until MIGRATION_COMPLETE=1 so a failure
# anywhere below still rolls the half-made volume back.
"$UMOUNT" "$MNT" > /dev/null 2>&1 || "$DISKUTIL" unmount "$MNT" > /dev/null 2>&1 ||
  log "note: could not unmount $MNT (it will detach at reboot)"
rmdir "$MNT" > /dev/null 2>&1 || true
MNT=""

# ---------------------------------------------------------------- 4. /etc/fstab
fstab_add "UUID=$PS_UUID none apfs ro,noauto"
for legacy_name in SystemOS "Macintosh HD" PianoSystemOS PianoOS; do
  lu=$(legacy_uuid "$legacy_name")
  if [ -n "$lu" ]; then
    fstab_add "UUID=$lu none apfs ro,noauto"
  else
    log "fstab: no legacy volume named '$legacy_name' in $CONTAINER (skipped)"
  fi
done

# every verification and the fstab entries are in place: disarm the rollback.
MIGRATION_COMPLETE=1

# ---------------------------------------------------------------- 5. report
log "volume groups in $CONTAINER:"
"$DISKUTIL" apfs listVolumeGroups 2> /dev/null || log "note: listVolumeGroups reported nothing parseable"
log "ready — build the unified single-volume RAM boot image with:"
echo "export PIANO_SINGLE_VOLUME_UUID=$PS_UUID"
