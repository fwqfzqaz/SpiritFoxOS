"""Check standalone and GPT image outputs without allocating a large test disk."""
import os
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools' / 'package'))
import mkdisk
import mkext2


class SparseImages(unittest.TestCase):
    def setUp(self):
        self.path = Path(self.enterContext(TemporaryDirectory())) / 'test.img'

    def test_standalone_bytes(self):
        files = [('/dir/hello', b'ext2')]
        mkext2.create_image(self.path, 8, files)
        self.assertEqual(self.path.read_bytes(), mkext2.create(8, files))

    def test_disk_bytes(self):
        layout = 'fat32:2M,ext2:8M'
        expected, sectors = mkdisk.create(layout)
        self.assertEqual(mkdisk.create_image(layout, self.path), sectors)
        self.assertEqual(self.path.read_bytes(), expected)

    def test_sparse_failure_precedes_extension(self):
        for create in (lambda: mkext2.create_image(self.path, 102400, []),
                       lambda: mkdisk.create_image('ext2:100G', self.path)):
            with patch.object(mkext2, 'os', wraps=os) as host, \
                    patch.object(mkext2, '_set_windows_sparse', side_effect=OSError('no sparse')), \
                    patch.object(Path, 'open') as opened:
                host.name = 'nt'
                with self.assertRaisesRegex(OSError, 'no sparse'):
                    create()
                stream = opened.return_value.__enter__.return_value
                stream.truncate.assert_not_called()
                stream.seek.assert_not_called()
                stream.write.assert_not_called()
                opened.return_value.__exit__.assert_called_once()


if __name__ == '__main__':
    unittest.main()
