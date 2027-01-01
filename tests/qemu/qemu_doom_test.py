"""D0.6 DOOM 验收场景：guit 拉起 sf-doom，连续播放 DEMO1 并核对上限。

串口证据：
- `WM: surface attach` → 客户端 surface 建立与 wm 合成；
- `DOOM: timed <gametics> gametics in <realtics> realtics` → 演示完成；
- `WM: surface detach ... presents=` → wm 回收窗口与总呈现帧数；
- `GUIT: stopped` 与会话后的 `capacity`/`echo` → 进程、页池与 shell 均恢复。

页池在每次运行前后比较；泄漏超过 16 页即失败。帧率用演示自身的
gametics/realtics（35 Hz）计算，不受宿主墙钟调度影响。最后一次交互运行
通过 QMP 注入方向键并截屏，验证输入到呈现的 p95 与真实 DOOM 画面。
"""
import argparse
import os
import queue
import re
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tests/qemu'))
import qemu_test
from qmp import QmpListener

DETERMINISTIC = qemu_test.deterministic_mode()
RUN_TIMEOUT = float(os.environ.get('SF_DOOM_TIMEOUT', '2400' if DETERMINISTIC else '900'))
LEAK_PAGES = int(os.environ.get('SF_DOOM_LEAK_PAGES', '16'))
# 首次运行会把 WAD/文件服务的一次性缓存带入稳态；只要求有界，不要求回到
# 冷启动基线。后续每次运行必须回到上一次退出后的页数。
WARMUP_PAGES = 128
MIN_FPS = 5.0 if DETERMINISTIC else 20.0
MAX_INPUT_P95_US = 500000 if DETERMINISTIC else 100000
# The 200-row level-entry melt takes at most 43 presents (f_wipe.c).
# WM logs every painted present through 64. Use that fixed post-wipe gate.
LEVEL_READY_PRESENTS = 64


def _wait_interactive_frames(output, mark, pump_new, pump_count_new, process, chunks):
    """Report startup milestones while waiting for a painted post-wipe frame."""
    started = time.monotonic()
    seen = {}
    dots = dot_time = None
    size = 0
    last_byte = None

    def observe(data, now):
        nonlocal dots, dot_time, size, last_byte
        elapsed = now - started
        if len(data) != size:
            size, last_byte = len(data), elapsed
        for name, marker in (('attach', b'WM: surface attach w=320 h=200'),
                             ('R_Init', b'R_Init: Init DOOM refresh daemon - '),
                             ('P_Init', b'P_Init: Init Playloop state.'),
                             ('graphics', b'I_InitGraphics: framebuffer:')):
            if name not in seen and marker in data:
                seen[name] = elapsed
        match = re.search(rb'R_Init: Init DOOM refresh daemon - (\.*)', data)
        if match and len(match[1]) != dots:
            dots, dot_time = len(match[1]), elapsed
        n = data.count(b'WM: surface present')
        for needed in (1, 5, LEVEL_READY_PRESENTS):
            if n >= needed:
                seen.setdefault('present%d' % needed, elapsed)

    try:
        pump_new(b'WM: surface attach w=320 h=200', mark, timeout=60)
        observe(output[mark:], time.monotonic())
        pump_count_new(b'WM: surface present seq=', LEVEL_READY_PRESENTS, mark,
                       timeout=120, observe=observe)
    finally:
        now = time.monotonic()
        data = output[mark:]
        observe(data, now)
        args = process.args
        profile = ' '.join('%s=%s' % (f[1:], args[args.index(f) + 1] if f in args else 'default')
                           for f in ('-smp', '-accel', '-icount', '-rtc', '-seed'))
        milestones = ' '.join('%s=%.3fs' % item for item in seen.items()) or 'none'
        print('DOOM startup: %s | host_elapsed=%.3fs observed=[%s] R_dots=%s '
              'present_markers=%d serial_bytes=%d last_serial_seen=%s queue_approx=%d qemu_rc=%s'
              % (profile, now - started, milestones,
                 '%d@%.3fs' % (dots, dot_time) if dots is not None else 'unseen',
                 data.count(b'WM: surface present'), size,
                 '%.3fs' % last_byte if last_byte is not None else 'unseen',
                 chunks.qsize(), process.poll()), flush=True)


def main(runs=3, benchmark=False):
    if not qemu_test.QEMU or not qemu_test.FIRMWARE:
        raise RuntimeError('Linux needs qemu-system-x86_64 and OVMF (ovmf package) installed')
    root = Path(__file__).resolve().parents[2]
    os.chdir(root)
    disk = root / 'build' / 'doom.img'
    if not disk.exists():
        print('DOOM TEST SKIPPED: build/doom.img missing; run '
              'tools/doom_asset.py --fetch then tools/build.py', flush=True)
        return {'skipped': True}
    shutil.copyfile(qemu_test.VARS_SRC, root / 'build/OVMF_VARS.fd')
    qmp_listener = QmpListener()
    process = subprocess.Popen(qemu_test.command(vga='std', disk=disk,
                                                 qmp=qmp_listener.argument()),
                               stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, bufsize=0)
    chunks = queue.Queue()

    def reader():
        while True:
            data = process.stdout.read(1)
            if not data:
                break
            chunks.put(data)

    threading.Thread(target=reader, daemon=True).start()
    output = bytearray()
    log = root / 'build/qemu-doom.log'

    def pump_new(needle, mark, timeout=RUN_TIMEOUT):
        """等待 mark 之后新产生的输出中出现 needle（多次运行必须用新输出）。"""
        until = time.monotonic() + timeout
        while needle not in output[mark:]:
            if time.monotonic() > until:
                raise RuntimeError('Timed out waiting for %r\n%s' %
                                   (needle, output[max(mark, len(output) - 4000):].decode(errors='replace')))
            if process.poll() is not None and chunks.empty():
                raise RuntimeError('QEMU exited before %r' % (needle,))
            try:
                output.extend(chunks.get(timeout=.1))
            except queue.Empty:
                continue

    def pump(needle, timeout=RUN_TIMEOUT):
        pump_new(needle, 0, timeout)

    def send(text, pace=.02):
        for byte in text.encode():
            process.stdin.write(bytes([byte]))
            process.stdin.flush()
            time.sleep(pace)

    def pump_count_new(needle, count, mark, timeout=RUN_TIMEOUT, observe=None):
        until = time.monotonic() + timeout
        next_sample = 0.0
        while output[mark:].count(needle) < count:
            now = time.monotonic()
            if now > until:
                raise RuntimeError('Timed out waiting for %r x%d' % (needle, count))
            if observe is not None and (now >= next_sample or output.endswith((b'\n', needle))):
                observe(output[mark:], now)
                next_sample = now + 1.0
            if process.poll() is not None and chunks.empty():
                raise RuntimeError('QEMU exited before %r' % (needle,))
            try:
                output.extend(chunks.get(timeout=.1))
            except queue.Empty:
                continue

    def qmp_key(qmp, name, down):
        qmp.execute('input-send-event', {'events': [
            {'type': 'key', 'data': {'down': down, 'key': {'type': 'qcode', 'data': name}}}]})

    def read_ppm(path):
        header = path.read_bytes().split(b'\n', 3)
        width, height = (int(v) for v in header[1].split())
        return width, height, header[3]

    def capture(qmp, name):
        path = root / ('build/' + name + '.ppm')
        qmp.execute('screendump', {'filename': str(path)})
        for _ in range(60):
            if path.exists() and path.stat().st_size > 0:
                return read_ppm(path)
            time.sleep(.05)
        raise RuntimeError('screendump produced no file for ' + name)

    def capacity():
        """执行 capacity 并返回空闲页框数；串口使用 CRLF。"""
        mark = len(output)
        send('capacity\n')
        pump_new(b'capacity: tasks=', mark)
        pump_new(b'MiB\r\n', mark)
        lines = [line for line in output[mark:].decode(errors='replace').splitlines()
                 if line.startswith('capacity: tasks=')]
        match = re.search(r'pages=(\d+)/(\d+) free=(\d+)', lines[-1])
        if not match:
            raise RuntimeError('capacity line malformed: ' + lines[-1])
        return int(match.group(3))

    def interactive(qmp):
        """QMP 注入方向键 + 截屏：证明输入确实改变 DOOM 画面并满足 p95。"""
        print('DOOM interactive input probe', flush=True)
        mark = len(output)
        send('guit /disk/games doom.sfk -warp 1 1 -nosound\n')
        _wait_interactive_frames(output, mark, pump_new, pump_count_new, process, chunks)
        width, height, before = capture(qmp, 'doom-level')
        colors = len({before[i:i + 3] for i in range(0, len(before) - 2, 39)})
        if colors < 32:
            raise RuntimeError('DOOM frame has too few colors: %d' % colors)
        start_count = output[mark:].count(b'DOOM: input latency us=')
        for _ in range(16):
            qmp_key(qmp, 'up', True)
            time.sleep(.05)
            qmp_key(qmp, 'up', False)
            time.sleep(.12)
        try:
            pump_count_new(b'DOOM: input latency us=', start_count + 10, mark, timeout=10)
        except RuntimeError:
            pass  # 同一帧内合并或 PS/2 丢弃的按键不会各产生一条样本；≥6 条即可。
        samples = sorted(int(value) for value in
                         re.findall(rb'DOOM: input latency us=(\d+)', output[mark:]))
        if len(samples) < 6:
            raise RuntimeError('only %d complete input latency samples' % len(samples))
        p95 = samples[max(0, int(len(samples) * .95) - 1)]
        if p95 > MAX_INPUT_P95_US:
            raise RuntimeError('input-to-present p95 %d us exceeds budget' % p95)
        _, _, after = capture(qmp, 'doom-level-after')
        diff = sum(1 for i in range(0, min(len(before), len(after)) - 2, 33)
                   if before[i:i + 3] != after[i:i + 3])
        if diff < 100:
            raise RuntimeError('arrow key did not change DOOM frame (%d samples)' % diff)
        print('  input p95=%dus samples=%d colors=%d changed_pixels=%d'
              % (p95, len(samples), colors, diff), flush=True)
        try:
            qmp.execute('quit')
        except (ConnectionResetError, OSError):
            pass  # QEMU 收到 quit 后立即退出，可能来不及回 QMP 响应。
        code = process.wait(timeout=15)
        if code != 0:
            raise RuntimeError('Unexpected QMP quit exit code ' + str(code))
        return {'doom_input_p95_ms': p95 / 1000.0, 'doom_input_samples': len(samples),
                'doom_colors': colors, 'doom_pixel_diff': diff}

    qmp = None
    try:
        pump(b'Type help.', timeout=120)
        qmp = qmp_listener.accept()
        reference = capacity()
        results = []
        for index in range(runs):
            print('DOOM run %d/%d' % (index + 1, runs), flush=True)
            mark = len(output)
            started = time.monotonic()
            send('guit /disk/games doom.sfk -timedemo demo1 -nosound\n')
            pump_new(b'GUIT: started pid=', mark)
            pump_new(b'WM: surface attach w=320 h=200', mark, timeout=30)
            # Attaching the window precedes loading the renderer and data.
            pump_new(b'WM: surface present', mark)
            first_frame_ms = (time.monotonic() - started) * 1000.0
            pump_new(b'DOOM: timed ', mark)
            pump_new(b'realtics', mark)
            pump_new(b'fps)', mark, timeout=30)
            text = output[mark:].decode(errors='replace')
            timed = re.findall(r'DOOM: timed (\d+) gametics in (\d+) realtics', text)
            if not timed:
                raise RuntimeError('timedemo line malformed')
            gametics, realtics = int(timed[-1][0]), int(timed[-1][1])
            if gametics <= 0 or realtics <= 0:
                raise RuntimeError('timedemo counters invalid: %d/%d' % (gametics, realtics))
            fps = gametics * 35.0 / realtics
            pump_new(b'WM: surface detach win=', mark)
            pump_new(b'GUIT: stopped', mark)
            text = output[mark:].decode(errors='replace')
            detach = re.findall(r'WM: surface detach win=(\d+) presents=(\d+)', text)
            if not detach:
                raise RuntimeError('surface detach line malformed')
            presents = int(detach[-1][1])
            peak = re.findall(r'GUIT: app peak pages=(\d+)', text)
            peak_pages = int(peak[-1]) if peak else 0
            wad = re.findall(r'DOOM: wad kib=(\d+) read_us=(\d+) reads=(\d+)', text)
            wad_kib, wad_us, wad_reads = (int(v) for v in wad[-1]) if wad else (0, 0, 0)
            wad_mibps = (wad_kib / 1024.0) / (wad_us / 1e6) if wad_us else 0.0
            free = capacity()
            leak = reference - free
            reference = free
            print('  gametics=%d realtics=%d fps=%.1f presents=%d first_frame=%.0fms '
                  'peak_pages=%d wad=%.2fMiB/s delta=%d pages'
                  % (gametics, realtics, fps, presents, first_frame_ms,
                     peak_pages, wad_mibps, leak), flush=True)
            if fps < MIN_FPS:
                raise RuntimeError('present rate below D0 threshold: %.1f fps' % fps)
            if presents < 1000:
                raise RuntimeError('surface presents too low: %d' % presents)
            if not peak_pages:
                raise RuntimeError('missing GUIT app peak pages telemetry')
            if not wad_reads:
                raise RuntimeError('missing DOOM wad telemetry')
            if peak_pages * 4 > 14 * 1024:
                raise RuntimeError('DOOM peak memory exceeds 14 MiB: %d pages' % peak_pages)
            limit = WARMUP_PAGES if index == 0 else LEAK_PAGES
            if abs(leak) > limit:
                raise RuntimeError('page growth %d exceeds %d' % (leak, limit))
            results.append({'gametics': gametics, 'realtics': realtics, 'fps': fps,
                            'presents': presents, 'first_frame_ms': first_frame_ms,
                            'page_leak': leak if index else 0,
                            'warmup_pages': leak if not index else 0,
                            'peak_pages': peak_pages, 'wad_mibps': wad_mibps,
                            'wad_kib': wad_kib, 'wad_us': wad_us, 'wad_reads': wad_reads})
        send('echo\n')
        pump(b'echo: ping', timeout=30)
        if benchmark:
            send('shutdown\n')
            pump(b'SHUTDOWN OK', timeout=30)
            code = process.wait(timeout=10)
            if code != 1:
                raise RuntimeError('Unexpected QEMU exit code ' + str(code))
            interaction = {}
        else:
            interaction = interactive(qmp)
        metrics = {
            'doom_first_frame_ms': results[0]['first_frame_ms'],
            'doom_present_fps': results[0]['fps'],
            'doom_present_count': results[0]['presents'],
            'doom_gametics': results[0]['gametics'],
            'doom_realtics': results[0]['realtics'],
            'doom_page_leak': max(abs(r['page_leak']) for r in results),
            'doom_warmup_pages': results[0]['warmup_pages'],
            'doom_peak_mib': results[0]['peak_pages'] * 4.0 / 1024.0,
            'doom_lump_mib_s': results[0]['wad_mibps'],
            'doom_wad_kib': results[0]['wad_kib'],
            'doom_wad_reads': results[0]['wad_reads'],
        }
        metrics.update(interaction)
        if not benchmark:
            print('DOOM TEST PASSED: %d runs, %d gametics in %d realtics (%.1f fps), '
                  '%d presents, first frame %.0f ms, peak %.1f MiB, warm-up %d pages, '
                  'steady leak %d, input p95 %.1f ms, WAD %.2f MiB/s'
                  % (runs, results[0]['gametics'], results[0]['realtics'],
                     results[0]['fps'], results[0]['presents'],
                     results[0]['first_frame_ms'], metrics['doom_peak_mib'],
                     metrics['doom_warmup_pages'], metrics['doom_page_leak'],
                     metrics['doom_input_p95_ms'], metrics['doom_lump_mib_s']), flush=True)
        return metrics
    finally:
        log.write_bytes(output)
        if qmp:
            try:
                qmp.close()
            except OSError:
                pass
        qmp_listener.close()
        if process.poll() is None:
            process.kill()
            process.wait()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--runs', type=int, default=3, help='连续 timedemo 次数（默认 3）')
    parser.add_argument('--benchmark', action='store_true', help='单次运行并输出指标（limits.py 使用）')
    args = parser.parse_args()
    metrics = main(runs=1 if args.benchmark else args.runs, benchmark=args.benchmark)
    if metrics.get('skipped') is True:
        raise SystemExit(77)  # optional disk absent; no guest assertion ran
