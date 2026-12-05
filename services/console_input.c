#include "console_input.h"
#include "console_event.h"
#include "libsf.h"
#include "usb_input.h"

enum { KEYBOARD_KEYS = 6 };
static uint8_t last_keys[SF_CONSOLE_KEYBOARD_SLOTS][KEYBOARD_KEYS];
static uint8_t pending[KEYBOARD_KEYS];
static unsigned pending_next, pending_count;

static char key_ascii(uint8_t key,int shift){
 switch(key){
  case 0x04:return shift?'A':'a';case 0x05:return shift?'B':'b';case 0x06:return shift?'C':'c';
  case 0x07:return shift?'D':'d';case 0x08:return shift?'E':'e';case 0x09:return shift?'F':'f';
  case 0x0a:return shift?'G':'g';case 0x0b:return shift?'H':'h';case 0x0c:return shift?'I':'i';
  case 0x0d:return shift?'J':'j';case 0x0e:return shift?'K':'k';case 0x0f:return shift?'L':'l';
  case 0x10:return shift?'M':'m';case 0x11:return shift?'N':'n';case 0x12:return shift?'O':'o';
  case 0x13:return shift?'P':'p';case 0x14:return shift?'Q':'q';case 0x15:return shift?'R':'r';
  case 0x16:return shift?'S':'s';case 0x17:return shift?'T':'t';case 0x18:return shift?'U':'u';
  case 0x19:return shift?'V':'v';case 0x1a:return shift?'W':'w';case 0x1b:return shift?'X':'x';
  case 0x1c:return shift?'Y':'y';case 0x1d:return shift?'Z':'z';
  case 0x1e:return shift?'!':'1';case 0x1f:return shift?'@':'2';case 0x20:return shift?'#':'3';
  case 0x21:return shift?'$':'4';case 0x22:return shift?'%':'5';case 0x23:return shift?'^':'6';
  case 0x24:return shift?'&':'7';case 0x25:return shift?'*':'8';case 0x26:return shift?'(':'9';
  case 0x27:return shift?')':'0';
  case 0x28:return '\r';case 0x29:return 0x1b;case 0x2a:return 8;case 0x2b:return '\t';
  case 0x2c:return ' ';case 0x2d:return shift?'_':'-';case 0x2e:return shift?'+':'=';
  case 0x2f:return shift?'{':'[';case 0x30:return shift?'}':']';case 0x31:return shift?'|':'\\';
  case 0x33:return shift?':':';';case 0x34:return shift?'"':'\'';case 0x35:return shift?'~':'`';
  case 0x36:return shift?'<':',';case 0x37:return shift?'>':'.';case 0x38:return shift?'?':'/';
  default:return 0;
 }
}
/* Translate only new presses. Each keyboard has its own held-key state. */
static void keyboard_report(uint64_t event){
 unsigned slot=(unsigned)(event>>SF_CONSOLE_KEYBOARD_SLOT_SHIFT)&(SF_CONSOLE_KEYBOARD_SLOTS-1u);
 uint8_t *previous=last_keys[slot];
 uint8_t keys[KEYBOARD_KEYS];
 int shift=(event&0x22u)!=0;
 for(unsigned i=0;i<KEYBOARD_KEYS;i++){
  uint8_t key=(uint8_t)(event>>(8u*(i+1u)));
  keys[i]=key;
  if(!key)continue;
  unsigned j=0;
  while(j<KEYBOARD_KEYS&&previous[j]!=key)j++;
  if(j<KEYBOARD_KEYS)continue;
  char c=key_ascii(key,shift);
  if(c)pending[pending_count++]=(uint8_t)c;
 }
 memcpy(previous,keys,sizeof(keys));
}

long sf_console_read(void){
 if(pending_next<pending_count)return pending[pending_next++];
 pending_next=pending_count=0;
 for(unsigned i=0;i<64u;i++){
  long event=sf_sys(SYS_CONSOLE_EVENT,0,0,0);
  if(event==SF_WOULD_BLOCK)event=sf_usb_keyboard_next();
  if(event==SF_EVENT_OVERFLOW)memset(last_keys,0,sizeof(last_keys));
  if(event<0||!((uint64_t)event&SF_CONSOLE_KEYBOARD_EVENT))return event;
  keyboard_report((uint64_t)event);
  if(pending_count)return pending[pending_next++];
 }
 return SF_WOULD_BLOCK;
}
