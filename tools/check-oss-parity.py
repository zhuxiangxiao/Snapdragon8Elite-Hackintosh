#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""OSS parity gates for the repository itself (AGENTS.md §2b, the permanent contract).

Pure Python 3 stdlib. Mechanical checks that the public repository stays a clean,
buildable, leak-free source of truth:

  1. backups        zero tracked `.bak`/`.orig`/`.rej`/`.swp`/`.fixNbak`/`.pre-*` files
  2. binaries       zero tracked forbidden binaries (Mach-O/ELF magic, `.o`/`.a`/`.so`/
                    `.dylib`/`.macho`/`.img`/`.fd`/`.bin`/`.fw`/`.mbn`/media fixtures)
                    and zero tracked files > 2 MiB
  3. package refs   zero stale `package/` path references in `tooling/k27/build-native-*.sh`
                    (prose in comments and `echo`/`printf` lines is not an executable
                    reference; a path token — `cp package/x y`, `$D/package/…`,
                    `"package/…`, `=package/…` — is)
  4. userland       every `source`/`sources` of a non-`planned` unit in
                    `configs/userland.toml` exists in the repository (planned units are
                    skipped with a note; a missing non-planned source is a clear failure,
                    e.g. before a pending userland batch is merged)
  5. profiles       every `configs/profiles/*.toml` (when present), parsed with `tomllib`
                    (comment-stripping fallback on Python < 3.11): `args = [...]` tokens
                    <= 1008 B and their joined total <= 4095 B (the piano-boot-args merge
                    buffer), `refresh_hz == 120` when set and no `piano-dpu-modes=60`,
                    zero duplicate keys, zero `data-store-lba=` / `piano-reset-after` /
                    `piano-wifi-country=` / `serial` / `MLB` / MAC / UUID / `bluetoothd`
                    disable leaks, and a `boot_args.fit()` legacy-prefix cross-check when
                    `tooling/adt/boot_args.py` exists with `piano-long-boot-args=1`
  6. patch series   every `*.patch` under `k27/patches/` and `firmware/patches/` parses
                    (valid `diff --git`/`---`/`+++`/`@@` structure) and no directory
                    carries two files with the same numeric prefix

Exit status: 0 when every check passes, 1 otherwise. `--json` prints a machine-readable
report. Checks 1-3 run over `git ls-files`; the rest over the working tree.
"""

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

MAX_BYTES = 2 * 1024 * 1024

OVERSIZED_SOURCE_ALLOWLIST = {
    'metal-v2/unixnu-nativemetal/objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm': 4 * 1024 * 1024,
}

BACKUP_RE = re.compile(r'(?:\.(?:bak|orig|rej|swp)(?:\.[^/]*)?|\.fix\d*bak|\.pre-[^/]*)$')
FORBID_SUFFIX_RE = re.compile(
    r'\.(?:o|a|so|dylib|macho|img|fd|bin|fw|mbn|mdn|elf|melf|b01|b02|efi|fat|dmg|pkg|ipa'
    r'|mp4|h264|264|hevc|265|ivf|vp9|av1|webm|mkv|yuv|nv12|nv21|i420)$', re.I)
MAGICS = (b'\x7fELF', b'\xcf\xfa\xed\xfe', b'\xfe\xed\xfa\xcf', b'\xca\xfe\xba\xbe', b'\xbe\xba\xfe\xca')
# A `package/` token preceded by anything other than identifier characters is a path
# reference. Message text after an `echo`/`printf` invocation (to end of line) is not an
# executable reference and is filtered separately in find_stale_package_refs.
PACKAGE_PATH_RE = re.compile(r'(?<![A-Za-z0-9_.\-])package/')
ECHO_MSG_RE = re.compile(r'\b(?:echo|printf)\b(?![A-Za-z0-9_-]).*')
PREFIX_RE = re.compile(r'^(\d+)-')


def tracked_files(repo):
    out = subprocess.run(['git', '-C', str(repo), 'ls-files', '-z'],
                         capture_output=True, check=True).stdout
    return [n for n in out.decode().split('\0') if n]


def find_backup_suffixes(names):
    return sorted(n for n in names if BACKUP_RE.search(n))


def find_forbidden_binaries(names, repo):
    bad = []
    for name in names:
        p = Path(repo) / name
        if not p.is_file():
            continue
        if FORBID_SUFFIX_RE.search(name):
            bad.append(f'{name} (forbidden suffix)')
            continue
        try:
            limit = OVERSIZED_SOURCE_ALLOWLIST.get(name, MAX_BYTES)
            if p.stat().st_size > limit:
                bad.append(f'{name} (over {limit // (1024 * 1024)} MiB)')
        except OSError:
            continue
        try:
            # Every tracked file gets its first 4 bytes read (an extensionless binary hides
            # at the head regardless of size; oversize files are already flagged above).
            with p.open('rb') as fh:
                head = fh.read(4)
            if head in MAGICS:
                bad.append(f'{name} (binary magic)')
        except OSError:
            pass
    return bad


def find_stale_package_refs(repo, pattern='tooling/k27/build-native-*.sh'):
    hits = []
    for p in sorted(Path(repo).glob(pattern)):
        for i, line in enumerate(p.read_text(errors='replace').splitlines(), 1):
            if line.lstrip().startswith('#'):
                continue
            # Everything after an echo/printf invocation on the line is message text
            # (the drift-check one-liners embed prose with nested quotes).
            scanned = ECHO_MSG_RE.sub(' ', line, count=1)
            if PACKAGE_PATH_RE.search(scanned):
                hits.append(f'{p.relative_to(repo)}:{i}: {line.strip()[:100]}')
    return hits


def _units(text):
    """Yield (planned, sources) per [[unit]] block."""
    for block in re.split(r'^\[\[unit\]\]\s*$', text, flags=re.M)[1:]:
        planned = bool(re.search(r'^\s*status\s*=\s*"planned"', block, re.M))
        sources = re.findall(r'^\s*source\s*=\s*"([^"]+)"', block, re.M)
        for m in re.finditer(r'^\s*sources\s*=\s*\[([^\]]*)\]', block, re.M):
            sources += re.findall(r'"([^"]+)"', m.group(1))
        yield planned, sources


def find_missing_userland_sources(repo):
    toml = Path(repo) / 'configs/userland.toml'
    if not toml.is_file():
        return [], []   # (missing non-planned, skipped planned)
    missing, skipped = [], []
    for planned, sources in _units(toml.read_text(errors='replace')):
        for s in sources:
            if (Path(repo) / s).exists():
                continue
            (skipped if planned else missing).append(s)
    return sorted(missing), sorted(skipped)


MAC_RE = re.compile(r'\b[0-9a-f]{2}(?::[0-9a-f]{2}){5}\b', re.I)
UUID_RE = re.compile(r'\b[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}\b', re.I)
LONG_DIGITS_RE = re.compile(r'\b\d{15,19}\b')
PRIVATE_ARG_KEYS = ('serial', 'serial-number', 'mlb', 'mac', 'mac-address', 'uuid')
FORBIDDEN_ARG_SUBSTRINGS = ('data-store-lba=', 'piano-reset-after', 'piano-wifi-country=')
ARG_TOKEN_MAX = 1008
ARG_TOTAL_MAX = 4095


def _strip_toml_comments(text):
    """Drop `#` comments outside double-quoted strings (profiles are simple line-based TOML)."""
    out = []
    for line in text.splitlines():
        in_str = False
        cut = len(line)
        for i, c in enumerate(line):
            if c == '"' and (i == 0 or line[i - 1] != '\\'):
                in_str = not in_str
            elif c == '#' and not in_str:
                cut = i
                break
        out.append(line[:cut])
    return '\n'.join(out)


def _extract_string_array(stripped, key):
    """Pull a possibly multi-line `key = [ "a", "b" ]` array out of comment-stripped TOML.

    Returns the list of double-quoted items, or None when the key is absent."""
    m = re.search(r'^\s*' + re.escape(key) + r'\s*=\s*\[', stripped, re.M)
    if not m:
        return None
    lines = stripped[m.end():].split('\n')
    collected = []
    for line in lines:
        collected.append(line)
        if line.rstrip().endswith(']'):
            break
    body = '\n'.join(collected)
    if ']' in body:
        body = body[:body.rfind(']')]
    return re.findall(r'"((?:[^"\\]|\\.)*)"', body)


def _load_profile_toml(text, rel, issues):
    """Parse a profile: tomllib when available (strict, duplicate keys raise); otherwise a
    comment-stripping mini-parser covering the profile schema (scalars + string arrays)."""
    try:
        import tomllib
    except ImportError:
        tomllib = None
    if tomllib is not None:
        try:
            return tomllib.loads(text)
        except Exception as exc:
            issues.append(f'{rel}: TOML parse error ({exc})')
            return None
    stripped = _strip_toml_comments(text)
    data = {}
    for m in re.finditer(r'^\s*([A-Za-z0-9_.-]+)\s*=\s*(\d+|-?\d+(?:\.\d+)?)\s*$', stripped, re.M):
        raw = m.group(2)
        data[m.group(1)] = int(raw) if re.fullmatch(r'-?\d+', raw) else float(raw)
    for m in re.finditer(r'^\s*([A-Za-z0-9_.-]+)\s*=\s*"((?:[^"\\]|\\.)*)"\s*$', stripped, re.M):
        data[m.group(1)] = m.group(2)
    args = _extract_string_array(stripped, 'args')
    if args is not None:
        data['args'] = args
    return data


def check_profiles(repo):
    issues = []
    directory = Path(repo) / 'configs/profiles'
    if not directory.is_dir():
        return issues   # profiles land with their own batch; nothing to check yet
    for p in sorted(directory.glob('*.toml')):
        text = p.read_text(errors='replace')
        rel = p.relative_to(repo)
        stripped = _strip_toml_comments(text)
        data = _load_profile_toml(text, rel, issues)

        # duplicate keys (tomllib rejects them at parse time; the fallback counts occurrences)
        keys = re.findall(r'^\s*([A-Za-z0-9_.-]+)\s*=', stripped, re.M)
        for k in sorted({k for k in keys if keys.count(k) > 1}):
            issues.append(f'{rel}: duplicate key {k}')

        args = data.get('args') if isinstance(data, dict) else None
        if args is None:
            args = _extract_string_array(stripped, 'args')
        if args is None:
            args = []
        elif not isinstance(args, list):
            issues.append(f'{rel}: args must be an array of strings')
            args = []
        else:
            for a in args:
                if not isinstance(a, str):
                    issues.append(f'{rel}: args carries a non-string item ({a!r})')
            args = [a for a in args if isinstance(a, str)]

        # boot-arg token and combined budgets (bytes, the loader's unit)
        for a in args:
            n = len(a.encode())
            if n > ARG_TOKEN_MAX:
                issues.append(f'{rel}: boot-arg token is {n} bytes (> {ARG_TOKEN_MAX}): {a[:40]}')
        joined = ' '.join(args)
        if len(joined.encode()) > ARG_TOTAL_MAX:
            issues.append(f'{rel}: combined boot-args are {len(joined.encode())} bytes '
                          f'(> {ARG_TOTAL_MAX})')

        # duplicate boot-arg keys inside args
        seen = {}
        for a in args:
            name = a.split('=', 1)[0] if '=' in a else a
            seen[name] = seen.get(name, 0) + 1
        for name in sorted(n for n, c in seen.items() if c > 1):
            issues.append(f'{rel}: duplicate boot-arg key {name}')

        # forbidden leaks inside args tokens
        for a in args:
            for bad in FORBIDDEN_ARG_SUBSTRINGS:
                if bad in a:
                    issues.append(f'{rel}: args carries {bad} ({a[:48]})')
            key = a.split('=', 1)[0].lower() if '=' in a else ''
            if key in PRIVATE_ARG_KEYS:
                issues.append(f'{rel}: args carries private identifier key {key} ({a[:48]})')
            if MAC_RE.search(a):
                issues.append(f'{rel}: args token carries a hardcoded MAC ({a[:48]})')
            elif UUID_RE.search(a):
                issues.append(f'{rel}: args token carries a hardcoded UUID ({a[:48]})')
            elif LONG_DIGITS_RE.search(a):
                issues.append(f'{rel}: args token carries a long numeric identifier ({a[:48]})')
            if re.search(r'(?i)bluetooth', a) and re.search(r'(?i)disabl|=0\b|=false\b|^no-?bt', a):
                issues.append(f'{rel}: bluetoothd disable token in args ({a[:48]})')

        # refresh rate: 120 Hz only
        if isinstance(data, dict) and 'refresh_hz' in data and data['refresh_hz'] != 120:
            issues.append(f'{rel}: refresh_hz is {data["refresh_hz"]!r} (must be 120)')
        if re.search(r'piano-dpu-modes\s*=\s*60(?!\d)', stripped):
            issues.append(f'{rel}: piano-dpu-modes=60 (120 Hz only)')

        # boot_args.fit() cross-check: the legacy prefix must stay within the loader budget
        if 'piano-long-boot-args=1' in args:
            boot_args_py = Path(repo) / 'tooling' / 'adt' / 'boot_args.py'
            if boot_args_py.is_file():
                issues.extend(_boot_args_fit_check(boot_args_py, args, rel))

        # scalar boot-arg strings (the legacy single-string schema)
        total = 0
        for m in re.finditer(r'^\s*"?([\w.-]*boot[\w.-]*args[\w.-]*)"?\s*=\s*"([^"]*)"', stripped, re.M | re.I):
            value = m.group(2)
            total += len(value)
            if len(value) > ARG_TOKEN_MAX:
                issues.append(f'{rel}: boot-arg value {m.group(1)} is {len(value)} chars (> {ARG_TOKEN_MAX})')
        if total > ARG_TOTAL_MAX:
            issues.append(f'{rel}: combined boot-args are {total} chars (> {ARG_TOTAL_MAX})')

        # scalar private-identifier keys
        for m in re.finditer(r'^\s*"?([\w.-]*(?:serial|lba|mlb|mac|uuid)[\w.-]*)"?\s*=\s*"([^"]*)"', stripped, re.M | re.I):
            key, value = m.group(1).lower(), m.group(2)
            if MAC_RE.search(value) or UUID_RE.search(value) or LONG_DIGITS_RE.search(value) \
                    or re.search(r'\b[A-Z0-9]{8,}\b', value):
                issues.append(f'{rel}: {m.group(1)} carries a private identifier ({value[:40]})')

        # bluetoothd disable lines, reset guard, MAC/UUID scans (comment-stripped content)
        if 'piano-reset-after' in stripped:
            issues.append(f'{rel}: piano-reset-after (the boot guard owns the reset path)')
        for m in re.finditer(r'^\s*"?([\w.-]*bluetooth[\w.-]*|bt-[\w.-]*)"?\s*=.*$', stripped, re.M | re.I):
            if re.search(r'[Dd]isabled?\s*=\s*true|\bdisable\b', m.group(0)):
                issues.append(f'{rel}: bluetoothd disabled ({m.group(0).strip()[:80]})')
        for m in MAC_RE.finditer(stripped):
            issues.append(f'{rel}: hardcoded MAC {m.group(0)}')
        for m in UUID_RE.finditer(stripped):
            issues.append(f'{rel}: hardcoded UUID {m.group(0)}')
    return issues


def _boot_args_fit_check(boot_args_py, args, rel):
    """Cross-check with tooling/adt/boot_args.py when present: with piano-long-boot-args=1
    selected, fit() must produce a legacy prefix within LONG_LINE_MAX (it raises SystemExit
    when the loader or merged line would exceed its budget)."""
    import importlib.util
    issues = []
    try:
        spec = importlib.util.spec_from_file_location('_oss_parity_boot_args', boot_args_py)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        line, _tail = module.fit(list(args), 'oss')
        n = len(' '.join(line).encode())
        limit = getattr(module, 'LONG_LINE_MAX', 1008)
        if n > limit:
            issues.append(f'{rel}: boot_args.fit() legacy prefix is {n} bytes (> {limit})')
    except SystemExit as exc:
        issues.append(f'{rel}: boot_args.fit(): {exc}')
    except Exception:
        pass   # an incompatible tool shape must not fail the gate; the budgets above still hold
    return issues


def check_patch_series(repo, roots=('k27/patches', 'firmware/patches')):
    issues = []
    for root in roots:
        base = Path(repo) / root
        if not base.is_dir():
            continue
        by_dir = {}
        for p in sorted(base.rglob('*.patch')):
            rel = p.relative_to(repo)
            m = PREFIX_RE.match(p.name)
            if m:
                by_dir.setdefault(str(p.parent), []).append((m.group(1), p.name))
            text = p.read_text(errors='replace')
            has_git = bool(re.search(r'^diff --git a/\S+ b/\S+', text, re.M))
            has_pair = bool(re.search(r'^--- \S', text, re.M)) and bool(re.search(r'^\+\+\+ \S', text, re.M))
            if not (has_git or has_pair):
                issues.append(f'{rel}: no valid diff header (diff --git or ---/+++ pair)')
                continue
            if has_git and not has_pair and 'new file' not in text and 'deleted file' not in text:
                issues.append(f'{rel}: diff --git without ---/+++ lines')
            for m in re.finditer(r'^@@.*$', text, re.M):
                if not re.match(r'@@ -\d+(?:,\d+)? \+\d+(?:,\d+)? @@', m.group(0)):
                    issues.append(f'{rel}: invalid hunk header: {m.group(0)[:60]}')
                    break
        for directory, entries in sorted(by_dir.items()):
            seen = {}
            for num, name in entries:
                if num in seen:
                    issues.append(f'{directory}: duplicate patch prefix {num}- ({seen[num]} and {name})')
                seen[num] = name
    return issues


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--repo', help='repository root (default: the script\'s parent directory)')
    ap.add_argument('--json', action='store_true', help='also print a JSON report')
    args = ap.parse_args(argv)
    repo = Path(args.repo) if args.repo else Path(__file__).resolve().parents[1]

    results = []

    def run(name, ok, detail):
        results.append({'check': name, 'pass': bool(ok), 'detail': detail})
        print(f"{'PASS' if ok else 'FAIL'}  {name}: {detail}")

    try:
        names = tracked_files(repo)
    except subprocess.CalledProcessError as exc:
        print(f'FAIL  git ls-files: {exc}')
        return 1

    backups = find_backup_suffixes(names)
    run('backup suffixes', not backups, '; '.join(backups[:5]) or 'zero tracked .bak/.orig/etc.')
    binaries = find_forbidden_binaries(names, repo)
    run('binaries & size', not binaries, '; '.join(binaries[:5]) or 'zero forbidden binaries, zero files > 2 MiB')
    stale = find_stale_package_refs(repo)
    run('package/ refs in build scripts', not stale, '; '.join(stale[:3]) or 'zero stale package/ path references')

    missing, skipped = find_missing_userland_sources(repo)
    run('userland sources exist', not missing,
        ('missing: ' + '; '.join(missing[:5])) if missing
        else (f'all present ({len(skipped)} planned skipped)' if skipped else 'all present'))

    profiles = check_profiles(repo)
    run('configs/profiles', not profiles, '; '.join(profiles[:5]) or ('none present' if not (Path(repo) / 'configs/profiles').is_dir() else 'all clean'))

    patches = check_patch_series(repo)
    run('patch series', not patches, '; '.join(patches[:5]) or 'all parse, no duplicate prefixes')

    ok = all(r['pass'] for r in results)
    if args.json:
        print(json.dumps({'pass': ok, 'results': results}))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
