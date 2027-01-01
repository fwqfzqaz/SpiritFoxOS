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


ROOT_STOP = re.compile(rb'(?m)^GUIT: stopped\r?\n')
# The command has already started. A returned prompt or a new launch ends its evidence.
SESSION_END = re.compile(rb'(?m)^(?:GUIT: (?:stopped|wm exited|wm teardown failed code=[0-9]+)\r?\n'
                         rb'|GUIT: started pid=|fox> )')


def check_surface_session(text):
    def one_line(pattern):
        matches = list(re.finditer(r'(?m)^' + pattern + r'\r?\n', text))
        if len(matches) != 1:
            raise RuntimeError('expected one complete %r record, saw %d' % (pattern, len(matches)))
        return matches[0]

    attach = one_line(r'WM: surface attach w=320 h=200 shm=[0-9]+ win=([0-9]+)')
    detach = one_line(r'WM: surface detach win=([0-9]+) presents=([0-9]+)')
    wm_stop = one_line('WM: stopped')
    done = one_line(r'SURFACE: done presents=40 input=[0-9]+ dropped=[0-9]+ ring_dropped=[0-9]+')
    if not attach.start() < done.start() < detach.start() < wm_stop.start():
        raise RuntimeError('expected attach and probe completion, then WM detach, WM stopped, GUIT stopped')
    if detach[1] != attach[1] or detach[2] != '40':
        raise RuntimeError('WM detach did not release the attached window after 40 presents')
    rows = list(re.finditer(r'(?m)^WM: surface present seq=([0-9]+) count=([0-9]+) '
                            r'rects=([0-9]+) checksum=([0-9a-f]{8})\r?\n', text))
    checks = [m.groups() for m in rows]
    if ([c[:3] for c in checks] != [(str(i), str(i + 1), '1') for i in range(40)]
            or rows[0].start() < attach.end() or rows[-1].end() > detach.start()):
        raise RuntimeError('expected WM frames seq=0..39/count=1..40/rects=1 between attach and detach')
    return checks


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

    start, guarding = 0, False

    def pump(needle, timeout=30):
        pattern = re.compile(re.escape(needle)) if isinstance(needle, bytes) else needle
        until = time.monotonic() + timeout
        while not pattern.search(output, start):
            if guarding and (end := SESSION_END.search(output, start)):
                raise RuntimeError('surface session ended at %r before %r' % (end[0].rstrip(), pattern.pattern))
            if time.monotonic() > until:
                raise RuntimeError('Timed out waiting for %r\n%s' %
                                   (pattern.pattern, output[-4000:].decode(errors='replace')))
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
        start = len(output)
        send('guit / surfaceprobe.sfk\n')
        pump(b'GUIT: started pid=')
        start, guarding = len(output), True
        pump(b'GUIT: surface attached shm=')
        pump(b'SURFACE: attached input_shm=')
        pump(b'WM: surface attach w=320 h=200')
        pump(b'WM: surface present seq=0')
        pump(b'WM: surface present seq=39')
        pump(b'SURFACE: done presents=40')
        pump(b'WM: surface detach win=')
        pump(ROOT_STOP)
        # Only the prefix up to this command's FIRST complete Root stop is admissible.
        end = SESSION_END.search(output, start)
        if not ROOT_STOP.fullmatch(end[0]):
            raise RuntimeError('surface session ended at %r before Root success' % end[0].rstrip())
        text = output[start:end.start()].decode(errors='replace')
        checks = check_surface_session(text)
        if len(set(c[3] for c in checks)) < 3:
            raise RuntimeError('surface checksums did not change across frames')
        if 'rects=1' not in text or not re.search(r'count=(\d+)', text):
            raise RuntimeError('surface present evidence incomplete')
        # 失败语义：未声明 gui.surface 的应用在 guit 入口即被拒绝。
        start, guarding = len(output), False
        send('guit / rpcprobe.sfk\n')
        pump(re.compile(rb'(?m)^guit: failed code=2\r?\n'))
        start = len(output)
        send('shutdown\n')
        pump(re.compile(rb'(?m)^SHUTDOWN OK\r?\n'))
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
