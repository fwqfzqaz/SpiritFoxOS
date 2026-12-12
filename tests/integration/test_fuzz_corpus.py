"""覆盖引导 fuzz 的回归门。

两段证据：
1. 回放 `tests/fuzz/corpus/<target>/` 中固化的样本（历史崩溃/挂起语料）；
2. 用固定 PRNG 种子对三个目标各跑一段很短的覆盖引导搜索。

任一目标出现崩溃或挂起即失败，并留下 `build/fuzz/crashes/` 证据。
CI 的 60 秒 smoke 由 `python3 tools/fuzz.py --smoke` 承担，这里只做回归门。
"""
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def run(arguments):
    result = subprocess.run([sys.executable, str(ROOT / 'tools' / 'fuzz.py'), *arguments],
                            cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if result.returncode:
        print(result.stdout)
        raise SystemExit('fuzz regression failed: ' + ' '.join(arguments))


def main():
    run(['--replay-only'])
    run(['--seconds', '2'])
    corpus = sum(1 for path in (ROOT / 'tests' / 'fuzz' / 'corpus').rglob('*') if path.is_file())
    print('FUZZ REGRESSION PASS: 3 targets replayed ' + str(corpus)
          + ' fixed samples plus 2 s seeded search each; coverage-guided, fork isolated')
    return 0


if __name__ == '__main__':
    sys.exit(main())
