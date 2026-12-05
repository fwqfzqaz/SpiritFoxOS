#ifndef SF_USB_INPUT_H
#define SF_USB_INPUT_H

#include "console_event.h"
#include "pointer_event.h"
#include <stdint.h>

enum { SF_XHCI_MMIO_BYTES = 16 * 1024, SF_USB_INPUT_BATCH = 32, SF_USB_INPUT_REPORTS = 0x5542 };

void sf_usb_input_bind(uint32_t endpoint,uint32_t pid);
long sf_usb_keyboard_next(void);
long sf_usb_pointer_next(void);
void sf_usb_pointer_clear(void);

#endif
