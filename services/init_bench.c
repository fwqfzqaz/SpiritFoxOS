/* K1.7 多核基准：同一组负载按 1..8 个工作单元重复运行，输出可直接对比的
 * 四行数字（系统调用、IPC 往返、上下文切换、TLB 定向失效）。负载全部留在
 * PID1 内、不经过任何服务进程，因此数字只反映内核机制随核数的变化。
 * 每个工作线程自己用 TSC 划窗口（400 ms），主线程只按滴答小睡等待收尾，
 * 不会在 1 核上用忙等把被测量的线程挤掉；IPC 与上下文切换用绝对截止时间
 * 收尾，稳态里不会为了退出而多打一次系统调用。 */
#include "init_internal.h"
#define BENCH_LEVELS 8
#define BENCH_MS 400
static volatile uint64_t bench_done,bench_errors;
static volatile uint32_t bench_stop;
static uint64_t bench_counts[2*BENCH_LEVELS];
static uint32_t bench_eps[2*BENCH_LEVELS];
static volatile uint32_t bench_word[BENCH_LEVELS];
static uint32_t bench_sleep_word;
static uint64_t bench_tsc_per_tick,bench_window_cycles;
static uint64_t bench_tsc(void){uint32_t lo,hi;__asm__ volatile("rdtsc":"=a"(lo),"=d"(hi));return((uint64_t)hi<<32)|lo;}
/* 校准：拖 50 个滴答（500 ms）取平均，10 ms 的量化误差摊到 1/50。 */
static int bench_calibrate(void){
 uint64_t t0=sf_ticks(),c0=bench_tsc();
 while(sf_ticks()<t0+50)sf_yield();
 uint64_t t1=sf_ticks(),c1=bench_tsc();
 bench_tsc_per_tick=t1>t0?(c1-c0)/(t1-t0):0;
 bench_window_cycles=bench_tsc_per_tick*(BENCH_MS/10);
 return bench_tsc_per_tick&&bench_window_cycles;
}
/* 周期数换算成纳秒：一个滴答是 10 ms。 */
static uint64_t bench_ns(uint64_t cycles){return cycles*10000000ull/bench_tsc_per_tick;}
static void bench_fail(const char*phase,long code){
 sf_log("SMPBENCH failed phase=");sf_log(phase);sf_log(" code=");sf_number(code<0?(uint64_t)(-code):(uint64_t)code);sf_log("\n");
}
/* futex 等待要带 r10（绝对截止时间），sf_sys 只填 rdi/rsi/rdx，因此单独发。 */
static long bench_futex_wait(volatile uint32_t*w,uint32_t expected,uint64_t deadline){
 long r;register uint64_t rax __asm__("rax")=SYS_FUTEX;register uint64_t r10 __asm__("r10")=deadline;(void)r;
 __asm__ volatile("int $0x80":"+a"(rax):"D"((uint64_t)w),"S"((uint64_t)(SF_FUTEX_WAIT|SF_FUTEX_PRIVATE)),"d"((uint64_t)expected),"r"(r10):"memory","cc");
 return(long)rax;
}
/* 主线程小睡：在一个永不改变的字上等 futex 超时，因此等待期间不占 CPU。 */
static void bench_nap(unsigned ms){
 uint64_t deadline=sf_ticks()*10000000ull+(uint64_t)ms*1000000ull+1000000ull;
 bench_futex_wait(&bench_sleep_word,0,deadline);
}
static int bench_spawn(int(*entry)(uint64_t),unsigned count,unsigned base){
 for(unsigned i=0;i<count;i++){
  long tid=sf_thread_create((void*)entry,base+i);
  if(tid<=0){bench_fail("spawn",tid?tid:SF_NO_SPACE);return 0;}
 }
 return 1;
}
/* 等全部线程退出（宽限 3 s）：主线程只按滴答小睡，不参与计时窗口。 */
static int bench_wait(unsigned count){
 uint64_t end=sf_ticks()+300;
 while(__atomic_load_n(&bench_done,__ATOMIC_ACQUIRE)<count){
  if(sf_ticks()>end){bench_fail("join",SF_TIMEOUT);return 0;}
  bench_nap(10);
 }
 if(__atomic_load_n(&bench_errors,__ATOMIC_ACQUIRE)){
  bench_fail("worker",(long)__atomic_load_n(&bench_errors,__ATOMIC_ACQUIRE));return 0;
 }
 return 1;
}
static void bench_exit(unsigned slot,uint64_t count){
 bench_counts[slot]=count;
 __atomic_fetch_add(&bench_done,1,__ATOMIC_RELEASE);
 sf_sys(SYS_EXIT,0,0,0);
 for(;;)__asm__ volatile("pause");
}
/* 对照行：纯用户态循环，一次系统调用都不打。它回答的是"这台机器上的 vCPU
 * 到底能不能并行"——若这一行随核数增长而系统调用行不增长，串行化就在内核
 * 入口（全局锁），而不是模拟器或调度器。每 4096 次才读一次 TSC：rdtsc 在
 * MTTCG 下要走共享时钟，逐次读会把对照行也变成串行负载。 */
static int bench_spin_worker(uint64_t argument){
 unsigned slot=(unsigned)argument;uint64_t n=0,end=bench_tsc()+bench_window_cycles;
 volatile uint64_t counter=0;
 while(1){
  for(unsigned i=0;i<4096;i++){counter=counter+1;n++;}
  if(bench_tsc()>=end)break;
 }
 bench_exit(slot,n);return 0;
}
/* 系统调用：最便宜的有返回值调用（SYS_TICKS），度量"入口 + 全局锁 + 返回"
 * 的固定成本；窗口由线程自己的 TSC 划，多个工作单元各自独立计时。每 256 次
 * 才核对一次窗口，避免逐次 rdtsc 的共享时钟开销混进被测成本。 */
static int bench_syscall_worker(uint64_t argument){
 unsigned slot=(unsigned)argument;uint64_t n=0,end=bench_tsc()+bench_window_cycles;
 while(1){
  for(unsigned i=0;i<256;i++){sf_ticks();n++;}
  if(bench_tsc()>=end)break;
 }
 bench_exit(slot,n);return 0;
}
/* 让出 CPU：一次系统调用 + 一次调度决策 + 回到自己（只有 1 个工作单元时不会
 * 发生真正的上下文切换）。它是 syscall 与 cswitch 之间的中间量：syscall 行
 * 只有陷入/返回，这一行多一次 schedule()，cswitch 行再加"阻塞—唤醒—换栈"，
 * 三者相减就能把成本落到具体一段，而不是靠猜。 */
static int bench_yield_worker(uint64_t argument){
 unsigned slot=(unsigned)argument;uint64_t n=0,end=bench_tsc()+bench_window_cycles;
 while(1){
  for(unsigned i=0;i<64;i++){sf_yield();n++;}
  if(bench_tsc()>=end)break;
 }
 bench_exit(slot,n);return 0;
}
/* IPC 往返：一对线程各持一个端点（请求/应答分开，避免自己收到自己的消息），
 * 发送方发完即阻塞接收，接收方收完回发，每一轮是两次 SEND/RECV 与两次阻塞
 * 唤醒，走的是点对点直投路径。截止时间一到 SEND/RECV 返回超时，相位结束。 */
static int bench_ipc_worker(uint64_t argument){
 unsigned slot=(unsigned)argument,pair=slot>>1,side=slot&1;
 uint32_t send_ep=bench_eps[pair*2+side],recv_ep=bench_eps[pair*2+(side^1u)];
 uint64_t deadline=(sf_ticks()+BENCH_MS/10+5)*10000000ull,n=0;
 SfMessage m;sf_message(&m,OP_ECHO,0x4b31);m.h.deadline_ns=deadline;
 for(;;){
  long r=sf_send(send_ep,&m);
  if(r){if(r!=SF_TIMEOUT)__atomic_fetch_add(&bench_errors,1,__ATOMIC_RELEASE);break;}
  if(sf_recv(recv_ep,&m,deadline)<0)break;
  if(!side)n++;
 }
 bench_exit(slot,n);return 0;
}
/* 上下文切换：一对线程按 0/1 交替握手，每次交接都是一次 futex 阻塞唤醒，
 * 因此切换次数等于两侧握手次数之和（每轮 2 次）。futex 的期望值必须传"观察
 * 到的当前值"，否则"读到旧值—对方已改—再去等待"这条竞态会睡到超时；反过来
 * 两侧一直跟得上时谁也进不了等待，所以每 64 次交接还要按 TSC 自己对一次表。 */
static int bench_cswitch_worker(uint64_t argument){
 unsigned slot=(unsigned)argument,pair=slot>>1,side=slot&1;
 volatile uint32_t*w=&bench_word[pair];uint32_t want=side?0u:1u;
 uint64_t deadline=(sf_ticks()+BENCH_MS/10+5)*10000000ull,n=0,end=bench_tsc()+bench_window_cycles;
 for(;;){
  uint32_t seen=__atomic_load_n(w,__ATOMIC_ACQUIRE);
  if(seen!=want){
   if(bench_futex_wait(w,seen,deadline)==SF_TIMEOUT)break;
   continue;
  }
  __atomic_store_n(w,side?1u:0u,__ATOMIC_RELEASE);
  sf_sys(SYS_FUTEX,(uint64_t)w,SF_FUTEX_WAKE|SF_FUTEX_PRIVATE,1);
  n++;
  if(!(n&63)&&bench_tsc()>=end)break;
 }
 bench_exit(slot,n);return 0;
}
/* TLB 定向失效：主线程反复建映射再拆映射，每次拆都会对本进程其它线程正在
 * 运行的核各发一次失效 IPI，因此单次代价随并行核数上升。背景线程用系统调用
 * 循环占住各自的核，保证失效有真实目标；它们由主线程在窗口结束时统一叫停。 */
static int bench_background_worker(uint64_t argument){
 unsigned slot=(unsigned)argument;uint64_t n=0;
 while(!__atomic_load_n(&bench_stop,__ATOMIC_ACQUIRE)){sf_ticks();n++;}
 bench_exit(slot,n);return 0;
}
static void bench_tlb_phase(uint64_t*ops_out,uint64_t*cycles_out){
 uint64_t end=bench_tsc()+bench_window_cycles,cycles=0,ops=0;
 while(bench_tsc()<end){
  long base=sf_mmap(0,4096);
  if(base<0){__atomic_fetch_add(&bench_errors,1,__ATOMIC_RELEASE);break;}
  uint64_t t0=bench_tsc();
  int r=sf_munmap((uint64_t)base,4096);
  cycles+=bench_tsc()-t0;
  if(r){__atomic_fetch_add(&bench_errors,1,__ATOMIC_RELEASE);break;}
  ops++;
 }
 *ops_out=ops;*cycles_out=cycles;
}
/* 一行一个指标：字段固定为 level/units/ops/ns/ns_per_op/ops_per_s，另加该
 * 相位特有的字段（tlb 的 targets），便于测试逐核对比。 */
static void bench_line(const char*name,unsigned level,unsigned units,uint64_t ops,uint64_t ns,uint64_t per_op,uint64_t extra){
 sf_log("SMPBENCH ");sf_log(name);sf_log(" level=");sf_number(level);
 sf_log(" units=");sf_number(units);sf_log(" ops=");sf_number(ops);
 sf_log(" ns=");sf_number(ns);sf_log(" ns_per_op=");sf_number(per_op);
 sf_log(" ops_per_s=");sf_number(ns?ops*1000000000ull/ns:0);
 if(extra!=UINT64_MAX){sf_log(" targets=");sf_number(extra);}
 sf_log("\n");
}
static int bench_level(const char*text,unsigned*out){
 if(!text||!*text)return 0;unsigned value=0;
 for(;*text;text++){if(*text<'0'||*text>'9')return 0;value=value*10u+(unsigned)(*text-'0');if(value>BENCH_LEVELS)return 0;}
 if(!value)return 0;*out=value;return 1;
}
/* 命令入口：smpbench [1..8]。level 必须由调用方给出——用户态没有查询在线
 * 核数的接口；测试按 vCPU 数传同一个值，正好构成"同一基准跨核数"的对比。 */
void smp_bench_line(const char*arg){
 unsigned level=0;uint64_t ops=0,cycles=0,span=BENCH_MS*1000000ull;
 if(!bench_level(arg,&level)){sf_log("smpbench: usage smpbench [1..8]\n");return;}
 if(!bench_calibrate()){bench_fail("calibrate",SF_TIMEOUT);return;}
 if(sf_thread_limit(1,2*level+2,SF_LIMIT_SET)<0){bench_fail("thread-limit",SF_NO_SPACE);return;}
 sf_log("SMPBENCH begin level=");sf_number(level);sf_log(" tsc_per_tick=");sf_number(bench_tsc_per_tick);
 sf_log(" window_ms=");sf_number(BENCH_MS);sf_log("\n");
 /* 对照行：纯用户态循环，证明 vCPU 之间是否真的并行。 */
 __atomic_store_n(&bench_done,0,__ATOMIC_RELEASE);__atomic_store_n(&bench_errors,0,__ATOMIC_RELEASE);
 if(!bench_spawn(bench_spin_worker,level,0)||!bench_wait(level))return;
 {uint64_t total=0;for(unsigned i=0;i<level;i++)total+=bench_counts[i];
  bench_line("spin",level,level,total,span,span/(total?total:1),UINT64_MAX);}
 /* 系统调用：level 个工作线程各跑满自己的窗口。 */
 __atomic_store_n(&bench_done,0,__ATOMIC_RELEASE);__atomic_store_n(&bench_errors,0,__ATOMIC_RELEASE);
 if(!bench_spawn(bench_syscall_worker,level,0)||!bench_wait(level))return;
 {uint64_t total=0;for(unsigned i=0;i<level;i++)total+=bench_counts[i];
  bench_line("syscall",level,level,total,span,span/(total?total:1),UINT64_MAX);}
 /* 让出 CPU：level 个工作线程各自循环，1 个工作单元时只有陷入与调度决策。 */
 __atomic_store_n(&bench_done,0,__ATOMIC_RELEASE);__atomic_store_n(&bench_errors,0,__ATOMIC_RELEASE);
 if(!bench_spawn(bench_yield_worker,level,0)||!bench_wait(level))return;
 {uint64_t total=0;for(unsigned i=0;i<level;i++)total+=bench_counts[i];
  bench_line("yield",level,level,total,span,span/(total?total:1),UINT64_MAX);}
 /* IPC 往返：level 对线程、每对两个端点（请求/应答分开）。 */
 for(unsigned i=0;i<2*level;i++){
  long ep=sf_ep_create();
  if(ep<=0){bench_fail("endpoint",ep?ep:SF_NO_SPACE);for(unsigned j=0;j<i;j++)sf_cap_close(bench_eps[j]);return;}
  bench_eps[i]=(uint32_t)ep;
 }
 __atomic_store_n(&bench_done,0,__ATOMIC_RELEASE);__atomic_store_n(&bench_errors,0,__ATOMIC_RELEASE);
 int ipc_ok=bench_spawn(bench_ipc_worker,2*level,0)&&bench_wait(2*level);
 if(ipc_ok){uint64_t rounds=0;for(unsigned i=0;i<2*level;i+=2)rounds+=bench_counts[i];
  bench_line("ipc",level,level,rounds,span,span/(rounds?rounds:1),UINT64_MAX);}
 for(unsigned i=0;i<2*level;i++)sf_cap_close(bench_eps[i]);
 if(!ipc_ok)return;
 /* 上下文切换：level 对线程，各用自己的握手字。 */
 for(unsigned i=0;i<level;i++)bench_word[i]=0;
 __atomic_store_n(&bench_done,0,__ATOMIC_RELEASE);__atomic_store_n(&bench_errors,0,__ATOMIC_RELEASE);
 if(!bench_spawn(bench_cswitch_worker,2*level,0)||!bench_wait(2*level))return;
 {uint64_t switches=0;for(unsigned i=0;i<2*level;i++)switches+=bench_counts[i];
  bench_line("cswitch",level,level,switches,span,span/(switches?switches:1),UINT64_MAX);}
 /* TLB 定向失效：level-1 个背景线程 + 主线程做拆映射。 */
 unsigned background=level>1?level-1:0;
 __atomic_store_n(&bench_done,0,__ATOMIC_RELEASE);__atomic_store_n(&bench_errors,0,__ATOMIC_RELEASE);
 __atomic_store_n(&bench_stop,0,__ATOMIC_RELEASE);
 if(background&&!bench_spawn(bench_background_worker,background,0))return;
 bench_tlb_phase(&ops,&cycles);
 __atomic_store_n(&bench_stop,1,__ATOMIC_RELEASE);
 if(__atomic_load_n(&bench_errors,__ATOMIC_ACQUIRE)){bench_fail("tlb",(long)__atomic_load_n(&bench_errors,__ATOMIC_ACQUIRE));return;}
 if(background&&!bench_wait(background))return;
 bench_line("tlb",level,1,ops,span,ops?bench_ns(cycles)/ops:0,background);
}
