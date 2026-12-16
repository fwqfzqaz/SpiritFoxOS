#ifndef SF_PERSIST_VERIFY_H
#define SF_PERSIST_VERIFY_H
#include "persist_snapshot.h"
#include "fs_driver.h"

#define SF_PERSIST_VERIFY_NS 30000000000ull
/* FAT32 卷的候选校验会读取 BPB、FAT、目录与文件簇；上限取保守值。 */
#define SF_PERSIST_VERIFY_READS 1024u
typedef int (*SfPersistVolumeVerify)(const SfPersistSnapshot*,SfFsReadSector,void*,SfPersistSnapshot*);
typedef struct {uint64_t last_nonce;int attempted;} SfPersistVerify;
typedef struct {
 void*context;
 int64_t(*send)(void*,SfMessage*);
 int64_t(*receive)(void*,SfMessage*,uint64_t);
 int(*now)(void*,uint64_t*);
 void(*close)(void*,uint64_t);
} SfPersistVerifyTransport;
int persist_verify_dispatch(SfPersistVerify*,int64_t,const SfMessage*,uint64_t,int,
                            SfPersistVolumeVerify,const SfPersistVerifyTransport*,SfPersistSnapshot*);
void persist_verify_reply(SfMessage*,int,uint64_t,const SfPersistSnapshot*);
#endif
