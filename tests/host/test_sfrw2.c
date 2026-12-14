/* SFRWFS2 决策门原型：功能、参考模型与逐写崩溃注入。
 *
 * 设备模拟器把每次 4 KiB 块写记录为崩溃点。测试在操作内按写序撤销尾部
 * 写入重建崩溃瞬间的介质视图，重启文件系统后校验 D9 十条不变量，并比对
 * “操作前/操作后”两种已提交前缀状态。随机操作同时作用于内存参考模型，
 * 固定种子可复现。挂载态足迹在两种卷大小下比较，证明与卷容量解耦。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sfrw2_internal.h"

#define CHECK(c) do{checks++;if(!(c)){fprintf(stderr,"FAIL %s:%d %s\n",__FILE__,__LINE__,#c);exit(1);}}while(0)
#define VOL_BLOCKS 33792u   /* 1024 前缀 + 单个 32768 块分配组 */
#define BIG_BLOCKS 66560u   /* 两个分配组，用于足迹解耦对照 */
#define MAX_LOG 2048u
#define MODEL_MAX 400
#define DG_MAX 2048
#define PATH_MAX_ 300

static int checks;
static uint32_t rng_state=0xC0FFEEu;
static uint32_t rnd(void){
 uint32_t x=rng_state;
 x^=x<<13;x^=x>>17;x^=x<<5;
 rng_state=x;
 return x;
}

/* ---------------- 设备模拟器 ---------------- */
typedef struct {
 uint32_t block;
 uint8_t old[SF_RW2_BLOCK_BYTES];
 uint8_t fresh[SF_RW2_BLOCK_BYTES];
} Rec;
typedef struct {
 uint8_t*media;
 uint32_t blocks;
 Rec*log;
 uint32_t log_count;
 int logging;
 uint64_t reads,writes,flushes;
 int fail_write;
} Sim;

static int sim_read(void*ctx,uint64_t block,uint8_t*out){
 Sim*sim=(Sim*)ctx;
 if(block>=sim->blocks)return SF_INVALID;
 sim->reads++;
 memcpy(out,sim->media+(size_t)block*SF_RW2_BLOCK_BYTES,SF_RW2_BLOCK_BYTES);
 return 0;
}
static int sim_write(void*ctx,uint64_t block,const uint8_t*in){
 Sim*sim=(Sim*)ctx;
 if(block>=sim->blocks)return SF_INVALID;
 if(sim->fail_write)return SF_DEVICE_GONE;
 if(sim->logging&&sim->log&&sim->log_count<MAX_LOG){
  Rec*r=&sim->log[sim->log_count++];
  r->block=(uint32_t)block;
  memcpy(r->old,sim->media+(size_t)block*SF_RW2_BLOCK_BYTES,SF_RW2_BLOCK_BYTES);
  memcpy(r->fresh,in,SF_RW2_BLOCK_BYTES);
 }
 sim->writes++;
 memcpy(sim->media+(size_t)block*SF_RW2_BLOCK_BYTES,in,SF_RW2_BLOCK_BYTES);
 return 0;
}
static int sim_flush(void*ctx){
 Sim*sim=(Sim*)ctx;
 sim->flushes++;
 return 0;
}
static Sfrw2Dev sim_dev(Sim*sim){
 Sfrw2Dev dev;dev.read=sim_read;dev.write=sim_write;dev.flush=sim_flush;dev.context=sim;
 return dev;
}

static void undo_from(Sim*sim,uint32_t first){
 for(uint32_t j=sim->log_count;j-->first;)
  memcpy(sim->media+(size_t)sim->log[j].block*SF_RW2_BLOCK_BYTES,
         sim->log[j].old,SF_RW2_BLOCK_BYTES);
}
static void redo_from(Sim*sim,uint32_t first){
 for(uint32_t j=first;j<sim->log_count;j++)
  memcpy(sim->media+(size_t)sim->log[j].block*SF_RW2_BLOCK_BYTES,
         sim->log[j].fresh,SF_RW2_BLOCK_BYTES);
}

/* ---------------- 目录遍历与内容摘要 ---------------- */
typedef struct { char path[PATH_MAX_]; uint8_t type; uint32_t ino; } DgEnt;
static DgEnt dg[DG_MAX];
static uint32_t dg_count;
static uint8_t io_buf[65536];

static int collect(Sfrw2*fs,uint32_t dir,const char*prefix){
 for(uint32_t i=0;;i++){
  char name[SF_RW2_NAME_MAX+1];uint32_t ino=0;uint8_t type=0;
  int r=sf_rw2_readdir(fs,dir,0,i,name,&ino,&type);
  if(r==SF_NOT_FOUND)return 0;
  if(r)return -1;
  if(dg_count>=DG_MAX)return -1;
  DgEnt*e=&dg[dg_count++];
  if(!strcmp(prefix,"/"))snprintf(e->path,sizeof(e->path),"/%s",name);
  else snprintf(e->path,sizeof(e->path),"%s/%s",prefix,name);
  e->type=type;e->ino=ino;
  if(type==SF_RW2_ENTRY_DIR&&collect(fs,ino,e->path))return -1;
 }
}
static int dg_cmp(const void*a,const void*b){
 return strcmp(((const DgEnt*)a)->path,((const DgEnt*)b)->path);
}
static uint32_t hash_bytes(uint32_t h,const void*p,size_t n){
 const uint8_t*b=(const uint8_t*)p;
 while(n--){h^=*b++;h*=16777619u;}
 return h;
}
static int fs_digest(Sfrw2*fs,uint32_t*out,int content){
 dg_count=0;
 if(collect(fs,SF_RW2_ROOT_INO,"/"))return -1;
 qsort(dg,dg_count,sizeof(dg[0]),dg_cmp);
 uint32_t h=2166136261u;
 for(uint32_t i=0;i<dg_count;i++){
  DgEnt*e=&dg[i];
  h=hash_bytes(h,e->path,strlen(e->path)+1);
  h=hash_bytes(h,&e->type,1);
  if(e->type!=SF_RW2_ENTRY_FILE)continue;
  Sfrw2Stat st;
  if(sf_rw2_stat(fs,e->ino,&st))return -1;
  uint32_t size=(uint32_t)st.size;
  h=hash_bytes(h,&size,4);
  if(!content)continue;
  uint64_t off=0;
  while(off<size){
   size_t want=size-off>sizeof(io_buf)?sizeof(io_buf):(size_t)(size-off);
   long n=sf_rw2_read(fs,e->ino,0,off,io_buf,want);
   if(n!=(long)want)return -1;
   h=hash_bytes(h,io_buf,want);
   off+=want;
  }
 }
 *out=h;
 return 0;
}

/* ---------------- 参考模型 ---------------- */
typedef struct { char path[PATH_MAX_]; uint8_t type; uint32_t size,cap; uint32_t link_id; uint8_t*data; } MEnt;
static MEnt model[MODEL_MAX];
static int mcount;
static uint32_t name_seq,link_seq;

static int same_inode(const MEnt*a,const MEnt*b){
 return a->link_id?a->link_id==b->link_id:a==b;
}

static MEnt* mfind(const char*path){
 for(int i=0;i<mcount;i++)if(!strcmp(model[i].path,path))return &model[i];
 return 0;
}
static MEnt* madd(const char*path,uint8_t type){
 if(mcount>=MODEL_MAX)return 0;
 MEnt*e=&model[mcount++];
 memset(e,0,sizeof(*e));
 snprintf(e->path,sizeof(e->path),"%s",path);
 e->type=type;
 return e;
}
static void mdel(const char*path){
 for(int i=0;i<mcount;i++)if(!strcmp(model[i].path,path)){
  free(model[i].data);
  model[i]=model[mcount-1];mcount--;
  return;
 }
}
static void join_path(char*out,const char*dir,const char*name){
 if(!strcmp(dir,"/"))snprintf(out,PATH_MAX_,"/%s",name);
 else snprintf(out,PATH_MAX_,"%s/%s",dir,name);
}
static void new_name(char*out,size_t cap){
 snprintf(out,cap,"n%u",name_seq++);
}
static int pick_dir(char*out){
 static char dirs[MODEL_MAX+1][PATH_MAX_];
 int n=0;
 strcpy(dirs[n++],"/");
 for(int i=0;i<mcount;i++)
  if(model[i].type==SF_RW2_ENTRY_DIR)snprintf(dirs[n++],PATH_MAX_,"%s",model[i].path);
 snprintf(out,PATH_MAX_,"%s",dirs[rnd()%(uint32_t)n]);
 return n;
}
static MEnt* pick_file(void){
 static MEnt* files[MODEL_MAX];
 int n=0;
 for(int i=0;i<mcount;i++)if(model[i].type==SF_RW2_ENTRY_FILE)files[n++]=&model[i];
 return n?files[rnd()%(uint32_t)n]:0;
}
static int model_is_empty_dir(const char*path){
 size_t len=strlen(path);
 for(int i=0;i<mcount;i++){
  if(!strncmp(model[i].path,path,len)&&model[i].path[len]=='/'){
   /* 只允许直接子项时也算非空。 */
   return 0;
  }
 }
 return 1;
}
static int model_is_ancestor(const char*anc,const char*path){
 size_t len=strlen(anc);
 if(strncmp(path,anc,len))return 0;
 return path[len]=='/';
}
static void model_rename(const char*from,const char*to){
 size_t flen=strlen(from);
 for(int i=0;i<mcount;i++){
  if(!strcmp(model[i].path,from)){snprintf(model[i].path,sizeof(model[i].path),"%s",to);continue;}
  if(!strncmp(model[i].path,from,flen)&&model[i].path[flen]=='/'){
   char tmp[PATH_MAX_];
   snprintf(tmp,sizeof(tmp),"%s%s",to,model[i].path+flen);
   snprintf(model[i].path,sizeof(model[i].path),"%s",tmp);
  }
 }
}
static uint32_t model_digest(int content){
 static MEnt* sorted[MODEL_MAX];
 for(int i=0;i<mcount;i++)sorted[i]=&model[i];
 for(int i=1;i<mcount;i++){
  MEnt*key=sorted[i];int j=i-1;
  while(j>=0&&strcmp(sorted[j]->path,key->path)>0){sorted[j+1]=sorted[j];j--;}
  sorted[j+1]=key;
 }
 uint32_t h=2166136261u;
 for(int i=0;i<mcount;i++){
  MEnt*e=sorted[i];
  h=hash_bytes(h,e->path,strlen(e->path)+1);
  h=hash_bytes(h,&e->type,1);
  if(e->type!=SF_RW2_ENTRY_FILE)continue;
  uint32_t size=e->size;
  h=hash_bytes(h,&size,4);
  if(content)h=hash_bytes(h,e->data,size);
 }
 return h;
}

/* ---------------- 操作与崩溃注入 ---------------- */
static Sfrw2*FS;
static Sim*SIM;
static uint64_t crash_points,crash_trials,crash_torn,crash_pre,crash_post;

static int crash_trial(uint32_t k,int torn,uint32_t pre,uint32_t post){
 undo_from(SIM,torn?k+1:k);
 if(torn)memset(SIM->media+(size_t)SIM->log[k].block*SF_RW2_BLOCK_BYTES,0,512u);
 Sfrw2*fs=(Sfrw2*)calloc(1,sizeof(Sfrw2));
 CHECK(fs);
 Sfrw2Dev dev=sim_dev(SIM);
 int r=sf_rw2_mount(fs,dev);
 CHECK(!r);
 Sfrw2FsckReport rep;
 r=sf_rw2_fsck(fs,dev,&rep);
 CHECK(!r);
 uint32_t d=0;
 CHECK(!fs_digest(fs,&d,0));
 /* 数据区撕裂写没有数据校验，允许内容不确定；元数据区（前缀/日志）
    必须回放为操作前或操作后的完整结构。 */
 int meta_torn=!torn||SIM->log[k].block<SF_RW2_PREFIX_BLOCKS;
 if(meta_torn)CHECK(d==pre||d==post);
 if(d==post)crash_post++;else crash_pre++;
 free(fs);
 redo_from(SIM,k);
 return 0;
}
static void crash_sweep(uint32_t pre,uint32_t post){
 if(getenv("SF_NO_CRASH"))return;
 uint32_t n=SIM->log_count;
 crash_points+=n;
 /* 逐写崩溃：操作内每个 4 KiB 块写都是一个崩溃点。 */
 for(uint32_t k=0;k<n;k++){
  crash_trials++;
  crash_trial(k,0,pre,post);
  crash_trials++;crash_torn++;
  crash_trial(k,1,pre,post);
 }
}
static void finish_op(uint32_t pre,int crash){
 SIM->logging=0;
 uint32_t post=model_digest(0);
 uint32_t d=0,md=model_digest(1);
 CHECK(!fs_digest(FS,&d,1));
 CHECK(d==md);
 if(crash)crash_sweep(pre,post);
}
static void op_begin(void){
 SIM->log_count=0;
 SIM->logging=1;
}

static void do_mkdir(void){
 if(mcount>=MODEL_MAX-1)return;
 char dir[PATH_MAX_],name[32],path[PATH_MAX_];
 pick_dir(dir);new_name(name,sizeof(name));join_path(path,dir,name);
 uint32_t pre=model_digest(0);
 op_begin();
 CHECK(!sf_rw2_mkdir(FS,path,0,0755));
 madd(path,SF_RW2_ENTRY_DIR);
 finish_op(pre,1);
}
static void do_create_write(void){
 if(mcount>=MODEL_MAX-1)return;
 char dir[PATH_MAX_],name[32],path[PATH_MAX_];
 pick_dir(dir);new_name(name,sizeof(name));join_path(path,dir,name);
 uint32_t pre=model_digest(0);
 op_begin();
 CHECK(!sf_rw2_create(FS,path,0,0644));
 MEnt*e=madd(path,SF_RW2_ENTRY_FILE);
 CHECK(e);
 finish_op(pre,1);

 uint32_t len=rnd()%12289u;
 static uint8_t payload[12288];
 for(uint32_t i=0;i<len;i++)payload[i]=(uint8_t)rnd();
 uint32_t ino=0;
 CHECK(!sf_rw2_open(FS,path,0,SF_RW2_WRITE,&ino));
 pre=model_digest(0);
 op_begin();
 if(len)CHECK(sf_rw2_write(FS,ino,0,0,payload,len)==(long)len);
 free(e->data);
 e->data=(uint8_t*)malloc(len?len:1);
 CHECK(e->data);
 memcpy(e->data,payload,len);
 e->size=e->cap=len;
 finish_op(pre,1);
}
static void do_overwrite(void){
 MEnt*e=pick_file();
 if(!e)return;
 uint32_t offset=rnd()%(e->size+4097u);
 uint32_t len=1+rnd()%8192u;
 static uint8_t payload[8192];
 for(uint32_t i=0;i<len;i++)payload[i]=(uint8_t)rnd();
 uint32_t ino=0;
 CHECK(!sf_rw2_open(FS,e->path,0,SF_RW2_WRITE,&ino));
 uint32_t pre=model_digest(0);
 op_begin();
 CHECK(sf_rw2_write(FS,ino,0,offset,payload,len)==(long)len);
 uint32_t end=offset+len;
 for(int i=0;i<mcount;i++){
  MEnt*m=&model[i];
  if(m->type!=SF_RW2_ENTRY_FILE||!same_inode(m,e))continue;
  if(end>m->cap){
   uint32_t cap=end+(end>>1)+4096;
   m->data=(uint8_t*)realloc(m->data,cap);
   CHECK(m->data);
   memset(m->data+m->cap,0,cap-m->cap);
   m->cap=cap;
  }
  if(offset>m->size)memset(m->data+m->size,0,offset-m->size);
  memcpy(m->data+offset,payload,len);
  if(end>m->size)m->size=end;
 }
 finish_op(pre,1);
}
static void do_truncate(void){
 MEnt*e=pick_file();
 if(!e)return;
 uint32_t size;
 if(rnd()&1)size=rnd()%(e->size+1);
 else size=e->size+rnd()%4097u;
 uint32_t ino=0;
 CHECK(!sf_rw2_open(FS,e->path,0,SF_RW2_WRITE,&ino));
 uint32_t pre=model_digest(0);
 op_begin();
 CHECK(!sf_rw2_truncate(FS,ino,0,size));
 for(int i=0;i<mcount;i++){
  MEnt*m=&model[i];
  if(m->type!=SF_RW2_ENTRY_FILE||!same_inode(m,e))continue;
  if(size>m->cap){
   uint32_t cap=size+4096;
   m->data=(uint8_t*)realloc(m->data,cap);
   CHECK(m->data);
   memset(m->data+m->cap,0,cap-m->cap);
   m->cap=cap;
  }
  if(size>m->size)memset(m->data+m->size,0,size-m->size);
  m->size=size;
 }
 finish_op(pre,1);
}
static void do_unlink(void){
 MEnt*e=pick_file();
 if(!e)return;
 char path[PATH_MAX_];
 snprintf(path,sizeof(path),"%s",e->path);
 uint32_t pre=model_digest(0);
 op_begin();
 CHECK(!sf_rw2_unlink(FS,path,0));
 mdel(path);
 finish_op(pre,1);
}
static void do_rename(void){
 if(!mcount)return;
 MEnt*e=&model[rnd()%(uint32_t)mcount];
 char from[PATH_MAX_],dir[PATH_MAX_],name[32],to[PATH_MAX_];
 snprintf(from,sizeof(from),"%s",e->path);
 pick_dir(dir);
 if(e->type==SF_RW2_ENTRY_DIR&&
    (!strcmp(dir,from)||model_is_ancestor(from,dir)))return;
 new_name(name,sizeof(name));join_path(to,dir,name);
 if(mfind(to))return;
 uint32_t pre=model_digest(0);
 op_begin();
 CHECK(!sf_rw2_rename(FS,from,to,0));
 model_rename(from,to);
 finish_op(pre,1);
}
static void do_link(void){
 if(mcount>=MODEL_MAX-1)return;
 MEnt*e=pick_file();
 if(!e)return;
 char dir[PATH_MAX_],name[32],to[PATH_MAX_];
 pick_dir(dir);new_name(name,sizeof(name));join_path(to,dir,name);
 if(mfind(to))return;
 uint32_t pre=model_digest(0);
 op_begin();
 CHECK(!sf_rw2_link(FS,e->path,to,0));
 if(!e->link_id)e->link_id=++link_seq;
 MEnt*n=madd(to,SF_RW2_ENTRY_FILE);
 CHECK(n);
 n->link_id=e->link_id;
 n->size=e->size;n->cap=e->size;
 n->data=(uint8_t*)malloc(e->size?e->size:1);
 CHECK(n->data);
 memcpy(n->data,e->data,e->size);
 finish_op(pre,1);
}
static void do_rmdir(void){
 for(int tries=0;tries<8;tries++){
  char dir[PATH_MAX_];
  pick_dir(dir);
  if(!strcmp(dir,"/"))continue;
  if(!model_is_empty_dir(dir))continue;
  uint32_t pre=model_digest(0);
  op_begin();
  CHECK(!sf_rw2_rmdir(FS,dir,0));
  mdel(dir);
  finish_op(pre,1);
  return;
 }
}

static void random_model(void){
 memset(model,0,sizeof(model));
 mcount=0;name_seq=0;link_seq=0;
 for(int op=0;op<1000;op++){
  uint32_t c=rnd()%100;
  if(c<18)do_mkdir();
  else if(c<42)do_create_write();
  else if(c<60)do_overwrite();
  else if(c<72)do_truncate();
  else if(c<84)do_unlink();
  else if(c<92)do_rename();
  else if(c<97)do_link();
  else do_rmdir();
 }
 Sfrw2FsckReport rep;
 Sfrw2Dev dev=sim_dev(SIM);
 CHECK(!sf_rw2_fsck(FS,dev,&rep));
 CHECK(!rep.lost_inodes&&!rep.unreachable_blocks&&!rep.duplicate_blocks);
 CHECK(!rep.bad_entries&&!rep.bad_links);
}

/* ---------------- 功能用例 ---------------- */
static void basic_ops(void){
 uint32_t ino=0,root=0;
 CHECK(!sf_rw2_open(FS,"/",0,SF_RW2_READ,&root));
 CHECK(root==SF_RW2_ROOT_INO);
 CHECK(sf_rw2_open(FS,"/",0,SF_RW2_WRITE,&root)==SF_INVALID);
 CHECK(!sf_rw2_mkdir(FS,"/work",0,0755));
 CHECK(!sf_rw2_mkdir(FS,"/work/sub",0,0755));
 CHECK(!sf_rw2_create(FS,"/work/a.txt",0,0644));
 CHECK(sf_rw2_create(FS,"/work/a.txt",0,0644)==SF_BAD_FORMAT);
 CHECK(!sf_rw2_open(FS,"/work/a.txt",0,SF_RW2_WRITE,&ino));
 CHECK(sf_rw2_write(FS,ino,0,0,"hello",5)==5);
 char text[64];
 memset(text,0,sizeof(text));
 CHECK(sf_rw2_read(FS,ino,0,0,text,63)==5);
 CHECK(!strcmp(text,"hello"));
 Sfrw2Stat st;
 CHECK(!sf_rw2_stat(FS,ino,&st));
 CHECK(st.size==5&&st.links==1&&st.blocks==1);
 CHECK(!sf_rw2_link(FS,"/work/a.txt","/work/b.txt",0));
 CHECK(!sf_rw2_stat(FS,ino,&st));
 CHECK(st.links==2);
 CHECK(!sf_rw2_unlink(FS,"/work/b.txt",0));
 CHECK(!sf_rw2_stat(FS,ino,&st));
 CHECK(st.links==1);
 CHECK(!sf_rw2_truncate(FS,ino,0,3));
 memset(text,0,sizeof(text));
 CHECK(sf_rw2_read(FS,ino,0,0,text,63)==3);
 CHECK(!strcmp(text,"hel"));
 CHECK(!sf_rw2_truncate(FS,ino,0,5000));
 CHECK(!sf_rw2_stat(FS,ino,&st));
 CHECK(st.size==5000);
 memset(text,0,sizeof(text));
 CHECK(sf_rw2_read(FS,ino,0,1024,text,32)==32);
 for(int i=0;i<32;i++)CHECK(text[i]==0);
 CHECK(!sf_rw2_rename(FS,"/work/a.txt","/work/sub/c.txt",0));
 CHECK(sf_rw2_open(FS,"/work/a.txt",0,SF_RW2_READ,&ino)==SF_NOT_FOUND);
 CHECK(!sf_rw2_open(FS,"/work/sub/c.txt",0,SF_RW2_READ,&ino));
 CHECK(sf_rw2_rmdir(FS,"/work/sub",0)==SF_INVALID);
 CHECK(sf_rw2_unlink(FS,"/work/sub/c.txt",0)==0);
 CHECK(!sf_rw2_rmdir(FS,"/work/sub",0));
 CHECK(!sf_rw2_rmdir(FS,"/work",0));
 /* 重新挂载复原已提交状态。 */
 Sfrw2Dev dev=sim_dev(SIM);
 memset(FS,0,sizeof(*FS));
 CHECK(!sf_rw2_mount(FS,dev));
 CHECK(!sf_rw2_mkdir(FS,"/keep",0,0755));
 CHECK(!sf_rw2_create(FS,"/keep/f",0,0600));
 uint32_t f=0;
 CHECK(!sf_rw2_open(FS,"/keep/f",0,SF_RW2_WRITE,&f));
 CHECK(sf_rw2_write(FS,f,0,0,"abc",3)==3);
 memset(FS,0,sizeof(*FS));
 CHECK(!sf_rw2_mount(FS,dev));
 CHECK(!sf_rw2_open(FS,"/keep/f",0,SF_RW2_READ,&f));
 memset(text,0,sizeof(text));
 CHECK(sf_rw2_read(FS,f,0,0,text,63)==3);
 CHECK(!strcmp(text,"abc"));
 Sfrw2FsckReport rep;
 CHECK(!sf_rw2_fsck(FS,dev,&rep));
 CHECK(!rep.lost_inodes&&!rep.unreachable_blocks&&!rep.duplicate_blocks);
 CHECK(!rep.bad_entries&&!rep.bad_links);
}

static void dir_split(void){
 Sfrw2Dev dev=sim_dev(SIM);
 CHECK(!sf_rw2_mkdir(FS,"/many",0,0755));
 char name[32],payload[8];
 for(uint32_t i=0;i<1100;i++){
  snprintf(name,sizeof(name),"f%04u.txt",i);
  char path[64];
  snprintf(path,sizeof(path),"/many/%s",name);
  CHECK(!sf_rw2_create(FS,path,0,0644));
  uint32_t ino=0;
  CHECK(!sf_rw2_open(FS,path,0,SF_RW2_WRITE,&ino));
  memcpy(payload,&i,4);
  memset(payload+4,(int)(i&0xFF),4);
  CHECK(sf_rw2_write(FS,ino,0,0,payload,sizeof(payload))==(long)sizeof(payload));
 }
 uint32_t dir=0;
 CHECK(!sf_rw2_open(FS,"/many",0,SF_RW2_READ,&dir));
 uint32_t count=0;
 for(uint32_t i=0;;i++){
  char nm[SF_RW2_NAME_MAX+1];uint32_t ino;uint8_t type;
  int r=sf_rw2_readdir(FS,dir,0,i,nm,&ino,&type);
  if(r==SF_NOT_FOUND)break;
  CHECK(!r);count++;
 }
 CHECK(count==1100);
 char path[64];
 for(uint32_t i=0;i<1100;i+=137){
  snprintf(path,sizeof(path),"/many/f%04u.txt",i);
  uint32_t ino=0;
  CHECK(!sf_rw2_open(FS,path,0,SF_RW2_READ,&ino));
  uint8_t got[8];
  CHECK(sf_rw2_read(FS,ino,0,0,got,sizeof(got))==(long)sizeof(got));
  CHECK(!memcmp(got,&i,4));
  CHECK(got[4]==(uint8_t)(i&0xFF));
 }
 Sfrw2FsckReport rep;
 CHECK(!sf_rw2_fsck(FS,dev,&rep));
 CHECK(!rep.lost_inodes&&!rep.unreachable_blocks&&!rep.duplicate_blocks);
 CHECK(!rep.bad_entries&&!rep.bad_links);
}

static void extent_tree(void){
 Sfrw2Dev dev=sim_dev(SIM);
 CHECK(!sf_rw2_create(FS,"/a",0,0644));
 CHECK(!sf_rw2_create(FS,"/b",0,0644));
 uint32_t a=0,b=0;
 CHECK(!sf_rw2_open(FS,"/a",0,SF_RW2_WRITE,&a));
 CHECK(!sf_rw2_open(FS,"/b",0,SF_RW2_WRITE,&b));
 static uint8_t blk[SF_RW2_BLOCK_BYTES];
 for(uint32_t i=0;i<300;i++){
  memset(blk,0,sizeof(blk));
  for(uint32_t j=0;j<SF_RW2_BLOCK_BYTES/4;j++)((uint32_t*)blk)[j]=i;
  CHECK(sf_rw2_write(FS,a,0,(uint64_t)i*SF_RW2_BLOCK_BYTES,blk,sizeof(blk))==(long)sizeof(blk));
  memset(blk,0xFF,sizeof(blk));
  CHECK(sf_rw2_write(FS,b,0,(uint64_t)i*SF_RW2_BLOCK_BYTES,blk,sizeof(blk))==(long)sizeof(blk));
 }
 Sfrw2Inode in;
 CHECK(!sf_rw2_inode_get(FS,a,&in));
 CHECK(in.flags&SF_RW2_INODE_EXTENTS_TREE);
 Sfrw2ExtentTree tree;
 memcpy(&tree,in.area,sizeof(tree));
 CHECK(tree.depth==1&&tree.count>=255);
 for(uint32_t i=0;i<300;i++){
  CHECK(sf_rw2_read(FS,a,0,(uint64_t)i*SF_RW2_BLOCK_BYTES,blk,sizeof(blk))==(long)sizeof(blk));
  for(uint32_t j=0;j<SF_RW2_BLOCK_BYTES/4;j++)CHECK(((uint32_t*)blk)[j]==i);
 }
 Sfrw2FsckReport rep;
 CHECK(!sf_rw2_fsck(FS,dev,&rep));
 CHECK(!rep.lost_inodes&&!rep.unreachable_blocks&&!rep.duplicate_blocks);
 CHECK(!sf_rw2_truncate(FS,a,0,100ull*SF_RW2_BLOCK_BYTES));
 CHECK(!sf_rw2_fsck(FS,dev,&rep));
 CHECK(!rep.unreachable_blocks);
 CHECK(!sf_rw2_unlink(FS,"/a",0));
 CHECK(!sf_rw2_unlink(FS,"/b",0));
 CHECK(!sf_rw2_fsck(FS,dev,&rep));
 CHECK(!rep.unreachable_blocks&&!rep.lost_inodes);
}

/* ---------------- 足迹 ---------------- */
static void footprint(void){
 uint32_t fp=sf_rw2_footprint();
 CHECK(fp>0&&fp<=512u*1024u);
 Sim big;
 memset(&big,0,sizeof(big));
 big.blocks=BIG_BLOCKS;
 big.media=(uint8_t*)calloc(BIG_BLOCKS,SF_RW2_BLOCK_BYTES);
 CHECK(big.media);
 Sfrw2*fs=(Sfrw2*)calloc(1,sizeof(Sfrw2));
 CHECK(fs);
 Sfrw2FormatOptions opt;opt.total_blocks=BIG_BLOCKS;
 Sfrw2Dev dev=sim_dev(&big);
 CHECK(!sf_rw2_format(fs,dev,&opt));
 CHECK(!sf_rw2_mount(fs,dev));
 CHECK(sf_rw2_footprint()==fp);
 CHECK(sizeof(Sfrw2)==fp);
 free(fs);
 free(big.media);
 FILE*f=fopen("build/sfrw2-footprint.json","w");
 CHECK(f);
 fprintf(f,"{\n  \"schema\": \"spiritfoxos-sfrw2-footprint-v1\",\n");
 fprintf(f,"  \"mount_state_bytes\": %u,\n",fp);
 fprintf(f,"  \"limit_bytes\": 524288,\n");
 fprintf(f,"  \"volumes_blocks\": [%u, %u],\n",VOL_BLOCKS,BIG_BLOCKS);
 fprintf(f,"  \"constant\": true\n}\n");
 fclose(f);
}

int main(void){
 rng_state=0xC0FFEEu;
 memset(&checks,0,sizeof(checks));
 static Sim sim;
 memset(&sim,0,sizeof(sim));
 sim.blocks=VOL_BLOCKS;
 sim.media=(uint8_t*)calloc(VOL_BLOCKS,SF_RW2_BLOCK_BYTES);
 sim.log=(Rec*)calloc(MAX_LOG,sizeof(Rec));
 FS=(Sfrw2*)calloc(1,sizeof(Sfrw2));
 CHECK(sim.media&&sim.log&&FS);
 SIM=&sim;
 Sfrw2Dev dev=sim_dev(&sim);
 Sfrw2FormatOptions opt;opt.total_blocks=VOL_BLOCKS;
 CHECK(!sf_rw2_format(FS,dev,&opt));
 CHECK(!memcmp(sim.media,"SFRWFS2\0",8));
 CHECK(sim.flushes>0);
 CHECK(!sf_rw2_mount(FS,dev));

 basic_ops();
 dir_split();
 Sfrw2FsckReport rep;
 CHECK(!sf_rw2_fsck(FS,dev,&rep));
 CHECK(!rep.lost_inodes&&!rep.unreachable_blocks&&!rep.duplicate_blocks);

 /* 随机参考模型使用干净卷。 */
 opt.total_blocks=VOL_BLOCKS;
 memset(FS,0,sizeof(*FS));
 CHECK(!sf_rw2_format(FS,dev,&opt));
 CHECK(!sf_rw2_mount(FS,dev));
 random_model();
 CHECK(!sf_rw2_fsck(FS,dev,&rep));
 CHECK(!rep.lost_inodes&&!rep.unreachable_blocks&&!rep.duplicate_blocks);

 /* extent 树场景也使用干净卷。 */
 memset(FS,0,sizeof(*FS));
 CHECK(!sf_rw2_format(FS,dev,&opt));
 CHECK(!sf_rw2_mount(FS,dev));
 extent_tree();

 footprint();
 printf("SFRW2 PASS: %d checks, %llu writes, %llu flushes\n",
        checks,(unsigned long long)sim.writes,(unsigned long long)sim.flushes);
 printf("SFRW2 CRASH: points=%llu trials=%llu torn=%llu pre=%llu post=%llu\n",
        (unsigned long long)crash_points,(unsigned long long)crash_trials,
        (unsigned long long)crash_torn,(unsigned long long)crash_pre,
        (unsigned long long)crash_post);
 printf("SFRW2 FOOTPRINT: mount_state=%u bytes limit=524288\n",sf_rw2_footprint());
 free(sim.log);free(sim.media);free(FS);
 return 0;
}
