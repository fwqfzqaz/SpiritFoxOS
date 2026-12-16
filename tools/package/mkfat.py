"""生成与内核 FAT32 驱动一致的磁盘镜像。

整盘由两个 64 MiB 卷组成：
  [0, 64 MiB)        /disk     系统与只读资源
  [64 MiB, 128 MiB)  /persist  持久化固定文件

只依赖标准库；构建器与 services/fat32.c 使用完全相同的几何算法，保证
内核挂载、mkfs 与离线镜像三者互操作。"""
import hashlib
import struct

SECTOR = 512
VOLUME_SECTORS = 131072
VOLUME_BYTES = VOLUME_SECTORS * SECTOR
DISK_BYTES = VOLUME_BYTES * 2
SERIAL = 0x53463031
ATTR_DIR = 0x10
ATTR_ARCHIVE = 0x20
ATTR_LFN = 0x0F
STORE_MAGIC = b'SFSTOR01'
STORE_HEADER = 40
STORE_ENTRY = 77
STORE_NAME = 40


def geometry(sectors):
    spc = 1
    while sectors // spc > 0x0FFFFFF4 - 2:
        spc *= 2
    rsvd, fats, fatsz = 32, 2, 1
    while True:
        clusters = (sectors - rsvd - fats * fatsz) // spc
        need = ((clusters + 2) * 4 + 511) // 512
        if need <= fatsz:
            break
        fatsz = need
    clusters = (sectors - rsvd - fats * fatsz) // spc
    if clusters < 1 or clusters >= 0x0FFFFFF4:
        raise ValueError('volume too large for FAT32')
    return {'sectors': sectors, 'spc': spc, 'rsvd': rsvd, 'fats': fats, 'fatsz': fatsz,
            'clusters': clusters, 'first_data': rsvd + fats * fatsz, 'root': 2}


def _upper(c):
    return chr(ord(c) - 32) if 'a' <= c <= 'z' else c


def _valid83(c):
    return c.isdigit() or ('A' <= c <= 'Z') or c in "$%-_@~`!(){}^#&"


def _split(name):
    dot = name.rfind('.')
    if dot > 0:
        return name[:dot], name[dot + 1:]
    return name, ''


def _alias_clean(name):
    base, ext = _split(name)
    if not base or len(base) > 8 or len(ext) > 3 or ('.' in name and not ext):
        return False
    if not all(_valid83(c) for c in base) or not all(_valid83(c) for c in ext):
        return False
    return name == (base + ('.' + ext if ext else ''))


def _make_alias(name, taken):
    base, ext = _split(name)
    base = ''.join(_upper(c) if _valid83(_upper(c)) else '_' for c in base)[:8] or '_'
    ext = ''.join(_upper(c) if _valid83(_upper(c)) else '_' for c in ext)[:3]

    def pack(b, e):
        return (b.ljust(8)[:8] + e.ljust(3)[:3]).encode('ascii')

    if _alias_clean(name):
        cand = pack(base, ext)
        if cand not in taken:
            return cand
    for n in range(1, 1000000):
        digits = str(n)
        keep = min(len(base), 8 - 1 - len(digits))
        cand = pack(base[:keep] + '~' + digits, ext)
        if cand not in taken:
            return cand
    raise ValueError('cannot allocate 8.3 alias for ' + name)


def _checksum(alias):
    s = 0
    for b in alias:
        s = (((s & 1) << 7) + (s >> 1) + b) & 0xFF
    return s


def _lfn_entries(name, alias):
    units = [ord(c) for c in name]
    if any(c < 32 or c > 126 for c in units):
        raise ValueError('FAT32 builder only supports ASCII names: ' + name)
    units.append(0)
    while len(units) % 13:
        units.append(0xFFFF)
    count = len(units) // 13
    sum_ = _checksum(alias)
    out = []
    positions = [1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30]
    for seq in range(count, 0, -1):
        e = bytearray(32)
        e[0] = seq | (0x40 if seq == count else 0)
        e[11] = ATTR_LFN
        e[13] = sum_
        chunk = units[(seq - 1) * 13:seq * 13]
        for i, pos in enumerate(positions):
            struct.pack_into('<H', e, pos, chunk[i])
        out.append(bytes(e))
    return out


def _short_entry(alias, attr, cluster, size):
    e = bytearray(32)
    e[0:11] = alias
    e[11] = attr
    e[12] = 0
    struct.pack_into('<H', e, 20, (cluster >> 16) & 0xFFFF)
    struct.pack_into('<H', e, 26, cluster & 0xFFFF)
    struct.pack_into('<I', e, 28, size)
    return bytes(e)


class _Builder:
    def __init__(self, sectors):
        self.g = geometry(sectors)
        self.data = bytearray(sectors * SECTOR)
        self.fat = [0] * (self.g['clusters'] + 2)
        self.fat[0] = 0x0FFFFFF8
        self.fat[1] = 0x0FFFFFFF
        self.fat[self.g['root']] = 0x0FFFFFFF
        self.next_cluster = 3

    def alloc(self):
        while self.next_cluster < len(self.fat) and self.fat[self.next_cluster]:
            self.next_cluster += 1
        if self.next_cluster >= len(self.fat):
            raise ValueError('FAT32 volume full')
        c = self.next_cluster
        self.fat[c] = 0x0FFFFFFF
        self.next_cluster += 1
        return c

    def cluster_offset(self, cluster):
        return (self.g['first_data'] + (cluster - 2) * self.g['spc']) * SECTOR

    def write_clusters(self, first, payload):
        per = self.g['spc'] * SECTOR
        chunks = [payload[i:i + per] for i in range(0, len(payload), per)] or [b'']
        c = first
        for i, chunk in enumerate(chunks):
            if i:
                nxt = self.alloc()
                self.fat[c] = nxt
                c = nxt
            off = self.cluster_offset(c)
            self.data[off:off + len(chunk)] = chunk
        return chunks

    def ensure_chain(self, first, count):
        c = first
        n = 1
        while n < count:
            nxt = self.fat[c]
            if nxt >= 0x0FFFFFF8:
                nxt = self.alloc()
                self.fat[c] = nxt
            c = nxt
            n += 1
        return first

    def build(self, files, dirs=()):
        tree = {}
        for d in dirs:
            self._mkdirs(tree, d)
        for path in files:
            self._mkdirs(tree, path.rsplit('/', 1)[0] or '/')
        for path, content in files.items():
            tree[path] = content
        self._write_dir(tree, '/', self.g['root'], 0, True)
        self._write_fat()
        self._write_boot()
        return self.data

    def _mkdirs(self, tree, path):
        parts = [p for p in path.split('/') if p]
        cur = ''
        for p in parts:
            cur += '/' + p
            if cur not in tree:
                tree[cur] = None

    def _write_fat(self):
        g = self.g
        fat = bytearray(g['fatsz'] * SECTOR)
        for i, v in enumerate(self.fat):
            if i * 4 + 4 <= len(fat):
                struct.pack_into('<I', fat, i * 4, v)
        for copy in range(g['fats']):
            off = (g['rsvd'] + copy * g['fatsz']) * SECTOR
            self.data[off:off + len(fat)] = fat

    def _write_boot(self):
        g = self.g
        boot = bytearray(SECTOR)
        boot[0:3] = b'\xeb\x58\x90'
        boot[3:11] = b'SPIRITFO'
        struct.pack_into('<H', boot, 11, SECTOR)
        boot[13] = g['spc']
        struct.pack_into('<H', boot, 14, g['rsvd'])
        boot[16] = g['fats']
        boot[21] = 0xF8
        struct.pack_into('<H', boot, 24, 63)
        struct.pack_into('<H', boot, 26, 255)
        struct.pack_into('<I', boot, 32, g['sectors'])
        struct.pack_into('<I', boot, 36, g['fatsz'])
        struct.pack_into('<I', boot, 44, g['root'])
        struct.pack_into('<H', boot, 48, 1)
        struct.pack_into('<H', boot, 50, 6)
        boot[64] = 0x80
        boot[66] = 0x29
        struct.pack_into('<I', boot, 67, SERIAL)
        boot[71:82] = b'NO NAME    '
        boot[82:90] = b'FAT32   '
        boot[510:512] = b'\x55\xaa'
        info = bytearray(SECTOR)
        struct.pack_into('<I', info, 0, 0x41615252)
        struct.pack_into('<I', info, 484, 0x61417272)
        struct.pack_into('<I', info, 488, 0xFFFFFFFF)
        struct.pack_into('<I', info, 492, 0xFFFFFFFF)
        struct.pack_into('<I', info, 508, 0xAA550000)
        self.data[0:SECTOR] = boot
        self.data[SECTOR:2 * SECTOR] = info
        self.data[6 * SECTOR:7 * SECTOR] = boot
        self.data[7 * SECTOR:8 * SECTOR] = info

    def _write_dir(self, tree, path, cluster, parent, is_root):
        prefix = '' if path == '/' else path
        children = sorted(k for k in tree if k.startswith(prefix + '/') and
                          '/' not in k[len(prefix) + 1:])
        entries = []
        if not is_root:
            dot = bytearray(32)
            dot[0:11] = b'.          '
            dot[11] = ATTR_DIR
            struct.pack_into('<H', dot, 26, cluster & 0xFFFF)
            struct.pack_into('<H', dot, 20, (cluster >> 16) & 0xFFFF)
            entries.append(bytes(dot))
            dd = bytearray(32)
            dd[0:11] = b'..         '
            dd[11] = ATTR_DIR
            struct.pack_into('<H', dd, 26, parent & 0xFFFF)
            struct.pack_into('<H', dd, 20, (parent >> 16) & 0xFFFF)
            entries.append(bytes(dd))
        taken = set()
        subdirs = []
        for child in children:
            name = child[len(prefix) + 1:]
            content = tree[child]
            alias = _make_alias(name, taken)
            taken.add(alias)
            entries.extend(_lfn_entries(name, alias))
            if content is None:
                c = self.alloc()
                entries.append(_short_entry(alias, ATTR_DIR, c, 0))
                subdirs.append((child, c))
            else:
                first = 0
                if content:
                    first = self.alloc()
                    self.write_clusters(first, content)
                entries.append(_short_entry(alias, ATTR_ARCHIVE, first, len(content)))
        slots = len(entries) + 1
        per = self.g['spc'] * 16
        count = max(1, (slots + per - 1) // per)
        self.ensure_chain(cluster, count)
        c = cluster
        index = 0
        for e in entries:
            while index >= per:
                c = self.fat[c]
                index -= per
            off = self.cluster_offset(c) + index * 32
            self.data[off:off + 32] = e
            index += 1
        for child, c in subdirs:
            self._write_dir(tree, child, c, cluster if not is_root else 0, False)


def _manifest(files, generation, volume_id):
    body = bytearray(STORE_HEADER)
    body[0:8] = STORE_MAGIC
    struct.pack_into('<I', body, 8, 1)
    struct.pack_into('<Q', body, 12, generation)
    body[20:36] = volume_id
    names = sorted(files)
    if len(names) > 5:
        raise ValueError('persist store supports at most 5 files')
    out = bytearray(body)
    for name in names:
        content = files[name]
        e = bytearray(STORE_ENTRY)
        raw = name.encode('ascii')
        if not raw or len(raw) >= 64:
            raise ValueError('invalid persist path')
        e[0] = len(raw)
        e[1:1 + len(raw)] = raw
        struct.pack_into('<I', e, 1 + STORE_NAME, len(content))
        e[1 + STORE_NAME + 4:1 + STORE_NAME + 36] = hashlib.sha256(content).digest()
        out += e
    struct.pack_into('<I', out, 36, len(names))
    return bytes(out)


def build_volume(sectors, files, dirs=(), generation=None):
    builder = _Builder(sectors)
    work = dict(files)
    listdirs = list(dirs)
    if generation is not None:
        listdirs += ['/boot', '/notes', '/slots']
        volume_id = struct.pack('<I', SERIAL) + bytes(12)
        work['/boot/gen'] = _manifest(files, generation, volume_id)
    return bytes(builder.build(work, listdirs))


def create(files, volume_sectors=VOLUME_SECTORS, persist_files=None, generation=None, persist_dirs=()):
    """返回整盘镜像：卷 1 放 files，卷 2 放 persist_files（可选版本清单）。"""
    if volume_sectors != VOLUME_SECTORS:
        raise ValueError('kernel layout fixes both volumes at 64 MiB')
    vol1 = build_volume(volume_sectors, files)
    vol2 = build_volume(volume_sectors, persist_files or {}, persist_dirs, generation)
    return vol1 + vol2


def _read_chain(data, g, first):
    out = bytearray()
    if not first:
        return bytes(out)
    fat_off = g['rsvd'] * SECTOR
    c = first
    for _ in range(g['clusters']):
        off = (g['first_data'] + (c - 2) * g['spc']) * SECTOR
        out += data[off:off + g['spc'] * SECTOR]
        nxt = struct.unpack_from('<I', data, fat_off + c * 4)[0] & 0x0FFFFFFF
        if nxt >= 0x0FFFFFF8:
            break
        c = nxt
    return bytes(out)


def _geometry_from_volume(data):
    sectors = len(data) // SECTOR
    spc = data[13]
    rsvd = struct.unpack_from('<H', data, 14)[0]
    fats = data[16]
    fatsz = struct.unpack_from('<I', data, 36)[0]
    root = struct.unpack_from('<I', data, 44)[0]
    clusters = (sectors - rsvd - fats * fatsz) // spc
    return {'sectors': sectors, 'spc': spc, 'rsvd': rsvd, 'fats': fats, 'fatsz': fatsz,
            'clusters': clusters, 'first_data': rsvd + fats * fatsz, 'root': root}


def _entries(data, g, cluster):
    """产出 (name, attr, first_cluster, size)，跳过 . 与 ..。"""
    per = g['spc'] * 16
    c = cluster
    lfn = []
    while True:
        base = (g['first_data'] + (c - 2) * g['spc']) * SECTOR
        for slot in range(per):
            e = data[base + slot * 32:base + slot * 32 + 32]
            if len(e) < 32 or e[0] == 0:
                return
            if e[0] == 0xE5:
                lfn = []
                continue
            attr = e[11]
            if attr == ATTR_LFN:
                seq = e[0] & 0x1F
                if e[0] & 0x40:
                    lfn = [None] * (seq * 13)
                if lfn and seq <= len(lfn) // 13:
                    chunk = e[1:11] + e[14:26] + e[28:32]
                    for i in range(13):
                        lfn[(seq - 1) * 13 + i] = struct.unpack_from('<H', chunk, i * 2)[0]
                continue
            name = None
            if lfn:
                chars = []
                for u in lfn:
                    if u in (0, 0xFFFF):
                        break
                    chars.append(chr(u))
                name = ''.join(chars)
            if not name:
                raw = e[0:11]
                base_name = raw[0:8].decode('ascii', 'replace').rstrip()
                ext = raw[8:11].decode('ascii', 'replace').rstrip()
                name = base_name + ('.' + ext if ext else '')
            lfn = []
            if attr & 0x08 or name in ('.', '..'):
                continue
            first = (struct.unpack_from('<H', e, 20)[0] << 16) | struct.unpack_from('<H', e, 26)[0]
            size = struct.unpack_from('<I', e, 28)[0]
            yield name, attr, first, size
        nxt = struct.unpack_from('<I', data, g['rsvd'] * SECTOR + c * 4)[0] & 0x0FFFFFFF
        if nxt >= 0x0FFFFFF8:
            return
        c = nxt


def parse_volume(volume):
    """返回 (files, dirs)，路径均为卷内绝对路径。"""
    data = bytes(volume)
    g = _geometry_from_volume(data)
    files, dirs = {}, []

    def walk(cluster, prefix):
        for name, attr, first, size in _entries(data, g, cluster):
            path = prefix + '/' + name
            if attr & ATTR_DIR:
                dirs.append(path)
                walk(first, path)
            else:
                files[path] = _read_chain(data, g, first)[:size]

    walk(g['root'], '')
    return files, dirs


def read_manifest(volume):
    files, _ = parse_volume(volume)
    raw = files.get('/boot/gen')
    if not raw or len(raw) < STORE_HEADER or raw[0:8] != STORE_MAGIC:
        return None
    if struct.unpack_from('<I', raw, 8)[0] != 1:
        return None
    generation = struct.unpack_from('<Q', raw, 12)[0]
    count = struct.unpack_from('<I', raw, 36)[0]
    if count > 5 or len(raw) != STORE_HEADER + count * STORE_ENTRY:
        return None
    listed = {}
    for i in range(count):
        e = raw[STORE_HEADER + i * STORE_ENTRY:STORE_HEADER + (i + 1) * STORE_ENTRY]
        n = e[0]
        if not n:
            return None
        name = e[1:1 + n].decode('ascii', 'replace')
        size = struct.unpack_from('<I', e, 1 + STORE_NAME)[0]
        content = files.get(name)
        if content is None or len(content) != size:
            return None
        if hashlib.sha256(content).digest() != e[1 + STORE_NAME + 4:1 + STORE_NAME + 36]:
            return None
        listed[name] = content
    return generation, listed


def disk_volume(disk, index):
    return bytes(disk)[index * VOLUME_BYTES:(index + 1) * VOLUME_BYTES]


if __name__ == '__main__':
    import argparse
    import pathlib
    ap = argparse.ArgumentParser(description='build a two-volume FAT32 disk image')
    ap.add_argument('--out', required=True)
    ap.add_argument('files', nargs='*', help='DEST=SOURCE')
    args = ap.parse_args()
    table = {}
    for item in args.files:
        dest, src = item.split('=', 1)
        table[dest] = pathlib.Path(src).read_bytes()
    pathlib.Path(args.out).write_bytes(create(table))
