#ifndef NAMESPACE_H
#define NAMESPACE_H
#include "sf.h"
enum { NODE_DIR=1,NODE_FILE,NODE_PIPE,NODE_CONSOLE,NODE_DISK,NODE_PROJECTION };
/* 卷内节点在 SfNode.external 中编码槽号：高位 SF_NS_RW_BIT 表示该节点由
 * 已挂载的通用文件系统卷支撑，低 31 位是服务进程内的路径槽。UINT32_MAX
 * 仍是旧的 broker 投影哨兵，绝不能与卷节点混淆。 */
#define SF_NS_RW_BIT 0x80000000u
/* 命名空间路径与节点上限。VFS 层按 4096/255 设计，命名空间节点把整条路径
 * 内联在节点里，因此这里按服务内存预算取 256 字节路径与 256 个节点；后续
 * 动态节点表与协议分块会把路径扩到 4096。 */
#define SF_NS_PATH_MAX 256
#define SF_NS_VOL_NODE_MAX 256
#define SF_NS_NODE_MAX 256
/* 句柄槽号编码在低 8 位，容量上限不能超过 255。 */
#define SF_NS_DESCRIPTION_MAX 64
#define SF_NS_HANDLE_MAX 128
enum { OPEN_READ=1,OPEN_WRITE=2,OPEN_NONBLOCK=4,OPEN_DIRECTORY=8 };
/* mode holds the classic nine permission bits (owner/group/other rwx).
 * uid 0 bypasses permission checks; ownership is assigned by the trusted
 * init when it materialises account homes and shared directories. */
/* Trusted in-process mount declarations, not a wire ABI. Parents precede
 * children; the first entry is the mount directory. Publication is atomic. */
typedef struct {char path[SF_NS_PATH_MAX];uint32_t type,readonly,external,size;} SfMountEntry;
typedef long(*SfNsRead)(unsigned,uint64_t,void*,size_t);
typedef long(*SfNsConsoleRead)(void*,size_t);
typedef struct SfNamespace SfNamespace;
/* 卷支持节点的 inode 时间戳；命名空间 stat 只经该可信悬钩读取，不再维护
 * 第二份时间。格式不支持时返回 0 并把字段留空。 */
typedef struct {uint64_t atime,mtime,ctime;} SfNsTimes;
/* Trusted in-process directory hooks installed by the SFRWFS1 runtime living
 * in the same process. Paths are namespace-absolute; return values are
 * negative SF_* codes. create() reports the formatted-volume inode through
 * *inode so the published node can route later I/O to the same object. */
typedef struct {
 int(*create)(void*,const char*,int,uint32_t,unsigned,uint32_t*);
 int(*remove)(void*,const char*,int,uint32_t);
 int(*rename)(void*,const char*,const char*,uint32_t);
 /* assign() 把 chmod/chown 传播到卷；缺省时只改命名空间节点表。 */
 int(*assign)(void*,const char*,uint32_t,uint32_t,unsigned);
 void*context;
 /* times() 从卷 inode 读取时间戳；缺省或格式不记录时留 0。 */
 int(*times)(void*,const char*,SfNsTimes*);
} SfNsDirBackend;
/* One service-owned instance per process; initialise explicitly before use. */
SfNamespace*sf_ns_default(void);
void sf_ns_init(SfNamespace*,long(*)(const void*,size_t));
/* Bounded console input for applications: installed by the trusted root and
 * pulled once per read; absent backend keeps SF_WOULD_BLOCK semantics. */
void sf_ns_console_read_backend(SfNamespace*,SfNsConsoleRead);
int sf_ns_mount_check(SfNamespace*,const char*);
int sf_ns_mount_publish(SfNamespace*,const SfMountEntry*,unsigned,unsigned);
SfNsRead sf_ns_external(SfNamespace*,SfNsRead,long(*)(unsigned,uint64_t,const void*,size_t),int(*)(unsigned,uint64_t));
void sf_ns_mount_hooks(SfNamespace*,int(*)(unsigned),void(*)(unsigned));
void sf_ns_dir_backend(SfNamespace*,const SfNsDirBackend*);
void sf_ns_projection_backend(SfNamespace*,SfNsRead);
/* Manager-only handoff: move one handle, retaining its description and lease.
 * This is deliberately absent from the untrusted file RPC dispatcher. */
int sf_ns_handoff(SfNamespace*,uint32_t,uint32_t,uint32_t);
int sf_ns_create(SfNamespace*,const char*,unsigned,int);
int sf_ns_create_owned(SfNamespace*,const char*,unsigned,int,uint32_t,uint32_t,unsigned);
int sf_ns_assign(SfNamespace*,const char*,uint32_t,uint32_t,unsigned);
int sf_ns_project(SfNamespace*,const char*,unsigned);
int sf_ns_protect(SfNamespace*,const char*);
int sf_ns_open(SfNamespace*,uint32_t,const char*,const char*,unsigned);
int sf_ns_open_as(SfNamespace*,uint32_t,const char*,const char*,unsigned,uint32_t,uint32_t);
int sf_ns_openat(SfNamespace*,uint32_t,uint32_t,const char*,unsigned);
int sf_ns_openat_as(SfNamespace*,uint32_t,uint32_t,const char*,unsigned,uint32_t,uint32_t);
/* Create a regular file beneath a directory handle. The handle must carry
 * OPEN_WRITE: a read-only delegation can never manufacture new names. The
 * new file is returned opened for writing (and reading when the delegation
 * also carries OPEN_READ). */
int sf_ns_createat_as(SfNamespace*,uint32_t,uint32_t,const char*,unsigned,uint32_t,uint32_t);
int sf_ns_unlink(SfNamespace*,uint32_t,uint32_t,const char*);
int sf_ns_unlink_as(SfNamespace*,uint32_t,uint32_t,const char*,uint32_t,uint32_t);
int sf_ns_rmdir(SfNamespace*,uint32_t,uint32_t,const char*);
int sf_ns_rmdir_as(SfNamespace*,uint32_t,uint32_t,const char*,uint32_t,uint32_t);
/* Absolute-path rename of a formatted-volume file or directory. Destination
 * parents must belong to the same writable mount; read-only nodes are
 * rejected rather than silently mirrored in RAM. */
int sf_ns_rename(SfNamespace*,uint32_t,const char*,const char*);
int sf_ns_rename_as(SfNamespace*,uint32_t,const char*,const char*,uint32_t,uint32_t);
int sf_ns_stat(SfNamespace*,uint32_t,uint32_t,SfFileStat*);
int sf_ns_dup(SfNamespace*,uint32_t,uint32_t);
int sf_ns_close(SfNamespace*,uint32_t,uint32_t);
long sf_ns_read(SfNamespace*,uint32_t,uint32_t,void*,size_t);
long sf_ns_pread(SfNamespace*,uint32_t,uint32_t,void*,size_t,uint64_t);
long sf_ns_write(SfNamespace*,uint32_t,uint32_t,const void*,size_t);
int sf_ns_truncate(SfNamespace*,uint32_t,uint32_t,uint64_t);
int64_t sf_ns_seek(SfNamespace*,uint32_t,uint32_t,uint64_t);
long sf_ns_poll(SfNamespace*,uint32_t,uint32_t);
long sf_ns_enumerate(SfNamespace*,uint32_t,uint32_t,char*,size_t);
long sf_ns_enumerate_at(SfNamespace*,uint32_t,uint32_t,uint32_t,char*,size_t);
void sf_ns_reap(SfNamespace*,uint32_t);
int sf_ns_unmount(SfNamespace*,unsigned);
#endif
