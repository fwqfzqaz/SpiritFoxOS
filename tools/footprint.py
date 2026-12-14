"""内核与 ring-3 模块足迹测量与预算门（路线图 R3）。

不依赖编译器工具链，直接解析构建产物：
  * `build/kernel.elf` 的 PT_LOAD 段：text/data/rodata/BSS 与映射合计；
  * 每个 `build/sf-*.sfmod` 的段描述符：代码段与常驻页；
  * `build/sf-init.sfmod` 内嵌清单的 `resource_limits.memory` 声明预算。

基线保存在 `tests/footprint-baseline.json`。默认门禁：
  * 内核各段与模块代码段/常驻页相对基线增长超过 5% 失败；
  * `sf-init` 映像不得超过清单声明；
  * 新增或消失的模块必须显式更新基线。

用法：
    python3 tools/footprint.py --write-baseline   # 显式更新基线（需审阅）
    python3 tools/footprint.py --check            # 测量当前产物并执行门禁
    python3 tools/footprint.py --json build/footprint.json
"""
import argparse
import json
import math
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BASELINE = ROOT / 'tests' / 'footprint-baseline.json'
SCHEMA = 'spiritfoxos-footprint-v1'
SFRW2_EVIDENCE = ROOT / 'build' / 'sfrw2-footprint.json'
SFRW2_SCHEMA = 'spiritfoxos-sfrw2-footprint-v1'
SFRW2_LIMIT = 512 * 1024
DEFAULT_GROWTH = 0.05
PAGE = 4096
MODULE_GLOB = 'sf-*.sfmod'


def _elf_load_segments(data):
    if len(data) < 64 or data[:7] != b'\x7fELF\x02\x01\x01':
        raise ValueError('expected little-endian ELF64 kernel image')
    fields = struct.unpack_from('<HHIQQQIHHHHHH', data, 16)
    phoff, phentsize, phnum = fields[4], fields[8], fields[9]
    if phentsize != 56 or phoff > len(data) or phnum * phentsize > len(data) - phoff:
        raise ValueError('ELF program table out of bounds')
    for index in range(phnum):
        yield struct.unpack_from('<IIQQQQQQ', data, phoff + index * phentsize)


def kernel_footprint(path):
    """按 PT_LOAD 段统计内核 text/rodata/data/BSS 与映射合计。"""
    text = rodata = data_bytes = bss = mapped = 0
    for typ, flags, _off, _va, _pa, filesz, memsz, _align in _elf_load_segments(path.read_bytes()):
        if typ != 1:
            continue
        mapped += memsz
        if flags & 1:
            text += memsz
        elif flags & 2:
            data_bytes += min(filesz, memsz)
            bss += memsz - min(filesz, memsz)
        else:
            rodata += memsz
    if not mapped:
        raise ValueError('kernel ELF has no PT_LOAD segments')
    return {
        'text_bytes': text,
        'rodata_bytes': rodata,
        'data_bytes': data_bytes,
        'bss_bytes': bss,
        'mapped_bytes': mapped,
    }


def _cbor(data, offset=0):
    """只解析包清单需要的 CBOR 子集：整数、文本、列表、映射与布尔/空值。"""
    def head(pos):
        if pos >= len(data):
            raise ValueError('CBOR out of bounds')
        initial = data[pos]
        major, extra = initial >> 5, initial & 31
        size = {0: 0, 1: 0, 2: 0, 3: 0, 4: 0, 5: 0, 7: 0}.get(major)
        if size is None:
            raise ValueError('unsupported CBOR major type ' + str(major))
        pos += 1
        if extra < 24:
            return major, extra, pos
        width = {24: 1, 25: 2, 26: 4, 27: 8}.get(extra)
        if width is None or pos + width > len(data):
            raise ValueError('unsupported CBOR length')
        value = int.from_bytes(data[pos:pos + width], 'big')
        return major, value, pos + width

    def value(pos):
        major, number, pos = head(pos)
        if major in (0, 1):
            return (number if major == 0 else -1 - number), pos
        if major == 3:
            if pos + number > len(data):
                raise ValueError('CBOR text out of bounds')
            return data[pos:pos + number].decode('utf-8'), pos + number
        if major == 4:
            items = []
            for _ in range(number):
                item, pos = value(pos)
                items.append(item)
            return items, pos
        if major == 5:
            result = {}
            for _ in range(number):
                key, pos = value(pos)
                item, pos = value(pos)
                result[key] = item
            return result, pos
        if major == 7:
            if number == 22:
                return False, pos
            if number == 23:
                return True, pos
            if number == 20:
                return None, pos
            raise ValueError('unsupported CBOR simple value')
        raise ValueError('unsupported CBOR major type ' + str(major))

    result, _ = value(offset)
    return result


def package_footprint(path):
    """解析 SFMOD 包：代码段、常驻页与清单声明的内存预算。"""
    data = path.read_bytes()
    if len(data) < 96 or not data.startswith(b'SFMOD1\0\0'):
        raise ValueError(str(path.name) + ': expected SFMOD1 package')
    header_size = struct.unpack_from('<I', data, 12)[0]
    total = struct.unpack_from('<Q', data, 16)[0]
    count = struct.unpack_from('<I', data, 36)[0]
    table = struct.unpack_from('<Q', data, 40)[0]
    if header_size != 96 or total != len(data) or count > 8 or table < 96 or table + count * 64 > len(data):
        raise ValueError(str(path.name) + ': package header out of bounds')
    code = resident = 0
    for index in range(count):
        typ, _flags, off, size, memory, _rva, _align, _reserved = struct.unpack_from(
            '<IIQQQQQ16s', data, table + index * 64)
        if typ not in (1, 2, 3, 4) or off > len(data) or size > len(data) - off or memory < size:
            raise ValueError(str(path.name) + ': segment descriptor out of bounds')
        resident += memory
        if typ == 1:
            code += memory
    manifest_offset = struct.unpack_from('<Q', data, 48)[0]
    manifest_length = struct.unpack_from('<Q', data, 56)[0]
    if manifest_offset > len(data) or manifest_length > len(data) - manifest_offset:
        raise ValueError(str(path.name) + ': manifest out of bounds')
    manifest = _cbor(data[manifest_offset:manifest_offset + manifest_length])
    if not isinstance(manifest, dict):
        raise ValueError(str(path.name) + ': manifest must be a map')
    limits = manifest.get('resource_limits')
    declared = limits.get('memory') if isinstance(limits, dict) else None
    if not isinstance(declared, int) or declared <= 0:
        raise ValueError(str(path.name) + ': manifest resource_limits.memory missing')
    return {
        'file_bytes': len(data),
        'code_bytes': code,
        'resident_bytes': resident,
        'resident_pages': math.ceil(resident / PAGE),
        'declared_bytes': declared,
    }


def measure(kernel='build/kernel.elf', module_dir='build'):
    kernel_path = ROOT / kernel
    modules = {}
    for path in sorted((ROOT / module_dir).glob(MODULE_GLOB)):
        modules[path.name] = package_footprint(path)
    if not kernel_path.exists() or not modules:
        return None
    result = {
        'schema': SCHEMA,
        'growth_limit': DEFAULT_GROWTH,
        'kernel': kernel_footprint(kernel_path),
        'modules': modules,
    }
    init = modules.get('sf-init.sfmod')
    if init:
        result['init'] = {
            'file': 'sf-init.sfmod',
            'image_bytes': init['resident_bytes'],
            'declared_bytes': init['declared_bytes'],
        }
    return result


def load_baseline(path=BASELINE):
    data = json.loads(Path(path).read_text(encoding='utf-8'))
    if data.get('schema') != SCHEMA:
        raise ValueError('unsupported footprint baseline schema in ' + str(path))
    return data


def save_baseline(data, path=BASELINE):
    Path(path).parent.mkdir(parents=True, exist_ok=True)
    Path(path).write_text(json.dumps(data, indent=1, ensure_ascii=False) + '\n', encoding='utf-8')


def sfrw2_problems(path=SFRW2_EVIDENCE):
    """校验 SFRWFS2 决策门 D10 证据：挂载态上限且与卷大小解耦。

    证据由 tests/host/test_sfrw2.c 生成：在两种卷大小下格式化并挂载，
    记录 sizeof(Sfrw2) 与卷块数，`constant` 表示两次测量相等。"""
    if not path.exists():
        return ['缺少 SFRWFS2 足迹证据: ' + str(path.relative_to(ROOT))
                + '（先运行 tools/test.py --only test_sfrw2）']
    try:
        data = json.loads(Path(path).read_text(encoding='utf-8'))
    except (OSError, ValueError) as error:
        return ['无法读取 SFRWFS2 足迹证据: ' + str(error)]
    problems = []
    if data.get('schema') != SFRW2_SCHEMA:
        problems.append('SFRWFS2 足迹证据 schema 不支持')
    mount = data.get('mount_state_bytes')
    if not isinstance(mount, int) or isinstance(mount, bool) or mount <= 0:
        problems.append('SFRWFS2 挂载态足迹无效: ' + repr(mount))
    elif mount > SFRW2_LIMIT:
        problems.append('SFRWFS2 挂载态超限: ' + str(mount) + ' > ' + str(SFRW2_LIMIT))
    if data.get('limit_bytes') != SFRW2_LIMIT:
        problems.append('SFRWFS2 足迹上限漂移: ' + repr(data.get('limit_bytes')))
    volumes = data.get('volumes_blocks')
    if (not isinstance(volumes, list) or len(volumes) < 2
            or any(not isinstance(v, int) or isinstance(v, bool) or v <= 0 for v in volumes)):
        problems.append('SFRWFS2 足迹证据缺少两种卷大小的测量: ' + repr(volumes))
    if data.get('constant') is not True:
        problems.append('SFRWFS2 挂载态足迹随卷大小变化')
    return problems


def check(current, baseline):
    """返回预算违规列表；空列表表示通过。"""
    problems = []
    growth = float(baseline.get('growth_limit', DEFAULT_GROWTH))

    def grew(label, actual, expected):
        allowed = expected + max(1, math.ceil(expected * growth))
        if actual > allowed:
            problems.append(f'{label} 增长超限: 基线={expected} 当前={actual} 上限={allowed}')

    if not current:
        return ['缺少足迹测量：先运行 make build 或 tools/limits.py --footprint-only']
    kernel = current.get('kernel') or {}
    base_kernel = baseline.get('kernel') or {}
    for key, label in [('text_bytes', '内核 text'), ('rodata_bytes', '内核 rodata'),
                       ('data_bytes', '内核 data'), ('bss_bytes', '内核 BSS'),
                       ('mapped_bytes', '内核映射合计')]:
        if key not in base_kernel or key not in kernel:
            problems.append('基线或当前缺少 ' + label)
            continue
        grew(label, kernel[key], base_kernel[key])

    init = current.get('init') or {}
    base_init = baseline.get('init') or {}
    if not init:
        problems.append('缺少 sf-init 足迹')
    else:
        if init.get('declared_bytes') != base_init.get('declared_bytes'):
            problems.append('sf-init 清单声明预算漂移: 基线=' + str(base_init.get('declared_bytes'))
                            + ' 当前=' + str(init.get('declared_bytes')))
        if init.get('image_bytes', 0) > init.get('declared_bytes', 0):
            problems.append('sf-init 映像超限: 映像=' + str(init.get('image_bytes'))
                            + ' 声明=' + str(init.get('declared_bytes')))

    base_modules = baseline.get('modules') or {}
    modules = current.get('modules') or {}
    for name in sorted(set(base_modules) - set(modules)):
        problems.append('模块消失: ' + name + '（需显式更新基线）')
    for name in sorted(set(modules) - set(base_modules)):
        problems.append('新增模块未入基线: ' + name + '（需显式更新基线）')
    for name in sorted(set(base_modules) & set(modules)):
        base = base_modules[name]
        now = modules[name]
        grew(name + ' 代码段', now.get('code_bytes', 0), base.get('code_bytes', 0))
        grew(name + ' 常驻页', now.get('resident_pages', 0), base.get('resident_pages', 0))
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--baseline', default=str(BASELINE), help='足迹基线 JSON 路径')
    parser.add_argument('--json', help='把当前测量写入指定路径')
    parser.add_argument('--write-baseline', action='store_true', help='用当前构建产物更新基线')
    parser.add_argument('--check', action='store_true', help='测量当前产物并执行预算门')
    args = parser.parse_args()

    current = measure()
    if current is None:
        raise SystemExit('footprint: 缺少 build/kernel.elf 或 build/sf-*.sfmod，先运行 tools/build.py')
    if args.json:
        (ROOT / args.json).write_text(json.dumps(current, indent=1, ensure_ascii=False) + '\n',
                                      encoding='utf-8')
    if args.write_baseline:
        save_baseline(current, args.baseline)
        print('footprint: 基线已更新 ' + args.baseline)
        return 0
    if args.check:
        try:
            baseline = load_baseline(args.baseline)
        except OSError as error:
            raise SystemExit('footprint: 无法读取基线 ' + str(error)) from None
        problems = check(current, baseline)
        problems += sfrw2_problems()
        if problems:
            print('FOOTPRINT GATE FAILED:')
            for line in problems:
                print('  ' + line)
            return 1
        print('FOOTPRINT GATE PASSED: ' + str(len(current['modules'])) + ' 个模块')
        return 0
    print(json.dumps(current, indent=1, ensure_ascii=False))
    return 0


if __name__ == '__main__':
    sys.exit(main())
