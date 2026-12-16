/* sf-init：包校验、native 装载与 Linux 兼容装载。 */
#include "init_internal.h"
void *stage_grow(uint64_t*base,uint64_t*have,uint64_t need){
 uint64_t want=(need+4095)&~4095ull;if(!want)want=4096;
 if(want<=*have)return(void*)*base;
 if(*base)sf_munmap(*base,*have);
 long a=sf_mmap(0,want);
 if(a<0){*base=0;*have=0;return 0;}
 *base=(uint64_t)a;*have=want;return(void*)a;
}
uint64_t image_capacity(const SfPackage*p,const SfPackage*lib){
 uint64_t n=0;
 for(unsigned i=0;i<p->count;i++){const SfSection*s=&p->sections[i];if(s->type>3)continue;n+=(s->memory+4095)&~4095ull;}
 if(lib)for(unsigned i=0;i<lib->count;i++){const SfSection*s=&lib->sections[i];if(s->type>3)continue;n+=(s->memory+4095)&~4095ull;}
 return n;
}
static int hex_digit(char c){
 if(c>='0'&&c<='9')return c-'0';
 if(c>='a'&&c<='f')return c-'a'+10;
 return -1;
}
/* /pkgs/<64 hex>.sfk：内容寻址运行时包。返回 1 表示匹配，0 表示普通路径。 */
static int pkg_store_name(const char*name,uint8_t digest[32]){
 if(strncmp(name,"/pkgs/",6))return 0;
 size_t n=strlen(name);
 if(n!=6+64+4||strcmp(name+6+64,".sfk"))return SF_INVALID;
 for(unsigned i=0;i<32;i++){
  int hi=hex_digit(name[6+i*2]),lo=hex_digit(name[7+i*2]);
  if(hi<0||lo<0)return SF_INVALID;
  digest[i]=(uint8_t)(hi*16+lo);
 }
 return 1;
}
int package_get(const char*name,SfPackage*p,uint64_t*base,uint64_t*have){
 if(sf_persist_fenced())return SF_DRAINING;
 int secure=sf_persist_security_error();if(secure)return secure;
 const uint8_t*d;uint64_t n;
 if(name[0]=='/'){
  uint8_t digest[32];int stored=pkg_store_name(name,digest);
  if(stored<0)return stored;
  if(stored){
   uint32_t total=0;int r=sf_persist_pkg_size(SF_PKG_STORE_SFK,digest,&total);
   if(r)return r;
   if(!total)return SF_BAD_FORMAT;
   uint8_t*snapshot=stage_grow(base,have,total);
   if(!snapshot)return SF_NO_SPACE;
   uint32_t got=0;r=sf_persist_pkg_get(SF_PKG_STORE_SFK,digest,snapshot,*have,&got);
   return r?r:sf_trust_open(&sf_trust,p,snapshot,got);
  }
  uint64_t cap=SF_STORAGE_SNAPSHOT_BYTES;
  for(;;){
   uint8_t*snapshot=stage_grow(base,have,cap);
   if(!snapshot)return SF_NO_SPACE;
   long r=!strcmp(name,"/installed.sfk")?sf_persist_package(snapshot,cap):sf_storage_load(name,snapshot,cap);
   if(r==SF_NO_SPACE&&cap<SF_PACKAGE_MAX){cap*=2;if(cap>SF_PACKAGE_MAX)cap=SF_PACKAGE_MAX;continue;}
   return r<0?r:sf_trust_open(&sf_trust,p,snapshot,r);
  }
 }
 int r=sf_bundle_find((void*)boot->bundle,boot->bundle_bytes,name,&d,&n);
 return r?r:sf_trust_open(&sf_trust,p,d,n);
}
static void stage_release(void){if(pending_stage>=0){sf_shm_close(pending_stage);pending_stage=-1;}}
static int native_upload(const SfPackage*p){
 stage_release();
 uint64_t bytes=(p->bytes+4095)&~4095ull;
 long id=sf_shm_create(bytes);if(id<0)return(int)id;
 long base=sf_shm_map(id);if(base<0){sf_shm_close(id);return(int)base;}
 memcpy((void*)base,p->data,p->bytes);
 int rc=sf_shm_grant(id,runtime_pid);if(rc){sf_shm_close(id);return rc;}
 SfMessage m;sf_message(&m,OP_NATIVE_STAGE,++requests);m.handle=(uint64_t)id;m.offset=p->bytes;
 rc=sf_send(runtime_ep,&m);if(rc){sf_shm_close(id);return rc;}
 long from=sf_recv(runtime_reply,&m,sf_deadline(1000));
 if(from!=(long)runtime_pid||m.h.request_id!=requests||m.status){sf_shm_close(id);return from<0?(int)from:m.status?m.status:SF_STALE_HANDLE;}
 pending_stage=id;return 0;
}
static int spawn_package_policy_inner(const char*name,uint32_t service,uint32_t rights,uint32_t device,uint32_t device_rights,int directory,const SfArguments*arguments,uint32_t reply,uint16_t expected_kind){
 stage_release();
 if(sf_persist_uncertain())return SF_COMMIT_UNCERTAIN;
 SfPackage p;int r=package_get(name,&p,&pkg_stage,&pkg_stage_bytes);if(r)return r;r=sf_launch_admit(&p,expected_kind,directory,arguments);if(r)return r;
 int native_module=p.kind==1&&!strcmp(name,"sf-native.sfmod");
 uint64_t image_base=p.native_profile?SF_PIE_MIN+((pie_sequence++&1)*0x2000000ull):SF_BASE;
 if(p.kind==2){if(manager.modules[runtime_slot].state!=MOD_ACTIVE)return SF_DEPENDENCY;
  if(sf_sys(SYS_TASK_STATUS,runtime_pid,0,0)!=SF_TASK_RUNNING)return SF_DEVICE_GONE;
  int external=name[0]=='/';if(external){int status=native_upload(&p);if(status)return status;}
  SfMessage request;sf_message(&request,OP_NATIVE_PREPARE,++requests);request.length=strlen(name)+1;if(request.length>sizeof(request.data))return SF_INVALID;request.mode=external;request.offset=image_base;memcpy(request.data,name,request.length);int rc=sf_send(runtime_ep,&request);if(rc)return rc;long from=sf_recv(runtime_reply,&request,sf_deadline(1000));if(from!=(long)runtime_pid||request.h.request_id!=requests)return from<0?from:SF_INVALID;if(request.status)return request.status;
  if(request.length!=sizeof(SfNativePlan))return SF_BAD_FORMAT;SfNativePlan native;memcpy(&native,request.data,sizeof(native));if(native.entry!=p.entry||native.image_base!=image_base||native.profile!=p.native_profile||native.relocation_offset!=p.relocation_offset||native.relocation_count!=p.relocation_count||native.reserved||native.count>5)return SF_BAD_FORMAT;unsigned j=0;for(unsigned i=0;i<p.count;i++){SfSection*s=&p.sections[i];if(s->type>3)continue;if(j>=native.count)return SF_BAD_FORMAT;SfNativeSegment*t=&native.segments[j++];if(t->rva!=s->rva||t->memory!=s->memory||t->offset!=s->offset||t->bytes!=s->bytes||t->flags!=s->flags||t->reserved)return SF_BAD_FORMAT;}if(j!=native.count)return SF_BAD_FORMAT;
 }
 SfLoadPlan plan={0};plan.size=sizeof(plan);plan.entry=p.entry;plan.grant_manager=reply?reply:native_module?runtime_reply:fs_ep;plan.grant_service=service;plan.service_rights=rights;plan.grant_bundle=native_module;
 plan.grant_device=device;plan.device_rights=device_rights;
 if(arguments)plan.arguments=*arguments;
 SfPackage library;int linked=0;
 if(p.kind==2&&p.import_count){
  r=sf_launch_library_request(&p);if(r)return r;
  r=package_get(SF_LAUNCH_LIBRARY_FILE,&library,&lib_stage,&lib_stage_bytes);if(r)return r;
  r=sf_launch_library_admit(&library);if(r)return r;
  linked=1;
 }
 void*image=stage_grow(&img_stage,&img_stage_bytes,image_capacity(&p,linked?&library:0));
 if(!image)return SF_NO_SPACE;
 r=linked?sf_native_link(&p,&library,image_base,image,img_stage_bytes,&plan):sf_native_image(&p,image_base,image,img_stage_bytes,&plan);if(r)return r;
 long spawned=sf_sys(SYS_SPAWN,(uint64_t)&plan,0,0);
 stage_release();
 return spawned;
}
int spawn_package_policy(const char*name,uint32_t service,uint32_t rights,uint32_t device,uint32_t device_rights,int directory,const SfArguments*arguments,uint32_t reply,uint16_t expected_kind){
 if(loader_depth)return SF_BUSY;
 uint64_t load;int admitted=sf_persist_load_begin(&load);if(admitted)return admitted;
 loader_depth++;
 int r=spawn_package_policy_inner(name,service,rights,device,device_rights,directory,arguments,reply,expected_kind);
 loader_depth--;int released=sf_persist_load_end(load);return r?r:released;
}
int spawn_package_device(const char*name,uint32_t service,uint32_t rights,uint32_t device,uint32_t device_rights){return spawn_package_policy(name,service,rights,device,device_rights,0,0,0,1);}
int spawn_storage_package(const char*name,uint32_t service,uint32_t rights,uint32_t device,uint32_t device_rights,uint32_t reply){return spawn_package_policy(name,service,rights,device,device_rights,0,0,reply,1);}
int spawn_package(const char*name,uint32_t service,uint32_t rights){return spawn_package_device(name,service,rights,0,0);}
static void native_forget(void){
 if(runtime_pid)sf_sys(SYS_KILL,runtime_pid,SF_DEVICE_GONE,0);
 if(runtime_ep)sf_sys(SYS_CAP_REVOKE,runtime_ep,0,0);if(runtime_reply)sf_sys(SYS_CAP_REVOKE,runtime_reply,0,0);
 runtime_pid=runtime_ep=runtime_reply=0;
}
int native_start_service(void){
 unsigned state=manager.modules[runtime_slot].state;if(state!=MOD_VERIFIED&&state!=MOD_STOPPED)return SF_INVALID;
 if(runtime_pid||runtime_ep||runtime_reply)return SF_BUSY;
 int r=sfmod_start(&manager,runtime_slot);if(r)return r;
 int ep=sf_sys(SYS_EP_CREATE,0,0,0);if(ep<0){r=ep;goto fail;}runtime_reply=ep;
 ep=sf_sys(SYS_EP_CREATE,0,0,0);if(ep<0){r=ep;goto fail;}runtime_ep=ep;
 int pid=spawn_package("sf-native.sfmod",runtime_ep,RIGHT_RECV);if(pid<0){r=pid;goto fail;}runtime_pid=pid;return 0;
fail:native_forget();sfmod_prepare(&manager,runtime_slot);sfmod_stop(&manager,runtime_slot);return r;
}
int native_stop_service(void){
 int prepared=0,r=0;unsigned state=manager.modules[runtime_slot].state;
 if(state==MOD_STOPPED&&!runtime_pid&&!runtime_ep&&!runtime_reply)return 0;
 if(state==MOD_ACTIVE){r=sfmod_prepare(&manager,runtime_slot);if(r)return r;prepared=1;}
 else if(state!=MOD_DRAINING)return SF_INVALID;
 r=sfmod_stop(&manager,runtime_slot);if(r){if(prepared)sfmod_cancel(&manager,runtime_slot);return r;}
 native_forget();native_draining=0;return 0;
}
static int native_ping(void){
 SfMessage m;sf_message(&m,OP_NATIVE_HEALTH,++requests);int r=sf_send(runtime_ep,&m);if(r)return r;
 long from=sf_recv(runtime_reply,&m,sf_deadline(100));
 return from==runtime_pid&&m.h.request_id==requests&&m.h.opcode==OP_NATIVE_HEALTH&&!m.status&&!m.length?0:SF_INVALID;
}
void native_supervise(void){
 uint64_t now=sf_ticks();int failed=0;
 if(native_watch.state==SF_SUP_RUNNING){
  failed=sf_sys(SYS_TASK_STATUS,runtime_pid,0,0)!=SF_TASK_RUNNING;
  if(!failed&&now>=native_health_at){native_health_at=echo_after(now,100);if(native_ping()){failed=1;sf_log("native: health failure\n");}now=sf_ticks();}
  if(failed){
   if(sfmod_prepare(&manager,runtime_slot)){native_watch.state=SF_SUP_BLOCKED;sf_log("native: recovery blocked by prepare\n");return;}
   native_forget();native_draining=1;sf_supervisor_failure(&native_watch,now);
   sf_log(native_watch.state==SF_SUP_BLOCKED?"native: recovery blocked\n":"native: recovery scheduled\n");
  }
 }
 if(native_draining){
  int r=sfmod_stop(&manager,runtime_slot);if(r==SF_DEPENDENCY||r==SF_BUSY)return;
  native_draining=0;if(r){native_watch.state=SF_SUP_BLOCKED;sf_log("native: recovery blocked by cleanup\n");return;}
 }
 if(native_watch.state==SF_SUP_WAITING&&!sf_supervisor_begin(&native_watch,now)){
  int r=native_start_service();now=sf_ticks();
  if(r){sf_supervisor_failure(&native_watch,now);sf_log(native_watch.state==SF_SUP_BLOCKED?"native: recovery blocked\n":"native: recovery retry scheduled\n");}
  else{sf_supervisor_started(&native_watch,now);native_health_at=echo_after(now,100);sf_log("native: recovered\n");}
 }
}
void native_status(void){
 static const char*names[]={"STOPPED","WAITING","STARTING","RUNNING","BLOCKED"};uint64_t now=sf_ticks();
 sf_log("native: state=");sf_log(native_watch.state<5?names[native_watch.state]:"UNKNOWN");sf_log(" attempts=");sf_number(native_watch.attempts);
 sf_log(native_watch.state==SF_SUP_RUNNING&&now>=native_watch.running_since&&now-native_watch.running_since>=native_watch.stable_ticks?" stable=1":" stable=0");
 sf_log(" leases=");sf_number(manager.modules[runtime_slot].resources[RES_LEASE]);sf_log(manager.modules[runtime_slot].state==MOD_DRAINING?" draining=1\n":" draining=0\n");
}
int launch_app_root_mode(const char*name,const char*root,const SfArguments*arguments,int mode){
 if(!strcmp(name,"installed"))name="/installed.sfk";
 if(root&&!mode)return SF_INVALID;if(!root)mode=0;
 int slot=-1;for(unsigned i=0;i<SF_MAX_TASKS;i++)if(!children[i].pid){slot=i;break;}if(slot<0)return SF_NO_SPACE;
 uint32_t uid,gid,owner;int ir=session_identity(&uid,&gid,&owner);if(ir)return ir;
 /* 根句柄先按调用方选择获得权限位：普通 run 只读，runw 才携带写授权。 */
 if(mode&&(mode&~(OPEN_READ|OPEN_WRITE)))return SF_INVALID;
 int directory=root?sf_ns_open_as(ns,owner,"/",root,(unsigned)mode|OPEN_DIRECTORY,uid,gid):0;if(directory<0)return directory;
 int ep=0,r=sfmod_acquire(&manager,runtime_slot,RES_LEASE);if(r)goto fail_root;
 ep=sf_sys(SYS_EP_CREATE,0,0,0);if(ep<0){r=ep;goto fail_lease;}
 int pid=spawn_package_policy(name,ep,RIGHT_RECV,0,0,mode,arguments,0,2);if(pid<0){r=pid;goto fail_lease;}
 if(directory){r=sf_ns_handoff(ns,owner,directory,(uint32_t)pid);if(r){sf_sys(SYS_KILL,pid,r,0);goto fail_lease;}}
 children[slot]=(Child){pid,ep,directory,1,uid,gid,{0,0}};return pid;
fail_lease:if(ep>0)sf_sys(SYS_CAP_REVOKE,ep,0,0);sfmod_release(&manager,runtime_slot,RES_LEASE);
fail_root:if(directory)sf_ns_close(ns,owner,directory);return r;
}
int launch_app_root_args(const char*name,const char*root,const SfArguments*arguments){
 return launch_app_root_mode(name,root,arguments,root?OPEN_READ:0);
}
int launch_app_root(const char*name,const char*root){return launch_app_root_args(name,root,0);}
int launch_app(const char*name){return launch_app_root(name,0);}
void app_reap(uint32_t pid){Child*c=child(pid);if(!c)return;sf_ns_reap(ns,pid);sf_sys(SYS_CAP_REVOKE,c->reply,0,0);if(c->lease)sfmod_release(&manager,runtime_slot,RES_LEASE);memset(c,0,sizeof(*c));}
int wait_app_for(uint32_t pid,uint64_t limit){uint64_t end=sf_ticks()+limit;for(;;){long status=sf_sys(SYS_TASK_STATUS,pid,0,0);if(status!=SF_TASK_RUNNING){app_reap(pid);return status;}if(sf_ticks()>end){sf_sys(SYS_KILL,pid,SF_TIMEOUT,0);app_reap(pid);return SF_TIMEOUT;}serve_once(10);sf_yield();}}
int wait_app(uint32_t pid){return wait_app_for(pid,300);}
int installed_preflight(const char*root){
#ifndef SF_READFS_FILE_MAX
#define SF_READFS_FILE_MAX SF_FAT_STORE_FILE_BYTES
#endif
 unsigned state=manager.modules[runtime_slot].state;
 if(state==MOD_QUIESCING||state==MOD_DRAINING)return SF_DRAINING;
 if(state!=MOD_ACTIVE)return SF_STALE_HANDLE;
 if(!runtime_pid||!runtime_ep||!runtime_reply||sf_sys(SYS_TASK_STATUS,runtime_pid,0,0)!=SF_TASK_RUNNING)return SF_DEVICE_GONE;
 if(root){
  uint8_t*snapshot=sf_storage_scratch();long n=sf_persist_preview(snapshot,SF_READFS_FILE_MAX);SfPackage p;
  /* Only a valid package's unsupported invocation is rejected here. A bad
   * package still enters the existing trial/load/rollback path below. */
  if(n>=0&&!sf_package_open_trusted(&p,snapshot,n,&sf_trust_store)&&p.kind==2&&sf_manifest_capability(&p,"namespace.read")==0)return SF_DENIED;
 }
 return 0;
}
/* 追加兼容代码段与数据页：代码段紧接 Linux 映像，数据页固定在其后一页。
 * 数据页首两个 qword 由调用方写入（入口绝对地址、或探针参数）；blob 的
 * 数据段偏移由构建期从链接结果读出，S2 stub 使用 0x1000，S3 翻译器使用 0x10000。 */
int linux_compat_append(SfLoadPlan*plan,const uint8_t*blob,uint64_t text_bytes,
                               uint64_t data_offset,uint64_t data0,uint64_t data1){
 uint64_t span=0;
 for(unsigned i=0;i<plan->count;i++){uint64_t end=plan->segments[i].rva+plan->segments[i].bytes;if(end>span)span=end;}
 uint64_t code=(span+SF_PAGE-1)&~(SF_PAGE-1);
 if(plan->count+2>16||code+data_offset+SF_PAGE>SF_IMAGE_MAX)return SF_NO_SPACE;
 memcpy(lx_data,blob+data_offset,SF_PAGE);
 uint64_t*words=(uint64_t*)lx_data;words[0]=data0;words[1]=data1;
 plan->segments[plan->count++]=(SfLoadSegment){code,text_bytes,(uint64_t)blob,5,0};
 plan->segments[plan->count++]=(SfLoadSegment){code+data_offset,SF_PAGE,(uint64_t)lx_data,3,0};
 plan->entry=code;
 return SF_OK;
}
int linux_compat_spawn(const uint8_t*blob,uint64_t text_bytes,int mode,uint64_t foreign,
                              const uint8_t*image,size_t image_bytes,const char*label){
 SfLoadPlan plan={0};SfLinuxInfo info={0};int r=0;
 if(image_bytes){
  void*staging=stage_grow(&lx_stage,&lx_stage_bytes,SF_IMAGE_MAX);
  if(!staging)return SF_NO_SPACE;
  r=sf_linux_elf_load(image,image_bytes,SF_PIE_MIN,staging,SF_IMAGE_MAX,&plan,&info,
                      SF_LINUX_FLAG_REWRITE_SYSCALLS);
 }
 /* 无 ELF 的探针计划只含追加段，必须自行给出合法映像基址与计划尺寸。 */
 if(!r&&!image_bytes){plan.size=sizeof(plan);plan.image_base=SF_PIE_MIN;}
 /* mode<0 表示 hello 启动 stub：数据页写入映像入口的绝对地址。 */
 if(!r)r=linux_compat_append(&plan,blob,text_bytes,SF_PAGE,
                             mode<0?SF_PIE_MIN+info.entry_rva:(uint64_t)mode,foreign);
 if(r){sf_log(label);sf_log(": load failed code=");sf_number(-r);sf_log("\n");return r;}
 long pid=sf_sys(SYS_SPAWN,(uint64_t)&plan,0,0);
 if(pid<0){sf_log(label);sf_log(": spawn failed code=");sf_number(-pid);sf_log("\n");}
 return (int)pid;
}
/* S3：Linux 静态 PIE 工具。文件 RPC 需要 (fs_ep SEND, 私有 reply RECV) 两个能力，
 * 因此为每次运行创建独立端点，子进程退出后撤销 init 侧句柄。 */
int linux_compat_spawn_tool(const uint8_t*image,size_t image_bytes,const char*label){
 if(!image_bytes)return SF_BAD_FORMAT;
 int slot=-1;for(unsigned i=0;i<SF_MAX_TASKS;i++)if(!children[i].pid){slot=i;break;}
 if(slot<0)return SF_NO_SPACE;
 uint32_t uid,gid,owner;int ir=session_identity(&uid,&gid,&owner);if(ir)return ir;
 /* 工具以只读磁盘为根：文件 RPC 与普通应用使用同一份命名空间策略。 */
 int directory=sf_ns_open_as(ns,owner,"/","/disk",OPEN_READ|OPEN_DIRECTORY,uid,gid);
 if(directory<0)return directory;
 SfLoadPlan plan={0};SfLinuxInfo info={0};
 void*staging=stage_grow(&lx_stage,&lx_stage_bytes,SF_IMAGE_MAX);
 if(!staging){sf_ns_close(ns,owner,directory);return SF_NO_SPACE;}
 int r=sf_linux_elf_load(image,image_bytes,SF_PIE_MIN,staging,SF_IMAGE_MAX,&plan,&info,
                         SF_LINUX_FLAG_REWRITE_SYSCALLS);
 long pid=0,ep=0;
 if(!r){
  ep=sf_sys(SYS_EP_CREATE,0,0,0);
  if(ep<0)r=(int)ep;
 }
 if(!r){
  plan.grant_manager=fs_ep;
  plan.grant_service=(uint32_t)ep;
  plan.service_rights=RIGHT_RECV;
  r=linux_compat_append(&plan,__sf_linux_translator_start,SF_LINUX_TRANSLATOR_TEXT_BYTES,
                        SF_LINUX_TRANSLATOR_DATA_OFFSET,SF_PIE_MIN+info.entry_rva,0);
 }
 if(!r){
  pid=sf_sys(SYS_SPAWN,(uint64_t)&plan,0,0);
  if(pid<0)r=(int)pid;
 }
 if(!r)r=sf_ns_handoff(ns,owner,directory,(uint32_t)pid);
 if(r){
  if(pid>0)sf_sys(SYS_KILL,pid,r,0);
  if(ep>0)sf_sys(SYS_CAP_REVOKE,(uint64_t)ep,0,0);
  sf_ns_close(ns,owner,directory);
  sf_log(label);sf_log(": linux load failed code=");sf_number(-r);sf_log("\n");
  return r;
 }
 /* wait_app_for 退出时经 app_reap 撤销回复端点并释放命名空间引用。 */
 children[slot]=(Child){(uint32_t)pid,(uint32_t)ep,directory,0,uid,gid,{0,0}};
 return (int)pid;
}
/* S5：多对象动态装载。装载期完成重定位、不运行 ld.so；musl 已编译为 int 0x80，
 * 因此无需 SF_LINUX_FLAG_REWRITE_SYSCALLS。 */
void linux_dynamic_objects(SfLinuxObject*objs){
 objs[0]=(SfLinuxObject){"hello",__sf_linux_musl_hello_start,
   (size_t)(__sf_linux_musl_hello_end-__sf_linux_musl_hello_start),sf_linux_musl_hello_digest};
 objs[1]=(SfLinuxObject){"libc.so",__sf_linux_musl_libc_start,
   (size_t)(__sf_linux_musl_libc_end-__sf_linux_musl_libc_start),sf_linux_musl_libc_digest};
 objs[2]=(SfLinuxObject){"libm.so",__sf_linux_musl_libm_start,
   (size_t)(__sf_linux_musl_libm_end-__sf_linux_musl_libm_start),sf_linux_musl_libm_digest};
}
int linux_dynamic_load(SfLinuxObject*objs,unsigned count,SfLoadPlan*plan,SfLinuxInfo*info){
 void*staging=stage_grow(&lx_stage,&lx_stage_bytes,SF_IMAGE_MAX);
 if(!staging)return SF_NO_SPACE;
 return sf_linux_image_load(objs,count,SF_PIE_MIN,staging,SF_IMAGE_MAX,plan,info,0);
}
/* 以 S3 工具相同的命名空间与端点授权启动已装载计划，并等待退出。翻译器
 * 的 io_init 要求有效的 manager/service，console 写又经文件 RPC 回到 init，
 * 因此必须创建回复端点、授权 fs_ep、登记子进程供 serve_once 转发。 */
int linux_compat_run_plan(SfLoadPlan*plan,uint64_t entry_abs,const char*label,int expected){
 int slot=-1;for(unsigned i=0;i<SF_MAX_TASKS;i++)if(!children[i].pid){slot=i;break;}
 if(slot<0)return SF_NO_SPACE;
 uint32_t uid,gid,owner;int ir=session_identity(&uid,&gid,&owner);if(ir)return ir;
 int directory=sf_ns_open_as(ns,owner,"/","/disk",OPEN_READ|OPEN_DIRECTORY,uid,gid);
 if(directory<0)return directory;
 long ep=sf_sys(SYS_EP_CREATE,0,0,0);int r=0;
 if(ep<0)r=(int)ep;
 if(!r){
  plan->grant_manager=fs_ep;plan->grant_service=(uint32_t)ep;plan->service_rights=RIGHT_RECV;
  r=linux_compat_append(plan,__sf_linux_translator_start,SF_LINUX_TRANSLATOR_TEXT_BYTES,
                        SF_LINUX_TRANSLATOR_DATA_OFFSET,entry_abs,0);
 }
 long pid=0;
 if(!r){pid=sf_sys(SYS_SPAWN,(uint64_t)plan,0,0);if(pid<0)r=(int)pid;}
 if(!r)r=sf_ns_handoff(ns,owner,directory,(uint32_t)pid);
 if(r){
  if(pid>0)sf_sys(SYS_KILL,pid,r,0);
  if(ep>0)sf_sys(SYS_CAP_REVOKE,(uint64_t)ep,0,0);
  sf_ns_close(ns,owner,directory);
  sf_log(label);sf_log(": launch failed code=");sf_number(-r);sf_log("\n");
  return r;
 }
 children[slot]=(Child){(uint32_t)pid,(uint32_t)ep,directory,0,uid,gid,{0,0}};
 int status=wait_app((int)pid);
 sf_assert(status==expected,label);
 return status;
}
