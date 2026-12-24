/* ext2 驱动（F2 里程碑 1 只读、里程碑 2 可写）。
 *
 * 验收范围：rev0/rev1、1 KiB 与 4 KiB 块、128/256 字节 inode、单/多块组、
 * 目录项的 file_type 特性，以及直接/一级/二级/三级间接块读写。
 *
 * 可写子集：create/link/symlink/unlink/rmdir/rename（非原子）、write/truncate、
 * setattr 的 mode/uid/gid，块位图与 inode 位图直接分配，空闲计数同步超级块
 * 与块组描述符，i_blocks 与间接块在截断/删除时一并回收。所有修改直接落盘，
 * 没有日志：写路径崩溃可能留下不一致的位图，需要 fsck，与只读里程碑的取舍
 * 一致。
 *
 * 符号链接遵循 ext2 的 fast/slow 约定：目标不超过 60 字节且 i_blocks 为 0
 * 时直接内联在 i_block；更长的目标写入数据块。目标长度在本驱动内限制为
 * SF_FS_NAME_MAX，保证解析时的拼接路径不会超出单条路径预算；解析最多跟随
 * 8 层链接，超过按 SF_INVALID 拒绝，避免环导致无限递归。
 *
 * 明确拒绝：journal（ext3 兼容特性）、需要恢复的卷、extents、64bit、meta_bg
 * 等任何未知 incompat 特性。解析失败统一报 SF_BAD_FORMAT，避免把不支持的
 * 卷误当成可读镜像。
 *
 * 所有 I/O 经 sf_fs_dev_read/sf_fs_dev_write 完成，偏移按卷内扇区换算。 */
#include "ext2.h"
#include <string.h>

#define EXT2_MAGIC 0xEF53u
#define EXT2_INCOMPAT_FILETYPE 0x0002u
#define EXT2_COMPAT_JOURNAL 0x0004u
#define EXT2_COMPAT_DIR_INDEX 0x0020u
#define EXT2_RO_COMPAT_LARGE_FILE 0x0002u /* s_feature_ro_compat 的 LARGE_FILE */
#define EXT2_INDEX_FL 0x00001000u         /* i_flags：目录含 htree 索引 */
#define EXT2_DX_ROOT_ENTRIES 32u          /* dx_root 的 dx_entry 起始偏移 */
#define EXT2_DX_NODE_ENTRIES 16u          /* dx_node 的 dx_entry 起始偏移 */
#define EXT2_DX_LEVEL_MAX 2u
#define EXT2_S_IFMT 0xF000u
#define EXT2_S_IFDIR 0x4000u
#define EXT2_S_IFREG 0x8000u
#define EXT2_S_IFLNK 0xA000u
#define EXT2_FT_SYMLINK 7u
#define EXT2_LINK_MAX 8u        /* 单次解析允许跟随的符号链接层数 */
#define EXT2_FAST_LINK 60u      /* i_block[15] 内联目标的最大字节数 */
#define EXT2_GD_BYTES 32u
#define EXT2_BLOCK_MAX 4096u
#define EXT2_INODE_MAX 256u

typedef struct {
 uint32_t block_size,blocks,inodes,inodes_per_group,blocks_per_group;
 uint32_t first_data_block,inode_size,first_ino,groups,dir_index;
 uint8_t uuid[16];
} SfExt2;

/* 内存中的 inode 视图：只保留解析与读写需要的字段。时间戳为 32 位 Unix 秒，
 * 由设备视图的可选墙钟提供，缺失时保持 0。flags 用于识别 htree 索引目录。 */
typedef struct {
 uint32_t ino,sectors;
 uint32_t atime,ctime,mtime,flags;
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
 if((uint64_t)groups*EXT2_GD_BYTES>((uint64_t)first+1u)*block)return SF_BAD_FORMAT;
 if(inodes==0)return SF_BAD_FORMAT;
 memset(e,0,sizeof(*e));
 e->block_size=block;e->blocks=blocks;e->inodes=inodes;
 e->inodes_per_group=ipg;e->blocks_per_group=bpg;
 e->first_data_block=first;e->inode_size=inode_size;e->first_ino=first_ino;
 e->groups=groups;
 e->dir_index=(compat&EXT2_COMPAT_DIR_INDEX)?1u:0u;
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
 out->sectors=u32(in+28);out->flags=u32(in+32);out->dirty=0;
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
/* ---------- 目录哈希索引（htree / dir_index） ---------- */
/* ext2 的两个常用目录哈希：0=legacy，1=half_md4。驱动只接受可打印 ASCII
 * 名称，因此 signed/unsigned 变体等价，统一按无符号字节计算。TEA 等其它版本
 * 直接走线性回退，不影响正确性。 */
static uint32_t hash_legacy(const char*name){
 uint32_t hash0=0x12a3fe2du,hash1=0x37abe8f9u;
 for(const unsigned char*p=(const unsigned char*)name;*p;p++){
  uint32_t hash=hash1+(hash0^((uint32_t)*p*7152373u));
  if(hash&0x80000000u)hash-=0x7fffffffu;
  hash1=hash0;hash0=hash;
 }
 return hash0<<1;
}
#define HM4_F(x,y,z) ((z)^((x)&((y)^(z))))
#define HM4_G(x,y,z) (((x)&(y))+(((x)^(y))&(z)))
#define HM4_H(x,y,z) ((x)^(y)^(z))
#define HM4_ROUND(f,a,b,c,d,x,s) do{a+=f(b,c,d)+(x);a=(a<<(s))|(a>>(32-(s)));}while(0)
static void half_md4(uint32_t buf[4],const uint32_t in[8]){
 uint32_t a=buf[0],b=buf[1],c=buf[2],d=buf[3];
 HM4_ROUND(HM4_F,a,b,c,d,in[0]+0u,3);
 HM4_ROUND(HM4_F,d,a,b,c,in[1]+0u,7);
 HM4_ROUND(HM4_F,c,d,a,b,in[2]+0u,11);
 HM4_ROUND(HM4_F,b,c,d,a,in[3]+0u,19);
 HM4_ROUND(HM4_F,a,b,c,d,in[4]+0u,3);
 HM4_ROUND(HM4_F,d,a,b,c,in[5]+0u,7);
 HM4_ROUND(HM4_F,c,d,a,b,in[6]+0u,11);
 HM4_ROUND(HM4_F,b,c,d,a,in[7]+0u,19);
 HM4_ROUND(HM4_G,a,b,c,d,in[1]+0x5a827999u,3);
 HM4_ROUND(HM4_G,d,a,b,c,in[3]+0x5a827999u,5);
 HM4_ROUND(HM4_G,c,d,a,b,in[5]+0x5a827999u,9);
 HM4_ROUND(HM4_G,b,c,d,a,in[7]+0x5a827999u,13);
 HM4_ROUND(HM4_G,a,b,c,d,in[0]+0x5a827999u,3);
 HM4_ROUND(HM4_G,d,a,b,c,in[2]+0x5a827999u,5);
 HM4_ROUND(HM4_G,c,d,a,b,in[4]+0x5a827999u,9);
 HM4_ROUND(HM4_G,b,c,d,a,in[6]+0x5a827999u,13);
 HM4_ROUND(HM4_H,a,b,c,d,in[3]+0x6ed9eba1u,3);
 HM4_ROUND(HM4_H,d,a,b,c,in[7]+0x6ed9eba1u,9);
 HM4_ROUND(HM4_H,c,d,a,b,in[2]+0x6ed9eba1u,11);
 HM4_ROUND(HM4_H,b,c,d,a,in[6]+0x6ed9eba1u,15);
 HM4_ROUND(HM4_H,a,b,c,d,in[1]+0x6ed9eba1u,3);
 HM4_ROUND(HM4_H,d,a,b,c,in[5]+0x6ed9eba1u,9);
 HM4_ROUND(HM4_H,c,d,a,b,in[0]+0x6ed9eba1u,11);
 HM4_ROUND(HM4_H,b,c,d,a,in[4]+0x6ed9eba1u,15);
 buf[0]+=a;buf[1]+=b;buf[2]+=c;buf[3]+=d;
}
static void str2hashbuf(const char*msg,int len,uint32_t*buf,int num){
 uint32_t pad=(uint32_t)len|((uint32_t)len<<8);
 pad|=pad<<16;
 uint32_t val=pad;
 if(len>num*4)len=num*4;
 for(int i=0;i<len;i++){
  val=(uint32_t)(unsigned char)msg[i]+(val<<8);
  if((i%4)==3){*buf++=val;val=pad;num--;}
 }
 if(--num>=0)*buf++=val;
 while(--num>=0)*buf++=pad;
}
static uint32_t hash_half_md4(const char*name){
 uint32_t buf[4]={0x67452301u,0xefcdab89u,0x98badcfeu,0x10325476u};
 const char*p=name;
 int len=(int)strlen(name);
 while(len>0){
  uint32_t in[8];
  str2hashbuf(p,len,in,8);
  half_md4(buf,in);
  len-=32;p+=32;
 }
 return buf[1]&~1u; /* ext2fs_dirhash 返回 major & ~1 */
}
/* 在 dx 块内按 hash 选出最后一个边界不超过目标的分桶。entries[0] 与
 * countlimit 重叠（limit/count 两个 16 位字段），因此只比较 1..count-1。 */
static uint32_t dx_pick(const uint8_t*buf,uint32_t info,uint32_t block_size,uint32_t hash,uint32_t*count_out){
 uint32_t limit=u16(buf+info),count=u16(buf+info+2);
 if(!count||count>limit)return 0;
 if((uint64_t)info+(uint64_t)count*8u>block_size)return 0;
 uint32_t lo=0,hi=count-1;
 while(lo<hi){
  uint32_t mid=(lo+hi+1u)/2u;
  if(u32(buf+info+mid*8u)<=hash)lo=mid;else hi=mid-1u;
 }
 if(count_out)*count_out=count;
 return u32(buf+info+lo*8u+4u);
}
/* 递归下降：level 为当前块剩余索引层数，0 表示当前 dx 块的条目直接指向
 * 数据块。root 用 32 字节入口偏移，非 root 的 dx_node 用 16。 */
static int htree_walk(SfFsVolume*v,const Ext2Node*dir,uint64_t logical,uint32_t info,
                      unsigned level,uint32_t hash,uint64_t*out){
 uint32_t phys=0;
 int r=bmap(v,dir,logical,&phys);if(r)return r;
 if(!phys)return SF_NOT_FOUND;
 uint8_t buf[EXT2_BLOCK_MAX];
 r=block_read(v,phys,buf);if(r)return r;
 uint32_t count=0;
 uint32_t child=dx_pick(buf,info,ext2(v)->block_size,hash,&count);
 if(!count)return SF_BAD_FORMAT;
 if(!level){*out=child;return 0;}
 if(level>EXT2_DX_LEVEL_MAX)return SF_BAD_FORMAT;
 return htree_walk(v,dir,child,EXT2_DX_NODE_ENTRIES,level-1u,hash,out);
}
/* 在索引目录里只扫描哈希命中的那一个叶块。任何异常都返回非 0，由调用方
 * 回退到线性遍历，保证坏索引不会导致查找失败或越界。 */
static int dir_lookup_indexed(SfFsVolume*v,const Ext2Node*dir,const char*name,uint32_t*out){
 uint32_t phys=0;
 int r=bmap(v,dir,0,&phys);if(r)return r;
 if(!phys)return SF_NOT_FOUND;
 uint8_t root[EXT2_BLOCK_MAX];
 r=block_read(v,phys,root);if(r)return r;
 unsigned info_length=root[29],levels=root[30];
 if(info_length!=8u||levels>EXT2_DX_LEVEL_MAX)return SF_BAD_FORMAT;
 uint32_t hash;
 if(root[28]==0u)hash=hash_legacy(name);
 else if(root[28]==1u)hash=hash_half_md4(name);
 else return SF_BAD_FORMAT;
 uint64_t leaf=0;
 r=htree_walk(v,dir,0,EXT2_DX_ROOT_ENTRIES,levels,hash,&leaf);if(r)return r;
 uint32_t lphys=0;
 r=bmap(v,dir,leaf,&lphys);if(r)return r;
 if(!lphys)return SF_NOT_FOUND;
 uint8_t buf[EXT2_BLOCK_MAX];
 r=block_read(v,lphys,buf);if(r)return r;
 size_t want=strlen(name);
 for(uint32_t off=0;off+8u<=ext2(v)->block_size;){
  uint32_t rec=u16(buf+off+4);
  if(rec<8u||off+rec>ext2(v)->block_size)return SF_BAD_FORMAT;
  if(u32(buf+off)){
   unsigned nlen=buf[off+6];
   if(nlen+8u>rec)return SF_BAD_FORMAT;
   if(nlen==want&&!memcmp(buf+off+8,name,want)){*out=u32(buf+off);return 0;}
  }
  off+=rec;
 }
 return SF_NOT_FOUND;
}
static int dir_lookup(SfFsVolume*v,const Ext2Node*dir,const char*name,uint32_t*out){
 SfExt2*e=ext2(v);
 /* 已索引目录先用 htree 命中单个叶块；未命中或结构异常都回退线性遍历，
  * 因此索引只是加速，不是正确性的前提。 */
 if(e->dir_index&&(dir->flags&EXT2_INDEX_FL)&&(dir->mode&EXT2_S_IFMT)==EXT2_S_IFDIR){
  int r=dir_lookup_indexed(v,dir,name,out);
  if(!r)return 0;
 }
 LookupCtx l={name,0};
 int r=dir_iterate(v,dir,lookup_visit,&l);
 if(r==1){*out=l.ino;return 0;}
 return r?r:SF_NOT_FOUND;
}/* 不解析符号链接的路径走查：base 由调用方保证已经规范化且不含链接。
 * 仅供解析器处理 ".." 时把目录路径重新定位到 inode。 */
static int plain_resolve(SfFsVolume*v,const char*path,Ext2Node*out){
 int r=inode_read(v,2,out);if(r)return r;
 if((out->mode&EXT2_S_IFMT)!=EXT2_S_IFDIR)return SF_BAD_FORMAT;
 if(!strcmp(path,"/"))return 0;
 size_t len=strlen(path);
 for(size_t i=1;i<len;){
  size_t j=i;while(j<len&&path[j]!='/')j++;
  if((out->mode&EXT2_S_IFMT)!=EXT2_S_IFDIR)return SF_NOT_FOUND;
  char leaf[SF_FS_NAME_MAX+1];
  size_t n=j-i;
  if(!n||n>SF_FS_NAME_MAX)return SF_NOT_FOUND;
  memcpy(leaf,path+i,n);leaf[n]=0;
  if(!strcmp(leaf,".")||!strcmp(leaf,".."))return SF_INVALID;
  uint32_t ino=0;
  r=dir_lookup(v,out,leaf,&ino);if(r)return r;
  r=inode_read(v,ino,out);if(r)return r;
  i=j+1;
 }
 return 0;
}
/* 读取符号链接目标。目标长度上限 SF_FS_NAME_MAX，超出视为坏镜像，避免
 * 解析阶段拼接出超长路径。成功时 out 以 0 结尾，返回目标字节数。 */
static int symlink_target(SfFsVolume*v,const Ext2Node*n,char*out,size_t cap){
 if((n->mode&EXT2_S_IFMT)!=EXT2_S_IFLNK)return SF_INVALID;
 uint64_t len=n->size;
 if(!len||len>=cap||len>SF_FS_NAME_MAX)return SF_BAD_FORMAT;
 if(!n->sectors){
  /* fast symlink：目标全部内联在 i_block[15]。 */
  if(len>EXT2_FAST_LINK)return SF_BAD_FORMAT;
  memcpy(out,n->block,(size_t)len);
 }else{
  SfExt2*e=ext2(v);
  uint8_t buf[EXT2_BLOCK_MAX];
  size_t left=(size_t)len,at=0;
  while(left){
   uint32_t phys=0;
   int r=bmap(v,n,at/e->block_size,&phys);if(r)return r;
   if(!phys)return SF_BAD_FORMAT; /* 链接目标不允许空洞 */
   r=block_read(v,phys,buf);if(r)return r;
   size_t within=at%e->block_size,chunk=e->block_size-within;
   if(chunk>left)chunk=left;
   memcpy(out+at,buf+within,chunk);
   at+=chunk;left-=chunk;
  }
 }
 out[len]=0;
 return (int)len;
}
/* 路径解析。follow_last 为 0 时最后一段即使是符号链接也返回链接 inode 本身
 * （unlink/readlink/link/rename 使用）；否则跟随到底。中间段的链接总是跟随。
 * ".." 只在链接目标里允许，通过目录路径前缀弹栈实现，最终仍回到无链接的
 * 真实目录。 */
static int resolve_mode(SfFsVolume*v,const char*path,int follow_last,Ext2Node*out){
 if(!path_ok(path))return SF_INVALID;
 Ext2Node dir;
 int r=inode_read(v,2,&dir);if(r)return r;
 if((dir.mode&EXT2_S_IFMT)!=EXT2_S_IFDIR)return SF_BAD_FORMAT;
 if(!strcmp(path,"/")){*out=dir;return 0;}
 char work[SF_FS_PATH_MAX],base[SF_FS_PATH_MAX];
 size_t plen=strlen(path);
 if(plen>=sizeof(work))return SF_INVALID;
 memcpy(work,path,plen+1);
 base[0]='/';base[1]=0;
 size_t blen=1,pos=0;
 unsigned follows=0;
 for(;;){
  while(work[pos]=='/')pos++;
  if(!work[pos]){*out=dir;return 0;}
  size_t start=pos;
  while(work[pos]&&work[pos]!='/')pos++;
  size_t nlen=pos-start;
  if(nlen>SF_FS_NAME_MAX)return SF_INVALID;
  char name[SF_FS_NAME_MAX+1];
  memcpy(name,work+start,nlen);name[nlen]=0;
  size_t probe=pos;
  while(work[probe]=='/')probe++;
  int last=work[probe]==0;
  if(!strcmp(name,".")){
   if(last){*out=dir;return 0;}
   continue;
  }
  if(!strcmp(name,"..")){
   while(blen>1&&base[blen-1]!='/')blen--;
   if(blen>1)blen--;
   if(!blen){base[0]='/';blen=1;}
   base[blen]=0;
   r=plain_resolve(v,base,&dir);if(r)return r;
   if(last){*out=dir;return 0;}
   continue;
  }
  if((dir.mode&EXT2_S_IFMT)!=EXT2_S_IFDIR)return SF_NOT_FOUND;
  uint32_t ino=0;
  r=dir_lookup(v,&dir,name,&ino);if(r)return r;
  Ext2Node node;
  r=inode_read(v,ino,&node);if(r)return r;
  if((node.mode&EXT2_S_IFMT)==EXT2_S_IFLNK&&(follow_last||!last)){
   char target[SF_FS_NAME_MAX+1];
   int tlen=symlink_target(v,&node,target,sizeof(target));if(tlen<0)return tlen;
   if(++follows>EXT2_LINK_MAX)return SF_INVALID;
   if(target[0]=='/'){
    r=inode_read(v,2,&dir);if(r)return r;
    base[0]='/';base[1]=0;blen=1;
   }
   size_t rest=probe;
   while(work[rest]=='/')rest++;
   size_t remaining=strlen(work+rest);
   if((size_t)tlen+1u+remaining>=sizeof(work))return SF_INVALID;
   /* 就地拼接：先把剩余段搬到目标之后，再写入链接目标。 */
   memmove(work+(size_t)tlen+1u,work+rest,remaining+1u);
   memcpy(work,target,(size_t)tlen);
   if(remaining)work[tlen]='/';else work[tlen]=0;
   pos=0;
   continue;
  }
  if(last){*out=node;return 0;}
  if((node.mode&EXT2_S_IFMT)!=EXT2_S_IFDIR)return SF_NOT_FOUND;
  dir=node;
  /* 追加到目录路径：根 "/" 后直接接名字，其余补一个 '/'。 */
  if(blen+1u+nlen>=sizeof(base))return SF_INVALID;
  if(blen>1)base[blen++]='/';
  memcpy(base+blen,name,nlen);
  blen+=nlen;base[blen]=0;
 }
}
static int resolve(SfFsVolume*v,const char*path,Ext2Node*out){return resolve_mode(v,path,1,out);}
static int resolve_nofollow(SfFsVolume*v,const char*path,Ext2Node*out){return resolve_mode(v,path,0,out);}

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
static int inode_free(SfFsVolume*v,uint32_t ino){
 SfExt2*e=ext2(v);
 if(ino<e->first_ino||ino>e->inodes)return SF_BAD_FORMAT;
 /* 先清空 inode 再清位图：残留的 links/i_block 会被 fsck 判成未连接 inode。 */
 int r=inode_zero(v,ino);
 if(r)return r;
 uint32_t group=(ino-1)/e->inodes_per_group,bit=(ino-1)%e->inodes_per_group;
 uint8_t gd[EXT2_GD_BYTES],buf[EXT2_BLOCK_MAX];
 r=gd_read(v,group,gd);if(r)return r;
 uint32_t bitmap=u32(gd+4);
 if(bitmap>=e->blocks)return SF_BAD_FORMAT;
 r=block_read(v,bitmap,buf);if(r)return r;
 buf[bit/8]&=(uint8_t)~(1u<<(bit%8));
 r=block_write(v,bitmap,buf);if(r)return r;
 return counters_adjust(v,group,0,1,0);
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
 put32(in+32,n->flags);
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
/* 释放全部数据块与指针树并清空 i_block；调用方负责尺寸字段。
 * fast symlink 的 i_block 内联的是目标文本而不是块号，必须原样清零跳过。 */
static int node_free_data_all(SfFsVolume*v,Ext2Node*n){
 if((n->mode&EXT2_S_IFMT)==EXT2_S_IFLNK&&!n->sectors){
  memset(n->block,0,60);n->size=0;n->sectors=0;n->dirty=1;return 0;
 }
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
 /* 写入会改变目录内容但不维护 htree 索引：清除索引标志，目录退回线性
  * 扫描。块 0 的索引字节仍藏在 ".." 的 rec_len 内，对线性遍历不可见。 */
 if(dir->flags&EXT2_INDEX_FL){dir->flags&=~EXT2_INDEX_FL;dir->dirty=1;}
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
 /* 同 dir_insert：移除名字后索引不再完整，清除标志退回线性目录。 */
 if(dir->flags&EXT2_INDEX_FL){dir->flags&=~EXT2_INDEX_FL;dir->dirty=1;}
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
 memcpy(v->volume_id,e->uuid,sizeof(v->volume_id));
 return 0;
}
static int ext2_unmount(SfFsVolume*v){return sf_fs_dev_flush(&v->dev);}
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
  inode_free(v,ino);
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
 return inode_free(v,ino);
}
/* 硬链接：inode 计数加一后把新名字插进目标目录。任何一步失败都回滚计数，
 * 避免留下“计数虚高但只有一个名字”的 inode。existing 按 link(2) 语义，
 * 不跟随末尾符号链接（链接的是链接 inode 本身）。 */
static int ext2_link(SfFsVolume*v,const char*existing,const char*newpath){
 if(!v->writable)return SF_READ_ONLY;
 Ext2Node node;
 int r=resolve_nofollow(v,existing,&node);if(r)return r;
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
 if(parent.dirty)return inode_write(v,&parent);
 return 0;
}
/* 符号链接：目标不超过 60 字节时内联到 i_block（fast symlink），更长的目标
 * 写入数据块。目标限制为可打印 ASCII 且不超过 SF_FS_NAME_MAX，与解析器的
 * 路径预算一致；不检查目标是否存在，允许创建悬空链接。 */
static int ext2_symlink(SfFsVolume*v,const char*target,const char*linkpath){
 if(!v->writable)return SF_READ_ONLY;
 if(!target)return SF_INVALID;
 size_t tlen=strlen(target);
 if(!tlen||tlen>SF_FS_NAME_MAX)return SF_INVALID;
 for(size_t i=0;i<tlen;i++){
  unsigned c=(uint8_t)target[i];
  if(c<32||c>126)return SF_INVALID;
 }
 Ext2Node parent;
 char leaf[SF_FS_NAME_MAX+1];
 int r=parent_of(v,linkpath,&parent,leaf);if(r)return r;
 uint32_t clash=0;
 r=dir_lookup(v,&parent,leaf,&clash);
 if(!r)return SF_BUSY;
 if(r!=SF_NOT_FOUND)return r;
 SfExt2*e=ext2(v);
 uint32_t ino=0;
 r=inode_alloc(v,&ino);if(r)return r;
 Ext2Node node;
 memset(&node,0,sizeof(node));
 node.ino=ino;node.mode=EXT2_S_IFLNK|0777u;node.links=1;node.size=tlen;
 uint64_t now=now_sec(v);
 if(now)node.atime=node.mtime=node.ctime=(uint32_t)now;
 r=inode_zero(v,ino);
 if(!r&&tlen<=EXT2_FAST_LINK)memcpy(node.block,target,tlen);
 if(!r&&tlen>EXT2_FAST_LINK){
  uint8_t buf[EXT2_BLOCK_MAX];
  size_t left=tlen,at=0;
  while(left&&!r){
   uint64_t index=at/e->block_size;
   if(index>=12u){r=SF_NO_SPACE;break;}
   uint32_t phys=0;
   r=block_alloc(v,&phys);
   if(r)break;
   size_t chunk=e->block_size;
   if(chunk>left)chunk=left;
   memset(buf,0,sizeof(buf));memcpy(buf,target+at,chunk);
   r=block_write(v,phys,buf);
   if(r){block_free(v,phys);break;}
   put32(node.block+index*4u,phys);
   node.sectors+=e->block_size/512u;
   at+=chunk;left-=chunk;
  }
 }
 if(!r)r=inode_write(v,&node);
 if(!r)r=dir_insert(v,&parent,leaf,ino,EXT2_FT_SYMLINK);
 if(!r&&parent.dirty)r=inode_write(v,&parent);
 if(r){
  if(node.sectors)node_free_all(v,&node);
  inode_free(v,ino);
  return r;
 }
 return 0;
}
/* readlink(2)：不跟随末尾链接，缓冲区不足时截断且不补 0。 */
static long ext2_readlink(SfFsVolume*v,const char*path,char*out,size_t size){
 if(!out&&size)return SF_INVALID;
 Ext2Node n;
 int r=resolve_nofollow(v,path,&n);if(r)return r;
 if((n.mode&EXT2_S_IFMT)!=EXT2_S_IFLNK)return SF_INVALID;
 char target[SF_FS_NAME_MAX+1];
 int tlen=symlink_target(v,&n,target,sizeof(target));if(tlen<0)return tlen;
 size_t bytes=(size_t)tlen;
 if(bytes>size)bytes=size;
 if(bytes)memcpy(out,target,bytes);
 return(long)bytes;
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
 r=inode_free(v,ino);if(r)return r;
 return counters_adjust(v,(uint32_t)((parent.ino-1)/ext2(v)->inodes_per_group),0,0,-1);
}
static int ext2_rename(SfFsVolume*v,const char*from,const char*to,unsigned flags){
 /* 非原子提交：只支持 NOREPLACE，EXCHANGE 仍明确拒绝。 */
 if(flags&~(unsigned)SF_FS_RENAME_NOREPLACE)return SF_INVALID;
 if(!v->writable)return SF_READ_ONLY;
 if(!strcmp(from,to))return 0;
 Ext2Node source;
 int r=resolve_nofollow(v,from,&source);if(r)return r;
 if(!strcmp(from,"/"))return SF_INVALID;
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
 if(!r){
  if(dest==source.ino)return 0;
  if(flags&SF_FS_RENAME_NOREPLACE)return SF_BUSY;
  Ext2Node victim;
  r=inode_read(v,dest,&victim);if(r)return r;
  int victim_dir=(victim.mode&EXT2_S_IFMT)==EXT2_S_IFDIR;
  if(victim_dir){r=dir_is_empty(v,&victim);if(r)return r;}
  /* 与 unlink 相同：先移除目标名字；仍有其它硬链接时只减计数。 */
  r=dir_remove(v,&new_parent,to_leaf);if(r)return r;
  if(victim.links>1){
   victim.links--;
   uint64_t now=now_sec(v);
   if(now)victim.ctime=(uint32_t)now;
   victim.dirty=1;
   r=inode_write(v,&victim);if(r)return r;
  }else{
   r=node_free_all(v,&victim);if(r)return r;
   r=inode_free(v,dest);if(r)return r;
  }
  if(victim_dir)counters_adjust(v,(uint32_t)((dest-1)/ext2(v)->inodes_per_group),0,0,-1);
 }else if(r!=SF_NOT_FOUND)return r;
 r=dir_insert(v,&new_parent,to_leaf,source.ino,directory?2u:1u);if(r)return r;
 r=dir_remove(v,&old_parent,leaf);if(r)return r;
 if(directory){
  if(old_parent.ino!=new_parent.ino){
   old_parent.links--;old_parent.dirty=1;
   new_parent.links++;new_parent.dirty=1;
  }
  r=dir_update_dotdot(v,&source,new_parent.ino);if(r)return r;
 }
 if(!r&&old_parent.dirty)r=inode_write(v,&old_parent);
 if(!r&&new_parent.dirty)r=inode_write(v,&new_parent);
 return r;
}
static int ext2_flush(SfFsVolume*v){return sf_fs_dev_flush(&v->dev);}
static int ext2_fsync(SfFsVolume*v,const char*path){
 Ext2Node n;
 int r=resolve(v,path,&n);if(r)return r;
 return sf_fs_dev_flush(&v->dev);
}

const SfFsOps sf_ext2_ops={
 .name="ext2",.id=SF_FS_FORMAT_EXT2,
 .caps=SF_FS_CAP_POSIX_MODE|SF_FS_CAP_HARDLINK|SF_FS_CAP_SPARSE|SF_FS_CAP_SYMLINK|
       SF_FS_CAP_DIR_INDEX,
 .state_size=sizeof(SfExt2),
 .probe=ext2_probe,.mount=ext2_mount,.unmount=ext2_unmount,
 .statfs=ext2_statfs,.getattr=ext2_getattr,.setattr=ext2_setattr,.stat=ext2_stat,
 .readdir=ext2_readdir,.read=ext2_read_op,.write=ext2_write_op,.truncate=ext2_truncate,
.create=ext2_create,.link=ext2_link,.symlink=ext2_symlink,.readlink=ext2_readlink,
 .unlink=ext2_unlink,.rmdir=ext2_rmdir,.rename=ext2_rename,
 .flush=ext2_flush,.fsync=ext2_fsync
};
