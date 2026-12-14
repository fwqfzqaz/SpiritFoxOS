# SFRWFS1 v1.1 加固与能力补齐计划

## Context

v1 已交付自包含格式核心并通过宿主故障注入（9335 项检查）。本轮在不改变
SFRWFS1 磁盘格式与既有 API 语义的前提下，修复通读代码发现的实际缺陷，并补齐
最小可用的元数据操作与硬链接；仍不接入 `sf-fs`/`namespace`，不扩容到 GOALS 的
100 GiB/100k inode 目标（需格式 v2 与动态位图，另立切片）。

## 发现的问题（依据当前代码）

1. **fsck 可能改写元数据块**：[sf_rw_fsck](file:///home/fwqfzqaz/work/SpiritFoxOS/services/sfrw.c#L964)
   对目录块仅做 `block_map` 后直接 `meta_read`，未校验其落在数据区。若 inode
   指针错误指向 inode 表/位图块（如块 3），会被当作目录块解析并可能写回。
2. **commit 目标溢出未失败关闭**：[commit](file:///home/fwqfzqaz/work/SpiritFoxOS/services/sfrw.c#L113)
   在 `journal_count+4>16` 时返回 `SF_NO_SPACE`，但此前的 payload 已写入日志槽、
   内存位图/计数已修改，挂载仍标记为可用，后续操作可能基于未提交状态继续。
3. **fsck 不清理超出 `size` 的块指针**：inode 中 `size` 之外的 direct/indirect
   指针会被第二遍当作已用块引用，造成不可达块被永久占用（泄漏）。
4. **能力缺口**：无 `chmod`/`chown`，无硬链接；`unlink` 只支持单链接文件。
5. **崩溃注入覆盖**：当前仅枚举确定性边界 × 3 模式，缺少随机化采样。

## 交付物

| 文件 | 变更 |
| --- | --- |
| `include/sfrw.h` | 追加 `sf_rw_link`、`sf_rw_chmod`、`sf_rw_chown` 声明（不新增磁盘字段/常量） |
| `services/sfrw.c` | 修复问题 1–3；实现 link/chmod/chown；`unlink`/`rename` 按链接计数释放 |
| `tests/host/test_sfrw.c` | 新增负例与功能测试；增加确定性伪随机掉电注入采样 |
| `docs/architecture/WRITABLE_FS.md` | 补充新 API、fsck 加固点、随机注入范围 |
| `docs/project/PROGRESS.md`、`docs/project/STATUS.md` | 追加 2026-11-27 v1.1 条目 |

## 变更细节

### 1. fsck 目录块范围校验

第一遍 BFS 中，`block_map` 得到目录块后，先判
`blk<SF_RW_DATA_BLOCK || blk>=s->block_count` 再 `meta_read`；越界计入
`bad_entries` 并跳过，绝不读写元数据区。

### 2. commit 溢出失败关闭

`journal_count+4>SF_RW_JOURNAL_MAX` 时置 `s->mounted=0` 并返回
`SF_COMMIT_UNCERTAIN`（payload 未提交、日志头为空，重挂载得到旧状态）。
正常路径下单次操作目标数远小于 16，仅在异常组合触发。

### 3. fsck 清理 size 之外指针

第二遍为每个可达 inode 计算 `need=ceil(size/4096)`：

- `i>=need` 的非零 direct 指针清零，不加入引用位图，计 `repaired`；
- 间接表中 `DIRECT+i>=need` 的非零项清零；
- `need<=DIRECT` 时释放并清空 `indirect` 指针（其块不计入）；
- 目录 `size` 恒为整块，逻辑同文件。

### 4. 硬链接

- `sf_rw_link(s, existing, newpath, uid)`：解析 `newpath` 父目录需 `w|x`；
  目标必须不存在；`existing` 必须是普通文件；`dir_can_add`/容量检查后
  `dir_add` 复用同一 inode 并 `links++`，单次提交。
- `sf_rw_unlink`：先 `links--`；仅当归零时释放数据块、清空 inode、
  `free_inodes++`、释放配额 inode；目录项始终移除。
- `sf_rw_rename` 替换目标文件时：`links>1` 只递减，归零才释放。
- fsck 已按目录项计数 `refs` 修正链接数，天然支持多链接，无需改公式。

### 5. chmod / chown

- `sf_rw_chmod(s, ino, uid, mode)`：uid 0 或文件所有者；仅接受低 12 位，
  拒绝设置类型位；单次提交。
- `sf_rw_chown(s, ino, uid, new_uid, new_gid)`：仅 uid 0；先按目标 uid 检查
  配额并确认可跟踪，再迁移 `usage`（旧 uid 释放 `blocks/inode`，新 uid 计入），
  最后写 inode；配额不足返回 `SF_NO_SPACE` 且不改动。

### 6. 随机掉电注入

在现有确定性边界循环之外，用固定种子 LCG 选取 `fail_at ∈ [1, operations]`
与模式 0/1/2，重复采样（默认 256 次 × 2 场景），复用同一 `recover` 与
“旧状态或新状态”断言。日志已提交后中途失败仍必须重放为新状态。

## 验证

1. 定向编译运行（与 `host_test` 同参数），确认零告警与新增用例通过。
2. `python3 tools/test.py --host-only` 全量宿主回归。
3. 保持仅依赖 `sf.h`/`package.h` 声明，不引入 `<string.h>`。

## 非目标

- 不接入 `sf-fs`/`namespace`，不新增 IPC 操作码或 ABI 常量。
- 不实现格式 v2 / 位图动态化 / 100 GiB 与 100k inode 规模。
- 不实现组权限（gid 仍仅存储）、ACL、符号链接、扩展属性、并发挂载、
  mount 时自动 fsck。
