#ifndef SF_FS_LAYOUT_H
#define SF_FS_LAYOUT_H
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
#endif
