#!/usr/bin/env python3
"""生成 ext2 rev1 卷镜像（F2 测试与后续迁移使用）。

布局固定为 4 KiB 块、256 字节 inode、单个块组：
    块 0     引导区 + 超级块（字节偏移 1024，magic 0xEF53）
    块 1     块组描述符表
    块 2     块位图
    块 3     inode 位图
    块 4..   inode 表
    之后      数据块

只使用 ext2 的兼容子集：不建日志、不启用 extent/64bit/meta_bg，
feature_incompat 只含 FILETYPE；ro_compat 置 LARGE_FILE 以允许 >2 GiB 的文件，
与 services/ext2.c 的验收范围一致。

用法：
    python3 tools/package/mkext2.py --out build/ext2.img --size-mib 8 \
        --dir /docs --file /etc/hello.txt=README.md
`--file` 与 `--dir` 均可重复；卷内路径必须是绝对路径。
`--fanout /big=5000` 生成 5000 个 `name0000.txt` 等单字节文件，用于构造大目录
并配合 `e2fsck -D` 验证 htree（dir_index）读取路径。
"""
import argparse
import struct
from pathlib import Path

BLOCK = 4096
INODE_SIZE = 256
INODE_RATIO = 16384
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


class _Image:
    def __init__(self, size_mib):
        total = size_mib * 1024 * 1024
        if total < 1 << 20 or total % BLOCK:
            raise ValueError('image size must be whole 4 KiB blocks and at least 1 MiB')
        self.blocks = total // BLOCK
        if self.blocks > 8 * BLOCK:
            raise ValueError('image too large for one block group (max 128 MiB)')
        self.inodes = max(32, self.blocks * BLOCK // INODE_RATIO)
        self.inode_table_blocks = self.inodes * INODE_SIZE // BLOCK
        self.first_data = 4 + self.inode_table_blocks
        if self.first_data + 2 > self.blocks:
            raise ValueError('image too small for the inode table')
        self.image = bytearray(total)
        self.used = set(range(self.first_data))
        self.next_block = self.first_data
        self.inode_used = set(range(1, FIRST_INO)) | {ROOT_INO}
        self.next_inode = FIRST_INO
        self.inodes_written = {}
        self.dir_count = 0

    def alloc_inode(self):
        while self.next_inode in self.inode_used:
            self.next_inode += 1
        if self.next_inode > self.inodes:
            raise ValueError('out of inodes')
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
        at = block * BLOCK
        self.image[at:at + len(data)] = data

    def _pointer_block(self, values):
        raw = struct.pack('<%dI' % len(values), *values)
        return raw + b'\0' * (BLOCK - len(raw))

    def place(self, blocks):
        """把数据块号写进 i_block，必要时分配一级/二级间接块。"""
        per = BLOCK // 4
        if len(blocks) > 12 + per + per * per:
            raise ValueError('file too large for this builder (needs triple indirect)')
        ptr = [0] * 15
        rest = blocks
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
            dind = self.alloc_block()
            refs = []
            for at in range(0, len(rest), per):
                ind = self.alloc_block()
                self.write_block(ind, self._pointer_block(rest[at:at + per]))
                refs.append(ind)
            self.write_block(dind, self._pointer_block(refs))
            ptr[13] = dind
            extra += 1 + len(refs)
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
        table = self.inode_table_blocks * BLOCK
        for ino, node in self.inodes_written.items():
            at = (ino - 1) * INODE_SIZE
            self.image[4 * BLOCK + at:4 * BLOCK + at + INODE_SIZE] = node
        if len(self.inodes_written) * INODE_SIZE > table:
            raise ValueError('inode table overflow')

        block_bitmap = bytearray(BLOCK)
        for block in self.used:
            block_bitmap[block // 8] |= 1 << (block % 8)
        for block in range(self.blocks, BLOCK * 8):
            block_bitmap[block // 8] |= 1 << (block % 8)
        self.write_block(2, bytes(block_bitmap))

        inode_bitmap = bytearray(BLOCK)
        # inode 位图的 bit i 表示 inode i+1；与块位图（bit i = block i）差一。
        for ino in self.inode_used:
            bit = ino - 1
            inode_bitmap[bit // 8] |= 1 << (bit % 8)
        for ino in range(self.inodes, BLOCK * 8):
            bit = ino
            inode_bitmap[bit // 8] |= 1 << (bit % 8)
        self.write_block(3, bytes(inode_bitmap))

        free_blocks = self.blocks - len(self.used)
        free_inodes = self.inodes - len(self.inode_used)
        gd = bytearray(64)
        struct.pack_into('<IIIHHH', gd, 0, 2, 3, 4, free_blocks, free_inodes, self.dir_count)
        self.write_block(1, bytes(gd))

        sb = bytearray(1024)

        def put16(at, value):
            struct.pack_into('<H', sb, at, value)

        def put32(at, value):
            struct.pack_into('<I', sb, at, value)

        put32(0, self.inodes)
        put32(4, self.blocks)
        put32(8, self.blocks // 20)
        put32(12, free_blocks)
        put32(16, free_inodes)
        put32(20, 0)                       # first_data_block：4 KiB 块为 0
        put32(24, 2)                       # log_block_size = 4096
        put32(28, 2)
        put32(32, self.blocks)             # blocks_per_group：单组
        put32(36, self.blocks)
        put32(40, self.inodes)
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
        put32(92, 0x20)                   # s_feature_compat：DIR_INDEX（索引由 fsck -D 建）
        put32(96, INCOMPAT_FILETYPE)
        put32(100, 2)                      # s_feature_ro_compat：LARGE_FILE
        sb[104:120] = UUID
        sb[120:136] = b'spiritfox\x00\x00\x00\x00\x00\x00\x00'
        sb[136:152] = b'/\x00' * 8
        sb[252] = 1                        # s_def_hash_version：half_md4
        self.image[1024:2048] = sb
        return bytes(self.image)


def create(size_mib, files, dirs=()):
    """按 `{卷内路径: bytes}` 构造镜像；dirs 为需要预建的空目录。"""
    image = _Image(size_mib)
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


def main():
    parser = argparse.ArgumentParser(description='build a read-only ext2 rev1 image')
    parser.add_argument('--out', required=True)
    parser.add_argument('--size-mib', type=int, default=8)
    parser.add_argument('--file', action='append', default=[], metavar='PATH=SOURCE')
    parser.add_argument('--dir', action='append', default=[], metavar='PATH')
    parser.add_argument('--fanout', action='append', default=[], metavar='PATH=COUNT',
                        help='create COUNT single-byte files under PATH (name%%04d.txt)')
    args = parser.parse_args()
    files = []
    for item in args.fanout:
        if '=' not in item:
            parser.error('--fanout expects PATH=COUNT, got ' + item)
        dest, count = item.rsplit('=', 1)
        for index in range(int(count)):
            files.append((dest + '/name%04d.txt' % index, b'x'))
    for item in args.file:
        if '=' not in item:
            parser.error('--file expects PATH=SOURCE, got ' + item)
        dest, src = item.split('=', 1)
        files.append((dest, Path(src).read_bytes()))
    Path(args.out).write_bytes(create(args.size_mib, files, args.dir))


if __name__ == '__main__':
    main()
