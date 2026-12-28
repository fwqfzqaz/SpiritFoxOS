# 事务持久化与应用更新

2026-12-25。持久化卷是独立的卷（F2 起为 GPT Linux 数据分区上的 ext2，legacy
镜像仍可为 FAT32），固定文件存储 `services/fat_store.c` 在其上维护一组有界文件与版本清单。旧的双银行 SFTXN 格式已删除；应用更新的 A/B 槽与
试运行状态机保持不变。

## 固定文件与版本清单

持久化卷根目录固定包含六个键，每个文件最大 16 KiB：

| 路径 | 用途 |
| --- | --- |
| `/notes/user` | 用户持久笔记，普通 open/read/write/seek/truncate |
| `/boot/current` | 当前已确认应用选择记录（160 字节） |
| `/boot/revoked` | 已撤销签名者 key_id，32 字节条目数组 |
| `/slots/a.sfk`、`/slots/b.sfk` | A/B 应用包 |
| `/boot/pkg.db` | 模块/应用安装注册表（≤16 KiB，SHA-256 尾） |

`/boot/gen` 是提交点，格式如下（小端）：

| 偏移 | 字段 |
| --- | --- |
| 0 | magic[8] = `SFSTOR01` |
| 8 | version:u32 = 1 |
| 12 | generation:u64 |
| 20 | volume_id[16]，取自挂载卷的卷标识（FAT32 BPB 序列号或 ext2 UUID） |
| 36 | count:u32 ≤ 6 |
| 40 | count × 77 字节条目 |

每条目为 `name_len:u8`、`name[40]`、`bytes:u32`、`content_sha256[32]`。清单长度
恰为 `40 + count × 77`，可放入单个 512 字节簇，作为一次提交的最终单簇写入。

## 提交与恢复

`sf_fat_store_commit` 的顺序固定为：

1. 逐文件写入数据（创建/截断后写入），必要时 flush；
2. `flush` 使文件数据与目录项落盘；
3. 写入新的 `/boot/gen` 单簇清单并再次 flush。

任一步写盘或 flush 失败都会关闭卷（`ready=0`）并返回 `SF_COMMIT_UNCERTAIN (-20)`。
错误不等于回滚：新的数据或清单可能已经部分落盘。generation 达到 `UINT64_MAX`
后拒绝继续提交，避免回绕。

挂载时读取并校验 `/boot/gen`：magic、版本、卷标识、条目数、长度、每个文件的大小与
SHA-256 必须全部一致；任何不一致都返回 `SF_BAD_FORMAT`，不提供“猜测性恢复”。
清单缺失且卷可写时，挂载会创建 `/boot`、`/notes`、`/slots` 并写入 generation=1 的
空清单；清单缺失且卷只读时按空状态（generation=1）处理，供候选镜像校验使用。

与旧双银行实现的差异：不再保留两份完整快照，因此不能保证崩溃后总是回到旧值。
FAT32 没有原子 rename；ext2 的 rename 意图只覆盖目录项改名，固定文件提交仍是
“数据 -> flush -> 清单 -> flush”的顺序写。这满足原型阶段的有界存储与快速挂载，
但不提供硬件级多文件事务保证；完整日志与 fsck 属于 F4。

## 固定磁盘布局

legacy 镜像仍是两个 64 MiB FAT32 卷：

| 扇区 | 内容 |
| --- | --- |
| 0–131071 | 卷 1 `/disk`：FAT32 引导扇区、双 FAT、根目录与资源文件 |
| 131072–262143 | 卷 2 `/persist`：FAT32 元数据、固定文件与 `SFSTOR01` 清单 |

GPT 布局下（`mkdisk.py --layout fat32:..,ext2:..`），`sf-fs` 取第一个 Microsoft
基本数据分区作为 `/disk`，`sf-persist` 取 Linux 文件系统数据分区作为 `/persist`
并自动探测为 ext2。`persist_volume.c` 返回 `base+length`，`sf-persist` 把卷内 LBA
换算到分区；GPT 存在但缺少数据分区时明确失败，没有 GPT 时回退 legacy 固定偏移。
持久化固定文件、代次与 `SFSTOR01` 清单语义在 FAT32 与 ext2 上相同。

## 进程边界与持久化 RPC

`services/persistence.c`、`services/fat_store.c`、`services/fat32.c`、
`services/update.c`、`services/version.c` 与更新策略链接进独立的
`sf-persist.sfmod`。`sf-init` 通过 `include/persistence.h` 的有界 RPC 访问：
挂载、笔记读写/截断、阶段上传、安装、开始/完成试运行、撤销、导出与静态快照。
磁盘格式与提交顺序只在 sf-persist 进程内出现。

RPC 的回复必须匹配发送者、请求号、完整协议头与操作码；成功状态不窄化接受。
编号耗尽返回 `SF_NO_SPACE`，不发送零号。丢失驱动端点时客户端进入关闭状态，
不获得根进程的终止或设备检查权限。

## 已挂载卷的只读元数据

`persist_notes_size`、`state_read`、静态快照和导出使用内存中的已校验文件表，
不触发磁盘 I/O，也不改写卷。`persist_quiescent` 对 TRYING / PENDING 状态返回忙，
拒绝把未确认的更新当成稳定状态。卸载或重挂载后重新从清单恢复。

## 应用更新 A/B 槽

仍只管理一个 native 应用的双槽更新：

- `/boot/current` 记录当前选择槽、app_id、包摘要、签名版本与试运行状态；
- `/slots/a.sfk`、`/slots/b.sfk` 存放候选与回退包；
- `persist_begin` 标记 TRYING；按时退出 0 后 `persist_finish(1)` 确认；
- 失败、超时或显式 `persist_finish(0)` 回退到另一个完整槽；
- 已确认包的签名版本形成软件下限，拒绝降级或同版本换包；精确重装不写盘。

回退只恢复应用选择器。控制台输出、网络与未来文件副作用不能由选择旧包撤销。
磁盘摘要不提供离线存储认证；整盘旧镜像回放不在防护范围内。

## 签名锚点与密钥撤销

`revoke-key /disk/bin/app.sfk` 固定磁盘包快照，要求其携带任一有效锚点签名，然后
把 key_id 以 32 字节条目追加到 `/boot/revoked`。重复撤销返回 `UNCHANGED`。撤销状态
在挂载时、任何包重新验证之前加载；被撤销签名者的既有槽位包仍证明完整性，但执行
入口重新验证时按 `SF_REVOKED` 拒绝。

## 候选卷校验

`persist_candidate_verify_volume` 用只读块回调挂载候选卷视图（卷内 LBA 0 起，
自动探测 ext2 或 FAT32），重建 `SfFatStore` 并校验清单；随后重放撤销集合并与预期快照逐字节比较。候选卷必须
通过同一 `sf_fat_store_mount` 路径，任何 FAT/清单/摘要不一致都拒绝。校验过程
不写设备、不借用全局暂存缓冲。Root 在每次候选校验的第一次读取时，复用挂载路径的
GPT 或旧布局定位逻辑，建立只读分区视图。候选始终使用卷内 LBA。自动探测遇到设备错误
立即返回，不再读取其他格式的超级块。

## 验证与限制

宿主用例覆盖：

- `test_fat32`：格式化、清单提交、代次递增、重挂载校验、数据篡改拒绝；
- `test_persist_snapshot_volume`、`test_persist_candidate_volume`：快照结构与候选卷；
- `test_persist_metadata`、`test_persist_quiescence`：RPC 元数据与静默判定；
- `test_persist_verify`：读回调边界、超时与畸形卷；
- `test_persist_ext2`：固定文件存储运行在 ext2 卷上的代次、提交、截断、重挂载与
  `e2fsck -fn`；
- `qemu_persist_ext2_test`：GPT FAT32/ext2 混合盘上的真实写入与重启读回。

QEMU 用例使用镜像副本，覆盖笔记写入、重启读回、A/B 安装与回退、可写盘 mkfs。
不再验证旧双银行的 261 个操作边界故障注入；`SF_COMMIT_UNCERTAIN` 语义仍保留，
但固定文件提交不承诺崩溃后一定保留旧值（ext2 的 rename 意图只覆盖单次 rename）。真实断电、磁盘固件缓存丢失与写完成未知
仍需独立硬件测试。
