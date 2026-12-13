#include "time_rtc.h"
#include "sf_time.h"
/* UIP 置位时寄存器可能在更新；等待上限只用于卡死的主板，正常在首次循环内通过。 */
static int rtc_wait(SfRtcPortRead read,void*ctx){
 for(unsigned i=0;i<100000;i++){
  uint8_t value;
  int r=read(0x0a,&value,ctx);if(r)return r;
  if(!(value&0x80))return SF_OK;
 }
 return SF_TIMEOUT;
}
static int rtc_fields(SfRtcPortRead read,void*ctx,uint8_t century_register,SfRtcSnapshot*s){
 int r;
 if((r=read(0x00,&s->second,ctx)))return r;
 if((r=read(0x02,&s->minute,ctx)))return r;
 if((r=read(0x04,&s->hour,ctx)))return r;
 if((r=read(0x07,&s->day,ctx)))return r;
 if((r=read(0x08,&s->month,ctx)))return r;
 if((r=read(0x09,&s->year,ctx)))return r;
 uint8_t status;
 if((r=read(0x0b,&status,ctx)))return r;
 if(century_register){
  if((r=read(century_register,&s->century,ctx)))return r;
  s->flags|=SF_RTC_CENTURY;
 }
 if(status&0x04)s->flags|=SF_RTC_BINARY;
 if(status&0x02)s->flags|=SF_RTC_24HOUR;
 return SF_OK;
}
int sf_rtc_capture(SfRtcPortRead read,void*ctx,uint8_t century_register,SfRtcSnapshot*out){
 if(!read||!out)return SF_INVALID;
 for(unsigned attempt=0;attempt<3;attempt++){
  SfRtcSnapshot a,b;memset(&a,0,sizeof(a));memset(&b,0,sizeof(b));
  int r=rtc_wait(read,ctx);if(r)return r;
  if((r=rtc_fields(read,ctx,century_register,&a)))return r;
  if((r=rtc_wait(read,ctx)))return r;
  if((r=rtc_fields(read,ctx,century_register,&b)))return r;
  if(!memcmp(&a,&b,sizeof(a))){a.size=sizeof(a);*out=a;return SF_OK;}
 }
 return SF_BUSY;
}
static int bcd(uint8_t value,uint32_t*out){
 uint32_t high=value>>4,low=value&15u;
 if(high>9||low>9)return -1;
 *out=high*10+low;return 0;
}
static int field(const SfRtcSnapshot*s,uint8_t value,uint32_t*out){
 if(s->flags&SF_RTC_BINARY){*out=value;return 0;}
 return bcd(value,out);
}
int sf_rtc_decode(const SfRtcSnapshot*snapshot,SfRtcDateTime*out){
 if(!snapshot||!out||snapshot->size!=sizeof(*snapshot))return SF_BAD_FORMAT;
 uint32_t second,minute,hour,day,month,year,century=0;
 if(field(snapshot,snapshot->second,&second)||field(snapshot,snapshot->minute,&minute)||
    field(snapshot,snapshot->day,&day)||field(snapshot,snapshot->month,&month)||
    field(snapshot,snapshot->year,&year))return SF_BAD_FORMAT;
 uint8_t raw_hour=snapshot->hour;
 if(!(snapshot->flags&SF_RTC_24HOUR)){
  int pm=(raw_hour&0x80)!=0;raw_hour&=0x7f;
  if(field(snapshot,raw_hour,&hour))return SF_BAD_FORMAT;
  if(hour==12)hour=0;
  if(pm)hour+=12;
 }else if(field(snapshot,raw_hour,&hour))return SF_BAD_FORMAT;
 uint32_t full_year;
 if((snapshot->flags&SF_RTC_CENTURY)&&!field(snapshot,snapshot->century,&century)&&
    century>=19&&century<=99)full_year=century*100+year;
 else full_year=year<70?2000+year:1900+year;
 if(!sf_time_valid(full_year,month,day,hour,minute,second))return SF_BAD_FORMAT;
 out->year=full_year;out->month=month;out->day=day;
 out->hour=hour;out->minute=minute;out->second=second;
 return SF_OK;
}
int sf_rtc_epoch(const SfRtcSnapshot*snapshot,int32_t timezone,uint64_t*out){
 SfRtcDateTime date;
 int r=sf_rtc_decode(snapshot,&date);if(r)return r;
 if(sf_time_epoch(date.year,date.month,date.day,date.hour,date.minute,date.second,timezone,out))
  return SF_BAD_FORMAT;
 return SF_OK;
}
