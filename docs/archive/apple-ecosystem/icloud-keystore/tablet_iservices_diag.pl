#!/usr/bin/perl
# SPDX-License-Identifier: BSD-2-Clause-Patent
#
# tablet_iservices_diag.pl — Read-only macOS 27.3 (26C5035r) COM5 diagnostic probe
# for Xiaomi Pad 8 Pro (piano) Apple Ecosystem M1-M3 deliverables:
#   - SoftwareAES UID1 FairPlay selectors (0x899, 0x89c, 0x89d, 0x8a4) via machdep.piano_fairplay_diag
#   - AppleKeyStore (-rc AppleKeyStore) UKB2 / SoftAKS SeToken, ADR-002 auth gating, AksOpenedEco
#   - AppleDiagnosticDataAccessReadOnly SysCfg, /product/udid-version, DRID v2 identity, MLB/ROM, en0..en9
#
# Host rule compliance: ZERO Apple CLT stubs (no python3/clang/swift/lipo), strict alarm 12 timeouts.

use strict;
use warnings;
use POSIX qw(_exit);

$| = 1;
my $CMD_TIMEOUT = 12;
my $g_failures = 0;
my $g_warnings = 0;

sub run_timed {
    my ($timeout, @cmd) = @_;
    local $SIG{PIPE} = 'IGNORE';
    my $pid = open(my $fh, '-|');
    return (-1, "fork failed: $!") unless defined $pid;
    if ($pid == 0) {
        open(STDERR, '>&', \*STDOUT);
        alarm($timeout);
        exec(@cmd) or _exit(127);
    }
    my $out = '';
    while (my $line = <$fh>) {
        $out .= $line;
    }
    close($fh);
    my $status = $?;
    return ($status, $out);
}

sub trim {
    my ($s) = @_;
    return '' unless defined $s;
    $s =~ s/^\s+|\s+$//g;
    return $s;
}

sub hex_bytes_from_ioreg {
    my ($raw) = @_;
    return () unless defined $raw;
    if ($raw =~ /<([0-9a-fA-F\s]+)>/) {
        my $h = $1;
        $h =~ s/\s+//g;
        return () if length($h) % 2 != 0;
        return map { hex($_) } ($h =~ /(..)/g);
    }
    return ();
}

sub sysctl_opt {
    my ($name) = @_;
    my ($rc, $out) = run_timed(4, '/usr/sbin/sysctl', '-n', $name);
    return undef if $rc != 0;
    return trim($out);
}

sub note_pass { my ($msg) = @_; print "  [PASS] $msg\n"; }
sub note_warn { my ($msg) = @_; $g_warnings++; print "  [WARN] $msg\n"; }
sub note_fail { my ($msg) = @_; $g_failures++; print "  [FAIL] $msg\n"; }

print "=== piano macOS 27.3 Apple Ecosystem M1-M2 Diagnostics ===\n";

# ---------------------------------------------------------------------------
# 1. SoftwareAES UID1 Selectors (0x899, 0x89c, 0x89d, 0x8a4)
# ---------------------------------------------------------------------------
print "\n[1] SoftwareAES FairPlay UID1 Selectors\n";
my ($aes_rc, $aes_io) = run_timed($CMD_TIMEOUT, '/usr/sbin/ioreg', '-rn', 'NativeAES', '-l');
if ($aes_rc == 0 && $aes_io =~ /NativeAES/) {
    my $sw_only = ($aes_io =~ /"NativeAESSoftwareKeysOnly"\s*=\s*Yes/) ? 'Yes' : 'No';
    print "  NativeAESSoftwareKeysOnly=$sw_only\n";
    $sw_only eq 'Yes' ? note_pass('NativeAES registered with SoftwareKeysOnly=Yes')
                       : note_warn('NativeAESSoftwareKeysOnly is not Yes');
} else {
    note_fail('NativeAES service not found in IORegistry');
}

my $last_bad_sel = undef;
my $fp_diag = sysctl_opt('machdep.piano_fairplay_diag');
if (defined $fp_diag && length($fp_diag) > 0) {
    print "  piano_fairplay_diag=$fp_diag\n";
    my $aes_reg = ($fp_diag =~ /\baes_reg=(\d+)/) ? $1 : '?';
    my $fp899   = ($fp_diag =~ /\bfp_0x899=(\d+)/) ? $1 : '?';
    my $fp89c   = ($fp_diag =~ /\bfp_0x89c=(\d+)/) ? $1 : '?';
    my $fp89d   = ($fp_diag =~ /\bfp_0x89d=(\d+)/) ? $1 : '?';
    my $nonce   = ($fp_diag =~ /\bnonce_0x8a4=(\d+)/) ? $1 : '?';
    my $unsup   = ($fp_diag =~ /\bunsup=(\d+)/) ? $1 : '0';
    if ($fp_diag =~ /\blast_unsup=0x([0-9a-fA-F]+)/) {
        $last_bad_sel = hex($1);
    }
    if ($aes_reg eq '1' && (!defined $last_bad_sel || ($last_bad_sel != 0x899 && $last_bad_sel != 0x89c && $last_bad_sel != 0x89d))) {
        note_pass("SoftwareAES FairPlay diag active (fp_0x89c=$fp89c fp_0x89d=$fp89d nonce_0x8a4=$nonce)");
    }
    if (defined $last_bad_sel && $unsup ne '0' && $last_bad_sel != 0x899 && $last_bad_sel != 0x89c && $last_bad_sel != 0x89d) {
        printf("  (non-FairPlay unsupported selector observed: last_unsup=0x%x count=%s)\n", $last_bad_sel, $unsup);
    }
} else {
    my @aes_sysctls = qw(
        machdep.native_aes_registered
        machdep.native_aes_kat_status
        machdep.native_aes_fairplay_key_uses
        machdep.native_aes_fp_899_uses
        machdep.native_aes_fp_89c_uses
        machdep.native_aes_fp_89d_uses
        machdep.native_aes_nonce_key_uses
        machdep.native_aes_unsupported_key
        machdep.native_aes_last_unsupported_selector
    );
    for my $k (@aes_sysctls) {
        my $short = $k;
        $short =~ s/^machdep\.//;
        my $v = sysctl_opt($k);
        if (!defined $v) {
            $v = sysctl_opt("kern.$short");
        }
        if (defined $v) {
            print "  $short=$v\n";
            $last_bad_sel = ($v =~ /^0x([0-9a-fA-F]+)$/) ? hex($1) : $v
                if $k eq 'machdep.native_aes_last_unsupported_selector';
        }
    }
}
if (defined $last_bad_sel && ($last_bad_sel == 0x89c || $last_bad_sel == 0x89d || $last_bad_sel == 0x899)) {
    note_fail(sprintf('SoftwareAES refused FairPlay UID selector 0x%x (need software_aes_fairplay_uid_erhai.patch)', $last_bad_sel));
}

# ---------------------------------------------------------------------------
# 2. AppleKeyStore UKB2 + SoftAKS SeToken + ADR-002 + Ecosystem Admission
# ---------------------------------------------------------------------------
print "\n[2] AppleKeyStore (UKB2, SoftAKS SeToken, ADR-002, Ecosystem Allowlist)\n";
my ($aks_rc, $aks_io) = run_timed($CMD_TIMEOUT, '/usr/sbin/ioreg', '-rc', 'AppleKeyStore', '-l');
if ($aks_rc == 0 && $aks_io =~ /AppleKeyStore/) {
    for my $prop (qw(NativeKeyStoreEvents KeyOperationsAvailable AksUiReadOnly
                     AksOpenedSys AksOpenedBag AksOpenedUserSecd AksOpenedUi
                     AksOpenedAuth AksOpenedEco AksOpenedSeToken AksRefused)) {
        if ($aks_io =~ /"\Q$prop\E"\s*=\s*([^\r\n]+)/) {
            my $val = trim($1);
            print "  $prop=$val\n";
        }
    }
    if ($aks_io =~ /"KeyOperationsAvailable"\s*=\s*Yes/) {
        note_pass('AppleKeyStore KeyOperationsAvailable=Yes');
    } else {
        note_warn('KeyOperationsAvailable is not Yes in AppleKeyStore');
    }
    if ($aks_io =~ /"AksOpenedBag"\s*=/) {
        note_pass('UKB2 applekeystored counter (AksOpenedBag) present');
    } elsif ($aks_io =~ /"AksOpenedUserSecd"\s*=/) {
        note_pass('User secd / SoftAKS counter (AksOpenedUserSecd) present (AksOpenedBag optional)');
    } else {
        note_warn('Neither AksOpenedBag nor AksOpenedUserSecd present — check KeyStoreStandIn');
    }
    if ($aks_io =~ /"AksOpenedSeToken"\s*=/) {
        note_pass('M3 SoftAKS SeToken counter (AksOpenedSeToken) present');
    } else {
        note_warn('AksOpenedSeToken missing — M3 SeToken support not active');
    }
    if ($aks_io =~ /"AksOpenedEco"\s*=/) {
        note_pass('Ecosystem allowlist counter (AksOpenedEco) present');
    } else {
        note_warn('AksOpenedEco missing — ecosystem allowlist patch not active');
    }
} else {
    note_fail('AppleKeyStore class service missing from IORegistry');
}

my $aks_auth = sysctl_opt('machdep.piano_aks_auth');
if (defined $aks_auth) {
    print "  machdep.piano_aks_auth=$aks_auth\n";
    ($aks_auth eq '1') ? note_pass('ADR-002 machdep.piano_aks_auth=1')
                       : note_warn("machdep.piano_aks_auth=$aks_auth (expected 1)");
}

my ($nv_rc, $nv_ba) = run_timed(4, '/usr/sbin/nvram', 'boot-args');
if ($nv_rc == 0) {
    my $ba = trim($nv_ba);
    print "  nvram $ba\n";
    ($ba =~ /piano-aks-ui=1/) ? note_pass('piano-aks-ui=1 active')
                              : note_warn('piano-aks-ui=1 not present in nvram boot-args');
}

# ---------------------------------------------------------------------------
# 3. SysCfg, /chosen Device Tree, DRID v2 / NVRAM Platform Identity, & en0
# ---------------------------------------------------------------------------
print "\n[3] Platform Identity, SysCfg, DRID v2 & Builtin en0\n";
my ($diag_rc, $diag_io) = run_timed($CMD_TIMEOUT, '/usr/sbin/ioreg', '-rn', 'AppleDiagnosticDataAccessReadOnly', '-l');
if ($diag_rc == 0 && $diag_io =~ /"AppleDiagnosticDataSysCfg"\s*=\s*([^\r\n]+)/) {
    my @b = hex_bytes_from_ioreg($1);
    printf("  AppleDiagnosticDataSysCfg len=%d\n", scalar(@b));
    (@b >= 24) ? note_pass('SysCfg read-only provider published (>=24B)')
               : note_warn('AppleDiagnosticDataSysCfg shorter than 24 bytes');
} else {
    note_fail('AppleDiagnosticDataAccessReadOnly / AppleDiagnosticDataSysCfg missing');
}

my ($dt_rc, $dt_chosen) = run_timed($CMD_TIMEOUT, '/usr/sbin/ioreg', '-rp', 'IODeviceTree', '-n', 'chosen', '-l', '-d', '1');
my ($prod_rc, $dt_product) = run_timed($CMD_TIMEOUT, '/usr/sbin/ioreg', '-rp', 'IODeviceTree', '-n', 'product', '-l', '-d', '1');

my ($uv_loc, $uv_raw);
if ($prod_rc == 0 && $dt_product =~ /"udid-version"\s*=\s*([^\r\n]+)/) {
    $uv_loc = 'product';
    $uv_raw = trim($1);
} elsif ($dt_rc == 0 && $dt_chosen =~ /"udid-version"\s*=\s*([^\r\n]+)/) {
    $uv_loc = 'chosen';
    $uv_raw = trim($1);
}

if ($dt_rc == 0) {
    if ($dt_chosen =~ /"unique-chip-id"\s*=\s*([^\r\n]+)/) {
        my @ecid = hex_bytes_from_ioreg($1);
        my $nz = grep { $_ != 0 } @ecid;
        my $hex = join('', map { sprintf('%02x', $_) } @ecid);
        print "  /chosen/unique-chip-id=<$hex>\n";
        (@ecid >= 8 && $nz > 0) ? note_pass('non-zero /chosen/unique-chip-id (>=8B)')
                                : note_fail('invalid or zero /chosen/unique-chip-id');
    } else {
        note_fail('/chosen/unique-chip-id missing');
    }
    if ($dt_chosen =~ /"syscfg-v2-data"\s*=\s*([^\r\n]+)/) {
        my @sc = hex_bytes_from_ioreg($1);
        printf("  /chosen/syscfg-v2-data len=%d\n", scalar(@sc));
    }
    if ($dt_chosen =~ /"mac-address-bluetooth0"\s*=\s*([^\r\n]+)/) {
        my @bmac = hex_bytes_from_ioreg($1);
        my $bstr = @bmac ? join(':', map { sprintf('%02x', $_) } @bmac) : trim($1);
        print "  /chosen/mac-address-bluetooth0=$bstr\n";
    }
    if ($dt_chosen =~ /"nvram-raw"\s*=\s*([^\r\n]+)/) {
        print "  /chosen/nvram-raw=" . trim($1) . "\n";
    }
    if ($dt_chosen =~ /"mac-address-wifi0"\s*=\s*([^\r\n]+)/) {
        my @mac = hex_bytes_from_ioreg($1);
        my $mstr = join(':', map { sprintf('%02x', $_) } @mac);
        print "  /chosen/mac-address-wifi0=$mstr\n";
        if (@mac != 6) {
            note_fail('mac-address-wifi0 length != 6');
        } elsif ($mstr =~ /^02:50:49:41:4e:0[1-4]$/) {
            note_warn("retired shared MAC constant $mstr (needs DRID v2 per-unit MAC)");
        } elsif (($mac[0] & 0x01) != 0 || $mstr eq '00:00:00:00:00:00' || $mstr eq 'ff:ff:ff:ff:ff:ff') {
            note_fail("invalid Wi-Fi MAC $mstr");
        } else {
            note_pass("per-unit mac-address-wifi0=$mstr");
        }
    }
}

if ($prod_rc == 0 && $dt_product =~ /"vmm-present"\s*=\s*([^\r\n]+)/) {
    print "  /product/vmm-present=" . trim($1) . "\n";
}

if (defined $uv_loc) {
    my $uv_num;
    my @ub = hex_bytes_from_ioreg($uv_raw);
    if (@ub == 4) {
        $uv_num = $ub[0] | ($ub[1] << 8) | ($ub[2] << 16) | ($ub[3] << 24);
    } elsif ($uv_raw =~ /^(\d+)$/) {
        $uv_num = int($1);
    }
    if (defined $uv_num) {
        print "  /$uv_loc/udid-version=$uv_num (raw=$uv_raw)\n";
        ($uv_num == 2) ? note_pass("udid-version=2 present in IODeviceTree:/$uv_loc")
                       : note_warn("udid-version=$uv_num in IODeviceTree:/$uv_loc (expected 2)");
    } else {
        print "  /$uv_loc/udid-version=$uv_raw\n";
        note_warn("unrecognized udid-version format in IODeviceTree:/$uv_loc");
    }
} else {
    note_warn('udid-version not set in IODeviceTree:/product or /chosen (expected 2)');
}

my ($pe_rc, $pe_io) = run_timed($CMD_TIMEOUT, '/usr/sbin/ioreg', '-rd1', '-c', 'IOPlatformExpertDevice');
my $has_dt_mlb = 0;
if ($pe_rc == 0) {
    if ($pe_io =~ /"IOPlatformSerialNumber"\s*=\s*"([^"]*)"/) {
        my $sn = $1;
        print "  IOPlatformSerialNumber=$sn\n";
        if ($sn eq 'DVMPIANO001' || $sn =~ /SERIAL|DVMPIANO/i) {
            note_warn("retired placeholder serial $sn (needs 10/11/12-char per-unit serial / DRID v2)");
        } elsif ($sn =~ /^[A-Z0-9]{10,12}$/ && $sn !~ /^(.)\1+$/) {
            note_pass(sprintf('valid %d-char per-unit IOPlatformSerialNumber', length($sn)));
        } else {
            note_fail("invalid IOPlatformSerialNumber format: $sn");
        }
    } else {
        note_fail('IOPlatformSerialNumber missing');
    }
    if ($pe_io =~ /"IOPlatformUUID"\s*=\s*"([^"]*)"/) {
        print "  IOPlatformUUID=$1\n";
    }
    if ($pe_io =~ /"mlb-serial-number"\s*=\s*<?"([^"]*)"/) {
        my $mlb = $1;
        print "  IODT/mlb-serial-number=$mlb\n";
        if ($mlb =~ /^[A-Z0-9]{17}$/) {
            $has_dt_mlb = 1;
            note_pass('valid 17-char MLB in IOPlatformExpertDevice');
        } else {
            note_warn("unexpected mlb-serial-number format: $mlb");
        }
    }
}

my ($mlb_rc, $mlb_nv) = run_timed(4, '/usr/sbin/nvram', '4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:MLB');
my ($rom_rc, $rom_nv) = run_timed(4, '/usr/sbin/nvram', '4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:ROM');
my $has_nv_mlb = 0;
my $has_nv_rom = 0;
if ($mlb_rc == 0 && $mlb_nv =~ /\t([A-Z0-9]{17})/) {
    print "  NVRAM MLB=$1\n";
    $has_nv_mlb = 1;
}
if ($rom_rc == 0 && $rom_nv =~ /\t(.+)$/m) {
    print "  NVRAM ROM=" . trim($1) . "\n";
    $has_nv_rom = 1;
}
if ($has_nv_mlb && $has_nv_rom) {
    note_pass('valid 17-char NVRAM MLB + ROM exposed via NVV3');
} elsif (!$has_dt_mlb) {
    note_warn('MLB missing from both IOPlatformExpertDevice and NVRAM (needs DRID v2 IDENTITY.BIN)');
} elsif (!$has_nv_rom) {
    note_warn('NVRAM 4D1EDE05-...:ROM missing (check NVV3 NVRAM payload)');
}

my ($eth_rc, $eth_io) = run_timed($CMD_TIMEOUT, '/usr/sbin/ioreg', '-rc', 'IOEthernetInterface', '-l');
if ($eth_rc == 0) {
    my @blocks = split(/(?=\+\-o\s)/, $eth_io);
    my %ifs;
    for my $blk (@blocks) {
        if ($blk =~ /"BSD Name"\s*=\s*"(en\d+)"/) {
            my $bsd = $1;
            my $builtin = ($blk =~ /"IOBuiltin"\s*=\s*Yes/) ? 'Yes' : 'No';
            $ifs{$bsd} = $builtin;
        }
    }
    if (exists $ifs{en0}) {
        print "  en0 present (IOBuiltin=$ifs{en0})\n";
        ($ifs{en0} eq 'Yes') ? note_pass('builtin en0 exposed for Apple ID / FairPlay binding')
                             : note_warn('en0 is not IOBuiltin=Yes (check null-ethernet-address.patch)');
    } else {
        my ($alt) = sort grep { /^en[1-9]\d*$/ } keys %ifs;
        my ($ni_rc, $ni_out) = run_timed(4, '/usr/bin/plutil', '-p', '/Library/Preferences/SystemConfiguration/NetworkInterfaces.plist');
        my $stale_desc = '';
        if ($ni_rc == 0 && defined $ni_out) {
            for my $nib (split(/(?=\n\s*\d+\s*=>\s*\{)/, $ni_out)) {
                next unless $nib =~ /"BSD Name"\s*=>\s*"en0"/;
                my $st_type = ($nib =~ /"SCNetworkInterfaceType"\s*=>\s*"([^"]+)"/) ? $1 : 'unknown';
                my $st_mac  = ($nib =~ /"IOMACAddress"\s*=>\s*\{[^}]*bytes\s*=\s*(0x[0-9a-fA-F]+)/) ? $1 : 'unknown';
                $stale_desc = "type=$st_type mac=$st_mac";
                last;
            }
        }
        if (defined $alt) {
            print "  $alt present (IOBuiltin=$ifs{$alt}; en0 absent)\n";
            if ($stale_desc ne '') {
                print "  NetworkInterfaces.plist stale en0: $stale_desc\n";
                note_warn("Wi-Fi/Ethernet mapped to $alt (IOBuiltin=$ifs{$alt}) instead of en0 — stale NetworkInterfaces.plist en0 ($stale_desc); prune/remove NetworkInterfaces.plist and reboot");
            } else {
                note_warn("Wi-Fi/Ethernet mapped to $alt (IOBuiltin=$ifs{$alt}) instead of en0 — clear NetworkInterfaces.plist (not just preferences.plist) and reboot");
            }
        } else {
            print "  NetworkInterfaces.plist stale en0: $stale_desc\n" if $stale_desc ne '';
            note_warn('no en0..en9 IOEthernetInterface detected');
        }
    }
} else {
    note_warn('IOEthernetInterface query failed');
}

# ---------------------------------------------------------------------------
# 4. Bounded Ecosystem & KeyStore Fault Logs (--last 5m, alarm 12)
# ---------------------------------------------------------------------------
print "\n[4] Recent KeyStore / SoftwareAES / Ecosystem Faults (--last 5m)\n";
my $pred = '(process == "kernel" AND (eventMessage CONTAINS "AppleKeyStore" OR eventMessage CONTAINS "SoftwareAES"))'
         . ' OR (process IN {"applekeystored", "akd", "apsd", "cloudd", "identityservicesd", "fairplayd", "fairplaydeviceidentityd", "trustd", "secd", "homed"} AND messageType >= 16)';
my ($log_rc, $log_out) = run_timed($CMD_TIMEOUT, '/usr/bin/log', 'show', '--last', '5m', '--style', 'compact', '--predicate', $pred);
if ($log_rc == 0) {
    my @lines = grep { /\S/ } split(/\r?\n/, $log_out);
    shift @lines if @lines && $lines[0] =~ /^Timestamp\s+Ty/;
    my $shown = 0;
    for my $ln (@lines) {
        print "  $ln\n";
        last if ++$shown >= 40;
    }
    printf("  (total matched log lines=%d, displayed=%d)\n", scalar(@lines), $shown);
} else {
    note_warn("log show exited with rc=$log_rc (or timed out at ${CMD_TIMEOUT}s)");
}

print "\nSummary: failures=$g_failures warnings=$g_warnings\n";
exit($g_failures > 0 ? 1 : 0);
