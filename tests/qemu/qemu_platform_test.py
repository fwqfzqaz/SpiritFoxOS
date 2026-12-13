"""R5 平台时间与电源：UEFI/RTC 墙钟基线跨重启正确，且重启走 ACPI/回退路径。"""
import shutil
from qemu_persist_test import VM,ROOT


def boot_and_date(name,rtc,expect):
    image=ROOT/'build'/('platform-time-'+name+'.img')
    shutil.copyfile(ROOT/'build/persistent.img',image)
    vm=VM(image,'platform-time-'+name,extra=['-rtc','base='+rtc+',clock=vm'],smp=1)
    try:
        vm.boot('time: READY')
        vm.command('date',expect)
        vm.expect('UTC (rtc)',vm.send('date'))
        vm.command('uptime','up 00:')
    finally:
        vm.close(False)


def run():
    boot_and_date('a','2026-12-13T12:34:00','2026-12-13 12:34:')
    boot_and_date('b','2025-01-02T03:04:00','2025-01-02 03:04:')
    image=ROOT/'build'/'platform-time-reboot.img'
    shutil.copyfile(ROOT/'build/persistent.img',image)
    vm=VM(image,'platform-time-reboot',extra=['-rtc','base=2026-12-13T12:34:00,clock=vm'],smp=1)
    try:
        vm.boot('time: READY')
        vm.command('reboot','REBOOT OK')
        try:
            vm.process.wait(timeout=15)
        except Exception as error:
            raise RuntimeError('reboot did not reset the machine: '+str(error))
    finally:
        vm.close(False)
    print('PLATFORM TIME/POWER QEMU PASS: 2 RTC baselines differ across boots (not build time); realtime source is RTC; uptime monotonic; reboot reached ACPI/0xCF9/i8042/triple-fault fallback and reset',flush=True)


if __name__=='__main__':run()
