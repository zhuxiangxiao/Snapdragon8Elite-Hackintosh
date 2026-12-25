#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Stage-safe boot hook that overlays /private/var/piano/camera-sysextd/Helpers over
# SystemExtensions.framework/Versions/A/Helpers and restarts com.apple.sysextd.
set -eu

ROOT=/private/var/piano/camera-sysextd
HELPER_SRC="$ROOT/Helpers"
HELPER_DST=/System/Library/Frameworks/SystemExtensions.framework/Versions/A/Helpers

if [ ! -f "$ROOT/sysextd.sha256" ] || [ ! -x "$HELPER_SRC/sysextd" ]; then
    echo "piano-camera-sysextd: no staged overlay at $ROOT; keeping sealed sysextd"
    exit 0
fi

is_mounted() {
    mount_out=$(/sbin/mount 2>/dev/null || true)
    case "$mount_out" in
        *"$HELPER_SRC on $HELPER_DST ("*) return 0 ;;
    esac
    [ -f "$HELPER_DST/sysextd" ] && /usr/bin/cmp -s "$HELPER_SRC/sysextd" "$HELPER_DST/sysextd"
}

if is_mounted; then
    echo "piano-camera-sysextd: overlay already mounted at $HELPER_DST"
else
    if /bin/launchctl print system/com.apple.sysextd >/dev/null 2>&1; then
        i=0
        while [ "$i" -lt 5 ]; do
            /bin/launchctl bootout system/com.apple.sysextd >/dev/null 2>&1 || true
            if ! /bin/launchctl print system/com.apple.sysextd >/dev/null 2>&1; then
                break
            fi
            i=$((i + 1))
            /bin/sleep 1
        done
    fi

    if ! /usr/local/libexec/piano-camera-sysextd-mount; then
        echo "piano-camera-sysextd: mount failed; recovering com.apple.sysextd"
        /bin/launchctl bootstrap system /System/Library/LaunchDaemons/com.apple.sysextd.plist >/dev/null 2>&1 || true
        /bin/launchctl kickstart -k system/com.apple.sysextd >/dev/null 2>&1 || true
        exit 1
    fi
fi

SEED_SRC="$ROOT/sysext-seed"
SEED_DST=/Library/SystemExtensions
CAM_EXT_ID=com.unixnu.PianoCamera.Extension
CAM_APP=/Applications/PianoCamera.app/Contents/MacOS/PianoCamera
activate_mode=""

plutil_raw() {
    /usr/bin/plutil -extract "$1" raw -o - "$2" 2>/dev/null || echo ""
}

valid_uuid_dir() {
    case "$1" in
        ''|*[!0-9A-Fa-f-]*) return 1 ;;
        *) [ -d "$SEED_DST/$1" ] ;;
    esac
}

install_sysext_seed() {
    [ -f "$SEED_SRC/db.plist" ] || return 0
    seed_uid=$(plutil_raw extensions.0.uniqueID "$SEED_SRC/db.plist")
    seed_cdhash=$(plutil_raw extensions.0.stagedCdhash "$SEED_SRC/db.plist")
    [ -n "$seed_uid" ] && [ -n "$seed_cdhash" ] || return 0

    old_uid_to_clean=""
    if [ -f "$SEED_DST/db.plist" ]; then
        ext_count=$(plutil_raw extensions "$SEED_DST/db.plist")
        case "$ext_count" in
            0) ;;
            ''|*[!0-9]*)
                echo "piano-camera-sysextd: warning: unfamiliar $SEED_DST/db.plist; never overwrite db.plist wholesale"
                return 0
                ;;
            1)
                dst_id=$(plutil_raw extensions.0.identifier "$SEED_DST/db.plist")
                dst_uid=$(plutil_raw extensions.0.uniqueID "$SEED_DST/db.plist")
                dst_cdhash=$(plutil_raw extensions.0.stagedCdhash "$SEED_DST/db.plist")
                dst_state=$(plutil_raw extensions.0.state "$SEED_DST/db.plist")
                if [ "$dst_id" = "$CAM_EXT_ID" ]; then
                    if [ "$dst_cdhash" = "$seed_cdhash" ] && [ "$dst_state" = "activated_enabled" ] \
                       && [ "$dst_uid" = "$seed_uid" ] && valid_uuid_dir "$seed_uid"; then
                        return 0
                    fi
                    if [ "$dst_uid" != "$seed_uid" ] && valid_uuid_dir "$dst_uid"; then
                        old_uid_to_clean="$dst_uid"
                    fi
                else
                    # Preserve existing third-party extensions; never overwrite db.plist wholesale.
                    activate_mode="request"
                    return 0
                fi
                ;;
            *)
                # Preserve existing third-party extensions; never overwrite db.plist wholesale.
                idx=0
                found_cam=0
                while [ "$idx" -lt "$ext_count" ]; do
                    entry_id=$(plutil_raw "extensions.$idx.identifier" "$SEED_DST/db.plist")
                    if [ "$entry_id" = "$CAM_EXT_ID" ]; then
                        found_cam=1
                        entry_uid=$(plutil_raw "extensions.$idx.uniqueID" "$SEED_DST/db.plist")
                        entry_cdhash=$(plutil_raw "extensions.$idx.stagedCdhash" "$SEED_DST/db.plist")
                        entry_state=$(plutil_raw "extensions.$idx.state" "$SEED_DST/db.plist")
                        if [ "$entry_cdhash" = "$seed_cdhash" ] && [ "$entry_state" = "activated_enabled" ] \
                           && [ -n "$entry_uid" ] && valid_uuid_dir "$entry_uid"; then
                            return 0
                        fi
                        break
                    fi
                    idx=$((idx + 1))
                done
                if [ "$found_cam" = 1 ]; then
                    activate_mode="replace"
                else
                    activate_mode="request"
                fi
                return 0
                ;;
        esac
    fi

    /bin/launchctl bootout system/com.apple.sysextd >/dev/null 2>&1 || true
    if [ -n "$old_uid_to_clean" ]; then
        /bin/rm -rf "${SEED_DST:?}/$old_uid_to_clean"
    fi
    /bin/mkdir -p "$SEED_DST" "$SEED_DST/.staging"
    /bin/cp -R "$SEED_SRC/"* "$SEED_DST/"
    /usr/sbin/chown -R root:wheel "$SEED_DST"
    /usr/bin/find "$SEED_DST" -type d -exec /bin/chmod 755 {} +
    /usr/bin/find "$SEED_DST" -type f -exec /bin/chmod 644 {} +
    /usr/bin/find "$SEED_DST" -path '*/Contents/MacOS/*' -type f -exec /bin/chmod 755 {} +
    echo "piano-camera-sysextd: installed pre-baked camera SystemExtension db.plist"
}

install_sysext_seed || echo "piano-camera-sysextd: warning: sysext-seed install skipped"

booted=0
i=0
while [ "$i" -lt 5 ]; do
    if /bin/launchctl print system/com.apple.sysextd >/dev/null 2>&1; then
        booted=1
        break
    fi
    if /bin/launchctl bootstrap system /System/Library/LaunchDaemons/com.apple.sysextd.plist >/dev/null 2>&1; then
        booted=1
        break
    fi
    i=$((i + 1))
    /bin/sleep 1
done
if [ "$booted" != 1 ] && ! /bin/launchctl print system/com.apple.sysextd >/dev/null 2>&1; then
    echo "piano-camera-sysextd: com.apple.sysextd bootstrap failed"
    exit 1
fi

started=0
i=0
while [ "$i" -lt 3 ]; do
    if /bin/launchctl kickstart -k system/com.apple.sysextd >/dev/null 2>&1; then
        started=1
        break
    fi
    i=$((i + 1))
    /bin/sleep 1
done
if [ "$started" != 1 ]; then
    echo "piano-camera-sysextd: com.apple.sysextd kickstart failed"
    exit 1
fi

/bin/sleep 2
/bin/launchctl kickstart -k system/com.apple.cmio.registerassistantservice >/dev/null 2>&1 || true

if [ "$activate_mode" = "replace" ] && [ -x "$CAM_APP" ]; then
    "$CAM_APP" activate 15 >/dev/null 2>&1 &
elif [ "$activate_mode" = "request" ] && [ -x "$CAM_APP" ]; then
    echo "piano-camera-sysextd: existing extensions present; submitting non-blocking camera activation"
    "$CAM_APP" activate 10 >/dev/null 2>&1 &
fi

console_uid=$(/usr/bin/stat -f %u /dev/console 2>/dev/null || echo 0)
case "$console_uid" in
    ''|*[!0-9]*|0) ;;
    *)
        if /bin/launchctl print "gui/$console_uid/com.unixnu.piano-camera-default" >/dev/null 2>&1; then
            /bin/launchctl kickstart -k "gui/$console_uid/com.unixnu.piano-camera-default" >/dev/null 2>&1 || true
        fi
        ;;
esac

echo "piano-camera-sysextd: com.apple.sysextd restarted on verified bindfs view"
