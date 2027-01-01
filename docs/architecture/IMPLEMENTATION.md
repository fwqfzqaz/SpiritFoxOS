# 实现边界与 ABI

日期：2026-10-24。本文说明当前代码的实际行为；原始设计说明继续作为目标规范保存。

2026-11-12 工作树的 P0 接续：命名空间目录/RAMFS/路径/描述迁入独立 sf-fs，Root 使用
认证有界客户端、generation 映射及后端代理；磁盘生命周期与易失树分离，显式确认死亡后
恢复，持久化用只读元数据重投影以保留 TRYING。Root 保留身份、授权、外壳与装载策略；
账户/会话及作者 M7 保持。实际 ELF 归属、预算、验证状态和局限见 NAMESPACE 与 PROGRESS；
完整回归未通过前不把该工作树称为已交付。

## 启动链

固件加载 `BOOTX64.EFI`。提供的 EFI stub 已扩展为：有界加载内嵌 ELF 内核；验证启动包的 SFMOD1、CBOR、SHA-256 和 Ed25519；预装 sf-init 的段；在 BootInfo 中交付段计划和只读启动包；使用最新内存映射退出 Boot Services。

Core 0 校验 BootInfo 大小、版本、内存映射边界、引导对象的 Loader 内存归属、物理与虚拟段重叠、用户入口和段权限。Core 0 不链接 ELF、SFK、CBOR 或签名解析器。它复制已装载的初始段到自己拥有的页，建立独立 CR3，然后通过 IRET 进入 CPL3。

内核固定加载到物理 32 MiB，避免固件低内存中的分配空洞。引导映射 0–4 GiB；进入任务后只有前 1 GiB 的 supervisor 恒等映射和明确建立的用户页。当前适用范围为本次验证的 QEMU q35、1–2 核（代码支持最多 8 核）、128–512 MiB 内存。

## Core 0

- GDT、TSS、IDT、双重故障 IST、用户异常回收；每 CPU 私有 GDT/TSS/故障栈/GS 基址，IDT 全核共享。
- 100 Hz LAPIC 周期抢占、0–3 基础优先级及每四 tick 等待老化，同有效级别轮转，PID 1 控制配置；SMP 下各核独立记账，仅 BSP 推进全局时间，PIT 仅作回退，所有调度与任务表修改在全局 ticket 锁内，见 SCHEDULING.md。任务槽同时表示线程：主线程承载进程级状态，`SYS_THREAD_CREATE` 创建共享 CR3、独立 16 KiB 内核栈与 64 KiB 用户栈的线程；每执行流私有 FXSAVE64/FXRSTOR64 的 x87/MMX/SSE 上下文，创建/复用时完整清零、默认舍入控制；明确禁用 AVX/OSXSAVE，具体边界见 SCHEDULING.md。线程上限（`SYS_THREAD_LIMIT`）与 100 tick 窗口 CPU 预算（`SYS_TASK_CPU_BUDGET`）按主线程记账。
- 启动期内核页框池：从 EFI 内存图发现可用区（Conventional 与可回收的 BootServicesCode/Data），裁剪到 `[1 MiB,1 GiB)` 并避开内核镜像，用位图 + owner 表按 pid 归属，失败与退出时回收；256 MiB 机型约 49k 帧（193 MiB）。没有物理内存通用分配服务或按需分页。
- 4 KiB 用户页、只读代码和常量、RW/NX 数据与栈、未映射栈保护页、只读 BootArgs。映射计划拒绝 W+X、重叠、越界和不可执行入口。
- 进程内端点能力、32 个能力槽、权利衰减、句柄 generation、端点整体撤销、8 条有界队列、复制消息和接收截止时间。
- 保留可裁剪的串口日志和恢复控制台。串口 IRQ 输入队列 256 字节，溢出显式报告。

任务槽上限为 256（线程槽 1024），端点上限为 64；进程预算按启动页框数 `frames/128` 推导并夹在 8..256，经 `SYS_CAPACITY_INFO` 只读可见。启动管理器持有原型根权限；普通应用不能创建其他地址空间、杀进程、读取控制台、读取 PCI 配置或关闭系统。没有开放通用物理页/MMIO/DMA 映射接口，`SYS_MAP_TEST` 一律拒绝；另有真实恶意装载计划测试覆盖内核映射校验。M5 新增 root 专用 PCI 只读查询、由 root 指定设备的单一拥有者授权、受限端口 I/O 和设备撤销机制；virtqueue 与块协议不在内核中。

能力可随 IPC 转移一条：`cap_count=1` 时发送方 `handle` 指定能力，内核要求发送方持有 `RIGHT_DELEGATE`，接收方在 RECV 时得到同权新句柄；队列交付与阻塞直递走同一安装路径，发送后被撤销或端点重生则交付消息时按 `SF_REVOKED` 清空能力。每个能力记录父能力的 PID、槽位和 generation；`SYS_CAP_REVOKE` 由端点所有者调用时仍回收整条端点，其他持有者只撤销自己这一支及其后代，父能力与同层兄弟保持。`SYS_CAP_REVOKE_BRANCH=45`显式只撤销当前句柄及后代，即使调用者是端点所有者，也保持其他父/兄弟引用；旧调用的整端点语义保留。进程退出不级联撤销已授出的子能力，仍按最后引用回收端点。IPC 消息上限为固定 `SfMessage`（4168 字节，其中正文数据 4096 字节），采用 ABI 1 的 40 字节头；拒绝 cap_count>1。匿名映射由 `SYS_MMAP`/`SYS_MUNMAP` 提供 `[0x74000000, 0x78000000)` 窗口，共享内存由 `SYS_SHM_CREATE/MAP/GRANT/CLOSE` 提供固定 8 槽，创建者可写、被授权者只读，页归创建者 PID 记账。调用优先级继承仍不提供；大消息以共享内存取代复制路径。

关闭最后一个能力引用会回收端点；存在派生或跨任务引用时保持有效，拥有者退出仍整体撤销。设备 MMIO 页可由获授驱动直接访问，但不能作为系统调用复制缓冲区；普通 DMA RAM 不受该限制。返回用户态之前检查 RSP canonical 性。`SYS_TASK_STATUS` 对活任务返回 64 位 `SF_TASK_RUNNING (0x100000000)`，死亡任务返回有符号 int32 退出码；这是未冻结 ABI 的语义修订，所有当前服务已同步重建。修复及回归见 `../quality/SECURITY.md`。

## 用户态服务

sf-init 在一个用户态二进制中组合模块管理、sf-process、sfexec、namespace、RAMFS、`/disk` 节点投影和简化 stdio 策略。回显服务、sf-native、sf-virtio-blk、sf-persist 与 sf-fs 分别运行在独立地址空间；固定文件存储与更新状态机只存在于 sf-persist，通用文件系统驱动与文件服务只存在于 sf-fs，sf-init 分别通过有界持久化/文件 RPC 访问。echo 每实例、native、块设备、持久化与文件系统服务的回复分别使用私有端点；echo 新旧代可以共存，停止和启动分配失败会回收对应回复能力。shell、磁盘解析和普通文件逻辑不在内核中。

块设备回复使用每个驱动实例独立的端点，开始失败或停止完成后撤销；应用 namespace 请求不会被同步块 RPC 等待消费，冷缓存并发读和反复重启验证见 SECURITY.md。

sf-native 接收 `OP_NATIVE_PREPARE`，验证应用签名、类型、运行时身份与段布局，返回有界的 native 装载计划。来源可以是只读 bundle，也可以是 sf-init 从磁盘经按需增长的匿名映射载入、再通过 `SYS_SHM_*` 共享内存只读映射交给运行时的有界包体；装载容量只受页配额约束，不再有固定快照上限。sf-init 将计划与同一包核对，准备映像，再由 Core 0 独立校验映射与复制数据。native 回复有独立端点，重启时撤销重建，已有应用请求不会被装载等待消费。应用持有运行时租约，退出和失败时释放；运行时死亡返回可诊断状态并允许受控重启。

管理器有生命周期状态、依赖 DAG 检查、唯一 generation、准入门和资源账本。忙停止返回阻塞，取消后恢复 ACTIVE；替换采用新旧实例并存。M5 将挂载依赖、打开对象和 DMA 账本接入实际驱动生命周期；M6 将实际同步磁盘事务接入 dirty 资源和卸载门。早期 timer、mapping、IRQ 等资源注入测试仍仅验证回收门控。生命周期 RPC 由 `services/lifecycle_rpc.c` 分发在 manager_ep/manager_reply 上：内核提供的真实发送者必须为根，操作覆盖状态、列表、启动、准备、取消、停止、卸载和资源租约；分发层只做身份检查与状态机调用，不复制状态转换，非根请求按 SF_DENIED 拒绝且不泄露槽位信息。跨服务通用健康协议、在途取消/确认排空、并发事务、在线迁移与状态迁移仍需后续实现。

应用文件 RPC 使用独立的 fs_ep 通道；manager_ep 保留给生命周期 RPC，普通应用没有该端点。文件分发仍由 sf_file_dispatch 处理，并在内核已有 length<=4096 检查之外，独立拒绝超长读写与列举；原调用权限和回收语义不变。命名空间包含目录、1 KiB 内存文件、管道、控制台和最大 128 KiB 的只读磁盘文件。open 有独立偏移，dup 共享 open-description，并保留挂载租约至最后一个引用关闭。支持 `/disk` 的受控挂载/卸载；文件和目录的活跃句柄都会阻止卸载，磁盘条目由 sf-fs 的 `OP_FS_ENTRY/FIND/READ` 投影而来。namespace 路径为 UTF-8，拒绝 `.`/`..`、重复与尾随斜线；FAT32 路径额外限制为可打印 ASCII，长文件名仅支持 ASCII。新增目录句柄 openat 和读写权限衰减；`runat` 按签名 namespace.read 请求与显式目录选择授予只读目录，应用经真实 IPC 相对打开、列举和读取，退出/故障/超时回收引用。普通 run 仍只授予控制台写入。没有符号链接、动态挂载视图或完整身份策略，协议和边界见 `NAMESPACE.md`。

多用户身份位于用户态：`config/accounts.txt` 在构建期生成加盐摘要账户表并嵌入签名 sf-init；`services/session.c` 维护四个有界控制台会话，启动时自动建立 uid 0 会话，`login/logout/whoami/users/sessions` 管理当前附着身份。命名空间节点新增所有者 uid/gid 与九位模式，非 root 打开需目标权限并逐层通过目录 execute，创建/删除还要求父目录 write+execute；`/home/<name>` 为 0700，`/tmp` 为 0777，无 sticky 位。应用与 shell 的文件 RPC 由真实发送者 PID 映射到 `Child.uid/gid`，服务端 `sf_file_dispatch_as` 强制检查；会话 owner 使用高位标签，避免与 PID 句柄空间混淆。管理命令与 `run installed` 仅 root 会话可用。账户/权限/会话的格式、边界与限制见 `SESSIONS.md`。

M6 新增 `/persist/notes` 的 16 KiB 有界读写适配器，每次成功 write 完成固定文件提交与设备 flush。卷、安装与更新状态机运行在 `sf-persist.sfmod`：sf-init 用 `SYS_CAP_DERIVE` 派生并转移块端点能力，再通过 4096 字节分块的持久化 RPC 读写、暂存和安装；`/persist` 投影、`RES_DIRTY` 租约与驱动重启流程仍由 sf-init 负责。卷上最多六个 16 KiB 文件，用于签名应用 A/B 包、选择器、密钥撤销记录与模块/应用安装注册表 `/boot/pkg.db`。安装先验证类型、ABI、运行时与签名，将备用包与 PENDING 记录一起提交；运行时再次验证固定快照。试运行前持久记录 TRYING，按时退出 0 后确认，失败或中断回退已确认槽，应用身份与包摘要绑定。已确认包的签名数字版本形成软件下限，拒绝降级与同版本换包，精确重装不写盘；候选执行时再次验证版本策略。写/flush 失败停止准入，重挂载或重启后恢复。格式、错误模型与限制见 `PERSISTENCE.md` 和 `PERSISTENCE.md`；它不是完整 POSIX 文件系统或全局更新系统。

包验证使用构建时生成的双锚点信任集合（`services/trust.c`），boot bundle、磁盘包与持久化安装统一经过信任存储；运行期撤销把签名者 key_id 持久化到事务键 `/boot/revoked`，挂载时在任何包重新验证之前加载。被撤销签名者的有效签名按 `SF_REVOKED` 拒绝，与 `SF_BAD_SIGNATURE` 区分。`revoke-key` 要求目标包当前仍有有效锚点签名，重复撤销幂等。撤销上限 4 个 key_id；语义与限制见 `PERSISTENCE.md`。

统一句柄新增 truncate 与 RPC：RAMFS 和持久化笔记可缩短、清空或补零扩展，保持句柄偏移；只读委派不能截断。笔记长度变化走同一事务引擎，同长度不改盘，失败停止准入并允许释放 dirty 引用。实际恢复与权限边界见 `NAMESPACE.md`，没有增加磁盘格式或通用文件创建/删除能力。

## native 包子集

公开容器字段、签名消息和 CBOR 限制遵守设计说明 v0.2。包解析上限 32 MiB、64 个段、64 KiB 清单和 16 层 CBOR。入口必须在 RX 文件内容内。映射段页粒度不重叠；间隙必须全零；尾随字节拒绝。校验与装载使用同一只读 bundle 或由受信任进程服务固定的私有磁盘快照。

静态包仍在 `0x40000000` 运行；新增 relative-v1 APP 使用位置无关代码和至多 256 个有界相对修正，交替在 `0x44000000`/`0x46000000` 执行。目标完整位于 RW 段，加数指向映像内实际段，拒绝代码写、重复、越界、负加数和未声明子表。sf-native 验证并返回计划，sf-init 对照同一包后准备映像，Core 0 独立检查基址与段并复制私有页；没有 ELF/重定位解析器进入内核。映像上限 8 MiB，暂存区改由 `SYS_MMAP` 按各映射段页对齐总长按需增长、装载后 `SYS_MUNMAP`，不再有固定 1280 KiB 上限；应用自身计划五段。带 `native_imports` 的应用只绑定一个认证运行时库 `sf-libsf.sfmod`：`sf_native_link` 把库段追加到 `page_up(应用页对齐总长)`，合并计划最多八段，按（名称, ABI）填充 RW 槽为 `image_base+库偏移+导出RVA`。当前 POSIX 子集提供 19 个导出：`open/read/write/close/lseek/fstat/stat/getpid/_exit/sleep/printf/puts/getenv/__errno_location/strerror/malloc/free/calloc/realloc`，能力模型保持只读；多库依赖、TLS、惰性绑定和完整 POSIX/libc 尚未实现，完整格式见 `NATIVE.md`。

用户栈顶 `0x41010000`，大小 64 KiB；只读 BootArgs 在 `0x42000000`，显式调用支持最多八个 argv 和八条环境，头保持 96 字节，规范偏移表和字符串使对象总长最多 608；无显式调用数据保留旧 argc=envc=0/96 字节布局，不继承宿主或上次进程环境。Core 0 独立校验和复制载荷，SDK 与词法规则见 `APP_SDK.md`。只读启动包在 `0x60000000`，仅授予初始任务和 native 运行时。BootArgs 原 24 字节保留区现用于可选设备授权信息；驱动的 64 KiB 固定 DMA 区位于 `0x50000000`，普通应用没有该映射。普通应用通过 `_sf_start` 进入 main，并通过退出系统调用回收。

Linux 兼容入口是同一 `int 0x80` 路径上的可选分支：进程经 `SYS_COMPAT_SET` 注册后，内核把完整 `Frame` 写入其 RW NX 帧页并跳到 RX handler，翻译器用新增的 `int 0x81`（IDT 向量 129，DPL3）调用原生系统调用，最后以 `SYS_COMPAT_RET` 从内核保留副本恢复寄存器。未注册进程的 `int 0x81` 返回 `SF_DENIED`；嵌套计数不为 1 时终止进程。帧页内容只作为参数副本，恢复路径不信任 CPL3 可写内存。

S3 的翻译器是独立位置无关 blob，随 sf-init 追加为 RX/RW 两段：`.text`+`.rodata` 位于段基址，静态数据固定在偏移 `0x10000` 的 RW 页，入口必须位于 blob 偏移 0。构建期拒绝任何 `.rela*`/`.rel*`、校验数据页不超过 4 KiB，并用内容摘要打破 Zig 对 `.incbin` 外部文件的缓存盲区。翻译器无动态分配：fd 表 32 项、pipe 槽 4 个（各 4 KiB 环形缓冲）、1 MiB 有界 `brk`，文件 RPC 沿用 `SfFileClient` 并通过 `int 0x81` 到达 sf-init。sf-init 为每次工具运行打开只读磁盘根、创建私有回复端点、以既有 `SfLoadPlan` 装载 ELF 并登记子进程，退出统一回收；内核与 BootArgs ABI 未新增字段。

S4 把兼容上行改为每线程：主线程经 `SYS_COMPAT_SET` 注册入口与帧页并登记进程级标记，`SfThreadRequest.flags` 的 `COMPAT` 位让新线程继承入口、分配到 `SF_COMPAT_FRAME_BASE` 起按槽位递增的独立帧页，并把该线程用户栈顶作为翻译器栈（入口在 `int 0x80` 时由 `r10` 传入，handler 直接 `mov %r10,%rsp`）。`TLS` 位把 `tls` 写入新线程的 `fs_base`，`arch_task` 每次切换写 `IA32_FS_BASE`，`SYS_SET_FSBASE` 立即生效。`clone` 在子栈顶 −256 处构造启动块（完整帧 + 子栈顶），新线程首条指令 `_sf_thread_trampoline` 恢复寄存器、切栈并以 `rax=0` 跳回 syscall 返回点，从而仿真 clone 的双返回；`clear_tid` 在就绪前写入 tid、退出时清零并 `futex_wake`。`SYS_FUTEX` 提供 WAIT/WAKE（忽略 private 位），超时复用 `ipc_deadlines`，10 ms tick 决定精度。

本开发版本保持 BootArgs 固定头 96 字节，把尾部设备 BDF 的高 16 位定义为 device_rights；装载计划相应字段传递显式写权。只读驱动模式和带 FLUSH 的可写模式分别协商。尚未冻结 ABI，不承诺兼容此前构建的设备驱动包。

设备释放先复位并确认状态、禁用 PCI Bus Master，再撤销 I/O 权和可选 IOMMU context。DMA 页始终保留；只有旧地址空间销毁后才允许新驱动使用。复位或失效不能确认时进入隔离状态并禁止新授权。默认无 DMAR 时是 legacy 可信驱动模式；QEMU q35 可选 Intel VT-d + modern virtio ACCESS_PLATFORM，实际把未授权 RAM DMA 阻止在设备页表之外。完整限制见 `IOMMU.md`。

VT-d 实现验证 ACPI/DMAR，发布一个 BDF 的固定 64 KiB DMA 域并执行同步失效；没有通用恒等 DMA 映射。支持已核实的 modern BAR4 布局，驱动仅获授其 16 KiB uncached MMIO。BootArgs 新增只由内核报告的 ISOLATED/MODERN 标志，`dma_physical` 在隔离模式表示 IOVA，`device_io` 在 modern 模式表示用户 MMIO 基址。固定头仍为 96 字节，尚未冻结。

内核 VT-d 控制 MMIO 是 supervisor/NX，普通应用实际访问会页故障。越界 DMA 的硬件记录触发驱动复位、撤销、终止与永久设备隔离，测试再次创建拥有者也被内核拒绝。该范围不包括中断重映射、ACS、真实硬件和任意设备；不将 QEMU RAM DMA 负例称为完整物理设备安全证明。

## 构建与信任

构建支持 Linux 与 Windows 宿主，均使用 Zig 0.13.0 的 Clang/LLD；Linux 使用系统 qemu-system-x86_64 与 OVMF 固件，EFI stub 仍以 windows-gnu 目标产出 PE/COFF。UEFI 以 PE32+ 直接链接，EFI_STATUS/UINTN 使用明确 64 位类型，入口预留 MS ABI shadow space。内核仍以 ELF 作为固件内嵌中间产物。

内嵌文件使用按内容摘要命名的 `.incbin` 输入，防止编译缓存重复嵌入旧镜像。开发种子、备用种子、工具、缓存、共享库、镜像和日志均被 Git 忽略。

包签名使用 [Monocypher 4.0.3](https://monocypher.org/download/)，许可保留在 `vendor/monocypher/LICENCE.md`。启动器、管理器、持久化与 native 运行时共用构建时固化的最多八个公钥，支持 module/app 用途、撤销拒绝与 shell 查询；默认模块与应用分别使用两个不同开发公钥，无交叉用途。格式、旧单密钥显式迁移、轮换顺序和已确认包撤销后的恢复限制见 `TRUST.md`。签名验证不是 UEFI Secure Boot，也不构成完整硬件信任链；在线策略更新与独立生产根保护仍未实现。

模块登记依赖固定到提供者 generation，登记槽复用不会让旧消费者绑定新模块；启动/停止对全部依赖预检后统一记账，计数和代次耗尽失败关闭。管理器仍与 sf-init 合并，echo/native 已支持进程死亡和有界健康失败恢复，native 故障等待已有应用租约排空；完整生命周期 RPC、一般健康/挂起监督和状态迁移尚未提供，详见 LIFECYCLE.md。

进程标识在每次启动内从 1 到 INT32_MAX 单调分配，保持 task_new/SYS_SPAWN 的正值成功约定。到达上限后在任何任务状态/地址空间修改前拒绝；后续分配失败已取出的标识也不再复用。当前没有代次化 PID 循环，耗尽需重启。

PID 1 完成签名和装载策略检查后，可用 `SYS_SPAWN_GRANT` 为一个存活 PID 核准一次子进程创建。内核复制计划和至多 256 KiB 的镜像段，当目标 PID 通过 `SYS_SPAWN_REDEEM` 提交对应票据时才创建地址空间，并应用核准的页预算。子进程的计划不含端点、bundle 或设备授予。内核同时只保留一个待用票据，重复核准返回 `SF_BUSY`。票据使用后无论创建成功或失败都被清除，目标进程退出或 PID 1 用三个零参数撤销时也会清除票据和镜像副本。现有 `SYS_SPAWN` 和 `SYS_SPAWN_LIMITED` 仍限 PID 1。

已安装调用在 TRYING 前预检 native 可用性和有效包的目录能力，拒绝无效调用时保留候选；只读预览与实际执行读取分离，后者仍要求已进入 TRYING 并重新认证，详见 PERSISTENCE.md。

RAM命名空间新增受信任shell的rm/mkdir和OP_UNLINK(22)。可写目录权限、相对路径当前只读/挂载父节点、普通RAM类型及所有打开引用均在用户态服务中检查；无引用才回收节点。原有节点/句柄容量不变，普通应用仍只读，持久化格式未改变。完整结果见TESTING和PROGRESS。

OP_STAT(23)提供32字节句柄元数据，报告当前类型、描述模式、节点标志、大小和共享偏移，不访问后端或改变权限。消费句柄的文件RPC先拒绝非零高32位，避免整数窄化别名及CLOSE根记账不一致。记录和路径shell查询见NAMESPACE.md。

命名空间新增OP_RMDIR(24)与shell rmdir，仅回收没有任何打开描述或后代节点的可写、未挂载RAM目录；与unlink共用当前祖先/只读/路径检查，规范句柄和只读委派保持。根目录及递归删除不支持，规则见NAMESPACE.md。

新增只读系统投影（NODE_PROJECTION，类型6）：`/proc/{uptime,ipc-stats,self/status,children}` 与 `/sys/{modules,devices,dma}`。投影不缓存载荷，每次读取由 sf-init 依据既有授权快照生成至多 1 KiB 文本；支持顺序读、定位读和 seek，但拒绝写入、截断、删除及在投影目录内创建，`/proc`、`/proc/self` 与 `/sys` 目录本身受只读保护。该能力不新增内核系统调用，不改变 ABI、权限模型或持久化格式。为容纳八个投影节点并保持整个 native 映像在 2 MiB 上限内，节点数组先由 32 增至 46；随暂存区收缩与装载缓冲合并释放空间后，节点上限进一步增至 128，描述表扩至 64、句柄表扩至 128，服务中的扫描上限同步替换为 `SF_NS_NODE_MAX`/`SF_NS_DESCRIPTION_MAX`/`SF_NS_HANDLE_MAX`。

公开 native 文件客户端 SDK 见 APP_SDK.md：私有端点上串行调用，实际 PID/协议/请求与返回约束验证、固定截止时间、单调编号和错误时保留输出；封装既有协议，目录权限保持。SDK 仅链接至新探针，既有包与持久化槽预算保持。

新增有界图形纵向切片：`kernel_main` 保存并校验固件 framebuffer（4 KiB 对齐、≤32 MiB、pitch*height 不越界），非法则视为无图形。ABI 追加 `SF_FB=0x70000000`、`SfFbInfo`（32 字节）、`SYS_FB_GRANT(32)` 与 `SYS_FB_MAP(33)`；仅 PID 1 可授权单一目标 PID，被授权进程再经 `space_map_fb` 逐页映射为 RW+NX+缓存禁用（不置 MMIO 标记，不占私有数据页）。新增 ring-3 `sf-wm.sfmod`（`org.spiritfox.wm`，无额外能力）与纯 C 布局核心 `services/tiling.c`：4 工作区 × 16 列 × 8 窗口、列内纵向堆叠、列宽/窗口高度千分比、水平滚动、consume/expel 与焦点夹紧，全部固定数组无堆。合成器绘制 32px 上栏/列/窗口/焦点环并输出 `WM: fb=... checksum=...` 状态行；`sf-init` 新增 root 命令 `gui`，经现有模块生命周期启动合成器、`SYS_FB_GRANT` 授权、把串口字节以 `OP_WM_INPUT` 作为 SFK 文本输入转发，`Ctrl-]` 发送 `OP_WM_STOP` 并回收，期间继续驱动既有服务监督。指针报文、加速和屏幕坐标在 `sf-init.sfmod` 处理，`sf-wm` 继续消费 `OP_WM_POINTER` 快照。USB 主机控制器和 HID 运行在 `sf-usb.sfmod`，模块通过私有能力 IPC 发送输入。PID 1 可选择通用 PCI BAR0 授权，内核按实际 BAR 大小映射至多 64 KiB，拒绝与固件保留内存和核心 MMIO 重叠，继续独立授权 DMA。新增宿主测试 `test_tiling` 与 QEMU `qemu_gui_test.py`（`-display none -vga std`，通过 QMP 注入 PS/2 位移与左键，断言上栏/搜索/工作区操作、旧快捷键失效与至少两个不同的 framebuffer 校验和，退出后 shell 可用）。既有串口/VNC 路径与 ABI 编号不变，详见 GRAPHICS.md。

## 模块接口纪律

规范见[内核—模块接口契约](MODULE_INTERFACE.md)。本节的结论只有一句：**内核向模块提供的唯一调用通道是 `include/sf.h` + `include/libsf.h`，模块源码中出现通道之外的调用即视为缺陷。**

当前事实：

- 内核公开 59 个 `SYS_*`（编号 0–58），全部在 `kernel/core.c` 的 `syscall()` 与 `kernel/ipc.c` 的 `ipc_syscall()` 中实现；模块侧统一经 `int $0x80` 进入，`libsf.h` 的 `sf_sys` 是唯一原语。
- `services/` 中直接写 `sf_sys(SYS_*)` 的调用点有 323 处，具名包装只覆盖其中一部分。这属于接口易用性缺口（契约 G2），不改变"经由唯一入口"的判定。
- `libsf.h` 只有三参数原语，而 `SYS_FUTEX` 的 `WAIT` 需要 `r10` 传截止时间（契约 G1）。这是当前唯一的"接口不完整导致裸调用"实例。

已知裸调用与例外（逐项判定，不得扩散）：

| 位置 | 形式 | 判定 | 处置 |
| --- | --- | --- | --- |
| `services/program.c` 容量压测 | 内联汇编 `int $0x80` 调 `SYS_FUTEX` | 违规，根因是 G1 | K3.5 补 `r10` 封装后改为封装调用 |
| `services/program.c` `ROLE==13` | 非法 `rsp` 后 `int $0x80` | 自检负例，例外 | 仅保留在自检角色 |
| `services/start.S` | 入口跳板的退出调用 | 进程入口汇编，例外 | 仅用于 `_sf_start` 返回后的退出 |
| `services/init_shell.c` | 字节数组生成含 `int $0x80` 的子进程映像 | 压测生成代码，例外 | K3.1 后用真实模块替代 |
| `services/linux_compat.c` | `int $0x81` 兼容上行 | 可选轨道独立入口，例外 | 不属于模块 ABI，不扩用 |

复查命令：`grep -rn 'int \$0x80\|int \$0x81' services apps include`。K3 完成时，除上表例外外应无输出。

## 失败语义目录（R8）

架构不变量要求每个接口有上限、错误码与回收路径。下表由
`python3 tools/failure_semantics.py --write` 从 `include/sf.h`、
`include/namespace_protocol.h`、`tools/package/sfpack.py`、
`tests/failure-semantics.json` 与 `tests/manifest.json` 生成；新增
`SYS_*`/`OP_*` 若未在目录登记，或目录引用了不存在的符号、错误码、常量、
测试，或包清单上限发生漂移，`--check` 与 CI 直接失败。

<!-- BEGIN GENERATED:failure-semantics -->
<!-- 由 `python3 tools/failure_semantics.py --write` 生成；来源：tests/failure-semantics.json、include/sf.h、include/namespace_protocol.h、tools/package/sfpack.py、tests/manifest.json。请勿手改；新增 SYS_*/OP_* 必须先在目录登记。 -->
| 服务 | 接口 | 上限 | 错误码 | 回收路径 | 测试 |
| --- | --- | --- | --- | --- | --- |
| Core 0 启动/日志/退出 | `SYS_EXIT`、`SYS_YIELD`、`SYS_LOG`、`SYS_TICKS`、`SYS_CONSOLE_READ`<br>`SYS_SHUTDOWN`、`SYS_BOOTLOG` | 启动日志缓冲 SF_BOOTLOG_BYTES=8192 B；串口输入队列 256 B；日志环形缓冲有界，最旧在前 | `SF_INVALID`、`SF_DENIED`、`SF_NO_SPACE` | 调用不保留内核对象；SYS_BOOTLOG 只复制快照；SYS_SHUTDOWN 不返回；控制台读取失败不消费输入 | `qemu_test.memory_128`、`qemu_user_test`、`test_ipc_stats` |
| Core 0 平台时间与电源 | `SYS_CLOCK_GET`、`SYS_PLATFORM_INFO`、`SYS_CLOCK_ANCHOR`、`SYS_PLATFORM_GRANT`、`SYS_REBOOT` | 时钟三域只读；平台事实 16 B 且仅 PID1 或持有 platform.rtc 授权的模块可读；CMOS 端口仅向该授权开放 8 位索引写/数据读且索引限于时间字段与世纪寄存器；锚点墙钟限制在 2000-01-01..9999-12-31，时区偏移限制在 ±1440 分钟；重启仅 PID1 | `SF_INVALID`、`SF_DENIED`、`SF_NOT_FOUND`、`SF_TIMEOUT`、`SF_BUSY`、`SF_BAD_FORMAT`、`SF_DEVICE_GONE` | 查询不分配对象；否定/超时/校验失败不修改锚点；平台授权随目标任务槽位回收；重启路径按 ACPI reset→0xCF9→i8042→三重故障回退，不静默返回成功 | `test_time`、`test_platform_syscall`、`qemu_platform_test` |
| Core 0 保留编号 | `SYS_POINTER_READ`、`SYS_INPUT_INJECT`、`SYS_POINTER_EVENT`、`SYS_AUX_IO`、`SYS_MAP_TEST` | 保留编号，不提供新语义；SYS_MAP_TEST 恒定拒绝；输入由 ring 3 驱动经 IPC 投递 | `SF_INVALID`、`SF_DENIED` | 不分配页、能力或设备；拒绝路径不改变调用者状态 | `test_cap_limit`、`qemu_security_test` |
| Core 0 任务生命周期 | `SYS_SPAWN`、`SYS_KILL`、`SYS_TASK_STATUS`、`SYS_SPAWN_LIMITED`、`SYS_SPAWN_GRANT`<br>`SYS_SPAWN_REDEEM`、`SYS_CAPACITY_INFO` | SF_MAX_TASKS=256；预算由启动页框数按 frames/128 推导并夹在 8..256；SYS_CAPACITY_INFO 只读 | `SF_DENIED`、`SF_INVALID`、`SF_NO_SPACE`、`SF_BUSY`、`SF_NOT_FOUND` | 退出/被杀回收页框、能力、内核栈与线程；一次性票据在兑现或过期后失效；失败不创建半成品地址空间 | `test_task_pid`、`test_capacity`、`test_spawn_grant`、`qemu_capacity_test` |
| Core 0 任务预算 | `SYS_TASK_PRIORITY`、`SYS_TASK_CAP_LIMIT`、`SYS_TASK_PAGE_LIMIT`、`SYS_TASK_CPU_BUDGET`、`SYS_TASK_AFFINITY` | SF_CAP_LIMIT_MAX=32；SF_PAGE_LIMIT_MAX=4096；优先级 SF_PRIORITY_MIN..SF_PRIORITY_MAX；CPU 窗口 SF_CPU_WINDOW_TICKS=100；亲和掩码位数为 SF_MAX_CPUS 且必须含在线核 | `SF_INVALID`、`SF_DENIED`、`SF_NO_SPACE`、`SF_NOT_FOUND` | 调低上限不回收已持有资源；超限请求拒绝且不改变配置；查询不改变状态 | `test_cap_limit`、`test_memory_quota`、`test_page_limit`、`test_scheduler`、`qemu_page_quota_test` |
| Core 0 线程与 futex | `SYS_THREAD_CREATE`、`SYS_THREAD_LIMIT`、`SYS_SET_FSBASE`、`SYS_FUTEX` | SF_MAX_THREADS=1024；每任务线程上限 SF_THREAD_LIMIT_MAX=32；栈 SF_THREAD_STACK_BYTES=65536 | `SF_NO_SPACE`、`SF_INVALID`、`SF_DENIED`、`SF_TIMEOUT` | 线程退出回收用户/内核栈与 TLS；clear_tid 清零并唤醒；futex 等待不持有内核对象 | `test_threads`、`qemu_fpu_test`、`qemu_priority_test` |
| Core 0 端点与消息 | `SYS_EP_CREATE`、`SYS_SEND`、`SYS_RECV`、`SYS_SEND_CANCEL`、`SYS_IPC_STATS` | SF_ENDPOINT_SLOTS=64；SF_MSG_BYTES=4096；每端点 8 条有界队列；每任务 SF_CAP_LIMIT_MAX=32 句柄 | `SF_WOULD_BLOCK`、`SF_TIMEOUT`、`SF_BUSY`、`SF_DENIED`、`SF_STALE_HANDLE`、`SF_REVOKED`、`SF_EVENT_OVERFLOW`、`SF_INVALID` | 关闭最后引用回收端点；撤销清空排队能力；取消只撤回本发送；统计只读不分配 | `test_ipc`、`test_ipc_budget`、`test_ipc_cancel`、`test_ipc_stats`、`qemu_ipc_cancel_test`、`qemu_ipc_stats_test` |
| Core 0 能力句柄 | `SYS_CAP_DERIVE`、`SYS_CAP_CLOSE`、`SYS_CAP_REVOKE`、`SYS_CAP_REVOKE_BRANCH` | SF_CAP_LIMIT_MAX=32；权利 SEND/RECV/DELEGATE 只减不增；句柄 generation 校验 | `SF_DENIED`、`SF_STALE_HANDLE`、`SF_REVOKED`、`SF_NO_SPACE`、`SF_INVALID` | 关闭/撤销回收本分支与后代；已授出子能力不级联；父与兄弟引用保持有效 | `test_cap_limit`、`test_ipc_revocation`、`test_ipc_branch`、`qemu_ipc_revocation_test`、`qemu_ipc_branch_test` |
| Core 0 匿名映射与共享内存 | `SYS_MMAP`、`SYS_MUNMAP`、`SYS_SHM_CREATE`、`SYS_SHM_MAP`、`SYS_SHM_GRANT`<br>`SYS_SHM_CLOSE` | SF_HEAP_BYTES=64 MiB；SF_SHM_SLOTS=8；SF_SHM_SLOT_BYTES=8 MiB；页配额 SF_PAGE_LIMIT_MAX=4096 | `SF_NO_SPACE`、`SF_INVALID`、`SF_DENIED`、`SF_BUSY`、`SF_NOT_FOUND` | munmap/close 回收页框与槽位；映射失败不留半成品；共享页归创建者 PID 记账 | `test_shm`、`test_memory`、`test_memory_quota`、`qemu_page_quota_test` |
| Core 0 设备、DMA 与中断 | `SYS_PCI_READ`、`SYS_PORT_IO`、`SYS_DEVICE_RELEASE`、`SYS_DMA_STATUS`、`SYS_IRQ_ACQUIRE`<br>`SYS_IRQ_RELEASE`、`SYS_IRQ_WAIT` | 单设备单拥有者；MMIO 基址 SF_DEVICE_MMIO；DMA 窗口 SF_DMA_BYTES=65536；IRQ 等待按滴答超时 | `SF_DENIED`、`SF_INVALID`、`SF_DEVICE_GONE`、`SF_BUSY`、`SF_TIMEOUT` | release 撤销 MMIO/DMA/IRQ；热移除返回 SF_DEVICE_GONE；超时不持有中断；失败不留下授权 | `test_iommu`、`test_storage`、`qemu_hardware_test`、`qemu_iommu_test` |
| Core 0 framebuffer 授权 | `SYS_FB_GRANT`、`SYS_FB_MAP` | SF_FB_BYTES=64 MiB；单一 framebuffer；仅 PID 1 可授权 | `SF_DENIED`、`SF_INVALID`、`SF_NO_SPACE`、`SF_BUSY` | 授权可撤销；映射随进程退出回收；内核不复制显示内存 | `qemu_gui_test`、`qemu_gui_screenshot_test`、`test_tiling` |
| Core 0 Linux 兼容入口 | `SYS_COMPAT_SET`、`SYS_COMPAT_RET` | 单兼容描述符；SF_COMPAT_FRAME_BASE 固定帧页窗口；每线程一页 | `SF_INVALID`、`SF_DENIED`、`SF_BAD_FORMAT`、`SF_NO_SPACE` | 兼容入口随进程退出回收；恢复保存帧后不再持有描述符；注册失败不写入口 | `test_compat`、`test_linux_elf`、`qemu_linux_compat_test` |
| echo 服务 | `OP_ECHO`、`OP_ECHO_DIAGNOSTIC` | SF_MSG_BYTES=4096；每实例私有回复端点 | `SF_INVALID`、`SF_BUSY`、`SF_DEVICE_GONE`、`SF_DENIED` | 实例停止回收端点与在途消息；失败不消费请求；诊断回复有界 | `qemu_echo_channel_test`、`qemu_echo_health_test`、`test_services` |
| 文件 RPC | `OP_OPEN`、`OP_READ`、`OP_WRITE`、`OP_CLOSE`、`OP_SEEK`<br>`OP_POLL`、`OP_CREATE`、`OP_DESCRIBE`、`OP_ENUMERATE`、`OP_OPENAT`<br>`OP_ROOT`、`OP_TRUNCATE`、`OP_UNLINK`、`OP_STAT`、`OP_RMDIR`<br>`OP_DUP`、`OP_PREAD`、`OP_ENUMERATE_AT` | SF_MSG_BYTES=4096；FAT32 单卷 64 MiB / 节点槽 SF_NS_VOL_NODE_MAX 128；路径与名称有界；单文件读取按消息上限分块 | `SF_INVALID`、`SF_DENIED`、`SF_NOT_FOUND`、`SF_READ_ONLY`、`SF_NO_SPACE`、`SF_NOT_SEEKABLE`、`SF_STALE_HANDLE`、`SF_BUSY` | close 使引用计数归零回收句柄；失败不改游标；unlink/rmdir 回收节点；截断失败保留原内容 | `test_file_rpc`、`test_openat`、`test_unlink`、`test_rmdir`、`test_file_dup`、`test_file_pread`、`qemu_file_rpc_test`、`qemu_openat_test` |
| native 装载与运行时 | `OP_HELLO`、`OP_NATIVE_PREPARE`、`OP_NATIVE_STAGE`、`OP_NATIVE_HEALTH`、`OP_NATIVE_DIAGNOSTIC` | SF_IMAGE_MAX=8 MiB；32 导入 / 64 导出；SF_RELOCATION_MAX=256；SF_ARGUMENT_MAX=8；SF_ENVIRONMENT_MAX=8 | `SF_BAD_FORMAT`、`SF_BAD_SIGNATURE`、`SF_ABI_MISMATCH`、`SF_DEPENDENCY`、`SF_INVALID`、`SF_DENIED`、`SF_NO_SPACE` | 准备失败不发布映像；租约随退出释放；运行时死亡返回可诊断状态；重启撤销旧回复端点 | `test_sdk`、`test_launcher`、`integration.test_native`、`qemu_native_test`、`qemu_native_supervision_test` |
| 块设备 RPC | `OP_BLOCK_INFO`、`OP_BLOCK_READ`、`OP_BLOCK_READ_RUN`、`OP_BLOCK_WRITE_RUN`、`OP_BLOCK_WRITE`<br>`OP_BLOCK_STOP`、`OP_BLOCK_FLUSH`、`OP_BLOCK_WRITE_RANGE`、`OP_BLOCK_DMA_PROBE` | 512–4096 B 逻辑扇区；单请求 ≤ SF_MSG_BYTES=4096；DMA 窗口 SF_DMA_BYTES=65536 | `SF_INVALID`、`SF_DENIED`、`SF_DEVICE_GONE`、`SF_TIMEOUT`、`SF_BUSY`、`SF_NOT_SEEKABLE`、`SF_COMMIT_UNCERTAIN`、`SF_READ_ONLY` | 停止排空并撤销私有回复端点；FLUSH 悬挂按超时返回；错误映射不无限重试；半块写不暴露部分提交 | `test_storage`、`test_storage_reply_owner`、`qemu_block_channel_test`、`qemu_block_reply_test`、`qemu_workload_test` |
| 网络 RPC | `OP_NET_INFO`、`OP_NET_PING`、`OP_NET_UDP`、`OP_NET_TCP`、`OP_NET_DHCP`<br>`OP_NET_OPEN`、`OP_NET_SEND`、`OP_NET_RECV`、`OP_NET_CLOSE`、`OP_NET_LIST`<br>`OP_NET_BENCH`、`OP_NET_RXBENCH` | SF_NET_CONN_MAX=8；SF_NET_CONN_PAYLOAD_MAX=240 B；TCP 流受 SF_MSG_BYTES=4096 分块 | `SF_NO_SPACE`、`SF_BUSY`、`SF_TIMEOUT`、`SF_DEVICE_GONE`、`SF_WOULD_BLOCK`、`SF_INVALID`、`SF_NOT_FOUND` | close/停止回收连接对象；失败释放半开连接；DHCP 租约有界；基准不改变连接表 | `test_net`、`bench_net`、`qemu_net_test`、`qemu_net_bench` |
| 模块生命周期 | `OP_MODULE_STATUS`、`OP_MODULE_LIST`、`OP_MODULE_START`、`OP_MODULE_PREPARE`、`OP_MODULE_CANCEL`<br>`OP_MODULE_STOP`、`OP_MODULE_UNLOAD`、`OP_MODULE_ACQUIRE`、`OP_MODULE_RELEASE` | 单映像 ≤ SF_IMAGE_MAX=8 MiB；32 导入 / 64 导出；固定模块表；依赖代次单调 | `SF_BAD_FORMAT`、`SF_BAD_SIGNATURE`、`SF_DEPENDENCY`、`SF_BUSY`、`SF_DRAINING`、`SF_NOT_FOUND`、`SF_RESTART_REQUIRED`、`SF_DENIED` | 停止排空后回收地址空间；卸载撤销能力；取消不留下半装载；旧代次拒绝复用 | `test_supervisor`、`test_manager`、`test_services`、`qemu_supervision_test`、`qemu_native_supervision_test` |
| 持久化与更新 | `OP_PERSIST_ATTACH_SEND`、`OP_PERSIST_ATTACH_REPLY`、`OP_PERSIST_MOUNT`、`OP_PERSIST_READ`、`OP_PERSIST_WRITE`<br>`OP_PERSIST_TRUNCATE`、`OP_PERSIST_STAGE`、`OP_PERSIST_INSTALL`、`OP_PERSIST_BEGIN`、`OP_PERSIST_FINISH`<br>`OP_PERSIST_REVOKE`、`OP_PERSIST_STATUS`、`OP_PERSIST_PACKAGE`、`OP_PERSIST_PREVIEW`、`OP_PERSIST_REVOKED`<br>`OP_PERSIST_DRIVER_DOWN`、`OP_PERSIST_NOTES_SIZE`、`OP_PERSIST_QUIESCENT`、`OP_PERSIST_STOP`、`OP_PERSIST_CANDIDATE_PROBE`<br>`OP_PERSIST_CANDIDATE_DISCARD`、`OP_PERSIST_SNAPSHOT`、`OP_PERSIST_CANDIDATE_VERIFY`、`OP_PERSIST_CANDIDATE_CAPS`、`OP_PERSIST_CANDIDATE_DRIVER_INFO`<br>`OP_PERSIST_PKGDB_GET`、`OP_PERSIST_PKGDB_PUT`、`OP_PERSIST_PKG_GET`、`OP_PERSIST_PKG_PUT`、`OP_PERSIST_PKG_DELETE` | 6 × 16 KiB 固定文件（含 /boot/pkg.db）；FAT32 持久卷 64 MiB；分块 ≤ SF_MSG_BYTES=4096；单簇清单提交；版本单调 | `SF_INVALID`、`SF_DENIED`、`SF_BUSY`、`SF_DRAINING`、`SF_RESTART_REQUIRED`、`SF_COMMIT_UNCERTAIN`、`SF_VERSION_REJECTED`、`SF_REVOKED`、`SF_NOT_FOUND`、`SF_READ_ONLY` | 失败保留已提交前缀；候选/预检不激活；停止排空后释放卷；撤销不删除已确认数据 | `test_fat32`、`test_persist_fence`、`test_persist_quiescence`、`test_persist_terminal`、`qemu_persist_test`、`qemu_persist_fence_test` |
| 文件系统服务 | `OP_FS_ATTACH_SEND`、`OP_FS_ATTACH_REPLY`、`OP_FS_MOUNT`、`OP_FS_ENTRY`、`OP_FS_FIND`<br>`OP_FS_READ`、`OP_FS_STOP`、`OP_FS_BLOCK_READ`、`OP_FS_BLOCK_WRITE`、`OP_FS_BLOCK_WRITE_RUN`<br>`OP_FS_BLOCK_FLUSH`、`OP_FS_FORMAT` | SF_NS_NODE_MAX=128；只读镜像 ≤ 32 MiB / 48 条目；可写卷 FAT32 64 MiB / 节点槽 SF_NS_VOL_NODE_MAX 128；块 ≤ SF_MSG_BYTES | `SF_INVALID`、`SF_DENIED`、`SF_NOT_FOUND`、`SF_NO_SPACE`、`SF_READ_ONLY`、`SF_BUSY`、`SF_DEVICE_GONE` | 卸载回收节点与后端；写入失败保留旧事务；格式化失败保持只读；投影失败不暴露半棵树 | `test_fat32`、`test_namespace_fat32`、`qemu_workload_test`、`integration.test_namespace_boundary` |
| 窗口合成器 | `OP_WM_INPUT`、`OP_WM_STOP`、`OP_WM_STATUS`、`OP_WM_REGISTER`、`OP_WM_POINTER`<br>`OP_WM_BENCH` | framebuffer ≤ SF_FB_BYTES=64 MiB；窗口目录有界；指针事件有界 | `SF_INVALID`、`SF_DENIED`、`SF_NO_SPACE`、`SF_BUSY`、`SF_NOT_FOUND` | 窗口注销回收目录项；停止释放 framebuffer 映射；失败不留下半注册窗口 | `qemu_gui_test`、`qemu_gui_test.benchmark`、`test_tiling` |
| 客户端 surface | `OP_SURFACE_ATTACH`、`OP_SURFACE_PRESENT`、`OP_SURFACE_DETACH` | 单 surface ≤ SF_SHM_SLOT_BYTES=8 MiB；SF_SURFACE_MIN_WIDTH=320 至 SF_SURFACE_MAX_WIDTH=1024、SF_SURFACE_MIN_HEIGHT=200 至 SF_SURFACE_MAX_HEIGHT=768；双缓冲 ARGB8888；present damage ≤ SF_SURFACE_RECTS=4 | `SF_INVALID`、`SF_DENIED`、`SF_BAD_FORMAT`、`SF_VERSION_REJECTED`、`SF_NO_SPACE`、`SF_NOT_FOUND` | Root 撤销 present 分支，已转发 attach 时先发 OP_SURFACE_DETACH，再发 OP_WM_STOP；发送及等待退出共限 50 tick，失败先清理 WM 再回收应用与输入环；像素 SHM 随 owner 退出释放；present 失败不改变已绑定窗口 | `test_surface`、`test_input_event`、`qemu_surface_test`、`qemu_doom_test` |
| 命名空间协议 | `OP_NS_INIT`、`OP_NS_BACKENDS`、`OP_NS_CREATE`、`OP_NS_ASSIGN`、`OP_NS_PROJECT`<br>`OP_NS_PROTECT`、`OP_NS_MOUNT_CHECK`、`OP_NS_MOUNT_BEGIN`、`OP_NS_MOUNT_ENTRY`、`OP_NS_MOUNT_COMMIT`<br>`OP_NS_MOUNT_ABORT`、`OP_NS_OPEN`、`OP_NS_OPENAT`、`OP_NS_UNLINK`、`OP_NS_RMDIR`<br>`OP_NS_STAT`、`OP_NS_DUP`、`OP_NS_CLOSE`、`OP_NS_READ`、`OP_NS_PREAD`<br>`OP_NS_WRITE`、`OP_NS_TRUNCATE`、`OP_NS_SEEK`、`OP_NS_POLL`、`OP_NS_ENUMERATE`<br>`OP_NS_HANDOFF`、`OP_NS_REAP`、`OP_NS_UNMOUNT`、`OP_NS_ENUMERATE_AT`、`OP_NS_RENAME`<br>`OP_NS_CREATEAT` | SF_NS_NODE_MAX=128；路径有界；Root 认证客户端；后端权限位 SF_NS_B_ALL=127 | `SF_INVALID`、`SF_DENIED`、`SF_NOT_FOUND`、`SF_NO_SPACE`、`SF_READ_ONLY`、`SF_BUSY`、`SF_DRAINING`、`SF_DEVICE_GONE` | 卸载/回收节点与句柄；挂载失败回滚；请求失败不改变已提交树；停止撤销客户端能力 | `test_namespace_handles`、`test_namespace_restart`、`test_namespace_mutations`、`test_namespace_transport`、`qemu_namespace_recovery_test` |
| 命名空间后端回调 | `OP_NS_CB_CONSOLE`、`OP_NS_CB_READ`、`OP_NS_CB_WRITE`、`OP_NS_CB_TRUNCATE`、`OP_NS_CB_MOUNT_OPEN`<br>`OP_NS_CB_MOUNT_CLOSE`、`OP_NS_CB_PROJECTION`、`OP_NS_CB_STORAGE_LIVE`、`OP_NS_CB_CONSOLE_READ` | 回调消息 ≤ SF_MSG_BYTES=4096；控制台单次读入不超过请求长度；权限位 SF_NS_B_ALL=127 | `SF_DENIED`、`SF_INVALID`、`SF_BUSY`、`SF_DEVICE_GONE`、`SF_READ_ONLY` | 回调失败不持有节点；挂载关闭回收投影；停止撤销回调能力 | `test_namespace_frontend`、`test_namespace_fat32`、`integration.test_namespace_ownership` |

包清单上限：导入 ≤ 32、导出 ≤ 64（`tools/package/sfpack.py`）。
目录覆盖 59 个 `SYS_*` 与 146 个 `OP_*`，共 24 组。
<!-- END GENERATED:failure-semantics -->

## 管理器策略分层接续

当前工作树的账户/会话授权与包装载准入边界见 [MANAGER_POLICY](MANAGER_POLICY.md)。
其验证状态独立记录于 PROGRESS；身份策略仍属于用户态管理器，内核只认证 PID 与能力。
