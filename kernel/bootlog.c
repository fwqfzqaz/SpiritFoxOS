/* 有界启动日志：环形槽位 + 行缓冲。所有 serial() 文本自动入库，PID1 可经
 * SYS_BOOTLOG 读取快照；panic 时把寄存器与最近日志写入固定落点并输出。
 * 全程只用整数与字符，不分配内存、不使用格式化库。 */
#include "kernel.h"
#define KLOG_ENTRIES 64
#define KLOG_TEXT 96
typedef struct {uint32_t ticks;uint8_t level,length;char text[KLOG_TEXT];} KLogEntry;
static KLogEntry slots[KLOG_ENTRIES];
/* 单调递增的已提交行数；槽位为 seq%KLOG_ENTRIES，length 最后发布。 */
static uint32_t head;
static char line[KLOG_TEXT];static uint32_t line_used;static uint8_t line_level;
static char dump[SF_BOOTLOG_BYTES];
/* 提交行缓冲：先清 length（槽位未就绪），填 ticks/level/text，最后发布长度。
 * 行满续写同样走这里，级别保持不变以便归入同一级别。 */
static void klog_commit(void){
 uint32_t seq=__atomic_fetch_add(&head,1,__ATOMIC_RELAXED),n=line_used;
 KLogEntry*e=&slots[seq%KLOG_ENTRIES];
 e->length=0;e->ticks=(uint32_t)ticks;e->level=line_level;
 for(uint32_t i=0;i<n;i++)e->text[i]=line[i];
 e->text[n]=0;
 __atomic_store_n(&e->length,(uint8_t)n,__ATOMIC_RELEASE);
 line_used=0;
}
void bootlog_level(uint8_t level){line_level=level<3?level:3;}
void bootlog_write(const char*s){
 while(*s){
  char c=*s++;
  if(c=='\r')continue;
  if(c=='\n'){klog_commit();line_level=0;continue;}
  if(line_used>=KLOG_TEXT-1)klog_commit();
  line[line_used++]=c;
 }
}
static uint32_t put_uint(char*out,uint32_t at,uint32_t v){
 char digits[10];uint32_t n=0;
 if(!v)digits[n++]='0';
 while(v&&n<sizeof(digits)){digits[n++]=(char)('0'+v%10);v/=10;}
 while(n)out[at++]=digits[--n];
 return at;
}
uint32_t bootlog_snapshot(void){
 static const char levels[4]={'I','W','E','P'};
 uint32_t total=__atomic_load_n(&head,__ATOMIC_ACQUIRE);
 uint32_t first=total>KLOG_ENTRIES?total-KLOG_ENTRIES:0,at=0,truncated=0;
 for(uint32_t i=first;i<total;i++){
  KLogEntry*e=&slots[i%KLOG_ENTRIES];
  uint32_t n=__atomic_load_n(&e->length,__ATOMIC_ACQUIRE);
  if(!n||n>KLOG_TEXT-1)continue;
  char row[KLOG_TEXT+24];uint32_t k=0;
  row[k++]='[';k=put_uint(row,k,e->ticks);row[k++]=']';
  row[k++]='[';row[k++]=levels[e->level>3?3:e->level];row[k++]=']';row[k++]=' ';
  for(uint32_t j=0;j<n;j++)row[k++]=e->text[j];
  row[k++]='\n';
  if(at+k>SF_BOOTLOG_BYTES-1){truncated=1;break;}
  for(uint32_t j=0;j<k;j++)dump[at++]=row[j];
 }
 if(truncated&&at+12<=SF_BOOTLOG_BYTES-1){
  static const char mark[]="[truncated]\n";
  for(uint32_t j=0;j<sizeof(mark)-1;j++)dump[at++]=mark[j];
 }
 if(total>KLOG_ENTRIES&&at+24<=SF_BOOTLOG_BYTES-1){
  static const char tag[]="[dropped=";
  for(uint32_t j=0;j<sizeof(tag)-1;j++)dump[at++]=tag[j];
  at=put_uint(dump,at,total-KLOG_ENTRIES);dump[at++]=']';dump[at++]='\n';
 }
 dump[at]=0;
 return at;
}
const char*bootlog_buffer(void){return dump;}
#define SF_PANIC_MAGIC 0x534650414e494331ull /* "SFPANIC1" */
typedef struct {uint64_t magic,version,ticks,rip,rsp,rbp,rflags,rax,rbx,rcx,rdx,rsi,rdi,r8,r9,r10,r11,r12,r13,r14,r15;uint32_t log_bytes;char reason[80];char log[SF_BOOTLOG_BYTES];} SfPanicRecord;
volatile SfPanicRecord sf_panic_record;
/* 致命错误：先以级别 P 记录原因，再把寄存器与日志快照写入固定落点，最后以
 * 稳定标记输出到串口/屏幕，交给调试器或复位。 */
void bootlog_panic(const char*reason,const Frame*frame,uint64_t rsp,uint64_t rbp,uint64_t rflags){
 bootlog_level(3);
 serial("[PANIC] ");serial(reason?reason:"unknown");serial("\n");
 sf_panic_record.magic=SF_PANIC_MAGIC;sf_panic_record.version=1;sf_panic_record.ticks=ticks;
 uint32_t ri=0;
 if(reason)while(reason[ri]&&ri<sizeof(sf_panic_record.reason)-1){sf_panic_record.reason[ri]=reason[ri];ri++;}
 sf_panic_record.reason[ri]=0;
 if(frame){
  sf_panic_record.rip=frame->rip;sf_panic_record.rflags=frame->rflags;sf_panic_record.rsp=frame->rsp;
  sf_panic_record.rbp=frame->rbp;sf_panic_record.rax=frame->rax;sf_panic_record.rbx=frame->rbx;
  sf_panic_record.rcx=frame->rcx;sf_panic_record.rdx=frame->rdx;sf_panic_record.rsi=frame->rsi;
  sf_panic_record.rdi=frame->rdi;sf_panic_record.r8=frame->r8;sf_panic_record.r9=frame->r9;
  sf_panic_record.r10=frame->r10;sf_panic_record.r11=frame->r11;sf_panic_record.r12=frame->r12;
  sf_panic_record.r13=frame->r13;sf_panic_record.r14=frame->r14;sf_panic_record.r15=frame->r15;
 }else{
  sf_panic_record.rsp=rsp;sf_panic_record.rbp=rbp;sf_panic_record.rflags=rflags;
 }
 serial("[PANIC-REGS] rip=");hex(sf_panic_record.rip);
 serial(" rax=");hex(sf_panic_record.rax);serial(" rbx=");hex(sf_panic_record.rbx);
 serial(" rcx=");hex(sf_panic_record.rcx);serial(" rdx=");hex(sf_panic_record.rdx);
 serial(" rsi=");hex(sf_panic_record.rsi);serial(" rdi=");hex(sf_panic_record.rdi);
 serial(" rbp=");hex(sf_panic_record.rbp);serial(" rsp=");hex(sf_panic_record.rsp);
 serial(" r8=");hex(sf_panic_record.r8);serial(" r9=");hex(sf_panic_record.r9);
 serial(" r10=");hex(sf_panic_record.r10);serial(" r11=");hex(sf_panic_record.r11);
 serial(" r12=");hex(sf_panic_record.r12);serial(" r13=");hex(sf_panic_record.r13);
 serial(" r14=");hex(sf_panic_record.r14);serial(" r15=");hex(sf_panic_record.r15);
 serial(" rflags=");hex(sf_panic_record.rflags);serial("\n");
 uint32_t n=bootlog_snapshot();
 sf_panic_record.log_bytes=n;
 for(uint32_t i=0;i<n;i++)sf_panic_record.log[i]=bootlog_buffer()[i];
 sf_panic_record.log[n]=0;
 serial("[PANIC-LOG-BEGIN]\n");serial(bootlog_buffer());serial("[PANIC-LOG-END]\n");
 serial("[PANIC-RECORD] 0x");hex((uint64_t)(uintptr_t)&sf_panic_record);serial(" size=");hex(sizeof(sf_panic_record));serial("\n");
}
