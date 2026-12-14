# 通用可写文件系统 v1（SFRWFS1）实施计划

## Context

SpiritFoxOS 现有磁盘格式 SFRFS1/SFRFS2 只读（[readfs.h](file:///home/fwqfzqaz/work/SpiritFoxOS/include/readfs.h)、[fs_format.c](file:///home/fwqfzqaz/work/SpiritFoxOS/services/fs_format.c)），可写持久化只有 5×16 KiB 的双银行事务卷（[txn.h](file:///home/fwqfzqaz/work/SpiritFoxOS/include/txn.h)、[txn.c](file:///home/fwqfzqaz/work/SpiritFoxOS/services/txn.c)）。本轮交付**自包含、可宿主测试的通用可写文件系统格式核心 v1**，即 GOALS 中格式层的可写文件系统切片；暂不接入 `sf-fs` 服务进程。

设计原则沿用仓库约束：容量有界、错误显式、失败关闭；每个写/刷盘边界可注入故障验证崩溃一致性；不引入设计文档之外的新组件。

## 交付物

| 文件 | 内容 |
| --- | --- |
| `include/sfrw.h`（新增） | SFRWFS1 常量、磁盘布局注释、设备 vtable、`Sfrw`、`SfrwStat`、`SfrwFormatOptions`、`SfckReport`、API |
| `services/sfrw.c`（新增） | 格式、挂载/日志重放、路径与权限、COW 写、目录、重命名、配额、fsck |
| `tests/host/test_sfrw.c`（新增） | 内存设备上的功能、负例、损坏修复与逐边界故障注入测试 |
| `tools/test.py` | 在 `test_txn_compat` 后注册 `host_test('test_sfrw','tests/host/test_sfrw.c','services/sfrw.c',no_unused=True)` |
| `docs/architecture/WRITABLE_FS.md`（新增） | 格式表、限额、提交协议、fsck、权限/配额/rename、验证边界、非目标 |
| `docs/README.md` | 在“文件、会话与存储”索引加入 WRITABLE_FS 链接 |
| `docs/project/PROGRESS.md`、`docs/project/STATUS.md` | 追加 2026-11-27 的 v1 格式核心条目，明确“仅核心库，服务集成待续” |

## 1. 格式布局（`include/sfrw.h`）

块 4096 B，设备按块读写，`block_count ∈ [128, 65536]`（最大 256 MiB）。

| 区域 | 块 | 说明 |
| --- | --- | --- |
| 主超级块 | 0 | 4064 B 内容 + 32 B sha256 |
| 备份超级块 | 1 | 与块 0 相同 |
| inode 表 | 2..33 | 32 块 × 32 inode × 128 B = 1024 inode |
| 块位图 | 34..35 | **2 块**（65536 位；修正摘要中 1 块的笔误） |
| 日志 | 36..99 | 头块 36 + 最多 16 个 4 KiB payload |
| 数据区 | 100.. | 目录块、文件数据、间接块 |

保留常量：`SF_RW_MAX_INODES 1024`、`SF_RW_INODE_BYTES 128`、`SF_RW_INODES_PER_BLOCK 32`、`SF_RW_DIRECT_BLOCKS 12`、`SF_RW_INDIRECT_ENTRIES 1024`、`SF_RW_FILE_MAX ((12+1024)*4096)`、`SF_RW_NAME_MAX 95`、`SF_RW_PATH_MAX 255`、`SF_RW_JOURNAL_MAX 16`、`SF_RW_QUOTA_MAX 8`、`SF_RW_UID_TRACK 16`、`SF_RW_ROOT 1`。

超级块字段（小端）：
`magic "SFRWFS1\0" @0`、`version=1 @8`、`block_bytes=4096 @12`、`block_count @16`、`max_inodes=1024 @20`、`inode_table_block=2 @24`、`bitmap_block=34 @28`、`journal_block=36 @32`、`journal_blocks=64 @36`、`data_block=100 @40`、`generation u64 @44`、`root_inode=1 @52`、`free_blocks @56`、`free_inodes @60`、`default_quota_blocks @64`、`default_quota_inodes @68`、`quota_count @72`、保留 @76、`quota[8]{uid,blocks,inodes,reserved} @80..207`，其余清零，`sha256(前 4064 B) @4064`。

inode 128 B：`mode u16 @0`（`0x4000` 目录 / `0x8000` 文件，低 12 位权限）、`links u16 @2`、`uid @4`、`gid @8`、`size u64 @12`、`flags @20`、`direct[12] @24`、`indirect @72`、保留 52 B。inode 0 保留，inode 1 为根目录。

目录项 128 B：`inode u32 @0`、`name_len u8 @4`、`type u8 @5`（1 文件 / 2 目录）、保留 u16、`name[120] @8`；名字长度 1..95，仅可打印 ASCII，禁止 `/`、`\`、`.`、`..`；`inode==0` 表示空槽。根目录含 `.`/`..` 且都指向 inode 1；目录大小按整块计。

日志头块 36：`magic "SFRWJ1\0\0" @0`、`version=1 @8`、`state=1 @12`（提交态）、`seq u64 @16`、`count u32 @24`、保留 @28、`targets[16] u32 @32`、`lengths[16] u32 @96`（固定 4096）、`payload_sha256[16][32] @160..671`，其余清零，`sha256(前 4064 B) @4064`；payload 在块 37 起按槽位存放。

## 2. API（`include/sfrw.h`）

```c
typedef struct { int (*read)(void*,uint32_t,uint8_t*); int (*write)(void*,uint32_t,const uint8_t*);
                 int (*flush)(void*); void* context; } SfrwDev;
typedef struct { uint32_t block_count, default_quota_blocks, default_quota_inodes; } SfrwFormatOptions;
typedef struct { uint32_t inode, mode, uid, gid, links, blocks; uint64_t size; } SfrwStat;
typedef struct { uint32_t checked_inodes, used_inodes, used_blocks, free_blocks, free_inodes,
                 lost_inodes, unreachable_blocks, duplicate_blocks, bad_entries, fixed_links, repaired; } SfckReport;
```

- `sf_rw_format(Sfrw*, SfrwDev, const SfrwFormatOptions*)`：写超级块/备份、清零 inode 表与位图、写根 inode 与根目录块、刷盘；不自动挂载。
- `sf_rw_mount(Sfrw*, SfrwDev)`：首选主超级块，损坏时回退备份；重放有效已提交日志；严格校验位图/空闲计数/inode；失败返回 `SF_BAD_FORMAT`。
- `sf_rw_fsck(Sfrw*, SfrwDev, SfckReport*)`：宽松加载 + 重放 + 重建位图/清理丢失 inode/修正链接计数/删除坏目录项，按 ≤16 目标分批提交，幂等。
- `sf_rw_open(Sfrw*, const char*, uint32_t uid, uint32_t flags, uint32_t *inode)`；`SF_RW_READ/SF_RW_WRITE`。
- `sf_rw_create`、`sf_rw_mkdir`（uid、mode）、`sf_rw_stat`、`sf_rw_readdir`。
- `sf_rw_read/write(Sfrw*, inode, uid, offset, buf, len)`、`sf_rw_truncate(Sfrw*, inode, uid, bytes)`、`sf_rw_fsync`。
- `sf_rw_unlink/rmdir/rename(Sfrw*, path..., uid)`、`sf_rw_set_quota(Sfrw*, caller_uid, target_uid, blocks, inodes)`。

错误统一用 `sf.h` 的 `SF_*`（`SF_INVALID`、`SF_DENIED`、`SF_NOT_FOUND`、`SF_NO_SPACE`、`SF_BAD_FORMAT`、`SF_COMMIT_UNCERTAIN` 等）。

## 3. `services/sfrw.c` 实现要点

1. **基础工具**：`zero`、路径规范化（绝对路径、无空段/`.`/`..`、总长 ≤255）、名字校验、位图 get/set/count、inode 解编码、`meta_read/meta_write`（已暂存目标从日志 payload 读回）。
2. **COW 写**：写文件时对每个被触及逻辑块分配新块，写入新内容（部分块先读旧内容补零），更新 inode/间接块指向；旧块在同一提交的位图中释放。数据块先写并 `flush`，随后只提交元数据，从而崩溃后只能看到旧指针或新指针，不会出现半写数据。`truncate` 只改元数据并释放块，扩展产生稀疏洞。
3. **日志提交**：目标上限 16。`stage_block`：若日志未清空先写零头并刷盘；把 payload 写入日志槽、记录目标/哈希。提交顺序：写 payload（暂存时）→ 写零头（如需要）→ 写已提交头并 flush → 逐目标应用（读 payload 写到目标）→ flush → 写零头并 flush。任一步失败：`mounted=0`，返回 `SF_COMMIT_UNCERTAIN`。超级块（块 0/1）与位图（块 34/35）作为普通日志目标原子更新；`generation` 每次提交 +1。
4. **路径与权限**：逐级解析目录；目录需 `x`，创建/删除/改名父目录需 `w|x`，读文件需读位，写/截断需写位；uid 0 绕过；owner 匹配用 owner 位，否则用 other 位（v1 不使用组位，文档注明）。
5. **目录**：`dir_lookup`、`dir_add`（满时分配新目录块并扩大 size）、`dir_remove`（置 inode 0，不收缩）；`mkdir` 初始化 `.`/`..` 并更新父目录链接计数；`rmdir` 仅允许空目录（只含 `.`/`..`）。
6. **rename**：一次提交内暂存源/目标目录块、相关 inode 块、位图、超级块；支持同目录改名、跨目录、替换已存在文件、替换空目录；更新被移动目录的 `..` 与双方链接计数；拒绝把目录移入自身子树、拒绝替换非空目录。
7. **配额**：挂载时扫描 inode 计算每 uid 占用（最多 16 个 uid；超出则挂载失败 `SF_NO_SPACE`）；默认配额 + 8 个覆盖项；uid 0 豁免；创建检查 inode 配额，分配块检查块配额（COW 按净增减计），返回 `SF_NO_SPACE`。`set_quota` 仅 uid 0。
8. **挂载校验**：超级块 magic/版本/几何常量/校验和；备份回退；日志若 magic 与校验和有效且 `state==1`，逐项校验目标范围（不得落入日志区）、长度、payload 哈希，然后幂等重放并清头；位图保留位必须置位、空闲计数必须与位图一致、inode 字段与块指针合法，否则 `SF_BAD_FORMAT`（交给 fsck）。
9. **fsck**：先宽松加载并重放；遍历根目录标记可达 inode，校验坏目录项并删除；第二遍只为可达 inode 建引用位图，检测重复块；清理不可达 inode、重建位图与空闲/配额计数、修正目录链接计数；按批提交。报告包含 `duplicate_blocks`、`unreachable_blocks`、`lost_inodes`、`bad_entries`、`fixed_links`、`repaired`。
10. **`Sfrw` 结构**：设备、几何/计数、`bitmap[8192]`、4 KiB 读写缓冲、日志暂存表、uid 占用表，以及 fsck 用的 `ref[8192]` 与最多 1024 项的 inode 队列；约 25 KiB，测试中静态分配。

## 4. 测试（`tests/host/test_sfrw.c`）

内存设备用 `block_count=512`（2 MiB）：`stable/cache/baseline` 各 2 MiB + dirty 位图；故障模型同 [test_txn.c](file:///home/fwqfzqaz/work/SpiritFoxOS/tests/host/test_txn.c)：flush 前任意子集/撕裂写入可落盘，可指定失败边界与模式 0/1/2。

覆盖：
- format 参数负例；格式化后挂载；根目录 stat/readdir 含 `.`/`..`；坏主超级块回退备份、双坏拒绝。
- create/write/read；跨 12 个直接块与间接块；稀疏洞读零；truncate 缩/扩；`SF_FILE_MAX` 与容量上限；未打开/无权限写。
- mkdir 嵌套、readdir、rmdir 非空失败、unlink、重复创建、缺失路径、非法名字/路径。
- 权限：owner/other、目录 x 与父目录 w|x、uid 0 绕过。
- 配额：设置小配额后 inode/块超限返回 `SF_NO_SPACE`；uid 0 不受限；`set_quota` 非 root 拒绝。
- rename：同目录、跨目录、替换文件、替换空目录、移动目录后 `..` 正确、拒绝移入子树、拒绝覆盖非空目录。
- fsck：干净卷报告零修复；注入坏 inode 指针/重复块/不可达 inode/坏目录项后修复，再挂载并读取正常文件。
- 崩溃一致性：以 create+write 与 rename 为样本，对每个写/刷盘操作边界 × 3 种故障模式注入，重挂载（必要时 fsck）后断言“旧状态或新状态”二者之一，文件内容不得混合；日志已提交后中途失败必须重放为新状态。
- 输出 `SFRW PASS: N checks, ...`。

## 5. 验证

1. 定向编译运行（与 `host_test` 同参数）：
   `python3 -c "import sys;sys.path.insert(0,'tools');import build;build.run(['-target',build.HOST,'-g0','-O2','-Wall','-Wextra','-Werror','-DSF_HOST_TEST','-Wno-unused-parameter','-Iinclude','-Ibuild','-Ivendor/monocypher','tests/host/test_sfrw.c','services/sfrw.c',build.rust_lib('host'),'-o','build/test_sfrw'+build.EXE])"`，随后执行 `build/test_sfrw`。
2. 回归：`python3 tools/test.py --host-only`（不跑 QEMU），确认新测试及既有测试均通过。
3. 检查 `-Wall -Wextra -Werror` 零告警；不引入 `<string.h>`，仅用 `sf.h`/`package.h` 声明。

## 非目标（在文档中明确）

- 不接入 `sf-fs`/`namespace` 服务、不新增 IPC 操作码或 ABI 常量、不改 `build.py` 的 `sf-fs` 镜像组成。
- 不提供并发/多线程挂载、崩溃后自动 fsck、扩展属性、硬链接、组权限与 ACL。
- 格式核心 v1 通过宿主故障注入验证；真实块设备与 QEMU 集成留待后续切片。
