#ifndef SF_TIME_H
#define SF_TIME_H
#include <stdint.h>
/* 纯时间换算：不依赖内核或 libc，供 UEFI 基线、RTC 模块与宿主测试共用。
 * 所有墙钟值均为 Unix 纪元（1970-01-01T00:00:00Z）秒；时区偏移按
 * “本地时间 = UTC + offset”约定，单位为分钟。 */
#define SF_TIME_YEAR_MIN 1970u
#define SF_TIME_YEAR_MAX 9999u
#define SF_TIME_TZ_UNSPECIFIED (-2047)
static inline int sf_time_leap(uint32_t year){
 return (year%4u==0u&&year%100u!=0u)||year%400u==0u;
}
static inline unsigned sf_time_month_days(uint32_t year,unsigned month){
 static const uint8_t days[12]={31,28,31,30,31,30,31,31,30,31,30,31};
 if(!month||month>12)return 0;
 return month==2&&sf_time_leap(year)?29u:days[month-1];
}
static inline int sf_time_valid(uint32_t year,unsigned month,unsigned day,unsigned hour,unsigned minute,unsigned second){
 return year>=SF_TIME_YEAR_MIN&&year<=SF_TIME_YEAR_MAX&&month>=1&&month<=12&&
  day>=1&&day<=sf_time_month_days(year,month)&&hour<24&&minute<60&&second<60;
}
/* Howard Hinnant 的 civil-from-days 算法；返回 1970-01-01 起的天数。 */
static inline int64_t sf_time_days_from_civil(int64_t year,unsigned month,unsigned day){
 year-=(month<=2);
 int64_t era=(year>=0?year:year-399)/400;
 unsigned yoe=(unsigned)(year-era*400);
 unsigned doy=(153u*(month+(month>2?-3u:9u))+2u)/5u+day-1u;
 unsigned doe=yoe*365u+yoe/4u-yoe/100u+doy;
 return era*146097+(int64_t)doe-719468;
}
static inline void sf_time_civil_from_days(int64_t days,int32_t*year,unsigned*month,unsigned*day){
 days+=719468;
 int64_t era=(days>=0?days:days-146096)/146097;
 unsigned doe=(unsigned)(days-era*146097);
 unsigned yoe=(doe-doe/1460u+doe/36524u-doe/146096u)/365u;
 int64_t y=(int64_t)yoe+era*400;
 unsigned doy=doe-(365u*yoe+yoe/4u-yoe/100u);
 unsigned mp=(5u*doy+2u)/153u;
 unsigned d=doy-(153u*mp+2u)/5u+1u;
 unsigned m=mp+(mp<10u?3u:-9u);
 *year=(int32_t)(y+(m<=2u));
 *month=m;*day=d;
}
/* 本地日历时间换算为 UTC 纪元秒。时区非法或结果早于 1970 时返回 -1。 */
static inline int sf_time_epoch(uint32_t year,unsigned month,unsigned day,unsigned hour,
                                unsigned minute,unsigned second,int32_t timezone,uint64_t*out){
 if(!out||!sf_time_valid(year,month,day,hour,minute,second))return -1;
 if(timezone< -1440||timezone>1440)return -1;
 int64_t local=sf_time_days_from_civil(year,month,day)*86400+
  (int64_t)hour*3600+(int64_t)minute*60+(int64_t)second;
 int64_t utc=local-(int64_t)timezone*60;
 if(utc<0)return -1;
 *out=(uint64_t)utc;
 return 0;
}
/* UTC 纪元秒换算为本地日历时间。越界返回 -1。 */
static inline int sf_time_civil(uint64_t epoch,int32_t timezone,int32_t*year,unsigned*month,
                                unsigned*day,unsigned*hour,unsigned*minute,unsigned*second){
 if(timezone< -1440||timezone>1440)return -1;
 int64_t local=(int64_t)epoch+(int64_t)timezone*60;
 int64_t days=local/86400;
 int64_t seconds=local%86400;
 if(days<0)return -1;
 sf_time_civil_from_days(days,year,month,day);
 *hour=(unsigned)(seconds/3600);*minute=(unsigned)((seconds/60)%60);*second=(unsigned)(seconds%60);
 return 0;
}
/* 固定 19 字节 "YYYY-MM-DD HH:MM:SS"（无终止符）；调用方负责追加 '\0'。 */
static inline void sf_time_format(uint64_t epoch,int32_t timezone,char out[20]){
 int32_t year;unsigned month,day,hour,minute,second;
 if(sf_time_civil(epoch,timezone,&year,&month,&day,&hour,&minute,&second)){
  for(unsigned i=0;i<20;i++)out[i]='0';
  return;
 }
 out[0]=(char)('0'+year/1000%10);out[1]=(char)('0'+year/100%10);
 out[2]=(char)('0'+year/10%10);out[3]=(char)('0'+year%10);
 out[4]='-';out[5]=(char)('0'+month/10);out[6]=(char)('0'+month%10);
 out[7]='-';out[8]=(char)('0'+day/10);out[9]=(char)('0'+day%10);
 out[10]=' ';
 out[11]=(char)('0'+hour/10);out[12]=(char)('0'+hour%10);
 out[13]=':';out[14]=(char)('0'+minute/10);out[15]=(char)('0'+minute%10);
 out[16]=':';out[17]=(char)('0'+second/10);out[18]=(char)('0'+second%10);
}
#endif
