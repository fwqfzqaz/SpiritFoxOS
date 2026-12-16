#ifndef SF_PKG_MANAGER_H
#define SF_PKG_MANAGER_H
#include "pkg.h"
#include "install_package.h"
/* 模块管理器：只接受 .sfmod。应用管理器：只接受 .sfi / .sflp。
 * 两者都只生成计划；写包、提交注册表与错误回滚由调用方的事务层完成。 */
int sf_modmgr_plan_install(SfPkgState*,const void* package,uint64_t bytes,
                           const SfTrustStore*,const SfPkgRepository*,SfPkgPlan*);
int sf_modmgr_plan_remove(SfPkgState*,const char* id,SfPkgPlan*);
int sf_appmgr_plan_install(SfPkgState*,const SfInstaller*,const SfTrustStore*,
                           const SfPkgRepository*,SfPkgPlan*);
int sf_appmgr_plan_remove(SfPkgState*,const char* id,SfPkgPlan*);
/* 应用的直接模块需求：供运行期租约与诊断使用。 */
int sf_appmgr_requirements(const SfPkgState*,const SfInstalledApp*,SfModuleReq*,unsigned capacity);
#endif
