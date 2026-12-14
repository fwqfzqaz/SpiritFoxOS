/* DG_* 平台层：把 doomgeneric 的屏幕、输入与时钟接到 SpiritFoxOS。
 * 屏幕：320×200 ARGB（DOOMGENERIC_RESX/Y），经双缓冲 SHM 与 present 能力提交；
 * 输入：Root 持有的只读输入环，HID usage 映射到 DOOM 键码；
 * 时间：SYS_CLOCK_GET 单调纳秒换算毫秒，35 Hz 由引擎自行累积。 */
#include "port.h"
#include "doomgeneric.h"
#include "doomkeys.h"
#include "i_system.h"
#include <stdio.h>
#include <string.h>

extern uint32_t sf_doom_manager, sf_doom_reply;

static uint32_t surface_shm;
static uint32_t *surface_pixels;
static uint32_t present_cap;
static uint32_t present_seq;
static SfInputRing *input_ring;
static uint32_t input_cursor;
static int pending_release;
static unsigned char pending_key;
static unsigned long presents;
static uint64_t key_times_ns[8];
static unsigned key_pending;
static unsigned key_logs;

static unsigned char key_from_hid(uint16_t code)
{
    if (code >= 0x04 && code <= 0x1d) return (unsigned char)('a' + (code - 0x04));
    if (code >= 0x1e && code <= 0x27) return (unsigned char)('1' + (code - 0x1e));
    if (code >= 0x3a && code <= 0x45) return (unsigned char)(KEY_F1 + (code - 0x3a));
    switch (code) {
    case 0x28: return KEY_ENTER;
    case 0x29: return KEY_ESCAPE;
    case 0x2a: return KEY_BACKSPACE;
    case 0x2b: return KEY_TAB;
    case 0x2c: return ' ';
    case 0x2d: return KEY_MINUS;
    case 0x2e: return KEY_EQUALS;
    case 0x2f: return '[';
    case 0x30: return ']';
    case 0x31: return '\\';
    case 0x32: return '#';
    case 0x33: return ';';
    case 0x34: return '\'';
    case 0x35: return '`';
    case 0x36: return ',';
    case 0x37: return '.';
    case 0x38: return '/';
    case 0x39: return KEY_CAPSLOCK;
    case 0x49: return KEY_INS;
    case 0x4a: return KEY_HOME;
    case 0x4b: return KEY_PGUP;
    case 0x4c: return KEY_DEL;
    case 0x4d: return KEY_END;
    case 0x4e: return KEY_PGDN;
    case 0x4f: return KEY_RIGHTARROW;
    case 0x50: return KEY_LEFTARROW;
    case 0x51: return KEY_DOWNARROW;
    case 0x52: return KEY_UPARROW;
    case 0xe0: case 0xe4: return KEY_RCTRL;
    case 0xe1: case 0xe5: return KEY_RSHIFT;
    case 0xe2: case 0xe6: return KEY_RALT;
    default: return 0;
    }
}

void DG_Init(void)
{
    uint64_t bytes = (uint64_t)DOOMGENERIC_RESX * DOOMGENERIC_RESY * 4u * SF_SURFACE_BUFFERS;
    long shm = sf_shm_create(bytes);
    if (shm < 0) I_Error("surface shm create failed (%i)", (int)shm);
    long base = sf_shm_map((uint32_t)shm);
    if (base < 0) I_Error("surface shm map failed (%i)", (int)base);
    surface_shm = (uint32_t)shm;
    surface_pixels = (uint32_t *)base;
    memset(surface_pixels, 0, (size_t)bytes);

    SfMessage message;
    sf_message(&message, OP_SURFACE_ATTACH, 1);
    SfSurfaceInfo info = {
        sizeof(info), SF_SURFACE_VERSION, (uint32_t)shm,
        DOOMGENERIC_RESX, DOOMGENERIC_RESY,
        (uint16_t)(DOOMGENERIC_RESX * 4u), SF_SURFACE_ARGB8888,
        SF_SURFACE_BUFFERS, 0, 0, 0
    };
    message.length = sizeof(info);
    memcpy(message.data, &info, sizeof(info));
    if (sf_send(sf_doom_manager, &message)) I_Error("surface attach send failed");
    long from = sf_recv(sf_doom_reply, &message, sf_deadline(3000));
    if (from < 0) I_Error("surface attach reply failed (%i)", (int)from);
    if (message.status) I_Error("surface attach denied (%i)", (int)message.status);
    if (message.length < sizeof(SfSurfaceReply)) I_Error("surface attach reply too short");
    SfSurfaceReply reply;
    memcpy(&reply, message.data, sizeof(reply));
    present_cap = (uint32_t)message.handle;
    if (!present_cap) I_Error("surface present capability missing");
    long ring = sf_shm_map(reply.input_shm_id);
    if (ring < 0) I_Error("input ring map failed (%i)", (int)ring);
    input_ring = (SfInputRing *)ring;

    char text[96];
    snprintf(text, sizeof(text), "DOOM: surface %ux%u present cap=%u\n",
             DOOMGENERIC_RESX, DOOMGENERIC_RESY, present_cap);
    sf_log(text);
}

void DG_DrawFrame(void)
{
    if (!surface_pixels || !DG_ScreenBuffer) return;
    memcpy(surface_pixels, DG_ScreenBuffer, (size_t)DOOMGENERIC_RESX * DOOMGENERIC_RESY * 4u);
    SfMessage message;
    sf_message(&message, OP_SURFACE_PRESENT, ++present_seq);
    SfSurfacePresent present;
    memset(&present, 0, sizeof(present));
    present.size = sizeof(present);
    present.version = SF_SURFACE_VERSION;
    present.buffer = 0;
    present.seq = present_seq;
    present.rect_count = 1;
    present.rects[0] = (SfSurfaceRect){0, 0, DOOMGENERIC_RESX, DOOMGENERIC_RESY};
    message.length = sizeof(present);
    memcpy(message.data, &present, sizeof(present));
    if (!sf_send(present_cap, &message)) presents++;
    /* 输入到下一帧提交的端到端延迟；同一帧内合并的按键各自保留一个样本。 */
    while (key_pending && key_logs < 32) {
        fprintf(stderr, "input latency us=%i\n",
                (int)((sf_doom_now_ns() - key_times_ns[0]) / 1000u));
        for (unsigned i = 1; i < key_pending; i++) key_times_ns[i - 1] = key_times_ns[i];
        key_pending--;
        key_logs++;
    }
}

void DG_SleepMs(uint32_t ms)
{
    uint64_t until = sf_deadline(ms);
    while (sf_ticks() * 10000000ull < until) sf_yield();
}

uint32_t DG_GetTicksMs(void)
{
    SfClockTime clock;
    if (sf_sys(SYS_CLOCK_GET, SF_CLOCK_MONOTONIC, (uint64_t)&clock, 0))
        return (uint32_t)(sf_ticks() * 10u);
    return (uint32_t)(clock.seconds * 1000u + clock.nanoseconds / 1000000u);
}

int DG_GetKey(int *pressed, unsigned char *key)
{
    if (pending_release) {
        pending_release = 0;
        *pressed = 0;
        *key = pending_key;
        return 1;
    }
    if (!input_ring) return 0;
    SfInputEvent event;
    for (;;) {
        if (sf_input_take(input_ring, &input_cursor, &event) != SF_OK) return 0;
        if (event.type == SF_INPUT_EVENT_KEY_DOWN) {
            unsigned char code = key_from_hid(event.code);
            if (!code) continue;
            if (key_pending < 8) key_times_ns[key_pending++] = sf_doom_now_ns();
            *pressed = 1;
            *key = code;
            return 1;
        }
        if (event.type == SF_INPUT_EVENT_KEY_UP) {
            unsigned char code = key_from_hid(event.code);
            if (!code) continue;
            *pressed = 0;
            *key = code;
            return 1;
        }
        if (event.type == SF_INPUT_EVENT_TEXT) {
            unsigned char code = (unsigned char)event.code;
            if (code == '\r' || code == '\n') code = KEY_ENTER;
            pending_key = code;
            pending_release = 1;
            *pressed = 1;
            *key = code;
            return 1;
        }
    }
}

void DG_SetWindowTitle(const char *title)
{
    (void)title;
}

/* 单调纳秒；内核时钟按 10 ms tick 量化，用于 WAD/输入延迟统计。 */
uint64_t sf_doom_now_ns(void)
{
    SfClockTime clock;
    if (sf_sys(SYS_CLOCK_GET, SF_CLOCK_MONOTONIC, (uint64_t)&clock, 0))
        return sf_ticks() * 10000000ull;
    return clock.seconds * 1000000000ull + clock.nanoseconds;
}

/* 应用退出会立即释放像素 SHM；给 wm 一个调度窗口读完最后一帧，避免它在
 * 已回收的映射上触发页错误。只在 surface 已建立时等待。 */
void sf_doom_surface_quiesce(void)
{
    if (!surface_pixels) return;
    if (sf_wad_bytes)
        fprintf(stderr, "wad kib=%i read_us=%i reads=%i\n", (int)(sf_wad_bytes / 1024u),
                (int)sf_wad_us, (int)sf_wad_reads);
    uint64_t until = sf_deadline(250);
    while (sf_ticks() * 10000000ull < until) sf_yield();
}
