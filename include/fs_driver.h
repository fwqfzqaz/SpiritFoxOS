#ifndef SF_FS_DRIVER_H
#define SF_FS_DRIVER_H
#include "sf.h"
/* 通用文件系统驱动接口。
 *
 * 磁盘格式与上层（命名空间、持久化存储、块设备）彻底解耦：上层只看到
 * SfFsVolume + SfFsOps，不出现任何 BPB/FAT/inode 细节。新增一种磁盘格式
 * 只需实现一份 SfFsOps 并注册；调用方通过格式名或自动探测选择驱动。
 *
 * 路径约定：所有路径以 '/' 开头、按卷内绝对路径解析，禁止 "."/".."；
 * 组件为可打印 ASCII。驱动内部如何映射到目录项由驱动自行决定。 */
#define SF_FS_FORMAT_AUTO 0
#define SF_FS_FORMAT_FAT32 4
/* 单次目录项名称上限（不含结尾 0）。 */
#define SF_FS_NAME_MAX 40
#define SF_FS_PATH_MAX 96
/* 驱动运行状态内联在卷对象里，避免上层依赖堆分配器。 */
#define SF_FS_VOLUME_STATE 4096
/* stat 类型。 */
#define SF_FS_KIND_FILE 1u
#define SF_FS_KIND_DIR 2u

typedef int (*SfFsReadSector)(void*,uint64_t,uint8_t[512]);
typedef int (*SfFsWriteSector)(void*,uint64_t,const uint8_t[512]);
typedef int (*SfFsFlushDev)(void*);

/* 卷所在的块设备视图：驱动只见卷内相对扇区号，基址换算由调用方完成。 */
typedef struct {
 SfFsReadSector read; SfFsWriteSector write; SfFsFlushDev flush; void*context;
 uint64_t sectors;   /* 卷长度，单位 512 字节扇区 */
} SfFsDev;

typedef struct { uint64_t bytes; uint32_t kind,reserved; } SfFsStat;

typedef struct SfFsVolume SfFsVolume;
typedef struct {
 const char*name;      /* 稳定格式名，例如 "fat32" */
 unsigned id;          /* SF_FS_FORMAT_* */
 int (*probe)(SfFsDev*);
 int (*mount)(SfFsVolume*,SfFsDev*,int writable);
 int (*format)(SfFsVolume*,SfFsDev*);
 int (*stat)(SfFsVolume*,const char*,SfFsStat*);
 /* index 为 0 起的目录项序号；返回名称（NUL 结尾）与类型，越界返回 SF_NOT_FOUND。 */
 int (*readdir)(SfFsVolume*,const char*,unsigned,char*,size_t,unsigned*);
 long (*read)(SfFsVolume*,const char*,uint64_t,void*,size_t);
 long (*write)(SfFsVolume*,const char*,uint64_t,const void*,size_t);
 int (*truncate)(SfFsVolume*,const char*,uint64_t);
 int (*create)(SfFsVolume*,const char*,int directory);
 int (*unlink)(SfFsVolume*,const char*);
 int (*rmdir)(SfFsVolume*,const char*);
 /* 目标已存在时由驱动决定覆盖；FAT 语义下为先删后建，非原子。 */
 int (*rename)(SfFsVolume*,const char*,const char*);
 int (*flush)(SfFsVolume*);
} SfFsOps;

struct SfFsVolume {
 const SfFsOps*ops;
 SfFsDev dev;
 uint64_t bytes;
 uint8_t volume_id[16];
 unsigned mounted,writable;
 /* 驱动私有状态。ops 把它视为不透明内存，上层不得访问。 */
 union { uint64_t align; uint8_t bytes[SF_FS_VOLUME_STATE]; } state;
};

/* 驱动注册：内置驱动在首次使用时挂载；sf_fs_driver_register 供新格式追加。
 * 返回 0 表示成功，重复注册同名驱动视为成功（幂等）。 */
int sf_fs_driver_register(const SfFsOps*);
const SfFsOps*sf_fs_driver_find(const char*);
const SfFsOps*sf_fs_driver_at(unsigned);
unsigned sf_fs_driver_count(void);
/* 自动探测：依次调用已注册驱动的 probe，成功时返回其格式 id。 */
int sf_fs_probe(SfFsDev*,unsigned*format);
/* name 为 0 或空串时自动探测。writable 为 0 时驱动拒绝所有写操作。 */
int sf_fs_mount(SfFsVolume*,const char*name,SfFsDev*,int writable,unsigned*format);
int sf_fs_format(SfFsVolume*,const char*name,SfFsDev*);
/* 便捷封装：全部转调当前卷的 vtable，便于上层只依赖卷对象。 */
int sf_fs_stat(SfFsVolume*,const char*,SfFsStat*);
int sf_fs_readdir(SfFsVolume*,const char*,unsigned,char*,size_t,unsigned*);
long sf_fs_read(SfFsVolume*,const char*,uint64_t,void*,size_t);
long sf_fs_write(SfFsVolume*,const char*,uint64_t,const void*,size_t);
int sf_fs_truncate(SfFsVolume*,const char*,uint64_t);
int sf_fs_create(SfFsVolume*,const char*,int);
int sf_fs_unlink(SfFsVolume*,const char*);
int sf_fs_rmdir(SfFsVolume*,const char*);
int sf_fs_rename(SfFsVolume*,const char*,const char*);
int sf_fs_flush(SfFsVolume*);
#endif
