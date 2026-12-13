"""S1 workload skeleton: login, terminal entry, editor save, product run and TCP."""
import shutil
import socket
import threading

from qemu_persist_test import VM, ROOT

TCP_PORT = 56003
PRISTINE = ROOT / 'build/storage-rw.img'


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


def run():
    if not PRISTINE.exists():
        raise RuntimeError('missing ' + str(PRISTINE))
    disk = ROOT / 'build/workload.img'
    shutil.copyfile(PRISTINE, disk)
    empty = disk.read_bytes()
    stop = threading.Event()
    server = threading.Thread(target=tcp_echo_server, args=(stop,), daemon=True)
    server.start()
    vm = VM(disk, 'workload', net=True)
    try:
        vm.expect('BOOT TESTS PASSED')
        vm.expect('SpiritFoxOS ready')
        vm.expect('net: READY')
        vm.command('logout', 'logout: session 1 closed')
        vm.command('login root fox-root', 'login: root uid=0 gid=0')
        # 终端入口是串口控制台；本步先把登录后的 shell 作为会话前端。
        vm.expect('mkfs: OK', vm.send('mkfs /disk'), timeout=120)
        start = vm.send('runw /disk sf-edit.sfk notes.txt hello-workload')
        vm.expect('EDIT: saved bytes=14', start)
        vm.expect('sfexec: exit 0', start)
        start = vm.send('runw /disk sf-edit.sfk --append notes.txt -round2')
        vm.expect('EDIT: saved bytes=7', start)
        start = vm.send('cat /disk/notes.txt')
        vm.expect('hello-workload-round2', start)
        start = vm.send('runat /disk sf-files.sfk')
        vm.expect('FILES: notes.txt type=5 size=21', start)
        vm.expect('FILES: total=2', start)
        vm.expect('sfexec: exit 0', start)
        start = vm.send('run hello.sfk')
        vm.expect('Hello from hello.sfk!', start)
        start = vm.send('tcp 10.0.2.2 %d workload' % TCP_PORT)
        vm.expect('tcp: reply from 10.0.2.2:%d "ACK:workload"' % TCP_PORT, start)
    finally:
        stop.set()
        server.join(timeout=1)
        vm.close()
    data = disk.read_bytes()
    assert data != empty, 'workload edits did not reach the volume'
    assert b'hello-workload-round2' in data, 'appended edit missing from volume'
    print('WORKLOAD QEMU PASS: authenticated login, writable editor save/append, '
          'file-manager listing, bundled product run, TCP host round trip', flush=True)


if __name__ == '__main__':
    run()
