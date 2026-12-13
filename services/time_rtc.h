#ifndef SF_TIME_SERVICE_H
#define SF_TIME_SERVICE_H
#include "sf.h"
/* RTC 原始快照：保存 CMOS 寄存器原值，格式由 flags 标明，
 * BCD/12 小时/世纪/闰年的解释全部留在 ring 3。 */
#define SF_RTC_BINARY 1u
#define SF_RTC_24HOUR 2u
#define SF_RTC_CENTURY 4u
typedef struct {
 uint32_t size,flags;
 uint8_t second,minute,hour,day,month,year,century;
 uint32_t reserved[4];
} SfRtcSnapshot;
_Static_assert(sizeof(SfRtcSnapshot)==32,"rtc snapshot layout");
typedef struct { uint32_t year,month,day,hour,minute,second; } SfRtcDateTime;
/* 读一个 CMOS 寄存器（由调用方完成索引选择）；返回 0 或负错误码。 */
typedef int (*SfRtcPortRead)(uint8_t reg,uint8_t*value,void*ctx);
/* 采集稳定快照：等待 UIP 清零，连续两次读一致才接受，最多重试 3 轮；
 * 世纪寄存器索引为 0 表示固件未报告。 */
int sf_rtc_capture(SfRtcPortRead read,void*ctx,uint8_t century_register,SfRtcSnapshot*out);
int sf_rtc_decode(const SfRtcSnapshot*snapshot,SfRtcDateTime*out);
/* 快照换算为 UTC 纪元秒；非法日期或时区返回 -1。 */
int sf_rtc_epoch(const SfRtcSnapshot*snapshot,int32_t timezone,uint64_t*out);
#endif
