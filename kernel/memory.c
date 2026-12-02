#include "kernel.h"
/* 物理页框与用户地址空间管理。启动期从固件内存图发现可用区间；
 * 低位 RAM 使用身份映射，其余可用 RAM 使用内核共享映射。
 * 页框分配和归还时清零。宿主使用固定后备数组。 */
#define PTE_MMIO (1ull<<9)
#define PTE_FRAMEBUFFER (1ull<<10)
#define RAM_PML4_INDEX 256u
#define RAM_VIRTUAL_BASE 0xffff800000000000ull
#ifdef SF_HOST_TEST
#define POOL_PAGES SF_PAGE_LIMIT_MAX
static uint8_t host_pool[POOL_PAGES][SF_FRAME_BYTES] __attribute__((aligned(4096)));
static uint32_t host_owner[POOL_PAGES];
static uint32_t frame_total=POOL_PAGES,frame_free=POOL_PAGES,frame_cursor;
static uint32_t host_plan_frames;static uint64_t host_plan_bytes;
#define FRAME_SCAN ((uint32_t)POOL_PAGES)
#else
static uint64_t frame_used[SF_PHYSICAL_FRAME_LIMIT/64];
static uint32_t frame_owner[SF_PHYSICAL_FRAME_LIMIT];
static uint32_t frame_total,frame_free,frame_cursor,frame_scan;
static int frame_ready;
#define FRAME_SCAN frame_scan
static uint64_t high_pdpt[512] __attribute__((aligned(4096)));
static uint64_t high_pd[SF_RAM_MAP_LIMIT>>30][512] __attribute__((aligned(4096)));
#endif
static uint64_t high_p4_entry;
static uint64_t kernel_pd[512] __attribute__((aligned(4096)));
/* 内核侧 MMIO 虚拟窗口（0xfed90000=VT-d 寄存器基址；511 项=按设备动态窗口）。 */
static uint64_t mmio_pd[512] __attribute__((aligned(4096))),mmio_pt[512] __attribute__((aligned(4096)));
/* IOAPIC 与 VT-d 寄存器同处 0xFEC00000 起的 2 MiB 窗口；单独一页页表
 * 避免与共享 mmio_pt 的 0 号项（LAPIC）冲突。 */
static uint64_t ioapic_pt[512] __attribute__((aligned(4096)));
static int mmio_ready,device_ready;
static uint64_t device_pt[512] __attribute__((aligned(4096)));
static uint64_t*boot_mmio_pd;
static uint64_t ap_p4[512] __attribute__((aligned(4096))),ap_p3[512] __attribute__((aligned(4096)));
/* 固件 framebuffer 所在 1 GiB 区域的共享 PD：内核在任务 CR3 下处理
 * SYS_LOG 时会写屏幕，若任务地址空间缺少该区域就会触发页错误。 */
static uint64_t fb_pd[512] __attribute__((aligned(4096)));
static unsigned fb_group;
static int fb_ready;
int space_fb_init(uint64_t base,uint64_t bytes){
 if(!base||!bytes||base>0x100000000ull||bytes>0x100000000ull-base)return SF_DENIED;
 unsigned group=(unsigned)(base>>30);if(group>3)return SF_DENIED;
 if(group==3){
  uint64_t first=(base>>21)&511u,last=((base+bytes-1)>>21)&511u;
  for(uint64_t i=first;i<=last;i++)mmio_pd[i]=(0xc0000000ull+i*0x200000ull)|0x9b|NX;
  mmio_ready=1;return 0;
 }
 if(!group)return 0; /* 0..1 GiB 已由 kernel_pd 直映 */
 if(group!=2)return SF_DENIED; /* 1..2 GiB 是用户窗口，不能整段占用 */
 for(unsigned i=0;i<512;i++)fb_pd[i]=0;
 uint64_t first=(base>>21)&511u,last=((base+bytes-1)>>21)&511u;
 for(uint64_t i=first;i<=last;i++)fb_pd[i]=((uint64_t)group*0x40000000ull+i*0x200000ull)|0x9b|NX;
 fb_group=group;fb_ready=1;return 0;
}
/* 把 VT-d 寄存器窗口挂进内核页表：引导页表中的 2 MiB 段改写为 RW+NX，
 * 并在 mmio_pd/mmio_pt 中建立等价的用户侧只读映射结构（供设备窗口复用）。 */
int space_mmio_init(uint64_t address){
 if(address!=0xfed90000ull)return SF_DENIED;uint64_t cr3;__asm__ volatile("mov %%cr3,%0":"=r"(cr3));
 uint64_t*p4=(void*)cr3,*p3=(void*)(p4[0]&0x000ffffffffff000ull),*p2=(void*)(p3[3]&0x000ffffffffff000ull);
 if(!(p3[3]&1)||!(p2[(address>>21)&511]&128))return SF_BAD_FORMAT;
 p2[(address>>21)&511]=(address&~0x1fffffull)|0x9b|NX;__asm__ volatile("mov %0,%%cr3"::"r"(cr3):"memory");
 mmio_pd[(address>>21)&511]=(uint64_t)mmio_pt|3;mmio_pt[(address>>12)&511]=address|0x1b|NX;boot_mmio_pd=p2;mmio_ready=1;device_ready=1;return 0;
}
/* 把 0xFEE00000 LAPIC 页挂进引导页表与共享 mmio_pd；所有 CPU 与所有地址空间都可见。 */
void space_apic_init(void){
 uint64_t cr3;__asm__ volatile("mov %%cr3,%0":"=r"(cr3));
 uint64_t*p4=(void*)cr3,*p3=(void*)(p4[0]&0x000ffffffffff000ull);
 if(!(p3[3]&1))return;uint64_t*p2=(void*)(p3[3]&0x000ffffffffff000ull);
 p2[(0xfee00000ull>>21)&511]=0xfee00000ull|0x9b|NX;
 mmio_pd[(0xfee00000ull>>21)&511]=(uint64_t)mmio_pt|3;mmio_pt[0]=0xfee00000ull|0x1b|NX;
 boot_mmio_pd=p2;mmio_ready=1;__asm__ volatile("mov %0,%%cr3"::"r"(cr3):"memory");
}
/* 把 0xFEC00000 IOAPIC 页挂进引导页表与共享 mmio_pd。该 2 MiB 段同时
 * 容纳 0xFED90000 VT-d 寄存器，因此新建一页页表并保留 VT-d 映射。 */
int space_ioapic_init(void){
 uint64_t cr3;__asm__ volatile("mov %%cr3,%0":"=r"(cr3));
 uint64_t*p4=(void*)cr3,*p3=(void*)(p4[0]&0x000ffffffffff000ull);
 if(!(p3[3]&1))return SF_BAD_FORMAT;
 uint64_t*p2=(void*)(p3[3]&0x000ffffffffff000ull);unsigned index=(0xfec00000ull>>21)&511;
 if(!(p2[index]&128))return SF_BAD_FORMAT;
 p2[index]=0xfec00000ull|0x9b|NX;
 ioapic_pt[0]=0xfec00000ull|0x1b|NX;
 if(mmio_ready)ioapic_pt[(0xfed90000ull>>12)&511]=0xfed90000ull|0x1b|NX;
 mmio_pd[index]=(uint64_t)ioapic_pt|3;boot_mmio_pd=p2;mmio_ready=1;
 __asm__ volatile("mov %0,%%cr3"::"r"(cr3):"memory");return 0;
}
/* AP 共享内核的低位、高位 RAM 与 LAPIC/VT-d 映射。 */
uint64_t space_ap_cr3(void){
 if(!kernel_pd[0])for(unsigned i=0;i<512;i++)kernel_pd[i]=i*0x200000ull|0x83;
 ap_p4[0]=(uint64_t)ap_p3|7;ap_p3[0]=(uint64_t)kernel_pd|3;if(mmio_ready)ap_p3[3]=(uint64_t)mmio_pd|3;
 ap_p4[RAM_PML4_INDEX]=high_p4_entry;
 if(fb_ready)ap_p3[fb_group]=(uint64_t)fb_pd|3;
 return(uint64_t)ap_p4;
}
/* 把内核自有 PCI 设备的 MMIO 页映射到 3..4 GiB 内的固定虚拟窗口。
 * 64 位 BAR 可能位于 4 GiB 以上，不能依赖恒等映射；窗口同时写入引导
 * 页表与共享 mmio_pd，使定时器在任意任务 CR3 下都能访问。 */
static uint64_t kernel_mmio_pt[512] __attribute__((aligned(4096)));
int space_map_kernel_mmio(uint64_t physical,uint64_t bytes,uint64_t virt){
 if(!bytes||bytes>0x200000ull||(physical&0xfffull)||(virt&0x1fffffull)||virt<0xc0000000ull||virt>=0x100000000ull||virt+0x200000ull>0x100000000ull)return SF_BAD_FORMAT;
 uint64_t cr3;__asm__ volatile("mov %%cr3,%0":"=r"(cr3));
 uint64_t*p4=(void*)cr3,*p3=(void*)(p4[0]&0x000ffffffffff000ull);
 if(!(p3[3]&1)||(p3[3]&128))return SF_BAD_FORMAT;
 boot_mmio_pd=(void*)(p3[3]&0x000ffffffffff000ull);
 uint64_t idx=(virt-0xc0000000ull)>>21;
 if((mmio_pd[idx]&1)&&(mmio_pd[idx]&~0xfffull)!=(uint64_t)kernel_mmio_pt)return SF_BUSY;
 memset(kernel_mmio_pt,0,sizeof(kernel_mmio_pt));
 for(uint64_t off=0;off<bytes;off+=4096u)kernel_mmio_pt[((virt+off)>>12)&511u]=(physical+off)|0x1b|NX;
 mmio_pd[idx]=(uint64_t)kernel_mmio_pt|0x3;
 boot_mmio_pd[idx]=(uint64_t)kernel_mmio_pt|0x3;
 mmio_ready=1;
 __asm__ volatile("mov %0,%%cr3"::"r"(cr3):"memory");
 if(smp_online()>1)smp_tlb_flush_all();
 return 0;
}
/* 为设备授予 MMIO 窗口：把物理页挂到 device_pt 并映射进所有地址空间的
 * 511 号 PD 项（引导页表与各任务页表共享该页表页），刷新 TLB 生效。 */
int space_device_mmio(uint64_t physical){
 if(!device_ready||(physical&4095)||physical>=0x1000000000000ull)return SF_DENIED;
 device_pt[0]=physical|0x1b|NX;mmio_pd[511]=(uint64_t)device_pt|3;boot_mmio_pd[511]=(uint64_t)device_pt|3;
 uint64_t cr3;__asm__ volatile("mov %%cr3,%0":"=r"(cr3));__asm__ volatile("mov %0,%%cr3"::"r"(cr3):"memory");return 0;
}
/* 仅转换 RAM 页框。设备和 framebuffer 保留独立的映射属性。 */
uint64_t page_physical(const void*address){
 uint64_t virt=(uint64_t)(uintptr_t)address;
#ifndef SF_HOST_TEST
 if(virt>=RAM_VIRTUAL_BASE)return virt-RAM_VIRTUAL_BASE;
#endif
 return virt;
}
static void *page_address(uint64_t physical){
#ifndef SF_HOST_TEST
 if(physical>=SF_KERNEL_WINDOW)return (void*)(uintptr_t)(RAM_VIRTUAL_BASE+physical);
#endif
 return (void*)(uintptr_t)physical;
}
static void *frame_ptr(uint32_t i){
#ifdef SF_HOST_TEST
 return host_pool[i];
#else
 return page_address((uint64_t)i*SF_FRAME_BYTES);
#endif
}
static int frame_index(uint64_t physical,uint32_t*out){
#ifdef SF_HOST_TEST
 uint64_t base=(uint64_t)host_pool;
 if(physical<base||physical>=base+sizeof(host_pool))return 0;
 *out=(uint32_t)((physical-base)/SF_FRAME_BYTES);return 1;
#else
 if(physical>=(uint64_t)frame_scan*SF_FRAME_BYTES||(physical&(SF_FRAME_BYTES-1)))return 0;
 *out=(uint32_t)(physical/SF_FRAME_BYTES);return 1;
#endif
}
static int frame_is_used(uint32_t i){
#ifdef SF_HOST_TEST
 return host_owner[i]!=0;
#else
 return(int)((frame_used[i>>6]>>(i&63))&1u);
#endif
}
static uint32_t frame_owner_get(uint32_t i){
#ifdef SF_HOST_TEST
 return host_owner[i];
#else
 return frame_owner[i];
#endif
}
static void frame_claim(uint32_t i,uint32_t pid){
#ifdef SF_HOST_TEST
 host_owner[i]=pid;
#else
 frame_used[i>>6]|=1ull<<(i&63);frame_owner[i]=pid;
#endif
 if(frame_free)frame_free--;
}
static void frame_release(uint32_t i){
#ifdef SF_HOST_TEST
 host_owner[i]=0;
#else
 frame_used[i>>6]&=~(1ull<<(i&63));frame_owner[i]=0;
#endif
 frame_free++;
}
/* 把一条固件内存描述符裁剪为可用帧区间：接受 EfiConventionalMemory(7) 以及
 * ExitBootServices 后固件保证不再使用的 EfiBootServicesCode/Data(3/4)，
 * 位于 [1 MiB, 8 GiB) 且不与内核镜像 [0,kernel_end) 重叠。LoaderCode/Data
 * (1/2) 是本内核与启动对象的实体，Runtime/ACPI/MMIO 一律不碰。 */
static int frame_type_usable(uint32_t type){return type==3u||type==4u||type==7u;}
/* Compare page indices so the end past the last representable address fits. */
static int memory_map_geometry(const BootMemory*map,uint64_t count){
 const uint64_t address_pages=UINT64_MAX/SF_FRAME_BYTES+1;
 for(uint64_t i=0;i<count;i++){
  uint64_t start=map[i].physical/SF_FRAME_BYTES;
  if((map[i].physical&(SF_FRAME_BYTES-1))||!map[i].pages||map[i].pages>address_pages-start)return SF_BAD_FORMAT;
  uint64_t end=start+map[i].pages;
  for(uint64_t j=0;j<i;j++){
   uint64_t previous=map[j].physical/SF_FRAME_BYTES;
   if(start<previous+map[j].pages&&previous<end)return SF_BAD_FORMAT;
  }
 }
 return SF_OK;
}
static int frame_range(const BootMemory*m,uint64_t kend,uint64_t*lo,uint64_t*hi){
 if(!frame_type_usable(m->type))return 0;
 uint64_t start=m->physical;
 if(start>=SF_RAM_MAP_LIMIT)return 0;
 uint64_t pages=(SF_RAM_MAP_LIMIT-start)/SF_FRAME_BYTES;
 if(m->pages<pages)pages=m->pages;
 uint64_t end=start+pages*SF_FRAME_BYTES;
 if(end<=SF_LOW_MEMORY)return 0;
 if(start<SF_LOW_MEMORY)start=SF_LOW_MEMORY;
 if(kend&&start<kend){
  if(end<=kend)return 0;
  start=(kend+SF_FRAME_BYTES-1)&~(uint64_t)(SF_FRAME_BYTES-1);
 }
 if(end<=start)return 0;
 *lo=start;*hi=end;return 1;
}
/* 纯规划：统计启动期可用的物理帧数与字节数，不修改分配器状态。 */
int memory_plan(const SfBootInfo*b,SfMemoryPlan*plan){
 if(!plan)return SF_INVALID;
 plan->bytes=0;plan->frames=0;plan->reserved=0;
 if(!b||!b->memory_map||!b->memory_map_entry_count||b->memory_map_entry_count>2048)return SF_INVALID;
 uint64_t kend=0;
#ifndef SF_HOST_TEST
 kend=(uint64_t)kernel_end;
#endif
 const BootMemory*map=(const void*)b->memory_map;
 int geometry=memory_map_geometry(map,b->memory_map_entry_count);
 if(geometry)return geometry;
 for(uint64_t i=0;i<b->memory_map_entry_count;i++){
  uint64_t lo,hi;if(!frame_range(&map[i],kend,&lo,&hi))continue;
  plan->bytes+=hi-lo;plan->frames+=(uint32_t)((hi-lo)/SF_FRAME_BYTES);
 }
 plan->reserved=(uint32_t)(SF_PHYSICAL_FRAME_LIMIT-plan->frames);
 return SF_OK;
}
#ifndef SF_HOST_TEST
/* Upper RAM tables use low frames while only the identity map is active.
 * The reserved frames have no task owner and stay outside the runtime pool. */
static uint64_t *reserve_low_table(uint32_t*next){
 while(*next<SF_FRAME_LIMIT&&frame_is_used(*next))(*next)++;
 if(*next==SF_FRAME_LIMIT)return 0;
 uint32_t index=(*next)++;
 frame_claim(index,0);
 uint64_t*table=frame_ptr(index);
 memset(table,0,SF_FRAME_BYTES);
 return table;
}
static int map_high_frames(uint64_t address,uint64_t end,uint32_t*next_low){
 const uint64_t large_page=0x200000ull;
 while(address<end){
  unsigned group=(unsigned)(address>>30);
  uint64_t*entry=&high_pd[group][(address>>21)&511];
  high_pdpt[group]=(uint64_t)(uintptr_t)high_pd[group]|3;
  if(!(address&(large_page-1))&&end-address>=large_page){
   *entry=address|0x83|NX;
   address+=large_page;
   continue;
  }
  uint64_t*table;
  if(*entry&1)table=page_address(*entry&0x000ffffffffff000ull);
  else{
   table=reserve_low_table(next_low);
   if(!table)return SF_NO_SPACE;
   *entry=page_physical(table)|3;
  }
  uint64_t boundary=(address|(large_page-1))+1;
  if(end<boundary)boundary=end;
  for(;address<boundary;address+=SF_FRAME_BYTES)table[(address>>12)&511]=address|3|NX;
 }
 return SF_OK;
}
static void install_high_map(void){
 uint64_t cr3;
 __asm__ volatile("mov %%cr3,%0":"=r"(cr3));
 uint64_t*p4=page_address(cr3);
 high_p4_entry=(uint64_t)(uintptr_t)high_pdpt|3;
 p4[RAM_PML4_INDEX]=high_p4_entry;
 __asm__ volatile("mov %0,%%cr3"::"r"(cr3):"memory");
}
#endif
/* 启动期初始化：先把窗口内全部帧标为占用，再释放固件声明可回收的区间。
 * 未调用前 guest 分配一律失败（失败关闭），不会误用固件/内核内存。 */
void memory_init(const SfBootInfo*b){
#ifdef SF_HOST_TEST
 SfMemoryPlan p;host_plan_frames=0;host_plan_bytes=0;
 if(b&&memory_plan(b,&p)==SF_OK){host_plan_frames=p.frames;host_plan_bytes=p.bytes;}
 for(uint32_t i=0;i<FRAME_SCAN;i++)host_owner[i]=0;
 frame_total=POOL_PAGES;frame_free=POOL_PAGES;frame_cursor=0;
#else
 for(uint32_t i=0;i<SF_PHYSICAL_FRAME_LIMIT/64;i++)frame_used[i]=~0ull;
 frame_total=0;frame_free=0;frame_cursor=0;frame_scan=0;
 SfMemoryPlan plan;
 if(memory_plan(b,&plan)!=SF_OK){panic("firmware memory map geometry");return;}
 uint64_t kend=(uint64_t)kernel_end;const BootMemory*map=(const void*)b->memory_map;
 for(uint64_t e=0;e<b->memory_map_entry_count;e++){
  uint64_t lo,hi;if(!frame_range(&map[e],kend,&lo,&hi))continue;
  uint32_t last=(uint32_t)(hi/SF_FRAME_BYTES);
  if(last>frame_scan)frame_scan=last;
  for(uint64_t a=lo;a<hi;a+=SF_FRAME_BYTES){
   uint32_t i=(uint32_t)(a/SF_FRAME_BYTES);
   frame_used[i>>6]&=~(1ull<<(i&63));frame_owner[i]=0;frame_free++;
  }
 }
 if(frame_scan>SF_FRAME_LIMIT){
  uint32_t next_low=SF_LOW_MEMORY/SF_FRAME_BYTES;
  for(uint64_t e=0;e<b->memory_map_entry_count;e++){
   uint64_t lo,hi;
   if(!frame_range(&map[e],kend,&lo,&hi)||hi<=SF_KERNEL_WINDOW)continue;
   if(lo<SF_KERNEL_WINDOW)lo=SF_KERNEL_WINDOW;
   if(map_high_frames(lo,hi,&next_low)!=SF_OK){panic("high RAM page tables");return;}
  }
  install_high_map();
  /* Start in high RAM when present, preserving the low pool for bootstrap use. */
  const uint32_t above_4g=0x100000000ull/SF_FRAME_BYTES;
  frame_cursor=frame_scan>above_4g?above_4g:(uint32_t)SF_FRAME_LIMIT;
 }
 frame_total=frame_free;
 frame_ready=1;
#endif
}
uint32_t page_pool_total(void){
#ifdef SF_HOST_TEST
 return host_plan_frames?host_plan_frames:frame_total;
#else
 return frame_total;
#endif
}
uint32_t page_pool_free(void){
#ifdef SF_HOST_TEST
 if(host_plan_frames){uint32_t used=POOL_PAGES-frame_free;return host_plan_frames>used?host_plan_frames-used:0;}
 uint32_t n=0;for(uint32_t i=0;i<FRAME_SCAN;i++)if(!host_owner[i])n++;return n;
#else
 return frame_free;
#endif
}
uint32_t page_pool_used(void){uint32_t total=page_pool_total(),free=page_pool_free();return total>free?total-free:0;}
/* 启动期进程预算：约每 128 页（512 KiB）槽位保留一个进程，夹在 8..SF_MAX_TASKS。
 * 256 MiB 机器即可达到 256；极小内存回落到 8 以上，避免零预算。 */
uint32_t capacity_task_budget(void){
 uint32_t frames=page_pool_total();if(!frames)return SF_MAX_TASKS;
 uint32_t b=frames/128;if(b<8)b=8;if(b>SF_MAX_TASKS)b=SF_MAX_TASKS;return b;
}
/* 校验 PID 归属：页配额记在进程主线程上。 */
static Task *page_owner(uint32_t pid){
 if(!pid||pid>INT32_MAX)return 0;
 for(unsigned i=0;i<SF_MAX_THREADS;i++){Task*t=&tasks[i];if(t->main&&t->pid==pid&&(t->state==T_EMPTY||t->state==T_READY||t->state==T_BLOCKED))return t;}
 return 0;
}
/* 分配一页：计入任务页配额（超限返回 0），清零后返回内核虚拟地址。 */
void *page_alloc(uint32_t pid){
 Task*t=page_owner(pid);if(!t||t->page_count>=t->page_limit)return 0;
#ifndef SF_HOST_TEST
 if(!frame_ready)return 0;
#endif
 uint32_t start=frame_cursor,total=FRAME_SCAN;
 for(uint32_t n=0;n<total;n++){
  uint32_t i=start+n;if(i>=total)i-=total;
  if(frame_is_used(i))continue;
  frame_claim(i,pid);frame_cursor=(i+1>=total)?0:i+1;
  t->page_count++;memset(frame_ptr(i),0,SF_FRAME_BYTES);return frame_ptr(i);
 }
 return 0;
}
/* 归还单个已分配但尚未映射的页（线程创建失败路径）。 */
void page_free_phys(uint32_t pid,uint64_t physical){
 uint32_t i;if(!pid||!frame_index(physical,&i))return;
 if(frame_owner_get(i)!=pid)return;
 memset(frame_ptr(i),0,SF_FRAME_BYTES);frame_release(i);
 Task*m=page_owner(pid);if(m&&m->page_count)m->page_count--;
}
/* 归还任务全部页：逐页清零防泄漏；同时把该 PID 任务页计数归零。 */
void pages_free(uint32_t pid){
 if(!pid||pid>INT32_MAX)return;
 for(uint32_t i=0;i<FRAME_SCAN;i++)if(frame_owner_get(i)==pid){memset(frame_ptr(i),0,SF_FRAME_BYTES);frame_release(i);}
 /* task_dead marks DEAD before freeing; construction rollback is EMPTY. */
 for(unsigned i=0;i<SF_MAX_THREADS;i++)if(tasks[i].pid==pid)tasks[i].page_count=0;
}
/* 新建地址空间：P4/P3 两级新建，P3 低 1 GiB 复用内核直映 PD（共享内核镜像），
 * MMIO 就绪后共享 mmio_pd。返回 P4 物理地址作为 CR3。 */
uint64_t space_new(uint32_t pid){
 if(!kernel_pd[0])for(unsigned i=0;i<512;i++)kernel_pd[i]=i*0x200000ull|0x83;
 uint64_t*p4=page_alloc(pid),*p3=page_alloc(pid);if(!p4||!p3)return 0;
 p4[0]=page_physical(p3)|7;p4[RAM_PML4_INDEX]=high_p4_entry;
 p3[0]=(uint64_t)kernel_pd|3;if(mmio_ready)p3[3]=(uint64_t)mmio_pd|3;
 if(fb_ready)p3[fb_group]=(uint64_t)fb_pd|3;return page_physical(p4);
}
/* 查找/按需创建三级页表项路径；v 必须位于用户窗口 [SF_BASE,0x80000000)。 */
static uint64_t *pte(Task*t,uint64_t v,int create){
 if(v<SF_BASE||v>=0x80000000ull)return 0;
 uint64_t *p4=page_address(t->cr3),*p3=page_address(p4[0]&0x000ffffffffff000ull);
 unsigned a=v>>30,b=(v>>21)&511,c=(v>>12)&511;
 if(!(p3[a]&1)){if(!create)return 0;void*p=page_alloc(t->pid);if(!p)return 0;p3[a]=page_physical(p)|7;}
 uint64_t*p2=page_address(p3[a]&0x000ffffffffff000ull);
 if(!(p2[b]&1)){if(!create)return 0;void*p=page_alloc(t->pid);if(!p)return 0;p2[b]=page_physical(p)|7;}
 uint64_t*p1=page_address(p2[b]&0x000ffffffffff000ull);return&p1[c];
}
/* 建立用户映射：flags bit0=存在、bit1=可写、bit2=可执行（不可执行时置 NX）。
 * 拒绝非对齐地址、不存在位缺失与"可写且可执行"（W^X 约束）。 */
int space_map(Task*t,uint64_t v,uint64_t physical,uint32_t flags){
 if((v|physical)&4095||!(flags&1)||(flags&6)==6)return SF_DENIED;
 uint64_t*p=pte(t,v,1);if(!p)return SF_NO_SPACE;if(*p&1)return SF_INVALID;
 *p=physical|5|((flags&2)?2:0)|((flags&4)?0:NX);return SF_OK;
}
/* 设备 MMIO 映射：RW+NX 并附加 PTE_MMIO/Cache 禁用位（第 4-5 位）。 */
int space_map_mmio(Task*t,uint64_t v,uint64_t physical){int r=space_map(t,v,physical,3);if(!r)*pte(t,v,0)|=0x18|PTE_MMIO;return r;}
/* 显示内存映射：仅允许固定基址，逐页 RW+NX 并禁用缓存。
 * Framebuffer 不是设备寄存器，因此不置 PTE_MMIO（允许按普通 RAM 写）。 */
int space_map_fb(Task*t,uint64_t v,uint64_t physical,uint64_t bytes){
 if(v!=SF_FB||(physical&4095)||!bytes||bytes>SF_FB_BYTES||physical>0x000ffffffffff000ull-bytes)return SF_INVALID;
 for(uint64_t off=0;off<bytes;off+=4096){
  uint64_t*p=pte(t,v+off,0);
  if(p&&(*p&1)){ /* 已映射且指向同一物理页则只补缓存位，支持重试。 */
   if((*p&0x000ffffffffff000ull)!=physical+off)return SF_INVALID;
   *p|=0x18|PTE_FRAMEBUFFER;continue;
  }
  int r=space_map(t,v+off,physical+off,3);if(r)return r;
  *pte(t,v+off,0)|=0x18|PTE_FRAMEBUFFER;
 }
 return SF_OK;
}
/* 用户区间校验：整段逐页检查存在/用户/可写位，且拒绝 MMIO 页——
 * copy 系列经内核直映解引用物理地址，设备寄存器不是 RAM 缓冲。 */
int user_range(Task*t,uint64_t v,uint64_t n,int write){
 if(v<SF_BASE||v>=0x80000000ull||n>0x80000000ull-v)return 0;if(!n)return 1;
 /* Copy helpers use the kernel's RAM and framebuffer mappings. Device
  * registers are excluded even when the caller can access them. */
 uint64_t end=(v+n-1)&~4095ull;for(uint64_t a=v&~4095ull;;a+=4096){uint64_t*p=pte(t,a,0);if(!p||!(*p&1)||!(*p&4)||(*p&PTE_MMIO)||(write&&!(*p&2)))return 0;if(a==end)return 1;}
}
/* 查询映射的物理地址。查询可用性和复制权限由 user_range 单独校验。 */
int space_lookup(Task*t,uint64_t v,uint64_t*physical){
 uint64_t*p=pte(t,v,0);
 if(!p||!(*p&1))return 0;
 if(physical)*physical=(*p&0x000ffffffffff000ull)+(v&4095);
 return 1;
}
static void *user_address(Task*t,uint64_t v){
 uint64_t*p=pte(t,v,0);
 if(!p||!(*p&1))return 0;
 uint64_t physical=(*p&0x000ffffffffff000ull)+(v&4095);
 if(*p&PTE_FRAMEBUFFER)return (void*)(uintptr_t)physical;
 return page_address(physical);
}
/* 入口点校验：必须落在用户窗口内、存在、用户可访问、非 NX。 */
int user_exec(Task*t,uint64_t v){uint64_t*p=pte(t,v,0);return p&&(*p&1)&&(*p&4)&&!(*p&NX);}
/* 解除一段用户映射并归还页池物理页；线程栈退出使用。 */
int space_unmap_range(Task*t,uint64_t v,uint64_t bytes){
 if((v&4095)||(bytes&4095)||!bytes||v<SF_BASE||v>=0x80000000ull||bytes>0x80000000ull-v)return SF_INVALID;
 Task*m=task_main(t);int freed=0;
 for(uint64_t a=v;a<v+bytes;a+=4096){uint64_t*p=pte(t,a,0);if(!p||!(*p&1))continue;
  uint64_t physical=*p&0x000ffffffffff000ull;uint32_t fi;
  if(frame_index(physical,&fi)&&frame_owner_get(fi)==t->pid){
   memset(frame_ptr(fi),0,SF_FRAME_BYTES);frame_release(fi);if(m->page_count)m->page_count--;freed=1;
  }
  *p=0;
#ifndef SF_HOST_TEST
  __asm__ volatile("invlpg (%0)"::"r"(a):"memory");
#endif
 }
 if(freed&&smp_online()>1)smp_tlb_flush_all();
 return SF_OK;
}
/* 匿名映射：只在堆窗口内建立 RW+NX 页；addr==0 时自底寻找连续空洞。
 * 分配失败按已建立的部分回滚，保证要么整段可用、要么完全不留痕迹。 */
long space_map_anon(Task*t,uint64_t addr,uint64_t bytes){
 if((addr&4095)||(bytes&4095)||!bytes||bytes>SF_HEAP_BYTES)return SF_INVALID;
 if(!addr){
  for(uint64_t a=SF_HEAP;a<=SF_HEAP+SF_HEAP_BYTES-bytes;a+=4096){
   int free=1;
   for(uint64_t b=a;b<a+bytes;b+=4096){uint64_t*p=pte(t,b,0);if(p&&(*p&1)){free=0;break;}}
   if(free){addr=a;break;}
  }
  if(!addr)return SF_NO_SPACE;
 }else if(addr<SF_HEAP||addr>SF_HEAP+SF_HEAP_BYTES-bytes)return SF_INVALID;
 for(uint64_t off=0;off<bytes;off+=4096){
  uint64_t*p=pte(t,addr+off,0);
  if(p&&(*p&1)){space_unmap_range(t,addr,off);return SF_INVALID;}
 }
 for(uint64_t off=0;off<bytes;off+=4096){
  void*page=page_alloc(t->pid);
  if(!page){space_unmap_range(t,addr,off);return SF_NO_SPACE;}
  uint64_t physical=page_physical(page);
  int r=space_map(t,addr+off,physical,3);
  if(r){page_free_phys(t->pid,physical);space_unmap_range(t,addr,off);return r;}
 }
 return(long)addr;
}
/* 跨页复制：先整段 user_range 校验，再按页边界分段经内核直映搬运。 */
int copy_in(Task*t,void*dst,uint64_t src,size_t n){if(!user_range(t,src,n,0))return SF_DENIED;uint8_t*d=dst;while(n){size_t k=4096-(src&4095);if(k>n)k=n;memcpy(d,user_address(t,src),k);d+=k;src+=k;n-=k;}return 0;}
int copy_out(Task*t,uint64_t dst,const void*src,size_t n){if(!user_range(t,dst,n,1))return SF_DENIED;const uint8_t*s=src;while(n){size_t k=4096-(dst&4095);if(k>n)k=n;memcpy(user_address(t,dst),s,k);s+=k;dst+=k;n-=k;}return 0;}
