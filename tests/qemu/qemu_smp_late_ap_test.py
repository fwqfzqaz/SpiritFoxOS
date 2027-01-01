"""Private-ESP regression: hold AP1 at ready while a real four-or-more-vCPU VM boots.

Run from the repository root after the normal build; --self-test needs only Python.
"""
import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PREFIX = 'smp-late-ap/'
FIELDS = ('starts startmask target writes writemask first arrived gate waiting '
          'release seen_ready_mask published rejected hlt_pc joining').split()
LAYOUT = ('stride index online stack max expected').split()
DECLARE = (
    'enum {' + ','.join('FX_' + k.upper() for k in FIELDS) + ',FX_N};\n'
    'volatile uint64_t sf_late_trace[FX_N];\n'
    'const uint64_t sf_late_layout[]={sizeof(Cpu),__builtin_offsetof(Cpu,index),\n'
    ' __builtin_offsetof(Cpu,online),__builtin_offsetof(Cpu,boot_stack),SF_MAX_CPUS,\n'
    ' (uint64_t)(ap_stacks[1]+sizeof(ap_stacks[1]))};\n'
)
FIXED_READY = '__atomic_store_n(&ap_ready[index],1,__ATOMIC_RELEASE);'
LEGACY_READY = '__atomic_store_n(&cpus[index].online,1,__ATOMIC_RELEASE);'
COMMIT = '__atomic_store_n(&boot_admitted,admitted,__ATOMIC_RELEASE);'
DENY = 'if(!(admitted&(1u<<index))){'
HLT = 'for(;;)__asm__ volatile("hlt");'
BOOT_END = r'serial("SMP: cpus=");decimal(smp_online());serial("\n");'
HOOK_HLT = r'''__atomic_fetch_or(&sf_late_trace[FX_REJECTED],1ull<<index,__ATOMIC_RELEASE);
  for(;;)__asm__ volatile("leaq 1f(%%rip),%%rax\n\tmovq %%rax,%0\n1:\thlt"
      : "=m"(sf_late_trace[FX_HLT_PC]) : : "rax","memory");'''


def need(ok, detail):
    if not ok:
        raise AssertionError(detail)


def once(source, anchor, replacement):
    need(source.count(anchor) == 1, 'private fixture anchor missing/ambiguous: ' + anchor)
    return source.replace(anchor, replacement, 1)


def instrument(source):
    # This text exists only under build/smp-late-ap. Build flags and kernel/ stay untouched.
    source = once(source, '#include "kernel.h"', '#include "../../kernel/kernel.h"')
    anchor = 'static const uint8_t trampoline'
    source = once(source, anchor, DECLARE + anchor)
    starts = list(re.finditer(r'static (?:void|int) start_ap\(unsigned index,const Gdtr\*gd\)\{',
                              source))
    need(len(starts) == 1, 'unknown start_ap signature')
    start = starts[0].group()
    source = once(source, start, start + '''
 sf_late_trace[FX_STARTS]++;
 sf_late_trace[FX_STARTMASK]|=1ull<<index;
 sf_late_trace[FX_TARGET]=index;''')
    # Watch all physical writes through low_write, even a transient overwrite restored later.
    # The real memcpy has completed under the identity map. Also inspect the slot with QMP.
    copy = 'memcpy((void*)at,data,n);'
    source = once(source, copy, copy + '''
 if(n && at<TRAMPOLINE+0x24u && (at>=TRAMPOLINE+0x1cu || n>TRAMPOLINE+0x1cu-at)){
  uint64_t slot;memcpy(&slot,(const void*)(TRAMPOLINE+0x1cu),sizeof(slot));
  if(!sf_late_trace[FX_WRITES])sf_late_trace[FX_FIRST]=slot;
  sf_late_trace[FX_WRITES]++;
  sf_late_trace[FX_WRITEMASK]|=1ull<<sf_late_trace[FX_TARGET];
 }''')
    fixed = FIXED_READY in source or COMMIT in source or DENY in source
    ready = FIXED_READY if fixed else LEGACY_READY
    # For the old-kernel negative control, wait at its equivalent publication point.
    # No store is deleted or replaced. The AP does its original store after the gate opens.
    wait = '''
 __atomic_fetch_or(&sf_late_trace[FX_ARRIVED],1ull<<index,__ATOMIC_RELEASE);
 if(index==1){
  __atomic_store_n(&sf_late_trace[FX_GATE],1,__ATOMIC_RELEASE);
  while(!__atomic_load_n(&sf_late_trace[FX_RELEASE],__ATOMIC_ACQUIRE))__asm__ volatile("pause");
 '''
    if fixed:
        wait += '''
  sf_late_trace[FX_SEEN_READY_MASK]=__atomic_load_n(&boot_admitted,__ATOMIC_ACQUIRE);'''
    source = once(source, ready, wait + '\n }\n ' + ready + '''
 if(index==1)__atomic_store_n(&sf_late_trace[FX_PUBLISHED],1,__ATOMIC_RELEASE);''')
    if fixed:
        source = once(source, COMMIT,
                      'sf_late_trace[FX_WAITING]=__atomic_load_n(&sf_late_trace[FX_GATE],'
                      '__ATOMIC_ACQUIRE);\n ' + COMMIT)
        need(source.count(DENY) == 1, 'unknown AP reject branch')
        p = source.index(DENY)
        q = source.index('}', p)
        source = source[:p] + once(source[p:q], HLT, HOOK_HLT) + source[q:]
    # Hold through the actual BSP decision and its CPU summary; no host sleep forces a timeout.
    source = once(source, BOOT_END, BOOT_END + '''
 __atomic_store_n(&sf_late_trace[FX_RELEASE],1,__ATOMIC_RELEASE);''')
    join = 'kernel_lock_acquire();'
    source = once(source, join, '__atomic_fetch_or(&sf_late_trace[FX_JOINING],'
                  '1ull<<index,__ATOMIC_RELEASE);\n ' + join)
    return source


def frozen_words(qmp, address, count, width):
    cmd = f'xp /{count}{width}x 0x{address:x}'
    raw = qmp.execute('human-monitor-command', {'command-line': cmd})
    values = [int(x, 16) for x in re.findall(r'\b0x([0-9a-fA-F]+)\b', raw)]
    need(len(values) == count, (cmd, raw))
    return values


def symbol_row(qmp, symbols, name, names):
    _, _, addr, size = symbols[name]
    need(addr % 8 == 0 and size == 8 * len(names), (name, size, len(names)))
    return dict(zip(names, frozen_words(qmp, addr, len(names), 'g')))


def halted_at(qmp, cpu, pc):
    if not pc:
        return False
    raw = qmp.execute('human-monitor-command', {'command-line': 'info registers',
                                               'cpu-index': cpu})
    rip = re.search(r'\bRIP=([0-9a-fA-F]+)\b', raw)
    flags = re.search(r'\bRFL=([0-9a-fA-F]+)\b', raw)
    # x86 HLT is one byte. QEMU normally exposes its next RIP; IF must remain clear.
    return bool(rip and flags and not (int(flags[1], 16) & (1 << 9))
                and re.search(r'\bHLT=1\b', raw) and int(rip[1], 16) in (pc, pc + 1))


def snapshot(qmp, symbols, vcpus):
    qmp.execute('stop')
    try:
        tr = symbol_row(qmp, symbols, 'sf_late_trace', FIELDS)
        lay = symbol_row(qmp, symbols, 'sf_late_layout', LAYOUT)
        _, _, addr, size = symbols['cpus']
        stride = lay['stride']
        need(4 <= len(vcpus) <= lay['max'] <= 64 and 0 < stride <= 256
             and size == stride * lay['max'], ('Cpu layout', lay, size, vcpus))
        raw = bytes(frozen_words(qmp, addr, size, 'b'))
        def field(i, name, width):
            off = lay[name]
            need(0 <= off <= stride - width, ('Cpu field', name, lay))
            p = i * stride + off
            return int.from_bytes(raw[p:p+width], 'little')
        lo, hi = frozen_words(qmp, 0x801c, 2, 'w')
        return dict(trace=tr, expected=lay['expected'], slot=lo | (hi << 32),
                    ids=[field(i, 'index', 4) for i in range(len(vcpus))],
                    online=[field(i, 'online', 4) for i in range(lay['max'])],
                    stack1=field(1, 'stack', 8),
                    parked=[i for i in vcpus if i and halted_at(qmp, i, tr['hlt_pc'])])
    finally:
        qmp.execute('cont')


def verify_state(s, n):
    f = s['trace']
    need(s['ids'] == list(range(n)) and n >= 4, ('MADT setup', s))
    need((f['starts'], f['startmask'], f['target']) == (1, 2, 1), ('AP attempts', s))
    need((f['writes'], f['writemask']) == (1, 2), ('slot writes', s))
    need(0 < s['expected'] == s['stack1'] == f['first'] == s['slot'], ('slot owner', s))
    need((f['arrived'], f['gate'], f['waiting'], f['release'],
          f['seen_ready_mask'], f['published']) == (2, 1, 1, 1, 1, 1), ('AP1 timing', s))
    need(f['rejected'] == 2 and f['hlt_pc'] and len(s['parked']) == 1
         and not f['joining'], ('AP1 must halt with IRQs off before joining', s))
    need(s['online'] == [1] + [0] * (len(s['online']) - 1), ('online set', s))


def verify_serial(output):
    def captures(pattern):
        return re.findall(pattern, output, re.M)
    need(captures(rb'^SMP: AP (\d+) (online|timeout)\r?$') == [(b'1', b'timeout')],
         'expected exactly AP 1 timeout, no other outcome')
    need(captures(rb'^SMP: cpus=(\d+)\r?$') == [b'1'], 'expected only BSP online')
    need(captures(rb'^SMP: timer=(\w+) period=(\d+)\r?$') == [(b'pit', b'0')],
         'expected the unique PIT decision')


def verify_clocks(samples, n, check_clocks):
    need(len(samples) == 3, 'need two independent tick windows')
    for a, b in zip(samples, samples[1:]):
        check_clocks(a, b, n, 'pit')
    return [b[0] - a[0] for a, b in zip(samples, samples[1:])]


def self_test():
    from copy import deepcopy
    n = 4
    tr = dict(zip(FIELDS, [1, 2, 1, 1, 2, 0x405000, 2, 1, 1, 1, 1, 1, 2, 0x200321, 0]))
    good = dict(trace=tr, expected=0x405000, slot=0x405000, ids=[0, 1, 2, 3],
                online=[1, 0, 0, 0], stack1=0x405000, parked=[1])
    log = b'SMP: AP 1 timeout\r\nSMP: timer=pit period=0\r\nSMP: cpus=1\r\n'
    verify_state(good, n)
    verify_serial(log)
    def red(fn, *args):
        try:
            fn(*args)
        except AssertionError:
            return
        raise AssertionError('false green: ' + repr(args))
    for name, value in (('starts', 2), ('startmask', 6), ('writes', 3), ('writemask', 6),
                        ('first', 0x406000), ('arrived', 0), ('gate', 0), ('waiting', 0),
                        ('release', 0), ('seen_ready_mask', 3), ('published', 0),
                        ('rejected', 0), ('hlt_pc', 0), ('joining', 2)):
        s = deepcopy(good); s['trace'][name] = value; red(verify_state, s, n)
    for name, value in (('slot', 0x406000), ('ids', [0, 1, 0, 0]), ('parked', []),
                        ('online', [1, 1, 0, 0])):
        s = deepcopy(good); s[name] = value; red(verify_state, s, n)
    for tail in (b'SMP: AP 2 timeout\n', b'SMP: AP 1 online\n',
                 b'SMP: cpus=1\n', b'SMP: timer=lapic period=17\n'):
        red(verify_serial, log + tail)
    class Registers:
        def __init__(self, raw):
            self.raw = raw
        def execute(self, command, arguments):
            need(command == 'human-monitor-command' and arguments['cpu-index'] == 1
                 and arguments['command-line'] == 'info registers', 'must select the actual vCPU')
            return self.raw
    for ip in (0x200321, 0x200322):
        need(halted_at(Registers(f'RIP={ip:x} RFL=00000002 HLT=1'), 1, 0x200321),
             'valid HLT or next RIP rejected')
    for raw in ('RIP=200322 RFL=2 HLT=0', 'RIP=100000 RFL=2 HLT=1',
                'RIP=200322 RFL=202 HLT=1', 'RFL=2 HLT=1'):
        need(not halted_at(Registers(raw), 1, 0x200321), 'false parked match: ' + raw)
    print('late AP oracle: positive states accepted; 26 independent mutations rejected')


def run(n):
    import time
    need(__debug__, 'run Python without -O; the shared clock oracle uses assertions')
    need(Path.cwd().resolve() == ROOT and 4 <= n <= 8, 'run at repository root with 4..8 CPUs')
    sys.path[:0] = [str(ROOT/'tests/qemu'), str(ROOT/'tools')]
    import build
    from qemu_smp_test import VM, QmpListener, elf_symbols, clock_snapshot, check_clocks
    folder = ROOT/'build'/PREFIX
    folder.mkdir(parents=True, exist_ok=True)
    generated = folder/'smp_late_private.c'
    generated.write_text(instrument((ROOT/'kernel/smp.c').read_text(encoding='utf-8')),
                         encoding='utf-8')
    build.build_kernel(smp_source=generated.relative_to(ROOT).as_posix(), prefix=PREFIX)
    symbols = elf_symbols((folder/'kernel.elf').read_bytes())
    master = ROOT/'build/persistent.img'
    source = master.read_bytes()
    disk = folder/'late-ap-private.img'
    disk.write_bytes(source)
    listener = QmpListener()
    vm = qmp = None
    clean = False
    try:
        vm = VM(disk, f'late-ap1-{n}', smp=n, esp=folder/'esp', writable=True,
                extra=['-qmp', listener.argument()])
        qmp = listener.accept()
        vcpus = sorted(c['cpu-index'] for c in qmp.execute('query-cpus-fast'))
        need(vcpus == list(range(n)), ('QEMU topology', vcpus, n))
        # VM already launched with n physical vCPUs. Change only this instance's *guest*
        # expectation, retaining boot, ABI and persistence checks from the shared runner.
        vm.required_smp = 1
        vm.boot()
        verify_serial(vm.output)
        # Observe the AP physically sleeping at the original HLT, not merely entering its branch.
        # Polling is just for observation; only guest acquire/release determines the fault order.
        deadline = time.monotonic() + 12
        while True:
            s = snapshot(qmp, symbols, vcpus)
            if s['parked'] or time.monotonic() >= deadline:
                break
            time.sleep(.05)
        verify_state(s, n)
        samples = [clock_snapshot(qmp, symbols)]
        vm.command('threads 1', 'threads: pid=1 limit=32 used=1')
        vm.command('echo', 'echo: ping')
        samples.append(clock_snapshot(qmp, symbols))
        vm.command('run hello.sfk', 'sfexec: exit 0')
        vm.command('echo', 'echo: ping')
        samples.append(clock_snapshot(qmp, symbols))
        delta = verify_clocks(samples, n, check_clocks)
        vm.command('unmount /disk', 'disk: UNMOUNTED')
        vm.command('stop disk', 'disk: STOPPED')
        verify_state(snapshot(qmp, symbols, vcpus), n)
        verify_serial(vm.output)
        need(disk.read_bytes() == source, 'private disk changed before shutdown')
        clean = True
    finally:
        try:
            if vm:
                vm.close(clean)
        finally:
            if qmp:
                qmp.close()
            listener.close()
    need(disk.read_bytes() == source and master.read_bytes() == source,
         'persistent bytes changed over shutdown')
    print(f'LATE AP QEMU PASS: requested={n}, online=1, AP1 halted, starts=1, slot writes=1, '
          f'PIT deltas={delta}, guest commands passed, disk bytes unchanged', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cpus', type=int, choices=range(4, 9), default=4)
    parser.add_argument('--self-test', action='store_true', help='stdlib-only oracle negatives')
    args = parser.parse_args()
    if args.self_test:
        self_test()
    else:
        run(args.cpus)
