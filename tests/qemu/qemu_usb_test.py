"""USB 输入回归：QEMU qemu-xhci + USB HID 键盘/鼠标。
验证 xHCI 初始化、HID 枚举、USB 键盘向串口 shell 输入、USB 鼠标驱动
合成器指针，以及运行期热插拔后的重新枚举。"""
import os
from pathlib import Path
import queue
import re
import shutil
import subprocess
import sys
import threading
import time
from qmp import QmpListener

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools/package'))
import qemu_test


def command(qmp_endpoint, iommu):
    return qemu_test.command(vga='std', qmp=qmp_endpoint.argument(), iommu=iommu, devices=[
        '-device', 'qemu-xhci,id=xhci',
        '-device', 'usb-kbd,id=ukbd,bus=xhci.0',
        '-device', 'usb-mouse,id=umouse,bus=xhci.0',
    ])


def select_usb_mouse(qmp):
    # Q35 also exposes a PS/2 mouse, which may be selected by default.
    # input-send-event.device selects a display, not an input device.
    mice = qmp.execute('query-mice')
    usb = [m for m in mice if m['name'] == 'QEMU HID Mouse' and not m['absolute']]
    if len(usb) != 1:
        raise RuntimeError('Expected one relative USB HID mouse: %r' % mice)
    index = usb[0]['index']
    qmp.execute('human-monitor-command', {'command-line': 'mouse_set %d' % index})
    selected = qmp.execute('query-mice')
    if [m['index'] for m in selected if m['current']] != [index]:
        raise RuntimeError('USB HID mouse was not selected: %r' % selected)
    print('USB QMP mouse selected: index=%d' % index, flush=True)


def main(iommu=False):
    if not qemu_test.QEMU or not qemu_test.FIRMWARE:
        raise RuntimeError('Linux needs qemu-system-x86_64 and OVMF (ovmf package) installed')
    os.chdir(ROOT)
    shutil.copyfile(qemu_test.VARS_SRC, ROOT / 'build/OVMF_VARS.fd')
    qmp_endpoint = QmpListener()
    try:
        process = subprocess.Popen(command(qmp_endpoint, iommu), stdin=subprocess.PIPE,
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                   bufsize=0)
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
    log = ROOT / ('build/qemu-usb-iommu.log' if iommu else 'build/qemu-usb.log')

    def expect(text, timeout=60):
        until = time.monotonic() + timeout
        while text.encode() not in output:
            if time.monotonic() > until:
                raise RuntimeError('Timed out waiting for ' + text)
            if process.poll() is not None and chunks.empty():
                raise RuntimeError('QEMU exited before ' + text)
            try:
                output.extend(chunks.get(timeout=.1))
            except queue.Empty:
                continue

    def send(data):
        # UART FIFO 有限：按人/波特率节奏发送。
        for byte in data:
            process.stdin.write(bytes([byte]))
            process.stdin.flush()
            time.sleep(.02)

    def pointer_positions():
        return [(int(x), int(y)) for x, y in
                re.findall(rb'WM: pointer x=(\d+) y=(\d+) b=\d+\r?\n', output)]

    def move_and_wait(dx, dy, previous=None):
        before = len(pointer_positions())
        qmp.execute('input-send-event', {'events': [
            {'type': 'rel', 'data': {'axis': 'x', 'value': dx}},
            {'type': 'rel', 'data': {'axis': 'y', 'value': dy}}]})
        until = time.monotonic() + 10
        while True:
            for position in pointer_positions()[before:]:
                if previous is None or (position[0] < previous[0] and
                                        position[1] < previous[1]):
                    return position
            if time.monotonic() > until:
                raise RuntimeError('USB mouse movement did not reach the compositor')
            if process.poll() is not None and chunks.empty():
                raise RuntimeError('QEMU exited before USB mouse movement')
            try:
                output.extend(chunks.get(timeout=.1))
            except queue.Empty:
                continue

    qmp = None
    try:
        expect('BOOT TESTS PASSED', 60)
        expect('Type help.', 30)
        if iommu:
            expect('[IOMMU] VT-d active', 10)
        expect('[USB] sf-usb.sfmod in ring 3', 20)
        expect('[USB] ports=', 10)
        expect('[USB] HID keyboard', 20)
        expect('[USB] HID mouse', 20)
        qmp = qmp_endpoint.accept()
        select_usb_mouse(qmp)

        # The ring-3 console maps the report modifiers and serves the shell.
        output.clear()
        qmp.execute('human-monitor-command', {'command-line': 'sendkey shift-a'})
        expect('A', 20)
        qmp.execute('human-monitor-command', {'command-line': 'sendkey backspace'})
        expect('\b \b', 20)

        output.clear()
        qmp.execute('human-monitor-command', {'command-line': 'sendkey h-e-l-p-ret'})
        expect('help | login', 20)
        if b'help' not in output:
            raise RuntimeError('USB keyboard keystrokes missing from shell echo')

        # The userspace pointer driver converts USB reports before forwarding them.
        output.clear()
        send(b'gui\n')
        expect('GUI: started pid=', 30)
        expect('WM: fb=', 30)
        position = move_and_wait(60, 40)
        # A second, opposite movement must change both coordinates. A stale
        # initial pointer line or a duplicated packet cannot satisfy this.
        move_and_wait(-30, -20, position)

        # 热插拔：移除后重新插入键盘，必须重新枚举并继续输入。
        output.clear()
        qmp.execute('device_del', {'id': 'ukbd'})
        expect('[USB] device removed', 20)
        output.clear()
        qmp.execute('device_add', {'driver': 'usb-kbd', 'id': 'ukbd2', 'bus': 'xhci.0'})
        expect('[USB] HID keyboard', 20)

        send(b'\x1d')
        expect('GUI: stopped', 30)

        # 重新枚举的键盘仍然可输入。
        output.clear()
        qmp.execute('human-monitor-command', {'command-line': 'sendkey h-e-l-p-ret'})
        expect('help | login', 20)

        send(b'shutdown\n')
        expect('SHUTDOWN OK', 30)
        code = process.wait(timeout=10)
        if code != 1:
            raise RuntimeError('Unexpected QEMU exit code ' + str(code))
        print('USB TEST PASSED', flush=True)
    finally:
        log.write_bytes(output)
        if qmp:
            qmp.close()
        if process.poll() is None:
            process.kill()
            process.wait(timeout=5)
        qmp_endpoint.close()


if __name__ == '__main__':
    import argparse

    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--iommu', action='store_true')
    main(iommu=parser.parse_args().iommu)
