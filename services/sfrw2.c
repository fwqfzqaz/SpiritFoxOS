/* SFRWFS2 核心：CRC、块缓存、superblock、日志、组/位图分配、inode、
 * extent 映射与哈希目录树。文件操作见 sfrw2_ops.c，fsck 见 sfrw2_fsck.c。 */
#include "sfrw2_internal.h"
#ifdef SF_RW2_TRACE
#include <stdio.h>
#define TRACE(...) fprintf(stderr,__VA_ARGS__)
#else
#define TRACE(...) ((void)0)
#endif

static const uint8_t zero_block[SF_RW2_BLOCK_BYTES];

/* ---------------- CRC32C 与 FNV-1a ---------------- */
static uint32_t crc_table[256];
static int crc_ready;
static void crc_init(void){
 for(uint32_t i=0;i<256;i++){uint32_t c=i;for(int k=0;k<8;k++)c=(c&1)?(0x82F63B78u^(c>>1)):(c>>1);crc_table[i]=c;}
 crc_ready=1;
}
uint32_t sf_rw2_crc32c(uint32_t crc,const void*data,size_t n){
 if(!crc_ready)crc_init();
 const uint8_t*p=(const uint8_t*)data;crc=~crc;
 while(n--)crc=crc_table[(crc^*p++)&0xFF]^(crc>>8);
 return ~crc;
}
uint32_t sf_rw2_hash(const char*name,size_t n){
 uint32_t h=2166136261u;
 for(size_t i=0;i<n;i++){h^=(uint8_t)name[i];h*=16777619u;}
 return h;
}

/* ---------------- 设备与几何 ---------------- */
int sf_rw2_dev_read(Sfrw2*s,uint32_t block,uint8_t*out){
 if(!s||!out||block>=s->total_blocks)return SF_INVALID;
 return s->dev.read(s->dev.context,block,out);
}
int sf_rw2_dev_write(Sfrw2*s,uint32_t block,const uint8_t*in){
 if(!s||!in||block>=s->total_blocks)return SF_INVALID;
 return s->dev.write(s->dev.context,block,in);
}
int sf_rw2_dev_flush(Sfrw2*s){
 return s&&s->dev.flush?s->dev.flush(s->dev.context):SF_INVALID;
}
uint32_t sf_rw2_group_base(uint32_t group){
 return SF_RW2_PREFIX_BLOCKS+group*SF_RW2_GROUP_BLOCKS;
}
uint32_t sf_rw2_group_data_blocks(const Sfrw2*s,uint32_t group){
 uint32_t base=sf_rw2_group_base(group);
 uint64_t end=(uint64_t)base+SF_RW2_GROUP_BLOCKS;
 if(end>s->total_blocks)end=s->total_blocks;
 uint64_t first=(uint64_t)base+SF_RW2_DATA_FIRST;
 return end>first?(uint32_t)(end-first):0;
}
static uint32_t group_count_for(uint32_t blocks){
 uint32_t span=blocks-SF_RW2_PREFIX_BLOCKS;
 return (span+SF_RW2_GROUP_BLOCKS-1)/SF_RW2_GROUP_BLOCKS;
}

/* ---------------- 块缓存 ---------------- */
static Sfrw2BlockSlot* cache_slot(Sfrw2*s,Sfrw2BlockSlot*slots,unsigned n,uint32_t block){
 Sfrw2BlockSlot*victim=0;uint32_t best=0xFFFFFFFFu;
 for(unsigned i=0;i<n;i++){
  if(slots[i].valid&&slots[i].block==block){slots[i].stamp=++s->stamp;return &slots[i];}
  if(!slots[i].valid&&!victim)victim=&slots[i];
 }
 if(!victim){
  for(unsigned i=0;i<n;i++)
   if(!slots[i].dirty&&slots[i].stamp<best){best=slots[i].stamp;victim=&slots[i];}
 }
 if(!victim)return 0;
 if(sf_rw2_dev_read(s,block,victim->data))return 0;
 victim->block=block;victim->valid=1;victim->dirty=0;victim->stamp=++s->stamp;
 return victim;
}
static Sfrw2BlockSlot* cache_array(Sfrw2*s,int kind,unsigned*count){
 switch(kind){
  case SF_RW2_CACHE_NODE:*count=SF_RW2_META_CACHE;return s->node_cache;
  case SF_RW2_CACHE_DIR:*count=SF_RW2_META_CACHE;return s->dir_cache;
  case SF_RW2_CACHE_BITMAP:*count=SF_RW2_GROUP_CACHE;return s->bitmap_cache;
  default:*count=SF_RW2_GROUP_CACHE;return s->desc_cache;
 }
}
uint8_t* sf_rw2_cache_block(Sfrw2*s,int kind,uint32_t block){
 unsigned n=0;Sfrw2BlockSlot*slots=cache_array(s,kind,&n);
 Sfrw2BlockSlot*slot=cache_slot(s,slots,n,block);
 return slot?slot->data:0;
}
void sf_rw2_cache_dirty(Sfrw2*s,int kind,uint32_t block){
 unsigned n=0;Sfrw2BlockSlot*slots=cache_array(s,kind,&n);
 Sfrw2BlockSlot*slot=cache_slot(s,slots,n,block);
 if(slot)slot->dirty=1;
}

/* ---------------- 组描述符 ---------------- */
int sf_rw2_group(Sfrw2*s,uint32_t group,Sfrw2GroupDesc**out){
 if(group>=s->group_count)return SF_INVALID;
 uint32_t block=SF_RW2_DESC_FIRST+group/64;
 uint8_t*data=sf_rw2_cache_block(s,SF_RW2_CACHE_DESC,block);
 if(!data)return SF_NO_SPACE;
 Sfrw2GroupDesc*d=(Sfrw2GroupDesc*)(data+(group%64)*sizeof(Sfrw2GroupDesc));
 if(d->crc!=sf_rw2_crc32c(0,d,36))return SF_BAD_FORMAT;
 for(unsigned i=0;i<6;i++)if(d->reserved[i])return SF_BAD_FORMAT;
 *out=d;return 0;
}
static void group_dirty(Sfrw2*s,uint32_t group){
 uint32_t block=SF_RW2_DESC_FIRST+group/64;
 uint8_t*data=sf_rw2_cache_block(s,SF_RW2_CACHE_DESC,block);
 if(data){
  Sfrw2GroupDesc*d=(Sfrw2GroupDesc*)(data+(group%64)*sizeof(Sfrw2GroupDesc));
  d->crc=sf_rw2_crc32c(0,d,36);
 }
 sf_rw2_cache_dirty(s,SF_RW2_CACHE_DESC,block);
}

/* ---------------- 数据块分配 ---------------- */
static int group_alloc(Sfrw2*s,uint32_t group,uint32_t want,uint32_t*start,uint32_t*count){
 Sfrw2GroupDesc*d=0;
 if(sf_rw2_group(s,group,&d))return SF_BAD_FORMAT;
 uint32_t limit=sf_rw2_group_data_blocks(s,group);
 if(!d->free_blocks||!limit)return SF_NOT_FOUND;
 uint32_t base=sf_rw2_group_base(group);
 uint8_t*bits=sf_rw2_cache_block(s,SF_RW2_CACHE_BITMAP,base+SF_RW2_DATA_BITMAP);
 if(!bits)return SF_NO_SPACE;
 uint32_t first=limit;
 for(uint32_t i=0;i<limit;i++)if(!(bits[i/8]&(1u<<(i%8)))){first=i;break;}
 if(first==limit)return SF_NO_SPACE;
 uint32_t run=1;
 while(run<want&&first+run<limit&&!(bits[(first+run)/8]&(1u<<((first+run)%8))))run++;
 for(uint32_t i=0;i<run;i++)bits[(first+i)/8]|=(uint8_t)(1u<<((first+i)%8));
 d->free_blocks-=run;
 s->free_blocks-=run;
 sf_rw2_cache_dirty(s,SF_RW2_CACHE_BITMAP,base+SF_RW2_DATA_BITMAP);
 group_dirty(s,group);
 *start=base+SF_RW2_DATA_FIRST+first;*count=run;
 return 0;
}
int sf_rw2_alloc(Sfrw2*s,uint32_t prefer,uint32_t want,uint32_t*start,uint32_t*count){
 if(!s||!start||!count||!want)return SF_INVALID;
 if(prefer>=s->group_count)prefer=0;
 if(prefer!=0xFFFFFFFFu){
  int r=group_alloc(s,prefer,want,start,count);
  if(r!=SF_NOT_FOUND&&r!=SF_NO_SPACE)return r;
  if(!r)return 0;
 }
 for(uint32_t g=0;g<s->group_count;g++){
  if(g==prefer)continue;
  int r=group_alloc(s,g,want,start,count);
  if(r!=SF_NOT_FOUND&&r!=SF_NO_SPACE)return r;
  if(!r)return 0;
 }
 return SF_NO_SPACE;
}
int sf_rw2_free(Sfrw2*s,uint32_t start,uint32_t count){
 if(!s||!count)return SF_INVALID;
 uint32_t group=(start-SF_RW2_PREFIX_BLOCKS)/SF_RW2_GROUP_BLOCKS;
 uint32_t base=sf_rw2_group_base(group);
 uint32_t first=start-(base+SF_RW2_DATA_FIRST);
 uint32_t limit=sf_rw2_group_data_blocks(s,group);
 if(first>=limit||count>limit-first)return SF_INVALID;
 Sfrw2GroupDesc*d=0;
 if(sf_rw2_group(s,group,&d))return SF_BAD_FORMAT;
 uint8_t*bits=sf_rw2_cache_block(s,SF_RW2_CACHE_BITMAP,base+SF_RW2_DATA_BITMAP);
 if(!bits)return SF_BAD_FORMAT;
 for(uint32_t i=0;i<count;i++)bits[(first+i)/8]&=(uint8_t)~(1u<<((first+i)%8));
 d->free_blocks+=count;
 s->free_blocks+=count;
 sf_rw2_cache_dirty(s,SF_RW2_CACHE_BITMAP,base+SF_RW2_DATA_BITMAP);
 group_dirty(s,group);
 return 0;
}

/* ---------------- inode ---------------- */
static uint32_t inode_block(uint32_t ino){
 uint32_t g=(ino-1)/SF_RW2_INODES_PER_GROUP;
 uint32_t idx=(ino-1)%SF_RW2_INODES_PER_GROUP;
 return sf_rw2_group_base(g)+SF_RW2_INODE_TABLE_FIRST+idx/SF_RW2_INODES_PER_BLOCK;
}
static int inode_bitmap_test(Sfrw2*s,uint32_t ino,int*set){
 uint32_t g=(ino-1)/SF_RW2_INODES_PER_GROUP;
 uint32_t idx=(ino-1)%SF_RW2_INODES_PER_GROUP;
 uint8_t*bits=sf_rw2_cache_block(s,SF_RW2_CACHE_BITMAP,sf_rw2_group_base(g)+SF_RW2_INODE_BITMAP);
 if(!bits)return SF_NO_SPACE;
 *set=(bits[idx/8]>>(idx%8))&1;
 return 0;
}
int sf_rw2_inode_used(Sfrw2*s,uint32_t ino){
 if(!ino||ino>(uint64_t)s->group_count*SF_RW2_INODES_PER_GROUP)return 0;
 int set=0;
 return inode_bitmap_test(s,ino,&set)?0:set;
}
static Sfrw2InodeSlot* inode_slot(Sfrw2*s,uint32_t ino){
 Sfrw2InodeSlot*victim=0;uint32_t best=0xFFFFFFFFu;
 for(unsigned i=0;i<SF_RW2_INODE_CACHE;i++){
  if(s->inode_cache[i].valid&&s->inode_cache[i].ino==ino){s->inode_cache[i].stamp=++s->stamp;return &s->inode_cache[i];}
  if(!s->inode_cache[i].valid&&!victim)victim=&s->inode_cache[i];
 }
 if(!victim){
  for(unsigned i=0;i<SF_RW2_INODE_CACHE;i++)
   if(!s->inode_cache[i].dirty&&s->inode_cache[i].stamp<best){best=s->inode_cache[i].stamp;victim=&s->inode_cache[i];}
 }
 if(!victim)return 0;
 uint32_t block=inode_block(ino);
 uint32_t idx=(ino-1)%SF_RW2_INODES_PER_GROUP;
 if(sf_rw2_dev_read(s,block,s->scratch2))return 0;
 memcpy(victim->data,s->scratch2+(idx%SF_RW2_INODES_PER_BLOCK)*SF_RW2_INODE_BYTES,SF_RW2_INODE_BYTES);
 victim->ino=ino;victim->valid=1;victim->dirty=0;victim->stamp=++s->stamp;
 return victim;
}
int sf_rw2_inode_get(Sfrw2*s,uint32_t ino,Sfrw2Inode*out){
 if(!s||!out||!ino)return SF_INVALID;
 if(ino>(uint64_t)s->group_count*SF_RW2_INODES_PER_GROUP)return SF_NOT_FOUND;
 int set=0;
 int r=inode_bitmap_test(s,ino,&set);
 if(r)return r;
 if(!set)return SF_NOT_FOUND;
 Sfrw2InodeSlot*slot=inode_slot(s,ino);
 if(!slot)return SF_NO_SPACE;
 memcpy(out,slot->data,SF_RW2_INODE_BYTES);
 return 0;
}
int sf_rw2_inode_put(Sfrw2*s,uint32_t ino,const Sfrw2Inode*in){
 if(!s||!in||!ino)return SF_INVALID;
 Sfrw2InodeSlot*slot=inode_slot(s,ino);
 if(!slot)return SF_NO_SPACE;
 memcpy(slot->data,in,SF_RW2_INODE_BYTES);
 slot->dirty=1;
 return 0;
}
static int group_zero_inode_table(Sfrw2*s,uint32_t group){
 uint32_t base=sf_rw2_group_base(group)+SF_RW2_INODE_TABLE_FIRST;
 for(uint32_t i=0;i<SF_RW2_INODE_TABLE_BLOCKS;i++){
  int r=sf_rw2_dev_write(s,base+i,zero_block);
  if(r)return r;
 }
 return sf_rw2_dev_flush(s);
}
int sf_rw2_inode_alloc(Sfrw2*s,uint32_t prefer,uint32_t*out){
 if(!s||!out)return SF_INVALID;
 uint32_t first=prefer<s->group_count?prefer:0;
 for(uint32_t pass=0;pass<s->group_count;pass++){
  uint32_t g=(first+pass)%s->group_count;
  Sfrw2GroupDesc*d=0;
  if(sf_rw2_group(s,g,&d))return SF_BAD_FORMAT;
  if(!d->free_inodes)continue;
  uint32_t base=sf_rw2_group_base(g);
  uint8_t*bits=sf_rw2_cache_block(s,SF_RW2_CACHE_BITMAP,base+SF_RW2_INODE_BITMAP);
  if(!bits)return SF_NO_SPACE;
  uint32_t idx=SF_RW2_INODES_PER_GROUP;
  for(uint32_t i=0;i<SF_RW2_INODES_PER_GROUP;i++)
   if(!(bits[i/8]&(1u<<(i%8)))){idx=i;break;}
  if(idx==SF_RW2_INODES_PER_GROUP)continue;
  if(d->flags&SF_RW2_GROUP_UNINITIALIZED){
   int r=group_zero_inode_table(s,g);
   if(r)return r;
   d->flags&=(uint32_t)~SF_RW2_GROUP_UNINITIALIZED;
  }
  bits[idx/8]|=(uint8_t)(1u<<(idx%8));
  d->free_inodes--;
  s->free_inodes--;
  sf_rw2_cache_dirty(s,SF_RW2_CACHE_BITMAP,base+SF_RW2_INODE_BITMAP);
  group_dirty(s,g);
  *out=g*SF_RW2_INODES_PER_GROUP+idx+1;
  return 0;
 }
 return SF_NO_SPACE;
}
int sf_rw2_inode_release(Sfrw2*s,uint32_t ino){
 if(!s||!ino)return SF_INVALID;
 uint32_t g=(ino-1)/SF_RW2_INODES_PER_GROUP;
 uint32_t idx=(ino-1)%SF_RW2_INODES_PER_GROUP;
 Sfrw2GroupDesc*d=0;
 if(sf_rw2_group(s,g,&d))return SF_BAD_FORMAT;
 uint32_t base=sf_rw2_group_base(g);
 uint8_t*bits=sf_rw2_cache_block(s,SF_RW2_CACHE_BITMAP,base+SF_RW2_INODE_BITMAP);
 if(!bits)return SF_NO_SPACE;
 if(bits[idx/8]&(1u<<(idx%8))){
  bits[idx/8]&=(uint8_t)~(1u<<(idx%8));
  d->free_inodes++;
  s->free_inodes++;
  sf_rw2_cache_dirty(s,SF_RW2_CACHE_BITMAP,base+SF_RW2_INODE_BITMAP);
  group_dirty(s,g);
 }
 for(unsigned i=0;i<SF_RW2_INODE_CACHE;i++)
  if(s->inode_cache[i].valid&&s->inode_cache[i].ino==ino){s->inode_cache[i].valid=0;s->inode_cache[i].dirty=0;}
 return 0;
}

/* ---------------- 日志 ---------------- */
static int journal_flush_block(Sfrw2*s){
 uint32_t block=SF_RW2_JOURNAL_FIRST+s->jpos/SF_RW2_BLOCK_BYTES;
 int r=sf_rw2_dev_write(s,block,s->jbuf);
 if(r)return r;
 s->jpos+=SF_RW2_BLOCK_BYTES;
 s->jfill=0;
 memset(s->jbuf,0,SF_RW2_BLOCK_BYTES);
 return 0;
}
static int journal_put(Sfrw2*s,const void*data,uint32_t n){
 const uint8_t*p=(const uint8_t*)data;
 while(n){
  uint32_t space=SF_RW2_BLOCK_BYTES-s->jfill;
  uint32_t take=n<space?n:space;
  memcpy(s->jbuf+s->jfill,p,take);
  s->jfill+=take;p+=take;n-=take;
  if(s->jfill==SF_RW2_BLOCK_BYTES){int r=journal_flush_block(s);if(r)return r;}
 }
 return 0;
}
static int journal_record(Sfrw2*s,uint32_t target,const uint8_t*data){
 if(s->jcount>=SF_RW2_TX_BLOCKS)return SF_NO_SPACE;
 Sfrw2JournalHeader h;
 memset(&h,0,sizeof(h));
 h.magic=SF_RW2_JOURNAL_RECORD_MAGIC;h.type=SF_RW2_JOURNAL_RECORD_DATA;
 h.bytes=SF_RW2_BLOCK_BYTES;h.seq=(uint32_t)s->journal_tail+1;h.target=target;
 uint32_t c=sf_rw2_crc32c(0,&h,sizeof(h));
 c=sf_rw2_crc32c(c,data,SF_RW2_BLOCK_BYTES);
 h.crc=c;
 int r=journal_put(s,&h,sizeof(h));
 if(!r)r=journal_put(s,data,SF_RW2_BLOCK_BYTES);
 if(r)return r;
 s->jcrc=sf_rw2_crc32c(s->jcrc,&h,sizeof(h));
 s->jcrc=sf_rw2_crc32c(s->jcrc,data,SF_RW2_BLOCK_BYTES);
 s->jcount++;
 return 0;
}
static int journal_begin(Sfrw2*s){
 memset(s->jbuf,0,sizeof(s->jbuf));
 s->jfill=s->jpos=s->jcount=0;
 s->jcrc=0;
 return 0;
}
static int journal_commit_block(Sfrw2*s){
 Sfrw2JournalHeader h;
 memset(&h,0,sizeof(h));
 h.magic=SF_RW2_JOURNAL_RECORD_MAGIC;h.type=SF_RW2_JOURNAL_RECORD_COMMIT;
 h.bytes=(uint16_t)s->jcount;h.seq=(uint32_t)s->journal_tail+1;
 h.target=(uint64_t)s->jpos+s->jfill;h.crc=s->jcrc;
 int r=journal_put(s,&h,sizeof(h));
 if(r)return r;
 if(s->jfill){r=journal_flush_block(s);if(r)return r;}
 return 0;
}
static int journal_read(Sfrw2*s,uint32_t off,void*out,uint32_t n){
 uint8_t*p=(uint8_t*)out;
 while(n){
  if(off>=SF_RW2_JOURNAL_BYTES)return SF_BAD_FORMAT;
  uint32_t block=SF_RW2_JOURNAL_FIRST+off/SF_RW2_BLOCK_BYTES;
  uint32_t in=off%SF_RW2_BLOCK_BYTES;
  if(block>=SF_RW2_JOURNAL_FIRST+SF_RW2_JOURNAL_BLOCKS)return SF_BAD_FORMAT;
  if(s->jblock_no!=block){
   int r=sf_rw2_dev_read(s,block,s->jblock);
   if(r)return r;
   s->jblock_no=block;
  }
  uint32_t take=SF_RW2_BLOCK_BYTES-in;
  if(take>n)take=n;
  memcpy(p,s->jblock+in,take);
  p+=take;off+=take;n-=take;
 }
 return 0;
}
int sf_rw2_journal_recover(Sfrw2*s){
 uint32_t off=0,count=0,crc=0,seq=0;
 int found=0;
 s->jblock_no=0xFFFFFFFFu;
 while(off+SF_RW2_JOURNAL_RECORD<=SF_RW2_JOURNAL_BYTES){
  Sfrw2JournalHeader h;
  if(journal_read(s,off,&h,sizeof(h)))break;
  if(h.magic!=SF_RW2_JOURNAL_RECORD_MAGIC)break;
  if(h.type==SF_RW2_JOURNAL_RECORD_DATA){
   if(h.bytes!=SF_RW2_BLOCK_BYTES)break;
   if(journal_read(s,off+sizeof(h),s->scratch,SF_RW2_BLOCK_BYTES))break;
   Sfrw2JournalHeader z=h;z.crc=0;
   uint32_t c=sf_rw2_crc32c(0,&z,sizeof(z));
   c=sf_rw2_crc32c(c,s->scratch,SF_RW2_BLOCK_BYTES);
   if(c!=h.crc)break;
   crc=sf_rw2_crc32c(crc,&h,sizeof(h));
   crc=sf_rw2_crc32c(crc,s->scratch,SF_RW2_BLOCK_BYTES);
   off+=sizeof(h)+SF_RW2_BLOCK_BYTES;
   count++;
   continue;
  }
  if(h.type==SF_RW2_JOURNAL_RECORD_COMMIT){
   if(h.crc!=crc||h.bytes!=count)break;
   seq=h.seq;found=1;
   break;
  }
  break;
 }
 if(!found)return 0;
 if(seq<=s->journal_tail)return 0;
 uint32_t p=0;
 for(uint32_t i=0;i<count;i++){
  Sfrw2JournalHeader h;
  if(journal_read(s,p,&h,sizeof(h)))return SF_BAD_FORMAT;
  if(h.type!=SF_RW2_JOURNAL_RECORD_DATA)return SF_BAD_FORMAT;
  if(journal_read(s,p+sizeof(h),s->scratch,SF_RW2_BLOCK_BYTES))return SF_BAD_FORMAT;
  int r=sf_rw2_dev_write(s,(uint32_t)h.target,s->scratch);
  if(r)return r;
  p+=sizeof(h)+SF_RW2_BLOCK_BYTES;
 }
 int r=sf_rw2_dev_flush(s);
 if(r)return r;
 s->journal_tail=seq;
 for(unsigned i=0;i<SF_RW2_META_CACHE;i++){s->node_cache[i].valid=0;s->dir_cache[i].valid=0;}
 for(unsigned i=0;i<SF_RW2_GROUP_CACHE;i++){s->bitmap_cache[i].valid=0;s->desc_cache[i].valid=0;}
 for(unsigned i=0;i<SF_RW2_INODE_CACHE;i++){s->inode_cache[i].valid=0;}
 r=sf_rw2_totals_scan(s);
 if(r)return r;
 r=sf_rw2_super_write(s);
 if(r)return r;
 return sf_rw2_dev_flush(s);
}

/* ---------------- 事务 ---------------- */
static int stage_slot_blocks(Sfrw2*s,Sfrw2BlockSlot*slots,unsigned n,int final){
 for(unsigned i=0;i<n;i++){
  if(!slots[i].valid||!slots[i].dirty)continue;
  int r=final?sf_rw2_dev_write(s,slots[i].block,slots[i].data)
              :journal_record(s,slots[i].block,slots[i].data);
  if(r)return r;
 }
 return 0;
}
static int stage_inode_blocks(Sfrw2*s,int final){
 uint32_t done[SF_RW2_TX_BLOCKS];uint32_t total=0;
 for(unsigned i=0;i<SF_RW2_INODE_CACHE;i++){
  if(!s->inode_cache[i].valid||!s->inode_cache[i].dirty)continue;
  uint32_t block=inode_block(s->inode_cache[i].ino);
  int seen=0;
  for(uint32_t j=0;j<total;j++)if(done[j]==block)seen=1;
  if(seen)continue;
  if(total>=SF_RW2_TX_BLOCKS)return SF_NO_SPACE;
  done[total++]=block;
  if(sf_rw2_dev_read(s,block,s->scratch2))return SF_DEVICE_GONE;
  for(unsigned k=0;k<SF_RW2_INODE_CACHE;k++){
   Sfrw2InodeSlot*slot=&s->inode_cache[k];
   if(!slot->valid||!slot->dirty||inode_block(slot->ino)!=block)continue;
   uint32_t idx=(slot->ino-1)%SF_RW2_INODES_PER_GROUP;
   memcpy(s->scratch2+(idx%SF_RW2_INODES_PER_BLOCK)*SF_RW2_INODE_BYTES,slot->data,SF_RW2_INODE_BYTES);
  }
  int r=final?sf_rw2_dev_write(s,block,s->scratch2):journal_record(s,block,s->scratch2);
  if(r)return r;
 }
 return 0;
}
int sf_rw2_tx_begin(Sfrw2*s){
 if(!s)return SF_INVALID;
 s->data_written=0;
 return journal_begin(s);
}
static void clear_dirty(Sfrw2*s){
 for(unsigned i=0;i<SF_RW2_META_CACHE;i++){s->node_cache[i].dirty=0;s->dir_cache[i].dirty=0;}
 for(unsigned i=0;i<SF_RW2_GROUP_CACHE;i++){s->bitmap_cache[i].dirty=0;s->desc_cache[i].dirty=0;}
 for(unsigned i=0;i<SF_RW2_INODE_CACHE;i++)s->inode_cache[i].dirty=0;
}
int sf_rw2_tx_commit(Sfrw2*s){
 if(!s)return SF_INVALID;
 if(s->data_written){
  int r=sf_rw2_dev_flush(s);
  if(r)return r;
 }
 journal_begin(s);
 int r=stage_slot_blocks(s,s->node_cache,SF_RW2_META_CACHE,0);
 if(!r)r=stage_slot_blocks(s,s->dir_cache,SF_RW2_META_CACHE,0);
 if(!r)r=stage_slot_blocks(s,s->bitmap_cache,SF_RW2_GROUP_CACHE,0);
 if(!r)r=stage_slot_blocks(s,s->desc_cache,SF_RW2_GROUP_CACHE,0);
 if(!r)r=stage_inode_blocks(s,0);
 if(r)return r;
 if(!s->jcount){s->data_written=0;return 0;}
 r=journal_commit_block(s);
 if(r)return r;
 r=sf_rw2_dev_flush(s);
 if(r)return r;
 r=stage_slot_blocks(s,s->node_cache,SF_RW2_META_CACHE,1);
 if(!r)r=stage_slot_blocks(s,s->dir_cache,SF_RW2_META_CACHE,1);
 if(!r)r=stage_slot_blocks(s,s->bitmap_cache,SF_RW2_GROUP_CACHE,1);
 if(!r)r=stage_slot_blocks(s,s->desc_cache,SF_RW2_GROUP_CACHE,1);
 if(!r)r=stage_inode_blocks(s,1);
 if(!r)r=sf_rw2_dev_flush(s);
 if(r)return r;
 s->journal_tail++;
 r=sf_rw2_super_write(s);
 if(r)return r;
 clear_dirty(s);
 s->data_written=0;
 return 0;
}
void sf_rw2_tx_abort(Sfrw2*s){
 if(!s)return;
 for(unsigned i=0;i<SF_RW2_META_CACHE;i++){s->node_cache[i].valid=0;s->dir_cache[i].valid=0;}
 for(unsigned i=0;i<SF_RW2_GROUP_CACHE;i++){s->bitmap_cache[i].valid=0;s->desc_cache[i].valid=0;}
 for(unsigned i=0;i<SF_RW2_INODE_CACHE;i++){s->inode_cache[i].valid=0;s->inode_cache[i].dirty=0;}
 s->data_written=0;
 sf_rw2_totals_scan(s);
}

/* ---------------- superblock ---------------- */
void sf_rw2_super_build(Sfrw2*s,uint8_t*out){
 memset(out,0,SF_RW2_BLOCK_BYTES);
 Sfrw2Super*sp=(Sfrw2Super*)out;
 memcpy(sp->magic,SF_RW2_MAGIC,8);
 sp->version=SF_RW2_VERSION;sp->block_bytes=SF_RW2_BLOCK_BYTES;
 sp->total_blocks=s->total_blocks;sp->group_count=s->group_count;
 sp->compat=0;
 sp->incompat=SF_RW2_FEATURE_EXTENT_TREE|SF_RW2_FEATURE_HASHED_DIR|SF_RW2_FEATURE_GROUPED_ALLOC;
 sp->ro=0;
 sp->journal_tail=s->journal_tail;sp->root_ino=SF_RW2_ROOT_INO;
 sp->free_blocks=s->free_blocks;sp->free_inodes=s->free_inodes;
 sp->state=1;
 sp->crc=sf_rw2_crc32c(0,out,96);
}
int sf_rw2_super_check(const uint8_t*raw,uint32_t*blocks,uint32_t*groups){
 const Sfrw2Super*sp=(const Sfrw2Super*)raw;
 if(memcmp(sp->magic,SF_RW2_MAGIC,8))return SF_BAD_FORMAT;
 if(sp->version!=SF_RW2_VERSION||sp->block_bytes!=SF_RW2_BLOCK_BYTES)return SF_BAD_FORMAT;
 if(sp->crc!=sf_rw2_crc32c(0,raw,96))return SF_BAD_FORMAT;
 if(sp->total_blocks<SF_RW2_MIN_BLOCKS||sp->total_blocks>SF_RW2_MAX_BLOCKS)return SF_BAD_FORMAT;
 if(sp->group_count!=group_count_for((uint32_t)sp->total_blocks))return SF_BAD_FORMAT;
 if(sp->group_count>SF_RW2_MAX_GROUPS)return SF_BAD_FORMAT;
 if(sp->incompat&~(SF_RW2_FEATURE_EXTENT_TREE|SF_RW2_FEATURE_HASHED_DIR|SF_RW2_FEATURE_GROUPED_ALLOC))
  return SF_BAD_FORMAT;
 if(sp->root_ino!=SF_RW2_ROOT_INO)return SF_BAD_FORMAT;
 if(blocks)*blocks=(uint32_t)sp->total_blocks;
 if(groups)*groups=(uint32_t)sp->group_count;
 return 0;
}
int sf_rw2_super_write(Sfrw2*s){
 sf_rw2_super_build(s,s->scratch);
 int r=sf_rw2_dev_write(s,0,s->scratch);
 if(!r)r=sf_rw2_dev_write(s,1,s->scratch);
 if(!r)r=sf_rw2_dev_flush(s);
 return r;
}
int sf_rw2_totals_scan(Sfrw2*s){
 uint64_t blocks=0,inodes=0;
 uint32_t desc_blocks=(s->group_count+63)/64;
 for(uint32_t b=0;b<desc_blocks;b++){
  uint8_t*data=sf_rw2_cache_block(s,SF_RW2_CACHE_DESC,SF_RW2_DESC_FIRST+b);
  if(!data)return SF_NO_SPACE;
  uint32_t here=s->group_count-b*64;
  if(here>64)here=64;
  for(uint32_t i=0;i<here;i++){
   Sfrw2GroupDesc*d=(Sfrw2GroupDesc*)(data+i*sizeof(Sfrw2GroupDesc));
   if(d->crc!=sf_rw2_crc32c(0,d,36))return SF_BAD_FORMAT;
   blocks+=d->free_blocks;inodes+=d->free_inodes;
  }
 }
 s->free_blocks=blocks;s->free_inodes=inodes;
 return 0;
}

static int writeback_dirty(Sfrw2*s){
 int r=stage_slot_blocks(s,s->node_cache,SF_RW2_META_CACHE,1);
 if(!r)r=stage_slot_blocks(s,s->dir_cache,SF_RW2_META_CACHE,1);
 if(!r)r=stage_slot_blocks(s,s->bitmap_cache,SF_RW2_GROUP_CACHE,1);
 if(!r)r=stage_slot_blocks(s,s->desc_cache,SF_RW2_GROUP_CACHE,1);
 if(!r)r=stage_inode_blocks(s,1);
 return r;
}
/* ---------------- 格式化 ---------------- */
int sf_rw2_format(Sfrw2*s,Sfrw2Dev dev,const Sfrw2FormatOptions*opt){
 if(!s||!opt||!dev.read||!dev.write||!dev.flush)return SF_INVALID;
 uint32_t blocks=opt->total_blocks;
 if(blocks<SF_RW2_MIN_BLOCKS||blocks>SF_RW2_MAX_BLOCKS)return SF_INVALID;
 if(group_count_for(blocks)>SF_RW2_MAX_GROUPS)return SF_INVALID;
 memset(s,0,sizeof(*s));
 s->dev=dev;s->total_blocks=blocks;s->group_count=group_count_for(blocks);
 s->journal_tail=0;s->jblock_no=0xFFFFFFFFu;
 /* 组描述符表：逐块构造 64 个描述符。 */
 uint32_t desc_blocks=(s->group_count+63)/64;
 for(uint32_t b=0;b<desc_blocks;b++){
  uint8_t*data=s->scratch2;
  memset(data,0,SF_RW2_BLOCK_BYTES);
  uint32_t here=s->group_count-b*64;
  if(here>64)here=64;
  for(uint32_t i=0;i<here;i++){
   uint32_t g=b*64+i;
   Sfrw2GroupDesc*d=(Sfrw2GroupDesc*)(data+i*sizeof(Sfrw2GroupDesc));
   uint32_t base=sf_rw2_group_base(g);
   d->data_bitmap=base+SF_RW2_DATA_BITMAP;
   d->inode_bitmap=base+SF_RW2_INODE_BITMAP;
   d->inode_table=base+SF_RW2_INODE_TABLE_FIRST;
   d->free_blocks=sf_rw2_group_data_blocks(s,g);
   d->free_inodes=SF_RW2_INODES_PER_GROUP;
   d->flags=SF_RW2_GROUP_UNINITIALIZED;
   d->crc=sf_rw2_crc32c(0,d,36);
  }
  int r=sf_rw2_dev_write(s,SF_RW2_DESC_FIRST+b,data);
  if(r)return r;
 }
 /* 每组的数据位图与 inode 位图清零。 */
 for(uint32_t g=0;g<s->group_count;g++){
  uint32_t base=sf_rw2_group_base(g);
  int r=sf_rw2_dev_write(s,base+SF_RW2_DATA_BITMAP,zero_block);
  if(!r)r=sf_rw2_dev_write(s,base+SF_RW2_INODE_BITMAP,zero_block);
  if(r)return r;
 }
 /* 日志区清零。 */
 for(uint32_t i=0;i<SF_RW2_JOURNAL_BLOCKS;i++){
  int r=sf_rw2_dev_write(s,SF_RW2_JOURNAL_FIRST+i,zero_block);
  if(r)return r;
 }
 /* 组 0 的 inode 表落零，并创建根目录 inode 与根叶。 */
 int r=group_zero_inode_table(s,0);
 if(r)return r;
 Sfrw2GroupDesc*d=0;
 if(sf_rw2_group(s,0,&d))return SF_BAD_FORMAT;
 d->flags&=(uint32_t)~SF_RW2_GROUP_UNINITIALIZED;
 /* 根 inode 占 inode 0，根目录叶占组 0 第一个数据块。 */
 uint8_t*bits=sf_rw2_cache_block(s,SF_RW2_CACHE_BITMAP,sf_rw2_group_base(0)+SF_RW2_INODE_BITMAP);
 if(!bits)return SF_NO_SPACE;
 bits[0]|=1u;
 bits=sf_rw2_cache_block(s,SF_RW2_CACHE_BITMAP,sf_rw2_group_base(0)+SF_RW2_DATA_BITMAP);
 if(!bits)return SF_NO_SPACE;
 bits[0]|=1u;
 d->free_inodes--;
 d->free_blocks--;
 sf_rw2_cache_dirty(s,SF_RW2_CACHE_BITMAP,sf_rw2_group_base(0)+SF_RW2_INODE_BITMAP);
 sf_rw2_cache_dirty(s,SF_RW2_CACHE_BITMAP,sf_rw2_group_base(0)+SF_RW2_DATA_BITMAP);
 group_dirty(s,0);
 uint32_t leaf=sf_rw2_group_base(0)+SF_RW2_DATA_FIRST;
 Sfrw2NodeHeader h;
 memset(&h,0,sizeof(h));
 memset(s->scratch,0,SF_RW2_BLOCK_BYTES);
 h.count=0;h.level=0;
 memcpy(s->scratch,&h,sizeof(h));
 h.crc=sf_rw2_crc32c(0,s->scratch,SF_RW2_BLOCK_BYTES);
 memcpy(s->scratch,&h,sizeof(h));
 r=sf_rw2_dev_write(s,leaf,s->scratch);
 if(r)return r;
 Sfrw2Inode root;
 memset(&root,0,sizeof(root));
 root.mode=SF_RW2_TYPE_DIR|0755u;root.links=2;root.uid=0;root.gid=0;
 root.size=0;root.blocks=1;
 root.dir_root=leaf;root.dir_depth=0;
 memset(s->scratch2,0,SF_RW2_BLOCK_BYTES);
 memcpy(s->scratch2,&root,sizeof(root));
 r=sf_rw2_dev_write(s,inode_block(SF_RW2_ROOT_INO),s->scratch2);
 if(r)return r;
 if((r=writeback_dirty(s)))return r;
 if((r=sf_rw2_totals_scan(s)))return r;
 if((r=sf_rw2_super_write(s)))return r;
 clear_dirty(s);
 return sf_rw2_dev_flush(s);
}

/* ---------------- 挂载 ---------------- */
int sf_rw2_mount(Sfrw2*s,Sfrw2Dev dev){
 if(!s||!dev.read||!dev.write||!dev.flush)return SF_INVALID;
 memset(s,0,sizeof(*s));
 s->dev=dev;s->jblock_no=0xFFFFFFFFu;
 int r=s->dev.read(s->dev.context,0,s->scratch);
 uint32_t blocks=0,groups=0;
 if(!r)r=sf_rw2_super_check(s->scratch,&blocks,&groups);
 if(r){
  r=s->dev.read(s->dev.context,1,s->scratch);
  if(r)return r;
  r=sf_rw2_super_check(s->scratch,&blocks,&groups);
  if(r)return r;
 }
 s->total_blocks=blocks;s->group_count=groups;
 s->journal_tail=((Sfrw2Super*)s->scratch)->journal_tail;
 TRACE("mount geom blocks=%u groups=%u tail=%llu\n",blocks,groups,(unsigned long long)s->journal_tail);
 /* 先回放日志：提交后的目标块可能尚未写全，描述符计数暂不可信。 */
 r=sf_rw2_journal_recover(s);
 TRACE("mount recover rc=%d tail=%llu\n",r,(unsigned long long)s->journal_tail);
 if(r)return r;
 r=sf_rw2_totals_scan(s);
 TRACE("mount totals rc=%d free_blocks=%llu free_inodes=%llu\n",r,(unsigned long long)s->free_blocks,(unsigned long long)s->free_inodes);
 if(r)return r;
 /* 崩溃可能使备份 superblock 停留在撕裂状态：以主副本为准重写两份。 */
 int repair=0;
 if(sf_rw2_dev_read(s,1,s->scratch2))repair=1;
 else{
  uint32_t bb=0,bg=0;
  if(sf_rw2_super_check(s->scratch2,&bb,&bg)||bb!=blocks||bg!=groups)repair=1;
 }
 if(repair){
  r=sf_rw2_super_write(s);
  if(r)return r;
 }
 Sfrw2Inode root;
 r=sf_rw2_inode_get(s,SF_RW2_ROOT_INO,&root);
 TRACE("mount root rc=%d mode=%o dir_root=%llu\n",r,root.mode,(unsigned long long)root.dir_root);
 if(r)return SF_BAD_FORMAT;
 if((root.mode&SF_RW2_TYPE_MASK)!=SF_RW2_TYPE_DIR)return SF_BAD_FORMAT;
 if(root.dir_root>=s->total_blocks)return SF_BAD_FORMAT;
 s->mounted=1;
 return 0;
}

/* ---------------- extent 映射 ---------------- */
static uint32_t extent_count(const Sfrw2Inode*in){
 if(in->flags&SF_RW2_INODE_EXTENTS_TREE){
  Sfrw2ExtentTree t;
  memcpy(&t,in->area,sizeof(t));
  return t.count;
 }
 for(uint32_t i=0;i<SF_RW2_INLINE_EXTENTS;i++){
  Sfrw2Extent e;
  memcpy(&e,in->area+i*SF_RW2_EXTENT_BYTES,sizeof(e));
  if(!e.count)return i;
 }
 return SF_RW2_INLINE_EXTENTS;
}
static int extent_collect(Sfrw2*s,uint32_t block,uint8_t level,uint32_t*count){
 uint8_t*data=sf_rw2_cache_block(s,SF_RW2_CACHE_NODE,block);
 if(!data)return SF_BAD_FORMAT;
 Sfrw2NodeHeader h;
 memcpy(&h,data,sizeof(h));
 if(h.level!=level)return SF_BAD_FORMAT;
 if(level==0){
  if(h.count>SF_RW2_EXTENT_LEAF_MAX)return SF_BAD_FORMAT;
  for(uint32_t i=0;i<h.count;i++){
   if(*count>=SF_RW2_MAX_EXTENTS)return SF_NO_SPACE;
   memcpy(&s->extents[(*count)++],data+sizeof(h)+i*SF_RW2_EXTENT_BYTES,SF_RW2_EXTENT_BYTES);
  }
  return 0;
 }
 if(h.count>SF_RW2_EXTENT_INTERNAL_MAX)return SF_BAD_FORMAT;
 for(uint32_t i=0;i<h.count;i++){
  Sfrw2ExtentKey k;
  memcpy(&k,data+sizeof(h)+i*sizeof(k),sizeof(k));
  int r=extent_collect(s,k.child,(uint8_t)(level-1),count);
  if(r)return r;
 }
 return 0;
}
int sf_rw2_extents(Sfrw2*s,const Sfrw2Inode*in,Sfrw2Extent**out,uint32_t*count){
 if(!s||!in||!out||!count)return SF_INVALID;
 uint32_t n=extent_count(in);
 if(n>SF_RW2_MAX_EXTENTS)return SF_NO_SPACE;
 if(in->flags&SF_RW2_INODE_EXTENTS_TREE){
  if(!n){*out=s->extents;*count=0;return 0;}
  Sfrw2ExtentTree t;
  memcpy(&t,in->area,sizeof(t));
  uint32_t got=0;
  int r=extent_collect(s,(uint32_t)t.root,t.depth,&got);
  if(r)return r;
  *out=s->extents;*count=got;
  return 0;
 }
 for(uint32_t i=0;i<n;i++)
  memcpy(&s->extents[i],in->area+i*SF_RW2_EXTENT_BYTES,SF_RW2_EXTENT_BYTES);
 *out=s->extents;*count=n;
 return 0;
}

typedef struct { uint32_t block; uint32_t logical; } ExtSplit;

static void extent_node_crc(uint8_t*data){
 Sfrw2NodeHeader h;
 memcpy(&h,data,sizeof(h));
 h.crc=0;
 memcpy(data,&h,sizeof(h));
 h.crc=sf_rw2_crc32c(0,data,SF_RW2_BLOCK_BYTES);
 memcpy(data,&h,sizeof(h));
}
static int extent_node_new(Sfrw2*s,uint32_t prefer,uint8_t level,uint32_t*block){
 uint32_t start=0,count=0;
 int r=sf_rw2_alloc(s,prefer,1,&start,&count);
 if(r)return r;
 memset(s->scratch,0,SF_RW2_BLOCK_BYTES);
 Sfrw2NodeHeader h;
 memset(&h,0,sizeof(h));
 h.level=level;
 memcpy(s->scratch,&h,sizeof(h));
 extent_node_crc(s->scratch);
 r=sf_rw2_dev_write(s,start,s->scratch);
 if(r)return r;
 *block=start;
 return 0;
}
static int extent_insert_rec(Sfrw2*s,uint32_t block,uint8_t level,const Sfrw2Extent*e,ExtSplit*split,uint32_t prefer){
 uint8_t*data=sf_rw2_cache_block(s,SF_RW2_CACHE_NODE,block);
 if(!data)return SF_BAD_FORMAT;
 Sfrw2NodeHeader h;
 memcpy(&h,data,sizeof(h));
 split->block=0;
 if(level==0){
  Sfrw2Extent items[SF_RW2_EXTENT_LEAF_MAX+1];
  if(h.count>SF_RW2_EXTENT_LEAF_MAX)return SF_BAD_FORMAT;
  uint32_t n=h.count,pos=0;
  memcpy(items,data+sizeof(h),n*SF_RW2_EXTENT_BYTES);
  while(pos<n&&items[pos].logical<e->logical)pos++;
  if(pos<n&&items[pos].logical==e->logical)items[pos]=*e;
  else{
   for(uint32_t i=n;i>pos;i--)items[i]=items[i-1];
   items[pos]=*e;n++;
  }
  if(n<=SF_RW2_EXTENT_LEAF_MAX){
   h.count=(uint16_t)n;
   memcpy(data,&h,sizeof(h));
   memcpy(data+sizeof(h),items,n*SF_RW2_EXTENT_BYTES);
   memset(data+sizeof(h)+n*SF_RW2_EXTENT_BYTES,0,
          SF_RW2_BLOCK_BYTES-sizeof(h)-n*SF_RW2_EXTENT_BYTES);
   extent_node_crc(data);
   sf_rw2_cache_dirty(s,SF_RW2_CACHE_NODE,block);
   return 0;
  }
  uint32_t half=n/2;
  if(half==0)return SF_NO_SPACE;
  uint32_t nb=0;
  int r=extent_node_new(s,prefer,0,&nb);
  if(r)return r;
  uint8_t*ndata=sf_rw2_cache_block(s,SF_RW2_CACHE_NODE,nb);
  if(!ndata)return SF_NO_SPACE;
  Sfrw2NodeHeader nh;
  memset(&nh,0,sizeof(nh));
  nh.count=(uint16_t)(n-half);nh.level=0;
  nh.prev=block;nh.next=h.next;
  memcpy(ndata,&nh,sizeof(nh));
  memcpy(ndata+sizeof(nh),items+half,(n-half)*SF_RW2_EXTENT_BYTES);
  memset(ndata+sizeof(nh)+(n-half)*SF_RW2_EXTENT_BYTES,0,
         SF_RW2_BLOCK_BYTES-sizeof(nh)-(n-half)*SF_RW2_EXTENT_BYTES);
  extent_node_crc(ndata);
  sf_rw2_cache_dirty(s,SF_RW2_CACHE_NODE,nb);
  if(h.next){
   uint8_t*next=sf_rw2_cache_block(s,SF_RW2_CACHE_NODE,h.next);
   if(next){
    Sfrw2NodeHeader nx;
    memcpy(&nx,next,sizeof(nx));
    nx.prev=nb;memcpy(next,&nx,sizeof(nx));
    extent_node_crc(next);
    sf_rw2_cache_dirty(s,SF_RW2_CACHE_NODE,h.next);
   }
  }
  h.count=(uint16_t)half;h.next=nb;
  memcpy(data,&h,sizeof(h));
  memcpy(data+sizeof(h),items,half*SF_RW2_EXTENT_BYTES);
  memset(data+sizeof(h)+half*SF_RW2_EXTENT_BYTES,0,
         SF_RW2_BLOCK_BYTES-sizeof(h)-half*SF_RW2_EXTENT_BYTES);
  extent_node_crc(data);
  sf_rw2_cache_dirty(s,SF_RW2_CACHE_NODE,block);
  split->block=nb;split->logical=items[half].logical;
  return 0;
 }
 Sfrw2ExtentKey keys[SF_RW2_EXTENT_INTERNAL_MAX+1];
 if(h.count>SF_RW2_EXTENT_INTERNAL_MAX)return SF_BAD_FORMAT;
 uint32_t n=h.count;
 memcpy(keys,data+sizeof(h),n*sizeof(Sfrw2ExtentKey));
 uint32_t pos=n?n-1:0;
 while(pos>0&&keys[pos].logical>e->logical)pos--;
 ExtSplit child;
 int r=extent_insert_rec(s,keys[pos].child,(uint8_t)(level-1),e,&child,prefer);
 if(r)return r;
 if(!child.block)return 0;
 uint32_t at=pos+1;
 for(uint32_t i=n;i>at;i--)keys[i]=keys[i-1];
 keys[at].logical=child.logical;keys[at].child=child.block;
 n++;
 if(n<=SF_RW2_EXTENT_INTERNAL_MAX){
  h.count=(uint16_t)n;
  memcpy(data,&h,sizeof(h));
  memcpy(data+sizeof(h),keys,n*sizeof(Sfrw2ExtentKey));
  memset(data+sizeof(h)+n*sizeof(Sfrw2ExtentKey),0,
         SF_RW2_BLOCK_BYTES-sizeof(h)-n*sizeof(Sfrw2ExtentKey));
  extent_node_crc(data);
  sf_rw2_cache_dirty(s,SF_RW2_CACHE_NODE,block);
  return 0;
 }
 uint32_t half=n/2;
 if(!half)return SF_NO_SPACE;
 uint32_t nb=0;
 r=extent_node_new(s,prefer,(uint8_t)level,&nb);
 if(r)return r;
 uint8_t*ndata=sf_rw2_cache_block(s,SF_RW2_CACHE_NODE,nb);
 if(!ndata)return SF_NO_SPACE;
 Sfrw2NodeHeader nh;
 memset(&nh,0,sizeof(nh));
 nh.count=(uint16_t)(n-half);nh.level=level;
 nh.prev=block;nh.next=h.next;
 memcpy(ndata,&nh,sizeof(nh));
 memcpy(ndata+sizeof(nh),keys+half,(n-half)*sizeof(Sfrw2ExtentKey));
 memset(ndata+sizeof(nh)+(n-half)*sizeof(Sfrw2ExtentKey),0,
        SF_RW2_BLOCK_BYTES-sizeof(nh)-(n-half)*sizeof(Sfrw2ExtentKey));
 extent_node_crc(ndata);
 sf_rw2_cache_dirty(s,SF_RW2_CACHE_NODE,nb);
 h.count=(uint16_t)half;h.next=nb;
 memcpy(data,&h,sizeof(h));
 memcpy(data+sizeof(h),keys,half*sizeof(Sfrw2ExtentKey));
 memset(data+sizeof(h)+half*sizeof(Sfrw2ExtentKey),0,
        SF_RW2_BLOCK_BYTES-sizeof(h)-half*sizeof(Sfrw2ExtentKey));
 extent_node_crc(data);
 sf_rw2_cache_dirty(s,SF_RW2_CACHE_NODE,block);
 split->block=nb;split->logical=keys[half].logical;
 return 0;
}
int sf_rw2_extent_add(Sfrw2*s,Sfrw2Inode*in,uint32_t prefer,uint32_t logical,uint32_t physical,uint32_t count){
 if(!s||!in||!count)return SF_INVALID;
 Sfrw2Extent e;
 e.logical=logical;e.count=(uint16_t)count;e.flags=0;e.physical=physical;
 if(!(in->flags&SF_RW2_INODE_EXTENTS_TREE)){
  uint32_t n=extent_count(in);
  if(n<SF_RW2_INLINE_EXTENTS){
   memcpy(in->area+n*SF_RW2_EXTENT_BYTES,&e,sizeof(e));
   return 0;
  }
  uint32_t root=0;
  int r=extent_node_new(s,prefer,0,&root);
  if(r)return r;
  uint8_t*data=sf_rw2_cache_block(s,SF_RW2_CACHE_NODE,root);
  if(!data)return SF_NO_SPACE;
  Sfrw2NodeHeader h;
  memcpy(&h,data,sizeof(h));
  h.count=(uint16_t)n;
  memcpy(data,&h,sizeof(h));
  memcpy(data+sizeof(h),in->area,n*SF_RW2_EXTENT_BYTES);
  memset(data+sizeof(h)+n*SF_RW2_EXTENT_BYTES,0,
         SF_RW2_BLOCK_BYTES-sizeof(h)-n*SF_RW2_EXTENT_BYTES);
  extent_node_crc(data);
  sf_rw2_cache_dirty(s,SF_RW2_CACHE_NODE,root);
  Sfrw2ExtentTree t;
  memset(&t,0,sizeof(t));
  t.root=root;t.depth=0;t.count=(uint16_t)n;
  memset(in->area,0,sizeof(in->area));
  memcpy(in->area,&t,sizeof(t));
  in->flags|=SF_RW2_INODE_EXTENTS_TREE;
 }
 Sfrw2ExtentTree t;
 memcpy(&t,in->area,sizeof(t));
 ExtSplit split;
 int r=extent_insert_rec(s,(uint32_t)t.root,t.depth,&e,&split,0);
 if(r)return r;
 if(split.block){
  uint32_t root=0;
  r=extent_node_new(s,0,(uint8_t)(t.depth+1),&root);
  if(r)return r;
  uint8_t*data=sf_rw2_cache_block(s,SF_RW2_CACHE_NODE,root);
  if(!data)return SF_NO_SPACE;
  Sfrw2NodeHeader h;
  memset(&h,0,sizeof(h));
  h.count=2;h.level=(uint8_t)(t.depth+1);
  uint8_t*rdata=sf_rw2_cache_block(s,SF_RW2_CACHE_NODE,(uint32_t)t.root);
  if(!rdata)return SF_BAD_FORMAT;
  Sfrw2ExtentKey first;
  memcpy(&first,rdata+sizeof(Sfrw2NodeHeader),sizeof(first));
  Sfrw2ExtentKey keys[2];
  keys[0].logical=first.logical;keys[0].child=(uint32_t)t.root;
  keys[1].logical=split.logical;keys[1].child=split.block;
  memcpy(data,&h,sizeof(h));
  memcpy(data+sizeof(h),keys,sizeof(keys));
  extent_node_crc(data);
  sf_rw2_cache_dirty(s,SF_RW2_CACHE_NODE,root);
  t.root=root;t.depth=(uint8_t)(t.depth+1);
 }
 t.count=(uint16_t)(t.count+1);
 memcpy(in->area,&t,sizeof(t));
 (void)prefer;
 return 0;
}
static int extent_drop_rec(Sfrw2*s,uint32_t block,uint8_t level,uint32_t keep,uint32_t*freed,uint32_t*left){
 uint8_t*data=sf_rw2_cache_block(s,SF_RW2_CACHE_NODE,block);
 if(!data)return SF_BAD_FORMAT;
 Sfrw2NodeHeader h;
 memcpy(&h,data,sizeof(h));
 if(h.level!=level)return SF_BAD_FORMAT;
 if(level){
  for(uint32_t i=0;i<h.count;i++){
   Sfrw2ExtentKey k;
   memcpy(&k,data+sizeof(h)+i*sizeof(k),sizeof(k));
   int r=extent_drop_rec(s,k.child,(uint8_t)(level-1),keep,freed,left);
   if(r)return r;
  }
  return 0;
 }
 Sfrw2Extent items[SF_RW2_EXTENT_LEAF_MAX];
 uint32_t n=h.count,kept=0;
 memcpy(items,data+sizeof(h),n*SF_RW2_EXTENT_BYTES);
 for(uint32_t i=0;i<n;i++){
  Sfrw2Extent e=items[i];
  uint32_t end=e.logical+e.count;
  if(e.logical>=keep){
   int r=sf_rw2_free(s,e.physical,e.count);if(r)return r;
   (*freed)+=e.count;
   continue;
  }
  if(end>keep){
   uint32_t drop=end-keep;
   int r=sf_rw2_free(s,e.physical+e.count-drop,drop);if(r)return r;
   (*freed)+=drop;
   e.count=(uint16_t)(e.count-drop);
  }
  items[kept++]=e;
  (*left)+=e.count;
 }
 h.count=(uint16_t)kept;
 memcpy(data,&h,sizeof(h));
 memcpy(data+sizeof(h),items,kept*SF_RW2_EXTENT_BYTES);
 memset(data+sizeof(h)+kept*SF_RW2_EXTENT_BYTES,0,
        SF_RW2_BLOCK_BYTES-sizeof(h)-kept*SF_RW2_EXTENT_BYTES);
 extent_node_crc(data);
 sf_rw2_cache_dirty(s,SF_RW2_CACHE_NODE,block);
 return 0;
}
/* 释放一棵 extent 树的全部分配块（数据块由 extent_truncate 处理）。 */
static int extent_free_rec(Sfrw2*s,uint32_t block,uint8_t level){
 uint8_t*data=sf_rw2_cache_block(s,SF_RW2_CACHE_NODE,block);
 if(!data)return SF_BAD_FORMAT;
 Sfrw2NodeHeader h;
 memcpy(&h,data,sizeof(h));
 if(h.level!=level)return SF_BAD_FORMAT;
 if(level){
  if(h.count>SF_RW2_EXTENT_INTERNAL_MAX)return SF_BAD_FORMAT;
  for(uint32_t i=0;i<h.count;i++){
   Sfrw2ExtentKey k;
   memcpy(&k,data+sizeof(h)+i*sizeof(k),sizeof(k));
   int r=extent_free_rec(s,k.child,(uint8_t)(level-1));
   if(r)return r;
  }
 }
 return sf_rw2_free(s,block,1);
}
int sf_rw2_extent_free_tree(Sfrw2*s,Sfrw2Inode*in){
 if(!s||!in)return SF_INVALID;
 Sfrw2ExtentTree t;
 memcpy(&t,in->area,sizeof(t));
 if(!t.root)return 0;
 if(t.depth>4||t.root>=s->total_blocks)return SF_BAD_FORMAT;
 return extent_free_rec(s,(uint32_t)t.root,t.depth);
}
int sf_rw2_extent_truncate(Sfrw2*s,Sfrw2Inode*in,uint32_t keep_blocks,uint32_t*kept_count){
 if(!s||!in||!kept_count)return SF_INVALID;
 uint32_t freed=0,left=0;
 if(in->flags&SF_RW2_INODE_EXTENTS_TREE){
  Sfrw2ExtentTree t;
  memcpy(&t,in->area,sizeof(t));
  int r=extent_drop_rec(s,(uint32_t)t.root,t.depth,keep_blocks,&freed,&left);
  if(r)return r;
  uint32_t n=0;
  r=extent_collect(s,(uint32_t)t.root,t.depth,&n);
  if(r)return r;
  t.count=(uint16_t)n;
  memcpy(in->area,&t,sizeof(t));
  *kept_count=n;
  return 0;
 }
 Sfrw2Extent out[SF_RW2_INLINE_EXTENTS];
 uint32_t n=extent_count(in),kept=0;
 for(uint32_t i=0;i<n;i++){
  Sfrw2Extent e;
  memcpy(&e,in->area+i*SF_RW2_EXTENT_BYTES,sizeof(e));
  uint32_t end=e.logical+e.count;
  if(e.logical>=keep_blocks){
   int r=sf_rw2_free(s,e.physical,e.count);if(r)return r;
   continue;
  }
  if(end>keep_blocks){
   uint32_t drop=end-keep_blocks;
   int r=sf_rw2_free(s,e.physical+e.count-drop,drop);if(r)return r;
   e.count=(uint16_t)(e.count-drop);
  }
  out[kept++]=e;
 }
 memset(in->area,0,sizeof(in->area));
 memcpy(in->area,out,kept*SF_RW2_EXTENT_BYTES);
 *kept_count=kept;
 return 0;
}

/* ---------------- 哈希目录 B+tree ---------------- */
static int keycmp(uint32_t ha,const char*a,uint32_t hb,const char*b){
 if(ha!=hb)return ha<hb?-1:1;
 size_t la=strlen(a),lb=strlen(b);
 size_t n=la<lb?la:lb;
 int c=memcmp(a,b,n);
 if(c)return c<0?-1:1;
 return la<lb?-1:(la>lb?1:0);
}
static int dir_node_valid(const uint8_t*data,uint8_t level){
 Sfrw2NodeHeader h;
 memcpy(&h,data,sizeof(h));
 if(h.level!=level||h.count>SF_RW2_DIR_ENTRIES_MAX)return 0;
 Sfrw2NodeHeader z=h;
 z.crc=0;
 uint8_t copy[SF_RW2_BLOCK_BYTES];
 memcpy(copy,data,SF_RW2_BLOCK_BYTES);
 memcpy(copy,&z,sizeof(z));
 return h.crc==sf_rw2_crc32c(0,copy,SF_RW2_BLOCK_BYTES);
}
static void dir_node_crc(uint8_t*data){
 Sfrw2NodeHeader h;
 memcpy(&h,data,sizeof(h));
 h.crc=0;
 memcpy(data,&h,sizeof(h));
 h.crc=sf_rw2_crc32c(0,data,SF_RW2_BLOCK_BYTES);
 memcpy(data,&h,sizeof(h));
}
static int dir_node_new(Sfrw2*s,uint32_t prefer,uint8_t level,uint32_t*block){
 uint32_t start=0,count=0;
 int r=sf_rw2_alloc(s,prefer,1,&start,&count);
 if(r)return r;
 memset(s->scratch,0,SF_RW2_BLOCK_BYTES);
 Sfrw2NodeHeader h;
 memset(&h,0,sizeof(h));
 h.level=level;
 memcpy(s->scratch,&h,sizeof(h));
 dir_node_crc(s->scratch);
 r=sf_rw2_dev_write(s,start,s->scratch);
 if(r)return r;
 *block=start;
 return 0;
}
static int dir_root_of(Sfrw2*s,uint32_t dir,uint32_t*root,uint8_t*depth){
 Sfrw2Inode di;
 int r=sf_rw2_inode_get(s,dir,&di);
 if(r)return r;
 if((di.mode&SF_RW2_TYPE_MASK)!=SF_RW2_TYPE_DIR)return SF_NOT_FOUND;
 *root=(uint32_t)di.dir_root;*depth=di.dir_depth;
 return 0;
}
static int dir_find_at(Sfrw2*s,uint32_t root,uint8_t depth,uint32_t hash,const char*name,uint32_t*ino,uint8_t*type){
 uint32_t block=root;uint8_t level=depth;
 while(level){
  uint8_t*data=sf_rw2_cache_block(s,SF_RW2_CACHE_DIR,block);
  if(!data||!dir_node_valid(data,level))return SF_BAD_FORMAT;
  Sfrw2NodeHeader h;
  memcpy(&h,data,sizeof(h));
  uint32_t pos=0;
  for(uint32_t i=0;i<h.count;i++){
   Sfrw2DirKey k;
   memcpy(&k,data+sizeof(h)+i*SF_RW2_DIR_ENTRY_BYTES,sizeof(k));
   char key[SF_RW2_NAME_MAX+1];
   uint32_t len=k.name_len<=SF_RW2_NAME_MAX?k.name_len:SF_RW2_NAME_MAX;
   memcpy(key,k.name,len);key[len]=0;
   if(keycmp(k.hash,key,hash,name)<=0)pos=i;else break;
  }
  Sfrw2DirKey k;
  memcpy(&k,data+sizeof(h)+pos*SF_RW2_DIR_ENTRY_BYTES,sizeof(k));
  block=k.child;level--;
 }
 uint8_t*data=sf_rw2_cache_block(s,SF_RW2_CACHE_DIR,block);
 if(!data||!dir_node_valid(data,0))return SF_BAD_FORMAT;
 Sfrw2NodeHeader h;
 memcpy(&h,data,sizeof(h));
 for(uint32_t i=0;i<h.count;i++){
  Sfrw2DirEntry e;
  memcpy(&e,data+sizeof(h)+i*SF_RW2_DIR_ENTRY_BYTES,sizeof(e));
  if(e.hash!=hash)continue;
  char key[SF_RW2_NAME_MAX+1];
  uint32_t len=e.name_len<=SF_RW2_NAME_MAX?e.name_len:SF_RW2_NAME_MAX;
  memcpy(key,e.name,len);key[len]=0;
  if(!strcmp(key,name)){
   if(ino)*ino=e.ino;
   if(type)*type=e.type;
   return 0;
  }
 }
 return SF_NOT_FOUND;
}
int sf_rw2_dir_find(Sfrw2*s,uint32_t dir,const char*name,uint32_t*ino,uint8_t*type){
 if(!s||!name)return SF_INVALID;
 uint32_t root=0;uint8_t depth=0;
 int r=dir_root_of(s,dir,&root,&depth);
 if(r)return r;
 return dir_find_at(s,root,depth,sf_rw2_hash(name,strlen(name)),name,ino,type);
}
typedef struct { int split; uint32_t block; uint32_t hash; char name[SF_RW2_NAME_MAX+1]; } DirSplit;
static int dir_insert_rec(Sfrw2*s,uint32_t block,uint8_t level,const Sfrw2DirEntry*entry,DirSplit*split,uint32_t prefer){
 uint8_t*data=sf_rw2_cache_block(s,SF_RW2_CACHE_DIR,block);
 if(!data||!dir_node_valid(data,level))return SF_BAD_FORMAT;
 Sfrw2NodeHeader h;
 memcpy(&h,data,sizeof(h));
 split->split=0;
 char ename[SF_RW2_NAME_MAX+1];
 uint32_t elen=entry->name_len<=SF_RW2_NAME_MAX?entry->name_len:SF_RW2_NAME_MAX;
 memcpy(ename,entry->name,elen);ename[elen]=0;
 if(level==0){
  Sfrw2DirEntry items[SF_RW2_DIR_ENTRIES_MAX+1];
  uint32_t n=h.count,pos=0;
  memcpy(items,data+sizeof(h),n*SF_RW2_DIR_ENTRY_BYTES);
  while(pos<n){
   Sfrw2DirEntry e=items[pos];
   char key[SF_RW2_NAME_MAX+1];
   uint32_t len=e.name_len<=SF_RW2_NAME_MAX?e.name_len:SF_RW2_NAME_MAX;
   memcpy(key,e.name,len);key[len]=0;
   if(keycmp(e.hash,key,entry->hash,ename)<0)pos++;else break;
  }
  if(pos<n&&items[pos].hash==entry->hash){
   Sfrw2DirEntry e=items[pos];
   char key[SF_RW2_NAME_MAX+1];
   uint32_t len=e.name_len<=SF_RW2_NAME_MAX?e.name_len:SF_RW2_NAME_MAX;
   memcpy(key,e.name,len);key[len]=0;
   if(!strcmp(key,ename))return SF_BAD_FORMAT;
  }
  for(uint32_t i=n;i>pos;i--)items[i]=items[i-1];
  items[pos]=*entry;n++;
  if(n<=SF_RW2_DIR_ENTRIES_MAX){
   h.count=(uint16_t)n;
   memcpy(data,&h,sizeof(h));
   memcpy(data+sizeof(h),items,n*SF_RW2_DIR_ENTRY_BYTES);
   memset(data+sizeof(h)+n*SF_RW2_DIR_ENTRY_BYTES,0,
          SF_RW2_BLOCK_BYTES-sizeof(h)-n*SF_RW2_DIR_ENTRY_BYTES);
   dir_node_crc(data);
   sf_rw2_cache_dirty(s,SF_RW2_CACHE_DIR,block);
   return 0;
  }
  uint32_t half=n/2;
  if(!half)return SF_NO_SPACE;
  uint32_t nb=0;
  int r=dir_node_new(s,prefer,0,&nb);
  if(r)return r;
  uint8_t*ndata=sf_rw2_cache_block(s,SF_RW2_CACHE_DIR,nb);
  if(!ndata)return SF_NO_SPACE;
  Sfrw2NodeHeader nh;
  memset(&nh,0,sizeof(nh));
  nh.count=(uint16_t)(n-half);nh.level=0;
  nh.prev=block;nh.next=h.next;
  memcpy(ndata,&nh,sizeof(nh));
  memcpy(ndata+sizeof(nh),items+half,(n-half)*SF_RW2_DIR_ENTRY_BYTES);
  memset(ndata+sizeof(nh)+(n-half)*SF_RW2_DIR_ENTRY_BYTES,0,
         SF_RW2_BLOCK_BYTES-sizeof(nh)-(n-half)*SF_RW2_DIR_ENTRY_BYTES);
  dir_node_crc(ndata);
  sf_rw2_cache_dirty(s,SF_RW2_CACHE_DIR,nb);
  if(h.next){
   uint8_t*next=sf_rw2_cache_block(s,SF_RW2_CACHE_DIR,h.next);
   if(next){
    Sfrw2NodeHeader nx;
    memcpy(&nx,next,sizeof(nx));
    nx.prev=nb;memcpy(next,&nx,sizeof(nx));
    dir_node_crc(next);
    sf_rw2_cache_dirty(s,SF_RW2_CACHE_DIR,h.next);
   }
  }
  h.count=(uint16_t)half;h.next=nb;
  memcpy(data,&h,sizeof(h));
  memcpy(data+sizeof(h),items,half*SF_RW2_DIR_ENTRY_BYTES);
  memset(data+sizeof(h)+half*SF_RW2_DIR_ENTRY_BYTES,0,
         SF_RW2_BLOCK_BYTES-sizeof(h)-half*SF_RW2_DIR_ENTRY_BYTES);
  dir_node_crc(data);
  sf_rw2_cache_dirty(s,SF_RW2_CACHE_DIR,block);
  Sfrw2DirEntry first=items[half];
  split->split=1;split->block=nb;split->hash=first.hash;
  uint32_t len=first.name_len<=SF_RW2_NAME_MAX?first.name_len:SF_RW2_NAME_MAX;
  memcpy(split->name,first.name,len);split->name[len]=0;
  return 0;
 }
 Sfrw2DirKey keys[SF_RW2_DIR_ENTRIES_MAX+1];
 uint32_t n=h.count,pos=0;
 memcpy(keys,data+sizeof(h),n*SF_RW2_DIR_ENTRY_BYTES);
 for(uint32_t i=0;i<n;i++){
  char key[SF_RW2_NAME_MAX+1];
  uint32_t len=keys[i].name_len<=SF_RW2_NAME_MAX?keys[i].name_len:SF_RW2_NAME_MAX;
  memcpy(key,keys[i].name,len);key[len]=0;
  if(keycmp(keys[i].hash,key,entry->hash,ename)<=0)pos=i;else break;
 }
 TRACE("route block=%u level=%u n=%u entry=%s h=%08x pos=%u\n",block,level,n,ename,entry->hash,pos);
 int min_changed=0;
 if(pos==0){
  char k0[SF_RW2_NAME_MAX+1];
  uint32_t l0=keys[0].name_len<=SF_RW2_NAME_MAX?keys[0].name_len:SF_RW2_NAME_MAX;
  memcpy(k0,keys[0].name,l0);k0[l0]=0;
  if(keycmp(keys[0].hash,k0,entry->hash,ename)>0){
   /* 新键小于当前最小分界：左端子树叶的最小值变为该键。 */
   keys[0].hash=entry->hash;
   keys[0].name_len=(uint8_t)strlen(ename);
   keys[0].reserved=0;keys[0].flags=0;
   memset(keys[0].name,0,SF_RW2_NAME_MAX);
   memcpy(keys[0].name,ename,strlen(ename));
   memset(keys[0].pad,0,sizeof(keys[0].pad));
   min_changed=1;
  }
 }
 DirSplit child;
 int r=dir_insert_rec(s,keys[pos].child,(uint8_t)(level-1),entry,&child,prefer);
 if(r)return r;
 if(!child.split){
  if(min_changed){
   h.count=(uint16_t)n;
   memcpy(data,&h,sizeof(h));
   memcpy(data+sizeof(h),keys,n*SF_RW2_DIR_ENTRY_BYTES);
   dir_node_crc(data);
   sf_rw2_cache_dirty(s,SF_RW2_CACHE_DIR,block);
  }
  return 0;
 }
 TRACE("dir split child=%u into=%u sep=%s hash=%08x parent=%u level=%u pos=%u n=%u\n",
       keys[pos].child,child.block,child.name,child.hash,block,level,pos,n);
 uint32_t at=pos+1;
 for(uint32_t i=n;i>at;i--)keys[i]=keys[i-1];
 keys[at].hash=child.hash;keys[at].name_len=(uint8_t)strlen(child.name);
 keys[at].reserved=0;keys[at].flags=0;keys[at].child=child.block;
 memset(keys[at].name,0,SF_RW2_NAME_MAX);
 memcpy(keys[at].name,child.name,strlen(child.name));
 memset(keys[at].pad,0,sizeof(keys[at].pad));
 n++;
 if(n<=SF_RW2_DIR_ENTRIES_MAX){
  h.count=(uint16_t)n;
  memcpy(data,&h,sizeof(h));
  memcpy(data+sizeof(h),keys,n*SF_RW2_DIR_ENTRY_BYTES);
  memset(data+sizeof(h)+n*SF_RW2_DIR_ENTRY_BYTES,0,
         SF_RW2_BLOCK_BYTES-sizeof(h)-n*SF_RW2_DIR_ENTRY_BYTES);
  dir_node_crc(data);
  sf_rw2_cache_dirty(s,SF_RW2_CACHE_DIR,block);
  return 0;
 }
 uint32_t half=n/2;
 if(!half)return SF_NO_SPACE;
 uint32_t nb=0;
 r=dir_node_new(s,prefer,(uint8_t)level,&nb);
 if(r)return r;
 uint8_t*ndata=sf_rw2_cache_block(s,SF_RW2_CACHE_DIR,nb);
 if(!ndata)return SF_NO_SPACE;
 Sfrw2NodeHeader nh;
 memset(&nh,0,sizeof(nh));
 nh.count=(uint16_t)(n-half);nh.level=level;
 nh.prev=block;nh.next=h.next;
 memcpy(ndata,&nh,sizeof(nh));
 memcpy(ndata+sizeof(nh),keys+half,(n-half)*SF_RW2_DIR_ENTRY_BYTES);
 memset(ndata+sizeof(nh)+(n-half)*SF_RW2_DIR_ENTRY_BYTES,0,
        SF_RW2_BLOCK_BYTES-sizeof(nh)-(n-half)*SF_RW2_DIR_ENTRY_BYTES);
 dir_node_crc(ndata);
 sf_rw2_cache_dirty(s,SF_RW2_CACHE_DIR,nb);
 h.count=(uint16_t)half;h.next=nb;
 memcpy(data,&h,sizeof(h));
 memcpy(data+sizeof(h),keys,half*SF_RW2_DIR_ENTRY_BYTES);
 memset(data+sizeof(h)+half*SF_RW2_DIR_ENTRY_BYTES,0,
        SF_RW2_BLOCK_BYTES-sizeof(h)-half*SF_RW2_DIR_ENTRY_BYTES);
 dir_node_crc(data);
 sf_rw2_cache_dirty(s,SF_RW2_CACHE_DIR,block);
 Sfrw2DirKey first=keys[half];
 split->split=1;split->block=nb;split->hash=first.hash;
 uint32_t len=first.name_len<=SF_RW2_NAME_MAX?first.name_len:SF_RW2_NAME_MAX;
 memcpy(split->name,first.name,len);split->name[len]=0;
 return 0;
}
int sf_rw2_dir_insert(Sfrw2*s,uint32_t dir,const char*name,uint32_t ino,uint8_t type){
 if(!s||!name||!*name)return SF_INVALID;
 uint32_t root=0;uint8_t depth=0;
 int r=dir_root_of(s,dir,&root,&depth);
 if(r)return r;
 Sfrw2DirEntry entry;
 memset(&entry,0,sizeof(entry));
 size_t len=strlen(name);
 if(len>SF_RW2_NAME_MAX)return SF_INVALID;
 entry.ino=ino;entry.hash=sf_rw2_hash(name,len);
 entry.type=type;entry.name_len=(uint8_t)len;
 memcpy(entry.name,name,len);
 DirSplit split;
 r=dir_insert_rec(s,root,depth,&entry,&split,dir?((dir-1)/SF_RW2_INODES_PER_GROUP):0);
 if(r)return r;
 if(split.split){
  uint32_t nb=0;
  r=dir_node_new(s,(dir-1)/SF_RW2_INODES_PER_GROUP,(uint8_t)(depth+1),&nb);
  if(r)return r;
  uint8_t*data=sf_rw2_cache_block(s,SF_RW2_CACHE_DIR,nb);
  if(!data)return SF_NO_SPACE;
  Sfrw2NodeHeader h;
  memset(&h,0,sizeof(h));
  h.count=2;h.level=(uint8_t)(depth+1);
  uint8_t*rdata=sf_rw2_cache_block(s,SF_RW2_CACHE_DIR,root);
  if(!rdata)return SF_BAD_FORMAT;
  Sfrw2DirKey first;
  memset(&first,0,sizeof(first));
  if(depth==0){
   /* 根叶保存目录项而非内部键，按名称重建最小键。 */
   Sfrw2DirEntry fe;
   memcpy(&fe,rdata+sizeof(Sfrw2NodeHeader),sizeof(fe));
   first.hash=fe.hash;first.name_len=fe.name_len;
   memcpy(first.name,fe.name,fe.name_len);
  }else{
   memcpy(&first,rdata+sizeof(Sfrw2NodeHeader),sizeof(first));
  }
  Sfrw2DirKey keys[2];
  keys[0]=first;keys[0].child=root;
  memset(&keys[1],0,sizeof(keys[1]));
  keys[1].hash=split.hash;keys[1].name_len=(uint8_t)strlen(split.name);
  memcpy(keys[1].name,split.name,strlen(split.name));
  keys[1].child=split.block;
  memcpy(data,&h,sizeof(h));
  memcpy(data+sizeof(h),keys,sizeof(keys));
  dir_node_crc(data);
  sf_rw2_cache_dirty(s,SF_RW2_CACHE_DIR,nb);
  Sfrw2Inode di;
  if(sf_rw2_inode_get(s,dir,&di))return SF_BAD_FORMAT;
  di.dir_root=nb;di.dir_depth=(uint8_t)(depth+1);
  if(sf_rw2_inode_put(s,dir,&di))return SF_NO_SPACE;
 }
 return 0;
}
int sf_rw2_dir_delete(Sfrw2*s,uint32_t dir,const char*name){
 if(!s||!name)return SF_INVALID;
 uint32_t root=0;uint8_t depth=0;
 int r=dir_root_of(s,dir,&root,&depth);
 if(r)return r;
 uint32_t hash=sf_rw2_hash(name,strlen(name));
 uint32_t block=root;uint8_t level=depth;
 uint32_t path_block[8];uint32_t path_pos[8];uint8_t path_len=0;
 while(level){
  uint8_t*data=sf_rw2_cache_block(s,SF_RW2_CACHE_DIR,block);
  if(!data||!dir_node_valid(data,level))return SF_BAD_FORMAT;
  Sfrw2NodeHeader h;
  memcpy(&h,data,sizeof(h));
  uint32_t pos=0;
  for(uint32_t i=0;i<h.count;i++){
   Sfrw2DirKey k;
   memcpy(&k,data+sizeof(h)+i*SF_RW2_DIR_ENTRY_BYTES,sizeof(k));
   char key[SF_RW2_NAME_MAX+1];
   uint32_t len=k.name_len<=SF_RW2_NAME_MAX?k.name_len:SF_RW2_NAME_MAX;
   memcpy(key,k.name,len);key[len]=0;
   if(keycmp(k.hash,key,hash,name)<=0)pos=i;else break;
  }
  if(path_len>=8)return SF_BAD_FORMAT;
  path_block[path_len]=block;path_pos[path_len]=pos;path_len++;
  Sfrw2DirKey k;
  memcpy(&k,data+sizeof(h)+pos*SF_RW2_DIR_ENTRY_BYTES,sizeof(k));
  block=k.child;level--;
 }
 uint8_t*data=sf_rw2_cache_block(s,SF_RW2_CACHE_DIR,block);
 if(!data||!dir_node_valid(data,0))return SF_BAD_FORMAT;
 Sfrw2NodeHeader h;
 memcpy(&h,data,sizeof(h));
 Sfrw2DirEntry items[SF_RW2_DIR_ENTRIES_MAX];
 memcpy(items,data+sizeof(h),h.count*SF_RW2_DIR_ENTRY_BYTES);
 uint32_t pos=h.count;
 for(uint32_t i=0;i<h.count;i++){
  if(items[i].hash!=hash)continue;
  char key[SF_RW2_NAME_MAX+1];
  uint32_t len=items[i].name_len<=SF_RW2_NAME_MAX?items[i].name_len:SF_RW2_NAME_MAX;
  memcpy(key,items[i].name,len);key[len]=0;
  if(!strcmp(key,name)){pos=i;break;}
 }
 if(pos==h.count)return SF_NOT_FOUND;
 for(uint32_t i=pos;i+1<h.count;i++)items[i]=items[i+1];
 h.count--;
 memcpy(data,&h,sizeof(h));
 memcpy(data+sizeof(h),items,h.count*SF_RW2_DIR_ENTRY_BYTES);
 memset(data+sizeof(h)+h.count*SF_RW2_DIR_ENTRY_BYTES,0,
        SF_RW2_BLOCK_BYTES-sizeof(h)-h.count*SF_RW2_DIR_ENTRY_BYTES);
 dir_node_crc(data);
 sf_rw2_cache_dirty(s,SF_RW2_CACHE_DIR,block);
 /* 删除可能改变子树的第一个键：沿路径回填分隔键。 */
 for(int i=(int)path_len-1;i>=0;i--){
  uint32_t child=(i==(int)path_len-1)?block:path_block[i+1];
  uint8_t child_level=(uint8_t)(depth-(uint8_t)(i+1));
  uint8_t*cd=sf_rw2_cache_block(s,SF_RW2_CACHE_DIR,child);
  if(!cd)return SF_BAD_FORMAT;
  Sfrw2NodeHeader ch;
  memcpy(&ch,cd,sizeof(ch));
  if(ch.level!=child_level)return SF_BAD_FORMAT;
  if(!ch.count)continue;
  uint32_t chash=0;uint8_t clen=0;char cname[SF_RW2_NAME_MAX+1];
  if(!child_level){
   Sfrw2DirEntry fe;
   memcpy(&fe,cd+sizeof(ch),sizeof(fe));
   chash=fe.hash;clen=fe.name_len;
   uint32_t len=clen<=SF_RW2_NAME_MAX?clen:SF_RW2_NAME_MAX;
   memcpy(cname,fe.name,len);cname[len]=0;
  }else{
   Sfrw2DirKey fk;
   memcpy(&fk,cd+sizeof(ch),sizeof(fk));
   chash=fk.hash;clen=fk.name_len;
   uint32_t len=clen<=SF_RW2_NAME_MAX?clen:SF_RW2_NAME_MAX;
   memcpy(cname,fk.name,len);cname[len]=0;
  }
  uint8_t*pd=sf_rw2_cache_block(s,SF_RW2_CACHE_DIR,path_block[i]);
  if(!pd)return SF_BAD_FORMAT;
  Sfrw2NodeHeader ph;
  memcpy(&ph,pd,sizeof(ph));
  if(path_pos[i]>=ph.count)return SF_BAD_FORMAT;
  Sfrw2DirKey k;
  memcpy(&k,pd+sizeof(ph)+path_pos[i]*SF_RW2_DIR_ENTRY_BYTES,sizeof(k));
  k.hash=chash;k.name_len=clen;
  memset(k.name,0,SF_RW2_NAME_MAX);
  memcpy(k.name,cname,clen);
  memset(k.pad,0,sizeof(k.pad));
  memcpy(pd+sizeof(ph)+path_pos[i]*SF_RW2_DIR_ENTRY_BYTES,&k,sizeof(k));
  dir_node_crc(pd);
  sf_rw2_cache_dirty(s,SF_RW2_CACHE_DIR,path_block[i]);
 }
 return 0;
}
static int dir_count_at(Sfrw2*s,uint32_t block,uint8_t level,uint32_t*count){
 uint8_t*data=sf_rw2_cache_block(s,SF_RW2_CACHE_DIR,block);
 if(!data||!dir_node_valid(data,level))return SF_BAD_FORMAT;
 Sfrw2NodeHeader h;
 memcpy(&h,data,sizeof(h));
 if(!level){*count+=h.count;return 0;}
 for(uint32_t i=0;i<h.count;i++){
  Sfrw2DirKey k;
  memcpy(&k,data+sizeof(h)+i*SF_RW2_DIR_ENTRY_BYTES,sizeof(k));
  int r=dir_count_at(s,k.child,(uint8_t)(level-1),count);
  if(r)return r;
 }
 return 0;
}
int sf_rw2_dir_size(Sfrw2*s,uint32_t dir,uint32_t*count){
 uint32_t root=0;uint8_t depth=0;
 int r=dir_root_of(s,dir,&root,&depth);
 if(r)return r;
 *count=0;
 return dir_count_at(s,root,depth,count);
}
int sf_rw2_dir_empty(Sfrw2*s,uint32_t dir){
 uint32_t n=0;
 int r=sf_rw2_dir_size(s,dir,&n);
 if(r)return r;
 return (int)n;
}
int sf_rw2_resolve(Sfrw2*s,const char*path,uint32_t*parent,char name[SF_RW2_NAME_MAX+1]){
 if(!s||!path||path[0]!='/')return SF_INVALID;
 const char*p=path;
 uint32_t dir=SF_RW2_ROOT_INO;
 char comp[SF_RW2_NAME_MAX+1];
 for(;;){
  while(*p=='/')p++;
  if(!*p)return SF_INVALID;
  size_t n=0;
  while(p[n]&&p[n]!='/'){if(n>=SF_RW2_NAME_MAX)return SF_INVALID;comp[n]=p[n];n++;}
  comp[n]=0;p+=n;
  const char*next=p;
  while(*next=='/')next++;
  if(!*next){
   if(parent)*parent=dir;
   memcpy(name,comp,n+1);
   return 0;
  }
  uint32_t ino=0;uint8_t type=0;
  int r=sf_rw2_dir_find(s,dir,comp,&ino,&type);
  if(r)return r;
  if(type!=SF_RW2_ENTRY_DIR)return SF_INVALID;
  dir=ino;p=next;
 }
}
