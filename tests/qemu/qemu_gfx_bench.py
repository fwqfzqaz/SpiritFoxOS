"""U0 图形帧率（E2）：无显示 QEMU + std VGA 下启动 sf-wm 合成器，
执行 2 s 有界整屏重绘基准，解析合成器自报的 frames/ticks/fps。

基准只覆盖软件合成路径（framebuffer 内存写入、平铺布局与光标绘制），
不包含真实显示器的垂直同步或 GPU 呈现；结果用于同机回归对比。
"""
import json
import os
from pathlib import Path
import queue
import re
import shutil
import subprocess
import threading
import time

import qemu_test

ROOT = qemu_test.ROOT


def run(budget_ticks=200, timeout=60):
    if not qemu_test.QEMU or not qemu_test.FIRMWARE:
        raise RuntimeError('Linux needs qemu-system-x86_64 and OVMF (ovmf package) installed')
    os.chdir(ROOT)
    os.environ['TMPDIR'] = os.environ['TEMP'] = os.environ['TMP'] = str(ROOT / '.cache')
    shutil.copyfile(qemu_test.VARS_SRC, ROOT / 'build/OVMF_VARS.fd')
    # 显式 std VGA 让固件建立 GOP framebuffer；-display none 不打开窗口。
    args = qemu_test.command(vga='std')
    process = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, bufsize=0, cwd=ROOT)
    chunks = queue.Queue()
    output = bytearray()

    def read():
        while data := process.stdout.read(1):
            chunks.put(data)

    threading.Thread(target=read, daemon=True).start()

    def pump(text, start=0, limit=timeout):
        end = time.monotonic() + limit
        while text.encode() not in output[start:]:
            if time.monotonic() > end:
                raise RuntimeError('Timed out waiting for ' + text + '\n' +
                                   output[-2500:].decode(errors='replace'))
            if process.poll() is not None and chunks.empty():
                raise RuntimeError('QEMU exited before ' + text)
            try:
                output.extend(chunks.get(timeout=.1))
            except queue.Empty:
                continue
            if any(mark in output for mark in (b'[FAIL]', b'[PANIC]')):
                raise RuntimeError('guest failure\n' + output[-2500:].decode(errors='replace'))

    def command(line, marker, limit=timeout):
        start = len(output)
        for byte in line.encode() + b'\n':
            process.stdin.write(bytes([byte]))
            process.stdin.flush()
            time.sleep(.004)
        pump(marker, start, limit)
        return bytes(output[start:])

    metrics = {}
    try:
        pump('BOOT TESTS PASSED', limit=60)
        pump('fox> ', limit=30)
        started = time.monotonic()
        reply = command('gfxbench', 'gfxbench: done', 45)
        wall = time.monotonic() - started
        match = re.search(rb'WM BENCH frames=(\d+) ticks=(\d+) fps=(\d+)\.(\d+) '
                          rb'checksum=([0-9a-f]{8})', reply)
        if not match:
            raise RuntimeError('WM BENCH line missing: ' + repr(reply[-1500:]))
        frames = int(match.group(1))
        ticks = int(match.group(2))
        fps_x100 = int(match.group(3)) * 100 + int(match.group(4))
        checksum = match.group(5).decode()
        if not frames or not ticks:
            raise RuntimeError('graphics benchmark reported an empty window')
        if ticks < budget_ticks:
            raise RuntimeError('graphics benchmark window shorter than requested: %d < %d'
                               % (ticks, budget_ticks))
        metrics.update({
            'qemu_gfx_bench_frames': frames,
            'qemu_gfx_bench_ticks': ticks,
            'qemu_gfx_fps': round(fps_x100 / 100.0, 2),
            'qemu_gfx_frames_per_s_ticks': round(frames * 100.0 / ticks, 2),
            'qemu_gfx_checksum': checksum,
            'qemu_gfx_command_seconds': round(wall, 2),
        })
        command('shutdown', 'SHUTDOWN OK', 20)
        process.wait(timeout=10)
        return metrics
    finally:
        if process.poll() is None:
            process.kill()
            process.wait(timeout=5)
        while not chunks.empty():
            output.extend(chunks.get())
        (ROOT / 'build' / 'qemu-gfx-bench.log').write_bytes(output)


def main():
    metrics = run()
    path = ROOT / 'build' / 'qemu-gfx-bench-results.json'
    path.write_text(json.dumps(metrics, indent=1, sort_keys=True) + '\n')
    print(json.dumps(metrics, indent=1, sort_keys=True))
    if metrics['qemu_gfx_fps'] <= 0 or metrics['qemu_gfx_checksum'] == '00000000':
        raise RuntimeError('graphics benchmark produced no positive frame rate')
    print('GRAPHICS BENCH QEMU PASS (%d frames in %d ticks, %.2f fps, checksum=%s)'
          % (metrics['qemu_gfx_bench_frames'], metrics['qemu_gfx_bench_ticks'],
             metrics['qemu_gfx_fps'], metrics['qemu_gfx_checksum']), flush=True)


if __name__ == '__main__':
    main()
