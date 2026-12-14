#include "kernel.h"
#include "pointer_event.h"

enum { AUX_DATA = 0x60, AUX_STATUS = 0x64, POINTER_EVENTS = 512, KEY_EVENTS = 256 };
static uint8_t events[POINTER_EVENTS];
static unsigned event_head, event_count, event_overflow;
static int aux_enabled;
/* PS/2 键盘与鼠标共用 i8042 输出缓冲：状态位 bit5=0 的字节属于键盘。
 * 未启用键盘时保持旧行为直接丢弃，启用后按原始扫描码排队。 */
static uint8_t keys[KEY_EVENTS];
static unsigned key_head, key_count, key_overflow;
static int key_enabled;

static void pointer_input_push(uint8_t event){
 if(event_count==POINTER_EVENTS){event_overflow=1;return;}
 events[(event_head+event_count)%POINTER_EVENTS]=event;
 event_count++;
}

static void keyboard_input_push(uint8_t byte){
 if(key_count==KEY_EVENTS){key_overflow=1;return;}
 keys[(key_head+key_count)%KEY_EVENTS]=byte;
 key_count++;
}

void pointer_aux_irq(void){
 if(!aux_enabled&&!key_enabled)return;
 for(unsigned i=0;i<128u;i++){
  uint8_t status=inb(AUX_STATUS);
  if(!(status&1u))break;
  uint8_t data=inb(AUX_DATA);
  if(status&0x20u){if(aux_enabled)pointer_input_push(data);}
  else if(key_enabled)keyboard_input_push(data);
 }
}

long pointer_aux_io(uint64_t operation,uint64_t value){
 if(value>UINT8_MAX)return SF_INVALID;
 if(aux_enabled&&operation!=SF_AUX_ENABLE_IRQ&&operation!=SF_AUX_ENABLE_KEY_IRQ&&operation!=SF_AUX_READ_KEY)return SF_BUSY;
 switch(operation){
  case SF_AUX_READ_STATUS:return inb(AUX_STATUS);
  case SF_AUX_READ_DATA:return inb(AUX_DATA);
  case SF_AUX_WRITE_COMMAND:outb(AUX_STATUS,(uint8_t)value);return 0;
  case SF_AUX_WRITE_DATA:outb(AUX_DATA,(uint8_t)value);return 0;
  case SF_AUX_ENABLE_IRQ:
   aux_enabled=1;
   outb(0x21,(uint8_t)(inb(0x21)&~0x04u));
   outb(0xa1,(uint8_t)(inb(0xa1)&~0x10u));
   return 0;
  case SF_AUX_ENABLE_KEY_IRQ:
   key_enabled=1;
   outb(0x21,(uint8_t)(inb(0x21)&~0x02u));
   return 0;
  case SF_AUX_READ_KEY:
   /* 部分固件只把 IRQ1 投递到 8259，读时再排空一次保证两条路由一致。 */
   pointer_aux_irq();
   if(key_overflow){key_head=key_count=key_overflow=0;return SF_EVENT_OVERFLOW;}
   if(!key_count)return SF_WOULD_BLOCK;
   uint8_t key=keys[key_head];
   key_head=(key_head+1)%KEY_EVENTS;
   key_count--;
   return (long)key;
  default:return SF_INVALID;
 }
}

long pointer_event_read(int discard){
 /* Some firmware routes AUX through the PIC only. Pull pending bytes on
  * reads as well so the module has the same input path on either route. */
 pointer_aux_irq();
 if(discard||event_overflow){
  event_head=event_count=event_overflow=0;
  return discard?0:SF_EVENT_OVERFLOW;
 }
 if(!event_count)return SF_WOULD_BLOCK;
 uint8_t event=events[event_head];
 event_head=(event_head+1)%POINTER_EVENTS;
 event_count--;
 return (long)event;
}
