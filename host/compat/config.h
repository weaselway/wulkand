/* Hand-written replacement for the meson-generated config.h (mingw-w64, x86_64). */
#ifndef WK_CONFIG_H
#define WK_CONFIG_H
#define VERSION "1.3.0"
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#define VIRGL_RENDERER_UNSTABLE_APIS 1
#define ENABLE_VENUS 1
#define ENABLE_VULKAN_DLOAD 1
#define ENABLE_RENDER_SERVER 1
#define ENABLE_RENDER_SERVER_WORKER_THREAD 1
#define HAVE___BUILTIN_BSWAP32 1
#define HAVE___BUILTIN_BSWAP64 1
#define HAVE___BUILTIN_CLZ 1
#define HAVE___BUILTIN_CLZLL 1
#define HAVE___BUILTIN_EXPECT 1
#define HAVE___BUILTIN_FFS 1
#define HAVE___BUILTIN_FFSLL 1
#define HAVE___BUILTIN_POPCOUNT 1
#define HAVE___BUILTIN_POPCOUNTLL 1
#define HAVE___BUILTIN_TYPES_COMPATIBLE_P 1
#define HAVE___BUILTIN_UNREACHABLE 1
#define HAVE_FUNC_ATTRIBUTE_CONST 1
#define HAVE_FUNC_ATTRIBUTE_FLATTEN 1
#define HAVE_FUNC_ATTRIBUTE_FORMAT 1
#define HAVE_FUNC_ATTRIBUTE_MALLOC 1
#define HAVE_FUNC_ATTRIBUTE_NORETURN 1
#define HAVE_FUNC_ATTRIBUTE_PACKED 1
#define HAVE_FUNC_ATTRIBUTE_PURE 1
#define HAVE_FUNC_ATTRIBUTE_RETURNS_NONNULL 1
#define HAVE_FUNC_ATTRIBUTE_UNUSED 1
#define HAVE_FUNC_ATTRIBUTE_WARN_UNUSED_RESULT 1
#define HAVE_FUNC_ATTRIBUTE_ALIGNED 1
#define HAVE_STRTOK_R 1
#define HAVE_TIMESPEC_GET 1
#define UTIL_ARCH_LITTLE_ENDIAN 1
#define UTIL_ARCH_BIG_ENDIAN 0
#define PIPE_ARCH_X86_64 1

/* the msvcrt flavour of mingw-w64 has no timespec_get */
#include <time.h>
#include <pthread_time.h>
#ifndef TIME_UTC
#define TIME_UTC 1
#endif
static inline int timespec_get(struct timespec *ts, int base)
{
   return clock_gettime(CLOCK_REALTIME, ts) ? 0 : base;
}
#endif
