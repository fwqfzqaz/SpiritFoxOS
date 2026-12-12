/* 生成合法 SFRWFS1 卷镜像作为 fuzz 种子。
 *
 * 超级块带 sha256 封条，随机变异过的卷永远过不了挂载校验；只有从真实
 * 格式化结果出发，fuzz 才能推进到 inode/位图/日志/fsck 的解析路径。 */
#include <stdio.h>
#include <string.h>
#include "sfrw.h"

#define VOLUME_BYTES (1024u * 1024u)
static uint8_t volume[VOLUME_BYTES];
static Sfrw filesystem;

static int device_read(void *context, uint32_t block, uint8_t *out) {
    (void)context;
    uint64_t offset = (uint64_t)block * SF_RW_BLOCK_BYTES;
    if (offset + SF_RW_BLOCK_BYTES > VOLUME_BYTES) return SF_INVALID;
    memcpy(out, volume + offset, SF_RW_BLOCK_BYTES);
    return 0;
}

static int device_write(void *context, uint32_t block, const uint8_t *in) {
    (void)context;
    uint64_t offset = (uint64_t)block * SF_RW_BLOCK_BYTES;
    if (offset + SF_RW_BLOCK_BYTES > VOLUME_BYTES) return SF_INVALID;
    memcpy(volume + offset, in, SF_RW_BLOCK_BYTES);
    return 0;
}

static int device_flush(void *context) {
    (void)context;
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    SfrwDev device = {device_read, device_write, device_flush, 0};
    SfrwFormatOptions options = {VOLUME_BYTES / SF_RW_BLOCK_BYTES, 0, 0};
    memset(&filesystem, 0, sizeof(filesystem));
    if (sf_rw_format(&filesystem, device, &options)) return 1;
    FILE *out = fopen(argv[1], "wb");
    if (!out) return 1;
    size_t written = fwrite(volume, 1, sizeof(volume), out);
    fclose(out);
    return written == sizeof(volume) ? 0 : 1;
}
