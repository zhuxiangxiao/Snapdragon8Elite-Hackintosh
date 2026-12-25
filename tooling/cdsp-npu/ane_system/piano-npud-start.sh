#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Fail-safe launcher for piano-npud (Hexagon V79 CDSP/NPU reverse FastRPC daemon).
# Exits 0 without launching when disabled, unconfigured, missing DSP runtime files,
# or if PianoCdsp GLINK does not come up within 20 s (prevents launchd crash loops).
set -eu

DISABLED_FILE="${PIANO_ANE_DISABLED_FILE:-/private/var/db/piano-ane-disabled}"
DSP_DIR="${PIANO_DSP_DIR:-/usr/local/lib/dsp}"
NPUD_BIN="${PIANO_NPUD_BIN:-/usr/local/libexec/piano-npud}"
READY_TIMEOUT="${PIANO_CDSP_READY_TIMEOUT:-20}"

if [ -e "$DISABLED_FILE" ]; then
    echo "piano-npud-start: disabled via $DISABLED_FILE"
    exit 0
fi

if [ "${PIANO_BOOTARGS_OVERRIDE+set}" = set ]; then
    ARGS="$PIANO_BOOTARGS_OVERRIDE"
else
    ARGS="$(sysctl -n kern.piano_bootargs 2>/dev/null || sysctl -n kern.bootargs 2>/dev/null || true)"
fi

cdsp_mode=""
for tok in $ARGS; do
    case "$tok" in
        piano-cdsp=*) cdsp_mode="${tok#piano-cdsp=}" ;;
    esac
done
if [ "$cdsp_mode" != "2" ]; then
    echo "piano-npud-start: piano-cdsp=${cdsp_mode:-unset} (need 2); skipping"
    exit 0
fi

if [ ! -f "$DSP_DIR/fastrpc_shell_unsigned_3" ] || [ ! -f "$DSP_DIR/libpiano_npu_skel.so" ]; then
    echo "piano-npud-start: missing DSP runtime in $DSP_DIR; skipping"
    exit 0
fi

if [ "${PIANO_CDSP_READY_SKIP:-0}" != "1" ]; then
    waited=0
    ready=0
    while [ "$waited" -lt "$READY_TIMEOUT" ]; do
        if ioreg -r -c PianoCdsp -l 2>/dev/null | grep -q '"PianoCdspGlinkUp" = 1'; then
            ready=1
            break
        fi
        sleep 1
        waited=$((waited + 1))
    done
    if [ "$ready" != "1" ]; then
        echo "piano-npud-start: PianoCdsp GLINK not ready after ${READY_TIMEOUT}s; skipping"
        exit 0
    fi
fi

if [ ! -x "$NPUD_BIN" ]; then
    echo "piano-npud-start: missing executable $NPUD_BIN; skipping"
    exit 0
fi

exec "$NPUD_BIN"
