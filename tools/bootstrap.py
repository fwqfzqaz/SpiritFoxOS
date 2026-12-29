"""Workspace-local tools. No installers, registry changes or global caches."""
import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tarfile
import urllib.request
import zipfile

ROOT = Path(__file__).resolve().parents[1]
STORE = ROOT / '.tools'
LINUX = os.uname().sysname == 'Linux' if hasattr(os, 'uname') else False
ZIG_BIN = STORE / 'zig' / ('zig' if LINUX else 'zig.exe')
# The publisher rotates builds out of the top-level Windows directory.
QEMU_WINDOWS_URL = 'https://qemu.weilnetz.de/w64/2026/qemu-w64-setup-20260729.exe'
QEMU_WINDOWS_SHA512 = (
    'be7b21c9cc3a2b4e09438237b7dc36ce23e805e9d45f60cfa64f317b08f4a24f'
    '029c7b0203a4535c0c54cb17c364adc0de0410f2c27e31f8dbebf7d58de153e4'
)


def fetch(url, name, digest=None, algorithm='sha256'):
    target = STORE / name
    if not target.exists():
        print('Downloading', url, flush=True)
        urllib.request.urlretrieve(url, target)
    if digest and hashlib.new(algorithm, target.read_bytes()).hexdigest() != digest:
        target.unlink()
        raise ValueError('Checksum mismatch: ' + name)
    return target


def zig():
    if ZIG_BIN.exists():
        return
    index = json.load(urllib.request.urlopen('https://ziglang.org/download/index.json'))
    item = index['0.13.0']['x86_64-linux' if LINUX else 'x86_64-windows']
    if LINUX:
        archive = fetch(item['tarball'], 'zig.tar.xz', item['shasum'])
        with tarfile.open(archive) as t:
            t.extractall(STORE, filter='data')
    else:
        archive = fetch(item['tarball'], 'zig.zip', item['shasum'])
        with zipfile.ZipFile(archive) as z:
            z.extractall(STORE)
    prefix = next(STORE.glob('zig-*'))
    prefix.rename(STORE / 'zig')
    print('Zig ready', flush=True)


def qemu():
    if LINUX:
        import shutil
        system = shutil.which('qemu-system-x86_64')
        firmware = None
        for base in ('/usr/share/ovmf/x64', '/usr/share/OVMF', '/usr/share/edk2/x64'):
            for code_name, vars_name in (('OVMF_CODE.4m.fd', 'OVMF_VARS.4m.fd'),
                                         ('OVMF_CODE_4M.fd', 'OVMF_VARS_4M.fd'),
                                         ('OVMF_CODE.fd', 'OVMF_VARS.fd')):
                code, vars_ = Path(base) / code_name, Path(base) / vars_name
                if code.exists() and vars_.exists():
                    firmware = (code, vars_)
                    break
            if firmware:
                break
        if not system or not firmware:
            raise RuntimeError('Linux needs qemu-system-x86_64 and OVMF (ovmf package) installed')
        print('Using system QEMU', system, flush=True)
        return
    if (STORE / 'qemu' / 'qemu-system-x86_64.exe').exists():
        return
    archive = fetch(QEMU_WINDOWS_URL, 'qemu.exe', QEMU_WINDOWS_SHA512, 'sha512')
    seven = fetch('https://www.7-zip.org/a/7zr.exe', '7zr.exe', '256feca8e274e5da655e2a284fabafd9f554365eb164862089dacd4e8276d282')
    extra = fetch('https://www.7-zip.org/a/7z2301-extra.7z', '7z-extra.7z', 'db3a1cbe57a26fac81b65c6a2d23feaecdeede3e4c1fe8fb93a7b91d72d1094c')
    subprocess.run([str(seven), 'x', str(extra), '-o' + str(STORE / '7zip'), '-y'], check=True, stdout=subprocess.DEVNULL)
    full = fetch('https://www.7-zip.org/a/7z2301-x64.exe', '7z-full.exe', '26cb6e9f56333682122fafe79dbcdfd51e9f47cc7217dccd29ac6fc33b5598cd')
    subprocess.run([str(STORE / '7zip' / '7za.exe'), 'x', str(full), '-o' + str(STORE / '7zip-full'), '-y'], check=True, stdout=subprocess.DEVNULL)
    subprocess.run([str(STORE / '7zip-full' / '7z.exe'), 'x', str(archive), '-o' + str(STORE / 'qemu'), '-y'], check=True, stdout=subprocess.DEVNULL)
    print('QEMU ready', flush=True)


def crypto():
    dest = ROOT / 'vendor' / 'monocypher'
    if (dest / 'monocypher.c').exists():
        return
    base = 'https://monocypher.org/download/monocypher-4.0.3'
    digest = urllib.request.urlopen(base + '.tar.gz.sha512').read().decode().split()[0]
    archive = fetch(base + '.tar.gz', 'monocypher.tar.gz', digest, 'sha512')
    dest.mkdir(parents=True, exist_ok=True)
    with tarfile.open(archive) as t:
        for member in t.getmembers():
            name = Path(member.name).name
            if name in ('monocypher.c', 'monocypher.h', 'monocypher-ed25519.c', 'monocypher-ed25519.h', 'LICENCE.md'):
                (dest / name).write_bytes(t.extractfile(member).read())
    print('Monocypher ready', flush=True)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--host-only', action='store_true',
                        help='Prepare Zig and Monocypher without a QEMU/OVMF runtime')
    args = parser.parse_args(argv)
    STORE.mkdir(exist_ok=True)
    (ROOT / '.cache').mkdir(exist_ok=True)
    os.environ['TEMP'] = os.environ['TMP'] = str(ROOT / '.cache')
    actions = [zig, crypto] if args.host_only else [zig, qemu, crypto]
    with concurrent.futures.ThreadPoolExecutor(max_workers=len(actions)) as pool:
        for _ in pool.map(lambda action: action(), actions):
            pass


if __name__ == '__main__':
    main()
