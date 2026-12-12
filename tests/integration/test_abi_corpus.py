"""ABI 兼容语料：冻结签名包、锚点校验、载荷不可变与构建期重签名。"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
sys.path.insert(0, str(ROOT / 'tools' / 'package'))
import abi_corpus
import sfpack


class AbiCorpus(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='abi-corpus-', dir=ROOT / 'build')
        self.folder = Path(self.temp.name).resolve()
        self.assertTrue(self.folder.is_relative_to(ROOT / 'build'))

    def tearDown(self):
        assert self.folder.is_relative_to(ROOT / 'build')
        self.temp.cleanup()

    def copy_corpus(self):
        target = Path(tempfile.mkdtemp(prefix='corpus-', dir=self.folder)) / 'c'
        shutil.copytree(abi_corpus.CORPUS_ROOT, target)
        return target

    def rewrite(self, root, index):
        (root / 'index.json').write_text(json.dumps(index, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')

    def test_committed_corpus_verifies(self):
        index = abi_corpus.verify()
        self.assertEqual(index['schema'], abi_corpus.SCHEMA)
        self.assertEqual(index['abi'], {'major': 1, 'package_format': 1, 'app_abi': 1})
        self.assertGreaterEqual(len(index['entries']), 3)
        self.assertLessEqual(len(index['entries']), abi_corpus.MAX_ENTRIES)
        kinds = {entry['kind'] for entry in index['entries']}
        self.assertEqual(kinds, {'app', 'module'})
        profiles = {entry['manifest']['native_profile'] for entry in index['entries'] if entry['kind'] == 'app'}
        self.assertEqual(profiles, {'static', 'relative-v1'})
        for entry in index['entries']:
            bundle = Path(entry['file']).name
            self.assertLess(len(bundle.encode()), 32)
            self.assertEqual(entry['sha256'], hashlib.sha256((abi_corpus.CORPUS_ROOT / entry['file']).read_bytes()).hexdigest())

    def test_cli_reports_ok(self):
        result = subprocess.run([sys.executable, str(ROOT / 'tools/abi_corpus.py'), 'verify'],
                                cwd=ROOT, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('ABI corpus OK', result.stdout)

    def test_payload_tamper_detected(self):
        root = self.copy_corpus()
        index = abi_corpus.verify(root)
        entry = index['entries'][0]
        path = root / entry['file']
        data = bytearray(path.read_bytes())
        data[-105] ^= 1
        path.write_bytes(data)
        entry['sha256'] = hashlib.sha256(data).hexdigest()
        self.rewrite(root, index)
        with self.assertRaisesRegex(ValueError, '签名'):
            abi_corpus.verify(root)

    def test_anchor_and_metadata_drift_detected(self):
        for mutate in ('anchor', 'manifest', 'kind'):
            with self.subTest(mutation=mutate):
                root = self.copy_corpus()
                index = abi_corpus.verify(root)
                entry = index['entries'][1]
                if mutate == 'anchor':
                    index['anchors'][0]['public_key'] = '00' * 32
                elif mutate == 'manifest':
                    entry['manifest']['version'] = '9.9.9'
                else:
                    entry['kind'] = 'module'
                self.rewrite(root, index)
                with self.assertRaises(ValueError):
                    abi_corpus.verify(root)

    def test_record_roundtrip_and_structural_checks(self):
        seed = os.urandom(32)
        source = abi_corpus.CORPUS_ROOT / 'packages/abi-corpus-hello-v1.sfk'
        root = self.folder / 'recorded'
        abi_corpus.record(root, source, 'temp-hello-v1', 'app', seed, 'temp-anchor',
                          marker='Hello from hello.sfk!', origin='abi/corpus/packages/abi-corpus-hello-v1.sfk')
        index = abi_corpus.verify(root)
        self.assertEqual(len(index['entries']), 1)
        self.assertEqual(index['anchors'][0]['public_key'], sfpack.Crypto().key(seed)[1].hex())

        # 修改包头 ABI 后重新签名：签名有效，但结构校验必须拒绝。
        entry = index['entries'][0]
        path = root / entry['file']
        data = bytearray(path.read_bytes())
        struct.pack_into('<H', data, 28, 2)
        resealed = sfpack.seal(bytes(data), seed)
        path.write_bytes(resealed)
        entry['sha256'] = hashlib.sha256(resealed).hexdigest()
        self.rewrite(root, index)
        with self.assertRaisesRegex(ValueError, '包格式 ABI'):
            abi_corpus.verify(root)

    def test_prepare_preserves_payload_and_rebinds_current_keys(self):
        module_seed, application_seed = os.urandom(32), os.urandom(32)
        header = self.folder / 'abi_corpus.h'
        prepared = abi_corpus.prepare(module_seed, application_seed, header=header)
        index = abi_corpus.verify()
        self.assertEqual([name for name, _ in prepared], [Path(entry['file']).name for entry in index['entries']])
        crypto = sfpack.Crypto()
        for (name, data), entry in zip(prepared, index['entries']):
            original = (abi_corpus.CORPUS_ROOT / entry['file']).read_bytes()
            signature_offset = struct.unpack_from('<Q', original, 64)[0]
            self.assertEqual(data[:signature_offset], original[:signature_offset])
            seed = module_seed if entry['kind'] == 'module' else application_seed
            self.assertEqual(crypto.verify(data, crypto.key(seed)[1]), 0)
            self.assertIn(f'"{name}"', header.read_text(encoding='utf-8'))
        text = header.read_text(encoding='utf-8')
        self.assertIn('SF_ABI_CORPUS_COUNT ' + str(len(prepared)) + 'u', text)
        self.assertIn('ABI corpus', text)

    def test_generated_header_matches_index(self):
        index = abi_corpus.verify()
        text = abi_corpus.header_text(index)
        for entry in index['entries']:
            self.assertIn(Path(entry['file']).name, text)
        self.assertIn('#define SF_ABI_CORPUS_COUNT ' + str(len(index['entries'])) + 'u', text)

    def test_invalid_index_and_bounds_rejected(self):
        root = self.copy_corpus()
        index = abi_corpus.verify(root)
        index['schema'] = 'unknown'
        self.rewrite(root, index)
        with self.assertRaises(ValueError):
            abi_corpus.verify(root)

        root = self.copy_corpus()
        index = abi_corpus.verify(root)
        long_name = 'x' * 28
        index['entries'][0]['name'] = long_name
        index['entries'][0]['file'] = 'packages/' + long_name + '.sfmod'
        self.rewrite(root, index)
        with self.assertRaisesRegex(ValueError, 'bundle'):
            abi_corpus.verify(root)


if __name__ == '__main__':
    unittest.main(verbosity=2)
