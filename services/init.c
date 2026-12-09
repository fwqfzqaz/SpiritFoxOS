#include "libsf.h"
#include "namespace_frontend.h"
#include "namespace_protocol.h"
#include "package.h"
#include "manager.h"
#include "supervisor.h"
#include "namespace.h"
#include "storage.h"
#include "persistence.h"
#include "trust.h"
#include "arguments.h"
#include "native_image.h"
#include "persist_candidate.h"
#include "storage_reply.h"
#include "persist_verify.h"
#include "persist_snapshot.h"
#include "file_rpc.h"
#include "lifecycle_rpc.h"
#include "net.h"
#include "accounts.h"
#include "session.h"
#include "console_policy.h"
#include "pointer_input.h"
#include "usb_input.h"
#include "launch_policy.h"
#include "linux_image.h"
#include "linux_blobs.h"
#include "txn.h"
#include "emergency_console.h"
/* 启动自检（生命周期、对象、运行时、存储、磁盘包、Linux 兼容）属于测试构建
 * 的覆盖手段，不进入产品启动路径。测试构建由 tools/test.py 打开。 */
#ifndef SF_BOOT_SELFTEST
#define SF_BOOT_SELFTEST 1
#endif
static const SfBootArgs*boot;
static uint32_t manager_ep,fs_ep,manager_reply;static SfManager manager;static SfNamespace*ns;
static int runtime_slot,echo_slot;static uint32_t runtime_pid,runtime_ep,runtime_reply,echo_pid,echo_ep;
/* 装载与镜像构建使用按需增长的匿名映射区：不再有固定暂存上限。
 * 包数据与镜像计划可能同时存活，故分成两个独立区域惰性扩容。 */
static uint64_t pkg_stage,pkg_stage_bytes,lib_stage,lib_stage_bytes,img_stage,img_stage_bytes;
static uint8_t tiny_image[4096] __attribute__((aligned(4096)));
static void *stage_grow(uint64_t*base,uint64_t*have,uint64_t need){
 uint64_t want=(need+4095)&~4095ull;if(!want)want=4096;
 if(want<=*have)return(void*)*base;
 if(*base)sf_munmap(*base,*have);
 long a=sf_mmap(0,want);
 if(a<0){*base=0;*have=0;return 0;}
 *base=(uint64_t)a;*have=want;return(void*)a;
}
static uint64_t image_capacity(const SfPackage*p,const SfPackage*lib){
 uint64_t n=0;
 for(unsigned i=0;i<p->count;i++){const SfSection*s=&p->sections[i];if(s->type>3)continue;n+=(s->memory+4095)&~4095ull;}
 if(lib)for(unsigned i=0;i<lib->count;i++){const SfSection*s=&lib->sections[i];if(s->type>3)continue;n+=(s->memory+4095)&~4095ull;}
 return n;
}
static unsigned pie_sequence;
typedef struct {uint32_t pid,reply,root;int lease;uint32_t uid,gid;SfEmergencyConsole emergency;} Child;
static Child children[SF_MAX_TASKS];static uint64_t requests;
static unsigned namespace_lost,loader_depth;
static uint32_t emergency_generation;
void sf_init_namespace_lost(void){
 namespace_lost=1;for(unsigned i=0;i<SF_MAX_TASKS;i++)children[i].root=0;
}
/* Identity is user-space policy: the kernel only authenticates the sender pid,
 * so sf-init maps that pid to the session identity that launched it. */
static SfConsolePolicy*console_policy;static const SfAccountStore*accounts;static const SfSessionTable*sessions;
static int password_pending;static char password_user[SF_ACCOUNT_NAME_MAX+1];static char password_buffer[SF_ACCOUNT_PASSWORD_MAX+1];static unsigned password_used;
typedef struct {uint32_t pid,service,reply;} EchoPeer;
static int net_slot=-1;static uint32_t net_pid,net_ep,net_reply;static int net_ready,net_dhcp;static SfNetInfo net_info;
static int usb_slot=-1;static uint32_t usb_pid;
/* 图形合成器：单实例、无特权模块，framebuffer 由 PID1 显式授权。
 * probe 用于演示应用注册：持有 WM service 端点发送权即可登记目录。 */
static int wm_slot=-1;static uint32_t wm_pid,wm_ep,probe_pid;
static EchoPeer echo_peers[SF_MAX_TASKS];static SfSupervisor echo_watch;static uint64_t echo_health_at;static SfSupervisor native_watch;static uint64_t native_health_at;static int native_draining;
static int echo_request(uint32_t,uint32_t,unsigned);
static uint64_t echo_after(uint64_t now,uint64_t delay){return delay>UINT64_MAX-now?UINT64_MAX:now+delay;}
static long console_write(const void*p,size_t n){return sf_sys(SYS_LOG,(uint64_t)p,n,0);}
static int package_get(const char*name,SfPackage*p,uint64_t*base,uint64_t*have){
 if(sf_persist_fenced())return SF_DRAINING;
 int secure=sf_persist_security_error();if(secure)return secure;
 const uint8_t*d;uint64_t n;
 if(name[0]=='/'){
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
/* 外部包体经共享内存交给 sf-native：一页对齐的只读映射，零拷贝。
 * 装载完成后由 spawn_package_policy 关闭；失败路径在下一次装载时回收。 */
static long pending_stage=-1;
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
static int spawn_package_policy(const char*name,uint32_t service,uint32_t rights,uint32_t device,uint32_t device_rights,int directory,const SfArguments*arguments,uint32_t reply,uint16_t expected_kind){
 if(loader_depth)return SF_BUSY;
 uint64_t load;int admitted=sf_persist_load_begin(&load);if(admitted)return admitted;
 loader_depth++;
 int r=spawn_package_policy_inner(name,service,rights,device,device_rights,directory,arguments,reply,expected_kind);
 loader_depth--;int released=sf_persist_load_end(load);return r?r:released;
}
static int spawn_package_device(const char*name,uint32_t service,uint32_t rights,uint32_t device,uint32_t device_rights){return spawn_package_policy(name,service,rights,device,device_rights,0,0,0,1);}
static int spawn_storage_package(const char*name,uint32_t service,uint32_t rights,uint32_t device,uint32_t device_rights,uint32_t reply){return spawn_package_policy(name,service,rights,device,device_rights,0,0,reply,1);}
static int spawn_package(const char*name,uint32_t service,uint32_t rights){return spawn_package_device(name,service,rights,0,0);}
static int net_call(SfMessage*m){
 if(!net_pid||sf_sys(SYS_TASK_STATUS,net_pid,0,0)!=SF_TASK_RUNNING)return SF_DEVICE_GONE;
 /* The driver returns the request header with its reply. Both directions
  * need the longer benchmark deadline so IPC accepts a completed result. */
 uint64_t bench_deadline=0;
 if(m->h.opcode==OP_NET_BENCH||m->h.opcode==OP_NET_RXBENCH)
  m->h.deadline_ns=bench_deadline=sf_deadline(30000);
 uint64_t id=++requests;m->h.request_id=id;int r=sf_send(net_ep,m);if(r)return r;
 long from=sf_recv(net_reply,m,bench_deadline?bench_deadline:sf_deadline(2000));if(from<0){sf_sys(SYS_KILL,net_pid,SF_DEVICE_GONE,0);return(int)from;}
 if(from!=(long)net_pid||m->h.request_id!=id)return SF_STALE_HANDLE;return(int)m->status;
}
/* Kernel grants up to two devices concurrently, each with its own DMA arena and
 * IOMMU window, so a disk boot and a network boot no longer compete. */
static int net_start(void){
 if(net_pid||net_ep||net_reply)return SF_BUSY;
 uint32_t device=0;for(unsigned d=0;d<32&&!device;d++)for(unsigned f=0;f<8;f++){uint32_t bdf=d*8+f;long id=sf_sys(SYS_PCI_READ,bdf,0,0);if(id==0x10001af4u){device=bdf+1;break;}}
 if(!device)return SF_NOT_FOUND;
 if(net_slot<0){net_slot=sfmod_add(&manager,"org.spiritfox.virtio.net",0,0);if(net_slot<0)return net_slot;}
 int r=sfmod_start(&manager,net_slot);if(r)return r;
 net_reply=sf_sys(SYS_EP_CREATE,0,0,0);if((int)net_reply<0){r=(int)net_reply;net_reply=0;goto fail;}
 net_ep=sf_sys(SYS_EP_CREATE,0,0,0);if((int)net_ep<0){r=(int)net_ep;net_ep=0;goto fail;}
 int pid=spawn_storage_package("sf-virtio-net.sfmod",net_ep,RIGHT_RECV,device,0,net_reply);if(pid<0){r=pid;goto fail;}
 net_pid=pid;SfMessage m;sf_message(&m,OP_NET_INFO,0);r=net_call(&m);if(r)goto fail;
 if(m.length!=sizeof(SfNetInfo)){r=SF_BAD_FORMAT;goto fail;}
 SfNetInfo info;memcpy(&info,m.data,sizeof(info));
 if(info.reserved||!info.link||!info.ip||!info.gateway||!info.netmask){r=SF_BAD_FORMAT;goto fail;}
 net_info=info;sf_message(&m,OP_NET_DHCP,0);r=net_call(&m);
 if(r||m.length!=sizeof(SfNetInfo)){r=SF_BAD_FORMAT;goto fail;}
 memcpy(&info,m.data,sizeof(info));net_dhcp=(int)m.mode;sfmod_acquire(&manager,net_slot,RES_DMA);net_ready=1;return 0;
fail:
 if(net_pid)sf_sys(SYS_KILL,net_pid,SF_DEVICE_GONE,0);net_pid=0;
 if(net_ep)sf_sys(SYS_CAP_REVOKE,net_ep,0,0);net_ep=0;
 if(net_reply)sf_sys(SYS_CAP_REVOKE,net_reply,0,0);net_reply=0;
 sfmod_prepare(&manager,net_slot);sfmod_stop(&manager,net_slot);net_ready=0;return r;
}
/* The bootstrap passes the verified module a private send capability. */
static int usb_start(void){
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
static long console_read_input(void){
 long event=sf_sys(SYS_CONSOLE_READ,0,0,0);
 return event==SF_WOULD_BLOCK?sf_usb_keyboard_next():event;
}
static void net_status(void){
 if(!net_ready){sf_log("net: DOWN\n");return;}
 SfMessage m;sf_message(&m,OP_NET_INFO,0);int r=net_call(&m);
 if(r||m.length!=sizeof(SfNetInfo)){sf_log("net: status failed code=");sf_number(r<0?-r:r);sf_log("\n");return;}
 memcpy(&net_info,m.data,sizeof(net_info));
 char mac[18];for(unsigned i=0;i<6;i++){mac[i*3]="0123456789abcdef"[net_info.mac[i]>>4];mac[i*3+1]="0123456789abcdef"[net_info.mac[i]&15];mac[i*3+2]=i==5?0:':';}
 char ip[16],gateway[16],mask[16];sf_net_format_ipv4(net_info.ip,ip);sf_net_format_ipv4(net_info.gateway,gateway);sf_net_format_ipv4(net_info.netmask,mask);
 sf_log("net: mac=");sf_log(mac);sf_log(" ip=");sf_log(ip);sf_log(" gateway=");sf_log(gateway);sf_log(" netmask=");sf_log(mask);
 sf_log(" rx=");sf_number(net_info.rx_frames);sf_log(" tx=");sf_number(net_info.tx_frames);sf_log(" dhcp=");sf_log(net_dhcp==1?"leased":net_dhcp==2?"static":"none");
 sf_log(" irq=");sf_number(m.mode);sf_log(net_info.link?" link=up\n":" link=down\n");
}
/* 主动续租：mode=1 触发 DISCOVER/REQUEST 流程，返回新租约或静态回退。 */
static void net_dhcp_line(void){
 if(!net_ready){sf_log("dhcp: net DOWN\n");return;}
 SfMessage m;sf_message(&m,OP_NET_DHCP,1);int r=net_call(&m);
 if(r||m.length!=sizeof(SfNetInfo)){sf_log("dhcp: failed code=");sf_number(r<0?-r:r);sf_log("\n");return;}
 SfNetInfo info;memcpy(&info,m.data,sizeof(info));net_info=info;net_dhcp=(int)m.mode;
 char ip[16],gateway[16],mask[16];sf_net_format_ipv4(info.ip,ip);sf_net_format_ipv4(info.gateway,gateway);sf_net_format_ipv4(info.netmask,mask);
 sf_log(net_dhcp==1?"dhcp: LEASED ip=":"dhcp: STATIC FALLBACK ip=");sf_log(ip);sf_log(" gateway=");sf_log(gateway);sf_log(" netmask=");sf_log(mask);sf_log("\n");
}
static void net_ping_line(char*line){
 uint32_t ip=0;size_t bytes=strlen(line);
 if(bytes>63||sf_net_parse_ipv4(line,&ip)){sf_log("ping: invalid address\n");return;}
 SfMessage m;sf_message(&m,OP_NET_PING,0);memcpy(m.data,line,bytes);m.data[bytes]=0;m.length=bytes+1;int r=net_call(&m);
 if(r){sf_log("ping: failed code=");sf_number(-r);sf_log("\n");return;}
 sf_log("ping: reply from ");sf_log(line);sf_log(" in ");sf_number((uint64_t)m.mode*10);sf_log(" ms\n");
}
static int parse_port(const char*text,uint16_t*out){
 if(!text||!*text)return SF_INVALID;unsigned value=0;
 while(*text){if(*text<'0'||*text>'9')return SF_INVALID;value=value*10u+(unsigned)(*text-'0');if(value>65535u)return SF_INVALID;text++;}
 if(!value)return SF_INVALID;*out=(uint16_t)value;return SF_OK;
}
static int parse_uint(const char*text,unsigned max,unsigned*out){
 if(!text||!*text)return SF_INVALID;unsigned value=0;
 while(*text){if(*text<'0'||*text>'9')return SF_INVALID;value=value*10u+(unsigned)(*text-'0');if(value>max)return SF_INVALID;text++;}
 *out=value;return SF_OK;
}
static char* split_space(char*text){while(*text&&*text!=' ')text++;return *text?text:0;}
/* One in-flight UDP request at a time. Exclude the warmup and console I/O. */
static void net_echo_bench_line(const char*text){
 enum { ROUNDS=128, MAX_TICKS=3000 };
 uint16_t port;
 if(parse_port(text,&port)){sf_log("netechobench: invalid port\n");return;}
 if(!net_ready||!net_info.gateway){sf_log("netechobench: network unavailable\n");return;}

 SfNetPacket sent={.ip=net_info.gateway,.port=port,.bytes=SF_NET_PAYLOAD_MAX};
 uint64_t start=0;
 for(unsigned round=0;round<=ROUNDS;round++){
  if(round==1)start=sf_ticks();
  if(round>1&&sf_ticks()-start>=MAX_TICKS){sf_log("netechobench: timed out\n");return;}
  for(unsigned i=0;i<sizeof(sent.data);i++)sent.data[i]=(uint8_t)(round+i);
  SfMessage message;
  sf_message(&message,OP_NET_UDP,0);
  message.length=sizeof(sent);
  memcpy(message.data,&sent,sizeof(sent));
  int result=net_call(&message);
  if(result||message.length!=sizeof(sent)||memcmp(message.data,&sent,sizeof(sent))){
   sf_log("netechobench: exchange failed\n");return;
  }
 }
 uint64_t ticks=sf_ticks()-start;
 if(!ticks||ticks>MAX_TICKS){sf_log("netechobench: invalid measurement time\n");return;}
 sf_log("UDP ECHO BENCH rounds=");sf_number(ROUNDS);
 sf_log(" payload=");sf_number(sizeof(sent.data));
 sf_log(" ticks=");sf_number(ticks);sf_log("\n");
}
static void net_packet_line(char*line,uint32_t opcode,const char*name){
 char*second=split_space(line);
 if(!second){sf_log(name);sf_log(": expected <ip> <port> <text>\n");return;}
 *second=0;uint32_t ip=0;
 if(sf_net_parse_ipv4(line,&ip)){sf_log(name);sf_log(": invalid address\n");return;}
 char*rest=second+1;while(*rest==' ')rest++;
 char*third=split_space(rest);
 if(!third){sf_log(name);sf_log(": expected <ip> <port> <text>\n");return;}
 *third=0;uint16_t port=0;
 if(parse_port(rest,&port)){sf_log(name);sf_log(": invalid port\n");return;}
 const char*payload=third+1;size_t bytes=strlen(payload);
 if(bytes>SF_NET_PAYLOAD_MAX){sf_log(name);sf_log(": payload too long\n");return;}
 SfNetPacket packet;memset(&packet,0,sizeof(packet));packet.ip=ip;packet.port=port;packet.bytes=(uint16_t)bytes;
 memcpy(packet.data,payload,bytes);
 SfMessage m;sf_message(&m,opcode,0);m.length=sizeof(packet);memcpy(m.data,&packet,sizeof(packet));
 int r=net_call(&m);
 if(r||m.length!=sizeof(packet)){sf_log(name);sf_log(": failed code=");sf_number(r<0?-r:r);sf_log("\n");return;}
 memcpy(&packet,m.data,sizeof(packet));
 if(packet.bytes>SF_NET_PAYLOAD_MAX){sf_log(name);sf_log(": bad reply\n");return;}
 char from[16];sf_net_format_ipv4(packet.ip,from);char text[SF_NET_PAYLOAD_MAX+1];
 memcpy(text,packet.data,packet.bytes);text[packet.bytes]=0;
 sf_log(name);sf_log(": reply from ");sf_log(from);sf_log(":");sf_number(packet.port);sf_log(" \"");sf_log(text);sf_log("\" in ");sf_number((uint64_t)m.mode*10);sf_log(" ms\n");
}
/* U0 网络吞吐：无应答发送固定长度 UDP 数据报，宿主 sink 统计到达字节。
 * 用法：netbench <ip> <port> [count=2000] [bytes=200]。tick 为 10 ms，
 * 结果同时给出 guest 侧发送窗口与按 payload 计算的 KiB/s。 */
static void net_bench_line(char*line){
 if(!net_ready){sf_log("netbench: net DOWN\n");return;}
 char*second=split_space(line);
 if(!second){sf_log("netbench: expected <ip> <port> [count] [bytes]\n");return;}
 *second=0;uint32_t ip=0;
 if(sf_net_parse_ipv4(line,&ip)){sf_log("netbench: invalid address\n");return;}
 char*rest=second+1;while(*rest==' ')rest++;
 char*third=split_space(rest);
 if(!third){sf_log("netbench: expected <ip> <port> [count] [bytes]\n");return;}
 *third=0;uint16_t port=0;
 if(parse_port(rest,&port)){sf_log("netbench: invalid port\n");return;}
 unsigned count=2000,bytes=200;
 char*count_text=third+1;while(*count_text==' ')count_text++;
 if(*count_text){
  char*fourth=split_space(count_text);
  if(fourth)*fourth=0;
  if(parse_uint(count_text,SF_NET_BENCH_MAX,&count)||!count){sf_log("netbench: invalid count\n");return;}
  if(fourth){
   const char*bytes_text=fourth+1;while(*bytes_text==' ')bytes_text++;
   if(parse_uint(bytes_text,SF_NET_PAYLOAD_MAX,&bytes)||bytes<4){sf_log("netbench: invalid bytes\n");return;}
  }
 }
 SfNetBenchRequest req;memset(&req,0,sizeof(req));
 req.ip=ip;req.port=port;req.bytes=(uint16_t)bytes;req.count=count;
 SfMessage m;sf_message(&m,OP_NET_BENCH,0);m.length=sizeof(req);memcpy(m.data,&req,sizeof(req));
 int r=net_call(&m);
 if(r||m.length!=sizeof(SfNetBenchResult)){sf_log("netbench: failed code=");sf_number(r<0?-r:r);sf_log("\n");return;}
 SfNetBenchResult res;memcpy(&res,m.data,sizeof(res));
 if(res.datagrams!=count||res.payload_bytes!=(uint32_t)bytes*count){sf_log("netbench: bad reply\n");return;}
 char ip_text[16];sf_net_format_ipv4(ip,ip_text);
 sf_log("NET BENCH peer=");sf_log(ip_text);sf_log(":");sf_number(port);
 sf_log(" datagrams=");sf_number(res.datagrams);
 sf_log(" payload_bytes=");sf_number(res.payload_bytes);
 sf_log(" ticks=");sf_number(res.ticks);
 sf_log(" tx=");sf_number(res.tx_frames);
 sf_log(" kib_per_s=");sf_number(res.ticks?(uint64_t)res.payload_bytes*100u/1024u/res.ticks:0);
 sf_log("\n");
}
/* U0 网络接收吞吐：宿主经 hostfwd 发往 guest 的 UDP 数据报计数。
 * 用法：netrxbench <local_port> <host_port> [count=1000] [ticks=500]。 */
static void net_rx_bench_line(char*line){
 if(!net_ready){sf_log("netrxbench: net DOWN\n");return;}
 char*second=split_space(line);
 if(!second){sf_log("netrxbench: expected <local_port> <host_port> [count] [ticks]\n");return;}
 *second=0;uint16_t local_port=0,host_port=0;
 if(parse_port(line,&local_port)){sf_log("netrxbench: invalid local port\n");return;}
 char*rest=second+1;while(*rest==' ')rest++;
 char*third=split_space(rest);
 if(!third){sf_log("netrxbench: expected <local_port> <host_port> [count] [ticks]\n");return;}
 *third=0;if(parse_port(rest,&host_port)){sf_log("netrxbench: invalid host port\n");return;}
 unsigned count=1000,ticks=500;
 char*count_text=third+1;while(*count_text==' ')count_text++;
 if(*count_text){
  char*fourth=split_space(count_text);
  if(fourth)*fourth=0;
  if(parse_uint(count_text,SF_NET_BENCH_MAX,&count)||!count){sf_log("netrxbench: invalid count\n");return;}
  if(fourth){
   const char*ticks_text=fourth+1;while(*ticks_text==' ')ticks_text++;
   if(parse_uint(ticks_text,2000,&ticks)||ticks<10){sf_log("netrxbench: invalid ticks\n");return;}
  }
 }
 SfNetRxBenchRequest req;memset(&req,0,sizeof(req));
 req.local_port=local_port;req.host_port=host_port;req.count=count;req.ticks=ticks;
 SfMessage m;sf_message(&m,OP_NET_RXBENCH,0);m.length=sizeof(req);memcpy(m.data,&req,sizeof(req));
 int r=net_call(&m);
 if(r||m.length!=sizeof(SfNetRxBenchResult)){sf_log("netrxbench: failed code=");sf_number(r<0?-r:r);sf_log("\n");return;}
 SfNetRxBenchResult res;memcpy(&res,m.data,sizeof(res));
 sf_log("NET RX BENCH datagrams=");sf_number(res.datagrams);
 sf_log(" payload_bytes=");sf_number(res.payload_bytes);
 sf_log(" ticks=");sf_number(res.ticks);
 sf_log(" rx=");sf_number(res.rx_frames);
 sf_log(" kib_per_s=");sf_number(res.ticks?(uint64_t)res.payload_bytes*100u/1024u/res.ticks:0);
 sf_log("\n");
}
static void net_conn_line(char*line,uint32_t opcode){
 if(opcode==OP_NET_OPEN){
  char*second=split_space(line);if(!second){sf_log("open: expected <ip> <port>\n");return;}
  *second=0;uint32_t ip=0;if(sf_net_parse_ipv4(line,&ip)){sf_log("open: invalid address\n");return;}
  char*rest=second+1;while(*rest==' ')rest++;uint16_t port=0;
  if(parse_port(rest,&port)){sf_log("open: invalid port\n");return;}
  SfNetConnRequest req;memset(&req,0,sizeof(req));req.peer_ip=ip;req.peer_port=port;req.protocol=SF_NET_CONN_TCP;
  SfMessage m;sf_message(&m,opcode,0);m.length=sizeof(req);memcpy(m.data,&req,sizeof(req));int r=net_call(&m);
  if(r||m.length!=sizeof(SfNetConnInfo)){sf_log("open: failed code=");sf_number(r<0?-r:r);sf_log("\n");return;}
  SfNetConnInfo info;memcpy(&info,m.data,sizeof(info));char peer[16];sf_net_format_ipv4(info.peer_ip,peer);
  sf_log("conn: handle=");sf_number(info.handle);sf_log(" peer=");sf_log(peer);sf_log(":");sf_number(info.peer_port);sf_log(" local=");sf_number(info.local_port);sf_log(" state=established\n");
  return;
 }
 char*payload=0;
 if(opcode==OP_NET_SEND){char*second=split_space(line);if(!second){sf_log("send: expected <handle> <text>\n");return;}*second=0;payload=second+1;while(*payload==' ')payload++;}
 unsigned long handle=0;const char*p=line;
 if(!*p){sf_log("conn: expected <handle>\n");return;}
 for(;*p;p++){if(*p<'0'||*p>'9'||handle>0x0fffffffu){sf_log("conn: invalid handle\n");return;}handle=handle*10u+(unsigned)(*p-'0');}
 SfMessage m;sf_message(&m,opcode,0);
 if(opcode==OP_NET_SEND){
  size_t bytes=strlen(payload);if(bytes>SF_NET_CONN_PAYLOAD_MAX){sf_log("send: payload too long\n");return;}
  SfNetConnSend send;memset(&send,0,sizeof(send));send.handle=(uint32_t)handle;send.bytes=(uint32_t)bytes;memcpy(send.payload,payload,bytes);
  m.length=8u+(unsigned)bytes;memcpy(m.data,&send,8u);memcpy(m.data+8,send.payload,bytes);
 } else if(opcode==OP_NET_RECV){
  SfNetConnRecv recv;memset(&recv,0,sizeof(recv));recv.handle=(uint32_t)handle;recv.timeout_ticks=100;m.length=sizeof(recv);memcpy(m.data,&recv,sizeof(recv));
 } else {m.length=sizeof(uint32_t);memcpy(m.data,&handle,sizeof(handle));}
 int r=net_call(&m);
 if(r){sf_log(opcode==OP_NET_RECV?"recv":opcode==OP_NET_SEND?"send":opcode==OP_NET_CLOSE?"close":"conn");sf_log(": failed code=");sf_number(r<0?-r:r);sf_log("\n");return;}
 if(opcode==OP_NET_RECV){char text[SF_NET_CONN_PAYLOAD_MAX+1];unsigned bytes=m.length;if(bytes>SF_NET_CONN_PAYLOAD_MAX){sf_log("recv: bad reply\n");return;}memcpy(text,m.data,bytes);text[bytes]=0;sf_log("conn: recv ");sf_number(bytes);sf_log(" bytes \"");sf_log(text);sf_log("\" state=");sf_log(m.mode==SF_NET_CONN_ESTABLISHED?"established":m.mode==SF_NET_CONN_CLOSED?"closed":"open");sf_log("\n");return;}
 if(m.length!=sizeof(SfNetConnInfo)){sf_log("conn: bad reply\n");return;}
 SfNetConnInfo info;memcpy(&info,m.data,sizeof(info));
 sf_log(opcode==OP_NET_CLOSE?"conn: closed handle=":"conn: handle=");sf_number(info.handle);sf_log(" sent=");sf_number(info.bytes_sent);sf_log(" recv=");sf_number(info.bytes_received);sf_log(" state=");sf_log(info.state==SF_NET_CONN_CLOSED?"closed":"established");sf_log("\n");
}
static void net_conns_line(void){
 if(!net_ready){sf_log("conns: net DOWN\n");return;}
 SfMessage m;sf_message(&m,OP_NET_LIST,0);int r=net_call(&m);
 if(r){sf_log("conns: failed code=");sf_number(-r);sf_log("\n");return;}
 unsigned bytes=m.length;if(bytes>SF_NET_CONN_MAX*sizeof(SfNetConnInfo)||bytes%sizeof(SfNetConnInfo)){sf_log("conns: bad reply\n");return;}
 sf_log("conns: ");sf_number(m.mode);sf_log(" active\n");
 for(unsigned off=0;off<bytes;off+=sizeof(SfNetConnInfo)){
  SfNetConnInfo info;memcpy(&info,m.data+off,sizeof(info));char peer[16];sf_net_format_ipv4(info.peer_ip,peer);
  sf_log("conn: handle=");sf_number(info.handle);sf_log(" peer=");sf_log(peer);sf_log(":");sf_number(info.peer_port);sf_log(" local=");sf_number(info.local_port);
  sf_log(" sent=");sf_number(info.bytes_sent);sf_log(" recv=");sf_number(info.bytes_received);sf_log(" state=");sf_log(info.state==SF_NET_CONN_ESTABLISHED?"established":"closed");sf_log("\n");
 }
}
static void native_forget(void){
 if(runtime_pid)sf_sys(SYS_KILL,runtime_pid,SF_DEVICE_GONE,0);
 if(runtime_ep)sf_sys(SYS_CAP_REVOKE,runtime_ep,0,0);if(runtime_reply)sf_sys(SYS_CAP_REVOKE,runtime_reply,0,0);
 runtime_pid=runtime_ep=runtime_reply=0;
}
static int native_start_service(void){
 unsigned state=manager.modules[runtime_slot].state;if(state!=MOD_VERIFIED&&state!=MOD_STOPPED)return SF_INVALID;
 if(runtime_pid||runtime_ep||runtime_reply)return SF_BUSY;
 int r=sfmod_start(&manager,runtime_slot);if(r)return r;
 int ep=sf_sys(SYS_EP_CREATE,0,0,0);if(ep<0){r=ep;goto fail;}runtime_reply=ep;
 ep=sf_sys(SYS_EP_CREATE,0,0,0);if(ep<0){r=ep;goto fail;}runtime_ep=ep;
 int pid=spawn_package("sf-native.sfmod",runtime_ep,RIGHT_RECV);if(pid<0){r=pid;goto fail;}runtime_pid=pid;return 0;
fail:native_forget();sfmod_prepare(&manager,runtime_slot);sfmod_stop(&manager,runtime_slot);return r;
}
static int native_stop_service(void){
 int prepared=0,r=0;unsigned state=manager.modules[runtime_slot].state;
 if(state==MOD_STOPPED&&!runtime_pid&&!runtime_ep&&!runtime_reply)return 0;
 if(state==MOD_ACTIVE){r=sfmod_prepare(&manager,runtime_slot);if(r)return r;prepared=1;}
 else if(state!=MOD_DRAINING)return SF_INVALID;
 r=sfmod_stop(&manager,runtime_slot);if(r){if(prepared)sfmod_cancel(&manager,runtime_slot);return r;}
 native_forget();native_draining=0;return 0;
}
static EchoPeer*echo_peer(uint32_t pid){for(unsigned i=0;i<SF_MAX_TASKS;i++)if(echo_peers[i].pid==pid)return &echo_peers[i];return 0;}
static int spawn_echo(const char*name,uint32_t service,uint32_t rights){
 unsigned slot;for(slot=0;slot<SF_MAX_TASKS;slot++)if(!echo_peers[slot].pid)break;if(slot==SF_MAX_TASKS)return SF_NO_SPACE;
 int reply=sf_sys(SYS_EP_CREATE,0,0,0);if(reply<0)return reply;int pid=spawn_package_policy(name,service,rights,0,0,0,0,reply,1);
 if(pid<0){sf_sys(SYS_CAP_REVOKE,reply,0,0);return pid;}echo_peers[slot]=(EchoPeer){pid,service,reply};return pid;
}
static void echo_forget(uint32_t pid){EchoPeer*p=echo_peer(pid);if(p){sf_sys(SYS_CAP_REVOKE,p->reply,0,0);memset(p,0,sizeof(*p));}}
static int echo_start_service(void){
 int r=sfmod_start(&manager,echo_slot);if(r)return r;int ep=sf_sys(SYS_EP_CREATE,0,0,0);if(ep<0){r=ep;goto fail;}
 int pid=spawn_echo("echo.sfmod",ep,RIGHT_RECV);if(pid<0){r=pid;sf_sys(SYS_CAP_REVOKE,ep,0,0);goto fail;}
 echo_ep=ep;echo_pid=pid;return 0;
fail:sfmod_prepare(&manager,echo_slot);sfmod_stop(&manager,echo_slot);echo_ep=echo_pid=0;return r;
}
static int echo_stop_service(void){
 int r=sfmod_prepare(&manager,echo_slot);if(!r)r=sfmod_stop(&manager,echo_slot);if(r){sfmod_cancel(&manager,echo_slot);return r;}
 sf_sys(SYS_KILL,echo_pid,0,0);echo_forget(echo_pid);sf_sys(SYS_CAP_REVOKE,echo_ep,0,0);echo_ep=echo_pid=0;return 0;
}
static void echo_supervise(void){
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
static void echo_status(void){
 static const char*names[]={"STOPPED","WAITING","STARTING","RUNNING","BLOCKED"};uint64_t now=sf_ticks();
 sf_log("echo: state=");sf_log(echo_watch.state<5?names[echo_watch.state]:"UNKNOWN");sf_log(" attempts=");sf_number(echo_watch.attempts);
 sf_log(echo_watch.state==SF_SUP_RUNNING&&now>=echo_watch.running_since&&now-echo_watch.running_since>=echo_watch.stable_ticks?" stable=1\n":" stable=0\n");
}
static int native_ping(void){
 SfMessage m;sf_message(&m,OP_NATIVE_HEALTH,++requests);int r=sf_send(runtime_ep,&m);if(r)return r;
 long from=sf_recv(runtime_reply,&m,sf_deadline(100));
 return from==runtime_pid&&m.h.request_id==requests&&m.h.opcode==OP_NATIVE_HEALTH&&!m.status&&!m.length?0:SF_INVALID;
}
static void native_supervise(void){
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
static void native_status(void){
 static const char*names[]={"STOPPED","WAITING","STARTING","RUNNING","BLOCKED"};uint64_t now=sf_ticks();
 sf_log("native: state=");sf_log(native_watch.state<5?names[native_watch.state]:"UNKNOWN");sf_log(" attempts=");sf_number(native_watch.attempts);
 sf_log(native_watch.state==SF_SUP_RUNNING&&now>=native_watch.running_since&&now-native_watch.running_since>=native_watch.stable_ticks?" stable=1":" stable=0");
 sf_log(" leases=");sf_number(manager.modules[runtime_slot].resources[RES_LEASE]);sf_log(manager.modules[runtime_slot].state==MOD_DRAINING?" draining=1\n":" draining=0\n");
}
static Child*child(uint32_t pid){for(unsigned i=0;i<SF_MAX_TASKS;i++)if(children[i].pid==pid)return&children[i];return 0;}
static int session_identity(uint32_t*uid,uint32_t*gid,uint32_t*owner){return sf_console_identity(console_policy,uid,gid,owner);}
static int shell_open(const char*path,unsigned mode){uint32_t uid,gid,owner;int r=session_identity(&uid,&gid,&owner);return r?r:sf_ns_open_as(ns,owner,"/",path,mode,uid,gid);}
static int launch_app_root_args(const char*name,const char*root,const SfArguments*arguments){
 if(!strcmp(name,"installed"))name="/installed.sfk";
 int slot=-1;for(unsigned i=0;i<SF_MAX_TASKS;i++)if(!children[i].pid){slot=i;break;}if(slot<0)return SF_NO_SPACE;
 uint32_t uid,gid,owner;int ir=session_identity(&uid,&gid,&owner);if(ir)return ir;
 /* Reserve and pin the directory before creating a child. The trusted
  * handoff retains its lease; a failed handoff kills the unregistered child. */
 int directory=root?sf_ns_open_as(ns,owner,"/",root,OPEN_READ|OPEN_DIRECTORY,uid,gid):0;if(directory<0)return directory;
 int ep=0,r=sfmod_acquire(&manager,runtime_slot,RES_LEASE);if(r)goto fail_root;
 ep=sf_sys(SYS_EP_CREATE,0,0,0);if(ep<0){r=ep;goto fail_lease;}
 int pid=spawn_package_policy(name,ep,RIGHT_RECV,0,0,directory!=0,arguments,0,2);if(pid<0){r=pid;goto fail_lease;}
 if(directory){r=sf_ns_handoff(ns,owner,directory,(uint32_t)pid);if(r){sf_sys(SYS_KILL,pid,r,0);goto fail_lease;}}
 children[slot]=(Child){pid,ep,directory,1,uid,gid,{0,0}};return pid;
fail_lease:if(ep>0)sf_sys(SYS_CAP_REVOKE,ep,0,0);sfmod_release(&manager,runtime_slot,RES_LEASE);
fail_root:if(directory)sf_ns_close(ns,owner,directory);return r;
}
static int launch_app_root(const char*name,const char*root){return launch_app_root_args(name,root,0);}
static int launch_app(const char*name){return launch_app_root(name,0);}
static void app_reap(uint32_t pid){Child*c=child(pid);if(!c)return;sf_ns_reap(ns,pid);sf_sys(SYS_CAP_REVOKE,c->reply,0,0);if(c->lease)sfmod_release(&manager,runtime_slot,RES_LEASE);memset(c,0,sizeof(*c));}
static int serve_once(unsigned timeout_ms){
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
 if(!sf_ns_client_healthy()||(c->emergency.handle&&m.handle==c->emergency.handle))
  sf_emergency_console(&c->emergency,&emergency_generation,(uint32_t)sender,&m,console_write);
 else sf_file_dispatch_as(ns,sender,&c->root,&m,c->uid,c->gid);
 return sf_send(c->reply,&m);
}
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
static int wait_app_for(uint32_t pid,uint64_t limit){uint64_t end=sf_ticks()+limit;for(;;){long status=sf_sys(SYS_TASK_STATUS,pid,0,0);if(status!=SF_TASK_RUNNING){app_reap(pid);return status;}if(sf_ticks()>end){sf_sys(SYS_KILL,pid,SF_TIMEOUT,0);app_reap(pid);return SF_TIMEOUT;}serve_once(10);sf_yield();}}
static int wait_app(uint32_t pid){return wait_app_for(pid,300);}
static int echo_call(uint32_t,uint32_t);
static int channel_test(int echo_check){
 int a=launch_app_root("readprobe.sfk","/disk/etc"),b=launch_app_root("readprobe.sfk","/disk/etc");int er=echo_check?echo_call(echo_ep,echo_pid):0;int ar=a>0?wait_app(a):a,br=b>0?wait_app(b):b;
 if(!er&&!ar&&!br)sf_log(echo_check?"ECHO CHANNEL TEST PASSED\n":"RPC CHANNEL TEST PASSED\n");else{sf_log(echo_check?"echo-channels: failed e=":"rpc-channels: failed e=");sf_number(er<0?-(int64_t)er:er);sf_log(" a=");sf_number(ar<0?-(int64_t)ar:ar);sf_log(" b=");sf_number(br<0?-(int64_t)br:br);sf_log("\n");}return er?er:ar?ar:br;
}
static int echo_request(uint32_t ep,uint32_t pid,unsigned timeout_ms){if(manager.modules[echo_slot].state!=MOD_ACTIVE)return SF_DRAINING;EchoPeer*p=echo_peer(pid);if(!p||p->service!=ep)return SF_STALE_HANDLE;if(sf_sys(SYS_TASK_STATUS,pid,0,0)!=SF_TASK_RUNNING)return SF_DEVICE_GONE;SfMessage m;sf_message(&m,OP_ECHO,++requests);memcpy(m.data,"ping",4);m.length=4;int r=sf_send(ep,&m);if(r)return r;long from=sf_recv(p->reply,&m,sf_deadline(timeout_ms));return from==pid&&m.h.request_id==requests&&m.h.opcode==OP_ECHO&&!m.status&&m.length==4&&!memcmp(m.data,"ping",4)?0:SF_INVALID;}
static int echo_call(uint32_t ep,uint32_t pid){return echo_request(ep,pid,1000);}
/* U0 度量：guest 内 IPC 往返（SEND+RECV 与两次调度）。tick 精度为 10 ms，
 * 用批量往返把量化误差压到 1% 以下；仅报告数字，失败不中断外壳。 */
static void ipc_bench(void){
 if(manager.modules[echo_slot].state!=MOD_ACTIVE||!echo_peer(echo_pid)){sf_log("IPC ROUNDTRIP unavailable\n");return;}
 uint64_t start=sf_ticks();unsigned iters=0;
 while(iters<500000){
  for(unsigned batch=0;batch<1000;batch++,iters++)if(echo_request(echo_ep,echo_pid,1000)){sf_log("IPC ROUNDTRIP failed\n");return;}
  if(sf_ticks()-start>=200)break;
 }
 uint64_t ticks=sf_ticks()-start;
 if(!ticks||!iters){sf_log("IPC ROUNDTRIP failed\n");return;}
 sf_log("IPC ROUNDTRIP ns_per_round=");sf_number(ticks*10000000ull/iters);
 sf_log(" iterations=");sf_number(iters);
 sf_log(" ticks=");sf_number(ticks);sf_log("\n");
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
/* 容量压测子进程映像：进入 futex WAIT（期望值 0，deadline 0 表示无限期）后
 * 永久阻塞。这样进程槽被占满但不消耗 CPU；若子进程纯自旋，init 只能分到
 * 1/N 的 CPU，铺满槽的耗时会退化为 O(N²)。映像固定装载到 SF_BASE，futex
 * 地址取映像页内全零区（SF_BASE+0x800）。 */
static void capacity_idle_image(void){
 static const uint8_t code[]={
  0xb8,0x2c,0x00,0x00,0x00, /* mov eax,SYS_FUTEX(44) */
  0xbf,0x00,0x08,0x00,0x40, /* mov edi,SF_BASE+0x800（全零、可读、4 字节对齐） */
  0x31,0xf6,               /* xor esi,esi（SF_FUTEX_WAIT=0） */
  0x31,0xd2,               /* xor edx,edx（期望值 0） */
  0x45,0x31,0xd2,          /* xor r10d,r10d（deadline 0=无限等待） */
  0xcd,0x80,               /* int 0x80 */
  0xeb,0xfe                /* jmp .（若意外返回则停住） */
 };
 memset(tiny_image,0,sizeof(tiny_image));
 memcpy(tiny_image,code,sizeof(code));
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
/* Read-only system projections: JSON-free text generated at read time from
 * authorized kernel snapshots. They add no new kernel authority and consume
 * no cached payload, so /proc and /sys stay small and revocable. */
#define PROJECTION_CAP 1024
enum { PROJECTION_UPTIME=1,PROJECTION_IPC_STATS,PROJECTION_SELF_STATUS,PROJECTION_CHILDREN,
 PROJECTION_MODULES=10,PROJECTION_DEVICES,PROJECTION_DMA,
 PROJECTION_NET_INFO=20,PROJECTION_NET_CONNECTIONS };
static uint8_t projection_payload[PROJECTION_CAP];static size_t projection_used;
static void projection_reset(void){projection_used=0;}
static void projection_char(char c){if(projection_used<PROJECTION_CAP)projection_payload[projection_used++]=(uint8_t)c;}
static void projection_put(const char*s){while(*s)projection_char(*s++);}
static void projection_number(uint64_t v){char digits[20];unsigned n=0;if(!v){projection_char('0');return;}while(v&&n<sizeof(digits)){digits[n++]=(char)('0'+v%10);v/=10;}while(n)projection_char(digits[--n]);}
static void projection_hex(uint64_t v,unsigned width){static const char*digits="0123456789abcdef";for(unsigned i=width;i;i--)projection_char(digits[(v>>((i-1)*4))&15]);}
static void projection_hex64(uint64_t v){projection_put("0x");projection_hex(v,16);}
static const char*module_state_name(unsigned state){static const char*names[]={"discovered","verified","resolved","staged","initialized","active","quiescing","draining","stopped","unloaded","failed","quarantined"};return state<sizeof(names)/sizeof(*names)?names[state]:"unknown";}
static void projection_task(uint32_t pid){
 projection_put("pid=");projection_number(pid);long status=sf_sys(SYS_TASK_STATUS,pid,0,0);
 if(status==SF_TASK_RUNNING)projection_put(" status=running\n");
 else if(status>=0){projection_put(" status=exited code=");projection_number((uint64_t)status);projection_put("\n");}
 else{projection_put(" status=gone code=");projection_number((uint64_t)-status);projection_put("\n");}
}
static void projection_add_pid(uint32_t*pids,unsigned*count,uint32_t pid){
 if(!pid||pid==1||*count>=SF_MAX_TASKS)return;for(unsigned i=0;i<*count;i++)if(pids[i]==pid)return;pids[(*count)++]=pid;
}
static void projection_build_uptime(void){
 uint64_t ticks=sf_ticks();projection_put("ticks=");projection_number(ticks);projection_put("\nhz=100\nseconds=");projection_number(ticks/100);projection_char('.');uint64_t fraction=ticks%100;if(fraction<10)projection_char('0');projection_number(fraction);projection_put("\n");
}
static void projection_build_ipc(void){
 SfIpcStats stats;memset(&stats,0,sizeof(stats));long r=sf_ipc_stats(&stats);
 if(r){projection_put("error=");projection_number((uint64_t)-r);projection_put("\n");return;}
 projection_put("version=");projection_number(stats.version);projection_put("\nsend_bytes=");projection_number(stats.send_bytes);projection_put("\nreceive_bytes=");projection_number(stats.receive_bytes);projection_put("\n");
}
static void projection_build_self(void){
 long state=sf_sys(SYS_TASK_STATUS,1,0,0);long priority=sf_sys(SYS_TASK_PRIORITY,1,0,SF_PRIORITY_QUERY);
 long pages_limit=sf_task_page_limit(1,0,SF_LIMIT_QUERY),pages_used=sf_task_page_usage(1);
 long caps_limit=sf_sys(SYS_TASK_CAP_LIMIT,1,0,SF_LIMIT_QUERY),caps_used=sf_task_cap_usage(1);
 projection_put("pid=1\nstate=");projection_put(state==SF_TASK_RUNNING?"running":"stopped");
 projection_put("\npriority=");projection_number(priority<0?0:(uint64_t)priority);
 projection_put("\npages_used=");projection_number(pages_used<0?0:(uint64_t)pages_used);
 projection_put("\npages_limit=");projection_number(pages_limit<0?0:(uint64_t)pages_limit);
 projection_put("\ncaps_used=");projection_number(caps_used<0?0:(uint64_t)caps_used);
 projection_put("\ncaps_limit=");projection_number(caps_limit<0?0:(uint64_t)caps_limit);projection_put("\n");
}
static void projection_build_children(void){
 uint32_t pids[SF_MAX_TASKS];unsigned count=0;projection_add_pid(pids,&count,echo_pid);projection_add_pid(pids,&count,runtime_pid);projection_add_pid(pids,&count,net_pid);
 for(unsigned i=0;i<sizeof(children)/sizeof(*children);i++)projection_add_pid(pids,&count,children[i].pid);
 projection_put("pid=1 status=running\n");for(unsigned i=0;i<count;i++)projection_task(pids[i]);
}
static void projection_build_modules(void){
 for(unsigned i=0;i<16;i++){
  const SfModule*m=&manager.modules[i];if(!m->id[0]||m->state==MOD_DISCOVERED||m->state==MOD_UNLOADED)continue;
  projection_put("module=");projection_put(m->id);projection_put(" state=");projection_put(module_state_name(m->state));
  projection_put(" generation=");projection_number(m->generation);projection_put(" pinned=");projection_char(m->pinned?'1':'0');
  projection_put(" dependencies=");projection_hex(m->dependencies,8);projection_put("\n");
 }
}
static void projection_build_devices(void){
 for(unsigned bdf=0;bdf<256&&projection_used+48<PROJECTION_CAP;bdf++){
  long id=sf_sys(SYS_PCI_READ,bdf,0,0);if(id<0||(uint32_t)id==0xffffffffu)continue;
  projection_put("pci=");projection_number(bdf>>3);projection_char('.');projection_number(bdf&7);
  projection_put(" vendor=0x");projection_hex((uint32_t)id&0xffff,4);
  projection_put(" device=0x");projection_hex(((uint32_t)id>>16)&0xffff,4);projection_put("\n");
 }
}
static void projection_build_dma(void){
 SfDmaStatus status;long r=sf_sys(SYS_DMA_STATUS,(uint64_t)&status,sizeof(status),0);
 if(r){projection_put("error=");projection_number((uint64_t)-r);projection_put("\n");return;}
 projection_put("mode=");projection_number(status.mode);projection_put("\nowner=");projection_number(status.owner);
 projection_put("\nguard=");projection_number(status.guard_intact);projection_put("\nactive_mapping=");projection_number(status.active_mapping);
 projection_put("\nfaults=");projection_number(status.faults);projection_put("\nsource=");projection_number(status.source);
 projection_put("\nreason=");projection_number(status.reason);projection_put("\nlast_address=");projection_hex64(status.last_address);
 projection_put("\nprobe_address=");projection_hex64(status.probe_address);projection_put("\n");
}
static void projection_build_net_info(void){
 if(!net_ready){projection_put("state=down\n");return;}
 SfMessage m;sf_message(&m,OP_NET_INFO,0);SfNetInfo info=net_info;
 if(!net_call(&m)&&m.length==sizeof(SfNetInfo)){memcpy(&info,m.data,sizeof(info));net_info=info;}
 char mac[18],ip[16],gateway[16],mask[16];
 for(unsigned i=0;i<6;i++){mac[i*3]="0123456789abcdef"[info.mac[i]>>4];mac[i*3+1]="0123456789abcdef"[info.mac[i]&15];mac[i*3+2]=i==5?0:':';}
 sf_net_format_ipv4(info.ip,ip);sf_net_format_ipv4(info.gateway,gateway);sf_net_format_ipv4(info.netmask,mask);
 projection_put("state=up\nmac=");projection_put(mac);projection_put("\nip=");projection_put(ip);
 projection_put("\ngateway=");projection_put(gateway);projection_put("\nnetmask=");projection_put(mask);
 projection_put("\ndhcp=");projection_put(net_dhcp==1?"leased":net_dhcp==2?"static":"none");
 projection_put("\nrx=");projection_number(info.rx_frames);projection_put(" tx=");projection_number(info.tx_frames);projection_put("\n");
}
static void projection_build_net_connections(void){
 if(!net_ready){projection_put("connections=0\n");return;}
 SfMessage m;sf_message(&m,OP_NET_LIST,0);int r=net_call(&m);
 if(r){projection_put("error=");projection_number(-r);projection_put("\n");return;}
 unsigned bytes=m.length;if(bytes>SF_NET_CONN_MAX*sizeof(SfNetConnInfo)||bytes%sizeof(SfNetConnInfo)){projection_put("error=");projection_number(SF_BAD_FORMAT);projection_put("\n");return;}
 projection_put("connections=");projection_number(m.mode);projection_put("\n");
 for(unsigned off=0;off<bytes;off+=sizeof(SfNetConnInfo)){
  SfNetConnInfo info;memcpy(&info,m.data+off,sizeof(info));char peer[16];sf_net_format_ipv4(info.peer_ip,peer);
  projection_put("conn handle=");projection_number(info.handle);projection_put(" peer=");projection_put(peer);projection_char(':');
  projection_number(info.peer_port);projection_put(" local=");projection_number(info.local_port);
  projection_put(" sent=");projection_number(info.bytes_sent);projection_put(" recv=");projection_number(info.bytes_received);
  projection_put(" state=");projection_put(info.state==SF_NET_CONN_ESTABLISHED?"established":"closed");projection_put("\n");
 }
}
static void projection_build(unsigned id){
 projection_reset();switch(id){
  case PROJECTION_UPTIME:projection_build_uptime();break;
  case PROJECTION_IPC_STATS:projection_build_ipc();break;
  case PROJECTION_SELF_STATUS:projection_build_self();break;
  case PROJECTION_CHILDREN:projection_build_children();break;
  case PROJECTION_MODULES:projection_build_modules();break;
  case PROJECTION_DEVICES:projection_build_devices();break;
  case PROJECTION_DMA:projection_build_dma();break;
  case PROJECTION_NET_INFO:projection_build_net_info();break;
  case PROJECTION_NET_CONNECTIONS:projection_build_net_connections();break;
  default:projection_put("error=");projection_number(SF_NOT_FOUND);projection_put("\n");break;
 }
}
static long projection_read(unsigned id,uint64_t offset,void*out,size_t bytes){
 if(!out)return SF_INVALID;projection_build(id);if(offset>=projection_used)return 0;
 size_t available=projection_used-(size_t)offset;if(bytes>available)bytes=available;memcpy(out,projection_payload+offset,bytes);return(long)bytes;
}
static int projection_setup(void){
 int r=sf_ns_create(ns,"/proc/self",NODE_DIR,0);if(r)return r;
 const struct {const char*path;unsigned id;} nodes[]={
  {"/proc/uptime",PROJECTION_UPTIME},{"/proc/ipc-stats",PROJECTION_IPC_STATS},
  {"/proc/self/status",PROJECTION_SELF_STATUS},{"/proc/children",PROJECTION_CHILDREN},
  {"/sys/modules",PROJECTION_MODULES},{"/sys/devices",PROJECTION_DEVICES},{"/sys/dma",PROJECTION_DMA},
  {"/net/info",PROJECTION_NET_INFO},{"/net/connections",PROJECTION_NET_CONNECTIONS}
 };
 for(unsigned i=0;i<sizeof(nodes)/sizeof(*nodes);i++){r=sf_ns_project(ns,nodes[i].path,nodes[i].id);if(r)return r;}
 sf_ns_projection_backend(ns,projection_read);
 const char*dirs[]={"/proc","/proc/self","/sys","/net"};
 for(unsigned i=0;i<sizeof(dirs)/sizeof(*dirs);i++){r=sf_ns_protect(ns,dirs[i]);if(r)return r;}
 return sf_ns_client_healthy()?0:SF_DEVICE_GONE;
}
static int namespace_setup(void){
 ns=sf_ns_default();sf_ns_init(ns,console_write);if(!sf_ns_client_healthy())return SF_DEVICE_GONE;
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
static void identity_setup(void){
 console_policy=sf_console_policy_default();sf_assert(!sf_console_policy_init(console_policy),"embedded account database parses");
 accounts=sf_console_accounts(console_policy);sessions=sf_console_sessions(console_policy);
 const SfAccount*root=0;sf_assert(!sf_account_lookup(accounts,"root",&root)&&root->uid==0&&root->gid==0,"account database contains uid-0 root");
 sf_assert(!identity_namespace(),"account homes are private to their owners");
 sf_assert(sf_session_is_root(sessions),"console boot session is authenticated root");
}
static int namespace_recover(void){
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
static void namespace_status(void){
 sf_log("namespace: ");sf_log(sf_ns_client_healthy()?"ACTIVE pid=":"UNAVAILABLE pid=");sf_number(sf_storage_namespace_pid());sf_log("\n");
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
static int installed_preflight(const char*root){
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
static void run_command(const char*name,const char*root,const SfArguments*arguments){
 int installed=!strcmp(name,"installed")||!strcmp(name,"/installed.sfk"),status=0;uint32_t uid,gid,owner;
 int ir=session_identity(&uid,&gid,&owner);if(ir)status=ir;
 else if(root){int h=shell_open(root,OPEN_READ|OPEN_DIRECTORY);if(h<0)status=h;else sf_ns_close(ns,owner,h);}
 if(!status&&installed&&uid)status=SF_DENIED;
 if(!status&&installed)status=installed_preflight(root);
 if(!status){int trial=installed?sf_persist_begin():0;status=trial;
  if(trial>=0){int pid=launch_app_root_args(name,root,arguments);status=pid>0?wait_app(pid):pid;if(trial){int r=sf_persist_finish(!status);if(r)status=r;}}
 }
 if(!status)sf_log("sfexec: exit 0\n");else{sf_log("sfexec: failed code=");sf_number(status<0?-status:status);sf_log("\n");}
}
static void run_line(char*line,int directory){
 char*words[SF_ARGUMENT_MAX+1];int count=sf_arguments_split(line,words,SF_ARGUMENT_MAX+directory),status=0;unsigned start=directory?1:0;SfArguments arguments;
 if(count<0)status=count;else if((unsigned)count<=start||!words[start][0])status=SF_INVALID;
 if(!status){unsigned argc=count-start;if(argc>1)status=sf_arguments_pack(&arguments,(const char*const*)(words+start),argc);
  if(!status){run_command(words[start],directory?words[0]:0,argc>1?&arguments:0);return;}}
 sf_log("sfexec: failed code=");sf_number(-status);sf_log("\n");
}
static int parse_size(const char*text,uint64_t*out){
 if(!*text)return SF_INVALID;uint64_t n=0;for(;*text;text++){if(*text<'0'||*text>'9')return SF_INVALID;unsigned digit=*text-'0';if(n>(UINT64_MAX-digit)/10)return SF_INVALID;n=n*10+digit;}*out=n;return 0;
}
/* 容量查询：只读内核预算/页框池快照，不改变任何策略。 */
static void capacity_line(void){
 SfCapacityInfo info;memset(&info,0,sizeof(info));
 long r=sf_sys(SYS_CAPACITY_INFO,(uint64_t)&info,sizeof(info),0);
 if(r<0){sf_log("capacity: failed code=");sf_number((uint64_t)(-r));sf_log("\n");return;}
 sf_log("capacity: tasks=");sf_number(info.task_budget);sf_log("/");sf_number(info.task_slots);
 sf_log(" threads=");sf_number(info.thread_slots);
 sf_log(" endpoints=");sf_number(info.endpoint_slots);
 sf_log(" caps=");sf_number(info.caps_per_task);
 sf_log(" pages=");sf_number(info.page_frames_used);sf_log("/");sf_number(info.page_frames_total);
 sf_log(" free=");sf_number(info.page_frames_free);
 sf_log(" usable=");sf_number(info.usable_bytes>>20);sf_log("MiB\n");
}
/* 容量压测：用 4 KiB 循环镜像快速铺满进程槽，验证超限返回 SF_NO_SPACE
 * 而不是崩溃；可选参数限制铺满数量。结束后全部回收。 */
static void capacity_stress_line(const char*arg){
 uint64_t target=0;
 if(arg&&*arg&&(parse_size(arg,&target)||target>SF_MAX_TASKS+8)){sf_log("capacity-stress: usage capacity-stress [count]\n");return;}
 capacity_idle_image();
 SfLoadPlan plan={0};plan.size=sizeof(plan);plan.count=1;plan.image_base=SF_BASE;
 plan.segments[0]=(SfLoadSegment){0,4096,(uint64_t)tiny_image,5,0};
 uint32_t pids[SF_MAX_TASKS+8];unsigned limit=target?(unsigned)target:(unsigned)(sizeof(pids)/sizeof(*pids));
 unsigned count=0;int r=0;
 sf_log("capacity-stress: spawning limit=");sf_number(limit);sf_log("\n");
 while(count<limit&&(r=(int)sf_spawn_limited(&plan,64))>0)pids[count++]=(uint32_t)r;
 int exhausted=r==SF_NO_SPACE;
 sf_log("capacity-stress: spawned=");sf_number(count);sf_log(" exhausted=");sf_number((uint64_t)exhausted);sf_log("\n");
 if(count!=limit&&!exhausted){sf_log("CAPACITY STRESS FAILED code=");sf_number((uint64_t)(-r));sf_log("\n");}
 else{sf_log("CAPACITY STRESS PASSED procs=");sf_number(count);sf_log(exhausted?" stop=no_space\n":" stop=limit\n");}
 while(count)sf_sys(SYS_KILL,pids[--count],0,0);
 sf_log("capacity-stress: reaped\n");
}
static void run_environment_line(char*line,int directory){
 char*words[SF_ARGUMENT_MAX+SF_ENVIRONMENT_MAX+2];unsigned start=directory?1:0;int count=sf_arguments_split(line,words,SF_ARGUMENT_MAX+SF_ENVIRONMENT_MAX+1+directory),status=0;SfArguments arguments;
 if(count<0)status=count;else{unsigned end=start;while(end<(unsigned)count&&strcmp(words[end],"--"))end++;
  if(end>=(unsigned)count||end+1>=(unsigned)count||!words[end+1][0])status=SF_INVALID;
  else{status=sf_invocation_pack(&arguments,(const char*const*)(words+end+1),count-end-1,(const char*const*)(words+start),end-start);
   if(!status){run_command(words[end+1],directory?words[0]:0,&arguments);return;}}}
 sf_log("sfexec: failed code=");sf_number(-status);sf_log("\n");
}
static void namespace_mutate_line(char*line,int directory){
 char*words[1];int count=sf_arguments_split(line,words,1),r=SF_INVALID;uint32_t uid,gid,owner;
 if(session_identity(&uid,&gid,&owner))r=SF_DENIED;
 else if(count==1&&words[0][0]=='/'&&strlen(words[0])<=95){
  char*path=words[0];if(directory==1)r=sf_ns_create_owned(ns,path,NODE_DIR,0,uid,gid,0755);
  else{size_t cut=strlen(path);while(cut&&path[cut-1]!='/')cut--;
   if(cut&&path[cut]){char parent[96];size_t length=cut==1?1:cut-1;memcpy(parent,path,length);parent[length]=0;
    int h=sf_ns_open_as(ns,owner,"/",parent,OPEN_WRITE|OPEN_DIRECTORY,uid,gid);
    r=h<0?h:directory==2?sf_ns_rmdir_as(ns,owner,h,path+cut,uid,gid):sf_ns_unlink_as(ns,owner,h,path+cut,uid,gid);if(h>=0)sf_ns_close(ns,owner,h);
   }
  }
 }
 sf_log(directory==2?"rmdir: ":directory?"mkdir: ":"rm: ");if(!r)sf_log("OK\n");else{sf_log("failed code=");sf_number(-r);sf_log("\n");}
}
static void namespace_rename_line(char*line){
 char*words[2];int count=sf_arguments_split(line,words,2),r=SF_INVALID;uint32_t uid,gid,owner;
 if(session_identity(&uid,&gid,&owner))r=SF_DENIED;
 else if(count==2&&words[0][0]=='/'&&words[1][0]=='/'&&strlen(words[0])<=95&&strlen(words[1])<=95)
  r=sf_ns_rename_as(ns,owner,words[0],words[1],uid,gid);
 sf_log("mv: ");if(!r)sf_log("OK\n");else{sf_log("failed code=");sf_number(-r);sf_log("\n");}
}
static void namespace_stat_line(char*line){
 char*words[1];int count=sf_arguments_split(line,words,1),r=SF_INVALID;SfFileStat info;uint32_t uid,gid,owner;
 if(session_identity(&uid,&gid,&owner))r=SF_DENIED;
 else if(count==1&&words[0][0]=='/'&&strlen(words[0])<=95){
  int h=shell_open(words[0],OPEN_READ);r=h<0?h:sf_ns_stat(ns,owner,h,&info);if(h>=0)sf_ns_close(ns,owner,h);
 }
 if(r){sf_log("stat: failed code=");sf_number(-r);sf_log("\n");return;}
 sf_log("stat: type=");sf_number(info.type);sf_log(" size=");sf_number(info.size);
 sf_log(" offset=");sf_number(info.offset);sf_log(" mode=");sf_number(info.mode);sf_log(" flags=");sf_number(info.flags);sf_log("\n");
}
static int decimal_u32(const char*s,uint32_t*out){
 if(!*s)return 0;uint32_t value=0;
 for(;*s;s++){if(*s<'0'||*s>'9')return 0;unsigned digit=(unsigned)(*s-'0');if(value>(UINT32_MAX-digit)/10)return 0;value=value*10+digit;}
 *out=value;return 1;
}
static void priority_line(char*line){
 char*words[2];int count=sf_arguments_split(line,words,2);uint32_t pid=0,level=0;long r=SF_INVALID;
 if((count==1||count==2)&&decimal_u32(words[0],&pid)&&(count==1||decimal_u32(words[1],&level)))
  r=sf_sys(SYS_TASK_PRIORITY,pid,level,count==1?SF_PRIORITY_QUERY:SF_PRIORITY_SET);
 if(r<0){sf_log("priority: failed code=");sf_number(-r);sf_log("\n");return;}
 sf_log("priority: pid=");sf_number(pid);sf_log(" level=");sf_number(r);sf_log("\n");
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
static int ipc_stats_read(SfIpcStats*s){long r=sf_ipc_stats(s);return r?r:(s->size!=sizeof(*s)||s->version!=SF_IPC_STATS_VERSION?SF_BAD_FORMAT:0);}
static void ipc_stats_line(void){
 SfIpcStats s;int r=ipc_stats_read(&s);if(r){sf_log("ipc-stats: failed code=");sf_number(-r);sf_log("\n");return;}
 sf_log("ipc-stats: send-bytes=");sf_number(s.send_bytes);sf_log(" receive-bytes=");sf_number(s.receive_bytes);sf_log("\n");
}
static int ipc_copy_increased(uint64_t before,uint64_t after){return before>UINT64_MAX-sizeof(SfMessage)?after==UINT64_MAX:after>=before+sizeof(SfMessage);}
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

static void page_limit_line(char*line){
 char*words[2];int count=sf_arguments_split(line,words,2);uint32_t pid=0,pages=0;long r=SF_INVALID;
 if((count==1||count==2)&&decimal_u32(words[0],&pid)&&(count==1||decimal_u32(words[1],&pages)))
  r=sf_task_page_limit(pid,pages,count==1?SF_LIMIT_QUERY:SF_LIMIT_SET);
 if(r<0){sf_log("page-limit: failed code=");sf_number(-r);sf_log("\n");return;}
 long used=sf_task_page_usage(pid);if(used<0){sf_log("page-limit: failed code=");sf_number(-used);sf_log("\n");return;}
 sf_log("page-limit: pid=");sf_number(pid);sf_log(" limit=");sf_number(r);sf_log(" used=");sf_number(used);sf_log("\n");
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

static void cap_limit_line(char*line){
 char*words[2];int count=sf_arguments_split(line,words,2);uint32_t pid=0,budget=0;long r=SF_INVALID;
 if((count==1||count==2)&&decimal_u32(words[0],&pid)&&(count==1||decimal_u32(words[1],&budget)))
  r=sf_sys(SYS_TASK_CAP_LIMIT,pid,budget,count==1?SF_LIMIT_QUERY:SF_LIMIT_SET);
 if(r<0){sf_log("cap-limit: failed code=");sf_number(-r);sf_log("\n");return;}
 long used=sf_task_cap_usage(pid);if(used<0){sf_log("cap-limit: failed code=");sf_number(-used);sf_log("\n");return;}
 sf_log("cap-limit: pid=");sf_number(pid);sf_log(" limit=");sf_number(r);sf_log(" used=");sf_number(used);sf_log("\n");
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
 uint8_t*buffer=sf_storage_scratch();unsigned first=SF_TXN_HEADER,end=SF_TXN_BANK+2*SF_TXN_BANK_SECTORS;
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
static int persist_candidate_sector(void*context,uint64_t lba,uint8_t out[512]){
 /* Explicit read-error injection belongs only to the disposable diagnostic.
  * The production broker callback grants no endpoint or write operation. */
 if(context&&*(const int*)context)return SF_DEVICE_GONE;
 return sf_storage_sector_read(0,lba,out);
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
  int idle_result=hold?sf_persist_candidate_hold(token,persist_candidate_spawn_idle,0,persist_candidate_sector,0):
                  verify?sf_persist_candidate_verify_cycle(token,persist_candidate_spawn_idle,0,persist_candidate_sector,&verify_read_error):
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
                  idle.read_frames>=3+SF_TXN_BANK_SECTORS&&idle.read_frames<=SF_PERSIST_VERIFY_READS&&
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
   if(verify)TERMINAL_CHECK(idle.verified&&idle.read_frames>=3+SF_TXN_BANK_SECTORS&&
                           idle.read_frames<=SF_PERSIST_VERIFY_READS&&!memcmp(&idle.verified_snapshot,&capture.snapshot,sizeof(capture.snapshot)));
   sf_log("PERSIST CANDIDATE IDLE PASSED\n");
   if(verify)sf_log("PERSIST CANDIDATE VERIFY PASSED\n");
  }
  TERMINAL_CHECK(sf_persist_candidate_cycle(token,persist_candidate_spawn_idle,0)<0);
  if(verify)TERMINAL_CHECK(sf_persist_candidate_verify_cycle(token,persist_candidate_spawn_idle,0,persist_candidate_sector,0)<0);
  if(hold)TERMINAL_CHECK(sf_persist_candidate_hold(token,persist_candidate_spawn_idle,0,persist_candidate_sector,0)<0);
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
/* 生命周期 RPC 走独立的管理端点：应用没有该端点，回复也落在独立端点。
 * 这里用根身份自调用，验证真实的 IPC、身份检查和状态机返回值。 */
static void manager_serve(void){
 SfMessage m;long from=sf_recv(manager_ep,&m,sf_deadline(0));if(from<0)return;
 if(sf_lifecycle_dispatch(&manager,(uint32_t)from,1,&m))m.status=SF_INVALID;
 sf_send(manager_reply,&m);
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
static void trust_show(void){
 if(sf_trust_validate(&sf_trust_store)){sf_log("trust: INVALID\n");return;}
 sf_log("trust: build-time keys=");sf_number(sf_trust_store.count);sf_log("\n");
 for(unsigned i=0;i<sf_trust_store.count;i++){const SfTrustKey*k=&sf_trust_store.keys[i];uint8_t hash[32];char id[65];sf_sha256(hash,k->public_key,32);
  for(unsigned j=0;j<32;j++){id[j*2]="0123456789abcdef"[hash[j]>>4];id[j*2+1]="0123456789abcdef"[hash[j]&15];}id[64]=0;
  sf_log("key ");sf_log(id);sf_log(k->revoked?" REVOKED":" ACTIVE");if(k->usage&SF_TRUST_MODULE)sf_log(" module");if(k->usage&SF_TRUST_APP)sf_log(" app");sf_log("\n");
 }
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
static void threads_line(char*line){
 char*words[2];int count=sf_arguments_split(line,words,2);uint32_t pid=0,limit=0;long r=SF_INVALID;
 if((count==1||count==2)&&decimal_u32(words[0],&pid)&&(count==1||decimal_u32(words[1],&limit)))
  r=sf_thread_limit(pid,limit,count==1?SF_LIMIT_QUERY:SF_LIMIT_SET);
 if(r<0){sf_log("threads: failed code=");sf_number(-r);sf_log("\n");return;}
 long used=sf_thread_limit(pid,0,SF_LIMIT_USED);if(used<0){sf_log("threads: failed code=");sf_number(-used);sf_log("\n");return;}
 sf_log("threads: pid=");sf_number(pid);sf_log(" limit=");sf_number(r);sf_log(" used=");sf_number(used);sf_log("\n");
}
static void cpu_budget_line(char*line){
 char*words[2];int count=sf_arguments_split(line,words,2);uint32_t pid=0,budget=0;long r=SF_INVALID;
 if((count==1||count==2)&&decimal_u32(words[0],&pid)&&(count==1||decimal_u32(words[1],&budget)))
  r=sf_task_cpu_budget(pid,budget,count==1?SF_LIMIT_QUERY:SF_LIMIT_SET);
 if(r<0){sf_log("cpu-budget: failed code=");sf_number(-r);sf_log("\n");return;}
 long used=sf_task_cpu_budget(pid,0,SF_LIMIT_USED);if(used<0){sf_log("cpu-budget: failed code=");sf_number(-used);sf_log("\n");return;}
 sf_log("cpu-budget: pid=");sf_number(pid);sf_log(" limit=");sf_number(r);sf_log(" used=");sf_number(used);sf_log("\n");
}
static void prompt(void){
 const SfSession*s=sf_session_current(sessions);
 if(!s)sf_log("login> ");
 else if(!s->uid)sf_log("fox> ");
 else{sf_log(s->name);sf_log("@fox> ");}
}
static void help_text(void){
 sf_log("help | login <user> [password] | logout | whoami | users | sessions | ls [path] | cat <path> | write <path> <text> | truncate <path> <bytes> | stat <path> | rm <path> | mkdir <path> | rmdir <path> | mv <from> <to>\n");
 sf_log("run <app or installed> [args] | runat <read-only-dir> <app> [args]\nrunenv [NAME=VALUE ...] -- <app> [args] | runenvat <dir> [NAME=VALUE ...] -- <app> [args]\n");
 sf_log("Administrator only: priority <pid> [0..3] | cap-limit <pid> [0..32] | page-limit <pid> [0..4096] | threads <pid> [1..8] | cpu-budget <pid> [0..100] | ipc-stats-test | trust | revoke-key /disk/pkg\n");
 sf_log("install /disk/bin/app.sfk | persist | namespace-status | namespace-crash | namespace-recover | stop echo | start echo | echo-status | echo-crash | echo-hang | echo-bad-reply | echo-bad-op | mkfs /disk | mount /disk | unmount /disk | stop disk | start disk | gui | gfxbench | capacity | capacity-stress [count] | selftest | bench | shutdown\n");
 sf_log("ifconfig | dhcp | ping <ip> | udp <ip> <port> <text> | tcp <ip> <port> <text> | netbench <ip> <port> [count] [bytes] | netrxbench <local_port> <host_port> [count] [ticks] | open <ip> <port> | send <handle> <text> | recv <handle> | close <handle> | conns | stop native | start native | native-status | native-crash | native-hang | native-bad-reply | native-bad-op\n");
}
static void login_attempt(const char*name,const char*password){
 uint32_t id=0;int r=sf_console_login(console_policy,name,password,&id);
 if(r==SF_NO_SPACE){sf_log("login: no free session slot\n");return;}
 if(r){sf_log("login: authentication failed\n");return;}
 const SfSession*s=sf_session_current(sessions);
 sf_log("login: ");sf_log(s->name);sf_log(" uid=");sf_number(s->uid);sf_log(" gid=");sf_number(s->gid);sf_log(" session=");sf_number(id);sf_log(" home=");sf_log(s->home);sf_log("\n");
}
static void login_line(char*args){
 if(!args||!*args){sf_log("login: expected user name\n");return;}
 char*name=args,*p=name;while(*p&&*p!=' ')p++;size_t len=(size_t)(p-name);
 if(len>SF_ACCOUNT_NAME_MAX){sf_log("login: invalid user name\n");return;}
 if(*p){*p=0;char*secret=p+1;while(*secret==' ')secret++;if(*secret){login_attempt(name,secret);return;}}
 memcpy(password_user,name,len+1);password_used=0;memset(password_buffer,0,sizeof(password_buffer));password_pending=1;sf_log("password: ");
}
static void logout_line(void){
 uint32_t ended=0;int r=sf_console_logout(console_policy,&ended);
 if(r){sf_log("logout: no active session\n");return;}
 sf_ns_reap(ns,sf_session_owner(ended));
 sf_log("logout: session ");sf_number(ended);sf_log(" closed\n");
}
static void whoami_line(void){
 const SfSession*s=sf_session_current(sessions);if(!s){sf_log("whoami: no active session\n");return;}
 sf_log("whoami: name=");sf_log(s->name);sf_log(" uid=");sf_number(s->uid);sf_log(" gid=");sf_number(s->gid);
 sf_log(" session=");sf_number(sf_session_active(sessions));sf_log(" home=");sf_log(s->home);sf_log("\n");
}
static void users_line(void){
 for(unsigned i=0;i<accounts->count;i++){char home[SF_ACCOUNT_HOME_MAX+1];const SfAccount*a=&accounts->accounts[i];
  if(sf_account_home(a,home,sizeof(home)))continue;
  sf_log("user: ");sf_log(a->name);sf_log(" uid=");sf_number(a->uid);sf_log(" gid=");sf_number(a->gid);sf_log(" home=");sf_log(home);sf_log("\n");
 }
}
static void sessions_line(void){
 sf_log("sessions: ");sf_number(sf_session_count(sessions));sf_log(" active=");sf_number(sf_session_active(sessions));sf_log("\n");
 for(unsigned i=0;i<SF_SESSION_MAX;i++){const SfSession*s=&sessions->slots[i];if(!s->used)continue;
  sf_log("session: id=");sf_number(i+1);sf_log(" user=");sf_log(s->name);sf_log(" uid=");sf_number(s->uid);
  sf_log(sf_session_active(sessions)==i+1?" active=1\n":" active=0\n");
 }
}
/* 回收图形模块：先停任务，再归还服务端点与模块生命周期状态，
 * 使 gui 可以再次启动同一模块。 */
static void gui_cleanup(void){
 if(probe_pid){
  if(sf_sys(SYS_TASK_STATUS,probe_pid,0,0)==SF_TASK_RUNNING)sf_sys(SYS_KILL,probe_pid,0,0);
  probe_pid=0;
 }
 if(wm_pid){
  if(sf_sys(SYS_TASK_STATUS,wm_pid,0,0)==SF_TASK_RUNNING)sf_sys(SYS_KILL,wm_pid,0,0);
  wm_pid=0;
 }
 if(wm_ep){sf_sys(SYS_CAP_REVOKE,wm_ep,0,0);wm_ep=0;}
 if(wm_slot>=0){sfmod_prepare(&manager,wm_slot);sfmod_stop(&manager,wm_slot);}
}
static int gui_start(void){
 if(wm_slot<0){wm_slot=sfmod_add(&manager,"org.spiritfox.wm",0,0);if(wm_slot<0)return wm_slot;}
 int r=sfmod_start(&manager,wm_slot);if(r)return r;
 wm_ep=sf_sys(SYS_EP_CREATE,0,0,0);if((int)wm_ep<0){r=(int)wm_ep;wm_ep=0;goto fail;}
 int pid=spawn_package("sf-wm.sfmod",wm_ep,RIGHT_RECV);if(pid<0){r=pid;goto fail;}
 wm_pid=(uint32_t)pid;
 long granted=sf_sys(SYS_FB_GRANT,wm_pid,0,0);
 if(granted){r=(int)granted;goto fail;}
 /* 注册演示应用：失败视为图形路径不完整，回收后返回错误。 */
 int probe=spawn_package("sf-gui-probe.sfmod",wm_ep,RIGHT_SEND);if(probe<0){r=probe;goto fail;}
 probe_pid=(uint32_t)probe;
 return 0;
fail:
 if(probe_pid){sf_sys(SYS_KILL,probe_pid,SF_DEVICE_GONE,0);probe_pid=0;}
 if(wm_pid)sf_sys(SYS_KILL,wm_pid,SF_DEVICE_GONE,0);wm_pid=0;
 if(wm_ep){sf_sys(SYS_CAP_REVOKE,wm_ep,0,0);wm_ep=0;}
 sfmod_prepare(&manager,wm_slot);sfmod_stop(&manager,wm_slot);return r;
}
static void gui_ready_log(void){
 /* One SYS_LOG per line: WM can register apps while Root announces ready. */
 char line[64]="GUI: started pid=",digits[10];
 unsigned used=sizeof("GUI: started pid=")-1,count=0;uint32_t value=wm_pid;
 do{digits[count++]=(char)('0'+value%10);value/=10;}while(value);
 while(count)line[used++]=digits[--count];line[used++]='\n';line[used]=0;
 sf_log(line);
}
/* gui：串口按键转发给合成器；Ctrl-] 退出并回到串口 shell。 */
static void gui_line(void){
 if(wm_slot>=0&&manager.modules[wm_slot].state==MOD_ACTIVE){sf_log("gui: busy\n");return;}
 int r=gui_start();
 if(r){sf_log("gui: unavailable code=");sf_number(r<0?-(int64_t)r:r);sf_log("\n");return;}
 /* 指针从屏幕中心开始，同时清掉进入图形前的积压移动。 */
 sf_pointer_reset();
 /* 已就绪日志必须在清队列之后，避免测试/输入方的首个移动被启动清理丢掉。 */
 gui_ready_log();
 for(;;){
  echo_supervise();native_supervise();manager_serve();
  long pointer=sf_pointer_read();
  if(pointer>0){
   /* 合并同一轮询周期内的多个移动包，只转发最新位置，避免逐包全屏重绘。 */
   long latest=pointer;
   for(unsigned i=0;i<64;i++){
    long next=sf_pointer_read();
    if(next<=0)break;
    latest=next;
   }
   SfMessage p;sf_message(&p,OP_WM_POINTER,0);p.handle=(uint64_t)latest;
   if(sf_send(wm_ep,&p)){sf_log("GUI: wm exited\n");break;}
  }
  long key=console_read_input();
  if(key<0){
   if(key==SF_EVENT_OVERFLOW)continue;
   /* 图形模式用很短的等待，保证 PS/2 移动包在 i8042 队列溢出前被取走。 */
   serve_once(1);sf_yield();continue;
  }
  SfMessage m;int stop=key==0x1d;
  sf_message(&m,stop?OP_WM_STOP:OP_WM_INPUT,0);m.length=1;m.data[0]=(uint8_t)key;
  int sent=sf_send(wm_ep,&m);
  if(sent){sf_log("GUI: wm exited\n");break;}
  if(stop)break;
 }
 if(wm_pid){
  /* 给模块留出打印最终状态的时间，再强制回收。 */
  uint64_t until=sf_ticks()+50;
  while(sf_ticks()<until&&sf_sys(SYS_TASK_STATUS,wm_pid,0,0)==SF_TASK_RUNNING)sf_yield();
 }
 gui_cleanup();
 sf_log("GUI: stopped\n");
}
/* U0 图形帧率：启动一次合成器，发送 2 s 有界重绘基准并等待它自行退出。
 * 结果行 "WM BENCH ..." 由 sf-wm 在退出前单次写出；这里只负责生命周期。 */
static void gfx_bench_line(void){
 if(wm_slot>=0&&manager.modules[wm_slot].state==MOD_ACTIVE){sf_log("gfxbench: gui busy\n");return;}
 int r=gui_start();
 if(r){sf_log("gfxbench: unavailable code=");sf_number(r<0?-(int64_t)r:r);sf_log("\n");return;}
 SfMessage m;sf_message(&m,OP_WM_BENCH,++requests);m.mode=200;m.offset=1;
 r=sf_send(wm_ep,&m);
 if(r){sf_log("gfxbench: send failed code=");sf_number(-r);sf_log("\n");gui_cleanup();return;}
 uint64_t until=sf_ticks()+3000;
 while(sf_ticks()<until&&sf_sys(SYS_TASK_STATUS,wm_pid,0,0)==SF_TASK_RUNNING){
  echo_supervise();native_supervise();manager_serve();sf_yield();
 }
 int exited=sf_sys(SYS_TASK_STATUS,wm_pid,0,0)!=SF_TASK_RUNNING;
 gui_cleanup();
 sf_log(exited?"gfxbench: done\n":"gfxbench: timeout\n");
}
static void command(char*line){
 if(!*line)return;
 if(!strcmp(line,"help")){help_text();return;}
 if(!strcmp(line,"login")||!memcmp(line,"login ",6)){login_line(line[5]?line+6:0);return;}
 if(!strcmp(line,"logout")){logout_line();return;}
 if(!strcmp(line,"whoami")){whoami_line();return;}
 if(!strcmp(line,"users")){users_line();return;}
 if(!strcmp(line,"sessions")){sessions_line();return;}
 if(!sf_session_current(sessions)){sf_log("login required; type login <user>\n");return;}
 if(sf_console_authorize(console_policy,line)){sf_log("denied: root session required\n");return;}
 if(!strcmp(line,"rm")||!memcmp(line,"rm ",3))namespace_mutate_line(line+2,0);
 else if(!strcmp(line,"mkdir")||!memcmp(line,"mkdir ",6))namespace_mutate_line(line+5,1);
 else if(!strcmp(line,"rmdir")||!memcmp(line,"rmdir ",6))namespace_mutate_line(line+5,2);
 else if(!strcmp(line,"mv")||!memcmp(line,"mv ",3))namespace_rename_line(line+2);
 else if(!strcmp(line,"stat")||!memcmp(line,"stat ",5))namespace_stat_line(line+4);
 else if(!strcmp(line,"namespace-recovery-test"))namespace_recovery_test();
 else if(!strcmp(line,"persist-quiescence-test"))persist_quiescence_test();
 else if(!strcmp(line,"persist-terminal-test"))persist_terminal_test("");
 else if(!memcmp(line,"persist-terminal-test ",22))persist_terminal_test(line+22);
 else if(!strcmp(line,"persist-candidate-discard"))persist_candidate_discard_test();
 else if(!strcmp(line,"persist-fence-test"))persist_fence_test("");
 else if(!memcmp(line,"persist-fence-test ",19))persist_fence_test(line+19);
 else if(!strcmp(line,"persist-quiescent")){int r=sf_persist_quiescent();if(!r)sf_log("persist: QUIESCENT preflight only\n");else{sf_log("persist: preflight refused code=");sf_number(-r);sf_log("\n");}}
 else if(!strcmp(line,"file-peer-test"))file_peer_test();
 else if(!strcmp(line,"namespace-status"))namespace_status();
 else if(!strcmp(line,"namespace-crash")){int r=sf_storage_namespace_crash();sf_log(r?"namespace: crash refused\n":"namespace: crash injected\n");}
 else if(!strcmp(line,"namespace-recover")){int r=namespace_recover();if(!r)sf_log("namespace: RECOVERED\n");else{sf_log("namespace: recovery refused code=");sf_number(-r);sf_log("\n");}}
 else if(!strcmp(line,"persist"))sf_persist_status();
 else if(!strcmp(line,"dma-test write"))sf_storage_dma_probe(0);
 else if(!strcmp(line,"dma-test read"))sf_storage_dma_probe(1);
 else if(!strcmp(line,"disk-crash")){if(sf_storage_crash_test())sf_log("disk: crash test refused\n");}
 else if(!memcmp(line,"install ",8)){int r=sf_persist_install(line+8);if(!r)sf_log("install: COMMITTED\n");else if(r==1)sf_log("install: UNCHANGED\n");else{sf_log("install: failed code=");sf_number(-r);sf_log("\n");}}
 else if(!strcmp(line,"trust")){trust_show();sf_persist_trust_status();}
 else if(!strcmp(line,"priority-test"))priority_test();
 else if(!strcmp(line,"priority")||!memcmp(line,"priority ",9))priority_line(line+8);
 else if(!strcmp(line,"ipc-stats"))ipc_stats_line();
 else if(!strcmp(line,"ipc-stats-test"))ipc_stats_test();
 else if(!strcmp(line,"threads-test"))threads_test();
#if SF_BOOT_SELFTEST
 else if(!strcmp(line,"thread-capacity-test"))thread_capacity_test();
 else if(!strcmp(line,"spawn-grant-test"))sf_assert(!spawn_grant_selftest(),"SPAWN GRANT TEST PASSED");
#endif
 else if(!strcmp(line,"threads")||!memcmp(line,"threads ",8))threads_line(line+7);
 else if(!strcmp(line,"cpu-budget")||!memcmp(line,"cpu-budget ",11))cpu_budget_line(line+10);
 else if(!strcmp(line,"page-quota-test"))page_quota_test();
 else if(!strcmp(line,"cap-limit-test"))cap_limit_test();
 else if(!strcmp(line,"ipc-cancel-test"))ipc_cancel_test();
 else if(!strcmp(line,"ipc-revocation-test"))ipc_revocation_test();
 else if(!strcmp(line,"ipc-branch-test"))ipc_branch_test();
 else if(!strcmp(line,"persist-candidate-stage"))persist_candidate_stage_test();
 else if(!strcmp(line,"persist-candidate-driver-info"))persist_candidate_driver_info_test();
 else if(!strcmp(line,"persist-reply-owner-test"))persist_reply_owner_test(0);
 else if(!strcmp(line,"persist-reply-owner-test taint"))persist_reply_owner_test(1);
 else if(!strcmp(line,"page-limit")||!memcmp(line,"page-limit ",11))page_limit_line(line+10);
 else if(!strcmp(line,"cap-limit")||!memcmp(line,"cap-limit ",10))cap_limit_line(line+9);
 else if(!memcmp(line,"revoke-key ",11)){int r=sf_persist_revoke(line+11);if(!r)sf_log("revoke: OK\n");else if(r==1)sf_log("revoke: UNCHANGED\n");else{sf_log("revoke: failed code=");sf_number(-r);sf_log("\n");}}
 else if(!strcmp(line,"modules")){sf_log("sf-init ACTIVE pinned; sf-native ");sf_log(manager.modules[runtime_slot].state==MOD_ACTIVE?"ACTIVE":"STOPPED");sf_log("; echo ");sf_log(manager.modules[echo_slot].state==MOD_ACTIVE?"ACTIVE\n":"STOPPED\n");}
 else if(!strcmp(line,"echo")){sf_log(echo_call(echo_ep,echo_pid)==0?"echo: ping\n":"echo: service unavailable\n");}
 else if(!strcmp(line,"ifconfig"))net_status();
 else if(!memcmp(line,"netechobench ",13))net_echo_bench_line(line+13);
 else if(!strcmp(line,"dhcp"))net_dhcp_line();
 else if(!memcmp(line,"ping ",5))net_ping_line(line+5);
 else if(!memcmp(line,"udp ",4))net_packet_line(line+4,OP_NET_UDP,"udp");
 else if(!memcmp(line,"tcp ",4))net_packet_line(line+4,OP_NET_TCP,"tcp");
 else if(!memcmp(line,"netbench ",9))net_bench_line(line+9);
 else if(!memcmp(line,"netrxbench ",11))net_rx_bench_line(line+11);
 else if(!memcmp(line,"open ",5))net_conn_line(line+5,OP_NET_OPEN);
 else if(!memcmp(line,"send ",5))net_conn_line(line+5,OP_NET_SEND);
 else if(!memcmp(line,"recv ",5))net_conn_line(line+5,OP_NET_RECV);
 else if(!memcmp(line,"close ",6))net_conn_line(line+6,OP_NET_CLOSE);
 else if(!strcmp(line,"conns"))net_conns_line();
 else if(!memcmp(line,"run ",4))run_line(line+4,0);
 else if(!memcmp(line,"runat ",6))run_line(line+6,1);
 else if(!memcmp(line,"runenv ",7))run_environment_line(line+7,0);
 else if(!memcmp(line,"runenvat ",9))run_environment_line(line+9,1);
 else if(!memcmp(line,"truncate ",9)){char*path=line+9,*text=path;while(*text&&*text!=' ')text++;uint64_t bytes=0;int r=SF_INVALID;uint32_t uid,gid,owner;
  if(session_identity(&uid,&gid,&owner))r=SF_DENIED;
  else if(*text){*text++=0;r=parse_size(text,&bytes);if(!r){int h=shell_open(path,OPEN_WRITE);r=h<0?h:sf_ns_truncate(ns,owner,h,bytes);if(h>=0)sf_ns_close(ns,owner,h);}}
  if(!r)sf_log("truncate: OK\n");else{sf_log("truncate: failed code=");sf_number(-r);sf_log("\n");}}
 else if(!strcmp(line,"unmount /disk")){int r=sf_storage_unmount();sf_log(!r?"disk: UNMOUNTED\n":"disk: unmount refused\n");}
 else if(!strcmp(line,"mkfs /disk")){int r=sf_storage_format();if(!r)r=sf_storage_mount();if(!r)sf_log("mkfs: OK\ndisk: MOUNTED\n");else{sf_log("mkfs: failed code=");sf_number(-r);sf_log("\n");}}
 else if(!strcmp(line,"mount /disk")){int r=sf_storage_mount();if(!r&&!sf_storage_sfrw()&&sf_storage_writable()){sf_persist_attach();r=sf_persist_mount(ns);}sf_log(!r?"disk: MOUNTED\n":"disk: mount refused\n");}
 else if(!strcmp(line,"stop disk")){int r=sf_storage_stop();sf_log(!r?"disk: STOPPED\n":"disk: stop refused\n");}
 else if(!strcmp(line,"start disk")){int r=sf_storage_start();if(!r)sf_persist_attach();sf_log(!r?"disk: ACTIVE\n":"disk: start refused\n");}
 else if(!strcmp(line,"channel-test")){channel_test(0);}
 else if(!strcmp(line,"echo-channel-test")){channel_test(1);}
 else if(!strcmp(line,"echo-capacity-test")){echo_capacity_test();}
 else if(!strcmp(line,"native-status"))native_status();
 else if(!strcmp(line,"native-capacity-test"))native_capacity_test();
 else if(!strcmp(line,"capacity"))capacity_line();
 else if(!strcmp(line,"capacity-stress"))capacity_stress_line(0);
 else if(!strncmp(line,"capacity-stress ",16))capacity_stress_line(line+16);
 else if(!strcmp(line,"native-drain-test"))native_drain_test();
 else if(!strcmp(line,"cpu-state-test")){
  int a=launch_app("fpprobe.sfk"),b=launch_app("fpprobe.sfk");
  sf_assert(a>0&&b>0&&sf_sys(SYS_TASK_STATUS,a,0,0)==SF_TASK_RUNNING&&sf_sys(SYS_TASK_STATUS,b,0,0)==SF_TASK_RUNNING,"two CPU state probes overlap");
  int ar=wait_app(a),br=wait_app(b);sf_assert(!ar&&!br,"interleaved private x87/MMX/SSE contexts");sf_log("CPU STATE PAIR PASSED\n");
 }
 else if(!strcmp(line,"native-crash")){int r=native_watch.state==SF_SUP_RUNNING&&runtime_pid?sf_sys(SYS_KILL,runtime_pid,SF_DEVICE_GONE,0):SF_STALE_HANDLE;sf_log(!r?"native: crash injected\n":"native: crash refused\n");}
 else if(!strcmp(line,"native-hang")||!strcmp(line,"native-bad-reply")||!strcmp(line,"native-bad-op")){
  unsigned mode=!strcmp(line,"native-hang")?1:!strcmp(line,"native-bad-reply")?2:3;SfMessage m;sf_message(&m,OP_NATIVE_DIAGNOSTIC,++requests);m.mode=mode;
  int r=native_watch.state==SF_SUP_RUNNING?sf_send(runtime_ep,&m):SF_STALE_HANDLE;sf_log(r?"native: injection refused\n":mode==1?"native: hang injected\n":mode==2?"native: bad reply injected\n":"native: bad opcode injected\n");
 }
 else if(!strcmp(line,"stop native")){int r=native_stop_service();if(!r)sf_supervisor_disable(&native_watch);sf_log(!r?"native: STOPPED\n":"native: BUSY\n");}
 else if(!strcmp(line,"start native")){int r=native_start_service();if(!r){sf_supervisor_enable(&native_watch,sf_ticks(),1);native_health_at=echo_after(sf_ticks(),100);}else if(r!=SF_INVALID)sf_supervisor_disable(&native_watch);sf_log(!r?"native: ACTIVE\n":manager.modules[runtime_slot].state==MOD_DRAINING?"native: draining\n":r==SF_INVALID?"native: already active\n":"native: spawn failed\n");}
 else if(!strcmp(line,"echo-status"))echo_status();
 else if(!strcmp(line,"echo-hang")||!strcmp(line,"echo-bad-reply")||!strcmp(line,"echo-bad-op")){
  unsigned mode=!strcmp(line,"echo-hang")?1:!strcmp(line,"echo-bad-reply")?2:3;SfMessage m;sf_message(&m,OP_ECHO_DIAGNOSTIC,++requests);m.mode=mode;
  int r=echo_watch.state==SF_SUP_RUNNING?sf_send(echo_ep,&m):SF_STALE_HANDLE;
  sf_log(r?"echo: injection refused\n":mode==1?"echo: hang injected\n":mode==2?"echo: bad reply injected\n":"echo: bad opcode injected\n");
 }
 else if(!strcmp(line,"echo-crash")){int r=echo_pid&&echo_peer(echo_pid)?sf_sys(SYS_KILL,echo_pid,SF_DEVICE_GONE,0):SF_STALE_HANDLE;sf_log(!r?"echo: crash injected\n":"echo: crash refused\n");}
 else if(!strcmp(line,"stop echo")){int r=manager.modules[echo_slot].state==MOD_STOPPED?0:echo_stop_service();if(!r)sf_supervisor_disable(&echo_watch);sf_log(!r?"echo: STOPPED\n":"echo: BUSY\n");}
 else if(!strcmp(line,"start echo")){int r=echo_start_service();if(!r){uint64_t now=sf_ticks();sf_supervisor_enable(&echo_watch,now,1);echo_health_at=echo_after(now,100);}else if(r!=SF_INVALID)sf_supervisor_disable(&echo_watch);sf_log(!r?"echo: ACTIVE\n":r==SF_INVALID?"echo: already active\n":"echo: spawn failed\n");}
 else if(!strcmp(line,"ls")||!memcmp(line,"ls ",3)){const char*p=line[2]?line+3:"/";uint32_t uid,gid,owner;int h=session_identity(&uid,&gid,&owner)?SF_DENIED:shell_open(p,1);char out[256];long n=h<0?h:sf_ns_enumerate(ns,owner,h,out,sizeof(out));if(n>=0)console_write(out,n);else sf_log("ls: error\n");if(h>=0)sf_ns_close(ns,owner,h);}
 else if(!memcmp(line,"cat ",4)){uint32_t uid,gid,owner;int h=session_identity(&uid,&gid,&owner)?SF_DENIED:shell_open(line+4,1);char out[256];
  if(h<0)sf_log("cat: error\n");else{for(unsigned page=0;page<16;page++){long n=sf_ns_read(ns,owner,h,out,sizeof(out));if(n<0){sf_log("cat: error\n");break;}if(!n)break;console_write(out,n);}sf_ns_close(ns,owner,h);}}
 else if(!memcmp(line,"write ",6)){char*p=line+6,*text=p;while(*text&&*text!=' ')text++;uint32_t uid,gid,owner;int ir=session_identity(&uid,&gid,&owner);
  if(ir)sf_log("write: error\n");else if(*text){*text++=0;int h=shell_open(p,2);if(h==SF_NOT_FOUND){sf_ns_create_owned(ns,p,NODE_FILE,0,uid,gid,0644);h=shell_open(p,2);}long n=h<0?h:sf_ns_write(ns,owner,h,text,strlen(text));sf_log(n>=0?"write: OK\n":"write: error\n");if(h>=0)sf_ns_close(ns,owner,h);}else sf_log("write: expected path and text\n");}
 else if(!strcmp(line,"gui")){gui_line();}
 else if(!strcmp(line,"gfxbench")){gfx_bench_line();}
 else if(!strcmp(line,"selftest")){if(!sf_ns_client_healthy()){sf_log("namespace: unavailable; use namespace-recover\n");return;}object_tests();sf_assert(!echo_call(echo_ep,echo_pid),"shell echo health");sf_log("SELFTEST OK\n");}
 else if(!strcmp(line,"bench")){ipc_bench();}
 else if(!strcmp(line,"shutdown")){sf_log("SHUTDOWN OK\n");sf_sys(SYS_SHUTDOWN,0,0,0);}
 else if(*line)sf_log("unknown command; type help\n");
}
/* S2 兼容验收：静态 PIE hello 经启动 stub 与最小翻译器输出并退出，随后用
 * 探针覆盖注册边界、未注册 0x81 与嵌套上行调用。所有夹具都随 sf-init 内嵌，
 * 不依赖磁盘或捆绑包。 */
extern const uint8_t __sf_linux_hello_start[],__sf_linux_hello_end[];
extern const uint8_t __sf_linux_stub_start[],__sf_linux_stub_end[];
extern const uint8_t __sf_linux_probe_start[],__sf_linux_probe_end[];
extern const uint8_t __sf_linux_translator_start[],__sf_linux_translator_end[];
extern const uint8_t __sf_linux_true_start[],__sf_linux_true_end[];
extern const uint8_t __sf_linux_false_start[],__sf_linux_false_end[];
extern const uint8_t __sf_linux_echo_start[],__sf_linux_echo_end[];
extern const uint8_t __sf_linux_seq_start[],__sf_linux_seq_end[];
extern const uint8_t __sf_linux_cat_start[],__sf_linux_cat_end[];
extern const uint8_t __sf_linux_wc_start[],__sf_linux_wc_end[];
extern const uint8_t __sf_linux_ls_start[],__sf_linux_ls_end[];
extern const uint8_t __sf_linux_sysprobe_start[],__sf_linux_sysprobe_end[];
extern const uint8_t __sf_linux_thread_start[],__sf_linux_thread_end[];
extern const uint8_t __sf_linux_musl_hello_start[],__sf_linux_musl_hello_end[];
extern const uint8_t __sf_linux_musl_libc_start[],__sf_linux_musl_libc_end[];
extern const uint8_t __sf_linux_musl_libm_start[],__sf_linux_musl_libm_end[];
static uint64_t lx_stage,lx_stage_bytes;
static uint8_t lx_data[SF_PAGE] __attribute__((aligned(4096)));
/* 追加兼容代码段与数据页：代码段紧接 Linux 映像，数据页固定在其后一页。
 * 数据页首两个 qword 由调用方写入（入口绝对地址、或探针参数）；blob 的
 * 数据段偏移由构建期从链接结果读出，S2 stub 使用 0x1000，S3 翻译器使用 0x10000。 */
static int linux_compat_append(SfLoadPlan*plan,const uint8_t*blob,uint64_t text_bytes,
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
static int linux_compat_spawn(const uint8_t*blob,uint64_t text_bytes,int mode,uint64_t foreign,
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
static int linux_compat_spawn_tool(const uint8_t*image,size_t image_bytes,const char*label){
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
static void linux_dynamic_objects(SfLinuxObject*objs){
 objs[0]=(SfLinuxObject){"hello",__sf_linux_musl_hello_start,
   (size_t)(__sf_linux_musl_hello_end-__sf_linux_musl_hello_start),sf_linux_musl_hello_digest};
 objs[1]=(SfLinuxObject){"libc.so",__sf_linux_musl_libc_start,
   (size_t)(__sf_linux_musl_libc_end-__sf_linux_musl_libc_start),sf_linux_musl_libc_digest};
 objs[2]=(SfLinuxObject){"libm.so",__sf_linux_musl_libm_start,
   (size_t)(__sf_linux_musl_libm_end-__sf_linux_musl_libm_start),sf_linux_musl_libm_digest};
}
static int linux_dynamic_load(SfLinuxObject*objs,unsigned count,SfLoadPlan*plan,SfLinuxInfo*info){
 void*staging=stage_grow(&lx_stage,&lx_stage_bytes,SF_IMAGE_MAX);
 if(!staging)return SF_NO_SPACE;
 return sf_linux_image_load(objs,count,SF_PIE_MIN,staging,SF_IMAGE_MAX,plan,info,0);
}
/* 以 S3 工具相同的命名空间与端点授权启动已装载计划，并等待退出。翻译器
 * 的 io_init 要求有效的 manager/service，console 写又经文件 RPC 回到 init，
 * 因此必须创建回复端点、授权 fs_ep、登记子进程供 serve_once 转发。 */
static int linux_compat_run_plan(SfLoadPlan*plan,uint64_t entry_abs,const char*label,int expected){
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
/* 启动 Logo：移植自宏内核阶段 shell_init 的开机画面，自检完成后显示 2 秒。 */
static const char*const boot_logo[]={
"                               *****                      ******",
"                              *+++++++++++          ++++++++++++*",
"                              +++++===========++=========++++++++",
"                             +++==============++++===========+++++",
"                             +=======::=================:=======++",
"                             ====::::======================:=====+",
"                              ==:::===::============::=======::===",
"                              =====:::::::::::::::::::::::=======",
"                              ==::::::::::::::::::::::::::::::::=",
"                                        .:::::::::::::.",
"                                           .:::::::.          ..",
"                              ++++++++++++   .:+:.     =:      ...",
"                             ++++++++++++===        :::::::=   ....",
"                             +****+++++++=====     :::::==      .",
"                             ******++++++=======    ==",
"                              ****++++++======::==",
"                                *+++++++======:::::::..      ...",
"                                  ++++++=======::::::::::::==",
"                                        +++=============",
0};
static void boot_splash(void){
 for(unsigned i=0;boot_logo[i];i++){sf_log(boot_logo[i]);sf_log("\n");}
 uint64_t until=sf_ticks()+10;while(sf_ticks()<until)sf_yield();
}
long sf_main(const SfBootArgs*a,size_t size){
 sf_log("[INIT] entered ring 3\n");
 boot=a;if(size!=sizeof(*a)||a->abi_major!=1||!a->bundle)return SF_INVALID;
 if(sf_trust_init(&sf_trust,&sf_trust_store))return SF_INVALID;
 sf_log("[INIT] trust ok\n");
 sf_log("[INIT] sf-init.sfmod in ring 3; services live outside Core 0\n");manager_ep=sf_sys(SYS_EP_CREATE,0,0,0);fs_ep=sf_sys(SYS_EP_CREATE,0,0,0);manager_reply=sf_sys(SYS_EP_CREATE,0,0,0);sf_assert(manager_ep>0&&fs_ep>0&&manager_reply>0,"manager, file service and lifecycle reply channels allocated");
 int init=sfmod_add(&manager,"org.spiritfox.init",0,1);sfmod_start(&manager,init);runtime_slot=sfmod_add(&manager,"org.spiritfox.native",0,0);
 echo_slot=sfmod_add(&manager,"org.spiritfox.echo",0,0);sfmod_start(&manager,echo_slot);echo_ep=sf_sys(SYS_EP_CREATE,0,0,0);echo_pid=spawn_echo("echo.sfmod",echo_ep,RIGHT_RECV);sf_assert((int)echo_pid>0,"verified echo.sfmod staged in private address space");
 if(SF_BOOT_SELFTEST){lifecycle_rpc_test();lifecycle_tests();}
 sf_storage_init(&manager,sf_ns_default(),spawn_storage_package);sf_assert(!namespace_setup(),"namespace service and volatile tree initialized");identity_setup();if(SF_BOOT_SELFTEST)object_tests();sf_assert(!native_start_service(),"native runtime module active");sf_assert((int)runtime_reply>0,"runtime replies have an isolated endpoint");if(SF_BOOT_SELFTEST)runtime_tests();
 int storage=sf_storage_start();if(!storage)for(;;){storage=sf_storage_mount();if(!storage)break;int next=sf_storage_restart_next();if(next){storage=next;break;}storage=0;}
 if(storage){sf_log("STORAGE UNAVAILABLE code=");sf_number(-storage);sf_log("\n");}
 else if(!sf_storage_sfrw()){if(SF_BOOT_SELFTEST)sf_storage_tests();if(sf_storage_writable()){int r=sf_persist_start(spawn_storage_package);if(r){sf_log("PERSIST SPAWN FAILED code=");sf_number(-r);sf_log("\n");}r=sf_persist_mount(ns);if(r){sf_log("PERSIST UNAVAILABLE code=");sf_number(-r);sf_log("\n");}else if(SF_BOOT_SELFTEST)sf_storage_write_tests();}if(SF_BOOT_SELFTEST){int ep=sf_sys(SYS_EP_CREATE,0,0,0);int disk_module=spawn_echo("/disk/modules/disk-echo.sfmod",ep,RIGHT_RECV);
  if(disk_module>0){int slot=sfmod_add(&manager,"org.spiritfox.disk-echo",0,0);sf_assert(slot>=0&&!sfmod_start(&manager,slot)&&!echo_call(ep,disk_module),"signed sfmod loaded from disk without bundle fallback");sfmod_prepare(&manager,slot);sfmod_stop(&manager,slot);sf_sys(SYS_KILL,disk_module,0,0);echo_forget(disk_module);sfmod_unload(&manager,slot);}else{sf_log("DISK PACKAGE REJECTED module code=");sf_number(-disk_module);sf_log("\n");}sf_sys(SYS_CAP_REVOKE,ep,0,0);
  int app=launch_app("/disk/bin/diskhello.sfk");if(app>0)sf_assert(wait_app(app)==0,"signed disk application runs through native runtime");else{sf_log("DISK PACKAGE REJECTED app code=");sf_number(-app);sf_log("\n");}}}
 {int net=net_start();if(!net)sf_log("net: READY\n");else if(net!=SF_NOT_FOUND){sf_log("NET UNAVAILABLE code=");sf_number(-net);sf_log("\n");}}
 {int usb=usb_start();if(!usb)sf_log("usb: READY\n");else if(usb!=SF_NOT_FOUND){sf_log("USB UNAVAILABLE code=");sf_number(-usb);sf_log("\n");}}
 sf_assert(!sf_supervisor_init(&echo_watch,3,25,1000),"echo restart policy configured");sf_supervisor_enable(&echo_watch,sf_ticks(),1);echo_health_at=echo_after(sf_ticks(),100);
 sf_assert(!sf_supervisor_init(&native_watch,3,25,1000),"native restart policy configured");sf_supervisor_enable(&native_watch,sf_ticks(),1);native_health_at=echo_after(sf_ticks(),100);
 if(SF_BOOT_SELFTEST)linux_compat_tests(storage==0&&!sf_storage_sfrw());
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
