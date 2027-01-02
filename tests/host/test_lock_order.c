/* 锁序断言：lock_spin/lock_unspin 维护每 CPU 持锁等级位图，等级必须严格
 * 递增，乱序或同等级重入都要在取锁前被判为非法。这里直接驱动 kernel.h 的
 * 锁原语（宿主单线程，ticket 不会真的等待），panic 用 longjmp 收回。
 * 锁实例放在文件作用域：longjmp 之后仍要读它们，不能依赖自动变量的值。 */
#include <setjmp.h>
#include <stdio.h>
#include <stdint.h>
#include "../../kernel/kernel.h"
unsigned sf_host_online_cpus=1;unsigned sf_host_current_cpu=0;
uint32_t lock_held[SF_MAX_CPUS];
static KernelLock kernel={0,0,LOCK_RANK_KERNEL},memory={0,0,LOCK_RANK_MEMORY},console={0,0,LOCK_RANK_CONSOLE};
static jmp_buf panic_jump;static unsigned panicked,failures;
void panic(const char*s){(void)s;panicked++;longjmp(panic_jump,1);}
static void expect(int cond,const char*what){if(!cond){printf("FAIL %s\n",what);failures++;}}
#define BIT(r) (1u<<(r))
/* 在 setjmp 保护下执行一段应当 panic 的取锁。 */
#define EXPECT_PANIC(stmt,what) do{panicked=0;if(!setjmp(panic_jump)){stmt;expect(0,what);}else expect(panicked==1,what);}while(0)
int main(void){
 /* 判定规则本身：等级必须严格大于已持有的所有等级。 */
 expect(lock_order_ok(0,LOCK_RANK_KERNEL),"空位图可以取内核锁");
 expect(lock_order_ok(0,LOCK_RANK_CONSOLE),"空位图可以取控制台锁");
 expect(lock_order_ok(BIT(LOCK_RANK_KERNEL),LOCK_RANK_CONSOLE),"内核锁之内可以取控制台锁");
 expect(!lock_order_ok(BIT(LOCK_RANK_CONSOLE),LOCK_RANK_KERNEL),"控制台锁之内不能取内核锁");
 expect(!lock_order_ok(BIT(LOCK_RANK_KERNEL),LOCK_RANK_KERNEL),"同等级重入被判为乱序");
 expect(!lock_order_ok(BIT(LOCK_RANK_KERNEL)|BIT(LOCK_RANK_CONSOLE),LOCK_RANK_CONSOLE),"更内层锁不能再取同级锁");
 expect(lock_order_ok(BIT(LOCK_RANK_KERNEL)|BIT(LOCK_RANK_MEMORY),LOCK_RANK_CONSOLE),"内核锁与页池锁之内可以取控制台锁");
 expect(!lock_order_ok(BIT(LOCK_RANK_CONSOLE),LOCK_RANK_MEMORY),"控制台锁之内不能取页池锁");
 expect(!lock_order_ok(0,0),"等级 0 不合法");
 expect(!lock_order_ok(0,32),"等级 32 越界");
 /* 正常顺序：取锁记位、放锁清位，ticket/serving 成对推进。 */
 lock_spin(&kernel,LOCK_RANK_KERNEL);
 expect(lock_held[0]==BIT(LOCK_RANK_KERNEL),"取内核锁后位图只含等级 1");
 lock_spin(&console,LOCK_RANK_CONSOLE);
 expect(lock_held[0]==(BIT(LOCK_RANK_KERNEL)|BIT(LOCK_RANK_CONSOLE)),"嵌套取控制台锁后位图含两级");
 lock_unspin(&console);
 expect(lock_held[0]==BIT(LOCK_RANK_KERNEL),"释放控制台锁后只剩内核锁");
 lock_unspin(&kernel);
 expect(lock_held[0]==0,"全部释放后位图清零");
 expect(kernel.ticket==1&&kernel.serving==1,"内核锁 ticket/serving 成对推进");
 /* 乱序：持控制台锁再取内核锁必须 panic，且断言发生在入队之前。 */
 lock_spin(&console,LOCK_RANK_CONSOLE);
 uint32_t queued=kernel.ticket;
 EXPECT_PANIC(lock_spin(&kernel,LOCK_RANK_KERNEL),"持控制台锁时取内核锁触发断言");
 expect(kernel.ticket==queued,"断言先于入队：乱序获取不占用 ticket");
 lock_unspin(&console);
 /* 锁上登记的等级与实际不符同样拒绝，避免调用方传错等级绕过锁序。 */
 uint32_t mismatched=console.ticket;
 EXPECT_PANIC(lock_spin(&kernel,LOCK_RANK_CONSOLE),"等级与锁登记不符触发断言");
 expect(kernel.ticket==queued&&console.ticket==mismatched,"等级不符同样在入队前拒绝");
 /* 三级全序：内核锁 → 页池锁 → 控制台锁，逐级取用全部记账；反向取用拒绝。 */
 lock_spin(&kernel,LOCK_RANK_KERNEL);
 lock_spin(&memory,LOCK_RANK_MEMORY);
 lock_spin(&console,LOCK_RANK_CONSOLE);
 expect(lock_held[0]==(BIT(LOCK_RANK_KERNEL)|BIT(LOCK_RANK_MEMORY)|BIT(LOCK_RANK_CONSOLE)),"三级嵌套按 1→2→3 全部记账");
 EXPECT_PANIC(lock_spin(&memory,LOCK_RANK_MEMORY),"控制台锁之内取页池锁触发断言");
 lock_unspin(&console);
 lock_unspin(&memory);
 lock_unspin(&kernel);
 expect(lock_held[0]==0,"三级嵌套全部释放后位图清零");
 /* 每 CPU 位图独立：另一个核没有持锁记录，可以单独取控制台锁。 */
 sf_host_current_cpu=1;
 lock_spin(&console,LOCK_RANK_CONSOLE);
 expect(lock_held[1]==BIT(LOCK_RANK_CONSOLE)&&lock_held[0]==0,"持锁位图按 CPU 分开记账");
 lock_unspin(&console);
 expect(lock_held[1]==0,"释放后本核位图清零");
 sf_host_current_cpu=0;
 if(failures){printf("test_lock_order: %u failures\n",failures);return 1;}
 printf("test_lock_order: ok\n");
 return 0;
}
