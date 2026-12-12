/* sf-init：/proc、/sys、/net 只读投影。 */
#include "init_internal.h"
/* Read-only system projections: JSON-free text generated at read time from
 * authorized kernel snapshots. They add no new kernel authority and consume
 * no cached payload, so /proc and /sys stay small and revocable. */
#define PROJECTION_CAP 1024
enum { PROJECTION_UPTIME=1,PROJECTION_IPC_STATS,PROJECTION_SELF_STATUS,PROJECTION_CHILDREN,
 PROJECTION_MODULES=10,PROJECTION_DEVICES,PROJECTION_DMA,
 PROJECTION_NET_INFO=20,PROJECTION_NET_CONNECTIONS,PROJECTION_BOOTLOG=30 };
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
/* 启动日志清单由内核快照给出，不占用 projection_payload 的固定 1 KiB 容量。 */
static uint8_t bootlog_payload[SF_BOOTLOG_BYTES];
static long projection_read_bootlog(uint64_t offset,void*out,size_t bytes){
 long n=sf_bootlog((char*)bootlog_payload,sizeof(bootlog_payload));
 if(n<0)return n;
 if(offset>=(uint64_t)n)return 0;
 size_t available=(size_t)n-(size_t)offset;if(bytes>available)bytes=available;
 memcpy(out,bootlog_payload+offset,bytes);return(long)bytes;
}
static long projection_read(unsigned id,uint64_t offset,void*out,size_t bytes){
 if(!out)return SF_INVALID;if(id==PROJECTION_BOOTLOG)return projection_read_bootlog(offset,out,bytes);
 projection_build(id);if(offset>=projection_used)return 0;
 size_t available=projection_used-(size_t)offset;if(bytes>available)bytes=available;memcpy(out,projection_payload+offset,bytes);return(long)bytes;
}
int projection_setup(void){
 int r=sf_ns_create(ns,"/proc/self",NODE_DIR,0);if(r)return r;
 const struct {const char*path;unsigned id;} nodes[]={
  {"/proc/uptime",PROJECTION_UPTIME},{"/proc/ipc-stats",PROJECTION_IPC_STATS},
  {"/proc/self/status",PROJECTION_SELF_STATUS},{"/proc/children",PROJECTION_CHILDREN},
  {"/proc/bootlog",PROJECTION_BOOTLOG},
  {"/sys/modules",PROJECTION_MODULES},{"/sys/devices",PROJECTION_DEVICES},{"/sys/dma",PROJECTION_DMA},
  {"/net/info",PROJECTION_NET_INFO},{"/net/connections",PROJECTION_NET_CONNECTIONS}
 };
 for(unsigned i=0;i<sizeof(nodes)/sizeof(*nodes);i++){r=sf_ns_project(ns,nodes[i].path,nodes[i].id);if(r)return r;}
 sf_ns_projection_backend(ns,projection_read);
 const char*dirs[]={"/proc","/proc/self","/sys","/net"};
 for(unsigned i=0;i<sizeof(dirs)/sizeof(*dirs);i++){r=sf_ns_protect(ns,dirs[i]);if(r)return r;}
 return sf_ns_client_healthy()?0:SF_DEVICE_GONE;
}
