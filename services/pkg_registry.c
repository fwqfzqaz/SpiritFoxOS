/* 安装注册表：模块/应用记录的增删、引用边与 /boot/pkg.db 快照编解码。
 * 只做纯内存操作；写盘与包存储由 sf-init 的事务层负责。 */
#include "pkg.h"
#define PKG_MAGIC "SFGKDB01"
#define PKG_HEADER 32u
#define PKG_VERSION 1u

static void put16(uint8_t*p,uint32_t n){p[0]=(uint8_t)n;p[1]=(uint8_t)(n>>8);}
static void put32(uint8_t*p,uint32_t n){for(unsigned i=0;i<4;i++)p[i]=(uint8_t)(n>>(i*8));}
static void put64(uint8_t*p,uint64_t n){for(unsigned i=0;i<8;i++)p[i]=(uint8_t)(n>>(i*8));}
static uint32_t get16(const uint8_t*p){return(uint32_t)p[0]|((uint32_t)p[1]<<8);}
static uint32_t get32(const uint8_t*p){uint32_t n=0;for(unsigned i=0;i<4;i++)n|=(uint32_t)p[i]<<(i*8);return n;}
static uint64_t get64(const uint8_t*p){uint64_t n=0;for(unsigned i=0;i<8;i++)n|=(uint64_t)p[i]<<(i*8);return n;}

static int id_ok(const char*id){
 if(!id)return 0;
 size_t n=strlen(id);
 if(!n||n>=SF_MODULE_ID_MAX)return 0;
 if(!((id[0]>='A'&&id[0]<='Z')||(id[0]>='a'&&id[0]<='z')||(id[0]>='0'&&id[0]<='9')))return 0;
 for(size_t i=0;i<n;i++){
  char c=id[i];
  if(!(c>='A'&&c<='Z')&&!(c>='a'&&c<='z')&&!(c>='0'&&c<='9')&&c!='.'&&c!='_'&&c!='-')return 0;
 }
 return 1;
}
static int abi_ok(const char*abi){
 if(!abi||!abi[0])return 1;
 size_t n=strlen(abi);
 if(n>=SF_ABI_TAG_MAX)return 0;
 for(size_t i=0;i<n;i++){
  char c=abi[i];
  if(!(c>='A'&&c<='Z')&&!(c>='a'&&c<='z')&&!(c>='0'&&c<='9')&&c!='.'&&c!='_'&&c!='-')return 0;
 }
 return 1;
}

void sf_pkg_state_init(SfPkgState*s){
 if(!s)return;
 memset(s,0,sizeof(*s));
}
int sf_pkg_find_module(const SfPkgState*s,const char*id){
 if(!s||!id)return SF_NOT_FOUND;
 for(unsigned i=0;i<s->module_count;i++)if(!strcmp(s->modules[i].id,id))return(int)i;
 return SF_NOT_FOUND;
}
int sf_pkg_find_app(const SfPkgState*s,const char*id){
 if(!s||!id)return SF_NOT_FOUND;
 for(unsigned i=0;i<s->app_count;i++)if(!strcmp(s->apps[i].id,id))return(int)i;
 return SF_NOT_FOUND;
}
unsigned sf_pkg_module_refs(const SfPkgState*s,unsigned index){
 unsigned refs=0;
 if(!s||index>=s->module_count)return 0;
 for(unsigned i=0;i<s->module_count;i++){
  if(i==index)continue;
  for(unsigned d=0;d<s->modules[i].dep_count;d++)if(s->modules[i].deps[d].provider==index)refs++;
 }
 for(unsigned i=0;i<s->app_count;i++)for(unsigned d=0;d<s->apps[i].req_count;d++)if(s->apps[i].reqs[d].provider==index)refs++;
 return refs;
}
/* 删除模块后，所有更大的提供者索引整体前移一位。 */
static void rebase_after_remove(SfPkgState*s,unsigned removed){
 for(unsigned i=0;i<s->module_count;i++)for(unsigned d=0;d<s->modules[i].dep_count;d++){
  uint16_t*p=&s->modules[i].deps[d].provider;
  if(*p>removed)(*p)--;
 }
 for(unsigned i=0;i<s->app_count;i++)for(unsigned d=0;d<s->apps[i].req_count;d++){
  uint16_t*p=&s->apps[i].reqs[d].provider;
  if(*p!=SF_PKG_SYSTEM_PROVIDER&&*p>removed)(*p)--;
 }
}
int sf_pkg_add_module(SfPkgState*s,const SfInstalledModule*m,const char dep_ids[SF_MODULE_DEPS_MAX][SF_MODULE_ID_MAX]){
 if(!s||!m||!id_ok(m->id))return SF_INVALID;
 if(s->module_count>=SF_MODULE_INSTALLED_MAX)return SF_NO_SPACE;
 if(m->dep_count>SF_MODULE_DEPS_MAX||m->origin>SF_ORIGIN_AUTO)return SF_INVALID;
 if(sf_pkg_find_module(s,m->id)>=0)return SF_INVALID;
 SfInstalledModule record=*m;
 for(unsigned d=0;d<record.dep_count;d++){
  if(!dep_ids||!dep_ids[d][0])return SF_INVALID;
  int p=sf_pkg_find_module(s,dep_ids[d]);
  if(p<0||(unsigned)p==s->module_count)return SF_DEPENDENCY;
  if(!strcmp(dep_ids[d],m->id))return SF_DEPENDENCY;
  for(unsigned j=0;j<d;j++)if(!strcmp(dep_ids[d],dep_ids[j]))return SF_INVALID;
  record.deps[d].provider=(uint16_t)p;
  if(!sf_pkg_range_contains(&record.deps[d].range,s->modules[p].version,s->modules[p].abi))return SF_DEPENDENCY;
 }
 s->modules[s->module_count]=record;
 s->module_count++;
 return 0;
}
int sf_pkg_remove_module(SfPkgState*s,const char*id){
 int found=sf_pkg_find_module(s,id);
 if(found<0)return SF_NOT_FOUND;
 unsigned i=(unsigned)found;
 if(s->modules[i].origin==SF_ORIGIN_SYSTEM)return SF_DENIED;
 if(s->modules[i].flags&SF_MODULE_F_PINNED)return SF_DENIED;
 if(sf_pkg_module_refs(s,i))return SF_DEPENDENCY;
 for(unsigned j=i+1;j<s->module_count;j++)s->modules[j-1]=s->modules[j];
 s->module_count--;
 memset(&s->modules[s->module_count],0,sizeof(s->modules[0]));
 rebase_after_remove(s,i);
 return 0;
}
int sf_pkg_add_app(SfPkgState*s,const SfInstalledApp*a){
 if(!s||!a||!id_ok(a->id))return SF_INVALID;
 if(s->app_count>=SF_APP_MAX)return SF_NO_SPACE;
 if(a->kind>SF_APP_KIND_LINUX||a->payload>SF_APP_PAYLOAD_ROOTFS||a->req_count>SF_APP_REQS_MAX)return SF_INVALID;
 if(sf_pkg_find_app(s,a->id)>=0)return SF_INVALID;
 for(unsigned d=0;d<a->req_count;d++){
  uint16_t p=a->reqs[d].provider;
  if(p!=SF_PKG_SYSTEM_PROVIDER&&p>=s->module_count)return SF_DEPENDENCY;
  for(unsigned j=0;j<d;j++)if(a->reqs[j].provider==p&&p!=SF_PKG_SYSTEM_PROVIDER)return SF_INVALID;
  if(p!=SF_PKG_SYSTEM_PROVIDER&&!sf_pkg_range_contains(&a->reqs[d].range,s->modules[p].version,s->modules[p].abi))return SF_DEPENDENCY;
 }
 s->apps[s->app_count]=*a;
 s->app_count++;
 return 0;
}
int sf_pkg_remove_app(SfPkgState*s,const char*id){
 int found=sf_pkg_find_app(s,id);
 if(found<0)return SF_NOT_FOUND;
 unsigned i=(unsigned)found;
 for(unsigned j=i+1;j<s->app_count;j++)s->apps[j-1]=s->apps[j];
 s->app_count--;
 memset(&s->apps[s->app_count],0,sizeof(s->apps[0]));
 return 0;
}
static int dep_valid(const SfModuleDep*d,unsigned owner,unsigned modules){
 if(!d||d->provider>=modules||d->provider==owner)return 0;
 if(!abi_ok(d->range.abi))return 0;
 if(!sf_pkg_range_any(&d->range))return 0;
 return 1;
}
int sf_pkg_state_check(const SfPkgState*s){
 if(!s||s->module_count>SF_MODULE_INSTALLED_MAX||s->app_count>SF_APP_MAX)return SF_BAD_FORMAT;
 for(unsigned i=0;i<s->module_count;i++){
  const SfInstalledModule*m=&s->modules[i];
  if(!id_ok(m->id)||!abi_ok(m->abi)||m->dep_count>SF_MODULE_DEPS_MAX||m->origin>SF_ORIGIN_AUTO)return SF_BAD_FORMAT;
  if(sf_pkg_find_module(s,m->id)!=(int)i)return SF_BAD_FORMAT;
  for(unsigned d=0;d<m->dep_count;d++){
   if(!dep_valid(&m->deps[d],i,s->module_count))return SF_BAD_FORMAT;
   for(unsigned j=0;j<d;j++)if(m->deps[j].provider==m->deps[d].provider)return SF_BAD_FORMAT;
   const SfInstalledModule*p=&s->modules[m->deps[d].provider];
   if(!sf_pkg_range_contains(&m->deps[d].range,p->version,p->abi))return SF_DEPENDENCY;
  }
 }
 for(unsigned i=0;i<s->app_count;i++){
  const SfInstalledApp*a=&s->apps[i];
  if(!id_ok(a->id)||a->kind>SF_APP_KIND_LINUX||a->payload>SF_APP_PAYLOAD_ROOTFS||a->req_count>SF_APP_REQS_MAX)return SF_BAD_FORMAT;
  if(sf_pkg_find_app(s,a->id)!=(int)i)return SF_BAD_FORMAT;
  for(unsigned d=0;d<a->req_count;d++){
   uint16_t p=a->reqs[d].provider;
   if(!abi_ok(a->reqs[d].range.abi)||!sf_pkg_range_any(&a->reqs[d].range))return SF_BAD_FORMAT;
   if(p==SF_PKG_SYSTEM_PROVIDER)continue;
   if(p>=s->module_count)return SF_BAD_FORMAT;
   if(!sf_pkg_range_contains(&a->reqs[d].range,s->modules[p].version,s->modules[p].abi))return SF_DEPENDENCY;
  }
 }
 /* 依赖环：颜色标记 DFS；模块数有界，递归深度同样有界。 */
 uint8_t mark[SF_MODULE_INSTALLED_MAX]={0};
 for(unsigned start=0;start<s->module_count;start++){
  if(mark[start])continue;
  unsigned stack[SF_MODULE_INSTALLED_MAX],depth=0;
  stack[depth++]=start;
  while(depth){
   unsigned v=stack[depth-1];
   if(mark[v]==0){
    mark[v]=1;
    for(unsigned d=0;d<s->modules[v].dep_count;d++){
     unsigned p=s->modules[v].deps[d].provider;
     if(mark[p]==1)return SF_DEPENDENCY;
     if(mark[p]==0){if(depth>=SF_MODULE_INSTALLED_MAX)return SF_DEPENDENCY;stack[depth++]=p;}
    }
   }else{mark[v]=2;depth--;}
  }
 }
 return SF_OK;
}

/* ---------------- 快照编解码 ---------------- */
#define ENCODE_NEED(n) do{if(used+(uint64_t)(n)>capacity)return SF_NO_SPACE;}while(0)
static int put_text(uint8_t*out,size_t capacity,uint32_t*used,const char*text){
 size_t n=strlen(text);
 if(!n||n>=SF_MODULE_ID_MAX)return SF_BAD_FORMAT;
 if(*used+n+1>capacity)return SF_NO_SPACE;
 out[(*used)++]=(uint8_t)n;
 memcpy(out+*used,text,n);
 *used+=(uint32_t)n;
 return 0;
}
static int put_abi(uint8_t*out,size_t capacity,uint32_t*used,const char*abi){
 size_t n=strlen(abi);
 if(n>=SF_ABI_TAG_MAX)return SF_BAD_FORMAT;
 if(*used+n+1>capacity)return SF_NO_SPACE;
 out[(*used)++]=(uint8_t)n;
 memcpy(out+*used,abi,n);
 *used+=(uint32_t)n;
 return 0;
}
static int put_range(uint8_t*out,size_t capacity,uint32_t*used,const SfModuleRange*r){
 if(*used+24>capacity)return SF_NO_SPACE;
 for(unsigned i=0;i<3;i++)put32(out+*used+i*4,r->min_version[i]);
 *used+=12;
 for(unsigned i=0;i<3;i++)put32(out+*used+i*4,r->max_version[i]);
 *used+=12;
 return put_abi(out,capacity,used,r->abi);
}
static int get_text(const uint8_t*in,size_t bytes,uint32_t*used,char*out,size_t capacity){
 if(*used>=bytes)return SF_BAD_FORMAT;
 uint32_t n=in[(*used)++];
 if(!n||n>=capacity||*used+n>bytes)return SF_BAD_FORMAT;
 memset(out,0,capacity);
 memcpy(out,in+*used,n);
 *used+=n;
 return id_ok(out)?0:SF_BAD_FORMAT;
}
static int get_abi(const uint8_t*in,size_t bytes,uint32_t*used,char*out){
 if(*used>=bytes)return SF_BAD_FORMAT;
 uint32_t n=in[(*used)++];
 if(n>=SF_ABI_TAG_MAX||*used+n>bytes)return SF_BAD_FORMAT;
 memset(out,0,SF_ABI_TAG_MAX);
 memcpy(out,in+*used,n);
 *used+=n;
 return abi_ok(out)?0:SF_BAD_FORMAT;
}
static int get_range(const uint8_t*in,size_t bytes,uint32_t*used,SfModuleRange*r){
 if(*used+24>bytes)return SF_BAD_FORMAT;
 for(unsigned i=0;i<3;i++)r->min_version[i]=get32(in+*used+i*4);
 *used+=12;
 for(unsigned i=0;i<3;i++)r->max_version[i]=get32(in+*used+i*4);
 *used+=12;
 return get_abi(in,bytes,used,r->abi);
}
int sf_pkg_state_encode(const SfPkgState*s,uint8_t*out,size_t capacity,uint32_t*bytes){
 if(!s||!out||!bytes)return SF_INVALID;
 if(sf_pkg_state_check(s))return SF_BAD_FORMAT;
 if(capacity<PKG_HEADER+32)return SF_NO_SPACE;
 memset(out,0,PKG_HEADER);
 memcpy(out,PKG_MAGIC,8);
 put32(out+8,PKG_VERSION);
 put64(out+12,s->generation);
 put16(out+20,s->module_count);
 put16(out+22,s->app_count);
 uint32_t used=PKG_HEADER;
 for(unsigned i=0;i<s->module_count;i++){
  const SfInstalledModule*m=&s->modules[i];
  int r=put_text(out,capacity,&used,m->id);if(r)return r;
  r=put_abi(out,capacity,&used,m->abi);if(r)return r;
  ENCODE_NEED(12+2+32+1);
  for(unsigned v=0;v<3;v++)put32(out+used+v*4,m->version[v]);
  used+=12;
  out[used++]=(uint8_t)m->origin;
  out[used++]=(uint8_t)m->flags;
  memcpy(out+used,m->digest,32);used+=32;
  out[used++]=m->dep_count;
  for(unsigned d=0;d<m->dep_count;d++){
   ENCODE_NEED(2);
   put16(out+used,m->deps[d].provider);used+=2;
   r=put_range(out,capacity,&used,&m->deps[d].range);if(r)return r;
  }
 }
 for(unsigned i=0;i<s->app_count;i++){
  const SfInstalledApp*a=&s->apps[i];
  int r=put_text(out,capacity,&used,a->id);if(r)return r;
  ENCODE_NEED(12+2+4+1+64+1);
  for(unsigned v=0;v<3;v++)put32(out+used+v*4,a->version[v]);
  used+=12;
  out[used++]=(uint8_t)a->kind;
  out[used++]=(uint8_t)a->payload;
  put32(out+used,a->generation);used+=4;
  out[used++]=(uint8_t)a->flags;
  memcpy(out+used,a->installer_digest,32);used+=32;
  memcpy(out+used,a->runtime_digest,32);used+=32;
  out[used++]=a->req_count;
  for(unsigned d=0;d<a->req_count;d++){
   ENCODE_NEED(2);
   put16(out+used,a->reqs[d].provider);used+=2;
   r=put_range(out,capacity,&used,&a->reqs[d].range);if(r)return r;
  }
 }
 if(used+32>capacity)return SF_NO_SPACE;
 sf_sha256(out+used,out,used);
 used+=32;
 *bytes=used;
 return 0;
}
int sf_pkg_state_decode(SfPkgState*s,const uint8_t*in,size_t bytes){
 if(!s||!in)return SF_INVALID;
 if(bytes<PKG_HEADER+32||bytes>SF_PKG_STATE_BYTES)return SF_BAD_FORMAT;
 if(memcmp(in,PKG_MAGIC,8)||get32(in+8)!=PKG_VERSION)return SF_BAD_FORMAT;
 uint8_t hash[32];sf_sha256(hash,in,bytes-32);
 if(memcmp(hash,in+bytes-32,32))return SF_BAD_FORMAT;
 SfPkgState state;memset(&state,0,sizeof(state));
 state.generation=get64(in+12);
 state.module_count=get16(in+20);
 state.app_count=get16(in+22);
 if(state.module_count>SF_MODULE_INSTALLED_MAX||state.app_count>SF_APP_MAX)return SF_BAD_FORMAT;
 uint32_t used=PKG_HEADER,limit=(uint32_t)bytes-32;
 for(unsigned i=0;i<state.module_count;i++){
  SfInstalledModule*m=&state.modules[i];
  int r=get_text(in,limit,&used,m->id,sizeof(m->id));if(r)return r;
  r=get_abi(in,limit,&used,m->abi);if(r)return r;
  if(used+12+2+32+1>limit)return SF_BAD_FORMAT;
  for(unsigned v=0;v<3;v++)m->version[v]=get32(in+used+v*4);
  used+=12;
  m->origin=in[used++];m->flags=in[used++];
  memcpy(m->digest,in+used,32);used+=32;
  m->dep_count=in[used++];
  if(m->dep_count>SF_MODULE_DEPS_MAX||m->origin>SF_ORIGIN_AUTO)return SF_BAD_FORMAT;
  for(unsigned d=0;d<m->dep_count;d++){
   if(used+2>limit)return SF_BAD_FORMAT;
   m->deps[d].provider=(uint16_t)get16(in+used);used+=2;
   r=get_range(in,limit,&used,&m->deps[d].range);if(r)return r;
  }
 }
 for(unsigned i=0;i<state.app_count;i++){
  SfInstalledApp*a=&state.apps[i];
  int r=get_text(in,limit,&used,a->id,sizeof(a->id));if(r)return r;
  if(used+12+2+4+1+64+1>limit)return SF_BAD_FORMAT;
  for(unsigned v=0;v<3;v++)a->version[v]=get32(in+used+v*4);
  used+=12;
  a->kind=in[used++];a->payload=in[used++];
  a->generation=get32(in+used);used+=4;
  a->flags=in[used++];
  memcpy(a->installer_digest,in+used,32);used+=32;
  memcpy(a->runtime_digest,in+used,32);used+=32;
  a->req_count=in[used++];
  if(a->req_count>SF_APP_REQS_MAX)return SF_BAD_FORMAT;
  for(unsigned d=0;d<a->req_count;d++){
   if(used+2>limit)return SF_BAD_FORMAT;
   a->reqs[d].provider=(uint16_t)get16(in+used);used+=2;
   r=get_range(in,limit,&used,&a->reqs[d].range);if(r)return r;
  }
 }
 if(used!=limit)return SF_BAD_FORMAT;
 int r=sf_pkg_state_check(&state);
 if(r)return r;
 *s=state;
 return 0;
}
