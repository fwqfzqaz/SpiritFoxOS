"""Linux 兼容：静态 PIE、动态 musl、7 个工具、设备与映射探针、线程夹具。"""
from qemu_persist_test import VM,ROOT


def run_guest(disk, modern):
    # init enables dynamic musl and the disk-backed tools only on a read-only root.
    name='linux-compat-modern' if modern else 'linux-compat'
    vm=VM(disk,name,writable=False,iommu=modern)
    clean=False
    try:
        # 兼容测试在 boot_splash 之前运行；失败会触发 sf_assert 而无法到达 BOOT TESTS。
        vm.boot('STORAGE READY')
        assert (b'[IOMMU] VT-d active' in vm.output)==modern
        assert (b'[VIRTIO] modern ACCESS_PLATFORM transport' in vm.output)==modern
        assert b'linux dynamic musl hello skipped' not in vm.output
        vm.expect('LINUX COMPAT HELLO')
        # S5：动态 musl hello（hello+libc+libm 多对象装载、装入期重定位、printf 经 writev）。
        vm.expect('dynamic load reports missing library')
        vm.expect('dynamic load rejects digest mismatch')
        vm.expect('dynamic musl hello loads')
        vm.expect('MUSL DYNAMIC OK 42')
        vm.expect('dynamic musl hello runs')
        vm.expect('LINUX TOOL TRUE OK')
        vm.expect('LINUX TOOL FALSE OK')
        vm.expect('LINUX TOOL ECHO OK')
        vm.expect('LINUX TOOL SEQ OK')
        vm.expect('SpiritFoxOS read-only disk mounted through user-space virtio-blk.')
        vm.expect('LINUX TOOL CAT OK')
        vm.expect('WC 66 7 1')
        vm.expect('LINUX TOOL WC OK')
        vm.expect('LS readme.txt')
        vm.expect('LINUX TOOL LS OK')
        vm.expect('LINUX CONSOLE WRITE OK')
        vm.expect('LINUX TERMINAL ACCESS PASSED')
        vm.expect('LINUX NULL ZERO PASSED')
        vm.expect('LINUX MAPPING RANGE PASSED')
        vm.expect('LINUX FD LIMITS PASSED')
        vm.expect('LINUX SYSCALL PROBE PASSED')
        vm.expect('LINUX THREAD TLS OK')
        vm.expect('LINUX THREAD MUTEX OK')
        vm.expect('LINUX THREAD LIMIT COUNT 31')
        vm.expect('LINUX THREAD LIMIT OK')
        vm.expect('LINUX THREAD FUTEX OK')
        vm.expect('LINUX THREAD OK')
        vm.expect('LINUX THREAD TESTS PASSED')
        vm.expect('LINUX COMPAT TESTS PASSED')
        # 原生路径不受 0x81/0x80 新语义影响。
        vm.command('run hello.sfk','sfexec: exit 0')
        clean=True
    finally:
        vm.close(clean)


def run():
    image=ROOT/'build/persistent.img'
    source=image.read_bytes()
    disk=ROOT/'build/linux-compat.img'
    disk.write_bytes(source)
    for modern in (False,True):
        run_guest(disk,modern)
        assert disk.read_bytes()==source,'Linux compat path changed persistent bytes'
        assert image.read_bytes()==source,'Linux compat path changed source image'
    print('LINUX COMPAT QEMU PASS: legacy and modern, hello, 7 tools, null/zero, console, '
          'fd limits, read-only files, mmap ranges, syscall probe, threads/TLS/futex, '
          'registration bounds, denied 0x81, nested upcall termination, native regression',flush=True)


if __name__=='__main__':
    run()
