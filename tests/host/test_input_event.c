#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "input_event.h"
static unsigned checks;
#define CHECK(c) do{checks++;if(!(c)){fprintf(stderr,"INPUT FAIL line %d\n",__LINE__);exit(1);}}while(0)

static SfInputRing ring;

static SfInputEvent key(uint16_t type,uint16_t code){
 SfInputEvent event;
 sf_input_key_event(&event,type,code,SF_INPUT_MOD_SHIFT);
 return event;
}

int main(void){
 /* 初始化：容量夹紧到 SF_SURFACE_QUEUE，计数清零 */
 memset(&ring,0xAA,sizeof(ring));
 sf_input_ring_init(&ring,1000);
 CHECK(ring.capacity==SF_SURFACE_QUEUE);
 CHECK(ring.head==0&&ring.tail==0&&ring.dropped==0);
 CHECK(!sf_input_pending(&ring));
 for(unsigned i=0;i<sizeof(ring.reserved)/sizeof(ring.reserved[0]);i++)CHECK(ring.reserved[i]==0);
 sf_input_ring_init(&ring,0);
 CHECK(ring.capacity==0);
 SfInputEvent event=key(SF_INPUT_EVENT_KEY_DOWN,0x1E);
 CHECK(sf_input_push(&ring,&event)==SF_INVALID);
 CHECK(sf_input_pop(&ring,&event)==SF_INVALID);
 CHECK(sf_input_pending(&ring)==0);
 sf_input_ring_init(&ring,4);
 CHECK(ring.capacity==4);

 /* 先进先出、环绕、满时拒绝写入且不移动 tail */
 for(uint32_t i=0;i<3;i++){
  event=key(SF_INPUT_EVENT_KEY_DOWN,(uint16_t)(0x10+i));
  CHECK(sf_input_push(&ring,&event)==SF_OK);
 }
 CHECK(sf_input_pending(&ring)==3);
 SfInputEvent out;
 CHECK(sf_input_pop(&ring,&out)==SF_OK&&out.code==0x10);
 CHECK(sf_input_pop(&ring,&out)==SF_OK&&out.code==0x11);
 CHECK(ring.head==3&&ring.tail==2);
 for(uint32_t i=0;i<3;i++){
  event=key(SF_INPUT_EVENT_KEY_UP,(uint16_t)(0x20+i));
  CHECK(sf_input_push(&ring,&event)==SF_OK);
 }
 CHECK(ring.head==6&&ring.tail==2);
 CHECK(sf_input_pending(&ring)==4);
 event=key(SF_INPUT_EVENT_KEY_DOWN,0x30);
 CHECK(sf_input_push(&ring,&event)==SF_NO_SPACE);
 CHECK(ring.head==6&&ring.tail==2);
 CHECK(sf_input_pending(&ring)==4);
 CHECK(sf_input_pop(&ring,&out)==SF_OK&&out.code==0x12&&out.type==SF_INPUT_EVENT_KEY_DOWN);
 CHECK(sf_input_pop(&ring,&out)==SF_OK&&out.code==0x20&&out.type==SF_INPUT_EVENT_KEY_UP);
 CHECK(sf_input_pop(&ring,&out)==SF_OK&&out.code==0x21);
 CHECK(sf_input_pop(&ring,&out)==SF_OK&&out.code==0x22);
 CHECK(sf_input_pop(&ring,&out)==SF_WOULD_BLOCK);
 CHECK(ring.head==6&&ring.tail==6);
 CHECK(!sf_input_pending(&ring));
 CHECK(sf_input_push(NULL,&event)==SF_INVALID);
 CHECK(sf_input_push(&ring,NULL)==SF_INVALID);
 CHECK(sf_input_pop(&ring,NULL)==SF_INVALID);

 /* 只读消费者：本地游标前进但共享 tail 不变，可独立重放 */
 sf_input_ring_init(&ring,4);
 for(uint32_t i=0;i<3;i++){
  event=key(SF_INPUT_EVENT_KEY_DOWN,(uint16_t)(0x40+i));
  CHECK(sf_input_push(&ring,&event)==SF_OK);
 }
 uint32_t cursor=0;
 CHECK(sf_input_take(&ring,&cursor,&out)==SF_OK&&out.code==0x40);
 CHECK(sf_input_take(&ring,&cursor,&out)==SF_OK&&out.code==0x41);
 CHECK(ring.tail==0&&ring.head==3);
 CHECK(sf_input_take(&ring,&cursor,&out)==SF_OK&&out.code==0x42);
 CHECK(sf_input_take(&ring,&cursor,&out)==SF_WOULD_BLOCK);
 CHECK(cursor==3&&ring.tail==0);
 CHECK(sf_input_take(NULL,&cursor,&out)==SF_INVALID);
 CHECK(sf_input_take(&ring,NULL,&out)==SF_INVALID);
 CHECK(sf_input_take(&ring,&cursor,NULL)==SF_INVALID);

 /* 事件字段：尺寸/版本固定，TEXT 同时填 code 与 value */
 event=key(SF_INPUT_EVENT_KEY_DOWN,0x1E);
 CHECK(event.size==sizeof(SfInputEvent));
 CHECK(event.version==SF_INPUT_VERSION);
 CHECK(event.code==0x1E&&event.mods==SF_INPUT_MOD_SHIFT);
 CHECK(event.value==0&&event.reserved0==0&&event.reserved1==0);
 sf_input_text_event(&event,'A');
 CHECK(event.type==SF_INPUT_EVENT_TEXT&&event.code=='A'&&event.value=='A'&&event.mods==0);
 sf_input_key_event(NULL,SF_INPUT_EVENT_KEY_DOWN,4,0);
 sf_input_text_event(NULL,'x');

 /* PS/2 set-1 → HID：字母/数字/修饰键/功能键 */
 CHECK(sf_input_hid_from_ps2(0x1E,0)==0x04); /* A */
 CHECK(sf_input_hid_from_ps2(0x2C,0)==0x1D); /* Z */
 CHECK(sf_input_hid_from_ps2(0x10,0)==0x14); /* Q */
 CHECK(sf_input_hid_from_ps2(0x19,0)==0x13); /* P */
 CHECK(sf_input_hid_from_ps2(0x02,0)==0x1E); /* 1 */
 CHECK(sf_input_hid_from_ps2(0x0B,0)==0x27); /* 0 */
 CHECK(sf_input_hid_from_ps2(0x39,0)==0x2C); /* Space */
 CHECK(sf_input_hid_from_ps2(0x1C,0)==0x28); /* Enter */
 CHECK(sf_input_hid_from_ps2(0x01,0)==0x29); /* Escape */
 CHECK(sf_input_hid_from_ps2(0x0E,0)==0x2A); /* Backspace */
 CHECK(sf_input_hid_from_ps2(0x0F,0)==0x2B); /* Tab */
 CHECK(sf_input_hid_from_ps2(0x1D,0)==0xE0); /* Left Ctrl */
 CHECK(sf_input_hid_from_ps2(0x2A,0)==0xE1); /* Left Shift */
 CHECK(sf_input_hid_from_ps2(0x38,0)==0xE2); /* Left Alt */
 CHECK(sf_input_hid_from_ps2(0x3B,0)==0x3A); /* F1 */
 CHECK(sf_input_hid_from_ps2(0x44,0)==0x43); /* F10 */
 CHECK(sf_input_hid_from_ps2(0x57,0)==0x44); /* F11 */
 CHECK(sf_input_hid_from_ps2(0x58,0)==0x45); /* F12 */
 /* release 位由调用方剥离：0x9E → base 0x1E */
 CHECK((0x9E&0x7Fu)==0x1E&&sf_input_hid_from_ps2(0x9E&0x7Fu,0)==0x04);
 /* 扩展码（0xE0 前缀）：方向键与右侧修饰键 */
 CHECK(sf_input_hid_from_ps2(0x48,1)==0x52); /* Up */
 CHECK(sf_input_hid_from_ps2(0x50,1)==0x51); /* Down */
 CHECK(sf_input_hid_from_ps2(0x4B,1)==0x50); /* Left */
 CHECK(sf_input_hid_from_ps2(0x4D,1)==0x4F); /* Right */
 CHECK(sf_input_hid_from_ps2(0x47,1)==0x4A); /* Home */
 CHECK(sf_input_hid_from_ps2(0x4F,1)==0x4D); /* End */
 CHECK(sf_input_hid_from_ps2(0x49,1)==0x4B); /* Page Up */
 CHECK(sf_input_hid_from_ps2(0x51,1)==0x4E); /* Page Down */
 CHECK(sf_input_hid_from_ps2(0x52,1)==0x49); /* Insert */
 CHECK(sf_input_hid_from_ps2(0x53,1)==0x4C); /* Delete */
 CHECK(sf_input_hid_from_ps2(0x1D,1)==0xE4); /* Right Ctrl */
 CHECK(sf_input_hid_from_ps2(0x38,1)==0xE6); /* Right Alt */
 CHECK(sf_input_hid_from_ps2(0x1C,1)==0x58); /* KP Enter */
 CHECK(sf_input_hid_from_ps2(0x39,1)==0);    /* fake shift 前缀，不映射 */
 /* 未映射扫描码返回 0 */
 CHECK(sf_input_hid_from_ps2(0x00,0)==0);
 CHECK(sf_input_hid_from_ps2(0x7F,0)==0);
 CHECK(sf_input_hid_from_ps2(0x60,0)==0);
 CHECK(sf_input_hid_from_ps2(0x60,1)==0);

 /* HID 修饰键映射 */
 CHECK(sf_input_mod_from_hid(0xE0)==SF_INPUT_MOD_CTRL&&sf_input_mod_from_hid(0xE4)==SF_INPUT_MOD_CTRL);
 CHECK(sf_input_mod_from_hid(0xE1)==SF_INPUT_MOD_SHIFT&&sf_input_mod_from_hid(0xE5)==SF_INPUT_MOD_SHIFT);
 CHECK(sf_input_mod_from_hid(0xE2)==SF_INPUT_MOD_ALT&&sf_input_mod_from_hid(0xE6)==SF_INPUT_MOD_ALT);
 CHECK(sf_input_mod_from_hid(0xE3)==SF_INPUT_MOD_GUI&&sf_input_mod_from_hid(0xE7)==SF_INPUT_MOD_GUI);
 CHECK(sf_input_mod_from_hid(0x04)==0&&sf_input_mod_from_hid(0x52)==0);

 /* PS/2 字节流：按下/释放配对、修饰键状态、0xE0 扩展、Pause 与噪声 */
 SfInputPs2State ps2;
 sf_input_ps2_init(&ps2);
 CHECK(ps2.mods==0&&ps2.extended==0&&ps2.skip==0);
 CHECK(sf_input_ps2_byte(&ps2,0x1E,&out)==1);
 CHECK(out.type==SF_INPUT_EVENT_KEY_DOWN&&out.code==0x04&&out.mods==0);
 CHECK(sf_input_ps2_byte(&ps2,0x9E,&out)==1);
 CHECK(out.type==SF_INPUT_EVENT_KEY_UP&&out.code==0x04&&out.mods==0);
 CHECK(sf_input_ps2_byte(&ps2,0x2A,&out)==1);
 CHECK(out.type==SF_INPUT_EVENT_KEY_DOWN&&out.code==0xE1&&out.mods==SF_INPUT_MOD_SHIFT);
 CHECK(sf_input_ps2_byte(&ps2,0x1E,&out)==1&&out.mods==SF_INPUT_MOD_SHIFT);
 CHECK(sf_input_ps2_byte(&ps2,0xAA,&out)==1);
 CHECK(out.type==SF_INPUT_EVENT_KEY_UP&&out.code==0xE1&&out.mods==0);
 CHECK(sf_input_ps2_byte(&ps2,0x1E,&out)==1&&out.mods==0);
 CHECK(sf_input_ps2_byte(&ps2,0xE0,&out)==0);
 CHECK(sf_input_ps2_byte(&ps2,0x48,&out)==1);
 CHECK(out.type==SF_INPUT_EVENT_KEY_DOWN&&out.code==0x52);
 CHECK(sf_input_ps2_byte(&ps2,0xE0,&out)==0);
 CHECK(sf_input_ps2_byte(&ps2,0xC8,&out)==1);
 CHECK(out.type==SF_INPUT_EVENT_KEY_UP&&out.code==0x52);
 /* PrintScreen 的 E0 2A 假 Shift 不产生事件 */
 CHECK(sf_input_ps2_byte(&ps2,0xE0,&out)==0);
 CHECK(sf_input_ps2_byte(&ps2,0x2A,&out)==0);
 /* E1 Pause 序列整体吞掉：E1 1D 45 E1 9D C5 */
 CHECK(sf_input_ps2_byte(&ps2,0xE1,&out)==0);
 for(unsigned i=0;i<5;i++)CHECK(sf_input_ps2_byte(&ps2,(uint8_t)(i==0?0x1D:i==1?0x45:i==2?0xE1:i==3?0x9D:0xC5),&out)==0);
 CHECK(sf_input_ps2_byte(&ps2,0x1E,&out)==1&&out.mods==0);
 /* ACK/Resend 与未映射扫描码被忽略 */
 CHECK(sf_input_ps2_byte(&ps2,0xFA,&out)==0);
 CHECK(sf_input_ps2_byte(&ps2,0xFE,&out)==0);
 CHECK(sf_input_ps2_byte(&ps2,0x60,&out)==0);
 CHECK(sf_input_ps2_byte(NULL,0x1E,&out)==SF_INVALID);
 CHECK(sf_input_ps2_byte(&ps2,0x1E,NULL)==SF_INVALID);
 sf_input_ps2_init(NULL);
 printf("input checks: %u\n",checks);
 return 0;
}
