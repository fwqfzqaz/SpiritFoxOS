"""测试证据流水线：构建、运行用例并聚合 `build/results/`。

测试清单是数据（`tests/manifest.json`），本脚本只做三件事：
1. 按选择器运行用例；
2. 让每个用例写出 `build/results/<name>.json`；
3. 聚合结果，必要时生成供发布门的 `build/test-results.json`。

新增用例只需改 manifest，不需要改编排器。CI 可按 QEMU 分组并行：
`--group baseline|persistence|devices|system`。`--deterministic` 打开 QEMU
固定种子/单 vCPU/固定时钟基准（R8），明确要求多核的启动保留原拓扑。未到期的 flake 隔离用例会被跳过并
记录 `quarantined` 证据，到期后自动回到门禁。
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time
import build
import evidence
import flake
import release_report

ROOT = Path(__file__).resolve().parents[1]
MANIFEST = ROOT / 'tests' / 'manifest.json'
QEMU_GROUPS = ('baseline', 'persistence', 'devices', 'system')
LOG_TAIL = 60

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--skip-build', action='store_true', help='复用已有构建产物')
parser.add_argument('--host-only', action='store_true', help='只跑宿主与集成测试')
parser.add_argument('--group', action='append', choices=QEMU_GROUPS + ('host', 'integration'),
                    help='只运行指定分组；可重复指定')
parser.add_argument('--aggregate-only', action='store_true',
                    help='不运行测试，只聚合已有 build/results/ 并校验完整性')
parser.add_argument('--only', action='append', metavar='NAME',
                    help='只运行指定用例名；可重复指定（便于本地复现单个场景）')
parser.add_argument('--list', action='store_true', help='列出用例后退出')
parser.add_argument('--deterministic', action='store_true',
                    help='QEMU 默认单 vCPU、固定 icount/时钟/种子，多核行保留拓扑，依赖实际计时的启动省略 icount')
args = parser.parse_args()


def load_manifest():
    data = json.loads(MANIFEST.read_text(encoding='utf-8'), object_pairs_hook=evidence.unique_object)
    if not isinstance(data, dict) or data.get('schema') != 'spiritfoxos-test-manifest-v1':
        raise SystemExit('unsupported test manifest schema in ' + str(MANIFEST))
    return data


def all_cases(manifest):
    groups = manifest['groups']
    return [*groups['host'], *groups['integration'], *groups['qemu']]


def case_types(manifest):
    """Bind each unique case to its declared manifest section and QEMU group."""
    groups = manifest.get('groups') if isinstance(manifest, dict) else None
    if not isinstance(groups, dict) or set(groups) != {'host', 'integration', 'qemu'}:
        raise ValueError('test manifest must declare host, integration and qemu')
    types = {}
    for kind, rows in groups.items():
        if not isinstance(rows, list):
            raise ValueError('test manifest section is not an array: ' + kind)
        for row in rows:
            name = row.get('name') if isinstance(row, dict) else None
            if not isinstance(name, str) or not name or name in types:
                raise ValueError('missing or duplicate manifest case: ' + str(name))
            group = row.get('group')
            if row.get('kind') != kind or group not in (QEMU_GROUPS if kind == 'qemu' else (None,)):
                raise ValueError('invalid manifest kind/group: ' + name)
            types[name] = (kind, group)
    if not types:
        raise ValueError('empty test manifest')
    return types


def selected_cases(manifest):
    if args.only:
        names = set(args.only)
        return [c for c in all_cases(manifest) if c['name'] in names]
    if args.group:
        wanted = set(args.group)
        cases = []
        if 'host' in wanted:
            cases += manifest['groups']['host']
        if 'integration' in wanted:
            cases += manifest['groups']['integration']
        cases += [c for c in manifest['groups']['qemu'] if c.get('group') in wanted]
        return cases
    if args.host_only:
        return [*manifest['groups']['host'], *manifest['groups']['integration']]
    return all_cases(manifest)


def clean_stale(name):
    for path in (evidence.result_path(name), evidence.log_path(name)):
        path.unlink(missing_ok=True)


def run_captured(name, command, cwd=ROOT):
    started = time.monotonic()
    proc = subprocess.run(command, cwd=cwd, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, encoding='utf-8', errors='replace',
                          env={**os.environ, 'PYTHONIOENCODING': 'utf-8'})
    elapsed = time.monotonic() - started
    log = evidence.log_path(name)
    log.parent.mkdir(parents=True, exist_ok=True)
    log.write_text(proc.stdout or '', encoding='utf-8', errors='replace')
    return proc.returncode, elapsed, proc.stdout or ''


def print_tail(name, output):
    lines = output.rstrip().splitlines()
    if len(lines) > LOG_TAIL:
        print('... ' + name + ' 前 ' + str(len(lines) - LOG_TAIL) + ' 行已写入日志 ...')
        lines = lines[-LOG_TAIL:]
    if lines:
        print('\n'.join(lines))


def run_host(case):
    name = case['name']
    flags = ['-target', build.HOST, '-g0', '-O2', '-Wall', '-Wextra', '-Werror',
             '-DSF_HOST_TEST', '-DSF_MAX_TASKS=32', '-DSF_MAX_THREADS=64']
    if case.get('no_unused'):
        flags.append('-Wno-unused-parameter')
    if case.get('include_services'):
        flags.append('-Iservices')
    sources = list(case['sources'])
    if case.get('crypto'):
        sources += build.CRYPTO
    command = [*flags, '-Iinclude', '-Ibuild', '-Ivendor/monocypher', *sources,
               build.rust_lib('host'), '-o', 'build/' + name + build.EXE]
    build.run(command)
    exit_code, elapsed, output = run_captured(name, [str(ROOT / ('build/' + name + build.EXE))])
    print_tail(name, output)
    evidence.write_result(name, kind='host', group=None, passed=exit_code == 0,
                          exit_code=exit_code, command=command,
                          duration_s=elapsed, log=evidence.log_path(name).relative_to(ROOT).as_posix())
    return exit_code == 0


def run_script(case):
    name = case['name']
    command = [sys.executable, case['script'], *case.get('args', [])]
    exit_code, elapsed, output = run_captured(name, command)
    print_tail(name, output)
    skipped = evidence.optional_skip(name, case['kind'], case.get('group'), exit_code)
    evidence.write_result(name, kind=case['kind'], group=case.get('group'),
                          passed=exit_code == 0, exit_code=exit_code, command=command,
                          evidence={'skipped': True, 'reason': 'optional DOOM disk missing'} if skipped else None,
                          duration_s=elapsed, log=evidence.log_path(name).relative_to(ROOT).as_posix())
    return exit_code == 0 or skipped


def write_release_evidence(expected, results, summary, failures):
    missing = sorted(expected - set(results))
    unexpected = sorted(set(results) - expected)
    release = {
        'schema': 'spiritfoxos-release-evidence-v1',
        'generated': summary['generated'],
        'complete': not missing and not unexpected,
        'unexpected': unexpected,
        'coverage_complete': not (failures or missing or unexpected) and summary['passed'] == len(expected),
        'missing': missing,
        'failed': failures,
        'summary': summary,
        'results': results,
    }
    (ROOT / 'build' / 'release-evidence.json').write_text(
        json.dumps(release, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
    return release


def aggregate_only(manifest, types=None):
    types = case_types(manifest) if types is None else types
    expected = set(types)
    results = evidence.load_all()
    summary = evidence.write_summary(results, active={e['case']: e for e in flake.active_entries()},
                                     expected=types)
    flake.write_report(evidence.RESULTS, ROOT / 'build' / 'flake-report.json',
                       cases=expected, summary=summary)
    release = write_release_evidence(expected, results, summary, summary['failures'])
    print(json.dumps({k: release[k] for k in ('complete', 'coverage_complete', 'missing', 'unexpected', 'failed')}, indent=2))
    return 0 if release['complete'] and not release['failed'] else 1


def main():
    # A legacy Windows console may not represent text already saved in the UTF-8 log.
    if hasattr(sys.stdout, 'reconfigure'):
        sys.stdout.reconfigure(errors='backslashreplace')
    manifest = load_manifest()
    try:
        types = case_types(manifest)
    except ValueError as exc:
        print('invalid test manifest: ' + str(exc), file=sys.stderr)
        return 1
    if args.list:
        for case in all_cases(manifest):
            print(case['name'] + '\t' + case['kind'] + '\t' + str(case.get('group') or ''))
        return 0
    if args.aggregate_only:
        return aggregate_only(manifest, types)
    unknown = sorted(set(args.only or ()) - set(types))
    if unknown:
        print('unknown test case: ' + ', '.join(unknown), file=sys.stderr)
        return 1

    started = time.time()
    # Trust-policy scenarios rebuild and restore images through nested
    # subprocesses; keep boot selftests enabled for every build in the tree.
    os.environ['SPIRITFOX_BOOT_SELFTEST'] = '1'
    if args.deterministic:
        os.environ['SF_QEMU_DETERMINISTIC'] = '1'
    quarantine = {entry['case']: entry for entry in flake.active_entries()}
    if not args.skip_build:
        # Keep Crypto()/sfcrypto.dll out of this long-lived parent process: on
        # Windows a loaded DLL blocks the trust-policy tests from rebuilding it.
        subprocess.run([sys.executable, str(ROOT / 'tools' / 'build.py')], check=True)

    cases = selected_cases(manifest)
    expected = set(types)
    complete = {c['name'] for c in cases} == expected
    if complete:
        # 完整套件从干净结果目录开始，避免历史证据混入发布门。
        shutil.rmtree(evidence.RESULTS, ignore_errors=True)
    evidence.RESULTS.mkdir(parents=True, exist_ok=True)
    failures = []
    for case in cases:
        clean_stale(case['name'])
        if case['name'] in quarantine:
            entry = quarantine[case['name']]
            print('=== ' + case['name'] + ' === quarantined until ' + entry['due']
                  + ' (' + entry['owner'] + ')', flush=True)
            evidence.write_result(case['name'], kind=case['kind'], group=case.get('group'),
                                  passed=False, exit_code=None,
                                  command=case.get('script') or case.get('sources'),
                                  evidence={'quarantined': True, 'owner': entry['owner'],
                                            'due': entry['due'], 'reason': entry['reason']})
            continue
        print('=== ' + case['name'] + ' ===', flush=True)
        try:
            if case['kind'] == 'host':
                passed = run_host(case)
            else:
                passed = run_script(case)
        except Exception as exc:  # 编译/启动失败也留下证据，而不是中断编排器
            evidence.write_result(case['name'], kind=case['kind'], group=case.get('group'),
                                  passed=False, exit_code=-1, command=case.get('script'),
                                  evidence={'error': str(exc)})
            print(case['name'] + ' FAILED: ' + str(exc), flush=True)
            passed = False
        if not passed:
            failures.append(case['name'])

    results = evidence.load_all() if complete else {
        case['name']: evidence.read_result(case['name']) for case in cases}
    summary = evidence.write_summary(results, active=quarantine, expected=types)
    failed = bool(failures or summary['failures'])
    if complete:
        failures = sorted(set(failures) | set(summary['failures']))
        release = write_release_evidence(expected, results, summary, failures)
        failed = bool(failures or not release['complete'])
        # A failed VM may never write its detail file. Keep the actual case
        # evidence, and invalidate an earlier green report before reading details.
        path = ROOT / 'build/test-results.json'
        result = {'passed': False, 'evidence_complete': False, 'evidence': summary,
                  'failed': failures, 'missing': release['missing'], 'unexpected': release['unexpected'],
                  'coverage_complete': False, 'quarantined': summary['quarantined_cases']}
        path.write_text(
            json.dumps(result, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
        # A quarantined required case has no current-run measurements for the release report.
        if not failed and not summary['quarantined']:
            result = release_report.build_report(started)
            result.update(passed=True, evidence=summary, evidence_complete=True,
                          coverage_complete=release['coverage_complete'])
            path.write_text(
                json.dumps(result, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
        print(json.dumps(result, indent=2, ensure_ascii=False))
    else:
        (ROOT / 'build/test-results.partial.json').write_text(
            json.dumps(summary, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
        print(json.dumps({'partial': True, 'selected': len(cases),
                          'passed': summary['passed'], 'failed': summary['failed'],
                          'skipped': summary['skipped_cases'], 'quarantined': summary['quarantined_cases'],
                          'failures': summary['failures']}, indent=2))
    report = flake.write_report(evidence.RESULTS, ROOT / 'build' / 'flake-report.json',
                                cases={case['name'] for case in cases}, summary=summary)
    flake.record(report)
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
