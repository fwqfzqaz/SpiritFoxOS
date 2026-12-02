"""U1 容量上限：启动期页框池发现、256/1024 预算与超限错误码。

用 256 MiB 机器验证动态页池远大于旧的 16 MiB，进程预算达到硬上限附近；
`capacity-stress` 用 4 KiB 循环映像填满进程槽，必须返回 SF_NO_SPACE 而非崩溃，
回收后页框池回到接近基线的占用。
"""
from qemu_persist_test import VM,ROOT
import re

CAPACITY=re.compile(rb'capacity: tasks=(\d+)/(\d+) threads=(\d+) endpoints=(\d+) caps=(\d+) '
                    rb'pages=(\d+)/(\d+) free=(\d+) usable=(\d+)MiB')

def capacity(vm):
    start=vm.send('capacity')
    vm.expect('capacity: tasks=',start)
    vm.expect('MiB',start)
    match=CAPACITY.search(vm.output[start:])
    assert match,'malformed capacity line'
    return tuple(int(x) for x in match.groups())

def run():
    source=(ROOT/'build/persistent.img').read_bytes()
    disk=ROOT/'build'/'capacity.img';disk.write_bytes(source)
    vm=VM(disk,'capacity',memory=256)
    try:
        vm.boot()
        budget,slots,threads,endpoints,caps,used,total,free,usable_mib=capacity(vm)
        assert slots==256 and threads==1024 and endpoints==64 and caps==32,(slots,threads,endpoints,caps)
        assert 32<budget<=256,budget
        # 旧固定页池只有 4096 页（16 MiB）；动态页池在 256 MiB 机器上应远大于此。
        assert total>16384,('page pool did not grow',total)
        assert usable_mib>64 and usable_mib<=1024,usable_mib
        assert used<total and free+used==total,(used,total,free)
        baseline_used=used
        # 铺满进程槽：超限必须是明确错误码，回收后预算/页框回到基线。
        start=vm.send('capacity-stress')
        vm.expect('CAPACITY STRESS PASSED',start,timeout=180)
        vm.expect('stop=',start,timeout=180)
        vm.expect('capacity-stress: reaped',start,timeout=180)
        stress=re.search(rb'CAPACITY STRESS PASSED procs=(\d+) stop=no_space',vm.output)
        assert stress,'capacity stress did not hit explicit limit'
        procs=int(stress.group(1))
        assert procs>=32 and procs<=budget,(procs,budget)
        budget2,slots2,threads2,ep2,caps2,used_after,total_after,free_after,_=capacity(vm)
        assert total_after==total,(total,total_after)
        # 回收后应回到基线占用（允许 8 页抖动），而不是要求整池全空。
        assert used_after<=baseline_used+8,('pages leaked after stress',baseline_used,used_after)
        assert free_after>=total-(baseline_used+8),('free pages not reclaimed',free_after,total,baseline_used)
        print('CAPACITY QEMU PASS: 256 MiB boot; tasks=%d/256 threads=1024 endpoints=64 '
              'pages=%d/%d (%.0f MiB) stress procs=%d explicit SF_NO_SPACE, reclaim used=%d'
              %(budget,total,total,total*4096/1048576,procs,used_after),flush=True)
    finally:
        vm.close()

if __name__=='__main__':run()
