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


class CurrentFilesystemReleaseGates(unittest.TestCase):
    """Synthetic runner records only. No guest, compiler, or live build directory."""

    @staticmethod
    def source_logs():
        # Expected producer output, deliberately independent of the report's gate definitions.
        transport = ('Namespace Root-transport tests passed: 48065 assertions; semantic status/sender '
                     'separation, full nonce, callback pumping/reentry, bounded timeout/death, cap cleanup; '
                     'host exchange model')
        namespace = ('NAMESPACE RECOVERY QEMU PASS: 2 boots/6 actual Fs deaths; disk-independent RAM/pipe, '
                     'dirty refusal, confirmed-dead leases, stale Root/app rejection, TRYING bytes/package/'
                     'revocations and accounts/sessions preserved, unavailable shell and bundle fallback')
        persist = ('PERSIST QEMU PASS: durable file, trial confirmation, fault/nonzero/timeout rollback, '
                   'interrupted trial, identity/digest/signature/version, idempotent reinstall, pending policy '
                   'recheck, legacy selector, invalid state, write/flush/health EIO and interrupted commit')
        trunc = ('TRUNCATE QEMU PASS: shrink/zero extension/clear/reboot, no-op and invalid input unchanged, '
                 'read-only RPC refusal, unrelated package/state preserved, actual OUT/FLUSH EIO')
        ext = 'PERSIST EXT2 QEMU PASS: GPT FAT32/ext2 layout, ext2-backed notes, reboot persistence, /disk untouched'
        profiles = ('write reboot untrusted-slot write-error flush-error error-recovery update-first-failure '
                    'update-health-failures update-pending-stage update-begin-error update-begin-recovery '
                    'update-interrupted-trial update-recovery-error update-trial-recovery update-substituted-candidate '
                    'update-confirm-stage update-confirm-error update-confirm-recovery update-legacy-selector '
                    'update-invalid-state version-reject version-confirm version-reboot version-signed-malformed '
                    'version-pending-downgrade version-pending-same-version version-pending-malformed').split()
        errors = {'write-error', 'flush-error', 'update-begin-error', 'update-recovery-error', 'update-confirm-error'}
        trunc_profiles = [f'truncate-{mode}-{profile}' for mode in ('legacy', 'modern')
                         for profile in ('write', 'reboot', 'write-error', 'write-recovery', 'flush-error', 'flush-recovery')]

        def boots(names, unknown, success):
            lines = []
            for name in names:
                lines.append('Persistence VM: ' + name)
                if name in unknown:
                    lines.append('ROOT UNKNOWN COMPLETION PRESERVED: ' + name)
            return '\n'.join([*lines, success])

        return {
            'test_fat32': 'fat32 checks=132',
            'test_persist_ext2': 'persist ext2: e2fsck not installed, skipping consistency check\npersist ext2 checks=20',
            'test_truncate': 'TRUNCATE PASS: 83 namespace assertions',
            'test_namespace_control': 'Namespace control RPC tests passed: 5515 assertions',
            'test_namespace_frontend': 'Namespace root-callback tests passed: 245 assertions',
            'test_namespace_restart': 'Namespace server-restart tests passed: 24996 assertions',
            'test_namespace_fat32': 'Namespace FAT32 directory tests passed: 108 assertions',
            'test_namespace_ext2': 'ns ext2: e2fsck not installed, skipping consistency check\n'
                                   'Namespace ext2 directory tests passed: 72 assertions',
            'test_namespace_transport': transport,
            'qemu_persist_test': boots(profiles, errors, persist),
            'qemu_persist_ext2_test': boots(['ext2-write', 'ext2-reboot'], set(), ext),
            'qemu_truncate_test': boots(trunc_profiles, {n for n in trunc_profiles if n.endswith('-error')}, trunc),
            'qemu_namespace_recovery_test': boots(['namespace-recovery-legacy', 'namespace-recovery-modern'],
                                                  set(), namespace),
        }

    def setUp(self):
        import time
        import release_report
        self.report = release_report
        self.results = Path(self.enterContext(tempfile.TemporaryDirectory(dir=ROOT / '.cache')))
        self.finished = int(time.time()) - 2
        self.started = self.finished - 60
        self.logs = self.source_logs()
        for name in self.logs:
            self.write_case(name)

    def write_case(self, name, *, changes=None, log=None):
        from datetime import datetime, timezone
        qemu = name.startswith('qemu_')
        group = ('system' if name == 'qemu_truncate_test' else 'persistence') if qemu else None
        path = self.results / (name + '.log')
        stamp = datetime.fromtimestamp(self.finished, timezone.utc).strftime('%Y-%m-%dT%H:%M:%S%z')
        command = (['python3', 'tests/qemu/' + name + '.py'] if qemu else
                   ['-target', 'x86_64-windows-gnu', '-Iinclude', 'tests/host/' + name + '.c', '-o', 'build/' + name + '.exe'])
        row = dict(schema='spiritfoxos-test-result-v1', name=name, kind='qemu' if qemu else 'host',
                   group=group, passed=True, exit_code=0, command=command, duration_s=1.0, finished=stamp,
                   log='build/results/' + path.name, artifacts={}, evidence={})
        row.update(changes or {})
        record = path.with_suffix('.json')
        record.write_text(json.dumps(row), encoding='utf-8')
        path.write_text((self.logs[name] if log is None else log) + '\n', encoding='utf-8')
        for p in (path, record):
            os.utime(p, (self.finished, self.finished))

    def summary(self):
        p = self.report.persistence_fields(self.results, self.started)
        n = self.report.current_namespace_evidence(self.results, self.started)
        return dict(p, namespace_rpc_current=n,
                    namespace_restart_host_assertions=n['namespace_host_assertions']['test_namespace_restart'],
                    namespace_recovery_qemu=True, namespace_recovery_qemu_boots=n['qemu_recovery']['boots'],
                    namespace_recovery_qemu_deaths=n['qemu_recovery']['fs_deaths'])

    def test_current_filesystems_and_retirement_round_trip(self):
        summary = self.summary()
        self.assertEqual(summary['persistence_current']['retired']['status'], 'retired')
        self.assertEqual(set(summary['persistence_current']['retired']['suites']), {'txn', 'resize', 'update', 'txn_compat'})
        self.assertEqual(set(summary['persistence_current']['cases']),
                         {'test_fat32', 'test_persist_ext2', 'test_truncate', 'qemu_persist_test',
                          'qemu_persist_ext2_test', 'qemu_truncate_test'})
        n = summary['namespace_rpc_current']
        self.assertEqual(n['retired_rpc_cases'], {'test_namespace_runtime': 'retired', 'test_namespace_process': 'retired'})
        self.assertEqual(n['rpc_host_assertions']['test_namespace_frontend'], 245)
        self.assertEqual(n['qemu_recovery'], {'boots': 2, 'fs_deaths': 6, 'transports': ['legacy', 'modern']})
        for verify in (self.report.verify_current_persistence, self.report.verify_current_namespace):
            verify(summary, self.results)

    def test_ext2_checked_and_optional_checker_absent_are_distinct(self):
        p, n = self.report.current_persistence_evidence, self.report.current_namespace_evidence
        skipped_p = p(self.results, self.started)
        skipped_n = n(self.results, self.started)
        self.write_case('test_persist_ext2', log='persist ext2 checks=21')
        self.write_case('test_namespace_ext2', log='Namespace ext2 directory tests passed: 73 assertions')
        checked_p = p(self.results, self.started)
        checked_n = n(self.results, self.started)
        self.assertEqual(skipped_p['cases']['test_persist_ext2']['e2fsck'], 'not-run')
        self.assertEqual(checked_p['cases']['test_persist_ext2']['e2fsck'], 'passed')
        self.assertEqual((skipped_n['ext2_e2fsck'], checked_n['ext2_e2fsck']), ('skipped', 'passed'))

    def test_canonical_pass_needs_real_current_pair(self):
        name = 'test_fat32'
        def read():
            return self.report.current_case_log(self.results, name, 'host', None, self.started)

        self.assertIn('fat32 checks=132', read())
        for change in ({'name': 'other'}, {'schema': ''}, {'kind': 'integration'}, {'group': 'system'},
                       {'log': 'build/results/alias.log'}, {'passed': 1}, {'exit_code': False},
                       {'evidence': {'skipped': True}}, {'evidence': {'quarantined': True}},
                       {'finished': '2000-01-01T00:00:00+0000'}, {'command': ['unrelated']}):
            with self.subTest(change=change):
                self.write_case(name, changes=change)
                with self.assertRaises((ValueError, OSError)):
                    read()
        for ext in ('.json', '.log'):
            self.write_case(name)
            p = self.results / (name + ext)
            os.utime(p, (self.started - 30, self.started - 30))
            with self.subTest(stale=ext), self.assertRaises((ValueError, OSError)):
                read()
        self.write_case(name)

    def test_marker_only_and_wrong_scope_do_not_prove_coverage(self):
        p, n = self.report.current_persistence_evidence, self.report.current_namespace_evidence
        for get, name, old, new in (
                (p, 'test_fat32', 'checks=132', 'checks=1'),
                (p, 'test_truncate', 'TRUNCATE PASS: 83 namespace assertions',
                 'TRUNCATE PASS: 83 namespace assertions\nTRUNCATE PASS: 83 namespace assertions'),
                (p, 'test_persist_ext2', 'e2fsck not installed, skipping consistency check', ''),
                (p, 'qemu_persist_test', 'ROOT UNKNOWN COMPLETION PRESERVED: update-confirm-error', ''),
                (p, 'qemu_persist_ext2_test', 'Persistence VM: ext2-reboot', 'Persistence VM: ext2-write'),
                (p, 'qemu_truncate_test', 'Persistence VM: truncate-modern-flush-recovery', ''),
                (n, 'test_namespace_transport', '; host exchange model', ''),
                (n, 'test_namespace_frontend', '245 assertions', '1 assertions'),
                (n, 'test_namespace_ext2', '72 assertions', '57 assertions'),
                (n, 'test_namespace_fat32', '108 assertions', '71 assertions'),
                (n, 'qemu_namespace_recovery_test', 'namespace-recovery-modern', 'namespace-recovery-legacy')):
            with self.subTest(case=name):
                original = self.logs[name]
                self.assertEqual(original.count(old), 1)
                self.write_case(name, log=original.replace(old, new))
                with self.assertRaises((ValueError, OSError)):
                    get(self.results, self.started)
                self.write_case(name)

    def test_packaging_rechecks_records_and_rejects_retired_or_altered_summaries(self):
        import copy
        summary = self.summary()
        p, n = self.report.verify_current_persistence, self.report.verify_current_namespace
        for verify, source, legacy, gate, flag in (
                (p, 'qemu_persist_test', 'txn_fault_boundaries', 'persistence_current', 'persistence_qemu'),
                (n, 'test_namespace_frontend', 'namespace_rpc_host_groups', 'namespace_rpc_current', 'namespace_recovery_qemu')):
            for key, value in ((legacy, 0), (gate, {'passed': True}), (flag, 1), ('current_evidence_started', True)):
                with self.subTest(gate=gate, key=key), self.assertRaises((ValueError, OSError)):
                    verify({**summary, key: value}, self.results)
            path = self.results / (source + '.log')
            path.unlink()
            with self.subTest(gate=gate, missing='log'), self.assertRaises((ValueError, OSError)):
                verify(summary, self.results)
            self.write_case(source)
            (self.results / (source + '.json')).unlink()
            with self.subTest(gate=gate, missing='row'), self.assertRaises((ValueError, OSError)):
                verify(summary, self.results)
            self.write_case(source)
        name = 'test_fat32'
        self.write_case(name, log='case log capture B\n' + self.logs[name])
        with self.assertRaises((ValueError, OSError)):
            p(summary, self.results)
        self.write_case(name)
        forged = copy.deepcopy(summary)
        counts = forged['persistence_current']['cases']['test_fat32']
        counts['checks'] = float(counts['checks'])
        with self.assertRaises((ValueError, OSError)):
            p(forged, self.results)
        forged = copy.deepcopy(summary)
        key = 'test_namespace_frontend'
        counts = forged['namespace_rpc_current']['rpc_host_assertions']
        counts[key] = float(counts[key])  # Python equality alone accepts 245.0 == 245.
        with self.assertRaises((ValueError, OSError)):
            n(forged, self.results)


class SchedulerReleaseGates(unittest.TestCase):
    """Synthetic scheduler producer transcripts; the dispatch gap is an example measurement."""
    logs = {
        'test_scheduler': ('SCHEDULER PASS: 3539924 checks; actual selection/configuration, per-CPU '
                           'runqueues 16 words, affinity/migration, 1000 ready-set traces, maximum observed '
                           'dispatch gap 37 ticks, aliases/authority/reuse and bad return frame'),
        'test_sched_ipc': ('SCHED IPC PASS: 10000 checks; 1000 actual send/deadline/revocation wakeups '
                           'start fresh ready intervals without changing base priority'),
    }
    expected = {'scheduler_host_checks': 3539924, 'scheduler_ipc_host_checks': 10000}
    write_case = CurrentFilesystemReleaseGates.write_case  # Reuse the runner fixture, not its suites.

    def setUp(self):
        import time
        import release_report
        self.report = release_report
        self.results = Path(self.enterContext(tempfile.TemporaryDirectory(dir=ROOT / '.cache')))
        self.finished = int(time.time()) - 2
        self.started = self.finished - 60
        for name in self.logs:
            self.write_case(name)

    def summary(self):
        fields = self.report.scheduler_fields(self.results, self.started)
        self.assertEqual(fields, self.expected)
        self.assertTrue(all(type(n) is int for n in fields.values()))
        return dict(fields, current_evidence_started=self.started)

    def assert_source_rejected(self, summary):
        with self.assertRaises(ValueError):
            self.report.scheduler_fields(self.results, self.started)
        with self.assertRaises(ValueError):
            self.report.verify_current_scheduler(summary, self.results)

    def test_producer_lines_round_trip_including_windows_capture(self):
        for eol, gap in ((b'\n', '31'), (b'\r\r\n', '37')):
            with self.subTest(eol=eol):
                for name, line in self.logs.items():
                    raw = line.replace('37 ticks', gap + ' ticks').encode('ascii')
                    (self.results / (name + '.log')).write_bytes(raw + eol)
                self.assertIsNone(self.report.verify_current_scheduler(self.summary(), self.results))

    def test_both_gates_require_one_complete_matching_marker(self):
        summary = self.summary()  # Capture a passing report before altering either source.
        for name, count, old in (('test_scheduler', '3539924', '3539898'),
                                 ('test_scheduler', '3539924', '3539882'),
                                 ('test_sched_ipc', '10000', '9999')):
            line = self.logs[name]
            wrong = line.replace(count + ' checks', old + ' checks')
            other = next(text for key, text in self.logs.items() if key != name)
            for label, bad in (('other case', other), ('old count', wrong),
                               ('leading zero', line.replace(count + ' checks', '0' + count + ' checks')),
                               ('duplicate', line + '\n' + line), ('conflict', wrong + '\n' + line),
                               ('incomplete', line.split(';')[0] + ';'), ('prefix', 'copied: ' + line),
                               ('trailing text', line + ' extras')):
                with self.subTest(name=name, bad=label, stale=old):
                    self.write_case(name, log=bad)
                    self.assert_source_rejected(summary)
            key = 'scheduler_host_checks' if name == 'test_scheduler' else 'scheduler_ipc_host_checks'
            self.write_case(name, log=wrong)
            with self.subTest(also_forged=key, stale=old), self.assertRaises(ValueError):
                self.report.verify_current_scheduler({**summary, key: int(old)}, self.results)
            self.write_case(name)

    def test_both_gates_require_current_unique_host_records_and_logs(self):
        summary = self.summary()
        for name in self.logs:
            for change in ({'kind': 'integration'}, {'passed': 1}, {'exit_code': False},
                           {'log': 'build/results/alias.log'}, {'finished': '2000-01-01T00:00:00+0000'},
                           {'finished': '2999-01-01T00:00:00+0000'}):
                with self.subTest(name=name, change=change):
                    self.write_case(name, changes=change)
                    self.assert_source_rejected(summary)
            for ext in ('.json', '.log'):
                self.write_case(name)
                path = self.results / (name + ext)
                os.utime(path, (self.started - 10, self.started - 10))
                with self.subTest(name=name, stale=ext):
                    self.assert_source_rejected(summary)
                path.unlink()
                with self.subTest(name=name, missing=ext):
                    self.assert_source_rejected(summary)
            self.write_case(name)
        alias = self.results / 'alias.json'
        alias.write_bytes((self.results / 'test_scheduler.json').read_bytes())
        self.assert_source_rejected(summary)

    def test_packager_rejects_forged_counts_and_run_start(self):
        summary = self.summary()
        for key, values in (('scheduler_host_checks', (3539898, 3539882, True, 3539924.0, '3539924')),
                            ('scheduler_ipc_host_checks', (9999, False, 10000.0, '10000')),
                            ('current_evidence_started', (True, 0, float(self.started)))):
            for value in values:
                with self.subTest(key=key, value=value), self.assertRaises(ValueError):
                    self.report.verify_current_scheduler({**summary, key: value}, self.results)
            with self.subTest(missing=key), self.assertRaises(ValueError):
                self.report.verify_current_scheduler({k: v for k, v in summary.items() if k != key}, self.results)


if __name__ == '__main__':
    unittest.main()
