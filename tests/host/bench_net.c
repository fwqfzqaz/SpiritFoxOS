/* 宿主网络帧路径基准：复用 ring-3 驱动同款的帧构造/解析辅助
 * （rust/sfcore/src/net.rs）。度量单个 CPU 上的纯内存路径，属于 E1 证据，
 * 不包括 virtio、slirp 或物理网卡；端到端吞吐由 qemu_net_bench.py 测量。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "net.h"

#define PAYLOAD_BYTES 200u
#define BENCH_SECONDS 0.2

static double now_seconds(void){return (double)clock()/CLOCKS_PER_SEC;}

static void fail(const char*what){
 fprintf(stderr,"BENCH NET FAIL: %s\n",what);
 exit(1);
}

static uint8_t udp_payload[PAYLOAD_BYTES];
static uint8_t tcp_payload[PAYLOAD_BYTES];

static unsigned build_udp_frame(uint8_t frame[SF_NET_FRAME_MAX],uint32_t sequence){
 udp_payload[0]=(uint8_t)sequence;udp_payload[1]=(uint8_t)(sequence>>8);
 udp_payload[2]=(uint8_t)(sequence>>16);udp_payload[3]=(uint8_t)(sequence>>24);
 return sf_net_build_udp(frame,(const uint8_t*)"\x02\x00\x00\x00\x00\x01",
                          (const uint8_t*)"\x02\x00\x00\x00\x00\x02",
                          SF_NET_IPV4_LEN,SF_NET_UDP_PORT,SF_NET_GATEWAY,57000,
                          udp_payload,PAYLOAD_BYTES);
}

static unsigned build_tcp_frame(uint8_t frame[SF_NET_FRAME_MAX],uint32_t sequence){
 tcp_payload[0]=(uint8_t)sequence;tcp_payload[1]=(uint8_t)(sequence>>8);
 return sf_net_build_tcp(frame,(const uint8_t*)"\x02\x00\x00\x00\x00\x01",
                          (const uint8_t*)"\x02\x00\x00\x00\x00\x02",
                          SF_NET_IPV4_LEN,SF_NET_TCP_PORT,SF_NET_GATEWAY,57001,
                          sequence,0x12345678u,SF_NET_TCP_ACK,SF_NET_TCP_WINDOW,
                          tcp_payload,PAYLOAD_BYTES);
}

/* 先验证构造/解析语义，再在固定时间窗内重复同一路径。 */
static void correctness(void){
 uint8_t frame[SF_NET_FRAME_MAX];
 unsigned bytes=build_udp_frame(frame,0x11223344u);
 if(bytes!=42u+PAYLOAD_BYTES)fail("unexpected UDP frame length");
 uint8_t out[SF_NET_PAYLOAD_MAX];unsigned count=0;
 if(!sf_net_parse_udp(frame,bytes,SF_NET_IPV4_LEN,SF_NET_UDP_PORT,57000,out,&count))
  fail("UDP frame does not parse");
 if(count!=PAYLOAD_BYTES||memcmp(out,udp_payload,PAYLOAD_BYTES))
  fail("UDP payload mismatch");
 bytes=build_tcp_frame(frame,0x55667788u);
 if(bytes!=54u+PAYLOAD_BYTES)fail("unexpected TCP frame length");
 uint32_t seq=0,ack=0;uint8_t flags=0;uint16_t window=0;
 if(!sf_net_parse_tcp(frame,bytes,SF_NET_IPV4_LEN,SF_NET_TCP_PORT,57001,
                      &seq,&ack,&flags,&window,out,&count))
  fail("TCP frame does not parse");
 if(seq!=0x55667788u||ack!=0x12345678u||flags!=SF_NET_TCP_ACK||
    window!=SF_NET_TCP_WINDOW||count!=PAYLOAD_BYTES||memcmp(out,tcp_payload,PAYLOAD_BYTES))
  fail("TCP header or payload mismatch");
}

int main(void){
 correctness();
 uint8_t frame[SF_NET_FRAME_MAX];
 uint8_t out[SF_NET_PAYLOAD_MAX];
 unsigned count=0;
 unsigned loops=0,frame_bytes=0;

 /* UDP 构造：每轮都写入递增序号并重新计算校验和。 */
 double start=now_seconds();
 do{
  frame_bytes=build_udp_frame(frame,loops);
  if(!frame_bytes)fail("UDP builder rejected in-range payload");
  loops++;
 }while(now_seconds()-start<BENCH_SECONDS);
 double udp_build=now_seconds()-start;
 if(!udp_build||!loops)fail("UDP build window collapsed");
 printf("RESULT net_udp_build_frames_per_s=%.0f\n",(double)loops/udp_build);
 printf("RESULT net_udp_build_payload_mib_per_s=%.1f\n",
        (double)loops*PAYLOAD_BYTES/(1024.0*1024.0)/udp_build);
 printf("RESULT net_udp_build_frame_mib_per_s=%.1f\n",
        (double)loops*frame_bytes/(1024.0*1024.0)/udp_build);

 /* UDP 解析：同一帧反复校验，覆盖 IPv4/UDP 两层校验和。 */
 frame_bytes=build_udp_frame(frame,0x01020304u);
 loops=0;
 start=now_seconds();
 do{
  if(!sf_net_parse_udp(frame,frame_bytes,SF_NET_IPV4_LEN,SF_NET_UDP_PORT,57000,out,&count))
   fail("UDP parser rejected a valid frame");
  loops++;
 }while(now_seconds()-start<BENCH_SECONDS);
 double udp_parse=now_seconds()-start;
 if(!udp_parse||!loops)fail("UDP parse window collapsed");
 printf("RESULT net_udp_parse_frames_per_s=%.0f\n",(double)loops/udp_parse);
 printf("RESULT net_udp_parse_payload_mib_per_s=%.1f\n",
        (double)loops*PAYLOAD_BYTES/(1024.0*1024.0)/udp_parse);

 /* TCP 构造：包含 TCP 伪头校验和。 */
 loops=0;
 start=now_seconds();
 do{
  frame_bytes=build_tcp_frame(frame,loops);
  if(!frame_bytes)fail("TCP builder rejected in-range payload");
  loops++;
 }while(now_seconds()-start<BENCH_SECONDS);
 double tcp_build=now_seconds()-start;
 if(!tcp_build||!loops)fail("TCP build window collapsed");
 printf("RESULT net_tcp_build_frames_per_s=%.0f\n",(double)loops/tcp_build);

 /* TCP 解析：同一段反复校验头字段与载荷。 */
 frame_bytes=build_tcp_frame(frame,0x0a0b0c0du);
 loops=0;
 start=now_seconds();
 do{
  uint32_t seq=0,ack=0;uint8_t flags=0;uint16_t window=0;
  if(!sf_net_parse_tcp(frame,frame_bytes,SF_NET_IPV4_LEN,SF_NET_TCP_PORT,57001,
                       &seq,&ack,&flags,&window,out,&count))
   fail("TCP parser rejected a valid frame");
  loops++;
 }while(now_seconds()-start<BENCH_SECONDS);
 double tcp_parse=now_seconds()-start;
 if(!tcp_parse||!loops)fail("TCP parse window collapsed");
 printf("RESULT net_tcp_parse_frames_per_s=%.0f\n",(double)loops/tcp_parse);

 /* ICMP 回显请求构造：固定 58 B，含两次校验和。 */
 loops=0;
 start=now_seconds();
 do{
  frame_bytes=sf_net_build_icmp_echo(frame,(const uint8_t*)"\x02\x00\x00\x00\x00\x01",
                                     (const uint8_t*)"\x02\x00\x00\x00\x00\x02",
                                     SF_NET_IPV4_LEN,SF_NET_GATEWAY,(uint16_t)loops);
  if(frame_bytes!=58u)fail("unexpected ICMP frame length");
  loops++;
 }while(now_seconds()-start<BENCH_SECONDS);
 double icmp_build=now_seconds()-start;
 if(!icmp_build||!loops)fail("ICMP build window collapsed");
 printf("RESULT net_icmp_build_frames_per_s=%.0f\n",(double)loops/icmp_build);

 /* 把请求帧改写为应答（类型 8→0）并重算 ICMP 校验和，度量解析路径。 */
 frame_bytes=sf_net_build_icmp_echo(frame,(const uint8_t*)"\x02\x00\x00\x00\x00\x01",
                                    (const uint8_t*)"\x02\x00\x00\x00\x00\x02",
                                    SF_NET_GATEWAY,SF_NET_IPV4_LEN,0x2233u);
 if(frame_bytes!=58u)fail("unexpected ICMP reply frame length");
 frame[34]=0;
 uint16_t icmp_sum=sf_net_checksum(0,frame+34,24);
 frame[36]=(uint8_t)(icmp_sum>>8);frame[37]=(uint8_t)icmp_sum;
 if(!sf_net_parse_icmp_reply(frame,frame_bytes,SF_NET_GATEWAY,0x2233u))
  fail("ICMP reply does not parse");
 loops=0;
 start=now_seconds();
 do{
  if(!sf_net_parse_icmp_reply(frame,frame_bytes,SF_NET_GATEWAY,0x2233u))
   fail("ICMP parser rejected a valid reply");
  loops++;
 }while(now_seconds()-start<BENCH_SECONDS);
 double icmp_parse=now_seconds()-start;
 if(!icmp_parse||!loops)fail("ICMP parse window collapsed");
 printf("RESULT net_icmp_parse_frames_per_s=%.0f\n",(double)loops/icmp_parse);

 /* TCP 伪头校验和：对 220 B 段（20 B 头 + 200 B 载荷）反复计算。 */
 frame_bytes=build_tcp_frame(frame,0x10203040u);
 loops=0;
 start=now_seconds();
 do{
  volatile uint16_t sum=sf_net_tcp_checksum(SF_NET_IPV4_LEN,SF_NET_GATEWAY,
                                            frame+34,20u+PAYLOAD_BYTES);
  (void)sum;
  loops++;
 }while(now_seconds()-start<BENCH_SECONDS);
 double tcp_checksum=now_seconds()-start;
 if(!tcp_checksum||!loops)fail("TCP checksum window collapsed");
 printf("RESULT net_tcp_checksum_mib_per_s=%.1f\n",
        (double)loops*(20u+PAYLOAD_BYTES)/(1024.0*1024.0)/tcp_checksum);

 /* 校验和原语：对 1 KiB 缓冲区反复累加。 */
 uint8_t buffer[1024];
 for(unsigned i=0;i<sizeof(buffer);i++)buffer[i]=(uint8_t)(i*13u+1u);
 loops=0;
 start=now_seconds();
 do{
  volatile uint16_t sum=sf_net_checksum(0,buffer,sizeof(buffer));
  (void)sum;
  loops++;
 }while(now_seconds()-start<BENCH_SECONDS);
 double checksum=now_seconds()-start;
 if(!checksum||!loops)fail("checksum window collapsed");
 printf("RESULT net_checksum_mib_per_s=%.1f\n",
        (double)loops*sizeof(buffer)/(1024.0*1024.0)/checksum);

 /* ARP 请求构造：固定 42 B，目标为网关。 */
 loops=0;
 start=now_seconds();
 do{
  frame_bytes=sf_net_build_arp_request(frame,(const uint8_t*)"\x02\x00\x00\x00\x00\x01",
                                       SF_NET_IPV4_LEN,SF_NET_GATEWAY);
  if(frame_bytes!=42u)fail("unexpected ARP request length");
  loops++;
 }while(now_seconds()-start<BENCH_SECONDS);
 double arp_build=now_seconds()-start;
 if(!arp_build||!loops)fail("ARP build window collapsed");
 printf("RESULT net_arp_build_frames_per_s=%.0f\n",(double)loops/arp_build);

 /* 手工铺设合法 ARP 应答帧，反复解析提取 MAC。 */
 uint8_t arp_reply[42];
 memset(arp_reply,0,sizeof(arp_reply));
 memcpy(arp_reply,"\x02\x00\x00\x00\x00\x01",6);
 memcpy(arp_reply+6,"\x02\x00\x00\x00\x00\x02",6);
 arp_reply[12]=0x08;arp_reply[13]=0x06;
 arp_reply[14]=0;arp_reply[15]=1;
 arp_reply[16]=0x08;arp_reply[17]=0;
 arp_reply[18]=6;arp_reply[19]=4;
 arp_reply[20]=0;arp_reply[21]=2;
 memcpy(arp_reply+22,"\x02\x00\x00\x00\x00\x02",6);
 arp_reply[28]=10;arp_reply[29]=0;arp_reply[30]=2;arp_reply[31]=2;
 memcpy(arp_reply+32,"\x02\x00\x00\x00\x00\x01",6);
 arp_reply[38]=10;arp_reply[39]=0;arp_reply[40]=2;arp_reply[41]=15;
 uint8_t learned[6];
 if(!sf_net_parse_arp_reply(arp_reply,sizeof(arp_reply),SF_NET_GATEWAY,learned))
  fail("ARP reply does not parse");
 if(memcmp(learned,"\x02\x00\x00\x00\x00\x02",6))fail("ARP reply MAC mismatch");
 loops=0;
 start=now_seconds();
 do{
  if(!sf_net_parse_arp_reply(arp_reply,sizeof(arp_reply),SF_NET_GATEWAY,learned))
   fail("ARP parser rejected a valid reply");
  loops++;
 }while(now_seconds()-start<BENCH_SECONDS);
 double arp_parse=now_seconds()-start;
 if(!arp_parse||!loops)fail("ARP parse window collapsed");
 printf("RESULT net_arp_parse_frames_per_s=%.0f\n",(double)loops/arp_parse);

 /* DHCP DISCOVER 构造：包含 BOOTP 固定段与选项。 */
 loops=0;
 start=now_seconds();
 do{
  frame_bytes=sf_net_build_dhcp(frame,(const uint8_t*)"\x02\x00\x00\x00\x00\x01",
                                0x53460001u,SF_NET_DHCP_DISCOVER,0,0);
  if(frame_bytes<300u||frame_bytes>SF_NET_FRAME_MAX)fail("unexpected DHCP frame length");
  loops++;
 }while(now_seconds()-start<BENCH_SECONDS);
 double dhcp_build=now_seconds()-start;
 if(!dhcp_build||!loops)fail("DHCP build window collapsed");
 printf("RESULT net_dhcp_build_frames_per_s=%.0f\n",(double)loops/dhcp_build);

 /* IPv4 文本解析与格式化：网络配置路径的纯字符串开销。 */
 loops=0;
 start=now_seconds();
 do{
  uint32_t parsed=0;char text[16];
  if(sf_net_parse_ipv4("10.0.2.15",&parsed)||parsed!=SF_NET_IPV4_LEN)
   fail("IPv4 parser rejected a valid address");
  sf_net_format_ipv4(parsed,text);
  if(strcmp(text,"10.0.2.15"))fail("IPv4 formatter mismatch");
  loops++;
 }while(now_seconds()-start<BENCH_SECONDS);
 double ipv4_ops=now_seconds()-start;
 if(!ipv4_ops||!loops)fail("IPv4 window collapsed");
 printf("RESULT net_ipv4_ops_per_s=%.0f\n",(double)loops/ipv4_ops);

 /* UDP 伪头校验和：对固定 208 B 段反复计算。 */
 uint8_t segment[208];
 for(unsigned i=0;i<sizeof(segment);i++)segment[i]=(uint8_t)(i*7u+3u);
 loops=0;
 start=now_seconds();
 do{
  volatile uint16_t sum=sf_net_udp_checksum(SF_NET_IPV4_LEN,SF_NET_GATEWAY,
                                            segment,sizeof(segment));
  (void)sum;
  loops++;
 }while(now_seconds()-start<BENCH_SECONDS);
 double udp_checksum=now_seconds()-start;
 if(!udp_checksum||!loops)fail("UDP checksum window collapsed");
 printf("RESULT net_udp_checksum_mib_per_s=%.1f\n",
        (double)loops*sizeof(segment)/(1024.0*1024.0)/udp_checksum);
 return 0;
}
