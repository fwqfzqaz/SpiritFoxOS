"""Authenticated package kind must match launch intent, independent of suffix."""
from qemu_persist_test import ROOT, VM, resource_files
from mkpersist import create


def run():
    source = (ROOT / 'build/persistent.img').read_bytes()
    files = resource_files(source, ('/etc/readme.txt', '/bin/diskhello.sfk', '/bin/pieprobe.sfk'))
    hello=(ROOT/'build/hello.sfk').read_bytes()
    echo=(ROOT/'build/echo.sfmod').read_bytes()
    files.update({'/modules/disk-echo.sfmod':hello,'/bin/module.sfk':echo,'/modules/application.sfmod':hello})
    for iommu in (False,True):
        label='modern' if iommu else 'legacy'
        disk=ROOT/'build'/('launch-kind-'+label+'.img');disk.write_bytes(create(files))
        # init exercises disk packages only when the resource volume is read-only.
        pristine = disk.read_bytes()
        vm = VM(disk, 'launch-kind-readonly-'+label, iommu=iommu, writable=False)
        try:
            vm.boot('STORAGE READY')
            vm.expect('DISK PACKAGE REJECTED module code=2')
        finally:
            vm.close()
        assert disk.read_bytes() == pristine, 'Read-only module check changed disk'
        del pristine
        vm=VM(disk,'launch-kind-'+label,iommu=iommu)
        try:
            vm.boot()
            before=disk.read_bytes()
            rejected=['run echo.sfmod','run sf-native.sfmod','run sf-virtio-blk.sfmod','run /disk/bin/module.sfk',
                      'runat /disk/etc echo.sfmod','runenv X=1 -- echo.sfmod','runenvat /disk/etc X=1 -- /disk/bin/module.sfk']
            for _ in range(12):
                for command in rejected:
                    start=vm.send(command);vm.expect('sfexec: failed code=2',start)
                    assert b'sfexec: exit ' not in vm.output[start:]
                vm.command('run /disk/modules/application.sfmod','sfexec: exit 0')
                vm.command('run hello.sfk','sfexec: exit 0')
                vm.command('run /disk/bin/pieprobe.sfk','sfexec: exit 0')
                vm.command('echo','echo: ping')
            assert disk.read_bytes()==before,'Launch-kind rejection/readonly applications changed disk'
            vm.command('install /disk/bin/module.sfk','install: failed code=6')
            assert disk.read_bytes()==before,'Module install changed persistent state'
            vm.command('unmount /disk','disk: UNMOUNTED');vm.command('stop disk','disk: STOPPED')
            vm.command('run hello.sfk','sfexec: exit 0')
        finally:vm.close()
    assert (ROOT/'build/persistent.img').read_bytes()==source
    print('LAUNCH KIND QEMU PASS: 4 boots; authenticated module/app intent, suffix independence, repeated failure cleanup, ordinary and PI apps, runtime availability and disk bytes preserved',flush=True)


if __name__=='__main__':run()
