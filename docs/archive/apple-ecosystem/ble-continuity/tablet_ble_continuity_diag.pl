#!/usr/bin/perl
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Zero-CLT /usr/bin/perl live diagnostic probe for Apple Continuity BLE on piano (macOS 27.3 26C5035r, Mac17,11).
# Safe to run over COM5 (pianousb-shell) via tools/windows/com5_run.ps1; uses alarm(12) guards around all subprocesses.

use strict;
use warnings;
use POSIX qw(:sys_wait_h);

my $TIMEOUT_SEC = 12;

sub run_bounded {
    my ($label, @cmd) = @_;
    print "=== [$label] ===\n";
    my $pid = fork();
    if (!defined $pid) {
        print "ERR: fork failed: $!\n\n";
        return;
    }
    if ($pid == 0) {
        open(STDERR, '>&', \*STDOUT);
        alarm($TIMEOUT_SEC);
        exec(@cmd) or die "exec($cmd[0]) failed: $!\n";
    }
    my $timed_out = 0;
    eval {
        local $SIG{ALRM} = sub { $timed_out = 1; die "timeout\n"; };
        alarm($TIMEOUT_SEC + 1);
        waitpid($pid, 0);
        alarm(0);
    };
    if ($timed_out) {
        kill('TERM', $pid);
        select(undef, undef, undef, 0.2);
        kill('KILL', $pid);
        waitpid($pid, WNOHANG);
        print "[TIMEOUT after ${TIMEOUT_SEC}s: @cmd]\n";
    } else {
        my $rc = $? >> 8;
        print "[exit=$rc]\n" if $rc != 0;
    }
    print "\n";
}

sub run_shell_bounded {
    my ($label, $cmd) = @_;
    run_bounded($label, '/bin/sh', '-c', $cmd);
}

print "=== PIANO BLE CONTINUITY LIVE DIAGNOSTIC ===\n";
run_bounded('SW_VERS', '/usr/bin/sw_vers');

# 1. Identity & kernel sysctl gates (compatible with piano-bt-shim=0 and piano-bt-shim=1)
run_bounded('SYSCTL_IDENTITY_AND_BT', '/usr/sbin/sysctl',
    'hw.model', 'hw.target', 'hw.targettype', 'kern.hv_vmm_present',
    'machdep.piano_bt_boot', 'machdep.piano_bt_firmware',
    'machdep.piano_bt_power_on', 'machdep.piano_bt_lemask',
    'machdep.piano_bt_lerdy');

# 2. NVRAM BlueToolFixup / Apple Bluetooth controller keys (GUID 7C436110-AB2A-4BBB-A880-FE41995C9F82)
run_shell_bounded('NVRAM_BLUETOOTH',
    '/usr/sbin/nvram -xp 2>/dev/null | /usr/bin/grep -A 4 -iE "bluetooth|7C436110" || /usr/sbin/nvram -p 2>/dev/null | /usr/bin/grep -i "bluetooth" || echo "(no nvram bluetooth keys)"');

# 3. IORegistry: IOBluetoothHCIController, IOBluetoothHostController, PianoBluetooth, DT bluetooth/chosen/product
run_bounded('IOREG_PIANO_BT', '/usr/sbin/ioreg', '-r', '-c', 'PianoBluetooth', '-w0');
run_bounded('IOREG_IOBLUETOOTH_HCI', '/usr/sbin/ioreg', '-r', '-c', 'IOBluetoothHCIController', '-w0');
run_bounded('IOREG_DT_BLUETOOTH', '/usr/sbin/ioreg', '-p', 'IODeviceTree', '-n', 'bluetooth', '-l', '-w0');
run_bounded('IOREG_DT_CHOSEN', '/usr/sbin/ioreg', '-p', 'IODeviceTree', '-n', 'chosen', '-l', '-w0');
run_bounded('IOREG_DT_PRODUCT', '/usr/sbin/ioreg', '-p', 'IODeviceTree', '-n', 'product', '-l', '-w0');

# 4. Codesign verification of Path A (QcaBTType0) or stock bluetoothd (piano-bt-shim=1) views (read-only)
run_shell_bounded('CODESIGN_BT_RUNTIME',
    'bins="/usr/sbin/bluetoothd /usr/sbin/BlueTool"; ' .
    '[ -e /usr/lib/QcaBTType0.dylib ] && bins="$bins /usr/lib/QcaBTType0.dylib" || echo "(/usr/lib/QcaBTType0.dylib absent: stock/shim mode)"; ' .
    '/usr/bin/codesign --verify --strict $bins 2>&1; ' .
    '/usr/bin/codesign -dv --entitlements :- /usr/sbin/bluetoothd 2>&1 | /usr/bin/head -n 30');

# 5. AWDL / Wi-Fi interface check (needed by AirDrop / Sidecar / Universal Control / AirPlay P2P)
run_shell_bounded('NETWORK_AWDL_WIFI',
    '/sbin/ifconfig awdl0 2>&1 || true; /sbin/ifconfig en0 2>&1 | /usr/bin/head -n 20');

# 6. Console user & defaults for Continuity / Handoff / Sharing / Sidecar / UniversalControl
my $console_uid = `/usr/bin/stat -f '%u' /dev/console 2>/dev/null`;
chomp($console_uid);
$console_uid = '501' unless $console_uid =~ /^\d+$/ && $console_uid > 0;
my $console_user = `/usr/bin/stat -f '%Su' /dev/console 2>/dev/null`;
chomp($console_user);
$console_user = 'piano' unless $console_user =~ /^[A-Za-z0-9_.-]+$/;
print "=== [CONSOLE_USER] uid=$console_uid user=$console_user ===\n\n";

for my $domain (
    'com.apple.coreservices.useractivityd',
    'com.apple.sharingd',
    'com.apple.SidecarDisplayManager',
    'com.apple.universalcontrol',
    'com.apple.Bluetooth'
) {
    if ($console_user ne 'root') {
        run_shell_bounded("DEFAULTS_${console_user}_$domain",
            "/usr/bin/sudo -u $console_user /usr/bin/defaults read $domain 2>&1 || true");
    } else {
        run_shell_bounded("DEFAULTS_$domain",
            "/usr/bin/defaults read $domain 2>&1 || true");
    }
}
run_bounded('SYSTEM_BT_PLIST', '/usr/bin/defaults', 'read', '/Library/Preferences/com.apple.Bluetooth');

# 7. launchctl status for system + GUI Continuity daemons
run_shell_bounded('LAUNCHCTL_DAEMONS',
    '/bin/launchctl print system/com.apple.bluetoothd 2>&1 | /usr/bin/head -n 30; echo "---"; ' .
    '/bin/launchctl print system/com.apple.BlueTool 2>&1 | /usr/bin/head -n 20; echo "---"; ' .
    "for j in com.apple.sharingd com.apple.rapportd com.apple.coreservices.useractivityd com.apple.universalcontrol; do " .
    "echo \">>> gui/$console_uid/\$j\"; " .
    "/bin/launchctl print gui/$console_uid/\$j 2>&1 | /usr/bin/grep -E 'state =|pid =|last exit|runs =|program =' | /usr/bin/head -n 10; " .
    "done");

# 8. Bounded system_profiler SPBluetoothDataType & zombie count
run_shell_bounded('SPBLUETOOTH_PROCS',
    '/usr/bin/pgrep -fl "SPBluetoothDataType|system_profiler" || echo "(no hung SPBluetoothDataType)"');
run_bounded('SYSTEM_PROFILER_BT', '/usr/sbin/system_profiler', 'SPBluetoothDataType');

# 9. Bounded recent Continuity/Bluetooth unified logs (last 90s, alarm 12)
run_bounded('LOG_SHOW_CONTINUITY', '/usr/bin/log', 'show', '--last', '90s', '--style', 'compact', '--predicate',
    'process == "bluetoothd" OR process == "sharingd" OR process == "rapportd" OR process == "useractivityd" OR process == "UniversalControl" OR subsystem == "com.apple.bluetooth" OR subsystem == "com.apple.sharing"');

print "=== END PIANO BLE CONTINUITY DIAGNOSTIC ===\n";
