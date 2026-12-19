#ifndef SF_FAT_STORE_H
#define SF_FAT_STORE_H
#include "fs_driver.h"
/* 持久化固定文件存储：在任意 SfFsVolume 上维护一组有界文件。
 *
 * 提交顺序为：文件数据 -> flush -> 单簇版本清单 -> flush。版本清单记录
 * 代次、卷标识和每个文件的长度与 SHA-256；挂载时逐文件校验，任何不一致
 * 都拒绝挂载（SF_BAD_FORMAT）。写盘失败会关闭卷并返回 SF_COMMIT_UNCERTAIN，
 * 与上层“结果不确定”语义一致。 */
#define SF_FAT_STORE_FILES 6u
#define SF_FAT_STORE_FILE_BYTES 16384u
#define SF_FAT_STORE_MANIFEST_BYTES 512u
#define SF_FAT_STORE_GEN_PATH "/boot/gen"
/* 驱动状态池：随存储对象一起分配，避免持久化服务依赖通用堆。 */
#define SF_FAT_STORE_POOL_BYTES 256u
typedef struct { char path[64]; uint32_t bytes; uint8_t data[SF_FAT_STORE_FILE_BYTES]; } SfFatStoreFile;
typedef struct {
 SfFsVolume*fs;
 uint64_t generation;
 uint8_t volume[16];
 unsigned ready;
 SfFatStoreFile files[SF_FAT_STORE_FILES];
 uint8_t scratch[SF_FAT_STORE_FILE_BYTES];
 uint8_t pool_memory[SF_FAT_STORE_POOL_BYTES];
 SfFsPool pool;
} SfFatStore;
/* volume 未挂载时按自动探测只读挂载；writable 由卷自身决定。 */
int sf_fat_store_mount(SfFatStore*,SfFsVolume*);
long sf_fat_store_get(SfFatStore*,const char*,void*,size_t);
int sf_fat_store_commit(SfFatStore*,const char*const*,const void*const*,const uint32_t*,unsigned);
int sf_fat_store_resize(SfFatStore*,const char*,uint64_t);
#endif
