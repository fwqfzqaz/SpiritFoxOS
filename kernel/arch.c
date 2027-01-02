#include "kernel.h"
#include "font8x8.h"
/* 每 CPU 的 GDT/TSS/IDT 与上下文切换：EFER、CR0/CR4 特性位只作用于当前
 * CPU；IDT 一次构建、所有 CPU 共享；TSS.rsp0 在任务切换时更新为私有内核栈。
 * 8259 PIC 与 PIT 在此建立，但只是兜底时钟：每 CPU 的本地 LAPIC 定时器
 * 由 smp.c 启动，接管后 IRQ0 被屏蔽。 */
typedef struct __attribute__((packed)){uint16_t lo,selector;uint8_t ist,attr;uint16_t mid;uint32_t hi,zero;} Gate;
typedef struct __attribute__((packed)){uint16_t limit;uint64_t base;} Descriptor;
typedef struct __attribute__((packed)){uint32_t reserved;uint64_t rsp0,rsp1,rsp2,reserved2,ist[7],reserved3;uint16_t reserved4,iomap;} Tss;
static uint64_t gdt[SF_MAX_CPUS][7];
static Tss tss[SF_MAX_CPUS];
static Gate idt[256];
static uint8_t fault_stack[SF_MAX_CPUS][16384] __attribute__((aligned(16)));
static uint8_t bsp_stack[16384] __attribute__((aligned(16)));
/* 28-byte protected-mode FLDENV image: CW, SW, TW|FOP, zero pointers. */
static const uint32_t empty_fpenv[7]={0x037f,0xffff,0,0,0,0,0};
static uint8_t input[256];static unsigned input_head,input_count,input_overflow;
/* 固件 framebuffer 文本控制台：真机通常没有串口，启动日志必须同时显示在
 * 屏幕上。仅在 xRGB8888 且物理地址位于引导页表直映的 0..4 GiB 时启用。 */
#define FB_BG 0x00101820u
#define FB_FG 0x00e8f0f8u
static volatile uint32_t *con_fb;
static uint32_t con_pitch,con_cols,con_rows,con_x,con_y;
static volatile uint32_t *fb_cell(uint32_t x,uint32_t y){return con_fb+(uint64_t)y*(con_pitch/4u)+x;}
static void fb_clear(void){
 uint64_t pixels=(uint64_t)con_rows*16u*(con_pitch/4u);
 for(uint64_t i=0;i<pixels;i++)((volatile uint32_t*)con_fb)[i]=FB_BG;
 con_x=con_y=0;
}
static void fb_scroll(void){
 uint32_t line=16u*(con_pitch/4u),total=(con_rows-1u)*line;
 for(uint32_t i=0;i<total;i++)((volatile uint32_t*)con_fb)[i]=((volatile uint32_t*)con_fb)[i+line];
 for(uint32_t i=0;i<line;i++)((volatile uint32_t*)con_fb)[total+i]=FB_BG;
 con_y=con_rows-1u;
}
static void fb_putc(char c){
 if(!con_fb)return;
 if(c=='\n'){con_x=0;if(++con_y>=con_rows)fb_scroll();return;}
 if(c=='\r'){con_x=0;return;}
 if(c<0x20||c>0x7e)return;
 if(con_x>=con_cols){con_x=0;if(++con_y>=con_rows)fb_scroll();}
 const unsigned char*g=sf_font8x8[c-0x20];
 uint32_t px=con_x*16u,py=con_y*16u;
 for(unsigned row=0;row<8;row++){
  unsigned bits=g[row];
  for(unsigned col=0;col<8;col++){
   uint32_t color=(bits&(1u<<col))?FB_FG:FB_BG;
   volatile uint32_t*p=fb_cell(px+col*2u,py+row*2u);
   p[0]=color;p[1]=color;p[con_pitch/4u]=color;p[con_pitch/4u+1]=color;
  }
 }
 con_x++;
}
/* 控制台锁：串口、framebuffer 与日志行缓冲的唯一写者。取锁时保存 IF 并关
 * 中断，避免中断在持锁期间进入内核锁被锁序断言判为乱序；放锁时恢复原状态。 */
static uint64_t console_enter(void){uint64_t f;__asm__ volatile("pushfq;pop %0;cli":"=r"(f)::"memory");lock_spin(&console_lock,LOCK_RANK_CONSOLE);return f;}
static void console_leave(uint64_t f){lock_unspin(&console_lock);if(f&0x200)__asm__ volatile("sti":::"memory");}
static void fb_setup(uint64_t base,uint64_t bytes,uint32_t width,uint32_t height,uint32_t pitch,uint32_t bpp){
 con_fb=0;con_pitch=con_cols=con_rows=con_x=con_y=0;
 if(bpp!=32||!base||!width||!height||!pitch||(pitch&3)||width>8192||height>8192||pitch<width*4u)return;
 if(base>0x100000000ull||bytes>0x100000000ull-base||(uint64_t)height*pitch>bytes)return;
 con_fb=(volatile uint32_t*)(uint64_t)base;con_pitch=pitch;
 con_cols=width/16u;con_rows=height/16u;
 if(!con_cols||!con_rows){con_fb=0;return;}
 fb_clear();
}
/* 合成器接管屏幕时会用全零参数关掉文本控制台，因此这条路径可能与其他 CPU
 * 的输出并发，初始化同样在控制台锁内完成。 */
void console_fb_init(uint64_t base,uint64_t bytes,uint32_t width,uint32_t height,uint32_t pitch,uint32_t bpp){
 uint64_t f=console_enter();fb_setup(base,bytes,width,height,pitch,bpp);console_leave(f);
}
/* 串口控制台 IRQ 处理：轮询读入字符进环形缓冲，缓冲满置溢出标记。输入环与
 * 输出共用控制台锁：这条中断不再取全局锁（快路径见 core.c 的中断分发），
 * 两个写者靠控制台锁互斥即可，SMP 下键入不会把整个内核串行化。 */
static void console_input_push(uint8_t c){if(input_count<sizeof(input)){input[(input_head+input_count)%sizeof(input)]=c;input_count++;}else input_overflow=1;}
void console_irq(void){uint64_t f=console_enter();while(inb(0x3fd)&1){console_input_push(inb(0x3f8));}outb(0x20,0x20);console_leave(f);}
/* 读取一个输入字符；溢出时报告 SF_EVENT_OVERFLOW 并清空缓冲。与串口中断
 * 互斥，同样只取控制台锁。 */
long console_read(void){
 long r=SF_WOULD_BLOCK;uint64_t f=console_enter();
 if(input_overflow){input_overflow=0;input_head=input_count=0;r=SF_EVENT_OVERFLOW;}
 else if(input_count){r=input[input_head];input_head=(input_head+1)%sizeof(input);input_count--;}
 console_leave(f);
 return r;
}
extern void load_gdt(Descriptor*);extern void *isr_table[];
/* 内核日志同时写 COM1 与 framebuffer；无串口的真机也能看到启动/panic 信息。
 * 真机可能没有 COM1，读 LSR 永远等不到 THRE，所以发送前有界轮询：一旦
 * 超时就永久关闭串口输出，只保留 framebuffer，避免在启动早期卡死。 */
/* 16550 的 16 字节 FIFO 在 115200 baud 下排空约需 1.4 ms；轮询预算必须覆盖
 * 这个窗口，否则一次瞬态 THRE=0 会把串口永久关闭并截断日志。真机无 COM1 时
 * 仍会在首个字符超时后关闭串口输出。 */
static int tx_ready(void){for(unsigned i=0;i<100000;i++){if(inb(0x3fd)&32)return 1;}return 0;}
static int serial_ok=1;
/* 串口/framebuffer 输出完成后把所有文本并入内核环形日志（bootlog_write 不
 * 会回调 serial，避免 panic 路径递归）。 */
static volatile uint8_t console_panic;
void serial(const char*s){
 const char*start=s;unsigned c=cpu_index();if(c>=SF_MAX_CPUS)c=0;
 /* panic 期间不加锁（持锁核可能已死，宁可日志交错也要保证 panic 能输出），
  * 本核已持锁时直接续写（中断打断 serial 后 panic 再进 serial 不能自锁死）。 */
 int locked=!console_panic&&!(lock_held[c]&(1u<<LOCK_RANK_CONSOLE));
 uint64_t flags=0;
 if(locked)flags=console_enter();
 while(*s){
  if(serial_ok){
   if(tx_ready()){if(*s=='\n')outb(0x3f8,'\r');outb(0x3f8,*s);}else serial_ok=0;
  }
  fb_putc(*s);
  s++;
 }
 bootlog_write(start);
 if(locked)console_leave(flags);
}
void hex(uint64_t v){char b[19]="0x0000000000000000";for(int i=0;i<16;i++)b[17-i]="0123456789abcdef"[(v>>(i*4))&15];serial(b);}
/* 内核致命错误：采集当前栈指针/基址/标志位后交由统一 panic 落点处理，随后
 * 关中断并 hlt 自旋，等待调试器/复位。 */
#define PANIC_CAPTURE() uint64_t rsp,rbp,rflags;__asm__ volatile("mov %%rsp,%0":"=r"(rsp));__asm__ volatile("mov %%rbp,%0":"=r"(rbp));__asm__ volatile("pushfq;pop %0":"=r"(rflags))
#define PANIC_HALT() __asm__ volatile("cli");for(;;)__asm__ volatile("hlt")
void panic(const char*s){console_panic=1;PANIC_CAPTURE();bootlog_panic(s,0,rsp,rbp,rflags);PANIC_HALT();}
/* 异常路径带权威帧：用它填写 panic 记录里的 RIP/RSP/RFLAGS 与通用寄存器。 */
void panic_frame(const char*s,const Frame*f){console_panic=1;PANIC_CAPTURE();bootlog_panic(s,f,rsp,rbp,rflags);PANIC_HALT();}
/* 加载共享 IDT；arch_cpu_init 与 AP 启动路径都经此入口。 */
void arch_load_idt(void){Descriptor id={sizeof(idt)-1,(uint64_t)idt};__asm__ volatile("lidt %0"::"m"(id));}
/* 单 CPU 初始化：每 CPU GDT/TSS、GS_BASE 自定位、EFER.NXE/LME 与 CR0/CR4
 * 特性位。GDT 必须位于恒等映射内核低端内存。 */
void arch_cpu_init(unsigned index){
 if(index>=SF_MAX_CPUS)index=0;
 uint64_t base=(uint64_t)&tss[index],limit=sizeof(Tss)-1;
 gdt[index][0]=0;
 gdt[index][1]=0x00af9a000000ffff;gdt[index][2]=0x00cf92000000ffff;
 gdt[index][3]=0x00affa000000ffff;gdt[index][4]=0x00cff2000000ffff;
 gdt[index][5]=(limit&0xffff)|((base&0xffffff)<<16)|(0x89ull<<40)|((limit&0xf0000)<<32)|((base&0xff000000)<<32);
 gdt[index][6]=base>>32;
 tss[index].iomap=sizeof(Tss);tss[index].ist[0]=(uint64_t)(fault_stack[index]+sizeof(fault_stack[index]));
 if(!tss[index].rsp0)tss[index].rsp0=cpus[index].boot_stack?cpus[index].boot_stack:(uint64_t)(bsp_stack+sizeof(bsp_stack));
 Descriptor gd={sizeof(gdt[index])-1,(uint64_t)gdt[index]};load_gdt(&gd);
 /* load_gdt 清空 GS 选择子，因此 GS_BASE 必须在它之后写入。 */
 uint64_t gs=(uint64_t)&cpus[index];
 __asm__ volatile("wrmsr"::"a"((uint32_t)gs),"d"((uint32_t)(gs>>32)),"c"(0xc0000101));
 uint64_t efer;uint32_t lo,hi;__asm__ volatile("rdmsr":"=a"(lo),"=d"(hi):"c"(0xc0000080));efer=((((uint64_t)hi<<32)|lo)|(1ull<<11))&~(1ull<<14);__asm__ volatile("wrmsr"::"a"((uint32_t)efer),"d"((uint32_t)(efer>>32)),"c"(0xc0000080));
 /* Eager x87/MMX/SSE context only. Never inherit firmware lazy/XSAVE policy. */
 uint32_t eax,ebx,ecx,edx;__asm__ volatile("cpuid":"=a"(eax),"=b"(ebx),"=c"(ecx),"=d"(edx):"a"(1),"c"(0));
 if((edx&0x07000001u)!=0x07000001u)panic("x87/FXSR/SSE2 required");
 uint64_t cr0,cr4;__asm__ volatile("mov %%cr0,%0":"=r"(cr0));cr0=(cr0|((1ull<<16)|(1ull<<5)|(1ull<<1)))&~((1ull<<2)|(1ull<<3));__asm__ volatile("mov %0,%%cr0"::"r"(cr0):"memory");
 /* SMEP/SMAP stay off when the CPU does not advertise them. Kernel RAM
  * accesses use the identity map, so SMAP never needs a user-window STAC. */
 uint32_t max_leaf,ebx7=0;__asm__ volatile("cpuid":"=a"(max_leaf),"=b"(ebx),"=c"(ecx),"=d"(edx):"a"(0),"c"(0));
 if(max_leaf>=7)__asm__ volatile("cpuid":"=a"(eax),"=b"(ebx7),"=c"(ecx),"=d"(edx):"a"(7),"c"(0));
 __asm__ volatile("mov %%cr4,%0":"=r"(cr4));
 cr4=(cr4|(1ull<<9)|(1ull<<10)|((ebx7&(1u<<7))?(1ull<<20):0ull)|((ebx7&(1u<<20))?(1ull<<21):0ull))&~(1ull<<18);
 __asm__ volatile("mov %0,%%cr4"::"r"(cr4):"memory");
 if(index==0&&!(ebx7&(1u<<7)))serial("[arch] SMEP unavailable\n");
 if(index==0&&!(ebx7&(1u<<20)))serial("[arch] SMAP unavailable\n");
 arch_load_idt();
}
/* BSP 初始化：构建共享 IDT、装载 CPU 0 的 GDT/TSS、配置 8259 重映射与
 * PIT 100 Hz 兜底时钟（本地 LAPIC 定时器校准成功后由 smp.c 屏蔽 IRQ0）。 */
void arch_init(void){
 for(unsigned i=0;i<256;i++){uint64_t a=(uint64_t)isr_table[i];idt[i]=(Gate){a&65535,8,i==8?1:0,(i==128||i==129)?0xee:0x8e,(a>>16)&65535,a>>32,0};}
 arch_cpu_init(0);
 /* PIC, PIT channel 0: 100Hz; all other IRQs remain masked. */
 outb(0x20,0x11);outb(0xa0,0x11);outb(0x21,32);outb(0xa1,40);outb(0x21,4);outb(0xa1,2);outb(0x21,1);outb(0xa1,1);outb(0x21,0xee);outb(0xa1,0xff);outb(0x3f9,1);
 /* 固件可能留下未应答的在服务位，导致 8259 拒绝再发 IRQ0；补两次 EOI 清空。 */
 outb(0x20,0x20);outb(0xa0,0xa0);outb(0x20,0x20);
 outb(0x43,0x36);outb(0x40,11932&255);outb(0x40,11932>>8);
}
/* 惰性 FPU 切换（K1.8）：上下文切换不再搬运 512 B FXSAVE 映像。每 CPU 记一个
 * "FPU 属主"——寄存器里那份浮点状态属于哪个任务；只有真正执行过 FP 指令的
 * 任务才会成为属主，纯整数线程从头到尾不产生任何 FXSAVE/FXRSTOR。 */
static Task *fpu_owner[SF_MAX_CPUS];
/* 惰性搬运的两条计数：loads 是 #NM 次数（真的用到 FP 的线程才会发生），
 * saves 是切换时把属主状态存回私有区的次数。关机前随 IPI/控制台计数一起
 * 打印，供 E2 断言"惰性路径真的在用、纯整数线程不产生保存"。 */
static uint64_t fpu_loads,fpu_saves;
void arch_fpu_report(void){
 serial("[FPU] lazy loads=");hex(fpu_loads);serial(" saves=");hex(fpu_saves);serial("\n");
}
/* 线程终结时撤销属主关系：它可能还被某个核记着，而槽位会被复用，迟到的
 * FXSAVE 不能落到新任务头上。属主已经不在，状态不需要保存。 */
void arch_fpu_detach(Task*t){
 for(unsigned c=0;c<SF_MAX_CPUS;c++)if(fpu_owner[c]==t)fpu_owner[c]=0;
}
/* 本核即将空闲：属主的浮点状态还在寄存器里，但空闲期间不再有任何切换会把它
 * 存回去，而属主可能被别的核唤醒并恢复它更早的旧映像。先存回私有区再放掉。 */
void arch_fpu_release(void){
 unsigned c=cpu_index();Task*o=fpu_owner[c];
 if(!o)return;
 __asm__ volatile("fxsave64 %0":"=m"(o->fxstate)::"memory");fpu_owner[c]=0;fpu_saves++;
}
/* #NM（vector 7）：用户线程切换后第一次碰 x87/SSE。CLTS 必须最先做，否则
 * 紧随其后的 FXSAVE/FXRSTOR 自己也会触发 #NM；随后把本线程的映像装进寄存器
 * 并认领属主。返回 1 表示已处理，调用方返回原帧重执行那条指令。 */
int arch_fpu_fault(Task*t){
 unsigned c=cpu_index();
 __asm__ volatile("clts":::"memory");
 Task*o=fpu_owner[c];
 if(o&&o!=t){__asm__ volatile("fxsave64 %0":"=m"(o->fxstate)::"memory");fpu_saves++;}
 fpu_owner[c]=t;fpu_loads++;
 /* 先 fninit+fldenv 清除挂起 x87 异常与遗留指针元数据，再 FXRSTOR。 */
 __asm__ volatile("fninit; fldenv %1; fxrstor64 %0"::"m"(t->fxstate),"m"(empty_fpenv):"memory");
 return 1;
}
/* 本核已装载的地址空间与 TLS 基址（0 表示 CR3 未知，必须重装）。写 CR3 会
 * 清空本核 TLB，同进程线程共享 cr3，因此换线程时这次写往往是纯浪费；TLS 基址
 * 写的是 MSR，代价更高且多数线程都是 0。两者都先比对再写（K1.8 第五片）。
 * "同 CR3 就跳过"还需要一个全局失效代数（K1.8 第六片）：调度器不再持内核锁，
 * "别的核拆掉 PTE、算出定向失效掩码"与"本核跳过 CR3 写"之间出现了窗口——本核
 * 在换线程时既不在掩码里（此刻无主）、又要跳过写（同一个 cr3），旧的 TLB 项
 * 就会留下来。拆映射方先抬代数、再算掩码；本核在认领所有权之后读代数，两种
 * 先后都安全：要么被算进掩码收到 IPI，要么代数已变而强制重写 CR3（整表失效）。 */
static uint64_t active_cr3[SF_MAX_CPUS],active_fs[SF_MAX_CPUS],active_gen[SF_MAX_CPUS];
static uint64_t mm_tlb_gen,mm_cr3_writes,mm_cr3_skips,mm_fs_writes,mm_fs_skips;
/* 抬全局失效代数：任何改动过用户 PTE 并因此要发定向失效的路径在算掩码之前调。 */
void arch_tlb_bump(void){__atomic_fetch_add(&mm_tlb_gen,1,__ATOMIC_ACQ_REL);}
/* 显式装载地址空间：boot_cr3（进程终结/异常隔离）与任务切换共用，写入后同步
 * 本核缓存，避免"内核路径偷偷换过 CR3、调度器还以为没换"导致跳过必需的装载。 */
void arch_cr3_load(uint64_t cr3){
 unsigned c=cpu_index();if(c>=SF_MAX_CPUS)c=0;
 uint64_t gen=__atomic_load_n(&mm_tlb_gen,__ATOMIC_ACQUIRE);
 if(cr3&&active_cr3[c]==cr3&&active_gen[c]==gen){mm_cr3_skips++;return;}
 __asm__ volatile("mov %0,%%cr3"::"r"(cr3):"memory");active_cr3[c]=cr3;active_gen[c]=gen;mm_cr3_writes++;
}
/* 汇编路径换了 CR3（enter_idle 切到 AP 内核地址空间）却无法回调这里：进空闲前
 * 显式作废缓存，下一次任务切换一定重装。 */
void arch_cr3_forget(void){unsigned c=cpu_index();if(c>=SF_MAX_CPUS)c=0;active_cr3[c]=0;}
/* 地址空间被销毁（页表页已归还页池）：同一个物理页可能被下一个 `space_new`
 * 重新分配成新进程的 PML4，缓存里的"已装载 X"便不再等于"内容就是 X"。所有核
 * 的缓存一起作废，宁可多一次 TLB 失效，也不能带着上一个地址空间的残留项运行。 */
void arch_cr3_forget_all(void){for(unsigned c=0;c<SF_MAX_CPUS;c++)active_cr3[c]=0;}
/* 关机前汇报装载统计：跳过的写必须真的发生过，否则"省掉的 CR3 写"只是说法。 */
void arch_mm_report(void){
 serial("[MM] cr3 writes=");hex(mm_cr3_writes);serial(" skips=");hex(mm_cr3_skips);
 serial(" fs writes=");hex(mm_fs_writes);serial(" skips=");hex(mm_fs_skips);serial("\n");
}
/* 每线程 FS 基址：TLS 的 %fs 访问由 IA32_FS_BASE 决定，切换任务时必须恢复。 */
void arch_set_fs(uint64_t base){
 unsigned c=cpu_index();if(c>=SF_MAX_CPUS)c=0;
 if(active_fs[c]==base){mm_fs_skips++;return;}
 __asm__ volatile("wrmsr"::"a"((uint32_t)base),"d"((uint32_t)(base>>32)),"c"(0xc0000100):"memory");active_fs[c]=base;mm_fs_writes++;
}
/* 切换到目标任务：更新本 CPU TSS.rsp0、切换 CR3 地址空间，浮点状态留到真正
 * 用到时再搬。属主就是目标线程时寄存器里的状态仍然有效（它刚被换下又被选回
 * 来），直接 CLTS 让它继续用；否则把属主已用过的状态存回它的私有区，再置
 * CR0.TS——目标线程第一条 x87/SSE 指令会触发 #NM，在那一刻才 FXRSTOR。内核以
 * -mno-mmx/-mno-sse 编译，自身不产生 FP 指令，因此 TS 在 ring0 不会误触发。 */
void arch_task(Task*t){
 unsigned c=cpu_index();Task*o=fpu_owner[c];
 tss[c].rsp0=(uint64_t)(t->kstack+sizeof(t->kstack));arch_cr3_load(t->cr3);arch_set_fs(t->fs_base);
 if(o==t){__asm__ volatile("clts":::"memory");return;}
 if(o){__asm__ volatile("fxsave64 %0":"=m"(o->fxstate)::"memory");fpu_owner[c]=0;fpu_saves++;}
 uint64_t cr0;__asm__ volatile("mov %%cr0,%0":"=r"(cr0));
 __asm__ volatile("mov %0,%%cr0"::"r"(cr0|8ull):"memory");
}
