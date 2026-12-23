#!/usr/bin/perl
# SPDX-License-Identifier: BSD-2-Clause-Patent
#
# tablet_nonsep_octagon_probe.pl — Zero-CLT live macOS 27.3 probe for Non-SEP /
# SoftAKS / Octagon / iServices / HomeKit state on piano (SM8750).
# Uses only stock macOS binaries (/usr/bin/perl, sysctl, ioreg, nvram, otctl,
# launchctl, log, /usr/bin/osascript -l JavaScript). Never triggers CLT stubs.

use strict;
use warnings;
use POSIX qw(:sys_wait_h);

my $TIMEOUT_SEC = 12;

sub exec_timed {
    my ($timeout, @cmd) = @_;
    my $pid = open(my $fh, '-|');
    if (!defined $pid) {
        return (-1, "pipe/fork failed: $!\n");
    }
    if ($pid == 0) {
        open(STDERR, '>&', \*STDOUT);
        exec(@cmd) or do {
            print "exec($cmd[0]) failed: $!\n";
            POSIX::_exit(127);
        };
    }

    my $buf = '';
    my $timed_out = 0;
    eval {
        local $SIG{ALRM} = sub { die "__TIMEOUT__\n"; };
        alarm($timeout);
        while (defined(my $line = <$fh>)) {
            $buf .= $line;
        }
        alarm(0);
    };
    if ($@) {
        alarm(0);
        if ($@ eq "__TIMEOUT__\n") {
            $timed_out = 1;
            kill('TERM', $pid);
            select(undef, undef, undef, 0.2);
            kill('KILL', $pid);
        } else {
            kill('KILL', $pid);
        }
    }
    close($fh);
    my $rc = $?;
    if ($timed_out) {
        $buf .= "\n[TIMED OUT after ${timeout}s: @cmd]\n";
        return (124, $buf);
    }
    return ($rc >> 8, $buf);
}

sub section {
    my ($title) = @_;
    print "\n=== $title ===\n";
}

sub print_cmd {
    my ($label, $timeout, @cmd) = @_;
    my ($rc, $out) = exec_timed($timeout, @cmd);
    print "--- $label (rc=$rc) ---\n";
    print $out if defined $out && length($out);
    if ($out !~ /\n\z/) {
        print "\n";
    }
    return ($rc, $out);
}

# Console user UID for user-domain launchctl checks when executed as root over COM5
my $console_uid = $<;
if ($console_uid == 0 && -e '/dev/console') {
    my @st = stat('/dev/console');
    $console_uid = $st[4] if defined $st[4] && $st[4] >= 500;
}
$console_uid = 501 if $console_uid == 0;

section('1. SYSCTL KERNEL & STANDIN STATE');
for my $key (
    'kern.hv_vmm_present',
    'hw.model',
    'hw.target',
    'machdep.piano_aks_auth',
    'machdep.piano_fairplay_diag',
    'security.mac.piano_ck_sandbox_allow',
) {
    print_cmd("sysctl $key", $TIMEOUT_SEC, '/usr/sbin/sysctl', $key);
}

section('2. IOREGISTRY KEYSTORE / SEP / PLATFORM / CHOSEN / PRODUCT');
print_cmd('AppleKeyStore', $TIMEOUT_SEC, '/usr/sbin/ioreg', '-r', '-c', 'AppleKeyStore', '-d', '2');
print_cmd('AppleSEPManager', $TIMEOUT_SEC, '/usr/sbin/ioreg', '-r', '-c', 'AppleSEPManager', '-d', '2');
print_cmd('IOPlatformExpertDevice', $TIMEOUT_SEC, '/usr/sbin/ioreg', '-rd1', '-c', 'IOPlatformExpertDevice');
print_cmd('IODeviceTree:/chosen', $TIMEOUT_SEC, '/usr/sbin/ioreg', '-r', '-p', 'IODeviceTree', '-n', 'chosen', '-l', '-d', '1');
print_cmd('IODeviceTree:/product', $TIMEOUT_SEC, '/usr/sbin/ioreg', '-r', '-p', 'IODeviceTree', '-n', 'product', '-l', '-d', '1');

section('3. NVRAM APPLE PLATFORM IDENTITY (4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14)');
print_cmd('NVRAM MLB', $TIMEOUT_SEC, '/usr/sbin/nvram', '4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:MLB');
print_cmd('NVRAM ROM', $TIMEOUT_SEC, '/usr/sbin/nvram', '4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:ROM');

section('4. OCTAGON (OTCTL) & LAUNCHD DAEMON HEALTH');
my @otctl_candidates = (
    '/usr/bin/otctl',
    '/usr/local/bin/otctl',
    '/usr/libexec/otctl',
    '/System/Library/PrivateFrameworks/OctagonTrust.framework/Versions/A/Resources/otctl',
);
my ($otctl_path) = grep { -x $_ } @otctl_candidates;
if (defined $otctl_path) {
    print_cmd("otctl status ($otctl_path)", $TIMEOUT_SEC, $otctl_path, 'status');
} else {
    print "--- otctl status ---\notctl not present (checked standard macOS paths)\n";
}

my @service_specs = (
    ['system/com.apple.akd'],
    ['system/com.apple.apsd'],
    ['system/com.apple.adid'],
    ["user/$console_uid/com.apple.secd"],
    ["user/$console_uid/com.apple.TrustedPeersHelper"],
    ["gui/$console_uid/com.apple.identityservicesd", "user/$console_uid/com.apple.identityservicesd.desktop.auth"],
    ["gui/$console_uid/com.apple.homed", "user/$console_uid/com.apple.homed"],
    ["user/$console_uid/com.apple.ctkd"],
);
sub query_launchd_service {
    my ($svc) = @_;
    my ($rc, $out) = exec_timed($TIMEOUT_SEC, '/bin/launchctl', 'print', $svc);
    my $state = 'unknown';
    if ($out =~ /^\s*state\s*=\s*(.+)$/m) {
        $state = $1;
    } elsif ($out =~ /Could not find service/i) {
        $state = 'not-found';
    }
    my $pid = '-';
    $pid = $1 if $out =~ /^\s*pid\s*=\s*(\d+)/m;
    return ($svc, $rc, $state, $pid);
}
for my $spec (@service_specs) {
    my ($svc, $rc, $state, $pid) = query_launchd_service($spec->[0]);
    if (($rc != 0 || $state eq 'not-found') && defined $spec->[1]) {
        ($svc, $rc, $state, $pid) = query_launchd_service($spec->[1]);
    }
    print "launchctl $svc -> rc=$rc state=$state pid=$pid\n";
}
print_cmd('launchctl list setoken/ctkd/secd/homed', $TIMEOUT_SEC,
          '/bin/sh', '-c', '/bin/launchctl list | /usr/bin/egrep "setoken|ctkd|secd|akd|apsd|identityservicesd|homed" || true');

section('5. RECENT NON-SEP DAEMON & KERNEL APPLEKEYSTORE LOGS (3m)');
my $daemon_pred =
    '(process == "secd" OR process == "TrustedPeersHelper" OR process == "akd" OR ' .
    'process == "apsd" OR process == "identityservicesd" OR process == "homed" OR ' .
    'process == "com.apple.setoken" OR process == "ctkd" OR ' .
    'eventMessage CONTAINS "DeviceIdentity" OR eventMessage CONTAINS "Anisette" OR ' .
    'eventMessage CONTAINS "AKSError" OR eventMessage CONTAINS "sepk:" OR ' .
    'eventMessage CONTAINS "oskc2") AND NOT ' .
    '(process == "ctkd" AND eventMessage CONTAINS "externalizedContext on LAContext")';
my ($lrc, $lout) = exec_timed($TIMEOUT_SEC, '/usr/bin/log', 'show', '--last', '3m',
                              '--style', 'compact', '--predicate', $daemon_pred);
my @llines = split(/\n/, $lout);
if (@llines > 120) {
    @llines = @llines[-120 .. -1];
    print "[truncated to last 120 lines]\n";
}
print "--- daemon logs (rc=$lrc, lines=" . scalar(@llines) . ") ---\n";
print join("\n", @llines) . "\n";

my ($krc, $kout) = exec_timed($TIMEOUT_SEC, '/usr/bin/log', 'show', '--last', '3m',
                              '--style', 'compact', '--predicate',
                              'process == "kernel" AND eventMessage CONTAINS "AppleKeyStore["');
my @klines = split(/\n/, $kout);
if (@klines > 60) {
    @klines = @klines[-60 .. -1];
}
print "--- kernel AppleKeyStore logs (rc=$krc, lines=" . scalar(@klines) . ") ---\n";
print join("\n", @klines) . "\n";

my ($drc, $dout) = exec_timed($TIMEOUT_SEC, '/sbin/dmesg');
my @aks_dmesg = grep { /AppleKeyStore\[/ } split(/\r?\n/, defined($dout) ? $dout : '');
my $aks_total = scalar(@aks_dmesg);
if (@aks_dmesg > 40) {
    @aks_dmesg = @aks_dmesg[-40 .. -1];
}
print "--- dmesg AppleKeyStore[ lines (rc=$drc, total=$aks_total, shown=" . scalar(@aks_dmesg) . ") ---\n";
print join("\n", @aks_dmesg) . "\n" if @aks_dmesg;

section('6. NON-DESTRUCTIVE P-256 SECKEY / KEYCHAIN PROBE (JXA Security.framework)');
my $js_path = "/tmp/piano_nonsep_p256_probe_$$.js";
my $js_code = <<'JXA';
ObjC.import("Foundation");
ObjC.import("Security");

function isNilOrUndef(x) {
    if (x === undefined || x === null) return true;
    try {
        if (typeof x.isNil === "function" && x.isNil()) return true;
    } catch (e) {}
    return false;
}

function refToObj(x) {
    if (x === undefined || x === null) return null;
    try {
        if (typeof x.isNil === "function") {
            return x.isNil() ? null : x;
        }
    } catch (e) {}
    try {
        var o = ObjC.castRefToObject(x);
        if (o === undefined || o === null) return null;
        if (typeof o.isNil === "function" && o.isNil()) return null;
        return o;
    } catch (e) {
        return null;
    }
}

function isNullSecRef(r) {
    return refToObj(r) === null;
}

function cfToObj(x) {
    return refToObj(x);
}

function secConst(symName, fallbackStr) {
    try {
        var raw = $[symName];
        var obj = cfToObj(raw);
        if (obj !== null) return obj;
    } catch (e) {}
    return $(fallbackStr);
}

function setKV(dict, val, key, label) {
    if (isNilOrUndef(val) || isNilOrUndef(key)) {
        throw new Error("nil " + label + " (val=" + String(val) + ", key=" + String(key) + ")");
    }
    dict.setObjectForKey(val, key);
}

function errDesc(errRef) {
    if (!errRef) return "none";
    var eo = refToObj(errRef[0]);
    if (eo === null) return "none";
    try {
        if (eo.description !== undefined) return ObjC.unwrap(eo.description);
    } catch (e) {}
    return String(eo);
}

function makeTagData(str) {
    return $.NSString.stringWithString(str).dataUsingEncoding($.NSUTF8StringEncoding);
}

function cleanupTag(tagData) {
    try {
        if (isNilOrUndef(tagData)) return;
        var q = $.NSMutableDictionary.alloc.init;
        setKV(q, secConst("kSecClassKey", "keys"), secConst("kSecClass", "class"), "cleanup.class");
        setKV(q, tagData, secConst("kSecAttrApplicationTag", "atag"), "cleanup.tag");
        $.SecItemDelete(q);
    } catch (e) {}
}

function runProbe(label, useSepToken, permanent) {
    var result = { label: label, sepToken: useSepToken, permanent: permanent };
    var tagData = null;
    try {
        var tagStr = "com.piano.probe.nonsep." + label + "." + $.NSProcessInfo.processInfo.processIdentifier;
        tagData = makeTagData(tagStr);
        cleanupTag(tagData);

        var attrs = $.NSMutableDictionary.alloc.init;
        setKV(attrs, secConst("kSecAttrKeyTypeECSECPrimeRandom", "73"), secConst("kSecAttrKeyType", "type"), "kSecAttrKeyType");
        setKV(attrs, $(256), secConst("kSecAttrKeySizeInBits", "bsiz"), "kSecAttrKeySizeInBits");
        setKV(attrs, $(label), secConst("kSecAttrLabel", "labl"), "kSecAttrLabel");
        if (useSepToken) {
            setKV(attrs, secConst("kSecAttrTokenIDSecureEnclave", "com.apple.setoken"), secConst("kSecAttrTokenID", "tkid"), "kSecAttrTokenID");
        }
        var privAttrs = $.NSMutableDictionary.alloc.init;
        setKV(privAttrs, $(permanent ? true : false), secConst("kSecAttrIsPermanent", "perm"), "kSecAttrIsPermanent");
        setKV(privAttrs, tagData, secConst("kSecAttrApplicationTag", "atag"), "kSecAttrApplicationTag");
        setKV(attrs, privAttrs, secConst("kSecPrivateKeyAttrs", "private"), "kSecPrivateKeyAttrs");

        var errRef = Ref();
        var privKey = $.SecKeyCreateRandomKey(attrs, errRef);
        if (isNullSecRef(privKey)) {
            result.create = "FAIL: " + errDesc(errRef);
            return JSON.stringify(result);
        }
        result.create = "PASS";

        var pubKey = null;
        try {
            pubKey = $.SecKeyCopyPublicKey(privKey);
            result.copyPub = !isNullSecRef(pubKey) ? "PASS" : "FAIL";
        } catch (e) {
            result.copyPub = "FAIL: " + String(e);
        }

        var sigAlg = $.kSecKeyAlgorithmECDSASignatureMessageX962SHA256;
        if (isNilOrUndef(sigAlg)) {
            sigAlg = $("algid:sign:ECDSA:message-X962:SHA256");
        }
        var payload = makeTagData("piano-m3-probe-digest");
        var sigErr = Ref();
        var sig = $.SecKeyCreateSignature(privKey, sigAlg, payload, sigErr);
        if (!isNullSecRef(sig)) {
            var sigObj = cfToObj(sig);
            var sigLen = -1;
            try {
                if (sigObj && sigObj.length !== undefined) sigLen = Number(sigObj.length);
            } catch (e) {}
            result.sign = sigLen >= 0 ? ("PASS(bytes=" + sigLen + ")") : "PASS";
            if (!isNullSecRef(pubKey)) {
                var verErr = Ref();
                var v = $.SecKeyVerifySignature(pubKey, sigAlg, payload, sig, verErr);
                result.verify = v ? "PASS" : ("FAIL: " + errDesc(verErr));
            }
        } else {
            result.sign = "FAIL: " + errDesc(sigErr);
        }

        if (!isNullSecRef(pubKey)) {
            try {
                var ecdhAlg = $.kSecKeyAlgorithmECDHKeyExchangeStandard;
                if (isNilOrUndef(ecdhAlg)) {
                    ecdhAlg = $("algid:keyExchange:ECDH:standard");
                }
                var ecdhParams = $.NSMutableDictionary.alloc.init;
                var ecdhErr = Ref();
                var shared = $.SecKeyCopyKeyExchangeResult(privKey, ecdhAlg, pubKey, ecdhParams, ecdhErr);
                if (!isNullSecRef(shared)) {
                    var shObj = cfToObj(shared);
                    var shLen = -1;
                    try {
                        if (shObj && shObj.length !== undefined) shLen = Number(shObj.length);
                    } catch (e) {}
                    result.ecdh = shLen >= 0 ? ("PASS(bytes=" + shLen + ")") : "PASS";
                } else {
                    result.ecdh = "FAIL: " + errDesc(ecdhErr);
                }
            } catch (e) {
                result.ecdh = "FAIL: " + String(e);
            }
        }

        if (permanent) {
            var q = $.NSMutableDictionary.alloc.init;
            setKV(q, secConst("kSecClassKey", "keys"), secConst("kSecClass", "class"), "match.class");
            setKV(q, tagData, secConst("kSecAttrApplicationTag", "atag"), "match.tag");
            setKV(q, $(true), secConst("kSecReturnRef", "r_Ref"), "match.returnRef");
            var outRef = Ref();
            var st = $.SecItemCopyMatching(q, outRef);
            result.secItemCopyMatching = (st === 0) ? "PASS" : ("FAIL(status=" + st + ")");
        }
    } catch (e) {
        result.exception = String(e);
    } finally {
        if (permanent && tagData !== null) {
            cleanupTag(tagData);
        }
    }
    return JSON.stringify(result);
}

var out = [];
out.push(runProbe("sw_ephem", false, false));
out.push(runProbe("sw_perm_keychain", false, true));
out.push(runProbe("sepk_softaks", true, false));
out.join("\n");
JXA

if (open(my $jsfh, '>', $js_path)) {
    print $jsfh $js_code;
    close($jsfh);
    print_cmd('osascript JXA P-256 probe', $TIMEOUT_SEC, '/usr/bin/osascript', '-l', 'JavaScript', $js_path);
    unlink($js_path);
} else {
    print "Failed to write $js_path: $!\n";
}

print "\n=== PROBE COMPLETE ===\n";
exit 0;
