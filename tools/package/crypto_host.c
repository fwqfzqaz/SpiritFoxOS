#include "package.h"
#include "native_image.h"
#include "monocypher-ed25519.h"
#include "readfs.h"
#include "fs_format.h"
#include <stdlib.h>
#ifdef _WIN32
#define EXPORT __declspec(dllexport)
#else
#define EXPORT __attribute__((visibility("default")))
#endif
EXPORT void sf_key_pair(uint8_t secret[64],uint8_t pub[32],uint8_t seed[32]){crypto_ed25519_key_pair(secret,pub,seed);}
EXPORT void sf_sign(uint8_t sig[64],const uint8_t secret[64],const uint8_t*data,size_t n){crypto_ed25519_sign(sig,secret,data,n);}
EXPORT int sf_check(const uint8_t*data,size_t n,const uint8_t pub[32]){SfPackage p;return sf_package_open(&p,data,n,pub);}
EXPORT int sf_trust_check(const uint8_t*data,size_t n,const SfTrustKey*keys,uint32_t count){SfPackage p;SfTrustStore store={keys,count};return sf_package_open_trusted(&p,data,n,&store);}
EXPORT int sf_trust_policy_check(const SfTrustKey*keys,uint32_t count){SfTrustStore store={keys,count};return sf_trust_validate(&store);}
EXPORT int sf_runtime_policy_check(const uint8_t*data,size_t n,const SfTrustKey*keys,uint32_t count,const uint8_t ids[][32],unsigned revoked){
 SfTrustStore policy={keys,count};SfRuntimeTrust s;SfPackage p;int r=sf_trust_init(&s,&policy);if(r)return r;
 if(revoked>SF_TRUST_MAX||(!ids&&revoked))return SF_INVALID;
 for(unsigned i=0;i<revoked;i++)if((r=sf_trust_revoke(&s,ids[i])))return r;
 return sf_trust_open(&s,&p,data,n);
}
EXPORT int sf_check_set(const uint8_t*data,size_t n,const uint8_t keys[][32],unsigned count){SfPackage p;return sf_package_open_set(&p,data,n,keys,count);}
static int raw_policy(SfTrustKey*entries,SfTrustStore*policy,const uint8_t keys[][32],unsigned count){
 if(!keys||!count||count>SF_TRUST_MAX)return SF_INVALID;
 memset(entries,0,sizeof(SfTrustKey)*SF_TRUST_MAX);
 for(unsigned i=0;i<count;i++){memcpy(entries[i].public_key,keys[i],32);entries[i].usage=SF_TRUST_MODULE|SF_TRUST_APP;}
 policy->keys=entries;policy->count=count;return 0;
}
EXPORT int sf_runtime_trust_check(const uint8_t*data,size_t n,const uint8_t keys[][32],unsigned count,const uint8_t ids[][32],unsigned revoked){
 SfTrustKey entries[SF_TRUST_MAX];SfTrustStore policy;SfRuntimeTrust s;SfPackage p;
 int r=raw_policy(entries,&policy,keys,count);if(r)return r;r=sf_trust_init(&s,&policy);if(r)return r;
 if(revoked>SF_TRUST_MAX||(!ids&&revoked))return SF_INVALID;
 for(unsigned i=0;i<revoked;i++)if((r=sf_trust_revoke(&s,ids[i])))return r;
 return sf_trust_open(&s,&p,data,n);
}
EXPORT int sf_trust_revoke_id(const uint8_t keys[][32],unsigned count,const uint8_t key_id[32]){
 SfTrustKey entries[SF_TRUST_MAX];SfTrustStore policy;SfRuntimeTrust s;int r=raw_policy(entries,&policy,keys,count);if(r)return r;
 r=sf_trust_init(&s,&policy);return r?r:sf_trust_revoke(&s,key_id);
}
EXPORT int sf_cap_check(const uint8_t*data,size_t n,const uint8_t pub[32],const char*cap){SfPackage p;int r=sf_package_open(&p,data,n,pub);return r?r:sf_manifest_capability(&p,cap);}
EXPORT int sf_ed_check(const uint8_t sig[64],const uint8_t pub[32],const uint8_t*data,size_t n){return crypto_ed25519_check(sig,pub,data,n);}
EXPORT void sf_hash(uint8_t hash[32],const uint8_t*data,size_t n){sf_sha256(hash,data,n);}
typedef struct {const uint8_t*data;size_t bytes;} MemoryDisk;
static int memory_sector(void*context,uint64_t sector,uint8_t out[512]){MemoryDisk*d=context;if(sector>=d->bytes/512)return SF_INVALID;memcpy(out,d->data+sector*512,512);return 0;}
/* Host-side contents verification: the file limit is per profile, so the
 * staging buffer is sized per file instead of the SFRFS1 maximum. */
static int sf_fs_verify_contents(SfReadFs*fs){
 for(unsigned i=0;i<fs->count;i++){
  if(!fs->files[i].bytes)continue;
  uint8_t*buffer=(uint8_t*)malloc((size_t)fs->files[i].bytes);
  if(!buffer)return SF_NO_SPACE;
  long n=sf_readfs_load(fs,i,buffer,(size_t)fs->files[i].bytes);
  free(buffer);
  if(n<0)return(int)n;
 }
 return 0;
}
EXPORT int sf_fs_check(const uint8_t*data,size_t bytes,int contents){MemoryDisk disk={data,bytes};SfReadFs fs;int r=sf_readfs_mount(&fs,memory_sector,&disk,bytes);if(r||!contents)return r;return sf_fs_verify_contents(&fs);}
EXPORT int sf_fs_check_auto(const uint8_t*data,size_t bytes,int contents,int format){MemoryDisk disk={data,bytes};SfReadFs fs;int detected=0;int r=sf_fs_mount_auto(&fs,memory_sector,&disk,bytes,format,&detected);if(r||!contents)return r?r:detected;r=sf_fs_verify_contents(&fs);return r?r:detected;}

EXPORT int sf_image_prepare(const uint8_t*data,size_t n,const uint8_t pub[32],uint64_t base,uint8_t*image,size_t capacity){SfPackage p;int r=sf_package_open(&p,data,n,pub);if(r)return r;SfLoadPlan plan={0};r=sf_native_image(&p,base,image,capacity,&plan);if(r)return r;uint64_t bytes=0;for(unsigned i=0;i<plan.count;i++)bytes+=(plan.segments[i].bytes+4095)&~4095ull;return (int)bytes;}
EXPORT int sf_image_link(const uint8_t*app_data,size_t app_n,const uint8_t*app_pub,const uint8_t*lib_data,size_t lib_n,const uint8_t*lib_pub,uint64_t base,uint8_t*image,size_t capacity,uint8_t*out,size_t out_bytes){
 if(!out||out_bytes<sizeof(SfLoadPlan))return SF_INVALID;
 SfPackage app,library;int r=sf_package_open(&app,app_data,app_n,app_pub);if(r)return r;
 r=sf_package_open(&library,lib_data,lib_n,lib_pub);if(r)return r;
 SfLoadPlan plan={0};r=sf_native_link(&app,&library,base,image,capacity,&plan);if(r)return r;
 memcpy(out,&plan,sizeof(plan));return 0;
}
