/* x2APIC 编码：寄存器 MSR 地址与 ICR 打包都是纯算术，可以在宿主直接验证。
 * QEMU TCG 不暴露 CPUID.01H:ECX[21]（`-cpu max,+x2apic` 只给出警告），真正
 * 的 MSR 路径只能在支持 x2APIC 的机器上跑，因此这里先把映射与边界钉住，
 * 免得切换模式时把 EOI/定时器写到错误的 MSR 上。 */
#include <stdio.h>
#include <stdint.h>
#include "../../kernel/kernel.h"
static unsigned failures;
static void expect(int cond,const char*what){if(!cond){printf("FAIL %s\n",what);failures++;}}
int main(void){
 /* MMIO 偏移右移 4 位再加 0x800，覆盖 smp.c 实际访问的全部寄存器。 */
 expect(sf_apic_msr(0x20)==0x802,"ID -> MSR 0x802");
 expect(sf_apic_msr(0x80)==0x808,"TPR -> MSR 0x808");
 expect(sf_apic_msr(0xb0)==0x80b,"EOI -> MSR 0x80b");
 expect(sf_apic_msr(0xf0)==0x80f,"SVR -> MSR 0x80f");
 expect(sf_apic_msr(0x280)==0x828,"ESR -> MSR 0x828");
 expect(sf_apic_msr(0x300)==0x830,"ICR low -> MSR 0x830");
 expect(sf_apic_msr(0x310)==0x831,"xAPIC 的 ICR 高字在 x2APIC 侧没有独立 MSR（走 64 位 0x830）");
 expect(sf_apic_msr(0x320)==0x832,"LVT timer -> MSR 0x832");
 expect(sf_apic_msr(0x330)==0x833&&sf_apic_msr(0x370)==0x837,"LVT thermal..error 连续");
 expect(sf_apic_msr(0x380)==0x838,"TMICT -> MSR 0x838");
 expect(sf_apic_msr(0x390)==0x839,"TMCCT -> MSR 0x839");
 expect(sf_apic_msr(0x3e0)==0x83e,"TDCR -> MSR 0x83e");
 /* 边界：同一 16 字节段共用一个 MSR，最高一段不能溢出到 0x840。 */
 expect(sf_apic_msr(0)==0x800,"寄存器 0 -> MSR 0x800");
 expect(sf_apic_msr(0xf)==0x800,"同一段的低位偏移折叠到同一 MSR");
 expect(sf_apic_msr(0x3f0)==0x83f,"最高一段仍落在 0x800..0x83f");
 expect(sf_apic_msr(0x400)==0x840,"下一段越过 0x83f");
 /* ICR：向量与交付位保持 xAPIC 的低字布局，目的 APIC ID 整体搬到高 32 位。 */
 uint64_t icr=sf_x2apic_icr(2,VEC_PREEMPT_IPI|(1u<<14));
 expect((uint32_t)icr==(uint32_t)(VEC_PREEMPT_IPI|(1u<<14)),"ICR 低字原样保留");
 expect((uint32_t)(icr>>32)==2,"目的 APIC ID 落在高 32 位");
 icr=sf_x2apic_icr(0xffffffffu,0);
 expect((uint32_t)(icr>>32)==0xffffffffu,"32 位 APIC ID 不被截断");
 expect(sf_x2apic_icr(0,0x608)==0x608,"SIPI 编码只占低字");
 expect((sf_x2apic_icr(0,0)>>32)==0,"高 32 位只承载目的 ID，低位偏移不泄漏上去");
 if(failures){printf("test_apic: %u failures\n",failures);return 1;}
 printf("test_apic: ok\n");
 return 0;
}
