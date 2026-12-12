#include "package.h"
#include "monocypher-ed25519.h"
/* 容器布局、信任策略与签名验证保留在本文件；清单（CBOR）解析由
 * rust/sfcore 的 package.rs 提供同名契约函数：sf_manifest_validate、
 * sf_manifest_text、sf_manifest_capability、sf_manifest_app_abi、
 * sf_manifest_app_budget、sf_manifest_native_profile、sf_native_import/export、
 * sf_native_library 与 sf_native_relocations_validate。 */
uint16_t sf_u16(const uint8_t*p){return p[0]|(uint16_t)p[1]<<8;}
uint32_t sf_u32(const uint8_t*p){return sf_u16(p)|(uint32_t)sf_u16(p+2)<<16;}
uint64_t sf_u64(const uint8_t*p){return sf_u32(p)|(uint64_t)sf_u32(p+4)<<32;}
static int span(uint64_t a,uint64_t n,uint64_t limit){return a<=limit&&n<=limit-a;}
static int zero(const uint8_t*p,uint64_t n){while(n--)if(*p++)return 0;return 1;}
int sf_trust_validate(const SfTrustStore*trust){
 if(!trust||!trust->keys||!trust->count||trust->count>SF_TRUST_MAX)return SF_BAD_FORMAT;
 for(unsigned i=0;i<trust->count;i++){
  const SfTrustKey*k=&trust->keys[i];
  if(!k->usage||(k->usage&~(SF_TRUST_MODULE|SF_TRUST_APP))||k->revoked>1)return SF_BAD_FORMAT;
  for(unsigned j=0;j<i;j++)if(!memcmp(k->public_key,trust->keys[j].public_key,32))return SF_BAD_FORMAT;
 }return 0;
}
int sf_package_parse(SfPackage*p,const void*data,uint64_t bytes){
 if(!p)return SF_INVALID;memset(p,0,sizeof(*p));
 const uint8_t*d=data;if(!d)return SF_INVALID;
 if(bytes<264||bytes>SF_PACKAGE_MAX)return SF_BAD_FORMAT;
 int mod=!memcmp(d,"SFMOD1\0\0",8),app=!memcmp(d,"SFK1\r\n\032\n",8);
 if(!mod&&!app)return SF_BAD_FORMAT;
 if(sf_u16(d+8)!=1||sf_u16(d+10)||sf_u32(d+12)!=96||sf_u64(d+16)!=bytes||sf_u16(d+24)!=(mod?1:2)||sf_u16(d+26)!=1)return SF_BAD_FORMAT;
 if(sf_u16(d+28)!=1||sf_u16(d+30))return SF_ABI_MISMATCH;
 if(sf_u32(d+32)||sf_u32(d+76)||!zero(d+88,8)||sf_u32(d+72)!=104)return SF_BAD_FORMAT;
 uint32_t count=sf_u32(d+36);uint64_t table=sf_u64(d+40),manifest=sf_u64(d+48),mlen=sf_u64(d+56),sig=sf_u64(d+64);
 if(!count||count>64||!mlen||mlen>65536||!span(table,(uint64_t)count*64,bytes)||!span(manifest,mlen,bytes)||!span(sig,104,bytes)||sig+104!=bytes)return SF_BAD_FORMAT;
 uint64_t starts[68]={0,table,manifest,sig},lens[68]={96,count*64ull,mlen,104};unsigned ranges=4;
 p->data=d;p->bytes=bytes;p->manifest=d+manifest;p->manifest_bytes=mlen;p->count=count;p->kind=mod?1:2;p->entry=sf_u64(d+80);p->signature=sig;
 int entry_ok=0;unsigned mapped=0;
 for(unsigned i=0;i<count;i++){
  const uint8_t*s=d+table+i*64;SfSection*x=&p->sections[i];x->type=sf_u32(s);x->flags=sf_u32(s+4);x->offset=sf_u64(s+8);x->bytes=sf_u64(s+16);x->memory=sf_u64(s+24);x->rva=sf_u64(s+32);x->alignment=sf_u64(s+40);
  if(!zero(s+48,16)||!span(x->offset,x->bytes,sig)||x->type<1||x->type>5)return SF_BAD_FORMAT;
  if(x->bytes){starts[ranges]=x->offset;lens[ranges++]=x->bytes;}
  if(x->type<=3){mapped++;uint32_t flags=x->type==1?5:x->type==2?1:3;
   if(x->flags!=flags||x->alignment!=4096||(x->rva&4095)||(x->offset&4095)||!x->memory||x->bytes>x->memory||!span(x->rva,x->memory,SF_IMAGE_MAX))return SF_BAD_FORMAT;
   uint64_t end=(x->rva+x->memory+4095)&~4095ull;
   for(unsigned j=0;j<i;j++){SfSection*y=&p->sections[j];if(y->type<=3&&x->rva<((y->rva+y->memory+4095)&~4095ull)&&y->rva<end)return SF_BAD_FORMAT;}
   if(x->type==1&&p->entry>=x->rva&&p->entry-x->rva<x->bytes)entry_ok=1;
  }else if(x->flags||x->rva||x->alignment!=8||(x->offset&7)||x->bytes!=x->memory)return SF_BAD_FORMAT;
 }
 if(!entry_ok||mapped>8)return SF_BAD_FORMAT;
 for(unsigned i=0;i<ranges;i++)for(unsigned j=i+1;j<ranges;j++)if(starts[j]<starts[i]){uint64_t t=starts[i];starts[i]=starts[j];starts[j]=t;t=lens[i];lens[i]=lens[j];lens[j]=t;}
 uint64_t end=0;for(unsigned i=0;i<ranges;i++){if(starts[i]<end||!zero(d+end,starts[i]-end))return SF_BAD_FORMAT;end=starts[i]+lens[i];}
 if(end!=bytes)return SF_BAD_FORMAT;
 if(sf_manifest_validate(p->manifest,mlen))return SF_BAD_FORMAT;
 char text[96];if(sf_manifest_text(p,mod?"module_id":"app_id",text,sizeof(text))||!text[0]||sf_manifest_text(p,"version",text,sizeof(text)))return SF_BAD_FORMAT;
 if(app&&sf_manifest_text(p,"runtime_id",text,sizeof(text)))return SF_BAD_FORMAT;
 if(app&&!sf_manifest_app_abi(p))return SF_ABI_MISMATCH;
 if(app&&!sf_manifest_app_budget(p))return SF_BAD_FORMAT;
 return SF_OK;
}
static int package_verify(SfPackage*p,const SfTrustStore*trust){
 const uint8_t*d=p->data;uint64_t bytes=p->bytes,sig=p->signature;int mod=p->kind==1;
 if(sf_u16(d+sig+32)!=1||sf_u16(d+sig+34)||sf_u32(d+sig+36)!=64)return SF_BAD_FORMAT;
 const SfTrustKey*key=0;uint8_t hash[32],message[55];
 for(unsigned i=0;i<trust->count;i++){sf_sha256(hash,trust->keys[i].public_key,32);if(!memcmp(hash,d+sig,32))key=&trust->keys[i];}
 if(!key)return SF_BAD_SIGNATURE;
 if(key->revoked)return SF_REVOKED;
 if(!(key->usage&(mod?SF_TRUST_MODULE:SF_TRUST_APP)))return SF_DENIED;
 static const uint8_t domain[]="SpiritFoxOS-Package-v1";
 _Static_assert(sizeof(domain)==23,"signature domain");memcpy(message,domain,sizeof(domain));sf_sha256(message+sizeof(domain),d,bytes-64);
 if(crypto_ed25519_check(d+bytes-64,key->public_key,message,sizeof(message)))return SF_BAD_SIGNATURE;
 return 0;
}
int sf_package_open_trusted(SfPackage*p,const void*data,uint64_t bytes,const SfTrustStore*trust){
 if(!p)return SF_INVALID;memset(p,0,sizeof(*p));
 int valid=sf_trust_validate(trust);if(valid)return valid;
 int r=sf_package_parse(p,data,bytes);if(r)return r;
 r=package_verify(p,trust);if(r)return r;
 r=sf_manifest_native_profile(p);if(!r)p->key_id=p->data+p->signature;return r;
}
/* Explicit-key verification is retained for offline authoring tools. Runtime
 * consumers use the complete policy and must never fall back to this API. */
int sf_package_open(SfPackage*p,const void*data,uint64_t bytes,const uint8_t pub[32]){
 if(!pub){if(p)memset(p,0,sizeof(*p));return SF_INVALID;}
 SfTrustKey key={{0},SF_TRUST_MODULE|SF_TRUST_APP,0};memcpy(key.public_key,pub,32);
 SfTrustStore trust={&key,1};return sf_package_open_trusted(p,data,bytes,&trust);
}
/* Explicit anchor sets are an offline compatibility API, never a runtime
 * fallback. The runtime always retains immutable usage/revocation rules. */
int sf_package_open_set(SfPackage*p,const void*data,uint64_t bytes,const uint8_t (*keys)[32],unsigned count){
 if(!keys||!count||count>SF_TRUST_MAX){if(p)memset(p,0,sizeof(*p));return SF_INVALID;}
 SfTrustKey entries[SF_TRUST_MAX];memset(entries,0,sizeof(entries));
 for(unsigned i=0;i<count;i++){memcpy(entries[i].public_key,keys[i],32);entries[i].usage=SF_TRUST_MODULE|SF_TRUST_APP;}
 SfTrustStore policy={entries,count};return sf_package_open_trusted(p,data,bytes,&policy);
}
int sf_bundle_find(const void*data,uint64_t bytes,const char*name,const uint8_t**out,uint64_t*length){
 const uint8_t*d=data;if(bytes<16||memcmp(d,"SFB1",4)||sf_u32(d+4)>64||sf_u64(d+8)!=bytes)return SF_BAD_FORMAT;uint32_t n=sf_u32(d+4);
 if(!span(16,(uint64_t)n*48,bytes))return SF_BAD_FORMAT;
 for(uint32_t i=0;i<n;i++){const uint8_t*e=d+16+i*48;size_t len=0;while(len<32&&e[len])len++;if(len==32)return SF_BAD_FORMAT;uint64_t off=sf_u64(e+32),size=sf_u64(e+40);
  if(off<16+n*48ull||!span(off,size,bytes))return SF_BAD_FORMAT;
  if(strlen(name)==len&&!memcmp(e,name,len)){*out=d+off;*length=size;return SF_OK;}}
 return SF_NOT_FOUND;
}
