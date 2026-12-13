#include <stdio.h>
#include "../../include/sf.h"
#include "../../include/sf_time.h"
#include "../../services/time_rtc.h"
static unsigned checks;
#define CHECK(x) do{checks++;if(!(x)){printf("TIME FAIL line %d: %s\n",__LINE__,#x);return 1;}}while(0)
static SfRtcSnapshot snapshot(uint8_t second,uint8_t minute,uint8_t hour,uint8_t day,
                              uint8_t month,uint8_t year,uint8_t century,uint32_t flags){
 SfRtcSnapshot s;memset(&s,0,sizeof(s));s.size=sizeof(s);s.flags=flags;
 s.second=second;s.minute=minute;s.hour=hour;s.day=day;s.month=month;s.year=year;s.century=century;
 return s;
}
/* 模拟 CMOS 寄存器文件：可控制 UIP 延迟、寄存器抖动与端口错误，
 * 用于在宿主验证 sf_rtc_capture 的等待/双读/错误传播。 */
static uint8_t cmos[256];
static unsigned uip_reads,uip_stuck,unstable,reads,deny=0xff;
static void cmos_stable(void){
 memset(cmos,0,sizeof(cmos));
 cmos[0x00]=0x56;cmos[0x02]=0x34;cmos[0x04]=0x12;cmos[0x07]=0x13;
 cmos[0x08]=0x12;cmos[0x09]=0x26;cmos[0x0b]=0x02;cmos[0x32]=0x20;
 uip_reads=uip_stuck=unstable=reads=0;deny=0xff;
}
static int fake_cmos(uint8_t reg,uint8_t*value,void*ctx){
 (void)ctx;reads++;
 if(reg==deny)return SF_DENIED;
 if(reg==0x0a&&uip_stuck){*value=0x80;return SF_OK;}
 if(reg==0x0a&&uip_reads){uip_reads--;*value=0x80;return SF_OK;}
 if(reg==0x00&&unstable){*value=(uint8_t)(cmos[0]+(reads&1));return SF_OK;}
 *value=cmos[reg];return SF_OK;
}
int main(void){
 uint64_t epoch;
 CHECK(sf_time_days_from_civil(1970,1,1)==0);
 CHECK(sf_time_days_from_civil(2000,1,1)==10957);
 CHECK(sf_time_days_from_civil(2024,2,29)==19782);
 CHECK(sf_time_leap(2000)&&sf_time_leap(2024)&&!sf_time_leap(1900)&&!sf_time_leap(2100));
 CHECK(sf_time_month_days(2024,2)==29&&sf_time_month_days(2023,2)==28);
 CHECK(sf_time_valid(2024,2,29,23,59,59)&&!sf_time_valid(2023,2,29,0,0,0));
 CHECK(!sf_time_valid(2024,4,31,0,0,0)&&!sf_time_valid(1969,12,31,0,0,0));
 CHECK(!sf_time_epoch(2024,1,1,0,0,0,0,&epoch)&&epoch==1704067200);
 CHECK(!sf_time_epoch(2024,1,1,8,0,0,480,&epoch)&&epoch==1704067200);
 CHECK(!sf_time_epoch(2024,1,1,0,0,0,-480,&epoch)&&epoch==1704096000);
 CHECK(sf_time_epoch(2024,1,1,0,0,0,1441,&epoch)==-1);
 int32_t year;unsigned month,day,hour,minute,second;
 CHECK(!sf_time_civil(1704067200,480,&year,&month,&day,&hour,&minute,&second));
 CHECK(year==2024&&month==1&&day==1&&hour==8&&minute==0&&second==0);
 CHECK(!sf_time_civil(1797165296,0,&year,&month,&day,&hour,&minute,&second));
 CHECK(year==2026&&month==12&&day==13&&hour==12&&minute==34&&second==56);
 char text[20];memset(text,'x',sizeof(text));sf_time_format(1797165296,0,text);text[19]=0;
 CHECK(!strcmp(text,"2026-12-13 12:34:56"));

 SfRtcSnapshot s=snapshot(0x56,0x34,0x12,0x13,0x12,0x26,0x20,SF_RTC_CENTURY|SF_RTC_24HOUR);
 CHECK(!sf_rtc_epoch(&s,0,&epoch)&&epoch==1797165296);
 s=snapshot(0x59,0x59,0x23,0x29,0x02,0x24,0x20,SF_RTC_CENTURY|SF_RTC_24HOUR);
 CHECK(!sf_rtc_epoch(&s,0,&epoch)&&epoch==1709251199);
 s=snapshot(0x00,0x30,0x81,0x13,0x12,0x26,0x20,SF_RTC_CENTURY);
 CHECK(!sf_rtc_epoch(&s,0,&epoch));
 SfRtcDateTime date;CHECK(!sf_rtc_decode(&s,&date)&&date.hour==13&&date.minute==30);
 s=snapshot(0x00,0x30,0x92,0x13,0x12,0x26,0x20,SF_RTC_CENTURY);
 CHECK(!sf_rtc_decode(&s,&date)&&date.hour==12);
 s=snapshot(0x00,0x30,0x12,0x13,0x12,0x26,0x20,SF_RTC_CENTURY);
 CHECK(!sf_rtc_decode(&s,&date)&&date.hour==0);
 s=snapshot(0x59,0x58,0x11,0x31,0x12,0x99,0,0);
 CHECK(!sf_rtc_epoch(&s,0,&epoch)&&epoch==946641539);
 s=snapshot(0x56,0x34,0x12,0x13,0x12,0x26,0,SF_RTC_24HOUR);
 CHECK(!sf_rtc_epoch(&s,0,&epoch)&&epoch==1797165296);
 s=snapshot(0x1a,0x34,0x12,0x13,0x12,0x26,0x20,SF_RTC_CENTURY|SF_RTC_24HOUR);
 CHECK(sf_rtc_decode(&s,&date)==SF_BAD_FORMAT);
 s=snapshot(0x00,0x00,0x00,0x32,0x12,0x26,0x20,SF_RTC_CENTURY|SF_RTC_24HOUR);
 CHECK(sf_rtc_decode(&s,&date)==SF_BAD_FORMAT);
 s=snapshot(0x00,0x00,0x00,0x13,0x13,0x26,0x20,SF_RTC_CENTURY|SF_RTC_24HOUR);
 CHECK(sf_rtc_decode(&s,&date)==SF_BAD_FORMAT);
 s=snapshot(0x56,0x34,0x12,0x13,0x12,0x26,0x20,SF_RTC_CENTURY|SF_RTC_24HOUR);
 s.size=0;CHECK(sf_rtc_decode(&s,&date)==SF_BAD_FORMAT);

 /* 模块侧 CMOS 采集：UIP 等待、双读稳定、世纪寄存器与错误传播。 */
 SfRtcSnapshot captured;
 CHECK(sf_rtc_capture(0,0,0,&captured)==SF_INVALID);
 CHECK(sf_rtc_capture(fake_cmos,0,0x32,0)==SF_INVALID);
 cmos_stable();
 CHECK(sf_rtc_capture(fake_cmos,0,0x32,&captured)==SF_OK);
 CHECK(captured.size==sizeof(captured));
 CHECK((captured.flags&(SF_RTC_24HOUR|SF_RTC_CENTURY))==(SF_RTC_24HOUR|SF_RTC_CENTURY));
 CHECK(!sf_rtc_epoch(&captured,0,&epoch)&&epoch==1797165296);
 cmos_stable();uip_reads=3;
 CHECK(sf_rtc_capture(fake_cmos,0,0x32,&captured)==SF_OK);
 cmos_stable();unstable=1;
 CHECK(sf_rtc_capture(fake_cmos,0,0x32,&captured)==SF_BUSY);
 cmos_stable();uip_stuck=1;
 CHECK(sf_rtc_capture(fake_cmos,0,0x32,&captured)==SF_TIMEOUT);
 cmos_stable();
 CHECK(sf_rtc_capture(fake_cmos,0,0,&captured)==SF_OK);
 CHECK(!(captured.flags&SF_RTC_CENTURY));
 CHECK(!sf_rtc_epoch(&captured,0,&epoch)&&epoch==1797165296);
 cmos_stable();deny=0x04;
 CHECK(sf_rtc_capture(fake_cmos,0,0x32,&captured)==SF_DENIED);
 printf("TIME PASS: %u checks; leap years, leap day, timezone offsets, BCD/12h/century RTC, invalid dates and CMOS capture (UIP wait, double read, error propagation)\n",checks);
 return 0;
}
