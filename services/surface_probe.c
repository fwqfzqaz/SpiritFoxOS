/* surfaceprobe：D0.4 的 ring-3 surface 探针。
 * 创建双缓冲像素 SHM → 向 Root 发 OP_SURFACE_ATTACH → 只读映射输入环 →
 * 直接向 present 能力提交带 damage 的帧 → 读取输入事件 → 自行退出。
 * 串口输出只作为 QEMU 无显示测试的可观测证据。 */
#include "libsf.h"
#include "surface.h"
#include "input_event.h"
#include "arguments.h"

#define PROBE_W 320u
#define PROBE_H 200u
#define PROBE_FRAMES 40u
#define PROBE_SQUARE_W 40u
#define PROBE_SQUARE_H 30u

static SfInputRing*ring;
static uint32_t ring_cursor;

/* 应用只有只读映射：消费游标保存在本地，不回写共享环。 */
static unsigned ring_drain(uint32_t*last){
 unsigned seen=0;SfInputEvent event;
 if(!ring)return 0;
 while(sf_input_take(ring,&ring_cursor,&event)==SF_OK){
  seen++;
  if(event.type==SF_INPUT_EVENT_TEXT||event.type==SF_INPUT_EVENT_KEY_DOWN||event.type==SF_INPUT_EVENT_KEY_UP){
   *last=event.code;
   if(seen<=8){sf_log("SURFACE: key type=");sf_number(event.type);sf_log(" code=");sf_number(event.code);sf_log("\n");}
  }
 }
 return seen;
}

long sf_main(const SfBootArgs*a,size_t bytes){
 if(sf_boot_arguments_validate(a,bytes))return 1;
 long shm=sf_shm_create((uint64_t)PROBE_W*PROBE_H*4u*SF_SURFACE_BUFFERS);
 if(shm<0)return 2;
 long base=sf_shm_map((uint32_t)shm);
 if(base<0)return 3;
 uint32_t*pixels=(uint32_t*)base;
 for(uint32_t i=0;i<PROBE_W*PROBE_H*SF_SURFACE_BUFFERS;i++)pixels[i]=0x00204060u;
 SfMessage m;sf_message(&m,OP_SURFACE_ATTACH,1);
 SfSurfaceInfo info={sizeof(info),SF_SURFACE_VERSION,(uint32_t)shm,PROBE_W,PROBE_H,
                     PROBE_W*4u,SF_SURFACE_ARGB8888,SF_SURFACE_BUFFERS,0,0,0};
 m.length=sizeof(info);memcpy(m.data,&info,sizeof(info));
 int r=sf_send(a->manager,&m);
 if(r)return 4;
 long from=sf_recv(a->service,&m,sf_deadline(3000));
 if(from<0){
  sf_log("SURFACE: recv failed code=");sf_number(from<0?-from:from);sf_log("\n");
  return 5;
 }
 if(m.status){
  sf_log("SURFACE: attach denied code=");sf_number(m.status<0?-m.status:m.status);sf_log("\n");
  return 6;
 }
 if(m.length<sizeof(SfSurfaceReply))return 7;
 SfSurfaceReply reply;memcpy(&reply,m.data,sizeof(reply));
 uint64_t present=(uint32_t)m.handle;
 if(!present)return 8;
 long ring_base=sf_shm_map(reply.input_shm_id);
 if(ring_base<0)return 9;
 ring=(SfInputRing*)ring_base;
 sf_log("SURFACE: attached input_shm=");sf_number(reply.input_shm_id);
 sf_log(" bytes=");sf_number(reply.input_bytes);
 sf_log(" cap=");sf_number(present);sf_log("\n");
 unsigned inputs=0,presented=0,dropped=0;uint32_t last=0;
 for(uint32_t frame=0;frame<PROBE_FRAMES;frame++){
  uint32_t x=(frame*7u)%(PROBE_W-PROBE_SQUARE_W),y=(frame*5u)%(PROBE_H-PROBE_SQUARE_H);
  uint32_t color=0xff000000u|((frame*53u+17u)&0xffu)|
                 (((frame*97u+31u)&0xffu)<<8)|(((frame*29u+7u)&0xffu)<<16);
  for(uint32_t row=0;row<PROBE_SQUARE_H;row++)
   for(uint32_t col=0;col<PROBE_SQUARE_W;col++)
    pixels[(uint64_t)(y+row)*PROBE_W+(x+col)]=color;
  SfMessage p;sf_message(&p,OP_SURFACE_PRESENT,++presented);
  SfSurfacePresent present_info;
  memset(&present_info,0,sizeof(present_info));
  present_info.size=sizeof(present_info);present_info.version=SF_SURFACE_VERSION;
  present_info.buffer=0;present_info.seq=frame;
  if(frame==0){
   present_info.rect_count=1;
   present_info.rects[0]=(SfSurfaceRect){0,0,PROBE_W,PROBE_H};
  }else{
   present_info.rect_count=1;
   present_info.rects[0]=(SfSurfaceRect){(uint16_t)x,(uint16_t)y,PROBE_SQUARE_W,PROBE_SQUARE_H};
  }
  p.length=sizeof(present_info);memcpy(p.data,&present_info,sizeof(present_info));
  int sent=sf_send(present,&p);
  if(sent){
   dropped++;
   if(dropped<=2){sf_log("SURFACE: present send code=");sf_number(sent<0?-sent:sent);sf_log("\n");}
  }
  inputs+=ring_drain(&last);
  if(last=='q'||last=='Q')break;
  uint64_t until=sf_ticks()+2u;
  while(sf_ticks()<until)sf_yield();
 }
 /* 最后一帧留给 wm 消费后再退出；像素 SHM 由内核在进程结束时回收。 */
 {uint64_t until=sf_ticks()+10u;while(sf_ticks()<until)sf_yield();}
 sf_log("SURFACE: done presents=");sf_number(presented);
 sf_log(" input=");sf_number(inputs);
 sf_log(" dropped=");sf_number(dropped);
 sf_log(" ring_dropped=");sf_number(ring?ring->dropped:0);
 sf_log("\n");
 return 0;
}
