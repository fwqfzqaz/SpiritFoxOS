/* Match the production bound compiled into the Rust scheduler. */
#undef SF_MAX_THREADS
#include "core_fixture.h"
static Frame frames[SF_MAX_THREADS];
static void ready(unsigned count){
 reset(100);ticks=0;core_allow_schedule=1;core_last_arch=0;
 for(unsigned i=0;i<count;i++){tasks[i].pid=i+1;tasks[i].state=T_READY;tasks[i].main=1;tasks[i].main_slot=i;tasks[i].tid=1;tasks[i].cpu=-1;tasks[i].affinity=SF_CPU_AFFINITY_ALL;tasks[i].thread_limit=SF_THREAD_LIMIT_MAX;tasks[i].thread_count=1;tasks[i].thread_slots=1;tasks[i].next_tid=1;tasks[i].priority=SF_PRIORITY_DEFAULT;
  memset(&frames[i],0,sizeof(frames[i]));frames[i].rsp=SF_STACK-8;tasks[i].frame=&frames[i];sched_enqueue(&tasks[i]);}
 current=(int)count-1;
}
static long control(uint64_t pid,uint64_t level,uint64_t op){Frame f={0};f.rax=SYS_TASK_PRIORITY;f.rdi=pid;f.rsi=level;f.rdx=op;return syscall(&f);}
static long affinity(uint64_t pid,uint64_t mask,uint64_t op){Frame f={0};f.rax=SYS_TASK_AFFINITY;f.rdi=pid;f.rsi=mask;f.rdx=op;return syscall(&f);}
static int clock_cases(void){
 ready(3);sf_host_online_cpus=2;
 cpu_currents[0]=0;cpu_currents[1]=1;cpu_currents[2]=2;
 tasks[0].cpu_budget=tasks[1].cpu_budget=tasks[2].cpu_budget=10;
 ticks=7;cpu_window_end=9;lapic_period=625000;
 sf_host_preempt_calls=core_deadline_calls=0;
 /* A reschedule notification never counts as a timeslice. */
 Frame idle={.vector=VEC_PREEMPT_IPI};
 sf_host_cpu_index=1;
 CHECK(interrupt_dispatch(&idle)==&idle&&!tasks[1].cpu_used);
 CHECK(!timer_tick(VEC_PREEMPT_IPI)&&!timer_tick(VEC_TLB_IPI));
 CHECK(timer_tick(VEC_LAPIC_TIMER)&&tasks[1].cpu_used==1&&lapic_ticks[1]==1);
 CHECK(ticks==7&&cpu_window_end==9&&!core_deadline_calls&&!tasks[0].cpu_used);
 sf_host_cpu_index=0;
 CHECK(!timer_tick(VEC_PIT_TIMER)&&ticks==7);
 CHECK(timer_tick(VEC_LAPIC_TIMER)&&ticks==8&&core_deadline_calls==1);
 CHECK(tasks[0].cpu_used==1&&tasks[1].cpu_used==1&&!sf_host_preempt_calls);
 CHECK(timer_tick(VEC_LAPIC_TIMER)&&ticks==9&&cpu_window_end==9+SF_CPU_WINDOW_TICKS);
 CHECK(tasks[0].cpu_used==1&&!tasks[1].cpu_used&&lapic_ticks[0]==2);
 CHECK(core_deadline_calls==2&&!sf_host_preempt_calls);
 /* Only the BSP handles the fallback. Offline slots and stale IRQs do not count. */
 lapic_period=0;
 CHECK(!timer_tick(VEC_LAPIC_TIMER)&&ticks==9&&lapic_ticks[0]==2);
 CHECK(timer_tick(VEC_PIT_TIMER)&&ticks==10&&sf_host_preempt_calls==1);
 CHECK(tasks[0].cpu_used==2&&tasks[1].cpu_used==1&&!tasks[2].cpu_used);
 sf_host_cpu_index=1;
 CHECK(!timer_tick(VEC_PIT_TIMER)&&!timer_tick(VEC_LAPIC_TIMER));
 CHECK(interrupt_dispatch(&idle)==&idle&&tasks[1].cpu_used==1&&ticks==10);
 CHECK(core_deadline_calls==3&&sf_host_preempt_calls==1);
 sf_host_cpu_index=0;cpu_currents[1]=cpu_currents[2]=-1;cpu_window_end=0;
 return 0;
}
static int ticket_cases(void){
 const uint32_t start=17u, bound=start+SF_MAX_CPUS, wrapped_first=1u-SF_MAX_CPUS;
 const uint32_t poison=0xfacefeedu;
 const struct {
  uint32_t first,serving,tail; int ok; uint32_t out,next;
 } cases[]={
  /* first, serving, tail; expected reservation, out parameter, new tail */
  {start,start,start,1,start,start+1u},                       /* idle */
  {start,start,start+1u,0,poison,start+1u},                   /* owner */
  {start,start,start+3u,0,poison,start+3u},                   /* older waiters */
  {start,bound-1u,bound+2u,0,poison,bound+2u},                /* N-1 */
  {start,bound,bound+2u,1,bound+2u,bound+3u},                 /* N */
  {start,bound+1u,bound+2u,1,bound+2u,bound+3u},              /* N+1 */
  {wrapped_first,0u,3u,0,poison,3u},                          /* wrapped N-1 */
  {wrapped_first,1u,3u,1,3u,4u},                              /* wrapped N */
  {0u,0x80000000u,0x80000001u,1,0x80000001u,0x80000002u},    /* unsigned gap */
  {UINT32_MAX,UINT32_MAX,UINT32_MAX,1,UINT32_MAX,0u},          /* idle tail wraps */
 };
 for(unsigned i=0;i<sizeof(cases)/sizeof(*cases);i++){
  KernelLock lock={.ticket=cases[i].tail,.serving=cases[i].serving};
  uint32_t mine=poison;
  CHECK(kernel_lock_reserve(&lock,cases[i].first,&mine)==cases[i].ok);
  CHECK(mine==cases[i].out&&lock.ticket==cases[i].next&&lock.serving==cases[i].serving);
 }
 /* Older tickets keep their places. The next two issued tickets straddle zero;
  * a fresh caller between them must leave the saved ticket and both counters alone. */
 KernelLock lock={.ticket=UINT32_MAX,.serving=UINT32_MAX-2u};
 const uint32_t head=lock.serving, first=head-SF_MAX_CPUS;
 uint32_t old=poison,next=poison;
 CHECK(kernel_lock_reserve(&lock,first,&old)==1);
 CHECK(old==UINT32_MAX&&lock.ticket==0u&&lock.serving==head);
 CHECK(kernel_lock_reserve(&lock,head,&old)==0);
 CHECK(old==UINT32_MAX&&lock.ticket==0u&&lock.serving==head);
 CHECK(kernel_lock_reserve(&lock,first,&next)==1);
 CHECK(old==UINT32_MAX&&next==0u&&lock.ticket==1u&&lock.serving==head);
 return 0;
}
int main(void){
 if(ticket_cases())return 1;
 if(clock_cases())return 1;
 SfSchedEntry entries[SF_MAX_THREADS+1]={0},copy[SF_MAX_THREADS+1];
 CHECK(sf_sched_pick(0,1,-1,0)==-1&&sf_sched_pick(entries,0,-1,0)==-1);
 entries[SF_MAX_THREADS-1].ready=1;
 CHECK(sf_sched_pick(entries,SF_MAX_THREADS,-1,0)==SF_MAX_THREADS-1&&
       sf_sched_pick(entries,SF_MAX_THREADS+1,-1,0)==-1&&
       sf_sched_pick(entries,2,-2,0)==-1&&sf_sched_pick(entries,2,2,0)==-1);
 entries[SF_MAX_THREADS-1].ready=0;
 CHECK(sf_sched_pick(entries,2,-1,0)==-1);
 entries[0]=(SfSchedEntry){0,0,1};entries[1]=(SfSchedEntry){0,3,1};memcpy(copy,entries,sizeof(copy));
 CHECK(sf_sched_pick(entries,2,-1,11)==1&&sf_sched_pick(entries,2,1,12)==0);
 CHECK(sf_sched_pick(entries,2,0,12)==1&&!memcmp(entries,copy,sizeof(copy)));
 entries[0].ready_since=UINT64_MAX;CHECK(sf_sched_pick(entries,2,1,0)==1);
 entries[0].ready_since=0;CHECK(sf_sched_pick(entries,2,1,UINT64_MAX)==0);
 entries[1].priority=4;CHECK(sf_sched_pick(entries,2,-1,0)==0);entries[0].ready=0;CHECK(sf_sched_pick(entries,2,-1,0)==-1);
 /* Actual schedule: original equal-level circular order and higher readiness. */
 ready(4);for(unsigned i=0;i<20;i++){unsigned expected=i%4;CHECK(schedule()==&frames[expected]&&current==(int)expected&&core_last_arch==&tasks[expected]);}
 ready(2);tasks[0].priority=0;tasks[1].priority=3;CHECK(schedule()==&frames[1]&&current==1);
 ticks=11;CHECK(schedule()==&frames[1]);ticks=12;CHECK(schedule()==&frames[0]);CHECK(schedule()==&frames[1]);
 CHECK(tasks[0].ready_since==12&&tasks[1].ready_since==12);
 /* Bad return frame is still rejected before entering the selected task. */
 ready(2);current=0;tasks[1].priority=3;frames[1].rsp=0x800000000000ull;
 CHECK(schedule()==&frames[0]&&tasks[1].state==T_DEAD&&tasks[1].exit_status==-113&&freed==1&&freed_pid==2);
 /* Privileged configuration rejects aliases and never mutates on failure. */
 ready(3);current=0;tasks[1].state=T_BLOCKED;tasks[1].ready_since=19;ticks=100;
 CHECK(control(2,3,SF_PRIORITY_SET)==3&&tasks[1].priority==3&&tasks[1].state==T_BLOCKED&&tasks[1].ready_since==19);
 CHECK(control(2,0,SF_PRIORITY_QUERY)==3&&control(1,0,SF_PRIORITY_QUERY)==1);
 const uint64_t invalid_pid[]={0,1ull<<32|2,1ull<<63|2,UINT64_MAX,0x80000000ull};
 for(unsigned i=0;i<sizeof(invalid_pid)/sizeof(*invalid_pid);i++){memcpy(saved,tasks,sizeof(tasks));CHECK(control(invalid_pid[i],0,SF_PRIORITY_SET)==SF_INVALID&&!memcmp(saved,tasks,sizeof(tasks)));}
 memcpy(saved,tasks,sizeof(tasks));CHECK(control(2,4,SF_PRIORITY_SET)==SF_INVALID&&control(2,1ull<<32|1,SF_PRIORITY_SET)==SF_INVALID&&!memcmp(saved,tasks,sizeof(tasks)));
 CHECK(control(2,1,SF_PRIORITY_QUERY)==SF_INVALID&&control(2,0,2)==SF_INVALID&&control(2,0,1ull<<32|SF_PRIORITY_SET)==SF_INVALID&&!memcmp(saved,tasks,sizeof(tasks)));
 CHECK(control(99,0,SF_PRIORITY_QUERY)==SF_NOT_FOUND&&!memcmp(saved,tasks,sizeof(tasks)));
 tasks[1].state=T_DEAD;memcpy(saved,tasks,sizeof(tasks));CHECK(control(2,0,SF_PRIORITY_SET)==SF_NOT_FOUND&&!memcmp(saved,tasks,sizeof(tasks)));
 current=2;memcpy(saved,tasks,sizeof(tasks));CHECK(control(3,3,SF_PRIORITY_SET)==SF_DENIED&&control(3,0,SF_PRIORITY_QUERY)==SF_DENIED&&control(UINT64_MAX,UINT64_MAX,UINT64_MAX)==SF_DENIED&&!memcmp(saved,tasks,sizeof(tasks)));
 /* Slot reuse discards the prior task's priority and waiting timestamp. */
 reset(7);ticks=123;tasks[1].state=T_DEAD;tasks[1].priority=3;tasks[1].ready_since=UINT64_MAX;SfLoadPlan p=plan();
 CHECK(task_new(&p,0)==7&&tasks[1].priority==SF_PRIORITY_DEFAULT&&tasks[1].ready_since==123);
 reset(9);ticks=77;core_map_tick_step=1;CHECK(task_new(&p,0)==9&&ticks>77&&tasks[1].ready_since==ticks);
 /* K1.1：每 CPU 运行队列的入队/出队与亲和门禁。 */
 ready(4);
 CHECK(runqueues[0].count==4&&tasks[0].rq_cpu==0&&tasks[3].rq_cpu==0);
 sched_dequeue(&tasks[1]);CHECK(runqueues[0].count==3&&tasks[1].rq_cpu==-1);
 sched_dequeue(&tasks[1]);CHECK(runqueues[0].count==3);
 tasks[1].affinity=0;sched_enqueue(&tasks[1]);CHECK(tasks[1].rq_cpu==-1&&runqueues[0].count==3);
 tasks[1].affinity=SF_CPU_AFFINITY_ALL;sched_enqueue(&tasks[1]);CHECK(runqueues[0].count==4);
 /* 选中的任务离开队列，被换出的就绪任务回到队列。 */
 ticks=0;CHECK(schedule()==&frames[0]&&tasks[0].rq_cpu==-1&&runqueues[0].count==3);
 /* 双核模拟：按队列长度选核、空闲核迁移、亲和不允许则不迁移。 */
 ready(3);sf_host_online_cpus=2;
 CHECK(rq_target_cpu(&tasks[0])==1&&rq_steal(1)==1&&runqueues[0].count==2&&runqueues[1].count==1);
 for(unsigned i=0;i<3;i++)tasks[i].affinity=2;
 CHECK(rq_steal(0)==0&&runqueues[1].count==1);
 /* 新任务按最短队列落到不同核，默认亲和覆盖全部 CPU。 */
 reset(7);sf_host_online_cpus=2;ticks=0;
 CHECK(task_new(&p,0)==7&&task_new(&p,0)==8&&tasks[1].affinity==SF_CPU_AFFINITY_ALL&&
       tasks[1].rq_cpu==0&&tasks[2].rq_cpu==1);
 /* 亲和系统调用：查询/设置/重排队/门禁。 */
 ready(3);current=0;
 CHECK(affinity(2,0,SF_LIMIT_QUERY)==(long)SF_CPU_AFFINITY_ALL);
 CHECK(affinity(2,1,SF_LIMIT_SET)==1&&tasks[1].affinity==1&&tasks[2].affinity==SF_CPU_AFFINITY_ALL);
 CHECK(affinity(2,1,SF_LIMIT_QUERY)==SF_INVALID&&affinity(2,0,SF_LIMIT_SET)==SF_INVALID);
 CHECK(affinity(2,SF_CPU_AFFINITY_ALL+1,SF_LIMIT_SET)==SF_INVALID&&affinity(2,2,SF_LIMIT_SET)==SF_INVALID);
 CHECK(affinity(2,0,3)==SF_INVALID&&affinity(99,0,SF_LIMIT_QUERY)==SF_NOT_FOUND);
 current=1;CHECK(affinity(2,0,SF_LIMIT_QUERY)==SF_DENIED);
 ready(3);current=0;sf_host_online_cpus=2;
 CHECK(affinity(2,2,SF_LIMIT_SET)==2&&tasks[1].rq_cpu==1&&runqueues[0].count==2&&runqueues[1].count==1);
 /* 终止正在排队的进程会同步清掉队列位。 */
 ready(3);kill_process(2,0);
 CHECK(tasks[1].state==T_DEAD&&tasks[1].rq_cpu==-1&&runqueues[0].count==2);
 /* Selection bound, with all 2..12 tasks continuously ready. This advances
  * one timer tick per actual dispatch, independently of syscall traffic. */
 uint32_t seed=0x591ac7u;unsigned longest=0;
 for(unsigned scenario=0;scenario<1000;scenario++){
  seed=1664525u*seed+1013904223u;unsigned count=2+seed%31;ready(count);
  uint64_t last[SF_MAX_TASKS]={0};unsigned runs[SF_MAX_TASKS]={0};
  for(unsigned i=0;i<count;i++){seed=1664525u*seed+1013904223u;tasks[i].priority=seed%4;}
  for(unsigned step=1;step<=200;step++){
   ticks=step;Frame*f=schedule();CHECK(current>=0&&(unsigned)current<count&&f==&frames[current]&&core_last_arch==&tasks[current]);
   runs[current]++;last[current]=ticks;
   for(unsigned i=0;i<count;i++){uint64_t wait=ticks-last[i];if(wait>longest)longest=(unsigned)wait;CHECK(wait<=SF_PRIORITY_AGING_TICKS*SF_PRIORITY_MAX+count+1);}
  }
  for(unsigned i=0;i<count;i++)CHECK(runs[i]>0);
 }
 printf("SCHEDULER PASS: %u checks; actual selection/configuration, per-CPU runqueues %u words, affinity/migration, 1000 ready-set traces, maximum observed dispatch gap %u ticks, aliases/authority/reuse and bad return frame\n",checks,(unsigned)RQ_WORDS,longest);return 0;
}
