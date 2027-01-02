# 测试记录

> 历史条目说明：2026-12-16 之前的记录可能描述已删除的 SFRFS/SFRWFS/SFTXN 格式，仅作历史保留；当前状态以 FAT32 迁移验证一节与 [STORAGE](../architecture/STORAGE.md) 为准。

## K1.2

2027-01-01，在仓库根目录依次运行。首条命令会构建镜像。

```sh
python tools/test.py --only test_scheduler --only test_threads --only test_sched_ipc
python tests/qemu/qemu_smp_test.py --cpus 1 2 4 8 --report build/smp-local.json
python tests/qemu/qemu_smp_test.py --cpus 1 2 4 8 --pit-fallback --report build/smp-pit.json
```

E1 覆盖本核计费、全局时间、预算窗口、IPC 截止时间、唤醒与迟到中断。2027-01-02 增加锁取号、交接阈值、已有票序和 32 位回绕检查后，调度器实际通过 3,539,924 条检查，调度 IPC 通过 10,000 条。

E2 在每次启动后和线程负载结束时暂停虚拟机，从同一镜像的 ELF 符号定位 `ticks` 和 `lapic_ticks`，经 QMP 读取。正常模式要求每个在线核的本地计数增长，且全局计数跟随 BSP。回退测试只在 `build/smp-fallback/` 构建专用内核与 ESP，把 PIT 通道 2 的 OUT2 读数固定为低。全局时间必须继续推进，所有本地计数须为零。两种模式均保留线程、配额、串口和磁盘字节检查。

两套矩阵各 4 次启动通过。8 核正常模式下，全局增长 388，各核增长 388 或 389。回退模式下全局增长 418，各核均为零。这些数值是样本，验收依据是计数关系。反复启动稳定性、持续负载与真机吞吐另行验收。

### 宿主处理器受限时的 8 核回归

在允许使用逻辑处理器 0、2、4、6 的 Linux 宿主上，可运行

```sh
taskset -c 0,2,4,6 python3 tests/qemu/qemu_smp_test.py --cpus 8
taskset -c 0,2 python3 tests/qemu/qemu_smp_test.py --cpus 8
```

2027-01-02 在 Windows 上给独立测试进程设置等价的亲和掩码 `0x55` 与 `0x5`，由 QEMU 继承。分别连续通过 3 次、2 次。每次保留 8 个来宾核、默认多线程 TCG、45 秒启动等待、两轮线程配额和退出检查，以及原盘字节比对。测试应用收到 Root 的启动信号后才创建线程，保证 Root 可在应用仍存活时核对初始线程数。普通启动不等待该信号。

### AP 启动超时回归

2027-01-02，在上述构建后执行。系统组默认运行 4 核场景。

```sh
python -I -B tests/qemu/qemu_smp_late_ap_test.py --self-test
python -I -B tests/qemu/qemu_smp_late_ap_test.py --cpus 4
python -I -B tests/qemu/qemu_smp_late_ap_test.py --cpus 8
```

测试在 `build/smp-late-ap/` 生成私有内核与 ESP。AP1 已读栈顶并进入 C 代码，测试将它的就绪通知延迟到 BSP 决定上线集合之后。旧实现的 4 核回放记录到 AP1 超时后 AP2 和 AP3 仍上线。修复后的两次启动都只写入一次栈顶地址。QMP 确认 AP1 关闭中断并停在拒绝分支，只有 BSP 在线。两段命令执行期间全局 PIT 滴答均有增长，所有 LAPIC 计数均为零，关机前后磁盘字节不变。自测另拒绝了 26 份错误样例。

本项覆盖就绪超时后的启动页保护。未模拟 AP 尚未读取栈顶时的实际碰撞，也未模拟运行期 ICR 永久忙。

## 多文件系统框架 F2（2026-12-25）

- `python3 tools/test.py --host-only`：135 项宿主与集成用例通过（含新增
  `test_ext2_atomic`、`test_ext2_large`、`test_persist_ext2`）。`test_ext2` 453、
  `test_namespace_ext2` 50、`test_gpt` 83、`test_persist_ext2` 21、
  `test_ext2_atomic` 6064 项检查、`test_ext2_large` 35 项检查；
  写后镜像经 `e2fsck -fn`（无 e2fsprogs 时跳过）。
- `test_ext2_atomic` 对替换目标、跨目录移动和目录移动记录写序列，逐条回放
  359 个前缀；意图提交 flush 之前的任意前缀保留旧名字，之后的任意前缀必须
  恢复为新名字，随后 `e2fsck -fy` 修复、`-fn` 复查。`test_ext2_large` 使用
  100 GiB 稀疏卷、100k 文件、多块组和 99 GiB 偏移。
- Windows 宿主也运行容量用例。独立卷和 GPT 整盘超过 512 MiB 时，生成器先用
  `FSCTL_SET_SPARSE` 设置并核验文件属性，再定位写入末字节。若宿主卷不支持
  稀疏文件，生成器在扩容前报错。用例结束后删除容量测试镜像。
  `integration.test_sparse_images` 核对小镜像字节和扩容失败路径。
- 无 `e2fsck` 时，`test_ext2_atomic` 仍逐前缀验证名字状态，`test_ext2_power`
  只读重挂载并遍历初始与完整回放镜像。两者均明确记录缺少外部检查，
  掉电中间态的修复与一致性验收需要安装 e2fsprogs。
- FAT32 回归中，`qemu_openat_test` 使用只读设备核对资源卷属性及删除、建目录、
  截断拒绝。可写设备上的 `qemu_stat_test` 和 `qemu_rmdir_test` 分别核对可写
  挂载属性和非空挂载点的忙状态。两种设备均核对操作前后的镜像内容。
- `qemu_truncate_test` 按当前 FAT32 目录定位笔记首个数据扇区，分别在数据写入和
  第一次刷盘时注入 I/O 错误。两者都必须报告提交结果未知，并阻止继续访问。
  前者在数据落盘前失败，重启后应能读回原内容。后者可能已经写入新长度，
  而提交清单仍是旧版。此用例核对清单失配、无关文件不变、重启拒绝挂载及
  笔记不可读。这里没有双副本回滚保证。
- 候选服务的校验请求使用卷内扇区号。测试构建中的 Root 只在首次读取时定位
  `/persist`，用只读分区视图将每个请求换算成整盘扇区。缺失数据分区或损坏
  GPT 时拒绝读取。候选服务没有获得驱动端点、写入或刷盘权限。
  FAT32 校验至少读取启动扇区、根目录、boot 目录、清单以及清单列出的文件数据，
  上限为协议的 1024 次。首个读请求注入错误时只允许一次请求。
  发布检查核对实际读取次数、按镜像计算的下限和宿主日志中的检查次数。
- QEMU `python3 tests/qemu/qemu_persist_ext2_test.py` 通过：GPT FAT32(/disk) +
  ext2(/persist)，真实写入笔记、重启读回、`/disk` 分区未变化，分区
  `e2fsck -fn` 干净。legacy persist 的启动自检和 `/persist/notes` 写入/读回
  探针也通过。
- `/persist` 的候选卷校验在 2 MiB 夹具上用生产格式化器重建，避免从 64 MiB
  镜像截取；`sf_fs_mount`/`sf_fs_probe` 对设备读取错误不再伪装成
  `SF_BAD_FORMAT`。宿主持久化/阶段/回复所有权测试的容量边界按当前卷大小
  校验更新为 `SF_FS_VOLUME_SECTORS`。
- ABI：`SfFileStat` 由 32 增至 56 字节，末尾追加 atime/mtime/ctime；ABI 参考
  916 项，`python3 tools/abi.py check build/abi-current.json`、
  `python3 tools/failure_semantics.py --check` 与
  `python3 tools/doc_lint.py --check-generated` 通过。

2026-11-18回复流所有权前置：Root私有ROOT/BORROWED/TAINTED门禁已接入真实块call，借用/隔离时先拒绝传输，精确seal/单调serial约束已知归还，未知/漂移保持隔离并撤销候选父权限。最终初始构建全宿主219.38秒、20次实际相关访客与三组实际门通过（批次588.77秒），ABI681保持。无候选driver RPC、真实驱动超时注入、普通后端或激活；完整新headCI/原始审计独立见PROGRESS。

## 可写盘启动后的密钥撤销检查

`python fox.py test --only qemu_trust_test` 依次验证撤销、重启、损坏撤销记录和恢复。
只读盘沿用启动期包自检。可写盘启动时不自动运行磁盘包。测试先确认撤销记录已经加载，
再由管理员在测试镜像上显式调用 `disk-packages-test`，检查模块仍可用、被撤销的应用
返回错误 13、备用密钥签名的应用仍能运行。普通用户、挂载异常或持久化服务未就绪时
均不得执行该探针。生产构建不包含该命令。

## 失败语义目录与 QEMU 确定性（R8）

- `build/release-evidence.json` 的 `complete` 表示用例记录与清单的成员一致。
  `coverage_complete` 还要求每个用例实际通过。聚合时核对文件名、用例名、
  类型和分组，拒绝重复字段与相互矛盾的结果。只选部分用例时，未知名称会在
  构建前报错。Linux 的 `qemu-host` 和四组 QEMU 产物只上传同一层级的用例
  记录和日志，宿主诊断另存为 `host-diagnostics`。
- 本地需要完整图形覆盖时，在构建前执行 `python3 tools/doom_asset.py --fetch`。
  只有 devices 组的 `qemu_doom_test` 缺少可选镜像时用退出码 77 表示跳过。
  Windows 发布作业先获取并校验 WAD，发布包不包含该资源。跳过与隔离单列，
  都不计入通过数。隔离中的用例不能提供本次发布所需的实测结果。

- `fox lint failure`（`python3 tools/failure_semantics.py --check`）校验
  `SYS_*`/`OP_*` 是否全部在 `tests/failure-semantics.json` 登记，并核对错误码、
  常量、测试名与包清单导入/导出上限；生成表位于
  [实现边界与 ABI](../architecture/IMPLEMENTATION.md)。
- `fox lint flake`（`python3 tools/flake.py --check`）校验
  `tests/flake-quarantine.json` 的负责人、到期日与用例名。未到期条目在
  `tools/test.py` 中跳过并写入 `quarantined` 证据；到期后自动重新执行。
  `python3 tools/flake.py --report` 生成 `build/flake-report.json`，包含当前
  隔离项数与 flake 率。
- 每次 `tools/test.py` 聚合运行把日期、用例数、隔离项、flake 率与到期状态追加到
  `build/flake-history.jsonl`；`python3 tools/flake.py --history 30` 输出 30 天窗口内的
  运行次数、缺失日期、峰值/均值/最新 flake 率与隔离项，Linux CI 上传该账本，连续
  30 天的 flake 率与隔离项可查。
- `python3 tools/flake.py --history 30 --fail-on-overdue` 是同一
  窗口的阻断门：存在超期隔离项时返回非零，Linux CI 在证据聚合后执行。
- `fox test --deterministic`（`python3 tools/test.py --deterministic`）默认使用
  单 vCPU、`-icount shift=0,align=off,sleep=off`、固定 RTC 基准与固定随机种子。
  共享 `VM` 明确请求多核时（例如 4 GiB 容量测试、SMP 和 IPC 矩阵的双核行），
  仅该次启动使用普通 TCG 并保留要求的核数，同时核对来宾串口报告的在线 CPU 数。
  FPU 超时隔离、Echo 与 Native 挂起恢复、带延迟回包的网络测试及 UDP 收包基准依赖实际计时。
  这些启动显式传入 `host_timing=True`，仅移除 `-icount`，保留单 vCPU、
  单线程 TCG、RTC 基准和种子。挂起、超时、延迟回包和中断断言仍须通过。
  UDP 基准由宿主按实时时间发包，来宾在 500 tick 内的接收率仍须达到 90%。
  同一进程内的其他启动继续使用原配置。Linux CI 的四个 QEMU 组均启用此选项，
  nightly 另跑一次非确定性完整套件作为时序对照。


## FAT32 迁移验证（2026-12-16）

- `python3 tools/test.py --only test_fat32 --only test_namespace_fat32 --skip-build`
  编译并运行两个宿主用例，不需要 QEMU。
- `test_fat32`（117 项断言）在 8 MiB 内存卷上执行：格式化、根目录、嵌套目录、
  8.3 与 ASCII LFN、跨簇读写、随机偏移读、截断收缩与补零扩展、重命名、删除、
  只读挂载拒绝写入、重新挂载可见性；随后验证 `SfFatStore` 的目录创建、代次递增、
  越界 resize、重挂载摘要校验与数据篡改拒绝。
- `test_namespace_fat32`（40 项断言）经真实命名空间客户端在 FAT32 卷上创建目录与
  文件、写入/读回、重命名、非空目录拒绝、跨目录移动、只读挂载拒绝创建与重挂载
  后删除。
- `tools/package/mkfat.py` 与 `services/fat32.c` 使用同一几何算法；构建脚本生成
  `/disk`、`/persist` 两个 64 MiB 卷。`qemu_test.py` 的坏头用例破坏 FAT32
  探测标识，要求挂载失败。坏摘要与坏签名分别修改包内已签名节和签名字节，
  要求资源卷仍可读取，但启动自检和显式运行都拒绝受损应用。可写用例只挂载
  临时副本，核对资源卷逐字节不变、持久卷只初始化首代空清单、原始镜像摘要不变。
- 信任策略测试共 18 次启动。两次固件拒绝之外，legacy 和 modern 各运行八次，
  包括两个只读启动分别验证旧签名应用和用途不符模块被拒绝。安装、迁移和撤销仍在
  可写盘验证。启动类型测试的 4 次启动也区分只读与可写。发布报告逐项核对两组
  测试的启动名称和结果总数，缺失、重复或总数不符时拒绝打包。
- 边界：本机没有 zig 与 QEMU，因此只直接运行了上述两个 gcc 宿主用例；完整构建、
  QEMU 启动、mkfs 与持久化重启场景需 CI 复核。FAT32 的 commit 是尽力而为顺序写，
  不再有旧双银行的 261 个操作边界故障注入。

## S1 工作负载场景（R1）

`tests/qemu/qemu_workload_test.py` 在 qemu `system` 组内运行，是 R1 工作负载骨架的
门禁。它把空白 FAT32 可写盘拷成 `build/workload.img`，以 `net=True` 启动（
`-netdev user` + `virtio-net-pci`），依次断言：`BOOT TESTS PASSED`、`SpiritFoxOS ready`、
`net: READY`；登出再以 root 登录；`mkfs /disk`；`runw /disk sf-edit.sfk notes.txt
hello-workload` 得到 `EDIT: saved bytes=14`，再以 `--append` 追加 `-round2`；`cat`
得到 `hello-workload-round2`；`runat /disk sf-files.sfk` 列出
`FILES: notes.txt type=5 size=21` 与 `FILES: total=2`；`run hello.sfk` 运行交叉编译
产物；`tcp 10.0.2.2 56003 workload` 取得 `tcp: reply ... "ACK:workload"`；最后比对
卷内容变化并打印 `WORKLOAD QEMU PASS`。

`runw` 的可写委派可能包含持久化提交，在 TCG 下创建/追加明显慢于只读操作，因此该
路径的应用等待预算放宽到 30 秒；编辑器客户端同样使用 30 秒超时。普通 `run` 仍保持
3 秒预算，避免把挂起掩盖成通过。

应用侧控制台读入已可用：`/dev/console` 以 `OPEN_READ` 打开后，每次读由 Fs 经
`OP_NS_CB_CONSOLE_READ` 向 Root 拉取至多请求字节，无输入返回 `SF_WOULD_BLOCK`；
Root 仍独占 pid 1 的 `SYS_CONSOLE_READ`。`test_namespace_mutations` 与
`test_namespace_frontend` 覆盖“无后端保持 `SF_WOULD_BLOCK`、有后端只搬运有界字节”
两种语义；端到端终端 `.sfk` 仍后置到 surface 协议可用之后。



## 覆盖率回归

下列两个目标直接使用产品解析器。固定样本回放和生成输入的轮数分别记录。

| 目标 | 被测代码 | 种子 |
| --- | --- | --- |
| `package` | `services/package.c` 容器布局 + `rust/sfcore` 清单 CBOR、app 预算、原生导入/导出/重定位校验 | 全部构建包 `build/*.sfk`、`build/*.sfmod` |
| `linux_image` | `services/linux_image.c` 的 ELF 校验、段装载、重定位与初始栈 | `build/linux_hello.elf`（ET_DYN） |

`tests/fuzz/harness.c` 实现覆盖率回调。Linux 用 `fork` 隔离输入，父子进程共享位图，子进程设有 5 秒超时。Windows 在进程内回放显式传入的固定文件，缺少子进程隔离和目录加载，报告中的 `generated runs=0` 表示没有生成新输入。Windows 版通过 [LLVM 的 COFF 节约定](https://github.com/llvm/llvm-project/blob/llvmorg-18.1.8/compiler-rt/lib/sanitizer_common/sanitizer_coverage_win_sections.cpp) 标记插桩范围。任一目标未注册覆盖率回调都会使回归检查失败。

固定样本放在 `tests/fuzz/corpus/`。Linux CI 的 smoke 检查为每个目标分配 20 秒，[夜间作业](../../.github/workflows/fuzz-nightly.yml) 为每个目标分配 15 分钟。运行证据位于 `build/fuzz/`。

以公开接口为界的覆盖：签名验证（Ed25519、密钥策略）不在 fuzz 范围内；`sf_package_parse` 是验签前的结构解析视图，仅供 fuzz 与离线分析，运行时装载仍只经 `sf_package_open_trusted`。


## 临时候选能力与CI接续（2026-11-18）

2026-11-18当前组合已完成：含初始构建、冻结源码的完整宿主226.06秒通过（ABI681、旧680逐值保持），八次新临时能力+六次原hold真实访客262.52秒通过；两组实际发布门绑定各37项来源、并集39项及同一七项原始构建产品。九组AST证据负例共2260检查通过，其中stage490。原host-only结果保留空guest字段，没有把专项拼成完整套件。签名故障夹具已恢复。此前216.7秒来源清单夹具失败不计通过；本地完整VM及完整发布仍未验证，按已授权草稿+托管完整验证路线继续。

重现命令：`python tools/test.py --host-only`，随后在同一源码构建运行`python tests/qemu/qemu_persist_stage_test.py`（八次）及`python tests/qemu/qemu_persist_hold_test.py`（六次）。仅专项通过时不得运行/声称完整发布通过。暂存与丢弃发布门分别核对实际源码和七项原始产品，synthetic AST输入仅验证门禁拒绝行为。

同日USB/GUI CI修复另在隔离工作树验证：显式选择实际HID鼠标并回读，要求反向坐标变化；三次USB与GUI及完整宿主通过。PR38组合另通过USB与四次能力撤销访客。Windows绝对预算现为120分钟，单VM期限及完整清单不变；配置与文档示例一致，见[CI配置](CI.md)。旧失败/取消与各新head托管结果分别记录。

## Windows/Linux CI 兼容修复（2026-11-08）

本轮在 Windows x64 / Python 3.14 / Rust 1.99.1 / Zig 0.13.0 上重新执行 `python tools/test.py`（包含初始构建），3150.79 秒、退出码 0。宿主、集成和全部既有 QEMU 场景通过，包含网络独立/磁盘共存、GUI 输入/真实扫描输出、IOMMU、1/2 CPU 线程、会话、持久化/更新/故障恢复与旧事务盘升级。日志 `build/ci-final-full-20261108.log`，机器结果 `build/ci-verified-test-results-20261108.json`，证明 `.cache/ci-full-proof-20261108.json`。此前因额度中断或启动 IRQ 观察时序失败的尝试不计为完整通过。

- 实际宿主 DLL 重现 Rust/Zig 的 `___chkstk_ms` 重复定义；适配后的 DLL 链接、SHA-256 `abc` 标准向量及 32 KiB 栈分配/探测执行通过，原始 Cargo 归档摘要保持。5 组真实 COFF 归档检查覆盖索引定位、精确删除、保留其他成员及拒绝混合/错误归档。
- 网络测试保留 DHCP、流量及非零 IRQ/驱动日志断言，延迟 UDP RX 后再观察；两种配置专项连续复测通过，随后再次通过统一完整套件。GUI 保留交互/校验和断言及 5 张截图、23 项真实像素探针，使用回环 TCP QMP 和 LF 串口命令兼容 Windows。
- 600 项编译 ABI 参考和采集一致（`f782093543486057b7cfa6567049a27723c72bdf65405bf01551a7e80b7d4b02`），未修改共享头文件、系统调用编号和包/盘格式。默认三密钥策略已恢复，七项交付摘要与已验证产物逐项相符。
- 发布门与实际 ZIP 离线检查通过：CRC、全部清单条目及七项运行产物摘要、空 PATH/无密钥/无构建目录的 14 项工具检查。文档定稿后重打包核对，最终证明 `.cache/ci-release-proof-20261108.json`。
- 完整工作流 YAML、依赖目标、手动命令和各类失败定位见 [CI 配置](CI.md)。Windows 预算 90 分钟，Linux `--host-only` 预算 30 分钟。托管检查须按新提交独立核对，不能沿用作者旧提交的绿色结果；本地通过不等同托管通过。

以下为此前各轮历史记录，环境和日期属于相应轮次。

日期：2026-10-24；最近验证：Windows x64（含主分支既有 Linux 验证记录）；Zig 0.13.0；QEMU TCG、q35、qemu64+NX、单核。

执行 `python3 tools/test.py`，构建时启用 `-Wall -Wextra -Werror`；自动测试完整运行于 128、256、512 MiB。输出日志与机器结果保存在忽略提交的 `build/`。

## Linux x64 重新验证（2026-10-23）

工作区迁移到 Linux x64 后，用系统 QEMU/OVMF 与工作区 Zig 0.13.0 重新构建并运行整套测试：

- 宿主：116 条基础服务、35 条存储、108 条 openat、83 条截断、908 条 IPC、42 条内存、229 条 IOMMU、4069 条版本、21 条信任撤销，以及事务/更新/截断故障场景全部通过。
- Python：11 组包测试（含 1500 次变异）与 2 组 FAT32 宿主测试通过。
- QEMU：128/256/512 MiB 正常启动、六种存储故障、持久化/更新/版本/IOMMU/安全/openat/截断/信任撤销场景全部通过。
- 结构整理后运行 `python3 tools/test.py --skip-build` 完整通过，用时 506.34 秒；`build/test-results.json` 记录精确 EFI、磁盘与公钥摘要。整理前的功能基线运行用时 488.34 秒；差异来自环境抖动，结果一致。

Linux 下 OVMF 文件名因发行版而异，QEMU 测试同时识别 `OVMF_CODE.4m.fd`、`OVMF_CODE_4M.fd` 与 `OVMF_CODE.fd`；临时文件统一放在工作区 `.cache/`，不依赖 `/var/tmp` 权限。

## 宿主验证

- 116 条基础 C 服务断言：状态转换、十类阻塞资源、依赖环链、pinned 模块、generation、句柄所有者、独立/共享偏移、路径根边界与非法 UTF-8、只读文件、部分管道 I/O、空写、EOF、poll、进程回收。
- 35 条存储 C 断言：virtqueue 布局、块边界和片段范围、磁盘文件偏移、挂载租约、dup 生命周期、排空拒绝、目录引用、只读写入与创建拒绝、卸载后句柄失效。
- 9 组包测试：所有构建包、SHA-256 边界向量与百万字符向量、RFC 8032 Ed25519 标准向量、头部/长度溢出/截断、段布局/W+X/保留字段/非零填充、签名篡改和未知公钥、非规范 CBOR/重复键/非法编码/嵌套深度，以及缺失/错误类型/不兼容的应用 ABI。
- 固定种子执行 1500 次随机单比特包变异，全部被同一份 C 加载器拒绝。此项为有界变异测试，不宣称完整模糊测试覆盖；覆盖引导 fuzzing 见上方 2026-12-12 节。
- 2 组 FAT32 宿主测试：驱动与固定文件存储、命名空间目录操作；与用户态服务共用同一驱动。
- 事务 C 测试共用真实引擎：261 个写/flush 边界 × 三种故障模式，共 783 个失败场景；覆盖丢失、部分持久化、撕裂、持久化后报错。恢复后的关联文件必须同属完整旧版或新版。另测确认提交、银行损坏回退、双损坏拒绝、同 generation 拒绝、保留字节、非法路径、文件大小及 generation 上限。
- 229 条 IOMMU C 检查：ACPI 校验和、RSDT/XSDT、DMAR 长度/范围/重复、DRHD segment、端点覆盖；独立页表遍历验证获授 IOVA 的每个半扇区、前后边界、其他请求者和 CPU 物理地址均不能意外获得映射。
- 更新状态机与真实事务引擎组合测试：规范编码、截断与逐位变异、身份及槽约束、首装失败；stage/begin/confirm/rollback 四个提交点各 261 个边界 × 三种故障，共 3132 个失败场景。恢复时包摘要、状态和回退槽保持一致，未确认试运行不会升级为已确认。
- 4069 条版本策略检查：规范数字版本、最大 32 位分量、溢出/前导零/后缀拒绝、整数次序而非字符串次序、降级/同版本换包拒绝和精确重装识别，以及 1000 次固定种子版本字符串往返。与用户态安装器共用 `services/version.c`。
- 368490 条 SDK 宿主检查：以宿主 C 库和明确的接口期望值为独立参照，覆盖内存/字符串/ctype 固定与随机输入、1000 组 strtol/strtoul、700 组格式化、0 到 40 字节截断的返回值/终止/字节一致性、100 组随机 bsearch，以及全部 256×256 字节对的有界比较。比较函数核对符号，分词首调用与续调用分开，不完整十六进制前缀按明确值及偏移核对，二分查找验证匹配成员而非重复键下的相同下标。`long` 宽度与 `%p` 形式分别按宿主 ABI 和 SDK 约定断言；SDK 自身不调用宿主库，也不含 syscall、分配、全局状态或流。

## QEMU 端到端

三个内存配置均验证以下实际行为：

1. UEFI 签名校验、ExitBootServices、Core 0 与 CPL3 sf-init。
2. 无磁盘文件服务和 sfexec 时，回显服务先从 bundle 启动并完成 IPC。
3. 准入关闭拒绝新引用，忙卸载与依赖阻塞，取消恢复，新旧进程代并存，撤销旧端点。
4. RAMFS/独立偏移/dup/进程句柄边界、管道 seek/WOULD_BLOCK/部分读取/EOF/poll。
5. 真正的 RWX 进程装载计划拒绝；能力转移数量伪造拒绝；队列容量与背压；阻塞接收截止时间。
6. sf-native 在独立用户态地址空间处理装载 RPC；hello.sfk 通过命名空间控制台对象输出，退出释放租约。
7. 普通应用伪造句柄、内核指针、特权创建和权限放大拒绝。
8. 用户写 supervisor 页、UD2、执行 NX 栈分别触发对应任务异常；回显服务继续健康。
9. 非合作死循环被时钟抢占并由管理器停止；运行时死亡能诊断、其他服务存活、运行时可重启。
10. 串口 help/modules/echo/运行应用/停止重启模块/写读文件/列目录/selftest/shutdown。
11. 用户态 virtio-blk 只读设备、拒绝越界与不对齐请求、拒绝写入；挂载依赖阻止停止驱动，打开与复制句柄阻止卸载，取消后恢复服务。
12. 停止后的旧驱动仍存活时，禁止新实例映射同一 DMA 区；销毁旧地址空间后才能重新授权。实际空闲驱动死亡触发设备复位，旧文件访问失败，之后重启驱动与挂载成功。
13. `disk-echo.sfmod` 和 `diskhello.sfk` 未装入 boot bundle，从真实 virtio 测试盘读取并独立验证签名后运行。磁盘包通过顺序上传交给隔离的 native 运行时。
14. 额外六个 256 MiB VM 场景：缺盘、坏 FAT32 头、坏包摘要、文件摘要正确但应用签名错误、可写介质拒绝、QEMU blkdebug EIO。均保留可用的串口、RAMFS、bundle 应用和回显服务；坏签名应用没有执行。

M5 回归为 151 条 C 断言、14 组 Python 测试中的包/只读格式部分、2000 次固定种子变异和九个 QEMU 启动用例。只读场景运行前后磁盘 SHA-256 不变。M6 增加事务测试和九次持久化 VM 启动，总共十八次 VM 启动：

- 显式设备写权、拒绝无设备/未知写权、写范围阻止覆盖只读区域、半块顺序校验、实际 dirty 资源阻止卸载并恢复准入。
- 持久化笔记、两次签名安装的 A/B 切换、卸载与驱动重启后重新挂载；成功状态等待实际设备 flush。
- 重新启动后 generation、笔记和 installed 应用保留；读操作不修改盘。
- 重新计算存储摘要后的坏签名包仍不能执行；bundle 应用继续可用。
- 最新银行损坏回退上一完整 generation。
- blkdebug 注入 OUT 和 FLUSH EIO：不输出写入成功，卷停止准入，重启恢复。
- 写到备用银行中段时注入错误并配置 QEMU 暂停，QMP 确认 io-error 后强制终止该 VM，再启动恢复旧版文件和包。记录已清零后才复用银行。

测试原始 `persistent.img` 与只读底区保持不变，只写副本的事务区域。机器结果附带 EFI、两种存储镜像和公钥摘要；打包工具拒绝与已验证摘要不符的镜像。`build/qemu-persist-*.log` 保留九次持久化启动的串口记录。

2026-11-12 磁盘逻辑扇区：`tests/host/test_storage.c` 追加 ATA IDENTIFY 逻辑扇区解析、
512 字节偏移映射与共享块桥断言，覆盖 4096 字节逻辑块中 512 字节写入的读-改-写、未覆盖
字节保持、写后缓存读取、失败重试、半块配对和 FLUSH 丢弃未完成半块后的重新配对。
`tests/qemu/qemu_hardware_test.py` 分别以 512 字节的 `ide-hd`、`nvme` 和
`nvme,logical_block_size=4096,physical_block_size=4096` 各启动两次。三个场景均写入
持久笔记，离线核对清单代数增加 1 和笔记字节，再重启读回并比较整个磁盘。测试覆盖
批量请求回退、4Kn 读改写与 FLUSH 路径。QEMU 的 IDE/AHCI 模型只接受 512 字节逻辑扇区，
AHCI 的 4096 字节路径未在 QEMU 覆盖，需真实硬件确认。

## VT-d 与 modern DMA 端到端

另增加十五次 VM 启动，与前述十八次合计三十三次：

- 128/512 MiB Intel VT-d + modern PCI ACCESS_PLATFORM 完整正常存储/生命周期回归。
- 两次有实际设备请求的负例：IN 数据写入未授权内核页、请求头从未授权内核页读取。VT-d 记录 source `00:05.0`、目标地址及读/写原因；内核 canary 保持 `0xa5`，context 撤销，驱动终止且新驱动授权被内核拒绝，回显与 bundle 应用仍正常。
- 普通应用访问内核 VT-d MMIO 页实际触发页故障；不能调用 root 专用 DMA 状态查询。
- 拒绝会绕过平台 DMA 的 legacy 设备，以及重复 DMAR 的固件配置；继续保留控制台与普通应用。失败场景原始盘 SHA-256 不变。
- 在 modern/VT-d 模式重跑全部九次持久化 VM，包括 OUT/FLUSH EIO、签名包、损坏回退与提交中断恢复。

结果记录 `iommu_qemu=true` 和 `iommu_host_assertions=229`，打包必须包含完整隔离回归；日志为 `qemu-*-iommu.log` 与 `qemu-persist-iommu-*.log`。驱动使用的总线地址与 CPU 物理地址刻意不同，避免以恒等映射掩盖 DMA 旁路。

测试仅覆盖当前受限原型。已有 VT-d 对指定 QEMU 配置中 RAM DMA 的读写隔离；没有 IRQ 重映射、任意设备/ACS 分组、真实硬件复位失败、在途 DMA 拔出、物理断电、多核、符号链接、在线状态迁移或完整设计验收的结论。早期计时器/IRQ 资源注入仍只是回收条件测试。

## 应用更新健康确认

在前述三十三次启动基础上，legacy 与 VT-d/modern 各增加十四次，共六十一次 VM 启动：

- 安装只提交 PENDING；重复安装拒绝，两个 installed 入口都先持久提交 TRYING，再执行，退出 0 后完成确认事务。
- 首次坏更新失败回到未安装；已有版本下，页故障、退出 42、死循环超时均回退原已确认包，笔记保留。
- 拒绝不同应用身份，拒绝正确签名但不同摘要的候选替换；重算文件/选择记录摘要的坏签名包仍拒绝。
- PENDING 可跨重启；TRYING 期间强制终止 QEMU，下一次挂载先持久回退，不自动重试坏更新。
- 开始试运行写 EIO 时不执行；恢复写 EIO 时拒绝持久化挂载；确认前清单写 EIO 时已落盘的选择记录令下一次挂载 fail-closed。扇区级故障无法区分试运行与确认对同址选择记录/清单的写入，确认提交被拒绝的语义由 `qemu_persist_fence_test` 的 unknown 诊断覆盖。
- 旧单字节选择器经认证读取，下一次安装迁移；新记录非法保留字节即使卷摘要正确也拒绝挂载。

最终源码已构建后，`python3 tools/test.py --skip-build` 完整通过，耗时 227.14 秒，输出为 `build/update-final-test.txt`。最新结果含 `update_fault_scenarios=3132`、`update_health_qemu=true`。打包门同时要求完整更新回归和精确镜像摘要；串口输出仍在 `qemu-persist-*.log`。协议和不包含的数据副作用回滚见 `../architecture/PERSISTENCE.md`。

## 已确认版本策略

在上一轮六十一次启动上，legacy 与 VT-d/modern 各增加七次，共七十五次。每种传输都覆盖：

- 0.2.0 已确认时，拒绝 0.1.0；精确重装 0.2.0 返回 UNCHANGED，整份磁盘字节和 generation 不变。
- 0.3.0 页故障候选失败后下限仍为 0.2.0；健康 0.3.0 确认后才提高下限。此后拒绝相同版本的不同包，重启仍保留 0.3.0。
- 四个签名正确但版本不合规范的包（缺分量、前导零、溢出、预发布后缀）均拒绝安装，磁盘不变。
- 人工构造旧格式 PENDING 状态，候选为低版本、同版本不同摘要或非法版本。installed 执行时仍拒绝，不执行入口，持久回退已确认包。
- 继续执行全部确认写 EIO、试运行中断、银行损坏和重启恢复用例；版本下限与已确认包共用同一事务结果，没有第二份计数器需要协调。

最终源码已构建后，`python3 tools/test.py --skip-build` 完整通过（271.37 秒）。结果同时具有 `version_policy_host=true`、`version_policy_qemu=true`；打包门拒绝缺失这些标记的旧结果。完整本轮日志为 `build/version-final-test.txt`。此策略不提供离线旧盘回放保护、TPM 可信计数或密钥撤销。

## 权限边界与驱动失效回归

基于 `9a25ac6` 的审查与修复见 `SECURITY.md`。新增宿主测试直接链接真实内核实现：908 条 IPC 检查覆盖端点循环创建/关闭、派生和跨任务引用、撤销唤醒、退出清理及 generation 退休；42 条内存检查覆盖跨页/只读/范围边界、MMIO 拒绝且不产生部分复制、普通 DMA RAM 正常复制。审查基线在新增两组测试分别失败，修复后全部通过。

所有启动 VM 中，非特权应用执行 128 次端点创建/关闭，退出 -7 的应用及时返回该退出码，非 canonical RSP 在返回用户态前被隔离。modern 驱动实际使用四页设备 MMIO 作为 LOG/SEND 指针，另验证拒绝的 RECV 不消费消息也不安装阻塞缓冲，随后继续正常 I/O。

在上一轮七十五次基础上增加两个可写盘 VM，共七十七次：legacy 与 VT-d/modern 均先确认应用与笔记，再以 -7 终止驱动，验证已打开笔记句柄、写入、installed、安装和状态全部失败关闭，盘字节不变，dirty 引用可以释放。先运行 bundle 应用以复用死亡任务槽，再卸载/停止/重启/重挂载驱动，恢复原数据和应用，generation 保持 5；modern 再触发真实 DMA 故障，确认隔离后的持久化入口仍拒绝缓存。

最终源码构建后，`python3 tools/test.py --skip-build` 完整通过（287.34 秒），输出 `build/security-final-test.txt`，实际日志计数为 77 个 VM。结果包含 `security_host=true`、`security_qemu=true`、`ipc_host_assertions=908`、`memory_host_assertions=42` 以及全部已有完整回归标记与镜像摘要。打包门对缺少安全标记的旧结果作拒绝测试，通过后才生成发布包。当前仅报告本地测试结果。

## 目录能力与 openat

新增 108 条宿主检查直接链接 `services/namespace.c`：目录类型、根锚定、路径逃逸/别名拒绝、所有者与 generation、读写权限衰减、UTF-8 与 95 字节边界、独立/共享偏移、父关闭后子句柄、进程回收、挂载准入和容量失败时引用回收。包测试增加第十组，覆盖签名 namespace.read 请求的十种类型/数组/精确匹配组合及错误公钥。

每次正常启动实际运行只读目录授权应用。另在上一轮 77 次 VM 基础上增加 legacy/modern 两个目录能力专项 VM，共 79 次：无授权时拒绝；runat 成功相对读文件；拒绝无请求声明、模块、缺少应用与非法目录；连续 40 次故意遗留文件的进程仍全部清理；页故障和超时后可卸载/重启/重挂载并再次读取。已有安全 VM 同时验证只读授权读取持久化笔记不改盘、已安装包不能自动获得未声明能力、驱动死亡后应用读取被拒绝。

最终产品源码构建后，`python3 tools/test.py --skip-build` 完整通过（320.67 秒），日志 `build/openat-final-test.txt`。共 108 条新增 openat 检查、950 条已有内核检查、151 条基础/存储断言、229 条 IOMMU、4069 条版本、783 个事务与 3132 个更新故障场景、15 组 Python 测试和 79 个 VM。发布门要求 `openat_host_assertions=108`、`openat_qemu=true` 及全部已有标记与精确镜像摘要；缺标记的旧结果拒绝测试通过。

## 统一截断与补零扩展

新增 83 条命名空间检查：句柄所有者/generation、写权限、只读节点与特殊对象拒绝、缩短/补零/空洞、dup 共享偏移保持、容量边界、后端失败时节点长度不变。真实 resize/事务引擎完成 474481 条检查，在缩短、扩展、清空、首次扩展四种转换的 261 个写/flush 边界分别注入三种故障，共 3132 个场景；恢复的数据只能是完整旧版或新版，三个保护文件保持原字节，同长度操作不写盘。

在上一轮 79 次 VM 上，legacy 与 VT-d/modern 各新增八次，共 95 次。验证最大容量、零扩展、清空、截断后再扩展不会暴露旧尾部、重启恢复、非法参数和同长度操作整盘不变、只读文件应用 RPC 拒绝、已安装包与更新/版本记录不变。实际 OUT/FLUSH EIO 不输出成功，卷关闭并释放 dirty 资源；银行中段暂停后终止 VM，重新启动恢复已确认文件与应用。原始构建盘和只读底区保持不变。

最终产品源码构建后，`python3 tools/test.py --skip-build` 完整通过（386.03 秒），日志 `build/truncate-final-test.txt`，机器结果包含 truncate_host_assertions=83、resize_fault_scenarios=3132、truncate_qemu=true 及全部已有标记和精确镜像摘要。打包门对缺少新增标记的旧结果作拒绝测试。详细语义及安全擦除限制见 `../architecture/NAMESPACE.md`。

## 构建时签名信任策略

新增六组宿主测试，使用与固件和服务相同的 C 验证器，覆盖多公钥、模块/应用用途、未知与撤销密钥、重复策略、8-key 上限、key_id 冒用、严格 JSON、离线查询/验证工具及 1000 次固定种子签名包变异。临时测试公钥不进入正常交付策略。

新增十次真实 VM：两次固件拒绝（应用专用密钥与有模块用途但已撤销密钥签署 bootstrap），legacy 与 modern 各四次验证重叠轮换、已确认旧密钥撤销后的失败关闭、新密钥已确认包继续执行，以及旧密钥待试运行候选撤销后回退。未知/撤销/用途错误的直接运行和安装不改盘；已确认包本身撤销时，执行和依赖旧版本认证的安装均拒绝。测试结束按原有效公开策略重建，核对 EFI、两种盘、公钥与策略摘要恢复一致。

最终源码已构建后，`python tools/test.py --skip-build` 完整通过，耗时 461.53 秒，实际 105 次启动，输出 `build/trust-final-test.txt`。包含全部原有 C 边界/故障测试和 21 组 Python 测试（3000 次变异）。结果 `build/test-results.json` 新增 trust_policy_host=true、trust_policy_host_groups=6、trust_policy_qemu=true、trust_policy_qemu_boots=10，发布门同时要求新增标记及 `trust-policy.json` 的精确摘要。规范化后的 EFI 时间戳/可选校验和亦已通过完整启动回归；生产信任链与在线策略更新仍未实现。

## 默认签名角色分离与旧应用迁移

默认模块与应用签名者改为两个不同开发公钥，实际构建的模块与应用分别按对应公钥验签。第七组信任宿主测试检查实际包、反向签名的用途拒绝及相同公钥配置拒绝；签名私钥均不进入交付文件。

信任专项现在先执行并恢复原策略，再运行全部标准 VM。legacy 与 modern 各增加两次迁移测试：显式过渡策略允许旧模块公钥的应用用途，先安装确认旧应用，再确认独立应用公钥的更高版本；严格策略重启后已确认新包继续运行，旧签名直接运行/安装被拒绝且整盘字节不变。原有应用用途/撤销 bootstrap 拒绝改用当前真实应用签名者，模块用途应用拒绝改用当前真实模块签名者，外部密钥轮换和撤销回归保留。

最终源码构建后，完整 `python tools/test.py --skip-build` 通过，耗时 486.45 秒，共 109 次实际启动、22 组 Python 测试与 3000 次变异，日志 `build/separate-keys-final-test.txt`。结果为 trust_policy_host_groups=7、trust_policy_qemu_boots=14、separate_signing_keys=true，并绑定 EFI、两种盘、两个公钥与公开策略六个摘要；发布门拒绝旧标记或文件摘要不一致。原始模块公钥不变，四轮策略构建保持两份现有种子，最终交付恢复为原有效策略，未遗留测试 VM。

## Native 参数 ABI 与命令行

新增 8155 项参数 C 检查，验证 512 字节边界、1000 次固定种子往返、规范偏移/终止、数量和长度破坏、头部别名、引用/空串/转义及非法词法。真实 SYS_SPAWN 负例检查非法数量和指向头部的参数偏移，均在创建子进程前拒绝。

legacy 与 modern 各新增一个参数 VM：带参数的普通、目录委派、installed 调用均通过；未提供额外参数保留旧布局。写参数页触发隔离页故障，随后回显及十次进程重用正常。非法引号/数量在 PENDING 更新试运行前拒绝，磁盘不变；有效参数调用完成健康确认，参数本身不落盘。所有目录及描述符可正常回收并卸载。

最终源码构建后完整 `python tools/test.py --skip-build` 通过，547.21 秒、111 次实际启动，日志 `build/arguments-final-test.txt`。全部已有签名、设备、内核、命名空间与事务/故障回归通过，交付六个摘要一致。结果和发布门增加 arguments_host_checks=8155、arguments_qemu=true；协议与尚未冻结的装载计划 ABI 见 `APP_SDK.md`。

## 显式环境与调用隔离

新增 12034 项 C 环境检查，覆盖 1000 次规范往返、8+8 数量/512 字节总界限、名称与重复项、空值/缺失、偏移/保留字段和失败时输出不变。旧 8155 项参数检查保留。

legacy/modern 各新增一个 VM：runenv/runenvat、引号空串与字面量、环境查值、无环境继承、私有只读页写故障后的隔离与回收、installed 健康确认、非法环境在 TRYING 之前拒绝且磁盘不变。环境字符串不写入持久化记录；内核复制规范字节，SDK 另校验环境名称和重复项。

最终源码构建后完整 `python tools/test.py --skip-build` 通过（602.82 秒、113 次启动），日志 `build/environment-final-test.txt`。原有签名、内核、设备、存储及全部故障回归通过；六项交付摘要一致。结果和发布门增加 environment_host_checks=12034、environment_qemu=true。

## 位置无关 native 与相对重定位

新增六组宿主测试，直接调用真实包解析器和用户态映像准备器，验证精确页字节、容量失败不改输出、三个合法基址、0/1/256 项、非法目标/加数/子表、ELF 导入/REL/RELR 拒绝及 500 次已签名记录变异。每个正常启动实际并发两个独立 PI 进程；复现的共享 native 回复端点串扰改为独立端点并在重启时撤销重建。

legacy/modern 各增加首次启动及重启，共四次 native VM：两种实际基址，数据/函数/BSS 修正、代码页写故障、argv/env、签名正确的非法重定位拒绝且不改盘、PI 安装健康确认、重复运行回收与重启继续运行。

最终源码构建后完整 `python tools/test.py --skip-build` 通过（550.52 秒、117 次启动），日志 `build/native-final-test.txt`，包含 28 组 Python 测试/3500 次变异和全部旧回归。六项交付摘要一致；发布门增加 native_relative_host_groups=6、native_relative_mutations=500、native_relative_qemu=true、native_relative_qemu_boots=4，并验证旧结果缺标记时拒绝打包。完整范围见 NATIVE.md。

## 文件 RPC 的独立长度边界

新增 353 项 C 检查直接链接产品 file_rpc.c 和 namespace.c，包括数据区前后保护字节、合法 256 字节读取/写入、大目录的有界枚举、257/512/2^31/UINT32_MAX 拒绝、不触及后端/控制台、不改变偏移或节点，以及只读子句柄和根关闭后子文件保持。

旧产品分发器提取基线在 257 字节枚举应拒绝处失败，日志 build/file-rpc-baseline-test.txt。宿主绕过了内核传输前置条件；现有 SYS_SEND 已拒绝 length>256，这不是曾能通过正常 IPC 触发的系统漏洞。

rpcprobe.sfk 在 legacy/modern 各一个 VM 检查四种超长请求直接在发送处返回 SF_INVALID；之后完整读取大于 256 字节的磁盘文件、正常写控制台、以只读权限访问持久笔记，连续十二次调用后仍可卸载和停止驱动。VM 并不声称超长请求进入服务后才拒绝；服务自身的边界由上述独立宿主检查覆盖。

最终源码构建后完整 `python tools/test.py --skip-build` 通过（562.15 秒、119 次启动），日志 `build/file-rpc-final-test.txt`。全部既有回归、28 组 Python 测试/3500 次变异和六个交付摘要一致。发布门增加 file_rpc_host_checks=353、file_rpc_qemu=true、file_rpc_qemu_boots=2，缺少标记的旧结果拒绝打包。

## 块设备私有回复与冷并发读

旧通道在真实 legacy VM 的 channel-test 中将两个只读应用的冷读取都误判失败，退出码 13/13，日志 `build/qemu-persist-block-channel-baseline.log`；磁盘未变且可正常关机。修复后 native、块设备与应用 namespace 回复分离，块设备每次实例均重新建立回复端点。

新增 legacy/modern 两个 VM，每种传输八次并发冷读、卸载、停止、启动、挂载，检验目录/文件/任务/端点引用回收、驱动回复代次与持久字节保持。完整 `python tools/test.py --skip-build` 通过（580.69 秒、121 次启动），日志 `build/block-channel-final-test.txt`，原有全部回归继续通过。结果和发布门新增 block_reply_channel_qemu=true、block_reply_channel_qemu_boots=2，六项镜像/公钥/策略摘要一致；旧结果缺标记时拒绝发布。

## Echo 每实例回复与实际分配失败

73108a7 基线的真实 echo-channel-test 复现 e=1/a=2/b=0，原共享 manager 队列消费应用请求；日志 build/qemu-persist-echo-channel-baseline.log。修复采用每实例私有回复端点并检查 PID、service、发送者及请求 ID，终止后撤销。

新增 legacy/modern 两个 VM，各四十次并发冷目录读取与 echo 请求、停止/启动和重新挂载。echo-capacity-test 实际耗尽能力槽，分别触发服务端点及私有回复分配失败，确认状态退回 STOPPED、已分配对象回收、释放后重新启动成功。正常启动仍验证新旧代并存，磁盘字节与笔记保持。

最终源码重建后完整 python tools/test.py --skip-build 通过（628.35 秒、123 次启动），日志 build/echo-final-resumed-test.txt；全部原有回归、28 组 Python 测试/3500 次变异和六项交付摘要通过。结果与发布门新增 echo_reply_channel_qemu=true、echo_reply_channel_qemu_boots=2。此前额度中断的批次不是完整通过结果。

## 认证包类型与启动意图

基线 run echo.sfmod 无附加参数会等待应用期限后返回 SF_TIMEOUT=9，原始日志 build/qemu-persist-launch-kind-baseline.log。专项使用正确密钥签署的两种有效包：把 APP 放入启动模块位置时拒绝 code=2 并继续启动；把 MODULE 改名 .sfk 仍拒绝应用运行；有效 APP 使用 .sfmod 后缀仍由 native 成功运行。

legacy/modern 各十二轮，每轮七种拒绝（含无参数、runat、runenv、runenvat、native 与设备模块），随后正常运行普通和 PI 应用、echo；错误安装仍由既有策略拒绝，盘字节保持并能卸载/停止。最终源码构建后完整 python tools/test.py --skip-build 通过（687.44 秒、125 次启动），日志 build/launch-kind-final-test.txt；全部原有回归和六项交付摘要一致。发布门要求 launch_kind_qemu=true、launch_kind_qemu_boots=2，旧结果缺失时拒绝发布。

## M2 依赖代次和租约事务

旧 manager.c 在独立宿主替换提供者槽后，错误允许已停止消费者绑定新登记，基线在该断言失败，日志 build/manager-dependency-baseline.txt。新测试直接链接产品 manager.c，共 25080 项检查、一千次相同/不同 ID 的提供者替换和回收，以及同一登记重启、非法位图、代次耗尽、多提供者计数溢出与停止不平衡时的全状态保持。普通应用尚未开放这些管理器内部 API。

每次正常 VM 启动执行独立管理器图的真实替换测试，输出 DEPENDENCY GENERATION TESTS PASSED，再继续系统服务与设备/应用测试。最终源码构建后完整 python tools/test.py --skip-build 通过（678.98 秒、125 次启动），日志 build/manager-dependencies-final-test.txt；全部原有回归及六项交付摘要一致。发布门要求 manager_dependency_host_checks=25080、manager_dependency_qemu=true，旧结果拒绝测试通过。协议边界见 LIFECYCLE.md。

## Echo 死亡与有界自动恢复

97101 项 C 策略检查直接链接产品 supervisor.c，覆盖一千条固定种子重启轨迹、退避前拒绝/期限到达、最多十六次配置边界、重复 begin、启动失败、显式停止/重试、稳定时间的前一 tick/精确边界、时钟回退以及 UINT64_MAX 饱和。

新增 legacy/modern 两个 VM，通过 root 诊断实际终止 echo PID。前三次自动重启且继续 ping，第四次不稳定死亡进入 BLOCKED；shell、普通和 PI 应用、持久笔记继续工作。显式启动重置预算，手停后等待也不会复活，连续运行到稳定标志后再次故障获得新预算；重复十二次手动停启验证资源回收，持久字节保持。

最终源码构建后完整 python tools/test.py --skip-build 通过（736.3 秒、127 次启动），日志 build/echo-supervision-final-test.txt；全部原有回归及六项交付摘要一致。发布门要求 supervisor_host_checks=97101、supervisor_qemu=true、supervisor_qemu_boots=2，缺标记的旧结果拒绝发布。这里检测实际死亡，不宣称已检测存活但挂起的服务。

## Echo 周期健康、挂起和认证回复协议

新增 legacy/modern 两个 VM，通过 root 专用请求使当前 echo 真正进入可抢占自旋；100 ms 接收期限后，监督回收旧进程并按已有预算重启。另让同一认证实例的下一次应答返回 SF_DENIED 或错误操作码，即使发送者/请求 ID/载荷正确也触发失败。前三次故障恢复，第四次挂起进入 BLOCKED；显式重试后普通/PI 应用、笔记、六轮冷目录并发读和卸载/停止仍通过，磁盘保持原字节。

最终源码构建后完整 python tools/test.py --skip-build 通过（761.42 秒、129 次启动），日志 build/echo-health-final-test.txt。原有死亡预算/稳定周期、97101 项策略、25080 项管理器和全部已有回归继续通过，六项交付摘要一致。发布门要求 echo_health_qemu=true、echo_health_qemu_boots=2，缺少标记的旧结果拒绝发布。覆盖内置 echo 的指定协议，不替代通用服务语义或硬件健康验证。

## Native 事务启动、租约排空与有界恢复

新增 legacy/modern 两个 VM：实际耗尽根能力槽，分别触发回复端点与服务端点分配失败并回到 STOPPED；共享空闲接收端点创建真实服务进程直至进程容量不足，确认根端点槽仍有空间，再验证 native 创建进程失败回收两个端点。释放后成功重建并继续执行应用。

native-drain-test 持有两个真实读取应用：忙显式停止保留 ACTIVE；终止实际 native 后进入 DRAINING、拒绝新启动，原应用文件 RPC 仍成功，租约释放后后台恢复。另以死亡、自旋、错误健康状态触发三次恢复，第四次错误操作码进入 BLOCKED；停止时不会复活，显式启动后静态/PI/环境/目录应用继续工作，十二次停止/启动回收通过，整盘字节不变。

最终源码构建后完整 python tools/test.py --skip-build 通过（778.66 秒、131 次启动），日志 build/native-lifecycle-final-test.txt；97101 项共享监督策略、25080 项管理器和全部原有回归继续通过，六项交付摘要一致。发布门要求 native_supervision_qemu=true、native_supervision_qemu_boots=2，旧结果缺失时拒绝发布。虚拟机不验证设备自动重启、通用服务状态迁移或生产硬件复位。

## Core 创建路径的 PID 有符号边界

宿主直接包含实际 kernel/core.c，替换页帧/页表与硬件调用，注入 next_pid=0x80000000。基线创建了 READY 任务却向调用方返回负值，记录 build/task-pid-baseline.txt。修复后 5022 项检查覆盖一千个固定种子状态、INT32_MAX-1/INT32_MAX 的正值成功和 BootArgs PID、后续永久拒绝且计数/整个任务表/页帧与地址空间调用均不变。另验证分配失败消耗旧标识、新创建不复用，以及非法计划、任务表满和 root-only 准入。

宿主为 LLP64，仅执行创建路径。TASK_STATUS 的 guest LP64 哨兵在该宿主会触发常量收窄诊断；测试对包含的 Core 关闭这一项警告，并明确不执行或验证该分支。本测试不代替真实页表/调度验证，也未在 VM 重复二十亿次创建。实际 guest 的正常/失败创建、native 进程容量与全部硬件回归由完整 VM 套件覆盖。

最终源码构建后完整 python tools/test.py --skip-build 通过（781.16 秒、131 次启动），日志 build/task-pid-final-test.txt；全部既有回归及六项摘要一致，发布门要求 task_pid_host_checks=5022，缺标记旧结果拒绝打包。

## 已安装调用预检与坏候选回退

基线真实 VM 中，runat /disk/etc installed 对无 namespace.read 的有效候选返回 DENIED，但已经 TRIAL/ROLLED BACK，候选丢失；日志 build/qemu-persist-invocation-preflight-baseline.log。新增 legacy/modern 各两次、合计四次 VM：0.1.0 初装和 0.2.0 升级时，runat/runenvat 能力拒绝、native 停止时 run/runenv 拒绝均保持整盘原字节和 PENDING；正确重试才健康确认。

随后安装 0.3.0 并重启，离线修改候选且修复事务校验、保留原选择器候选摘要。runat 的预览错误继续进入既有 TRIAL/ROLLBACK，拒绝坏候选并保留已确认 0.2.0；笔记和根/租约回收正常。原始构建盘保持原字节。

最终源码构建后完整 python tools/test.py --skip-build 通过（802.5 秒、135 次启动），日志 build/invocation-preflight-final-test.txt。5022 项 Core、97101 项监督、25080 项管理器及全部既有回归继续通过，六项摘要一致；发布门要求 invocation_preflight_qemu=true、invocation_preflight_qemu_boots=4，旧结果拒绝测试通过。

## RAM删除、忙引用与节点复用

17340项产品namespace/file_rpc检查覆盖只读/挂载边界、跨进程和dup忙引用、完整规范路径/Unicode/长度、畸形消息保护字节与无副作用，以及一千次数据清零、节点复用和旧句柄失效。未增加普通应用可写目录授权，真实fileprobe/readprobe以只读根发起OP_UNLINK，必须返回DENIED。

新增legacy/modern两次VM，每次四十次创建/删除，验证root shell的rm/mkdir、引号、只读与特殊对象拒绝、目录/非法路径/额外参数拒绝、真实应用IPC拒绝、笔记与盘字节保持和卸载/停止。最终完整python tools/test.py --skip-build通过（966.29秒、137次启动），日志build/ram-unlink-final-test.txt，原有全部回归和六项摘要通过。旧135VM结果被发布门实际拒绝；新结果要求unlink_host_assertions=17340、unlink_qemu=true、unlink_qemu_boots=2。

## 文件句柄规范值与固定元数据

旧分发器宿主基线build/file-rpc-high-handle-baseline.txt复现高位CLOSE关闭自己的有效目录但未清除根记录：OP_ROOT仍成功，openat实际STALE。不是跨进程提权。修复先拒绝高32位，再进行原所有者/代次检查；根记录与后端均保持。

6180项产品C宿主检查覆盖所有消费句柄操作的三类高位、规范长度、非空STAT输入拒绝、关闭/回收/错误所有者、保护字节及无副作用；一千次截断/定位后验证独立与dup偏移、当前大小，查询无后端I/O，目录/管道/控制台/只读及已失效磁盘的缓存元数据语义正确。

新增legacy/modern两个VM，实际fileprobe/readprobe发出高位READ/CLOSE，确认拒绝后根、偏移和正常读取保持；还验证32字节记录、根关闭后STALE、shell各种类型/引号/畸形路径、四十次查询及十二轮进程回收。持久笔记/盘字节和卸载停止保持。最终完整python tools/test.py --skip-build通过（965.9秒、139次启动），日志build/file-stat-final-test.txt，全部旧回归和六项摘要通过。发布门要求stat_host_assertions=6180、canonical_file_handles=true、stat_qemu=true、stat_qemu_boots=2，实际拒绝旧137VM结果。

## 内核能力值与浮点上下文

内核高位能力宿主基线直接调用原ipc.c，复现自己的能力被高位SEND/CLOSE/DERIVE/REVOKE当作别名，不宣称跨所有者提权。最终实际产品40908项IPC断言覆盖三类高位、五个操作、无用户复制/任务状态变化、一千次分配回收及合法IPC保持。两个新增legacy/modern VM各四十次真实签名probe进程，保留普通/PI/argv/env/目录文件调用与持久字节。

CPU基线在c565c40的两种真实VM中以连续签名应用复现XMM0跨退出泄漏。实际task_new模型新增一千次带脏FP槽复用，完整512字节初始映像和对齐检查使总数为8022。两个新增max CPU VM实际宣告AVX/XSAVE硬件但OSXSAVE关闭；每种十二组同时存活应用、每任务不同x87/MMX/XMM0–15与舍入/状态，经历yield及非主动让出的TSC循环；AVX/x87/待处理异常与超时仅回收原任务，随后新任务清零且服务/持久字节保持。

本地QEMU11.0.92 TCG对未屏蔽SSE 0/0仅记录0x1f01而无#XM。测试另外检查该标志跨yield保持，将两种传输的status-only观察写入总结果，不把它称为真实SIMD异常交付已通过。非零异常指针完整恢复受模型限制；恢复前清零环境，初始指针以FNSTENV实测；真实CPU语义仍待扩展验证，见SCHEDULING.md。

最终完整python tools/test.py --skip-build通过（1074.85秒、143次启动），日志build/kernel-cpu-isolation-final-test.txt。全部既有宿主/VM回归及六项交付摘要一致；新版发布门拒绝缺少新标记的139VM结果，并要求实际能力/FP两组VM与SIMD观察记录。

## RAM空目录回收

11359项实际产品namespace/file_rpc宿主检查覆盖目录写权限、当前只读/挂载父节点和目标、跨所有者/dup忙引用、文件/子目录/深层后代非空拒绝、相邻前缀名称、UTF-8/长度/规范路径、高位与畸形请求无副作用；一千次目录及子文件创建/回收保证已关闭句柄仍失效。原17340项unlink及6180项元数据检查继续通过。

新增legacy/modern两个实际VM，各四十次目录/子文件回收，检查带引号路径、嵌套非空和相邻前缀、根/特殊/只读/挂载节点拒绝；十二轮fileprobe/readprobe发出真实RMDIR，确认只读根先返回DENIED、之后正常读取与引用回收仍可用。笔记、完整持久盘字节及卸载/停止保持。

最终完整python tools/test.py --skip-build通过（1166.82秒、145次启动），日志build/ram-rmdir-final-test.txt，全部旧回归及六项交付摘要一致。发布门实际拒绝旧143VM结果，要求rmdir_host_assertions=11359、rmdir_qemu=true、rmdir_qemu_boots=2。

## 外部助手审查

按用户授权调用已有 DeepSeek Harness。首次宽范围审查超时，没有采用其未完成输出；随后以低推理档审查一个文件写函数，11 秒完成且未使用工具。核实并修复空写返回错误，增加容量防御检查及对应宿主断言。审查回执在 `.cache/deepseek/runs/`，不包含提交或推送权限。

M5 再次使用低推理档，只审查设备授权 C 文件。核实其“旧驱动释放后仍映射 DMA 区”的发现，采用保留拥有者至地址空间销毁的方案，并增加真实双实例授权负例。其余意见分别由失败任务的完整地址空间回收和明确隔离保留策略覆盖，没有把所有建议直接当作已确认漏洞。

M6 尝试通过工作区桥调用 deepseek-flash 审查事务引擎。两次调用因 permission preset 初始化失败而分别超时，没有返回有效结果或工具调用；未采用任何未完成输出。实现由本次代码检查、共用 C 引擎故障测试和 QEMU 回归验证，不称为已经通过外部助手审查。

## PR #10 与主分支整合（2026-10-24）

重新构建后完整 `python tools/test.py --skip-build` 通过（1001.23 秒、149 次实际 VM 启动），日志 `build/pr10-merge-final-full.txt`。保留此前全部用途/轮换、native/调用、服务监督、文件、内核能力与 CPU 上下文回归，另含主分支持久化运行期撤销的四次 VM。七项交付摘要（EFI、两个盘、三个公钥、公开策略）与临时策略测试前逐项一致。

宿主包括 29 条撤销容量/幂等/隔离检查；29 组 Python 测试含用途策略与运行期拒绝层组合、已撤销签名者的签名损坏仍拒绝、不可变撤销不被空覆盖层恢复。事务/更新/截断三类故障场景保持通过，新增第五个事务键及数据布局使用主分支版本。备用 APP 密钥夹具替换已有磁盘条目，保留原 32 节点配额及持久挂载空间。

所有测试/VM 已结束，发布门要求两套信任测试及七项精确摘要。Windows CI 限时调整为 45 分钟以容纳完整套件；本地通过不代表托管 CI 已完成。先前 SDK 中止的套件与本轮交付无关，未混入合并。

## M7 网络纵向切片（2026-10-30）

宿主 `test_net` 直接链接实际 `services/net_proto.c`，共 14084 条检查：严格点分十进制解析/格式化拒绝空段、前导零、超界、非数字与越界字节；ARP 请求长度/固定前缀/目标 IP 及回复校验；IPv4 头长度/校验和/协议/源地址与 ICMP echo 校验；UDP 构包（以太网 14 + IPv4 20 + UDP 8 + 载荷、伪头校验和、缺省校验和合法而错误校验和拒绝）与解包（长度/端口/源地址/分片/截断拒绝）；TCP 构包（20 字节头、data offset、序号/确认/标志/窗口、强制校验和）与解包（data offset 下界与越界、端口、分片、协议、截断与篡改校验和拒绝）；另含 ICMP、UDP、TCP 各一千组固定种子随机往返与超长载荷拒绝。未覆盖真实网卡收发，网卡路径由 QEMU 场景验证。

新增 `tests/qemu/qemu_net_test.py`：128 MiB 无盘启动，`-netdev user,id=net0` 加 legacy virtio-net（`disable-modern=on,disable-legacy=off`），断言启动出现 `net: READY` 且没有存储就绪。串口依次执行 `ifconfig`（校验 `10.0.2.15/24`、网关 `10.0.2.2`、`255.255.255.0` 与 `link=up`）、`ping 10.0.2.2`（真实 ARP 后 ICMP 往返）、再次 `ifconfig`（正则校验 MAC `52:54:00:12:34:56` 与 RX/TX 计数增长）、再次 ping、`udp 10.0.2.2 56001 hello` 与 `tcp 10.0.2.2 56002 hello`（宿主 `127.0.0.1` 上的 UDP/TCP 回显服务经 slirp 映射往返 `ACK:hello`），最后 `shutdown` 并以退出码 1 结束。此前真实基线显示 RX 未跳过 10 字节 legacy `virtio_net_hdr`、TX 未添加该头，导致 ARP 可见而 ICMP 超时；修复后往返通过。

本轮 TCP 首次实测中，握手成功但回复超时：等待循环把“纯 ACK（0 载荷）”当成结束条件立即退出，导致对端数据段被丢弃；改为纯 ACK 继续等待、RST/FIN 才终止后才通过。该修复只在真实 QEMU 往返中暴露，宿主边界测试无法覆盖。

协议扩展的验证结果：`python3 tools/test.py --skip-build --host-only` 通过（47.55 秒），`net_host_checks=14084`；`python3 tests/qemu/qemu_net_test.py` 通过并输出 `NETWORK QEMU PASS (rx/tx advanced, ARP, ICMP, UDP and TCP over slirp)`，日志 `build/qemu-net.log`。限制：网络只在无盘启动接入，modern 网卡与 VT-d 隔离模式拒绝 legacy 设备，轮询无 IRQ，无 DHCP、无连接对象与 `/net` 命名空间视图，UDP/TCP 均为单次有界交换；图形、用户会话、多核与服务状态迁移未实现。本轮未重跑 150 VM 完整回归，M7 切片记录见 PROGRESS 第 66、67 项。

## 文件客户端 SDK 与作者修复基线（2026-10-24）

基于已合并 main f2e41bd / d6a71f2，执行完整 python tools/test.py（包含初始构建），1086.09 秒、151 次真实 VM 启动全部通过。该入口保留作者的独立构建进程，密钥轮换重建与默认策略恢复也实际完成，没有使用 --skip-build 绕开 Windows DLL 占用路径。

新增 SDK 有 416510 项产品 C 编解码宿主检查，替换 INT80 传输并与真实 namespace/file_rpc 组合；涵盖一千条正常序列、保护字节、畸形身份/头部/编号/操作码/计数/元数据、固定绝对期限、有界旧回复、错误不交付输出、重新初始化不复用编号、末次 64 位编号和耗尽无发送。边界计数由宿主注入，不宣称 guest 执行 2^64 次调用。

新增 legacy/modern 两个 VM 各六十次生产 SDK 应用：普通 run 无文件根，显式目录保持只读；验证 console、openat/read/write/seek/poll/enumerate/stat/close、拒绝截断/删除和父关闭后子文件可用、回收及原始盘字节保持。全部既有 CPU 隔离、服务监督、信任、更新、版本、DMA 和文件回归通过；七项精确交付摘要校验一致。

完整日志 build/file-client-author-main-full.txt，结果 build/file-client-author-test-results.json。打包门要求 file_client_host_assertions=416510、file_client_qemu=true、file_client_qemu_boots=2，旧的 149 VM 结果不能打包本轮成果。本地完整通过与新 PR 托管检查分别核对。

## 原始事务几何导入与首次升级（2026-10-24）

真实 8b704ae 事务引擎写出 generation 2 的 legacy-notes 后，旧的新读取器返回空 generation 1 / NOT_FOUND；修复后同一样本只读恢复 generation 2 / 完整 12 字节笔记，样本摘要不变。该对照记录在 .cache/txn-compat-baseline.json 与 .cache/txn-compat-fixed-reader-result.json。

永久宿主回归使用独立旧格式编码器，2046559 项检查覆盖一千个四槽/混合几何快照、0/1/127/128/129/16383/16384 字节、所有四槽、最高代次选择、同代次歧义、修复外层摘要后的内部摘要/路径/重复键/保留字节/未用槽/尾部拒绝、挂载字节不变和五键写出。首次旧转新提交在 261 个写/flush 边界注入三类故障，共 783 场景；恢复只能得到完整旧四键或完整新五键，未确认事务关闭后续准入。

六次新增 QEMU（每种传输三次）先准备已确认 0.2.0 应用和双槽/笔记，离线转为精确四记录旧几何；稳定挂载和运行 installed 不改任何字节。普通笔记写出迁移后的新几何，双槽/选择器保持原字节，再追加备用应用签名者的撤销键作为第五个文件。重启后笔记、版本、撤销保持，正常应用签名者仍可运行，原构建盘/只读底区不变。

完整 python tools/test.py 包含初始构建通过（1112.0 秒、157 VM），日志 build/txn-compat-final-full.txt，结果 build/txn-compat-test-results.json。全部 SDK、内核、CPU、服务、签名/用途/撤销、DMA、目录及旧事务/更新/截断回归与七项交付摘要一致。发布门要求本轮宿主计数、783 故障场景及六次 VM 标记；托管检查仍按最新提交单独核对。

## Windows SDK 宿主测试修复（2026-10-31）

读取 main 的 Actions 原始日志：Windows #54（run 41173097613）因 LLP64 的 32 位 long 断言无法编译，作者已在 f085ef1 修复；最新 #55（run 41189419413，e74cf26）构建完成后停在 `test_sdk.c` 的 strncmp 断言。本机使用同样的 `x86_64-windows-gnu -O2 -Wall -Wextra -Werror` 复现。逐项修正后又实际复现了分词重启和 `0xg` 结束偏移差异，没有把编译通过当成运行通过。

比较函数只比较结果的符号；不完整 `0x`/`0X`、正负号及前置空白使用独立的值/结束偏移向量；bsearch 对重复键核对返回值确实属于输入数组并等于 key，不要求两套实现选择相同副本。依据为 [WG14 N1570 草案](https://www.open-std.org/jtc1/sc22/wg14/www/docs/n1570.pdf) 的 7.24.4、7.22.1.4 和 7.22.5.1。strtok_r 只在首次调用传入文本，其后始终传 NULL，保存指针不用于决定重新开始；调用约定见 [GNU libc 分词说明](https://www.gnu.org/software/libc/manual/2.23/html_node/Finding-Tokens-in-a-String.html)。SDK 产品实现保持原有语义。

新增 196608 条字节对/长度检查、4 条终止/前缀检查、7 条确定性分词检查、28 条不完整十六进制解析检查、104 条二分查找边界检查，保留全部原固定种子用例，总数 368490。Windows 的 `-O2`、`-O0 -fno-builtin`、`-O2 -fno-builtin -fsanitize=undefined -fno-sanitize-recover=all` 均实际运行通过，日志分别为 `build/sdk-ci-final.log`、`build/sdk-ci-unoptimized.log`、`build/sdk-ci-sanitized.log`。

本机 `python tools/test.py --host-only` 包含初始构建，175.29 秒通过（25 个 C 宿主程序、30 组 Python 用例）；日志 `build/windows-ci-host-20261031.log`，结果 `build/windows-ci-host-20261031-results.json` 记录七项交付摘要。此运行没有执行 QEMU 或发布打包，托管 Windows 完整套件及 Linux 宿主检查按本次修复提交单独核对，旧红色运行属于其历史提交。

## M0 清单源文件与独立 schema（2026-10-31）

`tests/integration/test_manifest_profile.py` 的 12 组专项通过，含 2000 组固定种子版本输入与独立 uint32 数值判据、schema 搜索语义下的终点、标识符/种类/ABI/能力与内存声明边界、JSON 重复键和非法 Unicode/数字、精确 256 KiB / 4096 节点 / 16 层 / 64 KiB 编码边界。隔离副本内没有 build、密钥或 C 共享库时仍可导出 schema 并验证两类源清单。

真实 CLI 用公开固定测试种子打包 static APP、relative-v1 APP 与模块，全部通过产品 C 验证，输出与原程序接口逐字节相同。默认 CLI 保留额外元数据；严格源模式关闭未知字段。畸形 JSON/源约定/编码越界在缺失 ELF 和种子之前报错，输出保持；声明内存低于实际映像时在真实打包阶段拒绝。专项日志 `build/manifest-profile-focused-20261031.log`。

包含初始构建的 `python tools/test.py --host-only` 完整通过；schema 按仓库 LF 行尾规范化后的最终运行耗时 76.11 秒（25 个 C 程序、42 组 Python 用例），日志 `build/manifest-profile-host-final-lf-20261031.log`。七项 EFI/磁盘/公钥/策略摘要与已验证的作者基线一致；本次本地未重复 VM。测试结果记录 schema 摘要，发布门核对此摘要及新宿主测试标记并把独立 schema 放入 ZIP；Windows 完整套件与 Linux CI 仍须按新提交核对。

## M0 共享头文件 ABI 目录与比较（2026-10-31）

真实 C11 宿主探针采集 549 项数值，含编号、大小、对齐、偏移、宽度和标量种类；原头文件保持不变。`tests/integration/test_abi_snapshot.py` 的 9 组专项通过，独立 little-endian wire 格式核对 IPC/BootArgs/文件/网络/信任记录，另实际编译三类临时修改头文件：插入系统调用造成编号漂移、总大小相同的字段交换、大小和偏移相同的有符号性改变。三者均通过真实采集和离线比较定位。

离线副本无工具链和 build 目录也可 check/diff；新增/删除/改值均要求审阅，重复键、非法名称/格式、非整数、整数/源字节/项目数越界拒绝。最终专项还确认发布副本误用 capture 时清晰提示需要源码，不产生构建目录或 traceback。日志 `build/abi-snapshot-final-20261031.log`。

包含初始构建的 host-only 全套通过（75.08 秒，原 25 个 C 测试与 51 组 Python 用例，含实际 ABI 探针）；日志 `build/abi-inventory-host-full-20261031.log`，结果 `build/abi-inventory-host-20261031-results.json`。参考和采集摘要均为 `2036cab366d18b535cd005430eec23cd7c4acc3ee1a11b8663c0e1fda417bf24`；七项产品摘要与基线一致。发布门绑定两份报告，随 ZIP 提供离线脚本；本地未重跑 VM，完整托管回归及发布结果按后续当前提交核对。

## 同所有者文件句柄复制（2026-10-31）

`test_file_dup` 直接包含产品客户端并链接真实 namespace/file_rpc，23068 项检查覆盖共享游标/权限、跨所有者拒绝、根副本、非法操作数无副作用、高位本地拒绝、挂载最后引用、管道 EOF、控制台、退役/耗尽槽、1000 次复用及十类畸形成功回复与回收。现有 legacy/modern 客户端 VM 的每次显式目录运行必须出现 `FILE DUP APP PASSED`，保留 60 次应用复用、只读授权、盘字节和卸载检查；未新增 VM 启动。

完整 `python tools/test.py` 包含初始构建，1107.92 秒、158 次真实 VM 全部通过；日志 `build/file-dup-final-full-20261031.log`，精确结果 `build/file-dup-final-test-results.json`。原 416510 项 SDK 检查及所有既有回归通过，七项产品摘要重新核对。ABI 550 项仅增加 `constant.OP_DUP=25`，原 549 项无删改；源工具 12 组与 ABI 9 组继续通过。发布门要求复制宿主/两次生产 VM 标记及最新 ABI 摘要。托管 Windows/Linux 需按新提交核对。

前两轮 M0 已交付提交 ab085f9 与 789581f 各自四项 Windows/Linux 检查均成功；789581f 的 Windows PR 完整回归 916.98 秒、ZIP 420401 字节，证明 `.cache/abi-round-hosted-proof-20261031.json`。历史段落中的待核对说明只属于当时快照，不表示本轮托管检查通过。

## 实际发布副本的离线工具（2026-10-31）

发布 ZIP 补齐现有清单命令的三个纯 Python 依赖，所有文件均有清单摘要。对实际 ZIP 核对 CRC、39 项文件摘要和七项运行时产物，再只从 ZIP 取出工具/schema/ABI/公开策略，在工作区临时目录运行 12 项检查：schema 标准输出与文件导出、APP/模块源校验、重复键/浮点/布尔/源字节越界/缺失文件拒绝、公开策略描述及 ABI check/diff。子进程 PATH 为空，没有 build、密钥、编译器或认证共享库；结束后仍未生成 build 或密钥目录。

证明 `.cache/offline-release-proof-20261031.json` 保存实际 ZIP 摘要和检查列表。此轮只改变打包清单和文档，原工具/运行时代码保持 be5bda1，七项产物与已完整通过的 1107.92 秒/158 VM 结果一致，因此本地没有重复 VM。新提交的托管 CI 仍独立核对，不用旧运行代替。

## 不改变共享游标的定位读取（2026-10-31）

198935 项产品 namespace/file_rpc/SDK 宿主检查通过：1000 条独立字节向量与无关共享游标、输出保护、所有者/读权限、关闭与副本、完整 64 位 EOF、目录/管道/控制台、超长/高位/非法模式无副作用、后端短读/死亡/异常计数，以及六类畸形成功回复不交付输出并停止发送。非空磁盘 EOF 请求仍访问后端，死驱动拒绝保持；零字节不访问后端但验证权限和对象类型。

完整 tools/test.py 包含初始构建，1134.6 秒、158 VM 全部通过，日志 build/file-pread-final-full-20261031.log，结果 build/file-pread-final-test-results.json。既有 legacy/modern 客户端两次 VM 各记录 61 次 FILE PREAD APP PASSED，保留只读授权、共享偏移和回收/盘字节检查；安全 VM 实际检查死驱动的定位读取与极大偏移 EOF 拒绝。没有为此功能增加 VM 启动。七项产物摘要一致，源工具 12 组、ABI 9 组继续通过；551 项 ABI 仅新增 OP_PREAD=26，前 550 项不变。托管 CI 按新 HEAD 独立核对。

此前 be5bda1 和发布副本 031e360 的四项 Windows/Linux 各自均已核对成功，证明分别为 .cache/file-dup-hosted-proof-20261031.json 和 .cache/offline-release-hosted-proof-20261031.json。

## 基础优先级、等待老化与唤醒（2026-10-31）

1605642 项宿主检查使用实际 core 的 schedule、task_new 和系统调用控制，替换硬件机制。包含 0–3 选择边界、同级轮转、坏返回帧、权限/高位/无副作用、槽复用与创建过程中时钟前进，以及 1000 组持续 READY 集合轨迹。模型所测最大运行间隔为 20 tick，不把它作为真实硬件的最坏延迟。10000 项产品 IPC 检查包含 1000 组直接交付、接收期限和撤销唤醒，独立确认新 READY 时间与基础优先级保持；原 task_new 的 8022 项检查不变。

新增两次 legacy/modern VM，各四次让两个不合作高优先级任务运行，最低级别管理器继续运行后恢复配置、终止/回收。实际查询/设置、非法数字/参数拒绝及普通应用查询/自提权 DENIED 通过；普通/PI/文件 SDK、echo、挂载引用和持久字节保留。此处验证定时器抢占与继续运行，不测量 CPU 比例或宣称实时上界。

最终 tools/test.py 含初始构建完整通过（1187.54 秒、160 VM），日志 build/priority-final-full-20261031.log，结果 build/priority-final-test-results.json。全部既有回归、七项产物和 ABI 9 组/558 项通过。发布门要求本轮策略、两项宿主计数和两次 VM 标记；新 HEAD 的 Windows/Linux 另行核对。上一定位读取 97ae85a 已四项托管全绿，Windows PR 完整套件 899.95 秒、ZIP 434940 字节，证明 .cache/file-pread-hosted-proof-20261031.json。

## 运行期内核能力句柄上限（2026-10-31）

4014 项控制检查使用实际 core，包含 1000 个独立非空槽位图、BUSY/无副作用、0 上限、权限/高位和任务复用。55043 项实际 IPC 检查包含 1000 组增长/占满/拒绝/关闭轨迹，验证创建/派生/授予、零权限引用、高编号既有句柄仍可用、代次退休、全局池及拒绝时完整状态保持。原 40908 项 IPC 和 8022 项创建检查保持。

新增 legacy/modern 两次 VM，各四次分阶段应用由根配置为 3，保留两个继承句柄并创建一个额外端点；重复创建/派生拒绝不耗尽全局池，降为 2 返回 BUSY 且配置保持。关闭额外引用后成功降为 2，原两个 IPC 句柄仍完成只读文件 SDK，退出回收后普通应用和优先级检查通过，持久盘字节相同。

最终 tools/test.py 含初始构建完整通过（1167.02 秒、162 VM），日志 build/cap-limit-final-full-20261031.log，结果 build/cap-limit-final-test-results.json。全部旧回归、七项产物和源工具/ABI 专项保持。发布门要求本轮宿主计数、两次 VM 标记及 562 项 ABI 摘要；新 HEAD 托管 Windows/Linux 独立核对。上一优先级提交 960b62c 已四项托管全绿，证明 .cache/priority-hosted-proof-20261031.json。

## 按实际发送者撤回排队请求（2026-11-01）

25776 项产品 IPC 检查覆盖黄金向量和 1000 组独立逻辑 FIFO，包含所有环形 head、满队列、首中尾、同编号不同发送者、0/完整 64 位编号、重复撤回、载荷/顺序、无匹配完整状态、非法权限/高位/保留参数、失效/撤销、独立端点与直接交付后无副作用。满 32 个能力句柄时撤回仍可用，不额外分配资源。

新增 legacy/modern 两次 VM，各八次分阶段应用通过自有端点和继承 SEND-only 管理器端点验证；管理器在应用退出前不接收，并保留自己的同编号消息。原能力宽度、配额、优先级、文件 SDK/回收与持久字节不变。完整 tools/test.py 含初始构建全部通过（1210.79 秒、164 VM），日志 build/ipc-cancel-final-full-20261031.log，结果 build/ipc-cancel-final-test-results.json。发布门要求本轮计数/两个 VM 标记，ABI 9 组/563 项及七项精确产物摘要；新 HEAD 托管 CI 另核对。此前 2b728ef 四项 Windows/Linux 全绿，证明 .cache/cap-limit-hosted-proof-20261031.json。

本轮撤回发布门与实际 ZIP 验证通过：465689 字节、42 项 CRC/全部摘要，七项产物与完整 1210.79 秒/164 VM 结果一致；12 项实际解压离线检查通过。验证证明 .cache/ipc-cancel-release-proof-20261031.json。

## 显式 ABI 常量新增审阅（2026-11-01）

tools/abi.py check-additions 要求旧目录每个项目保留原值，新增常量与显式 --allow-add constant.NAME=DECIMAL 精确相同；少审、多审、重复、值不符、修改/删除旧项均失败。它不批准布局变化，不自动推断语义兼容，原 check/diff 仍拒绝任何差异。

现有九组 ABI 专项扩展后全部通过（6.415 秒），包含 256 组独立向量逐项改变/删除旧常量、大小、偏移、种类、平台项，名称/整数/数量边界、CLI 不改输入、无工具链独立副本，以及三个真实编译头文件漂移。运行时代码、563 项 ABI 参考和七项产物与已完整通过的撤回轮次一致，没有为纯工具改动重复 VM；完整运行时结果仍为 1210.79 秒/164 VM。发布门与实际 ZIP（466773 字节、42 项）CRC/所有摘要通过；空 PATH/无 build/密钥/编译器/认证库的解压副本通过 14 项检查，包括新增允许和漏审拒绝。证明 .cache/abi-reviewed-additions-proof-20261101.json。新提交托管 CI 单独核对。

## 根任务查询能力句柄占用（2026-11-01）

SF_LIMIT_USED=2 / sf_task_cap_usage(pid) 复用 SYS_TASK_CAP_LIMIT=21，只允许根任务查询活任务当前非空能力槽数；查询 limit 参数必须为 0，保持规范 PID、权限和死亡拒绝。按引用槽计数，零权限与高编号槽均计入，查询不修改能力表、上限、状态或调度时间。cap-limit 同时显示 limit 与 used，分别读取的快照不构成预留，降低仍以 SET 的 BUSY/成功为准。

6015 项实际 core 控制检查通过：1000 组独立位图在设置前后查询占用并核对完整状态不变，保留 BUSY、权限/高位/保留参数和槽复用。原 55043 项 IPC 准入与 40908 项 IPC 不变。legacy/modern 各四次分阶段应用实际观察继承 2、占满 3、关闭后 2，再降额/继续文件 IPC，退出后使用量和配置都 NOT_FOUND；普通应用查询占用仍 DENIED。

完整 tools/test.py 含初始构建全部通过（1230.53 秒、164 VM）；日志 build/cap-usage-resumed-full-20261101.log，结果 build/cap-usage-final-test-results.json。保留所有 CPU/FPU、调度、撤回、服务、文件、设备、签名/更新/旧事务回归，七项产物逐项相符。ABI 仅新增 SF_LIMIT_USED=2，前 563 项无删改，当前 564 项，参考/采集摘要 1a9ee8bf9e0b54d2043417d48ca47fad83d32479d14987fe8bf8173d0c2b6028。先前 cc1db73 四项 Windows/Linux 已成功；本轮新 HEAD 托管检查独立核对。

占用查询发布门与实际 ZIP 已通过：470100 字节、42 项 CRC/全部摘要，七项产物与本轮完整结果相同，14 项实际解压离线工具检查通过。新 HEAD 托管检查独立核对。

## 私有物理池页面预算与计数（2026-11-01）

SYS_SPAWN_LIMITED=23 在分配前配置子任务0–4096页预算，原 SfLoadPlan/默认创建保持；SYS_TASK_PAGE_LIMIT=24 仅根任务查询/设置活任务的上限与占用，低于 used 返回 BUSY，不驱逐映射。计费包含私有页和新页表，借用映射不重复计费物理页；全池耗尽仍可能失败，没有预留、CPU预算或清单内存声明自动转换。单调PID、错误回滚、死亡清零与默认复用保持。

298045项实际分配器检查覆盖1000组独立预算/交错轨迹、4096页全池耗尽、跨拥有者隔离、唯一地址/清零、页表计费、借用映射和死亡。3033项实际core控制/创建检查覆盖1000组已用/预算组合、权限/宽度/保留参数、BUSY、构造准入/回滚和默认复用。原42项内存、8022项创建及所有旧宿主保持。

含初始构建专项101.31秒/四VM已通过；完整 tools/test.py 全部通过（1192.6秒、166VM），日志build/memory-quota-final-full-20261101.log，结果build/memory-quota-final-test-results.json。新增legacy/modern各四次实际诊断，反复失败预算仍可成功创建，真实计数、精确used降低、非合作任务抢占、死亡回收/默认复用、普通拒绝、文件IPC和磁盘字节保持；FPU/调度/能力/撤回/服务/设备/签名/更新/旧事务全部保留，七项产物逐项核对。

ABI只新增SYS_SPAWN_LIMITED、SYS_TASK_PAGE_LIMIT、SF_PAGE_LIMIT_MAX，前564项无删改，当前567项，参考/采集摘要af54b2bf8424c9aed4c4faf59b8bcda98cee32ea76bcdd106aa9fe927f0e1480。协议与边界见SCHEDULING.md。本地通过不能替代本轮新HEAD托管Windows/Linux，按真实提交独立核对。

页面配额发布门及实际ZIP验证通过：476111字节、43项CRC/所有摘要，七项产物与完整结果相同，14项解压离线工具检查通过。证明.cache/memory-quota-release-proof-20261101.json；新HEAD托管结果独立核对。

## 实际IPC用户复制字节计量（2026-11-01）

SYS_IPC_STATS=25 仅根任务读取固定24字节SfIpcStats版本1，两个64位全局计数分别在UINT64_MAX饱和。有效能力后的成功SEND输入复制即计费，之后拒绝不倒扣；只给实际成功输出复制计费，内部队列/撤回/普通系统调用和查询本身不计。队列输出复制失败现在DENIED且保留消息。它测实际完整消息复制字节，不是payload/业务成功数、延迟或吞吐优化。

10041项实际IPC检查由独立成功复制事件日志与128位饱和参照验证，含1000组坏格式/期限/满队列/失败复制/队列与直接交付/撤回/撤销轨迹、完整状态/输出保护和panic边界；6001项实际core接口检查含1000组参数/成功/失败复制、完整64位值与普通先拒绝。含构建65.48秒/四VM专项已通过。

最终tools/test.py含初始构建完整通过（1246.1秒、168VM），日志build/ipc-stats-final-full-20261101.log，结果build/ipc-stats-final-test-results.json。新增legacy/modern两VM各四次真实往返/计数与只读输出检查；普通拒绝、页面/句柄预算、撤回/文件/回收和磁盘字节保持。全部原CPU/FPU/服务/设备/签名/更新/旧事务回归保留，七项产物逐项相符。

ABI只追加两个常量和SfIpcStats布局的16个项目，旧567项无删改，当前583项，参考/采集摘要e997517a9410dc1a02ef0a8a9fbf7350d7a88466b088ac23981f57514bd503c5。布局用独立<IIQQ核对，显式常量审阅命令不能自动批准结构元数据。新HEAD托管Windows/Linux独立核对。

前一页面预算d3001aa的四项Windows/Linux托管检查已独立核对成功，证明.cache/memory-quota-hosted-proof-20261101.json；本轮计量新HEAD仍另行检查。

IPC计量发布门与实际ZIP验证通过：CRC/全部摘要、七项产物相符，14项实际解压离线工具检查通过。证明.cache/ipc-stats-release-proof-20261101.json；记录验证状态后重新打包并核对最终副本，新HEAD托管检查独立核对。

## 任务槽复用的内核栈清理（2026-11-01）

有效计划取得单调PID、准入目标槽后，为新拥有者清零内嵌内核栈，再初始化FP与返回Frame。清除不放在退出路径，避免擦除仍在使用的活动栈；无效计划/PID耗尽不修改未准入槽，活父任务的栈保持。API、583项共享ABI和物理池计费边界不变。

10022项真实task_new宿主检查通过：保留原PID边界/构造失败与1000组PID轨迹，在1000组脏FP/内核栈槽复用中检查清零前缀、对齐FP初值和完整父栈保持。含构建78.84秒/两FPU VM专项已通过。完整tools/test.py含初始构建全部通过（1268.57秒、168VM），日志build/kstack-final-full-20261101.log，结果build/kstack-final-test-results.json；全部旧CPU/FPU、调度、预算、IPC计量/撤回、文件、服务、设备、签名/更新和旧事务回归保留，七项产物逐项相符。新HEAD托管CI单独核对。

按用户最新指示，本轮是最后收尾：停止其余实现/测试，spiritfoxos-2保持PAUSED。只完成本轮正常发布和新HEAD CI核对；未经再次明确继续，不因额度刷新开始新开发。

本轮发布门、实际ZIP的CRC/全部摘要和14项解压离线工具检查通过；记录收尾与暂停状态后重新打包核对最终副本，新HEAD托管CI单独核对。自动任务保持PAUSED，不开始下一轮。

## sf-fs 拆分与 SFRFS2（2026-11-07）

磁盘格式探测、SFRFS1/SFRFS2 解析和文件服务迁入独立 `sf-fs.sfmod`；sf-init 仍是 virtio-blk 回复的唯一接收方，并以块代理完成 sf-fs 的 256 字节半块请求。`tests/integration/test_readfs.py` 新增自动探测、SFRFS2 构建器上限（条目/单文件/镜像）、空文件与嵌套目录、目录表损坏、越界/未对齐/重叠/未排序记录、文件作为父目录及内容摘要失真用例，全部通过宿主 `sf_fs_check_auto` 执行；SFRFS1 原有 16 条目/128 KiB/8 MiB 限制继续由独立用例锁定。

`tests/qemu/qemu_test.py --storage v2` 使用 `build/storage-v2.img` 启动真实产品镜像，断言 `[STORAGE] format 2`，并复用完整磁盘命令集：只读读取、磁盘应用运行、写拒绝、停止拒绝、卸载、停止、重启、重新挂载与再次运行。默认 `normal` 以 `build/storage.img` 覆盖 SFRFS1。两种镜像运行前后 SHA-256 均保持不变。

本轮 `python3 tools/build.py`、`python3 tools/test.py --host-only`、默认 QEMU 与 v2 QEMU 全部通过；sf-fs RW 1058112 字节，低于 2 MiB 映像上限。完整 `tools/test.py` 与托管 CI 需另行按当前提交核对。

## 网络中断、DHCP、连接对象与双设备授权（2026-11-07）

内核新增 `SYS_IRQ_ACQUIRE=29`、`SYS_IRQ_RELEASE=30`、`SYS_IRQ_WAIT=31`，把授权设备的 PCI `0x3C` 中断线写入 IOAPIC 重定向表（固定向量 `0x50`，低电平有效/电平触发，目标 BSP），`SYS_IRQ_WAIT` 通过 `wait_deadline` 阻塞并在中断或超时时唤醒；8259 级联路径同时保留。`kernel/memory.c` 为 IOAPIC MMIO 建立独立页表页，避免与 LAPIC/VT-d 的 2 MiB 映射窗口冲突。

`tests/qemu/qemu_net_test.py` 断言 `[IRQ] IOAPIC ready`、`[NET] interrupt-driven`、`ifconfig` 的 `irq=` 从 1 递增到 3，并通过 DHCP、ARP、ICMP、UDP、TCP、`open/send/recv/close`、`/net/info`、`/net/connections` 全套场景。q35 上固件写入 `0x3C=0x0B`，但实际 PIRQ 落在 GSI 10，早期只预置 GSI 16–23 时设备 ISR 已置位而 CPU 收不到中断；改为预置 GSI 9–23 并解除整段 PCI 中断线屏蔽后稳定投递，i440fx 对照同样通过。

新增 `--disk` 模式把 `build/storage.img` 与网卡同时挂载，日志显示磁盘 `[DEV] bdf=0x28`、网卡 `[DEV] bdf=0x30` 两次授权且 `STORAGE READY` 后磁盘应用仍在网络激活期间运行，证明两设备槽、DMA arena、IOMMU 窗口与中断线互不排斥。

本轮回归：宿主测试（`tools/test.py --skip-build --host-only`，含 600 项 ABI 快照）、`qemu_test.py --memory 256`、`qemu_iommu_test.py`、`qemu_smp_test.py`（IPI 迁移到 `0x70/0x71` 后 1/2 CPU）、`qemu_net_test.py` 与 `qemu_net_test.py --disk` 全部通过。

## 账户与多用户会话（2026-11-07）

`tests/host/test_accounts.c` 直接调用产品 `services/accounts.c`，33 项检查覆盖账户行解析、注释/空行忽略、名称/uid/摘要/字段/CR 边界、超过 8 条拒绝、唯一名称/uid 与唯一 uid-0 root 不变量，以及固定向量上的加盐迭代 SHA-256 接受、错误口令、篡改摘要与超长口令拒绝。`tests/host/test_sessions.c` 用真实会话表与真实账户验证 25 项：root 引导、登录成功/失败、未知用户、槽位上限、登出后附着到最高剩余槽位及 owner 标签。`tests/host/test_ns_identity.c` 直接链接产品命名空间，42 项覆盖所有者/同组/其他位、逐层目录 execute、创建与删除的父目录写+执行守卫、uid 0 绕过、私有主目录不可穿越，以及 `/tmp` 0777 无 sticky 位语义。

`tests/qemu/qemu_user_test.py` 在 legacy 与 VT-d/modern 各启动一次真实产品镜像：启动即验证 root 自动会话与 `fox> ` 提示；`users/whoami/sessions` 输出；内联口令失败与隐藏口令输入（确认 `topsecret` 不回显）；`login alice` 后的 uid=1000/会话 2；alice 写读 `/home/alice/private`，而列举/读取/写入/创建/删除 `/home/bob` 全部被拒；非 root 的 `persist/install/shutdown` 返回 `denied: root session required`；bob 登录为会话 3 且不能读 alice 文件；`logout` 逐级重附着并使 root 可读全部主目录；四个槽位占满后登录返回 `login: no free session slot`；root 登出后 `login> ` 控制台只接受会话命令；最后重新登录 root 并以真实 `shutdown` 关闭。整个会话与 RAM 主目录操作期间持久盘字节保持不变。

本轮 `python3 tools/build.py`、`python3 tools/test.py --skip-build --host-only` 与完整 QEMU 清单逐项执行：`qemu_test.py` 三种内存与六种存储故障、persist、net、net --disk、iommu、smp、security、openat、user、truncate、trust、txn_compat 全部通过。连续 TCG 负载下，`qemu_environment_test.py` 曾一次出现首次 install 的 `SF_COMMIT_UNCERTAIN`，`qemu_persist_test.py` 的 interrupted-recovery 与 `qemu_net_test.py --disk` 各出现一次 45 秒等待超时；三者单独重跑均通过，且 network/interrupt 与 flush 路径未改动，判断为 TCG 计时敏感抖动，不是身份改动引入的回归。因新增 help 行，`qemu_test.py` 的 help 标记由 `help | ls` 更新为 `help | login`；托管 CI 需按当前提交另行核对。

## 已挂载持久化元数据与空树重投影（2026-11-12）

13847 项宿主联合生产事务、签名策略、更新、持久化、服务端校验和客户端编解码：真实
TRYING 与 MOUNT 回退对照，卷/银行/generation/暂存/导出/撤销不变，一千次新树发布和
占用拒绝，认证发送者、头部、状态、长度、附加能力、请求编号耗尽和错误输出保护。
专项含初始构建 92.39 秒、9 组 ABI、legacy/modern 两 VM 通过；真实访客验证
PENDING/STABLE、长度变化、持久撤销、离线与重挂载，查询不写盘。TRYING 的真实
访客恢复不在本轮证据范围，独立 Fs 生命周期仍待实现。

完整 `tools/test.py` 含初始构建通过（4373.12 秒），保留全部旧宿主/集成/访客门禁；
602 项 ABI 与七项产物相符。完整冻结、发布/实际 ZIP、托管结果分别核对，证明见
PROGRESS 和动态恢复文件，不把本地结果称为新提交托管通过。

## 独立 Fs 命名空间与故障恢复（2026-11-12）

统一驱动新增五组实际生产控制器/回调/运行时/Fs 入口/Root 传输宿主检查
（5506/30/29/2638/48065），应急控制台实际文件 SDK 33016 项和持久化 DIRTY/未知完成
13867 项。`test_namespace_ownership.py` 解析三个实际 ELF 的符号和装载段，验证 Root
不含 namespace/事务/磁盘解析状态，Fs/Persist 归属与 RW/暂存上限，不以源码文本代替。

`qemu_namespace_recovery_test.py` 在 legacy/modern 各启动一次，合计六次真实 Fs 死亡。
覆盖挂载描述与 dup、旧 Root/应用引用、DIRTY 拒绝后显式恢复、TRYING 整个事务区和所选包
摘要保持、撤销/账户/会话、磁盘生命周期独立、离线 shell 与普通 bundle 应急输出，及恢复
后旧引用继续失效。RAM 易失内容不做持久保留；未知持久化完成必须失败关闭，通用服务自动
恢复、并发取消和真实硬件断电不在本轮证据范围。

专项含初始构建通过（293.79 秒、8 VM），完整 `tools/test.py` 从初始构建通过
（3400.97 秒），保留旧门禁。646 项 ABI 只追加明确审阅的 44 项常量，三种真实编译漂移
负例保留；七项产物匹配，默认三密钥保持。发布、实际 ZIP 和新 head 托管证明分别核对，
具体路径及后续任务见 PROGRESS。

## 管理器身份与包装载准入（2026-11-13）

663 项生产账户/会话策略、2152 项真实 CBOR 包准入与 7 组真实编译边界通过。身份表为
管理器内部不透明对象，只读视图不能写入；包准入没有账户/命名空间依赖；运行时不能
访问宿主夹具入口。两种传输中的普通账户管理命令、installed 与模块冒充应用拒绝、
普通 hello 运行、其他账户主目录委派拒绝，以及 Fs 六次死亡后的身份保持均验证。

当前作者基线已是 4096 字节消息和 660 项 ABI。修正定位读取宿主夹具的旧 258 字节
输出区，保留首尾和未写区守卫；4060596 项定位读取检查通过。报告与发布门的文件、
调度、内存等 11 项数量同步到真实宿主输出，未删除断言或改变运行时文件语义。

Fs 回调容量与当前消息同步，52 项生产运行时宿主覆盖大载荷、语义拒绝与坏回复保护；
实际访客验证 512 字节控制台写、1024 字节持久文件读取和只读委派不改盘。
源码冻结的初始构建专项 592.01 秒通过，实际 15 VM（账户2、kind2、Fs恢复2、
硬件4、POSIX1、SDK2、RPC2）；硬件只属 E2，覆盖 AHCI512、NVMe512 与 NVMe4096 部分写/重启。
完整 `tools/test.py` 含初始构建通过（4647.76 秒），保留全部旧宿主/集成/QEMU 及作者
新场景。660 项 ABI 与作者参考一致，七项产物和默认三密钥保持；发布、实际 ZIP 与新 head
托管证明分别核对，不能替代 GOALS 的 E3/E4 验收。证明路径见 PROGRESS。

## 未登记文件对端的接收能力清理（2026-11-13）

`tests/integration/test_file_ingress.py` 提取并编译生产 Child 查询和接收函数，模拟
RECV 已安装的能力账本；20001 项覆盖已知/未知发送者、附加能力/普通文件句柄、回复、
分发及接收失败。修复前实际函数失败，修复后通过，未用重写模型代替生产处理函数。

`tests/qemu/qemu_file_peer_test.py` 以真实签名服务在应用表外发送附加能力，保持发送方
存活以免进程退出掩盖遗漏。legacy 与 modern 各 3 批 × 64 次，总 384 次，逐次校验
Root 占用等于原值加一个控制端点，结束恢复；普通 hello/echo、alice 管理门、模块种类
拒绝及磁盘字节保持。源码冻结、含构建专项 394.64 秒/8 VM 通过，
另覆盖文件 SDK、两种传输下六次 Fs 死亡和账户会话。完整 `tools/test.py` 及发布门
纳入本轮计数和两次 VM/384 次转移标记，不能复用 PR17 的旧结果作为当前通过证明。
完整/发布与实际托管状态分别记录在 PROGRESS 和动态恢复文件。

## Linux blob跨平台汇编检查

`tests/integration/test_linux_blob_assembly.py`使用生产生成器和真实Zig汇编器/objcopy，
逐字节核对Windows/POSIX及含空格路径下三个载荷的内容和4096对齐；同名同长内容
改写必须刷新源摘要及实际输出。两平台宿主入口和发布门均要求该结果。Core宿主
夹具补齐USB硬件桩，驱动行为仍以实际USB QEMU为证，Linux兼容保持原七工具及
系统调用探针。完整验证状态独立记录，不能用专项或被中断的部分结果代替。

## 持久化 READ 回复范围与状态宽度（2026-11-13）

`test_persist_metadata.c` 直接包含生产客户端，并保留真实 TRYING 卷和原 DIRTY/未知
完成测试，合计 14434 项。新增全宽/跨消息/短读/EOF、大偏移、非法头/关联/状态、
接收能力清理与请求/数据区双重长度界限，逐例核对整个输出区及守卫；2^32 状态不能
窄化成成功。独立旧函数基线接受四种不合法 READ 回复，但未执行越界复制。

`qemu_file_rpc_test.py` 保留 1024 字节回调和只读拒绝，另在两种传输中创建 8192 字节
笔记，真实签名应用顺序读两个 4096 字节块，再读 EOF；核对原前缀和全部补零尾部，
读取不改盘。专项、完整、发布和新 head 托管状态分别记录于 PROGRESS，不复用 PR18
的旧结果。本轮没有在真实访客中替换恶意 Persist 服务；畸形回复属于宿主传输夹具证据。

## 持久化分块/握手与空文件管理拒绝（2026-11-13）

生产客户端宿主合计 16821 项，保留原 READ/元数据、真实 TRYING 卷和 DIRTY 检查。
新例覆盖空/NULL/超限上传、成功 ACK 的实际进度、首块及后续块畸形、固定总量与容量、
完整输出守卫和已验证前缀、attach 的两个操作/完整头/64位状态/能力清理，以及所有
语义错误、发送/接收失败和请求号耗尽。mock 自身限制分块交换次数，避免旧零 ACK
回归挂住宿主测试。新增不改 I/O/cache/trust 的快照从新测试块起点建立，原 DIRTY
用例的括号计数断言保持。

`qemu_persist_chunk_test.py` 在 FAT32 资源卷副本上创建合法空文件，保留原来的
8336 字节签名应用和数据卷。legacy/modern 分别从独立副本启动。
三块 STAGE 后核对数据卷上的完整签名包，实际预览/导出
执行；PENDING 与 STABLE 下各重复空路径安装/撤销拒绝，合计 32 次且盘字节/信任/笔记
不变，普通应用仍运行。每个 VM 两次停/启磁盘并重新附着，再运行已安装包，合计四次。
发布报告核对本轮清单记录、时间、两种传输各自的启动与计数、唯一汇总。
单独保留的 `persist-chunk-results.json` 仅供诊断，不能替代运行日志。

旧镜像的单 VM 基线实际出现空文件撤销复用旧暂存、代次 2→3/撤销数 0→1，已另存
证明；首个 SFRFS1 夹具因不允许空文件在启动前失败，改用作者支持的 SFRFS2 后才
得到基线，不把该失败当作通过。坏服务 ACK/分块只在宿主夹具验证，QEMU 覆盖正常
IPC 和真实空输入拒绝；不能将 E1/E2 描述为未签名利用或真机验证。

## 运行期撤销快照与 Root 准入（2026-11-13）

`tests/host/test_trust_sync.c` 直接编译完整生产客户端、namespace 和真实 trust/密码学
实现，原496项（现999项，新增撤销错误/显式未知完成见后节）：规范空表到八项、重复和旧表、畸形回复/状态/能力、原子容量失败、
非容量修复、临时离线回退、初次就绪、已确认撤销后同步失败、DIRTY不清除、BEGIN/
安装/撤销无新增权限、FINISH与已有数据路径保留。原客户端16821项独立保留。
`tests/integration/test_trust_boundary.py` 编译实际 Root `package_get`，一组76项验证
四种错误与四个入口在存储/映射/包认证之前拒绝，成功路径仍工作。

`tests/qemu/qemu_trust_sync_test.py` 在 legacy/modern 各启动一次。它用已有开发模块
签名者生成另一个实际 Persist 测试包，只改回复时注入一次坏快照；默认生产模块不变。
四次畸形快照、八次新包拒绝、四次有效同步恢复，逐步核对 PENDING/盘字节、已提交
撤销不重放、缓存及备用签名应用、普通服务。finally 恢复并校验 bundle/payload/EFI；
若额度或进程中断，停止本聊天测试树后执行：

```powershell
python tests/qemu/trust_sync_fixture.py --restore
```

恢复使用工作区内状态文件和逐项摘要备份，不把故障 EFI 当成交付产物。每次真实运行
写 `build/trust-sync-results.json`，完整测试汇总与发布门检查其四次坏快照/八次权限
拒绝/四次同步、两次启动和产物还原证据。含构建、冻结专项276.38秒/12VM通过，另含
既有trust4、Fs2/六次死亡、硬件4；本轮完整、实际ZIP与托管状态分别以 PROGRESS 为准。
没有用 E1 代替真实访客故障，也没有用 E2 代替 E3/E4。

## 块回复与真实故障驱动（2026-11-13）

FAT32 测试夹具等待笔记数据、新清单以及最终刷新成功后才允许注入一次读取回复错误。
Root 路径核对整段读取 `OP_BLOCK_READ_RUN`，Persist 路径核对半扇区读取。注入前检查
实际清单的代数和笔记内容，拒绝及恢复后分别比较整盘字节。

`test_block_reply.py` 编译两个实际call、扇区复制循环及共享私有校验器，合计3968项。
覆盖七种正常操作、20种坏帧/64位状态/能力/关联、全部21个既有负错误的语义与传输
路径、正SEND异常、耗尽不发送，以及完整512字节输出守卫和首/后半块拒绝。Windows
宿主保留guest的64位task-status哨兵，未改变生产函数来迁就LLP64。

初始构建、冻结源码正常硬件4、分块2、信任2及完整IOMMU专项726.42秒通过。
`qemu_block_reply_test.py` 使用另签名的实际virtio驱动，普通笔记提交后仅向指定Root/
Persist客户端注入一次错误操作码READ；legacy/modern共四次启动89.47秒通过。分别
核对Root拒绝后bundle可用、Persist挂载故障的新包信任屏障、控制台、显式驱动重建/
重新附着、已提交笔记与盘字节。首次错误期待缓存notes-size不可用，改为既有缓存
语义后整套通过；首次失败日志单独保留，不能当作验证成功或改成设备健康断言。

真实结果写入 `build/block-reply-results.json`，完整汇总/发布门要求四次拒绝和恢复、
默认产物还原及原盘保持。测试默认驱动没有故障分支；中断先停止本聊天测试树，再：

```powershell
python tests/qemu/block_reply_fixture.py --restore
python tests/qemu/trust_sync_fixture.py --restore
```

两种夹具有独立状态/逐项摘要备份，禁止重叠运行。完整本地、实际ZIP及精确head的
Windows/Linux托管结果另见PROGRESS；E1/E2不等于真机/长稳，真实WRITE未确认完成
不在这组READ注入的完成声明之内。

## 撤销报错后的核对与显式未知完成（2026-11-13）

实际客户端/trust现1003项，包含原496项；新增20种确定负结果后的权威核对、无害
拒绝、负结果再遇坏/不可用列表、发送拒绝、接收超时、原错误保留及七种变更操作
收到认证COMMIT_UNCERTAIN时保留DIRTY。原16821项客户端/真实TRYING卷保持。

含初始构建、源码冻结专项363.74秒/18VM通过。新 `qemu_revoke_failure_test.py`
六次启动使用签名服务在真实提交后报DEVICE_GONE或COMMIT_UNCERTAIN；双传输验证
两次即时政策核对、两次未知完成/卸载拒绝及重启持久性，四次无害文本包拒绝不改盘，
备用签名者与控制台可用，不重放变更。另含原trust6、Fs2/六死亡、硬件4，Root准入76、
ABI九组/660、实际归属四组保持。故障包仅测试，finally/额度中断恢复默认产物摘要。

结果 `build/revoke-failure-results.json` 纳入完整汇总和发布门。旧产品与实际客户端
基线分别保存，不在修复后重新生成冒充旧结果。模型是签名服务提交后报错，不是
真实EIO或断电；新完整、实际ZIP与精确head托管状态分别以PROGRESS为准。

首次新完整在QEMU EIO状态提示处失败的原日志保留，不计通过。补本地UNAVAILABLE code20/
零RPC检查后，当前初始构建冻结复验770.12秒/实际52VM通过；11次签名故障及真实
QEMU EIO的未知完成检查要求新包/卸载拒绝，原盘/银行/重启断言保持。完整重新从
初始构建执行；此前999/18VM属于诊断补丁前的独立证据，不能替代当前复验。

## Persist静默预检分层验证

`python tools/test.py` 包含 `test_persist_quiescence.c` 的实际Root客户端/解析器386项、
实际事务卷22713项（保留原16821项测试）和 `test_persist_quiescence.py` 提取生产
Root账本函数的104项。宿主畸形/发送者/能力回收验证不冒充真实跨进程恶意发送者。
`qemu_persist_quiescence_test.py` 在legacy/modern两次真实启动中执行PENDING/STABLE
观察、活TRYING/打开描述/DIRTY拒绝和账户管理员门；BEGIN/FINISH各一次之外代次
及数据不变。既有真实EIO未知完成用例还要求预检返回20，不释放DIRTY或重放。
这只是只读前置观察，并未验证Persist停止/重启。当前完整/发布/托管结果见PROGRESS。

## WRITE ACK 精确长度与进度（2026-11-15）

`test_persist_write_reply.c` 编译实际客户端，以有界宿主传输检查正常块边界、高位偏移、
畸形完整头/发送者/编号/长度/偏移/状态、能力回收、已知错误及未知完成。693161项
检查通过，其中120种畸形、60种已知错误、33种未知完成、8种传输案例。未知完成
不得释放DIRTY，后续查询/写入/预检不发送RPC；已知且完整的错误保持原返回值与可用性。
旧实现探针仅允许一次额外SEND，输入有足够填充并核对守卫，不制造无限循环或实际越界。
该宿主证据为E1，不证明真实服务恶意行为或真机问题。

`python tests/qemu/qemu_persist_write_reply_test.py` 的E2已通过：签名夹具包含实际Persist
事务实现，真实WRITE提交成功后仅损坏一次ACK长度，保持status为请求长度。双传输×
零/过长四次故障启动及四次还原生产服务恢复，核对唯一generation增量、精确笔记、
其他事务键/原盘不变、未知完成后的零RPC与重复查询/写入/卸载/新包拒绝。逐命令等待
新的完整结果行及提示符，避免命令回显或旧提示符误判；双方夹具启动前拒绝重叠并在
finally用摘要备份还原。真实结果 `build/persist-write-reply-results.json` 登记为
`persist_write_reply_qemu`，发布门同时要求完整E1/E2字段和四组实际案例。未模拟真实
硬盘EIO或掉电，不替代E3/E4。
当前main整合的初始构建、QEMU、完整与新head托管结果见PROGRESS。


2026-11-15基线说明：上述WRITE E1/E2结果属于79d30c3。现已接上作者ff5733c的Linux S4，
新组合已取得初始构建/全宿主及八个QEMU脚本通过（含新WRITE八启动）。完整、发布与
新head托管仍待完成，按PROGRESS核对，不沿用旧基线的完整或托管结果。

## Persist 围栏 E2 专项（2026-11-16）

`qemu_persist_fence_test.py` 已通过真实四启动 E2；完整套件与发布仍待独立验证。
已组合经独立审阅的 setter、raw exchange、CREATE 类型和磁盘回调修复，从冻结
生产源码 c0487d7 新构建/全宿主171.31秒通过。E2脚本仅修正登录完整行/失败清理后
为9329d9d，所有生产输入和七份产物逐字节保持，来源与延续分别记录。双传输各在签名真实 Persist 上先
测 STABLE/PENDING 健康 acquire/104/cancel、真实 Fs 引用排空、令牌、后端/原始
控制拒绝和 RAM/bundle 行为，然后触发已有签名 WRITE 的真实未知 DIRTY。默认
EFI finally 恢复后各新启动一次，总计四次启动；四个健康单元、两次真实未知 DIRTY、
两次生产恢复和四个普通用户拒绝均通过，结果仅由真实运行产生。

CLI 检查使用每次新输出偏移、完整结果行及新提示符；整盘、代次、选择器、槽和
笔记分别比较。共享 EFI/OVMF/夹具禁止重叠，失败走 VM 关闭和持久 finally 恢复。
健康阶段不终止 provider，未知状态不由测试标志制造或解除。新独立发布门拒绝
缺失状态/传输、真实 DIRTY、默认恢复或整盘保持证据，并重新核对实际 EFI 和九份
关键输入摘要。提取实际生产 AST 的41项回归验证过期/缺失/变化输入拒绝及文档提交
放行；没有用它生成 E2 通过记录。全量宿主实测控制台676项、围栏3318项、前端243项，
边界和接口见 PERSIST_FENCE.md。
