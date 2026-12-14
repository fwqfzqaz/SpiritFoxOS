/* SFRWFS2 迁移原型：v1 → v2 卷到卷离线拷贝（spec D8）。
 *
 * 流程：在内存介质上构造 v1 卷并落盘 → 快照源卷 → 只读遍历生成清单
 * （路径/类型/权限/uid/gid/大小/逐文件 SHA-256）→ 在另一个 v2 卷上重放
 * 同一棵树 → 生成 v2 清单并逐项比对 → 对目标卷跑 fsck → 再次确认源卷
 * 字节未变。随后演练失败回滚：目标设备在首次写时返回错误，丢弃目标卷后
 * 源卷仍可挂载且清单一致。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sfrw.h"
#include "sfrw2.h"
#include "package.h"

#define CHECK(c) do{checks++;if(!(c)){fprintf(stderr,"FAIL %s:%d %s\n",__FILE__,__LINE__,#c);exit(1);}}while(0)
#define V1_BLOCKS 2048u
#define V2_BLOCKS 33792u
#define FAIL_BLOCKS 4096u
#define PATH_MAX_ 300
#define MAN_MAX 64

static int checks;

/* ---------------- 内存介质 ---------------- */
typedef struct {
 uint8_t* media;
 uint32_t blocks;
 int fail_after;   /* <0 关闭；0 表示下一次写失败；>0 递减 */
 uint64_t writes;
} Media;

static int media_v1_read(void*ctx,uint32_t block,uint8_t*out){
 Media*m=(Media*)ctx;
 if(block>=m->blocks)return SF_INVALID;
 memcpy(out,m->media+(size_t)block*SF_RW_BLOCK_BYTES,SF_RW_BLOCK_BYTES);
 return 0;
}
static int media_v1_write(void*ctx,uint32_t block,const uint8_t*in){
 Media*m=(Media*)ctx;
 if(block>=m->blocks)return SF_INVALID;
 if(m->fail_after==0)return SF_DEVICE_GONE;
 if(m->fail_after>0)m->fail_after--;
 m->writes++;
 memcpy(m->media+(size_t)block*SF_RW_BLOCK_BYTES,in,SF_RW_BLOCK_BYTES);
 return 0;
}
static int media_v2_read(void*ctx,uint64_t block,uint8_t*out){
 Media*m=(Media*)ctx;
 if(block>=m->blocks)return SF_INVALID;
 memcpy(out,m->media+(size_t)block*SF_RW2_BLOCK_BYTES,SF_RW2_BLOCK_BYTES);
 return 0;
}
static int media_v2_write(void*ctx,uint64_t block,const uint8_t*in){
 Media*m=(Media*)ctx;
 if(block>=m->blocks)return SF_INVALID;
 if(m->fail_after==0)return SF_DEVICE_GONE;
 if(m->fail_after>0)m->fail_after--;
 m->writes++;
 memcpy(m->media+(size_t)block*SF_RW2_BLOCK_BYTES,in,SF_RW2_BLOCK_BYTES);
 return 0;
}
static int media_flush(void*ctx){(void)ctx;return 0;}

static SfrwDev v1_dev(Media*m){
 SfrwDev d;d.read=media_v1_read;d.write=media_v1_write;d.flush=media_flush;d.context=m;return d;
}
static Sfrw2Dev v2_dev(Media*m){
 Sfrw2Dev d;d.read=media_v2_read;d.write=media_v2_write;d.flush=media_flush;d.context=m;return d;
}
static Media media_new(uint32_t blocks){
 Media m;memset(&m,0,sizeof(m));
 m.blocks=blocks;m.fail_after=-1;
 m.media=(uint8_t*)calloc(blocks,SF_RW_BLOCK_BYTES);
 CHECK(m.media);
 return m;
}

/* ---------------- 清单 ---------------- */
typedef struct {
 char path[PATH_MAX_];
 uint8_t type;      /* 1 文件，2 目录 */
 uint16_t mode;     /* 仅权限位 */
 uint32_t uid,gid;
 uint64_t size;     /* 目录恒为 0：两种格式的目录大小表示不同 */
 uint8_t sha[32];   /* 目录全零 */
} Man;

static Man man[MAN_MAX];
static int man_count;

static void join_path(char*out,const char*dir,const char*name){
 if(!strcmp(dir,"/"))snprintf(out,PATH_MAX_,"/%s",name);
 else snprintf(out,PATH_MAX_,"%s/%s",dir,name);
}
static void add_entry(const char*path,uint16_t mode,uint32_t uid,uint32_t gid,uint64_t size,
                      const uint8_t sha[32]){
 CHECK(man_count<MAN_MAX);
 Man*e=&man[man_count++];
 memset(e,0,sizeof(*e));
 snprintf(e->path,sizeof(e->path),"%s",path);
 e->type=(mode&SF_RW_TYPE_MASK)==SF_RW_TYPE_DIR?2u:1u;
 e->mode=(uint16_t)(mode&0777u);
 e->uid=uid;e->gid=gid;
 e->size=e->type==1u?size:0;
 if(e->type==1u&&sha)memcpy(e->sha,sha,32);
}
static int man_cmp(const void*a,const void*b){
 return strcmp(((const Man*)a)->path,((const Man*)b)->path);
}
static void hash_file_v1(Sfrw*s,uint32_t ino,uint64_t size,uint8_t out[32]){
 uint8_t*buf=(uint8_t*)malloc(size?(size_t)size:1);
 CHECK(buf);
 if(size)CHECK(sf_rw_read(s,ino,0,0,buf,(size_t)size)==(long)size);
 sf_sha256(out,buf,(size_t)size);
 free(buf);
}
static void hash_file_v2(Sfrw2*s,uint32_t ino,uint64_t size,uint8_t out[32]){
 uint8_t*buf=(uint8_t*)malloc(size?(size_t)size:1);
 CHECK(buf);
 if(size)CHECK(sf_rw2_read(s,ino,0,0,buf,(size_t)size)==(long)size);
 sf_sha256(out,buf,(size_t)size);
 free(buf);
}

static void collect_v1(Sfrw*s,uint32_t dir,const char*prefix){
 for(uint32_t i=0;;i++){
  char name[SF_RW_NAME_MAX+1];uint32_t ino=0;uint8_t type=0;
  int r=sf_rw_readdir(s,dir,0,i,name,&ino,&type);
  if(r==SF_NOT_FOUND)break;
  CHECK(!r);
  if(!strcmp(name,".")||!strcmp(name,".."))continue;
  char path[PATH_MAX_];
  join_path(path,prefix,name);
  SfrwStat st;
  CHECK(!sf_rw_stat(s,ino,&st));
  uint8_t sha[32];
  memset(sha,0,sizeof(sha));
  if((st.mode&SF_RW_TYPE_MASK)==SF_RW_TYPE_FILE)hash_file_v1(s,ino,st.size,sha);
  add_entry(path,(uint16_t)st.mode,st.uid,st.gid,st.size,sha);
  if((st.mode&SF_RW_TYPE_MASK)==SF_RW_TYPE_DIR)collect_v1(s,ino,path);
 }
}
static void collect_v2(Sfrw2*s,uint32_t dir,const char*prefix){
 for(uint32_t i=0;;i++){
  char name[SF_RW2_NAME_MAX+1];uint32_t ino=0;uint8_t type=0;
  int r=sf_rw2_readdir(s,dir,0,i,name,&ino,&type);
  if(r==SF_NOT_FOUND)break;
  CHECK(!r);
  char path[PATH_MAX_];
  join_path(path,prefix,name);
  Sfrw2Stat st;
  CHECK(!sf_rw2_stat(s,ino,&st));
  uint8_t sha[32];
  memset(sha,0,sizeof(sha));
  if((st.mode&SF_RW2_TYPE_MASK)==SF_RW2_TYPE_FILE)hash_file_v2(s,ino,st.size,sha);
  add_entry(path,(uint16_t)st.mode,st.uid,st.gid,st.size,sha);
  if((st.mode&SF_RW2_TYPE_MASK)==SF_RW2_TYPE_DIR)collect_v2(s,ino,path);
 }
}

static void manifest_v1(Sfrw*s){
 SfrwStat st;
 CHECK(!sf_rw_stat(s,SF_RW_ROOT,&st));
 add_entry("/",(uint16_t)st.mode,st.uid,st.gid,st.size,0);
 collect_v1(s,SF_RW_ROOT,"/");
}
static void manifest_v2(Sfrw2*s){
 Sfrw2Stat st;
 CHECK(!sf_rw2_stat(s,SF_RW2_ROOT_INO,&st));
 add_entry("/",(uint16_t)st.mode,st.uid,st.gid,st.size,0);
 collect_v2(s,SF_RW2_ROOT_INO,"/");
}

/* 清单内容：按路径排序，逐项写入固定宽度字段后整体做 SHA-256。 */
static void put16(uint8_t**p,uint16_t v){(*p)[0]=(uint8_t)v;(*p)[1]=(uint8_t)(v>>8);*p+=2;}
static void put32(uint8_t**p,uint32_t v){
 for(int i=0;i<4;i++)(*p)[i]=(uint8_t)(v>>(8*i));
 *p+=4;
}
static void put64(uint8_t**p,uint64_t v){
 for(int i=0;i<8;i++)(*p)[i]=(uint8_t)(v>>(8*i));
 *p+=8;
}
static size_t manifest_bytes(uint8_t**out){
 qsort(man,(size_t)man_count,sizeof(man[0]),man_cmp);
 size_t total=0;
 for(int i=0;i<man_count;i++)total+=strlen(man[i].path)+1+1+2+4+4+8+32;
 uint8_t*buf=(uint8_t*)malloc(total?total:1);
 CHECK(buf);
 uint8_t*p=buf;
 for(int i=0;i<man_count;i++){
  Man*e=&man[i];
  size_t n=strlen(e->path)+1;
  memcpy(p,e->path,n);p+=n;
  *p++=e->type;
  put16(&p,e->mode);
  put32(&p,e->uid);
  put32(&p,e->gid);
  put64(&p,e->size);
  memcpy(p,e->sha,32);p+=32;
 }
 CHECK((size_t)(p-buf)==total);
 *out=buf;
 return total;
}
static size_t manifest_digest(const Man*m,int n,uint8_t out[32],uint8_t**bytes){
 (void)m;(void)n;
 uint8_t*buf=0;
 size_t len=manifest_bytes(&buf);
 sf_sha256(out,buf,len);
 if(bytes)*bytes=buf;else free(buf);
 return len;
}
static void compare_manifests(const Man*a,int an,const Man*b,int bn){
 CHECK(an==bn);
 for(int i=0;i<an;i++){
  if(strcmp(a[i].path,b[i].path)||a[i].type!=b[i].type||a[i].mode!=b[i].mode||
     a[i].uid!=b[i].uid||a[i].gid!=b[i].gid||a[i].size!=b[i].size||
     memcmp(a[i].sha,b[i].sha,32)){
   fprintf(stderr,"manifest mismatch at %s vs %s\n",a[i].path,b[i].path);
   CHECK(0);
  }
 }
}

/* ---------------- 源卷填充 ---------------- */
static void fill(Sfrw*s,const char*path,uint32_t uid,uint16_t mode,uint32_t size,uint32_t seed){
 CHECK(!sf_rw_create(s,path,uid,mode));
 if(!size)return;
 uint8_t*buf=(uint8_t*)malloc(size);
 CHECK(buf);
 for(uint32_t i=0;i<size;i++)buf[i]=(uint8_t)(seed+i*31u);
 uint32_t ino=0;
 CHECK(!sf_rw_open(s,path,0,SF_RW_WRITE,&ino));
 CHECK(sf_rw_write(s,ino,0,0,buf,size)==(long)size);
 free(buf);
}
static void seed_v1(Sfrw*s){
 CHECK(!sf_rw_mkdir(s,"/docs",0,0755));
 fill(s,"/docs/readme.txt",0,0644,0,0);
 fill(s,"/docs/notes.txt",0,0600,10000,7);
 fill(s,"/docs/big.bin",0,0644,65539,11);
 CHECK(!sf_rw_mkdir(s,"/pub",0,0777));
 fill(s,"/pub/u1000.txt",1000,0600,4096,21);
 CHECK(!sf_rw_mkdir(s,"/pub/empty",1000,0750));
 CHECK(!sf_rw_mkdir(s,"/bin",0,0755));
 fill(s,"/bin/tool",0,0755,100,33);
}

/* ---------------- 迁移 ---------------- */
static int copy_walk(Sfrw*src,Sfrw2*dst,uint32_t dir,const char*prefix){
 for(uint32_t i=0;;i++){
  char name[SF_RW_NAME_MAX+1];uint32_t ino=0;uint8_t type=0;
  int r=sf_rw_readdir(src,dir,0,i,name,&ino,&type);
  if(r==SF_NOT_FOUND)return 0;
  if(r)return r;
  if(!strcmp(name,".")||!strcmp(name,".."))continue;
  char path[PATH_MAX_];
  join_path(path,prefix,name);
  SfrwStat st;
  if(sf_rw_stat(src,ino,&st))return SF_BAD_FORMAT;
  if((st.mode&SF_RW_TYPE_MASK)==SF_RW_TYPE_DIR){
   if((r=sf_rw2_mkdir(dst,path,st.uid,(uint16_t)(st.mode&0777u))))return r;
   if((r=copy_walk(src,dst,ino,path)))return r;
  }else{
   if((r=sf_rw2_create(dst,path,st.uid,(uint16_t)(st.mode&0777u))))return r;
   uint8_t*buf=(uint8_t*)malloc(st.size?(size_t)st.size:1);
   if(!buf)return SF_NO_SPACE;
   if(st.size&&sf_rw_read(src,ino,0,0,buf,(size_t)st.size)!=(long)st.size){
    free(buf);return SF_BAD_FORMAT;
   }
   uint32_t dino=0;
   if(!st.size){free(buf);continue;}
   r=sf_rw2_open(dst,path,0,SF_RW2_WRITE,&dino);
   if(!r)r=(int)(sf_rw2_write(dst,dino,0,0,buf,(size_t)st.size)==(long)st.size?0:SF_DEVICE_GONE);
   free(buf);
   if(r)return r;
  }
 }
}

/* ---------------- 证据输出 ---------------- */
static void hex32(const uint8_t*d,char out[65]){
 static const char h[]="0123456789abcdef";
 for(int i=0;i<32;i++){out[i*2]=h[d[i]>>4];out[i*2+1]=h[d[i]&15];}
 out[64]=0;
}
static void write_manifest_json(const char*file,const uint8_t digest[32],
                                uint32_t source_blocks,uint32_t target_blocks){
 char hex[65];hex32(digest,hex);
 FILE*f=fopen(file,"w");
 CHECK(f);
 fprintf(f,"{\n  \"schema\": \"spiritfoxos-sfrw2-migrate-v1\",\n");
 fprintf(f,"  \"entries\": %d,\n",man_count);
 fprintf(f,"  \"manifest_sha256\": \"%s\",\n",hex);
 fprintf(f,"  \"source_blocks\": %u,\n  \"target_blocks\": %u,\n",source_blocks,target_blocks);
 fprintf(f,"  \"entries_detail\": [\n");
 for(int i=0;i<man_count;i++){
  char ehex[65];
  hex32(man[i].sha,ehex);
  fprintf(f,"    {\"path\": \"%s\", \"type\": \"%s\", \"mode\": %u, \"uid\": %u, \"gid\": %u, \"size\": %llu, \"sha256\": \"%s\"}%s\n",
          man[i].path,man[i].type==2?"dir":"file",man[i].mode,man[i].uid,man[i].gid,
          (unsigned long long)man[i].size,ehex,i+1<man_count?",":"");
 }
 fprintf(f,"  ]\n}\n");
 fclose(f);
}

int main(void){
 Media v1=media_new(V1_BLOCKS);
 Sfrw src;
 memset(&src,0,sizeof(src));
 SfrwDev dev1=v1_dev(&v1);
 SfrwFormatOptions o1;o1.block_count=V1_BLOCKS;o1.default_quota_blocks=0;o1.default_quota_inodes=0;
 CHECK(!sf_rw_format(&src,dev1,&o1));
 CHECK(!sf_rw_mount(&src,dev1));
 seed_v1(&src);
 CHECK(!sf_rw_fsync(&src));

 /* 源卷快照：此后任何字节变化都意味着迁移改写了源卷。 */
 uint8_t*snapshot=(uint8_t*)malloc((size_t)V1_BLOCKS*SF_RW_BLOCK_BYTES);
 CHECK(snapshot);
 memcpy(snapshot,v1.media,(size_t)V1_BLOCKS*SF_RW_BLOCK_BYTES);

 /* 只读遍历：独立挂载，迁移工具只调用读接口。 */
 Sfrw rd;
 memset(&rd,0,sizeof(rd));
 SfrwDev rdev=v1_dev(&v1);
 CHECK(!sf_rw_mount(&rd,rdev));
 man_count=0;
 manifest_v1(&rd);
 int v1_entries=man_count;
 uint8_t*bytes_a=0;
 uint8_t digest_a[32];
 size_t len_a=manifest_digest(man,v1_entries,digest_a,&bytes_a);
 CHECK(!memcmp(snapshot,v1.media,(size_t)V1_BLOCKS*SF_RW_BLOCK_BYTES));
 Man man_a[MAN_MAX];
 memcpy(man_a,man,sizeof(Man)*(size_t)v1_entries);

 /* 目标卷：格式化并逐项拷贝。 */
 Media v2=media_new(V2_BLOCKS);
 Sfrw2 dst;
 memset(&dst,0,sizeof(dst));
 Sfrw2Dev dev2=v2_dev(&v2);
 Sfrw2FormatOptions o2;o2.total_blocks=V2_BLOCKS;
 CHECK(!sf_rw2_format(&dst,dev2,&o2));
 CHECK(!sf_rw2_mount(&dst,dev2));
 CHECK(!copy_walk(&rd,&dst,SF_RW2_ROOT_INO,"/"));

 /* 目标清单与源清单逐项一致。 */
 man_count=0;
 manifest_v2(&dst);
 uint8_t*bytes_b=0;
 uint8_t digest_b[32];
 size_t len_b=manifest_digest(man,man_count,digest_b,&bytes_b);
 CHECK(man_count==v1_entries);
 CHECK(len_a==len_b);
 CHECK(!memcmp(digest_a,digest_b,32));
 CHECK(!memcmp(bytes_a,bytes_b,len_a));
 compare_manifests(man_a,v1_entries,man,man_count);

 /* 目标卷 fsck 必须干净；源卷仍保持只读。 */
 Sfrw2FsckReport rep;
 memset(&rep,0,sizeof(rep));
 CHECK(!sf_rw2_fsck(&dst,dev2,&rep));
 CHECK(!rep.lost_inodes&&!rep.unreachable_blocks&&!rep.duplicate_blocks);
 CHECK(!rep.bad_entries&&!rep.bad_links);
 CHECK(!memcmp(snapshot,v1.media,(size_t)V1_BLOCKS*SF_RW_BLOCK_BYTES));

 /* 目标卷重新挂载后清单不变（持久化）。 */
 memset(&dst,0,sizeof(dst));
 CHECK(!sf_rw2_mount(&dst,dev2));
 man_count=0;
 manifest_v2(&dst);
 uint8_t digest_c[32];
 manifest_digest(man,man_count,digest_c,0);
 CHECK(!memcmp(digest_a,digest_c,32));
 compare_manifests(man_a,v1_entries,man,man_count);

 /* 回滚演练：目标设备首次写失败，直接丢弃目标卷。 */
 Media fail=media_new(FAIL_BLOCKS);
 Sfrw2 bad;
 memset(&bad,0,sizeof(bad));
 Sfrw2Dev fdev=v2_dev(&fail);
 Sfrw2FormatOptions of;of.total_blocks=FAIL_BLOCKS;
 CHECK(!sf_rw2_format(&bad,fdev,&of));
 CHECK(!sf_rw2_mount(&bad,fdev));
 fail.fail_after=0;
 int rc=copy_walk(&rd,&bad,SF_RW2_ROOT_INO,"/");
 CHECK(rc!=0);
 free(fail.media);
 CHECK(!memcmp(snapshot,v1.media,(size_t)V1_BLOCKS*SF_RW_BLOCK_BYTES));

 /* 回滚后继续使用源卷：重新挂载并重算清单。 */
 Sfrw again;
 memset(&again,0,sizeof(again));
 SfrwDev adev=v1_dev(&v1);
 CHECK(!sf_rw_mount(&again,adev));
 man_count=0;
 manifest_v1(&again);
 uint8_t digest_d[32];
 manifest_digest(man,man_count,digest_d,0);
 CHECK(!memcmp(digest_a,digest_d,32));
 compare_manifests(man_a,v1_entries,man,man_count);
 CHECK(!memcmp(snapshot,v1.media,(size_t)V1_BLOCKS*SF_RW_BLOCK_BYTES));

 write_manifest_json("build/sfrw2-migrate-manifest.json",digest_a,V1_BLOCKS,V2_BLOCKS);
 printf("SFRW2 MIGRATE PASS: %d checks, %d entries, %llu target writes\n",
        checks,man_count,(unsigned long long)v2.writes);
 free(bytes_a);free(bytes_b);free(snapshot);free(v2.media);free(v1.media);
 return 0;
}
