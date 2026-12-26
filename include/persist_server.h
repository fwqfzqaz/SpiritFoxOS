#ifndef PERSIST_SERVER_H
#define PERSIST_SERVER_H
#include <stddef.h>
#include <stdint.h>
#include "sf.h"
/* Volume-side API used only by the sf-persist process. The volume, transaction
 * banks and update state live in that address space; sf-init talks to them
 * exclusively through include/persistence.h. */
int persist_mount(uint64_t*notes_bytes);
/* 由 sf-persist 在块设备 attach 后设置整盘容量，用于定位 GPT /persist。 */
void persist_set_disk_capacity(uint64_t bytes);
int persist_volume_ready(void);
int persist_notes_size(uint64_t*);
int persist_quiescent(void);
int persist_metadata_dispatch(int64_t sender,SfMessage*);
long persist_notes_read(uint64_t offset,void*out,size_t bytes);
long persist_notes_write(uint64_t offset,const void*data,size_t bytes);
int persist_notes_truncate(uint64_t bytes);
int persist_stage(uint64_t offset,const void*data,size_t bytes);
size_t persist_staged_bytes(void);
int persist_install(void);
int persist_begin(void);
int persist_finish(int success);
int persist_revoke(void);
long persist_export(int preview);
const uint8_t* persist_export_data(void);
long persist_revoked_list(void*out,size_t capacity);
void persist_status(void);
/* 安装注册表与内容寻址包存储的卷侧处理；参数是已验证的 RPC 消息。 */
int persist_pkgdb_get(SfMessage*);
int persist_pkgdb_put(SfMessage*);
int persist_pkg_put(SfMessage*);
int persist_pkg_get(SfMessage*);
int persist_pkg_delete(SfMessage*);
#endif
