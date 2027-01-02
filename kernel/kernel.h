#ifndef KERNEL_H
#define KERNEL_H
#include "sf.h"
#include "sched_policy.h"
#define NX (1ull<<63)
typedef struct {uint64_t r15,r14,r13,r12,r11,r10,r9,r8,rdi,rsi,rbp,rbx,rdx,rcx,rax,vector,error,rip,cs,rflags,rsp,ss;} Frame;
enum {T_EMPTY,T_READY,T_BLOCKED,T_DEAD};
/* 能力的派生树锚点：根能力 parent_pid 为 0；派生/转移得到的能力记录父
 * 能力所在的 PID、槽位和该槽位的 generation。generation 防止父槽复用后
 * 把旧的派生关系错误地绑定到新能力。 */
typedef struct {uint32_t endpoint,epoch,rights,generation;uint32_t parent_pid,parent_slot,parent_generation;} Cap;
typedef struct {
 uint32_t pid,state,wait_endpoint;int32_t exit_status;
 uint64_t cr3,recv_buffer,wait_deadline;Frame *frame;
 uint32_t device_io,device_bdf,device_fault;
 uint32_t device_modern,device_kind,device_slot,irq_waiting,platform_rtc;
 uint32_t priority,cap_limit,page_limit,page_count;uint64_t ready_since;
 uint32_t tid,main,main_slot,thread_slot;int32_t cpu;
 /* 运行队列状态：affinity 是允许运行的 CPU 位图；rq_cpu 为当前所在
  * 每 CPU 运行队列，-1 表示未排队（正在运行、阻塞或已退出）。 */
 uint32_t affinity;int32_t rq_cpu;
 uint32_t thread_limit,thread_count,thread_slots,next_tid,cpu_budget;uint64_t cpu_used;
 /* TLS、兼容线程栈、退出时清零的 futex 与 futex 等待地址。 */
 uint64_t fs_base,compat_stack,clear_tid,wait_futex;
 Cap caps[32];uint8_t fxstate[512] __attribute__((aligned(16)));
 uint8_t kstack[16384] __attribute__((aligned(16)));
 /* Linux 兼容描述符（主线程注册一次，每线程持有入口与帧页）与当前线程的
  * 保存帧。帧页写入用户页供翻译器读取参数，但恢复只使用这里的权威副本，
  * 避免 CPL3 篡改 iretq。 */
 Frame compat_saved;uint64_t compat_handler,compat_frame;
 uint32_t compat_nested,compat_flags,compat_pad[2];
} Task;
_Static_assert(offsetof(Task,fxstate)%16==0&&sizeof(Task)%16==0,"FXSAVE task alignment");
_Static_assert(SF_CAP_LIMIT_MAX==sizeof(((Task*)0)->caps)/sizeof(Cap),"capability limit/table size");
/* 每 CPU 运行态；cpu_index() 经 GS_BASE 定位本核。 */
typedef struct {uint32_t index,apic_id,online,bsp;uint64_t boot_stack;uint32_t timer_ok;} Cpu;
/* xAPIC 的固定向量。唤醒 IPI 不代表时间流逝。 */
enum { VEC_PREEMPT_IPI=0x70, VEC_TLB_IPI=0x71, VEC_LAPIC_TIMER=0x72 };
extern uint32_t lapic_period; /* 0 仅在启动探测失败时使用 PIT */
typedef struct {uint32_t ticket,serving;} KernelLock;
_Static_assert(sizeof(KernelLock)==8&&offsetof(KernelLock,serving)==4,
               "enter_idle releases kernel_lock+4");
/* UEFI 传递的内存描述符（与 boot/efi_stub 的 SfBootInfo.memory_map 对齐）。 */
typedef struct {uint64_t physical,virtual_address,pages,attribute;uint32_t type,reserved;} BootMemory;
/* 启动期可用内存规划：只统计身份映射窗口 (<1 GiB) 内、低 1 MiB 以上的
 * 可回收区间（EfiConventionalMemory=7 与 ExitBootServices 后的 BootServices 3/4），
 * 并排除内核镜像自身。 */
typedef struct {uint64_t bytes;uint32_t frames,reserved;} SfMemoryPlan;
extern uint8_t kernel_end[];
extern Task tasks[SF_MAX_THREADS];extern int cpu_currents[SF_MAX_CPUS];extern uint64_t ticks;
extern KernelLock kernel_lock;extern Cpu cpus[SF_MAX_CPUS];
#ifdef SF_HOST_TEST
static unsigned sf_host_cpu_index,sf_host_preempt_calls;
static inline unsigned cpu_index(void){return sf_host_cpu_index;}
#define smp_preempt_all() ((void)sf_host_preempt_calls++)
#define smp_tlb_flush_all() ((void)0)
#define smp_init(b) ((void)(b))
#define apic_eoi() ((void)0)
/* 宿主用例可调整模拟在线核数，覆盖唤醒选核与跨核迁移。 */
extern unsigned sf_host_online_cpus;
static inline unsigned smp_online(void){return sf_host_online_cpus;}
static inline unsigned smp_online_mask(void){unsigned n=sf_host_online_cpus;if(n>SF_MAX_CPUS)n=SF_MAX_CPUS;return n?((1u<<n)-1u):1u;}
#else
unsigned cpu_index(void);void smp_preempt_all(void);void smp_tlb_flush_all(void);
void smp_init(SfBootInfo*);void apic_eoi(void);unsigned smp_online(void);unsigned smp_online_mask(void);
#endif
/* 主线程承载进程级状态：能力、页/能力/线程/CPU 配额、设备绑定。 */
static inline Task *task_main(Task*t){return &tasks[t->main_slot];}
static inline const Task *task_main_c(const Task*t){return &tasks[t->main_slot];}
#define current (cpu_currents[cpu_index()])
/* 空闲时才抢票，避免每次计时中断都排在被宿主停调的 vCPU 后面。
 * 观察到一轮交接后直接取尾票。已经发出的票始终按顺序服务。
 * 这里只分配号码，进入临界区前仍须以 acquire 读取 serving。 */
static inline int kernel_lock_reserve(KernelLock *lock, uint32_t first, uint32_t *ticket){
 uint32_t serving=__atomic_load_n(&lock->serving,__ATOMIC_RELAXED);
 if((uint32_t)(serving-first)>=SF_MAX_CPUS){
  *ticket=__atomic_fetch_add(&lock->ticket,1u,__ATOMIC_RELAXED);
  return 1;
 }
 if(__atomic_load_n(&lock->ticket,__ATOMIC_RELAXED)!=serving)return 0;
 if(!__atomic_compare_exchange_n(&lock->ticket,&serving,serving+1u,0,
                                 __ATOMIC_RELAXED,__ATOMIC_RELAXED))return 0;
 *ticket=serving;
 return 1;
}
#ifdef SF_HOST_TEST
static inline void kernel_lock_acquire(void){}
static inline void kernel_lock_release(void){}
#else
static inline void kernel_lock_acquire(void){
 __asm__ volatile("cli" ::: "memory");
 uint32_t first=__atomic_load_n(&kernel_lock.serving,__ATOMIC_RELAXED),t;
 /* 极端停调可能使 32 位交接差值整圈回绕。即便看不到进展，
  * 也只作有限次尝试。出票之后仍要等持锁者实际释放。 */
 for(uint32_t spins=0;!kernel_lock_reserve(&kernel_lock,first,&t);spins++){
  if(spins==(1u<<20)-1u){t=__atomic_fetch_add(&kernel_lock.ticket,1u,__ATOMIC_RELAXED);break;}
  __asm__ volatile("pause");
 }
 while(__atomic_load_n(&kernel_lock.serving,__ATOMIC_ACQUIRE)!=t)__asm__ volatile("pause");
}
static inline void kernel_lock_release(void){__atomic_fetch_add(&kernel_lock.serving,1,__ATOMIC_RELEASE);}
#endif
static inline unsigned task_caps_used(const Task*t){const Task*m=task_main_c(t);unsigned count=0;for(unsigned i=0;i<SF_CAP_LIMIT_MAX;i++)if(m->caps[i].endpoint)count++;return count;}
void serial(const char*);void hex(uint64_t);void panic(const char*);
/* 有界启动日志：serial() 文本按行入库，PID1 经 SYS_BOOTLOG 取快照；panic
 * 落点写入固定记录并把寄存器与最近日志输出到串口。 */
void bootlog_level(uint8_t);void bootlog_write(const char*);uint32_t bootlog_snapshot(void);const char*bootlog_buffer(void);
void bootlog_panic(const char*,const Frame*,uint64_t,uint64_t,uint64_t);void panic_frame(const char*,const Frame*);
void console_irq(void);long console_read(void);
void console_fb_init(uint64_t,uint64_t,uint32_t,uint32_t,uint32_t,uint32_t);
void pointer_aux_irq(void);
long pointer_aux_io(uint64_t,uint64_t);long pointer_event_read(int);
void arch_init(void);void arch_pit_start(void);void arch_cpu_init(unsigned);void arch_load_idt(void);void arch_task(Task*);void arch_set_fs(uint64_t);void arch_save(Task*);void arch_enter(Frame*) __attribute__((noreturn));
/* 空闲等待：enter_idle 切换到每 CPU 独立栈并释放全局锁，idle_loop 在
 * sti;hlt 后重新抢占全局锁调度；两者都不返回。 */
void idle_loop(void) __attribute__((noreturn));
void enter_idle(uint64_t,int*,uint64_t) __attribute__((noreturn));
void *page_alloc(uint32_t);uint64_t page_physical(const void*);
void page_free_phys(uint32_t,uint64_t);void pages_free(uint32_t);uint64_t space_new(uint32_t);
/* 动态页框池：启动期从固件可用内存发现，分配单位 4 KiB。 */
#define SF_RAM_MAP_LIMIT (8ull<<30)
#define SF_PHYSICAL_FRAME_LIMIT (SF_RAM_MAP_LIMIT/SF_FRAME_BYTES)
void memory_init(const SfBootInfo*);int memory_plan(const SfBootInfo*,SfMemoryPlan*);
uint32_t page_pool_total(void);uint32_t page_pool_free(void);uint32_t page_pool_used(void);
uint32_t capacity_task_budget(void);
int space_map(Task*,uint64_t,uint64_t,uint32_t);int user_range(Task*,uint64_t,uint64_t,int);
int space_lookup(Task*,uint64_t,uint64_t*);
int copy_in(Task*,void*,uint64_t,size_t);int copy_out(Task*,uint64_t,const void*,size_t);
int space_unmap_range(Task*,uint64_t,uint64_t);int user_exec(Task*,uint64_t);
long space_map_anon(Task*,uint64_t,uint64_t);
/* 共享内存机制：内核只维护槽位/页/授权，策略由 PID1 与模块决定。 */
long shm_syscall(uint64_t,uint64_t,uint64_t,uint64_t);void shm_release_pid(uint32_t);
void space_apic_init(void);uint64_t space_ap_cr3(void);int space_ioapic_init(void);
int space_fb_init(uint64_t,uint64_t);
int task_new(const SfLoadPlan*,int);int task_new_limited(const SfLoadPlan*,int,uint32_t);void task_dead(Task*,int);Frame *schedule(void);
/* Linux 兼容入口的注册与保存帧校验；注册只允许在主线程进行一次。 */
int sf_compat_register(Task*,uint64_t,uint64_t,uint64_t,uint64_t);int sf_compat_frame_valid(const Frame*);
int task_schedulable(const Task*);void task_wake(Task*);void task_kill(uint32_t,int);void cpu_account(void);void cpu_window_reset(void);
/* 每 CPU 运行队列：未运行的 READY 任务由 task_wake/创建路径入队，调度选中
 * 或阻塞/退出时出队；affinity 位图限定可运行的 CPU 集合。 */
#define SF_CPU_AFFINITY_ALL ((1u<<SF_MAX_CPUS)-1u)
void sched_enqueue(Task*);void sched_dequeue(Task*);void sched_reset(void);
long ipc_syscall(uint64_t,uint64_t,uint64_t,uint64_t);void ipc_cleanup(Task*);
void ipc_stats_snapshot(SfIpcStats*);
int ipc_grant(Task*,Task*,uint32_t,uint32_t);void ipc_deadlines(void);
long pci_read(uint64_t,uint64_t);long device_io(Task*,uint64_t,uint64_t,uint64_t);
int device_grant(Task*,uint32_t,uint32_t,SfBootArgs*);int device_release(Task*);
void device_forget(Task*);
void device_init(SfBootInfo*);void device_poll(void);int device_status(SfDmaStatus*);
void device_irq_init(void);int device_irq_acquire(Task*);int device_irq_release(Task*);
int device_irq_wait(Task*,uint32_t);void device_irq_vector(void);
int space_mmio_init(uint64_t);
int space_device_mmio(uint64_t);int space_map_mmio(Task*,uint64_t,uint64_t);
int space_map_fb(Task*,uint64_t,uint64_t,uint64_t);
void iommu_init(SfBootInfo*);unsigned iommu_mode(void);
/* 平台时间与电源：UEFI 基线、三时钟域、原始 RTC 与回退重启。 */
void clock_init(SfBootInfo*);int clock_get(uint32_t,SfClockTime*);
int clock_anchor(uint64_t,int32_t);int clock_platform(SfPlatformInfo*);
long platform_port(Task*,uint64_t,uint64_t,uint64_t);int clock_allowed(const Task*);
int platform_reboot(void);
int iommu_grant(uint32_t,uint64_t,uint64_t*);int iommu_revoke(uint32_t);int iommu_active(void);
int iommu_fault(uint32_t*,uint32_t*,uint64_t*);
static inline void outb(uint16_t p,uint8_t v){__asm__ volatile("outb %0,%1"::"a"(v),"Nd"(p));}
static inline uint8_t inb(uint16_t p){uint8_t v;__asm__ volatile("inb %1,%0":"=a"(v):"Nd"(p));return v;}
#endif
