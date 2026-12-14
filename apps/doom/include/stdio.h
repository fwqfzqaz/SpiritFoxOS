#ifndef SF_DOOM_STDIO_H
#define SF_DOOM_STDIO_H
/* DOOM 移植的最小 stdio：只覆盖引擎用到的调用，后端是 apps/doom/mini_libc.c
 * 里的文件 RPC 与 SYS_LOG。FILE* 句柄指向静态池中的条目。 */
#include <stddef.h>
#include <stdarg.h>

typedef struct SfDoomFile FILE;

extern FILE *stdin, *stdout, *stderr;

#define EOF (-1)
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#define BUFSIZ 512

int printf(const char *format, ...);
int vprintf(const char *format, va_list args);
int fprintf(FILE *stream, const char *format, ...);
int vfprintf(FILE *stream, const char *format, va_list args);
int sprintf(char *buffer, const char *format, ...);
int snprintf(char *buffer, size_t size, const char *format, ...);
int vsnprintf(char *buffer, size_t size, const char *format, va_list args);
int puts(const char *text);
int putchar(int c);
int fputc(int c, FILE *stream);
int fputs(const char *text, FILE *stream);
FILE *fopen(const char *path, const char *mode);
int fclose(FILE *stream);
size_t fread(void *buffer, size_t size, size_t count, FILE *stream);
size_t fwrite(const void *buffer, size_t size, size_t count, FILE *stream);
int fseek(FILE *stream, long offset, int origin);
long ftell(FILE *stream);
int feof(FILE *stream);
int ferror(FILE *stream);
int fflush(FILE *stream);
int remove(const char *path);
int rename(const char *from, const char *to);
int sscanf(const char *text, const char *format, ...);
void perror(const char *text);
#endif
