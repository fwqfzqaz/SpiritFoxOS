#ifndef SF_FAT32_H
#define SF_FAT32_H
#include "fs_driver.h"
/* FAT32 驱动：8.3 短名 + ASCII 长文件名（LFN）。
 * 目录项被删除后立即复用；rename 为先建后删，不是原子操作。 */
extern const SfFsOps sf_fat32_ops;
/* 供宿主测试与工具复用的一组纯几何参数。 */
typedef struct {
 uint32_t reserved_sectors,fat_sectors,total_sectors,cluster_count,root_cluster,first_data_sector,serial;
 uint8_t sectors_per_cluster;
} SfFat32Geometry;
int sf_fat32_geometry(uint64_t sectors,SfFat32Geometry*out);
#endif
