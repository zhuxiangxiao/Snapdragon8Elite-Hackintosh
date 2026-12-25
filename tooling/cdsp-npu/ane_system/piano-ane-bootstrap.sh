#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Fail-safe bootstrap that promotes com.piano.aned and enables debug.piano_ane_chipid=1
# only after piano-npud is online with HMX ready; rolls back to Apple aned on failure.
set -eu

DISABLED_FILE="${PIANO_ANE_DISABLED_FILE:-/private/var/db/piano-ane-disabled}"
DSP_DIR="${PIANO_DSP_DIR:-/usr/local/lib/dsp}"
ANED_BIN="${PIANO_ANED_BIN:-/usr/local/libexec/piano-aned}"
ANED_PLIST="${PIANO_ANED_PLIST:-/Library/LaunchDaemons/com.piano.aned.plist}"
NPUD_SOCK="${PIANO_NPUD_SOCK:-/var/run/piano-npud.sock}"
ANE_STAT_BIN="${PIANO_ANE_STAT_BIN:-/usr/local/bin/piano-ane-stat}"
DISABLED_DB="${PIANO_LAUNCHD_DISABLED_DB:-/private/var/db/com.apple.xpc.launchd/disabled.plist}"
DISABLED_BAK="${PIANO_LAUNCHD_DISABLED_BAK:-/private/var/db/piano-ane-backup-disabled.plist}"
WAIT_TIMEOUT="${PIANO_ANE_WAIT_TIMEOUT:-40}"
LAUNCHCTL_BIN="${PIANO_LAUNCHCTL_BIN:-launchctl}"
SYSCTL_BIN="${PIANO_SYSCTL_BIN:-sysctl}"
CDSP_CTL_BIN="${PIANO_CDSP_CTL_BIN:-/usr/local/bin/piano-cdsp-ctl}"
PKILL_BIN="${PIANO_PKILL_BIN:-pkill}"

rollback_apple_ane() {
    "$SYSCTL_BIN" -w debug.piano_ane_chipid=0 >/dev/null 2>&1 || true
    "$LAUNCHCTL_BIN" bootout system/com.piano.aned >/dev/null 2>&1 || true
    "$LAUNCHCTL_BIN" disable system/com.piano.aned >/dev/null 2>&1 || true
    "$LAUNCHCTL_BIN" enable system/com.apple.aned >/dev/null 2>&1 || true
    "$LAUNCHCTL_BIN" enable system/com.apple.aneuserd >/dev/null 2>&1 || true
    "$LAUNCHCTL_BIN" bootstrap system /System/Library/LaunchDaemons/com.apple.aned.plist >/dev/null 2>&1 || true
    "$LAUNCHCTL_BIN" bootstrap system /System/Library/LaunchDaemons/com.apple.aneuserd.plist >/dev/null 2>&1 || true
}

if [ -e "$DISABLED_FILE" ]; then
    echo "piano-ane-bootstrap: disabled via $DISABLED_FILE"
    rollback_apple_ane
    exit 0
fi

if [ "${PIANO_BOOTARGS_OVERRIDE+set}" = set ]; then
    ARGS="$PIANO_BOOTARGS_OVERRIDE"
else
    ARGS="$("$SYSCTL_BIN" -n kern.piano_bootargs 2>/dev/null || "$SYSCTL_BIN" -n kern.bootargs 2>/dev/null || true)"
fi

cdsp_mode=""
for tok in $ARGS; do
    case "$tok" in
        piano-cdsp=*) cdsp_mode="${tok#piano-cdsp=}" ;;
    esac
done
if [ "$cdsp_mode" != "2" ]; then
    echo "piano-ane-bootstrap: piano-cdsp=${cdsp_mode:-unset} (need 2); keeping stock ANE"
    rollback_apple_ane
    exit 0
fi

if [ ! -f "$DSP_DIR/fastrpc_shell_unsigned_3" ] || [ ! -f "$DSP_DIR/libpiano_npu_skel.so" ] || [ ! -x "$ANED_BIN" ]; then
    echo "piano-ane-bootstrap: missing DSP runtime or $ANED_BIN; keeping stock ANE"
    rollback_apple_ane
    exit 0
fi

waited=0
ready=0
while [ "$waited" -lt "$WAIT_TIMEOUT" ]; do
    if [ -S "$NPUD_SOCK" ] && [ -x "$ANE_STAT_BIN" ]; then
        if "$ANE_STAT_BIN" 2>/dev/null | grep -Eq 'npud.*online.*hmx=1'; then
            ready=1
            break
        fi
    fi
    sleep 1
    waited=$((waited + 1))
done
if [ "$ready" != "1" ]; then
    echo "piano-ane-bootstrap: piano-npud HMX not ready after ${WAIT_TIMEOUT}s; keeping stock ANE"
    rollback_apple_ane
    exit 0
fi

if [ ! -f "$DISABLED_BAK" ] && [ -f "$DISABLED_DB" ]; then
    cp -p "$DISABLED_DB" "$DISABLED_BAK" || true
fi

if [ -x "$CDSP_CTL_BIN" ]; then
    "$CDSP_CTL_BIN" boot >/dev/null 2>&1 || true
fi

"$LAUNCHCTL_BIN" bootout system/com.apple.aned >/dev/null 2>&1 || true
"$LAUNCHCTL_BIN" bootout system/com.apple.aneuserd >/dev/null 2>&1 || true
"$LAUNCHCTL_BIN" disable system/com.apple.aned >/dev/null 2>&1 || true
"$LAUNCHCTL_BIN" disable system/com.apple.aneuserd >/dev/null 2>&1 || true

"$LAUNCHCTL_BIN" enable system/com.piano.aned >/dev/null 2>&1 || true
"$LAUNCHCTL_BIN" bootstrap system "$ANED_PLIST" >/dev/null 2>&1 || true
"$LAUNCHCTL_BIN" kickstart -k system/com.piano.aned >/dev/null 2>&1 || true

running=0
i=0
while [ "$i" -lt 5 ]; do
    if "$LAUNCHCTL_BIN" print system/com.piano.aned 2>/dev/null | grep -q 'state = running'; then
        running=1
        break
    fi
    sleep 1
    i=$((i + 1))
done

if [ "$running" != "1" ]; then
    echo "piano-ane-bootstrap: com.piano.aned failed to reach running state; rolling back to Apple ANE"
    rollback_apple_ane
    exit 0
fi

"$SYSCTL_BIN" -w debug.piano_ane_chipid=1 >/dev/null 2>&1 || true
"$PKILL_BIN" -x mediaanalysisd >/dev/null 2>&1 || true
echo "piano-ane-bootstrap: com.piano.aned running and debug.piano_ane_chipid=1 enabled"
