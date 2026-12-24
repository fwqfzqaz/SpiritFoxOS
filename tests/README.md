# 测试

测试按运行方式分为三类，统一入口是 `fox test`（等价于 `python3 tools/test.py`）。清单是数据：`tests/manifest.json`。

| 目录 | 类型 | 说明 |
| --- | --- | --- |
| `host/` | C 宿主测试 | 直接编译并链接真实内核/服务实现，覆盖边界、损坏与故障注入。 |
| `integration/` | Python 集成测试 | 包格式、CBOR、签名锚点、FAT32 镜像与命名空间所有权。 |
| `qemu/` | QEMU 端到端测试 | 真实 UEFI/ring-3 启动，按 baseline/persistence/devices/system 分组。 |

## 文件系统用例

- `host/test_fat32.c`：FAT32 驱动与固定文件存储（格式化、LFN、跨簇 I/O、截断、
  重命名、清单校验）。
- `host/test_ext2.c`：ext2 驱动（自动探测、statfs、目录、间接块读写、写入/截断/
  删除、目录与 rename、POSIX 属性、硬链接与符号链接（fast/slow、悬空与环）、
  只读挂载拒绝、重启持久化、坏 magic 与不兼容特性拒绝，写后镜像经
  `e2fsck -fn` 校验），镜像由 `package/mkext2.py` 生成。
- `host/test_ext2_robust.c`：坏镜像加固（固定种子变异超级块/描述符/inode/目录/数据，
  断言不崩溃、不挂死且错误码在文档集合内；可在 ASan/UBSan 下运行）。
- `host/test_ext2_htree.c`：目录索引读取。`mkext2.py --fanout` 生成 5000 文件的
  大目录，`e2fsck -D` 建 htree 后用设备读计数确认命中只扫描一个叶块；索引目录
  写入后标志清除、`e2fsck -fn` 仍干净（无 e2fsprogs 时跳过）。
- `host/test_fs_layout.c`：整盘卷布局。`mkdisk.py --layout fat32:2M,ext2:2M` 生成
  GPT 双分区镜像，`sf_layout_select` 选择系统卷与 ext2 持久卷并分别挂载；持久卷
  写入重挂载读回，抽出分区镜像经 `e2fsck -fn`；另覆盖单分区回退、损坏 GPT 与
  legacy 无分区表。
- `host/test_ext2_power.c`：掉电注入。记录负载期间的每条扇区写，把写日志的
  60 个前缀回放成“掉电瞬间”，再用 `e2fsck -fy` 修复、`e2fsck -fn` 复查并只读
  遍历目录树；断言任何前缀都能修复到干净状态。
- `host/test_namespace_fat32.c`：经命名空间客户端的创建、跨目录移动、只读拒绝与
  重挂载。
- `host/test_namespace_ext2.c`：同一流程跑在 ext2 卷上，并校验创建 mode、chmod/chown
  落盘与写后 `e2fsck -fn` 一致性。
- `package/mkfat.py` 与内核驱动共用几何算法；`mkreadfs.py`/`mkpersist.py` 仅保留
  兼容入口。

## 运行

```bash
./fox test                                   # 构建 + 宿主 + 全部 QEMU
./fox test --host-only                       # 仅构建与宿主/集成测试
./fox test --group baseline                  # 一个 QEMU 分组（可并行 CI）
./fox test --only qemu_trust_test            # 单个用例，便于复现
./fox test --skip-build                      # 复用已有构建镜像
./fox test --aggregate-only                  # 只聚合已有 build/results/
./fox test --list                            # 列出全部用例与分组
```

每个用例写自己的 `build/results/<name>.json`（含退出码、耗时、命令、日志路径与证据文件摘要），编排器只负责聚合。新增用例改 `tests/manifest.json`，不需要修改 `tools/test.py`。

`python3 tests/integration/test_linux_elf.py` 用项目固定 Zig 交叉生成真实 x86_64 static-PIE（含一条 `R_X86_64_RELATIVE`），验证 S1 装载核心的校验、段计划与检查工具；宿主侧正负例与固定种子变异在 `tests/host/test_linux_elf.c`。

`python3 tests/integration/test_manifest_profile.py` 专项检查 JSON 源预算、重复键和独立作者 schema，并以真实 ELF / C 验证器测试 CLI 打包。schema/清单离线命令还在无共享库、无密钥的隔离副本中验证；完整专项的真实打包部分需要先构建。

`python3 tests/integration/test_abi_snapshot.py` 实际编译共享头文件探针，对照审阅参考和独立 wire 大小；另在临时头文件副本中验证操作码漂移、同大小字段交换和有符号性改变都能检测。正式头文件保持不变。

单独运行某个 QEMU 场景：

```bash
./fox run                    # 交互启动
./fox run --persist          # 可写持久盘
./fox qemu persist           # 单个场景：持久化
./fox qemu net               # 单个场景：网络
./fox qemu trust             # 单个场景：信任策略
```

`fox qemu list` 列出全部场景；也可以直接 `python3 tests/qemu/qemu_<场景>_test.py`。

QEMU 场景共享 `tests/qemu/qemu_test.py` 中的固件探测、启动参数和工作区临时目录。Windows 使用工作区 `.tools/qemu`，Linux 使用系统 `qemu-system-x86_64` 与 OVMF。测试产物和串口日志写入被忽略提交的 `build/`。

默认虚拟硬件对齐当代 x86_64 机器：q35 + UEFI、`-cpu max`、`-smp 2`。块设备默认使用 legacy virtio，因为内核只在 VT-d 隔离驱动时暴露 virtio 1.0 BAR；现代存储路径由 `qemu_hardware_test.py`（AHCI、NVMe、4K LBA）和 `qemu_iommu_test.py`（现代 virtio + VT-d）覆盖。需要复现旧配置时使用 `qemu_test.py --cpu ... --smp ...`。
