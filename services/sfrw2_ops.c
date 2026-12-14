/* SFRWFS2 文件操作：路径解析、创建/删除/改名/链接、读写与截断、目录枚举。 */
#include "sfrw2_internal.h"

static int inode_type(const Sfrw2Inode*in){
 return (in->mode&SF_RW2_TYPE_MASK)==SF_RW2_TYPE_DIR?SF_RW2_ENTRY_DIR:SF_RW2_ENTRY_FILE;
}
static int allowed(const Sfrw2Inode*in,uint32_t uid,uint32_t want){
 if(!in->mode)return 0;
 uint32_t m=in->mode&SF_RW2_PERM_MASK;
 uint32_t bits=0;
 if(uid==0)bits=7;
 else if(uid==in->uid)bits=(m>>6)&7;
 else if(uid==in->gid)bits=(m>>3)&7;
 else bits=m&7;
 return (bits&want)==want;
}
static uint32_t group_of(uint32_t ino){
 return (ino-1)/SF_RW2_INODES_PER_GROUP;
}
static int finish(Sfrw2*s,int r){
 if(r){sf_rw2_tx_abort(s);return r;}
 return sf_rw2_tx_commit(s);
}
static int map_block(Sfrw2*s,const Sfrw2Inode*in,uint32_t logical,uint32_t*physical){
 Sfrw2Extent*list=0;uint32_t n=0;
 int r=sf_rw2_extents(s,in,&list,&n);
 if(r)return r;
 for(uint32_t i=0;i<n;i++)
  if(logical>=list[i].logical&&logical<list[i].logical+list[i].count){
   *physical=list[i].physical+(logical-list[i].logical);
   return 0;
  }
 return SF_NOT_FOUND;
}

int sf_rw2_open(Sfrw2*s,const char*path,uint32_t uid,uint32_t flags,uint32_t*out){
 if(!s||!s->mounted)return SF_DEVICE_GONE;
 if(!path||!out||!flags||(flags&~(SF_RW2_READ|SF_RW2_WRITE)))return SF_INVALID;
 if(!strcmp(path,"/")){
  if(flags&SF_RW2_WRITE)return SF_INVALID;
  Sfrw2Inode root;
  int r=sf_rw2_inode_get(s,SF_RW2_ROOT_INO,&root);
  if(r)return r;
  if(!allowed(&root,uid,4))return SF_DENIED;
  *out=SF_RW2_ROOT_INO;
  return 0;
 }
 char name[SF_RW2_NAME_MAX+1];
 uint32_t parent=0;
 int r=sf_rw2_resolve(s,path,&parent,name);
 if(r)return r;
 Sfrw2Inode pi;
 r=sf_rw2_inode_get(s,parent,&pi);
 if(r)return r;
 if(!allowed(&pi,uid,1))return SF_DENIED;
 uint32_t ino=0;uint8_t type=0;
 r=sf_rw2_dir_find(s,parent,name,&ino,&type);
 if(r)return r;
 Sfrw2Inode in;
 r=sf_rw2_inode_get(s,ino,&in);
 if(r)return r;
 if(flags&SF_RW2_READ)if(!allowed(&in,uid,4))return SF_DENIED;
 if(flags&SF_RW2_WRITE){
  if(inode_type(&in)!=SF_RW2_ENTRY_FILE)return SF_INVALID;
  if(!allowed(&in,uid,2))return SF_DENIED;
 }
 *out=ino;
 return 0;
}

int sf_rw2_create(Sfrw2*s,const char*path,uint32_t uid,uint16_t mode){
 if(!s||!s->mounted)return SF_DEVICE_GONE;
 char name[SF_RW2_NAME_MAX+1];
 uint32_t parent=0;
 int r=sf_rw2_resolve(s,path,&parent,name);
 if(r)return r;
 r=sf_rw2_tx_begin(s);
 if(r)return r;
 Sfrw2Inode pi;
 if((r=sf_rw2_inode_get(s,parent,&pi)))return finish(s,r);
 if(!allowed(&pi,uid,3))return finish(s,SF_DENIED);
 uint32_t existing=0;uint8_t et=0;
 r=sf_rw2_dir_find(s,parent,name,&existing,&et);
 if(!r)return finish(s,SF_BAD_FORMAT);
 if(r!=SF_NOT_FOUND)return finish(s,r);
 uint32_t ino=0;
 if((r=sf_rw2_inode_alloc(s,group_of(parent),&ino)))return finish(s,r);
 Sfrw2Inode in;
 memset(&in,0,sizeof(in));
 in.mode=SF_RW2_TYPE_FILE|(mode&SF_RW2_PERM_MASK);
 in.links=1;in.uid=uid;in.gid=uid;
 if((r=sf_rw2_inode_put(s,ino,&in)))return finish(s,r);
 if((r=sf_rw2_dir_insert(s,parent,name,ino,SF_RW2_ENTRY_FILE)))return finish(s,r);
 return finish(s,0);
}

int sf_rw2_mkdir(Sfrw2*s,const char*path,uint32_t uid,uint16_t mode){
 if(!s||!s->mounted)return SF_DEVICE_GONE;
 char name[SF_RW2_NAME_MAX+1];
 uint32_t parent=0;
 int r=sf_rw2_resolve(s,path,&parent,name);
 if(r)return r;
 r=sf_rw2_tx_begin(s);
 if(r)return r;
 Sfrw2Inode pi;
 if((r=sf_rw2_inode_get(s,parent,&pi)))return finish(s,r);
 if(!allowed(&pi,uid,3))return finish(s,SF_DENIED);
 uint32_t existing=0;uint8_t et=0;
 r=sf_rw2_dir_find(s,parent,name,&existing,&et);
 if(!r)return finish(s,SF_BAD_FORMAT);
 if(r!=SF_NOT_FOUND)return finish(s,r);
 uint32_t ino=0;
 if((r=sf_rw2_inode_alloc(s,group_of(parent),&ino)))return finish(s,r);
 uint32_t start=0,count=0;
 if((r=sf_rw2_alloc(s,group_of(ino),1,&start,&count)))return finish(s,r);
 Sfrw2NodeHeader h;
 memset(&h,0,sizeof(h));
 h.level=0;
 memset(s->scratch,0,SF_RW2_BLOCK_BYTES);
 memcpy(s->scratch,&h,sizeof(h));
 h.crc=sf_rw2_crc32c(0,s->scratch,SF_RW2_BLOCK_BYTES);
 memcpy(s->scratch,&h,sizeof(h));
 if((r=sf_rw2_dev_write(s,start,s->scratch)))return finish(s,r);
 Sfrw2Inode in;
 memset(&in,0,sizeof(in));
 in.mode=SF_RW2_TYPE_DIR|(mode&SF_RW2_PERM_MASK);
 in.links=2;in.uid=uid;in.gid=uid;
 in.blocks=count;
 in.dir_root=start;in.dir_depth=0;
 if((r=sf_rw2_inode_put(s,ino,&in)))return finish(s,r);
 if((r=sf_rw2_dir_insert(s,parent,name,ino,SF_RW2_ENTRY_DIR)))return finish(s,r);
 if(sf_rw2_inode_get(s,parent,&pi))return finish(s,SF_BAD_FORMAT);
 pi.links++;
 if((r=sf_rw2_inode_put(s,parent,&pi)))return finish(s,r);
 return finish(s,0);
}

int sf_rw2_stat(Sfrw2*s,uint32_t ino,Sfrw2Stat*out){
 if(!s||!s->mounted||!out)return SF_INVALID;
 Sfrw2Inode in;
 int r=sf_rw2_inode_get(s,ino,&in);
 if(r)return r;
 out->inode=ino;out->mode=in.mode;out->uid=in.uid;out->gid=in.gid;
 out->links=in.links;out->blocks=in.blocks;out->size=in.size;
 return 0;
}

typedef struct {
 Sfrw2* fs;
 uint32_t target,index;
 char name[SF_RW2_NAME_MAX+1];
 uint32_t ino;
 uint8_t type;
 int found;
} DirIter;
static int dir_iterate(Sfrw2*s,uint32_t block,uint8_t level,DirIter*it){
 uint8_t*data=sf_rw2_cache_block(s,SF_RW2_CACHE_DIR,block);
 if(!data)return SF_BAD_FORMAT;
 Sfrw2NodeHeader h;
 memcpy(&h,data,sizeof(h));
 if(h.level!=level)return SF_BAD_FORMAT;
 if(level==0){
  if(h.count>SF_RW2_DIR_ENTRIES_MAX)return SF_BAD_FORMAT;
  for(uint32_t i=0;i<h.count;i++){
   if(it->index==it->target){
    Sfrw2DirEntry e;
    memcpy(&e,data+sizeof(h)+i*SF_RW2_DIR_ENTRY_BYTES,sizeof(e));
    uint32_t len=e.name_len<=SF_RW2_NAME_MAX?e.name_len:SF_RW2_NAME_MAX;
    memcpy(it->name,e.name,len);it->name[len]=0;
    it->ino=e.ino;it->type=e.type;it->found=1;
    return 0;
   }
   it->index++;
  }
  return 0;
 }
 if(h.count>SF_RW2_DIR_ENTRIES_MAX)return SF_BAD_FORMAT;
 for(uint32_t i=0;i<h.count;i++){
  Sfrw2DirKey k;
  memcpy(&k,data+sizeof(h)+i*SF_RW2_DIR_ENTRY_BYTES,sizeof(k));
  int r=dir_iterate(s,k.child,(uint8_t)(level-1),it);
  if(r)return r;
  if(it->found)return 0;
 }
 return 0;
}
int sf_rw2_readdir(Sfrw2*s,uint32_t ino,uint32_t uid,uint32_t index,char name[SF_RW2_NAME_MAX+1],
                   uint32_t*out_ino,uint8_t*out_type){
 if(!s||!s->mounted||!name)return SF_INVALID;
 Sfrw2Inode in;
 int r=sf_rw2_inode_get(s,ino,&in);
 if(r)return r;
 if(inode_type(&in)!=SF_RW2_ENTRY_DIR)return SF_INVALID;
 if(!allowed(&in,uid,4))return SF_DENIED;
 if((uint64_t)in.dir_root>=s->total_blocks||in.dir_depth>4)return SF_BAD_FORMAT;
 DirIter it;
 memset(&it,0,sizeof(it));
 it.fs=s;it.target=index;
 r=dir_iterate(s,(uint32_t)in.dir_root,in.dir_depth,&it);
 if(r)return r;
 if(!it.found)return SF_NOT_FOUND;
 memcpy(name,it.name,strlen(it.name)+1);
 if(out_ino)*out_ino=it.ino;
 if(out_type)*out_type=it.type;
 return 0;
}

long sf_rw2_read(Sfrw2*s,uint32_t ino,uint32_t uid,uint64_t offset,void*buf,size_t bytes){
 if(!s||!s->mounted||!buf)return SF_INVALID;
 Sfrw2Inode in;
 int r=sf_rw2_inode_get(s,ino,&in);
 if(r)return r;
 if(inode_type(&in)!=SF_RW2_ENTRY_FILE)return SF_INVALID;
 if(!allowed(&in,uid,4))return SF_DENIED;
 if(offset>=in.size)return 0;
 if(bytes>in.size-offset)bytes=(size_t)(in.size-offset);
 uint8_t*out=(uint8_t*)buf;
 size_t done=0;
 while(done<bytes){
  uint64_t pos=offset+done;
  uint32_t logical=(uint32_t)(pos/SF_RW2_BLOCK_BYTES);
  uint32_t inblock=(uint32_t)(pos%SF_RW2_BLOCK_BYTES);
  uint32_t phys=0;
  int m=map_block(s,&in,logical,&phys);
  size_t take=SF_RW2_BLOCK_BYTES-inblock;
  if(take>bytes-done)take=bytes-done;
  if(m){
   memset(out+done,0,take);
  }else{
   if(sf_rw2_dev_read(s,phys,s->scratch))return SF_DEVICE_GONE;
   memcpy(out+done,s->scratch+inblock,take);
  }
  done+=take;
 }
 return (long)done;
}

long sf_rw2_write(Sfrw2*s,uint32_t ino,uint32_t uid,uint64_t offset,const void*buf,size_t bytes){
 if(!s||!s->mounted||!buf)return SF_INVALID;
 if(!bytes)return 0;
 Sfrw2Inode in;
 int r=sf_rw2_inode_get(s,ino,&in);
 if(r)return r;
 if(inode_type(&in)!=SF_RW2_ENTRY_FILE)return SF_INVALID;
 if(!allowed(&in,uid,2))return SF_DENIED;
 if(offset+bytes<offset)return SF_INVALID;
 if((offset+bytes)/SF_RW2_BLOCK_BYTES>=SF_RW2_MAX_BLOCKS)return SF_INVALID;
 r=sf_rw2_tx_begin(s);
 if(r)return r;
 const uint8_t*input=(const uint8_t*)buf;
 uint64_t old_size=in.size;
 /* 越过 EOF 写入时，旧 EOF 与新偏移之间必须读出零，而不是块内残留数据。
    间隙可能跨多个块：中间块未映射（读出零），只需清零旧 EOF 所在块尾部；
    写起点所在块若与旧 EOF 同块，也在本步骤内完成清零。 */
 if(offset>old_size){
  uint32_t eof_logical=(uint32_t)(old_size/SF_RW2_BLOCK_BYTES);
  uint32_t eof_off=(uint32_t)(old_size%SF_RW2_BLOCK_BYTES);
  if(eof_off){
   uint32_t phys=0;
   int m=map_block(s,&in,eof_logical,&phys);
   if(m==0){
    if(sf_rw2_dev_read(s,phys,s->scratch))return finish(s,SF_DEVICE_GONE);
    memset(s->scratch+eof_off,0,SF_RW2_BLOCK_BYTES-eof_off);
    if(sf_rw2_dev_write(s,phys,s->scratch))return finish(s,SF_DEVICE_GONE);
   }else if(m!=SF_NOT_FOUND){
    return finish(s,m);
   }
  }
 }
 size_t done=0;
 while(done<bytes){
  uint64_t pos=offset+done;
  uint32_t logical=(uint32_t)(pos/SF_RW2_BLOCK_BYTES);
  uint32_t inblock=(uint32_t)(pos%SF_RW2_BLOCK_BYTES);
  size_t take=SF_RW2_BLOCK_BYTES-inblock;
  if(take>bytes-done)take=bytes-done;
  uint32_t phys=0;
  int m=map_block(s,&in,logical,&phys);
  int fresh=0;
  if(m==SF_NOT_FOUND){
   uint32_t remain=(uint32_t)((bytes-done+inblock+SF_RW2_BLOCK_BYTES-1)/SF_RW2_BLOCK_BYTES);
   uint32_t want=remain>64?64:remain;
   uint32_t start=0,count=0;
   r=sf_rw2_alloc(s,group_of(ino),want,&start,&count);
   if(r)return finish(s,r);
   r=sf_rw2_extent_add(s,&in,group_of(ino),logical,start,count);
   if(r)return finish(s,r);
   in.blocks+=count;
   phys=start;fresh=1;
  }else if(m<0){
   return finish(s,m);
  }
  if(fresh||inblock||take<SF_RW2_BLOCK_BYTES){
   if(!fresh){
    if(sf_rw2_dev_read(s,phys,s->scratch))return finish(s,SF_DEVICE_GONE);
   }else{
    memset(s->scratch,0,SF_RW2_BLOCK_BYTES);
   }
   memcpy(s->scratch+inblock,input+done,take);
   if(sf_rw2_dev_write(s,phys,s->scratch))return finish(s,SF_DEVICE_GONE);
  }else if(sf_rw2_dev_write(s,phys,input+done)){
   return finish(s,SF_DEVICE_GONE);
  }
  s->data_written=1;
  done+=take;
 }
 if(offset+bytes>in.size)in.size=offset+bytes;
 if((r=sf_rw2_inode_put(s,ino,&in)))return finish(s,r);
 r=finish(s,0);
 return r?r:(long)done;
}

int sf_rw2_truncate(Sfrw2*s,uint32_t ino,uint32_t uid,uint64_t size){
 if(!s||!s->mounted)return SF_DEVICE_GONE;
 Sfrw2Inode in;
 int r=sf_rw2_inode_get(s,ino,&in);
 if(r)return r;
 if(inode_type(&in)!=SF_RW2_ENTRY_FILE)return SF_INVALID;
 if(!allowed(&in,uid,2))return SF_DENIED;
 if((uint64_t)(size/SF_RW2_BLOCK_BYTES)>=SF_RW2_MAX_BLOCKS)return SF_INVALID;
 if((r=sf_rw2_tx_begin(s)))return r;
 uint32_t keep=(uint32_t)((size+SF_RW2_BLOCK_BYTES-1)/SF_RW2_BLOCK_BYTES);
 uint32_t kept=0;
 uint64_t old_size=in.size;
 /* 扩展时旧 EOF 所在块内 [旧大小, 新大小) 必须读出零。 */
 if(size>old_size&&(old_size%SF_RW2_BLOCK_BYTES)){
  uint32_t logical=(uint32_t)(old_size/SF_RW2_BLOCK_BYTES);
  uint32_t phys=0;
  if(map_block(s,&in,logical,&phys)==0){
   if(sf_rw2_dev_read(s,phys,s->scratch))return finish(s,SF_DEVICE_GONE);
   uint32_t from=(uint32_t)(old_size%SF_RW2_BLOCK_BYTES);
   uint32_t upto=(size/SF_RW2_BLOCK_BYTES==logical)
                   ?(uint32_t)(size%SF_RW2_BLOCK_BYTES):SF_RW2_BLOCK_BYTES;
   if(upto>from){
    memset(s->scratch+from,0,upto-from);
    if(sf_rw2_dev_write(s,phys,s->scratch))return finish(s,SF_DEVICE_GONE);
   }
  }
 }
 if((r=sf_rw2_extent_truncate(s,&in,keep,&kept)))return finish(s,r);
 Sfrw2Extent*list=0;uint32_t n=0;
 if((r=sf_rw2_extents(s,&in,&list,&n)))return finish(s,r);
 uint32_t blocks=0;
 for(uint32_t i=0;i<n;i++)blocks+=list[i].count;
 in.blocks=blocks;
 in.size=size;
 if((r=sf_rw2_inode_put(s,ino,&in)))return finish(s,r);
 return finish(s,0);
}

static int free_dir_tree(Sfrw2*s,uint32_t block,uint8_t level){
 uint8_t*data=sf_rw2_cache_block(s,SF_RW2_CACHE_DIR,block);
 if(!data)return SF_BAD_FORMAT;
 Sfrw2NodeHeader h;
 memcpy(&h,data,sizeof(h));
 if(h.level!=level)return SF_BAD_FORMAT;
 if(level)for(uint32_t i=0;i<h.count;i++){
  Sfrw2DirKey k;
  memcpy(&k,data+sizeof(h)+i*SF_RW2_DIR_ENTRY_BYTES,sizeof(k));
  int r=free_dir_tree(s,k.child,(uint8_t)(level-1));
  if(r)return r;
 }
 return sf_rw2_free(s,block,1);
}
static int drop_inode(Sfrw2*s,uint32_t ino,Sfrw2Inode*in){
 int r=0;
 if(inode_type(in)==SF_RW2_ENTRY_DIR){
  if((r=free_dir_tree(s,(uint32_t)in->dir_root,in->dir_depth)))return r;
 }else{
  uint32_t kept=0;
  if((r=sf_rw2_extent_truncate(s,in,0,&kept)))return r;
  if((in->flags&SF_RW2_INODE_EXTENTS_TREE)&&(r=sf_rw2_extent_free_tree(s,in)))return r;
 }
 return sf_rw2_inode_release(s,ino);
}
int sf_rw2_unlink(Sfrw2*s,const char*path,uint32_t uid){
 if(!s||!s->mounted)return SF_DEVICE_GONE;
 char name[SF_RW2_NAME_MAX+1];
 uint32_t parent=0;
 int r=sf_rw2_resolve(s,path,&parent,name);
 if(r)return r;
 if((r=sf_rw2_tx_begin(s)))return r;
 Sfrw2Inode pi;
 if((r=sf_rw2_inode_get(s,parent,&pi)))return finish(s,r);
 if(!allowed(&pi,uid,3))return finish(s,SF_DENIED);
 uint32_t ino=0;uint8_t type=0;
 if((r=sf_rw2_dir_find(s,parent,name,&ino,&type)))return finish(s,r);
 if(type!=SF_RW2_ENTRY_FILE)return finish(s,SF_INVALID);
 if((r=sf_rw2_dir_delete(s,parent,name)))return finish(s,r);
 Sfrw2Inode in;
 if((r=sf_rw2_inode_get(s,ino,&in)))return finish(s,r);
 if(in.links>1){
  in.links--;
  if((r=sf_rw2_inode_put(s,ino,&in)))return finish(s,r);
 }else{
  if((r=drop_inode(s,ino,&in)))return finish(s,r);
 }
 return finish(s,0);
}
int sf_rw2_rmdir(Sfrw2*s,const char*path,uint32_t uid){
 if(!s||!s->mounted)return SF_DEVICE_GONE;
 char name[SF_RW2_NAME_MAX+1];
 uint32_t parent=0;
 int r=sf_rw2_resolve(s,path,&parent,name);
 if(r)return r;
 if(!strcmp(name,".")||!strcmp(name,".."))return SF_INVALID;
 if((r=sf_rw2_tx_begin(s)))return r;
 Sfrw2Inode pi;
 if((r=sf_rw2_inode_get(s,parent,&pi)))return finish(s,r);
 if(!allowed(&pi,uid,3))return finish(s,SF_DENIED);
 uint32_t ino=0;uint8_t type=0;
 if((r=sf_rw2_dir_find(s,parent,name,&ino,&type)))return finish(s,r);
 if(type!=SF_RW2_ENTRY_DIR)return finish(s,SF_INVALID);
 if(ino==SF_RW2_ROOT_INO)return finish(s,SF_INVALID);
 int empty=sf_rw2_dir_empty(s,ino);
 if(empty<0)return finish(s,empty);
 if(empty)return finish(s,SF_INVALID);
 if((r=sf_rw2_dir_delete(s,parent,name)))return finish(s,r);
 Sfrw2Inode in;
 if((r=sf_rw2_inode_get(s,ino,&in)))return finish(s,r);
 if((r=drop_inode(s,ino,&in)))return finish(s,r);
 if(pi.links>0)pi.links--;
 if((r=sf_rw2_inode_put(s,parent,&pi)))return finish(s,r);
 return finish(s,0);
}
int sf_rw2_rename(Sfrw2*s,const char*from,const char*to,uint32_t uid){
 if(!s||!s->mounted)return SF_DEVICE_GONE;
 size_t flen=strlen(from),tlen=strlen(to);
 if(flen<tlen&&!strncmp(from,to,flen)&&to[flen]=='/')return SF_INVALID;
 char sname[SF_RW2_NAME_MAX+1],dname[SF_RW2_NAME_MAX+1];
 uint32_t sparent=0,dparent=0;
 int r=sf_rw2_resolve(s,from,&sparent,sname);
 if(r)return r;
 r=sf_rw2_resolve(s,to,&dparent,dname);
 if(r)return r;
 if((r=sf_rw2_tx_begin(s)))return r;
 Sfrw2Inode sp,dp;
 if((r=sf_rw2_inode_get(s,sparent,&sp)))return finish(s,r);
 if((r=sf_rw2_inode_get(s,dparent,&dp)))return finish(s,r);
 if(!allowed(&sp,uid,3)||!allowed(&dp,uid,3))return finish(s,SF_DENIED);
 uint32_t ino=0;uint8_t type=0;
 if((r=sf_rw2_dir_find(s,sparent,sname,&ino,&type)))return finish(s,r);
 uint32_t other=0;uint8_t ot=0;
 r=sf_rw2_dir_find(s,dparent,dname,&other,&ot);
 if(!r)return finish(s,SF_BAD_FORMAT);
 if(r!=SF_NOT_FOUND)return finish(s,r);
 if(type==SF_RW2_ENTRY_DIR&&sparent!=dparent){
  if(sp.links>0)sp.links--;
  dp.links++;
  if((r=sf_rw2_inode_put(s,sparent,&sp)))return finish(s,r);
  if((r=sf_rw2_inode_put(s,dparent,&dp)))return finish(s,r);
 }
 if((r=sf_rw2_dir_insert(s,dparent,dname,ino,type)))return finish(s,r);
 if((r=sf_rw2_dir_delete(s,sparent,sname)))return finish(s,r);
 return finish(s,0);
}
int sf_rw2_link(Sfrw2*s,const char*from,const char*to,uint32_t uid){
 if(!s||!s->mounted)return SF_DEVICE_GONE;
 char sname[SF_RW2_NAME_MAX+1],dname[SF_RW2_NAME_MAX+1];
 uint32_t sparent=0,dparent=0;
 int r=sf_rw2_resolve(s,from,&sparent,sname);
 if(r)return r;
 r=sf_rw2_resolve(s,to,&dparent,dname);
 if(r)return r;
 if((r=sf_rw2_tx_begin(s)))return r;
 Sfrw2Inode dp;
 if((r=sf_rw2_inode_get(s,dparent,&dp)))return finish(s,r);
 if(!allowed(&dp,uid,3))return finish(s,SF_DENIED);
 uint32_t ino=0;uint8_t type=0;
 if((r=sf_rw2_dir_find(s,sparent,sname,&ino,&type)))return finish(s,r);
 if(type!=SF_RW2_ENTRY_FILE)return finish(s,SF_INVALID);
 uint32_t other=0;uint8_t ot=0;
 r=sf_rw2_dir_find(s,dparent,dname,&other,&ot);
 if(!r)return finish(s,SF_BAD_FORMAT);
 if(r!=SF_NOT_FOUND)return finish(s,r);
 Sfrw2Inode in;
 if((r=sf_rw2_inode_get(s,ino,&in)))return finish(s,r);
 in.links++;
 if((r=sf_rw2_inode_put(s,ino,&in)))return finish(s,r);
 if((r=sf_rw2_dir_insert(s,dparent,dname,ino,SF_RW2_ENTRY_FILE)))return finish(s,r);
 return finish(s,0);
}
int sf_rw2_chmod(Sfrw2*s,uint32_t ino,uint32_t uid,uint16_t mode){
 if(!s||!s->mounted)return SF_DEVICE_GONE;
 Sfrw2Inode in;
 int r=sf_rw2_inode_get(s,ino,&in);
 if(r)return r;
 if(uid!=0&&uid!=in.uid)return SF_DENIED;
 if((r=sf_rw2_tx_begin(s)))return r;
 in.mode=(uint16_t)((in.mode&SF_RW2_TYPE_MASK)|(mode&SF_RW2_PERM_MASK));
 if((r=sf_rw2_inode_put(s,ino,&in)))return finish(s,r);
 return finish(s,0);
}
int sf_rw2_fsync(Sfrw2*s){
 if(!s||!s->mounted)return SF_DEVICE_GONE;
 return 0;
}
uint32_t sf_rw2_footprint(void){
 return (uint32_t)sizeof(Sfrw2);
}
_Static_assert(sizeof(Sfrw2)<=512u*1024u,"sfrw2 mount state exceeds 512 KiB budget");
