# SFRWFS1 接入 sf-fs（Phase 1：挂载 + 文件读写）

## Context

SFRWFS1 格式核心 v1.1（`include/sfrw.h`、`services/sfrw.c`）已完成并经宿主故障注入验证，但尚未接入任何服务。用户明确选择“直接接入 sf-fs”路线。本次交付第一个有界切片：

- sf-fs 能在真实 512B 扇区块设备上探测、挂载 SFRWFS1（COW + 日志重放）。
- 以 `/disk` 发布该卷，支持**已有文件**的读、写、截断，写入经真实块设备落盘并在重启后保留。
- 新增 `mkfs /disk` 对空白可写盘格式化并写入种子文件 `/etc/readme.txt`。
- 目录创建/删除/改名**不在本切片**：SFRWFS1 目录发布为只读，`write` 对不存在路径仍返回错误。

不改变 SFRFS1/SFRFS2 只读路径与 persist 事务卷语义。

## 设计

### 1. 块路径与适配

- `include/sf.h` 追加内部操作码（显式值，避免影响既有常量）：
  `OP_FS_BLOCK_WRITE=117`、`OP_FS_BLOCK_FLUSH=118`、`OP_FS_FORMAT=119`。
- `services/storage.c` 的 broker 增加写/刷盘分支：
  - 仅接受 `from==fs_pid`、既有 flags/size/cap 校验；`OP_FS_BLOCK_WRITE` 校验 `offset==lba*512+half`、`half∈{0,256}`、`length==256`、`lba<capacity/512`，并要求 `write_grant && driver_pid`（`mkfs` 挂载前也需放行，不能用要求 `mounted` 的 `sector_write`）。
  - 直接组装 `OP_BLOCK_WRITE` 交给驱动；写范围由驱动单次 `OP_BLOCK_WRITE_RANGE` 兜底，broker 不自行放宽。
  - `OP_FS_BLOCK_FLUSH` 仅要求 `write_grant && driver_pid`。
- 新文件 `services/fs_rw.h`：头文件内联的 4096B↔512B 适配（每块 8 个扇区），`SfRwIo{read,write,flush,context}` 与 `sf_rw_io_dev()`；sf-fs 与宿主测试共用。
- `services/fs_main.c` 增加 `sector_write`/`sector_flush`（沿用两半 256B 请求模式）与 `SfRwIo` 绑定。

### 2. sf-fs 挂载与发布

- `include/fs_format.h` 增 `SF_FS_FORMAT_SFRWFS1 3`；不改 `sf_fs_mount_auto` 的 SFRFS1/2 分支。
- `fs_main.c` 的 `OP_FS_MOUNT`：
  - 用适配层读块 0，识别 `"SFRWFS1\0"` 后走 `sf_rw_mount`；失败先 `sf_rw_fsck` 再重试，仍失败按 `SF_BAD_FORMAT` 关闭。
  - 可写标志经请求消息 `m.handle` 传入（0/1），回复 `handle=0`、`mode=3`、`length=0`；SFRFS1/2 保持 `handle=fs.count`。
  - 静态存储用 union 复用现有 `verify[SF_READFS_FILE_MAX]`（两者互斥），避免突破 `tests/integration/test_namespace_ownership.py` 的 1280 KiB 载入预算。
  - `OP_FS_STOP`：`sf_rw_fsync` 后清 `rw.mounted`，并让 `ENTRY/FIND/READ` 在 SFRWFS1 已挂载时返回 `SF_INVALID`（无 readfs 表）。
- `services/namespace_runtime.h/.c`：
  - 新增 `sf_nsv_attach_rw(Sfrw*, int writable)` / `sf_nsv_detach_rw()`；后端 `read/write/truncate` 对 `index & 0x80000000` 的 inode 调用 `sf_rw_read/write/truncate(..., uid=0)`，其余保持 readfs/broker 原逻辑。
  - `sf_nsv_publish_rw()` 以 BFS（静态队列，每项 `path[96]`）遍历目录，父先子后调用 `sf_ns_mount_publish`；`external=0x80000000|inode`；文件 `readonly=writable?0:1`，目录恒 `readonly=1`（拒绝创建/删除）；路径 ≥96B 或节点超 `SF_NS_NODE_MAX` 时失败关闭。
  - `OP_NS_UNMOUNT` 成功后 detach，并 fsync 卷。

### 3. sf-init 侧

- `services/storage.c`：
  - `mount_disk_view` 先读扇区 0；若为 SFRWFS1：要求可写时先 `sf_storage_write_range(0, capacity/512)`，跳过 SFTXN1 校验，`OP_FS_MOUNT` 传 `offset=0`、`mode=3`、`handle=write_grant`；成功后置 `disk_sfrw=1`。
  - 非 SFRWFS1 完全维持现有 persist 分支。
  - 新 API `sf_storage_format()`：要求 `write_grant`、未挂载、扇区 0 全零；`fs_start/fs_attach`、设写范围、发 `OP_FS_FORMAT`；不置 mounted，随后由 `sf_storage_mount()` 正常挂载/发布。
  - 新查询 `sf_storage_sfrw()`；`sf_storage_unmount/stop` 清理该标志。
- `services/init.c`：
  - `fs_call` 的 MOUNT 回复校验接受 `mode==3` 且 `handle==0`。
  - 新增 shell 命令 `mkfs /disk`：`sf_storage_format()` 成功后立即 `sf_storage_mount()`，输出 `mkfs: OK`；更新 help。
  - persist attach（约 `init.c:1725`）与 `sf_storage_write_tests`、`linux_compat_tests(storage==0)` 在 `sf_storage_sfrw()` 时跳过（避免空 SFRW 盘缺库触发断言）。
- `include/storage.h` 导出新 API。

### 4. mkfs 与挂载时序

- 空白可写盘首启：自动挂载失败但不影响 shell；`mkfs /disk` 重新 `fs_start/attach`、设写范围、格式化、写种子文件，再正常挂载。
- 第二次启动：自动识别并挂载 SFRWFS1，测试**不再发送** `mount /disk`（会 `SF_BUSY`），直接 `cat`。
- 写范围每个驱动生命周期只设一次，mkfs 与 mount 统一 `(0, capacity/512)`；persist 卷不受影响。
- `OP_FS_FORMAT` 拒绝：已挂载、非空卷、`capacity/4096 ∉ [128,65536]`。

### 5. 镜像与测试

- `tools/build.py`：
  - sf-fs 源列表加入 `services/sfrw.c`（CRYPTO 已含 sha256）。
  - 生成 4 MiB 全零 `build/storage-rw.img`。
- 新增 `tests/host/test_fs_rw.c`：512↔4096 适配（部分块 RMW、flush 计数、错误传播）、`sf_rw_format`→`mount`→`create`→`write`→`read`→`truncate`、只读设备写失败、格式化参数负例；注册到 `tools/test.py` 的 `host_test`。
- 新增 `tests/qemu/qemu_sfrwfs_test.py`：复制 pristine `storage-rw.img`，以 `writable=True` 启动；`mkfs /disk` → `cat /disk/etc/readme.txt`（种子）→ `write` 修改 → `unmount /disk` → `shutdown`；同一镜像重启 → 自动挂载 → `cat` 读回新内容；断言镜像哈希变化且日志含 format 3 / `BOOT TESTS PASSED`。注册到 `tools/test.py` 的 QEMU 列表。
- ABI：`tools/abi_snapshot.c` 未收录任何 `OP_FS_*`，且只在显式 `U()` 时变化；本次不新增 `U()`，`abi/x86_64-current.json` 与 682 项计数保持不变（实现后运行 capture 确认 diff 为空）。

## 主要文件

- `include/sf.h`、`include/fs_format.h`、`include/storage.h`
- `services/fs_rw.h`（新）、`services/fs_main.c`
- `services/namespace_runtime.h/.c`
- `services/storage.c`、`services/init.c`
- `tools/build.py`、`tools/test.py`
- `tests/host/test_fs_rw.c`（新）、`tests/qemu/qemu_sfrwfs_test.py`（新）
- `docs/architecture/WRITABLE_FS.md`、`docs/project/PROGRESS.md`、`docs/project/STATUS.md`

## 验证

1. `python3 tools/build.py`：sf-fs 模块链接与 RW 段预算通过；`build/storage-rw.img` 生成。
2. `python3 tools/test.py --host-only`：全量宿主回归（含 `test_fs_rw`、`test_sfrw`、`test_namespace_*`、ABI 快照）通过。
3. `python3 tests/qemu/qemu_sfrwfs_test.py`：两次启动读写回环通过；再跑 `python3 tools/test.py` 确认既有 QEMU 用例（只读 /disk、persist）无回归。
4. 检查 `tests/integration/test_namespace_ownership.py` 的 sf-fs 载入页数仍在 1280 KiB 内；若接近上限，先确认 sfrw 静态量已 union、发布队列为 96B/项。

## 非目标（本切片）

- SFRWFS1 上的 mkdir/unlink/rmdir/rename/硬链接（目录恒只读）。
- 按 inode 的 uid/gid/mode 精确投影（当前沿用 namespace 默认 0644/root，非 root 写被权限层拒绝）。
- 并发挂载、崩溃后自动 fsck、多卷/第二块盘、把 SFRWFS1 作为根或启动卷。
