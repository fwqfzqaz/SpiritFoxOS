"""Legacy virtio-net in QEMU user-mode networking: ring-3 driver, IOAPIC INTx,
DHCP, ARP, ICMP echo, UDP, TCP and bounded connection objects.

The default boot has no disk; the driver must acquire its own DMA arena and
device grant, lease an address from slirp DHCP, receive real interrupts through
the IOAPIC, and answer network traffic. ``--disk`` boots the storage image as
well, proving a disk and a network device hold both kernel device slots, DMA
arenas, IOMMU windows and interrupt lines at the same time.
"""
import os
import queue
import re
import shutil
import socket
import subprocess
import threading
import time
import qemu_test

ROOT = qemu_test.ROOT
UDP_PORT = 56001
TCP_PORT = 56002


def udp_echo_server(stop):
    """slirp maps 10.0.2.2 to the host loopback for guest-initiated UDP."""
    server = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server.bind(('127.0.0.1', UDP_PORT))
    server.settimeout(.2)
    try:
        while not stop.is_set():
            try:
                data, address = server.recvfrom(512)
            except socket.timeout:
                continue
            # Make RX asynchronous so the guest exercises SYS_IRQ_WAIT,
            # even when slirp completed the startup DHCP exchange inline.
            if stop.wait(.2):
                break
            server.sendto(b'ACK:' + data, address)
    finally:
        server.close()


def tcp_echo_server(stop):
    """slirp redirects guest-initiated TCP to 10.0.2.2 to the host loopback."""
    server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server.bind(('127.0.0.1', TCP_PORT))
    server.listen(4)
    server.settimeout(.2)
    try:
        while not stop.is_set():
            try:
                connection, _ = server.accept()
            except socket.timeout:
                continue
            connection.settimeout(.5)
            try:
                data = connection.recv(512)
                if data:
                    connection.sendall(b'ACK:' + data)
                    while connection.recv(512):
                        pass
            except OSError:
                pass
            finally:
                connection.close()
    finally:
        server.close()


def udp_benchmark_server(server, stop):
    with server:
        while not stop.is_set():
            try:
                data, peer = server.recvfrom(512)
            except socket.timeout:
                continue
            server.sendto(data, peer)


def main(disk=False, benchmark=False, smp=qemu_test.DEFAULT_SMP):
    if not qemu_test.QEMU or not qemu_test.FIRMWARE:
        raise RuntimeError('Linux needs qemu-system-x86_64 and OVMF (ovmf package) installed')
    os.chdir(ROOT)
    os.environ['TMPDIR'] = os.environ['TEMP'] = os.environ['TMP'] = str(ROOT / '.cache')
    shutil.copyfile(qemu_test.VARS_SRC, ROOT / 'build/OVMF_VARS.fd')
    stop = threading.Event()
    if benchmark:
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            sock.bind(('127.0.0.1', 0))
            sock.settimeout(.2)
            benchmark_port = sock.getsockname()[1]
        except OSError:
            sock.close()
            raise
        servers = [threading.Thread(target=udp_benchmark_server, args=(sock, stop), daemon=True)]
    else:
        servers = [threading.Thread(target=server, args=(stop,), daemon=True)
                   for server in (udp_echo_server, tcp_echo_server)]
    # slirp and the delayed loopback reply use host time even under CI.
    args = qemu_test.command(memory=256 if disk else 128, smp=smp, host_timing=True,
                             disk=(ROOT / 'build/storage.img') if disk else None)
    index = args.index('-net')
    assert args[index + 1] == 'none'
    args[index:index + 2] = ['-netdev', 'user,id=net0']
    args += ['-device', 'virtio-net-pci,netdev=net0,disable-modern=on,disable-legacy=off,addr=0x6']
    try:
        process = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, bufsize=0, cwd=ROOT)
    except OSError:
        if benchmark:
            sock.close()
        raise
    for server in servers:
        server.start()
    chunks = queue.Queue()
    output = bytearray()
    def read():
        while data := process.stdout.read(1):
            chunks.put(data)
    threading.Thread(target=read, daemon=True).start()

    def wait(text, start=0, timeout=60):
        end = time.monotonic() + timeout
        while text.encode() not in output[start:]:
            if time.monotonic() > end:
                raise RuntimeError('Timed out waiting for ' + text + '\n' + output[-2500:].decode(errors='replace'))
            if process.poll() is not None and chunks.empty():
                raise RuntimeError('QEMU exited before ' + text)
            try:
                output.extend(chunks.get(timeout=.1))
            except queue.Empty:
                continue
            if any(x in output for x in (b'[FAIL]', b'[PANIC]', b'[EFISTUB] rejected')):
                raise RuntimeError('guest failure\n' + output[-2500:].decode(errors='replace'))

    def command(line, marker, timeout=30):
        start = len(output)
        for byte in line.encode() + b'\n':
            process.stdin.write(bytes([byte]))
            process.stdin.flush()
            time.sleep(.004)
        wait(marker, start, timeout)
        return bytes(output[start:])

    def shutdown():
        command('shutdown', 'SHUTDOWN OK')
        code = process.wait(timeout=10)
        if code != 1:
            raise RuntimeError('Unexpected QEMU exit code ' + str(code))

    try:
        label = 'disk+net' if disk else 'net'
        print('Network VM: %s, slirp 10.0.2.0/24' % label, flush=True)
        wait('BOOT TESTS PASSED')
        if b'net: READY' not in output:
            raise RuntimeError('network service did not report readiness\n' + output[-2500:].decode(errors='replace'))
        grants = output.count(b'[DEV] bdf=')
        if disk:
            wait('STORAGE READY')
            if b'STORAGE READY' not in output:
                raise RuntimeError('disk did not become ready alongside the network device\n' + output[-2500:].decode(errors='replace'))
            if grants < 2:
                raise RuntimeError('disk and network did not hold both device slots: ' + repr(output[-2500:]))
            app = command('run /disk/bin/diskhello.sfk', 'sfexec: exit 0', 30)
            if b'Hello from diskhello.sfk!' not in app:
                raise RuntimeError('disk application did not run while the network device was active: ' + repr(app))
        elif b'STORAGE READY' in output:
            raise RuntimeError('network VM unexpectedly mounted storage')
        info = command('ifconfig', 'link=up\r\n')
        if b'ip=10.0.2.15' not in info or b'gateway=10.0.2.2' not in info or b'netmask=255.255.255.0' not in info or b'dhcp=leased' not in info:
            raise RuntimeError('ifconfig did not report the DHCP lease: ' + repr(info))
        if b'[IRQ] IOAPIC ready' not in output:
            raise RuntimeError('IOAPIC route was not established\n' + output[-2500:].decode(errors='replace'))
        if benchmark:
            wait('fox> ', len(output))
            result = command('netechobench %d' % benchmark_port, 'fox> ', 45)
            match = re.search(rb'^UDP ECHO BENCH rounds=(\d+) payload=(\d+) ticks=(\d+)\r?$', result, re.M)
            if not match:
                raise RuntimeError('UDP echo benchmark did not complete: ' + repr(result))
            rounds, payload, ticks = map(int, match.groups())
            if rounds != 128 or payload != 248 or not 1 <= ticks <= 3000:
                raise RuntimeError('Invalid UDP echo measurements: ' + repr(result))
            shutdown()
            return {
                'qemu_udp_echo_roundtrips': rounds,
                'qemu_udp_echo_payload_bytes': payload,
                'qemu_udp_echo_ticks_10ms': ticks,
                'qemu_udp_echo_mean_us': round(ticks * 10_000 / rounds, 1),
                'qemu_udp_echo_rx_kbps': round(rounds * payload * 8 / (ticks * 10), 1),
                'qemu_udp_echo_memory_mib': 256 if disk else 128,
                'qemu_udp_echo_vcpus': qemu_test.DEFAULT_SMP,
            }
        lease = command('dhcp', 'dhcp: LEASED ip=10.0.2.15', 40)
        if b'dhcp: LEASED' not in lease:
            raise RuntimeError('DHCP renewal did not lease from slirp: ' + repr(lease))
        reply = command('ping 10.0.2.2', ' ms\r\n', 40)
        if b'ping: reply from 10.0.2.2' not in reply:
            raise RuntimeError('ping reply missing: ' + repr(reply))
        again = command('ifconfig', 'link=up\r\n')
        mac = re.search(rb'net: mac=([0-9a-f:]{17})', again)
        counts = re.search(rb'rx=(\d+) tx=(\d+)', again)
        if not mac or mac.group(1) != b'52:54:00:12:34:56':
            raise RuntimeError('device MAC not read from virtio config: ' + repr(again))
        if not counts or int(counts.group(1)) < 1 or int(counts.group(2)) < 1:
            raise RuntimeError('traffic counters did not advance: ' + repr(again))
        command('ping 10.0.2.2', 'ping: reply from 10.0.2.2', 40)
        datagram = command('udp 10.0.2.2 %d hello' % UDP_PORT, 'udp: reply from 10.0.2.2:%d "ACK:hello"' % UDP_PORT, 40)
        if b'udp: reply' not in datagram:
            raise RuntimeError('UDP round trip missing: ' + repr(datagram))
        # A lease can be acquired entirely through already-completed queue
        # entries. Require real interrupt evidence after delayed RX instead
        # of assuming that startup must already have blocked for an IRQ.
        interrupts = command('ifconfig', 'link=up\r\n')
        irq = re.search(rb'irq=(\d+)', interrupts)
        if b'[NET] interrupt-driven' not in output or not irq or int(irq.group(1)) < 1:
            raise RuntimeError('driver never observed an interrupt wakeup after delayed UDP RX: ' + repr(interrupts))
        session = command('tcp 10.0.2.2 %d hello' % TCP_PORT, 'tcp: reply from 10.0.2.2:%d "ACK:hello"' % TCP_PORT, 40)
        if b'tcp: reply' not in session:
            raise RuntimeError('TCP round trip missing: ' + repr(session))
        command('conns', 'conns: 0 active', 20)
        netinfo = command('cat /net/info', 'dhcp=leased', 30)
        if b'state=up' not in netinfo or b'ip=10.0.2.15' not in netinfo:
            raise RuntimeError('/net/info projection missing lease: ' + repr(netinfo))
        opened = command('open 10.0.2.2 %d' % TCP_PORT, 'state=established', 60)
        match = re.search(rb'handle=(\d+)', opened)
        if not match:
            raise RuntimeError('connection object was not created: ' + repr(opened))
        handle = int(match.group(1))
        sent = command('send %d hello' % handle, 'sent=5', 40)
        if b'sent=5' not in sent:
            raise RuntimeError('connection send did not report progress: ' + repr(sent))
        received = command('recv %d' % handle, '"ACK:hello" state=', 40)
        if b'"ACK:hello"' not in received:
            raise RuntimeError('connection receive lost the echo: ' + repr(received))
        listed = command('cat /net/connections', 'peer=10.0.2.2:%d' % TCP_PORT, 30)
        if b'conn handle=%d' % handle not in listed:
            raise RuntimeError('/net/connections did not list the object: ' + repr(listed))
        active = command('conns', 'handle=%d' % handle, 30)
        if b'conns: 1 active' not in active or b'recv=9' not in active:
            raise RuntimeError('connection listing did not report traffic: ' + repr(active))
        closed = command('close %d' % handle, 'state=closed', 30)
        if b'state=closed' not in closed:
            raise RuntimeError('connection close did not complete: ' + repr(closed))
        command('conns', 'conns: 0 active', 30)
        shutdown()
        # 中断亲和：IOAPIC 投递的设备中断必须落在该 GSI 亲和到的核上。多核
        # 时 PCI PIRQ 全部指向 AP，所以这里能证明中断真的搬离了 BSP，而不只
        # 是 RTE 被写成了目标值。
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            at = output.find(b'[IRQ] ioapic irq')
            if at >= 0 and b'\n' in output[at:]:
                break
            try:
                output.extend(chunks.get(timeout=.1))
            except queue.Empty:
                continue
        line = re.search(rb'\[IRQ\] device line=0x0*([0-9a-f]+)', output)
        routes = {int(g, 16): int(c, 16) for g, c in re.findall(
            rb'\[IRQ\] affinity gsi=0x0*([0-9a-f]+) cpu=0x0*([0-9a-f]+)', output)}
        counts = re.search(rb'^\[IRQ\] ioapic irq((?: cpu=0x0*[0-9a-f]+ count=0x0*[0-9a-f]+)+)\r?$', output, re.M)
        if not line or not counts:
            raise RuntimeError('interrupt affinity evidence missing\n' + output[-2500:].decode(errors='replace'))
        gsi = int(line.group(1), 16)
        owners = {int(c, 16) for c, n in re.findall(rb'cpu=0x0*([0-9a-f]+) count=0x0*([0-9a-f]+)', counts.group(1)) if int(n, 16)}
        target = routes.get(gsi, 0)
        if target not in owners:
            raise RuntimeError('IOAPIC interrupts for GSI %d did not land on CPU %d: %r' % (gsi, target, owners))
        if smp > 1 and target == 0:
            raise RuntimeError('multi-vCPU boot kept device interrupts on the BSP: GSI %d' % gsi)
        print('NETWORK QEMU PASS (%s: IOAPIC INTx, DHCP, ARP, ICMP, UDP, TCP and connection objects over slirp)' % label, flush=True)
    finally:
        stop.set()
        for server in servers:
            server.join(timeout=1)
        if process.poll() is None:
            process.kill()
            process.wait(timeout=5)
        while not chunks.empty():
            output.extend(chunks.get())
        log = 'qemu-net-echo-bench' if benchmark else 'qemu-net'
        if disk:
            log += '-disk'
        if smp != qemu_test.DEFAULT_SMP:
            log += f'-smp{smp}'
        (ROOT / 'build' / (log + '.log')).write_bytes(output)


if __name__ == '__main__':
    import argparse
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--disk', action='store_true', help='boot the storage image alongside the network device')
    parser.add_argument('--benchmark', action='store_true', help='measure guest UDP echo using a loopback peer')
    parser.add_argument('--cpus', type=int, choices=range(1,9), default=qemu_test.DEFAULT_SMP,
                        help='number of QEMU vCPUs')
    args = parser.parse_args()
    metrics = main(disk=args.disk, benchmark=args.benchmark, smp=args.cpus)
    if metrics is not None:
        import json
        print(json.dumps(metrics, sort_keys=True))
