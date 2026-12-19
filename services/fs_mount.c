/* 挂载表：最长前缀路由与跨挂载语义。 */
#include "fs_mount.h"
void sf_mount_table_init(SfMountTable*table){
 if(table)memset(table,0,sizeof(*table));
}
static int point_ok(const char*point){
 if(!point||point[0]!='/')return 0;
 size_t len=strlen(point);
 if(len>=SF_FS_PATH_MAX)return 0;
 if(len>1&&point[len-1]=='/')return 0;
 return 1;
}
int sf_mount_attach(SfMountTable*table,const char*point,const char*driver,SfFsDev*dev,const SfFsMountOptions*opts,SfFsPool*pool,unsigned*format){
 if(!table||!point_ok(point)||!dev||!dev->read)return SF_INVALID;
 if(table->count==SF_FS_MOUNT_MAX||table->next_id==UINT32_MAX)return SF_NO_SPACE;
 for(unsigned i=0;i<table->count;i++)if(!strcmp(table->mounts[i].point,point))return SF_BUSY;
 SfMount*mount=&table->mounts[table->count];
 memset(mount,0,sizeof(*mount));
 memcpy(mount->point,point,strlen(point)+1);
 int r=sf_fs_mount(&mount->volume,driver,dev,opts,pool,format);
 if(r){memset(mount,0,sizeof(*mount));return r;}
 mount->mount_id=++table->next_id;
 if(opts&&(opts->flags&SF_FS_MNT_READ_ONLY))mount->flags|=SF_MOUNT_FLAG_READ_ONLY;
 if(opts&&(opts->flags&SF_FS_MNT_NOEXEC))mount->flags|=SF_MOUNT_FLAG_NOEXEC;
 if(opts&&(opts->flags&SF_FS_MNT_OVERLAY))mount->flags|=SF_MOUNT_FLAG_OVERLAY;
 if(!mount->volume.writable)mount->flags|=SF_MOUNT_FLAG_READ_ONLY;
 table->count++;
 return 0;
}
int sf_mount_detach(SfMountTable*table,const char*point){
 if(!table||!point)return SF_INVALID;
 for(unsigned i=0;i<table->count;i++){
  if(strcmp(table->mounts[i].point,point))continue;
  int r=sf_fs_unmount(&table->mounts[i].volume);
  for(unsigned j=i+1;j<table->count;j++)table->mounts[j-1]=table->mounts[j];
  memset(&table->mounts[table->count-1],0,sizeof(table->mounts[0]));
  table->count--;
  return r;
 }
 return SF_NOT_FOUND;
}
int sf_mount_resolve(const SfMountTable*table,const char*path,const SfMount**mount,char*relative,size_t capacity){
 if(!table||!path||path[0]!='/'||!relative||!capacity)return SF_INVALID;
 const SfMount*best=0;size_t best_len=0;
 for(unsigned i=0;i<table->count;i++){
  const SfMount*candidate=&table->mounts[i];
  size_t len=strlen(candidate->point);
  if(best&&len<=best_len)continue;
  if(strncmp(path,candidate->point,len))continue;
  if(path[len]&&path[len]!='/')continue;
  best=candidate;best_len=len;
 }
 if(!best)return SF_NOT_FOUND;
 const char*rest=path+best_len;
 if(!*rest)rest="/";
 size_t n=strlen(rest);
 if(n>=capacity)return SF_NO_SPACE;
 memcpy(relative,rest,n+1);
 *mount=best;
 return 0;
}
/* 解析后直接转发；所有公开入口都用同一套前缀规则，避免各调用点自行拼路径。 */
#define FORWARD(call) do{SfMount*mount=0;char relative[SF_FS_PATH_MAX];(void)relative;int r=sf_mount_resolve(table,path,(const SfMount**)&mount,relative,sizeof(relative));if(r)return r;return call;}while(0)
int sf_mount_statfs(SfMountTable*table,const char*path,SfFsStatFs*out){
 FORWARD(sf_fs_statfs(&mount->volume,out));
}
int sf_mount_getattr(SfMountTable*table,const char*path,SfFsAttr*out){
 FORWARD(sf_fs_getattr(&mount->volume,relative,out));
}
int sf_mount_setattr(SfMountTable*table,const char*path,const SfFsAttr*in){
 FORWARD(sf_fs_setattr(&mount->volume,relative,in));
}
int sf_mount_stat(SfMountTable*table,const char*path,SfFsStat*out){
 FORWARD(sf_fs_stat(&mount->volume,relative,out));
}
int sf_mount_readdir(SfMountTable*table,const char*path,uint64_t index,char*name,size_t size,unsigned*type){
 FORWARD(sf_fs_readdir(&mount->volume,relative,index,name,size,type));
}
long sf_mount_read(SfMountTable*table,const char*path,uint64_t offset,void*out,size_t bytes){
 FORWARD(sf_fs_read(&mount->volume,relative,offset,out,bytes));
}
long sf_mount_write(SfMountTable*table,const char*path,uint64_t offset,const void*data,size_t bytes){
 FORWARD(sf_fs_write(&mount->volume,relative,offset,data,bytes));
}
int sf_mount_truncate(SfMountTable*table,const char*path,uint64_t bytes){
 FORWARD(sf_fs_truncate(&mount->volume,relative,bytes));
}
int sf_mount_create(SfMountTable*table,const char*path,int directory){
 FORWARD(sf_fs_create(&mount->volume,relative,directory));
}
int sf_mount_unlink(SfMountTable*table,const char*path){
 FORWARD(sf_fs_unlink(&mount->volume,relative));
}
int sf_mount_rmdir(SfMountTable*table,const char*path){
 FORWARD(sf_fs_rmdir(&mount->volume,relative));
}
int sf_mount_fsync(SfMountTable*table,const char*path){
 FORWARD(sf_fs_fsync(&mount->volume,relative));
}
int sf_mount_rename(SfMountTable*table,const char*from,const char*to,unsigned flags){
 if(!table||!from||!to)return SF_INVALID;
 const SfMount*source=0,*target=0;char a[SF_FS_PATH_MAX],b[SF_FS_PATH_MAX];
 int r=sf_mount_resolve(table,from,&source,a,sizeof(a));if(r)return r;
 r=sf_mount_resolve(table,to,&target,b,sizeof(b));if(r)return r;
 if(source!=target)return SF_EXDEV;
 return sf_fs_rename((SfFsVolume*)&source->volume,a,b,flags);
}
int sf_mount_flush(SfMountTable*table,const char*point){
 if(!table||!point)return SF_INVALID;
 for(unsigned i=0;i<table->count;i++)
  if(!strcmp(table->mounts[i].point,point))return sf_fs_flush(&table->mounts[i].volume);
 return SF_NOT_FOUND;
}
