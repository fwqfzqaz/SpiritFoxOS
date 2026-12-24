#ifndef SF_FS_LAYOUT_H
#define SF_FS_LAYOUT_H
#include "fs_driver.h"
/* 整盘布局：单块块设备切成两个等长 FAT32 卷。
 *
 *   [0, SF_FS_VOLUME_SECTORS)              /disk    系统与只读资源
 *   [SF_FS_VOLUME_SECTORS, 2*...)          /persist 持久化状态
 *
 * 卷大小取 64 MiB：512 字节簇下约 12.8 万个簇，满足 FAT32 的簇数下限，
 * 也能被其它系统直接识别。两份卷彼此独立，互不共享扇区。 */
#ifndef SF_FS_VOLUME_SECTORS
#define SF_FS_VOLUME_SECTORS 131072ull
#endif
#define SF_FS_VOLUME_BYTES (SF_FS_VOLUME_SECTORS*512ull)
#ifndef SF_FS_DISK_SECTORS
#define SF_FS_DISK_SECTORS (SF_FS_VOLUME_SECTORS*2ull)
#endif
#define SF_FS_DISK_BYTES (SF_FS_DISK_SECTORS*512ull)
/* 第二个卷（持久化卷）在整盘中的起始扇区。测试可在包含前覆盖。 */
#ifndef SF_FS_PERSIST_LBA
#define SF_FS_PERSIST_LBA SF_FS_VOLUME_SECTORS
#endif
/* 选择结果：GPT 存在第二个基本数据分区时，按策略把它作为 ext2 持久卷；
 * legacy 镜像没有分区表，继续使用上面的固定偏移与 FAT32。 */
#define SF_LAYOUT_PERSIST_EXT2 (1u<<0)
typedef struct {
 uint64_t system_base,system_sectors,persist_base,persist_sectors;
 unsigned flags,using_gpt;
} SfVolumeLayout;
/* 解析整盘视图并给出两个卷的区域。没有 GPT 时返回 legacy 固定布局（0），
 * GPT 损坏返回对应错误；GPT 存在但没有基本数据分区返回 SF_NOT_FOUND。
 * 只有第二个分区存在时才置 SF_LAYOUT_PERSIST_EXT2；否则持久卷回退到
 * legacy 偏移且保持 FAT32 语义。 */
int sf_layout_select(const SfFsDev*disk,SfVolumeLayout*out);
#endif
