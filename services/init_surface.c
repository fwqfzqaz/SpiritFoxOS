/* sf-init：guit 会话与客户端 surface 的 Root 侧代理。
 * 应用创建像素 SHM 后向 manager(=fs_ep) 发 OP_SURFACE_ATTACH；Root 校验清单
 * 声明、会话 pid 与尺寸/格式，把像素 SHM 代授给 sf-wm、把输入环授予应用，
 * 并回复输入环 id 与会话内唯一的 present 能力。内核不解析像素。 */
#include "init_internal.h"
#include "surface.h"

static uint32_t surface_app;
static uint32_t surface_present_cap;
static uint32_t input_ring_id,input_ring_bytes;
static SfInputRing*input_ring;
static int surface_forwarded;

uint32_t surface_session_pid(void){return surface_app;}

/* 清单必须显式声明 gui.surface；仅接受 kind=2 的原生应用。 */
static int guit_manifest(const char*name){
 SfPackage p;
 int r=package_get(name,&p,&pkg_stage,&pkg_stage_bytes);
 if(r)return r;
 if(p.kind!=2)return SF_DENIED;
 return sf_manifest_capability(&p,"gui.surface")==1?0:SF_DENIED;
}

int surface_session_begin(uint32_t app_pid){
 if(!app_pid||surface_app)return SF_BUSY;
 int r=sf_input_ring_create(&input_ring_id,&input_ring,&input_ring_bytes);
 if(r)return r;
 surface_app=app_pid;surface_forwarded=0;
 return 0;
}

static int surface_reply(Child*c,uint32_t request,const SfSurfaceReply*reply,uint64_t cap,int status){
 SfMessage m;sf_message(&m,OP_SURFACE_ATTACH,request);
 m.status=status;m.length=reply?sizeof(*reply):0;
 if(reply&&!status)memcpy(m.data,reply,m.length);
 int r=cap?sf_send_cap(c->reply,&m,cap):sf_send(c->reply,&m);
 return r?r:status;
}

static int surface_fail(Child*c,uint32_t request,const char*what,int code){
 sf_log("GUIT: attach ");sf_log(what);sf_log(" code=");
 sf_number(code<0?-code:code);sf_log("\n");
 return surface_reply(c,request,0,0,code);
}

/* wm 只在 attach 时拿到像素 SHM；present 直接由应用发到派生能力。 */
int surface_attach(Child*c,uint32_t sender,SfMessage*m){
 SfSurfaceInfo info;
 if(!c)return SF_INVALID;
 if(m->length<sizeof(info))return surface_fail(c,m->h.request_id,"short",SF_BAD_FORMAT);
 memcpy(&info,m->data,sizeof(info));
 if(!surface_app||sender!=surface_app||surface_forwarded)return surface_fail(c,m->h.request_id,"denied",SF_DENIED);
 if(!wm_pid||sf_sys(SYS_TASK_STATUS,wm_pid,0,0)!=SF_TASK_RUNNING)return surface_fail(c,m->h.request_id,"no wm",SF_NOT_FOUND);
 int status=sf_surface_validate(&info,SF_SHM_SLOT_BYTES);
 if(status)return surface_fail(c,m->h.request_id,"format",status);
 /* 代授由内核 SHM 机制承担；像素内容对 Root 不可见。 */
 status=(int)sf_shm_grant(info.shm_id,wm_pid);
 if(status)return surface_fail(c,m->h.request_id,"grant pixel",status);
 status=(int)sf_shm_grant(input_ring_id,sender);
 if(status)return surface_fail(c,m->h.request_id,"grant ring",status);
 SfMessage fwd;sf_message(&fwd,OP_SURFACE_ATTACH,++requests);
 fwd.offset=sender;fwd.mode=info.shm_id;fwd.length=sizeof(info);
 memcpy(fwd.data,&info,sizeof(info));
 status=(int)sf_send(wm_ep,&fwd);
 if(status)return surface_fail(c,m->h.request_id,"forward",status);
 /* 即使后续派生或回包失败，WM 也可能已经绑定窗口。 */
 surface_forwarded=1;
 long cap=sf_cap_derive(wm_ep,RIGHT_SEND|RIGHT_DELEGATE);
 if(cap<0)return surface_fail(c,m->h.request_id,"derive",(int)cap);
 SfSurfaceReply reply={sizeof(reply),SF_SURFACE_VERSION,1,input_ring_id,input_ring_bytes,0};
 status=surface_reply(c,m->h.request_id,&reply,(uint64_t)cap,0);
 if(status){sf_cap_close((uint64_t)cap);sf_log("GUIT: attach reply failed\n");return status;}
 /* 保留派生句柄，结束会话时只撤销这条 present 分支。 */
 surface_present_cap=(uint32_t)cap;
 sf_log("GUIT: surface attached shm=");sf_number(info.shm_id);sf_log("\n");
 return 0;
}

/* Root 与应用共享 WM 消息队列。先撤销 present 分支，按序排入
 * DETACH 和 STOP，再等 WM 实际退出。队列满时重试与等待退出
 * 共用与 GUI 相同的 50 tick 预算。 */
static int surface_stop_wm(void){
 if(!wm_pid||!wm_ep)return SF_DEVICE_GONE;
 uint64_t start=sf_ticks();
 if(surface_present_cap){
  int r=(int)sf_cap_revoke_branch(surface_present_cap);
  if(r)return r;
 }
 SfMessage m;
 unsigned op=surface_forwarded?OP_SURFACE_DETACH:OP_WM_STOP;
 sf_message(&m,op,++requests);
 if(surface_forwarded)m.offset=surface_app;
 int stop_sent=0;
 for(;;){
  long status=sf_sys(SYS_TASK_STATUS,wm_pid,0,0);
  if(status!=SF_TASK_RUNNING)return stop_sent?(int)status:SF_DEVICE_GONE;
  if(sf_ticks()-start>=50u)return SF_TIMEOUT;
  if(!stop_sent){
   int r=(int)sf_send(wm_ep,&m);
   if(!r&&m.h.opcode==OP_SURFACE_DETACH){
    sf_message(&m,OP_WM_STOP,++requests);
    continue;
   }
   if(!r)stop_sent=1;
   if(r&&r!=SF_WOULD_BLOCK)return r;
  }
  sf_yield();
 }
}

void surface_session_end(void){
 if(!surface_app)return;
 int status=surface_stop_wm();
 /* 出错时先终止仍在运行的 WM，再回收应用和输入环，
  * 避免 Root 主动销毁仍有读者的共享内存。 */
 gui_cleanup();
 if(sf_sys(SYS_TASK_STATUS,surface_app,0,0)==SF_TASK_RUNNING)sf_sys(SYS_KILL,surface_app,0,0);
 app_reap(surface_app);
 if(input_ring_id)sf_shm_close(input_ring_id);
 input_ring_id=0;input_ring=0;input_ring_bytes=0;
 surface_present_cap=0;surface_app=0;surface_forwarded=0;
 if(status){
  sf_log("GUIT: wm teardown failed code=");sf_number(status<0?-(int64_t)status:status);sf_log("\n");
 }else sf_log("GUIT: stopped\n");
}

/* guit：复用 gui 的 wm 生命周期，但不注册 sf-gui-probe；工作负载获得只读
 * 目录、输入环和 surface 会话。Ctrl-]（串口 0x1d）中止会话。 */
void guit_line(char*line){
 char*words[SF_ARGUMENT_MAX+1];
 int count=sf_arguments_split(line,words,SF_ARGUMENT_MAX+1),status=0;
 SfArguments arguments;
 if(count<2||!words[1][0]){sf_log("guit: usage guit <read-only-dir> <app> [args]\n");return;}
 if(surface_app||(wm_slot>=0&&manager.modules[wm_slot].state==MOD_ACTIVE)){sf_log("guit: busy\n");return;}
 unsigned argc=(unsigned)count-2u;
 if(argc>1)status=sf_arguments_pack(&arguments,(const char*const*)(words+2),argc);
 if(!status)status=guit_manifest(words[1]);
 if(!status){
  uint32_t uid,gid,owner;status=session_identity(&uid,&gid,&owner);
  if(!status){int h=shell_open(words[0],OPEN_READ|OPEN_DIRECTORY);if(h<0)status=h;else sf_ns_close(ns,owner,h);}
 }
 if(status){sf_log("guit: failed code=");sf_number(status<0?-status:status);sf_log("\n");return;}
 int r=gui_start(0);
 if(r){sf_log("guit: unavailable code=");sf_number(r<0?-(int64_t)r:r);sf_log("\n");return;}
 sf_pointer_reset();
 int pid=launch_app_root_mode(words[1],words[0],argc>1?&arguments:0,OPEN_READ);
 if(pid<0){
  gui_cleanup();
  sf_log("guit: launch failed code=");sf_number(pid<0?-pid:pid);sf_log("\n");
  return;
 }
 r=surface_session_begin((uint32_t)pid);
 if(r){
  if(sf_sys(SYS_TASK_STATUS,(uint64_t)pid,0,0)==SF_TASK_RUNNING)sf_sys(SYS_KILL,(uint64_t)pid,0,0);
  app_reap((uint32_t)pid);gui_cleanup();
  sf_log("guit: session failed code=");sf_number(-r);sf_log("\n");
  return;
 }
 sf_log("GUIT: started pid=");sf_number((uint64_t)pid);sf_log("\n");
 long peak_pages=0;unsigned page_probe=0;
 for(;;){
  if(!(page_probe++&63u)){long pages=sf_task_page_limit(pid,0,SF_LIMIT_USED);if(pages>peak_pages)peak_pages=pages;}
  echo_supervise();native_supervise();manager_serve();
  long pointer=sf_pointer_read();
  if(pointer>0){
   long latest=pointer;
   for(unsigned i=0;i<64;i++){
    long next=sf_pointer_read();
    if(next<=0)break;
    latest=next;
   }
   SfMessage p;sf_message(&p,OP_WM_POINTER,0);p.handle=(uint64_t)latest;
   if(sf_send(wm_ep,&p)){sf_log("GUIT: wm exited\n");break;}
  }
  SfInputEvent event;
  int input=sf_input_next(&event);
  if(input==SF_OK){
   if(event.type==SF_INPUT_EVENT_TEXT&&event.code==0x1d)break;
   if(input_ring&&sf_input_push(input_ring,&event)==SF_NO_SPACE)input_ring->dropped++;
   if(event.type==SF_INPUT_EVENT_TEXT&&event.code>=0x20&&event.code<0x7f){
    SfMessage m;sf_message(&m,OP_WM_INPUT,0);m.length=1;m.data[0]=(uint8_t)event.code;
    if(sf_send(wm_ep,&m)){sf_log("GUIT: wm exited\n");break;}
   }
  }else if(input==SF_EVENT_OVERFLOW)sf_log("GUIT: input overflow\n");
  if(sf_sys(SYS_TASK_STATUS,(uint64_t)pid,0,0)!=SF_TASK_RUNNING||
     sf_sys(SYS_TASK_STATUS,wm_pid,0,0)!=SF_TASK_RUNNING)break;
  /* 输入持续到达时也要推进文件 RPC：每轮最多等 1 ms。 */
  serve_once(1);
  sf_yield();
 }
 sf_log("GUIT: app peak pages=");sf_number((uint64_t)peak_pages);sf_log("\n");
 surface_session_end();
}
