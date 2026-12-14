#ifndef SURFACE_H
#define SURFACE_H
#include "sf.h"
/* 客户端 surface 契约：应用创建像素 SHM 并向 Root 发 OP_SURFACE_ATTACH，
 * Root 校验后把 SHM 代授给 sf-wm；wm 只读映射、按 damage 区域合成到窗口。
 * 内核不解析像素。本头文件与 services/surface.c 只含纯函数，无 libc，
 * 宿主测试直接链接。 */
#define SF_SURFACE_VERSION 1u
#define SF_SURFACE_ARGB8888 1u
#define SF_SURFACE_RECTS 4u

/* ATTACH 请求：shm_id 为调用者拥有的双缓冲像素槽；stride 必须等于 width*4。 */
typedef struct {
 uint32_t size,version;
 uint32_t shm_id;
 uint16_t width,height;
 uint16_t stride;
 uint16_t format;
 uint16_t buffers;
 uint16_t reserved0;
 uint32_t flags;
 uint32_t reserved;
} SfSurfaceInfo;
_Static_assert(sizeof(SfSurfaceInfo)==32,"surface info ABI");

/* ATTACH 回复：Root 分配输入环并返回其 SHM 槽；应用只读映射。 */
typedef struct {
 uint32_t size,version;
 uint32_t surface_id;
 uint32_t input_shm_id;
 uint32_t input_bytes;
 uint32_t reserved;
} SfSurfaceReply;
_Static_assert(sizeof(SfSurfaceReply)==24,"surface reply ABI");

typedef struct { uint16_t x,y,w,h; } SfSurfaceRect;

/* PRESENT：buffer 为 0/1；rects 为相对 surface 的 damage 区域。 */
typedef struct {
 uint32_t size,version;
 uint32_t buffer;
 uint32_t seq;
 uint16_t rect_count;
 uint16_t reserved;
 SfSurfaceRect rects[SF_SURFACE_RECTS];
} SfSurfacePresent;
_Static_assert(sizeof(SfSurfacePresent)==52,"surface present ABI");

/* 双缓冲像素字节数；超过 SF_SHM_SLOT_BYTES 或溢出返回 0。 */
uint32_t sf_surface_bytes(uint16_t width,uint16_t height,uint16_t buffers);
/* 校验 ATTACH 字段与 SHM 容量：SF_OK / SF_BAD_FORMAT / SF_VERSION_REJECTED / SF_NO_SPACE。 */
int sf_surface_validate(const SfSurfaceInfo*,uint32_t shm_bytes);
/* 校验 PRESENT 头字段：SF_OK / SF_BAD_FORMAT / SF_VERSION_REJECTED。 */
int sf_surface_present_validate(const SfSurfacePresent*);
/* 把 rect 裁剪到 width×height；完全越界返回 0 且不修改 rect。 */
int sf_surface_clip(SfSurfaceRect*,uint32_t width,uint32_t height);
/* 计算 source 在 dest 内的等比居中矩形（letterbox）；参数非法返回 0。 */
int sf_surface_fit(uint32_t dest_width,uint32_t dest_height,
                   uint32_t source_width,uint32_t source_height,SfSurfaceRect*out);
/* 最近邻采样：目标像素 (x,y) 在 fit 矩形内时输出源坐标；越界返回 0。 */
int sf_surface_sample(const SfSurfaceRect*fit,uint32_t source_width,uint32_t source_height,
                      uint32_t x,uint32_t y,uint32_t*out_x,uint32_t*out_y);
#endif
