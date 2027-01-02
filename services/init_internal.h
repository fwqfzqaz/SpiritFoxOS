/* sf-init 内部共享声明：仅在 init 系列编译单元中包含。
 * 拆分前这些状态与函数同处 services/init.c；按所有权拆开后由本头文件统一声明。 */
#ifndef SF_INIT_INTERNAL_H
#define SF_INIT_INTERNAL_H
#include "libsf.h"
#include "namespace_frontend.h"
#include "namespace_protocol.h"
#include "package.h"
#include "manager.h"
#include "supervisor.h"
#include "namespace.h"
#include "storage.h"
#include "persistence.h"
#include "trust.h"
#include "arguments.h"
#include "native_image.h"
#include "persist_candidate.h"
#include "storage_reply.h"
#include "persist_verify.h"
#include "persist_snapshot.h"
#include "file_rpc.h"
#include "lifecycle_rpc.h"
#include "net.h"
#include "accounts.h"
#include "session.h"
#include "console_policy.h"
#include "input_event.h"
#include "pointer_input.h"
#include "usb_input.h"
#include "launch_policy.h"
#include "pkg.h"
#include "linux_image.h"
#include "linux_blobs.h"
#include "fat_store.h"
#include "emergency_console.h"
/* 启动自检（生命周期、对象、运行时、存储、磁盘包、Linux 兼容）属于测试构建
 * 的覆盖手段，不进入产品启动路径。测试构建由 tools/test.py 打开。 */
#ifndef SF_BOOT_SELFTEST
#define SF_BOOT_SELFTEST 1
#endif

/* Linux 兼容夹具随 sf-init 内嵌，由 build/linux_blobs.S 提供。 */
extern const uint8_t __sf_linux_hello_start[],__sf_linux_hello_end[];
extern const uint8_t __sf_linux_stub_start[],__sf_linux_stub_end[];
extern const uint8_t __sf_linux_probe_start[],__sf_linux_probe_end[];
extern const uint8_t __sf_linux_translator_start[],__sf_linux_translator_end[];
extern const uint8_t __sf_linux_true_start[],__sf_linux_true_end[];
extern const uint8_t __sf_linux_false_start[],__sf_linux_false_end[];
extern const uint8_t __sf_linux_echo_start[],__sf_linux_echo_end[];
extern const uint8_t __sf_linux_seq_start[],__sf_linux_seq_end[];
extern const uint8_t __sf_linux_cat_start[],__sf_linux_cat_end[];
extern const uint8_t __sf_linux_wc_start[],__sf_linux_wc_end[];
extern const uint8_t __sf_linux_ls_start[],__sf_linux_ls_end[];
extern const uint8_t __sf_linux_sysprobe_start[],__sf_linux_sysprobe_end[];
extern const uint8_t __sf_linux_thread_start[],__sf_linux_thread_end[];
extern const uint8_t __sf_linux_musl_hello_start[],__sf_linux_musl_hello_end[];
extern const uint8_t __sf_linux_musl_libc_start[],__sf_linux_musl_libc_end[];
extern const uint8_t __sf_linux_musl_libm_start[],__sf_linux_musl_libm_end[];

typedef struct {uint32_t pid,reply,root;int lease;uint32_t uid,gid;SfEmergencyConsole emergency;} Child;
typedef struct {uint32_t pid,service,reply;} EchoPeer;

/* 全局状态：定义在 init.c；网络、投影与窗口状态定义在各自单元。 */
extern const SfBootArgs*boot;
extern uint32_t manager_ep,fs_ep,manager_reply;extern SfManager manager;extern SfNamespace*ns;
extern int runtime_slot,echo_slot;extern uint32_t runtime_pid,runtime_ep,runtime_reply,echo_pid,echo_ep;
extern uint64_t pkg_stage,pkg_stage_bytes,lib_stage,lib_stage_bytes,img_stage,img_stage_bytes;
extern uint8_t tiny_image[4096];
extern unsigned pie_sequence;
extern Child children[SF_MAX_TASKS];extern uint64_t requests;
extern unsigned namespace_lost,loader_depth;
extern uint32_t emergency_generation;
extern SfConsolePolicy*console_policy;extern const SfAccountStore*accounts;extern const SfSessionTable*sessions;
extern int password_pending;extern char password_user[SF_ACCOUNT_NAME_MAX+1];extern char password_buffer[SF_ACCOUNT_PASSWORD_MAX+1];extern unsigned password_used;
extern long pending_stage;
extern int usb_slot;extern uint32_t usb_pid;
extern EchoPeer echo_peers[SF_MAX_TASKS];extern SfSupervisor echo_watch;extern uint64_t echo_health_at;extern SfSupervisor native_watch;extern uint64_t native_health_at;extern int native_draining;
extern uint64_t lx_stage,lx_stage_bytes;
extern uint8_t lx_data[SF_PAGE];
extern int net_slot;extern uint32_t net_pid,net_ep,net_reply;extern int net_ready,net_dhcp;extern SfNetInfo net_info;
extern int wm_slot;extern uint32_t wm_pid,wm_ep,probe_pid;

/* init.c */
void sf_init_namespace_lost(void);
long console_write(const void*p,size_t n);
uint64_t echo_after(uint64_t now,uint64_t delay);
int serve_once(unsigned timeout_ms);
/* init_boot.c */
void boot_splash(void);
/* init_launch.c */
void*stage_grow(uint64_t*base,uint64_t*have,uint64_t need);
uint64_t image_capacity(const SfPackage*p,const SfPackage*lib);
int package_get(const char*name,SfPackage*p,uint64_t*base,uint64_t*have);
int spawn_package_policy(const char*name,uint32_t service,uint32_t rights,uint32_t device,uint32_t device_rights,int directory,const SfArguments*arguments,uint32_t reply,uint16_t expected_kind);
int spawn_package_device(const char*name,uint32_t service,uint32_t rights,uint32_t device,uint32_t device_rights);
int spawn_storage_package(const char*name,uint32_t service,uint32_t rights,uint32_t device,uint32_t device_rights,uint32_t reply);
int spawn_package(const char*name,uint32_t service,uint32_t rights);
int native_start_service(void);
int native_stop_service(void);
void native_supervise(void);
void native_status(void);
int launch_app_root_args(const char*name,const char*root,const SfArguments*arguments);
/* Root delegation mode: 0 = no namespace root, OPEN_READ = read-only root,
 * OPEN_READ|OPEN_WRITE = writable workload root (requires namespace.write). */
int launch_app_root_mode(const char*name,const char*root,const SfArguments*arguments,int mode);
int launch_app_root(const char*name,const char*root);
int launch_app(const char*name);
void app_reap(uint32_t pid);
int wait_app_for(uint32_t pid,uint64_t limit);
int wait_app(uint32_t pid);
int installed_preflight(const char*root);
int linux_compat_append(SfLoadPlan*plan,const uint8_t*blob,uint64_t text_bytes,uint64_t data_offset,uint64_t data0,uint64_t data1);
int linux_compat_spawn(const uint8_t*blob,uint64_t text_bytes,int mode,uint64_t foreign,const uint8_t*image,size_t image_bytes,const char*label);
int linux_compat_spawn_tool(const uint8_t*image,size_t image_bytes,const char*label);
void linux_dynamic_objects(SfLinuxObject*objs);
int linux_dynamic_load(SfLinuxObject*objs,unsigned count,SfLoadPlan*plan,SfLinuxInfo*info);
int linux_compat_run_plan(SfLoadPlan*plan,uint64_t entry_abs,const char*label,int expected);
/* init_service.c */
void manager_serve(void);
EchoPeer*echo_peer(uint32_t pid);
int spawn_echo(const char*name,uint32_t service,uint32_t rights);
void echo_forget(uint32_t pid);
int echo_start_service(void);
int echo_stop_service(void);
void echo_supervise(void);
int time_start(void);
void echo_status(void);
int echo_request(uint32_t ep,uint32_t pid,unsigned timeout_ms);
int echo_call(uint32_t ep,uint32_t pid);
int usb_start(void);
int namespace_setup(void);
void identity_setup(void);
int namespace_recover(void);
void namespace_status(void);
Child*child(uint32_t pid);
/* init_shell.c */
int session_identity(uint32_t*uid,uint32_t*gid,uint32_t*owner);
long console_read_input(void);
int shell_open(const char*path,unsigned mode);
/* 图形模块生命周期：probe=1 时注册 sf-gui-probe（gui/gfxbench），guit 传 0。 */
int gui_start(int probe);
void gui_cleanup(void);
/* init_surface.c */
uint32_t surface_session_pid(void);
int surface_session_begin(uint32_t app_pid);
void surface_session_end(void);
int surface_attach(Child*c,uint32_t sender,SfMessage*m);
void guit_line(char*line);
/* 规范化输入泵与 Root 侧输入环（PS/2 + USB + 串口 TEXT）。 */
int sf_input_next(SfInputEvent*event);
int sf_input_ring_create(uint32_t*id,SfInputRing**ring,uint32_t*bytes);
/* 应用侧有界控制台读入：仅由 trusted root 提供给 /dev/console 的读回调。 */
long console_read_app(void*,size_t);
int ipc_stats_read(SfIpcStats*s);
int ipc_copy_increased(uint64_t before,uint64_t after);
void capacity_idle_image(void);
/* K1.7 多核基准：系统调用、IPC 往返、上下文切换与 TLB 定向失效。 */
void smp_bench_line(const char*arg);
void prompt(void);
void login_attempt(const char*name,const char*password);
void command(char*line);
/* init_pkg.c：安装注册表与 module/app 命令族。 */
int pkg_state_load(void);
void pkg_module_line(char*);
void pkg_app_line(char*);
/* init_net.c */
int net_call(SfMessage*m);
int net_start(void);
void net_status(void);
void net_dhcp_line(void);
void net_ping_line(char*line);
void net_echo_bench_line(const char*text);
void net_packet_line(char*line,uint32_t opcode,const char*name);
void net_bench_line(char*line);
void net_rx_bench_line(char*line);
void net_conn_line(char*line,uint32_t opcode);
void net_conns_line(void);
/* init_projection.c */
int projection_setup(void);
/* init_selftest.c（仅测试构建） */
void sf_selftest_lifecycle(void);
void sf_selftest_objects(void);
void sf_selftest_runtime(void);
void sf_selftest_fpu(void);
void sf_selftest_storage(void);
void sf_selftest_storage_write(void);
void sf_selftest_disk_packages(void);
void sf_selftest_linux(int with_disk);
void sf_selftest_abi_corpus(void);
int sf_selftest_command(char*line);
#endif
