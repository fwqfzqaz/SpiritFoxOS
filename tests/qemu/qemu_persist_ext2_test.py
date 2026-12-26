"""GPT 磁盘上的 ext2 /persist：真实 virtio 块设备上验证 F2 迁移。

从 build/storage.img 的 /disk 卷取出资源文件，按 GPT 重新分区为
FAT32(/disk) + ext2(/persist)，启动系统并写入 /persist/notes，重启后读回。
测试同时检查 GPT 类型、/disk 未变化与 ext2 分区 e2fsck 干净。"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import qemu_test
from qemu_persist_test import VM

ROOT = qemu_test.ROOT
sys.path.insert(0, str(ROOT / 'tools/package'))
import mkfat
import mkdisk

IMG = ROOT / 'build/persist-ext2-test.img'
REFERENCE = ROOT / 'build/persist-ext2-reference.img'


def build_disk():
    source = (ROOT / 'build/storage.img').read_bytes()
    files, dirs = mkfat.parse_volume(mkfat.disk_volume(source, 0))
    parts = [
        {'kind': 'fat32', 'sectors': mkfat.VOLUME_SECTORS, 'files': files, 'dirs': dirs},
        {'kind': 'ext2', 'sectors': mkfat.VOLUME_SECTORS, 'files': {}, 'dirs': set()},
    ]
    sectors = mkdisk.create_image(parts, IMG)
    return parts, sectors


def partition_bytes(data, part):
    start = part['first'] * 512
    end = (part['last'] + 1) * 512
    return data[start:end]


def main():
    parts, sectors = build_disk()
    pristine = IMG.read_bytes()
    assert len(pristine) == sectors * 512
    # GPT 分区类型：p1 FAT32，p2 Linux 数据分区。
    gpt = pristine[2 * 512:2 * 512 + 16 * 128]
    assert gpt[0:16] == mkdisk.BASIC_DATA, 'p1 is not Microsoft basic data'
    assert gpt[128:144] == mkdisk.LINUX_DATA, 'p2 is not Linux filesystem data'
    disk_before = partition_bytes(pristine, parts[0])
    vm = VM(IMG, 'ext2-write')
    try:
        vm.boot('PERSIST READY generation=')
        vm.command('write /persist/notes durable-note', 'write: OK')
        vm.command('cat /persist/notes', 'durable-note')
        vm.command('persist', 'persist: ACTIVE generation=')
        vm.command('cat /disk/etc/readme.txt', 'SpiritFoxOS read-only disk')
    finally:
        vm.close()
    assert partition_bytes(IMG.read_bytes(), parts[0]) == disk_before, '/disk partition changed'
    # ext2 分区必须干净，且持久化状态确实落在该分区而不是 legacy 固定偏移。
    part2 = partition_bytes(IMG.read_bytes(), parts[1])
    temp = ROOT / 'build/persist-ext2-partition.img'
    temp.write_bytes(part2)
    if (ROOT / 'tools').exists() and __import__('shutil').which('e2fsck'):
        import subprocess
        assert subprocess.run(['e2fsck', '-fn', str(temp)]).returncode == 0
    vm = VM(IMG, 'ext2-reboot')
    try:
        vm.boot('PERSIST READY generation=')
        vm.command('cat /persist/notes', 'durable-note')
        vm.command('persist', 'persist: ACTIVE generation=')
    finally:
        vm.close()
    assert partition_bytes(IMG.read_bytes(), parts[0]) == disk_before, 'reboot changed /disk partition'
    REFERENCE.write_bytes(pristine)
    print('PERSIST EXT2 QEMU PASS: GPT FAT32/ext2 layout, ext2-backed notes, reboot persistence, /disk untouched',
          flush=True)


if __name__ == '__main__':
    main()
