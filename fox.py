#!/usr/bin/env python3
"""SpiritFoxOS 统一入口：`python3 fox.py <命令>`，或直接 `./fox <命令>`。"""
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT / 'tools'))

from fox.cli import main  # noqa: E402  （依赖上面的 sys.path 注入）

if __name__ == '__main__':
    sys.exit(main())
