/* Cold, in-memory host measurement. No guest, WAD, wall clock or disk I/O. */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fat32.h"
#include "virtio.h"
#include "fs_read_cache.h"

enum {
    SECTOR = 512, CHUNK = 4096, IMAGE_BYTES = 40 * 1024 * 1024,
    SECTORS = IMAGE_BYTES / SECTOR, FILE_BYTES = 3 * 1024 * 1024 + 137,
    RANDOM_OPS = 830
};
#define SAMPLE_PATH "/sample.bin"
_Static_assert(SF_BLOCK_RUN_BYTES == CHUNK, "fixture assumes 4 KiB block runs");
static uint8_t image[IMAGE_BYTES], source[FILE_BYTES];

static void require(int ok, const char *what, int line) {
    if (!ok) { fprintf(stderr, "FAIL line %d: %s\n", line, what); exit(1); }
}
#define CHECK(x) require(!!(x), #x, __LINE__)

static uint32_t next_u32(uint32_t *x) {
    *x ^= *x << 13; *x ^= *x >> 17; *x ^= *x << 5; return *x;
}

/* Setup only: format a RAM-backed disk with the production formatter and
 * write the oracle through the production filesystem. No host file input. */
static int raw_read(void *ctx, uint64_t lba, uint8_t out[512]) {
    (void)ctx;
    if (lba >= SECTORS) return SF_INVALID;
    memcpy(out, image + (size_t)lba * SECTOR, SECTOR);
    return 0;
}
static int raw_write(void *ctx, uint64_t lba, const uint8_t in[512]) {
    (void)ctx;
    if (lba >= SECTORS) return SF_INVALID;
    memcpy(image + (size_t)lba * SECTOR, in, SECTOR);
    return 0;
}
static void make_image(void) {
    SfFsVolume v;
    SfFsPool pool;
    uint8_t pool_mem[1024];
    uint32_t seed = UINT32_C(0x243f6a88);
    SfFsDev dev = {.read=raw_read, .write=raw_write, .sectors=SECTORS,
                   .logical_bytes=SECTOR};
    for (size_t i=0; i<FILE_BYTES; ++i) source[i] = (uint8_t)(next_u32(&seed) >> 24);
    sf_fs_pool_init(&pool, pool_mem, sizeof pool_mem);
    CHECK(sf_fs_format(&v, "fat32", &dev, &pool) == 0);
    CHECK(v.ops == &sf_fat32_ops && v.writable);
    CHECK(sf_fs_create(&v, SAMPLE_PATH, 0) == 0);
    CHECK(sf_fs_write(&v, SAMPLE_PATH, 0, source, sizeof source) == (long)sizeof source);
    CHECK(sf_fs_unmount(&v) == 0);
}

typedef struct {
    uint64_t logical;       /* calls into the sector-read callback from real FAT32 */
    uint64_t runs, sectors; /* calls and sectors requested from the underlying RAM disk */
    uint64_t last_base, legacy_runs; /* independent single-window miss-count oracle */
} Counts;
typedef struct {
    SfFsVolume vol;
    SfFsPool pool;
    uint8_t pool_mem[1024];
    SfReadCache cache;
    Counts io;
} Reader;
static Reader single, multi;

static int backing_run(void *context, uint64_t base, unsigned sectors, uint8_t *data) {
    Reader *r = context;
    if (!sectors || sectors > CHUNK / SECTOR || base % (CHUNK / SECTOR) ||
        base >= SECTORS || sectors > SECTORS - base) return SF_INVALID;
    ++r->io.runs; r->io.sectors += sectors;
    memcpy(data, image + (size_t)base * SECTOR, (size_t)sectors * SECTOR);
    return 0;
}
static int cached_sector(void *context, uint64_t lba, uint8_t data[512]) {
    Reader *r = context;
    uint64_t base = lba - lba % (CHUNK / SECTOR);
    ++r->io.logical;
    if (r->io.last_base != base) { r->io.last_base = base; ++r->io.legacy_runs; }
    return sf_rc_read(&r->cache, SECTORS, lba, data);
}
static void start_reader(Reader *r, int use_multi) {
    SfFsDev dev = {.read=cached_sector, .context=r, .sectors=SECTORS,
                   .logical_bytes=SECTOR};  /* no write callback at measurement time */
    SfFsMountOptions ro = {.writable=0, .flags=SF_FS_MNT_READ_ONLY};
    SfFsStat st;
    unsigned format = 0;
    memset(r, 0, sizeof *r);
    sf_rc_init(&r->cache, r, backing_run);
    sf_fs_pool_init(&r->pool, r->pool_mem, sizeof r->pool_mem);
    CHECK(sf_fs_mount(&r->vol, 0, &dev, &ro, &r->pool, &format) == 0);
    CHECK(r->vol.mounted && !r->vol.writable && r->vol.ops == &sf_fat32_ops);
    CHECK(format == SF_FS_FORMAT_FAT32 && sf_fs_stat(&r->vol, SAMPLE_PATH, &st) == 0);
    CHECK(st.bytes == FILE_BYTES && st.kind == SF_FS_KIND_FILE);
    /* Probe/mount/stat use legacy mode in both cases. Equal cold start. */
    sf_rc_set_readonly(&r->cache, use_multi);
    memset(&r->io, 0, sizeof r->io);
    r->io.last_base = UINT64_MAX;
}

typedef struct { uint64_t ops, bytes; } Work;
static void same_read(uint32_t offset, unsigned requested, Work *work) {
    uint8_t a[CHUNK], b[CHUNK];
    CHECK(offset < FILE_BYTES && requested && requested <= CHUNK);
    size_t n = requested < FILE_BYTES - offset ? requested : FILE_BYTES - offset;
    memset(a, 0xa5, sizeof a); memset(b, 0x5a, sizeof b);
    long na = sf_fs_read(&single.vol, SAMPLE_PATH, offset, a, requested);
    long nb = sf_fs_read(&multi.vol, SAMPLE_PATH, offset, b, requested);
    if (na != (long)n || nb != (long)n || memcmp(a,b,n) || memcmp(a,source+offset,n)) {
        fprintf(stderr, "read mismatch: offset=%" PRIu32 " request=%u expected=%zu got=%ld/%ld\n",
                offset, requested, n, na, nb);
        exit(1);
    }
    ++work->ops; work->bytes += n;
}

static void run_trace(int random) {
    static const unsigned sizes[] = {256,1024,4096,3840};
    static const uint32_t hot[] = {0x2000u,0xb4000u,0x1aa000u,0x29e000u};
    uint32_t seed = UINT32_C(0x9e3779b9);
    Work work = {0,0};
    start_reader(&single,0); start_reader(&multi,1);
    if (!random) {
        /* Includes an intentionally short EOF transfer in the last call. */
        for (uint32_t at=0; at<FILE_BYTES; at+=CHUNK) same_read(at,CHUNK,&work);
        CHECK(work.bytes == FILE_BYTES);
    } else {
        /* 1/3 whole-file random; 2/3 revisit four separated 8 KiB regions. */
        for (unsigned i=0; i<RANDOM_OPS; ++i) {
            unsigned n = sizes[i%4];
            uint32_t a = next_u32(&seed), b = next_u32(&seed);
            uint32_t at = i%3 ? hot[a%4] + b%8192 : a%(FILE_BYTES-n+1);
            same_read(at,n,&work);
        }
    }
    CHECK(single.io.logical == multi.io.logical && single.io.logical > 0);
    CHECK(single.io.runs == single.io.legacy_runs && single.io.runs && multi.io.runs);
    CHECK(multi.io.runs < single.io.runs);
    printf("%s: file_reads=%" PRIu64 " verified_bytes=%" PRIu64
           " logical_sectors=%" PRIu64 " single_runs=%" PRIu64 " multi_runs=%" PRIu64
           " single_backing_sectors=%" PRIu64 " multi_backing_sectors=%" PRIu64
           " run_reduction_pct=%.2f\n", random?"mixed-seek":"full-sweep", work.ops,
           work.bytes,single.io.logical,single.io.runs,multi.io.runs,single.io.sectors,
           multi.io.sectors,100.0*(1.0-(double)multi.io.runs/(double)single.io.runs));
    CHECK(sf_fs_unmount(&single.vol) == 0 && sf_fs_unmount(&multi.vol) == 0);
}
int main(void) {
    make_image();
    run_trace(0); run_trace(1);
    return 0;
}
