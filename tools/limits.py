"""系统上限基线：把“提高系统上限”的起点变成可重复测量的数字。

三类测量：
1. 声明上限：从源码常量生成（tests/host/limits_probe.c），避免文档漂移。
2. 宿主实测（E1）：内核 IPC 往返延迟、SFRWFS1 顺序写/读与元数据吞吐、
   网络帧构造/解析吞吐。
3. QEMU 实测（E2）：默认 256 MiB / q35 / 2 核 TCG 下，从 QEMU 启动到
   BOOT TESTS PASSED、DEPENDENCY GENERATION TESTS PASSED、SELFTEST OK 与
   shell 提示符的墙钟时间；随后在 shell 执行 `bench` 记录 guest 内 IPC 往返，
   并执行 `capacity` 抓取启动期页框池/进程预算快照。
   另起两次启动分别测量 virtio-net UDP 发送吞吐与 sf-wm 软件合成帧率。
4. 足迹（E1，路线图 R3）：直接解析 build/kernel.elf 与 build/sf-*.sfmod，
   记录内核 text/rodata/data/BSS、模块代码段与常驻页；`--footprint-only`
   只做这一项，供 `tools/limits_compare.py` 执行 5% 增长门。

结果写入 build/limits-baseline.json；用 --host-only 跳过 QEMU。
--network 增测 UDP 回显，--graphics 增测工作区重绘。
"""
import argparse
import json
import math
import os
import platform
import queue
import re
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import build
import footprint as footprint_mod

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--host-only', action='store_true', help='只跑宿主基准，不启动 QEMU')
parser.add_argument('--footprint-only', action='store_true',
                    help='只测量内核与模块足迹，不跑性能基准')
parser.add_argument('--network', action='store_true', help='另外跑 QEMU UDP 回显基准')
parser.add_argument('--graphics', action='store_true', help='另外跑 QEMU 工作区重绘基准')
parser.add_argument('--memory', type=int, default=256, help='QEMU 内存 MiB（默认 256）')
parser.add_argument('--iterations', type=int, default=200000, help='IPC 往返次数（默认 200000）')
parser.add_argument('--json', default='build/limits-baseline.json', help='结果 JSON 路径')
args = parser.parse_args()
if args.host_only and (args.network or args.graphics):
    parser.error('--network and --graphics need QEMU and cannot be used with --host-only')
if args.footprint_only and (args.host_only or args.network or args.graphics):
    parser.error('--footprint-only cannot be combined with bench options')


def measured(name, sources, link=(), run_args=()):
    """编译并运行一个基准；收集 RESULT/LIMIT key=value 行。"""
    exe = ROOT / 'build' / (name + build.EXE)
    flags = ['-target', build.HOST, '-g0', '-O2', '-Wall', '-Wextra', '-Werror',
             '-DSF_HOST_TEST', '-Wno-unused-parameter', '-Iinclude', '-Ibuild',
             '-Ivendor/monocypher']
    build.run([*flags, *sources, *link, '-o', str(exe)])
    proc = subprocess.run([str(exe), *run_args], cwd=ROOT, capture_output=True, text=True)
    if proc.stdout:
        print(proc.stdout, end='')
    if proc.returncode:
        sys.stderr.write(proc.stderr)
        raise SystemExit('bench ' + name + ' failed with ' + str(proc.returncode))
    values = {}
    for line in proc.stdout.splitlines():
        for prefix in ('RESULT ', 'LIMIT '):
            if line.startswith(prefix):
                key, _, raw = line[len(prefix):].partition('=')
                try:
                    value = int(raw)
                except ValueError:
                    value = float(raw)
                if isinstance(value, float) and not math.isfinite(value):
                    raise SystemExit(f'bench {name} reported nonfinite {key}: {raw}')
                values[key] = value
    return values


def measure_qemu(memory, *, boot_timeout=240, ipc_timeout=60):
    """测量 QEMU 启动到关键标记的墙钟时间；不可用或镜像缺失时返回空。"""
    sys.path.insert(0, str(ROOT / 'tests' / 'qemu'))
    import qemu_test as qemu
    if not qemu.QEMU or not qemu.FIRMWARE:
        print('limits: QEMU/OVMF 不可用，跳过启动测量')
        return {}
    if not (ROOT / 'build' / 'esp').exists():
        print('limits: build/esp 不存在，跳过后启动测量（先运行 tools/build.py）')
        return {}
    disk = ROOT / 'build' / 'storage.img'
    os.chdir(ROOT)
    os.environ['TMPDIR'] = os.environ['TEMP'] = os.environ['TMP'] = str(ROOT / '.cache')
    shutil.copyfile(qemu.VARS_SRC, ROOT / 'build/OVMF_VARS.fd')
    command = qemu.command(memory, disk if disk.exists() else None, writable=False)
    markers = [
        ('qemu_boot_ms_boot_tests', b'BOOT TESTS PASSED'),
        ('qemu_boot_ms_dependency_tests', b'DEPENDENCY GENERATION TESTS PASSED'),
        ('qemu_boot_ms_selftest', b'SELFTEST OK'),
        ('qemu_boot_ms_shell_prompt', b'fox> '),
    ]
    results, seen = {}, set()
    process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, bufsize=0)
    start = time.monotonic()
    chunks = queue.Queue()

    def read_serial():
        try:
            while data := process.stdout.read(4096):
                chunks.put((time.monotonic(), data))
        finally:
            chunks.put((time.monotonic(), b''))

    reader = threading.Thread(target=read_serial, daemon=True)
    reader.start()
    output = bytearray()
    requested_selftest = False
    requested_bench = False
    requested_capacity = False
    deadline = start + boot_timeout
    timeout_message = 'limits: QEMU 启动测量超时'
    ipc_line = re.compile(rb'IPC ROUNDTRIP (?:ns_per_round=\d+ iterations=\d+ ticks=\d+|unavailable|failed)\r?\n')
    capacity_line = re.compile(rb'capacity: tasks=(\d+)/(\d+) threads=(\d+) endpoints=(\d+) caps=(\d+) '
                               rb'pages=(\d+)/(\d+) free=(\d+) usable=(\d+)MiB\r?\n')
    try:
        while True:
            try:
                received, data = chunks.get(timeout=max(0, deadline - time.monotonic()))
            except queue.Empty:
                raise SystemExit(timeout_message) from None
            if not data:
                raise SystemExit('limits: QEMU 在完成测量前退出')
            output.extend(data)
            if received > deadline:
                raise SystemExit(timeout_message)
            elapsed = (received - start) * 1000.0
            for key, marker in markers:
                if key not in seen and marker in output:
                    seen.add(key)
                    results[key] = round(elapsed, 1)
            if b'[FAIL]' in output or b'[PANIC]' in output:
                raise SystemExit('limits: QEMU 启动出现失败标记')
            if 'qemu_boot_ms_shell_prompt' in seen and not requested_selftest:
                requested_selftest = True
                process.stdin.write(b'selftest\n')
                process.stdin.flush()
            if 'qemu_boot_ms_selftest' in seen and not requested_bench:
                requested_bench = True
                deadline = time.monotonic() + ipc_timeout
                timeout_message = 'limits: QEMU IPC 或容量测量超时'
                process.stdin.write(b'bench\n')
                process.stdin.flush()
            if requested_bench and not requested_capacity:
                ipc_result = ipc_line.search(output)
                if ipc_result and b'fox> ' in output[ipc_result.end():]:
                    # While bench is running the guest may drop buffered serial
                    # input. Wait for the next prompt before sending capacity.
                    requested_capacity = True
                    process.stdin.write(b'capacity\n')
                    process.stdin.flush()
            if requested_capacity and capacity_line.search(output):
                break
    finally:
        try:
            if process.poll() is None:
                process.kill()
            process.wait(timeout=5)
            reader.join(timeout=1)
            while not chunks.empty():
                _, data = chunks.get_nowait()
                output.extend(data)
        finally:
            (ROOT / 'build' / 'qemu-baseline.log').write_bytes(bytes(output))
    results['qemu_memory_mib'] = memory
    bench = re.search(rb'IPC ROUNDTRIP ns_per_round=(\d+) iterations=(\d+) ticks=(\d+)', bytes(output))
    if bench:
        results['qemu_ipc_roundtrip_ns'] = int(bench.group(1))
        results['qemu_ipc_iterations'] = int(bench.group(2))
    # 启动期页框池发现（`[CAP]` 为十六进制）与 shell `capacity` 快照（十进制）。
    boot_cap = re.search(rb'\[CAP\] page_frames=(?:0x)?([0-9a-f]+) free=(?:0x)?([0-9a-f]+) '
                         rb'tasks=(?:0x)?([0-9a-f]+) threads=(?:0x)?([0-9a-f]+) endpoints=(?:0x)?([0-9a-f]+)',
                         bytes(output))
    if boot_cap:
        results['qemu_page_frames_total'] = int(boot_cap.group(1), 16)
        results['qemu_page_frames_free'] = int(boot_cap.group(2), 16)
        results['qemu_task_budget'] = int(boot_cap.group(3), 16)
        results['qemu_thread_slots'] = int(boot_cap.group(4), 16)
        results['qemu_endpoint_slots'] = int(boot_cap.group(5), 16)
    cap = capacity_line.search(output)
    if cap:
        results['qemu_capacity_task_budget'] = int(cap.group(1))
        results['qemu_capacity_task_slots'] = int(cap.group(2))
        results['qemu_capacity_pages_used'] = int(cap.group(6))
        results['qemu_capacity_pages_total'] = int(cap.group(7))
        results['qemu_capacity_pages_free'] = int(cap.group(8))
        results['qemu_capacity_usable_mib'] = int(cap.group(9))
    return results


def measure_qemu_devices():
    """网络吞吐与图形帧率各自需要专用设备配置，独立启动、独立计时。"""
    sys.path.insert(0, str(ROOT / 'tests' / 'qemu'))
    import qemu_gfx_bench
    import qemu_net_bench
    if not qemu_net_bench.qemu_test.QEMU or not qemu_net_bench.qemu_test.FIRMWARE:
        print('limits: QEMU/OVMF 不可用，跳过网络与图形基准')
        return {}
    if not (ROOT / 'build' / 'esp').exists():
        print('limits: build/esp 不存在，跳过网络与图形基准（先运行 tools/build.py）')
        return {}
    metrics = {}
    try:
        metrics.update(qemu_net_bench.run())
    except Exception as exc:
        raise SystemExit('limits: 网络吞吐基准失败: ' + str(exc))
    try:
        metrics.update(qemu_gfx_bench.run())
    except Exception as exc:
        raise SystemExit('limits: 图形帧率基准失败: ' + str(exc))
    return metrics


metrics = {}
if args.footprint_only:
    footprint = footprint_mod.measure()
    if footprint is None:
        raise SystemExit('limits: 缺少 build/kernel.elf 或 build/sf-*.sfmod，先运行 tools/build.py')
else:
    metrics.update(measured('limits_probe', ['tests/host/limits_probe.c']))
    metrics.update(measured('bench_ipc', ['tests/host/bench_ipc.c'], run_args=[str(args.iterations)]))
    metrics.update(measured('bench_sfrw', ['tests/host/bench_sfrw.c', 'services/sfrw.c'],
                            link=[str(build.rust_lib('host'))]))
    metrics.update(measured('bench_net', ['tests/host/bench_net.c'],
                            link=[str(build.rust_lib('host'))]))
    if not args.host_only:
        metrics.update(measure_qemu(args.memory))
        metrics.update(measure_qemu_devices())
    footprint = footprint_mod.measure()
if args.network:
    import qemu_net_test
    metrics.update(qemu_net_test.main(benchmark=True))
if args.graphics:
    sys.path.insert(0, str(ROOT / 'tests' / 'qemu'))
    import qemu_gui_test
    metrics.update(qemu_gui_test.main(benchmark=True))
    if (ROOT / 'build' / 'doom.img').exists():
        import qemu_doom_test
        metrics.update(qemu_doom_test.main(benchmark=True))
    else:
        print('limits: build/doom.img 不存在，跳过 DOOM 指标')

report = {
    'generated': time.strftime('%Y-%m-%dT%H:%M:%S%z'),
    'host': {
        'platform': platform.platform(),
        'machine': platform.machine(),
        'cpu_count': os.cpu_count(),
    },
    'metrics': metrics,
}
if footprint is not None:
    report['footprint'] = footprint
path = ROOT / args.json
path.write_text(json.dumps(report, indent=1, sort_keys=True, allow_nan=False) + '\n')

rows = [
    ('任务槽', metrics.get('sf_max_tasks'), '个'),
    ('线程槽', metrics.get('sf_max_threads'), '个'),
    ('CPU 核上限', metrics.get('sf_max_cpus'), '个'),
    ('每任务能力句柄', metrics.get('sf_cap_limit_max'), '个'),
    ('低位身份映射窗口', metrics.get('sf_kernel_pool_bytes', 0) // (1024 * 1024), 'MiB'),
    ('物理 RAM 映射上界', metrics.get('sf_ram_map_limit_bytes', 0) // (1024 * 1024), 'MiB'),
    ('启动页框总数', metrics.get('qemu_page_frames_total'), '帧'),
    ('启动页框可用', metrics.get('qemu_page_frames_free'), '帧'),
    ('进程预算(实测)', metrics.get('qemu_capacity_task_budget'), '个'),
    ('线程槽(实测)', metrics.get('qemu_thread_slots'), '个'),
    ('端点槽(实测)', metrics.get('qemu_endpoint_slots'), '个'),
    ('可用内存(实测)', metrics.get('qemu_capacity_usable_mib'), 'MiB'),
    ('IPC 正文', metrics.get('sf_msg_bytes'), 'B'),
    ('命名空间节点', metrics.get('sf_ns_node_max'), '个'),
    ('SFRWFS1 卷容量', metrics.get('sf_rw_max_volume_bytes', 0) // (1024 * 1024), 'MiB'),
    ('SFRWFS1 inode', metrics.get('sf_rw_max_inodes'), '个'),
    ('网络连接', metrics.get('sf_net_conn_max'), '个'),
    ('IPC 往返延迟', metrics.get('ipc_roundtrip_ns'), 'ns'),
    ('guest 内 IPC 往返', metrics.get('qemu_ipc_roundtrip_ns'), 'ns'),
    ('guest UDP 回显有效载荷', metrics.get('qemu_udp_echo_rx_kbps'), 'kbit/s'),
    ('guest UDP 回显往返', metrics.get('qemu_udp_echo_mean_us'), 'us'),
    ('工作区切换重绘', metrics.get('qemu_wm_switches_per_s'), '次/s'),
    ('点击至重绘 p50', metrics.get('qemu_wm_click_to_redraw_p50_ms'), 'ms'),
    ('点击至重绘 p95', metrics.get('qemu_wm_click_to_redraw_p95_ms'), 'ms'),
    ('SFRWFS1 顺序写', metrics.get('sfrw_write_mib_per_s'), 'MiB/s'),
    ('SFRWFS1 顺序读', metrics.get('sfrw_read_mib_per_s'), 'MiB/s'),
    ('SFRWFS1 每块写入', metrics.get('sfrw_write_us_per_block'), 'us'),
    ('SFRWFS1 写后 fsync', metrics.get('sfrw_write_fsync_ms'), 'ms'),
    ('SFRWFS1 create', metrics.get('sfrw_create_per_s'), 'ops/s'),
    ('SFRWFS1 rename', metrics.get('sfrw_rename_per_s'), 'ops/s'),
    ('SFRWFS1 mkdir', metrics.get('sfrw_mkdir_per_s'), 'ops/s'),
    ('SFRWFS1 readdir', metrics.get('sfrw_readdir_entries_per_s'), 'entry/s'),
    ('SFRWFS1 目录改名', metrics.get('sfrw_dir_rename_per_s'), 'ops/s'),
    ('SFRWFS1 rmdir', metrics.get('sfrw_rmdir_per_s'), 'ops/s'),
    ('SFRWFS1 fsck', metrics.get('sfrw_fsck_ms'), 'ms'),
    ('宿主 UDP 构造', metrics.get('net_udp_build_frames_per_s'), 'frames/s'),
    ('宿主 UDP 解析', metrics.get('net_udp_parse_frames_per_s'), 'frames/s'),
    ('宿主 UDP 校验和', metrics.get('net_checksum_mib_per_s'), 'MiB/s'),
    ('宿主 TCP 构造/解析', metrics.get('net_tcp_build_frames_per_s'), 'frames/s'),
    ('宿主 ICMP 构造/解析', metrics.get('net_icmp_build_frames_per_s'), 'frames/s'),
    ('宿主 TCP 校验和', metrics.get('net_tcp_checksum_mib_per_s'), 'MiB/s'),
    ('宿主 ARP 构造/解析', metrics.get('net_arp_build_frames_per_s'), 'frames/s'),
    ('宿主 DHCP 构造', metrics.get('net_dhcp_build_frames_per_s'), 'frames/s'),
    ('宿主 IPv4 解析', metrics.get('net_ipv4_ops_per_s'), 'ops/s'),
    ('虚拟机 UDP 到达', metrics.get('qemu_net_udp_datagrams_per_s'), 'datagram/s'),
    ('虚拟机 UDP 吞吐', metrics.get('qemu_net_udp_payload_mib_per_s'), 'MiB/s'),
    ('虚拟机 UDP 丢失', metrics.get('qemu_net_bench_loss'), '个'),
    ('虚拟机 UDP 接收', metrics.get('qemu_net_rx_datagrams'), 'datagram'),
    ('虚拟机 UDP 接收吞吐', metrics.get('qemu_net_rx_kib_per_s'), 'KiB/s'),
    ('虚拟机 UDP 接收丢失', metrics.get('qemu_net_rx_loss'), '个'),
    ('虚拟机图形帧率', metrics.get('qemu_gfx_fps'), 'fps'),
    ('DOOM 首帧耗时', metrics.get('doom_first_frame_ms'), 'ms'),
    ('DOOM 呈现帧率', metrics.get('doom_present_fps'), 'fps'),
    ('DOOM 呈现帧数', metrics.get('doom_present_count'), '帧'),
    ('DOOM 页泄漏', metrics.get('doom_page_leak'), '页'),
    ('DOOM 首次预热页', metrics.get('doom_warmup_pages'), '页'),
    ('DOOM 峰值内存', metrics.get('doom_peak_mib'), 'MiB'),
    ('DOOM WAD 吞吐', metrics.get('doom_lump_mib_s'), 'MiB/s'),
    ('DOOM 输入 p95', metrics.get('doom_input_p95_ms'), 'ms'),
    ('启动到依赖生成完成', metrics.get('qemu_boot_ms_dependency_tests'), 'ms'),
    ('启动到 BOOT TESTS', metrics.get('qemu_boot_ms_boot_tests'), 'ms'),
    ('启动到 shell 提示符', metrics.get('qemu_boot_ms_shell_prompt'), 'ms'),
    ('启动到 SELFTEST OK', metrics.get('qemu_boot_ms_selftest'), 'ms'),
]
if metrics:
    print('\n上限基线（' + report['generated'] + '）：')
    for label, value, unit in rows:
        if value is not None:
            print('  ' + label.ljust(20) + (('%.1f' % value) if isinstance(value, float) else str(value)).rjust(12) + ' ' + unit)
if footprint is not None:
    kernel = footprint['kernel']
    print('\n足迹（E1，来自构建产物）：')
    for label, key in [('内核 text', 'text_bytes'), ('内核 rodata', 'rodata_bytes'),
                       ('内核 data', 'data_bytes'), ('内核 BSS', 'bss_bytes'),
                       ('内核映射合计', 'mapped_bytes')]:
        print('  ' + label.ljust(20) + str(kernel[key]).rjust(12) + ' B')
    init = footprint.get('init')
    if init:
        print('  ' + 'sf-init 映像'.ljust(20) + str(init['image_bytes']).rjust(12) + ' B / 声明 '
              + str(init['declared_bytes']) + ' B')
    print('  ' + '模块'.ljust(20) + str(len(footprint['modules'])).rjust(12) + ' 个')
    for name, item in sorted(footprint['modules'].items()):
        print('    ' + name.ljust(24) + '代码段 ' + str(item['code_bytes']).rjust(9) + ' B  常驻 '
              + str(item['resident_pages']).rjust(4) + ' 页')
print('\n已写入 ' + str(path.relative_to(ROOT)))
