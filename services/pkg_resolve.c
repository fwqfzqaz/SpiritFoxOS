/* 版本约束、安装闭包与卸载孤儿清理。纯函数：不读写磁盘、不依赖 IPC。 */
#include "pkg.h"

static int version_parse_part(uint32_t*out,const char*text,const char**end){
 const char*p=text;
 if(*p<'0'||*p>'9')return SF_INVALID;
 if(*p=='0'&&p[1]>='0'&&p[1]<='9')return SF_INVALID;
 uint64_t n=0;
 while(*p>='0'&&*p<='9'){
  n=n*10u+(uint64_t)(*p-'0');
  if(n>0xffffffffull)return SF_INVALID;
  p++;
 }
 *out=(uint32_t)n;
 *end=p;
 return 0;
}
int sf_pkg_version_parse(uint32_t version[3],const char*text){
 if(!version||!text)return SF_INVALID;
 const char*p=text;
 for(unsigned i=0;i<3;i++){
  const char*next=0;
  if(version_parse_part(&version[i],p,&next))return SF_INVALID;
  p=next;
  if(i<2){if(*p!='.')return SF_INVALID;p++;}
 }
 return *p?SF_INVALID:0;
}
int sf_pkg_version_compare(const uint32_t a[3],const uint32_t b[3]){
 for(unsigned i=0;i<3;i++){
  if(a[i]<b[i])return -1;
  if(a[i]>b[i])return 1;
 }
 return 0;
}
static int version_unbounded(const uint32_t version[3]){
 return version[0]==0xffffffffu&&version[1]==0xffffffffu&&version[2]==0xffffffffu;
}
int sf_pkg_range_any(const SfModuleRange*r){
 if(!r)return 0;
 if(version_unbounded(r->max_version))return 1;
 return sf_pkg_version_compare(r->min_version,r->max_version)<0;
}
int sf_pkg_range_contains(const SfModuleRange*r,const uint32_t version[3],const char*abi){
 if(!r||!version)return 0;
 if(!sf_pkg_range_any(r))return 0;
 if(sf_pkg_version_compare(version,r->min_version)<0)return 0;
 if(!version_unbounded(r->max_version)&&sf_pkg_version_compare(version,r->max_version)>=0)return 0;
 if(r->abi[0]&&(!abi||strcmp(r->abi,abi)))return 0;
 return 1;
}
static void version_max(uint32_t out[3],const uint32_t a[3],const uint32_t b[3]){
 for(unsigned i=0;i<3;i++)out[i]=a[i]>b[i]?a[i]:b[i];
}
static void version_min(uint32_t out[3],const uint32_t a[3],const uint32_t b[3]){
 for(unsigned i=0;i<3;i++)out[i]=a[i]<b[i]?a[i]:b[i];
}
int sf_pkg_range_intersect(SfModuleRange*into,const SfModuleRange*with){
 if(!into||!with)return SF_INVALID;
 if(!sf_pkg_range_any(into)||!sf_pkg_range_any(with))return SF_DEPENDENCY;
 if(into->abi[0]&&with->abi[0]&&strcmp(into->abi,with->abi))return SF_DEPENDENCY;
 if(!into->abi[0])memcpy(into->abi,with->abi,SF_ABI_TAG_MAX);
 uint32_t lo[3],hi[3];
 version_max(lo,into->min_version,with->min_version);
 version_min(hi,into->max_version,with->max_version);
 memcpy(into->min_version,lo,sizeof(lo));
 memcpy(into->max_version,hi,sizeof(hi));
 return sf_pkg_range_any(into)?0:SF_DEPENDENCY;
}
static void artifact_name(char out[SF_PKG_ARTIFACT_NAME],const uint8_t digest[32],const char*ext){
 static const char hex[]="0123456789abcdef";
 unsigned n=0;
 for(unsigned i=0;i<32;i++){
  out[n++]=hex[digest[i]>>4];
  out[n++]=hex[digest[i]&15];
 }
 out[n++]='.';
 for(unsigned i=0;ext[i]&&i<7;i++)out[n++]=ext[i];
 out[n]=0;
}
int sf_pkg_plan_artifact(SfPkgPlan*plan,const uint8_t digest[32],const char*ext,uint32_t bytes){
 if(!plan||!digest||!ext||!ext[0])return SF_INVALID;
 char name[SF_PKG_ARTIFACT_NAME];
 artifact_name(name,digest,ext);
 for(unsigned i=0;i<plan->artifact_count;i++)if(!strcmp(plan->artifacts[i].name,name)){
  if(plan->artifacts[i].bytes!=bytes&&bytes)plan->artifacts[i].bytes=bytes;
  return 0;
 }
 if(plan->artifact_count>=SF_PKG_ARTIFACTS)return SF_NO_SPACE;
 SfPkgArtifact*a=&plan->artifacts[plan->artifact_count++];
 memset(a,0,sizeof(*a));
 memcpy(a->name,name,sizeof(a->name));
 memcpy(a->digest,digest,32);
 a->bytes=bytes;
 return 0;
}
void sf_pkg_plan_init(SfPkgPlan*plan,const SfPkgState*state){
 if(!plan||!state)return;
 memset(plan,0,sizeof(*plan));
 plan->target=*state;
 plan->base_generation=state->generation;
}
static int list_add(char (*list)[SF_MODULE_ID_MAX],unsigned capacity,unsigned*count,const char*id){
 for(unsigned i=0;i<*count;i++)if(!strcmp(list[i],id))return 0;
 if(*count>=capacity)return SF_NO_SPACE;
 memset(list[*count],0,SF_MODULE_ID_MAX);
 memcpy(list[*count],id,strlen(id));
 (*count)++;
 return 0;
}
int sf_pkg_plan_add_module(SfPkgPlan*plan,const SfModuleCandidate*c,uint32_t origin,const uint8_t digest[32],unsigned*index){
 if(!plan||!c||!digest)return SF_INVALID;
 if(origin>SF_ORIGIN_AUTO)return SF_INVALID;
 SfInstalledModule record=c->record;
 record.origin=origin;
 memcpy(record.digest,digest,32);
 unsigned before=plan->target.module_count;
 int r=sf_pkg_add_module(&plan->target,&record,c->dep_ids);
 if(r)return r;
 r=list_add(plan->added_modules,SF_PKG_PLAN_MODULES,&plan->added_count,record.id);
 if(r){plan->target.module_count=before;return r;}
 r=sf_pkg_plan_artifact(plan,digest,"sfmod",0);
 if(r)return r;
 if(index)*index=before;
 return 0;
}
int sf_pkg_plan_add_app(SfPkgPlan*plan,const SfInstalledApp*app){
 if(!plan||!app)return SF_INVALID;
 unsigned before=plan->target.app_count;
 int r=sf_pkg_add_app(&plan->target,app);
 if(r)return r;
 r=list_add(plan->added_apps,SF_PKG_PLAN_APPS,&plan->added_apps_count,app->id);
 if(r){plan->target.app_count=before;return r;}
 return sf_pkg_plan_artifact(plan,app->installer_digest,app->kind==SF_APP_KIND_LINUX?"sflp":"sfi",0);
}
int sf_pkg_collect_orphans(SfPkgState*state,char removed[SF_PKG_PLAN_MODULES][SF_MODULE_ID_MAX],unsigned*count){
 if(!state||!removed||!count)return SF_INVALID;
 unsigned n=0;
 for(;;){
  int victim=-1;
  for(unsigned i=0;i<state->module_count;i++){
   if(state->modules[i].origin!=SF_ORIGIN_AUTO)continue;
   if(state->modules[i].flags&SF_MODULE_F_PINNED)continue;
   if(!sf_pkg_module_refs(state,i)){victim=(int)i;break;}
  }
  if(victim<0)break;
  if(n>=SF_PKG_PLAN_MODULES)return SF_NO_SPACE;
  memset(removed[n],0,SF_MODULE_ID_MAX);
  memcpy(removed[n],state->modules[victim].id,strlen(state->modules[victim].id));
  n++;
  int r=sf_pkg_remove_module(state,removed[n-1]);
  if(r)return r;
 }
 *count=n;
 return 0;
}
int sf_pkg_plan_remove_module(SfPkgPlan*plan,const char*id){
 if(!plan||!id)return SF_INVALID;
 int found=sf_pkg_find_module(&plan->target,id);
 if(found<0)return SF_NOT_FOUND;
 if(plan->target.modules[found].origin==SF_ORIGIN_SYSTEM)return SF_DENIED;
 if(plan->target.modules[found].flags&SF_MODULE_F_PINNED)return SF_DENIED;
 if(sf_pkg_module_refs(&plan->target,(unsigned)found))return SF_DEPENDENCY;
 int r=list_add(plan->removed_modules,SF_PKG_PLAN_MODULES,&plan->removed_count,id);
 if(r)return r;
 r=sf_pkg_remove_module(&plan->target,id);
 if(r)return r;
 char orphans[SF_PKG_PLAN_MODULES][SF_MODULE_ID_MAX];unsigned count=0;
 r=sf_pkg_collect_orphans(&plan->target,orphans,&count);
 if(r)return r;
 for(unsigned i=0;i<count;i++){r=list_add(plan->removed_modules,SF_PKG_PLAN_MODULES,&plan->removed_count,orphans[i]);if(r)return r;}
 return 0;
}
int sf_pkg_plan_remove_app(SfPkgPlan*plan,const char*id){
 if(!plan||!id)return SF_INVALID;
 int found=sf_pkg_find_app(&plan->target,id);
 if(found<0)return SF_NOT_FOUND;
 int r=sf_pkg_remove_app(&plan->target,id);if(r)return r;
 if(plan->removed_apps_count>=SF_PKG_PLAN_APPS)return SF_NO_SPACE;
 memset(plan->removed_apps[plan->removed_apps_count],0,SF_APP_ID_MAX);
 memcpy(plan->removed_apps[plan->removed_apps_count],id,strlen(id));
 plan->removed_apps_count++;
 char orphans[SF_PKG_PLAN_MODULES][SF_MODULE_ID_MAX];unsigned count=0;
 r=sf_pkg_collect_orphans(&plan->target,orphans,&count);if(r)return r;
 for(unsigned i=0;i<count;i++){r=list_add(plan->removed_modules,SF_PKG_PLAN_MODULES,&plan->removed_count,orphans[i]);if(r)return r;}
 return 0;
}
int sf_pkg_plan_finish(SfPkgPlan*plan){
 if(!plan)return SF_INVALID;
 int r=sf_pkg_state_check(&plan->target);
 if(r)return r;
 if(plan->base_generation==UINT64_MAX)return SF_NO_SPACE;
 plan->target.generation=plan->base_generation+1;
 return 0;
}

/* ---------------- 安装闭包 ---------------- */
typedef struct {
 SfPkgPlan*plan;
 const SfPkgRepository*repo;
 SfModuleReq constraints[SF_PKG_PLAN_MODULES];
 uint32_t origins[SF_PKG_PLAN_MODULES];
 uint8_t states[SF_PKG_PLAN_MODULES];   /* 1=visiting, 2=planned, 3=system */
 unsigned count;
} ResolveCtx;
static int constraint_index(ResolveCtx*ctx,const char*id){
 for(unsigned i=0;i<ctx->count;i++)if(!strcmp(ctx->constraints[i].id,id))return(int)i;
 return -1;
}
static int visit(ResolveCtx*ctx,const SfModuleReq*req,uint32_t origin,unsigned depth){
 if(depth>SF_PKG_PLAN_MODULES||!req->id[0])return SF_DEPENDENCY;
 if(!sf_pkg_range_any(&req->range))return SF_DEPENDENCY;
 int ci=constraint_index(ctx,req->id);
 if(ci>=0){
  if(sf_pkg_range_intersect(&ctx->constraints[ci].range,&req->range))return SF_DEPENDENCY;
  if(ctx->states[ci]==1)return SF_DEPENDENCY;   /* 依赖环 */
  if(ctx->states[ci]==2){
   int index=sf_pkg_find_module(&ctx->plan->target,req->id);
   if(index<0)return SF_DEPENDENCY;
   const SfInstalledModule*m=&ctx->plan->target.modules[index];
   return sf_pkg_range_contains(&ctx->constraints[ci].range,m->version,m->abi)?0:SF_DEPENDENCY;
  }
  if(ctx->states[ci]==3){
   if(origin==SF_ORIGIN_MANUAL)return SF_DENIED;
   if(!ctx->repo||!ctx->repo->lookup)return SF_DEPENDENCY;
   SfModuleCandidate system;memset(&system,0,sizeof(system));
   return ctx->repo->lookup(ctx->repo->ctx,req->id,&ctx->constraints[ci].range,&system)==SF_PKG_LOOKUP_SYSTEM?0:SF_DEPENDENCY;
  }
 }else{
  if(ctx->count>=SF_PKG_PLAN_MODULES)return SF_NO_SPACE;
  ci=(int)ctx->count++;
  memset(&ctx->constraints[ci],0,sizeof(ctx->constraints[ci]));
  memcpy(ctx->constraints[ci].id,req->id,SF_MODULE_ID_MAX);
  ctx->constraints[ci].range=req->range;
  ctx->origins[ci]=origin;
  ctx->states[ci]=1;
 }
 int installed=sf_pkg_find_module(&ctx->plan->target,req->id);
 if(installed>=0){
  const SfInstalledModule*m=&ctx->plan->target.modules[installed];
  int ok=sf_pkg_range_contains(&ctx->constraints[ci].range,m->version,m->abi);
  ctx->states[ci]=2;
  return ok?0:SF_DEPENDENCY;
 }
 if(!ctx->repo||!ctx->repo->lookup)return SF_DEPENDENCY;
 SfModuleCandidate candidate;memset(&candidate,0,sizeof(candidate));
 int found=ctx->repo->lookup(ctx->repo->ctx,req->id,&ctx->constraints[ci].range,&candidate);
 if(found==SF_PKG_LOOKUP_SYSTEM){
  if(origin==SF_ORIGIN_MANUAL)return SF_DENIED;
  ctx->states[ci]=3;
  return 0;
 }
 if(found<0)return found;
 if(found!=SF_PKG_LOOKUP_REPO)return SF_DEPENDENCY;
 if(strcmp(candidate.record.id,req->id))return SF_DEPENDENCY;
 if(candidate.record.dep_count>SF_MODULE_DEPS_MAX)return SF_BAD_FORMAT;
 if(!sf_pkg_range_contains(&ctx->constraints[ci].range,candidate.record.version,candidate.record.abi))return SF_DEPENDENCY;
 /* 先解析依赖，再登记提供者：依赖表只引用已经存在的模块。 */
 for(unsigned d=0;d<candidate.record.dep_count;d++){
  SfModuleReq child;memset(&child,0,sizeof(child));
  memcpy(child.id,candidate.dep_ids[d],SF_MODULE_ID_MAX);
  child.range=candidate.record.deps[d].range;
  if(!child.id[0])return SF_DEPENDENCY;
  if(!strcmp(child.id,req->id))return SF_DEPENDENCY;
  int r=visit(ctx,&child,SF_ORIGIN_AUTO,depth+1);
  if(r)return r;
 }
 unsigned index=0;
 int r=sf_pkg_plan_add_module(ctx->plan,&candidate,ctx->origins[ci],candidate.record.digest,&index);
 if(r)return r;
 ctx->states[ci]=2;
 return 0;
}
int sf_pkg_resolve_modules(SfPkgPlan*plan,const SfPkgRepository*repo,const SfModuleReq*requirements,unsigned count,uint32_t top_origin){
 if(!plan||(!requirements&&count)||count>SF_APP_REQS_MAX||top_origin>SF_ORIGIN_AUTO)return SF_INVALID;
 ResolveCtx ctx;memset(&ctx,0,sizeof(ctx));
 ctx.plan=plan;ctx.repo=repo;
 for(unsigned i=0;i<count;i++){
  int r=visit(&ctx,&requirements[i],top_origin,0);
  if(r)return r;
 }
 return sf_pkg_plan_finish(plan);
}
