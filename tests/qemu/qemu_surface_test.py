"""D0.4 客户端 surface 探针：在 guit 会话里完成 attach → damage present → detach。
证据全部来自串口日志：Root 的 attach 代理、wm 的 surface 合成计数与区域校验和、
探针自身的帧循环，以及会话结束后的 shell 可用性。"""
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


def main():
    if not qemu_test.QEMU or not qemu_test.FIRMWARE:
        raise RuntimeError('Linux needs qemu-system-x86_64 and OVMF (ovmf package) installed')
    root = Path(__file__).resolve().parents[2]
    os.chdir(root)
    shutil.copyfile(qemu_test.VARS_SRC, root / 'build/OVMF_VARS.fd')
    process = subprocess.Popen(qemu_test.command(vga='std'), stdin=subprocess.PIPE,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0)
    chunks = queue.Queue()

    def reader():
        while True:
            data = process.stdout.read(1)
            if not data:
                break
            chunks.put(data)

    threading.Thread(target=reader, daemon=True).start()
    output = bytearray()
    log = root / 'build/qemu-surface.log'

    def pump(needle, count=1, timeout=30):
        until = time.monotonic() + timeout
        while output.count(needle) < count:
            if time.monotonic() > until:
                raise RuntimeError('Timed out waiting for %r x%d\n%s' %
                                   (needle, count, output[-4000:].decode(errors='replace')))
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

    try:
        pump(b'Type help.', timeout=60)
        send('guit / surfaceprobe.sfk\n')
        pump(b'GUIT: started pid=')
        pump(b'GUIT: surface attached shm=')
        pump(b'SURFACE: attached input_shm=')
        pump(b'WM: surface attach w=320 h=200')
        pump(b'WM: surface present seq=0')
        pump(b'WM: surface present seq=39')
        pump(b'SURFACE: done presents=40')
        pump(b'WM: surface detach win=')
        pump(b'GUIT: stopped')
        text = output.decode(errors='replace')
        checks = re.findall(r'WM: surface present seq=(\d+) count=(\d+) rects=(\d+) checksum=([0-9a-f]{8})', text)
        if len(set(c[3] for c in checks)) < 3:
            raise RuntimeError('surface checksums did not change across frames')
        if 'rects=1' not in text or not re.search(r'count=(\d+)', text):
            raise RuntimeError('surface present evidence incomplete')
        # 失败语义：未声明 gui.surface 的应用在 guit 入口即被拒绝。
        send('guit / rpcprobe.sfk\n')
        pump(b'guit: failed code=2')
        send('shutdown\n')
        pump(b'SHUTDOWN OK')
        code = process.wait(timeout=10)
        if code != 1:
            raise RuntimeError('Unexpected QEMU exit code ' + str(code))
        print('SURFACE TEST PASSED: attach/present/detach observed; %d present lines with %d distinct region checksums'
              % (len(checks), len(set(c[3] for c in checks))), flush=True)
    finally:
        log.write_bytes(output)
        if process.poll() is None:
            process.kill()
            process.wait()


if __name__ == '__main__':
    main()
