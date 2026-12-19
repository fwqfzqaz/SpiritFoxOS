"""SpiritFoxOS 统一开发脚手架入口。

把 `tools/*.py` 的现有能力收拢成一致的子命令，并补上环境诊断与
应用/模块生成器；构建、测试与打包逻辑仍然只有原有脚本一份实现。
"""
import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

from . import proc, scaffold, ui

ROOT = Path(__file__).resolve().parents[2]
PY = sys.executable
TOOLS = ROOT / 'tools'
QEMU_DIR = ROOT / 'tests' / 'qemu'

COMMANDS = ['setup', 'doctor', 'build', 'image', 'run', 'test', 'qemu', 'limits',
            'footprint', 'docs', 'lint', 'abi', 'package', 'new', 'release', 'dist',
            'clean', 'completion', 'usb', 'doom', 'gui']

EXAMPLES = """示例:
  fox setup                    准备工作区（Zig、Monocypher、QEMU/OVMF 检查）
  fox build && fox run         构建并交互启动
  fox test --host-only         只跑宿主与集成测试
  fox qemu list                列出全部 QEMU 场景
  fox new app hello2           生成可构建的 native 应用骨架
  fox new module demo          生成 ring-3 模块骨架
  fox package inspect build/hello.sfk
"""


def _script(name):
    return [PY, str(TOOLS / name)]


def _passthrough(base, extra):
    return [*base, *extra]


# --------------------------------------------------------------------------- 环境


def _zig_path():
    return ROOT / ('.tools/zig/zig.exe' if os.name == 'nt' else '.tools/zig/zig')


def _cargo_path():
    found = shutil.which('cargo')
    if found:
        return found
    home = Path.home() / '.cargo' / 'bin' / ('cargo.exe' if os.name == 'nt' else 'cargo')
    return str(home) if home.exists() else None


def _qemu_path():
    if os.name == 'nt':
        candidate = ROOT / '.tools/qemu/qemu-system-x86_64.exe'
        return str(candidate) if candidate.exists() else None
    return shutil.which('qemu-system-x86_64')


def _ovmf_paths():
    """返回可用的 OVMF code/vars 组合，Linux 使用系统包路径。"""
    if os.name == 'nt':
        candidates = [ROOT / '.tools/qemu/share']
    else:
        candidates = [Path('/usr/share/ovmf/x64'), Path('/usr/share/OVMF'), Path('/usr/share/edk2/x64')]
    for base in candidates:
        for code_name, vars_name in (('OVMF_CODE.4m.fd', 'OVMF_VARS.4m.fd'),
                                     ('OVMF_CODE_4M.fd', 'OVMF_VARS_4M.fd'),
                                     ('OVMF_CODE.fd', 'OVMF_VARS.fd')):
            code, vars_path = base / code_name, base / vars_name
            if code.exists() and vars_path.exists():
                return code, vars_path
    return None


def _rust_targets():
    rustup = shutil.which('rustup')
    if not rustup:
        return None
    try:
        result = subprocess.run([rustup, 'target', 'list', '--installed'], text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    except OSError:
        return None
    return {line.strip() for line in result.stdout.splitlines() if line.strip()}


def _require_toolchain():
    """在调用构建脚本前给出可执行的修复建议，而不是让子进程抛栈。"""
    missing = []
    if not _zig_path().exists():
        missing.append('Zig（运行 fox setup）')
    if not _cargo_path():
        missing.append('Cargo（安装 rustup）')
    if missing:
        ui.err('缺少构建工具链：' + '、'.join(missing))
        return False
    return True


def _require_build():
    efi = ROOT / 'build/esp/EFI/BOOT/BOOTX64.EFI'
    if not efi.exists():
        ui.err('缺少构建产物 ' + efi.relative_to(ROOT).as_posix())
        ui.info('先运行 fox build')
        return False
    return True


def cmd_setup(args, extra):
    ui.header('环境准备')
    code = proc.run(_script('bootstrap.py'), cwd=ROOT)
    if code:
        ui.err('bootstrap 失败，先修复上面的错误再重试')
        return code
    if args.rust:
        targets = ['x86_64-unknown-none', 'x86_64-pc-windows-gnu']
        if os.name != 'nt':
            targets.append('x86_64-unknown-linux-gnu')
        code = proc.run(['rustup', 'target', 'add', *targets], cwd=ROOT)
        if code:
            return code
    return cmd_doctor(args, extra)


def cmd_doctor(args, extra):
    ui.header('环境诊断')
    checks = []

    checks.append(('Python ≥ 3.11', sys.version_info >= (3, 11),
                   '%d.%d.%d' % sys.version_info[:3], True))
    zig = _zig_path()
    checks.append(('Zig 0.13.0', zig.exists(),
                   str(zig.relative_to(ROOT)) if zig.exists() else '运行 fox setup', True))
    monocypher = ROOT / 'vendor/monocypher/monocypher.c'
    checks.append(('Monocypher', monocypher.exists(),
                   'vendor/monocypher' if monocypher.exists() else '运行 fox setup', True))
    cargo = _cargo_path()
    checks.append(('Cargo', cargo is not None, cargo or '安装 rustup', True))
    targets = _rust_targets()
    if targets is None:
        checks.append(('Rust 目标', False, 'rustup 不可用', False))
    else:
        required = ['x86_64-unknown-none', 'x86_64-pc-windows-gnu']
        host = 'x86_64-unknown-linux-gnu'
        missing = [name for name in required if name not in targets]
        if os.name != 'nt' and host not in targets:
            missing.append(host)
        checks.append(('Rust 目标', not missing,
                       ', '.join(sorted(targets)) if not missing else '缺少 ' + ', '.join(missing), True))
    qemu = _qemu_path()
    checks.append(('QEMU', qemu is not None, qemu or '安装 qemu-system-x86_64', False))
    ovmf = _ovmf_paths()
    checks.append(('OVMF 固件', ovmf is not None, str(ovmf[0]) if ovmf else '安装 ovmf 包', False))
    efi = ROOT / 'build/esp/EFI/BOOT/BOOTX64.EFI'
    checks.append(('构建产物', efi.exists(),
                   'build/esp' if efi.exists() else '运行 fox build', False))
    keys = ROOT / '.keys/development.seed'
    checks.append(('签名密钥', keys.exists(),
                   '.keys' if keys.exists() else '首次构建自动生成', False))

    failures = 0
    for label, passed, detail, required in checks:
        suffix = '' if required else '（可选）'
        if passed:
            ui.ok(label + '：' + str(detail))
        elif required:
            failures += 1
            ui.err(label + '：' + str(detail))
        else:
            ui.warn(label + suffix + '：' + str(detail))
    if failures:
        ui.err('%d 项必需组件缺失，参考 fox setup' % failures)
    else:
        ui.ok('环境满足构建要求')
    return 1 if failures else 0


# --------------------------------------------------------------------------- 构建


def cmd_build(args, extra):
    if not _require_toolchain():
        return 1
    command = _script('build.py')
    if args.trust_policy:
        policy = Path(args.trust_policy)
        if not policy.exists():
            ui.err('信任策略不存在：' + str(policy))
            return 2
        command += ['--trust-policy', str(policy)]
    return proc.run(_passthrough(command, extra), cwd=ROOT)


def cmd_image(args, extra):
    if not args.no_build:
        if not _require_toolchain():
            return 1
        code = proc.run(_script('build.py'), cwd=ROOT)
        if code:
            return code
    out = Path(args.out)
    return proc.run([*_script('package/mkimage.py'), '--source', 'build/esp', '--out', str(out)],
                    cwd=ROOT)


def cmd_run(args, extra):
    if not _require_build():
        return 1
    command = [PY, str(QEMU_DIR / 'qemu_test.py'), '--interactive']
    if args.persist:
        command.append('--persistent')
    if args.iommu:
        command.append('--iommu')
    return proc.run(_passthrough(command, extra), cwd=ROOT)


def cmd_test(args, extra):
    if not (args.list or args.aggregate_only) and not _require_toolchain():
        return 1
    command = _script('test.py')
    for flag, enabled in (('--host-only', args.host_only), ('--skip-build', args.skip_build),
                          ('--deterministic', args.deterministic),
                          ('--aggregate-only', args.aggregate_only), ('--list', args.list)):
        if enabled:
            command.append(flag)
    for group in args.group or []:
        command += ['--group', group]
    for name in args.only or []:
        command += ['--only', name]
    return proc.run(_passthrough(command, extra), cwd=ROOT)


def _scenarios():
    return sorted(path.name[len('qemu_'):-len('_test.py')] for path in QEMU_DIR.glob('qemu_*_test.py')
                  if path.name != 'qemu_test.py')


def cmd_qemu(args, extra):
    if not args.scenario or args.scenario == 'list':
        ui.header('QEMU 场景')
        for name in _scenarios():
            print('  ' + name.replace('_', '-'))
        ui.info('用法：fox qemu <场景>，例如 fox qemu trust')
        return 0
    scenario = args.scenario.replace('-', '_')
    if scenario == 'base':
        script = QEMU_DIR / 'qemu_test.py'
    else:
        script = QEMU_DIR / ('qemu_' + scenario + '_test.py')
    if not script.exists():
        ui.err('未知场景：' + args.scenario + '；用 fox qemu list 查看全部')
        return 2
    if not _require_build():
        return 1
    return proc.run(_passthrough([PY, str(script)], extra), cwd=ROOT)


def cmd_limits(args, extra):
    if not _require_toolchain():
        return 1
    if not args.host_only and not _require_build():
        return 1
    command = _script('limits.py')
    if args.host_only:
        command.append('--host-only')
    return proc.run(_passthrough(command, extra), cwd=ROOT)


def cmd_footprint(args, extra):
    if not _require_toolchain() or not _require_build():
        return 1
    current = ROOT / 'build' / 'footprint.json'
    code = proc.run([*_script('limits.py'), '--footprint-only', '--json', str(current)], cwd=ROOT)
    if code:
        return code
    return proc.run([*_script('limits_compare.py'), '--current', str(current), '--footprint-only'],
                    cwd=ROOT)


# --------------------------------------------------------------------------- 质量


def cmd_docs(args, extra):
    if not _require_toolchain():
        return 1
    if args.write:
        code = proc.run([*_script('docs_facts.py'), '--write'], cwd=ROOT)
        if code:
            return code
        return proc.run([*_script('failure_semantics.py'), '--write'], cwd=ROOT)
    return proc.run([*_script('doc_lint.py'), '--check-generated'], cwd=ROOT)


def cmd_lint(args, extra):
    gates = args.gate or ['failure', 'flake', 'docs']
    if 'docs' in gates and not _require_toolchain():
        return 1
    mapping = {
        'failure': [*_script('failure_semantics.py'), '--check'],
        'flake': [*_script('flake.py'), '--check'],
        'docs': [*_script('doc_lint.py'), '--check-generated'],
    }
    for gate in gates:
        ui.step('门禁：' + gate)
        code = proc.run(mapping[gate], cwd=ROOT)
        if code:
            return code
    ui.ok('全部门禁通过')
    return 0


def cmd_abi(args, extra):
    return proc.run(_passthrough([*_script('abi.py'), args.action], extra), cwd=ROOT)


def cmd_package(args, extra):
    sfpack = _script('package/sfpack.py')
    if args.action == 'inspect':
        command = [*sfpack, 'inspect', args.target]
        if args.trust_policy:
            command += ['--trust-policy', args.trust_policy]
        if args.public_key:
            command += ['--public-key', args.public_key]
    elif args.action == 'trust':
        command = [*sfpack, 'trust', '--policy', args.policy or 'build/trust-policy.json']
    elif args.action == 'validate':
        command = [*sfpack, 'validate-manifest', args.target, '--kind', args.kind]
    else:
        command = [*sfpack, 'manifest-schema']
    return proc.run(_passthrough(command, extra), cwd=ROOT)


# --------------------------------------------------------------------------- 生成


def cmd_new(args, extra):
    if not getattr(args, 'kind', None) or not getattr(args, 'name', None):
        ui.err('用法：fox new app <名称> 或 fox new module <名称>')
        return 2
    caps = None
    if args.caps is not None:
        caps = [item.strip() for item in args.caps.split(',') if item.strip()]
    try:
        created = scaffold.create(args.kind, args.name, ROOT, package_id=args.id, caps=caps,
                                  memory=args.memory, category=getattr(args, 'category', 'service'),
                                  force=args.force, dry_run=args.dry_run)
    except (ValueError, FileExistsError) as exc:
        ui.err(str(exc))
        return 2
    ui.header('生成 ' + args.kind + '：' + args.name)
    for path in created:
        try:
            label = path.relative_to(ROOT).as_posix()
        except ValueError:
            label = str(path)
        print(('  [dry] ' if args.dry_run else '  + ') + label)
    if not args.dry_run:
        ui.info('下一步：fox build，然后 fox run')
        ui.info('包清单 ' + scaffold.SPEC_NAME + ' 会被 tools/build.py 自动发现')
    return 0


# --------------------------------------------------------------------------- 运维


def cmd_release(args, extra):
    return proc.run(_passthrough(_script('package_release.py'), extra), cwd=ROOT)


def cmd_dist(args, extra):
    if not _require_toolchain():
        return 1
    code = proc.run(_script('test.py'), cwd=ROOT)
    if code:
        return code
    return proc.run(_script('package_release.py'), cwd=ROOT)


def cmd_clean(args, extra):
    targets = []
    if args.all or not (args.cache or args.tools):
        targets.append(ROOT / 'build')
    if args.all or args.cache:
        targets.append(ROOT / '.cache')
        targets += sorted(ROOT.rglob('__pycache__'))
    if args.all or args.tools:
        targets.append(ROOT / '.tools')
    for path in targets:
        shutil.rmtree(path, ignore_errors=True)
        ui.detail('已删除 ' + str(path))
    ui.ok('清理完成（' + ', '.join(str(path.relative_to(ROOT)) for path in targets) + '）')
    return 0


def cmd_usb(args, extra):
    command = [*_script('dev/usb_boot.py'), args.action]
    if args.action != 'status':
        if args.build:
            command.append('--build')
        if args.device:
            command += ['--device', args.device]
    return proc.run(_passthrough(command, extra), cwd=ROOT)


def cmd_doom(args, extra):
    if args.action == 'fetch':
        return proc.run([*_script('doom_asset.py'), '--fetch'], cwd=ROOT)
    command = [PY, str(QEMU_DIR / 'qemu_doom_test.py')]
    if args.benchmark:
        command.append('--benchmark')
    return proc.run(_passthrough(command, extra), cwd=ROOT)


def cmd_gui(args, extra):
    return proc.run(_passthrough([*_script('gui_run.py')], extra), cwd=ROOT)


def cmd_completion(args, extra):
    words = ' '.join(COMMANDS)
    if args.shell == 'bash':
        print('# 由 fox completion bash 生成\n'
              '_fox() {\n'
              '    local cur=${COMP_WORDS[COMP_CWORD]}\n'
              '    local commands="%s"\n'
              '    if [ $COMP_CWORD -eq 1 ]; then\n'
              '        COMPREPLY=( $(compgen -W "$commands" -- "$cur") )\n'
              '    elif [ "${COMP_WORDS[1]}" = qemu ]; then\n'
              '        COMPREPLY=( $(compgen -W "$(fox qemu list | awk \'{print $1}\')" -- "$cur") )\n'
              '    fi\n'
              '}\n'
              'complete -F _fox fox' % words)
    elif args.shell == 'zsh':
        print('# 由 fox completion zsh 生成\n'
              '#compdef fox\n'
              '_fox() {\n'
              '    local -a commands\n'
              '    commands=(%s)\n'
              '    _arguments "1:命令:(${commands[*]})"\n'
              '}\n'
              '_fox "$@"' % words)
    elif args.shell == 'fish':
        print('# 由 fox completion fish 生成')
        for name in COMMANDS:
            print('complete -c fox -f -n "__fish_use_subcommand" -a %s' % name)
    else:
        print('# 由 fox completion powershell 生成')
        print("Register-ArgumentCompleter -Native -CommandName fox -ScriptBlock {")
        print("    param($wordToComplete, $commandAst, $cursorPosition)")
        print("    '%s'.Split(' ') | Where-Object { $_ -like \"$wordToComplete*\" } | "
              "ForEach-Object { [System.Management.Automation.CompletionResult]::new($_, $_, 'ParameterValue', $_) }"
              % words)
        print('}')
    return 0


# --------------------------------------------------------------------------- 解析器


def _add_clean_flags(parser):
    parser.add_argument('--cache', action='store_true', help='同时删除 .cache 与 __pycache__')
    parser.add_argument('--tools', action='store_true', help='同时删除 .tools（下次 setup 重新下载）')
    parser.add_argument('--all', action='store_true', help='删除 build、.cache 与 .tools')


def build_parser():
    parser = argparse.ArgumentParser(
        prog='fox', description='SpiritFoxOS 统一开发脚手架',
        epilog=EXAMPLES, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('-v', '--verbose', action='store_true', help='回显执行的命令')
    parser.add_argument('-q', '--quiet', action='store_true', help='只输出错误')
    parser.add_argument('--no-color', action='store_true', help='关闭颜色')
    sub = parser.add_subparsers(dest='command', metavar='<命令>')

    p = sub.add_parser('setup', help='准备工作区：Zig、Monocypher、QEMU/OVMF')
    p.add_argument('--rust', action='store_true', help='同时安装所需 Rust 目标')
    p.set_defaults(handler=cmd_setup)

    p = sub.add_parser('doctor', help='检查工具链与工作区状态')
    p.set_defaults(handler=cmd_doctor)

    p = sub.add_parser('build', help='构建内核、UEFI、模块、应用与测试盘')
    p.add_argument('--trust-policy', metavar='PATH', help='使用显式信任策略')
    p.set_defaults(handler=cmd_build)

    p = sub.add_parser('image', help='构建并生成可启动镜像')
    p.add_argument('-o', '--out', default='build/spiritfoxos.img', help='输出镜像路径')
    p.add_argument('--no-build', action='store_true', help='复用已有 build/esp')
    p.set_defaults(handler=cmd_image)

    p = sub.add_parser('run', help='交互启动 QEMU')
    p.add_argument('--persist', action='store_true', help='使用可写持久盘')
    p.add_argument('--iommu', action='store_true', help='启用 Intel VT-d')
    p.set_defaults(handler=cmd_run)

    p = sub.add_parser('test', help='构建并运行测试套件')
    p.add_argument('--host-only', action='store_true', help='只跑宿主与集成测试')
    p.add_argument('--skip-build', action='store_true', help='复用已有构建产物')
    p.add_argument('--deterministic', action='store_true', help='QEMU 确定性模式')
    p.add_argument('--aggregate-only', action='store_true', help='只聚合已有结果')
    p.add_argument('--list', action='store_true', help='列出用例后退出')
    p.add_argument('--group', action='append', metavar='GROUP', help='只跑指定分组，可重复')
    p.add_argument('--only', action='append', metavar='CASE', help='只跑指定用例，可重复')
    p.set_defaults(handler=cmd_test)

    p = sub.add_parser('qemu', help='运行单个 QEMU 场景或列出场景')
    p.add_argument('scenario', nargs='?', help='场景名（连字符可），list 或省略表示列出')
    p.set_defaults(handler=cmd_qemu)

    p = sub.add_parser('limits', help='测量系统上限基线')
    p.add_argument('--host-only', action='store_true', help='只跑宿主基准')
    p.set_defaults(handler=cmd_limits)

    p = sub.add_parser('footprint', help='足迹门：测量并与入库基线比较')
    p.set_defaults(handler=cmd_footprint)

    p = sub.add_parser('docs', help='刷新或检查文档事实块')
    p.add_argument('--write', action='store_true', help='生成事实块而不是检查')
    p.set_defaults(handler=cmd_docs)

    p = sub.add_parser('lint', help='运行失败语义、flake 与文档门禁')
    p.add_argument('gate', nargs='*', choices=['failure', 'flake', 'docs'],
                   help='只跑指定门禁，省略表示全部')
    p.set_defaults(handler=cmd_lint)

    p = sub.add_parser('abi', help='ABI 快照采集、检查与离线比较')
    p.add_argument('action', choices=['capture', 'check', 'diff', 'check-additions'])
    p.set_defaults(handler=cmd_abi)

    p = sub.add_parser('package', help='包检查、信任策略与清单校验')
    pack_sub = p.add_subparsers(dest='action', metavar='<动作>')
    q = pack_sub.add_parser('inspect', help='用信任策略检查已签名包')
    q.add_argument('target')
    q.add_argument('--trust-policy')
    q.add_argument('--public-key')
    q = pack_sub.add_parser('trust', help='打印信任策略摘要')
    q.add_argument('--policy')
    q = pack_sub.add_parser('validate', help='离线校验清单源')
    q.add_argument('target')
    q.add_argument('--kind', choices=['app', 'module'], default='app')
    pack_sub.add_parser('schema', help='输出清单 schema')
    p.set_defaults(handler=cmd_package, action='schema')

    p = sub.add_parser('new', help='生成应用或模块骨架')
    new_sub = p.add_subparsers(dest='kind', metavar='<类型>')
    q = new_sub.add_parser('app', help='native 应用（.sfk）')
    q.add_argument('name')
    q.add_argument('--id', help='包标识，默认 org.spiritfox.<name>')
    q.add_argument('--caps', help='逗号分隔的能力列表，默认 stdio')
    q.add_argument('--memory', type=int, default=131072, help='内存预算字节数')
    q.add_argument('--force', action='store_true', help='覆盖已存在的生成文件')
    q.add_argument('--dry-run', action='store_true', help='只打印将创建的文件')
    q = new_sub.add_parser('module', help='ring-3 模块（.sfmod）')
    q.add_argument('name')
    q.add_argument('--id', help='包标识，默认 org.spiritfox.<name>')
    q.add_argument('--category', choices=['service', 'driver', 'runtime'], default='service')
    q.add_argument('--caps', help='逗号分隔的能力列表，默认空')
    q.add_argument('--memory', type=int, default=131072, help='内存预算字节数')
    q.add_argument('--force', action='store_true', help='覆盖已存在的生成文件')
    q.add_argument('--dry-run', action='store_true', help='只打印将创建的文件')
    p.set_defaults(handler=cmd_new)

    p = sub.add_parser('release', help='依据已通过的测试结果生成发布 ZIP')
    p.set_defaults(handler=cmd_release)

    p = sub.add_parser('dist', help='先跑完整测试，再生成发布 ZIP')
    p.set_defaults(handler=cmd_dist)

    p = sub.add_parser('clean', help='清理构建产物')
    _add_clean_flags(p)
    p.set_defaults(handler=cmd_clean)

    p = sub.add_parser('completion', help='输出 shell 补全脚本')
    p.add_argument('shell', choices=['bash', 'zsh', 'fish', 'powershell'])
    p.set_defaults(handler=cmd_completion)

    p = sub.add_parser('usb', help='U 盘真机部署与信息回收')
    p.add_argument('action', choices=['status', 'deploy', 'collect'])
    p.add_argument('--device')
    p.add_argument('--build', action='store_true', help='deploy 前先构建')
    p.set_defaults(handler=cmd_usb)

    p = sub.add_parser('doom', help='DOOM 资产获取与验收测试')
    p.add_argument('action', choices=['fetch', 'test'])
    p.add_argument('--benchmark', action='store_true', help='单次运行并输出指标')
    p.set_defaults(handler=cmd_doom)

    p = sub.add_parser('gui', help='自动启动 QEMU 并进入图形会话')
    p.set_defaults(handler=cmd_gui)

    return parser


def split_globals(argv):
    """允许 -v/-q/--no-color 出现在任意位置。"""
    flags = {'verbose': False, 'quiet': False, 'color': None}
    rest = []
    for item in argv:
        if item in ('-v', '--verbose'):
            flags['verbose'] = True
        elif item in ('-q', '--quiet'):
            flags['quiet'] = True
        elif item == '--no-color':
            flags['color'] = False
        else:
            rest.append(item)
    return flags, rest


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    flags, argv = split_globals(argv)
    ui.configure(**flags)
    parser = build_parser()
    args, extra = parser.parse_known_args(argv)
    handler = getattr(args, 'handler', None)
    if handler is None:
        parser.print_help()
        return 0
    try:
        return handler(args, extra) or 0
    except KeyboardInterrupt:
        ui.warn('已中断')
        return 130
