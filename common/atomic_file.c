#define _POSIX_C_SOURCE 200809L

#include "common/atomic_file.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef O_NOFOLLOW
#ifdef __ORBIS__
#define O_NOFOLLOW 0x0100
#else
#error "O_NOFOLLOW required"
#endif
#endif

static _Atomic uint64_t g_tmp_seq = 0;

static int fsync_parent_dir(const char *path) {
    const char *slash = strrchr(path, '/');
    if (!slash) {
        return 0;
    }
    char dir[768];
    size_t dlen = (size_t)(slash - path);
    if (dlen == 0) {
        dir[0] = '/';
        dir[1] = '\0';
    } else if (dlen < sizeof(dir)) {
        memcpy(dir, path, dlen);
        dir[dlen] = '\0';
    } else {
        return -ENAMETOOLONG;
    }
    int dfd = open(dir, O_RDONLY);
    if (dfd < 0) {
        return -errno;
    }
    int rc = 0;
    if (fsync(dfd) != 0) {
        int err = errno;
        if (err != EINVAL && err != ENOTSUP
#ifdef EOPNOTSUPP
            && err != EOPNOTSUPP
#endif
        ) {
            rc = -err;
        }
    }
    if (close(dfd) != 0 && rc == 0) {
        rc = -errno;
    }
    return rc;
}

int bgm4_atomic_write_file(const char *path, const void *data, size_t len, mode_t mode) {
    if (!path || path[0] != '/' || (!data && len > 0)) {
        return -EINVAL;
    }
    char tmp_path[768];
    int fd = -1;
    for (int attempt = 0; attempt < 64; attempt++) {
        uint64_t seq = atomic_fetch_add_explicit(&g_tmp_seq, 1ULL, memory_order_relaxed) + 1ULL;
        struct timespec ts = {0, 0};
        (void)clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t z = ((uint64_t)ts.tv_sec << 32) ^ (uint64_t)ts.tv_nsec ^
                     (uint64_t)getpid() ^ (uint64_t)(uintptr_t)path ^ seq;
        z += 0x9E3779B97F4A7C15ULL;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        z ^= (z >> 31);
        uint32_t suffix = (uint32_t)(z ^ (z >> 32));
        int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld.%llu.%08x",
                         path, (long)getpid(), (unsigned long long)seq,
                         (unsigned int)suffix);
        if (n < 0 || (size_t)n >= sizeof(tmp_path)) {
            return -ENAMETOOLONG;
        }

        fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, mode);
        if (fd >= 0) {
            break;
        }
        if (errno != EEXIST) {
            return -errno;
        }
    }
    if (fd < 0) {
        return -EEXIST;
    }

    const unsigned char *p = (const unsigned char *)data;
    size_t written = 0;
    while (written < len) {
        ssize_t w = write(fd, p + written, len - written);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            int err = -errno;
            close(fd);
            unlink(tmp_path);
            return err;
        }
        if (w == 0) {
            close(fd);
            unlink(tmp_path);
            return -EIO;
        }
        written += (size_t)w;
    }

    if (fsync(fd) != 0) {
        int err = -errno;
        close(fd);
        unlink(tmp_path);
        return err;
    }
    if (close(fd) != 0) {
        int err = -errno;
        unlink(tmp_path);
        return err;
    }
    if (rename(tmp_path, path) != 0) {
        int err = -errno;
        unlink(tmp_path);
        return err;
    }
    return fsync_parent_dir(path);
}

int bgm4_read_file_bounded(const char *path, size_t max_bytes, char **out_buf, size_t *out_len) {
    if (!path || path[0] != '/' || !out_buf) {
        return -EINVAL;
    }
    *out_buf = NULL;
    if (out_len) {
        *out_len = 0;
    }

    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        return -errno;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int err = -errno;
        close(fd);
        return err;
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        return -EINVAL;
    }
    if (st.st_size < 0 || (uint64_t)st.st_size > (uint64_t)max_bytes) {
        close(fd);
        return -EFBIG;
    }

    size_t sz = (size_t)st.st_size;
    char *buf = (char *)malloc(sz + 1U);
    if (!buf) {
        close(fd);
        return -ENOMEM;
    }

    size_t total = 0;
    while (total < sz) {
        ssize_t r = read(fd, buf + total, sz - total);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            int err = -errno;
            free(buf);
            close(fd);
            return err;
        }
        if (r == 0) {
            break;
        }
        total += (size_t)r;
    }
    close(fd);
    buf[total] = '\0';
    *out_buf = buf;
    if (out_len) {
        *out_len = total;
    }
    return 0;
}
