#!/usr/bin/env bash
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

CC="${CC:-clang}"
CTL="${CTL_BIN:-$TMP/piano-usbc-ctl-host}"
CTL_SRC="$DIR/piano-usbc-ctl.c"
if [ ! -f "$CTL_SRC" ]; then
    CTL_SRC="$(cd "$DIR/.." && pwd)/piano-usbc-ctl.c"
fi
LOG="$TMP/sysctl.log"

if [ -z "${CTL_BIN:-}" ]; then
    "$CC" -std=c11 -O2 -Wall -Wextra -Werror -DPIANO_USBC_CTL_TEST \
        "$CTL_SRC" -o "$CTL"
fi

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

assert_eq() {
    local got="$1" want="$2" msg="$3"
    if [ "$got" != "$want" ]; then
        fail "$msg: got '$got', want '$want'"
    fi
}

assert_empty() {
    local file="$1" msg="$2"
    if [ -s "$file" ]; then
        cat "$file" >&2
        fail "$msg: expected empty log"
    fi
}

checks=0
tick() { checks=$((checks + 1)); }

# 1. Fake sysctl executable path (state + write verification)
cat >"$TMP/fake-sysctl" <<EOF
#!/usr/bin/env bash
set -euo pipefail
if [ "\${1:-}" = "-n" ] && [ "\${2:-}" = "machdep.piano_usbc.state" ]; then
    echo "plan v4 seq 9 epoch 3 | drswap armed/0"
    exit 0
fi
printf '%s\n' "\$*" >>"$TMP/fake-sysctl.log"
EOF
chmod +x "$TMP/fake-sysctl"

st="$(PIANO_USBC_SYSCTL="$TMP/fake-sysctl" "$CTL" state)"
assert_eq "$st" "plan v4 seq 9 epoch 3 | drswap armed/0" "state via sysctl shim"
tick

PIANO_USBC_SYSCTL="$TMP/fake-sysctl" "$CTL" set nopan 1 >/dev/null
grep -qxF -- "-w machdep.piano_usbc.nopan=1" "$TMP/fake-sysctl.log" || fail "sysctl set nopan"
grep -qxF -- "-w machdep.piano_usbc.renew=1" "$TMP/fake-sysctl.log" || fail "sysctl renew after set"
tick

# 2. arms list check
arms_out="$("$CTL" arms)"
for a in off a1-otg a1-otg-rep a2-dp-probe a2-dp-train a2-dp-only a2-host-only a2-dock a5-drswap a6-pin-d; do
    printf '%s\n' "$arms_out" | grep -qE "^$a[[:space:]]" || fail "missing arm '$a'"
    tick
done

# 3. Validation failures must produce ZERO sysctl writes
export PIANO_USBC_CTL_STATE="plan v4 seq 1"
export PIANO_USBC_CTL_LOG="$LOG"

: >"$LOG"
if "$CTL" arm bogus 30 >/dev/null 2>&1; then fail "unknown arm must fail"; fi
assert_empty "$LOG" "unknown arm"
tick

: >"$LOG"
if "$CTL" arm a2-dock 0 >/dev/null 2>&1; then fail "active arm with lease_s=0 must fail"; fi
if "$CTL" arm a2-dock --lease 0 >/dev/null 2>&1; then fail "active arm with --lease 0 must fail"; fi
if "$CTL" arm a2-dock --lease >/dev/null 2>&1; then fail "missing --lease arg must fail"; fi
assert_empty "$LOG" "lease_s=0 refusal"
tick

: >"$LOG"
if "$CTL" set host 9 >/dev/null 2>&1; then fail "invalid host value must fail"; fi
if "$CTL" set lanes 3 >/dev/null 2>&1; then fail "invalid lanes value must fail"; fi
if "$CTL" set bogus 1 >/dev/null 2>&1; then fail "unknown switch must fail"; fi
assert_empty "$LOG" "invalid set writes"
tick

# 4. arm a6-pin-d 45 ordering: lease_s FIRST, switches middle, renew=1 LAST
: >"$LOG"
"$CTL" arm a6-pin-d 45 >/dev/null
first_line="$(head -n 1 "$LOG")"
last_line="$(tail -n 1 "$LOG")"
assert_eq "$first_line" "-w machdep.piano_usbc.lease_s=45" "lease_s must be first write"
assert_eq "$last_line" "-w machdep.piano_usbc.renew=1" "renew=1 must be last write"
grep -qxF -- "-w machdep.piano_usbc.lanes=2" "$LOG" || fail "a6-pin-d missing lanes=2"
grep -qxF -- "-w machdep.piano_usbc.dp=3" "$LOG" || fail "a6-pin-d missing dp=3"
grep -qxF -- "-w machdep.piano_usbc.host=2" "$LOG" || fail "a6-pin-d missing host=2"
grep -qxF -- "-w machdep.piano_usbc.drswap=0" "$LOG" || fail "a6-pin-d must keep drswap=0"
tick

# 4b. --lease N and --lease=N variants
: >"$LOG"
"$CTL" arm a6-pin-d --lease 45 >/dev/null
assert_eq "$(head -n 1 "$LOG")" "-w machdep.piano_usbc.lease_s=45" "--lease N must set lease_s first"
assert_eq "$(tail -n 1 "$LOG")" "-w machdep.piano_usbc.renew=1" "--lease N must end with renew=1"
tick

: >"$LOG"
"$CTL" arm --lease=60 a6-pin-d >/dev/null
assert_eq "$(head -n 1 "$LOG")" "-w machdep.piano_usbc.lease_s=60" "--lease=N before name must set lease_s first"
assert_eq "$(tail -n 1 "$LOG")" "-w machdep.piano_usbc.renew=1" "--lease=N before name must end with renew=1"
tick

# 5. arm a5-drswap 30 ordering and switches
: >"$LOG"
"$CTL" arm a5-drswap 30 >/dev/null
assert_eq "$(head -n 1 "$LOG")" "-w machdep.piano_usbc.lease_s=30" "a5-drswap lease_s first"
assert_eq "$(tail -n 1 "$LOG")" "-w machdep.piano_usbc.renew=1" "a5-drswap renew last"
grep -qxF -- "-w machdep.piano_usbc.drswap=1" "$LOG" || fail "a5-drswap missing drswap=1"
grep -qxF -- "-w machdep.piano_usbc.source=0" "$LOG" || fail "a5-drswap must set source=0"
grep -qxF -- "-w machdep.piano_usbc.strict=1" "$LOG" || fail "a5-drswap must set strict=1"
tick

# 6. arm off 0 allowed + set -1 (unset) + renew + reset + off
: >"$LOG"
"$CTL" arm off 0 >/dev/null
assert_eq "$(head -n 1 "$LOG")" "-w machdep.piano_usbc.lease_s=0" "arm off lease_s=0"
grep -qxF -- "-w machdep.piano_usbc.host=0" "$LOG" || fail "arm off missing host=0"
grep -qxF -- "-w machdep.piano_usbc.drswap=0" "$LOG" || fail "arm off missing drswap=0"
tick

: >"$LOG"
"$CTL" set lanes -1 >/dev/null
assert_eq "$(head -n 1 "$LOG")" "-w machdep.piano_usbc.lanes=-1" "set -1 unset"
assert_eq "$(tail -n 1 "$LOG")" "-w machdep.piano_usbc.renew=1" "set -1 renew"
tick

: >"$LOG"
"$CTL" reset >/dev/null
assert_eq "$(cat "$LOG")" "-w machdep.piano_usbc.reset=1" "reset command"
tick

# 7. keep signal safety: SIGTERM, SIGINT, SIGHUP MUST immediately write off
check_off_writes() {
    local logfile="$1" label="$2"
    for sw in host dp source sinkhost drswap; do
        grep -qxF -- "-w machdep.piano_usbc.${sw}=0" "$logfile" || fail "$label: missing ${sw}=0"
    done
}

for sig in TERM INT HUP QUIT; do
    : >"$LOG"
    "$CTL" keep 30 >/dev/null 2>"$TMP/keep.err" &
    kpid=$!
    for _ in $(seq 1 100); do
        if grep -qxF -- "-w machdep.piano_usbc.renew=1" "$LOG" 2>/dev/null; then
            break
        fi
        sleep 0.02
    done
    grep -qxF -- "-w machdep.piano_usbc.renew=1" "$LOG" || fail "keep ($sig) did not emit initial renew"
    kill -s "$sig" "$kpid"
    wait "$kpid" || fail "keep ($sig) exited non-zero"
    check_off_writes "$LOG" "keep($sig)"
    tick
done

# 8. keep renew failure MUST immediately write off and exit non-zero
: >"$LOG"
if PIANO_USBC_CTL_FAIL_RENEW_AFTER=2 "$CTL" keep 1 >/dev/null 2>"$TMP/fail.err"; then
    fail "keep should exit non-zero on renew failure"
fi
renew_count="$(grep -cF -- "-w machdep.piano_usbc.renew=1" "$LOG" || true)"
assert_eq "$renew_count" "2" "renew count before simulated failure"
check_off_writes "$LOG" "keep(renew-failure)"
tick

echo "test_piano_usbc_ctl_host.sh: $checks checks passed, 0 failures"
