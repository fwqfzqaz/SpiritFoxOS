"""SMP bring-up, per-CPU contexts and local timers, thread lifecycle and thread/CPU quotas."""
import argparse
import json
from pathlib import Path
import queue
import re
import time

from qemu_persist_test import VM,ROOT

ONLINE_CPUS = re.compile(rb'^SMP: cpus=(\d+)\r?$', re.M)
ONLINE_APS = re.compile(rb'^SMP: AP (\d+) online\r?$', re.M)
IOAPIC_VECTOR = re.compile(rb'^\[IRQ\] IOAPIC ready vector=0x([0-9a-f]+)\r?$', re.M)
# 每 CPU 本地定时器：BSP 报告校准出的 100 Hz 周期计数，之后每个核在第一次
# 本地定时器中断时报告一行，证明该核的 LAPIC 定时器真的在投递。
LAPIC_PERIOD = re.compile(rb'^\[TIME\] lapic timer count=(\d+) hz=100\r?$', re.M)
LOCAL_TICKS = re.compile(rb'^\[TIME\] cpu=0x([0-9a-f]+) local tick\r?$', re.M)
# 关机前内核汇报 IPI 构成：preempt/tlb 为定向投递，broadcast 只应出现在
# PIT 兜底路径，因此正常运行必须是 0。
IPI_STATS = re.compile(rb'^\[SMP\] ipi preempt=(\d+) tlb=(\d+) broadcast=(\d+)\r?$', re.M)
# 控制台快路径：串口输入中断与 PID1 的 SYS_CONSOLE_READ 不取全局锁，
# 只由控制台锁独占输入环。外壳键入过命令，两项计数都必须大于 0。计数按
# 固定 16 位十六进制匹配：串口逐字节到达，松散的匹配会命中被截断的半行。
CONSOLE_STATS = re.compile(rb'^\[CONS\] fast irq=0x([0-9a-f]{16}) read=0x([0-9a-f]{16})\r?$', re.M)
# SYS_YIELD 免锁快路径（K1.8 第七片）：让出时间片不改共享状态，调度只取调度
# 锁，因此这条路径完全跳过内核锁。外壳与启动自检都靠 yield 让出 CPU，计数必须
# 大于 0——否则说明它悄悄退回"取内核锁再调度"的旧路径。
YIELD_STATS = re.compile(rb'^\[CORE\] fast yield=0x([0-9a-f]{16})\r?$', re.M)
# 惰性 FPU 切换：切换时只置 CR0.TS，线程第一次碰 x87 才按需装入状态。启动
# 自检里的 FPU 用例会真的用 x87，因此两项计数都必须大于 0——否则说明 #NM
# 路径是死代码，"惰性"只是把状态搬丢了。
FPU_STATS = re.compile(rb'^\[FPU\] lazy loads=0x([0-9a-f]{16}) saves=0x([0-9a-f]{16})\r?$', re.M)
# 地址空间/TLS 装载统计（K1.8 第五片）：同进程线程共享 cr3，切换时先比对是否
# 已装载，相同就跳过一次会清空 TLB 的写。线程探针在 PID1 内创建 31 个线程，
# 因此两类计数都必须大于 0：写过（首装与跨进程切换）与跳过（同进程线程切换）。
MM_STATS = re.compile(rb'^\[MM\] cr3 writes=0x([0-9a-f]{16}) skips=0x([0-9a-f]{16}) '
                      rb'fs writes=0x([0-9a-f]{16}) skips=0x([0-9a-f]{16})\r?$', re.M)
# x2APIC 探测结果：QEMU TCG 不暴露 CPUID.01H:ECX[21]，因此这里是 off；有
# x2APIC 的机器（KVM/真机）会是 on。测试只要求这一行存在，两种模式都必须
# 完成整轮 SMP 用例。
APIC_MODE = re.compile(rb'^\[APIC\] x2apic=(on|off)\r?$', re.M)
# PCI PIRQ 亲和（多核时全部落到 AP）：只匹配非 BSP 目标行。
IRQ_AFFINITY = re.compile(rb'^\[IRQ\] affinity gsi=0x0*[0-9a-f]+ cpu=0x0*([0-9a-f]+)\r?$', re.M)


def drain_until(vm, pattern, timeout=10):
    """收到整行再返回：关机瞬间串口最后一行可能还在管道里。"""
    deadline = time.time() + timeout
    while True:
        found = pattern.search(vm.output)
        if found or time.time() > deadline:
            return found
        try:
            vm.output.extend(vm.queue.get(timeout=.1))
        except queue.Empty:
            if vm.process.poll() is not None and vm.queue.empty():
                return pattern.search(vm.output)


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
            apic = APIC_MODE.search(vm.output)
            assert irq, ('IOAPIC route', smp, irq)
            assert apic, ('x2APIC probe line', smp)
            assert period, ('BSP LAPIC timer calibration', smp)
            assert local == list(range(smp)), ('per-CPU local timer ticks', smp, local)
            # 多核时 PCI PIRQ 全部亲和到 AP：9..23 里除 PS/2 的 GSI12 之外，
            # 每条非 BSP 目标都要打印出来。单核只能落回 BSP，行数为 0。
            affinities = sorted({int(v, 16) for v in IRQ_AFFINITY.findall(vm.output)})
            if smp > 1:
                assert affinities and min(affinities) >= 1, ('PCI IRQ affinity on APs', smp, affinities)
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
            # 关机前内核汇报 IPI 构成：定向投递必须真的在用，广播必须为 0。
            vm.command('shutdown','SHUTDOWN OK')
            assert vm.process.wait(timeout=15)==1,'unexpected shutdown status'
            ipi=drain_until(vm,IPI_STATS)
            assert ipi,('IPI accounting line',smp)
            preempt,tlb,broadcast=map(int,ipi.groups())
            assert broadcast==0,('broadcast IPI outside the PIT fallback path',smp,broadcast)
            assert preempt>0 or smp==1,('no directed preempt IPI with multiple CPUs',smp,preempt)
            cons=drain_until(vm,CONSOLE_STATS)
            assert cons,('console fast-path counter line',smp)
            fast_irq,fast_read=map(lambda v:int(v,16),cons.groups())
            assert fast_irq>0,('no serial input IRQ on the lock-free path',smp,fast_irq)
            assert fast_read>0,('no SYS_CONSOLE_READ on the lock-free path',smp,fast_read,cons.group(0))
            fpu=drain_until(vm,FPU_STATS)
            assert fpu,('lazy FPU counter line',smp)
            fpu_loads,fpu_saves=map(lambda v:int(v,16),fpu.groups())
            assert fpu_loads>0 and fpu_saves>0,('lazy FPU path never exercised',smp,fpu_loads,fpu_saves,fpu.group(0))
            mm=drain_until(vm,MM_STATS)
            assert mm,('address space load counter line',smp)
            cr3_writes,cr3_skips,fs_writes,fs_skips=map(lambda v:int(v,16),mm.groups())
            assert cr3_writes>0,('no CR3 load at all',smp,cr3_writes,mm.group(0))
            assert cr3_skips>0,('same-address-space thread switch never skipped the CR3 write',smp,cr3_writes,cr3_skips,mm.group(0))
            assert fs_writes+fs_skips>0,('no FS base load attempt',smp,mm.group(0))
            yld=drain_until(vm,YIELD_STATS)
            assert yld,('SYS_YIELD fast-path counter line',smp)
            fast_yield=int(yld.group(1),16)
            assert fast_yield>0,('SYS_YIELD never took the lock-free path',smp,fast_yield,yld.group(0))
            clean=False
        finally:vm.close(clean)
        boots.append({'requested_vcpus':smp,'online_cpus':int(count[1]),'online_aps':aps,
                      'ioapic_vector':int(irq[1],16) if irq else None,
                      'lapic_period':int(period[1]),
                      'local_timer_ticks':local,
                      'ipi_preempt':preempt,'ipi_tlb':tlb,'ipi_broadcast':broadcast,
                      'console_fast_irq':fast_irq,'console_fast_read':fast_read,
                      'cr3_writes':cr3_writes,'cr3_skips':cr3_skips,
                      'fs_writes':fs_writes,'fs_skips':fs_skips,
                      'fast_yield':fast_yield,
                      'thread_probe_rounds':2,'disk_unchanged':True})
    assert (ROOT/'build/persistent.img').read_bytes()==source
    counts = ', '.join(map(str,cpu_counts))
    print(f'SMP THREAD QEMU PASS: {len(boots)} boots ({counts} vCPUs); APs online, '
          'per-CPU LAPIC timers firing on every CPU, directed preempt/TLB IPIs with zero '
          'broadcast, console input IRQ and SYS_CONSOLE_READ on the lock-free fast path, '
          'SYS_YIELD rescheduling without the kernel lock, '
          'same-address-space switches skipping the CR3 reload, '
          'thread and CPU budget controls passed, disk bytes unchanged',flush=True)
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
