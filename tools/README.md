# 工具

所有工具只在工作区内读写，不修改全局环境。固定版本 Zig 下载到 `.tools/`，缓存与临时文件位于 `.cache/`。

## 入口

| 脚本 | 作用 |
| --- | --- |
| `fox/`（根入口 `fox`） | 统一 CLI：把下列入口收拢为 `fox build`、`fox test`、`fox qemu <场景>` 等子命令，并提供 `fox doctor` 环境诊断与 `fox new` 应用/模块生成器。 |
| `bootstrap.py` | 下载并校验固定版本 Zig，准备 Monocypher。默认也准备或检查 QEMU/OVMF，仅跑宿主测试时可用 `--host-only`。 |
| `build.py` | 构建内核、UEFI 镜像、sfmod、应用与测试盘。 |
| `test.py` | 按 `tests/manifest.json` 运行宿主/集成/QEMU 用例；每个用例写 `build/results/<name>.json`，完整套件再聚合 `build/test-results.json`。 |
| `evidence.py` | 用例证据的唯一写入/读取/汇总实现，供 `test.py` 与发布工具复用。 |
| `release_report.py` | 完整套件通过后读取产物与用例证据，生成发布门 `build/test-results.json`。 |
| `limits.py` | 测量声明上限与宿主/QEMU 性能；`--host-only` 用于 PR，全量用于 nightly。 |
| `limits_compare.py` | 将当前 limits 结果与 `tests/limits-baseline.json` 比对，执行 PR 阈值门。 |
| `docs_facts.py` | 从源码常量、ABI 快照与包格式生成文档事实块（`--write`）。 |
| `doc_lint.py` | 校验事实块与文档数字声明，检出“32 任务”“15 项 POSIX”一类漂移。 |
| `package_release.py` | 校验测试结果与镜像摘要后生成发布包。 |
| `abi.py` | 实际编译共享头文件目录，采集固定宽度 ABI 数值，并离线检查或比较报告。 |
| `dev/usb_boot.py` | 真机 U 盘部署与信息回收：`deploy` 写入 `\EFI\BOOT`，`collect` 归档 `BUILDINFO.TXT`（对应 `fox usb deploy` / `fox usb collect`）。 |

根目录 `fox`（`fox.py` + `tools/fox/`）把上述入口映射为 `fox build`、`fox test`、`fox release` 等子命令，并透传相同参数；`fox <命令> --help` 查看选项。

## 脚手架生成

`fox new app <名称>` 在 `apps/<名称>/` 生成 `main.c` 与 `sf-package.json`；`fox new module <名称>` 在 `services/<名称>/` 生成同样结构。`tools/build.py` 会自动发现 `sf-package.json`，把目录名作为产物名打包进启动 bundle 与测试盘，无需改动构建脚本。清单字段与 sfpack 一致，额外使用 `kind`（app/module）与 `sources`（相对包目录的源文件）两个构建键。

`python3 tools/abi.py capture` 生成当前头文件快照，`python3 tools/abi.py check build/abi-current.json` 对照审阅参考；`diff <before> <after>` 离线报告增删改。离线比较不依赖编译器，范围见 [ABI 快照说明](../docs/architecture/ABI_SNAPSHOT.md)。

## 包工具

`package/` 保存磁盘与包格式实现，被构建、测试与发布共用：

- `sfpack.py`：SFMOD1/SFK1 打包、签名与检查。
- `manifest_profile.py`：有界无重复键 JSON 源读取与 `native-source-v1` 固定作者约定。
- `mkfat.py`：生成 `/disk` + `/persist` 双 FAT32 卷镜像；`mkreadfs.py`、`mkpersist.py` 是兼容包装。
- `mkext2.py`：生成 ext2 rev1 镜像（4 KiB 块、256 字节 inode、多块组、稀疏输出），支持 `--inodes` 与 `--empty-files`，供 ext2 测试、100 GiB 验收与 `/persist`。
- `mkdisk.py`：生成 GPT 整盘镜像（PMBR + 主/备 GPT + FAT32/ext2 分区），按需稀疏写出。
- `mkpersist.py`：生成 2 MiB 双银行事务镜像。
- `crypto_host.c`：供 Python 通过 ctypes 调用的 C 加密/校验桥。

这些模块不是独立入口；从仓库根目录运行，例如：

```bash
python3 tools/package/sfpack.py inspect build/hello.sfk --public-key build/application.pub
python3 tools/package/sfpack.py manifest-schema
python3 tools/package/sfpack.py validate-manifest build/hello-source.json --kind app
```

离线 schema/源校验无需 C 共享库或签名密钥；`module` / `app` 可加 `--strict-manifest`，默认保留自由元数据。所有 JSON 打包输入都拒绝重复键、非法数字和超预算源文件。约定及独立 schema 见 [清单源文件说明](../docs/architecture/MANIFESTS.md)。

## 开发辅助

`dev/` 存放仅用于特定宿主机环境的适配脚本，不参与构建、测试或发布。

`linux_elf_check.c` 是 S1 Linux 装载核心的宿主检查工具：直接复用 `services/linux_image.c`，对给定 ELF 做有界校验，或按指定 PIE 基址试装载并输出段计划。它由 `tests/integration/test_linux_elf.py` 编译调用，不是独立发布入口。
