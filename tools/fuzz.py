"""覆盖引导 fuzz：构建自包含 harness、准备种子语料、按时间预算运行。

`tests/fuzz/harness.c` 用 `-fsanitize-coverage=trace-pc-guard` 收集解析器覆盖率。
Linux 使用 fork 隔离每次输入，Windows 在进程内回放显式文件。
构建和运行记录保存在 `build/fuzz/`，`tests/fuzz/corpus/` 保存固定样本。

用法：
  python3 tools/fuzz.py --smoke                     # Linux CI 每目标 20 秒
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
        if not build.LINUX:
            # Windows 的回调和 COFF 边界均由 harness.c 提供。Zig 0.13 的
            # Clang 会额外写入本工具链未提供的 UBSan 默认库指令。
            args.append('-fno-autolink')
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


def prepare_seeds(name, spec):
    directory = SEEDS / name
    directory.mkdir(parents=True, exist_ok=True)
    for old in directory.glob('seed-*'):
        old.unlink()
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
    parser.add_argument('--smoke', action='store_true', help='Linux CI 冒烟，每目标 20 秒')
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
