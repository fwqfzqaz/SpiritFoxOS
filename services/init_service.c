/* sf-init：manager、监督、生命周期与命名空间服务。 */
#include "init_internal.h"
/* The bootstrap passes the verified module a private send capability. */
int usb_start(void){
 if(usb_pid)return SF_BUSY;
 uint32_t device=0;
 for(unsigned d=0;d<32&&!device;d++)for(unsigned f=0;f<8;f++){
  uint32_t bdf=d*8+f,cls=(uint32_t)sf_sys(SYS_PCI_READ,bdf,8,0);
  if((cls>>24)==0x0cu&&((cls>>16)&0xffu)==3u&&((cls>>8)&0xffu)==0x30u){device=bdf+1;break;}
 }
 if(!device)return SF_NOT_FOUND;
 if(usb_slot<0){usb_slot=sfmod_add(&manager,"org.spiritfox.usb",0,0);if(usb_slot<0)return usb_slot;}
 int r=sfmod_start(&manager,usb_slot);if(r)return r;
 long input=sf_sys(SYS_EP_CREATE,0,0,0);
 if(input<0){r=(int)input;goto fail;}
 int pid=spawn_package_device("sf-usb.sfmod",(uint32_t)input,RIGHT_SEND,device,SF_DEVICE_MEMORY_BAR0);
 if(pid<0){sf_sys(SYS_CAP_REVOKE,(uint32_t)input,0,0);r=pid;goto fail;}
 usb_pid=(uint32_t)pid;
 sf_usb_input_bind((uint32_t)input,usb_pid);
 sfmod_acquire(&manager,usb_slot,RES_DMA);
 return 0;
fail:
 sfmod_prepare(&manager,usb_slot);sfmod_stop(&manager,usb_slot);
 return r;
}
EchoPeer*echo_peer(uint32_t pid){for(unsigned i=0;i<SF_MAX_TASKS;i++)if(echo_peers[i].pid==pid)return &echo_peers[i];return 0;}
int spawn_echo(const char*name,uint32_t service,uint32_t rights){
 unsigned slot;for(slot=0;slot<SF_MAX_TASKS;slot++)if(!echo_peers[slot].pid)break;if(slot==SF_MAX_TASKS)return SF_NO_SPACE;
 int reply=sf_sys(SYS_EP_CREATE,0,0,0);if(reply<0)return reply;int pid=spawn_package_policy(name,service,rights,0,0,0,0,reply,1);
 if(pid<0){sf_sys(SYS_CAP_REVOKE,reply,0,0);return pid;}echo_peers[slot]=(EchoPeer){pid,service,reply};return pid;
}
void echo_forget(uint32_t pid){EchoPeer*p=echo_peer(pid);if(p){sf_sys(SYS_CAP_REVOKE,p->reply,0,0);memset(p,0,sizeof(*p));}}
int echo_start_service(void){
 int r=sfmod_start(&manager,echo_slot);if(r)return r;int ep=sf_sys(SYS_EP_CREATE,0,0,0);if(ep<0){r=ep;goto fail;}
 int pid=spawn_echo("echo.sfmod",ep,RIGHT_RECV);if(pid<0){r=pid;sf_sys(SYS_CAP_REVOKE,ep,0,0);goto fail;}
 echo_ep=ep;echo_pid=pid;return 0;
fail:sfmod_prepare(&manager,echo_slot);sfmod_stop(&manager,echo_slot);echo_ep=echo_pid=0;return r;
}
int echo_stop_service(void){
 int r=sfmod_prepare(&manager,echo_slot);if(!r)r=sfmod_stop(&manager,echo_slot);if(r){sfmod_cancel(&manager,echo_slot);return r;}
 sf_sys(SYS_KILL,echo_pid,0,0);echo_forget(echo_pid);sf_sys(SYS_CAP_REVOKE,echo_ep,0,0);echo_ep=echo_pid=0;return 0;
}
void echo_supervise(void){
 uint64_t now=sf_ticks();int failed=0;
 if(echo_watch.state==SF_SUP_RUNNING){
  failed=sf_sys(SYS_TASK_STATUS,echo_pid,0,0)!=SF_TASK_RUNNING;
  if(!failed&&now>=echo_health_at){
   echo_health_at=echo_after(now,100);if(echo_request(echo_ep,echo_pid,100)){failed=1;sf_log("echo: health failure\n");}now=sf_ticks();
  }
  if(failed){
   if(echo_stop_service()){echo_watch.state=SF_SUP_BLOCKED;echo_watch.next_tick=0;sf_log("echo: recovery blocked by cleanup\n");return;}
   sf_supervisor_failure(&echo_watch,now);sf_log(echo_watch.state==SF_SUP_BLOCKED?"echo: recovery blocked\n":"echo: recovery scheduled\n");
  }
 }
 if(echo_watch.state==SF_SUP_WAITING&&!sf_supervisor_begin(&echo_watch,now)){
  int r=echo_start_service();now=sf_ticks();
  if(r){sf_supervisor_failure(&echo_watch,now);sf_log(echo_watch.state==SF_SUP_BLOCKED?"echo: recovery blocked\n":"echo: recovery retry scheduled\n");}
  else{sf_supervisor_started(&echo_watch,now);echo_health_at=echo_after(now,100);sf_log("echo: recovered\n");}
 }
}
void echo_status(void){
 static const char*names[]={"STOPPED","WAITING","STARTING","RUNNING","BLOCKED"};uint64_t now=sf_ticks();
 sf_log("echo: state=");sf_log(echo_watch.state<5?names[echo_watch.state]:"UNKNOWN");sf_log(" attempts=");sf_number(echo_watch.attempts);
 sf_log(echo_watch.state==SF_SUP_RUNNING&&now>=echo_watch.running_since&&now-echo_watch.running_since>=echo_watch.stable_ticks?" stable=1\n":" stable=0\n");
}
Child*child(uint32_t pid){for(unsigned i=0;i<SF_MAX_TASKS;i++)if(children[i].pid==pid)return&children[i];return 0;}
int echo_request(uint32_t ep,uint32_t pid,unsigned timeout_ms){if(manager.modules[echo_slot].state!=MOD_ACTIVE)return SF_DRAINING;EchoPeer*p=echo_peer(pid);if(!p||p->service!=ep)return SF_STALE_HANDLE;if(sf_sys(SYS_TASK_STATUS,pid,0,0)!=SF_TASK_RUNNING)return SF_DEVICE_GONE;SfMessage m;sf_message(&m,OP_ECHO,++requests);memcpy(m.data,"ping",4);m.length=4;int r=sf_send(ep,&m);if(r)return r;long from=sf_recv(p->reply,&m,sf_deadline(timeout_ms));return from==pid&&m.h.request_id==requests&&m.h.opcode==OP_ECHO&&!m.status&&m.length==4&&!memcmp(m.data,"ping",4)?0:SF_INVALID;}
int echo_call(uint32_t ep,uint32_t pid){return echo_request(ep,pid,1000);}
int namespace_setup(void){
 ns=sf_ns_default();sf_ns_init(ns,console_write);if(!sf_ns_client_healthy())return SF_DEVICE_GONE;
 sf_ns_console_read_backend(ns,console_read_app);
 const char*dirs[]={"/boot","/system","/modules","/bin","/dev","/proc","/sys","/net","/run","/etc","/home","/var","/tmp"};
 int r;
 for(unsigned i=0;i<sizeof(dirs)/sizeof(*dirs);i++){r=sf_ns_create(ns,dirs[i],NODE_DIR,0);if(r)return r;}
 r=sf_ns_create(ns,"/dev/console",NODE_CONSOLE,0);if(r)return r;
 r=sf_ns_create(ns,"/tmp/notes",NODE_FILE,0);if(r)return r;r=sf_ns_create(ns,"/run/pipe",NODE_PIPE,0);if(r)return r;
 r=sf_ns_assign(ns,"/tmp",0,0,0777);if(r)return r;
 r=sf_ns_assign(ns,"/dev/console",0,0,0666);if(r)return r;r=sf_ns_assign(ns,"/run/pipe",0,0,0666);if(r)return r;
 int h=sf_ns_open(ns,1,"/","/tmp/notes",3);if(h<0)return h;
 long n=sf_ns_write(ns,1,h,"SpiritFoxOS ramfs\n",18);int closed=sf_ns_close(ns,1,h);if(n!=18)return n<0?(int)n:SF_BAD_FORMAT;if(closed)return closed;
 r=projection_setup();if(r)return r;sf_storage_namespace_bind(ns);
 return sf_ns_client_healthy()?0:SF_DEVICE_GONE;
}
static int identity_namespace(void){
 for(unsigned i=0;i<accounts->count;i++){
  const SfAccount*a=&accounts->accounts[i];char home[SF_ACCOUNT_HOME_MAX+1];
  int r=sf_account_home(a,home,sizeof(home));if(r)return r;
  r=sf_ns_create(ns,home,NODE_DIR,0);if(r)return r;r=sf_ns_assign(ns,home,a->uid,a->gid,0700);if(r)return r;
 }return 0;
}
void identity_setup(void){
 console_policy=sf_console_policy_default();sf_assert(!sf_console_policy_init(console_policy),"embedded account database parses");
 accounts=sf_console_accounts(console_policy);sessions=sf_console_sessions(console_policy);
 const SfAccount*root=0;sf_assert(!sf_account_lookup(accounts,"root",&root)&&root->uid==0&&root->gid==0,"account database contains uid-0 root");
 sf_assert(!identity_namespace(),"account homes are private to their owners");
 sf_assert(sf_session_is_root(sessions),"console boot session is authenticated root");
}
int namespace_recover(void){
 if(sf_persist_fenced())return SF_DRAINING;
 if(!namespace_lost&&sf_ns_client_healthy())return SF_BUSY;
 if(loader_depth)return SF_BUSY;
 sf_ns_peer_lost();int r=sf_storage_namespace_reset();if(r)return r;
 r=namespace_setup();if(!r)r=identity_namespace();if(!r)r=sf_storage_namespace_restore();
 /* Namespace-only recovery must not replay persist_mount and its interrupted
  * trial rollback. The volume process remains alive with its existing state. */
 if(!r&&sf_storage_writable()&&sf_persist_ready())r=sf_persist_reproject(ns);
 if(r){sf_ns_peer_lost();return r;}
 namespace_lost=0;return 0;
}
void namespace_status(void){
 sf_log("namespace: ");sf_log(sf_ns_client_healthy()?"ACTIVE pid=":"UNAVAILABLE pid=");sf_number(sf_storage_namespace_pid());sf_log("\n");
}
/* 生命周期 RPC 走独立的管理端点：应用没有该端点，回复也落在独立端点。
 * 这里用根身份自调用，验证真实的 IPC、身份检查和状态机返回值。 */
void manager_serve(void){
 SfMessage m;long from=sf_recv(manager_ep,&m,sf_deadline(0));if(from<0)return;
 if(sf_lifecycle_dispatch(&manager,(uint32_t)from,1,&m))m.status=SF_INVALID;
 sf_send(manager_reply,&m);
}
