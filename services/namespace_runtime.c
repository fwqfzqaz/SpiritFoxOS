#include "namespace_runtime.h"
#include "namespace_state.h"
/* 卷节点槽表：external = SF_NS_RW_BIT | slot，slot 0 固定为卷根。
 * 该表只保存卷内路径，真正的解析与 I/O 全部交给 SfFsVolume。 */
#define VOL_BIT SF_NS_RW_BIT
#define VOL_SLOT(external) ((external)&~VOL_BIT)
/* 驱动状态池：FAT32 只需要 36 字节，这里留出后续格式的空间；池内存在
 * 服务生命周期内不释放，避免依赖通用堆分配器。 */
#define NS_POOL_BYTES 4096u
static struct {
 SfNsControl control;
 SfFsVolume volume;
 char paths[SF_NS_VOL_NODE_MAX][SF_NS_PATH_MAX];
 uint8_t used[SF_NS_VOL_NODE_MAX];
 uint8_t pool_memory[NS_POOL_BYTES];
 SfFsPool pool;
 SfNsBrokerExchange exchange;
 void*context;
 uint64_t sequence;
 uint32_t writable;
 unsigned faulted;
} service;

static int64_t bad(void){service.faulted=1;return SF_BAD_FORMAT;}
static int64_t broker(SfMessage*m,unsigned op){
 if(!service.exchange||service.faulted)return SF_DEVICE_GONE;
 if(service.sequence==UINT64_MAX){service.faulted=1;return SF_NO_SPACE;}
 uint64_t id=++service.sequence,handle=m->handle,offset=m->offset;uint32_t mode=m->mode,requested=m->length;
 m->h=(SfIpcHeader){40,1,0,op,0,id,sizeof(*m)-40,0,0};
 int64_t from=service.exchange(service.context,m);if(from<0){service.faulted=1;return from;}
 if(from!=1||m->h.flags!=1||m->h.request_id!=id||m->h.opcode!=op||m->h.size!=40||m->h.protocol_major!=1||
    m->h.protocol_minor||m->h.payload_bytes!=sizeof(*m)-40||m->h.cap_count||m->h.deadline_ns||
    m->handle!=handle||m->offset!=offset||m->mode!=mode||m->length>sizeof(m->data))return bad();
 if(m->status<0){if(m->length||m->status<INT32_MIN)return bad();return m->status;}
 if(op==OP_NS_CB_READ||op==OP_NS_CB_PROJECTION||op==OP_NS_CB_CONSOLE_READ){if((uint64_t)m->status>requested||m->length!=(uint64_t)m->status)return bad();}
 else if(op==OP_NS_CB_WRITE||op==OP_NS_CB_CONSOLE){if(m->length||(uint64_t)m->status>requested)return bad();}
 else if(m->length||m->status)return bad();
 return m->status;
}
static long console(const void*data,size_t bytes){
 if(bytes>SF_MSG_BYTES)return SF_INVALID;SfMessage m={0};m.length=(uint32_t)bytes;memcpy(m.data,data,bytes);return(long)broker(&m,OP_NS_CB_CONSOLE);
}
static long console_read(void*out,size_t bytes){
 if(bytes>SF_MSG_BYTES)return SF_INVALID;SfMessage m={0};m.length=(uint32_t)bytes;
 int64_t r=broker(&m,OP_NS_CB_CONSOLE_READ);if(r>=0)memcpy(out,m.data,(size_t)r);return(long)r;
}
static long callback_read(unsigned op,unsigned index,uint64_t offset,void*out,size_t bytes){
 if(bytes>SF_MSG_BYTES)return SF_INVALID;SfMessage m={0};m.mode=index;m.offset=offset;m.length=(uint32_t)bytes;
 int64_t r=broker(&m,op);if(r>=0)memcpy(out,m.data,(size_t)r);return(long)r;
}
/* ---------- 槽表 ---------- */
static int slot_alloc(void){
 for(unsigned i=1;i<SF_NS_VOL_NODE_MAX;i++)if(!service.used[i])return(int)i;
 return -1;
}
static int slot_find(const char*path){
 for(unsigned i=0;i<SF_NS_VOL_NODE_MAX;i++)if(service.used[i]&&!strcmp(service.paths[i],path))return(int)i;
 return SF_NOT_FOUND;
}
static void slot_free(const char*path){
 int i=slot_find(path);if(i>=0){service.used[i]=0;service.paths[i][0]=0;}
}
static int slot_ok(unsigned slot){return slot<SF_NS_VOL_NODE_MAX&&service.used[slot];}
static int beneath(const char*root,const char*path){
 size_t n=strlen(root);
 return strlen(path)>=n&&!memcmp(root,path,n)&&(!path[n]||path[n]=='/');
}
/* ---------- 本地 I/O 回调 ---------- */
/* UINT32_MAX 是 Root 提供的 broker 节点（例如 /persist/notes）哨兵；它的
 * 读写由 sf-init 的 external hook 处理，不能落入 /disk 的卷节点槽表。 */
static long volume_read(unsigned index,uint64_t offset,void*out,size_t bytes){
 if(index==UINT32_MAX)return callback_read(OP_NS_CB_READ,index,offset,out,bytes);
 return sf_nsv_slot_read(VOL_SLOT(index),offset,out,bytes);
}
static long volume_write(unsigned index,uint64_t offset,const void*data,size_t bytes){
 if(index==UINT32_MAX){
  if(bytes>SF_MSG_BYTES)return SF_INVALID;
  SfMessage m={0};m.mode=index;m.offset=offset;m.length=(uint32_t)bytes;
  memcpy(m.data,data,bytes);
  return(long)broker(&m,OP_NS_CB_WRITE);
 }
 if(!service.volume.mounted)return SF_DEVICE_GONE;
 if(!service.writable)return SF_READ_ONLY;
 unsigned slot=VOL_SLOT(index);
 if(!slot_ok(slot))return SF_INVALID;
 return sf_fs_write(&service.volume,service.paths[slot],offset,data,bytes);
}
static int volume_truncate(unsigned index,uint64_t bytes){
 if(index==UINT32_MAX){
  SfMessage m={0};m.mode=index;m.offset=bytes;
  return(int)broker(&m,OP_NS_CB_TRUNCATE);
 }
 if(!service.volume.mounted)return SF_DEVICE_GONE;
 if(!service.writable)return SF_READ_ONLY;
 unsigned slot=VOL_SLOT(index);
 if(!slot_ok(slot))return SF_INVALID;
 return sf_fs_truncate(&service.volume,service.paths[slot],bytes);
}
/* ---------- 目录钩子 ---------- */
static int volume_rel(const char*path,const char**rel){
 if(!path)return SF_INVALID;
 if(strncmp(path,"/disk",5)||(path[5]&&path[5]!='/'))return SF_DENIED;
 const char*r=path+5;if(!*r)r="/";
 if(strlen(r)>=SF_NS_PATH_MAX)return SF_INVALID;
 *rel=r;return 0;
}
static int volume_times(void*context,const char*path,SfNsTimes*out){
 (void)context;
 if(!out)return SF_INVALID;
 if(!service.volume.mounted)return SF_DEVICE_GONE;
 const char*rel;int r=volume_rel(path,&rel);if(r)return r;
 SfFsAttr attr;r=sf_fs_getattr(&service.volume,rel,&attr);if(r)return r;
 out->atime=attr.atime;out->mtime=attr.mtime;out->ctime=attr.ctime;
 return 0;
}
static int volume_create(void*context,const char*path,int directory,uint32_t uid,unsigned mode,uint32_t*inode){
 (void)context;int r=0;
 if(!inode)return SF_INVALID;
 if(!service.writable)return SF_READ_ONLY;
 const char*rel;r=volume_rel(path,&rel);if(r)return r;
 r=sf_fs_create(&service.volume,rel,directory?1:0);if(r)return r;
 /* POSIX 格式把 mode/uid/gid 记在 inode 上；uid/gid 为 0 表示沿用默认值。 */
 if(service.volume.ops->caps&SF_FS_CAP_POSIX_MODE){
  SfFsAttr attr;memset(&attr,0,sizeof(attr));
  attr.mode=mode&0777u;attr.uid=uid;
  r=sf_fs_setattr(&service.volume,rel,&attr);
  if(r){if(directory)sf_fs_rmdir(&service.volume,rel);else sf_fs_unlink(&service.volume,rel);return r;}
 }
 int slot=slot_alloc();
 if(slot<0){if(directory)sf_fs_rmdir(&service.volume,rel);else sf_fs_unlink(&service.volume,rel);return SF_NO_SPACE;}
 service.used[slot]=1;memcpy(service.paths[slot],rel,strlen(rel)+1);
 *inode=(uint32_t)slot;return 0;
}
static int volume_remove(void*context,const char*path,int directory,uint32_t uid){
 (void)context;(void)uid;
 if(!service.writable)return SF_READ_ONLY;
 const char*rel;int r=volume_rel(path,&rel);if(r)return r;
 r=directory?sf_fs_rmdir(&service.volume,rel):sf_fs_unlink(&service.volume,rel);
 if(r)return r;
 slot_free(rel);return 0;
}
/* chmod/chown 落盘；FAT32 等无 POSIX 元数据的卷直接视为成功。 */
static int volume_assign(void*context,const char*path,uint32_t uid,uint32_t gid,unsigned mode){
 (void)context;
 if(!service.writable)return SF_READ_ONLY;
 const char*rel;int r=volume_rel(path,&rel);if(r)return r;
 if(!(service.volume.ops->caps&SF_FS_CAP_POSIX_MODE))return 0;
 SfFsAttr attr;memset(&attr,0,sizeof(attr));
 attr.mode=mode&0777u;attr.uid=uid;attr.gid=gid;
 return sf_fs_setattr(&service.volume,rel,&attr);
}
static int volume_rename(void*context,const char*from,const char*to,uint32_t uid){
 (void)context;(void)uid;
 if(!service.writable)return SF_READ_ONLY;
 const char*a,*b;int r=volume_rel(from,&a);if(r)return r;
 r=volume_rel(to,&b);if(r)return r;
 /* 先校验所有被改写路径的长度，再提交卷操作。 */
 for(unsigned i=0;i<SF_NS_VOL_NODE_MAX;i++){
  if(!service.used[i])continue;
  const char*p=service.paths[i];
  if(strcmp(p,a)&&!beneath(a,p))continue;
  if(strlen(b)+strlen(p)-strlen(a)>=SF_NS_PATH_MAX)return SF_INVALID;
 }
 r=sf_fs_rename(&service.volume,a,b,0);if(r)return r;
 for(unsigned i=0;i<SF_NS_VOL_NODE_MAX;i++){
  if(!service.used[i])continue;
  char*p=service.paths[i];
  if(strcmp(p,a)&&!beneath(a,p))continue;
  size_t alen=strlen(a),tail=strlen(p)-alen;char next[SF_NS_PATH_MAX];
  memcpy(next,b,strlen(b));memcpy(next+strlen(b),p+alen,tail+1);
  memcpy(p,next,strlen(b)+tail+1);
 }
 return 0;
}
static const SfNsDirBackend volume_dirs={volume_create,volume_remove,volume_rename,volume_assign,0,volume_times};
static long projection_read(unsigned index,uint64_t offset,void*out,size_t bytes){
 return callback_read(OP_NS_CB_PROJECTION,index,offset,out,bytes);
}
static int mount_open(unsigned tag){SfMessage m={0};m.handle=tag;return(int)broker(&m,OP_NS_CB_MOUNT_OPEN);}
static void mount_close(unsigned tag){SfMessage m={0};m.handle=tag;if(broker(&m,OP_NS_CB_MOUNT_CLOSE))service.faulted=1;}
void sf_nsv_init(SfNsBrokerExchange exchange,void*context){
 memset(&service,0,sizeof(service));service.exchange=exchange;service.context=context;
 const SfNsBackends b={console,volume_read,volume_write,volume_truncate,mount_open,mount_close,projection_read,console_read};
 sf_nsr_init(&service.control,sf_ns_default(),&b);
}
int sf_nsv_faulted(void){return service.faulted!=0;}
int sf_nsv_ready(void){return service.control.ready!=0;}
int64_t sf_nsv_dispatch(uint32_t caller,SfMessage*m){
 if(service.faulted){m->status=SF_DEVICE_GONE;m->length=0;return m->status;}
 return sf_nsr_dispatch(&service.control,caller,m);
}
static int add_entry(SfMountEntry*entries,unsigned*count,const char*path,unsigned type,unsigned external,uint32_t bytes,unsigned readonly){
 if(*count==SF_NS_NODE_MAX||strlen(path)>=sizeof(entries[0].path))return SF_NO_SPACE;
 SfMountEntry*e=&entries[(*count)++];memset(e,0,sizeof(*e));
 memcpy(e->path,path,strlen(path)+1);
 e->type=type;e->readonly=readonly?1:0;e->external=external;e->size=bytes;
 return 0;
}
static int publish(int writable){
 /* 已发布条目同时充当广度优先队列：父节点一定排在子节点之前，因此从
  * entries 里顺序取目录即可，不需要第二份路径数组。 */
 static SfMountEntry entries[SF_NS_NODE_MAX];
 unsigned count=0;
 memset(service.paths,0,sizeof(service.paths));memset(service.used,0,sizeof(service.used));
 service.used[0]=1;service.paths[0][0]='/';service.paths[0][1]=0;
 int r=add_entry(entries,&count,"/disk",NODE_DIR,VOL_BIT|0,0,writable?0:1);if(r)return r;
 for(unsigned cursor=0;cursor<count;cursor++){
  /* 只有目录需要继续展开；文件条目留在 entries 里供发布使用。 */
  if(entries[cursor].type!=NODE_DIR)continue;
  const char*ns=entries[cursor].path;
  const char*dir=ns+5;if(!*dir)dir="/";
  for(uint64_t index=0;;index++){
   char name[SF_FS_NAME_MAX+1];unsigned kind=0;
   int rc=sf_fs_readdir(&service.volume,dir,index,name,sizeof(name),&kind);
   if(rc==SF_NOT_FOUND)break;
   if(rc)return rc;
   char rel[SF_NS_PATH_MAX],full[SF_NS_PATH_MAX];
   size_t n=strlen(dir);
   if(!strcmp(dir,"/")){rel[0]='/';memcpy(rel+1,name,strlen(name)+1);}
   else{memcpy(rel,dir,n);rel[n]='/';memcpy(rel+n+1,name,strlen(name)+1);}
   if(strlen(rel)>=SF_NS_PATH_MAX)return SF_NO_SPACE;
   memcpy(full,"/disk",5);memcpy(full+5,rel,strlen(rel)+1);
   int slot=slot_alloc();if(slot<0)return SF_NO_SPACE;
   service.used[slot]=1;memcpy(service.paths[slot],rel,strlen(rel)+1);
   if(kind==SF_FS_KIND_DIR){
    r=add_entry(entries,&count,full,NODE_DIR,VOL_BIT|(unsigned)slot,0,writable?0:1);if(r)return r;
   }else{
    SfFsStat st;r=sf_fs_stat(&service.volume,rel,&st);
    if(r==SF_NOT_FOUND)return SF_BAD_FORMAT; /* readdir listed this entry */
    if(r)return r;
    if(st.bytes>UINT32_MAX)return SF_NO_SPACE;
    r=add_entry(entries,&count,full,NODE_DISK,VOL_BIT|(unsigned)slot,(uint32_t)st.bytes,writable?0:1);if(r)return r;
   }
  }
 }
 return sf_ns_mount_publish(service.control.ns,entries,count,1);
}
int sf_nsv_mount(SfFsDev*dev,int writable,unsigned*format){
 if(!dev||!dev->read)return SF_INVALID;
 if(service.volume.mounted)return SF_BUSY;
 SfFsDev copy=*dev;unsigned fmt=0;
 sf_fs_pool_init(&service.pool,service.pool_memory,sizeof(service.pool_memory));
 SfFsMountOptions options={writable?1:0,0};
 int r=sf_fs_mount(&service.volume,0,&copy,&options,&service.pool,&fmt);
 if(r)return r;
 r=publish(writable);
 if(r){sf_fs_unmount(&service.volume);return r;}
 service.writable=service.volume.writable;
 sf_ns_external(service.control.ns,volume_read,volume_write,volume_truncate);
 sf_ns_dir_backend(service.control.ns,&volume_dirs);
 if(format)*format=fmt;
 return 0;
}
int sf_nsv_format(SfFsDev*dev){
 if(!dev||!dev->write)return SF_READ_ONLY;
 SfFsVolume volume;SfFsDev copy=*dev;
 SfFsPool pool;uint8_t memory[NS_POOL_BYTES];
 sf_fs_pool_init(&pool,memory,sizeof(memory));
 int r=sf_fs_format(&volume,"fat32",&copy,&pool);if(r)return r;
 r=sf_fs_create(&volume,"/etc",1);
 if(!r)r=sf_fs_create(&volume,"/etc/readme.txt",0);
 static const char seed[]="SpiritFoxOS FAT32 volume\n";
 if(!r){
  long bytes=sf_fs_write(&volume,"/etc/readme.txt",0,seed,sizeof(seed)-1);
  if(bytes<0)r=(int)bytes;
  else if(bytes!=(long)(sizeof(seed)-1))r=SF_BAD_FORMAT;
 }
 if(!r)r=sf_fs_flush(&volume);
 int unmount=sf_fs_unmount(&volume);
 return r?r:unmount;
}
static int detach_volume(void*context){return sf_fs_try_unmount((SfFsVolume*)context);}
/* The FAT32/ext2 mount state lives in this private pool. Destroy it locally
 * only after reference checks; never call a dead backend or claim a flush. */
static int forget_dead_volume(void*context){
 SfFsVolume*v=context;
 if(v->pool!=&service.pool)return SF_BAD_FORMAT;
 if(v->state){int r=sf_fs_pool_free(v->pool,v->state);if(r)return r;}
 memset(v,0,sizeof(*v));return 0;
}
static int detach_with(int(*finish)(void*)){
 int r=sf_ns_unmount_after(service.control.ns,1,finish,&service.volume);
 if(r)return r;
 sf_ns_dir_backend(service.control.ns,0);
 sf_ns_external(service.control.ns,0,0,0);
 service.writable=0;
 memset(service.used,0,sizeof(service.used));
 return 0;
}
int sf_nsv_detach(void){return service.volume.mounted?detach_with(detach_volume):0;}
int sf_nsv_detach_dead(unsigned pending_sectors){
 if(pending_sectors)return SF_BUSY;
 if(!service.volume.mounted)return SF_DEVICE_GONE;
 return detach_with(forget_dead_volume);
}
int sf_nsv_find(const char*path){
 if(!service.volume.mounted||!path||path[0]!='/')return SF_INVALID;
 return slot_find(path);
}
long sf_nsv_slot_read(unsigned slot,uint64_t offset,void*out,size_t bytes){
 if(!service.volume.mounted)return SF_DEVICE_GONE;
 if(!slot_ok(slot))return SF_INVALID;
 /* A cached read may never reach the block broker. Check Root admission
  * before exposing any volume bytes, including through an open handle. */
 SfMessage m={0};int64_t r=broker(&m,OP_NS_CB_STORAGE_LIVE);if(r)return(long)r;
 return sf_fs_read(&service.volume,service.paths[slot],offset,out,bytes);
}
int sf_nsv_slot_info(unsigned slot,char*path,size_t capacity,uint64_t*bytes){
 if(!service.volume.mounted)return SF_DEVICE_GONE;
 if(!slot_ok(slot)||!path)return SF_INVALID;
 size_t n=strlen(service.paths[slot]);if(n>=capacity)return SF_NO_SPACE;
 memcpy(path,service.paths[slot],n+1);
 if(bytes){SfFsStat st;int r=sf_fs_stat(&service.volume,service.paths[slot],&st);if(r)return r;*bytes=st.bytes;}
 return 0;
}
