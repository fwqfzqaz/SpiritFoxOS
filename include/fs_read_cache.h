#ifndef SF_FS_READ_CACHE_H
#define SF_FS_READ_CACHE_H

#include "virtio.h"

/* A read-only mount can keep directory and FAT windows alongside file data.
 * Probe and writable paths still use only one slot. */
#define SF_RC_WINDOWS 16u
#define SF_RC_SECTORS (SF_BLOCK_RUN_BYTES / 512u)
_Static_assert(SF_RC_SECTORS > 0 && SF_BLOCK_RUN_BYTES % 512u == 0, "whole cache sectors");
_Static_assert(SF_RC_WINDOWS * SF_BLOCK_RUN_BYTES <= 65536u, "bounded read cache");

typedef int (*SfReadCacheRun)(void *context, uint64_t base, unsigned sectors, uint8_t *data);

typedef struct {
 uint64_t base;
 unsigned sectors; /* zero means invalid; a short last window has its actual length */
 uint8_t data[SF_BLOCK_RUN_BYTES];
} SfReadWindow;

typedef struct {
 SfReadWindow windows[SF_RC_WINDOWS];
 void *context;
 SfReadCacheRun run;
 unsigned readonly_mode, next;
} SfReadCache;

static inline void sf_rc_invalidate(SfReadCache *c){
 for(unsigned i=0;i<SF_RC_WINDOWS;i++)c->windows[i].sectors=0;
 c->next=0;
}
static inline void sf_rc_set_readonly(SfReadCache *c,int readonly){
 sf_rc_invalidate(c);
 c->readonly_mode=readonly!=0;
}
static inline void sf_rc_init(SfReadCache *c,void *context,SfReadCacheRun run){
 c->context=context;c->run=run;
 sf_rc_set_readonly(c,0);
}
/* The caller binds a cache to one device/mount generation. On failure no
 * entry, replacement state, or caller data changes, even for a partial read. */
static inline int sf_rc_read(SfReadCache *c,uint64_t total_sectors,uint64_t lba,uint8_t out[512]){
 if(!c||!c->run||!out||lba>=total_sectors)return SF_INVALID;
 unsigned offset=(unsigned)(lba%SF_RC_SECTORS);
 uint64_t base=lba-offset,remaining=total_sectors-base;
 unsigned want=remaining<SF_RC_SECTORS?(unsigned)remaining:SF_RC_SECTORS;
 unsigned count=c->readonly_mode?SF_RC_WINDOWS:1u;
 for(unsigned i=0;i<count;i++){
  const SfReadWindow *w=&c->windows[i];
  if(w->sectors==want&&w->base==base){memcpy(out,w->data+offset*512u,512u);return 0;}
 }
 uint8_t staged[SF_BLOCK_RUN_BYTES];
 int r=c->run(c->context,base,want,staged);if(r)return r;
 SfReadWindow *w=&c->windows[c->next];
 memcpy(w->data,staged,want*512u);w->base=base;w->sectors=want;
 c->next=(c->next+1u)%count;
 memcpy(out,w->data+offset*512u,512u);return 0;
}
#endif
