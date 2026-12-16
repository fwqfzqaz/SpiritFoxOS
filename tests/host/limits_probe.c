/* 上限清单探针：从源码常量生成容量基线，避免文档与代码漂移。
 * tools/limits.py 编译并运行本文件，输出 LIMIT name=value 行。 */
#include <stdio.h>
#include "../../kernel/kernel.h"
#include "namespace.h"
#include "fs_layout.h"
#include "fat_store.h"
#include "net.h"

int main(void){
 printf("LIMIT sf_max_tasks=%u\n",SF_MAX_TASKS);
 printf("LIMIT sf_max_threads=%u\n",SF_MAX_THREADS);
 printf("LIMIT sf_max_cpus=%u\n",SF_MAX_CPUS);
 printf("LIMIT sf_cap_limit_max=%u\n",SF_CAP_LIMIT_MAX);
 printf("LIMIT sf_page_limit_max=%u\n",SF_PAGE_LIMIT_MAX);
 printf("LIMIT sf_task_page_bytes=%llu\n",(unsigned long long)SF_PAGE_LIMIT_MAX*SF_PAGE);
 printf("LIMIT sf_frame_limit=%u\n",(unsigned)SF_FRAME_LIMIT);
 printf("LIMIT sf_kernel_pool_bytes=%llu\n",(unsigned long long)SF_FRAME_LIMIT*SF_FRAME_BYTES);
 printf("LIMIT sf_ram_map_limit_bytes=%llu\n",(unsigned long long)SF_RAM_MAP_LIMIT);
 printf("LIMIT sf_endpoint_slots=%u\n",SF_ENDPOINT_SLOTS);
 printf("LIMIT sf_msg_bytes=%u\n",SF_MSG_BYTES);
 printf("LIMIT sf_ns_node_max=%u\n",SF_NS_NODE_MAX);
 printf("LIMIT sf_ns_handle_max=%u\n",SF_NS_HANDLE_MAX);
 printf("LIMIT sf_ns_description_max=%u\n",SF_NS_DESCRIPTION_MAX);
 /* 通用卷与持久化存储上限。 */
 printf("LIMIT sf_rw_max_volume_bytes=%llu\n",(unsigned long long)SF_FS_VOLUME_BYTES);
 printf("LIMIT sf_rw_max_inodes=%u\n",SF_NS_VOL_NODE_MAX);
 printf("LIMIT sf_rw_file_max=%u\n",SF_FAT_STORE_FILE_BYTES);
 printf("LIMIT sf_rw_name_max=%u\n",SF_FS_NAME_MAX);
 printf("LIMIT sf_rw_path_max=%u\n",SF_FS_PATH_MAX);
 printf("LIMIT sf_fat_store_files=%u\n",SF_FAT_STORE_FILES);
 printf("LIMIT sf_fs_volume_sectors=%llu\n",(unsigned long long)SF_FS_VOLUME_SECTORS);
 printf("LIMIT sf_fs_disk_bytes=%llu\n",(unsigned long long)SF_FS_DISK_BYTES);
 printf("LIMIT sf_net_conn_max=%u\n",SF_NET_CONN_MAX);
 printf("LIMIT sf_net_payload_max=%u\n",SF_NET_CONN_PAYLOAD_MAX);
 printf("LIMIT sf_dma_bytes=%u\n",(unsigned)SF_DMA_BYTES);
 printf("LIMIT sf_fb_bytes=%u\n",(unsigned)SF_FB_BYTES);
 printf("LIMIT sf_image_max=%u\n",(unsigned)SF_IMAGE_MAX);
 return 0;
}
