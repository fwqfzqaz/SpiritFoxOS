#ifndef SF_CONSOLE_EVENT_H
#define SF_CONSOLE_EVENT_H

/* A console event is a UART byte or a keyboard event. Keyboard events carry
 * modifiers in byte 0 and six usage bytes in bytes 1–6. The device slot is
 * above the report bytes. An empty report also clears a detached slot. */
#define SF_CONSOLE_KEYBOARD_SLOTS 2u
#define SF_CONSOLE_KEYBOARD_SLOT_SHIFT 56u
#define SF_CONSOLE_KEYBOARD_EVENT (1ull << 57)

#endif
