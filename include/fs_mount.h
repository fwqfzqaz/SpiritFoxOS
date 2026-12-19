#ifndef SF_FS_MOUNT_H
#define SF_FS_MOUNT_H
#include "fs_driver.h"
/* 挂载表：把多个卷挂进同一条路径命名空间。
 *
 * sf-fs 持有唯一一份挂载表；路径解析按最长前缀匹配选出卷，再把挂载点内的
 * 相对路径交给该卷的驱动。驱动永远看不到挂载点，也看不到其它卷。
 * 跨挂载 rename 无法在一个卷内提交，返回 SF_EXDEV。 */
#define SF_MOUNT_FLAG_READ_ONLY (1u<<0)
#define SF_MOUNT_FLAG_NOEXEC (1u<<1)
#define SF_MOUNT_FLAG_OVERLAY (1u<<2)

typedef struct {
 char point[SF_FS_PATH_MAX]; /* 挂载点，绝对路径，不含结尾 '/' */
 uint32_t mount_id;
 uint32_t flags;             /* SF_MOUNT_FLAG_* */
 SfFsVolume volume;
} SfMount;

typedef struct {
 SfMount mounts[SF_FS_MOUNT_MAX];
 unsigned count;
 uint32_t next_id;
} SfMountTable;

void sf_mount_table_init(SfMountTable*);
/* 挂载一个卷。point 必须是绝对路径且尚未占用；opts/pool 语义同 sf_fs_mount。
 * 失败时挂载表保持不变（卷状态已回滚）。 */
int sf_mount_attach(SfMountTable*,const char*point,const char*driver,SfFsDev*,const SfFsMountOptions*,SfFsPool*,unsigned*format);
int sf_mount_detach(SfMountTable*,const char*point);
/* 最长前缀解析：成功时 *mount 指向命中的卷，relative 得到挂载点内的路径
 * （挂载点自身返回 "/"）。没有命中返回 SF_NOT_FOUND。 */
int sf_mount_resolve(const SfMountTable*,const char*path,const SfMount**mount,char*relative,size_t capacity);
/* 绝对路径上的统一入口：内部完成解析后转调 sf_fs_*。 */
int sf_mount_statfs(SfMountTable*,const char*path,SfFsStatFs*);
int sf_mount_getattr(SfMountTable*,const char*path,SfFsAttr*);
int sf_mount_setattr(SfMountTable*,const char*path,const SfFsAttr*);
int sf_mount_stat(SfMountTable*,const char*path,SfFsStat*);
int sf_mount_readdir(SfMountTable*,const char*path,uint64_t,char*,size_t,unsigned*);
long sf_mount_read(SfMountTable*,const char*path,uint64_t,void*,size_t);
long sf_mount_write(SfMountTable*,const char*path,uint64_t,const void*,size_t);
int sf_mount_truncate(SfMountTable*,const char*path,uint64_t);
int sf_mount_create(SfMountTable*,const char*path,int);
int sf_mount_unlink(SfMountTable*,const char*path);
int sf_mount_rmdir(SfMountTable*,const char*path);
int sf_mount_rename(SfMountTable*,const char*from,const char*to,unsigned flags);
int sf_mount_fsync(SfMountTable*,const char*path);
/* 挂载点整卷刷新（卸载前或关机前使用）。 */
int sf_mount_flush(SfMountTable*,const char*point);
#endif
