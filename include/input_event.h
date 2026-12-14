#ifndef INPUT_EVENT_H
#define INPUT_EVENT_H
#include "sf.h"
/* 结构化输入事件：规范键码使用 USB HID usage；PS/2 set-1 与串口 ASCII 由
 * sf-init 转换为事件。输入环是 4 KiB 单生产者/单消费者共享内存：Root 保持
 * 读写并授予前台应用只读映射，应用主线程轮询。head/tail 为单调递增总数。 */
#define SF_INPUT_VERSION 1u
#define SF_INPUT_RING_BYTES 4096u
#define SF_INPUT_RING_MAGIC 0x53464952u /* "SFIR" */
enum { SF_INPUT_EVENT_KEY_DOWN=1, SF_INPUT_EVENT_KEY_UP=2, SF_INPUT_EVENT_TEXT=3, SF_INPUT_EVENT_POINTER=4 };
enum { SF_INPUT_MOD_CTRL=1u, SF_INPUT_MOD_SHIFT=2u, SF_INPUT_MOD_ALT=4u, SF_INPUT_MOD_GUI=8u };

typedef struct {
 uint32_t size,version;
 uint16_t type;      /* SF_INPUT_* */
 uint16_t code;      /* HID usage；TEXT 时为 ASCII 字节 */
 uint16_t mods;      /* SF_INPUT_MOD_* 位集 */
 uint16_t reserved0;
 uint32_t value;     /* POINTER 时为 x|y<<16，其余为 0 */
 uint32_t reserved1;
} SfInputEvent;
_Static_assert(sizeof(SfInputEvent)==24,"input event ABI");

typedef struct {
 uint32_t head,tail,dropped,capacity; /* 产出总数 / 消费总数 / 丢弃数 / 槽数 */
 uint32_t reserved[4];
 SfInputEvent events[SF_SURFACE_QUEUE];
} SfInputRing;
_Static_assert(sizeof(SfInputRing)<=SF_INPUT_RING_BYTES,"input ring fits one page");

/* PS/2 set-1 字节流解码器：保存 0xE0 前缀、Pause 吞字节计数与修饰键状态。
 * 与硬件无关，可在宿主测试中逐字节重放。 */
typedef struct {
 uint16_t mods;
 uint8_t extended;
 uint8_t skip;
} SfInputPs2State;

void sf_input_ring_init(SfInputRing*,uint32_t capacity);
uint32_t sf_input_pending(const SfInputRing*);
/* 写入一条事件；环满返回 SF_NO_SPACE 且不修改环（由 Root 累加 dropped）。 */
int sf_input_push(SfInputRing*,const SfInputEvent*);
/* 取出最旧事件；环空返回 SF_WOULD_BLOCK。仅拥有读写映射的 Root 使用。 */
int sf_input_pop(SfInputRing*,SfInputEvent*);
/* 只读消费者：cursor 由调用方保存，不修改共享环；环空返回 SF_WOULD_BLOCK。 */
int sf_input_take(const SfInputRing*,uint32_t*cursor,SfInputEvent*out);
/* PS/2 set-1 → HID usage。base 为去掉 0x80 release 位后的扫描码，
 * extended 表示前面有 0xE0 前缀；无映射返回 0。 */
uint16_t sf_input_hid_from_ps2(uint8_t base,unsigned extended);
/* HID usage → SF_INPUT_MOD_* 位；非修饰键返回 0。 */
uint16_t sf_input_mod_from_hid(uint16_t code);
void sf_input_ps2_init(SfInputPs2State*);
/* 送入一个扫描码字节；产生事件返回 1，仅消费前缀/噪声返回 0，参数非法返回 SF_INVALID。 */
int sf_input_ps2_byte(SfInputPs2State*,uint8_t byte,SfInputEvent*out);
void sf_input_key_event(SfInputEvent*,uint16_t type,uint16_t code,uint16_t mods);
void sf_input_text_event(SfInputEvent*,uint16_t ascii);
#endif
