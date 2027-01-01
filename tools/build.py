"""Build entirely inside the workspace using the pinned local Zig C toolchain."""
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path, PurePath
import subprocess
import struct
import sys
import shutil
from rust_archive import stack_probe_member
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
sys.path.insert(0, str(ROOT / 'tools' / 'package'))
from sfpack import Crypto, pack, bundle
from mkfat import create as create_fat32
import trust_policy
import build_musl
import abi_corpus

os.chdir(ROOT)
(ROOT / 'build').mkdir(exist_ok=True)
(ROOT / '.cache').mkdir(exist_ok=True)
for key in ['TEMP', 'TMP', 'TMPDIR', 'XDG_CACHE_HOME', 'ZIG_GLOBAL_CACHE_DIR', 'ZIG_LOCAL_CACHE_DIR']:
    os.environ[key] = str(ROOT / '.cache' / key.lower())
    Path(os.environ[key]).mkdir(exist_ok=True)
os.environ['PYTHONPYCACHEPREFIX'] = str(ROOT / '.cache' / 'pycache')
LINUX = hasattr(os, 'uname') and os.uname().sysname == 'Linux'
ZIG = str(ROOT / ('.tools/zig/zig' if LINUX else '.tools/zig/zig.exe'))
# Host tests run natively; the EFI stub stays PE/COFF through the windows-gnu target.
HOST = 'x86_64-linux-gnu' if LINUX else 'x86_64-windows-gnu'
EXE = '' if LINUX else '.exe'
COMMON = ['-Iinclude', '-Ivendor/monocypher', '-Ibuild', '-g0', '-ffreestanding', '-fno-builtin', '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables', '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-mno-red-zone', '-mno-mmx', '-mno-sse', '-mno-sse2']
# 用户映像按函数/数据分区后配合 --gc-sections，剔除未引用的静态库成员。
# 这是 512 KiB 暂存区能够容纳 sf-persist（事务卷缓冲）的前提。
USER_SECTIONS = ['-ffunction-sections', '-fdata-sections']
# CRYPTO 移除 sha256.c：SHA-256 已由 rust/sfcore 提供（同符号 sf_sha256）。
CRYPTO = ['services/trust.c', 'services/trust_fingerprint.c', 'services/package.c', 'vendor/monocypher/monocypher.c', 'vendor/monocypher/monocypher-ed25519.c']
# Rust 组件（rust/sfcore）：纯逻辑静态库，按链接目标选择编译变体。
# - none : x86_64-unknown-none      内核与用户镜像（freestanding）
# - host : 当前宿主 ABI             sfcrypto 动态库与宿主测试
# - efi  : x86_64-pc-windows-gnu    UEFI 引导程序（PE/COFF，双平台同产物）
RUST_TARGET = {'none': 'x86_64-unknown-none', 'host': 'x86_64-unknown-linux-gnu' if LINUX else 'x86_64-pc-windows-gnu', 'efi': 'x86_64-pc-windows-gnu'}


def find_cargo():
    """定位 cargo：优先 PATH，其次 rustup 默认安装位置。"""
    import shutil
    exe = shutil.which('cargo')
    if exe:
        return exe
    home = Path.home() / '.cargo' / 'bin' / ('cargo.exe' if os.name == 'nt' else 'cargo')
    if home.exists():
        return str(home)
    raise RuntimeError('cargo not found; install rustup with targets x86_64-unknown-none, '
                       + RUST_TARGET['host'] + ', x86_64-pc-windows-gnu')


def rust_lib(kind):
    """构建（或增量复用）sfcore 静态库，返回给定变体的 libsfcore.a 路径。

    始终调用 cargo：未变更时增量构建近乎零开销，源码变更则自动重编译，
    避免"产物已存在导致源码更新被忽略"的问题。
    """
    target = RUST_TARGET[kind]
    out = ROOT / 'build' / 'rust' / target / 'release' / 'libsfcore.a'
    env = dict(os.environ, CARGO_TARGET_DIR=str(ROOT / 'build' / 'rust'))
    result = subprocess.run([find_cargo(), 'build', '--release', '--offline', '--target', target],
                            cwd=str(ROOT / 'rust' / 'sfcore'), env=env,
                            text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if result.returncode:
        print(result.stdout)
        raise RuntimeError('Rust build failed')
    if not out.exists():
        raise RuntimeError('Rust build produced no artifact: ' + str(out))
    if target == 'x86_64-pc-windows-gnu':
        # Zig's compiler-rt provides the Windows stack probe. Rust staticlib
        # bundles another strong definition, which otherwise clashes when
        # Zig pulls its combined runtime object into host/UEFI links.
        # Adapt a copy only; never alter Cargo's incremental output.
        compatible = out.with_name('libsfcore-zig.a')
        shutil.copyfile(out, compatible)
        member = stack_probe_member(out.read_bytes())
        if member:
            subprocess.run([ZIG, 'ar', 'd', str(compatible), member], check=True)
        return str(compatible)
    return str(out)


def run(args):
    result = subprocess.run([ZIG, 'cc', *args], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if result.returncode:
        print(result.stdout)
        raise RuntimeError('Compilation failed')


def build_accounts_table():
    """把 config/accounts.txt 编译成带盐值的账户表（仅含摘要，不含明文）。

    salt 由用户名确定性派生，使构建产物可复现；生产部署应换成随机盐。
    """
    source = ROOT / 'config' / 'accounts.txt'
    rounds = int(__import__('re').search(r'#define SF_ACCOUNT_HASH_ROUNDS (\d+)',
                                          (ROOT / 'include' / 'accounts.h').read_text(encoding='utf-8')).group(1))
    entries = []
    for raw in source.read_text(encoding='utf-8').splitlines():
        line = raw.strip()
        if not line or line.startswith('#'):
            continue
        name, uid, gid, password = line.split(':')
        if not (name[0].islower() and name.replace('-', '').replace('_', '').isalnum()
                and len(name) <= 8 and all(c.isdigit() or c.islower() or c in '-_' for c in name)):
            raise ValueError('Invalid account name: ' + name)
        if not uid.isdigit() or not gid.isdigit() or int(gid) > 65535 or int(uid) > 65535:
            raise ValueError('Invalid uid/gid for ' + name)
        if not password or len(password) > 32 or not all(32 <= ord(c) <= 126 for c in password):
            raise ValueError('Invalid password for ' + name + ' (1..32 printable ASCII)')
        entries.append((name, int(uid), int(gid), password))
    if not entries or len(entries) > 8:
        raise ValueError('Account database must contain 1..8 entries')
    if len({e[0] for e in entries}) != len(entries) or len({e[1] for e in entries}) != len(entries):
        raise ValueError('Account names and uids must be unique')
    roots = [e for e in entries if e[1] == 0]
    if len(roots) != 1 or roots[0][0] != 'root' or roots[0][2] != 0:
        raise ValueError('Account database requires exactly one uid-0 gid-0 root account')
    lines = []
    for name, uid, gid, password in entries:
        salt = hashlib.sha256(b'spiritfox-account:' + name.encode()).digest()[:16]
        digest = hashlib.sha256(salt + password.encode()).digest()
        for _ in range(rounds - 1):
            digest = hashlib.sha256(digest + salt).digest()
        lines.append(f'{name}:{uid}:{gid}:{salt.hex()}:{digest.hex()}')
    text = ''.join(line + '\n' for line in lines)
    header = '#define SF_ACCOUNT_BUILTIN_TEXT \\\n' + ' \\\n'.join(json.dumps(line + '\n') for line in lines)
    header += '\n#define SF_ACCOUNT_BUILTIN_BYTES ' + str(len(text)) + 'u\n'
    (ROOT / 'build' / 'accounts_table.h').write_text(header)


def elf_section(path, name, optional=False):
    """读取 ELF64 小端映像中指定节的 (addr, size)。"""
    data = Path(path).read_bytes()
    shoff = struct.unpack_from('<Q', data, 40)[0]
    shentsize = struct.unpack_from('<H', data, 58)[0]
    shnum = struct.unpack_from('<H', data, 60)[0]
    shstrndx = struct.unpack_from('<H', data, 62)[0]
    strtab_off = struct.unpack_from('<Q', data, shoff + shstrndx * shentsize + 24)[0]
    for i in range(shnum):
        off = shoff + i * shentsize
        name_off = struct.unpack_from('<I', data, off)[0]
        end = data.index(b'\0', strtab_off + name_off)
        if data[strtab_off + name_off:end] == name.encode():
            return struct.unpack_from('<Q', data, off + 16)[0], struct.unpack_from('<Q', data, off + 32)[0]
    if optional:
        return 0, 0
    raise RuntimeError(f'{path}: missing section {name}')


def elf_section_size(path, name):
    """读取 ELF64 小端映像中指定节的字节数（用于精确追加 stub/probe 代码段）。"""
    return elf_section(path, name)[1]


def linux_blob_source(blobs):
    """Emit assembler paths portably while binding its cache key to payloads."""
    blobs = [(symbol, path if isinstance(path, PurePath) else Path(path))
             for symbol, path in blobs]
    lines = ['.section .rodata,"a"', '.balign 4096']
    digest = hashlib.sha256()
    for _, path in blobs:
        digest.update(Path(path).read_bytes())
    lines.insert(0, '# blobs sha256 ' + digest.hexdigest())
    for symbol, path in blobs:
        lines += [f'.global __sf_linux_{symbol}_start', f'.global __sf_linux_{symbol}_end',
                  f'__sf_linux_{symbol}_start:', f'.incbin "{path.as_posix()}"',
                  f'__sf_linux_{symbol}_end:', '.balign 4096']
    return '\n'.join(lines) + '\n'


def build_linux_compat_blobs():
    """生成 S3 翻译器、S2 stub/探针、Linux 静态 PIE 工具与 syscall 探针。

    翻译器编译为位置无关 blob：.text/.rodata 在 0，.data/.bss 固定在 0x10000。
    sf-init 按 RX/RW 两段追加，因此必须保证链接结果不含动态重定位，且数据页
    不超过一页；任一条不满足即构建失败，而不是在运行期静默出错。
    """
    print('Building Linux compatibility blobs', flush=True)
    run(['-target', 'x86_64-freestanding-none', '-nostdlib', '-fpie', '-pie',
         '-Wl,-Bsymbolic', '-Wl,-e,_start', '-Wl,-T,tests/fixtures/linux_hello.ld',
         '-Wl,--build-id=none', 'tests/fixtures/linux_hello.S', '-o', 'build/linux_hello.elf'])
    texts = {}
    for name, entry in [('stub', '_sf_linux_stub_start'), ('probe', '_sf_linux_probe_start')]:
        elf = 'build/linux_compat_' + name + '.elf'
        run(['-target', 'x86_64-freestanding-none', '-nostdlib', '-Wl,-e,' + entry,
             '-Wl,-T,services/linux_compat.ld', '-Wl,--build-id=none',
             'services/linux_compat_' + name + '.S', '-o', elf])
        subprocess.run([ZIG, 'objcopy', '-O', 'binary', elf,
                        'build/linux_compat_' + name + '.bin'], check=True)
        texts[name] = elf_section_size(elf, '.text')

    translator_flags = ['-fpie', '-fno-jump-tables', '-fvisibility=hidden',
                        '-DSF_FILE_SYSCALL=lx_sys']
    translator = objects('linux-translator',
                         ['services/linux_compat.c', 'services/linux_errno.c',
                          'services/file_client.c', 'services/linux_translator_entry.S'],
                         extra=translator_flags)
    translator_elf = 'build/linux_compat_translator.elf'
    run(['-target', 'x86_64-freestanding-none', '-nostdlib', '-pie', '-Wl,-Bsymbolic',
         '-Wl,-e,_sf_linux_translator_start', '-Wl,-T,services/linux_translator.ld',
         '-Wl,--build-id=none',
         *translator, '-o', translator_elf])
    for name in ('.rela.dyn', '.rela.plt', '.rel.dyn', '.rel.plt'):
        if elf_section(translator_elf, name, optional=True)[1]:
            raise RuntimeError(f'Linux translator must not require {name}')
    data_offset, data_size = elf_section(translator_elf, '.data')
    if data_offset != 0x10000 or data_size > 4096:
        raise RuntimeError(f'Linux translator data layout invalid: offset {data_offset} '
                           f'size {data_size}')
    subprocess.run([ZIG, 'objcopy', '-O', 'binary', translator_elf,
                    'build/linux_compat_translator.bin'], check=True)
    blob = Path('build/linux_compat_translator.bin')
    image = blob.read_bytes()
    if len(image) > data_offset + 4096:
        raise RuntimeError('Linux translator binary exceeds code page + data page')
    blob.write_bytes(image + bytes(data_offset + 4096 - len(image)))

    fixtures = {}
    for name, define in [('true', 'TOOL_TRUE'), ('false', 'TOOL_FALSE'),
                         ('echo', 'TOOL_ECHO'), ('seq', 'TOOL_SEQ'),
                         ('cat', 'TOOL_CAT'), ('wc', 'TOOL_WC'), ('ls', 'TOOL_LS')]:
        fixtures[name] = build_linux_fixture('tool-' + name,
                                             ['tests/fixtures/linux_tool.c'], ['-D' + define])
    fixtures['sysprobe'] = build_linux_fixture('tool-sysprobe',
                                               ['tests/fixtures/linux_syscall_probe.c'], [])
    fixtures['thread'] = build_linux_fixture('tool-thread',
                                             ['tests/fixtures/linux_thread.c'], [])

    # S5：真实 musl 动态产物。装载器在装载期完成重定位，不运行 ld.so。
    musl = build_musl.build(ZIG)
    blobs = [('hello', 'build/linux_hello.elf'),
             ('stub', 'build/linux_compat_stub.bin'),
             ('probe', 'build/linux_compat_probe.bin'),
             ('translator', blob)]
    blobs += [(name, fixtures[name]) for name in fixtures]
    blobs += [('musl_hello', musl['hello']['path']),
              ('musl_libc', musl['libc']['path']),
              ('musl_libm', musl['libm']['path'])]
    # Zig 的编译缓存只按源文件内容做键；incbin 的外部文件变化不会使缓存失效。
    # 把嵌入内容的摘要写进源文件，确保 blob/夹具更新后一定重新汇编。
    (ROOT / 'build' / 'linux_blobs.S').write_text(linux_blob_source(blobs))
    header = ['#ifndef SF_LINUX_BLOBS_H', '#define SF_LINUX_BLOBS_H',
              f'#define SF_LINUX_STUB_TEXT_BYTES {texts["stub"]}u',
              f'#define SF_LINUX_PROBE_TEXT_BYTES {texts["probe"]}u',
              f'#define SF_LINUX_TRANSLATOR_TEXT_BYTES {data_offset}u',
              f'#define SF_LINUX_TRANSLATOR_DATA_OFFSET {data_offset}u',
              f'#define SF_LINUX_MUSL_HELLO_BYTES {musl["hello"]["bytes"]}u',
              f'#define SF_LINUX_MUSL_LIBC_BYTES {musl["libc"]["bytes"]}u',
              f'#define SF_LINUX_MUSL_LIBM_BYTES {musl["libm"]["bytes"]}u']

    def digest_array(name, data):
        return ('static const uint8_t ' + name + '[32] = {' +
                ','.join(str(b) for b in data) + '};')

    header.append(digest_array('sf_linux_musl_hello_digest', musl['hello']['sha256']))
    header.append(digest_array('sf_linux_musl_libc_digest', musl['libc']['sha256']))
    header.append(digest_array('sf_linux_musl_libm_digest', musl['libm']['sha256']))
    header.append('#endif')
    (ROOT / 'build' / 'linux_blobs.h').write_text('\n'.join(header) + '\n')


def strip_elf_program_headers(path, keep=(1, 2)):
    """只保留 PT_LOAD/PT_DYNAMIC，移除 lld 默认生成的 PT_GNU_STACK 等。

    Linux 装载器（services/linux_image.c）只接受加载相关段；夹具由 C 编译时
    lld 会附加 PT_GNU_STACK，必须在交给装载器前去掉。"""
    data = bytearray(Path(path).read_bytes())
    phoff = struct.unpack_from('<Q', data, 32)[0]
    phentsize = struct.unpack_from('<H', data, 54)[0]
    phnum = struct.unpack_from('<H', data, 56)[0]
    kept = []
    for i in range(phnum):
        offset = phoff + i * phentsize
        kind = struct.unpack_from('<I', data, offset)[0]
        if kind in keep:
            kept.append(bytes(data[offset:offset + phentsize]))
    for i, header in enumerate(kept):
        data[phoff + i * phentsize:phoff + (i + 1) * phentsize] = header
    struct.pack_into('<H', data, 56, len(kept))
    Path(path).write_bytes(data)


def build_linux_fixture(name, sources, defines):
    """把静态 PIE 工具/探针链接为 ELF，返回 ELF 路径。

    sf_init 对工具夹具走 sf_linux_elf_load，因此内嵌产物必须是完整 ELF；
    objcopy -O binary 会丢掉 ELF 头与程序头，装载器会以 SF_BAD_FORMAT 拒绝。
    """
    elf = 'build/linux_fixture_' + name + '.elf'
    objs = objects('fixture-' + name,
                   sources + ['tests/fixtures/linux_tool_start.S'],
                   defines=defines, extra=['-fpie', '-fno-jump-tables'])
    run(['-target', 'x86_64-freestanding-none', '-nostdlib', '-pie', '-Wl,-Bsymbolic',
         '-Wl,-e,_start', '-Wl,-T,tests/fixtures/linux_tool.ld', '-Wl,--build-id=none',
         *objs, '-o', elf])
    strip_elf_program_headers(elf)
    return elf



def compile_one(item):
    source, target, out, defines, extra, common = item
    run(['-target', target, *common, *extra, *defines, '-c', source, '-o', out])
    return out


def objects(name, sources, target='x86_64-freestanding-none', defines=(), extra=(), common=None):
    folder = ROOT / 'build' / name
    folder.mkdir(parents=True, exist_ok=True)
    flags = list(COMMON if common is None else common)
    items = [(s, target, str(folder / (s.replace('/', '_')+'.o')), list(defines), list(extra), flags) for s in sources]
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        return list(pool.map(compile_one, items))


def sf_image_max():
    """从单一 ABI 定义读取 SF_IMAGE_MAX，避免构建门与 C 头文件漂移。"""
    for line in (ROOT / 'include' / 'sf.h').read_text(encoding='utf-8').splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[0] == '#define' and parts[1] == 'SF_IMAGE_MAX':
            return int(parts[2].rstrip('ullUL'), 0)
    raise RuntimeError('SF_IMAGE_MAX not found in include/sf.h')


def check_rw_budget(name, elf_path):
    """门禁用户映像的可写 PT_LOAD 预算：剩余低于 10% 即构建失败。"""
    data = Path(elf_path).read_bytes()
    if data[:4] != b'\x7fELF':
        raise RuntimeError('RW budget: not an ELF image: ' + elf_path)
    phoff = struct.unpack_from('<Q', data, 32)[0]
    phentsize = struct.unpack_from('<H', data, 54)[0]
    phnum = struct.unpack_from('<H', data, 56)[0]
    used = 0
    for i in range(phnum):
        off = phoff + i * phentsize
        p_type = struct.unpack_from('<I', data, off)[0]
        p_flags = struct.unpack_from('<I', data, off + 4)[0]
        p_memsz = struct.unpack_from('<Q', data, off + 40)[0]
        if p_type == 1 and p_flags & 2:
            used += p_memsz
    available = sf_image_max()
    remaining = available - used
    pct = 100.0 * used / available
    print(f'RW budget {name}: {used} B used / {available} B available '
          f'({pct:.1f}%), remaining {remaining} B ({100.0 - pct:.1f}%)', flush=True)
    if used > available or remaining * 10 < available:
        raise RuntimeError(f'RW budget {name}: only {remaining} B left '
                           f'(need >= 10% of {available} B)')


def link_elf(name, objs, script):
    out = 'build/'+name+'.elf'
    entry = '_start64' if script.startswith('kernel/') else '_sf_start'
    flags = ['-target', 'x86_64-freestanding-none', '-nostdlib', '-static', '-Wl,-e,'+entry, '-Wl,-T,'+script, '-Wl,--build-id=none']
    if not script.startswith('kernel/'):
        flags.append('-Wl,--gc-sections')
    # 末尾追加 Rust 纯逻辑静态库：链接器仅拉取被引用的成员，
    # 未用到 Rust 符号的镜像不会因此增大。
    run([*flags, *objs, rust_lib('none'), '-o', out])
    # 内核有独立的内存布局，不参与用户映像 SF_IMAGE_MAX 预算门。
    if script == 'services/user.ld':
        check_rw_budget(name, out)
    return Path(out).read_bytes()


def build_declared_packages(shared, seed, application_seed, packages, disk_files):
    """构建 apps/<name>/ 与 services/<name>/ 中被 sf-package.json 声明的补充包。

    清单字段与 sfpack 一致，另加两个构建键：kind（app/module）与 sources
    （相对包目录的源文件列表）。目录名即产物名；由 `fox new` 生成骨架。
    """
    taken = {name for name, _ in packages}
    taken_names = {PurePath(name).stem for name, _ in packages}
    for base in (ROOT / 'apps', ROOT / 'services'):
        for spec_path in sorted(base.glob('*/sf-package.json')):
            folder = spec_path.parent
            spec = json.loads(spec_path.read_text(encoding='utf-8'))
            kind = spec.pop('kind', None)
            sources = spec.pop('sources', None)
            if kind not in ('app', 'module'):
                raise ValueError(str(spec_path) + ': kind 必须是 app 或 module')
            if not isinstance(sources, list) or not sources:
                raise ValueError(str(spec_path) + ': sources 必须是非空数组')
            if folder.name in taken_names:
                raise ValueError(str(spec_path) + ': 名称与既有产物重复 ' + folder.name)
            taken_names.add(folder.name)
            paths = []
            for source in sources:
                path = folder / source
                if not path.is_file():
                    raise ValueError(str(spec_path) + ': 缺少源文件 ' + str(source))
                paths.append(path.relative_to(ROOT).as_posix())
            package_name = folder.name + ('.sfk' if kind == 'app' else '.sfmod')
            if package_name in taken:
                raise ValueError(str(spec_path) + ': 包名重复 ' + package_name)
            taken.add(package_name)
            image = link_elf(folder.name, shared + objects(folder.name, paths, extra=USER_SECTIONS), 'services/user.ld')
            data = pack(spec, image, 2 if kind == 'app' else 1,
                        application_seed if kind == 'app' else seed)
            packages.append((package_name, data))
            disk_files[('/bin/' if kind == 'app' else '/modules/') + package_name] = data
            print('Declared package', package_name, 'from', spec_path.relative_to(ROOT).as_posix(), flush=True)


def main(policy_path=None):
    print('Building host package verifier', flush=True)
    crypto_lib = 'build/sfcrypto.so' if LINUX else 'build/sfcrypto.dll'
    # 宿主变体 Rust 静态库随 CRYPTO 一起进入 sfcrypto 动态库（sfpack 经 ctypes 调用）。
    run(['-target', HOST, '-shared', '-O2', *(['-fPIC'] if LINUX else []), '-Iinclude', '-Ivendor/monocypher', 'tools/package/crypto_host.c', 'services/native_image.c', *CRYPTO, rust_lib('host'), '-o', crypto_lib])
    keys = ROOT / '.keys'
    keys.mkdir(exist_ok=True)
    seedfile = keys / 'development.seed'
    if not seedfile.exists():
        seedfile.write_bytes(os.urandom(32))
    seed = seedfile.read_bytes()
    crypto = Crypto()
    pub = crypto.key(seed)[1]
    # Separate module/app signing roles, plus an app-only standby anchor for
    # runtime revocation workflows. Explicit policies remain authoritative.
    backup = keys / 'backup.seed'
    if not backup.exists():
        backup.write_bytes(os.urandom(32))
    backup_pub = crypto.key(backup.read_bytes())[1]
    Path('build/development.pub').write_bytes(pub)
    Path('build/backup.pub').write_bytes(backup_pub)
    application_seedfile = keys / 'application.seed'
    if not application_seedfile.exists():
        application_seedfile.write_bytes(os.urandom(32))
    application_seed = application_seedfile.read_bytes()
    application_pub = Crypto().key(application_seed)[1]
    if application_pub == pub:
        raise ValueError('Module and application signing keys must be distinct')
    Path('build/application.pub').write_bytes(application_pub)
    explicit_policy = policy_path is not None
    policy_path = Path(policy_path) if explicit_policy else keys / 'trust-policy.json'
    policy_path = policy_path.resolve()
    if not policy_path.is_relative_to(ROOT):
        raise ValueError('Trust policy must be inside the workspace')
    policy = trust_policy.load(policy_path) if explicit_policy or policy_path.exists() else trust_policy.development(pub, application_pub)
    if not explicit_policy and not policy_path.exists():
        policy['keys'].append({'public_key':backup_pub.hex(),'usage':['app'],'revoked':False})
    for signer, usage in [(pub, 'module'), (application_pub, 'app')]:
        if not any(k['public_key'] == signer.hex() and not k['revoked'] and usage in k['usage'] for k in policy['keys']):
            raise ValueError('Current build requires an active ' + usage + ' signing key in the trust policy')
    Path('build/trust.h').write_text(trust_policy.header(policy))
    Path('build/trust-policy.json').write_text(json.dumps(policy, indent=2)+'\n')
    build_accounts_table()
    build_linux_compat_blobs()
    print('Building userspace packages', flush=True)
    shared = objects('user-common', ['services/start.S', 'services/memory.c', 'services/libsf.c', 'services/arguments.c'], extra=USER_SECTIONS)
    # sf-init：argparse.c/net_proto.c/sha256.c 已迁入 rust/sfcore，由 link_elf 追加链接。
    boot_selftest = '-DSF_BOOT_SELFTEST=' + ('1' if os.environ.get('SPIRITFOX_BOOT_SELFTEST') == '1' else '0')
    # 启动自检独立编译单元：只有测试构建才加入源列表，产品镜像不含其代码。
    init_sources = ['services/init.c', 'services/init_boot.c', 'services/init_launch.c', 'services/init_service.c', 'services/init_shell.c', 'services/init_surface.c', 'services/init_net.c', 'services/init_time.c', 'services/init_projection.c']
    if os.environ.get('SPIRITFOX_BOOT_SELFTEST') == '1':
        # Only the diagnostic Root needs to resolve the candidate's read view.
        init_sources.extend(['services/init_selftest.c', 'services/persist_volume.c',
                             'services/gpt.c', 'services/fs_driver.c'])
    # ABI 兼容语料：所有构建校验签名与哈希；测试构建重新签名并写入启动期执行清单。
    if os.environ.get('SPIRITFOX_BOOT_SELFTEST') == '1':
        corpus_packages = abi_corpus.prepare(seed, application_seed)
    else:
        abi_corpus.verify()
        abi_corpus.HEADER_PATH.unlink(missing_ok=True)
        corpus_packages = []
    init = shared + objects('init', [*init_sources, 'services/pointer_input.c', 'services/input_event.c', 'services/surface.c', 'services/usb_input.c', 'services/console_policy.c', 'services/launch_policy.c', 'services/file_rpc.c', 'services/emergency_console.c', 'services/native_image.c', 'services/persist_candidate.c', 'services/storage.c', 'services/storage_reply_owner.c', 'services/persist_client.c', 'services/manager.c', 'services/init_pkg.c', 'services/pkg_registry.c', 'services/pkg_resolve.c', 'services/pkg_manager.c', 'services/install_package.c', 'services/lifecycle_rpc.c', 'services/supervisor.c', 'services/namespace_frontend.c', 'services/namespace_client.c', 'services/namespace_handles.c', 'services/namespace_transport.c', 'services/accounts.c', 'services/session.c', 'services/linux_image.c', 'build/linux_blobs.S', *CRYPTO], extra=USER_SECTIONS, defines=[boot_selftest])
    packages = list(corpus_packages)
    image = link_elf('sf-init', init, 'services/user.ld')
    manifest = {'module_id': 'org.spiritfox.init', 'version': '0.1.0', 'category': 'bootstrap', 'requested_caps': ['bootstrap'], 'resource_limits': {'memory': 2097152}}
    packages.append(('sf-init.sfmod', pack(manifest, image, 1, seed)))
    peer_probe = link_elf('foreigncap', shared + objects('foreigncap', ['services/foreigncap_probe.c'], extra=USER_SECTIONS), 'services/user.ld')
    packages.append(('foreigncap.sfmod', pack({'module_id': 'org.spiritfox.test.foreigncap', 'version': '0.1.0', 'category': 'service', 'requested_caps': [], 'resource_limits': {'memory': 131072}}, peer_probe, 1, seed)))
    disk_files = {'/etc/readme.txt': b'SpiritFoxOS read-only disk mounted through user-space virtio-blk.\n'}
    for name, role, kind in [('echo', 1, 1), ('sf-native', 2, 1), ('hello', 3, 2), ('fault', 4, 2), ('illegal', 5, 2), ('spinner', 6, 2), ('nx', 7, 2), ('probe', 8, 2), ('mmio', 10, 2), ('exitbusy', 12, 2), ('badrsp', 13, 2), ('fileprobe', 14, 2), ('readprobe', 15, 2), ('argprobe', 16, 2), ('captree', 17, 2), ('threadprobe', 18, 2), ('disk-echo', 1, 1), ('diskhello', 9, 2), ('diskupdate', 9, 2), ('disknext', 9, 2), ('diskfault', 4, 2), ('diskexit', 11, 2), ('diskspin', 6, 2), ('diskother', 9, 2)]:
        native_crypto = objects('native-crypto', CRYPTO, extra=USER_SECTIONS) if role == 2 else []
        defines = ['-DROLE='+str(role)]
        if role == 18:
            defines.append(boot_selftest)
        image = link_elf(name, shared + native_crypto + objects(name, ['services/program.c'], defines=defines, extra=USER_SECTIONS), 'services/user.ld')
        manifest = {('module_id' if kind == 1 else 'app_id'): 'org.spiritfox.'+('native' if name == 'sf-native' else name), 'version': '0.1.0', 'requested_caps': ['stdio'] if role in (3, 9, 18) else [], 'resource_limits': {'memory': 262144 if role == 2 else 131072}}
        if name in ('fileprobe','readprobe','fault','spinner','argprobe'):
            manifest['requested_caps'] = ['stdio','namespace.read']
        if name in ('diskfault', 'diskexit', 'diskspin', 'disknext', 'diskupdate'):
            manifest.update(app_id='org.spiritfox.diskhello', version='0.2.0' if name=='diskupdate' else '0.3.0')
        if kind == 1:
            manifest['category'] = 'runtime' if role == 2 else 'service'
        else:
            manifest['runtime_id'] = 'org.spiritfox.native'
            manifest['app_abi'] = 1
        package_name = name+('.sfmod' if kind == 1 else '.sfk')
        signing_seed = seed if kind == 1 else application_seed
        package_bytes = pack(manifest, image, kind, signing_seed)
        if name=='disknext':
            for label,version in [('short','0.3'),('leading','00.3.0'),('overflow','4294967296.0.0'),('suffix','0.3.0-alpha')]:
                Path('build/version-'+label+'.sfk').write_bytes(pack(dict(manifest,version=version),image,kind,signing_seed))
        if name.startswith('disk'):
            disk_files[('/modules/' if kind == 1 else '/bin/')+package_name] = package_bytes
            Path('build/'+package_name).write_bytes(package_bytes)
        else:
            packages.append((package_name, package_bytes))
    rpc_image = link_elf('rpcprobe',shared+objects('rpcprobe',['services/rpcprobe.c']),'services/user.ld')
    rpc_manifest = {'app_id':'org.spiritfox.rpcprobe','version':'0.1.0','runtime_id':'org.spiritfox.native','app_abi':1,'requested_caps':['stdio','namespace.read'],'resource_limits':{'memory':131072}}
    packages.append(('rpcprobe.sfk',pack(rpc_manifest,rpc_image,2,application_seed)))
    # D0.4 surface 探针：创建像素 SHM、attach 到 wm、提交带 damage 的双缓冲帧。
    probe_image = link_elf('surfaceprobe',shared+objects('surface-probe',['services/surface_probe.c','services/input_event.c']),'services/user.ld')
    probe_manifest = {'app_id':'org.spiritfox.surfaceprobe','version':'0.1.0','runtime_id':'org.spiritfox.native','app_abi':1,'requested_caps':['stdio','namespace.read','gui.surface'],'resource_limits':{'memory':131072}}
    packages.append(('surfaceprobe.sfk',pack(probe_manifest,probe_image,2,application_seed)))
    # D0.5 DOOM：vendored doomgeneric 核心 + apps/doom 平台层。
    # 第三方引擎按 GPL-2.0-or-later 使用，WAD 资产不入库（见 tools/doom_asset.py）。
    doom_core = """am_map d_event d_items d_iwad d_loop d_main d_mode d_net doomdef
        doomgeneric doomstat dstrings dummy f_finale f_wipe g_game hu_lib hu_stuff
        i_cdmus i_endoom i_input i_joystick i_scale i_sound i_system i_timer i_video
        info m_argv m_bbox m_cheat m_config m_controls m_fixed m_menu m_misc m_random
        memio p_ceilng p_doors p_enemy p_floor p_inter p_lights p_map p_maputl
        p_mobj p_plats p_pspr p_saveg p_setup p_sight p_spec p_switch p_telept
        p_tick p_user r_bsp r_data r_draw r_main r_plane r_segs r_sky r_things
        s_sound sha1 sounds st_lib st_stuff statdump tables v_video w_checksum
        w_file w_main w_wad wi_stuff z_zone""".split()
    doom_sources = ['third_party/doom/' + name + '.c' for name in doom_core]
    doom_sources += ['apps/doom/main.c', 'apps/doom/dg_sf.c', 'apps/doom/w_file_sf.c',
                     'apps/doom/mini_libc.c', 'apps/doom/file_layer.c',
                     'services/input_event.c', 'services/file_client.c']
    # 引擎按 x86_64 SysV 传递实数，必须启用 SSE；-w 让第三方源码不触发项目的 -Werror。
    doom_flags = USER_SECTIONS + ['-w', '-Iapps/doom/include', '-Ithird_party/doom',
                                  '-DDOOMGENERIC_RESX=320', '-DDOOMGENERIC_RESY=200',
                                  '-mcpu=x86_64']
    doom_common = [flag for flag in COMMON if flag not in ('-mno-sse', '-mno-sse2', '-mno-mmx')]
    doom_image = link_elf('sf-doom', shared + objects('doom', doom_sources, extra=doom_flags,
                                                      common=doom_common), 'services/user.ld')
    doom_manifest = {'app_id': 'org.spiritfox.doom', 'version': '0.1.0',
                     'runtime_id': 'org.spiritfox.native', 'app_abi': 1,
                     'requested_caps': ['stdio', 'namespace.read', 'gui.surface'],
                     'resource_limits': {'memory': 16777216}}
    doom_package = pack(doom_manifest, doom_image, 2, application_seed)
    Path('build/doom.sfk').write_bytes(doom_package)
    # guit 与 runat 一样按包名从启动 bundle 取应用；WAD 仍只在只读游戏盘。
    packages.append(('doom.sfk', doom_package))
    doom_wad = ROOT / 'build' / 'doom1.wad'
    if doom_wad.exists():
        # /etc/readme.txt 让带 SF_BOOT_SELFTEST 的启动也能通过只读挂载检查；
        # WAD 约 4 MiB，FAT32 卷 64 MiB；只进 doom.img，不占 bundle。
        # 当前块设备层要求 legacy 镜像为双卷（128 MiB），第二个卷留空。
        Path('build/doom.img').write_bytes(create_fat32({'/etc/readme.txt': b'SpiritFoxOS doom disk\n',
                                                          '/games/doom.sfk': doom_package,
                                                          '/games/doom1.wad': doom_wad.read_bytes()}))
    else:
        print('DOOM: build/doom1.wad missing; run "python3 tools/doom_asset.py --fetch" to install it', flush=True)
    fp_image = link_elf('fpprobe',shared+objects('fpprobe',['services/fpprobe.c']),'services/user.ld')
    fp_manifest = {'app_id':'org.spiritfox.fpprobe','version':'0.1.0','runtime_id':'org.spiritfox.native','app_abi':1,'requested_caps':['stdio'],'resource_limits':{'memory':131072}}
    packages.append(('fpprobe.sfk',pack(fp_manifest,fp_image,2,application_seed)))
    client_image = link_elf('fileclient',shared+objects('file-client',['services/file_client.c'])+objects('fileclient',['services/fileclient_probe.c']),'services/user.ld')
    caplimit_image = link_elf('caplimit',shared+objects('caplimit-file-client',['services/file_client.c'])+objects('caplimit',['services/caplimit_probe.c']),'services/user.ld')
    caplimit_manifest = {'app_id':'org.spiritfox.caplimit','version':'0.1.0','runtime_id':'org.spiritfox.native','app_abi':1,'requested_caps':['stdio','namespace.read'],'resource_limits':{'memory':131072}}
    packages.append(('caplimit.sfk',pack(caplimit_manifest,caplimit_image,2,application_seed)))
    cancel_image = link_elf('cancelprobe',shared+objects('cancelprobe',['services/cancel_probe.c']),'services/user.ld')
    cancel_manifest = {'app_id':'org.spiritfox.cancelprobe','version':'0.1.0','runtime_id':'org.spiritfox.native','app_abi':1,'requested_caps':['stdio'],'resource_limits':{'memory':131072}}
    packages.append(('cancelprobe.sfk',pack(cancel_manifest,cancel_image,2,application_seed)))
    revoke_image = link_elf('revokeprobe',shared+objects('revokeprobe',['services/revocation_probe.c']),'services/user.ld')
    revoke_manifest = {'app_id':'org.spiritfox.revokeprobe','version':'0.1.0','runtime_id':'org.spiritfox.native','app_abi':1,'requested_caps':['stdio'],'resource_limits':{'memory':131072}}
    packages.append(('revokeprobe.sfk',pack(revoke_manifest,revoke_image,2,application_seed)))
    branch_image = link_elf('branchprobe',shared+objects('branchprobe',['services/branch_probe.c']),'services/user.ld')
    branch_manifest = {'app_id':'org.spiritfox.branchprobe','version':'0.1.0','runtime_id':'org.spiritfox.native','app_abi':1,'requested_caps':['stdio'],'resource_limits':{'memory':131072}}
    packages.append(('branchprobe.sfk',pack(branch_manifest,branch_image,2,application_seed)))
    client_manifest = {'app_id':'org.spiritfox.fileclient','version':'0.1.0','runtime_id':'org.spiritfox.native','app_abi':1,'requested_caps':['stdio','namespace.read'],'resource_limits':{'memory':131072}}
    packages.append(('fileclient.sfk',pack(client_manifest,client_image,2,application_seed)))
    # S1 工作负载骨架：编辑器与文件管理器通过 runw 的可写目录委派访问用户数据。
    workload_caps = ['stdio','namespace.read','namespace.write']
    edit_image = link_elf('workload-edit',shared+objects('file-client',['services/file_client.c'])+objects('workload-edit',['services/workload_editor.c']),'services/user.ld')
    edit_manifest = {'app_id':'org.spiritfox.edit','version':'0.1.0','runtime_id':'org.spiritfox.native','app_abi':1,'requested_caps':workload_caps,'resource_limits':{'memory':131072}}
    packages.append(('sf-edit.sfk',pack(edit_manifest,edit_image,2,application_seed)))
    files_image = link_elf('workload-files',shared+objects('file-client',['services/file_client.c'])+objects('workload-files',['services/workload_files.c']),'services/user.ld')
    files_manifest = {'app_id':'org.spiritfox.files','version':'0.1.0','runtime_id':'org.spiritfox.native','app_abi':1,'requested_caps':['stdio','namespace.read'],'resource_limits':{'memory':131072}}
    packages.append(('sf-files.sfk',pack(files_manifest,files_image,2,application_seed)))
    pie_shared = objects('pie-common', ['services/start.S','services/memory.c','services/libsf.c','services/arguments.c'], defines=['-fpie'])
    pie_objs = pie_shared + objects('pieprobe',['services/pieprobe.c'],defines=['-fpie'])
    run(['-target','x86_64-freestanding-none','-nostdlib','-fpie','-pie','-Wl,-Bsymbolic','-Wl,-e,_sf_start','-Wl,-T,services/user-pie.ld','-Wl,--build-id=none',*pie_objs,'-o','build/pieprobe.elf'])
    pie_manifest = {'app_id':'org.spiritfox.pieprobe','version':'0.1.0','runtime_id':'org.spiritfox.native','app_abi':1,'native_profile':'relative-v1','requested_caps':['stdio','namespace.read'],'resource_limits':{'memory':131072}}
    pie_package = pack(pie_manifest,Path('build/pieprobe.elf').read_bytes(),2,application_seed)
    packages.append(('pieprobe.sfk',pie_package))
    disk_files['/bin/pieprobe.sfk'] = pie_package
    # sf-libsf：相对地址运行时库，导出有界 POSIX 子集，由导入表按名称/ABI 绑定。
    posix_shared = objects('posix-common', ['services/start.S','services/memory.c','services/file_client.c','services/arguments.c','services/sdk.c'], defines=['-fpie'])
    posix_lib = posix_shared + objects('posix-lib',['services/posix.c','services/heap.c'],defines=['-fpie'])
    run(['-target','x86_64-freestanding-none','-nostdlib','-fpie','-pie','-Wl,-Bsymbolic','-Wl,-e,_sf_start','-Wl,-T,services/user-pie.ld','-Wl,--build-id=none',*posix_lib,'-o','build/sf-libsf.elf'])
    posix_exports = ['open','read','write','close','lseek','fstat','stat','getpid','_exit','sleep','printf','puts','getenv','__errno_location','strerror','malloc','free','calloc','realloc']
    posix_lib_manifest = {'module_id':'org.spiritfox.posix','version':'0.1.0','category':'runtime',
                          'native_profile':'relative-v1','native_role':'library',
                          'native_exports':[{'name':name,'abi':'libsf-posix-1'} for name in posix_exports],
                          'requested_caps':[],'resource_limits':{'memory':131072}}
    posix_lib_package = pack(posix_lib_manifest,Path('build/sf-libsf.elf').read_bytes(),1,seed)
    packages.append(('sf-libsf.sfmod',posix_lib_package))
    posix_probe = pie_shared + objects('posixprobe',['services/posixprobe.c'],defines=['-fpie'])
    run(['-target','x86_64-freestanding-none','-nostdlib','-fpie','-pie','-Wl,-Bsymbolic','-Wl,-e,_sf_start','-Wl,-T,services/user-pie.ld','-Wl,--build-id=none',*posix_probe,'-o','build/posixprobe.elf'])
    posix_probe_manifest = {'app_id':'org.spiritfox.posixprobe','version':'0.1.0','runtime_id':'org.spiritfox.native','app_abi':1,
                            'native_profile':'relative-v1','native_library':'org.spiritfox.posix',
                            'native_imports':[{'name':name,'abi':'libsf-posix-1','slot':'__sf_import_'+name} for name in posix_exports],
                            'requested_caps':['stdio','namespace.read'],'resource_limits':{'memory':131072}}
    posix_probe_package = pack(posix_probe_manifest,Path('build/posixprobe.elf').read_bytes(),2,application_seed)
    packages.append(('posixprobe.sfk',posix_probe_package))
    image = link_elf('sf-virtio-blk', shared + objects('virtio-blk', ['services/virtio_blk.c']), 'services/user.ld')
    packages.append(('sf-virtio-blk.sfmod', pack({'module_id': 'org.spiritfox.virtio.blk', 'version': '0.1.0', 'category': 'driver', 'requested_caps': ['device.virtio-blk.trusted'], 'resource_limits': {'memory': 131072}}, image, 1, seed)))
    # 真实硬件存储驱动：AHCI/SATA 与 NVMe，同样通过 sf-init 的块 broker 提供服务。
    image = link_elf('sf-ahci', shared + objects('ahci', ['services/ahci.c']), 'services/user.ld')
    packages.append(('sf-ahci.sfmod', pack({'module_id': 'org.spiritfox.ahci', 'version': '0.1.0', 'category': 'driver', 'requested_caps': ['device.ahci.trusted'], 'resource_limits': {'memory': 131072}}, image, 1, seed)))
    image = link_elf('sf-nvme', shared + objects('nvme', ['services/nvme.c']), 'services/user.ld')
    packages.append(('sf-nvme.sfmod', pack({'module_id': 'org.spiritfox.nvme', 'version': '0.1.0', 'category': 'driver', 'requested_caps': ['device.nvme.trusted'], 'resource_limits': {'memory': 131072}}, image, 1, seed)))
    # xHCI USB HID：寄存器与 64 KiB DMA 由内核授权，输入经 SYS_INPUT_INJECT 回注。
    image = link_elf('sf-usb', shared + objects('usb', ['services/usb.c']), 'services/user.ld')
    packages.append(('sf-usb.sfmod', pack({'module_id': 'org.spiritfox.usb', 'version': '0.1.0', 'category': 'driver', 'requested_caps': ['device.usb.trusted'], 'resource_limits': {'memory': 131072}}, image, 1, seed)))
    # virtio-net：net_proto.c 帧逻辑已迁入 rust/sfcore。
    image = link_elf('sf-virtio-net', shared + objects('virtio-net', ['services/virtio_net.c']), 'services/user.ld')
    packages.append(('sf-virtio-net.sfmod', pack({'module_id': 'org.spiritfox.virtio.net', 'version': '0.1.0', 'category': 'driver', 'requested_caps': ['device.virtio-net.trusted'], 'resource_limits': {'memory': 131072}}, image, 1, seed)))
    # sf-time：读取 CMOS/RTC、处理 BCD/12 小时/闰年/时区并锚定内核墙钟。
    image = link_elf('sf-time', shared + objects('time', ['services/time_main.c', 'services/time_rtc.c']), 'services/user.ld')
    packages.append(('sf-time.sfmod', pack({'module_id': 'org.spiritfox.time', 'version': '0.1.0', 'category': 'service', 'requested_caps': ['platform.rtc.trusted'], 'resource_limits': {'memory': 131072}}, image, 1, seed)))
    # sf-persist：事务卷 + 更新状态机 + 块客户端，独立地址空间（约 296 KiB 常驻）。
    image = link_elf('sf-persist', shared + objects('persist', ['services/persist.c', 'services/persist_terminal.c', 'services/persist_idle.c', 'services/persist_snapshot.c', 'services/persist_verify.c', 'services/persist_stage.c', 'services/persist_driver_info.c', 'services/persist_metadata.c', 'services/persistence.c', 'services/persist_volume.c', 'services/fs_driver.c', 'services/fat32.c', 'services/ext2.c', 'services/gpt.c', 'services/fat_store.c', 'services/update.c', 'services/version.c', *CRYPTO], extra=USER_SECTIONS), 'services/user.ld')
    packages.append(('sf-persist.sfmod', pack({'module_id': 'org.spiritfox.persist', 'version': '0.1.0', 'category': 'service', 'requested_caps': [], 'resource_limits': {'memory': 524288}}, image, 1, seed)))
    # sf-fs：通用文件系统驱动层（FAT32）+ 命名空间与文件读取服务。
    # 块请求由 sf-init 的 broker 转发，模块自身不持有 virtio-blk 端点。
    image = link_elf('sf-fs', shared + objects('fs', ['services/fs_main.c', 'services/namespace_runtime.c', 'services/namespace_control.c', 'services/namespace.c', 'services/fs_driver.c', 'services/fs_mount.c', 'services/gpt.c', 'services/fat32.c', 'services/ext2.c', *CRYPTO], extra=USER_SECTIONS), 'services/user.ld')
    packages.append(('sf-fs.sfmod', pack({'module_id': 'org.spiritfox.fs.disk', 'version': '0.1.0', 'category': 'service', 'requested_caps': [], 'resource_limits': {'memory': 2097152}}, image, 1, seed)))
    # sf-wm：有界类 niri 平铺合成器；framebuffer 由 PID1 经 SYS_FB_GRANT 授权。
    image = link_elf('sf-wm', shared + objects('wm', ['services/sf_wm.c', 'services/tiling.c', 'services/launcher.c', 'services/sfk.c', 'services/surface.c']), 'services/user.ld')
    packages.append(('sf-wm.sfmod', pack({'module_id': 'org.spiritfox.wm', 'version': '0.1.0', 'category': 'service', 'requested_caps': [], 'resource_limits': {'memory': 262144}}, image, 1, seed)))
    # sf-gui-probe：演示应用注册，向 WM service 端点发送 OP_WM_REGISTER 后常驻。
    image = link_elf('sf-gui-probe', shared + objects('gui-probe', ['services/sf_gui_probe.c']), 'services/user.ld')
    packages.append(('sf-gui-probe.sfmod', pack({'module_id': 'org.spiritfox.gui-probe', 'version': '0.1.0', 'category': 'service', 'requested_caps': [], 'resource_limits': {'memory': 131072}}, image, 1, seed)))
    # 用户补充包：apps/<name>/ 与 services/<name>/ 下由 sf-package.json 声明。
    build_declared_packages(shared, seed, application_seed, packages, disk_files)
    Path('build/storage.img').write_bytes(create_fat32(disk_files))
    Path('build/persistent.img').write_bytes(create_fat32(disk_files,generation=8))
    # 空白可写盘：QEMU 测试以 mkfs /disk 现场建立 FAT32 双卷（128 MiB）。
    Path('build/storage-rw.img').write_bytes(bytes(128*1024*1024))
    for name, data in packages:
        Path('build/'+name).write_bytes(data)
    Path('build/bundle.bin').write_bytes(bundle(packages))
    errors = {8, 10, 11, 12, 13, 14, 17, 21, 29, 30}
    asm = ['.text']
    for i in range(256):
        asm += [f'.global isr_{i}', f'isr_{i}:']
        if i not in errors:
            asm.append('pushq $0')
        asm += [f'pushq ${i}', 'jmp interrupt_common']
    asm += ['.section .rodata', '.global isr_table', 'isr_table:'] + [f'.quad isr_{i}' for i in range(256)]
    Path('build/interrupts.S').write_text('\n'.join(asm)+'\n')
    build_kernel()


def build_kernel(*, smp_source='kernel/smp.c', prefix=''):
    """A test kernel and its ESP can live outside the production image paths."""
    print('Building Core 0', flush=True)
    # 内核：sched_policy.c 策略函数已迁入 rust/sfcore（sf_sched_pick）。
    kernel = objects(prefix+'kernel', ['kernel/entry.S', 'kernel/arch.c', 'kernel/bootlog.c', smp_source, 'kernel/core.c', 'kernel/pid.c', 'kernel/memory.c', 'kernel/compat.c', 'kernel/shm.c', 'kernel/ipc.c', 'kernel/device.c', 'kernel/pointer_input.c', 'kernel/acpi.c', 'kernel/clock.c', 'kernel/vtd_tables.c', 'kernel/iommu.c', 'services/memory.c', 'services/arguments.c', 'build/interrupts.S'])
    link_elf(prefix+'kernel', kernel, 'kernel/linker.ld')
    build_efi(prefix=prefix)


def build_efi(*, prefix=''):
    folder = Path('build') / prefix
    # Content-addressed incbin inputs prevent assembler caches reusing old bytes.
    embedded = {}
    for source in ['kernel.elf', 'bundle.bin']:
        data = ((folder if source == 'kernel.elf' else Path('build')) / source).read_bytes()
        name = (folder / (hashlib.sha256(data).hexdigest()[:24]+'-'+source)).as_posix()
        Path(name).write_bytes(data)
        embedded[source] = name
    payload = folder/'payload.S'
    payload.write_text('.section .rdata,"dr"\n.balign 4096\n.global __kernel_elf_start\n.global __kernel_elf_end\n__kernel_elf_start:\n.incbin "'+embedded['kernel.elf']+'"\n__kernel_elf_end:\n.balign 4096\n.global __bundle_start\n.global __bundle_end\n__bundle_start:\n.incbin "'+embedded['bundle.bin']+'"\n__bundle_end:\n')
    print('Building UEFI image', flush=True)
    efi = objects(prefix+'efi', ['boot/efi_stub/crt0-efi-x86_64.S', 'boot/efi_stub/efi_main.c', payload.as_posix(), 'services/memory.c', *CRYPTO], 'x86_64-windows-gnu')
    esp = folder/'esp/EFI/BOOT'
    esp.mkdir(parents=True, exist_ok=True)
    efi_path = esp / 'BOOTX64.EFI'
    # UEFI 引导程序为 PE/COFF：使用 windows-gnu 变体的 Rust 静态库。
    run(['-target', 'x86_64-windows-gnu', '-nostdlib', '-s', '-Wl,--entry,_start', '-Wl,--subsystem,efi_application', '-Wl,--image-base,0x10000000', *efi, rust_lib('efi'), '-o', str(efi_path)])
    # Zig 0.13's PE linker inserts wall-clock metadata. Normalize the optional
    # timestamp/checksum fields before testing this unsigned development image.
    pe_image = bytearray(efi_path.read_bytes())
    pe = struct.unpack_from('<I', pe_image, 60)[0]
    assert pe_image[pe:pe+4] == b'PE\0\0' and struct.unpack_from('<H', pe_image, pe+24)[0] == 0x20b
    struct.pack_into('<I', pe_image, pe+8, 0)
    struct.pack_into('<I', pe_image, pe+24+64, 0)
    efi_path.write_bytes(pe_image)
    print('Build complete:', (esp / 'BOOTX64.EFI').resolve(), flush=True)


if __name__ == '__main__':
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--trust-policy', type=Path)
    args = parser.parse_args()
    if args.trust_policy and not args.trust_policy.exists():
        parser.error('Explicit trust policy does not exist')
    main(args.trust_policy)
