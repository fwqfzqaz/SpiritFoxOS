#ifndef SF_EXT2_H
#define SF_EXT2_H
#include "fs_driver.h"
/* ext2 rev0/rev1 驱动：4 KiB 块、256 字节 inode 的镜像由
 * tools/package/mkext2.py 生成；不支持日志、extent、64bit、meta_bg。
 * 可写子集覆盖 create/link/unlink/rmdir/rename（两阶段意图 + 挂载回放）、
 * write/truncate 与 setattr 的 mode/uid/gid；权限/uid/gid 直接取自 inode。 */
extern const SfFsOps sf_ext2_ops;
#endif
