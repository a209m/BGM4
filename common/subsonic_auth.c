#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include "common/subsonic_auth.h"
#include "common/ps4_runtime_hygiene.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#ifdef __ORBIS__
/* OpenOrbis v0.5.4 <orbis/Random.h> declares untyped void sceRandomGetRandomNumber(). */
#include <stddef.h>
extern int32_t sceRandomGetRandomNumber(void *buf, size_t size);
#endif
#if defined(__linux__) && !defined(__ORBIS__)
#include <sys/random.h>
#endif

void bgm4_secure_zero(void *ptr, size_t len) {
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (len-- > 0) {
        *p++ = 0;
    }
}

/* ---- Pure C11 RFC 1321 MD5 ---- */

static uint32_t md5_rotl(uint32_t x, uint32_t n) {
    return (x << n) | (x >> (32U - n));
}

static uint32_t md5_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void md5_put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void md5_transform(uint32_t state[4], const uint8_t block[64]) {
    static const uint32_t k[64] = {
        0xd76aa478U, 0xe8c7b756U, 0x242070dbU, 0xc1bdceeeU,
        0xf57c0fafU, 0x4787c62aU, 0xa8304613U, 0xfd469501U,
        0x698098d8U, 0x8b44f7afU, 0xffff5bb1U, 0x895cd7beU,
        0x6b901122U, 0xfd987193U, 0xa679438eU, 0x49b40821U,
        0xf61e2562U, 0xc040b340U, 0x265e5a51U, 0xe9b6c7aaU,
        0xd62f105dU, 0x02441453U, 0xd8a1e681U, 0xe7d3fbc8U,
        0x21e1cde6U, 0xc33707d6U, 0xf4d50d87U, 0x455a14edU,
        0xa9e3e905U, 0xfcefa3f8U, 0x676f02d9U, 0x8d2a4c8aU,
        0xfffa3942U, 0x8771f681U, 0x6d9d6122U, 0xfde5380cU,
        0xa4beea44U, 0x4bdecfa9U, 0xf6bb4b60U, 0xbebfbc70U,
        0x289b7ec6U, 0xeaa127faU, 0xd4ef3085U, 0x04881d05U,
        0xd9d4d039U, 0xe6db99e5U, 0x1fa27cf8U, 0xc4ac5665U,
        0xf4292244U, 0x432aff97U, 0xab9423a7U, 0xfc93a039U,
        0x655b59c3U, 0x8f0ccc92U, 0xffeff47dU, 0x85845dd1U,
        0x6fa87e4fU, 0xfe2ce6e0U, 0xa3014314U, 0x4e0811a1U,
        0xf7537e82U, 0xbd3af235U, 0x2ad7d2bbU, 0xeb86d391U
    };
    static const uint32_t s[64] = {
        7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
        5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
        4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
        6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21
    };

    uint32_t m[16];
    for (uint32_t i = 0; i < 16U; i++) {
        m[i] = md5_le32(block + i * 4U);
    }

    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];

    for (uint32_t i = 0; i < 64U; i++) {
        uint32_t f, g;
        if (i < 16U) {
            f = (b & c) | ((~b) & d);
            g = i;
        } else if (i < 32U) {
            f = (d & b) | ((~d) & c);
            g = (5U * i + 1U) & 15U;
        } else if (i < 48U) {
            f = b ^ c ^ d;
            g = (3U * i + 5U) & 15U;
        } else {
            f = c ^ (b | (~d));
            g = (7U * i) & 15U;
        }
        uint32_t tmp = d;
        d = c;
        c = b;
        b = b + md5_rotl(a + f + k[i] + m[g], s[i]);
        a = tmp;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
}

void bgm4_md5_hex(const uint8_t *data, size_t len, char out_hex[33]) {
    if (!out_hex) {
        return;
    }
    uint32_t state[4] = {
        0x67452301U, 0xefcdab89U, 0x98badcfeU, 0x10325476U
    };
    uint8_t buf[64];
    size_t pos = 0;

    if (data && len > 0) {
        while (pos + 64U <= len) {
            md5_transform(state, data + pos);
            pos += 64U;
        }
    }

    size_t rem = (data && len > pos) ? (len - pos) : 0U;
    memset(buf, 0, sizeof(buf));
    if (rem > 0) {
        memcpy(buf, data + pos, rem);
    }
    buf[rem] = 0x80U;
    if (rem >= 56U) {
        md5_transform(state, buf);
        memset(buf, 0, sizeof(buf));
    }

    uint64_t bit_len = (uint64_t)len * 8U;
    md5_put_le32(buf + 56, (uint32_t)(bit_len & 0xFFFFFFFFU));
    md5_put_le32(buf + 60, (uint32_t)(bit_len >> 32));
    md5_transform(state, buf);

    uint8_t digest[16];
    for (uint32_t i = 0; i < 4U; i++) {
        md5_put_le32(digest + i * 4U, state[i]);
    }
    static const char k_hex[] = "0123456789abcdef";
    for (uint32_t i = 0; i < 16U; i++) {
        out_hex[i * 2U] = k_hex[(digest[i] >> 4) & 0x0FU];
        out_hex[i * 2U + 1U] = k_hex[digest[i] & 0x0FU];
    }
    out_hex[32] = '\0';
    bgm4_secure_zero(buf, sizeof(buf));
    bgm4_secure_zero(digest, sizeof(digest));
}

/* ---- URL encoding & OpenSubsonic salted token signing ---- */

static int is_rfc3986_unreserved(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') ||
           c == '-' || c == '_' || c == '.' || c == '~';
}

int bgm4_url_encode(const char *in, char *out, size_t out_sz) {
    static const char k_hex[] = "0123456789ABCDEF";
    if (!in || !out || out_sz == 0) {
        return -EINVAL;
    }
    size_t j = 0;
    for (size_t i = 0; in[i] != '\0'; i++) {
        unsigned char c = (unsigned char)in[i];
        if (is_rfc3986_unreserved(c)) {
            if (j + 1U >= out_sz) {
                out[j] = '\0';
                return -ENOSPC;
            }
            out[j++] = (char)c;
        } else {
            if (j + 3U >= out_sz) {
                out[j] = '\0';
                return -ENOSPC;
            }
            out[j++] = '%';
            out[j++] = k_hex[(c >> 4) & 0x0FU];
            out[j++] = k_hex[c & 0x0FU];
        }
    }
    out[j] = '\0';
    return 0;
}

static int generate_salt_hex(char out_hex[13]) {
    static const char k_hex[] = "0123456789abcdef";
    uint8_t rnd[6];
    size_t got = 0;

#ifdef __ORBIS__
    int rc = sceRandomGetRandomNumber(rnd, sizeof(rnd));
    if (rc == 0) {
        got = sizeof(rnd);
    }
#endif
#if defined(__linux__) && !defined(__ORBIS__)
    while (got < sizeof(rnd)) {
        ssize_t n = getrandom(rnd + got, sizeof(rnd) - got, 0);
        if (n > 0) {
            got += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
#endif
    if (got < sizeof(rnd)) {
        int fd = open("/dev/urandom", O_RDONLY);
        if (fd >= 0) {
            while (got < sizeof(rnd)) {
                ssize_t n = read(fd, rnd + got, sizeof(rnd) - got);
                if (n > 0) {
                    got += (size_t)n;
                } else if (n < 0 && errno == EINTR) {
                    continue;
                } else {
                    break;
                }
            }
            close(fd);
        }
    }
    if (got < sizeof(rnd)) {
        bgm4_log(BGM4_LOG_ERROR, "subsonic_auth: CSPRNG unavailable for salt generation");
        bgm4_secure_zero(rnd, sizeof(rnd));
        return -EIO;
    }

    for (size_t i = 0; i < sizeof(rnd); i++) {
        out_hex[i * 2U] = k_hex[(rnd[i] >> 4) & 0x0FU];
        out_hex[i * 2U + 1U] = k_hex[rnd[i] & 0x0FU];
    }
    out_hex[12] = '\0';
    return 0;
}

static int is_http_url(const char *url) {
    return url && (strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0);
}

int bgm4_subsonic_build_url(const bgm4_config_t *cfg, const char *endpoint,
                            const char *extra_params, char *out_url, size_t out_sz) {
    if (!cfg || !endpoint || !endpoint[0] || !out_url || out_sz < 16U) {
        return -EINVAL;
    }
    if (!is_http_url(cfg->subsonic_url) || cfg->subsonic_user[0] == '\0') {
        out_url[0] = '\0';
        return -EINVAL;
    }

    char base[BGM4_MAX_URL_LEN];
    size_t blen = strnlen(cfg->subsonic_url, sizeof(base) - 1U);
    memcpy(base, cfg->subsonic_url, blen);
    while (blen > 0 && base[blen - 1U] == '/') {
        blen--;
    }
    base[blen] = '\0';

    while (*endpoint == '/') {
        endpoint++;
    }
    if (*endpoint == '\0') {
        out_url[0] = '\0';
        return -EINVAL;
    }

    char enc_user[BGM4_MAX_STR_LEN * 3U + 1U];
    int rc = bgm4_url_encode(cfg->subsonic_user, enc_user, sizeof(enc_user));
    if (rc != 0) {
        out_url[0] = '\0';
        return rc;
    }

    char salt[13];
    rc = generate_salt_hex(salt);
    if (rc != 0) {
        out_url[0] = '\0';
        return rc;
    }

    char token_in[BGM4_MAX_STR_LEN + 16U];
    size_t plen = strnlen(cfg->subsonic_pass, BGM4_MAX_STR_LEN - 1U);
    memcpy(token_in, cfg->subsonic_pass, plen);
    memcpy(token_in + plen, salt, 12U);
    token_in[plen + 12U] = '\0';

    char token_hex[33];
    bgm4_md5_hex((const uint8_t *)token_in, plen + 12U, token_hex);
    bgm4_secure_zero(token_in, sizeof(token_in));

    if (extra_params && extra_params[0] == '&') {
        extra_params++;
    }
    int n;
    if (extra_params && extra_params[0] != '\0') {
        n = snprintf(out_url, out_sz,
                     "%s/rest/%s?u=%s&t=%s&s=%s&v=1.16.1&c=BGM4&f=json&%s",
                     base, endpoint, enc_user, token_hex, salt, extra_params);
    } else {
        n = snprintf(out_url, out_sz,
                     "%s/rest/%s?u=%s&t=%s&s=%s&v=1.16.1&c=BGM4&f=json",
                     base, endpoint, enc_user, token_hex, salt);
    }
    bgm4_secure_zero(token_hex, sizeof(token_hex));
    bgm4_secure_zero(salt, sizeof(salt));

    if (n < 0 || (size_t)n >= out_sz) {
        out_url[0] = '\0';
        return -ENOSPC;
    }
    return 0;
}
