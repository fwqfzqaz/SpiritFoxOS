/* ext2 卷经由命名空间运行时的目录变更测试：创建、写读、重命名、非空目录
 * 拒绝、跨目录移动、只读拒绝与重挂载可见性。与 test_namespace_fat32 同一
 * 流程，用来验证 VFS v2 抽象在 POSIX 文件系统上不需要格式名分支。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ext2_host.h"
#include "fs_driver.h"
#include "ext2.h"
#include "namespace_runtime.h"
#include "namespace_client.h"
#define SECTORS 32768u /* 16 MiB，与 mkext2.py --size-mib 16 一致 */
static uint8_t store[SECTORS*512];
static uint8_t pool_memory[2][512];
static SfFsPool pools[2];
static SfFsVolume view;
static SfNsClient client;
static int live_status;
static unsigned checks,leases,flushes,fail_flush;
#define CHECK(x) do{checks++;if(!(x)){printf("NS EXT2 FAIL line %d: %s\n",__LINE__,#x);return 1;}}while(0)
static int dev_read(void*c,uint64_t lba,uint8_t out[512]){
 (void)c;if(lba>=SECTORS)return SF_INVALID;memcpy(out,store+lba*512,512);return 0;
}
static int dev_write(void*c,uint64_t lba,const uint8_t in[512]){
 (void)c;if(lba>=SECTORS)return SF_INVALID;memcpy(store+lba*512,in,512);return 0;
}
static int dev_flush(void*c){(void)c;return ++flushes==fail_flush?SF_DEVICE_GONE:0;}
static uint64_t wall=1700000000ull;
static uint64_t test_now(void*c){(void)c;return wall;}
static SfFsDev device(void){SfFsDev d={dev_read,dev_write,dev_flush,0,SECTORS,0,512,test_now};return d;}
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
 char out[16];if(sf_fs_read(&view,path,0,out,bytes)!=(long)bytes)return 0;
 return !memcmp(out,text,bytes);
}
static int mount_rw(int writable){
 unsigned format=0;SfFsDev dev=device();
 return sf_nsv_mount(&dev,writable,&format);
}
#include "ordinary_unmount_regression.h"
static int dump_image(void){
 FILE*f=fopen("build/test-ns-ext2.img","wb");
 if(!f)return 1;
 if(fwrite(store,1,sizeof(store),f)!=sizeof(store)){fclose(f);return 1;}
 fclose(f);return 0;
}
int main(void){
 /* 1. 用构建器生成 16 MiB ext2 镜像并读入内存设备。 */
 int status=system(EXT2_MKFS "--out build/test-ns-ext2.img --size-mib 16 --dir /seed");
 CHECK(status==0);
 FILE*image=fopen("build/test-ns-ext2.img","rb");CHECK(image);
 CHECK(fread(store,1,sizeof(store),image)==sizeof(store));
 fclose(image);

 /* 2. 另开一个卷视图用于直接核对驱动层落盘结果。 */
 SfFsDev dev=device();
 sf_fs_pool_init(&pools[0],pool_memory[0],sizeof(pool_memory[0]));
 CHECK(!sf_fs_mount(&view,0,&dev,0,&pools[0],0)&&view.writable);

 sf_nsv_init(root_reply,0);
 CHECK(!sf_nsc_connect(&client,77,exchange,0,0,SF_NS_B_ALL));
 CHECK(!mount_rw(1));
 CHECK(sf_nsv_find("/absent")==SF_NOT_FOUND);
 CHECK(sf_nsv_find("relative")==SF_INVALID);

 /* 3. 目录与文件创建：POSIX mode 直接写进 inode。 */
 CHECK(!sf_nsc_create(&client,"/disk/docs",NODE_DIR,0,0,0,0755));
 CHECK(!sf_nsc_create(&client,"/disk/docs/note.txt",NODE_FILE,0,0,0,0600));
 SfFsAttr attr;
 CHECK(!sf_fs_getattr(&view,"/docs/note.txt",&attr)&&attr.mode==0600u);
 /* chmod/chown 走命名空间控制通道并真正落到 inode。 */
 CHECK(!sf_nsc_assign(&client,"/disk/docs/note.txt",42,42,0640));
 CHECK(!sf_fs_getattr(&view,"/docs/note.txt",&attr));
 CHECK(attr.mode==0640u&&attr.uid==42&&attr.gid==42);
 int file=sf_nsc_open(&client,42,"/","/disk/docs/note.txt",OPEN_READ|OPEN_WRITE,0,0);
 CHECK(file>0&&sf_nsc_write(&client,42,(uint32_t)file,"hello",5)==5);
 /* 命名空间 stat 经卷 inode 读取时间戳，不再维护第二份。 */
 SfFileStat info;
 CHECK(!sf_nsc_stat(&client,42,(uint32_t)file,&info));
 CHECK(info.atime==wall&&info.mtime==wall&&info.ctime==wall);
 CHECK(!sf_nsc_close(&client,42,(uint32_t)file));
 CHECK(disk_has("/docs/note.txt","hello",5));

 /* 4. 读回、rename 与旧路径失效。 */
 file=sf_nsc_open(&client,42,"/","/disk/docs/note.txt",OPEN_READ,0,0);
 char out[8]={0};
 /* Warm the file, reject both read paths and leave the offset intact. */
 int slot=sf_nsv_find("/docs/note.txt");CHECK(file>0&&slot>=0);
 CHECK(sf_nsc_read(&client,42,(uint32_t)file,out,5,0,1)==5&&!memcmp(out,"hello",5));
 memset(out,0,sizeof(out));live_status=SF_DEVICE_GONE;
 CHECK(sf_nsc_read(&client,42,(uint32_t)file,out,5,0,0)==SF_DEVICE_GONE);
 CHECK(sf_nsv_slot_read((unsigned)slot,0,out,5)==SF_DEVICE_GONE);
 live_status=SF_DRAINING;
 CHECK(sf_nsc_read(&client,42,(uint32_t)file,out,5,0,1)==SF_DRAINING);
 CHECK(!memcmp(out,"\0\0\0\0\0",5)&&!sf_nsv_faulted()&&leases==1);
 live_status=0;
 CHECK(file>0&&sf_nsc_read(&client,42,(uint32_t)file,out,5,0,0)==5&&!memcmp(out,"hello",5));
 CHECK(!sf_nsc_close(&client,42,(uint32_t)file));
 CHECK(!sf_nsc_create(&client,"/disk/docs/sub",NODE_DIR,0,0,0,0755));
 CHECK(!sf_nsc_rename(&client,42,"/disk/docs/note.txt","/disk/docs/renamed.txt",0,0));
 CHECK(sf_nsc_open(&client,42,"/","/disk/docs/note.txt",OPEN_READ,0,0)==SF_NOT_FOUND);
 file=sf_nsc_open(&client,42,"/","/disk/docs/renamed.txt",OPEN_READ,0,0);CHECK(file>0);
 memset(out,0,sizeof(out));
 CHECK(sf_nsc_read(&client,42,(uint32_t)file,out,5,0,0)==5&&!memcmp(out,"hello",5)&&!sf_nsc_close(&client,42,(uint32_t)file));
 CHECK(disk_has("/docs/renamed.txt","hello",5));

 /* 5. 非空目录拒绝删除，目录不能移进自己的子树。 */
 int dir=sf_nsc_open(&client,42,"/","/disk",OPEN_READ|OPEN_WRITE|OPEN_DIRECTORY,0,0);CHECK(dir>0);
 CHECK(sf_nsc_remove(&client,42,(uint32_t)dir,"docs",0,0,1)==SF_BUSY);
 int probe=sf_nsc_open(&client,42,"/","/disk/docs/renamed.txt",OPEN_READ,0,0);CHECK(probe>0);
 CHECK(!sf_nsc_close(&client,42,(uint32_t)probe)&&!sf_nsc_close(&client,42,(uint32_t)dir));
 CHECK(sf_nsc_rename(&client,42,"/disk/docs","/disk/docs/sub/deep",0,0)==SF_INVALID);

 /* 6. 跨目录移动目录，内容随 inode 一起迁移。 */
 CHECK(!sf_nsc_create(&client,"/disk/archive",NODE_DIR,0,0,0,0755));
 CHECK(!sf_nsc_rename(&client,42,"/disk/docs","/disk/archive/docs",0,0));
 CHECK(sf_nsc_open(&client,42,"/","/disk/docs",OPEN_READ,0,0)==SF_NOT_FOUND);
 int moved=sf_nsc_open(&client,42,"/","/disk/archive/docs/renamed.txt",OPEN_READ,0,0);CHECK(moved>0);
 CHECK(!sf_nsc_close(&client,42,(uint32_t)moved));
 CHECK(disk_has("/archive/docs/renamed.txt","hello",5));

 /* 7. 只读挂载拒绝全部命名空间写操作。 */
 CHECK(!test_failed_unmount());
 CHECK(!mount_rw(0));
 CHECK(sf_nsc_create(&client,"/disk/denied",NODE_DIR,0,0,0,0755)==SF_READ_ONLY);
 CHECK(sf_nsc_assign(&client,"/disk/archive/docs/renamed.txt",0,0,0777)==SF_READ_ONLY);
 CHECK(!test_readonly_unmount());

 /* 8. 重挂载后目录树与内容仍在，删除后旧路径立即失效。 */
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

 /* 9. 命名空间驱动的写入也必须通过 e2fsck（无 e2fsprogs 时跳过）。 */
 CHECK(!dump_image());
 if(ext2_have_fsck()){
  CHECK(EXT2_FSCK("-fn build/test-ns-ext2.img")==0);
 }else printf("ns ext2: e2fsck not installed, skipping consistency check\n");
 CHECK(!sf_fs_unmount(&view));
 printf("Namespace ext2 directory tests passed: %u assertions\n",checks);return 0;
}
