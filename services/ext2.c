/* ext2 只读驱动（F2 里程碑 1）。
 *
 * 验收范围：rev0/rev1、1 KiB 与 4 KiB 块、128/256 字节 inode、单/多块组、
 * 目录项的 file_type 特性，以及直接/一级/二级/三级间接块读取。写路径一律
 * 返回 SF_READ_ONLY；写能力由上层只读挂载与未来里程碑保证。
 *
 * 明确拒绝：journal（ext3 兼容特性）、需要恢复的卷、extents、64bit、meta_bg
 * 等任何未知 incompat 特性。解析失败统一报 SF_BAD_FORMAT，避免把不支持的
 * 卷误当成可读镜像。
 *
 * 所有 I/O 经 sf_fs_dev_read 完成，偏移按卷内扇区换算，驱动看不到分区基址。 */
#include "ext2.h"

#define EXT2_MAGIC 0xEF53u
#define EXT2_INCOMPAT_FILETYPE 0x0002u
#define EXT2_COMPAT_JOURNAL 0x0004u
#define EXT2_S_IFMT 0xF000u
#define EXT2_S_IFDIR 0x4000u
#define EXT2_S_IFREG 0x8000u
#define EXT2_GD_BYTES 32u
#define EXT2_BLOCK_MAX 4096u
#define EXT2_INODE_MAX 256u

typedef struct {
 uint32_t block_size,blocks,inodes,inodes_per_group,blocks_per_group;
 uint32_t first_data_block,inode_size,first_ino,groups;
 uint8_t uuid[16];
} SfExt2;

/* 内存中的 inode 视图：只保留解析与读取需要的字段。 */
typedef struct {
 uint32_t ino;
 uint16_t mode,uid,gid,links;
 uint64_t size;
 uint8_t block[60]; /* i_block[15] */
} Ext2Node;

static SfExt2*ext2(SfFsVolume*v){return(SfExt2*)v->state;}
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
 if((uint64_t)groups*EXT2_GD_BYTES>((uint64_t)first+1u)*block)return SF_BAD_FORMAT;
 if(inodes==0)return SF_BAD_FORMAT;
 memset(e,0,sizeof(*e));
 e->block_size=block;e->blocks=blocks;e->inodes=inodes;
 e->inodes_per_group=ipg;e->blocks_per_group=bpg;
 e->first_data_block=first;e->inode_size=inode_size;e->first_ino=first_ino;
 e->groups=groups;
 memcpy(e->uuid,sb+104,16);
 return 0;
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

/* 目录遍历回调：返回非 0 立即停止，并把该值原样返回给调用方。 */
typedef int (*DirVisit)(void*,uint32_t,const char*,unsigned,unsigned);
static int dir_iterate(SfFsVolume*v,const Ext2Node*dir,DirVisit visit,void*context){
 SfExt2*e=ext2(v);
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

/* ---------- 只读操作 ---------- */
static int ext2_probe(SfFsDev*dev){SfExt2 probe;return parse_super(&probe,dev);}
static int ext2_mount(SfFsVolume*v,SfFsDev*dev,const SfFsMountOptions*options){
 (void)options;
 if(!v->state||v->state_bytes<sizeof(SfExt2))return SF_INVALID;
 SfExt2*e=ext2(v);
 int r=parse_super(e,dev);if(r)return r;
 Ext2Node root;
 r=inode_read(v,2,&root);if(r)return r;
 if((root.mode&EXT2_S_IFMT)!=EXT2_S_IFDIR||!root.links)return SF_BAD_FORMAT;
 v->writable=0; /* 只读驱动：挂载选项不能把它变成可写 */
 memcpy(v->volume_id,e->uuid,sizeof(v->volume_id));
 return 0;
}
static int ext2_unmount(SfFsVolume*v){(void)v;return 0;}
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
 out->kind=dir?SF_FS_KIND_DIR:SF_FS_KIND_FILE;
 if(!v->writable||!(n.mode&0222u))out->flags|=SF_FS_ATTR_READ_ONLY;
 return 0;
}
static int ext2_setattr(SfFsVolume*v,const char*path,const SfFsAttr*in){
 (void)v;(void)path;(void)in;
 return SF_READ_ONLY;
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
 if(!strcmp(name,".")||!strcmp(name,".."))return 0;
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
 return(long)bytes;
}
static long ext2_write_op(SfFsVolume*v,const char*path,uint64_t offset,const void*data,size_t bytes){
 (void)v;(void)path;(void)offset;(void)data;(void)bytes;
 return SF_READ_ONLY;
}
static int ext2_truncate(SfFsVolume*v,const char*path,uint64_t bytes){
 (void)v;(void)path;(void)bytes;
 return SF_READ_ONLY;
}
static int ext2_create(SfFsVolume*v,const char*path,int directory){
 (void)v;(void)path;(void)directory;
 return SF_READ_ONLY;
}
static int ext2_unlink(SfFsVolume*v,const char*path){(void)v;(void)path;return SF_READ_ONLY;}
static int ext2_rmdir(SfFsVolume*v,const char*path){(void)v;(void)path;return SF_READ_ONLY;}
static int ext2_rename(SfFsVolume*v,const char*from,const char*to,unsigned flags){
 (void)v;(void)from;(void)to;(void)flags;
 return SF_READ_ONLY;
}
static int ext2_flush(SfFsVolume*v){return sf_fs_dev_flush(&v->dev);}
static int ext2_fsync(SfFsVolume*v,const char*path){
 Ext2Node n;
 int r=resolve(v,path,&n);if(r)return r;
 return sf_fs_dev_flush(&v->dev);
}

const SfFsOps sf_ext2_ops={
 .name="ext2",.id=SF_FS_FORMAT_EXT2,
 .caps=SF_FS_CAP_POSIX_MODE|SF_FS_CAP_READ_ONLY,
 .state_size=sizeof(SfExt2),
 .probe=ext2_probe,.mount=ext2_mount,.unmount=ext2_unmount,
 .statfs=ext2_statfs,.getattr=ext2_getattr,.setattr=ext2_setattr,.stat=ext2_stat,
 .readdir=ext2_readdir,.read=ext2_read_op,.write=ext2_write_op,.truncate=ext2_truncate,
 .create=ext2_create,.unlink=ext2_unlink,.rmdir=ext2_rmdir,.rename=ext2_rename,
 .flush=ext2_flush,.fsync=ext2_fsync
};
