#include "kernel.h"
#include "iommu.h"
/* SMP 启动、LAPIC/IPI 与每 CPU 本地定时器：MADT 收集启用 LAPIC，AP 经
 * 0x8000 处 16→32→64 位 trampoline 进入 ap_entry_c，随后通过全局内核锁
 * 参与调度。每核的 LAPIC 周期定时器以 100 Hz 驱动本核抢占，BSP 额外推进
 * 全局墙钟；校准失败时回落到 BSP 的 8259 PIC + PIT。
 * 每 CPU 通过 GS_BASE 指向自己的 Cpu 记录，cpu_index() 不依赖共享全局。 */
#define LAPIC_BASE 0xfee00000ull
#define LAPIC_ID 0x20
#define LAPIC_TPR 0x80
#define LAPIC_EOI 0xb0
#define LAPIC_SVR 0xf0
#define LAPIC_ICR_LOW 0x300
#define LAPIC_ICR_HIGH 0x310
#define LAPIC_LVT_TIMER 0x320
#define LAPIC_LVT_THERMAL 0x330
#define LAPIC_LVT_PERF 0x340
#define LAPIC_LVT_LINT0 0x350
#define LAPIC_LVT_LINT1 0x360
#define LAPIC_LVT_ERROR 0x370
#define LAPIC_ESR 0x280
#define LAPIC_TMICT 0x380
#define LAPIC_TMCCT 0x390
#define LAPIC_TDCR 0x3e0
#define LAPIC_SPURIOUS 255
#define TRAMPOLINE 0x8000
Cpu cpus[SF_MAX_CPUS];
/* 每 CPU 本地定时器的周期计数（16 分频下的 100 Hz）；0 表示校准失败，
 * 系统回落到 BSP 的 PIT 100 Hz 时钟。 */
static uint32_t lapic_period;
static uint8_t ap_stacks[SF_MAX_CPUS][16384] __attribute__((aligned(16)));
void ap_entry_c(void) __attribute__((noreturn));
/* AP 引导映像：SIPI 总是从 0x8000 页首开始执行，因此 +0x00 先跳到代码，
 * 数据区固定放在 +0x10 PML4、+0x14 入口、+0x1C 栈顶、+0x24 BSP GDTR。
 * 0x8000 起 16 位实模式 → 32 位保护模式 → 64 位长模式；本地 GDT 只用于进入
 * 32 位阶段，长模式远跳前改用 BSP GDT，使 CS=0x08 与后续每 CPU GDT 一致。 */
static const uint8_t trampoline[219]={
 0xeb,0x4e,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x17,0x00,
 0x38,0x80,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
 0xff,0xff,0x00,0x00,0x00,0x9a,0xcf,0x00,0xff,0xff,0x00,0x00,0x00,0x92,0xcf,0x00,
 0xfa,0x31,0xc0,0x8e,0xd8,0x8e,0xc0,0xe4,0x92,0x0c,0x02,0xe6,0x92,0x0f,0x01,0x16,
 0x2e,0x80,0x0f,0x20,0xc0,0x66,0x83,0xc8,0x01,0x0f,0x22,0xc0,0xea,0x71,0x80,0x08,
 0x00,0x66,0xb8,0x10,0x00,0x8e,0xd8,0x8e,0xc0,0x8e,0xd0,0x8e,0xe0,0x8e,0xe8,0xa1,
 0x10,0x80,0x00,0x00,0x0f,0x22,0xd8,0x0f,0x20,0xe0,0x83,0xc8,0x20,0x0f,0x22,0xe0,
 0xb9,0x80,0x00,0x00,0xc0,0x0f,0x32,0x0d,0x00,0x09,0x00,0x00,0x0f,0x30,0x0f,0x01,
 0x15,0x24,0x80,0x00,0x00,0x0f,0x20,0xc0,0x0d,0x00,0x00,0x00,0x80,0x0f,0x22,0xc0,
 0xea,0xb7,0x80,0x00,0x00,0x08,0x00,0x66,0xb8,0x10,0x00,0x8e,0xd8,0x8e,0xc0,0x8e,
 0xd0,0x8e,0xe0,0x8e,0xe8,0x48,0x8b,0x24,0x25,0x1c,0x80,0x00,0x00,0x48,0x8b,0x04,
 0x25,0x14,0x80,0x00,0x00,0xff,0xd0,0xfa,0xf4,0xeb,0xfc};


typedef struct __attribute__((packed)){uint16_t limit;uint64_t base;} Gdtr;
/* x2APIC：CPUID.01H:ECX[21] 表示 MSR 访问可用。IA32_APIC_BASE[10] 置位后本地
 * APIC 不再响应 0xFEE00000 的 MMIO，寄存器统一搬到 MSR 0x800+reg/16，ICR 变成
 * 单个 64 位 MSR 0x830（高 32 位是目的 APIC ID）。缺少该 CPUID 位的机器（老
 * 固件、部分虚拟化）继续走 xAPIC MMIO，两种模式共用上面同一套寄存器偏移。 */
static int apic_x2;
static int apic_x2_capable(void){
 uint32_t a,b,c,d;__asm__ volatile("cpuid":"=a"(a),"=b"(b),"=c"(c),"=d"(d):"a"(0),"c"(0));
 if(a<1)return 0;
 __asm__ volatile("cpuid":"=a"(a),"=b"(b),"=c"(c),"=d"(d):"a"(1),"c"(0));
 return(int)((c>>21)&1u);
}
static inline uint32_t lapic_read(uint32_t reg){
 if(apic_x2){uint32_t lo,hi;__asm__ volatile("rdmsr":"=a"(lo),"=d"(hi):"c"(sf_apic_msr(reg)));return lo;}
 return*(volatile uint32_t*)(LAPIC_BASE+reg);
}
static inline void lapic_write(uint32_t reg,uint32_t value){
 if(apic_x2){__asm__ volatile("wrmsr"::"a"(value),"d"(0),"c"(sf_apic_msr(reg)));return;}
 *(volatile uint32_t*)(LAPIC_BASE+reg)=value;
}
/* APIC ID：x2APIC 的只读 MSR 0x802 给出完整 32 位 ID，xAPIC 只有 MMIO ID
 * 寄存器的 [31:24]。IA32_APIC_BASE[31:24] 属于基址而非 ID，不能用于识别 CPU。 */
static uint32_t lapic_id(void){return apic_x2?lapic_read(LAPIC_ID):((lapic_read(LAPIC_ID)>>24)&0xffu);}
/* 打开本地 APIC：bit 11 全局使能，bit 10 切到 MSR 访问。硬件写后不接受 bit 10
 * 时回退 xAPIC（两条路径都能跑，不需要在这里失败停机）。 */
static int apic_open(void){
 int want=apic_x2_capable();
 uint32_t lo,hi;__asm__ volatile("rdmsr":"=a"(lo),"=d"(hi):"c"(0x1b));
 lo=(lo&0xfffff000u)|(1u<<11)|(want?(1u<<10):0u);hi=0;
 __asm__ volatile("wrmsr"::"a"(lo),"d"(hi),"c"(0x1b));
 if(want){__asm__ volatile("rdmsr":"=a"(lo),"=d"(hi):"c"(0x1b));if(!(lo&(1u<<10)))want=0;}
 apic_x2=want;return want;
}
static void write_gs(Cpu*c){uint64_t g=(uint64_t)c;__asm__ volatile("wrmsr"::"a"((uint32_t)g),"d"((uint32_t)(g>>32)),"c"(0xc0000101));}
/* BSP 运行在固件的页表下，虚拟 0x8000 未必直映物理低内存；借用 AP 的
 * 静态内核地址空间（低 2 GiB identity）写入再恢复，保证 AP 在实模式取到映像。 */
static void low_write(uint64_t at,const void*data,size_t n){
 uint64_t old;__asm__ volatile("mov %%cr3,%0":"=r"(old));
 __asm__ volatile("mov %0,%%cr3"::"r"(space_ap_cr3()):"memory");
 memcpy((void*)at,data,n);
 __asm__ volatile("mov %0,%%cr3"::"r"(old):"memory");
}
/* 当前 CPU 索引：GS_BASE 指向 Cpu 记录；早期未设置时按 BSP 处理。 */
unsigned cpu_index(void){uint32_t lo,hi;__asm__ volatile("rdmsr":"=a"(lo),"=d"(hi):"c"(0xc0000101));uint64_t g=((uint64_t)hi<<32)|lo;return g?(unsigned)((Cpu*)g)->index:0;}
unsigned smp_online(void){unsigned n=0;for(unsigned i=0;i<SF_MAX_CPUS;i++)if(__atomic_load_n(&cpus[i].online,__ATOMIC_ACQUIRE))n++;return n;}
/* 在线 CPU 位图：调度入队/迁移只允许落在真正上线的核上，避免某个 AP
 * 启动失败后仍把任务排进死队列。 */
unsigned smp_online_mask(void){unsigned m=0;for(unsigned i=0;i<SF_MAX_CPUS;i++)if(__atomic_load_n(&cpus[i].online,__ATOMIC_ACQUIRE))m|=1u<<i;return m?m:1u;}
/* 只启用固定交付、物理目标的 IPI。xAPIC 用 ICR 高/低两个 MMIO 寄存器并等
 * 交付位置零；x2APIC 把整条 ICR 当作一个 64 位 MSR，写入即投递（无需轮询）。 */
static void lapic_send(uint32_t id,uint32_t low){
 if(!(lapic_read(LAPIC_SVR)&0x100))return;
 if(apic_x2){uint64_t icr=sf_x2apic_icr(id,low);__asm__ volatile("wrmsr"::"a"((uint32_t)icr),"d"((uint32_t)(icr>>32)),"c"(0x830));return;}
 while(lapic_read(LAPIC_ICR_LOW)&(1u<<12))__asm__ volatile("pause");
 lapic_write(LAPIC_ICR_HIGH,id<<24);lapic_write(LAPIC_ICR_LOW,low);
}
static void lapic_broadcast(uint32_t vector){
 uint32_t low=vector|(3u<<18);
 if(apic_x2){__asm__ volatile("wrmsr"::"a"(low),"d"(0),"c"(0x830));return;}
 while(lapic_read(LAPIC_ICR_LOW)&(1u<<12))__asm__ volatile("pause");
 lapic_write(LAPIC_ICR_LOW,low);
}
/* 初始化本核 LAPIC：软件使能、清 TPR/ESR、屏蔽定时器与非 PIC 通道；
 * BSP 的 LINT0 保持 ExtINT 以接收 8259，AP 屏蔽全部本地输入。 */
static void lapic_init(unsigned index){
 apic_open();lapic_write(LAPIC_TPR,0);lapic_write(LAPIC_SVR,0x100|LAPIC_SPURIOUS);
 lapic_write(LAPIC_LVT_TIMER,1u<<16);lapic_write(LAPIC_LVT_THERMAL,1u<<16);lapic_write(LAPIC_LVT_PERF,1u<<16);
 lapic_write(LAPIC_LVT_LINT1,1u<<16);lapic_write(LAPIC_LVT_ERROR,1u<<16);
 lapic_write(LAPIC_LVT_LINT0,index==0?0x700:(1u<<16));
 lapic_write(LAPIC_ESR,0);lapic_write(LAPIC_ESR,0);
}
void apic_eoi(void){lapic_write(LAPIC_EOI,0);}
/* 发送侧 IPI 计数：关机前汇报，用来证明定向投递真的在替代广播。 */
static uint64_t ipi_preempt,ipi_tlb,ipi_broadcast;
/* 定向 IPI：只通知掩码里的在线核，跳过本核（本核回到用户态自然会重调度）。
 * 掩码里没有别的在线核时一个字节都不发，避免空 IPI 与自中断。 */
static void lapic_send_mask(uint64_t mask,uint32_t vector){
 unsigned self=cpu_index(),sent=0;
 for(unsigned i=0;i<SF_MAX_CPUS;i++){
  if(!(mask&(1ull<<i))||i==self)continue;
  if(!__atomic_load_n(&cpus[i].online,__ATOMIC_ACQUIRE))continue;
  lapic_send(cpus[i].apic_id,vector|(1u<<14));sent++;
 }
 if(sent){if(vector==VEC_PREEMPT_IPI)ipi_preempt+=sent;else ipi_tlb+=sent;}
}
void smp_preempt_mask(uint64_t mask){lapic_send_mask(mask,VEC_PREEMPT_IPI);}
void smp_preempt_cpu(unsigned cpu){if(cpu<SF_MAX_CPUS)lapic_send_mask(1ull<<cpu,VEC_PREEMPT_IPI);}
void smp_tlb_flush_mask(uint64_t mask){lapic_send_mask(mask,VEC_RESCHEDULE_IPI);}
/* 广播只在一条路径保留：PIT 兜底时钟（没有本地定时器时 AP 必须被踢）。
 * 正常路径一律走上面的定向投递。 */
void smp_preempt_all(void){if(smp_online()>1){ipi_broadcast++;lapic_broadcast(VEC_PREEMPT_IPI);}}
/* 真实时间延时：INIT 与 SIPI 之间必须有足够间隔，否则还在运行的 AP
 *（固件停放循环）会丢弃 SIPI。TSC 在 QEMU/真实硬件上随宿主时间前进。 */
static uint64_t tsc(void){uint32_t lo,hi;__asm__ volatile("rdtsc":"=a"(lo),"=d"(hi));return((uint64_t)hi<<32)|lo;}
static void delay_us(uint64_t us){uint64_t end=tsc()+us*1000;while(tsc()<end)__asm__ volatile("pause");}
static void decimal(unsigned v){char b[12];unsigned n=0;do{b[n++]='0'+(v%10);v/=10;}while(v);for(unsigned i=0;i<n/2;i++){char t=b[i];b[i]=b[n-1-i];b[n-1-i]=t;}b[n]=0;serial(b);}
/* 关机前汇报 IPI 构成：preempt/tlb 是定向投递，broadcast 只应出现在兜底路径。 */
void smp_report_ipi(void){
 serial("[SMP] ipi preempt=");decimal((unsigned)ipi_preempt);
 serial(" tlb=");decimal((unsigned)ipi_tlb);
 serial(" broadcast=");decimal((unsigned)ipi_broadcast);serial("\n");
}
/* 用 PIT 通道 2 的一次性窗口测量 LAPIC 计数速率：通道 2 不产生中断，也不
 * 与通道 0 的系统滴答共用计数，可在关中断状态下安全充当参考时钟。窗口取
 * 10 ms（11932 计数），量到的自减差值就是 100 Hz 的周期计数。 */
static uint32_t lapic_calibrate(void){
 outb(0x61,(inb(0x61)&0xfc)|1);            /* 通道 2 门控拉高、扬声器关闭 */
 outb(0x43,0xb0);                          /* 通道 2、模式 0（一次性）、二进制 */
 outb(0x42,11932&255);outb(0x42,11932>>8);
 lapic_write(LAPIC_TDCR,3);                /* 16 分频：与运行时一致 */
 lapic_write(LAPIC_TMICT,0xffffffffu);     /* 一次性、最大计数 */
 uint64_t end=tsc()+1000000000ull;         /* 1 s 上界：PIT 缺失时不死等 */
 while(!(inb(0x61)&0x20)&&tsc()<end)__asm__ volatile("pause");
 int expired=(inb(0x61)&0x20)!=0;
 uint32_t left=lapic_read(LAPIC_TMCCT);
 lapic_write(LAPIC_TMICT,0);               /* 先停下，等本核正式启动周期模式 */
 if(!expired)return 0;
 uint64_t measured=0xffffffffull-left;
 /* 0 表示 LAPIC 计数不递减（虚拟化未实现计数）；过大表示窗口不是 10 ms。 */
 if(!measured||measured>0x10000000ull)return 0;
 return (uint32_t)measured;
}
/* 启动本核的周期定时器；校准失败时保持 LVT 屏蔽，由 BSP 的 PIT 兜底。 */
static int lapic_timer_start(void){
 if(!lapic_period)return 0;
 lapic_write(LAPIC_TDCR,3);
 lapic_write(LAPIC_LVT_TIMER,VEC_APIC_TIMER|(1u<<17)); /* 周期模式、未屏蔽 */
 lapic_write(LAPIC_TMICT,lapic_period);
 return 1;
}
static int firmware_read(void*c,uint64_t address,void*dst,size_t bytes){
 if(address>=0x100000000ull||bytes>0x100000000ull-address)return 1;
 SfBootInfo*b=c;BootMemory*map=(void*)b->memory_map;
 for(uint64_t i=0;i<b->memory_map_entry_count;i++){BootMemory*m=&map[i];if((m->type!=9&&m->type!=10)||m->pages>UINT64_MAX/4096)continue;uint64_t n=m->pages*4096;if(address>=m->physical&&address-m->physical<n&&bytes<=n-(address-m->physical)){memcpy(dst,(void*)(uintptr_t)address,bytes);return 0;}}
 return 1;
}
static void start_ap(unsigned index,const Gdtr*gd){
 cpus[index].boot_stack=(uint64_t)(ap_stacks[index]+sizeof(ap_stacks[index]));
 uint8_t image[sizeof(trampoline)];memcpy(image,trampoline,sizeof(image));
 *(uint32_t*)(image+0x10)=(uint32_t)space_ap_cr3();*(uint64_t*)(image+0x14)=(uint64_t)ap_entry_c;
 *(uint64_t*)(image+0x1C)=cpus[index].boot_stack;memcpy(image+0x24,gd,sizeof(*gd));
 low_write(TRAMPOLINE,image,sizeof(image));
 /* INIT assert（交付模式 5+电平置位）；随后用 0x0500 撤销 INIT，
  * 不能再写 0x4400——那是交付模式 4 的 NMI，会在 AP 启动后立刻打崩它。 */
 lapic_send(cpus[index].apic_id,0x4500);delay_us(50000);
 lapic_send(cpus[index].apic_id,0x0500);delay_us(20000);
 lapic_send(cpus[index].apic_id,0x608);delay_us(20000);
 lapic_send(cpus[index].apic_id,0x608);delay_us(20000);
 /* 有界等待 AP 上线：成功路径通常在数十毫秒内完成。 */
 uint64_t end=tsc()+1000000000ull;
 while(tsc()<end){if(__atomic_load_n(&cpus[index].online,__ATOMIC_ACQUIRE))return;__asm__ volatile("pause");}
}
/* SMP 启动：BSP 先建立自己的 Cpu 记录与 LAPIC，然后按 MADT 串行拉起 AP。
 * 每个 AP 各用独立启动栈；SIPI 前补丁 trampoline 的栈顶槽。 */
void smp_init(SfBootInfo*b){
 cpus[0].index=0;cpus[0].bsp=1;cpus[0].online=1;
 space_apic_init();write_gs(&cpus[0]);lapic_init(0);cpus[0].apic_id=lapic_id();
 /* 一行证据：x2APIC 是否真的切过去（E2 断言 `[APIC] x2apic=on|off`）。 */
 serial("[APIC] x2apic=");serial(apic_x2?"on\n":"off\n");
 serial("SMP: bsp apic=");hex(cpus[0].apic_id);serial("\n");
 /* 每 CPU 定时器：校准成功则接管 100 Hz 抢占并把 PIT 降为兜底（屏蔽 IRQ0，
  * 否则两个时钟源会各自推进一次全局滴答）。 */
 lapic_period=lapic_calibrate();
 if(lapic_period){
  lapic_timer_start();
  outb(0x21,inb(0x21)|1u);
  serial("[TIME] lapic timer count=");decimal(lapic_period);serial(" hz=100\n");
 }else serial("[TIME] lapic timer unavailable; pit fallback\n");
 SfMadtInfo info;unsigned count=1;
 if(!sf_acpi_madt(firmware_read,b,b->acpi_rsdp,&info)){
  if(info.x2apic_count){serial("SMP: MADT x2APIC entries=");decimal(info.x2apic_count);serial("\n");}
  /* x2APIC 模式下 type 9 条目才带完整 32 位 ID（type 0 只有 8 位），有就优先
   * 采用；没有 type 9 时两者一致，仍按 type 0 拉起。 */
  const uint32_t*ids=(apic_x2&&info.x2apic_count)?info.x2apic_ids:info.apic_ids;
  unsigned total=(apic_x2&&info.x2apic_count)?info.x2apic_count:info.count;
  for(unsigned i=0;i<total&&count<SF_MAX_CPUS;i++)if(ids[i]!=cpus[0].apic_id){cpus[count].index=count;cpus[count].apic_id=ids[i];cpus[count].online=0;cpus[count].bsp=0;count++;}
 }
 Gdtr gd;__asm__ volatile("sgdt %0":"=m"(gd));
 for(unsigned i=1;i<count;i++){start_ap(i,&gd);if(cpus[i].online){serial("SMP: AP ");decimal(i);serial(" online\n");}else{serial("SMP: AP ");decimal(i);serial(" timeout\n");}}
 serial("SMP: cpus=");decimal(smp_online());serial("\n");
}
/* AP 入口：trampoline 已切到本核栈；建立每 CPU GDT/TSS/IDT、LAPIC 与本地
 * 周期定时器后加入全局调度循环，永不返回。 */
void ap_entry_c(void) __attribute__((noreturn));
void ap_entry_c(void){
 apic_open();uint32_t id=lapic_id();unsigned index=SF_MAX_CPUS;
 for(unsigned i=1;i<SF_MAX_CPUS;i++)if(cpus[i].boot_stack&&cpus[i].apic_id==id){index=i;break;}
 if(index==SF_MAX_CPUS){__asm__ volatile("cli");for(;;)__asm__ volatile("hlt");}
 arch_cpu_init(index);lapic_init(index);lapic_timer_start();
 __atomic_store_n(&cpus[index].online,1,__ATOMIC_RELEASE);
 for(;;){kernel_lock_acquire();Frame*f=schedule();kernel_lock_release();arch_enter(f);}
}
