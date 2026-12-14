#!/usr/bin/env python3
"""DOOM WAD 资产校验与获取。

WAD 不入库：默认只校验 build/doom1.wad 的 SHA-256，缺失时打印获取说明。
--fetch 从固定镜像下载共享版 DOOM1.WAD（shareware，可自由分发），
--placeholder 生成只含 IWAD 头的占位文件，仅用于验证加载器路径。
"""
import argparse
import hashlib
import struct
import sys
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WAD = ROOT / 'build' / 'doom1.wad'
DOOM1_SHA256 = '1d7d43be501e67d927e415e0b8f3e29c3bf33075e859721816f652a526cac771'
SOURCES = [
    'https://gh-proxy.com/https://raw.githubusercontent.com/samrude005/doom1.wad/master/doom1.wad',
    'https://raw.githubusercontent.com/samrude005/doom1.wad/master/doom1.wad',
]


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def check():
    if not WAD.exists():
        print('DOOM: missing ' + str(WAD))
        print('DOOM: run "python3 tools/doom_asset.py --fetch" (shareware DOOM1.WAD, '
              'SHA-256 ' + DOOM1_SHA256 + ')')
        return 1
    value = digest(WAD)
    if value != DOOM1_SHA256:
        print('DOOM: checksum mismatch for ' + str(WAD))
        print('DOOM: expected ' + DOOM1_SHA256 + ', got ' + value)
        return 1
    print('DOOM: WAD OK (' + str(WAD.stat().st_size) + ' B, sha256 ' + value + ')')
    return 0


def fetch():
    WAD.parent.mkdir(parents=True, exist_ok=True)
    for url in SOURCES:
        try:
            print('DOOM: fetching ' + url, flush=True)
            with urllib.request.urlopen(url, timeout=120) as response:
                data = response.read()
        except Exception as error:  # 网络不可用时继续尝试下一个镜像
            print('DOOM: fetch failed: ' + str(error), flush=True)
            continue
        candidate = WAD.with_suffix('.part')
        candidate.write_bytes(data)
        if hashlib.sha256(data).hexdigest() != DOOM1_SHA256:
            candidate.unlink(missing_ok=True)
            print('DOOM: checksum mismatch, discarding download', flush=True)
            continue
        candidate.replace(WAD)
        return check()
    print('DOOM: could not obtain the WAD; place a shareware DOOM1.WAD at ' + str(WAD))
    return 1


def placeholder():
    """只含 IWAD 头与空目录：验证 WAD 打开/枚举路径，不计入 D0 完成。"""
    WAD.parent.mkdir(parents=True, exist_ok=True)
    WAD.write_bytes(b'IWAD' + struct.pack('<II', 0, 12))
    print('DOOM: placeholder WAD written to ' + str(WAD) + ' (loader smoke only)')
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--fetch', action='store_true', help='download and verify DOOM1.WAD')
    parser.add_argument('--placeholder', action='store_true', help='write an empty IWAD header')
    args = parser.parse_args()
    if args.fetch:
        return fetch()
    if args.placeholder:
        return placeholder()
    return check()


if __name__ == '__main__':
    sys.exit(main())
