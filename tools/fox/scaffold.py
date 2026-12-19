"""生成新的 ring-3 应用 / 模块骨架。

产物只依赖 `sf-package.json` 声明，`tools/build.py` 会自动发现并打包，
因此新增代码不需要改动构建脚本里的硬编码清单。
"""
import json
import re
from pathlib import Path

SPEC_NAME = 'sf-package.json'
NAME_PATTERN = re.compile(r'^[a-z][a-z0-9_-]{1,23}$')

APP_MAIN = """/* __NAME__：由 `fox new app` 生成的 native 应用骨架。
 * 入口 sf_main 由 services/start.S 调用；返回 0 表示正常退出。
 * 可申请的能力见 sf-package.json 的 requested_caps，构建期由 sf-init 授权。 */
#include "libsf.h"
#include "arguments.h"

long sf_main(const SfBootArgs *a, size_t bytes) {
    if (sf_boot_arguments_validate(a, bytes)) return SF_BAD_FORMAT;
    sf_log("__NAME__: hello from ring 3\\n");
    for (unsigned i = 0; i < a->argc; i++) {
        const char *value = sf_argument(a, bytes, i);
        if (!value) continue;
        sf_log("  arg: ");
        sf_log(value);
        sf_log("\\n");
    }
    return 0;
}
"""

MODULE_MAIN = """/* __NAME__：由 `fox new module` 生成的 ring-3 模块骨架。
 * 模块由 sf-init 按包清单启动，通过 a->service 端点接收请求。
 * 完成协议处理后用 sf_send 回复发起方，再回到接收循环。 */
#include "libsf.h"
#include "arguments.h"

long sf_main(const SfBootArgs *a, size_t bytes) {
    if (sf_boot_arguments_validate(a, bytes)) return SF_BAD_FORMAT;
    sf_log("__NAME__: module ready\\n");
    for (;;) {
        SfMessage message;
        long sender = sf_recv(a->service, &message, sf_deadline(1000));
        if (sender == SF_TIMEOUT) continue;
        if (sender < 0) return SF_BAD_FORMAT;
        /* TODO: 按 message.h.opcode 分发，并向 sender 回复结果。 */
        (void)sender;
    }
}
"""


def validate_name(name):
    if not NAME_PATTERN.fullmatch(name or ''):
        raise ValueError('名称需匹配 ' + NAME_PATTERN.pattern + '（小写字母开头，2–24 位）')
    return name


def build_spec(kind, package_id, caps, memory, category):
    if kind == 'app':
        spec = {'kind': kind, 'app_id': package_id, 'version': '0.1.0',
                'runtime_id': 'org.spiritfox.native', 'app_abi': 1,
                'requested_caps': list(caps), 'resource_limits': {'memory': int(memory)},
                'sources': ['main.c']}
    else:
        spec = {'kind': kind, 'module_id': package_id, 'version': '0.1.0',
                'category': category, 'requested_caps': list(caps),
                'resource_limits': {'memory': int(memory)}, 'sources': ['main.c']}
    return spec


def create(kind, name, root, package_id=None, caps=None, memory=131072,
           category='service', force=False, dry_run=False):
    """写入骨架文件并返回创建路径列表；已存在的目录除非 force 否则拒绝。"""
    validate_name(name)
    if kind not in ('app', 'module'):
        raise ValueError('kind 必须是 app 或 module')
    base = root / ('apps' if kind == 'app' else 'services') / name
    package_id = package_id or 'org.spiritfox.' + name.replace('_', '-')
    caps = list(caps if caps is not None else (['stdio'] if kind == 'app' else []))
    spec = build_spec(kind, package_id, caps, memory, category)
    template = APP_MAIN if kind == 'app' else MODULE_MAIN
    files = {
        base / 'main.c': template.replace('__NAME__', name),
        base / SPEC_NAME: json.dumps(spec, indent=2, ensure_ascii=False) + '\n',
    }
    if base.exists() and not force:
        raise FileExistsError(str(base) + ' 已存在；用 --force 覆盖生成文件')
    created = []
    for path, content in files.items():
        if dry_run:
            created.append(path)
            continue
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding='utf-8')
        created.append(path)
    return created
