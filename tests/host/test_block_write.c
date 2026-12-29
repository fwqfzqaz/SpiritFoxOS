/* 运行写法与客户端写合并：区间边界、连续聚合、跳变提交、满块与失败重试。 */
#include <stdio.h>
#include <string.h>
#include "virtio.h"
#include "fs_read_cache.h"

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

/* Drive the production cache directly. Only the validated broker-read boundary
 * is faked; counts below measure backend requests, not logical sector reads. */
enum RcOp { RC_READ, RC_RO, RC_RW, RC_CLEAR };
typedef struct { enum RcOp op; uint64_t lba; int inject, expect; unsigned calls; } RcStep;
#define HIT(l)  {RC_READ,(l),0,0,0}
#define MISS(l) {RC_READ,(l),0,0,1}
#define OOB(l)  {RC_READ,(l),0,SF_INVALID,0}
#define ERR(l,e) {RC_READ,(l),(e),(e),1}
#define RO      {RC_RO,0,0,0,0}
#define RW      {RC_RW,0,0,0,0}
#define CLEAR   {RC_CLEAR,0,0,0,0}

typedef struct {
 uint64_t total;
 unsigned calls, generation;
 int error, bad_request;
} RcDisk;
static uint8_t rc_byte(uint64_t lba,unsigned i,unsigned generation){
 return (uint8_t)(lba+(lba>>8)+(lba>>32)+17u*generation+11u*i+(i>>8));
}
static int rc_fake_run(void*ctx,uint64_t base,unsigned sectors,uint8_t*data){
 RcDisk*d=(RcDisk*)ctx;
 const unsigned per=SF_BLOCK_RUN_BYTES/512u;
 d->calls++;
 if(!data || base%per || base>=d->total ||
    sectors!=(d->total-base<per?(unsigned)(d->total-base):per)){
  d->bad_request=1;return SF_BAD_FORMAT;
 }
 if(d->error){
  /* A lower layer may dirty its buffer before returning an error. */
  memset(data,0xda,sectors*512u);return d->error;
 }
 for(unsigned j=0;j<sectors;j++)for(unsigned i=0;i<512;i++)
  data[j*512u+i]=rc_byte(base+j,i,d->generation);
 return 0;
}
static int rc_trace(const char*label,uint64_t total,const RcStep*trace,size_t n){
 static SfReadCache cache;
 RcDisk d={total,0,0,0,0};
 sf_rc_init(&cache,&d,rc_fake_run);
 for(size_t i=0;i<n;i++){
  const RcStep*s=&trace[i];
  if(s->op!=RC_READ){
   ++d.generation; /* stale bytes remain distinguishable after an epoch change */
   if(s->op==RC_CLEAR)sf_rc_invalidate(&cache);
   else sf_rc_set_readonly(&cache,s->op==RC_RO);
   continue;
  }
  unsigned before=d.calls;uint8_t out[512];
  memset(out,0xa5,sizeof(out));
  d.error=s->inject;
  int got=sf_rc_read(&cache,total,s->lba,out);
  int ok=got==s->expect && !d.bad_request && d.calls-before==s->calls;
  for(unsigned k=0;k<sizeof(out);k++){
   uint8_t expected=got?0xa5:rc_byte(s->lba,k,d.generation);
   if(out[k]!=expected){ok=0;break;}
  }
  if(!ok)fprintf(stderr,"read cache %s step %u: status %d (want %d), I/O %u (want %u)\n",
                 label,(unsigned)i,got,s->expect,d.calls-before,s->calls);
  CHECK(ok);
 }
 return 0;
}
static int test_read_cache(void){
 /* Boot/probe mode uses one slot; successful RO mount enables multiple.
  * Never assume which valid slot will be replaced by a successful miss. */
 static const RcStep modes[]={
  MISS(2), HIT(7), MISS(8), MISS(2), RO,
  MISS(1), MISS(9), HIT(2), HIT(15), CLEAR,
  MISS(1), MISS(9), HIT(1), RO, MISS(1), MISS(9), HIT(1), RW,
  MISS(1), HIT(7), MISS(9), MISS(1)
 };
 /* Fill every window. An error (including a rejected reply) must
  * neither publish the miss nor spoil any cached window, even if all are full. */
 RcStep faults[2*SF_RC_WINDOWS+5];unsigned n=0;
 const uint64_t next=SF_RC_WINDOWS*SF_RC_SECTORS;
 faults[n++]=(RcStep)RO;
 for(unsigned i=0;i<SF_RC_WINDOWS;i++)faults[n++]=(RcStep)MISS(i*SF_RC_SECTORS);
 faults[n++]=(RcStep)ERR(next,SF_DEVICE_GONE);
 faults[n++]=(RcStep)ERR(next,SF_BAD_FORMAT);
 for(unsigned i=0;i<SF_RC_WINDOWS;i++)faults[n++]=(RcStep)HIT(i*SF_RC_SECTORS+3);
 faults[n++]=(RcStep)MISS(next);
 faults[n++]=(RcStep)HIT(next+1);
 CHECK(n==sizeof(faults)/sizeof(*faults));
 static const RcStep tail[]={RO,MISS(18),HIT(16),OOB(19),HIT(17),OOB(24)};
 static const RcStep empty[]={OOB(0)};
 static const RcStep exact2t[]={RO,MISS(0),HIT(7),MISS(0xffffffffull),OOB(0x100000000ull)};
 static const RcStep high[]={RO,MISS(0),MISS(0x100000002ull),HIT(0x100000000ull),OOB(0x100000003ull)};
#define TRACE(a,total) CHECK(!rc_trace(#a,(total),(a),sizeof(a)/sizeof((a)[0])))
 TRACE(modes,80);TRACE(faults,next+SF_RC_SECTORS);TRACE(tail,19);TRACE(empty,0);
 TRACE(exact2t,0x100000000ull);TRACE(high,0x100000003ull);
#undef TRACE
 return 0;
}
#undef HIT
#undef MISS
#undef OOB
#undef ERR
#undef RO
#undef RW
#undef CLEAR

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

 CHECK(!test_read_cache());
 printf("block write: %u checks passed\n",checks);
 return 0;
}
