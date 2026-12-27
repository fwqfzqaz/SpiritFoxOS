#!/usr/bin/env python3
"""生成 ext2 rev1 卷镜像（F2 数据卷、测试与 /persist 迁移使用）。

固定 4 KiB 块、256 字节 inode；支持多个块组与稀疏输出，因此可以生成
100 GiB 级卷而不会把整卷读入内存。布局遵循 ext2 标准：

    块 0                 引导区 + 超级块（字节偏移 1024，magic 0xEF53）
    块 1..GDT           块组描述符表
    每个块组            块位图、inode 位图、inode 表、数据块

只使用 ext2 兼容子集：不建日志、不启用 extent/64bit/meta_bg，
feature_incompat 只含 FILETYPE；ro_compat 置 LARGE_FILE 以允许 >2 GiB 文件，
与 services/ext2.c 的验收范围一致。

用法：
    python3 tools/package/mkext2.py --out build/ext2.img --size-mib 8 \
        --dir /docs --file /etc/hello.txt=README.md
    python3 tools/package/mkext2.py --out build/large.img --size-mib 102400 \
        --inodes 131072 --empty-files 100000 --empty-dir /data
`--file` 与 `--dir` 均可重复；卷内路径必须是绝对路径。
"""
import argparse
import os
import struct
from contextlib import contextmanager
from pathlib import Path

BLOCK = 4096
INODE_SIZE = 256
INODE_RATIO = 16384
INODES_PER_BLOCK = BLOCK // INODE_SIZE
BLOCKS_PER_GROUP = 8 * BLOCK
MAGIC = 0xEF53
INCOMPAT_FILETYPE = 0x0002
S_IFDIR = 0o040000
S_IFREG = 0o100000
ROOT_INO = 2
FIRST_INO = 11
UUID = b'SPIRITFOX-EXT2\x00\x01'
FT_DIR = 2
FT_REG = 1


def _parts(path):
    if not path.startswith('/') or path == '/' or path.endswith('/'):
        raise ValueError('path must be absolute and not end with /: ' + path)
    out = path[1:].split('/')
    for name in out:
        if not name or name in ('.', '..') or len(name) > 255:
            raise ValueError('invalid path component in ' + path)
        if any(ord(c) < 32 or ord(c) > 126 for c in name):
            raise ValueError('builder only supports printable ASCII names: ' + path)
    return out


def _ensure_dir(root, path):
    node = root
    if path in ('', '/'):
        return node
    for name in _parts(path):
        child = node['children'].get(name)
        if child is None:
            child = {'type': 'dir', 'children': {}, 'ino': None}
            node['children'][name] = child
        elif child['type'] != 'dir':
            raise ValueError('path component is a file: ' + path)
        node = child
    return node


def _dir_bytes(node, parent_ino):
    """把目录项打包成整块；最后一项的 rec_len 吸收块内剩余空间。"""
    entries = [(node['ino'], '.', FT_DIR), (parent_ino, '..', FT_DIR)]
    for name in sorted(node['children']):
        child = node['children'][name]
        entries.append((child['ino'], name, FT_DIR if child['type'] == 'dir' else FT_REG))
    blocks = []
    cur = bytearray()
    last = None
    for ino, name, ftype in entries:
        raw = name.encode('ascii')
        rec = (8 + len(raw) + 3) // 4 * 4
        if len(cur) + rec > BLOCK:
            struct.pack_into('<H', cur, last + 4, BLOCK - last)
            blocks.append(bytes(cur))
            cur = bytearray()
            last = None
        off = len(cur)
        entry = bytearray(rec)
        struct.pack_into('<IHBB', entry, 0, ino, rec, len(raw), ftype)
        entry[8:8 + len(raw)] = raw
        cur += entry
        last = off
    struct.pack_into('<H', cur, last + 4, BLOCK - last)
    blocks.append(bytes(cur))
    return blocks


class _ByteSink:
    """小镜像直接驻留内存，保留 create() 返回 bytes 的 API。"""

    def __init__(self, total):
        self.data = bytearray(total)

    def write_at(self, offset, data):
        self.data[offset:offset + len(data)] = data

    def write_block(self, block, data):
        if len(data) > BLOCK:
            raise ValueError('block overrun')
        self.write_at(block * BLOCK, data)

    def finish(self):
        return bytes(self.data)


class _OffsetSink:
    """在已有文件/整盘的 base 偏移处写入镜像内容。"""

    def __init__(self, file, base, total):
        self.file = file
        self.base = base
        self.total = total

    def write_at(self, offset, data):
        self.file.seek(self.base + offset)
        self.file.write(data)

    def write_block(self, block, data):
        if len(data) > BLOCK:
            raise ValueError('block overrun')
        self.write_at(block * BLOCK, data)

    def finish(self):
        return None


def _set_windows_sparse(file):
    """扩展大文件前必须确认当前句柄支持稀疏分配，不能退回整盘填零。"""
    import ctypes
    import msvcrt
    import stat
    from ctypes import wintypes as win

    ioctl = ctypes.WinDLL('kernel32', use_last_error=True).DeviceIoControl
    ioctl.argtypes = (win.HANDLE, win.DWORD, win.LPVOID, win.DWORD, win.LPVOID,
                      win.DWORD, ctypes.POINTER(win.DWORD), win.LPVOID)
    ioctl.restype = win.BOOL
    returned = win.DWORD()
    fsctl_set_sparse = 0x000900C4
    handle = msvcrt.get_osfhandle(file.fileno())
    if not ioctl(handle, fsctl_set_sparse, None, 0, None, 0, ctypes.byref(returned), None):
        raise ctypes.WinError(ctypes.get_last_error())
    if not os.fstat(file.fileno()).st_file_attributes & stat.FILE_ATTRIBUTE_SPARSE_FILE:
        raise OSError('sparse file support required for large images')


@contextmanager
def image_file(path, total):
    """为独立卷或 GPT 整盘创建按块写入的镜像，异常时也关闭句柄。"""
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open('wb') as file:
        if os.name == 'nt' and total > 512 * 1024 * 1024:
            _set_windows_sparse(file)
            # Windows CRT 扩展文件时可能逐段填零，即使文件已有稀疏标志。
            file.seek(total - 1)
            file.write(b'\0')
        else:
            file.truncate(total)
        yield _OffsetSink(file, 0, total)
        if file.seek(0, os.SEEK_END) != total:
            raise OSError('unexpected output image size')


class _Image:
    def __init__(self, size_mib, sink, inodes=None):
        total = int(size_mib) * 1024 * 1024
        if total < 1 << 20 or total % BLOCK:
            raise ValueError('image size must be whole 4 KiB blocks and at least 1 MiB')
        self.blocks = total // BLOCK
        self.block_size = BLOCK
        self.sink = sink
        # 单组时 blocks_per_group 取实际块数（与早期镜像一致）；多组时满组。
        self.blocks_per_group = min(self.blocks, BLOCKS_PER_GROUP)
        self.groups = (self.blocks + self.blocks_per_group - 1) // self.blocks_per_group
        self.gdt_blocks = (self.groups * 32 + BLOCK - 1) // BLOCK
        desired = max(32, total // INODE_RATIO) if inodes is None else int(inodes)
        per_group = max(INODES_PER_BLOCK, (desired + self.groups - 1) // self.groups)
        # 向上取整到每块 inode 数，inode 表才不会浪费半个槽位。
        per_group = (per_group + INODES_PER_BLOCK - 1) // INODES_PER_BLOCK * INODES_PER_BLOCK
        if per_group > BLOCKS_PER_GROUP:
            raise ValueError('inode table too large for one block group')
        self.inodes_per_group = per_group
        self.inodes = per_group * self.groups
        self.inode_table_blocks = (per_group * INODE_SIZE + BLOCK - 1) // BLOCK
        self.block_bitmap = []
        self.inode_bitmap = []
        self.inode_table = []
        self.data_start = []
        self.used = {0}
        self.used.update(range(1, 1 + self.gdt_blocks))
        for group in range(self.groups):
            start = group * self.blocks_per_group
            if group == 0:
                cursor = 1 + self.gdt_blocks
            else:
                # 每个块组的开头保留备份超级块与备份 GDT（与默认 ext2 行为一致）。
                self.used.update(range(start, start + 1 + self.gdt_blocks))
                cursor = start + 1 + self.gdt_blocks
            self.block_bitmap.append(cursor)
            self.inode_bitmap.append(cursor + 1)
            self.inode_table.append(cursor + 2)
            cursor += 2 + self.inode_table_blocks
            group_end = min(self.blocks, start + self.blocks_per_group)
            if cursor > group_end:
                raise ValueError('image too small for block group metadata')
            self.used.update(range(self.block_bitmap[-1], cursor))
            self.data_start.append(cursor)
        self.next_block = 0
        self.inode_used = set(range(1, FIRST_INO)) | {ROOT_INO}
        self.next_inode = FIRST_INO
        self.inodes_written = {}
        self.dir_inodes = set()
        self.dir_count = 0

    def alloc_inode(self):
        while self.next_inode in self.inode_used:
            self.next_inode += 1
        if self.next_inode > self.inodes:
            raise ValueError('out of inodes (raise --inodes)')
        ino = self.next_inode
        self.inode_used.add(ino)
        self.next_inode += 1
        return ino

    def alloc_block(self):
        while self.next_block in self.used:
            self.next_block += 1
        if self.next_block >= self.blocks:
            raise ValueError('out of blocks')
        block = self.next_block
        self.used.add(block)
        self.next_block += 1
        return block

    def write_block(self, block, data):
        if len(data) > BLOCK:
            raise ValueError('block overrun')
        self.sink.write_block(block, data)

    def _pointer_block(self, values):
        raw = struct.pack('<%dI' % len(values), *values)
        return raw + b'\0' * (BLOCK - len(raw))

    def place(self, blocks):
        """把数据块号写进 i_block，必要时分配一级/二级/三级间接块。"""
        per = BLOCK // 4
        if len(blocks) > 12 + per + per * per + per * per * per:
            raise ValueError('file too large for this builder')
        ptr = [0] * 15
        rest = list(blocks)
        take = min(12, len(rest))
        ptr[:take] = rest[:take]
        rest = rest[take:]
        extra = 0
        if rest:
            chunk, rest = rest[:per], rest[per:]
            ind = self.alloc_block()
            self.write_block(ind, self._pointer_block(chunk))
            ptr[12] = ind
            extra += 1
        if rest:
            chunk, rest = rest[:per], rest[per:]
            dind = self.alloc_block()
            refs = []
            for at in range(0, len(chunk), per):
                ind = self.alloc_block()
                self.write_block(ind, self._pointer_block(chunk[at:at + per]))
                refs.append(ind)
            self.write_block(dind, self._pointer_block(refs))
            ptr[13] = dind
            extra += 1 + len(refs)
        if rest:
            # 三级间接：每个叶子指针块最多 per 个数据块。
            chunk, rest = rest[:per * per * per], rest[per * per * per:]
            if rest:
                raise ValueError('file too large for this builder')
            tind = self.alloc_block()
            mids = []
            for at in range(0, len(chunk), per * per):
                mid = self.alloc_block()
                slice_ = chunk[at:at + per * per]
                refs = []
                for leaf_at in range(0, len(slice_), per):
                    leaf = self.alloc_block()
                    self.write_block(leaf, self._pointer_block(slice_[leaf_at:leaf_at + per]))
                    refs.append(leaf)
                self.write_block(mid, self._pointer_block(refs))
                mids.append(mid)
            self.write_block(tind, self._pointer_block(mids))
            ptr[14] = tind
            extra += 1 + len(mids) + sum((len(chunk[at:at + per * per]) + per - 1) // per
                                         for at in range(0, len(chunk), per * per))
        return ptr, len(blocks) + extra

    def _inode(self, ino, mode, size, sectors, links, ptr):
        node = bytearray(INODE_SIZE)
        struct.pack_into('<HHI', node, 0, mode, 0, size & 0xFFFFFFFF)
        struct.pack_into('<H', node, 26, links)
        struct.pack_into('<I', node, 28, sectors)
        struct.pack_into('<15I', node, 40, *ptr)
        if size > 0xFFFFFFFF:
            struct.pack_into('<I', node, 108, size >> 32)
        self.inodes_written[ino] = node

    def write_file(self, node):
        data = node['data']
        count = (len(data) + BLOCK - 1) // BLOCK
        blocks = []
        for index in range(count):
            block = self.alloc_block()
            blocks.append(block)
            self.write_block(block, data[index * BLOCK:(index + 1) * BLOCK])
        ptr, sectors = self.place(blocks)
        self._inode(node['ino'], S_IFREG | 0o644, len(data), sectors * (BLOCK // 512), 1, ptr)

    def write_dir(self, node, parent_ino):
        contents = _dir_bytes(node, parent_ino)
        blocks = []
        for chunk in contents:
            block = self.alloc_block()
            blocks.append(block)
            self.write_block(block, chunk)
        ptr, sectors = self.place(blocks)
        subdirs = sum(1 for child in node['children'].values() if child['type'] == 'dir')
        self._inode(node['ino'], S_IFDIR | 0o755, len(contents) * BLOCK,
                    sectors * (BLOCK // 512), 2 + subdirs, ptr)
        self.dir_inodes.add(node['ino'])
        self.dir_count += 1

    def emit(self, node, parent_ino):
        for name in sorted(node['children']):
            child = node['children'][name]
            if child['type'] == 'file':
                self.write_file(child)
        for name in sorted(node['children']):
            child = node['children'][name]
            if child['type'] == 'dir':
                self.emit(child, node['ino'])
                self.write_dir(child, node['ino'])

    def finish(self):
        # 1. inode 表按块组定位，直接写到各自行表槽位。
        for ino, node in self.inodes_written.items():
            group = (ino - 1) // self.inodes_per_group
            index = (ino - 1) % self.inodes_per_group
            offset = self.inode_table[group] * BLOCK + index * INODE_SIZE
            self.sink.write_at(offset, node)
        # 2. 每个块组的块位图与 inode 位图。
        block_groups = [bytearray(BLOCK) for _ in range(self.groups)]
        for block in sorted(self.used):
            group = block // self.blocks_per_group
            if group >= self.groups:
                raise ValueError('allocated block outside image')
            bit = block - group * self.blocks_per_group
            block_groups[group][bit // 8] |= 1 << (bit % 8)
        for group in range(self.groups):
            start = group * self.blocks_per_group
            group_blocks = min(self.blocks_per_group, self.blocks - start)
            limit = (self.blocks_per_group if self.groups > 1 else BLOCK * 8)
            bitmap = block_groups[group]
            for bit in range(group_blocks, min(limit, BLOCK * 8)):
                bitmap[bit // 8] |= 1 << (bit % 8)
            self.write_block(self.block_bitmap[group], bytes(bitmap))
        inode_groups = [bytearray(BLOCK) for _ in range(self.groups)]
        for ino in self.inode_used:
            bit = ino - 1
            group = bit // self.inodes_per_group
            slot = bit % self.inodes_per_group
            inode_groups[group][slot // 8] |= 1 << (slot % 8)
        for group in range(self.groups):
            bitmap = inode_groups[group]
            for slot in range(self.inodes_per_group, BLOCK * 8):
                bitmap[slot // 8] |= 1 << (slot % 8)
            self.write_block(self.inode_bitmap[group], bytes(bitmap))
        # 3. 块组描述符与超级块。计数按实际位图和 inode 集合重算。
        gdt = bytearray(self.gdt_blocks * BLOCK)
        total_free_blocks = 0
        total_free_inodes = 0
        used_blocks_by_group = [0] * self.groups
        for block in self.used:
            used_blocks_by_group[block // self.blocks_per_group] += 1
        used_inodes_by_group = [0] * self.groups
        for ino in self.inode_used:
            used_inodes_by_group[(ino - 1) // self.inodes_per_group] += 1
        for group in range(self.groups):
            start = group * self.blocks_per_group
            group_blocks = min(self.blocks_per_group, self.blocks - start)
            free_blocks = group_blocks - used_blocks_by_group[group]
            free_inodes = self.inodes_per_group - used_inodes_by_group[group]
            dirs = sum(1 for ino in self.dir_inodes
                       if (ino - 1) // self.inodes_per_group == group)
            total_free_blocks += free_blocks
            total_free_inodes += free_inodes
            struct.pack_into('<IIIHHH', gdt, group * 32,
                             self.block_bitmap[group], self.inode_bitmap[group],
                             self.inode_table[group], free_blocks, free_inodes, dirs)
        for index in range(self.gdt_blocks):
            self.write_block(1 + index, bytes(gdt[index * BLOCK:(index + 1) * BLOCK]))

        sb = bytearray(1024)

        def put16(at, value):
            struct.pack_into('<H', sb, at, value)

        def put32(at, value):
            struct.pack_into('<I', sb, at, value)

        put32(0, self.inodes)
        put32(4, self.blocks)
        put32(8, self.blocks // 20)
        put32(12, total_free_blocks)
        put32(16, total_free_inodes)
        put32(20, 0)                       # first_data_block：4 KiB 块为 0
        put32(24, 2)                       # log_block_size = 4096
        put32(28, 2)
        put32(32, self.blocks_per_group)
        put32(36, self.blocks_per_group)
        put32(40, self.inodes_per_group)
        put16(52, 0)                       # s_mnt_count
        put16(54, 0xFFFF)                  # s_max_mnt_count
        put16(56, MAGIC)
        put16(58, 1)                       # s_state：clean
        put16(60, 1)                       # s_errors：continue
        put16(62, 0)
        put32(72, 0)                       # s_creator_os：Linux
        put32(76, 1)                       # s_rev_level：动态 inode
        put32(84, FIRST_INO)
        put16(88, INODE_SIZE)
        put16(90, 0)
        put32(92, 0)                       # s_feature_compat：无日志
        put32(96, INCOMPAT_FILETYPE)
        put32(100, 2)                      # s_feature_ro_compat：LARGE_FILE
        sb[104:120] = UUID
        sb[120:136] = b'spiritfox\x00\x00\x00\x00\x00\x00\x00'
        sb[136:152] = b'/\x00' * 8
        boot = bytearray(BLOCK)
        boot[1024:2048] = sb
        self.write_block(0, bytes(boot))
        # 非零块组的备份超级块记录自己的组号；GDT 内容与主表一致。
        for group in range(1, self.groups):
            backup_sb = bytearray(sb)
            struct.pack_into('<H', backup_sb, 90, group)
            block = bytearray(BLOCK)
            block[1024:2048] = backup_sb
            base = group * self.blocks_per_group
            self.write_block(base, bytes(block))
            for index in range(self.gdt_blocks):
                self.write_block(base + 1 + index,
                                 bytes(gdt[index * BLOCK:(index + 1) * BLOCK]))
        return self.sink.finish()


def _populate(size_mib, files, dirs=(), inodes=None, empty_files=0, empty_dir='/data', sink=None):
    image = _Image(size_mib, sink, inodes)
    root = {'type': 'dir', 'children': {}, 'ino': ROOT_INO}
    for path in dirs:
        _ensure_dir(root, path)
    for path, content in files:
        if path == '/':
            raise ValueError('cannot replace the root directory')
        parent_path, name = path.rsplit('/', 1)
        parent = _ensure_dir(root, parent_path or '/')
        if name in parent['children']:
            raise ValueError('duplicate path: ' + path)
        parent['children'][name] = {'type': 'file', 'data': content}
    if empty_files:
        parent = _ensure_dir(root, empty_dir)
        for index in range(empty_files):
            name = 'f%08d' % index
            if name in parent['children']:
                raise ValueError('duplicate path: ' + name)
            parent['children'][name] = {'type': 'file', 'data': b''}
    stack = [root]
    while stack:
        node = stack.pop()
        for child in node['children'].values():
            if child['type'] == 'dir':
                child['ino'] = image.alloc_inode()
                stack.append(child)
            else:
                child['ino'] = image.alloc_inode()
    image.emit(root, ROOT_INO)
    image.write_dir(root, ROOT_INO)
    return image.finish()


def create(size_mib, files, dirs=(), inodes=None, empty_files=0, empty_dir='/data'):
    """按 `{卷内路径: bytes}` 构造镜像并返回 bytes；大镜像请用 create_image。"""
    total = int(size_mib) * 1024 * 1024
    if total > 512 * 1024 * 1024:
        raise ValueError('use create_image() for images larger than 512 MiB')
    return _populate(size_mib, files, dirs, inodes, empty_files, empty_dir, _ByteSink(total))


def create_into(file, base_offset, size_mib, files, dirs=(), inodes=None,
                empty_files=0, empty_dir='/data'):
    """把镜像写入已打开文件/整盘的 base_offset 处，不截断或关闭文件。"""
    total = int(size_mib) * 1024 * 1024
    return _populate(size_mib, files, dirs, inodes, empty_files, empty_dir,
                     _OffsetSink(file, int(base_offset), total))


def create_image(path, size_mib, files, dirs=(), inodes=None, empty_files=0, empty_dir='/data'):
    """把镜像直接写入稀疏文件；适合 100 GiB 级验收镜像。"""
    total = int(size_mib) * 1024 * 1024
    with image_file(path, total) as sink:
        return _populate(size_mib, files, dirs, inodes, empty_files, empty_dir, sink)


def main():
    parser = argparse.ArgumentParser(description='build an ext2 rev1 image')
    parser.add_argument('--out', required=True)
    parser.add_argument('--size-mib', type=int, default=8)
    parser.add_argument('--inodes', type=int, default=None)
    parser.add_argument('--empty-files', type=int, default=0,
                        help='create N empty files under --empty-dir for large-directory tests')
    parser.add_argument('--empty-dir', default='/data')
    parser.add_argument('--file', action='append', default=[], metavar='PATH=SOURCE')
    parser.add_argument('--dir', action='append', default=[], metavar='PATH')
    args = parser.parse_args()
    files = []
    for item in args.file:
        if '=' not in item:
            parser.error('--file expects PATH=SOURCE, got ' + item)
        dest, src = item.split('=', 1)
        files.append((dest, Path(src).read_bytes()))
    create_image(args.out, args.size_mib, files, args.dir, args.inodes,
                 args.empty_files, args.empty_dir)


if __name__ == '__main__':
    main()
