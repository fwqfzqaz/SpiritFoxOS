# D0 · 临时短期目标：让 SpiritFoxOS 正常运行 DOOM

状态：待评审 / 待批准
日期：2026-12-13
性质：临时技术验证轨道，不改变 GOALS 的 v1.0 验收矩阵

## 0. 定位与治理

`docs/project/GOALS.md` §2.3 明确把「游戏」列为 v1.0 前非目标。本目标不修改该结论，而是按
G5（Linux 兼容）同构的方式处理：

- D0 是**可选、临时、可取消**的技术验证轨道，不进入 v1.0 验收矩阵；
- 启用或取消 D0 需按 GOALS §8 单独审阅，不能由单次提交顺带写入；
- D0 完成后归档本文件与相关用例；只有被证明有长期价值的部分（客户端 surface、输入事件、
  大文件读取）才按正常流程并入 U3/U2 的路线图；
- 本文只新增目标与方案，不修改 `GOALS.md`、`ROADMAP.md`、`STATUS.md` 的验收口径。

为什么选 DOOM：它不是孤立的小游戏，而是一个**综合上限探针**。一次性压测以下当前上限：

1. 图形：客户端像素提交与合成（U3 的客户端 surface 协议）；
2. 输入：按键按下/释放/方向键（当前只有 ASCII 字符）；
3. 存储：4 MiB 级单文件与 64 MiB 级只读镜像（当前单文件 1 MiB）；
4. 内存：单进程 16 MiB 页配额内的 zone、映像与 surface；
5. 运行时：格式化、字符串、数学、文件读取（当前 19 项导出，无 math/stdio）；
6. 构建：8 MiB 映像、32 导入/64 导出、段预算与 RW 余量；
7. 测试：QEMU 无 GPU、确定性输入、可重放帧率与延迟证据。

因此 D0 的主张不是「增加游戏功能」，而是「用一条真实工作负载把分散的上限条目收敛成端到端验收」。

## 1. 现状与差距

| DOOM 需求 | 当前实现（事实来源） | 差距 | D0 处置 |
| --- | --- | --- | --- |
| 320×200 调色板帧提交 | `sf-wm` 独占 framebuffer，只有内部几何窗口模型；无客户端 surface | 无客户端像素协议 | 新增 ring-3 surface 协议（SHM + wm 合成），**不新增内核系统调用** |
| 键盘按下/释放、方向键、Ctrl | 输入是 ASCII 字符；USB HID 只在按下时转字符；PS/2 只接指针；wm 只接受 PID1 输入 | 无 key-up、无扫描码；D0 不需要多窗口焦点 | 新增结构化输入事件；补 PS/2 IRQ1 与 USB release；Root 写入单前台输入环 |
| WAD ≈ 4.2 MiB | SFRFS1 单文件 ≤128 KiB；SFRFS2 单文件 ≤1 MiB、镜像 ≤32 MiB；启动 bundle ≤4 MiB（内核硬校验） | 单文件与镜像都装不下 WAD | SFRFS2 提升到单文件 8 MiB、镜像 64 MiB；WAD 放只读盘（**bundle 不放**） |
| 大文件随机/顺序读 | file RPC 单次 `read`/`pread` 均受 4096 B 消息载荷限制；`runat` 已能只读授予目录 | 吞吐与 RPC 次数未验证 | port 内 64 KiB 缓冲按需读 lump；实测吞吐，暂不改 RPC |
| zone 6–8 MiB + 映像 + surface | 单进程页配额 `SF_PAGE_LIMIT_MAX=4096`（16 MiB）；堆窗口 64 MiB | 峰值余量未知 | 先按 `-mb 6` 运行并测峰值；超过 14 MiB 再评估 8192 页（需 ABI 审阅） |
| 35 Hz 游戏时钟 | `SYS_TICKS` 10 ms；`SYS_CLOCK_GET` 纳秒只读 | 10 ms 粒度误差累积 | 直接用 MONOTONIC 纳秒累积 35 Hz，不新增 ABI |
| `sprintf/atoi/sqrt/sin/cos` | 运行时 19 项导出；`services/sdk.c` 已有纯函数 `vsnprintf/strto*/str*` | 无 math/stdio 导出 | port 内 mini-libc + 复用 `sdk.c`；**不扩 19 项导出**（备选方案见决策点） |
| 应用映像 | `SF_IMAGE_MAX=8 MiB`；32 导入 / 64 导出；段预算 16；RW 需留 10% | DOOM 约 2–4 MiB，需验证暂存与 BSS | 新增 footprint 预算行；验证 sf-init 装载暂存峰值 |
| 启动 GUI 应用 | `gui` 拉起 wm；`runat` 只读授予目录；无 GUI 应用启动路径 | 无 surface 能力与 GUI 启动命令 | 新增 `guit`（复用 `gui` 的 wm 生命周期），清单声明 `gui.surface` |
| 无 GPU 可重放测试 | 已有 QEMU 确定性模式、gui 截图与基准 | 无 DOOM 场景与帧率/延迟指标 | 新增 `qemu_doom_test.py` 与 `limits.py` 指标 |

关键结论：**内核不需要新增系统调用**。SHM 已允许 PID 1 代授（`SYS_SHM_GRANT` 中 `pid==1` 分支），
被授权者只读映射；wm 继续是唯一 `SYS_FB_MAP` 持有者。所有新语义都在 ring 3。

## 2. 目标与完成定义

D0 完成 = 在 QEMU q35 + OVMF、无 GPU 的环境下同时满足：

1. 自动路径：在串口 shell 直接执行
   `guit /disk/games doom.sfk -timedemo demo1 -nosound`
   （wm 未运行时由 `guit` 自动拉起）→ wm 创建 surface 窗口 → 播放 DEMO1 →
   打印 `DOOM: timed <gametics> gametics in <realtics> realtics` → 进程退出 → 串口 shell 继续可用；
2. 交互路径：`guit /disk/games doom.sfk -warp 1 1 -nosound`，用键盘完成移动、转向、开火、退出；
3. 连续执行 3 次 `-timedemo` 无崩溃、无页泄漏（退出后页池回到基线容差内）；
4. `gui`、`qemu_gui_test.py`、`qemu_gui_screenshot_test.py` 既有断言全部保持；
5. 无图形/串口启动路径不受影响。

初始门槛（D0 收口时按实测冻结，不达标不得声明完成）：

| 指标 | 初始预算 | 测量方式 |
| --- | --- | --- |
| 首帧时间（WAD 打开→第一帧提交） | ≤ 3 s | QEMU 串口时间戳 |
| lump 读取吞吐 | ≥ 1.5 MiB/s | 读取 DEMO1/地图 lump 累计字节/耗时 |
| 呈现帧率（640×400 窗口，TCG） | ≥ 20 fps | wm present 计数/秒 |
| 输入到呈现 p95 | ≤ 100 ms | 注入按键到 surface 校验和变化 |
| DOOM 峰值内存 | ≤ 14 MiB | `SYS_CAPACITY_INFO` 页池差 + 进程页计数 |
| 页泄漏 | 退出后 ≤ 16 页 | 页池前后差 |

## 3. 机制设计

### M1 客户端 surface 协议（ring 3）

新增 ABI（追加，D0.1 用 `_Static_assert` 定稿）：

```c
#define SF_SURFACE_MAX 4u
#define SF_SURFACE_BUFFERS 2u
#define SF_SURFACE_MAX_WIDTH 1024u
#define SF_SURFACE_MAX_HEIGHT 768u
#define SF_SURFACE_ARGB8888 1u
#define SF_SURFACE_QUEUE 64u

typedef struct {                 /* ATTACH 请求 */
    uint32_t size, version;
    uint32_t shm_id;             /* 调用者拥有的 SHM 槽，双缓冲 */
    uint16_t width, height;
    uint16_t stride;             /* 字节；width*4 */
    uint16_t format;             /* SF_SURFACE_ARGB8888 */
    uint16_t buffers;            /* 固定 2 */
    uint32_t flags;              /* 保留，必须 0 */
    uint32_t reserved;
} SfSurfaceInfo;

typedef struct {                 /* ATTACH 回复 */
    uint32_t size, version;
    uint32_t surface_id;
    uint32_t input_shm_id;       /* Root 持有、应用只读映射的输入环 */
    uint32_t input_bytes;
    uint32_t reserved;
} SfSurfaceReply;

typedef struct {                 /* PRESENT */
    uint32_t size, version;
    uint32_t buffer;             /* 0 或 1 */
    uint32_t seq;
    uint16_t rect_count;         /* ≤4 */
    uint16_t reserved;
    struct { uint16_t x, y, w, h; } rects[4];
} SfSurfacePresent;

typedef struct {                 /* INPUT */
    uint32_t size, version;
    uint16_t type;               /* KEY_DOWN/KEY_UP/TEXT/POINTER */
    uint16_t code;               /* HID usage 为规范码 */
    uint16_t mods;
    uint16_t reserved0;
    uint32_t value;
    uint32_t reserved1;
} SfInputEvent;

typedef struct {                 /* 输入环，Root 写、应用读 */
    uint32_t head, tail, dropped, capacity;
    uint32_t reserved[4];
    SfInputEvent events[SF_SURFACE_QUEUE];
} SfInputRing;

#define OP_SURFACE_ATTACH  120
#define OP_SURFACE_PRESENT 121
#define OP_SURFACE_DETACH  122
```

120–122 当前空闲（`OP_*` 已用到 119）；实现前必须由 `tools/failure_semantics.py` 核对未占用并登记。

流程（关键事实：应用的 `boot->manager` 就是 Root 的 `fs_ep`，见 `services/init.c:serve_once`）：

1. 应用创建像素 SHM（2 × width × height × 4，页对齐，≤ `SF_SHM_SLOT_BYTES`），映射 RW；
2. 应用向 `manager` 发送 `OP_SURFACE_ATTACH`（`SfSurfaceInfo`）；该消息由 Root 的
   `serve_once` 直接接收，不需要第三方 broker；
3. Root 校验：清单声明 `gui.surface`、SHM owner == 调用者、尺寸/格式/缓冲在界内、wm 存活；
4. Root 调 `SYS_SHM_GRANT(shm_id, wm_pid)`（PID1 可代授），把 ATTACH 转发给 wm；
5. wm 收到 ATTACH 后只读映射 SHM、创建/绑定 surface 窗口；D0 不做 wm→Root 的 ACK
   （Root 在 `serve_once` 中只服务已登记的应用，模块回包不经过该路径）；
6. Root 在转发成功后直接回复应用：`SfSurfaceReply`（含输入环 id）+ 从 `wm_ep` 派生的、
   仅 `RIGHT_SEND` 的 present 能力；
7. 应用在后台缓冲绘制，之后直接向 present 能力发送 `OP_SURFACE_PRESENT(buffer, seq, damage)`；
8. wm 只重绘 damage 区域，最近邻缩放到窗口矩形，更新 present 计数与区域校验和。

边界与语义：

- D0 只支持一个前台 surface（`guit` 会话独占）；协议上限预留 4，但多 surface 焦点/切换留给 U3；
- 单 surface 时 wm 将其放入前景最大 tile，按宽高比最近邻缩放；不为它实现通用窗口拖拽/焦点栈；
- 单 surface ≤8 MiB；格子 320×200…1024×768；仅 ARGB8888；双缓冲固定；
- SHM 页计入创建者配额：1024×768 双缓冲为 6 MiB（1536 页），DOOM 的 320×200 仅 512 KiB（128 页）；
- present 队列深度 4；满时丢弃最旧并计 `dropped`，不阻塞应用；
- attach 在应用初始化阶段完成，之后才发起文件 RPC，避免与文件回复在同一个回复端点上交错；
- app 退出：Root 向 wm 发送 `OP_SURFACE_DETACH`，回收 present 能力与输入环；wm 解绑并回收窗口；
  像素 SHM 随 owner 退出由内核释放；
- wm 仍只写 framebuffer；app 不能 `SYS_FB_MAP`；内核不解析像素、WAD 或输入语义。

### M2 输入事件（Root 持有的输入环）

- 规范键码采用 USB HID usage；PS/2 set-1 扫描码在 sf-init 映射到 HID；串口 ASCII 合成
  `TEXT` 事件（按下后由输入泵补一个 KEY_UP，避免粘键），仅用于 D0 的确定性测试；
- 源：`sf-init` 现有 i8042 初始化扩展 IRQ1/端口 0x60；`sf-usb` 的键盘报告补充 key-up 差异；
  串口 `SYS_CONSOLE_READ` 作为 `TEXT` 源；
- 输入环：Root 在 `guit` 会话中创建 4 KiB SHM（头部 + 64 条 `SfInputEvent`），自己保持 RW，
  并 `SYS_SHM_GRANT(ring, app_pid)` 授予应用只读映射；不需要端点转移或输入线程；
- 应用侧：主线程每帧检查 `head/tail` 计数并取事件；单生产者（Root）/单消费者（应用），
  对齐的 32 位计数即可，事件写完后再递增 `tail`；
- 路由：D0 只有前台应用，Root 把事件同时转发给 wm（`OP_WM_INPUT` 保持兼容）并写入输入环；
- 溢出：环满时丢最旧并计 `dropped`，读取方通过头部 `dropped` 观测；不阻塞 Root；
- 不做：键盘布局表、IME、滚轮、鼠标视角、多 surface 焦点切换。

### M3 存储上限与 WAD 交付

- SFRFS2：单文件 1 MiB → 8 MiB；镜像 32 MiB → 64 MiB。条目布局、目录表哈希、路径规则不变；
  挂载按 512 B 扇区流式读取，不整镜像载入内存；同步修改 `include/fs_format.h`
  （`SF_READFS2_FILE_MAX`/`SF_READFS2_IMAGE_MAX`）、`tools/package/mkreadfs.py`、文档与测试；
- 产物：`build/doom.img`（SFRFS2，64 MiB），包含 `/games/doom.sfk` 与 `/games/doom1.wad`；
  仅当资产存在时生成；
- 资产：优先 Freedoom 1（BSD-3-Clause，资产许可清晰）；SHA-256 固定；不提交仓库；
  `tools/doom_asset.py` 校验并提供获取说明；缺失时合成 WAD 只测加载器，**不计完成**；
- 引擎 WAD 读取：替换 `w_file` 层，按目录偏移 `pread` 读取所需 lump，不整包载入内存；
  64 KiB 预读缓冲；首帧只读启动必需 lump。

### M4 运行时与移植层

- 基座：`doomgeneric` 或等价的 linuxdoom 平台层（需先做许可证核对，见决策点），只替换：
  `DG_Init`、`DG_DrawFrame`、`DG_SleepMs`、`DG_GetTicksMs`、`DG_GetKey`、`DG_SetWindowTitle`，
  以及 `w_file`；不引入 SDL、X11、Wayland；
- `apps/doom/mini_libc.c`：`mem*/str*/sprintf/snprintf/sqrt/sin/cos/atan2/abs/atoi`；
  字符串与格式化优先复用 `services/sdk.c` 的纯函数，避免扩大运行时导出；
- 关闭：音效、音乐、鼠标、联网、外部 DEH、存档；`-mb 6`；单线程游戏逻辑，输入通过轮询输入环；
- 构建：`tools/build.py` 追加 `sf-doom.sfk`，清单
  `app_id=org.spiritfox.doom`、`runtime_id=org.spiritfox.native`、
  `requested_caps=["stdio","namespace.read","gui.surface"]`、`resource_limits.memory` 按实测峰值申报；
- 许可证：GPL-2.0-or-later 或更宽松许可的引擎才可 vendored；GPLv2-only 与项目 GPLv3 的组合需
  单独判断，不能默认可行。

### M5 启动与能力

- 新命令 `guit <只读目录> <应用> [参数...]`，实现为 `gui_line` 的单线程变体：
  1. 确保 `sf-wm` 已运行（未运行则复用 `gui_start` 的启动路径，但不注册 `sf-gui-probe`）；
  2. 按 `runat` 相同规则校验并授予目录只读；
  3. 校验清单精确声明 `gui.surface`；
  4. 创建输入环并启动应用；
  5. 进入与 `gui_line` 相同的循环：`serve_once` 处理文件 RPC 与 ATTACH、转发指针/按键给 wm、
     写输入环、轮询应用状态；应用退出后 detach、回收输入环并回到 shell；
- 因为 Root 就是文件服务端点，ATTACH 与文件 RPC 可在同一 `serve_once` 循环里处理，不需要新线程；
- ATTACH 只接受 `guit` 会话登记的应用 pid；`runat`/`runw` 下调用返回 `SF_DENIED`；
- Ctrl-] 保留为会话中止：先终止应用、回收输入环、再停止 wm，回到 shell；
- `gui` 的既有行为、键位与状态行格式不变；`guit` 不新增常驻服务；
- 失败语义：未声明 `gui.surface` → `SF_DENIED`；wm 未运行 → `SF_NOT_FOUND`；
  SHM 不足 → `SF_NO_SPACE`；attach 尺寸/格式越界 → `SF_BAD_FORMAT`；全部登记
  `tests/failure-semantics.json`。

## 4. 实施顺序（依赖关系，不代表时间估算）

| 步骤 | 内容 | 主要文件 | 退出条件 |
| --- | --- | --- | --- |
| D0.0 | 决策门：本文件评审 | 本文件 | 用户批准 §8 决策点 |
| D0.1 | 契约与宿主原型：结构/opcode、surface 解析、缩放与 damage、输入队列 | `include/sf.h`、`include/surface.h`、`services/surface.c`、`services/input_event.c`、`tests/host/test_surface.c`、`tests/host/test_input_event.c` | 宿主测试通过；ABI 快照只追加 |
| D0.2 | 存储上限：SFRFS2 8 MiB/64 MiB、构建器、挂载/越界测试 | `include/fs_format.h`、`tools/package/mkreadfs.py`、`tests/host/test_readfs*.c` | 宿主/集成测试通过；文档同步 |
| D0.3 | 输入源与输入环：PS/2 IRQ1、USB key-up、串口合成、Root 持有 4 KiB 输入环 | `services/init_shell.c`、`services/usb.c`、`services/init_launch.c` | QEMU 输入事件可观测；旧字符路径不回退 |
| D0.4 | wm 接入：attach/present/detach、surface 窗口、present 计数与区域校验和 | `services/sf_wm.c`、`services/tiling.c`、`services/init_launch.c` | 既有 gui 测试全绿；新增 surface QEMU 探针 |
| D0.5 | DOOM 移植：mini-libc、WAD 读取、视频/输入/时间、`-timedemo` 跑通 | `apps/doom/**`、`third_party/doom/**`、`tools/build.py` | 串口出现 `DOOM: timed ...`；无崩溃 |
| D0.6 | 验收与收口：场景测试、指标、截图、footprint/ABI/失败语义/文档 | `tests/qemu/qemu_doom_test.py`、`tools/limits.py`、`docs/**` | §2 全部门槛与证据齐备；决定归档或转正 |

## 5. 验收与证据

宿主测试：

- `test_surface.c`：attach 参数边界、格式/尺寸/缓冲校验、damage 裁剪、缩放坐标；
  协议解析允许 ≤4，D0 运行期只允许 1 个前台 surface，第二个返回 `SF_NO_SPACE`；
- `test_input_event.c`：HID/PS/2 映射、按下/释放配对、输入环 head/tail 并发语义、满时丢最旧与 `dropped` 计数；
- `test_wad_loader.c`：目录偏移、越界 lump、短读、SHA-256 校验（合成 WAD）；
- `test_readfs` 追加 8 MiB 文件与 64 MiB 镜像的合法/越界用例；
- `test_mini_libc.c`：`snprintf` 终止、整数边界、`sqrt/sin/cos` 误差上界。

集成与门禁：

- ABI 快照只追加（`SfSurfaceInfo`、`SfSurfaceReply`、`SfSurfacePresent`、`SfInputEvent`、
  `SfInputRing`、3 个 `OP_SURFACE_*`）；
- `tests/failure-semantics.json` 登记全部新操作码与错误路径；
- 包/清单校验接受 `gui.surface`，未声明时 `guit` 拒绝；
- `tools/footprint.py` 增加 DOOM 应用行与 sf-init 装载暂存峰值；RW 余量门保持。

QEMU 证据（E2，确定性模式）：

- `qemu_doom_test.py`：
  1. 启动后直接执行 `guit /disk/games doom.sfk -timedemo demo1 -nosound`（自动拉起 wm）；
  2. 断言 `DOOM: timed`、surface attach/present 计数、首帧时间；
  3. 连续 3 次并比较页池；
  4. 交互路径注入按键，断言 surface 区域校验和与玩家坐标变化；
  5. 退出后 `help` 有响应；
- `qemu_gui_test.py` 与 `qemu_gui_screenshot_test.py` 保持通过；
- 截图探针：标题画面与 HUD 的像素颜色断言（避免只靠日志）；
- `tools/limits.py --graphics` 增加：`doom_first_frame_ms`、`doom_lump_mib_s`、
  `doom_present_fps`、`doom_input_p95_ms`、`doom_peak_mib`。

证据等级：D0 只要求 E2；真机 E3 不在本目标内。

## 6. 风险与回退

| 风险 | 处置 |
| --- | --- |
| TCG 下缩放呈现达不到 20 fps | 默认 640×400 窗口；只重绘 damage；必要时 320×200 窗口；门槛按实测冻结，不伪造 |
| DOOM 峰值超过 14 MiB | `-mb 4~6`；裁剪 BSS；仍不够则单独立项提升 `SF_PAGE_LIMIT_MAX` 到 8192（ABI 审阅） |
| sf-init 装载 3–4 MiB 应用时暂存超配额 | 复用 `SYS_MMAP` 暂存并测峰值；必要时分段装载或提高 sf-init 页限，作为 U1 剩余项 |
| PS/2 键盘在部分固件不可用 | 串口 TEXT 作为 E2 主路径；USB HID 作为增强；不阻塞 D0 |
| WAD 资产缺失或许可不清 | 只用 Freedoom；不提交仓库；资产缺失时测试标记 skip 且不声明完成 |
| 引擎 GPLv2-only 与项目 GPLv3 不兼容 | 选 GPL-2.0-or-later/宽松许可引擎；否则不 vendored，改为用户侧外部构建 |
| surface 协议破坏能力边界 | attach 由 Root 代理；app 不能映射 FB；wm 唯一持有 framebuffer；失败语义逐项登记 |
| 回退 | 删除 `apps/doom`、`guit`、`gui.surface`；surface opcode 无调用者即休眠；SFRFS2 限制可回退（仅常量/构建器） |

## 7. 明确不做

- 不修改 GOALS 的阶段名、验收矩阵与 v1.0 门槛；D0 不进入发布门禁；
- 不做 GPU/3D 加速、音频/音乐、鼠标视角、多人联网、存档、DEH、Chocolate Doom/SDL、
  Wine/POSIX 兼容层；
- 不做通用窗口管理器、多客户端调度、剪贴板、文本输入法、4K surface；
- 不把 WAD 解析、像素合成、输入语义放进内核；不新增内核系统调用；
- 不为 DOOM 扩大 POSIX 运行时导出集（除非决策点 7 另行批准）。

## 8. 待确认决策点

1. **临时轨道治理**：确认 D0 按 G5 同构处理，完成后归档，不改 GOALS/ROADMAP 的 v1.0 验收矩阵（推荐）。
2. **surface 形态**：SHM + wm 合成（推荐）vs 给应用直接 framebuffer 全屏授权（不推荐，破坏单一 FB 持有者）。
3. **attach 授权**：Root 在 `serve_once` 中直接代理并代授 SHM（推荐；应用的 `manager` 就是 Root）
   vs 引入独立 broker 服务（增加一层 IPC 与生命周期管理）。
4. **输入主路径**：串口 TEXT 冒烟 + USB HID/PS/2 IRQ1 增强（推荐）vs 只做串口（不满足「正常运行」）。
5. **WAD 资产**：Freedoom（推荐，BSD 资产）vs DOOM1 shareware；只读盘（推荐）vs 可写盘。
6. **存储上限**：SFRFS2 提升到 8 MiB/64 MiB（推荐）vs 拆分 WAD 到多个 1 MiB 文件（不推荐）。
7. **运行时策略**：port 内 mini-libc + 复用 `sdk.c`（推荐，不扩 ABI）vs 扩 `sf-libsf` 导出（`snprintf/math`）。
8. **启动入口**：新增 `guit`（推荐）vs 扩展 `runat` 自动识别 `gui.surface`。
9. **验收门槛**：接受 §2 的初始预算（≥20 fps、≤3 s 首帧、≤100 ms 输入 p95、≤14 MiB 峰值），
   D0 收口时按实测冻结。
10. **引擎与许可证**：确认可 vendored 的 DOOM 引擎（要求 GPL-2.0-or-later 或更宽松），
    以及是否允许 `third_party/doom/` 与外部 Freedoom 资产获取脚本。
