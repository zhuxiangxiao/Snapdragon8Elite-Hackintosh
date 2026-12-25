#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
r"""KB sync gate: the docs/kb invariants, checked mechanically.

1. Schema & uniqueness: docs/kb/versions.json and docs/kb/issues.json are valid
   JSON with schema == 1, no duplicate `tag` / `id`.
2. Git tag coverage & snapshot tree: every `v*` git tag is registered in
   versions.json; every registered entry (except the historical initial
   decoupling tag v0.5.0-monorepo-decoupled, which may carry `snapshot: null`)
   has a docs/kb/<snapshot>/ directory holding current-state.md, a state.json
   whose `tag` (or its `-rc` pre-release form — a snapshot recorded before the
   final tag was cut) and `snapshot` match the entry, and an issues/ directory.
   A repo without git tags (e.g. a non-git temp directory) skips the tag
   enumeration but still validates every versions.json entry.
3. Issues bidirectional integrity: every issues.json `path` exists, is a .md
   under docs/kb/<snapshot>/issues/ whose snapshot is registered, its filename
   starts with `<ID>-`, and its body declares the ID (the repo's three
   established forms: `# <ID>:`, `| ID | <ID> |` or `- **ID**: \`<ID>\``);
   no unregistered orphan .md under docs/kb/v*/issues/ (AppleDouble `._*`
   files skipped).
4. Live current-state.md freshness: docs/kb/current-state.md exists and
   mentions the last (most recently appended) versions.json tag.
5. state.json cross-ref: every ID listed in a snapshot state.json's
   cycle.resolved / cycle.in_progress is registered in issues.json.
6. README support matrix (readme-matrix): README.md, README.en.md and
   README.zh-TW.md each carry the hardware-support table under their
   language heading; every data row's status icon (✅ / 🔧 / ⏳) sequence
   must be non-empty and 100% identical across the three languages, so a
   missed translation row or a flipped icon fails the gate.
7. README release freshness (readme-release-freshness): README.md,
   README.en.md and README.zh-TW.md must each mention the latest
   (most recently appended) versions.json tag, so a release cannot ship
   with stale README upgrade/version references.

Exit 0 when all checks pass, 1 otherwise (each failure printed on its own
line). `--json` prints a single {"ok": ..., "problems": [...]} object.
Pure stdlib; no compilation, no network.
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

# The one historical entry allowed to carry no snapshot (predates the scheme).
NULL_SNAPSHOT_ALLOWED_TAG = 'v0.5.0-monorepo-decoupled'

# Check 6: the trilingual hardware-support matrix.
README_MATRIX_FILES = ('README.md', 'README.en.md', 'README.zh-TW.md')
README_MATRIX_HEADINGS = ('## 硬件支持与待办', '## Hardware Support & Roadmap',
                          '## 硬體支援與待辦')
README_MATRIX_ICONS = ('✅', '🔧', '⏳')
README_MATRIX_HEADERS = ('状态', 'Status', '狀態')


def _id_declared(body: str, issue_id: str) -> bool:
    """The three ID-declaration forms the repo's issue docs use."""
    esc = re.escape(issue_id)
    return (re.search(rf'^# {esc}:', body, re.M) is not None
            or re.search(rf'\| ID \| {esc} \|', body) is not None
            or re.search(rf'- \*\*ID\*\*: `{esc}`', body) is not None)


def _git_tags(repo: Path) -> list[str] | None:
    """The repo's v* tags, or None when the directory is not a git repo."""
    r = subprocess.run(['git', '-C', str(repo), 'tag', '-l', 'v*'],
                       capture_output=True, text=True)
    if r.returncode != 0:
        return None
    return sorted(t for t in r.stdout.splitlines() if t.startswith('v'))


def _readme_icon_rows(path: Path):
    """(rows, problems) for one README's hardware-support table.

    `rows` is the list of (icon, row-text) per data row under the language
    heading; problems collects missing-file / missing-heading / empty-table /
    iconless-row cases. The table ends at the first non-`|` line after rows
    started; header and separator rows are skipped.
    """
    if not path.is_file():
        return None, [f'{path.name}: missing']
    lines = path.read_text(errors='replace').splitlines()
    heading = next((i for i, line in enumerate(lines)
                    if line.strip() in README_MATRIX_HEADINGS), None)
    if heading is None:
        return None, [f'{path.name}: no hardware-support table heading']
    rows: list[tuple[str, str]] = []
    problems: list[str] = []
    for line in lines[heading + 1:]:
        s = line.strip()
        if not s.startswith('|'):
            if rows:
                break
            continue
        cells = [c.strip() for c in s.split('|')[1:-1]]
        if len(cells) < 2:
            continue
        if cells[1] in README_MATRIX_HEADERS:
            continue  # header row
        if all(set(c) <= set('-: ') and c for c in cells):
            continue  # separator row
        icon = next((ic for ic in README_MATRIX_ICONS if ic in cells[1]), None)
        if icon is None:
            icon = next((ic for ic in README_MATRIX_ICONS if ic in s), None)
        if icon is None:
            problems.append(f'{path.name}: support row has no status icon: {s[:60]}')
            continue
        rows.append((icon, s))
    if not rows:
        problems.append(f'{path.name}: hardware-support table has no data rows')
    return rows, problems


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--repo', default='.', help='repository root (default: cwd)')
    ap.add_argument('--json', action='store_true', help='print one JSON result object')
    args = ap.parse_args(argv)

    repo = Path(args.repo).resolve()
    kb = repo / 'docs/kb'
    problems: list[str] = []

    def load(path: Path, what: str):
        try:
            return json.loads(path.read_text())
        except FileNotFoundError:
            problems.append(f'{what} missing: {path.relative_to(repo) if path.is_relative_to(repo) else path}')
        except ValueError as e:
            problems.append(f'{what} is not valid JSON: {e}')
        return None

    versions_doc = load(kb / 'versions.json', 'versions.json')
    issues_doc = load(kb / 'issues.json', 'issues.json')

    # ---- Check 1: schema & uniqueness ----
    versions: list[dict] = []
    issues: list[dict] = []
    if versions_doc is not None:
        if versions_doc.get('schema') != 1:
            problems.append('versions.json: schema must be 1')
        versions = versions_doc.get('versions') or []
        seen = set()
        for v in versions:
            tag = v.get('tag')
            if tag in seen:
                problems.append(f'versions.json: duplicate tag {tag}')
            seen.add(tag)
    if issues_doc is not None:
        if issues_doc.get('schema') != 1:
            problems.append('issues.json: schema must be 1')
        issues = issues_doc.get('issues') or []
        seen = set()
        for i in issues:
            if i.get('id') in seen:
                problems.append(f'issues.json: duplicate id {i.get("id")}')
            seen.add(i.get('id'))

    registered_tags = {v.get('tag') for v in versions}
    registered_ids = {i.get('id') for i in issues}
    registered_paths = {i.get('path') for i in issues}
    registered_snapshots = {v.get('snapshot') for v in versions if v.get('snapshot')}

    # ---- Check 2: git tag coverage & snapshot tree ----
    tags = _git_tags(repo)
    if tags is None:
        pass  # not a git repo (or git unavailable): validate the entries only
    elif not tags:
        pass  # no v* tags yet: validate the entries only
    else:
        for tag in tags:
            if tag not in registered_tags:
                problems.append(f'git tag {tag} is not registered in docs/kb/versions.json')
    state_cache: dict[str, dict] = {}
    for v in versions:
        tag, snapshot = v.get('tag'), v.get('snapshot')
        if snapshot is None:
            if tag != NULL_SNAPSHOT_ALLOWED_TAG:
                problems.append(f'versions.json {tag}: snapshot is null (only {NULL_SNAPSHOT_ALLOWED_TAG} may omit it)')
            continue
        snap_dir = kb / snapshot
        if not snap_dir.is_dir():
            problems.append(f'versions.json {tag}: snapshot directory missing: docs/kb/{snapshot}')
            continue
        if not (snap_dir / 'current-state.md').is_file():
            problems.append(f'snapshot docs/kb/{snapshot}: current-state.md missing')
        state_path = snap_dir / 'state.json'
        if not state_path.is_file():
            problems.append(f'snapshot docs/kb/{snapshot}: state.json missing')
        else:
            state = load(state_path, f'docs/kb/{snapshot}/state.json')
            if state is not None:
                state_cache[snapshot] = state
                st = state.get('tag')
                if st != tag and st != f'{tag}-rc':
                    problems.append(f'docs/kb/{snapshot}/state.json: tag {st!r} does not match versions.json {tag!r}')
                if state.get('snapshot') != snapshot:
                    problems.append(f'docs/kb/{snapshot}/state.json: snapshot {state.get("snapshot")!r} != {snapshot!r}')
        if not (snap_dir / 'issues').is_dir():
            problems.append(f'snapshot docs/kb/{snapshot}: issues/ directory missing')

    # ---- Check 3: issues bidirectional integrity ----
    for i in issues:
        issue_id, path = i.get('id'), i.get('path')
        snapshot = i.get('snapshot')
        if not issue_id or not path:
            problems.append(f'issues.json: entry missing id/path: {i}')
            continue
        if snapshot not in registered_snapshots:
            problems.append(f'issue {issue_id}: snapshot {snapshot!r} is not registered in versions.json')
            continue
        prefix = f'docs/kb/{snapshot}/issues/'
        if not str(path).startswith(prefix):
            problems.append(f'issue {issue_id}: path {path} is not under {prefix}')
            continue
        fpath = repo / path
        if not fpath.is_file():
            problems.append(f'issue {issue_id}: path does not exist: {path}')
            continue
        if not Path(path).name.startswith(f'{issue_id}-'):
            problems.append(f'issue {issue_id}: filename {Path(path).name} does not start with {issue_id}-')
            continue
        if not _id_declared(fpath.read_text(errors='replace'), issue_id):
            problems.append(f'issue {issue_id}: {path} does not declare its ID')
    orphans = []
    for p in sorted(kb.glob('v*/issues/*/*.md')):
        if p.name.startswith('._'):
            continue
        rel = p.relative_to(repo).as_posix()
        if rel not in registered_paths:
            orphans.append(rel)
    for rel in orphans:
        problems.append(f'orphan issue doc not registered in issues.json: {rel}')

    # ---- Check 4: live current-state.md freshness ----
    live = kb / 'current-state.md'
    if versions:
        last_tag = versions[-1].get('tag')
        if not live.is_file():
            problems.append('live docs/kb/current-state.md missing')
        elif last_tag and last_tag not in live.read_text(errors='replace'):
            problems.append(f'live docs/kb/current-state.md does not mention {last_tag} (stale after the release)')

    # ---- Check 5: state.json cycle cross-ref ----
    for snapshot, state in state_cache.items():
        cycle = state.get('cycle') or {}
        for key in ('resolved', 'in_progress'):
            for issue_id in cycle.get(key) or []:
                if issue_id not in registered_ids:
                    problems.append(f'docs/kb/{snapshot}/state.json: cycle.{key} references unregistered issue {issue_id}')

    # ---- Check 6: trilingual README support-matrix alignment ----
    matrix_rows: dict[str, list | None] = {}
    for name in README_MATRIX_FILES:
        rows, probs = _readme_icon_rows(repo / name)
        matrix_rows[name] = rows
        problems.extend(probs)
    base_name = README_MATRIX_FILES[0]
    base_rows = matrix_rows[base_name]
    if base_rows:
        for name in README_MATRIX_FILES[1:]:
            rows = matrix_rows[name]
            if rows is None:
                continue
            if len(rows) != len(base_rows):
                problems.append(f'readme-matrix: {name} has {len(rows)} support rows '
                                f'but {base_name} has {len(base_rows)}')
                continue
            for idx, ((b_icon, b_row), (r_icon, r_row)) in enumerate(
                    zip(base_rows, rows), 1):
                if b_icon != r_icon:
                    problems.append(f'readme-matrix: row {idx} icon mismatch — '
                                    f'{base_name} has {b_icon} ({b_row[:60]}), '
                                    f'{name} has {r_icon} ({r_row[:60]})')
                    break

    # ---- Check 7: README release freshness ----
    if versions:
        last_tag = versions[-1].get('tag')
        if last_tag:
            for name in README_MATRIX_FILES:
                rpath = repo / name
                if rpath.is_file() and last_tag not in rpath.read_text(errors='replace'):
                    problems.append(f'readme-freshness: {name} does not mention latest release {last_tag}')

    if args.json:
        print(json.dumps({'ok': not problems, 'problems': problems}, indent=2))
    else:
        for p in problems:
            print(f'check-kb-sync: {p}')
        if not problems:
            print(f'check-kb-sync: OK ({len(versions)} versions, {len(issues)} issues'
                  f'{f", {len(tags)} git tags" if tags else ""})')
    return 1 if problems else 0


if __name__ == '__main__':
    raise SystemExit(main())