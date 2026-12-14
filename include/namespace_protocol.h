#ifndef SF_NAMESPACE_PROTOCOL_H
#define SF_NAMESPACE_PROTOCOL_H
#include "sf.h"
/* Trusted init <-> sf-fs channel; never delegated to applications. Existing
 * application file operations and SfMessage layout are unchanged. */
enum {
 OP_NS_INIT=200,OP_NS_BACKENDS,OP_NS_CREATE,OP_NS_ASSIGN,OP_NS_PROJECT,
 OP_NS_PROTECT,OP_NS_MOUNT_CHECK,OP_NS_MOUNT_BEGIN,OP_NS_MOUNT_ENTRY,
 OP_NS_MOUNT_COMMIT,OP_NS_MOUNT_ABORT,OP_NS_OPEN,OP_NS_OPENAT,
 OP_NS_UNLINK,OP_NS_RMDIR,OP_NS_STAT,OP_NS_DUP,OP_NS_CLOSE,OP_NS_READ,
 OP_NS_PREAD,OP_NS_WRITE,OP_NS_TRUNCATE,OP_NS_SEEK,OP_NS_POLL,
 OP_NS_ENUMERATE,OP_NS_HANDOFF,OP_NS_REAP,OP_NS_UNMOUNT,OP_NS_ENUMERATE_AT,
 /* Absolute-path rename of a writable formatted-volume object. Appended so
  * every earlier wire value stays stable. */
 OP_NS_RENAME=229,
 /* Create a regular file beneath a writable directory handle; returns the new
  * handle so a delegated writer needs no ambient namespace authority. */
 OP_NS_CREATEAT=230,
 OP_NS_CB_CONSOLE=240,OP_NS_CB_READ,OP_NS_CB_WRITE,OP_NS_CB_TRUNCATE,
 OP_NS_CB_MOUNT_OPEN,OP_NS_CB_MOUNT_CLOSE,OP_NS_CB_PROJECTION,
 OP_NS_CB_STORAGE_LIVE,
 /* Bounded console input pull from the trusted root; the reply carries at
  * most SF_MSG_BYTES and never blocks inside the namespace service. */
 OP_NS_CB_CONSOLE_READ
};
enum { SF_NS_B_CONSOLE=1,SF_NS_B_READ=2,SF_NS_B_WRITE=4,
 SF_NS_B_TRUNCATE=8,SF_NS_B_MOUNT_OPEN=16,SF_NS_B_MOUNT_CLOSE=32,
 SF_NS_B_PROJECTION=64,SF_NS_B_ALL=127 };
#endif
