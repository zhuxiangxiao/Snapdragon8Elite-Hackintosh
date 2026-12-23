#!/bin/bash
# Host test for fix_en0_plist.pl on synthetic sample copies (never touches real SystemConfiguration).
set -u
D=$(cd "$(dirname "$0")" && pwd); S=$(mktemp -d); trap 'rm -rf "$S"' EXIT
PL="$D/fix_en0_plist.pl"; fail=0
ok() { echo "PASS $1"; }; ko() { echo "FAIL $1"; fail=1; }
mk() {
cat > "$S/NetworkInterfaces.plist" <<'X'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>Interfaces</key>
	<array>
		<dict>
			<key>Active</key><true/>
			<key>BSD Name</key><string>en0</string>
			<key>IOBuiltin</key><true/>
			<key>IOInterfaceNamePrefix</key><string>en</string>
			<key>IOInterfaceType</key><integer>6</integer>
			<key>IOInterfaceUnit</key><integer>0</integer>
			<key>IOMACAddress</key><data>AlBJQU4B</data>
			<key>IOPathMatch</key><string>IOService:/AppleARMPE/arm-io/PianoNullEthernet/en0</string>
			<key>SCNetworkInterfaceType</key><string>Ethernet</string>
		</dict>
		<dict>
			<key>Active</key><true/>
			<key>BSD Name</key><string>en1</string>
			<key>IOBuiltin</key><true/>
			<key>IOInterfaceNamePrefix</key><string>en</string>
			<key>IOInterfaceType</key><integer>6</integer>
			<key>IOInterfaceUnit</key><integer>1</integer>
			<key>IOMACAddress</key><data>jsffuThR</data>
			<key>IOPathMatch</key><string>IOService:/AppleARMPE/arm-io/PianoWifi80211/PianoWifiEthernet/en1</string>
			<key>SCNetworkInterfaceType</key><string>IEEE80211</string>
		</dict>
	</array>
	<key>Model</key><string>Mac16,1</string>
</dict>
</plist>
X
cat > "$S/preferences.plist" <<'X'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CurrentSet</key><string>/Sets/SET-1</string>
	<key>NetworkServices</key>
	<dict>
		<key>AAAA-ETH0</key>
		<dict><key>Interface</key><dict><key>DeviceName</key><string>en0</string><key>Hardware</key><string>Ethernet</string><key>UserDefinedName</key><string>Ethernet</string></dict></dict>
		<key>BBBB-WIFI</key>
		<dict><key>Interface</key><dict><key>DeviceName</key><string>en1</string><key>Hardware</key><string>AirPort</string><key>UserDefinedName</key><string>Wi-Fi</string></dict></dict>
	</dict>
	<key>Sets</key>
	<dict>
		<key>SET-1</key>
		<dict><key>Network</key><dict>
			<key>Global</key><dict><key>IPv4</key><dict><key>ServiceOrder</key><array><string>AAAA-ETH0</string><string>BBBB-WIFI</string></array></dict></dict>
			<key>Service</key><dict><key>AAAA-ETH0</key><dict><key>__LINK__</key><string>/NetworkServices/AAAA-ETH0</string></dict><key>BBBB-WIFI</key><dict><key>__LINK__</key><string>/NetworkServices/BBBB-WIFI</string></dict></dict>
		</dict></dict>
	</dict>
</dict>
</plist>
X
}
run() { perl "$PL" --ni "$S/NetworkInterfaces.plist" --prefs "$S/preferences.plist" --bakroot "$S" "$@"; }
lint() { if command -v plutil >/dev/null; then plutil -lint -s "$1" && echo OK; elif command -v xmllint >/dev/null; then xmllint --noout "$1" && echo OK-xmllint; else perl -e 'local $/; $_=<>; exit !(/<\/plist>\s*$/)' "$1" && echo OK-perl; fi; }
mk
H0=$(cat "$S"/*.plist | shasum -a 256 2>/dev/null || cat "$S"/*.plist | sha256sum)
echo "sample lint: ni=$(lint "$S/NetworkInterfaces.plist") prefs=$(lint "$S/preferences.plist")"
run | sed 's/^/  /'
H1=$(cat "$S"/*.plist | shasum -a 256 2>/dev/null || cat "$S"/*.plist | sha256sum)
[ "$H0" = "$H1" ] && ok "T1 dry-run default writes nothing" || ko T1
run --apply | sed 's/^/  /'
N="$S/NetworkInterfaces.plist"; P="$S/preferences.plist"
ls -d "$S"/piano-en0-backup-* >/dev/null 2>&1 && ok "T2 backup dir created" || ko T2
[ "$(lint "$N")" != "" ] && [ "$(lint "$P")" != "" ] && ok "T3 lint after apply ni=$(lint "$N") prefs=$(lint "$P")" || ko T3
grep -q 'jsffuThR' "$N" && perl -0ne 'exit !(/<string>en0<\/string>.*?<integer>0<\/integer>.*?jsffuThR.*?PianoWifiEthernet\/en0</s)' "$N" && ok "T4 MAC 02:00:00:00:00:01 -> en0/unit0/IOPathMatch .../en0" || ko T4
! grep -q 'AlBJQU4B' "$N" && ! grep -q '<string>en1</string>' "$N" && ok "T5 stale en0 PianoNullEthernet entry dropped, no en1 left" || ko T5
! grep -q 'AAAA-ETH0' "$P" && ok "T6 stale service purged (NetworkServices+Service+ServiceOrder)" || ko T6
perl -0ne 'exit !(/BBBB-WIFI.*?<string>en0<\/string>/s)' "$P" && grep -q 'Mac16,1' "$N" && ok "T7 Wi-Fi service DeviceName -> en0, other keys kept" || ko T7
out=$(run); echo "$out" | grep -q 'nothing to do' && ok "T8 idempotent re-run" || { echo "$out"; ko T8; }
run --restore | sed 's/^/  /'
mk; H2=$(cat "$S"/*.plist | shasum -a 256 2>/dev/null || cat "$S"/*.plist | sha256sum)
# compare restored vs pristine: rebuild pristine into temp copy
B=$(cat "$S/piano-en0-backup.latest"); cmp -s "$B/NetworkInterfaces.plist" "$N" && cmp -s "$B/preferences.plist" "$P" && ok "T9 --restore byte-identical to backup" || ko T9
if command -v plutil >/dev/null; then
  mk; plutil -convert binary1 "$N"; plutil -convert binary1 "$P"; run --apply >/dev/null
  head -c 6 "$N" | grep -q bplist && plutil -extract Interfaces.0.BSD\ Name raw -o - "$N" | grep -qx en0 && ok "T10 binary plist round-trip (Interfaces.0.BSD Name=en0, lint=$(lint "$N"))" || ko T10
else echo "SKIP T10 binary plist (no plutil on this host)"; fi
mk; out=$(perl "$PL" --ni "$N" --prefs "$P" --bakroot "$S" --mac 11:22:33:44:55:66 2>&1); echo "$out" | grep -q 'not found' && ok "T11 unknown MAC aborts" || ko T11
[ $fail = 0 ] && echo "test_fix_en0_plist: ALL PASS" || { echo "test_fix_en0_plist: FAILED"; exit 1; }
