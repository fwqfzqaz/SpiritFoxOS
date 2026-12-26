#!/usr/bin/env python3
"""生成带 GPT 与多个 FAT32/ext2 分区的整盘镜像。

FAT32 分区内容复用 mkfat.build_volume，ext2 分区复用 mkext2，工具与驱动因此
共享同一套文件系统几何。GPT 条目上限与本实现的驱动一致（16 项）。

用法：
    python3 tools/package/mkdisk.py --out build/disk.img \
        --layout fat32:64M,ext2:64M \
        --file 1:/etc/readme.txt=README.md \
        --file 2:/boot/current=state.txt

布局项格式为 `fat32:<大小>` 或 `ext2:<大小>`，大小可用 K/M/G 后缀（字节）或
纯数字（扇区）。`--file` 可重复，格式为 `<分区序号>:<卷内路径>=<本地文件>`，
序号从 1 开始。ext2 分区大小须为 1 MiB 的整数倍；整盘按需稀疏写入输出文件。
"""
import argparse
import struct
import sys
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mkfat import SECTOR, build_volume
import mkext2

ENTRY_COUNT = 16
ENTRY_BYTES = 128
ENTRY_LBA = 2
ENTRY_SECTORS = (ENTRY_COUNT * ENTRY_BYTES + SECTOR - 1) // SECTOR
ALIGN = 2048
FIRST_USABLE = max(34, ENTRY_LBA + ENTRY_SECTORS)
TAIL_SECTORS = 34
# Microsoft 基本数据分区，按磁盘字节序（前三段小端）排列。
BASIC_DATA = bytes.fromhex('A2A0D0EBE5B9334487C068B6B72699C7')
# Linux 文件系统数据分区，ext2 数据卷使用。
LINUX_DATA = bytes.fromhex('AF3DC60F838472478E793D69D8477DE4')
DISK_GUID = b'SF-DISK-GPT-V1\x00\x00'


def align_up(value, step):
    return (value + step - 1) // step * step


def parse_size(text):
    t = text.strip().lower()
    if t[-1:] in ('k', 'm', 'g'):
        return int(t[:-1]) * {'k': 1024, 'm': 1024 ** 2, 'g': 1024 ** 3}[t[-1]] // SECTOR
    return int(t)


def parse_layout(text):
    parts = []
    for item in text.split(','):
        item = item.strip()
        if not item:
            continue
        name, _, size = item.partition(':')
        if name not in ('fat32', 'ext2'):
            raise ValueError('only fat32/ext2 partitions are supported: ' + item)
        sectors = parse_size(size)
        if name == 'fat32':
            if sectors < 2048:
                raise ValueError('fat32 partition too small: ' + item)
        else:
            total = sectors * SECTOR
            if total < 1024 * 1024 or total % (1024 * 1024):
                raise ValueError('ext2 partition size must be a multiple of 1 MiB: ' + item)
        parts.append({'kind': name, 'sectors': sectors, 'files': {}, 'dirs': set()})
    if not parts:
        raise ValueError('empty layout')
    return parts


def add_file(parts, spec):
    index, _, rest = spec.partition(':')
    path, _, local = rest.partition('=')
    if not path.startswith('/') or not local:
        raise ValueError('invalid --file: ' + spec)
    part = parts[int(index) - 1]
    part['files'][path] = Path(local).read_bytes()
    parent = path.rsplit('/', 1)[0]
    while parent and parent != '/':
        part['dirs'].add(parent)
        parent = parent.rsplit('/', 1)[0]


def build_header(disk_sectors, entries_lba, entries_crc, my_lba=1, alternate=None):
    if alternate is None:
        alternate = disk_sectors - 1
    header = bytearray(512)
    header[0:8] = b'EFI PART'
    struct.pack_into('<I', header, 8, 0x00010000)
    struct.pack_into('<I', header, 12, 92)
    struct.pack_into('<Q', header, 24, my_lba)
    struct.pack_into('<Q', header, 32, alternate)
    struct.pack_into('<Q', header, 40, FIRST_USABLE)
    struct.pack_into('<Q', header, 48, disk_sectors - TAIL_SECTORS)
    header[56:72] = DISK_GUID
    struct.pack_into('<Q', header, 72, entries_lba)
    struct.pack_into('<I', header, 80, ENTRY_COUNT)
    struct.pack_into('<I', header, 84, ENTRY_BYTES)
    struct.pack_into('<I', header, 88, entries_crc)
    struct.pack_into('<I', header, 16, zlib.crc32(bytes(header[:92])) & 0xFFFFFFFF)
    return bytes(header)


def build_entries(parts):
    entries = bytearray(ENTRY_COUNT * ENTRY_BYTES)
    for i, part in enumerate(parts):
        base = i * ENTRY_BYTES
        entries[base:base + 16] = LINUX_DATA if part['kind'] == 'ext2' else BASIC_DATA
        entries[base + 16:base + 32] = b'SFPART' + bytes(6) + (i + 1).to_bytes(4, 'little')
        struct.pack_into('<Q', entries, base + 32, part['first'])
        struct.pack_into('<Q', entries, base + 40, part['last'])
        name = ('p%d' % (i + 1)).encode('utf-16-le')
        entries[base + 56:base + 56 + len(name)] = name
    return bytes(entries)


class _ByteSink:
    def __init__(self, total):
        self.data = bytearray(total)

    def write_at(self, offset, data):
        self.data[offset:offset + len(data)] = data

    def finish(self):
        return bytes(self.data)


class _FileSink:
    def __init__(self, path, total):
        path = Path(path)
        path.parent.mkdir(parents=True, exist_ok=True)
        self.file = open(path, 'wb')
        self.file.truncate(total)
        self.total = total

    def write_at(self, offset, data):
        self.file.seek(offset)
        self.file.write(data)

    def finish(self):
        self.file.truncate(self.total)
        self.file.close()
        return None


def _layout_parts(parts):
    cursor = ALIGN
    for part in parts:
        first = align_up(cursor, ALIGN)
        part['first'] = first
        part['last'] = first + part['sectors'] - 1
        cursor = part['last'] + 1
    disk_sectors = align_up(cursor + TAIL_SECTORS, ALIGN)
    if parts[-1]['last'] > disk_sectors - TAIL_SECTORS:
        raise ValueError('layout does not fit')
    return disk_sectors


def _write_disk(parts, sink, disk_sectors):
    entries = build_entries(parts)
    crc = zlib.crc32(entries) & 0xFFFFFFFF
    # 主 GPT + PMBR
    mbr = bytearray(512)
    mbr[446 + 4] = 0xEE
    struct.pack_into('<I', mbr, 446 + 8, 1)
    struct.pack_into('<I', mbr, 446 + 12, min(disk_sectors - 1, 0xFFFFFFFF))
    mbr[510:512] = b'\x55\xAA'
    sink.write_at(0, bytes(mbr))
    header = build_header(disk_sectors, ENTRY_LBA, crc)
    sink.write_at(SECTOR, header)
    sink.write_at(ENTRY_LBA * SECTOR, entries)
    for part in parts:
        offset = part['first'] * SECTOR
        if part['kind'] == 'fat32':
            volume = build_volume(part['sectors'], part['files'], sorted(part['dirs']))
            sink.write_at(offset, volume)
        else:
            size_mib = part['sectors'] * SECTOR // (1024 * 1024)
            files = list(part['files'].items())
            if hasattr(sink, 'file'):
                mkext2.create_into(sink.file, offset, size_mib, files, sorted(part['dirs']))
            else:
                sink.write_at(offset, mkext2.create(size_mib, files, sorted(part['dirs'])))
    backup_entries_lba = disk_sectors - 1 - ENTRY_SECTORS
    sink.write_at(backup_entries_lba * SECTOR, entries)
    sink.write_at((disk_sectors - 1) * SECTOR,
                  build_header(disk_sectors, backup_entries_lba, crc, disk_sectors - 1, 1))


def create_image(layout, out):
    parts = parse_layout(layout) if isinstance(layout, str) else layout
    disk_sectors = _layout_parts(parts)
    total = disk_sectors * SECTOR
    sink = _FileSink(out, total)
    _write_disk(parts, sink, disk_sectors)
    sink.finish()
    return disk_sectors


def create(layout):
    """返回整盘 bytes（仅用于小镜像与测试）；大镜像请用 create_image。"""
    parts = parse_layout(layout) if isinstance(layout, str) else layout
    disk_sectors = _layout_parts(parts)
    total = disk_sectors * SECTOR
    if total > 512 * 1024 * 1024:
        raise ValueError('use create_image() for disks larger than 512 MiB')
    sink = _ByteSink(total)
    _write_disk(parts, sink, disk_sectors)
    return sink.finish(), disk_sectors


def main():
    parser = argparse.ArgumentParser(description='build a GPT disk with FAT32/ext2 partitions')
    parser.add_argument('--out', required=True, help='output image path')
    parser.add_argument('--layout', default='fat32:64M,fat32:64M',
                        help='comma separated fat32:<size>,ext2:<size> entries')
    parser.add_argument('--file', action='append', default=[],
                        help='partition:path=local, 1-based partition index')
    args = parser.parse_args()
    parts = parse_layout(args.layout)
    for spec in args.file:
        add_file(parts, spec)
    sectors = create_image(parts, args.out)
    print('wrote %s sectors=%d partitions=%d' % (args.out, sectors, len(parts)))


if __name__ == '__main__':
    main()
