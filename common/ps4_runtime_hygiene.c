#define _POSIX_C_SOURCE 200809L

#include "common/ps4_runtime_hygiene.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __ORBIS__
#include <orbis/libkernel.h>
#endif

#define BGM4_EXT_MAGIC  0x42474D3445585431ULL

typedef struct {
    size_t size;
    uint64_t magic;
} bgm4_ext_hdr_t;

typedef struct bgm4_block_hdr {
    size_t size; /* Usable payload bytes, aligned to 16. */
    int used;
    struct bgm4_block_hdr *next;
} bgm4_block_hdr_t;

static pthread_mutex_t g_heap_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_heap_init = 0;
static size_t g_heap_budget = 0;
static size_t g_heap_used = 0;
static size_t g_heap_peak = 0;
static uint64_t g_heap_allocs = 0;
static _Atomic uint64_t g_heap_used_atomic = 0;
static _Atomic uint64_t g_ext_used = 0;
static _Atomic uint64_t g_total_peak = 0;
static void *g_flex_base = NULL;
static bgm4_block_hdr_t *g_flex_head = NULL;

static void update_total_peak(void) {
    uint64_t total = atomic_load_explicit(&g_heap_used_atomic, memory_order_acquire) +
                     atomic_load_explicit(&g_ext_used, memory_order_acquire);
    uint64_t cur = atomic_load_explicit(&g_total_peak, memory_order_acquire);
    while (total > cur &&
           !atomic_compare_exchange_weak_explicit(&g_total_peak, &cur, total,
                                                  memory_order_acq_rel,
                                                  memory_order_acquire)) {
    }
}

static pthread_mutex_t g_stdio_mu;
static int g_stdio_mu_ready = 0;
static pthread_once_t g_stdio_once = PTHREAD_ONCE_INIT;

static void init_stdio_once(void) {
    pthread_mutexattr_t attr;
    if (pthread_mutexattr_init(&attr) == 0) {
        pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
        if (pthread_mutex_init(&g_stdio_mu, &attr) == 0) {
            g_stdio_mu_ready = 1;
        }
        pthread_mutexattr_destroy(&attr);
    }
}

int bgm4_stdio_lock_init(void) {
    pthread_once(&g_stdio_once, init_stdio_once);
    return g_stdio_mu_ready ? 0 : -ENOMEM;
}

void bgm4_stdio_lock(void) {
    pthread_once(&g_stdio_once, init_stdio_once);
    if (g_stdio_mu_ready) {
        pthread_mutex_lock(&g_stdio_mu);
    }
}

void bgm4_stdio_unlock(void) {
    if (g_stdio_mu_ready) {
        pthread_mutex_unlock(&g_stdio_mu);
    }
}

void bgm4_log(bgm4_log_level_t level, const char *fmt, ...) {
    static const char *const k_tags[] = { "DBG", "INF", "WRN", "ERR" };
    unsigned idx = (unsigned)level;
    if (idx > 3) idx = 1;

    char line[512];
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    int head = snprintf(line, sizeof(line), "[%ld.%03ld][%s] ",
                        (long)ts.tv_sec, (long)(ts.tv_nsec / 1000000L), k_tags[idx]);
    if (head < 0) head = 0;
    if ((size_t)head >= sizeof(line) - 2) head = (int)sizeof(line) - 2;

    va_list ap;
    va_start(ap, fmt);
    int body = vsnprintf(line + head, sizeof(line) - (size_t)head - 1, fmt, ap);
    va_end(ap);

    size_t len = (size_t)head;
    if (body > 0) {
        size_t avail = sizeof(line) - len - 2;
        len += ((size_t)body < avail) ? (size_t)body : avail;
    }
    line[len++] = '\n';

    bgm4_stdio_lock();
    ssize_t ignored = write(STDERR_FILENO, line, len);
    (void)ignored;
    bgm4_stdio_unlock();
}

static int normalize_neg_err(int rc) {
    return (rc == 0 || rc < 0) ? rc : -rc;
}

int bgm4_thread_spawn(pthread_t *thread, size_t stack_bytes, const char *name,
                      void *(*entry)(void *), void *arg) {
    if (!thread || !entry) {
        return -EINVAL;
    }
    if (stack_bytes == 0) {
        stack_bytes = BGM4_DEFAULT_THREAD_STACK;
    }
    if (stack_bytes < BGM4_MIN_THREAD_STACK) {
        stack_bytes = BGM4_MIN_THREAD_STACK;
    }
#ifdef PTHREAD_STACK_MIN
    if (stack_bytes < (size_t)PTHREAD_STACK_MIN) {
        stack_bytes = (size_t)PTHREAD_STACK_MIN;
    }
#endif
    if (stack_bytes > SIZE_MAX - 0x3FFFU) {
        return -EOVERFLOW;
    }
    stack_bytes = (stack_bytes + 0x3FFFU) & ~0x3FFFU;
    (void)name;
#ifdef __ORBIS__
    /* [⚠️ UNVERIFIED] Confirm scePthreadAttrSetstacksize ABI on target OpenOrbis headers. */
    OrbisPthreadAttr attr;
    memset(&attr, 0, sizeof(attr));
    int rc = scePthreadAttrInit(&attr);
    if (rc != 0) return normalize_neg_err(rc);
    rc = scePthreadAttrSetstacksize(&attr, stack_bytes);
    if (rc != 0) {
        scePthreadAttrDestroy(&attr);
        return normalize_neg_err(rc);
    }
    rc = scePthreadCreate((OrbisPthread *)thread, &attr, entry, arg, name ? name : "bgm4");
    scePthreadAttrDestroy(&attr);
    return normalize_neg_err(rc);
#else
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (rc != 0) return normalize_neg_err(rc);
    rc = pthread_attr_setstacksize(&attr, stack_bytes);
    if (rc == 0) {
        rc = pthread_create(thread, &attr, entry, arg);
    }
    pthread_attr_destroy(&attr);
    return normalize_neg_err(rc);
#endif
}

static size_t align16(size_t n) {
    if (n > SIZE_MAX - 15U) {
        return 0U;
    }
    return (n + 15U) & ~15U;
}

int bgm4_flex_heap_is_ready(void) {
    pthread_mutex_lock(&g_heap_mu);
    int ready = g_heap_init;
    pthread_mutex_unlock(&g_heap_mu);
    return ready;
}

int bgm4_flex_heap_init(size_t budget_bytes) {
    if (budget_bytes == 0) {
        budget_bytes = BGM4_COMPANION_HEAP_BUDGET;
    }
    pthread_mutex_lock(&g_heap_mu);
    if (g_heap_init) {
        pthread_mutex_unlock(&g_heap_mu);
        return 0;
    }
    if (budget_bytes > SIZE_MAX - 0x3FFFU) {
        pthread_mutex_unlock(&g_heap_mu);
        return -EOVERFLOW;
    }
    size_t aligned_budget = (budget_bytes + 0x3FFFU) & ~0x3FFFU; /* 16 KB page align */
    size_t hdr_sz = align16(sizeof(bgm4_block_hdr_t));
    if (hdr_sz == 0U || aligned_budget <= hdr_sz) {
        pthread_mutex_unlock(&g_heap_mu);
        return -EINVAL;
    }
    void *addr = NULL;
#ifdef __ORBIS__
    int rc = sceKernelMapFlexibleMemory(&addr, aligned_budget,
                                        ORBIS_KERNEL_PROT_CPU_READ | ORBIS_KERNEL_PROT_CPU_WRITE, 0);
    if (rc != 0 || !addr) {
        pthread_mutex_unlock(&g_heap_mu);
        return rc != 0 ? rc : -ENOMEM;
    }
#else
    int rc = posix_memalign(&addr, 16U, aligned_budget);
    if (rc != 0 || !addr) {
        pthread_mutex_unlock(&g_heap_mu);
        return rc != 0 ? -rc : -ENOMEM;
    }
    memset(addr, 0, aligned_budget);
#endif
    g_flex_base = addr;
    g_flex_head = (bgm4_block_hdr_t *)addr;
    g_flex_head->size = aligned_budget - hdr_sz;
    g_flex_head->used = 0;
    g_flex_head->next = NULL;
    g_heap_budget = aligned_budget;
    g_heap_used = 0;
    g_heap_peak = 0;
    g_heap_allocs = 0;
    atomic_store_explicit(&g_heap_used_atomic, 0U, memory_order_release);
    update_total_peak();
    g_heap_init = 1;
    pthread_mutex_unlock(&g_heap_mu);
    return 0;
}

void bgm4_flex_heap_destroy(void) {
    pthread_mutex_lock(&g_heap_mu);
    if (g_flex_base) {
#ifdef __ORBIS__
        sceKernelMunmap(g_flex_base, g_heap_budget);
#else
        free(g_flex_base);
#endif
        g_flex_base = NULL;
        g_flex_head = NULL;
    }
    g_heap_init = 0;
    g_heap_budget = 0;
    g_heap_used = 0;
    atomic_store_explicit(&g_heap_used_atomic, 0U, memory_order_release);
    pthread_mutex_unlock(&g_heap_mu);
}

void *bgm4_heap_alloc(size_t size) {
    if (size == 0) {
        return NULL;
    }
    size_t need = align16(size);
    size_t hdr_sz = align16(sizeof(bgm4_block_hdr_t));
    if (need == 0U || hdr_sz == 0U) {
        return NULL;
    }

    pthread_mutex_lock(&g_heap_mu);
    if (!g_heap_init) {
        pthread_mutex_unlock(&g_heap_mu);
        return NULL;
    }
    /* ponytail: first-fit flex-heap free list; swap to full dlmalloc bins if fragmentation shows. */
    bgm4_block_hdr_t *cur = g_flex_head;
    while (cur) {
        if (!cur->used && cur->size >= need) {
            if (cur->size - need >= hdr_sz + 16U) {
                unsigned char *split_addr = (unsigned char *)cur + hdr_sz + need;
                bgm4_block_hdr_t *nxt = (bgm4_block_hdr_t *)split_addr;
                nxt->size = cur->size - need - hdr_sz;
                nxt->used = 0;
                nxt->next = cur->next;
                cur->size = need;
                cur->next = nxt;
            }
            cur->used = 1;
            g_heap_used += cur->size;
            if (g_heap_used > g_heap_peak) g_heap_peak = g_heap_used;
            atomic_store_explicit(&g_heap_used_atomic, (uint64_t)g_heap_used, memory_order_release);
            update_total_peak();
            g_heap_allocs++;
            pthread_mutex_unlock(&g_heap_mu);
            return (unsigned char *)cur + hdr_sz;
        }
        cur = cur->next;
    }
    pthread_mutex_unlock(&g_heap_mu);
    return NULL;
}

void *bgm4_heap_calloc(size_t count, size_t size) {
    if (count != 0 && size > SIZE_MAX / count) {
        return NULL;
    }
    size_t total = count * size;
    if (total == 0) {
        return NULL;
    }
    void *p = bgm4_heap_alloc(total);
    if (!p) {
        return NULL;
    }
    memset(p, 0, total);
    return p;
}

void bgm4_heap_free(void *ptr) {
    if (!ptr || ((uintptr_t)ptr & 15U) != 0U) {
        return;
    }
    size_t hdr_sz = align16(sizeof(bgm4_block_hdr_t));
    if (hdr_sz == 0U) {
        return;
    }

    pthread_mutex_lock(&g_heap_mu);
    if (!g_heap_init || !g_flex_base) {
        pthread_mutex_unlock(&g_heap_mu);
        return;
    }
    uintptr_t p = (uintptr_t)ptr;
    uintptr_t base = (uintptr_t)g_flex_base;
    if (p < base || p - base < hdr_sz || p - base >= g_heap_budget) {
        pthread_mutex_unlock(&g_heap_mu);
        return;
    }
    bgm4_block_hdr_t *target = (bgm4_block_hdr_t *)(p - hdr_sz);
    bgm4_block_hdr_t *hdr = g_flex_head;
    while (hdr && hdr != target) {
        hdr = hdr->next;
    }
    if (!hdr || !hdr->used) {
        pthread_mutex_unlock(&g_heap_mu);
        return;
    }
    hdr->used = 0;
    if (g_heap_used >= hdr->size) {
        g_heap_used -= hdr->size;
    } else {
        g_heap_used = 0;
    }
    atomic_store_explicit(&g_heap_used_atomic, (uint64_t)g_heap_used, memory_order_release);
    /* Coalesce adjacent free blocks. */
    bgm4_block_hdr_t *cur = g_flex_head;
    while (cur && cur->next) {
        if (!cur->used && !cur->next->used) {
            cur->size += hdr_sz + cur->next->size;
            cur->next = cur->next->next;
            continue;
        }
        cur = cur->next;
    }
    pthread_mutex_unlock(&g_heap_mu);
}

void *bgm4_tracked_alloc(size_t size) {
    if (size == 0U) {
        return NULL;
    }
    size_t hdr_sz = align16(sizeof(bgm4_ext_hdr_t));
    if (hdr_sz == 0U || hdr_sz >= BGM4_TRACKED_EXT_BUDGET ||
        size > BGM4_TRACKED_EXT_BUDGET - hdr_sz) {
        return NULL;
    }
    size_t total = hdr_sz + size;
    uint64_t cur = atomic_load_explicit(&g_ext_used, memory_order_acquire);
    for (;;) {
        if (cur > BGM4_TRACKED_EXT_BUDGET ||
            (uint64_t)total > (uint64_t)BGM4_TRACKED_EXT_BUDGET - cur) {
            return NULL;
        }
        if (atomic_compare_exchange_weak_explicit(&g_ext_used, &cur,
                                                  cur + (uint64_t)total,
                                                  memory_order_acq_rel,
                                                  memory_order_acquire)) {
            break;
        }
    }
    void *raw_v = NULL;
    if (posix_memalign(&raw_v, 16U, total) != 0 || !raw_v) {
        uint64_t used = atomic_load_explicit(&g_ext_used, memory_order_acquire);
        for (;;) {
            uint64_t next = (used >= (uint64_t)total) ? (used - (uint64_t)total) : 0U;
            if (atomic_compare_exchange_weak_explicit(&g_ext_used, &used, next,
                                                      memory_order_acq_rel,
                                                      memory_order_acquire)) {
                break;
            }
        }
        return NULL;
    }
    unsigned char *raw = (unsigned char *)raw_v;
    bgm4_ext_hdr_t *hdr = (bgm4_ext_hdr_t *)raw;
    hdr->size = total;
    hdr->magic = BGM4_EXT_MAGIC;
    update_total_peak();
    return raw + hdr_sz;
}

void *bgm4_tracked_realloc(void *ptr, size_t size) {
    if (!ptr) {
        return bgm4_tracked_alloc(size);
    }
    if (size == 0U) {
        bgm4_tracked_free(ptr);
        return NULL;
    }
    if (((uintptr_t)ptr & 15U) != 0U) {
        return NULL;
    }
    size_t hdr_sz = align16(sizeof(bgm4_ext_hdr_t));
    if (hdr_sz == 0U || hdr_sz >= BGM4_TRACKED_EXT_BUDGET ||
        size > BGM4_TRACKED_EXT_BUDGET - hdr_sz) {
        return NULL;
    }
    bgm4_ext_hdr_t *hdr = (bgm4_ext_hdr_t *)((unsigned char *)ptr - hdr_sz);
    if (hdr->magic != BGM4_EXT_MAGIC) {
        return NULL;
    }
    size_t new_total = hdr_sz + size;
    size_t old_total = hdr->size;
    if (new_total == old_total) {
        return ptr;
    }
    size_t delta = 0U;
    if (new_total > old_total) {
        delta = new_total - old_total;
        uint64_t cur = atomic_load_explicit(&g_ext_used, memory_order_acquire);
        for (;;) {
            if (cur > BGM4_TRACKED_EXT_BUDGET ||
                (uint64_t)delta > (uint64_t)BGM4_TRACKED_EXT_BUDGET - cur) {
                return NULL;
            }
            if (atomic_compare_exchange_weak_explicit(&g_ext_used, &cur,
                                                      cur + (uint64_t)delta,
                                                      memory_order_acq_rel,
                                                      memory_order_acquire)) {
                break;
            }
        }
    }
    void *raw_v = NULL;
    if (_Alignof(max_align_t) >= 16U) {
        /* C11 ABI guarantees 16-byte alignment (x86-64 SysV / Orbis); old hdr stays valid on NULL. */
        raw_v = realloc(hdr, new_total);
        if (!raw_v) {
            if (delta > 0U) {
                uint64_t used = atomic_load_explicit(&g_ext_used, memory_order_acquire);
                for (;;) {
                    uint64_t next = (used >= (uint64_t)delta) ? (used - (uint64_t)delta) : 0U;
                    if (atomic_compare_exchange_weak_explicit(&g_ext_used, &used, next,
                                                              memory_order_acq_rel,
                                                              memory_order_acquire)) {
                        break;
                    }
                }
            }
            return NULL;
        }
    } else {
        /* Preserve old hdr untouched on OOM when max_align_t < 16. */
        if (posix_memalign(&raw_v, 16U, new_total) != 0 || !raw_v) {
            if (delta > 0U) {
                uint64_t used = atomic_load_explicit(&g_ext_used, memory_order_acquire);
                for (;;) {
                    uint64_t next = (used >= (uint64_t)delta) ? (used - (uint64_t)delta) : 0U;
                    if (atomic_compare_exchange_weak_explicit(&g_ext_used, &used, next,
                                                              memory_order_acq_rel,
                                                              memory_order_acquire)) {
                        break;
                    }
                }
            }
            return NULL;
        }
        size_t copy_total = (old_total < new_total) ? old_total : new_total;
        memcpy(raw_v, hdr, copy_total);
        hdr->magic = 0U;
        free(hdr);
    }
    unsigned char *new_raw = (unsigned char *)raw_v;
    bgm4_ext_hdr_t *new_hdr = (bgm4_ext_hdr_t *)new_raw;
    new_hdr->size = new_total;
    new_hdr->magic = BGM4_EXT_MAGIC;
    if (new_total < old_total) {
        uint64_t shrink = (uint64_t)(old_total - new_total);
        uint64_t used = atomic_load_explicit(&g_ext_used, memory_order_acquire);
        for (;;) {
            uint64_t next = (used >= shrink) ? (used - shrink) : 0U;
            if (atomic_compare_exchange_weak_explicit(&g_ext_used, &used, next,
                                                      memory_order_acq_rel,
                                                      memory_order_acquire)) {
                break;
            }
        }
    }
    update_total_peak();
    return new_raw + hdr_sz;
}

void bgm4_tracked_free(void *ptr) {
    if (!ptr || ((uintptr_t)ptr & 15U) != 0U) {
        return;
    }
    size_t hdr_sz = align16(sizeof(bgm4_ext_hdr_t));
    if (hdr_sz == 0U) {
        return;
    }
    bgm4_ext_hdr_t *hdr = (bgm4_ext_hdr_t *)((unsigned char *)ptr - hdr_sz);
    if (hdr->magic != BGM4_EXT_MAGIC) {
        return;
    }
    size_t sz = hdr->size;
    hdr->magic = 0U;
    uint64_t cur = atomic_load_explicit(&g_ext_used, memory_order_acquire);
    for (;;) {
        uint64_t next = (cur >= (uint64_t)sz) ? (cur - (uint64_t)sz) : 0U;
        if (atomic_compare_exchange_weak_explicit(&g_ext_used, &cur, next,
                                                  memory_order_acq_rel,
                                                  memory_order_acquire)) {
            break;
        }
    }
    free(hdr);
}

void bgm4_heap_stats(bgm4_heap_stats_t *out) {
    if (!out) return;
    pthread_mutex_lock(&g_heap_mu);
    uint64_t ext = atomic_load_explicit(&g_ext_used, memory_order_acquire);
    uint64_t total_used = (uint64_t)g_heap_used + ext;
    uint64_t peak = atomic_load_explicit(&g_total_peak, memory_order_acquire);
    if (total_used > peak) peak = total_used;
    if ((uint64_t)g_heap_peak > peak) peak = (uint64_t)g_heap_peak;
    out->budget_bytes = (uint64_t)g_heap_budget + (uint64_t)BGM4_TRACKED_EXT_BUDGET;
    out->used_bytes = total_used;
    out->peak_bytes = peak;
    out->committed_bytes = (g_heap_init ? (uint64_t)g_heap_budget : 0ULL) + ext;
    out->alloc_count = g_heap_allocs;
    pthread_mutex_unlock(&g_heap_mu);
}

#ifdef __ORBIS__
/* Weak POSIX *at stubs for third-party libraries targeting OpenOrbis libkernel. */
__attribute__((weak))
int openat(int dirfd, const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    if (!path || (dirfd != AT_FDCWD && path[0] != '/')) {
        errno = ENOSYS;
        return -1;
    }
    return open(path, flags, mode);
}

__attribute__((weak))
int fstatat(int dirfd, const char *path, struct stat *buf, int flags) {
    if (!path || !buf || (dirfd != AT_FDCWD && path[0] != '/')) {
        errno = ENOSYS;
        return -1;
    }
    return (flags & AT_SYMLINK_NOFOLLOW) ? lstat(path, buf) : stat(path, buf);
}

__attribute__((weak))
int faccessat(int dirfd, const char *path, int mode, int flags) {
    if (!path || (dirfd != AT_FDCWD && path[0] != '/')) {
        errno = ENOSYS;
        return -1;
    }
    if (flags
#ifdef AT_EACCESS
        & ~AT_EACCESS
#endif
    ) {
        errno = ENOSYS;
        return -1;
    }
    return access(path, mode);
}

__attribute__((weak))
ssize_t readlinkat(int dirfd, const char *path, char *buf, size_t bufsiz) {
    if (!path || !buf || (dirfd != AT_FDCWD && path[0] != '/')) {
        errno = ENOSYS;
        return -1;
    }
    return readlink(path, buf, bufsiz);
}

__attribute__((weak))
int unlinkat(int dirfd, const char *path, int flags) {
    if (!path || (dirfd != AT_FDCWD && path[0] != '/')) {
        errno = ENOSYS;
        return -1;
    }
    return (flags & AT_REMOVEDIR) ? rmdir(path) : unlink(path);
}

__attribute__((weak))
int renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath) {
    if (!oldpath || !newpath ||
        (olddirfd != AT_FDCWD && oldpath[0] != '/') ||
        (newdirfd != AT_FDCWD && newpath[0] != '/')) {
        errno = ENOSYS;
        return -1;
    }
    return rename(oldpath, newpath);
}

__attribute__((weak))
int mkdirat(int dirfd, const char *path, mode_t mode) {
    if (!path || (dirfd != AT_FDCWD && path[0] != '/')) {
        errno = ENOSYS;
        return -1;
    }
    return mkdir(path, mode);
}
#endif
