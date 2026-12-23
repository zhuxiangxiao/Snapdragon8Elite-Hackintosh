#!/usr/bin/perl
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 piano-macos contributors.
#
# Zero-CLT diagnostic and safe Data-volume repair script for Home.app / homed /
# CloudKit / Keychain (-26275) / VFS (volfs, union mounts, nullfs) / NECP
# local-network privacy on Xiaomi Pad 8 Pro (piano, macOS 27.3 26C5035r).
#
# Safety invariants:
#   - Pure /usr/bin/perl ONLY (no python3/clang/swift/lipo CLT stubs).
#   - Defaults to --dry-run (100% read-only forensic telemetry).
#   - Wraps blocking macOS commands via `/usr/bin/perl -e 'alarm 12; exec @ARGV'`.
#   - --repair ONLY creates/fixes UID:GID/mode on verified Data-volume user paths:
#       /Users/<user>/Library/HomeKit
#       /Users/<user>/Library/Caches/com.apple.homed
#       /Users/<user>/Library/Caches/CloudKit/com.apple.willowd[/<hash>/FrameworkCaches/CloudKit]
#     and strictly refuses sealed /System, /private/preboot, /Library, or escaping symlinks.

use strict;
use warnings;
use Cwd qw(abs_path);
use File::Basename qw(dirname);
use File::Path qw(make_path);
use File::Spec;
use Getopt::Long qw(GetOptions);

my $opt_repair    = 0;
my $opt_dry_run   = 1;
my $opt_kickstart = 0;
my $opt_user      = 'piano';
my $opt_timeout   = 12;
my $opt_help      = 0;

GetOptions(
    'repair'           => \$opt_repair,
    'dry-run'          => \$opt_dry_run,
    'kickstart-homed'  => \$opt_kickstart,
    'user=s'           => \$opt_user,
    'timeout=i'        => \$opt_timeout,
    'help|h'           => \$opt_help,
) or die "Usage: $0 [--dry-run] [--repair] [--kickstart-homed] [--user=<name>] [--timeout=12]\n";

if ($opt_help) {
    print <<"USAGE";
Usage: $0 [options]
  --dry-run           Read-only diagnostic probe (default)
  --repair            Apply safe Data-volume dir/UID/mode fixes ONLY under /Users/<user>/Library/...
  --kickstart-homed   With --repair, kickstart gui/<uid>/com.apple.homed
  --user=<name>       Target macOS username (default: piano)
  --timeout=<sec>     Per-command alarm timeout in seconds (default: 12)
  --help              Show this help and exit
USAGE
    exit 0;
}

$opt_dry_run = 0 if $opt_repair;
die "Invalid username '$opt_user'\n"
    unless $opt_user =~ /\A[A-Za-z0-9_.-]+\z/ && $opt_user ne '.' && $opt_user ne '..';
die "Invalid timeout '$opt_timeout'\n" if $opt_timeout < 1 || $opt_timeout > 60;

my ($pw_name, undef, $uid, $gid, undef, undef, undef, $pw_dir) = getpwnam($opt_user);
if (!defined $pw_name) {
    $uid    = 501;
    $gid    = 20;
    $pw_dir = "/Users/$opt_user";
}
my $home_dir = ($pw_dir && $pw_dir =~ m{\A/Users/[A-Za-z0-9_.-]+\z}) ? $pw_dir : "/Users/$opt_user";

my %stats = (
    sandbox_willowd_deny  => 0,
    sandbox_listpids_deny => 0,
    cloudkit_code_513     => 0,
    opendir_invalid       => 0,
    cloudd_26275          => 0,
    secd_ckks_4099        => 0,
    volfs_enoent          => 0,
    kernel_nullfs_ok      => 0,
    mount_nullfs_present  => 0,
    piano_ck_sandbox_allow => -1,
    repairs_applied       => 0,
    repairs_refused       => 0,
);

sub run_bounded {
    my ($timeout_s, @cmd) = @_;
    return ('', -1) unless @cmd;
    my $t = int($timeout_s || $opt_timeout || 12);
    $t = 12 if $t != 12 && $t < 1;

    # Keep the exact `perl -e 'alarm 12; exec @ARGV'` invocation shape when t == 12
    # so COM5/pianousb-shell sessions never hang on log/launchctl/diskutil/dns-sd.
    my $alarm_code = ($t == 12)
        ? 'alarm 12; open(STDERR, ">&STDOUT"); exec @ARGV'
        : "alarm $t; open(STDERR, '>&STDOUT'); exec \@ARGV";

    my $pid = open(my $fh, '-|', '/usr/bin/perl', '-e', $alarm_code, @cmd);
    if (!defined $pid) {
        return ("failed to spawn $cmd[0]: $!\n", -1);
    }
    local $/ = undef;
    my $out = <$fh>;
    $out = '' unless defined $out;
    close($fh);
    my $rc = $? >> 8;
    my $sig = $? & 127;
    if ($sig == 14) {
        $out .= "\n[TIMEOUT after ${t}s: @cmd]\n";
    }
    return ($out, $rc);
}

sub print_section {
    my ($title) = @_;
    print "\n=== $title ===\n";
}

sub is_sealed_or_system_prefix {
    my ($path) = @_;
    return 1 if $path =~ m{\A/(?:System|usr|bin|sbin|Library|private/preboot)(?:/|\z)};
    return 0;
}

sub is_safe_repair_path {
    my ($candidate) = @_;
    return (0, 'non-absolute path') unless defined $candidate && $candidate =~ m{\A/};
    return (0, 'dotdot segment forbidden') if $candidate =~ m{(?:^|/)\.\.(?:/|\z)};
    my $clean = File::Spec->canonpath($candidate);
    return (0, 'sealed system prefix') if is_sealed_or_system_prefix($clean);

    my @allowed = (
        "$home_dir/Library/HomeKit",
        "$home_dir/Library/Caches/com.apple.homed",
        "$home_dir/Library/Caches/CloudKit/com.apple.willowd",
    );
    my $prefix_ok = 0;
    for my $p (@allowed) {
        if ($clean eq $p || index($clean, "$p/") == 0) {
            $prefix_ok = 1;
            last;
        }
    }
    return (0, "outside user Data HomeKit/CloudKit scope ($clean)") unless $prefix_ok;

    # Verify any existing ancestor does not symlink outside user Data volume.
    my $probe = $clean;
    while ($probe ne '/' && !-e $probe) {
        $probe = dirname($probe);
    }
    if (-e $probe) {
        my $real = abs_path($probe);
        if (!defined $real) {
            return (0, "cannot resolve realpath for $probe");
        }
        my $real_ok = (
            $real =~ m{\A(?:/System/Volumes/Data)?\Q$home_dir\E(?:/|\z)}
        );
        return (0, "symlink escapes Data home ($probe -> $real)") unless $real_ok;
    }

    return (1, $clean);
}

sub safe_ensure_data_dir {
    my ($path, $mode) = @_;
    my ($ok, $info) = is_safe_repair_path($path);
    if (!$ok) {
        print "[REFUSE] $path : $info\n";
        $stats{repairs_refused}++;
        return 0;
    }
    my $clean = $info;
    my $exists = (-d $clean) ? 1 : 0;
    my @st = stat($clean);

    if ($opt_dry_run) {
        if (!$exists) {
            printf "[DRY-RUN] would mkdir -p (mode=%04o) + chown %d:%d %s\n", $mode, $uid, $gid, $clean;
        } elsif (@st && ($st[4] != $uid || (($st[2] & 0777) != $mode))) {
            printf "[DRY-RUN] would fix ownership/mode %s (cur uid=%d mode=%04o -> uid=%d mode=%04o)\n",
                $clean, $st[4], ($st[2] & 0777), $uid, $mode;
        } else {
            printf "[OK] Data dir ready: %s (uid=%d mode=%04o)\n", $clean, $st[4], ($st[2] & 0777);
        }
        return 1;
    }

    if (!$exists) {
        eval { make_path($clean, { mode => $mode }); };
        if ($@ || !-d $clean) {
            print "[FAIL] mkdir $clean failed: $@ $!\n";
            return 0;
        }
        chown($uid, $gid, $clean);
        chmod($mode, $clean);
        print "[REPAIR] Created $clean (uid=$uid gid=$gid mode=" . sprintf('%04o', $mode) . ")\n";
        $stats{repairs_applied}++;
        return 1;
    }

    # Clear user immutable flag only if present on verified Data-volume dir.
    if (-e '/usr/bin/chflags') {
        my ($ls_out, undef) = run_bounded(5, '/bin/ls', '-ldO', $clean);
        if ($ls_out =~ /\buchg\b/) {
            run_bounded(5, '/usr/bin/chflags', 'nouchg', $clean);
            print "[REPAIR] Cleared uchg on $clean\n";
            $stats{repairs_applied}++;
        }
    }
    if (@st && ($st[4] != $uid || $st[5] != $gid)) {
        chown($uid, $gid, $clean);
        print "[REPAIR] Fixed chown $uid:$gid on $clean\n";
        $stats{repairs_applied}++;
    }
    if (@st && (($st[2] & 0777) != $mode)) {
        chmod($mode, $clean);
        print "[REPAIR] Fixed chmod " . sprintf('%04o', $mode) . " on $clean\n";
        $stats{repairs_applied}++;
    }
    return 1;
}

if ($^O ne 'darwin') {
    print "[INFO] Non-macOS host ($^O); run this script on the piano tablet via COM5.\n";
    exit 0;
}

print "piano Home.app / VFS / NECP Diagnostic & Safe Data Repair\n";
print "Mode: " . ($opt_repair ? 'REPAIR (Data-volume user dirs only)' : 'DRY-RUN (read-only)')
    . " | User: $opt_user (uid=$uid gid=$gid home=$home_dir)\n";

# 1. Kernel, Boot Args, VFS & Volume Group
print_section('1. KERNEL, VFS, MOUNT & VOLFS PROBE');
my ($uname_out) = run_bounded(5, '/usr/bin/uname', '-a');
print $uname_out;

my ($bargs_out) = run_bounded(5, '/usr/sbin/sysctl', 'kern.bootargs', 'kern.piano_bootargs');
print $bargs_out;

my ($ck_sb_out, $ck_sb_rc) = run_bounded(5, '/usr/sbin/sysctl', '-n', 'security.mac.piano_ck_sandbox_allow');
chomp $ck_sb_out;
if ($ck_sb_rc == 0 && $ck_sb_out =~ /\A(-?\d+)\z/) {
    $stats{piano_ck_sandbox_allow} = int($1);
    printf "[INFO] security.mac.piano_ck_sandbox_allow=%d\n", $stats{piano_ck_sandbox_allow};
} else {
    $stats{piano_ck_sandbox_allow} = -1;
    print "[INFO] security.mac.piano_ck_sandbox_allow=ABSENT (xnu_macf_homed_sandbox_m3.patch not active)\n";
}

my ($lsvfs_out) = run_bounded(5, '/usr/bin/lsvfs');
for my $line (split /\n/, $lsvfs_out) {
    if ($line =~ /\b(apfs|bindfs|nullfs|volfs|fdesc|devfs|Filesystem)\b/i) {
        print "$line\n";
    }
    $stats{kernel_nullfs_ok} = 1 if $line =~ /\bnullfs\b/;
}
print "[INFO] kernel nullfs registered=" . ($stats{kernel_nullfs_ok} ? 'YES' : 'NO') . "\n";

$stats{mount_nullfs_present} = (-x '/Library/Filesystems/nullfs.fs/Contents/Resources/mount_nullfs' || -x '/sbin/mount_nullfs') ? 1 : 0;
print "[INFO] userspace mount_nullfs binary=" . ($stats{mount_nullfs_present} ? 'PRESENT' : 'ABSENT') . "\n";

my ($mnt_out) = run_bounded(5, '/sbin/mount');
for my $line (split /\n/, $mnt_out) {
    print "$line\n" if $line =~ /\b(apfs|bindfs|nullfs|union|read-only)\b/;
}

my ($vg_out) = run_bounded($opt_timeout, '/usr/sbin/diskutil', 'apfs', 'listVolumeGroups');
print $vg_out;

# Read-only /.vol/<dev>/2 test
my @root_st = stat('/');
if (@root_st) {
    my $volfs_root = "/.vol/$root_st[0]/2";
    my $ok_volfs = (-e $volfs_root) ? 1 : 0;
    if (!$ok_volfs) {
        $stats{volfs_enoent} = 1;
        print "[WARN] Read-only probe $volfs_root FAILED ($!) -> CONFIG_VOLFS disabled or union volfs failed\n";
    } else {
        print "[PASS] Read-only probe $volfs_root succeeded\n";
    }
}

# 2. HomeKit & CloudKit Data Directories
print_section('2. HOMEKIT & WILLOWD CLOUDKIT DATA DIRECTORIES');
my @inspect_dirs = (
    "$home_dir/Library/HomeKit",
    "$home_dir/Library/Caches/com.apple.homed",
    "$home_dir/Library/Caches/CloudKit",
    "$home_dir/Library/Caches/CloudKit/com.apple.willowd",
);

for my $d (@inspect_dirs) {
    if (-d $d) {
        my ($ls_d) = run_bounded(5, '/bin/ls', '-ldO@e', $d);
        print $ls_d;
    } else {
        print "[MISS] $d (not found)\n";
    }
}

my $willowd_root = "$home_dir/Library/Caches/CloudKit/com.apple.willowd";
my @hash_dirs;
if (-d $willowd_root && opendir(my $dh, $willowd_root)) {
    while (my $entry = readdir($dh)) {
        next if $entry =~ /\A\.\.?\z/;
        my $sub = "$willowd_root/$entry";
        if (-d $sub && $entry =~ /\A[0-9a-f]{16,64}\z/i) {
            push @hash_dirs, $sub;
            my $fc = "$sub/FrameworkCaches/CloudKit";
            print "[HASH] $sub | FrameworkCaches/CloudKit=" . (-d $fc ? 'EXISTS' : 'MISSING') . "\n";
        }
    }
    closedir($dh);
}

# 3. Kernel Sandbox & Unified Logging Triage (Bounded 12s)
print_section('3. SANDBOX, HOMED, CLOUDD, SECD & NECP TELEMETRY');
my ($dmesg_out) = run_bounded(8, '/sbin/dmesg');
my $dmesg_shown = 0;
for my $line (split /\n/, $dmesg_out) {
    if ($line =~ /Sandbox:.*(?:homed|willowd|FrameworkCaches|cloudd|suggestd|donotdisturbd|findmydevice|listpids)/i) {
        print "$line\n" if $dmesg_shown++ < 30;
        $stats{sandbox_willowd_deny}  = 1 if $line =~ /Sandbox:\s*homed.*file-write-create.*com\.apple\.willowd.*FrameworkCaches\/CloudKit/;
        $stats{sandbox_listpids_deny} = 1 if $line =~ /Sandbox:\s*homed.*deny.*process-info-listpids/;
    }
}

my $pred = 'process == "homed" OR process == "cloudd" OR process == "secd" OR process == "nesessionmanager"';
my ($log_out) = run_bounded(
    12,
    '/usr/bin/log', 'show', '--last', '5m', '--style', 'compact', '--predicate', $pred
);
my @cloudkit_faults;
my @necp_lines;
for my $line (split /\n/, $log_out) {
    $stats{cloudkit_code_513}     = 1 if $line =~ /account info cache.*Code=513/i;
    $stats{opendir_invalid}       = 1 if $line =~ /CFOpenDirectory.*Connection invalid/i;
    $stats{cloudd_26275}          = 1 if $line =~ /cloudd.*-26275/;
    $stats{secd_ckks_4099}        = 1 if $line =~ /secd.*(?:4099|com\.apple\.cloudd)/;
    $stats{sandbox_listpids_deny} = 1 if $line =~ /Sandbox:\s*homed.*deny.*process-info-listpids/;
    if ($line =~ /(Code=513|account info cache|FrameworkCaches|willowd|HMDMainDriver|Connection invalid|No handles on account|Unable to fetch the local account|-26275|4099|Manatee|process-info-listpids)/i) {
        push @cloudkit_faults, $line;
    } elsif ($line =~ /(nesessionmanager|SIGNING_IDENTIFIER)/i) {
        push @necp_lines, $line;
    }
}
printf "[CloudKit / HomeKit / secd / listpids fault lines: %d]\n", scalar(@cloudkit_faults);
if (@cloudkit_faults) {
    my $s_idx = @cloudkit_faults > 30 ? (@cloudkit_faults - 30) : 0;
    print join("\n", @cloudkit_faults[$s_idx .. $#cloudkit_faults]) . "\n";
}
printf "[NECP / nesessionmanager lines: %d]\n", scalar(@necp_lines);
if (@necp_lines) {
    my $n_idx = @necp_lines > 10 ? (@necp_lines - 10) : 0;
    print join("\n", @necp_lines[$n_idx .. $#necp_lines]) . "\n";
}

# 4. Daemons & Local Network Discovery (NECP)
print_section('4. DAEMON LIVENESS & LOCAL NETWORK (NECP)');
my ($ps_out) = run_bounded(5, '/bin/ps', '-axo', 'pid=,uid=,args=');
for my $pline (split /\n/, $ps_out) {
    if ($pline =~ /(?:^|\s)\d+\s+\d+\s+.*(?:\/homed|\/cloudd|\/secd|\/ctkd|\/opendirectoryd|\/nesessionmanager|\/mDNSResponder)/) {
        print "$pline\n";
    }
}

my ($ifl_out) = run_bounded(5, '/sbin/ifconfig', '-l');
chomp $ifl_out;
print "interfaces: $ifl_out\n" if $ifl_out;
my ($en_if) = ($ifl_out =~ /\b(en0)\b/);
if (!defined $en_if) {
    for my $cand (split /\s+/, $ifl_out) {
        next unless $cand =~ /\Aen\d+\z/;
        my ($chk) = run_bounded(3, '/sbin/ifconfig', $cand);
        if ($chk =~ /status:\s*active/i || $chk =~ /\binet\s+/i) {
            $en_if = $cand;
            last;
        }
    }
}
$en_if ||= 'en0';
my ($en0_out) = run_bounded(5, '/sbin/ifconfig', $en_if);
print "[primary ifconfig $en_if]\n$en0_out";

my ($dnssd_out) = run_bounded(3, '/usr/bin/dns-sd', '-B', '_hap._tcp', 'local.');
print "[dns-sd _hap._tcp 3s probe]\n$dnssd_out";

# 5. Optional Safe Data-Volume Repair (NEVER touches System / Keychain / preboot)
print_section('5. SAFE DATA-VOLUME REPAIR ACTIONS');
safe_ensure_data_dir("$home_dir/Library/HomeKit", 0700);
safe_ensure_data_dir("$home_dir/Library/Caches/com.apple.homed", 0755);
safe_ensure_data_dir($willowd_root, 0755);
for my $hdir (@hash_dirs) {
    safe_ensure_data_dir("$hdir/FrameworkCaches", 0755);
    safe_ensure_data_dir("$hdir/FrameworkCaches/CloudKit", 0755);
}

if ($opt_repair && $opt_kickstart) {
    my ($ks_out, $ks_rc) = run_bounded(12, '/bin/launchctl', 'kickstart', '-k', "gui/$uid/com.apple.homed");
    print "[REPAIR] launchctl kickstart -k gui/$uid/com.apple.homed rc=$ks_rc\n$ks_out";
}

# 6. Triage Verdict Summary
print_section('6. VERDICT SUMMARY');
printf "sandbox_willowd_deny=%d sandbox_listpids_deny=%d cloudkit_code_513=%d opendir_invalid=%d cloudd_26275=%d\n",
    $stats{sandbox_willowd_deny}, $stats{sandbox_listpids_deny}, $stats{cloudkit_code_513}, $stats{opendir_invalid}, $stats{cloudd_26275};
printf "secd_ckks_4099=%d volfs_enoent=%d kernel_nullfs_ok=%d mount_nullfs_present=%d piano_ck_sandbox_allow=%d\n",
    $stats{secd_ckks_4099}, $stats{volfs_enoent}, $stats{kernel_nullfs_ok}, $stats{mount_nullfs_present}, $stats{piano_ck_sandbox_allow};
if ($stats{piano_ck_sandbox_allow} == 0) {
    print "[WARN] security.mac.piano_ck_sandbox_allow=0: M3 MACF filter is present but disabled at runtime.\n";
} elsif ($stats{piano_ck_sandbox_allow} < 0) {
    print "[INFO] security.mac.piano_ck_sandbox_allow absent: kernel lacks xnu_macf_homed_sandbox_m3.patch.\n";
}
if ($stats{sandbox_willowd_deny} || $stats{sandbox_listpids_deny} || $stats{cloudkit_code_513}) {
    print "[NOTE] Sandbox pre-filter / (O_CREAT | FWRITE) open rule in xnu_macf_homed_sandbox_m3.patch v2 clears\n";
    print "       willowd CloudKit writes and homed process-info-listpids denials without global permissive.\n";
}
exit 0;
