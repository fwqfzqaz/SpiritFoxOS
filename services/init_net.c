/* sf-init：网络服务启动与网络命令。 */
#include "init_internal.h"
int net_slot=-1;uint32_t net_pid,net_ep,net_reply;int net_ready,net_dhcp;SfNetInfo net_info;
int net_call(SfMessage*m){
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
int net_start(void){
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
void net_status(void){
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
void net_dhcp_line(void){
 if(!net_ready){sf_log("dhcp: net DOWN\n");return;}
 SfMessage m;sf_message(&m,OP_NET_DHCP,1);int r=net_call(&m);
 if(r||m.length!=sizeof(SfNetInfo)){sf_log("dhcp: failed code=");sf_number(r<0?-r:r);sf_log("\n");return;}
 SfNetInfo info;memcpy(&info,m.data,sizeof(info));net_info=info;net_dhcp=(int)m.mode;
 char ip[16],gateway[16],mask[16];sf_net_format_ipv4(info.ip,ip);sf_net_format_ipv4(info.gateway,gateway);sf_net_format_ipv4(info.netmask,mask);
 sf_log(net_dhcp==1?"dhcp: LEASED ip=":"dhcp: STATIC FALLBACK ip=");sf_log(ip);sf_log(" gateway=");sf_log(gateway);sf_log(" netmask=");sf_log(mask);sf_log("\n");
}
void net_ping_line(char*line){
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
void net_echo_bench_line(const char*text){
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
void net_packet_line(char*line,uint32_t opcode,const char*name){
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
void net_bench_line(char*line){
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
void net_rx_bench_line(char*line){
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
void net_conn_line(char*line,uint32_t opcode){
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
void net_conns_line(void){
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
