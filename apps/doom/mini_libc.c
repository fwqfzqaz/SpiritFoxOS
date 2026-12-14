/* mini-libc：DOOM 需要的字符串、格式化、内存与数学函数。
 * 不链接任何系统 libc，也不新增运行时导出；printf 走 SYS_LOG，
 * malloc 走 SYS_MMAP，文件访问走 file_layer.c 的文件 RPC。 */
#include "port.h"
#include <stdarg.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>
#include <math.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/time.h>

int errno;

/* ---------------------------------------------------------------- 日志 */

#define SF_LOG_CHUNK 400u

static void log_text(const char *text, size_t bytes)
{
    while (bytes) {
        size_t take = bytes > SF_LOG_CHUNK ? SF_LOG_CHUNK : bytes;
        sf_sys(SYS_LOG, (uint64_t)text, take, 0);
        text += take;
        bytes -= take;
    }
}

/* ------------------------------------------------------------ 格式化 */

typedef struct {
    char *buffer;
    size_t size;
    size_t written;
} Out;

static void out_emit(Out *out, char c)
{
    if (out->buffer && out->size > 1 && out->written < out->size - 1) out->buffer[out->written] = c;
    out->written++;
}

static void out_spaces(Out *out, unsigned count)
{
    while (count--) out_emit(out, ' ');
}

static unsigned decimal_digits(uint64_t value, char *digits)
{
    char reverse[24];
    unsigned n = 0;
    do { reverse[n++] = (char)('0' + (value % 10u)); value /= 10u; } while (value);
    for (unsigned i = 0; i < n; i++) digits[i] = reverse[n - 1 - i];
    return n;
}

static unsigned hex_digits(uint64_t value, char *digits, int upper)
{
    static const char lower[17] = "0123456789abcdef";
    static const char caps[17] = "0123456789ABCDEF";
    const char *table = upper ? caps : lower;
    char reverse[16];
    unsigned n = 0;
    do { reverse[n++] = table[value & 15u]; value >>= 4; } while (value);
    for (unsigned i = 0; i < n; i++) digits[i] = reverse[n - 1 - i];
    return n;
}

static unsigned octal_digits(uint64_t value, char *digits)
{
    char reverse[24];
    unsigned n = 0;
    do { reverse[n++] = (char)('0' + (value & 7u)); value >>= 3; } while (value);
    for (unsigned i = 0; i < n; i++) digits[i] = reverse[n - 1 - i];
    return n;
}

#define F_LEFT 1u
#define F_ZERO 2u
#define F_PLUS 4u
#define F_SPACE 8u

static void emit_integer(Out *out, uint64_t value, int base, int upper, int negative,
                         unsigned flags, unsigned width, int precision, const char *prefix)
{
    char digits[24];
    unsigned n = base == 8 ? octal_digits(value, digits)
               : base == 16 ? hex_digits(value, digits, upper)
                            : decimal_digits(value, digits);
    if (precision == 0 && value == 0) n = 0;
    unsigned zeros = precision > 0 && (unsigned)precision > n ? (unsigned)precision - n : 0;
    const char *sign = negative ? "-" : (flags & F_PLUS) ? "+" : (flags & F_SPACE) ? " " : "";
    unsigned sign_len = sign[0] ? 1u : 0u;
    unsigned prefix_len = prefix ? 2u : 0u;
    unsigned total = sign_len + prefix_len + zeros + n;
    unsigned pad = width > total ? width - total : 0;
    if (pad && (flags & F_LEFT)) {
        if (sign_len) out_emit(out, sign[0]);
        if (prefix_len) { out_emit(out, prefix[0]); out_emit(out, prefix[1]); }
        while (zeros--) out_emit(out, '0');
        for (unsigned i = 0; i < n; i++) out_emit(out, digits[i]);
        out_spaces(out, pad);
        return;
    }
    if (pad && (flags & F_ZERO) && precision <= 0) {
        zeros = pad;
        pad = 0;
    }
    out_spaces(out, pad);
    if (sign_len) out_emit(out, sign[0]);
    if (prefix_len) { out_emit(out, prefix[0]); out_emit(out, prefix[1]); }
    while (zeros--) out_emit(out, '0');
    for (unsigned i = 0; i < n; i++) out_emit(out, digits[i]);
}

static void emit_double(Out *out, double value, unsigned flags, unsigned width, int precision)
{
    if (precision < 0) precision = 6;
    if (precision > 9) precision = 9;
    int negative = 0;
    if (value < 0) { negative = 1; value = -value; }
    double scale = 1.0;
    for (int i = 0; i < precision; i++) scale *= 10.0;
    double scaled = value * scale + 0.5;
    uint64_t whole = (uint64_t)scaled;
    char digits[48];
    unsigned n = decimal_digits(whole, digits);
    /* 小数位数不足时左侧补零。 */
    while ((int)n <= precision) {
        for (unsigned i = n; i > 0; i--) digits[i] = digits[i - 1];
        digits[0] = '0';
        n++;
    }
    unsigned integer_len = n - (unsigned)precision;
    unsigned total = n + 1u + (negative ? 1u : 0u) + (precision ? 1u : 0u);
    unsigned pad = width > total ? width - total : 0;
    if (pad && !(flags & F_LEFT)) {
        if (flags & F_ZERO) {
            if (negative) out_emit(out, '-');
            out_spaces(out, pad);
        } else {
            out_spaces(out, pad);
            if (negative) out_emit(out, '-');
        }
        negative = 0;
    }
    if (negative) out_emit(out, '-');
    for (unsigned i = 0; i < integer_len; i++) out_emit(out, digits[i]);
    if (precision) {
        out_emit(out, '.');
        for (unsigned i = integer_len; i < n; i++) out_emit(out, digits[i]);
    }
    if (pad && (flags & F_LEFT)) out_spaces(out, pad);
}

static int doom_vsnprintf(char *buffer, size_t size, const char *format, va_list args)
{
    Out out = {buffer, size, 0};
    while (*format) {
        if (*format != '%') { out_emit(&out, *format++); continue; }
        format++;
        unsigned flags = 0;
        for (;; format++) {
            if (*format == '-') flags |= F_LEFT;
            else if (*format == '0') flags |= F_ZERO;
            else if (*format == '+') flags |= F_PLUS;
            else if (*format == ' ') flags |= F_SPACE;
            else break;
        }
        unsigned width = 0;
        while (*format >= '0' && *format <= '9') { width = width * 10u + (unsigned)(*format - '0'); format++; }
        int precision = -1;
        if (*format == '.') {
            format++;
            precision = 0;
            while (*format >= '0' && *format <= '9') { precision = precision * 10 + (int)(*format - '0'); format++; }
        }
        int length = 0;
        if (*format == 'h') { length = 1; format++; if (*format == 'h') { length = 2; format++; } }
        else if (*format == 'l') { length = 3; format++; if (*format == 'l') { length = 4; format++; } }
        else if (*format == 'z' || *format == 't' || *format == 'j') { length = 5; format++; }
        char conversion = *format;
        if (!conversion) { out_emit(&out, '%'); break; }
        format++;
        switch (conversion) {
        case 'd': case 'i': {
            long long value;
            if (length == 4) value = va_arg(args, long long);
            else if (length == 3) value = va_arg(args, long);
            else if (length == 2) value = (signed char)va_arg(args, int);
            else if (length == 1) value = (short)va_arg(args, int);
            else value = va_arg(args, int);
            uint64_t magnitude = value < 0 ? (uint64_t)(-(value + 1)) + 1u : (uint64_t)value;
            emit_integer(&out, magnitude, 10, 0, value < 0, flags, width, precision, 0);
            break;
        }
        case 'u': case 'o': case 'x': case 'X': {
            unsigned long long value;
            if (length == 4) value = va_arg(args, unsigned long long);
            else if (length == 3) value = va_arg(args, unsigned long);
            else if (length == 5) value = va_arg(args, size_t);
            else if (length == 2) value = (unsigned char)va_arg(args, unsigned int);
            else if (length == 1) value = (unsigned short)va_arg(args, unsigned int);
            else value = va_arg(args, unsigned int);
            int base = conversion == 'o' ? 8 : conversion == 'u' ? 10 : 16;
            emit_integer(&out, value, base, conversion == 'X', 0, flags & ~(F_PLUS | F_SPACE),
                         width, precision, 0);
            break;
        }
        case 'p': {
            void *pointer = va_arg(args, void *);
            emit_integer(&out, (uint64_t)(uintptr_t)pointer, 16, 0, 0, flags, width, -1, "0x");
            break;
        }
        case 'c': {
            char c = (char)va_arg(args, int);
            if (width > 1 && !(flags & F_LEFT)) out_spaces(&out, width - 1);
            out_emit(&out, c);
            if (width > 1 && (flags & F_LEFT)) out_spaces(&out, width - 1);
            break;
        }
        case 's': {
            const char *text = va_arg(args, const char *);
            if (!text) text = "(null)";
            unsigned n = 0;
            while (text[n] && (precision < 0 || (int)n < precision)) n++;
            if (width > n && !(flags & F_LEFT)) out_spaces(&out, width - n);
            for (unsigned i = 0; i < n; i++) out_emit(&out, text[i]);
            if (width > n && (flags & F_LEFT)) out_spaces(&out, width - n);
            break;
        }
        case 'f': case 'F': case 'g': case 'G': {
            double value = va_arg(args, double);
            emit_double(&out, value, flags, width, precision);
            break;
        }
        case '%':
            out_emit(&out, '%');
            break;
        default:
            out_emit(&out, '%');
            out_emit(&out, conversion);
            break;
        }
    }
    if (out.size) out.buffer[out.written < out.size ? out.written : out.size - 1] = 0;
    return (int)out.written;
}

int vsnprintf(char *buffer, size_t size, const char *format, va_list args)
{
    return doom_vsnprintf(buffer, size, format, args);
}

int snprintf(char *buffer, size_t size, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int result = doom_vsnprintf(buffer, size, format, args);
    va_end(args);
    return result;
}

int sprintf(char *buffer, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int result = doom_vsnprintf(buffer, (size_t)-1, format, args);
    va_end(args);
    return result;
}

int vprintf(const char *format, va_list args)
{
    char text[1024];
    int result = doom_vsnprintf(text, sizeof(text), format, args);
    log_text(text, strlen(text));
    return result;
}

int printf(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int result = vprintf(format, args);
    va_end(args);
    return result;
}

/* ------------------------------------------------------------ 标准流 */

struct SfDoomFile {
    uint64_t handle;
    uint64_t size;
    uint64_t offset;
    uint8_t writing;
    uint8_t eof;
    uint8_t error;
    uint8_t used;
};

static struct SfDoomFile std_files[3];
static struct SfDoomFile file_pool[8];

FILE *stdin = &std_files[0];
FILE *stdout = &std_files[1];
FILE *stderr = &std_files[2];

int vfprintf(FILE *stream, const char *format, va_list args)
{
    char text[1024];
    int result = doom_vsnprintf(text, sizeof(text), format, args);
    if (stream == stderr) log_text("DOOM: ", 6);
    log_text(text, strlen(text));
    return result;
}

int fprintf(FILE *stream, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int result = vfprintf(stream, format, args);
    va_end(args);
    return result;
}

int puts(const char *text)
{
    log_text(text, strlen(text));
    log_text("\n", 1);
    return 0;
}

int putchar(int c)
{
    char byte = (char)c;
    log_text(&byte, 1);
    return c;
}

int fputc(int c, FILE *stream)
{
    (void)stream;
    return putchar(c);
}

int fputs(const char *text, FILE *stream)
{
    (void)stream;
    log_text(text, strlen(text));
    return 0;
}

static FILE *allocate_file(void)
{
    for (unsigned i = 0; i < sizeof(file_pool) / sizeof(file_pool[0]); i++)
        if (!file_pool[i].used) {
            file_pool[i].used = 1;
            return &file_pool[i];
        }
    return 0;
}

FILE *fopen(const char *path, const char *mode)
{
    int writing = 0;
    for (const char *m = mode; *m; m++) if (*m == 'w' || *m == 'a' || *m == '+') writing = 1;
    int64_t handle = sf_doom_file_open(path, writing ? (SF_OPEN_WRITE | SF_OPEN_READ) : SF_OPEN_READ);
    if (handle < 0) { errno = ENOENT; return 0; }
    SfFileStat info;
    if (sf_doom_file_stat((uint64_t)handle, &info)) {
        sf_doom_file_close((uint64_t)handle);
        return 0;
    }
    FILE *file = allocate_file();
    if (!file) {
        sf_doom_file_close((uint64_t)handle);
        return 0;
    }
    file->handle = (uint64_t)handle;
    file->size = info.size;
    file->offset = 0;
    file->writing = (uint8_t)writing;
    file->eof = 0;
    file->error = 0;
    return file;
}

int fclose(FILE *stream)
{
    if (!stream || stream->used == 0) return EOF;
    sf_doom_file_close(stream->handle);
    stream->used = 0;
    return 0;
}

size_t fread(void *buffer, size_t size, size_t count, FILE *stream)
{
    if (!stream || !stream->used || stream->writing || !size || !count) return 0;
    size_t total = size * count;
    uint8_t *out = buffer;
    size_t done = 0;
    while (done < total) {
        size_t want = total - done;
        if (want > 4096) want = 4096;
        int64_t got = sf_doom_file_pread(stream->handle, out + done, want, stream->offset);
        if (got <= 0) { stream->eof = 1; if (got < 0) stream->error = 1; break; }
        done += (size_t)got;
        stream->offset += (uint64_t)got;
        if ((size_t)got < want) { stream->eof = 1; break; }
    }
    return done / size;
}

size_t fwrite(const void *buffer, size_t size, size_t count, FILE *stream)
{
    (void)buffer; (void)size; (void)count;
    if (stream) stream->error = 1;
    return 0;
}

int fseek(FILE *stream, long offset, int origin)
{
    if (!stream || !stream->used) return -1;
    long base = origin == SEEK_SET ? 0 : origin == SEEK_CUR ? (long)stream->offset : (long)stream->size;
    long target = base + offset;
    if (target < 0) target = 0;
    stream->offset = (uint64_t)target;
    stream->eof = 0;
    return 0;
}

long ftell(FILE *stream)
{
    return stream ? (long)stream->offset : -1;
}

int feof(FILE *stream)
{
    return stream ? stream->eof : 1;
}

int ferror(FILE *stream)
{
    return stream ? stream->error : 1;
}

int fflush(FILE *stream)
{
    (void)stream;
    return 0;
}

int remove(const char *path)
{
    (void)path;
    return -1;
}

int rename(const char *from, const char *to)
{
    (void)from; (void)to;
    return -1;
}

int sscanf(const char *text, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int assigned = 0;
    const char *cursor = text;
    while (*format) {
        if (isspace((unsigned char)*format)) {
            while (isspace((unsigned char)*cursor)) cursor++;
            format++;
            continue;
        }
        if (*format != '%') {
            if (*cursor != *format) break;
            cursor++;
            format++;
            continue;
        }
        format++;
        unsigned width = 0;
        while (isdigit((unsigned char)*format)) { width = width * 10u + (unsigned)(*format - '0'); format++; }
        int length = 0;
        if (*format == 'l') { length = 1; format++; if (*format == 'l') { length = 2; format++; } }
        else if (*format == 'h') { length = 2; format++; if (*format == 'h') { length = 3; format++; } }
        char conversion = *format;
        if (!conversion) break;
        format++;
        if (conversion == '%') {
            if (*cursor != '%') break;
            cursor++;
            continue;
        }
        while (isspace((unsigned char)*cursor)) cursor++;
        if (conversion == 'd' || conversion == 'i' || conversion == 'u'
            || conversion == 'x' || conversion == 'X' || conversion == 'o') {
            int base = conversion == 'x' || conversion == 'X' ? 16
                     : conversion == 'o' ? 8
                     : conversion == 'i' ? 0 : 10;
            char *end;
            long value = strtol(cursor, &end, base);
            if (end == cursor) break;
            if (length) *(va_arg(args, long *)) = value;
            else *(va_arg(args, int *)) = (int)value;
            assigned++;
            cursor = end;
        } else if (conversion == 's') {
            char *out = va_arg(args, char *);
            unsigned n = 0;
            while (*cursor && !isspace((unsigned char)*cursor) && (!width || n < width)) out[n++] = *cursor++;
            if (!n) break;
            out[n] = 0;
            assigned++;
        } else if (conversion == 'c') {
            char *out = va_arg(args, char *);
            if (!*cursor) break;
            *out = *cursor++;
            assigned++;
        } else {
            break;
        }
    }
    va_end(args);
    return assigned;
}

void perror(const char *text)
{
    fprintf(stderr, "%s\n", text ? text : "error");
}

/* --------------------------------------------------------- 内存分配 */

#define SF_HEAP_CHUNK (1024u * 1024u)
#define SF_ALLOC_CLASSES 8u
#define SF_ALLOC_MIN 16u

typedef struct {
    uint64_t size;
    uint64_t info;
} AllocHeader;

typedef struct FreeBlock {
    struct FreeBlock *next;
} FreeBlock;

static FreeBlock *free_lists[SF_ALLOC_CLASSES];
static char *heap_cursor;
static size_t heap_left;

static unsigned class_of(size_t size)
{
    unsigned index = 0;
    size_t bytes = SF_ALLOC_MIN;
    while (bytes < size && index + 1 < SF_ALLOC_CLASSES) { bytes <<= 1; index++; }
    return index;
}

static size_t class_bytes(unsigned index)
{
    return (size_t)SF_ALLOC_MIN << index;
}

static void *carve(size_t bytes)
{
    size_t total = bytes + sizeof(AllocHeader);
    total = (total + 15u) & ~(size_t)15u;
    if (!heap_cursor || heap_left < total) {
        /* 单个请求可能大于默认块（DOOM zone 为 6 MiB）；块大小必须覆盖它，
         * 否则会在映射区之外写头部，触发页错误。 */
        size_t chunk = total > SF_HEAP_CHUNK ? (total + 4095u) & ~(size_t)4095u : SF_HEAP_CHUNK;
        long base = sf_mmap(0, chunk);
        if (base < 0) return 0;
        heap_cursor = (char *)base;
        heap_left = chunk;
    }
    char *block = heap_cursor;
    heap_cursor += total;
    heap_left -= total;
    return block;
}

void *malloc(size_t size)
{
    if (!size) return 0;
    if (size <= class_bytes(SF_ALLOC_CLASSES - 1)) {
        unsigned index = class_of(size);
        FreeBlock *block = free_lists[index];
        if (block) {
            free_lists[index] = block->next;
            AllocHeader *header = (AllocHeader *)((char *)block - sizeof(AllocHeader));
            header->size = size;
            header->info = index;
            return block;
        }
        size_t bytes = class_bytes(index);
        char *raw = carve(bytes);
        if (!raw) return 0;
        AllocHeader *header = (AllocHeader *)raw;
        header->size = size;
        header->info = index;
        return raw + sizeof(AllocHeader);
    }
    char *raw = carve(size);
    if (!raw) return 0;
    AllocHeader *header = (AllocHeader *)raw;
    header->size = size;
    header->info = 0xffu;
    return raw + sizeof(AllocHeader);
}

void *calloc(size_t count, size_t size)
{
    size_t total = count * size;
    void *block = malloc(total);
    if (block) memset(block, 0, total);
    return block;
}

void free(void *pointer)
{
    if (!pointer) return;
    AllocHeader *header = (AllocHeader *)((char *)pointer - sizeof(AllocHeader));
    if (header->info == 0xffu || header->info >= SF_ALLOC_CLASSES) return;
    FreeBlock *block = pointer;
    block->next = free_lists[header->info];
    free_lists[header->info] = block;
}

void *realloc(void *pointer, size_t size)
{
    if (!pointer) return malloc(size);
    if (!size) { free(pointer); return 0; }
    AllocHeader *header = (AllocHeader *)((char *)pointer - sizeof(AllocHeader));
    if (header->size >= size) return pointer;
    void *block = malloc(size);
    if (!block) return 0;
    memcpy(block, pointer, (size_t)header->size);
    free(pointer);
    return block;
}

/* --------------------------------------------------------- 进程退出 */

typedef void (*ExitFunction)(void);
static ExitFunction exit_hooks[16];
static unsigned exit_hook_count;

int atexit(void (*function)(void))
{
    if (exit_hook_count >= sizeof(exit_hooks) / sizeof(exit_hooks[0])) return -1;
    exit_hooks[exit_hook_count++] = function;
    return 0;
}

void exit(int status)
{
    sf_doom_surface_quiesce();
    while (exit_hook_count) exit_hooks[--exit_hook_count]();
    sf_sys(SYS_EXIT, (uint64_t)(int64_t)status, 0, 0);
    for (;;) sf_yield();
}

void abort(void)
{
    log_text("DOOM: abort\n", 12);
    sf_sys(SYS_EXIT, (uint64_t)-1, 0, 0);
    for (;;) sf_yield();
}

void sf_doom_assert_failed(const char *expression, const char *file, int line)
{
    char text[256];
    snprintf(text, sizeof(text), "DOOM: assert %s at %s:%d\n", expression, file, line);
    log_text(text, strlen(text));
    abort();
}

/* ------------------------------------------------------------- 字符串 */

void *memmove(void *dst, const void *src, size_t n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;
    if (d < s) { while (n--) *d++ = *s++; }
    else { d += n; s += n; while (n--) *--d = *--s; }
    return dst;
}

char *strcpy(char *dst, const char *src)
{
    char *out = dst;
    while ((*dst++ = *src++)) ;
    return out;
}

char *strncpy(char *dst, const char *src, size_t n)
{
    size_t i = 0;
    for (; i < n && src[i]; i++) dst[i] = src[i];
    for (; i < n; i++) dst[i] = 0;
    return dst;
}

char *strcat(char *dst, const char *src)
{
    char *out = dst;
    while (*dst) dst++;
    while ((*dst++ = *src++)) ;
    return out;
}

char *strncat(char *dst, const char *src, size_t n)
{
    char *out = dst;
    while (*dst) dst++;
    while (n-- && *src) *dst++ = *src++;
    *dst = 0;
    return out;
}

char *strchr(const char *text, int c)
{
    char target = (char)c;
    for (;; text++) {
        if (*text == target) return (char *)text;
        if (!*text) return 0;
    }
}

char *strrchr(const char *text, int c)
{
    char target = (char)c;
    const char *last = 0;
    for (;; text++) {
        if (*text == target) last = text;
        if (!*text) return (char *)last;
    }
}

char *strstr(const char *text, const char *needle)
{
    if (!*needle) return (char *)text;
    for (; *text; text++) {
        const char *a = text, *b = needle;
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*b) return (char *)text;
    }
    return 0;
}

char *strdup(const char *text)
{
    size_t bytes = strlen(text) + 1;
    char *copy = malloc(bytes);
    if (copy) memcpy(copy, text, bytes);
    return copy;
}

char *strtok(char *text, const char *delimiters)
{
    static char *cursor;
    if (!text) text = cursor;
    if (!text) return 0;
    while (*text && strchr(delimiters, *text)) text++;
    if (!*text) { cursor = text; return 0; }
    char *start = text;
    while (*text && !strchr(delimiters, *text)) text++;
    if (*text) { *text = 0; cursor = text + 1; }
    else cursor = text;
    return start;
}

static int lower(int c)
{
    return (c >= 'A' && c <= 'Z') ? c + ('a' - 'A') : c;
}

int strcasecmp(const char *a, const char *b)
{
    while (*a && lower((unsigned char)*a) == lower((unsigned char)*b)) { a++; b++; }
    return lower((unsigned char)*a) - lower((unsigned char)*b);
}

int strncasecmp(const char *a, const char *b, size_t n)
{
    while (n && *a && lower((unsigned char)*a) == lower((unsigned char)*b)) { a++; b++; n--; }
    return n ? lower((unsigned char)*a) - lower((unsigned char)*b) : 0;
}

char *strerror(int code)
{
    (void)code;
    return "error";
}

/* ---------------------------------------------------------------- ctype */

int isalnum(int c) { return isalpha(c) || isdigit(c); }
int isalpha(int c) { return islower(c) || isupper(c); }
int isblank(int c) { return c == ' ' || c == '\t'; }
int iscntrl(int c) { return (c >= 0 && c < 32) || c == 127; }
int isdigit(int c) { return c >= '0' && c <= '9'; }
int isgraph(int c) { return c > 32 && c < 127; }
int islower(int c) { return c >= 'a' && c <= 'z'; }
int isprint(int c) { return c >= 32 && c < 127; }
int ispunct(int c) { return isgraph(c) && !isalnum(c); }
int isspace(int c) { return c == ' ' || (c >= '\t' && c <= '\r'); }
int isupper(int c) { return c >= 'A' && c <= 'Z'; }
int isxdigit(int c) { return isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
int tolower(int c) { return isupper(c) ? c + ('a' - 'A') : c; }
int toupper(int c) { return islower(c) ? c - ('a' - 'A') : c; }

/* ------------------------------------------------------------ 数值转换 */

int atoi(const char *text) { return (int)strtol(text, 0, 10); }
long atol(const char *text) { return strtol(text, 0, 10); }

long strtol(const char *text, char **end, int base)
{
    while (isspace((unsigned char)*text)) text++;
    int negative = 0;
    if (*text == '-' || *text == '+') { negative = *text == '-'; text++; }
    if ((base == 0 || base == 16) && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) { text += 2; base = 16; }
    if (base == 0) base = text[0] == '0' ? 8 : 10;
    unsigned long value = 0;
    for (;; text++) {
        int digit;
        int c = (unsigned char)*text;
        if (isdigit(c)) digit = c - '0';
        else if (isalpha(c)) digit = tolower(c) - 'a' + 10;
        else break;
        if (digit >= base) break;
        value = value * (unsigned)base + (unsigned)digit;
    }
    if (end) *end = (char *)text;
    return negative ? -(long)value : (long)value;
}

unsigned long strtoul(const char *text, char **end, int base)
{
    return (unsigned long)strtol(text, end, base);
}

double strtod(const char *text, char **end)
{
    while (isspace((unsigned char)*text)) text++;
    int negative = 0;
    if (*text == '-' || *text == '+') { negative = *text == '-'; text++; }
    double value = 0;
    while (isdigit((unsigned char)*text)) value = value * 10 + (*text++ - '0');
    if (*text == '.') {
        text++;
        double scale = 0.1;
        while (isdigit((unsigned char)*text)) { value += (*text++ - '0') * scale; scale *= 0.1; }
    }
    if (end) *end = (char *)text;
    return negative ? -value : value;
}

double atof(const char *text) { return strtod(text, 0); }

int abs(int value) { return value < 0 ? -value : value; }
long labs(long value) { return value < 0 ? -value : value; }

int rand(void) { return 0; }
void srand(unsigned seed) { (void)seed; }

void qsort(void *base, size_t count, size_t size, int (*compare)(const void *, const void *))
{
    char *items = base;
    for (size_t i = 1; i < count; i++) {
        for (size_t j = i; j > 0; j--) {
            char *a = items + (j - 1) * size, *b = items + j * size;
            if (compare(a, b) <= 0) break;
            for (size_t k = 0; k < size; k++) { char t = a[k]; a[k] = b[k]; b[k] = t; }
        }
    }
}

void *bsearch(const void *key, const void *base, size_t count, size_t size,
              int (*compare)(const void *, const void *))
{
    const char *items = base;
    size_t low = 0, high = count;
    while (low < high) {
        size_t mid = (low + high) / 2;
        int order = compare(key, items + mid * size);
        if (order == 0) return (void *)(items + mid * size);
        if (order < 0) high = mid;
        else low = mid + 1;
    }
    return 0;
}

char *getenv(const char *name) { (void)name; return 0; }
int system(const char *command) { (void)command; return -1; }

/* ------------------------------------------------------------ 文件系统 */

int access(const char *path, int mode)
{
    (void)mode;
    int64_t handle = sf_doom_file_open(path, SF_OPEN_READ);
    if (handle < 0) return -1;
    sf_doom_file_close((uint64_t)handle);
    return 0;
}

int unlink(const char *path) { (void)path; return -1; }

int mkdir(const char *path, mode_t mode) { (void)path; (void)mode; return -1; }

int stat(const char *path, struct stat *info)
{
    int64_t handle = sf_doom_file_open(path, SF_OPEN_READ);
    SfFileStat result;
    if (handle < 0) return -1;
    int failed = sf_doom_file_stat((uint64_t)handle, &result) ? -1 : 0;
    sf_doom_file_close((uint64_t)handle);
    if (failed) return -1;
    if (info) { info->st_size = (long)result.size; info->st_mode = S_IFREG; }
    return 0;
}

int getpid(void) { return (int)sf_doom_pid; }

int gettimeofday(struct timeval *time, struct timezone *zone)
{
    (void)zone;
    if (time) {
        uint64_t ticks = sf_ticks();
        time->tv_sec = (long)(ticks / 100u);
        time->tv_usec = (long)((ticks % 100u) * 10000u);
    }
    return 0;
}

/* ---------------------------------------------------------------- 数学 */

double fabs(double x)
{
    union { double d; uint64_t bits; } value = { x };
    value.bits &= 0x7fffffffffffffffull;
    return value.d;
}

double sqrt(double x)
{
    if (x <= 0) return 0;
    double guess = x > 1 ? x : 1.0;
    for (int i = 0; i < 60; i++) {
        double next = 0.5 * (guess + x / guess);
        if (fabs(next - guess) < 1e-15 * guess) return next;
        guess = next;
    }
    return guess;
}

double floor(double x)
{
    double truncated = (double)(long long)x;
    if (truncated > x) truncated -= 1.0;
    return truncated;
}

double ceil(double x)
{
    double truncated = (double)(long long)x;
    if (truncated < x) truncated += 1.0;
    return truncated;
}

static double sin_core(double x)
{
    /* x 已归一化到 [-pi, pi]；Taylor 到 x^17 项，误差远小于 1e-9。 */
    double x2 = x * x;
    double term = x;
    double sum = x;
    for (int n = 1; n <= 8; n++) {
        term *= -x2 / (double)((2 * n) * (2 * n + 1));
        sum += term;
    }
    return sum;
}

static double normalize(double x)
{
    const double two_pi = 6.283185307179586476925286766559;
    long long turns = (long long)(x / two_pi);
    x -= (double)turns * two_pi;
    if (x > 3.14159265358979323846) x -= two_pi;
    if (x < -3.14159265358979323846) x += two_pi;
    return x;
}

double sin(double x) { return sin_core(normalize(x)); }
double cos(double x) { return sin_core(normalize(x + 1.57079632679489661923)); }
double tan(double x) { return sin(x) / cos(x); }

static double atan_core(double z)
{
    /* |z| <= 1 的 minimax 多项式（Abramowitz & Stegun 4.4.49）。 */
    double z2 = z * z;
    double sum = 0.0;
    sum = 0.0218612288;
    sum = sum * z2 - 0.0559098861;
    sum = sum * z2 + 0.0964200441;
    sum = sum * z2 - 0.1390853351;
    sum = sum * z2 + 0.1994653599;
    sum = sum * z2 - 0.3332985605;
    sum = sum * z2 + 0.9999993329;
    return z * sum;
}

double atan(double x)
{
    const double half_pi = 1.57079632679489661923;
    int negative = x < 0;
    if (negative) x = -x;
    double result;
    if (x <= 1.0) result = atan_core(x);
    else result = half_pi - atan_core(1.0 / x);
    return negative ? -result : result;
}

double atan2(double y, double x)
{
    const double pi = 3.14159265358979323846;
    const double half_pi = 1.57079632679489661923;
    if (x == 0) return y > 0 ? half_pi : y < 0 ? -half_pi : 0;
    double base = atan(y / x);
    if (x > 0) return base;
    return y >= 0 ? base + pi : base - pi;
}
