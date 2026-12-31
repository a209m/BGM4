#ifndef BGM4_PS4_RUNTIME_HYGIENE_H
#define BGM4_PS4_RUNTIME_HYGIENE_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BGM4_ORBIS_PTHREAD_ATTR_SIZE 8U
#define BGM4_ORBIS_PTHREAD_ONCE_SIZE 16U
#define BGM4_DEFAULT_THREAD_STACK    (128U * 1024U)
#define BGM4_MIN_THREAD_STACK        (64U * 1024U)
#define BGM4_COMPANION_HEAP_BUDGET   (10U * 1024U * 1024U)
#define BGM4_TRACKED_EXT_BUDGET      (4U * 1024U * 1024U)

#ifdef __cplusplus
#define BGM4_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define BGM4_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif

/* OrbisOS pthread_*attr_t are 8-byte opaque handles; enforce across cross-compiled deps. */
#ifdef __ORBIS__
typedef pthread_attr_t bgm4_pthread_attr_t;
typedef pthread_mutexattr_t bgm4_pthread_mutexattr_t;
typedef pthread_condattr_t bgm4_pthread_condattr_t;
typedef pthread_rwlockattr_t bgm4_pthread_rwlockattr_t;
BGM4_STATIC_ASSERT(sizeof(pthread_attr_t) == BGM4_ORBIS_PTHREAD_ATTR_SIZE,
                   "Orbis pthread_attr_t must be 8 bytes");
BGM4_STATIC_ASSERT(sizeof(pthread_mutexattr_t) == BGM4_ORBIS_PTHREAD_ATTR_SIZE,
                   "Orbis pthread_mutexattr_t must be 8 bytes");
BGM4_STATIC_ASSERT(sizeof(pthread_condattr_t) == BGM4_ORBIS_PTHREAD_ATTR_SIZE,
                   "Orbis pthread_condattr_t must be 8 bytes");
BGM4_STATIC_ASSERT(sizeof(pthread_rwlockattr_t) == BGM4_ORBIS_PTHREAD_ATTR_SIZE,
                   "Orbis pthread_rwlockattr_t must be 8 bytes");
BGM4_STATIC_ASSERT(sizeof(pthread_once_t) == BGM4_ORBIS_PTHREAD_ONCE_SIZE,
                   "Orbis pthread_once_t must be 16 bytes");
#ifdef _PTHREAD_BARRIERATTR_T_DECLARED
typedef pthread_barrierattr_t bgm4_pthread_barrierattr_t;
BGM4_STATIC_ASSERT(sizeof(pthread_barrierattr_t) == BGM4_ORBIS_PTHREAD_ATTR_SIZE,
                   "Orbis pthread_barrierattr_t must be 8 bytes");
#endif
#else
typedef pthread_attr_t bgm4_pthread_attr_t;
typedef pthread_mutexattr_t bgm4_pthread_mutexattr_t;
typedef pthread_condattr_t bgm4_pthread_condattr_t;
typedef pthread_rwlockattr_t bgm4_pthread_rwlockattr_t;
#ifdef _PTHREAD_BARRIERATTR_T_DECLARED
typedef pthread_barrierattr_t bgm4_pthread_barrierattr_t;
#endif
#endif

typedef struct {
    uint64_t budget_bytes;
    uint64_t used_bytes;
    uint64_t peak_bytes;
    uint64_t committed_bytes;
    uint64_t alloc_count;
} bgm4_heap_stats_t;

typedef enum {
    BGM4_LOG_DEBUG = 0,
    BGM4_LOG_INFO = 1,
    BGM4_LOG_WARN = 2,
    BGM4_LOG_ERROR = 3
} bgm4_log_level_t;

/* Thread spawn with explicit stack size (prevents Orbis 1 MB+ default stacks). */
int bgm4_thread_spawn(pthread_t *thread, size_t stack_bytes, const char *name,
                      void *(*entry)(void *), void *arg);

/* Flexible-memory arena (sceKernelMapFlexibleMemory on Orbis; tracked heap on host). */
int bgm4_flex_heap_init(size_t budget_bytes);
int bgm4_flex_heap_is_ready(void);
void bgm4_flex_heap_destroy(void);
void *bgm4_heap_alloc(size_t size);
void *bgm4_heap_calloc(size_t count, size_t size);
void bgm4_heap_free(void *ptr);
void *bgm4_tracked_alloc(size_t size);
void *bgm4_tracked_realloc(void *ptr, size_t size);
void bgm4_tracked_free(void *ptr);
void bgm4_heap_stats(bgm4_heap_stats_t *out);

/* Recursive stdio/log lock prevents re-entrant FILE* deadlocks on OrbisOS. */
int bgm4_stdio_lock_init(void);
void bgm4_stdio_lock(void);
void bgm4_stdio_unlock(void);
void bgm4_log(bgm4_log_level_t level, const char *fmt, ...);

#ifdef __cplusplus
}
#endif

#endif /* BGM4_PS4_RUNTIME_HYGIENE_H */
