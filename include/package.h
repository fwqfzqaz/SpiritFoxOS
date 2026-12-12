#ifndef PACKAGE_H
#define PACKAGE_H
#include "sf.h"
#define SF_PACKAGE_MAX (32u*1024u*1024u)
#define SF_TRUST_MAX 8u
#define SF_TRUST_MODULE 1u
#define SF_TRUST_APP 2u
/* Bounded import/export metadata for the relative-v1 profile. Names are short
 * C identifiers, ABIs are versioned runtime library tags. */
#define SF_NATIVE_ROLE_PROCESS 0u
#define SF_NATIVE_ROLE_LIBRARY 1u
#define SF_NATIVE_NAME_MAX 32u
#define SF_NATIVE_ABI_MAX 32u
#define SF_NATIVE_IMPORT_MAX 32u
#define SF_NATIVE_EXPORT_MAX 64u
typedef struct { uint8_t public_key[32]; uint32_t usage,revoked; } SfTrustKey;
_Static_assert(sizeof(SfTrustKey)==40,"trust key host ABI");
typedef struct { const SfTrustKey *keys; uint32_t count; } SfTrustStore;
typedef struct { uint32_t type,flags; uint64_t offset,bytes,memory,rva,alignment; } SfSection;
_Static_assert(sizeof(SfSection)==48,"package section host ABI");
typedef struct {
 const uint8_t *data,*manifest,*key_id; uint64_t bytes,manifest_bytes,entry,signature;
 uint32_t count; uint16_t kind; uint16_t native_profile;
 uint64_t relocation_offset; uint32_t relocation_count;
 uint64_t import_relocation_offset; uint32_t import_relocation_count;
 const uint8_t *import_table,*export_table;
 uint16_t import_count,export_count,native_role;
 SfSection sections[64];
} SfPackage;
/* rust/sfcore 的 package.rs 以 #[repr(C)] 镜像本结构并做同等编译期断言。 */
_Static_assert(sizeof(SfPackage)==3192,"package view host ABI");
_Static_assert(offsetof(SfPackage,sections)==120,"package sections offset");
/* Runtime revocations overlay the immutable purpose-aware policy. */
typedef struct { SfTrustStore policy; unsigned revoked; uint8_t revoked_ids[SF_TRUST_MAX][32]; } SfRuntimeTrust;
extern SfRuntimeTrust sf_trust;
uint16_t sf_u16(const uint8_t *);
uint32_t sf_u32(const uint8_t *);
uint64_t sf_u64(const uint8_t *);
void sf_sha256(uint8_t out[32],const uint8_t *data,size_t bytes);
int sf_package_open(SfPackage *,const void *,uint64_t,const uint8_t public_key[32]);
/* 容器布局、段表、清单与 app 校验（签名之前的部分）。返回值只描述结构
 * 合法性：视图未经验签，运行时不得据其装载，仅供 fuzz/离线分析使用。 */
int sf_package_parse(SfPackage *,const void *,uint64_t);
int sf_trust_validate(const SfTrustStore *);
int sf_package_open_trusted(SfPackage *,const void *,uint64_t,const SfTrustStore *);
int sf_package_open_set(SfPackage *,const void *,uint64_t,const uint8_t (*keys)[32],unsigned);
int sf_trust_init(SfRuntimeTrust *,const SfTrustStore *);
int sf_trust_revoke(SfRuntimeTrust *,const uint8_t key_id[32]);
int sf_trust_revoked(const SfRuntimeTrust *,const uint8_t key_id[32]);
int sf_trust_open(const SfRuntimeTrust *,SfPackage *,const void *,uint64_t);
/* 清单解析由 rust/sfcore 的 package.rs 提供：CBOR 游标、文本读取与原生
 * 导入/导出/重定位元数据校验都是“有界缓冲 + 错误码 + 纯计算”，
 * 容器布局与签名验证仍在 services/package.c。 */
int sf_manifest_validate(const uint8_t *,uint64_t);
int sf_manifest_text(const SfPackage *,const char *key,char *out,size_t size);
int sf_manifest_capability(const SfPackage *,const char *);
int sf_manifest_app_abi(const SfPackage *);
int sf_manifest_app_budget(const SfPackage *);
int sf_manifest_native_profile(SfPackage *);
int sf_native_relocations_validate(const SfPackage *);
int sf_native_import(const SfPackage *,unsigned,char[SF_NATIVE_NAME_MAX],char[SF_NATIVE_ABI_MAX],uint64_t *);
int sf_native_export(const SfPackage *,unsigned,char[SF_NATIVE_NAME_MAX],char[SF_NATIVE_ABI_MAX],uint64_t *);
int sf_native_library(const SfPackage *,char *,size_t);
int sf_bundle_find(const void *,uint64_t,const char *,const uint8_t **,uint64_t *);
#endif
