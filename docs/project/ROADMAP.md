# 路线图：以提高系统上限为方向

更新日期：2026-12-12

## 0. 文档定位

本文件回答“接下来做什么、先做什么、什么算完成”。长期目标与验收口径以 [目标纲要](GOALS.md) 为准，当前事实以 [STATUS](STATUS.md) 和代码为准，逐轮历史证据见 [PROGRESS](PROGRESS.md)。

系统定位只有一句话：**极简 Core 0 是唯一内核，其余功能全部是 `.sfmod` 模块，`.sfk` 应用依托模块提供的运行时与服务运行**。详见 [系统分层与运行模型](../architecture/OVERVIEW.md)。

## 1. 方向：提高系统上限

下一阶段不再以“增加新的纵向演示切片”为主，而是逐项抬高系统的真实上限。所有工作都必须能回答：**抬高了哪一个上限、抬高到多少、用什么证据证明。**

| 上限类别 | 具体含义 | 典型指标 |
| --- | --- | --- |
| 容量上限 | 内核与服务的资源规模 | CPU 核数、进程/线程数、端点/能力数、物理内存、文件数与卷容量 |
| 硬件上限 | 能稳定驱动的真实硬件 | NVMe/AHCI、xHCI、现代网卡、MSI/MSI-X、IOMMU、GOP |
| 性能上限 | 单位时间能完成的工作 | IPC 延迟、启动时间、文件吞吐、TCP 吞吐、调度抖动 |
| 可靠性上限 | 故障与长期运行下的可用性 | 掉电一致性、服务重启、72h soak、升级回滚、内核转储 |
| 生态上限 | 第三方能独立做到什么 | ABI 1.0、SDK、包仓库、签名发布、支持矩阵 |

方向约束：

1. 不把文件系统、协议、策略或图形逻辑重新放进 Core 0。
2. 上限提升优先通过模块与预算配置完成，其次才是内核机制扩展。
3. 每个上限必须有数值、错误码、回收路径、宿主测试与 QEMU/真机证据。
4. 已冻结的 ABI、包格式与服务协议只允许追加，并附 ABI 快照审阅。

## 2. 当前上限基线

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
| ABI 快照条目 | 907 |
| POSIX 运行时导出 | 19 |
| 包导入项上限 `native_imports` | 32 |
| 包导出项上限 `native_exports` | 64 |
<!-- END GENERATED:limits -->


| 维度 | 当前 | 下一档目标 | 证据等级 |
| --- | --- | --- | --- |
| CPU | 最多 8 核；QEMU 2 核验证 | ≥ 4 核真机稳定，x2APIC 与中断亲和 | E2 → E3 |
| 任务/线程 | 256 任务槽 / 1024 线程槽 | 按预算配置，≥ 256 进程 / ≥ 1024 线程 | E1/E2 |
| 物理内存 | 4 GiB QEMU 来宾管理 4022 MiB；内核页表用到 4 GiB 边界处的物理页 | 覆盖整机 RAM ≥ 4 GiB，按需分配与回收 | E2 → E3 |
| 能力/IPC | 每任务 32 句柄、64 端点、4096 B 正文 | 按任务预算配置；大消息走共享内存 | E1/E2 |
| 存储 | 块协议 512 B；设备扇区 512–4096 B | 通用可写卷 ≥ 100 GiB、≥ 100k 文件 | E2 → E3/E4 |
| 文件系统 | FAT32 单卷 64 MiB；持久化 5 × 16 KiB | 更大卷、配额、原子提交与恢复 | E1 |
| 网络 | 8 连接、240 B 载荷、legacy virtio-net | ≥ 64 连接、IPv6/DNS、≥ 500 Mbps、现代网卡 | E2 → E3 |
| 图形 | 单一 `sf-wm` 直写 framebuffer | 客户端 surface 协议、多窗口与文本输入 | E2 → E3 |
| 应用 | 8 MiB 映像、单一运行时库、19 项 POSIX 子集 | ABI 1.0、SDK、第三方打包与分发 | E1/E2 → E3 |
| 可靠性 | QEMU 故障注入；持久化提交顺序采样 | 1000 次掉电、72h soak、真机升级回滚 | E2 → E4 |

可重复实测入口：`python3 tools/limits.py`（`fox limits`）输出声明上限、宿主 IPC/存储基准与 QEMU 启动耗时，明细见 [STATUS](STATUS.md) 第 2.1 节。产品构建默认关闭启动自检（`SF_BOOT_SELFTEST=0`），实测 5.5 s 满足 ≤ 10 s 目标；`fox test` 使用测试构建保留全部启动自检。

### 2.1 足迹基线（R3）

足迹门禁直接测量构建产物，不依赖编译器工具链：`python3 tools/limits.py --footprint-only`
读取 `build/kernel.elf` 的 PT_LOAD 段与 `build/sf-*.sfmod` 的段描述符，并解析 `sf-init`
清单中的 `resource_limits.memory` 声明。`python3 tools/limits_compare.py --footprint-only`
以 `tests/footprint-baseline.json` 为基线：内核 text/rodata/data/BSS、模块代码段与常驻页
增长超过 5% 即失败；`sf-init` 映像不得超过清单声明；新增或消失的模块必须显式更新基线。
`fox footprint` 是同一门禁的本地入口，Linux CI 在宿主测试后执行。

<!-- BEGIN GENERATED:footprint -->
<!-- 由 `python3 tools/docs_facts.py --write` 生成；来源：tests/footprint-baseline.json。请勿手改；更新基线需显式提交 `python3 tools/footprint.py --write-baseline` 的产物。 -->
| 足迹 | 基线值 |
| --- | --- |
| 内核 text | 211326 B |
| 内核 rodata | 42236 B |
| 内核 data | 5432 B |
| 内核 BSS | 30714568 B |
| 内核映射合计 | 30973562 B |
| `sf-init` 映像 / 清单声明 | 343765 B / 2097152 B |

| 模块 | 代码段 | 常驻页 |
| --- | --- | --- |
| `sf-ahci.sfmod` | 4942 B | 3 |
| `sf-fs.sfmod` | 64619 B | 75 |
| `sf-gui-probe.sfmod` | 947 B | 1 |
| `sf-init.sfmod` | 157765 B | 84 |
| `sf-libsf.sfmod` | 19555 B | 7 |
| `sf-native.sfmod` | 39061 B | 12 |
| `sf-nvme.sfmod` | 4644 B | 4 |
| `sf-persist.sfmod` | 64245 B | 102 |
| `sf-time.sfmod` | 5252 B | 2 |
| `sf-usb.sfmod` | 9477 B | 3 |
| `sf-virtio-blk.sfmod` | 5280 B | 3 |
| `sf-virtio-net.sfmod` | 20659 B | 8 |
| `sf-wm.sfmod` | 35923 B | 12 |
<!-- END GENERATED:footprint -->

## 3. 阶段计划

阶段编号表示上限成熟度，不表示功能数量。每个阶段只有退出条件全部满足才能宣称完成。

### U0 · 收敛与度量（当前，对应 GOALS G0）

**目标**：把已有能力收敛为可测量、可回归、可交接的基线，并冻结“内核—模块—SFK”边界。

范围：

- `sf-init` 只保留引导、策略与外壳；命名空间、RAMFS、`/disk` 投影已在 `sf-fs`，继续清理残留耦合。
- 为第 2 节每个上限建立可重复测量：最大任务/线程、内存占用、IPC 延迟、启动时间、文件与网络吞吐。`tools/limits.py` 已覆盖容量、启动、存储、guest 内 IPC、UDP 吞吐与回显、图形软件合成帧率及工作区重绘。TCP 流式吞吐、显示器刷新率与参考真机基线待补。
- 固化模块归属表：文档中的服务与实际进程一一对应。
- 全量宿主 + QEMU 回归、ABI 快照审阅、Linux/Windows CI 最新提交全绿。

退出条件：

- 上限基线表有实测数字与测试脚本，涵盖宿主与 QEMU 的测量结果。
- 没有“文档说属于模块、代码却在内核”的例外。
- 至少 1 台参考真机可启动到串口或图形控制台（不要求安装）。

### U1 · 容量上限

**目标**：把固定小上限改为按内存预算配置，使系统能承载真实工作负载。

范围：

- 任务/线程/端点/能力槽从固定值改为启动期预算；目标 ≥ 256 进程、≥ 1024 线程。
- 物理内存管理覆盖整机 RAM（≥ 4 GiB），用户页按需分配与回收；保留无 swap 的有界语义。
- 受权服务可创建进程，而非只有 PID 1 能创建地址空间。
- 内核页池从固定 4096 页改为可配置，并保留失败关闭与回收路径。
- x2APIC、CPU 亲和与中断分发评估。

现状（2026-12-03）。任务槽 256 / 线程槽 1024 / 端点 64 已落地，新增 `SYS_CAPACITY_INFO`
只读快照；页池改为启动期从 EFI 内存图发现并按 `frames/128`（8..256）推导进程预算，
保留失败关闭与完整回收；`capacity-stress` 在 256 MiB QEMU 下铺满到 250 进程后返回
`SF_NO_SPACE` 且回收无泄漏（E2）。两个线程饱和周期均占用 1018 个探针槽，回收后恢复基线。
内核从 EFI 内存图映射 8 GiB 物理地址范围内的可用 RAM。1.5 GiB 和 4 GiB QEMU 来宾分别管理
1462 MiB 和 4022 MiB，后者的 PID 1 页表根物理地址为 `0x100000000`（E2）。
双核 QEMU 验证了 Root 核准镜像后由指定 PID 建立子进程，以及用过的票据被拒绝（E2）。
4 核和 8 核 QEMU 验证了 AP 启动、线程回收及预算；8 核存储与网络共存验证通过（E2）。
仍待真机验证、生产服务接入委派、x2APIC 后端、CPU/中断亲和性与 72h 浸泡。

退出条件：

- 容量压测达到目标值，超出时返回明确错误码而非崩溃。
- 72 小时内高负载无泄漏、无死锁；内存增长 < 1%。
- 证据达到 E1 + E2，真机部分达到 E3。

用启用启动自检的镜像运行 `python tests/qemu/qemu_soak_test.py`。测试在同一台双核 VM
反复填满进程和线程槽，检查页框回收与持久化磁盘字节，持续更新 `build/u1-soak-results.json`。
`--seconds` 可缩短冒烟验证，报告中的 `u1_72h_passed` 标记完整 72 小时结果。
一次 902.15 秒的双核 QEMU 运行完成 251 轮，回收后的已用页框始终为 2914，磁盘字节一致（E2）。

### U2 · 存储与数据上限

**目标**：让“可写数据”从原型走向可信主存储。

范围：

- FAT32 已接入 `/disk` 与 `/persist`，支持嵌套目录、文件操作与 mkfs；剩余工作是更大卷、原子多文件提交、权限/配额模型与安装器路径。
- 卷容量 ≥ 100 GiB、≥ 100k 文件；保持原子重命名与 fsync 语义。
- 1000 次随机掉电注入后 fsck 通过，已提交数据不丢。
- AHCI/NVMe 真机验证；4K 逻辑扇区路径补真机证据。
- 安装器：分区、格式化、写入系统、建立引导项、首次启动与救援模式。

退出条件：

- 2 台真机完成“安装 → 启动 → 写入 → 重启 → 读回”并可重复重装。
- 掉电与恢复达到 E4；数据丢失为零。
- 存储错误可诊断、可降级为只读、可恢复。

### U3 · 硬件与性能上限

**目标**：在参考硬件上稳定运行，并让性能可回归。

范围：

- 真机矩阵 ≥ 2 台（Intel / AMD 各一）；≥ 4 核、≥ 4 GiB RAM、NVMe/AHCI、xHCI HID。
- 网络 v2：IPv6、DNS、socket 风格 API、≥ 64 并发连接、现代网卡与 MSI-X、DHCP 重连。
- 图形：客户端 surface 协议、多窗口、焦点、剪贴板、文本输入；终端模拟器与编辑器。
- 公开 IPC、调度、文件系统、网络性能基线；性能回退 > 10% 阻断合入。
- 启动到 shell ≤ 10 s、启动到图形 ≤ 20 s（NVMe 参考硬件）。

退出条件：

- 参考真机完成“登录 → 编辑 → 交叉编译 → 运行 → 网络传输 → 关机”闭环。
- 性能门进入 CI；真机证据达到 E3。

### U4 · 可靠性与发布上限

**目标**：达到可被第三方独立安装、升级和恢复的发布水平。

范围：

- A/B 升级、失败自动回滚、版本撤销、Secure Boot 信任链与密钥轮换。
- 72 小时混合负载 soak；服务故障自动恢复；内核 panic 可读转储；看门狗。
- ABI 1.0 冻结；SDK、模板、示例与文档齐全；包仓库与签名发布流程稳定。
- 30 天真实使用 dogfood；漏洞响应与支持矩阵。

退出条件：

- 第 3 节验收矩阵全部通过；升级/回滚重复 100 次无变砖。
- 第三方按文档在受支持硬件上独立完成安装与升级。
- 所有对外声明标注 E1–E4 证据等级。

## 4. 优先级与执行顺序

1. **P0 度量与容量**：先建立上限基线，再做 U1 的预算化与内存扩展。
2. **P1 存储与硬件**：U2 与 U3 并行推进；存储可写性是日常使用的硬门槛。
3. **P2 生态与发布**：U4 在 P0/P1 稳定后启动，避免同时扩大边界。

每轮工作遵循以下门禁：

- 宿主测试 `python3 tools/test.py --host-only` 通过；
- 涉及内核、ABI、QEMU 行为时完整 `python3 tools/test.py` 通过；
- ABI 快照仅追加并有审阅记录；
- 文档（STATUS/ROADMAP/对应架构文档）与代码同步；
- Linux 与 Windows CI 均为最新提交通过。

第 5 节的修订提案不改变上述门禁，只在其上增加工作负载、足迹与真机证据三类检查。

## 5. 路线修订提案（2026-12-12）

### 5.0 现状判断

U0 的“度量基础设施”已经收口：上限数字由 `tools/docs_facts.py` 生成，`limits` 有 PR 与 nightly 两档门禁，测试清单在 `tests/manifest.json`，fuzz 有 smoke 与 nightly，`doc_lint` 校验生成块。继续在同类工具上加码，收益已经很小。

当前风险集中在三处：

1. 四条上限线（容量、存储、硬件、图形）各自推进，但没有一个阶段对 GOALS 的 S1「开发终端」闭环负责；仓库里还没有终端模拟器、编辑器或文件管理器，TCP 也仍是一次性收发。
2. E3/E4 依赖人工上机，真机矩阵、掉电与 72h soak 无法在提交级别复核，U4 的“第三方独立验证”缺少可重复的证据来源。
3. “极简 Core 0”目前只是口头不变量：单映像 RW 预算已有，但内核 text/BSS、模块代码段与常驻页没有预算门；容量有数字，足迹没有。

以下提案不新增纵向演示，只补证明链与被遗漏的上限。

### 5.1 R1（P0）把 S1 工作负载闭环立为独立门禁

- 问题：U2/U3/U4 按资源维度切分，可能全部“通过”却仍没有一条可日常使用的路径；S1 是 GOALS 的主场景，但终端、编辑器尚未存在。
- 动作：在 U1 后增加 **U1.5 工作负载骨架**，只定义最小应用集合与预算：终端模拟器、编辑器、文件管理器，以及调用交叉编译产物的构建包装。每个 PR 跑 QEMU `workload` 场景：登录 → 打开终端 → 编辑并保存到 `/disk` → 运行编译产物 → TCP 拉取一次远端数据 → 退出。
- 验收：该场景进入 `tests/manifest.json` 的 qemu 组并纳入聚合报告；运行时导出集按这个场景反推，而不是先扩导出集再找用途。E2 起步，U3 转 E3。
- 约束：终端、编辑器、文件管理器都是 `.sfk` 应用，不塞进 `sf-init`；安装器同样按 `.sfk` 实现，通过能力模型获得块设备访问，不在引导器里做分区逻辑。
- 现状（2026-12-13）：U1.5 骨架已落地。新增 `sf-edit.sfk`（`runw` 授予读写目录，创建/覆盖/追加文本）与 `sf-files.sfk`（只声明 `namespace.read`，经 `runat` 只读委派枚举目录并输出类型/大小）两个工作负载应用；新增显式 `namespace.write` 清单能力与 `runw <可写目录> <应用> [参数]` 委派，写权限只来自带 `OPEN_WRITE` 的父目录句柄（文件 RPC `OP_CREATE` → 命名空间 `OP_NS_CREATEAT=230`），普通 `run`/`runat` 仍只读。`tests/qemu/qemu_workload_test.py` 进入 qemu `system` 组并纳入聚合报告：登录 → 串口终端入口 → `sf-edit` 保存与追加到 `/disk` → `sf-files` 列表 → 运行编译产物 `hello.sfk` → TCP 拉取一次远端数据 → 退出，同时断言卷内容变化。应用侧控制台读入已补齐：`/dev/console` 允许 `OPEN_READ`，Fs 经 `OP_NS_CB_CONSOLE_READ=248` 向 Root 拉取至多请求字节，无输入返回 `SF_WOULD_BLOCK`；Root 仍独占 pid 1 的 `SYS_CONSOLE_READ`。**后续增量**：终端 `.sfk` 与真实编辑器后置到 surface 协议可用之后；串口 shell 仍是默认会话入口。

### 5.2 R2（P0）建立可重复的 E3 硬件实验室

- 问题：U0 退出条件只要求“1 台真机能启动”，U3 要求“≥ 2 台真机矩阵”，但没有描述证据如何自动产生；手工串口截图无法支撑 U4 的第三方验证。
- 动作：定义硬件实验室契约：至少 2 台参考机（Intel/AMD 各一）、串口转 USB 日志、可控电源（继电器或 vPro/AMT）、USB 或 PXE 部署镜像、自动采集启动日志与测试 JSON；nightly 跑真机冒烟（启动 → RTC → NVMe/AHCI 读写 → USB HID → 网络 → 关机重启），结果写入 `build/results/hardware/`，并记录机型、固件版本与 BIOS 设置。
- 验收：任一提交都能回答“哪台机器、哪个固件、哪次运行通过或失败”；失败保留串口尾部与 panic 记录。这是 U4 的前置条件，不是 U4 的收尾工作。

### 5.3 R3（P1）内核与模块足迹预算

- 问题：`limits` 量化了容量与延迟，但没有量化“极简”：内核 text/data/BSS、`sf-init` 的清单内存预算（2 MiB）与实际映像体积、各 `.sfmod` 代码段与常驻页、启动包大小都没有门禁，功能提交可以静默把内核养大。
- 动作：`tools/limits.py` 增加 `footprint` 一节，从构建产物直接测量；设三档预算：内核镜像不超过当前基线 + 5%、`sf-init` 映像不超过清单声明、模块代码段与常驻页各自成表；超出必须在 PR 中说明理由并显式更新基线。
- 验收：足迹表与容量表一起进入 ROADMAP/STATUS 的生成块；CI 对超阈值增长失败。E1。
- 现状（2026-12-13）：已落地。新增 `tools/footprint.py` 解析 `build/kernel.elf` PT_LOAD 段与 `build/sf-*.sfmod` 段描述符，`tools/limits.py --footprint-only` 输出足迹，`tools/limits_compare.py --footprint-only` 以 `tests/footprint-baseline.json` 执行 5% 增长门与 `sf-init` 声明预算门；`fox footprint` 与 Linux CI 的 Footprint gate 使用同一入口，生成块已进入 ROADMAP/STATUS 第 2 节。

### 5.4 R4（P1）统一块设备与中断模型，补齐 USB 存储

- 问题：virtio-blk、AHCI、NVMe 各自实现半块读改写、FLUSH、错误映射与重试，语义靠人工对齐；NVMe 使用轮询，IOMMU 未做 MSI 重映射，也没有 MSI/MSI-X 抽象。GOALS 要求 USB 键盘/鼠标/存储热插拔，路线图只写了 HID。
- 动作：
  1. 定义 ring 3 内部的块请求接口（提交/完成/取消、扇区大小、FLUSH、错误码）与 IRQ/MSI 向量申请接口，驱动只保留寄存器与 DMA 差异；
  2. 建立驱动一致性套件：同一组向量（512/4096 扇区、半块写、FLUSH 悬挂、EIO 注入、热移除、并发队列）对四个驱动各跑一遍；
  3. 增加 USB BOT/SCSI 存储，纳入同一套件。
- 验收：新增驱动只实现差异部分即可通过一致性套件；MSI-X 至少在一个网卡或 NVMe 路径上启用并有 INTx 回退；E2 → E3。

### 5.5 R5（P1）时间与电源成为正式平台服务

- 问题：代码中只有 `SYS_SHUTDOWN` 写 ACPI 端口，没有 RTC/墙钟读取，也没有 ACPI reset（重启）。GOALS 的 G1 与验收矩阵明确要求 RTC 与关机/重启，路线图没有归属。
- 动作：启动期用 UEFI RuntimeServices `GetTime` 建立墙钟基线，运行期由模块读取 CMOS/RTC 并处理闰年与时区偏移；区分 monotonic、boottime、realtime 三个时钟域，并定义失败语义（RTC 不可用时返回明确错误而非猜值）；补 ACPI reset register 与键盘控制器回退。
- 验收：跨重启时间正确，断电后不回退到构建时间，无 RTC 机型明确降级；错误码与回收路径进入失败语义表。E2 → E3。
- 状态：已完成（2026-12-13），真机 RTC 与 ACPI reset 证据归入 R2。UEFI `GetTime` 建立基线；ring 3 `sf-time` 授权后经 `SYS_PORT_IO` 直接读取 CMOS 并自行处理 UIP、双读、BCD/世纪/闰年与时区，再用 `SYS_CLOCK_ANCHOR` 锚定 realtime；内核只保留三时钟域、端口准入、`SYS_PLATFORM_INFO` 平台事实与重启；`SYS_REBOOT` 走 ACPI reset→0xCF9→i8042→三重故障回退；`test_time`、`test_platform_syscall` 与 `qemu_platform_test` 覆盖 CMOS 采集、端口准入、跨重启时间与重启路径（E2）。

### 5.6 R6（P1）Secure Boot 信任链前置探针

- 问题：现有签名只覆盖包，文档明确说明“不是 UEFI Secure Boot”；路线图把 Secure Boot 放在 U4。信任链会反向约束引导器实现、密钥存储与升级流程，放到最后做代价最高。
- 动作：在 U1 做一次限时探针，回答三个问题：走 shim 还是自签 KEK 注册；dbx 更新与密钥轮换由谁负责；包签名与镜像签名如何分层。同期把发布物分成 development bundle 与 release bundle，release 包禁止包含开发公钥、默认账户与测试结果。
- 验收：OVMF 开启 Secure Boot 后签名 `BOOTX64.EFI` 可启动、未签名被拒；一次密钥轮换演练通过；发布门能拒绝开发信任材料。探针结论写入 [TRUST](../architecture/TRUST.md)，U4 只做产品化。

### 5.7 R7（P1）文件系统：从自研格式迁移到可插拔驱动

- 问题：自研 SFRFS1/SFRFS2/SFRWFS1/SFRWFS2/SFTXN 与上层服务深度耦合，新增格式必须改动命名空间、持久化与镜像工具。目标是用通用格式替换，并让后续格式只实现一份驱动。
- 动作（2026-12-16，已完成）：删除全部自研格式、测试与规范；新增 `include/fs_driver.h` 卷/vtable/注册表，FAT32 为第一个驱动（`services/fat32.c`）；`sf-fs`、`sf-persist` 只依赖 `SfFsVolume` 与路径操作；整盘改为 `/disk`、`/persist` 两个 64 MiB FAT32 卷；`tools/package/mkfat.py` 与内核驱动共用几何算法。
- 验收：宿主 `test_fat32` 与 `test_namespace_fat32` 通过；`test_namespace_ownership` 断言驱动与存储状态仍只在对应服务内；构建、QEMU mkfs、只读镜像与持久化重启场景由 CI 复核。
- 后续：更大卷、UTF-8 LFN、POSIX 权限、原子 rename/多文件提交、fsck 与 100 GiB / 100k 文件目标仍待实现。
- 重新规划（2026-12-17）：不再按“再加一种格式”推进，改为**上限优先**——先按生产级天花板搭 VFS v2、64 位对象/偏移、动态挂载表、GPT 分区与 1 MiB 级块 I/O，再按阶段填充 ext2 数据卷、只读系统镜像、journal/fsck、overlay 与 exFAT。上限分档、磁盘布局与 F0–F7 验收见[多文件系统框架规划](../design/MULTIFS.md)。
- F0 进展（2026-12-19，已完成）：VFS v2 类型与能力位落地（4096 B 路径、255 B 名称、64 位偏移/目录游标、64 个驱动、8 个挂载点、`state_size` + `SfFsPool` 状态分配、`statfs/getattr/setattr/fsync`、带标志 rename）；新增挂载表骨架并实现最长前缀与跨挂载 `SF_EXDEV`；FAT32 驱动适配 v2 且 LFN 上限提到 255 码元；命名空间节点 128→256、路径 96→256，移除 v1 的静态上限外部依赖。新增宿主 `test_vfs`，`test_fat32`/`test_namespace_fat32` 全量回归通过。剩余：命名空间路径扩到 4096（动态节点表 + 协议分块）、同进程多挂载点在 `sf-fs` 内启用、F1 GPT/分区与 1 MiB 块 I/O。
- F1 进展（2026-12-19）：分区层与块设备视图落地。新增 `include/gpt.h`/`services/gpt.c`（PMBR 保护分区、头与条目 CRC、重叠/越界/条目超限/只读诊断，16 分区上限）与 `tools/package/mkdisk.py`（PMBR + 主/备 GPT + 多 FAT32 分区，复用 `mkfat` 几何）；FAT32 的 BPB 解析与扇区读写统一经 `sf_fs_dev_*`，驱动只看到 `base+sectors` 的卷内视图；`sf-fs` 挂载时优先按 GPT 第一个 FAT32 分区建立 `/disk`，无 GPT 时回退固定双卷。新增宿主 `test_gpt`（67 项，含工具生成镜像的解析与挂载）。
- F1 写路径进展（2026-12-23）：`OP_BLOCK_WRITE_RUN`/`OP_FS_BLOCK_WRITE_RUN` 生效，单条消息提交 8 个连续扇区（4 KiB）；`sf-fs` 增加 4 KiB 写合并缓冲，读/flush/挂载/卸载前先刷新，virtio-blk 直接运行写，AHCI/NVMe 由块代理退回半块写。新增宿主 `test_block_write`（43 项），`test_block_reply` 覆盖运行写契约与回退（persist 1992、storage 4144 项）。剩余：1 MiB 级共享缓冲/DMA 环形队列、AHCI/NVMe 原生运行写、每卷缓存与并发锁、`/persist` 切换到 GPT 分区（随 F2 数据卷迁移）。
- F2 只读里程碑（2026-12-23）：新增 `include/ext2.h`/`services/ext2.c` 只读驱动（rev0/rev1、1/2/4 KiB 块、128/256 字节 inode、直接与一/二/三级间接块、inode 权限/uid/gid），拒绝 journal/recover/extents/64bit/meta_bg 与未 clean 卷；`tools/package/mkext2.py` 生成 4 KiB 块、256 字节 inode 的镜像；驱动注册进内置表，`sf_fs_mount(name=0)` 自动探测。新增宿主 `test_ext2`（228 项），`test_vfs`/`test_gpt`/`test_namespace_fat32`/`test_storage`/`test_block_write` 回归通过。剩余：可写 ext2（位图与 inode 分配、原子 rename、fsync）、时间戳、`/persist` 迁移、100 GiB/100k 文件验收与 `test_namespace_ext2`。
- F2 可写里程碑（2026-12-23）：ext2 增加 `create/unlink/rmdir/rename`（非原子）、`write/truncate` 与 `setattr(mode,uid,gid)`；块/inode 位图直接分配，空闲计数同步块组描述符与超级块，目录项复用槽位与追加目录块，截断清零块尾并回收空间接块，删除回收数据块与指针树，新块先清零。`caps` 去掉 `SF_FS_CAP_READ_ONLY`，只读挂载仍拒绝全部写入口。`test_ext2` 增至 368 项，写后镜像经 `e2fsck -fn` 校验；`mke2fs` 生成的真实 16 MiB 镜像上人工验证创建/写入/目录移动/删除后 fsck 零差异。`test_vfs`/`test_gpt`/`test_namespace_fat32`/`test_storage`/`test_block_write` 回归通过。剩余：原子 rename 与事务提交、fsync 语义、时间戳、`test_namespace_ext2`、`/persist` 迁移与 100 GiB/100k 文件验收。
- F2 命名空间里程碑（2026-12-23）：新增宿主 `test_namespace_ext2`（43 项），ext2 卷经 `namespace_runtime` 完成创建/写入/rename/删除校验/跨目录移动/只读拒绝/重挂载可见性，写入后镜像经 `e2fsck -fn` 校验；`volume_create` 在 `SF_FS_CAP_POSIX_MODE` 下把 mode/uid 写入 inode 并在失败时回滚，FAT32 行为不变。`test_namespace_fat32`/`test_ext2`/`test_vfs`/`test_storage` 回归通过。剩余：chmod/chown 向卷传播、原子 rename 与事务提交、时间戳、`/persist` 迁移与 100 GiB/100k 验收。
- F2 元数据传播里程碑（2026-12-24）：`SfNsDirBackend` 增加 `assign`，`sf_ns_assign` 对卷节点先写 inode 再更新节点表；`volume_assign` 把 chmod/chown 转成 `sf_fs_setattr`，只读挂载拒绝，FAT32 保持 sidecar 语义。ext2 `setattr` 改为全字段覆盖。`test_namespace_ext2` 47 项、`test_ext2` 370 项，`test_namespace_mutations`/`test_namespace_fat32`/`test_vfs`/`test_storage` 回归通过。剩余：原子 rename 与事务提交、时间戳、`/persist` 迁移与 100 GiB/100k 验收。
- F2 一致性里程碑 1（2026-12-24）：rename 支持 `NOREPLACE`（目标存在 `SF_BUSY`）、拒绝 `EXCHANGE`；`unlink`/`rmdir`/覆盖目标先摘目录项再释放 inode 与块，截断收缩先发布新尺寸再回收块，崩溃只留下 fsck 可回收的孤立对象；`fsync` 解析路径后 flush。`test_ext2` 377 项（含写后 `e2fsck -fn`），`test_namespace_ext2`/`test_namespace_fat32`/`test_namespace_mutations`/`test_vfs`/`test_storage` 回归通过。剩余：真正原子 rename（日志/两阶段提交）、时间戳、`/persist` 迁移与 100 GiB/100k 验收。
- F2 时间戳里程碑（2026-12-24）：`SfFsDev.now` 墙钟（`sf-fs` 接 `SYS_CLOCK_GET`）与 `SfFsAttr.atime/mtime/ctime`；ext2 在创建、写入、截断、setattr、relatime 读取时更新 inode 时间，FAT32 保持 0。`test_ext2` 388 项，`debugfs stat` 与 `e2fsck -fn` 验证落盘。剩余：命名空间/ABI 暴露时间戳与时区。
- F2 硬链接里程碑（2026-12-24）：新增 `SfFsOps.link` 与 `sf_fs_link`；ext2 支持硬链接计数，`unlink`/rename 覆盖按 `i_links_count` 只减计数，最后一个名字消失才回收；目录/已存在目标/只读拒绝，`caps` 增加 `SF_FS_CAP_HARDLINK`。`test_ext2` 420 项并通过 `e2fsck -fn`。剩余：符号链接与原子 rename。
- F2 稀疏与大文件里程碑（2026-12-24）：声明 `SF_FS_CAP_SPARSE`，空洞补零、5 GiB 偏移落三级间接块，超过 2 GiB 按需置 `ro_compat.LARGE_FILE`；删除与清空改走指针树，稀疏文件 `truncate(0)`/`unlink` 不做逐块扫描。`test_ext2` 453 项并通过 `e2fsck -fn`。剩余：超大稀疏文件的部分截断、100 GiB/100k 验收。
- F2 坏镜像加固里程碑（2026-12-24）：新增 `test_ext2_robust`（120 组固定种子变异、2 秒看门狗、错误码白名单，ASan/UBSan 通过）；驱动拒绝目录尺寸超过整卷的 inode。剩余：写路径掉电注入、更大 fuzz 语料。
- F2 掉电注入里程碑（2026-12-24）：新增 `test_ext2_power`，记录每条扇区写并回放 60 个前缀，`e2fsck -fy` 修复 + `-fn` 复查 + 只读遍历目录树，任何前缀都可修复到干净状态（57 个脏前缀）。验证崩溃顺序有效。剩余：日志/两阶段提交、真实设备断电时序。
- F2 符号链接里程碑（2026-12-24）：`SfFsOps.symlink/readlink` 与 `sf_fs_symlink/sf_fs_readlink`；ext2 fast/slow 落盘、绝对/相对目标与 `..`、8 层上限、nofollow 的 unlink/rmdir/rename/link，`caps` 增加 `SF_FS_CAP_SYMLINK`。`test_ext2` 498 项并通过 `e2fsck -fn`。剩余：命名空间/ABI 暴露、原子 rename。
- F2 属性查询里程碑（2026-12-24）：`namespace_runtime` 新增进程内 `sf_nsv_slot_attr`，转调驱动 `getattr` 暴露 mode/uid/gid/links 与 atime/mtime/ctime，线上 `SfFileStat` ABI 不变；`test_namespace_ext2` 增至 57 项并用可控墙钟校验创建/chmod/写入/rename 后的属性。剩余：应用侧 stat 时间戳暴露、时区。
- F2 目录索引里程碑（2026-12-24）：ext2 读取 htree，`dx_entry` 二分选桶只扫命中叶块，支持 legacy/half_md4 与两层索引，异常回退线性；目录写入清除索引标志退回线性。`mkext2.py` 置 `DIR_INDEX`/`s_def_hash_version=1` 并新增 `--fanout`；新增 `test_ext2_htree` 5041 项（读计数 <100、写后 `e2fsck -fn` 干净）。剩余：索引增量维护。
- F2 部分截断里程碑（2026-12-24）：稀疏文件部分截断改按指针树裁剪，整棵在边界后的子树释放、之前跳过，仅跨边界子树递归，释放块数回写 `i_blocks`；`test_ext2` 519 项（10d 四级间接混合、读计数 <200、删除回到基线、写后 `e2fsck -fn`）。剩余：100 GiB/100k 验收。
- F2 GPT 布局选择里程碑（2026-12-24）：`sf_layout_select` 抽成宿主可测单元（legacy 双 FAT32 / GPT 双分区 + ext2 持久卷标记 / 单分区回退 / 损坏报错），`sf-fs` 改用该单元；`mkdisk.py` 支持 ext2 分区；新增 `test_fs_layout` 39 项（双分区挂载、写入重挂载、分区 `e2fsck -fn`）。剩余：`sf-persist` 数据层迁到 ext2 与构建镜像切换。

### 5.8 R8（P2）失败语义目录与 QEMU 确定性

- 问题：架构不变量 4 要求每个接口有上限、超时、错误码与回收路径，但没有可审计的清单；QEMU 场景多且依赖 TCG 时序，flake 会侵蚀门禁可信度。
- 动作：从 `include/sf.h`、包清单与 `tests/manifest.json` 生成失败语义表（接口 → 上限 → 错误码 → 回收 → 测试），新增接口缺项即失败；QEMU 增加确定性模式（固定种子、单 vCPU、固定时钟基准），flake 进入带负责人与到期日的隔离清单，超期未修自动回到门禁。
- 验收：新增 `SYS_*`/`OP_*` 无法绕过该表；连续 30 天的 flake 率与隔离项可查。E1。
- 现状（2026-12-13）：目录门禁与 30 天账本均已落地。`tools/failure_semantics.py` 枚举
  `include/sf.h` 与 `include/namespace_protocol.h` 的全部 192 个 `SYS_*`/`OP_*`，
  要求 `tests/failure-semantics.json` 为每个接口登记上限、错误码、回收路径与
  测试，并核对 `tools/package/sfpack.py` 的包清单导入/导出上限；缺项、重复、
  未知符号、未定义错误码/常量/测试或包上限漂移均失败。生成表进入
  [实现边界与 ABI](../architecture/IMPLEMENTATION.md)，`fox lint failure`
  与 Linux CI 使用同一入口，`doc_lint --check-generated` 同时校验表的新鲜度。
  QEMU 增加 `--deterministic`（单 vCPU、`-icount`、固定时钟基准与种子）；
  `tests/flake-quarantine.json` 记录负责人与到期日，未到期用例跳过并留证，
  到期自动回到门禁，`tools/flake.py --check/--report` 输出隔离项与当前 flake 率。
  每次聚合运行把 `date/total_cases/quarantined/flake_rate/quarantined_cases/active/overdue`
  追加到 `build/flake-history.jsonl`，`tools/flake.py --history 30` 给出窗口内的
  运行次数、缺失日期、峰值/均值/最新 flake 率与隔离项状态；Linux CI 上传该账本，
  连续 30 天的 flake 率与隔离项因此可查。
- 收尾（2026-12-13）：CI 的四个 QEMU 组改为 `--deterministic` 运行，nightly 保留
  一次非确定性完整套件作时序对照；证据聚合后执行
  `tools/flake.py --history 30 --fail-on-overdue`，超期隔离项直接阻断门禁，
  `fox lint flake` 为同一入口。至此 R8 关闭。

### 5.9 执行顺序与明确不做

新增后的顺序：R2（硬件实验室）与 R1（工作负载骨架）并行启动；R3、R5、R7、R8 的决策门与宿主原型已完成；R4、R6 在 U2/U3 开始前完成决策或探针。

明确不做：不为凑演示再加纵向切片；不在 v1.0 前做 GPU、Wi-Fi、音频、ARM/RISC-V；不把终端、编辑器、安装器写进 `sf-init` 或内核；不在没有参考真机证据时宣称 E3。

## 6. 历史基线（M0–M7）

M0–M7 是早期纵向切片，用于组织实现，不代表产品完成度。详细证据见 [PROGRESS](PROGRESS.md)。

| 阶段 | 已提供的基础 |
| --- | --- |
| M0 | 容器、CBOR、签名、IPC/BootArgs、打包检查、ABI 快照 |
| M1 | ring 3 隔离、抢占、SMP、线程、能力 IPC、配额 |
| M2 | 依赖代次、租约、受控重启、生命周期 RPC |
| M3 | 命名空间、RAMFS、管道、openat、只读委派、截断 |
| M4 | native 装载、运行时租约、argv/环境、SDK、单一认证运行时库 |
| M5 | virtio-blk、AHCI/NVMe、可插拔 FAT32、独立 `sf-fs` |
| M6 | 显式写权、双银行事务、A/B、健康确认、VT-d DMA 隔离 |
| M7 | virtio-net、DHCP、IPv4/ICMP/UDP/TCP、账户会话、图形切片 |

历史轮次的逐项交付与验证记录统一保存在 [PROGRESS](PROGRESS.md)，本文件不再追加按日期堆叠的进展日志。
