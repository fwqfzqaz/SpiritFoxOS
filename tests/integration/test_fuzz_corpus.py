"""覆盖引导 fuzz 的回归门。

两段证据：
1. 回放 `tests/fuzz/corpus/<target>/` 中固化的样本（历史崩溃/挂起语料）；
2. 记录各目标实际执行的轮数。Linux 使用 fork 隔离，Windows 仅在进程内回放。

Linux CI 的 smoke 由 `python3 tools/fuzz.py --smoke` 承担。
"""
import re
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
    rows = re.findall(r'^FUZZ (\w+) runs=(\d+) corpus=\d+ guards=(\d+) crashes=0 hangs=0$',
                      result.stdout, re.MULTILINE)
    if not rows or any(int(guards) == 0 for _, _, guards in rows):
        print(result.stdout)
        raise SystemExit('missing test results or coverage guards')
    return {name: int(runs) for name, runs, _ in rows}


def main():
    replayed = run(['--replay-only'])
    measured = run(['--seconds', '2'])
    if replayed.keys() != measured.keys():
        raise SystemExit('replay and run target lists differ')
    if sys.platform.startswith('linux') and not all(measured.values()):
        raise SystemExit('Linux regression run received no inputs')
    corpus = ROOT / 'tests' / 'fuzz' / 'corpus'
    samples = sum(1 for name in replayed for path in (corpus / name).iterdir() if path.is_file())
    mode = 'in-process' if sys.platform == 'win32' else 'fork isolated'
    print(f'FUZZ REGRESSION PASS: {len(replayed)} targets replayed {samples} fixed samples; '
          f'generated runs={sum(measured.values())}; {mode}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
