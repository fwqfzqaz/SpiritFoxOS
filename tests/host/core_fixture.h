#ifndef SF_HOST_CORE_FIXTURE_H
#define SF_HOST_CORE_FIXTURE_H
#include <stdio.h>
#include <stdlib.h>
/* LLP64 host: unused TASK_STATUS branch has a guest LP64 sentinel; only creation paths run here. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wconstant-conversion"
#include "../../kernel/core.c"
#pragma clang diagnostic pop
#define MOCK_PAGES 1024
static uint8_t mock_pages[MOCK_PAGES][4096] __attribute__((aligned(4096))),segment[4096];
static Task saved[SF_MAX_THREADS];static unsigned allocated,allocation_calls,space_calls,fail_after=2048,freed,checks;
static uint32_t freed_pid;
static int core_allow_schedule;static Task*core_last_arch;static uint64_t core_map_tick_step;
unsigned sf_host_online_cpus=1;
/* 每 CPU 记录在宿主用例里只是普通数组：smp.c 不参与宿主链接，但 core.c
 * 的定时器路径要读写 per-CPU 滴答计数。 */
Cpu cpus[SF_MAX_CPUS];
unsigned sf_host_current_cpu;
static uint64_t core_copy_in_blocked;
static int core_copy_out_denied;static unsigned core_copy_out_calls;
static int core_map_deny;static unsigned core_unmap_calls;static uint64_t core_unmap_bytes;static unsigned core_page_free_calls;
#define CHECK(x) do{checks++;if(!(x)){printf("FAIL line %d: %s (next=%u, slot1_pid=%u, state=%u, allocations=%u)\n",__LINE__,#x,next_pid,tasks[1].pid,tasks[1].state,allocation_calls);return 1;}}while(0)
void serial(const char*s){(void)s;}void hex(uint64_t x){(void)x;}void panic(const char*s){fprintf(stderr,"Unexpected panic: %s\n",s);abort();}
/* 启动日志在宿主用例里只作为桩：core.c 的 SYS_BOOTLOG 分支不需要真实环形缓冲。 */
void bootlog_level(uint8_t l){(void)l;}uint32_t bootlog_snapshot(void){return 0;}const char*bootlog_buffer(void){return "";}
void bootlog_panic(const char*r,const Frame*f,uint64_t s,uint64_t b,uint64_t g){(void)r;(void)f;(void)s;(void)b;(void)g;abort();}
void panic_frame(const char*s,const Frame*f){(void)f;fprintf(stderr,"Unexpected panic: %s\n",s);abort();}
void console_irq(void){}long console_read(void){return SF_WOULD_BLOCK;}void console_fb_init(uint64_t base,uint64_t bytes,uint32_t w,uint32_t h,uint32_t p,uint32_t b){(void)base;(void)bytes;(void)w;(void)h;(void)p;(void)b;}int space_fb_init(uint64_t base,uint64_t bytes){(void)base;(void)bytes;return 0;}long pointer_aux_io(uint64_t op,uint64_t value){(void)op;(void)value;return SF_DENIED;}long pointer_event_read(int discard){(void)discard;return SF_WOULD_BLOCK;}void pointer_aux_irq(void){}void arch_init(void){}void arch_task(Task*t){if(core_allow_schedule){core_last_arch=t;return;}abort();}void arch_set_fs(uint64_t b){(void)b;}void arch_cr3_load(uint64_t cr3){(void)cr3;}void arch_cr3_forget(void){}void arch_cr3_forget_all(void){}void arch_mm_report(void){}void arch_fpu_detach(Task*t){(void)t;}int arch_fpu_fault(Task*t){(void)t;return 0;}void arch_fpu_release(void){}void arch_fpu_report(void){}void arch_enter(Frame*f){(void)f;abort();}
void*page_alloc(uint32_t owner){
 allocation_calls++;if(allocated>=fail_after||allocated>=MOCK_PAGES)return 0;Task*t=0;
 for(unsigned i=0;i<SF_MAX_THREADS;i++)if(tasks[i].main&&tasks[i].pid==owner){t=&tasks[i];break;}
 if(!t||t->page_count>=t->page_limit)return 0;t->page_count++;
 void*p=mock_pages[allocated++];memset(p,0,4096);return p;
}
uint64_t page_physical(const void*address){return (uint64_t)(uintptr_t)address;}
void page_free_phys(uint32_t owner,uint64_t physical){(void)physical;core_page_free_calls++;for(unsigned i=0;i<SF_MAX_THREADS;i++)if(tasks[i].main&&tasks[i].pid==owner&&tasks[i].page_count)tasks[i].page_count--;}
void pages_free(uint32_t owner){freed++;freed_pid=owner;for(unsigned i=0;i<SF_MAX_THREADS;i++)if(tasks[i].pid==owner)tasks[i].page_count=0;}uint64_t space_new(uint32_t owner){(void)owner;space_calls++;return 4096;}
int space_map(Task*t,uint64_t a,uint64_t b,uint32_t flags){(void)t;(void)a;(void)b;(void)flags;ticks+=core_map_tick_step;return core_map_deny?SF_NO_SPACE:0;}
int space_unmap_range(Task*t,uint64_t v,uint64_t n){(void)v;core_unmap_calls++;core_unmap_bytes+=n;Task*m=t->main?t:&tasks[t->main_slot];uint64_t pages=n/4096;if(pages>m->page_count)pages=m->page_count;m->page_count-=(uint32_t)pages;return 0;}
int user_exec(Task*t,uint64_t v){(void)t;return v>=SF_BASE&&v<SF_BASE+0x1000;}
int user_range(Task*t,uint64_t a,uint64_t n,int write){(void)t;(void)a;(void)n;(void)write;return 1;}
/* Core-only tests do not model framebuffer mappings. Fail if a test starts
 * using those paths; actual mappings are exercised by the GUI VM tests. */
int space_lookup(Task*t,uint64_t v,uint64_t*physical){(void)t;(void)v;(void)physical;abort();}
int space_map_fb(Task*t,uint64_t v,uint64_t physical,uint64_t bytes){(void)t;(void)v;(void)physical;(void)bytes;abort();}
int copy_in(Task*t,void*d,uint64_t s,size_t n){(void)t;if(!s||s==core_copy_in_blocked)return SF_DENIED;memcpy(d,(void*)(uintptr_t)s,n);return 0;}
int copy_out(Task*t,uint64_t d,const void*s,size_t n){(void)t;core_copy_out_calls++;if(core_copy_out_denied)return SF_DENIED;memcpy((void*)(uintptr_t)d,s,n);return 0;}
long ipc_syscall(uint64_t a,uint64_t b,uint64_t c,uint64_t d){(void)a;(void)b;(void)c;(void)d;abort();}
long space_map_anon(Task*t,uint64_t a,uint64_t b){(void)t;(void)a;(void)b;return SF_DENIED;}
long shm_syscall(uint64_t nr,uint64_t a,uint64_t b,uint64_t c){(void)nr;(void)a;(void)b;(void)c;return SF_DENIED;}
void shm_release_pid(uint32_t pid){(void)pid;}
void ipc_stats_snapshot(SfIpcStats*s){*s=(SfIpcStats){sizeof(*s),SF_IPC_STATS_VERSION,0x100000001ull,UINT64_MAX-32};}
void ipc_cleanup(Task*t){(void)t;}int ipc_grant(Task*a,Task*b,uint32_t c,uint32_t d){(void)a;(void)b;(void)c;(void)d;return 1;}void ipc_deadlines(void){}
long pci_read(uint64_t a,uint64_t b){(void)a;(void)b;return SF_DENIED;}long device_io(Task*t,uint64_t a,uint64_t b,uint64_t c){(void)t;(void)a;(void)b;(void)c;return SF_DENIED;}
int device_grant(Task*t,uint32_t a,uint32_t b,SfBootArgs*c){(void)t;(void)a;(void)b;(void)c;return SF_DENIED;}int device_release(Task*t){(void)t;return 0;}void device_forget(Task*t){(void)t;}
void device_init(SfBootInfo*b){(void)b;}void device_poll(void){}int device_status(SfDmaStatus*s){memset(s,0,sizeof(*s));return 0;}
/* Core policy tests have no hardware controller; actual USB input is covered
 * by qemu_usb_test.py. COFF still resolves the unused boot/timer references. */
void device_irq_init(void){}int device_irq_acquire(Task*t){(void)t;return SF_DENIED;}int device_irq_release(Task*t){(void)t;return SF_DENIED;}
int device_irq_wait(Task*t,uint32_t n){(void)t;(void)n;return SF_DENIED;}void device_irq_vector(int ioapic){(void)ioapic;}void device_irq_report(void){}
uint8_t kernel_end[1];
/* core.c 只把 sf_task_scan 当成外部变量（定义在 ipc.c）；本 fixture 不链接
 * ipc.c，因此在这里给出默认值，扫描上界保持整表，语义与不优化时一致。 */
unsigned sf_task_scan=SF_MAX_THREADS;
/* 容量接口由 core.c 调用；核心策略测试不建模固件内存图，给出与固定槽位一致的桩。 */
void memory_init(const SfBootInfo*b){(void)b;}
/* 平台时间/电源在核心策略测试中只验证系统调用门禁；真实硬件路径由
 * test_time 与 qemu_platform_test 覆盖。 */
void clock_init(SfBootInfo*b){(void)b;}
int clock_get(uint32_t domain,SfClockTime*out){memset(out,0,sizeof(*out));out->size=sizeof(*out);out->domain=domain;return domain>SF_CLOCK_REALTIME?SF_INVALID:SF_NOT_FOUND;}
int clock_anchor(uint64_t seconds,int32_t timezone){(void)seconds;return timezone< -1440||timezone>1440?SF_INVALID:SF_OK;}
int clock_platform(SfPlatformInfo*out){memset(out,0,sizeof(*out));out->size=sizeof(*out);out->flags=SF_PLATFORM_F_RTC_CENTURY|SF_PLATFORM_F_ACPI_RESET;out->rtc_century=0x32;return SF_OK;}
/* 与 kernel/clock.c 相同的 CMOS 端口准入；宿主不实际读写端口。 */
long platform_port(Task*t,uint64_t port,uint64_t operation,uint64_t value){
 unsigned width=(unsigned)(operation&255u);int write=(operation&256u)!=0;
 if((operation&~0x1ffull)||width!=1)return SF_INVALID;
 if(!clock_allowed(t))return SF_DENIED;
 if(port==SF_PLATFORM_RTC_INDEX_PORT){
  if(!write||value>255u)return SF_DENIED;
  uint8_t index=(uint8_t)value;
  if(index!=0x00&&index!=0x02&&index!=0x04&&index!=0x07&&index!=0x08&&index!=0x09&&index!=0x0a&&index!=0x0b&&index!=0x32)return SF_DENIED;
  return SF_OK;
 }
 if(port==SF_PLATFORM_RTC_DATA_PORT){if(write)return SF_DENIED;return 0;}
 return SF_DENIED;
}
int clock_allowed(const Task*t){return t&&(t->pid==1||(t->main?t->platform_rtc:tasks[t->main_slot].platform_rtc));}
int platform_reboot(void){return SF_DEVICE_GONE;}
int memory_plan(const SfBootInfo*b,SfMemoryPlan*p){(void)b;(void)p;return SF_INVALID;}
uint32_t page_pool_total(void){return SF_PAGE_LIMIT_MAX;}
uint32_t page_pool_free(void){return SF_PAGE_LIMIT_MAX;}
uint32_t page_pool_used(void){return 0;}
uint32_t capacity_task_budget(void){return SF_MAX_TASKS;}
static void reset(uint32_t next){memset(tasks,0,sizeof(tasks));sched_reset();tasks[0].pid=1;tasks[0].state=T_READY;tasks[0].main=1;tasks[0].main_slot=0;tasks[0].tid=1;tasks[0].thread_limit=SF_THREAD_LIMIT_MAX;tasks[0].thread_count=1;tasks[0].thread_slots=1;tasks[0].next_tid=1;tasks[0].cpu=-1;tasks[0].affinity=SF_CPU_AFFINITY_ALL;tasks[0].cap_limit=SF_CAP_LIMIT_MAX;tasks[0].page_limit=SF_PAGE_LIMIT_MAX;current=0;next_pid=next;allocated=allocation_calls=space_calls=freed=0;freed_pid=0;fail_after=2048;core_map_tick_step=0;core_allow_schedule=0;core_last_arch=0;core_copy_in_blocked=0;core_copy_out_denied=0;core_copy_out_calls=0;core_map_deny=0;core_unmap_calls=0;core_unmap_bytes=0;core_page_free_calls=0;sf_host_online_cpus=1;sf_host_current_cpu=0;/* 与 kernel_main 一致：除本核正在跑的槽位外，其余核报"没有当前任务"，否则槽位复用会被误判为"栈仍在使用"。 */for(unsigned i=0;i<SF_MAX_CPUS;i++)cpu_currents[i]=-1;cpu_currents[0]=0;memset(cpus,0,sizeof(cpus));}
static SfLoadPlan plan(void){SfLoadPlan p={0};p.size=sizeof(p);p.count=1;p.image_base=SF_BASE;p.segments[0]=(SfLoadSegment){0,4096,(uint64_t)(uintptr_t)segment,5,0};return p;}
#endif
