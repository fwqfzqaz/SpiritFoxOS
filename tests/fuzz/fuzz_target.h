#ifndef SF_FUZZ_TARGET_H
#define SF_FUZZ_TARGET_H
#include <stddef.h>
#include <stdint.h>
/* 覆盖引导 fuzz 的目标契约（tests/fuzz/harness.c 提供驱动）。
 *
 * 每个目标文件实现一个 `fuzz_target_run`：把一段不可信字节喂给真实解析器，
 * 不返回错误码——拒绝路径本身就是被测行为，只有越界/崩溃/断言失败才会
 * 终止子进程并被驱动记录为语料回归。目标不得保留跨调用的可变状态。 */
typedef struct { const char *bytes; size_t size; } FuzzToken;
extern const char *const fuzz_target_name;
extern const FuzzToken *const fuzz_target_tokens;
extern const size_t fuzz_target_token_count;
/* 把一次解析的阶段结果（通常是错误码）计入位图：Rust 侧解析器无法用
 * -fsanitize-coverage 插桩，这条显式信号让“拒绝原因的变化”也能推进语料。 */
void fuzz_observe(uint32_t tag);
void fuzz_target_run(const uint8_t *data, size_t size);
#endif
