"""文档漂移检查。

两类检查：
1. 生成事实块是否与源码/ABI 一致（`--check-generated`）。
2. 当前状态文档中的数字声明是否与事实块矛盾，例如“32 任务”“15 项 POSIX”。

历史章节（`## 5. 历史基线` 等）与带 `≥`/“目标”前缀的目标值不参与比对。
"""
import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import docs_facts
import failure_semantics

FILES = ['README.md', 'docs/project/STATUS.md', 'docs/project/GOALS.md',
         'docs/project/ROADMAP.md', *sorted(
             str(p.relative_to(ROOT)) for p in (ROOT / 'docs/architecture').glob('*.md')
             # IMPLEMENTATION.md 以“当前已用槽位 0”描述运行状态，会被槽位规则误判。
             if p.name != 'IMPLEMENTATION.md')]

RULES = [
    (re.compile(r'每任务\s*(?:0[–-])?(\d+)\s*(?:个)?(?:能力)?(?:句柄|槽)'), ['caps'], '每任务能力句柄'),
    (re.compile(r'每任务能力句柄\s*(\d+)'), ['caps'], '每任务能力句柄'),
    (re.compile(r'(\d+)\s*(?:个)?任务槽'), ['tasks'], '任务槽'),
    (re.compile(r'(\d+)\s*(?:个)?任务\s*/\s*(\d+)\s*(?:个)?线程'), ['tasks', 'threads'], '任务/线程'),
    (re.compile(r'(\d+)\s*(?:个)?线程(?:槽)?'), ['threads'], '线程槽'),
    (re.compile(r'(\d+)\s*(?:个)?端点(?:槽)?'), ['endpoints'], '端点槽'),
    (re.compile(r'(\d+)\s*项\s*POSIX'), ['posix_exports'], 'POSIX 导出'),
    (re.compile(r'(\d+)\s*(?:个)?(?:网络)?连接'), ['net_conns'], '网络连接'),
    (re.compile(r'连接[^\n]{0,16}?(\d+)\s*B\s*载荷'), ['net_payload_bytes'], '网络载荷'),
    (re.compile(r'命名空间节点[^\d]{0,6}(\d+)'), ['ns_nodes'], '命名空间节点'),
    (re.compile(r'ABI\s*(?:快照)?\s*(\d+)\s*项'), ['abi_entries'], 'ABI 条目'),
    (re.compile(r'SFRWFS1 卷[^\d]{0,6}(\d+)\s*MiB'), ['rw_volume_mib'], 'SFRWFS1 卷容量'),
]

TARGET_MARKERS = ('≥', '至少', '目标', '下一档')
HISTORICAL_HEADINGS = ('历史',)


def historical(line, in_history):
    if line.lstrip().startswith('## '):
        return any(marker in line for marker in HISTORICAL_HEADINGS)
    return in_history


def lint_file(path, facts):
    problems = []
    in_history = False
    for number, line in enumerate(path.read_text(encoding='utf-8').splitlines(), 1):
        if line.lstrip().startswith('## '):
            in_history = any(marker in line for marker in HISTORICAL_HEADINGS)
        if in_history or line.lstrip().startswith('- **20'):
            continue
        for pattern, keys, label in RULES:
            for match in pattern.finditer(line):
                prefix = line[max(0, match.start() - 8):match.start()]
                if any(marker in prefix for marker in TARGET_MARKERS):
                    continue
                for index, key in enumerate(keys, 1):
                    raw = match.group(index)
                    if raw is None or key not in facts:
                        continue
                    if int(raw) != int(facts[key]):
                        problems.append(f'{path.relative_to(ROOT)}:{number}: {label} 写的是 {raw}，'
                                        f'事实为 {facts[key]}')
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--check-generated', action='store_true',
                        help='同时校验生成事实块是否陈旧')
    args = parser.parse_args()
    facts = docs_facts.collect()
    problems = []
    if args.check_generated:
        problems += docs_facts.check_docs(facts)
        problems += failure_semantics.check_all()
    for rel in FILES:
        problems += lint_file(ROOT / rel, facts)
    if problems:
        print('DOC LINT FAILED:')
        for problem in problems:
            print('  ' + problem)
        return 1
    print('DOC LINT PASSED: ' + str(len(FILES)) + ' 个文档与事实块一致')
    return 0


if __name__ == '__main__':
    sys.exit(main())
