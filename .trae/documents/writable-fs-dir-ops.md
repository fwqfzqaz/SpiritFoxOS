# SFRWFS1 目录操作端到端（U2 切片）

## Context

SFRWFS1 格式核心已实现 `sf_rw_mkdir/rmdir/rename` 并通过宿主测试，但 sf-fs 集成仍停留在“挂载 + 已有文件读写”：`sf_nsv_publish_rw` 把 `/disk` 目录发布为只读，
namespace 的 `sf_ns_create_owned/remove_node_as` 又因 `readonly/mount_tag` 直接拒绝变更，shell 的 `mkdir/rmdir` 在 `/disk` 上必然失败，也没有 `mv`。

本轮把目录创建/删除/改名打通到“namespace 树 + SFRWFS1 磁盘 + 宿主/QEMU 测试 + 文档”，使 `/disk` 成为真正可写的挂载点；
保持只读卷（readfs）与其它挂载行为不变；不新增 `OP_FS_*` 块协议（目录语义属于 namespace，而非块后端），
只追加 namespace 协议 `OP_NS_RENAME=229` 并更新 ABI 快照。目标代码量 ≥1000 行（实现 + 测试）。

## 设计要点

1. **后端钩子**：namespace 核心（运行在 sf-fs 进程）通过 `SfNamespace` 内新增的 C 函数指针调用磁盘后端，不引入跨进程 RPC。
   - `namespace_state.h`：`SfNamespace` 增加
     `int (*dir_mkdir)(void*,const char*,uint32_t,unsigned,uint32_t*);`
     `int (*dir_remove)(void*,const char*,int,uint32_t);`
     `int (*dir_rename)(void*,const char*,const char*,uint32_t);` 与 `void* dir_context;`
   - `namespace.h`：声明 `SfNsDirBackend` 与 `void sf_ns_dir_backend(SfNamespace*, const SfNsDirBackend*)`；
     把 `SF_NS_RW_BIT 0x80000000u` 从 `namespace_runtime.c` 移到此处供 `namespace.c` 识别 RW 节点。
   - RW 目录判定：`x->type==NODE_DIR && (x->external & SF_NS_RW_BIT)`；RW 文件为 `NODE_DISK` 且带该位。

2. **namespace.c 变更**（核心）：
   - `sf_ns_create_owned`：若父目录是 RW 目录，先检查空槽（避免磁盘成功、内存失败），调用 `dir_mkdir` 拿 inode，
     再建节点并写入 `external=SF_NS_RW_BIT|inode`、`mount_tag`、真实 `owner/mode`；后端失败直接返回，不建节点。
   - `remove_node_as`（unlink/rmdir 共用）：把 `base->mount_tag`/中间目录 `mount_tag` 的硬拒绝改为
     “非 RW 挂载才拒绝”；RW 节点在通过现有句柄占用、类型检查后调用统一钩子
     `dir_remove(path, kind==NODE_DIR, uid)`（目录非空由 `sf_rw_rmdir` 拒绝），成功后再释放 namespace 节点。
   - 新增 `sf_ns_rename_as(ns, owner, from, to, uid, gid)`：
     校验两条绝对路径、源必须 RW 后端、目标父目录 RW 且同挂载；拒绝把目录移入自身子树；
     目标已存在时要求同类型、目录为空、无打开句柄；先调 `dir_rename`，成功后再搬移 namespace 节点与全部后代路径前缀（含目标节点清理）。
     目标不存在时同样搬移。只读节点返回 `SF_READ_ONLY`。
   - 现有 `path_ok/dirs_ok/parent_write_ok/access_ok` 全部复用；`sf_ns_unmount` 保持原样。

3. **namespace_runtime.c 变更**：
   - 新增 `rw_rel(const char* path, const char** rel)`：校验路径位于 `/disk` 之下并返回去掉前缀的相对路径（`/disk` → `/`）。
   - 实现 `rw_mkdir/rw_remove/rw_rename`：检查 `service.rw && mounted && rw_writable`；
     分别调用 `sf_rw_mkdir`、`sf_rw_unlink`/`sf_rw_rmdir`、`sf_rw_rename`；
     `mkdir` 成功后用 `sf_rw_open(...,SF_RW_READ,&ino)`（uid 0）取回 inode 返回。
   - `sf_nsv_attach_rw`：在 `sf_nsv_publish_rw` 前用 `sf_ns_dir_backend` 安装钩子；失败时清除 `service.rw/rw_writable`。
   - `sf_nsv_publish_rw`：目录 `readonly=writable?0:1`（原先恒 1），文件保持 `writable?0:1`；目录同样带 `SF_NS_RW_BIT|inode`。
   - `sf_nsv_detach_rw`：先 `sf_ns_unmount(ns,1)`（忽略 SF_BUSY）再清空 `service.rw`，使同一启动内可重新 `mount /disk`。

4. **协议与客户端**：
   - `include/namespace_protocol.h`：在 `OP_NS_ENUMERATE_AT` 之后显式追加 `OP_NS_RENAME=229`（不改变既有编号）。
   - `namespace_control.c`：`OP_NS_RENAME` 使用 `path(m,2,v,&a,&b)` 解析 owner/uid/gid + 两条以 NUL 结尾的绝对路径，
     要求 `handle/offset/mode/v[3]` 为 0，调用 `sf_ns_rename_as`。
   - `namespace_client.h/.c`：`sf_nsc_rename(client, owner, from, to, uid, gid)`。
   - `namespace_frontend.c` + `namespace.h`：`sf_ns_rename(...)` 转发；`namespace_frontend.c` 的私有 `struct SfNamespace` 不需要新字段。
   - `abi/x86_64-current.json`：追加快照常量 `OP_NS_RENAME: 229`（其余不动）。

5. **shell/init**：`services/init.c` 新增 `namespace_rename_line`，解析 `<from> <to>`，调用 `sf_ns_rename(ns,owner,...)`；
   注册 `mv` 命令并更新 `help_text`。

6. **测试**：
   - `tests/host/test_fs_rw.c`：在现有内存设备上补充 mkdir→create→write→readdir→rmdir（非空失败）→rename（同目录/跨目录/移动目录/覆盖空目录/拒绝移入子树）→重挂载读回。
   - `tests/host/test_namespace_runtime.c`（或现有 namespace 宿主测试）：用内存 `Sfrw` + `sf_nsv_attach_rw(1)` 驱动
     `sf_nsr_dispatch(1,...)` 的 `OP_NS_CREATE`/`OP_NS_RMDIR`/`OP_NS_RENAME`，断言节点发布、权限拒绝、只读卷不变。
   - `tests/qemu/qemu_sfrwfs_test.py`：`mkfs /disk` → `mkdir /disk/docs` → `write /disk/docs/note.txt ...` →
     `mv /disk/docs/note.txt /disk/docs/renamed.txt` → `ls /disk/docs` → `rmdir /disk/docs`（非空应失败）→
     重启后断言文件仍在；随后清理再重启确认 `rmdir` 生效。保持现有读回断言。
   - 如需，扩展 `tools/test.py` 的宿主测试清单（仅在新增测试文件时）。

7. **文档**：
   - `docs/architecture/WRITABLE_FS.md`：把 Phase 1 的“目录只读”改为 Phase 2 说明：目录/文件 rename、钩子链、错误语义（非空 rmdir、环路、只读卷）与测试覆盖；更新 `/disk` 发布描述。
   - `docs/project/STATUS.md`、`PROGRESS.md`、`ROADMAP.md`：勾选 U2 目录操作切片，记录验证命令与结果。

## 关键文件

- `include/namespace.h`、`include/namespace_protocol.h`、`abi/x86_64-current.json`
- `services/namespace_state.h`、`services/namespace.c`、`services/namespace_control.c`
- `services/namespace_client.h`、`services/namespace_client.c`、`services/namespace_frontend.c`
- `services/namespace_runtime.c`
- `services/init.c`
- `tests/host/test_fs_rw.c`、`tests/host/test_namespace_runtime.c`
- `tests/qemu/qemu_sfrwfs_test.py`
- `docs/architecture/WRITABLE_FS.md`、`docs/project/{STATUS,PROGRESS,ROADMAP}.md`

## 验证

1. `python3 tools/test.py --host-only`（含新增/扩展的 SFRWFS1 与 namespace 宿主测试）。
2. `python3 tools/build.py`（确认用户态包与 ABI 快照构建通过）。
3. `python3 tests/integration/test_abi_snapshot.py`（`OP_NS_RENAME` 快照一致）。
4. `python3 tests/qemu/qemu_sfrwfs_test.py`（建目录→写文件→改名→重启读回）。
5. `python3 tests/qemu/qemu_test.py`（常规 QEMU 回归，确认只读卷行为未变）。
6. 统计 `git diff --stat` 行数，确认实现+测试 ≥1000 行；不执行 git commit/push。

## 风险与边界

- 磁盘成功后内存失败（如无空节点槽）：先在内存侧预留槽位，后端失败不建节点；反之后端成功但取 inode 失败返回错误，节点暂缺，重挂载后由 BFS 补齐。
- rename 先落盘后搬树：磁盘成功而内存搬移失败概率极低（仅容量/路径校验已前置），失败时返回 `SF_COMMIT_UNCERTAIN` 并让挂载层在重启时以磁盘为准。
- 只读卷（readfs / 只读挂载）判定保持不变：非 RW 节点的 `readonly/mount_tag` 仍拒绝所有变更。
