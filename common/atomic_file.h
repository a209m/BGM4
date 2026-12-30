#ifndef BGM4_ATOMIC_FILE_H
#define BGM4_ATOMIC_FILE_H

#include <stddef.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Atomically writes data to path via <path>.tmp.<pid>, fsync(), and rename(). */
int bgm4_atomic_write_file(const char *path, const void *data, size_t len, mode_t mode);

/* Reads up to max_bytes from path (O_NOFOLLOW) into a NUL-terminated malloc buffer. */
int bgm4_read_file_bounded(const char *path, size_t max_bytes, char **out_buf, size_t *out_len);

#ifdef __cplusplus
}
#endif

#endif /* BGM4_ATOMIC_FILE_H */
