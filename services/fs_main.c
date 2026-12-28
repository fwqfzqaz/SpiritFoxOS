/* sf-fs：块设备代理 + 通用文件系统卷 + 命名空间。
 *
 * 本进程不包含任何具体磁盘格式的分派逻辑：挂载时由 fs_driver 自动探测，
 * 之后所有文件操作都经过 SfFsVolume 的 vtable。新增格式只影响驱动层。 */
#include "libsf.h"
#include "virtio.h"
#include "fs_driver.h"
#include "fs_layout.h"
#include "gpt.h"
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
/* 写合并：连续扇区写先进 4 KiB 缓冲，满一块或出现跳变时以
 * OP_FS_BLOCK_WRITE_RUN 一次提交，把每扇区两次半块 IPC 压成一次运行请求。 */
static SfWriteCombine write_combine;
static int write_run(void*context,uint64_t lba,unsigned sectors,const uint8_t*data){
 (void)context;
 SfMessage m;sf_message(&m,OP_FS_BLOCK_WRITE_RUN,0);
 m.offset=lba*512;m.mode=0;m.length=sectors*512;
 memcpy(m.data,data,m.length);
 int r=broker_call(&m);if(r)return r;
 if(m.offset!=lba*512||m.mode||m.length)return SF_BAD_FORMAT;
 block_invalidate();return 0;
}
static int write_flush(void){return sf_wc_flush(&write_combine);}
/* 块设备视图：扇区回调只认整盘 LBA，分区基址由 SfFsDev.base 换算。
 * legacy 镜像没有分区表，两个固定卷仍以 base 表达自己的区域。 */
static int sector_read(void*context,uint64_t lba,uint8_t out[512]){
 (void)context;
 if(!capacity||lba>=capacity/512)return SF_INVALID;
 /* 未刷新的写优先于读：先提交缓冲，避免读到旧块或旧缓存。 */
 int pending=write_flush();if(pending)return pending;
 if(block_count&&lba>=block_base&&lba<block_base+block_count){memcpy(out,block_cache+(lba-block_base)*512,512);return 0;}
 uint64_t base=lba/FS_BLOCK_SECTORS*FS_BLOCK_SECTORS,total=capacity/512;
 uint64_t remaining=total-base;
 unsigned want=remaining<FS_BLOCK_SECTORS?(unsigned)remaining:FS_BLOCK_SECTORS;
 SfMessage m;sf_message(&m,OP_FS_BLOCK_READ,0);m.offset=base*512;m.mode=0;m.length=want*512;
 int r=broker_call(&m);if(r)return r;
 if(m.offset!=base*512||m.mode||m.length!=want*512)return SF_BAD_FORMAT;
 memcpy(block_cache,m.data,want*512);block_base=base;block_count=want;
 memcpy(out,block_cache+(lba-base)*512,512);return 0;
}
static int sector_write(void*context,uint64_t lba,const uint8_t in[512]){
 (void)context;
 if(!capacity||lba>=capacity/512)return SF_INVALID;
 block_invalidate();
 return sf_wc_write(&write_combine,lba,in);
}
static int sector_flush(void*context){
 (void)context;
 int r=write_flush();if(r)return r;
 SfMessage m;sf_message(&m,OP_FS_BLOCK_FLUSH,0);
 r=broker_call(&m);if(r)return r;
 return (m.offset||m.mode||m.length)?SF_BAD_FORMAT:0;
}
/* 墙钟来自 ring 3 时钟服务；服务未就绪或返回 0 时驱动把时间戳留空，
 * 不在文件系统层猜测时间。 */
static uint64_t wall_now(void*context){
 (void)context;
 SfClockTime clock;
 if(sf_sys(SYS_CLOCK_GET,SF_CLOCK_REALTIME,(uint64_t)(uintptr_t)&clock,0))return 0;
 return clock.seconds;
}
static SfFsDev disk_dev(void){
 SfFsDev dev;dev.read=sector_read;dev.write=sector_write;dev.flush=sector_flush;
 dev.context=0;dev.sectors=capacity/512;dev.base=0;dev.logical_bytes=512;
 dev.now=wall_now;return dev;
}
static SfFsDev volume_dev(uint64_t base,uint64_t sectors){
 SfFsDev dev=disk_dev();dev.base=base;dev.sectors=sectors;return dev;
}
/* 有 GPT 时按第一个 FAT32 分区挂载 /disk；legacy 镜像没有 0xEE 保护分区，
 * 沿用固定偏移。GPT 存在但分区不可用时明确失败，不回退到裸盘。 */
static uint64_t system_base,system_sectors=SF_FS_VOLUME_SECTORS;
static int using_gpt;
static int select_volume(void){
 system_base=0;system_sectors=SF_FS_VOLUME_SECTORS;using_gpt=0;
 SfFsDev disk=disk_dev();SfGpt gpt;int r=sf_gpt_parse(&disk,&gpt);
 if(r==SF_NOT_FOUND)return 0;
 if(r)return r;
 uint8_t type[16];r=sf_gpt_guid(SF_GPT_GUID_BASIC_DATA,type);if(r)return r;
 unsigned index=0;r=sf_gpt_find(&gpt,type,0,&index);if(r)return SF_NOT_FOUND;
 const SfPartition*part=sf_gpt_at(&gpt,index);if(!part)return SF_BAD_FORMAT;
 system_base=part->base;system_sectors=part->length;using_gpt=1;
 return 0;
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
  if(!capacity)return SF_NO_SPACE;
  int pending=write_flush();if(pending)return pending;
  block_invalidate();
  int r=select_volume();if(r)return r;
  if(!using_gpt&&capacity<SF_FS_DISK_BYTES)return SF_NO_SPACE;
  SfFsDev dev=volume_dev(system_base,system_sectors);unsigned format=0;
  r=sf_nsv_mount(&dev,m->handle!=0,&format);if(r)return r;
  mounted=1;m->handle=0;m->mode=format;m->length=0;return 0;}
 case OP_FS_FORMAT:{
  if(mounted)return SF_BUSY;
  if(!capacity||capacity<SF_FS_DISK_BYTES)return SF_NO_SPACE;
  uint8_t head[512];int r=sector_read(0,0,head);if(r)return r;
  for(unsigned i=0;i<sizeof(head);i++)if(head[i])return SF_INVALID;
  SfFsDev dev=volume_dev(0,SF_FS_VOLUME_SECTORS);
  r=sf_nsv_format(&dev);if(r)return r;
  /* 第二个卷在 mkfs 时一并建立，之后由 sf-persist 独占挂载。 */
  SfFsVolume persist;SfFsDev pdev=volume_dev(SF_FS_PERSIST_LBA,SF_FS_VOLUME_SECTORS);
  static uint8_t format_pool_memory[512];SfFsPool format_pool;
  sf_fs_pool_init(&format_pool,format_pool_memory,sizeof(format_pool_memory));
  r=sf_fs_format(&persist,"fat32",&pdev,&format_pool);if(r)return r;
  r=sf_fs_unmount(&persist);if(r)return r;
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
  {int pending=write_flush();if(pending)return pending;}
  if(mounted){int r=sf_nsv_detach();if(r)return r;mounted=0;}
  block_invalidate();return 0;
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
 sf_nsv_init(exchange,0);sf_wc_init(&write_combine,0,write_run);
 sf_log("[FS] generic filesystem service in ring 3\n");
 for(;;){
  SfMessage m;long from=sf_recv(a->service,&m,0);if(from<0)return from;
  process_request(from,&m);
  /* 丢失的 mount-close 回调会让 Root 账本变得不确定：在成功回复前退出。 */
  if(sf_nsv_faulted())return SF_DEVICE_GONE;
  long sent=sf_send(a->manager,&m);if(sent<0)return sent;
 }
}
