/* U1 容量规划：验证启动期内存图解析、物理地址窗口裁剪、保留区排除、
 * 进程预算折算与页配额失败关闭。宿主用与内核相同的 memory.c 代码路径。 */
#include <stdio.h>
#include <string.h>
#include "../../kernel/kernel.h"
Task tasks[SF_MAX_THREADS];
static unsigned checks;
#define CHECK(x) do{checks++;if(!(x)){printf("CAPACITY FAIL line %d: %s\n",__LINE__,#x);return 1;}}while(0)
static BootMemory map[8];
static SfBootInfo info;
static void entry(unsigned slot,uint64_t physical,uint64_t pages,uint32_t type){
 map[slot]=(BootMemory){physical,0,pages,0,type,0};
}
int main(void){
 memset(&info,0,sizeof(info));
 info.memory_map=(uint64_t)map;
 /* 16 MiB @16 MiB、32 MiB @128 MiB、1 MiB @1 MiB、贴 1 GiB 边界 16 MiB。 */
 entry(0,0x01000000ull,4096,7);
 entry(1,0x08000000ull,8192,7);
 entry(2,0x00100000ull,256,7);
 entry(3,0x3ff00000ull,4096,7);
 /* 排除保留类型，加入超过 1 GiB 和 4 GiB 的可用内存。 */
 entry(4,0x02000000ull,4096,2);
 entry(5,0x41000000ull,8192,7);
 entry(6,0x100000000ull,4096,7);
 info.memory_map_entry_count=7;
 SfMemoryPlan plan;
 CHECK(memory_plan(&info,&plan)==SF_OK);
 /* 16 + 32 + 1 + 16 + 32 + 16 = 113 MiB。 */
 CHECK(plan.bytes==113ull*1024*1024);
 CHECK(plan.frames==28928);
 CHECK(plan.reserved==(uint32_t)(SF_PHYSICAL_FRAME_LIMIT-28928));
 /* 空/异常输入必须拒绝，而不是给出乐观结果。 */
 SfBootInfo bad=info;bad.memory_map=0;
 CHECK(memory_plan(&bad,&plan)==SF_INVALID);
 bad=info;bad.memory_map_entry_count=0;
 CHECK(memory_plan(&bad,&plan)==SF_INVALID);
 bad=info;bad.memory_map_entry_count=4096;
 CHECK(memory_plan(&bad,&plan)==SF_INVALID);
 CHECK(memory_plan(&info,0)==SF_INVALID);
 /* A reserved descriptor must not overlap a usable span. Order is arbitrary. */
 info.memory_map_entry_count=2;
 entry(0,0x01002000ull,2,2);
 entry(1,0x01000000ull,4,7);
 CHECK(memory_plan(&info,&plan)==SF_BAD_FORMAT&&!plan.frames&&!plan.bytes&&!plan.reserved);
 entry(0,0x01000000ull,4,7);
 CHECK(memory_plan(&info,&plan)==SF_BAD_FORMAT&&!plan.frames&&!plan.bytes);
 entry(0,0x01004000ull,2,4);
 CHECK(memory_plan(&info,&plan)==SF_OK&&plan.frames==6&&plan.bytes==6*SF_FRAME_BYTES);
 /* A descriptor can end at the last physical page or exceed that boundary. */
 entry(0,UINT64_MAX-(SF_FRAME_BYTES-1),1,0);
 CHECK(memory_plan(&info,&plan)==SF_OK&&plan.frames==4);
 entry(0,UINT64_MAX-(SF_FRAME_BYTES-1),2,0);
 CHECK(memory_plan(&info,&plan)==SF_BAD_FORMAT&&!plan.frames&&!plan.bytes);
 entry(0,0x01004001ull,1,7);
 CHECK(memory_plan(&info,&plan)==SF_BAD_FORMAT&&!plan.frames);
 entry(0,0x01004000ull,0,7);
 CHECK(memory_plan(&info,&plan)==SF_BAD_FORMAT&&!plan.frames);
 /* 排除低 1 MiB 和 8 GiB 以上，保留跨上界描述符的最后一帧。 */
 memset(map,0,sizeof(map));
 entry(0,0x0ull,256,7);
 entry(1,SF_RAM_MAP_LIMIT,4096,7);
 info.memory_map_entry_count=2;
 CHECK(memory_plan(&info,&plan)==SF_OK&&!plan.frames&&!plan.bytes);
 entry(1,SF_RAM_MAP_LIMIT-SF_FRAME_BYTES,2,7);
 CHECK(memory_plan(&info,&plan)==SF_OK&&plan.frames==1&&plan.bytes==SF_FRAME_BYTES);
 /* ExitBootServices 后的 BootServicesData(4) 可回收，必须计入。 */
 memset(map,0,sizeof(map));
 entry(0,0x01000000ull,256,4);
 info.memory_map_entry_count=1;
 CHECK(memory_plan(&info,&plan)==SF_OK&&plan.frames==256&&plan.bytes==1024*1024);
 /* 启动初始化后容量查询应与规划一致；宿主页池仍以固定后备数组承载。 */
 memset(map,0,sizeof(map));
 entry(0,0x01000000ull,4096,7);
 entry(1,0x08000000ull,8192,7);
 info.memory_map_entry_count=2;
 memory_init(&info);
 CHECK(page_pool_total()==12288);
 CHECK(page_pool_free()==12288);
 CHECK(capacity_task_budget()==((uint32_t)96<SF_MAX_TASKS?(uint32_t)96:SF_MAX_TASKS)); /* 12288/128，夹在 8..SF_MAX_TASKS */
 /* 页配额：超出后 page_alloc 返回 0（调用方映射 SF_NO_SPACE），不误用页。 */
 tasks[0].pid=1;tasks[0].main=1;tasks[0].state=T_READY;tasks[0].page_limit=4;
 void*p0=page_alloc(1),*p1=page_alloc(1),*p2=page_alloc(1),*p3=page_alloc(1);
 CHECK(p0&&p1&&p2&&p3&&tasks[0].page_count==4);
 CHECK(page_pool_free()==12288-4);
 CHECK(!page_alloc(1)&&tasks[0].page_count==4);
 page_free_phys(1,(uint64_t)p2);
 CHECK(tasks[0].page_count==3&&page_pool_free()==12288-3);
 pages_free(1);
 CHECK(!tasks[0].page_count&&page_pool_free()==12288);
 /* 预算下限：极小可用内存仍给出至少 8 个进程槽。 */
 memset(map,0,sizeof(map));
 entry(0,0x01000000ull,64,7); /* 256 KiB */
 info.memory_map_entry_count=1;
 memory_init(&info);
 CHECK(page_pool_total()==64&&capacity_task_budget()==8);
 printf("CAPACITY PASS: %u checks; high RAM, address windows, reserved ranges, budget and quota\n",checks);
 return 0;
}
