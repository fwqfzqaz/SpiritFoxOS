#include "input_event.h"
/* 输入环与扫描码映射：纯函数、无 libc。环满时拒绝写入而不回收 tail，
 * 避免生产者与消费者同时推进读计数；丢弃由调用方累加 dropped。 */

void sf_input_ring_init(SfInputRing*ring,uint32_t capacity){
 if(!ring)return;
 ring->head=ring->tail=ring->dropped=0;
 ring->capacity=capacity>SF_SURFACE_QUEUE?SF_SURFACE_QUEUE:capacity;
 for(unsigned i=0;i<sizeof(ring->reserved)/sizeof(ring->reserved[0]);i++)ring->reserved[i]=0;
}

uint32_t sf_input_pending(const SfInputRing*ring){
 if(!ring||!ring->capacity||ring->capacity>SF_SURFACE_QUEUE)return 0;
 return ring->head-ring->tail;
}

int sf_input_push(SfInputRing*ring,const SfInputEvent*event){
 if(!ring||!event||!ring->capacity||ring->capacity>SF_SURFACE_QUEUE)return SF_INVALID;
 if(ring->head-ring->tail>=ring->capacity)return SF_NO_SPACE;
 ring->events[ring->head%ring->capacity]=*event;
 ring->head++;
 return SF_OK;
}

int sf_input_pop(SfInputRing*ring,SfInputEvent*out){
 if(!ring||!out||!ring->capacity||ring->capacity>SF_SURFACE_QUEUE)return SF_INVALID;
 if(ring->head==ring->tail)return SF_WOULD_BLOCK;
 *out=ring->events[ring->tail%ring->capacity];
 ring->tail++;
 return SF_OK;
}

/* 被授权者只有只读映射，无法推进共享 tail；游标由调用方私有保存。 */
int sf_input_take(const SfInputRing*ring,uint32_t*cursor,SfInputEvent*out){
 if(!ring||!cursor||!out||!ring->capacity||ring->capacity>SF_SURFACE_QUEUE)return SF_INVALID;
 if(ring->head==*cursor)return SF_WOULD_BLOCK;
 *out=ring->events[*cursor%ring->capacity];
 (*cursor)++;
 return SF_OK;
}

static uint16_t ps2_extended(uint8_t base){
 switch(base){
 case 0x1C:return 0x58; /* KP Enter */
 case 0x1D:return 0xE4; /* Right Ctrl */
 case 0x35:return 0x54; /* KP / */
 case 0x37:return 0x46; /* Print Screen */
 case 0x38:return 0xE6; /* Right Alt */
 case 0x47:return 0x4A; /* Home */
 case 0x48:return 0x52; /* Up */
 case 0x49:return 0x4B; /* Page Up */
 case 0x4B:return 0x50; /* Left */
 case 0x4D:return 0x4F; /* Right */
 case 0x4F:return 0x4D; /* End */
 case 0x50:return 0x51; /* Down */
 case 0x51:return 0x4E; /* Page Down */
 case 0x52:return 0x49; /* Insert */
 case 0x53:return 0x4C; /* Delete */
 case 0x5B:return 0xE3; /* Left GUI */
 case 0x5C:return 0xE7; /* Right GUI */
 default:return 0;
 }
}

uint16_t sf_input_hid_from_ps2(uint8_t base,unsigned extended){
 static const uint8_t digits[10]={0x1E,0x1F,0x20,0x21,0x22,0x23,0x24,0x25,0x26,0x27};
 static const uint8_t top[10]={0x14,0x1A,0x08,0x15,0x17,0x1C,0x18,0x0C,0x12,0x13};
 static const uint8_t middle[9]={0x04,0x16,0x07,0x09,0x0A,0x0B,0x0D,0x0E,0x0F};
 static const uint8_t bottom[7]={0x1D,0x1B,0x06,0x19,0x05,0x11,0x10};
 static const uint8_t function[10]={0x3A,0x3B,0x3C,0x3D,0x3E,0x3F,0x40,0x41,0x42,0x43};
 if(extended)return ps2_extended(base);
 if(base>=0x02&&base<=0x0B)return digits[base-0x02];
 if(base>=0x10&&base<=0x19)return top[base-0x10];
 if(base>=0x1E&&base<=0x26)return middle[base-0x1E];
 if(base>=0x2C&&base<=0x32)return bottom[base-0x2C];
 if(base>=0x3B&&base<=0x44)return function[base-0x3B];
 switch(base){
 case 0x01:return 0x29; /* Escape */
 case 0x0C:return 0x2D; /* - */
 case 0x0D:return 0x2E; /* = */
 case 0x0E:return 0x2A; /* Backspace */
 case 0x0F:return 0x2B; /* Tab */
 case 0x1A:return 0x2F; /* [ */
 case 0x1B:return 0x30; /* ] */
 case 0x1C:return 0x28; /* Enter */
 case 0x1D:return 0xE0; /* Left Ctrl */
 case 0x27:return 0x33; /* ; */
 case 0x28:return 0x34; /* ' */
 case 0x29:return 0x35; /* ` */
 case 0x2A:return 0xE1; /* Left Shift */
 case 0x2B:return 0x31; /* \ */
 case 0x33:return 0x36; /* , */
 case 0x34:return 0x37; /* . */
 case 0x35:return 0x38; /* / */
 case 0x36:return 0xE5; /* Right Shift */
 case 0x37:return 0x55; /* KP * */
 case 0x38:return 0xE2; /* Left Alt */
 case 0x39:return 0x2C; /* Space */
 case 0x3A:return 0x39; /* Caps Lock */
 case 0x45:return 0x53; /* Num Lock */
 case 0x46:return 0x47; /* Scroll Lock */
 case 0x47:return 0x5F; /* KP 7 */
 case 0x48:return 0x60; /* KP 8 */
 case 0x49:return 0x61; /* KP 9 */
 case 0x4A:return 0x56; /* KP - */
 case 0x4B:return 0x5C; /* KP 4 */
 case 0x4C:return 0x5D; /* KP 5 */
 case 0x4D:return 0x5E; /* KP 6 */
 case 0x4E:return 0x57; /* KP + */
 case 0x4F:return 0x59; /* KP 1 */
 case 0x50:return 0x5A; /* KP 2 */
 case 0x51:return 0x5B; /* KP 3 */
 case 0x52:return 0x62; /* KP 0 */
 case 0x53:return 0x63; /* KP . */
 case 0x57:return 0x44; /* F11 */
 case 0x58:return 0x45; /* F12 */
 default:return 0;
 }
}

uint16_t sf_input_mod_from_hid(uint16_t code){
 switch(code){
 case 0xE0:case 0xE4:return SF_INPUT_MOD_CTRL;
 case 0xE1:case 0xE5:return SF_INPUT_MOD_SHIFT;
 case 0xE2:case 0xE6:return SF_INPUT_MOD_ALT;
 case 0xE3:case 0xE7:return SF_INPUT_MOD_GUI;
 default:return 0;
 }
}

void sf_input_ps2_init(SfInputPs2State*state){
 if(!state)return;
 state->mods=0;state->extended=0;state->skip=0;
}

int sf_input_ps2_byte(SfInputPs2State*state,uint8_t byte,SfInputEvent*out){
 if(!state||!out)return SF_INVALID;
 /* Pause 的 E1 1D 45 E1 9D C5 序列整体吞掉，避免伪 Ctrl 事件。 */
 if(state->skip){state->skip--;return 0;}
 if(byte==0xE0){state->extended=1;return 0;}
 if(byte==0xE1){state->extended=0;state->skip=5;return 0;}
 if(byte==0xFA||byte==0xFE)return 0; /* i8042 ACK/Resend 噪声 */
 unsigned extended=state->extended;state->extended=0;
 unsigned released=byte&0x80u;
 uint16_t code=sf_input_hid_from_ps2(byte&0x7Fu,extended);
 if(!code)return 0;
 uint16_t bit=sf_input_mod_from_hid(code);
 if(bit){if(released)state->mods=(uint16_t)(state->mods&~bit);else state->mods|=bit;}
 sf_input_key_event(out,released?SF_INPUT_EVENT_KEY_UP:SF_INPUT_EVENT_KEY_DOWN,code,state->mods);
 return 1;
}

void sf_input_key_event(SfInputEvent*event,uint16_t type,uint16_t code,uint16_t mods){
 if(!event)return;
 event->size=sizeof(*event);
 event->version=SF_INPUT_VERSION;
 event->type=type;
 event->code=code;
 event->mods=mods;
 event->reserved0=0;
 event->value=0;
 event->reserved1=0;
}

void sf_input_text_event(SfInputEvent*event,uint16_t ascii){
 sf_input_key_event(event,SF_INPUT_EVENT_TEXT,ascii,0);
 if(event)event->value=ascii;
}
