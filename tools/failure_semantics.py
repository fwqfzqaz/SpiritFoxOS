"""失败语义目录门禁（路线图 R8）。

从 `include/sf.h` 与 `include/namespace_protocol.h` 枚举出全部 `SYS_*`/`OP_*`
接口，再要求 `tests/failure-semantics.json` 为每个接口登记：上限、错误码、
回收路径与测试。新增接口若没有进目录，或目录引用不存在的符号/错误码/测试，
门禁失败。生成表写入 `docs/architecture/IMPLEMENTATION.md`。

用法：
    python3 tools/failure_semantics.py --write   # 刷新文档中的失败语义表
    python3 tools/failure_semantics.py --check   # 校验目录与生成表
    python3 tools/failure_semantics.py --json build/failure-semantics.json
"""
import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CATALOG = ROOT / 'tests' / 'failure-semantics.json'
MANIFEST = ROOT / 'tests' / 'manifest.json'
DOC = ROOT / 'docs' / 'architecture' / 'IMPLEMENTATION.md'
ANCHOR = '## 失败语义目录（R8）'
BEGIN = '<!-- BEGIN GENERATED:failure-semantics -->'
END = '<!-- END GENERATED:failure-semantics -->'
SCHEMA = 'spiritfoxos-failure-semantics-v1'
HEADERS = [ROOT / 'include' / 'sf.h', ROOT / 'include' / 'namespace_protocol.h']
CONSTANT_HEADERS = sorted((ROOT / 'include').glob('*.h'))

IDENT = re.compile(r'^[A-Z][A-Z0-9_]*$')


def strip_comments(text):
    text = re.sub(r'/\*.*?\*/', ' ', text, flags=re.S)
    return re.sub(r'//[^\n]*', ' ', text)


def enum_identifiers(text):
    """返回所有 enum 体中的标识符，保持出现顺序。"""
    names = []
    for match in re.finditer(r'\benum\s*\{([^}]*)\}', strip_comments(text), re.S):
        for part in match.group(1).split(','):
            name = part.split('=')[0].strip()
            if IDENT.match(name):
                names.append(name)
    return names


def collect_interfaces():
    """返回 `{符号: 头文件}`，覆盖全部 SYS_* 与 OP_*。"""
    found = {}
    for path in HEADERS:
        text = strip_comments(path.read_text(encoding='utf-8'))
        names = [n for n in enum_identifiers(text) if n.startswith(('SYS_', 'OP_'))]
        names += re.findall(r'^#define\s+((?:SYS|OP)_[A-Z0-9_]+)', text, re.M)
        for name in names:
            found.setdefault(name, path.name)
    return found


def collect_error_codes():
    text = strip_comments((ROOT / 'include' / 'sf.h').read_text(encoding='utf-8'))
    for match in re.finditer(r'\benum\s*\{([^}]*)\}', text, re.S):
        body = match.group(1)
        if 'SF_OK' in body:
            return {n for n in enum_identifiers('enum {' + body + '}') if n.startswith('SF_')}
    raise SystemExit('cannot locate SF_OK error enum in include/sf.h')


def collect_constants():
    names = set()
    for path in CONSTANT_HEADERS:
        text = strip_comments(path.read_text(encoding='utf-8'))
        names.update(re.findall(r'^#define\s+(SF_[A-Z0-9_]+)', text, re.M))
        names.update(n for n in enum_identifiers(text) if n.startswith('SF_'))
    return names


def manifest_cases():
    data = json.loads(MANIFEST.read_text(encoding='utf-8'))
    return {case['name'] for group in data['groups'].values() for case in group}


def package_bounds():
    """包清单导入/导出表宽度，与 tools/package/sfpack.py 的校验保持一致。"""
    text = (ROOT / 'tools' / 'package' / 'sfpack.py').read_text(encoding='utf-8')
    bounds = {}
    for key, function in (('imports_max', r'def native_imports'),
                          ('exports_max', r'def native_exports')):
        match = re.search(function + r'[\s\S]{0,400}?1\s*<=\s*len\([^)]*\)\s*<=\s*(\d+)', text)
        if not match:
            raise SystemExit('cannot locate ' + key + ' bound in tools/package/sfpack.py')
        bounds[key] = int(match.group(1))
    return bounds


def load_catalog():
    return json.loads(CATALOG.read_text(encoding='utf-8'))


def referenced_constants(text):
    return set(re.findall(r'\bSF_[A-Z0-9_]+\b', text))


def validate(catalog, interfaces, errors, constants, tests):
    problems = []
    if catalog.get('schema') != SCHEMA:
        problems.append('目录 schema 不是 ' + SCHEMA)
    groups = catalog.get('groups')
    if not isinstance(groups, list) or not groups:
        return problems + ['目录缺少 groups']
    declared = catalog.get('package')
    actual = package_bounds()
    if not isinstance(declared, dict):
        problems.append('目录缺少 package 包清单上限')
    else:
        for key, value in actual.items():
            if declared.get(key) != value:
                problems.append('包清单上限漂移: {0} 目录={1!r} 实际={2}'.format(
                    key, declared.get(key), value))
    seen = {}
    group_ids = set()
    for group in groups:
        gid = group.get('id')
        if not gid:
            problems.append('组缺少 id')
            continue
        if gid in group_ids:
            problems.append('组 id 重复: ' + gid)
        group_ids.add(gid)
        for field in ('service', 'symbols', 'limit', 'errors', 'reclaim', 'tests'):
            if field not in group:
                problems.append(gid + ' 缺少字段 ' + field)
        symbols = group.get('symbols') or []
        if not symbols:
            problems.append(gid + ' 没有接口符号')
        for name in symbols:
            if name not in interfaces:
                problems.append(gid + ' 引用了不存在的接口 ' + name)
            elif name in seen:
                problems.append(name + ' 同时出现在 ' + seen[name] + ' 与 ' + gid)
            else:
                seen[name] = gid
        for name in group.get('errors') or []:
            if name not in errors:
                problems.append(gid + ' 引用了未定义错误码 ' + name)
        for name in group.get('tests') or []:
            if name not in tests:
                problems.append(gid + ' 引用了未登记测试 ' + name)
        for name in referenced_constants(str(group.get('limit', '')) + ' ' + str(group.get('reclaim', ''))):
            if name not in constants:
                problems.append(gid + ' 引用了未定义常量 ' + name)
    missing = sorted(set(interfaces) - set(seen))
    if missing:
        problems.append('以下接口未登记失败语义: ' + ', '.join(missing))
    return problems


def render(catalog, interfaces):
    lines = [
        BEGIN,
        '<!-- 由 `python3 tools/failure_semantics.py --write` 生成；来源：'
        'tests/failure-semantics.json、include/sf.h、include/namespace_protocol.h、'
        'tools/package/sfpack.py、tests/manifest.json。请勿手改；新增 SYS_*/OP_* 必须先在目录登记。 -->',
        '| 服务 | 接口 | 上限 | 错误码 | 回收路径 | 测试 |',
        '| --- | --- | --- | --- | --- | --- |',
    ]
    for group in catalog['groups']:
        symbols = group['symbols']
        chunks = ['、'.join('`' + s + '`' for s in symbols[i:i + 5])
                  for i in range(0, len(symbols), 5)]
        lines.append('| ' + ' | '.join([
            str(group['service']),
            '<br>'.join(chunks),
            str(group['limit']),
            '、'.join('`' + e + '`' for e in group['errors']),
            str(group['reclaim']),
            '、'.join('`' + t + '`' for t in group['tests']),
        ]) + ' |')
    sys_count = sum(1 for name in interfaces if name.startswith('SYS_'))
    op_count = len(interfaces) - sys_count
    package = catalog['package']
    lines.append('')
    lines.append('包清单上限：导入 ≤ {0}、导出 ≤ {1}（`tools/package/sfpack.py`）。'.format(
        package['imports_max'], package['exports_max']))
    lines.append('目录覆盖 {0} 个 `SYS_*` 与 {1} 个 `OP_*`，共 {2} 组。'.format(
        sys_count, op_count, len(catalog['groups'])))
    lines.append(END)
    return '\n'.join(lines)


def render_block(catalog, interfaces):
    return render(catalog, interfaces)


def _replace_or_insert(text):
    block = render_block(load_catalog(), collect_interfaces())
    if BEGIN in text:
        start = text.index(BEGIN)
        stop = text.index(END, start) + len(END)
        return text[:start] + block + text[stop:]
    lines = text.splitlines()
    idx = next((i for i, line in enumerate(lines) if line.startswith(ANCHOR)), None)
    if idx is None:
        return text.rstrip() + '\n\n' + ANCHOR + '\n\n' + block + '\n'
    lines[idx + 1:idx + 1] = ['', block, '']
    return '\n'.join(lines) + '\n'


def write_docs():
    text = DOC.read_text(encoding='utf-8')
    new = _replace_or_insert(text)
    if new != text:
        DOC.write_text(new, encoding='utf-8')
        return [DOC.relative_to(ROOT).as_posix()]
    return []


def check_docs():
    text = DOC.read_text(encoding='utf-8')
    block = render_block(load_catalog(), collect_interfaces())
    if BEGIN not in text or END not in text:
        return ['docs/architecture/IMPLEMENTATION.md: 缺少失败语义表，'
                '运行 python3 tools/failure_semantics.py --write']
    start = text.index(BEGIN)
    stop = text.index(END, start) + len(END)
    if text[start:stop] != block:
        return ['docs/architecture/IMPLEMENTATION.md: 失败语义表已过期，'
                '运行 python3 tools/failure_semantics.py --write']
    return []


def check_all():
    """目录完整性与生成表新鲜度的统一入口，供 doc_lint 复用。"""
    catalog = load_catalog()
    problems = validate(catalog, collect_interfaces(), collect_error_codes(),
                        collect_constants(), manifest_cases())
    return problems + check_docs()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--write', action='store_true', help='刷新文档中的失败语义表')
    parser.add_argument('--check', action='store_true', help='校验目录与生成表')
    parser.add_argument('--json', help='把目录渲染结果写入 JSON 文件')
    args = parser.parse_args()
    catalog = load_catalog()
    interfaces = collect_interfaces()
    problems = validate(catalog, interfaces, collect_error_codes(),
                        collect_constants(), manifest_cases())
    if args.write and not problems:
        for rel in write_docs():
            print('updated ' + rel)
    if args.check:
        problems += check_docs()
    if args.json:
        payload = {'schema': SCHEMA, 'interfaces': interfaces,
                   'groups': catalog['groups']}
        (ROOT / args.json).write_text(json.dumps(payload, indent=2, ensure_ascii=False) + '\n',
                                      encoding='utf-8')
    if problems:
        print('FAILURE SEMANTICS FAILED:')
        for problem in problems:
            print('  ' + problem)
        return 1
    print('FAILURE SEMANTICS PASSED: {0} 个接口，{1} 组'.format(
        len(interfaces), len(catalog['groups'])))
    return 0


if __name__ == '__main__':
    sys.exit(main())
