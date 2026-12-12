"""ABI 兼容语料：冻结的签名包、离线校验与启动期回归执行。

ABI 快照只保证常量不漂移；本语料把历史签名包作为二进制输入固定下来，
在每次测试构建的 QEMU 启动中重新装载并执行，用于发现“旧包在新运行时上
行为变化”。语料只追加不重写，每个条目记录原始签名锚点、载荷哈希与预期
行为。
"""
import argparse
import datetime
import hashlib
import json
from pathlib import Path
import re
import struct
import sys

ROOT = Path(__file__).resolve().parents[1]
CORPUS_ROOT = ROOT / 'abi' / 'corpus'
HEADER_PATH = ROOT / 'build' / 'abi_corpus.h'
SCHEMA = 'spiritfoxos-abi-corpus-v1'
PACKAGE_FORMAT_ABI = 1
APP_ABI = 1
MAX_ENTRIES = 8
MAX_ANCHORS = 8
NAME_RE = re.compile(r'^[A-Za-z0-9][A-Za-z0-9._-]{0,30}$')
DATE_RE = re.compile(r'^\d{4}-\d{2}-\d{2}$')
HEX64 = re.compile(r'^[0-9a-f]{64}$')
ORIGIN_RE = re.compile(r'^[A-Za-z0-9][A-Za-z0-9._/-]{0,127}$')
MARKER_RE = re.compile(r'^[\x20-\x7e]{1,64}$')

KIND_BY_NAME = {'module': 1, 'app': 2}
SUFFIX_BY_KIND = {'module': '.sfmod', 'app': '.sfk'}
MANIFEST_KEYS = {
    'app': {'app_id', 'version', 'runtime_id', 'app_abi', 'native_profile'},
    'module': {'module_id', 'version', 'native_profile'},
}
PROFILES = {'static', 'relative-v1'}

sys.path.insert(0, str(ROOT / 'tools' / 'package'))
import sfpack  # noqa: E402

_crypto = None


class CorpusError(ValueError):
    pass


def _crypto_instance():
    global _crypto
    if _crypto is None:
        _crypto = sfpack.Crypto()
    return _crypto


def _fail(message):
    raise CorpusError('abi-corpus: ' + message)


def _read_json(path):
    try:
        return json.loads(Path(path).read_text(encoding='utf-8'))
    except (OSError, ValueError) as error:
        _fail(f'无法读取 {path}: {error}')


def _header(data):
    if len(data) < 264:
        _fail('包长度不足')
    magic = data[:8]
    if magic == b'SFMOD1\0\0':
        kind = 'module'
    elif magic == b'SFK1\r\n\x1a\n':
        kind = 'app'
    else:
        _fail('包魔数未知')
    total = struct.unpack_from('<Q', data, 16)[0]
    if total != len(data):
        _fail('包头长度与文件长度不一致')
    package_abi = struct.unpack_from('<H', data, 28)[0]
    manifest_offset = struct.unpack_from('<Q', data, 48)[0]
    manifest_size = struct.unpack_from('<Q', data, 56)[0]
    signature_offset = struct.unpack_from('<Q', data, 64)[0]
    if manifest_offset + manifest_size > signature_offset or signature_offset + 104 != len(data):
        _fail('包头区段越界')
    return kind, struct.unpack_from('<H', data, 24)[0], package_abi, manifest_offset, manifest_size, signature_offset


def _cbor_decode(data, pos=0, depth=0):
    if depth > 16 or pos >= len(data):
        _fail('清单 CBOR 越界或嵌套过深')
    initial = data[pos]
    pos += 1
    major, add = initial >> 5, initial & 31

    def argument():
        nonlocal pos
        if add < 24:
            return add
        size = 1 << (add - 24)
        if add > 27 or pos + size > len(data):
            _fail('清单 CBOR 参数越界')
        value = int.from_bytes(data[pos:pos + size], 'big')
        pos += size
        return value

    if major in (0, 1):
        value = argument()
        return (value if major == 0 else -1 - value), pos
    if major in (2, 3):
        size = argument()
        if pos + size > len(data):
            _fail('清单 CBOR 字符串越界')
        raw = data[pos:pos + size]
        pos += size
        if major == 3:
            try:
                return raw.decode('utf-8'), pos
            except UnicodeDecodeError:
                _fail('清单 CBOR 文本非法')
        return raw, pos
    if major == 4:
        size = argument()
        items = []
        for _ in range(size):
            item, pos = _cbor_decode(data, pos, depth + 1)
            items.append(item)
        return items, pos
    if major == 5:
        size = argument()
        result = {}
        for _ in range(size):
            key, pos = _cbor_decode(data, pos, depth + 1)
            value, pos = _cbor_decode(data, pos, depth + 1)
            if not isinstance(key, str) or key in result:
                _fail('清单 CBOR 映射键非法')
            result[key] = value
        return result, pos
    if major == 7:
        if add == 20:
            return False, pos
        if add == 21:
            return True, pos
        if add == 22:
            return None, pos
    _fail('清单 CBOR 类型不受支持')


def _manifest_fields(data):
    kind, kind_code, package_abi, offset, size, _ = _header(data)
    if kind_code != KIND_BY_NAME[kind]:
        _fail('包头 kind 与包类型不一致')
    if package_abi != PACKAGE_FORMAT_ABI:
        _fail(f'包格式 ABI 为 {package_abi}，期望 {PACKAGE_FORMAT_ABI}')
    manifest, end = _cbor_decode(data[offset:offset + size])
    if end != size or not isinstance(manifest, dict):
        _fail('清单 CBOR 尾随字节或根类型非法')
    profile = manifest.get('native_profile', 'static')
    if not isinstance(profile, str) or profile not in PROFILES:
        _fail('清单 native_profile 非法')
    if kind == 'app':
        if manifest.get('app_abi') != APP_ABI:
            _fail('清单 app_abi 与语料 ABI 不一致')
        fields = {
            'app_id': manifest.get('app_id'),
            'version': manifest.get('version'),
            'runtime_id': manifest.get('runtime_id'),
            'app_abi': manifest.get('app_abi'),
            'native_profile': profile,
        }
    else:
        fields = {
            'module_id': manifest.get('module_id'),
            'version': manifest.get('version'),
            'native_profile': profile,
        }
    if not isinstance(fields.get('version'), str) or not fields['version']:
        _fail('清单缺少 version')
    return kind, fields


def _entry_bundle_name(entry):
    return Path(entry['file']).name


def _package_path(root, entry):
    path = (root / entry['file']).resolve()
    packages = (root / 'packages').resolve()
    if path.parent != packages:
        _fail(f'条目 {entry.get("name")} 的路径不在 packages/ 下')
    return path


def _validate_expect(entry):
    expect = entry.get('expect')
    if not isinstance(expect, dict):
        _fail(f'条目 {entry.get("name")} 缺少 expect')
    if entry['kind'] == 'app':
        if set(expect) != {'exit', 'marker'}:
            _fail(f'条目 {entry["name"]} 的 app 预期字段不完整')
        if not isinstance(expect['exit'], int) or not 0 <= expect['exit'] <= 125:
            _fail(f'条目 {entry["name"]} 的 exit 越界')
        marker = expect['marker']
        if not isinstance(marker, str) or not MARKER_RE.match(marker):
            _fail(f'条目 {entry["name"]} 的 marker 非法')
    else:
        if set(expect) != {'echo'} or expect['echo'] != 'ping':
            _fail(f'条目 {entry["name"]} 的 module 预期必须为 echo=ping')


def _validate_index(index):
    if not isinstance(index, dict) or set(index) != {'schema', 'abi', 'anchors', 'entries'}:
        _fail('索引根字段非法')
    if index['schema'] != SCHEMA:
        _fail(f'索引 schema 必须为 {SCHEMA}')
    abi = index['abi']
    if not isinstance(abi, dict) or set(abi) != {'major', 'package_format', 'app_abi'}:
        _fail('索引 abi 字段非法')
    if abi['major'] != 1 or abi['package_format'] != PACKAGE_FORMAT_ABI or abi['app_abi'] != APP_ABI:
        _fail('索引 abi 与当前 ABI 1.0 不一致')
    anchors = index['anchors']
    if not isinstance(anchors, list) or not 1 <= len(anchors) <= MAX_ANCHORS:
        _fail('锚点数量越界')
    anchor_names = set()
    for anchor in anchors:
        if not isinstance(anchor, dict) or set(anchor) != {'name', 'public_key', 'added', 'note'}:
            _fail('锚点字段非法')
        if not NAME_RE.match(anchor['name']) or anchor['name'] in anchor_names:
            _fail('锚点名称非法或重复')
        if not HEX64.match(anchor['public_key']):
            _fail(f'锚点 {anchor["name"]} 公钥非法')
        if not DATE_RE.match(anchor['added']) or not isinstance(anchor['note'], str):
            _fail(f'锚点 {anchor["name"]} 元数据非法')
        anchor_names.add(anchor['name'])
    entries = index['entries']
    if not isinstance(entries, list) or not 1 <= len(entries) <= MAX_ENTRIES:
        _fail('语料条目数量越界')
    names, bundles = set(), set()
    for entry in entries:
        if not isinstance(entry, dict) or set(entry) != {'name', 'file', 'sha256', 'kind', 'anchor', 'manifest', 'origin', 'recorded', 'expect'}:
            _fail('语料条目字段非法')
        name, kind = entry['name'], entry['kind']
        if not isinstance(name, str) or not NAME_RE.match(name) or name in names:
            _fail('语料条目名称非法或重复')
        if kind not in KIND_BY_NAME:
            _fail(f'条目 {name} 的 kind 非法')
        bundle_name = _entry_bundle_name(entry)
        if len(bundle_name.encode()) >= 32 or bundle_name in bundles:
            _fail(f'条目 {name} 的 bundle 名称非法或重复')
        if entry['file'] != 'packages/' + name + SUFFIX_BY_KIND[kind]:
            _fail(f'条目 {name} 的文件名与名称/类型不匹配')
        if not HEX64.match(entry['sha256']):
            _fail(f'条目 {name} 的 sha256 非法')
        if entry['anchor'] not in anchor_names:
            _fail(f'条目 {name} 的锚点不存在')
        if not isinstance(entry['origin'], str) or not ORIGIN_RE.match(entry['origin']):
            _fail(f'条目 {name} 的 origin 非法')
        if not DATE_RE.match(entry['recorded']):
            _fail(f'条目 {name} 的 recorded 非法')
        manifest = entry['manifest']
        if not isinstance(manifest, dict) or set(manifest) != MANIFEST_KEYS[kind]:
            _fail(f'条目 {name} 的清单字段不完整')
        if not isinstance(manifest['version'], str) or not manifest['version']:
            _fail(f'条目 {name} 的 version 非法')
        if manifest['native_profile'] not in PROFILES:
            _fail(f'条目 {name} 的 native_profile 非法')
        _validate_expect(entry)
        names.add(name)
        bundles.add(bundle_name)


def load(root=CORPUS_ROOT):
    """读取并校验索引，返回 (index, {name: package_bytes})。"""
    root = Path(root)
    index = _read_json(root / 'index.json')
    _validate_index(index)
    anchors = {anchor['name']: bytes.fromhex(anchor['public_key']) for anchor in index['anchors']}
    packages = {}
    for entry in index['entries']:
        path = _package_path(root, entry)
        try:
            data = path.read_bytes()
        except OSError as error:
            _fail(f'无法读取 {entry["file"]}: {error}')
        if hashlib.sha256(data).hexdigest() != entry['sha256']:
            _fail(f'条目 {entry["name"]} 的载荷哈希不匹配')
        kind, fields = _manifest_fields(data)
        if kind != entry['kind'] or fields != entry['manifest']:
            _fail(f'条目 {entry["name"]} 的清单与索引不一致')
        signature_offset = struct.unpack_from('<Q', data, 64)[0]
        key_id = hashlib.sha256(anchors[entry['anchor']]).digest()
        if data[signature_offset:signature_offset + 32] != key_id:
            _fail(f'条目 {entry["name"]} 的签名 key_id 与锚点不匹配')
        if _crypto_instance().verify(data, anchors[entry['anchor']]) != 0:
            _fail(f'条目 {entry["name"]} 的原始签名校验失败')
        packages[entry['name']] = data
    return index, packages


def verify(root=CORPUS_ROOT):
    """离线校验全部语料条目，成功时返回索引。"""
    return load(root)[0]


def _assert_payload_preserved(original, resealed, signature_offset):
    if len(resealed) != len(original) or resealed[:signature_offset] != original[:signature_offset]:
        _fail('重新签名改变了载荷字节')


def prepare(module_seed, application_seed, root=CORPUS_ROOT, header=HEADER_PATH):
    """校验语料并用当前构建密钥重新签名，写入生成头文件。

    返回可直接追加进 bundle 的 (bundle_name, package_bytes) 列表。
    """
    index, packages = load(root)
    crypto = _crypto_instance()
    result = []
    for entry in index['entries']:
        data = packages[entry['name']]
        seed = module_seed if entry['kind'] == 'module' else application_seed
        signature_offset = struct.unpack_from('<Q', data, 64)[0]
        resealed = sfpack.seal(data, seed, crypto)
        _assert_payload_preserved(data, resealed, signature_offset)
        if crypto.verify(resealed, crypto.key(seed)[1]) != 0:
            _fail(f'条目 {entry["name"]} 的构建期签名无效')
        result.append((_entry_bundle_name(entry), resealed))
    Path(header).parent.mkdir(parents=True, exist_ok=True)
    Path(header).write_text(header_text(index), encoding='utf-8')
    return result


def header_text(index):
    lines = [
        '/* 生成文件：来自 abi/corpus/index.json，由 tools/abi_corpus.py 写入。 */',
        '#ifndef SF_ABI_CORPUS_H',
        '#define SF_ABI_CORPUS_H',
        '#include <stdint.h>',
        '#define SF_ABI_CORPUS_COUNT ' + str(len(index['entries'])) + 'u',
        'typedef struct {uint8_t kind;const char*name;int expect_status;const char*label;} SfAbiCorpusEntry;',
        'static const SfAbiCorpusEntry sf_abi_corpus_entries[SF_ABI_CORPUS_COUNT]={',
    ]
    for entry in index['entries']:
        name = _entry_bundle_name(entry)
        status = entry['expect']['exit'] if entry['kind'] == 'app' else 0
        label = 'ABI corpus ' + name
        if not MARKER_RE.match(name) or not MARKER_RE.match(label):
            _fail('条目名称无法安全写入 C 字符串')
        lines.append(f' {{{KIND_BY_NAME[entry["kind"]]},"{name}",{status},"{label}"}},')
    lines += ['};', '#endif', '']
    return '\n'.join(lines)


def _load_or_new_index(root):
    index_path = Path(root) / 'index.json'
    if index_path.exists():
        index = _read_json(index_path)
        _validate_index(index)
        return index
    return {
        'schema': SCHEMA,
        'abi': {'major': 1, 'package_format': PACKAGE_FORMAT_ABI, 'app_abi': APP_ABI},
        'anchors': [],
        'entries': [],
    }


def record(root, source, name, kind, seed, anchor_name, marker=None, expect_exit=0, origin='', note=''):
    """把签名包登记为语料条目；仅用于冻结新基线，不参与普通构建。"""
    root = Path(root)
    source = Path(source)
    if kind not in KIND_BY_NAME:
        _fail('--kind 必须为 app 或 module')
    if not NAME_RE.match(name):
        _fail('--name 非法')
    index = _load_or_new_index(root)
    if any(entry['name'] == name for entry in index['entries']):
        _fail(f'条目 {name} 已存在；语料不允许重写')
    if len(index['entries']) >= MAX_ENTRIES:
        _fail('语料条目已达上限')
    if not NAME_RE.match(anchor_name):
        _fail('--anchor 非法')
    try:
        data = source.read_bytes()
    except OSError as error:
        _fail(f'无法读取源包: {error}')
    crypto = _crypto_instance()
    source_kind, _ = _manifest_fields(data)
    if source_kind != kind:
        _fail(f'源包类型 {source_kind} 与 --kind {kind} 不一致')
    signed = sfpack.seal(data, seed, crypto)
    public_key = crypto.key(seed)[1]
    if crypto.verify(signed, public_key) != 0:
        _fail('源包重新签名后校验失败')
    signed_kind, fields = _manifest_fields(signed)
    if signed_kind != kind:
        _fail('源包类型在签名后发生变化')
    anchor = next((item for item in index['anchors'] if item['name'] == anchor_name), None)
    if anchor is None:
        if len(index['anchors']) >= MAX_ANCHORS:
            _fail('锚点已达上限')
        anchor = {'name': anchor_name, 'public_key': public_key.hex(), 'added': datetime.date.today().isoformat(), 'note': note}
        index['anchors'].append(anchor)
    elif anchor['public_key'] != public_key.hex():
        _fail(f'锚点 {anchor_name} 已绑定其它公钥')
    if kind == 'app':
        if marker is None:
            _fail('app 条目必须提供 --marker')
        expect = {'exit': expect_exit, 'marker': marker}
    else:
        expect = {'echo': 'ping'}
    relative = 'packages/' + name + SUFFIX_BY_KIND[kind]
    destination = root / relative
    destination.parent.mkdir(parents=True, exist_ok=True)
    destination.write_bytes(signed)
    index['entries'].append({
        'name': name,
        'file': relative,
        'sha256': hashlib.sha256(signed).hexdigest(),
        'kind': kind,
        'anchor': anchor_name,
        'manifest': fields,
        'origin': origin or str(source),
        'recorded': datetime.date.today().isoformat(),
        'expect': expect,
    })
    _validate_index(index)
    (root / 'index.json').write_text(json.dumps(index, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
    return index['entries'][-1]


def main(argv=None):
    parser = argparse.ArgumentParser(description='SpiritFoxOS ABI 兼容语料工具')
    sub = parser.add_subparsers(dest='command', required=True)
    verify_parser = sub.add_parser('verify', help='离线校验语料索引、哈希与签名')
    verify_parser.add_argument('--root', default=str(CORPUS_ROOT))
    record_parser = sub.add_parser('record', help='登记新的冻结包（需要本地种子，不提交）')
    record_parser.add_argument('--root', default=str(CORPUS_ROOT))
    record_parser.add_argument('--source', required=True)
    record_parser.add_argument('--name', required=True)
    record_parser.add_argument('--kind', required=True, choices=sorted(KIND_BY_NAME))
    record_parser.add_argument('--seed-file', required=True)
    record_parser.add_argument('--anchor', required=True)
    record_parser.add_argument('--marker')
    record_parser.add_argument('--exit', type=int, default=0)
    record_parser.add_argument('--origin', default='')
    record_parser.add_argument('--note', default='')
    args = parser.parse_args(argv)
    try:
        if args.command == 'verify':
            index = verify(args.root)
            print(f'ABI corpus OK: {len(index["entries"])} entries, {len(index["anchors"])} anchors')
        else:
            seed = Path(args.seed_file).read_bytes()
            entry = record(args.root, args.source, args.name, args.kind, seed, args.anchor, args.marker, args.exit, args.origin, args.note)
            print(f'recorded {entry["name"]} -> {entry["file"]}')
    except (CorpusError, OSError) as error:
        print(error, file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
