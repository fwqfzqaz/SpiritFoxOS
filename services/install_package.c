/* .sfi/.sflp 安装包容器：有界解析、外层签名验证与 Linux 文件树归档校验。
 * 容器不可执行；.sfk 与 .sfmod 的签名/类型检查仍由 package.c 负责。 */
#include "install_package.h"
#include "package.h"
#include "monocypher-ed25519.h"

static int span(uint64_t a,uint64_t n,uint64_t limit){return a<=limit&&n<=limit-a;}
int sf_installer_parse(SfInstaller*in,const void*data,uint64_t bytes){
 if(!in)return SF_INVALID;
 memset(in,0,sizeof(*in));
 const uint8_t*d=data;
 if(!d)return SF_INVALID;
 if(bytes<SF_INSTALLER_HEADER_BYTES+SF_INSTALLER_SIGNATURE_BYTES||bytes>SF_INSTALLER_PACKAGE_MAX)return SF_BAD_FORMAT;
 int sfi=!memcmp(d,SF_INSTALLER_MAGIC_SFI,8),sflp=!memcmp(d,SF_INSTALLER_MAGIC_SFLP,8);
 if(!sfi&&!sflp)return SF_BAD_FORMAT;
 if(sf_u32(d+8)!=1||sf_u32(d+12)!=SF_INSTALLER_HEADER_BYTES||sf_u64(d+16)!=bytes)return SF_BAD_FORMAT;
 uint32_t manifest=sf_u32(d+24),payload=sf_u32(d+28),flags=sf_u32(d+32),kind=sf_u32(d+36);
 if(!manifest||manifest>SF_INSTALLER_MANIFEST_MAX||!payload||flags)return SF_BAD_FORMAT;
 if(kind!=(sfi?SF_PKG_FILE_SFI:SF_PKG_FILE_SFLP))return SF_BAD_FORMAT;
 if(!span(SF_INSTALLER_HEADER_BYTES,manifest,bytes)||
    !span((uint64_t)SF_INSTALLER_HEADER_BYTES+manifest,payload,bytes))return SF_BAD_FORMAT;
 uint64_t signature=(uint64_t)SF_INSTALLER_HEADER_BYTES+manifest+payload;
 if(signature+SF_INSTALLER_SIGNATURE_BYTES!=bytes)return SF_BAD_FORMAT;
 const uint8_t*mp=d+SF_INSTALLER_HEADER_BYTES,*pp=mp+manifest;
 uint8_t hash[32];
 sf_sha256(hash,mp,manifest);
 if(memcmp(hash,d+104,32))return SF_BAD_FORMAT;
 sf_sha256(hash,pp,payload);
 if(memcmp(hash,d+72,32))return SF_BAD_FORMAT;
 if(sf_manifest_validate(mp,manifest))return SF_BAD_FORMAT;
 in->kind=kind;in->data=d;in->bytes=bytes;in->manifest=mp;in->manifest_bytes=manifest;
 in->payload=pp;in->payload_bytes=payload;in->signature=d+signature;
 memcpy(in->key_id,d+40,32);
 return 0;
}
int sf_installer_verify(SfInstaller*in,const SfTrustStore*trust){
 if(!in||!trust)return SF_INVALID;
 int r=sf_trust_validate(trust);
 if(r)return r;
 const SfTrustKey*key=0;
 uint8_t hash[32];
 for(unsigned i=0;i<trust->count;i++){
  sf_sha256(hash,trust->keys[i].public_key,32);
  if(!memcmp(hash,in->key_id,32)){key=&trust->keys[i];break;}
 }
 if(!key)return SF_BAD_SIGNATURE;
 if(key->revoked)return SF_REVOKED;
 if(!(key->usage&SF_TRUST_APP))return SF_DENIED;
 if(crypto_ed25519_check(in->signature,key->public_key,in->data,in->bytes-SF_INSTALLER_SIGNATURE_BYTES))return SF_BAD_SIGNATURE;
 return 0;
}
int sf_installer_text(const SfInstaller*in,const char*key,char*out,size_t size){
 if(!in||!key||!out||!size)return SF_INVALID;
 SfPackage view;memset(&view,0,sizeof(view));
 view.manifest=in->manifest;view.manifest_bytes=in->manifest_bytes;
 return sf_manifest_text(&view,key,out,size);
}
int sf_installer_requires(const SfInstaller*in,SfManifestRequirement*out,unsigned capacity){
 if(!in||(!out&&capacity))return SF_INVALID;
 return sf_manifest_requires_raw(in->manifest,in->manifest_bytes,out,capacity);
}

/* ---------------- Linux 文件树归档 ---------------- */
static uint32_t le16(const uint8_t*p){return(uint32_t)p[0]|((uint32_t)p[1]<<8);}
static uint32_t le32(const uint8_t*p){uint32_t n=0;for(unsigned i=0;i<4;i++)n|=(uint32_t)p[i]<<(i*8);return n;}
static int path_ok(const char*p,uint32_t bytes){
 if(!bytes||bytes>=SF_ROOTFS_PATH_MAX||p[0]=='/'||p[bytes-1]=='/')return 0;
 uint32_t start=0;
 for(uint32_t i=0;i<=bytes;i++){
  if(i==bytes||p[i]=='/'){
   uint32_t n=i-start;
   if(!n||(n==1&&p[start]=='.')||(n==2&&p[start]=='.'&&p[start+1]=='.'))return 0;
   start=i+1;
  }else{
   unsigned c=p[i];
   if(c<33||c>126||c=='\\'||c==':')return 0;
  }
 }
 return 1;
}
/* 只读条目标头；verify=1 时额外校验文件摘要。 */
static int next_entry(const uint8_t*archive,uint32_t bytes,uint32_t*offset,SfRootfsEntry*entry,int verify){
 uint32_t at=*offset;
 if(at>bytes||bytes-at<2)return SF_BAD_FORMAT;
 uint32_t n=le16(archive+at);
 if(!n){if(at+2!=bytes)return SF_BAD_FORMAT;*offset=at+2;return 0;}
 if(n>=SF_ROOTFS_PATH_MAX||bytes-at<2+n+1+1+2+4+32)return SF_BAD_FORMAT;
 const uint8_t*h=archive+at+2;
 if(!path_ok((const char*)h,n))return SF_BAD_FORMAT;
 uint32_t type=h[n],reserved=h[n+1],mode=le16(h+n+2),len=le32(h+n+4);
 if(type!=SF_ROOTFS_FILE&&type!=SF_ROOTFS_DIR)return SF_BAD_FORMAT;
 if(reserved||(mode&~0777u))return SF_BAD_FORMAT;
 if(type==SF_ROOTFS_DIR&&len)return SF_BAD_FORMAT;
 uint32_t data=(uint32_t)(at+2+n+1+1+2+4+32);
 if(!span(data,len,bytes))return SF_BAD_FORMAT;
 if(entry){
  memset(entry,0,sizeof(*entry));
  memcpy(entry->path,h,n);
  entry->type=type;entry->mode=mode;entry->bytes=len;entry->data=archive+data;
  memcpy(entry->digest,h+n+8,32);
  if(verify&&type==SF_ROOTFS_FILE){
   uint8_t hash[32];sf_sha256(hash,entry->data,len);
   if(memcmp(hash,entry->digest,32))return SF_BAD_FORMAT;
  }
 }
 *offset=data+len;
 return 1;
}
int sf_rootfs_next(const uint8_t*archive,uint32_t bytes,uint32_t*offset,SfRootfsEntry*entry){
 if(!archive||!offset||!entry||*offset>bytes)return SF_INVALID;
 return next_entry(archive,bytes,offset,entry,1);
}
int sf_rootfs_validate(const uint8_t*archive,uint32_t bytes,unsigned*entries){
 if(!archive)return SF_INVALID;
 uint32_t offset=0;unsigned count=0;
 for(;;){
  uint32_t start=offset;
  SfRootfsEntry entry;int r=next_entry(archive,bytes,&offset,&entry,1);
  if(r<0)return r;
  if(!r)break;
  if(++count>SF_ROOTFS_MAX_ENTRIES)return SF_NO_SPACE;
  /* 重复路径：回扫此前条目，不额外分配表。 */
  uint32_t prev=0;
  while(prev<start){
   SfRootfsEntry old;int q=next_entry(archive,bytes,&prev,&old,0);
   if(q<=0||prev>start)return SF_BAD_FORMAT;
   if(!strcmp(old.path,entry.path))return SF_BAD_FORMAT;
  }
 }
 if(entries)*entries=count;
 return 0;
}
