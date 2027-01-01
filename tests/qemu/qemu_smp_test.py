"""SMP bring-up, per-CPU contexts and local timers, thread lifecycle and thread/CPU quotas."""
import argparse
import json
from pathlib import Path
import re

from qemu_persist_test import VM,ROOT

ONLINE_CPUS = re.compile(rb'^SMP: cpus=(\d+)\r?$', re.M)
ONLINE_APS = re.compile(rb'^SMP: AP (\d+) online\r?$', re.M)
IOAPIC_VECTOR = re.compile(rb'^\[IRQ\] IOAPIC ready vector=0x([0-9a-f]+)\r?$', re.M)
# 每 CPU 本地定时器：BSP 报告校准出的 100 Hz 周期计数，之后每个核在第一次
# 本地定时器中断时报告一行，证明该核的 LAPIC 定时器真的在投递。
LAPIC_PERIOD = re.compile(rb'^\[TIME\] lapic timer count=(\d+) hz=100\r?$', re.M)
LOCAL_TICKS = re.compile(rb'^\[TIME\] cpu=0x([0-9a-f]+) local tick\r?$', re.M)


def check_thread_probe(vm):
    # The child and Root print the same success marker. Drain this command
    # through Root's own checks so the next round cannot consume a stale pass.
    start = vm.send('threads-test')
    retired = '[PASS] retired thread budget is not configurable'
    vm.expect(retired, start)
    vm.expect('fox> ', len(vm.output))
    lines = vm.output[start:].decode(errors='replace').splitlines()
    passed = 'THREAD TEST PASSED'
    assert lines.count(passed) == 2, lines
    assert lines.index(passed) < lines.index(retired) < len(lines) - 2, lines
    assert lines[-2:] == [passed, 'fox> '], lines


def run(cpu_counts=(1,2)):
    source=(ROOT/'build/persistent.img').read_bytes()
    boots = []
    for smp in cpu_counts:
        label='smp-thread-'+str(smp)
        disk=ROOT/'build'/(label+'.img');disk.write_bytes(source)
        vm=VM(disk,label,smp=smp,boot_timeout=max(45,20*smp))
        clean=False
        try:
            vm.boot()
            count = ONLINE_CPUS.search(vm.output)
            aps = sorted(map(int, ONLINE_APS.findall(vm.output)))
            assert count and int(count[1])==smp, ('online CPU count',smp,count)
            assert aps==list(range(1,smp)), ('online application processors',smp,aps)
            irq = IOAPIC_VECTOR.search(vm.output)
            period = LAPIC_PERIOD.search(vm.output)
            local = sorted({int(v, 16) for v in LOCAL_TICKS.findall(vm.output)})
            assert period, ('BSP LAPIC timer calibration', smp)
            assert local == list(range(smp)), ('per-CPU local timer ticks', smp, local)
            vm.command('threads 1','threads: pid=1 limit=32 used=1')
            vm.command('threads 1 4','threads: pid=1 limit=4 used=1')
            vm.command('threads 1 7','threads: pid=1 limit=7 used=1')
            vm.command('threads 1 8','threads: pid=1 limit=8 used=1')
            for command in ['threads','threads 0','threads 1 0','threads 1 33','threads 4294967297 3',
                            'threads 2147483648 3','threads -1 3','threads 1 -1',
                            'threads 1 2 extra','threads 1x','threads "unterminated']:
                vm.command(command,'threads: failed code=1')
            vm.command('threads 2147483647','threads: failed code=16')
            vm.command('cpu-budget 1','cpu-budget: pid=1 limit=0 used=')
            vm.command('cpu-budget 1 60','cpu-budget: pid=1 limit=60 used=')
            vm.command('cpu-budget 1 0','cpu-budget: pid=1 limit=0 used=')
            for command in ['cpu-budget','cpu-budget 0','cpu-budget 1 101','cpu-budget 4294967297 3',
                            'cpu-budget 2147483648 3','cpu-budget -1 3','cpu-budget 1 -1',
                            'cpu-budget 1 2 extra','cpu-budget 1x','cpu-budget "unterminated']:
                vm.command(command,'cpu-budget: failed code=1')
            vm.command('cpu-budget 2147483647','cpu-budget: failed code=16')
            for _ in range(2):check_thread_probe(vm)
            vm.command('threads 1','threads: pid=1 limit=8 used=1')
            vm.command('run hello.sfk','sfexec: exit 0')
            vm.command('echo','echo: ping')
            vm.command('unmount /disk','disk: UNMOUNTED');vm.command('stop disk','disk: STOPPED')
            assert disk.read_bytes()==source,'SMP/thread control changed persistent bytes'
            clean=True
        finally:vm.close(clean)
        boots.append({'requested_vcpus':smp,'online_cpus':int(count[1]),'online_aps':aps,
                      'ioapic_vector':int(irq[1],16) if irq else None,
                      'lapic_period':int(period[1]),
                      'local_timer_ticks':local,
                      'thread_probe_rounds':2,'disk_unchanged':True})
    assert (ROOT/'build/persistent.img').read_bytes()==source
    counts = ', '.join(map(str,cpu_counts))
    print(f'SMP THREAD QEMU PASS: {len(boots)} boots ({counts} vCPUs); APs online, '
          'per-CPU LAPIC timers firing on every CPU, thread and CPU budget controls '
          'passed, disk bytes unchanged',flush=True)
    return {'boots':boots}


if __name__=='__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cpus', nargs='+', type=int, choices=range(1,9), default=[1,2])
    parser.add_argument('--report', type=Path, help='write the verified boot matrix as JSON')
    args = parser.parse_args()
    if len(set(args.cpus))!=len(args.cpus):
        parser.error('--cpus accepts each CPU count once')
    result = run(args.cpus)
    if args.report:
        args.report.write_text(json.dumps(result,indent=2)+'\n',encoding='utf-8')
