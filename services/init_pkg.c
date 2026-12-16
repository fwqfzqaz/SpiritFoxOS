/* sf-init：module / app 命令族与安装注册表编排。
 *
 * 策略层（pkg_registry/pkg_resolve/pkg_manager）保持纯函数；本单元只负责
 * 读取 /disk 包、调用持久化 RPC、打印诊断。安装失败不会改动内存注册表。 */
#include "init_internal.h"
#include "pkg_manager.h"
#include "fs_driver.h"

static SfPkgState pkg_state;
static unsigned pkg_ready;
static uint64_t file_stage,file_stage_bytes;

static void pkg_version_line(const uint32_t v[3]){
 sf_number(v[0]);sf_log(".");sf_number(v[1]);sf_log(".");sf_number(v[2]);
}
static int load_raw(const char*path,uint64_t*base,uint64_t*have,uint64_t limit,uint32_t*bytes){
 if(!path||path[0]!='/')return SF_INVALID;
 uint64_t cap=SF_STORAGE_SNAPSHOT_BYTES;
 for(;;){
  uint8_t*buffer=stage_grow(base,have,cap);
  if(!buffer)return SF_NO_SPACE;
  long n=sf_storage_load(path,buffer,cap);
  if(n==SF_NO_SPACE&&cap<limit){cap*=2;if(cap>limit)cap=limit;continue;}
  if(n<0)return(int)n;
  *bytes=(uint32_t)n;
  return 0;
 }
}
static void hex_path(char*out,const uint8_t digest[32],const char*ext){
 static const char hex[]="0123456789abcdef";
 unsigned n=0;const char*prefix="/pkgs/";
 for(;*prefix;prefix++)out[n++]=*prefix;
 for(unsigned i=0;i<32;i++){out[n++]=hex[digest[i]>>4];out[n++]=hex[digest[i]&15];}
 out[n++]='.';for(unsigned i=0;ext[i];i++)out[n++]=ext[i];out[n]=0;
}
static int system_lookup(void*ctx,const char*id,const SfModuleRange*range,SfModuleCandidate*out){
 static const struct {const char*id;uint32_t version;const char*abi;} base[]={
  {"org.spiritfox.init",1,""},{"org.spiritfox.native",1,""},
  {"org.spiritfox.echo",1,""},{"org.spiritfox.fs.disk",1,""},
  {"org.spiritfox.persist",1,""},{"org.spiritfox.time",1,""},
  {"org.spiritfox.wm",1,""},{"org.spiritfox.posix",1,"libsf-posix-1"},
  {"org.spiritfox.virtio.blk",1,""},{"org.spiritfox.ahci",1,""},
  {"org.spiritfox.nvme",1,""},{"org.spiritfox.usb",1,""},
  {"org.spiritfox.virtio.net",1,""},
 };
 (void)ctx;(void)out;
 for(unsigned i=0;i<sizeof(base)/sizeof(base[0]);i++){
  if(strcmp(base[i].id,id))continue;
  uint32_t version[3]={0,base[i].version,0};
  return sf_pkg_range_contains(range,version,base[i].abi)?SF_PKG_LOOKUP_SYSTEM:SF_PKG_LOOKUP_MISS;
 }
 return SF_PKG_LOOKUP_MISS;
}
static int pkg_root(void){
 uint32_t uid,gid,owner;
 if(session_identity(&uid,&gid,&owner))return SF_DENIED;
 return uid?SF_DENIED:0;
}
static int digest_is(const SfPkgArtifact*a,const void*data,uint32_t bytes){
 if(!data||!bytes)return 0;
 uint8_t hash[32];sf_sha256(hash,data,bytes);
 return !memcmp(a->digest,hash,32);
}
static int module_still_referenced(const SfPkgState*state,const uint8_t digest[32]){
 for(unsigned i=0;i<state->module_count;i++)if(!memcmp(state->modules[i].digest,digest,32))return 1;
 return 0;
}
static int app_digest_referenced(const SfPkgState*state,const uint8_t installer[32],const uint8_t runtime[32]){
 for(unsigned i=0;i<state->app_count;i++){
  if(installer&&!memcmp(state->apps[i].installer_digest,installer,32))return 1;
  if(runtime&&!memcmp(state->apps[i].runtime_digest,runtime,32))return 1;
 }
 return 0;
}
/* 提交后回收计划删除且不再被任何记录引用的内容寻址包。失败只留下垃圾，
 * 不影响注册表一致性。 */
static void pkg_gc(const SfPkgPlan*plan){
 for(unsigned i=0;i<plan->removed_count;i++){
  int old=sf_pkg_find_module(&pkg_state,plan->removed_modules[i]);
  if(old<0)continue;
  uint8_t digest[32];memcpy(digest,pkg_state.modules[old].digest,32);
  if(!module_still_referenced(&plan->target,digest))sf_persist_pkg_delete(SF_PKG_STORE_SFMOD,digest);
 }
 for(unsigned i=0;i<plan->removed_apps_count;i++){
  int old=sf_pkg_find_app(&pkg_state,plan->removed_apps[i]);
  if(old<0)continue;
  const SfInstalledApp*a=&pkg_state.apps[old];
  unsigned kind=a->kind==SF_APP_KIND_LINUX?SF_PKG_STORE_SFLP:SF_PKG_STORE_SFI;
  if(!app_digest_referenced(&plan->target,a->installer_digest,0))sf_persist_pkg_delete(kind,a->installer_digest);
  if(a->payload==SF_APP_PAYLOAD_SFK&&!app_digest_referenced(&plan->target,0,a->runtime_digest))
   sf_persist_pkg_delete(SF_PKG_STORE_SFK,a->runtime_digest);
 }
}
static int pkg_commit(SfPkgPlan*plan,const void*installer,uint32_t installer_bytes,
                      const void*payload,uint32_t payload_bytes,const void*module,uint32_t module_bytes){
 uint8_t encoded[SF_PKG_STATE_BYTES];uint32_t bytes=0;
 int r=sf_pkg_state_encode(&plan->target,encoded,sizeof(encoded),&bytes);
 if(r)return r;
 for(unsigned i=0;i<plan->artifact_count;i++){
  SfPkgArtifact*a=&plan->artifacts[i];
  const void*source=0;uint32_t length=0;
  if(digest_is(a,installer,installer_bytes)){source=installer;length=installer_bytes;}
  if(!source&&digest_is(a,payload,payload_bytes)){source=payload;length=payload_bytes;}
  if(!source&&digest_is(a,module,module_bytes)){source=module;length=module_bytes;}
  if(!source)return SF_DEPENDENCY;
  unsigned kind=SF_PKG_STORE_KINDS;
  size_t name_len=strlen(a->name);
  if(name_len>=6&&!strcmp(a->name+name_len-6,".sfmod"))kind=SF_PKG_STORE_SFMOD;
  else if(name_len>=4&&!strcmp(a->name+name_len-4,".sfk"))kind=SF_PKG_STORE_SFK;
  else if(name_len>=4&&!strcmp(a->name+name_len-4,".sfi"))kind=SF_PKG_STORE_SFI;
  else if(name_len>=5&&!strcmp(a->name+name_len-5,".sflp"))kind=SF_PKG_STORE_SFLP;
  if(kind>=SF_PKG_STORE_KINDS)return SF_BAD_FORMAT;
  r=sf_persist_pkg_put(kind,a->digest,source,length);
  if(r)return r;
 }
 r=sf_persist_pkgdb_put(encoded,bytes);
 if(r)return r;
 pkg_gc(plan);
 /* 提交成功后切换内存表；失败只留下无引用包，不影响现有注册表。 */
 pkg_state=plan->target;pkg_ready=1;
 return 0;
}
static int pkg_commit_simple(SfPkgPlan*plan){
 return pkg_commit(plan,0,0,0,0,0,0);
}
int pkg_state_load(void){
 uint8_t buffer[SF_PKG_STATE_BYTES];uint32_t bytes=0;
 sf_pkg_state_init(&pkg_state);pkg_ready=1;
 int r=sf_persist_pkgdb_get(buffer,sizeof(buffer),&bytes);
 if(r){sf_log("PKG registry unavailable code=");sf_number(-r);sf_log("\n");pkg_ready=0;return r;}
 if(!bytes)return 0;
 r=sf_pkg_state_decode(&pkg_state,buffer,bytes);
 if(r){sf_log("PKG registry corrupted code=");sf_number(-r);sf_log("\n");sf_pkg_state_init(&pkg_state);pkg_ready=0;return r;}
 return 0;
}
static int pkg_module_plan_loaded(const void*package,uint32_t bytes,SfPkgPlan*plan){
 SfPkgRepository repo={0,system_lookup};
 return sf_modmgr_plan_install(&pkg_state,package,bytes,&sf_trust_store,&repo,plan);
}
static void module_list(void){
 if(!pkg_ready){sf_log("module: registry unavailable\n");return;}
 sf_log("modules: ");sf_number(pkg_state.module_count);sf_log("/");sf_number(SF_MODULE_INSTALLED_MAX);sf_log("\n");
 for(unsigned i=0;i<pkg_state.module_count;i++){
  const SfInstalledModule*m=&pkg_state.modules[i];
  sf_log("  ");sf_log(m->id);sf_log(" ");pkg_version_line(m->version);
  sf_log(m->origin==SF_ORIGIN_MANUAL?" manual":m->origin==SF_ORIGIN_AUTO?" auto":" system");
  if(m->flags&SF_MODULE_F_BROKEN)sf_log(" BROKEN");
  sf_log(" refs=");sf_number(sf_pkg_module_refs(&pkg_state,i));sf_log("\n");
 }
}
static void module_info(const char*id){
 int index=sf_pkg_find_module(&pkg_state,id);
 if(index<0){sf_log("module: not found\n");return;}
 const SfInstalledModule*m=&pkg_state.modules[index];
 sf_log(m->id);sf_log(" ");pkg_version_line(m->version);sf_log(" origin=");
 sf_log(m->origin==SF_ORIGIN_MANUAL?"manual":m->origin==SF_ORIGIN_AUTO?"auto":"system");
 sf_log(" refs=");sf_number(sf_pkg_module_refs(&pkg_state,(unsigned)index));
 sf_log(" deps=");sf_number(m->dep_count);
 if(m->abi[0]){sf_log(" abi=");sf_log(m->abi);}
 sf_log("\n");
 for(unsigned d=0;d<m->dep_count;d++){sf_log("  -> ");sf_log(pkg_state.modules[m->deps[d].provider].id);sf_log("\n");}
}
static void module_install(const char*path){
 int gate=pkg_root();if(gate){sf_log("module install: permission denied\n");return;}
 uint32_t bytes=0;int r=load_raw(path,&file_stage,&file_stage_bytes,SF_MODULE_PACKAGE_MAX,&bytes);
 if(r){sf_log("module install: read failed code=");sf_number(-r);sf_log("\n");return;}
 SfPkgPlan plan;pkg_module_plan_loaded((const void*)file_stage,bytes,&plan);
 if(r==SF_PKG_UNCHANGED){sf_log("module install: UNCHANGED\n");return;}
 if(r){sf_log("module install: failed code=");sf_number(-r);sf_log("\n");return;}
 r=pkg_commit(&plan,0,0,0,0,(const void*)file_stage,bytes);
 sf_log(r?"module install: commit failed code=":"module install: COMMITTED\n");
 if(r)sf_number(-r),sf_log("\n");
}
static void module_remove(const char*id){
 int gate=pkg_root();if(gate){sf_log("module remove: permission denied\n");return;}
 SfPkgPlan plan;int r=sf_modmgr_plan_remove(&pkg_state,id,&plan);
 if(r){sf_log("module remove: failed code=");sf_number(-r);sf_log("\n");return;}
 r=pkg_commit_simple(&plan);
 sf_log(r?"module remove: commit failed\n":"module remove: COMMITTED\n");
}
static void module_autoremove(void){
 int gate=pkg_root();if(gate){sf_log("module autoremove: permission denied\n");return;}
 SfPkgPlan plan;sf_pkg_plan_init(&plan,&pkg_state);
 char orphans[SF_PKG_PLAN_MODULES][SF_MODULE_ID_MAX];unsigned count=0;
 int r=sf_pkg_collect_orphans(&plan.target,orphans,&count);
 if(!r&&!count){sf_log("module autoremove: nothing to do\n");return;}
 if(!r)for(unsigned i=0;i<count;i++){if(plan.removed_count>=SF_PKG_PLAN_MODULES){r=SF_NO_SPACE;break;}memcpy(plan.removed_modules[plan.removed_count++],orphans[i],SF_MODULE_ID_MAX);}
 if(!r)r=sf_pkg_plan_finish(&plan);
 if(r){sf_log("module autoremove: failed code=");sf_number(-r);sf_log("\n");return;}
 r=pkg_commit_simple(&plan);
 sf_log(r?"module autoremove: commit failed\n":"module autoremove: COMMITTED\n");
}
static int manager_slot(const char*id){
 for(unsigned i=0;i<16;i++)if(manager.modules[i].generation&&!strcmp(manager.modules[i].id,id))return(int)i;
 return -1;
}
static void module_start(const char*id){
 int slot=manager_slot(id);
 int r=slot<0?SF_NOT_FOUND:sfmod_start(&manager,(unsigned)slot);
 sf_log(r?"module start: failed code=":"module start: ACTIVE\n");
 if(r)sf_number(-r),sf_log("\n");
}
static void module_stop(const char*id){
 int slot=manager_slot(id);int r=slot<0?SF_NOT_FOUND:sfmod_prepare(&manager,(unsigned)slot);
 if(!r)r=sfmod_stop(&manager,(unsigned)slot);
 sf_log(r?"module stop: failed code=":"module stop: STOPPED\n");
 if(r)sf_number(-r),sf_log("\n");
}
static void app_list(void){
 if(!pkg_ready){sf_log("app: registry unavailable\n");return;}
 sf_log("apps: ");sf_number(pkg_state.app_count);sf_log("/");sf_number(SF_APP_MAX);sf_log("\n");
 for(unsigned i=0;i<pkg_state.app_count;i++){
  const SfInstalledApp*a=&pkg_state.apps[i];
  sf_log("  ");sf_log(a->id);sf_log(" ");pkg_version_line(a->version);
  sf_log(a->kind==SF_APP_KIND_LINUX?" linux":" native");
  if(a->flags&SF_APP_F_BROKEN)sf_log(" BROKEN");
  sf_log("\n");
 }
}
static void app_info(const char*id){
 int index=sf_pkg_find_app(&pkg_state,id);
 if(index<0){sf_log("app: not found\n");return;}
 const SfInstalledApp*a=&pkg_state.apps[index];
 sf_log(a->id);sf_log(" ");pkg_version_line(a->version);
 sf_log(a->kind==SF_APP_KIND_LINUX?" linux":" native");
 sf_log(" payload=");sf_log(a->payload==SF_APP_PAYLOAD_SFK?"sfk":"rootfs");
 sf_log(" reqs=");sf_number(a->req_count);sf_log("\n");
 SfModuleReq reqs[SF_APP_REQS_MAX];int n=sf_appmgr_requirements(&pkg_state,a,reqs,SF_APP_REQS_MAX);
 for(int i=0;i<n;i++){sf_log("  -> ");sf_log(reqs[i].id);sf_log("\n");}
}
static void app_install(const char*path){
 int gate=pkg_root();if(gate){sf_log("app install: permission denied\n");return;}
 uint32_t bytes=0;int r=load_raw(path,&file_stage,&file_stage_bytes,SF_INSTALLER_PACKAGE_MAX,&bytes);
 if(r){sf_log("app install: read failed code=");sf_number(-r);sf_log("\n");return;}
 SfInstaller in;r=sf_installer_parse(&in,(const void*)file_stage,bytes);
 if(r){sf_log("app install: not a valid .sfi/.sflp code=");sf_number(-r);sf_log("\n");return;}
 if(sf_trust_revoked(&sf_trust,in.key_id)){sf_log("app install: signer revoked\n");return;}
 if(in.kind==SF_PKG_FILE_SFLP){
  unsigned entries=0;r=sf_rootfs_validate(in.payload,in.payload_bytes,&entries);
  if(r){sf_log("app install: invalid rootfs code=");sf_number(-r);sf_log("\n");return;}
  sf_log("app install: linux rootfs requires org.spiritfox.linux runtime\n");
  return;
 }
 SfPkgRepository repo={0,system_lookup};
 SfPkgPlan plan;r=sf_appmgr_plan_install(&pkg_state,&in,&sf_trust_store,&repo,&plan);
 if(r==SF_PKG_UNCHANGED){sf_log("app install: UNCHANGED\n");return;}
 if(r){sf_log("app install: failed code=");sf_number(-r);sf_log("\n");return;}
 r=pkg_commit(&plan,in.data,(uint32_t)in.bytes,in.payload,in.payload_bytes,0,0);
 sf_log(r?"app install: commit failed code=":"app install: COMMITTED\n");
 if(r)sf_number(-r),sf_log("\n");
}
static void app_remove(const char*id){
 int gate=pkg_root();if(gate){sf_log("app remove: permission denied\n");return;}
 SfPkgPlan plan;int r=sf_appmgr_plan_remove(&pkg_state,id,&plan);
 if(r){sf_log("app remove: failed code=");sf_number(-r);sf_log("\n");return;}
 r=pkg_commit_simple(&plan);
 sf_log(r?"app remove: commit failed\n":"app remove: COMMITTED\n");
}
static void app_run(const char*id){
 int index=sf_pkg_find_app(&pkg_state,id);
 if(index<0){sf_log("app run: not found\n");return;}
 const SfInstalledApp*a=&pkg_state.apps[index];
 if(a->flags&SF_APP_F_BROKEN){sf_log("app run: package missing or revoked\n");return;}
 if(a->kind==SF_APP_KIND_LINUX){sf_log("app run: linux runtime unavailable\n");return;}
 char path[SF_FS_PATH_MAX];hex_path(path,a->runtime_digest,"sfk");
 int pid=launch_app(path);
 if(pid<0){sf_log("app run: failed code=");sf_number(-pid);sf_log("\n");return;}
 sf_log("app run: pid ");sf_number((uint32_t)pid);sf_log("\n");
}
static void app_doctor(void){
 if(!pkg_ready){sf_log("app doctor: registry unavailable\n");return;}
 int errors=0;
 for(unsigned i=0;i<pkg_state.app_count;i++){
  const SfInstalledApp*a=&pkg_state.apps[i];
  uint32_t bytes=0;
  unsigned kind=a->kind==SF_APP_KIND_LINUX?SF_PKG_STORE_SFLP:SF_PKG_STORE_SFI;
  int r=sf_persist_pkg_size(kind,a->installer_digest,&bytes);
  if(r){sf_log("  ");sf_log(a->id);sf_log(" installer missing\n");errors++;}
  if(a->payload==SF_APP_PAYLOAD_SFK){
   r=sf_persist_pkg_size(SF_PKG_STORE_SFK,a->runtime_digest,&bytes);
   if(r){sf_log("  ");sf_log(a->id);sf_log(" runtime missing\n");errors++;}
  }
 }
 sf_log(errors?"app doctor: issues found\n":"app doctor: OK\n");
}
void pkg_module_line(char*line){
 char*words[3];int count=sf_arguments_split(line,words,3);
 if(!count||!strcmp(words[0],"list")){module_list();return;}
 if(!strcmp(words[0],"info")&&count==2){module_info(words[1]);return;}
 if(!strcmp(words[0],"install")&&count==2){module_install(words[1]);return;}
 if(!strcmp(words[0],"remove")&&count==2){module_remove(words[1]);return;}
 if(!strcmp(words[0],"start")&&count==2){module_start(words[1]);return;}
 if(!strcmp(words[0],"stop")&&count==2){module_stop(words[1]);return;}
 if(!strcmp(words[0],"autoremove")){module_autoremove();return;}
 sf_log("usage: module list|info <id>|install <pkg.sfmod>|remove <id>|start|stop <id>|autoremove\n");
}
void pkg_app_line(char*line){
 char*words[3];int count=sf_arguments_split(line,words,3);
 if(!count||!strcmp(words[0],"list")){app_list();return;}
 if(!strcmp(words[0],"info")&&count==2){app_info(words[1]);return;}
 if(!strcmp(words[0],"install")&&count==2){app_install(words[1]);return;}
 if(!strcmp(words[0],"remove")&&count==2){app_remove(words[1]);return;}
 if(!strcmp(words[0],"run")&&count>=2){app_run(words[1]);return;}
 if(!strcmp(words[0],"doctor")){app_doctor();return;}
 sf_log("usage: app list|info <id>|install <pkg.sfi|pkg.sflp>|remove <id>|run <id>|doctor\n");
}
