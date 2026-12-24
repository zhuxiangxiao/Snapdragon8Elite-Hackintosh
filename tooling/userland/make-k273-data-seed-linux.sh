#!/usr/bin/env bash
# Build fresh Linux-native macOS 27.3 APFS Data seed (scratch-data.img) using mkapfs + apfs-dkms.
# Usage: make-k273-data-seed-linux.sh [OS_DMG] [OUT_SEED] [SIZE_MIB]
set -euo pipefail
export PATH="/usr/sbin:/sbin:/usr/bin:/bin:$PATH"

P="${PIANO_REPO_ROOT:-$(cd "$(dirname "$0")/../.." && pwd)}"
export PIANO_REPO_ROOT="$P"
R="${UNIXNU_RESEARCH:-$P/unixnu-research}"

OS_DMG=${1:-$P/out/inputs/k273/26C5035r/141-22233-021.dmg}
OUT_SEED=${2:-$P/out/inputs/k273/root/scratch-data.img}
SIZE_MIB=${3:-12288}
VOLUME_UUID=${VOLUME_UUID:-8748FE31-7E7F-4BFA-A7E2-7A4F5E14D0F6}
PACKER=${PACKER:-}
if [ -z "$PACKER" ]; then
  for cand in "$R/DarwinBoot/Test/packed_ramdisk.py" \
              "$R/k27-tree/sources/UniXNU/drivers/DarwinBoot/Test/packed_ramdisk.py" \
              "$R/UniXNU/drivers/DarwinBoot/Test/packed_ramdisk.py"; do
    if [ -f "$cand" ]; then PACKER=$cand; break; fi
  done
fi
APFS_VOLUMES=${APFS_VOLUMES:-$R/k27-tree/scripts/apfs-volumes.py}

[ -f "$OS_DMG" ] || { echo "missing OS_DMG: $OS_DMG" >&2; exit 1; }
[ -n "$PACKER" ] && [ -f "$PACKER" ] || { echo "missing packed_ramdisk.py (run python3 scripts/fetch-pins.py)" >&2; exit 1; }
[ -f "$APFS_VOLUMES" ] || { echo "missing apfs-volumes.py: $APFS_VOLUMES" >&2; exit 1; }

# Optional per-unit inputs: canonicalise the paths that exist BEFORE the sudo re-exec (sudo's
# env_reset would otherwise drop them) and carry them across explicitly.
SEED_PASSTHROUGH=(PIANO_REPO_ROOT PIANO_WIFI_CONTROLS_BIN PIANO_WIFI_SUPPLICANT_BIN
                  PIANO_THERMALD_BIN PIANO_WIFI_JOIN_BIN)
for _var in "${SEED_PASSTHROUGH[@]}"; do
  _val="${!_var:-}"
  if [[ -n $_val && -d $_val ]]; then
    _canon=$(cd "$_val" && pwd -P)
    export "$_var=$_canon"
  elif [[ -n $_val && -e $_val ]]; then
    _canon="$(cd "$(dirname "$_val")" && pwd -P)/$(basename "$_val")"
    export "$_var=$_canon"
  fi
done

if [ "$(id -u)" -ne 0 ]; then
  SUDO_ENV=(VOLUME_UUID="$VOLUME_UUID" PACKER="$PACKER" APFS_VOLUMES="$APFS_VOLUMES" MKAPFS_BIN="${MKAPFS_BIN:-}")
  for _var in "${SEED_PASSTHROUGH[@]}"; do
    if [[ -n ${!_var:-} ]]; then SUDO_ENV+=("$_var=${!_var}"); fi
  done
  exec sudo "${SUDO_ENV[@]}" "$0" "$OS_DMG" "$OUT_SEED" "$SIZE_MIB"
fi

MKAPFS=${MKAPFS_BIN:-}
if [ -z "$MKAPFS" ]; then
  for cand in "$(command -v mkapfs 2>/dev/null || true)" /sbin/mkapfs /usr/sbin/mkapfs /usr/local/sbin/mkapfs; do
    if [ -n "$cand" ] && [ -x "$cand" ]; then MKAPFS=$cand; break; fi
  done
fi
[ -n "$MKAPFS" ] && [ -x "$MKAPFS" ] || { echo "missing mkapfs (install apfsprogs)" >&2; exit 1; }

if ! grep -q '^apfs ' /proc/modules; then
  modprobe apfs
fi

mkdir -p "$(dirname "$OUT_SEED")"
# Must live on ext4 disk, never /tmp (11 GiB tmpfs cannot hold a 12 GiB APFS image safely)
WORK="$(dirname "$OUT_SEED")/.data-seed-work.$$"
rm -rf "$WORK"
mkdir -p "$WORK/mnt" "$WORK/os"
MNT="$WORK/mnt"
OSM="$WORK/os"
IMAGE="$WORK/data.img"
LOOP=""
OS_LOOP=""

cleanup() {
  set +e
  mountpoint -q "$MNT" && umount "$MNT"
  mountpoint -q "$OSM" && umount "$OSM"
  [ -n "$LOOP" ] && losetup -d "$LOOP" 2>/dev/null || true
  [ -n "$OS_LOOP" ] && losetup -d "$OS_LOOP" 2>/dev/null || true
  rm -rf "$WORK"
}
trap cleanup EXIT

copy_tree() {
  local src=$1 dst=$2
  shift 2
  mkdir -p "$dst"
  tar --numeric-owner "$@" -C "$src" -cpf - . | tar --numeric-owner --no-same-owner --preserve-permissions -C "$dst" -xpf - 2>/dev/null || true
  tar --numeric-owner "$@" -C "$src" -cpf - . | tar --numeric-owner -C "$dst" -xpf -
}

echo "Creating ${SIZE_MIB} MiB sparse APFS Data image (UUID $VOLUME_UUID) in $IMAGE..."
truncate -s "${SIZE_MIB}M" "$IMAGE"
"$MKAPFS" -L Data -u "$VOLUME_UUID" "$IMAGE"

LOOP=$(losetup --find --show "$IMAGE")
OS_IS_RAW=$(python3 - "$OS_DMG" <<'PY'
import sys
with open(sys.argv[1], 'rb') as f:
    f.seek(32)
    print('1' if f.read(4) == b'NXSB' else '0')
PY
)
if [ "$OS_IS_RAW" = "1" ]; then
  OS_LOOP=$(losetup --find --show --read-only "$OS_DMG")
  OS_DEV="$OS_LOOP"
else
  OS_LOOP=$(losetup --find --show --read-only --partscan "$OS_DMG")
  OS_DEV=""
  for part in "${OS_LOOP}"p*; do
    [ -b "$part" ] || continue
    if python3 - "$part" <<'PY'
import sys
with open(sys.argv[1], 'rb') as f:
    f.seek(32)
    sys.exit(0 if f.read(4) == b'NXSB' else 1)
PY
    then
      OS_DEV="$part"
      break
    fi
  done
  [ -n "$OS_DEV" ] || { echo "Error: no APFS container (NXSB) found in $OS_DMG ($OS_LOOP)" >&2; exit 1; }
fi
mount -t apfs -o readwrite "$LOOP" "$MNT"
mount -t apfs -o ro "$OS_DEV" "$OSM"

chown 0:0 "$MNT"
chmod 0755 "$MNT"

TEMPLATE="$OSM/System/Library/Templates/Data"
[ -d "$TEMPLATE/private/var" ] || { echo "$OS_DMG: missing $TEMPLATE/private/var" >&2; exit 1; }

echo "Copying private/var (numeric IDs)..."
mkdir -p "$MNT/private/var"
chown 0:0 "$MNT/private" "$MNT/private/var"
chmod 0755 "$MNT/private" "$MNT/private/var"
tar --numeric-owner -C "$TEMPLATE/private/var" -cpf - . | tar --numeric-owner -C "$MNT/private/var" -xpf -

for directory in tmp log run vm folders db/dslocal/nodes/Default db/com.apple.xpc.launchd; do
  mkdir -p "$MNT/private/var/$directory"
done
chmod 1777 "$MNT/private/var/tmp"
mkdir -p -m 1777 "$MNT/private/tmp"

echo "Copying template top-level directories (excluding READONLY bundles)..."
for path in Library Users Applications Volumes cores opt usr/local System/Library/Caches System/Volumes/Hardware private/etc; do
  mkdir -p "$MNT/$path"
  if [ -d "$TEMPLATE/$path" ]; then
    tar --numeric-owner \
      --exclude='./Apple' \
      --exclude='./Application Support/Apple' \
      --exclude='./Documentation' \
      --exclude='./WebServer' \
      -C "$TEMPLATE/$path" -cpf - . | tar --numeric-owner -C "$MNT/$path" -xpf -
  elif [ -e "$TEMPLATE/$path" ]; then
    tar --numeric-owner -C "$TEMPLATE/$(dirname "$path")" -cpf - "$(basename "$path")" | tar --numeric-owner -C "$MNT/$(dirname "$path")" -xpf -
  fi
done

for p in Library/Apple "Library/Application Support/Apple" Library/Documentation Library/WebServer; do
  if [ -e "$MNT/$p" ] && [ ! -L "$MNT/$p" ]; then
    echo "ERROR: READONLY path $MNT/$p exists as a non-symlink!" >&2
    exit 1
  fi
  mkdir -p "$MNT/$(dirname "$p")"
  ln -s "/System/Library/DroidVMData/$p" "$MNT/$p"
  chown -h 0:0 "$MNT/$p"
done

mkdir -p "$MNT/System"
ln -s /System/Cryptexes "$MNT/System/Cryptexes"
chown -h 0:0 "$MNT/System/Cryptexes"
chmod 1777 "$MNT/Volumes" 2>/dev/null || true

echo "Installing settime.sh and org.droidvm.run.0.plist..."
cat <<'SETTIME' > "$MNT/private/var/settime.sh"
#!/bin/sh
args=$(sysctl -n kern.bootargs 2>/dev/null || true)
tz=
utc=
for w in $args; do
  case "$w" in
    droidvm-tz=*) tz=${w#droidvm-tz=} ;;
    droidvm-utc=*) utc=${w#droidvm-utc=} ;;
  esac
done
if [ -n "$tz" ] && [ -f "/usr/share/zoneinfo/$tz" ]; then
  ln -sf "/usr/share/zoneinfo/$tz" /private/etc/localtime 2>/dev/null || true
fi
now=$(date +%s 2>/dev/null || echo 0)
if [ -n "$utc" ] && [ "$now" -lt 1700000000 ]; then
  ts=$(date -u -r "$utc" +%m%d%H%M%Y.%S 2>/dev/null || true)
  [ -n "$ts" ] && date -u "$ts" >/dev/null 2>&1 || true
fi
SETTIME
chown 0:0 "$MNT/private/var/settime.sh"
chmod 0755 "$MNT/private/var/settime.sh"

mkdir -p -m 0755 "$MNT/Library/LaunchDaemons" "$MNT/Library/Managed Preferences" "$MNT/Library/Preferences"
chown 0:0 "$MNT/Library/LaunchDaemons" "$MNT/Library/Managed Preferences" "$MNT/Library/Preferences"

python3 - "$MNT" <<'PY'
import hashlib, os, plistlib, sys, uuid
from pathlib import Path

mnt = Path(sys.argv[1])

def write_root(rel, data, mode, fmt=plistlib.FMT_XML):
    p = mnt / rel
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_bytes(plistlib.dumps(data, fmt=fmt) if not isinstance(data, (bytes, bytearray)) else data)
    os.chown(p, 0, 0)
    os.chmod(p, mode)

# 1. Boot job
write_root('Library/LaunchDaemons/org.droidvm.run.0.plist', {
    'Label': 'org.droidvm.run.0',
    'RunAtLoad': True,
    'ProgramArguments': ['/bin/sh', '-c', 'sh /private/var/settime.sh'],
}, 0o644)

# 2. Setup done + SkipSetupItems
write_root('private/var/db/.AppleSetupDone', b'', 0o444)
skip_items = [
    'Accessibility', 'AdditionalPrivacySettings', 'Appearance', 'AppleID', 'AppStore', 'Biometric',
    'Diagnostics', 'DisplayTone', 'EnableLockdownMode', 'FileVault', 'iCloudDiagnostics', 'iCloudStorage',
    'Intelligence', 'Location', 'OSShowcase', 'Privacy', 'Restore', 'Safety', 'ScreenTime', 'Siri',
    'SoftwareUpdate', 'TermsOfAddress', 'TextSize', 'TOS', 'TouchIDPrompt', 'UnlockWithWatch',
    'Wallpaper', 'Welcome',
]
write_root('Library/Managed Preferences/com.apple.SetupAssistant.managed.plist',
           {'SkipSetupItems': skip_items}, 0o644)

# 3. Local admin user 'piano' (uid 501, gid 20, admin + staff)
dslocal = mnt / 'private/var/db/dslocal/nodes/Default'
name, password, uid = 'piano', 'piano123456', 501
salt = os.urandom(32)
iterations = 50000
entropy = hashlib.pbkdf2_hmac('sha512', password.encode(), salt, iterations, 128)
assert hashlib.pbkdf2_hmac('sha512', b'piano123456', salt, iterations, 128) == entropy
shadow = plistlib.dumps({'SALTED-SHA512-PBKDF2': {
    'entropy': entropy, 'iterations': iterations, 'salt': salt,
}}, fmt=plistlib.FMT_BINARY)
guid = str(uuid.uuid4()).upper()
write_root(dslocal.relative_to(mnt) / 'users' / f'{name}.plist', {
    'name': [name],
    'realname': [name],
    'uid': [str(uid)],
    'gid': ['20'],
    'home': [f'/Users/{name}'],
    'shell': ['/bin/zsh'],
    'generateduid': [guid],
    'passwd': ['********'],
    'authentication_authority': [';ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>', ';DisabledTags;SecureToken'],
    'ShadowHashData': [shadow],
    '_writers_passwd': [name],
    '_writers_realname': [name],
    '_writers_hint': [name],
}, 0o600, fmt=plistlib.FMT_BINARY)

for group in ('admin', 'staff'):
    gp = dslocal / 'groups' / f'{group}.plist'
    if not gp.is_file():
        raise SystemExit(f'missing {gp} in Data template')
    rec = plistlib.loads(gp.read_bytes())
    rec['users'] = [u for u in rec.get('users', []) if u != name] + [name]
    rec['groupmembers'] = [g for g in rec.get('groupmembers', []) if g != guid] + [guid]
    write_root(gp.relative_to(mnt), rec, 0o600, fmt=plistlib.FMT_BINARY)

# 4. Keyboard layout types (40 = ANSI)
write_root('Library/Preferences/com.apple.keyboardtype.plist', {
    'keyboardtype': {
        '20555-6900-0': 40,
        '20565-6900-0': 40,
        '4178-6900-0': 40,
    }
}, 0o644)

# 5. Disable crash-looping/spinning Class A daemons on first boot (docs/policy.md §4.1).
# The ecosystem daemons stay enabled on purpose and are never listed here or in disabled.501:
# com.apple.fairplayd (DRM), com.apple.identityservicesd (iCloud / Apple ID), com.apple.bluetoothd
# (Bluetooth + AirDrop), com.apple.sharingd (AirDrop / Handoff), and com.apple.filesystems.fskitd
# (external USB NTFS/exFAT/FAT32 Finder auto-mount via PianoUsbHostStack-gated lifs).
write_root('private/var/db/com.apple.xpc.launchd/disabled.plist', {
    'com.apple.watchdogd': True,
    'com.apple.mobileactivationd': True,
    'com.apple.security.xprotectd': True,
    'com.apple.PerfPowerServices': True,
    'com.apple.AppSSODaemon': True,
    'com.apple.security.cryptexd': True,
}, 0o644)
write_root('private/var/db/com.apple.xpc.launchd/disabled.501.plist', {
    'com.apple.passd': True,
    'com.apple.routined': True,
}, 0o644)

# 6. Install v11 userland helpers, daemons, tools, and pre-seeded login wallpapers
repo_root = Path(os.environ.get('PIANO_REPO_ROOT', str(Path(__file__).resolve().parents[2])))

def ensure_root_dir(rel, mode=0o755):
    cur = mnt
    for part in Path(rel).parts:
        cur = cur / part
        if not cur.exists():
            cur.mkdir()
            os.chown(cur, 0, 0)
            os.chmod(cur, mode)

for d in ('usr/local', 'usr/local/libexec', 'usr/local/bin', 'Library/LaunchAgents', 'Library/LaunchDaemons'):
    ensure_root_dir(d, 0o755)

files_to_install = [
    ('tooling/userland/piano-login-front/piano-login-front.sh', 'usr/local/libexec/piano-login-front', 0o755),
    ('tooling/userland/piano-login-front/com.unixnu.piano-login-front.plist', 'Library/LaunchAgents/com.unixnu.piano-login-front.plist', 0o644),
    ('tooling/native/piano-policy-agent/piano-policy-agent.sh', 'usr/local/libexec/piano-policy-agent', 0o755),
    ('tooling/native/piano-policy-agent/com.unixnu.piano-policy-agent.plist', 'Library/LaunchDaemons/com.unixnu.piano-policy-agent.plist', 0o644),
    ('tooling/native/piano-persist/piano-persist.sh', 'usr/local/libexec/piano-persist', 0o755),
    ('tooling/native/piano-persist/org.piano.persist.plist', 'Library/LaunchDaemons/org.piano.persist.plist', 0o644),
    ('tooling/native/piano-policy-agent/com.unixnu.piano-slim-session.plist', 'Library/LaunchAgents/com.unixnu.piano-slim-session.plist', 0o644),
    ('tooling/native/piano-lw-quiet/piano-lw-quiet.sh', 'usr/local/libexec/piano-lw-quiet', 0o755),
    ('tooling/native/piano-lw-quiet/com.unixnu.piano-lw-quiet.plist', 'Library/LaunchDaemons/com.unixnu.piano-lw-quiet.plist', 0o644),
    ('tooling/userland/piano-keyboard-type.sh', 'usr/local/libexec/piano-keyboard-type', 0o755),
    ('tooling/userland/com.unixnu.piano-keyboard-type.plist', 'Library/LaunchDaemons/com.unixnu.piano-keyboard-type.plist', 0o644),
    # The AirDrop / Wi-Fi ecosystem line (same dests as configs/userland.toml's ESP path): the
    # airportd adoption kick and the runtime sync/repair tool, both pure repo scripts.
    ('tooling/userland/piano-airportd-kick/piano-airportd-kick.sh', 'usr/local/libexec/piano-airportd-kick', 0o755),
    ('tooling/userland/piano-airportd-kick/com.unixnu.piano-airportd-kick.plist', 'Library/LaunchDaemons/com.unixnu.piano-airportd-kick.plist', 0o644),
    ('tooling/userland/sync-runtime.sh', 'usr/local/bin/piano-sync-runtime', 0o755),
]
# Optional locally built diagnostic tools (not tracked in Git): install when present,
# skip cleanly on a fresh open-source clone.
if (repo_root / 'out/v9-tools/pianousb-shell').is_file():
    files_to_install.extend([
        ('out/v9-tools/pianousb-shell', 'usr/local/libexec/pianousb-shell', 0o755),
        ('tooling/native/pianousb-shell/com.unixnu.pianousb-shell.plist',
         'Library/LaunchDaemons/com.unixnu.pianousb-shell.plist', 0o644),
    ])
else:
    print('note: out/v9-tools/pianousb-shell not present; skipping optional USB shell daemon')
if (repo_root / 'out/v9-tools/gpu-qualification-pixels').is_file():
    files_to_install.append(('out/v9-tools/gpu-qualification-pixels', 'usr/local/bin/gpu-qualification-pixels', 0o755))
else:
    print('note: out/v9-tools/gpu-qualification-pixels not present; skipping optional GPU pixel probe')
# The compiled Wi-Fi units (piano-wifi-controls / piano-wifi-supplicant: arm64 Mach-O from the
# repo's C sources) deploy only when the build supplies them, exactly like piano-thermald above.
for wifi_env, wifi_name in (('PIANO_WIFI_CONTROLS_BIN', 'piano-wifi-controls'),
                            ('PIANO_WIFI_SUPPLICANT_BIN', 'piano-wifi-supplicant'),
                            ('PIANO_WIFI_JOIN_BIN', 'piano-wifi-join')):
    wifi_bin = os.environ.get(wifi_env)
    if wifi_bin:
        wifi_bin = str(Path(wifi_bin).resolve())
        assert Path(wifi_bin).is_file(), f'{wifi_env} must name the locally built {wifi_name} executable'
        files_to_install.extend([
            (wifi_bin, f'usr/local/libexec/{wifi_name}', 0o755),
            (f'tooling/native/{wifi_name}/com.unixnu.{wifi_name}.plist',
             f'Library/LaunchDaemons/com.unixnu.{wifi_name}.plist', 0o644),
        ])
thermald_bin = os.environ.get('PIANO_THERMALD_BIN')
if thermald_bin:
    thermald_source = repo_root / 'drivers/PianoThermal/thermald/piano-thermald.c'
    thermald_header = repo_root / 'drivers/PianoThermal/thermald/ThermalNotifyMap.h'
    assert thermald_source.is_file() and thermald_header.is_file(), 'missing piano-thermald source inputs'
    thermald_bin = str(Path(thermald_bin).resolve())
    assert Path(thermald_bin).is_file(), 'PIANO_THERMALD_BIN must name the locally built piano-thermald executable'
    files_to_install.extend([
        (thermald_bin, 'usr/local/libexec/piano-thermald', 0o755),
        ('drivers/PianoThermal/thermald/org.piano.thermald.plist', 'Library/LaunchDaemons/org.piano.thermald.plist', 0o644),
    ])
for src_rel, dst_rel, mode in files_to_install:
    src_path = repo_root / src_rel
    assert src_path.is_file(), f'missing {src_path}'
    write_root(dst_rel, src_path.read_bytes(), mode)

still_png_path = repo_root / 'out/wallpaper/still.png'
still_meta_path = repo_root / 'out/wallpaper/Metadata.plist'
if still_png_path.is_file() and still_meta_path.is_file():
    still_png = still_png_path.read_bytes()
    still_meta = still_meta_path.read_bytes()
    ensure_root_dir('private/var/db/Wallpapers', 0o755)
    for w_guid in ('FFFFEEEE-DDDD-CCCC-BBBB-AAAA00000000', 'FFFFEEEE-DDDD-CCCC-BBBB-AAAA0000005C', guid):
        ensure_root_dir(f'private/var/db/Wallpapers/{w_guid}', 0o755)
        write_root(f'private/var/db/Wallpapers/{w_guid}/Wallpaper.png', still_png, 0o644)
        write_root(f'private/var/db/Wallpapers/{w_guid}/Metadata.plist', still_meta, 0o644)
else:
    print('note: out/wallpaper/{still.png,Metadata.plist} not present; skipping optional login wallpaper pre-seed')
PY

echo "Creating /Users/piano home with .skipbuddy..."
USER_TMPL="$TEMPLATE/Library/User Template"
[ -d "$USER_TMPL/Non_localized" ] || USER_TMPL="$OSM/System/Library/User Template"
[ -d "$USER_TMPL/Non_localized" ] || { echo "missing User Template" >&2; exit 1; }

HOME_DIR="$MNT/Users/piano"
mkdir -p "$HOME_DIR"
for part in Non_localized English.lproj; do
  if [ -d "$USER_TMPL/$part" ]; then
    tar --numeric-owner -C "$USER_TMPL/$part" -cpf - . | tar --numeric-owner -C "$HOME_DIR" -xpf -
  fi
done
touch "$HOME_DIR/.skipbuddy"
chown -R 501:20 "$HOME_DIR"
chmod 0750 "$HOME_DIR"
for priv in Desktop Documents Downloads Library Movies Music Pictures; do
  [ -d "$HOME_DIR/$priv" ] && chmod 0700 "$HOME_DIR/$priv"
done
if [ -f "$USER_TMPL/__permissions.plist" ]; then
  python3 - "$USER_TMPL/__permissions.plist" "$HOME_DIR" <<'PY'
import os, plistlib, sys
from pathlib import Path
perms_file, home = Path(sys.argv[1]), Path(sys.argv[2])
for entry in plistlib.loads(perms_file.read_bytes()):
    if entry.get('Command') == 'CHMOD':
        mode = int(entry['Argument'], 8)
        for rel in entry.get('Paths', []):
            t = home / rel.lstrip('/')
            if t.exists():
                os.chmod(t, mode)
PY
fi

# Pre-seed piano desktop wallpaper store when optional wallpaper assets are present
if [ -f "$P/out/wallpaper/Index.plist" ]; then
  WP_STORE="$HOME_DIR/Library/Application Support/com.apple.wallpaper/Store"
  mkdir -p "$HOME_DIR/Library/Application Support" "$HOME_DIR/Library/Application Support/com.apple.wallpaper" "$WP_STORE"
  cp "$P/out/wallpaper/Index.plist" "$WP_STORE/Index.plist"
  chown -R 501:20 "$HOME_DIR/Library/Application Support"
  chmod 0700 "$HOME_DIR/Library/Application Support"
  chmod 0755 "$HOME_DIR/Library/Application Support/com.apple.wallpaper" "$WP_STORE"
  chmod 0644 "$WP_STORE/Index.plist"
else
  echo "note: $P/out/wallpaper/Index.plist not present; skipping optional desktop wallpaper store pre-seed"
fi

rm -f "$MNT/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist"

USED_MIB=$(du -sm "$MNT" | awk '{print $1}')
echo "Seed volume used: ${USED_MIB} MiB"
df -h "$MNT"
if [ "$USED_MIB" -ge 80 ]; then
  echo "ERROR: Seed volume used ${USED_MIB} MiB >= 80 MiB limit!" >&2
  exit 1
fi

sync
umount "$MNT"
umount "$OSM"
losetup -d "$LOOP"
losetup -d "$OS_LOOP"
LOOP=""
OS_LOOP=""

echo "Checking APFS volume metadata..."
python3 "$APFS_VOLUMES" "$IMAGE"

echo "Packing to DBRDISK1 ($OUT_SEED)..."
rm -f "${OUT_SEED}.tmp"
python3 "$PACKER" "$IMAGE" "${OUT_SEED}.tmp"
mv -f "${OUT_SEED}.tmp" "$OUT_SEED"
if [ -n "${SUDO_UID:-}" ] && [ -n "${SUDO_GID:-}" ]; then
  chown "$SUDO_UID:$SUDO_GID" "$OUT_SEED"
fi
ls -lh "$OUT_SEED"
