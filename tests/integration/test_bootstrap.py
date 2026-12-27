"""Test tool selection without downloading dependencies or starting a VM."""
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
import bootstrap


class Bootstrap(unittest.TestCase):
    def setUp(self):
        self.zig = self.enterContext(patch.object(bootstrap, 'zig'))
        self.crypto = self.enterContext(patch.object(bootstrap, 'crypto'))
        self.qemu = self.enterContext(patch.object(bootstrap, 'qemu'))

    def test_host_does_not_require_a_vm(self):
        bootstrap.main(['--host-only'])
        self.zig.assert_called_once_with()
        self.crypto.assert_called_once_with()
        self.qemu.assert_not_called()

    def test_default_keeps_the_vm_check(self):
        self.qemu.side_effect = RuntimeError('QEMU unavailable')
        with self.assertRaisesRegex(RuntimeError, 'QEMU unavailable'):
            bootstrap.main([])
        self.qemu.assert_called_once_with()

    def test_host_dependency_failure_is_fatal(self):
        self.crypto.side_effect = RuntimeError('dependency missing')
        with self.assertRaisesRegex(RuntimeError, 'dependency missing'):
            bootstrap.main(['--host-only'])


if __name__ == '__main__':
    unittest.main()
