/* 运行写法与客户端写合并：区间边界、连续聚合、跳变提交、满块与失败重试。 */
#include <stdio.h>
#include <string.h>
#include "virtio.h"

static unsigned checks;
#define CHECK(c) do{checks++;if(!(c)){fprintf(stderr,"BLOCK WRITE FAIL line %d\n",__LINE__);return 1;}}while(0)

static uint8_t captured[SF_BLOCK_RUN_BYTES];
static uint64_t run_lba;
static unsigned run_sectors,run_calls;
static int run_error;
static int fake_run(void*context,uint64_t lba,unsigned sectors,const uint8_t*data){
 (void)context;run_calls++;run_lba=lba;run_sectors=sectors;
 memcpy(captured,data,sectors*512);return run_error;
}
static int same(const uint8_t*a,const uint8_t*b,unsigned bytes){
 for(unsigned i=0;i<bytes;i++){
  if(a[i]!=b[i])return 0;
 }
 return 1;
}
int main(void){
 /* 运行写要求对齐、容量内，且整段落在已声明写区间 [first,end)。 */
 CHECK(sf_block_run(100,0,512));
 CHECK(!sf_block_run(100,0,256));
 CHECK(!sf_block_run(100,512,0));
 CHECK(!sf_block_run(100,0,SF_BLOCK_RUN_BYTES+512));
 CHECK(!sf_block_run(100,99*512,1024));
 CHECK(sf_block_write_run(100,512,1024,1,3));
 CHECK(!sf_block_write_run(100,512,1024,2,3));      /* 起点在写区间之前 */
 CHECK(!sf_block_write_run(100,512,1024,1,2));      /* 尾部越过写区间 */
 CHECK(!sf_block_write_run(100,0,512,0,0));         /* 未声明写区间 */
 CHECK(!sf_block_write_run(100,100*512,1024,1,16));  /* 越过容量 */
 CHECK(!sf_block_write_run(100,0,256,0,16));        /* 非整扇区 */

 uint8_t sector[512];
 SfWriteCombine w;
 sf_wc_init(&w,0,fake_run);
 run_calls=0;
 CHECK(!sf_wc_flush(&w)&&!run_calls);               /* 空缓冲不提交 */
 for(unsigned i=0;i<8;i++){
  memset(sector,0x30+i,sizeof(sector));
  CHECK(!sf_wc_write(&w,10+i,sector));
 }
 CHECK(run_calls==1&&run_lba==10&&run_sectors==8&&!w.sectors);
 for(unsigned i=0;i<8;i++){
  memset(sector,0x30+i,sizeof(sector));
  CHECK(same(captured+i*512,sector,512));
 }
 /* 第 9 个扇区开启新缓冲；跳变先提交前一段。 */
 memset(sector,0x5a,sizeof(sector));
 CHECK(!sf_wc_write(&w,18,sector)&&w.sectors==1&&run_calls==1);
 memset(sector,0x6b,sizeof(sector));
 CHECK(!sf_wc_write(&w,40,sector)&&run_calls==2&&run_lba==18&&run_sectors==1);
 CHECK(!sf_wc_flush(&w)&&run_calls==3&&run_lba==40&&run_sectors==1&&!w.sectors);

 /* 提交失败保留缓冲，重试成功后才清空。 */
 run_error=SF_DEVICE_GONE;
 sf_wc_init(&w,0,fake_run);
 run_calls=0;
 for(unsigned i=0;i<7;i++){
  memset(sector,(int)i,sizeof(sector));
  CHECK(!sf_wc_write(&w,0+i,sector));
 }
 memset(sector,0x7c,sizeof(sector));
 CHECK(sf_wc_write(&w,7,sector)==SF_DEVICE_GONE);
 CHECK(run_calls==1&&w.sectors==8&&w.base==0);
 run_error=0;
 memset(sector,0x8d,sizeof(sector));
 /* 满缓冲提交失败后继续写：先重试提交，不能越过缓冲末尾。 */
 CHECK(!sf_wc_write(&w,8,sector)&&run_calls==2&&run_sectors==8&&w.sectors==1&&w.base==8);
 CHECK(!sf_wc_flush(&w)&&run_calls==3&&!w.sectors);

 printf("block write: %u checks passed\n",checks);
 return 0;
}
