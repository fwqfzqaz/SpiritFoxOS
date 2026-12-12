"""覆盖引导 fuzz：构建自包含 harness、准备种子语料、按时间预算运行。

不是确定性变异测试：`tests/fuzz/harness.c` 用 `-fsanitize-coverage=trace-pc-guard`
收集真实解析器覆盖率，把产生新覆盖的输入回灌语料队列，并在 fork 出的子进程里
执行每次输入以隔离崩溃。语料与崩溃样本落在 `build/fuzz/`，`tests/fuzz/corpus/`
只保存需要长期回归的固定样本。

用法：
  python3 tools/fuzz.py --smoke                     # CI：三个目标合计约 60 秒
  python3 tools/fuzz.py --seconds 600               # nightly：每目标 10 分钟
  python3 tools/fuzz.py --replay-only               # 只回放回归语料
  python3 tools/fuzz.py --target package --seconds 30 --seed 7
"""
import argparse
import hashlib
import shutil
import subprocess
import sys
from pathlib import Path

import build

ROOT = Path(__file__).resolve().parents[1]

FUZZ = ROOT / 'build' / 'fuzz'
SEEDS = FUZZ / 'seeds'
CORPUS = FUZZ / 'corpus'
CRASHES = FUZZ / 'crashes'
OBJECTS = FUZZ / 'obj'

TARGETS = {
    'package': {
        'sources': ['services/package.c', 'vendor/monocypher/monocypher.c',
                    'vendor/monocypher/monocypher-ed25519.c'],
        'target': 'tests/fuzz/target_package.c',
        'max_bytes': 256 * 1024,
        'seeds': ['build/*.sfk', 'build/*.sfmod'],
        'seed_limit': 48,
    },
    'linux_image': {
        'sources': ['services/linux_image.c'],
        'target': 'tests/fuzz/target_linux_image.c',
        'max_bytes': 256 * 1024,
        'seeds': ['build/linux_hello.elf'],
        'seed_limit': 8,
    },
    'sfrwfs': {
        'sources': ['services/sfrw.c'],
        'target': 'tests/fuzz/target_sfrwfs.c',
        'max_bytes': 1024 * 1024,
        'seeds': [],
        'seed_limit': 1,
    },
}


def object_path(target, source):
    return OBJECTS / target / (Path(source).stem + '.o')


def compile_source(target, source, instrumented):
    out = object_path(target, source)
    out.parent.mkdir(parents=True, exist_ok=True)
    args = ['-target', build.HOST, '-g0', '-O2', '-Wall', '-Wextra', '-Werror',
            '-DSF_HOST_TEST', '-DSF_MAX_TASKS=32', '-DSF_MAX_THREADS=64',
            '-Iinclude', '-Ibuild', '-Ivendor/monocypher', '-Iservices', '-Itests/fuzz',
            '-c', source, '-o', str(out)]
    if instrumented:
        args.append('-fsanitize-coverage=trace-pc-guard')
    build.run(args)
    return out


def build_target(name, spec):
    FUZZ.mkdir(parents=True, exist_ok=True)
    # 只对被测解析器与目标适配层插桩；驱动本身不插桩，避免变异循环自身的
    # 分支污染覆盖信号。第三方加密库同样不插桩。
    objects = [compile_source(name, source, not source.startswith('vendor/'))
               for source in spec['sources']]
    objects.append(compile_source(name, spec['target'], True))
    objects.append(compile_source(name, 'tests/fuzz/harness.c', False))
    binary = FUZZ / ('fuzz_' + name + build.EXE)
    build.run(['-target', build.HOST, *[str(obj) for obj in objects],
               build.rust_lib('host'), '-o', str(binary)])
    return binary


def build_sfrwfs_seed():
    """用真实格式化路径生成一个合法 SFRWFS1 卷：没有合法种子时，
    fuzz 永远过不了超级块摘要，覆盖无法推进。"""
    out = SEEDS / 'sfrwfs' / 'volume.img'
    if out.exists():
        return out
    binary = FUZZ / ('make_sfrwfs_seed' + build.EXE)
    if not binary.exists():
        obj = OBJECTS / 'sfrwfs' / 'make_sfrwfs_seed.o'
        plain = OBJECTS / 'sfrwfs' / 'sfrw_plain.o'
        obj.parent.mkdir(parents=True, exist_ok=True)
        build.run(['-target', build.HOST, '-g0', '-O2', '-Wall', '-Wextra', '-Werror',
                   '-DSF_HOST_TEST', '-Iinclude', '-Ibuild', '-Iservices',
                   '-c', 'tests/fuzz/make_sfrwfs_seed.c', '-o', str(obj)])
        build.run(['-target', build.HOST, '-g0', '-O2', '-Wall', '-Wextra', '-Werror',
                   '-DSF_HOST_TEST', '-Iinclude', '-Ibuild', '-Iservices',
                   '-c', 'services/sfrw.c', '-o', str(plain)])
        build.run(['-target', build.HOST, str(plain), str(obj), build.rust_lib('host'),
                   '-o', str(binary)])
    out.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run([str(binary), str(out)], check=True)
    return out


def prepare_seeds(name, spec):
    directory = SEEDS / name
    directory.mkdir(parents=True, exist_ok=True)
    for old in directory.glob('seed-*'):
        old.unlink()
    if name == 'sfrwfs':
        build_sfrwfs_seed()
        return
    total = 0
    seen = set()
    index = 0
    for pattern in spec['seeds']:
        for path in sorted(ROOT.glob(pattern)):
            if index >= spec['seed_limit'] or total > 8 * 1024 * 1024:
                return
            if not path.is_file():
                continue
            data = path.read_bytes()
            digest = hashlib.sha256(data).hexdigest()
            if digest in seen or not data or len(data) > spec['max_bytes']:
                continue
            seen.add(digest)
            (directory / ('seed-%02d' % index)).write_bytes(data)
            total += len(data)
            index += 1


def run_target(name, spec, seconds, seed, replay_only):
    binary = build_target(name, spec)
    crash_dir = CRASHES / name
    shutil.rmtree(crash_dir, ignore_errors=True)
    crash_dir.mkdir(parents=True, exist_ok=True)
    args = [str(binary), '--seed', str(seed), '--max-bytes', str(spec['max_bytes']),
            '--crash-dir', str(crash_dir)]
    if replay_only:
        corpus_dir = ROOT / 'tests' / 'fuzz' / 'corpus' / name
        files = sorted(corpus_dir.glob('*')) if corpus_dir.exists() else []
        for path in files:
            args += ['--replay', str(path)]
        if not files:
            print('fuzz: ' + name + ' 无固定回归语料，跳过回放')
            return 0
    else:
        prepare_seeds(name, spec)
        corpus_dir = CORPUS / name
        corpus_dir.mkdir(parents=True, exist_ok=True)
        args += ['--seconds', str(seconds), '--corpus', str(SEEDS / name),
                 '--corpus', str(corpus_dir), '--save-corpus', str(corpus_dir)]
    proc = subprocess.run(args, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    print(proc.stdout.rstrip())
    crashes = sorted(crash_dir.glob('*'))
    for path in crashes:
        print('fuzz: ' + name + ' 崩溃/挂起样本已保存 ' + str(path.relative_to(ROOT)))
    if proc.returncode or crashes:
        print('fuzz: ' + name + ' FAILED')
        return 1
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--target', action='append', choices=sorted(TARGETS),
                        help='只运行指定目标；可重复指定')
    parser.add_argument('--seconds', type=int, default=60, help='每个目标的运行秒数（默认 60）')
    parser.add_argument('--smoke', action='store_true', help='CI 冒烟：三目标合计约 60 秒')
    parser.add_argument('--replay-only', action='store_true', help='只回放 tests/fuzz/corpus 回归语料')
    parser.add_argument('--seed', type=int, default=20261212, help='确定性 PRNG 种子')
    args = parser.parse_args()
    names = args.target or sorted(TARGETS)
    seconds = 20 if args.smoke else args.seconds
    failures = []
    for name in names:
        if args.replay_only:
            code = run_target(name, TARGETS[name], 0, args.seed, True)
        else:
            code = run_target(name, TARGETS[name], seconds, args.seed, False)
        if code:
            failures.append(name)
    if failures:
        print('fuzz: 失败目标 ' + ', '.join(failures))
        return 1
    print('fuzz: 全部目标通过（' + ', '.join(names) + '）')
    return 0


if __name__ == '__main__':
    sys.exit(main())
