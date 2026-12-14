#ifndef SF_RW2_INTERNAL_H
#define SF_RW2_INTERNAL_H
/* SFRWFS2 内部接口：core 提供给文件操作与 fsck 的最小原语。 */
#include "sfrw2.h"

enum { SF_RW2_CACHE_NODE=0, SF_RW2_CACHE_DIR=1, SF_RW2_CACHE_BITMAP=2, SF_RW2_CACHE_DESC=3 };

uint32_t sf_rw2_crc32c(uint32_t crc,const void*,size_t);
uint32_t sf_rw2_hash(const char*,size_t);

int sf_rw2_dev_read(Sfrw2*,uint32_t,uint8_t*);
int sf_rw2_dev_write(Sfrw2*,uint32_t,const uint8_t*);
int sf_rw2_dev_flush(Sfrw2*);
uint8_t* sf_rw2_cache_block(Sfrw2*,int kind,uint32_t block);
void sf_rw2_cache_dirty(Sfrw2*,int kind,uint32_t block);

uint32_t sf_rw2_group_base(uint32_t group);
uint32_t sf_rw2_group_data_blocks(const Sfrw2*,uint32_t group);
int sf_rw2_group(Sfrw2*,uint32_t group,Sfrw2GroupDesc**out);
int sf_rw2_alloc(Sfrw2*,uint32_t prefer,uint32_t want,uint32_t*start,uint32_t*count);
int sf_rw2_free(Sfrw2*,uint32_t start,uint32_t count);

int sf_rw2_inode_get(Sfrw2*,uint32_t ino,Sfrw2Inode*);
int sf_rw2_inode_put(Sfrw2*,uint32_t ino,const Sfrw2Inode*);
int sf_rw2_inode_alloc(Sfrw2*,uint32_t prefer,uint32_t*ino);
int sf_rw2_inode_release(Sfrw2*,uint32_t ino);
int sf_rw2_inode_used(Sfrw2*,uint32_t ino);

int sf_rw2_tx_begin(Sfrw2*);
int sf_rw2_tx_commit(Sfrw2*);
void sf_rw2_tx_abort(Sfrw2*);

int sf_rw2_extents(Sfrw2*,const Sfrw2Inode*,Sfrw2Extent**,uint32_t*count);
int sf_rw2_extent_add(Sfrw2*,Sfrw2Inode*,uint32_t prefer,uint32_t logical,uint32_t physical,uint32_t count);
int sf_rw2_extent_truncate(Sfrw2*,Sfrw2Inode*,uint32_t keep_blocks,uint32_t*kept_count);
int sf_rw2_extent_free_tree(Sfrw2*,Sfrw2Inode*);

int sf_rw2_dir_find(Sfrw2*,uint32_t dir,const char*,uint32_t*ino,uint8_t*type);
int sf_rw2_dir_insert(Sfrw2*,uint32_t dir,const char*,uint32_t ino,uint8_t type);
int sf_rw2_dir_delete(Sfrw2*,uint32_t dir,const char*);
int sf_rw2_dir_empty(Sfrw2*,uint32_t dir);
int sf_rw2_dir_size(Sfrw2*,uint32_t dir,uint32_t*count);
int sf_rw2_resolve(Sfrw2*,const char*,uint32_t*parent,char name[SF_RW2_NAME_MAX+1]);

int sf_rw2_super_check(const uint8_t*,uint32_t*blocks,uint32_t*groups);
void sf_rw2_super_build(Sfrw2*,uint8_t*out);
int sf_rw2_super_write(Sfrw2*);
int sf_rw2_totals_scan(Sfrw2*);
int sf_rw2_journal_recover(Sfrw2*);
#endif
