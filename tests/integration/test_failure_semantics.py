"""失败语义目录（R8）：新增 SYS_*/OP_* 无法绕过目录门禁。"""
import copy
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
import failure_semantics


class FailureSemantics(unittest.TestCase):
    def setUp(self):
        self.catalog = failure_semantics.load_catalog()
        self.interfaces = failure_semantics.collect_interfaces()
        self.errors = failure_semantics.collect_error_codes()
        self.constants = failure_semantics.collect_constants()
        self.tests = failure_semantics.manifest_cases()

    def check(self, catalog):
        return failure_semantics.validate(catalog, self.interfaces, self.errors,
                                          self.constants, self.tests)

    def test_catalog_covers_every_interface(self):
        self.assertEqual(self.check(self.catalog), [])
        registered = {name for group in self.catalog['groups'] for name in group['symbols']}
        self.assertEqual(registered, set(self.interfaces))
        self.assertTrue(any(name.startswith('SYS_') for name in registered))
        self.assertTrue(any(name.startswith('OP_') for name in registered))

    def test_unregistered_interface_fails(self):
        extra = copy.deepcopy(self.catalog)
        extra['groups'][0]['symbols'].append('SYS_FUTURE_INTERFACE')
        problems = self.check(extra)
        self.assertTrue(any('不存在的接口 SYS_FUTURE_INTERFACE' in line for line in problems),
                        problems)

        removed = copy.deepcopy(self.catalog)
        removed['groups'][0]['symbols'].remove('SYS_EXIT')
        problems = self.check(removed)
        self.assertTrue(any('SYS_EXIT' in line and '未登记' in line for line in problems),
                        problems)

    def test_duplicate_interface_fails(self):
        duplicate = copy.deepcopy(self.catalog)
        duplicate['groups'][1]['symbols'].append('SYS_EXIT')
        problems = self.check(duplicate)
        self.assertTrue(any('SYS_EXIT 同时出现在' in line for line in problems), problems)

    def test_unknown_error_and_test_fail(self):
        broken = copy.deepcopy(self.catalog)
        broken['groups'][0]['errors'].append('SF_NOT_AN_ERROR')
        broken['groups'][0]['tests'].append('not_a_registered_test')
        broken['groups'][0]['limit'] += ' SF_NOT_A_CONSTANT'
        problems = self.check(broken)
        self.assertTrue(any('未定义错误码 SF_NOT_AN_ERROR' in line for line in problems), problems)
        self.assertTrue(any('未登记测试 not_a_registered_test' in line for line in problems), problems)
        self.assertTrue(any('未定义常量 SF_NOT_A_CONSTANT' in line for line in problems), problems)

    def test_package_bounds_are_enforced(self):
        broken = copy.deepcopy(self.catalog)
        broken['package']['imports_max'] += 1
        problems = self.check(broken)
        self.assertTrue(any('包清单上限漂移' in line for line in problems), problems)

    def test_generated_table_is_current(self):
        self.assertEqual(failure_semantics.check_docs(), [])


if __name__ == '__main__':
    unittest.main()
