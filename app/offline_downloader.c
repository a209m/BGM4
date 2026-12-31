#define _POSIX_C_SOURCE 200809L

#include <stddef.h>
#include "app/app_internal.h"
#include "common/atomic_file.h"
#include "common/paths.h"
#include "common/ps4_runtime_hygiene.h"
#include "common/subsonic_auth.h"
#include "cJSON.h"
#include "cacert_bundle.h"

#include <ctype.h>
#include <curl/curl.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __ORBIS__
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0x0100
#endif
#else
#ifndef O_NOFOLLOW
#error "O_NOFOLLOW is required for safe cache file creation"
#endif
#endif

#define DL_QUEUE_CAP 64U
#define BGM4_OFFLINE_MAX_FILE_BYTES (256ULL * 1024ULL * 1024ULL)
#define BGM4_CONFIG_MAX_READ_BYTES  (512U * 1024U)

struct bgm4_offline_dl {
    bgm4_ipc_client_t *cli;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_cond_t exit_cv;
    int exit_cv_monotonic;
    int thread_exited;
    _Atomic int join_timed_out;
    pthread_t thread;
    int thread_started;
    _Atomic int stop_requested;
    _Atomic uint64_t cancel_gen;

    bgm4_track_t *queue;
    uint32_t head;
    uint32_t tail;
    uint32_t count;

    bgm4_dl_snapshot_t snap;
};

typedef struct {
    bgm4_offline_dl_t *dl;
    int fd;
    int write_err;
    uint64_t bytes_written;
    uint64_t cancel_gen;
    char content_type[128];
    int content_type_bad;
    int content_type_generic;
    uint8_t sniff_buf[512];
    size_t sniff_len;
    int sniff_done;
    char reject_reason[128];
} dl_xfer_ctx_t;

static _Atomic uint64_t g_part_seq = 0;

static pthread_once_t g_curl_init_once = PTHREAD_ONCE_INIT;

static void init_curl_global_once(void) {
    (void)curl_global_init(CURL_GLOBAL_DEFAULT);
}

#if !(defined(LIBCURL_VERSION_NUM) && LIBCURL_VERSION_NUM >= 0x074d00)
static pthread_mutex_t g_cacert_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_cacert_verified = 0;

static int ensure_cacert_file(const char *ca_path) {
    pthread_mutex_lock(&g_cacert_mu);
    struct stat ca_st;
    int st_ok = (stat(ca_path, &ca_st) == 0);
    int rc = 0;
    if (!g_cacert_verified || !st_ok || ca_st.st_size < 0 ||
        (size_t)ca_st.st_size != bgm4_cacert_pem_len) {
        int matches = 0;
        if (st_ok && ca_st.st_size >= 0 &&
            (size_t)ca_st.st_size == bgm4_cacert_pem_len) {
            char *buf = NULL;
            size_t blen = 0;
            if (bgm4_read_file_bounded(ca_path, bgm4_cacert_pem_len, &buf, &blen) == 0 && buf) {
                if (blen == bgm4_cacert_pem_len &&
                    memcmp(buf, bgm4_cacert_pem, bgm4_cacert_pem_len) == 0) {
                    matches = 1;
                }
            }
            free(buf);
        }
        if (!matches) {
            rc = bgm4_atomic_write_file(ca_path, bgm4_cacert_pem, bgm4_cacert_pem_len, 0644);
        }
        if (rc == 0) {
            g_cacert_verified = 1;
        }
    }
    pthread_mutex_unlock(&g_cacert_mu);
    return rc;
}
#endif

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

static uint32_t fnv1a_32(const char *s) {
    uint32_t h = 2166136261U;
    if (!s) return h;
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; ++p) {
        h ^= (uint32_t)(*p);
        h *= 16777619U;
    }
    return h;
}

static int is_url_delim(char c) {
    return isspace((unsigned char)c) || c == '"' || c == '\'' || c == ',' || c == ')';
}

static void sanitize_error_msg(const char *in, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    if (!in) {
        out[0] = '\0';
        return;
    }
    size_t j = 0;
    const char *p = in;
    int in_url = 0;
    while (*p != '\0' && j + 1U < out_sz) {
        if (p[0] == ':' && p[1] == '/' && p[2] == '/') {
            for (int k = 0; k < 3 && j + 1U < out_sz; k++) {
                out[j++] = *p++;
            }
            in_url = 1;
            const char *auth_end = p;
            const char *last_at = NULL;
            while (*auth_end != '\0' && !is_url_delim(*auth_end) &&
                   *auth_end != '/' && *auth_end != '?' && *auth_end != '#') {
                if (*auth_end == '@') last_at = auth_end;
                auth_end++;
            }
            if (last_at) {
                p = last_at + 1;
            }
            continue;
        }
        if (in_url) {
            if (*p == '?') {
                while (*p != '\0' && !is_url_delim(*p)) {
                    p++;
                }
                in_url = 0;
                continue;
            }
            if (is_url_delim(*p)) {
                in_url = 0;
            }
        }
        out[j++] = *p++;
    }
    out[j] = '\0';
}

static int ends_with(const char *s, const char *suffix) {
    size_t slen = strlen(s);
    size_t xlen = strlen(suffix);
    return slen >= xlen && strcmp(s + slen - xlen, suffix) == 0;
}

static int is_http_url(const char *url) {
    if (!url) return 0;
    return strncasecmp(url, "http://", 7) == 0 || strncasecmp(url, "https://", 8) == 0;
}

static const char *pick_ext(const bgm4_track_t *t) {
    switch (t->codec) {
    case BGM4_CODEC_MP3: return "mp3";
    case BGM4_CODEC_FLAC: return "flac";
    case BGM4_CODEC_WAV: return "wav";
    case BGM4_CODEC_VORBIS: return "ogg";
    default: break;
    }
    const char *end = t->url;
    while (*end != '\0' && *end != '?' && *end != '#') end++;
    const char *dot = NULL;
    for (const char *p = end; p > t->url && *p != '/'; p--) {
        if (*p == '.') {
            dot = p;
            break;
        }
    }
    if (dot) {
        size_t elen = (size_t)(end - (dot + 1));
        if (elen == 3 && strncasecmp(dot + 1, "mp3", 3) == 0) return "mp3";
        if (elen == 4 && strncasecmp(dot + 1, "flac", 4) == 0) return "flac";
        if (elen == 3 && strncasecmp(dot + 1, "wav", 3) == 0) return "wav";
        if (elen == 3 && strncasecmp(dot + 1, "ogg", 3) == 0) return "ogg";
        if (elen == 4 && strncasecmp(dot + 1, "opus", 4) == 0) return "opus";
    }
    return "bin";
}

int offline_dl_sweep_stale_parts(const char *cache_dir) {
    if (!cache_dir || cache_dir[0] != '/') return -EINVAL;
    if (!bgm4_path_is_allowed(cache_dir)) return -EACCES;

    DIR *dir = opendir(cache_dir);
    if (!dir) {
        if (errno == ENOENT) return 0;
        return -errno;
    }
    int removed = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        if (!ends_with(ent->d_name, ".part") && !ends_with(ent->d_name, ".tmp")) {
            continue;
        }
        char full[BGM4_MAX_PATH_LEN];
        int n = snprintf(full, sizeof(full), "%s/%s", cache_dir, ent->d_name);
        if (n < 0 || (size_t)n >= sizeof(full)) {
            continue;
        }
        if (!bgm4_path_is_allowed(full)) {
            continue;
        }
        struct stat st;
        if (lstat(full, &st) == 0 && S_ISREG(st.st_mode)) {
            if (unlink(full) == 0) {
                removed++;
            }
        }
    }
    closedir(dir);
    return removed;
}

static int is_bad_content_type(const char *raw) {
    if (!raw) return 0;
    while (*raw == ' ' || *raw == '\t') raw++;
    if (*raw == '\0') return 0;
    char mime[64];
    size_t len = 0;
    while (raw[len] != '\0' && raw[len] != ';' && raw[len] != ' ' &&
           raw[len] != '\t' && raw[len] != '\r' && raw[len] != '\n') {
        if (len + 1U >= sizeof(mime)) return 1;
        mime[len] = (char)tolower((unsigned char)raw[len]);
        len++;
    }
    mime[len] = '\0';
    if (len == 0) return 0;
    if (strncmp(mime, "text/", 5) == 0 ||
        strcmp(mime, "application/xml") == 0 ||
        strcmp(mime, "application/json") == 0 ||
        strcmp(mime, "application/xhtml+xml") == 0) {
        return 1;
    }
    if (strncmp(mime, "audio/", 6) == 0 ||
        strcmp(mime, "application/octet-stream") == 0 ||
        strcmp(mime, "application/ogg") == 0 ||
        strcmp(mime, "application/x-flac") == 0 ||
        strcmp(mime, "application/mp4") == 0 ||
        strcmp(mime, "video/mp4") == 0) {
        return 0;
    }
    return 1;
}

static int is_generic_content_type(const char *raw) {
    if (!raw) return 1;
    while (*raw == ' ' || *raw == '\t') raw++;
    if (*raw == '\0') return 1;
    char mime[64];
    size_t len = 0;
    while (raw[len] != '\0' && raw[len] != ';' && raw[len] != ' ' &&
           raw[len] != '\t' && raw[len] != '\r' && raw[len] != '\n') {
        if (len + 1U >= sizeof(mime)) return 0;
        mime[len] = (char)tolower((unsigned char)raw[len]);
        len++;
    }
    mime[len] = '\0';
    return (len == 0 || strcmp(mime, "application/octet-stream") == 0);
}

static int ci_starts_with(const uint8_t *buf, size_t len, const char *prefix) {
    size_t plen = strlen(prefix);
    if (len < plen) return 0;
    for (size_t i = 0; i < plen; i++) {
        if (tolower(buf[i]) != tolower((unsigned char)prefix[i])) return 0;
    }
    return 1;
}

static int ci_contains(const uint8_t *hay, size_t hlen, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || hlen < nlen) return 0;
    for (size_t i = 0; i + nlen <= hlen; i++) {
        size_t j = 0;
        while (j < nlen && tolower(hay[i + j]) == tolower((unsigned char)needle[j])) {
            j++;
        }
        if (j == nlen) return 1;
    }
    return 0;
}

static int is_bad_payload_prefix(const uint8_t *buf, size_t len, int generic_ct) {
    size_t start = 0;
    if (len >= 3U && buf[0] == 0xEFU && buf[1] == 0xBBU && buf[2] == 0xBFU) {
        start = 3U;
    }
    while (start < len && (buf[start] == ' ' || buf[start] == '\t' ||
                           buf[start] == '\r' || buf[start] == '\n')) {
        start++;
    }
    if (start >= len) return 0;
    const uint8_t *p = buf + start;
    size_t rem = len - start;
    if (generic_ct && (p[0] == '{' || p[0] == '<')) {
        return 1;
    }
    if (p[0] == '<') {
        if (ci_starts_with(p, rem, "<subsonic-response") ||
            ci_starts_with(p, rem, "<?xml") ||
            ci_starts_with(p, rem, "<!doctype") ||
            ci_starts_with(p, rem, "<html")) {
            return 1;
        }
    } else if (p[0] == '{') {
        if (ci_contains(p, rem, "subsonic-response") && ci_contains(p, rem, "failed")) {
            return 1;
        }
    }
    return 0;
}

static size_t dl_header_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    dl_xfer_ctx_t *ctx = (dl_xfer_ctx_t *)userdata;
    if (!ctx) return 0;
    if (size != 0 && nmemb > SIZE_MAX / size) {
        ctx->write_err = -EOVERFLOW;
        return 0;
    }
    size_t total = size * nmemb;
    if (total >= 5U && strncasecmp(ptr, "HTTP/", 5) == 0) {
        ctx->content_type[0] = '\0';
        ctx->content_type_bad = 0;
        ctx->content_type_generic = 1;
        ctx->sniff_len = 0;
        ctx->sniff_done = 0;
    } else if (total >= 13U && strncasecmp(ptr, "Content-Type:", 13) == 0) {
        size_t off = 13U;
        while (off < total && (ptr[off] == ' ' || ptr[off] == '\t')) off++;
        size_t vlen = total - off;
        while (vlen > 0 && (ptr[off + vlen - 1U] == '\r' || ptr[off + vlen - 1U] == '\n' ||
                            ptr[off + vlen - 1U] == ' ' || ptr[off + vlen - 1U] == '\t')) {
            vlen--;
        }
        size_t cpy = (vlen < sizeof(ctx->content_type) - 1U) ? vlen : sizeof(ctx->content_type) - 1U;
        if (cpy > 0) memcpy(ctx->content_type, ptr + off, cpy);
        ctx->content_type[cpy] = '\0';
        ctx->content_type_bad = is_bad_content_type(ctx->content_type);
        ctx->content_type_generic = is_generic_content_type(ctx->content_type);
    }
    return total;
}

static size_t dl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    dl_xfer_ctx_t *ctx = (dl_xfer_ctx_t *)userdata;
    if (!ctx || ctx->fd < 0) return 0;
    if (size != 0 && nmemb > SIZE_MAX / size) {
        ctx->write_err = -EOVERFLOW;
        return 0;
    }
    size_t total = size * nmemb;
    if (ctx->content_type_bad) {
        ctx->write_err = -EPROTO;
        copy_str(ctx->reject_reason, sizeof(ctx->reject_reason), "non-audio content-type");
        return 0;
    }
    if (total > BGM4_OFFLINE_MAX_FILE_BYTES ||
        ctx->bytes_written > BGM4_OFFLINE_MAX_FILE_BYTES - total) {
        ctx->write_err = -EFBIG;
        return 0;
    }
    if (!ctx->sniff_done && total > 0) {
        size_t space = sizeof(ctx->sniff_buf) - ctx->sniff_len;
        size_t take = (total < space) ? total : space;
        memcpy(ctx->sniff_buf + ctx->sniff_len, ptr, take);
        ctx->sniff_len += take;
        if (is_bad_payload_prefix(ctx->sniff_buf, ctx->sniff_len, ctx->content_type_generic)) {
            ctx->write_err = -EPROTO;
            copy_str(ctx->reject_reason, sizeof(ctx->reject_reason),
                     "server returned error payload");
            return 0;
        }
        if (ctx->sniff_len == sizeof(ctx->sniff_buf)) {
            ctx->sniff_done = 1;
        }
    }
    size_t written = 0;
    while (written < total) {
        ssize_t w = write(ctx->fd, ptr + written, total - written);
        if (w < 0) {
            if (errno == EINTR) continue;
            ctx->write_err = -errno;
            return 0;
        }
        if (w == 0) {
            ctx->write_err = -EIO;
            return 0;
        }
        written += (size_t)w;
    }
    ctx->bytes_written += (uint64_t)written;

    pthread_mutex_lock(&ctx->dl->mu);
    ctx->dl->snap.bytes_done = ctx->bytes_written;
    pthread_mutex_unlock(&ctx->dl->mu);
    return total;
}

static int dl_xfer_cb(void *clientp, int64_t dltotal, int64_t dlnow,
                      int64_t ultotal, int64_t ulnow) {
    (void)dlnow;
    (void)ultotal;
    (void)ulnow;
    dl_xfer_ctx_t *ctx = (dl_xfer_ctx_t *)clientp;
    if (!ctx || !ctx->dl) return 1;
    pthread_mutex_lock(&ctx->dl->mu);
    if (dltotal > 0) ctx->dl->snap.bytes_total = (uint64_t)dltotal;
    pthread_mutex_unlock(&ctx->dl->mu);
    if (atomic_load_explicit(&ctx->dl->cancel_gen, memory_order_acquire) != ctx->cancel_gen ||
        atomic_load_explicit(&ctx->dl->stop_requested, memory_order_acquire)) {
        return 1;
    }
    return 0;
}

static void notify_companion_cached(bgm4_offline_dl_t *dl, const bgm4_track_t *track,
                                    const char *local_path, uint64_t size_bytes) {
    if (!dl->cli || atomic_load_explicit(&dl->stop_requested, memory_order_acquire)) return;
    cJSON *obj = cJSON_CreateObject();
    if (!obj) return;
    cJSON_AddStringToObject(obj, BGM4_JSON_TRACK_ID, track->id);
    cJSON_AddStringToObject(obj, BGM4_JSON_LOCAL_PATH, local_path);
    if (track->art_path[0] != '\0' && bgm4_path_is_allowed(track->art_path)) {
        cJSON_AddStringToObject(obj, BGM4_JSON_ART_PATH, track->art_path);
    }
    cJSON_AddNumberToObject(obj, BGM4_JSON_SIZE_BYTES, (double)size_bytes);
    char *json = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!json) return;

    int http_code = 0;
    int rc = ipc_client_post_sync(dl->cli, BGM4_ROUTE_CACHE_NOTIFY, json, &http_code);
    cJSON_free(json);
    if (rc != 0) {
        bgm4_log(BGM4_LOG_WARN, "cache/notify failed for %s: rc=%d http=%d",
                 track->id, rc, http_code);
    }
}

static void record_dl_failure(bgm4_offline_dl_t *dl, bgm4_dl_status_t st, const char *err) {
    pthread_mutex_lock(&dl->mu);
    dl->snap.status = st;
    if (st == BGM4_DL_ERROR) {
        dl->snap.failed_count++;
    }
    copy_str(dl->snap.last_error, sizeof(dl->snap.last_error), err);
    pthread_mutex_unlock(&dl->mu);
}

static int resolve_download_url(const bgm4_track_t *track, char out_url[BGM4_MAX_URL_LEN]) {
    if (is_http_url(track->url)) {
        copy_str(out_url, BGM4_MAX_URL_LEN, track->url);
        return 0;
    }
    if (track->source != BGM4_SOURCE_SUBSONIC || track->id[0] == '\0') {
        return -EINVAL;
    }

    char *raw = NULL;
    size_t rlen = 0;
    int rc = bgm4_read_file_bounded(BGM4_CONFIG_PATH, BGM4_CONFIG_MAX_READ_BYTES, &raw, &rlen);
    if (rc != 0 || !raw) {
        return (rc != 0) ? rc : -ENOENT;
    }
    cJSON *root = cJSON_Parse(raw);
    bgm4_secure_zero(raw, rlen);
    free(raw);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return -EINVAL;
    }

    bgm4_config_t *cfg = (bgm4_config_t *)calloc(1, sizeof(*cfg));
    if (!cfg) {
        cJSON_Delete(root);
        return -ENOMEM;
    }
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(root, BGM4_JSON_SUBSONIC_URL);
    if (cJSON_IsString(it) && it->valuestring) copy_str(cfg->subsonic_url, sizeof(cfg->subsonic_url), it->valuestring);
    it = cJSON_GetObjectItemCaseSensitive(root, BGM4_JSON_SUBSONIC_USER);
    if (cJSON_IsString(it) && it->valuestring) copy_str(cfg->subsonic_user, sizeof(cfg->subsonic_user), it->valuestring);
    it = cJSON_GetObjectItemCaseSensitive(root, BGM4_JSON_SUBSONIC_PASS);
    if (cJSON_IsString(it) && it->valuestring) copy_str(cfg->subsonic_pass, sizeof(cfg->subsonic_pass), it->valuestring);
    cJSON_Delete(root);

    char enc_id[BGM4_MAX_STR_LEN * 3U + 1U];
    char extra[BGM4_MAX_STR_LEN * 3U + 8U];
    rc = bgm4_url_encode(track->id, enc_id, sizeof(enc_id));
    if (rc == 0) {
        snprintf(extra, sizeof(extra), "id=%s", enc_id);
        rc = bgm4_subsonic_build_url(cfg, "stream", extra, out_url, BGM4_MAX_URL_LEN);
    }
    bgm4_secure_zero(cfg, sizeof(*cfg));
    free(cfg);
    return rc;
}

int offline_dl_download_one_sync(bgm4_offline_dl_t *dl, const bgm4_track_t *track,
                                 char *out_local_path, size_t out_sz) {
    if (!dl || !track) return -EINVAL;
    if (out_local_path && out_sz > 0) out_local_path[0] = '\0';
    if (atomic_load_explicit(&dl->stop_requested, memory_order_acquire)) {
        record_dl_failure(dl, BGM4_DL_CANCELLED, "stopped");
        return -ECANCELED;
    }
    char dl_url[BGM4_MAX_URL_LEN];
    if (resolve_download_url(track, dl_url) != 0) {
        bgm4_secure_zero(dl_url, sizeof(dl_url));
        record_dl_failure(dl, BGM4_DL_ERROR, "invalid url or subsonic config");
        return -EINVAL;
    }

    char safe_id[BGM4_MAX_STR_LEN];
    if (bgm4_sanitize_id(track->id, safe_id, sizeof(safe_id)) != 0) {
        bgm4_secure_zero(dl_url, sizeof(dl_url));
        record_dl_failure(dl, BGM4_DL_ERROR, "invalid track id");
        return -EINVAL;
    }

    (void)bgm4_ensure_dirs();
    const char *cache_dir = BGM4_CACHE_DIR;
    const char *ext = pick_ext(track);
    char final_path[BGM4_MAX_PATH_LEN];
    char part_path[BGM4_MAX_PATH_LEN];
    unsigned long long part_seq = (unsigned long long)atomic_fetch_add_explicit(
        &g_part_seq, 1ULL, memory_order_relaxed);
    uint32_t id_hash = fnv1a_32(track->id);
    int fn = snprintf(final_path, sizeof(final_path), "%s/%.120s_%08x.%s",
                      cache_dir, safe_id, id_hash, ext);
    int pn = snprintf(part_path, sizeof(part_path), "%s/%.120s_%08x.%s.%ld.%llu.part",
                      cache_dir, safe_id, id_hash, ext, (long)getpid(), part_seq);
    if (fn < 0 || (size_t)fn >= sizeof(final_path) ||
        pn < 0 || (size_t)pn >= sizeof(part_path)) {
        bgm4_secure_zero(dl_url, sizeof(dl_url));
        record_dl_failure(dl, BGM4_DL_ERROR, "path too long");
        return -ENAMETOOLONG;
    }
    if (!bgm4_path_is_allowed(final_path) || !bgm4_path_is_allowed(part_path)) {
        bgm4_secure_zero(dl_url, sizeof(dl_url));
        record_dl_failure(dl, BGM4_DL_ERROR, "path not allowed");
        return -EACCES;
    }

    if (atomic_load_explicit(&dl->stop_requested, memory_order_acquire)) {
        bgm4_secure_zero(dl_url, sizeof(dl_url));
        record_dl_failure(dl, BGM4_DL_CANCELLED, "stopped");
        return -ECANCELED;
    }

    pthread_once(&g_curl_init_once, init_curl_global_once);

    int fd = open(part_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
    if (fd < 0) {
        int saved = errno;
        bgm4_secure_zero(dl_url, sizeof(dl_url));
        record_dl_failure(dl, BGM4_DL_ERROR, strerror(saved));
        return -saved;
    }

    pthread_mutex_lock(&dl->mu);
    if (atomic_load_explicit(&dl->stop_requested, memory_order_acquire)) {
        pthread_mutex_unlock(&dl->mu);
        close(fd);
        unlink(part_path);
        bgm4_secure_zero(dl_url, sizeof(dl_url));
        record_dl_failure(dl, BGM4_DL_CANCELLED, "stopped");
        return -ECANCELED;
    }
    uint64_t my_cancel_gen = atomic_load_explicit(&dl->cancel_gen, memory_order_acquire);
    dl->snap.status = BGM4_DL_DOWNLOADING;
    copy_str(dl->snap.active_track_id, sizeof(dl->snap.active_track_id), track->id);
    dl->snap.bytes_done = 0;
    dl->snap.bytes_total = 0;
    dl->snap.last_error[0] = '\0';
    pthread_mutex_unlock(&dl->mu);

    CURL *curl = curl_easy_init();
    if (!curl) {
        close(fd);
        unlink(part_path);
        bgm4_secure_zero(dl_url, sizeof(dl_url));
        record_dl_failure(dl, BGM4_DL_ERROR, "curl_easy_init failed");
        return -ENOMEM;
    }

    dl_xfer_ctx_t xctx;
    memset(&xctx, 0, sizeof(xctx));
    xctx.dl = dl;
    xctx.fd = fd;
    xctx.cancel_gen = my_cancel_gen;
    xctx.content_type_generic = 1;

    char errbuf[CURL_ERROR_SIZE];
    errbuf[0] = '\0';
    int is_https = (strncasecmp(dl_url, "https://", 8) == 0);
    CURLcode set_rc = CURLE_OK;

#define DL_SETOPT(handle, opt, val) do {                     \
    set_rc = curl_easy_setopt((handle), (opt), (val));       \
    if (set_rc != CURLE_OK) {                                \
        goto fail_setopt;                                    \
    }                                                        \
} while (0)

    DL_SETOPT(curl, CURLOPT_ERRORBUFFER, errbuf);
    DL_SETOPT(curl, CURLOPT_URL, dl_url);
    DL_SETOPT(curl, CURLOPT_WRITEFUNCTION, dl_write_cb);
    DL_SETOPT(curl, CURLOPT_WRITEDATA, &xctx);
    DL_SETOPT(curl, CURLOPT_HEADERFUNCTION, dl_header_cb);
    DL_SETOPT(curl, CURLOPT_HEADERDATA, &xctx);
    DL_SETOPT(curl, CURLOPT_XFERINFOFUNCTION, dl_xfer_cb);
    DL_SETOPT(curl, CURLOPT_XFERINFODATA, &xctx);
    DL_SETOPT(curl, CURLOPT_NOPROGRESS, 0L);

#if defined(LIBCURL_VERSION_NUM) && LIBCURL_VERSION_NUM >= 0x074d00
    struct curl_blob ca_blob;
    ca_blob.data = (void *)bgm4_cacert_pem;
    ca_blob.len = bgm4_cacert_pem_len;
    ca_blob.flags = CURL_BLOB_NOCOPY;
    DL_SETOPT(curl, CURLOPT_CAINFO_BLOB, &ca_blob);
#else
    char ca_path[BGM4_MAX_PATH_LEN];
    int cn = snprintf(ca_path, sizeof(ca_path), "%s/cacert.pem", BGM4_ROOT_DIR);
    if (cn < 0 || (size_t)cn >= sizeof(ca_path)) {
        curl_easy_cleanup(curl);
        bgm4_secure_zero(dl_url, sizeof(dl_url));
        close(fd);
        unlink(part_path);
        record_dl_failure(dl, BGM4_DL_ERROR, "cacert path too long");
        return -ENAMETOOLONG;
    }
    int crc = ensure_cacert_file(ca_path);
    if (crc != 0) {
        curl_easy_cleanup(curl);
        bgm4_secure_zero(dl_url, sizeof(dl_url));
        close(fd);
        unlink(part_path);
        record_dl_failure(dl, BGM4_DL_ERROR, "failed to write cacert.pem");
        return crc;
    }
    DL_SETOPT(curl, CURLOPT_CAINFO, ca_path);
#endif

    DL_SETOPT(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    DL_SETOPT(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    DL_SETOPT(curl, CURLOPT_FOLLOWLOCATION, 1L);
    DL_SETOPT(curl, CURLOPT_MAXREDIRS, 5L);

#if defined(LIBCURL_VERSION_NUM) && LIBCURL_VERSION_NUM >= 0x075500
    const char *allowed_protos = is_https ? "https" : "http,https";
    DL_SETOPT(curl, CURLOPT_PROTOCOLS_STR, allowed_protos);
    DL_SETOPT(curl, CURLOPT_REDIR_PROTOCOLS_STR, allowed_protos);
#else
    long allowed_protos = (long)(is_https ? CURLPROTO_HTTPS : (CURLPROTO_HTTP | CURLPROTO_HTTPS));
    DL_SETOPT(curl, CURLOPT_PROTOCOLS, allowed_protos);
    DL_SETOPT(curl, CURLOPT_REDIR_PROTOCOLS, allowed_protos);
#endif

    DL_SETOPT(curl, CURLOPT_NOSIGNAL, 1L);
    DL_SETOPT(curl, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
    DL_SETOPT(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    DL_SETOPT(curl, CURLOPT_LOW_SPEED_TIME, 30L);
    DL_SETOPT(curl, CURLOPT_TIMEOUT, 1800L);

#undef DL_SETOPT

    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    (void)curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

    if (res == CURLE_ABORTED_BY_CALLBACK ||
        atomic_load_explicit(&dl->cancel_gen, memory_order_acquire) != xctx.cancel_gen ||
        atomic_load_explicit(&dl->stop_requested, memory_order_acquire)) {
        curl_easy_cleanup(curl);
        bgm4_secure_zero(dl_url, sizeof(dl_url));
        bgm4_secure_zero(errbuf, sizeof(errbuf));
        close(fd);
        unlink(part_path);
        record_dl_failure(dl, BGM4_DL_CANCELLED, "cancelled");
        return -ECANCELED;
    }
    if (res != CURLE_OK) {
        curl_easy_cleanup(curl);
        bgm4_secure_zero(dl_url, sizeof(dl_url));
        close(fd);
        unlink(part_path);
        char safe_err[CURL_ERROR_SIZE];
        safe_err[0] = '\0';
        const char *msg = NULL;
        if (xctx.reject_reason[0] != '\0') {
            msg = xctx.reject_reason;
        } else if (errbuf[0] != '\0') {
            sanitize_error_msg(errbuf, safe_err, sizeof(safe_err));
            msg = safe_err;
        } else {
            msg = curl_easy_strerror(res);
        }
        record_dl_failure(dl, BGM4_DL_ERROR, msg);
        bgm4_secure_zero(errbuf, sizeof(errbuf));
        bgm4_secure_zero(safe_err, sizeof(safe_err));
        return (xctx.write_err != 0) ? xctx.write_err : -EIO;
    }
    bgm4_secure_zero(errbuf, sizeof(errbuf));
    if (is_https) {
        char *eff_url = NULL;
        if (curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &eff_url) != CURLE_OK ||
            !eff_url || strncasecmp(eff_url, "https://", 8) != 0) {
            curl_easy_cleanup(curl);
            bgm4_secure_zero(dl_url, sizeof(dl_url));
            close(fd);
            unlink(part_path);
            record_dl_failure(dl, BGM4_DL_ERROR, "https downgrade rejected");
            return -EPROTO;
        }
    }
    char *ct_info = NULL;
    int ct_bad = xctx.content_type_bad;
    if (!ct_bad && curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &ct_info) == CURLE_OK &&
        ct_info && ct_info[0] != '\0') {
        ct_bad = is_bad_content_type(ct_info);
    }
#if defined(CURLINFO_CONTENT_LENGTH_DOWNLOAD_T) || (defined(LIBCURL_VERSION_NUM) && LIBCURL_VERSION_NUM >= 0x073700)
    curl_off_t expected_len = -1;
    CURLcode cl_rc = curl_easy_getinfo(curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &expected_len);
#endif
    curl_easy_cleanup(curl);
    bgm4_secure_zero(dl_url, sizeof(dl_url));

    if (http_code < 200 || http_code >= 300) {
        char msg[64];
        snprintf(msg, sizeof(msg), "http status %ld", http_code);
        close(fd);
        unlink(part_path);
        record_dl_failure(dl, BGM4_DL_ERROR, msg);
        return -EIO;
    }
    if (ct_bad) {
        close(fd);
        unlink(part_path);
        record_dl_failure(dl, BGM4_DL_ERROR, "non-audio content-type");
        return -EPROTO;
    }
    if (xctx.bytes_written == 0) {
        close(fd);
        unlink(part_path);
        record_dl_failure(dl, BGM4_DL_ERROR, "empty response body");
        return -EPROTO;
    }
#if defined(CURLINFO_CONTENT_LENGTH_DOWNLOAD_T) || (defined(LIBCURL_VERSION_NUM) && LIBCURL_VERSION_NUM >= 0x073700)
    if (cl_rc == CURLE_OK && expected_len > 0 &&
        xctx.bytes_written != (uint64_t)expected_len) {
        close(fd);
        unlink(part_path);
        record_dl_failure(dl, BGM4_DL_ERROR, "truncated download");
        return -EIO;
    }
#endif
    if (!xctx.sniff_done && xctx.sniff_len > 0 &&
        is_bad_payload_prefix(xctx.sniff_buf, xctx.sniff_len, xctx.content_type_generic)) {
        close(fd);
        unlink(part_path);
        record_dl_failure(dl, BGM4_DL_ERROR, "server returned error payload");
        return -EPROTO;
    }
    if (fsync(fd) != 0) {
        int saved = errno;
        close(fd);
        unlink(part_path);
        record_dl_failure(dl, BGM4_DL_ERROR, strerror(saved));
        return -saved;
    }
    if (close(fd) != 0) {
        int saved = errno;
        unlink(part_path);
        record_dl_failure(dl, BGM4_DL_ERROR, strerror(saved));
        return -saved;
    }
    if (rename(part_path, final_path) != 0) {
        int saved = errno;
        unlink(part_path);
        record_dl_failure(dl, BGM4_DL_ERROR, strerror(saved));
        return -saved;
    }
    int dfd = open(cache_dir, O_RDONLY);
    if (dfd >= 0) {
        if (fsync(dfd) != 0) {
            int saved = errno;
            if (saved != EINVAL && saved != ENOTSUP
#ifdef EOPNOTSUPP
                && saved != EOPNOTSUPP
#endif
            ) {
                bgm4_log(BGM4_LOG_WARN, "fsync cache dir %s failed: %s",
                         cache_dir, strerror(saved));
            }
        }
        close(dfd);
    }

    if (out_local_path && out_sz > 0) {
        copy_str(out_local_path, out_sz, final_path);
    }
    notify_companion_cached(dl, track, final_path, xctx.bytes_written);
    pthread_mutex_lock(&dl->mu);
    dl->snap.status = BGM4_DL_DONE;
    dl->snap.bytes_done = xctx.bytes_written;
    if (dl->snap.bytes_total < xctx.bytes_written) {
        dl->snap.bytes_total = xctx.bytes_written;
    }
    dl->snap.completed_count++;
    dl->snap.last_error[0] = '\0';
    pthread_mutex_unlock(&dl->mu);
    return 0;

fail_setopt:
    curl_easy_cleanup(curl);
    bgm4_secure_zero(dl_url, sizeof(dl_url));
    close(fd);
    unlink(part_path);
    record_dl_failure(dl, BGM4_DL_ERROR, curl_easy_strerror(set_rc));
    return -EIO;
}

static void *offline_dl_thread(void *arg) {
    bgm4_offline_dl_t *dl = (bgm4_offline_dl_t *)arg;
    bgm4_track_t *trk = (bgm4_track_t *)calloc(1, sizeof(*trk));
    if (trk) {
        for (;;) {
            pthread_mutex_lock(&dl->mu);
            while (dl->count == 0 && !atomic_load(&dl->stop_requested)) {
                pthread_cond_wait(&dl->cv, &dl->mu);
            }
            if (atomic_load(&dl->stop_requested)) {
                pthread_mutex_unlock(&dl->mu);
                break;
            }
            *trk = dl->queue[dl->tail];
            dl->tail = (dl->tail + 1U) % DL_QUEUE_CAP;
            dl->count--;
            dl->snap.queued_count = dl->count;
            pthread_mutex_unlock(&dl->mu);

            (void)offline_dl_download_one_sync(dl, trk, NULL, 0);
        }
        free(trk);
    }

    pthread_mutex_lock(&dl->mu);
    dl->thread_exited = 1;
    pthread_cond_broadcast(&dl->exit_cv);
    pthread_mutex_unlock(&dl->mu);
    return NULL;
}

bgm4_offline_dl_t *offline_dl_create(bgm4_ipc_client_t *cli) {
    bgm4_offline_dl_t *dl = (bgm4_offline_dl_t *)calloc(1, sizeof(*dl));
    if (!dl) return NULL;
    dl->cli = cli;
    atomic_store(&dl->stop_requested, 0);
    atomic_store(&dl->cancel_gen, 0);
    atomic_store(&dl->join_timed_out, 0);
    dl->queue = (bgm4_track_t *)calloc(DL_QUEUE_CAP, sizeof(bgm4_track_t));
    if (!dl->queue || pthread_mutex_init(&dl->mu, NULL) != 0) {
        free(dl->queue);
        free(dl);
        return NULL;
    }
    if (pthread_cond_init(&dl->cv, NULL) != 0) {
        pthread_mutex_destroy(&dl->mu);
        free(dl->queue);
        free(dl);
        return NULL;
    }
#if !defined(__ORBIS__) && defined(CLOCK_MONOTONIC)
    pthread_condattr_t cattr;
    if (pthread_condattr_init(&cattr) == 0) {
        if (pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC) == 0 &&
            pthread_cond_init(&dl->exit_cv, &cattr) == 0) {
            dl->exit_cv_monotonic = 1;
        }
        pthread_condattr_destroy(&cattr);
    }
#endif
    if (!dl->exit_cv_monotonic && pthread_cond_init(&dl->exit_cv, NULL) != 0) {
        pthread_cond_destroy(&dl->cv);
        pthread_mutex_destroy(&dl->mu);
        free(dl->queue);
        free(dl);
        return NULL;
    }
    return dl;
}

int offline_dl_start(bgm4_offline_dl_t *dl) {
    if (!dl) return -EINVAL;
    if (atomic_load_explicit(&dl->join_timed_out, memory_order_acquire)) return -EBUSY;
    if (dl->thread_started) return 0;
    pthread_once(&g_curl_init_once, init_curl_global_once);
    (void)bgm4_ensure_dirs();
    (void)offline_dl_sweep_stale_parts(BGM4_CACHE_DIR);
    atomic_store_explicit(&dl->stop_requested, 0, memory_order_release);
    pthread_mutex_lock(&dl->mu);
    dl->thread_exited = 0;
    pthread_mutex_unlock(&dl->mu);
    int rc = bgm4_thread_spawn(&dl->thread, BGM4_DEFAULT_THREAD_STACK,
                               "bgm4_offline_dl", offline_dl_thread, dl);
    if (rc != 0) return rc;
    dl->thread_started = 1;
    return 0;
}

void offline_dl_stop(bgm4_offline_dl_t *dl) {
    if (!dl) return;
    atomic_store_explicit(&dl->stop_requested, 1, memory_order_release);
    pthread_mutex_lock(&dl->mu);
    (void)atomic_fetch_add_explicit(&dl->cancel_gen, 1ULL, memory_order_release);
    pthread_cond_broadcast(&dl->cv);
    if (!dl->thread_started) {
        pthread_mutex_unlock(&dl->mu);
        return;
    }
    struct timespec deadline;
    clockid_t clk = dl->exit_cv_monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME;
    clock_gettime(clk, &deadline);
    deadline.tv_sec += 2;
    int timed_out = 0;
    while (!dl->thread_exited) {
        int wrc = pthread_cond_timedwait(&dl->exit_cv, &dl->mu, &deadline);
        if (wrc == ETIMEDOUT || (wrc != 0 && wrc != EINTR)) {
            timed_out = !dl->thread_exited;
            break;
        }
    }
    pthread_t th = dl->thread;
    dl->thread_started = 0;
    if (timed_out) {
        atomic_store_explicit(&dl->join_timed_out, 1, memory_order_release);
    }
    pthread_mutex_unlock(&dl->mu);

    if (timed_out) {
        bgm4_log(BGM4_LOG_WARN, "offline_dl_stop timed out waiting for worker exit");
        return;
    }
    (void)pthread_join(th, NULL);
}

int offline_dl_timed_out(const bgm4_offline_dl_t *dl) {
    return dl ? atomic_load_explicit(&dl->join_timed_out, memory_order_acquire) : 0;
}

void offline_dl_destroy(bgm4_offline_dl_t *dl) {
    if (!dl) return;
    offline_dl_stop(dl);
    if (atomic_load_explicit(&dl->join_timed_out, memory_order_acquire)) {
        bgm4_log(BGM4_LOG_WARN,
                 "offline_dl_destroy skipping free after worker stop timeout");
        return;
    }
    pthread_cond_destroy(&dl->exit_cv);
    pthread_cond_destroy(&dl->cv);
    pthread_mutex_destroy(&dl->mu);
    free(dl->queue);
    free(dl);
}

int offline_dl_enqueue(bgm4_offline_dl_t *dl, const bgm4_track_t *track) {
    if (!dl || !track) return -EINVAL;
    int ok_url = is_http_url(track->url) ||
                 (track->source == BGM4_SOURCE_SUBSONIC && track->id[0] != '\0');
    if (!ok_url) return -EINVAL;
    char safe_id[BGM4_MAX_STR_LEN];
    if (bgm4_sanitize_id(track->id, safe_id, sizeof(safe_id)) != 0) return -EINVAL;

    pthread_mutex_lock(&dl->mu);
    if (dl->count >= DL_QUEUE_CAP) {
        pthread_mutex_unlock(&dl->mu);
        return -ENOSPC;
    }
    dl->queue[dl->head] = *track;
    dl->head = (dl->head + 1U) % DL_QUEUE_CAP;
    dl->count++;
    dl->snap.queued_count = dl->count;
    pthread_cond_signal(&dl->cv);
    pthread_mutex_unlock(&dl->mu);
    return 0;
}

void offline_dl_cancel_current(bgm4_offline_dl_t *dl) {
    if (!dl) return;
    pthread_mutex_lock(&dl->mu);
    if (dl->snap.status == BGM4_DL_DOWNLOADING) {
        (void)atomic_fetch_add_explicit(&dl->cancel_gen, 1ULL, memory_order_release);
    }
    pthread_mutex_unlock(&dl->mu);
}

void offline_dl_get_snapshot(bgm4_offline_dl_t *dl, bgm4_dl_snapshot_t *out) {
    if (!dl || !out) return;
    pthread_mutex_lock(&dl->mu);
    *out = dl->snap;
    pthread_mutex_unlock(&dl->mu);
}
