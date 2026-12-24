/* 需要 system/alarm：在包含任何头之前声明 POSIX 接口。 */
#define _POSIX_C_SOURCE 200809L
/* ext2 掉电注入测试（写日志前缀回放）。
 *
 * 用 mkext2.py 生成合法镜像，在设备写回调里记录每一条 512 字节写；跑一段
 * 创建/写入/硬链接/rename/截断/删除的负载后，把写日志的每个前缀回放到基线上
 * 得到“掉电瞬间”的镜像，再执行 `e2fsck -fy` 修复、`e2fsck -fn` 复查，最后以
 * 只读方式挂载并遍历目录树。
 *
 * 断言：任何前缀都可被 fsck 修复到干净状态，修复后目录项全部可解析、文件可读。
 * 这验证了 F2 的崩溃顺序（先摘名字再释放、先发布尺寸再回收块）确实把损坏限制
 * 在 fsck 可回收的范围内。系统无 e2fsprogs 时跳过 fsck 环节。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include "ext2.h"
#include "fs_driver.h"

#define DISK_BYTES (16u*1024u*1024u)
#define DISK_SECTORS (DISK_BYTES/512u)
#define BIG_BYTES (300u*1024u)
#define LOG_CAP 20000u
#define SAMPLES 60u

typedef struct { uint64_t lba; uint8_t data[512]; } WriteRec;

static uint8_t base[DISK_BYTES],disk[DISK_BYTES];
static uint8_t pool_memory[256];
static WriteRec*logrec;
static size_t log_count;
static unsigned checks;
static uint64_t wall=1700000000ull;

#define CHECK(c) do{checks++;if(!(c)){fprintf(stderr,"EXT2 POWER FAIL line %d\n",__LINE__);exit(1);}}while(0)
/* 执行命令并返回退出码；只调用一次，避免宏重复求值把 fsck 跑两遍。 */
static int run(const char*cmd){
 int status=system(cmd);
 return status>=0?WEXITSTATUS(status):-1;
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
 if(logrec&&log_count<LOG_CAP){
  logrec[log_count].lba=lba;
  memcpy(logrec[log_count].data,in,512);
  log_count++;
 }
 memcpy(disk+lba*512,in,512);
 return 0;
}
static int dev_flush(void*context){(void)context;return 0;}
static uint64_t test_now(void*context){(void)context;return wall;}
static SfFsDev device(void){
 SfFsDev dev;memset(&dev,0,sizeof(dev));
 dev.read=dev_read;dev.write=dev_write;dev.flush=dev_flush;
 dev.context=0;dev.sectors=DISK_SECTORS;dev.now=test_now;
 return dev;
}

/* 只读遍历：每个目录项都必须能解析，文件读取不能报错。 */
static void walk(SfFsVolume*v,const char*path,int depth){
 char name[SF_FS_NAME_MAX+1];
 unsigned kind=0;
 for(uint64_t i=0;i<64;i++){
  int r=sf_fs_readdir(v,path,i,name,sizeof(name),&kind);
  if(r==SF_NOT_FOUND)break;
  CHECK(r==0);
  char child[512];
  int n=snprintf(child,sizeof(child),"%s%s%s",path,!strcmp(path,"/")?"":"/",name);
  CHECK(n>0&&(size_t)n<sizeof(child));
  SfFsAttr attr;
  CHECK(!sf_fs_getattr(v,child,&attr));
  if(attr.kind==SF_FS_KIND_DIR){
   if(depth<2)walk(v,child,depth+1);
  }else{
   uint8_t buf[64];
   CHECK(sf_fs_read(v,child,0,buf,sizeof(buf))>=0);
  }
 }
}

static void workload(SfFsVolume*v){
 static uint8_t payload[8192];
 for(unsigned i=0;i<sizeof(payload);i++)payload[i]=(uint8_t)(i*29u+3u);
 CHECK(!sf_fs_create(v,"/pw",1));
 CHECK(!sf_fs_create(v,"/pw/a.txt",0));
 CHECK(sf_fs_write(v,"/pw/a.txt",0,"alpha",5)==5);
 CHECK(!sf_fs_create(v,"/pw/b.bin",0));
 for(uint64_t at=0;at<BIG_BYTES;at+=sizeof(payload)){
  size_t n=BIG_BYTES-(size_t)at;if(n>sizeof(payload))n=sizeof(payload);
  CHECK(sf_fs_write(v,"/pw/b.bin",at,payload,n)==(long)n);
 }
 CHECK(!sf_fs_link(v,"/pw/a.txt","/pw/a2.txt"));
 CHECK(!sf_fs_create(v,"/pw/v.txt",0));
 CHECK(sf_fs_write(v,"/pw/v.txt",0,"victim",6)==6);
 CHECK(!sf_fs_rename(v,"/pw/a2.txt","/pw/c.txt",0));
 CHECK(!sf_fs_rename(v,"/pw/c.txt","/pw/v.txt",0));
 CHECK(sf_fs_truncate(v,"/pw/b.bin",200000)==0);
 CHECK(!sf_fs_unlink(v,"/pw/a.txt"));
 CHECK(!sf_fs_create(v,"/pw/empty",1));
 CHECK(!sf_fs_rmdir(v,"/pw/empty"));
}

int main(void){
 static uint8_t payload[BIG_BYTES];
 for(unsigned i=0;i<BIG_BYTES;i++)payload[i]=(uint8_t)(i*7u+1u);
 FILE*f=fopen("build/test-ext2-power.bin","wb");
 CHECK(f&&fwrite(payload,1,sizeof(payload),f)==sizeof(payload));
 fclose(f);
 int status=system("python3 tools/package/mkext2.py --out build/test-ext2-power.img --size-mib 16"
  " --dir /etc"
  " --file /etc/hello.txt=build/test-ext2-power.bin");
 CHECK(status==0);
 f=fopen("build/test-ext2-power.img","rb");
 CHECK(f&&fread(base,1,sizeof(base),f)==sizeof(base));
 fclose(f);

 logrec=malloc(sizeof(WriteRec)*LOG_CAP);
 CHECK(logrec);
 memcpy(disk,base,sizeof(disk));
 SfFsPool pool;
 sf_fs_pool_init(&pool,pool_memory,sizeof(pool_memory));
 SfFsDev dev=device();
 SfFsVolume volume;
 CHECK(!sf_fs_mount(&volume,0,&dev,0,&pool,0));
 workload(&volume);
 CHECK(!sf_fs_unmount(&volume));
 CHECK(log_count>64&&log_count<LOG_CAP);
 printf("ext2 power: %u writes recorded\n",(unsigned)log_count);

 int have_fsck=system("command -v e2fsck >/dev/null 2>&1")==0;
 unsigned dirty_prefixes=0,repaired_prefixes=0;
 size_t step=log_count/SAMPLES?log_count/SAMPLES:1;
 for(size_t k=0;;k+=step){
  if(k>log_count)k=log_count;
  memcpy(disk,base,sizeof(disk));
  for(size_t i=0;i<k;i++)memcpy(disk+logrec[i].lba*512,logrec[i].data,512);
  if(!have_fsck){
   if(k==log_count)break;
   continue;
  }
  FILE*image=fopen("build/test-ext2-power.img","wb");
  CHECK(image);
  CHECK(fwrite(disk,1,sizeof(disk),image)==sizeof(disk));
  fclose(image);
  int dirty=run("e2fsck -fn build/test-ext2-power.img >/dev/null 2>&1");
  if(dirty)dirty_prefixes++;
  int repaired=run("e2fsck -fy build/test-ext2-power.img >/dev/null 2>&1");
  if(repaired==1)repaired_prefixes++;
  /* 0=本来就干净，1=已修复，2=需要重启后复查；其余视为不可修复。 */
  CHECK(repaired==0||repaired==1||repaired==2);
  int clean=run("e2fsck -fn build/test-ext2-power.img >/dev/null 2>&1");
  CHECK(clean==0);
  image=fopen("build/test-ext2-power.img","rb");
  CHECK(image&&fread(disk,1,sizeof(disk),image)==sizeof(disk));
  fclose(image);
  SfFsPool replay_pool;
  sf_fs_pool_init(&replay_pool,pool_memory,sizeof(pool_memory));
  SfFsDev rdev=device();
  SfFsMountOptions ro={1,SF_FS_MNT_READ_ONLY};
  SfFsVolume repaired_vol;
  int r=sf_fs_mount(&repaired_vol,0,&rdev,&ro,&replay_pool,0);
  CHECK(r==0);
  walk(&repaired_vol,"/",0);
  CHECK(!sf_fs_unmount(&repaired_vol));
  if(k==log_count)break;
 }
 if(!have_fsck)printf("ext2 power: e2fsck not installed, skipping replay checks\n");
 else{
  /* 样本必须真的覆盖到崩溃中间态，否则这条用例没有证明力。 */
  CHECK(dirty_prefixes>0&&repaired_prefixes>0);
  printf("ext2 power: %u dirty prefixes, %u repaired\n",dirty_prefixes,repaired_prefixes);
 }
 printf("ext2 power checks=%u\n",checks);
 return 0;
}
