# 任务、线程、调度与资源配额

本文件合并原调度说明、CPU 上下文边界与私有池页面配额三份说明，覆盖任务/线程选择、浮点上下文隔离和每任务内存准入。

## 任务、线程与 SMP 调度

内核同时支持多 CPU（MADT/LAPIC，`SF_MAX_CPUS=8`）与同进程多线程（`SF_MAX_THREADS=1024` 线程槽，`SF_MAX_TASKS=256` 任务槽；进程预算按启动页框数 `frames/128` 推导并夹在 8..256，经 `SYS_CAPACITY_INFO` 只读可见）。调度为 100 Hz 抢占（每 CPU 本地 LAPIC 定时器，PIT 仅兜底）、0–3 基础优先级与每四 tick 等待老化，就绪集合按核拆成独立运行队列：每个队列把就绪线程按有效优先级（基础级别 + 老化）放进四张 1024 位位图，另有一级收容"当前不可选择"的线程（CPU 预算耗尽或级别越界）。创建与唤醒时按任务亲和掩码在在线核中选队列最短者入队，调度时从最高级往下取第一个非空位图，选取代价固定为 4×16 次字检查、不随就绪线程数增长；本核队列为空时从其他核迁移一个亲和允许本核的就绪任务。选中即出队，被换出、阻塞或退出时出队，因此同一任务不会同时出现在两个队列中。

### 线程模型

任务槽同时承载线程。创建任务时首线程 `tid=1` 且标记 `main=1`，承载进程级状态（CR3、PID、能力表、页/能力/线程/CPU 配额）；`SF_THREAD_CREATE` 创建的同进程线程共享主线程的 CR3 与 PID，各自拥有 16 KiB 内核栈和独立的 FXSAVE64 状态，用户栈固定映射在 `SF_THREAD_STACK_BASE(0x40300000)` 起每线程 64 KiB 的槽位。线程数上限为每进程 `SF_THREAD_LIMIT_MAX=32`（含主线程），槽位位图防止复用未回收的栈空间。线程独立参与优先级老化与 CPU 预算，但配额、能力和页计数始终记在主线程上。

每个线程还持有自己的 `fs_base`（切换时写入 `IA32_FS_BASE`）、兼容入口/帧页/翻译器栈，以及 `clear_tid`（退出时写 0 并唤醒的 futex 地址）。兼容线程的帧页固定在 `SF_COMPAT_FRAME_BASE(0x40500000)` 起每槽 4 KiB 的窗口内，翻译器栈复用该线程用户栈顶；因此多线程可同时停留在上行调用中而互不覆盖。线程退出先把 tid 清零并 `futex_wake`，再解映射用户栈与帧页并释放物理页。

`smp_preempt_cpu()`/`smp_preempt_mask()` 只对"任务真正落到的那个核"或"正在运行该进程线程的核"发单播 IPI（向量 `0x70`，只重调度、不计滴答）；`smp_tlb_flush_mask()` 只在页表被改动时对共享该地址空间的核发定向失效 IPI（向量 `0x71`，重载 CR3），不再无条件广播。广播只剩 PIT 兜底时钟一条路径。全局墙钟 `ticks` 只由 CPU0 的本地定时器推进（同时重置预算窗口并处理 IPC 截止时间），其他核只累加自己的 `cpus[i].ticks`，避免 N 个核各推进一次让时间快 N 倍。所有 CPU 的调度、任务表修改、能力的授予/回收都在全局 ticket 自旋锁 `kernel_lock` 内完成；获取锁先 `cli`，因此临界区不可被同核中断重入。控制台输出已拆出独立锁，两级锁的等级与顺序见下节。

### 锁与锁序

内核自旋锁带等级，等级必须严格递增，靠每 CPU 的持锁位图 `lock_held[]` 在取锁时校验：

| 等级 | 锁 | 保护对象 | 获取上下文 |
| --- | --- | --- | --- |
| 1 | `kernel_lock` | 任务表、每 CPU 运行队列、能力表、地址空间结构 | 中断分发入口、调度、系统调用；取锁即 `cli` |
| 2 | 子系统锁（`ipc_lock`、`shm_lock`、`device_lock`、`clock_lock`） | 各模块内部表：IPC 端点环与随附能力锚点，共享内存槽位/授权/映射，设备槽位/IRQ/DMA 金丝雀/隔离标志与 PCI 配置访问，墙钟锚点与 FADT 事实 | 只在内核锁之内；同为 2 级的锁互不嵌套 |
| 3 | `sched_lock` | 每 CPU 运行队列的位图与计数（策略候选表是每核私有暂存，不入锁） | 只在外层锁之内；入队/出队原语是叶子 |
| 4 | `page_lock` | 物理帧位图与属主表、分配游标、空闲帧计数、每进程页计数 | 只在外层锁之内；池分配/归还是叶子操作 |
| 5 | `console_lock` | COM1 输出与输入环形缓冲、framebuffer 文本控制台、启动日志行缓冲 | 任意层之内，或在不改任务状态的快路径里单独取用 |

`lock_spin(lock, rank)` 在入队前先核对 `rank` 与该锁上登记的等级一致、且严格大于本 CPU 已持有的所有等级，违反直接 `panic("lock order violation")`，不让它留到运行期变成 ABBA 死锁；`lock_unspin()` 清除该等级位。断言在宿主与真机构建里都编译进来，`test_lock_order` 直接驱动锁原语验证：五级全序（1→2→3→4→5）逐级放行，`2→1`、`4→2`、`5→4`、同等级重入、两个子系统锁互套、等级与锁登记不符都在入队前被拒。`enter_idle` 改由 `idle_entry` 走 C 路径释放全局锁，保证位图同步清除——汇编里直接加 `serving` 会漏清，下一次取锁就会被判为乱序。

共享内存锁（等级 2）把 `shms[]` 槽位、授权表与映射表从全局锁里摘出来：`shm_syscall` 与 `shm_release_pid` 统一在入口取放锁，内部实现函数保持"每条 return 都在锁内"的写法，避免漏放。持锁期间允许调页池（等级 4）与调度（等级 3），所以创建/销毁可以直接分配、映射与回收页；反向（页池里再取共享内存锁）被断言禁止。宿主用例单线程直接读写表（与 `kernel_lock` 的空实现同一口径），真机构建才真正取用。

时钟锁（等级 2）独占墙钟锚点、锚点滴答、时区与 FADT 的世纪/复位事实，`clock_get`/`clock_anchor`/`clock_platform`/`platform_port` 在入口取放锁。CMOS 的索引端口与数据端口是两个寄存器，多核并发会写坏读回值，因此平台端口准入也在这把锁内串行——这是拆锁顺带修掉的一处真实竞态。锁内不再调用任何会取锁的函数。

设备锁（等级 2）独占设备槽位属主/BDF、IRQ 置位与 pending、DMA 金丝雀、隔离标志与状态快照；`pci_read`/`device_status`/`device_release`/`device_forget`/`device_poll`/`device_grant`/`device_io`/`device_irq_*` 都在入口取放锁，实现函数改名为 `*_locked` 以便组合调用（`device_grant`、`device_poll` 内部直接调用 `device_release_locked`，不会同级重入）。PCI 配置空间的 CF8/CFC 端口对与 IOAPIC 间接寄存器是共享硬件状态，多核并发会写坏读回值，一并由这把锁串行化；VT-d 的授权/撤销属于同一模块，也在这把锁下完成。

IPC 锁（等级 2）独占端点环、随附能力的锚点与累计字节数：`ipc_syscall`/`ipc_cleanup`/`ipc_deadlines`/`ipc_grant`/`ipc_stats_snapshot` 在入口统一取放锁，静态辅助函数（`cap`/`install`/`invalidate`/`revoke_cap`/`close_cap` 等）假定已在锁内。持锁期间允许调调度（等级 3，阻塞/唤醒）与输出（等级 5）。

调度锁（等级 3）守护每 CPU 队列的分级位图、老化期限环与计数，写入落点是 `rq_place`/`rq_bit_clear` 两个最底层原语；上层（`rq_push`、`rq_pull`、`rq_age`、`rq_readmit`、`schedule`）只组合它们，因此不会同级重入。`rq_pick`/`rq_steal` 是无锁读取，容忍与他核入队并发——陈旧槽位下一轮被自愈摘掉。任务表本身仍归内核锁，调度器还没有把 `schedule()` 挪出全局锁。

页池锁把物理页账目从全局锁里摘出来：`page_alloc`/`page_free_phys`/`pages_free`/`space_unmap_range` 的帧位图、属主、游标与页计数改动，以及 `page_pool_free` 的读取都在它里面完成；PTE 清除也在锁内，失效 IPI 放到锁外再发。锁是叶子锁——池操作不再调用任何会取锁的函数，`space_map_anon`、`space_new` 这类组合路径只顺序调用叶子，不嵌套。宿主用例单线程直接读写池（与 `kernel_lock` 的空实现同一口径），真机构建才真正取用。

控制台锁在取用前后保存并恢复 IF，中断不会在持锁期间进入内核锁而触发锁序断言。panic 路径是例外：`panic()`/`panic_frame()` 置位 `console_panic`，此后 `serial()` 跳过加锁——持锁的核可能已经死掉，宁可日志交错也要保证 panic 能输出；本核已持锁时（中断打断 `serial()` 后 panic 再进入）也直接续写，避免自锁死。

控制台快路径已经脱离全局锁：串口输入中断（向量 `0x24`）与 PID1 的 `SYS_CONSOLE_READ` 在中断分发入口直接返回原帧，只取控制台锁。两者都不改任务或调度状态，因此不需要保存上下文与 `schedule`（与 `0x70`/`0x71` 的快返回同一契约），抢占仍由 100 Hz 本地定时器保证；输入环形缓冲的两个写者（串口中断、外壳轮询）靠控制台锁互斥。关机前内核打印 `[CONS] fast irq=… read=…`，E2 断言两项都大于 0：`qemu_smp_test --cpus 1 2 4` 实测 562/694、562/694、562/692 次，即这些路径确实没走全局锁。

同一处判定上还挂着 K1.8 的第一片：用户态的 `SYS_TICKS` 在取内核锁之前直接回填 `ticks` 返回。它只读一个 8 字节对齐计数（x86 单次读不会撕裂），不改任务/调度状态，因此同样不需要保存上下文与 `schedule`，也不调 `device_poll`（轮询服务的是调用者自己的设备请求，设备中断与驱动进程的阻塞唤醒仍走原路径）。`syscall()` 里的 `SYS_TICKS` 分支保留给宿主用例与兼容入口；内核锁真正要守住的是任务表状态迁移、PTE 遍历与 `schedule()`。

持锁时间也在缩：等待者与超时查找用 `sf_task_scan`（"曾分配到的最高槽 +1"）代替 `SF_MAX_THREADS`，不再为找几个阻塞线程扫 1024 个空槽。`ipc_deadlines_locked()`、`SYS_SEND` 的接收方查找、`futex_wake`、`invalidate`/`has_refs`/`ipc_cleanup`、预算窗口重置都改用它；两个槽位分配点（进程主体与线程）调 `task_scan_touch()` 抬高上界。槽位总取最低空位，所以在用槽一定小于上界；只 include `ipc.c` 的宿主用例保持默认整表扫描，语义不变。

唯一仍完全归内核锁的是任务表与地址空间映射结构（任务状态迁移、PTE 遍历与 `schedule()` 本身）。按 4.1 的计划继续拆时，每拆一个都要在这张表里登记等级，并由同一套断言守住顺序；拆锁前不得新增绕过等级检查的加锁点。已拆出的锁目前仍由持内核锁的调用方进入，它们的价值是把各模块的账目独立出来，为后续让快路径脱离全局锁铺路。

### 定向 IPI

- **抢占单播**：只有"任务从不可运行变成可运行"的路径（创建、唤醒、亲和变更）在入队后给任务落到的核发一次单播抢占 IPI；`schedule()` 把被换下的任务重新入队时不发 IPI——否则两个核会互相把对方刚换下的任务搬回来，形成每 tick 一次迁移风暴（实测 2 vCPU 线程探针会因此超时失败）。落回本核或目标核已下线时不发。进程终结、亲和/预算变更用 `task_cpu_mask(pid)` 只踢"正在运行该 pid 任一线程"的核。
- **TLB shootdown**：`space_unmap_range()` 清掉 PTE 后，用同一份 `task_cpu_mask(pid)` 对共享这张页表的核发失效 IPI。判定条件从"归还了物理页"改为"改动过 PTE"，因为即使页不归还，其他核拿着旧翻译也可能继续写已解除映射的地址。
- **自投递剔除**：定向路径跳过本核（本核回到用户态时自然会经过调度器），也跳过未上线核，因此启动早期与单核运行都不会产生空 IPI。
- **可观测性**：内核在 `SYS_SHUTDOWN` 前打印 `[SMP] ipi preempt=<定向抢占> tlb=<定向失效> broadcast=<广播>`；`qemu_smp_test.py` 要求 `broadcast=0`（兜底路径之外不该出现广播），多核时还要求定向抢占次数大于 0。

### 每 CPU 本地定时器

每核使用 LAPIC 周期定时器（LVT 向量 `0x72`，分频 16）以 100 Hz 驱动本核抢占；BSP 的 8259 PIC + PIT 只在校准失败时作为兜底时钟。

- **校准**：BSP 启动 AP 之前，用 PIT 通道 2 的一次性 10 ms 窗口（11932 计数）测量 LAPIC 计数速率——通道 2 不产生中断，也不与通道 0 的系统滴答共用计数，因此可在关中断状态下安全充当参考时钟。窗口内的自减差值就是 16 分频下 100 Hz 的周期计数，各核共用同一数值。
- **启动**：BSP 校准成功后立即启动自己的周期定时器并屏蔽 8259 的 IRQ0，避免 PIT 与本地定时器各推进一次滴答；每个 AP 在自己的初始化路径（`ap_entry_c`）建立 GDT/TSS/IDT 与 LAPIC 后启动本地定时器，再置 `online`。
- **回落**：PIT 缺失或 LAPIC 计数不递减（部分虚拟化）时校准返回 0，`LVT_TIMER` 保持屏蔽，IRQ0 继续投递到向量 `0x20`，系统退回"BSP PIT 100 Hz + 广播 IPI"的旧路径，并在串口报告 `[TIME] lapic timer unavailable; pit fallback`。
- **计时归属**：本地定时器中断在 CPU0 上推进全局 `ticks`、预算窗口与 IPC 截止时间；在所有核上只累加本核计数并触发本核抢占。抢占 IPI 走独立向量，不产生滴答，也不重复记账。
- **证据**：串口在 BSP 上打印 `[TIME] lapic timer count=<周期计数> hz=100`，每个核在第一次本地定时器中断时打印 `[TIME] cpu=0x<索引> local tick`；`qemu_smp_test.py` 要求 `--cpus` 指定的每个核都出现该行，证明定时器真的在投递而不只是被编程过。

TSC-deadline 模式（`IA32_TSC_DEADLINE`）尚未启用：它需要 TSC 频率标定与迁移语义，K1.5 只做 x2APIC 与中断亲和，不包含这项。

### x2APIC 与中断亲和

**探测与启用**：BSP 在 `lapic_init` 之前读 CPUID.01H:ECX[21]；置 `IA32_APIC_BASE`（MSR `0x1B`）的 bit 11（全局使能）与 bit 10（x2APIC 模式）后回读确认，硬件不接受 bit 10 时立刻回退 xAPIC MMIO，两条路径都可用，不会因此停机。每个 AP 在自己的 `ap_entry_c` 里独立做同一步，x2APIC 是每 CPU 状态。

**寄存器访问**：x2APIC 下 `0xFEE00000` 的 MMIO 不再响应，`lapic_read`/`lapic_write` 整体改走 MSR `0x800+reg/16`（映射与段边界由宿主用例 `test_apic` 固定），涵盖 TPR、SVR、EOI、ESR、全部 LVT、TMICT/TMCCT/TDCR；APIC ID 从只读 MSR `0x802` 读完整 32 位，而 xAPIC 只能取 MMIO ID 寄存器的 `[31:24]`。IPI 的 ICR 在 x2APIC 下是一个 64 位 MSR `0x830`：低字保持 xAPIC 的向量/交付模式/电平/断言位布局，目的 APIC ID 搬到高 32 位，写入即投递，不再轮询交付状态位。xAPIC 路径保留原有的高/低字写入与忙等待。

**MADT**：x2APIC 模式下优先使用 type 9 条目的 32 位 APIC ID 拉起 AP；没有 type 9 时退回 type 0 的 8 位 ID（两者在小规模系统上一致）。

**证据与限制**：串口打印 `[APIC] x2apic=on|off`。本机 QEMU 8.2 是 TCG，`-cpu max,+x2apic` 只给出 `TCG doesn't support requested feature: CPUID.01H:ECX.x2apic [bit 21]`，且容器内无 `/dev/kvm`，因此这里实测到的是 `off` 的回退路径；MSR 路径的编码由 `test_apic` 在宿主验证，真实启用需在 KVM 或真机复测。

**中断亲和**：IOAPIC 重定向项的目的字段是物理 APIC ID。启动时把 PCI PIRQ 段（GSI 9..23）在在线核之间轮转，且全部指向 AP——BSP 继续承担 PIT 兜底时钟、串口输入与 8259 级联（这些通道的语义不能跟着中断跑）；GSI12 是 ISA 的 PS/2 鼠标，也留在 BSP。单核、APIC ID 超过 8 位（RTE 目的字段只有 8 位）或目标核离线时退回落 BSP。设备取得中断线时会按同一张表重写自己的 RTE，因此固件写入的 line 与实际 PIRQ 不一致也不会把中断送回 BSP。

**亲和的证据**：`[IRQ] affinity gsi=… cpu=…` 只打印非 BSP 目标；关机前 `[IRQ] ioapic irq cpu=… count=…` 只统计向量 `0x50`（IOAPIC 固定投递）的投递，8259 级联/虚拟线路径不计入，避免把 PIC 的重复投递算成亲和生效。`qemu_net_test --cpus 2` 在 GSI 11 上验证：21 次设备中断全部计在 `cpu=0x1`，BSP 计数为 0。


### 选择与唤醒

选择不再扫描就绪集：每个核的队列把线程放进"有效优先级"（0–3）的位图里，`rq_pick` 从最高级往下取第一个非空位图，级内按槽位环顺序从上次运行的任务之后轮转，因此同级线程天然轮转，而工作量为固定的 4×16 次字检查——2 个与 64 个就绪线程的选取代价相同（`test_scheduler` 断言）。每等待 4 个 tick 提升一个有效级别，上限为 3，基础级别不变。级别是入队时算好存进位图的，老化晋升由 16 槽期限环驱动：线程入队时把"下一次晋升的滴答"挂进 `promote_at % 16` 的桶（一次就绪最多 3 次、跨度 ≤12 滴答），每滴答只处理到期桶，摊还 O(1)。同一个桶会被相差 16 滴答的滴答各看一次，因此处理时逐位比对"位图里的级别"与"按当前滴答算出的级别"：相等说明期限未到（或提前命中），保留等下一次；不等就按当前滴答重放。这样既不会因为提前命中把线程降级，也能纠正被绕过调度接口改动的字段。被换出的任务重新入队、`SYS_TASK_PRIORITY`/`SYS_TASK_CPU_BUDGET` 变更、预算窗口重置分别走 `rq_place`、`sched_relevel`、`rq_readmit`，保证位图级别与任务字段一致；选中后再核对一次级别，不一致就重放后重选。刚运行的任务先清除等待时间；新任务在全部映射/授权完成、实际发布 READY 时记录时间，创建耗时不兑换为等待信用。IPC 直接交付、接收期限到期及端点撤销唤醒都把等待起点设为当前 tick，阻塞时间不兑换为 READY 老化。

Rust 侧的 `sf_sched_pick` 保留为策略参照实现：宿主用例在每一轮调度前用它在同一就绪集上算出期望值，再与位图选择的结果比对（1000 组场景 × 200 次调度），确保新结构没有改变选择语义。内核不再引用它，因此链接时省掉了这棵 Rust `core` 迭代/格式化代码：内核 text 从 226635 B 降到 83044 B、rodata 从 62168 B 降到 6328 B（`tests/footprint-baseline.json`）。

任务只有在 `state==T_READY`、`cpu==-1`（未被其他核占用）、位于某个 CPU 运行队列且主线程 CPU 预算未耗尽时才可被选中：预算耗尽的线程在入队时落进不可选择级，窗口重置后自动回归；选中后先把任务从队列摘下，再把该任务标记为当前核运行（`cpu=ci`）。一个任务同一时刻只能在一个 CPU 上运行，这是线程安全与内核栈独享的前提。

### 亲和掩码与迁移

每个任务持有 32 位 CPU 亲和掩码，默认 `SF_CPU_AFFINITY_ALL`，同进程新线程继承主线程掩码。入队时只在 `affinity & 在线核掩码` 内选择队列最短的 CPU；若掩码内没有在线核，任务保持 READY 但不入队。调度时先取本核队列；本核为空则从队列最长的其他在线核迁移一个亲和允许本核的就绪任务，没有符合条件的任务才进入空闲等待。

`SYS_TASK_AFFINITY=58` 仅允许 PID 1 调用，参数 `(pid, mask, operation)`：

- `SF_LIMIT_QUERY=0`：`mask` 必须为 0，返回该进程当前掩码。
- `SF_LIMIT_SET=1`：`mask` 必须非零、只含 `SF_MAX_CPUS` 范围内的位且至少包含一个在线核；设置会同步到该进程全部活动线程，已排队的线程立即按新掩码重新入队，正在运行的线程在下次调度时迁移。

掩码越界、查询携带非零 `mask`、或设置到无在线核的掩码返回 `SF_INVALID`，未知/已退出进程返回 `SF_NOT_FOUND`，非 PID 1 调用返回 `SF_DENIED`。设置失败不改变任何任务的掩码或队列。

### CPU 时间预算

`SYS_TASK_CPU_BUDGET=28` 仅允许 PID 1 调用，参数 `(pid, limit, operation)`：

- `SF_LIMIT_QUERY=0`：返回当前预算上限，0 表示不限。
- `SF_LIMIT_SET=1`：`limit` 为 0–`SF_CPU_WINDOW_TICKS(100)`；低于已用返回 `SF_BUSY`，但 `0`（取消限制）等价于抬高上限，不因已用大于 0 而拒绝。
- `SF_LIMIT_USED=2`：返回当前窗口内已用 tick 数。

已用计数在每次本核调度/中断记账时递增（`cpu_account`），只统计主线程预算非零的任务；每 `SF_CPU_WINDOW_TICKS` 个 tick 由 BSP 统一清零所有主线程的已用计数，预算耗尽的进程在本窗口内暂不可调度，其余任务继续运行。

### 空闲与上下文切换

被换出的任务不再使用自己的内核栈等待：`schedule()` 在无就绪任务时调用 `enter_idle`，先切到每 CPU 独立的 16 KiB 空闲栈，再切换到内核地址空间（`space_ap_cr3`，含 LAPIC MMIO 映射），清除被换出任务的 `cpu` 归属，经 `idle_entry` 释放全局锁（顺带清本核持锁等级位图），最后在 `sti; hlt` 循环中等待；每次唤醒重新加锁并调度。这样另一 CPU 可以立即复用原任务的内核栈，也不会在已回收的进程页表上执行。

进程回收（`SYS_KILL`/退出）先标记全部线程 `T_DEAD`，向其他 CPU 发送 IPI 抢占，并等待其 `cpu` 归属清零后再释放共享页表与线程栈；当前核若正在运行该进程则先切回内核页表。

### 装载地址空间与 TLS：相同就跳过（K1.8 第五片）

写 CR3 会清空本核整个 TLB，而线程共享同一份页表、多数线程的 `IA32_FS_BASE` 都是 0——每次切换无条件写这两处，等于每换一次线程就把 TLB 与页表遍历的成果全部丢掉。

- **缓存**：`arch.c` 每 CPU 记一份"已装载的 CR3 与 FS 基址"（`active_cr3[]`/`active_fs[]`），`arch_cr3_load()` 与 `arch_set_fs()` 先比对再写。`arch_task()` 只有值真的变了才落笔。
- **不能漏的旁路**：`enter_idle` 在汇编里直接写 CR3（切到 AP 内核地址空间），进空闲前必须 `arch_cr3_forget()`；进程终结/异常隔离/兼容违规四处 `boot_cr3` 改走 `arch_cr3_load()`，保证缓存与真实值一致。此前一次"CR3 相同就跳过"的实验正是在这两条旁路上失配，让启动自检在用户映像取指处异常（CR2=RIP）。
- **地址空间销毁**：`task_dead` 与装载失败回滚在 `pages_free()` 之前 `arch_cr3_forget_all()`。页表页归还页池后会被下一个 `space_new` 复用成同一物理 PML4，此时"物理地址相等"不再代表"页表内容相同"，必须让所有核重装。
- **可观测性**：关机前打印 `[MM] cr3 writes=… skips=… fs writes=… skips=…`；`qemu_smp_test.py` 要求写与跳过两类计数都大于 0——写过代表首装与跨进程切换，跳过代表同进程线程切换。
- **实测（1 vCPU、`smpbench 1`、同一宿主改动前后各一次）**：`yield` 16.9→3.2 µs、`ipc` 352.7→84.8 µs/轮、`cswitch` 208.3→13.4 µs、`tlb` 224.9→16.5 µs；`spin` 与 `syscall` 不动（它们不换地址空间）。

### 惰性 FPU 切换

上下文切换不再搬运浮点状态。`arch_task()` 只做三件事：更新本核 `TSS.rsp0`、按需装载 CR3、按需装载 `IA32_FS_BASE`（后两者相同就跳过，见上一节）；512 B 的浮点映像留到线程真的执行 x87/SSE 时再装（K1.8 第四片）。

- **属主**：每 CPU 一个 `fpu_owner[SF_MAX_CPUS]`，记录"寄存器里那份状态属于哪个任务"。只有真的执行过 FP 指令的任务才会成为属主——纯整数线程从头到尾不产生一次 FXSAVE/FXRSTOR。
- **切换**：属主就是目标线程（刚被换下又被选回来）时直接 `CLTS`，寄存器里的值继续有效；否则把属主已用过的状态 FXSAVE 回它的私有区、清空属主，再置 `CR0.TS`。内核以 `-mno-mmx -mno-sse -mno-sse2` 编译，自身不产生 FP 指令，所以 TS 在 ring0 不会误触发。
- **装填**：目标线程第一条 x87/SSE 指令触发 `#NM`（向量 7），`interrupt_dispatch()` 在任务表路径上先调 `arch_fpu_fault()`：`CLTS` → 补存旧属主（防御性）→ `fninit; fldenv empty_fpenv; fxrstor64` 装入本线程映像 → 返回原帧重执行那条指令。这条路径不改调度状态，与串口/`SYS_TICKS` 快路径同一契约。
- **终结与空闲**：`task_dead`/`thread_exit` 调 `arch_fpu_detach()` 撤销属主（槽位会被复用，迟到的 FXSAVE 不能落到新任务头上）；`schedule()` 进空闲前调 `arch_fpu_release()` 把属主状态存回私有区——空闲期间没有切换替它保存，否则它被别的核唤醒时会装回更早的旧映像（跨核迁移的正确性依赖这一点）。
- **可观测性**：关机前打印 `[FPU] lazy loads=<#NM 次数> saves=<切换保存次数>`；`qemu_smp_test.py` 要求两项都大于 0，证明"惰性"路径真的在用，而不是把状态搬丢了。
- **正确性证据**：启动自检的 `sf_selftest_fpu()` 让 3 个工作线程与调用线程各自在 x87 里维护一个"自我取反"（`acc = C - acc`）的精确累加器，持续 10 个滴答不离开 FP 代码——定时器抢占因此几乎必然落在寄存器值还活着的时候；每个线程用不同的 C 与种子，只有"自己的状态被完整保存并装回"时值才始终落在 `{seed, C-seed}` 里。把 `arch_task()` 改成不置 `CR0.TS`（即完全不切浮点状态）后这一项立刻失败，说明用例真的能抓住漏存/漏装。
- **代价**：同一宿主连续两次配对实测，`yield`（一次系统调用 + 一次调度决策、不换线程）18.3 → 16.4 µs（1.12×），另一次 18.6 → 14.7 µs（1.26×），即每次调度省下 2–4 µs。IPC 往返与上下文切换的数字不动——它们的线程是纯整数的，本来就不是 FPU 属主，这正是"按需付费"的预期。剩下的十几 µs 不在 FPU 上：K1.8 第五片查出它主要是每次切换无条件重写 CR3 附带的整 TLB 失效，改成"相同就跳过"后同一基准 `yield` 降到 3.2 µs、`cswitch` 从 208 µs 降到 13.4 µs。

### 配置

受信任串口 shell 提供：

```text
threads 1            # 查询进程线程上限/已用
threads 1 4          # 设置上限
cpu-budget 1         # 查询 CPU 预算
cpu-budget 1 60      # 设置窗口内 tick 上限
threads-test         # 创建/回收线程并检查配额与预算
smpbench 2           # K1.7 多核基准：用户态对照/系统调用/IPC 往返/上下文切换/TLB 定向失效
```

`priority` 命令保持原有语义。没有新增 wire 结构：线程请求复用既有系统调用编号 26–28，`SfThreadRequest` 为 40 字节（size/flags/entry/argument/tls/clear_tid），前 24 字节与旧布局一致，旧调用方仍可按 `size=24` 使用；ABI 快照只追加。

线程探针让 31 个工作线程主动让出 CPU，保持所有槽位占用并验证超额创建返回
`SF_NO_SPACE`。主线程放行后，在同一 200 tick 截止时间内逐个核对内核清零
`clear_tid`，再创建并等待一个复用槽位的线程。每轮串口测试分别核对应用和 Root
的成功标记，并等待 Root 检查已退出线程的配额和返回提示符。

### 验证与限制

`test_scheduler`、`test_sched_ipc` 覆盖原有选择/老化/唤醒路径；`test_scheduler` 额外覆盖每 CPU 队列入队/出队、默认亲和、按负载选核、空闲核迁移、亲和阻止迁移、`SYS_TASK_AFFINITY` 的参数门禁/重新排队，以及本地定时器中断的滴答归属（CPU0 推进全局滴答、其他核只累加本核计数、抢占 IPI 不产生滴答）；`test_threads` 用实际 `task_new`/`SYS_THREAD_CREATE` 路径覆盖线程创建、共享地址空间、配额拒绝与预算过滤。`qemu_priority_test.py` 在真实 VM 验证优先级；`qemu_smp_test.py` 按 `--cpus` 逐档启动产品镜像，检查 `SMP: cpus=<n>`、每核本地定时器证据行、线程/预算命令输出、`[MM]` 装载计数（CR3 的写与跳过都必须出现）与关机路径。

2026-12-03 扩展评估使用 QEMU 11.0.92、q35、TCG 和 max CPU。4 核与 8 核均全部上线，
两轮线程探针和预算操作通过，磁盘字节一致。8 核存储与 virtio-net 共存 VM 通过 INTx、
DHCP、ARP、ICMP、UDP 和 TCP。可用以下命令复测。

```text
python tests/qemu/qemu_smp_test.py --cpus 4 8 --report build/smp-matrix-results.json
python tests/qemu/qemu_smp_bench_test.py --cpus 1 2 4 --report build/smp-bench.json
python tests/qemu/qemu_net_test.py --disk --cpus 8
```

### 多核基准（K1.7）

`smpbench <level>` 在 PID1 内起工作线程跑五个相位，一行一个指标（`ops` / `ns` /
`ns_per_op` / `ops_per_s`），字段含义与判定口径见 `tests/qemu/qemu_smp_bench_test.py`：

| 相位 | 负载 | 度量对象 |
| --- | --- | --- |
| `spin` | 纯用户态循环，每 4096 次读一次 TSC | 对照行：该机器上的 vCPU 到底能不能并行 |
| `syscall` | `SYS_TICKS` 往返，每 256 次核对一次窗口 | 内核入口 + 全局锁 + 返回的固定成本 |
| `ipc` | 一对线程两个端点，请求/应答各一个 | 点对点直投（发送方阻塞接收、接收方回发） |
| `cswitch` | 一对线程 futex 0/1 握手 | 每次交接一次阻塞唤醒 |
| `tlb` | 反复建/拆一页 | 拆映射对本进程其它运行核的定向失效代价 |

每个线程用自己的 TSC 划 400 ms 窗口，主线程按滴答小睡等收尾，因此 1 核上也不会
出现"忙等把被测量线程挤掉"的失真；IPC 与上下文切换用绝对截止时间退出，稳态里
不为收尾多打系统调用。实测（2 宿主核、256 MiB、TCG）：`spin` 1→2 vCPU 1.97×，
说明 vCPU 真的并行；`syscall` 在 `SYS_TICKS` 走免锁快路径之前是 88.3k→66.6k/s
（不涨反跌），之后是 1.25M→0.80M/s；`ipc` 12.4k→2.1k 轮/s、`cswitch`
74.9k→9.0k 次/s（跨核交接，见下）；`tlb` 单次拆映射 15.7/272/2585 µs
（目标核 0/1/3，随核数上升，符合"每多一个核多一次定向 IPI"）。

结论：用户态能随核数扩展，**没拆锁之前的内核入口不能**——每个系统调用都要取全局
ticket lock，加核只增加争用。K1.8 的第一片把 `SYS_TICKS` 从这条路径上摘出去
（`interrupt_dispatch()` 在取锁前回填计数就返回，不改任务状态、不重调度），
系统调用行随即从 0.75× 变成 1.0×–1.5×（本机噪声大，只看绝对量级：88.3k → 2.0M 次/s）；第二片把等待者/超时查找从整表扫描
（`SF_MAX_THREADS` = 1024 槽）换成 `sf_task_scan`（"曾分配到的最高槽 +1"，
由 `task_scan_touch()` 在槽位分配点抬高，槽位总取最低空位所以是安全上界），
宿主 IPC 往返 1335→882 ns，guest IPC 行 1 核 +7.5%、4 核 +21%——但 1→2 仍是
0.95×，**IPC 与切换剩下的 ~120 µs/次不在等待者查找里**，而在 syscall→
`schedule()`→`arch_enter` 的切换路径上。

`yield` 诊断行把最后一块拼图补上：一次系统调用加一次 `schedule()`（1 个工作单元，不换线程）要 11–18 µs（随宿主负载波动），而纯陷入/返回只要 0.48–0.8 µs、用户态循环 2 ns。也就是说 IPC 往返与上下文切换里，有一大块是每次进场都做的固定成本而不是锁。K1.8 第四片先搬走 FXSAVE（惰性 FPU 切换，配对实测 `yield` 18.3→16.4 µs 与 18.6→14.7 µs，每次调度省 2–4 µs）。

真正的大头在第五片才被定位到：**每次切换无条件重写 CR3 附带的整 TLB 失效**。改成"与本核已装载的值相同就跳过"（见"装载地址空间与 TLS"）后，同一宿主同一镜像的 1 vCPU 档：`yield` 15.5→3.1 µs、`ipc` 338→81 µs/轮、`cswitch` 208→13.4 µs、`tlb` 221→15.7 µs，而 `spin` 与 `syscall` 不动——三者相减即可看出，之前 IPC/切换里的上百微秒绝大部分是 TLB 反复作废后的页表重填，不是锁也不是调度决策。

跨 vCPU 档的改善小得多（2 vCPU：`ipc` 846→468 µs、`cswitch` 391→112 µs；4 vCPU：`ipc` 3252→2688 µs、`cswitch` 1299→775 µs）：多 vCPU 时一次交接是"阻塞 → 定向 IPI → 空闲核重新调度"，延迟由跨核唤醒与 2 核宿主上的超配排队决定，同核那套 TLB 收益在这里只占小头。因此基准用例把跨档门槛改成绝对下限（IPC ≥ 200 轮/s、切换 ≥ 800 次/s），倍数不作为通过条件——同核变快会把跨核档误判成塌陷。

4 vCPU 的全线回退不是新回归：本机只有 2 个宿主核、容器配额 2 CPU，4 个 vCPU 每个
只能分到半个核，因此这一档只作为"争用不失控"的下限检查，不用来判断扩展性。

本次 QEMU 的 max CPU 对象报告 `x2apic=true`。MADT 解析保留 type 9 的完整 32 位 APIC ID，
并在串口报告有效记录数。宿主 11 项断言覆盖 RSDT、XSDT、重复和禁用记录、表长度与校验和。
启动路径按 CPUID 选择后端：有 x2APIC 位就用 MSR 访问 LAPIC 与发 IPI，否则退回 xAPIC MMIO（本机 TCG 属后者，见"x2APIC 与中断亲和"）。MADT 解析保留 type 9 的完整 32 位 APIC ID，并在串口报告有效记录数。宿主用例固定了 MSR 映射与 ICR 打包。
2 核与 8 核启动回归通过，IOAPIC 的 PCI INTx 以向量 `0x50` 投递到 BSP（当时还没有中断亲和，K1.5 起改为按 GSI 亲和到 AP）。
调度器按核从本核运行队列选任务，空闲核可迁移其他核的就绪任务。x2APIC 后端仍需在支持它的机器（KVM 或真机）上复测启用路径。
[Intel SDM](https://cdrdv2-public.intel.com/874240/325462-090-sdm-vol-1-2abcd-3abcd-4.pdf#page=3589)
[ACPI MADT 记录定义](https://github.com/torvalds/linux/blob/master/include/acpi/actbl2.h)

尚未实现：线程 join/等待返回值、CPU 热插拔、TSC-deadline 定时器；每 CPU 预算窗口只在 BSP 推进，严格硬实时与优先级继承不在当前范围。原有固定期限 RPC 的等待会受新调度影响，协议没有自动延长期限。

## CPU 上下文边界

Core 0 的每个执行流（任务主线程或同进程线程）拥有私有、16 字节对齐的 512 字节 FXSAVE64 状态。该状态是内核内存，不接受用户提供的保存/恢复指针；同进程线程共享地址空间但各自保存浮点上下文。

### 已复现的问题

在 c565c40 的原镜像中，两个正确签名的普通应用先后运行：第一个向 XMM0 写入哨兵并 yield/退出，第二个读出相同值。legacy 和 VT-d/modern 两个实际 VM 均复现，见 build/cpu-state-baseline.json 及对应串口日志。六项原发布摘要和磁盘字节保持，测试没有修改生产镜像或增加特权接口。此为进程间寄存器数据泄漏，不是仅根据缺少代码作出的推断。

### 实现

初始化要求 CPUID 的 x87、FXSR、SSE 和 SSE2；CR0 保留 WP，设置 MP/NE，清除 EM/TS。CR4 设置 OSFXSR/OSXMMEXCPT，CPU 宣告时同时启用 SMEP 与 SMAP，明确清除 OSXSAVE；EFER 清除 FFXSR，确保 CPL0 不省略 XMM 的保存/恢复。内核 RAM 访问走恒等映射，SMAP 不需要在用户窗口临时置 AC。只支持 x87、MMX、XMM0–15 和 MXCSR；AVX/AVX-512、XSAVE 扩展、AMX 和完整 TLS 不在当前配置内。CPU 宣告 AVX 硬件不代表本操作系统启用了 AVX。

每次从用户态进入中断/系统调用后，在可能结束或切换任务前以 FXSAVE64 保存当前任务。调度选中下一任务、更新 CR3 后，先以无等待 FNINIT 和固定零指针 FLDENV 环境清理旧状态，再以 FXRSTOR64 恢复其私有状态；初次进入同样恢复。内核 C 继续禁用编译器 SSE/MMX，内核 IRQ 路径不使用浮点，保存操作不等待未屏蔽的 x87 异常。用户的待处理异常由其后续用户指令触发，不能在其他任务中继承。

创建或复用任务槽时清空整个状态，显式写入 x87 控制字 0x037f 和 MXCSR 0x1f80。物理 x87 数据、XMM、状态/标签、指令/数据指针均从零开始。仅执行 FNINIT 不会清除 x87 数据寄存器，也不会初始化 XMM/MXCSR，因此不能单独用来隔离新进程。上下文从用户硬件状态保存，恢复时不存在用户可写的内核状态映像。

### 多核上下文（SMP）

BSP 在 `smp_init` 中先建立 `cpus[0]` 记录、启用 LAPIC 并把 `GS_BASE`（MSR `0xC0000101`）指向本核 `Cpu`，`cpu_index()` 由此读取核索引，不依赖共享全局。AP 通过 0x8000 的 16→32→64 位 trampoline 进入 `ap_entry_c`，建立自己的 GDT/TSS/故障栈后置 `online`；每 CPU 的 GDT 槽位固定（0x08 代码、0x10 数据、0x28 TSS），TSS 的 `rsp0` 在 `arch_task` 切换时指向该任务的内核栈。IDT 全核共享；每核的 LAPIC 周期定时器（向量 `0x72`）驱动本核抢占，IPI（向量 `0x70` 抢占、`0x71` 重调度与 TLB 刷新）负责跨核通知。

切换上下文时 `arch_task` 更新 `rsp0`、CR3、FNINIT/FLDENV/FXRSTOR，再 `iretq` 进入用户帧。空闲等待不继续使用刚换出任务的内核栈：每 CPU 有独立 16 KiB 空闲栈，进入前先切到内核地址空间，因此 LAPIC MMIO 页始终可写，进程页表回收不会影响空闲核。LAPIC 基址固定为 `0xFEE00000`，在启动页表、AP 页表和每个任务空间的 3–4 GiB MMIO 窗口中都建立映射；AP 的 LINT0 屏蔽，BSP 保持 ExtINT。

SMP 机制的验证范围为 QEMU q35 TCG 的 1、2、4 核（完整回归）；8 vCPU 在只有 2 个宿主核的构建机上无法稳定跑完启动自检，`HEAD` 基线同样失败，因此 8 核可用性仍是 K1 退出条件而非已证能力。CPU 热插拔、TSC-deadline 与跨核实时保证待补；x2APIC 的启用路径需在 KVM/真机复测，本机 TCG 只能验证回退与编码。

### 验证范围

最终产品完整回归通过（1074.85秒、143VM），日志build/kernel-cpu-isolation-final-test.txt，全部既有回归与六项摘要一致。tests/host/test_task_pid.c 在实际 task_new 路径增加一千次带脏状态的 DEAD 槽复用，检查完整初始映像及对齐，新增 3000 项断言。services/fpprobe.c 检查初始物理寄存器、指针与控制值；按 PID 生成不同的 x87/MMX/XMM0–15 和舍入控制，经过 yield、系统调用与不主动让出的 TSC 循环后检查保持。

cpu-state-test 诊断会启动两个实际同时存活的应用。专项 VM 使用宣告 AVX/XSAVE 的 max CPU，同时要求 OSXSAVE 未启用，验证 AVX、x87 和跨 yield 的待处理 x87 异常仅终止原应用，以及超时终止后槽复用的清零。该工具用于当前 QEMU 平台回归，不代表所有物理 CPU、微架构侧信道已经验证；多核路径另由 tests/qemu/qemu_smp_test.py 在 -smp 2 下验证。

部分 CPU/模拟器对 ES=0 的异常指针采用省略行为，单独 FXRSTOR 不能作为新任务指针清理手段。零 FLDENV 不执行会记录内核操作数地址的浮点运算；探针以 FNSTENV 再检查新任务的实际指令/数据指针。当前 TCG 专项不能证明非零 FOP/FIP/FDP 的完整恢复，不能据此宣称覆盖所有物理 CPU 的异常指针语义。

机制参考：[Intel SDM Volume 2A，FINIT/FNINIT、FXSAVE、FXRSTOR](https://cdrdv2.intel.com/v1/dl/getContent/671199)；FINIT/FNINIT 说明物理数据不变，FXSAVE64 表规定 512 字节布局和 16 字节对齐，FXRSTOR64 恢复 64 位指针与全部 XMM。更广的硬件支持须继续独立验证。

实际专项迭代中，随仓库提供的 QEMU 11.0.92 TCG 对未屏蔽的 SSE 0/0 设置 MXCSR.IE，未交付 #XM。测试区分真实 vector 19 与 status-only 两条结果，将各传输观察写入 fpu-context-results.json 和总结果；status-only 路径额外检查 0x1f01 跨 yield 保持，不将其记为已通过 SIMD 异常交付。Core 已启用 OSXMMEXCPT 并沿用一般用户异常隔离入口，真实硬件 #XM 仍待独立验证。

FFXSR 依据 [AMD64 System Programming，EFER bit 14](https://www.amd.com/content/dam/amd/en/documents/processor-tech-docs/programmer-references/24593.pdf)，其启用时 CPL0 的 FXSAVE/FXRSTOR 会省略 XMM。当前明确关闭这项优化。

## 私有物理池页面配额

Core 0 为每个任务计数现有物理分配池中由该 PID 拥有的 4 KiB 页面。物理池在启动期按 EFI 内存图发现（管理 8 GiB 地址范围内的可用 RAM）；所有新建及复用任务默认页上限 4096 页（16 MiB），不继承父任务或旧任务配置。限制是准入上限，不是预留：其他任务占满全池时，即使尚未达到自身上限，分配也会失败。

计费包括私有映像、用户栈、参数页和新分配的页表页；借用的 bundle/设备映射不按其映射字节重复计费，但为映射分配的页表仍计费。静态内核存储、内嵌内核栈、固定 DMA arena 和其他内存对象不属于这个池计数。它不等于清单 `resource_limits.memory` 的映像字节约定，也不会自动将该声明转成此配额。

### 创建与管理

`SYS_SPAWN_LIMITED=23` 参数为 `(load_plan, pages, reserved)`。仅 PID 1 可调用；pages 必须为完整规范整数 0–4096，reserved 必须为 0。SDK 为 `sf_spawn_limited(plan, pages)`。它复用原 `SfLoadPlan` 与验证流程，在分配任何子任务页面前安装预算，没有新的 wire 结构。原 `SYS_SPAWN` 保持默认上限和调用约定。

合法但不足的预算返回 NO_SPACE；构造失败会释放已经分配的页表/私有页、能力和设备引用。失败仍消耗一个单调 PID，不回收编号或绕过 PID 耗尽保护。0 上限合法，但不能完成需要页面的任务创建。当前管理器的普通应用启动仍走默认策略；新接口供根进程服务显式选择预算，不扩张普通应用的创建权限。

`SYS_TASK_PAGE_LIMIT=24` 参数为 `(pid, pages, operation)`，仅 PID 1 可管理仍为 READY/BLOCKED 的规范 PID 1–INT32_MAX：

- `SF_LIMIT_QUERY=0`：pages 必须为 0，返回配置上限。
- `SF_LIMIT_SET=1`：设置并返回 0–4096 的上限；低于已拥有数量返回 BUSY，配置和映射保持。
- `SF_LIMIT_USED=2`：pages 必须为 0，返回当前拥有数量。

SDK 为 `sf_task_page_limit` 和 `sf_task_page_usage`。无效参数/高位别名返回 INVALID，死亡/未知任务返回 NOT_FOUND；普通应用无论参数是否有效都返回 DENIED。降低不驱逐或解除既有映射，提高不预留页面。`page-limit <pid> [0..4096]` 显示 limit 与 used，两次读取不是原子快照，后续降低仍以 SET 结果为准。

### 计数与回收边界

分配按准确 PID 查找任务，允许正在构造的 EMPTY 和活任务，拒绝零/未知/死亡拥有者；只有实际分配成功才增加计数。达到任务预算或全池耗尽的失败不改变页面拥有者和计数。释放按实际池拥有者清零页面，并将该 PID 的计数归零；任务死亡先标为 DEAD 的原有顺序仍可正确回收。

一次地址空间构造可能成功分配中间页表后在后续分配失败。这些页面仍计费，并由整个失败任务的回滚统一释放；这里不宣称每次失败 `space_map` 都完全不分配，也没有新增一般用户映射接口。单核串行准入不能当作多核计数/回收证明。

### 验证状态

新增宿主测试使用实际分配器：298045 项检查，含 1000 组独立预算/交错轨迹、全池和单任务耗尽隔离、页面唯一性/清零、页表计费、借用映射和死亡/编号复用。另有 3033 项实际 core 控制/预算创建检查，含 1000 组已用/预算组合、权限/参数宽度、BUSY、创建前准入、失败回滚与默认复用；原 42 项内存与 8022 项创建检查保持。

legacy/modern 专项验证有界失败创建后仍可成功创建，真实私有页/页表占用、降低到 used 与 BUSY、非合作任务抢占、死亡回收、默认复用、普通应用拒绝和文件/磁盘字节保持。当前执行状态以 PROGRESS/TESTING 为准；未完成的专项或完整回归不作为通过发布。
