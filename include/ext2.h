#ifndef SF_EXT2_H
#define SF_EXT2_H
#include "fs_driver.h"
/* ext2 rev0/rev1 只读驱动：4 KiB 块、256 字节 inode 的镜像由
 * tools/package/mkext2.py 生成；不支持日志、extent、64bit、meta_bg。
 * 所有写入口返回 SF_READ_ONLY，权限/uid/gid 直接取自 inode。 */
extern const SfFsOps sf_ext2_ops;
#endif
