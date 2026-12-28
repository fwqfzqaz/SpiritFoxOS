#ifndef SF_NAMESPACE_STATE_H
#define SF_NAMESPACE_STATE_H
#include "namespace.h"

/* Server-local only. After checking descriptions, run prepare with the tree
 * intact. A nonzero result changes no nodes; no callback runs after commit. */
int sf_ns_unmount_after(SfNamespace*,unsigned,int(*prepare)(void*),void*);

/* Service implementation and deliberate white-box host fixtures only.
 * Clients use the opaque pointer and namespace functions. */
typedef struct {char path[SF_NS_PATH_MAX];uint8_t type,readonly,reserved;uint16_t mode,writers;uint32_t size,head,external,mount_tag,owner_uid,owner_gid;uint8_t data[1024];} SfNode;
typedef struct {uint32_t node,offset,mode,refs;} SfDescription;
typedef struct {uint32_t owner,generation,description;} SfFileHandle;

struct SfNamespace {SfNode nodes[SF_NS_NODE_MAX];SfDescription descriptions[SF_NS_DESCRIPTION_MAX];SfFileHandle handles[SF_NS_HANDLE_MAX];long(*console)(const void*,size_t);SfNsConsoleRead console_read;long(*external_read)(unsigned,uint64_t,void*,size_t);long(*external_write)(unsigned,uint64_t,const void*,size_t);int(*external_truncate)(unsigned,uint64_t);int(*mount_open)(unsigned);void(*mount_close)(unsigned);long(*projection_read)(unsigned,uint64_t,void*,size_t);int(*dir_create)(void*,const char*,int,uint32_t,unsigned,uint32_t*);int(*dir_remove)(void*,const char*,int,uint32_t);int(*dir_rename)(void*,const char*,const char*,uint32_t);int(*dir_assign)(void*,const char*,uint32_t,uint32_t,unsigned);void*dir_context;int(*dir_times)(void*,const char*,SfNsTimes*);};
#endif
