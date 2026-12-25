"""check-kb-sync.py: the real repo passes; every negative invariant fails loudly."""
from __future__ import annotations

import importlib.util
import io
import json
import shutil
import subprocess
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CHECK_KB_SYNC = ROOT / 'tools' / 'check-kb-sync.py'


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


check_kb_sync = load_module('check_kb_sync_under_test', CHECK_KB_SYNC)


class CheckKbSyncRealRepoTests(unittest.TestCase):
    def test_real_repo_passes(self):
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = check_kb_sync.main(['--repo', str(ROOT)])
        self.assertEqual(rc, 0, buf.getvalue())

    def test_json_mode_reports_ok(self):
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = check_kb_sync.main(['--repo', str(ROOT), '--json'])
        self.assertEqual(rc, 0, buf.getvalue())
        self.assertTrue(json.loads(buf.getvalue())['ok'])


class CheckKbSyncNegativeTests(unittest.TestCase):
    """A minimal git repo + KB skeleton, mutated one invariant at a time."""

    SNAPSHOT = 'v0.7.2.1-20261224'
    TAG = 'v0.7.2.1'

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='kb-sync-test-')
        self.addCleanup(self.tmp.cleanup)
        self.repo = Path(self.tmp.name)
        self.git('init', '-q')
        self.git('commit', '-q', '--allow-empty', '-m', 'base')
        self.write('docs/kb/versions.json', {
            'schema': 1, 'updated': '2026-12-24',
            'versions': [{'tag': self.TAG, 'date': '2026-12-24',
                          'summary': 'skeleton', 'snapshot': self.SNAPSHOT}],
        })
        self.write('docs/kb/issues.json', {'schema': 1, 'updated': '2026-12-24', 'issues': []})
        self.snap = self.repo / 'docs/kb' / self.SNAPSHOT
        (self.snap / 'issues' / 'build').mkdir(parents=True)
        (self.snap / 'state.json').write_text(json.dumps({
            'schema': 1, 'tag': self.TAG, 'snapshot': self.SNAPSHOT,
            'cycle': {'resolved': [], 'in_progress': []}}))
        (self.snap / 'current-state.md').write_text(f'# {self.TAG} skeleton\n')
        (self.repo / 'docs/kb/current-state.md').write_text(f'# live\n{self.TAG}\n')
        # Check 6 needs the trilingual README matrices to exist and align.
        for name, heading, header in (
                ('README.md', '## 硬件支持与待办', '子系统 / 功能 | 状态 | 说明'),
                ('README.en.md', '## Hardware Support & Roadmap',
                 'Subsystem / Feature | Status | Notes'),
                ('README.zh-TW.md', '## 硬體支援與待辦', '子系統 / 功能 | 狀態 | 說明')):
            (self.repo / name).write_text(
                f'# x ({self.TAG})\n\n{heading}\n\n| {header} |\n| --- | :---: | --- |\n'
                f'| **A** | ✅ | a |\n| **B** | 🔧 | b |\n')
        self.git('add', '-A')
        self.git('commit', '-q', '-m', 'kb skeleton')

    def git(self, *args):
        r = subprocess.run(['git', '-C', str(self.repo),
                            '-c', 'user.email=kb@test', '-c', 'user.name=kb', *args],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)

    def write(self, rel, obj):
        p = self.repo / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(json.dumps(obj, indent=2) + '\n')

    def read_doc(self, rel):
        return json.loads((self.repo / rel).read_text())

    def run_check(self):
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = check_kb_sync.main(['--repo', str(self.repo)])
        return rc, buf.getvalue()

    def assert_fails(self, needle):
        rc, out = self.run_check()
        self.assertEqual(rc, 1, out)
        self.assertIn(needle, out)

    def test_unregistered_tag_fails(self):
        self.git('tag', 'v0.7.3-rc1')
        self.assert_fails('v0.7.3-rc1')

    def test_missing_snapshot_dir_fails(self):
        shutil.rmtree(self.snap)
        self.assert_fails(f'snapshot directory missing: docs/kb/{self.SNAPSHOT}')

    def test_missing_state_json_fails(self):
        (self.snap / 'state.json').unlink()
        self.assert_fails('state.json missing')

    def test_state_tag_mismatch_fails(self):
        p = self.snap / 'state.json'
        p.write_text(json.dumps({'schema': 1, 'tag': 'v0.9.9', 'snapshot': self.SNAPSHOT}))
        self.assert_fails('does not match versions.json')

    def test_rc_form_tag_is_accepted(self):
        p = self.snap / 'state.json'
        p.write_text(json.dumps({'schema': 1, 'tag': f'{self.TAG}-rc', 'snapshot': self.SNAPSHOT}))
        rc, out = self.run_check()
        self.assertEqual(rc, 0, out)

    def test_orphan_issue_doc_fails(self):
        orphan = self.snap / 'issues' / 'build' / 'ORPHAN-001-some-doc.md'
        orphan.write_text('# ORPHAN-001: x\n\n| ID | ORPHAN-001 |\n')
        self.assert_fails('orphan issue doc not registered')

    def test_appledouble_files_are_skipped(self):
        (self.snap / 'issues' / 'build' / '._ORPHAN-001-some-doc.md').write_text('junk')
        rc, out = self.run_check()
        self.assertEqual(rc, 0, out)

    def test_broken_path_fails(self):
        self.write('docs/kb/issues.json', {
            'schema': 1, 'updated': '2026-12-24',
            'issues': [{'id': 'BUILD-009', 'domain': 'build', 'title': 't',
                        'status': 'resolved', 'snapshot': self.SNAPSHOT,
                        'path': f'docs/kb/{self.SNAPSHOT}/issues/build/nope.md'}]})
        self.assert_fails('path does not exist')

    def test_missing_id_declaration_fails(self):
        p = self.snap / 'issues' / 'build' / 'BUILD-009-doc.md'
        # No H1 `<ID>:`, no `| ID | <ID> |` row, no `- **ID**: `<ID>`` bullet.
        p.write_text('# Some unrelated title\n\nno ID declaration anywhere\n')
        self.write('docs/kb/issues.json', {
            'schema': 1, 'updated': '2026-12-24',
            'issues': [{'id': 'BUILD-009', 'domain': 'build', 'title': 't',
                        'status': 'resolved', 'snapshot': self.SNAPSHOT,
                        'path': f'docs/kb/{self.SNAPSHOT}/issues/build/BUILD-009-doc.md'}]})
        self.assert_fails('does not declare its ID')

    def test_wrong_snapshot_in_issue_fails(self):
        self.write('docs/kb/issues.json', {
            'schema': 1, 'updated': '2026-12-24',
            'issues': [{'id': 'BUILD-009', 'domain': 'build', 'title': 't',
                        'status': 'resolved', 'snapshot': 'v9.9.9-20260101',
                        'path': f'docs/kb/{self.SNAPSHOT}/issues/build/BUILD-009-doc.md'}]})
        self.assert_fails('not registered in versions.json')

    def test_stale_live_current_state_fails(self):
        (self.repo / 'docs/kb/current-state.md').write_text('# live\nolder state only\n')
        self.assert_fails(f'does not mention {self.TAG}')

    def test_cycle_unregistered_id_fails(self):
        p = self.snap / 'state.json'
        p.write_text(json.dumps({'schema': 1, 'tag': self.TAG, 'snapshot': self.SNAPSHOT,
                                 'cycle': {'resolved': ['GHOST-009'], 'in_progress': []}}))
        self.assert_fails('cycle.resolved references unregistered issue GHOST-009')

    def test_null_snapshot_only_allowed_for_decoupled_tag(self):
        self.write('docs/kb/versions.json', {
            'schema': 1, 'updated': '2026-12-24',
            'versions': [{'tag': 'v0.5.0-monorepo-decoupled', 'date': '2026-12-20',
                          'summary': 's', 'snapshot': None},
                         {'tag': 'v0.7.9', 'date': '2026-12-24', 'summary': 's', 'snapshot': None}]})
        rc, out = self.run_check()
        self.assertEqual(rc, 1)
        self.assertIn('v0.7.9', out)

    def test_readme_matrix_drift_fails(self):
        # A missing row in one language, then a flipped icon — both against
        # the pristine skeleton text.
        en = self.repo / 'README.en.md'
        full = en.read_text()
        en.write_text(full.replace('| **B** | 🔧 | b |\n', ''))
        self.assert_fails('readme-matrix')
        en.write_text(full.replace('| **A** | ✅ | a |', '| **A** | ⏳ | a |'))
        self.assert_fails('icon mismatch')

    def test_stale_readme_release_tag_fails(self):
        for name in ('README.md', 'README.en.md', 'README.zh-TW.md'):
            p = self.repo / name
            orig = p.read_text()
            p.write_text(orig.replace(self.TAG, 'v0.7.0'))
            self.assert_fails(f'readme-freshness: {name} does not mention latest release {self.TAG}')
            p.write_text(orig)

    def test_duplicate_ids_fail(self):
        self.write('docs/kb/issues.json', {
            'schema': 1, 'updated': '2026-12-24',
            'issues': [{'id': 'BUILD-009', 'domain': 'build', 'title': 'a', 'status': 'resolved',
                        'snapshot': self.SNAPSHOT, 'path': 'docs/kb/x/y/BUILD-009-a.md'},
                       {'id': 'BUILD-009', 'domain': 'build', 'title': 'b', 'status': 'resolved',
                        'snapshot': self.SNAPSHOT, 'path': 'docs/kb/x/y/BUILD-009-b.md'}]})
        self.assert_fails('duplicate id BUILD-009')


if __name__ == '__main__':
    unittest.main()