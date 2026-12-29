/* Linux 系统调用探针：验证翻译器支持的调用、虚拟设备与拒绝策略。
 * 通过时打印 "LINUX SYSCALL PROBE PASSED"；任一失败以非零退出。 */
#include "linux_raw.h"

static void check(int *failures,int condition,const char *name){
 if(condition)return;
 lx_puts("PROBE FAIL ");
 lx_puts(name);
 lx_puts("\n");
 (*failures)++;
}

static int directory_has(void *buffer,long bytes,const char *want){
 long offset=0;
 while(offset<bytes){
  LxDirent64 *entry=(LxDirent64*)((char*)buffer+offset);
  if(!entry->d_reclen)return 0;
  if(lx_same((char*)buffer+offset+LX_DIRENT_NAME_OFF,want))return 1;
  offset+=entry->d_reclen;
 }
 return 0;
}

static long fd_ctl(long fd,long cmd,long arg){return lx_raw(LX_SYS_FCNTL,fd,cmd,arg,0,0,0);}
static long fd_dup(long fd){return lx_raw(LX_SYS_DUP,fd,0,0,0,0,0);}
static long fd_drop(long fd){return lx_raw(LX_SYS_CLOSE,fd,0,0,0,0,0);}

static void probe_fd_limits(int *failures){
 enum { cap=32,clo=1 };
 int before=*failures,restore=0,p[2]={-1,-1};
 long saved=-1,original=fd_ctl(0,LX_F_GETFD,0),base,alias,fill;
 LxRlimit limit={0,0};
 check(failures,lx_raw(LX_SYS_PRLIMIT64,0,LX_RLIMIT_NOFILE,0,(long)&limit,0,0)==0&&
       limit.cur==cap&&limit.max==cap,"fd soft/hard limit");
 check(failures,lx_raw(LX_SYS_PRLIMIT64,0,LX_RLIMIT_NOFILE,(long)&limit,0,0,0)==-LX_EPERM,"prlimit64 raise");
 /* Only touch otherwise-empty probe slots; stdout/stderr are never destinations. */
 if(original<0||fd_ctl(1,LX_F_GETFD,0)<0||fd_ctl(2,LX_F_GETFD,0)<0){
  check(failures,0,"fd standard descriptors");return;
 }
 for(int n=3;n<cap;n++)if(fd_ctl(n,LX_F_GETFD,0)!=-LX_EBADF){
  check(failures,0,"fd unexpected initial slot");return;
 }
#define FD_NEED(ok,label) do { if(!(ok)){check(failures,0,label);goto cleanup;} } while(0)
 base=lx_raw(LX_SYS_OPEN,(long)"/dev/zero",LX_O_RDWR|LX_O_CLOEXEC,0,0,0,0);
 FD_NEED(base==3&&fd_ctl(base,LX_F_GETFD,0)==clo,"fd open cloexec");
 const int cmds[]={LX_F_DUPFD,LX_F_DUPFD_CLOEXEC};
 for(unsigned i=0;i<sizeof(cmds)/sizeof(cmds[0]);i++){
  FD_NEED(fd_ctl(base,cmds[i],-1)==-LX_EINVAL&&fd_ctl(base,cmds[i],cap)==-LX_EINVAL&&
          fd_ctl(base,cmds[i],0x10000000aLL)==-LX_EINVAL,"fd minimum range");
 }
 FD_NEED(fd_ctl(base,LX_F_DUPFD,cap-1)==cap-1&&fd_ctl(cap-1,LX_F_GETFD,0)==0&&
         fd_ctl(base,LX_F_DUPFD_CLOEXEC,cap-1)==-LX_EMFILE,"fd last with lower holes");
 alias=fd_ctl(base,LX_F_DUPFD_CLOEXEC,10);
 FD_NEED(alias==10&&fd_ctl(alias,LX_F_GETFD,0)==clo&&fd_ctl(base,LX_F_DUPFD,10)==11,"fd skip occupied");
 FD_NEED(fd_ctl(base,LX_F_SETFD,0)==0&&fd_ctl(base,LX_F_GETFD,0)==0&&
         fd_ctl(alias,LX_F_GETFD,0)==clo&&fd_ctl(alias,LX_F_GETFL,0)==LX_O_RDWR&&
         fd_ctl(base,LX_F_GETFL,0)==LX_O_RDWR,"fd descriptor flags separate from access");
 FD_NEED(lx_raw(LX_SYS_DUP2,alias,alias,0,0,0,0)==alias&&fd_ctl(alias,LX_F_GETFD,0)==clo&&
         lx_raw(LX_SYS_DUP3,alias,alias,0,0,0,0)==-LX_EINVAL,"fd self duplication");
 FD_NEED(lx_raw(LX_SYS_DUP3,base,11,LX_O_CLOEXEC,0,0,0)==11&&fd_ctl(11,LX_F_GETFD,0)==clo&&
         lx_raw(LX_SYS_DUP2,alias,11,0,0,0,0)==11&&fd_ctl(11,LX_F_GETFD,0)==0&&
         fd_ctl(alias,LX_F_GETFD,0)==clo,"fd replacement flags");
 FD_NEED(fd_ctl(base,LX_F_SETFD,clo)==0&&fd_ctl(base,LX_F_GETFD,0)==clo&&
         fd_ctl(11,LX_F_GETFD,0)==0&&fd_dup(base)==4&&fd_ctl(4,LX_F_GETFD,0)==0,"fd dup clears cloexec");

 saved=fd_dup(0);FD_NEED(saved==5,"fd save stdin");
 restore=1;
 FD_NEED(fd_drop(0)==0&&lx_raw(LX_SYS_OPEN,(long)"/dev/null",LX_O_RDONLY,0,0,0,0)==0,"fd open reuses zero");
 FD_NEED(fd_drop(0)==0&&fd_dup(alias)==0&&fd_ctl(0,LX_F_GETFD,0)==0,"fd dup reuses zero");
 FD_NEED(fd_drop(0)==0&&lx_raw(LX_SYS_PIPE2,(long)p,LX_O_CLOEXEC,0,0,0,0)==0&&
         p[0]==0&&p[1]==6&&fd_ctl(p[0],LX_F_GETFD,0)==clo&&fd_ctl(p[1],LX_F_GETFD,0)==clo,"fd pipe endpoints");
 FD_NEED(fd_ctl(p[0],LX_F_SETFD,0)==0&&fd_ctl(p[0],LX_F_GETFD,0)==0&&fd_ctl(p[1],LX_F_GETFD,0)==clo&&
         fd_drop(p[0])==0&&fd_drop(p[1])==0&&fd_ctl(0,LX_F_GETFD,0)==-LX_EBADF&&
         fd_ctl(6,LX_F_GETFD,0)==-LX_EBADF,"fd pipe flags and close");
 FD_NEED(lx_raw(LX_SYS_DUP2,saved,0,0,0,0,0)==0&&fd_ctl(0,LX_F_SETFD,original)==0&&
         fd_ctl(0,LX_F_GETFD,0)==original,"fd restore stdin");
 restore=0;

 for(int n=3;n<cap;n++){
  fill=fd_ctl(n,LX_F_GETFD,0);
  FD_NEED(fill>=0||(fill==-LX_EBADF&&fd_dup(base)==n),"fd fill lowest hole");
 }
 FD_NEED(fd_dup(base)==-LX_EMFILE&&fd_ctl(base,LX_F_DUPFD,0)==-LX_EMFILE&&
         lx_raw(LX_SYS_OPEN,(long)"/dev/null",LX_O_RDONLY,0,0,0,0)==-LX_EMFILE,"fd full table");
 LxStat st;
 FD_NEED(lx_raw(LX_SYS_NEWFSTATAT,LX_AT_FDCWD,(long)"dev/zero",(long)&st,0,0,0)==0&&
         st.st_rdev==0x0105,"device stat without spare descriptor");
 FD_NEED(fd_drop(cap-1)==0,"fd free last slot");
 p[0]=p[1]=-1;
 FD_NEED(lx_raw(LX_SYS_PIPE2,(long)p,LX_O_CLOEXEC,0,0,0,0)==-LX_EMFILE&&p[0]==-1&&p[1]==-1&&
         fd_ctl(cap-1,LX_F_GETFD,0)==-LX_EBADF&&fd_dup(base)==cap-1,"fd failed pipe rolls back last slot");
cleanup:
 if(restore)check(failures,lx_raw(LX_SYS_DUP2,saved,0,0,0,0,0)==0&&
                  fd_ctl(0,LX_F_SETFD,original)==0&&fd_ctl(0,LX_F_GETFD,0)==original,"fd cleanup restore stdin");
 for(int n=3;n<cap;n++)if(fd_ctl(n,LX_F_GETFD,0)!=-LX_EBADF)
  check(failures,fd_drop(n)==0&&fd_ctl(n,LX_F_GETFD,0)==-LX_EBADF,"fd cleanup slot");
 if(before==*failures)lx_puts("LINUX FD LIMITS PASSED\n");
#undef FD_NEED
}

static void probe_devices(int *failures){
 int before=*failures;
 char data[4097];
 LxStat st;
 long fd=lx_raw(LX_SYS_OPENAT,LX_AT_FDCWD,(long)"/dev/null",LX_O_RDWR,0,0,0);
 check(failures,fd>=3,"null open");
 if(fd>=3){
  data[0]='n';
  check(failures,lx_raw(LX_SYS_READ,fd,(long)data,1,0,0,0)==0&&data[0]=='n',"null eof");
  check(failures,lx_write(fd,data,1)==1,"null discard");
  check(failures,lx_raw(LX_SYS_FSTAT,fd,(long)&st,0,0,0,0)==0&&
        (st.st_mode&LX_S_IFMT)==LX_S_IFCHR&&st.st_rdev==0x0103,"null stat");
  check(failures,lx_raw(LX_SYS_IOCTL,fd,LX_TIOCGWINSZ,(long)data,0,0,0)==-LX_ENOTTY,"null not tty");
  check(failures,lx_raw(LX_SYS_OPENAT,fd,(long)"dev/zero",LX_O_RDONLY,0,0,0)==-LX_ENOTDIR,"null dirfd");
  check(failures,lx_raw(LX_SYS_CLOSE,fd,0,0,0,0,0)==0,"null close");
 }
 fd=lx_raw(LX_SYS_OPEN,(long)"dev/zero",LX_O_RDONLY,0,0,0,0);
 check(failures,fd>=3,"zero open");
 if(fd>=3){
  for(unsigned i=0;i<sizeof(data);i++)data[i]='z';
  long n=lx_raw(LX_SYS_READ,fd,(long)data,sizeof(data),0,0,0);
  unsigned i=0;
  while(i<4096&&!data[i])i++;
  check(failures,n==4096&&i==4096&&data[i]=='z',"zero bounded read");
  check(failures,lx_write(fd,data,1)==-LX_EBADF,"zero readonly");
  LxIovec empty={0,0};
  check(failures,lx_raw(LX_SYS_WRITEV,fd,(long)&empty,1,0,0,0)==-LX_EBADF,"zero empty writev direction");
  check(failures,lx_raw(LX_SYS_READV,fd,0,0,0,0,0)==0,"zero empty readv");
  check(failures,lx_raw(LX_SYS_READV,fd,0,1,0,0,0)==-LX_EFAULT,"zero missing readv");
  check(failures,lx_raw(LX_SYS_READV,fd,0,LX_IOV_MAX+1,0,0,0)==-LX_EINVAL,"zero iov limit");
  check(failures,lx_raw(LX_SYS_LSEEK,fd,9,LX_SEEK_SET,0,0,0)==0,"zero seek");
  LxPollfd p={(int)fd,LX_POLLIN,0};
  check(failures,lx_raw(LX_SYS_POLL,(long)&p,1,0,0,0,0)==1&&p.revents==LX_POLLIN,"zero poll");
  long copy=lx_raw(LX_SYS_DUP,fd,0,0,0,0,0);
  check(failures,copy>=3&&copy!=fd,"zero dup");
  lx_raw(LX_SYS_CLOSE,fd,0,0,0,0,0);
  check(failures,lx_raw(LX_SYS_READ,fd,(long)data,1,0,0,0)==-LX_EBADF,"zero closed");
  check(failures,lx_raw(LX_SYS_READV,fd,0,0,0,0,0)==-LX_EBADF,"closed empty readv");
  if(copy>=3){
   data[0]=data[1]=data[2]='x';
   LxIovec vec[2]={{(uint64_t)data,1},{(uint64_t)(data+2),1}};
   check(failures,lx_raw(LX_SYS_READV,copy,(long)vec,2,0,0,0)==2&&
         !data[0]&&data[1]=='x'&&!data[2],"zero dup readv");
   check(failures,lx_write(copy,data,1)==-LX_EBADF,"zero dup mode");
   lx_raw(LX_SYS_CLOSE,copy,0,0,0,0,0);
  }
 }
 fd=lx_raw(LX_SYS_OPEN,(long)"/dev/zero",LX_O_WRONLY,0,0,0,0);
 check(failures,fd>=3,"zero write open");
 if(fd>=3){
  check(failures,lx_raw(LX_SYS_FCNTL,fd,LX_F_GETFL,0,0,0,0)==LX_O_WRONLY,"zero access");
  check(failures,lx_raw(LX_SYS_READ,fd,(long)data,1,0,0,0)==-LX_EBADF,"zero writeonly");
  check(failures,lx_raw(LX_SYS_READV,fd,0,0,0,0,0)==-LX_EBADF,"zero empty readv direction");
  check(failures,lx_raw(LX_SYS_WRITEV,fd,0,1,0,0,0)==-LX_EFAULT,"zero missing writev");
  check(failures,lx_write(fd,data,sizeof(data))==(long)sizeof(data),"zero discard");
  lx_raw(LX_SYS_CLOSE,fd,0,0,0,0,0);
 }
 check(failures,lx_raw(LX_SYS_NEWFSTATAT,LX_AT_FDCWD,(long)"/dev/zero",(long)&st,0,0,0)==0&&
       (st.st_mode&LX_S_IFMT)==LX_S_IFCHR&&st.st_rdev==0x0105,"zero stat");
 check(failures,lx_raw(LX_SYS_OPEN,(long)"/dev/null",LX_O_DIRECTORY,0,0,0,0)==-LX_ENOTDIR,"null directory");
 check(failures,lx_raw(LX_SYS_OPEN,(long)"/dev/zero",LX_O_ACCMODE,0,0,0,0)==-LX_EINVAL,"zero bad mode");
 check(failures,lx_raw(LX_SYS_OPEN,(long)"/dev/null",LX_O_CREAT,0,0,0,0)==-LX_EACCES,"null create denied");
 if(before==*failures)lx_puts("LINUX NULL ZERO PASSED\n");
}

/* Probe a negative open without using any unexpected descriptor. */
static long probe_open_status(int dirfd,const char *name,int flags){
 long r=lx_raw(LX_SYS_OPENAT,dirfd,(long)name,flags,0,0,0);
 if(r>=3)lx_raw(LX_SYS_CLOSE,r,0,0,0,0,0);
 return r<0?r:0;
}

static void probe_terminal(int *failures,int etc_fd){
 enum { probe_enxio=6 }; /* Linux x86_64 ENXIO; no native ABI dependency. */
 int before=*failures;
 const char *path="/dev/console";
 char input='i';
 LxStat stdin_stat;
 LxWinsize ws={0};
 check(failures,lx_raw(LX_SYS_READ,0,(long)&input,1,0,0,0)==0&&input=='i'&&
       fd_ctl(0,LX_F_GETFL,0)==LX_O_RDONLY&&lx_write(0,&input,1)==-LX_EBADF,"stdin is read-only EOF");
 check(failures,lx_raw(LX_SYS_FSTAT,0,(long)&stdin_stat,0,0,0,0)==0&&
       (stdin_stat.st_mode&LX_S_IFMT)==LX_S_IFCHR&&stdin_stat.st_rdev==0x0103,"stdin null device");
 check(failures,lx_raw(LX_SYS_IOCTL,0,LX_TIOCGWINSZ,(long)&ws,0,0,0)==-LX_ENOTTY,"stdin not tty");
 long missing=probe_open_status(etc_fd,"dev/terminal-absent",LX_O_RDONLY);
 check(failures,missing<0&&probe_open_status(etc_fd,"dev/console",LX_O_RDONLY)==missing,"relative console stays under etc");
 check(failures,probe_open_status(-1,path,LX_O_RDONLY)==-LX_EACCES,"console absolute readonly");
 check(failures,probe_open_status(LX_AT_FDCWD,"dev/console",LX_O_RDWR)==-LX_EACCES,"console rdwr");
 check(failures,probe_open_status(LX_AT_FDCWD,path,LX_O_WRONLY|LX_O_DIRECTORY)==-LX_ENOTDIR,"console directory");
 check(failures,probe_open_status(LX_AT_FDCWD,path,LX_O_ACCMODE)==-LX_EINVAL,"console bad mode");
 check(failures,probe_open_status(LX_AT_FDCWD,path,LX_O_WRONLY|0x40000000)==-LX_EINVAL,"console bad flags");
 check(failures,probe_open_status(LX_AT_FDCWD,"/dev/tty",LX_O_RDWR)==-probe_enxio,"no controlling tty");
 check(failures,probe_open_status(-1,"dev/console",LX_O_WRONLY)==-LX_EBADF,"console bad dirfd");
 check(failures,probe_open_status(1,"dev/console",LX_O_WRONLY)==-LX_ENOTDIR,"console nondir fd");
 check(failures,lx_raw(LX_SYS_FCNTL,1,LX_F_GETFL,0,0,0,0)==LX_O_WRONLY&&
       lx_raw(LX_SYS_FCNTL,2,LX_F_GETFL,0,0,0,0)==LX_O_WRONLY,"stdio output mode");

 long fd=lx_raw(LX_SYS_OPENAT,LX_AT_FDCWD,(long)"dev/console",LX_O_WRONLY,0,0,0);
 check(failures,fd>=3,"relative console open");
 if(fd<3)return;
 /* Avoid pulling compiler-rt memset into this freestanding ELF. */
 LxStat pst,st;
 pst.st_mode=st.st_mode=0;
 pst.st_rdev=st.st_rdev=0;
 check(failures,lx_raw(LX_SYS_NEWFSTATAT,-1,(long)path,(long)&pst,0,0,0)==0&&
       (pst.st_mode&LX_S_IFMT)==LX_S_IFCHR&&pst.st_rdev==0x0501,"console path stat");
 char unused='x'; /* Request zero bytes even if a future regression accepts input. */
 check(failures,lx_raw(LX_SYS_READ,fd,(long)&unused,0,0,0,0)==-LX_EBADF,"console no read");
 check(failures,lx_raw(LX_SYS_FSTAT,fd,(long)&st,0,0,0,0)==0&&
       (st.st_mode&LX_S_IFMT)==LX_S_IFCHR&&st.st_rdev==0x0501,"console char device");
 check(failures,lx_raw(LX_SYS_IOCTL,fd,LX_TIOCGWINSZ,(long)&ws,0,0,0)==0&&
       ws.ws_col==80&&ws.ws_row==25,"console winsize");
 check(failures,lx_raw(LX_SYS_IOCTL,fd,0xdead,(long)&ws,0,0,0)==-LX_ENOTTY,"console bad ioctl");
 LxPollfd p={(int)fd,LX_POLLIN|LX_POLLOUT,0};
 check(failures,lx_raw(LX_SYS_POLL,(long)&p,1,0,0,0,0)==1&&p.revents==LX_POLLOUT,"console output ready");
 p.events=LX_POLLIN;p.revents=LX_POLLOUT;
 check(failures,lx_raw(LX_SYS_POLL,(long)&p,1,0,0,0,0)==0&&!p.revents,"console input not ready");

 long copy=lx_raw(LX_SYS_DUP,fd,0,0,0,0,0);
 check(failures,copy>=3&&copy!=fd,"console dup");
 check(failures,lx_raw(LX_SYS_CLOSE,fd,0,0,0,0,0)==0&&
       lx_raw(LX_SYS_FCNTL,fd,LX_F_GETFL,0,0,0,0)==-LX_EBADF,"console close");
 if(copy>=3&&copy!=fd){
  static const char line[]="LINUX CONSOLE WRITE OK\n";
  check(failures,lx_raw(LX_SYS_FCNTL,copy,LX_F_GETFL,0,0,0,0)==LX_O_WRONLY,"console dup mode");
  check(failures,lx_write(copy,line,sizeof(line)-1)==(long)(sizeof(line)-1),"console dup output");
  check(failures,lx_raw(LX_SYS_CLOSE,copy,0,0,0,0,0)==0,"console dup close");
 }
 if(before==*failures)lx_puts("LINUX TERMINAL ACCESS PASSED\n");
}

static void probe_mapped_range(int *failures){
 const int rw=LX_PROT_READ|LX_PROT_WRITE;
 int before=*failures;
 long addr=lx_raw(LX_SYS_MMAP,0,8193,rw,LX_MAP_PRIVATE|LX_MAP_ANONYMOUS,-1,0);
 check(failures,addr>0,"map three pages");
 if(addr<=0)return;
 check(failures,lx_raw(LX_SYS_MPROTECT,addr,12288,rw,0,0,0)==0,"rounded range");
 check(failures,lx_raw(LX_SYS_MPROTECT,addr+1,1,rw,0,0,0)==-LX_EINVAL,"mprotect alignment");
 check(failures,lx_raw(LX_SYS_MPROTECT,addr,-1,rw,0,0,0)==-LX_ENOMEM,"mprotect overflow");
 check(failures,lx_raw(LX_SYS_MPROTECT,0,4096,rw,0,0,0)==-LX_ENOMEM,"mprotect low address");
 check(failures,lx_raw(LX_SYS_MUNMAP,addr+4096,1,0,0,0,0)==0,"partial munmap");
 check(failures,lx_raw(LX_SYS_MPROTECT,addr,8193,rw,0,0,0)==-LX_ENOMEM,"hole in range");
 check(failures,lx_raw(LX_SYS_MPROTECT,addr,1,rw,0,0,0)==0&&
       lx_raw(LX_SYS_MPROTECT,addr+8192,4096,rw,0,0,0)==0,"both neighbors still mapped");
 /* The native heap can reuse the middle page for a private pipe buffer. */
 int pair[2]={-1,-1};
 long opened=lx_raw(LX_SYS_PIPE2,(long)pair,0,0,0,0,0);
 check(failures,opened==0&&lx_write(pair[1],"M",1)==1,"pipe in mapping hole");
 check(failures,lx_raw(LX_SYS_MUNMAP,addr,12288,0,0,0,0)==0,"unmap across hole");
 check(failures,lx_raw(LX_SYS_MPROTECT,addr,1,rw,0,0,0)==-LX_ENOMEM,"mprotect after munmap");
 check(failures,lx_raw(LX_SYS_MUNMAP,addr,12288,0,0,0,0)==0,"unmap empty range");
 if(!opened){
  char byte=0;
  check(failures,lx_raw(LX_SYS_READ,pair[0],(long)&byte,1,0,0,0)==1&&byte=='M',"internal pipe retained");
  check(failures,fd_drop(pair[0])==0&&fd_drop(pair[1])==0,"mapping pipe cleanup");
 }
 if(*failures==before)lx_puts("LINUX MAPPING RANGE PASSED\n");
}

static int probe(void){
 int failures=0;
 char buffer[512];

 /* 文件类：openat/read/write/fstat/lseek/newfstatat/close/getdents64 */
 const char *ordinary="etc/readme.txt";
 const int mutations[]={LX_O_WRONLY,LX_O_RDWR,LX_O_CREAT,LX_O_TRUNC,LX_O_APPEND};
 for(unsigned i=0;i<sizeof(mutations)/sizeof(*mutations);i++)
  check(&failures,probe_open_status(LX_AT_FDCWD,ordinary,mutations[i])==-LX_EROFS,"ordinary read-only policy");
 check(&failures,probe_open_status(LX_AT_FDCWD,ordinary,LX_O_ACCMODE)==-LX_EINVAL,"ordinary bad mode");
 long fd=lx_raw(LX_SYS_OPENAT,LX_AT_FDCWD,(long)"etc/readme.txt",LX_O_RDONLY,0,0,0);
 check(&failures,fd>=3,"openat");
 if(fd>=3){
  LxStat st;
  long r=lx_raw(LX_SYS_FSTAT,fd,(long)&st,0,0,0,0);
  /* 磁盘内容由其它用例追加，探针只校验大小在 fstat/newfstatat/lseek 间一致。 */
  uint64_t size=st.st_size;
  check(&failures,r==0&&size>0&&(st.st_mode&LX_S_IFMT)==LX_S_IFREG,"fstat");
  check(&failures,lx_write(fd,buffer,0)==-LX_EBADF&&
        lx_raw(LX_SYS_WRITEV,fd,0,0,0,0,0)==-LX_EBADF,"file write direction");
  check(&failures,lx_raw(LX_SYS_IOCTL,fd,LX_TIOCGWINSZ,(long)buffer,0,0,0)==-LX_ENOTTY,"file not tty");
  check(&failures,lx_raw(LX_SYS_NEWFSTATAT,fd,(long)"",(long)&st,LX_AT_EMPTY_PATH|0x40000000,0,0)
        ==-LX_EINVAL,"stat invalid flags");
  r=lx_raw(LX_SYS_LSEEK,fd,0,LX_SEEK_SET,0,0,0);
  check(&failures,r==0,"lseek set");
  r=lx_raw(LX_SYS_READ,fd,(long)buffer,8,0,0,0);
  check(&failures,r==8,"read");
  r=lx_raw(LX_SYS_NEWFSTATAT,LX_AT_FDCWD,(long)"etc/readme.txt",(long)&st,0,0,0);
  check(&failures,r==0&&st.st_size==size,"newfstatat");
  r=lx_raw(LX_SYS_LSEEK,fd,0,LX_SEEK_END,0,0,0);
  check(&failures,r==(long)size,"lseek end");
  r=lx_raw(LX_SYS_MMAP,0,4096,LX_PROT_READ,LX_MAP_SHARED,fd,0);
  check(&failures,r==-LX_ENOTSUP,"mmap shared file");
  r=lx_raw(LX_SYS_MMAP,0,4096,LX_PROT_READ,LX_MAP_PRIVATE,fd,0);
  check(&failures,r==-LX_ENODEV,"mmap private file");
  r=lx_raw(LX_SYS_CLOSE,fd,0,0,0,0,0);
  check(&failures,r==0,"close");
 }
 fd=lx_raw(LX_SYS_OPENAT,LX_AT_FDCWD,(long)"etc",LX_O_RDONLY|LX_O_DIRECTORY,0,0,0);
 check(&failures,fd>=3,"openat dir");
 if(fd>=3){
  long r=lx_raw(LX_SYS_GETDENTS64,fd,(long)buffer,sizeof(buffer),0,0,0);
  check(&failures,r>0&&directory_has(buffer,r,"readme.txt"),"getdents64");
  check(&failures,lx_raw(LX_SYS_OPENAT,fd,(long)"dev/null",LX_O_RDONLY,0,0,0)<0,"no device under etc");
  probe_terminal(&failures,(int)fd);
  lx_raw(LX_SYS_CLOSE,fd,0,0,0,0,0);
 }
 probe_devices(&failures);

 /* 内存类：brk/mmap/munmap/mprotect */
 long base=lx_raw(LX_SYS_BRK,0,0,0,0,0,0);
 check(&failures,base>0,"brk query");
 long grown=lx_raw(LX_SYS_BRK,base+4096,0,0,0,0,0);
 check(&failures,grown==base+4096,"brk grow");
 long refused=lx_raw(LX_SYS_BRK,base+(64l<<20),0,0,0,0,0);
 check(&failures,refused==grown,"brk bound");
 check(&failures,lx_raw(LX_SYS_MMAP,0,4096,LX_PROT_READ,LX_MAP_SHARED|LX_MAP_ANONYMOUS,-1,0)
       ==-LX_ENOTSUP,"mmap shared anonymous");
 check(&failures,lx_raw(LX_SYS_MMAP,0,4096,LX_PROT_READ,LX_MAP_ANONYMOUS,-1,0)
       ==-LX_EINVAL,"mmap missing type");
 check(&failures,lx_raw(LX_SYS_MMAP,0,4096,LX_PROT_READ,LX_MAP_SHARED|LX_MAP_PRIVATE|LX_MAP_ANONYMOUS,-1,0)
       ==-LX_EINVAL,"mmap unsupported type");
 check(&failures,lx_raw(LX_SYS_MMAP,0,0,LX_PROT_READ,LX_MAP_SHARED|LX_MAP_ANONYMOUS,-1,0)
       ==-LX_EINVAL,"mmap zero length");
 check(&failures,lx_raw(LX_SYS_MMAP,0,4096,LX_PROT_READ,LX_MAP_FIXED|LX_MAP_PRIVATE|LX_MAP_ANONYMOUS,-1,0)
       ==-LX_ENOSYS,"mmap fixed");
 check(&failures,lx_raw(LX_SYS_MMAP,0,4096,LX_PROT_READ,LX_MAP_SHARED|LX_MAP_ANONYMOUS|0x40000000,-1,0)
       ==-LX_EINVAL,"mmap unknown flag");
 const int private_anon=LX_MAP_PRIVATE|LX_MAP_ANONYMOUS;
 check(&failures,lx_raw(LX_SYS_MMAP,0,4096,LX_PROT_NONE,private_anon,-1,0)==-LX_ENOTSUP,"mmap none");
 check(&failures,lx_raw(LX_SYS_MMAP,0,4096,LX_PROT_READ,private_anon,-1,0)==-LX_ENOTSUP,"mmap readonly");
 check(&failures,lx_raw(LX_SYS_MMAP,0,4096,LX_PROT_WRITE,private_anon,-1,0)==-LX_ENOTSUP,"mmap writeonly");
 check(&failures,lx_raw(LX_SYS_MMAP,0,4096,LX_PROT_EXEC,private_anon,-1,0)==-LX_ENOSYS,"mmap exec");
 check(&failures,lx_raw(LX_SYS_MMAP,0,4096,0x40000000,private_anon,-1,0)==-LX_EINVAL,"mmap unknown prot");
 long mapping=lx_raw(LX_SYS_MMAP,0,4096,LX_PROT_READ|LX_PROT_WRITE,
                     LX_MAP_PRIVATE|LX_MAP_ANONYMOUS,-1,0);
 check(&failures,mapping>0,"mmap");
 if(mapping>0){
  *(volatile char*)(mapping+16)='x';
  check(&failures,*(volatile char*)(mapping+16)=='x',"mmap write");
  long r=lx_raw(LX_SYS_MPROTECT,mapping,4096,LX_PROT_READ|LX_PROT_WRITE,0,0,0);
  check(&failures,r==0,"mprotect rw");
  r=lx_raw(LX_SYS_MPROTECT,mapping,4096,LX_PROT_READ|LX_PROT_EXEC,0,0,0);
  check(&failures,r==-LX_ENOSYS,"mprotect exec");
  check(&failures,lx_raw(LX_SYS_MPROTECT,mapping,4096,LX_PROT_READ,0,0,0)==-LX_ENOTSUP,"mprotect readonly");
  check(&failures,lx_raw(LX_SYS_MPROTECT,mapping,4096,LX_PROT_NONE,0,0,0)==-LX_ENOTSUP,"mprotect none");
  r=lx_raw(LX_SYS_MUNMAP,mapping,4096,0,0,0,0);
  check(&failures,r==0,"munmap");
 }

 probe_mapped_range(&failures);

 /* 时间/进程/身份 */
 LxTimespec time;
 long r=lx_raw(LX_SYS_CLOCK_GETTIME,0,(long)&time,0,0,0,0);
 check(&failures,r==0&&time.tv_nsec>=0&&time.tv_nsec<1000000000,"clock_gettime");
 LxTimeval elapsed;
 r=lx_raw(LX_SYS_GETTIMEOFDAY,(long)&elapsed,0,0,0,0,0);
 check(&failures,r==0&&elapsed.tv_usec<1000000,"gettimeofday");
 LxTimespec request={(uint64_t)0,(uint64_t)20000000},remaining;
 r=lx_raw(LX_SYS_NANOSLEEP,(long)&request,(long)&remaining,0,0,0,0);
 check(&failures,r==0,"nanosleep");
 long pid=lx_raw(LX_SYS_GETPID,0,0,0,0,0,0);
 long tid=lx_raw(LX_SYS_GETTID,0,0,0,0,0,0);
 check(&failures,pid>0&&tid==pid,"getpid/gettid");
 long uid=lx_raw(LX_SYS_GETUID,0,0,0,0,0,0);
 check(&failures,uid>=0,"getuid");
 r=lx_raw(LX_SYS_SET_TID_ADDRESS,(long)&failures,0,0,0,0,0);
 check(&failures,r==pid,"set_tid_address");
 LxUtsname uts;
 r=lx_raw(LX_SYS_UNAME,(long)&uts,0,0,0,0,0);
 check(&failures,r==0&&lx_same(uts.sysname,"Linux")&&lx_same(uts.machine,"x86_64"),"uname");
 LxSysinfo info;
 r=lx_raw(LX_SYS_SYSINFO,(long)&info,0,0,0,0,0);
 check(&failures,r==0&&info.totalram>0&&info.mem_unit>0,"sysinfo");
 probe_fd_limits(&failures);

 /* ioctl/poll/ppoll */
 LxWinsize window;
 r=lx_raw(LX_SYS_IOCTL,1,LX_TIOCGWINSZ,(long)&window,0,0,0);
 check(&failures,r==0&&window.ws_col==80&&window.ws_row==25,"ioctl winsize");
 r=lx_raw(LX_SYS_IOCTL,1,0xdead,(long)&window,0,0,0);
 check(&failures,r==-LX_ENOTTY,"ioctl notty");
 LxPollfd poll_fd={1,LX_POLLOUT,0};
 check(&failures,lx_raw(LX_SYS_POLL,0,33,0,0,0,0)==-LX_EINVAL,"poll count above limit");
 r=lx_raw(LX_SYS_POLL,(long)&poll_fd,1,0,0,0,0);
 check(&failures,r==1&&(poll_fd.revents&LX_POLLOUT),"poll");
 poll_fd.revents=0;
 r=lx_raw(LX_SYS_PPOLL,(long)&poll_fd,1,0,0,0,0);
 check(&failures,r==1&&(poll_fd.revents&LX_POLLOUT),"ppoll");

 /* pipe2/dup/dup2/dup3/fcntl */
 int pair[2]={-1,-1};
 r=lx_raw(LX_SYS_PIPE2,(long)pair,0,0,0,0,0);
 check(&failures,r==0&&pair[0]>=3&&pair[1]>=3,"pipe2");
 if(r==0){
  char byte='P';
  check(&failures,lx_raw(LX_SYS_READ,pair[1],0,0,0,0,0)==-LX_EBADF&&
        lx_write(pair[0],0,0)==-LX_EBADF,"empty pipe direction");
  check(&failures,lx_raw(LX_SYS_IOCTL,pair[0],LX_TIOCGWINSZ,(long)&window,0,0,0)
        ==-LX_ENOTTY,"pipe not tty");
  check(&failures,lx_raw(LX_SYS_WRITE,pair[1],(long)&byte,1,0,0,0)==1,"pipe write");
  byte=0;
  check(&failures,lx_raw(LX_SYS_READ,pair[0],(long)&byte,1,0,0,0)==1&&byte=='P',"pipe read");
  lx_raw(LX_SYS_CLOSE,pair[0],0,0,0,0,0);
  lx_raw(LX_SYS_CLOSE,pair[1],0,0,0,0,0);
 }
 long duplicate=lx_raw(LX_SYS_DUP,1,0,0,0,0,0);
 check(&failures,duplicate>=3,"dup");
 check(&failures,lx_raw(LX_SYS_DUP2,duplicate,7,0,0,0,0)==7,"dup2");
 check(&failures,lx_raw(LX_SYS_DUP3,1,8,0,0,0,0)==8,"dup3");
 check(&failures,lx_raw(LX_SYS_FCNTL,7,LX_F_GETFD,0,0,0,0)==0,"fcntl");
 lx_raw(LX_SYS_CLOSE,duplicate,0,0,0,0,0);
 lx_raw(LX_SYS_CLOSE,7,0,0,0,0,0);
 lx_raw(LX_SYS_CLOSE,8,0,0,0,0,0);

 /* getcwd/readlinkat/sched_yield */
 r=lx_raw(LX_SYS_GETCWD,(long)buffer,sizeof(buffer),0,0,0,0);
 check(&failures,r==2&&buffer[0]=='/'&&buffer[1]==0,"getcwd");
 r=lx_raw(LX_SYS_GETCWD,(long)buffer,1,0,0,0,0);
 check(&failures,r==-LX_ERANGE,"getcwd erange");
 r=lx_raw(LX_SYS_READLINKAT,LX_AT_FDCWD,(long)"etc/readme.txt",(long)buffer,sizeof(buffer),0,0);
 check(&failures,r==-LX_EINVAL,"readlinkat");
 check(&failures,lx_raw(LX_SYS_SCHED_YIELD,0,0,0,0,0,0)==0,"sched_yield");

 /* 拒绝策略 */
 check(&failures,lx_raw(LX_SYS_GETRANDOM,(long)buffer,16,0,0,0,0)==-LX_ENOSYS,"getrandom");
 check(&failures,lx_raw(LX_SYS_ARCH_PRCTL,LX_ARCH_SET_FS,0,0,0,0,0)==0,"arch_prctl set fs");
 check(&failures,lx_raw(LX_SYS_ARCH_PRCTL,0xdead,0,0,0,0,0)==-LX_EINVAL,"arch_prctl invalid");
 check(&failures,lx_raw(999,0,0,0,0,0,0)==-LX_ENOSYS,"unknown syscall");
 check(&failures,lx_raw(LX_SYS_PTRACE,0,0,0,0,0,0)==-LX_EPERM,"ptrace denied");
 check(&failures,lx_raw(LX_SYS_MOUNT,0,0,0,0,0,0)==-LX_EPERM,"mount denied");
 check(&failures,lx_raw(LX_SYS_IO_URING_SETUP,0,0,0,0,0,0)==-LX_EPERM,"io_uring denied");
 check(&failures,lx_raw(LX_SYS_SETUID,0,0,0,0,0,0)==-LX_EPERM,"setuid denied");

 return failures;
}

long sf_tool_main(long argc,char **argv){
 (void)argc;(void)argv;
 int failures=probe();
 if(failures){
  lx_puts("LINUX SYSCALL PROBE FAILED\n");
  return 1;
 }
 lx_puts("LINUX SYSCALL PROBE PASSED\n");
 return 0;
}
