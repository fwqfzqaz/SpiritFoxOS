/* WAD 读取层：替换 w_file_stdc.c 的 FILE 后端，改为按偏移的文件 RPC。
 * 引擎只缓存 lump 目录与需要的 lump，WAD 不整包载入内存。 */
#include "port.h"
#include "w_file.h"
#include "z_zone.h"
#include <string.h>

#define SF_WAD_CHUNK 4096u

uint64_t sf_wad_bytes, sf_wad_us, sf_wad_reads;

extern wad_file_class_t stdc_wad_file;

typedef struct {
    wad_file_t wad;
    uint64_t handle;
} sf_wad_file_t;

static wad_file_t *sf_wad_open(char *path)
{
    int64_t handle = sf_doom_file_open(path, SF_OPEN_READ);
    SfFileStat info;
    if (handle < 0) return 0;
    if (sf_doom_file_stat((uint64_t)handle, &info)) {
        sf_doom_file_close((uint64_t)handle);
        return 0;
    }
    sf_wad_file_t *file = Z_Malloc(sizeof(*file), PU_STATIC, 0);
    file->wad.file_class = &stdc_wad_file;
    file->wad.mapped = 0;
    file->wad.length = (unsigned int)info.size;
    file->handle = (uint64_t)handle;
    return &file->wad;
}

static void sf_wad_close(wad_file_t *wad)
{
    sf_wad_file_t *file = (sf_wad_file_t *)wad;
    sf_doom_file_close(file->handle);
    Z_Free(file);
}

static size_t sf_wad_read(wad_file_t *wad, unsigned int offset, void *buffer, size_t bytes)
{
    sf_wad_file_t *file = (sf_wad_file_t *)wad;
    uint8_t *out = buffer;
    size_t done = 0;
    uint64_t started = sf_doom_now_ns();
    while (done < bytes) {
        size_t want = bytes - done;
        if (want > SF_WAD_CHUNK) want = SF_WAD_CHUNK;
        int64_t got = sf_doom_file_pread(file->handle, out + done, want, (uint64_t)offset + done);
        if (got <= 0) break;
        done += (size_t)got;
        if ((size_t)got < want) break;
    }
    sf_wad_bytes += done;
    sf_wad_us += (sf_doom_now_ns() - started) / 1000u;
    sf_wad_reads++;
    return done;
}

wad_file_class_t stdc_wad_file = {
    sf_wad_open,
    sf_wad_close,
    sf_wad_read,
};
