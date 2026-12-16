# 模块管理器与应用管理器

状态：P0–P2 已实现；P3 完成 `.sflp` 容器、签名、路径与文件清单校验，
在 `sf-linux` 运行时与私有根落地前拒绝写入半安装记录；P4 的安装期 A/B
回滚仍沿用现有单应用更新事务。

## 0 实现落点

| 层 | 文件 | 状态 |
| --- | --- | --- |
| 数据模型/注册表 | [pkg.h](../../include/pkg.h)、[pkg_registry.c](../../services/pkg_registry.c) | 完成：32 模块/16 应用、依赖边、SHA-256 快照、越界拒绝 |
| 版本与闭包 | [pkg_resolve.c](../../services/pkg_resolve.c) | 完成：版本交集、安装闭包、环检测、AUTO 孤儿清理 |
| 策略管理器 | [pkg_manager.h](../../include/pkg_manager.h)、[pkg_manager.c](../../services/pkg_manager.c) | 完成：`.sfmod` 安装、`.sfi`/`.sflp` 计划、派生依赖 |
| 安装包格式 | [install_package.h](../../include/install_package.h)、[install_package.c](../../services/install_package.c) | 完成：有界解析、双层签名、rootfs 归档校验 |
| 持久化 | `/boot/pkg.db`、`/pkgs/<sha256>.<ext>`，见 [PERSISTENCE.md](PERSISTENCE.md) | 完成：分块 RPC、提交后 GC |
| 命令 | [init_pkg.c](../../services/init_pkg.c) | 完成：`module` / `app` 命令族 |
| Linux 文件树落地 | `/apps/<id>/gen-<n>/root` | 未实现：校验完成后返回 SF_DENIED，等待运行时与私有根 |
| 安装期 A/B 回滚 | 现有单应用更新事务 | 未改动：`app update` 仍走旧更新路径 |

已知边界：v1 的模块候选只来自系统基线与已安装表，不会从目录自动拉取
未安装依赖包；`module start` 只对已登记的运行态槽生效。`app install` 对
`.sflp` 只完成签名、摘要、路径与文件清单校验，不写注册表、不展开文件树。

本文定义 SpiritFoxOS 的模块安装/卸载、应用安装/卸载，
以及应用依赖如何驱动模块的自动安装与自动清理。

三种文件必须先分清：

| 文件 | 角色 | 是否可直接运行 |
| --- | --- | --- |
| `.sfk` | native 应用运行文件 | 是 |
| `.sfi` | native 应用安装包：依赖元数据 + 内嵌 `.sfk` | 否 |
| `.sflp` | Linux 应用安装包：传统文件树 + 文件清单 | 否 |
| `.sfmod` | 模块包 | 作为服务/驱动运行 |

`.sfk` 只是运行文件；安装 native 应用必须使用 `.sfi`。Linux 应用按传统方式
“拆包 → 复制 → 注册”。两者最终都进入同一套应用记录和模块依赖管理。

## 1 现状与缺口

| 现状 | 位置 | 对本设计的影响 |
| --- | --- | --- |
| 模块登记固定 16 槽，依赖是 16 位位图，登记时固定提供者 generation | [manager.h](../../include/manager.h)、[manager.c](../../services/manager.c) | 可复用作“活动模块”状态机，但不能表达 32 个已安装模块、版本约束和安装来源 |
| 依赖只在启动时用位图表达，`sfmod_start` 统一加租约 | [manager.c](../../services/manager.c) | 模块租约记账可沿用；缺少“谁安装了我”的反向引用 |
| `.sfk` 是签名可执行包，但没有“安装包”这一层 | [package.h](../../include/package.h)、[launch_policy.c](../../services/launch_policy.c) | 需要新增 `.sfi` 承载依赖和安装意图，`.sfk` 保持纯运行文件 |
| 包清单没有模块依赖字段 | [manifest_profile.py](../../tools/package/manifest_profile.py) | `.sfi`、`.sflp`、模块清单都需要有界 `requires` |
| native 应用由 `org.spiritfox.native` 运行，relative-v1 导入还要求 `org.spiritfox.posix` | [launch_policy.c](../../services/launch_policy.c) | 这两项作为派生依赖自动加入 |
| Linux 应用规划为 `linux-elf-v1` + `sf-linux.sfmod` | [linux-compat/spec.md](../specs/linux-compat/spec.md) | Linux 安装包需要传统文件树、文件清单和运行时依赖 |
| 持久化卷有 6 个 16 KiB 固定文件；应用更新只有单应用 A/B 槽 | [PERSISTENCE.md](PERSISTENCE.md)、[fat_store.h](../../include/fat_store.h) | 需要新增安装注册表、内容寻址包存储和 Linux 私有根 |
| shell 的 `install` 只处理一个 `/installed.sfk` | [init_shell.c](../../services/init_shell.c) | 新增 `module` / `app` 命令族；旧 `install` 保留为遗留路径 |

## 2 目标与非目标

### 2.1 目标

1. 模块管理器负责模块的登记、依赖、安装、卸载和运行状态编排。
2. 应用管理器负责 native `.sfi` 安装包与 Linux `.sflp` 安装包的安装、卸载、更新和运行入口。
3. `.sfk` 只作为 native 运行文件；不把 `.sfk` 本身当作安装包。
4. 应用安装时，递归安装缺失的依赖模块；已存在且版本满足的模块不重复安装。
5. 应用卸载时，只卸载“因它而自动安装、且没有任何其他依赖者”的模块。
6. 共享依赖、手工安装模块、系统固定模块不能被误删。
7. 所有操作有界、可恢复、root 授权、失败不留半安装状态。
8. 不修改 Core 0；不增加公开内核 ABI；包签名与信任模型不变。

### 2.2 非目标

- 不做网络仓库、在线下载和远程元数据；安装源只来自 bundle 或本地只读包目录。
- 不做同一模块 ID 的多版本并存；一个模块 ID 同时只有一个已安装版本。
- 不做 `Provides`、虚拟包、`Recommends`、`Suggests`、可选依赖、自动升级依赖。
- 不允许直接执行任意磁盘 ELF；Linux 应用也必须是受信任的签名包。
- 不在 v1 做依赖升级时的自动停服/滚动替换；版本冲突先拒绝并给出证据。
- 不在 v1 执行 Linux 安装包的 `preinst/postinst` 任意脚本。
- 不把安装逻辑放进内核，也不新增内核系统调用。

## 3 组件划分

两个“管理器”是两个独立的策略组件，但都链接在 `sf-init` 内，不各自成为进程。

```text
sf-init
  ├─ manager.c                 现有运行时状态机：MOD_*、generation、RES_LEASE
  ├─ sf-modmgr                 模块清单、依赖边、安装/卸载、自动清理
  ├─ sf-appmgr                 应用清单、native/Linux 安装策略、运行编排
  ├─ sf-pkgtxn                 安装事务：计划、提交、回滚、启动时对账
  └─ sf-registry               /boot/pkg.db 的有界编解码

sf-persist
  ├─ sf-pkgstore               内容寻址包存储：/pkgs/<sha256>.*
  └─ sf-approot                Linux 应用私有根：/apps/<app_id>/gen-<n>/
```

为什么不做成两个独立 `.sfmod`：

- 内核只允许 PID 1 执行 `SYS_SPAWN/SYS_KILL`，模块启动、应用装载、租约归属都在
  `sf-init` 内。独立进程拿不到这些权限，只能反向再请求 `sf-init`，形成没有收益的代理层。
- 安装事务需要同时修改模块租约、应用子进程表和注册表；拆进程会引入跨进程两阶段提交。
- 安装只改元数据和包文件，不改内核；没有必须独立进程的隔离收益。

如果未来内核增加“受委托的 spawn 能力”，可以再把两个管理器拆成独立服务；当前保持策略库形态。

## 4 数据模型

### 4.1 模块记录

```c
#define SF_MODULE_INSTALLED_MAX 32u
#define SF_MODULE_DEPS_MAX      8u
#define SF_MODULE_ID_MAX        64u
#define SF_ABI_TAG_MAX          32u

enum { SF_ORIGIN_SYSTEM, SF_ORIGIN_MANUAL, SF_ORIGIN_AUTO };

typedef struct {
    uint16_t provider;              /* 同一快照内的模块索引，加载时重建 */
    uint32_t min_version[3];        /* 含 */
    uint32_t max_version[3];        /* 不含；全 0xffffffff 表示无上界 */
    char     abi[SF_ABI_TAG_MAX];   /* 可空；库模块按 ABI 绑定 */
} SfModuleDep;

typedef struct {
    char        id[SF_MODULE_ID_MAX];
    uint32_t    version[3];
    uint32_t    origin;             /* SYSTEM / MANUAL / AUTO */
    uint32_t    flags;              /* BROKEN 等 */
    uint8_t     digest[32];         /* .sfmod 内容 SHA-256 */
    uint8_t     dep_count;
    SfModuleDep deps[SF_MODULE_DEPS_MAX];
} SfInstalledModule;
```

- `origin=SYSTEM`：随系统镜像/bundle 提供，永久固定，不写入注册表，不能安装或卸载。
- `origin=MANUAL`：用户显式安装；不会因应用卸载被自动清理。
- `origin=AUTO`：为满足其他模块或应用而安装；入边归零后可被清理。
- **运行状态不入注册表**。`ACTIVE/STOPPED/DRAINING` 只存在于 `SfManager`；重启后从
  “已安装但未启动”开始，由启动流程或应用运行按需激活。
- `BROKEN` 只表示包缺失、摘要不符或签名被撤销，不表示运行失败。

### 4.2 应用记录

```c
#define SF_APP_MAX        16u
#define SF_APP_REQS_MAX   16u
#define SF_APP_ID_MAX     64u

enum { SF_APP_KIND_NATIVE, SF_APP_KIND_LINUX };
enum { SF_APP_PAYLOAD_SFK, SF_APP_PAYLOAD_ROOTFS };

typedef struct {
    char        id[SF_APP_ID_MAX];
    uint32_t    version[3];
    uint32_t    kind;               /* NATIVE / LINUX */
    uint32_t    payload;            /* SFK 单文件 / ROOTFS 文件树 */
    uint32_t    generation;         /* ROOTFS 当前代次；SFK 为 0 */
    uint32_t    flags;              /* BROKEN、PRIMARY 等 */
    uint8_t     installer_digest[32]; /* .sfi 或 .sflp */
    uint8_t     runtime_digest[32];   /* .sfk 或 Linux 文件清单 */
    uint8_t     req_count;
    SfModuleDep reqs[SF_APP_REQS_MAX]; /* 模块 ID 索引与版本/ABI 约束 */
} SfInstalledApp;
```

- native：`installer_digest` 指向 `.sfi`，`runtime_digest` 指向内嵌 `.sfk`。
- Linux：`installer_digest` 指向 `.sflp`，`runtime_digest` 指向已安装文件清单。
- 是否正在运行由 `children[SF_MAX_TASKS]` 实时判断，不落盘。

### 4.3 三种文件与安装产物

| 维度 | native `.sfk` | native `.sfi` | Linux `.sflp` |
| --- | --- | --- | --- |
| 角色 | 运行文件 | 安装包 | 安装包 |
| 可否直接运行 | 是 | 否 | 否 |
| 内含 | 代码/数据/签名 | 清单 + 依赖 + 一个 `.sfk` + 签名 | 清单 + 依赖 + 传统文件树归档 + 签名 |
| 安装动作 | 不安装 | 解封装取出 `.sfk`，登记应用和依赖 | 拆包、复制文件、登记文件清单 |
| 已安装产物 | 可由 `run` 直接执行 | `/pkgs/<sha256>.sfk` + 应用记录 | `/apps/<id>/gen-<n>/root` + 文件清单 |
| 卸载 | 不适用 | 删除应用记录、`.sfi` 与 `.sfk` 的无引用副本 | 删除应用记录和整个私有根 |
| 更新 | 不适用 | 新 `.sfi` 带来新 `.sfk`，注册表切换摘要 | 新代次目录，注册表切换代次 |

核心区别：

- **`.sfk` 不做安装**。直接 `run /disk/bin/foo.sfk` 是“未管理运行”，不写注册表、
  不安装依赖模块。
- **native 安装包是 `.sfi`**。它把“应用运行文件”和“安装元数据”分开：`.sfk` 保持
  可执行，`.sfi` 负责依赖、安装意图和版本配对。
- **Linux 安装包是 `.sflp`**。安装就是传统的拆包、复制到私有根、登记文件清单。

### 4.4 依赖边与引用计数

不保存裸计数器，而保存**入边集合**，计数器由边数派生：

```text
module M 的被依赖数 = 引用 M 的已安装模块数 + 引用 M 的已安装应用数
```

这样才能区分“两个应用共享 M”和“同一个应用重复声明 M”。计数器只作为缓存；启动时从
边重建，避免注册表与计数器不一致。

边的唯一性规则：

- 同一个消费者对同一个模块 ID 只保留一条边。
- 应用对模块的依赖边与应用记录同生命周期。
- 模块对模块的依赖边与模块记录同生命周期。
- 删除消费者时先删它的所有出边，再判断提供者是否成为孤儿。

## 5 安装包格式与清单

### 5.1 native `.sfi`

`.sfi` 是独立的签名安装包格式，不与 `.sfk` 共用可执行文件布局：

```text
magic[8] = "SFINST01"
version:u32
header_bytes:u32
manifest_bytes:u32
app_bytes:u32
app_sha256[32]
manifest_sha256[32]
flags:u32
manifest（有界规范 CBOR）
app（完整 .sfk 字节）
signature（Ed25519，覆盖前面全部字节）
```

清单示例：

```json
{
  "app_id": "org.spiritfox.hello",
  "version": "1.0.0",
  "display_name": "Hello",
  "requires": [
    {"module_id": "org.spiritfox.posix", "min_version": "0.1.0", "abi": "libsf-posix-1"}
  ]
}
```

安装时的强制检查：

1. `.sfi` 外层签名有效、用途为 APP、大小在界内。
2. 内嵌 `.sfk` 独立验证签名、类型必须是 APP。
3. `.sfi` 的 `app_id`、`version` 必须与内嵌 `.sfk` 完全一致。
4. `app_sha256` 必须等于内嵌 `.sfk` 的实际摘要。
5. 内嵌物只能是 `.sfk`，不能是模块、另一个 `.sfi` 或 Linux 包。
6. `.sfi` 自身不可执行；装载器只接受 `.sfk`，拒绝把 `.sfi` 当应用运行。
7. 旧包没有 `requires` 时按派生依赖处理。

`.sfi` 的信任链是双重的：安装包签名证明“谁发布了这个安装意图”，内嵌 `.sfk` 签名
证明“实际运行文件受信任”。任一失败都拒绝安装。

### 5.2 Linux `.sflp`

`.sflp` 是传统文件树安装包：

```text
magic[8] = "SFLP0001"
version:u32
manifest_bytes:u32
archive_bytes:u32
archive_sha256[32]
manifest_sha256[32]
flags:u32
manifest（有界规范 CBOR）
archive（文件树归档）
file manifest（路径、类型、权限、大小、SHA-256，受签名覆盖）
signature（Ed25519）
```

清单示例：

```json
{
  "app_id": "org.example.tool",
  "version": "1.0.0",
  "runtime_id": "org.spiritfox.linux",
  "native_profile": "linux-elf-v1",
  "install_layout": "fhs-rootfs",
  "requires": [
    {"module_id": "org.spiritfox.linux", "min_version": "0.1.0"}
  ]
}
```

安装约束：

- `install_layout` 首期只允许 `fhs-rootfs`，归档使用 `/usr`、`/etc`、`/lib` 等传统布局。
- 路径拒绝绝对路径、`..`、NUL、重复项和逃逸符号链接。
- 每个文件按清单校验类型、权限、大小和 SHA-256。
- v1 不执行任意 `preinst/postinst/prerm/postrm`；需要初始化时只接受白名单声明式动作。
- 配置文件落在应用私有根，不做全局 `/etc` 覆盖和 `dpkg` 式 conffile 合并。

### 5.3 依赖字段与派生依赖

模块、`.sfi`、`.sflp` 都允许有界 `requires`：

| 字段 | 限制 |
| --- | --- |
| `requires` | 模块最多 8 项，安装包最多 16 项；必须唯一 `module_id` |
| `module_id` | 1–63 个 ASCII 字符，与现有 `module_id` 规则一致 |
| `min_version` / `max_version` | 三段十进制 `uint32`；`min` 含、`max` 不含；缺省 `max` 无上界 |
| `abi` | 1–31 个 ASCII 字符；可空；库模块必须匹配 |
| 自依赖 | 拒绝 |
| 未知字段 | `--strict-manifest` 下继续拒绝 |

派生依赖由应用管理器从**内嵌 `.sfk` 的签名清单**或 Linux 包清单计算：

| 应用类型 | 判定 | 派生依赖 |
| --- | --- | --- |
| native 静态 | 无 `native_profile` 或 `static-v1` | `org.spiritfox.native` |
| native relative-v1 | `native_profile: relative-v1` 且无导入 | `org.spiritfox.native` |
| native 带导入 | `native_library: org.spiritfox.posix` | `org.spiritfox.native`、`org.spiritfox.posix` |
| Linux | `native_profile: linux-elf-v1` | `org.spiritfox.linux` |

派生依赖与安装包 `requires` 合并、去重；版本约束冲突则安装失败，不自动放宽。
`requires` 是策略声明，不授予任何能力；运行期仍由
[launch_policy.c](../../services/launch_policy.c) 检查签名清单。

### 5.4 需要同步修改的解析层

- `schemas/native-source-v1.schema.json`：增加 `requires` 与安装包字段。
- [manifest_profile.py](../../tools/package/manifest_profile.py)：数量、唯一性、版本和自依赖检查。
- `rust/sfcore/package.rs`：签名 CBOR 清单的有界解析与 `requires` 校验；`package.h`
  增加访问器，避免上层自己解析 CBOR。
- 新增 `.sfi` / `.sflp` 的解析器与打包命令；两者复用现有 Ed25519、SHA-256 和信任存储，
  但不把不可执行安装包伪装成 `.sfk`。
- `.sfk` 清单不强制包含 `requires`；依赖声明属于 `.sfi`/`.sflp`，避免运行文件与安装意图耦合。

## 6 模块管理器

### 6.1 职责边界

模块管理器管**安装态**，现有 `manager.c` 管**运行态**：

| 问题 | 模块管理器 | 现有 `manager.c` |
| --- | --- | --- |
| 模块包在不在磁盘 | 是 | 否 |
| 谁依赖它 | 是 | 否 |
| 安装来源（系统/手工/自动） | 是 | 否 |
| 当前是否 ACTIVE | 查询 | 是 |
| 依赖租约加减 | 通过 `sfmod_*` | 是 |
| generation 绑定 | 查询 | 是 |

### 6.2 安装

```text
module install <包路径>
  1 认证签名、用途必须是 MODULE、kind=1
  2 解析清单：module_id、version、category、requires
  3 查固定模块表：同 ID 已由系统提供 -> SF_DENIED（v1 不允许覆盖系统模块）
  4 查已安装表：
      同 ID 同摘要 -> UNCHANGED
      同 ID 同版本不同摘要 -> SF_DENIED
      同 ID 更高版本 -> SF_DENIED（v1 不降级）
      同 ID 更低版本且满足所有入边约束 -> 允许，但要求当前没有活动依赖者
  5 递归解析 requires，得到“需新增模块集合”
  6 检查容量、版本冲突、依赖环、包摘要、信任撤销
  7 写包到内容存储；提交统一注册表；origin=MANUAL（顶层）
  8 不自动启动模块
```

依赖模块以 `origin=AUTO` 写入；顶层用户请求写 `MANUAL`。如果依赖已在表中且版本满足，
不改来源、不重复写包。

### 6.3 卸载

```text
module remove <id>
  1 必须是已安装、非 SYSTEM、非 pinned
  2 运行态必须是 STOPPED/未登记；ACTIVE 先要求 module stop
  3 入边数必须为 0；否则 SF_DEPENDENCY 并列出依赖者
  4 从注册表删除记录和它的出边
  5 对其每个依赖执行自动清理
  6 提交注册表；最后删除不再被引用的包文件
```

v1 不做级联卸载依赖者。用户可以先卸依赖者，或者由应用管理器在卸载应用时按
“消费者先于提供者”的顺序清理。

### 6.4 启动与停止

- `module start <id>`：从已安装表读取；递归启动未 ACTIVE 的依赖模块；按依赖拓扑登记
  到 `SfManager`，沿用 `sfmod_start` 的 generation 和租约记账。
- `module stop <id>`：走现有 `sfmod_prepare → sfmod_stop`；有活动依赖租约或其他模块依赖时
  返回 `SF_DEPENDENCY`，有应用持有的租约时返回 `SF_BUSY`。
- 应用运行期间，`sf-appmgr` 为每个直接依赖模块调用 `sfmod_acquire(..., RES_LEASE)`，
  在 `app_reap` 时释放。这样 `module stop/remove` 不会拆掉正在运行的应用所依赖的服务。
- 运行槽仍是 16 个；已安装表可以有 32 个。超过 16 个同时 ACTIVE 时返回 `SF_NO_SPACE`，
  v1 不做自动驱逐。

### 6.5 系统固定模块

bundle 内的模块（`org.spiritfox.init`、`org.spiritfox.native`、`org.spiritfox.echo`、
`org.spiritfox.fs.disk`、`org.spiritfox.posix`、驱动等）构成**固定基线**：

- 永远满足依赖检查，登记为 `SYSTEM`，不写入注册表。
- 不能 `module install/remove` 覆盖。
- 如果应用要求的最低版本高于固定基线，安装失败并报告“系统模块版本不足”，
  不自动从磁盘安装同 ID 新版本。
- 新增 Linux 运行时 `org.spiritfox.linux` 也应加入 bundle 基线。

## 7 应用管理器

### 7.1 native：安装 `.sfi`，运行 `.sfk`

```text
app install hello.sfi
  1 认证 .sfi 外层签名；解析清单，payload=SFK
  2 验证内嵌 .sfk：签名、kind=APP、app_id/version 与 .sfi 一致、摘要一致
  3 生成需求集合 = .sfi.requires + 从 .sfk 派生的运行时依赖
  4 调用模块解析器：已安装/系统模块满足则复用；缺失则加入自动安装计划
  5 检查应用容量、模块容量、版本冲突、依赖环、信任撤销、包存储配额
  6 把 .sfi 与内嵌 .sfk 的原始字节写入 /pkgs；两者都按 SHA-256 去重
  7 提交“应用记录 + 新增模块记录 + 新依赖边”的统一注册表
  8 不自动启动任何模块
```

关键点：

- 安装动作**只解封装，不展开文件树**：从 `.sfi` 取出 `.sfk`，不修改 `.sfk` 字节。
- `.sfk` 是运行文件，安装后放在 `/pkgs/<sha256>.sfk`；`app run <id>` 装载的就是它。
- `.sfi` 也保留在 `/pkgs/<sha256>.sfi`，用于重装、依赖诊断和“安装意图”审计。
- `app install hello.sfk` 必须拒绝并提示“请使用 `.sfi` 安装包”；裸 `.sfk` 只能
  `run /disk/bin/hello.sfk` 作为未管理运行。
- 相同安装包摘要重复安装返回 `UNCHANGED`；新版本按 7.4 替换摘要。

### 7.2 Linux：拆包、复制、注册

```text
app install tool.sflp
  1 认证 .sflp 签名；解析清单和文件清单，payload=ROOTFS
  2 生成需求集合（至少包含 org.spiritfox.linux）
  3 调用模块解析器
  4 拆包：把归档解到 /apps/<id>/gen-<n>.tmp/
  5 复制：逐项校验路径、类型、权限、大小和 SHA-256 后写入私有根
  6 注册：写文件清单，提交注册表，记录包摘要、清单摘要和当前代次
  7 不执行任意安装脚本；只执行白名单声明式动作
```

- 安装包归档保留在 `/pkgs/<sha256>.sflp`，作为修复、重装和运行前认证的权威副本。
- 私有根是 `/apps/<id>/gen-<n>/root`；应用看到的 `/usr`、`/etc`、`/lib` 由兼容层映射到
  该根，不会覆盖全局系统目录。
- 卸载删除整个私有根，不会误删其他应用文件。
- 升级时新旧代次短暂并存，注册表切换是提交点；崩溃只留无引用目录，启动时回收。

### 7.3 卸载

```text
app remove <id>
  1 查找应用；有正在运行的子进程 -> SF_BUSY
  2 从注册表删除应用记录和它的所有模块依赖边
  3 执行自动清理闭包（见 8.2）
  4 提交注册表
  5 按 payload 删除载荷：
       SFK     -> 删除 /pkgs 中无引用的 .sfi 与 .sfk
       ROOTFS  -> 删除 /apps/<id>/ 整棵私有根和该应用保留的 .sflp
  6 删除失败只留孤儿，下次启动对账清理
```

自动清理闭包只处理 `origin=AUTO`、入边为 0、非 SYSTEM 的模块。手工安装的模块、
系统模块、仍被其他应用或模块引用的模块都保留。

### 7.4 更新

- 同一 `app_id` 的新版本走 `app update`；版本必须递增，除非显式 `--allow-downgrade`。
- 运行中拒绝更新；先退出应用。
- 依赖集合按“新需求 − 旧需求”增加，按“旧需求 − 新需求”删除；只有整个事务成功后
  才改变应用记录。
- v1 不自动升级已安装的模块。如果新应用要求更高版本模块，而该模块正被其他应用使用，
  返回 `SF_DEPENDENCY` 并列出两个约束。

| 载荷 | 更新动作 | 回退 |
| --- | --- | --- |
| SFK | 写入新 `.sfi` 和新 `.sfk`，注册表切换运行时摘要 | 注册表切回旧 `.sfk` 摘要 |
| ROOTFS | 解包新代次目录，注册表切换当前代次，成功后删除旧代次 | 注册表切回旧代次 |

- 现有 `/installed.sfk` 的 A/B 健康确认与回退继续保留，作为主应用的遗留激活协议。
- native 的 A/B 天然对应“旧 `.sfk` 摘要 + 新 `.sfk` 摘要”，不需要额外解包槽。
- Linux 首期更新不做健康确认，只做注册表代次切换。

### 7.5 运行

```text
app run <id> [args]
  1 查应用记录；BROKEN -> SF_BAD_FORMAT
  2 对每个直接依赖：已安装 -> 启动（若未 ACTIVE）-> 取得 RES_LEASE
  3 按 payload/kind 选择装载路径：
       SFK    -> 认证 /pkgs 中的 .sfk，交给现有 sf-native + 可选 sf-libsf 路径
       ROOTFS -> 认证 .sflp 与文件清单，sf-linux 以私有根作为来宾 /
  4 子进程退出时释放应用持有的模块租约
```

- native 应用运行的是 `.sfi` 内嵌、安装时保存的 `.sfk`；不存在“安装产物”与“运行文件”
  不是同一份字节的问题。
- Linux 应用运行的是解包后的私有根；兼容层把来宾绝对路径映射到该根。
- 应用管理器不信任注册表里的摘要作为“已认证”的证据；每次运行仍重新验证签名和清单。
- 直接 `run foo.sfk` 仍然可用，但不查注册表、不安装模块，属于未管理运行。

### 7.6 遗留路径

- `run installed` 继续映射到 `/installed.sfk`。
- 现有 `install /disk/bin/foo.sfk` 保留为旧 A/B 原型路径，不进入新应用管理器。
- 新管理器只接受 `.sfi` 与 `.sflp`；两者不会互相冒充，`.sfk` 也不会被当成安装包。
- `modules` 命令保留，显示运行态；新增 `module list` 显示安装态。

## 8 依赖解析

### 8.1 安装闭包

```text
resolve_install(requirements, inventory, repository):
  plan = {}
  constraints = {}                  # module_id -> 合并后的 [min, max)
  visit(req):
    constraints[req.id] = intersect(constraints[req.id], req.range)
    if constraints 为空: fail CONFLICT
    if installed(req.id) 或 system(req.id):
      if version 满足 constraints: return
      if installed 且可升级且没有活动依赖者: 加入 plan.upgrade
      else: fail DEPENDENCY（附两个约束来源）
    candidate = repository.find(req.id, constraints)
    if 没有 candidate: fail DEPENDENCY
    plan.add(candidate)
    for dep in candidate.requires: visit(dep)
  for req in requirements: visit(req)
  if has_cycle(plan + inventory): fail DEPENDENCY（附环）
  topo_sort(plan)
  check_capacity()
  return plan
```

- 每个模块 ID 只选一个版本；所有约束取交集。
- 已安装且满足约束的模块直接复用，不写包、不改来源。
- 依赖环在提交前拒绝，报告 `A>B>A`。
- 解析是纯函数，可脱离磁盘和进程做宿主测试。

### 8.2 卸载自动清理闭包

```text
collect_orphans(inventory):
  queue = [m for m in inventory if m.origin==AUTO and refs(m)==0 and !system(m)]
  removed = []
  while queue not empty:
    m = queue.pop()
    removed.append(m)
    for dep in m.deps:
      remove_edge(m -> dep)
      if dep.origin==AUTO and refs(dep)==0 and !system(dep):
        queue.push(dep)
  return reverse_topo(removed)     # 消费者先于提供者
```

| 场景 | 操作 | 结果 |
| --- | --- | --- |
| A、B 都依赖 M，M 为 AUTO | 卸载 A | M 保留（入边还有 B） |
| A、B 都依赖 M，M 为 AUTO | 再卸载 B | M 入边为 0，M 被清理 |
| A 依赖 M，M 依赖 N；N 也被 B 依赖 | 卸载 A | M 被清理；N 保留（B 仍依赖） |
| M 由用户手工安装，A 也依赖 M | 卸载 A | M 保留（MANUAL） |
| M 是系统模块 | 任何卸载 | 永不删除 |

### 8.3 失败语义

| 情况 | 返回 |
| --- | --- |
| 缺模块且无可安装候选 | `SF_DEPENDENCY` |
| 多个约束无交集 | `SF_DEPENDENCY`，附带两个约束来源 |
| 依赖环 | `SF_DEPENDENCY`，附带环 |
| 模块/应用表满、包存储配额满 | `SF_NO_SPACE` |
| 目标正在运行、活动依赖未释放 | `SF_BUSY` |
| 目标是系统模块或 pinned | `SF_DENIED` |
| 包摘要/签名/信任失败 | `SF_BAD_FORMAT` / `SF_BAD_SIGNATURE` / `SF_REVOKED` |
| 注册表损坏 | `SF_BAD_FORMAT`，进入降级模式 |
| 写盘结果不确定 | `SF_COMMIT_UNCERTAIN`，锁定安装/卸载直到重启 |

## 9 事务与恢复

### 9.1 提交顺序

采用“内容寻址包 + 单注册表最后提交”：

1. 认证并解析所有新包；`.sfi` 校验内外两层签名，`.sflp` 校验清单和路径边界；
2. 计算完整计划（新增/删除模块、应用、边）；
3. `.sfi`、`.sfk`、`.sflp` 和 `.sfmod` 按 `sha256` 写入 `/pkgs`，写完整后 flush；
4. Linux 应用解包到 `/apps/<id>/gen-<n>.tmp/`，逐项校验后发布为正式代次目录；
5. 序列化新的 `/boot/pkg.db`；
6. 通过 `sf_fat_store_commit` 提交注册表（单文件、带 generation 与 SHA-256 清单）；
7. 回复成功；
8. 删除卸载产生的无引用包文件、旧代次目录和无引用私有根（失败只留孤儿）。

崩溃分析：

| 崩溃点 | 结果 |
| --- | --- |
| 写包中 | 注册表未变；残留文件因无引用，启动时被 GC |
| Linux 拆包/复制中 | 注册表未变；临时目录无引用，启动时被 GC |
| 包写完、注册表未提交 | 同上；旧状态完整 |
| 注册表提交中/后不确定 | 返回 `SF_COMMIT_UNCERTAIN`，锁定写操作；启动时按清单校验 |
| 注册表提交后删除旧载荷前 | 注册表已生效；残留文件/旧代次下次 GC |

不依赖 FAT32 的原子 rename；包文件名就是摘要，写入后内容可自校验。Linux 代次目录
以“注册表指向”为提交点，目录本身不需要原子改名。

### 9.2 启动对账

1. 挂载持久卷，读取 `/boot/pkg.db`，校验 magic、版本、长度、条目边界和 SHA-256。
2. 重建模块/应用表与依赖边；检查引用存在、无环、无重复 ID、版本合法。
3. 扫描 `/pkgs`：删除注册表未引用的文件；对引用但缺失/摘要不符的条目标记 `BROKEN`。
4. 扫描 `/apps`：删除没有应用记录引用的代次目录；检查当前代次和文件清单；
   缺失或摘要不符的 Linux 应用标记 `BROKEN`。
5. 固定模块基线始终可用；损坏的注册表不阻止基础系统启动，但禁用安装/卸载和持久应用运行。
6. 不自动启动可选模块；只启动现有启动流程要求的系统服务。

### 9.3 与现有持久化状态机的关系

- `/boot/pkg.db` 是新的固定文件；`/boot/current`、`/boot/revoked`、`/slots/*` 保持。
- `sf_fat_store_commit` 仍是唯一提交点；`pkg.db` 与 A/B 槽共享 generation 语义。
- 出现 `SF_COMMIT_UNCERTAIN` 时，安装/卸载与 `sf_persist_install` 一样失败关闭。
- 磁盘整体回放仍不在防护范围内，与现有 `PERSISTENCE.md` 的限制一致。

## 10 存储布局与容量

### 10.1 注册表

`/boot/pkg.db` 放在现有固定文件存储中，新增一个固定文件：

- `SF_FAT_STORE_FILES` 从 5 增至 6；`/boot/gen` 清单条目数随之允许 6。
- 文件上限仍为 16 KiB。

容量预算：

| 内容 | 大小 |
| --- | --- |
| 头（magic、版本、generation、计数、保留） | 32 B |
| 模块记录（ID 64 + 版本 12 + 标志 4 + 摘要 32 + 8 条依赖约 112） | 约 226 B × 32 = 7.2 KiB |
| 应用记录（ID 64 + 版本 12 + 类型/载荷/代次/标志 16 + 两个摘要 64 + 16 条需求约 224） | 约 374 B × 16 = 6.0 KiB |
| 合计 | 约 13.2 KiB < 16 KiB |

v1 固定上限：**32 个已安装模块、16 个已安装应用、每模块 8 条依赖、每应用 16 条需求**。
超过返回 `SF_NO_SPACE`，不部分提交。扩容需要把固定文件上限提升到 32 KiB，或扩持久卷，
二者单独评审。

注册表内的模块/依赖索引只在本次快照内有效；加载时重建 ID→索引映射，提交时重新编号。

### 10.2 包与应用根存储

```text
/persist/pkgs/<sha256>.sfmod    模块包
/persist/pkgs/<sha256>.sfi      native 安装包
/persist/pkgs/<sha256>.sfk      native 运行文件
/persist/pkgs/<sha256>.sflp     Linux 安装包
/persist/apps/<app_id>/gen-<n>/manifest   文件清单
/persist/apps/<app_id>/gen-<n>/root/...   解包后的传统目录树
```

- 通过 `sf-persist` 的新 RPC 访问，`sf-init` 不直接操作 FAT32。
- native 安装会同时保留 `.sfi` 与 `.sfk`；两者都可按摘要去重和 GC。
- Linux 安装同时占用 `.sflp` 与解包后的私有根，配额必须把两者相加。
- 单包上限：`.sfk` 沿用 `SF_IMAGE_MAX` 8 MiB；模块建议 256 KiB；`.sflp` 首期建议 32 MiB。
- 总配额建议 48 MiB（64 MiB 持久卷减去元数据与保留空间）；超限 `SF_NO_SPACE`。
- 包文件不是信任根：每次装载仍验证签名；摘要只用于完整性检查和 GC。

建议的 RPC（有界消息，只有 `sf-init` 可调用）：

| 操作 | 语义 |
| --- | --- |
| `OP_PKG_PUT_BEGIN` | 声明摘要、总长度，创建写事务 |
| `OP_PKG_PUT_CHUNK` | 4 KiB 分块写入 |
| `OP_PKG_PUT_FINISH` | 校验长度/摘要后落盘 |
| `OP_PKG_GET` | 按摘要分块读取 |
| `OP_PKG_DELETE` | 删除无引用包 |
| `OP_PKG_STAT` / `OP_PKG_LIST` | 启动对账与诊断 |
| `OP_ROOT_PUT_FILE` | 按相对路径写入一个已校验的树文件 |
| `OP_ROOT_MKDIR` / `OP_ROOT_SYMLINK` | 创建目录/受控符号链接 |
| `OP_ROOT_DELETE_TREE` | 删除应用私有根或旧代次 |
| `OP_ROOT_STAT` / `OP_ROOT_LIST` | 启动对账、配额与诊断 |

### 10.3 容量分级

| 场景 | 存储要求 |
| --- | --- |
| 只装 native `.sfi` + 模块 | 现有 64 MiB 持久卷可用 `/pkgs` 配额承载 |
| 安装 Linux `.sflp` | 需要可写应用卷；建议至少 256 MiB，并允许归档与解包树并存 |

Linux 文件树安装不能塞进现有 5 × 16 KiB 固定文件模型，也不能在 64 MiB 卷上承诺
可用的多应用容量。因此把“可写应用卷”作为 P3 的明确前置条件。

### 10.4 与单应用 A/B 的边界

- 现有 `/slots/a.sfk`、`/slots/b.sfk` 继续服务旧 `install` 路径与健康确认。
- 新 native 安装走 `/pkgs` 的 `.sfi` + `.sfk`；A/B 可以映射为“旧 `.sfk` 摘要 + 新 `.sfk` 摘要”。
- 非主 native 应用使用 `/pkgs` 直接安装，不做健康确认。
- Linux 应用使用 `/apps/<id>/gen-<n>` 代次目录更新与回退，不复用 `.sfk` 的 A/B 槽。
- `pkg.db` 只记录安装意图、摘要和当前代次，不是签名证明。

## 11 命令与接口

### 11.1 命令

```text
module list                 # 已安装模块：ID、版本、来源、运行态、依赖数
module info <id>            # 记录、依赖、反向依赖、包摘要、运行态
module install <包>         # .sfmod，手工安装，origin=MANUAL
module remove <id>          # 受反向依赖和运行态约束
module start|stop <id>      # 运行态编排
module autoremove           # 显式执行一次孤儿清理

app list                    # 已安装应用：ID、版本、类型、运行态
app info <id>               # 安装包摘要、运行摘要、需求、依赖的模块
app install <包.sfi>        # native：解封装 + 登记
app install <包.sflp>       # Linux：拆包 + 复制 + 注册
app remove <id>             # 卸载并自动清理孤儿模块
app update <包>             # 升级（v1 不自动升级模块）
app run <id> [args]         # 启动并持有模块租约
app doctor                  # 检查 BROKEN、孤儿包、注册表异常
```

兼容别名与边界：

- `modules` 保持现有输出，显示运行态。
- `run /disk/bin/foo.sfk` 仍是未管理运行，不安装依赖模块，不写注册表。
- `install <包.sfk>` 保留为旧 A/B 原型路径；新应用管理器不接受裸 `.sfk` 作为安装包。
- `run installed` 不变。
- 安装/卸载/更新只允许 root 会话，沿用现有 `console_policy` 命令门。

### 11.2 内部接口

```c
/* 纯解析：不读写磁盘，宿主可测。 */
int sf_pkg_resolve_install(const SfPkgInventory *, const SfModuleReq *, unsigned,
                           SfPkgPlan *);

/* 两个管理器分别构建计划，事务层统一提交。 */
int sf_modmgr_plan_install(SfPkgState *, const char *path, uint32_t origin, SfPkgPlan *);
int sf_modmgr_plan_remove (SfPkgState *, const char *id, SfPkgPlan *);
int sf_appmgr_plan_install(SfPkgState *, const char *path, SfPkgPlan *);
int sf_appmgr_plan_remove (SfPkgState *, const char *id, SfPkgPlan *);
int sf_appmgr_plan_update (SfPkgState *, const char *path, SfPkgPlan *);

/* 提交：写包/解包 -> 提交 pkg.db -> 应用内存表。失败不改内存表。 */
int sf_pkgtxn_commit(SfPkgState *, SfPkgPlan *, SfPkgResult *);
void sf_pkgtxn_abort(SfPkgPlan *);
```

`SfPkgPlan` 只包含有界数组（新增/删除的模块、应用、边、包摘要、Linux 代次），
不包含指针或动态内存。计划可反复检查；提交后释放。

## 12 安全与权限

1. **双重签名**：`.sfi` 外层签名 + 内嵌 `.sfk` 签名；`.sflp` 签名覆盖清单、归档和文件清单。
2. **类型匹配**：模块管理器只接受 `.sfmod`；应用管理器只接受 `.sfi`/`.sflp`；
   文件扩展名不作为类型证明，必须解析 magic、kind 和 profile。
3. **不可执行安装包**：`.sfi`/`.sflp` 不能进入 launcher；`.sfk` 不能作为安装包。
4. **依赖元数据受签名保护**：`requires` 在签名清单内，本地注册表不能引入任意模块。
5. **撤销传播**：任一依赖模块签名者被撤销，应用标记 `BROKEN`，启动返回 `SF_REVOKED`。
6. **无能力提升**：安装模块不会授予设备、目录或网络能力；运行期仍按 `launch_policy` 检查。
7. **路径边界**：`.sflp` 拒绝绝对路径、`..`、NUL、重复项和逃逸符号链接。
8. **无安装脚本**：v1 不执行任意 root 脚本，只接受白名单声明式动作。
9. **root 门**：安装/卸载是管理员命令；普通会话只读查询。
10. **失败关闭**：注册表损坏、摘要不符、提交不确定时禁用写操作，不猜测修复。

## 13 实施阶段

| 阶段 | 内容 | 验收 |
| --- | --- | --- |
| P0 契约 | `.sfi`/`.sflp` 格式、`requires` schema、manifest_profile、Rust CBOR 解析、`pkg.db` 格式 | 旧 `.sfk`/`.sfmod` 不受影响；格式边界负例；内外签名校验 |
| P1 模块管理器 | 安装表、依赖边、解析器、`/boot/pkg.db`、包存储 RPC、`module` 命令 | 安装/卸载模块、重启持久化、系统模块拒绝覆盖、共享依赖不误删 |
| P2 native 应用 | `.sfi` 解封装、内嵌 `.sfk` 校验、应用表、`app install/remove/run`、模块租约 | 裸 `.sfk` 安装被拒；安装自动装模块；卸载保留共享/手工/系统模块 |
| P3 Linux 应用 | `.sflp` 拆包/复制/注册、私有根、文件清单、`org.spiritfox.linux` 依赖、可写应用卷 | 文件树安装/卸载/运行；路径逃逸拒绝；缺运行时明确失败 |
| P4 运维与扩容 | 更新、`app doctor`、孤儿 GC、容量诊断、A/B 衔接 | 版本冲突报告、崩溃恢复、注册表/包损坏降级 |

每阶段门禁：

- `-Wall -Wextra -Werror` 零告警。
- 宿主测试覆盖纯解析、表编解码、失败不部分提交。
- QEMU 覆盖安装 → 重启 → 运行 → 卸载 → 重启。
- 不修改 Core 0 与公开 ABI；安装包格式只追加。
- 文档同步，足迹基线显式更新。

## 14 测试矩阵

| 层次 | 用例 |
| --- | --- |
| 格式 | `.sfi` 内外签名、app_id/version 不一致、摘要不符、内嵌模块/嵌套 `.sfi` 拒绝 |
| 格式 | `.sflp` 绝对路径、`..`、重复项、符号链接逃逸、脚本字段拒绝 |
| 宿主解析 | 菱形依赖、链式依赖、共享依赖、版本交集、无解冲突、自依赖、环、容量满 |
| 宿主卸载 | AUTO 归零清理、MANUAL 保留、SYSTEM 保留、消费者先于提供者、失败不扣减 |
| 注册表 | 编码/解码往返、损坏 magic/长度/索引、引用不存在、重复 ID、摘要不符 |
| 事务 | 写包失败、拆包失败、注册表提交失败、提交不确定、崩溃点注入、孤儿 GC |
| QEMU native | `.sfi` 安装自动装 2 个模块；卸载 A 保留共享 M；卸载最后一个应用删除 M；重启持久化 |
| QEMU Linux | `.sflp` 拆包复制注册；缺 `org.spiritfox.linux` 拒绝；文件清单校验；卸载删私有根 |
| 权限 | 非 root 安装/卸载拒绝；系统模块拒绝卸载；运行中应用拒绝卸载 |
| 安全 | 篡改安装包、撤销签名者、伪造注册表、摘要不符、路径穿越全部失败关闭 |

## 15 风险与未决项

| 编号 | 风险 | 处理 |
| --- | --- | --- |
| R1 | 现有持久化存储放不下多应用包 | P1 实现内容寻址存储与配额；不足明确 `SF_NO_SPACE` |
| R2 | 运行槽只有 16，已安装表 32 | v1 超限报错，不驱逐；后续评估动态停止空闲模块 |
| R3 | 固定模块与磁盘模块同 ID | v1 拒绝覆盖固定模块，避免运行期来源歧义 |
| R4 | 单应用 A/B 与多应用注册表两套状态 | 旧 `install` 保留，新 `.sfi` 走注册表；P4 再统一 |
| R5 | 依赖升级需要停服 | v1 不自动升级依赖；冲突时报告，由用户显式处理 |
| R6 | FAT32 无原子 rename | 包先写、注册表最后提交、启动 GC；不承诺硬件级断电原子性 |
| R7 | `sf-init` 静态足迹增加 | 注册表与解析表有界；纳入足迹基线，超 5% 需说明 |
| R8 | Linux 文件树运行期完整性 | 运行前校验归档、清单和映射文件；数据文件打开时校验；后续引入整树摘要 |
| R9 | Linux 应用容量与磁盘占用 | 归档与解包树并存；P3 要求可写应用卷，配额按两者相加 |
| R10 | 安装脚本带来提权面 | v1 不执行任意脚本，只支持白名单声明式动作 |
