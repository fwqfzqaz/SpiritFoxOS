/* fuzz 目标：SFRWFS1 卷元数据解析（挂载 + fsck）。
 *
 * 输入按 4096 字节块视为整卷内容；设备层在输入范围之外返回 SF_INVALID，
 * 范围内的写入落在输入副本上，因此日志重放与 fsck 修复都能真实执行，
 * 又不会污染宿主文件。挂载成功后再跑一遍 fsck 与根目录 stat。
 */
#include <string.h>
#include "sfrw.h"
#include "fuzz_target.h"

const char *const fuzz_target_name = "sfrwfs";

static const FuzzToken tokens[] = {
    {"SFRWFS1", 7}, {"\x00\x00\x00\x00", 4}, {"\xff\xff\xff\xff", 4},
    {"lost+found", 10}, {"etc", 3}, {"home", 4},
};
const FuzzToken *const fuzz_target_tokens = tokens;
const size_t fuzz_target_token_count = sizeof(tokens) / sizeof(tokens[0]);

#define FUZZ_VOLUME_BYTES (1u << 20)
static uint8_t volume[FUZZ_VOLUME_BYTES];
static size_t volume_bytes;
static Sfrw filesystem;

static int device_read(void *context, uint32_t block, uint8_t *out) {
    (void)context;
    uint64_t offset = (uint64_t)block * SF_RW_BLOCK_BYTES;
    if (offset + SF_RW_BLOCK_BYTES > volume_bytes) return SF_INVALID;
    memcpy(out, volume + offset, SF_RW_BLOCK_BYTES);
    return 0;
}

static int device_write(void *context, uint32_t block, const uint8_t *in) {
    (void)context;
    uint64_t offset = (uint64_t)block * SF_RW_BLOCK_BYTES;
    if (offset + SF_RW_BLOCK_BYTES > volume_bytes) return SF_INVALID;
    memcpy(volume + offset, in, SF_RW_BLOCK_BYTES);
    return 0;
}

static int device_flush(void *context) {
    (void)context;
    return 0;
}

void fuzz_target_run(const uint8_t *data, size_t size) {
    if (size > sizeof(volume)) size = sizeof(volume);
    memcpy(volume, data, size);
    volume_bytes = size / SF_RW_BLOCK_BYTES * SF_RW_BLOCK_BYTES;
    memset(&filesystem, 0, sizeof(filesystem));
    SfrwDev device = {device_read, device_write, device_flush, 0};
    int status = sf_rw_mount(&filesystem, device);
    fuzz_observe((uint32_t)status);
    if (status) return;
    SfckReport report;
    memset(&report, 0, sizeof(report));
    status = sf_rw_fsck(&filesystem, device, &report);
    fuzz_observe(0x40u + (uint32_t)status);
    /* 报告字段也作为反馈信号：不同损坏类别会推进到不同的修复路径。 */
    fuzz_observe(0x80u + (report.fixed_links ? 1u : 0u) + (report.repaired ? 2u : 0u)
                 + (report.bad_entries ? 4u : 0u) + (report.lost_inodes ? 8u : 0u));
    SfrwStat stat;
    (void)sf_rw_stat(&filesystem, SF_RW_ROOT, &stat);
    (void)sf_rw_fsync(&filesystem);
}
