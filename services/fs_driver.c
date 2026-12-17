/* 文件系统驱动注册表与统一入口。 */
#include "fs_driver.h"
/* 内置驱动。新增格式时在这里追加一个声明即可，上层代码无需改动。 */
extern const SfFsOps sf_fat32_ops;
#define SF_FS_DRIVER_MAX 4u
static const SfFsOps*drivers[SF_FS_DRIVER_MAX];
static unsigned driver_count;

static void builtin(void){
 if(driver_count)return;
 drivers[driver_count++]=&sf_fat32_ops;
}
int sf_fs_driver_register(const SfFsOps*ops){
 if(!ops||!ops->name||!ops->name[0]||!ops->mount||!ops->read||!ops->write)return SF_INVALID;
 builtin();
 for(unsigned i=0;i<driver_count;i++)if(!strcmp(drivers[i]->name,ops->name))return 0;
 if(driver_count==SF_FS_DRIVER_MAX)return SF_NO_SPACE;
 drivers[driver_count++]=ops;
 return 0;
}
const SfFsOps*sf_fs_driver_find(const char*name){
 builtin();
 if(!name||!name[0])return 0;
 for(unsigned i=0;i<driver_count;i++)if(!strcmp(drivers[i]->name,name))return drivers[i];
 return 0;
}
const SfFsOps*sf_fs_driver_at(unsigned index){builtin();return index<driver_count?drivers[index]:0;}
unsigned sf_fs_driver_count(void){builtin();return driver_count;}
int sf_fs_probe(SfFsDev*dev,unsigned*format){
 builtin();
 if(!dev||!dev->read||dev->sectors<2)return SF_INVALID;
 for(unsigned i=0;i<driver_count;i++){
  if(!drivers[i]->probe)continue;
  int r=drivers[i]->probe(dev);
  if(!r){if(format)*format=drivers[i]->id;return 0;}
  /* probe 只应把“不是本格式”报告为 SF_BAD_FORMAT；设备读取失败等应原样
   * 上抛，否则传输错误会被误判成卷损坏。 */
  if(r!=SF_BAD_FORMAT)return r;
 }
 return SF_BAD_FORMAT;
}
int sf_fs_mount(SfFsVolume*volume,const char*name,SfFsDev*dev,int writable,unsigned*format){
 builtin();
 if(!volume||!dev||!dev->read||!dev->sectors)return SF_INVALID;
 const SfFsOps*ops=0;
 if(name&&name[0]){
  ops=sf_fs_driver_find(name);
  if(!ops)return SF_NOT_FOUND;
  if(ops->probe){int r=ops->probe(dev);if(r)return r;}
 }else{
  for(unsigned i=0;i<driver_count;i++){
   if(!drivers[i]->probe)continue;
   int r=drivers[i]->probe(dev);
   if(r){if(r!=SF_BAD_FORMAT)return r;continue;}
   ops=drivers[i];break;
  }
  if(!ops)return SF_BAD_FORMAT;
 }
 memset(volume,0,sizeof(*volume));
 volume->ops=ops;volume->dev=*dev;volume->bytes=dev->sectors*512ull;
 volume->writable=writable?1u:0u;
 int r=ops->mount(volume,dev,writable?1:0);
 if(r)return r;
 volume->mounted=1;
 if(format)*format=ops->id;
 return 0;
}
int sf_fs_format(SfFsVolume*volume,const char*name,SfFsDev*dev){
 builtin();
 if(!volume||!dev||!dev->read||!dev->write||!dev->sectors)return SF_INVALID;
 const SfFsOps*ops=sf_fs_driver_find(name&&name[0]?name:0);
 if(!ops||!ops->format)return SF_NOT_FOUND;
 memset(volume,0,sizeof(*volume));
 volume->ops=ops;volume->dev=*dev;volume->bytes=dev->sectors*512ull;volume->writable=1;
 int r=ops->format(volume,dev);
 if(r)return r;
 volume->mounted=1;
 return 0;
}
int sf_fs_stat(SfFsVolume*v,const char*path,SfFsStat*out){return v&&v->mounted&&v->ops->stat?v->ops->stat(v,path,out):SF_DEVICE_GONE;}
int sf_fs_readdir(SfFsVolume*v,const char*path,unsigned index,char*name,size_t size,unsigned*type){return v&&v->mounted&&v->ops->readdir?v->ops->readdir(v,path,index,name,size,type):SF_DEVICE_GONE;}
long sf_fs_read(SfFsVolume*v,const char*path,uint64_t offset,void*out,size_t bytes){return v&&v->mounted&&v->ops->read?v->ops->read(v,path,offset,out,bytes):SF_DEVICE_GONE;}
long sf_fs_write(SfFsVolume*v,const char*path,uint64_t offset,const void*data,size_t bytes){return v&&v->mounted&&v->ops->write?v->ops->write(v,path,offset,data,bytes):SF_DEVICE_GONE;}
int sf_fs_truncate(SfFsVolume*v,const char*path,uint64_t bytes){return v&&v->mounted&&v->ops->truncate?v->ops->truncate(v,path,bytes):SF_DEVICE_GONE;}
int sf_fs_create(SfFsVolume*v,const char*path,int directory){return v&&v->mounted&&v->ops->create?v->ops->create(v,path,directory):SF_DEVICE_GONE;}
int sf_fs_unlink(SfFsVolume*v,const char*path){return v&&v->mounted&&v->ops->unlink?v->ops->unlink(v,path):SF_DEVICE_GONE;}
int sf_fs_rmdir(SfFsVolume*v,const char*path){return v&&v->mounted&&v->ops->rmdir?v->ops->rmdir(v,path):SF_DEVICE_GONE;}
int sf_fs_rename(SfFsVolume*v,const char*from,const char*to){return v&&v->mounted&&v->ops->rename?v->ops->rename(v,from,to):SF_DEVICE_GONE;}
int sf_fs_flush(SfFsVolume*v){return v&&v->mounted&&v->ops->flush?v->ops->flush(v):SF_DEVICE_GONE;}
