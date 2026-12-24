#ifndef SF_FS_DRIVER_H
#define SF_FS_DRIVER_H
#include "sf.h"
/* 通用文件系统驱动接口（VFS v2）。
 *
 * 磁盘格式与上层（命名空间、持久化存储、块设备）彻底解耦：上层只看到
 * SfFsVolume + SfFsOps，不出现任何 BPB/FAT/inode 细节。新增一种磁盘格式
 * 只需实现一份 SfFsOps 并注册；调用方通过格式名或自动探测选择驱动。
 *
 * VFS v2 的上限按生产级天花板定义：64 位偏移与目录游标、4 KiB 路径、
 * 255 字节名称、64 个已注册驱动、8 个同时挂载点。驱动私有状态不再内联在
 * 卷对象里：驱动声明 state_size，由挂载器从调用方提供的内存池按卷分配。
 *
 * 路径约定：所有路径以 '/' 开头、按卷内绝对路径解析，禁止 "."/".."；
 * 组件为可打印 ASCII。驱动内部如何映射到目录项由驱动自行决定。 */
#define SF_FS_FORMAT_AUTO 0
#define SF_FS_FORMAT_EXT2 2
#define SF_FS_FORMAT_FAT32 4
/* 上限：单组件名称（不含结尾 0）与整条卷内路径（含结尾 0）。 */
#define SF_FS_NAME_MAX 255
#define SF_FS_PATH_MAX 4096
/* 框架上限：已注册驱动数与同时挂载的卷数。 */
#define SF_FS_DRIVER_MAX 64
#define SF_FS_MOUNT_MAX 8
/* stat 类型。 */
#define SF_FS_KIND_FILE 1u
#define SF_FS_KIND_DIR 2u
/* getattr().flags。 */
#define SF_FS_ATTR_READ_ONLY (1u<<0)
/* statfs().flags：驱动无法给出可用空间时置位，free_bytes 无意义。 */
#define SF_FS_STATFS_FREE_UNKNOWN (1u<<0)
/* 挂载标志与选项。writable 为 0 时驱动拒绝所有写操作；flags 必须只包含
 * 本段定义的值。 */
#define SF_FS_MNT_READ_ONLY (1u<<0)
#define SF_FS_MNT_NOEXEC (1u<<1)
#define SF_FS_MNT_OVERLAY (1u<<2)
typedef struct { int writable; uint32_t flags; } SfFsMountOptions;
/* rename 语义标志。驱动不支持时必须拒绝，不能静默降级为覆盖。 */
#define SF_FS_RENAME_NOREPLACE (1u<<0)
#define SF_FS_RENAME_EXCHANGE (1u<<1)
/* 驱动能力位：上层按能力决定语义，而不是按格式名分支。 */
#define SF_FS_CAP_ATOMIC_RENAME (1u<<0)
#define SF_FS_CAP_POSIX_MODE (1u<<1)
#define SF_FS_CAP_SYMLINK (1u<<2)
#define SF_FS_CAP_HARDLINK (1u<<3)
#define SF_FS_CAP_JOURNAL (1u<<4)
#define SF_FS_CAP_SPARSE (1u<<5)
#define SF_FS_CAP_READ_ONLY (1u<<6)
#define SF_FS_CAP_DIR_INDEX (1u<<7)

typedef int (*SfFsReadSector)(void*,uint64_t,uint8_t[512]);
typedef int (*SfFsWriteSector)(void*,uint64_t,const uint8_t[512]);
typedef int (*SfFsFlushDev)(void*);

/* 卷所在的块设备视图：驱动只见卷内相对扇区号，基址换算由 sf_fs_dev_* 完成。
 * base 是分区起始 LBA（0 表示整盘视图）；logical_bytes 为逻辑扇区大小，
 * 目前只支持 512（0 等价 512），其它值在挂载前拒绝。 */
typedef struct {
 SfFsReadSector read; SfFsWriteSector write; SfFsFlushDev flush; void*context;
 uint64_t sectors;   /* 卷长度，单位 512 字节扇区 */
 uint64_t base;      /* 卷在底层设备中的起始扇区 */
 uint32_t logical_bytes;
 /* 可选墙钟：返回 Unix 秒，0 表示未知。驱动只用它填写格式自带的时间戳，
  * 不在文件系统层猜测或维护时钟。 */
 uint64_t (*now)(void*context);
} SfFsDev;
int sf_fs_dev_ok(const SfFsDev*);
uint64_t sf_fs_dev_now(const SfFsDev*);
int sf_fs_dev_read(const SfFsDev*,uint64_t lba,uint8_t out[512]);
int sf_fs_dev_write(const SfFsDev*,uint64_t lba,const uint8_t in[512]);
int sf_fs_dev_flush(const SfFsDev*);
/* 分区视图：把整盘设备裁剪成 [base,base+sectors)，越界或重叠在建立时就拒绝。
 * 返回的视图保留底层回调，驱动只会看到 0..sectors-1。 */
int sf_fs_dev_partition(SfFsDev*out,const SfFsDev*disk,uint64_t base,uint64_t sectors);

/* 旧版 stat：容量统计只需要字节数与类型，保持 ABI 不变。 */
typedef struct { uint64_t bytes; uint32_t kind,reserved; } SfFsStat;
/* 卷级统计：total/free 按字节与对象数两个维度给出。FAT32 没有 inode 表，
 * 对象计数返回 0；无法统计可用空间时置 SF_FS_STATFS_FREE_UNKNOWN。 */
typedef struct {
 uint64_t total_bytes,free_bytes,total_objects,free_objects;
 uint32_t block_bytes,flags,reserved[2];
} SfFsStatFs;
/* 属性：size 与目录游标一律 64 位。mode 只包含九位权限；没有 POSIX 元数据
 * 的格式把 mode/uid/gid 置 0，由命名空间 sidecar 维护。时间戳为 Unix 秒，
 * 0 表示该格式不记录（FAT32）；驱动只报告 inode 里的事实。 */
typedef struct {
 uint64_t size;
 uint32_t mode,uid,gid,links,kind,flags;
 uint64_t atime,mtime,ctime;
} SfFsAttr;

typedef struct SfFsVolume SfFsVolume;
typedef struct {
 const char*name;      /* 稳定格式名，例如 "fat32" */
 unsigned id;          /* SF_FS_FORMAT_* */
 unsigned caps;        /* SF_FS_CAP_* */
 size_t state_size;    /* 每卷驱动私有状态字节数，由挂载器分配 */
 int (*probe)(SfFsDev*);
 int (*mount)(SfFsVolume*,SfFsDev*,const SfFsMountOptions*);
 int (*unmount)(SfFsVolume*);
 int (*format)(SfFsVolume*,SfFsDev*);
 int (*statfs)(SfFsVolume*,SfFsStatFs*);
 int (*getattr)(SfFsVolume*,const char*,SfFsAttr*);
 int (*setattr)(SfFsVolume*,const char*,const SfFsAttr*);
 int (*stat)(SfFsVolume*,const char*,SfFsStat*);
 /* index 为 0 起的目录项序号；返回名称（NUL 结尾）与类型，越界返回 SF_NOT_FOUND。 */
 int (*readdir)(SfFsVolume*,const char*,uint64_t,char*,size_t,unsigned*);
 long (*read)(SfFsVolume*,const char*,uint64_t,void*,size_t);
 long (*write)(SfFsVolume*,const char*,uint64_t,const void*,size_t);
 int (*truncate)(SfFsVolume*,const char*,uint64_t);
 int (*create)(SfFsVolume*,const char*,int directory);
 /* 硬链接：newpath 指向 existing 的 inode；不支持该能力时可留空。 */
 int (*link)(SfFsVolume*,const char*existing,const char*newpath);
 /* 符号链接：linkpath 指向 target 文本（允许悬空）。readlink 不跟随末尾
  * 链接，缓冲区不足时截断且不补 0，返回写入字节数。 */
 int (*symlink)(SfFsVolume*,const char*target,const char*linkpath);
 long (*readlink)(SfFsVolume*,const char*path,char*out,size_t size);
 int (*unlink)(SfFsVolume*,const char*);
 int (*rmdir)(SfFsVolume*,const char*);
 /* 目标已存在时由驱动决定覆盖；FAT 语义下为先删后建，非原子。 */
 int (*rename)(SfFsVolume*,const char*,const char*,unsigned flags);
 int (*flush)(SfFsVolume*);
 int (*fsync)(SfFsVolume*,const char*);
} SfFsOps;

/* 卷级内存池：调用方提供整块内存，挂载器按 state_size 分配驱动状态。
 * 块头内联在内存里，块表按地址升序链接，释放时与相邻空闲块合并。 */
typedef struct SfFsPoolBlock { uint32_t size,used; struct SfFsPoolBlock*next; } SfFsPoolBlock;
typedef struct { uint8_t*memory; size_t bytes; SfFsPoolBlock*head; } SfFsPool;
void sf_fs_pool_init(SfFsPool*,void*,size_t);
void*sf_fs_pool_alloc(SfFsPool*,size_t);
int sf_fs_pool_free(SfFsPool*,void*);
size_t sf_fs_pool_free_bytes(SfFsPool*);

struct SfFsVolume {
 const SfFsOps*ops;
 SfFsDev dev;
 uint64_t bytes;
 uint8_t volume_id[16];
 unsigned mounted,writable;
 /* 驱动私有状态：由挂载器从 pool 分配，ops 视为不透明内存，上层不得访问。 */
 void*state;
 size_t state_bytes;
 SfFsPool*pool;
};

/* 驱动注册：内置驱动在首次使用时挂载；sf_fs_driver_register 供新格式追加。
 * 返回 0 表示成功，重复注册同名驱动视为成功（幂等）。 */
int sf_fs_driver_register(const SfFsOps*);
const SfFsOps*sf_fs_driver_find(const char*);
const SfFsOps*sf_fs_driver_at(unsigned);
unsigned sf_fs_driver_count(void);
/* 自动探测：依次调用已注册驱动的 probe，成功时返回其格式 id。 */
int sf_fs_probe(SfFsDev*,unsigned*format);
/* name 为 0 或空串时自动探测。opts 为 0 时按 writable 挂载。state_size 非 0
 * 的驱动必须提供 pool，分配失败返回 SF_NO_SPACE。 */
int sf_fs_mount(SfFsVolume*,const char*name,SfFsDev*,const SfFsMountOptions*,SfFsPool*,unsigned*format);
int sf_fs_format(SfFsVolume*,const char*name,SfFsDev*,SfFsPool*);
/* 卸载：调用驱动的 unmount 并归还状态池内存；卷对象随后不可再用。 */
int sf_fs_unmount(SfFsVolume*);
/* 便捷封装：全部转调当前卷的 vtable，便于上层只依赖卷对象。 */
int sf_fs_statfs(SfFsVolume*,SfFsStatFs*);
int sf_fs_getattr(SfFsVolume*,const char*,SfFsAttr*);
int sf_fs_setattr(SfFsVolume*,const char*,const SfFsAttr*);
int sf_fs_stat(SfFsVolume*,const char*,SfFsStat*);
int sf_fs_readdir(SfFsVolume*,const char*,uint64_t,char*,size_t,unsigned*);
long sf_fs_read(SfFsVolume*,const char*,uint64_t,void*,size_t);
long sf_fs_write(SfFsVolume*,const char*,uint64_t,const void*,size_t);
int sf_fs_truncate(SfFsVolume*,const char*,uint64_t);
int sf_fs_create(SfFsVolume*,const char*,int);
int sf_fs_link(SfFsVolume*,const char*,const char*);
int sf_fs_symlink(SfFsVolume*,const char*,const char*);
long sf_fs_readlink(SfFsVolume*,const char*,char*,size_t);
int sf_fs_unlink(SfFsVolume*,const char*);
int sf_fs_rmdir(SfFsVolume*,const char*);
int sf_fs_rename(SfFsVolume*,const char*,const char*,unsigned);
int sf_fs_flush(SfFsVolume*);
int sf_fs_fsync(SfFsVolume*,const char*);
#endif
