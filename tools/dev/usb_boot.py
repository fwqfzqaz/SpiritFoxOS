r"""把 SpiritFoxOS 部署到 U 盘，并在真机重启后回收 U 盘上的启动日志。

只操作 U 盘的 FAT32 启动分区，不写分区表、不做 dd：UEFI 固件会直接
寻找 \EFI\BOOT\BOOTX64.EFI。挂载/卸载走 udisksctl，因此不需要 root。

用法（仓库根目录）：
  python3 tools/dev/usb_boot.py status
  python3 tools/dev/usb_boot.py deploy [--device /dev/sdc1] [--build]
  python3 tools/dev/usb_boot.py collect [--device /dev/sdc1]

deploy 会写入 BUILDINFO.TXT；collect 会把 BUILDINFO.TXT 复制到
build/usb-logs/<时间戳>/ 并打印。
"""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from datetime import datetime
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ESP = ROOT / 'build' / 'esp'
EFI_SOURCE = ESP / 'EFI' / 'BOOT' / 'BOOTX64.EFI'
LOG_ARCHIVE = ROOT / 'build' / 'usb-logs'
PROTECTED_MOUNTS = ('/', '/boot', '/boot/efi', '/home', '/usr', '/var', '/opt')
BUILDINFO = 'BUILDINFO.TXT'


def run(args, check=True, env=None, cwd=None):
    result = subprocess.run(args, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            env=env, cwd=cwd)
    if check and result.returncode:
        raise RuntimeError('命令失败: {0}\n{1}'.format(' '.join(args), result.stdout.strip()))
    return result


def block_devices():
    result = run(['lsblk', '-J', '-o', 'NAME,PATH,TYPE,FSTYPE,TRAN,RM,SIZE,LABEL,MOUNTPOINT,MODEL,SERIAL'])
    return json.loads(result.stdout)['blockdevices']


def _truthy(value):
    return value in (True, 1, '1', 'true', 'True')


def _children(device):
    return device.get('children') or []


def _is_protected(device):
    points = []
    stack = [device]
    while stack:
        item = stack.pop()
        if item.get('mountpoint'):
            points.append(item['mountpoint'])
        stack.extend(_children(item))
    for point in points:
        for protected in PROTECTED_MOUNTS:
            if point == protected or (protected != '/' and point.startswith(protected + '/')):
                return True
    return False


def usb_targets():
    """返回可部署的 U 盘 FAT32 分区候选。"""
    found = []
    for disk in block_devices():
        if disk.get('type') != 'disk':
            continue
        if not _truthy(disk.get('rm')) and disk.get('tran') != 'usb':
            continue
        if _is_protected(disk):
            continue
        for part in _children(disk):
            if part.get('type') != 'part' or part.get('fstype') != 'vfat':
                continue
            found.append({
                'disk': disk.get('path'),
                'partition': part.get('path'),
                'size': part.get('size'),
                'label': part.get('label') or '',
                'model': disk.get('model') or '',
                'mountpoint': part.get('mountpoint') or '',
            })
    return found


def pick_target(device=None):
    candidates = usb_targets()
    if device:
        device = str(Path(device).resolve())
        for candidate in candidates:
            if device in (candidate['partition'], candidate['disk']):
                return candidate
        raise RuntimeError('{0} 不是可用的 U 盘 FAT32 分区；候选: {1}'.format(
            device, ', '.join(c['partition'] for c in candidates) or '无'))
    if not candidates:
        raise RuntimeError('未找到可写的 U 盘 FAT32 分区（需要 USB 可移动磁盘）')
    if len(candidates) > 1:
        listing = '\n'.join('  {0}  {1}  {2} {3}'.format(
            c['partition'], c['size'], c['model'], c['label']) for c in candidates)
        raise RuntimeError('发现多个候选，请用 --device 指定:\n' + listing)
    return candidates[0]


def current_mountpoint(partition):
    for disk in block_devices():
        for part in _children(disk):
            if part.get('path') == partition:
                return part.get('mountpoint') or ''
    return ''


def mount(partition, readonly=False):
    point = current_mountpoint(partition)
    if point:
        return point, False
    args = ['udisksctl', 'mount', '-b', partition]
    if readonly:
        args += ['--options', 'ro']
    result = run(args)
    marker = ' at '
    for line in result.stdout.splitlines():
        if marker in line:
            return line.split(marker, 1)[1].strip(), True
    point = current_mountpoint(partition)
    if not point:
        raise RuntimeError('挂载失败: ' + result.stdout.strip())
    return point, True


def unmount(partition):
    run(['udisksctl', 'unmount', '-b', partition], check=False)


def git_state():
    def git(*args):
        result = run(['git', *args], check=False)
        return result.stdout.strip() if result.returncode == 0 else ''
    return git('rev-parse', '--short=12', 'HEAD'), git('rev-parse', '--abbrev-ref', 'HEAD'), git('status', '--porcelain')


def file_sha256(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b''):
            digest.update(chunk)
    return digest.hexdigest()


def write_buildinfo(mountpoint, efi_path, model):
    commit, branch, dirty = git_state()
    lines = [
        'SpiritFoxOS USB boot image',
        'deployed_at: ' + datetime.now().astimezone().strftime('%Y-%m-%d %H:%M:%S %z'),
        'commit: ' + (commit or 'unknown'),
        'branch: ' + (branch or 'unknown'),
        'dirty: ' + ('yes' if dirty else 'no'),
        'efi_bytes: {0}'.format(efi_path.stat().st_size),
        'efi_sha256: ' + file_sha256(efi_path),
        'host: ' + os.uname().sysname + ' ' + os.uname().release,
        '',
        'Boot: 关闭 Secure Boot，开机时选择 UEFI: ' + model + '。',
        'Collect: python3 tools/dev/usb_boot.py collect',
        '',
    ]
    (Path(mountpoint) / BUILDINFO).write_text('\n'.join(lines), encoding='utf-8')


def cmd_status(_args):
    candidates = usb_targets()
    if not candidates:
        print('未找到 USB 可移动 FAT32 分区')
        return 1
    for candidate in candidates:
        print('{partition}  disk={disk}  {size}  {model} {label}  mount={mountpoint}'.format(**candidate))
    return 0


def cmd_deploy(args):
    if not EFI_SOURCE.exists():
        if not args.build:
            raise RuntimeError('缺少 {0}；先运行 make build，或加 --build'.format(EFI_SOURCE))
    if args.build:
        print('构建系统镜像...', flush=True)
        run([sys.executable, str(ROOT / 'tools' / 'build.py')])
    if not EFI_SOURCE.exists():
        raise RuntimeError('构建后仍缺少 ' + str(EFI_SOURCE))
    target = pick_target(args.device)
    mountpoint, mounted_here = mount(target['partition'], readonly=False)
    try:
        boot_dir = Path(mountpoint) / 'EFI' / 'BOOT'
        boot_dir.mkdir(parents=True, exist_ok=True)
        destination = boot_dir / 'BOOTX64.EFI'
        temporary = boot_dir / '.BOOTX64.TMP'
        shutil.copyfile(EFI_SOURCE, temporary)
        os.replace(temporary, destination)
        write_buildinfo(mountpoint, EFI_SOURCE, target['model'])
        os.sync()
    finally:
        if mounted_here:
            unmount(target['partition'])
    print('已部署到 {0} ({1} {2})'.format(target['partition'], target['model'], target['label']))
    print('  ' + str(Path(mountpoint) / 'EFI' / 'BOOT' / 'BOOTX64.EFI'))
    print('  ' + str(Path(mountpoint) / BUILDINFO))
    print('重启前请关闭 Secure Boot，并在启动菜单选择该 U 盘的 UEFI 项。')
    return 0


def cmd_collect(args):
    target = pick_target(args.device)
    mountpoint, mounted_here = mount(target['partition'], readonly=True)
    stamp = datetime.now().strftime('%Y%m%d-%H%M%S')
    archive = LOG_ARCHIVE / stamp
    found = []
    try:
        for name in (BUILDINFO,):
            source = Path(mountpoint) / name
            print('---- {0} ----'.format(name))
            if not source.exists():
                print('(缺失)')
                continue
            data = source.read_bytes()
            print(data.decode('utf-8', 'replace'))
            archive.mkdir(parents=True, exist_ok=True)
            (archive / Path(name).name).write_bytes(data)
            found.append(source)
        listing = sorted(str(p.relative_to(mountpoint)) for p in (Path(mountpoint) / 'EFI').rglob('*'))
        print('---- EFI 树 ----')
        for item in listing:
            print('  ' + item)
    finally:
        if mounted_here:
            unmount(target['partition'])
    if found:
        print('\n已归档到 ' + str(archive))
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description='SpiritFoxOS U 盘部署与启动日志回收')
    sub = parser.add_subparsers(dest='action', required=True)
    status = sub.add_parser('status', help='列出 USB 启动分区候选')
    status.set_defaults(func=cmd_status)
    deploy = sub.add_parser('deploy', help='构建并写入 U 盘')
    deploy.add_argument('--device', help='显式指定 /dev/sdX1 或 /dev/sdX')
    deploy.add_argument('--build', action='store_true', help='部署前先运行 tools/build.py')
    deploy.set_defaults(func=cmd_deploy)
    collect = sub.add_parser('collect', help='读取并归档 U 盘上的 BUILDINFO')
    collect.add_argument('--device', help='显式指定 /dev/sdX1 或 /dev/sdX')
    collect.set_defaults(func=cmd_collect)
    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except RuntimeError as error:
        print('错误: ' + str(error), file=sys.stderr)
        return 2


if __name__ == '__main__':
    sys.exit(main())
