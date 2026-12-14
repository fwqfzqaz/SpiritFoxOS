#ifndef SF_DOOM_PORT_H
#define SF_DOOM_PORT_H
/* DOOM 移植层的共享声明：文件访问、标准流、平台时钟。
 * 引擎本身保持在 third_party/doom 下，仅本目录的这几个文件负责与
 * SpiritFoxOS 的 surface/输入环/文件 RPC 对接。 */
#include <stdint.h>
#include <stddef.h>
#include "sf.h"
#include "libsf.h"
#include "sf_file.h"
#include "surface.h"
#include "input_event.h"

/* main.c 在进入引擎前初始化；root 句柄来自 BootArgs.root_cap。 */
int sf_doom_files_init(uint32_t manager, uint32_t reply, uint32_t root_cap, uint32_t pid);
int64_t sf_doom_file_open(const char *path, uint32_t mode);
int64_t sf_doom_file_pread(uint64_t handle, void *buffer, size_t bytes, uint64_t offset);
int64_t sf_doom_file_stat(uint64_t handle, SfFileStat *info);
int64_t sf_doom_file_close(uint64_t handle);

/* 退出前等待 wm 处理完最后一帧：像素 SHM 随 owner 退出被内核回收，
 * 若 wm 仍在读取上一帧会在其地址空间触发页错误。 */
void sf_doom_surface_quiesce(void);
uint64_t sf_doom_now_ns(void);

/* WAD 读取统计：退出时输出 KiB 与微秒，供吞吐验收。 */
extern uint64_t sf_wad_bytes, sf_wad_us, sf_wad_reads;

extern uint32_t sf_doom_pid;

#endif
