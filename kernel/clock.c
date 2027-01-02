/* 平台时间与电源机制：UEFI 墙钟基线、三时钟域、RTC 锚点、平台事实查询、
 * CMOS 端口准入与 ACPI/键盘控制器回退重启。内核只做寄存器级准入，
 * BCD/12 小时/世纪/闰年与时区等解释由 ring 3 的 sf-time 模块完成。 */
#include "kernel.h"
#include "iommu.h"
static uint64_t boot_epoch,rtc_epoch,rtc_tick;
static uint32_t boot_valid,rtc_valid;static int32_t rtc_timezone;
static SfFadtInfo fadt;
/* 时钟状态锁（等级 2，子系统锁）：墙钟锚点、锚点滴答、时区与 FADT 复位/世纪
 * 事实由它独占。CMOS 的索引/数据是两个端口，多核并发会写坏读回值，平台端口
 * 准入同样在这把锁内串行化；锁内不再调任何会取锁的函数。 */
#ifndef SF_HOST_TEST
static KernelLock clock_lock={0,0,LOCK_RANK_SUBSYSTEM};
#endif
static int firmware_read(void*c,uint64_t address,void*dst,size_t bytes){
 SfBootInfo*b=c;if(address<4096||address>=0x100000000ull||bytes>0x100000000ull-address)return 1;
 BootMemory*map=(void*)b->memory_map;
 for(uint64_t i=0;i<b->memory_map_entry_count;i++){BootMemory*m=&map[i];if((m->type!=9&&m->type!=10)||m->pages>UINT64_MAX/4096)continue;uint64_t n=m->pages*4096;if(address>=m->physical&&address-m->physical<=n&&bytes<=n-(address-m->physical)){memcpy(dst,(void*)address,bytes);return 0;}}
 return 1;
}
void clock_init(SfBootInfo*b){
 boot_epoch=rtc_epoch=rtc_tick=0;boot_valid=rtc_valid=0;
 if(b->boot_epoch_flags&SF_BOOT_EPOCH_VALID){boot_epoch=b->boot_epoch_seconds;boot_valid=1;}
 memset(&fadt,0,sizeof(fadt));
 int r=sf_acpi_fadt(firmware_read,b,b->acpi_rsdp,&fadt);
 if(r&&r!=SF_NOT_FOUND)memset(&fadt,0,sizeof(fadt));
 serial("[TIME] baseline=");serial(boot_valid?"yes":"no");
 serial(" acpi_reset=");serial(fadt.reset_supported?"yes":"no");serial("\n");
}
static int clock_get_locked(uint32_t domain,SfClockTime*out){
 if(domain>SF_CLOCK_REALTIME)return SF_INVALID;
 memset(out,0,sizeof(*out));out->size=sizeof(*out);out->domain=domain;
 out->seconds=ticks/100;out->nanoseconds=(uint32_t)(ticks%100)*10000000u;
 if(domain==SF_CLOCK_REALTIME){
  if(rtc_valid){
   uint64_t delta=ticks-rtc_tick;
   out->seconds=rtc_epoch+delta/100;out->nanoseconds=(uint32_t)(delta%100)*10000000u;
   out->flags=SF_CLOCK_F_RTC_ANCHOR;out->timezone=rtc_timezone;
  }else if(boot_valid){
   out->seconds=boot_epoch+ticks/100;out->nanoseconds=(uint32_t)(ticks%100)*10000000u;
   out->flags=SF_CLOCK_F_UEFI_BASELINE|SF_CLOCK_F_DEGRADED;
  }else return SF_NOT_FOUND;
 }
 return SF_OK;
}
int clock_get(uint32_t domain,SfClockTime*out){
 subsys_lock_acquire(clock_lock);int r=clock_get_locked(domain,out);subsys_lock_release(clock_lock);return r;
}
static int clock_anchor_locked(uint64_t seconds,int32_t timezone){
 /* 2000-01-01..9999-12-31：拒绝全零/固件占位值，避免把垃圾寄存器当成墙钟。 */
 if(seconds<946684800ull||seconds>253402300799ull||timezone< -1440||timezone>1440)return SF_INVALID;
 rtc_epoch=seconds;rtc_tick=ticks;rtc_timezone=timezone;rtc_valid=1;
 return SF_OK;
}
int clock_anchor(uint64_t seconds,int32_t timezone){
 subsys_lock_acquire(clock_lock);int r=clock_anchor_locked(seconds,timezone);subsys_lock_release(clock_lock);return r;
}
static int rtc_index_allowed(uint8_t index){
 switch(index){
  case 0x00:case 0x02:case 0x04:case 0x07:case 0x08:case 0x09:case 0x0a:case 0x0b:return 1;
  default:return fadt.rtc_century!=0&&index==fadt.rtc_century;
 }
}
/* 平台端口准入：仅 platform.rtc 持有者可访问 CMOS 索引/数据端口。
 * 数据端口只读；索引端口只允许时间字段与固件报告的世纪寄存器，
 * 并强制屏蔽 NMI（与固件交接后的访问约定一致）。 */
static long platform_port_locked(Task*t,uint64_t port,uint64_t operation,uint64_t value){
 unsigned width=(unsigned)(operation&255u);int write=(operation&256u)!=0;
 if((operation&~0x1ffull)||width!=1)return SF_INVALID;
 if(!clock_allowed(t))return SF_DENIED;
 if(port==SF_PLATFORM_RTC_INDEX_PORT){
  if(!write||value>255u)return SF_DENIED;
  uint8_t index=(uint8_t)value;
  if(!rtc_index_allowed(index))return SF_DENIED;
  outb(SF_PLATFORM_RTC_INDEX_PORT,(uint8_t)(index|0x80));
  return SF_OK;
 }
 if(port==SF_PLATFORM_RTC_DATA_PORT){
  if(write)return SF_DENIED;
  return inb(SF_PLATFORM_RTC_DATA_PORT);
 }
 return SF_DENIED;
}
long platform_port(Task*t,uint64_t port,uint64_t operation,uint64_t value){
 subsys_lock_acquire(clock_lock);long r=platform_port_locked(t,port,operation,value);subsys_lock_release(clock_lock);return r;
}
static int clock_platform_locked(SfPlatformInfo*out){
 if(!out)return SF_INVALID;
 out->size=sizeof(*out);out->flags=0;out->rtc_century=fadt.rtc_century;out->reserved=0;
 if(fadt.rtc_century)out->flags|=SF_PLATFORM_F_RTC_CENTURY;
 if(fadt.reset_supported)out->flags|=SF_PLATFORM_F_ACPI_RESET;
 return SF_OK;
}
int clock_platform(SfPlatformInfo*out){
 subsys_lock_acquire(clock_lock);int r=clock_platform_locked(out);subsys_lock_release(clock_lock);return r;
}
int clock_allowed(const Task*t){
 return t->pid==1||task_main_c(t)->platform_rtc;
}
static void io_delay(void){outb(0x80,0);}
static void reset_write(uint64_t address,uint32_t value,uint8_t width,int memory){
 if(memory){volatile uint8_t*p=(volatile uint8_t*)(uintptr_t)address;if(width<=8)*p=(uint8_t)value;else if(width<=16)*(volatile uint16_t*)p=(uint16_t)value;else *(volatile uint32_t*)p=value;return;}
 uint16_t port=(uint16_t)address;
 if(width<=8)outb(port,(uint8_t)value);
 else if(width<=16)__asm__ volatile("outw %0,%1"::"a"((uint16_t)value),"Nd"(port));
 else __asm__ volatile("outl %0,%1"::"a"(value),"Nd"(port));
}
int platform_reboot(void){
 if(fadt.reset_supported){
  if(fadt.reset_space==1&&!(fadt.reset_address&~0xffffull)){reset_write(fadt.reset_address,fadt.reset_value,fadt.reset_width,0);io_delay();}
  else if(fadt.reset_space==0&&fadt.reset_address<0x40000000ull){reset_write(fadt.reset_address,fadt.reset_value,fadt.reset_width,1);io_delay();}
 }
 /* PCI 复位控制寄存器：先置 SYS_RST，再置完整复位。 */
 outb(0xcf9,0x02);io_delay();outb(0xcf9,0x06);
 for(unsigned i=0;i<100000;i++){if(!(inb(0x64)&2))break;__asm__ volatile("pause");}
 outb(0x64,0xfe);
 struct {uint16_t limit;uint64_t base;} __attribute__((packed)) idt={0,0};
 __asm__ volatile("lidt %0; int3"::"m"(idt));
 return SF_DEVICE_GONE;
}
