/* FAT32 文件系统驱动。
 *
 * 只依赖 fs_driver.h 的块设备视图，不引用任何上层服务；所有路径操作都
 * 通过卷内绝对路径解析。为了与其它系统互操作：
 *  - 支持 8.3 短名与 ASCII 长文件名（LFN）；
 *  - 两份 FAT 同步写入；
 *  - 卸载前由 flush 触发设备缓存落盘。
 * 明确不支持：POSIX 权限、时间戳（写 0）、超过 4 GiB-1 的文件。 */
#include "fat32.h"

#define FAT_EOC 0x0FFFFFF8u
#define FAT_BAD 0x0FFFFFF7u
#define FAT_FREE 0u
#define FAT_CLUSTER_MAX 0x0FFFFFF4u
#define ATTR_READ_ONLY 0x01u
#define ATTR_HIDDEN 0x02u
#define ATTR_SYSTEM 0x04u
#define ATTR_VOLUME 0x08u
#define ATTR_DIR 0x10u
#define ATTR_ARCHIVE 0x20u
#define ATTR_LFN 0x0Fu
/* LFN 的物理上限就是 255 个 UTF-16 码元，与 SF_FS_NAME_MAX 一致。 */
#define LFN_MAX SF_FS_NAME_MAX
#define LFN_ENTRIES ((LFN_MAX+12u)/13u)
/* 编码时按 13 个码元一组切分，缓冲必须覆盖最后一个不完整组。 */
#define LFN_UNITS (LFN_ENTRIES*13u)

typedef struct {
 uint16_t bytes_per_sector;
 uint8_t sectors_per_cluster;
 uint16_t reserved_sectors;
 uint8_t fat_count;
 uint32_t fat_sectors;
 uint32_t total_sectors;
 uint32_t root_cluster;
 uint32_t first_data_sector;
 uint32_t cluster_count;
 uint32_t serial;
 uint32_t alloc_hint;
} SfFat32;

typedef struct {
 uint32_t dir_cluster; /* 所在目录的首簇 */
 uint32_t slot;        /* 目录项序号 */
 uint32_t cluster;     /* 文件/目录首簇，空文件为 0 */
 uint32_t size;
 uint8_t attr;
} FatNode;

/* cluster+slot 定位当前扇区槽位，base 记录该簇第一个槽位的目录绝对序号；
 * 目录项句柄必须保存绝对序号，跨簇后仍能唯一寻址。 */
typedef struct { uint32_t cluster,slot,base; } DirCursor;

static SfFat32*fat(SfFsVolume*v){return(SfFat32*)v->state;}
static uint32_t u16(const uint8_t*p){return(uint32_t)p[0]|((uint32_t)p[1]<<8);}
static uint32_t u32(const uint8_t*p){return(uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);}
static void put16(uint8_t*p,uint32_t n){p[0]=(uint8_t)n;p[1]=(uint8_t)(n>>8);}
static void put32(uint8_t*p,uint32_t n){p[0]=(uint8_t)n;p[1]=(uint8_t)(n>>8);p[2]=(uint8_t)(n>>16);p[3]=(uint8_t)(n>>24);}
static uint32_t cluster_bytes(SfFat32*f){return(uint32_t)f->sectors_per_cluster*512u;}
static uint32_t cluster_lba(SfFat32*f,uint32_t cluster){
 return f->first_data_sector+(cluster-2u)*(uint32_t)f->sectors_per_cluster;
}
static int read_sector(SfFsVolume*v,uint64_t lba,uint8_t out[512]){
 if(lba>=v->dev.sectors)return SF_INVALID;
 return v->dev.read(v->dev.context,lba,out);
}
static int write_sector(SfFsVolume*v,uint64_t lba,const uint8_t in[512]){
 if(!v->dev.write)return SF_READ_ONLY;
 if(lba>=v->dev.sectors)return SF_INVALID;
 return v->dev.write(v->dev.context,lba,in);
}
static int flush_dev(SfFsVolume*v){return v->dev.flush?v->dev.flush(v->dev.context):0;}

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
static int ascii_upper(int c){return c>='a'&&c<='z'?c-'a'+'A':c;}
static int name_eq(const char*a,const char*b){
 while(*a&&*b){if(ascii_upper((uint8_t)*a)!=ascii_upper((uint8_t)*b))return 0;a++;b++;}
 return!*a&&!*b;
}

/* ---------- FAT 表 ---------- */
static int fat_get(SfFsVolume*v,uint32_t cluster,uint32_t*out){
 SfFat32*f=fat(v);
 if(cluster<2||cluster>=f->cluster_count+2u)return SF_BAD_FORMAT;
 uint32_t lba=f->reserved_sectors+(cluster*4u)/512u;
 uint8_t s[512];int r=read_sector(v,lba,s);if(r)return r;
 uint32_t value=u32(s+(cluster*4u)%512u)&0x0FFFFFFFu;
 if(value==FAT_BAD)return SF_BAD_FORMAT;
 *out=value;return 0;
}
static int fat_set(SfFsVolume*v,uint32_t cluster,uint32_t value){
 SfFat32*f=fat(v);
 if(cluster<2||cluster>=f->cluster_count+2u)return SF_BAD_FORMAT;
 for(unsigned copy=0;copy<f->fat_count;copy++){
  uint32_t lba=f->reserved_sectors+copy*f->fat_sectors+(cluster*4u)/512u;
  uint8_t s[512];int r=read_sector(v,lba,s);if(r)return r;
  uint8_t*p=s+(cluster*4u)%512u;
  put32(p,(u32(p)&0xF0000000u)|(value&0x0FFFFFFFu));
  r=write_sector(v,lba,s);if(r)return r;
 }
 return 0;
}
static int fat_alloc(SfFsVolume*v,uint32_t*out){
 SfFat32*f=fat(v);
 uint32_t start=f->alloc_hint>=2&&f->alloc_hint<f->cluster_count+2u?f->alloc_hint:2u;
 for(uint32_t n=0;n<f->cluster_count;n++){
  uint32_t c=2u+((start-2u)+n)%f->cluster_count;
  uint32_t value=0;int r=fat_get(v,c,&value);if(r)return r;
  if(value)continue;
  r=fat_set(v,c,FAT_EOC);if(r)return r;
  f->alloc_hint=c+1u;*out=c;return 0;
 }
 return SF_NO_SPACE;
}
static int fat_free_chain(SfFsVolume*v,uint32_t first){
 SfFat32*f=fat(v);
 uint32_t c=first;
 for(uint32_t guard=0;guard<f->cluster_count&&c>=2&&c<f->cluster_count+2u;guard++){
  uint32_t next=0;int r=fat_get(v,c,&next);if(r)return r;
  r=fat_set(v,c,FAT_FREE);if(r)return r;
  if(next>=FAT_EOC)return 0;
  c=next;
 }
 return 0;
}
/* 确保链长至少 need 个簇；first 为 0 时新建。 */
static int chain_ensure(SfFsVolume*v,uint32_t first,uint32_t need,uint32_t*out_first){
 if(!need){*out_first=first;return 0;}
 uint32_t c=first;
 if(!c){int r=fat_alloc(v,&c);if(r)return r;first=c;}
 uint32_t count=1;
 while(count<need){
  uint32_t next=0;int r=fat_get(v,c,&next);if(r)return r;
  if(next>=FAT_EOC){
   uint32_t add=0;r=fat_alloc(v,&add);if(r)return r;
   r=fat_set(v,c,add);if(r)return r;c=add;
  }else c=next;
  count++;
 }
 *out_first=first;return 0;
}
static int chain_seek(SfFsVolume*v,uint32_t first,uint32_t index,uint32_t*out){
 uint32_t c=first;
 for(uint32_t i=0;i<index;i++){
  if(c<2)return SF_BAD_FORMAT;
  uint32_t next=0;int r=fat_get(v,c,&next);if(r)return r;
  if(next>=FAT_EOC)return SF_BAD_FORMAT;
  c=next;
 }
 *out=c;return 0;
}

/* ---------- 目录遍历 ---------- */
static int cursor_read(SfFsVolume*v,DirCursor*c,uint8_t entry[32],uint32_t*lba,uint32_t*off){
 SfFat32*f=fat(v);
 uint32_t per=(uint32_t)f->sectors_per_cluster*16u;
 for(;;){
  if(c->slot>=per){
   uint32_t next=0;int r=fat_get(v,c->cluster,&next);if(r)return r;
   if(next>=FAT_EOC)return SF_NOT_FOUND;
   c->cluster=next;c->slot-=per;c->base+=per;
  }
  *lba=cluster_lba(f,c->cluster)+c->slot/16u;
  *off=(c->slot%16u)*32u;
  uint8_t s[512];int r=read_sector(v,*lba,s);if(r)return r;
  memcpy(entry,s+*off,32);
  return 0;
 }
}
static int dir_slot_count(SfFsVolume*v,uint32_t dir_cluster,uint32_t*out){
 SfFat32*f=fat(v);
 uint32_t c=dir_cluster,clusters=0;
 for(uint32_t guard=0;guard<f->cluster_count;guard++){
  if(c<2)return SF_BAD_FORMAT;
  clusters++;
  uint32_t next=0;int r=fat_get(v,c,&next);if(r)return r;
  if(next>=FAT_EOC)break;
  c=next;
 }
 *out=clusters*(uint32_t)f->sectors_per_cluster*16u;return 0;
}
static int write_entry(SfFsVolume*v,uint32_t dir_cluster,uint32_t slot,const uint8_t entry[32]){
 DirCursor c={dir_cluster,slot,0};uint32_t lba=0,off=0;
 uint8_t old[32];int r=cursor_read(v,&c,old,&lba,&off);if(r)return r;
 uint8_t s[512];r=read_sector(v,lba,s);if(r)return r;
 memcpy(s+off,entry,32);return write_sector(v,lba,s);
}
static int read_entry(SfFsVolume*v,uint32_t dir_cluster,uint32_t slot,uint8_t entry[32]){
 DirCursor c={dir_cluster,slot,0};uint32_t lba=0,off=0;
 return cursor_read(v,&c,entry,&lba,&off);
}
/* 把簇链补一个簇，用于追加目录项。 */
static int dir_extend(SfFsVolume*v,uint32_t dir_cluster){
 SfFat32*f=fat(v);
 uint32_t c=dir_cluster,last=c;
 for(uint32_t guard=0;guard<f->cluster_count;guard++){
  uint32_t next=0;int r=fat_get(v,c,&next);if(r)return r;
  if(next>=FAT_EOC){last=c;break;}
  c=next;
 }
 uint32_t add=0;int r=fat_alloc(v,&add);if(r)return r;
 r=fat_set(v,last,add);if(r)return r;
 uint8_t zero[512];memset(zero,0,sizeof(zero));
 uint32_t base=cluster_lba(f,add);
 for(unsigned i=0;i<f->sectors_per_cluster;i++){r=write_sector(v,base+i,zero);if(r)return r;}
 return 0;
}
static uint8_t short_sum(const uint8_t e[32]){
 uint8_t sum=0;
 for(unsigned i=0;i<11;i++)sum=(uint8_t)(((sum&1u)<<7)+(sum>>1)+e[i]);
 return sum;
}
static void short_name(const uint8_t e[32],char out[SF_FS_NAME_MAX+1]){
 unsigned n=0;
 for(unsigned i=0;i<8&&e[i]!=' ';i++)out[n++]=(char)((e[12]&0x08)?e[i]:e[i]|0x20);
 unsigned ext=0;char tail[4];
 for(unsigned i=8;i<11&&e[i]!=' ';i++)tail[ext++]=(char)((e[12]&0x10)?e[i]:e[i]|0x20);
 if(ext){out[n++]='.';memcpy(out+n,tail,ext);n+=ext;}
 out[n]=0;
}
static int lfn_ascii(const uint16_t*units,unsigned used,char out[SF_FS_NAME_MAX+1]){
 unsigned n=0;
 for(unsigned i=0;i<used&&i<LFN_MAX;i++){
  uint32_t c=units[i];
  if(!c)break;
  if(c<32||c>126)return SF_BAD_FORMAT;
  if(n>=SF_FS_NAME_MAX)return SF_BAD_FORMAT;
  out[n++]=(char)c;
 }
 out[n]=0;return n?0:SF_BAD_FORMAT;
}
/* 在目录中查找叶子名；命中时填充 FatNode。 */
static int dir_find(SfFsVolume*v,uint32_t dir_cluster,const char*leaf,FatNode*out){
 SfFat32*f=fat(v);
 DirCursor c={dir_cluster,0,0};uint32_t lba=0,off=0;uint8_t e[32];
 uint16_t units[LFN_MAX];unsigned used=0;uint8_t want=0;int have=0;
 for(uint32_t guard=0;guard<f->cluster_count*((uint32_t)f->sectors_per_cluster*16u)+16u;guard++){
  int r=cursor_read(v,&c,e,&lba,&off);
  if(r==SF_NOT_FOUND)return SF_NOT_FOUND;
  if(r)return r;
  if(e[0]==0x00)return SF_NOT_FOUND;
  if(e[0]==0xE5){have=0;used=0;c.slot++;continue;}
  if(e[11]==ATTR_LFN){
   unsigned seq=e[0]&0x1Fu;
   if(e[0]&0x40){memset(units,0,sizeof(units));used=0;want=e[13];have=1;}
   if(have&&seq>=1&&seq<=LFN_ENTRIES){
    unsigned base=(seq-1u)*13u;
    const uint8_t*parts[3]={e+1,e+14,e+28};const unsigned lens[3]={5,6,2};
    unsigned at=base;
    for(unsigned p=0;p<3;p++)for(unsigned i=0;i<lens[p];i++){
     if(at<LFN_MAX)units[at++]=(uint16_t)u16(parts[p]+i*2);
    }
    if(at>used)used=at;
   }
   c.slot++;continue;
  }
  if(e[11]&ATTR_VOLUME){have=0;used=0;c.slot++;continue;}
  char name[SF_FS_NAME_MAX+1];
  int ok=have&&want==short_sum(e)&&lfn_ascii(units,used,name)==0;
  if(!ok)short_name(e,name);
  have=0;used=0;
  if(name_eq(name,leaf)){
   out->dir_cluster=dir_cluster;out->slot=c.base+c.slot;out->attr=e[11];
   out->cluster=((uint32_t)u16(e+20)<<16)|u16(e+26);
   out->size=u32(e+28);
   return 0;
  }
  c.slot++;
 }
 return SF_NOT_FOUND;
}
static int resolve(SfFsVolume*v,const char*path,FatNode*out){
 if(!path_ok(path))return SF_INVALID;
 SfFat32*f=fat(v);
 out->dir_cluster=f->root_cluster;out->slot=0;out->cluster=f->root_cluster;out->size=0;out->attr=ATTR_DIR;
 if(!strcmp(path,"/"))return 0;
 size_t len=strlen(path);
 for(size_t i=1;i<len;){
  size_t j=i;while(j<len&&path[j]!='/')j++;
  char leaf[SF_FS_NAME_MAX+1];size_t n=j-i;memcpy(leaf,path+i,n);leaf[n]=0;
  if(!(out->attr&ATTR_DIR))return SF_NOT_FOUND;
  FatNode next;int r=dir_find(v,out->cluster,leaf,&next);if(r)return r;
  *out=next;i=j+1;
 }
 return 0;
}

/* ---------- 短名与 LFN ---------- */
static int alias_clean(const char*name){
 const char*dot=0;
 for(const char*p=name;*p;p++)if(*p=='.')dot=p;
 size_t base=dot?(size_t)(dot-name):strlen(name);
 size_t ext=dot?strlen(dot+1):0;
 if(!base||base>8||ext>3)return 0;
 if(dot&&!ext)return 0;
 for(size_t i=0;i<base;i++){
  int c=ascii_upper((uint8_t)name[i]);
  if(!(c>='A'&&c<='Z')&&!(c>='0'&&c<='9')&&c!='$'&&c!='%'&&c!='-'&&c!='_'&&c!='@'&&c!='~'&&c!='`'&&c!='!'&&c!='('&&c!=')'&&c!='{'&&c!='}'&&c!='^'&&c!='#'&&c!='&')return 0;
  if(c!=(uint8_t)name[i])return 0;
 }
 for(size_t i=0;i<ext;i++){
  int c=ascii_upper((uint8_t)dot[1+i]);
  if(!(c>='A'&&c<='Z')&&!(c>='0'&&c<='9'))return 0;
  if(c!=(uint8_t)dot[1+i])return 0;
 }
 return 1;
}
static void clean_alias(const char*name,uint8_t out[11]){
 memset(out,' ',11);
 const char*dot=0;
 for(const char*p=name;*p;p++)if(*p=='.')dot=p;
 size_t base=dot?(size_t)(dot-name):strlen(name);
 size_t ext=dot?strlen(dot+1):0;
 if(base>8)base=8;
 if(ext>3)ext=3;
 for(size_t i=0;i<base;i++){int c=ascii_upper((uint8_t)name[i]);if(!(c>='A'&&c<='Z')&&!(c>='0'&&c<='9'))c='_';out[i]=(uint8_t)c;}
 for(size_t i=0;i<ext;i++){int c=ascii_upper((uint8_t)dot[1+i]);if(!(c>='A'&&c<='Z')&&!(c>='0'&&c<='9'))c='_';out[8+i]=(uint8_t)c;}
}
static int alias_taken(SfFsVolume*v,uint32_t dir_cluster,const uint8_t alias[11]){
 DirCursor c={dir_cluster,0,0};uint32_t lba=0,off=0;uint8_t e[32];
 for(;;){
  int r=cursor_read(v,&c,e,&lba,&off);
  if(r==SF_NOT_FOUND)return 0;
  if(r)return r;
  if(e[0]==0x00)return 0;
  if(e[0]!=0xE5&&e[11]!=ATTR_LFN&&!(e[11]&ATTR_VOLUME)&&!memcmp(e,alias,11))return 1;
  c.slot++;
 }
}
static int make_alias(SfFsVolume*v,uint32_t dir_cluster,const char*name,uint8_t out[11]){
 if(alias_clean(name)){
  clean_alias(name,out);
  int taken=alias_taken(v,dir_cluster,out);if(taken<0)return taken;
  if(!taken)return 0;
 }
 char base[9];size_t bn=0;
 for(const char*p=name;*p&&*p!='.'&&bn<8;p++){int c=ascii_upper((uint8_t)*p);if(!(c>='A'&&c<='Z')&&!(c>='0'&&c<='9'))c='_';base[bn++]=(char)c;}
 if(!bn){base[bn++]='_';}
 const char*dot=0;for(const char*p=name;*p;p++)if(*p=='.')dot=p;
 char ext[4];size_t en=0;
 if(dot&&dot[1])for(const char*p=dot+1;*p&&en<3;p++){int c=ascii_upper((uint8_t)*p);if(!(c>='A'&&c<='Z')&&!(c>='0'&&c<='9'))c='_';ext[en++]=(char)c;}
 for(unsigned n=1;n<1000000u;n++){
  char digits[8];unsigned dn=0,tmp=n;
  do{digits[dn++]=(char)('0'+tmp%10);tmp/=10;}while(tmp&&dn<sizeof(digits));
  size_t keep=bn;if(keep+1+dn>8)keep=8-1-dn;
  memset(out,' ',11);
  for(size_t i=0;i<keep;i++)out[i]=(uint8_t)base[i];
  out[keep]=(uint8_t)'~';
  for(unsigned i=0;i<dn;i++)out[keep+1+i]=(uint8_t)digits[dn-1-i];
  for(size_t i=0;i<en;i++)out[8+i]=(uint8_t)ext[i];
  int taken=alias_taken(v,dir_cluster,out);if(taken<0)return taken;
  if(!taken)return 0;
 }
 return SF_NO_SPACE;
}
static int find_run(SfFsVolume*v,uint32_t dir_cluster,uint32_t want,uint32_t*out){
 uint32_t slots=0;int r=dir_slot_count(v,dir_cluster,&slots);if(r)return r;
 uint32_t run=0,start=0;
 for(uint32_t slot=0;slot<slots;slot++){
  uint8_t e[32];r=read_entry(v,dir_cluster,slot,e);if(r)return r;
  if(e[0]==0x00||e[0]==0xE5){
   if(!run)start=slot;
   run++;
   if(run==want){
    while(start+want>=slots){r=dir_extend(v,dir_cluster);if(r)return r;slots+=(uint32_t)fat(v)->sectors_per_cluster*16u;}
    uint8_t term[32];memset(term,0,32);r=write_entry(v,dir_cluster,start+want,term);if(r)return r;
    *out=start;return 0;
   }
  }else run=0;
 }
 start=slots-run;
 r=dir_extend(v,dir_cluster);if(r)return r;
 uint8_t term[32];memset(term,0,32);r=write_entry(v,dir_cluster,start+want,term);if(r)return r;
 *out=start;return 0;
}
static void lfn_encode(uint16_t units[13],unsigned seq,unsigned last,uint8_t out[32],uint8_t sum){
 memset(out,0,32);
 out[0]=(uint8_t)(seq|(last?0x40u:0u));
 out[11]=ATTR_LFN;out[12]=0;out[13]=sum;
 const unsigned pos[13]={1,3,5,7,9,14,16,18,20,22,24,28,30};
 for(unsigned i=0;i<13;i++)put16(out+pos[i],units[i]);
}
static int dir_add(SfFsVolume*v,uint32_t dir_cluster,const char*name,uint8_t attr,uint32_t cluster,uint32_t size,FatNode*out){
 uint8_t alias[11];int r=make_alias(v,dir_cluster,name,alias);if(r)return r;
 uint8_t sum=0;for(unsigned i=0;i<11;i++)sum=(uint8_t)(((sum&1u)<<7)+(sum>>1)+alias[i]);
 size_t len=strlen(name);
 unsigned entries=(unsigned)((len+12)/13);if(!entries)return SF_INVALID;
 if(entries>LFN_ENTRIES)return SF_INVALID;
 uint32_t start=0;r=find_run(v,dir_cluster,entries+1,&start);if(r)return r;
 uint16_t units[LFN_UNITS];memset(units,0xFF,sizeof(units));
 for(size_t i=0;i<len;i++)units[i]=(uint16_t)(uint8_t)name[i];
 units[len]=0;
 /* 物理顺序：最高序号在前，随后序号递减；序号 1 紧邻短名项。 */
 for(unsigned seq=entries;seq>=1;seq--){
  uint16_t chunk[13];memcpy(chunk,units+(seq-1u)*13u,13*sizeof(uint16_t));
  uint8_t e[32];lfn_encode(chunk,seq,seq==entries,e,sum);
  r=write_entry(v,dir_cluster,start+(entries-seq),e);if(r)return r;
 }
 uint8_t e[32];memset(e,0,32);memcpy(e,alias,11);
 e[11]=attr;e[12]=0;
 put16(e+20,(cluster>>16)&0xFFFFu);put16(e+26,cluster&0xFFFFu);put32(e+28,size);
 r=write_entry(v,dir_cluster,start+entries,e);if(r)return r;
 out->dir_cluster=dir_cluster;out->slot=start+entries;out->cluster=cluster;out->size=size;out->attr=attr;
 return 0;
}
static int dir_delete(SfFsVolume*v,const FatNode*n){
 uint8_t e[32];int r=read_entry(v,n->dir_cluster,n->slot,e);if(r)return r;
 uint8_t del[32];memset(del,0,32);del[0]=0xE5;
 r=write_entry(v,n->dir_cluster,n->slot,del);if(r)return r;
 for(uint32_t slot=n->slot;slot>0;){
  slot--;
  r=read_entry(v,n->dir_cluster,slot,e);if(r)return r;
  if(e[0]==0xE5||e[11]!=ATTR_LFN)break;
  r=write_entry(v,n->dir_cluster,slot,del);if(r)return r;
 }
 return 0;
}
static int dir_empty(SfFsVolume*v,uint32_t dir_cluster){
 SfFat32*f=fat(v);
 DirCursor c={dir_cluster,0,0};uint32_t lba=0,off=0;uint8_t e[32];
 for(uint32_t guard=0;guard<f->cluster_count*((uint32_t)f->sectors_per_cluster*16u)+16u;guard++){
  int r=cursor_read(v,&c,e,&lba,&off);
  if(r==SF_NOT_FOUND)return 0;
  if(r)return r;
  if(e[0]==0x00)return 0;
  if(e[0]==0xE5||e[11]==ATTR_LFN||(e[11]&ATTR_VOLUME)){c.slot++;continue;}
  if(e[0]=='.'){c.slot++;continue;}
  return SF_BUSY;
 }
 return 0;
}

/* ---------- 文件 I/O ---------- */
static int update_entry(SfFsVolume*v,const FatNode*n,uint32_t cluster,uint32_t size){
 uint8_t e[32];int r=read_entry(v,n->dir_cluster,n->slot,e);if(r)return r;
 put16(e+20,(cluster>>16)&0xFFFFu);put16(e+26,cluster&0xFFFFu);put32(e+28,size);
 return write_entry(v,n->dir_cluster,n->slot,e);
}
static int zero_range(SfFsVolume*v,uint32_t first,uint64_t from,uint64_t to){
 SfFat32*f=fat(v);uint32_t cb=cluster_bytes(f);
 uint8_t zero[512];memset(zero,0,sizeof(zero));
 uint64_t pos=from;
 while(pos<to){
  uint32_t index=(uint32_t)(pos/cb);
  uint32_t cur=0;int r=chain_seek(v,first,index,&cur);if(r)return r;
  uint32_t within=(uint32_t)(pos%cb);
  while(within<cb&&pos<to){
   uint64_t lba=cluster_lba(f,cur)+within/512u;
   uint32_t off=within%512u;
   uint32_t chunk=512u-off;if(chunk>to-pos)chunk=(uint32_t)(to-pos);if(chunk>cb-within)chunk=cb-within;
   if(off==0&&chunk==512u){r=write_sector(v,lba,zero);}
   else{uint8_t s[512];r=read_sector(v,lba,s);if(!r){memcpy(s+off,zero,chunk);r=write_sector(v,lba,s);}}
   if(r)return r;
   pos+=chunk;within+=chunk;
  }
 }
 return 0;
}
static long fat_read(SfFsVolume*v,const FatNode*n,uint64_t offset,void*out,size_t bytes){
 SfFat32*f=fat(v);uint32_t cb=cluster_bytes(f);
 if(offset>=n->size)return 0;
 if(bytes>(uint64_t)n->size-offset)bytes=(size_t)((uint64_t)n->size-offset);
 if(!bytes)return 0;
 if(!n->cluster)return SF_BAD_FORMAT;
 uint32_t c=0;int r=chain_seek(v,n->cluster,(uint32_t)(offset/cb),&c);if(r)return r;
 uint32_t within=(uint32_t)(offset%cb);
 uint8_t*dst=out;size_t left=bytes;
 while(left){
  uint32_t lba=(uint32_t)cluster_lba(f,c)+within/512u,off=within%512u;
  uint8_t s[512];r=read_sector(v,lba,s);if(r)return r;
  uint32_t chunk=512u-off;if(chunk>left)chunk=(uint32_t)left;if(chunk>cb-within)chunk=cb-within;
  memcpy(dst,s+off,chunk);dst+=chunk;left-=chunk;within+=chunk;
  if(within==cb&&left){uint32_t next=0;r=fat_get(v,c,&next);if(r)return r;if(next>=FAT_EOC)return SF_BAD_FORMAT;c=next;within=0;}
 }
 return(long)bytes;
}
static long fat_write(SfFsVolume*v,FatNode*n,uint64_t offset,const void*data,size_t bytes){
 if(!v->writable)return SF_READ_ONLY;
 if(!bytes)return 0;
 if(offset+bytes>0xFFFFFFFFull)return SF_NO_SPACE;
 SfFat32*f=fat(v);uint32_t cb=cluster_bytes(f);
 uint64_t end=offset+bytes;
 uint32_t need=(uint32_t)((end+cb-1u)/cb);
 uint32_t first=n->cluster;
 int r=chain_ensure(v,first,need,&first);if(r)return r;
 if(offset>n->size){r=zero_range(v,first,n->size,offset);if(r)return r;}
 uint32_t c=0;r=chain_seek(v,first,(uint32_t)(offset/cb),&c);if(r)return r;
 uint32_t within=(uint32_t)(offset%cb);
 const uint8_t*src=data;size_t left=bytes;
 while(left){
  uint32_t lba=cluster_lba(f,c)+within/512u,off=within%512u;
  uint32_t chunk=512u-off;if(chunk>left)chunk=(uint32_t)left;if(chunk>cb-within)chunk=cb-within;
  if(off==0&&chunk==512u)r=write_sector(v,lba,src);
  else{uint8_t s[512];r=read_sector(v,lba,s);if(!r){memcpy(s+off,src,chunk);r=write_sector(v,lba,s);}}
  if(r)return r;
  src+=chunk;left-=chunk;within+=chunk;
  if(within==cb&&left){uint32_t next=0;r=fat_get(v,c,&next);if(r)return r;if(next>=FAT_EOC)return SF_BAD_FORMAT;c=next;within=0;}
 }
 if(end>n->size)n->size=(uint32_t)end;
 r=update_entry(v,n,first,n->size);if(r)return r;
 n->cluster=first;
 return(long)bytes;
}

/* ---------- vtable ---------- */
static int parse_bpb(SfFat32*f,SfFsDev*dev){
 if(!dev||!dev->read||dev->sectors<32)return SF_INVALID;
 uint8_t s[512];int r=dev->read(dev->context,0,s);if(r)return r;
 if(s[510]!=0x55||s[511]!=0xAA)return SF_BAD_FORMAT;
 if(memcmp(s+82,"FAT32   ",8))return SF_BAD_FORMAT;
 uint32_t bps=u16(s+11),spc=s[13],rsvd=u16(s+14),fats=s[16];
 uint32_t total=u16(s+19)?u16(s+19):u32(s+32);
 uint32_t fatsz=u16(s+22)?u16(s+22):u32(s+36);
 uint32_t root=u32(s+44);
 if(bps!=512)return SF_BAD_FORMAT;
 if(spc!=1&&spc!=2&&spc!=4&&spc!=8&&spc!=16&&spc!=32&&spc!=64&&spc!=128)return SF_BAD_FORMAT;
 if(rsvd<1||fats<1||fats>2||!fatsz||root<2)return SF_BAD_FORMAT;
 if(total<rsvd+(uint64_t)fats*fatsz+spc)return SF_BAD_FORMAT;
 if(total>dev->sectors)return SF_BAD_FORMAT;
 uint32_t clusters=(uint32_t)((total-rsvd-(uint64_t)fats*fatsz)/spc);
 if(clusters<1||clusters>=FAT_CLUSTER_MAX)return SF_BAD_FORMAT;
 memset(f,0,sizeof(*f));
 f->bytes_per_sector=(uint16_t)bps;f->sectors_per_cluster=(uint8_t)spc;
 f->reserved_sectors=(uint16_t)rsvd;f->fat_count=(uint8_t)fats;f->fat_sectors=fatsz;
 f->total_sectors=total;f->root_cluster=root;
 f->first_data_sector=rsvd+fats*fatsz;f->cluster_count=clusters;
 f->serial=u32(s+67);f->alloc_hint=2;
 return 0;
}
static int fat_probe(SfFsDev*dev){
 SfFat32 probe;
 return parse_bpb(&probe,dev);
}
static int fat_mount(SfFsVolume*v,SfFsDev*dev,const SfFsMountOptions*options){
 if(!v->state||v->state_bytes<sizeof(SfFat32))return SF_INVALID;
 SfFat32*f=fat(v);
 int r=parse_bpb(f,dev);if(r)return r;
 /* 只读介质、只读挂载和只读请求三者取与：任何一条为真都不能写。 */
 v->writable=options&&options->writable&&!(options->flags&SF_FS_MNT_READ_ONLY)&&dev->write?1u:0u;
 memset(v->volume_id,0,sizeof(v->volume_id));
 memcpy(v->volume_id,&f->serial,4);
 return 0;
}
static int fat_unmount(SfFsVolume*v){return flush_dev(v);}
int sf_fat32_geometry(uint64_t sectors,SfFat32Geometry*out){
 if(!out||sectors<2048||sectors>0xFFFFFFFFull)return SF_INVALID;
 uint32_t spc=1;
 while(sectors/spc>FAT_CLUSTER_MAX-2u)spc*=2;
 uint32_t rsvd=32,fats=2,fatsz=1;
 for(;;){
  uint64_t data=sectors-rsvd-(uint64_t)fats*fatsz;
  if(data<1)return SF_NO_SPACE;
  uint32_t clusters=(uint32_t)(data/spc);
  uint64_t need=((uint64_t)(clusters+2u)*4u+511u)/512u;
  if(need<=fatsz)break;
  fatsz=(uint32_t)need;
 }
 uint32_t clusters=(uint32_t)((sectors-rsvd-(uint64_t)fats*fatsz)/spc);
 if(!clusters||clusters>=FAT_CLUSTER_MAX)return SF_NO_SPACE;
 out->reserved_sectors=rsvd;out->fat_sectors=fatsz;out->total_sectors=(uint32_t)sectors;
 out->cluster_count=clusters;out->root_cluster=2;out->first_data_sector=rsvd+fats*fatsz;
 out->sectors_per_cluster=(uint8_t)spc;out->serial=0x53463031u;
 return 0;
}
static int fat_format(SfFsVolume*v,SfFsDev*dev){
 if(!dev||!dev->write)return SF_READ_ONLY;
 SfFat32Geometry g;int r=sf_fat32_geometry(dev->sectors,&g);if(r)return r;
 uint8_t boot[512];memset(boot,0,sizeof(boot));
 boot[0]=0xEB;boot[1]=0x58;boot[2]=0x90;memcpy(boot+3,"SPIRITFO",8);
 put16(boot+11,512);boot[13]=g.sectors_per_cluster;put16(boot+14,g.reserved_sectors);
 boot[16]=2;put16(boot+17,0);put16(boot+19,0);boot[21]=0xF8;put16(boot+22,0);
 put16(boot+24,63);put16(boot+26,255);put32(boot+28,0);put32(boot+32,g.total_sectors);
 put32(boot+36,g.fat_sectors);put16(boot+40,0);put16(boot+42,0);put32(boot+44,g.root_cluster);
 put16(boot+48,1);put16(boot+50,6);boot[64]=0x80;boot[66]=0x29;put32(boot+67,g.serial);
 memcpy(boot+71,"NO NAME    ",11);memcpy(boot+82,"FAT32   ",8);
 boot[510]=0x55;boot[511]=0xAA;
 uint8_t info[512];memset(info,0,sizeof(info));
 put32(info,0x41615252u);put32(info+484,0x61417272u);put32(info+488,0xFFFFFFFFu);put32(info+492,0xFFFFFFFFu);put32(info+508,0xAA550000u);
 r=write_sector(v,0,boot);if(r)return r;
 r=write_sector(v,1,info);if(r)return r;
 r=write_sector(v,6,boot);if(r)return r;
 r=write_sector(v,7,info);if(r)return r;
 uint8_t zero[512];memset(zero,0,sizeof(zero));
 uint8_t fat0[512];memset(fat0,0,sizeof(fat0));
 put32(fat0,0x0FFFFFF8u);put32(fat0+4,0x0FFFFFFFu);put32(fat0+8,0x0FFFFFFFu);
 for(unsigned copy=0;copy<2;copy++){
  uint32_t base=g.reserved_sectors+copy*g.fat_sectors;
  for(uint32_t i=0;i<g.fat_sectors;i++){
   r=write_sector(v,base+i,i==0?fat0:zero);if(r)return r;
  }
 }
 uint32_t root_lba=g.first_data_sector;
 for(unsigned i=0;i<g.sectors_per_cluster;i++){r=write_sector(v,root_lba+i,zero);if(r)return r;}
 if(!v->state||v->state_bytes<sizeof(SfFat32))return SF_INVALID;
 SfFat32*f=fat(v);memset(f,0,sizeof(*f));
 f->bytes_per_sector=512;f->sectors_per_cluster=g.sectors_per_cluster;
 f->reserved_sectors=(uint16_t)g.reserved_sectors;f->fat_count=2;f->fat_sectors=g.fat_sectors;
 f->total_sectors=g.total_sectors;f->root_cluster=g.root_cluster;
 f->first_data_sector=g.first_data_sector;f->cluster_count=g.cluster_count;
 f->serial=g.serial;f->alloc_hint=2;
 memset(v->volume_id,0,sizeof(v->volume_id));memcpy(v->volume_id,&g.serial,4);
 return 0;
}
static int fat_statfs(SfFsVolume*v,SfFsStatFs*out){
 if(!out)return SF_INVALID;
 SfFat32*f=fat(v);
 memset(out,0,sizeof(*out));
 out->total_bytes=(uint64_t)f->cluster_count*cluster_bytes(f);
 out->block_bytes=cluster_bytes(f);
 /* 逐扇区扫描 FAT 统计空闲簇：不依赖可能过期的 FSInfo 提示值。 */
 uint64_t free_clusters=0;
 for(uint32_t sector=0;sector<f->fat_sectors;sector++){
  uint8_t table[512];int r=read_sector(v,f->reserved_sectors+sector,table);if(r)return r;
  for(unsigned i=0;i<128;i++){
   uint32_t cluster=(sector*128u)+i;
   if(cluster<2||cluster>=f->cluster_count+2u)continue;
   if(!(u32(table+i*4)&0x0FFFFFFFu))free_clusters++;
  }
 }
 out->free_bytes=free_clusters*cluster_bytes(f);
 return 0;
}
static int fat_stat(SfFsVolume*v,const char*path,SfFsStat*out){
 if(!out)return SF_INVALID;
 FatNode n;int r=resolve(v,path,&n);if(r)return r;
 out->bytes=(n.attr&ATTR_DIR)?0:n.size;
 out->kind=(n.attr&ATTR_DIR)?SF_FS_KIND_DIR:SF_FS_KIND_FILE;out->reserved=0;
 return 0;
}
static int fat_getattr(SfFsVolume*v,const char*path,SfFsAttr*out){
 if(!out)return SF_INVALID;
 FatNode n;int r=resolve(v,path,&n);if(r)return r;
 memset(out,0,sizeof(*out));
 int dir=n.attr&ATTR_DIR;
 out->size=dir?0:n.size;
 out->kind=dir?SF_FS_KIND_DIR:SF_FS_KIND_FILE;
 out->links=1;
 if(!v->writable||(n.attr&ATTR_READ_ONLY))out->flags|=SF_FS_ATTR_READ_ONLY;
 return 0;
}
/* FAT32 没有 POSIX 元数据：属性由命名空间 sidecar 维护，驱动只报告不支持。 */
static int fat_setattr(SfFsVolume*v,const char*path,const SfFsAttr*in){
 (void)v;(void)path;(void)in;
 return SF_READ_ONLY;
}
static int fat_readdir(SfFsVolume*v,const char*path,uint64_t index,char*name,size_t size,unsigned*type){
 FatNode dir;int r=resolve(v,path,&dir);if(r)return r;
 if(!(dir.attr&ATTR_DIR))return SF_INVALID;
 if(!name)return SF_INVALID;
 SfFat32*f=fat(v);
 DirCursor c={dir.cluster,0,0};uint32_t lba=0,off=0;uint8_t e[32];
 uint16_t units[LFN_MAX];unsigned used=0;uint8_t want=0;int have=0;uint64_t seen=0;
 for(uint32_t guard=0;guard<f->cluster_count*((uint32_t)f->sectors_per_cluster*16u)+16u;guard++){
  r=cursor_read(v,&c,e,&lba,&off);
  if(r==SF_NOT_FOUND)return SF_NOT_FOUND;
  if(r)return r;
  if(e[0]==0x00)return SF_NOT_FOUND;
  if(e[0]==0xE5){have=0;used=0;c.slot++;continue;}
  if(e[11]==ATTR_LFN){
   unsigned seq=e[0]&0x1Fu;
   if(e[0]&0x40){memset(units,0,sizeof(units));used=0;want=e[13];have=1;}
   if(have&&seq>=1&&seq<=LFN_ENTRIES){
    unsigned base=(seq-1u)*13u;const uint8_t*parts[3]={e+1,e+14,e+28};const unsigned lens[3]={5,6,2};
    unsigned at=base;
    for(unsigned p=0;p<3;p++)for(unsigned i=0;i<lens[p];i++)if(at<LFN_MAX)units[at++]=(uint16_t)u16(parts[p]+i*2);
    if(at>used)used=at;
   }
   c.slot++;continue;
  }
  if(e[11]&ATTR_VOLUME){have=0;used=0;c.slot++;continue;}
  char text[SF_FS_NAME_MAX+1];
  int ok=have&&want==short_sum(e)&&lfn_ascii(units,used,text)==0;
  if(!ok)short_name(e,text);
  have=0;used=0;
  if(!strcmp(text,".")||!strcmp(text,"..")){c.slot++;continue;}
  if(seen++==index){
   size_t n=strlen(text);if(n>=size)return SF_NO_SPACE;
   memcpy(name,text,n+1);if(type)*type=(e[11]&ATTR_DIR)?SF_FS_KIND_DIR:SF_FS_KIND_FILE;
   return 0;
  }
  c.slot++;
 }
 return SF_NOT_FOUND;
}
static long fat_read_op(SfFsVolume*v,const char*path,uint64_t offset,void*out,size_t bytes){
 if(bytes&&!out)return SF_INVALID;
 FatNode n;int r=resolve(v,path,&n);if(r)return r;
 if(n.attr&ATTR_DIR)return SF_INVALID;
 return fat_read(v,&n,offset,out,bytes);
}
static long fat_write_op(SfFsVolume*v,const char*path,uint64_t offset,const void*data,size_t bytes){
 if(bytes&&!data)return SF_INVALID;
 FatNode n;int r=resolve(v,path,&n);if(r)return r;
 if(n.attr&ATTR_DIR)return SF_INVALID;
 return fat_write(v,&n,offset,data,bytes);
}
static int fat_truncate(SfFsVolume*v,const char*path,uint64_t bytes){
 if(!v->writable)return SF_READ_ONLY;
 if(bytes>0xFFFFFFFFull)return SF_NO_SPACE;
 FatNode n;int r=resolve(v,path,&n);if(r)return r;
 if(n.attr&ATTR_DIR)return SF_INVALID;
 SfFat32*f=fat(v);uint32_t cb=cluster_bytes(f);
 if(bytes==n.size)return 0;
 if(bytes<n.size){
  uint32_t keep=(uint32_t)((bytes+cb-1u)/cb);
  if(!keep){
   if(n.cluster){r=fat_free_chain(v,n.cluster);if(r)return r;}
   n.cluster=0;
  }else{
   uint32_t last=0;r=chain_seek(v,n.cluster,keep-1,&last);if(r)return r;
   uint32_t next=0;r=fat_get(v,last,&next);if(r)return r;
   if(next<FAT_EOC){r=fat_free_chain(v,next);if(r)return r;}
   r=fat_set(v,last,FAT_EOC);if(r)return r;
  }
  n.size=(uint32_t)bytes;
  return update_entry(v,&n,n.cluster,n.size);
 }
 uint32_t need=(uint32_t)((bytes+cb-1u)/cb);
 uint32_t first=n.cluster;
 r=chain_ensure(v,first,need,&first);if(r)return r;
 uint32_t old=n.size;
 n.cluster=first;n.size=(uint32_t)bytes;
 r=zero_range(v,first,old,bytes);if(r)return r;
 return update_entry(v,&n,first,n.size);
}
static int fat_create(SfFsVolume*v,const char*path,int directory){
 if(!v->writable)return SF_READ_ONLY;
 char prefix[SF_FS_PATH_MAX],leaf[SF_FS_NAME_MAX+1];
 int r=split_leaf(path,prefix,leaf);if(r)return r;
 FatNode parent;r=resolve(v,prefix,&parent);if(r)return r;
 if(!(parent.attr&ATTR_DIR))return SF_NOT_FOUND;
 FatNode existing;r=dir_find(v,parent.cluster,leaf,&existing);
 if(!r)return SF_BUSY;
 if(r!=SF_NOT_FOUND)return r;
 uint32_t cluster=0;
 if(directory){
  r=fat_alloc(v,&cluster);if(r)return r;
  SfFat32*f=fat(v);uint8_t zero[512];memset(zero,0,sizeof(zero));
  uint32_t base=cluster_lba(f,cluster);
  for(unsigned i=0;i<f->sectors_per_cluster;i++){r=write_sector(v,base+i,zero);if(r)return r;}
  uint8_t dot[32];memset(dot,0,32);dot[0]='.';memset(dot+1,' ',10);dot[11]=ATTR_DIR;
  put16(dot+26,cluster&0xFFFFu);put16(dot+20,(cluster>>16)&0xFFFFu);
  r=write_entry(v,cluster,0,dot);if(r)return r;
  uint8_t dotdot[32];memset(dotdot,0,32);dotdot[0]='.';dotdot[1]='.';memset(dotdot+2,' ',9);dotdot[11]=ATTR_DIR;
  uint32_t up=parent.cluster==f->root_cluster?0:parent.cluster;
  put16(dotdot+26,up&0xFFFFu);put16(dotdot+20,(up>>16)&0xFFFFu);
  r=write_entry(v,cluster,1,dotdot);if(r)return r;
 }
 FatNode added;
 r=dir_add(v,parent.cluster,leaf,directory?ATTR_DIR:ATTR_ARCHIVE,cluster,0,&added);
 if(r&&directory&&cluster)fat_free_chain(v,cluster);
 return r;
}
static int fat_unlink(SfFsVolume*v,const char*path){
 if(!v->writable)return SF_READ_ONLY;
 FatNode n;int r=resolve(v,path,&n);if(r)return r;
 if(n.attr&ATTR_DIR)return SF_INVALID;
 if(n.cluster){r=fat_free_chain(v,n.cluster);if(r)return r;}
 return dir_delete(v,&n);
}
static int fat_rmdir(SfFsVolume*v,const char*path){
 if(!v->writable)return SF_READ_ONLY;
 FatNode n;int r=resolve(v,path,&n);if(r)return r;
 if(!(n.attr&ATTR_DIR))return SF_INVALID;
 if(!strcmp(path,"/"))return SF_BUSY;
 r=dir_empty(v,n.cluster);if(r)return r;
 if(n.cluster){r=fat_free_chain(v,n.cluster);if(r)return r;}
 return dir_delete(v,&n);
}
static int fat_rename(SfFsVolume*v,const char*from,const char*to,unsigned flags){
 /* 先建后删不是原子提交，也没有 NOREPLACE/EXCHANGE 语义：带标志必须拒绝。 */
 if(flags)return SF_INVALID;
 if(!v->writable)return SF_READ_ONLY;
 if(!strcmp(from,to))return 0;
 FatNode src;int r=resolve(v,from,&src);if(r)return r;
 if(!strcmp(from,"/"))return SF_INVALID;
 char prefix[SF_FS_PATH_MAX],leaf[SF_FS_NAME_MAX+1];
 r=split_leaf(to,prefix,leaf);if(r)return r;
 FatNode parent;r=resolve(v,prefix,&parent);if(r)return r;
 if(!(parent.attr&ATTR_DIR))return SF_NOT_FOUND;
 if((src.attr&ATTR_DIR)&&!strncmp(to,from,strlen(from))&&to[strlen(from)]=='/')return SF_INVALID;
 FatNode dest;r=dir_find(v,parent.cluster,leaf,&dest);
 if(!r){
  if(dest.dir_cluster==src.dir_cluster&&dest.slot==src.slot)return 0;
  if(dest.attr&ATTR_DIR){r=dir_empty(v,dest.cluster);if(r)return r;}
  if(dest.cluster&&fat_free_chain(v,dest.cluster))return SF_BAD_FORMAT;
  r=dir_delete(v,&dest);if(r)return r;
 }else if(r!=SF_NOT_FOUND)return r;
 FatNode added;
 r=dir_add(v,parent.cluster,leaf,src.attr,src.cluster,src.size,&added);if(r)return r;
 r=dir_delete(v,&src);if(r)return r;
 if(src.attr&ATTR_DIR){
  SfFat32*f=fat(v);
  uint32_t up=parent.cluster==f->root_cluster?0:parent.cluster;
  uint8_t dotdot[32];memset(dotdot,0,32);dotdot[0]='.';dotdot[1]='.';memset(dotdot+2,' ',9);dotdot[11]=ATTR_DIR;
  put16(dotdot+26,up&0xFFFFu);put16(dotdot+20,(up>>16)&0xFFFFu);
  r=write_entry(v,src.cluster,1,dotdot);if(r)return r;
 }
 return 0;
}
static int fat_flush(SfFsVolume*v){return flush_dev(v);}
static int fat_fsync(SfFsVolume*v,const char*path){
 FatNode n;int r=resolve(v,path,&n);if(r)return r;
 return flush_dev(v);
}

const SfFsOps sf_fat32_ops={
 .name="fat32",.id=SF_FS_FORMAT_FAT32,.caps=0,.state_size=sizeof(SfFat32),
 .probe=fat_probe,.mount=fat_mount,.unmount=fat_unmount,.format=fat_format,
 .statfs=fat_statfs,.getattr=fat_getattr,.setattr=fat_setattr,.stat=fat_stat,
 .readdir=fat_readdir,.read=fat_read_op,.write=fat_write_op,.truncate=fat_truncate,
 .create=fat_create,.unlink=fat_unlink,.rmdir=fat_rmdir,.rename=fat_rename,
 .flush=fat_flush,.fsync=fat_fsync
};
