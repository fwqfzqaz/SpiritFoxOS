/* sf-time：ring 3 平台时间服务。持有 platform.rtc 授权后直接经 SYS_PORT_IO
 * 读取 CMOS 索引/数据端口，自行等待 UIP、双读比对并解释 BCD/12 小时/世纪
 * 寄存器与闰年，按 UTC 锚定内核 realtime 时钟；之后周期性重读 RTC 纠正漂移。
 * RTC 不可用时明确降级，不猜测时间。 */
#include "libsf.h"
#include "arguments.h"
#include "sf_time.h"
#include "time_rtc.h"
static int32_t timezone;
static uint8_t rtc_century;
static int platform_ready;
static int parse_timezone(const SfBootArgs*a,size_t size){
 for(unsigned i=0;i<a->argc;i++){
  const char*arg=sf_argument(a,size,i);if(!arg)return SF_BAD_FORMAT;
  if(!strncmp(arg,"tz=",3)){
   const char*p=arg+3;int sign=1;if(*p=='+')p++;else if(*p=='-'){sign=-1;p++;}
   if(!*p)return SF_BAD_FORMAT;
   int value=0;while(*p){if(*p<'0'||*p>'9')return SF_BAD_FORMAT;value=value*10+(*p-'0');if(value>1440)return SF_BAD_FORMAT;p++;}
   timezone=sign*value;return SF_OK;
  }
 }
 return SF_OK;
}
/* 选索引后读数据端口；SYS_PORT_IO 的操作编码低位为宽度，bit8 为写。 */
static int cmos_read(uint8_t reg,uint8_t*value,void*ctx){
 (void)ctx;
 long r=sf_sys(SYS_PORT_IO,SF_PLATFORM_RTC_INDEX_PORT,257u,reg);
 if(r)return (int)r;
 r=sf_sys(SYS_PORT_IO,SF_PLATFORM_RTC_DATA_PORT,1u,0);
 if(r<0)return (int)r;
 *value=(uint8_t)r;return SF_OK;
}
static int platform_query(void){
 SfPlatformInfo info;
 long r=sf_sys(SYS_PLATFORM_INFO,(uint64_t)&info,sizeof(info),0);
 if(r)return (int)r;
 rtc_century=(info.flags&SF_PLATFORM_F_RTC_CENTURY)?(uint8_t)info.rtc_century:0;
 return SF_OK;
}
static int anchor_once(uint64_t*epoch){
 if(!platform_ready){
  int queried=platform_query();if(queried)return queried;
  platform_ready=1;
 }
 SfRtcSnapshot snapshot;
 int captured=sf_rtc_capture(cmos_read,0,rtc_century,&snapshot);
 if(captured)return captured;
 uint64_t value;int decoded=sf_rtc_epoch(&snapshot,timezone,&value);if(decoded)return decoded;
 long r=sf_sys(SYS_CLOCK_ANCHOR,value,(uint64_t)(int64_t)timezone,0);if(r)return (int)r;
 if(epoch)*epoch=value;
 return SF_OK;
}
long sf_main(const SfBootArgs*a,size_t size){
 if(size!=sizeof(*a)||a->abi_major!=1)return SF_ABI_MISMATCH;
 int parsed=parse_timezone(a,size);if(parsed)return parsed;
 uint64_t epoch=0;int result=SF_DENIED;
 /* PID1 在 spawn 后授予 platform.rtc；最多等待 5 秒。 */
 for(unsigned i=0;i<500&&result==SF_DENIED;i++){
  SfMessage m;
  if(sf_recv(a->service,&m,sf_deadline(10))==SF_TIMEOUT)result=anchor_once(&epoch);
  else result=anchor_once(&epoch);
 }
 if(result){
  sf_log("[TIME] RTC unavailable; wall clock falls back to UEFI baseline\n");
  return result;
 }
 char text[20];sf_time_format(epoch,timezone,text);text[19]=0;
 sf_log("[TIME] RTC authoritative ");sf_log(text);sf_log("\n");
 for(;;){
  SfMessage m;long sender=sf_recv(a->service,&m,sf_deadline(60000));
  if(sender>=0){m.status=SF_OK;m.length=0;sf_send(a->manager,&m);}
  else if(sender!=SF_TIMEOUT){
   sf_log("[TIME] service endpoint lost; keeping last RTC anchor\n");
   return sender;
  }
  for(unsigned attempt=0;attempt<3;attempt++){
   int r=anchor_once(0);
   if(!r)break;
   if(attempt==2){
    sf_log("[TIME] RTC read failed; keeping last anchor\n");
    if(r==SF_DENIED)return r;
   }else sf_recv(a->service,&m,sf_deadline(100));
  }
 }
}
