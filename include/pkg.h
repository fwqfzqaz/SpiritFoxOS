#ifndef SF_PKG_H
#define SF_PKG_H
#include "sf.h"
#include "package.h"
/* 模块管理器与应用管理器的共享数据模型与纯策略接口。
 *
 * 本层不访问磁盘、进程或 IPC：注册表、依赖解析、安装/卸载计划都是纯函数，
 * 便于宿主测试。sf-init 负责把计划交给事务层（sf-pkgtxn），由后者写包、
 * 提交 /boot/pkg.db 并更新内存表。 */
#define SF_MODULE_INSTALLED_MAX 32u
#define SF_MODULE_DEPS_MAX 8u
#define SF_MODULE_ID_MAX 64u
#define SF_ABI_TAG_MAX 32u
#define SF_APP_MAX 16u
#define SF_APP_REQS_MAX 16u
#define SF_APP_ID_MAX 64u
#define SF_MANIFEST_REQUIRES_MAX 16u
#define SF_PKG_STATE_BYTES 16384u
#define SF_PKG_PLAN_MODULES 32u
#define SF_PKG_PLAN_APPS 16u
#define SF_PKG_ARTIFACTS 48u
#define SF_PKG_ARTIFACT_NAME 80u
#define SF_MODULE_PACKAGE_MAX (256u*1024u)
#define SF_INSTALLER_PACKAGE_MAX (32u*1024u*1024u)
/* 1 表示“内容已存在，注册表无需改动”，与旧 install 的 UNCHANGED 一致。 */
#define SF_PKG_UNCHANGED 1

enum { SF_ORIGIN_SYSTEM, SF_ORIGIN_MANUAL, SF_ORIGIN_AUTO };
enum { SF_MODULE_F_BROKEN = 1u, SF_MODULE_F_PINNED = 2u };
enum { SF_APP_KIND_NATIVE, SF_APP_KIND_LINUX };
enum { SF_APP_PAYLOAD_SFK, SF_APP_PAYLOAD_ROOTFS };
enum { SF_APP_F_BROKEN = 1u, SF_APP_F_PRIMARY = 2u };
enum { SF_PKG_FILE_SFI, SF_PKG_FILE_SFLP };
/* 内容寻址包存储中的文件类型；后缀与 artifact 名一致。 */
enum { SF_PKG_STORE_SFMOD, SF_PKG_STORE_SFK, SF_PKG_STORE_SFI, SF_PKG_STORE_SFLP, SF_PKG_STORE_KINDS };
static inline const char*sf_pkg_store_ext(unsigned kind){
 static const char*ext[SF_PKG_STORE_KINDS]={"sfmod","sfk","sfi","sflp"};
 return kind<SF_PKG_STORE_KINDS?ext[kind]:0;
}
/* 已安装模块/应用里的依赖边只保存提供者索引；索引在每次快照加载时重建，
 * 跨快照不持久化。应用对系统模块的依赖只做校验，不写边（0xffff）。 */
#define SF_PKG_SYSTEM_PROVIDER 0xffffu

typedef struct {
 uint32_t min_version[3];        /* 含 */
 uint32_t max_version[3];        /* 不含；全 0xffffffff 表示无上界 */
 char abi[SF_ABI_TAG_MAX];       /* 可空；库模块按 ABI 绑定 */
} SfModuleRange;

typedef struct {
 uint16_t provider;              /* 目标注册表中的模块索引 */
 SfModuleRange range;
} SfModuleDep;

typedef struct {
 char id[SF_MODULE_ID_MAX];
 char abi[SF_ABI_TAG_MAX];       /* 库模块导出的 ABI 标签；其他模块为空 */
 uint32_t version[3];
 uint32_t origin;
 uint32_t flags;
 uint8_t digest[32];             /* .sfmod 内容 SHA-256 */
 uint8_t dep_count;
 SfModuleDep deps[SF_MODULE_DEPS_MAX];
} SfInstalledModule;

typedef struct {
 char id[SF_APP_ID_MAX];
 uint32_t version[3];
 uint32_t kind;                  /* NATIVE / LINUX */
 uint32_t payload;               /* SFK / ROOTFS */
 uint32_t generation;            /* ROOTFS 当前代次；SFK 为 0 */
 uint32_t flags;
 uint8_t installer_digest[32];
 uint8_t runtime_digest[32];
 uint8_t req_count;
 SfModuleDep reqs[SF_APP_REQS_MAX];
} SfInstalledApp;

typedef struct {
 uint64_t generation;
 uint32_t module_count;
 uint32_t app_count;
 SfInstalledModule modules[SF_MODULE_INSTALLED_MAX];
 SfInstalledApp apps[SF_APP_MAX];
} SfPkgState;

/* 解析器的输入：包内声明用 module ID，写入注册表时才绑定提供者索引。 */
typedef struct {
 char id[SF_MODULE_ID_MAX];
 SfModuleRange range;
} SfModuleReq;

typedef struct {
 SfInstalledModule record;       /* deps 的 provider 未绑定 */
 char dep_ids[SF_MODULE_DEPS_MAX][SF_MODULE_ID_MAX];
} SfModuleCandidate;

/* 签名清单中的 requires 项；由 rust/sfcore 的有界 CBOR 解析器填充。
 * 传入 SfPackage 视图时只使用 manifest/manifest_bytes 两个字段。 */
typedef struct {
 char module_id[SF_MODULE_ID_MAX];
 uint32_t min_version[3];
 uint32_t max_version[3];
 char abi[SF_ABI_TAG_MAX];
} SfManifestRequirement;
int sf_manifest_requires_raw(const uint8_t* manifest, uint64_t bytes, SfManifestRequirement* out, unsigned capacity);

/* lookup 返回：MISS=不存在，SYSTEM=固定基线已满足，REPO=候选包。 */
enum { SF_PKG_LOOKUP_MISS = 0, SF_PKG_LOOKUP_SYSTEM = 1, SF_PKG_LOOKUP_REPO = 2 };
typedef struct {
 void *ctx;
 int (*lookup)(void*, const char*, const SfModuleRange*, SfModuleCandidate*);
} SfPkgRepository;

typedef struct {
 char name[SF_PKG_ARTIFACT_NAME]; /* /pkgs 下的 "<sha256>.<ext>" */
 uint8_t digest[32];
 uint32_t bytes;
} SfPkgArtifact;

typedef struct {
 SfPkgState target;              /* 计划成功后的完整注册表 */
 uint64_t base_generation;
 char added_modules[SF_PKG_PLAN_MODULES][SF_MODULE_ID_MAX];
 unsigned added_count;
 char removed_modules[SF_PKG_PLAN_MODULES][SF_MODULE_ID_MAX];
 unsigned removed_count;
 char added_apps[SF_PKG_PLAN_APPS][SF_APP_ID_MAX];
 unsigned added_apps_count;
 char removed_apps[SF_PKG_PLAN_APPS][SF_APP_ID_MAX];
 unsigned removed_apps_count;
 SfPkgArtifact artifacts[SF_PKG_ARTIFACTS];
 unsigned artifact_count;
} SfPkgPlan;

/* 版本：三段十进制 uint32，严格无前导零；min 含、max 不含。 */
int sf_pkg_version_parse(uint32_t version[3], const char* text);
int sf_pkg_version_compare(const uint32_t a[3], const uint32_t b[3]);
int sf_pkg_range_contains(const SfModuleRange*, const uint32_t version[3], const char* abi);
int sf_pkg_range_intersect(SfModuleRange*, const SfModuleRange*);
int sf_pkg_range_any(const SfModuleRange*);

/* 注册表操作。所有失败路径都不改变状态。 */
void sf_pkg_state_init(SfPkgState*);
int sf_pkg_find_module(const SfPkgState*, const char* id);
int sf_pkg_find_app(const SfPkgState*, const char* id);
unsigned sf_pkg_module_refs(const SfPkgState*, unsigned module_index);
int sf_pkg_add_module(SfPkgState*, const SfInstalledModule*, const char dep_ids[SF_MODULE_DEPS_MAX][SF_MODULE_ID_MAX]);
int sf_pkg_remove_module(SfPkgState*, const char* id);
int sf_pkg_add_app(SfPkgState*, const SfInstalledApp*);
int sf_pkg_remove_app(SfPkgState*, const char* id);
int sf_pkg_state_check(const SfPkgState*);
/* 有界快照编解码：magic + 紧凑条目 + SHA-256 尾。超界返回 SF_NO_SPACE。 */
int sf_pkg_state_encode(const SfPkgState*, uint8_t* out, size_t capacity, uint32_t* bytes);
int sf_pkg_state_decode(SfPkgState*, const uint8_t* in, size_t bytes);

/* 计划：从当前快照复制目标状态，逐项修改并在结束时做完整校验。 */
void sf_pkg_plan_init(SfPkgPlan*, const SfPkgState*);
int sf_pkg_plan_add_module(SfPkgPlan*, const SfModuleCandidate*, uint32_t origin, const uint8_t digest[32], unsigned* index);
int sf_pkg_plan_add_app(SfPkgPlan*, const SfInstalledApp*);
int sf_pkg_plan_remove_module(SfPkgPlan*, const char* id);
int sf_pkg_plan_remove_app(SfPkgPlan*, const char* id);
int sf_pkg_plan_artifact(SfPkgPlan*, const uint8_t digest[32], const char* ext, uint32_t bytes);
int sf_pkg_plan_finish(SfPkgPlan*);

/* 安装闭包：已安装/系统满足则复用；缺失项从 repository 取候选并递归。
 * requirements 是顶层需求；plan 必须先由 sf_pkg_plan_init 初始化。
 * top_origin 指定顶层模块的安装来源（MANUAL/AUTO）。 */
int sf_pkg_resolve_modules(SfPkgPlan*, const SfPkgRepository*, const SfModuleReq* requirements, unsigned count, uint32_t top_origin);
/* 孤儿闭包：只清理 AUTO、非系统、入边为 0 的模块；消费者先于提供者。 */
int sf_pkg_collect_orphans(SfPkgState*, char removed[SF_PKG_PLAN_MODULES][SF_MODULE_ID_MAX], unsigned* count);
#endif
