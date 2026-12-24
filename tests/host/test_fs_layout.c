/* 整盘卷布局选择测试：GPT 双分区（FAT32 系统卷 + ext2 持久卷）、单分区回退、
 * legacy 固定偏移与损坏 GPT。用 mkdisk.py 生成真实镜像，选择结果直接交给
 * sf_fs_dev_partition + sf_fs_mount，验证两个分区可以独立挂载；持久卷写入后
 * 抽出分区镜像再经 e2fsck -fn 校验（无 e2fsprogs 时跳过）。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fs_layout.h"
#include "gpt.h"
#include "fs_driver.h"

#define DISK_BYTES (16u*1024u*1024u)
#define SECTORS (DISK_BYTES/512u)
static uint8_t disk[DISK_BYTES];
static uint8_t pool_mem[4][512];
static SfFsPool pools[4];
static unsigned checks,pool_next;
#define CHECK(c) do{checks++;if(!(c)){fprintf(stderr,"LAYOUT FAIL line %d\n",__LINE__);exit(1);}}while(0)

static int dev_read(void*c,uint64_t lba,uint8_t out[512]){
 (void)c;if(lba>=SECTORS)return SF_INVALID;memcpy(out,disk+lba*512,512);return 0;
}
static int dev_write(void*c,uint64_t lba,const uint8_t in[512]){
 (void)c;if(lba>=SECTORS)return SF_INVALID;memcpy(disk+lba*512,in,512);return 0;
}
static int dev_flush(void*c){(void)c;return 0;}
static SfFsDev device(uint64_t sectors){
 SfFsDev d;memset(&d,0,sizeof(d));
 d.read=dev_read;d.write=dev_write;d.flush=dev_flush;d.sectors=sectors;
 return d;
}
static SfFsPool*new_pool(void){
 SfFsPool*p=&pools[pool_next];
 sf_fs_pool_init(p,pool_mem[pool_next],sizeof(pool_mem[0]));
 pool_next++;
 return p;
}
static size_t load(const char*path){
 FILE*f=fopen(path,"rb");CHECK(f);
 memset(disk,0,sizeof(disk));
 size_t got=fread(disk,1,sizeof(disk),f);fclose(f);
 CHECK(got>0);
 return got;
}
static int build(const char*layout,const char*out,int with_file){
 char cmd[512];
 snprintf(cmd,sizeof(cmd),
  "python3 tools/package/mkdisk.py --out %s --layout %s%s",
  out,layout,
  with_file?" --file 2:/etc/hello.txt=build/test-fs-layout-a.txt":"");
 return system(cmd);
}

int main(void){
 FILE*f=fopen("build/test-fs-layout-a.txt","wb");CHECK(f);
 CHECK(fwrite("layout",1,6,f)==6);fclose(f);

 /* 1. 双分区 GPT：第一个基本数据分区是系统卷，第二个是 ext2 持久卷。 */
 CHECK(build("fat32:2M,ext2:2M","build/test-fs-layout.img",1)==0);
 size_t bytes=load("build/test-fs-layout.img");
 SfFsDev dev=device(bytes/512u);
 SfVolumeLayout lay;
 CHECK(!sf_layout_select(&dev,&lay));
 CHECK(lay.using_gpt==1);
 CHECK(lay.system_sectors>0&&lay.persist_sectors>0);
 CHECK(lay.system_base+lay.system_sectors<=lay.persist_base);
 CHECK(lay.flags&SF_LAYOUT_PERSIST_EXT2);

 /* 2. 两个分区分别挂载：系统卷 FAT32，持久卷 ext2。 */
 SfFsDev sysdev;
 CHECK(!sf_fs_dev_partition(&sysdev,&dev,lay.system_base,lay.system_sectors));
 SfFsVolume volume;unsigned format=0;
 CHECK(!sf_fs_mount(&volume,0,&sysdev,0,new_pool(),&format)&&format==SF_FS_FORMAT_FAT32);
 SfFsStatFs fs;
 CHECK(!sf_fs_statfs(&volume,&fs)&&fs.block_bytes);
 CHECK(!sf_fs_unmount(&volume));
 SfFsDev persist;
 CHECK(!sf_fs_dev_partition(&persist,&dev,lay.persist_base,lay.persist_sectors));
 CHECK(!sf_fs_mount(&volume,0,&persist,0,new_pool(),&format)&&format==SF_FS_FORMAT_EXT2&&volume.writable);
 SfFsAttr attr;char text[16];
 CHECK(!sf_fs_getattr(&volume,"/etc/hello.txt",&attr)&&attr.size==6);
 CHECK(sf_fs_read(&volume,"/etc/hello.txt",0,text,6)==6&&!memcmp(text,"layout",6));
 CHECK(!sf_fs_create(&volume,"/persist.txt",0));
 CHECK(sf_fs_write(&volume,"/persist.txt",0,"saved",5)==5);
 CHECK(!sf_fs_unmount(&volume));
 /* 重新挂载确认 ext2 分区自带持久性。 */
 CHECK(!sf_fs_mount(&volume,0,&persist,0,new_pool(),0));
 CHECK(sf_fs_read(&volume,"/persist.txt",0,text,5)==5&&!memcmp(text,"saved",5));
 CHECK(!sf_fs_unmount(&volume));

 /* 3. 抽持久分区做一次 e2fsck（无 e2fsprogs 时跳过）。 */
 FILE*pf=fopen("build/test-fs-layout-persist.img","wb");CHECK(pf);
 CHECK(fwrite(disk+lay.persist_base*512,1,lay.persist_sectors*512,pf)==lay.persist_sectors*512);
 fclose(pf);
 if(system("command -v e2fsck >/dev/null 2>&1")==0){
  CHECK(system("e2fsck -fn build/test-fs-layout-persist.img >/dev/null 2>&1")==0);
 }else printf("layout: e2fsck not installed, skipping consistency check\n");

 /* 4. 损坏 GPT 头必须明确失败，而不是回退到 legacy。 */
 uint8_t saved[8];memcpy(saved,disk+512,8);memset(disk+512,0,8);
 CHECK(sf_layout_select(&dev,&lay)==SF_BAD_FORMAT);
 memcpy(disk+512,saved,8);

 /* 5. 单分区 GPT：持久卷回退到 legacy 偏移且不带 ext2 标记。 */
 CHECK(build("fat32:2M","build/test-fs-layout-one.img",0)==0);
 bytes=load("build/test-fs-layout-one.img");
 dev=device(bytes/512u);
 CHECK(!sf_layout_select(&dev,&lay));
 CHECK(lay.using_gpt==1&&lay.system_sectors>0);
 CHECK(!(lay.flags&SF_LAYOUT_PERSIST_EXT2));
 CHECK(lay.persist_base==SF_FS_PERSIST_LBA&&lay.persist_sectors==SF_FS_VOLUME_SECTORS);

 /* 6. 没有 GPT（保护分区缺失）时保持 legacy 固定布局。 */
 memset(disk,0,sizeof(disk));
 dev=device(SECTORS);
 CHECK(!sf_layout_select(&dev,&lay));
 CHECK(!lay.using_gpt&&!(lay.flags&SF_LAYOUT_PERSIST_EXT2));
 CHECK(lay.system_base==0&&lay.system_sectors==SF_FS_VOLUME_SECTORS);
 CHECK(lay.persist_base==SF_FS_PERSIST_LBA&&lay.persist_sectors==SF_FS_VOLUME_SECTORS);
 printf("fs layout checks=%u\n",checks);
 return 0;
}
