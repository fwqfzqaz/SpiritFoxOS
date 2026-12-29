"""U1 容量上限：启动期页框池发现、256/1024 预算与超限错误码。

用 256 MiB 机器验证动态页池远大于旧的 16 MiB，进程预算达到硬上限附近；
`capacity-stress` 用 4 KiB 循环映像填满进程槽，必须返回 SF_NO_SPACE 而非崩溃，
回收后页框池回到接近基线的占用。
"""
import json
import re
from qemu_persist_test import VM,ROOT
from qemu_smp_test import check_thread_probe

CAPACITY=re.compile(rb'capacity: tasks=(\d+)/(\d+) threads=(\d+) endpoints=(\d+) caps=(\d+) '
                    rb'pages=(\d+)/(\d+) free=(\d+) usable=(\d+)MiB')
THREAD_CAPACITY = re.compile(rb'^THREAD CAPACITY TEST PASSED processes=(\d+) workers=(\d+) '
                             rb'live_slots=(\d+) stop=no_space\r?$', re.M)
BOOT_CR3 = re.compile(rb'\[CAP\] bootstrap CR3=0x([0-9a-fA-F]+)')

def capacity(vm):
    start=vm.send('capacity')
    vm.expect('capacity: tasks=',start)
    vm.expect('MiB',start)
    match=CAPACITY.search(vm.output[start:])
    assert match,'malformed capacity line'
    return tuple(int(x) for x in match.groups())

def check_large_guest(source, memory, minimum_pool_mib, minimum_cr3, smp=1):
    name = f'capacity-{memory}m'
    disk = ROOT/'build'/f'{name}.img'
    disk.write_bytes(source)
    vm = VM(disk,name,memory=memory,smp=smp)
    try:
        vm.boot()
        if smp>1:
            vm.expect(f'SMP: cpus={smp}')
        match = BOOT_CR3.search(vm.output)
        assert match, 'bootstrap PML4 address missing'
        cr3 = int(match[1],16)
        assert cr3>=minimum_cr3 and not cr3%4096, (hex(cr3),hex(minimum_cr3))
        budget, slots, threads, _, _, used, total, free, usable = capacity(vm)
        assert (budget,slots,threads)==(256,256,1024)
        assert used+free==total and minimum_pool_mib<=usable<=memory, (memory,usable,total)
        vm.command('echo','echo: ping')
        if smp>1:
            check_thread_probe(vm)
            start = vm.send('spawn-grant-test')
            vm.expect('SPAWN GRANT CHILD RAN', start)
            vm.expect('SPAWN GRANT TEST PASSED', start)
            _, _, _, _, _, after, same_total, same_free, _ = capacity(vm)
            assert same_total==total and after+same_free==total and after<=used+8, (used,after,total)
    finally:
        vm.close()
    print(f'RAM QEMU PASS: {memory} MiB guest, {usable} MiB managed, CR3={cr3:#x}, {smp} vCPU',
          flush=True)
    result = {'guest_memory_mib':memory,'page_frames_total':total,'usable_mib':usable,
              'bootstrap_cr3':cr3,'vcpus':smp}
    if smp>1:
        result['delegated_spawn_verified'] = True
    return result

def run():
    report = ROOT/'build/thread-capacity-results.json'
    report.unlink(missing_ok=True)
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
        rounds = []
        for _ in range(2):
            start = vm.send('thread-capacity-test')
            vm.expect('stop=no_space',start,timeout=180)
            vm.expect('fox> ',start)
            matches = THREAD_CAPACITY.findall(vm.output[start:])
            assert len(matches)==1, vm.output[start:]
            processes, workers, live_slots = map(int,matches[0])
            assert 1 < processes < budget and live_slots==processes+workers
            assert threads-32 < live_slots < threads, (threads,live_slots)
            _, _, _, _, _, used_now, total_now, free_now, _ = capacity(vm)
            assert total_now==total and used_now+free_now==total
            assert used_now<=used_after+8, ('thread workload leaked pages',used_after,used_now)
            rounds.append({'processes':processes,'worker_threads':workers,
                           'live_probe_slots':live_slots,'used_pages_after':used_now})
        assert rounds[0]['live_probe_slots']==rounds[1]['live_probe_slots'], rounds
        vm.command('echo','echo: ping')
    finally:
        vm.close()
    result = {'thread_slots':threads,'total_pages':total,'used_pages_before':used_after,
              'stop':'SF_NO_SPACE','rounds':rounds,
              'large_guest_boot':check_large_guest(source,1536,1350,1<<30),
              'four_gib_guest_boot':check_large_guest(source,4096,3800,1<<32,smp=2)}
    report.write_text(json.dumps(result,indent=2)+'\n',encoding='utf-8')
    print('THREAD CAPACITY QEMU PASS: %d worker threads across %d live processes, '
          'two fill/reclaim cycles' % (workers,processes),flush=True)

if __name__=='__main__':run()
