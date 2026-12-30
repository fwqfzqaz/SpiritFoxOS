# 内核—模块接口契约

更新日期：2026-12-31 · 性质：**规范性文档（normative）** · 对应队列：[K3 内核对象与模块接口](../project/ROADMAP.md#43-k3-内核对象与模块接口)

本文规定 SpiritFoxOS 中**内核向模块提供的唯一接口**，以及模块使用该接口的纪律。它是 K3 的验收依据之一：接口之外的调用不是"风格问题"，而是缺陷。

与相邻文档的分工：

| 文档 | 作用 |
| --- | --- |
| [设计说明 v0.2](../design/DESIGN-v0.2.md) | 目标架构与安全模型 |
| 本文 | **规范性规则**：谁能调用、经由什么、哪些做法禁止、缺口如何补齐 |
| [实现边界与 ABI](IMPLEMENTATION.md) | 代码当前的真实行为与已知偏差 |
| [当前状态 · 4.4](../project/STATUS.md#44-模块接口系统调用平面不是接口体系) | 审计结论与缺口清单 |

## 1. 规则

### 1.1 唯一入口

模块与内核之间只有一条调用通道：

| 文件 | 角色 | 允许承载的内容 |
| --- | --- | --- |
| [`include/sf.h`](../../include/sf.h) | ABI 定义 | `SYS_*` 编号、`OP_*` 协议号、结构体布局、错误码、权利位与上限常量 |
| [`include/libsf.h`](../../include/libsf.h) | 调用封装 | `sf_sys` 唯一系统调用原语，以及具名包装（`sf_send`、`sf_mmap`、`sf_thread_create` 等） |
| [`abi/x86_64-current.json`](../../abi/x86_64-current.json) | 布局快照 | 常量与结构体偏移的审计基线，变更须显式接受 |
| [`tests/failure-semantics.json`](../../tests/failure-semantics.json) | 失败语义登记 | 每个 `SYS_*`/`OP_*` 的上限、错误码、回收路径与测试 |

`include/` 是模块访问内核 ABI 的唯一头文件来源（构建脚本以 `-Iinclude` 提供）；模块不得自带 ABI 副本。

### 1.2 禁止清单

| 编号 | 禁止 | 判定依据 |
| --- | --- | --- |
| R1 | 在模块源码中写裸 `int $0x80`、`int $0x81`，或用内联汇编拼装系统调用 | 系统调用只能经 `libsf.h`；出现即视为接口缺陷或越权 |
| R2 | 自行定义 `SYS_*`/`OP_*` 编号、错误码或结构体布局 | 与 `sf.h` 重复定义会产生两个"事实来源" |
| R3 | 执行特权指令或直接访问硬件：`cli`/`sti`/`hlt`/`invlpg`/`rdmsr`/`wrmsr`、未授权端口的 `in`/`out` | 端口 I/O 只能经 `SYS_PORT_IO`，且限于已授权设备窗口或 `platform.rtc`；MMIO 只能访问已授权并映射的 BAR 页 |
| R4 | 引用内核符号、内核地址或内核私有结构（`Task`、`Cap`、`Endpoint`） | 模块与内核不共享地址空间，也不共享头文件内部布局 |
| R5 | 把句柄整数当指针、跨进程直接解引用对方地址 | 句柄只在本进程句柄表内有意义；跨进程访问必须走能力转移与 IPC |
| R6 | 传入未校验的用户指针或超长长度，并假设内核会兜底 | 内核一律 `copy_in`/`copy_out`，模块必须自己保证范围合法 |
| R7 | 把未登记的错误码静默当成功，或忽略 `SF_*` 负返回值 | 失败语义登记是接口的一部分 |
| R8 | 内核缺少所需能力时在模块内"绕过"（自造调用、直写寄存器、依赖未公开路径） | 正确做法是扩接口，见第 5 节 |

### 1.3 允许的 `sf_sys` 直接调用

`sf_sys(call, a, b, c)` 是唯一原语，模块直接写 `sf_sys(SYS_*)` **不算裸调用**，但受两条约束：

1. 同一调用被两个及以上模块使用时，必须在 `libsf.h` 补具名包装，调用点改为具名函数；
2. 需要第四个参数（`r10`）的调用，必须由 `libsf.h` 提供带 `r10` 的封装，模块不得自行内联汇编。

当前代码中 `services/` 有 323 处 `sf_sys(` 调用，大部分尚未收敛为具名包装，属第 4 节 G2 的接口完整性问题，不影响"经由唯一入口"的判定。

### 1.4 明确例外

以下位置出现系统调用指令，但不属于"模块业务裸调用"，按例外管理，不得复制到其他模块：

| 位置 | 形式 | 为什么例外 | 约束 |
| --- | --- | --- | --- |
| `services/start.S` | 入口跳板的退出 `int $0x80` | 进程入口汇编，此时 C 运行时尚未建立 | 只允许用于 `_sf_start` 返回后的退出；业务代码不得照抄 |
| `services/program.c` 的 `ROLE==13` 分支 | 故意非法 `rsp` 后 `int $0x80` | 自检负例，验证内核拒绝坏栈 | 仅存在于自检角色，不随产品路径编译 |
| `services/init_shell.c` 的容量压测映像 | 字节数组里的 `0xcd,0x80` | 生成一个只做 futex 等待的子进程映像，不经过模块调用路径 | 压测专用；K3.1 后用真实模块替代 |
| `services/linux_compat.c` | `int $0x81` 兼容上行 | 可选 Linux 翻译器轨道的独立入口，不属于模块 ABI | 不扩用到普通模块；不进入 v1.0 验收 |

当前代码还有一处**违规**（不是例外）：`services/program.c` 的容量压测用内联汇编直接调用 `SYS_FUTEX`，根因是 `libsf.h` 缺 `r10` 封装（第 4 节 G1），按 K3.5 修复。除此之外，`services/` 与 `apps/` 中不应再出现 `int $0x80`/`int $0x81`。复查命令：

```bash
grep -rn 'int \$0x80\|int \$0x81' services apps include
```

## 2. 调用约定

当前 ABI（`SF_ABI=1`）的调用约定是固定的，模块不得假设其他形式：

| 项 | 约定 |
| --- | --- |
| 陷入方式 | `int $0x80`（向量 128，DPL3） |
| 调用号 | `rax` |
| 参数 | `rdi`、`rsi`、`rdx`；第四参数 `r10`（仅 `SYS_FUTEX`、`SYS_COMPAT_SET` 使用） |
| 返回 | `rax`；`0` 或正数为成功值，负数即 `SF_*` 错误码 |
| 指针参数 | 必须位于调用者自己的用户页；内核逐次校验并复制 |
| 长度上限 | 单次消息正文不超过 `SF_MSG_BYTES`；日志单次不超过 512 B；其余各接口在清单中标注 |
| 截止时间 | 使用单调时钟纳秒（`sf_deadline(ms)`），`0` 表示无限等待 |
| 版本协商 | **当前没有** ABI 版本字段；`sf.h` 的 `SF_ABI` 只是编译期编号。版本协商属 K3.5 |

`int $0x81` 是 Linux 兼容翻译器的专用上行入口，不属于模块 ABI，模块不得使用。

## 3. 接口清单

截至本文，内核公开 59 个 `SYS_*`（编号 0–58）。"调用者"列即内核中的准入条件；其余情况一律 `SF_DENIED`。

### 3.1 执行与生命周期

| 编号 | 接口 | 调用者 | 关键边界 |
| --- | --- | --- | --- |
| 0 | `SYS_EXIT` | 任意 | 主线程退出即进程退出；PID 1 退出会 panic |
| 1 | `SYS_YIELD` | 任意 | 仅让出 CPU，不改变优先级 |
| 7 | `SYS_SPAWN` | PID 1 | `SfLoadPlan` 整块复制；映像 ≤ 8 MiB |
| 23 | `SYS_SPAWN_LIMITED` | PID 1 | 额外页预算 ≤ `SF_PAGE_LIMIT_MAX` |
| 47 | `SYS_SPAWN_GRANT` | PID 1 | 为单个存活 PID 核准一次创建；内核同时只保留一个票据 |
| 48 | `SYS_SPAWN_REDEEM` | 被核准的 PID | 票据一次性；失败或过期即清除 |
| 8 | `SYS_KILL` | PID 1 | 不能杀 PID 1；目标必须存活 |
| 9 | `SYS_TASK_STATUS` | PID 1 | 活任务返回 `SF_TASK_RUNNING`，死亡任务返回有符号退出码 |
| 26 | `SYS_THREAD_CREATE` | 任意 | `SfThreadRequest` 只接受 24 B 或完整布局；用户栈 64 KiB |
| 27 | `SYS_THREAD_LIMIT` | PID 1 | 1–`SF_THREAD_LIMIT_MAX`；低于已用数返回 `SF_BUSY` |

### 3.2 能力与 IPC

| 编号 | 接口 | 调用者 | 关键边界 |
| --- | --- | --- | --- |
| 4 | `SYS_EP_CREATE` | 任意 | 端点池 64；句柄槽满返回 `SF_NO_SPACE` |
| 5 | `SYS_SEND` | 持有 `RIGHT_SEND` | 消息 ≤ 4168 B（正文 ≤ 4096）；`cap_count ≤ 1`；头 40 B |
| 6 | `SYS_RECV` | 持有 `RIGHT_RECV` | 第三参数为绝对截止时间；队列每端点 8 条 |
| 22 | `SYS_SEND_CANCEL` | 发送者 | 按 `request_id` 撤回本发送，不影响他人消息 |
| 12 | `SYS_CAP_DERIVE` | 持有 `RIGHT_DELEGATE` | 权利只能衰减（`SEND`/`RECV`/`DELEGATE`） |
| 13 | `SYS_CAP_CLOSE` | 句柄持有者 | 代数不匹配返回 `SF_STALE_HANDLE` |
| 15 | `SYS_CAP_REVOKE` | 持有 `RIGHT_DELEGATE` | 端点所有者撤销整条端点；其他持有者只撤销自己一支 |
| 45 | `SYS_CAP_REVOKE_BRANCH` | 持有 `RIGHT_DELEGATE` | 始终只撤销当前句柄及其后代 |

### 3.3 内存与共享内存

| 编号 | 接口 | 调用者 | 关键边界 |
| --- | --- | --- | --- |
| 35 | `SYS_MMAP` | 任意 | 仅 `SF_HEAP` 窗口（64 MiB）；页对齐；受页配额约束 |
| 36 | `SYS_MUNMAP` | 任意 | 地址与长度均页对齐；区间必须在堆窗口内 |
| 37 | `SYS_SHM_CREATE` | 任意 | 固定 8 槽；单对象 ≤ 8 MiB |
| 38 | `SYS_SHM_MAP` | 槽位持有者 | 映射到固定 `SF_SHM` 窗口 |
| 39 | `SYS_SHM_GRANT` | 创建者 | 被授权者只读；PID 1 可代授 |
| 40 | `SYS_SHM_CLOSE` | 创建者 | 销毁后所有映射一起消失 |
| 14 | `SYS_MAP_TEST` | — | 保留编号，恒定返回 `SF_DENIED` |

### 3.4 设备、中断与 DMA

| 编号 | 接口 | 调用者 | 关键边界 |
| --- | --- | --- | --- |
| 16 | `SYS_PCI_READ` | PID 1 | 只读配置空间查询 |
| 17 | `SYS_PORT_IO` | 授权设备 / `platform.rtc` | 设备窗口由授权决定；CMOS 仅 8 位索引写与数据读，索引限于时间与世纪寄存器 |
| 18 | `SYS_DEVICE_RELEASE` | 设备拥有者或 PID 1 | 复位、关闭 Bus Master、撤销 I/O 与 IOMMU；无法确认时进入隔离 |
| 19 | `SYS_DMA_STATUS` | PID 1 | 返回 `SfDmaStatus`（48 B） |
| 29 | `SYS_IRQ_ACQUIRE` | 授权设备 | 单设备单拥有者 |
| 30 | `SYS_IRQ_RELEASE` | 授权设备 | 释放后不得再等待 |
| 31 | `SYS_IRQ_WAIT` | 授权设备 | 参数为滴答超时，`0` 为无限等待；超时不持有中断 |

### 3.5 显示、输入与控制台

| 编号 | 接口 | 调用者 | 关键边界 |
| --- | --- | --- | --- |
| 32 | `SYS_FB_GRANT` | PID 1 | 只授权单一目标 PID；接管后停内核文本控制台 |
| 33 | `SYS_FB_MAP` | 被授权 PID | 映射到 `SF_FB`（≤ 64 MiB），返回 `SfFbInfo`（32 B） |
| 34 | `SYS_POINTER_READ` | PID 1 | 保留编号，当前恒定返回 `SF_WOULD_BLOCK` |
| 50 | `SYS_POINTER_EVENT` | PID 1 | 参数 0 取事件，1 丢弃并返回宽高 |
| 51 | `SYS_AUX_IO` | PID 1 | 平台辅助端口，仅供指针模块 |
| 49 | `SYS_INPUT_INJECT` | — | 保留编号，当前不提供新语义 |
| 10 | `SYS_CONSOLE_READ` | PID 1 | 串口输入队列 256 B；无数据返回 `SF_WOULD_BLOCK` |

### 3.6 时间、平台与电源

| 编号 | 接口 | 调用者 | 关键边界 |
| --- | --- | --- | --- |
| 53 | `SYS_CLOCK_GET` | 任意 | 三时钟域只读；返回 `SfClockTime`（32 B） |
| 54 | `SYS_PLATFORM_INFO` | PID 1 或 `platform.rtc` 持有者 | 固件事实 16 B；不解释 CMOS 字段 |
| 55 | `SYS_CLOCK_ANCHOR` | PID 1 或 `platform.rtc` 持有者 | 墙钟限 2000-01-01..9999-12-31；时区 ±1440 分钟 |
| 56 | `SYS_PLATFORM_GRANT` | PID 1 | 仅 `SF_PLATFORM_RTC`；授权随目标槽位回收 |
| 57 | `SYS_REBOOT` | PID 1 | ACPI reset → 0xCF9 → i8042 → 三重故障回退 |
| 11 | `SYS_SHUTDOWN` | PID 1 | 不返回；失败不静默 |

### 3.7 观测与诊断

| 编号 | 接口 | 调用者 | 关键边界 |
| --- | --- | --- | --- |
| 2 | `SYS_LOG` | 任意 | 单次 ≤ 512 B；超出拒绝 |
| 3 | `SYS_TICKS` | 任意 | 10 ms 单调滴答 |
| 25 | `SYS_IPC_STATS` | PID 1 | 只读快照 `SfIpcStats`（24 B） |
| 46 | `SYS_CAPACITY_INFO` | 任意 | 只读 `SfCapacityInfo`（56 B），不改状态 |
| 52 | `SYS_BOOTLOG` | PID 1 | 只复制快照，最多 `SF_BOOTLOG_BYTES` |

### 3.8 预算与亲和

| 编号 | 接口 | 调用者 | 关键边界 |
| --- | --- | --- | --- |
| 20 | `SYS_TASK_PRIORITY` | PID 1 | `SF_PRIORITY_MIN..MAX`；查询/设置 |
| 21 | `SYS_TASK_CAP_LIMIT` | PID 1 | ≤ `SF_CAP_LIMIT_MAX`；低于已用返回 `SF_BUSY` |
| 24 | `SYS_TASK_PAGE_LIMIT` | PID 1 | ≤ `SF_PAGE_LIMIT_MAX`；查询/设置/已用 |
| 28 | `SYS_TASK_CPU_BUDGET` | PID 1 | ≤ `SF_CPU_WINDOW_TICKS`；`0` 表示不限 |
| 58 | `SYS_TASK_AFFINITY` | PID 1 | 掩码非零且至少含一个在线核 |

### 3.9 兼容入口与线程本地存储

| 编号 | 接口 | 调用者 | 关键边界 |
| --- | --- | --- | --- |
| 41 | `SYS_COMPAT_SET` | 兼容进程主线程 | 一次性注册入口与帧页 |
| 42 | `SYS_COMPAT_RET` | 仅 `int $0x81` 上行 | 普通调用一律 `SF_DENIED` |
| 43 | `SYS_SET_FSBASE` | 任意 | 地址必须 canonical 且指向本进程可读页；`0` 清除 |
| 44 | `SYS_FUTEX` | 任意 | `WAIT`/`WAKE`；`WAIT` 的截止时间在 `r10` |

## 4. 接口完整性缺口（当前事实）

规则成立的前提是"接口本身足够用"。以下缺口已核实，是 K3 的输入；在补齐前，相关裸调用按第 1.4 节或本节结论处理。

| 编号 | 缺口 | 证据 | 后果 | 归属 |
| --- | --- | --- | --- | --- |
| G1 | `libsf.h` 只有三参数原语，无法表达 `r10` | [`libsf.h`](../../include/libsf.h) 的 `sf_sys` 仅传 `rdi/rsi/rdx`；`SYS_FUTEX` 的 `WAIT` 需要 `r10` | 模块只能内联汇编实现带超时的 futex（`services/program.c`） | K3.5 |
| G2 | 具名包装覆盖不全 | `services/` 中 323 处直接 `sf_sys(`，多数调用无具名函数 | 调用点难审阅，参数语义靠记忆 | K3.5 |
| G3 | 句柄只覆盖端点 | `Cap{endpoint,epoch,rights,generation,parent_*}` | 设备、IRQ、内存、定时器没有统一对象表与生命周期 | K3.1 |
| G4 | 管理操作带 PID 1 特判 | 任务预算、`SYS_SPAWN*`、`SYS_FB_GRANT`、`SYS_PLATFORM_*` 等直接判 `pid!=1` | 策略写进通用路径，新模块必须改内核 | K3.6 |
| G5 | 无等待集与异步事件 | 只有同步 `SEND`/`RECV` 与单对象 `IRQ_WAIT` | 组合服务只能轮询或串行阻塞 | K3.3、K3.4 |
| G6 | 无 ABI 版本协商 | 系统调用没有版本参数；`SF_ABI` 仅编译期编号 | 新旧模块无法共存协商 | K3.5 |
| G7 | 保留编号与有效编号混排 | `SYS_MAP_TEST`、`SYS_POINTER_READ`、`SYS_INPUT_INJECT` | 接口面看起来比实际能力大 | K3.5 |
| G8 | 错误码与登记表可能漂移 | `tests/failure-semantics.json` 需与 `core.c` 人工同步 | 文档承诺与内核行为不一致时难以发现 | K3.7 |

## 5. 扩展接口的流程

内核缺少能力时，**先扩接口，再写模块**。任何新增或修改 `SYS_*` 必须一次完成：

1. `include/sf.h` 追加编号与常量；不复用、不重排既有编号。
2. `include/libsf.h` 提供具名包装；需要第四参数时提供 `r10` 变体，禁止让调用方内联汇编。
3. 在 `tests/failure-semantics.json` 登记：上限、错误码、回收路径、测试名。
4. 用 `./fox abi capture` 采集差异、显式接受后同步 `abi/x86_64-current.json`，再由 `./fox abi check` 复核。
5. 补 E1 宿主测试；涉及跨模块语义时补 E2 QEMU 用例。
6. 更新本文第 3 节清单与 [`IMPLEMENTATION.md`](IMPLEMENTATION.md)。
7. 确认模块侧无新增裸调用；有则在同一变更内改为封装调用。

不满足第 1–7 步的调用，即使代码能跑，也按缺陷处理，不得进入 `main`。

## 6. 与 K 阶段的映射

| 本文条目 | 对应工作项 | 完成判据 |
| --- | --- | --- |
| G1、G2、G6、G7 | K3.5 系统调用分组、ABI 版本协商、模块头固化 | `libsf.h` 覆盖全部模块可见调用（含 `r10`）；新增模块只依赖公开头 |
| G3 | K3.1 对象表与类型化句柄 | 端点、共享内存、设备、IRQ、定时器、进程至少 6 类对象统一生命周期 |
| G4 | K3.6 策略接口 | PID 1 特判移出通用路径，改为显式策略接口 |
| G5 | K3.3、K3.4 等待集与异步事件 | 单次等待 ≥ 8 个对象；模块无需轮询 |
| G8 | K3.7 失败语义与 ABI 快照流程 | 新增 `SYS_*`/`OP_*` 未登记即门禁失败 |

## 7. 验收

K3 完成时，以下全部成立：

1. `services/`、`apps/` 中除第 1.4 节例外清单外，不存在 `int $0x80`/`int $0x81`。
2. 每个模块可见的 `SYS_*` 在 `libsf.h` 有具名包装；需要 `r10` 的调用有对应封装。
3. 模块内不存在自造的 `SYS_*` 编号、错误码或结构体布局（`grep` 复查 + 审阅）。
4. 新增一个最小模块只需公开头、清单与权限声明，不改内核源码。
5. `./fox lint docs`、`./fox lint failure`、`./fox abi check` 通过。

第 1–3 条是**文本可复查**的硬条件；第 4 条对应 K3 的完成定义；第 5 条是门禁。
