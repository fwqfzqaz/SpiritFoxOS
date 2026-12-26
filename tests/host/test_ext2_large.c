#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
/* ext2 F2 容量验收：100 GiB 卷、100k 文件、跨多块组与超大稀疏偏移。
 *
 * 镜像由 mkext2.py 直接写稀疏文件，设备回调按块 seek 读写，不把 100 GiB
 * 读入内存。断言 statfs 容量/对象数、目录随机枚举、100k 文件查找、99 GiB
 * 偏移写入与读回，最后用 e2fsck -fn 校验写后镜像。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include "ext2.h"
#include "fs_driver.h"

#define SIZE_MIB 102400ull
#define SECTORS (SIZE_MIB*1024ull*1024ull/512ull)
#define FAR_OFFSET (99ull*1024ull*1024ull*1024ull+12345ull)
static FILE*image;
static uint8_t pool_memory[256];
static unsigned checks;
static uint64_t wall=1700000000ull;

#define CHECK(c) do{checks++;if(!(c)){fprintf(stderr,"EXT2 LARGE FAIL line %d\n",__LINE__);exit(1);}}while(0)
static int run(const char*cmd){int status=system(cmd);return status>=0?WEXITSTATUS(status):-1;}
#ifdef _WIN32
static int seek64(FILE*f,long long off){return _fseeki64(f,off,SEEK_SET);}
#else
static int seek64(FILE*f,long long off){return fseeko(f,(off_t)off,SEEK_SET);}
#endif
static int dev_read(void*c,uint64_t lba,uint8_t out[512]){
 (void)c;if(lba>=SECTORS)return SF_INVALID;
 if(seek64(image,(long long)(lba*512)))return SF_INVALID;
 return fread(out,1,512,image)==512?0:SF_INVALID;
}
static int dev_write(void*c,uint64_t lba,const uint8_t in[512]){
 (void)c;if(lba>=SECTORS)return SF_INVALID;
 if(seek64(image,(long long)(lba*512)))return SF_INVALID;
 return fwrite(in,1,512,image)==512?0:SF_INVALID;
}
static int dev_flush(void*c){(void)c;return fflush(image)?SF_INVALID:0;}
static uint64_t test_now(void*c){(void)c;return wall;}
static SfFsDev device(void){
 SfFsDev dev;memset(&dev,0,sizeof(dev));
 dev.read=dev_read;dev.write=dev_write;dev.flush=dev_flush;dev.sectors=SECTORS;dev.now=test_now;
 return dev;
}
int main(void){
#ifdef _WIN32
 /* Windows 宿主没有可移植的稀疏文件 API；100 GiB 夹具会触发整卷零填充。
  * 容量验收由 Linux 宿主与 QEMU/真机证据承担。 */
 printf("ext2 large: skipped on Windows host (sparse 100 GiB fixture)\n");
 return 0;
#endif
 remove("build/test-ext2-large.img");
 int status=system("python3 tools/package/mkext2.py --out build/test-ext2-large.img --size-mib 102400"
  " --inodes 131072 --empty-files 100000 --empty-dir /data");
 CHECK(status==0);
 image=fopen("build/test-ext2-large.img","r+b");CHECK(image);
 SfFsPool pool;sf_fs_pool_init(&pool,pool_memory,sizeof(pool_memory));
 SfFsDev dev=device();SfFsVolume v;
 CHECK(!sf_fs_mount(&v,0,&dev,0,&pool,0)&&v.writable);
 CHECK(v.bytes==SIZE_MIB*1024ull*1024ull);
 SfFsStatFs fs;
 CHECK(!sf_fs_statfs(&v,&fs));
 CHECK(fs.block_bytes==4096u);
 CHECK(fs.total_bytes==SIZE_MIB*1024ull*1024ull);
 CHECK(fs.total_objects>=100000&&fs.free_objects>0);
 CHECK(fs.free_bytes>0&&fs.free_bytes<fs.total_bytes);
 SfFsAttr attr;
 CHECK(!sf_fs_getattr(&v,"/data",&attr)&&attr.kind==SF_FS_KIND_DIR&&attr.links==2);
 char name[SF_FS_NAME_MAX+1];unsigned kind=0;
 CHECK(!sf_fs_readdir(&v,"/data",0,name,sizeof(name),&kind)&&!strcmp(name,"f00000000")&&kind==SF_FS_KIND_FILE);
 CHECK(!sf_fs_readdir(&v,"/data",99999,name,sizeof(name),&kind)&&!strcmp(name,"f00099999"));
 CHECK(sf_fs_readdir(&v,"/data",100000,name,sizeof(name),&kind)==SF_NOT_FOUND);
 CHECK(!sf_fs_stat(&v,"/data/f00099999",(SfFsStat[]){0}));
 CHECK(!sf_fs_create(&v,"/data/huge.bin",0));
 SfFsStatFs before;CHECK(!sf_fs_statfs(&v,&before));
 CHECK(sf_fs_write(&v,"/data/huge.bin",FAR_OFFSET,"L",1)==1);
 SfFsStat st;CHECK(!sf_fs_stat(&v,"/data/huge.bin",&st)&&st.bytes==FAR_OFFSET+1);
 char one=0;CHECK(sf_fs_read(&v,"/data/huge.bin",FAR_OFFSET,&one,1)==1&&one=='L');
 char zero[8];CHECK(sf_fs_read(&v,"/data/huge.bin",FAR_OFFSET-4096,zero,sizeof(zero))==(long)sizeof(zero));
 for(unsigned i=0;i<sizeof(zero);i++)CHECK(zero[i]==0);
 SfFsStatFs after;CHECK(!sf_fs_statfs(&v,&after));
 CHECK(after.free_bytes<before.free_bytes);
 CHECK(before.free_bytes-after.free_bytes<=8u*4096u);
 CHECK(!sf_fs_fsync(&v,"/data/huge.bin"));
 CHECK(!sf_fs_unmount(&v));
 CHECK(!fclose(image));
 if(system("command -v e2fsck >/dev/null 2>&1")==0){
  CHECK(run("e2fsck -fn build/test-ext2-large.img >/dev/null 2>&1")==0);
 }else printf("ext2 large: e2fsck not installed, skipping consistency check\n");
 remove("build/test-ext2-large.img");
 printf("ext2 large checks=%u\n",checks);
 return 0;
}
