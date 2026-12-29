#ifndef SF_FS_STOP_H
#define SF_FS_STOP_H
#include "fs_read_cache.h"
#include "namespace_runtime.h"

/* Private PID-1 STOP, after the common sender, header and cap checks. A
 * zero result for mode 1 acknowledges local detach, never durable media. */
static inline int sf_fs_stop_disk(SfMessage*m,int*mounted,SfWriteCombine*wc,SfReadCache*cache){
 unsigned mode=m->mode;
 m->mode=0; /* Root requires zero even for a confirmed negative reply. */
 if(m->h.opcode!=OP_FS_STOP||!m->h.request_id||m->h.cap_count||m->status||
    m->handle||m->offset||m->length||mode>1){
  m->offset=m->length=0;
  if(!m->h.cap_count)m->handle=0; /* leave any transferred cap to its owner */
  return SF_INVALID;
 }
 for(unsigned i=0;i<sizeof(m->data);i++)if(m->data[i]){
  memset(m->data,0,sizeof(m->data));return SF_INVALID;
 }
 int r;
 if(mode==1){
  if(!*mounted)return SF_DEVICE_GONE;
  r=sf_nsv_detach_dead(wc->sectors); /* do not flush or discard pending data */
 }else{
  r=sf_wc_flush(wc);if(r)return r;
  r=*mounted?sf_nsv_detach():0; /* return even DEVICE_GONE unchanged */
 }
 if(r)return r;
 *mounted=0;sf_rc_set_readonly(cache,0);return 0;
}
#endif
