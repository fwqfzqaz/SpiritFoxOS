"""有界类 niri 合成器的无显示 QEMU 测试：通过 QMP 注入 PS/2 鼠标相对事件，
断言上栏按钮命中、搜索面板点击、工作区切换与 framebuffer 校验和变化。
串口只用于启动 gui 与 SFK 内部文本输入，不再有任何布局快捷键。"""
import hashlib
import os
from pathlib import Path
import queue
import re
from statistics import median
import shutil
import subprocess
import sys
import threading
import time
from qmp import QmpListener

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools/package'))
import qemu_test


def command(qmp_endpoint):
    # 显式 std VGA 让固件建立 GOP framebuffer；-display none 仍不打开窗口。
    return qemu_test.command(vga='std', qmp=qmp_endpoint.argument())


def main(benchmark=False):
    if not qemu_test.QEMU or not qemu_test.FIRMWARE:
        raise RuntimeError('Linux needs qemu-system-x86_64 and OVMF (ovmf package) installed')
    os.chdir(ROOT)
    shutil.copyfile(qemu_test.VARS_SRC, ROOT / 'build/OVMF_VARS.fd')
    qmp_endpoint = QmpListener()
    try:
        process = subprocess.Popen(command(qmp_endpoint), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, bufsize=0)
    except BaseException:
        qmp_endpoint.close()
        raise
    chunks = queue.Queue()

    def read():
        while True:
            data = process.stdout.read(1)
            if not data:
                break
            chunks.put(data)

    threading.Thread(target=read, daemon=True).start()
    output = bytearray()
    log = ROOT / ('build/qemu-gui-bench.log' if benchmark else 'build/qemu-gui.log')

    def pump(text, timeout):
        until = time.monotonic()+timeout
        while text.encode() not in output:
            if time.monotonic() > until:
                raise RuntimeError('Timed out waiting for '+text)
            if process.poll() is not None and chunks.empty():
                raise RuntimeError('QEMU exited before '+text)
            try:
                output.extend(chunks.get(timeout=.1))
            except queue.Empty:
                continue

    def expect(text, timeout=60):
        pump(text, timeout)
        log.write_bytes(output)

    def drain(seconds):
        until = time.monotonic()+seconds
        while time.monotonic() < until:
            try:
                output.extend(chunks.get(timeout=.05))
            except queue.Empty:
                pass

    def wm_lines():
        return re.findall(rb'WM: fb=\d+x\d+ bpp=\d+ ws=(\d+) col=(\d+) win=(\d+) scroll=(\d+) checksum=([0-9a-f]{8})', output)

    def last_wm():
        lines = wm_lines()
        if not lines:
            raise RuntimeError('no WM status line yet')
        ws, col, win, scroll, checksum = lines[-1]
        return int(ws), int(col), int(win), int(scroll), checksum.decode()

    def wait_wm(count, timeout=10):
        until = time.monotonic()+timeout
        while len(wm_lines()) < count:
            if time.monotonic() > until:
                raise RuntimeError('Timed out waiting for WM line %d (have %d)' % (count, len(wm_lines())))
            try:
                output.extend(chunks.get(timeout=.1))
            except queue.Empty:
                continue

    def wait_win(count, timeout=10):
        until = time.monotonic()+timeout
        while last_wm()[2] != count:
            if time.monotonic() > until:
                raise RuntimeError('Timed out waiting for win=%d (have %d)' % (count, last_wm()[2]))
            try:
                output.extend(chunks.get(timeout=.1))
            except queue.Empty:
                continue

    def send(keys):
        # 串口 FIFO 有限：按人/波特率节奏发送。
        for key in keys:
            process.stdin.write(bytes([key]))
            process.stdin.flush()
            time.sleep(.03)

    def pointer_lines():
        return re.findall(rb'WM: pointer x=(\d+) y=(\d+) b=(\d+)', output)

    def wait_pointer(count, timeout=8):
        until = time.monotonic()+timeout
        while len(pointer_lines()) < count:
            if time.monotonic() > until:
                raise RuntimeError('Timed out waiting for pointer packet %d' % count)
            try:
                output.extend(chunks.get(timeout=.1))
            except queue.Empty:
                continue
        match = pointer_lines()[-1]
        return int(match[0]), int(match[1]), int(match[2])

    qmp = None
    pos = [640, 400]  # init 在进入图形前把指针复位到屏幕中心。

    def move_to(tx, ty):
        """用相对位移事件把指针移到目标；用串口回报的实际位置闭环校正。"""
        for _ in range(40):
            dx, dy = tx-pos[0], ty-pos[1]
            if abs(dx) <= 1 and abs(dy) <= 1:
                return
            sx = max(-120, min(120, dx))
            sy = max(-120, min(120, dy))
            events = []
            if sx:
                events.append({'type': 'rel', 'data': {'axis': 'x', 'value': sx}})
            if sy:
                # QEMU 的 PS/2 相对事件 y 正值对应屏幕向下。
                events.append({'type': 'rel', 'data': {'axis': 'y', 'value': sy}})
            before = len(pointer_lines())
            qmp.execute('input-send-event', {'events': events})
            pos[0], pos[1], _ = wait_pointer(before+1)
        raise RuntimeError('pointer could not reach (%d,%d) from %r' % (tx, ty, pos))

    def click(tx, ty, label):
        move_to(tx, ty)
        before = len(pointer_lines())
        qmp.execute('input-send-event', {'events': [{'type': 'btn', 'data': {'button': 'left', 'down': True}}]})
        wait_pointer(before+1)
        time.sleep(.4)  # 等合成器处理按下沿后再抬起。
        qmp.execute('input-send-event', {'events': [{'type': 'btn', 'data': {'button': 'left', 'down': False}}]})
        wait_pointer(before+2)
        expect('WM: click '+label, 10)

    def switch_workspace(workspace, x):
        move_to(x, 16)
        before_pointer = len(pointer_lines())
        before_frames = len(wm_lines())
        before_checksum = last_wm()[4]
        start = time.perf_counter()
        qmp.execute('input-send-event', {'events': [{'type': 'btn', 'data': {'button': 'left', 'down': True}}]})
        if wait_pointer(before_pointer + 1)[2] != 1:
            raise RuntimeError('workspace click did not press the left button')
        wait_wm(before_frames + 1)
        elapsed = time.perf_counter() - start
        frame = last_wm()
        if frame[0] != workspace or frame[4] == before_checksum:
            raise RuntimeError('workspace switch did not redraw the framebuffer: %r' % (frame,))
        qmp.execute('input-send-event', {'events': [{'type': 'btn', 'data': {'button': 'left', 'down': False}}]})
        if wait_pointer(before_pointer + 2)[2] != 0:
            raise RuntimeError('workspace click did not release the left button')
        return elapsed

    def leave_gui():
        send(b'\x1d')
        expect('GUI: stopped', 30)
        send(b'help\n')
        expect('help | login', 30)

    try:
        expect('BOOT TESTS PASSED', 60)
        expect('Type help.', 30)
        send(b'gui\n')
        expect('GUI: started pid=', 30)
        expect('WM: fb=', 30)
        # 启动后的 probe 应已把演示应用登记进目录。
        expect('WM: app FILES', 30)
        wait_wm(1, 10)
        if last_wm()[:3] != (1, 1, 1):
            raise RuntimeError('unexpected initial layout %r' % (last_wm()[:3],))

        qmp = qmp_endpoint.accept()

        if benchmark:
            dimensions = re.search(rb'WM: fb=(\d+)x(\d+) bpp=(\d+)', output)
            if not dimensions:
                raise RuntimeError('WM framebuffer dimensions missing')
            width, height, bpp = map(int, dimensions.groups())
            switch_workspace(2, 76)
            switch_workspace(1, 28)
            frames = 32
            start = time.perf_counter()
            samples = [switch_workspace(2, 76) if i % 2 == 0 else switch_workspace(1, 28)
                       for i in range(frames)]
            elapsed = time.perf_counter() - start
            samples.sort()
            leave_gui()
            return {
                'qemu_wm_width': width,
                'qemu_wm_height': height,
                'qemu_wm_bpp': bpp,
                'qemu_wm_verified_redraws': frames,
                'qemu_wm_switches_per_s': round(frames / elapsed, 2),
                'qemu_wm_click_to_redraw_p50_ms': round(median(samples) * 1000, 2),
                'qemu_wm_click_to_redraw_p95_ms': round(samples[(95 * frames + 99) // 100 - 1] * 1000, 2),
            }

        # 快速滑动：连续相对位移只应增量重画光标，不应产生整屏重绘/状态行。
        drain(.2)
        baseline = len(wm_lines())
        for _ in range(6):
            qmp.execute('input-send-event', {'events': [
                {'type': 'rel', 'data': {'axis': 'x', 'value': 40}},
                {'type': 'rel', 'data': {'axis': 'y', 'value': 20}}]})
            time.sleep(.05)
        wait_pointer(len(pointer_lines())+1, 5)
        drain(.3)
        if len(wm_lines()) != baseline:
            raise RuntimeError('pointer movement still triggers full-screen redraw')
        last = pointer_lines()[-1]
        if int(last[0]) < 870 or int(last[1]) < 510:
            raise RuntimeError('fast pointer movement fell behind: %r' % (last,))
        pos[0], pos[1] = int(last[0]), int(last[1])

        # 上栏 SHELL 按钮打开 SFK；文本输入仍只属于 SFK 输入行。
        click(1084, 16, 'SHELL')
        send(b'apps\n')
        send(b'open settings\n')
        wait_win(2, 10)

        # 面板右上角 X 关闭 SFK。
        click(1218, 67, 'CLOSE')

        # 所有旧布局快捷键必须完全失效：按下去不产生任何新的 WM 状态行。
        drain(.4)
        baseline = len(wm_lines())
        wins = last_wm()[2]
        send(b'n`/2hjklx.')
        drain(1.0)
        if len(wm_lines()) != baseline or last_wm()[2] != wins:
            raise RuntimeError('layout shortcut still active after removal')

        # 上栏 SEARCH 按钮打开应用列表，点击行打开应用。
        click(1206, 16, 'SEARCH')
        click(640, 370, 'APP NOTES')
        wait_win(3, 10)

        # 点击面板外区域关闭搜索；布局不变。
        click(1206, 16, 'SEARCH')
        click(200, 700, 'CLOSE')
        if last_wm()[2] != 3:
            raise RuntimeError('closing search changed layout')

        # 工作区 pill：点击切换到空工作区再切回。
        click(76, 16, 'WS2')
        if last_wm()[:3] != (2, 0, 0):
            raise RuntimeError('clicking workspace 2 failed')
        click(28, 16, 'WS1')
        if last_wm()[:3] != (1, 1, 3):
            raise RuntimeError('clicking workspace 1 failed')

        # 内容区点击聚焦窗口。
        before = last_wm()[4]
        click(640, 100, 'FOCUS W1')
        if last_wm()[4] == before:
            raise RuntimeError('focus click did not alter framebuffer')

        if len(set(item[4] for item in wm_lines())) < 2:
            raise RuntimeError('framebuffer checksum never changed')
        # 退出后串口 shell 仍然可用。
        leave_gui()
        print('GUI TEST PASSED: %d status lines, checksums=%d' % (
            len(wm_lines()), len(set(item[4] for item in wm_lines())),), flush=True)
    finally:
        log.write_bytes(output)
        if qmp:
            qmp.close()
        if process.poll() is None:
            process.kill()
            process.wait()
        qmp_endpoint.close()


if __name__ == '__main__':
    import argparse
    import json

    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--benchmark', action='store_true', help='measure verified workspace redraws')
    metrics = main(benchmark=parser.parse_args().benchmark)
    if metrics is not None:
        print(json.dumps(metrics, sort_keys=True))
