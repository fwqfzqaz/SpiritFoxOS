#ifndef SF_POINTER_INPUT_H
#define SF_POINTER_INPUT_H

void sf_pointer_reset(void);
long sf_pointer_read(void);
/* PS/2 键盘：启用 IRQ1 并按原始 set-1 扫描码读取（SF_EVENT_OVERFLOW 表示溢出）。 */
void sf_keyboard_enable(void);
long sf_keyboard_read(void);

#endif
