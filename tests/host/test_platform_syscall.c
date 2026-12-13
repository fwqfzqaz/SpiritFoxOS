#include "core_fixture.h"
/* LTO 会把 SYS_COMPAT_SET 分支一并保留；本用例不覆盖兼容层，只要求链接可达。 */
int sf_compat_register(Task*t,uint64_t handler,uint64_t frame,uint64_t flags,uint64_t stack){
 (void)t;(void)handler;(void)frame;(void)flags;(void)stack;return SF_DENIED;
}
static long platform_call(uint64_t number,uint64_t a,uint64_t b,uint64_t c){
 Frame f={0};f.rax=number;f.rdi=a;f.rsi=b;f.rdx=c;return syscall(&f);
}
int main(void){
 (void)plan;reset(100);SfClockTime clock;SfPlatformInfo info;
 tasks[1].pid=2;tasks[1].state=T_READY;tasks[1].main=1;tasks[1].main_slot=1;
 current=0;
 CHECK(platform_call(SYS_CLOCK_GET,3,(uint64_t)(uintptr_t)&clock,0)==SF_INVALID);
 CHECK(platform_call(SYS_CLOCK_GET,SF_CLOCK_REALTIME,(uint64_t)(uintptr_t)&clock,0)==SF_NOT_FOUND);
 CHECK(platform_call(SYS_CLOCK_GET,SF_CLOCK_REALTIME,0,0)==SF_INVALID);
 /* 未持有 platform.rtc 的模块：锚点、平台事实、CMOS 端口与重启全部拒绝。 */
 current=1;
 CHECK(platform_call(SYS_CLOCK_ANCHOR,1700000000,0,0)==SF_DENIED);
 CHECK(platform_call(SYS_PLATFORM_INFO,(uint64_t)(uintptr_t)&info,sizeof(info),0)==SF_DENIED);
 CHECK(platform_call(SYS_PORT_IO,SF_PLATFORM_RTC_INDEX_PORT,257,0x00)==SF_DENIED);
 CHECK(platform_call(SYS_PORT_IO,SF_PLATFORM_RTC_DATA_PORT,1,0)==SF_DENIED);
 CHECK(platform_call(SYS_PLATFORM_GRANT,2,SF_PLATFORM_RTC,0)==SF_DENIED);
 CHECK(platform_call(SYS_REBOOT,0,0,0)==SF_DENIED);
 current=0;
 CHECK(platform_call(SYS_PLATFORM_GRANT,0,SF_PLATFORM_RTC,0)==SF_INVALID);
 CHECK(platform_call(SYS_PLATFORM_GRANT,999,SF_PLATFORM_RTC,0)==SF_NOT_FOUND);
 CHECK(platform_call(SYS_PLATFORM_GRANT,2,0,0)==SF_INVALID);
 CHECK(platform_call(SYS_PLATFORM_GRANT,2,SF_PLATFORM_RTC,1)==SF_INVALID);
 CHECK(platform_call(SYS_PLATFORM_GRANT,2,SF_PLATFORM_RTC,0)==SF_OK);
 current=1;
 CHECK(platform_call(SYS_PLATFORM_INFO,(uint64_t)(uintptr_t)&info,sizeof(info)-1,0)==SF_INVALID);
 CHECK(platform_call(SYS_PLATFORM_INFO,(uint64_t)(uintptr_t)&info,sizeof(info),0)==SF_OK);
 CHECK(info.flags==(SF_PLATFORM_F_RTC_CENTURY|SF_PLATFORM_F_ACPI_RESET)&&info.rtc_century==0x32);
 /* 授权后只可 8 位写时间/世纪索引，8 位读数据端口。 */
 CHECK(platform_call(SYS_PORT_IO,SF_PLATFORM_RTC_INDEX_PORT,257,0x00)==SF_OK);
 CHECK(platform_call(SYS_PORT_IO,SF_PLATFORM_RTC_INDEX_PORT,257,0x30)==SF_DENIED);
 CHECK(platform_call(SYS_PORT_IO,SF_PLATFORM_RTC_INDEX_PORT,257,0x32)==SF_OK);
 CHECK(platform_call(SYS_PORT_IO,SF_PLATFORM_RTC_INDEX_PORT,1,0x00)==SF_DENIED);
 CHECK(platform_call(SYS_PORT_IO,SF_PLATFORM_RTC_DATA_PORT,257,0)==SF_DENIED);
 CHECK(platform_call(SYS_PORT_IO,SF_PLATFORM_RTC_DATA_PORT,1,0)==SF_OK);
 CHECK(platform_call(SYS_PORT_IO,SF_PLATFORM_RTC_INDEX_PORT,258,0x00)==SF_INVALID);
 CHECK(platform_call(SYS_PORT_IO,0x60,1,0)==SF_DENIED);
 CHECK(platform_call(SYS_CLOCK_ANCHOR,1700000000,0,0)==SF_OK);
 CHECK(platform_call(SYS_CLOCK_ANCHOR,1700000000,(uint64_t)(int64_t)-1441,0)==SF_INVALID);
 CHECK(platform_call(SYS_CLOCK_ANCHOR,1700000000,(uint64_t)(int64_t)1441,0)==SF_INVALID);
 CHECK(platform_call(SYS_CLOCK_ANCHOR,1700000000,480,0)==SF_OK);
 current=0;
 CHECK(platform_call(SYS_REBOOT,1,0,0)==SF_INVALID);
 CHECK(platform_call(SYS_REBOOT,0,0,0)==SF_DEVICE_GONE);
 tasks[1].state=T_DEAD;current=0;
 CHECK(platform_call(SYS_PLATFORM_GRANT,2,SF_PLATFORM_RTC,0)==SF_NOT_FOUND);
 printf("PLATFORM SYSCALL PASS: 31 checks; public clock domain validation, timezone bounds, platform info/anchor/reboot PID1 gating, CMOS port window and platform grant argument and dead-PID failures\n");return 0;
}
