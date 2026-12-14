#include "libsf.h"
#include "usb_input.h"
#include "pointer_event.h"

enum { QUEUE_SIZE = 64 };
typedef struct {
 uint32_t events[QUEUE_SIZE];
 unsigned first,count,overflow;
} InputQueue;
static uint32_t input_endpoint,input_pid;
static InputQueue keyboard,pointer;
static SfInputRing structured;
static uint16_t keyboard_mods;
static int structured_overflow;

void sf_usb_input_bind(uint32_t endpoint,uint32_t pid){
 input_endpoint=endpoint;
 input_pid=pid;
 memset(&keyboard,0,sizeof(keyboard));
 memset(&pointer,0,sizeof(pointer));
 sf_input_ring_init(&structured,SF_SURFACE_QUEUE);
 keyboard_mods=0;
 structured_overflow=0;
}

static void queue_push(InputQueue *queue,uint32_t event){
 if(queue->count==QUEUE_SIZE){queue->overflow=1;return;}
 queue->events[(queue->first+queue->count)%QUEUE_SIZE]=event;
 queue->count++;
}

static void input_receive(void){
 if(!input_endpoint)return;
 for(unsigned i=0;i<8u;i++){
  SfMessage message;
  long from=sf_recv(input_endpoint,&message,sf_deadline(0));
  if(from<0)return;
  if(message.h.cap_count){
   sf_sys(SYS_CAP_CLOSE,message.handle,0,0);
   continue;
  }
  if(from!=(long)input_pid||message.h.opcode!=SF_USB_INPUT_REPORTS||
     message.length>SF_USB_INPUT_BATCH*sizeof(uint32_t)||message.length%sizeof(uint32_t))continue;
  if(message.mode)keyboard.overflow=pointer.overflow=structured_overflow=1;
  for(unsigned offset=0;offset<message.length;offset+=sizeof(uint32_t)){
   uint32_t event;
   memcpy(&event,message.data+offset,sizeof(event));
   if(event&SF_USB_KEY_EVENT){
    uint16_t code=(uint16_t)(event&0xFFu);
    int down=(event>>24)&1u;
    uint16_t bit=sf_input_mod_from_hid(code);
    if(bit){if(down)keyboard_mods=(uint16_t)(keyboard_mods|bit);else keyboard_mods=(uint16_t)(keyboard_mods&~bit);}
    SfInputEvent structured_event;
    sf_input_key_event(&structured_event,down?SF_INPUT_EVENT_KEY_DOWN:SF_INPUT_EVENT_KEY_UP,code,keyboard_mods);
    if(sf_input_push(&structured,&structured_event)==SF_NO_SPACE)structured.dropped++;
    uint8_t ascii=(uint8_t)((event>>8)&0xFFu);
    if(down&&ascii)queue_push(&keyboard,ascii);
   }else if(event<=UINT8_MAX){
    queue_push(&keyboard,event);
   }else if(event>=SF_POINTER_USB_EVENT&&event<(2u*SF_POINTER_USB_EVENT)){
    queue_push(&pointer,event);
   }
  }
 }
}

static long next_event(InputQueue *queue){
 input_receive();
 if(queue->overflow){
  queue->first=queue->count=queue->overflow=0;
  return SF_EVENT_OVERFLOW;
 }
 if(!queue->count)return SF_WOULD_BLOCK;
 uint32_t event=queue->events[queue->first];
 queue->first=(queue->first+1)%QUEUE_SIZE;
 queue->count--;
 return (long)event;
}

long sf_usb_keyboard_next(void){return next_event(&keyboard);}
long sf_usb_pointer_next(void){return next_event(&pointer);}
void sf_usb_pointer_clear(void){
 input_receive();
 pointer.first=pointer.count=pointer.overflow=0;
}
int sf_usb_event_next(SfInputEvent *out){
 if(!out)return SF_INVALID;
 /* USB 不可用时 bind 从未执行，环容量为 0，按“暂无事件”处理。 */
 if(!structured.capacity)return SF_WOULD_BLOCK;
 input_receive();
 if(structured_overflow){
  structured_overflow=0;
  sf_input_ring_init(&structured,SF_SURFACE_QUEUE);
  return SF_EVENT_OVERFLOW;
 }
 return sf_input_pop(&structured,out);
}
