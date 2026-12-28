/* ext2 驱动（F2 里程碑 1 只读、里程碑 2 可写）。
 *
 * 验收范围：rev0/rev1、1 KiB 与 4 KiB 块、128/256 字节 inode、单/多块组、
 * 目录项的 file_type 特性，以及直接/一级/二级/三级间接块读写。
 *
 * 可写子集：create/link/unlink/rmdir/rename、write/truncate、setattr 的
 * mode/uid/gid，块位图与 inode 位图直接分配，空闲计数同步超级块与块组描述符，
 * i_blocks 与间接块在截断/删除时一并回收。rename 采用两阶段提交：先写持久化
 * 意图并 flush，再修改目录项，挂载时可写时重放；其余修改直接落盘，没有日志，
 * 写路径崩溃可能留下不一致的位图或计数，需要 fsck。
 *
 * 明确拒绝：journal（ext3 兼容特性）、需要恢复的卷、extents、64bit、meta_bg
 * 等任何未知 incompat 特性。解析失败统一报 SF_BAD_FORMAT，避免把不支持的
 * 卷误当成可读镜像。
 *
 * 所有 I/O 经 sf_fs_dev_read/sf_fs_dev_write 完成，偏移按卷内扇区换算。 */
#include "ext2.h"

#define EXT2_MAGIC 0xEF53u
#define EXT2_INCOMPAT_FILETYPE 0x0002u
#define EXT2_COMPAT_JOURNAL 0x0004u
#define EXT2_RO_COMPAT_LARGE_FILE 0x0002u /* s_feature_ro_compat 的 LARGE_FILE */
#define EXT2_S_IFMT 0xF000u
#define EXT2_S_IFDIR 0x4000u
#define EXT2_S_IFREG 0x8000u
#define EXT2_GD_BYTES 32u
#define EXT2_BLOCK_MAX 4096u
#define EXT2_INODE_MAX 256u
/* 原子 rename 的两阶段意图文件：名字含控制字符，path_ok 拒绝访问，readdir
 * 隐藏它。记录写入成功并由设备 flush 后才修改目录项，挂载时可据此重放。 */
#define EXT2_INTENT_NAME "\x01sfrename"
#define EXT2_INTENT_BYTES 1024u
#define EXT2_INTENT_MAGIC "SFRNM001"
#define EXT2_INTENT_VERSION 1u
#define EXT2_INTENT_CRC_OFF 580u

typedef struct {
 uint32_t block_size,blocks,inodes,inodes_per_group,blocks_per_group;
 uint32_t first_data_block,inode_size,first_ino,groups;
 uint8_t uuid[16];
} SfExt2;

/* 内存中的 inode 视图：只保留解析与读写需要的字段。时间戳为 32 位 Unix 秒，
 * 由设备视图的可选墙钟提供，缺失时保持 0。 */
typedef struct {
 uint32_t ino,sectors;
 uint32_t atime,ctime,mtime;
 uint16_t mode,uid,gid,links;
 uint64_t size;
 int dirty;
 uint8_t block[60]; /* i_block[15] */
} Ext2Node;

static SfExt2*ext2(SfFsVolume*v){return(SfExt2*)v->state;}
/* 墙钟由设备视图提供；没有时时间戳保持 0，驱动不自行猜测时间。 */
static uint64_t now_sec(SfFsVolume*v){return sf_fs_dev_now(&v->dev);}
static uint32_t u16(const uint8_t*p){return(uint32_t)p[0]|((uint32_t)p[1]<<8);}
static uint32_t u32(const uint8_t*p){return(uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);}

static int block_read(SfFsVolume*v,uint32_t block,uint8_t*out){
 SfExt2*e=ext2(v);
 if(block>=e->blocks)return SF_BAD_FORMAT;
 uint64_t lba=(uint64_t)block*(e->block_size/512u);
 for(uint32_t i=0;i<e->block_size/512u;i++){
  int r=sf_fs_dev_read(&v->dev,lba+i,out+i*512u);if(r)return r;
 }
 return 0;
}

/* ---------- 超级块与块组 ---------- */
static int parse_super(SfExt2*e,SfFsDev*dev){
 if(!dev||!dev->read||dev->sectors<4)return SF_INVALID;
 uint8_t sb[1024];
 int r=sf_fs_dev_read(dev,2,sb);if(r)return r;
 r=sf_fs_dev_read(dev,3,sb+512);if(r)return r;
 if(u16(sb+56)!=EXT2_MAGIC)return SF_BAD_FORMAT;
 uint32_t log=u32(sb+24);
 if(log>2)return SF_BAD_FORMAT;
 uint32_t block=1024u<<log;
 uint32_t blocks=u32(sb+4),inodes=u32(sb+0),first=u32(sb+20);
 if(first!=(block==1024u?1u:0u))return SF_BAD_FORMAT;
 if(!blocks||blocks>dev->sectors/(block/512u))return SF_BAD_FORMAT;
 uint32_t bpg=u32(sb+32),ipg=u32(sb+40);
 if(!bpg||bpg>8u*block||!ipg||ipg>8u*block)return SF_BAD_FORMAT;
 uint32_t rev=u32(sb+76);
 uint32_t inode_size=rev?u16(sb+88):128u;
 uint32_t first_ino=rev?u32(sb+84):11u;
 if(inode_size!=128u&&inode_size!=EXT2_INODE_MAX)return SF_BAD_FORMAT;
 if(inode_size>block)return SF_BAD_FORMAT;
 if(inodes<first_ino||first_ino<11u)return SF_BAD_FORMAT;
 uint32_t compat=u32(sb+92),incompat=u32(sb+96);
 /* 只认 FILETYPE；journal、RECOVER、extents、64bit、meta_bg 全部拒绝。 */
 if(incompat&~EXT2_INCOMPAT_FILETYPE)return SF_BAD_FORMAT;
 if(compat&EXT2_COMPAT_JOURNAL)return SF_BAD_FORMAT;
 if(!(u16(sb+58)&1u))return SF_BAD_FORMAT; /* 未 clean：需要 fsck 后重试 */
 uint32_t groups=(blocks-first+bpg-1u)/bpg;
 if(!groups||groups>blocks)return SF_BAD_FORMAT;
 if((uint64_t)ipg*groups<inodes)return SF_BAD_FORMAT;
 /* 块组描述符表可跨多个块；大卷（如 100 GiB）需要多块 GDT。 */
 uint64_t gdt_blocks=((uint64_t)groups*EXT2_GD_BYTES+block-1u)/block;
 if((uint64_t)first+1u+gdt_blocks>blocks)return SF_BAD_FORMAT;
 if(inodes==0)return SF_BAD_FORMAT;
 memset(e,0,sizeof(*e));
 e->block_size=block;e->blocks=blocks;e->inodes=inodes;
 e->inodes_per_group=ipg;e->blocks_per_group=bpg;
 e->first_data_block=first;e->inode_size=inode_size;e->first_ino=first_ino;
 e->groups=groups;
 memcpy(e->uuid,sb+104,16);
 return 0;
}
/* 置一个超级块特性位。superblock 固定在字节 1024 起，特性字段都在前 512
 * 字节内，因此读改写第 2 个扇区即可。offset 为字段在超级块内的偏移：
 * 92=s_feature_compat，100=s_feature_ro_compat。 */
static int feature_set(SfFsVolume*v,uint32_t offset,uint32_t bit){
 uint8_t sector[512];
 int r=sf_fs_dev_read(&v->dev,2,sector);if(r)return r;
 uint32_t value=u32(sector+offset);
 if(value&bit)return 0;
 value|=bit;
 sector[offset]=(uint8_t)value;sector[offset+1]=(uint8_t)(value>>8);
 sector[offset+2]=(uint8_t)(value>>16);sector[offset+3]=(uint8_t)(value>>24);
 return sf_fs_dev_write(&v->dev,2,sector);
}
/* 块组描述符 32 字节，天然按 512 字节扇区对齐，不会跨扇区。 */
static int gd_read(SfFsVolume*v,uint32_t group,uint8_t out[EXT2_GD_BYTES]){
 SfExt2*e=ext2(v);
 if(group>=e->groups)return SF_BAD_FORMAT;
 uint64_t byte=(uint64_t)(e->first_data_block+1u)*e->block_size+(uint64_t)group*EXT2_GD_BYTES;
 uint32_t within=(uint32_t)(byte%512u);
 if(within+EXT2_GD_BYTES>512u)return SF_BAD_FORMAT;
 uint8_t sector[512];
 int r=sf_fs_dev_read(&v->dev,byte/512u,sector);if(r)return r;
 memcpy(out,sector+within,EXT2_GD_BYTES);
 return 0;
}

/* ---------- inode 与块映射 ---------- */
static int inode_read(SfFsVolume*v,uint32_t ino,Ext2Node*out){
 SfExt2*e=ext2(v);
 if(ino<1||ino>e->inodes)return SF_NOT_FOUND;
 uint32_t group=(ino-1)/e->inodes_per_group,index=(ino-1)%e->inodes_per_group;
 uint8_t gd[EXT2_GD_BYTES];
 int r=gd_read(v,group,gd);if(r)return r;
 uint64_t off=(uint64_t)u32(gd+8)*e->block_size+(uint64_t)index*e->inode_size;
 uint64_t lba=off/512u;
 uint32_t within=(uint32_t)(off%512u);
 if(within+e->inode_size>512u)return SF_BAD_FORMAT;
 uint8_t sector[512];
 r=sf_fs_dev_read(&v->dev,lba,sector);if(r)return r;
 const uint8_t*in=sector+within;
 out->ino=ino;
 out->mode=(uint16_t)u16(in);out->uid=(uint16_t)u16(in+2);
 out->size=u32(in+4);out->gid=(uint16_t)u16(in+24);out->links=(uint16_t)u16(in+26);
 out->sectors=u32(in+28);out->dirty=0;
 out->atime=u32(in+8);out->ctime=u32(in+12);out->mtime=u32(in+16);
 if((out->mode&EXT2_S_IFMT)==EXT2_S_IFREG)out->size|=((uint64_t)u32(in+108)<<32);
 memcpy(out->block,in+40,60);
 return 0;
}
static int map_at(SfFsVolume*v,uint32_t block,uint32_t index,uint32_t*out){
 SfExt2*e=ext2(v);
 if(!block)return SF_NOT_FOUND;
 if((uint64_t)(index+1u)*4u>e->block_size)return SF_BAD_FORMAT;
 uint8_t buf[EXT2_BLOCK_MAX];
 int r=block_read(v,block,buf);if(r)return r;
 *out=u32(buf+index*4u);
 return 0;
}
/* 返回 0 时 *out 为 0 表示空洞，读取需要补零。 */
static int bmap(SfFsVolume*v,const Ext2Node*n,uint64_t index,uint32_t*out){
 SfExt2*e=ext2(v);
 uint32_t per=e->block_size/4u;
 if(index<12u){*out=u32(n->block+index*4u);return 0;}
 index-=12u;
 if(index<per){
  uint32_t first=u32(n->block+48);
  if(!first){*out=0;return 0;}
  int r=map_at(v,first,(uint32_t)index,out);
  if(r==SF_NOT_FOUND){*out=0;r=0;}
  return r;
 }
 index-=per;
 if(index<(uint64_t)per*per){
  uint32_t first=u32(n->block+52);
  if(!first){*out=0;return 0;}
  uint32_t mid=0;
  int r=map_at(v,first,(uint32_t)(index/per),&mid);
  if(r==SF_NOT_FOUND){*out=0;return 0;}
  if(r)return r;
  if(!mid){*out=0;return 0;}
  r=map_at(v,mid,(uint32_t)(index%per),out);
  if(r==SF_NOT_FOUND){*out=0;r=0;}
  return r;
 }
 index-=(uint64_t)per*per;
 if(index<(uint64_t)per*per*per){
  uint32_t first=u32(n->block+56);
  if(!first){*out=0;return 0;}
  uint32_t mid=0,leaf=0;
  int r=map_at(v,first,(uint32_t)(index/((uint64_t)per*per)),&mid);
  if(r==SF_NOT_FOUND){*out=0;return 0;}
  if(r)return r;
  if(!mid){*out=0;return 0;}
  r=map_at(v,mid,(uint32_t)((index/per)%per),&leaf);
  if(r==SF_NOT_FOUND){*out=0;return 0;}
  if(r)return r;
  if(!leaf){*out=0;return 0;}
  r=map_at(v,leaf,(uint32_t)(index%per),out);
  if(r==SF_NOT_FOUND){*out=0;r=0;}
  return r;
 }
 return SF_INVALID;
}

/* ---------- 路径 ---------- */
static int component_ok(const char*s,size_t n){
 if(!n||n>SF_FS_NAME_MAX)return 0;
 if((n==1&&s[0]=='.')||(n==2&&s[0]=='.'&&s[1]=='.'))return 0;
 for(size_t i=0;i<n;i++){
  unsigned c=(uint8_t)s[i];
  if(c<32||c>126)return 0;
  if(c=='/'||c=='\\'||c==':'||c=='*'||c=='?'||c=='"'||c=='<'||c=='>'||c=='|')return 0;
 }
 return 1;
}
static int path_ok(const char*p){
 if(!p||p[0]!='/')return 0;
 size_t len=strlen(p);
 if(len>SF_FS_PATH_MAX-1)return 0;
 if(len==1)return 1;
 if(p[len-1]=='/')return 0;
 for(size_t i=1;i<len;){
  size_t j=i;while(j<len&&p[j]!='/')j++;
  if(!component_ok(p+i,j-i))return 0;
  i=j+1;
 }
 return 1;
}
/* 拆分最后一段；prefix 允许为 "/"。 */
static int split_leaf(const char*path,char prefix[SF_FS_PATH_MAX],char leaf[SF_FS_NAME_MAX+1]){
 if(!path_ok(path)||!strcmp(path,"/"))return SF_INVALID;
 size_t len=strlen(path),cut=len;
 while(cut>1&&path[cut-1]!='/')cut--;
 size_t n=len-cut;
 if(!n||n>SF_FS_NAME_MAX)return SF_INVALID;
 memcpy(leaf,path+cut,n);leaf[n]=0;
 size_t plen=cut==1?1:cut-1;
 memcpy(prefix,path,plen);prefix[plen]=0;
 return 0;
}

/* 目录遍历回调：返回非 0 立即停止，并把该值原样返回给调用方。 */
typedef int (*DirVisit)(void*,uint32_t,const char*,unsigned,unsigned);
static int dir_iterate(SfFsVolume*v,const Ext2Node*dir,DirVisit visit,void*context){
 SfExt2*e=ext2(v);
 /* 目录不可能比卷更大：坏 inode 的尺寸不能把遍历拖成海量块扫描。 */
 if(dir->size>(uint64_t)e->blocks*e->block_size)return SF_BAD_FORMAT;
 uint64_t blocks=(dir->size+e->block_size-1u)/e->block_size;
 uint8_t buf[EXT2_BLOCK_MAX];
 for(uint64_t index=0;index<blocks;index++){
  uint32_t phys=0;
  int r=bmap(v,dir,index,&phys);if(r)return r;
  if(!phys)continue;
  r=block_read(v,phys,buf);if(r)return r;
  uint64_t limit=dir->size-index*e->block_size;
  if(limit>e->block_size)limit=e->block_size;
  for(uint64_t off=0;off+8<=limit;){
   uint32_t ino=u32(buf+off);
   uint32_t rec=u16(buf+off+4);
   unsigned nlen=buf[off+6];
   if(rec<8u||off+rec>limit||nlen+8u>rec||nlen>SF_FS_NAME_MAX)return SF_BAD_FORMAT;
   if(ino){
    char name[SF_FS_NAME_MAX+1];
    memcpy(name,buf+off+8,nlen);name[nlen]=0;
    int stop=visit(context,ino,name,nlen,buf[off+7]);
    if(stop)return stop;
   }
   off+=rec;
  }
 }
 return 0;
}
typedef struct { const char*name; uint32_t ino; } LookupCtx;
static int lookup_visit(void*context,uint32_t ino,const char*name,unsigned nlen,unsigned type){
 LookupCtx*l=context;(void)nlen;(void)type;
 if(strcmp(l->name,name))return 0;
 l->ino=ino;return 1;
}
static int dir_lookup(SfFsVolume*v,const Ext2Node*dir,const char*name,uint32_t*out){
 LookupCtx l={name,0};
 int r=dir_iterate(v,dir,lookup_visit,&l);
 if(r==1){*out=l.ino;return 0;}
 return r?r:SF_NOT_FOUND;
}
static int resolve(SfFsVolume*v,const char*path,Ext2Node*out){
 if(!path_ok(path))return SF_INVALID;
 int r=inode_read(v,2,out);if(r)return r;
 if((out->mode&EXT2_S_IFMT)!=EXT2_S_IFDIR)return SF_BAD_FORMAT;
 if(!strcmp(path,"/"))return 0;
 size_t len=strlen(path);
 for(size_t i=1;i<len;){
  size_t j=i;while(j<len&&path[j]!='/')j++;
  if((out->mode&EXT2_S_IFMT)!=EXT2_S_IFDIR)return SF_NOT_FOUND;
  char leaf[SF_FS_NAME_MAX+1];
  size_t n=j-i;memcpy(leaf,path+i,n);leaf[n]=0;
  uint32_t ino=0;
  r=dir_lookup(v,out,leaf,&ino);if(r)return r;
  r=inode_read(v,ino,out);if(r)return r;
  i=j+1;
 }
 return 0;
}

/* ---------- 写路径：位图、inode 与块映射 ---------- */
static int block_write(SfFsVolume*v,uint32_t block,const uint8_t*in){
 SfExt2*e=ext2(v);
 if(block>=e->blocks)return SF_BAD_FORMAT;
 uint64_t lba=(uint64_t)block*(e->block_size/512u);
 for(uint32_t i=0;i<e->block_size/512u;i++){
  int r=sf_fs_dev_write(&v->dev,lba+i,in+i*512u);if(r)return r;
 }
 return 0;
}
/* 新分配的块必须清零：否则文件空洞会读到上一个使用者的数据。 */
static int block_zero(SfFsVolume*v,uint32_t block){
 SfExt2*e=ext2(v);
 if(block>=e->blocks)return SF_BAD_FORMAT;
 uint8_t zero[512];memset(zero,0,sizeof(zero));
 uint64_t lba=(uint64_t)block*(e->block_size/512u);
 for(uint32_t i=0;i<e->block_size/512u;i++){
  int r=sf_fs_dev_write(&v->dev,lba+i,zero);if(r)return r;
 }
 return 0;
}
static void put16(uint8_t*p,uint32_t n){p[0]=(uint8_t)n;p[1]=(uint8_t)(n>>8);}
static void put32(uint8_t*p,uint32_t n){p[0]=(uint8_t)n;p[1]=(uint8_t)(n>>8);p[2]=(uint8_t)(n>>16);p[3]=(uint8_t)(n>>24);}
static int gd_write(SfFsVolume*v,uint32_t group,const uint8_t gd[EXT2_GD_BYTES]){
 SfExt2*e=ext2(v);
 if(group>=e->groups)return SF_BAD_FORMAT;
 uint64_t byte=(uint64_t)(e->first_data_block+1u)*e->block_size+(uint64_t)group*EXT2_GD_BYTES;
 uint32_t within=(uint32_t)(byte%512u);
 uint8_t sector[512];
 int r=sf_fs_dev_read(&v->dev,byte/512u,sector);if(r)return r;
 memcpy(sector+within,gd,EXT2_GD_BYTES);
 return sf_fs_dev_write(&v->dev,byte/512u,sector);
}
/* 空闲计数同时写块组描述符与超级块；三个增量依次是块、inode、目录。 */
static int counters_adjust(SfFsVolume*v,uint32_t group,int64_t blocks,int64_t inodes,int64_t dirs){
 uint8_t gd[EXT2_GD_BYTES];
 int r=gd_read(v,group,gd);if(r)return r;
 int64_t fb=(int64_t)u16(gd+12)+blocks,fi=(int64_t)u16(gd+14)+inodes,fd=(int64_t)u16(gd+16)+dirs;
 if(fb<0||fi<0||fd<0)return SF_BAD_FORMAT;
 put16(gd+12,(uint32_t)fb);put16(gd+14,(uint32_t)fi);put16(gd+16,(uint32_t)fd);
 r=gd_write(v,group,gd);if(r)return r;
 uint8_t sb[1024];
 r=sf_fs_dev_read(&v->dev,2,sb);if(r)return r;
 r=sf_fs_dev_read(&v->dev,3,sb+512);if(r)return r;
 int64_t sfb=(int64_t)u32(sb+12)+blocks,sfi=(int64_t)u32(sb+16)+inodes;
 if(sfb<0||sfi<0)return SF_BAD_FORMAT;
 put32(sb+12,(uint32_t)sfb);put32(sb+16,(uint32_t)sfi);
 r=sf_fs_dev_write(&v->dev,2,sb);if(r)return r;
 return sf_fs_dev_write(&v->dev,3,sb+512);
}
static int block_alloc(SfFsVolume*v,uint32_t*out){
 SfExt2*e=ext2(v);
 uint8_t gd[EXT2_GD_BYTES],buf[EXT2_BLOCK_MAX];
 for(uint32_t group=0;group<e->groups;group++){
  int r=gd_read(v,group,gd);if(r)return r;
  uint32_t base=e->first_data_block+group*e->blocks_per_group;
  if(base>=e->blocks)continue;
  uint32_t limit=e->blocks-base;
  if(limit>e->blocks_per_group)limit=e->blocks_per_group;
  uint32_t bitmap=u32(gd);
  if(bitmap>=e->blocks)return SF_BAD_FORMAT;
  r=block_read(v,bitmap,buf);if(r)return r;
  for(uint32_t bit=0;bit<limit;bit++){
   if(buf[bit/8]&(1u<<(bit%8)))continue;
   buf[bit/8]|=(uint8_t)(1u<<(bit%8));
   r=block_write(v,bitmap,buf);if(r)return r;
   r=counters_adjust(v,group,-1,0,0);if(r)return r;
   r=block_zero(v,base+bit);if(r)return r;
   *out=base+bit;return 0;
  }
 }
 return SF_NO_SPACE;
}
static int block_free(SfFsVolume*v,uint32_t block){
 SfExt2*e=ext2(v);
 if(block<e->first_data_block||block>=e->blocks)return SF_BAD_FORMAT;
 uint32_t group=(block-e->first_data_block)/e->blocks_per_group;
 uint32_t bit=(block-e->first_data_block)%e->blocks_per_group;
 uint8_t gd[EXT2_GD_BYTES],buf[EXT2_BLOCK_MAX];
 int r=gd_read(v,group,gd);if(r)return r;
 uint32_t bitmap=u32(gd);
 if(bitmap>=e->blocks)return SF_BAD_FORMAT;
 r=block_read(v,bitmap,buf);if(r)return r;
 /* 幂等释放：掉电恢复可能重放已经清理过的块，位图已空闲时不再重复计数。 */
 if(!(buf[bit/8]&(1u<<(bit%8))))return 0;
 buf[bit/8]&=(uint8_t)~(1u<<(bit%8));
 r=block_write(v,bitmap,buf);if(r)return r;
 return counters_adjust(v,group,1,0,0);
}
static int inode_alloc(SfFsVolume*v,uint32_t*out){
 SfExt2*e=ext2(v);
 uint8_t gd[EXT2_GD_BYTES],buf[EXT2_BLOCK_MAX];
 for(uint32_t group=0;group<e->groups;group++){
  int r=gd_read(v,group,gd);if(r)return r;
  uint32_t first=group*e->inodes_per_group;
  if(first>=e->inodes)continue;
  uint32_t limit=e->inodes-first;
  if(limit>e->inodes_per_group)limit=e->inodes_per_group;
  uint32_t bitmap=u32(gd+4);
  if(bitmap>=e->blocks)return SF_BAD_FORMAT;
  r=block_read(v,bitmap,buf);if(r)return r;
  for(uint32_t bit=0;bit<limit;bit++){
   uint32_t ino=first+bit+1;
   if(ino<e->first_ino)continue;
   if(buf[bit/8]&(1u<<(bit%8)))continue;
   buf[bit/8]|=(uint8_t)(1u<<(bit%8));
   r=block_write(v,bitmap,buf);if(r)return r;
   r=counters_adjust(v,group,0,-1,0);if(r)return r;
   *out=ino;return 0;
  }
 }
 return SF_NO_SPACE;
}
static int inode_zero(SfFsVolume*v,uint32_t ino);
static int inode_free(SfFsVolume*v,uint32_t ino,int directory){
 SfExt2*e=ext2(v);
 if(ino<e->first_ino||ino>e->inodes)return SF_BAD_FORMAT;
 uint32_t group=(ino-1)/e->inodes_per_group,bit=(ino-1)%e->inodes_per_group;
 uint8_t gd[EXT2_GD_BYTES],buf[EXT2_BLOCK_MAX];
 int r=gd_read(v,group,gd);if(r)return r;
 uint32_t bitmap=u32(gd+4);
 if(bitmap>=e->blocks)return SF_BAD_FORMAT;
 r=block_read(v,bitmap,buf);if(r)return r;
 if(!(buf[bit/8]&(1u<<(bit%8))))return 0;
 /* 先清空 inode 再清位图：残留的 links/i_block 会被 fsck 判成未连接 inode。 */
 r=inode_zero(v,ino);
 if(r)return r;
 buf[bit/8]&=(uint8_t)~(1u<<(bit%8));
 r=block_write(v,bitmap,buf);if(r)return r;
 return counters_adjust(v,group,0,1,directory?-1:0);
}
static int inode_spot(SfFsVolume*v,uint32_t ino,uint64_t*lba,uint32_t*within){
 SfExt2*e=ext2(v);
 if(ino<1||ino>e->inodes)return SF_NOT_FOUND;
 uint32_t group=(ino-1)/e->inodes_per_group,index=(ino-1)%e->inodes_per_group;
 uint8_t gd[EXT2_GD_BYTES];
 int r=gd_read(v,group,gd);if(r)return r;
 uint64_t off=(uint64_t)u32(gd+8)*e->block_size+(uint64_t)index*e->inode_size;
 *lba=off/512u;*within=(uint32_t)(off%512u);
 return *within+e->inode_size>512u?SF_BAD_FORMAT:0;
}
static int inode_zero(SfFsVolume*v,uint32_t ino){
 uint64_t lba=0;uint32_t within=0;
 int r=inode_spot(v,ino,&lba,&within);if(r)return r;
 uint8_t sector[512];
 r=sf_fs_dev_read(&v->dev,lba,sector);if(r)return r;
 memset(sector+within,0,ext2(v)->inode_size);
 return sf_fs_dev_write(&v->dev,lba,sector);
}
/* 只改本驱动关心的字段，时间戳等未知字段原样保留。 */
static int inode_write(SfFsVolume*v,const Ext2Node*n){
 uint64_t lba=0;uint32_t within=0;
 int r=inode_spot(v,n->ino,&lba,&within);if(r)return r;
 uint8_t sector[512];
 r=sf_fs_dev_read(&v->dev,lba,sector);if(r)return r;
 uint8_t*in=sector+within;
 put16(in,n->mode);put16(in+2,n->uid);put32(in+4,(uint32_t)n->size);
 put32(in+8,n->atime);put32(in+12,n->ctime);put32(in+16,n->mtime);
 put16(in+24,n->gid);put16(in+26,n->links);put32(in+28,n->sectors);
 memcpy(in+40,n->block,60);
 put32(in+108,(uint32_t)(n->size>>32));
 return sf_fs_dev_write(&v->dev,lba,sector);
}
/* 写入路径的块映射：指针为空时分配零块，并同步 i_blocks。 */
static int bmap_alloc(SfFsVolume*v,Ext2Node*n,uint64_t index,uint32_t*out){
 SfExt2*e=ext2(v);
 uint32_t per=e->block_size/4u,spb=e->block_size/512u;
 uint8_t b1[EXT2_BLOCK_MAX],b2[EXT2_BLOCK_MAX],b3[EXT2_BLOCK_MAX];
 int r;
 if(index<12u){
  uint8_t*slot=n->block+index*4u;
  if(!u32(slot)){
   uint32_t block=0;r=block_alloc(v,&block);if(r)return r;
   put32(slot,block);n->sectors+=spb;n->dirty=1;
  }
  *out=u32(slot);return 0;
 }
 index-=12u;
 if(index<per){
  uint32_t block=u32(n->block+48);
  if(!block){r=block_alloc(v,&block);if(r)return r;put32(n->block+48,block);n->sectors+=spb;n->dirty=1;}
  r=block_read(v,block,b1);if(r)return r;
  uint8_t*slot=b1+(size_t)index*4u;int changed=0;
  if(!u32(slot)){
   uint32_t data=0;r=block_alloc(v,&data);if(r)return r;
   put32(slot,data);n->sectors+=spb;n->dirty=1;changed=1;
  }
  *out=u32(slot);
  return changed?block_write(v,block,b1):0;
 }
 index-=per;
 if(index<(uint64_t)per*per){
  uint32_t dind=u32(n->block+52);
  if(!dind){r=block_alloc(v,&dind);if(r)return r;put32(n->block+52,dind);n->sectors+=spb;n->dirty=1;}
  r=block_read(v,dind,b1);if(r)return r;
  size_t i1=(size_t)(index/per);
  uint32_t ind=u32(b1+i1*4u);int dch=0;
  if(!ind){r=block_alloc(v,&ind);if(r)return r;put32(b1+i1*4u,ind);n->sectors+=spb;n->dirty=1;dch=1;}
  r=block_read(v,ind,b2);if(r)return r;
  uint8_t*slot=b2+(size_t)(index%per)*4u;int ich=0;
  if(!u32(slot)){
   uint32_t data=0;r=block_alloc(v,&data);if(r)return r;
   put32(slot,data);n->sectors+=spb;n->dirty=1;ich=1;
  }
  *out=u32(slot);
  if(ich){r=block_write(v,ind,b2);if(r)return r;}
  if(dch){r=block_write(v,dind,b1);if(r)return r;}
  return 0;
 }
 index-=(uint64_t)per*per;
 if(index<(uint64_t)per*per*per){
  uint32_t tind=u32(n->block+56);
  if(!tind){r=block_alloc(v,&tind);if(r)return r;put32(n->block+56,tind);n->sectors+=spb;n->dirty=1;}
  r=block_read(v,tind,b1);if(r)return r;
  size_t l1=(size_t)(index/((uint64_t)per*per));
  uint32_t mid=u32(b1+l1*4u);int tch=0;
  if(!mid){r=block_alloc(v,&mid);if(r)return r;put32(b1+l1*4u,mid);n->sectors+=spb;n->dirty=1;tch=1;}
  r=block_read(v,mid,b2);if(r)return r;
  size_t l2=(size_t)((index/per)%per);
  uint32_t leaf=u32(b2+l2*4u);int mch=0;
  if(!leaf){r=block_alloc(v,&leaf);if(r)return r;put32(b2+l2*4u,leaf);n->sectors+=spb;n->dirty=1;mch=1;}
  r=block_read(v,leaf,b3);if(r)return r;
  uint8_t*slot=b3+(size_t)(index%per)*4u;int lch=0;
  if(!u32(slot)){
   uint32_t data=0;r=block_alloc(v,&data);if(r)return r;
   put32(slot,data);n->sectors+=spb;n->dirty=1;lch=1;
  }
  *out=u32(slot);
  if(lch){r=block_write(v,leaf,b3);if(r)return r;}
  if(mch){r=block_write(v,mid,b2);if(r)return r;}
  if(tch){r=block_write(v,tind,b1);if(r)return r;}
  return 0;
 }
 return SF_INVALID;
}
/* 清空某个逻辑块的指针，供截断使用。 */
static int bmap_clear(SfFsVolume*v,Ext2Node*n,uint64_t index){
 SfExt2*e=ext2(v);
 uint32_t per=e->block_size/4u;
 uint8_t b1[EXT2_BLOCK_MAX],b2[EXT2_BLOCK_MAX],b3[EXT2_BLOCK_MAX];
 int r;
 if(index<12u){put32(n->block+index*4u,0);return 0;}
 index-=12u;
 if(index<per){
  uint32_t block=u32(n->block+48);if(!block)return 0;
  r=block_read(v,block,b1);if(r)return r;
  put32(b1+(size_t)index*4u,0);
  return block_write(v,block,b1);
 }
 index-=per;
 if(index<(uint64_t)per*per){
  uint32_t dind=u32(n->block+52);if(!dind)return 0;
  r=block_read(v,dind,b1);if(r)return r;
  uint32_t ind=u32(b1+(size_t)(index/per)*4u);if(!ind)return 0;
  r=block_read(v,ind,b2);if(r)return r;
  put32(b2+(size_t)(index%per)*4u,0);
  return block_write(v,ind,b2);
 }
 index-=(uint64_t)per*per;
 if(index<(uint64_t)per*per*per){
  uint32_t tind=u32(n->block+56);if(!tind)return 0;
  r=block_read(v,tind,b1);if(r)return r;
  uint32_t mid=u32(b1+(size_t)(index/((uint64_t)per*per))*4u);if(!mid)return 0;
  r=block_read(v,mid,b2);if(r)return r;
  uint32_t leaf=u32(b2+(size_t)((index/per)%per)*4u);if(!leaf)return 0;
  r=block_read(v,leaf,b3);if(r)return r;
  put32(b3+(size_t)(index%per)*4u,0);
  return block_write(v,leaf,b3);
 }
 return SF_INVALID;
}
static int block_empty(SfFsVolume*v,uint32_t block,int*empty){
 uint8_t buf[EXT2_BLOCK_MAX];
 int r=block_read(v,block,buf);if(r)return r;
 *empty=1;
 for(uint32_t i=0;i<ext2(v)->block_size/4u;i++)if(u32(buf+i*4u)){*empty=0;break;}
 return 0;
}
/* 截断后回收已空的间接块，保证 i_blocks 与实际分配一致。 */
static int prune_indirect(SfFsVolume*v,Ext2Node*n){
 SfExt2*e=ext2(v);
 uint32_t spb=e->block_size/512u,per=e->block_size/4u;
 uint8_t b1[EXT2_BLOCK_MAX],b2[EXT2_BLOCK_MAX];
 int empty=0;
 uint32_t block=u32(n->block+48);
 int r;
 if(block){
  r=block_empty(v,block,&empty);if(r)return r;
  if(empty){r=block_free(v,block);if(r)return r;put32(n->block+48,0);n->sectors-=spb;n->dirty=1;}
 }
 block=u32(n->block+52);
 if(block){
  r=block_read(v,block,b1);if(r)return r;
  int changed=0;
  for(uint32_t i=0;i<per;i++){
   uint32_t child=u32(b1+i*4u);if(!child)continue;
   r=block_empty(v,child,&empty);if(r)return r;
   if(!empty)continue;
   r=block_free(v,child);if(r)return r;
   put32(b1+i*4u,0);n->sectors-=spb;changed=1;
  }
  if(changed){r=block_write(v,block,b1);if(r)return r;}
  int any=0;
  for(uint32_t i=0;i<per;i++)if(u32(b1+i*4u)){any=1;break;}
  if(!any){r=block_free(v,block);if(r)return r;put32(n->block+52,0);n->sectors-=spb;n->dirty=1;}
 }
 block=u32(n->block+56);
 if(block){
  r=block_read(v,block,b1);if(r)return r;
  int changed=0;
  for(uint32_t i=0;i<per;i++){
   uint32_t mid=u32(b1+i*4u);if(!mid)continue;
   r=block_read(v,mid,b2);if(r)return r;
   int mchanged=0;
   for(uint32_t j=0;j<per;j++){
    uint32_t leaf=u32(b2+j*4u);if(!leaf)continue;
    r=block_empty(v,leaf,&empty);if(r)return r;
    if(!empty)continue;
    r=block_free(v,leaf);if(r)return r;
    put32(b2+j*4u,0);n->sectors-=spb;mchanged=1;
   }
   if(mchanged){r=block_write(v,mid,b2);if(r)return r;}
   int many=0;
   for(uint32_t j=0;j<per;j++)if(u32(b2+j*4u)){many=1;break;}
   if(!many){
    r=block_free(v,mid);if(r)return r;
    put32(b1+i*4u,0);n->sectors-=spb;changed=1;
   }
  }
  if(changed){r=block_write(v,block,b1);if(r)return r;}
  int any=0;
  for(uint32_t i=0;i<per;i++)if(u32(b1+i*4u)){any=1;break;}
  if(!any){r=block_free(v,block);if(r)return r;put32(n->block+56,0);n->sectors-=spb;n->dirty=1;}
 }
 return 0;
}
/* 按指针树释放数据块：depth 为子树层数（0=直接数据指针，1/2 逐级向下）。
 * 只访问已分配的块，稀疏文件的删除与整文件清空不会退化成按文件大小扫描。 */
static int free_data_tree(SfFsVolume*v,uint32_t block,unsigned depth){
 if(!block)return 0;
 uint8_t buf[EXT2_BLOCK_MAX];
 int r=block_read(v,block,buf);if(r)return r;
 for(uint32_t i=0;i<ext2(v)->block_size/4u;i++){
  uint32_t child=u32(buf+i*4u);if(!child)continue;
  if(!depth)r=block_free(v,child);
  else r=free_data_tree(v,child,depth-1);
  if(r)return r;
 }
 return block_free(v,block);
}
/* 释放全部数据块与指针树并清空 i_block；调用方负责尺寸字段。 */
static int node_free_data_all(SfFsVolume*v,Ext2Node*n){
 int r=0;
 for(unsigned i=0;i<12;i++){
  uint32_t block=u32(n->block+i*4u);
  if(!block)continue;
  r=block_free(v,block);if(r)return r;
 }
 r=free_data_tree(v,u32(n->block+48),0);if(r)return r;
 r=free_data_tree(v,u32(n->block+52),1);if(r)return r;
 r=free_data_tree(v,u32(n->block+56),2);if(r)return r;
 memset(n->block,0,60);n->size=0;n->sectors=0;n->dirty=1;
 return 0;
}
static int node_free_all(SfFsVolume*v,Ext2Node*n){return node_free_data_all(v,n);}

/* ---------- 目录项写入 ---------- */
static uint32_t dir_need(unsigned nlen){return(8u+nlen+3u)/4u*4u;}
static void dirent_put(uint8_t*buf,uint32_t off,uint32_t rec,uint32_t ino,const char*name,unsigned nlen,unsigned type){
 memset(buf+off,0,rec);
 put32(buf+off,ino);put16(buf+off+4,rec);
 buf[off+6]=(uint8_t)nlen;buf[off+7]=(uint8_t)type;
 if(nlen)memcpy(buf+off+8,name,nlen);
}
static int dir_insert(SfFsVolume*v,Ext2Node*dir,const char*name,uint32_t ino,unsigned type){
 SfExt2*e=ext2(v);
 unsigned nlen=(unsigned)strlen(name);
 uint32_t need=dir_need(nlen);
 if(!dir->size||dir->size%e->block_size)return SF_BAD_FORMAT;
 uint64_t blocks=dir->size/e->block_size;
 uint8_t buf[EXT2_BLOCK_MAX];
 for(uint64_t index=0;index<blocks;index++){
  uint32_t phys=0;
  int r=bmap(v,dir,index,&phys);if(r)return r;
  if(!phys)continue;
  r=block_read(v,phys,buf);if(r)return r;
  for(uint32_t off=0;off+8u<=e->block_size;){
   uint32_t rec=u16(buf+off+4);
   if(rec<8u||off+rec>e->block_size)return SF_BAD_FORMAT;
   if(!u32(buf+off)&&rec>=need){
    if(rec-need>=8u){
     dirent_put(buf,off,need,ino,name,nlen,type);
     dirent_put(buf,off+need,rec-need,0,"",0,0);
    }else dirent_put(buf,off,rec,ino,name,nlen,type);
    return block_write(v,phys,buf);
   }
   if(off+rec==e->block_size){
    uint32_t taken=dir_need(buf[off+6]);
    if(taken<rec&&rec-taken>=need){
     put16(buf+off+4,taken);
     dirent_put(buf,off+taken,rec-taken,ino,name,nlen,type);
     return block_write(v,phys,buf);
    }
   }
   off+=rec;
  }
 }
 uint32_t phys=0;
 int r=bmap_alloc(v,dir,blocks,&phys);if(r)return r;
 r=block_read(v,phys,buf);if(r)return r;
 dirent_put(buf,0,e->block_size,ino,name,nlen,type);
 r=block_write(v,phys,buf);if(r)return r;
 dir->size+=e->block_size;dir->dirty=1;
 return 0;
}
static int dir_remove(SfFsVolume*v,Ext2Node*dir,const char*name){
 SfExt2*e=ext2(v);
 size_t want=strlen(name);
 uint64_t blocks=(dir->size+e->block_size-1)/e->block_size;
 uint8_t buf[EXT2_BLOCK_MAX];
 for(uint64_t index=0;index<blocks;index++){
  uint32_t phys=0;
  int r=bmap(v,dir,index,&phys);if(r)return r;
  if(!phys)continue;
  r=block_read(v,phys,buf);if(r)return r;
  uint32_t previous=0;int have=0;
  uint64_t limit=dir->size-index*e->block_size;
  if(limit>e->block_size)limit=e->block_size;
  for(uint32_t off=0;off+8u<=limit;){
   uint32_t rec=u16(buf+off+4);
   if(rec<8u||off+rec>limit)return SF_BAD_FORMAT;
   if(u32(buf+off)){
    unsigned nlen=buf[off+6];
    if(nlen+8u>rec)return SF_BAD_FORMAT;
    if(nlen==want&&!memcmp(buf+off+8,name,want)){
     if(have){
      uint32_t merged=u16(buf+previous+4)+rec;
      put16(buf+previous+4,merged);
     }else put32(buf+off,0);
     return block_write(v,phys,buf);
    }
   }
   previous=off;have=1;
   off+=rec;
  }
 }
 return SF_NOT_FOUND;
}
static int dir_update_dotdot(SfFsVolume*v,const Ext2Node*dir,uint32_t parent){
 SfExt2*e=ext2(v);
 uint64_t blocks=(dir->size+e->block_size-1)/e->block_size;
 uint8_t buf[EXT2_BLOCK_MAX];
 for(uint64_t index=0;index<blocks;index++){
  uint32_t phys=0;
  int r=bmap(v,dir,index,&phys);if(r)return r;
  if(!phys)continue;
  r=block_read(v,phys,buf);if(r)return r;
  uint64_t limit=dir->size-index*e->block_size;
  if(limit>e->block_size)limit=e->block_size;
  for(uint32_t off=0;off+8u<=limit;){
   uint32_t rec=u16(buf+off+4);
   if(rec<8u||off+rec>limit)return SF_BAD_FORMAT;
   if(u32(buf+off)&&buf[off+6]==2u&&buf[off+8]=='.'&&buf[off+9]=='.'){
    put32(buf+off,parent);
    return block_write(v,phys,buf);
   }
   off+=rec;
  }
 }
 return SF_NOT_FOUND;
}
static int dir_is_empty(SfFsVolume*v,const Ext2Node*dir){
 SfExt2*e=ext2(v);
 uint64_t blocks=(dir->size+e->block_size-1)/e->block_size;
 uint8_t buf[EXT2_BLOCK_MAX];
 for(uint64_t index=0;index<blocks;index++){
  uint32_t phys=0;
  int r=bmap(v,dir,index,&phys);if(r)return r;
  if(!phys)continue;
  r=block_read(v,phys,buf);if(r)return r;
  uint64_t limit=dir->size-index*e->block_size;
  if(limit>e->block_size)limit=e->block_size;
  for(uint32_t off=0;off+8u<=limit;){
   uint32_t rec=u16(buf+off+4);
   if(rec<8u||off+rec>limit)return SF_BAD_FORMAT;
   if(u32(buf+off)){
    unsigned nlen=buf[off+6];
    if(nlen+8u>rec)return SF_BAD_FORMAT;
    int dot=nlen==1u&&buf[off+8]=='.';
    int dotdot=nlen==2u&&buf[off+8]=='.'&&buf[off+9]=='.';
    if(!dot&&!dotdot)return SF_BUSY;
   }
   off+=rec;
  }
 }
 return 0;
}
static int parent_of(SfFsVolume*v,const char*path,Ext2Node*parent,char leaf[SF_FS_NAME_MAX+1]){
 char prefix[SF_FS_PATH_MAX];
 int r=split_leaf(path,prefix,leaf);if(r)return r;
 r=resolve(v,prefix,parent);if(r)return r;
 if((parent->mode&EXT2_S_IFMT)!=EXT2_S_IFDIR)return SF_NOT_FOUND;
 return 0;
}

/* ---------- 原子 rename：两阶段意图与挂载回放 ---------- */
typedef struct {
 uint64_t seq;
 uint32_t src_parent,src_ino,src_links;
 uint32_t dst_parent,dst_ino,dst_links;
 uint32_t src_parent_links,dst_parent_links;
 uint32_t is_dir,dst_is_dir,src_len,dst_len;
 char src_name[SF_FS_NAME_MAX+1],dst_name[SF_FS_NAME_MAX+1];
} Ext2Intent;

static uint64_t get64(const uint8_t*p){return(uint64_t)u32(p)|((uint64_t)u32(p+4)<<32);}
static void put64(uint8_t*p,uint64_t n){for(unsigned i=0;i<8;i++)p[i]=(uint8_t)(n>>(i*8));}
static uint32_t crc32(const uint8_t*p,size_t bytes){
 uint32_t crc=0xFFFFFFFFu;
 for(size_t i=0;i<bytes;i++){
  crc^=p[i];
  for(unsigned bit=0;bit<8;bit++)crc=(crc&1u)?(crc>>1)^0xEDB88320u:(crc>>1);
 }
 return~crc;
}
static int intent_encode(const Ext2Intent*in,uint8_t out[EXT2_INTENT_BYTES]){
 if(in->src_len==0||in->src_len>SF_FS_NAME_MAX||in->dst_len==0||in->dst_len>SF_FS_NAME_MAX)return SF_INVALID;
 memset(out,0,EXT2_INTENT_BYTES);
 memcpy(out,EXT2_INTENT_MAGIC,8);
 put32(out+8,EXT2_INTENT_VERSION);put32(out+12,0);put64(out+16,in->seq);
 put32(out+24,in->src_parent);put32(out+28,in->src_ino);put32(out+32,in->src_links);
 put32(out+36,in->dst_parent);put32(out+40,in->dst_ino);put32(out+44,in->dst_links);
 put32(out+48,in->src_parent_links);put32(out+52,in->dst_parent_links);
 put32(out+56,in->is_dir);put32(out+60,in->dst_is_dir);
 put32(out+64,in->src_len);put32(out+68,in->dst_len);
 memcpy(out+72,in->src_name,in->src_len);
 memcpy(out+328,in->dst_name,in->dst_len);
 put32(out+EXT2_INTENT_CRC_OFF,crc32(out,EXT2_INTENT_CRC_OFF));
 return 0;
}
/* 返回 SF_NOT_FOUND 表示没有可重放的意图（全零、撕裂写或损坏）。 */
static int intent_decode(const uint8_t*in,Ext2Intent*out){
 if(memcmp(in,EXT2_INTENT_MAGIC,8)||u32(in+8)!=EXT2_INTENT_VERSION)return SF_NOT_FOUND;
 if(crc32(in,EXT2_INTENT_CRC_OFF)!=u32(in+EXT2_INTENT_CRC_OFF))return SF_NOT_FOUND;
 memset(out,0,sizeof(*out));
 out->seq=get64(in+16);out->src_parent=u32(in+24);out->src_ino=u32(in+28);out->src_links=u32(in+32);
 out->dst_parent=u32(in+36);out->dst_ino=u32(in+40);out->dst_links=u32(in+44);
 out->src_parent_links=u32(in+48);out->dst_parent_links=u32(in+52);
 out->is_dir=u32(in+56);out->dst_is_dir=u32(in+60);out->src_len=u32(in+64);out->dst_len=u32(in+68);
 if(!out->src_parent||!out->src_ino||!out->dst_parent||out->is_dir>1u||out->dst_is_dir>1u||
    !out->src_len||out->src_len>SF_FS_NAME_MAX||!out->dst_len||out->dst_len>SF_FS_NAME_MAX)return SF_NOT_FOUND;
 memcpy(out->src_name,in+72,out->src_len);out->src_name[out->src_len]=0;
 memcpy(out->dst_name,in+328,out->dst_len);out->dst_name[out->dst_len]=0;
 return 0;
}
static int intent_file_inode(SfFsVolume*v,uint32_t*ino){
 Ext2Node root;int r=inode_read(v,2,&root);if(r)return r;
 if((root.mode&EXT2_S_IFMT)!=EXT2_S_IFDIR)return SF_BAD_FORMAT;
 return dir_lookup(v,&root,EXT2_INTENT_NAME,ino);
}
static int intent_create_file(SfFsVolume*v,uint32_t*out){
 Ext2Node root;int r=inode_read(v,2,&root);if(r)return r;
 uint32_t ino=0;r=inode_alloc(v,&ino);if(r)return r;
 Ext2Node node;memset(&node,0,sizeof(node));
 node.ino=ino;node.mode=(uint16_t)(EXT2_S_IFREG|0600u);node.links=1;
 uint64_t now=now_sec(v);if(now)node.atime=node.mtime=node.ctime=(uint32_t)now;
 r=inode_zero(v,ino);if(!r)r=inode_write(v,&node);
 if(!r)r=dir_insert(v,&root,EXT2_INTENT_NAME,ino,1u);
 if(r){inode_free(v,ino,0);return r;}
 *out=ino;return 0;
}
static int intent_ensure(SfFsVolume*v,Ext2Node*file){
 uint32_t ino=0;int r=intent_file_inode(v,&ino);
 if(r==SF_NOT_FOUND){r=intent_create_file(v,&ino);if(r)return r;}
 else if(r)return r;
 r=inode_read(v,ino,file);if(r)return r;
 if((file->mode&EXT2_S_IFMT)!=EXT2_S_IFREG)return SF_BAD_FORMAT;
 return 0;
}
static int intent_reserve(SfFsVolume*v,Ext2Node*file){
 SfExt2*e=ext2(v);
 if(file->size<EXT2_INTENT_BYTES){file->size=EXT2_INTENT_BYTES;file->dirty=1;}
 uint32_t blocks=(EXT2_INTENT_BYTES+e->block_size-1u)/e->block_size;
 for(uint32_t i=0;i<blocks;i++){
  uint32_t phys=0;int r=bmap_alloc(v,file,i,&phys);if(r)return r;
 }
 return inode_write(v,file);
}
static int intent_store(SfFsVolume*v,const uint8_t data[EXT2_INTENT_BYTES]){
 Ext2Node file;int r=intent_ensure(v,&file);if(r)return r;
 r=intent_reserve(v,&file);if(r)return r;
 SfExt2*e=ext2(v);uint8_t buf[EXT2_BLOCK_MAX];
 for(uint32_t off=0;off<EXT2_INTENT_BYTES;){
  uint32_t index=off/e->block_size,within=off%e->block_size;
  uint32_t chunk=e->block_size-within;
  if(chunk>EXT2_INTENT_BYTES-off)chunk=EXT2_INTENT_BYTES-off;
  uint32_t phys=0;r=bmap_alloc(v,&file,index,&phys);if(r)return r;
  r=block_read(v,phys,buf);if(r)return r;
  memcpy(buf+within,data+off,chunk);
  r=block_write(v,phys,buf);if(r)return r;
  off+=chunk;
 }
 uint64_t now=now_sec(v);if(now){file.mtime=(uint32_t)now;file.ctime=(uint32_t)now;}
 return inode_write(v,&file);
}
static int intent_read(SfFsVolume*v,uint8_t data[EXT2_INTENT_BYTES]){
 uint32_t ino=0;int r=intent_file_inode(v,&ino);
 if(r)return r;
 Ext2Node file;r=inode_read(v,ino,&file);if(r)return r;
 if((file.mode&EXT2_S_IFMT)!=EXT2_S_IFREG||file.size<EXT2_INTENT_BYTES)return SF_NOT_FOUND;
 SfExt2*e=ext2(v);uint8_t buf[EXT2_BLOCK_MAX];
 memset(data,0,EXT2_INTENT_BYTES);
 for(uint32_t off=0;off<EXT2_INTENT_BYTES;){
  uint32_t index=off/e->block_size,within=off%e->block_size;
  uint32_t chunk=e->block_size-within;
  if(chunk>EXT2_INTENT_BYTES-off)chunk=EXT2_INTENT_BYTES-off;
  uint32_t phys=0;r=bmap(v,&file,index,&phys);if(r)return r;
  if(phys){r=block_read(v,phys,buf);if(r)return r;memcpy(data+off,buf+within,chunk);}
  off+=chunk;
 }
 return 0;
}
static int intent_clear(SfFsVolume*v){
 static const uint8_t zero[EXT2_INTENT_BYTES];
 int r=intent_store(v,zero);if(r)return r;
 r=sf_fs_dev_flush(&v->dev);if(r)return r;
 /* 正常路径不留下隐藏文件：清空记录后再摘目录项、释放 inode 与数据块。
  * 任何一步中断都只会留下无意图的孤立文件，fsck 可回收。 */
 uint32_t ino=0;r=intent_file_inode(v,&ino);
 if(r==SF_NOT_FOUND)return 0;
 if(r)return r;
 Ext2Node root;r=inode_read(v,2,&root);if(r)return r;
 r=dir_remove(v,&root,EXT2_INTENT_NAME);if(r)return r;
 r=inode_write(v,&root);if(r)return r;
 Ext2Node file;r=inode_read(v,ino,&file);if(r)return r;
 if((file.mode&EXT2_S_IFMT)==EXT2_S_IFREG){r=node_free_data_all(v,&file);if(r)return r;}
 r=inode_free(v,ino,0);if(r)return r;
 return sf_fs_dev_flush(&v->dev);
}
/* 目录插入前检查：已有可用槽位，或空闲块数足以承担扩展所需的数据块与
 * 间接块。提交意图后不再因为空间不足而失败在半提交状态。 */
static int bmap_alloc_cost(SfFsVolume*v,const Ext2Node*n,uint64_t index,unsigned*cost){
 SfExt2*e=ext2(v);uint32_t per=e->block_size/4u;
 uint8_t b1[EXT2_BLOCK_MAX],b2[EXT2_BLOCK_MAX],b3[EXT2_BLOCK_MAX];
 int r;
 if(index<12u){*cost=u32(n->block+index*4u)?0:1;return 0;}
 index-=12u;
 if(index<per){
  uint32_t block=u32(n->block+48);
  if(!block){*cost=2;return 0;}
  r=block_read(v,block,b1);if(r)return r;
  *cost=u32(b1+(size_t)index*4u)?0:1;return 0;
 }
 index-=per;
 if(index<(uint64_t)per*per){
  uint32_t dind=u32(n->block+52);
  if(!dind){*cost=3;return 0;}
  r=block_read(v,dind,b1);if(r)return r;
  uint32_t ind=u32(b1+(size_t)(index/per)*4u);
  if(!ind){*cost=2;return 0;}
  r=block_read(v,ind,b2);if(r)return r;
  *cost=u32(b2+(size_t)(index%per)*4u)?0:1;return 0;
 }
 index-=(uint64_t)per*per;
 if(index<(uint64_t)per*per*per){
  uint32_t tind=u32(n->block+56);
  if(!tind){*cost=4;return 0;}
  r=block_read(v,tind,b1);if(r)return r;
  uint32_t mid=u32(b1+(size_t)(index/((uint64_t)per*per))*4u);
  if(!mid){*cost=3;return 0;}
  r=block_read(v,mid,b2);if(r)return r;
  uint32_t leaf=u32(b2+(size_t)((index/per)%per)*4u);
  if(!leaf){*cost=2;return 0;}
  r=block_read(v,leaf,b3);if(r)return r;
  *cost=u32(b3+(size_t)(index%per)*4u)?0:1;return 0;
 }
 return SF_INVALID;
}
static int dir_can_insert(SfFsVolume*v,const Ext2Node*dir,const char*name){
 SfExt2*e=ext2(v);uint32_t need=dir_need((unsigned)strlen(name));
 if(!dir->size||dir->size%e->block_size)return SF_BAD_FORMAT;
 uint64_t blocks=dir->size/e->block_size;
 uint8_t buf[EXT2_BLOCK_MAX];
 for(uint64_t index=0;index<blocks;index++){
  uint32_t phys=0;int r=bmap(v,dir,index,&phys);if(r)return r;
  if(!phys)continue;
  r=block_read(v,phys,buf);if(r)return r;
  for(uint32_t off=0;off+8u<=e->block_size;){
   uint32_t rec=u16(buf+off+4);
   if(rec<8u||off+rec>e->block_size)return SF_BAD_FORMAT;
   if(!u32(buf+off)&&rec>=need)return 0;
   if(off+rec==e->block_size){
    uint32_t taken=dir_need(buf[off+6]);
    if(taken<rec&&rec-taken>=need)return 0;
   }
   off+=rec;
  }
 }
 unsigned cost=0;int r=bmap_alloc_cost(v,dir,blocks,&cost);if(r)return r;
 uint8_t sector[512];r=sf_fs_dev_read(&v->dev,2,sector);if(r)return r;
 uint32_t free=u32(sector+12);
 return cost>free?SF_NO_SPACE:0;
}
static int intent_apply(SfFsVolume*v,const Ext2Intent*in){
 if(!in->src_ino||!in->src_parent||!in->dst_parent||in->is_dir>1||in->dst_is_dir>1)return SF_BAD_FORMAT;
 Ext2Node src,p1,p2;
 int r=inode_read(v,in->src_ino,&src);if(r)return r;
 r=inode_read(v,in->src_parent,&p1);if(r)return r;
 r=inode_read(v,in->dst_parent,&p2);if(r)return r;
 if((p1.mode&EXT2_S_IFMT)!=EXT2_S_IFDIR||(p2.mode&EXT2_S_IFMT)!=EXT2_S_IFDIR)return SF_BAD_FORMAT;
 int src_dir=(src.mode&EXT2_S_IFMT)==EXT2_S_IFDIR;
 if((unsigned)src_dir!=in->is_dir)return SF_BAD_FORMAT;
 int same=in->src_parent==in->dst_parent;
 /* 1. 目标名字必须指向源 inode。 */
 uint32_t have=0;
 r=dir_lookup(v,&p2,in->dst_name,&have);
 if(r==SF_NOT_FOUND){
  r=dir_insert(v,&p2,in->dst_name,in->src_ino,in->is_dir?2u:1u);if(r)return r;
  p2.dirty=1;
 }else if(r)return r;
 else if(have!=in->src_ino){
  r=dir_remove(v,&p2,in->dst_name);if(r)return r;
  r=dir_insert(v,&p2,in->dst_name,in->src_ino,in->is_dir?2u:1u);if(r)return r;
  p2.dirty=1;
 }
 /* 同名目录项在同一父目录时，removal 也必须作用于包含插入结果的 p2。 */
 Ext2Node*sp=same?&p2:&p1;
 /* 2. 旧名字必须消失。 */
 r=dir_lookup(v,sp,in->src_name,&have);
 if(r==SF_NOT_FOUND){}
 else if(r)return r;
 else if(have==in->src_ino){r=dir_remove(v,sp,in->src_name);if(r)return r;sp->dirty=1;}
 else return SF_BAD_FORMAT;
 /* 3. 被覆盖的目标 inode：多于一个硬链接只减计数，最后一个名字释放。 */
 if(in->dst_ino&&in->dst_ino!=in->src_ino){
  Ext2Node victim;r=inode_read(v,in->dst_ino,&victim);
  if(r==SF_NOT_FOUND){}
  else if(r)return r;
  else if((victim.mode&EXT2_S_IFMT)!=0){
   int victim_dir=(victim.mode&EXT2_S_IFMT)==EXT2_S_IFDIR;
   if((unsigned)victim_dir!=in->dst_is_dir)return SF_BAD_FORMAT;
   if(!in->dst_links){
    r=node_free_data_all(v,&victim);if(r)return r;
    r=inode_free(v,in->dst_ino,victim_dir);if(r)return r;
   }else{
    victim.links=(uint16_t)in->dst_links;victim.dirty=1;
    uint64_t now=now_sec(v);if(now)victim.ctime=(uint32_t)now;
    r=inode_write(v,&victim);if(r)return r;
   }
  }
 }
 /* 4. 元数据：链接计数与目录的 .. 指针。 */
 uint64_t now=now_sec(v);
 if(src.links!=in->src_links){src.links=(uint16_t)in->src_links;src.dirty=1;}
 if(in->is_dir&&!same){r=dir_update_dotdot(v,&src,p2.ino);if(r)return r;}
 if(same){
  if(p2.links!=in->src_parent_links){p2.links=(uint16_t)in->src_parent_links;p2.dirty=1;}
  if(p2.dirty&&now)p2.ctime=(uint32_t)now;
  if(p2.dirty){r=inode_write(v,&p2);if(r)return r;}
 }else{
  if(p1.links!=in->src_parent_links){p1.links=(uint16_t)in->src_parent_links;p1.dirty=1;}
  if(p2.links!=in->dst_parent_links){p2.links=(uint16_t)in->dst_parent_links;p2.dirty=1;}
  if(now){if(p1.dirty)p1.ctime=(uint32_t)now;if(p2.dirty)p2.ctime=(uint32_t)now;}
  if(p1.dirty){r=inode_write(v,&p1);if(r)return r;}
  if(p2.dirty){r=inode_write(v,&p2);if(r)return r;}
 }
 if(src.dirty){if(now)src.ctime=(uint32_t)now;r=inode_write(v,&src);if(r)return r;}
 return sf_fs_dev_flush(&v->dev);
}
static int intent_recover(SfFsVolume*v){
 if(!v->writable)return 0;
 uint8_t data[EXT2_INTENT_BYTES];
 int r=intent_read(v,data);
 if(r==SF_NOT_FOUND)return 0;
 if(r)return r;
 Ext2Intent in;
 r=intent_decode(data,&in);
 if(r==SF_NOT_FOUND)return 0;
 if(r)return r;
 r=intent_apply(v,&in);
 if(r)return r;
 return intent_clear(v);
}

/* ---------- 只读操作 ---------- */
static int ext2_probe(SfFsDev*dev){SfExt2 probe;return parse_super(&probe,dev);}
static int ext2_mount(SfFsVolume*v,SfFsDev*dev,const SfFsMountOptions*options){
 if(!v->state||v->state_bytes<sizeof(SfExt2))return SF_INVALID;
 SfExt2*e=ext2(v);
 int r=parse_super(e,dev);if(r)return r;
 Ext2Node root;
 r=inode_read(v,2,&root);if(r)return r;
 if((root.mode&EXT2_S_IFMT)!=EXT2_S_IFDIR||!root.links)return SF_BAD_FORMAT;
 /* 只读介质、只读挂载与只读请求三者取与；ext2 没有日志，写是直接落盘。 */
 v->writable=options&&options->writable&&!(options->flags&SF_FS_MNT_READ_ONLY)&&dev->write?1u:0u;
 /* 可写挂载先完成已提交的 rename；只读挂载不改盘，保留意图供下次可写挂载重放。 */
 r=intent_recover(v);if(r)return r;
 memcpy(v->volume_id,e->uuid,sizeof(v->volume_id));
 return 0;
}
static int ext2_unmount(SfFsVolume*v){return v->writable?sf_fs_dev_flush(&v->dev):0;}
static int ext2_statfs(SfFsVolume*v,SfFsStatFs*out){
 if(!out)return SF_INVALID;
 SfExt2*e=ext2(v);
 uint64_t free_blocks=0,free_inodes=0;
 for(uint32_t group=0;group<e->groups;group++){
  uint8_t gd[EXT2_GD_BYTES];
  int r=gd_read(v,group,gd);if(r)return r;
  free_blocks+=u16(gd+12);free_inodes+=u16(gd+14);
 }
 memset(out,0,sizeof(*out));
 out->total_bytes=(uint64_t)e->blocks*e->block_size;
 out->free_bytes=free_blocks*e->block_size;
 out->total_objects=e->inodes;
 out->free_objects=free_inodes;
 out->block_bytes=e->block_size;
 return 0;
}
static int ext2_stat(SfFsVolume*v,const char*path,SfFsStat*out){
 if(!out)return SF_INVALID;
 Ext2Node n;
 int r=resolve(v,path,&n);if(r)return r;
 int dir=(n.mode&EXT2_S_IFMT)==EXT2_S_IFDIR;
 if(!dir&&(n.mode&EXT2_S_IFMT)!=EXT2_S_IFREG)return SF_BAD_FORMAT;
 out->bytes=dir?0:n.size;
 out->kind=dir?SF_FS_KIND_DIR:SF_FS_KIND_FILE;
 out->reserved=0;
 return 0;
}
static int ext2_getattr(SfFsVolume*v,const char*path,SfFsAttr*out){
 if(!out)return SF_INVALID;
 Ext2Node n;
 int r=resolve(v,path,&n);if(r)return r;
 int dir=(n.mode&EXT2_S_IFMT)==EXT2_S_IFDIR;
 if(!dir&&(n.mode&EXT2_S_IFMT)!=EXT2_S_IFREG)return SF_BAD_FORMAT;
 memset(out,0,sizeof(*out));
 out->size=dir?0:n.size;
 out->mode=n.mode&0777u;out->uid=n.uid;out->gid=n.gid;
 out->links=n.links?n.links:1;
 out->atime=n.atime;out->mtime=n.mtime;out->ctime=n.ctime;
 out->kind=dir?SF_FS_KIND_DIR:SF_FS_KIND_FILE;
 if(!v->writable||!(n.mode&0222u))out->flags|=SF_FS_ATTR_READ_ONLY;
 return 0;
}
static int ext2_setattr(SfFsVolume*v,const char*path,const SfFsAttr*in){
 if(!v->writable)return SF_READ_ONLY;
 if(!in)return SF_INVALID;
 Ext2Node n;
 int r=resolve(v,path,&n);if(r)return r;
 /* 三个字段都按给定值覆盖；文件类型位永远由 inode 自身决定。 */
 n.mode=(uint16_t)((n.mode&EXT2_S_IFMT)|(in->mode&0777u));
 n.uid=(uint16_t)in->uid;
 n.gid=(uint16_t)in->gid;
 uint64_t now=now_sec(v);
 if(now)n.ctime=(uint32_t)now;
 n.dirty=1;
 return inode_write(v,&n);
}
typedef struct {
 uint64_t want,seen;
 char*name;
 size_t size;
 unsigned*type;
 int found;
} EnumCtx;
static int enum_visit(void*context,uint32_t ino,const char*name,unsigned nlen,unsigned type){
 EnumCtx*e=context;(void)ino;
 if(!strcmp(name,".")||!strcmp(name,"..")||!strcmp(name,EXT2_INTENT_NAME))return 0;
 if(e->seen++!=e->want)return 0;
 if((size_t)nlen+1u>e->size)return SF_NO_SPACE;
 memcpy(e->name,name,(size_t)nlen+1u);
 if(e->type)*e->type=type==2u?SF_FS_KIND_DIR:SF_FS_KIND_FILE;
 e->found=1;
 return 1;
}
static int ext2_readdir(SfFsVolume*v,const char*path,uint64_t index,char*name,size_t size,unsigned*type){
 if(!name)return SF_INVALID;
 Ext2Node dir;
 int r=resolve(v,path,&dir);if(r)return r;
 if((dir.mode&EXT2_S_IFMT)!=EXT2_S_IFDIR)return SF_INVALID;
 EnumCtx c={index,0,name,size,type,0};
 r=dir_iterate(v,&dir,enum_visit,&c);
 if(r==1)return 0;
 return r?r:SF_NOT_FOUND;
}
static long ext2_read_op(SfFsVolume*v,const char*path,uint64_t offset,void*out,size_t bytes){
 if(bytes&&!out)return SF_INVALID;
 Ext2Node n;
 int r=resolve(v,path,&n);if(r)return r;
 if((n.mode&EXT2_S_IFMT)==EXT2_S_IFDIR)return SF_INVALID;
 if((n.mode&EXT2_S_IFMT)!=EXT2_S_IFREG)return SF_BAD_FORMAT;
 if(offset>=n.size||!bytes)return 0;
 if((uint64_t)bytes>n.size-offset)bytes=(size_t)(n.size-offset);
 SfExt2*e=ext2(v);
 uint8_t buf[EXT2_BLOCK_MAX];
 uint8_t*dst=out;
 size_t left=bytes;
 while(left){
  uint32_t phys=0;
  r=bmap(v,&n,offset/e->block_size,&phys);if(r)return r;
  uint32_t within=(uint32_t)(offset%e->block_size);
  size_t chunk=e->block_size-within;
  if(chunk>left)chunk=left;
  if(!phys)memset(dst,0,chunk);
  else{r=block_read(v,phys,buf);if(r)return r;memcpy(dst,buf+within,chunk);}
  dst+=chunk;left-=chunk;offset+=chunk;
 }
 /* relatime：一天内重复读不写 inode，避免只读负载把元数据反复落盘。 */
 uint64_t now=now_sec(v);
 if(v->writable&&now&&(uint32_t)now>=n.atime+86400u){
  n.atime=(uint32_t)now;
  inode_write(v,&n);
 }
 return(long)bytes;
}
static long ext2_write_op(SfFsVolume*v,const char*path,uint64_t offset,const void*data,size_t bytes){
 if(!v->writable)return SF_READ_ONLY;
 if(bytes&&!data)return SF_INVALID;
 Ext2Node n;
 int r=resolve(v,path,&n);if(r)return r;
 if((n.mode&EXT2_S_IFMT)==EXT2_S_IFDIR)return SF_INVALID;
 if((n.mode&EXT2_S_IFMT)!=EXT2_S_IFREG)return SF_BAD_FORMAT;
 if(!bytes)return 0;
 if(offset+bytes<offset)return SF_NO_SPACE;
 SfExt2*e=ext2(v);
 uint8_t buf[EXT2_BLOCK_MAX];
 const uint8_t*src=data;
 size_t left=bytes;
 uint64_t position=offset;
 while(left){
  uint32_t phys=0;
  r=bmap_alloc(v,&n,position/e->block_size,&phys);if(r)return r;
  uint32_t within=(uint32_t)(position%e->block_size);
  size_t chunk=e->block_size-within;
  if(chunk>left)chunk=left;
  r=block_read(v,phys,buf);if(r)return r;
  memcpy(buf+within,src,chunk);
  r=block_write(v,phys,buf);if(r)return r;
  src+=chunk;left-=chunk;position+=chunk;
 }
 if(position>0x7FFFFFFFull){
  r=feature_set(v,100,EXT2_RO_COMPAT_LARGE_FILE);if(r)return r;
 }
 if(position>n.size)n.size=position;
 uint64_t now=now_sec(v);
 if(now){n.mtime=(uint32_t)now;n.ctime=(uint32_t)now;}
 r=inode_write(v,&n);if(r)return r;
 return(long)bytes;
}
static int ext2_truncate(SfFsVolume*v,const char*path,uint64_t bytes){
 if(!v->writable)return SF_READ_ONLY;
 Ext2Node n;
 int r=resolve(v,path,&n);if(r)return r;
 if((n.mode&EXT2_S_IFMT)==EXT2_S_IFDIR)return SF_INVALID;
 if((n.mode&EXT2_S_IFMT)!=EXT2_S_IFREG)return SF_BAD_FORMAT;
 if(bytes==n.size)return 0;
 uint64_t now=now_sec(v);
 if(now){n.mtime=(uint32_t)now;n.ctime=(uint32_t)now;}
 SfExt2*e=ext2(v);
 uint32_t spb=e->block_size/512u;
 if(bytes<n.size){
  if(!bytes){
   /* 清空：先发布 0 尺寸，再按指针树释放；巨型稀疏文件也不需要逐块扫描。 */
   n.size=0;n.dirty=1;
   r=inode_write(v,&n);if(r)return r;
   r=node_free_data_all(v,&n);if(r)return r;
   return inode_write(v,&n);
  }
  uint64_t old_blocks=(n.size+e->block_size-1)/e->block_size;
  uint64_t keep=(bytes+e->block_size-1)/e->block_size;
  n.size=bytes;n.dirty=1;
  /* 先发布更小的尺寸：崩溃时最多留下不可达的已分配块，而不是让 inode
   * 指向已经释放的块。 */
  r=inode_write(v,&n);if(r)return r;
  /* 同一块内的尾部字节必须清零，否则将来扩展文件会读到旧数据。 */
  if(bytes&&bytes%e->block_size){
   uint32_t phys=0;
   r=bmap(v,&n,bytes/e->block_size,&phys);if(r)return r;
   if(phys){
    uint8_t buf[EXT2_BLOCK_MAX];
    r=block_read(v,phys,buf);if(r)return r;
    memset(buf+bytes%e->block_size,0,e->block_size-(uint32_t)(bytes%e->block_size));
    r=block_write(v,phys,buf);if(r)return r;
   }
  }
  for(uint64_t index=keep;index<old_blocks;index++){
   uint32_t phys=0;
   r=bmap(v,&n,index,&phys);if(r)return r;
   if(!phys)continue;
   r=bmap_clear(v,&n,index);if(r)return r;
   r=block_free(v,phys);if(r)return r;
   n.sectors-=spb;
  }
  r=prune_indirect(v,&n);if(r)return r;
 }else{
  /* 扩大只改大小，空洞读取补零，真正写入时再分配块。 */
  if(bytes>0x7FFFFFFFull){
   r=feature_set(v,100,EXT2_RO_COMPAT_LARGE_FILE);if(r)return r;
  }
  n.size=bytes;n.dirty=1;
 }
 return inode_write(v,&n);
}
static int ext2_create(SfFsVolume*v,const char*path,int directory){
 if(!v->writable)return SF_READ_ONLY;
 Ext2Node parent;
 char leaf[SF_FS_NAME_MAX+1];
 int r=parent_of(v,path,&parent,leaf);if(r)return r;
 uint32_t existing=0;
 r=dir_lookup(v,&parent,leaf,&existing);
 if(!r)return SF_BUSY;
 if(r!=SF_NOT_FOUND)return r;
 SfExt2*e=ext2(v);
 uint32_t ino=0;
 r=inode_alloc(v,&ino);if(r)return r;
 Ext2Node node;
 memset(&node,0,sizeof(node));
 node.ino=ino;
 node.mode=(uint16_t)(directory?EXT2_S_IFDIR|0755u:EXT2_S_IFREG|0644u);
 node.links=directory?2u:1u;
 uint64_t now=now_sec(v);
 if(now)node.atime=node.mtime=node.ctime=(uint32_t)now;
 r=inode_zero(v,ino);
 if(!r&&directory){
  uint32_t block=0;
  r=block_alloc(v,&block);
  if(!r){
   uint8_t buf[EXT2_BLOCK_MAX];
   memset(buf,0,sizeof(buf));
   dirent_put(buf,0,12u,ino,".",1,2);
   dirent_put(buf,12u,e->block_size-12u,parent.ino,"..",2,2);
   r=block_write(v,block,buf);
   if(!r){node.size=e->block_size;node.sectors=e->block_size/512u;put32(node.block,block);}
   else block_free(v,block);
  }
 }
 if(!r)r=inode_write(v,&node);
 if(!r)r=dir_insert(v,&parent,leaf,ino,directory?2u:1u);
 if(r){
  if(node.size)node_free_all(v,&node);
  inode_free(v,ino,directory);
  return r;
 }
 if(directory){
  parent.links++;parent.dirty=1;
  r=counters_adjust(v,(uint32_t)((parent.ino-1)/e->inodes_per_group),0,0,1);
 }
 if(!r&&parent.dirty)r=inode_write(v,&parent);
 return r;
}
static int ext2_unlink(SfFsVolume*v,const char*path){
 if(!v->writable)return SF_READ_ONLY;
 Ext2Node parent;
 char leaf[SF_FS_NAME_MAX+1];
 int r=parent_of(v,path,&parent,leaf);if(r)return r;
 uint32_t ino=0;
 r=dir_lookup(v,&parent,leaf,&ino);if(r)return r;
 Ext2Node node;
 r=inode_read(v,ino,&node);if(r)return r;
 if((node.mode&EXT2_S_IFMT)==EXT2_S_IFDIR)return SF_INVALID;
 /* 先摘目录项再释放：崩溃只会留下待 fsck 回收的孤立 inode，
  * 不会出现引用已释放块的目录项。 */
 r=dir_remove(v,&parent,leaf);if(r)return r;
 if(parent.dirty){r=inode_write(v,&parent);if(r)return r;}
 /* 还有其它硬链接：只减计数，数据与 inode 都保留。 */
 if(node.links>1){
  node.links--;
  uint64_t now=now_sec(v);
  if(now)node.ctime=(uint32_t)now;
  node.dirty=1;
  return inode_write(v,&node);
 }
 r=node_free_all(v,&node);if(r)return r;
 return inode_free(v,ino,0);
}
/* 硬链接：inode 计数加一后把新名字插进目标目录。任何一步失败都回滚计数，
 * 避免留下“计数虚高但只有一个名字”的 inode。 */
static int ext2_link(SfFsVolume*v,const char*existing,const char*newpath){
 if(!v->writable)return SF_READ_ONLY;
 Ext2Node node;
 int r=resolve(v,existing,&node);if(r)return r;
 if((node.mode&EXT2_S_IFMT)==EXT2_S_IFDIR)return SF_INVALID;
 Ext2Node parent;
 char leaf[SF_FS_NAME_MAX+1];
 r=parent_of(v,newpath,&parent,leaf);if(r)return r;
 uint32_t clash=0;
 r=dir_lookup(v,&parent,leaf,&clash);
 if(!r)return SF_BUSY;
 if(r!=SF_NOT_FOUND)return r;
 if(node.links==0xFFFFu)return SF_NO_SPACE;
 uint16_t old=node.links;
 uint64_t now=now_sec(v);
 node.links++;
 if(now)node.ctime=(uint32_t)now;
 node.dirty=1;
 r=inode_write(v,&node);
 if(r){node.links=old;return r;}
 r=dir_insert(v,&parent,leaf,node.ino,1u);
 if(r){
  node.links=old;
  inode_write(v,&node);
  return r;
 }
 return 0;
}
static int ext2_rmdir(SfFsVolume*v,const char*path){
 if(!v->writable)return SF_READ_ONLY;
 if(!strcmp(path,"/"))return SF_BUSY;
 Ext2Node parent;
 char leaf[SF_FS_NAME_MAX+1];
 int r=parent_of(v,path,&parent,leaf);if(r)return r;
 uint32_t ino=0;
 r=dir_lookup(v,&parent,leaf,&ino);if(r)return r;
 Ext2Node node;
 r=inode_read(v,ino,&node);if(r)return r;
 if((node.mode&EXT2_S_IFMT)!=EXT2_S_IFDIR)return SF_INVALID;
 r=dir_is_empty(v,&node);if(r)return r;
 r=dir_remove(v,&parent,leaf);if(r)return r;
 parent.links--;parent.dirty=1;
 r=inode_write(v,&parent);if(r)return r;
 r=node_free_all(v,&node);if(r)return r;
 return inode_free(v,ino,1);
}
static int ext2_rename(SfFsVolume*v,const char*from,const char*to,unsigned flags){
 /* 两阶段提交：先持久化意图，再修改目录项；崩溃后挂载时按意图重放。
  * EXCHANGE 仍明确拒绝，NOREPLACE 在目标名字存在时返回 SF_BUSY。 */
 if(flags&~(unsigned)SF_FS_RENAME_NOREPLACE)return SF_INVALID;
 if(!v->writable)return SF_READ_ONLY;
 if(!strcmp(from,to))return 0;
 if(!strcmp(from,"/"))return SF_INVALID;
 Ext2Node source;
 int r=resolve(v,from,&source);if(r)return r;
 Ext2Node old_parent;
 char leaf[SF_FS_NAME_MAX+1];
 r=parent_of(v,from,&old_parent,leaf);if(r)return r;
 Ext2Node new_parent;
 char to_leaf[SF_FS_NAME_MAX+1];
 r=parent_of(v,to,&new_parent,to_leaf);if(r)return r;
 int directory=(source.mode&EXT2_S_IFMT)==EXT2_S_IFDIR;
 if(directory&&!strncmp(to,from,strlen(from))&&to[strlen(from)]=='/')return SF_INVALID;
 uint32_t dest=0;
 r=dir_lookup(v,&new_parent,to_leaf,&dest);
 Ext2Node victim;memset(&victim,0,sizeof(victim));
 int victim_dir=0;
 if(!r){
  if(dest==source.ino){
   if(flags&SF_FS_RENAME_NOREPLACE)return SF_BUSY;
   return 0;
  }
  if(flags&SF_FS_RENAME_NOREPLACE)return SF_BUSY;
  r=inode_read(v,dest,&victim);if(r)return r;
  victim_dir=(victim.mode&EXT2_S_IFMT)==EXT2_S_IFDIR;
  if(victim_dir&&!directory)return SF_INVALID;
  if(!victim_dir&&directory)return SF_INVALID;
  if(victim_dir){r=dir_is_empty(v,&victim);if(r)return r;}
 }else if(r!=SF_NOT_FOUND)return r;
 Ext2Intent in;
 memset(&in,0,sizeof(in));
 in.seq=0;in.src_parent=old_parent.ino;in.src_ino=source.ino;in.src_links=source.links;
 in.dst_parent=new_parent.ino;in.dst_ino=dest;
 in.dst_links=dest?(victim_dir?0u:(victim.links>1?victim.links-1u:0u)):0u;
 in.is_dir=directory?1u:0u;in.dst_is_dir=victim_dir?1u:0u;
 in.src_len=(uint32_t)strlen(leaf);in.dst_len=(uint32_t)strlen(to_leaf);
 memcpy(in.src_name,leaf,in.src_len);memcpy(in.dst_name,to_leaf,in.dst_len);
 in.src_parent_links=old_parent.links;in.dst_parent_links=new_parent.links;
 if(directory&&old_parent.ino!=new_parent.ino){
  if(old_parent.links<3u)return SF_BAD_FORMAT;
  in.src_parent_links=old_parent.links-1u;
  in.dst_parent_links=new_parent.links+(dest?0u:1u);
 }
 if(!dest){r=dir_can_insert(v,&new_parent,to_leaf);if(r)return r;}
 Ext2Node intent_file;
 r=intent_ensure(v,&intent_file);if(r)return r;
 uint8_t record[EXT2_INTENT_BYTES];
 r=intent_encode(&in,record);if(r)return r;
 r=intent_store(v,record);if(r)return r;
 r=sf_fs_dev_flush(&v->dev);if(r)return r;
 r=intent_apply(v,&in);if(r)return r;
 return intent_clear(v);
}
static int ext2_flush(SfFsVolume*v){return sf_fs_dev_flush(&v->dev);}
static int ext2_fsync(SfFsVolume*v,const char*path){
 Ext2Node n;
 int r=resolve(v,path,&n);if(r)return r;
 return sf_fs_dev_flush(&v->dev);
}

const SfFsOps sf_ext2_ops={
 .name="ext2",.id=SF_FS_FORMAT_EXT2,
 .caps=SF_FS_CAP_POSIX_MODE|SF_FS_CAP_HARDLINK|SF_FS_CAP_SPARSE|SF_FS_CAP_ATOMIC_RENAME,
 .state_size=sizeof(SfExt2),
 .probe=ext2_probe,.mount=ext2_mount,.unmount=ext2_unmount,
 .statfs=ext2_statfs,.getattr=ext2_getattr,.setattr=ext2_setattr,.stat=ext2_stat,
 .readdir=ext2_readdir,.read=ext2_read_op,.write=ext2_write_op,.truncate=ext2_truncate,
.create=ext2_create,.link=ext2_link,.unlink=ext2_unlink,.rmdir=ext2_rmdir,.rename=ext2_rename,
 .flush=ext2_flush,.fsync=ext2_fsync
};
