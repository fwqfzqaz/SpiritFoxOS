/* sf-init：全局状态、启动顺序与主循环；RPC 编排保留在此单元。 */
#include "init_internal.h"
const SfBootArgs*boot;
uint32_t manager_ep,fs_ep,manager_reply;SfManager manager;SfNamespace*ns;
int runtime_slot,echo_slot;uint32_t runtime_pid,runtime_ep,runtime_reply,echo_pid,echo_ep;
/* 装载与镜像构建使用按需增长的匿名映射区：不再有固定暂存上限。
 * 包数据与镜像计划可能同时存活，故分成两个独立区域惰性扩容。 */
uint64_t pkg_stage,pkg_stage_bytes,lib_stage,lib_stage_bytes,img_stage,img_stage_bytes;
unsigned pie_sequence;
Child children[SF_MAX_TASKS];uint64_t requests;
unsigned namespace_lost,loader_depth;
uint32_t emergency_generation;
/* Identity is user-space policy: the kernel only authenticates the sender pid,
 * so sf-init maps that pid to the session identity that launched it. */
SfConsolePolicy*console_policy;const SfAccountStore*accounts;const SfSessionTable*sessions;
int password_pending;char password_user[SF_ACCOUNT_NAME_MAX+1];char password_buffer[SF_ACCOUNT_PASSWORD_MAX+1];unsigned password_used;
int usb_slot=-1;uint32_t usb_pid;
EchoPeer echo_peers[SF_MAX_TASKS];SfSupervisor echo_watch;uint64_t echo_health_at;SfSupervisor native_watch;uint64_t native_health_at;int native_draining;

/* 外部包体经共享内存交给 sf-native：一页对齐的只读映射，零拷贝。
 * 装载完成后由 spawn_package_policy 关闭；失败路径在下一次装载时回收。 */
long pending_stage=-1;
uint64_t lx_stage,lx_stage_bytes;
uint8_t lx_data[SF_PAGE] __attribute__((aligned(4096)));
int init_persist_ensure(void){
 if(sf_persist_ready())return 0;
 return sf_persist_start(spawn_storage_package);
}
void sf_init_namespace_lost(void){
 namespace_lost=1;for(unsigned i=0;i<SF_MAX_TASKS;i++)children[i].root=0;
}
uint64_t echo_after(uint64_t now,uint64_t delay){return delay>UINT64_MAX-now?UINT64_MAX:now+delay;}
long console_write(const void*p,size_t n){return sf_sys(SYS_LOG,(uint64_t)p,n,0);}
int serve_once(unsigned timeout_ms){
 /* sf-fs owns the disk format layer but never touches virtio-blk; while the
  * init waits for file RPC it also answers the module's block requests. */
 sf_storage_broker(1);
 SfMessage m;long sender=sf_recv(fs_ep,&m,sf_deadline(timeout_ms));if(sender<0)return sender;
 /* RECV has already installed this capability, including for peers outside
  * the application table. A cap_count=0 file handle must never be closed. */
 if(m.h.cap_count==1)sf_cap_close(m.handle);
 Child*c=child(sender);if(!c)return SF_INVALID;
 if(m.h.cap_count){m.h.cap_count=0;m.status=SF_INVALID;m.length=0;return sf_send(c->reply,&m);}
 if(m.h.opcode==OP_HELLO)return m.status;
 if(m.h.opcode==OP_SURFACE_ATTACH)return surface_attach(c,(uint32_t)sender,&m);
 if(!sf_ns_client_healthy()||(c->emergency.handle&&m.handle==c->emergency.handle))
  sf_emergency_console(&c->emergency,&emergency_generation,(uint32_t)sender,&m,console_write);
 else sf_file_dispatch_as(ns,sender,&c->root,&m,c->uid,c->gid);
 return sf_send(c->reply,&m);
}
long sf_main(const SfBootArgs*a,size_t size){
 sf_log("[INIT] entered ring 3\n");
 boot=a;if(size!=sizeof(*a)||a->abi_major!=1||!a->bundle)return SF_INVALID;
 if(sf_trust_init(&sf_trust,&sf_trust_store))return SF_INVALID;
 sf_log("[INIT] trust ok\n");
 sf_log("[INIT] sf-init.sfmod in ring 3; services live outside Core 0\n");manager_ep=sf_sys(SYS_EP_CREATE,0,0,0);fs_ep=sf_sys(SYS_EP_CREATE,0,0,0);manager_reply=sf_sys(SYS_EP_CREATE,0,0,0);sf_assert(manager_ep>0&&fs_ep>0&&manager_reply>0,"manager, file service and lifecycle reply channels allocated");
 int init=sfmod_add(&manager,"org.spiritfox.init",0,1);sfmod_start(&manager,init);runtime_slot=sfmod_add(&manager,"org.spiritfox.native",0,0);
 echo_slot=sfmod_add(&manager,"org.spiritfox.echo",0,0);sfmod_start(&manager,echo_slot);echo_ep=sf_sys(SYS_EP_CREATE,0,0,0);echo_pid=spawn_echo("echo.sfmod",echo_ep,RIGHT_RECV);sf_assert((int)echo_pid>0,"verified echo.sfmod staged in private address space");
#if SF_BOOT_SELFTEST
 sf_selftest_lifecycle();
#endif
 sf_storage_init(&manager,sf_ns_default(),spawn_storage_package);sf_assert(!namespace_setup(),"namespace service and volatile tree initialized");identity_setup();
 {int time=time_start();if(!time)sf_log("time: READY\n");else if(time!=SF_NOT_FOUND){sf_log("TIME UNAVAILABLE code=");sf_number(-time);sf_log("\n");}}
#if SF_BOOT_SELFTEST
 sf_selftest_objects();
#endif
 sf_assert(!native_start_service(),"native runtime module active");sf_assert((int)runtime_reply>0,"runtime replies have an isolated endpoint");
#if SF_BOOT_SELFTEST
 sf_selftest_runtime();
#endif
#if SF_BOOT_SELFTEST
 sf_selftest_abi_corpus();
#endif

 int storage=sf_storage_start();if(!storage)for(;;){storage=sf_storage_mount();if(!storage)break;int next=sf_storage_restart_next();if(next){storage=next;break;}storage=0;}
 if(storage){sf_log("STORAGE UNAVAILABLE code=");sf_number(-storage);sf_log("\n");}
 else {
#if SF_BOOT_SELFTEST
  if(sf_storage_disk_readonly())sf_selftest_storage();
#endif
  if(sf_storage_writable()){int r=sf_persist_start(spawn_storage_package);if(r){sf_log("PERSIST SPAWN FAILED code=");sf_number(-r);sf_log("\n");}r=sf_persist_mount(ns);if(r){sf_log("PERSIST UNAVAILABLE code=");sf_number(-r);sf_log("\n");}
   else {pkg_state_load();
#if SF_BOOT_SELFTEST
    sf_selftest_storage_write();
#endif
   }
}
#if SF_BOOT_SELFTEST
  if(sf_storage_disk_readonly())sf_selftest_disk_packages();
#endif
 }
 {int net=net_start();if(!net)sf_log("net: READY\n");else if(net!=SF_NOT_FOUND){sf_log("NET UNAVAILABLE code=");sf_number(-net);sf_log("\n");}}
 {int usb=usb_start();if(!usb)sf_log("usb: READY\n");else if(usb!=SF_NOT_FOUND){sf_log("USB UNAVAILABLE code=");sf_number(-usb);sf_log("\n");}}
 sf_assert(!sf_supervisor_init(&echo_watch,3,25,1000),"echo restart policy configured");sf_supervisor_enable(&echo_watch,sf_ticks(),1);echo_health_at=echo_after(sf_ticks(),100);
 sf_assert(!sf_supervisor_init(&native_watch,3,25,1000),"native restart policy configured");sf_supervisor_enable(&native_watch,sf_ticks(),1);native_health_at=echo_after(sf_ticks(),100);
#if SF_BOOT_SELFTEST
 sf_selftest_linux(storage==0&&sf_storage_disk_readonly());
#endif
 boot_splash();
 sf_log("BOOT TESTS PASSED\nSpiritFoxOS ready. Type help.\n");prompt();char line[192]={0};unsigned used=0;
 for(;;){echo_supervise();native_supervise();manager_serve();long c=console_read_input();
  if(c>=0){
   if(password_pending){
    if(c=='\r'||c=='\n'){char secret[SF_ACCOUNT_PASSWORD_MAX+1];memcpy(secret,password_buffer,password_used);secret[password_used]=0;password_pending=0;memset(password_buffer,0,sizeof(password_buffer));sf_log("\n");login_attempt(password_user,secret);memset(secret,0,sizeof(secret));prompt();}
    else if(c==8||c==127){if(password_used)password_used--;}
    else if(c>=32&&c<127&&password_used<SF_ACCOUNT_PASSWORD_MAX)password_buffer[password_used++]=(char)c;
   }else if(c=='\r'||c=='\n'){sf_log("\n");line[used]=0;command(line);used=0;memset(line,0,sizeof(line));if(!password_pending)prompt();}
   else if(c==8||c==127){if(used){used--;sf_log("\b \b");}}
   else if(c>=32&&c<127&&used+1<sizeof(line)){line[used++]=c;char s[2]={(char)c,0};sf_log(s);}
  }else if(c==SF_EVENT_OVERFLOW){used=0;memset(line,0,sizeof(line));password_pending=0;memset(password_buffer,0,sizeof(password_buffer));sf_log("\nconsole input overflow; line discarded\n");prompt();}
  else{serve_once(10);sf_yield();}
 }
}
