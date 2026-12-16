#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pkg.h"
#include "pkg_manager.h"
#include "install_package.h"
#include "package.h"
#include "monocypher-ed25519.h"
static unsigned checks;
#define CHECK(c) do{checks++;if(!(c)){fprintf(stderr,"PKG FAIL line %d: %s\n",__LINE__,#c);return 1;}}while(0)

static void range_any(SfModuleRange*r){
 memset(r,0,sizeof(*r));
 for(unsigned i=0;i<3;i++)r->max_version[i]=0xffffffffu;
}
static void range_set(SfModuleRange*r,unsigned lo,unsigned hi){
 memset(r,0,sizeof(*r));
 r->min_version[0]=lo;r->min_version[1]=0;r->min_version[2]=0;
 if(hi==0xffffffffu)for(unsigned i=0;i<3;i++)r->max_version[i]=0xffffffffu;
 else{r->max_version[0]=hi;r->max_version[1]=0;r->max_version[2]=0;}
}
static int add_module(SfPkgState*s,const char*id,unsigned version,const char*abi,uint32_t origin,const char**deps,unsigned dep_count){
 SfInstalledModule m;memset(&m,0,sizeof(m));
 memcpy(m.id,id,strlen(id));
 if(abi)memcpy(m.abi,abi,strlen(abi));
 m.version[0]=version;m.origin=origin;m.dep_count=(uint8_t)dep_count;
 for(unsigned i=0;i<dep_count;i++)range_any(&m.deps[i].range);
 for(unsigned i=0;i<32;i++)m.digest[i]=(uint8_t)(id[0]+i+version);
 char dep_ids[SF_MODULE_DEPS_MAX][SF_MODULE_ID_MAX];memset(dep_ids,0,sizeof(dep_ids));
 for(unsigned i=0;i<dep_count;i++)memcpy(dep_ids[i],deps[i],strlen(deps[i]));
 return sf_pkg_add_module(s,&m,dep_ids);
}
static int add_app(SfPkgState*s,const char*id,unsigned version,const char**reqs,unsigned req_count){
 SfInstalledApp a;memset(&a,0,sizeof(a));
 memcpy(a.id,id,strlen(id));
 a.version[0]=version;a.kind=SF_APP_KIND_NATIVE;a.payload=SF_APP_PAYLOAD_SFK;
 a.req_count=(uint8_t)req_count;
 for(unsigned i=0;i<32;i++){a.installer_digest[i]=(uint8_t)(i+1);a.runtime_digest[i]=(uint8_t)(i+2);}
 for(unsigned i=0;i<req_count;i++){
  int p=sf_pkg_find_module(s,reqs[i]);
  if(p<0)return SF_DEPENDENCY;
  a.reqs[i].provider=(uint16_t)p;
  range_any(&a.reqs[i].range);
 }
 return sf_pkg_add_app(s,&a);
}

static int versions(void){
 uint32_t v[3],w[3];
 CHECK(!sf_pkg_version_parse(v,"1.2.3")&&v[0]==1&&v[1]==2&&v[2]==3);
 CHECK(sf_pkg_version_parse(v,"01.2.3")==SF_INVALID);
 CHECK(sf_pkg_version_parse(v,"1.2")==SF_INVALID);
 CHECK(sf_pkg_version_parse(v,"1.2.3.4")==SF_INVALID);
 CHECK(sf_pkg_version_parse(v,"4294967296.0.0")==SF_INVALID);
 CHECK(!sf_pkg_version_parse(w,"4294967295.0.0"));
 CHECK(sf_pkg_version_compare(v,w)<0);
 SfModuleRange range;range_set(&range,1,3);
 CHECK(!sf_pkg_version_parse(v,"1.0.0")&&sf_pkg_range_contains(&range,v,0));
 CHECK(!sf_pkg_version_parse(v,"3.0.0")&&!sf_pkg_range_contains(&range,v,0));
 CHECK(!sf_pkg_version_parse(v,"2.5.0")&&sf_pkg_range_contains(&range,v,0));
 SfModuleRange abi;range_any(&abi);memcpy(abi.abi,"libsf-posix-1",13);
 CHECK(sf_pkg_range_contains(&abi,v,"libsf-posix-1")&&!sf_pkg_range_contains(&abi,v,"other"));
 SfModuleRange other;range_set(&other,3,4);
 CHECK(sf_pkg_range_intersect(&range,&other)==SF_DEPENDENCY);
 range_set(&range,1,3);range_set(&other,2,3);
 CHECK(!sf_pkg_range_intersect(&range,&other)&&range.min_version[0]==2&&range.max_version[0]==3);
 return 0;
}

static int registry(void){
 SfPkgState s;sf_pkg_state_init(&s);
 CHECK(!add_module(&s,"org.test.a",1,"libx",SF_ORIGIN_AUTO,0,0));
 CHECK(!add_module(&s,"org.test.b",1,0,SF_ORIGIN_AUTO,(const char*[]){"org.test.a"},1));
 CHECK(!add_module(&s,"org.test.c",1,0,SF_ORIGIN_AUTO,(const char*[]){"org.test.a"},1));
 CHECK(!add_app(&s,"org.test.app",1,(const char*[]){"org.test.a","org.test.b"},2));
 CHECK(sf_pkg_module_refs(&s,0)==3);
 CHECK(sf_pkg_remove_module(&s,"org.test.a")==SF_DEPENDENCY);
 CHECK(!sf_pkg_remove_app(&s,"org.test.app"));
 CHECK(sf_pkg_module_refs(&s,0)==2);
 CHECK(!sf_pkg_remove_module(&s,"org.test.b"));
 CHECK(sf_pkg_module_refs(&s,0)==1);
 CHECK(!sf_pkg_remove_module(&s,"org.test.c"));
 CHECK(!sf_pkg_state_check(&s));
 char orphans[SF_PKG_PLAN_MODULES][SF_MODULE_ID_MAX];unsigned count=0;
 CHECK(!sf_pkg_collect_orphans(&s,orphans,&count)&&count==1&&!strcmp(orphans[0],"org.test.a"));
 CHECK(s.module_count==0&&s.app_count==0);
 /* MANUAL 与 PINNED 不被自动清理。 */
 CHECK(!add_module(&s,"org.test.m",1,0,SF_ORIGIN_MANUAL,0,0));
 CHECK(!add_module(&s,"org.test.p",1,0,SF_ORIGIN_AUTO,0,0));
 s.modules[1].flags|=SF_MODULE_F_PINNED;
 CHECK(!sf_pkg_collect_orphans(&s,orphans,&count)&&count==0);
 CHECK(sf_pkg_remove_module(&s,"org.test.p")==SF_DENIED);
 /* 系统模块不在注册表内，删除请求必然找不到。 */
 CHECK(sf_pkg_remove_module(&s,"org.spiritfox.init")==SF_NOT_FOUND);
 return 0;
}

static int encode_decode(void){
 SfPkgState s;sf_pkg_state_init(&s);s.generation=7;
 CHECK(!add_module(&s,"org.test.a",2,"libx",SF_ORIGIN_MANUAL,0,0));
 CHECK(!add_module(&s,"org.test.b",3,0,SF_ORIGIN_AUTO,(const char*[]){"org.test.a"},1));
 CHECK(!add_app(&s,"org.test.app",4,(const char*[]){"org.test.b"},1));
 uint8_t buffer[SF_PKG_STATE_BYTES];uint32_t bytes=0;
 CHECK(!sf_pkg_state_encode(&s,buffer,sizeof(buffer),&bytes)&&bytes<SF_PKG_STATE_BYTES);
 SfPkgState copy;
 CHECK(!sf_pkg_state_decode(&copy,buffer,bytes));
 CHECK(copy.generation==7&&copy.module_count==2&&copy.app_count==1);
 CHECK(!strcmp(copy.modules[1].id,"org.test.b")&&copy.modules[1].deps[0].provider==0);
 CHECK(!strcmp(copy.apps[0].id,"org.test.app")&&copy.apps[0].reqs[0].provider==1);
 buffer[0]^=1;CHECK(sf_pkg_state_decode(&copy,buffer,bytes)==SF_BAD_FORMAT);buffer[0]^=1;
 buffer[bytes-1]^=1;CHECK(sf_pkg_state_decode(&copy,buffer,bytes)==SF_BAD_FORMAT);buffer[bytes-1]^=1;
 buffer[20]=(uint8_t)(SF_MODULE_INSTALLED_MAX+1);CHECK(sf_pkg_state_decode(&copy,buffer,bytes)==SF_BAD_FORMAT);
 uint32_t tiny=0;CHECK(sf_pkg_state_encode(&s,buffer,16,&tiny)==SF_NO_SPACE);
 return 0;
}


typedef struct {
 SfModuleCandidate items[8];
 unsigned count;
 const char* system_ids[4];
 unsigned system_count;
} FakeRepo;
static int fake_lookup(void*ctx,const char*id,const SfModuleRange*range,SfModuleCandidate*out){
 FakeRepo*r=ctx;
 for(unsigned i=0;i<r->system_count;i++)if(!strcmp(r->system_ids[i],id))return SF_PKG_LOOKUP_SYSTEM;
 for(unsigned i=0;i<r->count;i++)if(!strcmp(r->items[i].record.id,id)){
  if(!sf_pkg_range_contains(range,r->items[i].record.version,r->items[i].record.abi))return SF_PKG_LOOKUP_MISS;
  *out=r->items[i];return SF_PKG_LOOKUP_REPO;
 }
 return SF_PKG_LOOKUP_MISS;
}
static void fake_add(FakeRepo*r,const char*id,unsigned version,const char**deps,unsigned count){
 SfModuleCandidate*c=&r->items[r->count++];memset(c,0,sizeof(*c));
 memcpy(c->record.id,id,strlen(id));c->record.version[0]=version;
 c->record.dep_count=(uint8_t)count;
 for(unsigned i=0;i<32;i++)c->record.digest[i]=(uint8_t)(id[strlen(id)-1]+i);
 for(unsigned i=0;i<count;i++){
  memcpy(c->dep_ids[i],deps[i],strlen(deps[i]));
  range_any(&c->record.deps[i].range);
 }
}
static int resolver(void){
 FakeRepo repo;memset(&repo,0,sizeof(repo));
 fake_add(&repo,"org.test.a",1,(const char*[]){"org.test.b","org.test.c"},2);
 fake_add(&repo,"org.test.b",1,(const char*[]){"org.test.d"},1);
 fake_add(&repo,"org.test.c",1,(const char*[]){"org.test.d"},1);
 fake_add(&repo,"org.test.d",1,0,0);
 SfPkgRepository repository={&repo,fake_lookup};
 SfPkgState state;sf_pkg_state_init(&state);
 SfPkgPlan plan;sf_pkg_plan_init(&plan,&state);
 SfModuleReq top;memset(&top,0,sizeof(top));memcpy(top.id,"org.test.a",11);range_any(&top.range);
 CHECK(!sf_pkg_resolve_modules(&plan,&repository,&top,1,SF_ORIGIN_MANUAL));
 CHECK(plan.target.module_count==4&&plan.added_count==4&&plan.artifact_count==4);
 int a=sf_pkg_find_module(&plan.target,"org.test.a");
 int b=sf_pkg_find_module(&plan.target,"org.test.b");
 int c=sf_pkg_find_module(&plan.target,"org.test.c");
 int d=sf_pkg_find_module(&plan.target,"org.test.d");
 CHECK(a>=0&&b>=0&&c>=0&&d>=0);
 CHECK(plan.target.modules[a].origin==SF_ORIGIN_MANUAL);
 CHECK(plan.target.modules[b].origin==SF_ORIGIN_AUTO&&plan.target.modules[d].origin==SF_ORIGIN_AUTO);
 CHECK(plan.target.modules[b].deps[0].provider==d&&plan.target.modules[c].deps[0].provider==d);
 CHECK(plan.target.generation==1);
 /* 已安装的共享模块复用，不重复写包。 */
 SfPkgState installed;sf_pkg_state_init(&installed);
 CHECK(!add_module(&installed,"org.test.d",1,0,SF_ORIGIN_MANUAL,0,0));
 SfPkgPlan reuse;sf_pkg_plan_init(&reuse,&installed);
 CHECK(!sf_pkg_resolve_modules(&reuse,&repository,&top,1,SF_ORIGIN_MANUAL));
 CHECK(reuse.target.module_count==4&&reuse.added_count==3);
 CHECK(reuse.target.modules[sf_pkg_find_module(&reuse.target,"org.test.d")].origin==SF_ORIGIN_MANUAL);
 /* 系统基线满足 AUTO 依赖；显式安装系统模块被拒绝。 */
 FakeRepo sys;memset(&sys,0,sizeof(sys));sys.system_ids[sys.system_count++]="org.test.s";
 SfPkgRepository system={&sys,fake_lookup};
 SfPkgPlan autoplan;sf_pkg_plan_init(&autoplan,&state);
 SfModuleReq sreq;memset(&sreq,0,sizeof(sreq));memcpy(sreq.id,"org.test.s",10);range_any(&sreq.range);
 CHECK(!sf_pkg_resolve_modules(&autoplan,&system,&sreq,1,SF_ORIGIN_AUTO)&&autoplan.target.module_count==0);
 SfPkgPlan manual;sf_pkg_plan_init(&manual,&state);
 CHECK(sf_pkg_resolve_modules(&manual,&system,&sreq,1,SF_ORIGIN_MANUAL)==SF_DENIED);
 /* 版本交集为空的菱形冲突。 */
 FakeRepo conflict;memset(&conflict,0,sizeof(conflict));
 fake_add(&conflict,"org.test.a",1,(const char*[]){"org.test.b","org.test.c"},2);
 fake_add(&conflict,"org.test.b",1,(const char*[]){"org.test.m"},1);
 fake_add(&conflict,"org.test.c",1,(const char*[]){"org.test.m"},1);
 fake_add(&conflict,"org.test.m",1,0,0);
 conflict.items[1].record.deps[0].range.min_version[0]=1;
 conflict.items[1].record.deps[0].range.max_version[0]=2;
 conflict.items[2].record.deps[0].range.min_version[0]=2;
 conflict.items[2].record.deps[0].range.max_version[0]=3;
 SfPkgRepository conflicting={&conflict,fake_lookup};
 SfPkgPlan clash;sf_pkg_plan_init(&clash,&state);
 SfModuleReq areq;memset(&areq,0,sizeof(areq));memcpy(areq.id,"org.test.a",11);range_any(&areq.range);
 CHECK(sf_pkg_resolve_modules(&clash,&conflicting,&areq,1,SF_ORIGIN_MANUAL)==SF_DEPENDENCY);
 /* 缺失依赖与依赖环。 */
 SfModuleReq missing;memset(&missing,0,sizeof(missing));memcpy(missing.id,"org.test.none",14);range_any(&missing.range);
 SfPkgPlan noplan;sf_pkg_plan_init(&noplan,&state);
 CHECK(sf_pkg_resolve_modules(&noplan,&repository,&missing,1,SF_ORIGIN_MANUAL)==SF_DEPENDENCY);
 FakeRepo cyclic;memset(&cyclic,0,sizeof(cyclic));
 fake_add(&cyclic,"org.test.x",1,(const char*[]){"org.test.y"},1);
 fake_add(&cyclic,"org.test.y",1,(const char*[]){"org.test.x"},1);
 SfPkgRepository cycle={&cyclic,fake_lookup};
 SfModuleReq xreq;memset(&xreq,0,sizeof(xreq));memcpy(xreq.id,"org.test.x",11);range_any(&xreq.range);
 SfPkgPlan cyc;sf_pkg_plan_init(&cyc,&state);
 CHECK(sf_pkg_resolve_modules(&cyc,&cycle,&xreq,1,SF_ORIGIN_MANUAL)==SF_DEPENDENCY);
 return 0;
}

/* ---- CBOR 构造：键按规范序排列 ---- */
static uint8_t* cbor_head(uint8_t*p,unsigned major,size_t n){
 if(n<24){*p++=(uint8_t)(major*32+n);return p;}
 if(n<256){*p++=(uint8_t)(major*32+24);*p++=(uint8_t)n;return p;}
 if(n<65536){*p++=(uint8_t)(major*32+25);*p++=(uint8_t)(n>>8);*p++=(uint8_t)n;return p;}
 *p++=(uint8_t)(major*32+26);*p++=(uint8_t)(n>>24);*p++=(uint8_t)(n>>16);*p++=(uint8_t)(n>>8);*p++=(uint8_t)n;return p;
}
static uint8_t* cbor_text(uint8_t*p,const char*s){size_t n=strlen(s);p=cbor_head(p,3,n);memcpy(p,s,n);return p+n;}
static uint8_t* cbor_array(uint8_t*p,unsigned n){return cbor_head(p,4,n);}
static uint8_t* cbor_map(uint8_t*p,unsigned n){return cbor_head(p,5,n);}

static size_t installer_manifest(uint8_t*out,const char*app,const char*requires_id){
 uint8_t*p=out;
 p=cbor_map(p,4);
 p=cbor_text(p,"app_id");p=cbor_text(p,app);
 p=cbor_text(p,"version");p=cbor_text(p,"1.0.0");
 p=cbor_text(p,"requires");
 if(requires_id){
  p=cbor_array(p,1);p=cbor_map(p,1);
  p=cbor_text(p,"module_id");p=cbor_text(p,requires_id);
 }else p=cbor_array(p,0);
 p=cbor_text(p,"runtime_id");p=cbor_text(p,"org.spiritfox.native");
 return(size_t)(p-out);
}
static void put32(uint8_t*p,uint32_t v){for(unsigned i=0;i<4;i++)p[i]=(uint8_t)(v>>(i*8));}
static void put64(uint8_t*p,uint64_t v){for(unsigned i=0;i<8;i++)p[i]=(uint8_t)(v>>(i*8));}
static size_t installer(uint8_t*out,const char*app,const char*requires_id,const uint8_t*payload,size_t payload_bytes,const uint8_t*pub,const uint8_t*secret){
 uint8_t manifest[512];size_t mlen=installer_manifest(manifest,app,requires_id);
 size_t total=SF_INSTALLER_HEADER_BYTES+mlen+payload_bytes+SF_INSTALLER_SIGNATURE_BYTES;
 memset(out,0,total);
 memcpy(out,SF_INSTALLER_MAGIC_SFI,8);
 put32(out+8,1);put32(out+12,SF_INSTALLER_HEADER_BYTES);put64(out+16,total);
 put32(out+24,(uint32_t)mlen);put32(out+28,(uint32_t)payload_bytes);
 uint8_t hash[32];
 sf_sha256(hash,pub,32);memcpy(out+40,hash,32);
 sf_sha256(hash,payload,payload_bytes);memcpy(out+72,hash,32);
 sf_sha256(hash,manifest,mlen);memcpy(out+104,hash,32);
 memcpy(out+SF_INSTALLER_HEADER_BYTES,manifest,mlen);
 memcpy(out+SF_INSTALLER_HEADER_BYTES+mlen,payload,payload_bytes);
 if(secret)crypto_ed25519_sign(out+total-64,secret,out,total-64);
 return total;
}

static int installer_format(void){
 uint8_t seed[32];for(unsigned i=0;i<32;i++)seed[i]=(uint8_t)i;
 uint8_t secret[64],pub[32];crypto_ed25519_key_pair(secret,pub,seed);
 static const uint8_t payload[8]={'p','a','y','l','o','a','d',0};
 uint8_t package[1024];
 size_t bytes=installer(package,"org.test.hello","org.test.dep",payload,sizeof(payload),pub,secret);
 SfInstaller in;CHECK(!sf_installer_parse(&in,package,bytes)&&in.kind==SF_PKG_FILE_SFI);
 CHECK(in.manifest_bytes>0&&in.payload_bytes==sizeof(payload));
 char id[64];CHECK(!sf_installer_text(&in,"app_id",id,sizeof(id))&&!strcmp(id,"org.test.hello"));
 SfManifestRequirement reqs[4];
 CHECK(sf_installer_requires(&in,reqs,4)==1&&!strcmp(reqs[0].module_id,"org.test.dep"));
 SfTrustKey key;memset(&key,0,sizeof(key));memcpy(key.public_key,pub,32);key.usage=SF_TRUST_APP;
 SfTrustStore trust={&key,1};
 CHECK(!sf_installer_verify(&in,&trust));
 key.usage=SF_TRUST_MODULE;CHECK(sf_installer_verify(&in,&trust)==SF_DENIED);
 key.usage=SF_TRUST_APP;key.revoked=1;CHECK(sf_installer_verify(&in,&trust)==SF_REVOKED);
 key.revoked=0;
 size_t payload_at=SF_INSTALLER_HEADER_BYTES+in.manifest_bytes;
 package[payload_at]^=1;CHECK(sf_installer_parse(&in,package,bytes)==SF_BAD_FORMAT);
 package[payload_at]^=1;
 CHECK(!sf_installer_parse(&in,package,bytes));
 package[bytes-1]^=1;CHECK(sf_installer_verify(&in,&trust)==SF_BAD_SIGNATURE);
 return 0;
}

static int rootfs(void){
 uint8_t archive[512];uint8_t*p=archive;
 /* dir usr */
 const char*dir="usr";uint16_t n=(uint16_t)strlen(dir);
 *p++=(uint8_t)n;*p++=(uint8_t)(n>>8);memcpy(p,dir,n);p+=n;
 *p++=SF_ROOTFS_DIR;*p++=0;*p++=0xed;*p++=0x01;*p++=0;*p++=0;*p++=0;*p++=0;
 for(unsigned i=0;i<32;i++)*p++=0;
 /* file usr/x */
 const char*file="usr/x";const char*data="hello";n=(uint16_t)strlen(file);
 *p++=(uint8_t)n;*p++=(uint8_t)(n>>8);memcpy(p,file,n);p+=n;
 *p++=SF_ROOTFS_FILE;*p++=0;*p++=0xa4;*p++=0x01;uint32_t len=(uint32_t)strlen(data);
 *p++=(uint8_t)len;*p++=(uint8_t)(len>>8);*p++=(uint8_t)(len>>16);*p++=(uint8_t)(len>>24);
 uint8_t hash[32];sf_sha256(hash,(const uint8_t*)data,len);memcpy(p,hash,32);p+=32;
 memcpy(p,data,len);p+=len;
 *p++=0;*p++=0;
 unsigned entries=0;
 CHECK(!sf_rootfs_validate(archive,(uint32_t)(p-archive),&entries)&&entries==2);
 /* 路径穿越与重复项拒绝。 */
 uint8_t bad[512];memcpy(bad,archive,(size_t)(p-archive));
 memcpy(bad+45+2,"../x",4);
 CHECK(sf_rootfs_validate(bad,(uint32_t)(p-archive),&entries)==SF_BAD_FORMAT);
 bad[45+2]='u';bad[45+3]='s';bad[45+4]='r';
 CHECK(!sf_rootfs_validate(bad,(uint32_t)(p-archive),&entries));
 bad[45+2+32]^=1;
 CHECK(sf_rootfs_validate(bad,(uint32_t)(p-archive),&entries)==SF_BAD_FORMAT);
 return 0;
}

int main(void){
 if(versions()||registry()||encode_decode()||resolver()||installer_format()||rootfs())return 1;
 printf("PKG PASS: %u checks; registry edges, version ranges, install closure, orphan cleanup, installer signature and rootfs bounds\n",checks);
 return 0;
}
