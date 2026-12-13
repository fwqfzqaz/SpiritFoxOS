"""从源码常量、ABI 快照生成文档事实块。

事实唯一来源：
  * tests/host/limits_probe.c        内核与文件系统声明上限
  * tools/build.py                   POSIX 运行时导出表
  * tools/package/sfpack.py           包导入/导出表宽度
  * abi/x86_64-current.json          ABI 条目数

用法：
    python3 tools/docs_facts.py --write   # 刷新文档中的事实块
    python3 tools/docs_facts.py --check   # 校验事实块是否陈旧
    python3 tools/docs_facts.py --json    # 输出事实 JSON
"""
import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import build

BEGIN = '<!-- BEGIN GENERATED:limits -->'
END = '<!-- END GENERATED:limits -->'
TARGETS = [
    ('README.md', '## 架构'),
    ('docs/architecture/OVERVIEW.md', '## 5. 当前硬上限'),
    ('docs/project/STATUS.md', '## 2. 当前上限与下一档目标'),
    ('docs/project/GOALS.md', '## 6. 当前能力与目标差距'),
    ('docs/project/ROADMAP.md', '## 2. 当前上限基线'),
]

FOOTPRINT_BEGIN = '<!-- BEGIN GENERATED:footprint -->'
FOOTPRINT_END = '<!-- END GENERATED:footprint -->'
FOOTPRINT_TARGETS = [
    ('docs/project/STATUS.md', '## 2. 当前上限与下一档目标'),
    ('docs/project/ROADMAP.md', '## 2. 当前上限基线'),
]


def probe_limits():
    exe = ROOT / 'build' / ('limits_probe' + build.EXE)
    flags = ['-target', build.HOST, '-g0', '-O2', '-Wall', '-Wextra', '-Werror',
             '-DSF_HOST_TEST', '-Wno-unused-parameter', '-Iinclude', '-Ibuild',
             '-Ivendor/monocypher']
    build.run([*flags, 'tests/host/limits_probe.c', '-o', str(exe)])
    proc = subprocess.run([str(exe)], cwd=ROOT, capture_output=True, text=True)
    if proc.returncode:
        raise SystemExit('limits probe failed: ' + proc.stderr)
    values = {}
    for line in proc.stdout.splitlines():
        if line.startswith('LIMIT '):
            key, _, raw = line[len('LIMIT '):].partition('=')
            values[key] = int(raw)
    return values


def count_posix_exports():
    text = (ROOT / 'tools' / 'build.py').read_text(encoding='utf-8')
    match = re.search(r'posix_exports\s*=\s*\[(.*?)\]', text, re.S)
    if not match:
        raise SystemExit('cannot locate posix_exports in tools/build.py')
    return len(re.findall(r"'([^']+)'", match.group(1)))


def table_width(path, function):
    text = (ROOT / 'tools' / 'package' / 'sfpack.py').read_text(encoding='utf-8')
    match = re.search(function + r'[\s\S]{0,400}?1\s*<=\s*len\([^)]*\)\s*<=\s*(\d+)', text)
    return int(match.group(1)) if match else None


def collect():
    limits = probe_limits()
    abi = json.loads((ROOT / 'abi' / 'x86_64-current.json').read_text(encoding='utf-8'))
    facts = {
        'tasks': limits['sf_max_tasks'],
        'threads': limits['sf_max_threads'],
        'cpus': limits['sf_max_cpus'],
        'caps': limits['sf_cap_limit_max'],
        'endpoints': limits['sf_endpoint_slots'],
        'msg_bytes': limits['sf_msg_bytes'],
        'ns_nodes': limits['sf_ns_node_max'],
        'rw_volume_mib': limits['sf_rw_max_volume_bytes'] // (1024 * 1024),
        'rw_inodes': limits['sf_rw_max_inodes'],
        'net_conns': limits['sf_net_conn_max'],
        'net_payload_bytes': limits['sf_net_payload_max'],
        'image_mib': limits['sf_image_max'] // (1024 * 1024),
        'kernel_pool_mib': limits['sf_kernel_pool_bytes'] // (1024 * 1024),
        'ram_map_mib': limits['sf_ram_map_limit_bytes'] // (1024 * 1024),
        'abi_entries': len(abi['values']),
        'posix_exports': count_posix_exports(),
        'imports_max': table_width('sfpack.py', r'def native_imports'),
        'exports_max': table_width('sfpack.py', r'def native_exports'),
    }
    return facts


ROWS = [
    ('任务槽 `SF_MAX_TASKS`', 'tasks', ''),
    ('线程槽 `SF_MAX_THREADS`', 'threads', ''),
    ('CPU 核上限 `SF_MAX_CPUS`', 'cpus', ''),
    ('每任务能力句柄 `SF_CAP_LIMIT_MAX`', 'caps', ''),
    ('端点槽 `SF_ENDPOINT_SLOTS`', 'endpoints', ''),
    ('IPC 消息上限 `SF_MSG_BYTES`', 'msg_bytes', 'B'),
    ('命名空间节点 `SF_NS_NODE_MAX`', 'ns_nodes', ''),
    ('SFRWFS1 卷容量 `SF_RW_MAX_BLOCKS`', 'rw_volume_mib', 'MiB'),
    ('SFRWFS1 inode `SF_RW_MAX_INODES`', 'rw_inodes', ''),
    ('网络连接 `SF_NET_CONN_MAX`', 'net_conns', ''),
    ('网络载荷 `SF_NET_CONN_PAYLOAD_MAX`', 'net_payload_bytes', 'B'),
    ('应用镜像上限 `SF_IMAGE_MAX`', 'image_mib', 'MiB'),
    ('ABI 快照条目', 'abi_entries', ''),
    ('POSIX 运行时导出', 'posix_exports', ''),
    ('包导入项上限 `native_imports`', 'imports_max', ''),
    ('包导出项上限 `native_exports`', 'exports_max', ''),
]


def render(facts):
    lines = [
        BEGIN,
        '<!-- 由 `python3 tools/docs_facts.py --write` 生成；来源：tests/host/limits_probe.c、'
        'tools/build.py、tools/package/sfpack.py、abi/x86_64-current.json。请勿手改。 -->',
        '| 事实 | 当前值 |',
        '| --- | --- |',
    ]
    for label, key, unit in ROWS:
        value = facts.get(key)
        if value is None:
            continue
        lines.append('| ' + label + ' | ' + str(value) + (' ' + unit if unit else '') + ' |')
    lines.append(END)
    return '\n'.join(lines)


def load_footprint():
    import footprint
    return footprint.load_baseline()


def render_footprint(baseline):
    kernel = baseline['kernel']
    rows = [
        ('内核 text', kernel['text_bytes']),
        ('内核 rodata', kernel['rodata_bytes']),
        ('内核 data', kernel['data_bytes']),
        ('内核 BSS', kernel['bss_bytes']),
        ('内核映射合计', kernel['mapped_bytes']),
    ]
    lines = [
        FOOTPRINT_BEGIN,
        '<!-- 由 `python3 tools/docs_facts.py --write` 生成；来源：tests/footprint-baseline.json。'
        '请勿手改；更新基线需显式提交 `python3 tools/footprint.py --write-baseline` 的产物。 -->',
        '| 足迹 | 基线值 |',
        '| --- | --- |',
    ]
    for label, value in rows:
        lines.append('| ' + label + ' | ' + str(value) + ' B |')
    init = baseline.get('init')
    if init:
        lines.append('| `sf-init` 映像 / 清单声明 | ' + str(init['image_bytes']) + ' B / '
                     + str(init['declared_bytes']) + ' B |')
    lines.append('')
    lines.append('| 模块 | 代码段 | 常驻页 |')
    lines.append('| --- | --- | --- |')
    for name, item in sorted(baseline.get('modules', {}).items()):
        lines.append('| `' + name + '` | ' + str(item['code_bytes']) + ' B | '
                     + str(item['resident_pages']) + ' |')
    lines.append(FOOTPRINT_END)
    return '\n'.join(lines)


def _write_block(text, block, begin, end, anchor):
    if begin in text:
        start = text.index(begin)
        stop = text.index(end, start) + len(end)
        return text[:start] + block + text[stop:]
    lines = text.splitlines()
    idx = next((i for i, line in enumerate(lines) if line.startswith(anchor)), None)
    if idx is None:
        return text.rstrip() + '\n\n' + block + '\n'
    lines[idx + 1:idx + 1] = ['', block, '']
    return '\n'.join(lines) + '\n'


def _check_block(text, block, begin, end):
    if begin not in text or end not in text:
        return '缺少生成事实块'
    start = text.index(begin)
    stop = text.index(end, start) + len(end)
    return None if text[start:stop] == block else '事实块已过期'


def replace_block(text, block):
    start = text.index(BEGIN)
    stop = text.index(END, start) + len(END)
    return text[:start] + block + text[stop:]


def write_docs(facts):
    changed = []
    for rel, anchor in TARGETS:
        path = ROOT / rel
        text = path.read_text(encoding='utf-8')
        block = render(facts)
        if BEGIN in text:
            new = replace_block(text, block)
        else:
            lines = text.splitlines()
            idx = next((i for i, line in enumerate(lines) if line.startswith(anchor)), None)
            if idx is None:
                new = text.rstrip() + '\n\n' + block + '\n'
            else:
                lines[idx + 1:idx + 1] = ['', block, '']
                new = '\n'.join(lines) + '\n'
        if new != text:
            path.write_text(new, encoding='utf-8')
            changed.append(rel)
    return changed


def check_docs(facts):
    problems = []
    block = render(facts)
    for rel, _ in TARGETS:
        text = (ROOT / rel).read_text(encoding='utf-8')
        if BEGIN not in text or END not in text:
            problems.append(rel + ': 缺少生成事实块，运行 python3 tools/docs_facts.py --write')
            continue
        start = text.index(BEGIN)
        stop = text.index(END, start) + len(END)
        if text[start:stop] != block:
            problems.append(rel + ': 事实块已过期，运行 python3 tools/docs_facts.py --write')
    return problems


def write_footprint_docs(baseline):
    changed = []
    block = render_footprint(baseline)
    for rel, anchor in FOOTPRINT_TARGETS:
        path = ROOT / rel
        text = path.read_text(encoding='utf-8')
        new = _write_block(text, block, FOOTPRINT_BEGIN, FOOTPRINT_END, anchor)
        if new != text:
            path.write_text(new, encoding='utf-8')
            changed.append(rel)
    return changed


def check_footprint_docs(baseline):
    problems = []
    block = render_footprint(baseline)
    for rel, _ in FOOTPRINT_TARGETS:
        text = (ROOT / rel).read_text(encoding='utf-8')
        issue = _check_block(text, block, FOOTPRINT_BEGIN, FOOTPRINT_END)
        if issue:
            problems.append(rel + ': 足迹事实块' + issue + '，运行 python3 tools/docs_facts.py --write')
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--write', action='store_true', help='刷新文档事实块')
    parser.add_argument('--check', action='store_true', help='校验事实块是否陈旧')
    parser.add_argument('--json', help='把事实写入 JSON 文件')
    args = parser.parse_args()
    facts = collect()
    baseline = load_footprint()
    if args.json:
        (ROOT / args.json).write_text(json.dumps(facts, indent=2, ensure_ascii=False) + '\n',
                                      encoding='utf-8')
    if args.write:
        for rel in write_docs(facts) + write_footprint_docs(baseline):
            print('updated ' + rel)
    problems = (check_docs(facts) + check_footprint_docs(baseline)) if (args.check or not args.write) else []
    for problem in problems:
        print(problem)
    if not args.write:
        print(render(facts))
        print()
        print(render_footprint(baseline))
    return 0 if not problems else 1


if __name__ == '__main__':
    sys.exit(main())
