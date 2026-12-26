/* /persist 从固定文件迁移到 ext2 数据卷的宿主验证。
 *
 * 直接挂载 ext2 卷，用与 persistence.c 相同的 SfFatStore 固定文件存储提交
 * /boot/current 与 /notes/user，验证代次、读回、截断、重挂载持久化与写后
 * e2fsck；卷格式不影响持久化状态机。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fs_driver.h"
#include "fat_store.h"

#define SECTORS 32768u /* 16 MiB */
static uint8_t store[SECTORS*512u];
static uint8_t pool_memory[256];
static unsigned checks;
#define CHECK(x) do{checks++;if(!(x)){printf("PERSIST EXT2 FAIL line %d: %s\n",__LINE__,#x);return 1;}}while(0)
static int dev_read(void*c,uint64_t lba,uint8_t out[512]){
 (void)c;if(lba>=SECTORS)return SF_INVALID;memcpy(out,store+lba*512,512);return 0;
}
static int dev_write(void*c,uint64_t lba,const uint8_t in[512]){
 (void)c;if(lba>=SECTORS)return SF_INVALID;memcpy(store+lba*512,in,512);return 0;
}
static int dev_flush(void*c){(void)c;return 0;}
static SfFsDev device(void){SfFsDev d={dev_read,dev_write,dev_flush,0,SECTORS,0,512,0};return d;}
static int dump(void){
 FILE*f=fopen("build/test-persist-ext2.img","wb");if(!f)return 1;
 if(fwrite(store,1,sizeof(store),f)!=sizeof(store)){fclose(f);return 1;}
 return fclose(f);
}
int main(void){
 int status=system("python3 tools/package/mkext2.py --out build/test-persist-ext2.img --size-mib 16 --dir /seed");
 CHECK(status==0);
 FILE*image=fopen("build/test-persist-ext2.img","rb");CHECK(image);
 CHECK(fread(store,1,sizeof(store),image)==sizeof(store));fclose(image);
 SfFsPool pool;sf_fs_pool_init(&pool,pool_memory,sizeof(pool_memory));
 SfFsDev dev=device();SfFsVolume volume;
 CHECK(!sf_fs_mount(&volume,0,&dev,0,&pool,0)&&volume.writable);
 SfFatStore fats;memset(&fats,0,sizeof(fats));
 CHECK(!sf_fat_store_mount(&fats,&volume)&&fats.ready&&fats.generation==1);
 static const uint8_t state[]={'a'};static const uint8_t note[]="hello ext2 persist";
 const char*paths[]={"/boot/current","/notes/user"};
 const void*data[]={state,note};uint32_t lengths[]={1,(uint32_t)(sizeof(note)-1)};
 CHECK(!sf_fat_store_commit(&fats,paths,data,lengths,2)&&fats.generation==2);
 uint8_t out[64];long n=sf_fat_store_get(&fats,"/notes/user",out,sizeof(out));
 CHECK(n==(long)(sizeof(note)-1)&&!memcmp(out,note,n));
 CHECK(sf_fat_store_get(&fats,"/boot/current",out,sizeof(out))==1&&out[0]=='a');
 CHECK(sf_fat_store_get(&fats,"/missing",out,sizeof(out))==SF_NOT_FOUND);
 CHECK(!sf_fat_store_resize(&fats,"/notes/user",5));
 n=sf_fat_store_get(&fats,"/notes/user",out,sizeof(out));
 CHECK(n==5&&!memcmp(out,"hello",5)&&fats.ready&&fats.generation==3);
 CHECK(!sf_fs_flush(&volume));
 CHECK(!sf_fs_unmount(&volume));
 CHECK(!dump());
 if(system("command -v e2fsck >/dev/null 2>&1")==0){
  CHECK(system("e2fsck -fn build/test-persist-ext2.img >/dev/null 2>&1")==0);
 }else printf("persist ext2: e2fsck not installed, skipping consistency check\n");
 /* 重挂载验证代次、数据与下一次提交。 */
 sf_fs_pool_init(&pool,pool_memory,sizeof(pool_memory));
 dev=device();memset(&fats,0,sizeof(fats));
 CHECK(!sf_fs_mount(&volume,0,&dev,0,&pool,0)&&volume.writable);
 CHECK(!sf_fat_store_mount(&fats,&volume)&&fats.ready&&fats.generation==3);
 n=sf_fat_store_get(&fats,"/notes/user",out,sizeof(out));
 CHECK(n==5&&!memcmp(out,"hello",5));
 CHECK(sf_fat_store_get(&fats,"/boot/current",out,sizeof(out))==1&&out[0]=='a');
 static const uint8_t updated[]={'b'};
 const char*path2[]={"/boot/current"};const void*data2[]={updated};uint32_t lengths2[]={1};
 CHECK(!sf_fat_store_commit(&fats,path2,data2,lengths2,1)&&fats.generation==4);
 CHECK(!sf_fs_unmount(&volume));
 printf("persist ext2 checks=%u\n",checks);
 return 0;
}
