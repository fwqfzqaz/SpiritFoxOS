/* Legacy virtio-net in ring 3: two queues, bounded ARP, ICMP, UDP, DHCP and
 * one-shot TCP exchanges. The driver asks the kernel for the device INTx and
 * blocks on SYS_IRQ_WAIT; if the IOAPIC route is unavailable it falls back to
 * yielding/polling. The kernel owns device authorization and the DMA arena.
 */
#include "libsf.h"
#include "net.h"
#include "virtio.h"
#define RX_BUFFERS 16u
#define NET_HDR 10u /* Legacy virtio_net_hdr precedes every frame. */
static const SfBootArgs*boot;
static uint8_t our_mac[6],target_mac[6];
static uint16_t qsize[2],q_avail_idx[2],q_used_idx[2];
static uint32_t q_desc[2],q_avail[2],q_used[2];
static uint32_t rx_offset,tx_offset;
static int online;
static uint32_t rx_frames,tx_frames;
static uint8_t incoming[SF_NET_FRAME_MAX];
static uint32_t our_ip,gateway,netmask,dhcp_server;
static int dhcp_mode; /* 0 none, 1 leased, 2 static fallback. */
static int irq_mode,irq_logged;static uint32_t irq_hits;
static int dhcp_acquire(void);
static void conn_reset_all(void);
static void barrier(void){__atomic_thread_fence(__ATOMIC_SEQ_CST);}
static uint32_t round_page(uint32_t value){return(value+4095u)&~4095u;}
static long io(unsigned offset,unsigned width,int write,uint32_t value){
 if(offset>64u-width||(width!=1&&width!=2&&width!=4))return SF_INVALID;
 return sf_sys(SYS_PORT_IO,boot->device_io+offset,width|(write?256u:0),value);
}
static int reset(void){if(irq_mode){sf_sys(SYS_IRQ_RELEASE,0,0,0);irq_mode=0;}online=0;conn_reset_all();return(int)sf_sys(SYS_DEVICE_RELEASE,0,0,0);}
/* 等待设备事件：中断可用时阻塞一个滴答并统计唤醒；否则退化为协作让出。
 * 一个滴答的超时保证中断未投递时仍能回到队列轮询。 */
static void wait_irq(void){
 if(!irq_mode){sf_yield();return;}
 long r=sf_sys(SYS_IRQ_WAIT,1,0,0);
 if(r==0){irq_hits++;if(!irq_logged){irq_logged=1;sf_log("[NET] interrupt-driven\n");}}
}
static int setup_queue(unsigned index,uint32_t base){
 if(io(14,2,1,index))return SF_DEVICE_GONE;
 long size=io(12,2,0,0);if(size<3||size>256||(size&(size-1)))return SF_BAD_FORMAT;
 uint32_t used=(16u*(uint32_t)size+6u+2u*(uint32_t)size+4095u)&~4095u;
 if(base>SF_DMA_BYTES||used+6u+8u*(uint32_t)size>SF_DMA_BYTES-base)return SF_BAD_FORMAT;
 qsize[index]=(uint16_t)size;q_desc[index]=base;q_avail[index]=base+16u*(uint32_t)size;q_used[index]=base+used;
 memset((void*)(SF_DMA+base),0,used+6u+8u*(uint32_t)size);
 /* avail->flags=1 抑制设备中断（轮询模式）；中断路由可用时置 0 允许 INTx。 */
 *(volatile uint16_t*)(SF_DMA+q_avail[index])=irq_mode?0:1;q_avail_idx[index]=0;q_used_idx[index]=0;return 0;
}
static int start(void){
 if(!boot||online)return SF_BUSY;
 if(!boot->device_io||boot->dma_virtual!=SF_DMA||!boot->dma_physical||(boot->dma_physical&4095))return SF_DENIED;
 if(boot->device_rights&SF_DEVICE_MODERN)return SF_DENIED;
 if(io(18,1,1,0)||io(18,1,0,0)!=0)return SF_DEVICE_GONE;
 if(io(18,1,1,1)||io(18,1,1,3))return SF_DEVICE_GONE;
 /* 先取得 INTx 再建立队列：avail->flags 需要据此决定是否抑制中断。 */
 long line=sf_sys(SYS_IRQ_ACQUIRE,0,0,0);irq_mode=line>=0;
 long features=io(0,4,0,0);if(features<0)return(int)features;
 if(!(features&(1u<<5)))return SF_DENIED;
 if(io(4,4,1,1u<<5))return SF_DEVICE_GONE;
 for(unsigned i=0;i<6;i++){long v=io(0x14+i,1,0,0);if(v<0)return(int)v;our_mac[i]=(uint8_t)v;}
 int r=setup_queue(0,0);if(r)return r;
 if(io(8,4,1,(uint32_t)(boot->dma_physical>>12)))return SF_DEVICE_GONE;
 uint32_t q1base=round_page(q_used[0]+6u+8u*qsize[0]);
 r=setup_queue(1,q1base);if(r)return r;
 if(io(8,4,1,(uint32_t)((boot->dma_physical+q1base)>>12)))return SF_DEVICE_GONE;
 rx_offset=round_page(q_used[1]+6u+8u*qsize[1]);
 uint32_t end=rx_offset+RX_BUFFERS*SF_NET_FRAME_MAX;
 tx_offset=round_page(end);
 if(tx_offset+SF_NET_FRAME_MAX>SF_DMA_BYTES)return SF_NO_SPACE;
 SfVirtqDescriptor*d=(void*)(SF_DMA+q_desc[0]);
 for(unsigned i=0;i<RX_BUFFERS;i++)d[i]=(SfVirtqDescriptor){boot->dma_physical+rx_offset+i*SF_NET_FRAME_MAX,SF_NET_FRAME_MAX,2,0};
 volatile uint16_t*avail=(void*)(SF_DMA+q_avail[0]);
 for(unsigned i=0;i<RX_BUFFERS;i++)avail[2+i]=(uint16_t)i;
 q_avail_idx[0]=RX_BUFFERS;barrier();avail[1]=RX_BUFFERS;barrier();
 if(io(16,2,1,0))return SF_DEVICE_GONE;
 barrier();if(io(18,1,1,7)||io(18,1,0,0)!=7)return SF_DEVICE_GONE;
 online=1;
 return dhcp_acquire();
}
static int receive(unsigned*length){
 if(!online)return SF_DEVICE_GONE;
 volatile uint16_t*used=(void*)(SF_DMA+q_used[0]);
 if(used[1]==q_used_idx[0])return SF_WOULD_BLOCK;
 uint16_t slot=q_used_idx[0]%qsize[0];
 volatile uint32_t*entry=(void*)(SF_DMA+q_used[0]+4u+8u*(uint32_t)slot);
 uint32_t id=entry[0],bytes=entry[1];
 if(id>=RX_BUFFERS||bytes>SF_NET_FRAME_MAX||bytes<NET_HDR){online=0;return SF_BAD_FORMAT;}
 uint32_t payload=bytes-NET_HDR;
 memcpy(incoming,(const void*)(SF_DMA+rx_offset+id*SF_NET_FRAME_MAX+NET_HDR),payload);
 SfVirtqDescriptor*d=(void*)(SF_DMA+q_desc[0]);
 d[id]=(SfVirtqDescriptor){boot->dma_physical+rx_offset+id*SF_NET_FRAME_MAX,SF_NET_FRAME_MAX,2,0};
 volatile uint16_t*avail=(void*)(SF_DMA+q_avail[0]);
 avail[2+(q_avail_idx[0]%qsize[0])]=(uint16_t)id;barrier();q_avail_idx[0]++;avail[1]=q_avail_idx[0];barrier();
 q_used_idx[0]++;rx_frames++;
 if(io(16,2,1,0)){online=0;return SF_DEVICE_GONE;}
 *length=payload;return 0;
}
static int transmit(const uint8_t*frame,unsigned bytes){
 if(!online)return SF_DEVICE_GONE;if(bytes>SF_NET_FRAME_MAX-NET_HDR)return SF_INVALID;
 uint8_t*buffer=(void*)(SF_DMA+tx_offset);memset(buffer,0,NET_HDR);memcpy(buffer+NET_HDR,frame,bytes);
 SfVirtqDescriptor*d=(void*)(SF_DMA+q_desc[1]);
 d[0]=(SfVirtqDescriptor){boot->dma_physical+tx_offset,bytes+NET_HDR,0,0};barrier();
 volatile uint16_t*avail=(void*)(SF_DMA+q_avail[1]);
 avail[2+(q_avail_idx[1]%qsize[1])]=0;barrier();q_avail_idx[1]++;avail[1]=q_avail_idx[1];barrier();
 if(io(16,2,1,1)){online=0;return SF_DEVICE_GONE;}
 volatile uint16_t*used=(void*)(SF_DMA+q_used[1]);
 uint64_t deadline=sf_ticks()+10;
 while(used[1]==q_used_idx[1]){if(sf_ticks()>=deadline){online=0;return SF_TIMEOUT;}wait_irq();}
 q_used_idx[1]=used[1];tx_frames++;return 0;
}
static int wait_dhcp(uint32_t xid,uint8_t type,uint32_t*ip,uint32_t*gw,uint32_t*mask,uint32_t*server,unsigned timeout){
 uint64_t deadline=sf_ticks()+timeout;
 for(;;){unsigned bytes;int r=receive(&bytes);
  if(!r){if(sf_net_parse_dhcp(incoming,bytes,xid,type,ip,gw,mask,server))return 0;}
  else if(r!=SF_WOULD_BLOCK)return r;
  if(sf_ticks()>=deadline)return SF_TIMEOUT;wait_irq();}
}
/* Bounded DHCP lease acquisition: DISCOVER/OFFER then REQUEST/ACK. */
static int dhcp_acquire(void){
 uint32_t xid=0x5346d001u^(uint32_t)sf_ticks();uint8_t frame[SF_NET_FRAME_MAX];unsigned total;int r=SF_TIMEOUT;
 uint32_t offered=0,server=0,ip=0,gw=0,mask=0;
 for(unsigned attempt=0;attempt<3&&r!=SF_DEVICE_GONE;attempt++){
  total=sf_net_build_dhcp(frame,our_mac,xid,SF_NET_DHCP_DISCOVER,0,0);if(!total)return SF_INVALID;
  r=transmit(frame,total);if(r)break;
  r=wait_dhcp(xid,SF_NET_DHCP_OFFER,&offered,&gw,&mask,&server,20);if(!r)break;if(r!=SF_TIMEOUT)break;
 }
 if(r==SF_TIMEOUT){dhcp_mode=2;our_ip=SF_NET_IPV4_LEN;gateway=SF_NET_GATEWAY;netmask=SF_NET_NETMASK;dhcp_server=0;return 0;}
 if(r)return r;
 if(!server)server=SF_NET_GATEWAY;
 for(unsigned attempt=0;attempt<3;attempt++){
  total=sf_net_build_dhcp(frame,our_mac,xid,SF_NET_DHCP_REQUEST,offered,server);if(!total)return SF_INVALID;
  r=transmit(frame,total);if(r)break;
  r=wait_dhcp(xid,SF_NET_DHCP_ACK,&ip,&gw,&mask,&server,20);if(!r)break;if(r!=SF_TIMEOUT)break;
 }
 if(r==SF_TIMEOUT){dhcp_mode=2;our_ip=SF_NET_IPV4_LEN;gateway=SF_NET_GATEWAY;netmask=SF_NET_NETMASK;dhcp_server=0;return 0;}
 if(r)return r;
 if(!ip||!gw||!mask)return SF_BAD_FORMAT;
 our_ip=ip;gateway=gw;netmask=mask;dhcp_server=server;dhcp_mode=1;return 0;
}
static int wait_arp(uint32_t ip,unsigned timeout){
 uint64_t deadline=sf_ticks()+timeout;
 for(;;){unsigned bytes;int r=receive(&bytes);
  if(!r){if(sf_net_parse_arp_reply(incoming,bytes,ip,target_mac))return 0;}
  else if(r!=SF_WOULD_BLOCK)return r;
  if(sf_ticks()>=deadline)return SF_TIMEOUT;wait_irq();}
}
static int wait_icmp(uint32_t ip,uint16_t seq,unsigned timeout){
 uint64_t deadline=sf_ticks()+timeout;
 for(;;){unsigned bytes;int r=receive(&bytes);
  if(!r){if(sf_net_parse_icmp_reply(incoming,bytes,ip,seq))return 0;}
  else if(r!=SF_WOULD_BLOCK)return r;
  if(sf_ticks()>=deadline)return SF_TIMEOUT;wait_irq();}
}
static int ping(uint32_t ip,uint64_t*elapsed){
 uint64_t started=sf_ticks();uint8_t frame[58];unsigned bytes;int r=SF_TIMEOUT;
 for(unsigned attempt=0;attempt<3&&r!=SF_DEVICE_GONE;attempt++){
  bytes=sf_net_build_arp_request(frame,our_mac,our_ip,ip);r=transmit(frame,bytes);if(r)break;
  r=wait_arp(ip,20);if(!r)break;if(r!=SF_TIMEOUT)break;
 }
 if(r)return r;
 for(unsigned attempt=0;attempt<3;attempt++){
  uint16_t seq=(uint16_t)(attempt+1);bytes=sf_net_build_icmp_echo(frame,our_mac,target_mac,our_ip,ip,seq);
  r=transmit(frame,bytes);if(r)break;r=wait_icmp(ip,seq,20);if(!r)break;if(r!=SF_TIMEOUT)break;
 }
 if(!r&&elapsed)*elapsed=sf_ticks()-started;return r;
}
static int wait_udp_on(uint32_t ip,uint16_t port,uint16_t local_port,uint8_t*payload,unsigned*payload_bytes,unsigned timeout){
 uint64_t deadline=sf_ticks()+timeout;
 for(;;){unsigned bytes;int r=receive(&bytes);
  if(!r){unsigned count=0;if(sf_net_parse_udp(incoming,bytes,ip,port,local_port,payload,&count)){*payload_bytes=count;return 0;}}
  else if(r!=SF_WOULD_BLOCK)return r;
  if(sf_ticks()>=deadline)return SF_TIMEOUT;wait_irq();}
}
static int wait_udp(uint32_t ip,uint16_t port,uint8_t*payload,unsigned*payload_bytes,unsigned timeout){
 return wait_udp_on(ip,port,SF_NET_UDP_PORT,payload,payload_bytes,timeout);
}
/* One-shot bounded datagram exchange: resolve, send, wait for the peer reply. */
static int udp_exchange(uint32_t ip,uint16_t port,const uint8_t*payload,unsigned bytes,uint8_t*reply,unsigned*reply_bytes,uint64_t*elapsed){
 uint64_t started=sf_ticks();uint8_t frame[SF_NET_FRAME_MAX];unsigned total;int r=SF_TIMEOUT;
 for(unsigned attempt=0;attempt<3&&r!=SF_DEVICE_GONE;attempt++){
  total=sf_net_build_arp_request(frame,our_mac,our_ip,ip);r=transmit(frame,total);if(r)break;
  r=wait_arp(ip,20);if(!r)break;if(r!=SF_TIMEOUT)break;
 }
 if(r)return r;
 total=sf_net_build_udp(frame,our_mac,target_mac,our_ip,SF_NET_UDP_PORT,ip,port,payload,bytes);
 if(!total)return SF_INVALID;
 r=transmit(frame,total);if(r)return r;
 r=wait_udp(ip,port,reply,reply_bytes,100);
 if(!r&&elapsed)*elapsed=sf_ticks()-started;return r;
}
/* 吞吐基准：先完成一次 ARP 解析，再连续构造并发送 count 个 UDP 数据报。
 * 不等待对端应答，因此度量的是驱动→virtio 队列的发送路径；每个数据报
 * 的前 4 字节写入序号，接收端可校验没有重复或乱序注入。tick 精度为
 * 10 ms，基准要求 count 足够大，使发送窗口显著超过一个 tick。 */
static int bench_send(uint32_t ip,uint16_t port,unsigned bytes,unsigned count,SfNetBenchResult*out){
 uint8_t frame[SF_NET_FRAME_MAX];uint8_t payload[SF_NET_PAYLOAD_MAX];unsigned total;int r=SF_TIMEOUT;
 if(!ip||!port||bytes<4u||bytes>SF_NET_PAYLOAD_MAX||!count||count>SF_NET_BENCH_MAX)return SF_INVALID;
 for(unsigned attempt=0;attempt<3&&r!=SF_DEVICE_GONE;attempt++){
  total=sf_net_build_arp_request(frame,our_mac,our_ip,ip);r=transmit(frame,total);if(r)break;
  r=wait_arp(ip,20);if(!r)break;if(r!=SF_TIMEOUT)break;
 }
 if(r)return r;
 for(unsigned i=0;i<bytes;i++)payload[i]=(uint8_t)(i*31u+7u);
 uint64_t started=sf_ticks();
 for(unsigned n=0;n<count;n++){
  payload[0]=(uint8_t)n;payload[1]=(uint8_t)(n>>8);payload[2]=(uint8_t)(n>>16);payload[3]=(uint8_t)(n>>24);
  total=sf_net_build_udp(frame,our_mac,target_mac,our_ip,SF_NET_UDP_PORT,ip,port,payload,bytes);
  if(!total)return SF_INVALID;
  r=transmit(frame,total);if(r)return r;
 }
 out->datagrams=count;
 out->payload_bytes=(uint32_t)bytes*count;
 out->ticks=sf_ticks()-started;
 out->tx_frames=tx_frames;
 out->reserved=0;
 return 0;
}
/* 接收吞吐基准：在 tick 预算内从 host_port 收包到 local_port。
 * 只统计到达驱动缓冲的完整 UDP 数据报，不发送 ACK；对端发送量由宿主脚本记录。 */
static int bench_recv(uint16_t local_port,uint16_t host_port,unsigned count,unsigned ticks,SfNetRxBenchResult*out){
 if(!local_port||!host_port||!count||count>SF_NET_BENCH_MAX||ticks<10||ticks>2000)return SF_INVALID;
 uint8_t payload[SF_NET_PAYLOAD_MAX];unsigned received=0;uint32_t bytes=0;uint64_t started=sf_ticks();
 while(received<count){
  unsigned n=0;int r=wait_udp_on(SF_NET_GATEWAY,host_port,local_port,payload,&n,5);
  if(!r){received++;bytes+=n;}
  else if(r!=SF_TIMEOUT&&r!=SF_WOULD_BLOCK)return r;
  if(sf_ticks()-started>=ticks)break;
 }
 out->datagrams=received;out->payload_bytes=bytes;
 out->ticks=sf_ticks()-started;out->rx_frames=rx_frames;out->reserved=0;
 return 0;
}
/* Accept one TCP segment from the peer; mask 0 accepts any flags. */
static int wait_tcp(uint32_t ip,uint16_t port,uint16_t local,uint8_t flags,uint8_t mask,uint32_t*seq,uint32_t*ack,uint8_t*got,uint8_t*payload,unsigned*payload_bytes,unsigned timeout){
 uint64_t deadline=sf_ticks()+timeout;
 for(;;){unsigned bytes;int r=receive(&bytes);
  if(!r){uint32_t s=0,a=0;uint8_t f=0;uint16_t w=0;unsigned count=0;
   if(sf_net_parse_tcp(incoming,bytes,ip,port,local,&s,&a,&f,&w,payload,&count)&&(f&mask)==flags){
    if(seq)*seq=s;if(ack)*ack=a;if(got)*got=f;if(payload_bytes)*payload_bytes=count;return 0;}}
  else if(r!=SF_WOULD_BLOCK)return r;
  if(sf_ticks()>=deadline)return SF_TIMEOUT;wait_irq();}
}
/* One-shot bounded TCP exchange: handshake, one data segment each way, close. */
static int tcp_exchange(uint32_t ip,uint16_t port,const uint8_t*payload,unsigned bytes,uint8_t*reply,unsigned*reply_bytes,uint64_t*elapsed){
 uint64_t started=sf_ticks();uint8_t frame[SF_NET_FRAME_MAX];unsigned total;int r=SF_TIMEOUT;
 for(unsigned attempt=0;attempt<3&&r!=SF_DEVICE_GONE;attempt++){
  total=sf_net_build_arp_request(frame,our_mac,our_ip,ip);r=transmit(frame,total);if(r)break;
  r=wait_arp(ip,20);if(!r)break;if(r!=SF_TIMEOUT)break;
 }
 if(r)return r;
 uint32_t seq=0x53460001u,peer_seq=0,ack=0;uint8_t flags=0;unsigned count=0;
 for(unsigned attempt=0;attempt<3;attempt++){
  total=sf_net_build_tcp(frame,our_mac,target_mac,our_ip,SF_NET_TCP_PORT,ip,port,seq,0,SF_NET_TCP_SYN,SF_NET_TCP_WINDOW,0,0);
  if(!total)return SF_INVALID;
  r=transmit(frame,total);if(r)return r;
  r=wait_tcp(ip,port,SF_NET_TCP_PORT,SF_NET_TCP_SYN|SF_NET_TCP_ACK,SF_NET_TCP_SYN|SF_NET_TCP_ACK,&peer_seq,&ack,&flags,reply,&count,20);
  if(!r&&ack!=seq+1)r=SF_TIMEOUT;
  if(!r||r!=SF_TIMEOUT)break;
 }
 if(r)return r;
 total=sf_net_build_tcp(frame,our_mac,target_mac,our_ip,SF_NET_TCP_PORT,ip,port,seq+1,peer_seq+1,SF_NET_TCP_ACK,SF_NET_TCP_WINDOW,0,0);
 if(!total)return SF_INVALID;
 r=transmit(frame,total);if(r)return r;
 uint32_t sent=seq+1;
 total=sf_net_build_tcp(frame,our_mac,target_mac,our_ip,SF_NET_TCP_PORT,ip,port,sent,peer_seq+1,SF_NET_TCP_PSH|SF_NET_TCP_ACK,SF_NET_TCP_WINDOW,payload,bytes);
 if(!total)return SF_INVALID;
 r=transmit(frame,total);if(r)return r;
 sent+=(uint32_t)bytes;
 for(unsigned attempt=0;attempt<8;attempt++){
  r=wait_tcp(ip,port,SF_NET_TCP_PORT,0,0,&peer_seq,&ack,&flags,reply,&count,40);
  if(!r){if(count)break;if(flags&(SF_NET_TCP_RST|SF_NET_TCP_FIN)){r=SF_TIMEOUT;break;}continue;}
  if(r!=SF_TIMEOUT)break;
  if(attempt<2){r=transmit(frame,total);if(r)break;}
 }
 if(!r&&!count)r=SF_TIMEOUT;
 if(r)return r;
 *reply_bytes=count;
 total=sf_net_build_tcp(frame,our_mac,target_mac,our_ip,SF_NET_TCP_PORT,ip,port,sent,peer_seq+(uint32_t)count,SF_NET_TCP_ACK,SF_NET_TCP_WINDOW,0,0);
 if(total)transmit(frame,total);
 total=sf_net_build_tcp(frame,our_mac,target_mac,our_ip,SF_NET_TCP_PORT,ip,port,sent,peer_seq+(uint32_t)count,SF_NET_TCP_FIN|SF_NET_TCP_ACK,SF_NET_TCP_WINDOW,0,0);
 if(total)transmit(frame,total);
 if(elapsed)*elapsed=sf_ticks()-started;return 0;
}
/* Bounded connection objects: one handshake per handle, explicit send/recv/close. */
typedef struct {int used;uint32_t handle,peer_ip,peer_port,local_port,seq,peer_seq,sent,received;uint32_t pending_bytes;uint8_t mac[6];uint8_t state;uint8_t pending[SF_NET_CONN_PAYLOAD_MAX];} Conn;
static Conn conns[SF_NET_CONN_MAX];static uint32_t conn_serial=1;
static Conn* conn_find(uint32_t handle){for(unsigned i=0;i<SF_NET_CONN_MAX;i++)if(conns[i].used&&conns[i].handle==handle)return&conns[i];return 0;}
static void conn_info(const Conn*c,SfNetConnInfo*out){memset(out,0,sizeof(*out));out->handle=c->handle;out->peer_ip=c->peer_ip;out->peer_port=c->peer_port;out->local_port=c->local_port;out->bytes_sent=c->sent;out->bytes_received=c->received;out->state=c->state;out->protocol=SF_NET_CONN_TCP;}
static uint16_t conn_port(void){for(unsigned attempt=0;attempt<2000;attempt++){conn_serial++;uint16_t port=(uint16_t)(40000u+conn_serial%2000u);int busy=0;for(unsigned i=0;i<SF_NET_CONN_MAX;i++)if(conns[i].used&&conns[i].local_port==port){busy=1;break;}if(!busy)return port;}return 0;}
static void conn_reset_all(void){memset(conns,0,sizeof(conns));conn_serial=1;}
static int conn_open(const SfNetConnRequest*req,SfNetConnInfo*out){
 if(req->reserved||req->protocol!=SF_NET_CONN_TCP||!req->peer_ip||!req->peer_port)return SF_INVALID;
 Conn*c=0;for(unsigned i=0;i<SF_NET_CONN_MAX;i++)if(!conns[i].used){c=&conns[i];break;}
 if(!c)return SF_NO_SPACE;
 uint8_t frame[SF_NET_FRAME_MAX];unsigned total;int r=SF_TIMEOUT;
 for(unsigned attempt=0;attempt<3&&r!=SF_DEVICE_GONE;attempt++){total=sf_net_build_arp_request(frame,our_mac,our_ip,req->peer_ip);r=transmit(frame,total);if(r)break;r=wait_arp(req->peer_ip,20);if(!r||r!=SF_TIMEOUT)break;}
 if(r)return r;
 c->handle=0x434e0000u|(conn_serial++&0xffffu);c->peer_ip=req->peer_ip;c->peer_port=req->peer_port;memcpy(c->mac,target_mac,6);
 c->local_port=conn_port();if(!c->local_port)return SF_NO_SPACE;
 c->seq=0x10000000u+(c->handle&0xffffu);c->peer_seq=0;c->sent=0;c->received=0;c->pending_bytes=0;c->used=1;c->state=SF_NET_CONN_OPEN;
 uint32_t ack=0;uint8_t flags=0;uint8_t tmp[SF_NET_PAYLOAD_MAX];unsigned count=0;
 for(unsigned attempt=0;attempt<3;attempt++){
  total=sf_net_build_tcp(frame,our_mac,c->mac,our_ip,c->local_port,c->peer_ip,c->peer_port,c->seq,0,SF_NET_TCP_SYN,SF_NET_TCP_WINDOW,0,0);
  if(!total){r=SF_INVALID;break;}
  r=transmit(frame,total);if(r)break;
  r=wait_tcp(c->peer_ip,c->peer_port,c->local_port,SF_NET_TCP_SYN|SF_NET_TCP_ACK,SF_NET_TCP_SYN|SF_NET_TCP_ACK,&c->peer_seq,&ack,&flags,tmp,&count,20);
  if(!r&&ack!=c->seq+1)r=SF_TIMEOUT;
  if(!r||r!=SF_TIMEOUT)break;
 }
 if(r){memset(c,0,sizeof(*c));return r;}
 total=sf_net_build_tcp(frame,our_mac,c->mac,our_ip,c->local_port,c->peer_ip,c->peer_port,c->seq+1,c->peer_seq+1,SF_NET_TCP_ACK,SF_NET_TCP_WINDOW,0,0);
 if(total)transmit(frame,total);
 c->seq++;c->peer_seq++;c->state=SF_NET_CONN_ESTABLISHED;conn_info(c,out);return 0;
}
static int conn_send(Conn*c,const uint8_t*payload,unsigned bytes){
 if(!c||c->state!=SF_NET_CONN_ESTABLISHED)return SF_DEVICE_GONE;
 if(!bytes||bytes>SF_NET_CONN_PAYLOAD_MAX)return SF_INVALID;
 uint8_t frame[SF_NET_FRAME_MAX];unsigned total=sf_net_build_tcp(frame,c->mac,c->mac,our_ip,c->local_port,c->peer_ip,c->peer_port,c->seq,c->peer_seq,SF_NET_TCP_PSH|SF_NET_TCP_ACK,SF_NET_TCP_WINDOW,payload,bytes);
 if(!total)return SF_INVALID;
 int r=transmit(frame,total);if(r)return r;
 uint32_t ack=0;uint8_t flags=0;unsigned count=0;uint8_t tmp[SF_NET_PAYLOAD_MAX];
 for(unsigned attempt=0;attempt<8;attempt++){
  if(c->pending_bytes){r=0;break;} /* data already queued; ACK implied by reply */
  r=wait_tcp(c->peer_ip,c->peer_port,c->local_port,SF_NET_TCP_ACK,SF_NET_TCP_ACK,&c->peer_seq,&ack,&flags,tmp,&count,40);
  if(!r){
   if(count>0){if(count>SF_NET_CONN_PAYLOAD_MAX)count=SF_NET_CONN_PAYLOAD_MAX;c->pending_bytes=count;memcpy(c->pending,tmp,count);uint8_t ackf[SF_NET_FRAME_MAX];unsigned t=sf_net_build_tcp(ackf,c->mac,c->mac,our_ip,c->local_port,c->peer_ip,c->peer_port,c->seq,c->peer_seq+(uint32_t)count,SF_NET_TCP_ACK,SF_NET_TCP_WINDOW,0,0);if(t)transmit(ackf,t);c->peer_seq+=(uint32_t)count;}
   if(flags&(SF_NET_TCP_RST|SF_NET_TCP_FIN))c->state=SF_NET_CONN_CLOSED;
   if(ack!=c->seq+bytes&&!(flags&SF_NET_TCP_RST)){r=SF_TIMEOUT;continue;}
   break;
  }
  if(r!=SF_TIMEOUT)break;
  if(attempt<2)transmit(frame,total);
 }
 if(r)return r;
 c->seq+=bytes;c->sent+=bytes;return 0;
}
static int conn_recv(Conn*c,unsigned timeout,uint8_t*out,unsigned*bytes,uint8_t*state){
 if(!c)return SF_INVALID;
 if(c->pending_bytes){*bytes=c->pending_bytes;memcpy(out,c->pending,c->pending_bytes);c->pending_bytes=0;c->received+=*bytes;*state=c->state;return 0;}
 if(c->state!=SF_NET_CONN_ESTABLISHED){*bytes=0;*state=c->state;return 0;}
 uint8_t frame[SF_NET_FRAME_MAX];uint32_t ack=0;uint8_t flags=0;unsigned count=0;uint8_t tmp[SF_NET_PAYLOAD_MAX];
 int r=wait_tcp(c->peer_ip,c->peer_port,c->local_port,0,0,&c->peer_seq,&ack,&flags,tmp,&count,timeout);
 if(r)return r;
 if(count>SF_NET_CONN_PAYLOAD_MAX)count=SF_NET_CONN_PAYLOAD_MAX;
 memcpy(out,tmp,count);*bytes=count;c->received+=count;*state=c->state;
 if(count||flags&SF_NET_TCP_FIN){
  unsigned total=sf_net_build_tcp(frame,our_mac,c->mac,our_ip,c->local_port,c->peer_ip,c->peer_port,c->seq,c->peer_seq+(uint32_t)count,SF_NET_TCP_ACK,SF_NET_TCP_WINDOW,0,0);
  if(total)transmit(frame,total);
  c->peer_seq+=(uint32_t)count;
 }
 if(flags&SF_NET_TCP_FIN){c->state=SF_NET_CONN_CLOSED;c->peer_seq++;}
 return 0;
}
static int conn_close(Conn*c){
 if(!c)return SF_INVALID;
 if(c->state==SF_NET_CONN_ESTABLISHED){uint8_t frame[SF_NET_FRAME_MAX];unsigned total=sf_net_build_tcp(frame,our_mac,c->mac,our_ip,c->local_port,c->peer_ip,c->peer_port,c->seq,c->peer_seq,SF_NET_TCP_FIN|SF_NET_TCP_ACK,SF_NET_TCP_WINDOW,0,0);if(total)transmit(frame,total);}
 c->state=SF_NET_CONN_CLOSED;c->used=0;c->handle=0;return 0;
}
long sf_main(const SfBootArgs*a,size_t size){
 boot=a;if(size!=sizeof(*a)||a->abi_major!=1)return SF_ABI_MISMATCH;
 int startup=start();if(startup)reset();
 sf_log(startup?"[NET] device initialization refused\n":"[NET] virtio-net service in ring 3\n");
 for(;;){SfMessage m;long sender=sf_recv(a->service,&m,0);if(sender<0){reset();return sender;}int result=0;
  if(sender!=1)result=SF_DENIED;
  else if(startup)result=startup;
  else if(!online)result=SF_DEVICE_GONE;
  else if(m.h.opcode==OP_NET_DHCP){if(m.mode)result=dhcp_acquire();if(!result){SfNetInfo info;memset(&info,0,sizeof(info));memcpy(info.mac,our_mac,6);info.ip=our_ip;info.gateway=gateway;info.netmask=netmask;info.rx_frames=rx_frames;info.tx_frames=tx_frames;info.link=1;m.length=sizeof(info);m.mode=(uint32_t)dhcp_mode;memcpy(m.data,&info,sizeof(info));}}
  else if(m.h.opcode==OP_NET_INFO){SfNetInfo info;memset(&info,0,sizeof(info));memcpy(info.mac,our_mac,6);info.ip=our_ip;info.gateway=gateway;info.netmask=netmask;info.rx_frames=rx_frames;info.tx_frames=tx_frames;info.link=1;m.length=sizeof(info);memcpy(m.data,&info,sizeof(info));m.mode=irq_hits;}
  else if(m.h.opcode==OP_NET_PING){uint32_t ip=0;uint64_t elapsed=0;
   if(m.length<1||m.length>64||m.data[m.length-1])result=SF_INVALID;
   else result=sf_net_parse_ipv4((const char*)m.data,&ip);
   if(!result){result=ping(ip,&elapsed);m.mode=(uint32_t)elapsed;}}
  else if(m.h.opcode==OP_NET_UDP){SfNetPacket packet;uint64_t elapsed=0;unsigned count=0;uint8_t reply[SF_NET_PAYLOAD_MAX];uint32_t peer_ip=0;uint16_t peer_port=0;
   if(m.length!=sizeof(packet))result=SF_BAD_FORMAT;
   else {memcpy(&packet,m.data,sizeof(packet));peer_ip=packet.ip;peer_port=packet.port;
    if(packet.bytes>SF_NET_PAYLOAD_MAX||!packet.port)result=SF_INVALID;
    else result=udp_exchange(packet.ip,packet.port,packet.data,packet.bytes,reply,&count,&elapsed);
    if(!result){memset(&packet,0,sizeof(packet));packet.ip=peer_ip;packet.port=peer_port;packet.bytes=(uint16_t)count;memcpy(packet.data,reply,count);m.length=sizeof(packet);memcpy(m.data,&packet,sizeof(packet));m.mode=(uint32_t)elapsed;}}}
  else if(m.h.opcode==OP_NET_TCP){SfNetPacket packet;uint64_t elapsed=0;unsigned count=0;uint8_t reply[SF_NET_PAYLOAD_MAX];uint32_t peer_ip=0;uint16_t peer_port=0;
   if(m.length!=sizeof(packet))result=SF_BAD_FORMAT;
   else {memcpy(&packet,m.data,sizeof(packet));peer_ip=packet.ip;peer_port=packet.port;
    if(packet.bytes>SF_NET_PAYLOAD_MAX||!packet.port)result=SF_INVALID;
    else result=tcp_exchange(packet.ip,packet.port,packet.data,packet.bytes,reply,&count,&elapsed);
    if(!result){memset(&packet,0,sizeof(packet));packet.ip=peer_ip;packet.port=peer_port;packet.bytes=(uint16_t)count;memcpy(packet.data,reply,count);m.length=sizeof(packet);memcpy(m.data,&packet,sizeof(packet));m.mode=(uint32_t)elapsed;}}}
  else if(m.h.opcode==OP_NET_OPEN){SfNetConnRequest req;SfNetConnInfo info;
   if(m.length!=sizeof(req))result=SF_BAD_FORMAT;
   else{memcpy(&req,m.data,sizeof(req));result=conn_open(&req,&info);if(!result){m.length=sizeof(info);memcpy(m.data,&info,sizeof(info));}}}
  else if(m.h.opcode==OP_NET_SEND){SfNetConnSend s;SfNetConnInfo info;
   if(m.length<8||m.length>sizeof(s))result=SF_INVALID;
   else{memcpy(&s,m.data,m.length);if(s.bytes>SF_NET_CONN_PAYLOAD_MAX||8u+s.bytes>m.length)result=SF_INVALID;
    else{Conn*c=conn_find(s.handle);result=c?conn_send(c,s.payload,s.bytes):SF_STALE_HANDLE;if(!result){conn_info(c,&info);m.length=sizeof(info);memcpy(m.data,&info,sizeof(info));}}}}
  else if(m.h.opcode==OP_NET_RECV){SfNetConnRecv req;uint8_t buf[SF_NET_CONN_PAYLOAD_MAX];unsigned bytes=0;uint8_t state=0;
   if(m.length!=sizeof(req))result=SF_BAD_FORMAT;
   else{memcpy(&req,m.data,sizeof(req));Conn*c=conn_find(req.handle);
    if(!c)result=SF_STALE_HANDLE;
    else{unsigned timeout=req.timeout_ticks?req.timeout_ticks:100;if(timeout>1000)timeout=1000;result=conn_recv(c,timeout,buf,&bytes,&state);if(!result){m.length=bytes;m.mode=state;memcpy(m.data,buf,bytes);}}}}
  else if(m.h.opcode==OP_NET_CLOSE){uint32_t handle;SfNetConnInfo info;
   if(m.length!=sizeof(handle))result=SF_BAD_FORMAT;
   else{memcpy(&handle,m.data,sizeof(handle));Conn*c=conn_find(handle);if(!c)result=SF_STALE_HANDLE;
    else{conn_info(c,&info);result=conn_close(c);info.state=SF_NET_CONN_CLOSED;m.length=sizeof(info);memcpy(m.data,&info,sizeof(info));}}}
  else if(m.h.opcode==OP_NET_LIST){SfNetConnInfo list[SF_NET_CONN_MAX];unsigned n=0;
   for(unsigned i=0;i<SF_NET_CONN_MAX;i++)if(conns[i].used)conn_info(&conns[i],&list[n++]);
   m.length=(unsigned)(n*sizeof(SfNetConnInfo));m.mode=n;memcpy(m.data,list,m.length);}
  else if(m.h.opcode==OP_NET_BENCH){SfNetBenchRequest req;SfNetBenchResult res;
   if(m.length!=sizeof(req))result=SF_BAD_FORMAT;
   else{memcpy(&req,m.data,sizeof(req));memset(&res,0,sizeof(res));
    result=bench_send(req.ip,req.port,req.bytes,req.count,&res);
    if(!result){m.length=sizeof(res);memcpy(m.data,&res,sizeof(res));}}}
  else if(m.h.opcode==OP_NET_RXBENCH){SfNetRxBenchRequest req;SfNetRxBenchResult res;
   if(m.length!=sizeof(req))result=SF_BAD_FORMAT;
   else{memcpy(&req,m.data,sizeof(req));memset(&res,0,sizeof(res));
    result=bench_recv(req.local_port,req.host_port,req.count,req.ticks,&res);
    if(!result){m.length=sizeof(res);memcpy(m.data,&res,sizeof(res));}}}
  else result=SF_INVALID;
  m.status=result;if(result)m.length=0;sf_send(a->manager,&m);
 }
}
