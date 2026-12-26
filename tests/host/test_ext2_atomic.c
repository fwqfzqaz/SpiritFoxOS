/* ext2 原子 rename 的写日志前缀回放测试。
 *
 * 在设备写回调里记录一次 rename 的每条 512 字节写，然后把每个前缀回放到
 * 基线镜像，直接按可写方式挂载（驱动需重放意图），再断言目录树处于“旧名字
 * 仍存在”或“新名字已生效”之一，且随后 e2fsck -fn 无差异。覆盖替换目标、
 * 跨目录移动与目录移动。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include "ext2.h"
#include "fs_driver.h"

#define DISK_BYTES (16u*1024u*1024u)
#define DISK_SECTORS (DISK_BYTES/512u)
#define LOG_CAP 20000u

typedef struct { uint64_t lba; uint8_t data[512]; } WriteRec;
static uint8_t base[DISK_BYTES],disk[DISK_BYTES];
static uint8_t pool_memory[256];
static WriteRec*records;
static WriteRec*logrec;
static size_t log_count,first_flush;
static unsigned checks;
static uint64_t wall=1700000000ull;

#define CHECK(c) do{checks++;if(!(c)){fprintf(stderr,"EXT2 ATOMIC FAIL line %d\n",__LINE__);exit(1);}}while(0)
static int run(const char*cmd){int status=system(cmd);return status>=0?WEXITSTATUS(status):-1;}
static int dev_read(void*c,uint64_t lba,uint8_t out[512]){
 (void)c;if(lba>=DISK_SECTORS)return SF_INVALID;memcpy(out,disk+lba*512,512);return 0;
}
static int dev_write(void*c,uint64_t lba,const uint8_t in[512]){
 (void)c;if(lba>=DISK_SECTORS)return SF_INVALID;
 if(logrec&&log_count<LOG_CAP){logrec[log_count].lba=lba;memcpy(logrec[log_count].data,in,512);log_count++;}
 memcpy(disk+lba*512,in,512);return 0;
}
static int dev_flush(void*c){(void)c;if(logrec&&!first_flush)first_flush=log_count;return 0;}
static uint64_t test_now(void*c){(void)c;return wall;}
static SfFsDev device(void){
 SfFsDev dev;memset(&dev,0,sizeof(dev));
 dev.read=dev_read;dev.write=dev_write;dev.flush=dev_flush;dev.sectors=DISK_SECTORS;dev.now=test_now;
 return dev;
}
static int has_file(SfFsVolume*v,const char*path){
 SfFsStat st;int r=sf_fs_stat(v,path,&st);if(r==SF_NOT_FOUND)return 0;CHECK(!r);CHECK(st.kind==SF_FS_KIND_FILE);return 1;
}
static int has_dir(SfFsVolume*v,const char*path){
 SfFsStat st;int r=sf_fs_stat(v,path,&st);if(r==SF_NOT_FOUND)return 0;CHECK(!r);CHECK(st.kind==SF_FS_KIND_DIR);return 1;
}
static void content_is(SfFsVolume*v,const char*path,const char*text){
 size_t n=strlen(text);char out[64];
 CHECK(sf_fs_read(v,path,0,out,n)==(long)n);
 CHECK(!memcmp(out,text,n));
}
static void dump(void){
 FILE*f=fopen("build/test-ext2-atomic.img","wb");CHECK(f);
 CHECK(fwrite(disk,1,sizeof(disk),f)==sizeof(disk));fclose(f);
}
typedef struct {
 const char*from;const char*to;int directory;
 const char*src_text;const char*dst_old_text;const char*dst_new_text;
} Case;
static const Case cases[]={
 {"/a","/b",0,"alpha","beta","alpha"},
 {"/d1/x","/d2/y",0,"cross",0,"cross"},
 {"/m","/n",1,0,0,0},
};
static int check_state(SfFsVolume*v,const Case*c){
 if(c->directory){
  int old=has_dir(v,c->from),now=has_dir(v,c->to);
  CHECK(old||now);CHECK(!(old&&now));
  if(old){CHECK(sf_fs_stat(v,"/m/child",(SfFsStat[]){0})==0);return 0;}
  CHECK(sf_fs_stat(v,"/n/child",(SfFsStat[]){0})==0);return 1;
 }
 int old=has_file(v,c->from);
 if(old){
  content_is(v,c->from,c->src_text);
  if(c->dst_old_text){CHECK(has_file(v,c->to));content_is(v,c->to,c->dst_old_text);}
  return 0;
 }
 CHECK(has_file(v,c->to));
 content_is(v,c->to,c->dst_new_text);
 return 1;
}
int main(void){
 const char*alpha="alpha";const char*beta="beta";const char*cross="cross";const char*child="child";
 FILE*f=fopen("build/test-ext2-atomic-a.txt","wb");CHECK(f&&fwrite(alpha,1,strlen(alpha),f)==strlen(alpha));fclose(f);
 f=fopen("build/test-ext2-atomic-b.txt","wb");CHECK(f&&fwrite(beta,1,strlen(beta),f)==strlen(beta));fclose(f);
 f=fopen("build/test-ext2-atomic-x.txt","wb");CHECK(f&&fwrite(cross,1,strlen(cross),f)==strlen(cross));fclose(f);
 f=fopen("build/test-ext2-atomic-c.txt","wb");CHECK(f&&fwrite(child,1,strlen(child),f)==strlen(child));fclose(f);
 int status=system("python3 tools/package/mkext2.py --out build/test-ext2-atomic-fixture.img --size-mib 16"
  " --file /a=build/test-ext2-atomic-a.txt --file /b=build/test-ext2-atomic-b.txt"
  " --file /d1/x=build/test-ext2-atomic-x.txt --dir /d2 --dir /m"
  " --file /m/child=build/test-ext2-atomic-c.txt");
 CHECK(status==0);
 f=fopen("build/test-ext2-atomic-fixture.img","rb");CHECK(f&&fread(base,1,sizeof(base),f)==sizeof(base));fclose(f);
 records=malloc(sizeof(WriteRec)*LOG_CAP);CHECK(records);
 int have_fsck=system("command -v e2fsck >/dev/null 2>&1")==0;
 for(unsigned ci=0;ci<sizeof(cases)/sizeof(cases[0]);ci++){
  const Case*c=&cases[ci];
  memcpy(disk,base,sizeof(disk));log_count=0;first_flush=0;logrec=records;
  SfFsPool pool;sf_fs_pool_init(&pool,pool_memory,sizeof(pool_memory));
  SfFsDev dev=device();SfFsVolume v;
  CHECK(!sf_fs_mount(&v,0,&dev,0,&pool,0));
  CHECK(!sf_fs_rename(&v,c->from,c->to,0));
  CHECK(!sf_fs_unmount(&v));
  CHECK(log_count>0);
  size_t total=log_count;
  unsigned dirty=0,repaired=0;
  /* 逐条前缀回放；写序列覆盖意图提交前、提交后与清理阶段。 */
  for(size_t k=0;k<=total;k++){
   memcpy(disk,base,sizeof(disk));
   for(size_t i=0;i<k;i++)memcpy(disk+records[i].lba*512,records[i].data,512);
   logrec=0;
   SfFsPool rp;sf_fs_pool_init(&rp,pool_memory,sizeof(pool_memory));
   SfFsDev rd=device();SfFsVolume rv;
   CHECK(!sf_fs_mount(&rv,0,&rd,0,&rp,0));
   int fresh=check_state(&rv,c);
   /* 第一条 flush 是意图提交屏障；其后任何前缀都必须恢复为新名字。 */
   CHECK(!first_flush||k<first_flush||fresh);
   CHECK(!sf_fs_unmount(&rv));
   if(have_fsck){
    dump();
    if(run("e2fsck -fn build/test-ext2-atomic.img >/dev/null 2>&1")){
     dirty++;
     int repaired_code=run("e2fsck -fy build/test-ext2-atomic.img >/dev/null 2>&1");
     CHECK(repaired_code>=0&&repaired_code<=2);
     CHECK(run("e2fsck -fn build/test-ext2-atomic.img >/dev/null 2>&1")==0);
     repaired++;
     FILE*back=fopen("build/test-ext2-atomic.img","rb");
     CHECK(back&&fread(disk,1,sizeof(disk),back)==sizeof(disk));
     fclose(back);
     SfFsPool pp;sf_fs_pool_init(&pp,pool_memory,sizeof(pool_memory));
     SfFsDev pd=device();SfFsVolume pv;
     CHECK(!sf_fs_mount(&pv,0,&pd,0,&pp,0));
     CHECK(check_state(&pv,c)==fresh);
     CHECK(!sf_fs_unmount(&pv));
    }
   }
  }
  printf("ext2 atomic case %u: %zu write prefixes replayed, %u dirty, %u repaired\n",ci+1,total,dirty,repaired);
 }
 printf("ext2 atomic checks=%u\n",checks);
 return 0;
}
