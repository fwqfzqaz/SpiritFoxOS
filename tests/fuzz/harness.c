/* SpiritFoxOS 覆盖引导 fuzz 驱动（libFuzzer 风格的最小自包含实现）。
 *
 * 被测解析器由 `-fsanitize-coverage=trace-pc-guard` 插桩：每条基本块都会调用
 * 本文件实现的 `__sanitizer_cov_trace_pc_guard`，驱动把命中的 guard 写入
 * `MAP_SHARED` 位图。每次输入在 fork 出的子进程里执行，父进程等待退出状态：
 *   - 正常退出：比较位图，产生新覆盖的输入进入语料队列；
 *   - 被信号杀死：写入崩溃目录并计入失败（CI smoke 门据此返回非零）；
 *   - SIGALRM：视为挂起，单独落盘，不阻塞后续输入。
 * 覆盖反馈与崩溃隔离都不依赖第三方工具链或网络；Windows 上没有 fork，
 * 退化为进程内执行（无崩溃隔离），仅用于本地快速自查。
 *
 * 用法（通常经 tools/fuzz.py 调用）：
 *   fuzz_<target> --seconds 60 --seed 1 --max-bytes 65536 \
 *                 --corpus DIR [--corpus DIR ...] --crash-dir DIR \
 *                 [--save-corpus DIR] [--replay FILE ...] [--verbose]
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <dirent.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#include "fuzz_target.h"

#define GUARD_MAX (1u << 20)              /* 覆盖率位图容量（guard 数远超实际需求） */
#define CORPUS_MAX 4096u                  /* 语料条目上限 */
#define CORPUS_BYTES_MAX (64u * 1024u * 1024u)
#define CRASH_MAX 32u                     /* 单次运行最多落盘的崩溃样本数 */
#define HANG_SECONDS 5u

static uint8_t *g_bitmap;                 /* 每次输入清零的共享位图 */
static uint8_t *g_seen;                   /* 父进程累计覆盖 */
static int g_new_coverage;
static uint32_t g_guards;

/* ---------- 覆盖率回调（-fsanitize-coverage=trace-pc-guard） ---------- */

#ifdef _WIN32
/* COFF 按 $ 后缀合并节。Clang 把 guard 放在 .SCOV$GM，初始化器从
 * 起始符号后 8 字节开始遍历。末尾标记按字节对齐，避免把填充算作 guard。 */
uint64_t __start___sancov_guards __attribute__((section(".SCOV$GA"))) = 0;
uint8_t __stop___sancov_guards __attribute__((section(".SCOV$GZ"), aligned(1))) = 0;
#endif

void __sanitizer_cov_trace_pc_guard_init(uint32_t *start, uint32_t *stop) {
    static uint32_t next = 1;
    if (start == stop || *start) return;
    for (uint32_t *p = start; p < stop; p++) *p = next++;
    g_guards = next - 1;
}

void __sanitizer_cov_trace_pc_guard(uint32_t *guard) {
    uint32_t id = *guard;
    if (!id || !g_bitmap || id >= GUARD_MAX) return;
    g_bitmap[id] = 1;
}

void fuzz_observe(uint32_t tag) {
    if (!g_bitmap) return;
    g_bitmap[GUARD_MAX - 1 - (tag & 0xffu)] = 1;
}

/* ---------- 确定性伪随机：xorshift64*，与平台无关 ---------- */

static uint64_t g_state;

static uint64_t rnd(void) {
    g_state ^= g_state >> 12;
    g_state ^= g_state << 25;
    g_state ^= g_state >> 27;
    return g_state * 2685821657736338717ull;
}

static size_t rnd_below(size_t limit) {
    return limit ? (size_t)(rnd() % limit) : 0;
}

/* ---------- 语料队列 ---------- */

typedef struct { uint8_t *data; size_t size; } Entry;

static Entry g_corpus[CORPUS_MAX];
static size_t g_corpus_count;
static size_t g_corpus_bytes;
static size_t g_corpus_next;

static void corpus_add(const uint8_t *data, size_t size, size_t max_bytes) {
    if (!size || size > max_bytes) return;
    uint8_t *copy = malloc(size);
    if (!copy) return;
    memcpy(copy, data, size);
    if (g_corpus_count < CORPUS_MAX && g_corpus_bytes + size <= CORPUS_BYTES_MAX) {
        g_corpus[g_corpus_count].data = copy;
        g_corpus[g_corpus_count].size = size;
        g_corpus_count++;
        g_corpus_bytes += size;
        return;
    }
    /* 队列已满：按 FIFO 覆盖旧条目，保持覆盖率反馈持续可用。 */
    Entry *slot = &g_corpus[g_corpus_next % g_corpus_count];
    g_corpus_bytes -= slot->size;
    free(slot->data);
    slot->data = copy;
    slot->size = size;
    g_corpus_bytes += size;
    g_corpus_next++;
}

/* ---------- 变异 ---------- */

static size_t token_insert(uint8_t *buf, size_t size, size_t capacity) {
    if (!fuzz_target_token_count) return size;
    const FuzzToken *token = &fuzz_target_tokens[rnd_below(fuzz_target_token_count)];
    if (size + token->size > capacity) return size;
    size_t at = rnd_below(size + 1);
    memmove(buf + at + token->size, buf + at, size - at);
    memcpy(buf + at, token->bytes, token->size);
    return size + token->size;
}

static size_t mutate(uint8_t *buf, size_t size, size_t capacity) {
    static const uint8_t interesting[] = {0x00, 0x01, 0x02, 0x03, 0x1f, 0x20, 0x7f,
                                          0x80, 0x9f, 0xbf, 0xc0, 0xff};
    unsigned rounds = 1 + (unsigned)rnd_below(8);
    for (unsigned round = 0; round < rounds; round++) {
        if (!size) {
            buf[0] = (uint8_t)rnd();
            size = 1;
        }
        switch (rnd_below(9)) {
        case 0: /* 单比特翻转 */
            buf[rnd_below(size)] ^= (uint8_t)(1u << rnd_below(8));
            break;
        case 1: /* 随机字节 */
            buf[rnd_below(size)] = (uint8_t)rnd();
            break;
        case 2: /* 边界值 */
            buf[rnd_below(size)] = interesting[rnd_below(sizeof(interesting))];
            break;
        case 3: { /* 小步加减，常用于长度/偏移字段 */
            size_t at = rnd_below(size);
            buf[at] = (uint8_t)(buf[at] + ((rnd() & 1) ? 1 : -1));
            break;
        }
        case 4: { /* 删除一段 */
            if (size < 2) break;
            size_t at = rnd_below(size);
            size_t len = 1 + rnd_below(size - at);
            memmove(buf + at, buf + at + len, size - at - len);
            size -= len;
            break;
        }
        case 5: { /* 插入随机字节 */
            if (size >= capacity) break;
            size_t at = rnd_below(size + 1);
            size_t len = 1 + rnd_below(capacity - size);
            if (len > 64) len = 64;
            memmove(buf + at + len, buf + at, size - at);
            for (size_t i = 0; i < len; i++) buf[at + i] = (uint8_t)rnd();
            size += len;
            break;
        }
        case 6: { /* 复制一段（自重叠） */
            if (size >= capacity) break;
            size_t at = rnd_below(size);
            size_t len = 1 + rnd_below(size - at);
            if (len > capacity - size) len = capacity - size;
            memmove(buf + size, buf + at, len);
            size += len;
            break;
        }
        case 7: /* 插入字典 token */
            size = token_insert(buf, size, capacity);
            break;
        default: { /* 与另一条语料交叉：用尾部片段覆盖中段 */
            if (g_corpus_count < 2) break;
            const Entry *other = &g_corpus[rnd_below(g_corpus_count)];
            size_t take = rnd_below(other->size);
            size_t at = rnd_below(size);
            if (take > size - at) take = size - at;
            if (take > capacity - at) take = capacity - at;
            if (take) memcpy(buf + at, other->data + (other->size - take), take);
            break;
        }
        }
    }
    return size;
}

/* ---------- 执行与反馈 ---------- */

static uint32_t hash_bytes(const uint8_t *data, size_t size) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < size; i++) {
        h ^= data[i];
        h *= 16777619u;
    }
    return h;
}

static void save_sample(const char *dir, const char *kind, const uint8_t *data, size_t size, unsigned index) {
    if (!dir) return;
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s-%08x-%u.bin", dir, kind, hash_bytes(data, size), index);
    FILE *file = fopen(path, "wb");
    if (!file) return;
    fwrite(data, 1, size, file);
    fclose(file);
    (void)printf("FUZZ SAMPLE %s %s\n", kind, path);
    fflush(stdout);
}

static int bitmap_refresh(void) {
    int fresh = 0;
    for (uint32_t i = 0; i < GUARD_MAX; i++) {
        if (g_bitmap[i] && !g_seen[i]) {
            g_seen[i] = 1;
            fresh = 1;
        }
    }
    return fresh;
}

/* 返回 0 正常，1 崩溃，2 挂起。 */
static int run_once(const uint8_t *data, size_t size, const char *crash_dir, unsigned *crashes, unsigned *hangs) {
    memset(g_bitmap, 0, GUARD_MAX);
#ifdef _WIN32
    /* 无 fork：进程内执行，崩溃即终止本次运行。 */
    (void)crash_dir;
    (void)crashes;
    (void)hangs;
    fuzz_target_run(data, size);
    g_new_coverage = bitmap_refresh();
    return 0;
#else
    pid_t pid = fork();
    if (pid < 0) {
        (void)fprintf(stderr, "FUZZ fork failed\n");
        exit(2);
    }
    if (pid == 0) {
        alarm(HANG_SECONDS);
        fuzz_target_run(data, size);
        _exit(0);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        (void)fprintf(stderr, "FUZZ waitpid failed\n");
        exit(2);
    }
    g_new_coverage = bitmap_refresh();
    if (WIFSIGNALED(status)) {
        int signal_number = WTERMSIG(status);
        if (signal_number == SIGALRM) {
            if ((*hangs)++ < CRASH_MAX) save_sample(crash_dir, "hang", data, size, *hangs);
            return 2;
        }
        if ((*crashes)++ < CRASH_MAX) save_sample(crash_dir, "crash", data, size, *crashes);
        return 1;
    }
    return 0;
#endif
}

/* ---------- 语料加载 ---------- */

#ifndef _WIN32
static void load_corpus_file(const char *path, size_t max_bytes) {
    FILE *file = fopen(path, "rb");
    if (!file) return;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return;
    }
    long bytes = ftell(file);
    if (bytes <= 0 || (size_t)bytes > max_bytes) {
        fclose(file);
        return;
    }
    rewind(file);
    uint8_t *buffer = malloc((size_t)bytes);
    if (!buffer) {
        fclose(file);
        return;
    }
    size_t got = fread(buffer, 1, (size_t)bytes, file);
    fclose(file);
    if (got) corpus_add(buffer, got, max_bytes);
    free(buffer);
}
#endif

static void load_corpus_dir(const char *dir, size_t max_bytes) {
    /* 目录遍历不依赖 shell：POSIX 用 dirent，Windows 只接受显式文件列表。 */
#ifndef _WIN32
    DIR *handle = opendir(dir);
    if (!handle) return;
    struct dirent *item;
    char path[1024];
    while ((item = readdir(handle))) {
        if (item->d_name[0] == '.') continue;
        snprintf(path, sizeof(path), "%s/%s", dir, item->d_name);
        load_corpus_file(path, max_bytes);
    }
    closedir(handle);
#else
    (void)dir;
    (void)max_bytes;
#endif
}

/* ---------- 主循环 ---------- */

int main(int argc, char **argv) {
    double seconds = 0;
    uint64_t seed = 1;
    size_t max_bytes = 1u << 20;
    const char *crash_dir = NULL;
    const char *save_corpus = NULL;
    const char *replay[256];
    int replay_count = 0, verbose = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atof(argv[++i]);
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc) seed = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--max-bytes") && i + 1 < argc) max_bytes = (size_t)strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--corpus") && i + 1 < argc) load_corpus_dir(argv[++i], max_bytes);
        else if (!strcmp(argv[i], "--crash-dir") && i + 1 < argc) crash_dir = argv[++i];
        else if (!strcmp(argv[i], "--save-corpus") && i + 1 < argc) save_corpus = argv[++i];
        else if (!strcmp(argv[i], "--replay") && i + 1 < argc && replay_count < 256) replay[replay_count++] = argv[++i];
        else if (!strcmp(argv[i], "--verbose")) verbose = 1;
        else {
            (void)fprintf(stderr, "usage: %s --seconds N --seed N --max-bytes N --corpus DIR "
                                  "--crash-dir DIR [--save-corpus DIR] [--replay FILE] [--verbose]\n", argv[0]);
            return 2;
        }
    }
    g_state = seed ? seed : 1;
#ifdef _WIN32
    g_bitmap = calloc(GUARD_MAX, 1);
    g_seen = calloc(GUARD_MAX, 1);
#else
    g_bitmap = mmap(NULL, GUARD_MAX, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (g_bitmap == MAP_FAILED) {
        (void)fprintf(stderr, "FUZZ bitmap mmap failed\n");
        return 2;
    }
    g_seen = calloc(GUARD_MAX, 1);
#endif
    if (!g_bitmap || !g_seen) {
        (void)fprintf(stderr, "FUZZ bitmap allocation failed\n");
        return 2;
    }

    /* 先回放显式给出的语料（回归模式），再按种子语料建立基线覆盖。 */
    unsigned crashes = 0, hangs = 0;
    for (int i = 0; i < replay_count; i++) {
        FILE *file = fopen(replay[i], "rb");
        if (!file) {
            (void)fprintf(stderr, "FUZZ replay open failed: %s\n", replay[i]);
            return 2;
        }
        fseek(file, 0, SEEK_END);
        long bytes = ftell(file);
        rewind(file);
        if (bytes <= 0) {
            fclose(file);
            continue;
        }
        uint8_t *buffer = malloc((size_t)bytes);
        size_t got = buffer ? fread(buffer, 1, (size_t)bytes, file) : 0;
        fclose(file);
        if (!buffer) return 2;
        int outcome = run_once(buffer, got, crash_dir, &crashes, &hangs);
        if (outcome == 1) (void)printf("FUZZ REPLAY CRASH %s\n", replay[i]);
        if (verbose) (void)printf("FUZZ replay %s -> %d\n", replay[i], outcome);
        free(buffer);
    }

    unsigned baseline_corpus = (unsigned)g_corpus_count;
    for (size_t i = 0; i < baseline_corpus; i++) {
        int outcome = run_once(g_corpus[i].data, g_corpus[i].size, crash_dir, &crashes, &hangs);
        if (outcome == 1) save_sample(crash_dir, "seed-crash", g_corpus[i].data, g_corpus[i].size, crashes);
    }

    uint8_t *work = malloc(max_bytes);
    if (!work) {
        (void)fprintf(stderr, "FUZZ input buffer allocation failed\n");
        return 2;
    }
    unsigned runs = 0;
    unsigned saved = 0;
    time_t deadline = time(NULL) + (time_t)(seconds + 0.5);
    while (g_corpus_count && time(NULL) < deadline) {
        const Entry *base = &g_corpus[rnd_below(g_corpus_count)];
        memcpy(work, base->data, base->size);
        size_t size = mutate(work, base->size, max_bytes);
        int outcome = run_once(work, size, crash_dir, &crashes, &hangs);
        runs++;
        if (outcome == 0 && g_new_coverage) {
            corpus_add(work, size, max_bytes);
            if (save_corpus) {
                save_sample(save_corpus, "corpus", work, size, ++saved);
            }
        }
    }
    free(work);
    (void)printf("FUZZ %s runs=%u corpus=%u guards=%u crashes=%u hangs=%u\n",
                 fuzz_target_name, runs, (unsigned)g_corpus_count, g_guards, crashes, hangs);
    fflush(stdout);
    return crashes ? 1 : 0;
}
