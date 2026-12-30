#ifndef BGM4_SUBSONIC_AUTH_H
#define BGM4_SUBSONIC_AUTH_H

#include "common/ipc_schema.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void bgm4_secure_zero(void *ptr, size_t len);
void bgm4_md5_hex(const uint8_t *data, size_t len, char out_hex[33]);
int bgm4_url_encode(const char *in, char *out, size_t out_sz);
int bgm4_subsonic_build_url(const bgm4_config_t *cfg, const char *endpoint,
                            const char *extra_params, char *out_url, size_t out_sz);

#ifdef __cplusplus
}
#endif

#endif /* BGM4_SUBSONIC_AUTH_H */
