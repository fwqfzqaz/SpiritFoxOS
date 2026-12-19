/* sf-fs：块设备代理 + 通用文件系统卷 + 命名空间。
 *
 * 本进程不包含任何具体磁盘格式的分派逻辑：挂载时由 fs_driver 自动探测，
 * 之后所有文件操作都经过 SfFsVolume 的 vtable。新增格式只影响驱动层。 */
#include "libsf.h"
#include "virtio.h"
#include "fs_driver.h"
#include "fs_layout.h"
#include "namespace_runtime.h"
static uint32_t broker_ep,broker_reply;
static uint64_t capacity,sequence=0x500000000ull;
static int mounted;
/* 顺序读缓存：一次消息向 broker 取多个扇区（SF_BLOCK_RUN_BYTES），
 * 逐扇区的 512 字节回调直接命中缓存，避免每扇区两次 IPC。 */
#define FS_BLOCK_SECTORS (SF_BLOCK_RUN_BYTES/512u)
static uint8_t block_cache[SF_BLOCK_RUN_BYTES];
static uint64_t block_base;
static unsigned block_count;
static void block_invalidate(void){block_count=0;}
static int64_t exchange(void*context,SfMessage*m){
 (void)context;if(!broker_ep||!broker_reply)return SF_DEVICE_GONE;
 int r=sf_send(broker_ep,m);if(r)return r;
 long from=sf_recv(broker_reply,m,sf_deadline(30000));
 if(from>=0&&m->h.cap_count==1)sf_cap_close(m->handle);
 return from;
}
static int broker_call(SfMessage*m){
 if(sequence==UINT64_MAX)return SF_NO_SPACE;
 uint64_t id=++sequence;unsigned opcode=m->h.opcode;m->h.request_id=id;
 int64_t from=exchange(0,m);if(from<0)return(int)from;
 if(from!=1||m->h.flags!=1||m->h.request_id!=id||m->h.opcode!=opcode||
    m->h.size!=40||m->h.protocol_major!=1||m->h.protocol_minor||
    m->h.payload_bytes!=sizeof(*m)-40||m->h.cap_count||m->h.deadline_ns)return SF_STALE_HANDLE;
 if(m->status>0||m->status<SF_VERSION_REJECTED)return SF_BAD_FORMAT;
 return(int)m->status;
}
/* 卷视图：把卷内扇区号换算成整盘扇区号。两个卷共用同一块设备。 */
typedef struct { uint64_t base; } DevView;
static DevView volume1={0},volume2={SF_FS_PERSIST_LBA};
static int sector_read(void*context,uint64_t lba,uint8_t out[512]){
 DevView*view=context;uint64_t abs=view->base+lba;
 if(!capacity||abs>=capacity/512)return SF_INVALID;
 if(block_count&&abs>=block_base&&abs<block_base+block_count){memcpy(out,block_cache+(abs-block_base)*512,512);return 0;}
 uint64_t base=abs/FS_BLOCK_SECTORS*FS_BLOCK_SECTORS,total=capacity/512;
 unsigned want=(unsigned)(total-base);if(want>FS_BLOCK_SECTORS)want=FS_BLOCK_SECTORS;
 SfMessage m;sf_message(&m,OP_FS_BLOCK_READ,0);m.offset=base*512;m.mode=0;m.length=want*512;
 int r=broker_call(&m);if(r)return r;
 if(m.offset!=base*512||m.mode||m.length!=want*512)return SF_BAD_FORMAT;
 memcpy(block_cache,m.data,want*512);block_base=base;block_count=want;
 memcpy(out,block_cache+(abs-base)*512,512);return 0;
}
static int sector_write(void*context,uint64_t lba,const uint8_t in[512]){
 DevView*view=context;uint64_t abs=view->base+lba;
 if(!capacity||abs>=capacity/512)return SF_INVALID;
 block_invalidate();
 for(unsigned half=0;half<512;half+=256){
  SfMessage m;sf_message(&m,OP_FS_BLOCK_WRITE,0);m.offset=abs*512;m.mode=half;m.length=256;
  memcpy(m.data,in+half,256);
  int r=broker_call(&m);if(r)return r;
  if(m.offset!=abs*512||m.mode!=half||m.length)return SF_BAD_FORMAT;
 }return 0;
}
static int sector_flush(void*context){
 (void)context;SfMessage m;sf_message(&m,OP_FS_BLOCK_FLUSH,0);
 int r=broker_call(&m);if(r)return r;
 return (m.offset||m.mode||m.length)?SF_BAD_FORMAT:0;
}
static SfFsDev volume_dev(DevView*view){
 SfFsDev dev;dev.read=sector_read;dev.write=sector_write;dev.flush=sector_flush;
 dev.context=view;dev.sectors=SF_FS_VOLUME_SECTORS;return dev;
}
static int64_t disk_dispatch(SfMessage*m){
 switch(m->h.opcode){
 case OP_FS_ATTACH_SEND:
  if(!m->handle||m->handle>UINT32_MAX||m->h.cap_count!=1||mounted)return SF_BAD_FORMAT;
  if(broker_ep)sf_cap_close(broker_ep);
  broker_ep=(uint32_t)m->handle;capacity=m->offset;block_invalidate();return 0;
 case OP_FS_ATTACH_REPLY:
  if(!m->handle||m->handle>UINT32_MAX||m->h.cap_count!=1||mounted)return SF_BAD_FORMAT;
  if(broker_reply)sf_cap_close(broker_reply);
  broker_reply=(uint32_t)m->handle;return 0;
 case OP_FS_MOUNT:{
  if(mounted)return SF_BUSY;
  if(capacity<SF_FS_DISK_BYTES)return SF_NO_SPACE;
  block_invalidate();
  SfFsDev dev=volume_dev(&volume1);unsigned format=0;
  int r=sf_nsv_mount(&dev,m->handle!=0,&format);if(r)return r;
  mounted=1;m->handle=0;m->mode=format;m->length=0;return 0;}
 case OP_FS_FORMAT:{
  if(mounted)return SF_BUSY;
  if(!capacity||capacity<SF_FS_DISK_BYTES)return SF_NO_SPACE;
  uint8_t head[512];int r=sector_read(&volume1,0,head);if(r)return r;
  for(unsigned i=0;i<sizeof(head);i++)if(head[i])return SF_INVALID;
  SfFsDev dev=volume_dev(&volume1);
  r=sf_nsv_format(&dev);if(r)return r;
  /* 第二个卷在 mkfs 时一并建立，之后由 sf-persist 独占挂载。 */
  SfFsVolume persist;SfFsDev pdev=volume_dev(&volume2);
  static uint8_t format_pool_memory[512];SfFsPool format_pool;
  sf_fs_pool_init(&format_pool,format_pool_memory,sizeof(format_pool_memory));
  r=sf_fs_format(&persist,"fat32",&pdev,&format_pool);if(r)return r;
  sf_fs_unmount(&persist);
  m->handle=0;m->mode=SF_FS_FORMAT_FAT32;m->length=0;return 0;}
 case OP_FS_ENTRY:{
  if(!mounted)return SF_INVALID;
  char path[SF_NS_PATH_MAX];uint64_t bytes=0;
  int r=sf_nsv_slot_info((unsigned)m->offset,path,sizeof(path),&bytes);if(r)return r;
  size_t n=strlen(path);if(n>sizeof(m->data))return SF_BAD_FORMAT;
  memcpy(m->data,path,n);m->length=(uint32_t)n;m->handle=bytes;return 0;}
 case OP_FS_FIND:{
  if(!mounted||!m->length||m->length>sizeof(m->data)||m->data[m->length-1])return SF_INVALID;
  for(unsigned j=0;j+1<m->length;j++)if(!m->data[j])return SF_INVALID;
  int slot=sf_nsv_find((const char*)m->data);if(slot<0)return slot;
  char path[SF_NS_PATH_MAX];uint64_t bytes=0;
  int r=sf_nsv_slot_info((unsigned)slot,path,sizeof(path),&bytes);if(r)return r;
  m->offset=(uint64_t)slot;m->handle=bytes;return 0;}
 case OP_FS_READ:{
  if(!mounted||m->length>sizeof(m->data))return SF_INVALID;
  long n=sf_nsv_slot_read((unsigned)m->mode,m->offset,m->data,m->length);
  if(n<0)return(int)n;
  m->length=(uint32_t)n;return 0;}
 case OP_FS_STOP:
  block_invalidate();
  if(mounted){sf_nsv_detach();mounted=0;}
  return 0;
 }return SF_INVALID;
}
/* 实际接收发送者固定为 PID 1，首条消息也不例外。 */
static int64_t process_request(int64_t from,SfMessage*m){
 int attach=m->h.opcode==OP_FS_ATTACH_SEND||m->h.opcode==OP_FS_ATTACH_REPLY;
 int64_t r;
 if(from!=1)r=SF_DENIED;
 else if(m->h.size!=40||m->h.protocol_major!=1||m->h.protocol_minor||
         m->h.flags!=1||m->h.payload_bytes!=sizeof(*m)-40||m->h.cap_count>(unsigned)attach)r=SF_INVALID;
 else if((m->h.opcode>=OP_NS_INIT&&m->h.opcode<=OP_NS_RENAME)||m->h.opcode==OP_NS_CREATEAT)r=sf_nsv_dispatch(1,m);
 else r=disk_dispatch(m);
 if(m->h.cap_count==1&&(!attach||r))sf_cap_close(m->handle);
 m->status=r;m->h.cap_count=0;m->h.deadline_ns=0;return r;
}
long sf_main(const SfBootArgs*a,size_t size){
 if(!a||size!=sizeof(*a)||a->abi_major!=1||!a->service||!a->manager)return SF_ABI_MISMATCH;
 sf_nsv_init(exchange,0);sf_log("[FS] generic filesystem service in ring 3\n");
 for(;;){
  SfMessage m;long from=sf_recv(a->service,&m,0);if(from<0)return from;
  process_request(from,&m);
  /* 丢失的 mount-close 回调会让 Root 账本变得不确定：在成功回复前退出。 */
  if(sf_nsv_faulted())return SF_DEVICE_GONE;
  long sent=sf_send(a->manager,&m);if(sent<0)return sent;
 }
}
