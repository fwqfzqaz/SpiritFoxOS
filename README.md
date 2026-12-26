# SpiritFoxOS

[![Linux](https://github.com/fwqfzqaz/SpiritFoxOS/actions/workflows/linux.yml/badge.svg?branch=main)](https://github.com/fwqfzqaz/SpiritFoxOS/actions/workflows/linux.yml)
[![Windows](https://github.com/fwqfzqaz/SpiritFoxOS/actions/workflows/windows.yml/badge.svg?branch=main)](https://github.com/fwqfzqaz/SpiritFoxOS/actions/workflows/windows.yml)
[![Design](https://img.shields.io/badge/design-v0.2-blue)](docs/design/DESIGN-v0.2.md)
[![Status](https://img.shields.io/badge/status-v0.3%20ceiling-raising-orange)](docs/project/ROADMAP.md)
[![License](https://img.shields.io/badge/license-GPL--3.0--only-blue)](LICENSE)

面向 x86_64 UEFI 的**微内核操作系统原型**。**只有一个核心：极简的 Core 0**；文件系统、持久化、驱动、native 运行时和网络协议全部是 ring-3 `.sfmod` 模块；应用以签名 `.sfk` 包交付，**依托模块提供的运行时与服务运行**。

> 当前仍是研究型原型，不是生产系统。开发方向是**提高系统上限**：抬升容量、存储、硬件、性能与可靠性上限，而不是继续增加演示切片。阶段拆解见[路线图](docs/project/ROADMAP.md)，分层模型与当前硬上限见[系统分层](docs/architecture/OVERVIEW.md)，最终目标与验收矩阵见[目标纲要](docs/project/GOALS.md)。M0–M7 纵向切片已交付，当前为 `v0.3` 模块化收尾与上限度量；完整边界见[实现说明](docs/architecture/IMPLEMENTATION.md)。

## 亮点

| 能力 | 当前状态 |
| --- | --- |
| 启动与隔离 | UEFI 验证签名启动包，ExitBootServices 后进入独立页表的 CPL3 `sf-init`；启动日志同时写串口与固件 framebuffer，真机无串口也能看到进度 |
| 调度 | SMP（MADT/LAPIC/IPI，最多 8 核）、同进程多线程、抢占、0–3 基础优先级、等待老化与 CPU 时间预算，PID 1 控制配置 |
| 内核句柄配额 | PID 1 可配置每任务 0–32 个能力句柄，默认 32，保留既有引用 |
| 私有池页面配额 | 根任务显式预算创建、上限/占用查询，默认4096页，计入私有页和新页表 |
| 包格式 | 96 字节头 + 64 字节段描述符 + 确定性 CBOR + Ed25519 尾部，W^X 与段布局校验 |
| 微内核边界 | 内核不解析路径、ELF、CBOR 或包格式；驱动与服务均为用户态模块 |
| 存储 | legacy/modern `virtio-blk`、AHCI/SATA、NVMe 自动探测与多控制器回退、可插拔文件系统驱动（FAT32/ext2）、GPT 分区、ext2 原子 rename/时间戳/硬链接/稀疏文件、独立 `sf-fs.sfmod`、固定文件持久化存储 |
| 更新与信任 | 应用 A/B 试运行、健康确认与回退、用途受限公钥、持久化密钥撤销、版本下限 |
| DMA 隔离 | Intel VT-d（单 DRHD，QEMU q35 与真机）按设备授予有界 IOVA，拒绝越界 DMA；无 IOMMU 时回退受保护的物理 DMA |
| native 运行时 | static 与 `relative-v1` 位置无关装载、私有映像、有界 argv/env、单一认证运行时库的按名导入与有界 POSIX 子集 |
| 文件 SDK | 有界 C 客户端封装文件 RPC，支持规范句柄、元数据、固定截止时间与只读目录委派 |
| 网络切片 | ring-3 legacy `virtio-net`、IOAPIC INTx、DHCP、ARP/IPv4/ICMP、UDP/TCP、有界连接对象与 `/net` 投影 |
| 多用户会话 | 构建期账户、四个有界控制台会话、uid/gid 所有者权限与管理员命令门 |
| 图形切片（有界） | PID 1 授权 framebuffer、ring-3 `sf-wm` 合成器、类 niri 可滚动平铺与上栏、PS/2 指针命中，串口驱动 `gui` 命令；`guit` 会话提供客户端 surface 与输入环，DOOM (`sf-doom`) 以 `-timedemo demo1` 端到端验收 |
| 双语言实现 | C + Rust：SHA-256、参数打包、网络帧、调度策略四个纯逻辑组件以 no_std Rust 实现（[语言分工](docs/architecture/LANGUAGE.md)） |

## 架构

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


```mermaid
flowchart LR
    FW[UEFI 固件] --> EFI[BOOTX64.EFI<br/>验证启动包]
    EFI --> CORE[Core 0 微内核<br/>内存 · IPC · 设备 · ACPI/VT-d]
    CORE <-->|能力 IPC| INIT[sf-init<br/>manager · session · process]
    INIT --> NATIVE[sf-native<br/>装载与运行]
    INIT <-->|文件/持久化 RPC| FS[sf-fs.sfmod<br/>命名空间 · RAMFS · FAT32/ext2]
    FS --> BLK[virtio-blk · AHCI · NVMe]
    INIT --> NET[virtio-net<br/>ARP · IPv4 · ICMP · UDP · TCP]
    INIT -->|framebuffer 授权 + 串口输入| WM[sf-wm.sfmod<br/>类 niri 平铺合成器]
    NATIVE --> APP[hello.sfk<br/>签名应用]
```

设计目标是“内核机制最小化、策略与服务用户态化”。`sf-init` 保留管理、会话与进程策略；文件与持久化语义由独立 ring-3 服务承载。协议边界仍以 IPC 与文件 RPC 保持。详见[设计说明 v0.2](docs/design/DESIGN-v0.2.md)与[实现边界](docs/architecture/IMPLEMENTATION.md)。

## 快速开始

环境：Linux x64（使用系统 QEMU 与 OVMF），或 Windows x64 + Python 3.11+。工具链、缓存和密钥都在仓库内，无需全局安装或修改 `PATH`。Rust 组件需要 rustup 与目标 `x86_64-unknown-none`、`x86_64-pc-windows-gnu`（Linux CI 另需 `x86_64-unknown-linux-gnu`），详见[语言分工](docs/architecture/LANGUAGE.md)。

Windows/Linux 两个 GitHub Actions 的完整 YAML、依赖、手动命令与排错见 [CI 配置](docs/quality/CI.md)。

包作者可使用独立 `native-source-v1` schema 和无需密钥的离线清单检查；源文件界限与 `--strict-manifest` 用法见[清单说明](docs/architecture/MANIFESTS.md)。

```bash
./fox setup                    # 下载并校验 Zig 0.13.0 与 Monocypher，检查 QEMU/OVMF
./fox setup --rust             # 另外安装 x86_64-unknown-none 等 Rust 目标
./fox test                     # 构建 + 宿主/集成/QEMU 全量测试
```

常用变体：

```bash
./fox doctor                   # 环境诊断：Python、Zig、Cargo 目标、QEMU/OVMF
./fox build                    # 只构建
./fox test --host-only         # 只跑宿主与集成测试
./fox test --skip-build        # 复用已有镜像
```

[fox](fox.py) 是统一入口（实现位于 [tools/fox](tools/fox/cli.py)），把原有 `tools/*.py` 收拢成一致的子命令；`fox --help` 或 `fox <命令> --help` 查看全部选项，`-v` 回显实际命令，`--no-color` 关闭颜色。Windows 使用 `fox.cmd build` 或 `python fox.py build`。

```bash
./fox build            # 构建 EFI、模块、应用与测试盘
./fox image            # 构建并生成可启动系统镜像 build/spiritfoxos.img
./fox test             # 完整测试
./fox limits           # 测量系统上限基线（宿主 + QEMU 启动）
./fox run              # 交互启动
./fox run --persist    # 可写持久盘
./fox run --iommu      # 启用 VT-d
./fox qemu list        # 列出全部单场景入口
./fox qemu trust       # 运行单个 QEMU 场景
./fox new app hello2   # 生成应用骨架并自动纳入构建
./fox new module demo  # 生成 ring-3 模块骨架
./fox dist             # 全量测试后打包发布 ZIP
```

原有 `python3 tools/*.py` 命令保持可用，`fox` 只是更顺手的入口。

## 交互

```bash
python3 tests/qemu/qemu_test.py --interactive
python3 tests/qemu/qemu_test.py --interactive --persistent --iommu
```

进入系统后通过串口得到 `fox>`。常用命令：

```text
help
modules
ls /disk/bin
cat /disk/etc/readme.txt
run hello.sfk
run /disk/bin/diskhello.sfk
run argprobe.sfk alpha "two words" ''
write /persist/notes durable-note
install /disk/bin/diskhello.sfk
stat /tmp/notes
ls /proc
cat /proc/uptime
cat /sys/modules
```

图形切片在 root 会话中用 `gui` 进入（`Ctrl-]` 退出）：

```text
gui
```

本环境 QEMU 仅有 `none`/`vnc` 显示后端，可用 `python3 tools/gui_run.py` 自动启动 QEMU、进入 `gui` 并通过 VNC 观察。图形化不接受布局快捷键，全部操作由鼠标指针完成：点击上栏工作区 pill 切换工作区，点击 `SEARCH` 打开应用列表（点击行打开应用、点击面板外关闭），点击 `SHELL` 打开 SFK 图形 shell（输入 `help`/`apps`/`open <app>`/`ws <1-4>`/`exit`，点击右上角 X 关闭）。`Ctrl-]` 仅用于退出 `gui` 回到串口 shell。无窗口验证用 `python3 tests/qemu/qemu_gui_screenshot_test.py`。细节见[图形切片](docs/architecture/GRAPHICS.md)。

启动后自动建立 uid 0 的 root 会话，因此以上命令与旧版 `fox>` 行为不变。`config/accounts.txt` 在构建期生成加盐账户表并嵌入签名 sf-init（当前 `root/fox-root`、`alice/alice`、`bob/bob` 仅为开发口令，生产部署必须更换并改用随机盐）；控制台可复用四个有界会话：

```text
users
login alice alice
whoami
write /home/alice/notes hello
login bob bob
sessions
logout
```

每个账户的 `/home/<name>` 为 `0700`，其他账户不能列出、读取或写入；`/tmp` 为 `0777`（无 sticky 位）。非 root 会话执行 `persist`、`install`、`mount`、`shutdown` 等管理命令或 `run installed` 会返回 `denied: root session required`。账户格式与权限边界见 [SESSIONS.md](docs/architecture/SESSIONS.md)。

客户端 surface 会话用 `guit <只读目录> <应用> [参数...]` 启动。应用包与 `runat` 一样从启动 bundle 取，目录只作为只读数据授权；`sf-doom` 用 `guit /disk/games doom.sfk -timedemo demo1 -nosound` 播放 DEMO1 并打印 `DOOM: timed <gametics> gametics in <realtics> realtics`。无窗口验收：

```bash
python3 tests/qemu/qemu_doom_test.py        # 连续 3 次 DEMO1，核对帧率与页池
python3 tests/qemu/qemu_doom_test.py --benchmark   # 单次并输出 limits 指标
```

`qemu_doom_test.py` 需要 `build/doom.img`；WAD 不入库，先运行 `python3 tools/doom_asset.py --fetch`。

磁盘模式支持只读 `/disk` 与事务盘 `/persist`；RAMFS 在关机后清空。磁盘与网络各有独立的设备槽、64 KiB DMA arena 与 IOMMU 窗口，可同时授权；网络切片既支持无盘启动，也可与存储镜像并行运行：

```text
ifconfig
dhcp
ping 10.0.2.2
udp 10.0.2.2 56001 hello
tcp 10.0.2.2 56002 hello
open 10.0.2.2 56002
cat /net/info
cat /net/connections
```

当前网络支持 legacy virtio-net、IOAPIC INTx 中断驱动的 RX/TX、DHCP 租约（失败回退静态地址）、8 个有界连接对象，以及 `/net/info`、`/net/connections` 只读投影。

## 包工具

```bash
python3 tools/package/sfpack.py module --manifest echo.json --image echo.elf \
  --out echo.sfmod --seed .keys/development.seed
python3 tools/package/sfpack.py app --manifest hello.json --image hello.elf \
  --out hello.sfk --seed .keys/application.seed
python3 tools/package/sfpack.py inspect build/hello.sfk --trust-policy build/trust-policy.json
python3 tools/package/sfpack.py trust --policy build/trust-policy.json
```

当前支持固定地址 native、`relative-v1` 应用，以及经 `native_imports` 绑定 `sf-libsf.sfmod` 的 19 项 POSIX 子集；不支持资源包、多库依赖、通用动态链接、TLS 或压缩。只有应用清单显式声明 `namespace.read` 且通过 `runat`/`runenvat` 指定目录时，才会获得只读目录能力。

## 仓库结构

| 路径 | 内容 |
| --- | --- |
| `apps/` | 应用源码；含 `sf-package.json` 的目录由构建自动发现 |
| `boot/` | UEFI 引导桩、ELF 重定位与 payload 链接 |
| `kernel/` | Core 0：入口、内存、IPC、设备、ACPI、VT-d |
| `services/` | ring-3 服务与驱动：init、namespace、package、fs_driver、fat32、fat_store、storage、trust、virtio、net、SDK |
| `include/` | 内核与服务共享的 ABI、结构与常量 |
| `tests/` | [宿主](tests/host)、[集成](tests/integration)、[QEMU](tests/qemu) 测试 |
| `tools/` | [构建/测试/打包](tools/README.md) 入口与包格式实现；`tools/fox/` 是统一 CLI |
| `fox` / `fox.py` | 统一开发者入口：`fox build`、`fox test`、`fox new` 等 |
| `docs/` | [设计、架构、质量与项目文档](docs/README.md) |
| `vendor/` | 固定版本 Monocypher 4.0.3 |
| `build/` | 忽略提交的镜像、日志与测试结果 |

`recovered/` 是重构前实现的冻结快照，仅供协议与算法参考，不参与构建。

## 验证

- 宿主：内核 IPC/内存/任务边界、文件 RPC、文件客户端 SDK、openat、截断、命名空间与只读系统投影、事务与更新故障、信任撤销、IOMMU、版本策略，以及以宿主 glibc 为独立参照的 libc SDK 检查。
- 集成：包格式、FAT32/ext2 镜像与命名空间所有权、构建脚本。
- QEMU：128/256/512 MiB 启动、签名验证、CPL3 服务、模块生命周期、持久化/更新/IOMMU/网络/只读系统投影场景。
- 最近一次 `python3 tools/test.py --host-only` 在本机通过（约 50 秒）。

详细数量、环境与失败边界见[测试记录](docs/quality/TESTING.md)；安全审查见[SECURITY](docs/quality/SECURITY.md)。

## 当前状态与下一步

长期方向按[目标纲要](docs/project/GOALS.md)的 `v0.4` 真机与数据 → `v0.5` 工作台 → `v0.6` 工作负载与可靠性 → `v1.0` 实用级发布推进；下表是当前 `v0.3` 的收尾状态。

| 阶段 | 状态 | 下一步 |
| --- | --- | --- |
| M0–M2 | 包格式、CPL3、能力 IPC、模块依赖、生命周期 RPC、能力转移/派生撤销与有界监督 | ABI 语义冻结、优先健康/挂起监督、并发服务状态迁移 |
| M3 | RAMFS、管道、poll、openat、截断、只读目录委派、只读 `/proc` `/sys` 投影 | 通用文件授权/撤销、按进程挂载视图、符号链接、事件队列 |
| M4–M6 | native 运行时与文件 SDK、有界导入/POSIX 子集、FAT32 可插拔文件系统、独立 sf-fs/sf-persist、固定文件持久化、A/B 更新、VT-d | 更完整 PI、生产信任根与防回滚、原子多文件提交、IRQ/设备隔离 |
| M7 | 网络纵向切片、SMP/线程、账户与四会话、磁盘与网络并行授权 | 客户端 surface 的截图/输入验收、真机网络基线 |
| v0.3 | 已收尾 | `sf-init` 按所有权拆分、帧缓冲与 `sf-time`、工作负载骨架与 R8 门禁已落地；余项为真机矩阵与 E3/E4 证据 |

下一阶段按[路线图](docs/project/ROADMAP.md)的 U1.5/U2/U3 推进：先把进程地址空间从 16 MiB 页配额与即时装载升级为按需分页，再补 TCP 流式重传、客户端 surface 的截图/输入验收与真机证据（E3/E4）。

## 已知限制

- 原型无 Secure Boot 配置、生产密钥或发布签名流程；不支持物理断电与真实硬件复位验证。
- VT-d 模式仍拒绝 legacy 设备；网络设备经共享 INTx 向量 `0x50` 由 IOAPIC 投递，尚无 MSI/MSI-X、IRQ 重映射或通用设备隔离。
- 图形只有有界纵向切片：单个 `sf-wm` 合成器直接写固件 framebuffer，客户端 surface 仅支持打包 32 位像素与软件最近邻缩放，无 GPU/DRM；输入为 PS/2 指针、串口文本与 ring-3 `sf-usb` 提供的 USB HID 键盘和鼠标（支持运行期热插拔）。SMP 与四个有界会话已实现，但真实硬件多核、x2APIC、CPU 热插拔与中断亲和仍未验证。
- 无通用动态链接、多库依赖、资源包或完整 POSIX 兼容层；仅有单一认证运行时库的有界导入表与 POSIX 子集。
- `relative-v1` 提供有界基址切换，不是安全随机化；应用隔离依赖页表与 W^X，而非完整沙箱。

## 文档导航

| 文档 | 内容 |
| --- | --- |
| [设计说明 v0.2](docs/design/DESIGN-v0.2.md) | 目标架构、ABI 与安全模型 |
| [实现边界](docs/architecture/IMPLEMENTATION.md) | 当前真实行为与未完成项 |
| [命名空间](docs/architecture/NAMESPACE.md) / [存储](docs/architecture/STORAGE.md) | 文件对象、openat、截断、可插拔 FAT32/ext2 卷与 GPT 分区 |
| [持久化](docs/architecture/PERSISTENCE.md) / [信任策略](docs/architecture/TRUST.md) | 固定文件存储、A/B 更新、公钥用途与撤销 |
| [调度与配额](docs/architecture/SCHEDULING.md) / [IPC](docs/architecture/IPC.md) | SMP/线程、FPU 隔离、页面配额、句柄上限与撤回 |
| [应用接口](docs/architecture/APP_SDK.md) / [native](docs/architecture/NATIVE.md) | argv/环境、文件 RPC 客户端、装载格式 |
| [会话](docs/architecture/SESSIONS.md) / [图形切片](docs/architecture/GRAPHICS.md) | 账户与会话、framebuffer 授权、类 niri 平铺与 `gui` 命令 |
| [目标纲要](docs/project/GOALS.md) | 最终目标、实用级验收矩阵、证据等级与阶段阶梯 |
| [项目状态](docs/project/STATUS.md) | 当前交付状态 |
| [路线图](docs/project/ROADMAP.md) / [测试记录](docs/quality/TESTING.md) | v0.3 执行拆解与验收条件、验证范围 |

## 许可证

本项目以 **GNU General Public License v3.0（GPL-3.0-only）** 发布，完整条款见 [LICENSE](LICENSE)。除非文件另有说明，提交到本仓库的代码与文档均按该许可证授权。`vendor/monocypher/` 保留其上游双许可（CC0-1.0 / BSD-2-Clause），详见 `vendor/monocypher/LICENCE.md`；`recovered/` 为历史快照，仅作参考。

贡献流程与提交、推送、PR 门禁见 [CONTRIBUTING](CONTRIBUTING.md)。欢迎通过 Issue 反馈问题；提交前请先运行 `python3 tools/test.py`，并保持 `-Wall -Wextra -Werror` 零告警。
