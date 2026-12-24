# SpiritFoxOS 实施进度

更新日期：2026-12-24（Asia/Shanghai）。

## 多文件系统框架 F2 GPT 布局选择里程碑（2026-12-24）

- 新增 `include/fs_layout.h` 的 `SfVolumeLayout` 与 `services/fs_layout_select.c`：
  把整盘区域选择抽成可宿主测试的单元。无 GPT 时返回 legacy 双 FAT32 固定偏移；
  有 GPT 时第一个基本数据分区为系统卷、第二个为持久卷并置
  `SF_LAYOUT_PERSIST_EXT2`；单分区 GPT 的持久卷回退 legacy 偏移；GPT 损坏
  明确返回错误。`sf-fs` 的 `select_volume` 改为调用该单元，行为保持不变。
- `mkdisk.py` 支持 `ext2:<大小>` 分区（内容交给 `mkext2.create`，要求整 MiB），
  `--file <分区>:<路径>=<本地文件>` 对 ext2 分区同样生效。
- 新增宿主 `test_fs_layout`（39 项）：GPT `fat32:2M,ext2:2M` 镜像上选择系统卷
  与 ext2 持久卷、分别挂载（FAT32/ext2）、持久卷写入并重挂载读回、抽出分区镜像
  经 `e2fsck -fn`；另覆盖单分区回退、损坏 GPT 与 legacy 无分区表。
- 范围说明：`/persist` 的*数据层*仍由 `sf-persist` 以固定偏移挂载 FAT32；
  本里程碑完成的是布局/选择单元与 GPT ext2 分区的格式化-挂载能力，数据层切换
  留待后续（需要把 `SfFatStore` 的固定文件表迁移到通用卷接口）。
- 仍待完成：`sf-persist` 数据层迁移到 ext2、镜像生成（`tools/build.py`）切换
  到 GPT 双分区。

## 多文件系统框架 F2 部分截断里程碑（2026-12-24）

- ext2 的稀疏文件部分截断改为按指针树裁剪（`truncate_indirect`）：以保留块数
  `keep` 为界，整棵在边界之后的子树按树释放、整棵在边界之前的子树直接跳过，
  只有跨越边界的子树才递归下降；释放块数（数据块与指针块）统一回写
  `i_blocks`。5 GiB 稀疏文件截到中间值不再按 130 万块索引扫描。
- 测试：`test_ext2` 增至 519 项（10d）：直接/单级/双级/三级间接各写一块后
  截到 1200 块，断言保留 A/B/C、双级后半段与三级子树被释放（空闲计数 +5 块）、
  越界读取 EOF，设备读计数 <200；删除后空闲计数回到创建前，写后仍通过
  `e2fsck -fn`。`test_ext2_power` 1808、`test_ext2_robust` 1255、`test_vfs` 137、
  `test_gpt` 67、`test_htree` 5041、`test_namespace_ext2` 57 保持通过。
- 仍待完成：100 GiB/100k 文件验收、真实块设备上的大文件时序。

## 多文件系统框架 F2 目录索引里程碑（2026-12-24）

- ext2 读取 htree（`dir_index`）：超级块 `s_feature_compat.DIR_INDEX` 且目录
  inode 置 `EXT2_INDEX_FL` 时，`dir_lookup` 按 `dx_root/dx_node` 的 `dx_entry`
  二分选桶并只扫描命中的叶块；实现 legacy 与 half_md4 哈希（ASCII 名称下
  signed/unsigned 等价），索引层数上限 2。未知哈希版本、未命中或结构异常都
  回退线性遍历，索引只加速不影响正确性。
- 写入索引目录（create/link/symlink/unlink/rmdir/rename）会清除索引标志，
  目录退回线性布局；块 0 的索引字节藏在 ".." 的 `rec_len` 内，对线性遍历与
  fsck 不可见，索引可由 `e2fsck -D` 重建。`caps` 增加 `SF_FS_CAP_DIR_INDEX`；
  `link/symlink` 在插入目录项后补写父 inode，避免追加块时尺寸不落盘。
- 工具：`mkext2.py` 置 `DIR_INDEX` 与 `s_def_hash_version=1`，新增
  `--fanout PATH=COUNT` 生成大目录；新增宿主 `test_ext2_htree`（5041 项）：
  5000 文件经 `e2fsck -D` 建索引后抽样命中、缺失名、嵌套路径、全量枚举，
  设备读计数确认命中只扫一个叶块（<100 次扇区读），写后索引标志清除且
  `e2fsck -fn` 干净，重挂载线性查找仍正确。
- 仍待完成：索引目录的增量维护（写入后保索引而不退化）、两级以上索引的
  写入支持。

## 多文件系统框架 F2 属性查询里程碑（2026-12-24）

- `namespace_runtime` 增加 `sf_nsv_slot_attr(slot,SfFsAttr*)`：按槽位路径转调
  `sf_fs_getattr`，把驱动的 `mode/uid/gid/links` 与 `atime/mtime/ctime` 暴露给
  同一进程内的服务与测试。线上协议仍是固定 32 字节 `SfFileStat`，不改变 ABI。
- 测试：`test_namespace_ext2` 增至 57 项，用可控墙钟在创建、chmod/chown、
  写入与 rename 后分别校验槽位属性与驱动 inode 一致（含 links、relatime 下
  atime 不刷新），并验证无效槽位返回 `SF_INVALID`；`test_namespace_fat32` 36、
  `test_ext2` 498 保持通过。
- 仍待完成：应用侧 POSIX/Linux `stat` 的时间戳暴露（需要扩展协议或新增只读
  查询入口）、时区处理。

## 多文件系统框架 F2 符号链接里程碑（2026-12-24）

- `SfFsOps` 增加 `symlink(target,linkpath)` / `readlink(path,out,size)` 与便捷
  入口 `sf_fs_symlink` / `sf_fs_readlink`；没有入口的驱动明确返回 `SF_INVALID`。
- ext2 按 fast/slow 约定落盘：目标 ≤60 字节且 `i_blocks=0` 时内联在 `i_block`，
  更长的目标写入数据块并在删除时按普通数据块回收；fast symlink 的 `i_block`
  是目标文本，`node_free_data_all` 跳过块号解析。目录项 `file_type` 写 7。
- 路径解析统一走 `resolve_mode`：中间段与末尾链接都跟随，支持绝对/相对目标与
  `..`（目录路径前缀弹栈），最多 8 层，成环或过深返回 `SF_INVALID`；
  `unlink`/`rmdir`/`rename`/`link` 使用 nofollow，只作用于链接自身。目标长度
  限制为 `SF_FS_NAME_MAX`，悬空链接允许创建，`stat`/`read` 报 `SF_NOT_FOUND`。
- 测试：`test_ext2` 增至 498 项（fast/slow 落盘、readlink 截断、相对与绝对目标、
  目录目标、悬空、环、rename nofollow、只读拒绝、重挂载后目标与内容仍可读），
  写后 `e2fsck -fn` 零差异；`test_vfs` 137、`test_gpt` 67、`test_ext2_robust`
  120 例、`test_ext2_power` 1824、`test_namespace_ext2` 47 保持通过。
- 仍待完成：命名空间/ABI 层的符号链接创建与 readlink 暴露、原子 rename。

## 多文件系统框架 F2 掉电注入里程碑（2026-12-24）

- 新增宿主 `test_ext2_power`：设备写回调记录每条 512 字节写，跑创建/写入 300 KiB
  文件/硬链接/rename 覆盖/截断/删除/建删目录的负载（实测 3429 次写），再把写
  日志的 60 个前缀回放成“掉电瞬间”。每个前缀先 `e2fsck -fn` 统计脏状态（57 个
  非法前缀），再 `e2fsck -fy` 修复、`e2fsck -fn` 复查必须干净，最后只读挂载并
  递归遍历目录树，确认目录项全部可解析、文件可读。
- 结果验证了崩溃顺序：先摘名字再释放 inode/块、先发布尺寸再回收块，把损坏限制
  在 fsck 可回收的孤立对象与位图差异内，没有出现不可修复或目录悬空引用。
- 测试：`test_ext2_power` 1824 项断言（60 个前缀）；`test_ext2` 453、
  `test_ext2_robust` 120 例、`test_vfs` 137、`test_namespace_ext2` 47、
  `test_namespace_fat32` 36、`test_storage` 83 保持通过。
- 仍待完成：日志/两阶段提交才可达的原子 rename、真实块设备上的断电时序。

## 多文件系统框架 F2 坏镜像加固里程碑（2026-12-24）

- 新增宿主 `test_ext2_robust`（fuzz-lite）：用固定 PRNG 种子对合法镜像做 120 组
  确定性变异（超级块、块组描述符、inode 表、目录/数据区，1–3 字节翻转），每组
  执行挂载、statfs、目录枚举、属性、读取与写入；2 秒看门狗防止挂死，返回值必须
  落在文档化的错误集合内。测试在 ASan/UBSan 下也通过。
- 驱动加固：目录遍历拒绝“目录尺寸大于整卷”的 inode，坏尺寸不再把遍历拖成海量
  块扫描；已有的 `rec_len`/`name_len`/`inode` 边界校验继续兜住畸形目录项。
- 测试：`test_ext2_robust` 120 例 1255 项断言；`test_ext2` 453、`test_vfs` 137、
  `test_namespace_ext2` 47、`test_namespace_fat32` 36、`test_storage` 83 保持通过。
- 仍待完成：随机写路径的掉电注入（下一里程碑）、更大规模的 fuzz 语料与
  `test_fat32` 的 Rust 依赖环境。

## 多文件系统框架 F2 稀疏与大文件里程碑（2026-12-24）

- 声明 `SF_FS_CAP_SPARSE`：空洞不分配块，读取补零；文件可跨越 4 GiB 边界，
  写入超过 2 GiB 时按需置 `s_feature_ro_compat` 的 `LARGE_FILE`（`mkext2.py`
  生成时也置位）。
- 删除与整文件清空改走指针树遍历（`node_free_data_all`/`free_data_tree`），
  只访问已分配的块；5 GiB 稀疏文件的 `truncate(…,0)` 与 `unlink` 不再按文件
  大小逐块扫描（测试整轮 0.2 s）。
- 测试：`test_ext2` 增至 453 项（5 GiB 偏移写入落三级间接块、空洞补零、
  EOF、清空后空闲计数回到基线、重新写入后由 `e2fsck -fn` 校验稀疏 inode），
  `test_vfs` 137、`test_namespace_ext2` 47、`test_namespace_fat32` 36、
  `test_storage` 83 保持通过。
- 仍待完成：部分截断仍按块索引扫描（超大稀疏文件的部分截断是 O(size/块)）、
  100 GiB/100k 文件验收。

## 多文件系统框架 F2 硬链接里程碑（2026-12-24）

- `SfFsOps` 增加 `link(existing,newpath)` 与便捷入口 `sf_fs_link`；没有该入口的
  驱动明确返回 `SF_INVALID`，不静默退化。
- ext2 支持硬链接：目录名指向同一 inode，`i_links_count` 自增并更新 ctime；
  `unlink`/rename 覆盖在计数大于 1 时只减计数、保留数据，最后一个名字消失才
  回收 inode 与块。目录、已存在目标、只读挂载分别拒绝。`caps` 增加
  `SF_FS_CAP_HARDLINK`。
- 测试：`test_ext2` 增至 420 项（同目录/跨目录链接、计数、覆盖 rename、
  目录拒绝、只读拒绝、重挂载后两个名字都可读），写后 `e2fsck -fn` 零差异；
  `test_vfs` 137、`test_namespace_ext2` 47、`test_namespace_fat32` 36 保持通过。
- 仍待完成：符号链接、原子 rename、时间戳的命名空间暴露。

## 多文件系统框架 F2 时间戳里程碑（2026-12-24）

- `SfFsDev` 增加可选墙钟回调 `now`（Unix 秒，0 表示未知）与 `sf_fs_dev_now()`；
  `sf-fs` 用 `SYS_CLOCK_GET` 接时钟服务，服务未就绪时驱动不猜时间。
- `SfFsAttr` 的 `reserved` 换成 `atime/mtime/ctime`；`ext2` 解析并回写 inode 的
  `i_atime/i_ctime/i_mtime`：创建时三者同时置位，写入与截断更新 mtime/ctime，
  `setattr` 更新 ctime，读取按 relatime（跨过一天才刷新 atime）避免读负载反复写
  inode。FAT32 没有时间戳，保持 0。
- 测试：`test_ext2` 增至 388 项（创建/写入/属性/relatime 的秒级断言），
  `debugfs stat` 确认时间已写进 inode，写后 `e2fsck -fn` 零差异；
  `test_vfs` 137、`test_namespace_ext2` 47 保持通过。
- 仍待完成：命名空间与 ABI 暴露时间戳、目录项时间、时区处理。

## 多文件系统框架 F2 一致性里程碑 1（2026-12-24）

- rename 支持 `SF_FS_RENAME_NOREPLACE`（目标已存在返回 `SF_BUSY`，不改动目标），
  `SF_FS_RENAME_EXCHANGE` 继续明确拒绝；整体仍是先建后删的非原子语义。
- 崩溃顺序：`unlink`/`rmdir`/rename 覆盖目标改为先摘目录项，再释放 inode 与块；
  截断收缩先发布更小的尺寸并清零块尾，再回收数据块与空间接块。崩溃最多留下
  fsck 可回收的孤立 inode/泄漏块，不会出现指向已释放块的目录项或 inode。
- `fsync` 保持“解析路径 + flush 设备”，元数据本身已同步落盘；新增示例断言。
- 测试：`test_ext2` 增至 377 项（NOREPLACE/EXCHANGE、fsync、删除与截断顺序），
  写后镜像仍通过 `e2fsck -fn`；`test_namespace_ext2` 47、`test_namespace_fat32` 36、
  `test_namespace_mutations` 331、`test_vfs` 137、`test_storage` 83 保持通过。
- 仍待完成：真正的原子 rename（需要日志或两阶段提交）、时间戳、`/persist` 迁移
  与 100 GiB/100k 文件验收。

## 多文件系统框架 F2 元数据传播里程碑（2026-12-24）

- `SfNsDirBackend` 增加 `assign` 钩子，`sf_ns_assign` 对卷节点先落盘再改命名空间
  节点表；`namespace_runtime` 的 `volume_assign` 把 chmod/chown 转成
  `sf_fs_setattr`，只读挂载返回 `SF_READ_ONLY`，无 `SF_FS_CAP_POSIX_MODE` 的
  FAT32 保持"仅改 sidecar"语义。
- ext2 `setattr` 改为按给定值覆盖 mode/uid/gid（类型位仍由 inode 决定），
  chmod 0000 与 chown 到 0 都能真实生效；创建路径继续传播初始 mode/uid。
- 测试：`test_namespace_ext2` 增至 47 项（新增 chmod/chown 落盘与只读拒绝），
  `test_ext2` 370 项（属性覆盖语义）；`test_namespace_mutations` 331、
  `test_namespace_fat32` 36、`test_vfs` 137、`test_storage` 83 保持通过。
- 仍待完成：原子 rename 与事务提交、时间戳、`/persist` 迁移与 100 GiB/100k
  文件验收。

## 多文件系统框架 F2 命名空间里程碑（2026-12-23）

- 新增宿主 `test_namespace_ext2`（43 项）：ext2 卷经由 `namespace_runtime` 完成
  目录/文件创建、写入与读回、rename、非空目录删除拒绝、目录移进自身子树拒绝、
  跨目录移动、只读挂载拒绝、重挂载可见性，全部走生产代码；命名空间驱动的写入
  同样通过 `e2fsck -fn` 校验。
- `services/namespace_runtime.c` 的 `volume_create` 在驱动声明
  `SF_FS_CAP_POSIX_MODE` 时把创建 mode/uid 写入 inode（失败则回滚创建）；
  FAT32 没有该能力，行为不变。
- 回归：`test_namespace_fat32` 36、`test_ext2` 368、`test_vfs` 137、
  `test_storage` 83 保持通过；`tests/manifest.json` 登记新用例。
- 仍待完成：`sf_ns_assign`（chmod/chown）向卷传播、原子 rename 与事务提交、
  时间戳、`/persist` 迁移与 100 GiB/100k 文件验收。

## 多文件系统框架 F2 可写里程碑（2026-12-23）

- 写入：`services/ext2.c` 从只读扩展到可写子集——`create/unlink/rmdir/rename`
  （先建后删，非原子）、`write/truncate`、`setattr(mode,uid,gid)`；`caps` 去掉
  `SF_FS_CAP_READ_ONLY`，只读挂载（`SF_FS_MNT_READ_ONLY` 或无写回调）下所有写入口
  仍返回 `SF_READ_ONLY`。
- 分配器：块位图与 inode 位图直接分配/释放，空闲块与 inode 计数同步写回块组
  描述符与超级块；目录项支持复用删除槽、拆分 `rec_len` 与追加新目录块；截断会
  清零块尾、清空指针并回收变空的间接块，删除回收数据块与整棵指针树；新分配块
  先清零，避免空洞泄露旧数据。
- 一致性：所有修改直接落盘，没有日志；host `test_ext2` 增加写后 `e2fsck -fn`
  校验（无 e2fsprogs 时跳过），并用 `mke2fs 1.47` 生成的 16 MiB ext2 人工验证
  创建/写入/目录移动/删除后 fsck 零差异。
- 测试：`test_ext2` 从 228 项增至 368 项（写入/覆盖/空洞/跨块、截断增长与收缩、
  目录创建删除、rename 覆盖与跨父目录移动目录、POSIX 属性、只读挂载拒绝、重启
  持久化与空闲计数）；`test_vfs` 137、`test_gpt` 67、`test_namespace_fat32` 36、
  `test_storage` 83、`test_block_write` 43 保持通过。
- 仍待完成：原子 rename、事务提交与 fsync 语义、时间戳、`test_namespace_ext2`、
  `/persist` 迁移与 100 GiB/100k 文件验收。

## 多文件系统框架 F2 只读里程碑（2026-12-23）

- 驱动：新增 `include/ext2.h`/`services/ext2.c`，实现 ext2 rev0/rev1 只读子集
  （1/2/4 KiB 块、128/256 字节 inode、单/多块组、直接与一/二/三级间接块、64 位
  偏移与大小）。`probe/mount/statfs/getattr/stat/readdir/read/fsync` 已实现，
  写、截断、创建、删除、rename、setattr 一律返回 `SF_READ_ONLY`；`caps` 声明
  `POSIX_MODE|READ_ONLY`，`state_size=52`。
- 特性门禁：拒接 journal（compat）、RECOVER/extents/64bit/meta_bg（incompat）与
  未 clean 的卷，统一返回 `SF_BAD_FORMAT`；目录遍历要求 `FILETYPE` 并校验
  `rec_len`/`name_len` 边界，损坏镜像不会被当成可读。
- 注册与构建：`services/fs_driver.c` 内置表加入 ext2，`sf_fs_mount(name=0)` 可按
  probe 自动选择；`tools/build.py` 的 `sf-fs`/`sf-persist` 源列表补充
  `services/ext2.c`，`tests/manifest.json` 同步 7 个宿主用例与新用例。
- 镜像工具：新增 `tools/package/mkext2.py`（`--out`、`--size-mib`、可重复
  `--file <路径>=<源文件>` 与 `--dir <路径>`），生成 4 KiB 块、256 字节 inode、
  单块组的镜像，位图与块组计数自洽。
- 测试：新增宿主 `test_ext2`（228 项：自动探测/按名挂载、statfs、目录与空目录、
  inode 权限与 links、小文件/300 KiB 一级间接/5 MiB 二级间接读取、跨块拼接、
  EOF、坏 magic 与特性拒绝、全部写入口只读拒绝）；`test_vfs` 137、`test_gpt` 67、
  `test_namespace_fat32` 36、`test_storage` 83、`test_block_write` 43 保持通过。
  生成的镜像通过 `e2fsck -fn`（0 差异）；另用 `mke2fs 1.47` 生成的 16 MiB ext2
  （`dir_index/large_file/ext_attr`）人工验证挂载、目录枚举与 200 KiB 文件读取一致。
- 仍待完成：可写 ext2（位图/inode 分配、原子 rename、fsync）、时间戳与
  `/persist` 迁移、100 GiB/100k 文件验收、`test_namespace_ext2`。

## 多文件系统框架 F1 写路径（2026-12-23）

- 协议：新增 `OP_BLOCK_WRITE_RUN=58`（块驱动）与 `OP_FS_BLOCK_WRITE_RUN=128`
  （sf-fs → 块代理），与读运行对称；单条消息搬运的 `length` 必须是 512 的倍数且
  ≤ `SF_BLOCK_RUN_BYTES=4096`。`include/virtio.h` 增加 `sf_block_write_run`
  （容量 + 写区间双重检查）与 `SfWriteCombine` 写合并结构；`services/block_rpc.h`
  把运行写纳入客户端回复校验。
- 驱动与代理：virtio-blk 新增 `write_run`（单描述符链写入整个运行，写后作废旧半块
  状态）；`sf-init` 的块代理新增 `run_write`，驱动不支持时退回逐扇区半块写，
  使 AHCI/NVMe 保持旧语义；`sf_storage_sector_write` 由两次半块 IPC 改为一次运行写。
- `sf-fs` 写路径：`sector_write` 进入 4 KiB 写合并缓冲，满 8 个扇区或出现不连续
  扇区时一次提交；读、flush、挂载与卸载前先刷新缓冲，提交失败保留缓冲供重试。
- 测试：新增宿主 `test_block_write`（43 项：区间边界、连续聚合、跳变提交、满块、
  失败重试）；`test_block_reply` 扩展运行写契约与回退路径，persist 1992 项、
  storage 4144 项通过。`test_gpt` 67、`test_vfs` 137、`test_namespace_fat32` 36、
  `test_storage` 83 保持通过。
- 仍待完成：1 MiB 级共享缓冲/DMA 环形队列、AHCI/NVMe 原生运行写、每卷缓存与
  并发锁、命名空间 4096 路径与动态节点表、`/persist` 的 GPT 分区切换。

## 多文件系统框架 F1（2026-12-19）

- 分区层：新增 `include/gpt.h`/`services/gpt.c`。只读解析 PMBR、GPT 头与条目数组，
  校验两级 CRC；无 0xEE 保护分区返回 `SF_NOT_FOUND`（legacy 回退），头/条目损坏、
  分区重叠或越界返回 `SF_BAD_FORMAT`，条目数超过 `SF_GPT_ENTRY_MAX=16` 返回
  `SF_NO_SPACE`；设备无写回调时每个分区带 `SF_PART_FLAG_READ_ONLY`。
- 块设备视图：FAT32 的 BPB 解析（原先绕过视图直接读 LBA 0）与全部扇区读写改为经
  `sf_fs_dev_read/write/flush`，`SfFsDev.base` 统一承担分区偏移；`sf_fs_dev_partition`
  建立 `[base,base+sectors)` 的卷视图，跨分区访问返回 `SF_INVALID`。
- 镜像工具：新增 `tools/package/mkdisk.py`，生成 PMBR + 主/备 GPT + 多个 FAT32 分区，
  分区内容复用 `mkfat.build_volume`；支持 `--out`、`--layout fat32:<size>,...` 与
  可重复的 `--file <分区>:<路径>=<本地文件>`。
- 挂载：`sf-fs` 的 `OP_FS_MOUNT` 先解析 GPT，命中第一个 FAT32 分区时按
  `base+length` 建立 `/disk`；无分区表的 legacy 镜像保持固定偏移。`/persist` 仍由
  `sf-persist` 使用固定偏移，切换到 GPT 分区随 F2 数据卷迁移。
- 测试：新增宿主 `test_gpt`（67 项）：CRC/GUID 标准向量、正常 GPT、无 GPT、坏 PMBR
  签名、坏头 CRC、分区重叠/越界、条目超限、只读标志、两个分区的独立格式化与
  越界访问拒绝，以及 `mkdisk.py` 生成镜像的解析与挂载。`test_vfs` 137 项、
  `test_fat32` 132 项、`test_namespace_fat32` 36 项保持通过。
- 仍待完成：1 MiB 级共享缓冲/DMA 环形队列、每卷缓存与并发锁、命名空间
  4096 路径与动态节点表、`/persist` 的 GPT 分区切换（写运行已在 F1 写路径补齐）。

## 多文件系统框架 F0（2026-12-19）

- VFS v2：`include/fs_driver.h` 改为带能力与可变状态的驱动类。上限为路径 4096 B、
  名称 255 B、64 个驱动、8 个挂载点、64 位偏移/目录游标；`SfFsOps` 增加 `caps`、
  `state_size`、`unmount`、`statfs`、`getattr`、`setattr`、`fsync`，`rename` 带
  `NOREPLACE/EXCHANGE` 标志，`readdir` 游标为 `uint64_t`。
- `SfFsVolume.state` 的 4 KiB 内联数组改为 `state + state_bytes + pool`：挂载器从
  调用方 `SfFsPool` 按 `state_size` 分配，卸载时归还。新增 `sf_fs_pool_init/alloc/
  free`（块头内联、地址有序、相邻合并），服务不依赖通用堆。
- 注册表上限 4→64；`services/fat32.c` 的 `state_size=36`，`caps=0`，新增 `statfs`
  （扫描 FAT 统计空闲簇）、`getattr`（64 位大小/类型）、`setattr`→`SF_READ_ONLY`、
  `fsync`=flush，LFN 上限提到 255 个码元。
- 新增 `include/fs_mount.h` + `services/fs_mount.c` 挂载表骨架：最长前缀路由、
  挂载点内相对路径、跨挂载 rename 返回 `SF_EXDEV`，`sf_fs.h` 追加 `SF_EXDEV=-22`。
- 命名空间：`SF_NS_PATH_MAX=256`、节点/卷节点上限 128→256；`SfMountEntry`、
  `SfNode.path`、控制协议、客户端与 `namespace_runtime` 的槽表同步扩宽；发布改为
  “entries 即 BFS 队列”，去掉 96 B 路径与 128 节点硬编码。
- 修复 FAT 目录项句柄跨簇错误：目录游标新增 `base` 记录簇首绝对槽号，`dir_find`
  返回绝对序号，255 字节长名（20 个 LFN 项跨越簇边界）不再写到错误槽位。
- 新增宿主 `test_vfs`（137 项）：池分配/合并/错误路径、注册表 64 与重复注册、
  经池挂载、4095 B 路径接受/4096 B 拒绝、255 B 组件、64 位幅度、statfs/getattr、
  双挂载最长前缀、跨挂载 `EXDEV`、卸载归还池内存；`test_fat32` 扩到 132 项。
- 宿主全量回归中，除既有环境缺口（缺 `x86_64-unknown-none` Rust target 与
  `build/*.sfk` 夹具，无法构建 `build/sf-fs.elf`）与两处与本次改动无关的既有失败
  （`test_persist_stage`、`test_storage_reply_owner`）外全部通过。`sf-fs` 常驻页会
  因命名空间节点 128→256 增长，`tests/footprint-baseline.json` 需在能完整构建的环境
  用 `python3 tools/footprint.py --write-baseline` 重新生成后审阅。
- 仍待完成：命名空间路径扩到 4096（需动态节点表与协议分块）、持久化 6 个固定文件
  迁移、F1 GPT/分区与 1 MiB 块 I/O。

## FAT32 迁移（2026-12-16）

- 删除 `readfs`、`sfrw`、`sfrw2`、`txn` 与全部 SFRFS/SFRWFS/SFTXN 代码、测试、镜像工具与规范。
- 新增 `include/fs_driver.h` 通用驱动接口与 `services/fs_driver.c` 注册表；`services/fat32.c` 为第一个驱动，支持嵌套目录、8.3 与 ASCII LFN、跨簇读写、截断、重命名与删除。
- 新增 `services/fat_store.c`：在任意卷上维护 5 × 16 KiB 固定文件与 `SFSTOR01` 版本清单，取代双银行事务卷。
- `fs_main`、`namespace_runtime`、`persistence` 只依赖通用卷接口；整盘改为 `/disk`、`/persist` 两个 64 MiB FAT32 卷。
- `tools/package/mkfat.py` 与内核驱动共用几何算法；`mkreadfs.py`/`mkpersist.py` 保留兼容入口。
- 宿主 `test_fat32`（117 项）与 `test_namespace_fat32`（36 项）通过；Zig/QEMU 未在本机运行。

## D0.6 客户端 surface 与 DOOM 验收

- `sf-doom` 通过 `guit /disk/games doom.sfk -timedemo demo1 -nosound` 连续播放
  DEMO1 三次：5026 gametics / 约 3130 realtics（约 56 fps），呈现约 5060 帧，首帧约
  1.1–1.4 s；每次退出后 `GUIT: stopped`、`capacity` 与串口 shell 均恢复。首次运行
  带入约 92 页一次性 WAD/文件缓存，之后每次退出相对上一次基线差 0 页，满足 ≤16 页门禁。
- `-warp 1 1` 交互路径经 QMP 注入方向键：输入到下一帧 p95 约 10–70 ms（随宿主
  调度波动），截图含约 76–142 种颜色且按键后画面变化；Root 轮询页计数得到峰值
  2371 页（9.3 MiB），低于 14 MiB 预算。WAD 累计吞吐约 0.06 MiB/s（1868 KiB /
  32.75 s），未达 1.5 MiB/s 初始预算：瓶颈是 `SF_MSG_BYTES=4096` 的逐块 `OP_PREAD`，
  需要后续批量/SHM 预读 RPC。
- 修复 `apps/doom/mini_libc.c` 的分配器：大请求（DOOM 6 MiB zone）此前仍从固定
  1 MiB 块切分，越过映射边界写 `AllocHeader` 触发页错误；现在按请求大小映射块。
- 修复内核串口发送：原 10k 次 THRE 轮询不足以覆盖 16550 FIFO 在 115200 baud 下的
  排空窗口，一次瞬态忙会把串口永久关闭并截断 `DOOM: timed` 行；预算提高到 100k。
- 修复 wm 合成性能与生命周期：客户端画面限制为最多 2×（DOOM 为 640×400）并居中，
  最近邻缩放改为 16.16 步进；present 日志前 64 帧逐帧、之后每 256 帧一次，避免串口
  拖慢演示。应用 `exit()` 前等待 wm 250 ms 读完最后一帧，消除像素 SHM 随 owner
  退出回收导致的 wm 页错误。
- `qemu_doom_test.py` 进入 manifest `devices` 组：逐次解析 timedemo、present 总数、
  首帧耗时与页池差值；失败语义登记 `qemu_doom_test`。补齐 D0.5 遗留的
  `OP_BLOCK_READ_RUN` 语义条目，并把宿主 namespace mock 升级为 512 字节对齐的
  多扇区批量读取。
- `tools/limits.py --graphics` 增加 DOOM 首帧、呈现帧率/帧数、峰值内存、WAD 吞吐、
  输入 p95、页泄漏与预热页指标。
- D0 结论：自动/交互路径、帧率、峰值内存、输入 p95 与页泄漏均达标；WAD 累计吞吐
  0.06 MiB/s 未达 1.5 MiB/s 初始预算。建议 D0 保持临时轨道，先在 U2 增加 SHM/批量
  文件预读 RPC，再重新冻结吞吐门槛；不将当前数字转正为 v1.0 验收。

## S1 工作负载骨架与 flake 账本（R1/R8）

- 新增两个 `.sfk` 工作负载应用。`sf-edit.sfk` 在受委派的可写目录内创建、覆盖或追加
  文本（`sf-edit.sfk [--append] <名称> <文本>`），成功后输出 `EDIT: saved bytes=N`；
  `sf-files.sfk` 无参数运行，枚举委派目录并输出 `FILES: <名称> type=<t> size=<n>` 与
  总数。编辑器由 `runw` 授予读写目录并声明 `namespace.read|write`，文件管理器只声明
  `namespace.read`、以 `runat` 只读委派运行。
- 命名空间新增可写目录委派：shell `runw <可写目录> <应用> [参数]` 要求清单同时声明
  `namespace.read` 与 `namespace.write`，把 `OPEN_READ|OPEN_WRITE|OPEN_DIRECTORY`
  目录句柄交给新进程；普通 `run`/`runat` 仍只读。`sf_launch_admit` 的目录参数改为
  openmode 位掩码（1 读、2 写、3 读写），写位单独要求 `namespace.write`。
- 文件 RPC 追加 `OP_CREATE`（16）：父句柄必须带 `OPEN_WRITE`，扁平的相对文件名不得
  包含 `/`、`.`/`..`、嵌入 NUL，模式限 0000–0777 的非零位；成功后返回按目录委派位
  打开的新句柄。命名空间线协议追加 `OP_NS_CREATEAT=230`，控制层、客户端与服务端
  代理同步，服务分发门禁与落盘/排空白名单一并纳入。
- `tests/qemu/qemu_workload_test.py` 进入 qemu `system` 组并纳入聚合报告：登录 →
  串口终端入口 → `runw /disk sf-edit.sfk` 保存与追加 → `runat /disk sf-files.sfk`
  列表 → `run hello.sfk` → `tcp 10.0.2.2 56003 workload` 取得 `ACK:workload` →
  退出，并比对卷内容变化。宿主新增 createat / OP_CREATE / 委派位掩码断言。
- 已知缺口：应用还不能读取控制台输入；surface 与串口输入环已由 D0 补上，终端
  模拟器仍以串口 shell 作为会话入口，待 U2 图形与输入可用后替换为 `.sfk` 终端应用。
- R8 收尾：`tools/flake.py` 增加 flake 历史账本 `build/flake-history.jsonl`，每次聚合
  运行记录日期、用例数、隔离项、flake 率与到期状态；`--history 30` 输出窗口内的运行
  次数、缺失日期、峰值/均值/最新 flake 率与隔离项，Linux CI 上传该账本，满足“连续
  30 天的 flake 率与隔离项可查”。

## 平台时间与电源（R5）

- 新增 ring 3 `sf-time.sfmod`：持有 `platform.rtc` 授权后直接经 `SYS_PORT_IO` 读取 CMOS
  索引/数据端口，自行等待 UIP、双读比对并解释 BCD、12/24 小时、世纪寄存器、闰年与时区，
  周期性用 `SYS_CLOCK_ANCHOR` 锚定内核墙钟。内核只做端口准入：数据端口只读，索引端口仅
  允许时间字段与 FADT 报告的世纪寄存器，且强制屏蔽 NMI。
- `SYS_PLATFORM_INFO`（16 B）向 PID1 或持有 `platform.rtc` 的模块返回固件报告的世纪寄存器
  与 ACPI 复位能力；授权随任务槽位回收。UEFI `GetTime` 在 `ExitBootServices` 前写入
  `SfBootInfo.boot_epoch_seconds`；无效时保持无基线并让 realtime 明确返回
  `SF_NOT_FOUND`，不回退到构建时间。`SYS_CLOCK_GET` 区分 monotonic、boottime、realtime，
  realtime 优先 RTC 锚点，其次 UEFI 基线并标记降级。
- 内核解析 FADT 的 PM1a 控制块、复位寄存器与 RTC 世纪寄存器；`SYS_REBOOT` 按 ACPI reset
  →0xCF9→i8042 0xFE→三重故障回退，仅 PID1 可调用。Shell 增加 `date`、`uptime`、`reboot`。
- 宿主 `test_time` 覆盖闰年、闰日、时区偏移、BCD/12 小时/世纪 RTC 与非法日期，并用模拟
  CMOS 覆盖 UIP 等待、双读稳定与错误传播；`test_platform_syscall` 覆盖时钟域校验、平台
  事实与 CMOS 端口准入、时区边界和 PID1 门禁。`qemu_platform_test` 用两个不同 RTC 基准
  启动验证跨重启墙钟来自固件/RTC 而非构建时间，并验证 realtime 来源为 RTC、uptime 单调、
  reboot 实际复位。失败语义表新增 `platform-time-power` 组，并更新容量基线。

## 容量预算化（U1）

- 全局线程槽验证沿用容量 QEMU 启动。32 个探针进程合计创建 986 个工作线程，
  连同各自主线程共占用 1018 个可用槽位。新的线程和进程创建都返回
  `SF_NO_SPACE`。两轮结束后页框占用均回到基线 2914 页，Root 能力计数恢复，
  echo IPC 继续可用。结果写入 `build/thread-capacity-results.json`。探针随启动自检构建启用。
- 页框规划先验证 EFI 内存描述符的页对齐、长度和互斥区间。相邻的描述符可以按任意顺序出现。
  26 项宿主检查覆盖重叠、零页、最高可表示页和地址越界。真实 QEMU 启动后，两轮线程压测
  的页框占用都回到基线。
- EFI 交接对象按正确的 `AllocateMaxAddress` 类型分配，并检查返回范围位于 1 GiB 以下。
  1536 MiB QEMU 通过完整启动和 echo IPC，当前低地址页池发现 247337 个页框（966 MiB）。

把固定小上限改为按启动期资源发现的预算，并保留失败关闭与回收：

- 槽位与预算：[include/sf.h](../../include/sf.h) 将 `SF_MAX_TASKS` 提到 256、
  `SF_MAX_THREADS` 提到 1024，新增 `SF_ENDPOINT_SLOTS=64` 与
  `SF_CAPACITY_VERSION`；新增只读系统调用 `SYS_CAPACITY_INFO=46` 与
  `SfCapacityInfo`（slots/budget/页框 total/free/used/usable_bytes），
  ABI 快照同步到 731 项。
- 动态页框池：[kernel/memory.c](../../kernel/memory.c) 移除静态
  `pool[4096][4096]`，改为启动期按 EFI 内存图发现页框：接受
  Conventional(7) 与 BootServicesCode/Data(3/4)，裁剪到 `[1 MiB,1 GiB)` 并
  避开 `[0,kernel_end)`，用位图 + owner 表管理；进程预算按 `frames/128`
  夹在 8..256。`memory_init` 在 `validate_boot_info` 之后运行并打印 `[CAP]`。
- 内核接线：[kernel/core.c](../../kernel/core.c) 的进程上限改用
  `capacity_task_budget()`；`schedule()` 的 1024 槽就绪表与 `kill_process`
  的回收列表改为静态数组，避免压在内核栈上；新增 `SYS_CAPACITY_INFO` 分支。
- 服务面：[services/init.c](../../services/init.c) 新增 `capacity` 查询与
  `capacity-stress [count]` 压测；压测子进程改为在 futex 上无限期阻塞（而非
  `jmp $` 自旋），否则 init 只能分到 1/N CPU，铺满槽退化为 O(N²)。
  同文件 `native_capacity_test` 也改用该阻塞映像。
- 验证：新增 [tests/host/test_capacity.c](../../tests/host/test_capacity.c)
  （合成内存图、裁剪、保留区、可回收类型、预算与页配额）与
  [tests/qemu/qemu_capacity_test.py](../../tests/qemu/qemu_capacity_test.py)。
  QEMU 256 MiB 实测页框 49442（193 MiB）、`capacity` 快照 tasks=256/256、
  threads=1024、endpoints=64；压测在 250 进程后返回 `SF_NO_SPACE`，回收后
  占用回到基线 547 页（E2）。`tools/limits.py` 增加 `[CAP]` 与 `capacity`
  解析及对应基线行。
- 已知边界：内核仅身份映射 0–1 GiB、用户窗口 1–2 GiB，因此≥4 GiB RAM 覆盖
  与 x2APIC/CPU 亲和评估仍属 U1 剩余项。

## 上限度量基线（U0）

把路线图 U0 的首要缺口“无统一基准脚本”落地为可重复测量：

- 新增 [tools/limits.py](../../tools/limits.py) 与 `make limits`：先编译并运行
  [limits_probe.c](../../tests/host/limits_probe.c) 从源码常量生成声明上限，
  再运行 [bench_ipc.c](../../tests/host/bench_ipc.c)（宿主内核 IPC 往返）与
  [bench_sfrw.c](../../tests/host/bench_sfrw.c)（32 MiB 内存设备上的 SFRWFS1
  顺序写/读与元数据操作），最后按需启动 QEMU 记录启动标记墙钟时间；结果写入
  `build/limits-baseline.json`，串口输出写入 `build/qemu-baseline.log`。
- 本机实测（2026-11-28）：IPC 往返 392.0 ns（4096 B 正文，E1）；SFRWFS1 顺序写
  72.2 MiB/s（54 µs/块）、写后 fsync 0.2 ms、顺序读 6198 MiB/s、
  create/rename 4352/4608 ops/s、fsck 0.5 ms（E1）；目录基准
  mkdir/dir-rename/rmdir 3637/4143/4208 ops/s、readdir 899 项 1.70 M entry/s；
  QEMU 256 MiB/q35/2 核 TCG 下产品构建加电到系统就绪 5.49 s，shell
  `SELFTEST OK` 5.55 s（E2）。
- 启动收敛：启动自检（生命周期、对象、运行时、存储驱动恢复、磁盘包、Linux 兼容）
  改为测试构建专属，`services/init.c` 用 `SF_BOOT_SELFTEST` 编译期开关控制；
  `tools/test.py` 以 `SPIRITFOX_BOOT_SELFTEST=1` 构建测试镜像，产品 `make build`
  默认关闭。splash 固定等待从 200 tick 降到 10 tick。17.49 s→5.49 s。
- 存储吞吐：`sf_rw_write` 改为 128 块有界写回窗口，数据块直接落最终位置、
  元数据在日志暂存区累积；达到窗口/日志槽压力、`sf_rw_fsync`、卷停止或任何
  元数据操作时原子提交。4 KiB 顺序写 18.7→71.9 MiB/s；崩溃最多丢失最近
  128 块未提交写入，仍只会看到旧状态或新状态。`test_sfrw` 在需要检查原始
  inode 的地方补 `sf_rw_fsync`，`make_file` 结束时提交。
- guest 内延迟：shell 新增 `bench` 命令，用 echo 服务做 SEND+RECV 往返；
  `tools/limits.py` 在 `SELFTEST OK` 后自动执行并记录 `IPC ROUNDTRIP`。
  QEMU 256 MiB/q35/2 核 TCG 下 373.3 µs/round（含系统调用、调度与跨 vCPU
  唤醒，E2），与宿主 E1 数字不可直接比较。
- 回归：`python3 tools/test.py --host-only` 全通过；`tests/qemu/qemu_test.py`
  与 `tests/qemu/qemu_sfrwfs_test.py` 通过（后者覆盖 SFRWFS1 写入后重启持久化）。
  完整 QEMU 场景矩阵未跑完（人工中止以节省时间），托管门禁需补跑。

## 网络吞吐与图形帧率基准（U0）

补齐 U0 退出条件中最后两项可重复测量。两者都只新增操作码与 shell 命令，
不改内核 ABI 声明，也不把协议或合成逻辑放回 Core 0：

- 网络（E2）：新增 `OP_NET_BENCH=70`，`SfNetBenchRequest`/`SfNetBenchResult`
  固定 12/24 B。驱动先完成一次有界 ARP 解析，再连续构造并发送 `count`
  个固定长度 UDP 数据报（上限 8192，载荷 4–240 B），只统计交付给 virtio
  发送队列的帧，不等待对端回复。shell 新增
  `netbench <ip> <port> [count=2000] [bytes=200]`，结果行输出
  `datagrams/payload_bytes/ticks/tx/kib_per_s`。`net_call` 仅对该操作码
  放宽到 30 s 完成窗口，普通请求仍为 2 s。
- 网络接收（E2）：新增 `OP_NET_RXBENCH=71` 与 `SfNetRxBenchRequest/Result`
  （12/24 B）。驱动在给定 tick 预算内从指定的 host 源端口接收 UDP 数据报，
  按 `local_port` 过滤并统计 `datagrams/payload_bytes/rx_frames`，不回复 ACK。
  `wait_udp` 拆出带本地端口的 `wait_udp_on`，DHCP/一次性 UDP 行为不变。
  shell 新增 `netrxbench <local_port> <host_port> [count=1000] [ticks=500]`；
  测试脚本通过 `hostfwd=udp:127.0.0.1:56011-:56012` 建立宿主→guest 通道。
- 图形（E2）：新增 `OP_WM_BENCH=115`，仅接受 PID1。sf-wm 在请求给定的
  10 ms 滴答预算（10–1000，`gfxbench` 固定 200）内连续调用整屏 `draw()`，
  统计帧数、窗口与最终 checksum，单次写出 `WM BENCH frames=... ticks=...
  fps=... checksum=...`；`m.offset=1` 时基准结束即退出，便于无显示测试回收。
  shell `gfxbench` 启动一次合成器与示例客户端，等待其自行退出后清理。
- 测量脚本：宿主 `tests/host/bench_net.c` 度量纯内存 UDP/TCP/ARP/DHCP/ICMP
  构造、UDP/TCP 解析、IPv4 文本解析与 UDP 校验和（E1）；
  `tests/qemu/qemu_net_bench.py` 用宿主 UDP sink 经 slirp 的 10.0.2.2 回环
  统计到达字节与墙钟窗口，再用 hostfwd 反向发送并统计 guest 接收；
  `tests/qemu/qemu_gfx_bench.py`
  以 `-vga std -display none` 启动并解析合成器结果。两者都注册进
  `tools/test.py` 的 QEMU 矩阵，`tools/limits.py` 另行启动并汇总指标。
- 本机实测（2026-11-29，256 MiB / q35 / 2 核 TCG）：2000×200 B UDP
  到达 2000/2000、0 丢失，5671 datagram/s、1.1 MiB/s（宿主到达口径）；
  反向接收 2000/2000、0 丢失、315 KiB/s；sf-wm 200 tick 内 331 帧，165.5 fps。
  宿主 E1：UDP 构造 1.52 M frames/s（291 MiB/s 载荷）、解析 1.54 M
  frames/s、TCP 构造/解析 1.51 M frames/s、ICMP 1.79 M frames/s、
  ARP 1.93 M frames/s、DHCP 1.43 M frames/s、IPv4 1.74 M ops/s、
  UDP 校验和 1045.0 MiB/s。
- 回归：`python3 tools/test.py --host-only` 全通过；`qemu_net_bench.py`、
  `qemu_gfx_bench.py`、`qemu_net_test.py`、`qemu_gui_test.py` 均通过；
  完整 QEMU 矩阵未跑完。

## SFRWFS1 接入 sf-fs（Phase 1）

将格式核心接入 `sf-fs` 服务进程，专用可写盘以 `/disk` 挂载并支持已有文件读写：

- 新增 IPC `OP_FS_BLOCK_WRITE/FLUSH/FORMAT`（117/118/119）与
  `SF_FS_FORMAT_SFRWFS1=3`；ABI 快照不含这些操作码，参考 JSON 未变。
- `services/fs_rw.h`（已删除）提供 4096 B↔512 B 适配；sf-fs 常驻只保存 `Sfrw`
  卷状态，只读镜像的整文件校验缓冲按最大文件临时 `sf_mmap`/`sf_munmap`，进程载入
  从约 1.2 MiB 降到约 292 KiB。
- `OP_FS_MOUNT` 探测 `SFRWFS1\0` 后挂载并以 `handle` 传递可写标志、回复 `mode=3`；
  `OP_FS_STOP` 先 `fsync` 再解除发布。`mkfs /disk` 经 `OP_FS_FORMAT` 格式化空白盘
  并写入 `/etc/readme.txt` 种子。
- namespace 以 `0x80000000|inode`（排除 `UINT32_MAX`）路由 SFRWFS1 节点，BFS 发布
  `/disk` 树；Phase 1 目录只读、文件按可写标志发布（Phase 2 已放开，见下）。根前台
  未声明写后端，挂载可写卷时由运行时安装自身读/写/截断后端。
- storage broker 增加写/刷盘转发并校验 `fs_pid`、`write_grant`、对齐与半块边界；
  SFRWFS1 盘跳过 `SFTXN1` 校验、写范围为整盘。`init` 在 SFRWFS1 时跳过 persist
  attach 与依赖库的兼容测试。
- 挂载扫描改为每个 inode 表块只读一次（每块 32 个 inode），在 QEMU/TCG 下把 1024
  次块读降为 32 次。
- 新增宿主 `test_fs_rw`（适配器、格式化/挂载/读写/截断、只读设备与写失败不变）与
  `qemu_sfrwfs_test.py`（mkfs → 写 → 卸载 → 重启读回，断言镜像哈希变化）。宿主
  全量回归与 ABI 快照通过，sf-fs 载入 299,008 B / 1,280 KiB 预算内，QEMU 用例
  `SFRWFS PASS`。原始设计文档已随格式删除，现行接口见 [STORAGE](../architecture/STORAGE.md)。

## SFRWFS1 目录操作接入（Phase 2）

把格式核心已有的 `sf_rw_mkdir/rmdir/rename` 接到 namespace 树与 shell，使 `/disk`
上的目录创建、删除、改名和目录内建文件全部落盘：

- namespace 核心新增 `SfNsDirBackend` 钩子；`sf_ns_create_owned` 对可写卷节点先预留
  槽位，再经 `sf_rw_mkdir/sf_rw_create` 取回 inode；`remove_node_as` 在句柄、类型与
  非空检查后调用 `sf_rw_rmdir/sf_rw_unlink`；新增 `sf_ns_rename_as`，拒绝移入自身
  子树，先 `sf_rw_rename` 再搬移节点与后代路径。只读挂载由后端返回
  `SF_READ_ONLY`，不会产生仅内存的改名。
- `sf_nsv_publish_rw` 的根与目录同样带 `0x80000000|inode` 且
  `readonly=writable?0:1`；`sf_nsv_detach_rw` 先 `sf_ns_unmount(1)`，同一启动内可
  重新 `mount /disk`。
- 追加 namespace 协议 `OP_NS_RENAME=229`（owner/uid/gid + 两条绝对路径），
  `fs_main.c` 的路由与 `storage.c` 的持久化闸门同步纳入，ABI 快照 683 项。
- shell 新增 `mv <from> <to>`；`mkdir/rmdir` 在 `/disk` 直接生效。
- 新增宿主 [test_namespace_rw.c](../../tests/host/test_namespace_rw.c)（40 项断言，
  真实格式化卷 + 客户端/runtime 全链路）并扩展
  [qemu_sfrwfs_test.py](../../tests/qemu/qemu_sfrwfs_test.py)：建目录 → 建文件 →
  改名 → 非空删除与移入子树失败 → 跨四次启动读回/清理。`python3 tools/build.py`、
  宿主全量、ABI 快照与 `SFRWFS PASS` 均通过。
- `bench_sfrw.c` 增加目录基准：128 个目录 × 4 个文件，覆盖 mkdir、跨目录 readdir、
  目录改名与 rmdir；`tools/limits.py` 摘要表新增四行，实测
  mkdir 3637 ops/s、readdir 1.70 M entry/s、目录改名 4143 ops/s、rmdir 4208 ops/s。

## SFRWFS1 v1.1 加固与能力补齐

在不改变 SFRWFS1 磁盘布局与既有 API 语义的前提下，修复通读代码发现的缺陷并补齐
最小可用元数据操作；仍未接入 `sf-fs`/`namespace`，未新增 IPC 操作码或 ABI 常量：

- fsck 目录块指针越界（含指向 inode 表/位图等元数据区）只计入 `bad_entries` 并跳过，
  绝不读写元数据块；直接块用新分配的数据块替换并写回，保持卷可挂载。
- fsck 将 inode `size` 之外的 direct/间接指针清零且不计引用，避免不可达块被永久占用。
- 提交目标集溢出（`journal_count+4>16`）改为失败关闭：置未挂载并返回
  `SF_COMMIT_UNCERTAIN`，重挂载得到旧状态，不再以未提交内存状态继续。
- 新增 `sf_rw_link`/`sf_rw_chmod`/`sf_rw_chown`；`unlink` 与 `rename` 替换目标时按
  链接计数仅在最后一个链接释放数据块与 inode。
- 宿主 [test_sfrw.c](../../tests/host/test_sfrw.c) 新增硬链接、chmod/chown、两类 fsck
  负例，并在确定性边界之外加入固定种子 256×2 随机掉电采样。

`test_sfrw`：15809 项检查（v1 为 9335），`-Wall -Wextra -Werror` 零告警，仍仅依赖
`sf.h`/`package.h` 声明、不引入 `<string.h>`。`python3 tools/test.py --host-only`
全量宿主回归通过（exit 0，QEMU 字段按 host-only 保持未运行）。仍未接入
`sf-fs`/`namespace`、未新增 IPC/ABI，真实块设备与 QEMU 集成待续。详见
[STORAGE](../architecture/STORAGE.md)。

## 通用可写文件系统格式核心 v1（SFRWFS1）

新增自包含的可写文件系统格式核心（均已删除，见本文件顶部 FAT32 迁移说明）：
`include/sfrw.h`、`services/sfrw.c`、`tests/host/test_sfrw.c`，
并在 [tools/test.py](../../tools/test.py) 的 `test_txn_compat` 后注册
`host_test('test_sfrw', ...)`。块 4096 B，容量 128..65536 块；主/备超级块、1024
inode、2 块位图、64 块日志（头 + 16 payload）、数据区自块 100 起。写路径为 COW：
新块先写并刷盘，旧块只在元数据日志原子提交的位图中释放；提交顺序
payload→flush→已提交头→flush→应用→flush→清头→flush，任一步失败置未挂载并返回
`SF_COMMIT_UNCERTAIN`。挂载严格校验超级块/备份回退、日志重放、位图与空闲计数；
`sf_rw_fsck` 宽松加载、BFS 标记可达 inode、清理不可达 inode、重建位图/计数、修正
链接、删除坏目录项并分批提交。权限按 owner/other 位（v1 不用组位）、目录 `x`、
父目录 `w|x`、uid 0 绕过；配额支持默认限值与 8 个覆盖项、跟踪 16 个 uid。

宿主测试在 512 块内存设备上覆盖格式化负例、文件/目录/权限/配额/rename/fsck，
并以 create+write 与 rename 为样本对每个写/刷盘边界 × 3 种故障模式注入，重挂载
（必要时 fsck）后断言旧/新状态二选一、内容不混合。结果：`SFRW PASS: 9335
checks`，`-Wall -Wextra -Werror` 零告警，未引入 `<string.h>`。本轮仅格式核心库，
**未接入** `sf-fs`/`namespace` 服务，未新增 IPC 操作码或 ABI 常量；真实块设备与
QEMU 集成待续。原始设计文档已随格式删除，现行接口见 [STORAGE](../architecture/STORAGE.md)。

## 候选查询归还后的 Root 回读

PR #41 已合入 `main`（`6c3fa2b`），该合并提交的 Windows 和 Linux 检查均通过。
本轮增加诊断回读。候选查询成功归还队列后，Root 用原驱动通道读第 0 扇区，
QEMU 将回读摘要与原镜像字节核对。四个错误或丢失回复用例仍验证隔离、能力回收和
读缓冲区保持。六次启动均验证磁盘字节保持，普通 Persist 文件访问仍受围栏限制。

生产构建、全宿主（230.08 秒）及六次 QEMU 专项通过。PR #42 的 `871fb74` 随后通过
四项托管检查，原始 Windows PR 发布包的摘要、47 项清单、682 项 ABI 和 14 项离线检查
均通过。

11 月 30 日，将作者主线 `f5c03fd` 合入草稿分支，并保留其 683 项 ABI。主线 Windows
构建日志显示 musl 链接的命令行超限。链接改用响应文件，同时统一架构替换规则的路径
分隔符，避免在 Windows 重复选择通用源码。Fs 只读挂载验证与宿主夹具使用指针宽度
保存映射地址。SFRWFS1 格式化测试单独等待最多 120 秒，继续要求成功、卸载和重启读回。
合并后的托管检查与原始发布包按新提交单独核对。

## 候选驱动信息查询

PR #37–#40 已合入主分支 `bcedc6f`。`codex/persist-driver-info-20261118` 在保留本地查询改动的同时已快进至该提交。

已暂存能力的候选可以发出一次 `BLOCK_INFO` 查询。Root 在请求前借出共享回复队列，在确认候选身份、租约序列、请求编号、期限和容量后归还。错误回复或结果未知时，Root 隔离队列并撤销候选的两支派生能力。普通存储后端仍处于围栏中。

在主分支合并版本上，首次构建、九组 ABI 检查、93 项候选协议断言和 550 项终止断言通过。Legacy 与 modern 两次 QEMU 查询成功，重复请求被拒绝，显式丢弃后测试盘字节不变。该批用时 111.74 秒。加入两种签名回复故障和发布门后，冻结源码的全宿主与六次 QEMU 启动均通过，包含两种传输的正常查询、坏回复和回复丢失。Root 将故障队列隔离、撤销两支候选能力，原驱动存活，磁盘字节保持。生产产物已恢复。专项发布门核对本次来源和产物，并拒绝六份被修改的报告。组合验证用时 431.53 秒。GitHub 完整 CI 和发布审计由草稿 PR 接续。

额度刷新后已恢复。短期和长期各保留至少 10%，接近底线时先保存，缩小下一批工作或暂停。停用自动重置卡。

## 共享驱动回复队列所有权（PR #40 待审）

PR39/0b6efa6已正常推送为main草稿；其完整托管/原始审计仍待真实结果。新分支
storage-reply-ownership基于该head，新增Root私有ROOT/BORROWED/TAINTED状态和160字节
封存上下文、单调serial。借出/隔离时Root的实际call入口先返回DRAINING，不SEND/
RECV、关闭句柄或杀驱动；已知完成且上下文仍一致才归还，未知结果及借用中漂移
只隔离共享流并撤销候选父分支。身份漂移在借出前也回收已有临时授权；已知BUSY/
计数耗尽保留可显式丢弃的候选。没有自动清隔离、驱动排空/重置、候选driver RPC、
普通后端绑定或激活。显式taint诊断不代表真实丢失驱动包/超时。

当前生产构建29.78秒、纯状态机24243项/1003场景、Root集成546258项/19场景及真实
抽取的块调用6096项通过（Persist1984、Root4112，后者含2128门禁检查）。六次实际
访客109.82秒通过，含两种transport的已知释放、PENDING保持和显式隔离；新517项
AST负例属于synthetic。首次构建因freestanding无libc string.h失败，改用已有libsf
声明后重建通过；初次访客脚本误将动态完整状态当成固定前缀行，修正完整匹配后
六次整套重跑。Root夹具的观察计数与实际PID预期错误已纠正，未改生产错误码迎合。
旧终止/保留/暂存E1基线通过。最终已追加GUI完整状态行修复（Root本地父348884a，与PR39/8cf2cca同树），并在
最终组合从初始构建重跑：完整宿主219.38秒、20次真实访客（回复所有权6+stage8+
hold6）及三组实际发布门均通过，完整批次588.77秒且源码冻结未变。三门来源分别
39/40/40项、并集43项，绑定同一七项原始产品；签名夹具已恢复。首轮115.6秒因旧
客户端夹具缺少新私有边界的链接桩失败，已补任何误调用必失败的宿主桩，四项相关
专项保持原统计后整套重新验证。host-only结果保留空guest字段，未拼造完整报告。
ABI实际681项不变，无新公开常量/布局。当前待正常提交推送main草稿；完整本地VM/
完整发布及新head托管/独立原始审计仍未验证，不把此切片称为完整恢复或激活。


## Windows CI后续修复

2026-11-18 CI后续修复（本地专项通过，托管待新head）：PR37 Windows PR在USB鼠标输入断言失败；同head push通过不替代该失败。实际QMP显示默认PS/2而USB HID未选中，现显式选择并回读，GUI started移至指针初始化之后，测试要求反向坐标变化。PR38 Windows PR另因90分钟硬时限取消，完整作业预算调整为120分钟，单VM期限和完整清单保留；CI文档配置同步。源码冻结初始构建+全宿主382.29秒、三次真实USB和一次GUI均通过；整个本地批次417.01秒且源码不变。六组真实选择函数合成契约与两份文档YAML逐字匹配通过。仅此范围通过，本地完整VM仍未验证；正常推送草稿后核对新head完整CI，未把旧绿色或取消记录算通过。

PR37已追加d9f6249，PR38已追加f3259f1；后者组合另通过303.93秒的初始构建、全宿主、USB及四次分支撤销访客。两者新head完整Windows仍待真实结果，原始产物审计也须重新取得新head字节，仍保持草稿。

## 候选临时驱动能力草稿（未提交，2026-11-18）

当前工作树以PR38/aad7181为基础并追加同一CI修复（本地119439f），新增私有115协议，仅追加该常量至ABI681，原680项
实际编译逐值保持。Root保留SEND/RECV两个派生父分支；候选立即衰减为不可委派的
最小权限并关闭入站句柄，普通driver globals、MOUNT、命名空间和激活仍关闭。
已知未投递BUSY/容量拒绝可回滚，未知/部分ACK失败仅用45撤销精确父分支并隔离；
后续正常丢弃须确认零退出、退役私有端点与临时父分支，失去DISCARD ACK也撤销权限。

当前codec22098项/4003场景和扩展Root拥有者1220783项/50场景通过，均为真实源码配
模拟kernel/transport及合成snapshot，不能替代E2。旧550/642533、751802/58及247421/14
基线通过；初始夹具的零handle、入口调用、负时钟错误码和nonce预期已纠正，失败保留。
新的生产构建与八次真实访客173.3秒通过：STABLE/PENDING×legacy/modern保留四句柄
后显式正常丢弃；首ACK畸形/第二ACK丢失×两种transport时精确撤销，候选隔离且仅剩
两项引导能力，Root原件、盘字节/旧STOP/capture/trust保持。初次访客批次硬编码错误码
预期错误，修为读取实际编译ABI后完整八次重跑通过，未改生产错误码来迎合测试。
2026-11-18当前组合已完成：含初始构建、冻结源码的完整宿主226.06秒通过（ABI681、旧680逐值保持），八次新临时能力+六次原hold真实访客262.52秒通过；两组实际发布门绑定各37项来源、并集39项及同一七项原始构建产品。九组AST证据负例共2260检查通过，其中stage490。原host-only结果保留空guest字段，没有把专项拼成完整套件。签名故障夹具已恢复。此前216.7秒来源清单夹具失败不计通过；本地完整VM及完整发布仍未验证，按已授权草稿+托管完整验证路线继续。

PR36/d651四项托管与原始Windows PR产物独立审计均已通过并转待审。PR37 USB断言失败，
PR38 Windows PR因90分钟上限取消，均保持草稿；CI修复在独立worktree验证，不与本草稿
源码/构建产物混用。实际进程与证据见.cache/progress-live.json及各worktree active-work。

## 显式分支撤销机制：本地专项通过，草稿待完整验证

当前新增SYS_CAP_REVOKE_BRANCH=45及sf_cap_revoke_branch：即使调用者是端点所有者，
也只撤销所持句柄及后代，保留其他父/兄弟引用。RIGHT_DELEGATE和规范句柄必需，
有效句柄的非零保留参数拒绝；旧SYS_CAP_REVOKE所有者整端点语义保持。没有真实
驱动交接、挂载或候选激活。实际编译目录只追加该常量至680项，原679项逐值不变。

新增实际kernel宿主9101项通过，包含1000次代次轨迹、跨任务/排队/关闭中间节点、
权限与全宽参数拒绝、排队正文保持；初始夹具的残留cap_count已修正，快照改为静态
存储防止宿主栈溢出，失败保留。构建与legacy/modern×单/双核四次实际启动91.58秒
通过，各16项探针及Root所有者检查，已安装/排队后代撤销、父/兄弟存活及旧整端点
撤销均真实验证，Root句柄与盘字节保持。完整宿主冻结200.93秒通过，旧IPC/撤回/
撤销矩阵保持；290项实际发布AST合成负例通过。实际新发布门核对16份来源与七份
原始产物，宿主报告访客字段仍为空，未拼造完整结果。

本地完整VM套件和完整发布仍未通过，其他七组当前字节E2须由新head完整CI接续。
按已批准草稿+托管完整路线提交，必须精确head四项检查与原始产物审计后才转待审。
PR36/37的既有head不变，两者Linux均绿、Windows完整仍在运行，不将其结果冒充本切片。

## IPC撤销谱系修复进行中（独立于PR36）

PR36/d651c14已正常推送草稿目标main，两项Linux成功，Windows完整回归仍在运行。
交接前复核发现既有内核排队能力在子树撤销后可能重新安装，已在未修改内核实际复现；
关闭中间句柄还会断开后代与祖先的关系。当前工作树修复排队附件失效及CLOSE时谱系
连接，并让共享进程的阻塞线程在丢失最后RECV后全部唤醒。CLOSE不撤销合法后代、
兄弟/原始端点和槽位代次边界保持；ABI679不变，没有新增驱动授权或候选激活。

新增真实kernel/mocked user-copy宿主9151项通过，含1000条双层关闭祖先轨迹；
新夹具的入口宏和任务切换错误已纠正，失败记录保留。源码冻结生产构建与四次真实访客79.53秒通过，legacy/modern×单/双核各204项，
14份来源和七个生产产物保持；全宿主164.54秒通过，旧40950项IPC和25776项撤回
基线保持，242项实际AST合成门禁通过。实际新发布门用真实访客和宿主证据核对
通过；宿主报告访客字段保持为空。既有SMP/线程两次启动53.14秒通过。
当前本地完整VM套件/完整发布及新head托管仍未通过，按已批准草稿路线提交，
不用PR36或更早提交的完整结果代替本工作树。
当前阶段从.cache恢复文件和active-work接续。

## 已验证交付转待审，统一main目标

PR35/a610fc8、PR33/50051f5、PR34/1503d89的各四项最新Windows/Linux push/PR检查
以及各自原始发布产物独立审计均已通过，已转待审。各包47项固定配方、32份文档、
七运行产物及额外门禁原始产物、各自ABI677/678/679和14项无工具链离线检查通过。
本地完整VM套件仍未通过，不把托管证明误记为本地通过。

为防止再合进临时分支，后续PR33/34现也直接目标main。Git对象计算证明三提交与
main/e050513的无冲突合并树分别逐字节等于已测试/审计的head树；这次仅修改PR元数据，
没有改代码、强推或自行合并。建议按PR35→PR33→PR34合并，前置进入main后后续diff
会自动缩小。下文旧的“等待前置合入后才改base”是当时方案，本次以完整累计树验证
替代临时父分支依赖。当前main实际仍以Git/远端核对为准。

## 活候选持有与迟后丢弃：工作树进行中

基于PR34/1503d89的未提交原型保持ABI679不变。Root-private hold在109真实验证及
普通拒绝之后保留活候选、两私有端点与PREPARED阶段；后续显式discard重核当前
绑定和活PID，分配新的nonce与三秒期限，再正常107/零退出/退役，不开放服务或驱动授权。
已知BUSY若尚未发送请求不消费nonce或资源，允许资源自然释放后再显式丢弃；
未知回复、死亡、身份/信任漂移保持失败封闭，不重试、kill或清除DIRTY/信任。

E1拥有者247421项/14场景通过，含259/515读取、旧退出记录遗忘、getter纯读取、
旧窗口过期后新deadline、已知BUSY和丢失/错误结果。旧751802/58、437812和642533/187
即时周期基线保持。初始夹具错误预期已修正，失败记录保留。这些为模拟kernel/transport
和合成快照，不能替代访客证据。随后源码冻结生产构建30.46秒通过，实际编译确认ABI679
完全不变；六次真实访客114.85秒通过，包含STABLE/PENDING两种传输的活持有、跨命令
RAM/echo、旧三秒窗口实际过期后新nonce/deadline正常丢弃，以及晚期丢ACK时禁止重发。
源码和产物已冻结还原；相应宿主/访客套件及生产发布门已接入，实际AST合成负例455项通过。
当前同运行时代码的旧34VM兼容552.08秒通过，合计40次专项启动666.93秒；
全宿主源码冻结168.46秒通过。实际六组选定发布门逐项核对43份联合来源和七个
原始生产产物，ABI679相同，宿主报告访客字段仍为空，没有拼造完整测试结果。
当前本地完整VM套件及完整发布仍未通过；按用户已批准的草稿PR+托管完整路线
提交本切片，精确head四项检查与实际原始产物审计前保持草稿，不自行合并。
后续从.cache动态恢复点接续。

## 依赖分支关闭后的交付链修复

作者已将PR29合入main/e050513。PR30因父分支删除被关闭但未合并，PR31虽已合并，
目标却是terminal工作分支；两者代码尚未进入main。随后PR32也因父分支删除被关闭。
GitHub拒绝对已关闭PR修改base，因此用同一a610fc8提交创建指向main的草稿PR35，
包含尚未进入主线的终止、候选检查与空闲周期，并将PR33依赖说明更新为PR35。
没有重做实现、重建已删父分支、强制推送或自行合并。相对真实main674项的ABI核对
仅新增105/106/107至677，全部旧值保持。

PR33当前50051f5（只读旧缓存快照）和PR34（只读候选卷重建）仍是后续草稿。
各PR须核对最新提交的Windows/Linux检查及真实产物后才待审；PR显示merged并不等于
代码已进入main。后续只有确认前置代码实际进入main，才把下一PR重新定向main。

## 私有候选只读卷重建：专项通过，完整验证待完成

本切片在已推PR33/50051f5之上，只追加109至ABI679并实际保留678项。
旧108捕获与105正常终止证明保持后，固定签名私有候选通过Root受限读取代理重建
事务缓存；不授予驱动能力，不调用会回滚TRYING的persist_mount，不写盘或发布服务。
精确匹配generation、UUID、notes、文件与信任摘要后仍拒绝普通RPC并正常丢弃。

生产构建通过；真实事务/内存sector5907项、协议4441242项/66场景、Root拥有者
751802项/58场景通过。夹具的上下文、未知错误预期和同名helper问题已修正并保留
失败日志，未把失败算通过。十次新访客193.62秒及旧24次368.72秒均通过，来源和七
产物保持；STABLE/PENDING精确重建、Root只读错误注入、坏/丢最终回复均实测。
读取错误属于Root回调注入，不冒充物理EIO；无E3/E4、挂载或激活结论。

450项新实际发布门AST负例通过；旧围栏101、终止33、空闲49、快照122项通过。
全宿主源码冻结批次171.91秒通过，报告自身耗时171.67秒；首轮在旧Windows夹具的
32位long系统调用mock处编译失败，已仅将四个mock改为int64_t，保留生产完整宽度
比较及告警门。五组实际选定发布门接受真实宿主/访客报告、42份联合来源和七产物；
宿主报告的访客字段仍为空，未伪造完整结果。完整本地、完整发布ZIP以及本原型精确
提交托管均未完成。
PR32修复a610fc8及PR33/50051f5的Linux均绿，Windows及各自真实产物审计仍待核对。

## 只读旧服务快照：本地专项通过，待托管完整验证

本切片仅追加 OP_PERSIST_SNAPSHOT=108 至 ABI678，旧677项实际编译比较
保持。只读取已提交缓存及运行时信任，规范化指纹不含指针、填充或槽序；Root 在
有效 ACTIVE 围栏中只捕获一次，错误/丢失回复封闭准入，保持旧服务存活及原
DIRTY/信任/磁盘。没有 MOUNT、驱动授权、状态恢复或激活。

生产构建与24次真实VM批次527.45秒通过，全部源码输入冻结；全宿主184.03秒通过。
其中指纹95项、parser8197项、真实缓存零IO87项、Root owner170613项、快照证据门
118项通过。实际四份访客报告与当前源码/七产物通过生产发布门对应片段：围栏22、
终止31、空闲候选33、快照33来源。保留真正的 host-only 报告，未伪造完整访客字段；
完整本地回归、完整发布 ZIP 与本切片精确提交托管仍未通过。

PR29/30/31已按各自精确提交四项检查及真实产物审计待审。PR32旧9c6b281的Windows
完整测试通过、打包失败：tools/test.py仍报告ABI675。修复a610fc8从实际编译捕获
读取项数，真实677目录及发布门拒绝五种旧/伪计数通过；没有降低发布门或修改运行时。
该修复新一轮托管检查正在运行，当前不得称PR32已全绿。

## 2026-11-17：Persist 内部终止原语组合专项通过，发布验证待完成

当前`codex/persist-terminal-20261117`从围栏修复74b621b接续，加入105与Root准确拥有者/死亡/旧端点退役，ABI675仅追加STOP=105且旧674逐值保持。原六个未提交文件及旧工作树已完整备份保留。完整生产构建/宿主201.62秒、门接入后的全宿主135.34秒通过；服务端550、Root拥有者642533/187场景、控制台689与发布证据拒绝20项均实际测得。

新的双传输×四模式真实八启动169.24秒通过，覆盖正常终止、丢ACK保守关闭、延迟正常退出和人工缓存BUSY拒绝；八次普通用户调用被拒绝，旧PID/端点、RAM/echo、原盘及七份生产产物已核验。BUSY不是实际卷忙或物理故障证明。第一次因测试头文件路径错中断的记录未算通过，修正后完整重试通过。原围栏四启动89.26秒、命名空间两启动/六次真实Fs死亡96.77秒及WRITE坏ACK/恢复八启动140.37秒也已通过，共22次实际启动；所有签名夹具已还原，终止E2十八源/七产物摘要仍与当前工作树匹配。证据汇总`.cache/thread-pressure-20261117/terminal-summary.json`。仍未取得该提交完整本地/托管和发布产物通过，不称通用stop/start、candidate或G0/P1完成。详见[PERSIST_TERMINAL](../quality/PERSIST_TERMINAL.md)及动态恢复文件。

父PR #29精确74b621b替代因目标分支删除关闭的#28，已指向main；两项Linux检查已成功，Windows完整仍在运行，未转待审。本分支675与父分支674证据分别归属，禁止混用。

## 2026-11-17：恢复自动开发，线程 CI 修复进行中

额度已自然刷新，自动任务恢复为五分钟。作者已将 PR #26 合并为 main `1d051a5`；PR #28 因其目标分支删除而自动关闭、未合并，原围栏与终止原语分支保留；修复验证后改指 main 并恢复草稿。专门修复已先从该 main 独立验证，再以58134fc接回围栏分支，不把未合并围栏作为主分支事实。

已用实际 QEMU 在原围栏组合复现只读 storage 盘启动失败，诊断确认：31 个子线程创建后，额外 mmap 返回 ENOSPC=28，夹具将它转成 ENOMEM=12，尚未调用预期返回 EAGAIN 的 clone。同一诊断在 main 则得到 EAGAIN、created=31。原日志保留在 `.cache/thread-pressure-20261117/`。修复只调整线程额度测试栈的准备和清理，并加强精确子线程数量断言；内核、兼容层生产语义与 ABI 不变。新构建29.25秒、完整宿主137.41秒、只读 storage 启动及 POSIX 应用24.40秒、持久盘副本 Linux 启动15.20秒均通过，实际日志确认子线程数量31。生产代码与674项ABI逐字节保持。围栏组合58134fc的新构建/全宿主167.36秒、原失败storage/POSIX启动24.34秒、持久盘Linux启动15.15秒与四启动围栏故障/恢复88.14秒也通过；真实DIRTY保持、四次普通用户拒绝、原盘字节与生产产物还原均已核对。记录见`.cache/thread-pressure-20261117/summary.json`。当前仍待发布提交的完整托管与实际产物审计，未称本地完整套件通过。终止原语工作树仍待整合，继续以动态恢复文件为准。

## 当前 Persist admission fence（S4/P1 专项通过，完整验证待完成）

当前分支 `codex/persist-fence-s4-20261116` 在已核验的 P1 提交28e65ad上组合围栏、
复核修正和四启动 E2 诊断，保留作者 ff5733c 的内核与 Linux S4 尾部；ABI仍为674项。
独立复核发现健康诊断的清理目录缺少写权限，已修正为显式申请目录写权，未放宽权限检查。
生产源码c0487d7的初始构建/全宿主171.31秒通过，实测围栏3318项、前端243项和控制台
676项。E2脚本仅修正完整登录行与失败清理后为9329d9d，所有生产输入和七份产物
逐字节保持，旧失败另存。当前脚本的真实四启动 E2 通过：双传输各覆盖STABLE/PENDING
健康围栏、一次真实提交后的未知DIRTY及一次生产恢复；四个普通用户调用拒绝，盘字节
与生产产物保持。随后命名空间两启动/六次真实Fs死亡、作者Linux S4和USB专项均通过。
证明 `.cache/persist-fence-s4-runtime-proof-20261116.json` 分别记录来源、失败和延续，
未把宿主或专项称作完整套件/发布通过。

独立分支 `codex/persist-fence-20261115` 从79d30c3接续，仅增加不停止进程的
Root admission fence/drain/cancel。所有者令牌有界且不复用，打开、装载、事务、
原始块控制、驱动/挂载/命名空间恢复及管理诊断均在实际入口拒绝；取消须核对
原实例、端点、代次、健康账本和信任快照，未知 DIRTY 与信任错误不清除。
104仍是只读诊断，没有停止/启动、公共新操作码或 bootstrap 绕过。
独立复核修正了后端设置函数和原始 namespace exchange 两条绕过，并限制无标签
后端节点创建、封闭旧 DISK 别名读取；普通 RAMFS/管道/控制台保留。隔离宿主 E1
3318项、前端243项、实际 package_get92项及原有写确认、元数据、
静默查询、信任同步回归通过；最终复核仅链接已校验的私有 Rust 适配库副本，
编译与缓存全部位于该工作树 `.cache`。43次原始控制帧拒绝、34次实际命名空间
对端操作和两项固定旧源码的失败复现独立记录，不能沿用原3016项作为修正版证明。
上述独立来源 E1 另有当前组合的真实全宿主和 E2 证明。完整套件、发布与托管仍未完成。
完整边界和后续阻塞见 `docs/quality/PERSIST_FENCE.md`；不宣称 Persist 生命周期、
整个 P1/G0 或真机验收完成。

## 已交付 P1 整合：作者 S4 基线，PR #26 待审

当前基于作者 main ff5733c，保留其 M7、USB/xHCI/HID、Linux S0–S4、TLS/clone/futex、
内核及新 ABI。先前未进入 main 的 READ/STAGE/attach/export 回复、权威撤销缓存、
撤销负结果、未知完成 DIRTY、块回复和只读静默预检一并接续，并补 WRITE ACK 精确
回显与按已发送块推进。旧 PR19/21/23 未合并，PR20/22 只进入父分支，不能称 main 已有。

相对作者673项参考，本轮仅追加 OP_PERSIST_QUIESCENT=104 至674，原673项逐值保持。
作者 S4 已把 SfThreadRequest 大小由24改40，并按请求size接受两种布局；这是作者
基线的既有变化，不能称从旧662项完全不变。本轮不改其线程布局、TLS、futex或装载代码，
init 的 Linux 启动尾部与 ff5733c 逐字相同。预检仍只是时点观察，没有围栏或停止/重启。

CI前置 PR #25 的 f73d89d 四项检查、3997.2秒Windows完整、发布45项摘要/七产物/
ABI662/三公钥/30份文档与ZIP离线14项已核对；作者已合并为3340e22。作者最新 ff5733c
的 Windows push43703874109、Linux push43703874151 均成功。这些通过不代表当前P1组合。

### 已保留的旧基线证据与中断

79d30c3基线的初始构建/全宿主216.23秒、WRITE宿主693161项及八次真实故障/恢复启动
通过；其余元数据、分块、预检、信任、块回复、撤销、文件RPC、Fs恢复、硬件与普通撤销
也通过，共十二个命令。WRITE覆盖双传输×零/过长ACK，唯一提交、重复查询零RPC、
DIRTY/新包/卸载锁定及还原生产服务读回保持。它不模拟物理EIO或掉电。

该专项在IOMMU中以1073807364终止，没有整套通过结果。原逐命令证明和日志保留在
`.cache/persist-integration-first-focused-interrupted-20261115.json` / `.log`。
没有存活的本聊天测试/VM，两种签名夹具均已还原，未把部分结果作为完整通过推送。

### 作者S4组合的新证据

0f5a254源码的初始构建/全宿主171.65秒通过；随后八个实际QEMU脚本均通过：
作者S4工具/syscall/TLS/线程/futex、USB、WRITE坏ACK与恢复八启动、只读预检、块回复、
权威信任修复、命名空间死亡恢复和SMP。新674项参考与编译采集逐字相同，作者673项
全部保留，签名夹具还原，原盘保持，非Markdown源全程冻结。证明
`.cache/persist-integration-s4-focused-proof-20261115.json`，日志
`build/persist-integration-s4-retry-focused-20261115.log`。SMP场景跨越较长实际时间间隔，
这里记录功能断言结果，不把总墙钟时间作为性能结论。

首套宿主在Rust适配库复制处出现OSError22，原日志保留为
`.cache/persist-integration-s4-host-copy-failure-20261115.log`；该次不计通过。未改动源码
的后续新构建/宿主及专项取得上述通过，未据此认定具体占用者或修改构建逻辑。

精确发布提交28e65adcff47afc8a58418848ae7d98b78e9c83f的四项 Windows/Linux push/PR
均已成功；Windows PR完整回归3800.73秒通过。实际产物14188191328的摘要、双ZIP
CRC/路径、45项清单、七份运行产物、ABI674、三份不同CI公钥、30份固定提交文档及
14项离线检查均已核验。PR #26 已转待审，未自行合并。本地完整成功仍未取得，托管
完整结果不冒称本地通过；本节证明不替代新增围栏组合的验证。

## 独立 Linux/USB 发布证据门：PR #27 待审

精确提交5a7d9e1fc7e457c28264a75cdd6ccec1f845b641不改内核和服务，保持作者ABI673。
本地初始构建/全宿主、实际Linux和USB专项201.47秒通过；四项托管检查均成功，
Windows PR完整3845.79秒通过。实际产物14188747993的摘要、双ZIP、45项清单、
七份运行产物、36份固定源码文件（含30份文档）和14项离线检查通过，PR #27 已转待审。
USB计数来自实际运行结果和固定生产脚本/门，串口日志会清理较早检查点，不能称完整
事件轨迹或真机验收。该分支ABI673与P1分支674的证据分别归属各自提交，不混用。

## Linux 兼容 S0/S1：有界 ELF 装载核心（E1 通过）

按 [Linux 兼容规划](../specs/linux-compat/spec.md) 完成 S0 文档修订：在 GOALS 中登记 v1.x 可选轨道 G5，明确不进入 v1.0 验收矩阵；规划文档状态改为 S0 已评审、S1 实施中。

S1 只做纯用户态装载核心，不修改内核、ABI 或任何构建产物。`include/linux_image.h` 与 `services/linux_image.c` 实现 ET_DYN 有界解析、非页对齐 `p_vaddr`（页内偏移与 `p_offset` 同余）、同权限相邻段合并（≤8 段、≤8 MiB）、`R_X86_64_RELATIVE` 应用与目标校验、仅 RX 的 `0F 05 → CD 80` 改写，以及 SysV `argc/argv/envp/auxv` 初始栈；装载结果直接填写既有 `SfLoadPlan`。`tools/linux_elf_check.c` 复用同一解析代码做宿主检查与按基址试装载。

E1：`tests/host/test_linux_elf.c` 5652 项断言（含 2000 次固定种子变异）通过；`tests/integration/test_linux_elf.py` 用项目 Zig 交叉生成真实 x86_64 static-PIE（入口 0x1300、映像 16 KiB、1 条相对重定位、3 段）通过。完整 `python3 tools/test.py --host-only` 111.88 秒全绿，结果 `build/test-results.json`。S2 兼容入口见下节。

## Linux 兼容 S2：兼容入口机制（E2 通过）

`kernel/compat.c` 与 `kernel/core.c` 追加有界兼容上行调用：`SYS_COMPAT_SET=41` 每进程只允许主线程注册一次，入口必须可执行、帧页必须可写且不可执行、页对齐、flags 必须为 0；`int 0x80` 在已注册进程中把完整 `Frame` 写入帧页并跳到 handler，`SYS_COMPAT_RET=42` 经新增 `int 0x81` 只从内核 `Task.compat_saved` 权威副本恢复，帧页内容不被信任。`0x81` 在未注册进程返回 `SF_DENIED` 而不终止；嵌套计数不为 1 才终止进程（PID1 触发 panic）。`kernel/arch.c` 仅把向量 128/129 的 IDT 门改为 DPL3。

`services/linux_compat_stub.S` 最小翻译器只实现 `write`（→`SYS_LOG`）与 `exit/exit_group`（→`SYS_EXIT`），`services/linux_compat_probe.S` 覆盖非 RX 入口、错页帧、RW 帧、跨进程帧页、非零 flags、合法注册、重复注册，以及未注册 `0x81` 与嵌套 `0x80`。`tools/build.py` 在构建期生成 hello/stub/probe 三个 `.incbin` blob 与精确 `.text` 长度，`services/init.c` 在 `boot_splash()` 前运行 hello 与三组探针。

验证：`tests/host/test_compat.c` 28 项断言通过；`python3 tools/test.py --host-only` 全绿（ABI 660→662，旧 660 项无删改）；`tests/qemu/qemu_linux_compat_test.py` 真实启动确认 `LINUX COMPAT HELLO` 输出、hello 退出 0、四组负例按预期拒绝/终止，且原生 `run hello.sfk` 路径不受影响。完整 `python3 tools/test.py` 3497.59 秒、79 次 VM 启动全绿，无 `[FAIL]`/`[PANIC]`，结果 `build/test-results.json`。

## Linux 兼容 S3：syscall 子集 v1 与 errno 映射（E1+E2 通过）

`include/linux_abi.h` 固定 36 个调用号、Linux errno、`open/fcntl/stat/mmap/poll/ioctl/rlimit` 常量与 `LxStat/LxDirent64/LxSysinfo` 等结构体，并用 `_Static_assert` 校验布局；`services/linux_errno.c` 把原生负状态映射为 Linux errno，未知状态回退 `EIO`。`services/linux_compat.c` 是位置无关翻译器：`int 0x80` 上行取完整帧、`int 0x81` 下行调原生系统调用，`SYS_COMPAT_RET=42` 从内核权威副本恢复。

翻译器的 `.text`+`.rodata` 位于 blob 偏移 0，`.data/.bss` 固定在 `0x10000` 的 RW 页，入口由独立 `.text.start` 段保证位于偏移 0；数据页前 16 字节由入口写入口地址与翻译器栈顶。构建期拒绝任何动态重定位、校验数据页 ≤ 4 KiB，并把内嵌内容的 SHA-256 写入 `build/linux_blobs.S`，避免 Zig 对 `.incbin` 外部文件沿用旧缓存。`services/init.c` 为每次工具运行打开只读磁盘根 `/disk`、创建私有回复端点、以既有 `SfLoadPlan` 装载 ELF 并登记子进程，退出经 `app_reap` 统一回收；内核与 BootArgs ABI 未新增字段（ABI 仍 662）。

有界性：fd 表 32 项、pipe 槽 4 个（各 4 KiB 环形缓冲）、`brk` 1 MiB、单次文件 RPC 4 KiB 分块，无动态分配；危险调用（`ptrace/setuid/mount/module/bpf/io_uring` 等）返回 `EPERM`，未实现调用返回 `ENOSYS`，`arch_prctl(ARCH_SET_FS)` 与 `getrandom` 在 S3 明确拒绝。

E1：`tests/host/test_linux_errno.c` 26 项断言通过。E2：`tests/qemu/qemu_linux_compat_test.py` 确认 7 个静态 PIE 工具（true/false/echo/seq/cat/wc/ls）与覆盖 36 个调用号的 syscall 探针全部通过，`cat` 输出磁盘原文、`wc` 为 `WC 66 7 1`、`ls` 列出 `readme.txt`，并保留 hello、注册边界、未注册 `0x81`、嵌套上行终止与原生回归断言。完整 `python3 tools/test.py` 3833.83 秒、170 次 VM 启动全绿（退出码 0），ABI 仍 662，结果见 `build/test-results.json`。

阶段性偏差：E2 未使用真实 `busybox`（依赖 S4 的 TLS/FSBASE 与 S5 的 musl），改用自建静态 PIE 工具集；`getdents64` 作为第 36 项追加以支撑 `ls`。详见 [Linux 兼容规划](../specs/linux-compat/spec.md) §12。

## Linux 兼容 S4：TLS、线程与 futex（E1+E2 通过）

`include/sf.h` 追加 `SYS_SET_FSBASE=43`、`SYS_FUTEX=44` 与 `SF_FUTEX_WAIT/WAKE/PRIVATE`；`SfThreadRequest` 由 24 增至 40 字节，追加 `tls` 与 `clear_tid`，前 24 字节与 `entry/argument` 偏移不变，内核按首 4 字节 `size` 同时接受两种布局。`kernel/arch.c` 在每次任务切换时写 `IA32_FS_BASE`；`kernel/core.c` 为每个线程维护 `fs_base/compat_stack/clear_tid/wait_futex`，兼容帧页固定在 `SF_COMPAT_FRAME_BASE+ts*4 KiB`，`SYS_THREAD_CREATE` 支持 `TLS/COMPAT` 标志、就绪前写入 `clear_tid`（等价 `CLONE_CHILD_SETTID`），线程退出清零并 `futex_wake`；`interrupt_dispatch` 的 `int 0x80` 上行与 `int 0x81` 下行改为每线程，去掉主线程限制。

`services/linux_compat.c` 把 `clone` 映射为 `SYS_THREAD_CREATE`（子栈顶−256 布置启动块，`_sf_thread_trampoline` 恢复寄存器后以 `rax=0` 返回 syscall 之后），`futex` 相对超时换算为绝对纳秒，`arch_prctl(ARCH_SET_FS)` 转发 `SYS_SET_FSBASE`。`tests/fixtures/linux_thread.c` 提供 pthread 风格垫片并覆盖 TLS 逐线程独立、4×1000 futex 互斥计数、32 线程上限 `EAGAIN`、值不匹配 `EAGAIN`、无等待者 `WAKE=0` 与 20 ms 超时负例。

验证：构建通过；`python3 tools/test.py --skip-build --host-only` 全绿（`THREADS PASS: 372 checks`、`Compat tests passed`），ABI 快照662→673，新增11项且SfThreadRequest大小值24→40（内核同时接受旧/新请求布局）；`tests/qemu/qemu_linux_compat_test.py` 真实启动确认 `LINUX THREAD TLS/MUTEX/LIMIT/FUTEX OK` → `LINUX THREAD TESTS PASSED`，原有 7 个工具、syscall 探针与原生回归不受影响。实施中发现并修复两处旧夹具滞后：S2 `stub/probe` 与 S3 探针需按新 ABI 传翻译器栈顶（`r10`），且 `arch_prctl(SET_FS)` 断言由 `ENOSYS` 改为成功。完整 `python3 tools/test.py` 未跑完即按请求先行推送，完整门禁结果待补。

## Linux 兼容 S5：动态链接与 musl 认证库（E1+E2 通过）

`services/linux_image.c` 扩展为多对象装载：按顺序连续布局，保留各对象内部相对布局，按权限合并相邻页、对象间不跨权限合并，装载期完成全部重定位而不运行 `ld.so`。解析 `PT_INTERP/DT_NEEDED/DT_SONAME`、`GNU_HASH` 符号数推导；共享库 `e_entry=0` 不要求落在 RX 段，主对象入口仍强制 RX；`DT_NEEDED` 在 `DT_STRTAB/DT_STRSZ` 就绪后再校验。段预算 `SF_LINUX_SEGMENT_MAX` 由 8 提到 16（`SfLoadPlan.segments[16]`），对象上限保持 8。

`tools/build_musl.py` 以 `zig cc -target x86_64-linux-musl -fPIC -Os` 真实构建 musl 1.2.5：patch `arch/x86_64/syscall_arch.h` 与 `src/*/x86_64/*.s`，把行首 `syscall` 改为 `int $0x80`；复刻 Makefile 源选择，`-Wl,--strip-all` 后 libc.so 约 857 KiB、嵌入 init 后仍满足 2 MiB 原生镜像预算。`tools/build.py` 把 `libc.so/libm.so/动态 hello` 与 SHA-256 摘要作为 blob 嵌入 `linux_blobs.h`；`services/init.c` 在静态 hello 之后用与 S3 工具相同的端点/命名空间授权启动 3 对象（hello+libc+libm，9 段 + 翻译器 2 段），补 `writev/readv` 以支撑 musl stdio 缓冲。`include/linux_abi.h` 新增 `LX_SYS_READV/WRITEV` 与 `LxIovec`。

验证：构建通过；`LINUX ELF PASS: 5667 checks`（动态夹具含缺库 `SF_DEPENDENCY`、摘要不匹配拒绝、多对象装载）；ABI 快照仍 682 项，仅 `size.SfLoadPlan` 832→1088、`offset.SfLoadPlan.arguments` 304→560、`width.SfLoadPlan.segments` 256→512 三项变化，ABI 九组测试通过。`tests/qemu/qemu_linux_compat_test.py` 真实启动确认 `[PASS] dynamic load reports missing library`、`[PASS] dynamic load rejects digest mismatch`、`[PASS] dynamic musl hello loads`，动态 hello 经 libc `printf` 输出 `MUSL DYNAMIC OK 42` 且退出 0（`dynamic musl hello runs`），原有 7 个工具、syscall 探针、线程/TLS/futex 与原生回归不受影响。调试中定位到根因：动态路径经完整翻译器，`io_init` 需要有效 manager/service，故必须像 S3 工具一样创建回复端点、授权 `fs_ep`、命名空间交接并登记子进程；另一个缺失是翻译器未实现 `writev`，导致 musl stdio 退出刷缓冲丢输出，已补。段预算 8→16 使 `sizeof(SfLoadPlan)` 832→1088，`tests/integration/test_native.py` 的 `out` 固定 1024 字节缓冲因此被 `sf_image_link` 判为 `SF_INVALID`（非环境问题）；已改为按 ABI 快照 `size.SfLoadPlan` 动态分配，保留 16 段最上限布局，8 项全部通过，完整 `--host-only` 全绿。

## P1 未登记文件对端的附加能力清理（本地完整通过）

Root 接收文件请求时，内核已把附加能力安装到接收方。旧 `serve_once` 先查询应用 Child
表，未登记对端会提前返回 `SF_INVALID`，遗漏关闭这次收到的能力。宿主实际函数基线
显示 installed=1/closed=0；legacy/modern 两次真实访客基线中，Root 原占用 15，加诊断
控制端点应为 16，活对端发送一次后变为 17。终止所有者后回到 15，因此这是对端存活
期间的引用占用，不是退出后永久泄漏，也未证明越权。

现在在查 Child 前关闭已安装的单个附加能力。已知应用的附加能力仍被拒绝，普通文件
句柄（cap_count=0）不关闭，原发送者、应用权限和文件分发保持。新增签名诊断模块
`foreigncap.sfmod`，刻意不进入应用 Child 表；仅 root 的 `file-peer-test` 控制它在存活
期间逐次转移端点，使用真实内核占用查询检查每次接收即回收，最终撤销控制端点。

E1：编译生产 `child/serve_once` 的 20001 项检查通过；账户管理门 665、包准入 2152、
编译边界 7 组、ABI 9 组/660 项与 ELF 归属 4 组通过。E2：源码冻结、含初始构建专项
394.64 秒/8 VM 通过；两种传输共 384 次活对端转移，逐次占用保持在
控制端点的 +1，结束回到基线；普通应用、echo、非 root 拒绝、模块不能冒充应用、
磁盘字节保持及六次 Fs 死亡恢复保持。源码冻结、含初始构建完整 `tools/test.py` 已通过（4681.59 秒、退出码 0）。
证明 `.cache/file-peer-baseline-proof-20261113.json`、
`.cache/file-peer-focused-proof-20261113.json`；当前任务与 PR17 的已交付完整证明分开。
本轮完整证明 `.cache/file-peer-full-proof-20261113.json`，结果
`build/file-peer-verified-test-results-20261113.json`，日志 `build/file-peer-full-20261113.log`。
660 项 ABI 与作者参考一致，七项产物匹配、默认三密钥保持；发布门与实际 ZIP 的 CRC/
44 项摘要及解压离线 14 项通过，证明 `.cache/file-peer-release-proof-20261113.json`。
新提交 Windows/Linux 托管结果独立核对，不沿用 PR17；E1/E2 不代表真机或长期验收。

## P0 管理器策略分层与 IPC 容量衔接（本地完整通过）

已整合作者 `bdd5520`，保留 GOALS、M7、4096 字节消息、共享内存传包、mmap 按需暂存、
19 项运行时导出、目录游标及 AHCI/NVMe。账户/会话授权收拢到不透明 `console_policy`；
已认证包的 kind、目录请求、runtime/单库准入独立到 `launch_policy`。Root 保留外壳和
装载编排，应用使用启动时捕获的 uid/gid；内核继续只认证 PID/能力，详见 MANAGER_POLICY。

修复两处容量衔接：定位读取宿主夹具仍用 258 字节输出区，扩大后保留所有守卫；Fs 后端
回调仍硬编码 256 字节，现按消息容量验证请求/回复，保留完整头部、关联号、实际发送者、
坏回复失败关闭和后端语义错误。底层 512 字节块/256 字节半块与 SYS_LOG 512 字节上限
保持。作者 Windows 失败已在本机复现；首轮真实持久文件回调失败的完整日志保存在
`build/policy-full-callback-failure-20261113.log`，不计通过，旧基线专项也未沿用。

E1：控制台策略 663、生产 CBOR 包准入 2152、Fs-runtime 52 项，真实编译边界 7 组、
ABI 9 组与实际 ELF 归属 4 组通过；定位读取 4060596 项。文件、调度、内存等 11 项统计
按真实输出同步，发布门使用作者已有 660 项 ABI。策略分层未改变 ABI 参考、包/盘格式或
公开协议。Root RW 151104 字节，Fs RW 1222640，保留作者动态暂存，未恢复旧容量限制。

E2：修正后源码冻结、含初始构建专项 592.01 秒通过，实际 15 VM：账户2、
kind2、Fs恢复2、硬件4、POSIX1、SDK2、RPC2。覆盖六次真实 Fs 死亡后身份/TRYING 保持，
有效 512 字节控制台输出、1024 字节持久文件读取与只读委派不改盘，以及作者 NVMe4096
部分写/重启；不把 AHCI/NVMe 模型结果称为真机支持。

从初始构建重新执行的源码冻结完整 `tools/test.py` 已通过（4647.76 秒、退出码 0），
保留全部旧门禁及作者新场景；660 项参考/采集摘要均为 e04aa652f4dc93360884a4cc9ec5d486c80f5f17808eea25c9bf329d82a71fe0，七项产物逐一匹配，
默认三密钥保持。完整证明 `.cache/policy-full-proof-20261113.json`，结果
`build/policy-verified-test-results-20261113.json`，日志 `build/policy-full-20261113.log`。
发布门与实际 ZIP 证明另存 `.cache/policy-release-proof-20261113.json`。新提交的托管
Windows/Linux 检查独立核对，不沿用已合并 PR16；E1/E2 不替代 GOALS 的 E3/E4 验收。
PR17 的 3662a59 已实际核对四项 Windows/Linux push/PR 检查全部成功，证明
.cache/policy-hosted-proof-20261113.json；这份托管结果只对应该 head。
后续继续 G0/P1 服务可靠性与剩余接口，不据此宣称整个操作系统完成。

## 磁盘：512–4096 字节逻辑扇区与部分写读-改-写（专项通过）

AHCI 驱动从 ATA IDENTIFY word 117 读取设备逻辑扇区，NVMe 从 `LBADS` 读取；两者
接受 512、1024、2048、4096 字节，块协议仍固定为 512 字节。新增共享 `sf_lba_split`
（协议偏移到设备 LBA/块内偏移）和 `sf_bridge_*`（一个逻辑块缓存、两个 256 字节半块
组装、部分写读-改-写、未配对/越界/几何错误拒绝），AHCI 与 NVMe 共用该状态机。写入
512 字节扇区时先读入所在逻辑块、只覆盖目标扇区再写回，避免破坏同块其他扇区；读失败
丢弃半块并允许重试；FLUSH 清空未完成半块。

验证：`test_storage` 新增 IDENTIFY 解析、偏移映射与桥接断言（4096 字节块部分写保留
邻居、写后缓存读、失败重试、512 字节设备无额外读、半块不配对拒绝）。`qemu_hardware_test.py`
的 `ide-hd` 与 `nvme` 512 字节场景通过；新增
`nvme,logical_block_size=4096,physical_block_size=4096` 场景，在同一 `persistent.img`
上写入笔记（generation 1 → 2）、关机重启后读回标记，确认真实读-改-写与 FLUSH。QEMU 的
IDE/AHCI 模型强制 512 字节逻辑扇区，AHCI 4096 字节路径只有共享状态机宿主覆盖，仍需
真机确认。完整含构建回归见本节后续记录。

## P0 跨进程命名空间与显式恢复（本地完整通过）

目录、RAMFS、路径解析、服务端句柄与磁盘投影现驻留独立 Fs。Root 通过认证、有界的
控制通道、128 槽 generation 映射与后端回调访问；事务卷与更新状态机继续只在 Persist。
磁盘卸载保留 Fs 与 RAM/管道，显式恢复先确认旧进程死亡，再清理已记账描述并重建易失树。
账户、会话、信任与持久化 TRYING 保持；易失 RAM 内容不跨 Fs 死亡保留，应用旧引用失效。

Root 持久化客户端包围实际 DIRTY 事务，未知完成保留 DIRTY 并失败关闭，不能自动重试
写入或重新运行包。一般持久化服务恢复仍属 P1。Fs 离线时 shell 保持，bundle 的
`/dev/console` 可使用绑定实际 PID、单个只写句柄和有界输出的 Root 应急控制台；它不授予
目录、读取或复制能力，普通账户管理门保持。

含初始构建、源码冻结的完整 `tools/test.py` 通过（3400.97 秒、退出码 0），保留全部
既有宿主、集成与真实访客门禁。新五组生产宿主分别为 5506/30/29/2638/48065 项，
持久化与 DIRTY 13867 项、应急控制台实际 SDK 33016 项，ABI 九组与 ELF 归属四组通过。
专项 293.79 秒、8 VM；完整套件同样覆盖两种传输、六次真实 Fs 死亡，旧 Root/应用引用、
DIRTY 排空拒绝、TRYING 全事务区/包/撤销字节保持、账户/会话、降级 shell/bundle 和恢复。

ABI 只明确新增 44 个私有控制/回调常量，旧 602 项无删改，当前 646 项；参考与采集摘要
均为 8524e87e35c9c5e3c29ae9b0b652a75333bafeb7dd0508d164b5754ea7cfba74。
ABI 三种真实编译漂移负例保留。七项运行产物与结果逐一相符，默认三密钥保持。
实际 ELF：Root RW 1454200 字节（迁移前 1602928），Fs RW 1222640，Fs 页对齐装载
1257472，低于 1280 KiB 暂存上限；Root 不包含命名空间表、磁盘解析或事务引擎。

完整证明 `.cache/namespace-rpc-full-proof-20261112.json`，结果
`build/namespace-rpc-verified-test-results-20261112.json`，日志
`build/namespace-rpc-full-20261112.log`。发布门与实际 ZIP 离线检查另存
`.cache/namespace-rpc-release-proof-20261112.json`；新 head 的 Windows/Linux 托管检查
独立核对，不能沿用 4ce3c44 的四项绿色。该切片不代表 P0 或整个操作系统完成；后续继续
账户/会话与应用装载策略分层、P1 可靠性和路线图剩余项，保留作者 M7。

## P0 迁移前置：持久化元数据与无恢复副作用重投影（本地完整通过）

从已推送 `7c2e520` 接续。新增只读 OP_PERSIST_NOTES_SIZE=103，查询已在线卷的笔记大小；
真实接收发送者和完整回复格式独立校验。空命名空间重投影不重复 MOUNT、不同步信任或提交
回退；`persist` 原管理诊断额外显示 RPC 元数据。当前仍未把目录/RAMFS 迁到独立 Fs。

13847 项实际事务/持久化与客户端/服务端宿主检查已过：用签名包进入真实 TRYING，验证卷、
银行字节、generation、暂存/导出缓存与撤销集合保持，旧 MOUNT 的对照确实回退 TRYING；
一千次空树发布、占用拒绝和坏头部/发送者/能力/长度拒绝保留状态。含初始构建专项已通过
（92.39 秒）：9 组 ABI、legacy/modern 两次真实访客，覆盖 PENDING/STABLE 长度、撤销、
离线与重挂载，逐字节比较只读查询不改盘；TRYING 仍是宿主证据。含初始构建的完整
`tools/test.py` 已通过（4373.12 秒、退出码 0）；全部既有回归保留。ABI 只审阅新增
常量 103，前 601 项无删改，当前 602 项，参考/采集摘要均为 f6e706886e944bed60057327b2d0a849f29fb652c7b40944ac7b6b9f59c93ca0。

冻结证明 `.cache/persist-metadata-full-proof-20261112.json`，结果
`build/persist-metadata-verified-test-results-20261112.json`，日志
`build/persist-metadata-full-20261112.log`；七项产物逐一相符、默认三密钥保持。发布门与
实际 ZIP 的证明保存到 `.cache/persist-metadata-release-proof-20261112.json`；新 head 的
托管检查单独核对，不能沿用 7c2e520 的四项绿色。独立 Fs/Root 生命周期仍未接入。

## P0 迁移前置修复：投影 SDK 与返回宽度（本地完整通过）

从已推送 `6b627d6` 接续。复现 Windows 宿主将合法 UINT32_MAX seek 返回为 -1，以及 SDK 将服务端已有类型 6 判为坏回复的两处问题；基线证明 `.cache/projection-width-baseline-20261112.json`。命名空间/分发器状态改为显式 int64_t，SDK 命名并接受 SF_TYPE_PROJECTION=6，保留其他类型、32 字节元数据、原操作号和目录只读授权。

9130 项边界/一千个独立 32 位位置检查通过；7 组相关宿主与含初始构建的 legacy/modern 两 VM 专项通过（80.28 秒）。真实应用验证 stat、完整位置返回、dup 共享偏移、EOF、越界拒绝后状态保持和无环境根，磁盘字节保持；证明 `.cache/projection-focused-proof-20261112.json`。ABI 明确审阅只增加 constant.SF_TYPE_PROJECTION=6，旧 600 项无删改，当前 601 项；审阅证明 `.cache/projection-abi-review-20261112.json`。

冻结源码的完整 `tools/test.py` 含初始构建通过（4308.43 秒、退出码 0），结果 `build/projection-verified-test-results-20261112.json`，日志 `build/projection-full-20261112.log`，证明 `.cache/projection-full-proof-20261112.json`。601 项参考/采集摘要均为 c12490bbacbfa2e976c7f5d30d2c3a27cf7e0ba2356d6370fb912312b1806781，七项产物一致、默认三密钥恢复，测试进程已退出。发布门/最终 ZIP 证明见 `.cache/projection-release-proof-20261112.json`；新 head 托管检查独立核对。

发布门、实际 ZIP 的 CRC/42 项条目/七项产物摘要和 14 项解压离线工具检查通过；文档定稿后重新打包复核最终副本。后续 Linux workflow/docs 的单独修正不改变运行时代码，完整证明和 CI 来源差异审计分别保留。

前一 6b627d6 的两项 Windows 托管已成功，Linux 两项因依赖仓库 DNS 失败在测试开始前耗尽 30 分钟后取消。运行时 4b6835a 与单独的 Linux workflow/docs 修正 7c2e520 均已正常推送 PR #16；7c2e520 的四项 Windows/Linux push/PR 托管检查现已逐项核对成功，证明 `.cache/projection-hosted-proof-20261112.json`。此结果不代替后续元数据草稿的新 head 检查。恢复状态见 `.cache/progress-live.json`。

此修复不表示命名空间已迁入独立 Fs。后续 RPC 控制器/客户端和 Root 后端代理仍是未接入运行时的单独草稿，不沿用任何旧完整证明。

## P0 后续：重启句柄映射（本地完整验证通过）

已核对 `518470d` / [PR #16](https://github.com/fwqfzqaz/SpiritFoxOS/pull/16) 最新四项 Windows/Linux 托管检查均成功，证明 `.cache/ns-state-hosted-proof-20261111.json`。作者 main 仍为 `03ba91e`，没有覆盖作者的新提交。

本轮新增管理器私有的 128 槽客户端句柄映射，服务代次变化时丢弃绑定并保留客户端 generation，阻止重启后的同整数服务端句柄被旧引用命中。502975 项映射检查与 24996 项真实 namespace 状态重建检查已通过，含一千次重启、同整数复用、双端交接和 dup 共享偏移；已加入统一宿主驱动及发布门。

恢复后的完整 `tools/test.py` 含初始构建全部通过（4020.54 秒、退出码 0），日志 `build/ns-handles-full-20261111.log`，结果 `build/ns-handles-verified-test-results-20261111.json`，冻结源码证明 `.cache/ns-handles-full-proof-20261111.json`。600 项 ABI 与七项运行产物保持 `518470d` 的摘要，默认三密钥策略保持；测试监督进程已退出并释放保持运行请求。发布门/实际 ZIP 结果记录于 `.cache/ns-handles-release-proof-20261111.json`，新提交的托管 Windows/Linux 检查须独立核对，不沿用旧 head。进程与下一恢复点见 `.cache/progress-live.json`。

发布门及实际 ZIP 的 CRC、42 项条目/七项产物摘要和 14 项解压离线工具检查已通过；文档定稿后重新打包复核最终副本。当前原型仍使用进程内命名空间，不能把这些结果写成独立服务恢复或真实硬件证明。

北京时间 22:29 实际账户额度已刷新，短期 99%、长期 100%，满足恢复门槛，quota_paused=false；已恢复五分钟自动续做。此前因额度接口不可用而中断的日志保留为 `build/ns-handles-interrupted-quota-20261111.log`，不计通过；新一轮从初始构建重新执行。下方历史暂停段落仅记录当时状态。

映射尚未接入运行中的 sf-init，也没有新 IPC/共享 ABI、包格式或盘格式；600 项目录保持。目录/RAMFS/路径解析仍在 sf-init。下一步仍是认证 RPC、后端回调与独立于磁盘挂载的 Fs 生命周期；必须补真实进程死亡、重启、排空和旧引用失效验证后才可宣称完成 P0。恢复时不可用 `persist_mount` 重建持久化节点，因为它会回退未确认试运行；需先实现只读元数据/投影恢复路径。

## P0 命名空间写入边界（2026-11-10 至 11，本地完整通过）

### 后续验证通过：命名空间状态表示边界

当前基于已推送的 `98159ed` / [PR #16](https://github.com/fwqfzqaz/SpiritFoxOS/pull/16) 继续。该 head 的四项 Windows/Linux 托管检查均已成功，证明 `.cache/ns-pr16-hosted-proof-20261111.json`；新提交仍独立核对。前轮 ZIP、完整证明和七项产物已保存在 `.cache/checkpoints/namespace-pr16-local-98159ed-20261111.zip`，不作为新草稿的通过证明。

节点/描述/句柄布局已移到服务私有头文件；sf-init 使用稳定实例指针、公有头不暴露对象大小，14 个白盒宿主夹具显式包含私有布局。22 项公有 API 检查、7 组真实编译边界检查和全部 15 组命名空间专项已通过（22.12 秒）。冻结源码的完整含初始构建回归通过（4237.72 秒、退出码 0），日志 `build/ns-state-full-20261111.log`，结果 `build/ns-state-verified-test-results-20261111.json`，证明 `.cache/ns-state-full-proof-20261111.json`；600 项 ABI 不变，七项产物相符。sf-init RW 为 1,602,928 B / 2 MiB（剩余 23.6%），服务状态仍在同一地址空间，未宣称进程迁移或显著 RW 收缩完成。测试进程已退出并释放保持运行请求；现场 `.cache/progress-live.json`。本次发布门、真实 ZIP 的 CRC/42 项条目/七项产物摘要与 14 项解压离线检查已通过，证明 .cache/ns-state-release-proof-20261111.json；文档定稿后重新打包复核。新提交的托管结果不沿用 98159ed。

### 首个写入边界切片（98159ed）

- 用户明确恢复剩余开发；工作区 `E:\SpiritFoxOS`，分支 `codex/namespace-service-20261110`，作者基线 `main 03ba91e`。PR #15 已合并，该 main 的 Windows/Linux 托管检查均成功；保留作者 M7、GUI、网络和后续修复。下方 CI 修复及历史暂停仅描述此前轮次，已由本次继续指示撤销；额度监测 `spiritfoxos-2` 已恢复 ACTIVE。
- 接续 v0.3 P0：将 `/disk` 和 `/persist` 节点发布收拢到命名空间内部，最多 128 项声明预检后原子发布，失败保留完整旧状态；管理器目录句柄交接验证所有者、generation 和目标身份，保持共享描述/偏移/租约。init、storage 与 persist 客户端不再直接读写命名空间节点/句柄/描述表或后端字段。
- 本切片仍在 sf-init 的地址空间运行，尚未完成目录、RAMFS 与路径解析迁入 sf-fs，也未宣称 RW 显著收缩。下一步是认证有界客户端及后端代理，再补服务死亡、重启和旧引用失效回归。详见 [NAMESPACE](../architecture/NAMESPACE.md)。共享消息/ABI、包格式和盘格式保持；新增 C 接口仅用于受信任服务内部。
- 第一次完整回归在通过网络、图形和普通持久化后，因 E 盘仅剩 8 MiB、QEMU 无法创建临时磁盘而在 IOMMU 启动前失败（2678.41 秒），不计为通过。仅清理本工作区两个可重新生成的 Zig 缓存目录，保留源码、工具链、密钥、产物与验证日志后重新执行完整套件；清理证明 `.cache/ns-cache-cleanup-20261110.json`，原失败日志 `build/ns-full-20261110-diskfull.log`。
- 本轮冻结源码的 `tools/test.py` 完整回归通过（含初始构建，3130.52 秒、退出码 0），日志 `build/ns-full-20261110.log`，结果 `build/ns-verified-test-results-20261110.json`，证明 `.cache/ns-full-proof-20261110.json`。新增 256 项挂载/交接检查、8 组宿主计时检查全部通过；14 组命名空间专项和 3 个 VM 专项保留。600 项 ABI 与作者基线一致，摘要 `f782093543486057b7cfa6567049a27723c72bdf65405bf01551a7e80b7d4b02`；七项运行产物逐项相符。sf-init RW 仍为 1,604,408 B / 2 MiB（剩余 23.5%），未宣称进程迁移或 RW 收缩完成。
- 后续两轮分别在持久化 VM 启动和 modern 文件探针等待时超时，均保留为失败；宿主工具出现长时间中断，日志中的客户机后续仍有输出，不能据此认定客户机断言通过或确证休眠原因。通用串口轮询新增显式宿主调度间隔预算，保留客户机无应答拒绝；8 组确定性测试已通过，细则见 [CI](../quality/CI.md)。本地测试监督进程只在当前验证期间请求系统保持运行，退出后释放，电源方案保持原值。以上失败均不计为通过；修正宿主轮询预算后的新完整证明已生成，全部原客户机断言保留。测试监督进程退出后，保持运行请求已释放（`.cache/ns-awake-release-20261111.json`）。

首个写入边界切片的发布门和真实 ZIP 的 CRC、42 项条目/七项产物摘要及 14 项解压离线检查已通过，证明 `.cache/ns-release-proof-20261111.json`。文档定稿后重新打包核对最终副本；新提交 Windows/Linux 托管 CI 独立核对。可恢复现场 `.cache/progress-live.json`；本地测试树已退出。额度允许时继续 P0 下一有界事项，不以本轮完成代替整个目标完成。

## Windows/Linux CI 修复（2026-11-08）

- 基线为作者 `main` 的 `49434cf`，工作分支 `codex/ci-repair-20261108`；保留作者已合并的 M7 和后续运行时成果。本次仅处理 CI、跨平台构建/测试与文档，不恢复其余开发；额度自动任务保持 PAUSED。
- 修复 Linux UEFI 缺少 Rust Windows GNU 目标、Windows Rust/Zig 栈探测符号重复、账户配置默认编码、Core 宿主夹具缺少图形依赖和 LLP64 测试比较；网络 IRQ 观察放到延迟 UDP RX 后，GUI 测试使用回环 TCP QMP 和 LF 串口命令。运行时代码、共享 ABI 头文件与包/盘格式未改写。
- 两个工作流的完整 YAML、目标列表、命令和排错已写入 [CI 配置](../quality/CI.md)，并逐字核对示例与实际文件；Windows 完整套件预算为 90 分钟，Linux 宿主套件为 30 分钟。
- 已验证：实际 DLL 重现原重复符号，适配后 DLL 链接、SHA-256 向量与 32 KiB 栈探测执行通过；5 组真实 COFF 归档专项、宿主/集成测试通过。网络两种配置连续复测通过，GUI 交互、5 张截图/23 项像素断言通过；后续 IOMMU/SMP/安全/目录/会话/截断/撤销/旧事务兼容专项 885.43 秒通过。
- 最终统一完整回归已通过（包含初始构建），实际 3150.79 秒，退出码 0；日志 `build/ci-final-full-20261108.log`，结果 `build/ci-verified-test-results-20261108.json`，证明 `.cache/ci-full-proof-20261108.json`。600 项 ABI 与作者基线保持；默认策略恢复为原三密钥，七项运行产物摘要相符。此前失败或额度中断的尝试均不计为通过。
- 发布门及真实 ZIP 的 CRC、全部条目/七项运行产物摘要、14 项空 PATH 离线工具检查通过。文档定稿后重新打包并独立核对，最终证明 `.cache/ci-release-proof-20261108.json`；不在包内文档嵌入包自身摘要。
- 本轮边界：正常提交推送与 PR，按新提交独立核对 Windows 全套及 Linux 宿主检查；本地通过不能代替托管通过。交付后停止本轮工作，其余开发与额度自动任务保持 PAUSED；不自行合并 PR。

## 当前状态（2026-11-07）

- 工作区：`/home/fwqfzqaz/work/SpiritFoxOS`；主分支 `main`；origin `https://github.com/fwqfzqaz/SpiritFoxOS.git`。
- 已完成：M0–M7 纵向切片（含网络、账户会话、SMP/线程、有界导入与 POSIX 子集）；具体能力与剩余项见 [STATUS](STATUS.md)。
- 下一阶段：`v0.3` 模块化收尾与运行时加固，P0 为 `sf-init` 剩余拆分，目标、优先级与验收条件见 [ROADMAP](ROADMAP.md)。
- 本轮文档整理：合并同类架构文档、删除失效指针与已完成临时规格、重写 [文档索引](../README.md)；`docs/specs/` 中 SMP/线程/配额与 `sf-persist` 拆分的结论已并入 [SCHEDULING](../architecture/SCHEDULING.md)、[PERSISTENCE](../architecture/PERSISTENCE.md) 与本文。
- 协作规则：提交、推送与 PR 门禁见 [CONTRIBUTING](../../CONTRIBUTING.md)；项目以 GPL-3.0-only 发布，见 [LICENSE](../../LICENSE)。

## 历史轮次（2026-10-31 至 2026-11-01）

> 以下工作区、分支与运行状态均为当时记录，不代表当前状态。

- 工作区：`E:\SpiritFoxOS`；分支 `codex/requirements-followup-20261031`；origin `https://github.com/fwqfzqaz/SpiritFoxOS.git`。
- 本轮目标：IPC复制计量已完整验证推送1a7dc5c / PR #14；接续M1任务槽复用时的内核栈字节清理。
- status: user_paused_after_kstack_validation
- round_complete: false
- continuous_work: false
- quota_paused: false
- user_paused: true
- pause_reason: user requested finish current round then stop
- 自动任务：spiritfoxos-2已PAUSED；用户要求只收尾当前内核栈清理轮次后停止，未经再次明确继续不自动恢复。
- 基线：作者已把 PR #13 合并为 main 9acc42e，其树与已通过四项 CI 的 031e360 相同；工作分支已正常合入该 merge，验证树与定位读取已测 5d7fc5a 完全一致。原始设计和 M7 保持。
- 新需求核对：已检查远端各分支、库内文档、全部独立 Issue（无）、近期 PR/评论、发布和讨论入口，未定位独立的新需求说明；继续已有授权且不依赖该说明的非 M7 工作。以实际 Git/API 提交为准，避免使用旧网页缓存。证据 `.cache/github-requirements-evidence-20261031.json`。
- 已推送 M0 首轮：`ab085f9` / PR #13，独立 native-source-v1 schema、无密钥离线命令及可选严格源约定，兼容作者 APP 能力/内存约束；12 组专项、含构建 host-only 76.11 秒通过。该 head 四项 Windows/Linux 已成功，证明 `.cache/manifest-round-hosted-proof-20261031.json`。
- 已推送 M0 后续：`789581f` / PR #13，真实编译共享头文件探针，采集首轮 549 项编号/大小/对齐/成员偏移/宽度/标量种类；9 组专项含三类真实临时头文件漂移。该 head 四项 Windows/Linux 已成功，证明 `.cache/abi-round-hosted-proof-20261031.json`。
- M0 后续验证：含初始构建 host-only 75.08 秒通过，原 25 个 C 测试及 51 组 Python 用例保留；日志 `build/abi-inventory-host-full-20261031.log`、`build/abi-snapshot-final-20261031.log`，结果 `build/abi-inventory-host-20261031-results.json`。当前 DUP 轮次的完整验证见下节，不能沿用此旧结果。
- 已交付 M0 摘要：七项产品摘要当时与作者基线相同，549 项 ABI 参考/采集为 `2036cab366d18b535cd005430eec23cd7c4acc3ee1a11b8663c0e1fda417bf24`。DUP 已提交 be5bda1，ABI 为 550 项，完整本地验证和发布门已通过。
- 进程：本轮完整回归以0退出，无存活本地测试/VM；只核对本轮发布与托管检查。
- 当前完整验证：内核栈复用清理含初始构建完整1268.57秒/168VM、10022项创建/上下文检查通过；583项ABI保持，七项产物相符。
- 下一步：本轮发布门/ZIP14项离线验证、正常推送并核对新HEAD Windows/Linux；随后等待用户指示，不开始新开发，自动任务PAUSED。

## 账户与多用户会话（2026-11-07）

用户要求解决“无用户会话、无多用户”问题。新增构建期账户表 `config/accounts.txt` → `build/accounts_table.h`（1–8 条、唯一 uid-0 root、确定性盐 + 256 轮 SHA-256，明文不入镜像），运行期 `services/accounts.c` 严格解析并由签名 sf-init 加载。`services/session.c` 提供四个有界控制台会话，启动自动建立 root 会话以保持旧 `fox> ` 与全部 root 命令；新增 `login/logout/whoami/users/sessions`，口令可隐藏输入，登出后附着最高剩余槽位，无会话时仅接受会话命令。

命名空间节点新增所有者 uid/gid 与九位模式：非 root 打开按属主/同组/其他检查目标权限并逐层要求目录 execute，创建/删除要求父目录写+执行；`/home/<name>` 为 0700、`/tmp` 为 0777（无 sticky）、`/dev/console` 与 `/run/pipe` 为 0666。应用文件 RPC 由真实发送者 PID 映射 `Child.uid/gid`，服务端 `sf_file_dispatch_as` 强制检查；会话 owner 使用 `0x80000000|id` 与 PID 句柄空间分离。`run installed` 与 persist/install/trust/mount/stop/start/测试类管理命令仅 root 会话可用。未改动内核 ABI，未引入新组件。

验证：`test_accounts.c` 33 项、`test_sessions.c` 25 项、`test_ns_identity.c` 42 项宿主断言通过；`python3 tools/build.py` 与 `tools/test.py --skip-build --host-only` 通过；新增 `tests/qemu/qemu_user_test.py` 在 legacy/modern 各启动一次真实 VM 并覆盖登录、隔离、管理门、槽位上限、登出重附着、无会话控制台与持久盘字节不变，已通过；`qemu_test.py`（help 标记改为 `help | login`）与 `qemu_stat_test.py` 回归通过。完整 QEMU 清单逐项执行，全部通过；连续 TCG 负载下 environment/persist/net --disk 各出现一次计时敏感超时或 `SF_COMMIT_UNCERTAIN`，单独重跑均通过。sf-init RW 1,604,392 B / 2 MiB。托管 CI 需按当前提交另行核对。格式与限制见 `docs/architecture/SESSIONS.md`。

## 同所有者文件句柄复制（2026-10-31）

OP_DUP=25 / sf_file_dup 通过现有描述引用实现同所有者复制，保留权限、共享游标和最后引用回收；关闭默认根后显式目录副本仍可使用，但 OP_ROOT 不会重新授予根。挂载、管道 EOF、控制台、回收与槽位耗尽语义由真实 namespace/file_rpc 宿主组合验证。畸形成功回复会停止客户端；不确定超时可能保留引用至进程回收，不提供跨进程转移或取消。

完整含初始构建回归 1107.92 秒、158 VM 通过；复制复用现有 legacy/modern 两次客户端 VM，没有为复制额外增加启动。全部既有 CPU/能力/服务/签名/设备/更新/旧事务兼容测试通过，七项交付摘要与本轮验证产物逐项相同。ABI 参考及采集均为 408e6cbdcf7ccf50eb900b7e06401280812c8bf823eca2ce7510dc0d575fd7ab。当前本地通过，托管 CI 按新提交另行核对。


## 随 IPC 的能力转移与派生树撤销（2026-11-07）

M1 前置项之一。`SfMessage.cap_count=1` 时 `handle` 指定要转移的能力，内核要求发送方持有 `RIGHT_DELEGATE`，接收方在 RECV 时安装同权新句柄；阻塞直递与队列交付共用安装路径，发送后端点撤销或重生则在交付时按 `SF_REVOKED` 清空能力。每个能力新增父 PID、槽位和 generation 锚点；`SYS_CAP_REVOKE` 对端点所有者仍回收整条端点，对其他持有者只撤销自己这一支及其后代，父能力与同层兄弟保持。新增 `sf_ep_create`/`sf_cap_close`/`sf_cap_derive`/`sf_cap_revoke`/`sf_send_cap` 内联封装，不改变公开结构布局。宿主 IPC 断言 40908→40950，覆盖跨任务转移、子树级联、兄弟/父保持、非委派拒绝、接收方槽耗尽与 cap_count 上界；新增 `captree.sfk` 在 legacy 与 VT-d/modern 两次真实 VM 验证队列交付、同权新句柄、整端点撤销后派生链失效。

## 文件 RPC 通道与生命周期 RPC（2026-11-07）

`fs_ep` 成为应用文件 RPC 的独立通道：应用仍从 `SfBootArgs.manager` 取得它，但 `manager_ep` 不再承载文件请求，普通应用没有管理端点。`serve_once` 只从 `fs_ep` 接收，回复仍走每个 Child 的私有回复端点，因此后续把文件分发放进独立 sf-fs 进程不需要改应用 SDK 或 BootArgs。cap-limit/cancel 引导测试同步改用 `fs_ep`，验证同一请求编号在同一队列中的撤回语义不变。

新增 `services/lifecycle_rpc.c` 与 `include/lifecycle_rpc.h`：在 `manager_ep`/`manager_reply` 上以 `SfMessage` 分发状态、列表、启动、准备、取消、停止、卸载与资源租约操作。调用者身份取自内核填写的真实发送者，当前仅根进程可调用；非根按 `SF_DENIED` 拒绝且不回填槽位信息。分发层只做消息头校验、身份检查和 `manager.c` 状态机调用，不复制状态转换。宿主 `test_lifecycle_rpc` 覆盖非法头、未知操作、越界槽、重复启动不改变状态、准备/取消/带租约停止、卸载和租约非负记账；引导阶段以根身份自调用验证真实 IPC、回复端点与状态返回值，输出 `LIFECYCLE RPC TEST PASSED`。

## sf-persist.sfmod 拆分（2026-11-07）

持久化整体迁入独立地址空间：`services/persistence.c`、`txn.c`、`update.c`、`version.c` 与约 296 KiB
的 `SfTxn volume` 只链接进 `sf-persist.sfmod`；`sf-init` 新增 `services/persist_client.c`，删除本地
事务卷。`sf-init` 用 `SYS_CAP_DERIVE` 派生 `SEND|DELEGATE` 与 `RECV|DELEGATE` 两枚块端点能力并随
ATTACH 消息转移，原句柄保留给 readfs、写测试、`stop disk` 与 DMA 探测；`sf-virtio-blk` 改为以持有
服务端点能力作为授权，不再检查发送方 PID。

新增 15 个有界持久化操作码（attach/mount/read/write/truncate/stage/install/begin/finish/revoke/
status/package/preview/revoked/driver-down），数据按 256 字节分块；`ATTACH_REPLY` 的容量经 `offset`
传递（`handle` 已被内核占用为能力字段）。`/persist` 与 `/persist/notes` 投影改为客户端 external
钩子，dirty 租约仍由 sf-init 维护，`DRIVER_DOWN`/重新 ATTACH 覆盖 stop/start/unmount/mount 与
crash/dma 测试。挂载后用 `OP_PERSIST_REVOKED` 把撤销集合同步回 sf-init 的本地信任状态。

装载暂存区由 256 KiB 扩为 512 KiB。构建输出 sf-persist RW 349496 字节、sf-init RW 818656 字节，
均低于 2 MiB 映像上限且预算门通过。回归中发现并修复三个客户端/服务端问题：分块包导出必须逐块复制
（否则大包只写入首块，残留旧缓冲导致 `SF_BAD_FORMAT`），外部写入必须返回实际字节数（否则
命名空间节点 `size` 不更新，`stat`/`fileprobe` 失败），以及 sf-persist 回复时复用接收到的消息头
（`cap_count=1` 会让每次 ATTACH 把驱动能力反向转移进 sf-init，能力槽按每次挂载 2 个泄漏，
最终 `SYS_EP_CREATE` 返回 `SF_NO_SPACE`）；服务端回复前清零 `cap_count`，能力转移 ABI 不变。
磁盘格式、双银行提交顺序、A/B 槽、版本策略与故障注入语义均未改变。

## sf-fs.sfmod 与 SFRFS2（2026-11-07）

磁盘格式层与文件服务迁入独立地址空间 `org.spiritfox.fs.disk`：`services/fs_format.c` 负责探测与
SFRFS1/SFRFS2 解析，`services/fs_main.c` 提供挂载、条目、查找、分块读取和退出操作。`sf-readfs`
只链接进该模块，sf-init 不再持有解析器。

驱动回复仍只由 sf-init 接收，避免与持久化拆分后的回复路由产生并发接收者。sf-init 派生并转移
块代理端点的 `SEND|DELEGATE` 与 `RECV|DELEGATE` 能力，sf-fs 用 `OP_FS_BLOCK_READ` 请求 256 字节
半块，`serve_once` 与 `fs_wait_reply` 内的代理校验发送者 PID、请求编号、长度、模式与偏移后回复。
模块挂载时逐个校验文件摘要；服务端回复前清零 `cap_count`/`deadline_ns`，避免能力反向转移和
长校验被 3 秒请求截止时间拒绝。

新增 SFRFS2：与 SFRFS1 共享 512 字节头、128 字节条目和目录表 SHA-256，magic 为 `SFRFS2\0\0`，
允许 0–48 个条目、空文件、嵌套目录路径、单文件 ≤1 MiB、镜像 ≤32 MiB；SFRFS1 保持 1–16 条目、
每文件 ≤128 KiB、镜像 ≤8 MiB 且拒绝空文件。`tools/package/mkreadfs.py --format 2` 生成新镜像，
构建同时输出 `build/storage.img` 与 `build/storage-v2.img`。

模块常驻 1 MiB 文件校验缓冲使映像超过旧暂存区，sf-init 装载暂存区由 512 KiB 扩为 1280 KiB，
仍在 2 MiB 可写段预算内（sf-fs RW 1058112 字节，预算门通过）。`tests/integration/test_readfs.py`
新增自动探测、SFRFS2 构建器上限、空文件/嵌套目录和损坏/越界/重叠/未排序/文件作为父目录的宿主
用例；`tests/qemu/qemu_test.py --storage v2` 断言 `[STORAGE] format 2` 并复用全部磁盘命令。
本轮构建、host-only、默认 QEMU 与 v2 QEMU 均通过。

## 已完成

1. Core 0：隔离页表、异常、单核抢占、能力端点、队列与超时、任务回收。
2. 用户态模块管理、依赖与资源门控、忙停止取消、新旧实例并存。
3. 用户态内存命名空间、文件、管道、控制台、串口 shell。
4. 确定性 CBOR、SHA-256/Ed25519 包工具；独立 native 运行时验证装载计划；hello 与故障测试应用。
5. `python3 tools/test.py` 已完整通过：116 条 C 服务断言、8 组包测试与 1500 次固定种子变异、128/256/512 MiB QEMU 启动及 shell 回归。
6. README、实际实现边界、测试记录、后续路线均在工作区内；Windows CI 定义已加入，本地通过不代表托管 CI 已运行。
7. M5：独立用户态 virtio-blk、PCI/端口与固定 DMA 页授权、SFRFS1 只读磁盘、`/disk` 挂载与引用、从盘运行签名模块和应用、磁盘快照上传至 native 运行时。
8. M5 完整测试通过：151 条 C 断言、13 组 Python 测试（2000 次固定种子变异）、128/256/512 MiB 正常 VM 与六种存储失败 VM，共九组。盘文件前后摘要不变；测试结果含发布镜像摘要。
9. 驱动进程死亡会执行设备复位；旧进程释放后仍存活时禁止新 DMA 拥有者，地址空间销毁后才允许接管。M5 阶段没有 IOMMU；现在增加下述受限 Q35 支持，无 DMAR 时仍为可信模式。
10. M6 有界持久化：显式写授权和范围、实际 virtio OUT/FLUSH、双银行提交/恢复、`/persist/notes`、签名应用 A/B 安装与每次运行重验。写/flush 失败停止该卷读写，重挂载或重启恢复。
11. 最终 `python3 tools/test.py` 完整通过（70.11 秒）：151 条基础/存储 C 断言、事务 C 测试、14 组 Python 测试与 2000 次固定种子变异、261 个操作边界 × 三种故障模式、十八次 VM 启动。验证笔记/包重启、坏签名拒绝、损坏回退、实际写与 flush EIO、银行写入中段终止 VM 后恢复。原始构建盘及只读底区保持不变。
12. 上一轮持久化交付为 `820208d`，发布包是 `SpiritFoxOS-M6.zip`；以下为当前最新结果。
13. 本轮：UEFI 交付 ACPI，Core 0 有界验证 DMAR、只为一个 BDF 映射固定 DMA arena、同步 context/IOTLB 失效、内核寄存器 MMIO 隔离。modern virtio PCI 协商 ACCESS_PLATFORM，拒绝隔离模式中的 legacy 旁路；实际越界 DMA 读写触发硬件记录，保护页不变，驱动终止且新拥有者被内核拒绝。
14. 最终 `python3 tools/test.py --skip-build` 完整通过（125.49 秒；此前已用最终源码重新构建）：151 条基础/存储 C 断言、229 条 IOMMU C 检查、事务 C 故障测试、14 组 Python 测试、33 次 VM 启动。包含 legacy/modern 两种正常存储、真实 DMA 读写负例、重复 DMAR 与 legacy 拒绝、两轮九次持久化恢复。结果 `build/test-results.json` 含精确 EFI/盘/公钥摘要。
15. 上一轮发布包为 `build/SpiritFoxOS-M6-IOMMU.zip`，通过打包门检查精确镜像摘要；格式与限制见 `docs/architecture/IOMMU.md`。
16. 本轮：160 字节规范更新状态绑定应用身份与包摘要；备用包和 PENDING 原子提交，先持久化 TRYING 再执行，按时退出 0 后确认；页故障、非零退出、超时、装载失败与中断后回退已确认槽。待更新时拒绝覆盖，首装失败回到未安装，旧单字节记录经签名认证迁移。回退只影响应用选择器，不撤销外部副作用。
17. 完整测试通过：151 条基础/存储 C 断言、229 条 IOMMU 检查、783 个原事务故障场景、3132 个更新阶段故障场景及规范状态检查、14 组 Python 测试与 2000 次变异、61 次 VM 启动。legacy 与 VT-d/modern 都覆盖真实故障/超时、试运行终止、开始/恢复/确认写 EIO、身份/摘要/签名拒绝及旧格式兼容。结果 `build/test-results.json` 记录精确镜像摘要与完整更新标记。
18. 更新阶段发布包为 `build/SpiritFoxOS-M6-Updates.zip`；当前同名包已更新为下述版本策略成果。协议与限制见 `docs/architecture/PERSISTENCE.md`。
19. 本轮：已确认包的签名 `major.minor.patch` 形成软件版本下限；拒绝降级及同版本换包，精确重装不写盘并返回 UNCHANGED。候选失败/中断不提高下限，健康确认事务成功后才与已确认包一起更新。既有 160 字节格式保留，旧待更新记录在执行时也重新校验版本；`persist` 显示经认证的版本策略。
20. 最终完整验证通过：151 条基础/存储 C 断言、229 条 IOMMU 检查、4069 条版本策略检查、783 个事务故障及 3132 个更新故障场景、14 组 Python 测试、75 次 VM 启动。legacy 与 VT-d/modern 均覆盖降级、同版本换包、幂等安装字节不变、签名正确的非法版本、失败后版本下限保留、确认后重启、旧 PENDING 策略拒绝及全部已有恢复测试。
21. 当前发布包仍为 `build/SpiritFoxOS-M6-Updates.zip`；打包门新增要求完整版本宿主/VM 标记，并校验精确镜像摘要。软件下限不能抵御旧磁盘回放；损坏后恢复旧银行快照时以下层完整快照为准，不宣称 TPM/可信单调计数。
22. 本轮审查：修复驱动 MMIO 被当作系统调用 RAM 缓冲、CAP_CLOSE 泄漏全局端点、死亡驱动的持久化缓存准入、退出 -7 与活任务状态混淆，以及死亡任务槽复用后错误拒绝驱动停止。另补写 LBA 回绕边界、挂载失败发布顺序、退休能力槽和返回用户态 RSP 检查。具体影响与已声明限制见 `docs/quality/SECURITY.md`。
23. 当前完整测试新增 950 条内核宿主检查与两个可写盘 VM，77 次启动全部通过；既有 151 条基础/存储断言、229 条 IOMMU、4069 条版本检查、783/3132 个事务/更新故障场景及 14 组 Python 测试继续通过。原始盘保持不变，安全发布标记和精确镜像摘要纳入打包门，发布包继续为 `build/SpiritFoxOS-M6-Updates.zip`。
24. M3：目录句柄 openat、OPEN_DIRECTORY 类型限制、父权限衰减、规范相对路径及显式 runat 只读委派。应用必须经签名清单声明 namespace.read，并由 shell 选择目录；默认 run 没有文件根。通过真实 IPC 获得目录、列举和读取，父关闭不撤销子文件，退出/故障/超时回收全部引用。协议与限制见 `docs/architecture/NAMESPACE.md`。
25. 最终完整测试通过（320.67 秒）：108 条新增 openat 检查、签名请求能力第十组包测试、legacy/modern 两个新增 VM，实际总数 79。连续 40 次进程遗留文件仍可卸载，故障/超时后恢复；持久化只读授权不改盘，设备失效后也不能读取缓存。全部原有回归通过，发布门增加 openat 标记要求，发布包仍为 `build/SpiritFoxOS-M6-Updates.zip`。
26. M3/M6：统一文件句柄 truncate 与 RPC，RAMFS 和持久笔记支持缩短/清空/补零扩展，保持打开偏移；旧偏移写入会补零空洞。只读目录派生文件不能截断。笔记使用原双银行格式，同长度不写盘、不提高 generation；写/flush 错误关闭卷但仍释放 dirty 引用，应用槽与更新选择器不变。
27. 最终完整验证通过（386.03 秒）：83 条截断检查、3132 个新增故障场景、legacy/modern 各八次新增 VM，实际总数 95；原有全部内核、目录、包、版本、IOMMU、事务/更新回归继续通过。语义与边界在 `docs/architecture/NAMESPACE.md`，发布门要求本轮标记和精确镜像摘要；发布包仍为 `build/SpiritFoxOS-M6-Updates.zip`。
28. M6：构建时最多八个公钥，签名尾部 key_id 从外部策略精确选取公钥，区分 module/app 用途并拒绝撤销密钥，无开发根回退。启动器、管理器、持久化安装/已安装包读取和独立 native 运行时采用同一策略；guest `trust` 与离线工具可查询。开发默认策略保持单公钥，外部应用密钥可先重叠信任、确认新包，再撤销旧密钥并重建启动。
29. 最终完整验证通过（461.53 秒）：21 组 Python 测试、3000 次变异、105 次 VM，新增十次验证启动用途/撤销、跨密钥更新、未知/撤销/用途错误拒绝、已确认旧密钥版本下限失败关闭、待更新旧密钥撤销后回退；全部旧回归通过。临时策略结束后重新构建原有效策略，EFI/两种盘/公钥/策略摘要一致。发布门新增信任标记及策略摘要，语义和恢复限制见 `docs/architecture/TRUST.md`。
30. 默认开发签名角色分离：保留已有模块种子，首次创建独立应用种子，两个公钥必须不同；默认模块仅 module、应用仅 app。所有构建应用与已签名版本负例改用应用种子，模块继续使用原种子。自定义策略必须显式准入两个实际签名者的对应用途；不自动补齐或放宽用户策略。公开 application.pub 纳入交付摘要和发布包，私钥不提交。
31. 最终完整验证通过（486.45 秒、109 VM）：新增默认角色宿主检查，应用密钥签署 bootstrap/模块和模块密钥签署应用均拒绝；legacy/modern 各新增两次旧单密钥显式迁移与严格策略重启，确认新应用密钥包后移除旧应用用途仍可执行已确认新包，拒绝旧签名不改盘。十四次信任 VM 后恢复原策略，EFI、两种盘、两个公钥、策略摘要一致；所有已有回归通过，测试结果增加 separate_signing_keys=true。
32. M4：native argv 有界传递，最多八项、512 字节规范载荷，96 字节 BootArgs 头保持不变。显式参数复制到私有只读页，内核与 SDK 独立检查规范偏移、数量、长度和终止符；无额外参数保持旧 96 字节/argc=0 布局。run/runat 引号、空串和转义在启动及试运行事务前解析，模块拒绝额外参数，调用参数不写入安装状态。
33. 完整验证通过（547.21 秒、111 VM）：8155 项 C 检查含 1000 次往返，真实 syscall 拒绝头部偏移/数量溢出，两个新增 legacy/modern VM 验证 argv、只读页写故障、最大数量、进程重用、runat、installed 健康确认及非法参数不改盘；全部既有回归通过。SDK 及兼容边界见 docs/architecture/APP_SDK.md，发布门新增 arguments_host_checks=8155 和 arguments_qemu=true。

34. M4：显式 runenv/runenvat 环境，最多八个 NAME=VALUE 与八个 argv 共用 512 字节规范载荷；环境不继承，标识符/重复名/数量和词法在启动及持久化试运行前拒绝。BootArgs 固定头保持 96 字节，环境和参数同属子进程私有只读页，提供完整字符串与按名称查值 SDK。
35. 完整验证通过（602.82 秒、113 VM）：12034 项环境检查含 1000 次往返，两个新增 VM 验证 legacy/modern、空值/缺失/字面量、目录委派、8+8 上限、只读环境写故障、进程复用与已安装更新确认。全部原有测试通过，发布门要求 environment_host_checks=12034、environment_qemu=true；六个交付摘要一致。

36. M4：relative-v1 APP 的位置无关代码、签名清单整段 RELOC 子表、最多 256 个相对项，只写 RW 完整八字节槽、非负映像内加数。用户态认证同一快照后准备，Core 0 校验隔离基址并复制私有页，不增加 ELF/重定位解析器。确定性交替两个基址，不宣称安全随机化；导入/TLS/动态库未实现。
37. 完整验证通过（550.52 秒、117 VM）：新增六组宿主/500 次已签名记录变异及四次 legacy/modern 装载、安装确认和重启 VM。每次正常启动同时运行两个 PI 应用，验证函数/数据/BSS 指针和独立数据。另复现并修复 native 回复与已有应用请求串扰，使用独立回复端点且重启撤销重建；全部原有回归通过。协议与内部装载 ABI 变化见 NATIVE.md。

38. 文件 RPC 分发逻辑提取为共享 file_rpc.c，READ/WRITE/ENUMERATE 在访问后端前独立拒绝超过 256 字节的数据长度；有界路径、权限、目录根和回收语义保持。内核原 SYS_SEND 已有相同上限，此项是分层防御，不宣称之前能经正常 IPC 越界。
39. 完整验证通过（562.15 秒、119 VM）：353 项宿主检查验证保护字节、256 字节边界、大目录、无副作用和原权限；两个真实 VM 验证内核拒绝超长发送后仍可正常处理大文件、控制台和持久笔记，连续回收不泄漏挂载引用。全部原有回归和六项摘要一致，打包门新增 file_rpc 标记并拒绝旧结果。

40. 修复真实复现的块设备回复与应用 namespace 请求串扰：存储层为每个驱动实例创建私有回复端点，root 显式授予 SEND，块 RPC 只在此接收并继续核对发送者/请求 ID。失败启动或正常停止均撤销旧端点，设备停止不确定时仍保持隔离策略。
41. 最终完整验证通过（580.69 秒、121 VM）：新增两个 legacy/modern VM，各八次冷缓存并发读与驱动停止/启动，验证引用、任务和端点回收及持久笔记/磁盘字节不变；所有既有宿主、签名、设备、事务/更新/恢复回归通过。发布门新增 block_reply_channel 标记，并对旧结果拒绝打包；六项摘要一致。

42. Echo 每实例独立回复端点绑定 pid/service，涵盖初始、新旧代、控制台和磁盘模块；停止与失败启动撤销回收。真实能力耗尽分别验证服务/回复端点分配失败时生命周期退回 STOPPED，随后重新启动成功。
43. 最终源码重新构建后完整验证通过（628.35 秒、123 VM），日志 build/echo-final-resumed-test.txt。legacy/modern 各四十次冷并发读取与 echo 停启、实际能力耗尽恢复、新旧代并存和持久字节保持通过；所有原有回归及六项交付摘要一致，发布门新增 echo 标记。之前因额度停止的 98 次启动日志不作为通过证据。

44. 管理器在认证后立即匹配 MODULE/APP 启动意图，错误类型 SF_DENIED；所有模块/设备/echo 与应用包装显式选择预期类型，native 特殊授权也要求 MODULE。类型来自认证容器，后缀互换不改变类型；已安装策略保持。
45. 完整验证通过（687.44 秒、125 VM），日志 build/launch-kind-final-test.txt。新增两个 legacy/modern VM，正确密钥签署的 APP 不能作为启动模块，MODULE 无参数也不能作为应用；反向后缀 APP 可正常执行。每种传输重复 84 次拒绝并继续普通/PI 应用、echo 和卸载停止，原始及副本磁盘保持；全部旧回归和六项摘要一致。发布门新增 launch_kind 标记。

46. M2 登记时固定依赖提供者 generation，拒绝空/卸载槽和高位依赖。提供者槽位即使以相同 ID 复用，旧消费者也不能自动绑定；同一登记停止/启动仍可恢复，需迁移时显式重新登记消费者。代次耗尽返回 SF_NO_SPACE，不回绕。
47. 启动和停止先检查全部依赖，再统一增加/扣除租约，容量/代次/不平衡失败不留下部分状态。25080 项产品 C 宿主检查含一千次替换回收；正常 VM 启动增加真实管理器图的代次替换检查。最终源码构建后完整回归通过（678.98 秒、125 VM），日志 build/manager-dependencies-final-test.txt，全部旧回归及六项交付摘要通过，发布门要求新增 manager_dependency 标记。语义和当前内部 API 边界见 LIFECYCLE.md。

48. M2 echo 进程死亡监督：按任务状态识别实际死亡，回收服务/私有回复端点，25 tick 退避、最多三次连续自动启动，运行满 1000 tick 后下一次故障重置预算。手动停止禁用恢复，显式成功启动重置预算；清理不确定时阻塞，启动失败消耗预算。仅 echo 死亡，不覆盖挂起、native/设备或持久监督状态。
49. 97101 项策略 C 检查含一千条固定种子轨迹、稳定边界、时钟回退与饱和期限；两个 legacy/modern VM 实际终止 echo，三次恢复后第四次阻塞，应用/磁盘/shell 保持、显式重试、保持手停、十秒稳定后预算恢复及端点/任务回收通过。最终完整回归通过（736.3 秒、127 VM），日志 build/echo-supervision-final-test.txt，全部既有回归、六项摘要和发布门验证通过。

50. M2 echo 周期健康检查：100 tick 周期、100 ms 回复期限，实际发送者/请求 ID/操作码/成功状态/精确 ping 校验；普通调用保留一秒期限。实际仍存活的自旋或认证回复协议错误都会回收原实例，进入已有退避和三次尝试预算；显式停止不检查/复活，设备/native 策略保持。
51. 新增 legacy/modern 两个 VM，真实可抢占自旋、正确实例返回错误状态和错误操作码分别触发三次恢复，第四次故障进入 BLOCKED；普通/PI 应用、笔记、显式重试和六轮冷并发读仍通过。最终完整回归通过（761.42 秒、129 VM），日志 build/echo-health-final-test.txt，全部既有回归和六项摘要一致，发布门新增 echo_health 标记。

52. M2 native 事务启动：回复/服务端点及进程创建失败均撤销回滚，保留旧句柄时拒绝覆盖。死亡或健康失败先 DRAINING 并回收旧实例，已有私有映像应用继续 namespace RPC、释放租约；排空后才按共享三次/退避/稳定策略重启。手动停启与健康诊断不改变设备隔离或持久化格式。
53. 新增 legacy/modern 两个 VM，实际根能力耗尽的两条分配失败、实际进程容量耗尽时撤销两端点、两个真实应用持租约排空和拒绝新启动通过；死亡/自旋/错误状态三次恢复后错误操作码阻塞，显式停启、静态/PI/环境/目录应用与十二次端点重建通过。完整回归通过（778.66 秒、131 VM），日志 build/native-lifecycle-final-test.txt；全部原有宿主/VM 回归及六项摘要一致，发布门新增 native_supervision 标记。

54. M1 进程标识仅从 1..INT32_MAX 单调分配。原实际 task_new 在宿主注入 0x80000000 时创建 READY 任务却返回负值；现在在空槽查找后、任何任务/地址空间修改前拒绝耗尽/零值，计数不变。后续分配失败已取标识仍消耗，不回绕、不复用。
55. 5022 项宿主检查直接包含实际 core.c 的创建路径，页表/页帧/硬件机制替换为模型，含一千个计数状态、末两个合法 ID、BootArgs 标识、耗尽不发布/分配、失败后不重用、无空槽/非法计划和 root-only 权限。没有在 VM 创建二十亿个进程，也没有新增 guest 调计数接口。最终完整回归通过（781.16 秒、131 VM），日志 build/task-pid-final-test.txt，全部原有回归和六项摘要一致，发布门新增 task_pid_host_checks=5022。

56. M6 已安装调用在 TRYING 前检查 native 可用性，以及有效包是否声明本次目录委派能力。拒绝无效调用时保留精确 PENDING 磁盘字节；新增只读认证预览，候选槽/摘要/版本统一选择，实际 package 入口仍拒绝 PENDING，TRYING 后继续重验。坏候选预览错误继续进入旧试运行/装载失败回退路径。
57. 真实 8061264 基线复现无 namespace.read 的有效候选被 runat 标记试运行并回退，日志 build/qemu-persist-invocation-preflight-baseline.log。新增 legacy/modern 各两次 VM，初装/升级两版本的 runat/runenvat、native 停止拒绝保留原字节，正确重试确认；损坏候选在重启后仍经 TRIAL/ROLLBACK 回到 0.2.0，笔记、根/租约回收和原始盘保持。完整验证通过（802.5 秒、135 VM），日志 build/invocation-preflight-final-test.txt，全部既有回归和六项摘要一致，发布门新增 invocation_preflight 标记。

58. M3 RAM 文件删除与目录创建：可写目录句柄和规范相对路径、现有只读/挂载父节点及目标检查；任何所有者或dup的打开描述仍引用目标时BUSY，无引用才清空并回收槽。OP_UNLINK(22)保持目录句柄，shell提供带引号单路径的rm/mkdir，普通应用仍只读，持久化格式不变。
59. 17340项产品namespace/file_rpc宿主检查含一千次节点复用、数据清零、旧句柄失效、跨所有者忙引用、只读子树和畸形消息无副作用；新增legacy/modern两个VM，各四十次复用及真实只读应用IPC拒绝，持久笔记/盘字节和卸载停止保持。完整回归通过（966.29秒、137VM），日志build/ram-unlink-final-test.txt，全部既有回归和六项摘要一致，发布门拒绝缺少新标记的135VM旧结果。

60. M3固定32字节句柄元数据OP_STAT(23)：按现有所有者/代次查询类型、描述模式、节点标志、当前大小和共享偏移，不访问后端、不增加权限、不输出节点指针或所有者；shell提供支持单个引号路径的stat，错误也关闭描述。磁盘记录是缓存元数据，不代表设备健康。
61. 修复64位消息handle窄化别名：所有消费句柄的文件操作在改变状态前拒绝非零高32位，根关闭记账保持一致。6180项真实namespace/file_rpc宿主检查含一千次大小/偏移变更、所有句柄操作/三类高位、错误无副作用与保护字节；新增legacy/modern两个VM，真实应用的高位READ/CLOSE拒绝后根/读取仍可用，目录/文件元数据和回收通过。完整回归通过（965.9秒、139VM），日志build/file-stat-final-test.txt，全部原有回归与六项摘要一致，旧137VM结果被发布门拒绝。

62. M1规范内核能力：cap保留64位参数并在查表前拒绝高位别名，CLOSE/SEND/RECV保持STALE、DERIVE/REVOKE保持DENIED。40908项实际IPC宿主检查含一千次分配/回收，三类高位、五操作无复制/无副作用和正常端点保持；两个新增VM各四十次实际probe进程，普通/PI/文件IPC和持久字节保持。基线仅能别名调用者自己的有效能力，不越过所有者/代次/权限。
63. M1修复两个真实签名应用可跨退出读到XMM0的泄漏。每任务私有FXSAVE64/FXRSTOR64、创建/复用清零、默认控制字，关闭OSXSAVE/FFXSR，并在恢复前用无等待/零FLDENV清理异常指针。实际task_new新增一千个脏FP槽复用检查，共8022项创建路径断言；两个新增max CPU VM各十二组同时存活应用验证x87/MMX/XMM0–15、舍入/状态及yield/定时抢占保持，异常/超时后清零与服务/盘保持。TCG的SIMD仅标志无#XM、非零异常指针完整恢复限制已如实记录。最终完整回归通过（1074.85秒、143VM），日志build/kernel-cpu-isolation-final-test.txt，全部既有回归和六项摘要一致；旧139VM结果被发布门拒绝。

64. M3空目录回收：OP_RMDIR(24)和带引号单路径shell rmdir，与unlink共用目录写能力、规范路径及当前只读/挂载祖先检查。仅未挂载RAM目录，任何打开引用或任何后代均BUSY，路径组件边界区分相邻前缀，检查后才清空槽；普通应用仍只读，根和递归删除不支持。
65. 11359项实际namespace/file_rpc宿主检查含一千次目录/子文件复用、跨所有者/dup忙引用、旧句柄、高位及畸形RPC无副作用；新增两个legacy/modern VM各四十次回收、嵌套非空/只读/挂载/特殊节点拒绝、引号/前缀边界，以及十二轮实际只读APP的RMDIR拒绝和回收。完整回归通过（1166.82秒、145VM），日志build/ram-rmdir-final-test.txt，全部已有宿主/VM回归和六项摘要一致；发布门实际拒绝旧143VM结果。

66. M7网络纵向切片：ring-3用户态legacy virtio-net（0x10001af4）驱动，仅协商VIRTIO_NET_F_MAC，单队列对描述符/avail/used轮询收发；新增net.h ABI与OP_NET_INFO(60)/OP_NET_PING(61)，有界ARP解析与IPv4/ICMP echo（含校验和、分片拒绝、固定超时），shell新增ifconfig与ping。设备仍为全局唯一所有者与固定64 KiB DMA arena，因此网络只在无盘启动时接入；modern网卡与VT-d隔离模式拒绝legacy设备。5043项宿主协议检查（含一千组随机往返）与其余既有宿主检查继续通过。完整python tools/test.py --skip-build通过（1007.15秒、150VM），日志build/m7-network-final-test.txt；新增无盘QEMU网络场景，slirp下MAC/静态IP/网关、ARP与ICMP往返、rx/tx计数增长、二次ping与关机退出均实际验证，其余全部旧回归与七项摘要一致。图形、用户会话、多核、服务状态迁移以及DHCP/UDP/TCP、IRQ、磁盘与网络同时授权仍未完成。

67. M7一次性UDP/TCP交换：在既有net服务上新增OP_NET_UDP(62)与OP_NET_TCP(63)，统一SfNetPacket（ip/port/bytes/248字节数据，正好256字节IPC正文），未把socket、连接或端口表放进内核。services/net_proto.c增加UDP/TCP伪头校验和、UDP构包与严格解包（IPv4版本/IHL/总长/分片/源地址/IP校验和/长度/端口；IPv4允许缺省UDP校验和，存在则必须通过）、TCP构包（20字节头、data offset 0x50、序号/确认/标志/窗口）与解包（强制校验和、选项偏移边界、载荷上限）。virtio_net.c的tcp_exchange按ARP→SYN→SYN-ACK→ACK→单段PSH/ACK数据→等待对端一段回复→ACK+FIN的顺序执行，SYN最多三次且数据最多重传两次，纯ACK不算回复，时长以tick为界；shell新增udp/tcp <ip> <port> <text>并以耗时毫秒回显。宿主test_net扩到14084项检查（含1000组TCP构包/解包随机往返、校验和篡改、data offset与分片/协议拒绝、超长拒绝），tools/test.py的net_host_checks同步为14084。host-only套件47.55秒通过；qemu_net_test.py新增宿主UDP(127.0.0.1:56001)与TCP(127.0.0.1:56002)回显服务，slirp下实际往返`ACK:hello`通过，日志build/qemu-net.log。限制仍为legacy轮询无IRQ、仅无盘启动、无DHCP、无连接对象与`/net`视图、磁盘与网络不能同时授权；本轮未重跑150VM完整回归。

68. M4有界用户态SDK：把recovered/libc的纯函数子集移植为include/sdk.h与services/sdk.c，全部符号加sf_前缀，只含内存/字符串/ctype/数字转换/bsearch/格式化（sf_vsnprintf），不含syscall、malloc、全局状态、流或Linux ABI；字符串长度和格式化宽度/精度上限4096，格式化始终在size内终止并正确计数，h/hh/l/ll/z按实际类型读取，无符号转换忽略+与空格标志，INT64_MIN无未定义行为。按DESIGN-v0.2，recovered/runtime的ELF/ET_REL装载器不迁入Core 0：公开交付格式仍是.sfmod/.sfk，构建期ELF中间产物由sfpack转换，依赖排序/回滚/受限导入元数据已由manager.c与package.c覆盖。tests/host/test_sdk.c以宿主glibc为独立参照，固定用例加1000组随机转换、700组随机格式化、0..40截断和100组bsearch，共171738项检查通过；sdk.c已加入build.py的user-common，host-only套件46.2秒通过，发布结果新增sdk_host_checks=171738。

69. 修复未声明的文档/代码缺口：应用清单现在强制声明并校验requested_caps（1..32项、非空UTF-8、每项不超过64字节）与resource_limits（含memory整数，必须覆盖映像映射总量且不超过32 MiB），缺失/空/低报/字符串或负值都在签名验证前按SF_BAD_FORMAT拒绝；模块清单保持原schema。CR4在CPUID宣告时启用SMEP与SMAP，内核RAM访问走恒等映射，不需要STAC窗口；QEMU默认CPU不宣告时打印诊断但不强制。Makefile纳入版本控制，PROGRESS工作区路径改为实际Linux工作区，SDK归档说明与第68条区分。host-only套件46.74秒通过（新增应用资源上限用例），256 MiB默认与max CPU各一次QEMU回归通过，max CPU日志无SMEP/SMAP不可用诊断。

70. 修复Windows原型CI在`python tools/test.py`阶段的编译失败：tests/host/test_sdk.c原先用`sf_atol("2147483648")==2147483648L`断言64位long，但Windows（LLP64）的long是32位，`-Werror -Wtautological-constant-out-of-range-compare`直接拒绝编译，导致全部宿主检查中断。现按`LONG_MAX`宽度分支断言（64位宿主比较2147483648L，32位宿主比较LONG_MAX），`%p`改为断言SDK自身形式`0x1234`（UCRT/mingw不输出0x前缀，不再依赖宿主方言），检查数171739。另以`x86_64-windows-gnu`交叉编译全部25个宿主测试（含-Wno-unused-parameter分支）确认无其他Windows编译错误；Linux host-only套件通过。

71. M4受限导入与POSIX子集：新增`native_role: library`（仅relative-v1、kind=1、最多64项`native_exports`）与APP`native_imports`（最多32项`{name,abi,slot}`）及`native_library`。sfpack从`.symtab`/`.dynsym`解析RW全局OBJECT槽与RX全局FUNC导出，生成`slot_rva`/`rva`和16字节导入重定位记录，紧接相对记录放在唯一RELOC段；作者提供这些生成字段或未定义ELF导入仍被拒绝。C验证器按名称/ABI/槽对齐/可写性/导出范围/目标等于槽/索引唯一/不与相对目标重叠逐项校验，并修复了相对子表解析后复用越界CBOR游标导致任何导入包静默返回`SF_BAD_FORMAT`的缺陷。sf-init认证`org.spiritfox.posix`/`sf-libsf.sfmod`后用`sf_native_link`把库段追加到`page_up(应用页对齐总长)`，按（名称, ABI）把`image_base+库偏移+导出RVA`写入槽，合并计划最多八段，缺失导出返回`SF_DEPENDENCY`；内核仍不解析CBOR/ELF。运行时库导出`open/read/write/close/lseek/fstat/stat/getpid/_exit/sleep/printf/puts/getenv/__errno_location/strerror`，复用文件RPC/SDK/启动参数，应用保持只读（`O_CREAT`/`O_TRUNC`→`EACCES`，`/dev/console`写打开走进程控制台通道），不含malloc/线程/信号/fork/exec/管道/TLS。`posixprobe.sfk`15个导入槽在QEMU经`runat /tmp`实际通过控制台写、文件元数据、相对读取、缺失路径`ENOENT`、`printf`/`puts`与退出0；宿主`test_native.py`断言槽值等于基址+库偏移+导出RVA并构造缺失导出负例，`qemu_posix_test.py`并入完整套件。限制：单一库、无依赖图/惰性绑定/符号版本/多库共享，不是完整POSIX/libc。

## 交付与续做

M3空目录删除完整验证通过（1166.82秒、145VM），当前全部VM关闭。正常提交推送当前origin分支、核对PR10后继续下一有界任务；不得因本轮交付停止。M4有界用户态SDK与单一认证运行时库导入/POSIX子集已并入并通过宿主与QEMU专项检查；下一有界事项按既有顺序从文件系统/存储子系统的有界能力开始，runtime ELF装载器按DESIGN-v0.2不迁入。保留当前只读授权与全部旧协议/探针。

内核能力与FP隔离已推送8aeb118、通过143VM。额外入口审查在两种实际VM中检查NT/DF/AC、SYSCALL/SYSENTER及FSGSBASE，均安全返回或只隔离原调用者，六项摘要与持久字节保持；记录build/entry-audit-results.json，未复现新漏洞，不把审查候选当成已确认漏洞。

用户于2026-10-24携电脑出门时要求暂停，20个文件已备份至.cache/checkpoints/user-pause-20261024-102451.zip；随后明确继续，user_paused=false，自动任务已恢复ACTIVE与五分钟接续。暂停期间未运行完整回归，也未将未验证成果推送。本次143VM结果取代暂停前的局部结果。

指定仓库为https://github.com/fwqfzqaz/SpiritFoxOS，PR10持续更新当前codex/trust-policy-20261023分支，不强制推送。此前PR9已由外部合并为main ca9e1a3。原误用xiaoniko258/SpiritFoxOS的当前代码树已按用户要求清除并保留迁移README；不再次操作该仓库。原分支头和迁移元数据在此前本地refs/archive与.cache/repo-migration中保留。

更完整持久化服务、在线信任/独立生产根、通用IRQ/设备隔离、真实硬件断电仍未完成；网络仅在无盘启动且legacy模式可用，已支持一次性UDP/TCP交换但无DHCP、连接对象与`/net`命名空间视图；IRQ、图形、用户会话、多核与选定服务状态迁移仍未完成，详见ROADMAP。当前QEMU验证不能替代物理硬件验收。

## 额度保护

使用自动任务 `spiritfoxos-2`。用户最新明确要求持续做到剩余 10%：任一窗口剩余小于等于 10%、普通使用不可用或额度缺失时保存并暂停。暂停后只有两项均严格高于 20% 且 ordinaryUsageAllowed=true 才恢复；已经在推进时只要两项均大于 10% 就继续，10%–20% 区间不能提前停工。一轮测试、推送或 round_complete=true 不是停工理由，直接选下一项有界事项；只有额度阈值、真实阻塞或整个目标完成才结束当前持续工作。

额度允许且还有已授权工作时保留五分钟 heartbeat，用来接续意外中断，检查已有工作区进程避免并发测试；正常执行不发送例行消息。额度不足等待时取消五分钟唤醒，按实际阻碍恢复窗口的 `resetsAt` 后约一分钟切为定点日/周复查，两个窗口都阻碍时等较晚重置；接口未更新不能假定已刷新。当前自动任务保持 ACTIVE，额度已实际刷新并恢复五分钟接续。只在额度刷新、实际恢复、真实失败或需要用户操作时通知，例行检查、仍不足和普通阶段进度静默；全目标未完成时保留有效监测。

恢复时先检查额度、Git 状态和此文件，续做未完成事项；一轮已交付后，按要求与路线图选下一项有界任务，避免重复已经完成的工作。

## 主分支合并范围（2026-10-24）

主分支将文档移动到 docs/design、docs/architecture、docs/quality、docs/project，C/Python/QEMU 测试移动到 tests/host、tests/integration、tests/qemu，格式工具移动到 tools/package。当前分支新增测试和文档一并迁移，旧文件 SDK 仍单独保存在上述 stash。

运行期撤销作为既有八密钥不可变用途策略上的附加拒绝层；它不能恢复构建时已撤销或错误用途的签名者。版本状态记账只允许忽略经过不可变策略认证后的运行期撤销，执行、安装和预览继续执行完整策略。主分支的 Linux 宿主目标、共享库后缀与 QEMU/OVMF 选择保留，本机实际验证为 Windows，不宣称在 Linux 执行过本次合并测试。

合并验证通过：1001.23 秒、149 VM；29 组 Python 测试/3500 次变异、29 条运行期信任宿主检查及全部原有回归。Windows 本地通过，Linux 构建和宿主路径保留，托管 CI 状态单独核对。主分支的备用签名包改用已有磁盘条目作为测试夹具，避免额外目录节点耗尽固定命名空间配额。

## SDK 从保存点恢复（2026-10-24）

合并修复 db9c0a5 已正常推送，149 VM / 1001.23 秒通过，GitHub 确认冲突消除；托管 CI 正在运行。SDK 六个新文件从 stash bbbbf630 恢复时逐个校验 LF SHA-256，C 宿主相对包含路径与构建/测试/打包入口按主分支分层迁移，保留七项交付摘要和两套信任验证。完整回归目标为 151 VM，旧 147 VM 中断记录不算通过。

## 用户暂停保存点（2026-10-24）

用户确认合并问题已解决后要求暂停其余开发，等待下一步指示。合并修复已正常推送 db9c0a5，PR #10 的 GitHub mergeable=true；149 VM / 1001.23 秒完整回归记录另存 build/pr10-merge-test-results.json。Linux 托管宿主 CI 已成功，Windows 托管完整 CI 最后查询仍在运行；未取消远端已交付代码的 CI。

当前 SDK 改动已按新目录恢复到工作树，尚未提交或推送。新构建和 416510 项 SDK 宿主检查、legacy/modern 两个 SDK 专项 VM 已通过，但 151 VM 完整套件在启动第 7 个 VM 时按用户要求停止，不计为完整通过。验证归档 build/file-client-user-interrupted-results.json；完整输出 build/file-client-merged-final-test.txt。

已核验并终止本聊天 PID 51564 的测试进程及子 VM，执行器已返回退出码 1；没有遗留本轮本地测试/VM。该退出是主动暂停，不能称为产品测试失败。自动任务 spiritfoxos-2 已设为 PAUSED，除非用户明确继续，不自动恢复开发或额度唤醒。

恢复时直接使用当前已迁移 SDK 工作树，不要再次运行 stash 恢复脚本；旧 stash bbbbf630 保留作为额外备份。先核对额度、工作树和进程，再完成新的完整 151 VM 回归；只有通过后才更新文档、打包、提交推送。合并提交 db9c0a5 与未完成 SDK 必须分别对待。

## Windows CI 红叉调查保存点（2026-10-24）

用户指出历史提交的检查红叉后，已读取首批提交与最近两次 Windows Actions 日志；它们均在密钥轮换重建 sfcrypto.dll 时出现 Permission denied。最新已推送 db9c0a5 的合并冲突已消除、Linux CI 成功，但 Windows CI 失败，不能称为整条交付已绿。

原因：tools/test.py 初始直接调用 build.main，ctypes 把 DLL 留在测试父进程中，后续独立构建进程不能替换。先前本地 --skip-build 绕开了此问题。已在干净 db9c0a5 快照内真实复现同一错误；本地修改改为子进程执行初始 tools/build.py。独立补丁 .cache/ci-dll-lock-fix.patch 仅包含这一入口改动，不包含暂停的 SDK。

修复后在 .cache/ci-dll-lock-db9c0a5 中执行与 CI 相同的 python tools/test.py（包含初始构建），宿主与部分 VM 通过；149 VM 全套在启动 40 个 VM 后因短期剩余 10% 停止，不能标为完整通过。进程 55780 及已核验子进程/VM 已终止；完整日志 build/ci-dll-fixed-full.txt，状态 .cache/ci-dll-repro-state.json 与 build/ci-dll-interrupted-results.json。修复尚未提交、未推送，GitHub 的 Windows 失败状态尚未解决。

用户要求的其余开发暂停继续有效；自动任务 spiritfoxos-2 保持 PAUSED，不因额度刷新擅自重启。恢复 CI 修复前须获得用户继续指示并满足额度条件。先从默认策略重建隔离快照，避免沿用被中断密钥测试的临时策略产物，再完成 149 VM/打包验证；只暂存独立 CI 补丁和对应验证文档，正常推送后核对 Windows/Linux 托管检查。暂停的 SDK 工作树与 151 VM 未完成记录仍单独保留，不混入此修复。

## 作者修复合并后继续（2026-10-24）

用户明确授权继续，额度短期 100%、长期 55%，已清除用户/额度暂停并恢复五分钟接续。远端 PR #10 已合并为 main f2e41bd，作者 d6a71f2 的 Windows 和 Linux CI 均成功。旧的本地 DLL 修复已被作者修复覆盖，不再重复验证或提交。

未完成工作先保存到 stash bb363147e95c1a6a02a3380986807d9e192f5cb9，再以最新 main 建立独立 SDK 分支；仅 tools/test.py 的重复 DLL 修复产生冲突，采用作者版本并保留三个 SDK 测试入口。其余五个 SDK 源文件的规范化 SHA-256 与保存点逐项一致；作者 kernel/arch.c、services/init.c、README.md 保持其基线内容。

恢复后的完整测试会包含初始构建，避免再次漏测 CI 路径。进行中进程与日志见 .cache/active-work.json；不得并发启动第二套 VM。

## 文件客户端 SDK 验证完成（2026-10-24）

以作者已合并修复为基础，完整包含初始构建的 python tools/test.py 通过（1086.09 秒、151 VM）。416510 项真实编解码/传输模型/产品分发器宿主断言、两次生产 INT80 专项通过，各传输六十次显式 RAM/磁盘/持久只读目录应用回收；无默认根、控制台、元数据/读取/定位/列举/poll/关闭、只读修改拒绝和原始高位请求探针保持。

本轮仅交付 SDK 及相应验证/文档，kernel/arch.c 与 services/init.c 保持作者基线。完整记录 build/file-client-author-test-results.json，交付摘要与发布包验证另存 .cache/sdk-author-full-proof.json。当前所有本地测试/VM 已结束。下一步正常推送新 SDK 分支并创建对应 PR，核对该提交的 Windows/Linux CI；不能沿用 PR #10 的绿色状态。一轮交付后按路线继续，额度不足时保存暂停。

## 旧事务盘兼容修复进行中（2026-10-24）

SDK 已推送 002ea46 并创建 PR #11；本地包含初始构建的 151 VM / 1086.09 秒通过，发布 ZIP 387815 字节、29 个清单条目 CRC/摘要一致。该提交 Linux CI 已成功，Windows CI 最后查询仍在运行；继续核对，不能称为已全绿。

用真实 8b704ae 事务引擎生成四记录/1024 数据起点的 v1 银行，写入 generation 2 的 legacy-notes。原新读取器回退到空 generation 1、返回 NOT_FOUND；修复后对同一原始样本只读挂载，generation 2 与完整笔记均恢复，样本字节不变。复现与修复证据分别在 .cache/txn-compat-baseline.json 和 .cache/txn-compat-fixed-reader-result.json。

产品解码器在摘要验证之后接受两个严格的既有 v1 布局，保持保留字节、路径、重复键、内容摘要、零填充和完整尾部检查；最高有效代次与同代次歧义拒绝保持。挂载不写盘；下一次普通提交仍只写当前五记录布局。

2046559 项宿主检查通过，覆盖一千个旧/混合快照、边界长度/全部槽位、畸形输入与 783 个首次升级提交故障场景。六次 legacy/modern VM 专项已通过，验证四键旧盘只读访问字节不变、笔记/双槽/版本保持、普通写升级、第五个撤销键及重启。现在运行包含初始构建的完整回归（目标 157 VM），尚未声明本轮完整通过或提交推送。唯一运行测试见 .cache/active-work.json。

## 旧事务盘兼容完整验证完成（2026-10-24）

完整含初始构建回归通过（1112.0 秒、157 VM），2046559 项兼容宿主检查与 783 个首次升级故障场景、六次迁移/重启 VM 通过；全部既有 SDK 与内核/服务/信任/更新回归保持，七项交付摘要一致。结果 build/txn-compat-test-results.json，日志 build/txn-compat-final-full.txt；当前所有本地 VM 已关闭。下一步正常提交推送工作分支并更新当前开放 PR 的最终范围，核对最新提交的 Windows/Linux CI，继续路线中的未完成工作。SDK 提交 002ea46 的已交付证明仍保留，不把旧检查状态算作本次提交通过。

SDK 首轮提交 002ea46 的托管检查已实际核对：Windows run 40096585352 与 Linux run 40096584961 均成功；该结果只属于 SDK 首轮，后续兼容修复提交须重新检查。

## 额度保存点（2026-10-31 21:17，北京时间）

quota_paused=true，user_paused=false。短期剩余 10%、长期 46%，ordinaryUsageAllowed=true；短期实际 resetsAt=1793453188，下一次检查 21:27:28。DUP 完整本地验证和发布门已通过并正常推送 be5bda1 / PR #13；四项新托管检查最后均在运行。PID 32004 已退出 0，无本地测试/VM，需要恢复时先查 CI 而非重新测试旧成果。保存点 `.cache/progress-live.json` 与 `.cache/checkpoints/file-dup-quota-paused-20261031.zip`。

可接续的下一有界事项：发布 ZIP 现已携带 schema 和 ABI 离线工具，但尚未携带 sfpack 清单校验所需的三个纯 Python 文件；恢复后可加入现有文件并对实际解压副本验证无编译器/build/密钥条件下的导出与源校验。当前仅做过依赖阅读，没有对此新事项修改实现或执行测试。

## 额度刷新后恢复（2026-10-31 21:27，北京时间）

实际接口确认短期 99%、长期 46%、ordinaryUsageAllowed=true，quota_paused=false。无本地存活测试或 VM，自动任务恢复每五分钟接续。先接续既有清单工具交付完整性：发布副本加入离线命令依赖并验证实际 ZIP，保留已完整验证的运行时代码和七项交付摘要；be5bda1 的 Windows 托管检查仍需核对。

## 发布副本工具验证完成（2026-10-31）

实际 ZIP 已补齐三个既有纯 Python 文件，CRC、39 项清单摘要和七项运行时产物核对通过。只取出 ZIP 中工具和公开输入，在 PATH 为空、没有 build/密钥/编译器/认证共享库的目录完成 12 项导出、校验、拒绝、公开策略描述和 ABI 比较检查，证明 .cache/offline-release-proof-20261031.json。此轮运行时代码和工具逻辑保持 be5bda1，不重复本地 158 VM；待正常提交推送与新 head 托管检查。quota_paused=false，user_paused=false，自动任务 ACTIVE。

## 定位读取验证进行中（2026-10-31）

发布副本轮次已正常推送 031e360 / PR #13；七项运行时产物保持 be5bda1，12 项实际 ZIP 离线检查已通过，托管检查另行核对。现接续 M3/M4 的 OP_PREAD=26 / sf_file_pread：显式 64 位偏移、原所有者/只读权限、同一描述及其副本游标不变；管道和控制台拒绝定位读取，非空磁盘 EOF 请求仍经后端设备健康检查。宿主 198935 项检查已通过，含 1000 条独立字节向量；ABI 只新增 OP_PREAD，原 550 项无删改，当前 551 项。

正在接续构建与生产 legacy/modern 客户端及安全 VM 专项，唯一进程/日志见 .cache/active-work.json；尚未称为专项或完整回归通过，未提交/推送此轮实现。成功后运行单套含构建的完整回归，再核对产物、发布门和新 HEAD 托管检查。quota_paused=false，user_paused=false。

## 定位读取完整回归运行中（2026-10-31）

包含初始构建的专项已完成：198935 项宿主检查、551 项 ABI 的 9 组专项、legacy/modern 客户端两次生产 VM 以及两次设备/安全 VM 均通过。实际共享游标保持、完整 64 位 EOF、只读授权与死驱动非空定位读取/EOF 拒绝均覆盖。现在仅有一套完整 tools/test.py 运行，进程和日志见顶部及 .cache/active-work.json；完整回归尚未完成，不提交/推送草稿。

上一轮 be5bda1 的四项 Windows/Linux 托管检查已全部实际核对成功，证明 .cache/file-dup-hosted-proof-20261031.json；Windows PR 完整套件 1306.09 秒，发布 ZIP 422809 字节。发布副本依赖轮次 031e360 的检查独立跟踪，不能沿用此绿色状态。quota_paused=false，user_paused=false，自动任务每五分钟 ACTIVE。

## 定位读取本地完整验证完成（2026-10-31）

tools/test.py 包含初始构建，1134.6 秒、158 VM 全部通过；198935 项定位读取宿主检查、两种生产传输各 61 次应用标记、死驱动实际定位读取/EOF 拒绝及所有既有回归通过。定位读取复用两次客户端 VM，没有新增启动。当前 ABI 551 项只新增 constant.OP_PREAD=26，原 550 项无删改，参考/采集摘要均为 050286990143be32572991787f7e80e81d45743ffee07366544eecf3283a9edd。七项本轮产物与结果逐项核对。尚待本轮发布门/ZIP 和正常提交推送，新 HEAD 托管检查单独核对。

上一发布副本轮次 031e360 的四项 Windows/Linux 托管检查已实际全部成功，证明 .cache/offline-release-hosted-proof-20261031.json；不能用它替代当前尚未提交的定位读取实现检查。

## PR #13 合并及定位读取交付（2026-10-31）

作者已将 PR #13 的 031e360 合并为 main 9acc42e；两者文件树完全相同。定位读取随后提交 5d7fc5a，已创建 PR #14；工作分支再正常合入最新 main，逐文件确认合入前后树相同，未重做已合并 M0/复制工作。当前 PR #14 只描述定位读取增量，托管检查按其最新 HEAD 独立核对。

## M1 基础优先级完整验证进行中（2026-10-31）

新增 0–3 基础优先级、每四 tick READY 老化及同有效级别轮转；PID 1 可通过 SYS_TASK_PRIORITY=20 和 priority 命令查询/设置，普通应用拒绝。新任务/槽复用默认 1，IPC 交付/期限/撤销唤醒重新计等待，既有 FPU 和坏返回帧隔离保持。没有实现 CPU 预算或优先级继承，也不宣称硬实时上界。

初版含构建专项通过：1605641 项选择/控制宿主、10000 项实际 IPC 唤醒检查、9 组 ABI，以及 legacy/modern 两次优先级 VM 和两次 CPU 状态 VM。随后独立注入创建过程中时钟前进，复现创建耗时被计为等待的错误；已在实际 READY 发布点重置时间，最终宿主 1605642 项及原 8022 项创建检查通过。修正后正在重新构建并运行完整 tools/test.py，目标 160 VM；当前只此一套，不把旧专项或旧 158 VM 结果当成本轮完整通过。

ABI 只新增 SYS_TASK_PRIORITY 和六项策略常量，前 551 项无删改，当前 558 项；差异 .cache/priority-abi-addition-20261031.json。进程、验证和恢复点见 .cache/progress-live.json、.cache/active-work.json 及 .cache/checkpoints/priority-running-20261031.zip。源码和文档均保存，尚未提交或推送本轮 M1；原设计和作者 M7 未改动。

## M1 基础优先级本地完整验证完成（2026-10-31）

tools/test.py 包含初始构建，1187.54 秒、160 VM 全部通过。1605642 项实际 core 选择/控制、10000 项实际 IPC 唤醒、原 8022 项创建/浮点初始化检查均保留；两次新增 legacy/modern 优先级 VM 各四次运行两个不合作高优先级任务，最低级别管理器仍继续运行，恢复配置、终止回收和盘字节检查通过。全部既有 CPU/FPU、文件/复制/定位读取、监督、签名/更新、设备/DMA、旧事务兼容回归通过。

当前 ABI 558 项仅新增 SYS_TASK_PRIORITY=20 和六项策略常量，前 551 项无删改；参考与采集均为 5b7f4343d07169496ddb14bbc054cc0fd17ec31e945ad68f520f6bca0a23e56c。七项本轮产物摘要逐项核对。当前无本地测试/VM，待发布门/ZIP 和正常推送，新托管检查不能沿用定位读取 97ae85a 的四项绿色状态。

## M1 内核句柄上限完整验证进行中（2026-10-31）

SYS_TASK_CAP_LIMIT=21 仅允许 PID 1 为活任务查询/设置 0–32 个内核能力句柄，默认 32，按非空槽数量而非索引前缀计费。降低到占用数量以下返回 BUSY 且不改状态；保留既有引用及释放能力。创建端点在修改全局 epoch/拥有者前预检本地容量，创建/派生/授予均执行准入；不把命名空间文件描述或 APP 映像预算混作此配额。

含构建专项已通过：4014 项实际 core 控制、55043 项产品 IPC 配额、原 40908 项 IPC 与优先级/创建宿主检查、9 组 ABI，以及两次 legacy/modern 分阶段配额 VM 和两次能力宽度 VM。每种传输四次验证配置 3、占满/拒绝和 BUSY 降低、关闭后降为 2、继承的两个 IPC 句柄继续只读文件 SDK、普通应用拒绝和回收/磁盘保持。

现在仅有一套含初始构建的完整 tools/test.py，目标 162 VM，尚未完成，未提交/推送此轮实现。ABI 仅新增系统调用和三个常量，前 558 项无删改，当前 562 项，差异 .cache/cap-limit-abi-addition-20261031.json。状态与恢复见 .cache/progress-live.json、.cache/active-work.json 和 .cache/checkpoints/cap-limit-running-20261031.zip。quota_paused=false，user_paused=false，自动任务 ACTIVE。

## 内核句柄上限本地完整验证完成（2026-10-31）

tools/test.py 含初始构建完整通过（1167.02 秒、162 VM）：4014 项实际 core 控制、55043 项产品 IPC 配额、原 40908 项 IPC 与全部既有回归通过。两次新增 legacy/modern VM 各四次完成配置 3、占满/创建派生拒绝、BUSY 降低保持、关闭后降为 2、两个继承句柄继续文件 IPC 和回收；优先级、CPU、服务、签名/更新、设备与旧事务兼容保持。

当前 ABI 562 项仅新增 SYS_TASK_CAP_LIMIT=21 和三个常量，前 558 项无删改；参考/采集摘要均为 247b43b76ab319d7231da8cd94823007ecbb3bfcd97d482fea5023a0d5fb4e1f。七项本轮产物逐项核对，尚待发布门/ZIP 与正常推送。本轮托管 CI 不沿用旧结果；此前 960b62c 已四项全绿，Windows PR 完整套件 1348.63 秒、ZIP 440696 字节，证明 .cache/priority-hosted-proof-20261031.json。

## 排队发送撤回完整验证进行中（2026-11-01）

SYS_SEND_CANCEL=22 / sf_send_cancel 仅移除当前端点队列中实际发送者等于调用者、完整 64 位编号相同的条目，0 编号合法，保留其他消息 FIFO/载荷。无匹配、重复或已交付返回 0，不修改既有输出、服务副作用或在途操作。有效 SEND 权限即可，非法句柄/保留字段无副作用；现有文件 SDK 不自动撤回或清除超时状态。

含构建专项已通过：25776 项产品 IPC 检查、原配额/IPC 宿主、9 组 ABI，以及两次 legacy/modern 撤回 VM 与两次能力宽度 VM。每种传输八次分阶段应用验证全编号/0/重复/环绕，通过继承 SEND-only 管理器能力撤回自己消息；管理器同编号自身消息保留。配额/优先级/文件 IPC 和回收、磁盘字节保持。

当前只运行一套含初始构建的完整 tools/test.py，目标 164 VM，尚未完成，未提交或推送本轮。ABI 仅新增 SYS_SEND_CANCEL=22，前 562 项无删改，当前 563 项；差异 .cache/ipc-cancel-abi-addition-20261031.json。恢复点见 .cache/progress-live.json、.cache/active-work.json 与 .cache/checkpoints/ipc-cancel-running-20261031.zip。quota_paused=false，user_paused=false，自动任务 ACTIVE。

用户授权的 DeepSeek 桥已用于独立纯文本用例整理（无工具/文件读取），其中一行跨发送者预期错误已独立纠正并保留为阴性回归，不把生成结果称为测试通过。来源/复核记录在 .cache/deepseek/cancel-matrix-reviewed-20261031.md；另一次只读副本审查超时，没有将其视为审查通过。

## 排队发送撤回本地验证完成（2026-11-01）

含初始构建的完整 tools/test.py 全部通过（1210.79 秒、164 VM）。25776 项产品 IPC 宿主检查和 legacy/modern 各八次分阶段应用验证认证发送者隔离、完整编号/0/重复、环绕 FIFO、继承 SEND-only 能力、交付后无副作用和配额占满仍可撤回。原内核/CPU/能力/文件/服务/设备/签名/更新/旧事务回归保留，七项产物逐项相符。

仅新增 SYS_SEND_CANCEL=22，旧 562 项 ABI 无删改，当前 563 项；参考/采集 SHA-256 为 f6d0963368d0c9448a8488edfb9df9b6d88c5392aeb884bb381a77e2e758a674。边界见 IPC.md：撤回仅针对未投递队列，不代表取消在途操作、确认/排空或回滚副作用。此轮本地通过；正常推送后单独核对新 HEAD 托管检查。此前 2b728ef 四项 Windows/Linux 已全部成功，Windows PR 完整 1248.55 秒、ZIP 446035 字节，证据 .cache/cap-limit-hosted-proof-20261031.json。

本轮撤回发布门与实际 ZIP 验证通过：465689 字节、42 项 CRC/全部摘要，七项产物与完整 1210.79 秒/164 VM 结果一致；12 项实际解压离线检查通过。验证证明 .cache/ipc-cancel-release-proof-20261031.json。

## 显式 ABI 常量新增审阅（2026-11-01）

tools/abi.py check-additions 要求旧目录每个项目保留原值，新增常量与显式 --allow-add constant.NAME=DECIMAL 精确相同；少审、多审、重复、值不符、修改/删除旧项均失败。它不批准布局变化，不自动推断语义兼容，原 check/diff 仍拒绝任何差异。

现有九组 ABI 专项扩展后全部通过（6.415 秒），包含 256 组独立向量逐项改变/删除旧常量、大小、偏移、种类、平台项，名称/整数/数量边界、CLI 不改输入、无工具链独立副本，以及三个真实编译头文件漂移。运行时代码、563 项 ABI 参考和七项产物与已完整通过的撤回轮次一致，没有为纯工具改动重复 VM；完整运行时结果仍为 1210.79 秒/164 VM。发布门与实际 ZIP（466773 字节、42 项）CRC/所有摘要通过；空 PATH/无 build/密钥/编译器/认证库的解压副本通过 14 项检查，包括新增允许和漏审拒绝。证明 .cache/abi-reviewed-additions-proof-20261101.json。新提交托管 CI 单独核对。

## 占用查询验证进行中（2026-11-01）

SF_LIMIT_USED=2 / sf_task_cap_usage 仅根任务查询活任务非空能力槽数，保留规范 PID、零 limit 参数和权限检查；不改变既有能力、上限或状态。根诊断观察继承 2、占满 3、关闭后 2 与退出 NOT_FOUND，普通应用查询仍 DENIED。新增常量已通过 check-additions 精确审阅，旧 563 项无删改。产品 core 6015 项检查已过，专项/完整状态见恢复文件；本轮尚未完整验证和推送。

占用查询恢复点：专项含构建 59.49 秒、6015 项 core、55043 项 IPC、ABI 九组/564 项与四次 VM 已通过。首个专项因串口测试等候旧提示符而失败，已改为等当前 used 字段后的完整行，修正后整套专项通过。完整回归尚未通过，草稿未提交推送。quota_paused=true；短期 10%、长期 32%，下次额度检查 2026-11-01T02:28:05+08:00；实际恢复后先核对 cc1db73 的真实 Windows/Linux。

额度实际刷新后恢复：短期98%、长期31%，ordinaryUsageAllowed=true。旧完整回归因额度保护中止，未当作通过；未重复已通过专项，当前只运行一套新的含初始构建完整回归。cc1db73 四项托管检查均独立核对成功；日志连接未返回正文，不据此补造运行时长或摘要。

## 根任务查询能力句柄占用（2026-11-01）

SF_LIMIT_USED=2 / sf_task_cap_usage(pid) 复用 SYS_TASK_CAP_LIMIT=21，只允许根任务查询活任务当前非空能力槽数；查询 limit 参数必须为 0，保持规范 PID、权限和死亡拒绝。按引用槽计数，零权限与高编号槽均计入，查询不修改能力表、上限、状态或调度时间。cap-limit 同时显示 limit 与 used，分别读取的快照不构成预留，降低仍以 SET 的 BUSY/成功为准。

6015 项实际 core 控制检查通过：1000 组独立位图在设置前后查询占用并核对完整状态不变，保留 BUSY、权限/高位/保留参数和槽复用。原 55043 项 IPC 准入与 40908 项 IPC 不变。legacy/modern 各四次分阶段应用实际观察继承 2、占满 3、关闭后 2，再降额/继续文件 IPC，退出后使用量和配置都 NOT_FOUND；普通应用查询占用仍 DENIED。

完整 tools/test.py 含初始构建全部通过（1230.53 秒、164 VM）；日志 build/cap-usage-resumed-full-20261101.log，结果 build/cap-usage-final-test-results.json。保留所有 CPU/FPU、调度、撤回、服务、文件、设备、签名/更新/旧事务回归，七项产物逐项相符。ABI 仅新增 SF_LIMIT_USED=2，前 563 项无删改，当前 564 项，参考/采集摘要 1a9ee8bf9e0b54d2043417d48ca47fad83d32479d14987fe8bf8173d0c2b6028。先前 cc1db73 四项 Windows/Linux 已成功；本轮新 HEAD 托管检查独立核对。

占用查询发布门与实际 ZIP 已通过：470100 字节、42 项 CRC/全部摘要，七项产物与本轮完整结果相同，14 项实际解压离线工具检查通过。新 HEAD 托管检查独立核对。

物理池页面配额草稿：实际分配器298045项、core3033项宿主已通过；只新增 SYS_SPAWN_LIMITED=23、SYS_TASK_PAGE_LIMIT=24、SF_PAGE_LIMIT_MAX=4096，前564项不变、当前567项。quota_paused=false，user_paused=false；完整验证/推送未完成。协议见 SCHEDULING.md，实际恢复状态见 .cache/progress-live.json。DeepSeek纯文本矩阵120秒超时，无可用答案或审查通过结论；独立实现/验证不依赖其输出。

物理池页面配额草稿：实际分配器298045项、core3033项宿主已通过；只新增 SYS_SPAWN_LIMITED=23、SYS_TASK_PAGE_LIMIT=24、SF_PAGE_LIMIT_MAX=4096，前564项不变、当前567项。quota_paused=false，user_paused=false；完整验证/推送未完成。协议见 SCHEDULING.md，实际恢复状态见 .cache/progress-live.json。DeepSeek纯文本矩阵120秒超时，无可用答案或审查通过结论；独立实现/验证不依赖其输出。

## 私有物理池页面预算与计数（2026-11-01）

SYS_SPAWN_LIMITED=23 在分配前配置子任务0–4096页预算，原 SfLoadPlan/默认创建保持；SYS_TASK_PAGE_LIMIT=24 仅根任务查询/设置活任务的上限与占用，低于 used 返回 BUSY，不驱逐映射。计费包含私有页和新页表，借用映射不重复计费物理页；全池耗尽仍可能失败，没有预留、CPU预算或清单内存声明自动转换。单调PID、错误回滚、死亡清零与默认复用保持。

298045项实际分配器检查覆盖1000组独立预算/交错轨迹、4096页全池耗尽、跨拥有者隔离、唯一地址/清零、页表计费、借用映射和死亡。3033项实际core控制/创建检查覆盖1000组已用/预算组合、权限/宽度/保留参数、BUSY、构造准入/回滚和默认复用。原42项内存、8022项创建及所有旧宿主保持。

含初始构建专项101.31秒/四VM已通过；完整 tools/test.py 全部通过（1192.6秒、166VM），日志build/memory-quota-final-full-20261101.log，结果build/memory-quota-final-test-results.json。新增legacy/modern各四次实际诊断，反复失败预算仍可成功创建，真实计数、精确used降低、非合作任务抢占、死亡回收/默认复用、普通拒绝、文件IPC和磁盘字节保持；FPU/调度/能力/撤回/服务/设备/签名/更新/旧事务全部保留，七项产物逐项核对。

ABI只新增SYS_SPAWN_LIMITED、SYS_TASK_PAGE_LIMIT、SF_PAGE_LIMIT_MAX，前564项无删改，当前567项，参考/采集摘要af54b2bf8424c9aed4c4faf59b8bcda98cee32ea76bcdd106aa9fe927f0e1480。协议与边界见SCHEDULING.md。本地通过不能替代本轮新HEAD托管Windows/Linux，按真实提交独立核对。

页面配额发布门及实际ZIP验证通过：476111字节、43项CRC/所有摘要，七项产物与完整结果相同，14项解压离线工具检查通过。证明.cache/memory-quota-release-proof-20261101.json；新HEAD托管结果独立核对。

IPC复制计量草稿：10041项真实IPC/独立事件和128位饱和参照、6001项core接口检查已通过。只新增常量和SfIpcStats固定24字节结构的16项目录，旧567项无删改、当前583项；不把数值审阅称为语义冻结。队列复制失败现在DENIED且保留消息。专项/完整未完成时不提交推送；协议边界见IPC.md。quota_paused=false，user_paused=false。

IPC复制计量草稿：10041项真实IPC/独立事件和128位饱和参照、6001项core接口检查已通过。只新增常量和SfIpcStats固定24字节结构的16项目录，旧567项无删改、当前583项；不把数值审阅称为语义冻结。队列复制失败现在DENIED且保留消息。专项/完整未完成时不提交推送；协议边界见IPC.md。quota_paused=false，user_paused=false。

## 实际IPC用户复制字节计量（2026-11-01）

SYS_IPC_STATS=25 仅根任务读取固定24字节SfIpcStats版本1，两个64位全局计数分别在UINT64_MAX饱和。有效能力后的成功SEND输入复制即计费，之后拒绝不倒扣；只给实际成功输出复制计费，内部队列/撤回/普通系统调用和查询本身不计。队列输出复制失败现在DENIED且保留消息。它测实际完整消息复制字节，不是payload/业务成功数、延迟或吞吐优化。

10041项实际IPC检查由独立成功复制事件日志与128位饱和参照验证，含1000组坏格式/期限/满队列/失败复制/队列与直接交付/撤回/撤销轨迹、完整状态/输出保护和panic边界；6001项实际core接口检查含1000组参数/成功/失败复制、完整64位值与普通先拒绝。含构建65.48秒/四VM专项已通过。

最终tools/test.py含初始构建完整通过（1246.1秒、168VM），日志build/ipc-stats-final-full-20261101.log，结果build/ipc-stats-final-test-results.json。新增legacy/modern两VM各四次真实往返/计数与只读输出检查；普通拒绝、页面/句柄预算、撤回/文件/回收和磁盘字节保持。全部原CPU/FPU/服务/设备/签名/更新/旧事务回归保留，七项产物逐项相符。

ABI只追加两个常量和SfIpcStats布局的16个项目，旧567项无删改，当前583项，参考/采集摘要e997517a9410dc1a02ef0a8a9fbf7350d7a88466b088ac23981f57514bd503c5。布局用独立<IIQQ核对，显式常量审阅命令不能自动批准结构元数据。新HEAD托管Windows/Linux独立核对。

前一页面预算d3001aa的四项Windows/Linux托管检查已独立核对成功，证明.cache/memory-quota-hosted-proof-20261101.json；本轮计量新HEAD仍另行检查。

IPC计量发布门与实际ZIP验证通过：CRC/全部摘要、七项产物相符，14项实际解压离线工具检查通过。证明.cache/ipc-stats-release-proof-20261101.json；记录验证状态后重新打包并核对最终副本，新HEAD托管检查独立核对。

任务槽复用清理草稿：在原Frame和FP初始化基础上，已准入的新拥有者获得清零内核栈前缀，原活父任务的内核栈保持。清除放在创建路径，退出路径仍使用该栈时不擦除。1000组脏栈/FP复用宿主场景和实际FPU复用VM验证；API/583项ABI不变。当前专项/完整状态见恢复文件，不把未完成工作当成通过推送。quota_paused=false，user_paused=false。

任务槽复用清理草稿：在原Frame和FP初始化基础上，已准入的新拥有者获得清零内核栈前缀，原活父任务的内核栈保持。清除放在创建路径，退出路径仍使用该栈时不擦除。1000组脏栈/FP复用宿主场景和实际FPU复用VM验证；API/583项ABI不变。当前专项/完整状态见恢复文件，不把未完成工作当成通过推送。quota_paused=false，user_paused=false。

用户最新边界：只完成当前内核栈清理的验证、正常推送与CI核对，然后停手；自动任务已提前暂停以防新轮次启动。finish_current_then_stop=true，不开始新开发。

## 任务槽复用的内核栈清理（2026-11-01）

有效计划取得单调PID、准入目标槽后，为新拥有者清零内嵌内核栈，再初始化FP与返回Frame。清除不放在退出路径，避免擦除仍在使用的活动栈；无效计划/PID耗尽不修改未准入槽，活父任务的栈保持。API、583项共享ABI和物理池计费边界不变。

10022项真实task_new宿主检查通过：保留原PID边界/构造失败与1000组PID轨迹，在1000组脏FP/内核栈槽复用中检查清零前缀、对齐FP初值和完整父栈保持。含构建78.84秒/两FPU VM专项已通过。完整tools/test.py含初始构建全部通过（1268.57秒、168VM），日志build/kstack-final-full-20261101.log，结果build/kstack-final-test-results.json；全部旧CPU/FPU、调度、预算、IPC计量/撤回、文件、服务、设备、签名/更新和旧事务回归保留，七项产物逐项相符。新HEAD托管CI单独核对。

按用户最新指示，本轮是最后收尾：停止其余实现/测试，spiritfoxos-2保持PAUSED。只完成本轮正常发布和新HEAD CI核对；未经再次明确继续，不因额度刷新开始新开发。

本轮发布门、实际ZIP的CRC/全部摘要和14项解压离线工具检查通过；记录收尾与暂停状态后重新打包核对最终副本，新HEAD托管CI单独核对。自动任务保持PAUSED，不开始下一轮。

## 网络中断、DHCP、连接对象与双设备授权（2026-11-07）

内核新增 `SYS_IRQ_ACQUIRE=29`、`SYS_IRQ_RELEASE=30`、`SYS_IRQ_WAIT=31`。取得中断时按 PCI 配置 `0x3C` 的 line 写入 IOAPIC 重定向表（固定向量 `0x50`、PCI INTx 低电平/电平触发、目标 BSP），同时解除 8259 对应的 PCI 中断线并保留主片级联；等待方以 `wait_deadline` 阻塞，设备中断或超时经 `ipc_deadlines` 唤醒。`kernel/memory.c` 为 IOAPIC 建立独立映射页，避开与 LAPIC/VT-d 同处的 2 MiB 窗口；SMP 的 IPI 迁移到 `0x70/0x71`，让出 8259 重映射后的 `0x20..0x2F`。

q35 的固件写入 `0x3C=0x0B`，但实际 PIRQ 落在 GSI 10；早期只预置 GSI 16–23 时设备 ISR 已置位而 CPU 收不到中断。改为预置 GSI 9–23 并解除整段 PCI 中断线屏蔽后，`qemu_net_test.py` 的 `[NET] interrupt-driven` 与 `ifconfig` 的 `irq=1→3` 稳定成立，i440fx 对照同样投递。

virtio-net 驱动取得 INTx 后把 avail ring `flags` 从 1（抑制中断）改为 0，并在所有等待循环调用 `SYS_IRQ_WAIT`（1 tick 超时后回退队列轮询）。DHCP 由 `rust/sfcore` 构建/解析 DISCOVER/OFFER/REQUEST/ACK，超时回退静态地址；连接对象上限 8 个，投影到 `/net/info`、`/net/connections`。

`qemu_net_test.py --disk` 同时挂载 `build/storage.img` 与网卡：日志出现磁盘 `[DEV] bdf=0x28`、网卡 `[DEV] bdf=0x30` 两次授权，`STORAGE READY` 后磁盘应用在网络激活期间仍可运行，证明两个设备槽、DMA arena、IOMMU 窗口与中断线不再互斥。

回归：`tools/test.py --skip-build --host-only`（ABI 600 项）、`qemu_test.py --memory 256`、`qemu_iommu_test.py`、`qemu_smp_test.py`、`qemu_net_test.py` 与 `--disk` 全部通过。ABI 只追加 3 个常量，无既有条目删改。

## P0 额度保存点（2026-11-11T16:29:45.989192+08:00）

quota_paused=true，user_paused=false。已保存本轮代码、验证状态与下一步到 `.cache/progress-live.json`；本聊天本地测试树已停止（`.cache/ns-handles-quota-stop-20261111.json`）。完整回归尚未通过，额度中断不计为通过；不提交推送未验证实现。 两窗口均高于 20% 且 ordinaryUsageAllowed=true 后恢复，等待实际阻碍窗口重置后的检查。

暂停原因补充：周期额度接口短暂返回不可解析数据，按“额度缺失即保存暂停”规则停止本聊天测试树；不是客户机断言失败。随后接口恢复，短期剩余 37%、长期 18%，未达到暂停后的两项均高于 20% 恢复门槛。下次复查按实际长期 resetsAt 后一分钟：2026-11-11T22:27:38+08:00（Asia/Shanghai）。已有 `518470d` 四项托管通过证明保持，本轮未完成回归的修改没有提交推送。

## 管理器策略工作树额度保存点（2026-11-13T00:13:33.357343+08:00）

quota_paused=true，user_paused=false；本聊天测试树已停止，证明 `.cache/policy-quota-stop.json`。已交付结果与当前工作树分别保存在 `.cache/progress-live.json`；本次中断不算完整通过，不推送未验证实现。服务是否已接入及已完成验证按恢复文件区分，仅实际两窗口均高于 20% 且普通使用允许后恢复。

暂停时补核：PR #16 / 40ac6da 已由作者合并，四项 Windows/Linux 托管检查全部成功。
作者 main 已前进到 84fa9e0，新增 GOALS.md、硬件/镜像和 4096 字节 IPC 等变更，尚未
并入当前策略草稿。恢复必须先阅读新目标并保留作者修复；当前完整测试因额度停止，
不能计为通过或直接沿用旧 646 项假设发布。下一次按实际短期重置后一分钟，
北京时间 2026-11-13 02:29:33 检查真实额度；当前没有本聊天测试/VM 留存。


## 当前恢复与验证边界（2026-11-16）

quota_paused=false。中断记录已保留，恢复后重新取得初始构建/全宿主和真实围栏 E2
证明，命名空间/Linux/USB专项通过；没有把中断、来源分支或旧提交结果计作当前完整通过。
当前无运行中的本地测试，签名夹具已还原；下一步按已批准草稿流程核对精确提交的完整
托管和实际发布产物，之前不称完整/发布通过，不自行合并。动态进度在工作区恢复文件中。


## 2026-11-17 PR29 待审与候选只读检查接续

PR29 精确 `74b621b` 的 Windows/Linux push/PR 四项托管检查成功；Windows PR 完整回归 4543.58 秒。实际发布包 14307600082 已独立校验 GitHub 摘要、ZIP 安全路径与 CRC、固定提交的 46 项配方/摘要、7 个运行产物、ABI674、31 份文档及 14 项隔离离线检查，已转为待审；本地完整回归仍不声称通过。PR30 精确 `7841e70` 四项托管检查也已成功，独立产物核验待完成，仍为草稿。

下一切片仅在已确认停止且旧能力关闭后只读检查固定包，不激活、不创建服务或授予能力。候选宿主所有者检查 216690 项/67 例通过；8 个真实签名夹具、实际验证/映像规划共 688 项通过。间接信任表与源/暂存/输出重叠均拒绝；新增拒绝路径后的生产构建、发布证据门与 8 次真实访客专项正在接续，尚未通过且未提交推送。此前启动被自动审批的额度错误拦截、没有执行；额度刷新后才重新启动。动态进程及证据见 `.cache/active-work.json` 与 `.cache/progress-live.json`。


2026-11-17 接续：候选检查的新生产构建、实际终止证据门和八次真实启动共
211.81 秒通过，检查保持围栏、旧能力关闭及盘字节不变，七个生产产物已还原。
新的 E1 记录 688 项实际签名检查，完整宿主与 27 项发布门负例正在核对，
本地完整回归仍未通过。PR30 旧 `7841e70` 的四项托管检查成功，但上传包缺少
门禁要求的原始 bundle.bin/payload.S/kernel.elf；独立审计保留失败，没有替代字节。
仅 CI 上传与说明的后续 `f6a108e` 已正常推送 PR30，运行时代码未改，等待该新提交
检查与产物；不得把旧提交全绿沿用为新提交已绿。候选切片仍单独准备草稿。


候选切片追加完整宿主 `--skip-build --host-only` 143.23 秒通过，包含强制八个签名夹具的688项验证及27项实际发布门检查。宿主结果的访客字段仍为空，未合成为虚假的完整报告；先前独立八次E2结果的20来源与七产物摘要仍逐项匹配。完整托管及发布包验证待草稿PR实际运行。


2026-11-17 下一私有候选切片：新增候选探测/丢弃106/107，实际ABI677采集证明旧675项保持。只授予新私有IPC端点、没有驱动或bundle能力，普通元数据请求必须认证拒绝，正常丢弃退出及能力回收后仍不激活。首次生产构建通过，随后补充元数据拒绝和故障夹具后的构建/真实访客正在运行；不可沿用首构建为最终证明。纯解析器4173项和Root拥有者408849项E1通过，旧550项解析/642533项拥有者基线不变。前三次E1失败均为测试夹具期望错误（默认guard状态、计数器域、把RUNNING哨兵当未知宽值），失败原样保留；修正夹具后通过，未弱化生产校验。动态进度及进程见.cache恢复文件。


2026-11-17 私有空闲候选原型接续：首次真实访客和诊断重现了死任务槽覆盖导致
旧PID退出记录消失的问题。按创建前/后阶段修正并保留严格的既有死亡与退役证明后，
实际构建+新8启动+旧终止8启动350.17秒通过；24份新来源、22份旧来源与七产物均
冻结/恢复，未使用MOUNT、驱动授权、kill或激活。新增任务记录遗忘E1后拥有者为
437812项，解析4173项，旧550/642533基线保持。49项实际新证据门的合成夹具已修正
并通过（原草稿有无效变异与计数错误，保留），30项终止证据门通过。最新全宿主正在
运行，完整本地/托管/发布包依然未完成。当前仅在私有分支准备后续草稿。


空闲候选最终全宿主172.11秒通过，含ABI677九组漂移/编译比较、49项新门禁及30项终止门禁。用实际宿主记录及两套真实访客报告执行原生产发布门对应片段，22/24来源和七份原始产物逐项摘要通过；未伪造完整结果，宿主文件的访客字段仍为空。完整本地/托管/全发布门仍未通过，按已授权草稿+托管完整路线继续。


2026-11-17托管交付：PR31固定3e361d2的四项Windows/Linux检查及实际原始产物审计均通过，已转待审。产物14324497955核对GitHub摘要、47项固定配方、ABI675、32份文档、七运行产物及门禁所需原始bundle/payload/kernel和14项离线工具检查。此证明属于固定3e/675，不能用于当前未提交的678快照原型。


2026-11-17恢复点：PR29/30/31已按各自精确提交通过四项托管和独立真实产物审计并待审；PR32固定9c6b281仍须查Windows与原始产物。当前未提交快照108/ABI678原型，旧677项实际保留；生产构建、95信任指纹独立向量、8197解析、87真实缓存零IO、170613拥有者E1通过。新错误回复四启动及正常围栏已通过，24VM组合仍在运行，尚不算完整通过；首批因来源夹具仍固定9项在进入VM前失败，已按22项更新并实过93项AST，保留原失败。未提交/推送，工作树及ZIP检查点在.cache恢复文件；不要以旧675/677的CI证明当前678。


2026-11-18 GUI后续（本地专项通过，托管待新head）：PR37/d9f6249的USB已真实通过，但GUI的Root ready与WM app FILES多段日志交错导致完整注册状态缺失。诊断来自同head失败原始作业/ZIP，修复两处为单次SYS_LOG完整行；保留30秒严格内容等待。其他head通过不能代替本修复的实际验证，仍为草稿。

本轮冻结源码初始构建+全宿主245.84秒，三次实际GUI、一次真实截图（23像素探针/五次捕获）和USB均通过；批次308.31秒且源码不变。完整本地VM仍未验证，正常推送后以新head四项托管及原始产物独立审计为ready门。


## 主分支合并时保留的 CI 记录

2026-11-18 CI后续修复（本地专项通过，托管待新head）：PR37 Windows PR在USB鼠标输入断言失败；同head push通过不替代该失败。实际QMP显示默认PS/2而USB HID未选中，现显式选择并回读，GUI started移至指针初始化之后，测试要求反向坐标变化。PR38 Windows PR另因90分钟硬时限取消，完整作业预算调整为120分钟，单VM期限和完整清单保留；CI文档配置同步。源码冻结初始构建+全宿主382.29秒、三次真实USB和一次GUI均通过；整个本地批次417.01秒且源码不变。六组真实选择函数合成契约与两份文档YAML逐字匹配通过。仅此范围通过，本地完整VM仍未验证；正常推送草稿后核对新head完整CI，未把旧绿色或取消记录算通过。
