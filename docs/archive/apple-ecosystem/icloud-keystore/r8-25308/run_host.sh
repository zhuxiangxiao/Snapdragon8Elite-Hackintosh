#!/bin/bash
# Run on 204 inside ~/piano-macos-build/apple-ecosystem/icloud-keystore/r8-25308 (read-only wrt $SRC).
set -euo pipefail
SRC=~/piano-macos-build/Snapdragon8Elite-Hackintosh
W=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$W/a/package/ARMPlatformStandIn" "$W/b/package/ARMPlatformStandIn"
cp "$SRC/package/ARMPlatformStandIn/KeyStoreStandIn.cpp" "$W/a/package/ARMPlatformStandIn/"
python3 "$W/make_patch.py" "$W/a/package/ARMPlatformStandIn/KeyStoreStandIn.cpp" "$W/b/package/ARMPlatformStandIn/KeyStoreStandIn.cpp"
(cd "$W" && diff -u a/package/ARMPlatformStandIn/KeyStoreStandIn.cpp b/package/ARMPlatformStandIn/KeyStoreStandIn.cpp > keystore_standin_25308_login_seed.patch || true)
sha256sum a/package/ARMPlatformStandIn/KeyStoreStandIn.cpp b/package/ARMPlatformStandIn/KeyStoreStandIn.cpp 2>/dev/null || (cd "$W"; sha256sum a/*/*/K* b/*/*/K*)
echo "0xe00002c7 a=$(grep -c 0xe00002c7 "$W/a/package/ARMPlatformStandIn/KeyStoreStandIn.cpp") b=$(grep -c 0xe00002c7 "$W/b/package/ARMPlatformStandIn/KeyStoreStandIn.cpp")"
echo "AuthOrKeybag a=$(grep -c AuthOrKeybag "$W/a/package/ARMPlatformStandIn/KeyStoreStandIn.cpp") b=$(grep -c AuthOrKeybag "$W/b/package/ARMPlatformStandIn/KeyStoreStandIn.cpp")"
for v in a b; do
  sed -n '/^class UserBagStore {/,/^};/p' "$W/$v/package/ARMPlatformStandIn/KeyStoreStandIn.cpp" > "$W/userbag.inc"
  D=""; [ $v = a ] && D=-DBASELINE
  clang++ -std=c++17 -Wall -fsanitize=address,undefined $D -I"$W" "$W/userbag_seed_host.cpp" -o "$W/t_$v"
  ASAN_OPTIONS=detect_leaks=0 "$W/t_$v"
done
cd "$W/.." && clang++ -std=c++17 -fsanitize=address,undefined keystore_ecosystem_host.cpp -o /tmp/w3_ks_eco && ASAN_OPTIONS=detect_leaks=0 /tmp/w3_ks_eco | tail -2
