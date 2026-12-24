#ifndef SF_NAMESPACE_RUNTIME_H
#define SF_NAMESPACE_RUNTIME_H
#include "namespace_control.h"
#include "fs_driver.h"
typedef int64_t(*SfNsBrokerExchange)(void*,SfMessage*);
void sf_nsv_init(SfNsBrokerExchange,void*);
int64_t sf_nsv_dispatch(uint32_t,SfMessage*);
/* 挂载一个通用文件系统卷为 /disk。驱动由 sf_fs_mount 自动探测，上层不
 * 关心具体格式；目录与文件节点通过卷内绝对路径寻址。 */
int sf_nsv_mount(SfFsDev*,int writable,unsigned*format);
/* 在 dev 描述的卷上建立文件系统并写入引导用的 readme。 */
int sf_nsv_format(SfFsDev*);
void sf_nsv_detach(void);
int sf_nsv_ready(void);
int sf_nsv_faulted(void);
/* 供读取服务使用的槽位接口：查找、读取与枚举。 */
int sf_nsv_find(const char*path);
long sf_nsv_slot_read(unsigned slot,uint64_t offset,void*out,size_t bytes);
int sf_nsv_slot_info(unsigned slot,char*path,size_t capacity,uint64_t*bytes);
/* 槽位属性：直接转调驱动 getattr，额外给出 atime/mtime/ctime 与 links。
 * 线上协议仍是固定 32 字节 SfFileStat，时间戳只在进程内可见。 */
int sf_nsv_slot_attr(unsigned slot,SfFsAttr*out);
#endif
