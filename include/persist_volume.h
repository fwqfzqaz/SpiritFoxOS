#ifndef SF_PERSIST_VOLUME_H
#define SF_PERSIST_VOLUME_H
#include "fs_driver.h"
/* 解析整盘 GPT 上的数据卷位置：优先 Linux 文件系统数据分区（ext2 /persist）；
 * 没有 GPT 的 legacy 镜像返回调用方给定的固定双卷偏移。GPT 存在但缺少数据
 * 分区时返回 SF_NOT_FOUND，损坏的 GPT 原样返回解析错误，不静默回退。 */
int sf_persist_volume_bounds(const SfFsDev *disk, uint64_t legacy_base,
                             uint64_t legacy_sectors, uint64_t *base,
                             uint64_t *sectors);
/* Root 的候选校验只能读取选定卷内的相对扇区，不转交写入或刷盘回调。 */
int sf_persist_volume_read_view(SfFsDev *out, const SfFsDev *disk,
                               uint64_t legacy_base, uint64_t legacy_sectors);
#endif
