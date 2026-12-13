/* S1 工作负载的编辑器应用：在 runw 授予的可写目录内创建或覆盖文件。
 * 多行内容由 shell 的多次 --append 调用累积，避免把编辑缓冲区塞进参数。 */
#include "libsf.h"
#include "arguments.h"
#include "sf_file.h"
#define EDIT_MAX 4096u

static unsigned text_length(const char*text){
 unsigned n=0;while(n<=EDIT_MAX&&text[n])n++;return n;
}

long sf_main(const SfBootArgs*a,size_t bytes){
 if(sf_boot_arguments_validate(a,bytes))return 1;
 /* 持久化提交在慢速设备上可能超过通用 3s 预算，编辑器单独放宽等待上限。 */
 SfFileClient c;if(sf_file_client_init(&c,a->manager,a->service,30000))return 2;
 int64_t root=sf_file_root(&c);if(root<0)return 3;
 SfFileStat info;if(sf_file_stat(&c,root,&info)||info.type!=SF_TYPE_DIRECTORY)return 4;
 if((info.mode&(SF_OPEN_READ|SF_OPEN_WRITE))!=(SF_OPEN_READ|SF_OPEN_WRITE)){
  sf_log("EDIT: root is read-only\n");return 5;
 }
 unsigned index=1;int append=0;const char*first=a->argc>1u?sf_argument(a,bytes,1):0;if(!first)return 6;
 if(!strcmp(first,"--append")){append=1;index=2;}
 const char*name=(int)a->argc>(int)index?sf_argument(a,bytes,index):0;
 const char*text=(name&&(int)a->argc>(int)index+1)?sf_argument(a,bytes,index+1):0;
 if(!name||!name[0]||!text||(int)a->argc!=(int)index+2)return 7;
 unsigned n=text_length(text);if(n>EDIT_MAX)return 8;
 int64_t file=sf_file_openat(&c,root,name,SF_OPEN_READ|SF_OPEN_WRITE);
 if(file==SF_NOT_FOUND){
  file=sf_file_create(&c,root,name,0644);
  if(file<0){sf_log("EDIT: create failed code=");sf_number(file<0?-file:file);sf_log("\n");return 9;}
 }else if(file<0){sf_log("EDIT: open failed code=");sf_number(-file);sf_log("\n");return 9;}
 if(append){
  if(sf_file_stat(&c,file,&info)<0)return 10;
  if(sf_file_seek(&c,file,info.size)<0)return 10;
 }else if(sf_file_truncate(&c,file,0)<0||sf_file_seek(&c,file,0)<0)return 11;
 if(sf_file_write(&c,file,text,n)!=(int64_t)n)return 12;
 if(sf_file_close(&c,file)||c.error)return 13;
 sf_log("EDIT: saved bytes=");sf_number(n);sf_log("\n");return 0;
}
