#include "libsf.h"
#include "usb_input.h"

enum { QUEUE_SIZE = 64 };
typedef struct {
 uint64_t events[QUEUE_SIZE];
 unsigned first,count,overflow;
} InputQueue;
static uint32_t input_endpoint,input_pid;
static InputQueue keyboard,pointer;

void sf_usb_input_bind(uint32_t endpoint,uint32_t pid){
 input_endpoint=endpoint;
 input_pid=pid;
 memset(&keyboard,0,sizeof(keyboard));
 memset(&pointer,0,sizeof(pointer));
}

static void queue_push(InputQueue *queue,uint64_t event){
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
     message.length>SF_USB_INPUT_BATCH*sizeof(uint64_t)||message.length%sizeof(uint64_t))continue;
  if(message.mode)keyboard.overflow=pointer.overflow=1;
  for(unsigned offset=0;offset<message.length;offset+=sizeof(uint64_t)){
   uint64_t event;
   memcpy(&event,message.data+offset,sizeof(event));
   if((event&SF_CONSOLE_KEYBOARD_EVENT)&&event<(SF_CONSOLE_KEYBOARD_EVENT<<1)){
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
 uint64_t event=queue->events[queue->first];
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
