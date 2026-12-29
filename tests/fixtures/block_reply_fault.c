#include "libsf.h"
static long block_fault_send(uint32_t,SfMessage*);
#define sf_send block_fault_send
#include "../../services/virtio_blk.c"
#undef sf_send

/* Signed test driver only. Ordinary committed note content arms one READ
 * reply fault; the production driver has no arming or fault branch. */
static unsigned fault_target,manifest_seen,fault_armed,fault_done;
static int contains(const SfMessage*m,const char*text){
 size_t n=strlen(text);if(m->length>sizeof(m->data))return 0;
 for(size_t i=0;i+n<=m->length;i++)if(!memcmp(m->data+i,text,n))return 1;
 return 0;
}
static long block_fault_send(uint32_t ep,SfMessage*m){
 /* FAT updates may read directory sectors after the note payload. Wait
  * until the new manifest and its final flush have both succeeded. */
 if(!fault_armed&&!m->status&&m->h.opcode==OP_BLOCK_WRITE){
  if(contains(m,"BFR-ARM-ROOT"))fault_target=1;
  if(contains(m,"BFR-ARM-PERSIST"))fault_target=2;
  if(fault_target&&!m->mode&&m->length>=8&&!memcmp(m->data,"SFSTOR01",8))manifest_seen=1;
 }
 if(manifest_seen&&!m->status&&m->h.opcode==OP_BLOCK_FLUSH)fault_armed=fault_target;
 /* sf-fs fills its cache via Root with a sector run. Persist and the
  * fallback path still read half sectors. Fault a successful read only. */
 int read=(m->h.opcode==OP_BLOCK_READ&&m->length==256)||
          (m->h.opcode==OP_BLOCK_READ_RUN&&!m->mode&&sf_block_run(capacity,m->offset,m->length));
 if(!fault_done&&fault_armed&&!m->status&&read&&
    (fault_armed==1?m->h.flags==1:m->h.flags>1)){
  if(m->h.opcode==OP_BLOCK_READ_RUN)sf_log("[BLOCK-FAULT] READ_RUN selected\n");
  fault_done=1;sf_log(fault_armed==1?"[BLOCK-FAULT] Root READ wrong opcode\n":"[BLOCK-FAULT] Persist READ wrong opcode\n");
  unsigned opcode=m->h.opcode;m->h.opcode=OP_BLOCK_FLUSH;
  long r=sf_send(ep,m);m->h.opcode=opcode;return r;
 }
 return sf_send(ep,m);
}
