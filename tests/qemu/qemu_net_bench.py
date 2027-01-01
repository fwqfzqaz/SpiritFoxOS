"""U0 网络吞吐（E2）：guest ring-3 virtio-net 无应答发送 UDP 数据报，
宿主经 slirp 的 10.0.2.2 回环接收并统计到达字节与墙钟窗口。

脚本只启用一张 legacy virtio-net 网卡，不挂磁盘；guest 在 DHCP 租约后执行
`netbench 10.0.2.2 <port> <count> <bytes>`。吞吐同时给出宿主到达口径与
guest 侧 tick 口径，二者不可互相替代。
"""
import json
import os
from pathlib import Path
import queue
import re
import shutil
import socket
import subprocess
import threading
import time

import qemu_test

ROOT = qemu_test.ROOT
DEFAULT_PORT = 56010
DEFAULT_COUNT = 2000
DEFAULT_BYTES = 200
RX_HOST_PORT = 56011
RX_GUEST_PORT = 56012
RX_SOURCE_PORT = 5555


def send_burst(delay, count, bytes_, target):
    """稍等命令送达后，从固定的源端口向 hostfwd 监听口发送 UDP。"""
    time.sleep(delay)
    sender = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sender.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sender.bind(('127.0.0.1', RX_SOURCE_PORT))
        payload = b'R' * bytes_
        for _ in range(count):
            sender.sendto(payload, ('127.0.0.1', target))
            time.sleep(.0005)
    finally:
        sender.close()


class UdpSink:
    """slirp 把 guest 发往 10.0.2.2 的 UDP 转到宿主 loopback。"""

    def __init__(self, port):
        self.port = port
        self.stop = threading.Event()
        self.ready = threading.Event()
        self.count = 0
        self.bytes = 0
        self.first = None
        self.last = None
        self.lock = threading.Lock()
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()
        if not self.ready.wait(2):
            raise RuntimeError('UDP sink did not bind 127.0.0.1:%d' % port)

    def _run(self):
        server = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            try:
                server.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 * 1024 * 1024)
            except OSError:
                pass
            server.bind(('127.0.0.1', self.port))
            server.settimeout(.1)
            self.ready.set()
            while not self.stop.is_set():
                try:
                    data, _ = server.recvfrom(2048)
                except socket.timeout:
                    continue
                timestamp = time.monotonic()
                with self.lock:
                    if self.first is None:
                        self.first = timestamp
                    self.last = timestamp
                    self.count += 1
                    self.bytes += len(data)
        finally:
            server.close()

    def snapshot(self):
        with self.lock:
            return self.count, self.bytes, self.first, self.last

    def drain(self, expected, wait_seconds):
        """guest 返回后继续收包，直到达到 expected 或连续静默 0.5 s。"""
        end = time.monotonic() + wait_seconds
        last_count = -1
        quiet = time.monotonic()
        while time.monotonic() < end:
            count, _, _, _ = self.snapshot()
            if count >= expected:
                break
            if count != last_count:
                last_count = count
                quiet = time.monotonic()
            elif time.monotonic() - quiet > .5:
                break
            time.sleep(.02)

    def close(self):
        self.stop.set()
        self.thread.join(timeout=2)


def run(port=DEFAULT_PORT, count=DEFAULT_COUNT, bytes_=DEFAULT_BYTES, timeout=90):
    if not qemu_test.QEMU or not qemu_test.FIRMWARE:
        raise RuntimeError('Linux needs qemu-system-x86_64 and OVMF (ovmf package) installed')
    os.chdir(ROOT)
    os.environ['TMPDIR'] = os.environ['TEMP'] = os.environ['TMP'] = str(ROOT / '.cache')
    shutil.copyfile(qemu_test.VARS_SRC, ROOT / 'build/OVMF_VARS.fd')
    sink = UdpSink(port)
    # The host paces the RX burst in wall time. With icount, the guest's
    # 500-tick receive window can expire while that burst is still in flight.
    args = qemu_test.command(host_timing=True)
    index = args.index('-net')
    assert args[index + 1] == 'none'
    args[index:index + 2] = ['-netdev',
                             'user,id=net0,hostfwd=udp:127.0.0.1:%d-:%d'
                             % (RX_HOST_PORT, RX_GUEST_PORT)]
    args += ['-device', 'virtio-net-pci,netdev=net0,disable-modern=on,disable-legacy=off,addr=0x6']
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

    def command_match(line, pattern, limit=timeout):
        """等待整行完整到达；串口按字节流式输出，不能用行首前缀当完成标记。"""
        start = len(output)
        for byte in line.encode() + b'\n':
            process.stdin.write(bytes([byte]))
            process.stdin.flush()
            time.sleep(.004)
        end = time.monotonic() + limit
        while not re.search(pattern, bytes(output[start:])):
            if time.monotonic() > end:
                raise RuntimeError('Timed out waiting for %r\n%s'
                                   % (pattern, bytes(output[-2500:]).decode(errors='replace')))
            if process.poll() is not None and chunks.empty():
                raise RuntimeError('QEMU exited before pattern %r' % pattern)
            try:
                output.extend(chunks.get(timeout=.1))
            except queue.Empty:
                continue
            if any(mark in output for mark in (b'[FAIL]', b'[PANIC]')):
                raise RuntimeError('guest failure\n' + output[-2500:].decode(errors='replace'))
        return bytes(output[start:])

    metrics = {}
    try:
        pump('BOOT TESTS PASSED', limit=60)
        if b'net: READY' not in output:
            raise RuntimeError('network service did not report readiness\n' +
                               output[-2500:].decode(errors='replace'))
        command('ifconfig', 'link=up\r\n', 30)
        line = 'netbench 10.0.2.2 %d %d %d' % (port, count, bytes_)
        reply = command_match(line, rb'NET BENCH peer=\S+ datagrams=\d+ payload_bytes=\d+ '
                                    rb'ticks=\d+ tx=\d+ kib_per_s=\d+\r\n')
        match = re.search(rb'NET BENCH peer=(\S+) datagrams=(\d+) payload_bytes=(\d+) '
                          rb'ticks=(\d+) tx=(\d+) kib_per_s=(\d+)', reply)
        if not match:
            raise RuntimeError('NET BENCH line missing: ' + repr(reply[-1500:]))
        guest_datagrams = int(match.group(2))
        payload_bytes = int(match.group(3))
        ticks = int(match.group(4))
        tx_frames = int(match.group(5))
        guest_kib = int(match.group(6))
        sink.drain(count, 5)
        received, received_bytes, first, last = sink.snapshot()
        wall = (last - first) if first is not None and last is not None else 0.0
        if wall <= 0:
            raise RuntimeError('UDP sink did not observe a positive arrival window')
        metrics.update({
            'qemu_net_bench_datagrams': guest_datagrams,
            'qemu_net_bench_payload_bytes': payload_bytes,
            'qemu_net_bench_ticks': ticks,
            'qemu_net_bench_tx_frames': tx_frames,
            'qemu_net_bench_received': received,
            'qemu_net_bench_received_bytes': received_bytes,
            'qemu_net_bench_loss': max(0, guest_datagrams - received),
            'qemu_net_udp_datagrams_per_s': round(received / wall, 1),
            'qemu_net_udp_payload_mib_per_s': round(received_bytes / (1024.0 * 1024.0) / wall, 2),
            'qemu_net_udp_guest_kib_per_s': guest_kib,
        })
        # 接收方向：宿主经 slirp hostfwd 发往 guest，驱动在 tick 预算内计数。
        threading.Thread(target=send_burst, args=(.2, count, bytes_, RX_HOST_PORT),
                         daemon=True).start()
        rx_reply = command_match('netrxbench %d %d %d 500'
                                 % (RX_GUEST_PORT, RX_SOURCE_PORT, count),
                                 rb'NET RX BENCH datagrams=\d+ payload_bytes=\d+ '
                                 rb'ticks=\d+ rx=\d+ kib_per_s=\d+\r\n', 30)
        rx_match = re.search(rb'NET RX BENCH datagrams=(\d+) payload_bytes=(\d+) '
                             rb'ticks=(\d+) rx=(\d+) kib_per_s=(\d+)', rx_reply)
        if not rx_match:
            raise RuntimeError('NET RX BENCH line missing: ' + repr(rx_reply[-1500:]))
        rx_datagrams = int(rx_match.group(1))
        rx_payload = int(rx_match.group(2))
        rx_ticks = int(rx_match.group(3))
        rx_frames = int(rx_match.group(4))
        rx_kib = int(rx_match.group(5))
        metrics.update({
            'qemu_net_rx_sent': count,
            'qemu_net_rx_datagrams': rx_datagrams,
            'qemu_net_rx_payload_bytes': rx_payload,
            'qemu_net_rx_ticks': rx_ticks,
            'qemu_net_rx_frames': rx_frames,
            'qemu_net_rx_kib_per_s': rx_kib,
            'qemu_net_rx_loss': max(0, count - rx_datagrams),
        })
        command('shutdown', 'SHUTDOWN OK', 20)
        process.wait(timeout=10)
        return metrics
    finally:
        sink.close()
        if process.poll() is None:
            process.kill()
            process.wait(timeout=5)
        while not chunks.empty():
            output.extend(chunks.get())
        (ROOT / 'build' / 'qemu-net-bench.log').write_bytes(output)


def main():
    metrics = run()
    path = ROOT / 'build' / 'qemu-net-bench-results.json'
    path.write_text(json.dumps(metrics, indent=1, sort_keys=True) + '\n')
    print(json.dumps(metrics, indent=1, sort_keys=True))
    expected = metrics['qemu_net_bench_datagrams']
    received = metrics['qemu_net_bench_received']
    if metrics['qemu_net_bench_ticks'] <= 0:
        raise RuntimeError('guest send window did not reach one tick')
    if received * 10 < expected * 9:
        raise RuntimeError('slirp delivered fewer than 90%% of UDP datagrams: %d/%d'
                           % (received, expected))
    if metrics['qemu_net_udp_datagrams_per_s'] <= 0 or metrics['qemu_net_udp_payload_mib_per_s'] <= 0:
        raise RuntimeError('host arrival throughput is not positive')
    rx_expected = metrics['qemu_net_rx_sent']
    rx_received = metrics['qemu_net_rx_datagrams']
    if rx_received * 10 < rx_expected * 9:
        raise RuntimeError('guest received fewer than 90%% of host UDP datagrams: %d/%d'
                           % (rx_received, rx_expected))
    if metrics['qemu_net_rx_ticks'] <= 0 or metrics['qemu_net_rx_kib_per_s'] <= 0:
        raise RuntimeError('guest receive window is empty')
    print('NETWORK BENCH QEMU PASS (tx %d/%d @ %.2f MiB/s host arrival, %d KiB/s ticks; '
          'rx %d/%d @ %d KiB/s ticks)'
          % (received, expected, metrics['qemu_net_udp_payload_mib_per_s'],
             metrics['qemu_net_udp_guest_kib_per_s'], rx_received, rx_expected,
             metrics['qemu_net_rx_kib_per_s']), flush=True)


if __name__ == '__main__':
    main()
