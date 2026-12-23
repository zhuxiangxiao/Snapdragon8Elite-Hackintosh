#!/usr/bin/perl
# fix_en0_plist.pl — r8 W3: remap PianoWifi MAC 02:00:00:00:00:01 to en0 in SystemConfiguration.
# Default --dry-run (no writes). --apply backs up both plists, then edits. --restore [DIR] reverts.
# Pure perl + /usr/bin/plutil (macOS) only; no CLT. COM5-safe: short output.
#   perl fix_en0_plist.pl [--dry-run|--apply|--restore [DIR]] [--mac aa:bb:..] [--ni F] [--prefs F] [--bakroot D]
use strict; use warnings;
use MIME::Base64 qw(encode_base64 decode_base64);
use File::Copy qw(copy);

my $SC = '/Library/Preferences/SystemConfiguration';
my %o = (mode => 'dry-run', mac => '02:00:00:00:00:01', ni => "$SC/NetworkInterfaces.plist",
         prefs => "$SC/preferences.plist", bakroot => $SC, restore => '');
while (@ARGV) {
    my $a = shift @ARGV;
    if    ($a eq '--dry-run') { $o{mode} = 'dry-run' }
    elsif ($a eq '--apply')   { $o{mode} = 'apply' }
    elsif ($a eq '--restore') { $o{mode} = 'restore'; $o{restore} = (@ARGV && $ARGV[0] !~ /^--/) ? shift @ARGV : '' }
    elsif ($a =~ /^--(mac|ni|prefs|bakroot)$/) { $o{$1} = shift @ARGV // die "missing value for $a\n" }
    else { die "usage: $0 [--dry-run|--apply|--restore [DIR]] [--mac M] [--ni F] [--prefs F] [--bakroot D]\n" }
}
my $PLUTIL = -x '/usr/bin/plutil' ? '/usr/bin/plutil' : '';
sub say { print "[en0] @_\n" }

# ---------- minimal XML plist parser / writer (order preserving) ----------
sub parse_plist {
    my ($xml) = @_;
    $xml =~ s/<!--.*?-->//gs;
    $xml =~ /<plist[^>]*>(.*)<\/plist>/s or die "not an XML plist\n";
    my $body = $1; my $pos = 0;
    my $v = _val(\$body, \$pos);
    return $v;
}
sub _ws { my ($s, $p) = @_; pos($$s) = $$p; $$s =~ /\G\s*/gc; $$p = pos($$s) }
sub _val {
    my ($s, $p) = @_; _ws($s, $p); pos($$s) = $$p;
    if ($$s =~ /\G<(dict|array)\s*\/>/gc) { $$p = pos($$s); return [$1, []] }
    if ($$s =~ /\G<(true|false)\s*\/>/gc) { $$p = pos($$s); return ['bool', $1] }
    if ($$s =~ /\G<(string|integer|real|date|data)\s*\/>/gc) { $$p = pos($$s); return ['s', $1, ''] }
    if ($$s =~ /\G<(string|integer|real|date|data)>(.*?)<\/\1>/gcs) { $$p = pos($$s); return ['s', $1, $2] }
    if ($$s =~ /\G<dict>/gc) {
        $$p = pos($$s); my @kv;
        while (1) {
            _ws($s, $p); pos($$s) = $$p;
            if ($$s =~ /\G<\/dict>/gc) { $$p = pos($$s); last }
            $$s =~ /\G<key>(.*?)<\/key>/gcs or die "bad dict at $$p\n";
            my $k = $1; $$p = pos($$s);
            push @kv, [$k, _val($s, $p)];
        }
        return ['dict', \@kv];
    }
    if ($$s =~ /\G<array>/gc) {
        $$p = pos($$s); my @a;
        while (1) {
            _ws($s, $p); pos($$s) = $$p;
            if ($$s =~ /\G<\/array>/gc) { $$p = pos($$s); last }
            push @a, _val($s, $p);
        }
        return ['array', \@a];
    }
    die "bad plist token at $$p: " . substr($$s, $$p, 40) . "\n";
}
sub write_plist {
    my ($v) = @_;
    return qq{<?xml version="1.0" encoding="UTF-8"?>\n<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n<plist version="1.0">\n}
         . _w($v, 0) . "</plist>\n";
}
sub _w {
    my ($v, $d) = @_; my $i = "\t" x $d; my $t = $v->[0];
    return "$i<$v->[1]/>\n" if $t eq 'bool';
    return "$i<$v->[1]>$v->[2]</$v->[1]>\n" if $t eq 's';
    if ($t eq 'dict') {
        return "$i<dict/>\n" unless @{$v->[1]};
        return "$i<dict>\n" . join('', map { "$i\t<key>$_->[0]</key>\n" . _w($_->[1], $d + 1) } @{$v->[1]}) . "$i</dict>\n";
    }
    return "$i<array/>\n" unless @{$v->[1]};
    return "$i<array>\n" . join('', map { _w($_, $d + 1) } @{$v->[1]}) . "$i</array>\n";
}
sub dget { my ($d, $k) = @_; return undef unless $d && $d->[0] eq 'dict'; for (@{$d->[1]}) { return $_->[1] if $_->[0] eq $k } undef }
sub sval { my ($d, $k) = @_; my $v = dget($d, $k); return ($v && $v->[0] eq 's') ? $v->[2] : undef }
sub dset { my ($d, $k, $nv) = @_; for (@{$d->[1]}) { if ($_->[0] eq $k) { $_->[1] = $nv; return } } push @{$d->[1]}, [$k, $nv] }

# ---------- I/O (binary plists via plutil) ----------
sub load {
    my ($f) = @_;
    open my $fh, '<', $f or die "cannot read $f: $!\n"; binmode $fh; local $/; my $raw = <$fh>; close $fh;
    my $bin = ($raw =~ /^bplist/) ? 1 : 0;
    if ($bin) {
        $PLUTIL or die "$f is binary and plutil is unavailable\n";
        open my $p, '-|', $PLUTIL, '-convert', 'xml1', '-o', '-', $f or die "plutil: $!\n";
        local $/; $raw = <$p>; close $p or die "plutil convert failed on $f\n";
    }
    return (parse_plist($raw), $bin);
}
sub store {
    my ($f, $v, $bin) = @_;
    my $tmp = "$f.piano-en0.tmp";
    open my $fh, '>', $tmp or die "cannot write $tmp: $!\n"; print $fh write_plist($v); close $fh;
    if ($PLUTIL) {
        system($PLUTIL, '-lint', '-s', $tmp) == 0 or do { unlink $tmp; die "plutil -lint FAILED on $tmp (original untouched)\n" };
        if ($bin) { system($PLUTIL, '-convert', 'binary1', $tmp) == 0 or die "plutil binary1 failed\n" }
    }
    rename $tmp, $f or die "rename $tmp: $!\n";
    chmod 0644, $f;
}
sub lint { my ($f) = @_; return 'skipped(no plutil)' unless $PLUTIL; return system($PLUTIL, '-lint', '-s', $f) == 0 ? 'OK' : 'FAIL' }

# ---------- restore ----------
if ($o{mode} eq 'restore') {
    my $dir = $o{restore};
    if (!$dir) { open my $l, '<', "$o{bakroot}/piano-en0-backup.latest" or die "no latest backup pointer\n"; chomp($dir = <$l>) }
    for my $pair (["$dir/NetworkInterfaces.plist", $o{ni}], ["$dir/preferences.plist", $o{prefs}]) {
        -f $pair->[0] or die "missing $pair->[0]\n";
    }
    for my $pair (["$dir/NetworkInterfaces.plist", $o{ni}], ["$dir/preferences.plist", $o{prefs}]) {
        copy($pair->[0], $pair->[1]) or die "restore $pair->[1]: $!\n"; chmod 0644, $pair->[1];
        say "restored $pair->[1] lint=" . lint($pair->[1]);
    }
    say 'RESTORE DONE; reboot (or killall configd) to take effect';
    exit 0;
}

# ---------- plan ----------
(my $hex = lc $o{mac}) =~ s/[^0-9a-f]//g;
length($hex) == 12 or die "bad --mac\n";
my $macb = pack('H*', $hex);
my ($ni, $nibin) = load($o{ni});
my ($pr, $prbin) = load($o{prefs});
my $ifs = dget($ni, 'Interfaces');
$ifs && $ifs->[0] eq 'array' or die "NetworkInterfaces.plist: no Interfaces array\n";

my ($target, $oldname, @keep, @dropped);
for my $e (@{$ifs->[1]}) {
    my $d = sval($e, 'IOMACAddress');
    my $m = defined $d ? decode_base64(join '', split /\s+/, $d) : '';
    if ($m eq $macb) { $target = $e; next }
    push @keep, $e;
}
$target or die "MAC $o{mac} not found in $o{ni}\n";
$oldname = sval($target, 'BSD Name') // '?';
my $oldunit = sval($target, 'IOInterfaceUnit') // '?';
my $oldpath = sval($target, 'IOPathMatch') // '';
say "target MAC $o{mac}: BSD Name=$oldname IOInterfaceUnit=$oldunit";
say "  IOPathMatch=$oldpath";
# Any other entry holding unit 0 / en0 (e.g. stale PianoNullEthernet 02:50:49:41:4e:01) must go.
my @final;
for my $e (@keep) {
    my $bn = sval($e, 'BSD Name') // ''; my $u = sval($e, 'IOInterfaceUnit') // '';
    my $type = sval($e, 'IOInterfaceType') // '';
    if ($bn eq 'en0' || ($u eq '0' && $bn =~ /^en/)) { push @dropped, $bn; say "  drop conflicting interface $bn (unit $u)"; next }
    push @final, $e;
}
my $newpath = $oldpath;
$newpath =~ s/\b\Q$oldname\E\b/en0/g if $oldname ne '?' && $oldname ne 'en0';
my $already = ($oldname eq 'en0' && $oldunit eq '0' && !@dropped);

# preferences.plist services
my $svcs = dget($pr, 'NetworkServices');
my (@svc_rename, @svc_drop);
if ($svcs && $svcs->[0] eq 'dict') {
    for my $kv (@{$svcs->[1]}) {
        my $if = dget($kv->[1], 'Interface');
        my $dn = sval($if, 'DeviceName') // '';
        my $ud = sval($kv->[1], 'UserDefinedName') // sval($if, 'UserDefinedName') // '';
        if ($dn eq $oldname && $oldname ne 'en0') { push @svc_rename, $kv->[0]; say "  service $kv->[0] ($ud) DeviceName $dn -> en0" }
        elsif (($dn eq 'en0' && $oldname ne 'en0') || grep { $_ eq $dn } @dropped) { push @svc_drop, $kv->[0]; say "  drop stale service $kv->[0] ($ud) DeviceName=$dn" }
    }
} else { say '  preferences.plist: no NetworkServices (nothing to drop)' }

if ($already && !@svc_rename && !@svc_drop) { say 'already en0/unit 0, nothing to do'; exit 0 }
say "plan: $oldname/unit$oldunit -> en0/unit0; IOPathMatch -> $newpath";
if ($o{mode} eq 'dry-run') { say 'DRY-RUN: no files written (use --apply)'; exit 0 }

# ---------- apply ----------
$> == 0 or warn "[en0] warning: not root, writes to $SC will likely fail\n";
my @t = localtime; my $ts = sprintf('%04d%02d%02d-%02d%02d%02d', $t[5] + 1900, $t[4] + 1, @t[3, 2, 1, 0]);
my $bak = "$o{bakroot}/piano-en0-backup-$ts";
mkdir $bak or die "mkdir $bak: $!\n";
copy($o{ni}, "$bak/NetworkInterfaces.plist") or die "backup ni: $!\n";
copy($o{prefs}, "$bak/preferences.plist") or die "backup prefs: $!\n";
-s "$bak/NetworkInterfaces.plist" == -s $o{ni} && -s "$bak/preferences.plist" == -s $o{prefs} or die "backup size mismatch\n";
open my $l, '>', "$o{bakroot}/piano-en0-backup.latest" or die; print $l "$bak\n"; close $l;
say "backup -> $bak";

dset($target, 'BSD Name', ['s', 'string', 'en0']);
dset($target, 'IOInterfaceUnit', ['s', 'integer', '0']);
dset($target, 'IOPathMatch', ['s', 'string', $newpath]) if $oldpath ne '';
$ifs->[1] = [$target, @final];
for my $kv (@{$svcs ? $svcs->[1] : []}) {
    next unless grep { $_ eq $kv->[0] } @svc_rename;
    my $if = dget($kv->[1], 'Interface'); dset($if, 'DeviceName', ['s', 'string', 'en0']);
}
if (@svc_drop) {
    my %drop = map { $_ => 1 } @svc_drop;
    my $purge; $purge = sub {
        my ($v) = @_;
        if ($v->[0] eq 'dict') { $v->[1] = [grep { !$drop{$_->[0]} } @{$v->[1]}]; $purge->($_->[1]) for @{$v->[1]} }
        elsif ($v->[0] eq 'array') { $v->[1] = [grep { !($_->[0] eq 's' && $drop{$_->[2]}) } @{$v->[1]}]; $purge->($_) for @{$v->[1]} }
    };
    $purge->($pr);   # NetworkServices, Sets/*/Network/Service, ServiceOrder
}
store($o{ni}, $ni, $nibin);
store($o{prefs}, $pr, $prbin);
say "wrote $o{ni} lint=" . lint($o{ni});
say "wrote $o{prefs} lint=" . lint($o{prefs});
say "APPLY DONE; reboot to take effect. revert: perl $0 --restore $bak";
