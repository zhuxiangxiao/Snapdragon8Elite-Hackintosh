#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
ROOT=/; APPLY=0; FIX_APPLE=0; CLEAN_GPU_FLOOR=0; FIX_WIFI_EN0=0
# PIANO_BT_RUNTIME_DIR is the environment form of --bt-runtime-dir (the Bluetooth Path 1 tree to
# publish under /private/var/piano/bluetooth-path1); an explicit flag still wins.
GPU_BUNDLE=; THERMALD_BIN=; BT_RUNTIME_DIR=${PIANO_BT_RUNTIME_DIR:-}; HAL_BUNDLE=; PIANO_STATUS=; DYNAMIC_ISLAND=
usage() { echo 'sync-runtime.sh [--root DIR] [--apply] [--gpu-bundle PATH] [--fix-apple-dir] [--clean-legacy-gpu-floor] [--fix-wifi-en0] [--thermald-bin PATH] [--bt-runtime-dir PATH] [--hal-bundle PATH] [--piano-status PATH] [--dynamic-island DIR]'; }
while (($#)); do
  case $1 in
    --root) ROOT=$2; shift 2 ;; --apply) APPLY=1; shift ;;
    --gpu-bundle) GPU_BUNDLE=$2; shift 2 ;; --fix-apple-dir) FIX_APPLE=1; shift ;;
    --clean-legacy-gpu-floor) CLEAN_GPU_FLOOR=1; shift ;;
    --fix-wifi-en0) FIX_WIFI_EN0=1; shift ;;
    --thermald-bin) THERMALD_BIN=$2; shift 2 ;; --bt-runtime-dir) BT_RUNTIME_DIR=$2; shift 2 ;;
    --hal-bundle) HAL_BUNDLE=$2; shift 2 ;; --piano-status) PIANO_STATUS=$2; shift 2 ;; --dynamic-island) DYNAMIC_ISLAND=$2; shift 2 ;; -h|--help) usage; exit 0 ;;
    *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done
[[ -d $ROOT ]] || { echo 'root directory does not exist' >&2; exit 2; }
ROOT=$(cd "$ROOT" && pwd -P)
SCRIPT_DIR=$(cd "$(dirname "$0")/../.." && pwd -P)
STAMP=$(date -u +%Y%m%dT%H%M%SZ)
# stat(1) ships two incompatible dialects (BSD's -f format vs GNU's -c); pick once so the mode/owner
# probes never read the wrong dialect's output (GNU stat -f %Lp exits 0 with junk, which would then
# fail chmod). The owner group follows the platform: wheel on Darwin, root elsewhere.
if stat --version >/dev/null 2>&1; then
  stat_mode() { stat -c %a "$1"; }
  stat_uid() { stat -c %u "$1"; }
  stat_gid() { stat -c %g "$1"; }
  stat_owner() { stat -c '%U:%G' "$1"; }
else
  stat_mode() { stat -f %Lp "$1"; }
  stat_uid() { stat -f %u "$1"; }
  stat_gid() { stat -f %g "$1"; }
  stat_owner() { stat -f '%Su:%Sg' "$1"; }
fi
if [[ "$(uname)" == Darwin ]]; then OWNER_GROUP=wheel; else OWNER_GROUP=root; fi
# Receipt hashes: shasum where present, sha256sum otherwise (same "<hash>  <path>" shape).
if command -v shasum >/dev/null 2>&1; then HASH_CMD=(shasum -a 256); else HASH_CMD=(sha256sum); fi
STATE="$ROOT/private/var/db/piano-userland"
BACKUP="$STATE/backups/$STAMP"
RECEIPT="$STATE/receipt.tsv"
CHANGES=0
target() { printf '%s%s' "${ROOT%/}" "$1"; }
if ((APPLY)); then mkdir -p "$STATE"; [[ -e $RECEIPT ]] || : > "$RECEIPT"; fi
backup_file() {
  local src=$1 out="$BACKUP/$(basename "$1")"
  if [[ -e $src || -L $src ]]; then
    if ((APPLY)); then mkdir -p "$BACKUP"; cp -a "$src" "$out"; fi
  fi
}
install_file() {
  local src=$1 dst=$2 mode=$3 label=$4 current owner
  [[ -f $src ]] || { echo "missing source: $src" >&2; return 1; }
  current=$(stat_mode "$dst" 2>/dev/null || true)
  owner=$(stat_owner "$dst" 2>/dev/null || true)
  if [[ $ROOT != / ]]; then owner="root:$OWNER_GROUP"; fi
  if [[ -f $dst ]] && cmp -s "$src" "$dst" && [[ $current == "$mode" && $owner == "root:$OWNER_GROUP" ]]; then echo "unchanged $label"; return 0; fi
  echo "would install $label"; CHANGES=$((CHANGES + 1)); ((APPLY)) || return 0
  backup_file "$dst"; mkdir -p "$(dirname "$dst")"; cp "$src" "$dst"; chmod "$mode" "$dst"
  if [[ $ROOT == / ]]; then chown "root:$OWNER_GROUP" "$dst"; fi
  printf '%s\t%s\t%s\n' "$STAMP" "$label" "$("${HASH_CMD[@]}" "$dst" | awk '{print $1}')" >> "$RECEIPT"
}
has_restricted_flag() {
  local flags
  flags=$(stat -f '%Sf' "$1" 2>/dev/null || true)
  case ",$flags," in *,restricted,*) return 0 ;; *) return 1 ;; esac
}
apply_darwin_tree_metadata() {
  local dst=$1
  chown -R "root:$OWNER_GROUP" "$dst"
  chflags -R restricted "$dst" 2>/dev/null || true
  # XNU 0078 (native_macos_gpu_bundle_vnode_allowed) requires /Library/GPUBundles itself to carry root:wheel + SF_RESTRICTED.
  if [[ $dst == /Library/GPUBundles/* ]]; then
    chown "root:$OWNER_GROUP" /Library/GPUBundles && chmod 755 /Library/GPUBundles
    chflags restricted /Library/GPUBundles 2>/dev/null || true
  fi
}
tree_needs_darwin_repair() {
  local dst=$1 entry
  [[ $ROOT == / && "$(uname)" == Darwin ]] || return 1
  if [[ $dst == /Library/GPUBundles/* ]]; then
    [[ -d /Library/GPUBundles ]] || return 0
    [[ $(stat_owner /Library/GPUBundles 2>/dev/null || true) == "root:$OWNER_GROUP" ]] || return 0
    [[ $(stat_mode /Library/GPUBundles 2>/dev/null || true) == 755 ]] || return 0
    has_restricted_flag /Library/GPUBundles || return 0
  fi
  while IFS= read -r -d '' entry; do
    [[ $(stat_owner "$entry" 2>/dev/null || true) == "root:$OWNER_GROUP" ]] || return 0
    has_restricted_flag "$entry" || return 0
  done < <(find "$dst" -print0 2>/dev/null)
  return 1
}
install_tree() {
  local src=$1 dst=$2 label=$3
  [[ -d $src ]] || { echo "missing directory: $src" >&2; return 1; }
  if [[ -d $dst ]] && diff -qr "$src" "$dst" >/dev/null 2>&1; then
    if tree_needs_darwin_repair "$dst"; then
      echo "would repair metadata $label"; CHANGES=$((CHANGES + 1)); ((APPLY)) || return 0
      chmod -R go-w "$dst"
      apply_darwin_tree_metadata "$dst"
      printf '%s\t%s\t%s\n' "$STAMP" "$label" "$(find "$dst" -type f -exec "${HASH_CMD[@]}" {} \; | "${HASH_CMD[@]}" | awk '{print $1}')" >> "$RECEIPT"
      return 0
    fi
    echo "unchanged $label"; return 0
  fi
  echo "would install $label"; CHANGES=$((CHANGES + 1)); ((APPLY)) || return 0
  backup_file "$dst"; mkdir -p "$(dirname "$dst")"
  # An already-restricted bundle on the live root cannot be rm -rf'd: clear SF_RESTRICTED first (Darwin only).
  if [[ $ROOT == / && "$(uname)" == Darwin && -e $dst ]]; then chflags -R norestricted "$dst" 2>/dev/null || true; fi
  rm -rf "$dst"; cp -R "$src" "$dst"; chmod -R go-w "$dst"
  if [[ $ROOT == / && "$(uname)" == Darwin ]]; then
    apply_darwin_tree_metadata "$dst"
  fi
  printf '%s\t%s\t%s\n' "$STAMP" "$label" "$(find "$dst" -type f -exec "${HASH_CMD[@]}" {} \; | "${HASH_CMD[@]}" | awk '{print $1}')" >> "$RECEIPT"
}
# Repo-checkout invocation: install the four base files from the tree beside the script.
# Standalone (/usr/local/bin/piano-sync-runtime on the device) has no repo tree -- skip the
# repo-relative copies and go straight to the runtime repairs (--fix-wifi-en0 and friends).
if [[ -f "$SCRIPT_DIR/tooling/native/piano-persist/piano-persist.sh" ]]; then
  install_file "$SCRIPT_DIR/tooling/native/piano-persist/piano-persist.sh" "$(target /usr/local/libexec/piano-persist)" 755 piano-persist
  install_file "$SCRIPT_DIR/tooling/native/piano-persist/org.piano.persist.plist" "$(target /Library/LaunchDaemons/org.piano.persist.plist)" 644 piano-persist-plist
  install_file "$SCRIPT_DIR/tooling/native/piano-policy-agent/piano-policy-agent.sh" "$(target /usr/local/libexec/piano-policy-agent)" 755 piano-policy-agent
  install_file "$SCRIPT_DIR/tooling/native/piano-policy-agent/com.unixnu.piano-policy-agent.plist" "$(target /Library/LaunchDaemons/com.unixnu.piano-policy-agent.plist)" 644 policy-agent-plist
fi
if [[ -n $THERMALD_BIN ]]; then
  install_file "$THERMALD_BIN" "$(target /usr/local/libexec/piano-thermald)" 755 piano-thermald
  thermald_plist="$SCRIPT_DIR/drivers/PianoThermal/thermald/org.piano.thermald.plist"
  if [[ -f $thermald_plist ]]; then
    install_file "$thermald_plist" "$(target /Library/LaunchDaemons/org.piano.thermald.plist)" 644 thermald-plist
  elif [[ -f "$(target /Library/LaunchDaemons/org.piano.thermald.plist)" ]]; then
    echo 'unchanged thermald-plist (already installed; standalone run without the repo tree)'
  fi
fi
if [[ -n $BT_RUNTIME_DIR ]]; then install_tree "$BT_RUNTIME_DIR" "$(target /private/var/piano/bluetooth-path1)" bluetooth-runtime; fi
if [[ -n $PIANO_STATUS ]]; then
  # The build script stages under the name the app plist documents; the app tree comes from the
  # build output directory and the plist from the repo. Aqua agent: the login session loads it,
  # never launchctl bootstrap.
  install_file "$SCRIPT_DIR/tooling/native/piano-status/build-piano-status.sh" "$(target /usr/local/libexec/piano-status-build.sh)" 755 piano-status-build
  install_tree "$PIANO_STATUS/PianoStatus.app" "$(target /Applications/PianoStatus.app)" piano-status-app
  install_file "$SCRIPT_DIR/tooling/native/piano-status/com.unixnu.piano-status.plist" "$(target /Library/LaunchAgents/com.unixnu.piano-status.plist)" 644 piano-status-plist
fi
if [[ -n $DYNAMIC_ISLAND ]]; then
  di_bin=$DYNAMIC_ISLAND/piano-di-mount
  [[ -f $di_bin ]] || di_bin=$DYNAMIC_ISLAND/helpers/piano-di-mount
  install_file "$di_bin" "$(target /usr/local/libexec/piano-di-mount)" 755 piano-di-mount
  install_file "$SCRIPT_DIR/tooling/native/piano-bluetooth/com.unixnu.piano-dynamic-island.plist" "$(target /Library/LaunchDaemons/com.unixnu.piano-dynamic-island.plist)" 644 piano-dynamic-island-plist
  # The staged MenuBarAgent must pass the same checks piano-di-mount makes at boot (root:wheel,
  # no group/other write, hash matching its manifest) or the section fails closed.
  di_dir=$(target /private/var/piano/dynamic-island)
  for di_file in "$di_dir/MacOS/MenuBarAgent" "$di_dir/MenuBarAgent.sha256"; do
    [[ -f $di_file ]] || { echo "missing staged dynamic-island file: $di_file (run install-dynamic-island.sh)" >&2; exit 1; }
    [[ $(stat_owner "$di_file") == "root:$OWNER_GROUP" ]] || { echo 'staged dynamic-island file is not root:wheel' >&2; exit 1; }
    if (( 8#$(stat_mode "$di_file") & 8#022 )); then
      echo "staged dynamic-island file is group/other writable: $di_file" >&2; exit 1
    fi
  done
  di_want=$(tr -d '[:space:]' < "$di_dir/MenuBarAgent.sha256")
  [[ $di_want =~ ^[0-9a-f]{64}$ ]] || { echo 'dynamic-island manifest is not 64 lowercase hex' >&2; exit 1; }
  di_got=$("${HASH_CMD[@]}" "$di_dir/MacOS/MenuBarAgent" | awk '{print $1}')
  [[ $di_got == "$di_want" ]] || { echo 'staged MenuBarAgent hash does not match its manifest' >&2; exit 1; }
fi
if [[ -n $BT_RUNTIME_DIR || -d "$(target /private/var/piano/bluetooth-path1)" ]]; then
  if [[ -f "$SCRIPT_DIR/tooling/native/piano-bluetooth/start-runtime.sh" ]]; then
    install_file "$SCRIPT_DIR/tooling/native/piano-bluetooth/start-runtime.sh" "$(target /usr/local/libexec/piano-bluetooth-start)" 755 piano-bluetooth-start
  fi
  if [[ -f "$SCRIPT_DIR/tooling/native/piano-bluetooth/com.unixnu.piano-bluetooth-path1.plist" ]]; then
    install_file "$SCRIPT_DIR/tooling/native/piano-bluetooth/com.unixnu.piano-bluetooth-path1.plist" "$(target /Library/LaunchDaemons/com.unixnu.piano-bluetooth-path1.plist)" 644 piano-bluetooth-plist
  fi
fi
if [[ -n $HAL_BUNDLE ]]; then install_tree "$HAL_BUNDLE" "$(target /Library/Audio/Plug-Ins/HAL/PianoMicNS.driver)" PianoMicNS-HAL; fi
if [[ -n $GPU_BUNDLE ]]; then
  install_tree "$GPU_BUNDLE" "$(target /Library/GPUBundles/NativeAdrenoMetalV2.bundle)" NativeAdrenoMetalV2
  echo 'Check codesign CDHash and synchronize the matching TrustCache after installation.'
fi
APPLE=$(target /Library/Apple)
if ((FIX_APPLE)) && [[ -L $APPLE ]]; then
  link=$(readlink "$APPLE")
  case $link in
    /System/Volumes/*|/System/Library/*)
      echo 'would migrate /Library/Apple symlink'; CHANGES=$((CHANGES + 1))
      if ((APPLY)); then
        backup_file "$APPLE"; source_path="$ROOT$link"; tmp="$APPLE.piano-tmp.$$"
        [[ -d $source_path ]] || { echo 'refusing SystemOS target that is not a readable directory' >&2; exit 1; }
        mkdir -p "$(dirname "$APPLE")" "$tmp"
        mode=$(stat_mode "$source_path")
        uid=$(stat_uid "$source_path")
        gid=$(stat_gid "$source_path")
        cp -a "$source_path/." "$tmp/"
        chmod "$mode" "$tmp"
        rm "$APPLE"; mv "$tmp" "$APPLE"; [[ $ROOT != / ]] || chown "$uid:$gid" "$APPLE"
        printf '%s\t%s\t%s\n' "$STAMP" fix-apple-dir migrated >> "$RECEIPT"
      fi ;;
    *) echo 'refusing unknown /Library/Apple symlink target' >&2; exit 1 ;;
  esac
elif ((FIX_APPLE)); then echo '/Library/Apple is already a directory or absent'; fi
if ((CLEAN_GPU_FLOOR)); then
  LEGACY=$(target /Library/LaunchDaemons/org.droidvm.run.0.plist)
  LEGACY_XML=
  if [[ -f $LEGACY ]]; then
    if command -v plutil >/dev/null 2>&1; then
      LEGACY_XML=$(plutil -convert xml1 -o - "$LEGACY" 2>/dev/null || true)
    else
      # No plutil off Darwin: read the file as-is (an XML plist greps directly; a binary one
      # simply will not match, reporting the override absent, as before).
      LEGACY_XML=$(cat "$LEGACY" 2>/dev/null || true)
    fi
  fi
  if [[ -n $LEGACY_XML ]] && printf '%s' "$LEGACY_XML" | grep -q 'machdep.piano_gpu_input_floor=607'; then
    echo 'would remove exact legacy gpu_input_floor=607 override'; CHANGES=$((CHANGES + 1))
    if ((APPLY)); then
      backup_file "$LEGACY"; tmp="$LEGACY.piano-tmp.$$"; printf '%s\n' "$LEGACY_XML" > "$tmp"
      # Strip the whole sysctl clause (an optional leading "; " and the optional /usr/sbin/ prefix included), so a
      # "; "-chained ProgramArguments string keeps its other commands and none is left dangling.
      perl -0pi -e 's/(?:;\s*)?(?:\/usr\/sbin\/)?sysctl(?:\s+-w)?\s+machdep\.piano_gpu_input_floor=607\b//g' "$tmp"
      if grep -q 'machdep.piano_gpu_input_floor=607' "$tmp"; then echo 'gpu_input_floor=607 survived the strip' >&2; rm -f "$tmp"; exit 1; fi
      if command -v plutil >/dev/null 2>&1; then plutil -lint "$tmp" >/dev/null; fi
      chmod 644 "$tmp"
      if [[ $ROOT == / ]]; then chown "root:$OWNER_GROUP" "$tmp"; fi
      mv "$tmp" "$LEGACY"
      printf '%s\t%s\t%s\n' "$STAMP" clean-legacy-gpu-floor removed >> "$RECEIPT"
    fi
  else echo 'legacy GPU floor override absent'; fi
fi
if ((FIX_WIFI_EN0)); then
  # configd's per-interface table after a piano-wifi-en0=1 hand-over (the REAL macOS schema: a top-level
  # dict whose "Interfaces" list sits next to "Model"/"__VERSION__"/"_creator"): drop every stale en0/unit-0
  # claimant (the PianoNullEthernet "Ethernet" placeholder and stale Wi-Fi duplicates), pick the active Wi-Fi
  # entry -- whatever numbering the last boot left it on (en1, or en2 when PianoUsbNet holds en1) -- and remap
  # it to en0 (BSD Name, IOInterfaceUnit 0, IOInterfaceNamePrefix en, IOBuiltin, every old-BSD string value),
  # keeping unrelated interfaces (PianoUsbNet, bridge0). preferences.plist's NetworkServices DeviceName follows
  # when it pointed at the old BSD name. plistlib preserves the input format (bplist00 -> binary, else XML);
  # written files are re-parsed and, on Darwin, plutil -lint'ed; backups land in the timestamped directory
  # before any write. Idempotent: a correct table reports no change.
  NI=$(target /Library/Preferences/SystemConfiguration/NetworkInterfaces.plist)
  if [[ -f $NI ]]; then
    NI_OUT=$(python3 - "$NI" "$APPLY" "$BACKUP" "$ROOT" <<'PY'
import grp, os, plistlib, shutil, subprocess, sys, tempfile
path, apply, backup_dir, root = sys.argv[1:5]
apply = apply == '1'
live = root == '/'
prefs_path = os.path.join(os.path.dirname(path), 'preferences.plist')


def load_table(target):
    """(raw bytes, plist format, parsed value): the output format follows the input (bplist00 or XML)."""
    with open(target, 'rb') as fh:
        raw = fh.read()
    fmt = plistlib.FMT_BINARY if raw.startswith(b'bplist00') else plistlib.FMT_XML
    return raw, fmt, plistlib.loads(raw)


try:
    _raw, ni_fmt, table = load_table(path)
except Exception as error:
    print(f'NetworkInterfaces.plist unreadable: {error}', file=sys.stderr)
    sys.exit(1)
interfaces = table.get('Interfaces') if isinstance(table, dict) else None
if not isinstance(interfaces, list):
    print('NetworkInterfaces.plist: no Interfaces array', file=sys.stderr)
    sys.exit(1)


def is_wifi(entry):
    """A Wi-Fi interface entry: en-prefixed and some string -- top level or nested (SCNetworkInterfaceInfo,
    IOPathMatch, IOClass) -- naming 80211 or the PianoWifiEthernet kext. Never the PianoNullEthernet
    "Ethernet" placeholder (02:50:49:41:4e:01) nor PianoUsbNet."""
    if not isinstance(entry, dict) or entry.get('IOInterfaceNamePrefix', 'en') != 'en':
        return False

    def hits(value):
        if isinstance(value, str):
            low = value.lower()
            return '80211' in low or 'pianowifi' in low
        if isinstance(value, dict):
            return any(hits(v) for v in value.values())
        if isinstance(value, (list, tuple)):
            return any(hits(v) for v in value)
        return False

    return any(hits(v) for v in entry.values())


def claims_en0(entry):
    """Any entry holding the built-in en0 slot: its BSD name, or the en prefix at unit 0."""
    return (isinstance(entry, dict) and
            (entry.get('BSD Name') == 'en0' or
             (entry.get('IOInterfaceNamePrefix') == 'en' and entry.get('IOInterfaceUnit') == 0)))


def needs_renumber(entry):
    return is_wifi(entry) and (entry.get('BSD Name') != 'en0' or entry.get('IOInterfaceUnit') != 0)


def remap(entry, old_bsd):
    entry['BSD Name'] = 'en0'
    entry['IOInterfaceUnit'] = 0
    entry['IOInterfaceNamePrefix'] = 'en'
    entry['IOBuiltin'] = True
    if not old_bsd or old_bsd == 'en0':
        return
    for key, value in list(entry.items()):
        if isinstance(value, str):
            if value == old_bsd:
                entry[key] = 'en0'
            elif value.endswith('/' + old_bsd):
                entry[key] = value[:-len(old_bsd)] + 'en0'


def label(entry):
    return str(entry.get('BSD Name', '?'))


changes = []
target = None
for entry in interfaces:                        # the active/last entry that still needs renumbering
    if needs_renumber(entry):
        target = entry
old_bsd = ''
if target is not None:
    old_bsd = target.get('BSD Name') if isinstance(target.get('BSD Name'), str) else ''
    new_list = []
    for entry in interfaces:
        if entry is target:
            remap(entry, old_bsd)
            new_list.append(entry)
        elif is_wifi(entry):
            changes.append(f'dropped the duplicate Wi-Fi entry on {label(entry)}')
        elif claims_en0(entry):
            changes.append(f'dropped the stale en0 claimant {entry.get("SCNetworkInterfaceType", "?")} on {label(entry)}')
        else:
            new_list.append(entry)
    changes.insert(0, f'remapped the active Wi-Fi {old_bsd or "?"} to en0')
    table['Interfaces'] = new_list
else:
    # Wi-Fi already sits on en0/unit 0: only a leftover stale non-Wi-Fi en0 duplicate can remain.
    new_list = []
    for entry in interfaces:
        if is_wifi(entry) or not claims_en0(entry):
            new_list.append(entry)
        else:
            changes.append(f'dropped the stale non-Wi-Fi en0 duplicate {entry.get("SCNetworkInterfaceType", "?")} on {label(entry)}')
    table['Interfaces'] = new_list

# preferences.plist (ID-NB2): a NetworkService whose Interface/DeviceName pointed at the old BSD name
# follows the remap, so configd does not keep a service bound to a name that no longer exists.
prefs_value = None
prefs_fmt = None
if target is not None and old_bsd and old_bsd != 'en0' and os.path.exists(prefs_path):
    try:
        _praw, prefs_fmt, prefs_value = load_table(prefs_path)
    except Exception:
        prefs_value = None
    if isinstance(prefs_value, dict):
        services = prefs_value.get('NetworkServices')
        if isinstance(services, dict):
            renamed = 0
            for service in services.values():
                iface = service.get('Interface') if isinstance(service, dict) else None
                if isinstance(iface, dict) and iface.get('DeviceName') == old_bsd:
                    iface['DeviceName'] = 'en0'
                    renamed += 1
            if renamed:
                changes.append(f'preferences.plist: {renamed} NetworkService(s) DeviceName {old_bsd} -> en0')

if not changes:
    print('Wi-Fi en0 identity already correct')
    sys.exit(0)
if not apply:
    print('would fix: ' + '; '.join(changes))
    sys.exit(0)
os.makedirs(backup_dir, exist_ok=True)
writes = [(path, table, ni_fmt)]
if prefs_value is not None and any('preferences.plist' in c for c in changes):
    writes.append((prefs_path, prefs_value, prefs_fmt))
for src, _value, _fmt in writes:
    shutil.copy2(src, os.path.join(backup_dir, os.path.basename(src)))
for dest, value, fmt in writes:
    fd, tmp = tempfile.mkstemp(suffix='.plist', dir=os.path.dirname(dest))
    os.close(fd)
    with open(tmp, 'wb') as fh:
        plistlib.dump(value, fh, fmt=fmt)
    with open(tmp, 'rb') as fh:
        plistlib.load(fh)                       # integrity: re-parse what we just wrote
    plutil = shutil.which('plutil')
    if plutil:
        subprocess.run([plutil, '-lint', tmp], check=True, stdout=subprocess.DEVNULL)
    os.chmod(tmp, 0o644)
    if live:
        try:
            os.chown(tmp, 0, grp.getgrnam('wheel').gr_gid)
        except (KeyError, PermissionError, OSError):
            pass
    os.replace(tmp, dest)
print('fixed: ' + '; '.join(changes))
PY
)
    case $NI_OUT in
      *'would fix:'*|*'fixed:'*)
        CHANGES=$((CHANGES + 1))
        if ((APPLY)); then printf '%s\t%s\t%s\n' "$STAMP" fix-wifi-en0 remapped-wifi-to-en0 >> "$RECEIPT"; fi ;;
    esac
    echo "$NI_OUT"
  else echo 'NetworkInterfaces.plist absent'; fi
fi
echo "mode=$([[ $APPLY == 1 ]] && echo apply || echo dry-run) changes=$CHANGES backup=$BACKUP"
