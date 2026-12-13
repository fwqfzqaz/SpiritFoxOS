"""足迹门（R3）：从构建产物测量内核/模块足迹与预算判定。"""
import copy
import math
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
import footprint


class Footprint(unittest.TestCase):
    def setUp(self):
        self.current = footprint.measure()
        self.assertIsNotNone(self.current, 'build/kernel.elf 与 build/sf-*.sfmod 必须先构建')

    def test_measure_build_artifacts(self):
        kernel = self.current['kernel']
        self.assertGreater(kernel['text_bytes'], 0)
        self.assertEqual(kernel['mapped_bytes'],
                         kernel['text_bytes'] + kernel['rodata_bytes']
                         + kernel['data_bytes'] + kernel['bss_bytes'])
        init = self.current['init']
        self.assertEqual(init['declared_bytes'], 2 * 1024 * 1024)
        self.assertLessEqual(init['image_bytes'], init['declared_bytes'])
        self.assertTrue(self.current['modules'])
        for name, item in self.current['modules'].items():
            self.assertTrue(name.startswith('sf-') and name.endswith('.sfmod'), name)
            self.assertGreater(item['code_bytes'], 0, name)
            self.assertGreaterEqual(item['resident_bytes'], item['code_bytes'], name)
            self.assertEqual(item['resident_pages'], math.ceil(item['resident_bytes'] / 4096), name)

    def test_gate_accepts_unchanged_measurement(self):
        baseline = copy.deepcopy(self.current)
        self.assertEqual(footprint.check(copy.deepcopy(self.current), baseline), [])

    def test_gate_rejects_growth_beyond_five_percent(self):
        baseline = copy.deepcopy(self.current)
        grown = copy.deepcopy(self.current)
        grown['kernel']['text_bytes'] = (baseline['kernel']['text_bytes']
                                         + math.ceil(baseline['kernel']['text_bytes'] * 0.05) + 1)
        problems = footprint.check(grown, baseline)
        self.assertTrue(any('内核 text 增长超限' in line for line in problems), problems)

        module = sorted(baseline['modules'])[0]
        grown = copy.deepcopy(self.current)
        grown['modules'][module]['resident_pages'] = baseline['modules'][module]['resident_pages'] + 2
        problems = footprint.check(grown, baseline)
        self.assertTrue(any(module + ' 常驻页 增长超限' in line for line in problems), problems)

    def test_gate_requires_explicit_baseline_for_module_set(self):
        baseline = copy.deepcopy(self.current)
        grown = copy.deepcopy(self.current)
        grown['modules']['sf-new.sfmod'] = {'code_bytes': 4096, 'resident_bytes': 4096,
                                            'resident_pages': 1, 'file_bytes': 512,
                                            'declared_bytes': 4096}
        problems = footprint.check(grown, baseline)
        self.assertTrue(any('新增模块未入基线' in line for line in problems), problems)

        shrunk = copy.deepcopy(self.current)
        del shrunk['modules'][sorted(shrunk['modules'])[0]]
        problems = footprint.check(shrunk, baseline)
        self.assertTrue(any('模块消失' in line for line in problems), problems)

    def test_gate_enforces_init_declared_budget(self):
        baseline = copy.deepcopy(self.current)
        over = copy.deepcopy(self.current)
        over['init']['image_bytes'] = over['init']['declared_bytes'] + 1
        problems = footprint.check(over, baseline)
        self.assertTrue(any('sf-init 映像超限' in line for line in problems), problems)

        drift = copy.deepcopy(self.current)
        drift['init']['declared_bytes'] = baseline['init']['declared_bytes'] + 4096
        problems = footprint.check(drift, baseline)
        self.assertTrue(any('sf-init 清单声明预算漂移' in line for line in problems), problems)


if __name__ == '__main__':
    unittest.main()
