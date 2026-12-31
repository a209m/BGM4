#define _POSIX_C_SOURCE 200809L

#include <stddef.h>
#include "app/app_internal.h"
#include "common/atomic_file.h"
#include "common/paths.h"
#include "common/ps4_runtime_hygiene.h"
#include "cJSON.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#ifndef ENODATA
#define ENODATA ENOENT
#endif

#define CLI_CMD_RING_CAP   16U
#define CLI_CMD_MAX_RETRIES 3U
#define CLI_IO_TIMEOUT_MS  5000
#define CLI_MAX_RESP_BYTES (BGM4_IPC_MAX_HEADER_BYTES + BGM4_IPC_MAX_BODY_BYTES + 1U)

typedef struct {
    char route[128];
    char *body;
    uint64_t config_post_seq;
    uint8_t retries;
} cli_cmd_t;

struct bgm4_ipc_client {
    char host[64];
    uint16_t port;
    pthread_mutex_t mu;
    char token[BGM4_MAX_STR_LEN];
    _Atomic int connected;
    _Atomic int stop_requested;
    _Atomic int refresh_library_req;
    _Atomic int config_dirty;

    int wake_pipe[2];
    int stop_pipe[2];
    pthread_mutex_t sync_mu;
    pthread_cond_t sync_cv;
    int active_sync_calls;
    pthread_t thread;
    int thread_started;

    _Atomic uint64_t queue_data_rev;
    _Atomic uint64_t library_data_rev;
    _Atomic uint64_t config_data_rev;
    _Atomic uint64_t config_post_enq_rev;
    _Atomic uint64_t config_post_done_rev;
    _Atomic uint64_t config_post_ack_rev;
    uint64_t config_post_err_seq;
    int config_post_err_http;
    char last_boot_id[BGM4_MAX_STR_LEN];
    int force_queue_sync;

    cli_cmd_t cmds[CLI_CMD_RING_CAP];
    uint32_t cmd_head;
    uint32_t cmd_tail;
    uint32_t cmd_count;

    bgm4_playback_state_t state;
    int has_state;
    bgm4_track_t *queue;
    uint32_t queue_count;
    uint64_t queue_rev;
    int has_queue;
    bgm4_track_t *library;
    uint32_t library_count;
    int has_library;
    bgm4_config_t *config;
    int has_config;
};

static uint64_t now_monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void copy_str(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t len = strnlen(src, dst_sz - 1U);
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static void json_copy_str(const cJSON *obj, const char *key, char *dst, size_t dst_sz) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(it) && it->valuestring) {
        copy_str(dst, dst_sz, it->valuestring);
    }
}

static int json_get_bool(const cJSON *obj, const char *key, int def_val) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsBool(it)) return cJSON_IsTrue(it) ? 1 : 0;
    if (cJSON_IsNumber(it) && isfinite(it->valuedouble)) return it->valuedouble != 0.0 ? 1 : 0;
    return def_val;
}

static int json_get_int(const cJSON *obj, const char *key, int def_val) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsNumber(it)) return def_val;
    double v = it->valuedouble;
    if (!isfinite(v) || v < (double)INT_MIN || v > (double)INT_MAX) return def_val;
    return (int)v;
}

static uint64_t json_get_u64(const cJSON *obj, const char *key, uint64_t def_val) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsNumber(it)) return def_val;
    double v = it->valuedouble;
    if (!isfinite(v) || v < 0.0 || v >= ldexp(1.0, 64)) return def_val;
    return (uint64_t)v;
}

static int check_schema_version(const cJSON *root) {
    const cJSON *sv = cJSON_GetObjectItemCaseSensitive(root, BGM4_JSON_SCHEMA_VERSION);
    if (!cJSON_IsNumber(sv) || !isfinite(sv->valuedouble)) return -EPROTO;
    if (sv->valuedouble != (double)BGM4_SCHEMA_VERSION) return -EPROTO;
    return 0;
}

static int has_bad_hdr_chars(const char *s, int reject_space) {
    if (!s) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        if (*p < 0x20U || *p == 0x7fU || (reject_space && *p == ' ')) {
            return 1;
        }
    }
    return 0;
}

static void write_pipe_byte(int fd) {
    if (fd >= 0) {
        char b = 1;
        ssize_t ignored = write(fd, &b, 1);
        (void)ignored;
    }
}

static int set_nonblock_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -errno;
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return -errno;
#ifdef FD_CLOEXEC
    int fdflags = fcntl(fd, F_GETFD, 0);
    if (fdflags >= 0) {
        (void)fcntl(fd, F_SETFD, fdflags | FD_CLOEXEC);
    }
#endif
    return 0;
}

static void wake_worker(bgm4_ipc_client_t *cli) {
    pthread_mutex_lock(&cli->sync_mu);
    if (cli->wake_pipe[1] >= 0 &&
        !atomic_load_explicit(&cli->stop_requested, memory_order_acquire)) {
        write_pipe_byte(cli->wake_pipe[1]);
    }
    pthread_mutex_unlock(&cli->sync_mu);
}

static void drain_wake_pipe(int fd) {
    char buf[64];
    while (read(fd, buf, sizeof(buf)) > 0) {
    }
}

static void reload_token(bgm4_ipc_client_t *cli, char out[BGM4_MAX_STR_LEN]) {
    char *buf = NULL;
    size_t len = 0;
    if (bgm4_read_file_bounded(BGM4_TOKEN_PATH, BGM4_MAX_STR_LEN - 1U, &buf, &len) == 0 && buf) {
        while (len > 0 && (buf[len - 1U] == '\n' || buf[len - 1U] == '\r' ||
                           buf[len - 1U] == ' ' || buf[len - 1U] == '\t')) {
            buf[--len] = '\0';
        }
        pthread_mutex_lock(&cli->mu);
        copy_str(cli->token, sizeof(cli->token), buf);
        copy_str(out, BGM4_MAX_STR_LEN, cli->token);
        pthread_mutex_unlock(&cli->mu);
        free(buf);
        return;
    }
    free(buf);
    pthread_mutex_lock(&cli->mu);
    copy_str(out, BGM4_MAX_STR_LEN, cli->token);
    pthread_mutex_unlock(&cli->mu);
}

static void get_cached_or_load_token(bgm4_ipc_client_t *cli, char out[BGM4_MAX_STR_LEN]) {
    pthread_mutex_lock(&cli->mu);
    int empty = (cli->token[0] == '\0');
    if (!empty) {
        copy_str(out, BGM4_MAX_STR_LEN, cli->token);
    }
    pthread_mutex_unlock(&cli->mu);
    if (empty) {
        reload_token(cli, out);
    }
}

static int remaining_ms(uint64_t deadline_ms) {
    uint64_t now = now_monotonic_ms();
    if (now >= deadline_ms) return 0;
    uint64_t diff = deadline_ms - now;
    return (diff > 60000ULL) ? 60000 : (int)diff;
}

static int poll_fd(const bgm4_ipc_client_t *cli, int fd, short events, int wake_fd,
                   uint64_t deadline_ms) {
    if (cli && atomic_load_explicit(&cli->stop_requested, memory_order_acquire)) {
        return -ECANCELED;
    }
    for (;;) {
        if (cli && atomic_load_explicit(&cli->stop_requested, memory_order_acquire)) {
            return -ECANCELED;
        }
        int timeout = remaining_ms(deadline_ms);
        if (timeout <= 0) return -ETIMEDOUT;
        struct pollfd pfds[2];
        nfds_t nfds = 1;
        pfds[0].fd = fd;
        pfds[0].events = events;
        pfds[0].revents = 0;
        if (wake_fd >= 0) {
            pfds[1].fd = wake_fd;
            pfds[1].events = POLLIN;
            pfds[1].revents = 0;
            nfds = 2;
        }
        int rc = poll(pfds, nfds, timeout);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (rc == 0) return -ETIMEDOUT;
        if (wake_fd >= 0 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            return -ECANCELED;
        }
        return 0;
    }
}

static const char *find_crlf(const char *buf, size_t len) {
    if (len < 2U) return NULL;
    for (size_t i = 0; i + 1U < len; i++) {
        if (buf[i] == '\r' && buf[i + 1U] == '\n') {
            return buf + i;
        }
    }
    return NULL;
}

static const char *find_crlf_crlf(const char *buf, size_t len) {
    if (len < 4U) return NULL;
    for (size_t i = 0; i + 3U < len; i++) {
        if (buf[i] == '\r' && buf[i + 1U] == '\n' &&
            buf[i + 2U] == '\r' && buf[i + 3U] == '\n') {
            return buf + i;
        }
    }
    return NULL;
}

static int parse_hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static int decode_chunked_body(const char *raw, size_t raw_len, int keep_body,
                               char **out_body, size_t *out_len) {
    if (out_body) *out_body = NULL;
    if (out_len) *out_len = 0;

    char *out = NULL;
    size_t cap = 0;
    size_t total = 0;
    size_t pos = 0;

    for (;;) {
        const char *crlf = find_crlf(raw + pos, raw_len - pos);
        if (!crlf) {
            free(out);
            return -EPROTO;
        }
        size_t line_len = (size_t)(crlf - (raw + pos));
        if (line_len == 0 || memchr(raw + pos, '\0', line_len) != NULL) {
            free(out);
            return -EPROTO;
        }
        uint64_t chunk_sz = 0;
        size_t i = 0;
        int saw_digit = 0;
        while (i < line_len && raw[pos + i] != ';') {
            int d = parse_hex_digit(raw[pos + i]);
            if (d < 0) {
                free(out);
                return -EPROTO;
            }
            if (chunk_sz > (UINT64_MAX - (uint64_t)d) / 16ULL) {
                free(out);
                return -EPROTO;
            }
            chunk_sz = chunk_sz * 16ULL + (uint64_t)d;
            saw_digit = 1;
            i++;
        }
        if (!saw_digit) {
            free(out);
            return -EPROTO;
        }
        pos += line_len + 2U;

        if (chunk_sz == 0) {
            if (raw_len - pos == 2U && raw[pos] == '\r' && raw[pos + 1U] == '\n') {
                pos += 2U;
                break;
            }
            int done = 0;
            while (pos < raw_len) {
                const char *tcrlf = find_crlf(raw + pos, raw_len - pos);
                if (!tcrlf) {
                    free(out);
                    return -EPROTO;
                }
                size_t tlen = (size_t)(tcrlf - (raw + pos));
                if (memchr(raw + pos, '\0', tlen) != NULL) {
                    free(out);
                    return -EPROTO;
                }
                pos += tlen + 2U;
                if (tlen == 0) {
                    done = (pos == raw_len);
                    break;
                }
            }
            if (!done) {
                free(out);
                return -EPROTO;
            }
            break;
        }

        if (chunk_sz > BGM4_IPC_MAX_BODY_BYTES ||
            (uint64_t)total > (uint64_t)BGM4_IPC_MAX_BODY_BYTES - chunk_sz) {
            free(out);
            return -EPROTO;
        }
        if (raw_len - pos < chunk_sz + 2U) {
            free(out);
            return -EPROTO;
        }
        if (raw[pos + chunk_sz] != '\r' || raw[pos + chunk_sz + 1U] != '\n') {
            free(out);
            return -EPROTO;
        }
        if (keep_body) {
            size_t need = total + (size_t)chunk_sz + 1U;
            if (need > cap) {
                size_t new_cap = (cap == 0) ? 4096U : cap;
                while (new_cap < need) {
                    if (new_cap >= BGM4_IPC_MAX_BODY_BYTES + 1U) {
                        new_cap = BGM4_IPC_MAX_BODY_BYTES + 1U;
                        break;
                    }
                    new_cap *= 2U;
                }
                if (new_cap < need) {
                    free(out);
                    return -EPROTO;
                }
                char *tmp = (char *)realloc(out, new_cap);
                if (!tmp) {
                    free(out);
                    return -ENOMEM;
                }
                out = tmp;
                cap = new_cap;
            }
            memcpy(out + total, raw + pos, (size_t)chunk_sz);
        }
        total += (size_t)chunk_sz;
        pos += (size_t)chunk_sz + 2U;
    }

    if (keep_body) {
        if (!out) {
            out = (char *)malloc(1U);
            if (!out) return -ENOMEM;
        }
        out[total] = '\0';
        *out_body = out;
        if (out_len) *out_len = total;
    }
    return 0;
}

static int validate_response_headers(const char *hdr, size_t hdr_len,
                                     int *out_has_cl, uint64_t *out_cl,
                                     int *out_has_te, int *out_is_chunked) {
    *out_has_cl = 0;
    *out_cl = 0;
    *out_has_te = 0;
    *out_is_chunked = 0;

    if (memchr(hdr, '\0', hdr_len) != NULL) return -EPROTO;
    const char *first_eol = find_crlf(hdr, hdr_len);
    if (!first_eol) return -EPROTO;

    size_t pos = (size_t)(first_eol - hdr) + 2U;
    while (pos < hdr_len) {
        const char *eol = find_crlf(hdr + pos, hdr_len - pos);
        if (!eol) return -EPROTO;
        size_t line_len = (size_t)(eol - (hdr + pos));
        if (line_len == 0) break;

        const char *line = hdr + pos;
        const char *colon = (const char *)memchr(line, ':', line_len);
        if (!colon) return -EPROTO;
        size_t name_len = (size_t)(colon - line);
        const char *val = colon + 1U;
        size_t vlen = line_len - name_len - 1U;
        while (vlen > 0 && (*val == ' ' || *val == '\t')) {
            val++;
            vlen--;
        }
        while (vlen > 0 && (val[vlen - 1U] == ' ' || val[vlen - 1U] == '\t')) {
            vlen--;
        }

        if (name_len == 14U && strncasecmp(line, "Content-Length", 14) == 0) {
            if (vlen == 0) return -EPROTO;
            uint64_t cl = 0;
            for (size_t i = 0; i < vlen; i++) {
                unsigned char c = (unsigned char)val[i];
                if (c < '0' || c > '9') return -EPROTO;
                uint64_t digit = (uint64_t)(c - '0');
                if (cl > (UINT64_MAX - digit) / 10ULL) return -EPROTO;
                cl = cl * 10ULL + digit;
            }
            if (*out_has_cl && cl != *out_cl) return -EPROTO;
            *out_has_cl = 1;
            *out_cl = cl;
        } else if (name_len == 17U && strncasecmp(line, "Transfer-Encoding", 17) == 0) {
            *out_has_te = 1;
            if (vlen == 7U && strncasecmp(val, "chunked", 7) == 0) {
                *out_is_chunked = 1;
            } else {
                return -EPROTO;
            }
        }

        pos += line_len + 2U;
    }

    if (*out_has_te && *out_has_cl) return -EPROTO;
    if (*out_has_te && !*out_is_chunked) return -EPROTO;
    return 0;
}

static int http_exchange(bgm4_ipc_client_t *cli, const char *method, const char *route,
                         const char *body, const char *token, int wake_fd, int timeout_ms,
                         int *out_status, char **out_body, size_t *out_len) {
    if (out_status) *out_status = 0;
    if (out_body) *out_body = NULL;
    if (out_len) *out_len = 0;
    if (!cli || !method || !route || route[0] != '/') return -EINVAL;
    if (atomic_load_explicit(&cli->stop_requested, memory_order_acquire)) return -ECANCELED;
    if (has_bad_hdr_chars(method, 1) || has_bad_hdr_chars(route, 1) ||
        has_bad_hdr_chars(cli->host, 1) || (token && has_bad_hdr_chars(token, 1))) {
        return -EINVAL;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(cli->port);
    if (strcasecmp(cli->host, "localhost") == 0) {
        (void)inet_pton(AF_INET, BGM4_IPC_HOST, &addr.sin_addr);
    } else if (inet_pton(AF_INET, cli->host, &addr.sin_addr) != 1) {
        return -EINVAL;
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    if (set_nonblock_cloexec(fd) != 0) {
        int err = -errno;
        close(fd);
        return err;
    }

    uint64_t deadline = now_monotonic_ms() + (uint64_t)timeout_ms;
    int crc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (crc < 0) {
        if (errno != EINPROGRESS) {
            int err = -errno;
            close(fd);
            return err;
        }
        int prc = poll_fd(cli, fd, POLLOUT, wake_fd, deadline);
        if (prc != 0) {
            close(fd);
            return prc;
        }
        int so_err = 0;
        socklen_t slen = sizeof(so_err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0) {
            int err = -errno;
            close(fd);
            return err;
        }
        if (so_err != 0) {
            close(fd);
            return -so_err;
        }
    }

    const char *payload = body ? body : "";
    size_t blen = strlen(payload);
    int is_post = (strcmp(method, "POST") == 0);
    size_t req_cap = blen + 512U + (token ? strlen(token) : 0U);
    char *req = (char *)malloc(req_cap);
    if (!req) {
        close(fd);
        return -ENOMEM;
    }

    int hlen = 0;
    if (is_post) {
        hlen = snprintf(req, req_cap,
                        "%s %s HTTP/1.1\r\n"
                        "Host: %s:%u\r\n"
                        "%s%s%s"
                        "Content-Type: application/json\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: close\r\n\r\n",
                        method, route, cli->host, (unsigned)cli->port,
                        (token && token[0] != '\0') ? BGM4_HDR_TOKEN ": " : "",
                        (token && token[0] != '\0') ? token : "",
                        (token && token[0] != '\0') ? "\r\n" : "",
                        blen);
    } else {
        hlen = snprintf(req, req_cap,
                        "%s %s HTTP/1.1\r\n"
                        "Host: %s:%u\r\n"
                        "%s%s%s"
                        "Connection: close\r\n\r\n",
                        method, route, cli->host, (unsigned)cli->port,
                        (token && token[0] != '\0') ? BGM4_HDR_TOKEN ": " : "",
                        (token && token[0] != '\0') ? token : "",
                        (token && token[0] != '\0') ? "\r\n" : "");
    }
    if (hlen < 0 || (size_t)hlen + (is_post ? blen : 0U) >= req_cap) {
        free(req);
        close(fd);
        return -EINVAL;
    }
    if (is_post && blen > 0) {
        memcpy(req + hlen, payload, blen);
    }
    size_t req_len = (size_t)hlen + (is_post ? blen : 0U);
    size_t sent = 0;
    while (sent < req_len) {
        if (atomic_load_explicit(&cli->stop_requested, memory_order_acquire)) {
            free(req);
            close(fd);
            return -ECANCELED;
        }
        ssize_t w = send(fd, req + sent, req_len - sent, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                int prc = poll_fd(cli, fd, POLLOUT, wake_fd, deadline);
                if (prc != 0) {
                    free(req);
                    close(fd);
                    return prc;
                }
                continue;
            }
            int err = -errno;
            free(req);
            close(fd);
            return err;
        }
        sent += (size_t)w;
    }
    free(req);

    size_t cap = 4096U;
    size_t total = 0;
    char *resp = (char *)malloc(cap);
    if (!resp) {
        close(fd);
        return -ENOMEM;
    }
    for (;;) {
        if (atomic_load_explicit(&cli->stop_requested, memory_order_acquire)) {
            free(resp);
            close(fd);
            return -ECANCELED;
        }
        if (total + 1U >= cap) {
            if (cap >= CLI_MAX_RESP_BYTES) {
                free(resp);
                close(fd);
                return -EFBIG;
            }
            size_t new_cap = cap * 2U;
            if (new_cap > CLI_MAX_RESP_BYTES) new_cap = CLI_MAX_RESP_BYTES;
            char *tmp = (char *)realloc(resp, new_cap);
            if (!tmp) {
                free(resp);
                close(fd);
                return -ENOMEM;
            }
            resp = tmp;
            cap = new_cap;
        }
        ssize_t r = recv(fd, resp + total, cap - total - 1U, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                int prc = poll_fd(cli, fd, POLLIN, wake_fd, deadline);
                if (prc != 0) {
                    free(resp);
                    close(fd);
                    return prc;
                }
                continue;
            }
            int err = -errno;
            free(resp);
            close(fd);
            return err;
        }
        if (r == 0) break;
        total += (size_t)r;
    }
    close(fd);
    resp[total] = '\0';

    const char *sep = find_crlf_crlf(resp, total);
    if (!sep) {
        free(resp);
        return -EPROTO;
    }
    size_t hdr_text_len = (size_t)(sep - resp);
    if (memchr(resp, '\0', hdr_text_len) != NULL) {
        free(resp);
        return -EPROTO;
    }
    int status = 0;
    if (sscanf(resp, "HTTP/%*d.%*d %d", &status) != 1 || status < 100 || status > 599) {
        free(resp);
        return -EPROTO;
    }

    int has_cl = 0;
    uint64_t content_length = 0;
    int has_te = 0;
    int is_chunked = 0;
    int hrc = validate_response_headers(resp, hdr_text_len + 2U, &has_cl, &content_length,
                                        &has_te, &is_chunked);
    if (hrc != 0) {
        free(resp);
        return hrc;
    }

    size_t hdr_len = hdr_text_len + 4U;
    size_t rblen = total - hdr_len;
    if (has_te && is_chunked) {
        char *decoded = NULL;
        size_t decoded_len = 0;
        int crc2 = decode_chunked_body(resp + hdr_len, rblen, out_body != NULL,
                                       out_body ? &decoded : NULL, &decoded_len);
        free(resp);
        if (crc2 != 0) {
            return crc2;
        }
        if (out_status) *out_status = status;
        if (out_body) *out_body = decoded;
        if (out_len) *out_len = decoded_len;
        return 0;
    }

    if (has_cl && (uint64_t)rblen != content_length) {
        free(resp);
        return -EPROTO;
    }
    if (rblen > BGM4_IPC_MAX_BODY_BYTES) {
        free(resp);
        return -EFBIG;
    }
    if (out_body) {
        char *rb = (char *)malloc(rblen + 1U);
        if (!rb) {
            free(resp);
            return -ENOMEM;
        }
        if (rblen > 0) memcpy(rb, resp + hdr_len, rblen);
        rb[rblen] = '\0';
        *out_body = rb;
        if (out_len) *out_len = rblen;
    }
    if (out_status) *out_status = status;
    free(resp);
    return 0;
}

static int http_exchange_auth(bgm4_ipc_client_t *cli, const char *method, const char *route,
                              const char *body, int wake_fd, int *out_status,
                              char **out_body, size_t *out_len) {
    char token[BGM4_MAX_STR_LEN] = { 0 };
    get_cached_or_load_token(cli, token);
    int status = 0;
    char *resp = NULL;
    size_t rlen = 0;
    int rc = http_exchange(cli, method, route, body, token, wake_fd, CLI_IO_TIMEOUT_MS,
                           &status, &resp, &rlen);
    if (rc == 0 && status == BGM4_HTTP_UNAUTHORIZED) {
        free(resp);
        resp = NULL;
        reload_token(cli, token);
        rc = http_exchange(cli, method, route, body, token, wake_fd, CLI_IO_TIMEOUT_MS,
                           &status, &resp, &rlen);
    }
    if (out_status) *out_status = status;
    if (out_body) *out_body = resp;
    else free(resp);
    if (out_len) *out_len = rlen;
    return rc;
}

static void parse_track_json(const cJSON *obj, bgm4_track_t *out) {
    memset(out, 0, sizeof(*out));
    if (!cJSON_IsObject(obj)) return;
    json_copy_str(obj, BGM4_JSON_TRACK_ID, out->id, sizeof(out->id));
    json_copy_str(obj, BGM4_JSON_TITLE, out->title, sizeof(out->title));
    json_copy_str(obj, BGM4_JSON_ARTIST, out->artist, sizeof(out->artist));
    json_copy_str(obj, BGM4_JSON_ALBUM, out->album, sizeof(out->album));
    json_copy_str(obj, BGM4_JSON_URL, out->url, sizeof(out->url));
    json_copy_str(obj, BGM4_JSON_LOCAL_PATH, out->local_path, sizeof(out->local_path));
    json_copy_str(obj, BGM4_JSON_ART_PATH, out->art_path, sizeof(out->art_path));
    out->source = (bgm4_source_type_t)json_get_int(obj, BGM4_JSON_SOURCE, BGM4_SOURCE_LOCAL);
    out->codec = (bgm4_audio_codec_t)json_get_int(obj, BGM4_JSON_CODEC, BGM4_CODEC_UNKNOWN);
    out->duration_ms = (uint32_t)json_get_u64(obj, BGM4_JSON_DURATION_MS, 0);
    out->size_bytes = json_get_u64(obj, BGM4_JSON_SIZE_BYTES, 0);
    out->cached = json_get_bool(obj, BGM4_JSON_CACHED, 0);
}

static int parse_state_json(const char *json, bgm4_playback_state_t *out) {
    cJSON *root = cJSON_Parse(json);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return -EPROTO;
    }
    if (check_schema_version(root) != 0) {
        cJSON_Delete(root);
        return -EPROTO;
    }
    memset(out, 0, sizeof(*out));
    out->schema_version = (uint32_t)BGM4_SCHEMA_VERSION;
    json_copy_str(root, BGM4_JSON_SERVER_BOOT_ID, out->server_boot_id,
                  sizeof(out->server_boot_id));
    out->state_rev = json_get_u64(root, BGM4_JSON_STATE_REV, 0);
    out->queue_rev = json_get_u64(root, BGM4_JSON_QUEUE_REV, 0);
    out->status = (bgm4_status_t)json_get_int(root, BGM4_JSON_STATUS, BGM4_STATUS_STOPPED);
    out->volume = json_get_int(root, BGM4_JSON_VOLUME, 100);
    out->shuffle = json_get_bool(root, BGM4_JSON_SHUFFLE, 0);
    out->repeat = (bgm4_repeat_mode_t)json_get_int(root, BGM4_JSON_REPEAT, BGM4_REPEAT_OFF);
    out->current_index = json_get_int(root, BGM4_JSON_CURRENT_INDEX, -1);
    out->position_ms = (uint32_t)json_get_u64(root, BGM4_JSON_POSITION_MS, 0);
    out->duration_ms = (uint32_t)json_get_u64(root, BGM4_JSON_DURATION_MS, 0);
    out->is_live = json_get_bool(root, BGM4_JSON_IS_LIVE, 0);
    out->queue_count = (uint32_t)json_get_u64(root, "queue_count", 0);
    json_copy_str(root, BGM4_JSON_ICY_TITLE, out->icy_title, sizeof(out->icy_title));
    json_copy_str(root, BGM4_JSON_LAST_ERROR, out->last_error, sizeof(out->last_error));
    const cJSON *np = cJSON_GetObjectItemCaseSensitive(root, BGM4_JSON_NOW_PLAYING);
    if (cJSON_IsObject(np)) {
        parse_track_json(np, &out->now_playing);
        out->has_now_playing = 1;
    }
    out->fw_patched = json_get_bool(root, BGM4_JSON_FW_PATCHED, 0);
    out->fw_version = (uint32_t)json_get_u64(root, BGM4_JSON_FW_VERSION, 0);
    out->music_core_ready = json_get_bool(root, BGM4_JSON_MUSIC_CORE_READY, 0);
    out->ram_used_bytes = json_get_u64(root, BGM4_JSON_RAM_USED_BYTES, 0);
    out->ram_peak_bytes = json_get_u64(root, BGM4_JSON_RAM_PEAK_BYTES, 0);
    out->ram_committed_bytes = json_get_u64(root, BGM4_JSON_RAM_COMMITTED_BYTES, 0);
    cJSON_Delete(root);
    return 0;
}

static int parse_tracks_json(const char *json, bgm4_track_t *out, uint32_t max_count,
                             uint32_t *out_count, uint64_t *out_rev) {
    cJSON *root = cJSON_Parse(json);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return -EPROTO;
    }
    if (check_schema_version(root) != 0) {
        cJSON_Delete(root);
        return -EPROTO;
    }
    if (out_rev) *out_rev = json_get_u64(root, BGM4_JSON_QUEUE_REV, 0);
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, BGM4_JSON_TRACKS);
    if (!cJSON_IsArray(arr)) {
        cJSON_Delete(root);
        return -EPROTO;
    }
    int n = cJSON_GetArraySize(arr);
    uint32_t count = 0;
    for (int i = 0; i < n && count < max_count; i++) {
        const cJSON *it = cJSON_GetArrayItem(arr, i);
        if (cJSON_IsObject(it)) {
            parse_track_json(it, &out[count++]);
        }
    }
    *out_count = count;
    cJSON_Delete(root);
    return 0;
}

static int parse_config_json(const char *json, bgm4_config_t *out) {
    cJSON *root = cJSON_Parse(json);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return -EPROTO;
    }
    if (check_schema_version(root) != 0) {
        cJSON_Delete(root);
        return -EPROTO;
    }
    memset(out, 0, sizeof(*out));
    json_copy_str(root, BGM4_JSON_SUBSONIC_URL, out->subsonic_url, sizeof(out->subsonic_url));
    json_copy_str(root, BGM4_JSON_SUBSONIC_USER, out->subsonic_user, sizeof(out->subsonic_user));
    out->has_password = json_get_bool(root, BGM4_JSON_HAS_PASSWORD, 0);

    const cJSON *stations = cJSON_GetObjectItemCaseSensitive(root, BGM4_JSON_RADIO_STATIONS);
    if (cJSON_IsArray(stations)) {
        int n = cJSON_GetArraySize(stations);
        for (int i = 0; i < n && out->station_count < BGM4_MAX_RADIO_STATIONS; i++) {
            const cJSON *it = cJSON_GetArrayItem(stations, i);
            if (!cJSON_IsObject(it)) continue;
            uint32_t idx = out->station_count++;
            json_copy_str(it, BGM4_JSON_NAME, out->stations[idx].name, sizeof(out->stations[idx].name));
            json_copy_str(it, BGM4_JSON_URL, out->stations[idx].url, sizeof(out->stations[idx].url));
        }
    }
    const cJSON *bookmarks = cJSON_GetObjectItemCaseSensitive(root, BGM4_JSON_BOOKMARKS);
    if (cJSON_IsArray(bookmarks)) {
        int n = cJSON_GetArraySize(bookmarks);
        for (int i = 0; i < n && out->bookmark_count < BGM4_MAX_BOOKMARKS; i++) {
            const cJSON *it = cJSON_GetArrayItem(bookmarks, i);
            if (!cJSON_IsObject(it)) continue;
            uint32_t idx = out->bookmark_count++;
            json_copy_str(it, BGM4_JSON_TRACK_ID, out->bookmarks[idx].track_id,
                          sizeof(out->bookmarks[idx].track_id));
            json_copy_str(it, BGM4_JSON_TITLE, out->bookmarks[idx].title,
                          sizeof(out->bookmarks[idx].title));
            out->bookmarks[idx].position_ms = (uint32_t)json_get_u64(it, BGM4_JSON_POSITION_MS, 0);
        }
    }
    const cJSON *pinned = cJSON_GetObjectItemCaseSensitive(root, BGM4_JSON_PINNED_PLAYLISTS);
    if (cJSON_IsArray(pinned)) {
        int n = cJSON_GetArraySize(pinned);
        for (int i = 0; i < n && out->pinned_count < BGM4_MAX_PINNED_PLAYLISTS; i++) {
            const cJSON *it = cJSON_GetArrayItem(pinned, i);
            if (!cJSON_IsObject(it)) continue;
            uint32_t idx = out->pinned_count++;
            json_copy_str(it, BGM4_JSON_PLAYLIST_ID, out->pinned[idx].id,
                          sizeof(out->pinned[idx].id));
            json_copy_str(it, BGM4_JSON_NAME, out->pinned[idx].name,
                          sizeof(out->pinned[idx].name));
        }
    }
    cJSON_Delete(root);
    return 0;
}

static int sync_internal(bgm4_ipc_client_t *cli, int wake_fd) {
    if (atomic_load_explicit(&cli->stop_requested, memory_order_acquire)) return -ECANCELED;
    int status = 0;
    char *resp = NULL;
    size_t rlen = 0;
    int rc = http_exchange_auth(cli, "GET", BGM4_ROUTE_STATE, NULL, wake_fd,
                                &status, &resp, &rlen);
    if (rc != 0 || status != BGM4_HTTP_OK || !resp) {
        free(resp);
        atomic_store(&cli->connected, 0);
        return (rc != 0) ? rc : (status == BGM4_HTTP_UNAUTHORIZED ? -EACCES : -EIO);
    }

    bgm4_playback_state_t *st = (bgm4_playback_state_t *)calloc(1, sizeof(*st));
    if (!st) {
        free(resp);
        return -ENOMEM;
    }
    rc = parse_state_json(resp, st);
    free(resp);
    if (rc != 0) {
        free(st);
        atomic_store(&cli->connected, 0);
        return rc;
    }

    int need_queue = 0;
    int need_config = 0;
    int force_resync = 0;
    pthread_mutex_lock(&cli->mu);
    if ((st->server_boot_id[0] != '\0' &&
         strcmp(st->server_boot_id, cli->last_boot_id) != 0) ||
        (cli->has_state && st->state_rev < cli->state.state_rev)) {
        force_resync = 1;
        cli->force_queue_sync = 1;
        atomic_store(&cli->config_dirty, 1);
        atomic_store(&cli->refresh_library_req, 1);
    }
    if (st->server_boot_id[0] != '\0') {
        copy_str(cli->last_boot_id, sizeof(cli->last_boot_id), st->server_boot_id);
    }
    need_queue = (cli->force_queue_sync || !cli->has_queue || cli->queue_rev != st->queue_rev);
    need_config = (force_resync || !cli->has_config || atomic_load(&cli->config_dirty));
    cli->state = *st;
    cli->has_state = 1;
    pthread_mutex_unlock(&cli->mu);
    free(st);

    if (need_queue) {
        resp = NULL;
        rc = http_exchange_auth(cli, "GET", BGM4_ROUTE_QUEUE, NULL, wake_fd,
                                &status, &resp, &rlen);
        if (rc != 0 || status != BGM4_HTTP_OK || !resp) {
            free(resp);
            atomic_store(&cli->connected, 0);
            return (rc != 0) ? rc : -EIO;
        }
        bgm4_track_t *tmp_q = (bgm4_track_t *)calloc(BGM4_QUEUE_MAX_TRACKS, sizeof(bgm4_track_t));
        if (!tmp_q) {
            free(resp);
            return -ENOMEM;
        }
        uint32_t qcount = 0;
        uint64_t qrev = 0;
        rc = parse_tracks_json(resp, tmp_q, BGM4_QUEUE_MAX_TRACKS, &qcount, &qrev);
        free(resp);
        if (rc != 0) {
            free(tmp_q);
            atomic_store(&cli->connected, 0);
            return rc;
        }
        pthread_mutex_lock(&cli->mu);
        if (qcount > 0) memcpy(cli->queue, tmp_q, (size_t)qcount * sizeof(bgm4_track_t));
        cli->queue_count = qcount;
        cli->queue_rev = qrev;
        cli->has_queue = 1;
        cli->force_queue_sync = 0;
        (void)atomic_fetch_add_explicit(&cli->queue_data_rev, 1ULL, memory_order_release);
        pthread_mutex_unlock(&cli->mu);
        free(tmp_q);
    }

    if (need_config) {
        uint64_t post_done = atomic_load_explicit(&cli->config_post_done_rev, memory_order_acquire);
        resp = NULL;
        if (http_exchange_auth(cli, "GET", BGM4_ROUTE_CONFIG, NULL, wake_fd,
                               &status, &resp, &rlen) == 0 &&
            status == BGM4_HTTP_OK && resp) {
            bgm4_config_t *tmp_cfg = (bgm4_config_t *)calloc(1, sizeof(*tmp_cfg));
            if (tmp_cfg && parse_config_json(resp, tmp_cfg) == 0) {
                pthread_mutex_lock(&cli->mu);
                *cli->config = *tmp_cfg;
                cli->has_config = 1;
                (void)atomic_fetch_add_explicit(&cli->config_data_rev, 1ULL, memory_order_release);
                pthread_mutex_unlock(&cli->mu);
                atomic_store_explicit(&cli->config_post_ack_rev, post_done, memory_order_release);
                atomic_store(&cli->config_dirty, 0);
            }
            free(tmp_cfg);
        }
        free(resp);
    }

    if (atomic_load(&cli->refresh_library_req)) {
        resp = NULL;
        if (http_exchange_auth(cli, "GET", BGM4_ROUTE_LIBRARY_LOCAL, NULL, wake_fd,
                               &status, &resp, &rlen) == 0 &&
            status == BGM4_HTTP_OK && resp) {
            bgm4_track_t *tmp_lib = (bgm4_track_t *)calloc(BGM4_QUEUE_MAX_TRACKS,
                                                           sizeof(bgm4_track_t));
            if (tmp_lib) {
                uint32_t lcount = 0;
                if (parse_tracks_json(resp, tmp_lib, BGM4_QUEUE_MAX_TRACKS, &lcount, NULL) == 0) {
                    pthread_mutex_lock(&cli->mu);
                    if (lcount > 0) {
                        memcpy(cli->library, tmp_lib, (size_t)lcount * sizeof(bgm4_track_t));
                    }
                    cli->library_count = lcount;
                    cli->has_library = 1;
                    (void)atomic_fetch_add_explicit(&cli->library_data_rev, 1ULL, memory_order_release);
                    pthread_mutex_unlock(&cli->mu);
                    atomic_store(&cli->refresh_library_req, 0);
                }
                free(tmp_lib);
            }
        }
        free(resp);
    }

    atomic_store(&cli->connected, 1);
    return 0;
}

static int drain_commands(bgm4_ipc_client_t *cli) {
    if (atomic_load_explicit(&cli->stop_requested, memory_order_acquire)) return -ECANCELED;
    for (;;) {
        if (atomic_load_explicit(&cli->stop_requested, memory_order_acquire)) return -ECANCELED;
        cli_cmd_t cmd;
        memset(&cmd, 0, sizeof(cmd));
        pthread_mutex_lock(&cli->mu);
        if (cli->cmd_count == 0) {
            pthread_mutex_unlock(&cli->mu);
            return 0;
        }
        cmd = cli->cmds[cli->cmd_tail];
        pthread_mutex_unlock(&cli->mu);

        int status = 0;
        int rc = http_exchange_auth(cli, "POST", cmd.route, cmd.body ? cmd.body : "{}",
                                    cli->stop_pipe[0], &status, NULL, NULL);
        if (rc != 0) {
            if (rc == -ECANCELED) {
                return rc;
            }
            /* Note: -EPROTO can result from a server-side close/truncated response; allow bounded retry. */
            int permanent = (rc == -EINVAL || rc == -EFBIG);
            pthread_mutex_lock(&cli->mu);
            if (!permanent && cli->cmds[cli->cmd_tail].retries < CLI_CMD_MAX_RETRIES) {
                cli->cmds[cli->cmd_tail].retries++;
                pthread_mutex_unlock(&cli->mu);
                atomic_store(&cli->connected, 0);
                return rc;
            }
            if (permanent && strcmp(cmd.route, BGM4_ROUTE_CONFIG) == 0 &&
                cmd.config_post_seq > 0U) {
                cli->config_post_err_seq = cmd.config_post_seq;
                cli->config_post_err_http = (rc == -EFBIG) ? 413 : 400;
            }
            cli->cmds[cli->cmd_tail].route[0] = '\0';
            cli->cmds[cli->cmd_tail].body = NULL;
            cli->cmds[cli->cmd_tail].config_post_seq = 0U;
            cli->cmds[cli->cmd_tail].retries = 0U;
            cli->cmd_tail = (cli->cmd_tail + 1U) % CLI_CMD_RING_CAP;
            cli->cmd_count--;
            pthread_mutex_unlock(&cli->mu);
            free(cmd.body);
            continue;
        }

        int is_config = (strcmp(cmd.route, BGM4_ROUTE_CONFIG) == 0);
        pthread_mutex_lock(&cli->mu);
        if (is_config && cmd.config_post_seq > 0U) {
            if (status >= 200 && status < 300) {
                if (cli->config_post_err_seq <= cmd.config_post_seq) {
                    cli->config_post_err_http = 0;
                }
            } else if (status >= 400 && status < 500) {
                cli->config_post_err_seq = cmd.config_post_seq;
                cli->config_post_err_http = status;
            }
        }
        cli->cmds[cli->cmd_tail].route[0] = '\0';
        cli->cmds[cli->cmd_tail].body = NULL;
        cli->cmds[cli->cmd_tail].config_post_seq = 0U;
        cli->cmds[cli->cmd_tail].retries = 0U;
        cli->cmd_tail = (cli->cmd_tail + 1U) % CLI_CMD_RING_CAP;
        cli->cmd_count--;
        pthread_mutex_unlock(&cli->mu);

        if (status >= 200 && status < 300 && is_config) {
            if (cmd.config_post_seq > 0U) {
                atomic_store_explicit(&cli->config_post_done_rev, cmd.config_post_seq,
                                      memory_order_release);
            }
            atomic_store(&cli->config_dirty, 1);
        }
        free(cmd.body);
    }
}

static void *ipc_client_thread(void *arg) {
    bgm4_ipc_client_t *cli = (bgm4_ipc_client_t *)arg;
    int backoff_ms = 250;
    char tok_tmp[BGM4_MAX_STR_LEN];
    reload_token(cli, tok_tmp);

    while (!atomic_load_explicit(&cli->stop_requested, memory_order_acquire)) {
        /* wake_pipe only wakes idle poll() for queued UI POSTs; stop_pipe aborts in-flight HTTP. */
        int cmd_rc = drain_commands(cli);
        int sync_rc = (cmd_rc == 0) ? sync_internal(cli, cli->stop_pipe[0]) : cmd_rc;
        if (atomic_load_explicit(&cli->stop_requested, memory_order_acquire)) break;

        int wait_ms = 250;
        if (sync_rc == 0) {
            backoff_ms = 250;
            wait_ms = 250;
        } else {
            reload_token(cli, tok_tmp);
            wait_ms = backoff_ms;
            if (backoff_ms < 2000) {
                backoff_ms *= 2;
                if (backoff_ms > 2000) backoff_ms = 2000;
            }
        }

        struct pollfd pfd;
        pfd.fd = cli->wake_pipe[0];
        pfd.events = POLLIN;
        pfd.revents = 0;
        int prc = poll(&pfd, 1, wait_ms);
        if (prc > 0 && (pfd.revents & POLLIN)) {
            drain_wake_pipe(cli->wake_pipe[0]);
        }
    }
    return NULL;
}

bgm4_ipc_client_t *ipc_client_create(const char *host, uint16_t port) {
    bgm4_ipc_client_t *cli = (bgm4_ipc_client_t *)calloc(1, sizeof(*cli));
    if (!cli) return NULL;
    const char *eff_host = (host && host[0] != '\0') ? host : BGM4_IPC_HOST;
    if (strcasecmp(eff_host, "localhost") == 0) {
        eff_host = BGM4_IPC_HOST;
    }
    copy_str(cli->host, sizeof(cli->host), eff_host);
    cli->port = (port != 0) ? port : BGM4_IPC_PORT;
    cli->wake_pipe[0] = -1;
    cli->wake_pipe[1] = -1;
    cli->stop_pipe[0] = -1;
    cli->stop_pipe[1] = -1;
    atomic_store(&cli->connected, 0);
    atomic_store(&cli->stop_requested, 0);
    atomic_store(&cli->refresh_library_req, 0);
    atomic_store(&cli->config_dirty, 0);
    atomic_store(&cli->queue_data_rev, 0);
    atomic_store(&cli->library_data_rev, 0);
    atomic_store(&cli->config_data_rev, 0);
    cli->state.current_index = -1;

    cli->queue = (bgm4_track_t *)calloc(BGM4_QUEUE_MAX_TRACKS, sizeof(bgm4_track_t));
    cli->library = (bgm4_track_t *)calloc(BGM4_QUEUE_MAX_TRACKS, sizeof(bgm4_track_t));
    cli->config = (bgm4_config_t *)calloc(1, sizeof(bgm4_config_t));
    if (!cli->queue || !cli->library || !cli->config) {
        free(cli->queue);
        free(cli->library);
        free(cli->config);
        free(cli);
        return NULL;
    }
    if (pthread_mutex_init(&cli->mu, NULL) != 0) {
        free(cli->queue);
        free(cli->library);
        free(cli->config);
        free(cli);
        return NULL;
    }
    if (pthread_mutex_init(&cli->sync_mu, NULL) != 0) {
        pthread_mutex_destroy(&cli->mu);
        free(cli->queue);
        free(cli->library);
        free(cli->config);
        free(cli);
        return NULL;
    }
    if (pthread_cond_init(&cli->sync_cv, NULL) != 0) {
        pthread_mutex_destroy(&cli->sync_mu);
        pthread_mutex_destroy(&cli->mu);
        free(cli->queue);
        free(cli->library);
        free(cli->config);
        free(cli);
        return NULL;
    }
    return cli;
}

int ipc_client_start(bgm4_ipc_client_t *cli) {
    if (!cli) return -EINVAL;
    pthread_mutex_lock(&cli->sync_mu);
    if (cli->thread_started) {
        pthread_mutex_unlock(&cli->sync_mu);
        return 0;
    }
    if (pipe(cli->wake_pipe) != 0) {
        int err = -errno;
        pthread_mutex_unlock(&cli->sync_mu);
        return err;
    }
    if (set_nonblock_cloexec(cli->wake_pipe[0]) != 0 ||
        set_nonblock_cloexec(cli->wake_pipe[1]) != 0) {
        int err = -errno;
        close(cli->wake_pipe[0]);
        close(cli->wake_pipe[1]);
        cli->wake_pipe[0] = cli->wake_pipe[1] = -1;
        pthread_mutex_unlock(&cli->sync_mu);
        return err;
    }
    if (pipe(cli->stop_pipe) != 0) {
        int err = -errno;
        close(cli->wake_pipe[0]);
        close(cli->wake_pipe[1]);
        cli->wake_pipe[0] = cli->wake_pipe[1] = -1;
        pthread_mutex_unlock(&cli->sync_mu);
        return err;
    }
    if (set_nonblock_cloexec(cli->stop_pipe[0]) != 0 ||
        set_nonblock_cloexec(cli->stop_pipe[1]) != 0) {
        int err = -errno;
        close(cli->stop_pipe[0]);
        close(cli->stop_pipe[1]);
        close(cli->wake_pipe[0]);
        close(cli->wake_pipe[1]);
        cli->stop_pipe[0] = cli->stop_pipe[1] = -1;
        cli->wake_pipe[0] = cli->wake_pipe[1] = -1;
        pthread_mutex_unlock(&cli->sync_mu);
        return err;
    }
    atomic_store_explicit(&cli->stop_requested, 0, memory_order_release);
    int rc = bgm4_thread_spawn(&cli->thread, BGM4_DEFAULT_THREAD_STACK,
                               "bgm4_ipc_cli", ipc_client_thread, cli);
    if (rc != 0) {
        close(cli->stop_pipe[0]);
        close(cli->stop_pipe[1]);
        close(cli->wake_pipe[0]);
        close(cli->wake_pipe[1]);
        cli->stop_pipe[0] = cli->stop_pipe[1] = -1;
        cli->wake_pipe[0] = cli->wake_pipe[1] = -1;
        pthread_mutex_unlock(&cli->sync_mu);
        return rc;
    }
    cli->thread_started = 1;
    pthread_mutex_unlock(&cli->sync_mu);
    return 0;
}

void ipc_client_stop(bgm4_ipc_client_t *cli) {
    if (!cli) return;
    pthread_mutex_lock(&cli->sync_mu);
    atomic_store_explicit(&cli->stop_requested, 1, memory_order_release);
    write_pipe_byte(cli->stop_pipe[1]);
    write_pipe_byte(cli->wake_pipe[1]);
    int join_thread = cli->thread_started;
    pthread_t th = cli->thread;
    cli->thread_started = 0;
    pthread_mutex_unlock(&cli->sync_mu);

    if (join_thread) {
        (void)pthread_join(th, NULL);
    }

    pthread_mutex_lock(&cli->sync_mu);
    while (cli->active_sync_calls > 0) {
        pthread_cond_wait(&cli->sync_cv, &cli->sync_mu);
    }
    if (cli->stop_pipe[0] >= 0) {
        close(cli->stop_pipe[0]);
        cli->stop_pipe[0] = -1;
    }
    if (cli->stop_pipe[1] >= 0) {
        close(cli->stop_pipe[1]);
        cli->stop_pipe[1] = -1;
    }
    if (cli->wake_pipe[0] >= 0) {
        close(cli->wake_pipe[0]);
        cli->wake_pipe[0] = -1;
    }
    if (cli->wake_pipe[1] >= 0) {
        close(cli->wake_pipe[1]);
        cli->wake_pipe[1] = -1;
    }
    pthread_mutex_unlock(&cli->sync_mu);
}

void ipc_client_destroy(bgm4_ipc_client_t *cli) {
    if (!cli) return;
    ipc_client_stop(cli);
    for (uint32_t i = 0; i < CLI_CMD_RING_CAP; i++) {
        free(cli->cmds[i].body);
    }
    pthread_cond_destroy(&cli->sync_cv);
    pthread_mutex_destroy(&cli->sync_mu);
    pthread_mutex_destroy(&cli->mu);
    free(cli->queue);
    free(cli->library);
    free(cli->config);
    free(cli);
}

int ipc_client_is_connected(const bgm4_ipc_client_t *cli) {
    if (!cli) return 0;
    return atomic_load(&cli->connected);
}

int ipc_client_get_state(bgm4_ipc_client_t *cli, bgm4_playback_state_t *out) {
    if (!cli || !out) return -EINVAL;
    pthread_mutex_lock(&cli->mu);
    if (!cli->has_state) {
        pthread_mutex_unlock(&cli->mu);
        return -ENODATA;
    }
    *out = cli->state;
    pthread_mutex_unlock(&cli->mu);
    return 0;
}

int ipc_client_get_queue(bgm4_ipc_client_t *cli, bgm4_track_t *out, uint32_t max_count,
                         uint32_t *out_count, uint64_t *out_rev) {
    if (!cli || !out || !out_count) return -EINVAL;
    pthread_mutex_lock(&cli->mu);
    if (!cli->has_queue) {
        pthread_mutex_unlock(&cli->mu);
        return -ENODATA;
    }
    uint32_t n = (cli->queue_count < max_count) ? cli->queue_count : max_count;
    if (n > 0) memcpy(out, cli->queue, (size_t)n * sizeof(bgm4_track_t));
    *out_count = n;
    if (out_rev) *out_rev = cli->queue_rev;
    pthread_mutex_unlock(&cli->mu);
    return 0;
}

int ipc_client_get_local_library(bgm4_ipc_client_t *cli, bgm4_track_t *out, uint32_t max_count,
                                 uint32_t *out_count) {
    if (!cli || !out || !out_count) return -EINVAL;
    pthread_mutex_lock(&cli->mu);
    if (!cli->has_library) {
        pthread_mutex_unlock(&cli->mu);
        return -ENODATA;
    }
    uint32_t n = (cli->library_count < max_count) ? cli->library_count : max_count;
    if (n > 0) memcpy(out, cli->library, (size_t)n * sizeof(bgm4_track_t));
    *out_count = n;
    pthread_mutex_unlock(&cli->mu);
    return 0;
}

int ipc_client_get_config(bgm4_ipc_client_t *cli, bgm4_config_t *out) {
    if (!cli || !out) return -EINVAL;
    pthread_mutex_lock(&cli->mu);
    if (!cli->has_config) {
        pthread_mutex_unlock(&cli->mu);
        return -ENODATA;
    }
    *out = *cli->config;
    pthread_mutex_unlock(&cli->mu);
    return 0;
}

uint64_t ipc_client_get_queue_rev(const bgm4_ipc_client_t *cli) {
    if (!cli) return 0;
    return atomic_load_explicit(&cli->queue_data_rev, memory_order_acquire);
}

uint64_t ipc_client_get_library_rev(const bgm4_ipc_client_t *cli) {
    if (!cli) return 0;
    return atomic_load_explicit(&cli->library_data_rev, memory_order_acquire);
}

uint64_t ipc_client_get_config_rev(const bgm4_ipc_client_t *cli) {
    if (!cli) return 0;
    return atomic_load_explicit(&cli->config_data_rev, memory_order_acquire);
}

uint64_t ipc_client_get_config_post_enq_rev(const bgm4_ipc_client_t *cli) {
    if (!cli) return 0;
    return atomic_load_explicit(&cli->config_post_enq_rev, memory_order_acquire);
}

uint64_t ipc_client_get_config_post_ack_rev(const bgm4_ipc_client_t *cli) {
    if (!cli) return 0;
    return atomic_load_explicit(&cli->config_post_ack_rev, memory_order_acquire);
}

int ipc_client_get_config_post_error(bgm4_ipc_client_t *cli, uint64_t min_seq,
                                     int *out_http_status) {
    if (!cli || min_seq == 0U) return 0;
    int found = 0;
    int status = 0;
    pthread_mutex_lock(&cli->mu);
    if (cli->config_post_err_seq >= min_seq &&
        cli->config_post_err_http >= 400 &&
        cli->config_post_err_http < 500) {
        found = 1;
        status = cli->config_post_err_http;
    }
    pthread_mutex_unlock(&cli->mu);
    if (found && out_http_status) {
        *out_http_status = status;
    }
    return found;
}

int ipc_client_has_pending_config_post(bgm4_ipc_client_t *cli) {
    if (!cli) return 0;
    int pending = 0;
    pthread_mutex_lock(&cli->mu);
    for (uint32_t i = 0U; i < cli->cmd_count; i++) {
        uint32_t idx = (cli->cmd_tail + i) % CLI_CMD_RING_CAP;
        if (cli->cmds[idx].config_post_seq > 0U) {
            pending = 1;
            break;
        }
    }
    pthread_mutex_unlock(&cli->mu);
    return pending;
}

static char *maybe_inject_expected_track_id(bgm4_ipc_client_t *cli, const char *route,
                                            const char *json_body) {
    if (strcmp(route, BGM4_ROUTE_SEEK) != 0) return NULL;
    char cur_id[BGM4_MAX_STR_LEN] = { 0 };
    pthread_mutex_lock(&cli->mu);
    if (cli->has_state && cli->state.has_now_playing &&
        cli->state.now_playing.id[0] != '\0') {
        copy_str(cur_id, sizeof(cur_id), cli->state.now_playing.id);
    }
    pthread_mutex_unlock(&cli->mu);
    if (cur_id[0] == '\0') return NULL;

    cJSON *root = cJSON_Parse(json_body ? json_body : "{}");
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return NULL;
    }
    if (cJSON_GetObjectItemCaseSensitive(root, BGM4_JSON_EXPECTED_TRACK_ID) != NULL) {
        cJSON_Delete(root);
        return NULL;
    }
    if (!cJSON_AddStringToObject(root, BGM4_JSON_EXPECTED_TRACK_ID, cur_id)) {
        cJSON_Delete(root);
        return NULL;
    }
    char *printed = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!printed) return NULL;
    size_t len = strlen(printed);
    char *dup = (char *)malloc(len + 1U);
    if (dup) memcpy(dup, printed, len + 1U);
    cJSON_free(printed);
    return dup;
}

int ipc_client_post_action(bgm4_ipc_client_t *cli, const char *route, const char *json_body) {
    if (!cli || !route || route[0] != '/' || has_bad_hdr_chars(route, 1)) return -EINVAL;
    if (strnlen(route, sizeof(cli->cmds[0].route)) >= sizeof(cli->cmds[0].route)) return -EINVAL;
    const char *src = json_body ? json_body : "{}";
    char *injected = maybe_inject_expected_track_id(cli, route, src);
    const char *effective = injected ? injected : src;
    size_t blen = strlen(effective);
    if (blen > BGM4_IPC_MAX_BODY_BYTES) {
        free(injected);
        return -EFBIG;
    }
    char *copy = injected;
    if (!copy) {
        copy = (char *)malloc(blen + 1U);
        if (!copy) return -ENOMEM;
        memcpy(copy, effective, blen + 1U);
    }

    pthread_mutex_lock(&cli->mu);
    if (cli->cmd_count >= CLI_CMD_RING_CAP) {
        pthread_mutex_unlock(&cli->mu);
        free(copy);
        return -ENOSPC;
    }
    cli_cmd_t *slot = &cli->cmds[cli->cmd_head];
    copy_str(slot->route, sizeof(slot->route), route);
    slot->body = copy;
    slot->config_post_seq = (strcmp(route, BGM4_ROUTE_CONFIG) == 0)
        ? (atomic_fetch_add_explicit(&cli->config_post_enq_rev, 1ULL, memory_order_acq_rel) + 1ULL)
        : 0ULL;
    slot->retries = 0U;
    cli->cmd_head = (cli->cmd_head + 1U) % CLI_CMD_RING_CAP;
    cli->cmd_count++;
    pthread_mutex_unlock(&cli->mu);

    wake_worker(cli);
    return 0;
}

int ipc_client_request_refresh_library(bgm4_ipc_client_t *cli) {
    if (!cli) return -EINVAL;
    atomic_store(&cli->refresh_library_req, 1);
    wake_worker(cli);
    return 0;
}

int ipc_client_sync_once(bgm4_ipc_client_t *cli) {
    if (!cli) return -EINVAL;
    pthread_mutex_lock(&cli->sync_mu);
    if (atomic_load_explicit(&cli->stop_requested, memory_order_acquire)) {
        pthread_mutex_unlock(&cli->sync_mu);
        return -ECANCELED;
    }
    cli->active_sync_calls++;
    int stop_fd = cli->stop_pipe[0];
    pthread_mutex_unlock(&cli->sync_mu);

    int rc = sync_internal(cli, stop_fd);

    pthread_mutex_lock(&cli->sync_mu);
    cli->active_sync_calls--;
    if (cli->active_sync_calls == 0) {
        pthread_cond_broadcast(&cli->sync_cv);
    }
    pthread_mutex_unlock(&cli->sync_mu);
    return rc;
}

int ipc_client_post_sync(bgm4_ipc_client_t *cli, const char *route, const char *json_body,
                         int *out_http_code) {
    if (!cli || !route || route[0] != '/' || has_bad_hdr_chars(route, 1)) return -EINVAL;
    const char *src = json_body ? json_body : "{}";
    char *injected = maybe_inject_expected_track_id(cli, route, src);
    const char *effective = injected ? injected : src;
    if (strlen(effective) > BGM4_IPC_MAX_BODY_BYTES) {
        free(injected);
        return -EFBIG;
    }
    pthread_mutex_lock(&cli->sync_mu);
    if (atomic_load_explicit(&cli->stop_requested, memory_order_acquire)) {
        pthread_mutex_unlock(&cli->sync_mu);
        free(injected);
        return -ECANCELED;
    }
    cli->active_sync_calls++;
    int stop_fd = cli->stop_pipe[0];
    pthread_mutex_unlock(&cli->sync_mu);

    int status = 0;
    int rc = http_exchange_auth(cli, "POST", route, effective,
                                stop_fd, &status, NULL, NULL);

    pthread_mutex_lock(&cli->sync_mu);
    cli->active_sync_calls--;
    if (cli->active_sync_calls == 0) {
        pthread_cond_broadcast(&cli->sync_cv);
    }
    pthread_mutex_unlock(&cli->sync_mu);

    free(injected);
    if (out_http_code) *out_http_code = status;
    if (rc != 0) return rc;
    if (status >= 200 && status < 300) {
        if (strcmp(route, BGM4_ROUTE_CONFIG) == 0) {
            atomic_store(&cli->config_dirty, 1);
        }
        return 0;
    }
    if (status == BGM4_HTTP_CONFLICT) return -EAGAIN;
    if (status == BGM4_HTTP_PAYLOAD_TOO_LARGE) return -EMSGSIZE;
    if (status == BGM4_HTTP_UNAUTHORIZED || status == BGM4_HTTP_FORBIDDEN) return -EACCES;
    if (status == BGM4_HTTP_BAD_REQUEST) return -EINVAL;
    return -EIO;
}
