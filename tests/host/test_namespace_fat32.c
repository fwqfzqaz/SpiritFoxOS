/* FAT32 卷经由命名空间运行时的目录变更测试：创建、写读、重命名、
 * 非空目录拒绝、跨目录移动与重挂载可见性。全部走生产代码。 */
#include <stdio.h>
#include "fs_driver.h"
#include "fat32.h"
#include "namespace_runtime.h"
#include "namespace_client.h"
#define SECTORS 4096u
static uint8_t store[SECTORS*512];
static uint8_t pool_memory[256];
static SfFsPool pool;
static SfFsVolume volume;
static SfNsClient client;
static int live_status;
static int fail_directory_read;
static unsigned checks,leases,flushes,fail_flush,sector_reads,sector_writes;
#define CHECK(x) do{checks++;if(!(x)){printf("NS FAT32 FAIL line %d: %s\n",__LINE__,#x);return 1;}}while(0)
static int dev_read(void*c,uint64_t lba,uint8_t out[512]){
 (void)c;sector_reads++;if(lba>=SECTORS)return SF_INVALID;
 if(fail_directory_read&&lba){fail_directory_read=0;return SF_DEVICE_GONE;}
 memcpy(out,store+lba*512,512);return 0;
}
static int dev_write(void*c,uint64_t lba,const uint8_t in[512]){
 (void)c;sector_writes++;if(lba>=SECTORS)return SF_INVALID;memcpy(store+lba*512,in,512);return 0;
}
static int dev_flush(void*c){(void)c;return ++flushes==fail_flush?SF_DEVICE_GONE:0;}
static SfFsDev device(void){SfFsDev d={dev_read,dev_write,dev_flush,0,SECTORS,0,512,0};return d;}
static int64_t root_reply(void*context,SfMessage*m){
 (void)context;m->length=0;m->status=0;
 switch(m->h.opcode){
 case OP_NS_CB_STORAGE_LIVE:m->status=live_status;break;
 case OP_NS_CB_MOUNT_OPEN:if(m->handle!=1)m->status=SF_STALE_HANDLE;else leases++;break;
 case OP_NS_CB_MOUNT_CLOSE:if(leases)leases--;break;
 default:m->status=SF_INVALID;break;
 }
 m->h.flags=1;m->h.deadline_ns=0;return 1;
}
static int64_t exchange(void*context,SfMessage*m){
 (void)context;m->h.flags=1;sf_nsv_dispatch(1,m);if(sf_nsv_faulted())return SF_DEVICE_GONE;
 m->h.flags=77;m->h.deadline_ns=0;return 77;
}
static int disk_has(const char*path,const char*text,size_t bytes){
 char out[16];if(sf_fs_read(&volume,path,0,out,bytes)!=(long)bytes)return 0;
 return !memcmp(out,text,bytes);
}
static int mount_rw(int writable){
 unsigned format=0;SfFsDev dev=device();
 return sf_nsv_mount(&dev,writable,&format);
}
#include "ordinary_unmount_regression.h"
#include "dead_unmount_regression.h"
int main(void){
 memset(store,0,sizeof(store));
 sf_fs_pool_init(&pool,pool_memory,sizeof(pool_memory));
 SfFsDev dev=device();
 /* Exercise the same format + seed path as mkfs, then mount from media. */
 CHECK(!sf_nsv_format(&dev));
 unsigned completed_flushes=flushes;
 CHECK(completed_flushes>0);
 CHECK(!sf_fs_mount(&volume,"fat32",&dev,0,&pool,0));
 static const char seed[]="SpiritFoxOS FAT32 volume\n";
 char readback[sizeof(seed)];
 CHECK(sf_fs_read(&volume,"/etc/readme.txt",0,readback,sizeof(readback))==(long)sizeof(seed)-1);
 CHECK(!memcmp(readback,seed,sizeof(seed)-1));
 sf_nsv_init(root_reply,0);
 CHECK(!sf_nsc_connect(&client,77,exchange,0,0,SF_NS_B_ALL));
 /* The boot sector is readable. Fail the first directory access during
  * publication, then prove the failed mount left no visible volume. */
 fail_directory_read=1;
 CHECK(mount_rw(0)==SF_DEVICE_GONE&&!fail_directory_read);
 CHECK(sf_nsv_find("/etc/readme.txt")==SF_INVALID&&!leases&&!sf_nsv_faulted());
 CHECK(!mount_rw(1));
 CHECK(sf_nsv_find("/absent")==SF_NOT_FOUND);
 CHECK(sf_nsv_find("relative")==SF_INVALID);
 CHECK(sf_nsv_find("/etc/readme.txt")>=0);
 CHECK(!sf_nsc_create(&client,"/disk/docs",NODE_DIR,0,0,0,0755));
 CHECK(!sf_nsc_create(&client,"/disk/docs/note.txt",NODE_FILE,0,0,0,0644));
 int file=sf_nsc_open(&client,42,"/","/disk/docs/note.txt",OPEN_READ|OPEN_WRITE,0,0);
 CHECK(file>0&&sf_nsc_write(&client,42,(uint32_t)file,"hello",5)==5&&!sf_nsc_close(&client,42,(uint32_t)file));
 CHECK(disk_has("/docs/note.txt","hello",5));
 file=sf_nsc_open(&client,42,"/","/disk/docs/note.txt",OPEN_READ,0,0);
 char out[8]={0};
 CHECK(file>0&&sf_nsc_read(&client,42,(uint32_t)file,out,5,0,0)==5&&!memcmp(out,"hello",5));
 CHECK(!sf_nsc_close(&client,42,(uint32_t)file));
 CHECK(!sf_nsc_create(&client,"/disk/docs/sub",NODE_DIR,0,0,0,0755));
 CHECK(!sf_nsc_rename(&client,42,"/disk/docs/note.txt","/disk/docs/renamed.txt",0,0));
 CHECK(sf_nsc_open(&client,42,"/","/disk/docs/note.txt",OPEN_READ,0,0)==SF_NOT_FOUND);
 file=sf_nsc_open(&client,42,"/","/disk/docs/renamed.txt",OPEN_READ,0,0);CHECK(file>0);
 memset(out,0,sizeof(out));
 CHECK(sf_nsc_read(&client,42,(uint32_t)file,out,5,0,0)==5&&!memcmp(out,"hello",5)&&!sf_nsc_close(&client,42,(uint32_t)file));
 CHECK(disk_has("/docs/renamed.txt","hello",5));
 int dir=sf_nsc_open(&client,42,"/","/disk",OPEN_READ|OPEN_WRITE|OPEN_DIRECTORY,0,0);CHECK(dir>0);
 CHECK(sf_nsc_remove(&client,42,(uint32_t)dir,"docs",0,0,1)==SF_BUSY);
 int probe=sf_nsc_open(&client,42,"/","/disk/docs/renamed.txt",OPEN_READ,0,0);CHECK(probe>0);
 CHECK(!sf_nsc_close(&client,42,(uint32_t)probe)&&!sf_nsc_close(&client,42,(uint32_t)dir));
 CHECK(sf_nsc_rename(&client,42,"/disk/docs","/disk/docs/sub/deep",0,0)==SF_INVALID);
 CHECK(!sf_nsc_create(&client,"/disk/archive",NODE_DIR,0,0,0,0755));
 CHECK(!sf_nsc_rename(&client,42,"/disk/docs","/disk/archive/docs",0,0));
 CHECK(sf_nsc_open(&client,42,"/","/disk/docs",OPEN_READ,0,0)==SF_NOT_FOUND);
 int moved=sf_nsc_open(&client,42,"/","/disk/archive/docs/renamed.txt",OPEN_READ,0,0);CHECK(moved>0);
 CHECK(!sf_nsc_close(&client,42,(uint32_t)moved));
 CHECK(disk_has("/archive/docs/renamed.txt","hello",5));
 CHECK(!test_failed_unmount());
 CHECK(!test_dead_unmount());
 CHECK(!mount_rw(0));
 file=sf_nsc_open(&client,42,"/","/disk/archive/docs/renamed.txt",OPEN_READ,0,0);
 /* Warm the file, reject both read paths and leave the offset intact. */
 int slot=sf_nsv_find("/archive/docs/renamed.txt");CHECK(file>0&&slot>=0);
 CHECK(sf_nsc_read(&client,42,(uint32_t)file,out,5,0,1)==5&&!memcmp(out,"hello",5));
 memset(out,0,sizeof(out));live_status=SF_DEVICE_GONE;
 CHECK(sf_nsc_read(&client,42,(uint32_t)file,out,5,0,0)==SF_DEVICE_GONE);
 CHECK(sf_nsv_slot_read((unsigned)slot,0,out,5)==SF_DEVICE_GONE);
 live_status=SF_DRAINING;
 CHECK(sf_nsc_read(&client,42,(uint32_t)file,out,5,0,1)==SF_DRAINING);
 CHECK(!memcmp(out,"\0\0\0\0\0",5)&&!sf_nsv_faulted()&&leases==1);
 live_status=0;
 CHECK(sf_nsc_read(&client,42,(uint32_t)file,out,5,0,0)==5&&!memcmp(out,"hello",5));
 CHECK(!sf_nsc_close(&client,42,(uint32_t)file));
 CHECK(sf_nsc_create(&client,"/disk/denied",NODE_DIR,0,0,0,0755)==SF_READ_ONLY);
 CHECK(!test_readonly_unmount());
 /* 重挂载后仍能看到提交的目录树与字节内容。 */
 CHECK(!mount_rw(1));
 file=sf_nsc_open(&client,42,"/","/disk/archive/docs/renamed.txt",OPEN_READ,0,0);CHECK(file>0);
 memset(out,0,sizeof(out));
 CHECK(sf_nsc_read(&client,42,(uint32_t)file,out,5,0,0)==5&&!memcmp(out,"hello",5));
 CHECK(!sf_nsc_close(&client,42,(uint32_t)file));
 dir=sf_nsc_open(&client,42,"/","/disk/archive/docs",OPEN_READ|OPEN_WRITE|OPEN_DIRECTORY,0,0);CHECK(dir>0);
 CHECK(!sf_nsc_remove(&client,42,(uint32_t)dir,"renamed.txt",0,0,0));
 CHECK(sf_nsc_open(&client,42,"/","/disk/archive/docs/renamed.txt",OPEN_READ,0,0)==SF_NOT_FOUND);
 CHECK(!sf_nsc_close(&client,42,(uint32_t)dir));
 sf_nsv_detach();
 CHECK(!sf_fs_unmount(&volume));
 for(fail_flush=1;fail_flush<=completed_flushes;fail_flush++){
  memset(store,0,sizeof(store));flushes=0;
  CHECK(sf_nsv_format(&dev)==SF_DEVICE_GONE);
 }
 printf("Namespace FAT32 directory tests passed: %u assertions\n",checks);return 0;
}
