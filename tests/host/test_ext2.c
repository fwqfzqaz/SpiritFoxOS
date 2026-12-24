/* ext2 驱动与镜像构建器的宿主测试（VFS v2 接口）。
 *
 * 覆盖只读与可写两个里程碑：自动探测/按名挂载、statfs、目录枚举、
 * 直接/一级/二级间接块读取、创建/写入/覆盖/截断/删除、目录与 rename、
 * POSIX 属性、只读挂载拒绝、重启后持久化，以及坏 magic/不兼容特性拒绝。
 * 最后用 e2fsck -fn 校验写后的镜像一致性（系统无 e2fsprogs 时跳过）。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ext2.h"
#include "fs_driver.h"

#define DISK_BYTES (32u*1024u*1024u)
#define DISK_SECTORS (DISK_BYTES/512u)
#define BIG_BYTES (300u*1024u)
#define HUGE_BYTES (5u*1024u*1024u)
#define PAYLOAD_BYTES 9000u

static uint8_t disk[DISK_BYTES];
static uint8_t expected_b[BIG_BYTES];
static uint8_t expected_c[HUGE_BYTES];
static uint8_t payload[PAYLOAD_BYTES];
static unsigned checks,reads;
static uint8_t pool_memory[12][256];
static SfFsPool pools[12];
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
 reads++;memcpy(out,disk+lba*512,512);
 return 0;
}
static int dev_write(void*context,uint64_t lba,const uint8_t in[512]){
 (void)context;
 if(lba>=DISK_SECTORS)return SF_INVALID;
 memcpy(disk+lba*512,in,512);
 return 0;
}
static int dev_flush(void*context){(void)context;return 0;}
/* 可控墙钟：驱动只用它填写时间戳，测试按需推进秒数。 */
static uint64_t wall;
static uint64_t test_now(void*context){(void)context;return wall;}

static SfFsDev device(void){
 SfFsDev dev;memset(&dev,0,sizeof(dev));
 dev.read=dev_read;dev.write=dev_write;dev.flush=dev_flush;
 dev.context=0;dev.sectors=DISK_SECTORS;dev.now=test_now;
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
static void dump_image(void){
 FILE*f=fopen("build/test-ext2.img","wb");CHECK(f);
 CHECK(fwrite(disk,1,sizeof(disk),f)==sizeof(disk));
 fclose(f);
}

int main(void){
 wall=1700000000ull;
 /* 1. 生成夹具与镜像：两个层级的目录、空目录、小文件、跨间接块文件。 */
 const char text[]="ext2 read-only milestone\n";
 for(unsigned i=0;i<BIG_BYTES;i++)expected_b[i]=(uint8_t)(i*31u+7u);
 for(unsigned i=0;i<HUGE_BYTES;i++)expected_c[i]=(uint8_t)(i*17u+3u);
 for(unsigned i=0;i<PAYLOAD_BYTES;i++)payload[i]=(uint8_t)(i*7u+11u);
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

 /* 2. 注册表暴露可写 POSIX 驱动。 */
 const SfFsOps*ops=sf_fs_driver_find("ext2");
 CHECK(ops&&ops->id==SF_FS_FORMAT_EXT2);
 CHECK((ops->caps&SF_FS_CAP_POSIX_MODE)&&(ops->caps&SF_FS_CAP_HARDLINK)&&!(ops->caps&SF_FS_CAP_READ_ONLY));

 /* 3. 自动探测与按名挂载都成功，dev 可写时卷可写。 */
 SfFsDev dev=device();
 unsigned format=0;
 SfFsVolume volume;
 CHECK(!sf_fs_probe(&dev,&format)&&format==SF_FS_FORMAT_EXT2);
 CHECK(!sf_fs_mount(&volume,0,&dev,0,new_pool(),&format));
 CHECK(format==SF_FS_FORMAT_EXT2&&volume.mounted&&volume.writable&&volume.state&&volume.state_bytes);
 /* 没有 format 入口：格式化仍然拒绝。 */
 CHECK(sf_fs_format(&volume,"ext2",&dev,new_pool())==SF_NOT_FOUND);

 /* 4. statfs 与目录结构。 */
 SfFsStatFs fs,base;
 CHECK(!sf_fs_statfs(&volume,&fs));
 CHECK(fs.block_bytes==4096u&&fs.total_bytes==DISK_BYTES);
 CHECK(fs.free_bytes>0&&fs.free_bytes<fs.total_bytes);
 CHECK(fs.total_objects>0&&fs.free_objects>0&&fs.free_objects<fs.total_objects);
 base=fs;
 SfFsStat st;
 SfFsAttr attr;
 CHECK(!sf_fs_stat(&volume,"/",&st)&&st.kind==SF_FS_KIND_DIR&&st.bytes==0);
 CHECK(!sf_fs_getattr(&volume,"/",&attr)&&attr.kind==SF_FS_KIND_DIR&&attr.links==6);
 CHECK(!sf_fs_getattr(&volume,"/etc",&attr)&&attr.kind==SF_FS_KIND_DIR&&attr.links==2);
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

 /* 5. 只读读取基线：属性、直接块、跨块、EOF。 */
 CHECK(!sf_fs_getattr(&volume,"/etc/hello.txt",&attr));
 CHECK(attr.kind==SF_FS_KIND_FILE&&attr.size==sizeof(text)-1&&attr.mode==0644u);
 CHECK(attr.uid==0&&attr.gid==0&&attr.links==1);
 CHECK(!(attr.flags&SF_FS_ATTR_READ_ONLY));
 char back[128];
 CHECK(sf_fs_read(&volume,"/etc/hello.txt",0,back,sizeof(back))==(long)sizeof(text)-1);
 CHECK(!memcmp(back,text,sizeof(text)-1));
 CHECK(sf_fs_read(&volume,"/etc/hello.txt",0xFFFFFFFFull,back,4)==0);
 CHECK(sf_fs_read(&volume,"/etc/hello.txt",sizeof(text)-1,back,4)==0);
 CHECK(sf_fs_read(&volume,"/etc/hello.txt",sizeof(text)-5,back,64)==4);
 CHECK(sf_fs_read(&volume,"/etc",0,back,4)==SF_INVALID);
 CHECK(sf_fs_readdir(&volume,"/etc/hello.txt",0,name,sizeof(name),&kind)==SF_INVALID);
 CHECK(sf_fs_stat(&volume,"/etc/missing",&st)==SF_NOT_FOUND);
 CHECK(sf_fs_stat(&volume,"etc/hello.txt",&st)==SF_INVALID);
 CHECK(sf_fs_stat(&volume,"/etc/../etc/hello.txt",&st)==SF_INVALID);
 CHECK(sf_fs_stat(&volume,"/etc/hello.txt/",&st)==SF_INVALID);
 CHECK(sf_fs_stat(&volume,"/nonexistent/deep/path",&st)==SF_NOT_FOUND);

 /* 6. 一级/二级间接块读取。 */
 static uint8_t chunk[4096];
 for(uint64_t at=0;at<BIG_BYTES;at+=4096){
  size_t n=BIG_BYTES-(size_t)at;if(n>sizeof(chunk))n=sizeof(chunk);
  CHECK(sf_fs_read(&volume,"/boot/app.bin",at,chunk,n)==(long)n);
  CHECK(!memcmp(chunk,expected_b+at,n));
 }
 CHECK(sf_fs_read(&volume,"/boot/app.bin",4095,chunk,8)==8&&!memcmp(chunk,expected_b+4095,8));
 for(uint64_t at[]={1u<<20,(1u<<20)+4095,HUGE_BYTES-4096},*p=at;p<at+3;p++){
  size_t n=HUGE_BYTES-(size_t)*p;if(n>sizeof(chunk))n=sizeof(chunk);
  CHECK(sf_fs_read(&volume,"/boot/blob.bin",*p,chunk,n)==(long)n);
  CHECK(!memcmp(chunk,expected_c+*p,n));
 }
 CHECK(sf_fs_read(&volume,"/boot/blob.bin",HUGE_BYTES,chunk,16)==0);

 /* 7. 创建与写入：覆盖、空洞、跨块拼接、截断。 */
 CHECK(!sf_fs_create(&volume,"/etc/new.txt",0));
 CHECK(sf_fs_create(&volume,"/etc/new.txt",0)==SF_BUSY);
 CHECK(!sf_fs_getattr(&volume,"/etc/new.txt",&attr));
 CHECK(attr.atime==1700000000ull&&attr.mtime==1700000000ull&&attr.ctime==1700000000ull);
 wall+=60;
 CHECK(sf_fs_write(&volume,"/etc/new.txt",0,"hello ext2 rw",13)==13);
 CHECK(!sf_fs_getattr(&volume,"/etc/new.txt",&attr));
 CHECK(attr.mtime==wall&&attr.ctime==wall&&attr.atime==1700000000ull);
 CHECK(sf_fs_read(&volume,"/etc/new.txt",0,back,13)==13&&!memcmp(back,"hello ext2 rw",13));
 CHECK(sf_fs_write(&volume,"/etc/new.txt",6,"EXT2",4)==4);
 CHECK(sf_fs_read(&volume,"/etc/new.txt",0,back,16)==13&&!memcmp(back,"hello EXT2 rw",13));
 CHECK(sf_fs_write(&volume,"/etc/new.txt",32,"tail",4)==4);
 CHECK(!sf_fs_stat(&volume,"/etc/new.txt",&st)&&st.bytes==36);
 CHECK(sf_fs_read(&volume,"/etc/new.txt",13,back,10)==10);
 for(unsigned i=0;i<10;i++)CHECK(back[i]==0);
 CHECK(sf_fs_truncate(&volume,"/etc/new.txt",8)==0);
 CHECK(!sf_fs_stat(&volume,"/etc/new.txt",&st)&&st.bytes==8);
 CHECK(sf_fs_read(&volume,"/etc/new.txt",0,back,8)==8&&!memcmp(back,"hello EX",8));
 CHECK(sf_fs_read(&volume,"/etc/new.txt",8,back,4)==0);
 CHECK(sf_fs_truncate(&volume,"/etc/new.txt",8192)==0);
 CHECK(!sf_fs_stat(&volume,"/etc/new.txt",&st)&&st.bytes==8192);
 CHECK(sf_fs_read(&volume,"/etc/new.txt",8000,back,8)==8);
 for(unsigned i=0;i<8;i++)CHECK(back[i]==0);
 CHECK(sf_fs_truncate(&volume,"/etc/new.txt",20)==0);
 CHECK(!sf_fs_fsync(&volume,"/etc/new.txt"));
 CHECK(sf_fs_fsync(&volume,"/etc/missing")==SF_NOT_FOUND);

 CHECK(!sf_fs_create(&volume,"/boot/payload.bin",0));
 CHECK(sf_fs_write(&volume,"/boot/payload.bin",0,payload,PAYLOAD_BYTES)==(long)PAYLOAD_BYTES);
 CHECK(sf_fs_read(&volume,"/boot/payload.bin",0,chunk,4096)==4096&&!memcmp(chunk,payload,4096));
 CHECK(!sf_fs_stat(&volume,"/boot/payload.bin",&st)&&st.bytes==PAYLOAD_BYTES);
 uint8_t cross[20];memset(cross,0x5A,sizeof(cross));
 CHECK(sf_fs_write(&volume,"/boot/payload.bin",4090,cross,sizeof(cross))==(long)sizeof(cross));
 CHECK(sf_fs_read(&volume,"/boot/payload.bin",4080,chunk,32)==32);
 CHECK(!memcmp(chunk,payload+4080,10)&&!memcmp(chunk+10,cross,sizeof(cross)));
 CHECK(sf_fs_truncate(&volume,"/boot/payload.bin",5000)==0);
 CHECK(!sf_fs_stat(&volume,"/boot/payload.bin",&st)&&st.bytes==5000);
 CHECK(sf_fs_read(&volume,"/boot/payload.bin",4999,chunk,2)==1&&chunk[0]==payload[4999]);
 CHECK(sf_fs_read(&volume,"/boot/payload.bin",5000,chunk,2)==0);
 uint8_t tail[16];memset(tail,0x33,sizeof(tail));
 CHECK(sf_fs_write(&volume,"/boot/payload.bin",200000,tail,sizeof(tail))==(long)sizeof(tail));
 CHECK(!sf_fs_stat(&volume,"/boot/payload.bin",&st)&&st.bytes==200016);
 CHECK(sf_fs_read(&volume,"/boot/payload.bin",199990,chunk,26)==26);
 for(unsigned i=0;i<10;i++)CHECK(chunk[i]==0);
 for(unsigned i=0;i<16;i++)CHECK(chunk[10+i]==0x33);
 SfFsStatFs before_cut;
 CHECK(!sf_fs_statfs(&volume,&before_cut));
 CHECK(sf_fs_truncate(&volume,"/boot/payload.bin",0)==0);
 CHECK(!sf_fs_stat(&volume,"/boot/payload.bin",&st)&&st.bytes==0);
 SfFsStatFs after_cut;
 CHECK(!sf_fs_statfs(&volume,&after_cut));
 CHECK(after_cut.free_bytes>before_cut.free_bytes);
 CHECK(sf_fs_unlink(&volume,"/boot/payload.bin")==0);
 CHECK(sf_fs_stat(&volume,"/boot/payload.bin",&st)==SF_NOT_FOUND);

 /* 8. 目录创建/删除与链接计数。 */
 CHECK(!sf_fs_create(&volume,"/work",1));
 CHECK(!sf_fs_getattr(&volume,"/work",&attr)&&attr.kind==SF_FS_KIND_DIR&&attr.links==2);
 CHECK(!sf_fs_getattr(&volume,"/",&attr)&&attr.links==7);
 CHECK(!sf_fs_create(&volume,"/work/x.txt",0));
 CHECK(sf_fs_write(&volume,"/work/x.txt",0,"x",1)==1);
 CHECK(sf_fs_rmdir(&volume,"/work")==SF_BUSY);
 CHECK(!sf_fs_unlink(&volume,"/work/x.txt"));
 CHECK(sf_fs_unlink(&volume,"/work/x.txt")==SF_NOT_FOUND);
 CHECK(!sf_fs_rmdir(&volume,"/work"));
 CHECK(sf_fs_stat(&volume,"/work",&st)==SF_NOT_FOUND);
 CHECK(!sf_fs_getattr(&volume,"/",&attr)&&attr.links==6);
 CHECK(sf_fs_unlink(&volume,"/etc")==SF_INVALID);
 CHECK(sf_fs_rmdir(&volume,"/etc")==SF_BUSY);
 CHECK(sf_fs_rmdir(&volume,"/")==SF_BUSY);

 /* 9. rename：同目录改名、覆盖目标、跨父目录移动目录。 */
 CHECK(!sf_fs_create(&volume,"/etc/ren.txt",0));
 CHECK(sf_fs_write(&volume,"/etc/ren.txt",0,"abc",3)==3);
 CHECK(!sf_fs_rename(&volume,"/etc/ren.txt","/etc/ren2.txt",0));
 CHECK(sf_fs_stat(&volume,"/etc/ren.txt",&st)==SF_NOT_FOUND);
 CHECK(sf_fs_read(&volume,"/etc/ren2.txt",0,back,4)==3&&!memcmp(back,"abc",3));
 CHECK(!sf_fs_create(&volume,"/etc/target.txt",0));
 CHECK(sf_fs_write(&volume,"/etc/target.txt",0,"target",6)==6);
 CHECK(!sf_fs_rename(&volume,"/etc/ren2.txt","/etc/target.txt",0));
 CHECK(sf_fs_read(&volume,"/etc/target.txt",0,back,8)==3&&!memcmp(back,"abc",3));
 CHECK(sf_fs_rename(&volume,"/etc/target.txt","/etc/target.txt",0)==0);
 /* NOREPLACE 明确拒绝已存在的目标；EXCHANGE 仍不支持。 */
 CHECK(sf_fs_rename(&volume,"/etc/target.txt","/etc/y.txt",SF_FS_RENAME_EXCHANGE)==SF_INVALID);
 CHECK(!sf_fs_create(&volume,"/etc/block.txt",0));
 CHECK(sf_fs_write(&volume,"/etc/block.txt",0,"keep",4)==4);
 CHECK(sf_fs_rename(&volume,"/etc/target.txt","/etc/block.txt",SF_FS_RENAME_NOREPLACE)==SF_BUSY);
 CHECK(sf_fs_read(&volume,"/etc/block.txt",0,back,4)==4&&!memcmp(back,"keep",4));
 CHECK(!sf_fs_unlink(&volume,"/etc/block.txt"));
 CHECK(!sf_fs_create(&volume,"/movedir",1));
 CHECK(!sf_fs_create(&volume,"/movedir/in.txt",0));
 CHECK(sf_fs_write(&volume,"/movedir/in.txt",0,"mv",2)==2);
 CHECK(!sf_fs_rename(&volume,"/movedir","/docs/movedir",0));
 CHECK(sf_fs_stat(&volume,"/movedir",&st)==SF_NOT_FOUND);
 CHECK(sf_fs_read(&volume,"/docs/movedir/in.txt",0,back,4)==2&&!memcmp(back,"mv",2));
 CHECK(!sf_fs_getattr(&volume,"/docs/movedir",&attr)&&attr.links==2);
 CHECK(sf_fs_rename(&volume,"/docs/movedir","/docs/movedir/sub",0)==SF_INVALID);
 CHECK(sf_fs_rmdir(&volume,"/docs/movedir")==SF_BUSY);
 CHECK(!sf_fs_unlink(&volume,"/docs/movedir/in.txt"));
 CHECK(!sf_fs_rmdir(&volume,"/docs/movedir"));
 CHECK(sf_fs_stat(&volume,"/docs/movedir",&st)==SF_NOT_FOUND);

 /* 10. POSIX 属性：mode/uid/gid 都按给定值覆盖。 */
 CHECK(!sf_fs_create(&volume,"/etc/mode.txt",0));
 SfFsAttr change;
 memset(&change,0,sizeof(change));
 change.mode=0600;change.uid=7;change.gid=5;
 wall+=60;
 CHECK(!sf_fs_setattr(&volume,"/etc/mode.txt",&change));
 CHECK(!sf_fs_getattr(&volume,"/etc/mode.txt",&attr));
 CHECK(attr.mode==0600u&&attr.uid==7&&attr.gid==5&&attr.ctime==wall);
 /* relatime：不足一天不更新时间，跨过一天后读取刷新 atime。 */
 uint64_t atime_before=attr.atime;
 wall+=3600;
 CHECK(sf_fs_read(&volume,"/etc/mode.txt",0,back,1)==0);
 CHECK(!sf_fs_getattr(&volume,"/etc/mode.txt",&attr)&&attr.atime==atime_before);
 wall+=86400;
 CHECK(!sf_fs_create(&volume,"/etc/hit.txt",0));
 CHECK(sf_fs_write(&volume,"/etc/hit.txt",0,"h",1)==1);
 CHECK(sf_fs_read(&volume,"/etc/hit.txt",0,back,1)==1);
 CHECK(!sf_fs_getattr(&volume,"/etc/hit.txt",&attr)&&attr.atime==wall);
 CHECK(!sf_fs_unlink(&volume,"/etc/hit.txt"));
 change.mode=0640;change.uid=0;change.gid=0;
 CHECK(!sf_fs_setattr(&volume,"/etc/mode.txt",&change));
 CHECK(!sf_fs_getattr(&volume,"/etc/mode.txt",&attr));
 CHECK(attr.mode==0640u&&attr.uid==0&&attr.gid==0);
 CHECK(!sf_fs_unlink(&volume,"/etc/mode.txt"));
 CHECK(!sf_fs_unlink(&volume,"/etc/target.txt"));

 /* 10b. 硬链接：两个名字共享 inode，最后一个名字消失才回收数据。 */
 CHECK(!sf_fs_create(&volume,"/etc/hl.txt",0));
 CHECK(sf_fs_write(&volume,"/etc/hl.txt",0,"hard",4)==4);
 CHECK(!sf_fs_link(&volume,"/etc/hl.txt","/boot/hl2.txt"));
 CHECK(!sf_fs_getattr(&volume,"/etc/hl.txt",&attr)&&attr.links==2);
 CHECK(!sf_fs_getattr(&volume,"/boot/hl2.txt",&attr)&&attr.links==2);
 CHECK(sf_fs_read(&volume,"/boot/hl2.txt",0,back,4)==4&&!memcmp(back,"hard",4));
 CHECK(sf_fs_link(&volume,"/etc/hl.txt","/boot/hl2.txt")==SF_BUSY);
 CHECK(!sf_fs_create(&volume,"/etc/dirhl",1));
 CHECK(sf_fs_link(&volume,"/etc/dirhl","/etc/dirhl2")==SF_INVALID);
 CHECK(!sf_fs_rmdir(&volume,"/etc/dirhl"));
 CHECK(!sf_fs_unlink(&volume,"/etc/hl.txt"));
 CHECK(!sf_fs_getattr(&volume,"/boot/hl2.txt",&attr)&&attr.links==1);
 CHECK(sf_fs_read(&volume,"/boot/hl2.txt",0,back,4)==4&&!memcmp(back,"hard",4));
 CHECK(sf_fs_stat(&volume,"/etc/hl.txt",&st)==SF_NOT_FOUND);
 /* rename 覆盖仍有其它链的名字：旧名字消失，数据由剩余链接继续持有。 */
 CHECK(!sf_fs_create(&volume,"/etc/v1.txt",0));
 CHECK(sf_fs_write(&volume,"/etc/v1.txt",0,"victim",6)==6);
 CHECK(!sf_fs_link(&volume,"/etc/v1.txt","/etc/v2.txt"));
 CHECK(!sf_fs_create(&volume,"/etc/repl.txt",0));
 CHECK(sf_fs_write(&volume,"/etc/repl.txt",0,"repl",4)==4);
 CHECK(!sf_fs_rename(&volume,"/etc/repl.txt","/etc/v1.txt",0));
 CHECK(sf_fs_read(&volume,"/etc/v1.txt",0,back,4)==4&&!memcmp(back,"repl",4));
 CHECK(sf_fs_read(&volume,"/etc/v2.txt",0,back,6)==6&&!memcmp(back,"victim",6));
 CHECK(!sf_fs_getattr(&volume,"/etc/v2.txt",&attr)&&attr.links==1);
 CHECK(!sf_fs_unlink(&volume,"/etc/v1.txt"));
 CHECK(!sf_fs_unlink(&volume,"/etc/v2.txt"));
 CHECK(!sf_fs_unlink(&volume,"/boot/hl2.txt"));
 /* 留一个跨目录硬链给重挂载与 e2fsck 验证 nlink 落盘。 */
 CHECK(!sf_fs_link(&volume,"/etc/new.txt","/docs/newlink.txt"));

 /* 10b-2. 符号链接：fast/slow 两种落盘、相对/绝对目标、目录目标、悬空与环。 */
 CHECK(ops->caps&SF_FS_CAP_SYMLINK);
 char lbuf[300];
 CHECK(!sf_fs_symlink(&volume,"/etc/hello.txt","/etc/fastlink"));
 memset(lbuf,0,sizeof(lbuf));
 CHECK(sf_fs_readlink(&volume,"/etc/fastlink",lbuf,sizeof(lbuf))==14);
 CHECK(!memcmp(lbuf,"/etc/hello.txt",14));
 CHECK(sf_fs_read(&volume,"/etc/fastlink",0,back,sizeof(back))==(long)sizeof(text)-1);
 CHECK(!memcmp(back,text,sizeof(text)-1));
 CHECK(!sf_fs_getattr(&volume,"/etc/fastlink",&attr));
 CHECK(attr.kind==SF_FS_KIND_FILE&&attr.size==sizeof(text)-1);
 /* 相对目标以链接所在目录为基准。 */
 CHECK(!sf_fs_symlink(&volume,"readme.txt","/docs/rel"));
 memset(lbuf,0,sizeof(lbuf));
 CHECK(sf_fs_readlink(&volume,"/docs/rel",lbuf,sizeof(lbuf))==10&&!memcmp(lbuf,"readme.txt",10));
 CHECK(sf_fs_read(&volume,"/docs/rel",0,back,4)==4&&!memcmp(back,text,4));
 /* 目录目标可直接参与路径解析。 */
 CHECK(!sf_fs_symlink(&volume,"/docs","/dirlink"));
 CHECK(!sf_fs_readdir(&volume,"/dirlink",0,name,sizeof(name),&kind)&&!strcmp(name,"readme.txt"));
 CHECK(sf_fs_read(&volume,"/dirlink/readme.txt",0,back,4)==4&&!memcmp(back,text,4));
 /* 悬空链接：readlink 可见，stat/read 按不存在处理。 */
 CHECK(!sf_fs_symlink(&volume,"/missing/target","/etc/dead"));
 memset(lbuf,0,sizeof(lbuf));
 CHECK(sf_fs_readlink(&volume,"/etc/dead",lbuf,sizeof(lbuf))==(long)sizeof("/missing/target")-1&&!memcmp(lbuf,"/missing/target",sizeof("/missing/target")-1));
 CHECK(sf_fs_stat(&volume,"/etc/dead",&st)==SF_NOT_FOUND);
 CHECK(sf_fs_read(&volume,"/etc/dead",0,back,4)==SF_NOT_FOUND);
 /* 目标超过 60 字节走 slow symlink；readlink 缓冲区不足时截断。 */
 char deep[80];
 memcpy(deep,"/etc/",5);
 for(unsigned i=5;i<75;i++)deep[i]=(char)('a'+(i%26));
 deep[75]=0;
 CHECK(!sf_fs_create(&volume,deep,0));
 CHECK(sf_fs_write(&volume,deep,0,"slow",4)==4);
 CHECK(!sf_fs_symlink(&volume,deep,"/etc/slowlink"));
 memset(lbuf,0,sizeof(lbuf));
 CHECK(sf_fs_readlink(&volume,"/etc/slowlink",lbuf,sizeof(lbuf))==75&&!memcmp(lbuf,deep,75));
 CHECK(sf_fs_read(&volume,"/etc/slowlink",0,back,4)==4&&!memcmp(back,"slow",4));
 memset(lbuf,'X',sizeof(lbuf));
 CHECK(sf_fs_readlink(&volume,"/etc/slowlink",lbuf,8)==8&&!memcmp(lbuf,deep,8));
 /* 创建与 readlink 的错误路径。 */
 CHECK(sf_fs_symlink(&volume,"x","/etc/fastlink")==SF_BUSY);
 CHECK(sf_fs_symlink(&volume,"","/etc/empty")==SF_INVALID);
 CHECK(sf_fs_symlink(&volume,"bad\x01target","/etc/ctl")==SF_INVALID);
 CHECK(sf_fs_readlink(&volume,"/etc/hello.txt",lbuf,sizeof(lbuf))==SF_INVALID);
 /* 环：解析在层数上限处拒绝，readlink 仍能看到原始目标。 */
 CHECK(!sf_fs_symlink(&volume,"/etc/bloop","/etc/aloop"));
 CHECK(!sf_fs_symlink(&volume,"/etc/aloop","/etc/bloop"));
 CHECK(sf_fs_stat(&volume,"/etc/aloop",&st)==SF_INVALID);
 memset(lbuf,0,sizeof(lbuf));
 CHECK(sf_fs_readlink(&volume,"/etc/aloop",lbuf,sizeof(lbuf))==10&&!memcmp(lbuf,"/etc/bloop",10));
 /* 删除链接只移除名字，目标数据仍由原名持有。 */
 CHECK(!sf_fs_unlink(&volume,"/etc/dead"));
 CHECK(!sf_fs_unlink(&volume,"/dirlink"));
 /* rename 作用于链接自身，不跟随（nofollow）。 */
 CHECK(!sf_fs_rename(&volume,"/docs/rel","/docs/rel2",0));
 CHECK(sf_fs_readlink(&volume,"/docs/rel2",lbuf,sizeof(lbuf))==10&&!memcmp(lbuf,"readme.txt",10));
 /* 清理瞬态链接，只保留 fastlink/slowlink 供重挂载与 e2fsck 验证。 */
 CHECK(!sf_fs_unlink(&volume,"/docs/rel2"));
 CHECK(!sf_fs_unlink(&volume,"/etc/aloop"));
 CHECK(!sf_fs_unlink(&volume,"/etc/bloop"));

 /* 10c. 稀疏与大文件：5 GiB 偏移落到三级间接块，空洞读取补零，清空走指针树。 */
 CHECK(ops->caps&SF_FS_CAP_SPARSE);
 const uint64_t far=5ull*1024ull*1024ull*1024ull+12345ull;
 SfFsStatFs sparse_before;
 CHECK(!sf_fs_statfs(&volume,&sparse_before));
 CHECK(!sf_fs_create(&volume,"/boot/sparse.bin",0));
 CHECK(sf_fs_write(&volume,"/boot/sparse.bin",far,"Z",1)==1);
 CHECK(!sf_fs_stat(&volume,"/boot/sparse.bin",&st)&&st.bytes==far+1);
 SfFsStatFs sparse_after;
 CHECK(!sf_fs_statfs(&volume,&sparse_after));
 CHECK(sparse_before.free_bytes-sparse_after.free_bytes==4u*4096u);
 CHECK(sf_fs_read(&volume,"/boot/sparse.bin",far,back,1)==1&&back[0]=='Z');
 CHECK(sf_fs_read(&volume,"/boot/sparse.bin",3ull*1024ull*1024ull*1024ull,back,16)==16);
 for(unsigned i=0;i<16;i++)CHECK(back[i]==0);
 CHECK(sf_fs_read(&volume,"/boot/sparse.bin",far+1,back,4)==0);
 CHECK(!sf_fs_truncate(&volume,"/boot/sparse.bin",0));
 CHECK(!sf_fs_stat(&volume,"/boot/sparse.bin",&st)&&st.bytes==0);
 SfFsStatFs cleared;
 CHECK(!sf_fs_statfs(&volume,&cleared)&&cleared.free_bytes==sparse_before.free_bytes);
 /* 重新写入后保留到主 e2fsck，验证三级间接 inode 本身的一致性。 */
 CHECK(sf_fs_write(&volume,"/boot/sparse.bin",far,"Z",1)==1);
 CHECK(!sf_fs_stat(&volume,"/boot/sparse.bin",&st)&&st.bytes==far+1);

 /* 10d. 部分截断按指针树裁剪：保留直接/单级间接与双级间接的前半段，
  * 整棵释放双级后半段与三级子树，不再按文件大小逐块扫描。 */
 SfFsStatFs cut_base;
 CHECK(!sf_fs_statfs(&volume,&cut_base));
 CHECK(!sf_fs_create(&volume,"/boot/cut.bin",0));
 CHECK(sf_fs_write(&volume,"/boot/cut.bin",0,"A",1)==1);
 CHECK(sf_fs_write(&volume,"/boot/cut.bin",100ull*4096ull,"B",1)==1);
 CHECK(sf_fs_write(&volume,"/boot/cut.bin",1036ull*4096ull,"C",1)==1);
 CHECK(sf_fs_write(&volume,"/boot/cut.bin",1636ull*4096ull,"E",1)==1);
 CHECK(sf_fs_write(&volume,"/boot/cut.bin",far,"D",1)==1);
 SfFsStatFs cut_before;
 CHECK(!sf_fs_statfs(&volume,&cut_before));
 reads=0;
 CHECK(!sf_fs_truncate(&volume,"/boot/cut.bin",1200ull*4096ull));
 /* 旧实现会从 1200 扫到 5 GiB 的块索引；新实现只沿已分配子树下降。 */
 CHECK(reads<200);
 CHECK(!sf_fs_stat(&volume,"/boot/cut.bin",&st)&&st.bytes==1200ull*4096ull);
 SfFsStatFs cut_after;
 CHECK(!sf_fs_statfs(&volume,&cut_after));
 /* 释放双级间接里索引 1636 的数据块与整棵三级子树（4 块），共 5 块。 */
 CHECK(cut_after.free_bytes-cut_before.free_bytes==5u*4096u);
 CHECK(sf_fs_read(&volume,"/boot/cut.bin",0,back,1)==1&&back[0]=='A');
 CHECK(sf_fs_read(&volume,"/boot/cut.bin",100ull*4096ull,back,1)==1&&back[0]=='B');
 CHECK(sf_fs_read(&volume,"/boot/cut.bin",1036ull*4096ull,back,1)==1&&back[0]=='C');
 CHECK(sf_fs_read(&volume,"/boot/cut.bin",1200ull*4096ull,back,4)==0);
 CHECK(sf_fs_read(&volume,"/boot/cut.bin",1636ull*4096ull,back,4)==0);
 CHECK(sf_fs_read(&volume,"/boot/cut.bin",far,back,1)==0);
 CHECK(!sf_fs_unlink(&volume,"/boot/cut.bin"));
 SfFsStatFs cut_done;
 CHECK(!sf_fs_statfs(&volume,&cut_done)&&cut_done.free_bytes==cut_base.free_bytes);

 /* 11. 卸载后用只读挂载：读可用，全部写入口拒绝。 */
 CHECK(!sf_fs_unmount(&volume)&&!volume.mounted&&!volume.state);
 SfFsVolume readonly;
 SfFsMountOptions ro={1,SF_FS_MNT_READ_ONLY};
 CHECK(!sf_fs_mount(&readonly,0,&dev,&ro,new_pool(),0)&&readonly.mounted&&!readonly.writable);
 CHECK(sf_fs_read(&readonly,"/etc/new.txt",0,back,8)==8&&!memcmp(back,"hello EX",8));
 CHECK(!sf_fs_getattr(&readonly,"/etc/new.txt",&attr)&&(attr.flags&SF_FS_ATTR_READ_ONLY));
 CHECK(sf_fs_write(&readonly,"/etc/new.txt",0,"x",1)==SF_READ_ONLY);
 CHECK(sf_fs_create(&readonly,"/new",0)==SF_READ_ONLY);
 CHECK(sf_fs_unlink(&readonly,"/etc/new.txt")==SF_READ_ONLY);
 CHECK(sf_fs_rmdir(&readonly,"/empty")==SF_READ_ONLY);
 CHECK(sf_fs_truncate(&readonly,"/etc/new.txt",0)==SF_READ_ONLY);
 CHECK(sf_fs_rename(&readonly,"/etc/new.txt","/etc/x.txt",0)==SF_READ_ONLY);
 CHECK(sf_fs_setattr(&readonly,"/etc/new.txt",&change)==SF_READ_ONLY);
 CHECK(sf_fs_link(&readonly,"/etc/new.txt","/etc/other.txt")==SF_READ_ONLY);
 CHECK(sf_fs_symlink(&readonly,"x","/etc/rolink")==SF_READ_ONLY);
 CHECK(sf_fs_readlink(&readonly,"/etc/slowlink",lbuf,sizeof(lbuf))==75&&!memcmp(lbuf,deep,75));
 CHECK(!sf_fs_unmount(&readonly));

 /* 12. 写后的镜像必须通过 e2fsck（系统无 e2fsprogs 时跳过）。 */
 dump_image();
 if(system("command -v e2fsck >/dev/null 2>&1")==0){
  CHECK(system("e2fsck -fn build/test-ext2.img >/dev/null 2>&1")==0);
 }else printf("ext2: e2fsck not installed, skipping consistency check\n");

 /* 13. 重新挂载验证持久化与空闲计数。 */
 SfFsVolume again;
 CHECK(!sf_fs_mount(&again,0,&dev,0,new_pool(),0)&&again.mounted&&again.writable);
 CHECK(!sf_fs_stat(&again,"/etc/new.txt",&st)&&st.bytes==20);
 CHECK(sf_fs_read(&again,"/etc/new.txt",0,back,20)==20&&!memcmp(back,"hello EX",8));
 for(unsigned i=8;i<20;i++)CHECK(back[i]==0);
 CHECK(sf_fs_read(&again,"/etc/new.txt",20,back,4)==0);
 CHECK(sf_fs_stat(&again,"/etc/target.txt",&st)==SF_NOT_FOUND);
 CHECK(!sf_fs_statfs(&again,&fs)&&fs.free_objects==base.free_objects-5);
 CHECK(sf_fs_read(&again,"/boot/sparse.bin",far,back,1)==1&&back[0]=='Z');
 CHECK(sf_fs_readlink(&again,"/etc/fastlink",lbuf,sizeof(lbuf))==14&&!memcmp(lbuf,"/etc/hello.txt",14));
 CHECK(sf_fs_read(&again,"/etc/fastlink",0,back,4)==4&&!memcmp(back,text,4));
 CHECK(sf_fs_readlink(&again,"/etc/slowlink",lbuf,sizeof(lbuf))==75&&!memcmp(lbuf,deep,75));
 CHECK(sf_fs_read(&again,"/etc/slowlink",0,back,4)==4&&!memcmp(back,"slow",4));
 CHECK(!sf_fs_unlink(&again,"/boot/sparse.bin"));
 CHECK(!sf_fs_getattr(&again,"/etc/new.txt",&attr)&&attr.links==2);
 CHECK(sf_fs_read(&again,"/docs/newlink.txt",0,back,20)==20&&!memcmp(back,"hello EX",8));
 CHECK(!sf_fs_unlink(&again,"/docs/newlink.txt"));
 CHECK(!sf_fs_getattr(&again,"/etc/new.txt",&attr)&&attr.links==1);

 /* 14. 不兼容特性与坏超级块必须被拒绝；改坏后按字节还原。 */
 CHECK(!sf_fs_unmount(&again));
 uint8_t saved[2];
 memcpy(saved,disk+1024+56,2);
 disk[1024+56]=0;disk[1024+57]=0;
 CHECK(sf_fs_probe(&dev,0)==SF_BAD_FORMAT);
 SfFsVolume reject;
 CHECK(sf_fs_mount(&reject,"ext2",&dev,0,new_pool(),0)==SF_BAD_FORMAT);
 memcpy(disk+1024+56,saved,2);
 uint32_t incompat=get32(disk+1024+96);
 put32(disk+1024+96,incompat|0x40u); /* extents：只读子集不支持 */
 CHECK(sf_fs_mount(&reject,"ext2",&dev,0,new_pool(),0)==SF_BAD_FORMAT);
 put32(disk+1024+96,incompat);
 put32(disk+1024+92,4u); /* compat journal：未重放前拒绝挂载 */
 CHECK(sf_fs_mount(&reject,"ext2",&dev,0,new_pool(),0)==SF_BAD_FORMAT);
 put32(disk+1024+92,0);
 put16(disk+1024+58,0); /* 未 clean：需要 fsck */
 CHECK(sf_fs_mount(&reject,"ext2",&dev,0,new_pool(),0)==SF_BAD_FORMAT);
 put16(disk+1024+58,1);
 CHECK(!sf_fs_mount(&reject,0,&dev,0,new_pool(),0)&&reject.writable);
 CHECK(!sf_fs_unmount(&reject));

 printf("ext2 checks=%d\n",checks);
 return 0;
}
