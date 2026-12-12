/* fuzz 目标：SFK/SFMOD 包容器与清单（CBOR）解析。
 *
 * 覆盖 sf_package_parse 的容器布局、段表、区间不重叠、清单整体校验、
 * app_abi/resource_limits，以及验签之后才能到达的原生导入/导出/重定位
 * 元数据校验。签名验证本身依赖密钥，不在 fuzz 范围内。
 * 输入以 SFB1 开头时同时视为 bundle 索引。
 */
#include <string.h>
#include "package.h"
#include "fuzz_target.h"

const char *const fuzz_target_name = "package";

static const FuzzToken tokens[] = {
    {"SFMOD1\0\0", 8}, {"SFK1\r\n\032\n", 8}, {"SFB1", 4},
    {"\xa1", 1}, {"\xa5", 1}, {"\xa3", 1}, {"\xa4", 1}, {"\xbf", 1}, {"\x9f", 1},
    {"module_id", 9}, {"app_id", 6}, {"version", 7}, {"runtime_id", 10},
    {"requested_caps", 14}, {"resource_limits", 15}, {"memory", 6},
    {"app_abi", 7}, {"native_profile", 14}, {"relative-v1", 11}, {"static-v1", 9},
    {"native_role", 11}, {"library", 7}, {"native_imports", 14}, {"native_exports", 14},
    {"slot_rva", 8}, {"rva", 3}, {"section", 7}, {"offset", 6}, {"bytes", 5},
    {"relative_relocations", 20}, {"import_relocations", 18},
    {"native_library", 14}, {"abi", 3}, {"libsf-posix-1", 13},
};
const FuzzToken *const fuzz_target_tokens = tokens;
const size_t fuzz_target_token_count = sizeof(tokens) / sizeof(tokens[0]);

void fuzz_target_run(const uint8_t *data, size_t size) {
    SfPackage package;
    int status = sf_package_parse(&package, data, size);
    fuzz_observe((uint32_t)status);
    if (!status) {
        fuzz_observe(0x40u + (uint32_t)sf_manifest_native_profile(&package));
        (void)sf_native_relocations_validate(&package);
        fuzz_observe(0x80u + (uint32_t)sf_manifest_capability(&package, "net.udp"));
    }
    if (size >= 4 && !memcmp(data, "SFB1", 4)) {
        const uint8_t *payload = 0;
        uint64_t length = 0;
        fuzz_observe(0x100u + (uint32_t)sf_bundle_find(data, size, "hello", &payload, &length));
        (void)sf_bundle_find(data, size, "sf-init", &payload, &length);
    }
}
