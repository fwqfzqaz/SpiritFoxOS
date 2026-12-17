/* sf-init：命令行分发、交互外壳与图形/能力诊断命令。 */
#include "init_internal.h"
#include "sf_time.h"
uint8_t tiny_image[4096] __attribute__((aligned(4096)));
/* 图形合成器：单实例、无特权模块，framebuffer 由 PID1 显式授权。
 * probe 用于演示应用注册：持有 WM service 端点发送权即可登记目录。 */
int wm_slot=-1;uint32_t wm_pid,wm_ep,probe_pid;
long console_read_input(void){
 long event=sf_sys(SYS_CONSOLE_READ,0,0,0);
 return event==SF_WOULD_BLOCK?sf_usb_keyboard_next():event;
}
/* 一次回调最多搬运 bytes 字节；没有输入时返回 SF_WOULD_BLOCK，绝不阻塞
 * 命名空间服务或磁盘泵。 */
long console_read_app(void*out,size_t bytes){
 if(!out||!bytes)return 0;
 size_t count=0;
 while(count<bytes){
  long event=console_read_input();
  if(event<0)break;
  ((uint8_t*)out)[count++]=(uint8_t)event;
 }
 return count?(long)count:SF_WOULD_BLOCK;
}
int session_identity(uint32_t*uid,uint32_t*gid,uint32_t*owner){return sf_console_identity(console_policy,uid,gid,owner);}
int shell_open(const char*path,unsigned mode){uint32_t uid,gid,owner;int r=session_identity(&uid,&gid,&owner);return r?r:sf_ns_open_as(ns,owner,"/",path,mode,uid,gid);}
/* 输入泵：PS/2 扫描码转 HID 事件、USB 已结构化、串口 ASCII 合成 TEXT 并补
 * 一个 KEY_UP。旧的 console_read_input 逐字节路径保持不变，外壳与 GUI 不受影响。 */
static SfInputPs2State ps2_state;
static uint16_t serial_release;
static int ps2_ready;

static int ps2_pump(SfInputEvent*event){
 for(unsigned i=0;i<32u;i++){
  long raw=sf_keyboard_read();
  if(raw==SF_EVENT_OVERFLOW)return SF_EVENT_OVERFLOW;
  if(raw<0)return (int)raw;
  if(sf_input_ps2_byte(&ps2_state,(uint8_t)raw,event)==1)return SF_OK;
 }
 return SF_WOULD_BLOCK;
}

int sf_input_next(SfInputEvent*event){
 if(!event)return SF_INVALID;
 if(serial_release){
  sf_input_key_event(event,SF_INPUT_EVENT_KEY_UP,serial_release,0);
  serial_release=0;
  return SF_OK;
 }
 if(!ps2_ready){sf_input_ps2_init(&ps2_state);sf_keyboard_enable();ps2_ready=1;}
 int status=ps2_pump(event);
 if(status!=SF_WOULD_BLOCK)return status;
 status=sf_usb_event_next(event);
 if(status!=SF_WOULD_BLOCK)return status;
 long ascii=sf_sys(SYS_CONSOLE_READ,0,0,0);
 if(ascii<0)return (int)ascii;
 sf_input_text_event(event,(uint16_t)(uint8_t)ascii);
 serial_release=(uint16_t)(uint8_t)ascii;
 return SF_OK;
}

/* Root 持有 4 KiB 输入环：Root 读写，前台应用通过 SYS_SHM_GRANT 获得只读映射。 */
int sf_input_ring_create(uint32_t*id,SfInputRing**ring,uint32_t*bytes){
 if(!id||!ring)return SF_INVALID;
 long shm=sf_shm_create(SF_INPUT_RING_BYTES);
 if(shm<0)return (int)shm;
 long base=sf_shm_map((uint32_t)shm);
 if(base<0){sf_shm_close((uint32_t)shm);return (int)base;}
 memset((void*)base,0,SF_INPUT_RING_BYTES);
 sf_input_ring_init((SfInputRing*)base,SF_SURFACE_QUEUE);
 *id=(uint32_t)shm;
 *ring=(SfInputRing*)base;
 if(bytes)*bytes=SF_INPUT_RING_BYTES;
 return 0;
}
/* U0 度量：guest 内 IPC 往返（SEND+RECV 与两次调度）。tick 精度为 10 ms，
 * 用批量往返把量化误差压到 1% 以下；仅报告数字，失败不中断外壳。 */
static void ipc_bench(void){
 if(manager.modules[echo_slot].state!=MOD_ACTIVE||!echo_peer(echo_pid)){sf_log("IPC ROUNDTRIP unavailable\n");return;}
 uint64_t start=sf_ticks();unsigned iters=0;
 while(iters<500000){
  for(unsigned batch=0;batch<1000;batch++,iters++)if(echo_request(echo_ep,echo_pid,1000)){sf_log("IPC ROUNDTRIP failed\n");return;}
  if(sf_ticks()-start>=200)break;
 }
 uint64_t ticks=sf_ticks()-start;
 if(!ticks||!iters){sf_log("IPC ROUNDTRIP failed\n");return;}
 sf_log("IPC ROUNDTRIP ns_per_round=");sf_number(ticks*10000000ull/iters);
 sf_log(" iterations=");sf_number(iters);
 sf_log(" ticks=");sf_number(ticks);sf_log("\n");
}
/* 容量压测子进程映像：进入 futex WAIT（期望值 0，deadline 0 表示无限期）后
 * 永久阻塞。这样进程槽被占满但不消耗 CPU；若子进程纯自旋，init 只能分到
 * 1/N 的 CPU，铺满槽的耗时会退化为 O(N²)。映像固定装载到 SF_BASE，futex
 * 地址取映像页内全零区（SF_BASE+0x800）。 */
void capacity_idle_image(void){
 static const uint8_t code[]={
  0xb8,0x2c,0x00,0x00,0x00, /* mov eax,SYS_FUTEX(44) */
  0xbf,0x00,0x08,0x00,0x40, /* mov edi,SF_BASE+0x800（全零、可读、4 字节对齐） */
  0x31,0xf6,               /* xor esi,esi（SF_FUTEX_WAIT=0） */
  0x31,0xd2,               /* xor edx,edx（期望值 0） */
  0x45,0x31,0xd2,          /* xor r10d,r10d（deadline 0=无限等待） */
  0xcd,0x80,               /* int 0x80 */
  0xeb,0xfe                /* jmp .（若意外返回则停住） */
 };
 memset(tiny_image,0,sizeof(tiny_image));
 memcpy(tiny_image,code,sizeof(code));
}
static void run_command(const char*name,const char*root,const SfArguments*arguments,int writable){
 int installed=!strcmp(name,"installed")||!strcmp(name,"/installed.sfk"),status=0;uint32_t uid,gid,owner;
 int ir=session_identity(&uid,&gid,&owner);if(ir)status=ir;
 else if(root){int h=shell_open(root,OPEN_READ|OPEN_DIRECTORY|(writable?OPEN_WRITE:0));if(h<0)status=h;else sf_ns_close(ns,owner,h);}
 if(!status&&installed&&uid)status=SF_DENIED;
 if(!status&&installed)status=installed_preflight(root);
 /* runw 的可写委派可能包含持久化提交，单独给予更长的收敛预算。 */
 if(!status){int trial=installed?sf_persist_begin():0;status=trial;
  if(trial>=0){int pid=writable?launch_app_root_mode(name,root,arguments,OPEN_READ|OPEN_WRITE):launch_app_root_args(name,root,arguments);status=pid>0?wait_app_for(pid,writable?3000:300):pid;if(trial){int r=sf_persist_finish(!status);if(r)status=r;}}
 }
 if(!status)sf_log("sfexec: exit 0\n");else{sf_log("sfexec: failed code=");sf_number(status<0?-status:status);sf_log("\n");}
}
static void run_line(char*line,int directory,int writable){
 char*words[SF_ARGUMENT_MAX+1];int count=sf_arguments_split(line,words,SF_ARGUMENT_MAX+directory),status=0;unsigned start=directory?1:0;SfArguments arguments;
 if(count<0)status=count;else if((unsigned)count<=start||!words[start][0])status=SF_INVALID;
 if(!status){unsigned argc=count-start;if(argc>1)status=sf_arguments_pack(&arguments,(const char*const*)(words+start),argc);
  if(!status){run_command(words[start],directory?words[0]:0,argc>1?&arguments:0,writable);return;}}
 sf_log("sfexec: failed code=");sf_number(-status);sf_log("\n");
}
static int parse_size(const char*text,uint64_t*out){
 if(!*text)return SF_INVALID;uint64_t n=0;for(;*text;text++){if(*text<'0'||*text>'9')return SF_INVALID;unsigned digit=*text-'0';if(n>(UINT64_MAX-digit)/10)return SF_INVALID;n=n*10+digit;}*out=n;return 0;
}
/* 容量查询：只读内核预算/页框池快照，不改变任何策略。 */
static void capacity_line(void){
 SfCapacityInfo info;memset(&info,0,sizeof(info));
 long r=sf_sys(SYS_CAPACITY_INFO,(uint64_t)&info,sizeof(info),0);
 if(r<0){sf_log("capacity: failed code=");sf_number((uint64_t)(-r));sf_log("\n");return;}
 sf_log("capacity: tasks=");sf_number(info.task_budget);sf_log("/");sf_number(info.task_slots);
 sf_log(" threads=");sf_number(info.thread_slots);
 sf_log(" endpoints=");sf_number(info.endpoint_slots);
 sf_log(" caps=");sf_number(info.caps_per_task);
 sf_log(" pages=");sf_number(info.page_frames_used);sf_log("/");sf_number(info.page_frames_total);
 sf_log(" free=");sf_number(info.page_frames_free);
 sf_log(" usable=");sf_number(info.usable_bytes>>20);sf_log("MiB\n");
}
/* 容量压测：用 4 KiB 循环镜像快速铺满进程槽，验证超限返回 SF_NO_SPACE
 * 而不是崩溃；可选参数限制铺满数量。结束后全部回收。 */
static void capacity_stress_line(const char*arg){
 uint64_t target=0;
 if(arg&&*arg&&(parse_size(arg,&target)||target>SF_MAX_TASKS+8)){sf_log("capacity-stress: usage capacity-stress [count]\n");return;}
 capacity_idle_image();
 SfLoadPlan plan={0};plan.size=sizeof(plan);plan.count=1;plan.image_base=SF_BASE;
 plan.segments[0]=(SfLoadSegment){0,4096,(uint64_t)tiny_image,5,0};
 uint32_t pids[SF_MAX_TASKS+8];unsigned limit=target?(unsigned)target:(unsigned)(sizeof(pids)/sizeof(*pids));
 unsigned count=0;int r=0;
 sf_log("capacity-stress: spawning limit=");sf_number(limit);sf_log("\n");
 while(count<limit&&(r=(int)sf_spawn_limited(&plan,64))>0)pids[count++]=(uint32_t)r;
 int exhausted=r==SF_NO_SPACE;
 sf_log("capacity-stress: spawned=");sf_number(count);sf_log(" exhausted=");sf_number((uint64_t)exhausted);sf_log("\n");
 if(count!=limit&&!exhausted){sf_log("CAPACITY STRESS FAILED code=");sf_number((uint64_t)(-r));sf_log("\n");}
 else{sf_log("CAPACITY STRESS PASSED procs=");sf_number(count);sf_log(exhausted?" stop=no_space\n":" stop=limit\n");}
 while(count)sf_sys(SYS_KILL,pids[--count],0,0);
 sf_log("capacity-stress: reaped\n");
}
/* 输入可观测性：创建输入环并把规范化事件同时写入环与串口日志。
 * 串口字符会成对产生 TEXT + KEY_UP，因此 count 计的是事件条数。 */
static void input_dump(const SfInputEvent*event){
 sf_log("INPUT: type=");sf_number(event->type);sf_log(" code=");sf_number(event->code);
 sf_log(" mods=");sf_number(event->mods);sf_log(" value=");sf_number(event->value);sf_log("\n");
}
static void input_mon_line(const char*arg){
 uint64_t want=1;
 if(arg&&*arg&&(parse_size(arg,&want)||!want||want>32u)){sf_log("input-mon: usage input-mon [1..32]\n");return;}
 uint32_t shm=0,bytes=0;SfInputRing*ring=0;
 int r=sf_input_ring_create(&shm,&ring,&bytes);
 if(r){sf_log("input-mon: ring failed code=");sf_number(-r);sf_log("\n");return;}
 sf_log("INPUT: ring bytes=");sf_number(bytes);sf_log(" capacity=");sf_number(ring->capacity);sf_log("\n");
 unsigned seen=0;uint64_t until=sf_ticks()+500;
 while(seen<want&&sf_ticks()<until){
  SfInputEvent event;
  int status=sf_input_next(&event);
  if(status==SF_EVENT_OVERFLOW){sf_log("INPUT: overflow\n");continue;}
  if(status!=SF_OK){sf_yield();continue;}
  if(sf_input_push(ring,&event)==SF_NO_SPACE)ring->dropped++;
  input_dump(&event);
  seen++;
 }
 sf_log(seen<want?"INPUT: timeout":"INPUT: done");
 sf_log(" events=");sf_number(seen);sf_log(" head=");sf_number(ring->head);
 sf_log(" dropped=");sf_number(ring->dropped);sf_log("\n");
 sf_shm_close(shm);
}
static void run_environment_line(char*line,int directory){
 char*words[SF_ARGUMENT_MAX+SF_ENVIRONMENT_MAX+2];unsigned start=directory?1:0;int count=sf_arguments_split(line,words,SF_ARGUMENT_MAX+SF_ENVIRONMENT_MAX+1+directory),status=0;SfArguments arguments;
 if(count<0)status=count;else{unsigned end=start;while(end<(unsigned)count&&strcmp(words[end],"--"))end++;
  if(end>=(unsigned)count||end+1>=(unsigned)count||!words[end+1][0])status=SF_INVALID;
  else{status=sf_invocation_pack(&arguments,(const char*const*)(words+end+1),count-end-1,(const char*const*)(words+start),end-start);
   if(!status){run_command(words[end+1],directory?words[0]:0,&arguments,0);return;}}}
 sf_log("sfexec: failed code=");sf_number(-status);sf_log("\n");
}
static void namespace_mutate_line(char*line,int directory){
 char*words[1];int count=sf_arguments_split(line,words,1),r=SF_INVALID;uint32_t uid,gid,owner;
 if(session_identity(&uid,&gid,&owner))r=SF_DENIED;
 else if(count==1&&words[0][0]=='/'&&strlen(words[0])<=95){
  char*path=words[0];if(directory==1)r=sf_ns_create_owned(ns,path,NODE_DIR,0,uid,gid,0755);
  else{size_t cut=strlen(path);while(cut&&path[cut-1]!='/')cut--;
   if(cut&&path[cut]){char parent[96];size_t length=cut==1?1:cut-1;memcpy(parent,path,length);parent[length]=0;
    int h=sf_ns_open_as(ns,owner,"/",parent,OPEN_WRITE|OPEN_DIRECTORY,uid,gid);
    r=h<0?h:directory==2?sf_ns_rmdir_as(ns,owner,h,path+cut,uid,gid):sf_ns_unlink_as(ns,owner,h,path+cut,uid,gid);if(h>=0)sf_ns_close(ns,owner,h);
   }
  }
 }
 sf_log(directory==2?"rmdir: ":directory?"mkdir: ":"rm: ");if(!r)sf_log("OK\n");else{sf_log("failed code=");sf_number(-r);sf_log("\n");}
}
static void namespace_rename_line(char*line){
 char*words[2];int count=sf_arguments_split(line,words,2),r=SF_INVALID;uint32_t uid,gid,owner;
 if(session_identity(&uid,&gid,&owner))r=SF_DENIED;
 else if(count==2&&words[0][0]=='/'&&words[1][0]=='/'&&strlen(words[0])<=95&&strlen(words[1])<=95)
  r=sf_ns_rename_as(ns,owner,words[0],words[1],uid,gid);
 sf_log("mv: ");if(!r)sf_log("OK\n");else{sf_log("failed code=");sf_number(-r);sf_log("\n");}
}
static void namespace_stat_line(char*line){
 char*words[1];int count=sf_arguments_split(line,words,1),r=SF_INVALID;SfFileStat info;uint32_t uid,gid,owner;
 if(session_identity(&uid,&gid,&owner))r=SF_DENIED;
 else if(count==1&&words[0][0]=='/'&&strlen(words[0])<=95){
  int h=shell_open(words[0],OPEN_READ);r=h<0?h:sf_ns_stat(ns,owner,h,&info);if(h>=0)sf_ns_close(ns,owner,h);
 }
 if(r){sf_log("stat: failed code=");sf_number(-r);sf_log("\n");return;}
 sf_log("stat: type=");sf_number(info.type);sf_log(" size=");sf_number(info.size);
 sf_log(" offset=");sf_number(info.offset);sf_log(" mode=");sf_number(info.mode);sf_log(" flags=");sf_number(info.flags);sf_log("\n");
}
static int decimal_u32(const char*s,uint32_t*out){
 if(!*s)return 0;uint32_t value=0;
 for(;*s;s++){if(*s<'0'||*s>'9')return 0;unsigned digit=(unsigned)(*s-'0');if(value>(UINT32_MAX-digit)/10)return 0;value=value*10+digit;}
 *out=value;return 1;
}
static void priority_line(char*line){
 char*words[2];int count=sf_arguments_split(line,words,2);uint32_t pid=0,level=0;long r=SF_INVALID;
 if((count==1||count==2)&&decimal_u32(words[0],&pid)&&(count==1||decimal_u32(words[1],&level)))
  r=sf_sys(SYS_TASK_PRIORITY,pid,level,count==1?SF_PRIORITY_QUERY:SF_PRIORITY_SET);
 if(r<0){sf_log("priority: failed code=");sf_number(-r);sf_log("\n");return;}
 sf_log("priority: pid=");sf_number(pid);sf_log(" level=");sf_number(r);sf_log("\n");
}
int ipc_stats_read(SfIpcStats*s){long r=sf_ipc_stats(s);return r?r:(s->size!=sizeof(*s)||s->version!=SF_IPC_STATS_VERSION?SF_BAD_FORMAT:0);}
static void ipc_stats_line(void){
 SfIpcStats s;int r=ipc_stats_read(&s);if(r){sf_log("ipc-stats: failed code=");sf_number(-r);sf_log("\n");return;}
 sf_log("ipc-stats: send-bytes=");sf_number(s.send_bytes);sf_log(" receive-bytes=");sf_number(s.receive_bytes);sf_log("\n");
}
int ipc_copy_increased(uint64_t before,uint64_t after){return before>UINT64_MAX-sizeof(SfMessage)?after==UINT64_MAX:after>=before+sizeof(SfMessage);}
static void page_limit_line(char*line){
 char*words[2];int count=sf_arguments_split(line,words,2);uint32_t pid=0,pages=0;long r=SF_INVALID;
 if((count==1||count==2)&&decimal_u32(words[0],&pid)&&(count==1||decimal_u32(words[1],&pages)))
  r=sf_task_page_limit(pid,pages,count==1?SF_LIMIT_QUERY:SF_LIMIT_SET);
 if(r<0){sf_log("page-limit: failed code=");sf_number(-r);sf_log("\n");return;}
 long used=sf_task_page_usage(pid);if(used<0){sf_log("page-limit: failed code=");sf_number(-used);sf_log("\n");return;}
 sf_log("page-limit: pid=");sf_number(pid);sf_log(" limit=");sf_number(r);sf_log(" used=");sf_number(used);sf_log("\n");
}
static void cap_limit_line(char*line){
 char*words[2];int count=sf_arguments_split(line,words,2);uint32_t pid=0,budget=0;long r=SF_INVALID;
 if((count==1||count==2)&&decimal_u32(words[0],&pid)&&(count==1||decimal_u32(words[1],&budget)))
  r=sf_sys(SYS_TASK_CAP_LIMIT,pid,budget,count==1?SF_LIMIT_QUERY:SF_LIMIT_SET);
 if(r<0){sf_log("cap-limit: failed code=");sf_number(-r);sf_log("\n");return;}
 long used=sf_task_cap_usage(pid);if(used<0){sf_log("cap-limit: failed code=");sf_number(-used);sf_log("\n");return;}
 sf_log("cap-limit: pid=");sf_number(pid);sf_log(" limit=");sf_number(r);sf_log(" used=");sf_number(used);sf_log("\n");
}
static void trust_show(void){
 if(sf_trust_validate(&sf_trust_store)){sf_log("trust: INVALID\n");return;}
 sf_log("trust: build-time keys=");sf_number(sf_trust_store.count);sf_log("\n");
 for(unsigned i=0;i<sf_trust_store.count;i++){const SfTrustKey*k=&sf_trust_store.keys[i];uint8_t hash[32];char id[65];sf_sha256(hash,k->public_key,32);
  for(unsigned j=0;j<32;j++){id[j*2]="0123456789abcdef"[hash[j]>>4];id[j*2+1]="0123456789abcdef"[hash[j]&15];}id[64]=0;
  sf_log("key ");sf_log(id);sf_log(k->revoked?" REVOKED":" ACTIVE");if(k->usage&SF_TRUST_MODULE)sf_log(" module");if(k->usage&SF_TRUST_APP)sf_log(" app");sf_log("\n");
 }
}
static void threads_line(char*line){
 char*words[2];int count=sf_arguments_split(line,words,2);uint32_t pid=0,limit=0;long r=SF_INVALID;
 if((count==1||count==2)&&decimal_u32(words[0],&pid)&&(count==1||decimal_u32(words[1],&limit)))
  r=sf_thread_limit(pid,limit,count==1?SF_LIMIT_QUERY:SF_LIMIT_SET);
 if(r<0){sf_log("threads: failed code=");sf_number(-r);sf_log("\n");return;}
 long used=sf_thread_limit(pid,0,SF_LIMIT_USED);if(used<0){sf_log("threads: failed code=");sf_number(-used);sf_log("\n");return;}
 sf_log("threads: pid=");sf_number(pid);sf_log(" limit=");sf_number(r);sf_log(" used=");sf_number(used);sf_log("\n");
}
static void cpu_budget_line(char*line){
 char*words[2];int count=sf_arguments_split(line,words,2);uint32_t pid=0,budget=0;long r=SF_INVALID;
 if((count==1||count==2)&&decimal_u32(words[0],&pid)&&(count==1||decimal_u32(words[1],&budget)))
  r=sf_task_cpu_budget(pid,budget,count==1?SF_LIMIT_QUERY:SF_LIMIT_SET);
 if(r<0){sf_log("cpu-budget: failed code=");sf_number(-r);sf_log("\n");return;}
 long used=sf_task_cpu_budget(pid,0,SF_LIMIT_USED);if(used<0){sf_log("cpu-budget: failed code=");sf_number(-used);sf_log("\n");return;}
 sf_log("cpu-budget: pid=");sf_number(pid);sf_log(" limit=");sf_number(r);sf_log(" used=");sf_number(used);sf_log("\n");
}
void prompt(void){
 const SfSession*s=sf_session_current(sessions);
 if(!s)sf_log("login> ");
 else if(!s->uid)sf_log("fox> ");
 else{sf_log(s->name);sf_log("@fox> ");}
}
static void help_text(void){
 sf_log("help | login <user> [password] | logout | whoami | users | sessions | ls [path] | cat <path> | write <path> <text> | truncate <path> <bytes> | stat <path> | rm <path> | mkdir <path> | rmdir <path> | mv <from> <to>\n");
 sf_log("run <app or installed> [args] | runat <read-only-dir> <app> [args] | runw <writable-dir> <app> [args]\nrunenv [NAME=VALUE ...] -- <app> [args] | runenvat <dir> [NAME=VALUE ...] -- <app> [args]\n");
 sf_log("Administrator only: priority <pid> [0..3] | cap-limit <pid> [0..32] | page-limit <pid> [0..4096] | threads <pid> [1..8] | cpu-budget <pid> [0..100] | trust | revoke-key /disk/pkg\n");
 sf_log("install /disk/bin/app.sfk | persist | namespace-status | namespace-crash | namespace-recover | stop echo | start echo | echo-status | mkfs /disk | mount /disk | unmount /disk | stop disk | start disk | gui | guit <read-only-dir> <app> [args] | gfxbench | capacity | capacity-stress [count] | input-mon [1..32] | bench | shutdown\n");
 sf_log("ifconfig | dhcp | ping <ip> | udp <ip> <port> <text> | tcp <ip> <port> <text> | netbench <ip> <port> [count] [bytes] | netrxbench <local_port> <host_port> [count] [ticks] | open <ip> <port> | send <handle> <text> | recv <handle> | close <handle> | conns | stop native | start native | native-status\n");
#if SF_BOOT_SELFTEST
 sf_log("Test build only: selftest | ipc-stats-test | priority-test | threads-test | thread-capacity-test | spawn-grant-test | page-quota-test | cap-limit-test | ipc-cancel-test | ipc-revocation-test | ipc-branch-test | channel-test | echo-channel-test | echo-capacity-test | native-capacity-test | native-drain-test | cpu-state-test | file-peer-test | dma-test write|read | disk-crash | namespace-recovery-test | persist-* | echo-crash | echo-hang | echo-bad-reply | echo-bad-op | native-crash | native-hang | native-bad-reply | native-bad-op\n");
#endif
}
void login_attempt(const char*name,const char*password){
 uint32_t id=0;int r=sf_console_login(console_policy,name,password,&id);
 if(r==SF_NO_SPACE){sf_log("login: no free session slot\n");return;}
 if(r){sf_log("login: authentication failed\n");return;}
 const SfSession*s=sf_session_current(sessions);
 sf_log("login: ");sf_log(s->name);sf_log(" uid=");sf_number(s->uid);sf_log(" gid=");sf_number(s->gid);sf_log(" session=");sf_number(id);sf_log(" home=");sf_log(s->home);sf_log("\n");
}
static void login_line(char*args){
 if(!args||!*args){sf_log("login: expected user name\n");return;}
 char*name=args,*p=name;while(*p&&*p!=' ')p++;size_t len=(size_t)(p-name);
 if(len>SF_ACCOUNT_NAME_MAX){sf_log("login: invalid user name\n");return;}
 if(*p){*p=0;char*secret=p+1;while(*secret==' ')secret++;if(*secret){login_attempt(name,secret);return;}}
 memcpy(password_user,name,len+1);password_used=0;memset(password_buffer,0,sizeof(password_buffer));password_pending=1;sf_log("password: ");
}
static void logout_line(void){
 uint32_t ended=0;int r=sf_console_logout(console_policy,&ended);
 if(r){sf_log("logout: no active session\n");return;}
 sf_ns_reap(ns,sf_session_owner(ended));
 sf_log("logout: session ");sf_number(ended);sf_log(" closed\n");
}
static void whoami_line(void){
 const SfSession*s=sf_session_current(sessions);if(!s){sf_log("whoami: no active session\n");return;}
 sf_log("whoami: name=");sf_log(s->name);sf_log(" uid=");sf_number(s->uid);sf_log(" gid=");sf_number(s->gid);
 sf_log(" session=");sf_number(sf_session_active(sessions));sf_log(" home=");sf_log(s->home);sf_log("\n");
}
static void users_line(void){
 for(unsigned i=0;i<accounts->count;i++){char home[SF_ACCOUNT_HOME_MAX+1];const SfAccount*a=&accounts->accounts[i];
  if(sf_account_home(a,home,sizeof(home)))continue;
  sf_log("user: ");sf_log(a->name);sf_log(" uid=");sf_number(a->uid);sf_log(" gid=");sf_number(a->gid);sf_log(" home=");sf_log(home);sf_log("\n");
 }
}
static void sessions_line(void){
 sf_log("sessions: ");sf_number(sf_session_count(sessions));sf_log(" active=");sf_number(sf_session_active(sessions));sf_log("\n");
 for(unsigned i=0;i<SF_SESSION_MAX;i++){const SfSession*s=&sessions->slots[i];if(!s->used)continue;
  sf_log("session: id=");sf_number(i+1);sf_log(" user=");sf_log(s->name);sf_log(" uid=");sf_number(s->uid);
  sf_log(sf_session_active(sessions)==i+1?" active=1\n":" active=0\n");
 }
}
/* 回收图形模块：先停任务，再归还服务端点与模块生命周期状态，
 * 使 gui 可以再次启动同一模块。 */
void gui_cleanup(void){
 if(probe_pid){
  if(sf_sys(SYS_TASK_STATUS,probe_pid,0,0)==SF_TASK_RUNNING)sf_sys(SYS_KILL,probe_pid,0,0);
  probe_pid=0;
 }
 if(wm_pid){
  if(sf_sys(SYS_TASK_STATUS,wm_pid,0,0)==SF_TASK_RUNNING)sf_sys(SYS_KILL,wm_pid,0,0);
  wm_pid=0;
 }
 if(wm_ep){sf_sys(SYS_CAP_REVOKE,wm_ep,0,0);wm_ep=0;}
 if(wm_slot>=0){sfmod_prepare(&manager,wm_slot);sfmod_stop(&manager,wm_slot);}
}
int gui_start(int probe){
 if(wm_slot<0){wm_slot=sfmod_add(&manager,"org.spiritfox.wm",0,0);if(wm_slot<0)return wm_slot;}
 int r=sfmod_start(&manager,wm_slot);if(r)return r;
 wm_ep=sf_sys(SYS_EP_CREATE,0,0,0);if((int)wm_ep<0){r=(int)wm_ep;wm_ep=0;goto fail;}
 int pid=spawn_package("sf-wm.sfmod",wm_ep,RIGHT_RECV);if(pid<0){r=pid;goto fail;}
 wm_pid=(uint32_t)pid;
 long granted=sf_sys(SYS_FB_GRANT,wm_pid,0,0);
 if(granted){r=(int)granted;goto fail;}
 /* gui 注册演示应用；guit 由会话应用自行 attach，故跳过探针。 */
 if(probe){
  int demo=spawn_package("sf-gui-probe.sfmod",wm_ep,RIGHT_SEND);if(demo<0){r=demo;goto fail;}
  probe_pid=(uint32_t)demo;
 }
 return 0;
fail:
 if(probe_pid){sf_sys(SYS_KILL,probe_pid,SF_DEVICE_GONE,0);probe_pid=0;}
 if(wm_pid)sf_sys(SYS_KILL,wm_pid,SF_DEVICE_GONE,0);wm_pid=0;
 if(wm_ep){sf_sys(SYS_CAP_REVOKE,wm_ep,0,0);wm_ep=0;}
 sfmod_prepare(&manager,wm_slot);sfmod_stop(&manager,wm_slot);return r;
}
static void gui_ready_log(void){
 /* One SYS_LOG per line: WM can register apps while Root announces ready. */
 char line[64]="GUI: started pid=",digits[10];
 unsigned used=sizeof("GUI: started pid=")-1,count=0;uint32_t value=wm_pid;
 do{digits[count++]=(char)('0'+value%10);value/=10;}while(value);
 while(count)line[used++]=digits[--count];line[used++]='\n';line[used]=0;
 sf_log(line);
}
/* gui：串口按键转发给合成器；Ctrl-] 退出并回到串口 shell。 */
static void gui_line(void){
 if(wm_slot>=0&&manager.modules[wm_slot].state==MOD_ACTIVE){sf_log("gui: busy\n");return;}
 int r=gui_start(1);
 if(r){sf_log("gui: unavailable code=");sf_number(r<0?-(int64_t)r:r);sf_log("\n");return;}
 /* 指针从屏幕中心开始，同时清掉进入图形前的积压移动。 */
 sf_pointer_reset();
 /* 已就绪日志必须在清队列之后，避免测试/输入方的首个移动被启动清理丢掉。 */
 gui_ready_log();
 for(;;){
  echo_supervise();native_supervise();manager_serve();
  long pointer=sf_pointer_read();
  if(pointer>0){
   /* 合并同一轮询周期内的多个移动包，只转发最新位置，避免逐包全屏重绘。 */
   long latest=pointer;
   for(unsigned i=0;i<64;i++){
    long next=sf_pointer_read();
    if(next<=0)break;
    latest=next;
   }
   SfMessage p;sf_message(&p,OP_WM_POINTER,0);p.handle=(uint64_t)latest;
   if(sf_send(wm_ep,&p)){sf_log("GUI: wm exited\n");break;}
  }
  long key=console_read_input();
  if(key<0){
   if(key==SF_EVENT_OVERFLOW)continue;
   /* 图形模式用很短的等待，保证 PS/2 移动包在 i8042 队列溢出前被取走。 */
   serve_once(1);sf_yield();continue;
  }
  SfMessage m;int stop=key==0x1d;
  sf_message(&m,stop?OP_WM_STOP:OP_WM_INPUT,0);m.length=1;m.data[0]=(uint8_t)key;
  int sent=sf_send(wm_ep,&m);
  if(sent){sf_log("GUI: wm exited\n");break;}
  if(stop)break;
 }
 if(wm_pid){
  /* 给模块留出打印最终状态的时间，再强制回收。 */
  uint64_t until=sf_ticks()+50;
  while(sf_ticks()<until&&sf_sys(SYS_TASK_STATUS,wm_pid,0,0)==SF_TASK_RUNNING)sf_yield();
 }
 gui_cleanup();
 sf_log("GUI: stopped\n");
}
/* U0 图形帧率：启动一次合成器，发送 2 s 有界重绘基准并等待它自行退出。
 * 结果行 "WM BENCH ..." 由 sf-wm 在退出前单次写出；这里只负责生命周期。 */
static void gfx_bench_line(void){
 if(wm_slot>=0&&manager.modules[wm_slot].state==MOD_ACTIVE){sf_log("gfxbench: gui busy\n");return;}
 int r=gui_start(1);
 if(r){sf_log("gfxbench: unavailable code=");sf_number(r<0?-(int64_t)r:r);sf_log("\n");return;}
 SfMessage m;sf_message(&m,OP_WM_BENCH,++requests);m.mode=200;m.offset=1;
 r=sf_send(wm_ep,&m);
 if(r){sf_log("gfxbench: send failed code=");sf_number(-r);sf_log("\n");gui_cleanup();return;}
 uint64_t until=sf_ticks()+3000;
 while(sf_ticks()<until&&sf_sys(SYS_TASK_STATUS,wm_pid,0,0)==SF_TASK_RUNNING){
  echo_supervise();native_supervise();manager_serve();sf_yield();
 }
 int exited=sf_sys(SYS_TASK_STATUS,wm_pid,0,0)!=SF_TASK_RUNNING;
 gui_cleanup();
 sf_log(exited?"gfxbench: done\n":"gfxbench: timeout\n");
}
static void two_digits(unsigned value){char text[2]={(char)('0'+value/10%10),(char)('0'+value%10)};console_write(text,2);}
static void timezone_suffix(int32_t timezone){
 sf_log(" UTC");if(timezone<0)sf_log("-");else if(timezone>0)sf_log("+");
 unsigned offset=(unsigned)(timezone<0?-timezone:timezone);
 if(offset){two_digits(offset/60);sf_log(":");two_digits(offset%60);}
}
static void date_line(void){
 SfClockTime clock;long r=sf_sys(SYS_CLOCK_GET,SF_CLOCK_REALTIME,(uint64_t)&clock,0);
 if(r){sf_log("date: realtime unavailable code=");sf_number(-r);sf_log("\n");return;}
 char text[20];sf_time_format(clock.seconds,clock.timezone,text);text[19]=0;
 sf_log(text);timezone_suffix(clock.timezone);
 sf_log(clock.flags&SF_CLOCK_F_RTC_ANCHOR?" (rtc)\n":" (boot baseline, degraded)\n");
}
static void uptime_line(void){
 SfClockTime clock;long r=sf_sys(SYS_CLOCK_GET,SF_CLOCK_MONOTONIC,(uint64_t)&clock,0);
 if(r){sf_log("uptime: unavailable code=");sf_number(-r);sf_log("\n");return;}
 uint64_t seconds=clock.seconds,days=seconds/86400,hours=seconds/3600%24,minutes=seconds/60%60;
 sf_log("up ");if(days){sf_number((long)days);sf_log("d ");}
 two_digits((unsigned)hours);sf_log(":");two_digits((unsigned)minutes);sf_log(":");two_digits((unsigned)(seconds%60));sf_log("\n");
}
void command(char*line){
 if(!*line)return;
 if(!strcmp(line,"help")){help_text();return;}
 if(!strcmp(line,"login")||!memcmp(line,"login ",6)){login_line(line[5]?line+6:0);return;}
 if(!strcmp(line,"logout")){logout_line();return;}
 if(!strcmp(line,"whoami")){whoami_line();return;}
 if(!strcmp(line,"users")){users_line();return;}
 if(!strcmp(line,"sessions")){sessions_line();return;}
 if(!sf_session_current(sessions)){sf_log("login required; type login <user>\n");return;}
 if(sf_console_authorize(console_policy,line)){sf_log("denied: root session required\n");return;}
#if SF_BOOT_SELFTEST
 if(sf_selftest_command(line))return;
#endif
 if(!strcmp(line,"rm")||!memcmp(line,"rm ",3))namespace_mutate_line(line+2,0);
 else if(!strcmp(line,"mkdir")||!memcmp(line,"mkdir ",6))namespace_mutate_line(line+5,1);
 else if(!strcmp(line,"rmdir")||!memcmp(line,"rmdir ",6))namespace_mutate_line(line+5,2);
 else if(!strcmp(line,"mv")||!memcmp(line,"mv ",3))namespace_rename_line(line+2);
 else if(!strcmp(line,"stat")||!memcmp(line,"stat ",5))namespace_stat_line(line+4);
 else if(!strcmp(line,"namespace-status"))namespace_status();
 else if(!strcmp(line,"namespace-crash")){int r=sf_storage_namespace_crash();sf_log(r?"namespace: crash refused\n":"namespace: crash injected\n");}
 else if(!strcmp(line,"namespace-recover")){int r=namespace_recover();if(!r)sf_log("namespace: RECOVERED\n");else{sf_log("namespace: recovery refused code=");sf_number(-r);sf_log("\n");}}
 else if(!strcmp(line,"persist"))sf_persist_status();
 else if(!memcmp(line,"install ",8)){int r=sf_persist_install(line+8);if(!r)sf_log("install: COMMITTED\n");else if(r==1)sf_log("install: UNCHANGED\n");else{sf_log("install: failed code=");sf_number(-r);sf_log("\n");}}
 else if(!strcmp(line,"trust")){trust_show();sf_persist_trust_status();}
 else if(!strcmp(line,"priority")||!memcmp(line,"priority ",9))priority_line(line+8);
 else if(!strcmp(line,"ipc-stats"))ipc_stats_line();
 else if(!strcmp(line,"threads")||!memcmp(line,"threads ",8))threads_line(line+7);
 else if(!strcmp(line,"cpu-budget")||!memcmp(line,"cpu-budget ",11))cpu_budget_line(line+10);
 else if(!strcmp(line,"page-limit")||!memcmp(line,"page-limit ",11))page_limit_line(line+10);
 else if(!strcmp(line,"cap-limit")||!memcmp(line,"cap-limit ",10))cap_limit_line(line+9);
 else if(!memcmp(line,"revoke-key ",11)){int r=sf_persist_revoke(line+11);if(!r)sf_log("revoke: OK\n");else if(r==1)sf_log("revoke: UNCHANGED\n");else{sf_log("revoke: failed code=");sf_number(-r);sf_log("\n");}}
 else if(!strcmp(line,"modules")){sf_log("sf-init ACTIVE pinned; sf-native ");sf_log(manager.modules[runtime_slot].state==MOD_ACTIVE?"ACTIVE":"STOPPED");sf_log("; echo ");sf_log(manager.modules[echo_slot].state==MOD_ACTIVE?"ACTIVE\n":"STOPPED\n");}
 else if(!strcmp(line,"module")||!memcmp(line,"module ",7))pkg_module_line(line[6]?line+7:0);
 else if(!strcmp(line,"app")||!memcmp(line,"app ",4))pkg_app_line(line[3]?line+4:0);
 else if(!strcmp(line,"echo")){sf_log(echo_call(echo_ep,echo_pid)==0?"echo: ping\n":"echo: service unavailable\n");}
 else if(!strcmp(line,"ifconfig"))net_status();
 else if(!memcmp(line,"netechobench ",13))net_echo_bench_line(line+13);
 else if(!strcmp(line,"dhcp"))net_dhcp_line();
 else if(!memcmp(line,"ping ",5))net_ping_line(line+5);
 else if(!memcmp(line,"udp ",4))net_packet_line(line+4,OP_NET_UDP,"udp");
 else if(!memcmp(line,"tcp ",4))net_packet_line(line+4,OP_NET_TCP,"tcp");
 else if(!memcmp(line,"netbench ",9))net_bench_line(line+9);
 else if(!memcmp(line,"netrxbench ",11))net_rx_bench_line(line+11);
 else if(!memcmp(line,"open ",5))net_conn_line(line+5,OP_NET_OPEN);
 else if(!memcmp(line,"send ",5))net_conn_line(line+5,OP_NET_SEND);
 else if(!memcmp(line,"recv ",5))net_conn_line(line+5,OP_NET_RECV);
 else if(!memcmp(line,"close ",6))net_conn_line(line+6,OP_NET_CLOSE);
 else if(!strcmp(line,"conns"))net_conns_line();
 else if(!memcmp(line,"run ",4))run_line(line+4,0,0);
 else if(!memcmp(line,"runat ",6))run_line(line+6,1,0);
 else if(!memcmp(line,"runw ",5))run_line(line+5,1,1);
 else if(!memcmp(line,"runenv ",7))run_environment_line(line+7,0);
 else if(!memcmp(line,"runenvat ",9))run_environment_line(line+9,1);
 else if(!memcmp(line,"truncate ",9)){char*path=line+9,*text=path;while(*text&&*text!=' ')text++;uint64_t bytes=0;int r=SF_INVALID;uint32_t uid,gid,owner;
  if(session_identity(&uid,&gid,&owner))r=SF_DENIED;
  else if(*text){*text++=0;r=parse_size(text,&bytes);if(!r){int h=shell_open(path,OPEN_WRITE);r=h<0?h:sf_ns_truncate(ns,owner,h,bytes);if(h>=0)sf_ns_close(ns,owner,h);}}
  if(!r)sf_log("truncate: OK\n");else{sf_log("truncate: failed code=");sf_number(-r);sf_log("\n");}}
 else if(!strcmp(line,"unmount /disk")){int r=sf_storage_unmount();sf_log(!r?"disk: UNMOUNTED\n":"disk: unmount refused\n");}
 else if(!strcmp(line,"mkfs /disk")){int r=sf_storage_format();if(!r)r=sf_storage_mount_writable();if(!r&&sf_storage_writable()){r=init_persist_ensure();if(!r){sf_persist_attach();r=sf_persist_mount(ns);}}if(!r)sf_log("mkfs: OK\ndisk: MOUNTED\n");else{sf_log("mkfs: failed code=");sf_number(-r);sf_log("\n");}}
 else if(!strcmp(line,"mount /disk")){int r=sf_storage_mount();if(!r&&sf_storage_writable()){r=init_persist_ensure();if(!r){sf_persist_attach();r=sf_persist_mount(ns);}}sf_log(!r?"disk: MOUNTED\n":"disk: mount refused\n");}
 else if(!strcmp(line,"stop disk")){int r=sf_storage_stop();sf_log(!r?"disk: STOPPED\n":"disk: stop refused\n");}
 else if(!strcmp(line,"start disk")){int r=sf_storage_start();if(!r){r=init_persist_ensure();if(!r)sf_persist_attach();}sf_log(!r?"disk: ACTIVE\n":"disk: start refused\n");}
 else if(!strcmp(line,"native-status"))native_status();
 else if(!strcmp(line,"capacity"))capacity_line();
 else if(!strcmp(line,"input-mon"))input_mon_line(0);
 else if(!strncmp(line,"input-mon ",10))input_mon_line(line+10);
 else if(!strcmp(line,"capacity-stress"))capacity_stress_line(0);
 else if(!strncmp(line,"capacity-stress ",16))capacity_stress_line(line+16);
 else if(!strcmp(line,"stop native")){int r=native_stop_service();if(!r)sf_supervisor_disable(&native_watch);sf_log(!r?"native: STOPPED\n":"native: BUSY\n");}
 else if(!strcmp(line,"start native")){int r=native_start_service();if(!r){sf_supervisor_enable(&native_watch,sf_ticks(),1);native_health_at=echo_after(sf_ticks(),100);}else if(r!=SF_INVALID)sf_supervisor_disable(&native_watch);sf_log(!r?"native: ACTIVE\n":manager.modules[runtime_slot].state==MOD_DRAINING?"native: draining\n":r==SF_INVALID?"native: already active\n":"native: spawn failed\n");}
 else if(!strcmp(line,"echo-status"))echo_status();
 else if(!strcmp(line,"stop echo")){int r=manager.modules[echo_slot].state==MOD_STOPPED?0:echo_stop_service();if(!r)sf_supervisor_disable(&echo_watch);sf_log(!r?"echo: STOPPED\n":"echo: BUSY\n");}
 else if(!strcmp(line,"start echo")){int r=echo_start_service();if(!r){uint64_t now=sf_ticks();sf_supervisor_enable(&echo_watch,now,1);echo_health_at=echo_after(now,100);}else if(r!=SF_INVALID)sf_supervisor_disable(&echo_watch);sf_log(!r?"echo: ACTIVE\n":r==SF_INVALID?"echo: already active\n":"echo: spawn failed\n");}
 else if(!strcmp(line,"ls")||!memcmp(line,"ls ",3)){const char*p=line[2]?line+3:"/";uint32_t uid,gid,owner;int h=session_identity(&uid,&gid,&owner)?SF_DENIED:shell_open(p,1);char out[256];long n=h<0?h:sf_ns_enumerate(ns,owner,h,out,sizeof(out));if(n>=0)console_write(out,n);else sf_log("ls: error\n");if(h>=0)sf_ns_close(ns,owner,h);}
 else if(!memcmp(line,"cat ",4)){uint32_t uid,gid,owner;int h=session_identity(&uid,&gid,&owner)?SF_DENIED:shell_open(line+4,1);char out[256];
  if(h<0)sf_log("cat: error\n");else{for(unsigned page=0;page<64;page++){long n=sf_ns_read(ns,owner,h,out,sizeof(out));if(n<0){sf_log("cat: error\n");break;}if(!n)break;console_write(out,n);}sf_ns_close(ns,owner,h);}}
 else if(!memcmp(line,"write ",6)){char*p=line+6,*text=p;while(*text&&*text!=' ')text++;uint32_t uid,gid,owner;int ir=session_identity(&uid,&gid,&owner);
  if(ir)sf_log("write: error\n");else if(*text){*text++=0;int h=shell_open(p,2);if(h==SF_NOT_FOUND){sf_ns_create_owned(ns,p,NODE_FILE,0,uid,gid,0644);h=shell_open(p,2);}long n=h<0?h:sf_ns_write(ns,owner,h,text,strlen(text));sf_log(n>=0?"write: OK\n":"write: error\n");if(h>=0)sf_ns_close(ns,owner,h);}else sf_log("write: expected path and text\n");}
 else if(!strcmp(line,"gui")){gui_line();}
 else if(!strcmp(line,"guit")||!memcmp(line,"guit ",5)){guit_line(line+4);}
 else if(!strcmp(line,"gfxbench")){gfx_bench_line();}
 else if(!strcmp(line,"bench")){ipc_bench();}
 else if(!strcmp(line,"shutdown")){sf_log("SHUTDOWN OK\n");sf_sys(SYS_SHUTDOWN,0,0,0);}
 else if(!strcmp(line,"date"))date_line();
 else if(!strcmp(line,"uptime"))uptime_line();
 else if(!strcmp(line,"reboot")){sf_log("REBOOT OK\n");int r=sf_sys(SYS_REBOOT,0,0,0);sf_log("reboot: refused code=");sf_number(-r);sf_log("\n");}
 else if(*line)sf_log("unknown command; type help\n");
}
