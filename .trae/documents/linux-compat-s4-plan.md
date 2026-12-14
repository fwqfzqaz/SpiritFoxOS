# S4 实施计划：TLS、线程与 futex

## 1. 背景与目标

S0–S3 已交付并推送（`2650385`，含 PR #25 的构建修复）。当前 Linux 兼容层只能单线程运行：`SYS_THREAD_CREATE` 可建原生线程，但兼容入口被限制在主线程、帧页与翻译器栈全局唯一、没有 FS 基址与 futex，因此 `clone`/pthread 类程序无法工作。

S4 按 [spec.md](../../docs/specs/linux-compat/spec.md) §7 交付：

- `SYS_SET_FSBASE`；`SfThreadRequest` 增加 TLS 位与 TLS 基址；
- `SYS_FUTEX`（WAIT/WAKE，带绝对超时）；
- `clone` → `SYS_THREAD_CREATE` 的映射（含子线程首条指令的双返回仿真）；
- `pthread_create/join` 冒烟（自建 pthread 风格垫片，真实 musl 留待 S5）。

验收（E2）：多线程计数器 + futex 互斥；TLS 逐线程独立；线程上限返回 `EAGAIN`；futex 超时与唤醒丢失负例。

非目标：真实 musl/libc、`CLONE_NEW*`、进程间共享 futex、robust/PI futex、`fork/execve`、信号、`clone3`。

## 2. 关键设计

### 2.1 ABI 增量（只追加）

`include/sf.h`：

```c
#define SYS_SET_FSBASE 43
#define SYS_FUTEX 44

#define SF_THREAD_FLAG_TLS 1u     /* 使用 tls 字段作为新线程 FS 基址 */
#define SF_THREAD_FLAG_COMPAT 2u  /* 新线程继承进程的兼容入口 */
#define SF_COMPAT_FRAME_BASE 0x40500000ull /* 每线程兼容帧页：+slot*4 KiB */

typedef struct {
  uint32_t size, flags;
  uint64_t entry, argument;
  uint64_t tls;        /* 偏移 24；flags&TLS 时生效，否则继承创建者 */
  uint64_t clear_tid;  /* 偏移 32；线程退出时清零并唤醒的 futex 地址 */
} SfThreadRequest;     /* 24 → 40 字节 */
```

前 24 字节与旧布局完全一致（`size/flags/entry/argument`），`entry`/`argument` 偏移不变；内核接受 `size==24`（旧 ABI，tls/clear_tid 视为 0）与 `size==40`。`include/libsf.h` 的 `sf_thread_create` 聚合初始化仍成立。

`SYS_SET_FSBASE(a=base, b=flags)`：`b` 必须为 0；`base==0` 表示清除，否则必须 `user_range(t,base,1,0)` 且 `< 0x0000800000000000`；成功返回 0。`arch_prctl(ARCH_GET_FS)` 继续保持 `ENOSYS`（S3 现状，记录为局限）。

`SYS_FUTEX(a=addr, b=op, c=value, d=f->r10=deadline_ns)`：`op&~128` 只接受 0=WAIT / 1=WAKE（忽略 private 位）。

### 2.2 内核

`kernel/kernel.h` / `kernel/core.c`：

- `Task` 追加：`uint64_t fs_base, compat_stack, clear_tid, wait_futex;`。
- `SYS_THREAD_CREATE`（`core.c:216`）：
  - 先 `copy_in` 4 字节 `size`，只接受 24/40，再按 `size` 拷贝；`flags` 只允许 `TLS|COMPAT`。
  - `tls`：`flags&TLS` 时校验并写入 `n->fs_base`，否则 `n->fs_base=t->fs_base`。
  - `clear_tid`：4 字节对齐且 `user_range(m,clear_tid,4,1)`。
  - `flags&COMPAT`：要求 `m->compat_handler` 非 0；为 `n` 分配 1 页帧页并用 `space_map(n, SF_COMPAT_FRAME_BASE+ts*SF_PAGE, phys, 3)` 映射（RW、NX），设置 `n->compat_handler=m->compat_handler`、`n->compat_frame`、`n->compat_stack=thread_stack_top-16`。失败路径与现有栈映射回滚一致。
- 兼容上行改为**每线程**（`interrupt_dispatch`，`core.c:333-347`）：用 `t->compat_handler`/`t->compat_frame`，去掉 `!t->main` 限制；入口同时设置 `f->r10=t->compat_stack`（handler 用它切栈）。
- `SYS_COMPAT_SET` 增加第 4 参数：`syscall()` 内 `sf_compat_register(t,a,b,c,f->r10)`；注册仍只允许主线程一次，记录 `t->compat_stack`，并把 `m->compat_handler` 作为进程级标记。
- `kernel/compat.c`：`sf_compat_register` 增加 `stack` 参数并校验（`user_range(...,1,0)`），写入当前线程字段。
- `SYS_FUTEX`（`core.c` 的 `syscall()`）：
  - WAIT：地址 4 字节对齐、`user_range(...,4,0)`、`copy_in` 读值；值不匹配立即返回 `SF_WOULD_BLOCK`；`deadline_ns` 已过期返回 `SF_TIMEOUT`；否则 `state=T_BLOCKED; wait_futex=addr; wait_deadline=deadline_ns`。
  - WAKE：唤醒同 PID、同地址、`T_BLOCKED` 的至多 `value` 个线程，`frame->rax=0`，返回数量。
  - `ipc_deadlines()` 复用为 futex 超时出口：超时置 `SF_TIMEOUT` 并清 `wait_futex`。
  - `task_wake()` 清 `wait_futex/wait_deadline`，避免陈旧等待项。
- `thread_exit()`：先按 `clear_tid` 写 0 并 `futex_wake`，再解映射线程栈与 `compat_frame`（`space_unmap_range` 会归还物理页）；`kill_process()` 同样解映射非主线程的 `compat_frame`。
- `kernel/arch.c`：新增 `void arch_set_fs(uint64_t)`（写 `IA32_FS_BASE=0xC0000100`）；`arch_task()` 每次切换写 `t->fs_base`；`SYS_SET_FSBASE` 立即调用 `arch_set_fs`。

### 2.3 翻译器（`services/linux_compat.c` + 入口汇编）

- `lx_sys4`：`int $0x81`，第 4 参数走 `r10`。
- 入口汇编：
  - `SYS_COMPAT_SET` 前把数据页偏移 8 的翻译器栈顶装入 `%r10`；
  - `_sf_compat_handler` 改为 `mov %r10,%rsp`（不再读全局数据页）。
  - 新增 `_sf_thread_trampoline`：`rdi` 指向子线程启动块，按 `Frame` 偏移恢复 `r15..r8/rsi/rbp/rbx/rdx/rcx/rax`，再 `mov 176(%rdi),%rsp; mov -192(%rsp),%rdi; jmp *-120(%rsp)`（块位于子栈顶−256，帧后 16 字节存子栈顶）。
- `arch_prctl`：`ARCH_SET_FS` → `SYS_SET_FSBASE`；`ARCH_GET_FS` 仍 `ENOSYS`。
- `clone`（56）：
  - 只接受线程组合（必须含 `CLONE_VM|CLONE_THREAD`，拒绝 `CLONE_NEW*`/`CLONE_VFORK`），`stack!=0`；
  - 在 `child_stack-256` 构造启动块（保存当前 `LxFrame`、`rax=0`、子栈顶），`tls = (flags&CLONE_SETTLS)?r8:0`，`clear_tid=(flags&CLONE_CHILD_CLEARTID)?r10:0`，`flags=COMPAT|(SETTLS?TLS:0)`；
  - 调用 `SYS_THREAD_CREATE`；成功后按 `CLONE_PARENT_SETTID/CLONE_CHILD_SETTID` 写入 tid；
  - `SF_NO_SPACE→-EAGAIN`，`SF_INVALID/SF_DENIED→-EINVAL`。
- `futex`（202）：WAIT 的相对超时换算为绝对 ns（`SYS_TICKS*10ms + rel`）；`SF_WOULD_BLOCK→-EAGAIN`，`SF_TIMEOUT→-ETIMEDOUT`，WAKE 返回数量。
- `exit`：线程退出走现有 `SYS_EXIT`（内核 `thread_exit`）。

### 2.4 测试夹具

新增 `tests/fixtures/linux_thread.c`（静态 PIE，复用 `linux_tool_start.S`/`linux_tool.ld`）：

1. `arch_prctl(SET_FS)` 两个线程各自的 TLS 块写标记，yield 后读回，验证互不覆盖；
2. 4 线程 × 1000 次 futex 互斥计数器，断言总数；
3. 自建 `pthread` 风格 `thread_create/thread_join`（clone + clear_tid + futex 等待）；
4. 持续创建线程直到失败，断言第 32 个创建返回 `-EAGAIN`（默认上限 32），再唤醒并 join；
5. futex 负例：值不匹配时 WAIT 立即 `-EAGAIN`；无等待者 WAKE 返回 0；20 ms 超时返回 `-ETIMEDOUT` 且墙钟耗时 ≥20 ms；
6. 输出 `LINUX THREAD OK`，全部通过后 `LINUX THREAD TESTS PASSED`。

接入：

- `tools/build.py`：`fixtures['thread'] = build_linux_fixture('tool-thread',['tests/fixtures/linux_thread.c'],[])`（自动进入 `linux_blobs.S`）。
- `services/init.c`：`linux_compat_tool_tests()` 增加一项 `__sf_linux_thread_start/end`。
- `tests/qemu/qemu_linux_compat_test.py`：新增 `LINUX THREAD OK` / `LINUX THREAD TESTS PASSED` 断言。
- `tests/host/test_threads.c`：更新 `flags=1` 用例为未知位（如 4），增加 `size=24` 兼容、`size=40` + TLS/clear_tid、`wait_futex` 阻塞/唤醒/`task_wake` 清理；`tests/host/core_fixture.h` 的 `arch_task` 桩需接受新字段（无需改动实现）。

## 3. ABI 与文档

- `tools/abi_snapshot.c`：`U(SYS_SET_FSBASE)`、`U(SYS_FUTEX)`、`U(SF_THREAD_FLAG_TLS)`、`U(SF_THREAD_FLAG_COMPAT)`、`U(SF_COMPAT_FRAME_BASE)`，并为 `SfThreadRequest.tls/clear_tid` 增加 `F()` 条目。
- `abi/x86_64-current.json` 按现有流程重新生成；`tests/integration/test_abi_snapshot.py` 更新总数（662 → 按生成结果，预计 673）与新条目断言。
- 同步 `tools/test.py`、`tools/package_release.py` 中的 662 断言。
- `docs/architecture/ABI_SNAPSHOT.md`、`SCHEDULING.md`（24→40 字节）、`IMPLEMENTATION.md`（TLS/帧页/futex）、`docs/specs/linux-compat/spec.md` §7 S4（追加实现记录与偏差）、`docs/project/PROGRESS.md`（S4 章节，含测试耗时）。

## 4. 验证

1. `python3 tools/build.py`：翻译器零动态重定位、数据页 ≤4 KiB、blob 嵌入成功。
2. 宿主测试（含 `test_threads`、ABI 快照、errno）：零告警、全绿。
3. `python3 tools/test.py` 完整门禁（约 170 次 VM）：S4 新用例 + S0–S3 回归全绿。
4. 单独运行 `tests/qemu/qemu_linux_compat_test.py` 检查线程输出。
5. 全部通过后按用户指示提交并推送 `origin/main`。

## 5. 风险与已知局限

- 时钟 100 Hz（10 ms/tick）：futex 超时精度按 ≥请求值、上界 200 ms 断言，不承诺毫秒级。
- 帧页固定窗口 `0x40500000–0x40520000`，仅 slot 1–31；需在地址布局文档中标注。
- `gettid` 仍返回进程 PID（S3 现状）；真实 musl pthread/TLS 认证留待 S5。
- `SfThreadRequest` 24→40：旧调用方按 `size=24` 继续可用；`entry/argument` 偏移不变。
- 仅单 CPU 语义下测试（QEMU `-smp 1`）；SMP 下 `PARENT_SETTID` 写入顺序未做原子保证。
- `arch_prctl(GET_FS)`、`clone3`、`fork` 仍拒绝。

## 6. 实施顺序

1. ABI 头与 `SfThreadRequest`、宿主测试适配；
2. 内核 `Task` 字段、`arch_set_fs`、`SYS_SET_FSBASE`、每线程兼容帧页/栈、`SYS_COMPAT_SET` 第 4 参数；
3. `SYS_FUTEX` + `thread_exit` clear_tid + 超时/唤醒语义；
4. 翻译器 `arch_prctl`/`clone`/`futex` 与 trampoline；
5. 新夹具、build/init/qemu 接入；
6. ABI 快照与文档；
7. 构建、宿主、完整 QEMU 门禁，修复后提交推送。
