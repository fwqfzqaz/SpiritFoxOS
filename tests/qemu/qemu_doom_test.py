"""D0.5 DOOM 场景：guit 拉起 sf-doom，播放 DEMO1 并打印计时行。
证据来自串口：surface 附着、计时行、detach 与会话结束后的 shell 可用性。"""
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
    disk = root / 'build' / 'doom.img'
    if not disk.exists():
        raise RuntimeError('build/doom.img missing; run tools/doom_asset.py --fetch then tools/build.py')
    shutil.copyfile(qemu_test.VARS_SRC, root / 'build/OVMF_VARS.fd')
    process = subprocess.Popen(qemu_test.command(vga='std', disk=disk),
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

    def pump(needle, timeout=120):
        until = time.monotonic() + timeout
        while needle not in output:
            if time.monotonic() > until:
                raise RuntimeError('Timed out waiting for %r\n%s' %
                                   (needle, output[-4000:].decode(errors='replace')))
            if process.poll() is not None and chunks.empty():
                raise RuntimeError('QEMU exited before %r' % (needle,))
            try:
                output.extend(chunks.get(timeout=.1))
            except queue.Empty:
                continue

    def send(text, pace=.02):
        for byte in text.encode():
            process.stdin.write(bytes([byte]))
            process.stdin.flush()
            time.sleep(pace)

    try:
        pump(b'Type help.', timeout=90)
        send('guit /disk/games doom.sfk -timedemo demo1 -nosound\n')
        pump(b'GUIT: started pid=')
        pump(b'DOOM: surface 320x200')
        pump(b'DOOM: timed ')
        text = output.decode(errors='replace')
        timed = re.search(r'DOOM: timed (\d+) gametics in (\d+) realtics', text)
        if not timed or int(timed.group(1)) <= 0 or int(timed.group(2)) < 0:
            raise RuntimeError('timedemo line malformed')
        pump(b'WM: surface detach win=')
        pump(b'GUIT: stopped')
        send('echo after-doom\n')
        pump(b'echo: after-doom')
        send('shutdown\n')
        pump(b'SHUTDOWN OK')
        code = process.wait(timeout=10)
        if code != 1:
            raise RuntimeError('Unexpected QEMU exit code ' + str(code))
        print('DOOM TEST PASSED: %s gametics in %s realtics' % (timed.group(1), timed.group(2)), flush=True)
    finally:
        log.write_bytes(output)
        if process.poll() is None:
            process.kill()
            process.wait()


if __name__ == '__main__':
    main()
