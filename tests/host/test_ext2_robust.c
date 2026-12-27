#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
/* ext2 坏镜像加固测试（fuzz-lite）。
 *
 * 用 mkext2.py 生成一份含间接块的合法镜像，然后按固定 PRNG 种子做确定性的
 * 字节变异（超级块、块组描述符、inode/目录/数据区），对每个变异体执行挂载、
 * statfs、目录枚举、属性、读取与写入。要求：不崩溃、不挂死（每例 2 秒看门狗），
 * 且返回值必须落在文档化的错误集合内。变异种子固定，失败可复现。
 *
 * 这是对 F7 fuzz/soak 的前置切片，覆盖驱动解析层与分配路径的边界。 */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <setjmp.h>
#include <signal.h>
#include <unistd.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ext2_host.h"
#include "ext2.h"
#include "fs_driver.h"

#define DISK_BYTES (16u*1024u*1024u)
#define DISK_SECTORS (DISK_BYTES/512u)
#define FILES 300u*1024u
#define CASES 120u

static uint8_t base[DISK_BYTES],disk[DISK_BYTES];
static uint8_t pool_memory[256];
static unsigned checks;
static uint64_t wall=1700000000ull;
#ifndef _WIN32
static sigjmp_buf jump;
#endif

#define CHECK(c) do{checks++;if(!(c)){fprintf(stderr,"EXT2 ROBUST FAIL line %d\n",__LINE__);exit(1);}}while(0)
#define ALLOWED(r) ((r)==0||(r)==SF_NOT_FOUND||(r)==SF_INVALID||(r)==SF_BAD_FORMAT|| \
                    (r)==SF_NO_SPACE||(r)==SF_BUSY||(r)==SF_READ_ONLY||(r)==SF_DEVICE_GONE)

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
static uint64_t test_now(void*context){(void)context;return wall;}

static SfFsDev device(void){
 SfFsDev dev;memset(&dev,0,sizeof(dev));
 dev.read=dev_read;dev.write=dev_write;dev.flush=dev_flush;
 dev.context=0;dev.sectors=DISK_SECTORS;dev.now=test_now;
 return dev;
}
static uint32_t rng_state=0x12345678u;
static uint32_t next_rand(void){
 uint32_t x=rng_state;
 x^=x<<13;x^=x>>17;x^=x<<5;
 rng_state=x;
 return x;
}
#ifdef _WIN32
static VOID CALLBACK on_timeout(PVOID context,BOOLEAN fired){
 (void)fired;
 fprintf(stderr,"EXT2 ROBUST HANG case %u\n",(unsigned)(uintptr_t)context);
 _Exit(1);
}
#else
static void on_alarm(int sig){(void)sig;siglongjmp(jump,1);}
#endif

/* 变异体上跑一遍公开接口；只要求不崩溃、不挂死、错误码在集合内。 */
static void exercise(void){
 SfFsPool pool;
 sf_fs_pool_init(&pool,pool_memory,sizeof(pool_memory));
 SfFsDev dev=device();
 SfFsVolume volume;
 int r=sf_fs_mount(&volume,0,&dev,0,&pool,0);
 CHECK(ALLOWED(r));
 if(r)return;
 SfFsStatFs fs;
 CHECK(ALLOWED(sf_fs_statfs(&volume,&fs)));
 char name[64];
 unsigned kind=0;
 for(uint64_t i=0;i<8;i++){
  r=sf_fs_readdir(&volume,"/",i,name,sizeof(name),&kind);
  CHECK(ALLOWED(r));
  if(r)break;
 }
 SfFsAttr attr;
 r=sf_fs_getattr(&volume,"/etc/hello.txt",&attr);
 CHECK(ALLOWED(r));
 if(!r){
  uint8_t buf[64];
  long n=sf_fs_read(&volume,"/etc/hello.txt",0,buf,sizeof(buf));
  CHECK(n>=0||ALLOWED((int)n));
 }
 uint8_t probe[8]={1,2,3,4,5,6,7,8};
 long written=sf_fs_write(&volume,"/etc/hello.txt",0,probe,sizeof(probe));
 CHECK(written>=0||ALLOWED((int)written));
 r=sf_fs_create(&volume,"/fuzz",0);
 CHECK(ALLOWED(r));
 if(!r)CHECK(ALLOWED(sf_fs_unlink(&volume,"/fuzz")));
 CHECK(ALLOWED(sf_fs_unmount(&volume)));
}

int main(void){
 /* 夹具：小文件 + 300 KiB（跨一级间接块）文件。 */
 static uint8_t payload[FILES];
 for(unsigned i=0;i<FILES;i++)payload[i]=(uint8_t)(i*13u+5u);
 FILE*f=fopen("build/test-ext2-robust.bin","wb");
 CHECK(f&&fwrite(payload,1,sizeof(payload),f)==sizeof(payload));
 fclose(f);
 f=fopen("build/test-ext2-robust.txt","wb");
 CHECK(f&&fwrite("robust",1,6,f)==6);
 fclose(f);
 int status=system(EXT2_MKFS "--out build/test-ext2-robust.img --size-mib 16"
  " --dir /etc --dir /boot"
  " --file /etc/hello.txt=build/test-ext2-robust.txt"
  " --file /boot/big.bin=build/test-ext2-robust.bin");
 CHECK(status==0);
 f=fopen("build/test-ext2-robust.img","rb");
 CHECK(f&&fread(base,1,sizeof(base),f)==sizeof(base));
 fclose(f);

#ifndef _WIN32
 struct sigaction sa;
 memset(&sa,0,sizeof(sa));
 sa.sa_handler=on_alarm;
 CHECK(!sigaction(SIGALRM,&sa,0));
#endif

 for(unsigned t=0;t<CASES;t++){
  memcpy(disk,base,sizeof(disk));
  unsigned hits=1u+next_rand()%3u;
  for(unsigned h=0;h<hits;h++){
   /* 一半落在超级块/块组描述符，一半落在 inode 表与目录/数据区。 */
   uint64_t offset=next_rand()%2u?(1024u+next_rand()%3072u):(1024u+next_rand()%(1024u*1024u));
   disk[offset]^=(uint8_t)(1u<<(next_rand()%8u));
  }
#ifdef _WIN32
  HANDLE timer;
  CHECK(CreateTimerQueueTimer(&timer,NULL,on_timeout,(PVOID)(uintptr_t)t,2000,0,WT_EXECUTEONLYONCE));
#else
  if(sigsetjmp(jump,1)){
   alarm(0);
   fprintf(stderr,"EXT2 ROBUST HANG case %u\n",t);
   return 1;
  }
  alarm(2);
#endif
  exercise();
#ifdef _WIN32
  /* 等待本例回调退出，避免上一例的超时落到下一例。 */
  CHECK(DeleteTimerQueueTimer(NULL,timer,INVALID_HANDLE_VALUE));
#else
  alarm(0);
#endif
 }
 printf("ext2 robust cases=%u checks=%u\n",(unsigned)CASES,checks);
 return 0;
}
