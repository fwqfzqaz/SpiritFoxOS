/* 整盘卷布局选择：GPT 双分区与 legacy 固定偏移。
 *
 * 这里只做“区域选择”，不解析任何文件系统细节：调用方拿到两个卷的 base
 * 与 sectors，再用 sf_fs_dev_partition/sf_fs_mount 挂载。逻辑独立成单元
 * 以便宿主测试覆盖无 GPT、单分区 GPT、双分区 GPT 与损坏 GPT 四种情况。
 */
#include "fs_layout.h"
#include "gpt.h"
#include <string.h>

int sf_layout_select(const SfFsDev*disk,SfVolumeLayout*out){
 if(!disk||!out||!disk->read||!disk->sectors)return SF_INVALID;
 memset(out,0,sizeof(*out));
 /* legacy：两块等长 FAT32 卷，与旧镜像和测试夹具保持一致。 */
 out->system_base=0;
 out->system_sectors=SF_FS_VOLUME_SECTORS;
 out->persist_base=SF_FS_PERSIST_LBA;
 out->persist_sectors=SF_FS_VOLUME_SECTORS;
 SfGpt gpt;
 int r=sf_gpt_parse(disk,&gpt);
 if(r==SF_NOT_FOUND)return 0;
 if(r)return r;
 uint8_t type[16];
 r=sf_gpt_guid(SF_GPT_GUID_BASIC_DATA,type);if(r)return r;
 unsigned index=0;
 r=sf_gpt_find(&gpt,type,0,&index);
 if(r)return r;
 const SfPartition*system=sf_gpt_at(&gpt,index);
 if(!system||!system->length)return SF_BAD_FORMAT;
 out->system_base=system->base;
 out->system_sectors=system->length;
 out->using_gpt=1;
 unsigned next=0;
 if(sf_gpt_find(&gpt,type,index+1,&next))return 0; /* 单分区：持久卷回退 */
 const SfPartition*persist=sf_gpt_at(&gpt,next);
 if(!persist||!persist->length)return SF_BAD_FORMAT;
 if(persist->base<system->base+system->length)return SF_BAD_FORMAT;
 out->persist_base=persist->base;
 out->persist_sectors=persist->length;
 out->flags|=SF_LAYOUT_PERSIST_EXT2;
 return 0;
}
