"""Persistence over real virtio OUT/FLUSH, reboots, interrupted commits and EIO."""
import hashlib
import json
from pathlib import Path
import queue
import re
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
import qemu_test
from poll_deadline import PollDeadline
ROOT = qemu_test.ROOT
sys.path.insert(0, str(ROOT / 'tools/package'))
import mkfat
from mkreadfs import create as create_readfs


class VM:
    def __init__(self, disk, name, extra=(), debug=None, stop_on_error=False, iommu=False, writable=True, memory=256, iommu_options=None, legacy=False, cpu=None, smp=1, net=False, *, host_timing=False, esp=None):
        print('Persistence VM: '+name,flush=True)
        # None inherits the shared profile. Explicit multi-CPU rows require it
        # to be the guest topology, including when the runner is deterministic.
        self.required_smp = smp if smp is not None and smp > 1 else None
        shutil.copyfile(qemu_test.VARS_SRC, ROOT/'build/OVMF_VARS.fd')
        args = qemu_test.command(memory=memory,disk=disk,writable=writable,iommu=iommu,
                                 cpu=cpu or qemu_test.DEFAULT_CPU,
                                 smp=qemu_test.DEFAULT_SMP if smp is None else smp,
                                 require_smp=self.required_smp is not None, host_timing=host_timing, esp=esp,
                                 modern=iommu and not legacy)
        if net:
            index = args.index('-net')
            assert args[index + 1] == 'none'
            args[index:index + 2] = ['-netdev', 'user,id=net0']
            args += ['-device', 'virtio-net-pci,netdev=net0,disable-modern=on,disable-legacy=off,addr=0x6']
        if iommu_options:
            args[args.index(next(x for x in args if x.startswith('intel-iommu,')))]=iommu_options
        if debug:
            index = args.index('if=none,id=sf-storage,format=raw,readonly=off,file='+str(disk))
            args[index] = 'if=none,id=sf-storage,format=raw,file=blkdebug:build/'+debug+':build/'+disk.name
        if stop_on_error:
            args[args.index(next(x for x in args if x.startswith('virtio-blk-pci,')))] += ',werror=stop'
            with socket.socket() as port:
                port.bind(('127.0.0.1',0))
                self.port = port.getsockname()[1]
            args += ['-qmp',f'tcp:127.0.0.1:{self.port},server=on,wait=off']
        args += list(extra)
        self.process = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0, cwd=ROOT)
        self.queue = queue.Queue()
        self.output = bytearray()
        self.name = name
        def read():
            while data := self.process.stdout.read(1):
                self.queue.put(data)
        threading.Thread(target=read, daemon=True).start()
        self.qmp = None
        if stop_on_error:
            until = time.monotonic()+5
            while True:
                try:
                    self.qmp = socket.create_connection(('127.0.0.1',self.port),timeout=2).makefile('rwb',buffering=0)
                    break
                except OSError:
                    if time.monotonic()>until:
                        self.close(False)
                        raise
                    time.sleep(.05)
            json.loads(self.qmp.readline())
            self.query('qmp_capabilities')

    def query(self, name):
        self.qmp.write((json.dumps({'execute':name})+'\n').encode())
        while True:
            message = json.loads(self.qmp.readline())
            if 'error' in message:
                raise RuntimeError(message)
            if 'return' in message:
                return message['return']

    def _raise_guest_failure(self, offset, deadline, wall_end):
        # The serial reader queues individual bytes. Complete just the first
        # failure line, never restart expect's deadline or drain later lines.
        until = min(wall_end, time.monotonic() + .5)
        # Only this adjacent, canonical signed int32 line may be surfaced.
        before = bytes(self.output[max(0, offset - 33):offset])
        meta = re.search(rb'(?:^|[\r\n])(thread probe: exit=(0|-?[1-9][0-9]{0,9}))(?:\r\n|[\r\n])\Z', before)
        previous = meta[1] if meta and -(1 << 31) <= int(meta[2]) < (1 << 31) else b''
        limit = 240 - len(previous)
        while True:
            raw = bytes(self.output[offset:offset + limit])
            line = raw.partition(b'\r')[0].partition(b'\n')[0]
            if len(line) < len(raw):
                note = ''
                break
            if len(raw) == limit:
                note = ' [byte limit]'
                break
            left = until - time.monotonic()
            if left <= 0 or deadline.expired():
                note = ' [no line ending]'
                break
            try:
                self.output.extend(self.queue.get(timeout=min(.05, left)))
            except queue.Empty:
                pass
        # repr escapes terminal controls and embedded non-printable bytes.
        extra = ' (preceding: '+previous.decode('ascii')+')' if previous else ''
        raise RuntimeError(f'{self.name}: guest failure: {line!r}{note}{extra}')

    def expect(self, text, start=0, timeout=45):
        wall_end = time.monotonic() + timeout
        deadline = PollDeadline(timeout)
        markers = (b'[FAIL]', b'[PANIC]', b'[EFISTUB] rejected')
        overlap = max(map(len, markers)) - 1
        wanted = text.encode()
        scan = 0
        while True:
            first = min((p for m in markers if (p := self.output.find(m, scan)) >= 0), default=-1)
            if first >= 0:
                self._raise_guest_failure(first, deadline, wall_end)
            if self.output.find(wanted, start) >= 0:
                return
            scan = max(0, len(self.output) - overlap)
            if deadline.expired() or (self.process.poll() is not None and self.queue.empty()):
                raise RuntimeError(self.name+': missing '+text+'\n'+self.output[-2500:].decode(errors='replace'))
            try:
                self.output.extend(self.queue.get(timeout=.1))
            except queue.Empty:
                continue

    def send(self, command):
        start = len(self.output)
        for b in command.encode()+b'\n':
            self.process.stdin.write(bytes([b]))
            self.process.stdin.flush()
            time.sleep(.004)
        return start

    def command(self, command, marker):
        self.expect(marker, self.send(command))

    def boot(self, marker='PERSIST READY'):
        self.expect('BOOT TESTS PASSED')
        if self.required_smp is not None:
            expected = f'SMP: cpus={self.required_smp}'
            if expected.encode() not in self.output.splitlines():
                raise RuntimeError(self.name+': missing guest topology '+expected)
        if (ROOT/'build'/'abi_corpus.h').exists():
            corpus=json.loads((ROOT/'abi'/'corpus'/'index.json').read_text(encoding='utf-8'))
            self.expect('ABI CORPUS PASSED entries='+str(len(corpus['entries'])))
        if marker.encode() not in self.output:
            raise RuntimeError(self.name+': missing boot status '+marker)

    def close(self, graceful=True):
        try:
            if self.process.poll() is None:
                if graceful:
                    self.command('shutdown','SHUTDOWN OK')
                    if self.process.wait(timeout=10)!=1:
                        raise RuntimeError('Unexpected shutdown status')
                else:
                    self.process.kill()
                    self.process.wait(timeout=5)
        finally:
            if self.process.poll() is None:
                self.process.kill()
                self.process.wait(timeout=5)
            while not self.queue.empty():
                self.output.extend(self.queue.get())
            (ROOT/'build'/('qemu-persist-'+self.name+'.log')).write_bytes(self.output)
            if self.qmp:
                self.qmp.close()


def unknown_completion(vm):
    """An authenticated uncertain commit retains Root admission and DIRTY."""
    vm.command('persist','persist: UNAVAILABLE code=20')
    vm.command('persist-quiescent','persist: preflight refused code=20')
    vm.command('run hello.sfk','sfexec: failed code=20')
    vm.command('unmount /disk','disk: unmount refused')
    print('ROOT UNKNOWN COMPLETION PRESERVED: '+vm.name,flush=True)


CORE_RESOURCES = ('/etc/readme.txt', '/modules/disk-echo.sfmod',
                  '/bin/diskhello.sfk', '/bin/pieprobe.sfk')


def resource_files(data, paths=None):
    """Read the FAT32 resource volume only. Missing required files fail the fixture."""
    files, _ = mkfat.parse_volume(mkfat.disk_volume(data, 0))
    if paths is None:
        return files
    return {path: files[path] for path in paths}


def generation(disk):
    manifest = mkfat.read_manifest(mkfat.disk_volume(disk.read_bytes(), 1))
    assert manifest, 'missing FAT32 persist manifest'
    return manifest[0]


def snapshot(data):
    manifest = mkfat.read_manifest(mkfat.disk_volume(data, 1))
    assert manifest, 'missing FAT32 persist manifest'
    generation, files = manifest
    return generation, 0, files


def candidate_min_reads(image):
    """Count a boot sector, root, boot directory, manifest and all listed payloads."""
    _, _, files = snapshot(image)
    return 4 + sum((len(data) + 511) // 512 for data in files.values())


def rewrite(data, changes):
    """Rebuild the persist volume with repaired hashes, preserving generation."""
    data = bytes(data)
    generation, _, files = snapshot(data)
    for name, content in changes.items():
        assert len(content) <= 16384
        files[name] = content
    volume = mkfat.build_volume(mkfat.VOLUME_SECTORS, files, generation=generation)
    return data[:mkfat.VOLUME_BYTES] + volume


def replace_base(data, changes):
    """Rebuild the resource volume; leave the persist volume intact."""
    data = bytes(data)
    files, dirs = mkfat.parse_volume(mkfat.disk_volume(data, 0))
    files.update(changes)
    return mkfat.build_volume(mkfat.VOLUME_SECTORS, files, dirs) + mkfat.disk_volume(data, 1)


def persist_first_sector(image, member):
    """返回 /persist 卷内文件第一个数据簇对应的整盘绝对扇区。"""
    data = image.read_bytes()
    volume = mkfat.disk_volume(data, 1)
    g = mkfat._geometry_from_volume(volume)
    parts = [part for part in member.strip('/').split('/') if part]
    cluster = g['root']
    for name in parts[:-1]:
        found = None
        for entry, attr, first, _ in mkfat._entries(volume, g, cluster):
            if entry == name and attr & mkfat.ATTR_DIR:
                found = first
                break
        assert found is not None, 'missing directory component ' + name
        cluster = found
    for entry, attr, first, _ in mkfat._entries(volume, g, cluster):
        if entry == parts[-1] and not (attr & mkfat.ATTR_DIR):
            assert first >= 2, 'empty file has no data sector: ' + member
            return mkfat.VOLUME_SECTORS + g['first_data'] + (first - 2) * g['spc']
    raise AssertionError('missing persist file ' + member)


def version_policy(machine,disk,committed):
    disk.write_bytes(committed)
    vm = machine('version-reject')
    try:
        vm.boot('PERSIST READY generation=')
        vm.command('persist','update: confirmed-version=0.2.0 policy=monotonic')
        vm.command('install /disk/bin/diskhello.sfk','install: failed code=21')
        vm.command('install /disk/bin/diskupdate.sfk','install: UNCHANGED')
        vm.command('persist','persist: ACTIVE generation=')
    finally:
        vm.close()
    assert disk.read_bytes()==committed, 'Rejected or identical install wrote the disk'
    vm = machine('version-confirm')
    try:
        vm.boot()
        vm.command('install /disk/bin/diskfault.sfk','install: COMMITTED')
        vm.command('run installed','sfexec: failed code=114')
        vm.command('persist','update: confirmed-version=0.2.0 policy=monotonic')
        vm.command('install /disk/bin/disknext.sfk','install: COMMITTED')
        vm.command('run installed','sfexec: exit 0')
        vm.command('persist','update: confirmed-version=0.3.0 policy=monotonic')
        vm.command('install /disk/bin/disknext.sfk','install: UNCHANGED')
        vm.command('install /disk/bin/diskupdate.sfk','install: failed code=21')
        vm.command('install /disk/bin/diskfault.sfk','install: failed code=21')
        vm.command('cat /persist/notes','durable-note')
    finally:
        vm.close()
    assert generation(disk)>=8
    confirmed = disk.read_bytes()
    vm = machine('version-reboot')
    try:
        vm.boot('PERSIST READY generation=')
        vm.command('persist','update: confirmed-version=0.3.0 policy=monotonic')
        vm.command('run installed','sfexec: exit 0')
        vm.command('install /disk/bin/diskupdate.sfk','install: failed code=21')
    finally:
        vm.close()
    assert disk.read_bytes()==confirmed
    malformed = replace_base(committed,{
        '/bin/'+name+'.sfk':(ROOT/'build'/('version-'+label+'.sfk')).read_bytes()
        for name,label in [('diskfault','short'),('diskexit','leading'),('diskspin','overflow'),('disknext','suffix')]})
    disk.write_bytes(malformed)
    vm = machine('version-signed-malformed')
    try:
        vm.boot()
        for name in ['diskfault','diskexit','diskspin','disknext']:
            vm.command('install /disk/bin/'+name+'.sfk','install: failed code=3')
        vm.command('persist','update: confirmed-version=0.2.0 policy=monotonic')
    finally:
        vm.close()
    assert disk.read_bytes()==malformed
    # Old implementations could stage these records. Recheck at actual launch,
    # after TRYING is durable, and roll back without executing the candidate.
    for name,base,package,code in [
        ('downgrade',committed,(ROOT/'build/diskhello.sfk').read_bytes(),21),
        ('same-version',confirmed,(ROOT/'build/diskfault.sfk').read_bytes(),21),
        ('malformed',committed,(ROOT/'build/version-suffix.sfk').read_bytes(),3)]:
        _,_,files = snapshot(base)
        selector = bytearray(files['/boot/current'])
        slot = ord('a') if selector[9]==ord('b') else ord('b')
        selector[8]=1;selector[10]=slot
        selector[64:96]=hashlib.sha256(package).digest()
        disk.write_bytes(rewrite(base,{'/boot/current':selector,'/slots/'+chr(slot)+'.sfk':package}))
        vm = machine('version-pending-'+name)
        try:
            vm.boot()
            start = vm.send('run installed')
            vm.expect('sfexec: failed code='+str(code),start)
            assert b'update: ROLLED BACK' in vm.output[start:]
            assert b'Hello from diskhello.sfk!' not in vm.output[start:]
            assert b'update: CONFIRMED' not in vm.output[start:]
            vm.command('persist','update: confirmed-version='+('0.3.0' if name=='same-version' else '0.2.0')+' policy=monotonic')
            vm.command('run installed','sfexec: exit 0')
        finally:
            vm.close()
    disk.write_bytes(committed)


def update_health(machine,disk,pristine,committed):
    disk.write_bytes(pristine)
    vm = machine('update-first-failure')
    try:
        vm.boot()
        vm.command('install /disk/bin/diskfault.sfk','install: COMMITTED')
        vm.command('run installed','sfexec: failed code=114')
        assert b'update: ROLLED BACK' in vm.output
        vm.command('persist','update: STABLE good=- candidate=-')
        vm.command('run installed','sfexec: failed code=16')
        vm.command('install /disk/bin/diskhello.sfk','install: COMMITTED')
        vm.command('run installed','sfexec: exit 0')
    finally:
        vm.close()
    disk.write_bytes(committed)
    vm = machine('update-health-failures')
    try:
        vm.boot()
        vm.command('install /disk/bin/diskother.sfk','install: failed code=6')
        for name,code in [('diskfault',114),('diskexit',42),('diskspin',9)]:
            vm.command('install /disk/bin/'+name+'.sfk','install: COMMITTED')
            vm.command('install /disk/bin/diskhello.sfk','install: failed code=7')
            start = vm.send('run installed')
            vm.expect('sfexec: failed code='+str(code),start)
            assert b'update: ROLLED BACK' in vm.output[start:]
            vm.command('persist','update: STABLE good=b candidate=-')
            vm.command('persist','update: confirmed-version=0.2.0 policy=monotonic')
            vm.command('run installed','sfexec: exit 0')
        vm.command('cat /persist/notes','durable-note')
    finally:
        vm.close()
    assert generation(disk)>=8
    # A pending update survives a reboot, but an attempted, unconfirmed update
    # never retries automatically after a process interruption.
    disk.write_bytes(committed)
    vm = machine('update-pending-stage')
    try:
        vm.boot()
        vm.command('install /disk/bin/diskspin.sfk','install: COMMITTED')
    finally:
        vm.close()
    pending = disk.read_bytes()
    conf = ROOT/'build/update-begin-eio.conf'
    sector = persist_first_sector(disk, '/boot/current')
    conf.write_text('[inject-error]\nevent = "write_aio"\nsector = "%d"\nerrno = "5"\nonce = "on"\n' % sector)
    vm = machine('update-begin-error',debug=conf.name)
    try:
        vm.boot('PERSIST READY generation=')
        start = vm.send('run installed')
        vm.expect('sfexec: failed code=20',start)
        assert b'update: TRIAL started' not in vm.output[start:]
        assert b'update: CONFIRMED' not in vm.output[start:]
        unknown_completion(vm)
    finally:
        vm.close()
    vm = machine('update-begin-recovery')
    try:
        vm.boot('PERSIST READY generation=')
        vm.command('persist','update: PENDING good=b candidate=a')
    finally:
        vm.close()
    vm = machine('update-interrupted-trial')
    try:
        vm.boot('PERSIST READY generation=')
        vm.command('persist','update: PENDING good=b candidate=a')
        vm.expect('update: TRIAL started',vm.send('run /installed.sfk'))
    finally:
        vm.close(False)
    assert generation(disk)>=8
    conf = ROOT/'build/update-recovery-eio.conf'
    sector = persist_first_sector(disk, '/boot/current')
    conf.write_text('[inject-error]\nevent = "write_aio"\nsector = "%d"\nerrno = "5"\nonce = "on"\n' % sector)
    vm = machine('update-recovery-error',debug=conf.name)
    try:
        vm.boot('PERSIST UNAVAILABLE code=20')
        vm.command('run installed','sfexec: failed code=20')
        unknown_completion(vm)
    finally:
        vm.close()
    vm = machine('update-trial-recovery')
    try:
        vm.boot('PERSIST READY generation=')
        assert b'update: RECOVERED interrupted trial' in vm.output
        vm.command('persist','update: STABLE good=b candidate=-')
        vm.command('run installed','sfexec: exit 0')
        vm.command('cat /persist/notes','durable-note')
    finally:
        vm.close()
    # A different, correctly signed package cannot replace the staged digest.
    disk.write_bytes(rewrite(pending,{'/slots/a.sfk':(ROOT/'build/diskfault.sfk').read_bytes()}))
    vm = machine('update-substituted-candidate')
    try:
        vm.boot()
        vm.command('run installed','sfexec: failed code=4')
        assert b'update: ROLLED BACK' in vm.output
        vm.command('run installed','sfexec: exit 0')
    finally:
        vm.close()
    # Successful execution alone must not acknowledge a failed health commit.
    disk.write_bytes(committed)
    vm = machine('update-confirm-stage')
    try:
        vm.boot()
        vm.command('install /disk/bin/disknext.sfk','install: COMMITTED')
    finally:
        vm.close()
    # A sector fault cannot isolate the health-confirm commit: the trial begin
    # and the confirm both rewrite the selector and the manifest at the same
    # sectors, so an injected error necessarily stops the trial before the
    # candidate runs. The confirm-only refusal is covered by the unknown
    # diagnostic in qemu_persist_fence_test.
    conf = ROOT/'build/update-confirm-eio.conf'
    sector = persist_first_sector(disk, '/boot/gen')
    conf.write_text('[inject-error]\nevent = "write_aio"\nsector = "%d"\nerrno = "5"\nonce = "on"\n' % sector)
    vm = machine('update-confirm-error',debug=conf.name)
    try:
        vm.boot('PERSIST READY generation=')
        start = vm.send('run installed')
        vm.expect('sfexec: failed code=20',start)
        assert b'update: TRIAL started' not in vm.output[start:]
        assert b'Hello from diskhello.sfk!' not in vm.output[start:]
        assert b'update: CONFIRMED' not in vm.output[start:]
        assert b'sfexec: exit 0' not in vm.output[start:]
        unknown_completion(vm)
    finally:
        vm.close()
    # The selector reached the disk without a matching manifest, so the next
    # mount must fail closed instead of exposing a half-written selection.
    vm = machine('update-confirm-recovery')
    try:
        vm.boot('PERSIST UNAVAILABLE code=3')
        vm.command('cat /persist/notes','cat: error')
    finally:
        vm.close()
    # Compatibility with the original authenticated, single-byte selector.
    disk.write_bytes(rewrite(committed,{'/boot/current':b'b'}))
    vm = machine('update-legacy-selector')
    try:
        vm.boot()
        vm.command('run installed','sfexec: exit 0')
        vm.command('install /disk/bin/disknext.sfk','install: COMMITTED')
        vm.command('run installed','sfexec: exit 0')
        vm.command('persist','update: STABLE good=a candidate=-')
    finally:
        vm.close()
    assert snapshot(disk.read_bytes())[2]['/boot/current'].startswith(b'SFUPD1\0\0')
    _,_,files = snapshot(committed)
    selector = bytearray(files['/boot/current']);selector[11] = 1
    disk.write_bytes(rewrite(committed,{'/boot/current':selector}))
    vm = machine('update-invalid-state')
    try:
        vm.boot('PERSIST UNAVAILABLE code=3')
        vm.command('run installed','sfexec: failed code=10')
        vm.command('persist','persist: UNAVAILABLE')
    finally:
        vm.close()


def run(iommu=False):
    disk = ROOT/'build/persist-test.img'
    pristine = (ROOT/'build/persistent.img').read_bytes()
    disk.write_bytes(pristine)
    def machine(name,**kwargs):
        return VM(disk,('iommu-' if iommu else '')+name,iommu=iommu,**kwargs)
    vm = machine('write')
    try:
        vm.boot()
        vm.command('run installed','sfexec: failed code=16')
        vm.command('write /persist/notes durable-note','write: OK')
        vm.command('write /persist/untracked forbidden','write: error')
        vm.command('cat /persist/notes','durable-note')
        vm.command('install /disk/modules/disk-echo.sfmod','install: failed code=6')
        vm.command('install /disk/bin/diskhello.sfk','install: COMMITTED')
        vm.command('persist','update: PENDING good=- candidate=a')
        vm.command('install /disk/bin/diskhello.sfk','install: failed code=7')
        vm.command('run installed','sfexec: exit 0')
        assert b'update: CONFIRMED' in vm.output
        vm.command('install /disk/bin/diskupdate.sfk','install: COMMITTED')
        vm.command('run /installed.sfk','sfexec: exit 0')
        vm.command('persist','persist: ACTIVE generation=')
        vm.command('persist','update: STABLE good=b candidate=-')
        vm.command('unmount /disk','disk: UNMOUNTED')
        vm.command('stop disk','disk: STOPPED')
        vm.command('start disk','disk: ACTIVE')
        vm.command('mount /disk','disk: MOUNTED')
        vm.command('cat /persist/notes','durable-note')
    finally:
        vm.close()
    assert generation(disk)>=8
    committed = disk.read_bytes()
    vm = machine('reboot')
    try:
        vm.boot('PERSIST READY generation=')
        vm.command('cat /persist/notes','durable-note')
        vm.command('run installed','sfexec: exit 0')
        assert b'Hello from diskhello.sfk!' in vm.output
    finally:
        vm.close()
    assert disk.read_bytes()==committed, 'Read-only reboot changed disk'
    assert committed[:mkfat.VOLUME_BYTES]==pristine[:mkfat.VOLUME_BYTES], 'Writes escaped the persist volume'
    # Repair storage hashes after tampering with the active package signature.
    # The volume is structurally valid, but each launch must still authenticate.
    _,_,files = snapshot(committed)
    package = bytearray(files['/slots/b.sfk']);package[-1] ^= 1
    selector = bytearray(files['/boot/current'])
    selector[32:64] = hashlib.sha256(package).digest()
    disk.write_bytes(rewrite(committed,{'/slots/b.sfk':package,'/boot/current':selector}))
    vm = machine('untrusted-slot')
    try:
        vm.boot('PERSIST READY generation=')
        vm.command('run installed','sfexec: failed code=4')
        vm.command('run hello.sfk','sfexec: exit 0')
    finally:
        vm.close()
    # Real backend error at the commit-record write. The guest must not ACK it.
    disk.write_bytes(committed)
    conf = ROOT/'build/persist-eio.conf'
    sector = persist_first_sector(disk, '/boot/gen')
    conf.write_text('[inject-error]\nevent = "write_aio"\nsector = "%d"\nerrno = "5"\nonce = "on"\n' % sector)
    vm = machine('write-error',debug=conf.name)
    try:
        vm.boot()
        vm.command('write /persist/notes forbidden-new','write: error')
        unknown_completion(vm)
        assert b'write: OK' not in vm.output
    finally:
        vm.close()
    # Process interruption at a data write: FAT32 has no second bank, so the
    # new data can land before the manifest flush and leave the volume without
    # a matching manifest. The next mount must fail closed instead of exposing
    # partially committed contents; later cases reset the disk to a known image.
    disk.write_bytes(committed)
    disk.write_bytes(committed)
    conf.write_text('[inject-error]\nevent = "flush_to_disk"\niotype = "flush"\nerrno = "5"\nonce = "on"\n')
    vm = machine('flush-error',debug=conf.name)
    try:
        vm.boot()
        vm.command('write /persist/notes flush-error!','write: error')
        unknown_completion(vm)
    finally:
        vm.close()
    vm = machine('error-recovery')
    try:
        vm.boot('PERSIST UNAVAILABLE code=3')
        vm.command('cat /persist/notes','cat: error')
    finally:
        vm.close()
    assert (ROOT/'build/persistent.img').read_bytes()==pristine
    update_health(machine,disk,pristine,committed)
    version_policy(machine,disk,committed)
    assert (ROOT/'build/persistent.img').read_bytes()==pristine
    assert disk.read_bytes()[:mkfat.VOLUME_BYTES]==pristine[:mkfat.VOLUME_BYTES]
    print('PERSIST QEMU PASS: durable file, trial confirmation, fault/nonzero/timeout rollback, interrupted trial, identity/digest/signature/version, idempotent reinstall, pending policy recheck, legacy selector, invalid state, write/flush/health EIO and interrupted commit',flush=True)


if __name__=='__main__':
    import argparse
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--iommu',action='store_true')
    run(parser.parse_args().iommu)
