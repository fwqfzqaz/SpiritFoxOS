/* Drive the same private STOP handler as sf-fs. The namespace is backed by
 * the existing FAT32 RAM disk. This second RAM device is an instrumented
 * run endpoint for the handler's production write combiner and read cache. */
#include "fs_read_cache.h"
#include "../../services/fs_stop.h"
#define STOP_SECTORS (2u*SF_RC_SECTORS)
typedef struct {
 unsigned reads,writes;
 uint8_t data[STOP_SECTORS*512u];
} StopMedia;
static int stop_read(void *ctx,uint64_t lba,unsigned n,uint8_t *out){
 StopMedia *p=ctx;p->reads++;
 if(!n||lba>=STOP_SECTORS||n>STOP_SECTORS-lba)return SF_INVALID;
 memcpy(out,p->data+(size_t)lba*512u,(size_t)n*512u);return 0;
}
static int stop_write(void *ctx,uint64_t lba,unsigned n,const uint8_t *in){
 StopMedia *p=ctx;p->writes++;
 if(!n||lba>=STOP_SECTORS||n>STOP_SECTORS-lba)return SF_INVALID;
 memcpy(p->data+(size_t)lba*512u,in,(size_t)n*512u);return 0;
}
static unsigned stop_io(const StopMedia *p){
 /* All terms count attempts, including failed ones. */
 return sector_reads+sector_writes+flushes+p->reads+p->writes;
}
static unsigned cached_windows(const SfReadCache *c){
 unsigned n=0;for(unsigned i=0;i<SF_RC_WINDOWS;i++)if(c->windows[i].sectors)n++;
 return n;
}
static int stop_request(SfMessage *m,unsigned mode,unsigned length,int *mounted,
                        SfWriteCombine *w,SfReadCache *c){
 static unsigned serial;memset(m,0,sizeof(*m));
 m->h.opcode=OP_FS_STOP;m->h.request_id=++serial;m->h.flags=1;m->h.protocol_major=1;
 m->h.size=sizeof(m->h);m->h.payload_bytes=sizeof(*m)-sizeof(m->h);
 m->mode=mode;m->length=length;
 return sf_fs_stop_disk(m,mounted,w,c);
}
static int test_dead_unmount(void){
 static StopMedia disk;static SfReadCache cache;static SfWriteCombine wc;
 SfMessage m;int mounted=0;unsigned before;uint8_t out[512],pending[512];
 const char *path="/archive/docs/renamed.txt",*full="/disk/archive/docs/renamed.txt";
 memset(pending,0x53,sizeof(pending));disk.data[0]=0x41;
 sf_wc_init(&wc,&disk,stop_write);sf_rc_init(&cache,&disk,stop_read);
 CHECK(!mount_rw(1));mounted=1;
 int slot=sf_nsv_find(path);CHECK(slot>0);
 CHECK(!sf_rc_read(&cache,STOP_SECTORS,0,out)&&out[0]==0x41&&disk.reads==1);

 before=stop_io(&disk);
 CHECK(stop_request(&m,2,0,&mounted,&wc,&cache)==SF_INVALID&&mounted);
 CHECK(stop_request(&m,1,1,&mounted,&wc,&cache)==SF_INVALID&&mounted);
 CHECK(stop_io(&disk)==before);

 /* A live endpoint can itself return DEVICE_GONE from FLUSH. This alone
  * grants no offline authorization. It must leave the volume accessible. */
 before=flushes;fail_flush=before+1;
 CHECK(stop_request(&m,0,0,&mounted,&wc,&cache)==SF_DEVICE_GONE&&m.mode==0);
 CHECK(flushes==before+1&&mounted&&sf_nsv_find(path)==slot);
 CHECK(sf_nsv_slot_read((unsigned)slot,0,out,5)==5&&!memcmp(out,"hello",5));
 CHECK(!sf_rc_read(&cache,STOP_SECTORS,0,out)&&out[0]==0x41&&disk.reads==1);
 fail_flush=0;

 int h=sf_nsc_open(&client,42,"/",full,OPEN_READ,0,0);CHECK(h>0&&leases==1);
 live_status=SF_DEVICE_GONE;before=stop_io(&disk);
 CHECK(stop_request(&m,1,0,&mounted,&wc,&cache)==SF_BUSY&&m.mode==0);
 CHECK(stop_io(&disk)==before&&mounted&&leases==1&&sf_nsv_find(path)==slot);
 memset(out,0x7e,5);
 CHECK(sf_nsc_read(&client,42,(uint32_t)h,out,5,0,0)==SF_DEVICE_GONE&&out[0]==0x7e);
 live_status=0;
 CHECK(sf_nsc_read(&client,42,(uint32_t)h,out,5,0,0)==5&&!memcmp(out,"hello",5));
 CHECK(!sf_nsc_close(&client,42,(uint32_t)h)&&!leases);

 /* Queue real bytes while the run endpoint is available, then lose it. */
 live_status=0;
 CHECK(!sf_wc_write(&wc,SF_RC_SECTORS,pending)&&wc.sectors==1&&!disk.writes);
 live_status=SF_DEVICE_GONE;before=stop_io(&disk);
 CHECK(stop_request(&m,1,0,&mounted,&wc,&cache)==SF_BUSY&&m.mode==0);
 CHECK(stop_io(&disk)==before&&mounted&&wc.sectors==1&&wc.base==SF_RC_SECTORS);
 CHECK(!memcmp(wc.buffer,pending,sizeof(pending))&&sf_nsv_find(path)==slot);
 CHECK(!sf_rc_read(&cache,STOP_SECTORS,0,out)&&out[0]==0x41&&disk.reads==1);

 /* An independent, successful online write resolves that obligation.
  * Check the endpoint bytes, not just an empty client buffer. */
 live_status=0;CHECK(!sf_wc_flush(&wc)&&!wc.sectors&&disk.writes==1);
 CHECK(!memcmp(disk.data+(size_t)SF_RC_SECTORS*512u,pending,sizeof(pending)));
 live_status=SF_DEVICE_GONE;before=stop_io(&disk);
 CHECK(!stop_request(&m,1,0,&mounted,&wc,&cache)&&m.mode==0);
 CHECK(stop_io(&disk)==before&&!mounted&&!leases&&!cache.readonly_mode&&!cached_windows(&cache));
 CHECK(sf_nsv_find(path)==SF_INVALID&&sf_nsv_slot_read((unsigned)slot,0,out,5)==SF_DEVICE_GONE);
 CHECK(stop_request(&m,1,0,&mounted,&wc,&cache)==SF_DEVICE_GONE&&m.mode==0&&stop_io(&disk)==before);

 /* Reuse the same cache object and LBA across generations: no init or mode
  * change before the first new read, so only STOP can have evicted it. */
 disk.data[0]=0x72;live_status=0;CHECK(!mount_rw(0));mounted=1;
 CHECK(!sf_rc_read(&cache,STOP_SECTORS,0,out)&&out[0]==0x72&&disk.reads==2);
 CHECK(sf_nsc_read(&client,42,(uint32_t)h,out,5,0,0)==SF_STALE_HANDLE);
 slot=sf_nsv_find(path);CHECK(slot>0&&sf_nsv_slot_read((unsigned)slot,0,out,5)==5&&!memcmp(out,"hello",5));

 /* With two actual read-only windows populated, teardown must clear both
  * and leave the default single-window policy for the next probe. */
 sf_rc_set_readonly(&cache,1);
 CHECK(!sf_rc_read(&cache,STOP_SECTORS,0,out)&&out[0]==0x72);
 CHECK(!sf_rc_read(&cache,STOP_SECTORS,SF_RC_SECTORS,out)&&!memcmp(out,pending,sizeof(pending)));
 CHECK(cache.readonly_mode&&cached_windows(&cache)==2&&disk.reads==4);
 live_status=SF_DEVICE_GONE;before=stop_io(&disk);
 CHECK(!stop_request(&m,1,0,&mounted,&wc,&cache)&&m.mode==0);
 CHECK(stop_io(&disk)==before&&!mounted&&!cache.readonly_mode&&!cached_windows(&cache));
 live_status=0;return 0;
}
