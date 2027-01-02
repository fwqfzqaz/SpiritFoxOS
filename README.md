<div align="center">
  <img src="logo.png" width="112" alt="SpiritFoxOS" />
  <h1>SpiritFoxOS</h1>
  <p><strong>面向 x86_64 UEFI 的微内核操作系统：一个内核，其余全部是模块。</strong></p>
  <p>应用以签名 <code>.sfk</code> 包交付，运行在 ring 3 模块提供的运行时与服务之上。</p>
</div>

<div align="center">

[![Linux CI](https://github.com/fwqfzqaz/SpiritFoxOS/actions/workflows/linux.yml/badge.svg?branch=main)](https://github.com/fwqfzqaz/SpiritFoxOS/actions/workflows/linux.yml)
[![Windows CI](https://github.com/fwqfzqaz/SpiritFoxOS/actions/workflows/windows.yml/badge.svg?branch=main)](https://github.com/fwqfzqaz/SpiritFoxOS/actions/workflows/windows.yml)
[![License](https://img.shields.io/badge/license-GPL--3.0--only-blue)](LICENSE)
[![Stage](https://img.shields.io/badge/stage-kernel%20foundation-orange)](docs/project/ROADMAP.md)
[![Design](https://img.shields.io/badge/design-v0.2-blue)](docs/design/DESIGN-v0.2.md)

</div>

---

> **状态：研究型原型，正在重做内核地基。**
> 上层功能（图形、网络、安装器、更多应用）已冻结。当前全部精力用于四件事：**调度与多核、内存与地址空间、共享内存、内核对象与模块接口**。
> 目标是把"能演示"变成"站得住"，再解冻上层。
>
> [当前状态](docs/project/STATUS.md) · [交接队列](docs/project/ROADMAP.md) · [最终形态](docs/project/GOALS.md)

## 30 秒了解

| 问题 | 回答 |
| --- | --- |
| 它是什么 | 从零实现的 x86_64 UEFI 微内核。内核只做隔离、调度、内存、IPC 与设备授权；文件系统、网络、图形、应用运行时全部是 ring 3 模块 |
| 现在能跑吗 | 能。QEMU + OVMF 启动到 shell，运行签名应用、DOOM 演示、文件与网络服务 |
| 现在能日常用吗 | 不能。已进入 K 阶段：先补内核地基，再谈实用 |
| 为什么要重构 | 三个结构性赤字：多核受全局锁与单队列限制、内存与共享内存有硬天花板、内核给模块的接口不成体系 |
| 和 Linux 什么关系 | 不是 Linux 分支，不追求 Linux 二进制兼容。可选的 ring 3 Linux 翻译器只是普通模块，不属于 v1.0 |
| 怎么参与 | 读[交接队列](docs/project/ROADMAP.md)，只领状态为 `TODO` 且前置已 `DONE` 的任务 |

## 架构

```mermaid
flowchart TB
  UEFI["UEFI 固件<br/>BOOTX64.EFI"] --> K

  subgraph K["内核（Core 0，2.6k 行 C）"]
    direction LR
    K1["调度 / 线程"] --- K2["地址空间 / 页框"]
    K2 --- K3["端点 IPC / 能力"]
    K3 --- K4["中断 / IOAPIC / VT-d"]
  end

  K -->|"授权句柄"| I["sf-init<br/>引导 · 模块生命周期 · 会话"]
  I --> FS["sf-fs<br/>FAT32 / ext2"]
  I --> P["sf-persist<br/>A/B 更新 · 回退"]
  I --> NET["sf-virtio-net<br/>DHCP · IPv4 · TCP/UDP"]
  I --> WM["sf-wm<br/>合成器 · surface"]
  I --> T["sf-time"]
  I --> USB["sf-usb<br/>xHCI HID"]
  I --> APP["签名应用<br/>.sfk + sf-libsf"]
```

**接口纪律**：内核只通过 `include/sf.h` + `include/libsf.h` 一份接口向模块提供机制；模块只能使用这份接口，不得裸调用系统调用指令，也不得引用内核内部结构。规范、系统调用清单与当前缺口见[内核—模块接口契约](docs/architecture/MODULE_INTERFACE.md)。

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

上表是**硬编码上限**，不是"当前使用量"。其中多项正是 K 阶段要拆掉的墙，见[当前状态 · 内核地基审计](docs/project/STATUS.md#4-内核地基审计)。

## 现在能做什么

| 层 | 已具备 | 证据等级 |
| --- | --- | --- |
| 内核 | UEFI 启动、ring 3 隔离、抢占、SMP、每 CPU 本地定时器、线程、能力 IPC、W^X/NX、SMEP/SMAP、VT-d | 宿主测试 + QEMU |
| 引导 | `BOOTX64.EFI` 校验并装载内嵌内核与启动包；模块依赖与代次管理 | QEMU |
| 存储 | `sf-fs` 独立模块；FAT32 与 ext2；virtio-blk / AHCI / NVMe | QEMU + 真机存储路径 |
| 持久化 | GPT ext2 数据卷、`SFSTOR01` 清单、A/B 更新、健康确认、失败回退 | QEMU |
| 应用 | 签名 `.sfk`、native 静态与 relative-v1、单一认证运行时库 | QEMU |
| 网络 | ring 3 virtio-net、DHCP、ARP/IPv4/ICMP、一次性 UDP/TCP | QEMU |
| 图形 | `sf-wm` 合成器、PS/2 与 xHCI HID、串口/VNC 回退 | QEMU |

## 快速开始

前置：`gcc`、`python3`、`qemu-system-x86_64`、`OVMF`（UEFI 固件）。根目录 `fox` 是统一入口，其余为底层脚本。

```bash
# 1. 准备工具链（固定版本 Zig、Monocypher、QEMU/OVMF 检测）
./fox setup

# 2. 环境诊断：缺什么、版本对不对，一次说清
./fox doctor

# 3. 构建内核、UEFI 镜像、模块、签名应用与测试盘
./fox build

# 4. 交互启动到 shell（无显示器环境自动走串口/VNC）
./fox run
```

进入 shell 后可以试（默认需要登录，root 口令为 `fox-root`）：

```text
fox> login root fox-root
fox> help
fox> ls /
fox> modules
fox> date
```

跑回归：

```bash
./fox test --host-only   # 宿主与集成测试，最快
./fox test               # 完整门禁（含 QEMU）
./fox qemu list          # 列出可用 QEMU 场景
./fox qemu smp           # 只跑单个场景
```

Windows 下使用同样的 `fox` 入口，CI 见 [windows.yml](.github/workflows/windows.yml)。

## 内核优先：当前在做什么

重构不是加功能，是给功能排序。队列固定、可插队、不可跳前置：

| 阶段 | 目标 | 状态 |
| --- | --- | --- |
| K0 | 冻结上层、固化参数基线、统一三份文档 | 完成 |
| K1 | 调度与多核：每 CPU 队列、本地定时器、定向 IPI、拆锁 | 进行中 |
| K2 | 内存与地址空间：47 位 VA、按需分页、CoW、回收 | TODO |
| K3 | 内核对象与模块接口：类型化句柄、等待集、异步事件、ABI 版本 | TODO |
| K4 | 共享内存与零拷贝 IPC：对象化、读写授权、引用计数 | TODO |
| K5 | 设备与中断：MSI/MSI-X、每设备向量、IOMMU 全覆盖、热插拔 | TODO |
| K6 | 可靠性与可观测：panic 转储、watchdog、故障注入 | TODO |
| K7 | 解冻上层，按最终状态验收矩阵推进 | BLOCKED |

完整任务卡、参数目标与完成定义见[交接文档](docs/project/ROADMAP.md)。新需求按"依赖排序"插入，规则写在文档第 0 节。K0–K7 不要求真机验证：阶段验收以宿主/QEMU 的 E1/E2 为准，E3 真机项只在 1.0 发布门执行。

## 仓库结构

```text
boot/          BOOTX64.EFI：校验、装载内核与启动包
kernel/        微内核：启动、调度、内存、IPC、共享内存、设备授权
services/      ring 3 服务与模块源码：sf-init、sf-fs、sf-persist、sf-virtio-net、sf-wm、sf-time、sf-usb
include/       内核 / 模块 / 应用共享的 ABI 与 SDK 头
apps/          示例与工作负载应用
tools/         构建、打包、测试、文档事实生成
tests/         宿主单元测试、QEMU 用例、ABI 与失败语义清单
docs/          设计、架构、项目状态与交接文档
abi/           ABI 快照（布局变更必须同步）
config/        账号、限额阈值等运行配置
```

## 文档

按"现在在哪、下一步做什么、最终到哪"三份读：

| 文档 | 回答的问题 | 何时读 |
| --- | --- | --- |
| [当前状态](docs/project/STATUS.md) | 系统现在有什么、硬参数多少、地基缺什么 | 接手项目第一份 |
| [交接文档](docs/project/ROADMAP.md) | 下一步做哪个任务、为什么排在这、怎样算完成 | 每次开工前 |
| [最终形态](docs/project/GOALS.md) | 什么才算"实用级"、验收门槛是多少 | 判断需求该不该做 |

设计约束见 [DESIGN-v0.2](docs/design/DESIGN-v0.2.md)，分层与运行模型见[架构总览](docs/architecture/OVERVIEW.md)，各子系统细节在 [docs/architecture](docs/architecture)。

## 已知限制

- **不是日常可用系统**：没有完整驱动生态、没有 GPU、没有电源管理，安装器尚未产品化。
- **单用户空间窗口**：进程虚拟地址集中在低 2 GiB，堆与共享内存是固定窗口，不是通用 `mmap`。
- **共享内存不是对象**：固定槽位、被授权者只读、容量写死，无法作为通用零拷贝通道。
- **多核只是"能启动"**：拆锁已按子系统推进——调度队列、页池、IPC、共享内存、设备、时钟与控制台各有独立锁，按锁序等级断言顺序，串口输入与外壳读走不持全局锁的快路径；内核锁仍覆盖任务表状态迁移、PTE 遍历与 `schedule()` 本身。8 核上限未验证（本机 2 宿主核跑不完启动自检），每核已有本地 100 Hz 定时器，抢占与 TLB 失效已改定向 IPI；x2APIC 会按 CPUID 探测启用、不支持时回退 xAPIC（本机 QEMU TCG 只能验证回退），PCI 中断按 GSI 亲和到 AP。
- **无 Linux 二进制兼容**：可选的 Linux 翻译器是普通模块，不属于 v1.0 验收范围。
- 真机覆盖有限：主要验证环境是 QEMU + OVMF；1.0 之前不以真机为验收门槛，真机 E3 只在 1.0 发布门执行。

## 贡献

- 先读[交接文档](docs/project/ROADMAP.md)，只做队列中前置已完成的任务。
- 提交前跑 `./fox test --host-only`，合入前跑 `./fox test`；改动 ABI 需同步 `abi/x86_64-current.json` 与失败语义清单。
- 新增系统调用、操作码或错误码，必须在 `tests/failure-semantics.json` 登记。
- 文档中的参数以生成块为准，手改会被 `tools/doc_lint.py` 拦下。

## 许可证

GPL-3.0-only，见 [LICENSE](LICENSE)。
