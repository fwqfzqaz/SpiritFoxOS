/* fuzz 目标：linux_image.c 的 ELF 装载核心。
 *
 * 输入先经过 sf_linux_elf_validate（S1 有界解析：头、程序头、PT_LOAD 布局、
 * 动态段、重定位表、TLS），校验通过后走完整的 sf_linux_elf_load（段拷贝、
 * 重定位、符号解析），成功后再构造初始栈。三段都只读写有界缓冲区，
 * 不接触真实设备或磁盘，因此崩溃/越界即为回归。
 */
#include <string.h>
#include "linux_image.h"
#include "fuzz_target.h"

const char *const fuzz_target_name = "linux_image";

static const FuzzToken tokens[] = {
    {"\x7f" "ELF", 4}, {"\x03", 1}, {"\x3e", 1}, {"\x01", 1},
    {"ET_DYN", 6}, {"PT_LOAD", 7}, {"PT_DYNAMIC", 10}, {"PT_INTERP", 9},
    {"/lib/ld-musl-x86_64.so.1", 24}, {"libc.so", 7},
};
const FuzzToken *const fuzz_target_tokens = tokens;
const size_t fuzz_target_token_count = sizeof(tokens) / sizeof(tokens[0]);

/* 装载暂存区与栈窗口固定在内核使用的上限内，避免宿主侧堆分配。 */
static uint8_t staging[SF_IMAGE_MAX];
static uint8_t stack[4096];

void fuzz_target_run(const uint8_t *data, size_t size) {
    SfLinuxInfo info;
    memset(&info, 0, sizeof(info));
    int status = sf_linux_elf_validate(data, size, &info);
    fuzz_observe((uint32_t)status);
    if (status) return;

    SfLoadPlan plan;
    memset(&plan, 0, sizeof(plan));
    status = sf_linux_elf_load(data, size, 0x40000000ull, staging, sizeof(staging), &plan, &info,
                               SF_LINUX_FLAG_REWRITE_SYSCALLS);
    fuzz_observe(0x40u + (uint32_t)status);
    if (status) return;

    static const char *const argv[] = {"sfprobe", 0};
    static const char *const env[] = {"PATH=/bin", 0};
    static const uint8_t random16[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    SfLinuxStackRequest request = {argv, 1, env, 1, 1000, 1000, random16};
    SfLinuxStack result;
    fuzz_observe(0x80u + (uint32_t)sf_linux_stack_init(stack, sizeof(stack), 0x7fffffe000ull,
                                                       0x40000000ull, &info, &request, &result));
}
