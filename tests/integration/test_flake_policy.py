"""R8：flake 隔离清单与 QEMU 确定性参数。"""
import datetime
import os
import queue
import sys
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
sys.path.insert(0, str(ROOT / 'tests' / 'qemu'))
import flake
import qemu_test
from qemu_persist_test import VM


class FlakePolicy(unittest.TestCase):
    def test_catalog_is_valid_and_empty_by_default(self):
        self.assertEqual(flake.validate(flake.load(), flake.manifest_cases()), [])

    def test_overdue_entry_returns_to_gate(self):
        entries = [
            {'case': 'qemu_net_test', 'owner': 'a', 'due': '2026-12-31',
             'reason': 'timing'},
            {'case': 'qemu_gui_test', 'owner': 'b', 'due': '2026-12-01',
             'reason': 'timing'},
        ]
        active, overdue = flake.split_entries(entries, datetime.date(2026, 12, 13))
        self.assertEqual([e['case'] for e in active], ['qemu_net_test'])
        self.assertEqual([e['case'] for e in overdue], ['qemu_gui_test'])

    def test_validate_rejects_bad_entries(self):
        cases = flake.manifest_cases()
        catalog = {'schema': flake.SCHEMA, 'entries': [
            {'case': 'not_in_manifest', 'owner': '', 'due': '2026/12/31', 'reason': ''},
            {'case': 'qemu_net_test', 'owner': 'a', 'due': '2026-12-31', 'reason': 'r'},
            {'case': 'qemu_net_test', 'owner': 'a', 'due': '2026-12-31', 'reason': 'r'},
        ]}
        problems = flake.validate(catalog, cases)
        self.assertTrue(any('未在 tests/manifest.json 登记' in line for line in problems), problems)
        self.assertTrue(any('缺少 owner' in line for line in problems), problems)
        self.assertTrue(any('due 不是 YYYY-MM-DD' in line for line in problems), problems)
        self.assertTrue(any('重复隔离用例' in line for line in problems), problems)

    def test_overdue_gate_is_opt_in(self):
        overdue = [{'case': 'qemu_gui_test', 'owner': 'b', 'due': '2026-12-01', 'reason': 'r'}]
        self.assertFalse(flake.gate_failure(overdue))
        self.assertTrue(flake.gate_failure(overdue, True))
        self.assertFalse(flake.gate_failure([], True))


class GuestFailureEvidence(unittest.TestCase):
    @staticmethod
    def serial(*chunks):
        vm = VM.__new__(VM)
        vm.name = 'smp-thread-8'
        vm.output = bytearray()
        vm.process = SimpleNamespace(poll=lambda: None)
        vm.queue = queue.Queue()
        for chunk in chunks:
            vm.queue.put(chunk)
        return vm

    def test_split_assertion_preserves_first_line_and_thread_exit(self):
        data = b'not evidence\r\nthread probe: exit=21\r\n[FAIL] lost worker\r\n[PANIC] later\n'
        vm = self.serial(*(bytes([b]) for b in data))
        with self.assertRaisesRegex(RuntimeError, r'\[FAIL\] lost worker') as caught:
            vm.expect('retired')
        message = str(caught.exception)
        self.assertIn('thread probe: exit=21', message)
        self.assertNotIn('not evidence', message)
        self.assertNotIn('later', message)
        self.assertFalse(vm.queue.empty())

    def test_failure_in_same_chunk_as_expected_marker_wins(self):
        for marker in (b'[FAIL]', b'[PANIC]', b'[EFISTUB] rejected'):
            with self.subTest(marker=marker):
                vm = self.serial(b'OK\n' + marker + b' abort\nhidden\n')
                with self.assertRaises(RuntimeError) as caught:
                    vm.expect('OK')
                self.assertIn(marker.decode() + ' abort', str(caught.exception))
                self.assertNotIn('hidden', str(caught.exception))

    def test_unterminated_failure_is_bounded(self):
        vm = self.serial(b'[FAIL] ' + b'x' * 1000)
        with self.assertRaisesRegex(RuntimeError, 'byte limit') as caught:
            vm.expect('OK')
        self.assertLessEqual(str(caught.exception).count('x'), 240)
        vm = self.serial(b'[PANIC] stopped')
        with self.assertRaisesRegex(RuntimeError, 'no line ending'):
            vm.expect('OK', timeout=.05)

    def test_previous_success_does_not_satisfy_new_request(self):
        vm = self.serial(b'new OK')
        vm.output.extend(b'old OK')
        vm.expect('OK', start=len(vm.output))
        self.assertEqual(vm.output, b'old OKnew OK')


class QemuDeterminism(unittest.TestCase):
    def args(self, enabled, smp=2):
        old = os.environ.get('SF_QEMU_DETERMINISTIC')
        try:
            if enabled:
                os.environ['SF_QEMU_DETERMINISTIC'] = '1'
            else:
                os.environ.pop('SF_QEMU_DETERMINISTIC', None)
            return qemu_test.command(smp=smp)
        finally:
            if old is None:
                os.environ.pop('SF_QEMU_DETERMINISTIC', None)
            else:
                os.environ['SF_QEMU_DETERMINISTIC'] = old

    def test_deterministic_profile(self):
        args = self.args(True)
        self.assertEqual(args[args.index('-smp') + 1], '1')
        self.assertIn('tcg,thread=single', args)
        self.assertIn('shift=0,align=off,sleep=off', args)
        self.assertIn('base=2026-01-01T00:00:00,clock=vm', args)
        self.assertEqual(args[args.index('-seed') + 1], '1')

    def test_default_profile_unchanged(self):
        args = self.args(False)
        self.assertEqual(args[args.index('-smp') + 1], '2')
        self.assertNotIn('-icount', args)
        self.assertNotIn('-seed', args)

    def test_host_timing_only_removes_icount_for_one_boot(self):
        with patch.dict(os.environ, {'SF_QEMU_DETERMINISTIC': '1'}), \
             patch('qemu_persist_test.shutil.copyfile'), \
             patch('qemu_persist_test.subprocess.Popen', side_effect=OSError('no boot')) as launch:
            disk = ROOT / 'build' / 'persistent.img'
            baseline = qemu_test.command(disk=disk, writable=True, smp=1)
            expected = baseline.copy()
            index = expected.index('-icount')
            del expected[index:index + 2]
            self.assertEqual(qemu_test.command(disk=disk, writable=True, smp=2,
                                               host_timing=True), expected)
            for enabled in (True, False):
                with self.assertRaisesRegex(OSError, 'no boot'):
                    VM(disk, 'timing', host_timing=enabled)
                self.assertEqual(launch.call_args.args[0], expected if enabled else baseline)
            self.assertEqual(os.environ.get('SF_QEMU_DETERMINISTIC'), '1')
        with patch.dict(os.environ, {'SF_QEMU_DETERMINISTIC': '0'}):
            self.assertEqual(qemu_test.command(host_timing=True), qemu_test.command())

    def test_udp_forwarding_uses_host_time_for_one_vm_only(self):
        import qemu_net_bench as bench
        with patch.dict(os.environ, {'SF_QEMU_DETERMINISTIC': '1'}), \
             patch.object(qemu_test, 'QEMU', 'qemu'), patch.object(qemu_test, 'FIRMWARE', 'ovmf'), \
             patch.object(bench.os, 'chdir'), patch.object(bench.shutil, 'copyfile'), \
             patch.object(bench, 'UdpSink'), \
             patch.object(bench.subprocess, 'Popen', side_effect=OSError('no boot')) as launch:
            default = qemu_test.command()
            self.assertIn('-icount', default)
            with self.assertRaisesRegex(OSError, 'no boot'):
                bench.run()
            args = launch.call_args.args[0]
            self.assertIn('hostfwd=udp:', args[args.index('-netdev') + 1])
            self.assertNotIn('-icount', args)
            for flag in ('-smp', '-accel', '-rtc', '-seed'):
                self.assertEqual(args[args.index(flag) + 1], default[default.index(flag) + 1])
            self.assertEqual(qemu_test.command(), default)

    def test_explicit_vm_topology_is_local_to_one_boot(self):
        # Inspect the real VM command without opening firmware or launching QEMU.
        with patch.dict(os.environ, {'SF_QEMU_DETERMINISTIC': '1'}), \
             patch('qemu_persist_test.shutil.copyfile'), \
             patch('qemu_persist_test.subprocess.Popen', side_effect=OSError('no boot')) as launch:
            for requested in (1, 2, 8, None, 1):
                with self.subTest(smp=requested):
                    with self.assertRaisesRegex(OSError, 'no boot'):
                        VM(ROOT / 'build' / 'persistent.img', 'topology', smp=requested)
                    args = launch.call_args.args[0]
                    self.assertEqual(args.count('-smp'), 1)
                    self.assertEqual(args[args.index('-smp') + 1], str(requested or 1))
                    single = requested in (None, 1)
                    self.assertEqual(args[args.index('-accel') + 1], 'tcg,thread=single' if single else 'tcg')
                    for flag in ('-icount', '-rtc', '-seed'):
                        self.assertEqual(flag in args, single)
                    self.assertEqual(os.environ.get('SF_QEMU_DETERMINISTIC'), '1')


class HardwareLaunch(unittest.TestCase):
    def test_ahci_cold_launch_and_reboot(self):
        """Refresh the private NVRAM on every launch, but preserve writable guest data."""
        import tempfile
        import qemu_hardware_test as hardware

        class Intercepted(Exception):
            pass

        with tempfile.TemporaryDirectory(prefix='hw-vars-', dir=ROOT / '.cache') as tmp:
            root = Path(tmp)
            build = root / 'build'
            build.mkdir()
            template, nvram = root / 'template.fd', build / 'OVMF_VARS.fd'
            disk = build / 'hw-ahci.img'
            template.write_bytes(b'firmware defaults')
            (build / 'persistent.img').write_bytes(b'pristine disk image')
            disk.write_bytes(b'writable disk')
            self.assertFalse(nvram.exists())
            seen = []

            def intercept(argv, **kwargs):
                drives = [argv[i + 1] for i in range(len(argv) - 1) if argv[i] == '-drive']
                self.assertEqual(kwargs['cwd'], root)
                self.assertIn('ich9-ahci,id=hwa', argv)
                self.assertIn('if=pflash,format=raw,file=' + str(nvram), drives)
                self.assertIn('if=none,id=sf-storage,format=raw,readonly=off,file=' + str(disk), drives)
                seen.append((nvram.read_bytes() if nvram.exists() else None, disk.read_bytes()))
                # Model two effects of a real boot at the process boundary.
                nvram.write_bytes(b'private boot variables')
                disk.write_bytes(b'committed guest data')
                self.assertEqual(template.read_bytes(), b'firmware defaults')
                raise Intercepted

            with patch.object(hardware, 'ROOT', root), patch.object(qemu_test, 'ROOT', root), \
                 patch.object(qemu_test, 'VARS_SRC', template), \
                 patch.object(hardware.subprocess, 'Popen', side_effect=intercept) as popen:
                for _ in range(2):
                    with self.assertRaises(Intercepted):
                        hardware.launch('ahci', 'ahci', 0)
            self.assertEqual(popen.call_count, 2)
            for index, expected_disk in enumerate((b'writable disk', b'committed guest data')):
                with self.subTest(launch=('clean', 'dirty reboot')[index]):
                    self.assertEqual(seen[index], (b'firmware defaults', expected_disk))
            self.assertEqual(template.read_bytes(), b'firmware defaults')


class FlakeHistory(unittest.TestCase):
    def setUp(self):
        import tempfile
        self.temp = tempfile.TemporaryDirectory(prefix='flake-history-', dir=ROOT / 'build')
        self.path = Path(self.temp.name) / 'flake-history.jsonl'

    def tearDown(self):
        assert str(self.path).startswith(str(ROOT / 'build'))
        self.temp.cleanup()

    def report(self, day, quarantined=0, total=10):
        return {'generated': day, 'total_cases': total, 'quarantined': quarantined,
                'flake_rate': round(quarantined / total, 4),
                'quarantined_cases': ['qemu_gui_test'] if quarantined else [],
                'active': [], 'overdue': []}

    def test_record_and_window_summary(self):
        flake.record(self.report('2026-11-01', 5), self.path)
        flake.record(self.report('2026-11-20'), self.path)
        flake.record(self.report('2026-12-13', 2), self.path)
        summary = flake.history(self.path, 30, datetime.date(2026, 12, 13))
        self.assertEqual(summary['runs'], 2)          # 11-14 起算，11-01 被窗口排除
        self.assertEqual(summary['days_covered'], 2)
        self.assertEqual(summary['max_flake_rate'], 0.2)
        self.assertEqual(summary['latest_flake_rate'], 0.2)
        self.assertEqual(summary['quarantined_cases'], ['qemu_gui_test'])

    def test_window_edges_and_missing_days(self):
        summary = flake.history(self.path, 30, datetime.date(2026, 12, 13))
        self.assertEqual(summary['runs'], 0)
        self.assertEqual(summary['missing_days'], 30)
        with self.assertRaises(ValueError):
            flake.history(self.path, 0, datetime.date(2026, 12, 13))

    def test_malformed_lines_are_ignored(self):
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self.path.write_text('not json\n{"schema":"other","date":"2026-12-13"}\n', encoding='utf-8')
        flake.record(self.report('2026-12-13'), self.path)
        self.assertEqual(flake.history(self.path, 7, datetime.date(2026, 12, 13))['runs'], 1)


if __name__ == '__main__':
    unittest.main()
