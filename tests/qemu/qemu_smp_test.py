"""SMP bring-up, per-CPU contexts, thread lifecycle and thread/CPU quotas."""
import argparse
import json
from pathlib import Path
import re
import sys

from qemu_persist_test import VM,ROOT
from qmp import QmpListener
sys.path.insert(0, str(ROOT / 'tools' / 'package'))
from sfpack import elf_symbols

ONLINE_CPUS = re.compile(rb'^SMP: cpus=(\d+)\r?$', re.M)
ONLINE_APS = re.compile(rb'^SMP: AP (\d+) online\r?$', re.M)
IOAPIC_VECTOR = re.compile(rb'^\[IRQ\] IOAPIC ready vector=0x([0-9a-f]+)\r?$', re.M)
TIMER = re.compile(rb'^SMP: timer=(lapic|pit) period=(\d+)\r?$', re.M)


def clock_snapshot(qmp, symbols):
    """Read counters from the identity-mapped kernel, without a guest debug ABI."""
    def words(name):
        _, _, addr, size = symbols[name]
        assert addr % 8 == 0 and 0 < size <= 64 and size % 8 == 0, (name, addr, size)
        text = qmp.execute('human-monitor-command',
                           {'command-line': f'xp /{size // 8}gx 0x{addr:x}'})
        values = [int(x, 16) for x in re.findall(r'\b0x([0-9a-fA-F]+)\b', text)]
        assert len(values) == size // 8, (name, text)
        return values

    # Pause all vCPUs so the timebase cannot advance between monitor reads.
    qmp.execute('stop')
    try:
        return words('ticks')[0], words('lapic_ticks')
    finally:
        qmp.execute('cont')


def check_clocks(before, after, smp, mode):
    t0, cpu0 = before
    t1, cpu1 = after
    assert t1 > t0 and len(cpu0) == len(cpu1) >= smp, (before, after)
    if mode == 'lapic':
        assert all(b > a for a, b in zip(cpu0[:smp], cpu1[:smp])), (before, after)
        assert not any(cpu0[smp:] + cpu1[smp:]), (before, after)
        # A stopped snapshot may catch the BSP between incrementing its two counters.
        assert all(0 <= local - ticks <= 1 for local, ticks in
                   [(cpu0[0], t0), (cpu1[0], t1)]), (before, after)
    else:
        assert mode == 'pit' and not any(cpu0 + cpu1), (mode, before, after)
    return [b - a for a, b in zip(cpu0[:smp], cpu1[:smp])]


def check_thread_probe(vm):
    # The child and Root print the same success marker. Drain this command
    # through Root's own checks so the next round cannot consume a stale pass.
    start = vm.send('threads-test')
    retired = '[PASS] retired thread budget is not configurable'
    vm.expect(retired, start)
    # An input chunk can already hold the prompt; ignore prompts before retired.
    after_retired = vm.output.index(retired.encode(), start) + len(retired)
    vm.expect('fox> ', after_retired)
    lines = vm.output[start:].decode(errors='replace').splitlines()
    passed = 'THREAD TEST PASSED'
    count = lines.count(passed)
    assert count == 2, f'threads-test: expected two pass lines, got {count}'
    assert retired in lines and lines.index(passed) < lines.index(retired) < len(lines) - 2, 'threads-test: retirement checkpoint out of order'
    assert lines[-2:] == [passed, 'fox> '], 'threads-test: missing final Root pass/prompt'


def run(cpu_counts=(1,2), *, pit_fallback=False):
    source=(ROOT/'build/persistent.img').read_bytes()
    folder=ROOT/'build'
    if pit_fallback:
        import build
        build.build_kernel(smp_source='tests/fixtures/smp_pit_fallback.c',prefix='smp-fallback/')
        folder=folder/'smp-fallback'
    symbols=elf_symbols((folder/'kernel.elf').read_bytes())
    mode='pit' if pit_fallback else 'lapic'
    boots = []
    for smp in cpu_counts:
        label=('smp-pit-' if pit_fallback else 'smp-thread-')+str(smp)
        disk=ROOT/'build'/(label+'.img');disk.write_bytes(source)
        listener=QmpListener()
        vm=qmp=None
        clean=False
        try:
            vm=VM(disk,label,smp=smp,esp=folder/'esp',extra=['-qmp',listener.argument()])
            qmp=listener.accept()
            vm.boot()
            [(timer, raw_period)] = TIMER.findall(vm.output)
            period=int(raw_period)
            assert timer.decode()==mode and (period==0)==pit_fallback, (timer,period)
            before=clock_snapshot(qmp,symbols)
            count = ONLINE_CPUS.search(vm.output)
            aps = sorted(map(int, ONLINE_APS.findall(vm.output)))
            assert count and int(count[1])==smp, ('online CPU count',smp,count)
            assert aps==list(range(1,smp)), ('online application processors',smp,aps)
            irq = IOAPIC_VECTOR.search(vm.output)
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
            for round_no in (1, 2):
                print(f'{label}: threads-test round {round_no}/2', flush=True)
                check_thread_probe(vm)
            vm.command('threads 1','threads: pid=1 limit=8 used=1')
            vm.command('run hello.sfk','sfexec: exit 0')
            vm.command('echo','echo: ping')
            after=clock_snapshot(qmp,symbols)
            delta=check_clocks(before,after,smp,mode)
            print(f'SMP CLOCK: {smp} CPUs {mode} global={after[0]-before[0]} local={delta}',flush=True)
            vm.command('unmount /disk','disk: UNMOUNTED');vm.command('stop disk','disk: STOPPED')
            assert disk.read_bytes()==source,'SMP/thread control changed persistent bytes'
            clean=True
        finally:
            # clean becomes true only after all gates pass. Always attempt all
            # closes; a secondary cleanup error must not replace the first failure.
            cleanup_error = None
            for part, resource, args in (('listener', listener, ()), ('qmp', qmp, ()), ('vm', vm, (clean,))):
                if resource is None:
                    continue
                try:
                    resource.close(*args)
                except Exception as err:
                    if clean and cleanup_error is None:
                        cleanup_error = err
                    else:
                        print(f'{label}: secondary {part} cleanup error: {type(err).__name__}', file=sys.stderr)
            if cleanup_error is not None:
                raise cleanup_error
        boots.append({'requested_vcpus':smp,'online_cpus':int(count[1]),'online_aps':aps,
                      'ioapic_vector':int(irq[1],16) if irq else None,
                      'timer':mode,'period':period,'lapic_delta':delta,'tick_delta':after[0]-before[0],
                      'thread_probe_rounds':2,'disk_unchanged':True})
    assert (ROOT/'build/persistent.img').read_bytes()==source
    counts = ', '.join(map(str,cpu_counts))
    print(f'SMP THREAD QEMU PASS: {len(boots)} boots ({counts} vCPUs); APs online, '
          'thread and CPU budget controls passed, disk bytes unchanged',flush=True)
    return {'boots':boots}


if __name__=='__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cpus', nargs='+', type=int, choices=range(1,9), default=[1,2,4,8])
    parser.add_argument('--report', type=Path, help='write the verified boot matrix as JSON')
    parser.add_argument('--pit-fallback', action='store_true', help='build a private image with stuck OUT2 and require PIT')
    args = parser.parse_args()
    if len(set(args.cpus))!=len(args.cpus):
        parser.error('--cpus accepts each CPU count once')
    result = run(args.cpus, pit_fallback=args.pit_fallback)
    if args.report:
        args.report.write_text(json.dumps(result,indent=2)+'\n',encoding='utf-8')
