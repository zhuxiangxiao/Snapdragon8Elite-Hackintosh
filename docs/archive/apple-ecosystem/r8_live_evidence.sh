#!/bin/sh
# r8_live_evidence.sh — W3 read-only evidence pack for r8 boot (COM5-safe).
# Every blocking tool is capped with perl alarm; each section is truncated (head) to keep serial output short.
# Run as: sh r8_live_evidence.sh [user=piano] [app=/Applications/Asphalt8.app]   (writes NOTHING except stdout)
U=${1:-piano}; APP=${2:-/Applications/Asphalt8.app}; H=/Users/$U
T() { s=$1; shift; /usr/bin/perl -e 'alarm shift; exec @ARGV' "$s" "$@" 2>&1; }
S() { echo "=== $* ==="; }
S "0 build"; sw_vers 2>&1 | tr '\n' ' '; echo; uname -v | cut -c1-120; id "$U" 2>&1 | cut -c1-120
S "1 ls $H/Library/Caches/CloudKit/"; ls -la "$H/Library/Caches/CloudKit/" 2>&1 | head -30
S "2 secd log show 1h: 513|AccountInfoCache|deny"
T 25 /usr/bin/log show --last 1h --style compact --predicate 'process == "secd"' | grep -iE '513|AccountInfoCache|deny' | cut -c1-220 | tail -20
S "3 dmesg Sandbox: secd"; T 8 dmesg | grep 'Sandbox: secd' | cut -c1-220 | tail -15
S "3b dmesg Sandbox: homed"; T 8 dmesg | grep 'Sandbox: homed' | cut -c1-220 | tail -10
S "4 homed log 30m: opendirectoryd"
T 25 /usr/bin/log show --last 30m --style compact --predicate 'process == "homed"' | grep -i opendirectoryd | cut -c1-220 | tail -15
S "5 security show-keychain-info login.keychain-db"
T 8 sudo -n -u "$U" /usr/bin/security show-keychain-info "$H/Library/Keychains/login.keychain-db" 2>&1 | head -5 || T 8 /usr/bin/security show-keychain-info "$H/Library/Keychains/login.keychain-db" | head -5
ls -la "$H/Library/Keychains/" 2>&1 | head -10
S "6 codesign entitlements $APP"; T 10 /usr/bin/codesign -d --entitlements - "$APP" 2>&1 | head -40
S "7 securityd/secd/SecItem -25308 log stream 60s"
T 62 /usr/bin/log stream --style compact --predicate 'process == "securityd" OR process == "secd" OR eventMessage CONTAINS "-25308"' | cut -c1-200 | head -60
S "8 en0 state"; ifconfig en0 2>&1 | head -6; ifconfig en1 2>&1 | head -3
/usr/sbin/networksetup -listallhardwareports 2>&1 | head -16
S "END r8_live_evidence"
