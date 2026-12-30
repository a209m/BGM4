#define _POSIX_C_SOURCE 200809L

#include "common/ps4_runtime_hygiene.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __ORBIS__
#include <orbis/libkernel.h>
#endif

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
#ifdef __ORBIS__
static void *g_flex_base = NULL;
static bgm4_block_hdr_t *g_flex_head = NULL;
#endif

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
    (void)name;
#ifdef __ORBIS__
    /* [⚠️ UNVERIFIED] Confirm scePthreadAttrSetstacksize ABI on target OpenOrbis headers. */
    OrbisPthreadAttr attr = NULL;
    int rc = scePthreadAttrInit(&attr);
    if (rc != 0) return rc;
    scePthreadAttrSetstacksize(&attr, stack_bytes);
    rc = scePthreadCreate((OrbisPthread *)thread, &attr, entry, arg, name ? name : "bgm4");
    scePthreadAttrDestroy(&attr);
    return rc;
#else
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (rc != 0) return -rc;
    rc = pthread_attr_setstacksize(&attr, stack_bytes);
    if (rc == 0) {
        rc = pthread_create(thread, &attr, entry, arg);
    }
    pthread_attr_destroy(&attr);
    return (rc == 0) ? 0 : -rc;
#endif
}

static size_t align16(size_t n) {
    return (n + 15U) & ~15U;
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
#ifdef __ORBIS__
    size_t aligned_budget = (budget_bytes + 0x3FFFU) & ~0x3FFFU; /* 16 KB page align */
    void *addr = NULL;
    int rc = sceKernelMapFlexibleMemory(&addr, aligned_budget,
                                        ORBIS_KERNEL_PROT_CPU_READ | ORBIS_KERNEL_PROT_CPU_WRITE, 0);
    if (rc != 0 || !addr) {
        pthread_mutex_unlock(&g_heap_mu);
        return rc != 0 ? rc : -ENOMEM;
    }
    g_flex_base = addr;
    g_flex_head = (bgm4_block_hdr_t *)addr;
    g_flex_head->size = aligned_budget - align16(sizeof(bgm4_block_hdr_t));
    g_flex_head->used = 0;
    g_flex_head->next = NULL;
    g_heap_budget = aligned_budget;
#else
    g_heap_budget = budget_bytes;
#endif
    g_heap_used = 0;
    g_heap_peak = 0;
    g_heap_allocs = 0;
    g_heap_init = 1;
    pthread_mutex_unlock(&g_heap_mu);
    return 0;
}

void bgm4_flex_heap_destroy(void) {
    pthread_mutex_lock(&g_heap_mu);
#ifdef __ORBIS__
    if (g_flex_base) {
        sceKernelMunmap(g_flex_base, g_heap_budget);
        g_flex_base = NULL;
        g_flex_head = NULL;
    }
#endif
    g_heap_init = 0;
    g_heap_budget = 0;
    g_heap_used = 0;
    pthread_mutex_unlock(&g_heap_mu);
}

void *bgm4_heap_alloc(size_t size) {
    if (size == 0) {
        return NULL;
    }
    size_t need = align16(size);
    size_t hdr_sz = align16(sizeof(bgm4_block_hdr_t));

    pthread_mutex_lock(&g_heap_mu);
    if (!g_heap_init) {
        pthread_mutex_unlock(&g_heap_mu);
        return NULL;
    }
#ifdef __ORBIS__
    /* ponytail: first-fit flex-heap free list; swap to full dlmalloc bins if fragmentation shows. */
    bgm4_block_hdr_t *cur = g_flex_head;
    while (cur) {
        if (!cur->used && cur->size >= need) {
            if (cur->size >= need + hdr_sz + 16U) {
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
            g_heap_allocs++;
            pthread_mutex_unlock(&g_heap_mu);
            return (unsigned char *)cur + hdr_sz;
        }
        cur = cur->next;
    }
    pthread_mutex_unlock(&g_heap_mu);
    return NULL;
#else
    if (g_heap_used > g_heap_budget || need > g_heap_budget - g_heap_used) {
        pthread_mutex_unlock(&g_heap_mu);
        return NULL;
    }
    unsigned char *raw = (unsigned char *)calloc(1, hdr_sz + need);
    if (!raw) {
        pthread_mutex_unlock(&g_heap_mu);
        return NULL;
    }
    bgm4_block_hdr_t *hdr = (bgm4_block_hdr_t *)raw;
    hdr->size = need;
    hdr->used = 1;
    hdr->next = NULL;
    g_heap_used += need;
    if (g_heap_used > g_heap_peak) g_heap_peak = g_heap_used;
    g_heap_allocs++;
    pthread_mutex_unlock(&g_heap_mu);
    return raw + hdr_sz;
#endif
}

void bgm4_heap_free(void *ptr) {
    if (!ptr) {
        return;
    }
    size_t hdr_sz = align16(sizeof(bgm4_block_hdr_t));
    bgm4_block_hdr_t *hdr = (bgm4_block_hdr_t *)((unsigned char *)ptr - hdr_sz);

    pthread_mutex_lock(&g_heap_mu);
    if (!hdr->used) {
        pthread_mutex_unlock(&g_heap_mu);
        return;
    }
    hdr->used = 0;
    if (g_heap_used >= hdr->size) {
        g_heap_used -= hdr->size;
    } else {
        g_heap_used = 0;
    }
#ifdef __ORBIS__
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
#else
    pthread_mutex_unlock(&g_heap_mu);
    free(hdr);
#endif
}

void bgm4_heap_stats(bgm4_heap_stats_t *out) {
    if (!out) return;
    pthread_mutex_lock(&g_heap_mu);
    out->budget_bytes = g_heap_budget;
    out->used_bytes = g_heap_used;
    out->peak_bytes = g_heap_peak;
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
    (void)flags;
    if (!path || !buf || (dirfd != AT_FDCWD && path[0] != '/')) {
        errno = ENOSYS;
        return -1;
    }
    return stat(path, buf);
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
