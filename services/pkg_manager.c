/* 模块管理器与应用管理器：把已认证的包转换为有界的安装/卸载计划。
 * 失败路径不修改输入状态；计划整体由调用方提交或丢弃。 */
#include "pkg_manager.h"
#include "package.h"

static int range_any(SfModuleRange*range){
 memset(range,0,sizeof(*range));
 for(unsigned i=0;i<3;i++)range->max_version[i]=0xffffffffu;
 return 0;
}
static int reqs_add(SfModuleReq*reqs,unsigned*count,unsigned capacity,const char*id,const SfModuleRange*range){
 if(!id||!id[0]||!range)return SF_INVALID;
 for(unsigned i=0;i<*count;i++)if(!strcmp(reqs[i].id,id))return sf_pkg_range_intersect(&reqs[i].range,range);
 if(*count>=capacity)return SF_NO_SPACE;
 memset(&reqs[*count],0,sizeof(reqs[0]));
 memcpy(reqs[*count].id,id,strlen(id));
 reqs[*count].range=*range;
 (*count)++;
 return 0;
}
static int manifest_reqs(const SfInstaller*in,SfModuleReq*reqs,unsigned*count,unsigned capacity,const char*owner){
 SfManifestRequirement list[SF_MANIFEST_REQUIRES_MAX];
 int n=sf_installer_requires(in,list,SF_MANIFEST_REQUIRES_MAX);
 if(n<0)return n;
 if((unsigned)n>capacity)return SF_NO_SPACE;
 for(int i=0;i<n;i++){
  if(owner&&!strcmp(list[i].module_id,owner))return SF_DEPENDENCY;
  SfModuleRange range;memset(&range,0,sizeof(range));
  memcpy(range.min_version,list[i].min_version,sizeof(range.min_version));
  memcpy(range.max_version,list[i].max_version,sizeof(range.max_version));
  memcpy(range.abi,list[i].abi,sizeof(range.abi));
  int r=reqs_add(reqs,count,capacity,list[i].module_id,&range);
  if(r)return r;
 }
 return 0;
}
static int module_reqs(const SfPackage*p,SfModuleReq*reqs,unsigned*count,unsigned capacity,const char*owner){
 SfManifestRequirement list[SF_MODULE_DEPS_MAX];
 int n=sf_manifest_requires_raw(p->manifest,p->manifest_bytes,list,SF_MODULE_DEPS_MAX);
 if(n<0)return n;
 if((unsigned)n>SF_MODULE_DEPS_MAX||(unsigned)n>capacity)return SF_NO_SPACE;
 for(int i=0;i<n;i++){
  if(owner&&!strcmp(list[i].module_id,owner))return SF_DEPENDENCY;
  SfModuleRange range;memset(&range,0,sizeof(range));
  memcpy(range.min_version,list[i].min_version,sizeof(range.min_version));
  memcpy(range.max_version,list[i].max_version,sizeof(range.max_version));
  memcpy(range.abi,list[i].abi,sizeof(range.abi));
  int r=reqs_add(reqs,count,capacity,list[i].module_id,&range);
  if(r)return r;
 }
 return 0;
}

typedef struct {
 const SfModuleCandidate*top;
 const SfPkgRepository*inner;
} TopRepo;
static int top_lookup(void*ctx,const char*id,const SfModuleRange*range,SfModuleCandidate*out){
 TopRepo*t=ctx;
 if(t->inner&&t->inner->lookup){
  int r=t->inner->lookup(t->inner->ctx,id,range,out);
  if(r==SF_PKG_LOOKUP_SYSTEM)return r;
  if(r<0)return r;
  if(t->top&&!strcmp(id,t->top->record.id)){*out=*t->top;return SF_PKG_LOOKUP_REPO;}
  return r;
 }
 if(t->top&&!strcmp(id,t->top->record.id)){*out=*t->top;return SF_PKG_LOOKUP_REPO;}
 return SF_PKG_LOOKUP_MISS;
}

int sf_modmgr_plan_install(SfPkgState*state,const void*package,uint64_t bytes,const SfTrustStore*trust,const SfPkgRepository*repo,SfPkgPlan*plan){
 if(!state||!package||!trust||!plan)return SF_INVALID;
 if(bytes>SF_MODULE_PACKAGE_MAX)return SF_NO_SPACE;
 SfPackage p;int r=sf_package_open_trusted(&p,package,bytes,trust);
 if(r)return r;
 if(p.kind!=1)return SF_BAD_FORMAT;
 char id[SF_MODULE_ID_MAX],version_text[32];
 if(sf_manifest_text(&p,"module_id",id,sizeof(id))||!id[0])return SF_BAD_FORMAT;
 if(sf_manifest_text(&p,"version",version_text,sizeof(version_text)))return SF_BAD_FORMAT;
 uint32_t version[3];
 if(sf_pkg_version_parse(version,version_text))return SF_BAD_FORMAT;
 uint8_t digest[32];sf_sha256(digest,package,bytes);
 int existing=sf_pkg_find_module(state,id);
 if(existing>=0){
  const SfInstalledModule*m=&state->modules[existing];
  if(!memcmp(m->digest,digest,32)&&!sf_pkg_version_compare(m->version,version))return SF_PKG_UNCHANGED;
  return SF_DENIED;
 }
 SfPkgRepository outer;memset(&outer,0,sizeof(outer));
 if(repo)outer=*repo;
 if(!outer.lookup){
  /* 系统基线总是可用；没有外部仓库时只允许依赖已安装/系统模块。 */
  outer.lookup=0;
 }
 SfModuleCandidate candidate;memset(&candidate,0,sizeof(candidate));
 memcpy(candidate.record.id,id,strlen(id));
 memcpy(candidate.record.version,version,sizeof(version));
 int profile=sf_manifest_native_profile(&p);
 if(profile<0)return profile;
 if(profile==SF_NATIVE_RELATIVE){
  char name[SF_NATIVE_NAME_MAX],abi[SF_NATIVE_ABI_MAX];uint64_t rva=0;
  if(!sf_native_export(&p,0,name,abi,&rva))memcpy(candidate.record.abi,abi,SF_ABI_TAG_MAX);
 }
 SfModuleReq deps[SF_MODULE_DEPS_MAX];memset(deps,0,sizeof(deps));
 unsigned count=0;
 r=module_reqs(&p,deps,&count,SF_MODULE_DEPS_MAX,id);
 if(r)return r;
 candidate.record.dep_count=(uint8_t)count;
 for(unsigned i=0;i<count;i++){
  memcpy(candidate.dep_ids[i],deps[i].id,SF_MODULE_ID_MAX);
  candidate.record.deps[i].range=deps[i].range;
 }
 TopRepo top={&candidate,repo};
 SfPkgRepository repository={&top,top_lookup};
 sf_pkg_plan_init(plan,state);
 SfModuleReq requirement;memset(&requirement,0,sizeof(requirement));
 memcpy(requirement.id,id,strlen(id));
 range_any(&requirement.range);
 r=sf_pkg_resolve_modules(plan,&repository,&requirement,1,SF_ORIGIN_MANUAL);
 if(r)return r;
 return sf_pkg_plan_artifact(plan,digest,"sfmod",(uint32_t)bytes);
}
int sf_modmgr_plan_remove(SfPkgState*state,const char*id,SfPkgPlan*plan){
 if(!state||!id||!plan)return SF_INVALID;
 sf_pkg_plan_init(plan,state);
 int r=sf_pkg_plan_remove_module(plan,id);
 return r?r:sf_pkg_plan_finish(plan);
}

static int app_derived_native(const SfPackage*inner,SfModuleReq*reqs,unsigned*count,unsigned capacity){
 SfModuleRange range;
 range_any(&range);
 int r=reqs_add(reqs,count,capacity,"org.spiritfox.native",&range);
 if(r)return r;
 int profile=sf_manifest_native_profile((SfPackage*)inner);
 if(profile<0)return profile;
 if(profile==SF_NATIVE_RELATIVE){
  char library[SF_MODULE_ID_MAX];
  int lr=sf_native_library(inner,library,sizeof(library));
  if(lr==0){
   if(!library[0])return SF_BAD_FORMAT;
   range_any(&range);
   r=reqs_add(reqs,count,capacity,library,&range);
  }else if(lr!=SF_NOT_FOUND)return lr;
 }
 return 0;
}
int sf_appmgr_plan_install(SfPkgState*state,const SfInstaller*installer,const SfTrustStore*trust,const SfPkgRepository*repo,SfPkgPlan*plan){
 if(!state||!installer||!trust||!plan)return SF_INVALID;
 SfInstaller in=*installer;
 int r=sf_installer_verify(&in,trust);
 if(r)return r;
 char id[SF_APP_ID_MAX],version_text[32];
 if(sf_installer_text(&in,"app_id",id,sizeof(id))||!id[0])return SF_BAD_FORMAT;
 if(sf_installer_text(&in,"version",version_text,sizeof(version_text)))return SF_BAD_FORMAT;
 uint32_t version[3];
 if(sf_pkg_version_parse(version,version_text))return SF_BAD_FORMAT;
 uint8_t installer_digest[32],runtime_digest[32];
 sf_sha256(installer_digest,in.data,in.bytes);
 sf_sha256(runtime_digest,in.payload,in.payload_bytes);
 SfModuleReq reqs[SF_APP_REQS_MAX];unsigned count=0;memset(reqs,0,sizeof(reqs));
 int existing=sf_pkg_find_app(state,id);
 if(existing>=0){
  const SfInstalledApp*a=&state->apps[existing];
  if(!memcmp(a->installer_digest,installer_digest,32))return SF_PKG_UNCHANGED;
  return SF_DENIED;
 }
 SfInstalledApp app;memset(&app,0,sizeof(app));
 memcpy(app.id,id,strlen(id));
 memcpy(app.version,version,sizeof(version));
 memcpy(app.runtime_digest,runtime_digest,32);
 memcpy(app.installer_digest,installer_digest,32);
 sf_pkg_plan_init(plan,state);
 if(in.kind==SF_PKG_FILE_SFI){
  SfPackage inner;
  r=sf_package_open_trusted(&inner,in.payload,in.payload_bytes,trust);
  if(r)return r;
  if(inner.kind!=2)return SF_BAD_FORMAT;
  char inner_id[SF_APP_ID_MAX],inner_version[32],runtime[64];
  if(sf_manifest_text(&inner,"app_id",inner_id,sizeof(inner_id))||strcmp(inner_id,id))return SF_DEPENDENCY;
  if(sf_manifest_text(&inner,"version",inner_version,sizeof(inner_version))||strcmp(inner_version,version_text))return SF_DEPENDENCY;
  if(sf_manifest_text(&inner,"runtime_id",runtime,sizeof(runtime))||strcmp(runtime,"org.spiritfox.native"))return SF_DEPENDENCY;
  app.kind=SF_APP_KIND_NATIVE;app.payload=SF_APP_PAYLOAD_SFK;app.generation=0;
  r=manifest_reqs(&in,reqs,&count,SF_APP_REQS_MAX,0);if(r)return r;
  r=app_derived_native(&inner,reqs,&count,SF_APP_REQS_MAX);if(r)return r;
  r=sf_pkg_plan_artifact(plan,runtime_digest,"sfk",in.payload_bytes);if(r)return r;
  r=sf_pkg_plan_artifact(plan,installer_digest,"sfi",(uint32_t)in.bytes);if(r)return r;
 }else{
  char runtime[64];
  if(sf_installer_text(&in,"runtime_id",runtime,sizeof(runtime))||strcmp(runtime,"org.spiritfox.linux"))return SF_DEPENDENCY;
  unsigned entries=0;
  r=sf_rootfs_validate(in.payload,in.payload_bytes,&entries);
  if(r)return r;
  /* 私有根 /apps/<id>/gen-<n>/root 超出当前文件系统路径上限，且缺少
   * org.spiritfox.linux 运行时；在两者落地前拒绝写入半安装记录。 */
  (void)entries;
  return SF_DENIED;
 }
 r=sf_pkg_resolve_modules(plan,repo,reqs,count,SF_ORIGIN_AUTO);
 if(r)return r;
 app.req_count=(uint8_t)count;
 for(unsigned i=0;i<count;i++){
  int index=sf_pkg_find_module(&plan->target,reqs[i].id);
  app.reqs[i].provider=index<0?SF_PKG_SYSTEM_PROVIDER:(uint16_t)index;
  app.reqs[i].range=reqs[i].range;
 }
 r=sf_pkg_plan_add_app(plan,&app);
 if(r)return r;
 return sf_pkg_state_check(&plan->target);
}
int sf_appmgr_plan_remove(SfPkgState*state,const char*id,SfPkgPlan*plan){
 if(!state||!id||!plan)return SF_INVALID;
 sf_pkg_plan_init(plan,state);
 int r=sf_pkg_plan_remove_app(plan,id);
 return r?r:sf_pkg_plan_finish(plan);
}
int sf_appmgr_requirements(const SfPkgState*state,const SfInstalledApp*app,SfModuleReq*out,unsigned capacity){
 if(!state||!app||(!out&&capacity))return SF_INVALID;
 unsigned count=0;
 for(unsigned i=0;i<app->req_count;i++){
  if(count>=capacity)return SF_NO_SPACE;
  uint16_t p=app->reqs[i].provider;
  if(p==SF_PKG_SYSTEM_PROVIDER)continue;
  if(p>=state->module_count)return SF_BAD_FORMAT;
  memset(&out[count],0,sizeof(out[count]));
  memcpy(out[count].id,state->modules[p].id,strlen(state->modules[p].id));
  out[count].range=app->reqs[i].range;
  count++;
 }
 return(int)count;
}
