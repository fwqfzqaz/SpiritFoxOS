#ifndef SF_H
#define SF_H
#include <stdint.h>
#include <stddef.h>
#define SF_ABI 1
#define SF_PAGE 4096ull
#define SF_BASE 0x40000000ull
#define SF_IMAGE_MAX 0x800000ull
#define SF_PIE_MIN 0x44000000ull
#define SF_NATIVE_STATIC 0u
#define SF_NATIVE_RELATIVE 1u
#define SF_RELOCATION_MAX 256u
#define SF_STACK 0x41010000ull
#define SF_ARGS 0x42000000ull
#define SF_BUNDLE 0x60000000ull
#define SF_DMA 0x50000000ull
#define SF_DMA_BYTES 65536u
/* 用户侧 framebuffer 映射基点：仅经 SYS_FB_MAP 授权后可见。 */
#define SF_FB 0x70000000ull
#define SF_FB_BYTES 0x4000000ull
/* 匿名堆窗口：SYS_MMAP 只在该区间内建立映射（每进程独立页表）。 */
#define SF_HEAP 0x74000000ull
#define SF_HEAP_BYTES 0x4000000ull
/* 共享内存窗口：固定槽位映射，8 槽 × 8 MiB。 */
#define SF_SHM 0x78000000ull
#define SF_SHM_BYTES 0x4000000ull
#define SF_SHM_SLOTS 8u
#define SF_SHM_SLOT_BYTES 0x800000ull
/* Relocatable images occupy a separate, 2 MiB aligned arena below DMA. */
static inline int sf_image_base_valid(uint64_t base){return !base||base==SF_BASE||(base>=SF_PIE_MIN&&base<=SF_DMA-SF_IMAGE_MAX&&!(base&(SF_IMAGE_MAX-1)));}
/* 容量上限：进程/线程槽在启动期预算内可增长，硬上限由下面的常量给出。
 * 任务表与页框表都由低端身份映射覆盖（< 1 GiB），不依赖固定 BSS 页池。
 * 宿主单元测试可用 -D 覆盖为小规模，避免整表 memcpy 拖慢测试；内核构建用默认值。 */
#ifndef SF_MAX_TASKS
#define SF_MAX_TASKS 256
#endif
#ifndef SF_MAX_THREADS
#define SF_MAX_THREADS 1024
#endif
#define SF_MAX_CPUS 8
/* 低位身份映射窗口与其页数。高位 RAM 由内核另行映射。 */
#define SF_KERNEL_WINDOW 0x40000000ull
#define SF_FRAME_BYTES 4096u
#define SF_FRAME_LIMIT (SF_KERNEL_WINDOW/SF_FRAME_BYTES)
#define SF_LOW_MEMORY 0x100000ull
#define SF_ENDPOINT_SLOTS 64
#define SF_THREAD_LIMIT_MAX 32
#define SF_THREAD_STACK_BASE 0x40300000ull
#define SF_THREAD_STACK_BYTES 65536u
#define SF_CPU_WINDOW_TICKS 100u
#define SF_MSG_BYTES 4096
#define SF_ARGUMENT_MAX 8u
#define SF_ENVIRONMENT_MAX 8u
#define SF_ARGUMENT_BYTES 512u
/* SYS_TASK_STATUS must not confuse a live task with any int32_t exit code. */
#define SF_TASK_RUNNING 0x100000000ll
enum { SF_OK=0, SF_INVALID=-1, SF_DENIED=-2, SF_BAD_FORMAT=-3,
 SF_BAD_SIGNATURE=-4, SF_ABI_MISMATCH=-5, SF_DEPENDENCY=-6,
 SF_BUSY=-7, SF_DRAINING=-8, SF_TIMEOUT=-9, SF_DEVICE_GONE=-10,
 SF_NOT_SEEKABLE=-11, SF_STALE_HANDLE=-12, SF_REVOKED=-13,
 SF_RESTART_REQUIRED=-14, SF_WOULD_BLOCK=-15, SF_NOT_FOUND=-16,
 SF_READ_ONLY=-17, SF_NO_SPACE=-18, SF_EVENT_OVERFLOW=-19, SF_COMMIT_UNCERTAIN=-20,
 SF_VERSION_REJECTED=-21, SF_EXDEV=-22 };
#define SF_DEVICE_WRITE 1u
#define SF_DEVICE_ISOLATED 2u /* Kernel-reported result; never a requested right. */
#define SF_DEVICE_MODERN 4u
#define SF_DEVICE_MEMORY_BAR0 8u
/* BootArgs reports the number of mapped BAR pages in the upper byte. */
#define SF_DEVICE_BAR_PAGES_SHIFT 8u
#define SF_DEVICE_MMIO 0x51000000u
enum { SYS_EXIT, SYS_YIELD, SYS_LOG, SYS_TICKS, SYS_EP_CREATE,
 SYS_SEND, SYS_RECV, SYS_SPAWN, SYS_KILL, SYS_TASK_STATUS,
 SYS_CONSOLE_READ, SYS_SHUTDOWN, SYS_CAP_DERIVE, SYS_CAP_CLOSE,
 SYS_MAP_TEST, SYS_CAP_REVOKE, SYS_PCI_READ, SYS_PORT_IO, SYS_DEVICE_RELEASE, SYS_DMA_STATUS, SYS_TASK_PRIORITY, SYS_TASK_CAP_LIMIT, SYS_SEND_CANCEL, SYS_SPAWN_LIMITED, SYS_TASK_PAGE_LIMIT, SYS_IPC_STATS };
#define SYS_THREAD_CREATE 26
#define SYS_THREAD_LIMIT 27
#define SYS_TASK_CPU_BUDGET 28
/* 设备中断：取得当前授权设备的 INTx（写入 IOAPIC 重定向），释放，以及
 * 阻塞等待一次中断（参数为超时滴答数，0 表示无限等待）。 */
#define SYS_IRQ_ACQUIRE 29
#define SYS_IRQ_RELEASE 30
#define SYS_IRQ_WAIT 31
/* Framebuffer：PID1 授权目标进程，目标进程再把显示内存映射到 SF_FB。 */
#define SYS_FB_GRANT 32
#define SYS_FB_MAP 33
/* Reserved legacy pointer number. sf-init uses SYS_POINTER_EVENT. */
#define SYS_POINTER_READ 34
/* 匿名映射与共享内存：内核只提供机制，策略由 sf-init/sf-native 决定。 */
#define SYS_MMAP 35
#define SYS_MUNMAP 36
#define SYS_SHM_CREATE 37
#define SYS_SHM_MAP 38
#define SYS_SHM_GRANT 39
#define SYS_SHM_CLOSE 40
/* Linux 兼容入口：注册一次性的兼容描述符，以及在兼容上行调用内恢复保存帧。 */
#define SYS_COMPAT_SET 41
#define SYS_COMPAT_RET 42
/* 每线程 FS 基址与 futex 等待/唤醒；op&~128 只接受 0=WAIT、1=WAKE。 */
#define SYS_SET_FSBASE 43
#define SYS_FUTEX 44
/* Revoke only this handle's delegation branch, even for an endpoint owner.
 * The original SYS_CAP_REVOKE keeps its owner-wide endpoint semantics. */
#define SYS_CAP_REVOKE_BRANCH 45
/* 只读容量查询：返回启动期预算、槽位规模与动态页框池用量。 */
#define SYS_CAPACITY_INFO 46
/* PID 1 stages a child image for a designated PID; only that PID can redeem it. */
#define SYS_SPAWN_GRANT 47
#define SYS_SPAWN_REDEEM 48
#define SF_CAPACITY_VERSION 1u
/* Reserved legacy input-injection numbers. Drivers deliver input over IPC. */
#define SYS_INPUT_INJECT 49
#define SYS_POINTER_EVENT 50
#define SYS_AUX_IO 51
/* 只读有界启动日志：PID1 将内核环形日志文本快照复制到用户缓冲。
 * 文本每行形如 "[<ticks>][I|W|E|P] <text>"，最旧在前。 */
#define SYS_BOOTLOG 52
#define SF_BOOTLOG_BYTES 8192
/* 平台时间与电源机制：时钟三域只读查询、平台事实（RTC 世纪寄存器/ACPI
 * 复位）、RTC 锚点、PID1 对平台服务授权，以及 ACPI/键盘控制器回退重启。
 * CMOS 寄存器由 ring 3 平台服务经 SYS_PORT_IO 自行读取与解释。 */
#define SYS_CLOCK_GET 53
#define SYS_PLATFORM_INFO 54
#define SYS_CLOCK_ANCHOR 55
#define SYS_PLATFORM_GRANT 56
#define SYS_REBOOT 57
/* PID1 管理任务亲和掩码：位 i 表示允许在 CPU i 上运行；op 为 SF_LIMIT_QUERY/SET，
 * 返回该进程当前的掩码。掩码必须非零且至少包含一个在线 CPU。 */
#define SYS_TASK_AFFINITY 58
#define SF_CLOCK_MONOTONIC 0u
#define SF_CLOCK_BOOTTIME 1u
#define SF_CLOCK_REALTIME 2u
#define SF_CLOCK_F_RTC_ANCHOR 1u
#define SF_CLOCK_F_UEFI_BASELINE 2u
#define SF_CLOCK_F_DEGRADED 4u
#define SF_PLATFORM_RTC 1u
/* 平台消息端口的访问边界：拿到 platform.rtc 的任务只可 8 位写索引端口、
 * 8 位读数据端口，且索引限于时间寄存器与固件报告的世纪寄存器。 */
#define SF_PLATFORM_RTC_INDEX_PORT 0x70u
#define SF_PLATFORM_RTC_DATA_PORT 0x71u
#define SF_PLATFORM_F_RTC_CENTURY 1u
#define SF_PLATFORM_F_ACPI_RESET 2u
#define SF_BOOT_EPOCH_VALID 1u
#define SF_INPUT_KEYBOARD 0u
#define SF_INPUT_POINTER 1u
#define SF_FUTEX_WAIT 0u
#define SF_FUTEX_WAKE 1u
#define SF_FUTEX_PRIVATE 128u
enum { SF_PRIORITY_MIN=0, SF_PRIORITY_DEFAULT=1, SF_PRIORITY_MAX=3, SF_PRIORITY_AGING_TICKS=4,
 SF_PRIORITY_QUERY=0, SF_PRIORITY_SET=1 };
enum { SF_CAP_LIMIT_MAX=32, SF_LIMIT_QUERY=0, SF_LIMIT_SET=1, SF_LIMIT_USED=2 };
enum { SF_PAGE_LIMIT_MAX=4096 };
enum { SF_IPC_STATS_VERSION=1 };

enum { RIGHT_SEND=1, RIGHT_RECV=2, RIGHT_DELEGATE=4 };
enum { OP_ECHO=1, OP_ECHO_DIAGNOSTIC=2, OP_OPEN=10, OP_READ, OP_WRITE, OP_CLOSE, OP_SEEK,
 OP_POLL, OP_CREATE, OP_DESCRIBE, OP_ENUMERATE, OP_OPENAT, OP_ROOT, OP_TRUNCATE, OP_UNLINK, OP_STAT, OP_RMDIR, OP_DUP=25, OP_PREAD=26, OP_ENUMERATE_AT=27, OP_HELLO=30, OP_NATIVE_PREPARE=40,
 OP_NATIVE_STAGE, OP_NATIVE_HEALTH, OP_NATIVE_DIAGNOSTIC, OP_BLOCK_INFO=50, OP_BLOCK_READ, OP_BLOCK_WRITE, OP_BLOCK_STOP,
 OP_BLOCK_FLUSH, OP_BLOCK_WRITE_RANGE, OP_BLOCK_DMA_PROBE,
 /* 一次搬运多个连续扇区；length 为 512 的倍数且不超过 SF_BLOCK_RUN_BYTES。 */
 OP_BLOCK_READ_RUN=57,
 /* 与读运行对称的写运行；只有已声明写区间内的对齐扇区被接受。 */
 OP_BLOCK_WRITE_RUN=58,
 OP_NET_INFO=60, OP_NET_PING, OP_NET_UDP, OP_NET_TCP,
 OP_NET_DHCP=64, OP_NET_OPEN, OP_NET_SEND, OP_NET_RECV, OP_NET_CLOSE, OP_NET_LIST,
 OP_NET_BENCH=70, OP_NET_RXBENCH,
 OP_MODULE_STATUS=70, OP_MODULE_LIST, OP_MODULE_START, OP_MODULE_PREPARE,
 OP_MODULE_CANCEL, OP_MODULE_STOP, OP_MODULE_UNLOAD, OP_MODULE_ACQUIRE,
 OP_MODULE_RELEASE,
 OP_PERSIST_ATTACH_SEND=80, OP_PERSIST_ATTACH_REPLY, OP_PERSIST_MOUNT,
 OP_PERSIST_READ, OP_PERSIST_WRITE, OP_PERSIST_TRUNCATE, OP_PERSIST_STAGE,
 OP_PERSIST_INSTALL, OP_PERSIST_BEGIN, OP_PERSIST_FINISH, OP_PERSIST_REVOKE,
 OP_PERSIST_STATUS, OP_PERSIST_PACKAGE, OP_PERSIST_PREVIEW, OP_PERSIST_REVOKED,
 OP_PERSIST_DRIVER_DOWN,
 OP_FS_ATTACH_SEND=95, OP_FS_ATTACH_REPLY, OP_FS_MOUNT, OP_FS_ENTRY,
 OP_FS_FIND, OP_FS_READ, OP_FS_STOP, OP_FS_BLOCK_READ,
 /* Read-only mounted-volume metadata; never repeats trial recovery. */
 OP_PERSIST_NOTES_SIZE=103,
 /* Advisory, read-only lifecycle preflight; does not fence or stop a service. */
 OP_PERSIST_QUIESCENT=104,
 /* Root-authenticated, cached check-and-exit; ACK is not confirmed death. */
 OP_PERSIST_STOP=105,
 /* Root-only unbound candidate IPC; neither operation mounts or activates. */
 OP_PERSIST_CANDIDATE_PROBE=106, OP_PERSIST_CANDIDATE_DISCARD=107,
 /* Cached mounted state description; no recovery, writes or activation. */
 OP_PERSIST_SNAPSHOT=108, OP_PERSIST_CANDIDATE_VERIFY=109,
 /* Private provisional cap staging; never ordinary attach or activation. */
 OP_PERSIST_CANDIDATE_CAPS=115, OP_PERSIST_CANDIDATE_DRIVER_INFO=116,
 /* sf-fs writable-volume backend: whole-block writes, flush and mkfs on a
  * block device whose write grant sf-init already established. */
 OP_FS_BLOCK_WRITE=117, OP_FS_BLOCK_FLUSH=118, OP_FS_FORMAT=119,
 /* sf-fs 一次提交多个连续扇区；length ≤ SF_BLOCK_RUN_BYTES 且为 512 的倍数。 */
 OP_FS_BLOCK_WRITE_RUN=128,
 /* 安装注册表与内容寻址包存储；只有 sf-init 调用。 */
 OP_PERSIST_PKGDB_GET=123, OP_PERSIST_PKGDB_PUT=124,
 OP_PERSIST_PKG_PUT=125, OP_PERSIST_PKG_GET=126, OP_PERSIST_PKG_DELETE=127 };
/* 合成器输入与生命周期：sf-init 把串口按键转发给 sf-wm。
 * OP_WM_REGISTER 供 GUI 应用登记目录，data 为 id\0title\0。
 * OP_WM_POINTER 的 handle 携带 sf-init 打包的指针状态。 */
enum { OP_WM_INPUT=110, OP_WM_STOP, OP_WM_STATUS, OP_WM_REGISTER, OP_WM_POINTER,
 OP_WM_BENCH=115 };
/* 客户端 surface 协议（D0 临时验证轨道）：应用持有双缓冲像素 SHM，Root 校验
 * 后把 SHM 代授给 sf-wm；wm 只读映射并按 damage 合成到窗口。协议上限预留
 * 4 个 surface，D0 只使用一个前台 surface。结构体与纯函数见 surface.h，
 * 输入事件与输入环见 input_event.h。 */
#define SF_SURFACE_MAX 4u
#define SF_SURFACE_BUFFERS 2u
#define SF_SURFACE_MIN_WIDTH 320u
#define SF_SURFACE_MIN_HEIGHT 200u
#define SF_SURFACE_MAX_WIDTH 1024u
#define SF_SURFACE_MAX_HEIGHT 768u
#define SF_SURFACE_QUEUE 64u
#define SF_SURFACE_PRESENT_QUEUE 4u
enum { OP_SURFACE_ATTACH=120, OP_SURFACE_PRESENT, OP_SURFACE_DETACH };
enum { SF_FILE_READ_ONLY=1, SF_FILE_MOUNTED=2, SF_FILE_SEEKABLE=4 };
typedef struct {uint32_t bytes,type,mode,flags;uint64_t size,offset;uint64_t atime,mtime,ctime;} SfFileStat;
/* 末尾追加 Unix 秒时间戳（0 表示格式不记录）；bytes 前 32 字节布局不变。 */
_Static_assert(sizeof(SfFileStat)==56,"file stat ABI");

typedef struct {
 uint32_t size,mode,owner,faults; uint64_t last_address,probe_address;
 uint32_t source,reason,guard_intact,active_mapping;
} SfDmaStatus;
_Static_assert(sizeof(SfDmaStatus)==48,"DMA status ABI");
typedef struct {
 uint32_t size; uint16_t protocol_major,protocol_minor;
 uint32_t opcode,flags; uint64_t request_id;
 uint32_t payload_bytes,cap_count; uint64_t deadline_ns;
} SfIpcHeader;
_Static_assert(sizeof(SfIpcHeader)==40,"IPC ABI");
typedef struct {uint32_t size,version;uint64_t send_bytes,receive_bytes;} SfIpcStats;
_Static_assert(sizeof(SfIpcStats)==24,"IPC counters ABI");
/* 容量查询结果：槽位规模是编译期硬上限，task_budget 是启动期按内存折算的
 * 实际进程预算；页框池数字来自启动期内存图发现。 */
typedef struct {
 uint32_t size,version;
 uint32_t task_slots,task_budget;
 uint32_t thread_slots,endpoint_slots;
 uint32_t caps_per_task,page_frames_total;
 uint32_t page_frames_free,page_frames_used;
 uint32_t message_bytes,reserved;
 uint64_t usable_bytes;
} SfCapacityInfo;
_Static_assert(sizeof(SfCapacityInfo)==56,"capacity info ABI");
typedef struct { SfIpcHeader h; int64_t status; uint64_t handle,offset;
 uint32_t length,mode; uint8_t data[SF_MSG_BYTES]; } SfMessage;
/* 线程标志：TLS 表示 tls 字段生效，COMPAT 表示继承进程的 Linux 兼容入口。 */
#define SF_THREAD_FLAG_TLS 1u
#define SF_THREAD_FLAG_COMPAT 2u
/* 兼容线程帧页固定窗口：主线程由翻译器 mmap，同级线程用 +slot 页。 */
#define SF_COMPAT_FRAME_BASE 0x40500000ull
/* 前 24 字节与旧布局一致；size==24 的旧调用仍被接受。 */
typedef struct {
 uint32_t size,flags;uint64_t entry,argument;
 uint64_t tls;        /* flags&TLS 时作为新线程 FS 基址，否则继承创建者 */
 uint64_t clear_tid;  /* 线程退出时清零并唤醒的 futex 地址，0 表示无 */
} SfThreadRequest;
_Static_assert(sizeof(SfThreadRequest)==40,"thread request ABI");
_Static_assert(offsetof(SfThreadRequest,entry)==8&&offsetof(SfThreadRequest,argument)==16,"thread request legacy prefix");
/* Framebuffer 查询结果（SYS_FB_MAP 返回；pitch 为字节步长）。 */
typedef struct {
 uint32_t size,width,height,pitch,bpp,reserved;
 uint64_t bytes;
} SfFbInfo;
_Static_assert(sizeof(SfFbInfo)==32,"framebuffer info ABI");
typedef struct {
 uint32_t size; uint16_t abi_major,abi_minor;
 uint64_t bundle, bundle_bytes;
 uint32_t pid,manager,reply,service;
 uint32_t stdin_cap,stdout_cap,stderr_cap,root_cap;
 uint32_t argc,argv_offset,envc,env_offset;
 uint64_t dma_virtual,dma_physical;
 uint32_t device_io; uint16_t device_bdf,device_rights;
} SfBootArgs;
_Static_assert(sizeof(SfBootArgs)==96,"BootArgs ABI");
typedef struct { uint64_t physical,rva,file_bytes,memory_bytes; uint32_t flags,reserved; } SfBootSegment;
typedef struct {
 uint32_t magic,boot_type;
 uint64_t framebuffer_base,framebuffer_size;
 uint32_t width,height,pitch,bpp;
 uint64_t memory_map,memory_map_size,memory_map_descriptor_size,memory_map_entry_count;
 uint64_t acpi_rsdp,efi_runtime_services,total_memory,initrd_addr,initrd_size;
 uint32_t size,version,init_segment_count,reserved;
 uint64_t init_entry,bundle,bundle_bytes;
 SfBootSegment init_segments[8];
 /* UEFI RuntimeServices GetTime 在退出引导服务前建立的墙钟基线。
  * 无效时保持 0 且 flags 不含 SF_BOOT_EPOCH_VALID，内核不得猜测时间。 */
 uint64_t boot_epoch_seconds;
 uint32_t boot_epoch_flags,boot_epoch_reserved;
} SfBootInfo;
/* 三时钟域查询结果；realtime 的权威来源由 flags 标明。 */
typedef struct {
 uint32_t size,domain,flags,reserved;
 uint64_t seconds;
 uint32_t nanoseconds;int32_t timezone;
} SfClockTime;
_Static_assert(sizeof(SfClockTime)==32,"clock time ABI");
/* 平台事实：由固件表（FADT）解析出的只读信息。RTC 世纪寄存器索引为 0 表示
 * 主板未报告，CMOS 字段格式与时间解释由 ring 3 服务自行处理。 */
typedef struct {
 uint32_t size,flags,rtc_century,reserved;
} SfPlatformInfo;
_Static_assert(sizeof(SfPlatformInfo)==16,"platform info ABI");
typedef struct { uint64_t rva,bytes,data; uint32_t flags,reserved; } SfLoadSegment;
typedef struct { uint32_t count,bytes,env_count,reserved; uint8_t data[SF_ARGUMENT_BYTES]; } SfArguments;
typedef struct {
 uint32_t size,count; uint64_t entry,image_base;
 uint32_t grant_manager,grant_service,service_rights,grant_bundle;
 uint32_t grant_device,device_rights;
 SfLoadSegment segments[16];
 SfArguments arguments;
} SfLoadPlan;
typedef struct {uint64_t rva,memory,offset,bytes;uint32_t flags,reserved;} SfNativeSegment;
typedef struct {uint64_t entry,image_base,relocation_offset;uint32_t count,profile,relocation_count,reserved;SfNativeSegment segments[5];} SfNativePlan;
_Static_assert(sizeof(SfNativePlan)<=SF_MSG_BYTES,"native plan fits copied IPC");
void *memcpy(void *,const void *,size_t);
void *memset(void *,int,size_t);
int memcmp(const void *,const void *,size_t);
size_t strlen(const char *);
int strcmp(const char *,const char *);
int strncmp(const char *,const char *,size_t);
#endif
