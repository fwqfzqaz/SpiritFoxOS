/* Shared by both in-memory filesystem fixtures, after their device and
 * mount callbacks. Inject one ordinary-unmount failure, never a mkfs failure. */
static int test_failed_unmount(void){
 const char*path="/archive/docs/renamed.txt";
 const char*full="/disk/archive/docs/renamed.txt";
 int slot=sf_nsv_find(path);CHECK(slot>0);
 int h=sf_nsc_open(&client,42,"/",full,OPEN_READ,0,0);CHECK(h>0);
 unsigned before=flushes;fail_flush=before+1;
 CHECK(sf_nsv_detach()==SF_BUSY&&flushes==before);
 CHECK(!sf_nsc_close(&client,42,(uint32_t)h));
 CHECK(sf_nsv_detach()==SF_DEVICE_GONE&&flushes==before+1);
 CHECK(mount_rw(1)==SF_BUSY&&sf_nsv_find(path)==slot);
 char buf[5];CHECK(sf_nsv_slot_read((unsigned)slot,0,buf,sizeof(buf))==5);
 CHECK(!memcmp(buf,"hello",5));
 h=sf_nsc_open(&client,42,"/",full,OPEN_READ|OPEN_WRITE,0,0);CHECK(h>0);
 CHECK(sf_nsc_read(&client,42,(uint32_t)h,buf,sizeof(buf),0,0)==5&&!memcmp(buf,"hello",5));
 CHECK(!sf_nsc_close(&client,42,(uint32_t)h));
 /* This is a separate, explicitly successful control after checking failure
  * and preserved paths; the failed call itself must never auto-retry. */
 before=flushes;fail_flush=0;
 CHECK(!sf_nsv_detach()&&flushes==before+1&&sf_nsv_find(path)==SF_INVALID);
 return 0;
}
static int test_readonly_unmount(void){
 unsigned before=flushes;fail_flush=before+1;
 CHECK(!sf_nsv_detach()&&flushes==before);
 fail_flush=0;return 0;
}
