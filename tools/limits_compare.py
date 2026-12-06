"""把当前 `limits.py` 结果与入库基线对比，形成可执行的性能门。

用法：
    python3 tools/limits.py --host-only --json build/limits-pr.json
    python3 tools/limits_compare.py --current build/limits-pr.json

默认阈值较宽松（CI 共享机器），用于 PR 阻断灾难性回退；`--strict` 使用
文档声明的 10% 门（0.9 / 1.1），适合同一台机器的 nightly 或基准机复测。
声明上限（`sf_*`）始终要求精确相等。
"""
import argparse
import json
import math
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--baseline', default='tests/limits-baseline.json')
parser.add_argument('--current', default='build/limits-baseline.json')
parser.add_argument('--thresholds', default='config/limits-thresholds.json')
parser.add_argument('--strict', action='store_true', help='使用 10%% 门（0.9 / 1.1）')
parser.add_argument('--json', help='把对比报告写入指定路径')
args = parser.parse_args()


def load(path):
    return json.loads((ROOT / path).read_text(encoding='utf-8'))


def is_number(value):
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)


def main():
    baseline = load(args.baseline)
    current = load(args.current)
    thresholds = load(args.thresholds)
    base_metrics = baseline.get('metrics', {})
    current_metrics = current.get('metrics', {})
    exact_prefixes = tuple(thresholds.get('exact_prefixes', ['sf_']))
    ignore = set(thresholds.get('ignore', []))
    default_limits = thresholds.get('strict' if args.strict else 'default', {})
    higher = float(default_limits.get('higher_is_better', 0.9 if args.strict else 0.5))
    lower = float(default_limits.get('lower_is_better', 1.1 if args.strict else 2.0))
    direction = thresholds.get('direction', {})
    lower_is_better = set(direction.get('lower_is_better', []))

    problems = []
    checked = 0
    for name, expected in sorted(base_metrics.items()):
        if name in ignore or not is_number(expected):
            continue
        if name.startswith(exact_prefixes):
            actual = current_metrics.get(name)
            if not is_number(actual) or actual != expected:
                problems.append(f'声明上限漂移: {name} 基线={expected} 当前={actual}')
            checked += 1
            continue
        actual = current_metrics.get(name)
        if actual is None:
            if thresholds.get('require_all', True):
                problems.append(f'缺少基线指标: {name}（基线={expected}）')
            continue
        if not is_number(actual):
            problems.append(f'指标不是有限数值: {name}={actual!r}')
            continue
        if name in lower_is_better:
            allowed = expected * lower
            if actual > allowed:
                problems.append(f'回退: {name} 基线={expected} 当前={actual} 上限={allowed:.3f}')
        else:
            allowed = expected * higher
            if actual < allowed:
                problems.append(f'回退: {name} 基线={expected} 当前={actual} 下限={allowed:.3f}')
        checked += 1

    report = {
        'baseline': args.baseline,
        'current': args.current,
        'mode': 'strict' if args.strict else 'pr',
        'checked': checked,
        'passed': not problems,
        'problems': problems,
    }
    if args.json:
        (ROOT / args.json).write_text(json.dumps(report, indent=2, ensure_ascii=False) + '\n',
                                      encoding='utf-8')
    if problems:
        print('LIMITS GATE FAILED:')
        for line in problems:
            print('  ' + line)
        return 1
    print(f'LIMITS GATE PASSED: {checked} 项基线指标（{report["mode"]} 阈值）')
    return 0


if __name__ == '__main__':
    sys.exit(main())
