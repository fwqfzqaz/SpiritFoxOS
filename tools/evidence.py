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
        'passed': bool(passed),
        'exit_code': int(exit_code),
        'command': command,
        'duration_s': round(float(duration_s or 0.0), 2),
        'finished': time.strftime('%Y-%m-%dT%H:%M:%S%z'),
        'log': log,
        'artifacts': artifacts or {},
        'evidence': evidence or {},
    }
    target = result_path(name, directory)
    tmp = target.with_suffix('.json.tmp')
    tmp.write_text(json.dumps(data, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
    os.replace(tmp, target)
    return data


def read_result(name, directory=None):
    path = result_path(name, directory)
    if not path.is_file():
        return None
    return json.loads(path.read_text(encoding='utf-8'))


def load_all(directory=None):
    """读取结果目录，返回 `name -> result`。损坏文件按失败证据保留。"""
    directory = Path(directory or RESULTS)
    results = {}
    if not directory.is_dir():
        return results
    for path in sorted(directory.glob('*.json')):
        if path.name == 'summary.json':
            continue
        try:
            data = json.loads(path.read_text(encoding='utf-8'))
        except (OSError, ValueError) as exc:
            data = {'schema': SCHEMA, 'name': path.stem, 'kind': 'unknown',
                    'passed': False, 'error': 'unreadable evidence: ' + str(exc)}
        results[data.get('name') or path.stem] = data
    return results


def summarize(results):
    cases = {name: {'kind': r.get('kind'), 'group': r.get('group'),
                    'passed': r.get('passed') is True,
                    'duration_s': r.get('duration_s')}
             for name, r in sorted(results.items())}
    failures = sorted(name for name, item in cases.items() if not item['passed'])
    quarantined = sorted(name for name, r in results.items()
                         if (r.get('evidence') or {}).get('quarantined'))
    return {
        'schema': 'spiritfoxos-test-summary-v1',
        'generated': time.strftime('%Y-%m-%dT%H:%M:%S%z'),
        'total': len(cases),
        'passed': len(cases) - len(failures),
        'failed': len(failures),
        'failures': failures,
        'quarantined': len(quarantined),
        'quarantined_cases': quarantined,
        'cases': cases,
    }


def write_summary(results=None, directory=None):
    directory = Path(directory or RESULTS)
    results = load_all(directory) if results is None else results
    summary = summarize(results)
    target = directory / 'summary.json'
    target.write_text(json.dumps(summary, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
    return summary
