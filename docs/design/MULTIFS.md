# 多文件系统框架与上限优先实施规划

版本 0.1 · 2026-12-17 · 目标规范（F0 已实现，见下方状态说明）

> 状态（2026-12-25）：F2 ext2 数据卷阶段完成，F0/F1 仍有若干框架上限项未收尾。
> F0 框架已落地：VFS v2 类型、能力位、`state_size` 状态池、64 个驱动、8 个挂载点、
> 挂载表与跨挂载 `SF_EXDEV`，命名空间节点上限 128→256、路径 96→256。F1 已完成
> GPT 解析、`SfFsDev{base,sectors}` 分区视图、`mkdisk.py`/`test_gpt`、`sf-fs` 按
> GPT 第一个 FAT32 分区挂载 `/disk`、`OP_BLOCK_WRITE_RUN`/`OP_FS_BLOCK_WRITE_RUN`
> 与写合并缓冲。F2 已完成：ext2 rev0/rev1 驱动支持 1/2/4 KiB 块、多块组与跨块
> GDT、128/256 字节 inode、直接/一/二/三级间接块、权限/uid/gid/时间戳、硬链接、
> 稀疏与大文件、fsync；rename 采用持久化意图文件的两阶段提交，可写挂载时重放，
> 覆盖替换、跨目录和目录移动；`tools/package/mkext2.py` 支持多块组和稀疏
> 100 GiB 输出；`/persist` 在 GPT 布局上使用 Linux 数据分区的 ext2 卷（legacy
> 双 FAT32 仍可回退），持久化固定文件语义不变；`SfFileStat` 末尾追加
> atime/mtime/ctime，命名空间 stat 经卷 inode 读取。宿主
> `test_ext2`（453）、`test_namespace_ext2`（50）、`test_ext2_atomic`（逐写前缀重放）、
> `test_ext2_large`（100 GiB/100k 文件）、`test_persist_ext2`、`test_gpt` 与
> QEMU `qemu_persist_ext2_test` 通过；写后镜像经 `e2fsck -fn` 校验。
> rename 意图不是完整元数据日志，其余元数据仍依赖崩溃安全顺序与 fsck；F4 的
> journal/fsck/配额仍按原计划推进。剩余框架差距：命名空间 4096 路径与动态节点表、
> 协议分块、1 MiB 级共享缓冲与 DMA 环形队列、每卷缓存与并发锁、符号链接、
> 超大稀疏文件的部分截断优化。真实行为以
> [存储协议](../architecture/STORAGE.md) 为准。

本文回答一个问题：SpiritFoxOS 如何从当前“单一 FAT32 + 固定双卷”演进为接近真实生产环境的多文件系统平台，同时避免每增加一种格式就重写一次命名空间、持久化与 ABI。

结论是采用**上限优先（ceiling-first）**：先把 ABI、数据结构、挂载模型、分区模型和块 I/O 按生产级天花板搭好，再把文件系统格式与策略逐步填进去。本文是设计规范，描述目标行为；当前真实行为以 [存储协议](../architecture/STORAGE.md)、[命名空间](../architecture/NAMESPACE.md) 与 [实现边界](../architecture/IMPLEMENTATION.md) 为准。

## 0. 摘要

- **不是简单再加两种格式**。当前的限制不是“只有 FAT32”，而是上限被写死在协议、结构体和固定数组里：单卷、128 节点、32 位句柄、硬编码 `/disk`、256 字节半扇区写、固定 16 KiB 持久化文件。
- **先搭天花板框架**：VFS v2、64 位对象与偏移、动态挂载表、GPT 分区、1 MiB 级块 I/O、按格式独立的驱动、能力协商与崩溃一致性接口。
- **再逐层填充**：ext2 数据卷、只读系统镜像、journal/fsck、overlay、exFAT，最后做掉电、fuzz、性能和 30 天 soak。
- **上限分档**：ABI 用最宽类型且不再回退；框架上限作为可配置策略；当前产品档位从 100 GiB / 100k 文件起步，逐档提高，不因档位变化修改协议。

## 1. 当前基线与问题

当前实现已经具备可插拔驱动的雏形：`SfFsOps`、`SfFsVolume` 与格式注册表把磁盘格式和上层分开。但这条链路仍然只围绕一个 FAT32 卷设计：

| 现状 | 位置 | 对多文件系统的阻塞 |
| --- | --- | --- |
| 只有 `AUTO` 与 `FAT32` 两种格式号，注册表上限 4 | [fs_driver.h](../../include/fs_driver.h#L12-L13)、[fs_driver.c](../../services/fs_driver.c#L5-L12) | 新格式需要改内置表与编译目标 |
| `sf-fs` 进程只持有一个 `SfFsVolume` | [namespace_runtime.c](../../services/namespace_runtime.c#L6-L16) | 一个服务同一时间只能挂一个卷 |
| 目录钩子硬编码 `/disk` | [namespace_runtime.c](../../services/namespace_runtime.c#L84-L90) | 无法同时发布 `/system`、`/persist`、`/media` |
| `OP_FS_MOUNT` 只挂载 `volume1` | [fs_main.c](../../services/fs_main.c#L82-L88) | 第二个卷由 `sf-persist` 用另一份代码单独挂载 |
| 整盘固定切成两个 64 MiB 卷 | [fs_layout.h](../../include/fs_layout.h#L1-L22) | 没有 GPT/分区层，无法按角色分配容量 |
| 节点/卷内节点上限 128，路径 96、名称 40 | [namespace.h](../../include/namespace.h#L4-L14)、[fs_driver.h](../../include/fs_driver.h#L14-L18) | 100k 文件与长路径无法表达 |
| 持久化是 6 个 16 KiB 固定文件 | [fat_store.h](../../include/fat_store.h#L10-L20) | 没有真实目录、配额与原子多文件提交 |
| 写路径每 512 字节发两次 IPC | [fs_main.c](../../services/fs_main.c#L52-L60) | ext2 元数据写入会被 IPC 放大 |
| `sf-fs` 与 `sf-persist` 各链接一份 FS 代码 | [build.py](../../tools/build.py#L583-L589) | 新格式容易出现两份状态与两套测试 |

这些问题有一个共同点：**当前档位被写进了协议和结构体**。如果继续在现有框架上叠加 ext2、只读镜像和 exFAT，就会把 128 节点、32 位句柄、单挂载等限制复制到每一种格式里，最终不得不做一次更大规模的 ABI 重写。

## 2. 上限优先方法

### 2.1 三层上限

把“上限”拆成三层，避免把“当前实现”误当成“协议上限”：

| 层级 | 含义 | 变更成本 | 示例 |
| --- | --- | --- | --- |
| L0 ABI/协议上限 | 消息、句柄、偏移、对象 ID、路径编码的宽度 | 最高，冻结后只追加 | 64 位字节偏移、64 位对象 ID、4 KiB 路径 |
| L1 框架上限 | 运行时表容量、驱动数、挂载数、缓存与并发 | 中，配置或编译期可调 | 256 个挂载、64 个驱动、256 MiB 缓存 |
| L2 产品档位 | 当前交付的容量与策略 | 低，按版本调整 | v1：100 GiB / 100k 文件；v1.1：1 TiB / 1M 文件 |

**原则：L0 按最宽需求设计，L1 按生产上限设计，L2 只决定本次启用多少。** 当前 FAT32 双 64 MiB 卷保留为 legacy 回归档位，不再作为框架默认值。

### 2.2 十条“不写死”规则

1. 不在 ABI 结构体里使用 32 位文件大小、32 位偏移或 16 位句柄；统一 64 位。
2. 不在协议里写死节点数、打开数、挂载数或驱动数；用计数 + 动态表。
3. 不把 `/disk` 或任何挂载点写进文件系统驱动；驱动只接收卷内路径。
4. 不让每个驱动看到整盘；分区层给每个卷一个 `base + length` 的区域视图。
5. 不在卷对象里内联固定 4 KiB 驱动状态；驱动声明 `state_size`，由挂载器分配。
6. 不用格式号分支代替能力协商；`SfFsOps` 声明 `caps`，上层按能力决定语义。
7. 不把“当前策略”当成“格式限制”；FAT32 的 4 GiB 文件限制是格式事实，VFS 的 64 位偏移是 ABI 事实。
8. 不让一个服务同时承担“挂载路由、格式实现、持久化状态机”；职责按模块拆开。
9. 不允许未写日志的多文件提交被描述为“原子”；没有 fsync/journal/fsck 证据就不宣称生产级一致性。
10. 不为新格式复制一份驱动代码；共享目标或独立 `.sfmod` 只能有一个权威实现。

### 2.3 天花板矩阵

下表中的“框架上限”是设计目标，不是当前已实现值；“v1 目标”是首个生产档位。格式自身限制单独标注，避免 VFS 承诺格式做不到的事。

| 维度 | L0 ABI/协议天花板 | L1 框架上限 | v1 产品目标 | 说明 |
| --- | --- | --- | --- | --- |
| 卷容量 | 64 位字节数 | 16 TiB/卷 | 100 GiB | FAT32 约 2 TiB；ext2 4 KiB 块约 16 TiB；exFAT 更高 |
| 单文件大小 | 64 位字节数 | 16 TiB | ext2 v1 子集按 2 GiB 验收；FAT32 4 GiB−1；exFAT >4 GiB | VFS 不设格式上限；格式子集限制单独声明 |
| 文件数量 | 64 位 inode/对象 ID | 1 亿/卷 | 100k/卷 | 目录索引与哈希查找后续补齐 |
| 路径/名称 | 4095 B + NUL / 255 B UTF-8 | 同左 | 同左 | 受 `SF_MSG_BYTES=4096` 约束，不能超过消息体 |
| 挂载点 | 32 位 mount ID | 256 个同时挂载 | 8 个 | 支持嵌套与按进程视图 |
| 文件系统驱动 | 32 位格式 ID | 64 个已注册 | 4–6 个 | 按需装载，不全部常驻 |
| 打开对象 | 64 位句柄 + 代次 | 每进程 2^20，全局受内存预算 | 每进程 4k | 句柄不复用旧代次 |
| 命名空间节点 | 64 位对象 ID | 动态增长 | 100 万 | 不再使用 128 项静态数组 |
| 块 I/O | 64 位 LBA，4 KiB 逻辑扇区 | 单请求 1 MiB，128 个在途 | 64 KiB | 共享内存/DMA 环形队列 |
| 元数据缓存 | 64 位计数 | 256 MiB/服务 | 16 MiB | 每卷独立 LRU，可配置 |
| 并发 | 64 位请求 ID | 8 核，每服务 64 线程 | SMP 安全 | 每卷读写锁 + 异步完成 |
| 用户/配额 | 32 位 uid/gid | 40 亿账户，目录级配额 | 多用户 + home 配额 | ext2 原生 uid/gid；FAT 用 sidecar |
| 崩溃一致性 | 64 位日志序列 | 1000 次掉电注入 | journal + fsck | 没有证据不升级声明 |
| 快照/回滚 | 64 位快照 ID | 每卷 16 个 | A/B + overlay | 先做系统 A/B，再做数据快照 |

> “1 亿文件/卷”“1 MiB 单请求”是框架需要能表达的宽度，不代表 v1 立即压测到该规模。每个档位必须有自己的测量与验收记录。

## 3. 真实生产环境的目标

“接近生产环境”不是把演示跑通，而是让下面七类要求都有机制和证据：

| 要求 | 机制 | 证据 |
| --- | --- | --- |
| 数据完整性 | 原子 rename、fsync、元数据日志、校验和、fsck | 掉电注入、坏块、镜像篡改、fsck 报告 |
| 可用性 | A/B 系统槽、驱动崩溃重启、只读降级、恢复控制台 | 驱动 kill、挂载失败、回滚演练 |
| 安全性 | 签名只读镜像、只读挂载、能力衰减、路径/符号链接约束、IOMMU | 越权写入、路径逃逸、DMA 越界测试 |
| 多用户 | uid/gid、九位权限、home 隔离、目录配额 | 账户矩阵、配额耗尽、跨用户访问拒绝 |
| 性能 | 块缓存、批量 I/O、异步队列、目录索引 | 顺序/随机吞吐、元数据 ops、挂载时间基线 |
| 可运维 | 挂载表、statfs、错误计数、fsck/scrub 日志、健康状态 | 运行期查询、故障注入报告 |
| 可升级 | 磁盘格式版本、feature flags、迁移工具、回滚 | 旧镜像升级、降级拒绝、数据保留 |

## 4. 目标架构

### 4.1 分层

```text
应用 / 会话
    │ 文件 RPC（64 位句柄、代次、能力）
    ▼
命名空间与挂载路由（sf-fs）
    │ 最长前缀匹配、权限、跨挂载规则
    ▼
文件系统驱动层（FAT32 / ext2 / squashfs / exFAT / overlay）
    │ 每卷独立 state、vol 内路径、能力协商
    ▼
分区层（GPT）
    │ base + length + readonly
    ▼
块 I/O 层（缓存、批量、异步、flush 屏障）
    ▼
块驱动（virtio-blk / AHCI / NVMe，ring-3）
```

约束不变：Core 0 不解析路径、GPT、文件系统或日志；所有格式与策略仍在 ring-3。

### 4.2 VFS v2

`SfFsOps` 从“固定函数表”升级为“带能力与可变状态的文件系统类”：

```c
#define SF_FS_CAP_ATOMIC_RENAME (1u << 0)
#define SF_FS_CAP_POSIX_MODE    (1u << 1)
#define SF_FS_CAP_SYMLINK       (1u << 2)
#define SF_FS_CAP_HARDLINK      (1u << 3)
#define SF_FS_CAP_JOURNAL       (1u << 4)
#define SF_FS_CAP_SPARSE        (1u << 5)
#define SF_FS_CAP_READ_ONLY     (1u << 6)
#define SF_FS_CAP_DIR_INDEX     (1u << 7)

typedef struct {
    const char *name;
    unsigned id;
    unsigned caps;
    size_t state_size;          /* 由挂载器按卷分配，不再内联 4 KiB */
    int (*probe)(SfFsDev *);
    int (*mount)(SfFsVolume *, SfFsDev *, const SfFsMountOptions *);
    int (*unmount)(SfFsVolume *);
    int (*statfs)(SfFsVolume *, SfFsStatFs *);
    int (*getattr)(SfFsVolume *, const char *, SfFsAttr *);
    int (*setattr)(SfFsVolume *, const char *, const SfFsAttr *);
    int (*readdir)(SfFsVolume *, const char *, uint64_t, SfDirent *);
    long (*read)(SfFsVolume *, const char *, uint64_t, void *, size_t);
    long (*write)(SfFsVolume *, const char *, uint64_t, const void *, size_t);
    int (*fsync)(SfFsVolume *, const char *);
    int (*truncate)(SfFsVolume *, const char *, uint64_t);
    int (*create)(SfFsVolume *, const char *, int);
    int (*unlink)(SfFsVolume *, const char *);
    int (*rmdir)(SfFsVolume *, const char *);
    int (*rename)(SfFsVolume *, const char *, const char *, unsigned flags);
    int (*flush)(SfFsVolume *);
} SfFsOps;
```

关键变化：

- 所有偏移、长度、目录游标、inode 号使用 64 位。
- `state_size` 替代 `SfFsVolume.state[4096]`，复杂格式不再被 4 KiB 卡死。
- `caps` 让上层知道“能不能原子 rename、有没有 POSIX 元数据、是否需要 fsync”。
- `statfs/getattr/setattr/fsync/unmount` 成为协议的一部分，而不是格式私有约定。
- `rename` 带 flags，支持 `RENAME_NOREPLACE`、`RENAME_EXCHANGE` 等生产语义。

### 4.3 挂载表与命名空间

```c
typedef struct {
    char point[SF_VFS_PATH_MAX];   /* 4096 */
    uint32_t mount_id;
    uint32_t flags;                /* RO / RW / OVERLAY / NOEXEC */
    SfFsVolume volume;
} SfMount;
```

- `sf-fs` 持有挂载表，路径解析按最长前缀匹配；驱动只看到挂载点内的相对路径。
- 节点对象 ID 使用 64 位；`SfMessage.handle` 本来就是 64 位，不需要改消息布局，但要移除 v1 的 32 位宽度断言。
- `SfMountEntry` 的内部 `external` 扩展到 64 位或改为独立 `object_id` 字段；这是进程内受信任接口，不是应用 ABI。
- 跨挂载 rename 返回 `EXDEV`；overlay 在 VFS 层处理 copy-up 后再调用底层 `rename`。
- 挂载与卸载是原子发布：先验证全部节点、容量、权限与引用，再一次性替换挂载表。

### 4.4 分区与卷视图

- 在 ring-3 增加 GPT 解析（`sf-init` 或独立 `sf-part` 模块），输出 `SfPartition{base, length, readonly, type}`。
- 每个文件系统只拿到自己的区域视图，而不是整盘：

```c
typedef struct {
    SfFsReadSector  read;
    SfFsWriteSector write;
    SfFsFlushDev    flush;
    void *context;
    uint64_t base;       /* 分区起始 LBA */
    uint64_t sectors;    /* 分区长度 */
    uint32_t logical_bytes; /* 512 / 4096 */
} SfFsDev;
```

- `tools/package/mkdisk.py` 生成 GPT + 多分区镜像；现有 `mkfat.py` 保留给 legacy 双卷档位与 FAT32 互操作测试。
- 分区发现失败必须可诊断：无 GPT、未知类型、重叠分区、越界、只读介质分别返回明确错误。

### 4.5 块 I/O 层

当前 `OP_BLOCK_READ_RUN`/`OP_BLOCK_WRITE_RUN` 已与读对齐，但受 4 KiB 消息体限制，
单次仍只搬运 8 个扇区。`sf-fs` 在只读挂载成功后，按先进先出保留 16 个
4 KiB 读窗口，数据区合计 64 KiB。探测、挂载和可写卷仍只用一个窗口。
切换设备、挂载模式变化、写入和成功卸载时清空缓存。读取失败或回复不符合
请求时，既有窗口与调用方缓冲区保持原样。命名空间服务在返回文件字节前
仍向 Root 确认卷可用，命中缓存不能绕过此检查。

可在仓库根目录用宿主 C 编译器运行独立对照。使用 40 MiB 内存盘、实际
FAT32 驱动与同一份 3 MiB 加 137 字节的文件，分别从冷缓存顺序读完文件、
执行 830 次固定种子的混合读。核对每个字节，比较单窗口与多窗口的后端
请求数。此数值只衡量块请求，不等于虚拟机或物理设备上的耗时。

```sh
cc -std=c11 -O2 -DSF_HOST_TEST -Iinclude tests/host/bench_fs_read.c services/fat32.c services/fs_driver.c services/ext2.c -o build/bench_fs_read
./build/bench_fs_read
```

生产级改造：

- ~~增加 `OP_BLOCK_WRITE_RUN`，与读对称~~（已完成：单条消息最多 8 扇区/4 KiB；
  `sf-fs` 写合并缓冲把每扇区两次半块 IPC 压成一次运行请求，virtio-blk 直接实现，
  AHCI/NVMe 由块代理退回半块写）。
- 把运行读写提升到 1 MiB 级：块层使用共享内存/DMA 环形队列，减少每请求一次 IPC
  的复制成本；这是当前剩余的主要块 I/O 差距。
- 每卷独立块缓存：LRU、读预取、写穿透或受控回写；缓存大小可配置。
- 明确屏障语义：`fsync` 必须等待数据与日志落到设备；`flush` 区分“卷刷新”和“设备刷新”。
- 支持 512/4096 逻辑扇区，读写跨扇区时由块层完成读-改-写。

### 4.6 驱动隔离与装载

分两步，避免一次性承担过大风险：

1. **框架期**：驱动仍链接在 `sf-fs` 内，但注册表扩容、`state_size` 动态分配、每格式独立编译单元、共享同一份实现，禁止 `sf-fs` 与 `sf-persist` 各复制一份。
2. **生产期**：复杂格式（ext2/exFAT）拆成独立 `.sfmod`，`sf-fs` 只做挂载路由；驱动崩溃由监督器重启，命名空间保留挂载点与错误状态。协议使用 v2 操作号，旧 v1 操作保留用于 FAT32 回归。

### 4.7 磁盘格式契约

每种新格式必须满足同一份契约，框架才能安全地“填东西”：

- 超级块包含 magic、版本、feature flags、卷 UUID、块大小、容量、校验和。
- 所有持久字段小端；禁止直接序列化 C 结构体。
- 超级块至少两份副本或 A/B 提交，挂载时选择校验通过的一份。
- 未知 feature flag 默认拒绝挂载，不静默降级。
- 格式化工具与驱动共用几何/布局算法，避免“工具能建、驱动不能挂”。
- 提供离线检查工具；测试镜像必须可由仓库内工具复现。

### 4.8 元数据、权限与配额

- ext2 等 POSIX 格式：uid/gid/mode/timestamps 以 inode 为准，命名空间通过 `getattr/setattr` 读取，不再维护第二份。
- FAT32/exFAT：没有原生 POSIX 元数据，由命名空间维护 sidecar；`getattr` 返回 sidecar 值，迁移到 POSIX 卷时显式导入。
- 目录配额：按 uid/gid 统计块数与 inode 数；配额耗尽返回 `SF_NO_SPACE`，不产生半提交。
- `/home/<user>` 默认 0700；`/tmp` 0777 无 sticky；管理员操作仍走 root 会话门。

### 4.9 崩溃一致性

生产级一致性分三级交付，不能跳级宣称：

| 级别 | 机制 | 能承诺什么 |
| --- | --- | --- |
| C0 | 单文件原子 rename + fsync | 单文件替换不产生半文件 |
| C1 | 元数据日志 + 检查点 | 已提交元数据在掉电后可重放 |
| C2 | 数据日志/写时复制 + fsck | 已提交多文件事务可恢复，未提交不出现 |

路线：先做 C0（ext2 + 原子 rename + fsync），再做 C1（ext3 风格 journal），最后按需 C2。`GOALS` 的 1000 次掉电证据在 C1/C2 完成后才能声明。

### 4.10 安全边界

- 只读系统镜像必须“块设备只读 + 驱动只读 + 挂载 flags 只读”三重保证，不能只靠 VFS 权限位。
- 系统镜像先校验 SHA-256 与签名，再挂载；校验失败进入已知良好槽或恢复控制台。
- 路径解析拒绝 `.`、`..`、重复分隔符、嵌入 NUL 与越界 UTF-8；符号链接解析有深度与范围限制，不能逃出委派根。
- 每个挂载点是一个能力边界；应用只拿到目录句柄，不拿到全局根。
- IOMMU 继续按设备授予有界 IOVA；无 IOMMU 时明确降级为可信驱动模式。

### 4.11 可观测性

新增 `/proc/fs`、`/sys/fs` 类只读投影（仍在 ring-3）：

- 挂载表：挂载点、格式、只读、容量、已用、inode 使用率。
- 每卷统计：读/写字节、IOPS、缓存命中、错误码计数、flush 次数。
- 一致性状态：最近 fsck 结果、日志重放次数、只读降级原因。
- 诊断命令：`mount`, `umount`, `df`, `fsck`, `fsstat`, `fsinfo`。

这些投影不引入新的内核系统调用，仍由受信任服务生成。

## 5. 生产磁盘布局

| 分区 | 建议大小 | 格式 | 挂载点 | 用途 |
| --- | --- | --- | --- | --- |
| p1 | 64 MiB | FAT32 | `/boot` | 引导资产、更新状态、互操作交换 |
| p2 | 256 MiB | squashfs/erofs（过渡 romfs/cramfs） | `/system-a` | 只读系统 A，签名校验 |
| p3 | 256 MiB | squashfs/erofs（过渡 romfs/cramfs） | `/system-b` | 只读系统 B，A/B 回滚 |
| p4 | ≥100 GiB | ext2（后续 journal） | `/persist` | 包数据库、用户 home、信任状态、日志 |
| p5 | 剩余 | exFAT | `/media` | U 盘、大文件、跨系统交换 |

- `/home` 首期作为 `/persist/home`；需要独立配额或快照时拆成独立 ext2 卷。
- `/tmp`、`/run` 使用 RAMFS；不落盘，不参与 A/B。
- `swap` 不在首期范围内；内存压力通过页配额与回收解决。
- legacy 档位继续提供 128 MiB 双 FAT32 镜像，保证现有 QEMU 用例与回归可运行。

## 6. 实施路线：先框架，后填充

| 阶段 | 目标 | 交付 | 验收 | 明确不做 |
| --- | --- | --- | --- | --- |
| F0 框架 | 把上限写进 ABI 与动态表 | VFS v2 类型、64 位对象/偏移、`state_size`、注册表扩容、挂载表骨架、协议版本协商 | 现有 FAT32 全量回归；同进程挂 2 个卷；4096 路径；128 节点上限消失 | 不引入新格式 |
| F1 分区与块层 | 让多卷有物理边界与足够吞吐 | GPT 解析、`SfFsDev{base,length}`、`WRITE_RUN`、1 MiB 共享缓冲、每卷缓存、并发锁 | 多分区镜像可挂载；写吞吐基线；跨区访问拒绝 | 不做 journal |
| F2 ext2 数据卷 | 第一个生产级可写格式 | ext2 读写驱动、纯 Python 镜像构建器、权限/时间戳、原子 rename、fsync、`/persist` 迁移 | 100 GiB、100k 文件；重启恢复；`test_ext2` / `test_namespace_ext2` | 不做日志与配额 |
| F3 只读系统卷 | 可签名、可回滚的系统镜像 | romfs 过渡 → cramfs/squashfs；签名清单；A/B 选择器；只读三重保证 | 篡改镜像拒绝挂载；A/B 切换与回滚；系统卷不可写 | 不做 overlay |
| F4 一致性与配额 | 掉电后可恢复 | ext3 风格元数据日志、fsck、目录索引（htree）、uid/gid 配额 | 1000 次掉电注入；fsck 修复；配额耗尽可诊断 | 不做数据日志 |
| F5 overlay 与视图 | 只读系统 + 可写增量 | overlay lower/upper、whiteout、copy-up、恢复出厂、按进程挂载视图 | 修改只写 upper；删除跨重启保持；恢复出厂只清 upper | 不做跨主机迁移 |
| F6 可移动介质 | 大文件与互操作 | exFAT 驱动、USB 热插拔、拔出/重插错误语义 | >4 GiB 文件；UTF-8；拔出后句柄失效 | 不做 exFAT 权限 |
| F7 生产加固 | 把“能用”变成“可交付” | fuzz、soak、性能门禁、可观测性、迁移工具、恢复控制台 | 30 天 soak；性能回退门；fsck/升级演练；E3/E4 证据 | 不新增格式 |

每个阶段都必须满足：

- 新增/修改 ABI 时同步更新 `abi/x86_64-current.json` 与 ABI 快照审阅。
- 新增失败路径时更新失败语义表（`tests/failure-semantics.json`）。
- 宿主、集成、QEMU 测试至少覆盖正常、边界、失败、恢复四类。
- 文档与代码同步：行为变化更新架构文档，阶段完成更新 `STATUS`/`ROADMAP`。

## 7. 验收矩阵

| 类别 | 验收项 | 目标 |
| --- | --- | --- |
| 容量 | 单卷 ≥100 GiB、≥100k 文件、路径 4096 B、名称 255 B UTF-8 | v1 必须 |
| 大文件 | exFAT >4 GiB；ext2 v1 子集 2 GiB 边界明确 | v1 必须 |
| 多卷 | 同时挂载 `/boot`、`/system-a`、`/persist`、`/media`；跨挂载 rename 返回 `EXDEV` | v1 必须 |
| 一致性 | 原子 rename、fsync、日志重放、fsck；1000 次掉电注入 | v1 必须 |
| 可靠性 | 驱动崩溃重启、只读降级、A/B 回滚、恢复控制台 | v1 必须 |
| 安全 | 权限矩阵、配额、只读镜像签名、路径逃逸/符号链接逃逸拒绝、IOMMU 越界拒绝 | v1 必须 |
| 性能 | 顺序/随机吞吐、元数据 ops、挂载时间、缓存命中率；回退 >10% 阻断合入 | v1 必须 |
| 兼容 | Linux 可识别 FAT32/ext2/exFAT 镜像；GPT 工具可读；UTF-8 名称 | v1 必须 |
| 运维 | `mount/df/fsck/fsstat`、`/proc/fs`、`/sys/fs`、错误计数 | v1 必须 |
| 迁移 | 固定文件持久化 → ext2 文件；旧镜像升级；降级拒绝 | v1 必须 |

## 8. 迁移与兼容

- **协议版本**：VFS v2 使用新操作号与版本字段；v1 FAT32 路径保留到 F2 完成，之后作为只读回归档位。
- **ABI**：`SfMessage.handle` 已经是 64 位，优先扩宽内部 32 位断言与 `external`；如果必须改结构体布局，按 ABI 追加/新版本处理，不静默改变旧字段含义。
- **磁盘**：不原地改写旧 FAT32 双卷；新布局通过 `mkdisk.py` 生成，旧镜像继续可挂载。数据迁移提供显式工具，失败可回滚。
- **持久化**：6 个 16 KiB 固定文件迁移为 ext2 文件（`/persist/boot/*`、`/persist/notes/user`）；清单代次与 SHA-256 语义保留。
- **信任**：系统镜像签名与包签名分层；吊销列表仍由持久卷承载，恢复控制台可读取。
- **回滚**：A/B 系统槽 + overlay upper 分离；恢复出厂只删除 upper 与用户数据，不动只读系统槽。

## 9. 风险与取舍

- **ext2 的硬限制**：v1 驱动子集先按 2 GiB 单文件验收，扩展到更大文件需要 64 位 i_size 与大文件路径；超大目录线性查找慢。v1 用目录分散与 100k 文件验收，大文件交给 exFAT，超大目录在 F4 引入 htree 或迁移到 ext4-lite。
- **journal 复杂度**：ext3 风格日志涉及提交、检查点、重放与校验。没有 C1 证据前，不宣称掉电一致性。
- **只读镜像工具链**：squashfs/erofs 的压缩构建器较重；先 romfs 验证框架，再 cramfs/squashfs。若引入压缩库，必须记录许可证与 GPLv3 兼容性。
- **exFAT 实现量**：启动区校验、分配位图、upcase 表、目录项集合都不小；放在 F6，不阻塞数据卷。
- **overlay 语义**：copy-up、whiteout、目录不透明、跨层 rename 都必须在 VFS 层统一，不能散落在各驱动。
- **驱动进程化 IPC**：拆成独立 `.sfmod` 会增加每次操作的 IPC；先做共享目标与缓存，再按故障隔离收益决定拆分范围。
- **内存预算**：256 MiB 缓存是框架上限，v1 实际启用 16 MiB；微内核页配额与文件缓存必须统一核算，不能把缓存绕过配额。
- **测试成本**：1000 次掉电、30 天 soak、1M 文件压力都需要专门夹具；先把确定性模式与失败注入做成可重复工具，再谈规模。

## 10. 下一步：F0 的第一个 PR

F0 只做框架，不引入新格式，建议范围：

1. 定义 VFS v2 类型与能力位（本文第 4.2 节）。
2. 把 `SfFsVolume.state` 改为 `state_size` + 挂载器分配，保持 FAT32 可用。
3. 注册表上限从 4 提升到 64，驱动按名称/能力注册。
4. 挂载表骨架：至少支持 2 个挂载点，路径最长前缀匹配。
5. 路径/名称类型扩到 4096/255，移除 128 节点静态上限的外部依赖。
6. 保留 legacy FAT32 双卷测试，新增“同进程双挂载”“4096 路径”“64 位句柄”宿主测试。

F0 完成的标准是：**现有 FAT32 行为不回退，框架已经能表达生产级上限，后续格式只需填驱动与策略，不再改协议。**

## 11. 参考

- [存储协议与文件系统](../architecture/STORAGE.md)
- [命名空间、目录能力与文件语义](../architecture/NAMESPACE.md)
- [事务持久化与应用更新](../architecture/PERSISTENCE.md)
- [实现边界与 ABI](../architecture/IMPLEMENTATION.md)
- [系统分层与运行模型](../architecture/OVERVIEW.md)
- [目标纲要](../project/GOALS.md)
- [路线图](../project/ROADMAP.md)
- [测试记录](../quality/TESTING.md)
