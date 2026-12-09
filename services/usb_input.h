#ifndef SF_USB_INPUT_H
#define SF_USB_INPUT_H

#include <stdint.h>

/* Private capability IPC. Records are bytes for keys, or tagged mouse reports. */
enum { SF_USB_INPUT_BATCH = 32, SF_USB_INPUT_REPORTS = 0x5542 };

void sf_usb_input_bind(uint32_t endpoint,uint32_t pid);
long sf_usb_keyboard_next(void);
long sf_usb_pointer_next(void);
void sf_usb_pointer_clear(void);

#endif
