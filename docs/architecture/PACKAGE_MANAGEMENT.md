# 模块管理器与应用管理器

状态：设计提案（未实现）。本文定义 SpiritFoxOS 的模块安装/卸载与应用安装/卸载语义，
以及应用依赖如何驱动模块的自动安装与自动清理。实现必须保持现有签名包、信任策略、
能力模型和 Core 0 边界不变。

## 1 现状与缺口

当前系统已经有一套**运行时模块状态机**，但没有**安装清单**，两者不能混为一谈。

| 现状 | 位置 | 对本设计的影响 |
| --- | --- | --- |
| 模块登记固定 16 槽，依赖是 16 位位图，登记时固定提供者 generation | [manager.h](../../include/manager.h)、[manager.c](../../services/manager.c) | 可复用作“活动模块”的状态机，但不能表达 32 个已安装模块、版本约束和安装来源 |
| 依赖只在启动时用位图表达，`sfmod_start` 统一加租约 | [manager.c](../../services/manager.c) | 模块之间的租约记账可直接沿用；缺少“谁安装了我”的反向引用 |
| 包清单有 `module_id`、`app_id`、`runtime_id`、`native_library` 等字段，但没有模块依赖字段 | [package.h](../../include/package.h)、[manifest_profile.py](../../tools/package/manifest_profile.py) | 必须新增有界 `requires` 字段，否则应用管理器无法知道要装哪些模块 |
| native 应用由 `org.spiritfox.native` 运行，relative-v1 导入还要求 `org.spiritfox.posix`（`sf-libsf.sfmod`） | [launch_policy.c](../../services/launch_policy.c) | 这两项应作为**派生依赖**自动加入，不能只依赖作者手写 |
| Linux 应用规划为 `linux-elf-v1` + `sf-linux.sfmod` | [linux-compat/spec.md](../specs/linux-compat/spec.md) | 应用管理器需要区分 native/Linux 两种类型，并把 `org.spiritfox.linux` 作为运行时依赖 |
| 持久化卷只有 5 个固定文件，每个 16 KiB；应用更新只有单应用 A/B 槽 | [PERSISTENCE.md](PERSISTENCE.md)、[fat_store.h](../../include/fat_store.h) | 当前存储放不下多应用/多模块包，必须增加有界包存储与安装清单 |
| shell 的 `install` 只处理一个 `/installed.sfk` | [init_shell.c](../../services/init_shell.c) | 需要新的 `module` / `app` 命令族，旧的 `install` 作为兼容别名 |

结论：本设计新增**安装层**，保留现有**运行层**。安装层决定“磁盘上有哪些模块/应用、
谁依赖谁”；运行层继续决定“哪些模块正在运行、租约是否平衡”。

## 2 目标与非目标

### 2.1 目标

1. 模块管理器负责模块的登记、依赖、安装、卸载和运行状态编排。
2. 应用管理器负责 native `.sfk` 与 Linux 应用的安装、卸载、更新和运行入口。
3. 应用安装时，递归安装缺失的依赖模块；已存在且版本满足的模块不重复安装。
4. 应用卸载时，只卸载“因它而自动安装、且没有任何其他依赖者”的模块。
5. 共享依赖、手工安装模块、系统固定模块不能被误删。
6. 所有操作有界、可恢复、root 授权、失败不留半安装状态。
7. 不修改 Core 0；不增加公开内核 ABI；包签名与信任模型不变。

### 2.2 非目标

- 不做网络仓库、在线下载和远程元数据；安装源只来自 bundle 或本地只读包目录。
- 不做同一模块 ID 的多版本并存；一个模块 ID 同时只有一个已安装版本。
- 不做 `Provides`、虚拟包、`Recommends`、`Suggests`、可选依赖、自动升级依赖。
- 不允许直接执行任意磁盘 ELF；Linux 应用也必须是受信任的签名包。
- 不在 v1 做依赖升级时的自动停服/滚动替换；版本冲突先拒绝并给出证据。
- 不把安装逻辑放进内核，也不新增内核系统调用。

## 3 组件划分

两个“管理器”是两个独立的策略组件，但仍然链接在 `sf-init` 内，不各自成为进程。

```text
sf-init
  ├─ manager.c                 现有运行时状态机：MOD_*、generation、RES_LEASE
  ├─ sf-modmgr                 模块清单、依赖边、安装/卸载、自动清理
  ├─ sf-appmgr                 应用清单、类型识别、安装/卸载/运行编排
  ├─ sf-pkgtxn                 安装事务：计划、提交、回滚、启动时对账
  └─ sf-registry               /boot/pkg.db 的有界编解码

sf-persist
  ├─ sf-pkgstore               内容寻址包存储：/pkgs/<sha256>.pkg
  └─ sf-approot                Linux 应用私有根：/apps/<app_id>/gen-<n>/
```

为什么不做成两个独立 `.sfmod`：

- 内核只允许 PID 1 执行 `SYS_SPAWN/SYS_KILL`，模块启动、应用装载、租约归属都在
  `sf-init` 内。独立进程拿不到这些权限，只能反向再请求 `sf-init`，形成没有收益的代理层。
- 安装事务需要同时修改模块租约、应用子进程表和注册表；拆进程会引入跨进程两阶段提交。
- 安装只改元数据和包文件，不改内核；没有必须独立进程的隔离收益。

如果未来内核增加“受委托的 spawn 能力”，可以再把 `sf-modmgr`/`sf-appmgr` 拆成独立服务；
在此之前保持策略库形态。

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
    uint32_t    flags;              /* BROKEN、DIGEST_PENDING 等 */
    uint8_t     digest[32];         /* 包内容 SHA-256 */
    uint8_t     dep_count;
    SfModuleDep deps[SF_MODULE_DEPS_MAX];
} SfInstalledModule;
```

- `origin=SYSTEM` 表示随系统镜像/bundle 提供，永久固定，不写入注册表，也不能被安装或卸载。
- `origin=MANUAL` 表示用户显式安装的模块；不会因应用卸载被自动清理。
- `origin=AUTO` 表示为了满足其他模块或应用而自动安装；入边归零后可被清理。
- **运行状态不入注册表**。`ACTIVE/STOPPED/DRAINING` 只存在于 `SfManager`；重启后所有模块
  从“已安装但未启动”开始，由启动流程或应用运行按需激活。
- `BROKEN` 只表示包缺失、摘要不符或签名被撤销；不表示运行失败。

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
    uint8_t     digest[32];         /* SFK 文件摘要或 Linux 包摘要 */
    uint8_t     manifest_digest[32];/* ROOTFS 文件清单摘要；SFK 全 0 */
    uint8_t     req_count;
    SfModuleDep reqs[SF_APP_REQS_MAX]; /* 只存模块 ID 索引与版本/ABI 约束 */
} SfInstalledApp;
```

`payload` 是应用安装方式的核心区分：

- `SF_APP_PAYLOAD_SFK`：native 应用。`.sfk` 本身既是运行文件，也是安装包；安装不拆包，
  只登记并保存原始字节。
- `SF_APP_PAYLOAD_ROOTFS`：Linux 应用。安装包携带传统目录树，安装时解包到应用私有根，
  注册表只保存当前代次和文件清单摘要，不保存逐文件列表。

应用记录只描述“已安装”。是否正在运行由 `children[SF_MAX_TASKS]` 实时判断，不落盘；
因此卸载时“应用是否正在运行”不会因为崩溃恢复而误判。

### 4.3 应用载荷模型

| 维度 | native `.sfk` | Linux 应用 |
| --- | --- | --- |
| 安装包是什么 | 就是可运行的 `.sfk` 文件 | 带 rootfs 归档的签名包 |
| `app install` 做什么 | 认证、登记、把原始 `.sfk` 复制进 `/pkgs` | 认证、解包到 `/apps/<id>/gen-<n>/root`、登记文件清单 |
| 是否解包 | 否 | 是 |
| 已安装文件 | `/pkgs/<sha256>.sfk` | `/apps/<id>/gen-<n>/root/{usr,etc,lib,...}` |
| 文件清单 | 不需要 | 需要，单独存放，用于更新、校验和诊断 |
| 卸载 | 删除应用记录，再删除无引用 `.sfk` | 删除应用记录和整个私有根目录 |
| 更新 | 替换摘要；旧/新 `.sfk` 可并存，天然支持 A/B 回退 | 解包新代次目录，注册表切换代次，最后删除旧代次 |
| 安装脚本 | 不存在 | v1 不执行任意脚本；只接受声明式动作 |
| 运行入口 | 现有 launcher 直接装载该 `.sfk` | `sf-linux` 以应用私有根作为来宾 `/` 装载 |

#### native `.sfk`：文件即应用，也是安装包

- 签名清单就是安装元数据；不存在“外层安装包 + 内层程序”两层结构。
- `app install foo.sfk` 不生成新文件、不展开目录、不改写二进制，只做：
  认证 → 计算模块依赖 → 解析并安装缺失模块 → 把**原始字节**写入内容存储 → 登记应用记录。
- `run /disk/bin/foo.sfk` 仍然可以运行未安装的应用；这种运行是“未管理运行”，
  不写注册表、不自动安装依赖模块。只有 `app install` 后的应用才进入依赖管理。
- 因为安装包就是运行文件，卸载不需要文件清单；更新也不需要解包事务。旧摘要与新摘要
  可同时保留，现有 A/B 健康确认与回退可以直接作用在这两个不可变文件上。
- 模块依赖来自签名清单的 `requires` 和派生依赖；安装 `.sfk` 本身不会产生任何
  文件系统副作用。

#### Linux 应用：传统文件树安装

- 安装包沿用签名容器与信任链，但载荷是**传统目录树归档**，包含 `/usr`、`/etc`、`/lib`
  等布局以及一个受签名的文件清单。
- 安装时解包到每个应用私有的 `root` 目录，而不是直接覆盖全局 `/usr`。兼容层把来宾
  绝对路径映射到该私有根，应用看到的仍是传统 Linux 目录结构。
- 这样既保留了传统安装语义（文件树、库、配置、数据文件），又避免多个应用争抢全局
  路径；卸载可以整目录删除，不会遗留不属于自己的文件。
- 文件清单单独存放，不塞进 16 KiB 注册表；注册表只记录清单摘要和当前代次。
- v1 不执行 `postinst/preinst` 等任意 root 脚本；需要初始化时只支持清单里的声明式动作，
  由安装器解释执行，避免安装包获得任意权限。
- Linux 应用需要可写文件系统卷。当前 `/persist` 只有 64 MiB 且是固定文件存储，
  Linux 应用安装必须先扩展出可写应用卷（见 10.3），这是该能力的硬前置条件。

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

## 5 清单扩展

### 5.1 新增字段

模块和应用的源清单都允许一个可选数组：

```json
{
  "requires": [
    {
      "module_id": "org.spiritfox.posix",
      "min_version": "0.1.0",
      "max_version": "1.0.0",
      "abi": "libsf-posix-1"
    }
  ]
}
```

边界：

| 字段 | 限制 |
| --- | --- |
| `requires` | 模块最多 8 项，应用最多 16 项；必须唯一 `module_id` |
| `module_id` | 1–63 个 ASCII 字符，与现有 `module_id` 规则一致 |
| `min_version` / `max_version` | 三段十进制 `uint32`；`min` 含、`max` 不含；缺省 `max` 为无上界 |
| `abi` | 1–31 个 ASCII 字符；可空；库模块必须匹配 |
| 自依赖 | 拒绝 |
| 未知字段 | `--strict-manifest` 下继续拒绝 |

清单里的 `requires` 是**策略声明**，不是能力授权。安装成功不会给应用增加任何
`namespace.read`、`namespace.write` 或设备能力；这些仍由运行期
[launch_policy.c](../../services/launch_policy.c) 按签名清单检查。

### 5.2 派生依赖

作者不写也必须满足的依赖，由应用管理器在安装时从签名清单字段派生：

| 应用类型 | 判定 | 派生依赖 |
| --- | --- | --- |
| native 静态 | 无 `native_profile` 或 `static-v1` | `org.spiritfox.native` |
| native relative-v1 | `native_profile: relative-v1` 且无导入 | `org.spiritfox.native` |
| native 带导入 | `native_library: org.spiritfox.posix` | `org.spiritfox.native`、`org.spiritfox.posix` |
| Linux | `native_profile: linux-elf-v1` | `org.spiritfox.linux` |

派生依赖与作者 `requires` 合并、去重；如果作者手写的版本约束与派生约束冲突，
安装直接失败，不自动放宽。

Linux 应用的 `libc.so`、`libm.so` 等首期**随应用包内嵌**（见 Linux 兼容规划的 S8），
不拆成独立模块依赖；应用管理器只要求 `org.spiritfox.linux` 运行时模块存在。
若未来库拆成独立签名包，再把它们建模为 `requires`，不需要改应用管理器的事务框架。

### 5.3 需要同步修改的解析层

- `schemas/native-source-v1.schema.json`：增加 `requires` 的模块/应用两套分支。
- [manifest_profile.py](../../tools/package/manifest_profile.py)：增加数量、唯一性、版本和自依赖检查。
- `rust/sfcore/package.rs`：签名 CBOR 清单的有界解析与 `requires` 校验；`package.h` 增加
  访问器，例如 `sf_manifest_requires()`，避免上层自己解析 CBOR。
- 旧包没有 `requires` 时按“只有派生依赖”处理，保持兼容。

### 5.4 两种应用的安装元数据

native `.sfk` 不需要额外安装字段：签名容器本身就是安装包，`app_id`、`version`、
`runtime_id`、`native_library` 和 `requires` 已经足够。

Linux 应用额外声明安装布局：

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

约束：

- `install_layout` 首期只允许 `fhs-rootfs`，表示归档内使用 `/usr`、`/etc`、`/lib` 等传统布局。
- 归档与文件清单由打包器生成并纳入签名；作者不能自行提供 `file_list` 或 `rva` 等内部字段。
- 文件清单记录相对路径、类型、权限和 SHA-256；路径拒绝绝对路径、`..`、NUL 和重复项。
- 配置文件不直接覆盖全局 `/etc`，而是落在应用私有根；升级默认替换整个代次，用户数据放到
  独立数据目录，不做 `dpkg` 式 conffile 合并。
- v1 不支持 `preinst/postinst/prerm/postrm` 脚本；需要初始化时用白名单声明式动作，
  例如创建空数据目录，由安装器在受限范围内执行。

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

v1 **不做级联卸载依赖者**。`module remove A` 不会顺带删除“依赖 A 的自动模块 B”；
它只会拒绝并列出 B。用户可以先卸 B，或者应用管理器在卸载应用时按“消费者先于提供者”
的顺序清理。

### 6.4 启动与停止

- `module start <id>`：从已安装表读取；递归启动未 ACTIVE 的依赖模块；按依赖拓扑登记
  到 `SfManager`，沿用 `sfmod_start` 的 generation 和租约记账。
- `module stop <id>`：走现有 `sfmod_prepare → sfmod_stop`；有活动依赖租约或其他模块依赖时
  返回 `SF_DEPENDENCY`，有应用持有的租约时返回 `SF_BUSY`。
- 应用运行期间的模块租约：`sf-appmgr` 在启动应用时为每个直接依赖模块调用
  `sfmod_acquire(..., RES_LEASE)`，在 `app_reap` 时释放。这样 `module stop/remove`
  不会拆掉正在运行的应用所依赖的服务。
- 运行槽仍是 16 个；已安装表可以有 32 个。超过 16 个同时 ACTIVE 时返回 `SF_NO_SPACE`，
  v1 不做自动驱逐。

### 6.5 系统固定模块

bundle 内的模块（`org.spiritfox.init`、`org.spiritfox.native`、`org.spiritfox.echo`、
`org.spiritfox.fs.disk`、`org.spiritfox.posix`、驱动等）构成**固定基线**：

- 永远满足依赖检查，登记为 `SYSTEM`，不写入注册表。
- 不能 `module install/remove` 覆盖。
- 如果应用要求的最低版本高于固定基线，安装失败并报告“系统模块版本不足”，
  不自动从磁盘安装同 ID 新版本。
- 新增 Linux 运行时 `org.spiritfox.linux` 也应加入 bundle 基线，而不是作为普通可卸载模块。

## 7 应用管理器

### 7.1 安装

应用管理器按 `payload` 分成两条安装路径，模块依赖解析完全共用。

#### native `.sfk`：登记，不拆包

```text
app install foo.sfk
  1 认证签名、用途必须是 APP、kind=2
  2 payload=SFK；从签名清单读取 app_id、version、runtime_id、
    native_profile、native_library、requires
  3 生成需求集合 = 作者 requires + 派生依赖
  4 调用模块解析器：已安装/系统模块满足则复用；缺失则加入自动安装计划
  5 检查应用容量、模块容量、版本冲突、依赖环、信任撤销、包存储配额
  6 把原始 .sfk 字节写入 /pkgs/<sha256>.sfk；同摘要已存在则复用
  7 提交“应用记录 + 新增模块记录 + 新依赖边”的统一注册表
  8 不自动启动任何模块
```

- `.sfk` 是应用也是安装包，安装**不生成新的可执行文件、不展开目录、不执行脚本**。
- 安装记录只需要 `app_id`、`version`、包摘要、模块依赖边；运行文件就是那个 `.sfk`。
- 相同摘要重复安装返回 `UNCHANGED`；新版本按 7.3 替换摘要，旧文件保留到确认后再 GC。
- 未安装的 `.sfk` 仍可 `run /disk/bin/foo.sfk`，但这是未管理运行，不写注册表、不装依赖模块。

#### Linux 应用：解包为私有文件树

```text
app install foo.sfpkg
  1 认证签名、用途必须是 APP、kind=2、native_profile=linux-elf-v1
  2 payload=ROOTFS；校验 install_layout=fhs-rootfs 与文件清单
  3 生成需求集合（至少包含 org.spiritfox.linux）
  4 调用模块解析器
  5 解包到 /apps/<id>/gen-<n>.tmp/，逐项校验路径、类型、权限和 SHA-256
  6 检查配额（旧代次与新代次短暂并存）后发布为 /apps/<id>/gen-<n>/
  7 提交注册表，记录包摘要、文件清单摘要和当前代次
  8 不执行 preinst/postinst；只执行白名单声明式动作
```

- 安装包归档保留在 `/pkgs`，作为重装、修复和运行前认证的权威副本；
  `/apps/<id>/gen-<n>/root` 是解包后的私有根。
- 归档路径拒绝绝对路径、`..`、NUL、重复项和逃逸符号链接。
- 升级时新旧代次可以短暂并存，注册表切换是提交点；崩溃只会留下无引用代次目录，
  启动时对账删除。
- 运行前按清单校验被映射的可执行文件和库；普通数据文件在打开时按清单校验，
  避免一次性扫描整棵树（见 15 的 R8）。

#### 两条路径的共同点

- 安装只保证模块“已安装”，不保证“已启动”；启动发生在 `app run`。
- 已存在模块只要版本满足约束就复用；**不会**因为应用安装而把已有的手工模块改成 AUTO。
- 一个模块由多个应用共享时，第一次安装产生 AUTO 记录，之后的应用只增加依赖边。
- 安装失败不改变注册表；已写入的包文件按孤儿回收。

### 7.2 卸载

```text
app remove <id>
  1 查找应用；有正在运行的子进程 -> SF_BUSY
  2 从注册表删除应用记录和它的所有模块依赖边
  3 执行自动清理闭包（见 8.2）
  4 提交注册表
  5 按 payload 删除载荷：
       SFK     -> 删除 /pkgs 中无引用的 .sfk
       ROOTFS  -> 删除 /apps/<id>/ 整棵私有根和该应用保留的包归档
  6 删除失败只留孤儿，下次启动对账清理
```

- native 应用没有文件清单，卸载就是删记录加删一个不可变 `.sfk`。
- Linux 应用卸载删除整个私有根；因为安装时没有写入全局 `/usr`，不会误删其他应用的文件。
- 自动清理闭包只处理 `origin=AUTO`、入边为 0、非 SYSTEM 的模块。手工安装的模块、
  系统模块、仍被其他应用或模块引用的模块都保留。

### 7.3 更新

- 同一 `app_id` 的新版本走 `app update`；版本必须递增，除非显式 `--allow-downgrade`。
- 运行中拒绝更新；先退出应用。
- 依赖集合按“新需求 − 旧需求”增加，按“旧需求 − 新需求”删除；只有整个事务成功后
  才改变应用记录。
- v1 不自动升级已安装的模块。如果新版本应用要求更高版本的模块，而该模块正被其他应用
  使用，返回 `SF_DEPENDENCY` 并列出两个约束；由用户先显式升级模块或调整应用。

两种载荷的更新方式不同：

| 载荷 | 更新动作 | 回退 |
| --- | --- | --- |
| SFK | 写入新摘要的 `.sfk`，注册表切换；两个文件都是不可变字节 | 注册表切回旧摘要即可 |
| ROOTFS | 解包新代次目录，注册表切换当前代次，成功后删除旧代次 | 注册表切回旧代次，旧目录保留 |

- 现有 `/installed.sfk` 的 A/B 健康确认与回退继续保留，作为主应用的**激活协议**；
  对 native 应用来说，A/B 就是“旧摘要文件 + 新摘要文件”的选择，不需要额外拆包槽。
- Linux 应用的首期更新不做健康确认，只做注册表代次切换；失败恢复依赖旧代次目录。

### 7.4 运行

```text
app run <id> [args]
  1 查应用记录；BROKEN -> SF_BAD_FORMAT
  2 对每个直接依赖：已安装 -> 启动（若未 ACTIVE）-> 取得 RES_LEASE
  3 按 payload/kind 选择装载路径：
       SFK    -> 直接认证并装载该 .sfk（现有 sf-native + 可选 sf-libsf 路径）
       ROOTFS -> 认证保留的包归档与文件清单，sf-linux 以私有根作为来宾 /
  4 子进程退出时释放应用持有的模块租约
```

- native 应用运行的是“安装时保存的原始 `.sfk`”，不存在“安装产物”与“运行文件”不一致。
- Linux 应用运行的是解包后的私有根；兼容层把来宾绝对路径映射到该根，应用不需要知道
  自己不在全局 `/usr`。
- 应用管理器不信任注册表里的摘要作为“已认证”的证据；每次运行仍重新验证包签名、
  类型和清单。Linux 文件树按 7.1 的规则校验映射文件和数据文件。
- 注册表只用于“该装什么、该不该自动删”，不作为运行期信任根。

### 7.5 `installed` 兼容

- `run installed` 继续映射到 `/installed.sfk`。
- `install /disk/bin/foo.sfk` 保留为 `app install` 的别名；成功后若该应用被标记为主应用，
  仍可与现有 A/B 更新路径衔接。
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

特性：

- 每个模块 ID 只选一个版本；所有约束取交集。
- 已安装且满足约束的模块直接复用，不写包、不改来源。
- 依赖环在提交前拒绝，沿用现有 `sfmod_cycle` 的思路，报告 `A>B>A`。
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

示例：

| 场景 | 操作 | 结果 |
| --- | --- | --- |
| A、B 都依赖 M，M 为 AUTO | 卸载 A | M 保留（入边还有 B） |
| A、B 都依赖 M，M 为 AUTO | 再卸载 B | M 入边为 0，M 被清理 |
| A 依赖 M，M 依赖 N；N 也被 B 依赖 | 卸载 A | M 被清理；N 保留（B 仍依赖） |
| M 由用户手工安装，A 也依赖 M | 卸载 A | M 保留（MANUAL） |
| M 是系统模块 | 任何卸载 | 永不删除 |
| M 被两个模块依赖 | 卸载其中一个 | M 保留 |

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

1. 认证并解析所有新包；Linux 包同时校验文件清单与路径边界；
2. 计算完整计划（新增/删除模块、应用、边）；
3. native `.sfk` 与 Linux 包归档按 `sha256` 写入 `/pkgs`，写完整后 flush；
4. Linux 应用解包到 `/apps/<id>/gen-<n>.tmp/`，逐项校验后发布为正式代次目录；
5. 序列化新的 `/boot/pkg.db`；
6. 通过 `sf_fat_store_commit` 提交注册表（单文件、带 generation 与 SHA-256 清单）；
7. 回复成功；
8. 删除卸载产生的无引用包文件、旧代次目录和无引用私有根（失败只留孤儿）。

崩溃分析：

| 崩溃点 | 结果 |
| --- | --- |
| 写包中 | 注册表未变；残留文件因无引用，启动时被 GC |
| Linux 解包中/发布代次前 | 注册表未变；临时代次目录无引用，启动时被 GC |
| 包写完、注册表未提交 | 同上；旧状态完整 |
| 注册表提交中/后不确定 | 返回 `SF_COMMIT_UNCERTAIN`，锁定写操作；启动时按清单校验 |
| 注册表提交后删除旧载荷前 | 注册表已生效；残留文件/旧代次下次 GC |

不依赖 FAT32 的原子 rename；包文件名就是摘要，写入后内容可自校验。Linux 代次目录
以“注册表指向”为提交点，目录本身不需要原子改名。

### 9.2 启动对账

1. 挂载持久卷，读取 `/boot/pkg.db`，校验 magic、版本、长度、条目边界和 SHA-256。
2. 重建模块/应用表与依赖边；检查引用存在、无环、无重复 ID、版本合法。
3. 扫描 `/pkgs`：删除注册表未引用的文件；对注册表引用但缺失/摘要不符的条目标记 `BROKEN`。
4. 扫描 `/apps`：删除没有应用记录引用的代次目录；检查当前代次存在、文件清单摘要匹配；
   缺失或摘要不符的 Linux 应用标记 `BROKEN`。
5. 固定模块基线始终可用；损坏的注册表不阻止基础系统启动，但禁用安装/卸载和持久应用运行。
6. 不自动启动可选模块；只启动现有启动流程要求的系统服务。

### 9.3 与现有持久化状态机的关系

- `/boot/pkg.db` 是新的固定文件；`/boot/current`、`/boot/revoked`、`/slots/*` 保持。
- `sf_fat_store_commit` 仍是唯一提交点；`pkg.db` 与 A/B 槽共享 generation 语义。
- 出现 `SF_COMMIT_UNCERTAIN` 时，安装/卸载与 `sf_persist_install` 一样失败关闭，
  不尝试猜测性修复。
- 磁盘整体回放仍不在防护范围内，与现有 `PERSISTENCE.md` 的限制一致。

## 10 存储布局与容量

### 10.1 注册表

`/boot/pkg.db` 放在现有固定文件存储中，新增一个固定文件：

- `SF_FAT_STORE_FILES` 从 5 增至 6；`/boot/gen` 清单条目数随之允许 6。
- 文件上限仍为 16 KiB。

容量预算（每条模块/应用记录按固定长度编码）：

| 内容 | 大小 |
| --- | --- |
| 头（magic、版本、generation、计数、保留） | 32 B |
| 模块记录（ID 64 + 版本 12 + 标志 4 + 摘要 32 + 8 条依赖约 112） | 约 226 B × 32 = 7.2 KiB |
| 应用记录（ID 64 + 版本 12 + 类型/载荷/代次/标志 16 + 两个摘要 64 + 16 条需求约 224） | 约 374 B × 16 = 6.0 KiB |
| 合计 | 约 13.2 KiB < 16 KiB |

因此 v1 固定上限：**32 个已安装模块、16 个已安装应用、每模块 8 条依赖、每应用 16 条需求**。
超过返回 `SF_NO_SPACE`，不部分提交。需要更多时，把固定文件上限提升到 32 KiB，或把
持久卷扩到 128 MiB，二者都要单独评审，不在本设计内偷偷扩容。

注册表内的模块/依赖索引只在本次快照内有效；加载时重建 ID→索引映射，提交时重新编号。

### 10.2 包与应用根存储

现有 5 × 16 KiB 固定文件放不下应用包，因此新增内容寻址存储与应用私有根：

```text
/persist/pkgs/<sha256>.sfk        native 应用：原始可执行文件
/persist/pkgs/<sha256>.sfpkg      Linux 应用：签名归档，保留用于认证/修复
/persist/apps/<app_id>/gen-<n>/manifest   文件清单
/persist/apps/<app_id>/gen-<n>/root/...   解包后的传统目录树
```

- 通过 `sf-persist` 的新 RPC 访问，`sf-init` 不直接操作 FAT32。
- native 应用只占一个 `.sfk` 文件；装载的就是这个文件，不产生第二份可执行副本。
- Linux 应用同时占用“签名归档”和“解包后的私有根”，配额必须把两者相加。
- 单包上限：native 沿用 `SF_IMAGE_MAX` 8 MiB；模块建议 256 KiB；Linux 归档首期建议 32 MiB。
- 总配额建议 48 MiB（64 MiB 持久卷减去元数据与保留空间）；超限 `SF_NO_SPACE`。
- 文件名是摘要，天然去重；同一摘要重复安装是 `UNCHANGED` 或只增加引用。
- 包文件不是信任根：native 每次装载重新验证签名；Linux 运行前验证归档、清单和映射文件。

建议的 RPC（均为有界消息，只有 `sf-init` 可调用）：

| 操作 | 语义 |
| --- | --- |
| `OP_PKG_PUT_BEGIN` | 声明摘要、总长度，创建写事务 |
| `OP_PKG_PUT_CHUNK` | 4 KiB 分块写入 |
| `OP_PKG_PUT_FINISH` | 校验长度/摘要后落盘 |
| `OP_PKG_GET` | 按摘要分块读取（给 native 装载器） |
| `OP_PKG_DELETE` | 删除无引用包 |
| `OP_PKG_STAT` / `OP_PKG_LIST` | 启动对账与诊断 |
| `OP_ROOT_PUT_FILE` | 按相对路径写入一个已校验的树文件 |
| `OP_ROOT_MKDIR` / `OP_ROOT_SYMLINK` | 创建目录/受控符号链接 |
| `OP_ROOT_DELETE_TREE` | 删除应用私有根或旧代次 |
| `OP_ROOT_STAT` / `OP_ROOT_LIST` | 启动对账、配额与诊断 |

### 10.3 容量分级

| 场景 | 存储要求 |
| --- | --- |
| 只装 native `.sfk` + 模块 | 现有 64 MiB 持久卷可用 `/pkgs` 配额承载 |
| 安装 Linux 应用 | 需要可写应用卷；建议至少 256 MiB，并允许归档与解包树并存 |

Linux 应用的文件树安装不能塞进现有 5 × 16 KiB 固定文件模型，也不能在 64 MiB 卷上
承诺可用的多应用容量。因此把“可写应用卷”作为 P3 的明确前置条件，而不是在实现中
静默缩小配额。

### 10.4 与单应用 A/B 的边界

- 现有 `/slots/a.sfk`、`/slots/b.sfk` 继续服务“主应用更新 + 健康确认 + 回退”。
- native 应用本身就是 `.sfk`，A/B 可以直接映射为“旧摘要文件 + 新摘要文件”；
  注册表只记录当前选中的摘要，回退就是切回旧摘要。
- 非主 native 应用使用 `/pkgs` 直接安装，不做健康确认；这是首期的明确取舍。
- Linux 应用使用 `/apps/<id>/gen-<n>` 代次目录做更新与回退，不复用 `.sfk` 的 A/B 槽。
- 任何情况下都不把 `pkg.db` 当作“已签名”的证明；它只记录安装意图、摘要和当前代次。

## 11 命令与接口

### 11.1 命令

```text
module list                 # 已安装模块：ID、版本、来源、运行态、依赖数
module info <id>            # 记录、依赖、反向依赖、包摘要、运行态
module install <包>         # 手工安装，origin=MANUAL
module remove <id>          # 手工卸载，受反向依赖和运行态约束
module start|stop <id>      # 运行态编排
module autoremove           # 显式执行一次孤儿清理（通常自动发生）

app list                    # 已安装应用：ID、版本、类型、运行态
app info <id>               # 需求、派生依赖、包摘要、依赖的模块
app install <包>            # 安装 native 或 Linux 应用
app remove <id>             # 卸载并自动清理孤儿模块
app update <包>             # 升级（v1 不自动升级模块）
app run <id> [args]         # 启动并持有模块租约
app doctor                  # 检查 BROKEN、孤儿包、注册表异常
```

兼容别名：

- `modules` 保持现有输出，显示运行态。
- `install <包>` 等价 `app install <包>`，成功后仍可衔接主应用 A/B 路径。
- `run installed`、`run <包>` 不变。

安装/卸载/更新只允许 root 会话，沿用现有 `console_policy` 的命令门；普通账户只能查看。

### 11.2 内部接口

```c
/* 纯解析：不读写磁盘，宿主可测。 */
int sf_pkg_resolve_install(const SfPkgInventory *, const SfModuleReq *, unsigned,
                           SfPkgPlan *);

/* 两个管理器分别构建自己的计划，事务层统一提交。 */
int sf_modmgr_plan_install(SfPkgState *, const char *path, uint32_t origin, SfPkgPlan *);
int sf_modmgr_plan_remove (SfPkgState *, const char *id, SfPkgPlan *);
int sf_appmgr_plan_install(SfPkgState *, const char *path, SfPkgPlan *);
int sf_appmgr_plan_remove (SfPkgState *, const char *id, SfPkgPlan *);
int sf_appmgr_plan_update (SfPkgState *, const char *path, SfPkgPlan *);

/* 提交：写包 -> 提交 pkg.db -> 应用内存表。失败不改内存表。 */
int sf_pkgtxn_commit(SfPkgState *, SfPkgPlan *, SfPkgResult *);
void sf_pkgtxn_abort(SfPkgPlan *);
```

`SfPkgPlan` 只包含有界数组（新增/删除的模块、应用、边、包摘要），不包含指针或动态内存。
计划在提交前可以反复检查；提交后释放。

## 12 安全与权限

1. **签名优先**：安装、启动都重新验证签名；注册表不是信任根。
2. **类型匹配**：模块管理器只接受 `kind=1`，应用管理器只接受 `kind=2`；文件扩展名不作为类型证明。
3. **依赖元数据受签名保护**：`requires` 在签名清单内，攻击者不能只改本地注册表来引入任意模块。
4. **撤销传播**：任一依赖模块的签名者被撤销，包含它的应用标记 `BROKEN`，启动返回 `SF_REVOKED`；
   安装阶段直接拒绝。
5. **无能力提升**：安装模块不会给应用授予设备、目录或网络能力；运行期仍按 `launch_policy` 检查。
6. **路径与名字**：模块 ID 受 ASCII 规则约束；包存储只接受摘要文件名；不接受 `..`、绝对路径
   或调用方自报路径。
7. **root 门**：安装/卸载是管理员命令；普通会话只能 `module list` / `app list` 等只读查询。
8. **失败关闭**：注册表损坏、摘要不符、提交不确定时禁用写操作，不猜测修复。

## 13 实施阶段

| 阶段 | 内容 | 验收 |
| --- | --- | --- |
| P0 契约 | `requires` schema、manifest_profile、Rust CBOR 解析、`pkg.db` 格式文档 | 旧包仍可打包；新字段边界负例；宿主解析测试 |
| P1 模块管理器 | 安装表、依赖边、解析器、`/boot/pkg.db`、包存储 RPC、`module` 命令 | 安装/卸载模块、重启持久化、系统模块拒绝覆盖、共享依赖不误删 |
| P2 应用管理器（native） | 应用表、派生依赖、`app install/remove/run`、模块租约、自动清理 | 应用安装自动装模块；卸载保留共享/手工/系统模块；运行中拒绝卸载 |
| P3 Linux 应用 | `linux-elf-v1` 种类识别、`org.spiritfox.linux` 依赖、Linux 装载入口 | Linux 应用安装/卸载/运行；缺运行时给出明确依赖失败 |
| P4 运维与扩容 | 更新、`app doctor`、孤儿 GC、容量诊断、A/B 衔接 | 版本冲突报告、崩溃恢复、注册表/包损坏降级 |

每阶段门禁：

- `-Wall -Wextra -Werror` 零告警。
- 宿主测试覆盖纯解析、表编解码、失败不部分提交。
- QEMU 覆盖安装 → 重启 → 运行 → 卸载 → 重启。
- 不修改 Core 0 与公开 ABI；包清单只追加字段。
- 文档同步，足迹基线显式更新。

## 14 测试矩阵

| 层次 | 用例 |
| --- | --- |
| 宿主解析 | 菱形依赖、链式依赖、共享依赖、版本交集、无解冲突、自依赖、环、容量满、重复安装 |
| 宿主卸载 | AUTO 归零清理、MANUAL 保留、SYSTEM 保留、消费者先于提供者、部分失败不扣减 |
| 注册表 | 编码/解码往返、损坏 magic/长度/索引、依赖引用不存在、重复 ID、摘要不符 |
| 事务 | 写包失败、注册表提交失败、提交不确定、崩溃点注入、孤儿包 GC、幂等重装 |
| QEMU native | 安装应用自动装 2 个模块；卸载 A 保留共享 M；卸载最后一个应用删除 M；重启持久化 |
| QEMU Linux | Linux 应用要求 `org.spiritfox.linux`；缺失拒绝；存在则安装并运行 |
| 权限 | 非 root 安装/卸载拒绝；系统模块拒绝卸载；运行中应用拒绝卸载 |
| 安全 | 篡改包、撤销签名者、伪造注册表、摘要不符、路径穿越全部失败关闭 |

## 15 风险与未决项

| 编号 | 风险 | 处理 |
| --- | --- | --- |
| R1 | 现有持久化存储放不下多应用包 | 先实现 P1 的内容寻址存储与配额；容量不足时明确 `SF_NO_SPACE` |
| R2 | 运行槽只有 16，已安装表 32 | v1 超限报错，不驱逐；后续评估动态停止空闲模块 |
| R3 | 固定模块与磁盘模块同 ID | v1 拒绝覆盖固定模块，避免运行期来源歧义 |
| R4 | 单应用 A/B 与多应用注册表两套状态 | 主应用继续走 A/B，其余走 `/pkgs`；P4 再统一激活协议 |
| R5 | 依赖升级需要停服 | v1 不自动升级依赖；冲突时报告，由用户显式处理 |
| R6 | FAT32 无原子 rename | 采用“包先写、注册表最后提交、启动 GC”；不承诺硬件级断电原子性 |
| R7 | `sf-init` 静态足迹增加 | 注册表与解析表有界；纳入足迹基线，超 5% 需说明 |
| R8 | 未来拆分两个管理器进程 | 需要内核提供受委托 spawn 能力；当前不做 |
