#ifndef SF_POINTER_EVENT_H
#define SF_POINTER_EVENT_H

/* SYS_POINTER_EVENT: 0 reads an event, 1 clears pending events and returns geometry. */
#define SF_POINTER_USB_EVENT (1u << 24)

/* SYS_AUX_IO exposes only the i8042 port pair and the AUX/keyboard IRQ gates. */
enum {
 SF_AUX_READ_STATUS,
 SF_AUX_READ_DATA,
 SF_AUX_WRITE_COMMAND,
 SF_AUX_WRITE_DATA,
 SF_AUX_ENABLE_IRQ,
 SF_AUX_ENABLE_KEY_IRQ,
 SF_AUX_READ_KEY,
};

#endif
