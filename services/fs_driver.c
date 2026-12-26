/* 文件系统驱动注册表、卷级内存池与统一入口。 */
#include "fs_driver.h"
/* 内置驱动。新增格式时在这里追加一个声明即可，上层代码无需改动。 */
extern const SfFsOps sf_fat32_ops;
extern const SfFsOps sf_ext2_ops;
static const SfFsOps*drivers[SF_FS_DRIVER_MAX];
static unsigned driver_count;

static void builtin(void){
 if(driver_count)return;
 drivers[driver_count++]=&sf_fat32_ops;
 drivers[driver_count++]=&sf_ext2_ops;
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

/* ---------- 卷级内存池 ---------- */
#define POOL_ALIGN 16u
#define POOL_HEAD (sizeof(SfFsPoolBlock))
static size_t pool_round(size_t bytes){return(bytes+POOL_ALIGN-1u)&~(size_t)(POOL_ALIGN-1u);}
void sf_fs_pool_init(SfFsPool*pool,void*memory,size_t bytes){
 if(!pool)return;
 pool->memory=0;pool->bytes=0;pool->head=0;
 if(!memory||bytes<POOL_HEAD+POOL_ALIGN)return;
 /* 块头必须自然对齐，否则 uint64 状态字段会落在奇地址上。 */
 size_t skew=(size_t)((POOL_ALIGN-(uintptr_t)memory%POOL_ALIGN)%POOL_ALIGN);
 if(bytes-skew<POOL_HEAD+POOL_ALIGN||bytes-skew>0xFFFFFFFFu)return;
 SfFsPoolBlock*first=(SfFsPoolBlock*)((uint8_t*)memory+skew);
 first->size=(uint32_t)(bytes-skew);first->used=0;first->next=0;
 pool->memory=(uint8_t*)memory+skew;pool->bytes=bytes-skew;pool->head=first;
}
void*sf_fs_pool_alloc(SfFsPool*pool,size_t bytes){
 if(!pool||!pool->head||!bytes)return 0;
 size_t want=pool_round(bytes);
 if(want>0xFFFFFFFFu-POOL_HEAD)return 0;
 want+=POOL_HEAD;
 for(SfFsPoolBlock*b=pool->head;b;b=b->next){
  if(b->used||b->size<want)continue;
  /* 只有剩余部分还能容下一个块头时才切分，避免碎片块无法回收。 */
  if(b->size-want>=POOL_HEAD+POOL_ALIGN){
   SfFsPoolBlock*rest=(SfFsPoolBlock*)((uint8_t*)b+want);
   rest->size=b->size-(uint32_t)want;rest->used=0;rest->next=b->next;
   b->size=(uint32_t)want;b->next=rest;
  }
  b->used=1;
  return (uint8_t*)b+POOL_HEAD;
 }
 return 0;
}
int sf_fs_pool_free(SfFsPool*pool,void*ptr){
 if(!pool||!pool->head||!ptr)return SF_INVALID;
 uint8_t*target=(uint8_t*)ptr;
 if(target<pool->memory||target>=pool->memory+pool->bytes)return SF_INVALID;
 SfFsPoolBlock*previous=0;
 for(SfFsPoolBlock*b=pool->head;b;previous=b,b=b->next){
  if((uint8_t*)b+POOL_HEAD!=target)continue;
  if(!b->used)return SF_INVALID;
  b->used=0;
  if(b->next&&!b->next->used){b->size+=b->next->size;b->next=b->next->next;}
  if(previous&&!previous->used){previous->size+=b->size;previous->next=b->next;}
  return 0;
 }
 return SF_INVALID;
}
size_t sf_fs_pool_free_bytes(SfFsPool*pool){
 if(!pool||!pool->head)return 0;
 size_t total=0;
 for(SfFsPoolBlock*b=pool->head;b;b=b->next)if(!b->used&&b->size>POOL_HEAD)total+=b->size-POOL_HEAD;
 return total;
}

/* ---------- 设备视图 ---------- */
int sf_fs_dev_ok(const SfFsDev*dev){
 if(!dev||!dev->read||!dev->sectors)return 0;
 if(dev->logical_bytes&&dev->logical_bytes!=512u)return 0;
 return 1;
}
uint64_t sf_fs_dev_now(const SfFsDev*dev){
 if(!dev||!dev->now)return 0;
 return dev->now(dev->context);
}
static int dev_lba(const SfFsDev*dev,uint64_t lba,uint64_t*out){
 if(!sf_fs_dev_ok(dev)||lba>=dev->sectors)return SF_INVALID;
 if(dev->base>UINT64_MAX-lba)return SF_INVALID;
 *out=dev->base+lba;
 return 0;
}
int sf_fs_dev_read(const SfFsDev*dev,uint64_t lba,uint8_t out[512]){
 uint64_t abs=0;int r=dev_lba(dev,lba,&abs);if(r)return r;
 return dev->read(dev->context,abs,out);
}
int sf_fs_dev_write(const SfFsDev*dev,uint64_t lba,const uint8_t in[512]){
 uint64_t abs=0;int r=dev_lba(dev,lba,&abs);if(r)return r;
 if(!dev->write)return SF_READ_ONLY;
 return dev->write(dev->context,abs,in);
}
int sf_fs_dev_flush(const SfFsDev*dev){
 if(!sf_fs_dev_ok(dev))return SF_INVALID;
 return dev->flush?dev->flush(dev->context):0;
}
int sf_fs_dev_partition(SfFsDev*out,const SfFsDev*disk,uint64_t base,uint64_t sectors){
 if(!out||!sf_fs_dev_ok(disk)||!sectors)return SF_INVALID;
 if(base>=disk->sectors||sectors>disk->sectors-base)return SF_INVALID;
 if(disk->base>UINT64_MAX-base)return SF_INVALID;
 *out=*disk;
 out->base=disk->base+base;
 out->sectors=sectors;
 return 0;
}

/* ---------- 挂载与探测 ---------- */
int sf_fs_probe(SfFsDev*dev,unsigned*format){
 builtin();
 if(!dev||!dev->read||dev->sectors<2)return SF_INVALID;
 for(unsigned i=0;i<driver_count;i++){
  if(!drivers[i]->probe)continue;
  if(!drivers[i]->probe(dev)){if(format)*format=drivers[i]->id;return 0;}
 }
 return SF_BAD_FORMAT;
}
static int options_ok(const SfFsMountOptions*o){
 return o&&!(o->flags&~(SF_FS_MNT_READ_ONLY|SF_FS_MNT_NOEXEC|SF_FS_MNT_OVERLAY));
}
/* 状态分配与失败回滚共用同一段逻辑，格式化和挂载语义保持一致。 */
static int state_alloc(SfFsVolume*volume,SfFsPool*pool){
 if(!volume->ops->state_size)return 0;
 if(!pool)return SF_NO_SPACE;
 void*state=sf_fs_pool_alloc(pool,volume->ops->state_size);
 if(!state)return SF_NO_SPACE;
 memset(state,0,volume->ops->state_size);
 volume->state=state;volume->state_bytes=volume->ops->state_size;volume->pool=pool;
 return 0;
}
static void state_release(SfFsVolume*volume){
 if(volume->state&&volume->pool)sf_fs_pool_free(volume->pool,volume->state);
 volume->state=0;volume->state_bytes=0;volume->pool=0;
}
static void volume_init(SfFsVolume*volume,const SfFsOps*ops,SfFsDev*dev,int writable,SfFsPool*pool){
 memset(volume,0,sizeof(*volume));
 volume->ops=ops;volume->dev=*dev;volume->bytes=dev->sectors*512ull;
 volume->writable=writable?1u:0u;volume->pool=pool;
}
int sf_fs_mount(SfFsVolume*volume,const char*name,SfFsDev*dev,const SfFsMountOptions*opts,SfFsPool*pool,unsigned*format){
 builtin();
 if(!volume||!dev||!dev->read||!dev->sectors)return SF_INVALID;
 SfFsMountOptions options={1,0};
 if(opts)options=*opts;
 if(!options_ok(&options))return SF_INVALID;
 const SfFsOps*ops=0;
 if(name&&name[0]){
  ops=sf_fs_driver_find(name);
  if(!ops)return SF_NOT_FOUND;
  if(ops->probe&&ops->probe(dev))return SF_BAD_FORMAT;
 }else{
  for(unsigned i=0;i<driver_count;i++){
   if(!drivers[i]->probe||drivers[i]->probe(dev))continue;
   ops=drivers[i];break;
  }
  if(!ops)return SF_BAD_FORMAT;
 }
 int writable=options.flags&SF_FS_MNT_READ_ONLY?0:options.writable?1:0;
 volume_init(volume,ops,dev,writable,pool);
 int r=state_alloc(volume,pool);if(r){memset(volume,0,sizeof(*volume));return r;}
 r=ops->mount(volume,dev,&options);
 if(r){state_release(volume);memset(volume,0,sizeof(*volume));return r;}
 volume->mounted=1;
 if(format)*format=ops->id;
 return 0;
}
int sf_fs_format(SfFsVolume*volume,const char*name,SfFsDev*dev,SfFsPool*pool){
 builtin();
 if(!volume||!dev||!dev->read||!dev->write||!dev->sectors)return SF_INVALID;
 const SfFsOps*ops=sf_fs_driver_find(name&&name[0]?name:0);
 if(!ops||!ops->format)return SF_NOT_FOUND;
 volume_init(volume,ops,dev,1,pool);
 int r=state_alloc(volume,pool);if(r){memset(volume,0,sizeof(*volume));return r;}
 r=ops->format(volume,dev);
 if(r){state_release(volume);memset(volume,0,sizeof(*volume));return r;}
 volume->mounted=1;
 return 0;
}
int sf_fs_unmount(SfFsVolume*volume){
 if(!volume||!volume->mounted)return SF_DEVICE_GONE;
 int r=volume->ops->unmount?volume->ops->unmount(volume):0;
 state_release(volume);
 memset(volume,0,sizeof(*volume));
 return r;
}

/* ---------- 便捷封装 ---------- */
int sf_fs_statfs(SfFsVolume*v,SfFsStatFs*out){return v&&v->mounted&&v->ops->statfs?v->ops->statfs(v,out):SF_DEVICE_GONE;}
int sf_fs_getattr(SfFsVolume*v,const char*path,SfFsAttr*out){return v&&v->mounted&&v->ops->getattr?v->ops->getattr(v,path,out):SF_DEVICE_GONE;}
int sf_fs_setattr(SfFsVolume*v,const char*path,const SfFsAttr*in){return v&&v->mounted&&v->ops->setattr?v->ops->setattr(v,path,in):SF_DEVICE_GONE;}
int sf_fs_stat(SfFsVolume*v,const char*path,SfFsStat*out){return v&&v->mounted&&v->ops->stat?v->ops->stat(v,path,out):SF_DEVICE_GONE;}
int sf_fs_readdir(SfFsVolume*v,const char*path,uint64_t index,char*name,size_t size,unsigned*type){return v&&v->mounted&&v->ops->readdir?v->ops->readdir(v,path,index,name,size,type):SF_DEVICE_GONE;}
long sf_fs_read(SfFsVolume*v,const char*path,uint64_t offset,void*out,size_t bytes){return v&&v->mounted&&v->ops->read?v->ops->read(v,path,offset,out,bytes):SF_DEVICE_GONE;}
long sf_fs_write(SfFsVolume*v,const char*path,uint64_t offset,const void*data,size_t bytes){return v&&v->mounted&&v->ops->write?v->ops->write(v,path,offset,data,bytes):SF_DEVICE_GONE;}
int sf_fs_truncate(SfFsVolume*v,const char*path,uint64_t bytes){return v&&v->mounted&&v->ops->truncate?v->ops->truncate(v,path,bytes):SF_DEVICE_GONE;}
int sf_fs_create(SfFsVolume*v,const char*path,int directory){return v&&v->mounted&&v->ops->create?v->ops->create(v,path,directory):SF_DEVICE_GONE;}
/* 硬链接是格式能力：没有该入口的驱动明确报不支持，不静默退化。 */
int sf_fs_link(SfFsVolume*v,const char*from,const char*to){
 if(!v||!v->mounted)return SF_DEVICE_GONE;
 return v->ops->link?v->ops->link(v,from,to):SF_INVALID;
}
int sf_fs_symlink(SfFsVolume*v,const char*target,const char*linkpath){
 if(!v||!v->mounted)return SF_DEVICE_GONE;
 if(!v->writable)return SF_READ_ONLY;
 return v->ops->symlink?v->ops->symlink(v,target,linkpath):SF_INVALID;
}
long sf_fs_readlink(SfFsVolume*v,const char*path,char*out,size_t size){
 if(!v||!v->mounted)return SF_DEVICE_GONE;
 return v->ops->readlink?v->ops->readlink(v,path,out,size):SF_INVALID;
}
int sf_fs_unlink(SfFsVolume*v,const char*path){return v&&v->mounted&&v->ops->unlink?v->ops->unlink(v,path):SF_DEVICE_GONE;}
int sf_fs_rmdir(SfFsVolume*v,const char*path){return v&&v->mounted&&v->ops->rmdir?v->ops->rmdir(v,path):SF_DEVICE_GONE;}
int sf_fs_rename(SfFsVolume*v,const char*from,const char*to,unsigned flags){return v&&v->mounted&&v->ops->rename?v->ops->rename(v,from,to,flags):SF_DEVICE_GONE;}
int sf_fs_flush(SfFsVolume*v){return v&&v->mounted&&v->ops->flush?v->ops->flush(v):SF_DEVICE_GONE;}
int sf_fs_fsync(SfFsVolume*v,const char*path){return v&&v->mounted&&v->ops->fsync?v->ops->fsync(v,path):SF_DEVICE_GONE;}
