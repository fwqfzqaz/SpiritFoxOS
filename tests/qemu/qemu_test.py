"""Real UEFI/ring-3 end-to-end tests. Only this workspace's VM is controlled.

The default QEMU profile models a contemporary x86_64 machine: q35/UEFI,
multiple CPUs and the ``max`` CPU model. Storage uses the legacy virtio
transport unless VT-d is enabled, because the kernel only exposes the modern
(virtio 1.0) BAR to isolated drivers. Override with ``--cpu``/``--smp`` when
reproducing older configurations.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import queue
import shutil
import struct
import subprocess
import sys
import threading
import time

from poll_deadline import PollDeadline

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools/package'))

# QEMU's vvfat driver creates temporary files through the host temp directory.
# Keep them inside the workspace so a read-only /var/tmp cannot break boot.
(ROOT / '.cache').mkdir(exist_ok=True)
os.environ['TMPDIR'] = os.environ['TEMP'] = os.environ['TMP'] = str(ROOT / '.cache')

# Contemporary hardware baseline. CI still runs on TCG; tests that need the old
# profile pass explicit overrides instead of duplicating the command line.
DEFAULT_CPU = 'max'
DEFAULT_SMP = 2

OVMF_LAYOUTS = (
    ('OVMF_CODE.4m.fd', 'OVMF_VARS.4m.fd'),
    ('OVMF_CODE_4M.fd', 'OVMF_VARS_4M.fd'),
    ('OVMF_CODE.fd', 'OVMF_VARS.fd'),
)


def discover_runtime():
    """Locate QEMU and OVMF, returning ``(qemu, code, vars)``."""
    if os.name == 'nt':
        return (str(ROOT / '.tools/qemu/qemu-system-x86_64.exe'),
                ROOT / '.tools/qemu/share/edk2-x86_64-code.fd',
                ROOT / '.tools/qemu/share/edk2-i386-vars.fd')
    qemu = shutil.which('qemu-system-x86_64')
    # OVMF naming differs across distributions: Arch uses OVMF_CODE.4m.fd,
    # Debian/Ubuntu use OVMF_CODE_4M.fd, and older packages use OVMF_CODE.fd.
    for base in ('/usr/share/ovmf/x64', '/usr/share/OVMF', '/usr/share/edk2/x64'):
        for code_name, vars_name in OVMF_LAYOUTS:
            code, vars_ = Path(base) / code_name, Path(base) / vars_name
            if code.exists() and vars_.exists():
                return qemu, code, vars_
    return qemu, None, None


QEMU, FIRMWARE, VARS_SRC = discover_runtime()


def storage_device(model, logical_block_size=0, modern=False):
    """Return the ``-device`` arguments for the requested storage controller."""
    lbs = ''
    if logical_block_size:
        lbs = ',logical_block_size={0},physical_block_size={0}'.format(logical_block_size)
    if model == 'ahci':
        return ['-device', 'ich9-ahci,id=hwa',
                '-device', 'ide-hd,drive=sf-storage,bus=hwa.0,unit=0,rotation_rate=1' + lbs]
    if model == 'nvme':
        return ['-device', 'nvme,drive=sf-storage,serial=spiritfox' + lbs]
    # 非隔离路径只能走 legacy virtio；modern BAR 仅在 VT-d 隔离驱动时可访问，
    # 因此是否启用 modern 由调用方根据隔离状态显式决定。
    if modern:
        flags = 'disable-modern=off,disable-legacy=on,iommu_platform=on'
    else:
        flags = 'disable-modern=on,disable-legacy=off'
    return ['-device', 'virtio-blk-pci,drive=sf-storage,' + flags + ',vectors=0,addr=0x5']


def deterministic_mode():
    """R8：固定种子、单 vCPU、固定时钟基准，降低 TCG 时序不确定性。"""
    return os.environ.get('SF_QEMU_DETERMINISTIC') == '1'


def command(memory=256, disk=None, writable=False, ioerror=False, iommu=False,
            model='virtio', logical_block_size=0, *, smp=DEFAULT_SMP, cpu=DEFAULT_CPU,
            modern=False, display='none', vga=None, qmp=None, debug_exit=True,
            devices=(), require_smp=False, host_timing=False, esp=None):
    """Build a QEMU command line for the shared UEFI boot image."""
    # An explicit multi-CPU matrix row cannot run on the single-vCPU profile.
    # Leave the environment untouched for the next boot in the same process.
    deterministic = deterministic_mode() and not (require_smp and smp > 1)
    if deterministic:
        smp = 1
    accel = 'tcg,thread=single' if deterministic else 'tcg'
    args = [
        str(QEMU), '-machine', 'q35', '-accel', accel, '-cpu', cpu,
        '-m', str(memory), '-smp', str(smp),
        '-drive', 'if=pflash,format=raw,readonly=on,file=' + str(FIRMWARE),
        '-drive', 'if=pflash,format=raw,file=' + str(ROOT / 'build/OVMF_VARS.fd'),
        '-drive', 'format=raw,file=fat:rw:' + str(esp or ROOT / 'build/esp'),
        '-net', 'none', '-display', display, '-serial', 'stdio',
        '-monitor', 'none', '-no-reboot',
    ]
    if deterministic:
        # A busy-loop watchdog and a delayed host socket cannot use guest
        # instruction counts as a wall clock. Keep the other controls local.
        if not host_timing:
            args += ['-icount', 'shift=0,align=off,sleep=off']
        args += ['-rtc', 'base=2026-01-01T00:00:00,clock=vm',
                 '-seed', '1']
    if vga:
        args += ['-vga', vga]
    if qmp:
        args += ['-qmp', qmp]
    args += list(devices)
    if iommu:
        args += ['-device', 'intel-iommu,intremap=off,caching-mode=on,device-iotlb=off,aw-bits=39']
    if disk:
        image = 'blkdebug:build/storage-blkdebug.conf:build/storage.img' if ioerror else str(disk)
        readonly = 'off' if writable else 'on'
        args += ['-drive', 'if=none,id=sf-storage,format=raw,readonly=' + readonly + ',file=' + image]
        args += storage_device(model, logical_block_size, modern)
    if debug_exit:
        args += ['-device', 'isa-debug-exit,iobase=0xf4,iosize=0x04']
    return args


def run(memory=256, interactive=False, storage='normal', persistent=False, iommu=False,
        cpu=DEFAULT_CPU, smp=DEFAULT_SMP):
    if not QEMU or not FIRMWARE:
        raise RuntimeError('Linux needs qemu-system-x86_64 and OVMF (ovmf package) installed')
    os.chdir(ROOT)
    os.environ['TMPDIR'] = os.environ['TEMP'] = os.environ['TMP'] = str(ROOT / '.cache')
    shutil.copyfile(VARS_SRC, ROOT / 'build/OVMF_VARS.fd')
    if persistent:
        if not interactive:
            raise ValueError('Use --interactive with --persistent')
        disk = ROOT/'build/user-persistent.img'
        if not disk.exists():
            shutil.copyfile(ROOT/'build/persistent.img', disk)
        return subprocess.call(command(memory, disk, writable=True, iommu=iommu,
                                       cpu=cpu, smp=smp, modern=iommu))
    source = ROOT / 'build/storage.img'
    disk = None if storage == 'missing' else source
    if storage == 'writable':
        # The first writable mount initializes /persist. Never attach the
        # shared read-only fixture with writes enabled.
        import mkfat
        disk = ROOT / 'build/storage-writable.img'
        shutil.copyfile(source, disk)
    elif storage in ('badheader', 'badhash', 'badsignature'):
        import mkfat
        raw = disk.read_bytes()
        if storage == 'badheader':
            # The jump opcode at byte zero is not part of the FAT32 probe.
            data = bytearray(raw)
            assert data[82:90] == b'FAT32   '
            data[82] ^= 1
        else:
            files, dirs = mkfat.parse_volume(mkfat.disk_volume(raw, 0))
            image = bytearray(files['/bin/diskhello.sfk'])
            if storage == 'badsignature':
                image[-1] ^= 1
            else:
                # Alter signed section data, leaving the container and signature intact.
                table, = struct.unpack_from('<Q', image, 40)
                offset, size = struct.unpack_from('<QQ', image, table + 8)
                assert size and offset + size <= len(image) - 104
                image[offset + size // 2] ^= 1
            files['/bin/diskhello.sfk'] = bytes(image)
            data = mkfat.build_volume(mkfat.VOLUME_SECTORS, files, dirs) + mkfat.disk_volume(raw, 1)
        disk = ROOT / ('build/storage-'+storage+'.img')
        disk.write_bytes(data)
        del raw, data
    if storage == 'ioerror':
        (ROOT / 'build/storage-blkdebug.conf').write_text('[inject-error]\nevent = "read_aio"\nerrno = "5"\n')
    protected = source if storage == 'writable' else disk
    before = hashlib.sha256(protected.read_bytes()).hexdigest() if protected else None
    if interactive:
        return subprocess.call(command(memory, disk, storage=='writable', storage=='ioerror',
                                       iommu, cpu=cpu, smp=smp, modern=iommu))
    process = subprocess.Popen(command(memory, disk, storage=='writable', storage=='ioerror',
                                       iommu, cpu=cpu, smp=smp, modern=iommu),
                               stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, bufsize=0)
    chunks = queue.Queue()
    def read():
        while True:
            data = process.stdout.read(1)
            if not data:
                break
            chunks.put(data)
    threading.Thread(target=read, daemon=True).start()
    output = bytearray()
    log = ROOT / 'build' / ('qemu-'+str(memory)+('' if storage=='normal' else '-'+storage)+('-iommu' if iommu else '')+'.log')
    def expect(text, timeout=60):
        deadline = PollDeadline(timeout)
        while text.encode() not in output:
            if deadline.expired():
                raise RuntimeError('Timed out waiting for '+text)
            if process.poll() is not None and chunks.empty():
                raise RuntimeError('QEMU exited before '+text)
            try:
                data = chunks.get(timeout=.1)
            except queue.Empty:
                continue
            output.extend(data)
            if output.endswith(b'\n'):
                line = output.splitlines()[-1].decode(errors='replace')
                print(line, flush=True)
                if '[FAIL]' in line or '[PANIC]' in line or '[EFISTUB] rejected' in line:
                    raise RuntimeError(line)
    try:
        expect('BOOT TESTS PASSED', 60)
        if (ROOT / 'build' / 'abi_corpus.h').exists():
            corpus = json.loads((ROOT / 'abi' / 'corpus' / 'index.json').read_text(encoding='utf-8'))
            expect('ABI CORPUS PASSED entries=' + str(len(corpus['entries'])))
            for entry in corpus['entries']:
                marker = entry['expect'].get('marker')
                if marker:
                    expect(marker, 10)
        expect('DEPENDENCY GENERATION TESTS PASSED')
        if iommu and b'[IOMMU] VT-d active' not in output:
            raise RuntimeError('VT-d not active')
        if iommu and storage == 'normal' and b'MMIO BUFFER TESTS PASSED' not in output:
            raise RuntimeError('MMIO syscall buffer isolation not exercised')
        if storage in ('normal', 'v2'):
            if b'STORAGE READY' not in output or b'signed disk application runs through native runtime' not in output:
                raise RuntimeError('Disk-backed module/application path not exercised')
        elif storage in ('badhash', 'badsignature'):
            if (b'STORAGE READY' not in output or b'DISK PACKAGE REJECTED app code=4' not in output
                    or b'Hello from diskhello.sfk!' in output):
                raise RuntimeError('Untrusted disk application executed or rejection missing')
        elif storage == 'writable':
            if (b'PERSIST READY generation=1' not in output.splitlines()
                    or b'[PASS] dirty transaction prevents unmount and restores admission' not in output.splitlines()):
                raise RuntimeError('Writable storage initialization or transaction check missing')
        elif b'STORAGE UNAVAILABLE' not in output:
            raise RuntimeError('Unavailable storage was not diagnosed')
        tests = [
            ('help', 'help | login'),
            ('modules', 'sf-init ACTIVE pinned'),
            ('echo', 'echo: ping'),
            ('run hello.sfk', 'sfexec: exit 0'),
            ('stop echo', 'echo: STOPPED'),
            ('start echo', 'echo: ACTIVE'),
            ('write /tmp/check persistent-in-ram', 'write: OK'),
            ('cat /tmp/check', 'persistent-in-ram'),
            ('ls /tmp', 'notes'),
            ('selftest', 'SELFTEST OK'),
            ('shutdown', 'SHUTDOWN OK'),
        ]
        if storage in ('normal', 'v2'):
            tests[-1:-1] = [
                ('cat /disk/etc/readme.txt', 'SpiritFoxOS read-only disk mounted'),
                ('run /disk/bin/diskhello.sfk', 'sfexec: exit 0'),
                ('write /disk/etc/readme.txt forbidden', 'write: error'),
                ('stop disk', 'disk: stop refused'),
                ('unmount /disk', 'disk: UNMOUNTED'),
                ('stop disk', 'disk: STOPPED'),
                ('start disk', 'disk: ACTIVE'),
                ('mount /disk', 'disk: MOUNTED'),
                ('run /disk/bin/diskhello.sfk', 'sfexec: exit 0'),
            ]
        elif storage in ('badhash', 'badsignature'):
            tests[-1:-1] = [
                ('run /disk/bin/diskhello.sfk', 'sfexec: failed code=4'),
                ('run hello.sfk', 'sfexec: exit 0'),
            ]
        elif storage == 'writable':
            tests[-1:-1] = [
                ('cat /disk/etc/readme.txt', 'SpiritFoxOS read-only disk mounted'),
                ('persist', 'persist: notes-bytes=0'),
            ]
        for cmd, marker in tests:
            # A UART has a finite FIFO; emulate a human/baud-paced sender.
            for byte in cmd.encode()+b'\n':
                process.stdin.write(bytes([byte]))
                process.stdin.flush()
                time.sleep(.004)
            # Search only output produced after this command.
            old = bytes(output)
            output.clear()
            try:
                expect(marker, 10)
            finally:
                output[:0] = old
        code = process.wait(timeout=10)
        if code != 1:
            raise RuntimeError('Unexpected QEMU exit code '+str(code))
        if storage == 'writable':
            updated = disk.read_bytes()
            with source.open('rb') as original:
                assert original.read(mkfat.VOLUME_BYTES) == mkfat.disk_volume(updated, 0), 'Resource volume changed'
            assert len(updated) == 2 * mkfat.VOLUME_BYTES
            assert mkfat.read_manifest(mkfat.disk_volume(updated, 1)) == (1, {}), 'Unexpected initial persist manifest'
        launched_smp = process.args[process.args.index('-smp') + 1]
        print('QEMU PASS ('+str(memory)+' MiB, '+storage+', smp='+launched_smp+', cpu='+cpu+')', flush=True)
    finally:
        if process.poll() is None:
            process.kill()
            process.wait(timeout=5)
        while not chunks.empty():
            output.extend(chunks.get())
        log.write_bytes(output)
        if protected and hashlib.sha256(protected.read_bytes()).hexdigest() != before:
            raise RuntimeError('Protected storage image changed')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--memory', type=int, default=256, choices=[128, 256, 512])
    parser.add_argument('--interactive', action='store_true')
    parser.add_argument('--persistent', action='store_true', help='Interactive writable copy, build/user-persistent.img; kept across runs')
    parser.add_argument('--iommu', action='store_true', help='Q35 Intel VT-d, 39-bit legacy remapping')
    parser.add_argument('--storage', choices=['normal', 'v2', 'missing', 'badheader', 'badhash', 'badsignature', 'writable', 'ioerror'], default='normal')
    parser.add_argument('--cpu', default=DEFAULT_CPU, help='QEMU CPU model (default: %(default)s)')
    parser.add_argument('--smp', type=int, default=DEFAULT_SMP, help='CPU count (default: %(default)s)')
    args = parser.parse_args()
    run(args.memory, args.interactive, args.storage, args.persistent, args.iommu,
        cpu=args.cpu, smp=args.smp)
