# 当前状态与上限差距

更新日期：2026-12-13

## 0. 一句话状态

SpiritFoxOS 已是可启动、可运行模块与签名应用的 x86_64 UEFI 微内核原型；下一阶段的目标不是增加演示切片，而是**抬高容量、存储、硬件、性能与可靠性上限**。

当前阶段：GOALS 的 **G0 / 路线图 U0（收敛与度量）**。系统定位与分层见 [系统分层与运行模型](../architecture/OVERVIEW.md)。

## 1. 现在能做什么

| 层 | 已具备 |
| --- | --- |
| Core 0 | UEFI 启动、ring 3 隔离、抢占、SMP（最多 8 核，QEMU 2 核验证）、线程、能力 IPC、32 句柄/任务、64 端点、4096 B 消息、设备/VT-d 授权、W^X/NX、SMEP/SMAP |
| 引导与管理 | `BOOTX64.EFI` 校验并装载内嵌内核与启动包；`sf-init` 负责引导、模块生命周期、依赖代次、账户会话与外壳 |
| 文件与存储 | `sf-fs` 独立模块；可插拔文件系统驱动（FAT32 为第一个驱动）；`/disk` 与 `/persist` 各为 64 MiB FAT32 卷；支持 `mkfs`、嵌套目录、ASCII LFN、文件读写/创建/截断/重命名；`runw` 显式授予可写目录（`namespace.write`）；virtio-blk、AHCI、NVMe（512–4096 B 逻辑扇区） |
| 持久化 | `sf-persist` 固定文件存储（FAT32 卷 + `SFSTOR01` 清单）、A/B 更新、健康确认、失败回退、版本下限、密钥撤销 |
| 应用 | 签名 `.sfk`、native 静态/relative-v1、argv/显式环境、单一认证运行时库 `sf-libsf.sfmod`、19 项 POSIX 子集、文件 RPC SDK（含 `sf_file_create`）；工作负载骨架 `sf-edit.sfk`、`sf-files.sfk`；终端入口暂用串口 shell |
| 网络 | ring 3 legacy virtio-net、DHCP、ARP/IPv4/ICMP、一次性 UDP/TCP、8 个连接对象、`/net` 投影 |
| 图形与输入 | `sf-wm` 合成器直写 framebuffer、滚动平铺、PS/2 与 ring 3 `sf-usb`（xHCI HID）、串口/VNC 回退 |
| 时间与电源 | UEFI `GetTime` 墙钟基线；`sf-time` 经受限端口授权直接读 CMOS（UIP/双读、BCD/12 小时/世纪/闰年/时区）；monotonic/boottime/realtime 三域；ACPI reset→0xCF9→i8042→三重故障回退重启 |
| Linux 兼容（可选） | ring 3 翻译器；动态 musl hello + libc + libm 可运行；不进入内核 ABI，不属于 v1.0 验收矩阵 |
| 构建与验证 | 宿主 + QEMU 回归、ABI 快照、Linux/Windows CI；QEMU 默认对齐当代 x86_64（q35/UEFI、`-cpu max`、`-smp 2`） |

## 2. 当前上限与下一档目标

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


| 上限 | 当前 | 下一档目标 |
| --- | --- | --- |
| CPU | 最多 8 核，QEMU 2 核 | ≥ 4 核真机稳定，x2APIC 与中断亲和 |
| 任务/线程 | 256 任务槽 / 1024 线程槽；进程预算按启动页框数（`frames/128`，夹在 8..256） | ≥ 256 进程 / ≥ 1024 线程，按预算配置 |
| 物理内存 | 启动期从 EFI 内存图发现可用页框（256 MiB 机型约 193 MiB，4 GiB 来宾 4022 MiB）；低 1 GiB 身份映射，1–8 GiB 经内核共享窗口映射 | 扩大覆盖范围并实现按需分配与回收 |
| 能力/IPC | 32 句柄/任务、64 端点、4096 B 正文 | 按任务预算配置；大消息走共享内存 |
| 存储容量 | 单卷 64 MiB；持久化卷 5 × 16 KiB 固定文件 | ≥ 100 GiB 卷、≥ 100k 文件、原子多文件提交 |
| 存储可靠性 | 随机掉电采样、fsck、只读降级 | 1000 次掉电注入、E4 证据 |
| 网络 | 8 连接、240 B 载荷、legacy virtio-net | ≥ 64 连接、IPv6/DNS、≥ 500 Mbps、现代网卡 |
| 图形 | 单一合成器直写 framebuffer | 客户端 surface 协议、多窗口、文本输入 |
| 应用生态 | 8 MiB 映像、单一运行时库 | ABI 1.0、SDK、包仓库、第三方分发 |
| 性能 | `tools/limits.py` 可重复基线（宿主 IPC/存储 + QEMU 启动） | 启动 ≤ 10 s / 图形 ≤ 20 s；回退 > 10% 阻断 |
| 可靠性 | QEMU 故障注入 | 72h soak、真机升级回滚、内核转储 |

### 2.1 本机实测基线（2026-11-29）

`python3 tools/limits.py`（或 `fox limits`）一次生成声明上限、宿主基准与 QEMU 启动耗时，
原始结果写入 `build/limits-baseline.json`，串口输出写入 `build/qemu-baseline.log`。
数字随宿主与 QEMU 配置变化，仅用于同机回归对比，不作跨机承诺。

| 指标 | 实测 | 证据等级 |
| --- | --- | --- |
| IPC 往返延迟（4096 B 正文） | 392.0 ns/round | E1（宿主 CPU） |
| guest 内 IPC 往返（含系统调用、调度与跨 vCPU 唤醒） | 373.3 µs/round | E2（256 MiB / q35 / 2 核 TCG） |
| guest UDP 回显（128 次、单请求、248 B） | 1.59 Mbit/s 接收有效载荷，平均往返 1.25 ms | E2（128 MiB / q35 / 2 核 TCG、slirp） |
| 图形工作区切换（32 次整屏重绘） | 4.84 次/s，点击至重绘 p50 39.44 ms、p95 46.46 ms | E2（1280 × 800、256 MiB / q35 / 2 核 TCG） |
| FAT32 驱动基准 | 迁移后尚未重新建立；旧的 SFRWFS1/SFRWFS2 基准已随格式删除 | 待测 |
| 宿主 UDP 帧构造（200 B 载荷） | 1.52 M frames/s（291 MiB/s 载荷） | E1 |
| 宿主 UDP 帧解析 | 1.54 M frames/s（294 MiB/s 载荷） | E1 |
| 宿主 UDP 校验和 | 1045.0 MiB/s | E1 |
| guest UDP 发送（virtio-net + slirp，2000 × 200 B） | 5671 datagram/s、1.1 MiB/s、丢失 0 | E2（256 MiB / q35 / 2 核 TCG） |
| guest UDP 接收（hostfwd，2000 × 200 B） | 2000/2000、315 KiB/s、丢失 0 | E2（256 MiB / q35 / 2 核 TCG） |
| guest 软件合成帧率（sf-wm 整屏重绘） | 165.5 fps（200 tick 窗口） | E2（256 MiB / q35 / 2 核 TCG） |
| QEMU 加电到系统就绪（产品构建） | 5.49 s | E2（256 MiB / q35 / 2 核 TCG） |
| QEMU 启动到 shell 提示符 | 5.49 s | E2 |
| QEMU 启动到 `SELFTEST OK`（shell 命令） | 5.55 s | E2 |
| 容量上限快照（256 MiB QEMU） | 页框 49442（193 MiB）、进程预算 256、线程 1024、端点 64 | E2 |
| 容量压测（4 KiB 阻塞映像） | 250 个进程后返回 `SF_NO_SPACE`，回收至基线 547 页 | E2 |

产品构建（`fox build`）不编译启动自检，`fox test` 以测试构建打开
`SF_BOOT_SELFTEST=1` 运行同一批自检，因此启动数字不含测试开销，测试覆盖不丢失。
启动数字对当前 `build/` 镜像生效：先 `fox build` 再 `fox limits` 得到产品口径。
4 KiB 小块顺序写从 18.7 MiB/s 提升到 71.9 MiB/s，代价是崩溃最多丢失最近
128 块未提交写入（元数据操作与 `fsync` 仍立即提交）。

`python3 tools/limits.py --network` 同时记录 UDP 回显，宿主仅在回环地址响应，
guest 校验所有应答并按 10 ms tick 计时。结果包含一次一包往返的开销，TCP 流式吞吐仍待测量。
`python3 tools/limits.py --graphics` 记录工作区切换速度，以及从 QMP 点击到收到校验和的
时间。工作区号和 framebuffer 校验和都须对应这次重绘。显示器扫描刷新率需要独立实测。
guest 内延迟在 shell 执行 `bench` 测得（`tools/limits.py` 自动执行），与 E1 数字不可直接比较。
宿主 IPC 和内存卷基准使用高分辨率单调时钟，报告只接受有限数值。
启动阶段和 IPC、容量采样阶段各有超时，失败时保留 `build/qemu-baseline.log` 供排查。

网络与图形基准分别由 `tests/qemu/qemu_net_bench.py`、`tests/qemu/qemu_gfx_bench.py`
独立启动 QEMU 测量，笔记中的数字为 2026-11-29 本机结果；网络包含单向 UDP 发送与接收，
图形为无显示 std VGA 下的软件合成口径，均不含物理网卡、GPU 或垂直同步。

原生服务容量测试在 legacy/modern QEMU 中读取启动期进程预算，再记录额外同时存活的探针数。
创建进程达到容量边界时返回 `SF_NO_SPACE`。探针退出后核对 Root 能力计数和原生运行时重启。
每种配置的实测预算与余量写入 `build/native-capacity-results.json`。

### 2.2 足迹基线（R3）

内核与模块足迹由 `python3 tools/limits.py --footprint-only` 直接从 `build/kernel.elf` 和
`build/sf-*.sfmod` 测量，`python3 tools/limits_compare.py --footprint-only` 执行门禁：
内核各段、模块代码段与常驻页相对 `tests/footprint-baseline.json` 增长超过 5% 即失败，
`sf-init` 映像不得超过清单声明的 2 MiB。新增或消失的模块必须显式更新基线。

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

## 3. 距离下一档上限的主要缺口

按 [路线图](../project/ROADMAP.md) 的 U0–U2，当前最优先的缺口是：

1. **上限度量**：`tools/limits.py` 已统一测量声明上限、宿主 IPC/存储/网络帧路径、guest 内 IPC 往返、UDP 吞吐与回显、图形帧率、工作区重绘与 QEMU 启动耗时。待补 TCP 流式吞吐、显示器刷新率和参考真机基线（E3）。
2. **容量预算化**：任务/线程/端点槽已预算化并纳入启动期页框发现（`SYS_CAPACITY_INFO` 可查），进程预算随页框数伸缩；剩余缺口是超出 8 GiB 的内核共享映射、单进程 16 MiB 页配额与 x2APIC/CPU 亲和评估。
3. **可写数据主存储**：已删除自研 SFRFS1/SFRFS2/SFRWFS1/SFRWFS2/SFTXN，改用可插拔驱动框架与 FAT32；`/disk` 与 `/persist` 为独立 64 MiB 卷，支持 mkfs、嵌套目录与文件操作。VFS v2 已把框架上限写进类型（4096 B 路径、255 B 名称、64 位偏移与目录游标、64 个驱动、8 个挂载点、`state_size` 状态池、能力位、`statfs/getattr/setattr/fsync`、带标志的 rename）并新增挂载表骨架（最长前缀、跨挂载 `SF_EXDEV`），命名空间节点上限 128→256、路径 96→256；F1 已落地只读 GPT 解析、`SfFsDev{base,sectors}` 分区视图与 `mkdisk.py`，`sf-fs` 优先按 GPT 第一个 FAT32 分区挂载 `/disk`，运行写（4 KiB/8 扇区）与写合并缓冲也已生效；F2 的 ext2 驱动已支持只读与可写子集（创建/删除/rename/写入/截断/属性），并注册进同一注册表参与自动探测。剩余缺口是命名空间 4096 路径与动态节点表、1 MiB 级共享缓冲与 DMA 环形队列、原子 rename 与事务提交、时间戳、`/persist` 的 GPT 分区切换与 100 GiB 级真机验证。
4. **安装与恢复**：尚无真机安装器、分区/引导项管理与救援模式。
5. **真机矩阵**：真机启动、NVMe/AHCI、xHCI、IOMMU 与电源管理仍以 QEMU 证据为主（E2），未达到 E3/E4。

## 4. 最近交付

- **2026-12-24**：多文件系统框架 F2 GPT 布局选择里程碑。`fs_layout.h`/`fs_layout_select.c` 新增可宿主测试的 `sf_layout_select`：无 GPT 走 legacy 双 FAT32，GPT 首个基本数据分区为系统卷、第二个为 ext2 持久卷，单分区回退、损坏 GPT 报错；`sf-fs` 的 `select_volume` 改用它。`mkdisk.py` 支持 ext2 分区（`ext2:<大小>`，内容走 `mkext2.create`）。新增 `test_fs_layout` 39 项（GPT fat32+ext2 双分区分别挂载、写入重挂载、抽分区 `e2fsck -fn`、单分区/损坏/legacy）。`sf-persist` 数据层仍为固定偏移 FAT32，迁移到 ext2 留待后续。剩余：持久化数据层迁移、构建镜像切到 GPT 双分区。
- **2026-12-24**：多文件系统框架 F2 部分截断里程碑（ext2）。稀疏文件部分截断改为按指针树裁剪：整棵在保留边界之后释放、之前跳过，只有跨边界子树递归，释放块数统一回写 `i_blocks`，5 GiB 稀疏文件截到中间不再按 130 万块索引扫描。`test_ext2` 增至 519 项（10d：四级间接混合布局、空闲计数 +5 块、设备读计数 <200、删除后回到基线、写后 `e2fsck -fn`），`test_ext2_power` 1808（59 脏前缀）、`test_ext2_robust` 1255、`test_vfs` 137、`test_gpt` 67、`test_ext2_htree` 5041、`test_namespace_ext2` 57 保持通过。剩余：100 GiB/100k 验收、真实设备大文件时序。
- **2026-12-24**：多文件系统框架 F2 目录索引里程碑（ext2）。读取 htree：`DIR_INDEX` 特性 + `EXT2_INDEX_FL` 目录按 `dx_entry` 二分选桶只扫命中叶块，支持 legacy/half_md4 哈希、两层索引，未命中或异常回退线性；目录写入清除索引标志退回线性布局，`link/symlink` 补写父 inode。`mkext2.py` 置 `DIR_INDEX`、`s_def_hash_version=1` 并新增 `--fanout`；新增宿主 `test_ext2_htree` 5041 项（5000 文件、`e2fsck -D` 建索引、读计数 <100、写后 `e2fsck -fn` 干净、重挂载线性仍正确），`test_ext2` 498 保持通过。剩余：索引增量维护、索引目录写入保留索引。
- **2026-12-24**：多文件系统框架 F2 属性查询里程碑。`namespace_runtime` 新增进程内 `sf_nsv_slot_attr`，按槽位路径转调 `sf_fs_getattr`，暴露 mode/uid/gid/links 与 atime/mtime/ctime，线上 32 字节 `SfFileStat` ABI 不变。`test_namespace_ext2` 增至 57 项，用可控墙钟在创建、chmod/chown、写入、rename 后校验时间与属性，并验证无效槽位；`test_namespace_fat32` 36、`test_ext2` 498 保持通过。剩余：应用侧 stat 时间戳暴露（需协议扩展）、时区。
- **2026-12-24**：多文件系统框架 F2 符号链接里程碑（ext2）。`SfFsOps` 新增 `symlink`/`readlink` 与 `sf_fs_symlink`/`sf_fs_readlink`，ext2 按 fast/slow 约定落盘（≤60 字节内联 `i_block`，更长写数据块），路径解析支持绝对/相对目标与 `..`、最多 8 层，成环返回 `SF_INVALID`；`unlink`/`rmdir`/`rename`/`link` 走 nofollow。`caps` 增加 `SF_FS_CAP_SYMLINK`。`test_ext2` 增至 498 项（含悬空、环、readlink 截断、重挂载与 `e2fsck -fn`），`test_vfs` 137、`test_gpt` 67、`test_ext2_robust` 120 例、`test_ext2_power` 1824、`test_namespace_ext2` 47 保持通过。剩余：命名空间/ABI 暴露、原子 rename。
- **2026-12-24**：多文件系统框架 F2 掉电注入里程碑（ext2）。新增宿主 `test_ext2_power`：设备写回调记录每条扇区写，跑创建/写入/硬链接/rename/截断/删除负载（3429 次写），回放 60 个写日志前缀模拟掉电；每个前缀经 `e2fsck -fy` 修复、`e2fsck -fn` 复查干净后只读挂载并遍历目录树（57 个前缀确为脏状态）。结果验证崩溃顺序把损坏限制在 fsck 可回收范围内，无不可修复或悬空目录引用。`test_ext2` 453、`test_ext2_robust` 120 例、`test_vfs` 137、`test_namespace_ext2` 47、`test_namespace_fat32` 36、`test_storage` 83 保持通过。剩余：日志/两阶段提交的原子 rename、真实块设备断电时序。
- **2026-12-24**：多文件系统框架 F2 坏镜像加固里程碑（ext2）。新增宿主 `test_ext2_robust`：固定种子对合法镜像做 120 组确定性字节变异（超级块/块组描述符/inode/目录/数据区），每组执行挂载、statfs、目录枚举、属性、读取与写入，2 秒看门狗防挂死并要求错误码落在文档集合内；测试在 ASan/UBSan 下通过。驱动拒绝“目录尺寸大于整卷”的 inode，避免坏尺寸拖成海量块扫描。`test_ext2` 453、`test_vfs` 137、`test_namespace_ext2` 47、`test_namespace_fat32` 36、`test_storage` 83 保持通过。剩余：写路径掉电注入、更大 fuzz 语料。
- **2026-12-24**：多文件系统框架 F2 稀疏与大文件里程碑（ext2）。声明 `SF_FS_CAP_SPARSE`：空洞读取补零，5 GiB 偏移写入落三级间接块；超过 2 GiB 时按需置 `s_feature_ro_compat` 的 `LARGE_FILE`（`mkext2.py` 也置位）。删除与整文件清空改走指针树遍历，稀疏文件 `truncate(…,0)`/`unlink` 不再按大小逐块扫描。`test_ext2` 增至 453 项（含稀疏 inode 的 `e2fsck -fn`），`test_vfs` 137、`test_namespace_ext2` 47、`test_namespace_fat32` 36、`test_storage` 83 保持通过。剩余：超大稀疏文件的部分截断仍是 O(size/块)、100 GiB/100k 验收。
- **2026-12-24**：多文件系统框架 F2 硬链接里程碑（ext2）。`SfFsOps` 新增 `link` 与 `sf_fs_link`，ext2 支持同目录/跨目录硬链接并对 `i_links_count` 计数：`unlink` 与 rename 覆盖在计数大于 1 时只减计数、保留数据，最后一个名字消失才回收；目录、已存在目标与只读挂载分别拒绝，`caps` 增加 `SF_FS_CAP_HARDLINK`。`test_ext2` 增至 420 项并继续通过写后 `e2fsck -fn`，`test_vfs` 137、`test_namespace_ext2` 47、`test_namespace_fat32` 36 保持通过。剩余：符号链接、原子 rename、时间戳的命名空间暴露。
- **2026-12-24**：多文件系统框架 F2 时间戳里程碑（ext2）。`SfFsDev` 新增可选墙钟 `now` 与 `sf_fs_dev_now()`，`sf-fs` 用 `SYS_CLOCK_GET` 接入时钟服务；`SfFsAttr` 以 `atime/mtime/ctime` 取代 `reserved`。ext2 解析并回写 inode 时间：创建置三者、写入与截断更新 mtime/ctime、`setattr` 更新 ctime、读取按 relatime 刷新 atime；FAT32 保持 0。`test_ext2` 增至 388 项，`debugfs stat` 与写后 `e2fsck -fn` 均确认时间落盘，`test_vfs` 137、`test_namespace_ext2` 47 保持通过。剩余：命名空间/ABI 暴露时间戳、时区处理。
- **2026-12-24**：多文件系统框架 F2 一致性里程碑 1（ext2）。rename 支持 `SF_FS_RENAME_NOREPLACE`（目标存在返回 `SF_BUSY`），`EXCHANGE` 仍拒绝；`unlink`/`rmdir`/覆盖目标改为先摘目录项再释放 inode 与块，截断收缩先发布新尺寸再回收数据块与空间接块，崩溃时最多留下 fsck 可回收的孤立对象而不是悬空引用。`fsync` 保持路径解析后 flush 设备。`test_ext2` 增至 377 项（NOREPLACE/EXCHANGE、fsync、删除与截断顺序）并通过写后 `e2fsck -fn`；`test_namespace_ext2` 47、`test_namespace_fat32` 36、`test_namespace_mutations` 331、`test_vfs` 137、`test_storage` 83 保持通过。剩余：真正原子 rename（需日志/两阶段提交）、时间戳、`/persist` 迁移与 100 GiB/100k 验收。
- **2026-12-24**：多文件系统框架 F2 元数据传播里程碑。`SfNsDirBackend` 增加 `assign` 钩子，`sf_ns_assign` 对卷节点先落盘再更新命名空间节点表；`namespace_runtime` 的 `volume_assign` 把 chmod/chown 转成 `sf_fs_setattr`（只读挂载返回 `SF_READ_ONLY`），FAT32 无 `SF_FS_CAP_POSIX_MODE` 时仍只改 sidecar。ext2 `setattr` 改为全字段覆盖，chmod 0000 与 chown 到 0 都能生效。`test_namespace_ext2` 增至 47 项（chmod/chown 落盘与只读拒绝）、`test_ext2` 370 项；`test_namespace_mutations` 331、`test_namespace_fat32` 36、`test_vfs` 137、`test_storage` 83 保持通过。剩余：原子 rename 与事务提交、时间戳、`/persist` 迁移与 100 GiB/100k 验收。
- **2026-12-23**：多文件系统框架 F2 命名空间里程碑（ext2）。新增宿主 `test_namespace_ext2`（43 项）：ext2 卷经 `namespace_runtime` 完成目录/文件创建、写入读回、rename、非空目录删除拒绝、移入自身子树拒绝、跨目录移动、只读挂载拒绝与重挂载可见性，写入后镜像通过 `e2fsck -fn`。`volume_create` 在驱动声明 `SF_FS_CAP_POSIX_MODE` 时把创建 mode/uid 写入 inode（失败回滚创建），FAT32 行为不变；`test_namespace_fat32` 36、`test_ext2` 368、`test_vfs` 137、`test_storage` 83 保持通过，`tests/manifest.json` 已登记。剩余：chmod/chown 向卷传播、原子 rename 与事务提交、时间戳、`/persist` 迁移与 100 GiB/100k 验收。
- **2026-12-23**：多文件系统框架 F2 可写里程碑（ext2）。`services/ext2.c` 增加 `create/unlink/rmdir/rename`（非原子）、`write/truncate` 与 `setattr(mode,uid,gid)`：块位图/inode 位图直接分配，空闲计数同步块组描述符与超级块，目录项复用槽位并支持追加目录块，截断清零块尾并回收空间接块，删除回收数据块与指针树；新块先清零。`caps` 去掉 `SF_FS_CAP_READ_ONLY`，只读挂载或无写回调时全部写入口仍返回 `SF_READ_ONLY`。`test_ext2` 从 228 项增至 368 项（写入/覆盖/空洞/跨块、截断、目录与 rename、POSIX 属性、只读拒绝、重启持久化），写后镜像经 `e2fsck -fn` 校验；并用 `mke2fs 1.47` 生成的 16 MiB ext2 人工验证创建/写入/目录移动/删除后 fsck 零差异。`test_vfs` 137、`test_gpt` 67、`test_namespace_fat32` 36、`test_storage` 83、`test_block_write` 43 保持通过。剩余：原子 rename 与事务提交、时间戳、`test_namespace_ext2`、`/persist` 迁移与 100 GiB/100k 验收。
- **2026-12-23**：多文件系统框架 F2 只读里程碑（ext2）。新增 `include/ext2.h`/`services/ext2.c`：ext2 rev0/rev1 只读驱动，支持 1/2/4 KiB 块、128/256 字节 inode、单/多块组、直接与一/二/三级间接块、64 位偏移与大小；`probe/mount/statfs/getattr/stat/readdir/read/fsync` 可用，写/截断/创建/删除/rename/setattr 返回 `SF_READ_ONLY`，`caps=POSIX_MODE|READ_ONLY`、`state_size=52`。解析层拒绝 journal、RECOVER、extents、64bit、meta_bg 与未 clean 卷（`SF_BAD_FORMAT`）。新增 `tools/package/mkext2.py`（4 KiB 块、256 字节 inode、`--file`/`--dir` 可重复），驱动注册进内置表并参与 `sf_fs_mount(name=0)` 自动探测；`tools/build.py` 与 `tests/manifest.json` 同步。新增宿主 `test_ext2`（228 项：挂载/statfs/目录/权限、300 KiB 一级间接与 5 MiB 二级间接读取、跨块与 EOF、坏 magic/特性拒绝、写入口只读拒绝），生成镜像经 `e2fsck -fn` 零差异，并用 `mke2fs 1.47` 生成的 16 MiB ext2 人工验证挂载与读取一致；`test_vfs` 137、`test_gpt` 67、`test_namespace_fat32` 36、`test_storage` 83、`test_block_write` 43 保持通过。剩余：可写 ext2（分配器、原子 rename、fsync）、时间戳、`/persist` 迁移、100 GiB/100k 文件验收与 `test_namespace_ext2`。
- **2026-12-23**：多文件系统框架 F1 写路径。新增 `OP_BLOCK_WRITE_RUN=58` 与 `OP_FS_BLOCK_WRITE_RUN=128`，单条消息提交 8 个连续扇区（4 KiB）；`include/virtio.h` 增加 `sf_block_write_run`（容量与写区间双重检查）与 `SfWriteCombine`，`services/block_rpc.h` 纳入运行写回复校验。virtio-blk 新增 `write_run`，`sf-init` 块代理新增 `run_write` 并对不支持运行写的 AHCI/NVMe 退回逐扇区半块写；`sf_storage_sector_write` 由两次半块 IPC 降为一次运行写。`sf-fs` 写路径改用 4 KiB 写合并缓冲，读/flush/挂载/卸载前先刷新。新增宿主 `test_block_write`（43 项），`test_block_reply` 扩展运行写契约与回退（persist 1992、storage 4144 项）；`test_gpt`/`test_vfs`/`test_namespace_fat32`/`test_storage` 保持通过。剩余：1 MiB 级共享缓冲/DMA 环形队列、AHCI/NVMe 原生运行写、每卷缓存与并发锁、`/persist` 切到 GPT 分区（随 F2）。
- **2026-12-19**：多文件系统框架 F1（分区与块设备视图）。新增 `include/gpt.h`/`services/gpt.c`：只读解析 PMBR 与 GPT，校验头部与条目数组 CRC，区分无 GPT（`SF_NOT_FOUND`）、损坏/重叠/越界（`SF_BAD_FORMAT`）与条目超限（`SF_NO_SPACE`），只读设备的分区带 `SF_PART_FLAG_READ_ONLY`。FAT32 的 BPB 解析与扇区 I/O 统一经 `sf_fs_dev_*`，`SfFsDev.base` 承担分区偏移，`sf_fs_dev_partition` 提供卷内视图并在跨区访问时返回 `SF_INVALID`；`sf-fs` 挂载时优先按 GPT 第一个 FAT32 分区建立 `/disk`，legacy 镜像回退固定双卷。新增 `tools/package/mkdisk.py`（PMBR + 主/备 GPT + 多 FAT32 分区）与宿主 `test_gpt`（67 项，含工具生成镜像的解析与挂载）；`test_vfs`/`test_fat32`/`test_namespace_fat32` 保持通过。剩余：1 MiB 级共享缓冲、每卷缓存与并发锁、`/persist` 切到 GPT 分区（随 F2）。
- **2026-12-19**：多文件系统框架 F0（VFS v2）。`include/fs_driver.h` 升级为带 `caps`/`state_size` 的驱动类：4096 B 路径、255 B 名称、64 位偏移与目录游标、64 个已注册驱动、8 个挂载点；`SfFsOps` 增加 `unmount/statfs/getattr/setattr/fsync` 与带 `NOREPLACE/EXCHANGE` 标志的 `rename`；驱动状态改为由 `SfFsPool` 按 `state_size` 分配（卸载归还），FAT32 `state_size=36`。新增 `include/fs_mount.h`/`services/fs_mount.c` 挂载表骨架（最长前缀、跨挂载 `SF_EXDEV`），`SF_NS_NODE_MAX`/`SF_NS_VOL_NODE_MAX` 128→256、`SF_NS_PATH_MAX` 96→256。修复 FAT 目录项跨簇句柄错误（255 B 长名需要 20 个 LFN 项）；新增宿主 `test_vfs`（137 项），`test_fat32` 132 项。宿主回归仅剩既有环境缺口与两处与本次无关的既有失败。
- **2026-12-16**：文件系统迁移完成。删除 `readfs`、`sfrw`、`sfrw2`、`txn` 及全部 SFRFS1/SFRFS2/SFRWFS1/SFRWFS2/SFTXN 代码、测试与规范；新增 `include/fs_driver.h` 通用驱动接口、`services/fs_driver.c` 注册表、`services/fat32.c` FAT32 驱动与 `services/fat_store.c` 固定文件存储。整盘改为 `/disk`、`/persist` 两个 64 MiB FAT32 卷；`fs_main`、`namespace_runtime`、`persistence` 只依赖通用卷接口。构建产物改由 `tools/package/mkfat.py` 生成。
- **2026-12-16**：迁移验证。宿主 `test_fat32` 覆盖格式化、LFN、跨簇读写、截断、重命名、删除与持久化清单；`test_namespace_fat32` 覆盖经命名空间的创建、跨目录移动与重挂载；`tests/integration/test_namespace_ownership.py` 断言驱动与存储状态仍只在对应服务内。Zig/QEMU 未在本机运行，相关场景需 CI 复核。
- **2026-12-13**：R8 收尾。Linux CI 的四个 QEMU 组改为 `--deterministic` 运行，nightly 保留一次非确定性完整套件作时序对照；证据聚合后执行 `tools/flake.py --history 30 --fail-on-overdue`，超期隔离项直接失败，`make flake-history` 为同一入口。
- **2026-12-13**：R1 增量 A（应用侧有界控制台读入）。`/dev/console` 允许 `OPEN_READ`；Fs 通过新增 `OP_NS_CB_CONSOLE_READ=248` 向 Root 拉取至多请求字节，无输入返回 `SF_WOULD_BLOCK`，Root 独占 pid 1 的 `SYS_CONSOLE_READ` 不变；`test_namespace_mutations`、`test_namespace_frontend` 覆盖有无后端两种语义，ABI 追加仅 1 项、失败语义登记 193 项。
- **2026-12-13**：路线图 R1 工作负载骨架落地（U1.5）。新增 `sf-edit.sfk` 与 `sf-files.sfk` 两个 `.sfk` 应用；新增显式 `namespace.write` 清单能力、`runw <可写目录> <应用> [参数]` 委派与文件 RPC `OP_CREATE`（16）→ 命名空间 `OP_NS_CREATEAT`（230），创建权限只来自带 `OPEN_WRITE` 的父目录句柄，普通应用对 `O_CREAT`/`O_TRUNC` 仍返回 `EACCES`。`tests/qemu/qemu_workload_test.py` 进入 qemu `system` 组并纳入聚合报告：登录 → 串口终端入口 → 编辑并保存/追加到 `/disk` → 文件管理器列表 → 运行 `hello.sfk` → TCP 拉取 `ACK:...` → 退出，并断言卷内容变化（E2）。终端模拟器暂以串口 shell 作为入口，应用侧控制台读入与 surface 协议仍是缺口。
- **2026-12-13**：路线图 R8 失败语义目录与 QEMU 确定性收尾。`tools/failure_semantics.py` 从 `include/sf.h`、`include/namespace_protocol.h`、`tools/package/sfpack.py` 与 `tests/manifest.json` 枚举全部 192 个 `SYS_*`/`OP_*`，`tests/failure-semantics.json` 按 23 个服务组登记接口 → 上限 → 错误码 → 回收路径 → 测试，并核对包清单导入/导出上限；新增接口缺项、重复、未知符号、未定义错误码/常量/测试或包上限漂移即失败，生成表写入 [实现边界与 ABI](../architecture/IMPLEMENTATION.md)。QEMU 新增 `--deterministic`（单 vCPU、`-icount`、固定 RTC 基准与种子）；`tests/flake-quarantine.json` 与 `tools/flake.py` 记录负责人/到期日并生成 `build/flake-report.json`；聚合运行把每日 flake 率与隔离项追加到 `build/flake-history.jsonl`，`--history 30` 输出窗口摘要，Linux CI 上传该账本，连续 30 天的 flake 率与隔离项可查（E1）。
- **2026-12-13**：路线图 R3 足迹预算落地。新增 `tools/footprint.py`，直接解析 `build/kernel.elf` 的 PT_LOAD 段与 `build/sf-*.sfmod` 的段描述符，并解码 `sf-init` 清单读取 `resource_limits.memory` 声明；`tools/limits.py --footprint-only` 输出内核 text/rodata/data/BSS、模块代码段与常驻页，`tools/limits_compare.py --footprint-only` 以 `tests/footprint-baseline.json` 执行门禁：内核各段与模块指标增长超过 5%、`sf-init` 映像超过 2 MiB 声明、模块集合变化均失败。`make footprint` 与 Linux CI 的 Footprint gate 使用同一入口（须在产品构建 `make build` 后运行），足迹事实块已进入 ROADMAP/STATUS 第 2 节生成区。当前产品基线：内核 text 208110 B / BSS 30714568 B，`sf-init` 映像 340965 B / 声明 2097152 B，12 个模块（E1）。
- **2026-11-29**：U1 容量预算化：`SF_MAX_TASKS=256`、`SF_MAX_THREADS=1024`、`SF_ENDPOINT_SLOTS=64`，新增 `SYS_CAPACITY_INFO=46` 与 `SfCapacityInfo`；内核页池由固定 4096 页改为启动期按 EFI 内存图发现（可回收 BootServicesCode/Data 与 Conventional，裁剪到 `[1 MiB,1 GiB)` 并避开内核镜像），进程预算按 `frames/128` 夹在 8..256；新增 `capacity` 查询与 `capacity-stress` 压测命令（用 futex 阻塞映像铺满进程槽，避免自旋导致的 O(N²)）。QEMU 256 MiB 实测 49442 帧 ≈193 MiB、250 进程后 `SF_NO_SPACE`、回收无泄漏（E2）。
- **2026-11-29**：U0 网络与图形基线补齐：新增 `OP_NET_BENCH=70`（无应答 UDP 批量发送）、`OP_NET_RXBENCH=71`（hostfwd 接收计数）与 `OP_WM_BENCH=115`（2 s 有界整屏重绘），shell 增加 `netbench`、`netrxbench` 与 `gfxbench`；新增宿主 `bench_net`、`qemu_net_bench.py`（宿主 UDP sink 统计到达）与 `qemu_gfx_bench.py`，`make limits` 自动汇总。实测 guest UDP 发送 5671 datagram/s（1.1 MiB/s，0 丢失）、接收 315 KiB/s（0 丢失）、软件合成 165.5 fps（E2）。
- **2026-11-28**：SFRWFS1 目录操作端到端（Phase 2）：`/disk` 支持 `mkdir/rmdir/mv` 与目录内建文件，namespace 钩子先落盘再改树；追加 `OP_NS_RENAME=229`，ABI 683 项；新增宿主 `test_namespace_rw`（40 项断言）并扩展 `qemu_sfrwfs_test.py` 跨四次启动验证。
- **2026-11-28**：新增 shell `bench` 与 guest 内 IPC 往返基准，`make limits` 在 `SELFTEST OK` 后自动执行并记录（QEMU/TCG 373.3 µs/round，E2）。
- **2026-11-28**：启动路径收敛：启动自检改为测试构建专属（`SF_BOOT_SELFTEST`，`make test` 打开），splash 等待 2 s→0.1 s；产品构建加电到系统就绪 17.49 s→5.49 s。
- **2026-11-28**：SFRWFS1 增加 128 块有界写回窗口，4 KiB 顺序写 18.7→71.9 MiB/s，写后 `fsync` 0.2 ms；崩溃最多丢失最近 128 块未提交写入。
- **2026-11-28**：新增 `tools/limits.py` 与 `make limits`，统一输出声明上限、宿主 IPC/SFRWFS1 基准与 QEMU 启动耗时。
- **2026-11-28**：SFRWFS1 接入 `sf-fs`（Phase 1）；`/disk` 可格式化、读写已有文件；新增 `OP_FS_BLOCK_WRITE/FLUSH/FORMAT`（117/118/119），ABI 682 项；宿主 `test_fs_rw` 与 QEMU `qemu_sfrwfs_test.py` 通过。
- **2026-11-28**：SFRWFS1 v1.1 加固，修复 fsck 目录块越界、提交目标集溢出与 size 外指针清理；新增 `sf_rw_link/chmod/chown`；宿主 15809 项检查通过。
- **2026-11-27**：Linux 兼容 S5 完成，动态 musl hello + libc + libm 在 QEMU 运行；SfLoadPlan 段预算调整为 16；宿主 LINUX ELF 检查 5667 项通过。
- **2026-11-28**：测试基础设施重构，统一 QEMU 固件探测与命令构造，默认使用 `-cpu max`、`-smp 2`；新增 [与 Linux 的关系与差异](../architecture/LINUX-RELATIONSHIP.md)。
- 更早的逐轮交付、故障注入与 ABI 变更记录统一归档在 [实施进度](PROGRESS.md)。

## 5. 验证边界

- QEMU 绿色不等于真机结论；真机单次启动不等于长期可靠。
- FAT32 驱动已接入 `/disk` 与 `/persist`，但只验证到 64 MiB 卷；大卷、配额与权限模型尚未实现。
- 持久化卷是固定文件的尽力而为顺序提交，崩溃后不保证保留旧值；不能替代带日志的通用文件系统。
- 磁盘镜像摘要不提供存储认证；包仍需独立通过 Ed25519 信任策略。
- native 运行时只支持单一认证库与有界导入；没有多库动态链接、TLS、惰性绑定或完整 POSIX。
- 设备隔离仅覆盖已测试的 Q35 范围；IOMMU、IRQ 与断电结论以实际证据等级为准。
- Linux 兼容是可选用户态轨道，不改变内核 ABI，也不进入 v1.0 验收矩阵。

## 6. 相关文档

- [系统分层与运行模型](../architecture/OVERVIEW.md)
- [目标纲要](GOALS.md) · [路线图](ROADMAP.md) · [实施进度](PROGRESS.md)
- [实现边界与 ABI](../architecture/IMPLEMENTATION.md)
- [测试记录](../quality/TESTING.md) · [安全审查](../quality/SECURITY.md)
