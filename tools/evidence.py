"""测试证据记录与聚合。

流水线约定：每个测试用例只写 `build/results/<name>.json`，编排器不再逐个
硬编码结果。本模块提供唯一写入/读取入口，发布工具也直接消费这些文件。

结果文件字段：
    schema     固定为 `spiritfoxos-test-result-v1`
    name/kind  用例名与类型（host/integration/qemu）
    group      QEMU 分组（baseline/persistence/devices/system），其它为 null
    command    实际执行命令（便于复现）
    duration_s 墙钟耗时
    exit_code  子进程退出码
    passed     是否通过
    log        对应日志相对路径（`build/results/<name>.log`）
    artifacts  该用例显式声明的证据文件及摘要
    evidence   用例自报的附加证据（数字、标记等）
"""
import hashlib
import json
import os
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RESULTS = ROOT / 'build' / 'results'
SCHEMA = 'spiritfoxos-test-result-v1'


def result_path(name, directory=None):
    return Path(directory or RESULTS) / (name + '.json')


def log_path(name, directory=None):
    return Path(directory or RESULTS) / (name + '.log')


def _sha256(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as handle:
        for block in iter(lambda: handle.read(1 << 20), b''):
            digest.update(block)
    return digest.hexdigest()


def artifact_digests(paths):
    """把证据文件转成 `{相对路径: sha256}`，缺失文件记录为 null。"""
    digests = {}
    for raw in paths or []:
        path = ROOT / raw if not Path(raw).is_absolute() else Path(raw)
        key = path.relative_to(ROOT).as_posix() if path.is_relative_to(ROOT) else str(path)
        digests[key] = _sha256(path) if path.is_file() else None
    return digests


def write_result(name, *, kind, passed, exit_code=0, command=None, group=None,
                 duration_s=None, log=None, artifacts=None, evidence=None,
                 directory=None):
    """原子写入单个用例结果，返回落盘后的字典。"""
    directory = Path(directory or RESULTS)
    directory.mkdir(parents=True, exist_ok=True)
    data = {
        'schema': SCHEMA,
        'name': name,
        'kind': kind,
        'group': group,
        'passed': passed,
        'exit_code': exit_code,
        'command': command,
        'duration_s': round(float(duration_s or 0.0), 2),
        'finished': time.strftime('%Y-%m-%dT%H:%M:%S%z'),
        'log': log,
        'artifacts': artifacts or {},
        'evidence': {} if evidence is None else evidence,
    }
    target = result_path(name, directory)
    tmp = target.with_suffix('.json.tmp')
    tmp.write_text(json.dumps(data, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
    os.replace(tmp, target)
    return data


def unique_object(pairs):
    result = dict(pairs)
    if len(result) != len(pairs):
        raise ValueError('duplicate JSON field')
    return result


def read_result(name, directory=None):
    path = result_path(name, directory)
    try:
        data = json.loads(path.read_text(encoding='utf-8'), object_pairs_hook=unique_object)
        if not isinstance(data, dict) or data.get('schema') != SCHEMA or data.get('name') != name:
            raise ValueError('case schema/name differs from file identity')
        return data
    except FileNotFoundError:
        return None
    except (OSError, ValueError) as exc:
        return {'schema': SCHEMA, 'name': name, 'kind': 'unknown', 'passed': False,
                'error': 'unreadable evidence: ' + str(exc)}


def load_all(directory=None):
    """Index every member by its filename; corrupt members remain visible failures."""
    directory = Path(directory or RESULTS)
    return {p.stem: read_result(p.stem, directory) for p in sorted(directory.glob('*.json'))
            if p.name != 'summary.json'}


def optional_skip(name, kind, group, code):
    return type(code) is int and (name, kind, group, code) == ('qemu_doom_test', 'qemu', 'devices', 77)


def _case_status(name, row, entry, expected):
    meta = row.get('evidence')
    kind, group, code = row.get('kind'), row.get('group'), row.get('exit_code')
    if (row.get('schema') != SCHEMA or row.get('name') != name or 'group' not in row
            or 'exit_code' not in row or not isinstance(meta, dict)
            or ('artifacts' in row and not isinstance(row['artifacts'], dict))
            or 'error' in row or 'error' in meta
            or (expected is not None and expected.get(name) != (kind, group))):
        return 'failed'
    skipped, held = meta.get('skipped', False), meta.get('quarantined', False)
    if type(skipped) is not bool or type(held) is not bool or (skipped and held):
        return 'failed'
    if held or entry is not None:
        if (held and entry and row.get('passed') is False and code is None
                and all(isinstance(entry.get(k), str) and entry[k] and meta.get(k) == entry[k]
                        for k in ('owner', 'due', 'reason'))):
            return 'quarantined'
    elif skipped:
        if row.get('passed') is False and optional_skip(name, kind, group, code):
            return 'skipped'
    elif row.get('passed') is True and type(code) is int and code == 0:
        return 'passed'
    return 'failed'


def summarize(results, active=None, expected=None):
    cases = {}
    for name, row in sorted(results.items()):
        row = row if isinstance(row, dict) else {}
        kind, group = row.get('kind'), row.get('group')
        status = _case_status(name, row, (active or {}).get(name), expected)
        cases[name] = {'kind': kind, 'group': group, 'passed': status == 'passed',
                       'status': status, 'duration_s': row.get('duration_s')}
    failures = [n for n, r in cases.items() if r['status'] == 'failed']
    skipped = [n for n, r in cases.items() if r['status'] == 'skipped']
    quarantined = [n for n, r in cases.items() if r['status'] == 'quarantined']
    return {
        'schema': 'spiritfoxos-test-summary-v1',
        'generated': time.strftime('%Y-%m-%dT%H:%M:%S%z'),
        'total': len(cases),
        'passed': sum(r['passed'] for r in cases.values()),
        'skipped': len(skipped),
        'skipped_cases': skipped,
        'failed': len(failures),
        'failures': failures,
        'quarantined': len(quarantined),
        'quarantined_cases': quarantined,
        'cases': cases,
    }


def write_summary(results=None, directory=None, active=None, expected=None):
    directory = Path(directory or RESULTS)
    results = load_all(directory) if results is None else results
    summary = summarize(results, active, expected)
    target = directory / 'summary.json'
    target.write_text(json.dumps(summary, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
    return summary
