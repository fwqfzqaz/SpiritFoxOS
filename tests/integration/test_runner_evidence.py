"""Run a one-case manifest in an isolated workspace and inspect its evidence."""
import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))


class RunnerEvidence(unittest.TestCase):
    def setUp(self):
        location = self.enterContext(tempfile.TemporaryDirectory(dir=ROOT / '.cache'))
        self.root = Path(location)
        self.build = self.root / 'build'
        self.build.mkdir()
        self.enterContext(patch.dict(os.environ, PYTHONIOENCODING='cp1252', PYTHONUTF8='0'))
        spec = importlib.util.spec_from_file_location('case_runner', ROOT / 'tools/test.py')
        self.runner = importlib.util.module_from_spec(spec)
        with patch.object(sys, 'argv', ['test.py', '--skip-build']):
            spec.loader.exec_module(self.runner)
        self.runner.ROOT = self.root
        self.enterContext(patch.object(self.runner.evidence, 'RESULTS', self.build / 'results'))
        self.enterContext(patch.object(self.runner.flake, 'active_entries', return_value=[]))
        self.enterContext(patch.object(self.runner.flake, 'overdue_entries', return_value=[]))
        self.enterContext(patch.object(self.runner.flake, 'record'))
        self.report = self.enterContext(patch.object(self.runner.release_report, 'build_report',
                                                     return_value={'detail': 'complete'}))
        self.child = self.root / 'child.py'
        case = {'name': 'integration.example', 'kind': 'integration', 'script': str(self.child)}
        self.runner.load_manifest = lambda: {'groups': {'host': [], 'integration': [case], 'qemu': []}}

    def execute(self, source):
        self.child.write_text(source, encoding='utf-8')
        sink = io.BytesIO()
        with io.TextIOWrapper(sink, encoding='cp1252') as stream, contextlib.redirect_stdout(stream):
            return self.runner.main()

    def read(self, name):
        return json.loads((self.build / name).read_text(encoding='utf-8'))

    def test_long_log_and_unicode_do_not_fail_a_passing_case(self):
        self.assertEqual(self.execute("print('前一行\\n' * 70 + '验收完成')"), 0)
        log = (self.build / 'results/integration.example.log').read_text(encoding='utf-8')
        self.assertEqual(log.count('前一行'), 70)
        self.assertIn('验收完成', log)
        self.assertTrue(self.read('test-results.json')['passed'])
        self.report.assert_called_once()

    def test_failed_case_keeps_original_status_without_release_artifacts(self):
        self.report.side_effect = FileNotFoundError('no release artifact')
        (self.build / 'test-results.json').write_text('{"passed": true}', encoding='utf-8')
        self.assertEqual(self.execute("raise SystemExit(17)"), 1)
        self.report.assert_not_called()
        report = self.read('test-results.json')
        self.assertFalse(report['passed'])
        self.assertFalse(report['evidence_complete'])
        evidence = self.read('release-evidence.json')
        self.assertEqual(evidence['failed'], ['integration.example'])
        self.assertEqual(evidence['results']['integration.example']['exit_code'], 17)

    def test_missing_case_evidence_cannot_pass(self):
        with patch.object(self.runner.evidence, 'load_all', return_value={}):
            self.assertEqual(self.execute("print('ok')"), 1)
        self.report.assert_not_called()
        self.assertEqual(self.read('release-evidence.json')['missing'], ['integration.example'])
        self.assertFalse(self.read('test-results.json')['passed'])

    def test_missing_release_detail_invalidates_a_stale_pass(self):
        self.report.side_effect = FileNotFoundError('missing detail')
        (self.build / 'test-results.json').write_text('{"passed": true}', encoding='utf-8')
        with self.assertRaisesRegex(FileNotFoundError, 'missing detail'):
            self.execute("print('ok')")
        self.assertFalse(self.read('test-results.json')['passed'])
        self.assertEqual(self.read('release-evidence.json')['summary']['passed'], 1)

    def test_guest_matrix_requires_distinct_boots_and_matching_total(self):
        results = self.build / 'results'
        results.mkdir(exist_ok=True)
        name = 'qemu_example'
        record = results / (name + '.json')
        log = results / (name + '.log')
        row = {'name': name, 'kind': 'qemu', 'passed': True, 'exit_code': 0,
               'log': 'build/results/' + log.name}
        record.write_text(json.dumps(row))
        boots = ['Persistence VM: case-legacy', 'Persistence VM: case-modern',
                 'Persistence VM: bootstrap']
        marker = 'EXAMPLE QEMU PASS: 3 boots; complete'

        def count():
            return self.runner.release_report.matrix_boots(
                results, name, 'EXAMPLE', ('case',), ('bootstrap',))

        good = '\n'.join([*boots, marker])
        log.write_text(good)
        self.assertEqual(count(), 3)
        for invalid in (good.replace(boots[1], boots[0]), good.replace(boots[2], ''),
                        good.replace('3 boots', '2 boots'), good.replace(marker, ''),
                        good + '\n' + marker, good + '\n' + boots[0]):
            log.write_text(invalid)
            with self.assertRaises(ValueError):
                count()
        log.write_text(good)
        for field, value in (('passed', False), ('kind', 'host'), ('name', 'other'),
                             ('exit_code', 1), ('exit_code', False), ('log', 'other.log')):
            record.write_text(json.dumps({**row, field: value}))
            with self.assertRaises(ValueError):
                count()

    def only_script(self, name, kind, group):
        case = {'name': name, 'kind': kind, 'group': group, 'script': str(self.child)}
        groups = {k: [case] if k == kind else [] for k in ('host', 'integration', 'qemu')}
        self.runner.load_manifest = lambda: {'groups': groups}

    def test_only_optional_doom_devices_exit_77_skips(self):
        doom = 'qemu_doom_test'
        for name, kind, group, code, status in (
            (doom, 'qemu', 'devices', 77, 'skipped'),
            (doom, 'qemu', 'devices', 0, 'passed'),
            (doom, 'qemu', 'devices', 1, 'failed'),
            (doom, 'qemu', 'system', 77, 'failed'),
            (doom, 'integration', None, 77, 'failed'),
            ('qemu_other', 'qemu', 'devices', 77, 'failed'),
        ):
            with self.subTest(name=name, kind=kind, group=group, code=code):
                self.only_script(name, kind, group)
                self.assertEqual(self.execute(f'raise SystemExit({code})'), int(status == 'failed'))
                release = self.read('release-evidence.json')
                row, summary = release['results'][name], release['summary']
                self.assertEqual(row['exit_code'], code)
                self.assertIs(row['passed'], status == 'passed')
                self.assertEqual(summary['cases'][name]['status'], status)
                self.assertEqual(summary['passed'], int(status == 'passed'))
                self.assertIs(release['coverage_complete'], status == 'passed')

    def test_active_quarantine_is_visible_without_passing(self):
        name = 'integration.example'
        self.runner.flake.active_entries.return_value = [
            {'case': name, 'owner': 'team', 'due': '2099-01-01', 'reason': 'fixture'}]
        with patch.object(self.runner, 'run_script') as run:
            self.execute('')
            run.assert_not_called()
        release = self.read('release-evidence.json')
        self.assertIsNone(release['results'][name]['exit_code'])
        self.assertIs(release['results'][name]['passed'], False)
        self.assertEqual(release['summary']['quarantined_cases'], [name])
        self.assertEqual(release['summary']['passed'], 0)
        self.assertIs(release['coverage_complete'], False)
        self.assertIs(self.read('test-results.json')['passed'], False)
        self.report.assert_not_called()

    def test_reject_unknown_filter_and_duplicate_manifest_entry_before_launch(self):
        with patch.object(self.runner, 'run_script') as run, contextlib.redirect_stderr(io.StringIO()):
            self.runner.args.only = ['integration.example', 'integration.typo']
            self.assertEqual(self.execute(''), 1)
            self.runner.args.only = None
            manifest = self.runner.load_manifest()
            cases = manifest['groups']['integration']
            cases.append(dict(cases[0]))
            self.runner.load_manifest = lambda: manifest
            self.assertEqual(self.execute(''), 1)
            run.assert_not_called()

    def test_aggregate_rejects_ambiguous_status_fields(self):
        self.runner.args.aggregate_only = True
        ev = self.runner.evidence
        name = 'integration.example'
        path = ev.result_path(name)
        row = ev.write_result(name, kind='integration', passed=True)
        for change in ({'exit_code': False}, {'passed': 1}, {'evidence': []},
                       {'evidence': {'skipped': True, 'quarantined': True}}):
            with self.subTest(change=change):
                path.write_text(json.dumps({**row, **change}), encoding='utf-8')
                self.assertEqual(self.execute(''), 1)
        path.write_text('{"passed": false, ' + json.dumps(row)[1:], encoding='utf-8')
        self.assertEqual(self.execute(''), 1)

    def test_aggregate_rejects_filename_alias_and_unexpected_member(self):
        self.runner.args.aggregate_only = True
        ev = self.runner.evidence
        name = 'integration.example'
        ev.write_result(name, kind='integration', passed=True)
        self.assertEqual(self.execute(''), 0)
        path, alias = ev.result_path(name), ev.result_path('alias')
        path.rename(alias)  # Only the filename changes; the row still claims the expected name.
        self.assertEqual(self.execute(''), 1)
        alias.rename(path)
        ev.write_result('extra', kind='integration', passed=True)
        self.assertEqual(self.execute(''), 1)
        self.assertEqual(self.read('release-evidence.json')['unexpected'], ['extra'])

    def test_aggregate_requires_manifest_kind_and_group(self):
        self.runner.args.aggregate_only = True
        for kind, group, other_kind, other_group in (
            ('integration', None, 'host', None), ('qemu', 'devices', 'qemu', 'baseline'),
        ):
            with self.subTest(kind=kind, group=group):
                self.only_script('same_case', kind, group)
                for actual_kind, actual_group, rc in ((kind, group, 0), (other_kind, other_group, 1)):
                    self.runner.evidence.write_result('same_case', kind=actual_kind, group=actual_group,
                                                      passed=True)
                    self.assertEqual(self.execute(''), rc)

    def test_aggregate_only_propagates_failed_result(self):
        self.runner.args.aggregate_only = True
        self.runner.evidence.write_result('integration.example', kind='integration',
                                          passed=False, exit_code=23)
        self.assertEqual(self.execute(''), 1)
        self.assertEqual(self.read('release-evidence.json')['failed'], ['integration.example'])
        self.report.assert_not_called()


if __name__ == '__main__':
    unittest.main()
