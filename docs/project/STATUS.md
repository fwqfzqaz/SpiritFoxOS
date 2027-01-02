# 项目当前状态

更新日期：2027-01-02 · 文档版本 3.7 · 当前阶段 **K1（调度与多核可扩展；K1.1–K1.3、K1.5–K1.6 已落地，K1.4 拆锁：五个子系统与时钟均已各用独立锁，仅剩 8 vCPU 验收受本机限制）**

## 0. 三份文档怎么配合

| 文档 | 回答 | 更新时机 |
| --- | --- | --- |
| 本文 | **现在在哪**：有什么、参数多少、地基缺什么 | 每次合入改变能力或参数后 |
| [交接文档](ROADMAP.md) | **下一步做什么**：有序任务队列、前置、完成定义 | 每次开工、插入或完成任务后 |
| [最终形态](GOALS.md) | **最终到哪**：实用级的量化验收矩阵 | 只有目标变更时 |

规则：参数以生成块为准；能力变更先改本文，再改队列状态，最后同步 README 摘要。

## 1. 一句话结论

SpiritFoxOS 已经是一个**能启动、能隔离、能运行 ring 3 模块与签名应用的微内核原型**；但它还不是实用级系统，原因不是功能少，而是**内核地基有硬性赤字**：多核算力上不去、内存与共享内存有天花板、内核给模块的接口不成体系。

因此从 2026-12 起进入 **K 阶段：停止所有上层功能开发，集中完善内核**。判定标准只有一条：**新内核能力必须让参数变好**，而不是让演示变多。

## 2. 参数快照

<!-- BEGIN GENERATED:limits -->
<!-- 由 `python3 tools/docs_facts.py --write` 生成；来源：tests/host/limits_probe.c、tools/build.py、tools/package/sfpack.py、abi/x86_64-current.json。请勿手改。 -->
| 事实 | 当前值 |
| --- | --- |
| 任务槽 `SF_MAX_TASKS` | 256 |
| 线程槽 `SF_MAX_THREADS` | 1024 |
| CPU 核上限 `SF_MAX_CPUS` | 8 |
| 每任务能力句柄 `SF_CAP_LIMIT_MAX` | 32 |
| 端点槽 `SF_ENDPOINT_SLOTS` | 64 |
| IPC 消息上限 `SF_MSG_BYTES` | 4096 B |
| 命名空间节点 `SF_NS_NODE_MAX` | 256 |
| FAT32 单卷容量 `SF_FS_VOLUME_SECTORS` | 64 MiB |
| 卷内节点槽 `SF_NS_VOL_NODE_MAX` | 256 |
| 网络连接 `SF_NET_CONN_MAX` | 8 |
| 网络载荷 `SF_NET_CONN_PAYLOAD_MAX` | 240 B |
| 应用镜像上限 `SF_IMAGE_MAX` | 8 MiB |
| ABI 快照条目 | 916 |
| POSIX 运行时导出 | 19 |
| 包导入项上限 `native_imports` | 32 |
| 包导出项上限 `native_exports` | 64 |
<!-- END GENERATED:limits -->

这些是**代码常量**，不是运行时用量。K1–K5 的任务就是把其中带 `MAX` 的墙拆掉或抬高一档。

补充常数（不在生成块内，来自 `include/sf.h`）：

| 参数 | 当前值 | 含义 |
| --- | --- | --- |
| `SF_RAM_MAP_LIMIT` | 8 GiB | 内核可管理的物理内存上限 |
| `SF_KERNEL_WINDOW` | 1 GiB | 低端身份映射窗口，内核直接寻址范围 |
| `SF_BASE` | `0x40000000` | 用户映像默认基址 |
| 用户地址空间 | 1–2 GiB 区间 | 映像、栈、堆、共享内存都挤在这里 |
| `SF_HEAP_BYTES` | 64 MiB | 每进程匿名堆上限 |
| `SF_THREAD_STACK_BYTES` | 64 KiB | 每线程栈 |
| 内核映像 | text 约 207 KiB | 见[足迹](#5-实测基线) |
| 内核源码 | 2558 行 | `kernel/*.c` + `kernel/*.h` 合计 |

## 3. 已实现能力

| 层 | 已具备 | 证据等级 |
| --- | --- | --- |
| Core 0 | UEFI 启动、ring 3 隔离、抢占、SMP、线程、能力 IPC、设备与 VT-d 授权、W^X/NX、SMEP/SMAP | E1–E2 |
| 引导与管理 | `BOOTX64.EFI` 校验并装载内核与启动包；`sf-init` 负责模块生命周期、依赖代次、账户会话与 shell | E2 |
| 文件与存储 | `sf-fs` 独立模块；FAT32 与 ext2；virtio-blk、AHCI、NVMe（512–4096 B 逻辑扇区） | E1–E2 |
| 持久化 | GPT ext2 数据卷或 legacy FAT32 卷 + `SFSTOR01` 清单、A/B 更新、健康确认、失败回退、密钥撤销 | E1–E2 |
| 应用 | 签名 `.sfk`、native 静态 / relative-v1、单一认证运行时库（19 项 POSIX 子集）、文件 RPC SDK | E2 |
| 网络 | ring 3 virtio-net、DHCP、ARP/IPv4/ICMP、一次性 UDP/TCP、8 个连接对象、`/net` 投影 | E1–E2 |
| 图形与输入 | `sf-wm` 合成器直写 framebuffer、滚动平铺、PS/2 与 ring 3 `sf-usb`（xHCI HID）、串口/VNC 回退 | E1–E2 |
| 时间与电源 | 三时钟域、受限端口读 CMOS、ACPI reset 回退链 | E1–E2 |
| Linux 兼容（可选） | ring 3 翻译器；动态 musl hello 可运行；不属于 v1.0 | E1 |

## 4. 内核地基审计

这一节是重构的依据。判定"地基不足"不是印象，而是逐项对照参数与实现得出的结论。

| 子系统 | 已实现 | 硬参数 | 结构性缺口 | 后果 |
| --- | --- | --- | --- | --- |
| 多核与调度 | MADT 枚举、AP 启动、LAPIC IPI、每 CPU 上下文、抢占、0–3 优先级与老化、每 CPU 分级位图运行队列（有效优先级 4 级 + 老化期限环，选取代价与就绪线程数无关）、唤醒选核、空闲核迁移、任务亲和掩码、每 CPU LAPIC 周期定时器（100 Hz，PIT 仅兜底）、x2APIC 探测与 MSR 后端（无 x2APIC 时回退 xAPIC）、PCI 中断按 GSI 亲和到 AP | 核上限 8（已验证 1/2/4 核完整回归）；全局滴答由 CPU0 本地定时器推进；亲和掩码 32 位、默认全核，`SYS_TASK_AFFINITY` 仅 PID1 | 全局 ticket lock 串行化内核入口；定向 IPI 无完成确认（shootdown 不等对端 ack）；x2APIC 启用路径本机 TCG 无法验证；多核吞吐基准（K1.7）尚未入库 | 第二核以后吞吐受全局锁限制；延迟随核数恶化 |
| 内存与地址空间 | EFI 内存图、页框 owner 记账、每进程页表、W^X/NX、SMEP/SMAP、MMIO/FB 映射 | 物理上限 8 GiB；用户窗口 1–2 GiB；页配额上限 4096 页（可按进程设置） | 无按需分页与页错误处理；映像/栈即时铺页；无 CoW、无文件映射、无回收/交换；配额可在 0–4096 页内按进程设置，但无法突破 16 MiB | 单进程可用内存被锁在 16 MiB；任何大工作负载直接 `SF_NO_SPACE` |
| IPC | 64 端点、每端点 8 条队列、句柄 epoch、派生/撤销、能力随消息转移、发送取消 | 正文 4096 B；每任务 32 句柄 | 只有同步 send/recv；无批量与分散聚集；大消息必须拷贝；无等待集/多路等待；无事件或门铃对象 | 服务只能一对一阻塞调用，组合服务成本高 |
| 共享内存 | create/map/grant/close；创建者记账；固定窗口映射 | 8 个对象 × 8 MiB；每对象授权 8 个 PID；被授权者只读 | 不是内核对象、不是句柄；无引用计数；无多写者；无按需映射；容量与基址写死；无与 IPC 的零拷贝协议 | surface 与大数据通道都受限，无法作为通用机制 |
| 对象与句柄 | `Cap{endpoint, epoch, rights, generation, parent}`，撤销保留派生树锚点 | rights 仅 3 位 | 句柄只覆盖端点；内存、设备、IRQ、定时器没有统一对象表；无类型化生命周期；无等待集 | 模块接口只能"一个操作一个系统调用"，无法组合与复用 |
| 设备、中断、DMA | PCI 枚举、IOAPIC INTx、共享向量、VT-d 单 DRHD、受限 `SYS_PORT_IO`、`SYS_AUX_IO` | 共享向量 `0x50`；DMA arena 64 KiB | 无 MSI/MSI-X；无每设备独立向量；无热插拔事件；IOMMU 未覆盖全部设备；DMA 缓冲不对象化 | 设备一多就互相干扰；驱动只能靠额外权限硬扛 |
| 时间与故障 | bootlog 环形日志、panic 固定落点、三时钟域、UEFI/CMOS/RTC 回退、每 CPU LAPIC 100 Hz 定时器（PIT 兜底） | 每核 100 Hz；全局墙钟由 CPU0 推进 | 无高精度超时对象（滴答仍是 10 ms 粒度）；无持久化内核转储；无 watchdog；服务监督在 `sf-init` 而非可复用机制 | 内核问题只能靠串口现场看；无法做长稳定位 |

### 4.1 多核：能启动，不能扩展

- 除少数免锁快路径（`SYS_TICKS`、`SYS_YIELD`、PID1 的 `SYS_CONSOLE_READ`）外，系统调用进入内核后抢同一把全局锁，**同一时刻只有一个核在跑这段内核代码**。
- 就绪任务挂在每 CPU 独立运行队列上，队列按有效优先级（0–3）分成四张 1024 位位图，另有一级收容预算耗尽或级别越界的线程：创建/唤醒按亲和掩码选最短队列入队，调度从最高级往下取第一个非空位图、级内按槽位环轮转，选取代价固定为 4×16 次字检查（与就绪线程数无关，也不再扫描整张 1024 槽任务表）；老化晋升由 16 槽期限环逐滴答驱动，摊还 O(1)；空闲核从其他核迁移亲和允许的就绪任务。
- 任务亲和掩码默认全核，`SYS_TASK_AFFINITY=58`（仅 PID1）可查询/设置；实测稳定覆盖 1/2/4 核，8 核启动仍会在 boot 自检处中断（归 K1 收口，属定时器/全局锁/控制台竞态而非队列丢失；2 核宿主上 HEAD 基线同样失败）。
- 定时器改成每核本地：BSP 用 PIT 通道 2 的 10 ms 窗口校准 LAPIC 周期计数，随后每核以 100 Hz 的 LAPIC 周期定时器（向量 `0x72`）驱动自己的抢占，PIT 的 IRQ0 被屏蔽、只在 LAPIC 不可用时兜底；全局 `ticks`、预算窗口与 IPC 截止时间仍只由 CPU0 推进，避免多核各推进一次让时间快 N 倍。
- 定向 IPI 已落地（抢占单播 + 按 pid 页表定向 TLB 失效），但没有完成确认：`space_unmap_range()` 发完失效 IPI 就返回，不等对端 ack，极端情况下对端仍可能在极短窗口内使用旧翻译；广播只剩 PIT 兜底路径。
- x2APIC 已按 CPUID.01H:ECX[21] 探测并在可用时切到 MSR 后端（寄存器 `0x800+reg/16`、ICR 单条 64 位 MSR `0x830`），不可用时回退 xAPIC 并打印 `[APIC] x2apic=off`；本机 QEMU 8.2 TCG 不支持 x2APIC，启用路径需在 KVM/真机复测。PCI 中断按 GSI 亲和到 AP（GSI 9..23 除 PS/2 的 GSI12 外），关机前 `[IRQ] ioapic irq cpu=… count=…` 证明投递真的落在目标核。
- 锁已按子系统拆开：等级 1 内核锁（任务生命周期、能力表与地址空间结构）、等级 2 子系统锁（IPC/SHM/设备/时钟）、等级 3 调度锁、等级 4 页池锁、等级 5 控制台锁；锁带等级、每 CPU 记录持锁位图，乱序或同级重入在入队前 panic（`test_lock_order` 覆盖五级全序与各类拒绝）。串口输入中断、PID1 的 `SYS_CONSOLE_READ`、用户态 `SYS_TICKS` 与用户态 `SYS_YIELD` 走不持全局锁的快路径（关机前分别打印 `[CONS] fast irq=… read=…` 与 `[CORE] fast yield=…`），`schedule()` 自 K1.8 第六片起只取调度锁。调度侧与终结侧的仲裁不再靠锁，而是 `Task.cpu` 这个运行所有权字（`-1` 无主 / `-2` 已终结 / `>=0` 由该核拥有）：调度侧 CAS 认领、终结侧 CAS(`-1 → -2`) 断言线程已停。仍完全归内核锁的是任务的创建/装载/终结与 PTE 遍历、页表回收。
- 结论：现在的 8 核上限只是**结构上允许**，不是**性能上成立**。

### 4.2 内存：地址空间是固定拼图

- 用户地址空间被安排在 `0x40000000`–`0x80000000`，映像是固定基址，堆 64 MiB，共享内存 64 MiB，各自独立窗口。
- 进程页配额硬上限 4096 页（16 MiB）；`SYS_TASK_PAGE_LIMIT` 可在 0–4096 页内按进程查询/设置/查看已用，但无法突破上限；`task_new` 按段逐页分配并拷贝，没有页错误驱动的按需加载。
- 没有 CoW、没有文件映射、没有页回收；进程退出才整批归还。
- 结论：这不是通用虚拟内存，是**为一组固定应用设计的拼图**。真实工作负载必须先改这里。

### 4.3 共享内存：存在，但不是对象

- `SYS_SHM_*` 提供创建、映射、授权、关闭；对象固定 8 个槽位，单对象上限 8 MiB，映射到固定地址。
- 被授权者只读；只有创建者能关闭；销毁时所有映射一起消失。
- 没有引用计数、没有句柄代数、没有读写权限组合，也没有和 IPC 组合的零拷贝大消息路径。
- 结论：它能支撑一个 surface，但**不能作为系统的通用共享机制**。这是必须补齐的硬结构。

### 4.4 模块接口：系统调用平面，不是接口体系

- 规范自本版起明确：内核只通过 `include/sf.h` + `include/libsf.h` 一份接口向模块提供机制，**模块只能使用这份接口，不得裸调用**。规则、完整清单与缺口见[内核—模块接口契约](../architecture/MODULE_INTERFACE.md)。
- 模块通过一串扁平系统调用拿能力：端点、设备、端口、MMIO、输入、framebuffer，各自一套参数与错误码；当前共 59 个 `SYS_*`。
- 没有统一的"对象类型 + 句柄 + 权限"模型，模块无法用同一套模式等待、撤销、查询。
- 大量管理操作只在 PID 1 上下文有意义，接口里带着策略痕迹。
- 接口本身仍不完整：`libsf.h` 缺 `r10` 参数封装，`SYS_FUTEX` 的带超时等待只能在模块里内联汇编；具名包装也未覆盖全部调用点。当前有 1 处因此产生的违规裸调用与 4 处受控例外，逐项列在契约第 1.4 节与 [IMPLEMENTATION](../architecture/IMPLEMENTATION.md#模块接口纪律)。
- 结论：每加一个模块都要重新学一遍特例。K3 要把它收敛成**可版本化、可组合、且唯一**的模块 ABI；验收条件之一是例外清单之外不再出现 `int $0x80`/`int $0x81`。

## 5. 实测基线

<!-- BEGIN GENERATED:footprint -->
<!-- 由 `python3 tools/docs_facts.py --write` 生成；来源：tests/footprint-baseline.json。请勿手改；更新基线需显式提交 `python3 tools/footprint.py --write-baseline` 的产物。 -->
| 足迹 | 基线值 |
| --- | --- |
| 内核 text | 87828 B |
| 内核 rodata | 6408 B |
| 内核 data | 112 B |
| 内核 BSS | 30605200 B |
| 内核映射合计 | 30699548 B |
| `sf-init` 映像 / 清单声明 | 1654563 B / 2097152 B |

| 模块 | 代码段 | 常驻页 |
| --- | --- | --- |
| `sf-ahci.sfmod` | 4974 B | 3 |
| `sf-fs.sfmod` | 86247 B | 177 |
| `sf-gui-probe.sfmod` | 947 B | 1 |
| `sf-init.sfmod` | 303312 B | 404 |
| `sf-libsf.sfmod` | 19923 B | 7 |
| `sf-native.sfmod` | 39072 B | 12 |
| `sf-nvme.sfmod` | 4644 B | 4 |
| `sf-persist.sfmod` | 118720 B | 78 |
| `sf-time.sfmod` | 5252 B | 2 |
| `sf-usb.sfmod` | 9833 B | 3 |
| `sf-virtio-blk.sfmod` | 7267 B | 4 |
| `sf-virtio-net.sfmod` | 20708 B | 8 |
| `sf-wm.sfmod` | 45964 B | 14 |
<!-- END GENERATED:footprint -->

| 指标 | 实测值 | 条件 / 证据 |
| --- | --- | --- |
| 宿主 IPC 往返 | 1.34 µs/round（约 74.9 万 round/s） | 200k 次，4168 B 消息，`tests/limits-baseline.json`（E1） |
| guest 内 IPC 往返 | 373.3 µs/round | 256 MiB / q35 / 2 核 TCG，含系统调用、调度与跨 vCPU 唤醒（E2） |
| 多核基准 spin（对照行） | 1/2/4 vCPU：4.19×10⁸ / 4.51×10⁸ / 4.56×10⁸ 次/s | `smpbench`，`tests/limits-baseline.json` 的 `smp` 段（E2）。本机只有 2 个宿主核，2/4 vCPU 档超配，对照行看不出真实并行度；趋势断言只在宿主 ≥3 核时生效（本机只记录） |
| 多核基准 syscall（免锁快路径） | 1/2/4 vCPU：1.29M / 0.85M / 1.27M 次/s（773 / 1179 / 790 ns） | 同上；`SYS_TICKS` 走 `interrupt_dispatch` 的免锁快路径（K1.8）。断言只守绝对下限 50 万次/s |
| 多核基准 yield（诊断行） | 1/2/4 vCPU：2.13 / 2.31 / 31.3 µs 每次 | 同上；一次系统调用 + 一次调度决策、不换线程。第七片起 `SYS_YIELD` 也走免锁快路径：同机配对 1 vCPU 2.78→2.13 µs、4 vCPU 104→31.3 µs（HEAD 基线 9600 次/s） |
| 多核基准 IPC 往返 | 1/2/4 vCPU：12460 / 2172 / 257 轮/s（80 / 460 / 3891 µs） | 同上；2/4 vCPU 档是跨核交接（阻塞 → 定向 IPI → 空闲核重新调度）且被 2 核宿主超配放大，只作"争用不失控"的记录；绝对下限只对 vCPU 数 ≤ 宿主核数的档位断言 |
| 多核基准上下文切换 | 1/2/4 vCPU：78400 / 5760 / 1062 次/s（12.8 / 173.6 / 941 µs） | 同上；1 vCPU 档同机配对 82240→78400 次/s（噪声内），下限 800 次/s 只对非超配档断言 |
| 多核基准 TLB 定向失效 | 1/2/4 vCPU：204 / 473 / 2676 µs 每次（目标核 0/1/3） | 同上；随目标核数上升，符合"每核一次定向 IPI"。第六片新增失效代数：拆映射方抬代数后本核即使跳过 CR3 写也会因代数变化强制整表失效。超配档的绝对值随宿主负载漂移，趋势只在宿主 ≥3 核时断言 |
| 加电到系统就绪 | 5.49 s | 同上（E2，2026-11-28 记录） |
| 256 MiB guest 页池 | 约 193 MiB | `qemu_capacity_test`（E1） |
| 4 GiB guest 可管理内存 | 约 4022 MiB | `four_gib_guest_boot`，2 核，CR3 > 4 GiB（E1） |
| 容量压力 | 250 个进程后 `SF_NO_SPACE` | `capacity-stress`（E2） |
| 内核映射合计 | 约 29.5 MiB | 见上方生成块 |

读数说明：guest 的 373.3 µs 是 TCG 模拟值，不能当作真实硬件性能；它的价值是**同一环境下的回归基线**。K1 的目标是用同一基准证明"加核有收益"。

## 6. 上层能力：存在，但已冻结

| 层 | 现状 | 为什么冻结 | 解冻条件 |
| --- | --- | --- | --- |
| 文件系统 | FAT32 + ext2，可挂载、可写、支持 fsync 与原子 rename | 存储路径依赖当前内存/IPC 结构，先改内核再扩文件系统 | K2、K3 完成 |
| 持久化与更新 | A/B、健康确认、回退、密钥撤销 | 依赖文件与存储接口，接口会随 K3/K4 调整 | K4 完成 |
| 网络 | virtio-net、DHCP、IPv4/ICMP、一次性 TCP/UDP、8 连接 | 8 连接与轮询模型是临时上限，需 MSI-X 与等待集 | K1、K4、K5 完成 |
| 图形 | `sf-wm`、surface、PS/2 与 USB HID | surface 依赖只读共享内存，会被 K4 重做 | K4 完成 |
| 应用生态 | 签名包、POSIX 子集、示例与工作负载应用 | ABI 将随 K4 版本化，先冻结避免返工 | K4 完成 |
| 安装器 / 发布链 | 有 A/B 与发布包工具，未产品化 | 需要稳定内核接口与磁盘布局 | K6 完成 |

冻结不等于删除：现有能力保留可用、只修缺陷，不接新需求。表中"解冻条件"指依赖已就绪；实际开工仍受[交接文档](ROADMAP.md)第 4.7 节 K7 统一解冻门约束——K1–K6 期间只做冻结清单允许的缺陷、安全、测试与文档改动。

## 7. 证据等级与边界

| 等级 | 含义 |
| --- | --- |
| E0 | 设计或代码存在，未运行 |
| E1 | 宿主单元/集成测试通过 |
| E2 | QEMU 端到端用例通过 |
| E3 | 真机验证，且故障注入通过 |
| E4 | 连续运行 30 天并完成日常使用 |

当前最高等级集中在 E1–E2。按 1.0 前不要求真机验证的约定，K0–K7 以 E1/E2 判定；E3 真机项只在 1.0 发布门执行，E4 在 1.0 之后累积，但任何"实用级"结论仍须补齐 E3/E4，见[最终形态](GOALS.md)。

已知环境问题（2027-01-02 记录，均为本机条件，不是本轮改动引入）：
- `qemu_capacity_test` 在本机无法通过：它要拉起 4 GiB guest，QEMU 直接报 `cannot set up guest memory 'pc.ram': Cannot allocate memory`（容器内存上限），HEAD 上同样失败。
- `qemu_linux_compat_test` 在 `SPIRITFOX_BOOT_SELFTEST=1` 构建的镜像上会在启动期的 Linux 兼容 `close` 探针处打印 `PROBE FAIL close` / `[FAIL]` 而中止，产品构建（自检关闭）通过；HEAD 上重复三次结果一致，说明是自检构建与兼容探针的既有交互，不是切换路径的回归，待单独排查。
`qemu_smp_test --cpus 1 2 4`、`qemu_smp_bench_test --cpus 1 2 4`、`qemu_user_test`、`qemu_native_test`、`qemu_fpu_test` 在自检构建下均通过。

## 8. 变更记录

- **2027-01-02（K1.8 第七片：`SYS_YIELD` 免锁快路径）**：`interrupt_dispatch()` 在取内核锁之前增加一处判定——调用号是 `SYS_YIELD`、来自用户态、且不是兼容线程时，写一次本核当前线程的 `frame`（必须在，否则 `schedule()` 选回自己时会返回一条陈旧帧）后直接 `return schedule()`。依据是第六片之后选择的仲裁已经全在调度锁与运行所有权字上：让出时间片不改共享状态，没有必要取内核锁；兼容线程仍让行给翻译器，`device_poll` 与 `SYS_TICKS` 快路径一样省略（它只消费 IOMMU 故障，下一次 100 Hz 本地定时器会补上）。实测同机配对（`smpbench`）：1 vCPU `yield` 359680→**472000 次/s**（2.78→2.13 µs，1.31×，复跑 448320 同档）、4 vCPU 9600→**28480 次/s**（104→31 µs），`spin`/`syscall`/`ipc`/`cswitch` 不动。顺带修正基准门槛：绝对下限只对"vCPU 数 ≤ 宿主核数"的档位断言——2 核宿主上 4 vCPU 每核只分到半个核，HEAD 基线在同一台机器上实测 `cswitch` 607 次/s（低于 800 的旧门槛）、`ipc` 242 轮/s，把它当回归会误判。证据：`qemu_smp_test --cpus 1 2 4` 通过并新增 `[CORE] fast yield` 必须 > 0 的断言；`qemu_smp_bench_test --cpus 1 2 4 --write-baseline` 通过并刷新 `smp` 段；`./fox test --host-only` 141/141；`./fox lint` 通过，足迹基线已刷新（内核 text 87684→87828 B）。

- **2027-01-02（K1.8 第六片：`schedule()` 与任务表状态迁移拆出内核锁）**：`interrupt_dispatch()` 的定时器、抢占 IPI 与系统调用尾三条路径先在内核锁里做完非调度工作（滴答、CPU 记账、`ipc_deadlines`、`device_poll`、系统调用本体），先放开内核锁再调 `schedule()`；`schedule()` 只取调度锁（等级 3），把"补老化 → 选择 → 认领 → 提交"放进同一段临界区，`arch_task()` 在锁外执行。运行所有权收敛成 `Task.cpu` 上的一个字（`-1` 无主、`-2` 已终结、`>=0` 由该核拥有）：调度侧 `task_claim()` 用 CAS 认领，终结侧 `task_stop_claim()` 用 CAS(`-1 → -2`) 拿到"该线程不会再被切回用户态"的证据，`kill_process()` 因而不再需要内核锁去串行化选择与终结。三处时序修复：① 换出线程的归属要等 `arch_task()` 之后才交还，否则另一台核立刻认领同一线程、两台核共用一个 kstack（现象是 PID1 用户态 rip 落在指令中间字节、被当成 `out` 触发 #GP）；② 换出线程重新入队时归属仍在本核，唤醒方会放弃入队，因此交还归属时要在同一段调度锁里复查并补入队（否则 4 vCPU `smpbench` join 超时）；③ "同值跳过 CR3 写"与定向失效之间的窗口用全局失效代数 `arch_tlb_bump()` 关闭。槽位复用加 `task_slot_free()` 门禁。实测同机配对（1 vCPU）：`yield` 492960→512320 次/s、`cswitch` 113280→116800 次/s、`ipc` 22497→21750 轮/s、`syscall` 2.04M→2.11M 次/s，同核档本就不是锁的瓶颈，收益在噪声内；2 核宿主超配下 2 vCPU 档波动与切片前同级，不给倍数断言。证据：宿主 141/141、`qemu_smp_test --cpus 1 2 4`、`qemu_smp_bench_test --cpus 1 2 4`（刷新基线）、`qemu_fpu_test`、`qemu_user_test`、`qemu_native_test` 全绿，2 vCPU ×10 轮、4 vCPU ×6 轮 `threads-test` 无异常。

- **2027-01-02（K1.8 第五片：切换时跳过冗余的 CR3 与 FS 装载）**：`arch_task()` 原来每次切换都无条件 `mov %cr3` 与 `wrmsr IA32_FS_BASE`。写 CR3 清空本核整个 TLB，而线程共享同一份页表、多数线程 TLS 基址都是 0——这两笔写在实际负载里几乎全是白付。改法：`kernel/arch.c` 新增每 CPU 的 `active_cr3[]`/`active_fs[]`，`arch_cr3_load()`/`arch_set_fs()` 先比对再写；`core.c` 四处 `boot_cr3`（进程终结、异常隔离、兼容违规）改走 `arch_cr3_load()`，进空闲前 `arch_cr3_forget()`（`enter_idle` 在汇编里直接写 AP 内核地址空间），`task_dead` 与装载失败回滚在 `pages_free()` 前 `arch_cr3_forget_all()`（页表页会被下一个 `space_new` 复用成同一物理 PML4，"物理地址相等"不再等于"页表内容相同"）；`smp.c` 的 `low_write()` 借道同一入口。此前一次"CR3 相同就跳过"的实验曾让启动自检取指异常（CR2=RIP）并回退，真实原因就是这两条旁路未同步。实测（`smpbench`，1/2/4 vCPU）：`yield` 15.5/25.7/329 → **3.1/6.1/160 µs**，`ipc` 2960/1182/307 → **12377/2135/372 轮/s**，`cswitch` 4800/2560/770 → **74880/8960/1290 次/s**，`tlb` 221/493/2234 → **15.7/272/2585 µs**，`spin` 与 `syscall` 不动。同核档（1 vCPU）提升最大：切换从 208 µs 降到 13.4 µs。证据：`qemu_smp_test --cpus 1 2 4` 通过并新增 `[MM] cr3 writes/skips` 断言（写与跳过两类计数都 > 0，分别代表跨进程切换与同进程线程切换）；`qemu_smp_bench_test --cpus 1 2 4 --write-baseline` 通过并刷新 `smp` 段——跨档门槛从"1 vCPU 的 0.15 倍"改成绝对下限（IPC ≥ 200 轮/s、切换 ≥ 800 次/s），因为同核变快会把跨核档误判成塌陷；`./fox test --host-only` 141/141。

- **2027-01-02（K1.8 第四片：惰性 FPU 切换）**：`interrupt_dispatch()` 的三处 `arch_save`（FXSAVE 512 B）与 `arch_task()` 的 `fxrstor64` 全部删除，改成每 CPU 一个 `fpu_owner` 的惰性切换：属主就是目标线程时直接 `CLTS` 复用寄存器，否则把属主用过的状态存回私有区并置 `CR0.TS`，线程第一条 x87/SSE 指令触发 `#NM`（向量 7）时才 `fxrstor64` 装入；`task_dead`/`thread_exit` 撤销属主，`schedule()` 进空闲前把属主状态存回（否则它被别的核唤醒会装回旧映像）。纯整数线程从此不产生任何 FXSAVE/FXRSTOR。证据：启动自检新增 `sf_selftest_fpu()`（4 个线程各自在 x87 里跑精确的"自我取反"累加器，跨定时器抢占校验私有性），把 `arch_task()` 改成不置 `CR0.TS` 后这一项立即失败——用例确实能抓住漏存/漏装；`qemu_smp_test --cpus 1 2 4` 通过且新增 `[FPU] lazy loads/saves` 必须大于 0 的断言（1 vCPU 实测 231 次 `#NM`、228 次保存）。同一宿主配对实测 `yield` 18.3→16.4 µs（1.12×）与 18.6→14.7 µs（1.26×），IPC/切换的数字不动（它们的线程不是属主）。`qemu_smp_bench_test --cpus 1 2 4` 通过并刷新基线；本机核数从 3 降到 2 后对照行不再随核数增长，趋势断言改为"宿主 ≥3 核才断言，超配档位只记录"。`./fox test --host-only` 141/141。

- **2027-01-02（K1.8 第三片：`yield` 诊断行）**：`smpbench` 增加 `yield` 相位（一次系统调用 + 一次调度决策 + 回到自己，不换线程）：11.4 µs/次，而纯陷入/返回 0.48 µs、用户态循环 2 ns——`schedule()` 前的 `arch_save`（FXSAVE）与调度决策是 IPC（191 µs）与切换（120 µs）的公共固定成本。系统调用行的 1→2 倍数在同一镜像上反复跑会在 0.99×–1.46× 之间跳，断言改为绝对下限 50 万次/s。另记录一次回退的反向实验：`arch_task` 跳过同值 CR3 重写会让启动自检在 PID1 映像取指处异常，说明切换依赖该重写附带的整 TLB 失效。`qemu_smp_bench_test --cpus 1 2 4` 通过并刷新基线，`./fox test --host-only` 141/141。

- **2027-01-02（K1.8 第二片：等待者查找去掉整表扫描）**：`kernel/ipc.c` 新增 `sf_task_scan`（"曾分配到的最高槽 +1"，由 `task_scan_touch()` 在槽位分配点抬高），`ipc_deadlines_locked()`、`SYS_SEND` 的接收方查找、`invalidate`/`has_refs`/`ipc_cleanup` 与 `core.c` 的 `futex_wake`、预算窗口重置都不再扫 1024 个空槽。宿主 IPC 往返 1335.4→882.4 ns（748863→1133322 轮/s），guest IPC 行 4875→5242 轮/s（1 核）、1822→2212（4 核），但 1→2 仍是 0.95×——剩下的 ~120 µs/次在切换路径本身。同时修好 `bench_ipc` 的链接并登记进清单，宿主用例 141 项。`qemu_smp_test`、`qemu_capacity_test`、`qemu_ipc_stats_test`、`qemu_smp_bench_test` 全通过；`smp` 段与足迹基线已刷新。
- **2027-01-02（K1.8 第一片：`SYS_TICKS` 免锁快路径）**：`interrupt_dispatch()` 在取内核锁之前直接回填 `ticks` 返回，不再 `arch_save`、不重调度、不调 `device_poll`（8 字节对齐计数单次读不会撕裂；抢占仍由每 CPU 100 Hz 本地定时器负责）。同一基准的系统调用行从 88.3k/66.6k/23.0k 提到 2.06M/2.99M/1.40M 次/s（1/2/4 vCPU，单次 485/334/712 ns），1→2 由 0.75× 变成 1.45×，`qemu_smp_bench_test` 增加对应断言；IPC 4875/3915/1822 轮/s、上下文切换 8320/9280/4480 次/s 仍被全局锁串行化，留作 K1.8 剩余部分。`./fox test --host-only` 140/140，`qemu_smp_test --cpus 1 2 4`、`qemu_capacity_test` 通过；基线 `smp` 段与足迹基线已刷新。
- **2027-01-02（K1.7 多核基准）**：新增 `smpbench <level>` 命令行与 `tests/qemu/qemu_smp_bench_test.py`，五个相位（纯用户态对照、系统调用、IPC 往返、futex 上下文切换、建/拆页触发的 TLB 定向失效）全部在 PID1 内跑，每线程自划 400 ms TSC 窗口、主线程按滴答小睡收尾，1 核上不会被忙等挤掉。实测 1/2/4 vCPU：对照行 3.66/7.19/7.14×10⁸ 次/s（1→2 为 1.97×，vCPU 真并行），系统调用 88.3k/66.6k/23.0k 次/s、IPC 5285/3560/2420 轮/s、上下文切换 8.32k/8.64k/4.16k 次/s（不随核数增长，4 核回退），TLB 单次拆映射 124/146/325 µs（目标核 0/1/3，随核数上升）。数据入库 `tests/limits-baseline.json` 的 `smp` 段；E2 为 `qemu_smp_bench_test --cpus 1 2 4` 通过（趋势断言 + 关机 + 磁盘字节不变）。结论：加核无收益的根因仍是内核入口全局锁，队列新增 K1.8。
- **2027-01-02（K1.6 位图调度选择）**：每 CPU 运行队列改成按有效优先级分级的位图（0–3 级 + 不可选择级），选择从最高级往下取第一个非空位图、级内按槽位环轮转，代价固定为 (SF_PRIORITY_MAX+1)×RQ_WORDS 次字检查，与就绪线程数无关（宿主实测 2 与 64 个就绪线程同为 33 次字检查）。老化晋升改为 16 槽期限环逐滴答推进（一次就绪最多 3 次、跨度 ≤12 滴答），摊还 O(1)；到期槽逐位比对位图级别与当前滴答算出的级别，提前命中不会降级。被换出任务重新入队、`SYS_TASK_PRIORITY`/`SYS_TASK_CPU_BUDGET` 变更与预算窗口重置分别走 `rq_place`/`sched_relevel`/`rq_readmit`，保持位图与字段一致。E1 `test_scheduler` 3,739,900 项断言（含 200,000 次调度与 Rust 参照实现 `sf_sched_pick` 逐步一致、选取代价恒定、老化准时、预算耗尽与窗口回归），`./fox test --host-only` 140 项全绿；E2 `qemu_smp_test --cpus 1 2 4` 通过。
- **2027-01-02（K1.4 调度锁）**：新增等级 3 的 `sched_lock`，只落在 `rq_push`/`rq_pull` 两个最底层入队/出队写入上，每 CPU 队列位图与计数由它独占；上层只组合这两个原语，不会同级重入；候选扫描是无锁读取，容忍并发入队。任务表与 `schedule()` 本身仍归内核锁。至此 4.1 列出的五个子系统（外加时钟）都已各用独立锁。
- **2027-01-02（K1.4 IPC 锁）**：新增等级 2 的 `ipc_lock`，端点环、随附能力锚点与累计字节数由它独占；`ipc_syscall`/`ipc_cleanup`/`ipc_deadlines`/`ipc_grant`/`ipc_stats_snapshot` 在入口取放锁，静态辅助函数假定已在锁内；持锁期间允许调调度（阻塞/唤醒）与输出。E2 `qemu_echo_channel_test`、`qemu_ipc_stats_test` 均通过。
- **2027-01-02（K1.4 设备锁）**：新增等级 2 的 `device_lock`，设备槽位属主/BDF、IRQ 置位与 pending、DMA 金丝雀、隔离标志与状态快照由它独占；`pci_read`/`device_status`/`device_release`/`device_forget`/`device_poll`/`device_grant`/`device_io`/`device_irq_*` 在入口取放锁，实现函数改名 `*_locked` 供组合调用；PCI 配置端口对与 IOAPIC 间接寄存器、VT-d 授权/撤销都在这把锁下串行化。E2 `qemu_hardware_test` 通过（ahci/nvme/nvme4k）。
- **2027-01-02（K1.4 时钟锁）**：新增等级 2 的 `clock_lock`，墙钟锚点、锚点滴答、时区与 FADT 世纪/复位事实由它独占；`clock_get`/`clock_anchor`/`clock_platform`/`platform_port` 在入口取放锁，CMOS 索引/数据两端口的多核并发也在这把锁内串行化。E2 `qemu_platform_test` 通过（两次启动 RTC 基线不同、realtime 走 RTC 锚点、uptime 单调、重启经 ACPI/0xCF9/i8042 回退完成）。
- **2027-01-02（K1.4 共享内存锁）**：新增等级 2 的 `shm_lock`，共享内存槽位、授权表与映射表由它独占；`shm_syscall`/`shm_release_pid` 在入口统一取放锁，内部实现保持每条 return 都在锁内。锁序重排为内核锁(1) → 子系统锁(2) → 调度锁(3) → 页池锁(4) → 控制台锁(5)，`test_lock_order` 验证五级全序与"子系统锁互套""页池锁内取子系统锁"的拒绝；E1 139 项全绿，E2 `qemu_gui_test` 通过（图形栈实际走 create/map/grant/close 与进程终结回收）。
- **2027-01-02（K1.4 页池锁）**：新增等级 2 的 `page_lock`，物理页账目（帧位图、属主、分配游标、空闲计数、每进程页计数）从全局锁里摘出来：`page_alloc`/`page_free_phys`/`pages_free`/`space_unmap_range`/`page_pool_free` 都在锁内完成，PTE 清除也在锁内、失效 IPI 移到锁外；锁是叶子锁，`space_new`/`space_map_anon` 只顺序调用叶子。锁序扩充为内核锁(1) → 页池锁(2) → 控制台锁(3)，`test_lock_order` 增加三级全序与"控制台锁之内取页池锁"的拒绝用例。宿主用例单线程直接读写池，真机构建才真正取用；E2 `qemu_page_quota_test` 通过（限额回滚、精确降额、子进程回收与页复用），说明池账目在锁内仍然自洽。
- **2027-01-02（K1.4 快路径）**：串口输入中断（向量 `0x24`）与 PID1 的 `SYS_CONSOLE_READ` 改在中断分发入口直接返回，不取全局锁；控制台输入环形缓冲改由控制台锁独占（串口中断与外壳轮询两个写者），两者都不改任务/调度状态，抢占仍由 100 Hz 本地定时器保证。关机前打印 `[CONS] fast irq=… read=…`，E2 断言两项都大于 0：`qemu_smp_test --cpus 1 2 4` 实测串口输入中断 562/562/562 次、`SYS_CONSOLE_READ` 694/694/692 次全部走快路径，广播 IPI 仍为 0。
- **2027-01-02（K1.4）**：引入锁序框架（`KernelLock.rank` + 每 CPU `lock_held[]` 位图，等级必须严格递增，乱序/同等级重入在入队前 panic，断言在宿主与真机构建都开启）；第一把独立锁是控制台锁（等级 2），`serial()`/`console_fb_init()` 的串口、framebuffer 与启动日志行缓冲改由它独占，取锁前后保存/恢复 IF；`enter_idle` 改经 `idle_entry` 的 C 路径释放全局锁以同步清位图；panic 路径置 `console_panic` 跳过加锁，避免持锁核失效卡住 panic 输出。E1 新增 `test_lock_order`，E2 `qemu_smp_test --cpus 1 2 4` 复跑通过。调度/内存/IPC/SHM/设备仍共用全局锁。
- **2027-01-01（K1.3）**：抢占 IPI 改单播（落回本核不发）、进程终结/亲和变更按 `task_cpu_mask(pid)` 定向、TLB 失效按同一掩码定向且判据改为"改动过 PTE"；广播只剩 PIT 兜底路径；`SYS_SHUTDOWN` 前打印 `[SMP] ipi preempt/tlb/broadcast`，E2 断言 `broadcast=0`、多核定向抢占 >0，E1 覆盖目标掩码边界。
- **2027-01-01（K1.2）**：每核改用 LAPIC 周期定时器（向量 `0x72`，100 Hz），周期计数由 PIT 通道 2 的 10 ms 窗口校准；全局 `ticks`、预算窗口与 IPC 截止时间只由 CPU0 推进，其他核只累加 `cpus[i].ticks`；校准成功即屏蔽 8259 IRQ0，失败回落 PIT；抢占 IPI 拆为独立向量 `0x70`，不再与定时器共用。E1 `test_scheduler` 覆盖三种滴答归属，E2 `qemu_smp_test --cpus 1 2 4` 要求每核出现本地定时器证据行；同时放宽该用例在 8 核下的启动等待上限（TCG 自检超过原 45 s，属测试假设过紧）。8 vCPU 在 2 核宿主上仍会在启动自检阶段失败，HEAD 基线同样失败，8 核可用性仍按 K1 退出条件待验。
- **2026-12-31（接口契约）**：新增[内核—模块接口契约](../architecture/MODULE_INTERFACE.md)，明确"内核只提供一份接口、模块只能使用这份接口、不得裸调用"；4.4 节补入接口完整性缺口（`libsf` 缺 `r10` 封装、具名包装不全）与 K3 验收条件，修正原文把接口收敛写到 K4 的错误。
- **2026-12-30（K1.1）**：K0 收口转 DONE；落地每 CPU 分级位图运行队列（有效优先级 4 级 + 老化期限环，选取代价与就绪线程数无关）、唤醒选核、空闲核迁移与 `SYS_TASK_AFFINITY=58`；修复空闲路径重复清 `cpu` 的所有权竞态与 `test_gpt` 对 README 首字符的过期假设；E1 `test_scheduler`、E2 `qemu_smp_test --cpus 1 2` 通过。
- **2026-12-30（核对）**：明确 1.0 前不要求真机验证，K0–K7 以 E1/E2 判定、E3 真机项只在 1.0 发布门执行；修正地基审计中的配额描述（`SYS_TASK_PAGE_LIMIT` 已支持 0–4096 页设置）；图形解冻条件改为 K4；明确分层解冻条件仍受 K7 统一解冻门约束。
- **2026-12-30**：文档重构为"状态 / 交接 / 最终形态"三份；新增内核地基审计；阶段切换到 K0，上层功能冻结。
- **2026-12-25**：GOALS 度量收口，推进 U2 存储与数据上限；F2 ext2 数据卷完成。
- **2026-11-28**：启动路径收敛，加电到就绪 17.49 s → 5.49 s；新增 guest 内 IPC 基准。

更早的逐条记录见 [PROGRESS.md](PROGRESS.md)。
