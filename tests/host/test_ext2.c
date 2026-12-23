/* ext2 只读驱动与镜像构建器的宿主测试（VFS v2 接口）。
 *
 * 覆盖：自动探测与按名挂载、statfs/getattr/stat、目录枚举、直接/一级/二级
 * 间接块读取、越界 EOF、坏 magic 与不兼容特性拒绝、全部写入口只读拒绝。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ext2.h"
#include "fs_driver.h"

#define DISK_BYTES (32u*1024u*1024u)
#define DISK_SECTORS (DISK_BYTES/512u)
#define BIG_BYTES (300u*1024u)
#define HUGE_BYTES (5u*1024u*1024u)

static uint8_t disk[DISK_BYTES];
static uint8_t expected_b[BIG_BYTES];
static uint8_t expected_c[HUGE_BYTES];
static unsigned checks;
static uint8_t pool_memory[8][256];
static SfFsPool pools[8];
static unsigned pool_next;

#define CHECK(c) do{checks++;if(!(c)){fprintf(stderr,"EXT2 FAIL line %d\n",__LINE__);exit(1);}}while(0)

static SfFsPool*new_pool(void){
 SfFsPool*pool=&pools[pool_next];
 sf_fs_pool_init(pool,pool_memory[pool_next],sizeof(pool_memory[0]));
 pool_next++;
 return pool;
}
static int dev_read(void*context,uint64_t lba,uint8_t out[512]){
 (void)context;
 if(lba>=DISK_SECTORS)return SF_INVALID;
 memcpy(out,disk+lba*512,512);
 return 0;
}
static int dev_write(void*context,uint64_t lba,const uint8_t in[512]){
 (void)context;
 if(lba>=DISK_SECTORS)return SF_INVALID;
 memcpy(disk+lba*512,in,512);
 return 0;
}
static int dev_flush(void*context){(void)context;return 0;}

static SfFsDev device(void){
 SfFsDev dev;memset(&dev,0,sizeof(dev));
 dev.read=dev_read;dev.write=dev_write;dev.flush=dev_flush;
 dev.context=0;dev.sectors=DISK_SECTORS;
 return dev;
}
static uint32_t get32(const uint8_t*p){return(uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);}
static void put32(uint8_t*p,uint32_t v){p[0]=(uint8_t)v;p[1]=(uint8_t)(v>>8);p[2]=(uint8_t)(v>>16);p[3]=(uint8_t)(v>>24);}
static void put16(uint8_t*p,uint32_t v){p[0]=(uint8_t)v;p[1]=(uint8_t)(v>>8);}
static void write_fixture(const char*path,const uint8_t*data,size_t bytes){
 FILE*f=fopen(path,"wb");
 if(!f){fprintf(stderr,"cannot write %s\n",path);exit(1);}
 if(fwrite(data,1,bytes,f)!=bytes){fclose(f);fprintf(stderr,"short write %s\n",path);exit(1);}
 fclose(f);
}

int main(void){
 /* 1. 生成夹具与镜像：两个层级的目录、空目录、小文件、跨间接块文件。 */
 const char text[]="ext2 read-only milestone\n";
 for(unsigned i=0;i<BIG_BYTES;i++)expected_b[i]=(uint8_t)(i*31u+7u);
 for(unsigned i=0;i<HUGE_BYTES;i++)expected_c[i]=(uint8_t)(i*17u+3u);
 write_fixture("build/test-ext2-a.txt",(const uint8_t*)text,sizeof(text)-1);
 write_fixture("build/test-ext2-b.bin",expected_b,BIG_BYTES);
 write_fixture("build/test-ext2-c.bin",expected_c,HUGE_BYTES);
 int status=system("python3 tools/package/mkext2.py --out build/test-ext2.img --size-mib 32"
  " --dir /empty"
  " --file /etc/hello.txt=build/test-ext2-a.txt"
  " --file /boot/app.bin=build/test-ext2-b.bin"
  " --file /boot/blob.bin=build/test-ext2-c.bin"
  " --file /docs/readme.txt=build/test-ext2-a.txt");
 CHECK(status==0);
 FILE*image=fopen("build/test-ext2.img","rb");CHECK(image);
 size_t got=fread(disk,1,sizeof(disk),image);fclose(image);
 CHECK(got==sizeof(disk));

 /* 2. 注册表暴露只读 POSIX 驱动。 */
 const SfFsOps*ops=sf_fs_driver_find("ext2");
 CHECK(ops&&ops->id==SF_FS_FORMAT_EXT2);
 CHECK((ops->caps&SF_FS_CAP_READ_ONLY)&&(ops->caps&SF_FS_CAP_POSIX_MODE));

 /* 3. 自动探测与按名挂载都成功；只读驱动不能变成可写。 */
 SfFsDev dev=device();
 unsigned format=0;
 SfFsVolume volume;
 CHECK(!sf_fs_probe(&dev,&format)&&format==SF_FS_FORMAT_EXT2);
 SfFsMountOptions writable={1,0};
 CHECK(!sf_fs_mount(&volume,0,&dev,&writable,new_pool(),&format));
 CHECK(format==SF_FS_FORMAT_EXT2&&volume.mounted&&!volume.writable&&volume.state&&volume.state_bytes);
 /* 没有 format 入口：格式化请求必须明确失败。 */
 CHECK(sf_fs_format(&volume,"ext2",&dev,new_pool())==SF_NOT_FOUND);

 /* 4. statfs 来自块组描述符，块大小 4 KiB。 */
 SfFsStatFs fs;
 CHECK(!sf_fs_statfs(&volume,&fs));
 CHECK(fs.block_bytes==4096u&&fs.total_bytes==DISK_BYTES);
 CHECK(fs.free_bytes>0&&fs.free_bytes<fs.total_bytes);
 CHECK(fs.total_objects>0&&fs.free_objects>0&&fs.free_objects<fs.total_objects);

 /* 5. 目录结构：根 4 个子目录，空目录 links=2。 */
 SfFsStat st;
 SfFsAttr attr;
 CHECK(!sf_fs_stat(&volume,"/",&st)&&st.kind==SF_FS_KIND_DIR&&st.bytes==0);
 CHECK(!sf_fs_getattr(&volume,"/",&attr)&&attr.kind==SF_FS_KIND_DIR&&attr.links==6);
 CHECK(!sf_fs_getattr(&volume,"/etc",&attr)&&attr.kind==SF_FS_KIND_DIR&&attr.links==2);
 CHECK(!sf_fs_getattr(&volume,"/empty",&attr)&&attr.kind==SF_FS_KIND_DIR);
 const char*names[]={"boot","docs","empty","etc"};
 int seen[4]={0,0,0,0};
 char name[SF_FS_NAME_MAX+1];
 unsigned kind=0;
 for(uint64_t i=0;i<8;i++){
  int r=sf_fs_readdir(&volume,"/",i,name,sizeof(name),&kind);
  if(r==SF_NOT_FOUND)break;
  CHECK(!r&&kind==SF_FS_KIND_DIR);
  for(unsigned k=0;k<4;k++)if(!strcmp(name,names[k]))seen[k]=1;
 }
 for(unsigned k=0;k<4;k++)CHECK(seen[k]);
 CHECK(!sf_fs_readdir(&volume,"/etc",0,name,sizeof(name),&kind)&&!strcmp(name,"hello.txt")&&kind==SF_FS_KIND_FILE);
 CHECK(sf_fs_readdir(&volume,"/etc",1,name,sizeof(name),&kind)==SF_NOT_FOUND);
 CHECK(!sf_fs_readdir(&volume,"/docs",0,name,sizeof(name),&kind)&&!strcmp(name,"readme.txt"));

 /* 6. 文件属性：权限位与 uid/gid 来自 inode。 */
 CHECK(!sf_fs_getattr(&volume,"/etc/hello.txt",&attr));
 CHECK(attr.kind==SF_FS_KIND_FILE&&attr.size==sizeof(text)-1&&attr.mode==0644u);
 CHECK(attr.uid==0&&attr.gid==0&&attr.links==1);
 CHECK(attr.flags&SF_FS_ATTR_READ_ONLY);
 CHECK(!sf_fs_stat(&volume,"/etc/hello.txt",&st)&&st.kind==SF_FS_KIND_FILE&&st.bytes==sizeof(text)-1);

 /* 7. 直接块读取、跨块读取与 EOF 语义。 */
 char back[128];
 CHECK(sf_fs_read(&volume,"/etc/hello.txt",0,back,sizeof(back))==(long)sizeof(text)-1);
 CHECK(!memcmp(back,text,sizeof(text)-1));
 CHECK(sf_fs_read(&volume,"/etc/hello.txt",5,back,4)==4&&!memcmp(back,text+5,4));
 CHECK(sf_fs_read(&volume,"/etc/hello.txt",0xFFFFFFFFull,back,4)==0);
 CHECK(sf_fs_read(&volume,"/etc/hello.txt",sizeof(text)-1,back,4)==0);
 CHECK(sf_fs_read(&volume,"/etc/hello.txt",sizeof(text)-5,back,64)==4);

 /* 8. 一级间接块（300 KiB）与二级间接块（5 MiB）。 */
 static uint8_t chunk[4096];
 for(uint64_t at=0;at<BIG_BYTES;at+=4096){
  size_t n=BIG_BYTES-(size_t)at;if(n>sizeof(chunk))n=sizeof(chunk);
  CHECK(sf_fs_read(&volume,"/boot/app.bin",at,chunk,n)==(long)n);
  CHECK(!memcmp(chunk,expected_b+at,n));
 }
 /* 跨块边界：偏移 4095 起 8 字节，必须拼接两块。 */
 CHECK(sf_fs_read(&volume,"/boot/app.bin",4095,chunk,8)==8&&!memcmp(chunk,expected_b+4095,8));
 CHECK(sf_fs_read(&volume,"/boot/blob.bin",0,chunk,4096)==4096&&!memcmp(chunk,expected_c,4096));
 for(uint64_t at[]={1u<<20,(1u<<20)+4095,HUGE_BYTES-4096},*p=at;p<at+3;p++){
  size_t n=HUGE_BYTES-(size_t)*p;if(n>sizeof(chunk))n=sizeof(chunk);
  CHECK(sf_fs_read(&volume,"/boot/blob.bin",*p,chunk,n)==(long)n);
  CHECK(!memcmp(chunk,expected_c+*p,n));
 }
 CHECK(sf_fs_read(&volume,"/boot/blob.bin",HUGE_BYTES,chunk,16)==0);
 CHECK(sf_fs_read(&volume,"/boot/blob.bin",HUGE_BYTES-1,chunk,16)==1);

 /* 9. 错误路径：目录当文件读、相对路径、越界组件。 */
 CHECK(sf_fs_read(&volume,"/etc",0,back,4)==SF_INVALID);
 CHECK(sf_fs_readdir(&volume,"/etc/hello.txt",0,name,sizeof(name),&kind)==SF_INVALID);
 CHECK(sf_fs_stat(&volume,"/etc/missing",&st)==SF_NOT_FOUND);
 CHECK(sf_fs_read(&volume,"/etc/missing",0,back,4)==SF_NOT_FOUND);
 CHECK(sf_fs_stat(&volume,"etc/hello.txt",&st)==SF_INVALID);
 CHECK(sf_fs_stat(&volume,"/etc/../etc/hello.txt",&st)==SF_INVALID);
 CHECK(sf_fs_stat(&volume,"/etc/hello.txt/",&st)==SF_INVALID);
 CHECK(sf_fs_stat(&volume,"/nonexistent/deep/path",&st)==SF_NOT_FOUND);

 /* 10. 所有写入口只读拒绝，不触碰磁盘。 */
 CHECK(sf_fs_write(&volume,"/etc/hello.txt",0,"x",1)==SF_READ_ONLY);
 CHECK(sf_fs_create(&volume,"/new",0)==SF_READ_ONLY);
 CHECK(sf_fs_create(&volume,"/newdir",1)==SF_READ_ONLY);
 CHECK(sf_fs_unlink(&volume,"/etc/hello.txt")==SF_READ_ONLY);
 CHECK(sf_fs_rmdir(&volume,"/empty")==SF_READ_ONLY);
 CHECK(sf_fs_truncate(&volume,"/etc/hello.txt",0)==SF_READ_ONLY);
 CHECK(sf_fs_rename(&volume,"/etc/hello.txt","/etc/x.txt",0)==SF_READ_ONLY);
 CHECK(sf_fs_setattr(&volume,"/etc/hello.txt",&attr)==SF_READ_ONLY);
 CHECK(!sf_fs_fsync(&volume,"/etc/hello.txt"));
 CHECK(sf_fs_fsync(&volume,"/etc/missing")==SF_NOT_FOUND);

 /* 11. 不兼容特性与坏超级块必须被拒绝；改坏后按字节还原。 */
 uint8_t saved[2];
 memcpy(saved,disk+1024+56,2);
 disk[1024+56]=0;disk[1024+57]=0;
 SfFsDev bad=device();
 CHECK(sf_fs_probe(&bad,0)==SF_BAD_FORMAT);
 SfFsVolume reject;
 CHECK(sf_fs_mount(&reject,"ext2",&bad,0,new_pool(),0)==SF_BAD_FORMAT);
 memcpy(disk+1024+56,saved,2);
 SfFsDev probe_dev=device();
 uint32_t incompat=get32(disk+1024+96);
 put32(disk+1024+96,incompat|0x40u); /* extents：只读子集不支持 */
 CHECK(sf_fs_mount(&reject,"ext2",&probe_dev,0,new_pool(),0)==SF_BAD_FORMAT);
 put32(disk+1024+96,incompat);
 put32(disk+1024+92,4u); /* compat journal：未重放前拒绝挂载 */
 CHECK(sf_fs_mount(&reject,"ext2",&probe_dev,0,new_pool(),0)==SF_BAD_FORMAT);
 put32(disk+1024+92,0);
 put16(disk+1024+58,0); /* 未 clean：需要 fsck */
 CHECK(sf_fs_mount(&reject,"ext2",&probe_dev,0,new_pool(),0)==SF_BAD_FORMAT);
 put16(disk+1024+58,1);
 CHECK(!sf_fs_mount(&reject,"ext2",&probe_dev,0,new_pool(),0)&&!reject.writable);
 CHECK(!sf_fs_unmount(&reject));

 /* 12. 按名重挂载仍可读；卸载归还状态池。 */
 SfFsVolume again;
 CHECK(!sf_fs_mount(&again,0,&dev,0,new_pool(),0)&&again.mounted);
 CHECK(sf_fs_read(&again,"/docs/readme.txt",0,back,4)==4&&!memcmp(back,text,4));
 CHECK(!sf_fs_unmount(&again)&&!again.mounted&&!again.state);
 CHECK(!sf_fs_unmount(&volume)&&!volume.mounted&&!volume.state);

 printf("ext2 checks=%d\n",checks);
 return 0;
}
