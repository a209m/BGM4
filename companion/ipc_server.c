#define _POSIX_C_SOURCE 200809L

#include "companion/companion_internal.h"
#include "common/paths.h"
#include "common/subsonic_auth.h"
#include "cJSON.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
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

#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif

#define IPC_FLUSH_INTERVAL_MS        500U
#define IPC_POLL_TIMEOUT_MS          250
#define IPC_TOTAL_REQUEST_TIMEOUT_MS 15000ULL
#define BGM4_BROWSE_MAX_TRACKS       256U
#define BGM4_IPC_MAX_TOTAL_RESP_BYTES (2U * 1024U * 1024U)

typedef enum {
    SLOT_RECV_HDR = 0,
    SLOT_RECV_BODY = 1,
    SLOT_SEND = 2,
    SLOT_WAIT_BROWSE = 3
} ipc_slot_state_t;

typedef struct {
    int fd;
    ipc_slot_state_t state;
    uint64_t last_active_ms;
    uint64_t req_start_ms;
    uint64_t browse_gen;
    char hdr_buf[BGM4_IPC_MAX_HEADER_BYTES + 1U];
    size_t hdr_len;
    size_t content_length;
    char *body_buf;
    int body_used_flex;
    size_t body_alloc_bytes;
    size_t body_len;
    char method[16];
    char target[512];
    char *resp_buf;
    int resp_used_flex;
    size_t resp_alloc_bytes;
    size_t resp_len;
    size_t resp_sent;
} ipc_client_slot_t;

struct bgm4_ipc_server {
    bgm4_daemon_ctx_t *ctx;
    uint16_t req_port;
    _Atomic uint16_t bound_port;
    char token[BGM4_MAX_STR_LEN];
    int listen_fd;
    int wake_pipe[2];
    pthread_t thread;
    int thread_started;
    _Atomic int stop_requested;
    pthread_mutex_t join_mu;
    pthread_cond_t join_cv;
    int thread_done;
    size_t total_body_bytes;
    size_t total_resp_bytes;
    uint64_t peak_ram_bytes;
    /* Single-slot async browse worker keeps T4 non-blocking. */
    pthread_t browse_thread;
    int browse_thread_started;
    int browse_thread_done;
    pthread_mutex_t browse_mu;
    pthread_cond_t browse_cv;
    int browse_busy;
    int browse_has_req;
    int browse_slot_idx;
    uint64_t browse_gen;
    uint64_t browse_gen_seq;
    char browse_mode[BGM4_MAX_STR_LEN];
    char browse_query[BGM4_MAX_STR_LEN];
    char browse_playlist_id[BGM4_MAX_STR_LEN];
    int browse_done;
    int browse_rc;
    bgm4_track_t *browse_tracks;
    int browse_tracks_used_flex;
    uint32_t browse_count;
    ipc_client_slot_t slots[BGM4_IPC_MAX_CLIENTS];
};

static void *ipc_calloc(size_t count, size_t size, int *out_used_flex) {
    if (bgm4_flex_heap_is_ready()) {
        void *p = bgm4_heap_calloc(count, size);
        if (out_used_flex) {
            *out_used_flex = (p != NULL) ? 1 : 0;
        }
        return p;
    }
    if (count != 0U && size > SIZE_MAX / count) {
        if (out_used_flex) {
            *out_used_flex = 0;
        }
        return NULL;
    }
    size_t total = count * size;
    void *p = bgm4_tracked_alloc(total);
    if (p) {
        memset(p, 0, total);
    }
    if (out_used_flex) {
        *out_used_flex = (p != NULL) ? 2 : 0;
    }
    return p;
}

static void ipc_free(void *ptr, int alloc_mode) {
    if (!ptr) {
        return;
    }
    if (alloc_mode == 1) {
        bgm4_heap_free(ptr);
    } else if (alloc_mode == 2) {
        bgm4_tracked_free(ptr);
    } else {
        free(ptr);
    }
}

#if !defined(__ORBIS__) && defined(__linux__)
static uint64_t proc_rss_bytes(void) {
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f) {
        return 0;
    }
    unsigned long total_pages = 0;
    unsigned long rss_pages = 0;
    int ok = (fscanf(f, "%lu %lu", &total_pages, &rss_pages) == 2);
    fclose(f);
    if (!ok) {
        return 0;
    }
    long page_sz = sysconf(_SC_PAGESIZE);
    if (page_sz <= 0) {
        return 0;
    }
    return (uint64_t)rss_pages * (uint64_t)page_sz;
}
#endif

static uint64_t now_monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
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

static int ct_token_eq(const char *provided, const char *expected) {
    if (!provided || !expected) return 0;
    size_t lp = strnlen(provided, BGM4_MAX_STR_LEN);
    size_t le = strnlen(expected, BGM4_MAX_STR_LEN);
    if (le == 0) return 0;
    unsigned int diff = (unsigned int)(lp ^ le);
    for (size_t i = 0; i < le; i++) {
        unsigned char cp = (i < lp) ? (unsigned char)provided[i] : 0U;
        diff |= (unsigned int)(cp ^ (unsigned char)expected[i]);
    }
    return diff == 0;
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
    if (cJSON_IsNumber(it)) return it->valuedouble != 0.0 ? 1 : 0;
    return def_val;
}

static int json_get_int(const cJSON *obj, const char *key, int def_val, int *present) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsNumber(it)) {
        double d = it->valuedouble;
        if (!isfinite(d) || d < (double)INT_MIN || d > (double)INT_MAX) {
            if (present) *present = 0;
            return def_val;
        }
        if (present) *present = 1;
        return (int)d;
    }
    if (present) *present = 0;
    return def_val;
}

static uint64_t json_get_u64(const cJSON *obj, const char *key, uint64_t def_val) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsNumber(it)) {
        double d = it->valuedouble;
        if (!isfinite(d) || d < 0.0 || d >= (double)UINT64_MAX) {
            return def_val;
        }
        return (uint64_t)d;
    }
    return def_val;
}

static int is_sensitive_param_prefix(const char *p) {
    static const char *const keys[] = {
        "t=", "s=", "p=", "salt=", "api_key=", "apikey=",
        "pass=", "password=", "token=", "auth="
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        size_t klen = strlen(keys[i]);
        if (strncasecmp(p, keys[i], klen) == 0) {
            return 1;
        }
    }
    return 0;
}

static int has_sensitive_query(const char *query) {
    const char *p = query;
    while (p && *p) {
        if (is_sensitive_param_prefix(p)) {
            return 1;
        }
        const char *sep = strpbrk(p, "&;");
        if (!sep) {
            break;
        }
        p = sep + 1;
    }
    return 0;
}

static void redact_url_for_ipc(const bgm4_track_t *t, char *out, size_t out_sz) {
    if (!out || out_sz == 0) {
        return;
    }
    if (!t || t->url[0] == '\0') {
        out[0] = '\0';
        return;
    }
    const char *url = t->url;
    const char *q = strchr(url, '?');
    const char *h = strchr(url, '#');
    const char *cut = NULL;
    if (t->source == BGM4_SOURCE_SUBSONIC) {
        cut = q;
        if (h && (!cut || h < cut)) {
            cut = h;
        }
    } else if (q && has_sensitive_query(q + 1)) {
        cut = (h && h < q) ? h : q;
    } else if (h && has_sensitive_query(h + 1)) {
        cut = h;
    }
    const char *end = cut ? cut : (url + strlen(url));

    const char *auth_start = NULL;
    const char *scheme_sep = strstr(url, "://");
    if (scheme_sep && scheme_sep + 3 <= end) {
        auth_start = scheme_sep + 3;
    } else if (url[0] == '/' && url[1] == '/') {
        auth_start = url + 2;
    }

    const char *at = NULL;
    if (auth_start && auth_start < end) {
        const char *auth_end = auth_start;
        while (auth_end < end && *auth_end != '/' && *auth_end != '?' && *auth_end != '#') {
            if (*auth_end == '@') {
                at = auth_end;
            }
            auth_end++;
        }
    }

    if (at) {
        size_t prefix_len = (size_t)(auth_start - url);
        if (prefix_len >= out_sz) {
            prefix_len = out_sz - 1U;
        }
        if (out != url && prefix_len > 0) {
            memcpy(out, url, prefix_len);
        }
        size_t rest_len = (size_t)(end - (at + 1));
        size_t avail = (out_sz - 1U) - prefix_len;
        if (rest_len > avail) {
            rest_len = avail;
        }
        if (rest_len > 0) {
            memmove(out + prefix_len, at + 1, rest_len);
        }
        out[prefix_len + rest_len] = '\0';
        return;
    }

    size_t len = (size_t)(end - url);
    if (len >= out_sz) {
        len = out_sz - 1U;
    }
    if (out != url && len > 0) {
        memcpy(out, url, len);
    }
    out[len] = '\0';
}

static const char *http_reason(int code) {
    switch (code) {
    case BGM4_HTTP_OK: return "OK";
    case BGM4_HTTP_BAD_REQUEST: return "Bad Request";
    case BGM4_HTTP_UNAUTHORIZED: return "Unauthorized";
    case BGM4_HTTP_FORBIDDEN: return "Forbidden";
    case BGM4_HTTP_NOT_FOUND: return "Not Found";
    case BGM4_HTTP_METHOD_NOT_ALLOWED: return "Method Not Allowed";
    case BGM4_HTTP_CONFLICT: return "Conflict";
    case BGM4_HTTP_PAYLOAD_TOO_LARGE: return "Payload Too Large";
    case BGM4_HTTP_SERVICE_UNAVAILABLE: return "Service Unavailable";
    default: return "Internal Server Error";
    }
}

static void slot_free_body(bgm4_ipc_server_t *srv, ipc_client_slot_t *s) {
    if (srv && s->body_alloc_bytes > 0) {
        if (srv->total_body_bytes >= s->body_alloc_bytes) {
            srv->total_body_bytes -= s->body_alloc_bytes;
        } else {
            srv->total_body_bytes = 0;
        }
    }
    if (s->body_buf && s->body_alloc_bytes > 0 && strcmp(s->target, BGM4_ROUTE_CONFIG) == 0) {
        bgm4_secure_zero(s->body_buf, s->body_alloc_bytes);
    }
    ipc_free(s->body_buf, s->body_used_flex);
    s->body_buf = NULL;
    s->body_used_flex = 0;
    s->body_alloc_bytes = 0;
    s->body_len = 0;
}

static void slot_free_resp(bgm4_ipc_server_t *srv, ipc_client_slot_t *s) {
    if (srv && s->resp_alloc_bytes > 0) {
        if (srv->total_resp_bytes >= s->resp_alloc_bytes) {
            srv->total_resp_bytes -= s->resp_alloc_bytes;
        } else {
            srv->total_resp_bytes = 0;
        }
    }
    ipc_free(s->resp_buf, s->resp_used_flex);
    s->resp_buf = NULL;
    s->resp_used_flex = 0;
    s->resp_alloc_bytes = 0;
    s->resp_len = 0;
    s->resp_sent = 0;
}

static void slot_reset_srv(bgm4_ipc_server_t *srv, ipc_client_slot_t *s) {
    if (s->fd >= 0) {
        close(s->fd);
        s->fd = -1;
    }
    slot_free_body(srv, s);
    slot_free_resp(srv, s);
    s->hdr_len = 0;
    s->content_length = 0;
    s->browse_gen = 0;
    s->method[0] = '\0';
    s->target[0] = '\0';
    s->state = SLOT_RECV_HDR;
    s->last_active_ms = 0;
    s->req_start_ms = 0;
}


static size_t ipc_remaining_budget(const bgm4_ipc_server_t *srv) {
    if (!srv || srv->total_body_bytes >= BGM4_IPC_MAX_TOTAL_RESP_BYTES ||
        srv->total_resp_bytes >= BGM4_IPC_MAX_TOTAL_RESP_BYTES - srv->total_body_bytes) {
        return 0U;
    }
    return BGM4_IPC_MAX_TOTAL_RESP_BYTES - srv->total_body_bytes - srv->total_resp_bytes;
}

static int ipc_budget_allows(const bgm4_ipc_server_t *srv, size_t len) {
    if (!srv) {
        return 0;
    }
    if (srv->total_body_bytes >= BGM4_IPC_MAX_TOTAL_RESP_BYTES ||
        srv->total_resp_bytes > BGM4_IPC_MAX_TOTAL_RESP_BYTES - srv->total_body_bytes ||
        len > BGM4_IPC_MAX_TOTAL_RESP_BYTES - srv->total_body_bytes - srv->total_resp_bytes) {
        return 0;
    }
    return 1;
}

static int slot_set_response(bgm4_ipc_server_t *srv, ipc_client_slot_t *s,
                             int code, const char *json_body) {
    const char *body = json_body ? json_body : "{}";
    size_t blen = strlen(body);
    if (blen > SIZE_MAX - 256U) {
        slot_reset_srv(srv, s);
        return -EOVERFLOW;
    }
    size_t cap = blen + 256U;
    slot_free_resp(srv, s);
    if (srv && !ipc_budget_allows(srv, cap)) {
        slot_reset_srv(srv, s);
        return -ENOSPC;
    }
    char *buf = (char *)bgm4_tracked_alloc(cap);
    if (!buf) {
        slot_reset_srv(srv, s);
        return -ENOMEM;
    }
    int hlen = snprintf(buf, cap,
                        "HTTP/1.1 %d %s\r\n"
                        "Content-Type: application/json\r\n"
                        "Content-Length: %zu\r\n"
                        "Cache-Control: no-store\r\n"
                        "Connection: close\r\n\r\n",
                        code, http_reason(code), blen);
    if (hlen < 0 || (size_t)hlen + blen >= cap) {
        bgm4_tracked_free(buf);
        slot_reset_srv(srv, s);
        return -ENOMEM;
    }
    memcpy(buf + hlen, body, blen);
    s->resp_buf = buf;
    s->resp_used_flex = 2;
    s->resp_alloc_bytes = cap;
    if (srv) {
        srv->total_resp_bytes += cap;
    }
    s->resp_len = (size_t)hlen + blen;
    s->resp_sent = 0;
    s->state = SLOT_SEND;
    return 0;
}

static void slot_attach_response(bgm4_ipc_server_t *srv, ipc_client_slot_t *s,
                                 char *buf, size_t len, int used_flex) {
    slot_free_resp(srv, s);
    s->resp_buf = buf;
    s->resp_used_flex = used_flex;
    s->resp_alloc_bytes = len;
    if (srv) {
        srv->total_resp_bytes += len;
    }
    s->resp_len = len;
    s->resp_sent = 0;
    s->state = SLOT_SEND;
}

static int slot_send_json_obj(bgm4_ipc_server_t *srv, ipc_client_slot_t *s,
                              int code, cJSON *obj) {
    char *txt = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!txt) {
        return slot_set_response(srv, s, BGM4_HTTP_INTERNAL_ERROR,
                                 "{\"schema_version\":1,\"ok\":false,\"error\":\"oom\"}");
    }
    int rc = slot_set_response(srv, s, code, txt);
    cJSON_free(txt);
    return rc;
}

static int slot_send_error(bgm4_ipc_server_t *srv, ipc_client_slot_t *s,
                           int code, const char *msg) {
    cJSON *obj = cJSON_CreateObject();
    if (!obj) {
        return slot_set_response(srv, s, code, "{\"schema_version\":1,\"ok\":false}");
    }
    cJSON_AddNumberToObject(obj, BGM4_JSON_SCHEMA_VERSION, BGM4_SCHEMA_VERSION);
    cJSON_AddBoolToObject(obj, BGM4_JSON_OK, 0);
    cJSON_AddStringToObject(obj, BGM4_JSON_ERROR, msg ? msg : http_reason(code));
    return slot_send_json_obj(srv, s, code, obj);
}

static int slot_send_ok(bgm4_ipc_server_t *srv, ipc_client_slot_t *s) {
    return slot_set_response(srv, s, BGM4_HTTP_OK, "{\"schema_version\":1,\"ok\":true}");
}

static cJSON *track_to_json(const bgm4_track_t *t) {
    cJSON *obj = cJSON_CreateObject();
    if (!obj) return NULL;
    char safe_url[BGM4_MAX_URL_LEN];
    redact_url_for_ipc(t, safe_url, sizeof(safe_url));
    cJSON_AddStringToObject(obj, BGM4_JSON_TRACK_ID, t->id);
    cJSON_AddNumberToObject(obj, BGM4_JSON_SOURCE, (double)t->source);
    cJSON_AddNumberToObject(obj, BGM4_JSON_CODEC, (double)t->codec);
    cJSON_AddStringToObject(obj, BGM4_JSON_TITLE, t->title);
    cJSON_AddStringToObject(obj, BGM4_JSON_ARTIST, t->artist);
    cJSON_AddStringToObject(obj, BGM4_JSON_ALBUM, t->album);
    cJSON_AddStringToObject(obj, BGM4_JSON_URL, safe_url);
    cJSON_AddStringToObject(obj, BGM4_JSON_LOCAL_PATH, t->local_path);
    cJSON_AddStringToObject(obj, BGM4_JSON_ART_PATH, t->art_path);
    cJSON_AddNumberToObject(obj, BGM4_JSON_DURATION_MS, (double)t->duration_ms);
    cJSON_AddNumberToObject(obj, BGM4_JSON_SIZE_BYTES, (double)t->size_bytes);
    cJSON_AddBoolToObject(obj, BGM4_JSON_CACHED, t->cached != 0);
    return obj;
}

static int json_get_enum_in_range(const cJSON *obj, const char *key,
                                 int min_val, int max_val, int def_val, int *out) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!it) {
        *out = def_val;
        return 0;
    }
    if (!cJSON_IsNumber(it) || !isfinite(it->valuedouble)) {
        return -EINVAL;
    }
    double d = it->valuedouble;
    if (d < (double)min_val || d > (double)max_val || (double)(int)d != d) {
        return -EINVAL;
    }
    *out = (int)d;
    return 0;
}

static int track_from_json(const cJSON *obj, bgm4_track_t *out) {
    if (!cJSON_IsObject(obj) || !out) return -EINVAL;
    memset(out, 0, sizeof(*out));
    json_copy_str(obj, BGM4_JSON_TRACK_ID, out->id, sizeof(out->id));
    json_copy_str(obj, BGM4_JSON_TITLE, out->title, sizeof(out->title));
    json_copy_str(obj, BGM4_JSON_ARTIST, out->artist, sizeof(out->artist));
    json_copy_str(obj, BGM4_JSON_ALBUM, out->album, sizeof(out->album));
    json_copy_str(obj, BGM4_JSON_URL, out->url, sizeof(out->url));
    json_copy_str(obj, BGM4_JSON_LOCAL_PATH, out->local_path, sizeof(out->local_path));
    json_copy_str(obj, BGM4_JSON_ART_PATH, out->art_path, sizeof(out->art_path));
    int src = BGM4_SOURCE_LOCAL;
    if (json_get_enum_in_range(obj, BGM4_JSON_SOURCE,
                               BGM4_SOURCE_LOCAL, BGM4_SOURCE_ICY,
                               BGM4_SOURCE_LOCAL, &src) != 0) {
        return -EINVAL;
    }
    out->source = (bgm4_source_type_t)src;
    int codec = BGM4_CODEC_UNKNOWN;
    if (json_get_enum_in_range(obj, BGM4_JSON_CODEC,
                               BGM4_CODEC_UNKNOWN, BGM4_CODEC_VORBIS,
                               BGM4_CODEC_UNKNOWN, &codec) != 0) {
        return -EINVAL;
    }
    out->codec = (bgm4_audio_codec_t)codec;
    uint64_t dur = json_get_u64(obj, BGM4_JSON_DURATION_MS, 0);
    out->duration_ms = (dur > (uint64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)dur;
    out->size_bytes = json_get_u64(obj, BGM4_JSON_SIZE_BYTES, 0);
    out->cached = json_get_bool(obj, BGM4_JSON_CACHED, 0);
    if (out->local_path[0] != '\0' && !bgm4_path_is_allowed(out->local_path)) {
        return -EACCES;
    }
    if (out->art_path[0] != '\0' && !bgm4_path_is_allowed(out->art_path)) {
        return -EACCES;
    }
    return 0;
}

static int send_tracks_response(bgm4_ipc_server_t *srv, ipc_client_slot_t *s,
                                const bgm4_track_t *tracks,
                                uint32_t count, int include_rev, uint64_t queue_rev,
                                const char *server_boot_id) {
    size_t rem_budget = ipc_remaining_budget(srv);
    if (rem_budget == 0U) {
        return slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "response budget busy");
    }
    char *resp = NULL;
    size_t resp_len = 0;
    int used_flex = 0;
    int rc = bgm4_serialize_tracks_http_response(tracks, count, server_boot_id, include_rev,
                                                 queue_rev, rem_budget,
                                                 &resp, &resp_len, &used_flex);
    if (rc != 0 || !resp) {
        if (rc == -EFBIG) {
            return slot_send_error(srv, s, BGM4_HTTP_PAYLOAD_TOO_LARGE, "response too large");
        }
        if (rc == -ENOSPC) {
            return slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "response budget busy");
        }
        return slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "oom");
    }
    if (!ipc_budget_allows(srv, resp_len)) {
        ipc_free(resp, used_flex);
        return slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "response budget busy");
    }
    slot_attach_response(srv, s, resp, resp_len, used_flex);
    return 0;
}

static int is_allowed_host(const char *host, uint16_t port) {
    if (!host || host[0] == '\0') return 0;
    /* Pin Host strictly to bound 127.0.0.1:<port> (reject bare Host/localhost/suffix spoofs). */
    char expected[48];
    snprintf(expected, sizeof(expected), "127.0.0.1:%u", (unsigned)port);
    return strcasecmp(host, expected) == 0;
}

static int parse_content_length(const char *val, size_t *out) {
    if (!val || val[0] == '\0') return -EINVAL;
    size_t acc = 0;
    for (const char *p = val; *p != '\0'; p++) {
        if (!isdigit((unsigned char)*p)) return -EINVAL;
        size_t d = (size_t)(*p - '0');
        if (acc > (SIZE_MAX - d) / 10U) return -EOVERFLOW;
        acc = acc * 10U + d;
    }
    *out = acc;
    return 0;
}

static char *trim_ows(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
    return s;
}

static int is_route_token_exempt_get(const char *target) {
    return strcmp(target, BGM4_ROUTE_HEALTH) == 0;
}

static int is_route_config(const char *target) {
    return strcmp(target, BGM4_ROUTE_CONFIG) == 0;
}

static cJSON *parse_json_body(ipc_client_slot_t *s, int allow_empty) {
    if (!s->body_buf || s->body_len == 0) {
        return allow_empty ? cJSON_CreateObject() : NULL;
    }
    if (memchr(s->body_buf, '\0', s->body_len) != NULL) {
        return NULL;
    }
    const char *end = NULL;
    cJSON *root = cJSON_ParseWithOpts(s->body_buf, &end, 1);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

static int check_request_preconditions(bgm4_ipc_server_t *srv, bgm4_queue_state_t *qs,
                                       const cJSON *body, ipc_client_slot_t *s) {
    if (!body) {
        return 0;
    }
    const cJSON *sv = cJSON_GetObjectItemCaseSensitive(body, BGM4_JSON_SCHEMA_VERSION);
    if (sv) {
        if (!cJSON_IsNumber(sv) || !isfinite(sv->valuedouble) ||
            sv->valuedouble != (double)BGM4_SCHEMA_VERSION) {
            slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "unsupported schema_version");
            return -EINVAL;
        }
    }
    const cJSON *bid = cJSON_GetObjectItemCaseSensitive(body, BGM4_JSON_SERVER_BOOT_ID);
    const cJSON *srev = cJSON_GetObjectItemCaseSensitive(body, BGM4_JSON_STATE_REV);
    const cJSON *qrev = cJSON_GetObjectItemCaseSensitive(body, BGM4_JSON_QUEUE_REV);
    if (!bid && !srev && !qrev) {
        return 0;
    }
    if (!qs && srv && srv->ctx) {
        qs = bgm4_daemon_queue(srv->ctx);
    }
    if (!qs) {
        slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "daemon unavailable");
        return -ENOTCONN;
    }
    bgm4_playback_state_t *st = (bgm4_playback_state_t *)calloc(1, sizeof(*st));
    if (!st) {
        slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "oom");
        return -ENOMEM;
    }
    queue_state_get_snapshot(qs, st);
    if (bid) {
        if (!cJSON_IsString(bid) || !bid->valuestring ||
            strcmp(bid->valuestring, st->server_boot_id) != 0) {
            free(st);
            slot_send_error(srv, s, BGM4_HTTP_CONFLICT, "stale server_boot_id");
            return -EAGAIN;
        }
    }
    if (srev) {
        if (!cJSON_IsNumber(srev) || !isfinite(srev->valuedouble) ||
            srev->valuedouble < 0.0 || srev->valuedouble >= (double)UINT64_MAX ||
            (double)(uint64_t)srev->valuedouble != srev->valuedouble ||
            (uint64_t)srev->valuedouble != st->state_rev) {
            free(st);
            slot_send_error(srv, s, BGM4_HTTP_CONFLICT, "stale state_rev");
            return -EAGAIN;
        }
    }
    if (qrev) {
        if (!cJSON_IsNumber(qrev) || !isfinite(qrev->valuedouble) ||
            qrev->valuedouble < 0.0 || qrev->valuedouble >= (double)UINT64_MAX ||
            (double)(uint64_t)qrev->valuedouble != qrev->valuedouble ||
            (uint64_t)qrev->valuedouble != st->queue_rev) {
            free(st);
            slot_send_error(srv, s, BGM4_HTTP_CONFLICT, "stale queue_rev");
            return -EAGAIN;
        }
    }
    free(st);
    return 0;
}

static int check_empty_or_json_preconditions(bgm4_ipc_server_t *srv, ipc_client_slot_t *s) {
    if (s->body_len == 0) {
        return 0;
    }
    bgm4_queue_state_t *qs = srv->ctx ? bgm4_daemon_queue(srv->ctx) : NULL;
    cJSON *body = parse_json_body(s, 1);
    if (!body) {
        slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "invalid json");
        return -EINVAL;
    }
    int prc = check_request_preconditions(srv, qs, body, s);
    cJSON_Delete(body);
    return prc;
}

static int parse_track_array(const cJSON *arr, bgm4_track_t **out_tracks, uint32_t *out_count,
                             int *out_used_flex) {
    if (!cJSON_IsArray(arr)) return -EINVAL;
    int n = cJSON_GetArraySize(arr);
    if (n < 0) return -EINVAL;
    if (n > BGM4_QUEUE_MAX_TRACKS) return -EFBIG;
    if (n == 0) {
        *out_tracks = NULL;
        *out_count = 0;
        if (out_used_flex) *out_used_flex = 0;
        return 0;
    }
    int used_flex = 0;
    bgm4_track_t *tracks = (bgm4_track_t *)ipc_calloc((size_t)n, sizeof(bgm4_track_t), &used_flex);
    if (!tracks) return -ENOMEM;
    for (int i = 0; i < n; i++) {
        const cJSON *it = cJSON_GetArrayItem(arr, i);
        int rc = track_from_json(it, &tracks[i]);
        if (rc != 0) {
            ipc_free(tracks, used_flex);
            return rc;
        }
    }
    *out_tracks = tracks;
    *out_count = (uint32_t)n;
    if (out_used_flex) *out_used_flex = used_flex;
    return 0;
}

static void handle_get_health(bgm4_ipc_server_t *srv, ipc_client_slot_t *s) {
    bgm4_playback_state_t *st = (bgm4_playback_state_t *)calloc(1, sizeof(*st));
    if (!st) {
        slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "oom");
        return;
    }
    bgm4_queue_state_t *qs = srv->ctx ? bgm4_daemon_queue(srv->ctx) : NULL;
    if (qs) {
        queue_state_get_snapshot(qs, st);
    }
    bgm4_heap_stats_t hs;
    memset(&hs, 0, sizeof(hs));
    bgm4_heap_stats(&hs);
    uint64_t ipc_raw_bytes = (uint64_t)sizeof(*srv);
    for (int i = 0; i < BGM4_IPC_MAX_CLIENTS; i++) {
        if (srv->slots[i].fd >= 0 && srv->slots[i].resp_used_flex == 0 &&
            srv->slots[i].resp_len > 0) {
            uint64_t add = (uint64_t)srv->slots[i].resp_len;
            ipc_raw_bytes = (add > UINT64_MAX - ipc_raw_bytes)
                            ? UINT64_MAX : (ipc_raw_bytes + add);
        }
    }
    uint64_t ram_used = (hs.used_bytes > st->ram_used_bytes) ? hs.used_bytes : st->ram_used_bytes;
    uint64_t ram_peak = (hs.peak_bytes > st->ram_peak_bytes) ? hs.peak_bytes : st->ram_peak_bytes;
    uint64_t ram_committed = (hs.committed_bytes > st->ram_committed_bytes)
                             ? hs.committed_bytes : st->ram_committed_bytes;
    ram_used = (ipc_raw_bytes > UINT64_MAX - ram_used)
               ? UINT64_MAX : (ram_used + ipc_raw_bytes);
    ram_committed = (ipc_raw_bytes > UINT64_MAX - ram_committed)
                    ? UINT64_MAX : (ram_committed + ipc_raw_bytes);
    if (ram_used > srv->peak_ram_bytes) {
        srv->peak_ram_bytes = ram_used;
    }
    if (srv->peak_ram_bytes > ram_peak) {
        ram_peak = srv->peak_ram_bytes;
    }
    if (ram_used > ram_peak) {
        ram_peak = ram_used;
    }
#if !defined(__ORBIS__) && defined(__linux__)
    uint64_t rss = proc_rss_bytes();
    if (rss > ram_committed) {
        ram_committed = rss;
    }
#endif

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        free(st);
        slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "oom");
        return;
    }
    cJSON_AddNumberToObject(root, BGM4_JSON_SCHEMA_VERSION, BGM4_SCHEMA_VERSION);
    cJSON_AddBoolToObject(root, BGM4_JSON_OK, 1);
    cJSON_AddStringToObject(root, BGM4_JSON_SERVER_BOOT_ID, st->server_boot_id);
    cJSON_AddBoolToObject(root, BGM4_JSON_FW_PATCHED, st->fw_patched != 0);
    cJSON_AddNumberToObject(root, BGM4_JSON_FW_VERSION, (double)st->fw_version);
    cJSON_AddBoolToObject(root, BGM4_JSON_MUSIC_CORE_READY, st->music_core_ready != 0);
    cJSON_AddNumberToObject(root, BGM4_JSON_RAM_USED_BYTES, (double)ram_used);
    cJSON_AddNumberToObject(root, BGM4_JSON_RAM_PEAK_BYTES, (double)ram_peak);
    cJSON_AddNumberToObject(root, BGM4_JSON_RAM_COMMITTED_BYTES, (double)ram_committed);
    free(st);
    slot_send_json_obj(srv, s, BGM4_HTTP_OK, root);
}

static void handle_get_state(bgm4_ipc_server_t *srv, ipc_client_slot_t *s) {
    bgm4_queue_state_t *qs = srv->ctx ? bgm4_daemon_queue(srv->ctx) : NULL;
    if (!qs) {
        slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "daemon unavailable");
        return;
    }
    bgm4_playback_state_t *st = (bgm4_playback_state_t *)calloc(1, sizeof(*st));
    if (!st) {
        slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "oom");
        return;
    }
    queue_state_get_snapshot(qs, st);
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        free(st);
        slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "oom");
        return;
    }
    cJSON_AddNumberToObject(root, BGM4_JSON_SCHEMA_VERSION, BGM4_SCHEMA_VERSION);
    cJSON_AddBoolToObject(root, BGM4_JSON_OK, 1);
    cJSON_AddStringToObject(root, BGM4_JSON_SERVER_BOOT_ID, st->server_boot_id);
    cJSON_AddNumberToObject(root, BGM4_JSON_STATE_REV, (double)st->state_rev);
    cJSON_AddNumberToObject(root, BGM4_JSON_QUEUE_REV, (double)st->queue_rev);
    cJSON_AddNumberToObject(root, BGM4_JSON_STATUS, (double)st->status);
    cJSON_AddNumberToObject(root, BGM4_JSON_VOLUME, (double)st->volume);
    cJSON_AddBoolToObject(root, BGM4_JSON_SHUFFLE, st->shuffle != 0);
    cJSON_AddNumberToObject(root, BGM4_JSON_REPEAT, (double)st->repeat);
    cJSON_AddNumberToObject(root, BGM4_JSON_CURRENT_INDEX, (double)st->current_index);
    cJSON_AddNumberToObject(root, BGM4_JSON_POSITION_MS, (double)st->position_ms);
    cJSON_AddNumberToObject(root, BGM4_JSON_DURATION_MS, (double)st->duration_ms);
    cJSON_AddBoolToObject(root, BGM4_JSON_IS_LIVE, st->is_live != 0);
    cJSON_AddNumberToObject(root, "queue_count", (double)st->queue_count);
    cJSON_AddStringToObject(root, BGM4_JSON_ICY_TITLE, st->icy_title);
    cJSON_AddStringToObject(root, BGM4_JSON_LAST_ERROR, st->last_error);
    if (st->has_now_playing) {
        cJSON *np = track_to_json(&st->now_playing);
        if (np) cJSON_AddItemToObject(root, BGM4_JSON_NOW_PLAYING, np);
    } else {
        cJSON_AddNullToObject(root, BGM4_JSON_NOW_PLAYING);
    }
    cJSON_AddBoolToObject(root, BGM4_JSON_FW_PATCHED, st->fw_patched != 0);
    cJSON_AddNumberToObject(root, BGM4_JSON_FW_VERSION, (double)st->fw_version);
    cJSON_AddBoolToObject(root, BGM4_JSON_MUSIC_CORE_READY, st->music_core_ready != 0);
    cJSON_AddNumberToObject(root, BGM4_JSON_RAM_USED_BYTES, (double)st->ram_used_bytes);
    cJSON_AddNumberToObject(root, BGM4_JSON_RAM_PEAK_BYTES, (double)st->ram_peak_bytes);
    cJSON_AddNumberToObject(root, BGM4_JSON_RAM_COMMITTED_BYTES, (double)st->ram_committed_bytes);
    free(st);
    slot_send_json_obj(srv, s, BGM4_HTTP_OK, root);
}

static void handle_get_queue(bgm4_ipc_server_t *srv, ipc_client_slot_t *s) {
    bgm4_queue_state_t *qs = srv->ctx ? bgm4_daemon_queue(srv->ctx) : NULL;
    if (!qs) {
        slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "daemon unavailable");
        return;
    }
    size_t rem_budget = ipc_remaining_budget(srv);
    if (rem_budget == 0U) {
        slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "response budget busy");
        return;
    }
    char *resp = NULL;
    size_t resp_len = 0;
    int used_flex = 0;
    int rc = queue_state_export_queue_http(qs, rem_budget, &resp, &resp_len, &used_flex);
    if (rc != 0 || !resp) {
        if (rc == -EFBIG) {
            slot_send_error(srv, s, BGM4_HTTP_PAYLOAD_TOO_LARGE, "response too large");
            return;
        }
        if (rc == -ENOSPC) {
            slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "response budget busy");
            return;
        }
        slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR,
                        (rc == -ENOMEM) ? "oom" : "failed to read queue");
        return;
    }
    if (!ipc_budget_allows(srv, resp_len)) {
        ipc_free(resp, used_flex);
        slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "response budget busy");
        return;
    }
    slot_attach_response(srv, s, resp, resp_len, used_flex);
}

static void handle_get_local_library(bgm4_ipc_server_t *srv, ipc_client_slot_t *s) {
    bgm4_queue_state_t *qs = srv->ctx ? bgm4_daemon_queue(srv->ctx) : NULL;
    if (!qs) {
        slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "daemon unavailable");
        return;
    }
    uint32_t est = 0;
    int rc = queue_state_scan_local(qs, NULL, BGM4_QUEUE_MAX_TRACKS, &est);
    if (rc != 0) {
        slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "library scan failed");
        return;
    }
    if (est == 0U) {
        send_tracks_response(srv, s, NULL, 0U, 0, 0, NULL);
        return;
    }
    queue_state_bulk_lock(qs);
    int tracks_used_flex = 0;
    bgm4_track_t *tracks = (bgm4_track_t *)ipc_calloc(est, sizeof(bgm4_track_t),
                                                      &tracks_used_flex);
    if (!tracks) {
        queue_state_bulk_unlock(qs);
        slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "oom");
        return;
    }
    uint32_t count = 0;
    rc = queue_state_scan_local(qs, tracks, est, &count);
    if (rc != 0) {
        ipc_free(tracks, tracks_used_flex);
        queue_state_bulk_unlock(qs);
        slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "library scan failed");
        return;
    }
    uint32_t safe_count = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (tracks[i].local_path[0] != '\0' && !bgm4_path_is_allowed(tracks[i].local_path)) {
            continue;
        }
        if (safe_count != i) {
            tracks[safe_count] = tracks[i];
        }
        safe_count++;
    }
    send_tracks_response(srv, s, tracks, safe_count, 0, 0, NULL);
    ipc_free(tracks, tracks_used_flex);
    queue_state_bulk_unlock(qs);
}

static void handle_get_config(bgm4_ipc_server_t *srv, ipc_client_slot_t *s) {
    bgm4_queue_state_t *qs = srv->ctx ? bgm4_daemon_queue(srv->ctx) : NULL;
    if (!qs) {
        slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "daemon unavailable");
        return;
    }
    bgm4_config_t *cfg = (bgm4_config_t *)calloc(1, sizeof(*cfg));
    if (!cfg) {
        slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "oom");
        return;
    }
    if (queue_state_get_config(qs, cfg, 0) != 0) {
        free(cfg);
        slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "failed to read config");
        return;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        free(cfg);
        slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "oom");
        return;
    }
    cJSON_AddNumberToObject(root, BGM4_JSON_SCHEMA_VERSION, BGM4_SCHEMA_VERSION);
    cJSON_AddBoolToObject(root, BGM4_JSON_OK, 1);
    cJSON_AddStringToObject(root, BGM4_JSON_SUBSONIC_URL, cfg->subsonic_url);
    cJSON_AddStringToObject(root, BGM4_JSON_SUBSONIC_USER, cfg->subsonic_user);
    /* Never emit subsonic_pass on GET /api/v1/config. */
    cJSON_AddBoolToObject(root, BGM4_JSON_HAS_PASSWORD, cfg->has_password != 0);

    cJSON *stations = cJSON_AddArrayToObject(root, BGM4_JSON_RADIO_STATIONS);
    for (uint32_t i = 0; i < cfg->station_count && i < BGM4_MAX_RADIO_STATIONS; i++) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, BGM4_JSON_NAME, cfg->stations[i].name);
        cJSON_AddStringToObject(it, BGM4_JSON_URL, cfg->stations[i].url);
        cJSON_AddItemToArray(stations, it);
    }
    cJSON *bookmarks = cJSON_AddArrayToObject(root, BGM4_JSON_BOOKMARKS);
    for (uint32_t i = 0; i < cfg->bookmark_count && i < BGM4_MAX_BOOKMARKS; i++) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, BGM4_JSON_TRACK_ID, cfg->bookmarks[i].track_id);
        cJSON_AddStringToObject(it, BGM4_JSON_TITLE, cfg->bookmarks[i].title);
        cJSON_AddNumberToObject(it, BGM4_JSON_POSITION_MS, (double)cfg->bookmarks[i].position_ms);
        cJSON_AddItemToArray(bookmarks, it);
    }
    cJSON *pinned = cJSON_AddArrayToObject(root, BGM4_JSON_PINNED_PLAYLISTS);
    for (uint32_t i = 0; i < cfg->pinned_count && i < BGM4_MAX_PINNED_PLAYLISTS; i++) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, BGM4_JSON_PLAYLIST_ID, cfg->pinned[i].id);
        cJSON_AddStringToObject(it, BGM4_JSON_NAME, cfg->pinned[i].name);
        cJSON_AddItemToArray(pinned, it);
    }
    free(cfg);
    slot_send_json_obj(srv, s, BGM4_HTTP_OK, root);
}

static void handle_post_config(bgm4_ipc_server_t *srv, ipc_client_slot_t *s) {
    bgm4_queue_state_t *qs = srv->ctx ? bgm4_daemon_queue(srv->ctx) : NULL;
    if (!qs) {
        slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "daemon unavailable");
        return;
    }
    cJSON *body = parse_json_body(s, 0);
    slot_free_body(srv, s);
    if (!body) {
        slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "invalid json");
        return;
    }
    if (check_request_preconditions(srv, qs, body, s) != 0) {
        const cJSON *pw = cJSON_GetObjectItemCaseSensitive(body, BGM4_JSON_SUBSONIC_PASS);
        if (cJSON_IsString(pw) && pw->valuestring) {
            bgm4_secure_zero(pw->valuestring, strlen(pw->valuestring));
        }
        cJSON_Delete(body);
        return;
    }
    bgm4_config_t *cfg = (bgm4_config_t *)calloc(1, sizeof(*cfg));
    if (!cfg) {
        const cJSON *pw = cJSON_GetObjectItemCaseSensitive(body, BGM4_JSON_SUBSONIC_PASS);
        if (cJSON_IsString(pw) && pw->valuestring) {
            bgm4_secure_zero(pw->valuestring, strlen(pw->valuestring));
        }
        cJSON_Delete(body);
        slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "oom");
        return;
    }
    (void)queue_state_get_config(qs, cfg, 0);
    if (cJSON_HasObjectItem(body, BGM4_JSON_SUBSONIC_URL)) {
        json_copy_str(body, BGM4_JSON_SUBSONIC_URL, cfg->subsonic_url, sizeof(cfg->subsonic_url));
    }
    if (cJSON_HasObjectItem(body, BGM4_JSON_SUBSONIC_USER)) {
        json_copy_str(body, BGM4_JSON_SUBSONIC_USER, cfg->subsonic_user, sizeof(cfg->subsonic_user));
    }

    int update_pass = 0;
    const cJSON *pass = cJSON_GetObjectItemCaseSensitive(body, BGM4_JSON_SUBSONIC_PASS);
    if (cJSON_IsString(pass) && pass->valuestring) {
        copy_str(cfg->subsonic_pass, sizeof(cfg->subsonic_pass), pass->valuestring);
        update_pass = 1;
    }

    const cJSON *stations = cJSON_GetObjectItemCaseSensitive(body, BGM4_JSON_RADIO_STATIONS);
    if (stations) {
        if (!cJSON_IsArray(stations)) {
            goto bad_req;
        }
        int n = cJSON_GetArraySize(stations);
        if (n < 0 || n > BGM4_MAX_RADIO_STATIONS) goto bad_req;
        cfg->station_count = (uint32_t)n;
        for (int i = 0; i < n; i++) {
            const cJSON *it = cJSON_GetArrayItem(stations, i);
            if (!cJSON_IsObject(it)) goto bad_req;
            memset(&cfg->stations[i], 0, sizeof(cfg->stations[i]));
            json_copy_str(it, BGM4_JSON_NAME, cfg->stations[i].name, sizeof(cfg->stations[i].name));
            json_copy_str(it, BGM4_JSON_URL, cfg->stations[i].url, sizeof(cfg->stations[i].url));
        }
    }

    const cJSON *bookmarks = cJSON_GetObjectItemCaseSensitive(body, BGM4_JSON_BOOKMARKS);
    if (bookmarks) {
        if (!cJSON_IsArray(bookmarks)) goto bad_req;
        int n = cJSON_GetArraySize(bookmarks);
        if (n < 0 || n > BGM4_MAX_BOOKMARKS) goto bad_req;
        cfg->bookmark_count = (uint32_t)n;
        for (int i = 0; i < n; i++) {
            const cJSON *it = cJSON_GetArrayItem(bookmarks, i);
            if (!cJSON_IsObject(it)) goto bad_req;
            memset(&cfg->bookmarks[i], 0, sizeof(cfg->bookmarks[i]));
            json_copy_str(it, BGM4_JSON_TRACK_ID, cfg->bookmarks[i].track_id,
                          sizeof(cfg->bookmarks[i].track_id));
            json_copy_str(it, BGM4_JSON_TITLE, cfg->bookmarks[i].title,
                          sizeof(cfg->bookmarks[i].title));
            uint64_t bpos = json_get_u64(it, BGM4_JSON_POSITION_MS, 0);
            cfg->bookmarks[i].position_ms = (bpos > (uint64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)bpos;
        }
    }

    const cJSON *pinned = cJSON_GetObjectItemCaseSensitive(body, BGM4_JSON_PINNED_PLAYLISTS);
    if (pinned) {
        if (!cJSON_IsArray(pinned)) goto bad_req;
        int n = cJSON_GetArraySize(pinned);
        if (n < 0 || n > BGM4_MAX_PINNED_PLAYLISTS) goto bad_req;
        cfg->pinned_count = (uint32_t)n;
        for (int i = 0; i < n; i++) {
            const cJSON *it = cJSON_GetArrayItem(pinned, i);
            if (!cJSON_IsObject(it)) goto bad_req;
            memset(&cfg->pinned[i], 0, sizeof(cfg->pinned[i]));
            json_copy_str(it, BGM4_JSON_PLAYLIST_ID, cfg->pinned[i].id, sizeof(cfg->pinned[i].id));
            json_copy_str(it, BGM4_JSON_NAME, cfg->pinned[i].name, sizeof(cfg->pinned[i].name));
        }
    }

    int rc = queue_state_update_config(qs, cfg, update_pass);
    bgm4_secure_zero(cfg->subsonic_pass, sizeof(cfg->subsonic_pass));
    free(cfg);
    if (cJSON_IsString(pass) && pass->valuestring) {
        bgm4_secure_zero(pass->valuestring, strlen(pass->valuestring));
    }
    cJSON_Delete(body);
    if (rc != 0) {
        slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "config update failed");
        return;
    }
    slot_send_ok(srv, s);
    return;

bad_req:
    bgm4_secure_zero(cfg->subsonic_pass, sizeof(cfg->subsonic_pass));
    free(cfg);
    if (cJSON_IsString(pass) && pass->valuestring) {
        bgm4_secure_zero(pass->valuestring, strlen(pass->valuestring));
    }
    cJSON_Delete(body);
    slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "invalid config payload");
}

static void handle_post_play(bgm4_ipc_server_t *srv, ipc_client_slot_t *s) {
    bgm4_queue_state_t *qs = srv->ctx ? bgm4_daemon_queue(srv->ctx) : NULL;
    if (!qs) {
        slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "daemon unavailable");
        return;
    }
    cJSON *body = parse_json_body(s, 1);
    if (!body) {
        slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "invalid json");
        return;
    }
    if (check_request_preconditions(srv, qs, body, s) != 0) {
        cJSON_Delete(body);
        return;
    }
    int has_idx = 0;
    int idx = json_get_int(body, BGM4_JSON_INDEX, -1, &has_idx);
    cJSON_Delete(body);

    bgm4_track_t *trk = (bgm4_track_t *)calloc(1, sizeof(*trk));
    if (!trk) {
        slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "oom");
        return;
    }
    int rc = 0;
    if (has_idx) {
        rc = queue_state_select_index(qs, idx, trk);
        if (rc != 0) {
            free(trk);
            slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "invalid index");
            return;
        }
        rc = bgm4_daemon_cmd_play_track(srv->ctx, trk, 0);
    } else {
        bgm4_playback_state_t *st = (bgm4_playback_state_t *)calloc(1, sizeof(*st));
        if (!st) {
            free(trk);
            slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "oom");
            return;
        }
        queue_state_get_snapshot(qs, st);
        if (st->status == BGM4_STATUS_PAUSED) {
            rc = bgm4_daemon_cmd_pause(srv->ctx, 0);
        } else if (st->has_now_playing) {
            rc = bgm4_daemon_cmd_play_track(srv->ctx, &st->now_playing, st->position_ms);
        } else if (st->queue_count > 0 && queue_state_select_index(qs, 0, trk) == 0) {
            rc = bgm4_daemon_cmd_play_track(srv->ctx, trk, 0);
        } else {
            free(st);
            free(trk);
            slot_send_error(srv, s, BGM4_HTTP_CONFLICT, "queue is empty");
            return;
        }
        free(st);
    }
    free(trk);
    if (rc != 0) {
        slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "play failed");
        return;
    }
    slot_send_ok(srv, s);
}

static void handle_post_toggle(bgm4_ipc_server_t *srv, ipc_client_slot_t *s) {
    bgm4_queue_state_t *qs = srv->ctx ? bgm4_daemon_queue(srv->ctx) : NULL;
    if (!qs) {
        slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "daemon unavailable");
        return;
    }
    if (check_empty_or_json_preconditions(srv, s) != 0) {
        return;
    }
    bgm4_playback_state_t *st = (bgm4_playback_state_t *)calloc(1, sizeof(*st));
    if (!st) {
        slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "oom");
        return;
    }
    queue_state_get_snapshot(qs, st);
    int rc = 0;
    if (st->status == BGM4_STATUS_PLAYING || st->status == BGM4_STATUS_BUFFERING) {
        rc = bgm4_daemon_cmd_pause(srv->ctx, 1);
    } else if (st->status == BGM4_STATUS_PAUSED) {
        rc = bgm4_daemon_cmd_pause(srv->ctx, 0);
    } else if (st->has_now_playing) {
        rc = bgm4_daemon_cmd_play_track(srv->ctx, &st->now_playing, st->position_ms);
    } else if (st->queue_count > 0) {
        bgm4_track_t *trk = (bgm4_track_t *)calloc(1, sizeof(*trk));
        if (!trk) {
            free(st);
            slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "oom");
            return;
        }
        if (queue_state_select_index(qs, 0, trk) == 0) {
            rc = bgm4_daemon_cmd_play_track(srv->ctx, trk, 0);
        } else {
            rc = -ENOENT;
        }
        free(trk);
    } else {
        free(st);
        slot_send_error(srv, s, BGM4_HTTP_CONFLICT, "queue is empty");
        return;
    }
    free(st);
    if (rc != 0) {
        slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "toggle failed");
        return;
    }
    slot_send_ok(srv, s);
}

static void handle_post_queue_replace(bgm4_ipc_server_t *srv, ipc_client_slot_t *s) {
    bgm4_queue_state_t *qs = srv->ctx ? bgm4_daemon_queue(srv->ctx) : NULL;
    if (!qs) {
        slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "daemon unavailable");
        return;
    }
    cJSON *body = parse_json_body(s, 0);
    slot_free_body(srv, s);
    if (!body) {
        slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "invalid json");
        return;
    }
    if (check_request_preconditions(srv, qs, body, s) != 0) {
        cJSON_Delete(body);
        return;
    }
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(body, BGM4_JSON_TRACKS);
    bgm4_track_t *tracks = NULL;
    uint32_t count = 0;
    int tracks_used_flex = 0;
    queue_state_bulk_lock(qs);
    int rc = parse_track_array(arr, &tracks, &count, &tracks_used_flex);
    if (rc != 0) {
        queue_state_bulk_unlock(qs);
        cJSON_Delete(body);
        if (rc == -EFBIG) {
            slot_send_error(srv, s, BGM4_HTTP_PAYLOAD_TOO_LARGE, "too many tracks");
        } else {
            slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST,
                            (rc == -EACCES) ? "path not allowed" : "invalid tracks array");
        }
        return;
    }
    int has_idx = 0;
    int start_idx = json_get_int(body, BGM4_JSON_INDEX, (count > 0) ? 0 : -1, &has_idx);
    cJSON_Delete(body);
    if (has_idx && count > 0 && (start_idx < -1 || start_idx >= (int)count)) {
        ipc_free(tracks, tracks_used_flex);
        queue_state_bulk_unlock(qs);
        slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "invalid start index");
        return;
    }

    bgm4_track_t *started = (bgm4_track_t *)calloc(1, sizeof(*started));
    if (!started) {
        ipc_free(tracks, tracks_used_flex);
        queue_state_bulk_unlock(qs);
        slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "oom");
        return;
    }
    rc = queue_state_replace(qs, tracks, count, start_idx, started);
    ipc_free(tracks, tracks_used_flex);
    queue_state_bulk_unlock(qs);
    if (rc != 0) {
        free(started);
        slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "queue replace failed");
        return;
    }
    if (count > 0 && start_idx >= 0) {
        (void)bgm4_daemon_cmd_play_track(srv->ctx, started, 0);
    } else if (count == 0) {
        (void)bgm4_daemon_cmd_stop(srv->ctx);
    }
    free(started);

    bgm4_playback_state_t *st = (bgm4_playback_state_t *)calloc(1, sizeof(*st));
    cJSON *root = cJSON_CreateObject();
    if (!st || !root) {
        free(st);
        cJSON_Delete(root);
        slot_send_ok(srv, s);
        return;
    }
    queue_state_get_snapshot(qs, st);
    cJSON_AddNumberToObject(root, BGM4_JSON_SCHEMA_VERSION, BGM4_SCHEMA_VERSION);
    cJSON_AddBoolToObject(root, BGM4_JSON_OK, 1);
    cJSON_AddNumberToObject(root, BGM4_JSON_QUEUE_REV, (double)st->queue_rev);
    free(st);
    slot_send_json_obj(srv, s, BGM4_HTTP_OK, root);
}

static void handle_post_queue_append(bgm4_ipc_server_t *srv, ipc_client_slot_t *s) {
    bgm4_queue_state_t *qs = srv->ctx ? bgm4_daemon_queue(srv->ctx) : NULL;
    if (!qs) {
        slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "daemon unavailable");
        return;
    }
    cJSON *body = parse_json_body(s, 0);
    slot_free_body(srv, s);
    if (!body) {
        slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "invalid json");
        return;
    }
    if (check_request_preconditions(srv, qs, body, s) != 0) {
        cJSON_Delete(body);
        return;
    }
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(body, BGM4_JSON_TRACKS);
    bgm4_track_t *tracks = NULL;
    uint32_t count = 0;
    int tracks_used_flex = 0;
    queue_state_bulk_lock(qs);
    int rc = parse_track_array(arr, &tracks, &count, &tracks_used_flex);
    cJSON_Delete(body);
    if (rc != 0) {
        queue_state_bulk_unlock(qs);
        if (rc == -EFBIG) {
            slot_send_error(srv, s, BGM4_HTTP_PAYLOAD_TOO_LARGE, "too many tracks");
        } else {
            slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST,
                            (rc == -EACCES) ? "path not allowed" : "invalid tracks array");
        }
        return;
    }

    bgm4_playback_state_t *st = (bgm4_playback_state_t *)calloc(1, sizeof(*st));
    if (!st) {
        ipc_free(tracks, tracks_used_flex);
        queue_state_bulk_unlock(qs);
        slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "oom");
        return;
    }
    queue_state_get_snapshot(qs, st);
    if (st->queue_count > BGM4_QUEUE_MAX_TRACKS ||
        count > BGM4_QUEUE_MAX_TRACKS - st->queue_count) {
        free(st);
        ipc_free(tracks, tracks_used_flex);
        queue_state_bulk_unlock(qs);
        slot_send_error(srv, s, BGM4_HTTP_PAYLOAD_TOO_LARGE, "queue limit exceeded");
        return;
    }

    rc = queue_state_append(qs, tracks, count);
    ipc_free(tracks, tracks_used_flex);
    queue_state_bulk_unlock(qs);
    if (rc != 0) {
        free(st);
        slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "queue append failed");
        return;
    }
    queue_state_get_snapshot(qs, st);
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        free(st);
        slot_send_ok(srv, s);
        return;
    }
    cJSON_AddNumberToObject(root, BGM4_JSON_SCHEMA_VERSION, BGM4_SCHEMA_VERSION);
    cJSON_AddBoolToObject(root, BGM4_JSON_OK, 1);
    cJSON_AddNumberToObject(root, BGM4_JSON_QUEUE_REV, (double)st->queue_rev);
    free(st);
    slot_send_json_obj(srv, s, BGM4_HTTP_OK, root);
}

static void handle_post_cache_notify(bgm4_ipc_server_t *srv, ipc_client_slot_t *s) {
    bgm4_queue_state_t *qs = srv->ctx ? bgm4_daemon_queue(srv->ctx) : NULL;
    if (!qs) {
        slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "daemon unavailable");
        return;
    }
    cJSON *body = parse_json_body(s, 0);
    slot_free_body(srv, s);
    if (!body) {
        slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "invalid json");
        return;
    }
    if (check_request_preconditions(srv, qs, body, s) != 0) {
        cJSON_Delete(body);
        return;
    }
    char track_id[BGM4_MAX_STR_LEN] = { 0 };
    char local_path[BGM4_MAX_PATH_LEN] = { 0 };
    char art_path[BGM4_MAX_PATH_LEN] = { 0 };
    json_copy_str(body, BGM4_JSON_TRACK_ID, track_id, sizeof(track_id));
    json_copy_str(body, BGM4_JSON_LOCAL_PATH, local_path, sizeof(local_path));
    json_copy_str(body, BGM4_JSON_ART_PATH, art_path, sizeof(art_path));
    uint64_t size_bytes = json_get_u64(body, BGM4_JSON_SIZE_BYTES, 0);
    cJSON_Delete(body);

    if (track_id[0] == '\0' || local_path[0] == '\0') {
        slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "missing track_id or local_path");
        return;
    }
    if (!bgm4_path_is_allowed(local_path) ||
        (art_path[0] != '\0' && !bgm4_path_is_allowed(art_path))) {
        slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "path not allowed");
        return;
    }
    int rc = queue_state_notify_cached(qs, track_id, local_path, art_path, size_bytes);
    if (rc != 0) {
        slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "cache notify failed");
        return;
    }
    slot_send_ok(srv, s);
}

static void handle_post_subsonic_browse(bgm4_ipc_server_t *srv, ipc_client_slot_t *s) {
    bgm4_net_loader_t *nl = srv->ctx ? bgm4_daemon_loader(srv->ctx) : NULL;
    if (!nl) {
        slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "loader unavailable");
        return;
    }
    cJSON *body = parse_json_body(s, 0);
    slot_free_body(srv, s);
    if (!body) {
        slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "invalid json");
        return;
    }
    if (check_request_preconditions(srv, srv->ctx ? bgm4_daemon_queue(srv->ctx) : NULL, body, s) != 0) {
        cJSON_Delete(body);
        return;
    }
    char mode[BGM4_MAX_STR_LEN] = { 0 };
    char query[BGM4_MAX_STR_LEN] = { 0 };
    char playlist_id[BGM4_MAX_STR_LEN] = { 0 };
    json_copy_str(body, BGM4_JSON_MODE, mode, sizeof(mode));
    json_copy_str(body, BGM4_JSON_QUERY, query, sizeof(query));
    json_copy_str(body, BGM4_JSON_PLAYLIST_ID, playlist_id, sizeof(playlist_id));
    cJSON_Delete(body);

    if (mode[0] == '\0') {
        slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "missing mode");
        return;
    }

    int slot_idx = (int)(s - srv->slots);
    pthread_mutex_lock(&srv->browse_mu);
    if (!srv->browse_thread_started || srv->browse_busy) {
        int busy = srv->browse_busy;
        pthread_mutex_unlock(&srv->browse_mu);
        slot_send_error(srv, s, busy ? BGM4_HTTP_CONFLICT : BGM4_HTTP_SERVICE_UNAVAILABLE,
                        busy ? "browse already in progress" : "browse worker unavailable");
        return;
    }
    srv->browse_busy = 1;
    srv->browse_has_req = 1;
    srv->browse_done = 0;
    srv->browse_slot_idx = slot_idx;
    srv->browse_gen = ++srv->browse_gen_seq;
    s->browse_gen = srv->browse_gen;
    copy_str(srv->browse_mode, sizeof(srv->browse_mode), mode);
    copy_str(srv->browse_query, sizeof(srv->browse_query), query);
    copy_str(srv->browse_playlist_id, sizeof(srv->browse_playlist_id), playlist_id);
    slot_free_body(srv, s);
    s->state = SLOT_WAIT_BROWSE;
    s->last_active_ms = now_monotonic_ms();
    pthread_cond_signal(&srv->browse_cv);
    pthread_mutex_unlock(&srv->browse_mu);
}

static void dispatch_request(bgm4_ipc_server_t *srv, ipc_client_slot_t *s) {
    int is_get = (strcmp(s->method, "GET") == 0);
    int is_post = (strcmp(s->method, "POST") == 0);
    const char *t = s->target;

    if (!is_get && !is_post) {
        slot_send_error(srv, s, BGM4_HTTP_METHOD_NOT_ALLOWED, "method not allowed");
        return;
    }

    if (strcmp(t, BGM4_ROUTE_HEALTH) == 0) {
        if (!is_get) { slot_send_error(srv, s, BGM4_HTTP_METHOD_NOT_ALLOWED, "GET only"); return; }
        handle_get_health(srv, s);
    } else if (strcmp(t, BGM4_ROUTE_STATE) == 0) {
        if (!is_get) { slot_send_error(srv, s, BGM4_HTTP_METHOD_NOT_ALLOWED, "GET only"); return; }
        handle_get_state(srv, s);
    } else if (strcmp(t, BGM4_ROUTE_QUEUE) == 0) {
        if (!is_get) { slot_send_error(srv, s, BGM4_HTTP_METHOD_NOT_ALLOWED, "GET only"); return; }
        handle_get_queue(srv, s);
    } else if (strcmp(t, BGM4_ROUTE_LIBRARY_LOCAL) == 0) {
        if (!is_get) { slot_send_error(srv, s, BGM4_HTTP_METHOD_NOT_ALLOWED, "GET only"); return; }
        handle_get_local_library(srv, s);
    } else if (strcmp(t, BGM4_ROUTE_CONFIG) == 0) {
        if (is_get) handle_get_config(srv, s);
        else handle_post_config(srv, s);
    } else if (strcmp(t, BGM4_ROUTE_PLAY) == 0) {
        if (!is_post) { slot_send_error(srv, s, BGM4_HTTP_METHOD_NOT_ALLOWED, "POST only"); return; }
        handle_post_play(srv, s);
    } else if (strcmp(t, BGM4_ROUTE_PAUSE) == 0) {
        if (!is_post) { slot_send_error(srv, s, BGM4_HTTP_METHOD_NOT_ALLOWED, "POST only"); return; }
        if (check_empty_or_json_preconditions(srv, s) != 0) return;
        int pause_rc = srv->ctx ? bgm4_daemon_cmd_pause(srv->ctx, 1) : -ENOTCONN;
        if (pause_rc == -EAGAIN) {
            slot_send_error(srv, s, BGM4_HTTP_CONFLICT, "nothing playing");
        } else if (pause_rc == -ECANCELED || pause_rc == -ENOTCONN) {
            slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "daemon unavailable");
        } else if (pause_rc != 0) {
            slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "pause failed");
        } else {
            slot_send_ok(srv, s);
        }
    } else if (strcmp(t, BGM4_ROUTE_TOGGLE) == 0) {
        if (!is_post) { slot_send_error(srv, s, BGM4_HTTP_METHOD_NOT_ALLOWED, "POST only"); return; }
        handle_post_toggle(srv, s);
    } else if (strcmp(t, BGM4_ROUTE_STOP) == 0) {
        if (!is_post) { slot_send_error(srv, s, BGM4_HTTP_METHOD_NOT_ALLOWED, "POST only"); return; }
        if (check_empty_or_json_preconditions(srv, s) != 0) return;
        if (!srv->ctx || bgm4_daemon_cmd_stop(srv->ctx) != 0)
            slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "stop failed");
        else
            slot_send_ok(srv, s);
    } else if (strcmp(t, BGM4_ROUTE_NEXT) == 0) {
        if (!is_post) { slot_send_error(srv, s, BGM4_HTTP_METHOD_NOT_ALLOWED, "POST only"); return; }
        if (check_empty_or_json_preconditions(srv, s) != 0) return;
        if (!srv->ctx || bgm4_daemon_cmd_next(srv->ctx, 1) != 0)
            slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "next failed");
        else
            slot_send_ok(srv, s);
    } else if (strcmp(t, BGM4_ROUTE_PREV) == 0) {
        if (!is_post) { slot_send_error(srv, s, BGM4_HTTP_METHOD_NOT_ALLOWED, "POST only"); return; }
        if (check_empty_or_json_preconditions(srv, s) != 0) return;
        if (!srv->ctx || bgm4_daemon_cmd_prev(srv->ctx) != 0)
            slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "prev failed");
        else
            slot_send_ok(srv, s);
    } else if (strcmp(t, BGM4_ROUTE_SEEK) == 0) {
        if (!is_post) { slot_send_error(srv, s, BGM4_HTTP_METHOD_NOT_ALLOWED, "POST only"); return; }
        cJSON *body = parse_json_body(s, 0);
        if (!body) {
            slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "invalid json");
            return;
        }
        bgm4_queue_state_t *qs = srv->ctx ? bgm4_daemon_queue(srv->ctx) : NULL;
        if (check_request_preconditions(srv, qs, body, s) != 0) {
            cJSON_Delete(body);
            return;
        }
        const cJSON *is_live = cJSON_GetObjectItemCaseSensitive(body, BGM4_JSON_IS_LIVE);
        if (cJSON_IsTrue(is_live)) {
            cJSON_Delete(body);
            slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "cannot seek live stream");
            return;
        }
        const cJSON *pos = cJSON_GetObjectItemCaseSensitive(body, BGM4_JSON_POSITION_MS);
        if (!cJSON_IsNumber(pos) || !isfinite(pos->valuedouble) ||
            pos->valuedouble < 0.0 || pos->valuedouble > (double)UINT32_MAX) {
            cJSON_Delete(body);
            slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "invalid position_ms");
            return;
        }
        int has_expected_track_id = 0;
        char expected_track_id[BGM4_MAX_STR_LEN] = { 0 };
        const cJSON *etid = cJSON_GetObjectItemCaseSensitive(body, BGM4_JSON_EXPECTED_TRACK_ID);
        if (etid && !cJSON_IsNull(etid)) {
            if (!cJSON_IsString(etid) || !etid->valuestring) {
                cJSON_Delete(body);
                slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "invalid expected_track_id");
                return;
            }
            if (etid->valuestring[0] == '\0' ||
                strnlen(etid->valuestring, BGM4_MAX_STR_LEN) >= BGM4_MAX_STR_LEN) {
                cJSON_Delete(body);
                slot_send_error(srv, s, BGM4_HTTP_CONFLICT, "track mismatch");
                return;
            }
            has_expected_track_id = 1;
            copy_str(expected_track_id, sizeof(expected_track_id), etid->valuestring);
        }
        uint32_t pos_ms = (uint32_t)pos->valuedouble;
        cJSON_Delete(body);
        if (!srv->ctx) {
            slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "seek failed");
            return;
        }
        int src = bgm4_daemon_cmd_seek_checked(
            srv->ctx, pos_ms, has_expected_track_id ? expected_track_id : NULL);
        if (src == -EAGAIN) {
            slot_send_error(srv, s, BGM4_HTTP_CONFLICT, "track changed");
        } else if (src == -ENOTSUP) {
            slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "seek not supported");
        } else if (src != 0) {
            slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "seek failed");
        } else {
            slot_send_ok(srv, s);
        }
    } else if (strcmp(t, BGM4_ROUTE_VOLUME) == 0) {
        if (!is_post) { slot_send_error(srv, s, BGM4_HTTP_METHOD_NOT_ALLOWED, "POST only"); return; }
        cJSON *body = parse_json_body(s, 0);
        if (!body) {
            slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "invalid json");
            return;
        }
        bgm4_queue_state_t *qs = srv->ctx ? bgm4_daemon_queue(srv->ctx) : NULL;
        if (check_request_preconditions(srv, qs, body, s) != 0) {
            cJSON_Delete(body);
            return;
        }
        int has_vol = 0;
        int vol = json_get_int(body, BGM4_JSON_VOLUME, -1, &has_vol);
        cJSON_Delete(body);
        if (!has_vol || vol < 0 || vol > 100) {
            slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "volume must be 0..100");
            return;
        }
        if (!srv->ctx || bgm4_daemon_cmd_volume(srv->ctx, vol) != 0)
            slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "volume failed");
        else
            slot_send_ok(srv, s);
    } else if (strcmp(t, BGM4_ROUTE_MODE) == 0) {
        if (!is_post) { slot_send_error(srv, s, BGM4_HTTP_METHOD_NOT_ALLOWED, "POST only"); return; }
        bgm4_queue_state_t *qs = srv->ctx ? bgm4_daemon_queue(srv->ctx) : NULL;
        if (!qs) { slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "daemon unavailable"); return; }
        cJSON *body = parse_json_body(s, 0);
        if (!body) { slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "invalid json"); return; }
        if (check_request_preconditions(srv, qs, body, s) != 0) {
            cJSON_Delete(body);
            return;
        }
        bgm4_playback_state_t *st = (bgm4_playback_state_t *)calloc(1, sizeof(*st));
        if (!st) { cJSON_Delete(body); slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "oom"); return; }
        queue_state_get_snapshot(qs, st);
        int shuffle = json_get_bool(body, BGM4_JSON_SHUFFLE, st->shuffle);
        int has_rep = 0;
        int rep = json_get_int(body, BGM4_JSON_REPEAT, (int)st->repeat, &has_rep);
        free(st);
        cJSON_Delete(body);
        if (has_rep && (rep < BGM4_REPEAT_OFF || rep > BGM4_REPEAT_ALL)) {
            slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "invalid repeat mode");
            return;
        }
        if (bgm4_daemon_cmd_mode(srv->ctx, shuffle, (bgm4_repeat_mode_t)rep) != 0)
            slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "mode failed");
        else
            slot_send_ok(srv, s);
    } else if (strcmp(t, BGM4_ROUTE_QUEUE_REPLACE) == 0) {
        if (!is_post) { slot_send_error(srv, s, BGM4_HTTP_METHOD_NOT_ALLOWED, "POST only"); return; }
        handle_post_queue_replace(srv, s);
    } else if (strcmp(t, BGM4_ROUTE_QUEUE_APPEND) == 0) {
        if (!is_post) { slot_send_error(srv, s, BGM4_HTTP_METHOD_NOT_ALLOWED, "POST only"); return; }
        handle_post_queue_append(srv, s);
    } else if (strcmp(t, BGM4_ROUTE_QUEUE_REMOVE) == 0) {
        if (!is_post) { slot_send_error(srv, s, BGM4_HTTP_METHOD_NOT_ALLOWED, "POST only"); return; }
        bgm4_queue_state_t *qs = srv->ctx ? bgm4_daemon_queue(srv->ctx) : NULL;
        if (!qs) { slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "daemon unavailable"); return; }
        cJSON *body = parse_json_body(s, 0);
        if (!body) { slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "invalid json"); return; }
        if (check_request_preconditions(srv, qs, body, s) != 0) {
            cJSON_Delete(body);
            return;
        }
        int has_idx = 0;
        int idx = json_get_int(body, BGM4_JSON_INDEX, -1, &has_idx);
        cJSON_Delete(body);
        if (!has_idx || idx < 0 || bgm4_daemon_cmd_remove_index(srv->ctx, idx) != 0) {
            slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "invalid index");
            return;
        }
        slot_send_ok(srv, s);
    } else if (strcmp(t, BGM4_ROUTE_QUEUE_CLEAR) == 0) {
        if (!is_post) { slot_send_error(srv, s, BGM4_HTTP_METHOD_NOT_ALLOWED, "POST only"); return; }
        bgm4_queue_state_t *qs = srv->ctx ? bgm4_daemon_queue(srv->ctx) : NULL;
        if (!qs) { slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "daemon unavailable"); return; }
        if (check_empty_or_json_preconditions(srv, s) != 0) return;
        (void)bgm4_daemon_cmd_stop(srv->ctx);
        (void)queue_state_clear(qs);
        slot_send_ok(srv, s);
    } else if (strcmp(t, BGM4_ROUTE_CACHE_NOTIFY) == 0) {
        if (!is_post) { slot_send_error(srv, s, BGM4_HTTP_METHOD_NOT_ALLOWED, "POST only"); return; }
        handle_post_cache_notify(srv, s);
    } else if (strcmp(t, BGM4_ROUTE_SUBSONIC_BROWSE) == 0) {
        if (!is_post) { slot_send_error(srv, s, BGM4_HTTP_METHOD_NOT_ALLOWED, "POST only"); return; }
        handle_post_subsonic_browse(srv, s);
    } else {
        slot_send_error(srv, s, BGM4_HTTP_NOT_FOUND, "not found");
    }
    slot_free_body(srv, s);
}

static void parse_and_advance_headers(bgm4_ipc_server_t *srv, ipc_client_slot_t *s) {
    if (memchr(s->hdr_buf, '\0', s->hdr_len) != NULL) {
        slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "invalid nul byte in headers");
        return;
    }
    char *sep = strstr(s->hdr_buf, "\r\n\r\n");
    if (!sep) {
        if (s->hdr_len >= BGM4_IPC_MAX_HEADER_BYTES) {
            slot_send_error(srv, s, BGM4_HTTP_PAYLOAD_TOO_LARGE, "headers too large");
        }
        return;
    }

    size_t hdr_end = (size_t)(sep - s->hdr_buf) + 4U;
    size_t extra_len = s->hdr_len - hdr_end;
    *sep = '\0';

    char *line = s->hdr_buf;
    char *next = strstr(line, "\r\n");
    if (next) {
        *next = '\0';
        next += 2;
    }
    char version[16] = { 0 };
    if (sscanf(line, "%15s %511s %15s", s->method, s->target, version) != 3 ||
        s->target[0] != '/' || strncmp(version, "HTTP/1.", 7) != 0) {
        slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "malformed request line");
        return;
    }

    int has_origin = 0;
    int has_host = 0;
    int host_ok = 0;
    int has_te = 0;
    int has_cl = 0;
    size_t cl = 0;
    char req_token[BGM4_MAX_STR_LEN] = { 0 };
    uint16_t port = atomic_load(&srv->bound_port);

    while (next) {
        line = next;
        next = strstr(line, "\r\n");
        if (next) {
            *next = '\0';
            next += 2;
        }
        if (line[0] == '\0') continue;
        char *colon = strchr(line, ':');
        if (!colon) {
            slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "malformed header");
            return;
        }
        *colon = '\0';
        char *name = trim_ows(line);
        char *val = trim_ows(colon + 1);

        if (strcasecmp(name, "Origin") == 0) {
            has_origin = 1;
        } else if (strcasecmp(name, "Host") == 0) {
            if (has_host) {
                host_ok = 0;
            } else {
                has_host = 1;
                host_ok = is_allowed_host(val, port);
            }
        } else if (strcasecmp(name, "Transfer-Encoding") == 0) {
            has_te = 1;
        } else if (strcasecmp(name, "Content-Length") == 0) {
            size_t parsed = 0;
            if (parse_content_length(val, &parsed) != 0) {
                slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "invalid content-length");
                return;
            }
            if (has_cl && parsed != cl) {
                slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "conflicting content-length");
                return;
            }
            has_cl = 1;
            cl = parsed;
        } else if (strcasecmp(name, BGM4_HDR_TOKEN) == 0) {
            copy_str(req_token, sizeof(req_token), val);
        }
    }

    /* Security checks run strictly before auth/allocation/JSON parsing. */
    if (has_origin) {
        slot_send_error(srv, s, BGM4_HTTP_FORBIDDEN, "origin header rejected");
        return;
    }
    if (!has_host || !host_ok) {
        slot_send_error(srv, s, BGM4_HTTP_FORBIDDEN, "invalid host header");
        return;
    }
    if (has_te && has_cl) {
        slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "transfer-encoding with content-length");
        return;
    }
    if (has_te) {
        slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "transfer-encoding unsupported");
        return;
    }
    if (cl > BGM4_IPC_MAX_BODY_BYTES) {
        slot_send_error(srv, s, BGM4_HTTP_PAYLOAD_TOO_LARGE, "body too large");
        return;
    }

    int is_post = (strcmp(s->method, "POST") == 0);
    int is_get = (strcmp(s->method, "GET") == 0);
    int need_auth = 0;
    if (is_post || is_route_config(s->target)) {
        need_auth = 1;
    } else if (is_get && !is_route_token_exempt_get(s->target)) {
        need_auth = 1; /* Fail closed: never allow unauthenticated state/queue/library reads. */
    }
    if (need_auth && (srv->token[0] == '\0' || !ct_token_eq(req_token, srv->token))) {
        slot_send_error(srv, s, BGM4_HTTP_UNAUTHORIZED, "unauthorized");
        return;
    }

    if (extra_len > cl) {
        slot_send_error(srv, s, BGM4_HTTP_BAD_REQUEST, "unexpected extra body bytes");
        return;
    }

    s->content_length = cl;
    if (cl == 0) {
        dispatch_request(srv, s);
        return;
    }
    if (cl > BGM4_IPC_MAX_BODY_BYTES || !ipc_budget_allows(srv, cl)) {
        slot_send_error(srv, s, BGM4_HTTP_SERVICE_UNAVAILABLE, "body budget busy");
        return;
    }
    s->body_buf = (char *)ipc_calloc(1, cl + 1U, &s->body_used_flex);
    if (!s->body_buf) {
        slot_send_error(srv, s, BGM4_HTTP_INTERNAL_ERROR, "oom");
        return;
    }
    s->body_alloc_bytes = cl;
    srv->total_body_bytes += cl;
    if (extra_len > 0) {
        memcpy(s->body_buf, s->hdr_buf + hdr_end, extra_len);
    }
    s->body_len = extra_len;
    s->body_buf[s->body_len] = '\0';
    if (s->body_len == s->content_length) {
        dispatch_request(srv, s);
    } else {
        s->state = SLOT_RECV_BODY;
    }
}

static void handle_slot_readable(bgm4_ipc_server_t *srv, ipc_client_slot_t *s, uint64_t now_ms) {
    if (s->state == SLOT_RECV_HDR) {
        while (s->hdr_len < BGM4_IPC_MAX_HEADER_BYTES) {
            ssize_t n = recv(s->fd, s->hdr_buf + s->hdr_len,
                             BGM4_IPC_MAX_HEADER_BYTES - s->hdr_len, 0);
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return;
                slot_reset_srv(srv, s);
                return;
            }
            if (n == 0) {
                slot_reset_srv(srv, s);
                return;
            }
            s->hdr_len += (size_t)n;
            s->hdr_buf[s->hdr_len] = '\0';
            s->last_active_ms = now_ms;
            if (strstr(s->hdr_buf, "\r\n\r\n") != NULL ||
                s->hdr_len >= BGM4_IPC_MAX_HEADER_BYTES) {
                parse_and_advance_headers(srv, s);
                return;
            }
        }
    } else if (s->state == SLOT_RECV_BODY) {
        while (s->body_len < s->content_length) {
            ssize_t n = recv(s->fd, s->body_buf + s->body_len,
                             s->content_length - s->body_len, 0);
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return;
                slot_reset_srv(srv, s);
                return;
            }
            if (n == 0) {
                slot_reset_srv(srv, s);
                return;
            }
            s->body_len += (size_t)n;
            s->body_buf[s->body_len] = '\0';
            s->last_active_ms = now_ms;
        }
        dispatch_request(srv, s);
    }
}

static void handle_slot_writable(bgm4_ipc_server_t *srv, ipc_client_slot_t *s, uint64_t now_ms) {
    while (s->resp_sent < s->resp_len) {
        ssize_t n = send(s->fd, s->resp_buf + s->resp_sent,
                         s->resp_len - s->resp_sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            slot_reset_srv(srv, s);
            return;
        }
        if (n == 0) {
            slot_reset_srv(srv, s);
            return;
        }
        s->resp_sent += (size_t)n;
        s->last_active_ms = now_ms;
    }
    slot_reset_srv(srv, s);
}

static void accept_pending(bgm4_ipc_server_t *srv, uint64_t now_ms) {
    for (;;) {
        struct sockaddr_in cli_addr;
        socklen_t cli_len = sizeof(cli_addr);
        int cfd = accept(srv->listen_fd, (struct sockaddr *)&cli_addr, &cli_len);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            return;
        }
#ifdef SO_NOSIGPIPE
        int nosig = 1;
        (void)setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif
        if (set_nonblock_cloexec(cfd) != 0) {
            close(cfd);
            continue;
        }
        int placed = 0;
        for (int i = 0; i < BGM4_IPC_MAX_CLIENTS; i++) {
            if (srv->slots[i].fd < 0) {
                srv->slots[i].fd = cfd;
                srv->slots[i].state = SLOT_RECV_HDR;
                srv->slots[i].last_active_ms = now_ms;
                srv->slots[i].req_start_ms = now_ms;
                srv->slots[i].hdr_len = 0;
                srv->slots[i].content_length = 0;
                srv->slots[i].body_len = 0;
                srv->slots[i].resp_len = 0;
                srv->slots[i].resp_sent = 0;
                placed = 1;
                break;
            }
        }
        if (!placed) {
#define BGM4_BUSY_BODY "{\"schema_version\":1,\"ok\":false,\"error\":\"busy\"}"
            static const char k_busy_body[] = BGM4_BUSY_BODY;
            BGM4_STATIC_ASSERT(sizeof(k_busy_body) - 1U == 46U, "503 body length mismatch");
            static const char k_busy[] =
                "HTTP/1.1 503 Service Unavailable\r\n"
                "Content-Type: application/json\r\n"
                "Content-Length: 46\r\n"
                "Connection: close\r\n\r\n"
                BGM4_BUSY_BODY;
#undef BGM4_BUSY_BODY
            ssize_t ignored = send(cfd, k_busy, sizeof(k_busy) - 1U, MSG_NOSIGNAL);
            (void)ignored;
            close(cfd);
        }
    }
}

static void drain_wake_pipe(int fd) {
    char buf[64];
    while (read(fd, buf, sizeof(buf)) > 0) {
    }
}

static void *ipc_browse_thread(void *arg) {
    bgm4_ipc_server_t *srv = (bgm4_ipc_server_t *)arg;
    for (;;) {
        char mode[BGM4_MAX_STR_LEN];
        char query[BGM4_MAX_STR_LEN];
        char playlist_id[BGM4_MAX_STR_LEN];
        int slot_idx = -1;
        uint64_t gen = 0;

        pthread_mutex_lock(&srv->browse_mu);
        while (!srv->browse_has_req && !atomic_load(&srv->stop_requested)) {
            pthread_cond_wait(&srv->browse_cv, &srv->browse_mu);
        }
        if (atomic_load(&srv->stop_requested)) {
            pthread_mutex_unlock(&srv->browse_mu);
            break;
        }
        srv->browse_has_req = 0;
        slot_idx = srv->browse_slot_idx;
        gen = srv->browse_gen;
        copy_str(mode, sizeof(mode), srv->browse_mode);
        copy_str(query, sizeof(query), srv->browse_query);
        copy_str(playlist_id, sizeof(playlist_id), srv->browse_playlist_id);
        ipc_free(srv->browse_tracks, srv->browse_tracks_used_flex);
        srv->browse_tracks = NULL;
        srv->browse_tracks_used_flex = 0;
        srv->browse_count = 0;
        pthread_mutex_unlock(&srv->browse_mu);

        int tracks_used_flex = 0;
        bgm4_track_t *tracks = (bgm4_track_t *)ipc_calloc(BGM4_BROWSE_MAX_TRACKS,
                                                          sizeof(bgm4_track_t),
                                                          &tracks_used_flex);
        uint32_t count = 0;
        int rc = -ENOMEM;
        bgm4_net_loader_t *nl = srv->ctx ? bgm4_daemon_loader(srv->ctx) : NULL;
        if (!nl) {
            rc = -ENOTCONN;
        } else if (tracks) {
            rc = net_loader_subsonic_browse(nl, mode, query, playlist_id,
                                            tracks, BGM4_BROWSE_MAX_TRACKS, &count);
        }

        pthread_mutex_lock(&srv->browse_mu);
        ipc_free(srv->browse_tracks, srv->browse_tracks_used_flex);
        srv->browse_tracks = (rc == 0) ? tracks : NULL;
        srv->browse_tracks_used_flex = (rc == 0) ? tracks_used_flex : 0;
        if (rc != 0) ipc_free(tracks, tracks_used_flex);
        srv->browse_count = (rc == 0) ? count : 0;
        srv->browse_rc = rc;
        srv->browse_slot_idx = slot_idx;
        srv->browse_gen = gen;
        srv->browse_done = 1;
        pthread_mutex_unlock(&srv->browse_mu);

        if (srv->wake_pipe[1] >= 0) {
            char b = 1;
            ssize_t ignored = write(srv->wake_pipe[1], &b, 1);
            (void)ignored;
        }
    }

    pthread_mutex_lock(&srv->join_mu);
    srv->browse_thread_done = 1;
    pthread_cond_broadcast(&srv->join_cv);
    pthread_mutex_unlock(&srv->join_mu);
    return NULL;
}

static void drain_completed_browse(bgm4_ipc_server_t *srv, uint64_t now_ms) {
    int done = 0;
    int slot_idx = -1;
    uint64_t gen = 0;
    int rc = 0;
    bgm4_track_t *tracks = NULL;
    int tracks_used_flex = 0;
    uint32_t count = 0;

    pthread_mutex_lock(&srv->browse_mu);
    if (srv->browse_done) {
        done = 1;
        slot_idx = srv->browse_slot_idx;
        gen = srv->browse_gen;
        rc = srv->browse_rc;
        tracks = srv->browse_tracks;
        tracks_used_flex = srv->browse_tracks_used_flex;
        count = srv->browse_count;
        srv->browse_tracks = NULL;
        srv->browse_tracks_used_flex = 0;
        srv->browse_count = 0;
        srv->browse_done = 0;
        srv->browse_busy = 0;
    }
    pthread_mutex_unlock(&srv->browse_mu);

    if (!done) return;
    if (slot_idx >= 0 && slot_idx < BGM4_IPC_MAX_CLIENTS) {
        ipc_client_slot_t *s = &srv->slots[slot_idx];
        if (s->fd >= 0 && s->state == SLOT_WAIT_BROWSE && s->browse_gen == gen) {
            if (rc == 0 && tracks) {
                bgm4_queue_state_t *qs = srv->ctx ? bgm4_daemon_queue(srv->ctx) : NULL;
                if (qs) {
                    queue_state_bulk_lock(qs);
                }
                (void)send_tracks_response(srv, s, tracks, count, 0, 0, NULL);
                ipc_free(tracks, tracks_used_flex);
                tracks = NULL;
                if (qs) {
                    queue_state_bulk_unlock(qs);
                }
            } else {
                int code = (rc == -EINVAL) ? BGM4_HTTP_BAD_REQUEST :
                           (rc == -ENOTCONN || rc == -ECANCELED) ? BGM4_HTTP_SERVICE_UNAVAILABLE :
                                                                   BGM4_HTTP_INTERNAL_ERROR;
                slot_send_error(srv, s, code, "subsonic browse failed");
            }
            if (s->fd >= 0 && s->state == SLOT_SEND) {
                handle_slot_writable(srv, s, now_ms);
            }
        }
    }
    ipc_free(tracks, tracks_used_flex);
}

static void *ipc_server_thread(void *arg) {
    bgm4_ipc_server_t *srv = (bgm4_ipc_server_t *)arg;
    uint64_t last_flush_ms = now_monotonic_ms();

    while (!atomic_load(&srv->stop_requested)) {
        struct pollfd pfds[2 + BGM4_IPC_MAX_CLIENTS];
        int slot_map[BGM4_IPC_MAX_CLIENTS];
        nfds_t nfds = 0;

        pfds[nfds].fd = srv->wake_pipe[0];
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;

        pfds[nfds].fd = srv->listen_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;

        for (int i = 0; i < BGM4_IPC_MAX_CLIENTS; i++) {
            if (srv->slots[i].fd >= 0) {
                pfds[nfds].fd = srv->slots[i].fd;
                pfds[nfds].events = (srv->slots[i].state == SLOT_SEND) ? POLLOUT :
                                    (srv->slots[i].state == SLOT_WAIT_BROWSE) ? 0 : POLLIN;
                pfds[nfds].revents = 0;
                slot_map[nfds - 2U] = i;
                nfds++;
            }
        }

        int prc = poll(pfds, nfds, IPC_POLL_TIMEOUT_MS);
        uint64_t now_ms = now_monotonic_ms();

        if (prc > 0) {
            if (pfds[0].revents & POLLIN) {
                drain_wake_pipe(srv->wake_pipe[0]);
            }
            if (atomic_load(&srv->stop_requested)) {
                break;
            }
            if (pfds[1].revents & POLLIN) {
                accept_pending(srv, now_ms);
            }
            for (nfds_t k = 2; k < nfds; k++) {
                ipc_client_slot_t *s = &srv->slots[slot_map[k - 2U]];
                if (s->fd < 0) continue;
                short rev = pfds[k].revents;
                if (rev & (POLLERR | POLLNVAL)) {
                    slot_reset_srv(srv, s);
                    continue;
                }
                if (s->state == SLOT_WAIT_BROWSE) {
                    if (rev & POLLHUP) {
                        slot_reset_srv(srv, s);
                    }
                    continue;
                }
                if (s->state == SLOT_SEND && (rev & (POLLOUT | POLLHUP))) {
                    handle_slot_writable(srv, s, now_ms);
                } else if (s->state != SLOT_SEND && (rev & (POLLIN | POLLHUP))) {
                    handle_slot_readable(srv, s, now_ms);
                    if (s->fd >= 0 && s->state == SLOT_SEND) {
                        handle_slot_writable(srv, s, now_ms);
                    }
                }
            }
        }

        drain_completed_browse(srv, now_ms);

        for (int i = 0; i < BGM4_IPC_MAX_CLIENTS; i++) {
            ipc_client_slot_t *s = &srv->slots[i];
            if (s->fd < 0) {
                continue;
            }
            uint64_t limit_ms = (s->state == SLOT_WAIT_BROWSE)
                                ? (uint64_t)BGM4_IPC_READ_TIMEOUT_MS + 1500U
                                : (uint64_t)BGM4_IPC_READ_TIMEOUT_MS;
            int idle_expired = (now_ms >= s->last_active_ms &&
                                now_ms - s->last_active_ms >= limit_ms);
            int total_expired = (s->req_start_ms != 0ULL &&
                                 now_ms >= s->req_start_ms &&
                                 now_ms - s->req_start_ms >= IPC_TOTAL_REQUEST_TIMEOUT_MS);
            if (idle_expired || total_expired) {
                slot_reset_srv(srv, s);
            }
        }

        if (srv->ctx && now_ms >= last_flush_ms && now_ms - last_flush_ms >= IPC_FLUSH_INTERVAL_MS) {
            bgm4_queue_state_t *qs = bgm4_daemon_queue(srv->ctx);
            if (qs) {
                (void)queue_state_flush_if_dirty(qs, 0);
            }
            last_flush_ms = now_ms;
        }
    }

    for (int i = 0; i < BGM4_IPC_MAX_CLIENTS; i++) {
        slot_reset_srv(srv, &srv->slots[i]);
    }
    if (srv->ctx) {
        bgm4_queue_state_t *qs = bgm4_daemon_queue(srv->ctx);
        if (qs) {
            (void)queue_state_flush_if_dirty(qs, 0);
        }
    }

    pthread_mutex_lock(&srv->join_mu);
    srv->thread_done = 1;
    pthread_cond_broadcast(&srv->join_cv);
    pthread_mutex_unlock(&srv->join_mu);
    return NULL;
}

bgm4_ipc_server_t *ipc_server_create(bgm4_daemon_ctx_t *ctx, uint16_t port, const char *token) {
    bgm4_ipc_server_t *srv = (bgm4_ipc_server_t *)calloc(1, sizeof(*srv));
    if (!srv) return NULL;
    srv->ctx = ctx;
    srv->req_port = port;
    atomic_store(&srv->bound_port, port);
    srv->listen_fd = -1;
    srv->wake_pipe[0] = -1;
    srv->wake_pipe[1] = -1;
    atomic_store(&srv->stop_requested, 0);
    for (int i = 0; i < BGM4_IPC_MAX_CLIENTS; i++) {
        srv->slots[i].fd = -1;
    }
    if (token && token[0] != '\0') {
        copy_str(srv->token, sizeof(srv->token), token);
    } else if (ctx) {
        const char *dtok = bgm4_daemon_token(ctx);
        if (dtok) copy_str(srv->token, sizeof(srv->token), dtok);
    }
    if (pthread_mutex_init(&srv->join_mu, NULL) != 0) {
        free(srv);
        return NULL;
    }
    if (pthread_cond_init(&srv->join_cv, NULL) != 0) {
        pthread_mutex_destroy(&srv->join_mu);
        free(srv);
        return NULL;
    }
    if (pthread_mutex_init(&srv->browse_mu, NULL) != 0) {
        pthread_cond_destroy(&srv->join_cv);
        pthread_mutex_destroy(&srv->join_mu);
        free(srv);
        return NULL;
    }
    if (pthread_cond_init(&srv->browse_cv, NULL) != 0) {
        pthread_mutex_destroy(&srv->browse_mu);
        pthread_cond_destroy(&srv->join_cv);
        pthread_mutex_destroy(&srv->join_mu);
        free(srv);
        return NULL;
    }
    return srv;
}

int ipc_server_bind(bgm4_ipc_server_t *srv) {
    if (!srv) return -EINVAL;
    if (srv->listen_fd >= 0) return 0;

    int created_pipe = 0;
    if (srv->wake_pipe[0] < 0 || srv->wake_pipe[1] < 0) {
        if (pipe(srv->wake_pipe) != 0) {
            return -errno;
        }
        created_pipe = 1;
        if (set_nonblock_cloexec(srv->wake_pipe[0]) != 0 ||
            set_nonblock_cloexec(srv->wake_pipe[1]) != 0) {
            int err = (errno != 0) ? -errno : -EINVAL;
            close(srv->wake_pipe[0]);
            close(srv->wake_pipe[1]);
            srv->wake_pipe[0] = srv->wake_pipe[1] = -1;
            return err;
        }
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        int err = -errno;
        if (created_pipe) {
            close(srv->wake_pipe[0]);
            close(srv->wake_pipe[1]);
            srv->wake_pipe[0] = srv->wake_pipe[1] = -1;
        }
        return err;
    }
    int opt = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(srv->req_port);
    if (inet_pton(AF_INET, BGM4_IPC_HOST, &addr.sin_addr) != 1 ||
        bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(fd, BGM4_IPC_MAX_CLIENTS) != 0 ||
        set_nonblock_cloexec(fd) != 0) {
        int err = (errno != 0) ? -errno : -EINVAL;
        close(fd);
        if (created_pipe) {
            close(srv->wake_pipe[0]);
            close(srv->wake_pipe[1]);
            srv->wake_pipe[0] = srv->wake_pipe[1] = -1;
        }
        return err;
    }

    struct sockaddr_in bound;
    socklen_t blen = sizeof(bound);
    if (getsockname(fd, (struct sockaddr *)&bound, &blen) == 0) {
        atomic_store(&srv->bound_port, ntohs(bound.sin_port));
    }

    srv->listen_fd = fd;
    return 0;
}

int ipc_server_start(bgm4_ipc_server_t *srv) {
    if (!srv) return -EINVAL;
    if (srv->thread_started) return 0;

    if (srv->listen_fd < 0) {
        int bind_rc = ipc_server_bind(srv);
        if (bind_rc != 0) {
            return bind_rc;
        }
    }

    atomic_store(&srv->stop_requested, 0);
    pthread_mutex_lock(&srv->join_mu);
    srv->thread_done = 0;
    srv->browse_thread_done = 0;
    pthread_mutex_unlock(&srv->join_mu);

    int brc = bgm4_thread_spawn(&srv->browse_thread, BGM4_DEFAULT_THREAD_STACK,
                                "bgm4_browse", ipc_browse_thread, srv);
    if (brc != 0) {
        close(srv->listen_fd);
        srv->listen_fd = -1;
        close(srv->wake_pipe[0]);
        close(srv->wake_pipe[1]);
        srv->wake_pipe[0] = srv->wake_pipe[1] = -1;
        return brc;
    }
    srv->browse_thread_started = 1;

    int rc = bgm4_thread_spawn(&srv->thread, BGM4_DEFAULT_THREAD_STACK,
                               "bgm4_ipc", ipc_server_thread, srv);
    if (rc != 0) {
        ipc_server_request_stop(srv);
        (void)pthread_join(srv->browse_thread, NULL);
        srv->browse_thread_started = 0;
        close(srv->listen_fd);
        srv->listen_fd = -1;
        close(srv->wake_pipe[0]);
        close(srv->wake_pipe[1]);
        srv->wake_pipe[0] = srv->wake_pipe[1] = -1;
        return rc;
    }
    srv->thread_started = 1;
    return 0;
}

void ipc_server_request_stop(bgm4_ipc_server_t *srv) {
    if (!srv) return;
    atomic_store(&srv->stop_requested, 1);
    pthread_mutex_lock(&srv->browse_mu);
    pthread_cond_broadcast(&srv->browse_cv);
    pthread_mutex_unlock(&srv->browse_mu);
    if (srv->wake_pipe[1] >= 0) {
        char b = 1;
        ssize_t ignored = write(srv->wake_pipe[1], &b, 1);
        (void)ignored;
    }
}

int ipc_server_join(bgm4_ipc_server_t *srv, uint32_t timeout_ms) {
    if (!srv) return -EINVAL;
    if (!srv->thread_started && !srv->browse_thread_started) return 0;
    ipc_server_request_stop(srv);

    if (timeout_ms > 0) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += (time_t)(timeout_ms / 1000U);
        ts.tv_nsec += (long)(timeout_ms % 1000U) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_mutex_lock(&srv->join_mu);
        int rc = 0;
        while (((srv->thread_started && !srv->thread_done) ||
                (srv->browse_thread_started && !srv->browse_thread_done)) &&
               rc == 0) {
            rc = pthread_cond_timedwait(&srv->join_cv, &srv->join_mu, &ts);
        }
        int done = (!srv->thread_started || srv->thread_done) &&
                   (!srv->browse_thread_started || srv->browse_thread_done);
        pthread_mutex_unlock(&srv->join_mu);
        if (!done) {
            return -ETIMEDOUT;
        }
    }

    if (srv->thread_started) {
        (void)pthread_join(srv->thread, NULL);
        srv->thread_started = 0;
    }
    if (srv->browse_thread_started) {
        (void)pthread_join(srv->browse_thread, NULL);
        srv->browse_thread_started = 0;
    }
    if (srv->listen_fd >= 0) {
        close(srv->listen_fd);
        srv->listen_fd = -1;
    }
    if (srv->wake_pipe[0] >= 0) {
        close(srv->wake_pipe[0]);
        srv->wake_pipe[0] = -1;
    }
    if (srv->wake_pipe[1] >= 0) {
        close(srv->wake_pipe[1]);
        srv->wake_pipe[1] = -1;
    }
    return 0;
}

uint16_t ipc_server_get_port(const bgm4_ipc_server_t *srv) {
    if (!srv) return 0;
    return atomic_load(&srv->bound_port);
}

void ipc_server_destroy(bgm4_ipc_server_t *srv) {
    if (!srv) return;
    if (srv->thread_started || srv->browse_thread_started) {
        if (ipc_server_join(srv, 500) != 0) {
            bgm4_log(BGM4_LOG_WARN, "ipc_server_destroy skipping free while thread active");
            return;
        }
    }
    for (int i = 0; i < BGM4_IPC_MAX_CLIENTS; i++) {
        slot_reset_srv(srv, &srv->slots[i]);
    }
    ipc_free(srv->browse_tracks, srv->browse_tracks_used_flex);
    srv->browse_tracks = NULL;
    srv->browse_tracks_used_flex = 0;
    if (srv->listen_fd >= 0) close(srv->listen_fd);
    if (srv->wake_pipe[0] >= 0) close(srv->wake_pipe[0]);
    if (srv->wake_pipe[1] >= 0) close(srv->wake_pipe[1]);
    pthread_cond_destroy(&srv->browse_cv);
    pthread_mutex_destroy(&srv->browse_mu);
    pthread_cond_destroy(&srv->join_cv);
    pthread_mutex_destroy(&srv->join_mu);
    free(srv);
}
