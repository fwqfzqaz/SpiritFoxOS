/* ext2 htree（dir_index）读取测试。
 *
 * 用 mkext2 构造 5000 个文件的 /big 目录，再由 e2fsck -D 建立哈希索引，
 * 验证驱动的 htree 查找：抽样命中、缺失名、嵌套路径、目录枚举与读取；
 * 通过设备读计数确认命中只扫描索引指向的单个叶块（线性遍历会读遍整目录）。
 * 之后在索引目录里创建/改名/删除，确认驱动清除索引标志并退回线性目录，
 * 最终镜像仍能通过 e2fsck -fn。系统没有 e2fsprogs 时跳过（用例仍算通过）。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include "ext2.h"
#include "fs_driver.h"

#define DISK_MIB 128u
#define DISK_BYTES (DISK_MIB*1024u*1024u)
#define DISK_SECTORS (DISK_BYTES/512u)
#define FANOUT 5000u

static uint8_t disk[DISK_BYTES];
static SfFsPool pool;
static uint8_t pool_memory[512];
static unsigned checks,reads;
#define CHECK(c) do{checks++;if(!(c)){fprintf(stderr,"HTREE FAIL line %d\n",__LINE__);exit(1);}}while(0)

static int dev_read(void*c,uint64_t lba,uint8_t out[512]){
 (void)c;if(lba>=DISK_SECTORS)return SF_INVALID;
 reads++;memcpy(out,disk+lba*512,512);return 0;
}
static int dev_write(void*c,uint64_t lba,const uint8_t in[512]){
 (void)c;if(lba>=DISK_SECTORS)return SF_INVALID;
 memcpy(disk+lba*512,in,512);return 0;
}
static int dev_flush(void*c){(void)c;return 0;}
static SfFsDev device(void){
 SfFsDev d;memset(&d,0,sizeof(d));
 d.read=dev_read;d.write=dev_write;d.flush=dev_flush;d.sectors=DISK_SECTORS;
 return d;
}
static uint32_t get32(const uint8_t*p){return(uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);}
static uint16_t get16(const uint8_t*p){return(uint16_t)(p[0]|(p[1]<<8));}

/* 直接解析 mkext2 的固定布局（4 KiB 块、inode 表在块 4），找到 /big 的
 * inode 并读取 i_flags；只用于确认 e2fsck -D 真的建立了索引。 */
static uint32_t inode_flags(uint32_t ino){
 const uint32_t block=4096;
 uint32_t at=4*block+(ino-1)*256;
 return get32(disk+at+32);
}
static uint32_t find_root_child(const char*name){
 const uint32_t block=4096;
 uint32_t root_at=4*block+(2-1)*256;
 uint32_t dir_block=get32(disk+root_at+40);
 const uint8_t*buf=disk+dir_block*block;
 size_t want=strlen(name);
 for(uint32_t off=0;off+8<=block;){
  uint32_t ino=get32(buf+off);
  uint32_t rec=get16(buf+off+4);
  unsigned nlen=buf[off+6];
  if(rec<8||off+rec>block)break;
  if(ino&&nlen==want&&!memcmp(buf+off+8,name,want))return ino;
  off+=rec;
 }
 return 0;
}
static int dump_image(void){
 FILE*f=fopen("build/test-ext2-htree.img","wb");
 if(!f)return 1;
 if(fwrite(disk,1,sizeof(disk),f)!=sizeof(disk)){fclose(f);return 1;}
 fclose(f);return 0;
}
static int fsck(const char*args){
 char cmd[256];
 snprintf(cmd,sizeof(cmd),"e2fsck %s build/test-ext2-htree.img >/dev/null 2>&1",args);
 int rc=system(cmd);
 return WIFEXITED(rc)?WEXITSTATUS(rc):-1;
}

int main(void){
 if(system("command -v e2fsck >/dev/null 2>&1")!=0){
  printf("ext2 htree: e2fsprogs not installed, skipping\n");
  return 0;
 }
 /* 1. 夹具与镜像：大目录 + 子目录；随后 e2fsck -D 建立哈希索引。 */
 FILE*f=fopen("build/test-ext2-htree-deep.txt","wb");CHECK(f);
 CHECK(fwrite("deep",1,4,f)==4);fclose(f);
 int status=system("python3 tools/package/mkext2.py --out build/test-ext2-htree.img --size-mib 128"
  " --fanout /big=5000 --dir /big/sub --file /big/sub/deep.txt=build/test-ext2-htree-deep.txt");
 CHECK(status==0);
 int rc=fsck("-fyD");
 CHECK(rc==0||rc==1);
 rc=fsck("-fn");
 CHECK(rc==0);
 FILE*image=fopen("build/test-ext2-htree.img","rb");CHECK(image);
 CHECK(fread(disk,1,sizeof(disk),image)==sizeof(disk));fclose(image);

 /* 2. 确认目录确实带 EXT2_INDEX_FL（否则后面的“加速”断言没有意义）。 */
 uint32_t big=find_root_child("big");
 CHECK(big>0);
 CHECK(inode_flags(big)&0x1000u);

 /* 3. 挂载并抽样验证索引命中、缺失名与嵌套路径。 */
 SfFsDev dev=device();
 sf_fs_pool_init(&pool,pool_memory,sizeof(pool_memory));
 SfFsVolume volume;
 CHECK(!sf_fs_mount(&volume,0,&dev,0,&pool,0)&&volume.writable);
 SfFsAttr attr;
 char text[8];
 unsigned samples[]={0,1,170,2048,4999};
 for(unsigned i=0;i<sizeof(samples)/sizeof(samples[0]);i++){
  char path[64];
  snprintf(path,sizeof(path),"/big/name%04d.txt",samples[i]);
  CHECK(!sf_fs_getattr(&volume,path,&attr)&&attr.size==1);
  CHECK(sf_fs_read(&volume,path,0,text,sizeof(text))==1&&text[0]=='x');
 }
 CHECK(sf_fs_getattr(&volume,"/big/name5000.txt",&attr)==SF_NOT_FOUND);
 CHECK(sf_fs_getattr(&volume,"/big/nope",&attr)==SF_NOT_FOUND);
 CHECK(sf_fs_read(&volume,"/big/sub/deep.txt",0,text,4)==4&&!memcmp(text,"deep",4));

 /* 4. 目录枚举必须看到全部 5000 个文件与 1 个子目录。 */
 uint64_t count=0;int saw_sub=0,saw_last=0;
 char name[SF_FS_NAME_MAX+1];unsigned kind=0;
 for(uint64_t i=0;;i++){
  int r=sf_fs_readdir(&volume,"/big",i,name,sizeof(name),&kind);
  if(r==SF_NOT_FOUND)break;
  CHECK(!r);
  if(!strcmp(name,"sub")&&kind==SF_FS_KIND_DIR)saw_sub=1;
  if(!strcmp(name,"name4999.txt"))saw_last=1;
  count++;
 }
 CHECK(count==FANOUT+1&&saw_sub&&saw_last);

 /* 5. 加速证据：命中只读索引根 + 单个叶块，远少于线性遍历整目录。 */
 reads=0;
 CHECK(!sf_fs_getattr(&volume,"/big/name4999.txt",&attr));
 CHECK(reads<100);

 /* 6. 在索引目录里写入：驱动清除索引标志，后续查找退回线性但仍正确。 */
 CHECK(!sf_fs_create(&volume,"/big/added.txt",0));
 CHECK(sf_fs_write(&volume,"/big/added.txt",0,"n",1)==1);
 CHECK(!sf_fs_rename(&volume,"/big/added.txt","/big/renamed.txt",0));
 CHECK(sf_fs_read(&volume,"/big/renamed.txt",0,text,1)==1&&text[0]=='n');
 CHECK(!sf_fs_unlink(&volume,"/big/name0000.txt"));
 CHECK(!sf_fs_unlink(&volume,"/big/renamed.txt"));
 CHECK(!sf_fs_unmount(&volume));

 /* 7. 写后镜像必须干净：索引标志已清除，索引字节藏在 ".." 的 rec_len 内。 */
 CHECK(!dump_image());
 CHECK(fsck("-fn")==0);

 /* 8. 重挂载：线性遍历仍能找到未删除的名字，删除的名字已消失。 */
 CHECK(!sf_fs_mount(&volume,0,&dev,0,&pool,0));
 CHECK(!sf_fs_getattr(&volume,"/big/name4999.txt",&attr));
 CHECK(sf_fs_getattr(&volume,"/big/name0000.txt",&attr)==SF_NOT_FOUND);
 CHECK(sf_fs_read(&volume,"/big/sub/deep.txt",0,text,4)==4&&!memcmp(text,"deep",4));
 CHECK(!sf_fs_unmount(&volume));
 printf("ext2 htree checks=%u reads=%u\n",checks,reads);
 return 0;
}
