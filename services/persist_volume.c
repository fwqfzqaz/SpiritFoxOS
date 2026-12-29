/* sf-persist 的卷定位：GPT 上找 Linux 数据分区，legacy 使用固定偏移。 */
#include "persist_volume.h"
#include "gpt.h"

int sf_persist_volume_bounds(const SfFsDev *disk, uint64_t legacy_base,
                             uint64_t legacy_sectors, uint64_t *base,
                             uint64_t *sectors) {
    if (!sf_fs_dev_ok(disk) || !base || !sectors) return SF_INVALID;
    SfGpt gpt;
    int r = sf_gpt_parse(disk, &gpt);
    if (r == SF_NOT_FOUND) {
        if (!legacy_sectors || legacy_base > disk->sectors ||
            legacy_sectors > disk->sectors - legacy_base) return SF_INVALID;
        *base = legacy_base;
        *sectors = legacy_sectors;
        return 0;
    }
    if (r) return r;
    uint8_t type[16];
    r = sf_gpt_guid(SF_GPT_GUID_LINUX_DATA, type);
    if (r) return r;
    unsigned index = 0;
    r = sf_gpt_find(&gpt, type, 0, &index);
    if (r) return r;
    const SfPartition *part = sf_gpt_at(&gpt, index);
    if (!part) return SF_BAD_FORMAT;
    *base = part->base;
    *sectors = part->length;
    return 0;
}

int sf_persist_volume_read_view(SfFsDev *out, const SfFsDev *disk,
                               uint64_t legacy_base, uint64_t legacy_sectors) {
    if (!out || out == disk) return SF_INVALID;
    *out = (SfFsDev){0};
    uint64_t base, sectors;
    int r = sf_persist_volume_bounds(disk, legacy_base, legacy_sectors, &base, &sectors);
    if (r) return r;
    SfFsDev view;
    r = sf_fs_dev_partition(&view, disk, base, sectors);
    if (r) return r;
    view.write = 0;
    view.flush = 0;
    *out = view;
    return 0;
}
