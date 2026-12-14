#ifndef SF_USB_INPUT_H
#define SF_USB_INPUT_H

#include <stdint.h>
#include "input_event.h"

/* Private capability IPC. Records are bytes for keys, or tagged reports.
 * 结构化键盘事件：bit25 标记，bit24=按下，bit8..15=ASCII，bit0..7=HID usage。 */
#define SF_USB_KEY_EVENT (1u << 25)
enum { SF_USB_INPUT_BATCH = 32, SF_USB_INPUT_REPORTS = 0x5542 };

void sf_usb_input_bind(uint32_t endpoint,uint32_t pid);
long sf_usb_keyboard_next(void);
long sf_usb_pointer_next(void);
void sf_usb_pointer_clear(void);
/* 取出一条结构化键盘事件；空返回 SF_WOULD_BLOCK，溢出返回 SF_EVENT_OVERFLOW。 */
int sf_usb_event_next(SfInputEvent *out);

#endif
