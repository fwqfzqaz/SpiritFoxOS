/* S1 工作负载的文件管理器应用：枚举被授予的目录并输出稳定清单。 */
#include "libsf.h"
#include "arguments.h"
#include "sf_file.h"
#define FILES_MAX 128u

long sf_main(const SfBootArgs*a,size_t bytes){
 if(sf_boot_arguments_validate(a,bytes))return 1;
 if(a->argc)return 2;
 SfFileClient c;if(sf_file_client_init(&c,a->manager,a->service,3000))return 3;
 int64_t root=sf_file_root(&c);if(root<0)return 4;
 SfFileStat info;if(sf_file_stat(&c,root,&info)||info.type!=SF_TYPE_DIRECTORY)return 5;
 char entry[96];unsigned total=0;int64_t e;
 while(total<FILES_MAX&&(e=sf_file_enumerate_at(&c,root,total,entry,sizeof(entry)))>0){
  int64_t child=sf_file_openat(&c,root,entry,SF_OPEN_READ);
  if(child>0&&!sf_file_stat(&c,child,&info)){
   sf_log("FILES: ");sf_log(entry);sf_log(" type=");sf_number(info.type);
   sf_log(" size=");sf_number(info.size);sf_log("\n");
  }
  if(child>0&&sf_file_close(&c,child))return 6;
  total++;
 }
 sf_log("FILES: total=");sf_number(total);sf_log("\n");
 if(c.error)return 7;
 return 0;
}
