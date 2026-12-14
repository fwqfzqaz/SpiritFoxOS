"""QEMU flake 隔离清单（路线图 R8）。

`tests/flake-quarantine.json` 为每个隔离用例记录负责人、到期日与原因。
未到期条目在 `tools/test.py` 中被跳过并留下 `quarantined` 证据；到期后
自动重新进入门禁（不再跳过），失败会直接反映在测试结果里。

`build/flake-history.jsonl` 逐次追加已经生成的报告摘要，`--history`
据此给出最近 30 天的 flake 率与隔离项变化；CI 会把该文件作为证据长期保留。

用法：
    python3 tools/flake.py --check                  # 校验清单有效性
    python3 tools/flake.py --report --json build/flake-report.json
    python3 tools/flake.py --history 30             # 最近 30 天历史摘要
    python3 tools/flake.py --active                # 列出当前仍在隔离期的用例
"""
import argparse
import datetime
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CATALOG = ROOT / 'tests' / 'flake-quarantine.json'
MANIFEST = ROOT / 'tests' / 'manifest.json'
HISTORY = ROOT / 'build' / 'flake-history.jsonl'
SCHEMA = 'spiritfoxos-flake-quarantine-v1'
HISTORY_SCHEMA = 'spiritfoxos-flake-history-v1'


def today():
    return datetime.date.today()


def manifest_cases():
    data = json.loads(MANIFEST.read_text(encoding='utf-8'))
    return {case['name'] for group in data['groups'].values() for case in group}


def load():
    return json.loads(CATALOG.read_text(encoding='utf-8'))


def parse_due(entry):
    return datetime.date.fromisoformat(entry['due'])


def validate(catalog, cases):
    problems = []
    if catalog.get('schema') != SCHEMA:
        problems.append('隔离清单 schema 不是 ' + SCHEMA)
    entries = catalog.get('entries')
    if not isinstance(entries, list):
        return problems + ['隔离清单缺少 entries 数组']
    seen = set()
    for entry in entries:
        case = entry.get('case')
        if not case:
            problems.append('隔离条目缺少 case')
            continue
        if case in seen:
            problems.append('重复隔离用例: ' + case)
        seen.add(case)
        if case not in cases:
            problems.append('隔离用例未在 tests/manifest.json 登记: ' + case)
        for field in ('owner', 'reason'):
            if not str(entry.get(field, '')).strip():
                problems.append(case + ' 缺少 ' + field)
        try:
            parse_due(entry)
        except (KeyError, TypeError, ValueError):
            problems.append(case + ' 的 due 不是 YYYY-MM-DD: ' + str(entry.get('due')))
    return problems


def split_entries(entries, day=None):
    """按到期日拆分：未到期仍隔离，到期后回到门禁。"""
    day = day or today()
    active, overdue = [], []
    for entry in entries:
        (active if parse_due(entry) >= day else overdue).append(entry)
    return active, overdue


def active_entries(day=None):
    return split_entries(load()['entries'], day)[0]


def overdue_entries(day=None):
    return split_entries(load()['entries'], day)[1]


def write_report(results_dir, path, day=None, cases=None):
    day = day or today()
    results = {}
    directory = Path(results_dir)
    if directory.is_dir():
        for item in sorted(directory.glob('*.json')):
            if item.name == 'summary.json':
                continue
            try:
                data = json.loads(item.read_text(encoding='utf-8'))
            except (OSError, ValueError):
                continue
            name = data.get('name') or item.stem
            if cases is not None and name not in cases:
                continue
            results[name] = data
    quarantined = sorted(name for name, result in results.items()
                         if (result.get('evidence') or {}).get('quarantined'))
    total = len(results)
    report = {
        'schema': 'spiritfoxos-flake-report-v1',
        'generated': day.isoformat(),
        'total_cases': total,
        'quarantined': len(quarantined),
        'quarantined_cases': quarantined,
        'flake_rate': round(len(quarantined) / total, 4) if total else 0.0,
        'active': active_entries(day),
        'overdue': overdue_entries(day),
    }
    target = Path(path)
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(json.dumps(report, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
    return report


def record(report, path=HISTORY):
    """把一次 flake 报告压缩成历史行，供 30 天窗口审计。"""
    entry = {
        'schema': HISTORY_SCHEMA,
        'date': report['generated'],
        'total_cases': report['total_cases'],
        'quarantined': report['quarantined'],
        'flake_rate': report['flake_rate'],
        'quarantined_cases': list(report.get('quarantined_cases', [])),
        'active': [item['case'] for item in report.get('active', [])],
        'overdue': [item['case'] for item in report.get('overdue', [])],
    }
    target = Path(path)
    target.parent.mkdir(parents=True, exist_ok=True)
    with target.open('a', encoding='utf-8') as stream:
        stream.write(json.dumps(entry, ensure_ascii=False, sort_keys=True) + '\n')
    return entry


def load_history(path=HISTORY):
    rows = []
    target = Path(path)
    if not target.exists():
        return rows
    for line in target.read_text(encoding='utf-8').splitlines():
        line = line.strip()
        if not line:
            continue
        try:
            row = json.loads(line)
        except ValueError:
            continue
        if row.get('schema') == HISTORY_SCHEMA and row.get('date'):
            rows.append(row)
    return rows


def gate_failure(overdue, fail_on_overdue=False):
    """30 天窗口门：显式要求时，存在超期隔离项即失败。"""
    return bool(fail_on_overdue and overdue)


def history(path=HISTORY, days=30, day=None):
    """汇总最近 days 个自然日（含当天）的 flake 历史。"""
    if days < 1:
        raise ValueError('history window must be at least one day')
    day = day or today()
    cutoff = day - datetime.timedelta(days=days - 1)
    rows = [row for row in load_history(path)
            if cutoff.isoformat() <= row['date'] <= day.isoformat()]
    rates = [row.get('flake_rate', 0.0) for row in rows]
    days_covered = sorted({row['date'] for row in rows})
    latest = max(rows, key=lambda row: row['date']) if rows else None
    return {
        'schema': 'spiritfoxos-flake-history-summary-v1',
        'window_days': days,
        'from': cutoff.isoformat(),
        'to': day.isoformat(),
        'runs': len(rows),
        'days_covered': len(days_covered),
        'missing_days': max(days - len(days_covered), 0),
        'max_flake_rate': round(max(rates), 4) if rates else 0.0,
        'mean_flake_rate': round(sum(rates) / len(rates), 4) if rates else 0.0,
        'latest_flake_rate': latest.get('flake_rate', 0.0) if latest else 0.0,
        'quarantined_cases': sorted({case for row in rows for case in row.get('quarantined_cases', [])}),
        'active': sorted({case for row in rows for case in row.get('active', [])}),
        'overdue': sorted({case for row in rows for case in row.get('overdue', [])}),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--check', action='store_true', help='校验隔离清单')
    parser.add_argument('--report', action='store_true', help='从当前测试结果生成 flake 报告并追加历史')
    parser.add_argument('--results', default='build/results', help='测试结果目录')
    parser.add_argument('--json', default='build/flake-report.json', help='报告输出路径')
    parser.add_argument('--history', type=int, metavar='DAYS', help='输出最近 DAYS 天的 flake 历史摘要')
    parser.add_argument('--history-file', default=str(HISTORY), help='历史文件路径')
    parser.add_argument('--fail-on-overdue', action='store_true',
                        help='存在超期隔离项时返回非零（30 天窗口门）')
    parser.add_argument('--active', action='store_true', help='列出仍在隔离期的用例')
    args = parser.parse_args()
    problems = validate(load(), manifest_cases())
    active = active_entries()
    overdue = overdue_entries()
    if args.active:
        for entry in active:
            print(entry['case'] + '\t' + entry['owner'] + '\t' + entry['due'])
    if args.report:
        report = write_report(args.results, args.json)
        record(report, args.history_file)
        print('flake report: total={0} quarantined={1} rate={2:.2%} active={3} overdue={4}'.format(
            report['total_cases'], report['quarantined'], report['flake_rate'],
            len(report['active']), len(report['overdue'])))
    if args.history is not None:
        summary = history(args.history_file, args.history)
        print('flake history: window={0}d runs={1} days={2} missing={3} '
              'rate(latest/mean/max)={4:.2%}/{5:.2%}/{6:.2%}'.format(
                  summary['window_days'], summary['runs'], summary['days_covered'],
                  summary['missing_days'], summary['latest_flake_rate'],
                  summary['mean_flake_rate'], summary['max_flake_rate']))
        print('  quarantined: ' + (', '.join(summary['quarantined_cases']) or '(none)'))
        print('  active: ' + (', '.join(summary['active']) or '(none)'))
        print('  overdue: ' + (', '.join(summary['overdue']) or '(none)'))
    if problems:
        print('FLAKE QUARANTINE FAILED:')
        for problem in problems:
            print('  ' + problem)
        return 1
    if gate_failure(overdue, args.fail_on_overdue):
        print('FLAKE OVERDUE GATE FAILED: overdue=' + str(len(overdue)))
        for entry in overdue:
            print('  overdue: ' + entry['case'] + ' owner=' + entry['owner']
                  + ' due=' + entry['due'])
        return 1
    print('FLAKE QUARANTINE PASSED: active={0} overdue={1}'.format(len(active), len(overdue)))
    for entry in overdue:
        print('  overdue: ' + entry['case'] + ' owner=' + entry['owner']
              + ' due=' + entry['due'] + '（已自动回到门禁）')
    return 0


if __name__ == '__main__':
    sys.exit(main())
