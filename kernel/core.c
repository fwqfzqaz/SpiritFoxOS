#include "kernel.h"
#include "arguments.h"
#include "pid.h"
/* Core 0 微内核主逻辑：任务表、启动校验、系统调用分发与中断调度。
 * 内核不解析路径/ELF/CBOR/包格式，只提供内存、IPC、设备与 ACPI/VT-d 机制。 */
Task tasks[SF_MAX_THREADS];int cpu_currents[SF_MAX_CPUS];uint64_t ticks;
/* 等待者查找的扫描上界：定义在 ipc.c（只 include ipc.c 的宿主用例保持整表
 * 扫描），槽位分配时抬高。槽位总是取最低空位，所以"曾用到的最高槽 +1"覆盖
 * 全部在用槽；否则每次唤醒都要扫 1024 个空槽，整段还在内核锁里。 */
extern unsigned sf_task_scan;
static void task_scan_touch(unsigned slot){if(slot+1>sf_task_scan)sf_task_scan=slot+1;}
/* 锁实例与每 CPU 持锁等级位图：kernel_lock 恒在最外层（等级 1），控制台锁
 * 只在它之下获取（等级 2，见 arch.c serial()）。 */
KernelLock kernel_lock={0,0,LOCK_RANK_KERNEL},console_lock={0,0,LOCK_RANK_CONSOLE},page_lock={0,0,LOCK_RANK_MEMORY};
uint32_t lock_held[SF_MAX_CPUS];
/* 控制台快路径计数：串口输入中断与 PID1 的 SYS_CONSOLE_READ 各走了多少次
 * 不持全局锁的入口；关机前随 IPI 构成一起打印，供 E2 断言快路径真的在用。 */
static uint32_t console_fast_irq,console_fast_read;
/* SYS_YIELD 免锁快路径的计数（K1.8 第七片）：让出时间片不改任何内核状态，
 * 调度只需调度锁，因此这条路径完全不取内核锁。 */
static uint64_t core_fast_yield;
static uint64_t cpu_window_end;
/* 每 CPU 运行队列按"有效优先级"分级：0..SF_PRIORITY_MAX 四级各一张 1024 位
 * 位图，最后一级 RQ_LEVEL_OFF 收容当前不可选择的线程（CPU 预算耗尽或级别
 * 越界）。选下一个线程只从最高级往下找第一个非空位图，代价固定为
 * (SF_PRIORITY_MAX+1)×RQ_WORDS 次字检查，与就绪线程数无关。
 * 老化晋升的到期滴答放进 RQ_AGING_SLOTS 槽环：一次就绪最多晋升
 * SF_PRIORITY_MAX 次、相邻期限相差 4 滴答，跨度 ≤12，故每滴答只需处理到期
 * 槽，摊还 O(1)。count 供唤醒选核与空闲迁移比较负载。
 * 1024 槽不能放在 16 KiB 内核栈上；调度时只持调度锁（K1.8 第六片起不再取
 * 内核锁），计数与位图都按 CPU 分开维护。 */
#define RQ_WORDS (SF_MAX_THREADS/64)
#define RQ_LEVEL_OFF (SF_PRIORITY_MAX+1)
#define RQ_LEVELS (SF_PRIORITY_MAX+2)
#define RQ_AGING_SLOTS 16
typedef struct {uint64_t level[RQ_LEVELS][RQ_WORDS];uint64_t aging[RQ_AGING_SLOTS][RQ_WORDS];uint32_t count;uint64_t aged;} RunQueue;
static RunQueue runqueues[SF_MAX_CPUS];
#ifdef SF_HOST_TEST
/* 选择代价计数：宿主用例用它证明位图选择的字检查次数与就绪线程数无关。 */
static uint32_t rq_pick_words;
#define RQ_COUNT(n) (rq_pick_words+=(n))
#else
#define RQ_COUNT(n) ((void)0)
#endif
/* 运行队列锁（等级 3）：每 CPU 队列的分级位图、老化环与计数由它独占，写入
 * 落点是 rq_place/rq_bit_clear 这两个最底层原语；上层（rq_push、rq_pull、
 * rq_age、rq_readmit、schedule）只组合它们，不会同级重入。rq_pick/rq_steal
 * 是无锁读取，容忍与他核入队并发——漏掉的槽位下一轮会被自愈摘掉。宿主用例
 * 单线程，不经锁。 */
#ifndef SF_HOST_TEST
static KernelLock sched_lock={0,0,LOCK_RANK_SCHED};
#endif
/* 每 CPU"上一次换出、所有权还没交还"的槽位（-1 表示没有）。换出时本核仍在该
 * 线程的内核栈上，交还所有权会让别的核立刻认领同一线程、两台核共用一条 kstack，
 * 因此先记在这里，等下一次进 schedule()（那时本核已换到另一条栈或空闲栈）再交还。 */
static int stale[SF_MAX_CPUS];
static uint32_t next_pid=1;static uint64_t bundle_phys,bundle_bytes,boot_cr3;
/* 唤醒/创建路径的入队 + 定向踢核；定义在运行队列之后，这里先声明。 */
static void sched_enqueue_kick(Task*t);
/* Framebuffer：固件提供的显示内存，经 PID1 授权后可被单一客户端映射。 */
static uint64_t fb_physical,fb_bytes,fb_width,fb_height,fb_pitch;
static uint32_t fb_bpp,fb_grant_pid;
/* One pending spawn approval with an immutable copy of the image bytes. */
static struct {
 uint32_t target,ticket,pages,bytes;
 SfLoadPlan plan;
 uint8_t image[256*1024];
} spawn_grant;
static uint32_t spawn_ticket_seq;
static void kill_process(uint32_t,int);
static int futex_wake(uint32_t,uint64_t,uint32_t);
/* 认领一个就绪线程：把运行所有权从"未拥有"CAS 到本核编号；已经属于本核的
 * （抢占窗口里又把自己选回来）直接沿用。成功后再复查状态与亲和，任一项不
 * 成立就当场归还。所有选择路径都必须经这一步才能把线程切进用户态，因此终结
 * 侧的 CAS(NONE→GONE) 不会与"刚被切进去的线程"赛跑。acquire/release 语义
 * 同时保证线程上一次保存的返回帧对下一个核可见。 */
static int task_claim(Task*t,unsigned ci){
 int32_t expect=TASK_CPU_NONE;
 if(__atomic_load_n(&t->cpu,__ATOMIC_ACQUIRE)!=(int32_t)ci){
  if(!__atomic_compare_exchange_n(&t->cpu,&expect,(int32_t)ci,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return 0;
 }
 if(task_state_load(t)!=T_READY||!(t->affinity&(1u<<ci))){__atomic_store_n(&t->cpu,TASK_CPU_NONE,__ATOMIC_RELEASE);return 0;}
 return 1;
}
/* 归还运行所有权：只由拥有它的那台核调用。调用点必须保证本核已经不在该线程
 * 的内核栈上，否则另一台核会立刻认领同一线程、两台核共用一个 kstack（见
 * schedule() 里的 stale 延迟归还）。 */
static void task_release(Task*t){__atomic_store_n(&t->cpu,TASK_CPU_NONE,__ATOMIC_RELEASE);}
/* 终结仲裁：只有 CAS(NONE→GONE) 成功（或本来就是 GONE）才算"该线程已停"。
 * 仍被某核拥有时返回 0，调用方让出内核锁等那台核自己让出——终结方从不强行
 * 清空别人的所有权，否则两台核会同时"拥有"同一个线程的栈。 */
static int task_stop_claim(Task*t){
 for(;;){
  int32_t v=__atomic_load_n(&t->cpu,__ATOMIC_ACQUIRE);
  if(v==TASK_CPU_GONE)return 1;
  if(v!=TASK_CPU_NONE)return 0;
  int32_t expect=TASK_CPU_NONE;
  if(__atomic_compare_exchange_n(&t->cpu,&expect,TASK_CPU_GONE,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return 1;
 }
}

/* 中断向量编号见 kernel.h：定时器、IPI 与系统调用共用同一份定义。 */
/* UEFI 传递的内存描述符结构见 kernel.h（BootMemory）。 */
extern uint8_t kernel_end[];
/* 校验 [start,start+bytes) 是否落在固件标记为可用（type 1/2）且预留的内存区间内，
 * 同时强制低于 1 GiB 线——内核只信任固件已保留的低端内存。 */
static int boot_memory(SfBootInfo*b,uint64_t start,uint64_t bytes){
 if(start>=0x40000000ull||!bytes||bytes>0x40000000ull-start)return 0;
 BootMemory*map=(void*)b->memory_map;for(uint64_t i=0;i<b->memory_map_entry_count;i++){BootMemory*m=&map[i];if(m->pages>UINT64_MAX/4096)continue;uint64_t n=m->pages*4096;if((m->type==1||m->type==2)&&start>=m->physical&&start-m->physical<=n&&bytes<=n-(start-m->physical))return 1;}return 0;
}
/* 校验装载计划：尺寸/段数/基址/参数包合法性，段对齐与边界（写入必须落在
 * 镜像窗口内）、段间页对齐互斥重叠检查、入口点必须落在可执行段（flags==5）内。
 * 有父任务时源数据必须位于父任务用户区间；无父任务（bootstrap）时源数据必须
 * 位于 1 GiB 以下的内核保留区。任何越界或重叠都拒绝——这是进程装载的唯一入口。 */
static int valid_plan(const SfLoadPlan*p,Task*parent){
 if(p->size!=sizeof(*p)||!p->count||p->count>16||!sf_image_base_valid(p->image_base)||sf_arguments_validate(&p->arguments)||p->grant_device>65536||(p->device_rights&~(SF_DEVICE_WRITE|SF_DEVICE_MEMORY_BAR0))||(!p->grant_device&&p->device_rights))return 0;int entry=0;
 for(unsigned i=0;i<p->count;i++){const SfLoadSegment*s=&p->segments[i];
  if((s->rva&4095)||s->data>UINT64_MAX-s->bytes||!s->bytes||s->bytes>SF_IMAGE_MAX||s->reserved)return 0;
  /* bytes is the complete zero-extended segment, supplied by the loader. */
  if(s->rva>=SF_IMAGE_MAX||s->bytes>SF_IMAGE_MAX-s->rva||(s->flags!=1&&s->flags!=3&&s->flags!=5))return 0;
  if(parent&&!user_range(parent,s->data,s->bytes,0))return 0;
  if(!parent&&(s->data>0x40000000ull||s->bytes>0x40000000ull-s->data||s->data<(uint64_t)kernel_end))return 0;
  uint64_t end=(s->rva+s->bytes+4095)&~4095ull;
  for(unsigned j=0;j<i;j++)if(s->rva<((p->segments[j].rva+p->segments[j].bytes+4095)&~4095ull)&&p->segments[j].rva<end)return 0;
  if(s->flags==5&&p->entry>=s->rva&&p->entry-s->rva<s->bytes)entry=1;
 }return entry;
}
/* 槽位可否复用：空或已死，并且没有哪台核还把它当成"正在运行的线程"。后者是
 * 拆掉内核锁之后必须显式检查的一条：退出线程的内核栈要等本核在 schedule()
 * 里真正换栈之后才算空闲，而新任务初始化会 memset 整个 kstack——若此时那台核
 * 还在用自己的返回地址，就会把正在执行的代码路径一起清掉。cpu_currents 由
 * 拥有它的核在换栈那一刻（而不是一进门）更新，读到的槽位号就是"仍在用栈"的
 * 证据。 */
static int task_slot_free(int slot){
 if(task_state_load(&tasks[slot])!=T_EMPTY&&task_state_load(&tasks[slot])!=T_DEAD)return 0;
 for(unsigned c=0;c<SF_MAX_CPUS;c++)if(cpu_currents[c]==slot)return 0;
 return 1;
}
/* 创建任务（带私有页预算）：分配 PID 与任务槽、建立独立页表、逐页复制/清零
 * 已校验的镜像段、铺设用户栈与参数页，按计划授予 manager/service/设备能力。
 * 失败路径必须完整回滚（设备释放、IPC 清理、页表与页归还），并标记 T_DEAD。 */
static int task_new_validated(const SfLoadPlan*p,Task*parent,int bootstrap,uint32_t pages){
 uint64_t image_base=p->image_base?p->image_base:SF_BASE;
 int result=SF_NO_SPACE;
 unsigned procs=0;for(unsigned i=0;i<SF_MAX_THREADS;i++)if(tasks[i].main&&(tasks[i].state==T_READY||tasks[i].state==T_BLOCKED))procs++;
 if(!bootstrap&&procs>=capacity_task_budget())return SF_NO_SPACE;
 int slot=-1;for(unsigned i=0;i<SF_MAX_THREADS;i++)if(task_slot_free((int)i)){slot=i;break;}if(slot<0)return SF_NO_SPACE;
 task_scan_touch((unsigned)slot);
 long pid=sf_pid_take(&next_pid);if(pid<0)return (int)pid;
 Task*t=&tasks[slot];/* Preserve capability generations across slot reuse. */
 for(unsigned i=0;i<32;i++)t->caps[i].endpoint=0;t->pid=(uint32_t)pid;t->state=T_EMPTY;t->device_io=0;t->device_bdf=0;t->device_fault=0;t->device_modern=0;t->device_kind=0;t->device_slot=UINT32_MAX;t->irq_waiting=0;t->platform_rtc=0;
 t->priority=SF_PRIORITY_DEFAULT;t->cap_limit=SF_CAP_LIMIT_MAX;t->page_limit=pages;t->page_count=0;t->ready_since=ticks;
 t->tid=1;t->main=1;t->main_slot=(uint32_t)slot;t->thread_slot=0;t->cpu=-1;
 t->affinity=SF_CPU_AFFINITY_ALL;t->rq_cpu=-1;
 t->thread_limit=SF_THREAD_LIMIT_MAX;t->thread_count=1;t->thread_slots=1;t->next_tid=1;t->cpu_budget=0;t->cpu_used=0;
 t->compat_handler=0;t->compat_frame=0;t->compat_nested=0;t->compat_flags=0;
 t->fs_base=0;t->compat_stack=0;t->clear_tid=0;t->wait_futex=0;
 /* FXSAVE64 layout: empty x87 tags, zero physical payloads/XMM/pointers,
  * default round-to-nearest controls. FNINIT alone leaves data registers. */
 /* The admitted/reused slot is not the live parent kernel stack.
  * Clear retained bytes here; never erase an exiting task on its active stack. */
 memset(t->kstack,0,sizeof(t->kstack));
 memset(t->fxstate,0,sizeof(t->fxstate));t->fxstate[0]=0x7f;t->fxstate[1]=3;t->fxstate[24]=0x80;t->fxstate[25]=0x1f;
 t->cr3=space_new(t->pid);if(!t->cr3)goto fail;
 for(unsigned i=0;i<p->count;i++){const SfLoadSegment*s=&p->segments[i];for(uint64_t off=0;off<s->bytes;off+=4096){void*page=page_alloc(t->pid);if(!page||space_map(t,image_base+s->rva+off,page_physical(page),s->flags))goto fail;size_t n=s->bytes-off;if(n>4096)n=4096;if(parent){if(copy_in(parent,page,s->data+off,n))goto fail;}else memcpy(page,(void*)(s->data+off),n);}}
 for(uint64_t off=4096;off<=65536;off+=4096){void*page=page_alloc(t->pid);if(!page||space_map(t,SF_STACK-off,page_physical(page),3))goto fail;}
 void*arg_page=page_alloc(t->pid);if(!arg_page||space_map(t,SF_ARGS,page_physical(arg_page),1))goto fail;
 SfBootArgs*args=arg_page;args->size=sizeof(*args)+p->arguments.bytes;args->abi_major=1;args->pid=t->pid;args->stdout_cap=1;args->stderr_cap=1;
 args->argc=p->arguments.count;args->envc=p->arguments.env_count;
 if(args->argc)args->argv_offset=sizeof(*args);if(args->envc)args->env_offset=sizeof(*args)+args->argc*4;
 if(p->arguments.bytes)memcpy((uint8_t*)args+sizeof(*args),p->arguments.data,p->arguments.bytes);
 if(bootstrap||p->grant_bundle){for(uint64_t off=0;off<bundle_bytes;off+=4096)if(space_map(t,SF_BUNDLE+off,bundle_phys+off,1))goto fail;args->bundle=SF_BUNDLE;args->bundle_bytes=bundle_bytes;}
 if(parent){int h;if(p->grant_manager){h=ipc_grant(parent,t,p->grant_manager,RIGHT_SEND);if(h<0)goto fail;args->manager=h;}if(p->grant_service){if(p->service_rights&~7)goto fail;h=ipc_grant(parent,t,p->grant_service,p->service_rights);if(h<0)goto fail;args->service=h;}}
 if(p->grant_device){int r=device_grant(t,p->grant_device,p->device_rights,args);if(r){result=r;goto fail;}}
 t->frame=(Frame*)(t->kstack+sizeof(t->kstack)-sizeof(Frame));memset(t->frame,0,sizeof(Frame));t->frame->rip=image_base+p->entry;t->frame->cs=0x1b;t->frame->ss=0x23;t->frame->rflags=0x202;t->frame->rsp=SF_STACK-8;t->frame->rdi=SF_ARGS;t->frame->rsi=args->size;t->ready_since=ticks;t->state=T_READY;t->exit_status=0;sched_enqueue_kick(t);
 /* sched_enqueue 已对新任务落到的核发出定向抢占 IPI，这里不再广播。 */
 if(bootstrap){serial("[CAP] bootstrap CR3=");hex(t->cr3);serial("\n");}
 return t->pid;
fail: device_release(t);ipc_cleanup(t);arch_cr3_forget_all();pages_free(t->pid);device_forget(t);t->state=T_DEAD;t->exit_status=result;return result;
}
int task_new_limited(const SfLoadPlan*p,int bootstrap,uint32_t pages){
 if(pages>SF_PAGE_LIMIT_MAX)return SF_INVALID;
 Task*parent=bootstrap?0:&tasks[current];
 if(!valid_plan(p,parent)||(!parent&&p->image_base&&p->image_base!=SF_BASE))return SF_INVALID;
 return task_new_validated(p,parent,bootstrap,pages);
}
int task_new(const SfLoadPlan*p,int bootstrap){return task_new_limited(p,bootstrap,SF_PAGE_LIMIT_MAX);}
static void spawn_grant_clear(void){
 memset(spawn_grant.image,0,spawn_grant.bytes);
 memset(&spawn_grant.plan,0,sizeof(spawn_grant.plan));
 spawn_grant.target=spawn_grant.ticket=spawn_grant.pages=spawn_grant.bytes=0;
}
/* 任务终结：释放设备与 IPC，若终结的是当前任务则先切回内核页表再归还其页，
 * 最后遗忘设备绑定；exit_status 供父任务通过 SYS_TASK_STATUS 观测。 */
void task_dead(Task*t,int status){/* 先撤销共享内存引用，再归还页池，避免他进程 PTE 指向已回收页。 */
 if(spawn_grant.target==t->pid)spawn_grant_clear();
 shm_release_pid(t->pid);device_release(t);ipc_cleanup(t);sched_dequeue(t);task_state_store(t,T_DEAD);t->exit_status=status;task_release(t);arch_fpu_detach(t);
#ifndef SF_HOST_TEST
 int ci=(int)cpu_index();if(cpu_currents[ci]>=0&&tasks[cpu_currents[ci]].pid==t->pid)arch_cr3_load(boot_cr3);
#endif
 /* 页表页即将归还页池：同一物理页可能被下一个进程当成新 PML4 复用，所有核
  * 的"已装载 CR3"缓存必须先作废，否则新地址空间会带着旧 TLB 项运行。 */
 arch_cr3_forget_all();pages_free(t->pid);device_forget(t);}
static uint64_t thread_stack(const Task*t){return SF_THREAD_STACK_BASE+(uint64_t)t->thread_slot*SF_THREAD_STACK_BYTES;}
/* 同级线程退出：按 clear_tid 清零并唤醒等待者，再释放自己的栈、兼容帧页
 * 与线程槽，主线程/其他线程继续运行。 */
static void thread_exit(Task*t,int status){
 Task*m=task_main(t);
 if(t->clear_tid&&user_range(t,t->clear_tid,4,1)){uint32_t zero=0;if(!copy_out(t,t->clear_tid,&zero,4))futex_wake(t->pid,t->clear_tid,1);}
 space_unmap_range(t,thread_stack(t),SF_THREAD_STACK_BYTES);
 if(t->compat_frame)space_unmap_range(t,t->compat_frame,SF_PAGE);
 task_state_store(t,T_DEAD);t->exit_status=status;task_release(t);sched_dequeue(t);arch_fpu_detach(t);
 if(m->thread_count)m->thread_count--;
 m->thread_slots&=~(1u<<t->thread_slot);
}
/* 正在运行 pid 任一线程的 CPU 集合见 task_cpu_mask()：终结、亲和变更与
 * 地址空间失效只需要踢这些核，不再无条件广播。 */
/* 进程回收：先让其他 CPU 上的线程停下，再回收主线程与共享页。当前 CPU
 * 若正运行该进程的任一线程，必须先切回内核页表，才能释放共享页表。 */
static void kill_process(uint32_t pid,int status){
 Task*m=0;for(unsigned i=0;i<SF_MAX_THREADS;i++)if(tasks[i].main&&tasks[i].pid==pid&&tasks[i].state!=T_EMPTY){m=&tasks[i];break;}
 if(!m||m->state==T_DEAD)return;int ci=(int)cpu_index();
#ifndef SF_HOST_TEST
 if(cpu_currents[ci]>=0&&tasks[cpu_currents[ci]].pid==pid)arch_cr3_load(boot_cr3);
#endif
 /* 调用方始终持内核锁，因此单份静态列表即可；避免 1024 槽数组压在 16 KiB 内核栈上。 */
 static Task*kill_list[SF_MAX_THREADS];unsigned nk=0;
 for(unsigned i=0;i<SF_MAX_THREADS;i++){
  Task*x=&tasks[i];if(x->pid!=pid||x->state==T_EMPTY||x->state==T_DEAD)continue;
  sched_dequeue(x);task_state_store(x,T_DEAD);x->exit_status=status;
  /* 本核正在运行它就当场用 CAS 取得终止所有权；其余留给下面的仲裁循环。 */
  int32_t expect=ci;
  if(__atomic_compare_exchange_n(&x->cpu,&expect,TASK_CPU_GONE,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))continue;
  kill_list[nk++]=x;
 }
 smp_preempt_mask(task_cpu_mask(pid));
 /* 等对核在 schedule() 里归还所有权：调度器已不持内核锁，因此这里必须让出
  * 内核锁，否则那台核进不了调度、也就永远交不出所有权。 */
 for(unsigned k=0;k<nk;k++){
  for(unsigned spin=0;!task_stop_claim(kill_list[k]);spin++){
   if(spin>10000000u)panic("thread stop timeout");
   kernel_lock_release();__asm__ volatile("pause");kernel_lock_acquire();
  }
 }
 for(unsigned k=0;k<nk;k++){
  if(!kill_list[k]->main){space_unmap_range(kill_list[k],thread_stack(kill_list[k]),SF_THREAD_STACK_BYTES);if(kill_list[k]->compat_frame)space_unmap_range(kill_list[k],kill_list[k]->compat_frame,SF_PAGE);m->thread_slots&=~(1u<<kill_list[k]->thread_slot);if(m->thread_count)m->thread_count--;}
 }
 m->thread_slots=1;m->thread_count=1;task_dead(m,status);
}
/* 可被 cpu 选中的判据：就绪、运行所有权不属于别的核（本核在抢占窗口里保留
 * 的那种归属算"自己的"），且 CPU 预算未耗尽。 */
int task_schedulable(const Task*t,unsigned cpu){
 if(task_state_load(t)!=T_READY)return 0;
 int32_t owner=__atomic_load_n(&t->cpu,__ATOMIC_ACQUIRE);
 if(owner!=TASK_CPU_NONE&&owner!=(int32_t)cpu)return 0;
 const Task*m=task_main_c(t);
 return m->cpu_budget==0||m->cpu_used<m->cpu_budget;
}
void task_kill(uint32_t pid,int status){kill_process(pid,status);}
void task_wake(Task*t){task_state_store(t,T_READY);t->wait_futex=0;t->wait_deadline=0;t->ready_since=ticks;sched_enqueue_kick(t);}
void cpu_account(void){int c=cpu_currents[cpu_index()];if(c<0)return;Task*m=task_main(&tasks[c]);if(m->cpu_budget&&m->cpu_used<UINT64_MAX)m->cpu_used++;}
/* 预算窗口重置：所有主线程已用计数清零后，因预算耗尽落进不可选级的排队线程
 * 要在本窗口重新可选，因此紧跟着重分级（定义见运行队列一节）。 */
static void rq_readmit(uint64_t now);
void cpu_window_reset(void){if(ticks<cpu_window_end)return;for(unsigned i=0;i<sf_task_scan;i++)if(tasks[i].main)tasks[i].cpu_used=0;cpu_window_end=ticks+SF_CPU_WINDOW_TICKS;rq_readmit(ticks);}
/* 在线 CPU 掩码：调度入队/迁移只考虑真正上线的核。 */
static unsigned online_mask(void){return smp_online_mask();}
/* 有效优先级（与 Rust 参照实现 sf_sched_pick 的 score 逐位一致）：基础优先级
 * 加每 SF_PRIORITY_AGING_TICKS 滴答一级老化、封顶 SF_PRIORITY_MAX；预算耗尽
 * 或级别越界的线程落到 RQ_LEVEL_OFF，暂时不参与选择。 */
static unsigned rq_level_of(const Task*t,uint64_t now,unsigned cpu){
 if(t->priority>SF_PRIORITY_MAX||!task_schedulable(t,cpu))return RQ_LEVEL_OFF;
 uint64_t age=now>=t->ready_since?now-t->ready_since:0,boost=age/SF_PRIORITY_AGING_TICKS;
 return boost>=(SF_PRIORITY_MAX-t->priority)?SF_PRIORITY_MAX:t->priority+(unsigned)boost;
}
/* 摘位：一个槽位在五级位图里最多占一个位，写法统一走这里。 */
static void rq_bit_clear(RunQueue*q,unsigned slot){uint64_t m=1ull<<(slot%64);for(unsigned l=0;l<RQ_LEVELS;l++)q->level[l][slot/64]&=~m;}
/* 以下 rq_*_l 原语都要求调用方已持调度锁（等级 3）：schedule() 把"选择—认领
 * —提交"放进同一段锁，若每个原语各自取锁就会被锁序断言判成同级重入。对外的
 * sched_enqueue/sched_dequeue/sched_relevel/rq_age/rq_steal 仍是加锁包装，供
 * 仍持内核锁的唤醒与配置路径调用（锁序 1→3 合法）。 */
static void rq_place_l(unsigned cpu,unsigned slot,uint64_t now){
 RunQueue*q=&runqueues[cpu];Task*t=&tasks[slot];unsigned l=rq_level_of(t,now,cpu);uint64_t m=1ull<<(slot%64);
 rq_bit_clear(q,slot);q->level[l][slot/64]|=m;
 if(l<SF_PRIORITY_MAX&&l>=t->priority){uint64_t due=t->ready_since+(uint64_t)(l+1-t->priority)*SF_PRIORITY_AGING_TICKS;if(due>t->ready_since)q->aging[due%RQ_AGING_SLOTS][slot/64]|=m;}
}
/* 槽位当前占的级别（0..RQ_LEVEL_OFF）：位图里最多一个位，五字扫描即得。 */
static unsigned rq_stored_level(unsigned cpu,unsigned slot){
 uint64_t m=1ull<<(slot%64);unsigned w=slot/64;const RunQueue*q=&runqueues[cpu];
 for(unsigned l=0;l<RQ_LEVELS;l++)if(q->level[l][w]&m)return l;
 return RQ_LEVELS;
}
/* 老化到期槽：桶按到期滴答的低位编号，同一个桶会被相差 16 的滴答各看一次，
 * 因此逐位比对"位图里的级别"与"按当前滴答算出的级别"——相等说明期限还没到
 * （或提前命中），保留这一位等下一次；不等就按当前滴答重放（晋升，或字段被
 * 绕过调度接口改动后的纠正）。已封顶的线程不该再占位，残留位直接丢弃。 */
static void rq_expire_l(unsigned cpu,uint64_t*bucket,uint64_t now){
 for(unsigned w=0;w<RQ_WORDS;w++){
  uint64_t bits=bucket[w];
  while(bits){unsigned b=__builtin_ctzll(bits);bits&=bits-1;unsigned slot=w*64+b;uint64_t m=1ull<<b;Task*t=&tasks[slot];
   if(t->rq_cpu!=(int32_t)cpu||task_state_load(t)!=T_READY||__atomic_load_n(&t->cpu,__ATOMIC_ACQUIRE)!=TASK_CPU_NONE){bucket[w]&=~m;continue;}
   unsigned l=rq_stored_level(cpu,slot),want=rq_level_of(t,now,cpu);
   if(l>=SF_PRIORITY_MAX&&l==want){bucket[w]&=~m;continue;}
   if(l!=want){bucket[w]&=~m;rq_place_l(cpu,slot,now);}
  }
 }
}
/* 把本核队列的级别补齐到 now：逐滴答推进，只碰到期槽，因此每滴答工作量与
 * 线程数无关；落后超过整环（长时间没有调度）时扫一遍全环，里面所有期限
 * 都已到期。调用方持调度锁。 */
static void rq_age_l(unsigned cpu,uint64_t now){
 RunQueue*q=&runqueues[cpu];
 if(now<q->aged)q->aged=now;
 else if(now-q->aged>(uint64_t)RQ_AGING_SLOTS){for(unsigned k=0;k<RQ_AGING_SLOTS;k++)rq_expire_l(cpu,q->aging[k],now);q->aged=now;}
 else while(q->aged<now){q->aged++;rq_expire_l(cpu,q->aging[q->aged%RQ_AGING_SLOTS],now);}
}
#ifdef SF_HOST_TEST
/* 宿主用例直接驱动老化，内核里只有 schedule() 调 rq_age_l。 */
static __attribute__((unused)) void rq_age(unsigned cpu,uint64_t now){sched_lock_acquire();rq_age_l(cpu,now);sched_lock_release();}
#endif
static void rq_push_l(Task*t,unsigned cpu){
 if(t->rq_cpu>=0)return;
 unsigned slot=(unsigned)(t-tasks);uint64_t now=ticks;
 rq_place_l(cpu,slot,now);runqueues[cpu].count++;t->rq_cpu=(int32_t)cpu;
}
/* 从某核位图摘掉槽位：出队与陈旧位自愈共用，必要时同步修正 rq_cpu 记账。 */
static void rq_take_l(unsigned cpu,unsigned slot,Task*t){
 RunQueue*q=&runqueues[cpu];uint64_t m=1ull<<(slot%64);int queued=0;
 for(unsigned l=0;l<RQ_LEVELS&&!queued;l++)if(q->level[l][slot/64]&m)queued=1;
 rq_bit_clear(q,slot);
 if(queued){if(q->count)q->count--;if(t->rq_cpu==(int32_t)cpu)t->rq_cpu=-1;}
}
static void rq_pull_l(Task*t){
 int cpu=t->rq_cpu;t->rq_cpu=-1;
 if(cpu<0||cpu>=SF_MAX_CPUS)return;
 rq_take_l((unsigned)cpu,(unsigned)(t-tasks),t);
}
void sched_dequeue(Task*t){sched_lock_acquire();rq_pull_l(t);sched_lock_release();}
/* 优先级/CPU 预算变更后，排队中的线程要按新配置重新分级——级别是入队时算好
 * 存进位图的，只改任务字段会让位图与实际策略脱节。 */
static void sched_relevel_l(Task*t){if(t->rq_cpu<0)return;rq_place_l((unsigned)t->rq_cpu,(unsigned)(t-tasks),ticks);}
static void sched_relevel(Task*t){sched_lock_acquire();sched_relevel_l(t);sched_lock_release();}
/* 预算窗口重置后的重新准入：把各核不可选级里的槽位就地重算级别，仍不可选
 * （级别越界或窗口内又耗尽）的会原样落回同一级。 */
static void rq_readmit(uint64_t now){
 sched_lock_acquire();
 for(unsigned cpu=0;cpu<SF_MAX_CPUS;cpu++){
  RunQueue*q=&runqueues[cpu];
  for(unsigned w=0;w<RQ_WORDS;w++){
   uint64_t bits=q->level[RQ_LEVEL_OFF][w];if(!bits)continue;q->level[RQ_LEVEL_OFF][w]=0;
   while(bits){unsigned b=__builtin_ctzll(bits);bits&=bits-1;Task*t=&tasks[w*64+b];if(t->rq_cpu!=(int32_t)cpu||task_state_load(t)!=T_READY||__atomic_load_n(&t->cpu,__ATOMIC_ACQUIRE)!=TASK_CPU_NONE)continue;rq_place_l(cpu,w*64+b,now);}
  }
 }
 sched_lock_release();
}
/* 唤醒/创建时选核：亲和掩码内在线队列最短的 CPU；无可用核则暂不排队。 */
static unsigned rq_target_cpu(const Task*t){
 unsigned mask=t->affinity&online_mask();if(!mask)return SF_MAX_CPUS;
 unsigned best=SF_MAX_CPUS;uint32_t load=UINT32_MAX;
 for(unsigned i=0;i<SF_MAX_CPUS;i++)if(mask&(1u<<i)){uint32_t n=runqueues[i].count;if(n<load){load=n;best=i;}}
 return best;
}
/* 入队：判定与落位必须在同一段调度锁里。唤醒方（另一核）先写状态再进这段锁，
 * 被换出的核在同一段锁里先归还所有权再读状态——两侧都只看锁内最新值，因此
 * 不会丢唤醒；此前这两步都在内核锁里，拆锁后这条不变式由调度锁承担。 */
static void sched_enqueue_l(Task*t){
 if(task_state_load(t)!=T_READY||__atomic_load_n(&t->cpu,__ATOMIC_ACQUIRE)!=TASK_CPU_NONE||t->rq_cpu>=0)return;
 unsigned cpu=rq_target_cpu(t);if(cpu<SF_MAX_CPUS)rq_push_l(t,cpu);
}
/* 入队本身不发 IPI：schedule() 每次抢占都会把被换下的任务重新入队，若在那里
 * 踢核，两个核会互相把对方刚换下的任务搬回来（每 tick 一次迁移风暴）。
 * 只有"任务从不可运行变成可运行"的路径才用 sched_enqueue_kick() 踢一次。 */
void sched_enqueue(Task*t){sched_lock_acquire();sched_enqueue_l(t);sched_lock_release();}
/* 唤醒/创建路径：入队后定向踢一下任务落到的核；落回本核则不必自投。 */
static void sched_enqueue_kick(Task*t){sched_enqueue(t);if(t->rq_cpu>=0)smp_preempt_cpu((unsigned)t->rq_cpu);}
/* 启动期清空：所有任务槽未排队、所有 CPU 队列为空、老化游标归零。 */
void sched_reset(void){
 for(unsigned i=0;i<SF_MAX_CPUS;i++)memset(&runqueues[i],0,sizeof(runqueues[i]));
 for(unsigned i=0;i<SF_MAX_THREADS;i++)tasks[i].rq_cpu=-1;
 for(unsigned i=0;i<SF_MAX_CPUS;i++)stale[i]=-1;
}
/* 从位图里找 start 之后的第一个置位槽（含回卷），最多扫 2×RQ_WORDS 个字。 */
static int rq_first(const uint64_t*lv,unsigned start){
 unsigned w0=start/64,b0=start%64;int slot=-1;
 for(unsigned w=w0;w<RQ_WORDS;w++){uint64_t bits=lv[w];if(w==w0)bits&=~((1ull<<b0)-1);RQ_COUNT(1);if(bits){slot=(int)(w*64+__builtin_ctzll(bits));break;}}
 if(slot<0)for(unsigned w=0;w<w0;w++){uint64_t bits=lv[w];RQ_COUNT(1);if(bits){slot=(int)(w*64+__builtin_ctzll(bits));break;}}
 if(slot<0&&b0){uint64_t bits=lv[w0]&((1ull<<b0)-1);RQ_COUNT(1);if(bits)slot=(int)(w0*64+__builtin_ctzll(bits));}
 return slot;
}
/* prev 是否真的排在本核队列位图里（含不可选级，旧候选表把 ready==0 的槽位
 * 也算位置）；不在时轮转起点回到最低槽位，与旧 prev_pos=-1 的口径一致。 */
static int rq_queued_here(unsigned cpu,unsigned slot){
 uint64_t m=1ull<<(slot%64);
 for(unsigned l=0;l<RQ_LEVELS;l++)if(runqueues[cpu].level[l][slot/64]&m)return 1;
 return 0;
}
/* 选本核下一个线程：从最高有效级往下取第一个非空位图，级内按槽位环顺序轮转
 * （起点是上一次运行的任务，同级线程因此天然轮转）。代价只看位图与级数；
 * 返回选中的槽位，*level 报告它来自哪一级，供调用方核对位图是否仍然成立。 */
static int rq_pick(unsigned cpu,int prev,int*level){
 unsigned start=0;*level=-1;
 if(prev>=0&&prev<SF_MAX_THREADS&&rq_queued_here(cpu,(unsigned)prev))start=((unsigned)prev+1)%SF_MAX_THREADS;
 for(int l=(int)SF_PRIORITY_MAX;l>=0;l--){RQ_COUNT(1);int slot=rq_first(runqueues[cpu].level[l],start);if(slot>=0){*level=l;return slot;}}
 return -1;
}
/* 本核空闲时从最长的其他在线队列迁移一个亲和允许本核的就绪任务；只看可选级
 * 位图，预算耗尽或级别越界的槽位不参与迁移。调用方持调度锁。 */
static int rq_steal_l(unsigned cpu){
 unsigned online=online_mask(),best=SF_MAX_CPUS;uint32_t load=0;
 for(unsigned i=0;i<SF_MAX_CPUS;i++)if(i!=cpu&&(online&(1u<<i))&&runqueues[i].count>load){load=runqueues[i].count;best=i;}
 if(best==SF_MAX_CPUS)return 0;
 RunQueue*q=&runqueues[best];
 for(int l=(int)SF_PRIORITY_MAX;l>=0;l--)for(unsigned w=0;w<RQ_WORDS;w++){
  uint64_t bits=q->level[l][w];
  while(bits){
   unsigned b=__builtin_ctzll(bits);bits&=bits-1;unsigned slot=w*64+b;Task*t=&tasks[slot];
   if(task_state_load(t)!=T_READY||__atomic_load_n(&t->cpu,__ATOMIC_ACQUIRE)!=TASK_CPU_NONE||!(t->affinity&(1u<<cpu))||!task_schedulable(t,cpu))continue;
   if(t->rq_cpu!=(int32_t)best)continue;
   rq_pull_l(t);rq_push_l(t,cpu);return 1;
  }
 }
 return 0;
}
#ifdef SF_HOST_TEST
/* 宿主用例直接验证迁移；内核里迁移只由 schedule() 调 rq_steal_l。 */
static __attribute__((unused)) int rq_steal(unsigned cpu){sched_lock_acquire();int moved=rq_steal_l(cpu);sched_lock_release();return moved;}
#endif
#ifndef SF_HOST_TEST
/* 每 CPU 空闲栈：空闲等待不能继续使用刚被换出任务的内核栈，否则该任务
 * 被其他 CPU 调度后两个 CPU 会复用同一 16KB 栈并互相覆盖中断帧。 */
static uint8_t idle_stacks[SF_MAX_CPUS][16384] __attribute__((aligned(16)));
/* 空闲循环：schedule() 不再需要内核锁，因此这里既不取也不放它——进空闲前
 * 调度锁已经在 schedule() 里释放，持锁位图是干净的。 */
void idle_loop(void){
 for(;;){__asm__ volatile("sti; hlt; cli":::"memory");Frame*f=schedule();arch_enter(f);}
}
/* enter_idle 切到空闲栈后跳到这里。全局锁在上一片已改为"进内核入口才取"，
 * 空闲路径不再持有它，因此这里只进入 hlt 循环，不再释放任何锁。 */
void idle_entry(void) __attribute__((noreturn));
void idle_entry(void){idle_loop();}
#endif
/* 调度入口：只持调度锁（等级 3），不持内核锁——纯抢占/IPI/让出三条路径先在
 * 内核锁里做完非调度工作（滴答、记账、系统调用、设备轮询），先释放内核锁再
 * 进来选任务。选中的线程必须经 task_claim 认领运行所有权，因此终结侧
 * （kill_process）永远能判定"该线程是否还会被切回用户态"。
 * 先补齐本核队列老化，再从最高有效级位图取一个槽位（必要时从其他核迁移），
 * 级内环顺序从上次运行的任务之后开始（同级线程轮转），校验返回栈指针规范后
 * 提交并切上下文。被换出的就绪任务重新入队并重置等待起点；本核无候选时切到
 * 空闲栈。
 * 运行所有权在"本核还踩着它的内核栈"这段里始终不交还：换出的任务只是重新
 * 进本核队列（别的核因归属在本核而拿不走），等本核真正换到另一条栈上之后、
 * 下一次进调度时再交还（见 stale）。否则另一台核会立刻认领同一线程，两台核
 * 共用一个 kstack，一方 push 的返回帧被另一方覆盖。 */
Frame *schedule(void){
 int ci=(int)cpu_index(),prev=cpu_currents[ci];
 /* 本核现在跑在"上上次提交的那条栈"上（或空闲栈），上一轮换出的线程的栈已经
  * 不再被本核使用，此刻交还所有权最安全：它重新变得可被任何核认领/迁移。
  * 交还后再复查一次入队：唤醒方在另一核上可能因为"归属仍在本核"而放弃了入队
  * （它先写状态、后进这段锁），两侧都只看锁内最新值，因此这里补上不会丢唤醒。 */
 if(stale[ci]>=0){
  unsigned target;
  sched_lock_acquire();
  Task*p=&tasks[stale[ci]];
  if(__atomic_load_n(&p->cpu,__ATOMIC_ACQUIRE)==(int32_t)ci)task_release(p);
  if(p->rq_cpu<0)sched_enqueue_l(p);
  target=p->rq_cpu<0?SF_MAX_CPUS:(unsigned)p->rq_cpu;
  stale[ci]=-1;sched_lock_release();
  if(target<SF_MAX_CPUS&&target!=(unsigned)ci)smp_preempt_cpu(target);
 }
 Task*cur=prev>=0?&tasks[prev]:0;
 if(cur){
  /* 重新入队与"是否可运行"的判定必须在同一段调度锁里：唤醒方在另一核上先
   * 写状态、后进同一段锁判归属，两侧都只看锁内最新值才不会丢唤醒。所有权
   * 保留在本核（cpu 仍是 ci），因此别的核既认领不到也偷不走。 */
  sched_lock_acquire();
  if(task_state_load(cur)==T_READY){
   /* 被换出的任务重新开始等待：已在队列里就原地重分级（等待起点变了，老化
    * 期限也必须跟着重算），否则按新起点入本核队列——入别的核队列会被对核
    * 立刻认领，正是上面说的双栈共享。 */
   cur->ready_since=ticks;
   if(cur->rq_cpu>=0)rq_place_l((unsigned)cur->rq_cpu,(unsigned)(cur-tasks),ticks);
   else rq_push_l(cur,(unsigned)ci);
  }
  sched_lock_release();
 }
 for(;;){
  sched_lock_acquire();
  rq_age_l((unsigned)ci,ticks);
  int level=-1,slot=rq_pick((unsigned)ci,prev,&level);
  if(slot<0&&rq_steal_l((unsigned)ci))slot=rq_pick((unsigned)ci,prev,&level);
  if(slot>=0){
   Task*t=&tasks[slot];uint32_t state=task_state_load(t);
   int32_t owner=__atomic_load_n(&t->cpu,__ATOMIC_ACQUIRE);
   /* 位图里的级别必须与当前字段一致：优先级/预算/等待起点被绕过调度接口改动
    * 时按真值重放一次再重选，避免选中一个级别不符的线程。 */
   unsigned want=rq_level_of(t,ticks,(unsigned)ci);
   /* 已不是 READY/已被别核认领/亲和不含本核：位图位是陈旧的，摘掉后重选；
    * 仍然可运行的就按新归属重新入队，别把它丢在队列外。归属在本核的
    * （抢占窗口里重新入队的自己）是合法的，交给 task_claim 沿用。 */
   if(state!=T_READY||(owner!=TASK_CPU_NONE&&owner!=(int32_t)ci)||!(t->affinity&(1u<<ci))){
    rq_take_l((unsigned)ci,(unsigned)slot,t);
    sched_enqueue_l(t);
    sched_lock_release();continue;
   }
   if(want!=(unsigned)level){rq_place_l((unsigned)ci,(unsigned)slot,ticks);sched_lock_release();continue;}
   if(!task_claim(t,(unsigned)ci)){rq_take_l((unsigned)ci,(unsigned)slot,t);sched_enqueue_l(t);sched_lock_release();continue;}
   uint64_t rsp=t->frame->rsp;
   /* An arbitrary ring-3 RSP can make IRET fault in ring 0. Validate before
    * returning, independently of the emulator's IRET canonicality checks. */
   if(rsp>=0x0000800000000000ull&&rsp<0xffff800000000000ull){
    /* 终结要走内核锁（设备/IPC/页表），而内核锁必须在调度锁之外获取，因此
     * 先归还所有权、放开调度锁，再进慢路径。cpu_currents 必须等终结做完再
     * 清：kill_process 靠它判断"本核是否正跑着该进程的线程"，从而决定要不要
     * 先切回内核页表。 */
    rq_pull_l(t);
    /* 被裁决的线程若不是本核脚下这条栈，可以当场交还；是的话留给下面统一处理。 */
    if(t!=cur)task_release(t);
    sched_lock_release();
    if(t->pid==1)panic("initial task return frame");
    kernel_lock_acquire();
    if(t->main)kill_process(t->pid,-113);else thread_exit(t,-113);
    kernel_lock_release();
    /* cpu_currents 不清、cur 也不清：本核还在被终结线程的内核栈上跑，直到
     * 本次调用真正换栈之后才交还所有权、才允许复用该槽位。 */
    prev=-1;continue;
   }
   rq_pull_l(t);t->ready_since=ticks;
   /* arch_task 只碰本核的 TSS/CR3/FPU 寄存器，不碰共享表；放开调度锁再切，
    * 免得 TCG 下 FXSAVE 的耗时变成其他核的排队时间。所有权已在上面取得，
    * 其他核此刻看不到这个槽位。cpu_currents 与换出任务的归属都放到 arch_task
    * 之后才更新：它们是"本核仍在这条内核栈上"的证据，槽位复用与别核认领都要
    * 等它换掉（见 task_slot_free 与 task_claim）。 */
   sched_lock_release();arch_task(t);cpu_currents[ci]=slot;
   if(cur&&cur!=t){
    /* 交还换出线程的归属并补一次入队：唤醒方可能在本核仍持有归属时放弃了
     * 入队（它先写状态、再进调度锁判归属），只靠它自己这条链路会丢唤醒。
     * 这一步必须在换栈之后做——本核已不在它的内核栈上，别核认领才安全。 */
    sched_lock_acquire();task_release(cur);
    if(cur->rq_cpu<0)sched_enqueue_l(cur);
    unsigned target=cur->rq_cpu<0?SF_MAX_CPUS:(unsigned)cur->rq_cpu;
    sched_lock_release();
    if(target<SF_MAX_CPUS&&target!=(unsigned)ci)smp_preempt_cpu(target);
   }
   return t->frame;
  }
  /* 本核要进空闲：寄存器里那份浮点状态不再有人跟踪，先存回属主的私有区，
   * 否则它在别的核上恢复时会拿到更早的旧映像。 */
  arch_fpu_release();
#ifndef SF_HOST_TEST
  /* 空转路径没有"返回另一条栈"这一步，换出任务的交还只能推迟到空闲栈上的
   * 下一次 schedule()（那里本核已经在空闲栈上，见函数开头的 stale 处理）。 */
  if(cur)stale[ci]=prev;
  /* cpu_currents 交给 enter_idle 在切到空闲栈之后再清：清早了等于宣告"这条
   * 内核栈空闲"，已退出线程的槽位就可能被新任务 memset 掉正在用的返回地址。
   * enter_idle 在汇编里直接写 CR3（切到 AP 内核地址空间），缓存无法同步，先作废。 */
  arch_cr3_forget();sched_lock_release();
  enter_idle((uint64_t)idle_stacks[ci]+sizeof(idle_stacks[ci]),&cpu_currents[ci],space_ap_cr3());
#else
  /* 宿主用例没有空闲栈：显式让出后重新取候选（用例不会走到空就绪集）。 */
  if(cur)task_release(cur);
  cpu_currents[ci]=-1;
  sched_lock_release();__asm__ volatile("sti; hlt; cli");prev=-1;cur=0;
#endif
 }
}
/* 系统调用分发：rax 为调用号，rdi/rsi/rdx 为参数。
 * 大多数管理类调用仅限 PID 1（sf-init）；参数用 copy_in 从用户空间校验复制，
 * 返回值写回 rax。default 分支转入 IPC 系统调用（send/recv/grant 等）。 */
static Task *pid_main(uint64_t pid,int alive){for(unsigned i=0;i<SF_MAX_THREADS;i++){Task*x=&tasks[i];if(!x->main||x->pid!=pid||x->state==T_EMPTY)continue;if(!alive||x->state==T_READY||x->state==T_BLOCKED)return x;}return 0;}
static long spawn_grant_create(Task*caller,uint64_t target,uint64_t address,uint64_t pages){
 if(caller->pid!=1)return SF_DENIED;
 if(!target&&!address&&!pages){spawn_grant_clear();return SF_OK;}
 if(target<=1||target>INT32_MAX||!pages||pages>SF_PAGE_LIMIT_MAX)return SF_INVALID;
 if(!pid_main(target,1))return SF_NOT_FOUND;
 if(spawn_grant.target)return SF_BUSY;
 if(spawn_ticket_seq==INT32_MAX)return SF_NO_SPACE;

 SfLoadPlan plan;
 if(copy_in(caller,&plan,address,sizeof(plan)))return SF_DENIED;
 if(plan.grant_manager||plan.grant_service||plan.service_rights||plan.grant_bundle||
    plan.grant_device||plan.device_rights)return SF_DENIED;
 if(!valid_plan(&plan,caller))return SF_INVALID;
 size_t bytes=0;
 for(unsigned i=0;i<plan.count;i++){
  if(plan.segments[i].bytes>sizeof(spawn_grant.image)-bytes)return SF_NO_SPACE;
  bytes+=(size_t)plan.segments[i].bytes;
 }

 spawn_grant.bytes=(uint32_t)bytes;
 size_t offset=0;
 for(unsigned i=0;i<plan.count;i++){
  SfLoadSegment*s=&plan.segments[i];
  void*destination=spawn_grant.image+offset;
  if(copy_in(caller,destination,s->data,(size_t)s->bytes)){spawn_grant_clear();return SF_DENIED;}
  s->data=(uint64_t)(uintptr_t)destination;
  offset+=(size_t)s->bytes;
 }
 spawn_grant.plan=plan;
 spawn_grant.target=(uint32_t)target;
 spawn_grant.pages=(uint32_t)pages;
 spawn_grant.ticket=++spawn_ticket_seq;
 return spawn_grant.ticket;
}
static long spawn_grant_redeem(Task*caller,uint64_t ticket,uint64_t b,uint64_t c){
 if(!spawn_grant.target||caller->pid!=spawn_grant.target||caller->state!=T_READY)return SF_DENIED;
 if(b||c)return SF_INVALID;
 if(ticket!=spawn_grant.ticket)return SF_STALE_HANDLE;
 int result=task_new_validated(&spawn_grant.plan,0,0,spawn_grant.pages);
 spawn_grant_clear();
 return result;
}
/* 唤醒同进程内阻塞在同一 futex 地址上的至多 count 个线程；0 表示不限量。
 * 内核锁在系统调用期间持有，因此“比较值—阻塞”与 WAKE 之间没有竞争窗口。 */
static int futex_wake(uint32_t pid,uint64_t addr,uint32_t count){
 int woken=0;
 for(unsigned i=0;i<sf_task_scan&&(!count||woken<(int)count);i++){
  Task*x=&tasks[i];if(x->pid!=pid||x->state!=T_BLOCKED||x->wait_futex!=addr)continue;
  x->wait_futex=0;x->wait_deadline=0;x->frame->rax=SF_OK;task_wake(x);woken++;
 }
 return woken;
}
static long syscall(Frame*f){Task*t=&tasks[current];uint64_t a=f->rdi,b=f->rsi,c=f->rdx;
 switch(f->rax){
 case SYS_EXIT:
  if(t->main){if(t->pid==1)panic("initial task exited");kill_process(t->pid,(int)a);return 0;}
  thread_exit(t,(int)a);return 0;
 case SYS_YIELD:return 0;
 case SYS_LOG:{if(b>512||!user_range(t,a,b,0))return SF_DENIED;char buf[513];copy_in(t,buf,a,b);buf[b]=0;serial(buf);return b;}
 case SYS_TICKS:return ticks; /* 真机先命中 interrupt_dispatch 的免锁快路径，这里供宿主用例与兼容入口 */
 case SYS_IPC_STATS:{if(t->pid!=1)return SF_DENIED;if(b!=sizeof(SfIpcStats)||c)return SF_INVALID;SfIpcStats info;ipc_stats_snapshot(&info);return copy_out(t,a,&info,sizeof(info));}
 case SYS_CAPACITY_INFO:{
  if(b!=sizeof(SfCapacityInfo)||c)return SF_INVALID;
  SfCapacityInfo info;memset(&info,0,sizeof(info));
  info.size=sizeof(info);info.version=SF_CAPACITY_VERSION;
  info.task_slots=SF_MAX_TASKS;info.task_budget=capacity_task_budget();
  info.thread_slots=SF_MAX_THREADS;info.endpoint_slots=SF_ENDPOINT_SLOTS;
  info.caps_per_task=SF_CAP_LIMIT_MAX;
  info.page_frames_total=page_pool_total();info.page_frames_free=page_pool_free();
  info.page_frames_used=page_pool_used();info.message_bytes=SF_MSG_BYTES;
  info.usable_bytes=(uint64_t)page_pool_total()*SF_FRAME_BYTES;
  return copy_out(t,a,&info,sizeof(info));
 }
 case SYS_TASK_PAGE_LIMIT:{
  if(t->pid!=1)return SF_DENIED;
  if(!a||a>INT32_MAX||(c!=SF_LIMIT_QUERY&&c!=SF_LIMIT_SET&&c!=SF_LIMIT_USED)||b>SF_PAGE_LIMIT_MAX||(c!=SF_LIMIT_SET&&b))return SF_INVALID;
  Task*x=pid_main(a,1);if(!x)return SF_NOT_FOUND;
  if(c==SF_LIMIT_USED)return x->page_count;
  if(c==SF_LIMIT_SET){if(x->page_count>b)return SF_BUSY;x->page_limit=(uint32_t)b;}
  return x->page_limit;
 }
 case SYS_TASK_CAP_LIMIT:{
  if(t->pid!=1)return SF_DENIED;
  if(!a||a>INT32_MAX||(c!=SF_LIMIT_QUERY&&c!=SF_LIMIT_SET&&c!=SF_LIMIT_USED)||b>SF_CAP_LIMIT_MAX||(c!=SF_LIMIT_SET&&b))return SF_INVALID;
  Task*x=pid_main(a,1);if(!x)return SF_NOT_FOUND;
  if(c==SF_LIMIT_USED)return task_caps_used(x);
  if(c==SF_LIMIT_SET){if(task_caps_used(x)>b)return SF_BUSY;x->cap_limit=(uint32_t)b;}
  return x->cap_limit;
 }
 case SYS_TASK_PRIORITY:{
  if(t->pid!=1)return SF_DENIED;
  if(!a||a>INT32_MAX||(c!=SF_PRIORITY_QUERY&&c!=SF_PRIORITY_SET)||b>SF_PRIORITY_MAX||(c==SF_PRIORITY_QUERY&&b))return SF_INVALID;
  Task*x=pid_main(a,1);if(!x)return SF_NOT_FOUND;
  if(c==SF_PRIORITY_SET)for(unsigned i=0;i<SF_MAX_THREADS;i++){Task*y=&tasks[i];if(y->pid!=a||y->state==T_EMPTY||y->state==T_DEAD)continue;y->priority=(uint32_t)b;sched_relevel(y);}
  return x->priority;
 }
 case SYS_THREAD_LIMIT:{
  if(t->pid!=1)return SF_DENIED;
  if(!a||a>INT32_MAX||(c!=SF_LIMIT_QUERY&&c!=SF_LIMIT_SET&&c!=SF_LIMIT_USED)||b>SF_THREAD_LIMIT_MAX||(c==SF_LIMIT_SET?!b:(c!=SF_LIMIT_SET&&b)))return SF_INVALID;
  Task*x=pid_main(a,1);if(!x)return SF_NOT_FOUND;
  if(c==SF_LIMIT_USED)return x->thread_count;
  if(c==SF_LIMIT_SET){if(x->thread_count>b)return SF_BUSY;x->thread_limit=(uint32_t)b;}
  return x->thread_limit;
 }
 case SYS_TASK_CPU_BUDGET:{
  if(t->pid!=1)return SF_DENIED;
  if(!a||a>INT32_MAX||(c!=SF_LIMIT_QUERY&&c!=SF_LIMIT_SET&&c!=SF_LIMIT_USED)||b>SF_CPU_WINDOW_TICKS||(c!=SF_LIMIT_SET&&b))return SF_INVALID;
  Task*x=pid_main(a,1);if(!x)return SF_NOT_FOUND;
  if(c==SF_LIMIT_USED)return (long)x->cpu_used;
  if(c==SF_LIMIT_SET){/* 0 表示不限，等价于抬高上限，不因已用大于 0 而拒绝。 */if(b&&x->cpu_used>b)return SF_BUSY;x->cpu_budget=(uint32_t)b;
   /* 抬高或取消上限要让本窗口内被预算挡在不可选级的线程立刻回到可选级。 */
   for(unsigned i=0;i<SF_MAX_THREADS;i++)if(tasks[i].pid==a&&tasks[i].state!=T_EMPTY&&tasks[i].state!=T_DEAD)sched_relevel(&tasks[i]);}
  return x->cpu_budget;
 }
 case SYS_TASK_AFFINITY:{
  if(t->pid!=1)return SF_DENIED;
  if(!a||a>INT32_MAX||(c!=SF_LIMIT_QUERY&&c!=SF_LIMIT_SET)||b>SF_CPU_AFFINITY_ALL||(c==SF_LIMIT_QUERY&&b))return SF_INVALID;
  /* 掩码必须能落到至少一个在线核上，否则任务将永远无法被调度。 */
  if(c==SF_LIMIT_SET&&!(b&online_mask()))return SF_INVALID;
  Task*x=pid_main(a,1);if(!x)return SF_NOT_FOUND;
  if(c==SF_LIMIT_SET)for(unsigned i=0;i<SF_MAX_THREADS;i++){
   Task*y=&tasks[i];if(y->pid!=a||y->state==T_EMPTY||y->state==T_DEAD)continue;
   y->affinity=(uint32_t)b;if(y->rq_cpu>=0){sched_dequeue(y);sched_enqueue_kick(y);}
  }
  if(c==SF_LIMIT_SET)smp_preempt_mask(task_cpu_mask(a));
  return (long)x->affinity;
 }
 case SYS_THREAD_CREATE:{
  if(b||c)return SF_INVALID;uint32_t size;if(copy_in(t,&size,a,sizeof(size)))return SF_DENIED;
  if(size!=24&&size!=sizeof(SfThreadRequest))return SF_INVALID;
  /* 旧调用方只传前 24 字节；tls/clear_tid 缺失时按 0 处理。 */
  SfThreadRequest r;memset(&r,0,sizeof(r));if(copy_in(t,&r,a,size))return SF_DENIED;
  if(r.flags&~(SF_THREAD_FLAG_TLS|SF_THREAD_FLAG_COMPAT))return SF_INVALID;
  Task*m=task_main(t);
  if((r.flags&SF_THREAD_FLAG_COMPAT)&&!m->compat_handler)return SF_INVALID;
  if(r.flags&SF_THREAD_FLAG_TLS&&(r.tls>=0x0000800000000000ull||(r.tls&&!user_range(m,r.tls,1,0))))return SF_INVALID;
  if(r.clear_tid&&((r.clear_tid&3)||!user_range(m,r.clear_tid,4,1)))return SF_INVALID;
  if(m->thread_limit>SF_THREAD_LIMIT_MAX)m->thread_limit=SF_THREAD_LIMIT_MAX;
  if(m->thread_count>=m->thread_limit)return SF_NO_SPACE;
  unsigned ts=1;while(ts<SF_THREAD_LIMIT_MAX&&(m->thread_slots&(1u<<ts)))ts++;
  if(ts>=SF_THREAD_LIMIT_MAX)return SF_NO_SPACE;
  if(!user_exec(m,r.entry))return SF_DENIED;
  int slot=-1;for(unsigned i=0;i<SF_MAX_THREADS;i++)if(task_slot_free((int)i)){slot=i;break;}if(slot<0)return SF_NO_SPACE;
  task_scan_touch((unsigned)slot);
  Task*n=&tasks[slot];for(unsigned i=0;i<32;i++)n->caps[i].endpoint=0;
  n->pid=m->pid;n->cr3=m->cr3;n->state=T_EMPTY;n->wait_endpoint=0;n->recv_buffer=0;n->wait_deadline=0;n->frame=0;n->exit_status=0;n->device_io=0;n->device_bdf=0;n->device_fault=0;n->device_modern=0;n->device_kind=0;n->device_slot=UINT32_MAX;n->irq_waiting=0;
  n->priority=m->priority;n->cap_limit=0;n->page_limit=0;n->page_count=0;
  n->tid=++m->next_tid;n->main=0;n->main_slot=m->main_slot;n->thread_slot=ts;n->cpu=-1;
  n->affinity=m->affinity;n->rq_cpu=-1;
  n->thread_limit=n->thread_count=n->thread_slots=n->next_tid=n->cpu_budget=0;n->cpu_used=0;n->ready_since=ticks;
  n->compat_handler=0;n->compat_frame=0;n->compat_nested=0;n->compat_flags=0;
  n->compat_stack=0;n->clear_tid=r.clear_tid;n->wait_futex=0;
  n->fs_base=(r.flags&SF_THREAD_FLAG_TLS)?r.tls:t->fs_base;
  memset(n->kstack,0,sizeof(n->kstack));memset(n->fxstate,0,sizeof(n->fxstate));n->fxstate[0]=0x7f;n->fxstate[1]=3;n->fxstate[24]=0x80;n->fxstate[25]=0x1f;
  uint64_t base=thread_stack(n);unsigned mapped=0;
  for(uint64_t off=0;off<SF_THREAD_STACK_BYTES;off+=4096){void*p=page_alloc(n->pid);if(!p){space_unmap_range(n,base,mapped);n->state=T_DEAD;return SF_NO_SPACE;}uint64_t physical=page_physical(p);if(space_map(n,base+off,physical,3)){page_free_phys(n->pid,physical);space_unmap_range(n,base,mapped);n->state=T_DEAD;return SF_NO_SPACE;}mapped+=4096;}
  /* 兼容线程各有一页帧页与一段翻译器栈；主线程由翻译器自行注册。 */
  if(r.flags&SF_THREAD_FLAG_COMPAT){
   void*p=page_alloc(n->pid);if(!p){space_unmap_range(n,base,mapped);n->state=T_DEAD;return SF_NO_SPACE;}
   uint64_t page=SF_COMPAT_FRAME_BASE+(uint64_t)ts*SF_PAGE;
   uint64_t physical=page_physical(p);
   if(space_map(n,page,physical,3)){page_free_phys(n->pid,physical);space_unmap_range(n,base,mapped);n->state=T_DEAD;return SF_NO_SPACE;}
   n->compat_handler=m->compat_handler;n->compat_frame=page;n->compat_stack=base+SF_THREAD_STACK_BYTES-16;
  }
  n->frame=(Frame*)(n->kstack+sizeof(n->kstack)-sizeof(Frame));memset(n->frame,0,sizeof(Frame));n->frame->rip=r.entry;n->frame->cs=0x1b;n->frame->ss=0x23;n->frame->rflags=0x202;n->frame->rsp=base+SF_THREAD_STACK_BYTES-8;n->frame->rdi=r.argument;
  /* 与 Linux CLONE_CHILD_SETTID 一致：新线程就绪前把 tid 写入 clear_tid，
   * 调用方无需返回后再写，避免子线程先退出清零又被覆盖的竞态。 */
  if(r.clear_tid){int32_t tid=(int32_t)n->tid;if(copy_out(t,r.clear_tid,&tid,4)){
   if(n->compat_frame)space_unmap_range(n,n->compat_frame,SF_PAGE);
   space_unmap_range(n,base,SF_THREAD_STACK_BYTES);n->state=T_DEAD;return SF_DENIED;
  }}
  m->thread_slots|=1u<<ts;m->thread_count++;n->state=T_READY;n->exit_status=0;task_wake(n);return (long)n->tid;
 }
 case SYS_SPAWN_LIMITED:{
  if(t->pid!=1)return SF_DENIED;if(b>SF_PAGE_LIMIT_MAX||c)return SF_INVALID;
  SfLoadPlan plan;if(copy_in(t,&plan,a,sizeof(plan)))return SF_DENIED;return task_new_limited(&plan,0,(uint32_t)b);
 }
 case SYS_SPAWN:{if(t->pid!=1)return SF_DENIED;SfLoadPlan plan;if(copy_in(t,&plan,a,sizeof(plan)))return SF_DENIED;return task_new(&plan,0);}
 case SYS_SPAWN_GRANT:return spawn_grant_create(t,a,b,c);
 case SYS_SPAWN_REDEEM:return spawn_grant_redeem(t,a,b,c);
 case SYS_KILL:{
  if(t->pid!=1||a==1)return SF_DENIED;Task*x=pid_main(a,0);if(!x)return SF_NOT_FOUND;kill_process((uint32_t)a,(int)b);return 0;
 }
 case SYS_TASK_STATUS:{
  if(t->pid!=1)return SF_DENIED;Task*x=pid_main(a,0);if(!x)return SF_NOT_FOUND;
  if(x->state!=T_DEAD)return SF_TASK_RUNNING;return (long)x->exit_status;
 }
 case SYS_CONSOLE_READ:if(t->pid!=1)return SF_DENIED;return console_read();
 case SYS_POINTER_READ:if(t->pid!=1)return SF_DENIED;return SF_WOULD_BLOCK;
 case SYS_POINTER_EVENT:
  if(t->pid!=1)return SF_DENIED;
  if(a>1||b||c)return SF_INVALID;
  if(!a)return pointer_event_read(0);
  pointer_event_read(1);return (long)((fb_height<<32)|fb_width);
 case SYS_AUX_IO:if(t->pid!=1)return SF_DENIED;if(c)return SF_INVALID;return pointer_aux_io(a,b);
 case SYS_BOOTLOG:{if(t->pid!=1)return SF_DENIED;if(c||!b)return SF_INVALID;uint32_t n=bootlog_snapshot();if(n>b)n=(uint32_t)b;long r=copy_out(t,a,bootlog_buffer(),n);return r?r:(long)n;}
 case SYS_CLOCK_GET:{
  if(c||!b)return SF_INVALID;SfClockTime clock;
  int r=clock_get((uint32_t)a,&clock);if(r)return r;
  return copy_out(t,b,&clock,sizeof(clock));
 }
 case SYS_PLATFORM_INFO:{
  if(!clock_allowed(t))return SF_DENIED;
  if(b!=sizeof(SfPlatformInfo)||c)return SF_INVALID;
  SfPlatformInfo info;int r=clock_platform(&info);if(r)return r;
  return copy_out(t,a,&info,sizeof(info));
 }
 case SYS_CLOCK_ANCHOR:{
  if(!clock_allowed(t))return SF_DENIED;if(c)return SF_INVALID;
  return clock_anchor(a,(int32_t)b);
 }
 case SYS_PLATFORM_GRANT:{
  if(t->pid!=1)return SF_DENIED;
  if(!a||a>INT32_MAX||b!=SF_PLATFORM_RTC||c)return SF_INVALID;
  Task*x=pid_main((uint32_t)a,1);if(!x)return SF_NOT_FOUND;
  x->platform_rtc=1;return SF_OK;
 }
 case SYS_REBOOT:if(t->pid!=1)return SF_DENIED;if(a||b||c)return SF_INVALID;return platform_reboot();
 /* 关机前留一行 IPI 构成（定向抢占/定向 TLB/广播）与一行控制台快路径计数：
  * E2 据此断言广播为 0，且串口输入与外壳轮询确实走了不持全局锁的快路径。 */
 case SYS_SHUTDOWN:if(t->pid!=1)return SF_DENIED;smp_report_ipi();device_irq_report();serial("[CONS] fast irq=");hex(console_fast_irq);serial(" read=");hex(console_fast_read);serial("\n");serial("[CORE] fast yield=");hex(core_fast_yield);serial("\n");arch_fpu_report();arch_mm_report();__asm__ volatile("outl %0,%1"::"a"((uint32_t)a),"Nd"((uint16_t)0xf4));outb(0x604,0);return 0;
 case SYS_MAP_TEST:return SF_DENIED;
 case SYS_PCI_READ:if(t->pid!=1)return SF_DENIED;return pci_read(a,b);
 /* 平台 CMOS 端口走独立准入；其余端口仍由设备授权窗口约束。 */
 case SYS_PORT_IO:{
  Task*m=task_main(t);
  if(a==SF_PLATFORM_RTC_INDEX_PORT||a==SF_PLATFORM_RTC_DATA_PORT)return platform_port(m,a,b,c);
  return device_io(m,a,b,c);
 }
 case SYS_DEVICE_RELEASE:{
  if(!a)return device_release(task_main(t));if(t->pid!=1)return SF_DENIED;Task*x=pid_main(a,0);return x?device_release(x):SF_NOT_FOUND;
 }
 case SYS_DMA_STATUS:{if(t->pid!=1)return SF_DENIED;if(b!=sizeof(SfDmaStatus))return SF_INVALID;SfDmaStatus status;device_status(&status);return copy_out(t,a,&status,sizeof(status));}
 case SYS_IRQ_ACQUIRE:return device_irq_acquire(t);
 case SYS_IRQ_RELEASE:return device_irq_release(t);
 case SYS_IRQ_WAIT:{int r=device_irq_wait(t,(uint32_t)a);if(r==SF_WOULD_BLOCK){sched_dequeue(t);task_state_store(t,T_BLOCKED);return 0;}return r;}
 /* PID1 把显示内存的使用权授予单个合成器进程。 */
 case SYS_FB_GRANT:{
  if(t->pid!=1||b!=0||c!=0)return SF_DENIED;
  if(!a||a>INT32_MAX)return SF_INVALID;
  Task*x=pid_main(a,1);if(!x)return SF_NOT_FOUND;
  fb_grant_pid=(uint32_t)a;
  /* 合成器接管屏幕后停掉内核文本控制台，避免启动日志覆盖图形界面。 */
  console_fb_init(0,0,0,0,0,0);
  return SF_OK;
 }
 /* 被授权进程把显示内存映射到 SF_FB，并取得 SfFbInfo。 */
 case SYS_FB_MAP:{
  if(!fb_grant_pid||t->pid!=fb_grant_pid)return SF_DENIED;
  if(b||c)return SF_INVALID;
  if(!fb_bytes)return SF_NOT_FOUND;
  if(!user_range(t,a,sizeof(SfFbInfo),1))return SF_INVALID;
  /* 以本任务页表为准判断是否已映射：PID 槽位复用时不会误跳过映射。 */
  if(!space_lookup(t,SF_FB,0)){int r=space_map_fb(t,SF_FB,fb_physical,fb_bytes);if(r)return r;}
  SfFbInfo info={sizeof(info),(uint32_t)fb_width,(uint32_t)fb_height,(uint32_t)fb_pitch,fb_bpp,0,fb_bytes};
  return copy_out(t,a,&info,sizeof(info));
 }
 case SYS_MMAP:return space_map_anon(task_main(t),a,b);
 case SYS_MUNMAP:{
  uint64_t bytes=b;if((a&4095)||(bytes&4095)||!bytes||bytes>SF_HEAP_BYTES||a<SF_HEAP||a>SF_HEAP+SF_HEAP_BYTES-bytes)return SF_INVALID;
  return space_unmap_range(task_main(t),a,bytes);
 }
 case SYS_SHM_CREATE:case SYS_SHM_MAP:case SYS_SHM_GRANT:case SYS_SHM_CLOSE:
  return shm_syscall(f->rax,a,b,c);
 /* 每线程 TLS：base=0 清除，否则必须指向本进程可读的一页用户内存。 */
 case SYS_SET_FSBASE:{
  if(b||a>=0x0000800000000000ull||(a&&!user_range(t,a,1,0)))return SF_INVALID;
  t->fs_base=a;arch_set_fs(a);return SF_OK;
 }
 /* futex 子集：WAIT 在值匹配时阻塞（d=r10 为绝对 ns 截止时间，0 表示无限），
  * WAKE 唤醒同地址等待者并返回数量。private 位只影响语义命名，按私有处理。 */
 case SYS_FUTEX:{
  uint64_t op=b&~SF_FUTEX_PRIVATE;
  if(op==SF_FUTEX_WAKE){if((a&3)||!user_range(t,a,4,1))return SF_INVALID;return futex_wake(t->pid,a,(uint32_t)c);}
  if(op!=SF_FUTEX_WAIT)return SF_INVALID;
  if((a&3)||!user_range(t,a,4,0))return SF_INVALID;
  int32_t value;if(copy_in(t,&value,a,4))return SF_DENIED;
  if(value!=(int32_t)c)return SF_WOULD_BLOCK;
  uint64_t deadline=f->r10;
  if(deadline&&ticks*10000000ull>=deadline)return SF_TIMEOUT;
  sched_dequeue(t);task_state_store(t,T_BLOCKED);t->wait_futex=a;t->wait_deadline=deadline;t->wait_endpoint=0;t->recv_buffer=0;
  return SF_OK;
 }
 /* 兼容描述符由启动 stub 经普通 int 0x80 注册；返回只能由 dispatch 在
  * int 0x81 内完成，未经上行的 RET 一律拒绝。 */
 case SYS_COMPAT_SET:return sf_compat_register(t,a,b,c,f->r10);
 case SYS_COMPAT_RET:return SF_DENIED;
 default:return ipc_syscall(f->rax,a,b,c);
 }
}
/* 兼容上行调用的有界性违规：PID1 不允许进入该状态，其余进程直接终止。
 * 调用时内核锁已持有，返回可交给 restore_frame 的调度结果。 */
static Frame *compat_deny(Task*t){
 if(t->pid==1)panic("initial task compat violation");
 bootlog_level(1);serial("[CORE] compat violation pid=");hex(t->pid);serial("\n");
 arch_cr3_load(boot_cr3);
 kill_process(t->pid,SF_DENIED);
 kernel_lock_release();return schedule();
}
/* 中断/异常总入口：0x72 为每 CPU 本地定时器（本核抢占；CPU0 额外推进全局
 * 滴答、预算窗口与 IPC 截止时间），32 为 PIT 兜底时钟，36 为串口输入。
 * 内核态异常立即 panic；用户态异常按任务隔离处理（终结该任务，exit_status
 * 为 -100-vector）。vector 128 为系统调用。设备轮询与调度收尾。 */
Frame *interrupt_dispatch(Frame*f){
 /* 控制台快路径：串口输入中断与 PID1 的 SYS_CONSOLE_READ 只碰输入环形缓冲，
  * 该缓冲由控制台锁独占，不需要全局锁——SMP 下键入与外壳轮询不再把整个内核
  * 串行化。两者都不改任务/调度状态，直接返回原帧（与 0x70/0x71 快返回同一
  * 契约）；预抢占仍由 100 Hz 本地定时器保证。 */
 if(f->vector==VEC_SERIAL){console_fast_irq++;console_irq();return f;}
 if(f->vector==VEC_SYSCALL&&(f->cs&3)&&f->rax==SYS_CONSOLE_READ&&current>=0){
  Task*t=&tasks[current];
  if(t->pid==1&&!t->compat_handler){console_fast_read++;f->rax=console_read();return f;}
 }
 /* K1.8 快路径：只读全局标量、不碰任务表与用户内存的系统调用不取内核锁。
  * SYS_TICKS 读一个 8 字节对齐的计数（x86 单次读不会撕裂），也不改任何调度
  * 状态，因此不需要重调度、不需要保存任何上下文；抢占仍由每 CPU 的 100 Hz 本地
  * 定时器保证。这里也不走 device_poll——轮询服务的是调用者自己的设备请求，
  * 设备中断与驱动进程的阻塞/唤醒仍走原来加锁的路径。 */
 if(f->vector==VEC_SYSCALL&&(f->cs&3)&&f->rax==SYS_TICKS&&current>=0){f->rax=(long)ticks;return f;}
 /* K1.8 第七片：SYS_YIELD 同样不改共享状态——它只是放弃本核剩余时间片，让
  * schedule() 重新选一次。选择的仲裁已经全在调度锁与运行所有权字上，因此这
  * 条路径可以完全不取内核锁。唯一写到的 tasks[current].frame 是本核脚下这条
  * 线程自己的帧指针（别的核既不读也不写该字段）；兼容线程必须留给翻译器，故
  * 与 SYS_CONSOLE_READ 一样按 compat_handler 让行。device_poll 也省略：它只
  * 消费 IOMMU 故障记录，下一次本地定时器（100 Hz）会补上，与 SYS_TICKS 快
  * 路径同一契约。 */
 if(f->vector==VEC_SYSCALL&&(f->cs&3)&&f->rax==SYS_YIELD&&current>=0){
  Task*t=&tasks[current];
  if(!t->compat_handler){core_fast_yield++;f->rax=0;t->frame=f;return schedule();}
 }
 kernel_lock_acquire();
 if(f->vector==VEC_APIC_TIMER){
  if(f->cs&3){Task*t=&tasks[current];t->frame=f;}
  unsigned cpu=cpu_index();
  /* 每核首次本地定时器中断留一行证据：证明该核的 LAPIC 定时器真的在跑，
   * 而不只是被编程过。 */
  if(!cpus[cpu].ticks++){serial("[TIME] cpu=");hex(cpu);serial(" local tick\n");}
  /* 全局墙钟只由 CPU0 推进：各核同为 100 Hz，累加会让时间快 N 倍。 */
  if(cpu==0){ticks++;cpu_window_reset();ipc_deadlines();}
  cpu_account();apic_eoi();
  /* 滴答、记账与截止时间都在内核锁里做完；调度只需要调度锁，先放开内核锁
   * 再去选任务（K1.8 第六片）。 */
  kernel_lock_release();return schedule();
 }
 /* 抢占 IPI 只要求本核重新调度：不计滴答，也不重复记账。 */
 if(f->vector==VEC_PREEMPT_IPI){
  if(f->cs&3){Task*t=&tasks[current];t->frame=f;}
  apic_eoi();kernel_lock_release();return schedule();
 }
 if(f->vector==VEC_RESCHEDULE_IPI){uint64_t cr3;__asm__ volatile("mov %%cr3,%0":"=r"(cr3));__asm__ volatile("mov %0,%%cr3"::"r"(cr3):"memory");apic_eoi();kernel_lock_release();return f;}
 if(f->vector==VEC_SPURIOUS){apic_eoi();kernel_lock_release();return f;}
 /* 设备 INTx：IOAPIC 固定投递到 0x50；固件只接 8259 时走 0x20+line，
  * 从片中断还需先经主片级联 0x22 并分别 EOI。PS/2 鼠标的 IRQ12 在两种
  * 拓扑下都可能落在 0x2c / 0x22 / 0x50，统一先排空 i8042 再按路径 EOI。 */
 if(f->vector==VEC_DEVICE_IRQ){pointer_aux_irq();device_irq_vector(1);apic_eoi();}
 else if(f->vector==0x2c){pointer_aux_irq();outb(0xa0,0x20);outb(0x20,0x20);}
 else if(f->vector>=0x28&&f->vector<=0x2f){device_irq_vector(0);outb(0xa0,0x20);outb(0x20,0x20);}
 else if(f->vector==0x22){pointer_aux_irq();outb(0xa0,0x20);outb(0x20,0x20);}
 /* IRQ1（PS/2 键盘）与鼠标共用 i8042 输出缓冲，先排空再应答主片。 */
 else if(f->vector==0x21){pointer_aux_irq();outb(0x20,0x20);}
 /* 其余 8259 投递的 IRQ（IRQ0/4 已分别由 PIT 与串口分支处理）只需应答，
  * 避免未处理向量让 8259 的 ISR 位滞留、后续中断被永久阻塞。 */
 else if(f->vector>=0x20&&f->vector<0x30&&f->vector!=VEC_PIT_TIMER&&f->vector!=VEC_SERIAL){outb(0xa0,0x20);outb(0x20,0x20);}
 if(f->vector==VEC_PIT_TIMER&&cpu_index()==0){ticks++;outb(0x20,0x20);apic_eoi();cpu_window_reset();cpu_account();ipc_deadlines();smp_preempt_all();}
 /* 串口输入已在入口快路径处理，这里不再重复。 */
 /* 空闲 CPU 在 ring0 收到中断时 current 为 -1，不能索引任务表；直接返回
  * 让 idle_loop 重新加锁调度即可。 */
 if((f->cs&3)==0){if(f->vector<32)panic_frame("kernel exception",f);kernel_lock_release();return f;}
 Task*t=&tasks[current];t->frame=f;
 /* 惰性 FPU 切换：切换时只置 CR0.TS，线程第一次碰 x87/SSE 才在这里补装状态。
  * #NM 不改任何调度状态，处理完直接返回原帧重执行那条指令。 */
 if(f->vector==VEC_NM&&arch_fpu_fault(t)){kernel_lock_release();return f;}
 device_poll();if(task_state_load(t)==T_DEAD){kernel_lock_release();return schedule();}
 /* 兼容上行调用：把完整帧写入该线程的帧页供翻译器读取，保存帧另存内核
  * 副本；返回用户 handler 时不经过 schedule，与 0x71 路径同一契约。
  * 帧页与翻译器栈都是每线程的，r10 携带该线程的栈顶。 */
 if(f->vector==VEC_SYSCALL&&t->compat_handler){
  if(t->compat_nested||!sf_compat_frame_valid(f)||copy_out(t,t->compat_frame,f,sizeof(*f)))return compat_deny(t);
  t->compat_saved=*f;t->compat_nested=1;
  f->rip=t->compat_handler;f->rsp=t->compat_stack;f->rdi=t->compat_frame;f->r10=t->compat_stack;
  kernel_lock_release();return f;
 }
 if(f->vector==VEC_COMPAT_SYSCALL){
  /* 非兼容任务没有描述符：拒绝本次原生调用，不改变现有任务行为。 */
  if(!t->compat_handler)f->rax=SF_DENIED;
  else if(f->rax==SYS_COMPAT_RET){
   uint64_t value=f->rdi;
   if(f->rsi||t->compat_nested!=1)return compat_deny(t);
   *f=t->compat_saved;f->rax=value;t->compat_nested=0;t->frame=f;
   kernel_lock_release();return f;
  }else f->rax=syscall(f);
 }
 else if(f->vector==VEC_SYSCALL)f->rax=syscall(f);
 else if(f->vector<32){bootlog_level(1);serial("[CORE] isolated user fault pid=");hex(t->pid);serial(" vector=");hex(f->vector);serial(" rip=");hex(f->rip);uint64_t cr2;__asm__ volatile("mov %%cr2,%0":"=r"(cr2));serial(" cr2=");hex(cr2);serial("\n");if(t->pid==1)panic("initial task fault");
  arch_cr3_load(boot_cr3);kill_process(t->pid,-100-(int)f->vector);}
 /* 系统调用与非调度中断的非调度部分都在内核锁里做完了，调度只取调度锁。 */
 kernel_lock_release();return schedule();
}
/* 校验 BootInfo 头、启动包与内存映射边界，并确认关键对象确为固件保留。 */
static void validate_boot_info(SfBootInfo*b){
 if((uint64_t)b>=0x40000000ull||b->magic!=0x5f1f0f05||b->boot_type!=1||b->size!=sizeof(*b)||b->version!=1||!b->init_segment_count||b->init_segment_count>8)panic("BootInfo rejected");
 if((b->bundle&4095)||!b->bundle_bytes||b->bundle_bytes>4*1024*1024||b->bundle>=0x40000000ull||b->bundle_bytes>0x40000000ull-b->bundle)panic("bundle bounds");
 if(b->memory_map_descriptor_size!=sizeof(BootMemory)||!b->memory_map_entry_count||b->memory_map_entry_count>2048||b->memory_map_size!=b->memory_map_entry_count*sizeof(BootMemory)||b->memory_map>=0x40000000ull||b->memory_map_size>0x40000000ull-b->memory_map)panic("memory map bounds");
 if(!boot_memory(b,(uint64_t)b,sizeof(*b))||!boot_memory(b,b->bundle,b->bundle_bytes))panic("unreserved boot object");
}
/* 保存固件 framebuffer 描述；任一约束不满足则视为无图形（不影响串口路径）。 */
static void save_framebuffer(SfBootInfo*b){
 fb_physical=fb_bytes=fb_width=fb_height=fb_pitch=0;fb_bpp=fb_grant_pid=0;
 if(b->framebuffer_base&&!(b->framebuffer_base&4095)&&b->framebuffer_size&&
    b->framebuffer_size<=SF_FB_BYTES&&b->framebuffer_base<=0x000ffffffffff000ull-b->framebuffer_size&&
    b->pitch&&b->width&&b->height&&b->width<=8192&&b->height<=8192&&
    (uint64_t)b->pitch*b->height<=b->framebuffer_size){
  fb_physical=b->framebuffer_base;fb_bytes=b->framebuffer_size;
  fb_width=b->width;fb_height=b->height;fb_pitch=b->pitch;fb_bpp=b->bpp;
  if(space_fb_init(fb_physical,fb_bytes))console_fb_init(0,0,0,0,0,0);
 }else console_fb_init(0,0,0,0,0,0);
}
/* 把固件预装的 init 段转换为内核装载计划，拒绝越界、越权与重叠的段。 */
static void build_init_plan(SfBootInfo*b,SfLoadPlan*p){
 p->size=sizeof(*p);p->count=b->init_segment_count;p->entry=b->init_entry;
 for(unsigned i=0;i<p->count;i++){
  SfBootSegment*s=&b->init_segments[i];
  if(s->reserved||s->file_bytes>s->memory_bytes||(s->physical&4095)||!boot_memory(b,s->physical,(s->memory_bytes+4095)&~4095ull))panic("boot segment");
  if(s->physical<b->bundle+b->bundle_bytes&&b->bundle<s->physical+s->memory_bytes)panic("boot segment overlaps bundle");
  for(unsigned j=0;j<i;j++){
   SfBootSegment*prev=&b->init_segments[j];
   if(s->physical<prev->physical+prev->memory_bytes&&prev->physical<s->physical+s->memory_bytes)panic("overlapping boot segments");
  }
  p->segments[i]=(SfLoadSegment){s->rva,s->memory_bytes,s->physical,s->flags,0};
 }
}
/* 内核入口：逐项校验 UEFI 传递的 BootInfo，再把 init 段转成装载计划创建
 * PID 1（sf-init），最后经 arch_enter 进入第一个调度循环。 */
void kernel_main(SfBootInfo*b){
 __asm__ volatile("mov %%cr3,%0":"=r"(boot_cr3));
 for(unsigned i=0;i<SF_MAX_CPUS;i++)cpu_currents[i]=-1;
 sched_reset();
 /* 真机通常没有串口：先把固件 framebuffer 接成文本控制台，后续所有
  * serial()/panic 输出会同时显示在屏幕上。 */
 if((uint64_t)b<0x40000000ull&&b->magic==0x5f1f0f05)console_fb_init(b->framebuffer_base,b->framebuffer_size,b->width,b->height,b->pitch,b->bpp);
 serial("SpiritFoxOS Core 0 / ABI 1\n");
 validate_boot_info(b);
 clock_init(b);
 /* 从固件内存图建立页框池，然后才允许 task_new/page_alloc。 */
 memory_init(b);
 serial("[CAP] page_frames=");hex(page_pool_total());serial(" free=");hex(page_pool_free());
 serial(" tasks=");hex(capacity_task_budget());serial(" threads=");hex(SF_MAX_THREADS);
 serial(" endpoints=");hex(SF_ENDPOINT_SLOTS);serial("\n");
 save_framebuffer(b);
 bundle_phys=b->bundle;bundle_bytes=b->bundle_bytes;
 arch_init();
 device_init(b);smp_init(b);device_irq_init();
 SfLoadPlan p={0};
 build_init_plan(b,&p);
 if(task_new(&p,1)!=1)panic("bootstrap plan rejected");serial("[CORE] entering isolated sf-init.sfmod, timer=100Hz\n");
 /* 调度器只取调度锁：启动期不再需要先拿内核锁。 */
 arch_enter(schedule());
}
