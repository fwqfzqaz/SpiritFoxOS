#ifndef SF_RW2_H
#define SF_RW2_H
#include "sf.h"
/* SFRWFS2: allocation-group, extent-based writable filesystem (format v2).
 *
 * 设计依据 docs/specs/writable-fs-v2/spec.md 的 D1-D11。全部偏移为小端；
 * 设备接口以 4096 B 块为单位。布局：
 *   0        主 superblock          1        备份 superblock
 *   2..513   组描述符表（512 块）     514..769 元数据 redo 日志（256 块）
 *   770..1023 保留                    >=1024   分配组（每组 32768 块）
 * 组内：0 数据位图、1 inode 位图、2..65 inode 表、66..32767 数据块。
 *
 * 原型边界（决策门）：块号与组内偏移使用 u32；fsck 的链接计数表上限
 * SF_RW2_FSCK_INODES；dir/extent 树只做插入与叶项删除，不做节点合并。 */
#define SF_RW2_BLOCK_BYTES 4096u
#define SF_RW2_MAGIC "SFRWFS2\0"
#define SF_RW2_VERSION 2u
#define SF_RW2_GROUP_BLOCKS 32768u
#define SF_RW2_PREFIX_BLOCKS 1024u
#define SF_RW2_DESC_FIRST 2u
#define SF_RW2_DESC_BLOCKS 512u
#define SF_RW2_JOURNAL_FIRST 514u
#define SF_RW2_JOURNAL_BLOCKS 256u
#define SF_RW2_JOURNAL_BYTES (SF_RW2_JOURNAL_BLOCKS*SF_RW2_BLOCK_BYTES)
#define SF_RW2_MAX_GROUPS 32767u
#define SF_RW2_MAX_BLOCKS (SF_RW2_PREFIX_BLOCKS+SF_RW2_MAX_GROUPS*SF_RW2_GROUP_BLOCKS)
#define SF_RW2_MIN_BLOCKS 1098u
#define SF_RW2_DATA_BITMAP 0u
#define SF_RW2_INODE_BITMAP 1u
#define SF_RW2_INODE_TABLE_FIRST 2u
#define SF_RW2_INODE_TABLE_BLOCKS 64u
#define SF_RW2_DATA_FIRST 66u
#define SF_RW2_DATA_BLOCKS (SF_RW2_GROUP_BLOCKS-SF_RW2_DATA_FIRST)
#define SF_RW2_INODES_PER_GROUP 2048u
#define SF_RW2_INODE_BYTES 128u
#define SF_RW2_INODES_PER_BLOCK 32u
#define SF_RW2_DIR_ENTRY_BYTES 128u
#define SF_RW2_NODE_HEADER_BYTES 16u
#define SF_RW2_DIR_ENTRIES_MAX 31u
#define SF_RW2_EXTENT_BYTES 16u
#define SF_RW2_INLINE_EXTENTS 4u
#define SF_RW2_EXTENT_LEAF_MAX 255u
#define SF_RW2_EXTENT_INTERNAL_MAX 510u
#define SF_RW2_TX_BLOCKS 128u
#define SF_RW2_JOURNAL_RECORD 32u
#define SF_RW2_NAME_MAX 95u
#define SF_RW2_PATH_MAX 255u
#define SF_RW2_ROOT_INO 1u
#define SF_RW2_FSCK_INODES 8192u
#define SF_RW2_MAX_EXTENTS 512u
#define SF_RW2_INODE_CACHE 256u
#define SF_RW2_META_CACHE 32u
#define SF_RW2_GROUP_CACHE 8u

/* Superblock feature bits (D1). */
#define SF_RW2_FEATURE_EXTENT_TREE (1ull<<0)
#define SF_RW2_FEATURE_HASHED_DIR (1ull<<1)
#define SF_RW2_FEATURE_GROUPED_ALLOC (1ull<<2)
/* inode flags. */
#define SF_RW2_INODE_EXTENTS_TREE 1u
/* group descriptor flags. */
#define SF_RW2_GROUP_UNINITIALIZED 1u
/* extent flags. */
#define SF_RW2_EXTENT_UNWRITTEN 1u
/* 目录项类型，与 v1 保持一致。 */
#define SF_RW2_ENTRY_FILE 1u
#define SF_RW2_ENTRY_DIR 2u
/* inode mode 类型位。 */
#define SF_RW2_TYPE_DIR 0x4000u
#define SF_RW2_TYPE_FILE 0x8000u
#define SF_RW2_TYPE_MASK 0xF000u
#define SF_RW2_PERM_MASK 0777u
#define SF_RW2_READ 1u
#define SF_RW2_WRITE 2u

typedef int (*Sfrw2Read)(void*,uint64_t,uint8_t*);
typedef int (*Sfrw2Write)(void*,uint64_t,const uint8_t*);
typedef int (*Sfrw2Flush)(void*);
typedef struct { Sfrw2Read read; Sfrw2Write write; Sfrw2Flush flush; void* context; } Sfrw2Dev;
typedef struct { uint32_t total_blocks; } Sfrw2FormatOptions;
typedef struct { uint32_t inode, mode, uid, gid, links, blocks; uint64_t size; } Sfrw2Stat;
_Static_assert(sizeof(Sfrw2Stat)==32,"sfrw2 stat ABI");
typedef struct {
 uint32_t checked_inodes, used_inodes, used_blocks, free_blocks, free_inodes;
 uint32_t lost_inodes, unreachable_blocks, duplicate_blocks, bad_entries, bad_links, repaired;
} Sfrw2FsckReport;

typedef struct __attribute__((packed)) {
 uint8_t magic[8];
 uint32_t version, block_bytes;
 uint64_t total_blocks, group_count;
 uint64_t compat, incompat, ro;
 uint64_t journal_tail, root_ino;
 uint64_t free_blocks, free_inodes;
 uint32_t state, reserved0, crc;
 uint8_t pad[SF_RW2_BLOCK_BYTES-100];
} Sfrw2Super;
_Static_assert(sizeof(Sfrw2Super)==SF_RW2_BLOCK_BYTES,"sfrw2 superblock size");

typedef struct __attribute__((packed)) {
 uint64_t data_bitmap, inode_bitmap, inode_table;
 uint32_t free_blocks, free_inodes, flags, crc;
 uint32_t reserved[6];
} Sfrw2GroupDesc;
_Static_assert(sizeof(Sfrw2GroupDesc)==64,"sfrw2 group descriptor size");

typedef struct __attribute__((packed)) {
 uint16_t mode, links;
 uint32_t uid, gid;
 uint64_t size, blocks;
 uint32_t atime, mtime, ctime, flags;
 uint64_t dir_root;
 uint8_t dir_depth;
 uint8_t reserved[11];
 uint8_t area[64];
} Sfrw2Inode;
_Static_assert(sizeof(Sfrw2Inode)==SF_RW2_INODE_BYTES,"sfrw2 inode size");

typedef struct __attribute__((packed)) {
 uint64_t root;
 uint8_t depth, reserved;
 uint16_t count;
 uint32_t reserved2;
} Sfrw2ExtentTree;
_Static_assert(sizeof(Sfrw2ExtentTree)<=64,"sfrw2 extent tree descriptor");

typedef struct __attribute__((packed)) {
 uint32_t logical;
 uint16_t count, flags;
 uint64_t physical;
} Sfrw2Extent;
_Static_assert(sizeof(Sfrw2Extent)==SF_RW2_EXTENT_BYTES,"sfrw2 extent size");

typedef struct __attribute__((packed)) {
 uint32_t ino, hash;
 uint8_t type, name_len;
 uint16_t reserved;
 uint8_t name[SF_RW2_NAME_MAX];
 uint8_t pad[21];
} Sfrw2DirEntry;
_Static_assert(sizeof(Sfrw2DirEntry)==SF_RW2_DIR_ENTRY_BYTES,"sfrw2 dir entry size");

typedef struct __attribute__((packed)) {
 uint32_t hash;
 uint8_t name_len, reserved;
 uint16_t flags;
 uint32_t child;
 uint8_t name[SF_RW2_NAME_MAX];
 uint8_t pad[21];
} Sfrw2DirKey;
_Static_assert(sizeof(Sfrw2DirKey)==SF_RW2_DIR_ENTRY_BYTES,"sfrw2 dir key size");

typedef struct __attribute__((packed)) {
 uint16_t count;
 uint8_t level, flags;
 uint32_t crc;
 uint32_t prev, next;
} Sfrw2NodeHeader;
_Static_assert(sizeof(Sfrw2NodeHeader)==SF_RW2_NODE_HEADER_BYTES,"sfrw2 node header size");

typedef struct __attribute__((packed)) { uint32_t logical, child; } Sfrw2ExtentKey;
_Static_assert(sizeof(Sfrw2ExtentKey)==8,"sfrw2 extent key size");

typedef struct __attribute__((packed)) {
 uint32_t magic;
 uint16_t type, bytes;
 uint32_t seq;
 uint64_t target;
 uint32_t crc, span, reserved;
} Sfrw2JournalHeader;
_Static_assert(sizeof(Sfrw2JournalHeader)==SF_RW2_JOURNAL_RECORD,"sfrw2 journal header size");
#define SF_RW2_JOURNAL_RECORD_MAGIC 0x324a4653u /* "SFJ2" */
#define SF_RW2_JOURNAL_RECORD_DATA 1u
#define SF_RW2_JOURNAL_RECORD_COMMIT 2u

typedef struct { uint64_t ino; uint32_t stamp; uint8_t dirty, valid; uint8_t data[SF_RW2_INODE_BYTES]; } Sfrw2InodeSlot;
typedef struct { uint32_t block, stamp; uint8_t dirty, valid; uint8_t data[SF_RW2_BLOCK_BYTES]; } Sfrw2BlockSlot;

typedef struct {
 Sfrw2Dev dev;
 uint32_t total_blocks, group_count;
 uint32_t mounted, stamp, next_ino_group;
 uint64_t free_blocks, free_inodes, journal_tail;
 uint32_t data_written;
 Sfrw2BlockSlot node_cache[SF_RW2_META_CACHE];
 Sfrw2BlockSlot dir_cache[SF_RW2_META_CACHE];
 Sfrw2BlockSlot bitmap_cache[SF_RW2_GROUP_CACHE];
 Sfrw2BlockSlot desc_cache[SF_RW2_GROUP_CACHE];
 Sfrw2InodeSlot inode_cache[SF_RW2_INODE_CACHE];
 uint8_t scratch[SF_RW2_BLOCK_BYTES];
 uint8_t scratch2[SF_RW2_BLOCK_BYTES];
 Sfrw2Extent extents[SF_RW2_MAX_EXTENTS];
 uint8_t jbuf[SF_RW2_BLOCK_BYTES];
 uint32_t jfill, jpos, jcount;
 uint32_t jcrc;
 uint8_t jblock[SF_RW2_BLOCK_BYTES];
 uint32_t jblock_no;
 uint16_t refs[SF_RW2_FSCK_INODES];
 uint8_t reach[SF_RW2_FSCK_INODES/8];
 uint8_t used[SF_RW2_BLOCK_BYTES];
 uint32_t meta_blocks[4096];
 uint32_t fsck_limit;
} Sfrw2;

int sf_rw2_format(Sfrw2*,Sfrw2Dev,const Sfrw2FormatOptions*);
int sf_rw2_mount(Sfrw2*,Sfrw2Dev);
int sf_rw2_fsck(Sfrw2*,Sfrw2Dev,Sfrw2FsckReport*);
int sf_rw2_open(Sfrw2*,const char*,uint32_t,uint32_t,uint32_t*);
int sf_rw2_create(Sfrw2*,const char*,uint32_t,uint16_t);
int sf_rw2_mkdir(Sfrw2*,const char*,uint32_t,uint16_t);
int sf_rw2_stat(Sfrw2*,uint32_t,Sfrw2Stat*);
int sf_rw2_readdir(Sfrw2*,uint32_t,uint32_t,uint32_t,char[SF_RW2_NAME_MAX+1],uint32_t*,uint8_t*);
long sf_rw2_read(Sfrw2*,uint32_t,uint32_t,uint64_t,void*,size_t);
long sf_rw2_write(Sfrw2*,uint32_t,uint32_t,uint64_t,const void*,size_t);
int sf_rw2_truncate(Sfrw2*,uint32_t,uint32_t,uint64_t);
int sf_rw2_unlink(Sfrw2*,const char*,uint32_t);
int sf_rw2_rmdir(Sfrw2*,const char*,uint32_t);
int sf_rw2_rename(Sfrw2*,const char*,const char*,uint32_t);
int sf_rw2_link(Sfrw2*,const char*,const char*,uint32_t);
int sf_rw2_chmod(Sfrw2*,uint32_t,uint32_t,uint16_t);
int sf_rw2_fsync(Sfrw2*);
uint32_t sf_rw2_footprint(void);
#endif
