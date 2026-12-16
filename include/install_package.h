#ifndef SF_INSTALL_PACKAGE_H
#define SF_INSTALL_PACKAGE_H
#include "pkg.h"
/* 安装包容器：.sfi（native）与 .sflp（Linux 文件树）。
 * 两者都不可执行；它们只携带签名清单和载荷。native 载荷是完整 .sfk，
 * Linux 载荷是有界文件树归档。 */
#define SF_INSTALLER_MAGIC_SFI "SFINST01"
#define SF_INSTALLER_MAGIC_SFLP "SFLP0001"
#define SF_INSTALLER_HEADER_BYTES 136u
#define SF_INSTALLER_SIGNATURE_BYTES 64u
#define SF_INSTALLER_MANIFEST_MAX 65536u
#define SF_ROOTFS_MAX_ENTRIES 256u
#define SF_ROOTFS_PATH_MAX 192u
enum { SF_ROOTFS_FILE = 1, SF_ROOTFS_DIR = 2 };
typedef struct {
 uint32_t kind;                  /* SF_PKG_FILE_SFI / SFLP */
 const uint8_t* data;
 uint64_t bytes;
 const uint8_t* manifest;
 uint32_t manifest_bytes;
 const uint8_t* payload;
 uint32_t payload_bytes;
 const uint8_t* signature;
 uint8_t key_id[32];
} SfInstaller;
typedef struct {
 char path[SF_ROOTFS_PATH_MAX];
 uint32_t type;
 uint32_t mode;
 uint32_t bytes;
 uint8_t digest[32];
 const uint8_t* data;
} SfRootfsEntry;
/* 只做结构、长度与摘要检查；签名与信任策略由 sf_installer_verify。 */
int sf_installer_parse(SfInstaller*, const void*, uint64_t);
int sf_installer_verify(SfInstaller*, const SfTrustStore*);
int sf_installer_text(const SfInstaller*, const char* key, char* out, size_t size);
int sf_installer_requires(const SfInstaller*, SfManifestRequirement*, unsigned capacity);
/* 逐项遍历并校验 Linux 归档：路径边界、类型、大小与逐文件 SHA-256。
 * offset 由调用方持有；返回 1 表示还有条目，0 表示正常结束。 */
int sf_rootfs_next(const uint8_t* archive, uint32_t bytes, uint32_t* offset, SfRootfsEntry*);
int sf_rootfs_validate(const uint8_t* archive, uint32_t bytes, unsigned* entries);
#endif
