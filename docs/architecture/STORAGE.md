# 存储服务与通用文件系统

2026-12-19。本项目不再使用自研磁盘格式。legacy 档位的整盘由两个 64 MiB FAT32 卷
组成，新布局可用 GPT 把磁盘切成多个按角色分配的分区；文件系统实现为可插拔驱动，
`sf-fs.sfmod` 只依赖通用卷接口。真正的块请求仍由独立 CPL3 驱动
`sf-virtio-blk.sfmod` 完成；`sf-init` 保留块代理与 `/disk` 投影。

## 硬件与授权

仅支持 PCI legacy/transitional virtio-blk：vendor/device `1af4:1001`、BAR0 I/O、单队列、
最多 256 个描述符、单请求在途、512 字节扇区。默认模式只协商只读特性；显式写模式下
额外协商 OUT 与 FLUSH。QEMU 参数为
`disable-modern=on,disable-legacy=off,vectors=0`。

`sf-init` 枚举 PCI 总线 0，Core 0 再核对设备身份和 BAR。legacy 驱动只能通过系统调用
访问 BAR 的 64 字节端口范围；modern 驱动仅映射已核实 BAR4 的 16 KiB uncached MMIO。
均不能读写 PCI 配置、串口或其他端口。只有驱动获授固定 64 KiB DMA 区；此区不进入
通用页池。隔离模式交付 IOVA 而非 CPU 物理地址。

内核只管理授权、映射和撤销；描述符链、队列、特性协商、容量、超时和请求状态均由
用户态驱动处理。驱动使用轮询和内存屏障，不开放设备 IRQ。

停止和崩溃都先写设备复位，清除 Bus Master，并读回确认。确认失败时保留页并禁止新
授权。成功释放 I/O 后，旧进程仍可能映射 DMA 页，因此拥有者身份保留至旧地址空间
销毁；随后才允许新实例映射。测试包含旧进程已停止设备但仍存活时，新实例授权返回
忙的情况。

没有 DMAR 的默认配置是可信驱动模式，固定缓冲区和端口权限不能阻止任意 DMA。可选
Q35 VT-d 模式使用 modern ACCESS_PLATFORM 和仅覆盖 arena 的设备页表；真实越界 DMA
读写触发故障、保持 canary 不变并终止隔离驱动。完整范围与失败策略见
[IOMMU.md](IOMMU.md)。

## AHCI 与 NVMe

2026-11-12：`sf-init` 在 PCI 总线 0 上按 class code 收集存储候选：virtio-blk
（`1af4:1001`/`1042`）优先，其次 AHCI（01/06/01），最后 NVMe（01/08/02），最多 64 项。
每个候选都在 ring-3 `sf-ahci.sfmod`/`sf-nvme.sfmod` 中启动并尝试挂载；挂载失败后
`sf_storage_restart_next` 释放该实例并转向下一个候选。

块协议始终以 512 字节扇区计数。驱动读取 ATA IDENTIFY word 117 或 NVMe `LBADS`，
接受 512、1024、2048、4096 字节的设备逻辑扇区；`sf_lba_split` 把协议字节偏移映射为
设备 LBA 与块内偏移。逻辑扇区大于 512 字节时，驱动缓存一个完整逻辑块并执行读-改-写。
该状态机集中在 `sf_bridge_*`，AHCI 与 NVMe 共用。BLOCK_FLUSH 在三个驱动上语义相同：
丢弃未完成的半块后向设备发出真实 FLUSH。

## 块协议

通过 ABI 1 的端点消息传输，消息数据区为 4096 字节；块传输内部按 256 字节半块分帧：

| opcode | 请求 | 响应 |
| --- | --- | --- |
| BLOCK_INFO (50) | 无正文 | sectors:u64、sector_bytes:u32=512、readonly:u32=0 或 1 |
| BLOCK_READ (51) | offset 为 512 对齐；mode=0 或 256；length=256 | 同一扇区对应的半块 |
| BLOCK_WRITE (52) | 两个有序半块 | 只读模式拒绝；可写模式写入 |
| BLOCK_STOP (53) | 无正文 | 设备复位/撤销结果 |
| BLOCK_FLUSH (54) | 无正文 | 等待实际设备 FLUSH 完成 |
| BLOCK_WRITE_RANGE (55) | offset=起始 LBA，handle=结束 LBA（不含） | 兼容接口；FAT32 双卷布局下不再使用 |
| BLOCK_DMA_PROBE (56) | 根测试命令 | 仅在 ISOLATED 模式刻意触发硬件故障 |
| BLOCK_READ_RUN (57) | offset 为 512 对齐；length 为 512 倍数且 ≤ `SF_BLOCK_RUN_BYTES` | 同一段连续扇区 |
| BLOCK_WRITE_RUN (58) | offset/length 同上，且整段落在已声明写区间内 | 一次写入整段连续扇区 |

文件系统通过两个半块请求取得一扇区；批量路径改用运行读写，一条消息最多搬运
8 个扇区（4 KiB）。virtio-blk 直接实现运行写；AHCI/NVMe 暂只支持半块写，由
`sf-init` 的块代理退回逐扇区写，语义不变，只是多几条消息。驱动使用单调截止
时间；超时先撤销设备再报错。

## 磁盘布局

单块设备按固定扇区切成两个等长 FAT32 卷：

| 范围 | 扇区 | 挂载点 | 用途 |
| --- | --- | --- | --- |
| `[0, 131072)` | 0–131071 | `/disk` | 系统资源、模块与只读签名包 |
| `[131072, 262144)` | 131072–262143 | `/persist` | 持久化固定文件与更新状态 |

卷大小 64 MiB。512 字节簇下每卷约 12.9 万个簇，满足 FAT32 的簇数下限，可被其它
系统直接识别。两份卷互不共享扇区；`/disk` 可为只读，`/persist` 仅在设备可写时挂载。

创建镜像（`mkfat.py` 与内核驱动使用同一几何算法）：

```bash
python3 tools/package/mkfat.py --out build/custom.img \
  /bin/demo.sfk=build/hello.sfk
```

### GPT 分区视图（F1）

`include/gpt.h` + `services/gpt.c` 提供只读 GPT 解析：校验 PMBR 保护分区、头部 CRC
与条目数组 CRC，拒绝重叠、越界和非法条目宽度；没有 0xEE 保护分区时返回
`SF_NOT_FOUND`，由调用方回退 legacy 固定双卷布局。分区上限 16
（`SF_GPT_ENTRY_MAX`），条目数超限返回 `SF_NO_SPACE`；底层设备没有写回调时每个
分区带 `SF_PART_FLAG_READ_ONLY`。

驱动只拿到 `SfFsDev{base,sectors}`：FAT32 的 BPB 解析与全部扇区读写都经
`sf_fs_dev_read/write/flush`，卷内 LBA 0 对应分区起始扇区；跨分区访问在
`sf_fs_dev_partition`/`sf_fs_dev_read` 处返回 `SF_INVALID`，驱动无法看到其它分区。

镜像由 `tools/package/mkdisk.py` 生成（PMBR + 主/备 GPT + 多个 FAT32/ext2 分区，
FAT32 内容复用 `mkfat.build_volume`，ext2 复用 `mkext2.create`）：

```bash
python3 tools/package/mkdisk.py --out build/disk.img \
  --layout fat32:64M,ext2:16M \
  --file 1:/etc/readme.txt=README.md \
  --file 2:/etc/hello.txt=README.md
```

`include/fs_layout.h` + `services/fs_layout_select.c` 把“整盘区域选择”抽成可宿主
测试的单元 `sf_layout_select`：没有 GPT 时返回 legacy 固定双卷（均为 FAT32）；
GPT 存在时第一个基本数据分区是系统卷，第二个是持久卷并置
`SF_LAYOUT_PERSIST_EXT2`，单分区 GPT 的持久卷回退到 legacy 偏移。`sf-fs` 挂载
时用该单元建立 `/disk`；`/persist` 的数据层仍由 `sf-persist` 以固定偏移挂载
FAT32，切换到 ext2 分区是后续工作（格式化与挂载路径已由宿主
`test_fs_layout` 覆盖：GPT 上的 ext2 分区可直接 `sf_fs_mount`、写入并重挂载）。

## 可插拔文件系统接口（VFS v2）

`include/fs_driver.h` 定义卷、块设备视图与带能力的 vtable。上层不出现 BPB、FAT 或
目录项。上限按生产级天花板定义：路径 4096 字节、名称 255 字节、64 个已注册驱动、
8 个同时挂载点、64 位偏移与目录游标。

```c
typedef struct {
 const SfFsOps*ops; SfFsDev dev; uint64_t bytes; uint8_t volume_id[16];
 unsigned mounted,writable;
 void*state; size_t state_bytes; SfFsPool*pool;   /* 驱动状态由挂载器从池分配 */
} SfFsVolume;
```

驱动声明 `caps`（原子 rename、POSIX 元数据、符号链接、硬链接、日志、稀疏文件、
只读、目录索引）与 `state_size`；`SfFsMountOptions{writable,flags}` 表达只读、
NOEXEC、OVERLAY。vtable 为 `name / id / caps / state_size / probe / mount / unmount /
format / statfs / getattr / setattr / stat / readdir / read / write / truncate /
create / link / symlink / readlink / unlink / rmdir / rename(flags) / flush / fsync`。

- `state_size` 替代内联的 4 KiB 状态数组：`sf_fs_mount` 在挂载时从调用方提供的
  `SfFsPool` 按卷分配，`sf_fs_unmount` 归还并调用驱动的 `unmount`。
- `sf_fs_pool_init/alloc/free` 是首次适配 + 相邻空闲块合并的固定内存池，块头内联在
  池内存里；服务不因此依赖通用堆分配器。
- 能力协商取代格式名分支：上层根据 `caps` 决定能否宣称原子 rename 或 POSIX 元数据。
- `statfs` 报告总/空闲字节（FAT32 扫描 FAT 统计空闲簇）、块大小；`getattr` 返回
  64 位大小与类型，没有 POSIX 元数据的格式把 mode/uid/gid 置 0，由命名空间 sidecar
  维护；FAT32 的 `setattr` 明确返回 `SF_READ_ONLY`，ext2 按给定值改写 inode 的
  mode/uid/gid，命名空间的 chmod/chown 经 `SfNsDirBackend.assign` 传播到卷。
- `rename` 带 `SF_FS_RENAME_NOREPLACE / EXCHANGE` 标志；驱动不支持时必须拒绝。

`include/fs_mount.h` + `services/fs_mount.c` 提供挂载表骨架：挂载点按最长前缀匹配，
驱动只看到挂载点内的相对路径；跨挂载 rename 返回 `SF_EXDEV`。`sf-fs` 目前发布一个
`/disk` 挂载，`sf-persist` 直接持有自己的卷对象。

驱动通过格式名注册，内置表上限 64（`SF_FS_DRIVER_MAX`）。`sf_fs_mount` 在名称为空时
依次调用已注册驱动的 `probe` 自动探测；`sf_fs_probe` 返回格式号。新增格式只需实现
一份 `SfFsOps` 并加入 `services/fs_driver.c` 的内置表，命名空间、持久化存储与镜像
工具均无需改动。

FAT32 是第一个驱动（`SF_FS_FORMAT_FAT32=4`，`services/fat32.c`，`state_size=36`）：

- 支持 8.3 短名与 ASCII 长文件名（LFN，最长 255 个码元），目录可嵌套；
- 两份 FAT 同步写入；簇分配带线性扫描提示；
- 卷根为簇 2，FAT[0..2] 按规范初始化；
- `caps=0`：不提供 POSIX 权限、时间戳或原子 rename；单文件上限 4 GiB−1；
- 驱动内部只在 `services/fat32.c` 出现格式细节。

`services/fs_driver.c` 是注册表、状态池与统一入口；`services/namespace_runtime.c` 只用
`sf_fs_*` 封装；`services/fat_store.c` 只在持久化进程中使用同一接口，并自带状态池。

### ext2 驱动（F2-1 只读、F2-2 可写）

`include/ext2.h` + `services/ext2.c` 是第二个内置驱动（`SF_FS_FORMAT_EXT2=2`，
`caps=POSIX_MODE|HARDLINK|SYMLINK|SPARSE|DIR_INDEX`，`state_size=52`）：

- 超级块位于字节 1024（扇区 2）、magic `0xEF53`；支持 1/2/4 KiB 块、rev0/rev1、
  128/256 字节 inode 与单/多块组；
- 目录项按 `rec_len / name_len / file_type` 遍历，要求 `FILETYPE` 特性；
- 读写支持 12 个直接块与一/二/三级间接块，空洞补零，大小与偏移均为 64 位；
- 可写子集：`create`/`unlink`/`rmdir`/`rename`（先建后删，非原子）/
  `write`/`truncate`/`setattr(mode,uid,gid)`；块位图与 inode 位图直接分配，
  空闲计数同步超级块与块组描述符，截断与删除回收数据块与空间接块；
- 所有修改直接落盘，没有日志：崩溃可能留下需要 fsck 的位图，这与只读里程碑的
  取舍一致，也是后续引入提交语义时要补的部分；
- 崩溃顺序：`unlink`/`rmdir`/rename 覆盖目标先摘目录项再释放 inode 与块；截断
  收缩先发布更小的尺寸并清零块尾，再回收数据块与空间接块。崩溃最多留下 fsck
  可回收的孤立 inode 或泄漏块，不会产生悬空引用；
- `rename` 支持 `SF_FS_RENAME_NOREPLACE`（目标存在返回 `SF_BUSY`），
  `SF_FS_RENAME_EXCHANGE` 明确拒绝；仍是先建后删的非原子操作；
- `fsync` 解析路径后 flush 设备，元数据在操作内已同步写入；
- 掉电注入：宿主 `test_ext2_power` 记录每条扇区写、回放 60 个前缀，
  `e2fsck -fy` 修复后复查干净并以只读方式遍历目录树；崩溃顺序保证损坏只落在
  fsck 可回收的孤立对象/位图差异内；
- 坏镜像加固：目录遍历拒绝尺寸大于整卷的 inode，目录项 `rec_len`/`name_len`
  越界一律 `SF_BAD_FORMAT`；宿主 `test_ext2_robust` 用固定种子变异镜像做
  120 组“不崩溃、不挂死、错误码白名单”的 fuzz-lite 检查；
- 支持稀疏文件与 >2 GiB 的大文件（`caps` 含 `SF_FS_CAP_SPARSE`）：空洞不分配
  块、读取补零，写入超过 2 GiB 时按需置 `s_feature_ro_compat.LARGE_FILE`；
  删除、整体清空与部分截断都按指针树处理：部分截断只沿已分配子树下降，
  整棵在保留边界之后的子树直接释放、整棵在边界之前的子树跳过，只有跨越
  边界的子树才递归，稀疏文件不再按文件大小逐块扫描；
- 支持硬链接：`link` 让两个名字共享 inode，`i_links_count` 大于 1 时
  `unlink`/rename 覆盖只减计数、不释放数据，最后一个名字消失才回收；
  目录不能硬链接，`caps` 声明 `SF_FS_CAP_HARDLINK`；
- 支持符号链接（`caps` 含 `SF_FS_CAP_SYMLINK`）：目标不超过 60 字节时内联在
  `i_block`（fast symlink），更长的目标写入数据块；`readlink` 不跟随末尾链接、
  缓冲区不足时截断不补 0。路径解析跟随中间段与末尾链接，支持绝对/相对目标与
  `..`，最多 8 层，超过返回 `SF_INVALID`；`unlink`/`rmdir`/`rename`/`link` 用
  nofollow 语义，只作用于链接自身。目标长度限制为 `SF_FS_NAME_MAX`；删除 fast
  symlink 时不会把内联目标误当块号释放；
- 读取 htree（`dir_index`，`caps` 含 `SF_FS_CAP_DIR_INDEX`）：超级块
  `s_feature_compat.DIR_INDEX` 且 inode `i_flags.EXT2_INDEX_FL` 时，`dir_lookup`
  先按 `dx_root/dx_node` 的 `dx_entry` 二分选桶、只扫描命中的叶块，哈希支持
  legacy 与 half_md4（ASCII 名称下 signed/unsigned 等价）；未命中、未知哈希版本
  或结构异常一律回退线性遍历，索引只加速不影响正确性。任何目录写入
  （create/link/symlink/unlink/rmdir/rename 的插入与移除）都会清除索引标志，
  目录退回线性布局，索引由后续 `e2fsck -D` 重建；块 0 的索引字节藏在 ".."
  的 `rec_len` 内，对线性遍历与 fsck 不可见；
- 时间戳来自 `SfFsDev.now`（`sf-fs` 接 `SYS_CLOCK_GET`；不可用时保持 0）：
  创建置 atime/mtime/ctime，写入与截断更新 mtime/ctime，`setattr` 更新 ctime，
  读取按 relatime 规则（跨过一天）刷新 atime；
- 明确拒绝 journal（compat）、RECOVER/extents/64bit/meta_bg 等未知 incompat 特性
  与未 clean 的卷，统一返回 `SF_BAD_FORMAT`；只读挂载（`SF_FS_MNT_READ_ONLY`）下
  所有写入口返回 `SF_READ_ONLY`；
- `statfs` 汇总块组描述符的空闲块/inode；`getattr` 直接暴露 inode 的
  mode/uid/gid/links；`setattr` 按给定值覆盖 mode/uid/gid，类型位由 inode 决定；
- 镜像由 `tools/package/mkext2.py` 生成（4 KiB 块、256 字节 inode、单块组）：

```bash
python3 tools/package/mkext2.py --out build/ext2.img --size-mib 8 \
  --dir /docs --file /etc/hello.txt=README.md
```

宿主 `test_ext2`（453 项）覆盖自动探测与按名挂载、statfs、目录枚举、直接/一级/
二级间接块读取、写入/覆盖/空洞/跨块拼接/截断/删除、目录 create/rmdir、rename
（含 NOREPLACE/EXCHANGE、跨父目录移动目录与覆盖目标）、POSIX 属性、只读挂载拒绝、重启后持久化，以及
坏 magic 与不兼容特性拒绝；写后的镜像必须通过 `e2fsck -fn`（无 e2fsprogs 时跳过）。
另用 `mke2fs 1.47 -t ext2 -b 4096 -I 256` 生成的 16 MiB 镜像
（`ext_attr/resize_inode/dir_index/large_file`）人工验证：挂载、目录枚举、200 KiB
文件读取，以及创建/写入/目录移动/删除后再 `e2fsck -fn` 零差异。驱动与 FAT32 并存，
`sf_fs_mount(name=0)` 按 probe 自动选择。

命名空间运行时已在 ext2 上验证：`test_namespace_ext2`（43 项）覆盖创建/写入/
rename/删除校验/跨目录移动/只读拒绝与重挂载可见性，`volume_create` 在驱动声明
`SF_FS_CAP_POSIX_MODE` 时把创建 mode/uid 写入 inode，chmod/chown 也经
`SfNsDirBackend.assign` 落到 inode（只读挂载拒绝）。`/persist` 仍用 FAT32，原子
rename 与事务提交、时间戳、100 GiB/100k 文件验收是 F2 的剩余项。

## 文件系统服务（sf-fs.sfmod）

`/disk` 投影先在有界声明数组中收集全部目录与文件，最后由命名空间一次发布。条目
读取失败、路径冲突或容量不足时保留原命名空间。只读投影、挂载租约和 sf-fs 的进程
归属保持，具体边界见 [NAMESPACE](NAMESPACE.md)。

`sf-fs` 不直接持有 virtio-blk 端点：`sf-init` 仍是驱动回复的唯一接收方，`sf-fs`
通过 `OP_FS_BLOCK_READ`/`OP_FS_BLOCK_WRITE_RUN` 请求半块或整段扇区。这样避免两个
进程并发接收同一驱动端点。

| 操作 | 请求 | 成功回复 |
| --- | --- | --- |
| `OP_FS_ATTACH_SEND (95)` | 附带 SEND 能力 | 记录块代理请求端点与容量 |
| `OP_FS_ATTACH_REPLY (96)` | 附带 RECV 能力 | 记录代理回复端点 |
| `OP_FS_MOUNT (97)` | handle=可写标志 | 自动探测并挂载卷 1，返回格式号 |
| `OP_FS_ENTRY (98)` | offset=槽号 | 路径与大小 |
| `OP_FS_FIND (99)` | data=命名空间绝对路径 | 槽号与文件大小 |
| `OP_FS_READ (100)` | mode=槽号、offset=文件内偏移 | 有界数据块 |
| `OP_FS_STOP (101)` | 无 | 卸载卷，由管理器回收 |
| `OP_FS_BLOCK_READ (102)` | offset=512 对齐 | 半扇区 |
| `OP_FS_BLOCK_WRITE_RUN (128)` | offset=512 对齐；length 为 512 倍数且 ≤ 4096 | 一次写入整段连续扇区 |

`sf-fs` 把连续扇区写先放进 4 KiB 写合并缓冲：满 8 个扇区或出现不连续扇区时以
`OP_FS_BLOCK_WRITE_RUN` 一次提交，使每个扇区的两次半块 IPC 降为一次运行请求；
读、flush、挂载与卸载前都会先刷新缓冲，失败时保留缓冲交由上层重试。

`OP_FS_FORMAT` 只接受空白设备，建立两个 FAT32 卷，并在卷 1 写入
`/etc/readme.txt`。命名空间目录、RAMFS、`/disk` 节点投影和持久化客户端仍留在
`sf-init`。

## 装载与引用

`/disk` 的文件、目录 open-description 都持有文件系统租约。独立 open 分别计数，dup
共享租约，最后一次 close 才释放。文件系统模块依赖块驱动；已挂载时停止驱动返回
依赖阻塞。卸载先关准入，忙时取消并恢复访问；没有引用后才移除节点、释放依赖并停止
驱动。

从盘装载模块时，进程服务以按需增长的匿名映射持有私有包，校验签名后创建地址空间。
从盘装载应用时，包体经 `SYS_SHM_CREATE/MAP/GRANT` 以只读共享内存交给 native 运行时；
仍拒绝缺块、长度变化和越界容量，再由运行时验证签名与装载计划。源盘不会在验证与
装载间被再次读取。

## 验证与限制

宿主 `test_fat32` 覆盖格式化、嵌套目录、LFN、跨簇读写、截断补零、重命名、删除、
只读挂载与固定文件存储的代次/摘要校验；`test_namespace_fat32` 覆盖经命名空间的
创建、跨目录移动、非空目录拒绝与重挂载；`test_gpt` 覆盖 CRC/GUID 向量、正常与
损坏 GPT、重叠/越界/条目超限、只读标志、分区视图隔离，以及 `mkdisk.py` 生成的
镜像能被驱动解析并挂载。QEMU 用例继续断言只读镜像运行前后摘要一致，以及可写盘
格式化、写入、重启恢复。

`tests/qemu/qemu_test.py` 的 `--storage badheader|badhash|badsignature` 通过重建
FAT32 资源卷构造损坏镜像。`tools/package/mkfat.py` 同时供构建与测试使用，避免
镜像与内核驱动出现几何差异。

仍有限制：无电源故障下的原子多文件提交；`rename` 为先建后删；不实现 POSIX 权限、
符号链接、硬链接、UTF-8 长文件名（仅 ASCII）或 4 GiB 以上文件；FAT32 卷不提供
存储认证，包仍须独立通过 Ed25519 信任策略。

接口实现依据 [OASIS virtio 1.1 legacy 规范](https://docs.oasis-open.org/virtio/virtio/v1.1/virtio-v1.1.html)、
[QEMU PCI ID 定义](https://www.qemu.org/docs/master/specs/pci-ids.html)和
[Microsoft FAT32 规范](https://learn.microsoft.com/windows/win32/fileio/fat-specification)。
