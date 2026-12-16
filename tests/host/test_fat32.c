/* FAT32 驱动与固定文件存储的宿主测试。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fat32.h"
#include "fs_driver.h"
#include "fat_store.h"

#define DISK_SECTORS (8u*1024u*1024u/512u)
static uint8_t disk[DISK_SECTORS*512];
static int checks;

#define CHECK(c) do{checks++;if(!(c)){fprintf(stderr,"FAIL line %d\n",__LINE__);exit(1);}}while(0)

static int dev_read(void*ctx,uint64_t lba,uint8_t out[512]){
 (void)ctx;
 if(lba>=DISK_SECTORS)return SF_INVALID;
 memcpy(out,disk+lba*512,512);
 return 0;
}
static int dev_write(void*ctx,uint64_t lba,const uint8_t in[512]){
 (void)ctx;
 if(lba>=DISK_SECTORS)return SF_INVALID;
 memcpy(disk+lba*512,in,512);
 return 0;
}
static int dev_flush(void*ctx){(void)ctx;return 0;}

static SfFsDev device(void){
 SfFsDev d;
 d.read=dev_read;d.write=dev_write;d.flush=dev_flush;d.context=0;d.sectors=DISK_SECTORS;
 return d;
}
static int same(const char*a,const char*b){return!strcmp(a,b);}

int main(void){
 SfFsVolume volume;
 memset(disk,0,sizeof(disk));
 SfFsDev dev=device();
 unsigned format=0;
 CHECK(!sf_fs_format(&volume,"fat32",&dev));
 CHECK(volume.mounted&&volume.writable&&format==0);
 SfFsStat st;
 CHECK(!sf_fs_stat(&volume,"/",&st)&&st.kind==SF_FS_KIND_DIR);
 CHECK(!sf_fs_create(&volume,"/etc",1));
 CHECK(!sf_fs_create(&volume,"/modules",1));
 CHECK(!sf_fs_create(&volume,"/etc/readme.txt",0));
 const char text[]="SpiritFoxOS read-only disk mounted through user-space virtio-blk.\n";
 CHECK(sf_fs_write(&volume,"/etc/readme.txt",0,text,sizeof(text)-1)==(long)(sizeof(text)-1));
 char back[128];
 CHECK(sf_fs_read(&volume,"/etc/readme.txt",0,back,sizeof(back))==(long)(sizeof(text)-1));
 CHECK(!memcmp(back,text,sizeof(text)-1));
 /* 长文件名 + 多簇写入。 */
 static uint8_t payload[5000];
 for(unsigned i=0;i<sizeof(payload);i++)payload[i]=(uint8_t)(i*7u+1u);
 CHECK(!sf_fs_create(&volume,"/modules/sf-virtio-blk.sfmod",0));
 CHECK(sf_fs_write(&volume,"/modules/sf-virtio-blk.sfmod",0,payload,sizeof(payload))==(long)sizeof(payload));
 for(unsigned at=0;at<sizeof(payload);at+=777){
  uint8_t chunk[777];unsigned n=(unsigned)sizeof(payload)-at;if(n>sizeof(chunk))n=sizeof(chunk);
  CHECK(sf_fs_read(&volume,"/modules/sf-virtio-blk.sfmod",at,chunk,n)==(long)n);
  CHECK(!memcmp(chunk,payload+at,n));
 }
 /* 目录枚举返回长名。 */
 char name[SF_FS_NAME_MAX+1];unsigned kind=0;int found=0;
 for(unsigned i=0;i<8;i++){
  int r=sf_fs_readdir(&volume,"/modules",i,name,sizeof(name),&kind);
  if(r==SF_NOT_FOUND)break;
  CHECK(!r);
  if(same(name,"sf-virtio-blk.sfmod")){CHECK(kind==SF_FS_KIND_FILE);found=1;}
 }
 CHECK(found);
 /* 覆盖 + 截断 + 扩展补零。 */
 CHECK(!sf_fs_truncate(&volume,"/etc/readme.txt",5));
 CHECK(sf_fs_read(&volume,"/etc/readme.txt",0,back,sizeof(back))==5&&!memcmp(back,"Spiri",5));
 CHECK(!sf_fs_truncate(&volume,"/etc/readme.txt",64));
 CHECK(sf_fs_read(&volume,"/etc/readme.txt",0,back,sizeof(back))==64);
 for(unsigned i=5;i<64;i++)CHECK(back[i]==0);
 /* 重命名。 */
 CHECK(!sf_fs_rename(&volume,"/etc/readme.txt","/etc/NOTES.TXT"));
 CHECK(sf_fs_stat(&volume,"/etc/readme.txt",&st)==SF_NOT_FOUND);
 CHECK(!sf_fs_stat(&volume,"/etc/NOTES.TXT",&st)&&st.kind==SF_FS_KIND_FILE&&st.bytes==64);
 /* 重挂载后仍然可读。 */
 SfFsVolume ro;SfFsDev rdev=device();
 unsigned fmt=0;
 CHECK(!sf_fs_mount(&ro,"fat32",&rdev,0,&fmt)&&fmt==SF_FS_FORMAT_FAT32&&!ro.writable);
 CHECK(sf_fs_write(&ro,"/etc/NOTES.TXT",0,"x",1)==SF_READ_ONLY);
 CHECK(sf_fs_read(&ro,"/modules/sf-virtio-blk.sfmod",0,back,5)==5&&!memcmp(back,payload,5));
 /* 删除。 */
 CHECK(!sf_fs_unlink(&volume,"/modules/sf-virtio-blk.sfmod"));
 CHECK(sf_fs_stat(&volume,"/modules/sf-virtio-blk.sfmod",&st)==SF_NOT_FOUND);
 CHECK(!sf_fs_rmdir(&volume,"/modules"));
 CHECK(sf_fs_rmdir(&volume,"/etc")==SF_BUSY);
 CHECK(!sf_fs_unlink(&volume,"/etc/NOTES.TXT"));
 CHECK(!sf_fs_rmdir(&volume,"/etc"));

 /* 固定文件存储：提交、代次、重挂载校验。 */
 SfFsVolume pv;SfFsDev pdev=device();
 CHECK(!sf_fs_format(&pv,"fat32",&pdev));
 SfFatStore store;
 CHECK(!sf_fat_store_mount(&store,&pv)&&store.ready&&store.generation==1);
 const char*paths[]={"/notes/user","/boot/current"};
 const char*data[]={"durable-note","a"};
 uint32_t lengths[]={12,1};
 CHECK(!sf_fat_store_commit(&store,paths,(const void*const*)data,lengths,2));
 CHECK(store.generation==2);
 char out[64];
 CHECK(sf_fat_store_get(&store,"/notes/user",out,sizeof(out))==12&&!memcmp(out,"durable-note",12));
 CHECK(!sf_fat_store_resize(&store,"/notes/user",4));
 CHECK(sf_fat_store_get(&store,"/notes/user",out,sizeof(out))==4&&!memcmp(out,"dura",4));
 SfFatStore again;
 SfFsVolume pv2;SfFsDev pdev2=device();
 CHECK(!sf_fs_mount(&pv2,0,&pdev2,0,0));
 CHECK(!sf_fat_store_mount(&again,&pv2)&&again.ready&&again.generation==3);
 CHECK(sf_fat_store_get(&again,"/notes/user",out,sizeof(out))==4&&!memcmp(out,"dura",4));
 /* 篡改数据后挂载必须失败。 */
 again.files[0].data[0]='X';
 /* 重新写坏卷上的 /notes/user，再挂载。 */
 uint8_t bad[1]={'X'};
 SfFsVolume pv3;SfFsDev pdev3=device();
 CHECK(!sf_fs_mount(&pv3,0,&pdev3,1,0));
 CHECK(sf_fs_write(&pv3,"/notes/user",0,bad,1)==1);
 SfFatStore broken;SfFsVolume pv4;SfFsDev pdev4=device();
 CHECK(!sf_fs_mount(&pv4,0,&pdev4,0,0));
 CHECK(sf_fat_store_mount(&broken,&pv4)==SF_BAD_FORMAT);
 printf("fat32 checks=%d\n",checks);
 return 0;
}
