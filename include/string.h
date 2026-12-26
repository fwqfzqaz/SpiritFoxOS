#ifndef SF_STRING_H
#define SF_STRING_H
/* 宿主构建（工具与宿主测试）直接使用系统 libc 头文件；只有 freestanding
 * 内核/ring-3 服务才使用下方的最小声明集合。 */
#if defined(__STDC_HOSTED__) && __STDC_HOSTED__
#include_next <string.h>
#else
/* Freestanding C 运行时约定：内核与 ring-3 服务只链接本仓库提供的
 * memory.c/libsf.c 实现，不依赖宿主 libc。这里声明共享运行时实际提供的
 * 入口；DOOM 移植与部分包扩展在各自单元里实现额外函数。避免 freestanding
 * 目标在 Zig 工具链中找不到 <string.h>，也不让业务源码各自声明。 */
#include <stddef.h>
void *memcpy(void *dst,const void *src,size_t n);
void *memmove(void *dst,const void *src,size_t n);
void *memset(void *dst,int c,size_t n);
int memcmp(const void *a,const void *b,size_t n);
size_t strlen(const char *s);
int strcmp(const char *a,const char *b);
int strncmp(const char *a,const char *b,size_t n);
char *strcpy(char *dst,const char *src);
char *strncpy(char *dst,const char *src,size_t n);
char *strcat(char *dst,const char *src);
char *strncat(char *dst,const char *src,size_t n);
char *strchr(const char *s,int c);
char *strrchr(const char *s,int c);
char *strstr(const char *haystack,const char *needle);
char *strdup(const char *s);
char *strtok(char *s,const char *delim);
int strcasecmp(const char *a,const char *b);
int strncasecmp(const char *a,const char *b,size_t n);
char *strerror(int code);
#endif
#endif
