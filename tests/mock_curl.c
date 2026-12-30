#define _POSIX_C_SOURCE 200809L

#include "third_party/curl_mbedtls/host_shim/curl/curl.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/* Deterministic mock libcurl for host unit/integration tests.
 * Supports:
 * - curl_multi_poll/wakeup with self-pipe
 * - CURL_WRITEFUNC_PAUSE + curl_easy_pause(CURLPAUSE_CONT) backpressure
 * - ICY 200 OK headers and 1-byte split write callbacks
 * - configurable response script via test hooks
 */

typedef struct mock_easy {
    char *url;
    char *errbuf;
    curl_write_callback write_cb;
    void *write_data;
    curl_write_callback header_cb;
    void *header_data;
    curl_xferinfo_callback xfer_cb;
    void *xfer_data;
    void *priv;
    struct curl_slist *headers;
    struct curl_slist *aliases;
    long response_code;
    long connect_timeout_ms;
    long timeout_ms;
    long nosignal;
    long ssl_verifypeer;
    long ssl_verifyhost;
    long fresh_connect;
    long protocols_mask;
    long redir_protocols_mask;
    char *cainfo;
    char *range_hdr;
    char *protocols;
    char *redir_protocols;
    char content_type[128];
    int64_t content_length;
    struct curl_blob cainfo_blob;
    _Atomic int paused;
    int done;
    int in_multi;
    CURLcode result;

    /* Scripted payload state (owned copies so mock_curl_reset() never UAFs active streams) */
    uint8_t *resp_headers;
    size_t resp_headers_len;
    int headers_sent;
    uint8_t *resp_body;
    size_t resp_body_len;
    size_t resp_pos;
    size_t chunk_size;
    int stall_forever;
    char effective_url_override[256];
    struct mock_easy *next;
} mock_easy_t;

typedef struct mock_multi {
    pthread_mutex_t mu;
    int wake_pipe[2];
    mock_easy_t *handles;
    CURLMsg pending_msg;
    int has_msg;
    mock_easy_t *done_queue[16];
    CURLcode done_codes[16];
    int done_head;
    int done_tail;
} mock_multi_t;

typedef struct {
    char match_substr[128];
    uint8_t *headers;
    size_t headers_len;
    uint8_t *body;
    size_t body_len;
    long http_code;
    size_t chunk_size;
    int stall_forever;
    CURLcode force_err;
    int max_uses;
    int uses;
    char effective_url_override[256];
} mock_route_t;

static pthread_mutex_t g_mock_mu = PTHREAD_MUTEX_INITIALIZER;
static mock_route_t g_routes[32];
static size_t g_route_count = 0;
static int g_global_inits = 0;
static int g_pause_events = 0;
static int g_resume_events = 0;
static int g_cainfo_blob_seen = 0;
static int g_redir_restricted_seen = 0;
static int g_icy_alias_seen = 0;
static int g_nosignal_seen = 0;
static int g_total_requests = 0;
static int g_fresh_connect_seen = 0;
static int g_fail_pause_count = 0;
static int g_fail_low_speed_count = 0;
static char g_last_range[64];

void mock_curl_reset(void) {
    pthread_mutex_lock(&g_mock_mu);
    for (size_t i = 0; i < g_route_count; i++) {
        free(g_routes[i].headers);
        free(g_routes[i].body);
    }
    memset(g_routes, 0, sizeof(g_routes));
    g_route_count = 0;
    g_pause_events = 0;
    g_resume_events = 0;
    g_cainfo_blob_seen = 0;
    g_redir_restricted_seen = 0;
    g_icy_alias_seen = 0;
    g_nosignal_seen = 0;
    g_total_requests = 0;
    g_fresh_connect_seen = 0;
    g_fail_pause_count = 0;
    g_fail_low_speed_count = 0;
    g_last_range[0] = '\0';
    pthread_mutex_unlock(&g_mock_mu);
}

void mock_curl_fail_next_pause(int count) {
    pthread_mutex_lock(&g_mock_mu);
    g_fail_pause_count = count > 0 ? count : 0;
    pthread_mutex_unlock(&g_mock_mu);
}

void mock_curl_fail_next_low_speed_setopt(int count) {
    pthread_mutex_lock(&g_mock_mu);
    g_fail_low_speed_count = count > 0 ? count : 0;
    pthread_mutex_unlock(&g_mock_mu);
}

int mock_curl_add_route_ex(const char *match_substr, const char *headers,
                           const uint8_t *body, size_t body_len,
                           long http_code, size_t chunk_size,
                           int stall_forever, CURLcode force_err,
                           int max_uses, const char *effective_url_override) {
    pthread_mutex_lock(&g_mock_mu);
    if (g_route_count >= 32) {
        pthread_mutex_unlock(&g_mock_mu);
        return -1;
    }
    mock_route_t *r = &g_routes[g_route_count++];
    memset(r, 0, sizeof(*r));
    if (match_substr) {
        strncpy(r->match_substr, match_substr, sizeof(r->match_substr) - 1);
    }
    if (headers) {
        r->headers_len = strlen(headers);
        r->headers = (uint8_t *)malloc(r->headers_len + 1);
        if (r->headers) memcpy(r->headers, headers, r->headers_len + 1);
    }
    if (body && body_len > 0) {
        r->body = (uint8_t *)malloc(body_len);
        if (r->body) memcpy(r->body, body, body_len);
        r->body_len = body_len;
    }
    r->http_code = http_code;
    r->chunk_size = chunk_size > 0 ? chunk_size : 4096;
    r->stall_forever = stall_forever;
    r->force_err = force_err;
    r->max_uses = max_uses;
    if (effective_url_override) {
        strncpy(r->effective_url_override, effective_url_override,
                sizeof(r->effective_url_override) - 1);
    }
    pthread_mutex_unlock(&g_mock_mu);
    return 0;
}

int mock_curl_add_route(const char *match_substr, const char *headers,
                        const uint8_t *body, size_t body_len,
                        long http_code, size_t chunk_size,
                        int stall_forever, CURLcode force_err) {
    return mock_curl_add_route_ex(match_substr, headers, body, body_len,
                                  http_code, chunk_size, stall_forever,
                                  force_err, 0, NULL);
}

void mock_curl_get_extra_stats(int *total_requests, int *fresh_connect_seen) {
    pthread_mutex_lock(&g_mock_mu);
    if (total_requests) *total_requests = g_total_requests;
    if (fresh_connect_seen) *fresh_connect_seen = g_fresh_connect_seen;
    pthread_mutex_unlock(&g_mock_mu);
}

void mock_curl_get_last_range(char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    pthread_mutex_lock(&g_mock_mu);
    strncpy(out, g_last_range, out_sz - 1U);
    out[out_sz - 1U] = '\0';
    pthread_mutex_unlock(&g_mock_mu);
}

void mock_curl_get_stats(int *pause_events, int *resume_events, int *cainfo_seen,
                         int *redir_restricted, int *icy_alias, int *nosignal) {
    pthread_mutex_lock(&g_mock_mu);
    if (pause_events) *pause_events = g_pause_events;
    if (resume_events) *resume_events = g_resume_events;
    if (cainfo_seen) *cainfo_seen = g_cainfo_blob_seen;
    if (redir_restricted) *redir_restricted = g_redir_restricted_seen;
    if (icy_alias) *icy_alias = g_icy_alias_seen;
    if (nosignal) *nosignal = g_nosignal_seen;
    pthread_mutex_unlock(&g_mock_mu);
}

static void parse_mock_content_type(mock_easy_t *e) {
    e->content_type[0] = '\0';
    if (!e->resp_headers || e->resp_headers_len == 0) {
        return;
    }
    const char *p = (const char *)e->resp_headers;
    const char *end = p + e->resp_headers_len;
    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        const char *line_end = nl ? nl : end;
        size_t len = (size_t)(line_end - p);
        if (len > 12U && strncasecmp(p, "content-type", 12) == 0) {
            size_t pos = 12U;
            while (pos < len && (p[pos] == ' ' || p[pos] == '\t')) pos++;
            if (pos < len && p[pos] == ':') {
                pos++;
                while (pos < len && (p[pos] == ' ' || p[pos] == '\t')) pos++;
                size_t val_end = len;
                while (val_end > pos && (p[val_end - 1] == '\r' || p[val_end - 1] == '\n' ||
                                         p[val_end - 1] == ' ' || p[val_end - 1] == '\t')) {
                    val_end--;
                }
                size_t copy_n = val_end - pos;
                if (copy_n >= sizeof(e->content_type)) {
                    copy_n = sizeof(e->content_type) - 1U;
                }
                memcpy(e->content_type, p + pos, copy_n);
                e->content_type[copy_n] = '\0';
                return;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
}

static void parse_mock_content_length(mock_easy_t *e) {
    e->content_length = -1;
    if (!e->resp_headers || e->resp_headers_len == 0) {
        return;
    }
    const char *p = (const char *)e->resp_headers;
    const char *end = p + e->resp_headers_len;
    while (p < end) {
        const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
        const char *line_end = nl ? nl : end;
        size_t len = (size_t)(line_end - p);
        if (len > 14U && strncasecmp(p, "content-length", 14) == 0) {
            size_t pos = 14U;
            while (pos < len && (p[pos] == ' ' || p[pos] == '\t')) pos++;
            if (pos < len && p[pos] == ':') {
                pos++;
                while (pos < len && (p[pos] == ' ' || p[pos] == '\t')) pos++;
                size_t digits = 0;
                int64_t val = 0;
                while (pos < len && isdigit((unsigned char)p[pos])) {
                    int digit = p[pos] - '0';
                    if (val > (INT64_MAX - digit) / 10) {
                        return;
                    }
                    val = val * 10 + digit;
                    digits++;
                    pos++;
                }
                while (pos < len && (p[pos] == ' ' || p[pos] == '\t' ||
                                     p[pos] == '\r' || p[pos] == '\n')) {
                    pos++;
                }
                if (digits > 0 && pos == len) {
                    e->content_length = val;
                }
                return;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
}

static void bind_route_locked(mock_easy_t *e) {
    free(e->resp_headers);
    free(e->resp_body);
    e->resp_headers = NULL;
    e->resp_headers_len = 0;
    e->resp_body = NULL;
    e->resp_body_len = 0;
    e->resp_pos = 0;
    e->headers_sent = 0;
    e->chunk_size = 4096;
    e->response_code = 404;
    e->stall_forever = 0;
    e->result = CURLE_OK;
    e->content_type[0] = '\0';
    e->content_length = -1;
    e->effective_url_override[0] = '\0';
    g_total_requests++;

    if (!e->url) return;
    for (size_t i = 0; i < g_route_count; i++) {
        if (g_routes[i].max_uses > 0 && g_routes[i].uses >= g_routes[i].max_uses) {
            continue;
        }
        if (g_routes[i].match_substr[0] == '\0' || strstr(e->url, g_routes[i].match_substr) != NULL) {
            g_routes[i].uses++;
            if (g_routes[i].headers && g_routes[i].headers_len > 0) {
                e->resp_headers = (uint8_t *)malloc(g_routes[i].headers_len + 1U);
                if (e->resp_headers) {
                    memcpy(e->resp_headers, g_routes[i].headers, g_routes[i].headers_len + 1U);
                    e->resp_headers_len = g_routes[i].headers_len;
                }
            }
            if (g_routes[i].body && g_routes[i].body_len > 0) {
                e->resp_body = (uint8_t *)malloc(g_routes[i].body_len);
                if (e->resp_body) {
                    memcpy(e->resp_body, g_routes[i].body, g_routes[i].body_len);
                    e->resp_body_len = g_routes[i].body_len;
                }
            }
            e->response_code = g_routes[i].http_code;
            e->chunk_size = g_routes[i].chunk_size;
            e->stall_forever = g_routes[i].stall_forever;
            e->result = g_routes[i].force_err;
            strncpy(e->effective_url_override, g_routes[i].effective_url_override,
                    sizeof(e->effective_url_override) - 1);
            parse_mock_content_type(e);
            parse_mock_content_length(e);
            strncpy(g_last_range, e->range_hdr ? e->range_hdr : "", sizeof(g_last_range) - 1U);
            g_last_range[sizeof(g_last_range) - 1U] = '\0';
            return;
        }
    }
}

CURLcode curl_global_init(long flags) {
    (void)flags;
    pthread_mutex_lock(&g_mock_mu);
    g_global_inits++;
    pthread_mutex_unlock(&g_mock_mu);
    return CURLE_OK;
}

void curl_global_cleanup(void) {
    pthread_mutex_lock(&g_mock_mu);
    if (g_global_inits > 0) g_global_inits--;
    pthread_mutex_unlock(&g_mock_mu);
}

CURL *curl_easy_init(void) {
    mock_easy_t *e = (mock_easy_t *)calloc(1, sizeof(*e));
    return e;
}

void curl_easy_cleanup(CURL *curl) {
    mock_easy_t *e = (mock_easy_t *)curl;
    if (!e) return;
    free(e->resp_headers);
    free(e->resp_body);
    free(e->url);
    free(e->cainfo);
    free(e->range_hdr);
    free(e->protocols);
    free(e->redir_protocols);
    free(e);
}

CURLcode curl_easy_setopt(CURL *curl, CURLoption option, ...) {
    mock_easy_t *e = (mock_easy_t *)curl;
    if (!e) return CURLE_WRITE_ERROR;
    va_list ap;
    va_start(ap, option);
    switch (option) {
        case CURLOPT_URL: {
            const char *s = va_arg(ap, const char *);
            free(e->url);
            e->url = s ? strdup(s) : NULL;
            break;
        }
        case CURLOPT_WRITEDATA:
            e->write_data = va_arg(ap, void *);
            break;
        case CURLOPT_WRITEFUNCTION:
            e->write_cb = va_arg(ap, curl_write_callback);
            break;
        case CURLOPT_HEADERDATA:
            e->header_data = va_arg(ap, void *);
            break;
        case CURLOPT_HEADERFUNCTION:
            e->header_cb = va_arg(ap, curl_write_callback);
            break;
        case CURLOPT_XFERINFODATA:
            e->xfer_data = va_arg(ap, void *);
            break;
        case CURLOPT_XFERINFOFUNCTION:
            e->xfer_cb = va_arg(ap, curl_xferinfo_callback);
            break;
        case CURLOPT_ERRORBUFFER:
            e->errbuf = va_arg(ap, char *);
            break;
        case CURLOPT_PRIVATE:
            e->priv = va_arg(ap, void *);
            break;
        case CURLOPT_HTTPHEADER:
            e->headers = va_arg(ap, struct curl_slist *);
            break;
        case CURLOPT_HTTP200ALIASES:
            e->aliases = va_arg(ap, struct curl_slist *);
            for (struct curl_slist *n = e->aliases; n; n = n->next) {
                if (n->data && strcmp(n->data, "ICY 200 OK") == 0) {
                    pthread_mutex_lock(&g_mock_mu);
                    g_icy_alias_seen++;
                    pthread_mutex_unlock(&g_mock_mu);
                }
            }
            break;
        case CURLOPT_NOSIGNAL:
            e->nosignal = va_arg(ap, long);
            if (e->nosignal) {
                pthread_mutex_lock(&g_mock_mu);
                g_nosignal_seen++;
                pthread_mutex_unlock(&g_mock_mu);
            }
            break;
        case CURLOPT_TIMEOUT_MS:
            e->timeout_ms = va_arg(ap, long);
            break;
        case CURLOPT_CONNECTTIMEOUT_MS:
            e->connect_timeout_ms = va_arg(ap, long);
            break;
        case CURLOPT_SSL_VERIFYPEER:
            e->ssl_verifypeer = va_arg(ap, long);
            break;
        case CURLOPT_SSL_VERIFYHOST:
            e->ssl_verifyhost = va_arg(ap, long);
            break;
        case CURLOPT_FRESH_CONNECT:
            e->fresh_connect = va_arg(ap, long);
            if (e->fresh_connect) {
                pthread_mutex_lock(&g_mock_mu);
                g_fresh_connect_seen++;
                pthread_mutex_unlock(&g_mock_mu);
            }
            break;
        case CURLOPT_CAINFO: {
            const char *s = va_arg(ap, const char *);
            free(e->cainfo);
            e->cainfo = s ? strdup(s) : NULL;
            break;
        }
        case CURLOPT_RANGE: {
            const char *s = va_arg(ap, const char *);
            free(e->range_hdr);
            e->range_hdr = s ? strdup(s) : NULL;
            pthread_mutex_lock(&g_mock_mu);
            if (s) {
                strncpy(g_last_range, s, sizeof(g_last_range) - 1U);
                g_last_range[sizeof(g_last_range) - 1U] = '\0';
            } else {
                g_last_range[0] = '\0';
            }
            pthread_mutex_unlock(&g_mock_mu);
            break;
        }
        case CURLOPT_CAINFO_BLOB: {
            const struct curl_blob *b = va_arg(ap, const struct curl_blob *);
            if (b && b->data && b->len > 1000) {
                e->cainfo_blob = *b;
                pthread_mutex_lock(&g_mock_mu);
                g_cainfo_blob_seen++;
                pthread_mutex_unlock(&g_mock_mu);
            }
            break;
        }
        case CURLOPT_REDIR_PROTOCOLS: {
            long mask = va_arg(ap, long);
            e->redir_protocols_mask = mask;
            if (mask == (CURLPROTO_HTTP | CURLPROTO_HTTPS) || mask == CURLPROTO_HTTPS) {
                pthread_mutex_lock(&g_mock_mu);
                g_redir_restricted_seen++;
                pthread_mutex_unlock(&g_mock_mu);
            }
            break;
        }
        case CURLOPT_PROTOCOLS:
            e->protocols_mask = va_arg(ap, long);
            break;
        case CURLOPT_REDIR_PROTOCOLS_STR: {
            const char *s = va_arg(ap, const char *);
            free(e->redir_protocols);
            e->redir_protocols = s ? strdup(s) : NULL;
            if (s && (strcmp(s, "http,https") == 0 || strcmp(s, "https") == 0)) {
                pthread_mutex_lock(&g_mock_mu);
                g_redir_restricted_seen++;
                pthread_mutex_unlock(&g_mock_mu);
            }
            break;
        }
        case CURLOPT_PROTOCOLS_STR: {
            const char *s = va_arg(ap, const char *);
            free(e->protocols);
            e->protocols = s ? strdup(s) : NULL;
            break;
        }
        case CURLOPT_LOW_SPEED_TIME: {
            long v = va_arg(ap, long);
            if (v > 0L) {
                pthread_mutex_lock(&g_mock_mu);
                if (g_fail_low_speed_count > 0) {
                    g_fail_low_speed_count--;
                    pthread_mutex_unlock(&g_mock_mu);
                    va_end(ap);
                    return CURLE_WRITE_ERROR;
                }
                pthread_mutex_unlock(&g_mock_mu);
            }
            break;
        }
        default:
            /* Ignore numeric flags like FOLLOWLOCATION, MAXREDIRS, NOPROGRESS, LOW_SPEED_*. */
            (void)va_arg(ap, void *);
            break;
    }
    va_end(ap);
    return CURLE_OK;
}

static int step_easy(mock_easy_t *e, CURLcode *out_res) {
    if (e->done) {
        *out_res = e->result;
        return 1;
    }
    if (e->xfer_cb && e->xfer_cb(e->xfer_data, (int64_t)e->resp_body_len, (int64_t)e->resp_pos, 0, 0) != 0) {
        e->done = 1;
        e->result = CURLE_ABORTED_BY_CALLBACK;
        *out_res = e->result;
        return 1;
    }
    if (atomic_load(&e->paused)) {
        return 0;
    }
    if (e->stall_forever) {
        return 0;
    }
    if (!e->headers_sent) {
        e->headers_sent = 1;
        if (e->header_cb && e->resp_headers && e->resp_headers_len > 0) {
            const char *p = (const char *)e->resp_headers;
            const char *end = p + e->resp_headers_len;
            while (p < end) {
                const char *nl = (const char *)memchr(p, '\n', (size_t)(end - p));
                size_t l = nl ? (size_t)(nl - p + 1) : (size_t)(end - p);
                e->header_cb((char *)p, 1, l, e->header_data);
                p += l;
            }
        }
        if (e->result != CURLE_OK && e->resp_body_len == 0) {
            e->done = 1;
            *out_res = e->result;
            return 1;
        }
    }
    if (e->resp_pos < e->resp_body_len) {
        size_t n = e->resp_body_len - e->resp_pos;
        if (n > e->chunk_size) n = e->chunk_size;
        if (e->write_cb) {
            size_t r = e->write_cb((char *)(e->resp_body + e->resp_pos), 1, n, e->write_data);
            if (r == CURL_WRITEFUNC_PAUSE) {
                atomic_store(&e->paused, 1);
                pthread_mutex_lock(&g_mock_mu);
                g_pause_events++;
                pthread_mutex_unlock(&g_mock_mu);
                return 0;
            }
            if (r != n) {
                e->done = 1;
                e->result = CURLE_WRITE_ERROR;
                *out_res = e->result;
                return 1;
            }
        }
        e->resp_pos += n;
        return 0;
    }
    e->done = 1;
    *out_res = e->result;
    return 1;
}

CURLcode curl_easy_perform(CURL *curl) {
    mock_easy_t *e = (mock_easy_t *)curl;
    if (!e) return CURLE_COULDNT_CONNECT;
    pthread_mutex_lock(&g_mock_mu);
    bind_route_locked(e);
    pthread_mutex_unlock(&g_mock_mu);
    CURLcode rc = CURLE_OK;
    long elapsed_ms = 0;
    long limit_ms = (e->timeout_ms > 0) ? e->timeout_ms : 5000L;
    while (!step_easy(e, &rc)) {
        if (atomic_load(&e->paused)) {
            return CURLE_OPERATION_TIMEDOUT;
        }
        if (e->stall_forever) {
            if (elapsed_ms >= limit_ms) {
                if (e->errbuf && e->errbuf[0] == '\0') {
                    snprintf(e->errbuf, CURL_ERROR_SIZE, "mock curl err %d for %s",
                             (int)CURLE_OPERATION_TIMEDOUT, e->url);
                }
                return CURLE_OPERATION_TIMEDOUT;
            }
            struct timespec ts = { 0, 10000000L }; /* 10 ms poll interval for xfer_cb abort */
            nanosleep(&ts, NULL);
            elapsed_ms += 10L;
        }
    }
    if (rc != CURLE_OK && e->errbuf && e->errbuf[0] == '\0') {
        snprintf(e->errbuf, CURL_ERROR_SIZE, "mock curl err %d for %s", (int)rc, e->url);
    }
    return rc;
}

CURLcode curl_easy_getinfo(CURL *curl, int info, ...) {
    mock_easy_t *e = (mock_easy_t *)curl;
    va_list ap;
    va_start(ap, info);
    if (info == CURLINFO_RESPONSE_CODE) {
        long *out = va_arg(ap, long *);
        if (out) *out = e ? e->response_code : 0;
    } else if (info == CURLINFO_EFFECTIVE_URL) {
        const char **out = va_arg(ap, const char **);
        if (out) {
            *out = (e && e->effective_url_override[0] != '\0')
                   ? e->effective_url_override
                   : (e ? e->url : NULL);
        }
    } else if (info == CURLINFO_CONTENT_TYPE) {
        const char **out = va_arg(ap, const char **);
        if (out) *out = (e && e->content_type[0] != '\0') ? e->content_type : NULL;
    } else if (info == CURLINFO_CONTENT_LENGTH_DOWNLOAD_T) {
        curl_off_t *out = va_arg(ap, curl_off_t *);
        if (out) *out = e ? (curl_off_t)e->content_length : (curl_off_t)-1;
    }
    va_end(ap);
    return CURLE_OK;
}

CURLcode curl_easy_pause(CURL *handle, int bitmask) {
    mock_easy_t *e = (mock_easy_t *)handle;
    if (!e) return CURLE_WRITE_ERROR;
    if (bitmask == CURLPAUSE_CONT) {
        pthread_mutex_lock(&g_mock_mu);
        if (g_fail_pause_count > 0) {
            g_fail_pause_count--;
            pthread_mutex_unlock(&g_mock_mu);
            return CURLE_WRITE_ERROR;
        }
        pthread_mutex_unlock(&g_mock_mu);
        if (atomic_exchange(&e->paused, 0)) {
            pthread_mutex_lock(&g_mock_mu);
            g_resume_events++;
            pthread_mutex_unlock(&g_mock_mu);
        }
    } else if (bitmask & CURLPAUSE_RECV) {
        atomic_store(&e->paused, 1);
    }
    return CURLE_OK;
}

const char *curl_easy_strerror(CURLcode code) {
    switch (code) {
        case CURLE_OK: return "ok";
        case CURLE_COULDNT_CONNECT: return "could not connect";
        case CURLE_ABORTED_BY_CALLBACK: return "aborted";
        case CURLE_OPERATION_TIMEDOUT: return "timed out";
        case CURLE_WRITE_ERROR: return "write error";
        case CURLE_RECV_ERROR: return "recv error";
        default: return "mock curl error";
    }
}

CURLM *curl_multi_init(void) {
    mock_multi_t *m = (mock_multi_t *)calloc(1, sizeof(*m));
    if (!m) return NULL;
    pthread_mutex_init(&m->mu, NULL);
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, m->wake_pipe) != 0) {
        pthread_mutex_destroy(&m->mu);
        free(m);
        return NULL;
    }
    struct timeval tv = { 0, 0 };
    (void)tv;
    return m;
}

CURLMcode curl_multi_cleanup(CURLM *multi_handle) {
    mock_multi_t *m = (mock_multi_t *)multi_handle;
    if (!m) return CURLM_BAD_HANDLE;
    close(m->wake_pipe[0]);
    close(m->wake_pipe[1]);
    pthread_mutex_destroy(&m->mu);
    free(m);
    return CURLM_OK;
}

CURLMcode curl_multi_add_handle(CURLM *multi_handle, CURL *curl_handle) {
    mock_multi_t *m = (mock_multi_t *)multi_handle;
    mock_easy_t *e = (mock_easy_t *)curl_handle;
    if (!m || !e) return CURLM_BAD_HANDLE;
    pthread_mutex_lock(&g_mock_mu);
    bind_route_locked(e);
    pthread_mutex_unlock(&g_mock_mu);
    pthread_mutex_lock(&m->mu);
    e->in_multi = 1;
    e->next = m->handles;
    m->handles = e;
    pthread_mutex_unlock(&m->mu);
    return CURLM_OK;
}

CURLMcode curl_multi_remove_handle(CURLM *multi_handle, CURL *curl_handle) {
    mock_multi_t *m = (mock_multi_t *)multi_handle;
    mock_easy_t *e = (mock_easy_t *)curl_handle;
    if (!m || !e) return CURLM_BAD_HANDLE;
    pthread_mutex_lock(&m->mu);
    mock_easy_t **pp = &m->handles;
    while (*pp) {
        if (*pp == e) {
            *pp = e->next;
            e->next = NULL;
            e->in_multi = 0;
            break;
        }
        pp = &(*pp)->next;
    }
    int dst = m->done_tail;
    for (int i = m->done_tail; i != m->done_head; i = (i + 1) % 16) {
        if (m->done_queue[i] != e) {
            m->done_queue[dst] = m->done_queue[i];
            m->done_codes[dst] = m->done_codes[i];
            dst = (dst + 1) % 16;
        }
    }
    m->done_head = dst;
    pthread_mutex_unlock(&m->mu);
    return CURLM_OK;
}

CURLMcode curl_multi_perform(CURLM *multi_handle, int *running_handles) {
    mock_multi_t *m = (mock_multi_t *)multi_handle;
    if (!m) return CURLM_BAD_HANDLE;
    int running = 0;
    pthread_mutex_lock(&m->mu);
    for (mock_easy_t *e = m->handles; e; e = e->next) {
        if (e->done) continue;
        CURLcode rc = CURLE_OK;
        if (step_easy(e, &rc)) {
            int next_h = (m->done_head + 1) % 16;
            if (next_h != m->done_tail) {
                m->done_queue[m->done_head] = e;
                m->done_codes[m->done_head] = rc;
                m->done_head = next_h;
            }
        } else {
            running++;
        }
    }
    pthread_mutex_unlock(&m->mu);
    if (running_handles) *running_handles = running;
    return CURLM_OK;
}

CURLMcode curl_multi_poll(CURLM *multi_handle, void *extra_fds, unsigned int extra_nfds,
                          int timeout_ms, int *numfds) {
    (void)extra_fds;
    (void)extra_nfds;
    mock_multi_t *m = (mock_multi_t *)multi_handle;
    if (!m) return CURLM_BAD_HANDLE;
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(m->wake_pipe[0], &rfds);
    int wait_ms = timeout_ms;
    pthread_mutex_lock(&m->mu);
    for (mock_easy_t *e = m->handles; e; e = e->next) {
        if (!e->done && !atomic_load(&e->paused) && !e->stall_forever) {
            wait_ms = 1;
            break;
        }
    }
    pthread_mutex_unlock(&m->mu);
    struct timeval tv;
    tv.tv_sec = wait_ms / 1000;
    tv.tv_usec = (wait_ms % 1000) * 1000;
    int r = select(m->wake_pipe[0] + 1, &rfds, NULL, NULL, &tv);
    if (r > 0 && FD_ISSET(m->wake_pipe[0], &rfds)) {
        char drain[64];
        ssize_t ignored = read(m->wake_pipe[0], drain, sizeof(drain));
        (void)ignored;
    }
    if (numfds) *numfds = r > 0 ? r : 0;
    return CURLM_OK;
}

CURLMcode curl_multi_wakeup(CURLM *multi_handle) {
    mock_multi_t *m = (mock_multi_t *)multi_handle;
    if (!m) return CURLM_BAD_HANDLE;
    char b = 1;
    ssize_t ignored = write(m->wake_pipe[1], &b, 1);
    (void)ignored;
    return CURLM_OK;
}

CURLMsg *curl_multi_info_read(CURLM *multi_handle, int *msgs_in_queue) {
    mock_multi_t *m = (mock_multi_t *)multi_handle;
    if (!m) return NULL;
    CURLMsg *out = NULL;
    pthread_mutex_lock(&m->mu);
    if (m->done_tail != m->done_head) {
        m->pending_msg.msg = CURLMSG_DONE;
        m->pending_msg.easy_handle = m->done_queue[m->done_tail];
        m->pending_msg.data.result = m->done_codes[m->done_tail];
        m->done_tail = (m->done_tail + 1) % 16;
        out = &m->pending_msg;
    }
    if (msgs_in_queue) {
        *msgs_in_queue = (m->done_head - m->done_tail + 16) % 16;
    }
    pthread_mutex_unlock(&m->mu);
    return out;
}

const char *curl_multi_strerror(CURLMcode code) {
    return code == CURLM_OK ? "ok" : "mock curl multi error";
}

struct curl_slist *curl_slist_append(struct curl_slist *list, const char *string) {
    struct curl_slist *node = (struct curl_slist *)calloc(1, sizeof(*node));
    if (!node) return list;
    node->data = string ? strdup(string) : NULL;
    if (!list) return node;
    struct curl_slist *cur = list;
    while (cur->next) cur = cur->next;
    cur->next = node;
    return list;
}

void curl_slist_free_all(struct curl_slist *list) {
    while (list) {
        struct curl_slist *nxt = list->next;
        free(list->data);
        free(list);
        list = nxt;
    }
}
