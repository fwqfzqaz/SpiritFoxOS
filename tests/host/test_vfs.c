/* VFS v2 框架测试：状态池、驱动注册表、挂载表与路径/偏移上限。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fs_driver.h"
#include "fs_mount.h"
#include "fat32.h"

#define SECTORS 16384u /* 8 MiB 卷，与宿主 FAT32 回归档位一致 */
static uint8_t media_a[SECTORS*512u],media_b[SECTORS*512u];
static unsigned checks;

#define CHECK(c) do{checks++;if(!(c)){fprintf(stderr,"VFS FAIL line %d\n",__LINE__);exit(1);}}while(0)

static int media_read(void*context,uint64_t lba,uint8_t out[512]){
 uint8_t*media=context;
 if(lba>=SECTORS)return SF_INVALID;
 memcpy(out,media+lba*512,512);
 return 0;
}
static int media_write(void*context,uint64_t lba,const uint8_t in[512]){
 uint8_t*media=context;
 if(lba>=SECTORS)return SF_INVALID;
 memcpy(media+lba*512,in,512);
 return 0;
}
static SfFsDev device(uint8_t*media){
 SfFsDev dev;memset(&dev,0,sizeof(dev));
 dev.read=media_read;dev.write=media_write;dev.context=media;dev.sectors=SECTORS;
 return dev;
}
/* 每个卷一份独立池，验证 state_size 分配与卸载归还。 */
static uint8_t pool_memory[16][512];
static SfFsPool pools[16];
static unsigned pool_next;
static SfFsPool*new_pool(void){
 SfFsPool*pool=&pools[pool_next];
 sf_fs_pool_init(pool,pool_memory[pool_next],sizeof(pool_memory[0]));
 pool_next++;
 return pool;
}

/* ---------- 驱动注册表占位驱动 ---------- */
static int stub_probe(SfFsDev*dev){(void)dev;return SF_BAD_FORMAT;}
static int stub_mount(SfFsVolume*v,SfFsDev*dev,const SfFsMountOptions*o){(void)v;(void)dev;(void)o;return 0;}
static long stub_read(SfFsVolume*v,const char*p,uint64_t o,void*b,size_t n){(void)v;(void)p;(void)o;(void)b;(void)n;return 0;}
static long stub_write(SfFsVolume*v,const char*p,uint64_t o,const void*b,size_t n){(void)v;(void)p;(void)o;(void)b;(void)n;return 0;}

int main(void){
 /* 1. 状态池：对齐、切分、合并与错误路径。 */
 SfFsPool pool;
 static uint8_t arena[1024];
 sf_fs_pool_init(&pool,arena,sizeof(arena));
 CHECK(pool.head&&pool.memory&&pool.bytes>=sizeof(arena)-16);
 size_t capacity=sf_fs_pool_free_bytes(&pool);
 CHECK(capacity>0&&capacity<=sizeof(arena));
 uint8_t*a=sf_fs_pool_alloc(&pool,64);
 CHECK(a&&sf_fs_pool_free_bytes(&pool)<capacity);
 uint8_t*b=sf_fs_pool_alloc(&pool,128);
 CHECK(b&&b!=a&&sf_fs_pool_free_bytes(&pool)<capacity);
 CHECK(!sf_fs_pool_alloc(&pool,1u<<20));
 int foreign=0;
 CHECK(sf_fs_pool_free(&pool,&foreign)==SF_INVALID);
 CHECK(!sf_fs_pool_free(&pool,b)&&!sf_fs_pool_free(&pool,a));
 CHECK(sf_fs_pool_free_bytes(&pool)==capacity);
 CHECK(sf_fs_pool_free(&pool,a)==SF_INVALID); /* 二次释放被拒绝 */
 SfFsPool empty;sf_fs_pool_init(&empty,0,0);
 CHECK(!empty.head&&!sf_fs_pool_alloc(&empty,8));

 /* 2. 注册表：按名称查找、重复注册幂等、内置 FAT32 可用。 */
 CHECK(sf_fs_driver_count()>=1);
 const SfFsOps*fat=sf_fs_driver_find("fat32");
 CHECK(fat&&fat->id==SF_FS_FORMAT_FAT32&&fat->state_size==36&&fat->caps==0);
 /* 内置驱动：FAT32 与 ext2 都支持写，ext2 额外声明 POSIX 元数据。 */
 const SfFsOps*ext2=sf_fs_driver_find("ext2");
 CHECK(ext2&&ext2->id==SF_FS_FORMAT_EXT2&&(ext2->caps&SF_FS_CAP_POSIX_MODE));
 CHECK(!sf_fs_driver_find(0)&&!sf_fs_driver_find(""));
 SfFsOps duplicate=*fat;
 CHECK(!sf_fs_driver_register(&duplicate)&&sf_fs_driver_count()>=1);

 /* 3. FAT32 通过池挂载，并暴露 state_size 与 statfs。 */
 SfFsVolume volume;SfFsDev dev=device(media_a);SfFsPool*volume_pool=new_pool();
 CHECK(!sf_fs_format(&volume,"fat32",&dev,volume_pool));
 CHECK(volume.mounted&&volume.writable&&volume.state&&volume.state_bytes==36&&volume.pool==volume_pool);
 SfFsStatFs statfs;
 CHECK(!sf_fs_statfs(&volume,&statfs));
 CHECK(statfs.total_bytes>0&&statfs.block_bytes==512&&statfs.free_bytes>0);
 CHECK(statfs.total_objects==0&&statfs.flags==0);
 /* 64 位宽度：偏移、长度与 inode 计数不因格式而降级。 */
 CHECK(sizeof(((SfFsAttr*)0)->size)==8&&sizeof(((SfFsStat*)0)->bytes)==8);
 CHECK(sizeof(((SfFsStatFs*)0)->total_bytes)==8&&sizeof(((SfFsStatFs*)0)->free_bytes)==8);

 /* 4. 路径上限：4095 字节被接受（解析为不存在），4096 字节被拒绝。 */
 char path[SF_FS_PATH_MAX+2];
 size_t at=0;
 /* 4095 字节、每段 1 字节组件，且不以 '/' 结尾。 */
 for(unsigned i=0;i<2046;i++){path[at++]='/';path[at++]='x';}
 path[at++]='/';path[at++]='x';path[at++]='x';
 path[at]=0;
 CHECK(strlen(path)==SF_FS_PATH_MAX-1);
 CHECK(sf_fs_stat(&volume,path,&(SfFsStat){0})==SF_NOT_FOUND);
 path[at++]='x';path[at]=0;
 CHECK(strlen(path)==SF_FS_PATH_MAX);
 CHECK(sf_fs_stat(&volume,path,&(SfFsStat){0})==SF_INVALID);
 /* 单个组件 255 字节可以落到磁盘。 */
 char name[SF_FS_NAME_MAX+1];
 for(unsigned i=0;i<SF_FS_NAME_MAX;i++)name[i]=(char)('A'+i%26);
 name[SF_FS_NAME_MAX]=0;
 char leaf[SF_FS_PATH_MAX];
 snprintf(leaf,sizeof(leaf),"/%s",name);
 CHECK(!sf_fs_create(&volume,leaf,0));
 CHECK(sf_fs_write(&volume,leaf,0,"v2",2)==2);
 SfFsAttr attr;
 CHECK(!sf_fs_getattr(&volume,leaf,&attr)&&attr.size==2&&attr.kind==SF_FS_KIND_FILE);
 char seen[SF_FS_NAME_MAX+1];unsigned kind=0;int found=0;
 for(uint64_t i=0;i<4;i++){
  int r=sf_fs_readdir(&volume,"/",i,seen,sizeof(seen),&kind);
  if(r==SF_NOT_FOUND)break;
  CHECK(!r);
  if(!strcmp(seen,name)){CHECK(kind==SF_FS_KIND_FILE);found=1;}
 }
 CHECK(found);
 /* FAT32 事实限制：文件超过 4 GiB-1 必须失败，而不是静默截断。 */
 CHECK(sf_fs_write(&volume,leaf,0xFFFFFFFFull,"z",1)==SF_NO_SPACE);
 CHECK(sf_fs_rename(&volume,leaf,"/other",SF_FS_RENAME_EXCHANGE)==SF_INVALID);
 CHECK(!sf_fs_unlink(&volume,leaf));

 /* 5. 挂载表：两个卷、最长前缀与跨挂载 EXDEV。 */
 SfMountTable table;
 sf_mount_table_init(&table);
 SfFsDev dev_a=device(media_a),dev_b=device(media_b);
 SfFsPool*pool_a=new_pool(),*pool_b=new_pool();
 size_t capacity_b=sf_fs_pool_free_bytes(pool_b);
 SfFsMountOptions writable={1,0};
 /* 第二个卷先单独格式化，再交给挂载表。 */
 SfFsVolume seed;SfFsDev seed_dev=device(media_b);
 CHECK(!sf_fs_format(&seed,"fat32",&seed_dev,new_pool()));
 CHECK(!sf_fs_unmount(&seed));
 CHECK(!sf_mount_attach(&table,"/a","fat32",&dev_a,&writable,pool_a,0));
 CHECK(!sf_mount_attach(&table,"/a/b","fat32",&dev_b,&writable,pool_b,0));
 CHECK(table.count==2&&table.mounts[0].mount_id!=table.mounts[1].mount_id);
 CHECK(!sf_mount_create(&table,"/a/one.txt",0));
 CHECK(!sf_mount_create(&table,"/a/b/two.txt",0));
 CHECK(sf_mount_write(&table,"/a/b/two.txt",0,"deep",4)==4);
 char out[8]={0};
 CHECK(sf_mount_read(&table,"/a/b/two.txt",0,out,4)==4&&!memcmp(out,"deep",4));
 CHECK(sf_mount_stat(&table,"/a/one.txt",&(SfFsStat){0})==0);
 CHECK(sf_mount_stat(&table,"/missing",&(SfFsStat){0})==SF_NOT_FOUND);
 const SfMount*resolved=0;char relative[SF_FS_PATH_MAX];
 CHECK(!sf_mount_resolve(&table,"/a/b/two.txt",&resolved,relative,sizeof(relative)));
 CHECK(resolved==&table.mounts[1]&&!strcmp(relative,"/two.txt"));
 CHECK(!sf_mount_resolve(&table,"/a",&resolved,relative,sizeof(relative)));
 CHECK(resolved==&table.mounts[0]&&!strcmp(relative,"/"));
 /* 路径必须先命中挂载点，前缀相同但边界不同不算命中。 */
 CHECK(sf_mount_resolve(&table,"/ab/x",&resolved,relative,sizeof(relative))==SF_NOT_FOUND);
 /* 跨挂载 rename 返回 EXDEV；卷内 rename 正常。 */
 CHECK(sf_mount_rename(&table,"/a/one.txt","/a/b/one.txt",0)==SF_EXDEV);
 CHECK(!sf_mount_rename(&table,"/a/one.txt","/a/renamed.txt",0));
 CHECK(sf_mount_stat(&table,"/a/one.txt",&(SfFsStat){0})==SF_NOT_FOUND);
 CHECK(!sf_mount_stat(&table,"/a/renamed.txt",&(SfFsStat){0}));
 CHECK(!sf_mount_fsync(&table,"/a/renamed.txt"));
 /* 卸载归还池内存，挂载表紧凑化。 */
 size_t before=sf_fs_pool_free_bytes(pool_b);
 CHECK(!sf_mount_detach(&table,"/a/b")&&table.count==1);
 CHECK(sf_fs_pool_free_bytes(pool_b)>before);
 CHECK(sf_mount_detach(&table,"/a/b")==SF_NOT_FOUND);
 CHECK(!sf_mount_detach(&table,"/a")&&table.count==0);
 CHECK(sf_fs_pool_free_bytes(pool_b)==capacity_b); /* 卸载后状态全部归还 */
 /* 挂载表容量。 */
 for(unsigned i=0;i<SF_FS_MOUNT_MAX;i++){
  char point[32];snprintf(point,sizeof(point),"/m%u",i);
  CHECK(!sf_mount_attach(&table,point,"fat32",&dev_a,&writable,new_pool(),0));
 }
 char overflow[32];snprintf(overflow,sizeof(overflow),"/m%u",SF_FS_MOUNT_MAX);
 CHECK(sf_mount_attach(&table,overflow,"fat32",&dev_a,&writable,new_pool(),0)==SF_NO_SPACE);
 CHECK(!sf_mount_detach(&table,"/m0"));
 /* 未格式化介质按名称挂载必须报 BAD_FORMAT，而不是假成功。 */
 SfFsVolume blank;SfFsDev zeroed=device(media_b);
 memset(media_b,0,sizeof(media_b));
 CHECK(sf_fs_mount(&blank,"fat32",&zeroed,&writable,new_pool(),0)==SF_BAD_FORMAT);

 /* 6. 注册表容量：64 个驱动，超出报 SF_NO_SPACE。 */
 static char names[SF_FS_DRIVER_MAX][8];
 static SfFsOps ops[SF_FS_DRIVER_MAX];
 while(sf_fs_driver_count()<SF_FS_DRIVER_MAX){
  unsigned i=sf_fs_driver_count();
  snprintf(names[i],sizeof(names[i]),"t%u",i);
  ops[i]=(SfFsOps){0};
  ops[i].name=names[i];ops[i].id=100u+i;ops[i].probe=stub_probe;
  ops[i].mount=stub_mount;ops[i].read=stub_read;ops[i].write=stub_write;
  CHECK(!sf_fs_driver_register(&ops[i]));
 }
 SfFsOps extra={0};
 extra.name="overflow";extra.probe=stub_probe;extra.mount=stub_mount;
 extra.read=stub_read;extra.write=stub_write;
 CHECK(sf_fs_driver_register(&extra)==SF_NO_SPACE);
 CHECK(sf_fs_driver_count()==SF_FS_DRIVER_MAX);
 CHECK(sf_fs_driver_at(SF_FS_DRIVER_MAX)==0&&sf_fs_driver_at(0)!=0);

 printf("vfs checks=%d\n",checks);
 return 0;
}
