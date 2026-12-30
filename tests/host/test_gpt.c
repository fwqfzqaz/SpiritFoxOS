/* GPT 分区层测试：CRC/GUID、正常解析、错误路径、分区视图隔离与工具一致性。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ext2_host.h"
#include "fs_driver.h"
#include "fat32.h"
#include "gpt.h"
#include "persist_volume.h"

#define DISK_SECTORS 12288u
#define PART_SECTORS 4096u
#define PART1_LBA 2048ull
#define PART2_LBA 6144ull
#define ENTRY_BYTES 128u
#define ENTRY_LBA 2u

static uint8_t media[DISK_SECTORS * 512u];
static unsigned checks;
#define CHECK(c) do{checks++;if(!(c)){fprintf(stderr,"GPT FAIL line %d\n",__LINE__);exit(1);}}while(0)

static void put32(uint8_t*p,uint32_t v){p[0]=(uint8_t)v;p[1]=(uint8_t)(v>>8);p[2]=(uint8_t)(v>>16);p[3]=(uint8_t)(v>>24);}
static uint32_t get32(const uint8_t*p){return(uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);}
static void put64(uint8_t*p,uint64_t v){put32(p,(uint32_t)v);put32(p+4,(uint32_t)(v>>32));}

static int media_read(void*context,uint64_t lba,uint8_t out[512]){
 (void)context;
 if(lba>=DISK_SECTORS)return SF_INVALID;
 memcpy(out,media+lba*512,512);return 0;
}
static int media_write(void*context,uint64_t lba,const uint8_t in[512]){
 (void)context;
 if(lba>=DISK_SECTORS)return SF_INVALID;
 memcpy(media+lba*512,in,512);return 0;
}
static SfFsDev whole(int readonly){
 SfFsDev dev;memset(&dev,0,sizeof(dev));
 dev.read=media_read;if(!readonly)dev.write=media_write;
 dev.sectors=DISK_SECTORS;dev.logical_bytes=512;return dev;
}
static void add_part(uint8_t*entries,unsigned slot,const uint8_t type[16],uint64_t first){
 uint8_t*e=entries+slot*ENTRY_BYTES;
 memcpy(e,type,16);
 for(unsigned i=0;i<16;i++)e[16+i]=(uint8_t)(0x41u+slot*16u+i);
 put64(e+32,first);put64(e+40,first+PART_SECTORS-1);
}
static void build_disk(unsigned entry_count){
 static uint8_t entries[32*ENTRY_BYTES];
 memset(media,0,sizeof(media));memset(entries,0,sizeof(entries));
 media[446+4]=0xEE;
 put32(media+446+8,1);
 put32(media+446+12,DISK_SECTORS-1);
 media[510]=0x55;media[511]=0xAA;
 uint8_t type[16];CHECK(!sf_gpt_guid(SF_GPT_GUID_BASIC_DATA,type));
 add_part(entries,0,type,PART1_LBA);
 add_part(entries,1,type,PART2_LBA);
 memcpy(media+ENTRY_LBA*512,entries,entry_count*ENTRY_BYTES);
 uint8_t h[92];memset(h,0,sizeof(h));
 memcpy(h,"EFI PART",8);
 put32(h+8,0x00010000);put32(h+12,92);
 put64(h+24,1);put64(h+32,DISK_SECTORS-1);
 put64(h+40,34);put64(h+48,DISK_SECTORS-34);
 memcpy(h+56,"SF-DISK-GPT-V1\0\0",16);
 put64(h+72,ENTRY_LBA);put32(h+80,entry_count);put32(h+84,ENTRY_BYTES);
 put32(h+88,sf_gpt_crc32(entries,entry_count*ENTRY_BYTES));
 put32(h+16,0);put32(h+16,sf_gpt_crc32(h,92));
 memcpy(media+512,h,92);
}
/* 修改分区条目后重算条目 CRC 与头 CRC。 */
static void seal(void){
 put32(media+512+88,sf_gpt_crc32(media+ENTRY_LBA*512,16*ENTRY_BYTES));
 uint8_t h[92];memcpy(h,media+512,92);
 put32(h+88,get32(media+512+88));
 put32(h+16,0);
 put32(media+512+16,sf_gpt_crc32(h,92));
}
static void fresh_pool(SfFsPool*pool,uint8_t*memory,size_t bytes){
 sf_fs_pool_init(pool,memory,bytes);
}
int main(void){
 /* 1. CRC 与 GUID：标准向量与各类非法文本。 */
 CHECK(sf_gpt_crc32("123456789",9)==0xCBF43926u);
 uint8_t basic[16];
 CHECK(!sf_gpt_guid(SF_GPT_GUID_BASIC_DATA,basic));
 static const uint8_t expect[16]={0xA2,0xA0,0xD0,0xEB,0xE5,0xB9,0x33,0x44,0x87,0xC0,0x68,0xB6,0xB7,0x26,0x99,0xC7};
 CHECK(!memcmp(basic,expect,16));
 CHECK(!sf_gpt_guid("EBD0A0A2B9E5443387C068B6B72699C7",basic)&&!memcmp(basic,expect,16));
 CHECK(sf_gpt_guid("EBD0A0A2-B9E5-4433-87C0-68B6B72699C",basic)==SF_INVALID);
 CHECK(sf_gpt_guid("zzzzzzzz-zzzz-zzzz-zzzz-zzzzzzzzzzzz",basic)==SF_INVALID);
 CHECK(sf_gpt_guid(0,basic)==SF_INVALID);

 /* 2. 正常 GPT：两个 FAT32 分区、磁盘 GUID、按类型查找。 */
 SfFsDev disk=whole(0);
 build_disk(16);
 SfGpt gpt;CHECK(!sf_gpt_parse(&disk,&gpt));
 CHECK(gpt.count==2&&gpt.logical_bytes==512);
 CHECK(!memcmp(gpt.disk_guid,"SF-DISK-GPT-V1",14));
 CHECK(gpt.parts[0].base==PART1_LBA&&gpt.parts[0].length==PART_SECTORS&&gpt.parts[0].index==0);
 CHECK(gpt.parts[1].base==PART2_LBA&&gpt.parts[1].length==PART_SECTORS&&gpt.parts[1].index==1);
 CHECK(!(gpt.parts[0].flags&SF_PART_FLAG_READ_ONLY));
 unsigned index=99;
 CHECK(!sf_gpt_find(&gpt,basic,0,&index)&&index==0);
 CHECK(!sf_gpt_find(&gpt,basic,1,&index)&&index==1);
 CHECK(sf_gpt_find(&gpt,basic,2,&index)==SF_NOT_FOUND);
 CHECK(sf_gpt_at(&gpt,1)==&gpt.parts[1]&&!sf_gpt_at(&gpt,5));

 /* 3. 无 GPT、坏 PMBR 签名、坏头 CRC、条目重叠与越界。 */
 memset(media,0,sizeof(media));
 CHECK(sf_gpt_parse(&disk,&gpt)==SF_NOT_FOUND);
 build_disk(16);media[510]=0;
 CHECK(sf_gpt_parse(&disk,&gpt)==SF_BAD_FORMAT);
 build_disk(16);media[512+56]^=0xFF;
 CHECK(sf_gpt_parse(&disk,&gpt)==SF_BAD_FORMAT);
 build_disk(16);
 put64(media+ENTRY_LBA*512+ENTRY_BYTES+32,PART1_LBA);seal();
 CHECK(sf_gpt_parse(&disk,&gpt)==SF_BAD_FORMAT);
 build_disk(16);
 put64(media+ENTRY_LBA*512+40,DISK_SECTORS-1);seal();
 CHECK(sf_gpt_parse(&disk,&gpt)==SF_BAD_FORMAT);
 build_disk(17);
 CHECK(sf_gpt_parse(&disk,&gpt)==SF_NO_SPACE);

 /* 4. 只读设备：分区标志带 READ_ONLY。 */
 build_disk(16);
 SfFsDev readonly=whole(1);
 CHECK(!sf_gpt_parse(&readonly,&gpt));
 CHECK(gpt.count==2&&(gpt.parts[0].flags&SF_PART_FLAG_READ_ONLY)&&(gpt.parts[1].flags&SF_PART_FLAG_READ_ONLY));

 /* 5. 分区视图：p1 上格式化并读写，越界访问被拒绝，p2 保持空白。 */
 build_disk(16);
 SfFsDev part;
 CHECK(sf_fs_dev_partition(&part,&disk,PART1_LBA,PART_SECTORS)==0);
 CHECK(part.base==PART1_LBA&&part.sectors==PART_SECTORS);
 CHECK(sf_fs_dev_partition(&part,&disk,DISK_SECTORS-100,200)==SF_INVALID);
 static uint8_t pool_memory[4096];SfFsPool pool;fresh_pool(&pool,pool_memory,sizeof(pool_memory));
 SfFsDev p1;CHECK(!sf_fs_dev_partition(&p1,&disk,PART1_LBA,PART_SECTORS));
 SfFsVolume volume;
 CHECK(!sf_fs_format(&volume,"fat32",&p1,&pool));
 CHECK(!sf_fs_create(&volume,"/etc",1));
 CHECK(!sf_fs_create(&volume,"/etc/hello.txt",0));
 static const char greeting[]="hello gpt partition\n";
 CHECK(sf_fs_write(&volume,"/etc/hello.txt",0,greeting,sizeof(greeting)-1)==(long)(sizeof(greeting)-1));
 CHECK(!sf_fs_flush(&volume));
 char text[64];memset(text,0,sizeof(text));
 CHECK(sf_fs_read(&volume,"/etc/hello.txt",0,text,sizeof(text))>0);
 CHECK(!memcmp(text,greeting,sizeof(greeting)-1));
 uint8_t sector[512];
 CHECK(sf_fs_dev_read(&p1,PART_SECTORS,sector)==SF_INVALID);
 CHECK(sf_fs_dev_write(&p1,PART_SECTORS,sector)==SF_INVALID);
 CHECK(!sf_fs_unmount(&volume));
 /* p1 之外的区域没有被驱动写入。 */
 CHECK(media[(PART1_LBA+PART_SECTORS)*512]==0&&media[PART2_LBA*512]==0);

 /* 6. 第二个分区独立格式化，p1 数据不受影响。 */
 SfFsDev p2;CHECK(!sf_fs_dev_partition(&p2,&disk,PART2_LBA,PART_SECTORS));
 fresh_pool(&pool,pool_memory,sizeof(pool_memory));
 CHECK(!sf_fs_format(&volume,"fat32",&p2,&pool));
 CHECK(!sf_fs_create(&volume,"/other.txt",0));
 CHECK(sf_fs_write(&volume,"/other.txt",0,"p2",2)==2);
 CHECK(!sf_fs_unmount(&volume));
 fresh_pool(&pool,pool_memory,sizeof(pool_memory));
 CHECK(!sf_fs_mount(&volume,"fat32",&p1,0,&pool,0));
 memset(text,0,sizeof(text));
 CHECK(sf_fs_read(&volume,"/etc/hello.txt",0,text,sizeof(text))>0);
 CHECK(!memcmp(text,greeting,sizeof(greeting)-1));
 CHECK(!sf_fs_unmount(&volume));

 /* 7. 工具一致性：mkdisk.py 生成镜像，驱动解析并挂载其分区。 */
 int status=system(GPT_MKDISK "--out build/test-gpt.img --layout fat32:2M,fat32:2M --file 1:/etc/readme.txt=README.md");
 CHECK(status==0);
 FILE*image=fopen("build/test-gpt.img","rb");CHECK(image);
 size_t bytes=fread(media,1,sizeof(media),image);fclose(image);
 CHECK(bytes==sizeof(media));
 SfGpt generated;CHECK(!sf_gpt_parse(&disk,&generated));
 CHECK(generated.count==2&&generated.parts[0].base==2048);
 CHECK(!memcmp(generated.parts[0].type,basic,16));
 SfFsDev tool_part;CHECK(!sf_fs_dev_partition(&tool_part,&disk,generated.parts[0].base,generated.parts[0].length));
 fresh_pool(&pool,pool_memory,sizeof(pool_memory));
 CHECK(!sf_fs_mount(&volume,0,&tool_part,0,&pool,0));
 char readme[16];memset(readme,0,sizeof(readme));
 CHECK(sf_fs_read(&volume,"/etc/readme.txt",0,readme,sizeof(readme))>0);
 CHECK(!sf_fs_unmount(&volume));

 /* 8. /persist 选择：GPT 上的 Linux 数据分区；缺分区拒绝；legacy 回退。 */
 uint64_t base=0,sectors=0;
 SfFsDev candidate;uint8_t sample[512];
 build_disk(16);
 CHECK(sf_persist_volume_bounds(&disk,1111,2222,&base,&sectors)==SF_NOT_FOUND);
 CHECK(sf_persist_volume_read_view(&candidate,&disk,1111,2222)==SF_NOT_FOUND&&!candidate.read);
 memset(media,0,sizeof(media));
 CHECK(!sf_persist_volume_bounds(&disk,1111,2222,&base,&sectors)&&base==1111&&sectors==2222);
 media[1111*512]=0x53;media[(1111+2222-1)*512]=0x46;
 CHECK(!sf_persist_volume_read_view(&candidate,&disk,1111,2222));
 CHECK(!candidate.write&&!candidate.flush&&disk.write==media_write);
 CHECK(!sf_fs_dev_read(&candidate,0,sample)&&sample[0]==0x53);
 CHECK(!sf_fs_dev_read(&candidate,2221,sample)&&sample[0]==0x46);
 CHECK(sf_fs_dev_read(&candidate,2222,sample)==SF_INVALID);
 CHECK(sf_fs_dev_read(&candidate,UINT64_MAX,sample)==SF_INVALID);
 CHECK(sf_fs_dev_write(&candidate,0,sample)==SF_READ_ONLY&&media[1111*512]==0x53);
 CHECK(sf_persist_volume_read_view(&candidate,&disk,DISK_SECTORS-1,2)==SF_INVALID&&!candidate.read);
 build_disk(16);media[512+16]^=0xFF;
 CHECK(sf_persist_volume_bounds(&disk,1111,2222,&base,&sectors)==SF_BAD_FORMAT);
 CHECK(sf_persist_volume_read_view(&candidate,&disk,1111,2222)==SF_BAD_FORMAT&&!candidate.read);
 status=system(GPT_MKDISK "--out build/test-gpt-ext2.img"
  " --layout fat32:2M,ext2:2M --file 2:/boot/current=README.md");
 CHECK(status==0);
 image=fopen("build/test-gpt-ext2.img","rb");CHECK(image);
 CHECK(fread(media,1,sizeof(media),image)==sizeof(media));fclose(image);
 SfGpt mixed;CHECK(!sf_gpt_parse(&disk,&mixed)&&mixed.count==2);
 CHECK(!sf_persist_volume_bounds(&disk,1111,2222,&base,&sectors));
 CHECK(base==mixed.parts[1].base&&sectors==mixed.parts[1].length);
 CHECK(!sf_persist_volume_read_view(&candidate,&disk,1111,2222));
 CHECK(candidate.base==base&&candidate.sectors==sectors&&!candidate.write&&!candidate.flush);
 CHECK(!sf_fs_dev_read(&candidate,2,sample)&&sample[56]==0x53&&sample[57]==0xef);
 CHECK(sf_fs_dev_read(&candidate,sectors,sample)==SF_INVALID);
 SfFsDev persist_part;CHECK(!sf_fs_dev_partition(&persist_part,&disk,base,sectors));
 fresh_pool(&pool,pool_memory,sizeof(pool_memory));
 CHECK(!sf_fs_mount(&volume,0,&persist_part,0,&pool,0));
 char marker_text[16];memset(marker_text,0,sizeof(marker_text));
 CHECK(sf_fs_read(&volume,"/boot/current",0,marker_text,sizeof(marker_text))>0);
 /* 与打包源文件逐字对齐：README 的内容随文档重构变化，不再假定以 '#' 开头。 */
 FILE*marker_src=fopen("README.md","rb");CHECK(marker_src);
 int marker_first=fgetc(marker_src);fclose(marker_src);
 CHECK(marker_text[0]==marker_first);
 CHECK(!sf_fs_unmount(&volume));
 printf("gpt: %u checks passed\n",checks);
 return 0;
}
