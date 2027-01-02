#include "libsf.h"
#include "namespace.h"
#include "arguments.h"
#if ROLE == 2
#include "package.h"
#include "trust.h"
/* 外部包体经共享内存只读映射直接解析，不再有固定上传缓冲上限。 */
static const uint8_t*native_stage;static uint64_t native_len;
#endif
static __attribute__((unused)) int rpc(const SfBootArgs*a,SfMessage*m){long r=sf_send(a->manager,m);if(r)return r;r=sf_recv(a->service,m,sf_deadline(3000));return r<0?r:(int)m->status;}
#if ROLE == 18
static uint64_t thread_started,thread_run;
static uint32_t thread_tids[SF_THREAD_LIMIT_MAX-1];
static int thread_worker(uint64_t argument){
 (void)argument;
 __atomic_fetch_add(&thread_started,1,__ATOMIC_RELEASE);
 while(__atomic_load_n(&thread_run,__ATOMIC_ACQUIRE))sf_yield();
 sf_sys(SYS_EXIT,0,0,0);
 for(;;)__asm__ volatile("pause");
}
static long probe_create(unsigned slot){
 SfThreadRequest request={sizeof(request),0,(uint64_t)thread_worker,0x1800+slot,0,(uint64_t)&thread_tids[slot]};
 return sf_sys(SYS_THREAD_CREATE,(uint64_t)&request,0,0);
}
/* clear_tid 由内核在线程就绪前写入，退出时清零。所有槽位共用原有截止时间。 */
static int probe_exited(unsigned slot,uint64_t deadline){
 while(__atomic_load_n(&thread_tids[slot],__ATOMIC_ACQUIRE)){
  if(sf_ticks()>=deadline)return 0;
  sf_yield();
 }
 return 1;
}
#if SF_BOOT_SELFTEST
static uint32_t capacity_gate,capacity_started;

static long capacity_park(void){
 register uint64_t rax __asm__("rax")=SYS_FUTEX;
 register uint64_t deadline __asm__("r10")=0;
 __asm__ volatile("int $0x80":"+a"(rax):"D"((uint64_t)&capacity_gate),"S"((uint64_t)SF_FUTEX_WAIT),"d"(0ull),"r"(deadline):"memory","cc");
 return (long)rax;
}

static void capacity_worker(uint64_t argument){
 (void)argument;
 __atomic_fetch_add(&capacity_started,1,__ATOMIC_RELEASE);
 sf_sys(SYS_EXIT,capacity_park(),0,0);
}

static long thread_capacity_probe(const SfBootArgs*a){
 unsigned made=0;long status=0;
 for(;made<SF_THREAD_LIMIT_MAX-1;made++){
  long tid=sf_thread_create((void*)capacity_worker,0);
  if(tid<=0){status=tid?tid:SF_BAD_FORMAT;break;}
 }
 uint64_t deadline=sf_ticks()+1500;
 while(__atomic_load_n(&capacity_started,__ATOMIC_ACQUIRE)<made){
  if(sf_ticks()>=deadline)return SF_TIMEOUT;
  sf_yield();
 }
 SfMessage report;sf_message(&report,OP_HELLO,1);
 report.mode=made;report.status=status;
 long sent=sf_send(a->service,&report);
 return sent?sent:capacity_park();
}

static long spawn_grant_probe(const SfBootArgs*a){
 SfMessage m;
 long sender=sf_recv(a->service,&m,sf_deadline(5000));
 if(sender!=1||m.h.opcode!=OP_HELLO||m.h.cap_count||m.length)return SF_DENIED;
 uint64_t ticket=m.handle;
 m.status=sf_spawn_redeem(ticket);
 m.offset=(uint64_t)(int64_t)sf_spawn_redeem(ticket);
 m.handle=0;
 return sf_send(a->manager,&m);
}
#endif
#endif
#if ROLE == 14 || ROLE == 15
static int file_metadata(const SfBootArgs*a,SfMessage*m,uint32_t handle,SfFileStat*out){
 sf_message(m,OP_STAT,1);m->handle=handle;int r=rpc(a,m);if(r)return r;
 if(m->handle!=handle||m->length!=sizeof(*out))return SF_BAD_FORMAT;
 memcpy(out,m->data,sizeof(*out));return out->bytes==sizeof(*out)&&out->type>=NODE_DIR&&out->type<=NODE_DISK&&!(out->mode&~15u)&&!(out->flags&~7u)?0:SF_BAD_FORMAT;
}
static int relative_open(const SfBootArgs*a,SfMessage*m,uint32_t root,const char*path,unsigned mode){sf_message(m,OP_OPENAT,1);m->handle=root;m->length=strlen(path)+1;m->mode=mode;memcpy(m->data,path,m->length);return rpc(a,m);}
#endif
long sf_main(const SfBootArgs*a,size_t bytes){
 if(sf_boot_arguments_validate(a,bytes))return SF_ABI_MISMATCH;
#if ROLE == 1
 unsigned bad_reply=0;
 for(;;){SfMessage m;long sender=sf_recv(a->service,&m,0);if(sender<0)return sender;
  if(m.h.opcode==OP_ECHO_DIAGNOSTIC){if(sender!=1)continue;if(m.mode==1)for(;;)__asm__ volatile("pause");if(m.mode==2||m.mode==3)bad_reply=m.mode;continue;}
  if(m.h.opcode!=OP_ECHO)continue;m.status=bad_reply==2?SF_DENIED:0;if(bad_reply==3)m.h.opcode=OP_HELLO;bad_reply=0;sf_send(a->manager,&m);
 }
#elif ROLE == 2
 unsigned bad_health=0;
 for(;;){SfMessage m;long status=sf_recv(a->service,&m,0);if(status<0)return status;if(status!=1){m.status=SF_DENIED;sf_send(a->manager,&m);continue;}
  if(m.h.opcode==OP_NATIVE_DIAGNOSTIC){if(m.mode==1)for(;;)__asm__ volatile("pause");if(m.mode==2||m.mode==3)bad_health=m.mode;continue;}
  if(m.h.opcode==OP_NATIVE_HEALTH){m.status=bad_health==2?SF_DENIED:0;if(bad_health==3)m.h.opcode=OP_HELLO;bad_health=0;m.length=0;sf_send(a->manager,&m);continue;}
  if(m.h.opcode==OP_NATIVE_STAGE){status=0;native_stage=0;native_len=0;
   if(!m.handle||m.handle>SF_SHM_SLOTS||!m.offset)status=SF_INVALID;
   else{long base=sf_shm_map(m.handle);if(base<0)status=(int)base;else{native_stage=(const uint8_t*)base;native_len=m.offset;}}
   m.status=status;m.length=0;m.offset=0;sf_send(a->manager,&m);continue;}
  if(m.h.opcode!=OP_NATIVE_PREPARE)continue;status=0;SfNativePlan plan={0};const uint8_t*d=0;uint64_t n=0;SfPackage p;char id[96];
  if(!m.length||m.length>sizeof(m.data)||m.data[m.length-1])status=SF_INVALID;
  else if(m.mode==1){if(!native_stage||!native_len)status=SF_BAD_FORMAT;else{d=native_stage;n=native_len;}}
  else if(m.mode)status=SF_INVALID;
  else status=sf_bundle_find((void*)a->bundle,a->bundle_bytes,(char*)m.data,&d,&n);
  if(!status)status=sf_package_open_trusted(&p,d,n,&sf_trust_store);
  if(!status&&(p.kind!=2||sf_manifest_text(&p,"runtime_id",id,sizeof(id))||strcmp(id,"org.spiritfox.native")))status=SF_BAD_FORMAT;
  if(!status&&(!sf_image_base_valid(m.offset)||!m.offset||(p.native_profile==SF_NATIVE_STATIC&&m.offset!=SF_BASE)||(p.native_profile==SF_NATIVE_RELATIVE&&m.offset<SF_PIE_MIN)))status=SF_INVALID;
  if(!status){plan.entry=p.entry;plan.image_base=m.offset;plan.profile=p.native_profile;plan.relocation_offset=p.relocation_offset;plan.relocation_count=p.relocation_count;for(unsigned i=0;i<p.count;i++){SfSection*s=&p.sections[i];if(s->type>3)continue;if(plan.count==5){status=SF_NO_SPACE;break;}plan.segments[plan.count++]=(SfNativeSegment){s->rva,s->memory,s->offset,s->bytes,s->flags,0};}}
  native_stage=0;native_len=0;m.status=status;m.length=status?0:sizeof(plan);if(!status)memcpy(m.data,&plan,sizeof(plan));sf_send(a->manager,&m);
 }
#elif ROLE == 3 || ROLE == 9
 SfMessage m;sf_message(&m,OP_OPEN,1);memcpy(m.data,"/dev/console",13);m.length=13;m.mode=OPEN_WRITE;
 int status=rpc(a,&m);if(status<0)return 1;uint32_t h=m.handle;
 sf_message(&m,OP_WRITE,2);m.handle=h;
#if ROLE == 9
 const char*text="Hello from diskhello.sfk!\n";
#else
 const char*text="Hello from hello.sfk!\n";
#endif
 m.length=strlen(text);memcpy(m.data,text,m.length);status=rpc(a,&m);if(status<0)return 2;
 sf_message(&m,OP_CLOSE,3);m.handle=h;return rpc(a,&m)<0?3:0;
#elif ROLE == 16
 if(a->argc>1&&!strcmp(sf_argument(a,bytes,1),"--require-mode")&&!sf_environment_value(a,bytes,"MODE"))return 42;
 if(a->argc>1&&!strcmp(sf_argument(a,bytes,1),"--write-bootargs")){*(volatile char*)sf_argument(a,bytes,0)='x';return 99;}
 if(a->argc>1&&a->envc&&!strcmp(sf_argument(a,bytes,1),"--write-environment")){*(volatile char*)sf_environment(a,bytes,0)='x';return 99;}
 SfMessage m;sf_message(&m,OP_OPEN,1);memcpy(m.data,"/dev/console",13);m.length=13;m.mode=OPEN_WRITE;if(rpc(a,&m))return 1;uint32_t output=m.handle;
 char text[SF_ARGUMENT_BYTES+160];unsigned used=0;const char*prefix="ARGC=";while(*prefix)text[used++]=*prefix++;text[used++]='0'+a->argc;text[used++]='\n';
 memcpy(text+used,"ENVC=",5);used+=5;text[used++]='0'+a->envc;text[used++]='\n';
 for(unsigned i=0;i<a->argc;i++){const char*s=sf_argument(a,bytes,i);if(!s)return 2;memcpy(text+used,"ARGV[",5);used+=5;text[used++]='0'+i;text[used++]=']';text[used++]='=';while(*s)text[used++]=*s++;text[used++]='\n';}
 for(unsigned i=0;i<a->envc;i++){const char*s=sf_environment(a,bytes,i);if(!s)return 2;memcpy(text+used,"ENV[",4);used+=4;text[used++]='0'+i;text[used++]=']';text[used++]='=';while(*s)text[used++]=*s++;text[used++]='\n';}
 for(unsigned off=0;off<used;){sf_message(&m,OP_WRITE,2);m.handle=output;m.length=used-off;if(m.length>sizeof(m.data))m.length=sizeof(m.data);unsigned sent=m.length;memcpy(m.data,text+off,sent);if(rpc(a,&m)!=(int)sent)return 3;off+=sent;}
 sf_message(&m,OP_CLOSE,3);m.handle=output;return rpc(a,&m);
#elif ROLE == 4
 *(volatile uint64_t*)0x100000=0;return 1;
#elif ROLE == 5
 __asm__ volatile("ud2");return 1;
#elif ROLE == 6
 volatile uint64_t counter=0;for(;;)counter++;
#elif ROLE == 7
 uint8_t code[]={0x90,0xc3};((void(*)(void))code)();return 1;
#elif ROLE == 8
 for(unsigned i=0;i<128;i++){long ep=sf_sys(SYS_EP_CREATE,0,0,0);if(ep<0||sf_sys(SYS_CAP_CLOSE,ep,0,0))return 9;}
 long owned=sf_sys(SYS_EP_CREATE,0,0,0);if(owned<=0)return 30;SfMessage probe_message;sf_message(&probe_message,OP_ECHO,0xcab123);
 uint64_t masks[]={1ull<<32,1ull<<63,0xffffffff00000000ull};
 for(unsigned width=0;width<sizeof(masks)/sizeof(*masks);width++){
  uint64_t invalid=masks[width]|(uint32_t)owned;
  if(sf_sys(SYS_SEND,invalid,(uint64_t)&probe_message,0)!=SF_STALE_HANDLE)return 31;
  if(sf_sys(SYS_RECV,invalid,(uint64_t)&probe_message,sf_deadline(100))!=SF_STALE_HANDLE)return 32;
  if(sf_sys(SYS_CAP_CLOSE,invalid,0,0)!=SF_STALE_HANDLE)return 33;
  if(sf_sys(SYS_CAP_DERIVE,invalid,RIGHT_SEND|RIGHT_RECV,0)!=SF_DENIED)return 34;
  if(sf_sys(SYS_CAP_REVOKE,invalid,0,0)!=SF_DENIED)return 35;
  if(sf_send_cancel(invalid,0xcab123)!=SF_STALE_HANDLE)return 39;
 }
 if(sf_send(owned,&probe_message)||sf_recv(owned,&probe_message,sf_deadline(100))!=a->pid||probe_message.h.request_id!=0xcab123||probe_message.h.flags!=a->pid)return 36;
 long held=sf_sys(SYS_CAP_DERIVE,owned,RIGHT_SEND|RIGHT_RECV,0);if(held<=0||sf_sys(SYS_CAP_CLOSE,owned,0,0))return 37;
 if(sf_send(held,&probe_message)||sf_recv(held,&probe_message,sf_deadline(100))!=a->pid||sf_sys(SYS_CAP_CLOSE,held,0,0))return 38;
 SfIpcStats counters={0};
 int ok=sf_sys(SYS_SPAWN,0,0,0)==SF_DENIED&&sf_sys(SYS_LOG,0x100000,16,0)==SF_DENIED&&sf_sys(SYS_MAP_TEST,SF_BASE,7,0)==SF_DENIED&&sf_sys(SYS_SEND,0x1234,0,0)==SF_STALE_HANDLE&&sf_sys(SYS_CAP_DERIVE,a->manager,7,0)==SF_DENIED&&sf_sys(SYS_PCI_READ,0,0,0)==SF_DENIED&&sf_sys(SYS_PORT_IO,0xcf8,4,0)==SF_DENIED;
 ok=ok&&sf_sys(SYS_DMA_STATUS,0,0,0)==SF_DENIED&&sf_sys(SYS_TASK_PRIORITY,a->pid,0,SF_PRIORITY_QUERY)==SF_DENIED&&sf_sys(SYS_TASK_PRIORITY,a->pid,SF_PRIORITY_MAX,SF_PRIORITY_SET)==SF_DENIED&&sf_sys(SYS_TASK_CAP_LIMIT,a->pid,0,SF_LIMIT_QUERY)==SF_DENIED&&sf_sys(SYS_TASK_CAP_LIMIT,a->pid,SF_CAP_LIMIT_MAX,SF_LIMIT_SET)==SF_DENIED&&sf_task_cap_usage(a->pid)==SF_DENIED&&sf_spawn_limited(0,UINT64_MAX)==SF_DENIED&&sf_task_page_usage(a->pid)==SF_DENIED&&sf_task_page_limit(a->pid,SF_PAGE_LIMIT_MAX,SF_LIMIT_SET)==SF_DENIED&&sf_ipc_stats(&counters)==SF_DENIED&&sf_sys(SYS_IPC_STATS,0,UINT64_MAX,UINT64_MAX)==SF_DENIED;SfMessage m;sf_message(&m,OP_HELLO,1);m.status=ok?0:SF_DENIED;if(ok)sf_log("CAPABILITY WIDTH APP PASSED\n");sf_send(a->manager,&m);return ok?0:1;
#elif ROLE == 17
 /* 能力派生树与随消息转移：队列交付、同权新句柄、非委派拒绝、cap_count
  * 上界、整端点撤销后派生链失效。跨任务子树撤销由宿主测试覆盖。 */
 long owned=sf_ep_create();if(owned<=0)return 10;long inbox=sf_ep_create();if(inbox<=0)return 11;
 SfMessage m;sf_message(&m,OP_ECHO,0x1701);if(sf_send_cap(inbox,&m,owned))return 12;
 sf_message(&m,OP_ECHO,0x1702);long sender=sf_recv(inbox,&m,sf_deadline(500));
 if(sender!=a->pid||m.h.cap_count!=1||!m.handle)return 13;long received=(long)m.handle;
 sf_message(&m,OP_ECHO,0x1703);if(sf_send(received,&m))return 14;
 if(sf_recv(owned,&m,sf_deadline(500))!=a->pid||m.h.request_id!=0x1703)return 15;
 long limited=sf_cap_derive(owned,RIGHT_SEND|RIGHT_RECV);if(limited<=0)return 16;
 sf_message(&m,OP_ECHO,0x1704);if(sf_send_cap(inbox,&m,limited)!=SF_DENIED)return 17;
 sf_message(&m,OP_ECHO,0x1705);m.h.cap_count=2;if(sf_send(inbox,&m)!=SF_INVALID)return 18;
 long child=sf_cap_derive(owned,7);if(child<=0)return 19;
 if(sf_cap_revoke(owned)!=0)return 20;
 if(sf_send(child,&m)!=SF_STALE_HANDLE||sf_send(received,&m)!=SF_STALE_HANDLE)return 21;
 if(sf_cap_close(inbox))return 22;
 sf_log("CAP TREE APP PASSED\n");return 0;
#elif ROLE == 18
#if SF_BOOT_SELFTEST
 if(a->argc==1&&!strcmp(sf_argument(a,bytes,0),"--threads-test-gate")){
  SfMessage go;long from=sf_recv(a->service,&go,sf_deadline(9000));
  if(from<0)return from;
  if(from!=1||go.h.opcode!=OP_ECHO||go.h.request_id!=1||go.h.cap_count||go.length||go.status)return SF_BAD_FORMAT;
 }
 if(a->argc==1&&!strcmp(sf_argument(a,bytes,0),"capacity-probe"))return thread_capacity_probe(a);
 if(a->argc==1&&!strcmp(sf_argument(a,bytes,0),"spawn-grant-probe"))return spawn_grant_probe(a);
 if(a->argc==1&&!strcmp(sf_argument(a,bytes,0),"spawn-grant-child")){
  if(a->manager||a->service||a->bundle)return SF_DENIED;
  sf_log("SPAWN GRANT CHILD RAN\n");return 0;
 }
#endif
 /* 线程探针：同进程多执行流共享地址空间；默认上限 32（主线程+31），
  * 第 32 个线程必须被拒绝；线程退出后槽位可复用。 */
 __atomic_store_n(&thread_started,0,__ATOMIC_RELAXED);
 __atomic_store_n(&thread_run,1,__ATOMIC_RELEASE);
 const unsigned made=SF_THREAD_LIMIT_MAX-1;
 for(unsigned i=0;i<made;i++){
  long tid=probe_create(i);
  if(tid<=0||__atomic_load_n(&thread_tids[i],__ATOMIC_ACQUIRE)!=(uint32_t)tid)return 20;
 }
 uint64_t deadline=sf_ticks()+200;
 while(sf_ticks()<deadline&&__atomic_load_n(&thread_started,__ATOMIC_ACQUIRE)!=made)sf_yield();
 if(__atomic_load_n(&thread_started,__ATOMIC_ACQUIRE)!=made)return 21;
 if(sf_thread_create((void*)thread_worker,0)!=SF_NO_SPACE)return 22;
 __atomic_store_n(&thread_run,0,__ATOMIC_RELEASE);
 uint64_t grace=sf_ticks()+200;
 for(unsigned i=0;i<made;i++)if(!probe_exited(i,grace))return 23;
 if(probe_create(0)<=0||!probe_exited(0,grace)||
    __atomic_load_n(&thread_started,__ATOMIC_ACQUIRE)!=made+1)return 24;
 sf_log("THREAD TEST PASSED\n");
 SfMessage m;sf_message(&m,OP_HELLO,1);m.status=0;sf_send(a->manager,&m);return 0;
#elif ROLE == 10
 return *(volatile uint32_t*)0xfed90000ull;
#elif ROLE == 11
 return 42;
#elif ROLE == 12
 return SF_BUSY;
#elif ROLE == 13
 __asm__ volatile("movabs $0x800000000000,%%rsp; mov $1,%%rax; int $0x80; ud2":::"memory");__builtin_unreachable();
#elif ROLE == 14 || ROLE == 15
 SfMessage m;sf_message(&m,OP_ROOT,1);if(rpc(a,&m))return 2;uint32_t root=m.handle;
#if ROLE == 14
 const char*target="notes";
#else
 const char*target="readme.txt";
#endif
 SfFileStat info;
 sf_message(&m,OP_CLOSE,1);m.handle=(1ull<<32)|root;if(rpc(a,&m)!=SF_STALE_HANDLE||m.length)return 18;
 sf_message(&m,OP_ROOT,1);if(rpc(a,&m)||m.handle!=root)return 19;
 if(file_metadata(a,&m,root,&info)||info.type!=NODE_DIR||info.mode!=(OPEN_READ|OPEN_DIRECTORY)||info.size||info.offset)return 20;
 if(relative_open(a,&m,root,target,OPEN_WRITE)!=SF_DENIED)return 3;
 const char*bad[]={"../outside","/dev/console",".","sub/../notes","notes/","sub//notes"};
 for(unsigned i=0;i<sizeof(bad)/sizeof(*bad);i++)if(relative_open(a,&m,root,bad[i],OPEN_READ)!=SF_INVALID)return 4;
 if(relative_open(a,&m,root^256,target,OPEN_READ)!=SF_STALE_HANDLE)return 5;
 sf_message(&m,OP_OPEN,1);memcpy(m.data,"/tmp/notes",11);m.length=11;m.mode=OPEN_READ;if(rpc(a,&m)!=SF_DENIED)return 6;
 sf_message(&m,OP_OPENAT,1);m.handle=root;m.mode=OPEN_READ;memcpy(m.data,"notes\0extra",12);m.length=12;if(rpc(a,&m)!=SF_INVALID)return 7;
 sf_message(&m,OP_ENUMERATE,1);m.handle=root;m.length=sizeof(m.data);if(rpc(a,&m)<=0)return 8;
 if(relative_open(a,&m,root,target,OPEN_READ))return 9;uint32_t file=m.handle;
 if(file_metadata(a,&m,file,&info)||(info.type!=NODE_FILE&&info.type!=NODE_DISK)||info.mode!=OPEN_READ||!info.size||info.offset)return 21;
 sf_message(&m,OP_READ,1);m.handle=(1ull<<63)|file;m.length=1;if(rpc(a,&m)!=SF_STALE_HANDLE||m.length)return 22;
 if(file_metadata(a,&m,file,&info)||info.offset)return 23;
 sf_message(&m,OP_TRUNCATE,1);m.handle=file;m.offset=0;if(rpc(a,&m)!=SF_DENIED)return 16;
 sf_message(&m,OP_UNLINK,1);m.handle=root;m.length=strlen(target)+1;memcpy(m.data,target,m.length);if(rpc(a,&m)!=SF_DENIED)return 17;
 sf_message(&m,OP_RMDIR,1);m.handle=root;m.length=strlen(target)+1;memcpy(m.data,target,m.length);if(rpc(a,&m)!=SF_DENIED)return 26;
 sf_message(&m,OP_CLOSE,1);m.handle=root;if(rpc(a,&m))return 10;
 sf_message(&m,OP_ROOT,1);if(rpc(a,&m)!=SF_DENIED)return 11;
 sf_message(&m,OP_STAT,1);m.handle=root;if(rpc(a,&m)!=SF_STALE_HANDLE||m.length)return 24;
 if(relative_open(a,&m,root,target,OPEN_READ)!=SF_STALE_HANDLE)return 12;
 sf_message(&m,OP_READ,1);m.handle=file;m.length=sizeof(m.data);int read_count=rpc(a,&m);if(read_count<=0)return 13;
 if(file_metadata(a,&m,file,&info)||info.offset!=(unsigned)read_count)return 25;
 /* Deliberately leave the child file and stdout open: process reap must
  * release their namespace descriptions and any disk mount lease. */
 sf_message(&m,OP_OPEN,1);memcpy(m.data,"/dev/console",13);m.length=13;m.mode=OPEN_WRITE;if(rpc(a,&m))return 14;uint32_t console=m.handle;
 sf_message(&m,OP_WRITE,1);m.handle=console;const char*text="OPENAT APP PASSED\n";m.length=strlen(text);memcpy(m.data,text,m.length);return rpc(a,&m)<0?15:0;
#else
 return SF_INVALID;
#endif
}
