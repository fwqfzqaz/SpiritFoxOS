"""Durable truncate/zero extension, exact recovery and read-only RPC policy."""
from qemu_persist_test import (VM, ROOT, generation, mkfat, persist_first_sector,
                               snapshot, unknown_completion)


def notes(disk, expected, gen, protected):
    actual, _, files = snapshot(disk.read_bytes())
    assert actual >= gen and files['/notes/user'] == expected
    assert {p: data for p, data in files.items() if p != '/notes/user'} == protected


def check_failed_flush(disk, committed):
    """The data reached FAT32, but the old manifest must reject the new length."""
    original, dirs = mkfat.parse_volume(mkfat.disk_volume(committed, 1))
    failed = mkfat.disk_volume(disk.read_bytes(), 1)
    files, actual_dirs = mkfat.parse_volume(failed)
    assert original['/notes/user'] == b'pers'+bytes(6)
    original['/notes/user'] = b'pe'
    assert files == original and actual_dirs == dirs, 'Unrelated FAT32 content changed'
    assert mkfat.read_manifest(failed) is None, 'Partial truncate matched a valid manifest'


def run():
    pristine = (ROOT/'build/persistent.img').read_bytes()
    for iommu in (False, True):
        prefix = 'truncate-'+('modern-' if iommu else 'legacy-')
        disk = ROOT/'build'/(prefix+'test.img')
        disk.write_bytes(pristine)
        def machine(name, **kwargs):
            return VM(disk, prefix+name, iommu=iommu, **kwargs)
        vm = machine('write')
        try:
            vm.boot('PERSIST READY generation=')
            vm.command('truncate /persist/notes 0', 'truncate: OK')
            for value,code in [('16385',18),('4294967296',18),('18446744073709551615',18),('18446744073709551616',1),('-1',1),('+1',1),('1x',1),('1 2',1)]:
                vm.command('truncate /persist/notes '+value, 'truncate: failed code='+str(code))
            # The read-only /disk denial runs in qemu_openat_test. This disk is writable.
            for path,code in [('/missing',16),('/run/pipe',1),('/dev/console',1),('/',1)]:
                vm.command('truncate '+path+' 0', 'truncate: failed code='+str(code))
            vm.command('truncate /tmp/notes 4', 'truncate: OK')
            vm.command('cat /tmp/notes', 'Spir')
            vm.command('truncate /tmp/notes 1025', 'truncate: failed code=18')
            assert disk.read_bytes() == pristine, 'Rejected/no-op truncate wrote media'
            vm.command('write /persist/notes abcdefghij', 'write: OK')
            vm.command('install /disk/bin/diskhello.sfk', 'install: COMMITTED')
            vm.command('run installed', 'sfexec: exit 0')
            assert generation(disk) >= 8
            protected = {p: data for p, data in snapshot(disk.read_bytes())[2].items() if p != '/notes/user'}
            vm.command('truncate /persist/notes 4', 'truncate: OK')
            notes(disk, b'abcd', 6, protected)
            vm.command('truncate /persist/notes 12', 'truncate: OK')
            notes(disk, b'abcd'+bytes(8), 7, protected)
            unchanged = disk.read_bytes()
            vm.command('truncate /persist/notes 12', 'truncate: OK')
            assert disk.read_bytes() == unchanged
            vm.command('truncate /persist/notes 16384', 'truncate: OK')
            notes(disk, b'abcd'+bytes(16380), 8, protected)
            vm.command('truncate /persist/notes 0', 'truncate: OK')
            notes(disk, b'', 9, protected)
            vm.command('write /persist/notes persistent-tail', 'write: OK')
            vm.command('truncate /persist/notes 4', 'truncate: OK')
            vm.command('truncate /persist/notes 10', 'truncate: OK')
            notes(disk, b'pers'+bytes(6), 12, protected)
            committed = disk.read_bytes()
            start = vm.send('runat /persist fileprobe.sfk')
            vm.expect('OPENAT APP PASSED', start)
            vm.expect('sfexec: exit 0', start)
            assert disk.read_bytes() == committed, 'Read-only application truncated file'
        finally:
            vm.close()
        vm = machine('reboot')
        try:
            vm.boot('PERSIST READY generation=')
            vm.command('cat /persist/notes', 'pers')
            vm.command('truncate /persist/notes 10', 'truncate: OK')
            vm.command('run installed', 'sfexec: exit 0')
            vm.command('persist', 'update: confirmed-version=0.1.0 policy=monotonic')
        finally:
            vm.close()
        assert disk.read_bytes() == committed
        conf = ROOT/'build'/(prefix+'error.conf')
        for event in ('write','flush'):
            disk.write_bytes(committed)
            if event == 'flush':
                config = '[inject-error]\nevent = "flush_to_disk"\niotype = "flush"\nerrno = "5"\nonce = "on"\n'
            else:
                # FAT32 allocates the notes file at runtime. Fail its first data
                # write, before truncation or a new commit record can land.
                sector = persist_first_sector(disk, '/notes/user')
                config = f'[inject-error]\nevent = "write_aio"\nsector = "{sector}"\nerrno = "5"\nonce = "on"\n'
            conf.write_text(config)
            vm = machine(event+'-error', debug=conf.name, stop_on_error=False)
            try:
                vm.boot()
                vm.command('truncate /persist/notes 2', 'truncate: failed code=20')
                unknown_completion(vm)
                vm.command('cat /persist/notes', 'cat: error')
                vm.command('truncate /persist/notes 10', 'truncate: failed code=20')
                vm.command('unmount /disk', 'disk: unmount refused')
                assert b'truncate: OK' not in vm.output
            finally:
                vm.close()
            if event == 'write':
                assert disk.read_bytes() == committed, 'Rejected data write changed media'
            else:
                # The first flush follows the data/length writes, before /boot/gen.
                # FAT32 has no second bank. A mismatched manifest must fail closed.
                check_failed_flush(disk, committed)
            failed_image = disk.read_bytes()
            vm = machine(event+'-recovery')
            try:
                if event == 'write':
                    vm.boot('PERSIST READY generation=')
                    vm.command('cat /persist/notes', 'pers')
                    vm.command('run installed', 'sfexec: exit 0')
                else:
                    vm.boot('PERSIST UNAVAILABLE code=3')
                    vm.command('cat /persist/notes', 'cat: error')
                    assert b'PERSIST READY' not in vm.output
            finally:
                vm.close()
            assert disk.read_bytes() == failed_image, 'Recovery changed media'
            del failed_image
            if event == 'write':
                notes(disk, b'pers'+bytes(6), 12, protected)
        assert disk.read_bytes()[:mkfat.VOLUME_BYTES] == pristine[:mkfat.VOLUME_BYTES]
    assert (ROOT/'build/persistent.img').read_bytes() == pristine
    print('TRUNCATE QEMU PASS: shrink/zero extension/clear/reboot, no-op and invalid input unchanged, read-only RPC refusal, unrelated package/state preserved, actual OUT/FLUSH EIO', flush=True)


if __name__ == '__main__':
    run()
