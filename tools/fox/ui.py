"""终端输出：统一前缀、颜色与详细程度。

非 TTY、`NO_COLOR` 或 `--no-color` 时自动退回纯文本，CI 日志保持可读。
"""
import os
import sys

_verbose = False
_quiet = False
_color = False

RESET = '\033[0m'
DIM = '\033[2m'
RED = '\033[31m'
GREEN = '\033[32m'
YELLOW = '\033[33m'
CYAN = '\033[36m'


def configure(verbose=False, quiet=False, color=None):
    """应用全局开关；color=None 时按 TTY 与 NO_COLOR 自动判断。"""
    global _verbose, _quiet, _color
    _verbose = bool(verbose)
    _quiet = bool(quiet)
    if color is None:
        _color = sys.stdout.isatty() and os.environ.get('NO_COLOR') is None
    else:
        _color = bool(color)


def paint(code, text):
    return code + text + RESET if _color else text


def detail(message):
    """只在 --verbose 下输出，用于命令行回显等诊断信息。"""
    if _verbose and not _quiet:
        print(paint(DIM, '    ' + message), flush=True)


def step(message):
    if not _quiet:
        print(paint(CYAN, '==> ') + message, flush=True)


def info(message):
    if not _quiet:
        print('    ' + message, flush=True)


def ok(message):
    if not _quiet:
        print(paint(GREEN, '[ok] ') + message, flush=True)


def warn(message):
    print(paint(YELLOW, '[!] ') + message, flush=True)


def err(message):
    print(paint(RED, '[x] ') + message, file=sys.stderr, flush=True)


def header(title):
    if not _quiet:
        print('', flush=True)
        print(paint(CYAN, 'SpiritFoxOS') + ' · ' + title, flush=True)
