#ifndef SF_DOOM_ASSERT_H
#define SF_DOOM_ASSERT_H
#ifdef NDEBUG
#define assert(expression) ((void)0)
#else
void sf_doom_assert_failed(const char *expression, const char *file, int line)
 __attribute__((noreturn));
#define assert(expression) \
 ((expression) ? (void)0 : sf_doom_assert_failed(#expression, __FILE__, __LINE__))
#endif
#endif
