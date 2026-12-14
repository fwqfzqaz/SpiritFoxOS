#include "pointer_input.h"
#include "pointer_event.h"
#include "libsf.h"
#include "usb_input.h"

#define PS2_STATUS_OBF 0x01u
#define PS2_STATUS_IBF 0x02u
#define PS2_COMMAND_ATTEMPTS 200000u
static uint8_t packet[3];
static unsigned packet_index;
static uint32_t pointer_width,pointer_height;
static int32_t pointer_x,pointer_y;
static int aux_configured;
static int keyboard_ready;
#define PS2_ACCEL_FLOOR 3   /* <=3px：1:1，精细瞄准 */
#define PS2_ACCEL_CEIL 20   /* >=20px：达到最大增益 */
#define PS2_ACCEL_MAX16 28  /* 28/16 = 1.75 倍 */
static int64_t pointer_acc_x,pointer_acc_y;


static long aux_io(unsigned operation,uint8_t value){
 return sf_sys(SYS_AUX_IO,operation,value,0);
}

static int wait_write(void){
 for(unsigned i=0;i<PS2_COMMAND_ATTEMPTS;i++){
  long status=aux_io(SF_AUX_READ_STATUS,0);
  if(status<0)return 0;
  if(!(status&PS2_STATUS_IBF))return 1;
 }
 return 0;
}

static int write_aux(unsigned operation,uint8_t value){
 return wait_write()&&!aux_io(operation,value);
}

static long read_aux(void){
 for(unsigned i=0;i<PS2_COMMAND_ATTEMPTS;i++){
  long status=aux_io(SF_AUX_READ_STATUS,0);
  if(status<0)return status;
  if(status&PS2_STATUS_OBF)return aux_io(SF_AUX_READ_DATA,0);
 }
 return SF_TIMEOUT;
}

static void flush_aux(void){
 for(unsigned i=0;i<64u;i++){
  long status=aux_io(SF_AUX_READ_STATUS,0);
  if(status<0||!(status&PS2_STATUS_OBF))return;
  aux_io(SF_AUX_READ_DATA,0);
 }
}

static void configure_aux(void){
 if(aux_configured)return;
 if(!write_aux(SF_AUX_WRITE_COMMAND,0xa8))return;
 flush_aux();
 for(unsigned attempt=0;attempt<3u;attempt++){
  if(!write_aux(SF_AUX_WRITE_COMMAND,0xd4)||!write_aux(SF_AUX_WRITE_DATA,0xf4))return;
  long response=read_aux();
  if(response==0xfa)break;
 }
 flush_aux();
 if(!write_aux(SF_AUX_WRITE_COMMAND,0x20))return;
 long config=read_aux();
 if(config<0||!write_aux(SF_AUX_WRITE_COMMAND,0x60)||
    !write_aux(SF_AUX_WRITE_DATA,(uint8_t)(config|0x02)))return;
 aux_configured=aux_io(SF_AUX_ENABLE_IRQ,0)==0;
}

static int32_t ps2_gain16(int32_t dx,int32_t dy){
 int32_t ax=dx<0?-dx:dx,ay=dy<0?-dy:dy,peak=ax>ay?ax:ay;
 if(peak<=PS2_ACCEL_FLOOR)return 16;
 if(peak>=PS2_ACCEL_CEIL)return PS2_ACCEL_MAX16;
 return 16+((peak-PS2_ACCEL_FLOOR)*(PS2_ACCEL_MAX16-16))/(PS2_ACCEL_CEIL-PS2_ACCEL_FLOOR);
}
static long pointer_report(int32_t dx,int32_t dy,uint8_t buttons){
 /* 先按自适应增益累加（1/16 像素），再取整写入坐标，余量留到下一包。 */
 int32_t gain=ps2_gain16(dx,dy);
 pointer_acc_x+=(int64_t)dx*gain;
 pointer_acc_y+=(int64_t)dy*gain;
 int32_t mx=(int32_t)(pointer_acc_x/16),my=(int32_t)(pointer_acc_y/16);
 pointer_acc_x-=mx*16;pointer_acc_y-=my*16;
 pointer_x+=mx;
 pointer_y-=my;
 int32_t cx=pointer_x,cy=pointer_y;
 if(pointer_x<0)pointer_x=0;
 if(pointer_y<0)pointer_y=0;
 if(pointer_width&&pointer_x>(int32_t)pointer_width-1)pointer_x=(int32_t)pointer_width-1;
 if(pointer_height&&pointer_y>(int32_t)pointer_height-1)pointer_y=(int32_t)pointer_height-1;
 /* 撞到边界时清掉亚像素余量，避免回头时先补一大段旧位移。 */
 if(pointer_x!=cx||pointer_y!=cy)pointer_acc_x=pointer_acc_y=0;
 return (long)(0x80000000u|((uint32_t)(buttons&7u)<<26)|
               ((uint32_t)pointer_y<<13)|(uint32_t)pointer_x);
}

void sf_pointer_reset(void){
 configure_aux();
 sf_usb_pointer_clear();
 long geometry=sf_sys(SYS_POINTER_EVENT,1,0,0);
 if(geometry>=0){
  pointer_width=(uint32_t)geometry;
  pointer_height=(uint32_t)((uint64_t)geometry>>32);
 }
 pointer_x=(int32_t)(pointer_width/2u);
 pointer_y=(int32_t)(pointer_height/2u);
 pointer_acc_x=pointer_acc_y=0;
 packet_index=0;
}

void sf_keyboard_enable(void){
 if(keyboard_ready)return;
 keyboard_ready=aux_io(SF_AUX_ENABLE_KEY_IRQ,0)==0;
}

long sf_keyboard_read(void){
 return aux_io(SF_AUX_READ_KEY,0);
}

long sf_pointer_read(void){
 for(unsigned i=0;i<128u;i++){
  long event=sf_sys(SYS_POINTER_EVENT,0,0,0);
  if(event==SF_WOULD_BLOCK)event=sf_usb_pointer_next();
  if(event==SF_EVENT_OVERFLOW)packet_index=0;
  if(event<0)return event;
  uint32_t data=(uint32_t)event;
  if(data&SF_POINTER_USB_EVENT){
   return pointer_report((int8_t)(data>>8),-(int8_t)(data>>16),(uint8_t)data);
  }
  if(!packet_index&&!(data&0x08u))continue;
  packet[packet_index++]=(uint8_t)data;
  if(packet_index<sizeof(packet))continue;
  packet_index=0;
  int32_t dx=packet[1],dy=packet[2];
  if(packet[0]&0x10u)dx-=256;
  if(packet[0]&0x20u)dy-=256;
  return pointer_report(dx,dy,packet[0]);
 }
 return SF_WOULD_BLOCK;
}
