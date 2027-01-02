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
/* K1.6 的参照实现：把本核就绪集按槽位顺序交给 Rust 侧 sf_sched_pick，得到旧
 * 全表扫描策略的期望选择。prev 由 schedule() 以当前滴答重新入队，这里同样
 * 用 ticks 作为它的等待起点；预算耗尽按 ready=0 交给策略跳过。 */
static int reference_pick(unsigned count,int prev){
 SfSchedEntry e[SF_MAX_TASKS];uint16_t slots[SF_MAX_TASKS];unsigned n=0;int prev_pos=-1;
 for(unsigned i=0;i<count;i++){
  Task*t=&tasks[i];int running=(int)i==prev;
  if(t->state!=T_READY||(!running&&(t->cpu>=0||t->rq_cpu<0))||!(t->affinity&1u))continue;
  const Task*m=t->main?t:&tasks[t->main_slot];
  e[n]=(SfSchedEntry){running?ticks:t->ready_since,t->priority,(uint32_t)(running||m->cpu_budget==0||m->cpu_used<m->cpu_budget)};
  slots[n]=(uint16_t)i;if(running)prev_pos=(int)n;n++;
 }
 int k=sf_sched_pick(e,n,prev_pos,ticks);return k<0?-1:slots[k];
}
int main(void){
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
 ready(2);tasks[0].priority=0;tasks[1].priority=3;sched_relevel(&tasks[0]);sched_relevel(&tasks[1]);CHECK(schedule()==&frames[1]&&current==1);
 ticks=11;CHECK(schedule()==&frames[1]);ticks=12;CHECK(schedule()==&frames[0]);CHECK(schedule()==&frames[1]);
 CHECK(tasks[0].ready_since==12&&tasks[1].ready_since==12);
 /* Bad return frame is still rejected before entering the selected task. */
 ready(2);current=0;tasks[1].priority=3;sched_relevel(&tasks[1]);frames[1].rsp=0x800000000000ull;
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
 /* K1.6：分级位图的选择代价与就绪线程数无关。2 个与 64 个就绪线程每次选取
  * 检查的字数完全相同，且不超过 (SF_PRIORITY_MAX+1)×RQ_WORDS 加上级数。 */
 ready(2);ticks=0;rq_pick_words=0;
 {int lv=-1;int s=rq_pick(0,-1,&lv);CHECK(s==0&&lv==(int)SF_PRIORITY_DEFAULT);}
 unsigned cost2=rq_pick_words;
 ready(64);ticks=0;rq_pick_words=0;
 {int lv=-1;int s=rq_pick(0,-1,&lv);CHECK(s==0&&lv==(int)SF_PRIORITY_DEFAULT);}
 CHECK(rq_pick_words==cost2&&cost2<=(uint32_t)(RQ_WORDS*(SF_PRIORITY_MAX+1)+(SF_PRIORITY_MAX+1)));
 /* K1.6：老化准时——低优先级线程在 12 滴答后升到最高级并按环顺序轮转。 */
 ready(2);tasks[0].priority=0;tasks[1].priority=3;sched_relevel(&tasks[0]);sched_relevel(&tasks[1]);
 ticks=0;CHECK(schedule()==&frames[1]&&rq_stored_level(0,0)==0);
 ticks=11;CHECK(schedule()==&frames[1]&&rq_stored_level(0,0)==2);
 ticks=12;rq_age(0,12);CHECK(rq_stored_level(0,0)==3&&schedule()==&frames[0]);
 /* K1.6：预算耗尽的线程落进不可选级，窗口重置后自动回到可选级。 */
 ready(2);ticks=0;tasks[0].cpu_budget=1;tasks[0].cpu_used=1;sched_relevel(&tasks[0]);
 CHECK(rq_stored_level(0,0)==RQ_LEVEL_OFF&&runqueues[0].count==2);
 CHECK(schedule()==&frames[1]&&tasks[0].rq_cpu==0);
 ticks=1000;cpu_window_reset();
 CHECK(rq_stored_level(0,0)==3);
 ticks=1000;CHECK(schedule()==&frames[0]);
 /* Selection bound, with all 2..12 tasks continuously ready. This advances
  * one timer tick per actual dispatch, independently of syscall traffic. */
 uint32_t seed=0x591ac7u;unsigned longest=0;
 for(unsigned scenario=0;scenario<1000;scenario++){
  seed=1664525u*seed+1013904223u;unsigned count=2+seed%31;ready(count);
  uint64_t last[SF_MAX_TASKS]={0};unsigned runs[SF_MAX_TASKS]={0};
  for(unsigned i=0;i<count;i++){seed=1664525u*seed+1013904223u;tasks[i].priority=seed%4;sched_relevel(&tasks[i]);}
  for(unsigned step=1;step<=200;step++){
   ticks=step;
   /* 位图选择必须与参照策略逐槽一致：期望值由 Rust 侧 sf_sched_pick 在同一
    * 就绪集上算出（prev 按调度器口径以当前滴答重新入队）。 */
   int expect=reference_pick(count,(int)current);
   Frame*f=schedule();CHECK(current>=0&&(unsigned)current<count&&f==&frames[current]&&core_last_arch==&tasks[current]);
   CHECK((int)current==expect);
   runs[current]++;last[current]=ticks;
   for(unsigned i=0;i<count;i++){uint64_t wait=ticks-last[i];if(wait>longest)longest=(unsigned)wait;CHECK(wait<=SF_PRIORITY_AGING_TICKS*SF_PRIORITY_MAX+count+1);}
  }
  for(unsigned i=0;i<count;i++)CHECK(runs[i]>0);
 }
 /* K1.2：每 CPU 本地定时器。只有 CPU0 推进全局滴答，其他核只累加自己的
  * 计数；抢占 IPI 触发的重调度不产生滴答。 */
 ready(1);core_allow_schedule=1;ticks=5;cpus[0].ticks=cpus[1].ticks=0;sf_host_online_cpus=2;sf_host_current_cpu=0;
 Frame irq={0};irq.vector=VEC_APIC_TIMER;irq.cs=0x1b;
 CHECK(interrupt_dispatch(&irq)==&irq&&ticks==6&&cpus[0].ticks==1&&cpus[1].ticks==0&&core_last_save==&tasks[0]);
 CHECK(interrupt_dispatch(&irq)==&irq&&ticks==7&&cpus[0].ticks==2);
 Frame ipi={0};ipi.vector=VEC_PREEMPT_IPI;ipi.cs=0x1b;core_last_arch=0;
 CHECK(interrupt_dispatch(&ipi)==&ipi&&ticks==7&&cpus[0].ticks==2&&core_last_arch==&tasks[0]);
 /* 非 BSP 的本地定时器只动自己的计数：全局墙钟仍由 CPU0 保持。 */
 ready(1);ticks=7;cpus[0].ticks=2;sf_host_current_cpu=1;
 Frame ap={0};ap.vector=VEC_APIC_TIMER;
 CHECK(interrupt_dispatch(&ap)==&frames[0]&&ticks==7&&cpus[1].ticks==1&&cpus[0].ticks==2);
 sf_host_current_cpu=0;
 /* K1.3：定向 IPI 的目标集合只看"正在运行该 pid 线程"的核；排队中的任务
  * 不参与，别的进程也不参与。 */
 ready(3);sf_host_online_cpus=4;
 tasks[0].cpu=2;tasks[1].cpu=3;tasks[2].cpu=-1;
 CHECK(task_cpu_mask(tasks[0].pid)==(1ull<<2));
 tasks[1].pid=tasks[0].pid;CHECK(task_cpu_mask(tasks[0].pid)==((1ull<<2)|(1ull<<3)));
 tasks[1].cpu=SF_MAX_CPUS;CHECK(task_cpu_mask(tasks[0].pid)==(1ull<<2));
 CHECK(task_cpu_mask(77)==0);
 printf("SCHEDULER PASS: %u checks; actual selection/configuration, per-CPU runqueues %u words × %u levels, constant-cost bitmap pick vs reference sf_sched_pick on 200000 dispatches, aging promotion on the due tick, budget deferral/window readmission, affinity/migration, 1000 ready-set traces, maximum observed dispatch gap %u ticks, per-CPU local timer tick accounting, directed IPI target masks, aliases/authority/reuse and bad return frame\n",checks,(unsigned)RQ_WORDS,(unsigned)RQ_LEVELS,longest);return 0;
}
