/* SFRWFS2 fsck：校验 D9 的十条不变量。
 * 常驻内存为当前组位图、按 inode 上限的引用计数表与元数据块清单。 */
#include "sfrw2_internal.h"
#ifdef SF_RW2_TRACE
#include <stdio.h>
#define TRACE(...) fprintf(stderr,__VA_ARGS__)
#else
#define TRACE(...) ((void)0)
#endif

typedef struct {
 Sfrw2* s;
 Sfrw2FsckReport* rep;
 uint32_t meta_count;
 int bad;
} Fsck;

typedef struct { uint32_t prev, expect; int have; } Chain;

static int bad_at(Fsck*f,int line){
 (void)line;
 f->bad=1;
 TRACE("fsck bad at line %d\n",line);
 return SF_BAD_FORMAT;
}
#define bad(f) bad_at((f),__LINE__)
static int name_has_slash(const char*name){
 for(;*name;name++)if(*name=='/')return 1;
 return 0;
}
static int meta_add(Fsck*f,uint32_t block){
 if(f->meta_count>=4096)return bad(f);
 f->s->meta_blocks[f->meta_count++]=block;
 return 0;
}
static int node_ok(const uint8_t*data,uint8_t level){
 Sfrw2NodeHeader h;
 memcpy(&h,data,sizeof(h));
 if(h.level!=level)return 0;
 uint8_t copy[SF_RW2_BLOCK_BYTES];
 memcpy(copy,data,SF_RW2_BLOCK_BYTES);
 Sfrw2NodeHeader z=h;
 z.crc=0;
 memcpy(copy,&z,sizeof(z));
 return h.crc==sf_rw2_crc32c(0,copy,SF_RW2_BLOCK_BYTES);
}

static int fsck_dir_node(Fsck*f,uint32_t block,uint8_t level,Chain*chain,uint32_t*child_dirs);

static int fsck_dir_tree(Fsck*f,uint32_t ino,uint32_t depth){
 if(depth>32)return bad(f);
 Sfrw2Inode in;
 if(sf_rw2_inode_get(f->s,ino,&in))return bad(f);
 TRACE("dir ino=%u root=%llu depth=%u links=%u\n",ino,(unsigned long long)in.dir_root,in.dir_depth,in.links);
 if((in.mode&SF_RW2_TYPE_MASK)!=SF_RW2_TYPE_DIR)return bad(f);
 if(in.dir_depth>4||in.dir_root>=f->s->total_blocks)return bad(f);
 Chain chain;
 memset(&chain,0,sizeof(chain));
 uint32_t child_dirs=0;
 if((in.dir_depth?fsck_dir_node(f,(uint32_t)in.dir_root,in.dir_depth,&chain,&child_dirs)
                 :fsck_dir_node(f,(uint32_t)in.dir_root,0,&chain,&child_dirs)))
  return bad(f);
 if(chain.have&&chain.expect)return bad(f);
 if(sf_rw2_inode_get(f->s,ino,&in))return bad(f);
 if(in.links!=2+child_dirs){f->rep->bad_links++;return bad(f);}
 return 0;
}

static int fsck_dir_node(Fsck*f,uint32_t block,uint8_t level,Chain*chain,uint32_t*child_dirs){
 uint8_t*data=sf_rw2_cache_block(f->s,SF_RW2_CACHE_DIR,block);
 if(!data||!node_ok(data,level))return bad(f);
 if((meta_add(f,block)))return SF_BAD_FORMAT;
 Sfrw2NodeHeader h;
 memcpy(&h,data,sizeof(h));
 if(h.count>SF_RW2_DIR_ENTRIES_MAX)return bad(f);
 if(level==0){
  if(chain->have){
   if(h.prev!=chain->prev||chain->expect!=block)return bad(f);
  }else if(h.prev)return bad(f);
  chain->prev=block;chain->expect=h.next;chain->have=1;
  Sfrw2DirEntry items[SF_RW2_DIR_ENTRIES_MAX];
  memcpy(items,data+sizeof(h),h.count*SF_RW2_DIR_ENTRY_BYTES);
  char prev_name[SF_RW2_NAME_MAX+1];
  uint32_t prev_hash=0;
  int have_prev=0;
  for(uint32_t i=0;i<h.count;i++){
   Sfrw2DirEntry e=items[i];
   if(!e.name_len||e.name_len>SF_RW2_NAME_MAX)return bad(f);
   char name[SF_RW2_NAME_MAX+1];
   memcpy(name,e.name,e.name_len);name[e.name_len]=0;
   TRACE("leaf %u entry %s ino=%u type=%u\n",block,name,e.ino,e.type);
   if(name_has_slash(name)||!strcmp(name,".")||!strcmp(name,".."))return bad(f);
   if(e.hash!=sf_rw2_hash(name,e.name_len))return bad(f);
   if(have_prev){
    int c;
    if(prev_hash!=e.hash)c=prev_hash<e.hash?-1:1;
    else{int m=memcmp(prev_name,name,strlen(prev_name)<strlen(name)?strlen(prev_name):strlen(name));
     c=m?(m<0?-1:1):(strlen(prev_name)<strlen(name)?-1:(strlen(prev_name)>strlen(name)?1:0));}
    if(c>=0)return bad(f);
   }
   memcpy(prev_name,name,strlen(name)+1);prev_hash=e.hash;have_prev=1;
   if(e.ino<1||e.ino>(uint64_t)f->s->group_count*SF_RW2_INODES_PER_GROUP)return bad(f);
   if(!sf_rw2_inode_used(f->s,e.ino)){f->rep->bad_entries++;return bad(f);}
   Sfrw2Inode ie;
   if(sf_rw2_inode_get(f->s,e.ino,&ie))return bad(f);
   uint8_t want=(ie.mode&SF_RW2_TYPE_MASK)==SF_RW2_TYPE_DIR?SF_RW2_ENTRY_DIR:SF_RW2_ENTRY_FILE;
   if(e.type!=want){f->rep->bad_entries++;return bad(f);}
   f->s->refs[e.ino-1]++;
   if(e.type==SF_RW2_ENTRY_DIR){
    if(f->s->reach[(e.ino-1)/8]&(1u<<((e.ino-1)%8)))return bad(f);
    f->s->reach[(e.ino-1)/8]|=(uint8_t)(1u<<((e.ino-1)%8));
    (*child_dirs)++;
    if(fsck_dir_tree(f,e.ino,0))return SF_BAD_FORMAT;
   }else{
    f->s->reach[(e.ino-1)/8]|=(uint8_t)(1u<<((e.ino-1)%8));
   }
  }
  return 0;
 }
 Sfrw2DirKey keys[SF_RW2_DIR_ENTRIES_MAX];
 memcpy(keys,data+sizeof(h),h.count*SF_RW2_DIR_ENTRY_BYTES);
 for(uint32_t i=0;i<h.count;i++){
  if(!keys[i].name_len||keys[i].name_len>SF_RW2_NAME_MAX)return bad(f);
  char name[SF_RW2_NAME_MAX+1];
  memcpy(name,keys[i].name,keys[i].name_len);name[keys[i].name_len]=0;
  if(keys[i].hash!=sf_rw2_hash(name,keys[i].name_len))return bad(f);
  if(i){
   int m;
   if(keys[i-1].hash!=keys[i].hash)m=keys[i-1].hash<keys[i].hash?-1:1;
   else{
    char p[SF_RW2_NAME_MAX+1];
    memcpy(p,keys[i-1].name,keys[i-1].name_len);p[keys[i-1].name_len]=0;
    int c=memcmp(p,name,strlen(p)<strlen(name)?strlen(p):strlen(name));
    m=c?(c<0?-1:1):(strlen(p)<strlen(name)?-1:(strlen(p)>strlen(name)?1:0));
   }
   if(m>=0){TRACE("order bad block=%u level=%u i=%u name=%.*s hash=%08x prevhash=%08x\n",
                  block,level,i,(int)keys[i].name_len,keys[i].name,keys[i].hash,keys[i-1].hash);return bad(f);}
  }
  if(keys[i].child>=f->s->total_blocks)return bad(f);
  if(fsck_dir_node(f,keys[i].child,(uint8_t)(level-1),chain,child_dirs))return SF_BAD_FORMAT;
 }
 return 0;
}

static int fsck_ext_node(Fsck*f,uint32_t block,uint8_t level,uint32_t*prev_end){
 uint8_t*data=sf_rw2_cache_block(f->s,SF_RW2_CACHE_NODE,block);
 if(!data||!node_ok(data,level))return bad(f);
 if(meta_add(f,block))return bad(f);
 Sfrw2NodeHeader h;
 memcpy(&h,data,sizeof(h));
 if(level==0){
  /* 原型不做叶合并：truncate 后允许出现空叶，只要树结构与键序有效。 */
  if(h.count>SF_RW2_EXTENT_LEAF_MAX)return bad(f);
  for(uint32_t i=0;i<h.count;i++){
   Sfrw2Extent e;
   memcpy(&e,data+sizeof(h)+i*SF_RW2_EXTENT_BYTES,sizeof(e));
   if(!e.count)return bad(f);
   if(e.logical<*prev_end)return bad(f);
   if((uint64_t)e.logical+e.count>=SF_RW2_MAX_BLOCKS)return bad(f);
   if((uint64_t)e.physical+e.count>f->s->total_blocks)return bad(f);
   *prev_end=e.logical+e.count;
  }
  return 0;
 }
 if(!h.count||h.count>SF_RW2_EXTENT_INTERNAL_MAX)return bad(f);
 for(uint32_t i=0;i<h.count;i++){
  Sfrw2ExtentKey k;
  memcpy(&k,data+sizeof(h)+i*sizeof(k),sizeof(k));
  if(i){
   Sfrw2ExtentKey p;
   memcpy(&p,data+sizeof(h)+(i-1)*sizeof(p),sizeof(p));
   if(p.logical>=k.logical)return bad(f);
  }
  if(k.child>=f->s->total_blocks)return bad(f);
  if(fsck_ext_node(f,k.child,(uint8_t)(level-1),prev_end))return SF_BAD_FORMAT;
 }
 return 0;
}

static int group_checked(Fsck*f,uint32_t g){
 Sfrw2*s=f->s;
 Sfrw2GroupDesc*desc=0;
 if(sf_rw2_group(s,g,&desc))return bad(f);
 uint32_t base=sf_rw2_group_base(g);
 uint32_t data_blocks=sf_rw2_group_data_blocks(s,g);
 if(desc->data_bitmap!=base+SF_RW2_DATA_BITMAP||desc->inode_bitmap!=base+SF_RW2_INODE_BITMAP||
    desc->inode_table!=base+SF_RW2_INODE_TABLE_FIRST)return bad(f);
 if(desc->flags&~(uint32_t)SF_RW2_GROUP_UNINITIALIZED)return bad(f);
 uint8_t*data_bits=sf_rw2_cache_block(s,SF_RW2_CACHE_BITMAP,base+SF_RW2_DATA_BITMAP);
 uint8_t*ino_bits=sf_rw2_cache_block(s,SF_RW2_CACHE_BITMAP,base+SF_RW2_INODE_BITMAP);
 if(!data_bits||!ino_bits)return bad(f);
 memset(s->used,0,sizeof(s->used));
 uint32_t disk_blocks=0,disk_inodes=0;
 for(uint32_t i=0;i<data_blocks;i++)if(data_bits[i/8]&(1u<<(i%8)))disk_blocks++;
 for(uint32_t i=data_blocks;i<SF_RW2_BLOCK_BYTES*8;i++)if(data_bits[i/8]&(1u<<(i%8)))return bad(f);
 for(uint32_t i=0;i<SF_RW2_INODES_PER_GROUP;i++)if(ino_bits[i/8]&(1u<<(i%8)))disk_inodes++;
 for(uint32_t i=SF_RW2_INODES_PER_GROUP;i<SF_RW2_BLOCK_BYTES*8;i++)if(ino_bits[i/8]&(1u<<(i%8)))return bad(f);
 if(desc->free_blocks!=data_blocks-disk_blocks)return bad(f);
 if(desc->free_inodes!=SF_RW2_INODES_PER_GROUP-disk_inodes)return bad(f);
 f->rep->used_blocks+=disk_blocks;
 f->rep->used_inodes+=disk_inodes;
 /* 该组的 inode：数据 extent 与 extent 树节点。 */
 for(uint32_t idx=0;idx<SF_RW2_INODES_PER_GROUP;idx++){
  if(!(ino_bits[idx/8]&(1u<<(idx%8))))continue;
  uint32_t ino=g*SF_RW2_INODES_PER_GROUP+idx+1;
  if(!(s->reach[(ino-1)/8]&(1u<<((ino-1)%8)))){TRACE("lost inode %u\n",ino);f->rep->lost_inodes++;return bad(f);}
  Sfrw2Inode in;
  if(sf_rw2_inode_get(s,ino,&in))return bad(f);
  f->rep->checked_inodes++;
  if(!in.links)return bad(f);
  if((in.mode&SF_RW2_TYPE_MASK)==SF_RW2_TYPE_DIR){
   /* 目录链接数已在目录树遍历中核对；这里只核对引用计数。 */
   if(s->refs[ino-1]!=1)return bad(f);
   continue;
  }
  if(s->refs[ino-1]!=in.links){f->rep->bad_links++;return bad(f);}
  Sfrw2Extent*list=0;uint32_t n=0;
  if(sf_rw2_extents(s,&in,&list,&n))return bad(f);
  uint32_t total=0;
  for(uint32_t i=0;i<n;i++){
   Sfrw2Extent e=list[i];
   if(!e.count)return bad(f);
   if((uint64_t)e.logical+e.count>=SF_RW2_MAX_BLOCKS)return bad(f);
   if(e.physical<base+SF_RW2_DATA_FIRST||(uint64_t)e.physical+e.count>base+SF_RW2_DATA_FIRST+data_blocks)return bad(f);
   for(uint32_t b=0;b<e.count;b++){
    uint32_t bit=e.physical-(base+SF_RW2_DATA_FIRST)+b;
    if(s->used[bit/8]&(1u<<(bit%8))){f->rep->duplicate_blocks++;return bad(f);}
    s->used[bit/8]|=(uint8_t)(1u<<(bit%8));
   }
   total+=e.count;
  }
  if(total!=in.blocks)return bad(f);
 }
 /* 元数据节点块必须落在数据区且不重复；跨组块由所属组核对。 */
 for(uint32_t i=0;i<f->meta_count;i++){
  uint32_t block=s->meta_blocks[i];
  if(block<base||block>=base+SF_RW2_GROUP_BLOCKS)continue;
  if(block<base+SF_RW2_DATA_FIRST||block>=base+SF_RW2_DATA_FIRST+data_blocks)return bad(f);
  uint32_t bit=block-(base+SF_RW2_DATA_FIRST);
  if(s->used[bit/8]&(1u<<(bit%8))){f->rep->duplicate_blocks++;return bad(f);}
  s->used[bit/8]|=(uint8_t)(1u<<(bit%8));
 }
 for(uint32_t i=0;i<data_blocks;i++){
  int used=(s->used[i/8]>>(i%8))&1;
  int disk=(data_bits[i/8]>>(i%8))&1;
  if(used&&!disk){f->rep->unreachable_blocks++;return bad(f);}
  if(!used&&disk){f->rep->unreachable_blocks++;return bad(f);}
 }
 /* inode 位图与可达集合必须一致。 */
 for(uint32_t idx=0;idx<SF_RW2_INODES_PER_GROUP;idx++){
  uint32_t ino=g*SF_RW2_INODES_PER_GROUP+idx+1;
  int disk=(ino_bits[idx/8]>>(idx%8))&1;
  int reach=(s->reach[(ino-1)/8]>>((ino-1)%8))&1;
  if(disk&&!reach)return bad(f);
  if(reach&&!disk)return bad(f);
 }
 f->rep->free_blocks+=desc->free_blocks;
 f->rep->free_inodes+=desc->free_inodes;
 return 0;
}

int sf_rw2_fsck(Sfrw2*s,Sfrw2Dev dev,Sfrw2FsckReport*rep){
 if(!s||!rep)return SF_INVALID;
 memset(rep,0,sizeof(*rep));
 int r=sf_rw2_mount(s,dev);
 if(r)return r;
 uint32_t total_inodes=s->group_count*SF_RW2_INODES_PER_GROUP;
 if(total_inodes>SF_RW2_FSCK_INODES)return SF_NO_SPACE;
 uint8_t backup[SF_RW2_BLOCK_BYTES];
 if(sf_rw2_dev_read(s,1,backup))return SF_DEVICE_GONE;
 uint32_t blocks=0,groups=0;
 if(sf_rw2_super_check(backup,&blocks,&groups))return SF_BAD_FORMAT;
 if(blocks!=s->total_blocks||groups!=s->group_count)return SF_BAD_FORMAT;
 uint64_t tail=s->journal_tail;
 if((r=sf_rw2_journal_recover(s)))return r;
 if(s->journal_tail!=tail)return SF_BAD_FORMAT;
 Fsck f;
 memset(&f,0,sizeof(f));
 f.s=s;f.rep=rep;
 memset(s->refs,0,sizeof(s->refs));
 memset(s->reach,0,sizeof(s->reach));
 s->reach[(SF_RW2_ROOT_INO-1)/8]|=(uint8_t)(1u<<((SF_RW2_ROOT_INO-1)%8));
 s->refs[SF_RW2_ROOT_INO-1]=1;
 if((r=fsck_dir_tree(&f,SF_RW2_ROOT_INO,0)))return r;
 /* 先采集所有 extent 树节点，再按组核对位图。 */
 for(uint32_t g=0;g<s->group_count;g++){
  uint32_t base=sf_rw2_group_base(g);
  uint8_t*bits=sf_rw2_cache_block(s,SF_RW2_CACHE_BITMAP,base+SF_RW2_INODE_BITMAP);
  if(!bits)return SF_BAD_FORMAT;
  for(uint32_t idx=0;idx<SF_RW2_INODES_PER_GROUP;idx++){
   if(!(bits[idx/8]&(1u<<(idx%8))))continue;
   uint32_t ino=g*SF_RW2_INODES_PER_GROUP+idx+1;
   Sfrw2Inode in;
   if(sf_rw2_inode_get(s,ino,&in))return SF_BAD_FORMAT;
   if((in.mode&SF_RW2_TYPE_MASK)==SF_RW2_TYPE_DIR)continue;
   if(in.flags&SF_RW2_INODE_EXTENTS_TREE){
    Sfrw2ExtentTree t;
    memcpy(&t,in.area,sizeof(t));
    if(t.depth>4||!t.root||t.root>=s->total_blocks)return SF_BAD_FORMAT;
    uint32_t prev=0;
    if(fsck_ext_node(&f,(uint32_t)t.root,t.depth,&prev))return SF_BAD_FORMAT;
   }
  }
 }
 for(uint32_t g=0;g<s->group_count;g++)
  if((r=group_checked(&f,g)))return r;
 return f.bad?SF_BAD_FORMAT:0;
}
