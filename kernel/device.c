/* 设备授权内核侧：PCI 配置读取、DMA 隔离（IOMMU）、设备授予/释放与隔离区。
 * virtqueue 与块设备协议在 sfmod/ring-3 驱动内实现，内核只做硬件授权。 */
#include "kernel.h"
#define SF_DEVICE_SLOTS 2u
static uint8_t dma[SF_DEVICE_SLOTS][SF_DMA_BYTES] __attribute__((aligned(4096)));
static uint32_t slot_owner[SF_DEVICE_SLOTS],slot_bdf[SF_DEVICE_SLOTS];
/* INTx 状态：line 来自 PCI 配置 0x3C，所有设备共用固定向量 0x50。 */
static uint32_t slot_irq_enabled[SF_DEVICE_SLOTS],slot_irq_pending[SF_DEVICE_SLOTS];
static int ioapic_ready,ioapic_max_gsi;
#define IOAPIC_BASE 0xfec00000ull
#define IRQ_VECTOR 0x50u
static int quarantined;
static uint8_t guard[4096] __attribute__((aligned(4096)));
static SfDmaStatus dma_status;
static const SfBootInfo *firmware;
/* 设备表锁（等级 2，子系统锁）：槽位属主/BDF、IRQ 置位、DMA 区金丝雀、隔离
 * 标志与状态快照由它独占，也顺带串行化 PCI 配置空间的 CF8/CFC 端口对与
 * IOAPIC 间接寄存器——这两处是共享硬件状态，多核并发会写坏读回值。持锁期间
 * 允许调页池（4）、调度（3）与输出（5）；VT-d 的授权/撤销属于同一模块，由
 * 这把锁覆盖，不再单独取锁。 */
#ifndef SF_HOST_TEST
static KernelLock device_lock={0,0,LOCK_RANK_SUBSYSTEM};
#endif
static void outl(uint16_t port,uint32_t value){__asm__ volatile("outl %0,%1"::"a"(value),"Nd"(port));}
static uint32_t inl(uint16_t port){uint32_t v;__asm__ volatile("inl %1,%0":"=a"(v):"Nd"(port));return v;}
static uint32_t config_read(uint32_t bdf,uint32_t offset){outl(0xcf8,0x80000000u|(bdf<<8)|offset);return inl(0xcfc);}
static void config_write32(uint32_t bdf,uint32_t offset,uint32_t value){outl(0xcf8,0x80000000u|(bdf<<8)|offset);outl(0xcfc,value);}
static void config_write_command(uint32_t bdf,uint16_t command){outl(0xcf8,0x80000004u|(bdf<<8));__asm__ volatile("outw %0,%1"::"a"(command),"Nd"((uint16_t)0xcfc));}
static long pci_read_locked(uint64_t bdf,uint64_t offset){if(bdf>65535||offset>252||(offset&3))return SF_INVALID;return config_read(bdf,offset);}
/* Legacy grants retain their existing device profiles. */
enum {DK_NONE,DK_VIRTIO_LEGACY_BLK,DK_VIRTIO_LEGACY_NET,DK_VIRTIO_MODERN,DK_AHCI,DK_NVME};
static int device_kind(uint32_t bdf){
 uint32_t identity=config_read(bdf,0);
 if(identity==0x10011af4u)return DK_VIRTIO_LEGACY_BLK;
 if(identity==0x10001af4u)return DK_VIRTIO_LEGACY_NET;
 if(identity==0x10421af4u)return DK_VIRTIO_MODERN;
 uint32_t rev=config_read(bdf,8);uint8_t class=(uint8_t)(rev>>24),sub=(uint8_t)(rev>>16),prog=(uint8_t)(rev>>8);
 if(class==1&&sub==6&&prog==1)return DK_AHCI; /* 01/06/01: SATA AHCI */
 if(class==1&&sub==8&&prog==2)return DK_NVME; /* 01/08/02: NVM Express */
 return DK_NONE;
}
/* 读取内存 BAR 的基址与容量：PCI BAR 只读时无法探测，按拒绝处理。
 * 仅接受 32/64 位内存空间，要求容量为 2 的幂且基址对齐。 */
static int memory_bar(uint32_t bdf,uint32_t offset,uint64_t*base,uint64_t*bytes){
 uint32_t low=config_read(bdf,offset);if(low&1)return SF_DENIED;
 uint32_t type=(low>>1)&3;if(type!=0&&type!=2)return SF_DENIED;
 uint32_t high=type==2?config_read(bdf,offset+4):0;
 uint64_t address=((uint64_t)high<<32)|(low&~15u);
 config_write32(bdf,offset,0xffffffffu);if(type==2)config_write32(bdf,offset+4,0xffffffffu);
 uint32_t probe_low=config_read(bdf,offset),probe_high=type==2?config_read(bdf,offset+4):0;
 config_write32(bdf,offset,low);if(type==2)config_write32(bdf,offset+4,high);
 uint64_t mask=((uint64_t)probe_high<<32)|(probe_low&~15u);
 /* 32 位 BAR 的可写位掩码只有低 32 位有效，容量必须按 32 位回绕计算。 */
 uint64_t size=type==2?(~mask)+1ull:(uint64_t)(0u-(probe_low&~15u));
 if(!mask||size<4096||size>0x10000000ull||(size&(size-1))||!address||(address&(size-1))){
  serial("[DEV] BAR rejected bdf=");hex(bdf);serial(" off=");hex(offset);serial(" low=");hex(low);serial(" mask=");hex(mask);serial(" size=");hex(size);serial(" addr=");hex(address);serial("\n");return SF_DENIED;
 }
 *base=address;*bytes=size;return 0;
}
/* The PCI BAR can sit in an unreported MMIO hole. Keep firmware-described
 * non-MMIO pages, core interrupt registers, and the framebuffer out of grants. */
static int device_mmio_aperture(uint64_t base,uint32_t bytes){
 uint64_t end=base+bytes;
 if(base<SF_KERNEL_WINDOW||end>0x1000000000000ull||
    (base<0xff000000ull&&end>0xfec00000ull))return SF_DENIED;
 uint64_t fb=firmware->framebuffer_base,fb_bytes=firmware->framebuffer_size;
 if(fb_bytes&&fb<end&&(base<=fb||base-fb<fb_bytes))return SF_DENIED;
 const BootMemory *map=(const void*)firmware->memory_map;
 uint64_t first=base/SF_FRAME_BYTES,last=end/SF_FRAME_BYTES;
 for(uint64_t i=0;i<firmware->memory_map_entry_count;i++){
  uint64_t page=map[i].physical/SF_FRAME_BYTES;
  if(map[i].type!=11u&&page<last&&first<page+map[i].pages)return SF_DENIED;
 }
 return 0;
}
/* 设备初始化：金丝雀页填充 0xa5（后续校验内核 DMA 区未被设备越界写穿），
 * 关闭固件遗留的总线主控 DMA，再初始化 IOMMU。 */
void device_init(SfBootInfo*b){
 firmware=b;
 memset(guard,0xa5,sizeof(guard));
 for(unsigned i=0;i<SF_DEVICE_SLOTS;i++){slot_bdf[i]=UINT32_MAX;slot_irq_enabled[i]=slot_irq_pending[i]=0;}
 /* Firmware no longer owns any bus-zero DMA engines after ExitBootServices. */
 for(unsigned bdf=0;bdf<256;bdf++)if(config_read(bdf,0)!=UINT32_MAX){uint16_t command=config_read(bdf,4);if(command&4)config_write_command(bdf,command&~4u);}
 iommu_init(b);
}
/* 设备状态快照：IOMMU 模式、当前持有者、金丝雀完整性与活动映射。 */
static int device_status_locked(SfDmaStatus*out){
 uint32_t owner=0;for(unsigned i=0;i<SF_DEVICE_SLOTS;i++)if(slot_owner[i]){owner=slot_owner[i];break;}
 dma_status.size=sizeof(dma_status);dma_status.mode=iommu_mode();dma_status.owner=owner;dma_status.probe_address=(uint64_t)guard;dma_status.guard_intact=1;dma_status.active_mapping=iommu_active();
 for(unsigned i=0;i<sizeof(guard);i++)if(guard[i]!=0xa5)dma_status.guard_intact=0;*out=dma_status;return 0;
}
/* 释放设备：复位设备、撤除总线主控与 IOMMU 授权。复位或撤销失败时进入
 * 隔离区（DMA 区永久保留不复用），返回 SF_DEVICE_GONE。 */
static int device_release_locked(Task*t){
 if(t->device_slot<SF_DEVICE_SLOTS&&slot_owner[t->device_slot]==t->pid){slot_irq_enabled[t->device_slot]=0;slot_irq_pending[t->device_slot]=0;}
 t->irq_waiting=0;
 if(!t->device_io)return t->device_fault?SF_DEVICE_GONE:0;
 /* Keep DMA storage pinned even after successful reset. Never recycle it as RAM. */
 int reset=1;
 if(t->device_modern){*(volatile uint8_t*)0xffe00014ull=0;reset=0;}
 else if(t->device_kind==DK_VIRTIO_LEGACY_BLK||t->device_kind==DK_VIRTIO_LEGACY_NET){outb(t->device_io+18,0);reset=0;}
 uint16_t command=config_read(t->device_bdf,4)&0xffff;
 config_write_command(t->device_bdf,command&~4u);
 if(!reset)for(unsigned i=0;i<10000;i++)if((t->device_modern?*(volatile uint8_t*)0xffe00014ull:inb(t->device_io+18))==0){reset=1;break;}
 int invalidation=iommu_revoke(t->device_bdf);
 if((config_read(t->device_bdf,4)&4)||!reset||invalidation){quarantined=1;serial("[CORE] DMA device quarantined; pinned pages retained\n");}
 /* A released-but-live driver still maps its arena; the slot stays reserved
  * until device_forget runs when that address space is destroyed. */
 t->device_fault=quarantined;t->device_io=0;t->device_slot=UINT32_MAX;
 return quarantined?SF_DEVICE_GONE:0;
}
/* A released live driver still maps the pinned DMA arena. Only allow another
 * owner after the old address space has been destroyed, including failure paths. */
static void device_forget_locked(Task*t){
 for(unsigned i=0;i<SF_DEVICE_SLOTS;i++)if(slot_owner[i]==t->pid){slot_owner[i]=0;slot_bdf[i]=UINT32_MAX;slot_irq_enabled[i]=slot_irq_pending[i]=0;}
}
/* IOMMU 故障处理：逐条消费故障记录，定位到持有者任务时终止任务并隔离。 */
static void device_poll_locked(void){
 uint32_t source,reason;uint64_t address;
 for(unsigned fault=0;fault<64&&iommu_fault(&source,&reason,&address);fault++){
  dma_status.faults++;dma_status.source=source;dma_status.reason=reason;dma_status.last_address=address;
  serial("[IOMMU] blocked DMA source=");hex(source);serial(" address=");hex(address);serial(" reason=");hex(reason);serial("\n");
  for(unsigned i=0;i<SF_MAX_THREADS;i++){Task*t=&tasks[i];if(!t->main||t->state==T_DEAD)continue;unsigned slot=SF_DEVICE_SLOTS;for(unsigned s=0;s<SF_DEVICE_SLOTS;s++)if(slot_owner[s]==t->pid&&slot_bdf[s]==source){slot=s;break;}if(slot==SF_DEVICE_SLOTS)continue;device_release_locked(t);quarantined=1;t->device_fault=1;task_kill(t->pid,SF_DEVICE_GONE);serial("[IOMMU] offending driver terminated and quarantined\n");break;}
 }
}
/* 设备授予：virtio 按厂商/设备标识校验；真实硬件上的 AHCI/NVMe 按 PCI
 * class code 识别并映射存储控制器 BAR。所有设备均建立私有 DMA 区（SF_DMA），
 * 经 IOMMU（可用时）建立总线地址后开启设备。
 * 成功时把启动参数（DMA 虚拟/物理地址、IO 端口、BDF、权限）写回 args。 */
static int device_grant_locked(Task*t,uint32_t bdf_plus_one,uint32_t rights,SfBootArgs*args){
 if(!bdf_plus_one||bdf_plus_one>65536)return SF_INVALID;
 if(quarantined)return SF_BUSY;if(iommu_mode()==2)return SF_DEVICE_GONE;
 uint32_t bdf=bdf_plus_one-1;for(unsigned i=0;i<SF_DEVICE_SLOTS;i++)if(slot_bdf[i]==bdf)return SF_BUSY;
 int kind=device_kind(bdf);
 int generic=(rights&SF_DEVICE_MEMORY_BAR0)!=0;
 if(generic){
  if(kind!=DK_NONE||bdf>255u||config_read(bdf,0)==UINT32_MAX||
     ((config_read(bdf,0x0c)>>16)&0x7fu))return SF_DENIED;
 }else if(kind==DK_NONE)return SF_DENIED;
 int modern=kind==DK_VIRTIO_MODERN;
 if(iommu_mode()==1&&(kind==DK_VIRTIO_LEGACY_BLK||kind==DK_VIRTIO_LEGACY_NET))return SF_DENIED; /* Legacy virtio bypasses platform DMA. */
 serial("[DEV] bdf=");hex(bdf);serial(" kind=");hex((uint64_t)kind);serial(" line=");hex(config_read(bdf,0x3c)&0xffu);serial("\n");
 uint64_t physical=0;uint32_t map_bytes=0;uint32_t io_port=0;t->device_modern=0;
 if(kind==DK_AHCI||kind==DK_NVME||generic){
  uint32_t bar_off=kind==DK_AHCI?0x24:0x10;uint64_t bar_bytes;int r=memory_bar(bdf,bar_off,&physical,&bar_bytes);if(r)return r;
  uint32_t cap=generic?65536u:16384u;
  map_bytes=(uint32_t)(bar_bytes>cap?cap:bar_bytes);
  if(physical>=0x1000000000000ull-map_bytes)return SF_DENIED;
  if(generic&&device_mmio_aperture(physical,map_bytes))return SF_DENIED;
  t->device_io=SF_DEVICE_MMIO;t->device_kind=kind;
 }else if(modern){
  uint32_t bar=config_read(bdf,32);
  if(iommu_mode()!=1||(bar&7)!=4)return SF_DENIED;physical=((uint64_t)config_read(bdf,36)<<32)|(bar&~15u);if((physical&16383)||physical<0xc0000000ull||physical>=0x1000000000000ull-16384)return SF_DENIED;
  /* The validated QEMU modern profile places common/device/notify in BAR4. */
  unsigned cap=config_read(bdf,0x34)&255,found=0;for(unsigned step=0;cap&&step<48;step++){if(cap<0x40||cap>0xfc||(cap&3))return SF_BAD_FORMAT;uint32_t h=config_read(bdf,cap);if((h&255)==9){unsigned ck=h>>24,length=(h>>16)&255;if(length<16||cap>240)return SF_BAD_FORMAT;uint32_t id=config_read(bdf,cap+4)&255,off=config_read(bdf,cap+8),n=config_read(bdf,cap+12);if((ck==1||ck==2||ck==4)&&id!=4)return SF_DENIED;if(ck==1&&off==0&&n>=56)found|=1;if(ck==2&&off==0x3000&&n>=2&&length>=20&&cap<=236&&config_read(bdf,cap+16)==4)found|=2;if(ck==4&&off==0x2000&&n>=8)found|=4;}cap=(h>>8)&255;}
  if(found!=7||cap||space_device_mmio(physical))return SF_DENIED;t->device_io=SF_DEVICE_MMIO;t->device_modern=1;t->device_kind=kind;map_bytes=16384;
 }else{
  uint32_t bar=config_read(bdf,16);if(!(bar&1)||(bar&~3u)<0x1000||(bar&~3u)>0xffc0)return SF_DENIED;io_port=bar&~3u;t->device_io=io_port;t->device_kind=kind;
 }
 t->device_bdf=bdf;
 if(device_release_locked(t))return SF_DEVICE_GONE;
 unsigned slot=SF_DEVICE_SLOTS;for(unsigned i=0;i<SF_DEVICE_SLOTS;i++)if(!slot_owner[i]){slot=i;break;}
 if(slot==SF_DEVICE_SLOTS)return SF_BUSY;
 t->device_io=(map_bytes||t->device_modern)?SF_DEVICE_MMIO:io_port;t->device_slot=slot;slot_owner[slot]=t->pid;slot_bdf[slot]=bdf;memset(dma[slot],0,sizeof(dma[slot]));
 if(map_bytes)for(unsigned off=0;off<map_bytes;off+=4096)if(space_map_mmio(t,SF_DEVICE_MMIO+off,physical+off)){device_release_locked(t);return SF_NO_SPACE;}
 for(unsigned off=0;off<sizeof(dma[slot]);off+=4096)if(space_map(t,SF_DMA+off,(uint64_t)(dma[slot]+off),3)){device_release_locked(t);return SF_NO_SPACE;}
 uint64_t bus_address;int mapped=iommu_grant(bdf,(uint64_t)dma[slot],&bus_address);if(mapped){device_release_locked(t);return mapped;}
 uint16_t command=config_read(bdf,4)&0xffff,enable=(kind!=DK_VIRTIO_LEGACY_BLK&&kind!=DK_VIRTIO_LEGACY_NET)?6:5;config_write_command(bdf,command|enable);
 if((config_read(bdf,4)&enable)!=enable){device_release_locked(t);return SF_DEVICE_GONE;}
 args->dma_virtual=SF_DMA;args->dma_physical=bus_address;args->device_io=t->device_io;args->device_bdf=bdf;args->device_rights=rights|(iommu_mode()==1?SF_DEVICE_ISOLATED:0)|(modern?SF_DEVICE_MODERN:0);
 if(generic)args->device_rights|=(map_bytes/SF_FRAME_BYTES)<<SF_DEVICE_BAR_PAGES_SHIFT;
 return 0;
}
/* 受限端口 IO：仅设备持有者、legacy 设备的 [io, io+64) 窗口、1/2/4 字节宽度。 */
static long device_io_locked(Task*t,uint64_t port,uint64_t operation,uint64_t value){
 unsigned width=operation&255;int write=(operation&256)!=0;
 if(operation&~0x1ffull||(width!=1&&width!=2&&width!=4))return SF_INVALID;
 if(!t->device_io||t->device_io==SF_DEVICE_MMIO||t->device_slot>=SF_DEVICE_SLOTS||slot_owner[t->device_slot]!=t->pid||port<t->device_io||port>t->device_io+64u-width)return SF_DENIED;
 if(write){if(width==1)outb(port,value);else if(width==2)__asm__ volatile("outw %0,%1"::"a"((uint16_t)value),"Nd"((uint16_t)port));else outl(port,value);return 0;}
 if(width==1)return inb(port);if(width==2){uint16_t v;__asm__ volatile("inw %1,%0":"=a"(v):"Nd"((uint16_t)port));return v;}return inl(port);
}
/* IOAPIC 间接寄存器：0xFEC00000 选索引，+0x10 读写数据。 */
static uint32_t ioapic_read(uint32_t reg){*(volatile uint32_t*)IOAPIC_BASE=reg;return *(volatile uint32_t*)(IOAPIC_BASE+0x10);}
static void ioapic_write(uint32_t reg,uint32_t value){*(volatile uint32_t*)IOAPIC_BASE=reg;*(volatile uint32_t*)(IOAPIC_BASE+0x10)=value;}
/* 中断亲和：GSI 固定落到某个 CPU 的物理目的字段。ISA 传统线（PIT/键盘/
 * 串口/PS2）留在 BSP，PCI PIRQ 在在线核之间轮转，避免全部设备中断压在一个
 * 核上。RTE 的目的字段只有 8 位：APIC ID 超出或目标核离线时退回 BSP。 */
static uint32_t irq_cpu[24],irq_count[SF_MAX_CPUS];
static uint32_t irq_target(uint32_t gsi){
 uint32_t cpu=gsi<24?irq_cpu[gsi]:0;
 if(cpu>=SF_MAX_CPUS||!__atomic_load_n(&cpus[cpu].online,__ATOMIC_ACQUIRE)||cpus[cpu].apic_id>255u)return 0;
 return cpu;
}
/* PCI INTx 低电平有效、电平触发，固定投递到该 GSI 的亲和核。多设备共用向量
 * 0x50，由中断处理置每槽 pending 并唤醒等待者。 */
/* 部分 q35 固件把 PIRQ 编程到 ISA 10/11 且只经 8259 投递；解除 PCI 中断线
 * 的 PIC 屏蔽（从片还需打开主片级联 IRQ2）。 */
static void pic_unmask(uint32_t line){
 if(line<8)outb(0x21,inb(0x21)&(uint8_t)~(1u<<line));
 else if(line<16){outb(0x21,inb(0x21)&(uint8_t)~4u);outb(0xa1,inb(0xa1)&(uint8_t)~(1u<<(line-8)));}
}
static void ioapic_route(uint32_t gsi){
 if(!ioapic_ready||gsi>(uint32_t)ioapic_max_gsi)return;
 /* GSI 12 是 ISA 的 PS/2 鼠标中断，按 ISA 规范配成边缘触发、高电平有效；
  * 其余 PIRQ 才是 PCI 的低电平/电平触发。用错极性会在缓冲非空时反复触发。 */
 uint32_t high=cpus[irq_target(gsi)].apic_id<<24,low=IRQ_VECTOR|(gsi==12?0u:((1u<<13)|(1u<<15)));
 ioapic_write(0x10u+gsi*2u,ioapic_read(0x10u+gsi*2u)|(1u<<16));
 ioapic_write(0x11u+gsi*2u,high);
 ioapic_write(0x10u+gsi*2u,low);
}
/* 8259 的 INT 输出固定接在 GSI2。固件若把 IMCR 置为 APIC 模式，8259 就
 * 不再走 LINT0 的虚拟线模式，只能经 IOAPIC 投递；此时不接通 GSI2，PIT
 * 的 IRQ0 永远收不到（真机表现为所有时间戳恒为 0）。ExtINT 投递保留
 * 8259 自己的向量与 EOI 语义。 */
static void ioapic_route_extint(uint32_t gsi){
 if(!ioapic_ready||gsi>(uint32_t)ioapic_max_gsi)return;
 uint32_t high=(uint32_t)cpus[0].apic_id<<24,low=(7u<<8)|(1u<<13);
 ioapic_write(0x10u+gsi*2u,ioapic_read(0x10u+gsi*2u)|(1u<<16));
 ioapic_write(0x11u+gsi*2u,high);
 ioapic_write(0x10u+gsi*2u,low);
}
/* 启动时建立 IOAPIC 窗口并预置常见 PIRQ 路由：q35 固件的 PIRQRC 会把
 * PIRQA-H 落到 ISA 10/11，旧式固件则落到 16..23，因此整段 9..23 都要接通。
 * 具体设备的中断线仍由 PCI 配置 0x3C 读出后再核对。 */
void device_irq_init(void){
 if(space_ioapic_init()){serial("[IRQ] IOAPIC unavailable; polling fallback\n");return;}
 uint32_t version=ioapic_read(1);ioapic_max_gsi=(int)((version>>16)&255u);
 if(ioapic_max_gsi<23){serial("[IRQ] IOAPIC entries insufficient; polling fallback\n");return;}
 /* 亲和分配：GSI 9..23 是 PCI PIRQ（GSI12 例外，它是 ISA 的 PS/2 鼠标），
  * 在多核时全部落到 AP 上轮转——BSP 继续承担 PIT 兜底时钟、串口输入与
  * 8259 级联，设备中断不再和它们抢同一个核。单核时只能回 BSP。 */
 unsigned online=smp_online();if(!online)online=1;unsigned next=0,spread=online>1?online-1:1;
 for(unsigned gsi=9;gsi<=23;gsi++)irq_cpu[gsi]=(gsi==12||online<2)?0u:(1u+(next++)%spread);
 ioapic_ready=1;for(unsigned gsi=9;gsi<=23;gsi++)ioapic_route(gsi);
 for(unsigned gsi=9;gsi<=23;gsi++)if(irq_target(gsi)){serial("[IRQ] affinity gsi=");hex(gsi);serial(" cpu=");hex(irq_target(gsi));serial("\n");}
 serial("[IRQ] affinity cpus=");hex(online);serial(" vector=");hex(IRQ_VECTOR);serial("\n");
 /* 8259 级联可走 LINT0 虚拟线，也可经 IOAPIC GSI2 的 ExtINT 投递，取决于
  * 固件是否把 IMCR 切到 APIC 模式。读 IMCR 选择：虚拟线模式下 PIT 已能
  * 经 LINT0 到达，若再接通 GSI2 会造成重复/风暴式中断；只有 APIC 模式才
  * 需要显式接通 GSI2，否则 PIT 的 IRQ0 永远不到。 */
 outb(0x70,0x70);uint8_t imcr=inb(0x71);
 if(imcr&1u){ioapic_route_extint(2);serial("[IRQ] 8259 cascade via GSI2 ExtINT\n");}
 else serial("[IRQ] 8259 cascade via LINT0 virtual wire\n");
 serial("[IRQ] IOAPIC ready vector=");hex(IRQ_VECTOR);serial("\n");
}
/* 驱动取得当前授权设备的中断：清除 PCIe INTx Disable，按配置 0x3C 补写
 * IOAPIC 重定向项，并解除整段 PCI 中断线的 8259 屏蔽。 */
static int device_irq_acquire_locked(Task*t){
 Task*m=task_main(t);
 if(m->device_slot>=SF_DEVICE_SLOTS||slot_owner[m->device_slot]!=m->pid||slot_bdf[m->device_slot]==UINT32_MAX)return SF_DENIED;
 /* PCIe 设备的 INTx Disable 位置位时先清除，否则电平中断永不投递。 */
 uint16_t command=config_read(m->device_bdf,4)&0xffff;
 if(command&(1u<<10))config_write_command(m->device_bdf,command&~(1u<<10));
 uint32_t line=config_read(m->device_bdf,0x3c)&255u;
 if(line<24)ioapic_route(line);
 /* 固件写入的 line 可能与实际 PIRQ 映射不一致（q35 PIRQRC 常把 PIRQ
  * 落到 ISA 10/11），因此整段 PCI 中断线同时解除 PIC 屏蔽。 */
 for(unsigned l=9;l<16;l++)pic_unmask(l);
 serial("[IRQ] device line=");hex(line);serial("\n");
 slot_irq_pending[m->device_slot]=0;slot_irq_enabled[m->device_slot]=1;t->irq_waiting=0;
 return (line<16||ioapic_ready)?(int)line:SF_DEVICE_GONE;
}
static int device_irq_release_locked(Task*t){
 Task*m=task_main(t);
 if(m->device_slot>=SF_DEVICE_SLOTS||slot_owner[m->device_slot]!=m->pid)return SF_DENIED;
 slot_irq_enabled[m->device_slot]=0;slot_irq_pending[m->device_slot]=0;t->irq_waiting=0;return 0;
}
/* 等待一次中断：已有 pending 立即消费；否则登记等待并交给调度器阻塞，
 * timeout 为 0 时无限等待，否则由 ipc_deadlines 在超时后唤醒。 */
static int device_irq_wait_locked(Task*t,uint32_t timeout){
 Task*m=task_main(t);
 if(m->device_slot>=SF_DEVICE_SLOTS||slot_owner[m->device_slot]!=m->pid||!slot_irq_enabled[m->device_slot])return SF_DENIED;
 if(slot_irq_pending[m->device_slot]){slot_irq_pending[m->device_slot]=0;return 0;}
 t->irq_waiting=1;t->wait_deadline=timeout?(ticks+(uint64_t)timeout)*10000000ull:0;
 return SF_WOULD_BLOCK;
}
/* 中断处理：置位所有已启用槽并唤醒等待线程。Legacy virtio 的 ISR 读操作
 * 清除电平中断源；modern 设备暂不注册 INTx（保持轮询）。
 * ioapic 为真表示这次是 IOAPIC 固定投递（向量 0x50），只有它受亲和设置
 * 影响；8259 级联/虚拟线仍落在 BSP，单独计数会污染亲和证据。 */
static void device_irq_vector_locked(int ioapic){
 if(ioapic)irq_count[cpu_index()]++;
 for(unsigned s=0;s<SF_DEVICE_SLOTS;s++){
  if(!slot_irq_enabled[s])continue;
  slot_irq_pending[s]=1;
  if(slot_owner[s])for(unsigned i=0;i<SF_MAX_THREADS;i++)if(tasks[i].main&&tasks[i].pid==slot_owner[s]){if((tasks[i].device_kind==DK_VIRTIO_LEGACY_BLK||tasks[i].device_kind==DK_VIRTIO_LEGACY_NET)&&tasks[i].device_io)inb(tasks[i].device_io+19);break;}
 }
 for(unsigned i=0;i<SF_MAX_THREADS;i++){
  Task*t=&tasks[i];
  if(t->state==T_BLOCKED&&t->irq_waiting){t->irq_waiting=0;t->wait_deadline=0;t->frame->rax=0;task_wake(t);}
 }
}
/* 设备表入口统一取放锁：上面每个 *_locked 实现的所有 return 都在锁内，不会
 * 漏放。VT-d 授权/撤销与 PCI 配置访问都在同一把锁下完成，端口对不会被他核
 * 打断；device_poll 在中断分发里调用，持锁时间是一次故障消费加上必要的唤醒。 */
long pci_read(uint64_t bdf,uint64_t offset){subsys_lock_acquire(device_lock);long r=pci_read_locked(bdf,offset);subsys_lock_release(device_lock);return r;}
int device_status(SfDmaStatus*out){subsys_lock_acquire(device_lock);int r=device_status_locked(out);subsys_lock_release(device_lock);return r;}
int device_release(Task*t){subsys_lock_acquire(device_lock);int r=device_release_locked(t);subsys_lock_release(device_lock);return r;}
void device_forget(Task*t){subsys_lock_acquire(device_lock);device_forget_locked(t);subsys_lock_release(device_lock);}
void device_poll(void){subsys_lock_acquire(device_lock);device_poll_locked();subsys_lock_release(device_lock);}
int device_grant(Task*t,uint32_t bdf_plus_one,uint32_t rights,SfBootArgs*args){subsys_lock_acquire(device_lock);int r=device_grant_locked(t,bdf_plus_one,rights,args);subsys_lock_release(device_lock);return r;}
long device_io(Task*t,uint64_t port,uint64_t operation,uint64_t value){subsys_lock_acquire(device_lock);long r=device_io_locked(t,port,operation,value);subsys_lock_release(device_lock);return r;}
int device_irq_acquire(Task*t){subsys_lock_acquire(device_lock);int r=device_irq_acquire_locked(t);subsys_lock_release(device_lock);return r;}
int device_irq_release(Task*t){subsys_lock_acquire(device_lock);int r=device_irq_release_locked(t);subsys_lock_release(device_lock);return r;}
int device_irq_wait(Task*t,uint32_t timeout){subsys_lock_acquire(device_lock);int r=device_irq_wait_locked(t,timeout);subsys_lock_release(device_lock);return r;}
void device_irq_vector(int ioapic){subsys_lock_acquire(device_lock);device_irq_vector_locked(ioapic);subsys_lock_release(device_lock);}
/* 关机前汇报 IOAPIC 投递的设备中断落在哪些核：亲和真的生效时这里会出现
 * 非 BSP 的计数，只编程 RTE 而没有投递是看不出来的。 */
void device_irq_report(void){
 serial("[IRQ] ioapic irq");
 for(unsigned i=0;i<SF_MAX_CPUS;i++)if(irq_count[i]){serial(" cpu=");hex(i);serial(" count=");hex(irq_count[i]);}
 serial("\n");
}
