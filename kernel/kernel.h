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
/* Task.cpu 兼作"运行所有权字"（K1.8）：本核调度器用 CAS 从 TASK_CPU_NONE
 * 认领到自己的核编号，终结路径用 CAS 把 TASK_CPU_NONE 置成 TASK_CPU_GONE。
 * 两侧对同一个字的 CAS 是唯一仲裁点，因此 schedule() 不必再持内核锁：终结方
 * 只有拿到 GONE（或看到本来就是 GONE）才能断定该线程不会再被任何核切进用户
 * 态；仍被某核拥有时它让出内核锁等那台核在 schedule() 里归还。 */
#define TASK_CPU_NONE (-1)
#define TASK_CPU_GONE (-2)
/* 任务状态字被其他核的调度器无锁读取，读写统一走这两个入口：写入用释放语义、
 * 读取用获取语义，编译器因而不会把"状态是否可运行"的判断提到认领 CAS 之前，
 * 也不会把终结方的状态写入沉到 CAS 之后。 */
static inline void task_state_store(Task*t,uint32_t state){__atomic_store_n(&t->state,state,__ATOMIC_RELEASE);}
static inline uint32_t task_state_load(const Task*t){return __atomic_load_n(&t->state,__ATOMIC_ACQUIRE);}
/* 每 CPU 运行态；cpu_index() 经 GS_BASE 定位本核。ticks 是本核本地定时器
 * 已经历的滴答数（只用于本核抢占与诊断），全局墙钟仍是 ticks。 */
typedef struct {uint32_t index,apic_id,online,bsp;uint64_t boot_stack,ticks;} Cpu;
/* 锁序等级：数值越大越内层。获取时新等级必须严格大于本 CPU 已持有的所有
 * 等级，违反即 panic（见 lock_spin）。内核锁恒为最外层；子系统锁（IPC/SHM/
 * 设备/时钟）同为 2 级、彼此不得嵌套；调度、页池、控制台依次更内层，因此
 * 子系统可以在持锁期间调页池/调度/输出，反向不允许。rank 记录在锁上。 */
enum {LOCK_RANK_KERNEL=1,LOCK_RANK_SUBSYSTEM=2,LOCK_RANK_SCHED=3,LOCK_RANK_MEMORY=4,LOCK_RANK_CONSOLE=5};
typedef struct {uint32_t ticket,serving,rank;} KernelLock;
/* UEFI 传递的内存描述符（与 boot/efi_stub 的 SfBootInfo.memory_map 对齐）。 */
typedef struct {uint64_t physical,virtual_address,pages,attribute;uint32_t type,reserved;} BootMemory;
/* 启动期可用内存规划：只统计身份映射窗口 (<1 GiB) 内、低 1 MiB 以上的
 * 可回收区间（EfiConventionalMemory=7 与 ExitBootServices 后的 BootServices 3/4），
 * 并排除内核镜像自身。 */
typedef struct {uint64_t bytes;uint32_t frames,reserved;} SfMemoryPlan;
extern uint8_t kernel_end[];
extern Task tasks[SF_MAX_THREADS];extern int cpu_currents[SF_MAX_CPUS];extern uint64_t ticks;
extern KernelLock kernel_lock,console_lock,page_lock;extern Cpu cpus[SF_MAX_CPUS];
/* 每 CPU 已持锁等级位图：lock_spin/lock_unspin 维护，idle 路径经 enter_idle
 * 的汇编入口时位图已经是干净的（schedule 在切空闲栈前放开调度锁）。 */
extern uint32_t lock_held[SF_MAX_CPUS];
/* 中断向量编号：IDT 建立、APIC/IOAPIC 配置、SMP IPI 与每 CPU 定时器
 * 共用这一份，避免同一向量在调度与定时器之间被复用。 */
enum {
 VEC_NM=7,                /* #NM：CR0.TS 触发，惰性 FPU 切换的装填点 */
 VEC_PIT_TIMER=32,        /* BSP 兜底：8259/IOAPIC 投递的 PIT 滴答 */
 VEC_SERIAL=36,           /* 串口输入 */
 VEC_DEVICE_IRQ=0x50,     /* IOAPIC 固定投递的 PCI INTx */
 VEC_PREEMPT_IPI=0x70,    /* 跨核抢占 IPI：只重调度，不计时 */
 VEC_RESCHEDULE_IPI=0x71, /* 重调度与 TLB 失效 IPI（重载 CR3） */
 VEC_APIC_TIMER=0x72,     /* 每 CPU 本地 LAPIC 周期定时器 */
 VEC_SYSCALL=128,         /* 原生系统调用 */
 VEC_COMPAT_SYSCALL=0x81, /* Linux 兼容翻译器上行调用 */
 VEC_SPURIOUS=255,        /* LAPIC 伪中断 */
};
/* x2APIC 的两种编码放在头里由宿主用例直接验证：寄存器全部搬到
 * MSR 0x800+reg/16（xAPIC 的 MMIO 偏移右移 4 位），ICR 由两个 32 位寄存器
 * 合成单个 64 位 MSR 0x830，目的 APIC ID 落在高 32 位。 */
static inline uint32_t sf_apic_msr(uint32_t reg){return 0x800u+(reg>>4);}
static inline uint64_t sf_x2apic_icr(uint32_t id,uint32_t low){return((uint64_t)id<<32)|low;}
#ifdef SF_HOST_TEST
/* 宿主用例可调整模拟在线核数与当前核，覆盖唤醒选核、跨核迁移与
 * 每 CPU 定时器记账。 */
extern unsigned sf_host_online_cpus;extern unsigned sf_host_current_cpu;
static inline unsigned cpu_index(void){return sf_host_current_cpu;}
#define smp_preempt_all() ((void)0)
#define smp_preempt_cpu(c) ((void)0)
#define smp_preempt_mask(m) ((void)0)
#define smp_tlb_flush_mask(m) ((void)0)
#define smp_report_ipi() ((void)0)
#define smp_init(b) ((void)(b))
#define apic_eoi() ((void)0)
static inline unsigned smp_online(void){return sf_host_online_cpus;}
static inline unsigned smp_online_mask(void){unsigned n=sf_host_online_cpus;if(n>SF_MAX_CPUS)n=SF_MAX_CPUS;return n?((1u<<n)-1u):1u;}
#else
unsigned cpu_index(void);void smp_preempt_all(void);void smp_init(SfBootInfo*);void apic_eoi(void);unsigned smp_online(void);unsigned smp_online_mask(void);
/* 定向 IPI：抢占只踢目标核/掩码，TLB 失效只踢正在跑该地址空间的核。 */
void smp_preempt_cpu(unsigned cpu);void smp_preempt_mask(uint64_t mask);void smp_tlb_flush_mask(uint64_t mask);
void smp_report_ipi(void);
#endif
/* 主线程承载进程级状态：能力、页/能力/线程/CPU 配额、设备绑定。 */
static inline Task *task_main(Task*t){return &tasks[t->main_slot];}
static inline const Task *task_main_c(const Task*t){return &tasks[t->main_slot];}
/* 正在运行 pid 任一线程的 CPU 掩码：终结、亲和/预算变更与地址空间失效
 * 只需要踢这些核。调用方持内核锁，逐槽读 cpu 字段是稳定的。 */
static inline uint64_t task_cpu_mask(uint32_t pid){
 uint64_t m=0;for(unsigned i=0;i<SF_MAX_THREADS;i++){const Task*x=&tasks[i];if(x->pid==pid&&x->cpu>=0&&x->cpu<SF_MAX_CPUS)m|=1ull<<(unsigned)x->cpu;}
 return m;
}
#define current (cpu_currents[cpu_index()])
static inline unsigned task_caps_used(const Task*t){const Task*m=task_main_c(t);unsigned count=0;for(unsigned i=0;i<SF_CAP_LIMIT_MAX;i++)if(m->caps[i].endpoint)count++;return count;}
void serial(const char*);void hex(uint64_t);void panic(const char*);
/* 锁序判定：held 是本 CPU 已持等级的位图，新等级必须严格大于其中最高的
 * 一个，即 held 在 rank 及其以上的位全为 0（同等级重入也判为乱序）。 */
static inline int lock_order_ok(uint32_t held,uint32_t rank){return rank&&rank<32u&&!(held>>rank);}
#ifdef SF_HOST_TEST
#define lock_wait() ((void)0)
#else
#define lock_wait() __asm__ volatile("pause" ::: "memory")
#endif
/* ticket 自旋锁：先核对锁上登记的等级与锁序，再排队等 serving 放行，最后把
 * 本 CPU 的持锁等级记入位图。断言在宿主与真机构建都编译进来，乱序获取直接
 * panic，而不是留到运行期变成死锁。 */
static inline void lock_spin(KernelLock*l,uint32_t rank){
 unsigned c=cpu_index();if(c>=SF_MAX_CPUS)c=0;
 if(l->rank!=rank||!lock_order_ok(lock_held[c],rank))panic("lock order violation");
 uint32_t t=__atomic_fetch_add(&l->ticket,1,__ATOMIC_ACQUIRE);
 while(__atomic_load_n(&l->serving,__ATOMIC_ACQUIRE)!=t)lock_wait();
 lock_held[c]|=1u<<rank;
}
static inline void lock_unspin(KernelLock*l){
 unsigned c=cpu_index();if(c>=SF_MAX_CPUS)c=0;
 lock_held[c]&=~(1u<<l->rank);
 __atomic_fetch_add(&l->serving,1,__ATOMIC_RELEASE);
}
/* 页池锁：帧位图、属主表、分配游标与空闲计数的唯一写者。宿主用例单线程直接
 * 读写池（与 kernel_lock 的空实现一致），真机构建才真正取用；调用方仍持内核
 * 锁，这一步只把池元数据从全局锁的职责里摘出来，也是后续让分配路径脱离全局
 * 锁的前提。 */
#ifdef SF_HOST_TEST
#define page_lock_acquire() ((void)0)
#define page_lock_release() ((void)0)
/* 子系统锁（IPC/SHM/设备/时钟）与调度锁同理：宿主用例单线程直接读写表。 */
#define subsys_lock_acquire(l) ((void)0)
#define subsys_lock_release(l) ((void)0)
#define sched_lock_acquire() ((void)0)
#define sched_lock_release() ((void)0)
/* 宿主用例没有真 TLB：失效代数只影响 arch_cr3_load 的跳过判定，无需要素。 */
#define arch_tlb_bump() ((void)0)
#else
#define page_lock_acquire() lock_spin(&page_lock,LOCK_RANK_MEMORY)
#define page_lock_release() lock_unspin(&page_lock)
#define subsys_lock_acquire(l) lock_spin(&(l),LOCK_RANK_SUBSYSTEM)
#define subsys_lock_release(l) lock_unspin(&(l))
#define sched_lock_acquire() lock_spin(&sched_lock,LOCK_RANK_SCHED)
#define sched_lock_release() lock_unspin(&sched_lock)
void arch_tlb_bump(void);
#endif
#ifdef SF_HOST_TEST
/* 宿主用例单线程跑调度路径，全局锁保持空实现（避免用例里不成对的
 * acquire/release 造成假自旋）；锁序规则本身由 test_lock_order 直接驱动
 * lock_spin/lock_unspin 验证。 */
static inline void kernel_lock_acquire(void){}
static inline void kernel_lock_release(void){}
#else
static inline void kernel_lock_acquire(void){__asm__ volatile("cli" ::: "memory");lock_spin(&kernel_lock,LOCK_RANK_KERNEL);}
static inline void kernel_lock_release(void){lock_unspin(&kernel_lock);}
#endif
/* 有界启动日志：serial() 文本按行入库，PID1 经 SYS_BOOTLOG 取快照；panic
 * 落点写入固定记录并把寄存器与最近日志输出到串口。 */
void bootlog_level(uint8_t);void bootlog_write(const char*);uint32_t bootlog_snapshot(void);const char*bootlog_buffer(void);
void bootlog_panic(const char*,const Frame*,uint64_t,uint64_t,uint64_t);void panic_frame(const char*,const Frame*);
void console_irq(void);long console_read(void);
void console_fb_init(uint64_t,uint64_t,uint32_t,uint32_t,uint32_t,uint32_t);
void pointer_aux_irq(void);
long pointer_aux_io(uint64_t,uint64_t);long pointer_event_read(int);
void arch_init(void);void arch_cpu_init(unsigned);void arch_load_idt(void);void arch_task(Task*);void arch_set_fs(uint64_t);void arch_cr3_load(uint64_t);void arch_cr3_forget(void);void arch_cr3_forget_all(void);void arch_mm_report(void);void arch_fpu_detach(Task*);int arch_fpu_fault(Task*);void arch_fpu_release(void);void arch_fpu_report(void);void arch_enter(Frame*) __attribute__((noreturn));
/* 空闲等待：enter_idle 切换到每 CPU 独立栈（schedule 已放开调度锁，空闲路径
 * 不持任何内核锁），idle_loop 在 sti;hlt 后直接调 schedule 选任务；两者都不
 * 返回。 */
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
int task_schedulable(const Task*,unsigned);void task_wake(Task*);void task_kill(uint32_t,int);void cpu_account(void);void cpu_window_reset(void);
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
int device_irq_wait(Task*,uint32_t);void device_irq_vector(int);void device_irq_report(void);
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
