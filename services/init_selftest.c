/* sf-init：启动自检与测试命令；仅 SPIRITFOX_BOOT_SELFTEST=1 的测试构建编译。 */
#include "init_internal.h"
#include "abi_corpus.h"
#include "persist_volume.h"
static void file_peer_test(void){
 long before=sf_task_cap_usage(1),during=-1,after=-1;int control=0,pid=0,r=0;unsigned completed=0;
 if(before<0||before>SF_CAP_LIMIT_MAX-2){r=SF_NO_SPACE;goto done;}
 control=sf_ep_create();if(control<0){r=control;control=0;goto done;}
 pid=spawn_package("foreigncap.sfmod",(uint32_t)control,RIGHT_RECV);if(pid<0){r=pid;pid=0;goto done;}
 long admitted=sf_task_cap_usage(1);if(admitted!=before+1){r=SF_BAD_FORMAT;goto done;}
 for(unsigned i=1;i<=64;i++){
  SfMessage gate;sf_message(&gate,OP_ECHO,i);r=sf_send((uint32_t)control,&gate);if(r)goto done;
  r=serve_once(1000);if(r!=SF_INVALID){if(!r)r=SF_BAD_FORMAT;goto done;}
  during=sf_task_cap_usage(1);if(during!=admitted){r=SF_BAD_FORMAT;goto done;}completed++;
 }
 {SfMessage gate;sf_message(&gate,OP_ECHO,65);gate.mode=1;r=sf_send((uint32_t)control,&gate);if(r)goto done;}
 {uint64_t end=sf_ticks()+100;long status;
  while((status=sf_sys(SYS_TASK_STATUS,(uint32_t)pid,0,0))==SF_TASK_RUNNING&&sf_ticks()<end)sf_yield();
  if(status==SF_TASK_RUNNING){r=SF_TIMEOUT;goto done;}if(status){r=(int)status;goto done;}}
done:
 if(pid>0&&sf_sys(SYS_TASK_STATUS,(uint32_t)pid,0,0)==SF_TASK_RUNNING)sf_sys(SYS_KILL,(uint32_t)pid,0,0);
 if(control>0)sf_cap_revoke((uint32_t)control);
 after=sf_task_cap_usage(1);if(before>=0&&after!=before)r=SF_BAD_FORMAT;
 sf_log(r?"FILE PEER TEST FAILED code=":"FILE PEER TEST PASSED code=");sf_number(r<0?-(int64_t)r:r);
 sf_log(" rounds=");sf_number(completed);sf_log(" before=");sf_number(before<0?0:(uint64_t)before);
 sf_log(" during=");sf_number(during<0?0:(uint64_t)during);sf_log(" after=");sf_number(after<0?0:(uint64_t)after);sf_log("\n");
}
static int channel_test(int echo_check){
 int a=launch_app_root("readprobe.sfk","/disk/etc"),b=launch_app_root("readprobe.sfk","/disk/etc");int er=echo_check?echo_call(echo_ep,echo_pid):0;int ar=a>0?wait_app(a):a,br=b>0?wait_app(b):b;
 if(!er&&!ar&&!br)sf_log(echo_check?"ECHO CHANNEL TEST PASSED\n":"RPC CHANNEL TEST PASSED\n");else{sf_log(echo_check?"echo-channels: failed e=":"rpc-channels: failed e=");sf_number(er<0?-(int64_t)er:er);sf_log(" a=");sf_number(ar<0?-(int64_t)ar:ar);sf_log(" b=");sf_number(br<0?-(int64_t)br:br);sf_log("\n");}return er?er:ar?ar:br;
}
static void echo_capacity_test(void){
 sf_assert(!echo_stop_service(),"echo capacity test stops current instance");int held[64],used=0,r=0;
 while(used<64&&(r=sf_sys(SYS_EP_CREATE,0,0,0))>0)held[used++]=r;
 sf_assert(r==SF_NO_SPACE&&used>0,"echo capacity test exhausts actual endpoint capability slots");
 sf_assert(echo_start_service()==SF_NO_SPACE&&manager.modules[echo_slot].state==MOD_STOPPED,"failed echo service allocation rolls back lifecycle");
 sf_assert(!sf_sys(SYS_CAP_REVOKE,held[--used],0,0),"echo capacity test releases one slot");
 sf_assert(echo_start_service()==SF_NO_SPACE&&manager.modules[echo_slot].state==MOD_STOPPED,"failed echo reply allocation reclaims service endpoint");
 while(used)sf_assert(!sf_sys(SYS_CAP_REVOKE,held[--used],0,0),"echo capacity test reclaims temporary endpoint");
 sf_assert(!echo_start_service()&&!echo_call(echo_ep,echo_pid),"echo restarts after endpoint allocation failures");sf_supervisor_enable(&echo_watch,sf_ticks(),1);echo_health_at=echo_after(sf_ticks(),100);sf_log("ECHO CAPACITY TEST PASSED\n");
}
static void native_capacity_test(void){
 long root_caps=sf_task_cap_usage(1);
 sf_assert(root_caps>=0,"native capacity records root capability usage");
 sf_assert(!native_stop_service(),"native capacity test stops current instance");int held[64],used=0,r=0;
 while(used<64&&(r=sf_sys(SYS_EP_CREATE,0,0,0))>0)held[used++]=r;
 sf_assert(r==SF_NO_SPACE&&used>0,"native capacity test exhausts root capability slots");
 sf_assert(native_start_service()==SF_NO_SPACE&&manager.modules[runtime_slot].state==MOD_STOPPED&&!runtime_reply&&!runtime_ep&&!runtime_pid,"native reply allocation failure rolls back registration");
 sf_assert(!sf_sys(SYS_CAP_REVOKE,held[--used],0,0),"native capacity releases one root slot");
 sf_assert(native_start_service()==SF_NO_SPACE&&manager.modules[runtime_slot].state==MOD_STOPPED&&!runtime_reply&&!runtime_ep&&!runtime_pid,"native service allocation failure reclaims reply");
 while(used)sf_assert(!sf_sys(SYS_CAP_REVOKE,held[--used],0,0),"native capacity releases held endpoint");
 int shared=sf_sys(SYS_EP_CREATE,0,0,0);sf_assert(shared>0,"native capacity creates shared idle receiver");uint32_t pids[SF_MAX_TASKS+8];unsigned count=0;
 /* 用 4 KiB 循环映像铺满进程槽，而不是加载 256 个模块：这里验证的是进程预算
  * 与超限错误码本身，模块装载吞吐另有独立测试；否则 256 预算下会慢到不可用。 */
 capacity_idle_image();
 SfLoadPlan plan={0};plan.size=sizeof(plan);plan.count=1;plan.image_base=SF_BASE;
 plan.segments[0]=(SfLoadSegment){0,4096,(uint64_t)tiny_image,5,0};
 while(count<SF_MAX_TASKS+8&&(r=(int)sf_spawn_limited(&plan,64))>0)pids[count++]=(uint32_t)r;
 sf_assert(r==SF_NO_SPACE&&count>0,"native capacity fills actual process resources");
 for(unsigned i=0;i<count;i++)
  sf_assert(sf_sys(SYS_TASK_STATUS,pids[i],0,0)==SF_TASK_RUNNING,"capacity probes are simultaneously live");
 int first=sf_sys(SYS_EP_CREATE,0,0,0),second=sf_sys(SYS_EP_CREATE,0,0,0);sf_assert(first>0&&second>0,"native process capacity test still has both root endpoint slots");
 sf_sys(SYS_CAP_REVOKE,first,0,0);sf_sys(SYS_CAP_REVOKE,second,0,0);
 sf_assert(native_start_service()==SF_NO_SPACE&&manager.modules[runtime_slot].state==MOD_STOPPED&&!runtime_reply&&!runtime_ep&&!runtime_pid,"failed native process creation reclaims both endpoints");
 for(unsigned i=0;i<count;i++){
  uint32_t pid=pids[i];
  sf_assert(!sf_sys(SYS_KILL,pid,0,0)&&!sf_sys(SYS_TASK_STATUS,pid,0,0),"capacity probe exits and is observed");
 }
 sf_assert(!sf_sys(SYS_CAP_REVOKE,shared,0,0),"capacity test retires shared endpoint");
 sf_assert(!native_start_service(),"native starts after real capability and process exhaustion");
 sf_assert(sf_task_cap_usage(1)==root_caps,"native capacity restores root capability usage");
 sf_supervisor_enable(&native_watch,sf_ticks(),1);native_health_at=echo_after(sf_ticks(),100);
 char line[64]="NATIVE CAPACITY TEST PASSED live_probes=",digits[10];
 unsigned used_bytes=sizeof("NATIVE CAPACITY TEST PASSED live_probes=")-1,n=0;
 while(count){digits[n++]=(char)('0'+count%10);count/=10;}
 while(n)line[used_bytes++]=digits[--n];
 line[used_bytes++]='\n';line[used_bytes]=0;sf_log(line);
}
static void native_drain_test(void){
 int a=launch_app_root("readprobe.sfk","/disk/etc"),b=launch_app_root("readprobe.sfk","/disk/etc");sf_assert(a>0&&b>0,"native drain holds two real application leases");
 sf_assert(native_stop_service()==SF_DEPENDENCY&&manager.modules[runtime_slot].state==MOD_ACTIVE,"busy explicit native stop preserves active provider");
 sf_assert(!sf_sys(SYS_KILL,runtime_pid,SF_DEVICE_GONE,0),"native drain terminates actual runtime");native_supervise();
 sf_assert(manager.modules[runtime_slot].state==MOD_DRAINING&&manager.modules[runtime_slot].resources[RES_LEASE]==2&&native_draining,"failed native waits for existing application leases");
 sf_assert(launch_app("hello.sfk")==SF_DRAINING,"failed native drain rejects new launches");
 int ar=wait_app(a),br=wait_app(b);sf_assert(!ar&&!br&&!manager.modules[runtime_slot].resources[RES_LEASE],"existing apps finish namespace RPC and release failed runtime leases");sf_log("NATIVE DRAIN TEST PASSED\n");
}
static void object_tests(void){
 int a=sf_ns_open(ns,1,"/","/tmp/notes",3),b=sf_ns_open(ns,1,"/","/tmp/notes",1);char text[32];
 sf_assert(sf_ns_read(ns,1,a,text,6)==6&&sf_ns_read(ns,1,b,text,6)==6&&!memcmp(text,"Spirit",6),"independent open offsets");
 int d=sf_ns_dup(ns,1,a);sf_ns_read(ns,1,d,text,3);sf_assert(sf_ns_seek(ns,1,a,0)==0&&sf_ns_read(ns,1,d,text,6)==6&&!memcmp(text,"Spirit",6),"duplicate descriptions share offset");
 sf_assert(sf_ns_read(ns,2,a,text,1)==SF_STALE_HANDLE,"file handles bound to process");sf_ns_close(ns,1,a);sf_ns_close(ns,1,d);sf_ns_close(ns,1,b);
 sf_assert(sf_ns_open(ns,1,"/home","/tmp/notes",1)==SF_DENIED&&sf_ns_open(ns,1,"/","/home/../tmp/notes",1)==SF_INVALID,"namespace root and traversal bounds");
 int rd=sf_ns_open(ns,1,"/","/run/pipe",1),wr=sf_ns_open(ns,1,"/","/run/pipe",2);
 sf_assert(sf_ns_seek(ns,1,rd,0)==SF_NOT_SEEKABLE&&sf_ns_read(ns,1,rd,text,1)==SF_WOULD_BLOCK,"pipe seek and WOULD_BLOCK");
 sf_ns_write(ns,1,wr,"abc",3);sf_assert((sf_ns_poll(ns,1,rd)&1)&&sf_ns_read(ns,1,rd,text,8)==3,"pipe poll and partial read");sf_ns_close(ns,1,wr);sf_assert(sf_ns_read(ns,1,rd,text,8)==0,"pipe EOF after final writer");sf_ns_close(ns,1,rd);
}
static void dependency_generation_tests(void){
 SfManager m={0};int p=sfmod_add(&m,"provider",0,0);sf_assert(p>=0&&!sfmod_start(&m,p),"dependency fixture provider active");
 int c=sfmod_add(&m,"consumer",1u<<p,0);sf_assert(c>=0&&!sfmod_start(&m,c)&&!sfmod_prepare(&m,c)&&!sfmod_stop(&m,c),"dependency fixture lease balanced");
 sf_assert(!sfmod_prepare(&m,p)&&!sfmod_stop(&m,p)&&!sfmod_unload(&m,p),"dependency fixture retires provider registration");
 int q=sfmod_add(&m,"replacement",0,0);sf_assert(q==p&&!sfmod_start(&m,q),"dependency provider slot reused by new generation");
 sf_assert(sfmod_start(&m,c)==SF_DEPENDENCY&&!m.modules[q].resources[RES_LEASE]&&m.modules[c].state==MOD_STOPPED,"stale dependency cannot bind replacement provider");
 sf_log("DEPENDENCY GENERATION TESTS PASSED\n");
}
static void lifecycle_tests(void){
 dependency_generation_tests();
 sf_assert(!echo_call(echo_ep,echo_pid),"user-space echo IPC without filesystem or sfexec");
 sfmod_acquire(&manager,echo_slot,RES_OPEN);sfmod_prepare(&manager,echo_slot);
 sf_assert(sfmod_acquire(&manager,echo_slot,RES_OPEN)==SF_DRAINING&&sfmod_stop(&manager,echo_slot)==SF_BUSY,"drain gate refuses new opens and busy unload");sfmod_cancel(&manager,echo_slot);sf_assert(!echo_call(echo_ep,echo_pid),"cancel stop restores existing service");sfmod_release(&manager,echo_slot,RES_OPEN);
 uint32_t deps[]={2,1};char chain[64];sf_assert(sfmod_cycle(deps,2,chain,sizeof(chain))==SF_DEPENDENCY&&!strcmp(chain,"A>B>A"),"dependency cycle reports A>B>A");
 int a=sfmod_add(&manager,"org.spiritfox.dependent",1u<<echo_slot,0);sfmod_start(&manager,a);sfmod_prepare(&manager,echo_slot);sf_assert(sfmod_stop(&manager,echo_slot)==SF_DEPENDENCY,"active dependent prevents provider unload");sfmod_cancel(&manager,echo_slot);sfmod_prepare(&manager,a);sfmod_stop(&manager,a);sfmod_unload(&manager,a);
 for(unsigned r=RES_TIMER;r<=RES_DMA;r++){sfmod_acquire(&manager,echo_slot,r);sfmod_prepare(&manager,echo_slot);sf_assert(sfmod_stop(&manager,echo_slot)==SF_BUSY,"resource ledger prevents premature reclaim");sfmod_cancel(&manager,echo_slot);sfmod_release(&manager,echo_slot,r);}
 uint32_t old_ep=echo_ep,old_pid=echo_pid,old_gen=manager.modules[echo_slot].generation;int old_slot=echo_slot;
 echo_slot=sfmod_add(&manager,"org.spiritfox.echo",0,0);sfmod_start(&manager,echo_slot);echo_ep=sf_sys(SYS_EP_CREATE,0,0,0);echo_pid=spawn_echo("echo.sfmod",echo_ep,RIGHT_RECV);
 sf_assert(echo_pid>0&&manager.modules[echo_slot].generation>old_gen&&!echo_call(old_ep,old_pid)&&!echo_call(echo_ep,echo_pid),"old and new service generations coexist");
 sfmod_prepare(&manager,old_slot);sfmod_stop(&manager,old_slot);sf_sys(SYS_KILL,old_pid,0,0);echo_forget(old_pid);sf_sys(SYS_CAP_REVOKE,old_ep,0,0);sfmod_unload(&manager,old_slot);SfMessage m;sf_message(&m,OP_ECHO,1);sf_assert(sf_send(old_ep,&m)==SF_STALE_HANDLE,"unloaded endpoint cannot alias a new generation");
}
static void runtime_tests(void){
 SfLoadPlan bad={0};bad.size=sizeof(bad);bad.count=1;bad.segments[0]=(SfLoadSegment){0,4096,(uint64_t)tiny_image,7,0};sf_assert(sf_sys(SYS_SPAWN,(uint64_t)&bad,0,0)==SF_INVALID,"process service rejects actual RWX load plan");
 bad.segments[0].flags=5;bad.device_rights=SF_DEVICE_WRITE;sf_assert(sf_sys(SYS_SPAWN,(uint64_t)&bad,0,0)==SF_INVALID,"process service rejects write right without device");bad.grant_device=1;bad.device_rights=2;sf_assert(sf_sys(SYS_SPAWN,(uint64_t)&bad,0,0)==SF_INVALID,"process service rejects unknown device rights");
 bad.grant_device=bad.device_rights=0;bad.arguments.count=SF_ARGUMENT_MAX+1;sf_assert(sf_sys(SYS_SPAWN,(uint64_t)&bad,0,0)==SF_INVALID,"kernel rejects argument count overflow");
 bad.arguments.count=1;bad.arguments.bytes=5;sf_assert(sf_sys(SYS_SPAWN,(uint64_t)&bad,0,0)==SF_INVALID,"kernel rejects argument offset into header");
 memset(&bad.arguments,0,sizeof(bad.arguments));bad.arguments.env_count=SF_ENVIRONMENT_MAX+1;sf_assert(sf_sys(SYS_SPAWN,(uint64_t)&bad,0,0)==SF_INVALID,"kernel rejects environment count overflow");
 bad.arguments.env_count=0;bad.arguments.reserved=1;sf_assert(sf_sys(SYS_SPAWN,(uint64_t)&bad,0,0)==SF_INVALID,"kernel rejects invocation reserved flags");sf_log("ARGUMENT PLAN TESTS PASSED\n");
 memset(&bad.arguments,0,sizeof(bad.arguments));
 const uint64_t invalid_bases[]={SF_ARGS,SF_STACK,SF_DMA,SF_PIE_MIN+4096,UINT64_MAX};for(unsigned i=0;i<sizeof(invalid_bases)/sizeof(*invalid_bases);i++){bad.image_base=invalid_bases[i];sf_assert(sf_sys(SYS_SPAWN,(uint64_t)&bad,0,0)==SF_INVALID,"process service rejects image base outside isolated arena");}
 sf_log("NATIVE BASE TESTS PASSED\n");
 int ep=sf_sys(SYS_EP_CREATE,0,0,0);SfMessage message;sf_message(&message,OP_ECHO,1);message.h.cap_count=2;sf_assert(sf_send(ep,&message)==SF_INVALID,"message carries at most one capability");message.h.cap_count=1;sf_assert(sf_send(ep,&message)==SF_DENIED,"capability transfer requires a valid delegatable handle");message.h.cap_count=0;
 for(unsigned i=0;i<8;i++)sf_assert(!sf_send(ep,&message),"bounded IPC queue accepts capacity");sf_assert(sf_send(ep,&message)==SF_WOULD_BLOCK,"full IPC queue applies backpressure");for(unsigned i=0;i<8;i++)sf_recv(ep,&message,sf_deadline(100));sf_assert(sf_recv(ep,&message,sf_deadline(20))==SF_TIMEOUT,"blocked receive expires on monotonic deadline");sf_sys(SYS_CAP_REVOKE,ep,0,0);
 int hello=launch_app("hello.sfk");sf_assert(hello>0,"sfexec validates and launches hello.sfk");sfmod_prepare(&manager,runtime_slot);sf_assert(sfmod_stop(&manager,runtime_slot)==SF_DEPENDENCY,"application pins runtime lease");sfmod_cancel(&manager,runtime_slot);
 sf_assert(wait_app(hello)==0,"hello.sfk writes through namespace RPC and exits");
 int pie_a=launch_app("pieprobe.sfk"),pie_b=launch_app("pieprobe.sfk");int pie_ar=pie_a>0?wait_app(pie_a):pie_a,pie_br=pie_b>0?wait_app(pie_b):pie_b;sf_assert(pie_a>0&&pie_b>0&&!pie_ar&&!pie_br,"two relocated images retain private pointers and independent writable data");sf_log("NATIVE PRIVATE IMAGES PASSED\n");
 int probe=launch_app("probe.sfk");sf_assert(probe>0&&wait_app(probe)==0,"forged handles pointers RWX and privilege amplification rejected");
 int reader=launch_app_root("fileprobe.sfk","/tmp");sf_assert(reader>0&&wait_app(reader)==0,"directory capability reads file and rejects escape and write amplification");
 uint64_t exited_at=sf_ticks();int exited=launch_app("exitbusy.sfk");sf_assert(exited>0&&wait_app(exited)==SF_BUSY&&sf_ticks()-exited_at<100,"exit code SF_BUSY is distinct from a live task");
 int fault=launch_app("fault.sfk");sf_assert(fault>0&&wait_app(fault)==-114&&!echo_call(echo_ep,echo_pid),"user kernel-memory write isolated");
 fault=launch_app("illegal.sfk");sf_assert(fault>0&&wait_app(fault)==-106,"illegal instruction isolated");
 fault=launch_app("nx.sfk");sf_assert(fault>0&&wait_app(fault)==-114,"non-executable user stack enforced");
 fault=launch_app("mmio.sfk");sf_assert(fault>0&&wait_app(fault)==-114,"IOMMU control MMIO inaccessible to ordinary user task");
 fault=launch_app("badrsp.sfk");sf_assert(fault>0&&wait_app(fault)==-113&&!echo_call(echo_ep,echo_pid),"noncanonical user stack is isolated before kernel return");
 int spin=launch_app("spinner.sfk");uint64_t before=sf_ticks();while(sf_ticks()<before+5)sf_yield();sf_assert(spin>0&&sf_sys(SYS_TASK_STATUS,spin,0,0)==SF_TASK_RUNNING&&!echo_call(echo_ep,echo_pid),"timer preempts noncooperating user task");sf_sys(SYS_KILL,spin,0,0);app_reap(spin);
 sfmod_prepare(&manager,runtime_slot);sf_assert(!sfmod_stop(&manager,runtime_slot),"runtime releases lease after application exit");
 sf_assert(launch_app("hello.sfk")==SF_STALE_HANDLE,"missing runtime returns diagnostic error");sfmod_start(&manager,runtime_slot);
 sf_sys(SYS_KILL,runtime_pid,SF_DEVICE_GONE,0);sf_assert(launch_app("hello.sfk")==SF_DEVICE_GONE&&!echo_call(echo_ep,echo_pid),"runtime death is diagnosed without harming other services");uint32_t old_reply=runtime_reply;sf_assert(!native_stop_service()&&!native_start_service(),"runtime restarts after failure");sf_assert(runtime_reply&&runtime_reply!=old_reply,"runtime reply endpoint recreated after failure");
}
static void priority_test(void){
 int a=launch_app("spinner.sfk"),b=launch_app("spinner.sfk");sf_assert(a>0&&b>0,"priority test owns two noncooperating tasks");
 sf_assert(sf_sys(SYS_TASK_PRIORITY,a,0,SF_PRIORITY_QUERY)==SF_PRIORITY_DEFAULT&&sf_sys(SYS_TASK_PRIORITY,b,0,SF_PRIORITY_QUERY)==SF_PRIORITY_DEFAULT,"new tasks start at default priority");
 sf_assert(sf_sys(SYS_TASK_PRIORITY,a,SF_PRIORITY_MAX,SF_PRIORITY_SET)==SF_PRIORITY_MAX&&sf_sys(SYS_TASK_PRIORITY,b,SF_PRIORITY_MAX,SF_PRIORITY_SET)==SF_PRIORITY_MAX,"root raises both timer-preempted spinners");
 sf_assert(sf_sys(SYS_TASK_PRIORITY,1,SF_PRIORITY_MIN,SF_PRIORITY_SET)==SF_PRIORITY_MIN,"root lowers itself for aging test");
 uint64_t before=sf_ticks();while(sf_ticks()-before<40)sf_yield();
 sf_assert(sf_sys(SYS_TASK_STATUS,a,0,0)==SF_TASK_RUNNING&&sf_sys(SYS_TASK_STATUS,b,0,0)==SF_TASK_RUNNING,"lowest-priority manager progresses while both high tasks remain alive");
 sf_assert(sf_sys(SYS_TASK_PRIORITY,1,SF_PRIORITY_DEFAULT,SF_PRIORITY_SET)==SF_PRIORITY_DEFAULT,"root restores normal priority");
 sf_assert(!sf_sys(SYS_KILL,a,0,0)&&!sf_sys(SYS_KILL,b,0,0),"priority test stops owned tasks");app_reap(a);app_reap(b);
 sf_assert(sf_sys(SYS_TASK_PRIORITY,a,0,SF_PRIORITY_QUERY)==SF_NOT_FOUND&&sf_sys(SYS_TASK_PRIORITY,b,0,SF_PRIORITY_QUERY)==SF_NOT_FOUND,"priority queries reject retired tasks");
 sf_log("PRIORITY SCHEDULER TEST PASSED\n");
}
static void ipc_stats_test(void){
 SfIpcStats before,after;memset(&before,0xa5,sizeof(before));
 sf_assert(sf_sys(SYS_IPC_STATS,(uint64_t)&before,sizeof(before)-1,0)==SF_INVALID&&before.size==0xa5a5a5a5u,"IPC counters reject size without touching output");
 sf_assert(sf_sys(SYS_IPC_STATS,(uint64_t)&before,sizeof(before),1)==SF_INVALID,"IPC counters reject reserved field");
 sf_assert(sf_ipc_stats((void*)SF_BUNDLE)==SF_DENIED,"IPC counters refuse read-only output buffer");
 int ep=sf_sys(SYS_EP_CREATE,0,0,0);sf_assert(ep>0&&!ipc_stats_read(&before),"root reads IPC counters without extra endpoint allocation");
 SfMessage m;sf_message(&m,OP_ECHO,0xc0b1);sf_assert(!sf_send(ep,&m)&&sf_recv(ep,&m,sf_deadline(100))==1,"private IPC round trip for copy observation");
 sf_assert(!ipc_stats_read(&after)&&ipc_copy_increased(before.send_bytes,after.send_bytes)&&ipc_copy_increased(before.receive_bytes,after.receive_bytes),"actual IPC user copies increase counters");
 sf_assert(!sf_sys(SYS_CAP_CLOSE,ep,0,0),"IPC counter diagnostic releases private endpoint");
 sf_log("IPC COPY TEST PASSED\n");
}

static void page_quota_test(void){
 long root_used=sf_task_page_usage(1);sf_assert(root_used>0,"root pool-page ownership is counted");
 memset(tiny_image,0,4096);tiny_image[0]=0xeb;tiny_image[1]=0xfe;
 SfLoadPlan p={0};p.size=sizeof(p);p.count=1;p.image_base=SF_BASE;p.segments[0]=(SfLoadSegment){0,4096,(uint64_t)tiny_image,5,0};
 for(unsigned i=0;i<32;i++)sf_assert(sf_spawn_limited(&p,1)==SF_NO_SPACE&&sf_task_page_usage(1)==root_used,"tiny construction budgets roll back without charging parent");
 int pid=sf_spawn_limited(&p,64);sf_assert(pid>1,"explicit page budget admits isolated loop");
 long used=sf_task_page_usage(pid);sf_assert(used>0&&used<=64&&sf_task_page_limit(pid,0,SF_LIMIT_QUERY)==64,"page tables and private image fit configured budget");
 sf_assert(sf_task_page_limit(pid,used-1,SF_LIMIT_SET)==SF_BUSY&&sf_task_page_limit(pid,0,SF_LIMIT_QUERY)==64,"below-used page lowering is busy with no mutation");
 sf_assert(sf_task_page_limit(pid,used,SF_LIMIT_SET)==used&&sf_task_page_usage(pid)==used,"exact-used lowering preserves private mappings");
 uint64_t before=sf_ticks();while(sf_ticks()-before<3)sf_yield();
 sf_assert(sf_sys(SYS_TASK_STATUS,pid,0,0)==SF_TASK_RUNNING,"budgeted noncooperating task remains isolated and preemptible");
 sf_assert(!sf_sys(SYS_KILL,pid,0,0),"page quota diagnostic kills owned loop");
 sf_assert(sf_task_page_usage(pid)==SF_NOT_FOUND&&sf_task_page_limit(pid,0,SF_LIMIT_QUERY)==SF_NOT_FOUND&&sf_task_page_usage(1)==root_used,"dead owner reclaimed without changing parent usage");
 pid=sf_sys(SYS_SPAWN,(uint64_t)&p,0,0);sf_assert(pid>1&&sf_task_page_limit(pid,0,SF_LIMIT_QUERY)==SF_PAGE_LIMIT_MAX,"ordinary spawn on reused slot defaults independently");
 sf_assert(!sf_sys(SYS_KILL,pid,0,0)&&sf_task_page_usage(1)==root_used,"default child cleanup preserves parent accounting");
 sf_log("PAGE QUOTA TEST PASSED\n");
}

static void child_test_signal(uint32_t pid,uint64_t stage){Child*c=child(pid);SfMessage m;sf_message(&m,OP_ECHO,stage);sf_assert(c&&!sf_send(c->reply,&m),"diagnostic signals owned child");}
static void cap_limit_wait(uint32_t pid,uint64_t stage){
 SfMessage m;long from=sf_recv(fs_ep,&m,sf_deadline(3000));sf_assert(from==(long)pid&&m.h.flags==pid&&m.h.opcode==OP_HELLO&&m.h.request_id==stage&&!m.status,"cap limit test authenticates child stage");
}
static int namespace_probe_wait(uint32_t pid){
 uint64_t until=sf_ticks()+1000;
 while(sf_ticks()<until){
  sf_storage_broker(0);SfMessage m;long from=sf_recv(fs_ep,&m,sf_deadline(1));if(from<0){if(from!=SF_TIMEOUT)return(int)from;continue;}
  Child*c=child((uint32_t)from);if(!c)return SF_DENIED;
  if(from==(long)pid&&m.h.flags==pid&&m.h.opcode==OP_HELLO&&m.h.request_id==1&&!m.status&&!m.h.cap_count)return 0;
  sf_file_dispatch_as(ns,(uint32_t)from,&c->root,&m,c->uid,c->gid);int r=sf_send(c->reply,&m);if(r)return r;
 }return SF_TIMEOUT;
}
static int transaction_fingerprint(uint8_t out[96]){
 uint8_t*buffer=sf_storage_scratch();unsigned first=SF_FS_PERSIST_LBA,end=first+SF_STORAGE_SNAPSHOT_BYTES/512;
 for(unsigned group=0;group<3;group++){
  unsigned count=end-first;if(count>SF_STORAGE_SNAPSHOT_BYTES/512)count=SF_STORAGE_SNAPSHOT_BYTES/512;
  for(unsigned i=0;i<count;i++){int r=sf_storage_sector_read(0,first+i,buffer+i*512);if(r)return r;}
  sf_sha256(out+group*32,buffer,count*512);first+=count;
 }return first==end?0:SF_INVALID;
}
typedef struct {uint32_t fs,ep,reply,driver;uint64_t instance,bytes;int writable;} FenceView;
static int fence_view(FenceView*out){
 memset(out,0,sizeof(*out));out->fs=sf_storage_namespace_pid();out->instance=sf_storage_admission_instance();
 return sf_storage_driver(&out->ep,&out->reply,&out->driver,&out->bytes,&out->writable);
}
static int fence_raw_refused(unsigned op,unsigned mode){
 SfMessage m;sf_message(&m,op,1);m.h.deadline_ns=0;m.mode=mode;
 if(op==OP_NS_CREATE){
  /* The existing trusted CREATE codec: owner=0, uid=0, gid=0, mode=0644,
   * followed by one NUL-terminated path. No new wire operation is used. */
  uint32_t fields[]={0,0,0,0644};static const char path[]="/tmp/persist-fence-forbidden";
  memcpy(m.data,fields,sizeof(fields));memcpy(m.data+sizeof(fields),path,sizeof(path));m.length=sizeof(fields)+sizeof(path);m.offset=1;
 }
 SfMessage before=m;int64_t r=sf_storage_namespace_exchange(0,&m);
 return r==SF_DRAINING&&!memcmp(&m,&before,sizeof(m))?0:SF_BAD_FORMAT;
}
/* Root-only, lexical owner diagnostic. It never clears an unknown write,
 * force-releases a fence, or stops/replaces any provider. A failed context
 * check leaves the genuine token held and reports it rather than repairing. */
static int persist_fence_healthy_test(void){
 if(sf_persist_fenced())return SF_BUSY;
 if(sf_persist_security_error())return sf_persist_security_error();
 int r=SF_BAD_FORMAT,h[8]={0},ram_created=0;uint64_t token=0,load=0,probe=0,first=0;
 static const char ram_path[]="/tmp/persist-fence-ram";
 FenceView before,after;SfRuntimeTrust trust=sf_trust;uint8_t digest[96],end[96];char text[96];
#define FENCE_CHECK(c) do{if(!(c)){sf_log("persist-fence: failed line=");sf_number(__LINE__);sf_log("\n");goto done;}}while(0)
 FENCE_CHECK(!sf_persist_quiescent()&&!fence_view(&before)&&before.instance&&before.writable&&!transaction_fingerprint(digest));
 h[0]=sf_ns_open(ns,1,"/","/tmp",OPEN_READ|OPEN_WRITE|OPEN_DIRECTORY);FENCE_CHECK(h[0]>0);
 const char*mounted[]={"/persist/notes","/disk/etc/readme.txt"};
 for(unsigned i=0;i<2;i++){
  h[1]=sf_ns_open(ns,1,"/",mounted[i],OPEN_READ);FENCE_CHECK(h[1]>0);
  h[2]=sf_ns_dup(ns,1,(uint32_t)h[1]);FENCE_CHECK(h[2]>0);probe=99;
  FENCE_CHECK(sf_persist_fence_begin(&probe)==SF_BUSY&&!probe&&!sf_persist_fenced());
  FENCE_CHECK(!sf_ns_close(ns,1,(uint32_t)h[1]));h[1]=0;probe=99;
  FENCE_CHECK(sf_persist_fence_begin(&probe)==SF_BUSY&&!probe&&!sf_persist_fenced());
  FENCE_CHECK(!sf_ns_close(ns,1,(uint32_t)h[2]));h[2]=0;
 }
 FENCE_CHECK(!sf_persist_load_begin(&load)&&load);probe=99;
 FENCE_CHECK(sf_persist_fence_begin(&probe)==SF_BUSY&&!probe);
 FENCE_CHECK(sf_persist_load_end(0)==SF_STALE_HANDLE&&sf_persist_load_end(load==1?2:1)==SF_STALE_HANDLE);
 FENCE_CHECK(!sf_persist_load_end(load));load=0;
 sf_log("PERSIST FENCE DRAIN PASSED\n");
 FENCE_CHECK(!sf_persist_fence_begin(&token)&&token&&sf_persist_fenced());first=token;probe=99;
 SfPersistCaptureStatus capture,capture_again;
 FENCE_CHECK(!sf_persist_fence_capture(token)&&!sf_persist_fence_capture_status(token,&capture)&&
             capture.phase==SF_PERSIST_CAPTURE_CAPTURED&&capture.authenticated&&capture.snapshot.generation);
 FENCE_CHECK(sf_persist_fence_capture(token)==SF_DRAINING&&!sf_persist_fence_capture_status(token,&capture_again)&&
             !memcmp(&capture,&capture_again,sizeof(capture)));
 sf_log("PERSIST SNAPSHOT CAPTURE PASSED\n");
 FENCE_CHECK(sf_persist_fence_begin(&probe)==SF_BUSY&&probe==99);
 FENCE_CHECK(sf_persist_fence_cancel(0)==SF_STALE_HANDLE&&sf_persist_fence_cancel(token==1?2:1)==SF_STALE_HANDLE&&sf_persist_fenced());
 FENCE_CHECK(!sf_persist_quiescent());
 sf_ns_mount_hooks(ns,0,0);SfNsRead old=sf_ns_external(ns,0,0,0);sf_ns_projection_backend(ns,0);
 FENCE_CHECK(old&&sf_ns_external(ns,0,0,0)==old);sf_ns_init(ns,0);
 const SfMountEntry denied[]={{"/tmp/persist-fence-mount",NODE_DIR,1,0,0}};
 FENCE_CHECK(sf_ns_mount_publish(ns,denied,1,1)==SF_DRAINING&&sf_ns_unmount(ns,1)==SF_DRAINING);
 FENCE_CHECK(sf_ns_assign(ns,ram_path,0,0,0644)==SF_DRAINING&&sf_ns_project(ns,ram_path,0)==SF_DRAINING&&sf_ns_protect(ns,ram_path)==SF_DRAINING);
 FENCE_CHECK(!fence_raw_refused(OP_NS_BACKENDS,SF_NS_B_ALL)&&!fence_raw_refused(OP_NS_UNMOUNT,1)&&!fence_raw_refused(OP_FS_STOP,0));
 const unsigned forbidden[]={NODE_DISK,NODE_PROJECTION,0,UINT32_MAX};
 for(unsigned i=0;i<sizeof(forbidden)/sizeof(*forbidden);i++){
  FENCE_CHECK(sf_ns_create_owned(ns,"/tmp/persist-fence-forbidden",forbidden[i],1,0,0,0644)==SF_DRAINING);
  FENCE_CHECK(!fence_raw_refused(OP_NS_CREATE,forbidden[i]));
 }
 FENCE_CHECK(sf_ns_open(ns,1,"/","/tmp/persist-fence-forbidden",OPEN_READ)==SF_NOT_FOUND);
 for(unsigned i=0;i<2;i++)FENCE_CHECK(sf_ns_open(ns,1,"/",mounted[i],OPEN_READ)==SF_DRAINING);
 h[3]=sf_ns_open(ns,1,"/","/",OPEN_READ|OPEN_DIRECTORY);FENCE_CHECK(h[3]>0);
 FENCE_CHECK(sf_ns_openat(ns,1,(uint32_t)h[3],"persist/notes",OPEN_READ)==SF_DRAINING&&sf_ns_openat(ns,1,(uint32_t)h[3],"disk/etc/readme.txt",OPEN_READ)==SF_DRAINING);
 SfFileStat stat;FENCE_CHECK(!sf_ns_stat(ns,1,(uint32_t)h[0],&stat)&&stat.type==NODE_DIR);
 FENCE_CHECK(sf_storage_namespace_disk_live()==SF_DRAINING);
 FENCE_CHECK(sf_ns_client_healthy()&&sf_storage_namespace_pid()==before.fs);
 sf_log("PERSIST FENCE OWNER GUARDS PASSED\n");
 /* Creation must own a previously absent path; never replace user RAM data. */
 FENCE_CHECK(!sf_ns_create(ns,ram_path,NODE_FILE,0));ram_created=1;
 h[4]=sf_ns_openat(ns,1,(uint32_t)h[0],"persist-fence-ram",OPEN_READ|OPEN_WRITE);FENCE_CHECK(h[4]>0);
 FENCE_CHECK(sf_ns_write(ns,1,(uint32_t)h[4],"fenced-ram",10)==10&&!sf_ns_seek(ns,1,(uint32_t)h[4],0)&&sf_ns_read(ns,1,(uint32_t)h[4],text,10)==10&&!memcmp(text,"fenced-ram",10));
 h[6]=sf_ns_open(ns,1,"/","/proc/uptime",OPEN_READ);FENCE_CHECK(h[6]>0&&sf_ns_read(ns,1,(uint32_t)h[6],text,sizeof(text))>0);
 FENCE_CHECK(!echo_call(echo_ep,echo_pid));long caps=sf_task_cap_usage(1);
 FENCE_CHECK(caps>=0&&launch_app("hello.sfk")==SF_DRAINING&&sf_task_cap_usage(1)==caps);
 probe=UINT64_MAX;FENCE_CHECK(sf_persist_notes_size(&probe)==SF_DRAINING&&probe==UINT64_MAX);
 FENCE_CHECK(sf_storage_load("/disk/bin/diskhello.sfk",text,sizeof(text))==SF_DRAINING&&sf_storage_transaction(1)==SF_DRAINING);
 FENCE_CHECK(sf_persist_begin()==SF_DRAINING&&sf_persist_finish(0)==SF_DRAINING);
 FENCE_CHECK(!transaction_fingerprint(end)&&!memcmp(digest,end,sizeof(digest))&&!memcmp(&trust,&sf_trust,sizeof(trust)));
 sf_log("PERSIST FENCE RAM AND BUNDLE PASSED\n");
 for(unsigned i=1;i<8;i++)if(h[i]>0){FENCE_CHECK(!sf_ns_close(ns,1,(uint32_t)h[i]));h[i]=0;}
 FENCE_CHECK(!sf_ns_unlink(ns,1,(uint32_t)h[0],"persist-fence-ram"));ram_created=0;
 FENCE_CHECK(!sf_persist_fence_capture_status(token,&capture_again)&&!memcmp(&capture,&capture_again,sizeof(capture)));
 FENCE_CHECK(!sf_persist_fence_cancel(token));token=0;
 FENCE_CHECK(!sf_persist_fence_begin(&token)&&token&&token!=first);
 FENCE_CHECK(sf_persist_fence_cancel(first)==SF_STALE_HANDLE&&sf_persist_fenced()&&!sf_persist_quiescent());first=token;
 FENCE_CHECK(!sf_persist_fence_cancel(token));token=0;
 FENCE_CHECK(sf_persist_fence_cancel(first)==SF_STALE_HANDLE&&!sf_persist_fenced());
 sf_log("PERSIST FENCE TOKENS PASSED\n");
 for(unsigned i=0;i<2;i++){
  h[1]=sf_ns_open(ns,1,"/",mounted[i],OPEN_READ);FENCE_CHECK(h[1]>0&&sf_ns_read(ns,1,(uint32_t)h[1],text,sizeof(text))>0);
  FENCE_CHECK(!sf_ns_close(ns,1,(uint32_t)h[1]));h[1]=0;
 }
 h[6]=sf_ns_open(ns,1,"/","/proc/uptime",OPEN_READ);FENCE_CHECK(h[6]>0&&sf_ns_read(ns,1,(uint32_t)h[6],text,sizeof(text))>0);
 FENCE_CHECK(!sf_ns_close(ns,1,(uint32_t)h[6]));h[6]=0;
 int pid=launch_app("hello.sfk");FENCE_CHECK(pid>0&&!wait_app(pid));
 FENCE_CHECK(!fence_view(&after)&&!memcmp(&before,&after,sizeof(before))&&sf_ns_client_healthy()&&!sf_persist_quiescent());
 FENCE_CHECK(!transaction_fingerprint(end)&&!memcmp(digest,end,sizeof(digest))&&!memcmp(&trust,&sf_trust,sizeof(trust)));r=0;
done:
 for(unsigned i=1;i<8;i++)if(h[i]>0&&sf_ns_close(ns,1,(uint32_t)h[i]))r=SF_BAD_FORMAT;
 if(h[0]>0){
  if(ram_created&&sf_ns_unlink(ns,1,(uint32_t)h[0],"persist-fence-ram"))r=SF_BAD_FORMAT;
  if(sf_ns_close(ns,1,(uint32_t)h[0]))r=SF_BAD_FORMAT;
 }
 if(load&&sf_persist_load_end(load))r=SF_BAD_FORMAT;
 if(token){int released=sf_persist_fence_cancel(token);if(released){sf_log("persist-fence: owner retained token=");sf_number(token);sf_log("\n");r=released;}}
#undef FENCE_CHECK
 return r;
}
static int persist_fence_unknown_test(void){
 if(!sf_persist_uncertain()||sf_persist_fenced())return SF_INVALID;
 for(unsigned i=0;i<2;i++){
  uint64_t token=99,notes=UINT64_MAX;
  if(sf_persist_fence_begin(&token)!=SF_COMMIT_UNCERTAIN||token||sf_persist_fenced()||
     sf_persist_fence_cancel(0)!=SF_STALE_HANDLE||sf_persist_fence_cancel(1)!=SF_STALE_HANDLE||
     sf_persist_security_error()!=SF_COMMIT_UNCERTAIN||sf_persist_quiescent()!=SF_COMMIT_UNCERTAIN||
     sf_storage_quiescent()!=SF_BUSY||sf_storage_unmount()!=SF_BUSY||
     sf_persist_notes_size(&notes)!=SF_COMMIT_UNCERTAIN||notes!=UINT64_MAX||
     sf_persist_begin()!=SF_COMMIT_UNCERTAIN||sf_persist_finish(0)!=SF_COMMIT_UNCERTAIN||
     launch_app("hello.sfk")!=SF_COMMIT_UNCERTAIN||!sf_persist_uncertain()||!sf_ns_client_healthy())return SF_BAD_FORMAT;
 }
 return echo_call(echo_ep,echo_pid);
}
static void persist_fence_test(const char*mode){
 int r=!strcmp(mode,"healthy")?persist_fence_healthy_test():!strcmp(mode,"unknown")?persist_fence_unknown_test():SF_INVALID;
 if(r){sf_log("persist-fence: refused code=");sf_number(r<0?-(int64_t)r:r);sf_log("\n");}
 else sf_log(!strcmp(mode,"healthy")?"PERSIST FENCE HEALTHY PASSED\n":"PERSIST FENCE UNKNOWN DIRTY PASSED\n");
}
/* Destructive diagnostic for a disposable test VM only: it never restarts a
 * stopped provider, activates a candidate, or force-releases its owner. */
static int persist_candidate_probe(const SfRuntimeTrust*trust,SfPersistCandidateImage*out,void*context){
 (void)context;
 const uint8_t*data=0;uint64_t bytes=0;
 int r=sf_bundle_find((const void*)boot->bundle,boot->bundle_bytes,"sf-persist.sfmod",&data,&bytes);
 if(r)return r;
 /* The previous boot loads already own this scratch. Inspection neither
  * grows it nor calls the ordinary fenced package/spawn entry points. */
 if(!img_stage||!img_stage_bytes)return SF_NO_SPACE;
 size_t cap=img_stage_bytes>SF_IMAGE_MAX?SF_IMAGE_MAX:(size_t)img_stage_bytes;
 return sf_persist_candidate_prepare(trust,data,bytes,(void*)img_stage,cap,out);
}
static int64_t persist_candidate_spawn_idle(const SfRuntimeTrust*trust,uint32_t ep,uint32_t reply,void*context){
 (void)context;
 SfPersistCandidateImage candidate;
 /* Re-authenticate immediately before spawn. An earlier inspected plan is
  * not reused as authority and no fenced normal-loader entry is opened. */
 int r=persist_candidate_probe(trust,&candidate,0);if(r)return r;
 candidate.plan.grant_manager=reply;candidate.plan.grant_service=ep;
 candidate.plan.service_rights=RIGHT_RECV;
 return sf_sys(SYS_SPAWN,(uint64_t)&candidate.plan,0,0);
}
typedef struct {SfFsDev view;int fail_read;} CandidateMedia;
static int persist_candidate_sector(void*context,uint64_t lba,uint8_t out[512]){
 CandidateMedia*media=context;
 if(!media||!out||lba>=SF_FS_VOLUME_SECTORS)return SF_INVALID;
 if(media->fail_read)return SF_DEVICE_GONE;
 /* Bind once per fenced verification. The candidate speaks volume-relative
  * LBAs, while the storage driver expects absolute disk sectors. */
 if(!media->view.read){
  uint64_t bytes=0;int r=sf_storage_driver(0,0,0,&bytes,0);if(r)return r;
  if(!bytes||bytes%512)return SF_INVALID;
  SfFsDev disk={.read=sf_storage_sector_read,.sectors=bytes/512,.logical_bytes=512};
  r=sf_persist_volume_read_view(&media->view,&disk,SF_FS_PERSIST_LBA,SF_FS_VOLUME_SECTORS);
  if(r)return r;
 }
 return sf_fs_dev_read(&media->view,lba,out);
}
static uint64_t held_candidate_token;
static void persist_candidate_stage_test(void){
 int r=SF_NOT_FOUND;uint64_t token=held_candidate_token;if(!token)goto done;
 SfPersistStopStatus stop_before,stop_after;SfPersistCaptureStatus capture_before,capture_after;
 SfPersistIdleStatus before,after;SfPersistCapsStatus caps,again;
 SfRuntimeTrust trust=sf_trust;uint8_t disk_before[96],disk_after[96];
 long root_caps=sf_task_cap_usage(1);
 if(root_caps<0||sf_persist_candidate_status(token,&before)||before.phase!=SF_PERSIST_IDLE_PREPARED||
    sf_persist_fence_stop_status(token,&stop_before)||sf_persist_fence_capture_status(token,&capture_before)||
    transaction_fingerprint(disk_before)){r=SF_DRAINING;goto done;}
 r=sf_persist_candidate_stage_caps(token);
 if(sf_persist_candidate_status(token,&after)||sf_persist_candidate_caps_status(token,&caps)||
    sf_persist_fence_stop_status(token,&stop_after)||memcmp(&stop_before,&stop_after,sizeof(stop_before))||
    sf_persist_fence_capture_status(token,&capture_after)||memcmp(&capture_before,&capture_after,sizeof(capture_before))||
    transaction_fingerprint(disk_after)||memcmp(disk_before,disk_after,sizeof(disk_before))||
    memcmp(&trust,&sf_trust,sizeof(trust))||!sf_persist_fenced()||after.pid!=before.pid){r=SF_BAD_FORMAT;goto done;}
 if(!r){
  if(after.phase!=SF_PERSIST_IDLE_STAGED||caps.phase!=SF_PERSIST_CAPS_READY||caps.error||caps.allocation_unknown||
     !caps.parent[0]||!caps.parent[1]||caps.parent[0]==caps.parent[1]||
     caps.parent[0]==stop_before.driver_ep||caps.parent[1]==stop_before.driver_reply||
     sf_task_cap_usage(1)!=root_caps+2||sf_task_cap_usage(after.pid)!=4||
     sf_sys(SYS_TASK_STATUS,after.pid,0,0)!=SF_TASK_RUNNING||
     sf_persist_candidate_stage_caps(token)!=SF_DRAINING||sf_persist_candidate_caps_status(token,&again)||
     memcmp(&caps,&again,sizeof(caps))){r=SF_BAD_FORMAT;goto done;}
  sf_log("PERSIST PROVISIONAL CAPS READY phase=11 pid=");sf_number(after.pid);
  sf_log(" root-parents=2 candidate-caps=4 preserved=1\n");return;
 }
 if(after.phase==SF_PERSIST_IDLE_FAILED&&caps.phase==SF_PERSIST_CAPS_FAILED&&caps.branches_retired&&
    !caps.parent[0]&&!caps.parent[1]&&!caps.allocation_unknown&&sf_task_cap_usage(1)==root_caps&&
    sf_task_cap_usage(after.pid)==2&&sf_sys(SYS_TASK_STATUS,after.pid,0,0)==SF_TASK_RUNNING&&
    sf_persist_candidate_stage_caps(token)==SF_DRAINING&&!sf_persist_candidate_caps_status(token,&again)&&
    !memcmp(&caps,&again,sizeof(caps))){
  sf_log("PERSIST PROVISIONAL CAPS FAILED CLOSED code=");sf_number((uint64_t)-r);
  sf_log(" parents-retired=1 candidate-caps=2 preserved=1\n");
 }
done:
 if(r){sf_log("persist-candidate-stage: refused code=");sf_number(r<0?(uint64_t)-r:(uint64_t)r);sf_log("\n");}
}
static void persist_candidate_driver_info_test(void){
 uint64_t token=held_candidate_token;
 long root_caps=sf_task_cap_usage(1);
 int result=token?sf_persist_candidate_driver_info(token):SF_NOT_FOUND;
 SfPersistDriverInfoStatus report;
 SfStorageReplyOwner owner;
 if(!result){
  if(sf_persist_candidate_driver_info_status(token,&report)||!report.released||!report.sectors||
     sf_storage_reply_status(&owner)||owner.phase!=SF_STORAGE_REPLY_ROOT||owner.serial!=report.serial||
     !sf_persist_fenced()||sf_persist_candidate_driver_info(token)!=SF_DRAINING)result=SF_BAD_FORMAT;
  uint8_t sector[512];
  if(!result)result=sf_storage_sector_read(0,0,sector);
  if(!result){
   uint8_t digest[32];
   static const char prefix[]="PERSIST CANDIDATE ROOT READBACK sha256=";
   static const char hex[]="0123456789abcdef";
   char line[sizeof(prefix)+2*sizeof(digest)+1];
   memcpy(line,prefix,sizeof(prefix)-1);
   sf_sha256(digest,sector,sizeof(sector));
   char*encoded=line+sizeof(prefix)-1;
   for(unsigned i=0;i<sizeof(digest);i++){
    encoded[2*i]=hex[digest[i]>>4];
    encoded[2*i+1]=hex[digest[i]&15];
   }
   encoded[2*sizeof(digest)]='\n';
   encoded[2*sizeof(digest)+1]=0;
   sf_log(line);
   sf_log("PERSIST CANDIDATE DRIVER INFO PASSED sectors=");sf_number(report.sectors);
   sf_log(" serial=");sf_number(report.serial);sf_log("\n");return;
  }
 }else if(root_caps>=4&&token&&!sf_persist_candidate_driver_info_status(token,&report)&&
          !report.released&&report.error==result&&!report.sectors&&
          !sf_storage_reply_status(&owner)&&owner.phase==SF_STORAGE_REPLY_TAINTED&&
          owner.serial==report.serial&&owner.error==result){
  SfPersistIdleStatus idle;
  SfPersistCapsStatus caps;
  uint8_t sector_probe[512];
  memset(sector_probe,0xa7,sizeof(sector_probe));
  if(!sf_persist_candidate_status(token,&idle)&&idle.phase==SF_PERSIST_IDLE_FAILED&&
     !sf_persist_candidate_caps_status(token,&caps)&&caps.phase==SF_PERSIST_CAPS_FAILED&&
     caps.branches_retired&&!caps.parent[0]&&!caps.parent[1]&&sf_task_cap_usage(1)==root_caps-2&&
     sf_task_cap_usage(idle.pid)==2&&sf_sys(SYS_TASK_STATUS,caps.binding.driver_pid,0,0)==SF_TASK_RUNNING&&
     sf_storage_sector_read(0,0,sector_probe)==SF_DRAINING){
   unsigned i=0;
   while(i<sizeof(sector_probe)&&sector_probe[i]==0xa7)i++;
   if(i==sizeof(sector_probe)){
    sf_log("PERSIST CANDIDATE DRIVER INFO QUARANTINED code=");sf_number((uint64_t)-result);
    sf_log(" parents-retired=1 candidate-caps=2 driver-alive=1 root-io-blocked=1\n");
   }
  }
 }
 sf_log("persist-candidate-driver-info: refused code=");
 sf_number(result<0?(uint64_t)-result:(uint64_t)result);sf_log("\n");
}
static void persist_reply_owner_test(int quarantine){
 uint64_t token=held_candidate_token,serial=0,nested=0xa5a5u;int r=SF_NOT_FOUND;
 if(!token)goto failed;
 SfPersistIdleStatus idle;SfPersistCapsStatus caps;SfStorageReplyOwner owner,after;
 SfPersistStopStatus stop,stop_after;SfPersistCaptureStatus capture,capture_after;
 SfRuntimeTrust trust=sf_trust;uint8_t digest[96],end[96],sector_probe[512];
 if(sf_persist_candidate_status(token,&idle)||idle.phase!=SF_PERSIST_IDLE_STAGED||
    sf_persist_candidate_caps_status(token,&caps)||caps.phase!=SF_PERSIST_CAPS_READY||
    sf_storage_reply_status(&owner)||owner.phase!=SF_STORAGE_REPLY_ROOT||owner.serial>=UINT64_MAX-1||
    sf_persist_fence_stop_status(token,&stop)||sf_persist_fence_capture_status(token,&capture)||
    transaction_fingerprint(digest)){r=SF_DRAINING;goto failed;}
 long root_caps=sf_task_cap_usage(1);
 if(root_caps<4){r=SF_BAD_FORMAT;goto failed;}
 r=sf_persist_candidate_reply_borrow(token,&serial);if(r)goto failed;
 if(!serial||sf_storage_reply_status(&owner)||owner.phase!=SF_STORAGE_REPLY_BORROWED||
    owner.serial!=serial||owner.seal.binding.token!=token||owner.seal.candidate_pid!=idle.pid||
    sf_persist_candidate_reply_borrow(token,&nested)!=SF_BUSY||nested!=0xa5a5u||
    sf_persist_candidate_reply_release(token,serial+1)!=SF_STALE_HANDLE||
    sf_persist_candidate_reply_release(token,0)!=SF_STALE_HANDLE||
    sf_persist_candidate_reply_quarantine(token,serial,0)!=SF_INVALID||
    sf_storage_reply_status(&after)||memcmp(&owner,&after,sizeof(owner))){r=SF_BAD_FORMAT;goto failed;}
 /* These refusal observations do not themselves attest that a guest driver
  * saw zero packets. E1 instruments the actual pre-send/pre-receive gate. */
 memset(sector_probe,0xa7,sizeof(sector_probe));
 if(sf_storage_sector_read(0,0,sector_probe)!=SF_DRAINING){r=SF_BAD_FORMAT;goto failed;}
 for(unsigned i=0;i<sizeof(sector_probe);i++)if(sector_probe[i]!=0xa7){r=SF_BAD_FORMAT;goto failed;}
 if(sf_task_cap_usage(1)!=root_caps||sf_task_cap_usage(idle.pid)!=4||
    sf_sys(SYS_TASK_STATUS,caps.binding.driver_pid,0,0)!=SF_TASK_RUNNING||
    sf_sys(SYS_TASK_STATUS,idle.pid,0,0)!=SF_TASK_RUNNING){r=SF_BAD_FORMAT;goto failed;}
 if(quarantine){
  /* Deliberately exercise the unknown-result policy. No candidate driver RPC
   * or actual lost packet is created by this diagnostic. */
  r=sf_persist_candidate_reply_quarantine(token,serial,SF_TIMEOUT);
  if(r!=SF_TIMEOUT||sf_storage_reply_status(&after)||after.phase!=SF_STORAGE_REPLY_TAINTED||
     after.error!=SF_TIMEOUT||after.serial!=serial||
     sf_persist_candidate_caps_status(token,&caps)||caps.phase!=SF_PERSIST_CAPS_FAILED||
     !caps.branches_retired||caps.parent[0]||caps.parent[1]||
     sf_task_cap_usage(1)!=root_caps-2||sf_task_cap_usage(idle.pid)!=2||
     sf_sys(SYS_TASK_STATUS,caps.binding.driver_pid,0,0)!=SF_TASK_RUNNING||
     sf_storage_sector_read(0,0,sector_probe)!=SF_DRAINING||
     sf_persist_candidate_reply_release(token,serial)!=SF_DRAINING||
     sf_persist_candidate_reply_quarantine(token,serial,SF_TIMEOUT)!=SF_DRAINING){r=SF_BAD_FORMAT;goto failed;}
 }else{
  r=sf_persist_candidate_reply_release(token,serial);if(r)goto failed;
  if(sf_storage_reply_status(&after)||after.phase!=SF_STORAGE_REPLY_ROOT||after.serial!=serial||
     sf_persist_candidate_reply_release(token,serial)!=SF_STALE_HANDLE||
     sf_task_cap_usage(1)!=root_caps||sf_task_cap_usage(idle.pid)!=4||
     transaction_fingerprint(end)||memcmp(digest,end,sizeof(digest))){r=SF_BAD_FORMAT;goto failed;}
 }
 if(sf_persist_fence_stop_status(token,&stop_after)||memcmp(&stop,&stop_after,sizeof(stop))||
    sf_persist_fence_capture_status(token,&capture_after)||memcmp(&capture,&capture_after,sizeof(capture))||
    memcmp(&trust,&sf_trust,sizeof(trust))||!sf_persist_fenced()){r=SF_BAD_FORMAT;goto failed;}
 sf_log(quarantine?"PERSIST REPLY OWNER EXPLICIT QUARANTINE PASSED serial=":"PERSIST REPLY OWNER KNOWN RELEASE PASSED serial=");
 sf_number(serial);sf_log(quarantine?" candidate-caps=2 driver-alive=1 io-blocked=1 preserved=1\n":" candidate-caps=4 preserved=1\n");return;
failed:
 if(serial){SfStorageReplyOwner current;if(!sf_storage_reply_status(&current)&&current.phase==SF_STORAGE_REPLY_BORROWED)
  sf_persist_candidate_reply_quarantine(token,serial,SF_BAD_FORMAT);}
 sf_log("persist-reply-owner-test: refused code=");sf_number(r<0?(uint64_t)-r:(uint64_t)r);sf_log("\n");
}
static void persist_candidate_discard_test(void){
 int r=SF_NOT_FOUND;uint64_t token=held_candidate_token;
 if(!token)goto done;
 SfPersistStopStatus stop_before,stop_after;SfPersistCaptureStatus capture_before,capture_after;
 SfPersistIdleStatus before,after;uint8_t disk_before[96],disk_after[96];
 if(sf_persist_fence_stop_status(token,&stop_before)||sf_persist_fence_capture_status(token,&capture_before)||
    sf_persist_candidate_status(token,&before)){r=SF_BAD_FORMAT;goto done;}
 if(before.phase!=SF_PERSIST_IDLE_PREPARED&&before.phase!=SF_PERSIST_IDLE_STAGED){r=sf_persist_candidate_discard(token);if(!r)r=SF_BAD_FORMAT;goto done;}
 int staged=before.phase==SF_PERSIST_IDLE_STAGED;SfPersistCapsStatus owned_caps;
 if(!before.verified||transaction_fingerprint(disk_before)){r=SF_BAD_FORMAT;goto done;}
 uint64_t observed_ticks=sf_ticks();
 int old_expired=observed_ticks<=UINT64_MAX/10000000ull&&observed_ticks*10000000ull>=before.deadline_ns;
 long caps=sf_task_cap_usage(1);r=sf_persist_candidate_discard(token);
 if(r){
  if(sf_persist_candidate_status(token,&after)||after.phase!=SF_PERSIST_IDLE_FAILED||!after.verified||
     after.pid!=before.pid||memcmp(&after.verified_snapshot,&before.verified_snapshot,sizeof(before.verified_snapshot))||
     after.discard_accepted||after.death_confirmed||after.retired||sf_task_cap_usage(1)!=caps-(staged?2:0)||
     (staged&&(sf_persist_candidate_caps_status(token,&owned_caps)||!owned_caps.branches_retired||
       owned_caps.phase!=SF_PERSIST_CAPS_FAILED||owned_caps.parent[0]||owned_caps.parent[1]))||
     sf_persist_fence_stop_status(token,&stop_after)||memcmp(&stop_before,&stop_after,sizeof(stop_before))||
     sf_persist_fence_capture_status(token,&capture_after)||memcmp(&capture_before,&capture_after,sizeof(capture_before))||
     transaction_fingerprint(disk_after)||memcmp(disk_before,disk_after,sizeof(disk_before))||!sf_persist_fenced())goto done;
  sf_log("PERSIST CANDIDATE HELD DISCARD FAILED CLOSED phase=");sf_number(after.phase);
  sf_log(" verified=");sf_number(after.verified);sf_log(" ack=");sf_number(after.discard_accepted);
  sf_log(" death=");sf_number(after.death_confirmed);sf_log(" retired=");sf_number(after.retired);
  sf_log(" old_expired=");sf_number((uint64_t)old_expired);sf_log("\n");goto done;
 }
 if(caps<(staged?4:2)||sf_task_cap_usage(1)!=caps-(staged?4:2)||sf_persist_candidate_status(token,&after)||
    (staged&&(sf_persist_candidate_caps_status(token,&owned_caps)||!owned_caps.branches_retired||
      owned_caps.phase!=SF_PERSIST_CAPS_RETIRED||owned_caps.parent[0]||owned_caps.parent[1]))||
    after.phase!=SF_PERSIST_IDLE_CLOSED||!after.verified||!after.discard_accepted||!after.death_confirmed||!after.retired||
    after.pid!=before.pid||memcmp(&after.verified_snapshot,&before.verified_snapshot,sizeof(before.verified_snapshot))||
    sf_persist_fence_stop_status(token,&stop_after)||memcmp(&stop_before,&stop_after,sizeof(stop_before))||
    sf_persist_fence_capture_status(token,&capture_after)||memcmp(&capture_before,&capture_after,sizeof(capture_before))||
    transaction_fingerprint(disk_after)||memcmp(disk_before,disk_after,sizeof(disk_before))||
    after.discard_id<=before.discard_id||!sf_persist_fenced()||sf_persist_candidate_discard(token)!=SF_DRAINING){r=SF_BAD_FORMAT;goto done;}
 held_candidate_token=0;
 sf_log("PERSIST CANDIDATE HELD DISCARD PASSED phase=");sf_number(after.phase);
 sf_log(" pid=");sf_number(after.pid);sf_log(" preserved=1 old_expired=");sf_number((uint64_t)old_expired);sf_log("\n");return;
done:
 sf_log("persist-candidate-discard: refused code=");sf_number(r<0?(uint64_t)-r:(uint64_t)r);sf_log("\n");
}
static void persist_terminal_test(const char*mode){
 int idle_bad=!strcmp(mode,"idle-badprobe"),idle_drop=!strcmp(mode,"idle-dropdiscard"),idle_delay=!strcmp(mode,"idle-delayed");
 int snapshot_bad=!strcmp(mode,"snapshot-badreply"),snapshot_drop=!strcmp(mode,"snapshot-dropped");
 int verify_read_error=!strcmp(mode,"verify-readerror"),verify_bad=!strcmp(mode,"verify-badreply"),verify_drop=!strcmp(mode,"verify-dropped");
 int hold=!strcmp(mode,"verify-hold");
 int verify=!strcmp(mode,"verify")||verify_read_error||verify_bad||verify_drop||hold;
 int healthy=!strcmp(mode,"healthy")||idle_bad||idle_drop||idle_delay||snapshot_bad||snapshot_drop||verify,unknown=!strcmp(mode,"unknown"),busy=!strcmp(mode,"busy"),delayed=!strcmp(mode,"delayed");
 int r=SF_INVALID,ram=0,parent=0,file=0;uint64_t token=0,probe=0;
 SfPersistStopStatus before,after,again;FenceView view,end_view;SfRuntimeTrust trust=sf_trust;
 uint8_t digest[96],end[96];char text[16];
 if(!healthy&&!unknown&&!busy&&!delayed)goto done;
 r=SF_BAD_FORMAT;
#define TERMINAL_CHECK(c) do{if(!(c)){sf_log("persist-terminal: failed line=");sf_number(__LINE__);sf_log("\n");goto done;}}while(0)
 TERMINAL_CHECK(!sf_persist_fenced()&&!sf_persist_security_error()&&!sf_storage_quiescent());
 TERMINAL_CHECK(!fence_view(&view)&&view.instance&&view.writable&&!transaction_fingerprint(digest));
 TERMINAL_CHECK(!sf_persist_fence_begin(&token)&&token&&!sf_persist_fence_stop_status(token,&before));
 TERMINAL_CHECK(before.phase==SF_PERSIST_TERMINAL_ACTIVE&&before.pid&&before.ep&&before.reply);
 TERMINAL_CHECK(sf_persist_fence_stop(0)==SF_STALE_HANDLE&&sf_persist_fence_stop(token==1?2:1)==SF_STALE_HANDLE);
 TERMINAL_CHECK(sf_persist_fence_begin(&probe)==SF_BUSY&&!probe);
 SfPersistCaptureStatus capture,capture_again;
 int capture_result=sf_persist_fence_capture(token);
 if(snapshot_bad||snapshot_drop){
  TERMINAL_CHECK(capture_result==(snapshot_bad?SF_BAD_FORMAT:SF_TIMEOUT)&&!sf_persist_fence_capture_status(token,&capture)&&
                 capture.phase==SF_PERSIST_CAPTURE_FAILED&&capture.error==capture_result&&!capture.snapshot.size);
  TERMINAL_CHECK(sf_persist_fence_capture(token)==SF_DRAINING&&sf_persist_fence_stop(token)==SF_DRAINING&&
                 sf_persist_fence_cancel(token)==SF_DRAINING&&sf_persist_quiescent()==SF_DRAINING);
  TERMINAL_CHECK(!sf_persist_fence_stop_status(token,&after)&&!memcmp(&before,&after,sizeof(before))&&
                 sf_sys(SYS_TASK_STATUS,after.pid,0,0)==SF_TASK_RUNNING&&sf_persist_fenced()&&
                 !sf_persist_uncertain()&&!sf_persist_security_error()&&!memcmp(&trust,&sf_trust,sizeof(trust)));
  TERMINAL_CHECK(!sf_persist_fence_capture_status(token,&capture_again)&&!memcmp(&capture,&capture_again,sizeof(capture))&&
                 !fence_view(&end_view)&&!memcmp(&view,&end_view,sizeof(view))&&
                 !transaction_fingerprint(end)&&!memcmp(digest,end,sizeof(digest)));
  sf_log("PERSIST SNAPSHOT FAILED CLOSED\n");goto terminal_ram_checks;
 }
 TERMINAL_CHECK(!capture_result&&!sf_persist_fence_capture_status(token,&capture)&&
                capture.phase==SF_PERSIST_CAPTURE_CAPTURED&&capture.authenticated&&capture.snapshot.generation);
 TERMINAL_CHECK(sf_persist_fence_capture(token)==SF_DRAINING&&!sf_persist_fence_capture_status(token,&capture_again)&&
                !memcmp(&capture,&capture_again,sizeof(capture)));
 sf_log("PERSIST SNAPSHOT CAPTURE PASSED\n");
 int result=sf_persist_fence_stop(token);
 TERMINAL_CHECK(!sf_persist_fence_stop_status(token,&after));
 TERMINAL_CHECK(after.token==token&&after.pid==before.pid&&after.ep==before.ep&&after.reply==before.reply&&after.request_id&&after.deadline_ns);
 TERMINAL_CHECK(!memcmp(&trust,&sf_trust,sizeof(trust))&&!sf_persist_uncertain()&&!sf_persist_security_error());
 TERMINAL_CHECK(!sf_persist_fence_capture_status(token,&capture_again)&&!memcmp(&capture,&capture_again,sizeof(capture)));
 TERMINAL_CHECK(!fence_view(&end_view)&&!memcmp(&view,&end_view,sizeof(view))&&!sf_storage_quiescent());
 if(healthy||delayed){
  TERMINAL_CHECK(!result&&after.phase==SF_PERSIST_TERMINAL_STOPPED_CLOSED&&after.ack_authenticated&&after.ack_mode==1&&!after.ack_status&&after.death_confirmed&&after.retired&&!after.task_status);
  if(delayed)TERMINAL_CHECK(after.observations>1);
  SfMessage stale;sf_message(&stale,OP_PERSIST_QUIESCENT,1);
  TERMINAL_CHECK(sf_send(after.ep,&stale)<0&&sf_recv(after.reply,&stale,sf_deadline(1))<0);
  SfPersistCandidateImage candidate,repeated;long caps=sf_task_cap_usage(1);
  TERMINAL_CHECK(caps>=0&&sf_persist_fence_inspect(0,persist_candidate_probe,0,&candidate)==SF_STALE_HANDLE);
  TERMINAL_CHECK(!sf_persist_fence_inspect(token,persist_candidate_probe,0,&candidate));
  TERMINAL_CHECK(!sf_persist_fence_inspect(token,persist_candidate_probe,0,&repeated)&&
                 !memcmp(&candidate,&repeated,sizeof(candidate))&&sf_task_cap_usage(1)==caps);
  TERMINAL_CHECK(!sf_persist_fence_stop_status(token,&again)&&!memcmp(&after,&again,sizeof(after))&&sf_persist_fenced());
  sf_log("PERSIST CANDIDATE INSPECT PASSED\n");
  CandidateMedia media={.fail_read=verify_read_error};
  int idle_result=hold?sf_persist_candidate_hold(token,persist_candidate_spawn_idle,0,persist_candidate_sector,&media):
                  verify?sf_persist_candidate_verify_cycle(token,persist_candidate_spawn_idle,0,persist_candidate_sector,&media):
                         sf_persist_candidate_cycle(token,persist_candidate_spawn_idle,0);
  SfPersistIdleStatus idle;
  TERMINAL_CHECK(!sf_persist_candidate_status(token,&idle)&&idle.pid>1&&idle.pid!=after.pid);
  sf_log("PERSIST IDLE TRACE error=");sf_number(idle_result<0?(uint64_t)-idle_result:(uint64_t)idle_result);
  sf_log(" phase=");sf_number(idle.phase);sf_log(" probe=");sf_number(idle.probe_accepted);
  sf_log(" guard=");sf_number(idle.guard_denied);sf_log(" discard=");sf_number(idle.discard_accepted);
  sf_log(" death=");sf_number(idle.death_confirmed);sf_log(" retired=");sf_number(idle.retired);
  sf_log(" caps-before=");sf_number(caps);sf_log(" caps-after=");sf_number(sf_task_cap_usage(1));sf_log("\n");
  if(hold){
   TERMINAL_CHECK(!idle_result&&!held_candidate_token&&idle.phase==SF_PERSIST_IDLE_PREPARED&&idle.verified&&
                  idle.probe_accepted&&idle.guard_denied&&!idle.discard_accepted&&!idle.death_confirmed&&!idle.retired&&
                  idle.read_frames>=4&&idle.read_frames<=SF_PERSIST_VERIFY_READS&&
                  !memcmp(&idle.verified_snapshot,&capture.snapshot,sizeof(capture.snapshot))&&
                  sf_sys(SYS_TASK_STATUS,idle.pid,0,0)==SF_TASK_RUNNING&&sf_task_cap_usage(1)==caps+2);
   held_candidate_token=token;sf_log("PERSIST CANDIDATE HELD\n");
  }else if(verify&&(verify_read_error||verify_bad||verify_drop)){
   int expected_error=verify_read_error?SF_DEVICE_GONE:verify_bad?SF_BAD_FORMAT:SF_TIMEOUT;
   TERMINAL_CHECK(idle_result==expected_error&&idle.error==expected_error&&idle.phase==SF_PERSIST_IDLE_FAILED&&
                  idle.probe_accepted&&!idle.verified&&!idle.guard_denied&&!idle.discard_accepted&&
                  !idle.death_confirmed&&!idle.retired&&sf_task_cap_usage(1)==caps+2&&
                  sf_sys(SYS_TASK_STATUS,idle.pid,0,0)==SF_TASK_RUNNING);
   TERMINAL_CHECK(idle.read_frames>0&&idle.read_frames<=SF_PERSIST_VERIFY_READS);
   sf_log("PERSIST CANDIDATE VERIFY FAILED CLOSED\n");
  }else if(idle_bad||idle_drop){
   TERMINAL_CHECK(idle_result==(idle_bad?SF_BAD_FORMAT:SF_TIMEOUT)&&idle.error==idle_result&&idle.phase==SF_PERSIST_IDLE_FAILED&&
                  !idle.discard_accepted&&!idle.death_confirmed&&!idle.retired&&sf_task_cap_usage(1)==caps+2);
   TERMINAL_CHECK(idle.probe_accepted==idle_drop&&idle.guard_denied==idle_drop);
   if(idle_drop)TERMINAL_CHECK(sf_sys(SYS_TASK_STATUS,idle.pid,0,0)==0);
   sf_log("PERSIST CANDIDATE IDLE FAILED CLOSED\n");
  }else{
   TERMINAL_CHECK(!idle_result&&idle.phase==SF_PERSIST_IDLE_CLOSED&&idle.probe_accepted&&idle.guard_denied&&idle.discard_accepted&&
                  idle.death_confirmed&&idle.retired&&!idle.task_status&&!idle.revoke_ep_result&&!idle.revoke_reply_result&&sf_task_cap_usage(1)==caps);
   if(idle_delay)TERMINAL_CHECK(idle.observations>1);
   if(verify)TERMINAL_CHECK(idle.verified&&idle.read_frames>=4&&
                           idle.read_frames<=SF_PERSIST_VERIFY_READS&&!memcmp(&idle.verified_snapshot,&capture.snapshot,sizeof(capture.snapshot)));
   sf_log("PERSIST CANDIDATE IDLE PASSED\n");
   if(verify)sf_log("PERSIST CANDIDATE VERIFY PASSED\n");
  }
  TERMINAL_CHECK(sf_persist_candidate_cycle(token,persist_candidate_spawn_idle,0)<0);
  if(verify)TERMINAL_CHECK(sf_persist_candidate_verify_cycle(token,persist_candidate_spawn_idle,0,persist_candidate_sector,&media)<0);
  if(hold)TERMINAL_CHECK(sf_persist_candidate_hold(token,persist_candidate_spawn_idle,0,persist_candidate_sector,&media)<0);
  TERMINAL_CHECK(!sf_persist_fence_capture_status(token,&capture_again)&&!memcmp(&capture,&capture_again,sizeof(capture)));
  TERMINAL_CHECK(!sf_persist_fence_stop_status(token,&again)&&!memcmp(&after,&again,sizeof(after))&&sf_persist_fenced());
  sf_log("PERSIST CANDIDATE IDLE RESULT phase=");sf_number(idle.phase);sf_log(" pid=");sf_number(idle.pid);
  sf_log(" probe=");sf_number(idle.probe_accepted);sf_log(" guard=");sf_number(idle.guard_denied);
  sf_log(" discard=");sf_number(idle.discard_accepted);sf_log(" death=");sf_number(idle.death_confirmed);
  sf_log(" retired=");sf_number(idle.retired);sf_log(" observations=");sf_number(idle.observations);sf_log("\n");
  if(verify){
   sf_log("PERSIST CANDIDATE VERIFY RESULT verified=");sf_number(idle.verified);
   sf_log(" reads=");sf_number(idle.read_frames);sf_log(" phase=");sf_number(idle.phase);sf_log("\n");
  }
 }else if(busy){
  TERMINAL_CHECK(result==SF_BUSY&&after.phase==SF_PERSIST_TERMINAL_REJECTED&&after.ack_authenticated&&after.ack_status==SF_BUSY&&!after.ack_mode&&!after.retired&&!after.death_confirmed);
  TERMINAL_CHECK(!sf_persist_fence_cancel(token));token=0;
 }else{
  TERMINAL_CHECK(result<0&&!after.retired&&
   (after.phase==SF_PERSIST_TERMINAL_REQUEST_UNKNOWN||after.phase==SF_PERSIST_TERMINAL_ACCEPTED_WAIT||after.phase==SF_PERSIST_TERMINAL_FAILED));
 }
 if(!busy){
  TERMINAL_CHECK(sf_persist_fenced()&&sf_persist_fence_cancel(token)<0&&sf_persist_fence_stop(token)==SF_DRAINING);
  TERMINAL_CHECK(!sf_persist_fence_stop_status(token,&again)&&!memcmp(&after,&again,sizeof(after)));
  TERMINAL_CHECK(launch_app("hello.sfk")==SF_DRAINING&&sf_storage_transaction(1)==SF_DRAINING);
  TERMINAL_CHECK(sf_ns_open(ns,1,"/","/disk/etc/readme.txt",OPEN_READ)==SF_DRAINING);
  TERMINAL_CHECK(!transaction_fingerprint(end)&&!memcmp(digest,end,sizeof(digest)));
 }
 /* Only RAM operations follow terminal acceptance; no missing recovery path is
  * hidden by reopening a mount or clearing the global fence/trust context. */
terminal_ram_checks:
 parent=sf_ns_open(ns,1,"/","/tmp",OPEN_READ|OPEN_WRITE|OPEN_DIRECTORY);TERMINAL_CHECK(parent>0);
 TERMINAL_CHECK(!sf_ns_create(ns,"/tmp/persist-terminal-ram",NODE_FILE,0));ram=1;
 file=sf_ns_openat(ns,1,(uint32_t)parent,"persist-terminal-ram",OPEN_READ|OPEN_WRITE);TERMINAL_CHECK(file>0);
 TERMINAL_CHECK(sf_ns_write(ns,1,(uint32_t)file,"terminal-ram",12)==12&&!sf_ns_seek(ns,1,(uint32_t)file,0)&&sf_ns_read(ns,1,(uint32_t)file,text,12)==12&&!memcmp(text,"terminal-ram",12));
 TERMINAL_CHECK(!sf_ns_close(ns,1,(uint32_t)file));file=0;
 TERMINAL_CHECK(!sf_ns_unlink(ns,1,(uint32_t)parent,"persist-terminal-ram"));ram=0;
 TERMINAL_CHECK(!sf_ns_close(ns,1,(uint32_t)parent));parent=0;
 TERMINAL_CHECK(!echo_call(echo_ep,echo_pid));
 sf_log("PERSIST TERMINAL TEST PASSED mode=");sf_log(mode);sf_log(" phase=");sf_number(after.phase);
 sf_log(" pid=");sf_number(after.pid);sf_log(" ack=");sf_number(after.ack_authenticated);sf_log(" death=");sf_number(after.death_confirmed);
 sf_log(" retired=");sf_number(after.retired);sf_log(" observations=");sf_number(after.observations);sf_log("\n");r=0;
done:
 if(file>0&&sf_ns_close(ns,1,(uint32_t)file))r=SF_BAD_FORMAT;
 if(parent>0){if(ram&&sf_ns_unlink(ns,1,(uint32_t)parent,"persist-terminal-ram"))r=SF_BAD_FORMAT;if(sf_ns_close(ns,1,(uint32_t)parent))r=SF_BAD_FORMAT;}
 if(r){
  /* An untouched lexical owner may be released. Accepted or unknown terminal
   * state has no such escape and is retained for the diagnostic report. */
  if(token&&!sf_persist_fence_stop_status(token,&after)&&
     (after.phase==SF_PERSIST_TERMINAL_ACTIVE||after.phase==SF_PERSIST_TERMINAL_REJECTED))sf_persist_fence_cancel(token);
  sf_log("persist-terminal: refused code=");sf_number(r<0?-(int64_t)r:r);sf_log("\n");
 }
#undef TERMINAL_CHECK
}
static void persist_quiescence_test(void){
 if(sf_persist_fenced()){sf_log("persist: diagnostic refused while fenced\n");return;}
 sf_assert(!sf_persist_quiescent(),"quiescence diagnostic starts with drained PENDING volume");
 uint8_t before[96],after[96];SfRuntimeTrust trust=sf_trust;
 sf_assert(!transaction_fingerprint(before),"quiescence fingerprints PENDING bytes");
 int notes=sf_ns_open(ns,1,"/","/persist/notes",1);
 sf_assert(notes>0&&sf_persist_quiescent()==SF_BUSY,"open mounted description refuses preflight");
 sf_assert(!sf_ns_close(ns,1,(uint32_t)notes)&&!sf_persist_quiescent(),"last close restores preflight");
 sf_assert(!sf_storage_transaction(1)&&sf_persist_quiescent()==SF_BUSY,"dirty ledger refuses preflight");
 sf_assert(!sf_storage_transaction(0)&&!sf_persist_quiescent(),"known completed lease drains explicitly");
 sf_assert(!transaction_fingerprint(after)&&!memcmp(before,after,sizeof(before)),"idle and busy observations preserve PENDING sectors");
 sf_assert(sf_persist_begin()==1,"quiescence enters actual signed TRYING");
 sf_assert(!transaction_fingerprint(before),"quiescence fingerprints live trial");
 for(unsigned i=0;i<4;i++)sf_assert(sf_persist_quiescent()==SF_BUSY,"live trial refuses preflight without recovery");
 sf_assert(!transaction_fingerprint(after)&&!memcmp(before,after,sizeof(before))&&!memcmp(&trust,&sf_trust,sizeof(trust)),"trial observations preserve all sectors and Root trust");
 sf_assert(!sf_persist_finish(0)&&!sf_persist_quiescent(),"only explicit trial rollback restores idle observation");
 sf_log("PERSIST QUIESCENCE TEST PASSED\n");
}
static void namespace_recovery_test(void){
 if(sf_persist_fenced()){sf_log("namespace: diagnostic refused while fenced\n");return;}
 sf_assert(sf_storage_writable()&&sf_ns_client_healthy(),"namespace recovery test requires mounted writable volume");
 uint32_t original=sf_storage_namespace_pid();
 sf_assert(!sf_ns_create(ns,"/tmp/ns-held",NODE_FILE,0),"recovery test creates volatile RAM file");
 int ram=sf_ns_open(ns,1,"/","/tmp/ns-held",3),writer=sf_ns_open(ns,1,"/","/run/pipe",2),reader=sf_ns_open(ns,1,"/","/run/pipe",1);
 sf_assert(ram>0&&writer>0&&reader>0&&sf_ns_write(ns,1,ram,"kept",4)==4&&sf_ns_write(ns,1,writer,"pipe",4)==4,"recovery test holds RAM and pipe descriptions");
 sf_assert(!sf_storage_unmount()&&!sf_storage_stop(),"disk unmount and driver stop leave namespace process alive");
 char text[4];sf_assert(sf_storage_namespace_pid()==original&&!sf_ns_seek(ns,1,ram,0)&&sf_ns_read(ns,1,ram,text,4)==4&&!memcmp(text,"kept",4)&&sf_ns_read(ns,1,reader,text,4)==4&&!memcmp(text,"pipe",4),"RAM and pipe handles survive independent disk teardown");
 sf_assert(!sf_storage_start()&&!sf_storage_mount(),"disk driver and parser reattach without replacing namespace");
 sf_persist_attach();sf_assert(!sf_persist_mount(ns),"pending persistence reattaches before trial begins");
 int disk=sf_ns_open(ns,1,"/","/disk/etc/readme.txt",1),notes=sf_ns_open(ns,1,"/","/persist/notes",1);int duplicate=disk>0?sf_ns_dup(ns,1,(uint32_t)disk):disk;
 sf_assert(disk>0&&notes>0&&duplicate>0,"recovery test pins two mounted descriptions including one duplicate");
 SfArguments arguments;const char*argv[]={"fileclient.sfk","--namespace-recovery"};sf_assert(!sf_arguments_pack(&arguments,argv,2),"namespace probe arguments pack");
 int pid=launch_app_root_args("fileclient.sfk","/tmp",&arguments);sf_assert(pid>0&&!namespace_probe_wait((uint32_t)pid),"actual file SDK child holds pre-crash references");
 sf_assert(sf_persist_begin()==1,"recovery test enters real signed TRYING state");
 uint8_t before[96],after[96],package_before[32],package_after[32];sf_assert(!transaction_fingerprint(before),"trial transaction bytes fingerprinted before namespace loss");
 uint8_t*buffer=sf_storage_scratch();long count=sf_persist_package(buffer,SF_STORAGE_SNAPSHOT_BYTES);sf_assert(count>0,"trial candidate exported before namespace loss");sf_sha256(package_before,buffer,(size_t)count);
 SfAccountStore saved_accounts=*accounts;SfSessionTable saved_sessions=*sessions;SfRuntimeTrust saved_trust=sf_trust;
 sf_assert(!sf_storage_transaction(1)&&!sf_storage_namespace_crash(),"actual Fs process is killed with a dirty ledger held");
 sf_assert(namespace_recover()==SF_BUSY,"recovery refuses undrained dirty lease");sf_assert(!sf_storage_transaction(0),"dirty lease releases after provider death");
 sf_assert(!namespace_recover()&&sf_storage_namespace_pid()!=original,"confirmed-dead Fs incarnation is replaced");
 sf_assert(sf_ns_read(ns,1,(uint32_t)ram,text,1)==SF_STALE_HANDLE&&sf_ns_close(ns,1,(uint32_t)reader)==SF_STALE_HANDLE&&sf_ns_close(ns,1,(uint32_t)duplicate)==SF_STALE_HANDLE,"old Root references cannot alias new service integers");
 sf_assert(!memcmp(accounts,&saved_accounts,sizeof(*accounts))&&!memcmp(sessions,&saved_sessions,sizeof(*sessions))&&!memcmp(&sf_trust,&saved_trust,sizeof(sf_trust)),"accounts sessions and revocations survive namespace-only recovery");
 sf_assert(!transaction_fingerprint(after)&&!memcmp(before,after,sizeof(before)),"namespace recovery preserves every transaction sector digest in TRYING");
 buffer=sf_storage_scratch();count=sf_persist_package(buffer,SF_STORAGE_SNAPSHOT_BYTES);sf_assert(count>0,"trial candidate still exportable after namespace replacement");sf_sha256(package_after,buffer,(size_t)count);sf_assert(!memcmp(package_before,package_after,32),"selected signed trial package remains identical");
 child_test_signal((uint32_t)pid,2);sf_assert(!wait_app((uint32_t)pid),"actual child rejects old references and has no replacement ambient root");
 sf_assert(!sf_persist_finish(0),"diagnostic explicitly ends its trial after preservation checks");
 sf_log("NAMESPACE RECOVERY TEST PASSED\n");
}
static void cap_limit_test(void){
 int pid=launch_app_root("caplimit.sfk","/tmp");sf_assert(pid>0,"cap limit test owns waiting application");
 sf_assert(sf_task_cap_usage(pid)==2&&sf_sys(SYS_TASK_CAP_LIMIT,pid,0,SF_LIMIT_QUERY)==32&&sf_sys(SYS_TASK_CAP_LIMIT,pid,3,SF_LIMIT_SET)==3,"root observes inherited handles and configures budget before release");
 child_test_signal(pid,1);cap_limit_wait(pid,1);
 sf_assert(sf_task_cap_usage(pid)==3&&sf_sys(SYS_TASK_CAP_LIMIT,pid,2,SF_LIMIT_SET)==SF_BUSY&&sf_sys(SYS_TASK_CAP_LIMIT,pid,0,SF_LIMIT_QUERY)==3,"root observes full usage and busy lowering preserves budget");
 int ep=sf_sys(SYS_EP_CREATE,0,0,0);sf_assert(ep>0&&!sf_sys(SYS_CAP_CLOSE,ep,0,0),"refused child allocations leave endpoint pool available");
 child_test_signal(pid,2);cap_limit_wait(pid,2);
 sf_assert(sf_task_cap_usage(pid)==2&&sf_sys(SYS_TASK_CAP_LIMIT,pid,2,SF_LIMIT_SET)==2,"root observes released reference before lowering budget");
 child_test_signal(pid,3);sf_assert(!wait_app(pid),"inherited two-cap file transport stays usable at budget");
 sf_assert(sf_task_cap_usage(pid)==SF_NOT_FOUND&&sf_sys(SYS_TASK_CAP_LIMIT,pid,0,SF_LIMIT_QUERY)==SF_NOT_FOUND,"retired child usage/limit is not configurable");
 sf_log("CAP LIMIT TEST PASSED\n");
}
static void ipc_branch_test(void){
 long before=sf_task_cap_usage(1);sf_assert(before>=0,"branch revoke records root handle usage");
 int pid=launch_app("branchprobe.sfk");sf_assert(pid>0,"branch revoke owns gated probe application");
 Child*c=child((uint32_t)pid);long shared=sf_ep_create();
 long branch=sf_cap_derive((uint32_t)shared,7),sibling=sf_cap_derive((uint32_t)shared,7);
 sf_assert(c&&shared>0&&branch>0&&sibling>0,"branch revoke owns only disposable private capabilities");
 SfMessage m;sf_message(&m,OP_ECHO,0xb001);
 sf_assert(!sf_send_cap(c->reply,&m,(uint32_t)branch),"branch revoke transfers a private derived branch");
 cap_limit_wait((uint32_t)pid,0xb002);
 sf_assert(sf_sys(SYS_CAP_REVOKE_BRANCH,(uint32_t)branch,1,0)==SF_INVALID&&
           sf_sys(SYS_CAP_REVOKE_BRANCH,(uint32_t)branch,0,1)==SF_INVALID,"branch revoke refuses reserved parameters");
 sf_assert(!sf_cap_revoke_branch((uint32_t)branch),"owner explicitly revokes only its chosen branch");
 sf_message(&m,OP_ECHO,0xb003);
 sf_assert(sf_send((uint32_t)branch,&m)==SF_STALE_HANDLE&&!sf_send_cap(c->reply,&m,(uint32_t)sibling),"branch is stale while sibling remains delegable");
 sf_assert(!wait_app((uint32_t)pid),"branch probe confirms installed and queued descendants revoked");
 sf_message(&m,OP_ECHO,0xb600);
 sf_assert(!sf_send((uint32_t)shared,&m)&&sf_recv((uint32_t)shared,&m,sf_deadline(500))==1,"owner parent remains usable");
 sf_message(&m,OP_ECHO,0xb601);
 sf_assert(!sf_send((uint32_t)sibling,&m)&&sf_recv((uint32_t)shared,&m,sf_deadline(500))==1,"owner sibling remains usable");
 sf_assert(!sf_cap_revoke((uint32_t)shared),"legacy owner revoke still invalidates the entire endpoint");
 sf_assert(sf_cap_close((uint32_t)sibling)==SF_STALE_HANDLE&&sf_task_cap_usage(1)==before,"legacy revoke releases private diagnostic handles");
 sf_assert(!echo_call(echo_ep,echo_pid),"branch revoke leaves ordinary service usable");
 sf_log("IPC BRANCH TEST PASSED\n");
}
static void ipc_revocation_test(void){
 long before=sf_task_cap_usage(1);sf_assert(before>=0,"revocation records root handle usage");
 int pid=launch_app("revokeprobe.sfk");sf_assert(pid>0,"revocation owns gated probe application");
 Child*c=child((uint32_t)pid);long shared=sf_ep_create();sf_assert(c&&shared>0,"revocation owns private shared endpoint");
 SfMessage m;sf_message(&m,OP_ECHO,0x7265766full);
 sf_assert(!sf_send_cap(c->reply,&m,(uint32_t)shared),"revocation grants only disposable private endpoint");
 sf_assert(!wait_app((uint32_t)pid),"revocation probe exits normally");
 sf_message(&m,OP_ECHO,0x72657670ull);
 sf_assert(!sf_send((uint32_t)shared,&m)&&sf_recv((uint32_t)shared,&m,sf_deadline(500))==1&&
           m.h.request_id==0x72657670ull,"child subtree revocation preserves owner's private endpoint");
 sf_assert(!sf_cap_close((uint32_t)shared)&&sf_task_cap_usage(1)==before,"revocation releases only diagnostic handles");
 sf_assert(!echo_call(echo_ep,echo_pid),"revocation leaves ordinary service usable");
 sf_log("IPC REVOCATION TEST PASSED\n");
}
static void ipc_cancel_test(void){
 int pid=launch_app("cancelprobe.sfk");sf_assert(pid>0,"send withdrawal test owns gated application");
 SfMessage keep;sf_message(&keep,OP_HELLO,0x100000007ull);keep.status=0xca11;
 sf_assert(!sf_send(fs_ep,&keep),"file service queues same ID under the manager's own identity");child_test_signal(pid,0xcace);
 uint64_t end=sf_ticks()+500;long status;
 /* Do not dequeue manager requests: the application tests a still-queued send. */
 while((status=sf_sys(SYS_TASK_STATUS,pid,0,0))==SF_TASK_RUNNING&&sf_ticks()<end)sf_yield();
 if(status==SF_TASK_RUNNING){sf_sys(SYS_KILL,pid,SF_TIMEOUT,0);app_reap(pid);sf_assert(0,"send withdrawal probe timed out");return;}
 sf_assert(!status,"send withdrawal application completes");app_reap(pid);
 SfMessage m;long from=sf_recv(fs_ep,&m,sf_deadline(1000));
 sf_assert(from==1&&m.h.flags==1&&m.h.request_id==keep.h.request_id&&m.status==keep.status,"withdrawal preserves another sender's same-ID request");
 sf_assert(sf_recv(fs_ep,&m,sf_deadline(20))==SF_TIMEOUT,"withdrawn application request is absent");
 sf_log("IPC CANCEL TEST PASSED\n");
}
static void lifecycle_rpc_test(void){
 SfMessage m;sf_message(&m,OP_MODULE_STATUS,++requests);m.mode=echo_slot;sf_assert(!sf_send(manager_ep,&m),"lifecycle rpc queues root request");manager_serve();
 long from=sf_recv(manager_reply,&m,sf_deadline(100));sf_assert(from==1&&m.h.request_id==requests&&!m.status&&m.mode==MOD_ACTIVE&&m.length&&!strcmp((char*)m.data,"org.spiritfox.echo"),"lifecycle status rpc reports active echo");
 sf_message(&m,OP_MODULE_LIST,++requests);m.length=16;sf_assert(!sf_send(manager_ep,&m),"lifecycle list request accepted");manager_serve();
 from=sf_recv(manager_reply,&m,sf_deadline(100));sf_assert(from==1&&!m.status&&m.length==16&&m.data[echo_slot]==MOD_ACTIVE,"lifecycle list rpc reports slot states");
 sf_message(&m,OP_MODULE_START,++requests);m.mode=echo_slot;sf_assert(!sf_send(manager_ep,&m),"lifecycle start request accepted");manager_serve();
 from=sf_recv(manager_reply,&m,sf_deadline(100));sf_assert(from==1&&m.status==SF_INVALID,"lifecycle start rpc rejects active module without mutating state");
 sf_message(&m,OP_MODULE_STATUS,++requests);m.mode=99;sf_assert(!sf_send(manager_ep,&m),"lifecycle out-of-range request accepted");manager_serve();
 from=sf_recv(manager_reply,&m,sf_deadline(100));sf_assert(from==1&&m.status==SF_NOT_FOUND,"lifecycle rpc rejects out-of-range slot");
 sf_log("LIFECYCLE RPC TEST PASSED\n");
}
static void threads_test(void){
 int pid=launch_app("threadprobe.sfk");sf_assert(pid>0,"thread probe application launched");
 sf_assert(sf_thread_limit(pid,0,SF_LIMIT_USED)>=1,"root observes live thread usage");
 /* 31 个线程与主线程同优先级轮转，回收全部槽位需要多于通用应用等待窗口。 */
 sf_assert(!wait_app_for(pid,900),"thread probe creates, limits and reuses thread slots");
 sf_assert(sf_thread_limit(pid,0,SF_LIMIT_USED)==SF_NOT_FOUND,"retired thread budget is not configurable");
 sf_log("THREAD TEST PASSED\n");
}
#if SF_BOOT_SELFTEST
/* K1.8 惰性 FPU 切换：切换只置 CR0.TS，线程第一次碰 x87/SSE 才按需装入状态。
 * 这个用例让每个线程在 x87 寄存器里维护一个"自我取反"（acc = C - acc）的精确
 * 累加器，并持续若干个滴答不离开 FP 代码——定时器抢占因此几乎必然落在寄存器
 * 值还活着的时候。每个线程用自己的常数与种子（1/0.25、10/3、100/17）：只有
 * "自己的状态被完整保存并装回"时 acc 才始终落在 {seed, C-seed} 里，谁的状态
 * 被别的线程覆盖（漏存/漏装/迁移丢状态），值立刻跳出这个集合。 */
static volatile uint64_t fpu_bad,fpu_done,fpu_rounds[3];
/* 在 budget 个滴答内反复做精确的自我取反；返回 0 表示中途取到了不属于本线程
 * 的值（已经被别的线程覆盖）。每 4 轮让出一次 CPU，让换入换出真的发生。 */
static int fpu_fold(double c,double seed,uint64_t budget,uint64_t*rounds_out){
 double acc=seed;uint64_t end=sf_ticks()+budget,rounds=0;
 while(sf_ticks()<end){
  for(unsigned k=0;k<4096;k++)acc=c-acc;
  rounds++;
  if(acc!=seed&&acc!=c-seed)break;
  if(!(rounds&3))sf_yield();
 }
 *rounds_out=rounds;
 return acc==seed||acc==c-seed;
}
static int fpu_thread(uint64_t argument){
 unsigned slot=(unsigned)argument;
 double c=slot==1?10.0:slot==2?100.0:1.0,seed=slot==1?3.0:slot==2?17.0:0.25;
 uint64_t rounds=0;
 if(!fpu_fold(c,seed,10,&rounds))__atomic_store_n(&fpu_bad,1,__ATOMIC_RELEASE);
 fpu_rounds[slot]=rounds;
 __atomic_fetch_add(&fpu_done,1,__ATOMIC_RELEASE);
 sf_sys(SYS_EXIT,0,0,0);
 for(;;)__asm__ volatile("pause");
 return 0;
}
static void fpu_switch_test(void){
 uint64_t rounds=0;
 __atomic_store_n(&fpu_bad,0,__ATOMIC_RELEASE);__atomic_store_n(&fpu_done,0,__ATOMIC_RELEASE);
 for(unsigned i=0;i<3;i++)fpu_rounds[i]=0;
 for(unsigned slot=0;slot<3;slot++)sf_assert(sf_thread_create((void*)fpu_thread,slot)>0,"FPU switch test starts an x87 worker thread");
 /* 调用线程自己也跑一段：它的状态同样被换出、再装回。 */
 sf_assert(fpu_fold(100.0,17.0,10,&rounds)&&rounds>0,"x87 accumulator survives context switches on the caller thread");
 uint64_t deadline=sf_ticks()+500;
 while(__atomic_load_n(&fpu_done,__ATOMIC_ACQUIRE)<3&&sf_ticks()<deadline)sf_yield();
 sf_assert(__atomic_load_n(&fpu_done,__ATOMIC_ACQUIRE)==3,"FPU switch test threads finish");
 sf_assert(!__atomic_load_n(&fpu_bad,__ATOMIC_ACQUIRE)&&fpu_rounds[0]&&fpu_rounds[1]&&fpu_rounds[2],"x87 accumulators stay private across context switches");
 sf_log("FPU SWITCH TEST PASSED\n");
}
void sf_selftest_fpu(void){fpu_switch_test();}
#endif
#if SF_BOOT_SELFTEST
static long spawn_grant_selftest(void){
 const char*const relay_args[]={"spawn-grant-probe"};
 const char*const child_args[]={"spawn-grant-child"};
 SfArguments args;
 long status=sf_arguments_pack(&args,relay_args,1);
 long caps=sf_task_cap_usage(1),inbox=0,reply=0,relay=0,ticket=0,child_pid=0;
 if(status)return status;
 if(caps<0)return caps;
 inbox=sf_ep_create();
 if(inbox<0){status=inbox;goto done;}
 reply=sf_ep_create();
 if(reply<0){status=reply;goto done;}
 relay=spawn_package_policy("threadprobe.sfk",(uint32_t)inbox,RIGHT_RECV,0,0,0,&args,(uint32_t)reply,2);
 if(relay<0){status=relay;goto done;}

 SfPackage package;
 status=package_get("threadprobe.sfk",&package,&pkg_stage,&pkg_stage_bytes);
 if(status)goto done;
 status=sf_arguments_pack(&args,child_args,1);
 if(status)goto done;
 status=sf_launch_admit(&package,2,0,&args);
 if(status)goto done;
 SfLoadPlan plan={0};plan.size=sizeof(plan);plan.entry=package.entry;plan.arguments=args;
 void*image=stage_grow(&img_stage,&img_stage_bytes,image_capacity(&package,0));
 if(!image){status=SF_NO_SPACE;goto done;}
 status=sf_native_image(&package,SF_BASE,image,img_stage_bytes,&plan);
 if(status)goto done;
 ticket=sf_spawn_grant((uint64_t)relay,&plan,64);
 if(ticket<=0){status=ticket?ticket:SF_BAD_FORMAT;goto done;}

 SfMessage request;uint64_t id=++requests;
 sf_message(&request,OP_HELLO,id);request.handle=(uint64_t)ticket;
 status=sf_send((uint32_t)inbox,&request);
 if(status)goto done;
 long sender=sf_recv((uint32_t)reply,&request,sf_deadline(5000));
 if(sender>=0&&request.h.cap_count==1)sf_cap_close(request.handle);
 if(sender!=relay||request.h.opcode!=OP_HELLO||request.h.request_id!=id||request.h.cap_count||
    request.length||request.status<=1||request.status>INT32_MAX||
    (int64_t)request.offset!=SF_DENIED){status=sender<0?sender:SF_BAD_FORMAT;goto done;}
 child_pid=(long)request.status;
 status=wait_app_for((uint32_t)child_pid,300);
 if(!status)status=wait_app_for((uint32_t)relay,300);

done:
 if(ticket>0&&sf_spawn_grant(0,0,0))status=SF_BAD_FORMAT;
 if(relay>0&&sf_sys(SYS_TASK_STATUS,(uint32_t)relay,0,0)==SF_TASK_RUNNING)sf_sys(SYS_KILL,(uint32_t)relay,SF_TIMEOUT,0);
 if(child_pid>0&&sf_sys(SYS_TASK_STATUS,(uint32_t)child_pid,0,0)==SF_TASK_RUNNING)sf_sys(SYS_KILL,(uint32_t)child_pid,SF_TIMEOUT,0);
 if(inbox>0&&sf_cap_revoke((uint32_t)inbox))status=SF_BAD_FORMAT;
 if(reply>0&&sf_cap_revoke((uint32_t)reply))status=SF_BAD_FORMAT;
 if(sf_task_cap_usage(1)!=caps)status=SF_BAD_FORMAT;
 if(status){sf_log("spawn-grant-test: failed status=");sf_number((uint64_t)(status<0?-status:status));sf_log("\n");}
 return status;
}

static void thread_capacity_test(void){
 enum { MAX_PROBES=(SF_MAX_THREADS+SF_THREAD_LIMIT_MAX-1)/SF_THREAD_LIMIT_MAX };
 const char*const words[]={"capacity-probe"};SfArguments args;
 uint32_t pids[MAX_PROBES];unsigned probes=0,workers=0,live=0;
 int thread_refused=0;
 long root_caps=sf_task_cap_usage(1),report=0,status=sf_arguments_pack(&args,words,1);
 if(root_caps<0){status=root_caps;goto done;}
 if(status)goto done;
 report=sf_ep_create();if(report<0){status=report;goto done;}
 for(;probes<MAX_PROBES;){
  int pid=spawn_package_policy("threadprobe.sfk",(uint32_t)report,RIGHT_SEND,0,0,0,&args,0,2);
  if(pid<0){status=pid;goto done;}
  pids[probes++]=(uint32_t)pid;
  SfMessage reply;long from=sf_recv((uint32_t)report,&reply,sf_deadline(20000));
  if(from<0){status=from;goto done;}
  if(reply.h.cap_count==1)sf_cap_close(reply.handle);
  if(from!=pid||reply.h.opcode!=OP_HELLO||reply.h.request_id!=1||reply.h.cap_count||reply.length||
     reply.mode>=SF_THREAD_LIMIT_MAX||(reply.status!=SF_NO_SPACE&&reply.status!=0)||
     (reply.status==0)!=(reply.mode==SF_THREAD_LIMIT_MAX-1)){status=SF_BAD_FORMAT;goto done;}
  workers+=reply.mode;
  if(reply.status==SF_NO_SPACE){thread_refused=1;break;}
 }
 if(!thread_refused){status=SF_BAD_FORMAT;goto done;}
 for(unsigned i=0;i<probes;i++){
  long count=sf_thread_limit(pids[i],0,SF_LIMIT_USED);
  if(count<1||count>SF_THREAD_LIMIT_MAX){status=SF_BAD_FORMAT;goto done;}
  live+=(unsigned)count;
 }
 if(live!=workers+probes){status=SF_BAD_FORMAT;goto done;}
 /* A fresh lightweight process also needs a slot from the same table. */
 capacity_idle_image();
 SfLoadPlan plan={0};plan.size=sizeof(plan);plan.count=1;plan.image_base=SF_BASE;
 plan.segments[0]=(SfLoadSegment){0,4096,(uint64_t)tiny_image,5,0};
 long extra=sf_spawn_limited(&plan,64);
 if(extra>0)sf_sys(SYS_KILL,(uint32_t)extra,0,0);
 if(extra!=SF_NO_SPACE)status=SF_BAD_FORMAT;
done:
 for(unsigned i=0;i<probes;i++){
  if(sf_sys(SYS_KILL,pids[i],0,0)||sf_sys(SYS_TASK_STATUS,pids[i],0,0)!=0)status=SF_BAD_FORMAT;
 }
 if((report>0&&sf_cap_revoke((uint32_t)report))||sf_task_cap_usage(1)!=root_caps)status=SF_BAD_FORMAT;
 if(status){sf_log("THREAD CAPACITY TEST FAILED code=");sf_number(-status);sf_log("\n");return;}
 sf_log("THREAD CAPACITY TEST PASSED processes=");sf_number(probes);
 sf_log(" workers=");sf_number(workers);sf_log(" live_slots=");sf_number(live);sf_log(" stop=no_space\n");
}
#endif
static void linux_compat_dynamic_tests(int with_disk){
 SfLinuxObject objs[3];linux_dynamic_objects(objs);
 SfLoadPlan plan={0};SfLinuxInfo info={0};
 /* 缺库：仅 hello+libc，libm 缺失。 */
 int r=linux_dynamic_load(objs,2,&plan,&info);
 sf_assert(r==SF_DEPENDENCY,"dynamic load reports missing library");
 /* 摘要不匹配：篡改 libc 摘要后必须拒绝。 */
 static const uint8_t bad[32]={0};
 SfLinuxObject tampered[3];linux_dynamic_objects(tampered);tampered[1].digest32=bad;
 r=linux_dynamic_load(tampered,3,&plan,&info);
 sf_assert(r==SF_BAD_FORMAT,"dynamic load rejects digest mismatch");
 /* 正常装载、追加翻译器并启动。 */
 r=linux_dynamic_load(objs,3,&plan,&info);
 sf_assert(!r,"dynamic musl hello loads");
 if(!with_disk){sf_log("linux dynamic musl hello skipped without disk\n");return;}
 linux_compat_run_plan(&plan,SF_PIE_MIN+info.entry_rva,"dynamic musl hello runs",0);
 sf_log("linux dynamic musl hello PASSED\n");
}
static void linux_compat_tool(const uint8_t*start,const uint8_t*end,const char*label,int expected){
 int pid=linux_compat_spawn_tool(start,(size_t)(end-start),label);
 if(pid<=0||wait_app(pid)!=expected)sf_assert(0,label);
 sf_log(label);sf_log(" PASSED\n");
}
static void linux_compat_tool_tests(void){
 linux_compat_tool(__sf_linux_true_start,__sf_linux_true_end,"linux tool true",0);
 linux_compat_tool(__sf_linux_false_start,__sf_linux_false_end,"linux tool false",1);
 linux_compat_tool(__sf_linux_echo_start,__sf_linux_echo_end,"linux tool echo",0);
 linux_compat_tool(__sf_linux_seq_start,__sf_linux_seq_end,"linux tool seq",0);
 linux_compat_tool(__sf_linux_cat_start,__sf_linux_cat_end,"linux tool cat",0);
 linux_compat_tool(__sf_linux_wc_start,__sf_linux_wc_end,"linux tool wc",0);
 linux_compat_tool(__sf_linux_ls_start,__sf_linux_ls_end,"linux tool ls",0);
 linux_compat_tool(__sf_linux_sysprobe_start,__sf_linux_sysprobe_end,"linux syscall probe",0);
 linux_compat_tool(__sf_linux_thread_start,__sf_linux_thread_end,"linux thread",0);
}
static void linux_compat_tests(int with_disk){
 int pid=linux_compat_spawn(__sf_linux_stub_start,SF_LINUX_STUB_TEXT_BYTES,-1,0,
                            __sf_linux_hello_start,
                            (uint64_t)(__sf_linux_hello_end-__sf_linux_hello_start),"linux hello");
 if(pid<=0||wait_app(pid))sf_assert(0,"linux static PIE hello writes and exits 0");
 linux_compat_dynamic_tests(with_disk);
 /* 跨进程帧页：init 映射两页，把第二页地址交给探针；它在探针地址空间未映射。 */
 long foreign=sf_mmap(0,2*SF_PAGE);
 uint64_t foreign_page=foreign>0?(uint64_t)foreign+SF_PAGE:SF_HEAP+SF_PAGE;
 pid=linux_compat_spawn(__sf_linux_probe_start,SF_LINUX_PROBE_TEXT_BYTES,0,foreign_page,0,0,"linux probe 0");
 if(pid<=0||wait_app(pid))sf_assert(0,"linux compat registration bounds");
 pid=linux_compat_spawn(__sf_linux_probe_start,SF_LINUX_PROBE_TEXT_BYTES,1,0,0,0,"linux probe 1");
 if(pid<=0||wait_app(pid))sf_assert(0,"unregistered int 0x81 returns SF_DENIED");
 pid=linux_compat_spawn(__sf_linux_probe_start,SF_LINUX_PROBE_TEXT_BYTES,2,0,0,0,"linux probe 2");
 if(pid<=0||wait_app(pid)!=SF_DENIED)sf_assert(0,"nested upcall terminates the process");
 if(foreign>0)sf_munmap((uint64_t)foreign,2*SF_PAGE);
 /* 工具类用例以只读磁盘为根，无磁盘的启动只保留入口机制自检。 */
 if(with_disk)linux_compat_tool_tests();
 sf_log("LINUX COMPAT TESTS PASSED\n");
}
void sf_selftest_lifecycle(void){lifecycle_rpc_test();lifecycle_tests();}
void sf_selftest_objects(void){object_tests();}
void sf_selftest_runtime(void){runtime_tests();}
void sf_selftest_storage(void){sf_storage_tests();}
void sf_selftest_storage_write(void){sf_storage_write_tests();}
void sf_selftest_disk_packages(void){
int ep=sf_sys(SYS_EP_CREATE,0,0,0);int disk_module=spawn_echo("/disk/modules/disk-echo.sfmod",ep,RIGHT_RECV);
  if(disk_module>0){int slot=sfmod_add(&manager,"org.spiritfox.disk-echo",0,0);sf_assert(slot>=0&&!sfmod_start(&manager,slot)&&!echo_call(ep,disk_module),"signed sfmod loaded from disk without bundle fallback");sfmod_prepare(&manager,slot);sfmod_stop(&manager,slot);sf_sys(SYS_KILL,disk_module,0,0);echo_forget(disk_module);sfmod_unload(&manager,slot);}else{sf_log("DISK PACKAGE REJECTED module code=");sf_number(-disk_module);sf_log("\n");}sf_sys(SYS_CAP_REVOKE,ep,0,0);
  int app=launch_app("/disk/bin/diskhello.sfk");if(app>0)sf_assert(wait_app(app)==0,"signed disk application runs through native runtime");else{sf_log("DISK PACKAGE REJECTED app code=");sf_number(-app);sf_log("\n");}
}
void sf_selftest_linux(int with_disk){linux_compat_tests(with_disk);}
/* ABI 兼容语料：装载冻结的签名包并验证其行为；不改变后续 PIE 基址轮换。 */
void sf_selftest_abi_corpus(void){
 unsigned saved_pie=pie_sequence,passed=0;
 for(unsigned i=0;i<SF_ABI_CORPUS_COUNT;i++){
  const SfAbiCorpusEntry*entry=&sf_abi_corpus_entries[i];
  sf_log("ABI CORPUS RUN ");sf_log(entry->name);sf_log("\n");
  if(entry->kind==2){
   int pid=launch_app(entry->name);
   sf_assert(pid>0&&wait_app(pid)==entry->expect_status,entry->label);
  }else{
   int ep=sf_sys(SYS_EP_CREATE,0,0,0);
   int pid=ep>0?spawn_echo(entry->name,(uint32_t)ep,RIGHT_RECV):ep;
   int ok=ep>0&&pid>0&&!echo_call((uint32_t)ep,(uint32_t)pid);
   if(ok){sf_sys(SYS_KILL,pid,0,0);echo_forget(pid);sf_sys(SYS_CAP_REVOKE,ep,0,0);}
   sf_assert(ok,entry->label);
  }
  passed++;
 }
 pie_sequence=saved_pie;
 sf_log("ABI CORPUS PASSED entries=");sf_number(passed);sf_log("\n");
}
int sf_selftest_command(char*line){
if(!strcmp(line,"disk-packages-test")){
 /* Never auto-launch packages from a writable boot. An explicit admin
  * probe also requires a healthy mount and the current trust policy. */
 if(sf_persist_fenced()||!sf_persist_ready()||sf_persist_quiescent())
  sf_log("disk-packages-test: refused\n");
 else sf_selftest_disk_packages();
 return 1;
}
if(!strcmp(line,"namespace-recovery-test")){namespace_recovery_test();return 1;}
if(!strcmp(line,"persist-quiescence-test")){persist_quiescence_test();return 1;}
if(!strcmp(line,"persist-terminal-test")){persist_terminal_test("");return 1;}
if(!memcmp(line,"persist-terminal-test ",22)){persist_terminal_test(line+22);return 1;}
if(!strcmp(line,"persist-candidate-discard")){persist_candidate_discard_test();return 1;}
if(!strcmp(line,"persist-fence-test")){persist_fence_test("");return 1;}
if(!memcmp(line,"persist-fence-test ",19)){persist_fence_test(line+19);return 1;}
if(!strcmp(line,"persist-quiescent")){int r=sf_persist_quiescent();if(!r)sf_log("persist: QUIESCENT preflight only\n");else{sf_log("persist: preflight refused code=");sf_number(-r);sf_log("\n");}return 1;}
if(!strcmp(line,"file-peer-test")){file_peer_test();return 1;}
if(!strcmp(line,"dma-test write")){sf_storage_dma_probe(0);return 1;}
if(!strcmp(line,"dma-test read")){sf_storage_dma_probe(1);return 1;}
if(!strcmp(line,"disk-crash")){if(sf_storage_crash_test())sf_log("disk: crash test refused\n");return 1;}
if(!strcmp(line,"priority-test")){priority_test();return 1;}
if(!strcmp(line,"ipc-stats-test")){ipc_stats_test();return 1;}
if(!strcmp(line,"threads-test")){threads_test();return 1;}
if(!strcmp(line,"thread-capacity-test")){thread_capacity_test();return 1;}
if(!strcmp(line,"spawn-grant-test")){sf_assert(!spawn_grant_selftest(),"SPAWN GRANT TEST PASSED");return 1;}
if(!strcmp(line,"page-quota-test")){page_quota_test();return 1;}
if(!strcmp(line,"cap-limit-test")){cap_limit_test();return 1;}
if(!strcmp(line,"ipc-cancel-test")){ipc_cancel_test();return 1;}
if(!strcmp(line,"ipc-revocation-test")){ipc_revocation_test();return 1;}
if(!strcmp(line,"ipc-branch-test")){ipc_branch_test();return 1;}
if(!strcmp(line,"persist-candidate-stage")){persist_candidate_stage_test();return 1;}
if(!strcmp(line,"persist-candidate-driver-info")){persist_candidate_driver_info_test();return 1;}
if(!strcmp(line,"persist-reply-owner-test")){persist_reply_owner_test(0);return 1;}
if(!strcmp(line,"persist-reply-owner-test taint")){persist_reply_owner_test(1);return 1;}
if(!strcmp(line,"channel-test")){channel_test(0);return 1;}
if(!strcmp(line,"echo-channel-test")){channel_test(1);return 1;}
if(!strcmp(line,"echo-capacity-test")){echo_capacity_test();return 1;}
if(!strcmp(line,"native-capacity-test")){native_capacity_test();return 1;}
if(!strcmp(line,"native-drain-test")){native_drain_test();return 1;}
if(!strcmp(line,"cpu-state-test")){
  int a=launch_app("fpprobe.sfk"),b=launch_app("fpprobe.sfk");
  sf_assert(a>0&&b>0&&sf_sys(SYS_TASK_STATUS,a,0,0)==SF_TASK_RUNNING&&sf_sys(SYS_TASK_STATUS,b,0,0)==SF_TASK_RUNNING,"two CPU state probes overlap");
  int ar=wait_app(a),br=wait_app(b);sf_assert(!ar&&!br,"interleaved private x87/MMX/SSE contexts");sf_log("CPU STATE PAIR PASSED\n");
 return 1;}
if(!strcmp(line,"native-crash")){int r=native_watch.state==SF_SUP_RUNNING&&runtime_pid?sf_sys(SYS_KILL,runtime_pid,SF_DEVICE_GONE,0):SF_STALE_HANDLE;sf_log(!r?"native: crash injected\n":"native: crash refused\n");return 1;}
if(!strcmp(line,"native-hang")||!strcmp(line,"native-bad-reply")||!strcmp(line,"native-bad-op")){
  unsigned mode=!strcmp(line,"native-hang")?1:!strcmp(line,"native-bad-reply")?2:3;SfMessage m;sf_message(&m,OP_NATIVE_DIAGNOSTIC,++requests);m.mode=mode;
  int r=native_watch.state==SF_SUP_RUNNING?sf_send(runtime_ep,&m):SF_STALE_HANDLE;sf_log(r?"native: injection refused\n":mode==1?"native: hang injected\n":mode==2?"native: bad reply injected\n":"native: bad opcode injected\n");
 return 1;}
if(!strcmp(line,"echo-hang")||!strcmp(line,"echo-bad-reply")||!strcmp(line,"echo-bad-op")){
  unsigned mode=!strcmp(line,"echo-hang")?1:!strcmp(line,"echo-bad-reply")?2:3;SfMessage m;sf_message(&m,OP_ECHO_DIAGNOSTIC,++requests);m.mode=mode;
  int r=echo_watch.state==SF_SUP_RUNNING?sf_send(echo_ep,&m):SF_STALE_HANDLE;
  sf_log(r?"echo: injection refused\n":mode==1?"echo: hang injected\n":mode==2?"echo: bad reply injected\n":"echo: bad opcode injected\n");
 return 1;}
if(!strcmp(line,"echo-crash")){int r=echo_pid&&echo_peer(echo_pid)?sf_sys(SYS_KILL,echo_pid,SF_DEVICE_GONE,0):SF_STALE_HANDLE;sf_log(!r?"echo: crash injected\n":"echo: crash refused\n");return 1;}
 if(!strcmp(line,"selftest")){if(!sf_ns_client_healthy()){sf_log("namespace: unavailable; use namespace-recover\n");return 1;}sf_selftest_objects();sf_assert(!echo_call(echo_ep,echo_pid),"shell echo health");sf_log("SELFTEST OK\n");return 1;}
 return 0;
}
