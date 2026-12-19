/* 持久化卷上的固定文件存储实现。只依赖 SfFsVolume 的通用接口。 */
#include "fat_store.h"
#include "package.h"

#define STORE_MAGIC "SFSTOR01"
#define STORE_VERSION 1u
#define STORE_ENTRY 77u       /* name_len + name[40] + bytes + sha256 */
#define STORE_HEADER 40u
#define STORE_NAMES 40u

static void put32(uint8_t*p,uint32_t n){p[0]=(uint8_t)n;p[1]=(uint8_t)(n>>8);p[2]=(uint8_t)(n>>16);p[3]=(uint8_t)(n>>24);}
static void put64(uint8_t*p,uint64_t n){for(unsigned i=0;i<8;i++)p[i]=(uint8_t)(n>>(i*8));}
static uint32_t get32(const uint8_t*p){return(uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);}
static uint64_t get64(const uint8_t*p){uint64_t n=0;for(unsigned i=0;i<8;i++)n|=(uint64_t)p[i]<<(i*8);return n;}
static int path_ok(const char*p){
 if(!p||p[0]!='/')return 0;
 size_t n=strlen(p);
 if(n<2||n>=64||p[n-1]=='/')return 0;
 for(size_t i=1;i<n;i++){unsigned c=(uint8_t)p[i];if(c<33||c>126||c=='\\')return 0;if(c=='/'&&p[i-1]=='/')return 0;}
 return 1;
}
static int store_read(SfFsVolume*fs,const char*path,void*out,size_t capacity,long*bytes){
 SfFsStat st;int r=sf_fs_stat(fs,path,&st);if(r)return r;
 if(st.kind!=SF_FS_KIND_FILE)return SF_BAD_FORMAT;
 if(st.bytes>capacity)return SF_NO_SPACE;
 uint64_t offset=0;uint8_t*dst=out;
 while(offset<st.bytes){
  size_t chunk=(size_t)(st.bytes-offset);if(chunk>capacity)chunk=capacity;
  long n=sf_fs_read(fs,path,offset,dst,chunk);
  if(n<0)return(int)n;
  if(!n)return SF_BAD_FORMAT;
  offset+=(uint64_t)n;dst+=n;
 }
 *bytes=(long)st.bytes;return 0;
}
static int store_write(SfFsVolume*fs,const char*path,const void*data,uint32_t bytes){
 SfFsStat st;int r=sf_fs_stat(fs,path,&st);
 int existed=1;
 if(r==SF_NOT_FOUND){r=sf_fs_create(fs,path,0);if(r)return r;existed=0;st.bytes=0;}
 else if(r)return r;
 else if(st.kind!=SF_FS_KIND_FILE)return SF_BAD_FORMAT;
 /* 覆盖写而不先截断到 0：保持首簇稳定，提交清单始终落在同一扇区，
   既减少分配抖动，也让故障注入可预测。 */
 uint32_t offset=0;const uint8_t*src=data;
 while(offset<bytes){
  long n=sf_fs_write(fs,path,offset,src+offset,bytes-offset);
  if(n<=0)return n<0?(int)n:SF_COMMIT_UNCERTAIN;
  offset+=(uint32_t)n;
 }
 if(existed&&st.bytes>bytes)r=sf_fs_truncate(fs,path,bytes);
 return r;
}
static int ensure_dir(SfFsVolume*fs,const char*path){
 SfFsStat st;int r=sf_fs_stat(fs,path,&st);
 if(!r)return st.kind==SF_FS_KIND_DIR?0:SF_BAD_FORMAT;
 if(r!=SF_NOT_FOUND)return r;
 return sf_fs_create(fs,path,1);
}
static int encode_manifest(SfFatStore*s,uint8_t out[SF_FAT_STORE_MANIFEST_BYTES],uint64_t generation,unsigned*count_out){
 memset(out,0,SF_FAT_STORE_MANIFEST_BYTES);
 memcpy(out,STORE_MAGIC,8);put32(out+8,STORE_VERSION);put64(out+12,generation);
 memcpy(out+20,s->volume,16);
 unsigned count=0;
 for(unsigned i=0;i<SF_FAT_STORE_FILES;i++){
  if(!s->files[i].path[0])continue;
  if(STORE_HEADER+(uint64_t)(count+1)*STORE_ENTRY>SF_FAT_STORE_MANIFEST_BYTES)return SF_NO_SPACE;
  uint8_t*e=out+STORE_HEADER+count*STORE_ENTRY;
  size_t n=strlen(s->files[i].path);
  e[0]=(uint8_t)n;memcpy(e+1,s->files[i].path,n);
  put32(e+1+STORE_NAMES,s->files[i].bytes);
  sf_sha256(e+1+STORE_NAMES+4,s->files[i].data,s->files[i].bytes);
  count++;
 }
 put32(out+36,count);*count_out=count;return 0;
}
static int decode_manifest(SfFatStore*s,const uint8_t*in,long bytes){
 if(bytes<(long)STORE_HEADER)return SF_BAD_FORMAT;
 if(memcmp(in,STORE_MAGIC,8)||get32(in+8)!=STORE_VERSION)return SF_BAD_FORMAT;
 if(memcmp(in+20,s->volume,16))return SF_BAD_FORMAT;
 unsigned count=get32(in+36);
 if(count>SF_FAT_STORE_FILES)return SF_BAD_FORMAT;
 if(bytes!=(long)(STORE_HEADER+(uint64_t)count*STORE_ENTRY))return SF_BAD_FORMAT;
 memset(s->files,0,sizeof(s->files));
 for(unsigned i=0;i<count;i++){
  const uint8_t*e=in+STORE_HEADER+i*STORE_ENTRY;
  unsigned nl=e[0];
  if(!nl||nl>=64)return SF_BAD_FORMAT;
  char path[64];memset(path,0,sizeof(path));memcpy(path,e+1,nl);
  if(!path_ok(path))return SF_BAD_FORMAT;
  uint32_t size=get32(e+1+STORE_NAMES);
  if(size>SF_FAT_STORE_FILE_BYTES)return SF_BAD_FORMAT;
  long got=0;int r=store_read(s->fs,path,s->files[i].data,SF_FAT_STORE_FILE_BYTES,&got);
  if(r)return r==SF_NOT_FOUND?SF_BAD_FORMAT:r;
  if(got!=(long)size)return SF_BAD_FORMAT;
  uint8_t hash[32];sf_sha256(hash,s->files[i].data,size);
  if(memcmp(hash,e+1+STORE_NAMES+4,32))return SF_BAD_FORMAT;
  memcpy(s->files[i].path,path,nl+1);s->files[i].bytes=size;
 }
 s->generation=get64(in+12);
 return 0;
}
int sf_fat_store_mount(SfFatStore*s,SfFsVolume*fs){
 if(!s||!fs)return SF_INVALID;
 memset(s->files,0,sizeof(s->files));
 s->ready=0;s->generation=0;s->fs=fs;
 if(!fs->mounted){
  SfFsDev dev=fs->dev;
  SfFsMountOptions options={fs->writable?1:0,0};
  sf_fs_pool_init(&s->pool,s->pool_memory,sizeof(s->pool_memory));
  int r=sf_fs_mount(fs,0,&dev,&options,&s->pool,0);if(r)return r;
 }
 memcpy(s->volume,fs->volume_id,16);
 if(fs->writable){
  int r=ensure_dir(fs,"/boot");if(r)return r;
  r=ensure_dir(fs,"/notes");if(r)return r;
  r=ensure_dir(fs,"/slots");if(r)return r;
 }
 uint8_t manifest[SF_FAT_STORE_MANIFEST_BYTES];long bytes=0;
 int r=store_read(fs,SF_FAT_STORE_GEN_PATH,manifest,sizeof(manifest),&bytes);
 if(r==SF_NOT_FOUND){
  if(!fs->writable){s->generation=1;s->ready=1;return 0;}
  unsigned count=0;r=encode_manifest(s,manifest,1,&count);if(r)return r;
  r=store_write(fs,SF_FAT_STORE_GEN_PATH,manifest,STORE_HEADER+count*STORE_ENTRY);if(r)return r;
  r=sf_fs_flush(fs);if(r)return r;
  s->generation=1;s->ready=1;return 0;
 }
 if(r)return r;
 r=decode_manifest(s,manifest,bytes);if(r)return r;
 s->ready=1;return 0;
}
long sf_fat_store_get(SfFatStore*s,const char*path,void*out,size_t capacity){
 if(!s||!s->ready)return SF_DEVICE_GONE;
 for(unsigned i=0;i<SF_FAT_STORE_FILES;i++){
  if(strcmp(s->files[i].path,path))continue;
  if(s->files[i].bytes>capacity)return SF_NO_SPACE;
  memcpy(out,s->files[i].data,s->files[i].bytes);
  return s->files[i].bytes;
 }
 return SF_NOT_FOUND;
}
int sf_fat_store_resize(SfFatStore*s,const char*path,uint64_t bytes){
 if(!s||!s->ready)return SF_DEVICE_GONE;
 if(!path_ok(path))return SF_INVALID;
 if(bytes>SF_FAT_STORE_FILE_BYTES)return SF_NO_SPACE;
 uint32_t old=0;
 for(unsigned i=0;i<SF_FAT_STORE_FILES;i++)if(!strcmp(s->files[i].path,path)){old=s->files[i].bytes;break;}
 if(bytes==old)return 0;
 memset(s->scratch,0,bytes);
 for(unsigned i=0;i<SF_FAT_STORE_FILES;i++){
  if(strcmp(s->files[i].path,path))continue;
  uint32_t keep=old<bytes?old:(uint32_t)bytes;
  memcpy(s->scratch,s->files[i].data,keep);break;
 }
 const char*paths[]={path};const void*data[]={s->scratch};uint32_t lengths[]={(uint32_t)bytes};
 return sf_fat_store_commit(s,paths,data,lengths,1);
}
int sf_fat_store_commit(SfFatStore*s,const char*const*paths,const void*const*data,const uint32_t*bytes,unsigned count){
 if(!s||!s->ready)return SF_DEVICE_GONE;
 if(!count||count>SF_FAT_STORE_FILES||s->generation==UINT64_MAX)return SF_INVALID;
 for(unsigned n=0;n<count;n++){
  if(!path_ok(paths[n])||bytes[n]>SF_FAT_STORE_FILE_BYTES)return SF_INVALID;
  for(unsigned j=0;j<n;j++)if(!strcmp(paths[j],paths[n]))return SF_INVALID;
 }
 /* 先更新内存表并直接写卷；失败即视为结果不确定并关闭卷。 */
 for(unsigned n=0;n<count;n++){
  unsigned slot=SF_FAT_STORE_FILES;
  for(unsigned i=0;i<SF_FAT_STORE_FILES;i++)if(!strcmp(s->files[i].path,paths[n])){slot=i;break;}
  if(slot==SF_FAT_STORE_FILES)for(unsigned i=0;i<SF_FAT_STORE_FILES;i++)if(!s->files[i].path[0]){slot=i;break;}
  if(slot==SF_FAT_STORE_FILES){s->ready=0;return SF_NO_SPACE;}
  memset(&s->files[slot],0,sizeof(s->files[slot]));
  memcpy(s->files[slot].path,paths[n],strlen(paths[n])+1);
  s->files[slot].bytes=bytes[n];
  memcpy(s->files[slot].data,data[n],bytes[n]);
  int r=store_write(s->fs,paths[n],s->files[slot].data,bytes[n]);
  if(r){s->ready=0;return SF_COMMIT_UNCERTAIN;}
 }
 if(sf_fs_flush(s->fs)){s->ready=0;return SF_COMMIT_UNCERTAIN;}
 uint64_t next=s->generation+1;
 uint8_t manifest[SF_FAT_STORE_MANIFEST_BYTES];unsigned entries=0;
 if(encode_manifest(s,manifest,next,&entries)){s->ready=0;return SF_COMMIT_UNCERTAIN;}
 if(store_write(s->fs,SF_FAT_STORE_GEN_PATH,manifest,STORE_HEADER+entries*STORE_ENTRY)||sf_fs_flush(s->fs)){s->ready=0;return SF_COMMIT_UNCERTAIN;}
 s->generation=next;
 return 0;
}
