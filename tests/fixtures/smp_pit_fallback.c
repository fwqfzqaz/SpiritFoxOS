/* Keep the real PIT and PIC, but simulate OUT2 stuck low during calibration.
 * Only the private fallback image links this translation unit. */
#include "../../kernel/kernel.h"
static uint8_t stuck_out2(uint16_t port){
 uint8_t value=inb(port);
 return port==0x61?(uint8_t)(value&~0x20u):value;
}
#define inb(port) stuck_out2(port)
#include "../../kernel/smp.c"
