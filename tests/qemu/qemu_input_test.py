"""规范化输入路径的无显示 QEMU 测试：串口 ASCII 合成 TEXT+KEY_UP，PS/2 键盘
经 IRQ1/端口 0x60 映射为 HID 键事件；两类事件都写入 Root 持有的 4 KiB 输入环，
并以 input-mon 的串口日志作为可观测证据。"""
import os
import queue
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path
from qmp import QmpListener

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools/package'))
sys.path.insert(0, str(ROOT / 'tests/qemu'))
import qemu_test


def main():
    if not qemu_test.QEMU or not qemu_test.FIRMWARE:
        raise RuntimeError('Linux needs qemu-system-x86_64 and OVMF (ovmf package) installed')
    os.chdir(ROOT)
    shutil.copyfile(qemu_test.VARS_SRC, ROOT / 'build/OVMF_VARS.fd')
    endpoint = QmpListener()
    try:
        process = subprocess.Popen(qemu_test.command(vga='std', qmp=endpoint.argument()),
                                   stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, bufsize=0)
    except BaseException:
        endpoint.close()
        raise
    chunks = queue.Queue()

    def reader():
        while True:
            data = process.stdout.read(1)
            if not data:
                break
            chunks.put(data)

    threading.Thread(target=reader, daemon=True).start()
    output = bytearray()
    log = ROOT / 'build/qemu-input.log'

    def pump(needle, count=1, timeout=20):
        until = time.monotonic() + timeout
        while output.count(needle) < count:
            if time.monotonic() > until:
                raise RuntimeError('Timed out waiting for %r x%d' % (needle, count))
            if process.poll() is not None and chunks.empty():
                raise RuntimeError('QEMU exited before %r' % (needle,))
            try:
                output.extend(chunks.get(timeout=.1))
            except queue.Empty:
                continue

    def send(text, pace=.03):
        for byte in text.encode():
            process.stdin.write(bytes([byte]))
            process.stdin.flush()
            time.sleep(pace)

    qmp = None
    try:
        pump(b'BOOT TESTS PASSED', timeout=60)
        pump(b'Type help.', timeout=30)

        # 串口路径：两个 ASCII 字符各产生一条 TEXT 与补发的 KEY_UP，共 4 条事件。
        send('input-mon 4\n')
        pump(b'INPUT: ring bytes=4096 capacity=64')
        send('ab', pace=.05)
        pump(b'INPUT: type=3 code=97')
        pump(b'INPUT: type=2 code=97')
        pump(b'INPUT: type=3 code=98')
        pump(b'INPUT: type=2 code=98')
        pump(b'INPUT: done events=4 head=4 dropped=0')

        # PS/2 路径：QMP 注入 'a' 的按下/抬起，经 IRQ1 与 set-1→HID 映射进环。
        send('input-mon 2\n')
        pump(b'INPUT: ring bytes=4096 capacity=64', count=2)
        qmp = endpoint.accept()
        qmp.execute('input-send-event', {'events': [
            {'type': 'key', 'data': {'down': True, 'key': {'type': 'qcode', 'data': 'a'}}}]})
        pump(b'INPUT: type=1 code=4 mods=0')
        qmp.execute('input-send-event', {'events': [
            {'type': 'key', 'data': {'down': False, 'key': {'type': 'qcode', 'data': 'a'}}}]})
        pump(b'INPUT: type=2 code=4 mods=0')
        pump(b'INPUT: done events=2 head=2 dropped=0')
        send('shutdown\n')
        pump(b'SHUTDOWN OK')
        code = process.wait(timeout=10)
        if code != 1:
            raise RuntimeError('Unexpected QEMU exit code ' + str(code))
        print('INPUT TEST PASSED: serial TEXT+KEY_UP pairs and PS/2 IRQ1 HID key events observed through the root input ring', flush=True)
    finally:
        log.write_bytes(output)
        if qmp:
            qmp.close()
        if process.poll() is None:
            process.kill()
            process.wait()
        endpoint.close()


if __name__ == '__main__':
    main()
