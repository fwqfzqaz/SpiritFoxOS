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

    def test_aggregate_only_propagates_failed_result(self):
        self.runner.args.aggregate_only = True
        self.runner.evidence.write_result('integration.example', kind='integration',
                                          passed=False, exit_code=23)
        self.assertEqual(self.execute(''), 1)
        self.assertEqual(self.read('release-evidence.json')['failed'], ['integration.example'])
        self.report.assert_not_called()


if __name__ == '__main__':
    unittest.main()
