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
