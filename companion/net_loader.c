#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include "companion/companion_internal.h"
#include "common/atomic_file.h"
#include "common/paths.h"
#include "common/subsonic_auth.h"
#include "third_party/cacert_bundle.h"
#include "third_party/cJSON.h"

#include <ctype.h>
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__) && !defined(__ORBIS__)
#include <sys/random.h>
#endif

#define BGM4_LOADER_CMD_CAP     8U
#define BGM4_LOADER_IO_CHUNK    32768U
#define BGM4_LOADER_STACK_BYTES    (256U * 1024U)
#define BGM4_CURL_POLL_MS          50
#define BGM4_LOCAL_WAIT_POLL_MS    10
#define BGM4_BROWSE_TIMEOUT_MS     5000L
#define BGM4_BROWSE_MAX_BODY_BYTES (512U * 1024U)
#define BGM4_LOADER_MAX_RETRIES    5U
#define BGM4_SNIFF_BYTES        1024U
#define BGM4_WAKE_JUMP_MS       15000ULL

static const uint32_t k_reconnect_backoff_ms[BGM4_LOADER_MAX_RETRIES] = {
    500U, 1000U, 2000U, 4000U, 8000U
};

static pthread_mutex_t g_curl_init_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_curl_init_refs = 0;

static int curl_global_ref_acquire(void) {
    pthread_mutex_lock(&g_curl_init_mu);
    if (g_curl_init_refs == 0) {
        CURLcode rc = curl_global_init(CURL_GLOBAL_DEFAULT);
        if (rc != CURLE_OK) {
            pthread_mutex_unlock(&g_curl_init_mu);
            return -EIO;
        }
    }
    g_curl_init_refs++;
    pthread_mutex_unlock(&g_curl_init_mu);
    return 0;
}

static void curl_global_ref_release(void) {
    pthread_mutex_lock(&g_curl_init_mu);
    if (g_curl_init_refs > 0) {
        g_curl_init_refs--;
        if (g_curl_init_refs == 0) {
            curl_global_cleanup();
        }
    }
    pthread_mutex_unlock(&g_curl_init_mu);
}

#define secure_zero bgm4_secure_zero

static int is_http_url(const char *url) {
    return url && (strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0);
}

/* ---- OpenSubsonic JSON parsing ---- */

static bgm4_audio_codec_t codec_from_suffix(const char *suffix) {
    if (!suffix) {
        return BGM4_CODEC_UNKNOWN;
    }
    if (strcasecmp(suffix, "mp3") == 0) return BGM4_CODEC_MP3;
    if (strcasecmp(suffix, "flac") == 0) return BGM4_CODEC_FLAC;
    if (strcasecmp(suffix, "wav") == 0) return BGM4_CODEC_WAV;
    if (strcasecmp(suffix, "ogg") == 0 ||
        strcasecmp(suffix, "oga") == 0 ||
        strcasecmp(suffix, "vorbis") == 0) {
        return BGM4_CODEC_VORBIS;
    }
    return BGM4_CODEC_UNKNOWN;
}

static void copy_json_str(const cJSON *obj, const char *key, char *dst, size_t dst_sz) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(item) && item->valuestring) {
        snprintf(dst, dst_sz, "%s", item->valuestring);
    }
}

int bgm4_subsonic_parse_tracks_json(const char *json_str, bgm4_track_t *out,
                                    uint32_t max_count, uint32_t *out_count) {
    if (!json_str || !out || !out_count) {
        return -EINVAL;
    }
    *out_count = 0;

    cJSON *root = cJSON_Parse(json_str);
    if (!root) {
        return -EINVAL;
    }

    const cJSON *resp = cJSON_GetObjectItemCaseSensitive(root, "subsonic-response");
    if (!cJSON_IsObject(resp)) {
        cJSON_Delete(root);
        return -EINVAL;
    }

    const cJSON *status = cJSON_GetObjectItemCaseSensitive(resp, "status");
    if (cJSON_IsString(status) && status->valuestring &&
        strcmp(status->valuestring, "ok") != 0) {
        cJSON_Delete(root);
        return -EIO;
    }

    const cJSON *songs = NULL;
    const cJSON *parent = cJSON_GetObjectItemCaseSensitive(resp, "playlist");
    if (cJSON_IsObject(parent)) {
        songs = cJSON_GetObjectItemCaseSensitive(parent, "entry");
    }
    if (!cJSON_IsArray(songs)) {
        parent = cJSON_GetObjectItemCaseSensitive(resp, "album");
        if (cJSON_IsObject(parent)) {
            songs = cJSON_GetObjectItemCaseSensitive(parent, "song");
        }
    }
    if (!cJSON_IsArray(songs)) {
        parent = cJSON_GetObjectItemCaseSensitive(resp, "searchResult3");
        if (cJSON_IsObject(parent)) {
            songs = cJSON_GetObjectItemCaseSensitive(parent, "song");
        }
    }
    if (!cJSON_IsArray(songs)) {
        parent = cJSON_GetObjectItemCaseSensitive(resp, "randomSongs");
        if (cJSON_IsObject(parent)) {
            songs = cJSON_GetObjectItemCaseSensitive(parent, "song");
        }
    }

    if (!cJSON_IsArray(songs)) {
        cJSON_Delete(root);
        return 0;
    }

    uint32_t count = 0;
    const cJSON *item = NULL;
    for (item = songs->child; item != NULL && count < max_count; item = item->next) {
        if (!cJSON_IsObject(item)) {
            continue;
        }
        bgm4_track_t *t = &out[count];
        memset(t, 0, sizeof(*t));
        t->source = BGM4_SOURCE_SUBSONIC;

        copy_json_str(item, "id", t->id, sizeof(t->id));
        if (t->id[0] == '\0') {
            continue;
        }
        copy_json_str(item, "title", t->title, sizeof(t->title));
        copy_json_str(item, "artist", t->artist, sizeof(t->artist));
        copy_json_str(item, "album", t->album, sizeof(t->album));

        const cJSON *dur = cJSON_GetObjectItemCaseSensitive(item, "duration");
        if (cJSON_IsNumber(dur) && dur->valuedouble > 0.0) {
            double max_sec = (double)UINT32_MAX / 1000.0;
            double sec = dur->valuedouble > max_sec ? max_sec : dur->valuedouble;
            t->duration_ms = (uint32_t)(sec * 1000.0);
        }

        const cJSON *sz = cJSON_GetObjectItemCaseSensitive(item, "size");
        if (cJSON_IsNumber(sz) && sz->valuedouble > 0.0) {
            t->size_bytes = (uint64_t)sz->valuedouble;
        }

        const cJSON *sfx = cJSON_GetObjectItemCaseSensitive(item, "suffix");
        if (cJSON_IsString(sfx)) {
            t->codec = codec_from_suffix(sfx->valuestring);
        }
        count++;
    }

    *out_count = count;
    cJSON_Delete(root);
    return 0;
}

/* ---- Inline ICY metadata demuxer ---- */

int bgm4_net_header_extract_icy_metaint(const char *line, size_t len, uint32_t *out_metaint) {
    static const char k_hdr[] = "icy-metaint";
    static const size_t k_hdr_len = sizeof(k_hdr) - 1U;
    if (!line || !out_metaint || len <= k_hdr_len) {
        return 0;
    }
    for (size_t i = 0; i < k_hdr_len; i++) {
        if (tolower((unsigned char)line[i]) != k_hdr[i]) {
            return 0;
        }
    }
    size_t pos = k_hdr_len;
    while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) {
        pos++;
    }
    if (pos >= len || line[pos] != ':') {
        return 0;
    }
    pos++;
    while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) {
        pos++;
    }
    if (pos >= len || !isdigit((unsigned char)line[pos])) {
        return 0;
    }
    uint64_t val = 0;
    while (pos < len && isdigit((unsigned char)line[pos])) {
        val = val * 10ULL + (uint64_t)(line[pos] - '0');
        if (val > UINT32_MAX) {
            return 0;
        }
        pos++;
    }
    while (pos < len && (line[pos] == ' ' || line[pos] == '\t' ||
                         line[pos] == '\r' || line[pos] == '\n')) {
        pos++;
    }
    if (pos != len) {
        return 0;
    }
    *out_metaint = (uint32_t)val;
    return 1;
}

void bgm4_icy_demux_init(bgm4_icy_demux_t *d, uint32_t metaint, bgm4_icy_demux_cb_t cb) {
    if (!d) {
        return;
    }
    memset(d, 0, sizeof(*d));
    d->metaint = metaint;
    d->audio_rem = metaint;
    d->state = BGM4_ICY_AUDIO;
    d->cb = cb;
}

static void icy_emit_stream_title(bgm4_icy_demux_t *d) {
    static const char k_key[] = "streamtitle='";
    static const size_t k_key_len = sizeof(k_key) - 1U;
    if (!d->cb.on_icy_title || d->meta_pos < k_key_len) {
        return;
    }

    const char *buf = d->meta_buf;
    size_t len = d->meta_pos;
    size_t start = len;
    for (size_t i = 0; i + k_key_len <= len; i++) {
        size_t j = 0;
        while (j < k_key_len && tolower((unsigned char)buf[i + j]) == k_key[j]) {
            j++;
        }
        if (j == k_key_len) {
            start = i + k_key_len;
            break;
        }
    }
    if (start >= len) {
        return;
    }

    char title[BGM4_MAX_STR_LEN];
    size_t out_i = 0;
    for (size_t p = start; p < len && buf[p] != '\0'; ) {
        if (buf[p] == '\\' && p + 1U < len &&
            (buf[p + 1U] == '\'' || buf[p + 1U] == '\\')) {
            if (out_i + 1U < sizeof(title)) {
                title[out_i++] = buf[p + 1U];
            }
            p += 2U;
            continue;
        }
        if (buf[p] == '\'') {
            if (p + 1U >= len || buf[p + 1U] == ';' || buf[p + 1U] == '\0') {
                break;
            }
        }
        if (out_i + 1U < sizeof(title)) {
            title[out_i++] = buf[p];
        }
        p++;
    }
    title[out_i] = '\0';
    if (out_i > 0) {
        d->cb.on_icy_title(d->cb.user, title);
    }
}

int bgm4_icy_demux_feed(bgm4_icy_demux_t *d, const uint8_t *in, size_t len,
                        uint8_t *audio_out, size_t audio_cap, size_t *audio_written) {
    if (!d || !audio_written || (len > 0 && !in) || (audio_cap > 0 && !audio_out)) {
        return -EINVAL;
    }
    *audio_written = 0;

    if (d->metaint == 0) {
        if (len > audio_cap) {
            return -ENOSPC;
        }
        if (len > 0) {
            memcpy(audio_out, in, len);
        }
        *audio_written = len;
        return 0;
    }

    size_t written = 0;
    size_t i = 0;
    while (i < len) {
        if (d->state == BGM4_ICY_AUDIO) {
            if (d->audio_rem == 0) {
                d->state = BGM4_ICY_META_LEN;
                continue;
            }
            size_t chunk = len - i;
            if (chunk > (size_t)d->audio_rem) {
                chunk = (size_t)d->audio_rem;
            }
            if (chunk > audio_cap - written) {
                *audio_written = written;
                return -ENOSPC;
            }
            memcpy(audio_out + written, in + i, chunk);
            written += chunk;
            i += chunk;
            d->audio_rem -= (uint32_t)chunk;
            if (d->audio_rem == 0) {
                d->state = BGM4_ICY_META_LEN;
            }
        } else if (d->state == BGM4_ICY_META_LEN) {
            uint32_t meta_bytes = (uint32_t)in[i++] * 16U;
            if (meta_bytes == 0) {
                d->audio_rem = d->metaint;
                d->state = BGM4_ICY_AUDIO;
            } else {
                d->meta_rem = meta_bytes;
                d->meta_pos = 0;
                d->state = BGM4_ICY_META_BODY;
            }
        } else {
            size_t chunk = len - i;
            if (chunk > (size_t)d->meta_rem) {
                chunk = (size_t)d->meta_rem;
            }
            size_t max_store = sizeof(d->meta_buf) - 1U;
            if (d->meta_pos < max_store) {
                size_t copy_n = chunk;
                if (copy_n > max_store - d->meta_pos) {
                    copy_n = max_store - d->meta_pos;
                }
                memcpy(d->meta_buf + d->meta_pos, in + i, copy_n);
                d->meta_pos += (uint32_t)copy_n;
            }
            i += chunk;
            d->meta_rem -= (uint32_t)chunk;
            if (d->meta_rem == 0) {
                d->meta_buf[d->meta_pos] = '\0';
                icy_emit_stream_title(d);
                d->meta_pos = 0;
                d->audio_rem = d->metaint;
                d->state = BGM4_ICY_AUDIO;
            }
        }
    }

    *audio_written = written;
    return 0;
}

/* ---- T3 net_loader worker ---- */

struct bgm4_net_loader {
    bgm4_daemon_ctx_t *ctx;
    bgm4_stream_ring_t *ring;

    pthread_t thread;
    int started;
    _Atomic int stop_req;
    _Atomic int exited;
    _Atomic int wake_pending;
    pthread_mutex_t exit_mu;
    pthread_cond_t exit_cv;
    int exit_use_monotonic;

    pthread_mutex_t cmd_mu;
    bgm4_loader_cmd_t cmds[BGM4_LOADER_CMD_CAP];
    uint32_t cmd_head;
    uint32_t cmd_tail;
    uint32_t cmd_count;

    CURLM *multi;
    CURL *active_easy;
    struct curl_slist *active_headers;
    struct curl_slist *active_http200_aliases;
    struct curl_blob ca_blob;
    char active_errbuf[CURL_ERROR_SIZE];
    char active_url[BGM4_MAX_URL_LEN];

    int handle_paused;
    int low_speed_disarmed;
    size_t paused_need_bytes;
    int stream_abort;
    int active_http_checked;
    long active_http_code;
    char active_content_type[128];
    int active_content_type_invalid;
    int active_content_rejected;
    char active_reject_reason[64];
    uint8_t active_sniff_buf[BGM4_SNIFF_BYTES];
    size_t active_sniff_len;
    int active_sniff_done;
    uint64_t active_bytes_received;
    uint32_t active_seek_ms;
    uint64_t active_range_base;
    uint64_t active_resume_offset;
    int active_expect_206;
    int active_range_unsupported;
    uint64_t active_stream_pushed;
    uint64_t active_skip_remaining;
    uint64_t active_skip_initial;
    int active_has_content_range;
    uint64_t active_cr_start;
    uint64_t active_stream_start_ms;
    uint32_t reconnect_attempts;
    uint32_t partial_eof_retries;
    int reconnect_pending;
    uint64_t reconnect_at_ms;
    int force_fresh_connect;
    uint64_t last_mono_ms;
    uint64_t last_real_ms;
    int have_clock_baseline;
    uint32_t active_epoch;
    int active_has_track;
    bgm4_track_t active_track;
    bgm4_icy_demux_t icy;

    int local_fd;
    uint64_t local_file_size;
    int local_eof_reached;
    uint8_t io_buf[BGM4_LOADER_IO_CHUNK];
};

static int stream_epoch_cancelled(const bgm4_net_loader_t *nl) {
    return atomic_load(&nl->stop_req) ||
           nl->stream_abort ||
           !nl->ring ||
           atomic_load(&nl->ring->aborted) ||
           atomic_load(&nl->ring->epoch) != nl->active_epoch;
}

static void on_icy_title_cb(void *user, const char *title) {
    bgm4_net_loader_t *nl = (bgm4_net_loader_t *)user;
    if (!nl || !nl->ctx || !nl->ring || !title || !nl->active_has_track ||
        nl->active_epoch == 0U || stream_epoch_cancelled(nl)) {
        return;
    }
    bgm4_daemon_on_icy_title(nl->ctx, nl->active_epoch, title);
}

static uint64_t loader_clock_ms(clockid_t clk) {
    struct timespec ts;
    if (clock_gettime(clk, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static CURLcode check_curl_setopt(CURLcode rc, const char *opt_name,
                                  char errbuf[CURL_ERROR_SIZE]) {
    if (rc != CURLE_OK) {
        bgm4_log(BGM4_LOG_ERROR, "net_loader: setopt %s failed: %s (%d)",
                 opt_name, curl_easy_strerror(rc), (int)rc);
        if (errbuf && errbuf[0] == '\0') {
            snprintf(errbuf, CURL_ERROR_SIZE, "setopt %s failed: %s",
                     opt_name, curl_easy_strerror(rc));
        }
    }
    return rc;
}

#define BGM4_SETOPT_GOTO(eh, opt, val, errbuf, label)                            \
    do {                                                                         \
        if (check_curl_setopt(curl_easy_setopt((eh), (opt), (val)), #opt,        \
                              (errbuf)) != CURLE_OK) {                           \
            goto label;                                                          \
        }                                                                        \
    } while (0)

#define BGM4_SETOPT_RET(eh, opt, val, errbuf)                                    \
    do {                                                                         \
        if (check_curl_setopt(curl_easy_setopt((eh), (opt), (val)), #opt,        \
                              (errbuf)) != CURLE_OK) {                           \
            return -EIO;                                                         \
        }                                                                        \
    } while (0)

#if !(defined(LIBCURL_VERSION_NUM) && LIBCURL_VERSION_NUM >= 0x074d00)
static int g_cacert_verified = 0;

static int ensure_cacert_file(const char *ca_path) {
    pthread_mutex_lock(&g_curl_init_mu);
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
    pthread_mutex_unlock(&g_curl_init_mu);
    return rc;
}
#endif

static int configure_common_curl_opts(CURL *eh, const struct curl_blob *ca_blob,
                                      const char *url, char *errbuf) {
    if (errbuf) {
        errbuf[0] = '\0';
        BGM4_SETOPT_RET(eh, CURLOPT_ERRORBUFFER, errbuf, errbuf);
    }
#if defined(LIBCURL_VERSION_NUM) && LIBCURL_VERSION_NUM >= 0x074d00
    BGM4_SETOPT_RET(eh, CURLOPT_CAINFO_BLOB, ca_blob, errbuf);
#else
    (void)ca_blob;
    char ca_path[BGM4_MAX_PATH_LEN];
    int cn = snprintf(ca_path, sizeof(ca_path), "%s/cacert.pem", BGM4_ROOT_DIR);
    if (cn < 0 || (size_t)cn >= sizeof(ca_path)) {
        return -ENAMETOOLONG;
    }
    int crc = ensure_cacert_file(ca_path);
    if (crc != 0) {
        return crc;
    }
    BGM4_SETOPT_RET(eh, CURLOPT_CAINFO, ca_path, errbuf);
#endif
    BGM4_SETOPT_RET(eh, CURLOPT_SSL_VERIFYPEER, 1L, errbuf);
    BGM4_SETOPT_RET(eh, CURLOPT_SSL_VERIFYHOST, 2L, errbuf);
    BGM4_SETOPT_RET(eh, CURLOPT_NOSIGNAL, 1L, errbuf);
    int is_https = (url && strncasecmp(url, "https://", 8) == 0);
#if defined(LIBCURL_VERSION_NUM) && LIBCURL_VERSION_NUM >= 0x075500
    const char *allowed = is_https ? "https" : "http,https";
    BGM4_SETOPT_RET(eh, CURLOPT_REDIR_PROTOCOLS_STR, allowed, errbuf);
    BGM4_SETOPT_RET(eh, CURLOPT_PROTOCOLS_STR, allowed, errbuf);
#else
    long allowed = (long)(is_https ? CURLPROTO_HTTPS : (CURLPROTO_HTTP | CURLPROTO_HTTPS));
    BGM4_SETOPT_RET(eh, CURLOPT_REDIR_PROTOCOLS, allowed, errbuf);
    BGM4_SETOPT_RET(eh, CURLOPT_PROTOCOLS, allowed, errbuf);
#endif
    BGM4_SETOPT_RET(eh, CURLOPT_FOLLOWLOCATION, 1L, errbuf);
    BGM4_SETOPT_RET(eh, CURLOPT_MAXREDIRS, 5L, errbuf);
    BGM4_SETOPT_RET(eh, CURLOPT_CONNECTTIMEOUT_MS, 5000L, errbuf);
    BGM4_SETOPT_RET(eh, CURLOPT_LOW_SPEED_LIMIT, 1024L, errbuf);
    BGM4_SETOPT_RET(eh, CURLOPT_LOW_SPEED_TIME, 15L, errbuf);
    BGM4_SETOPT_RET(eh, CURLOPT_USERAGENT, "BGM4/1.0", errbuf);
    return 0;
}

static int extract_content_type(const char *line, size_t len, char *out, size_t out_sz) {
    static const char k_hdr[] = "content-type";
    static const size_t k_hdr_len = sizeof(k_hdr) - 1U;
    if (!line || !out || out_sz == 0 || len <= k_hdr_len) {
        return 0;
    }
    for (size_t i = 0; i < k_hdr_len; i++) {
        if (tolower((unsigned char)line[i]) != k_hdr[i]) {
            return 0;
        }
    }
    size_t pos = k_hdr_len;
    while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) {
        pos++;
    }
    if (pos >= len || line[pos] != ':') {
        return 0;
    }
    pos++;
    while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) {
        pos++;
    }
    size_t end = pos;
    while (end < len && line[end] != ';' && line[end] != '\r' && line[end] != '\n') {
        end++;
    }
    while (end > pos && (line[end - 1] == ' ' || line[end - 1] == '\t')) {
        end--;
    }
    size_t copy_n = end - pos;
    if (copy_n >= out_sz) {
        copy_n = out_sz - 1U;
    }
    for (size_t i = 0; i < copy_n; i++) {
        out[i] = (char)tolower((unsigned char)line[pos + i]);
    }
    out[copy_n] = '\0';
    return 1;
}

static int parse_content_range_start(const char *line, size_t len, uint64_t *out_start) {
    static const char k_hdr[] = "content-range";
    static const size_t k_hdr_len = sizeof(k_hdr) - 1U;
    static const char k_unit[] = "bytes";
    static const size_t k_unit_len = sizeof(k_unit) - 1U;
    if (!line || !out_start || len <= k_hdr_len) {
        return -1;
    }
    for (size_t i = 0; i < k_hdr_len; i++) {
        if (tolower((unsigned char)line[i]) != k_hdr[i]) {
            return -1;
        }
    }
    size_t pos = k_hdr_len;
    while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) {
        pos++;
    }
    if (pos >= len || line[pos] != ':') {
        return -1;
    }
    pos++;
    while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) {
        pos++;
    }
    if (len - pos <= k_unit_len) {
        return 0;
    }
    for (size_t i = 0; i < k_unit_len; i++) {
        if (tolower((unsigned char)line[pos + i]) != k_unit[i]) {
            return 0;
        }
    }
    pos += k_unit_len;
    if (pos >= len || (line[pos] != ' ' && line[pos] != '\t')) {
        return 0;
    }
    while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) {
        pos++;
    }
    if (pos >= len || !isdigit((unsigned char)line[pos])) {
        return 0;
    }
    uint64_t start = 0;
    while (pos < len && isdigit((unsigned char)line[pos])) {
        uint64_t digit = (uint64_t)(line[pos] - '0');
        if (start > (UINT64_MAX - digit) / 10ULL) {
            return 0;
        }
        start = start * 10ULL + digit;
        pos++;
    }
    if (pos >= len || line[pos] != '-') {
        return 0;
    }
    pos++;
    if (pos >= len || !isdigit((unsigned char)line[pos])) {
        return 0;
    }
    uint64_t end = 0;
    while (pos < len && isdigit((unsigned char)line[pos])) {
        uint64_t digit = (uint64_t)(line[pos] - '0');
        if (end > (UINT64_MAX - digit) / 10ULL) {
            return 0;
        }
        end = end * 10ULL + digit;
        pos++;
    }
    if (end < start) {
        return 0;
    }
    if (pos >= len || line[pos] != '/') {
        return 0;
    }
    pos++;
    if (pos >= len) {
        return 0;
    }
    if (line[pos] == '*') {
        pos++;
    } else if (isdigit((unsigned char)line[pos])) {
        uint64_t total = 0;
        while (pos < len && isdigit((unsigned char)line[pos])) {
            uint64_t digit = (uint64_t)(line[pos] - '0');
            if (total > (UINT64_MAX - digit) / 10ULL) {
                return 0;
            }
            total = total * 10ULL + digit;
            pos++;
        }
        if (start >= total || end >= total) {
            return 0;
        }
    } else {
        return 0;
    }
    while (pos < len && (line[pos] == ' ' || line[pos] == '\t' ||
                         line[pos] == '\r' || line[pos] == '\n')) {
        pos++;
    }
    if (pos != len) {
        return 0;
    }
    *out_start = start;
    return 1;
}

static int content_type_is_allowed(const char *mime) {
    if (!mime || mime[0] == '\0') {
        return 1; /* Omitted Content-Type allowed for raw ICY streams. */
    }
    if (strncmp(mime, "text/", 5) == 0 ||
        strcmp(mime, "application/xml") == 0 ||
        strcmp(mime, "application/json") == 0 ||
        strcmp(mime, "application/xhtml+xml") == 0) {
        return 0;
    }
    if ((strncmp(mime, "audio/", 6) == 0 && mime[6] != '\0') ||
        strcmp(mime, "application/octet-stream") == 0 ||
        strcmp(mime, "application/ogg") == 0) {
        return 1;
    }
    return 0;
}

enum {
    SNIFF_NEED_MORE = 0,
    SNIFF_ALLOW = 1,
    SNIFF_REJECT = 2
};

static int starts_with_ci(const uint8_t *buf, size_t len, const char *lit) {
    size_t lit_len = strlen(lit);
    if (len < lit_len) {
        return 0;
    }
    for (size_t i = 0; i < lit_len; i++) {
        if (tolower((unsigned char)buf[i]) != (unsigned char)lit[i]) {
            return 0;
        }
    }
    return 1;
}

static int is_prefix_of_ci(const uint8_t *buf, size_t len, const char *lit) {
    size_t lit_len = strlen(lit);
    if (len >= lit_len) {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        if (tolower((unsigned char)buf[i]) != (unsigned char)lit[i]) {
            return 0;
        }
    }
    return 1;
}

static int mem_contains_ci(const uint8_t *hay, size_t hay_len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || hay_len < nlen) {
        return 0;
    }
    for (size_t i = 0; i + nlen <= hay_len; i++) {
        size_t j = 0;
        while (j < nlen && tolower((unsigned char)hay[i + j]) == (unsigned char)needle[j]) {
            j++;
        }
        if (j == nlen) {
            return 1;
        }
    }
    return 0;
}

static int sniff_payload(const uint8_t *buf, size_t len, int is_final,
                         const char **out_reason) {
    static const char *const k_xml_prefixes[] = {
        "<subsonic-response",
        "<error",
        "<?xml",
        "<!doctype",
        "<html"
    };
    size_t off = 0;
    if (len >= 3U && buf[0] == 0xEFU && buf[1] == 0xBBU && buf[2] == 0xBFU) {
        off = 3U;
    }
    while (off < len && (buf[off] == ' ' || buf[off] == '\t' ||
                         buf[off] == '\r' || buf[off] == '\n')) {
        off++;
    }
    if (off == len) {
        return (is_final || len >= BGM4_SNIFF_BYTES) ? SNIFF_ALLOW : SNIFF_NEED_MORE;
    }
    const uint8_t *p = buf + off;
    size_t rem = len - off;
    if (p[0] == '<') {
        int maybe_prefix = 0;
        for (size_t i = 0; i < sizeof(k_xml_prefixes) / sizeof(k_xml_prefixes[0]); i++) {
            if (starts_with_ci(p, rem, k_xml_prefixes[i])) {
                if (out_reason) *out_reason = "unexpected XML/HTML payload";
                return SNIFF_REJECT;
            }
            if (is_prefix_of_ci(p, rem, k_xml_prefixes[i])) {
                maybe_prefix = 1;
            }
        }
        if (maybe_prefix && !is_final && len < BGM4_SNIFF_BYTES) {
            return SNIFF_NEED_MORE;
        }
        return SNIFF_ALLOW;
    }
    if (p[0] == '{') {
        if (mem_contains_ci(p, rem, "subsonic-response") &&
            mem_contains_ci(p, rem, "failed")) {
            if (out_reason) *out_reason = "subsonic error payload";
            return SNIFF_REJECT;
        }
        if (mem_contains_ci(p, rem, "\"error\"")) {
            if (out_reason) *out_reason = "JSON error payload";
            return SNIFF_REJECT;
        }
        if (!is_final && len < BGM4_SNIFF_BYTES) {
            return SNIFF_NEED_MORE;
        }
        return SNIFF_ALLOW;
    }
    return SNIFF_ALLOW;
}

static int feed_bytes_to_ring(bgm4_net_loader_t *nl, const uint8_t *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > sizeof(nl->io_buf)) {
            chunk = sizeof(nl->io_buf);
        }
        size_t audio_n = 0;
        int rc = bgm4_icy_demux_feed(&nl->icy, data + off, chunk,
                                     nl->io_buf, sizeof(nl->io_buf), &audio_n);
        if (rc != 0) {
            return -1;
        }
        if (audio_n > 0) {
            uint32_t pushed = stream_ring_write(nl->ring, nl->io_buf, (uint32_t)audio_n,
                                                nl->active_epoch);
            if (pushed < (uint32_t)audio_n) {
                return -1;
            }
        }
        nl->active_bytes_received += (uint64_t)chunk;
        if (nl->reconnect_attempts > 0 && nl->active_bytes_received >= 64U * 1024U) {
            nl->reconnect_attempts = 0;
        }
        off += chunk;
    }
    return 0;
}

static int is_transient_curl_error(CURLcode res) {
    return res == CURLE_RECV_ERROR ||
           res == CURLE_PARTIAL_FILE ||
           res == CURLE_OPERATION_TIMEDOUT ||
           res == CURLE_GOT_NOTHING ||
           res == CURLE_COULDNT_CONNECT;
}

static int stream_xferinfo_cb(void *clientp, int64_t dltotal, int64_t dlnow,
                              int64_t ultotal, int64_t ulnow) {
    (void)dltotal;
    (void)dlnow;
    (void)ultotal;
    (void)ulnow;
    bgm4_net_loader_t *nl = (bgm4_net_loader_t *)clientp;
    return stream_epoch_cancelled(nl) ? 1 : 0;
}

static size_t stream_header_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    bgm4_net_loader_t *nl = (bgm4_net_loader_t *)userdata;
    if (size != 0 && nmemb > SIZE_MAX / size) {
        return 0;
    }
    size_t total = size * nmemb;
    if (!nl || stream_epoch_cancelled(nl)) {
        return 0;
    }
    if ((total >= 5U && strncmp(ptr, "HTTP/", 5) == 0) ||
        (total >= 4U && strncmp(ptr, "ICY ", 4) == 0)) {
        bgm4_icy_demux_cb_t cb = { on_icy_title_cb, nl };
        bgm4_icy_demux_init(&nl->icy, 0, cb);
        nl->active_http_checked = 0;
        nl->active_http_code = 0;
        nl->active_content_type[0] = '\0';
        nl->active_content_type_invalid = 0;
        nl->active_has_content_range = 0;
        nl->active_cr_start = 0;
        return total;
    }
    if ((total == 2U && ptr[0] == '\r' && ptr[1] == '\n') ||
        (total == 1U && ptr[0] == '\n')) {
        if (nl->active_content_type_invalid) {
            long code = 0;
            if (curl_easy_getinfo(nl->active_easy, CURLINFO_RESPONSE_CODE, &code) == CURLE_OK) {
                nl->active_http_code = code;
                if (code >= 300) {
                    return total; /* Redirect or HTTP error handled outside header check. */
                }
            }
            nl->active_content_rejected = 1;
            snprintf(nl->active_reject_reason, sizeof(nl->active_reject_reason),
                     "rejected content-type: %.38s", nl->active_content_type);
            return 0;
        }
        return total;
    }
    if (extract_content_type(ptr, total, nl->active_content_type,
                             sizeof(nl->active_content_type))) {
        nl->active_content_type_invalid = !content_type_is_allowed(nl->active_content_type);
        return total;
    }
    uint64_t cr_start = 0;
    int cr_rc = parse_content_range_start(ptr, total, &cr_start);
    if (cr_rc == 1) {
        nl->active_has_content_range = 1;
        nl->active_cr_start = cr_start;
        return total;
    }
    if (cr_rc == 0) {
        nl->active_has_content_range = 0;
        nl->active_cr_start = 0;
        return total;
    }
    uint32_t metaint = 0;
    if (bgm4_net_header_extract_icy_metaint(ptr, total, &metaint)) {
        bgm4_icy_demux_cb_t cb = { on_icy_title_cb, nl };
        bgm4_icy_demux_init(&nl->icy, metaint, cb);
    }
    return total;
}

static size_t stream_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    bgm4_net_loader_t *nl = (bgm4_net_loader_t *)userdata;
    if (size != 0 && nmemb > SIZE_MAX / size) {
        return 0;
    }
    size_t total = size * nmemb;
    size_t orig_total = total;
    if (!nl || stream_epoch_cancelled(nl)) {
        return 0;
    }
    if (total == 0) {
        return 0;
    }

    if (!nl->active_http_checked) {
        long code = 0;
        if (curl_easy_getinfo(nl->active_easy, CURLINFO_RESPONSE_CODE, &code) == CURLE_OK) {
            nl->active_http_code = code;
        }
        nl->active_http_checked = 1;
    }
    if (nl->active_http_code >= 400) {
        return 0;
    }
    if (nl->active_http_code >= 300 && nl->active_http_code < 400) {
        return total;
    }
    if (!nl->active_expect_206 && nl->active_range_base > 0ULL &&
        (nl->active_http_code != 206 || !nl->active_has_content_range ||
         nl->active_cr_start != nl->active_range_base)) {
        if (nl->active_http_code == 200) {
            nl->active_range_unsupported = 1;
        }
        nl->active_range_base = 0ULL;
        nl->active_seek_ms = 0U;
        if (nl->ring) {
            atomic_store_explicit(&nl->ring->seek_fallback_epoch, nl->active_epoch,
                                  memory_order_release);
        }
    }
    if (nl->active_expect_206) {
        if (nl->active_http_code != 206) {
            nl->active_content_rejected = 1;
            snprintf(nl->active_reject_reason, sizeof(nl->active_reject_reason),
                     "resume requires HTTP 206 (got %ld)", nl->active_http_code);
            return 0;
        }
        if (!nl->active_has_content_range ||
            nl->active_cr_start != nl->active_range_base) {
            nl->active_content_rejected = 1;
            snprintf(nl->active_reject_reason, sizeof(nl->active_reject_reason),
                     "content-range start mismatch");
            return 0;
        }
    }
    if (nl->active_content_type_invalid) {
        nl->active_content_rejected = 1;
        snprintf(nl->active_reject_reason, sizeof(nl->active_reject_reason),
                 "rejected content-type: %.38s", nl->active_content_type);
        return 0;
    }
    if (nl->active_content_rejected) {
        return 0;
    }

    size_t skip_prefix = 0U;
    if (nl->active_skip_remaining > 0ULL) {
        if ((uint64_t)total <= nl->active_skip_remaining) {
            nl->active_skip_remaining -= (uint64_t)total;
            return orig_total;
        }
        skip_prefix = (size_t)nl->active_skip_remaining;
        ptr += skip_prefix;
        total -= skip_prefix;
    }

    if (!nl->active_sniff_done) {
        size_t saved_len = nl->active_sniff_len;
        size_t space = sizeof(nl->active_sniff_buf) - saved_len;
        size_t copied = total < space ? total : space;
        memcpy(nl->active_sniff_buf + saved_len, ptr, copied);
        size_t new_len = saved_len + copied;
        const char *reason = NULL;
        int verdict = sniff_payload(nl->active_sniff_buf, new_len, 0, &reason);
        if (verdict == SNIFF_REJECT) {
            nl->active_content_rejected = 1;
            snprintf(nl->active_reject_reason, sizeof(nl->active_reject_reason),
                     "%s", reason ? reason : "rejected stream payload");
            return 0;
        }
        if (verdict == SNIFF_NEED_MORE) {
            nl->active_sniff_len = new_len;
            nl->active_skip_remaining = 0ULL;
            return orig_total;
        }

        size_t rem_len = total - copied;
        size_t total_push = new_len + rem_len;
        uint32_t free_sp = stream_ring_free_space(nl->ring, nl->active_epoch);
        if (free_sp == 0 && stream_epoch_cancelled(nl)) {
            return 0;
        }
        if (total_push > (size_t)nl->ring->cap) {
            return 0;
        }
        if (total_push > (size_t)free_sp) {
            nl->paused_need_bytes = total_push;
            nl->handle_paused = 1;
            atomic_store(&nl->ring->curl_paused_waiting, 1);
            return CURL_WRITEFUNC_PAUSE;
        }
        nl->active_skip_remaining = 0ULL;
        nl->active_sniff_done = 1;
        nl->active_sniff_len = 0;
        if (new_len > 0 && feed_bytes_to_ring(nl, nl->active_sniff_buf, new_len) != 0) {
            return 0;
        }
        if (rem_len > 0 && feed_bytes_to_ring(nl, (const uint8_t *)ptr + copied, rem_len) != 0) {
            return 0;
        }
        return orig_total;
    }

    uint32_t free_sp = stream_ring_free_space(nl->ring, nl->active_epoch);
    if (free_sp == 0 && stream_epoch_cancelled(nl)) {
        return 0;
    }
    uint32_t cap = nl->ring->cap;
    if (total > (size_t)cap) {
        return 0; /* Single callback chunk exceeds entire ring; avoid permanent pause. */
    }
    if (total > (size_t)free_sp) {
        nl->paused_need_bytes = total;
        nl->handle_paused = 1;
        atomic_store(&nl->ring->curl_paused_waiting, 1);
        return CURL_WRITEFUNC_PAUSE;
    }

    nl->active_skip_remaining = 0ULL;
    if (feed_bytes_to_ring(nl, (const uint8_t *)ptr, total) != 0) {
        return 0;
    }
    return orig_total;
}

static void close_active_stream(bgm4_net_loader_t *nl) {
    if (nl->active_easy) {
        curl_multi_remove_handle(nl->multi, nl->active_easy);
        curl_easy_cleanup(nl->active_easy);
        nl->active_easy = NULL;
    }
    if (nl->active_headers) {
        curl_slist_free_all(nl->active_headers);
        nl->active_headers = NULL;
    }
    if (nl->active_http200_aliases) {
        curl_slist_free_all(nl->active_http200_aliases);
        nl->active_http200_aliases = NULL;
    }
    if (nl->local_fd >= 0) {
        close(nl->local_fd);
        nl->local_fd = -1;
    }
    secure_zero(nl->active_url, sizeof(nl->active_url));
    nl->active_errbuf[0] = '\0';
    nl->handle_paused = 0;
    nl->low_speed_disarmed = 0;
    nl->paused_need_bytes = 0;
    nl->stream_abort = 0;
    nl->active_http_checked = 0;
    nl->active_http_code = 0;
    nl->active_content_type[0] = '\0';
    nl->active_content_type_invalid = 0;
    nl->active_content_rejected = 0;
    nl->active_reject_reason[0] = '\0';
    nl->active_sniff_len = 0;
    nl->active_sniff_done = 0;
    nl->active_bytes_received = 0;
    nl->active_skip_remaining = 0ULL;
    nl->active_skip_initial = 0ULL;
    nl->active_seek_ms = 0;
    nl->active_range_base = 0;
    nl->active_expect_206 = 0;
    nl->active_has_content_range = 0;
    nl->active_cr_start = 0;
    nl->active_stream_start_ms = 0;
    nl->local_file_size = 0;
    nl->local_eof_reached = 0;
    nl->active_has_track = 0;
    atomic_store(&nl->ring->curl_paused_waiting, 0);
}

static void report_stream_error(bgm4_net_loader_t *nl, uint32_t epoch, const char *msg) {
    if (nl->ctx) {
        bgm4_daemon_on_track_error(nl->ctx, epoch, msg ? msg : "stream error");
    }
    stream_ring_set_aborted(nl->ring, epoch);
}

static int open_local_stream(bgm4_net_loader_t *nl, const bgm4_track_t *track,
                             uint32_t epoch, uint32_t seek_ms) {
    if (!bgm4_path_is_allowed(track->local_path)) {
        report_stream_error(nl, epoch, "local path denied");
        return -EACCES;
    }
    int fd = open(track->local_path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        int err = errno;
        char msg[BGM4_MAX_STR_LEN];
        snprintf(msg, sizeof(msg), "local open failed: %s", strerror(err));
        report_stream_error(nl, epoch, msg);
        return -err;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int err = errno;
        close(fd);
        report_stream_error(nl, epoch, "local stat failed");
        return -err;
    }
    if (!S_ISREG(st.st_mode)) {
        int err = S_ISDIR(st.st_mode) ? EISDIR : EINVAL;
        close(fd);
        report_stream_error(nl, epoch, "local path not regular file");
        return -err;
    }

    uint64_t fsize = st.st_size > 0 ? (uint64_t)st.st_size : 0ULL;
    if (seek_ms > 0 && track->duration_ms > 0 && fsize > 0) {
        double ratio = (double)seek_ms / (double)track->duration_ms;
        if (ratio > 1.0) ratio = 1.0;
        uint64_t off = (uint64_t)((double)fsize * ratio);
        if (off >= fsize) {
            off = fsize - 1ULL;
        }
        /* Only raw-byte seek on MP3; container headers (WAV/FLAC/Ogg) require offset 0. */
        if (track->codec == BGM4_CODEC_MP3) {
            (void)lseek(fd, (off_t)off, SEEK_SET);
        }
    }

    nl->local_fd = fd;
    nl->local_file_size = fsize;
    nl->local_eof_reached = 0;
    nl->active_epoch = epoch;
    nl->active_seek_ms = seek_ms;
    nl->active_range_unsupported = 0;
    nl->active_stream_pushed = 0ULL;
    nl->active_track = *track;
    nl->active_has_track = 1;
    return 0;
}

static int build_stream_url(bgm4_net_loader_t *nl, const bgm4_track_t *track,
                            char out_url[BGM4_MAX_URL_LEN]) {
    if (track->source == BGM4_SOURCE_SUBSONIC && track->id[0] != '\0' && nl->ctx) {
        bgm4_queue_state_t *qs = bgm4_daemon_queue(nl->ctx);
        bgm4_config_t *cfg = (bgm4_config_t *)calloc(1, sizeof(*cfg));
        if (!cfg) {
            return -ENOMEM;
        }
        if (qs && queue_state_get_config(qs, cfg, 1) == 0 && cfg->subsonic_url[0] != '\0') {
            char enc_id[BGM4_MAX_STR_LEN * 3U + 1U];
            char extra[BGM4_MAX_STR_LEN * 3U + 8U];
            int rc = bgm4_url_encode(track->id, enc_id, sizeof(enc_id));
            if (rc == 0) {
                snprintf(extra, sizeof(extra), "id=%s", enc_id);
                rc = bgm4_subsonic_build_url(cfg, "stream", extra, out_url, BGM4_MAX_URL_LEN);
            }
            secure_zero(cfg, sizeof(*cfg));
            free(cfg);
            return rc;
        }
        secure_zero(cfg, sizeof(*cfg));
        free(cfg);
    }
    if (!is_http_url(track->url)) {
        return -EINVAL;
    }
    int n = snprintf(out_url, BGM4_MAX_URL_LEN, "%s", track->url);
    return (n < 0 || (size_t)n >= BGM4_MAX_URL_LEN) ? -ENOSPC : 0;
}

static int open_http_stream(bgm4_net_loader_t *nl, const bgm4_track_t *track,
                            uint32_t epoch, uint32_t seek_ms) {
    int rc = build_stream_url(nl, track, nl->active_url);
    if (rc != 0) {
        secure_zero(nl->active_url, sizeof(nl->active_url));
        report_stream_error(nl, epoch, "invalid stream url");
        return rc;
    }

    CURL *eh = curl_easy_init();
    if (!eh) {
        secure_zero(nl->active_url, sizeof(nl->active_url));
        report_stream_error(nl, epoch, "curl init failed");
        return -ENOMEM;
    }

    bgm4_icy_demux_cb_t cb = { on_icy_title_cb, nl };
    bgm4_icy_demux_init(&nl->icy, 0, cb);
    nl->active_epoch = epoch;
    nl->active_seek_ms = seek_ms;
    nl->active_stream_start_ms = loader_clock_ms(CLOCK_MONOTONIC);
    nl->active_track = *track;
    nl->active_has_track = 1;
    nl->stream_abort = 0;
    nl->handle_paused = 0;
    nl->low_speed_disarmed = 0;
    nl->paused_need_bytes = 0;
    nl->active_http_checked = 0;
    nl->active_http_code = 0;
    nl->active_content_type[0] = '\0';
    nl->active_content_type_invalid = 0;
    nl->active_has_content_range = 0;
    nl->active_cr_start = 0;
    nl->active_content_rejected = 0;
    nl->active_reject_reason[0] = '\0';
    nl->active_sniff_len = 0;
    nl->active_sniff_done = 0;
    nl->active_bytes_received = 0;
    nl->active_skip_remaining = 0ULL;
    nl->active_skip_initial = 0ULL;

    if (configure_common_curl_opts(eh, &nl->ca_blob, nl->active_url, nl->active_errbuf) != 0) {
        goto fail;
    }
    if (nl->force_fresh_connect) {
        BGM4_SETOPT_GOTO(eh, CURLOPT_FRESH_CONNECT, 1L, nl->active_errbuf, fail);
    }
    BGM4_SETOPT_GOTO(eh, CURLOPT_URL, nl->active_url, nl->active_errbuf, fail);
    BGM4_SETOPT_GOTO(eh, CURLOPT_WRITEFUNCTION, stream_write_cb, nl->active_errbuf, fail);
    BGM4_SETOPT_GOTO(eh, CURLOPT_WRITEDATA, nl, nl->active_errbuf, fail);
    BGM4_SETOPT_GOTO(eh, CURLOPT_HEADERFUNCTION, stream_header_cb, nl->active_errbuf, fail);
    BGM4_SETOPT_GOTO(eh, CURLOPT_HEADERDATA, nl, nl->active_errbuf, fail);
    BGM4_SETOPT_GOTO(eh, CURLOPT_NOPROGRESS, 0L, nl->active_errbuf, fail);
    BGM4_SETOPT_GOTO(eh, CURLOPT_XFERINFOFUNCTION, stream_xferinfo_cb, nl->active_errbuf, fail);
    BGM4_SETOPT_GOTO(eh, CURLOPT_XFERINFODATA, nl, nl->active_errbuf, fail);

    nl->active_http200_aliases = curl_slist_append(NULL, "ICY 200 OK");
    if (!nl->active_http200_aliases) {
        snprintf(nl->active_errbuf, sizeof(nl->active_errbuf), "curl_slist_append failed");
        goto fail;
    }
    BGM4_SETOPT_GOTO(eh, CURLOPT_HTTP200ALIASES, nl->active_http200_aliases,
                     nl->active_errbuf, fail);

    if (track->source == BGM4_SOURCE_ICY) {
        nl->active_headers = curl_slist_append(NULL, "Icy-MetaData: 1");
        if (!nl->active_headers) {
            snprintf(nl->active_errbuf, sizeof(nl->active_errbuf), "curl_slist_append failed");
            goto fail;
        }
        BGM4_SETOPT_GOTO(eh, CURLOPT_HTTPHEADER, nl->active_headers, nl->active_errbuf, fail);
    }

    nl->active_range_base = 0;
    nl->active_expect_206 = 0;
    if (nl->active_resume_offset > 0ULL && track->source != BGM4_SOURCE_ICY &&
        !nl->active_range_unsupported) {
        char range[64];
        snprintf(range, sizeof(range), "%llu-",
                 (unsigned long long)nl->active_resume_offset);
        BGM4_SETOPT_GOTO(eh, CURLOPT_RANGE, range, nl->active_errbuf, fail);
        nl->active_range_base = nl->active_resume_offset;
        nl->active_expect_206 = 1;
        nl->active_sniff_done = 1;
    } else if (seek_ms > 0 && track->source != BGM4_SOURCE_ICY &&
               !nl->active_range_unsupported &&
               track->codec == BGM4_CODEC_MP3 &&
               track->duration_ms > 0 && track->size_bytes > 0) {
        double ratio = (double)seek_ms / (double)track->duration_ms;
        if (ratio > 1.0) ratio = 1.0;
        uint64_t off = (uint64_t)((double)track->size_bytes * ratio);
        if (off < track->size_bytes) {
            char range[64];
            snprintf(range, sizeof(range), "%llu-", (unsigned long long)off);
            BGM4_SETOPT_GOTO(eh, CURLOPT_RANGE, range, nl->active_errbuf, fail);
            nl->active_range_base = off;
            nl->active_expect_206 = 0;
        }
    } else if (nl->active_range_unsupported && nl->active_stream_pushed > 0ULL &&
               track->source != BGM4_SOURCE_ICY) {
        nl->active_skip_remaining = nl->active_stream_pushed;
        nl->active_skip_initial = nl->active_stream_pushed;
        nl->active_sniff_done = 1;
    }

    CURLMcode mc = curl_multi_add_handle(nl->multi, eh);
    if (mc != CURLM_OK) {
        snprintf(nl->active_errbuf, sizeof(nl->active_errbuf), "%s", curl_multi_strerror(mc));
        goto fail;
    }
    nl->force_fresh_connect = 0;
    nl->active_easy = eh;
    return 0;

fail: {
        char err_copy[CURL_ERROR_SIZE];
        snprintf(err_copy, sizeof(err_copy), "%s",
                 nl->active_errbuf[0] != '\0' ? nl->active_errbuf : "curl setup failed");
        curl_easy_cleanup(eh);
        close_active_stream(nl);
        nl->active_range_unsupported = 0;
        nl->active_stream_pushed = 0ULL;
        report_stream_error(nl, epoch, err_copy);
        return -EIO;
    }
}

static void start_stream_cmd(bgm4_net_loader_t *nl, const bgm4_track_t *track,
                             uint32_t epoch, uint32_t seek_ms) {
    nl->reconnect_attempts = 0;
    nl->partial_eof_retries = 0;
    nl->reconnect_pending = 0;
    nl->reconnect_at_ms = 0;
    nl->active_resume_offset = 0;
    nl->active_range_base = 0;
    nl->active_expect_206 = 0;
    nl->active_range_unsupported = 0;
    nl->active_stream_pushed = 0ULL;
    close_active_stream(nl);
    if (track->source == BGM4_SOURCE_LOCAL ||
        (track->cached && track->local_path[0] != '\0')) {
        (void)open_local_stream(nl, track, epoch, seek_ms);
    } else {
        (void)open_http_stream(nl, track, epoch, seek_ms);
    }
}

static void process_commands(bgm4_net_loader_t *nl) {
    for (;;) {
        bgm4_loader_cmd_t cmd;
        pthread_mutex_lock(&nl->cmd_mu);
        if (nl->cmd_count == 0) {
            pthread_mutex_unlock(&nl->cmd_mu);
            break;
        }
        cmd = nl->cmds[nl->cmd_head];
        nl->cmd_head = (nl->cmd_head + 1U) % BGM4_LOADER_CMD_CAP;
        nl->cmd_count--;
        pthread_mutex_unlock(&nl->cmd_mu);

        if (cmd.type == BGM4_LOADER_CMD_STOP) {
            if (cmd.epoch == 0 || cmd.epoch >= nl->active_epoch) {
                nl->reconnect_attempts = 0;
                nl->partial_eof_retries = 0;
                nl->reconnect_pending = 0;
                nl->reconnect_at_ms = 0;
                nl->active_resume_offset = 0;
                nl->active_range_base = 0;
                nl->active_expect_206 = 0;
                nl->active_range_unsupported = 0;
                nl->active_stream_pushed = 0ULL;
                close_active_stream(nl);
            }
        } else if (cmd.type == BGM4_LOADER_CMD_LOAD_TRACK) {
            start_stream_cmd(nl, &cmd.track, cmd.epoch, cmd.seek_ms);
        } else if (cmd.type == BGM4_LOADER_CMD_SEEK) {
            if (nl->active_has_track && cmd.epoch == nl->active_epoch) {
                bgm4_track_t track = nl->active_track;
                start_stream_cmd(nl, &track, cmd.epoch, cmd.seek_ms);
            }
        }
    }
}

static int pump_local_stream(bgm4_net_loader_t *nl) {
    if (nl->local_fd < 0 || nl->local_eof_reached) {
        return 0;
    }
    if (stream_epoch_cancelled(nl)) {
        close_active_stream(nl);
        return 0;
    }
    uint32_t chunk = BGM4_LOADER_IO_CHUNK;
    if (chunk > nl->ring->cap / 2U && nl->ring->cap > 1U) {
        chunk = nl->ring->cap / 2U;
    }
    uint32_t free_sp = stream_ring_free_space(nl->ring, nl->active_epoch);
    if (free_sp == 0 && stream_epoch_cancelled(nl)) {
        close_active_stream(nl);
        return 0;
    }
    if (free_sp < chunk) {
        return 1; /* Waiting for ring space. */
    }

    ssize_t n;
    do {
        n = read(nl->local_fd, nl->io_buf, chunk);
    } while (n < 0 && errno == EINTR);

    if (n > 0) {
        uint32_t off = 0;
        while (off < (uint32_t)n) {
            if (stream_epoch_cancelled(nl)) {
                close_active_stream(nl);
                return 0;
            }
            uint32_t pushed = stream_ring_write(nl->ring, nl->io_buf + off,
                                                (uint32_t)n - off, nl->active_epoch);
            if (pushed == 0) {
                break;
            }
            off += pushed;
        }
        return 2; /* Progress made; poll with 0 ms next tick. */
    }

    uint32_t epoch = nl->active_epoch;
    if (n == 0) {
        close_active_stream(nl);
        stream_ring_set_eof(nl->ring, epoch);
        return 0;
    }

    int err = errno;
    close_active_stream(nl);
    char msg[BGM4_MAX_STR_LEN];
    snprintf(msg, sizeof(msg), "local read failed: %s", strerror(err));
    report_stream_error(nl, epoch, msg);
    return 0;
}

static void maybe_resume_paused_curl(bgm4_net_loader_t *nl) {
    if (!nl->active_easy || !nl->handle_paused) {
        return;
    }
    if (stream_epoch_cancelled(nl)) {
        nl->handle_paused = 0;
        nl->low_speed_disarmed = 0;
        atomic_store(&nl->ring->curl_paused_waiting, 0);
        curl_easy_pause(nl->active_easy, CURLPAUSE_CONT);
        return;
    }
    uint32_t free_sp = stream_ring_free_space(nl->ring, nl->active_epoch);
    if (free_sp == 0 && stream_epoch_cancelled(nl)) {
        nl->handle_paused = 0;
        nl->low_speed_disarmed = 0;
        atomic_store(&nl->ring->curl_paused_waiting, 0);
        curl_easy_pause(nl->active_easy, CURLPAUSE_CONT);
        return;
    }
    uint32_t thresh = nl->ring->cap / 4U;
    if (thresh > (uint32_t)CURL_MAX_WRITE_SIZE) {
        thresh = (uint32_t)CURL_MAX_WRITE_SIZE;
    }
    if ((size_t)free_sp >= thresh && (size_t)free_sp >= nl->paused_need_bytes) {
        size_t prev_need = nl->paused_need_bytes;
        nl->handle_paused = 0;
        nl->paused_need_bytes = 0;
        atomic_store(&nl->ring->curl_paused_waiting, 0);
        CURLcode pc = curl_easy_pause(nl->active_easy, CURLPAUSE_CONT);
        if (pc != CURLE_OK) {
            nl->handle_paused = 1;
            nl->paused_need_bytes = prev_need;
            atomic_store(&nl->ring->curl_paused_waiting, 1);
            bgm4_log(BGM4_LOG_WARN, "net_loader: curl_easy_pause resume failed (%d)", (int)pc);
        } else if (nl->low_speed_disarmed && !nl->handle_paused) {
            CURLcode ls_rc = curl_easy_setopt(nl->active_easy, CURLOPT_LOW_SPEED_LIMIT, 1024L);
            CURLcode lt_rc = curl_easy_setopt(nl->active_easy, CURLOPT_LOW_SPEED_TIME, 15L);
            if (ls_rc == CURLE_OK && lt_rc == CURLE_OK) {
                nl->low_speed_disarmed = 0;
            } else {
                (void)curl_easy_setopt(nl->active_easy, CURLOPT_LOW_SPEED_LIMIT, 0L);
                (void)curl_easy_setopt(nl->active_easy, CURLOPT_LOW_SPEED_TIME, 0L);
            }
        }
    }
}

static void drain_multi_messages(bgm4_net_loader_t *nl) {
    int msgs = 0;
    CURLMsg *msg;
    while ((msg = curl_multi_info_read(nl->multi, &msgs)) != NULL) {
        if (msg->msg != CURLMSG_DONE || msg->easy_handle != nl->active_easy) {
            continue;
        }
        CURLcode res = msg->data.result;
        long http_code = 0;
        (void)curl_easy_getinfo(msg->easy_handle, CURLINFO_RESPONSE_CODE, &http_code);
        uint32_t epoch = nl->active_epoch;
        int cancelled = stream_epoch_cancelled(nl);
        int rejected = nl->active_content_rejected;
        char reject_reason[sizeof(nl->active_reject_reason)];
        snprintf(reject_reason, sizeof(reject_reason), "%s", nl->active_reject_reason);
        if (!cancelled && !rejected && nl->active_content_type_invalid &&
            (http_code == 0 || (http_code >= 200 && http_code < 300))) {
            rejected = 1;
            snprintf(reject_reason, sizeof(reject_reason),
                     "rejected content-type: %.38s", nl->active_content_type);
        }
        if (!cancelled && !rejected && res == CURLE_OK &&
            (http_code == 0 || (http_code >= 200 && http_code < 300)) &&
            !nl->active_sniff_done && nl->active_sniff_len > 0) {
            const char *reason = NULL;
            if (sniff_payload(nl->active_sniff_buf, nl->active_sniff_len, 1, &reason) == SNIFF_REJECT) {
                rejected = 1;
                snprintf(reject_reason, sizeof(reject_reason), "%s",
                         reason ? reason : "rejected stream payload");
            } else if (feed_bytes_to_ring(nl, nl->active_sniff_buf, nl->active_sniff_len) != 0) {
                rejected = 1;
                snprintf(reject_reason, sizeof(reject_reason), "ring write failed");
            }
            nl->active_sniff_done = 1;
            nl->active_sniff_len = 0;
        }
        uint32_t seek_ms = nl->active_seek_ms;
        uint64_t range_base = nl->active_range_base;
        int expect_206 = nl->active_expect_206;
        int range_unsupported = nl->active_range_unsupported;
        int has_cr = nl->active_has_content_range;
        uint64_t cr_start = nl->active_cr_start;
        if (!expect_206 && range_base > 0ULL && http_code == 200) {
            range_unsupported = 1;
        }
        if (!cancelled && !rejected && expect_206 && res == CURLE_OK) {
            if (http_code != 206 && http_code < 300) {
                rejected = 1;
                snprintf(reject_reason, sizeof(reject_reason),
                         "resume requires HTTP 206 (got %ld)", http_code);
            } else if (http_code == 206 && (!has_cr || cr_start != range_base)) {
                rejected = 1;
                snprintf(reject_reason, sizeof(reject_reason),
                         "content-range start mismatch");
            }
        }
        if (!expect_206 && range_base > 0ULL &&
            (http_code != 206 || !has_cr || cr_start != range_base)) {
            range_base = 0ULL;
            seek_ms = 0U;
            if (nl->ring) {
                atomic_store_explicit(&nl->ring->seek_fallback_epoch, nl->active_epoch,
                                      memory_order_release);
            }
        }
        uint64_t bytes_received = nl->active_bytes_received;
        uint64_t skip_initial = nl->active_skip_initial;
        uint64_t skip_rem = nl->active_skip_remaining;
        uint64_t skipped_now = (skip_initial >= skip_rem) ? (skip_initial - skip_rem) : 0ULL;
        uint64_t prev_pushed = nl->active_stream_pushed;
        uint64_t http_body_bytes = skipped_now + bytes_received;
#if defined(CURLINFO_CONTENT_LENGTH_DOWNLOAD_T) || (defined(LIBCURL_VERSION_NUM) && LIBCURL_VERSION_NUM >= 0x073700)
        curl_off_t expected_len = -1;
        CURLcode cl_rc = curl_easy_getinfo(msg->easy_handle,
                                           CURLINFO_CONTENT_LENGTH_DOWNLOAD_T,
                                           &expected_len);
        if (!cancelled && !rejected && res == CURLE_OK &&
            nl->active_track.source != BGM4_SOURCE_ICY &&
            (http_code == 0 || (http_code >= 200 && http_code < 300)) &&
            cl_rc == CURLE_OK && expected_len > 0 &&
            http_body_bytes < (uint64_t)expected_len) {
            if (nl->partial_eof_retries < BGM4_LOADER_MAX_RETRIES &&
                http_body_bytes > 0ULL) {
                nl->partial_eof_retries++;
                bgm4_log(BGM4_LOG_WARN,
                         "net_loader: stream truncated (%llu/%llu bytes), retry %u/%u",
                         (unsigned long long)http_body_bytes,
                         (unsigned long long)expected_len,
                         nl->partial_eof_retries, BGM4_LOADER_MAX_RETRIES);
                res = CURLE_PARTIAL_FILE;
            } else {
                rejected = 1;
                snprintf(reject_reason, sizeof(reject_reason), "stream truncated");
            }
        }
#endif
        int has_track = nl->active_has_track;
        bgm4_track_t track = nl->active_track;
        close_active_stream(nl);

        if (cancelled) {
            nl->reconnect_attempts = 0;
            nl->partial_eof_retries = 0;
            nl->reconnect_pending = 0;
            nl->active_resume_offset = 0;
            nl->active_range_unsupported = 0;
            nl->active_stream_pushed = 0ULL;
            continue;
        }
        if (expect_206 && http_code == 416) {
            nl->reconnect_attempts = 0;
            nl->partial_eof_retries = 0;
            nl->reconnect_pending = 0;
            nl->active_resume_offset = 0;
            nl->active_range_unsupported = 0;
            nl->active_stream_pushed = 0ULL;
            stream_ring_set_eof(nl->ring, epoch);
        } else if (rejected) {
            nl->reconnect_attempts = 0;
            nl->partial_eof_retries = 0;
            nl->reconnect_pending = 0;
            nl->active_resume_offset = 0;
            nl->active_range_unsupported = 0;
            nl->active_stream_pushed = 0ULL;
            report_stream_error(nl, epoch,
                                reject_reason[0] != '\0' ? reject_reason : "rejected stream payload");
        } else if (res == CURLE_OK && (http_code == 0 || (http_code >= 200 && http_code < 300))) {
            nl->reconnect_attempts = 0;
            nl->partial_eof_retries = 0;
            nl->reconnect_pending = 0;
            nl->active_resume_offset = 0;
            nl->active_range_unsupported = 0;
            nl->active_stream_pushed = 0ULL;
            if (bytes_received == 0ULL && prev_pushed == 0ULL) {
                report_stream_error(nl, epoch, "empty stream response");
            } else {
                stream_ring_set_eof(nl->ring, epoch);
            }
        } else if (http_code >= 300) {
            nl->reconnect_attempts = 0;
            nl->partial_eof_retries = 0;
            nl->reconnect_pending = 0;
            nl->active_resume_offset = 0;
            nl->active_range_unsupported = 0;
            nl->active_stream_pushed = 0ULL;
            char err_msg[64];
            snprintf(err_msg, sizeof(err_msg), "HTTP %ld", http_code);
            report_stream_error(nl, epoch, err_msg);
        } else if (is_transient_curl_error(res) && has_track &&
                   track.source != BGM4_SOURCE_LOCAL &&
                   nl->reconnect_attempts < BGM4_LOADER_MAX_RETRIES) {
            uint32_t delay_ms = k_reconnect_backoff_ms[nl->reconnect_attempts];
            nl->reconnect_attempts++;
            nl->active_track = track;
            nl->active_epoch = epoch;
            nl->active_has_track = 1;
            nl->active_seek_ms = seek_ms;
            nl->active_range_unsupported = range_unsupported;
            if (range_unsupported) {
                nl->active_stream_pushed = prev_pushed + bytes_received;
                nl->active_resume_offset = 0;
            } else if (track.source != BGM4_SOURCE_ICY &&
                       (bytes_received > 0ULL || expect_206)) {
                uint64_t eff_base = (expect_206 || http_code == 206) ? range_base : 0ULL;
                nl->active_resume_offset = eff_base + bytes_received;
                nl->active_stream_pushed = 0ULL;
            } else {
                nl->active_resume_offset = 0;
                nl->active_stream_pushed = 0ULL;
            }
            nl->reconnect_at_ms = loader_clock_ms(CLOCK_MONOTONIC) + (uint64_t)delay_ms;
            nl->reconnect_pending = 1;
            nl->force_fresh_connect = 1;
            bgm4_log(BGM4_LOG_WARN,
                     "net_loader: transient error %s (%d), retry %u/%u in %u ms",
                     curl_easy_strerror(res), (int)res,
                     nl->reconnect_attempts, BGM4_LOADER_MAX_RETRIES, delay_ms);
        } else {
            nl->reconnect_attempts = 0;
            nl->partial_eof_retries = 0;
            nl->reconnect_pending = 0;
            nl->active_resume_offset = 0;
            nl->active_range_unsupported = 0;
            nl->active_stream_pushed = 0ULL;
            report_stream_error(nl, epoch, curl_easy_strerror(res));
        }
    }
}

static void *net_loader_thread_main(void *arg) {
    bgm4_net_loader_t *nl = (bgm4_net_loader_t *)arg;
    nl->last_mono_ms = loader_clock_ms(CLOCK_MONOTONIC);
    nl->last_real_ms = loader_clock_ms(CLOCK_REALTIME);
    nl->have_clock_baseline = 1;

    while (!atomic_load(&nl->stop_req)) {
        uint64_t now_mono = loader_clock_ms(CLOCK_MONOTONIC);
        uint64_t now_real = loader_clock_ms(CLOCK_REALTIME);
        int wake_ev = atomic_exchange(&nl->wake_pending, 0);
        if (nl->have_clock_baseline) {
            uint64_t dt_mono = (now_mono >= nl->last_mono_ms) ? (now_mono - nl->last_mono_ms) : 0;
            uint64_t dt_real = (now_real >= nl->last_real_ms) ? (now_real - nl->last_real_ms) : 0;
            if (dt_real > dt_mono + BGM4_WAKE_JUMP_MS || dt_mono > BGM4_WAKE_JUMP_MS) {
                wake_ev = 1;
            }
        }
        nl->last_mono_ms = now_mono;
        nl->last_real_ms = now_real;
        nl->have_clock_baseline = 1;
        if (wake_ev) {
            nl->force_fresh_connect = 1;
        }

        process_commands(nl);
        if (atomic_load(&nl->stop_req)) {
            break;
        }

        if (nl->reconnect_pending) {
            if (stream_epoch_cancelled(nl)) {
                nl->reconnect_attempts = 0;
                nl->partial_eof_retries = 0;
                nl->reconnect_pending = 0;
                nl->active_resume_offset = 0;
                nl->active_range_unsupported = 0;
                nl->active_stream_pushed = 0ULL;
                close_active_stream(nl);
            } else if (loader_clock_ms(CLOCK_MONOTONIC) >= nl->reconnect_at_ms) {
                bgm4_track_t track = nl->active_track;
                uint32_t epoch = nl->active_epoch;
                uint32_t seek_ms = nl->active_seek_ms;
                nl->reconnect_pending = 0;
                if (open_http_stream(nl, &track, epoch, seek_ms) != 0) {
                    nl->reconnect_attempts = 0;
                    nl->partial_eof_retries = 0;
                    nl->active_resume_offset = 0;
                    nl->active_range_unsupported = 0;
                    nl->active_stream_pushed = 0ULL;
                }
            }
        }

        int local_state = pump_local_stream(nl);

        maybe_resume_paused_curl(nl);
        if (nl->active_easy) {
            int running = 0;
            (void)curl_multi_perform(nl->multi, &running);
            if (nl->active_easy && nl->handle_paused && !nl->low_speed_disarmed) {
                (void)curl_easy_setopt(nl->active_easy, CURLOPT_LOW_SPEED_LIMIT, 0L);
                (void)curl_easy_setopt(nl->active_easy, CURLOPT_LOW_SPEED_TIME, 0L);
                nl->low_speed_disarmed = 1;
            } else if (nl->active_easy && !nl->handle_paused && nl->low_speed_disarmed) {
                CURLcode ls_rc = curl_easy_setopt(nl->active_easy, CURLOPT_LOW_SPEED_LIMIT, 1024L);
                CURLcode lt_rc = curl_easy_setopt(nl->active_easy, CURLOPT_LOW_SPEED_TIME, 15L);
                if (ls_rc == CURLE_OK && lt_rc == CURLE_OK) {
                    nl->low_speed_disarmed = 0;
                } else {
                    (void)curl_easy_setopt(nl->active_easy, CURLOPT_LOW_SPEED_LIMIT, 0L);
                    (void)curl_easy_setopt(nl->active_easy, CURLOPT_LOW_SPEED_TIME, 0L);
                }
            }
            drain_multi_messages(nl);
        }

        if (atomic_load(&nl->stop_req)) {
            break;
        }
        int poll_ms = BGM4_CURL_POLL_MS;
        if (local_state == 2) {
            poll_ms = 0;
        } else if (local_state == 1) {
            poll_ms = BGM4_LOCAL_WAIT_POLL_MS;
        } else if (nl->reconnect_pending) {
            uint64_t cur = loader_clock_ms(CLOCK_MONOTONIC);
            if (cur >= nl->reconnect_at_ms) {
                poll_ms = 0;
            } else {
                uint64_t rem = nl->reconnect_at_ms - cur;
                if (rem < (uint64_t)poll_ms) {
                    poll_ms = (int)rem;
                }
            }
        }
        int numfds = 0;
        CURLMcode pmc = curl_multi_poll(nl->multi, NULL, 0, poll_ms, &numfds);
        if (pmc != CURLM_OK && !atomic_load(&nl->stop_req)) {
            bgm4_log(BGM4_LOG_WARN, "net_loader: curl_multi_poll failed: %s (%d)",
                     curl_multi_strerror(pmc), (int)pmc);
            struct timespec ts = { 0, 10000000L };
            nanosleep(&ts, NULL);
        }
    }

    nl->reconnect_pending = 0;
    close_active_stream(nl);

    pthread_mutex_lock(&nl->exit_mu);
    atomic_store(&nl->exited, 1);
    pthread_cond_broadcast(&nl->exit_cv);
    pthread_mutex_unlock(&nl->exit_mu);
    return NULL;
}

bgm4_net_loader_t *net_loader_create(bgm4_daemon_ctx_t *ctx, bgm4_stream_ring_t *ring) {
    if (!ring) {
        return NULL;
    }
    if (curl_global_ref_acquire() != 0) {
        return NULL;
    }
    bgm4_net_loader_t *nl = (bgm4_net_loader_t *)calloc(1, sizeof(*nl));
    if (!nl) {
        curl_global_ref_release();
        return NULL;
    }
    nl->ctx = ctx;
    nl->ring = ring;
    nl->local_fd = -1;
    nl->ca_blob.data = (void *)(uintptr_t)bgm4_cacert_pem;
    nl->ca_blob.len = bgm4_cacert_pem_len;
    nl->ca_blob.flags = CURL_BLOB_NOCOPY;
    atomic_init(&nl->stop_req, 0);
    atomic_init(&nl->exited, 0);
    atomic_init(&nl->wake_pending, 0);

    if (pthread_mutex_init(&nl->cmd_mu, NULL) != 0) {
        free(nl);
        curl_global_ref_release();
        return NULL;
    }
    if (pthread_mutex_init(&nl->exit_mu, NULL) != 0) {
        pthread_mutex_destroy(&nl->cmd_mu);
        free(nl);
        curl_global_ref_release();
        return NULL;
    }
    pthread_condattr_t cattr;
    int cond_ok = 0;
    if (pthread_condattr_init(&cattr) == 0) {
#ifndef __ORBIS__
        if (pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC) == 0) {
            nl->exit_use_monotonic = 1;
        }
#endif
        cond_ok = (pthread_cond_init(&nl->exit_cv, &cattr) == 0);
        pthread_condattr_destroy(&cattr);
    }
    if (!cond_ok) {
        pthread_mutex_destroy(&nl->exit_mu);
        pthread_mutex_destroy(&nl->cmd_mu);
        free(nl);
        curl_global_ref_release();
        return NULL;
    }

    nl->multi = curl_multi_init();
    if (!nl->multi) {
        pthread_cond_destroy(&nl->exit_cv);
        pthread_mutex_destroy(&nl->exit_mu);
        pthread_mutex_destroy(&nl->cmd_mu);
        free(nl);
        curl_global_ref_release();
        return NULL;
    }
    return nl;
}

void net_loader_destroy(bgm4_net_loader_t *nl) {
    if (!nl) {
        return;
    }
    if (nl->started) {
        net_loader_request_stop(nl);
        if (net_loader_join(nl, 2200U) != 0) {
            return;
        }
    }
    close_active_stream(nl);
    if (nl->multi) {
        curl_multi_cleanup(nl->multi);
        nl->multi = NULL;
    }
    pthread_cond_destroy(&nl->exit_cv);
    pthread_mutex_destroy(&nl->exit_mu);
    pthread_mutex_destroy(&nl->cmd_mu);
    free(nl);
    curl_global_ref_release();
}

int net_loader_start(bgm4_net_loader_t *nl) {
    if (!nl) {
        return -EINVAL;
    }
    if (nl->started) {
        return 0;
    }
    atomic_store(&nl->stop_req, 0);
    atomic_store(&nl->exited, 0);
    int rc = bgm4_thread_spawn(&nl->thread, BGM4_LOADER_STACK_BYTES, "bgm4_net",
                               net_loader_thread_main, nl);
    if (rc != 0) {
        return rc;
    }
    nl->started = 1;
    return 0;
}

void net_loader_request_stop(bgm4_net_loader_t *nl) {
    if (!nl) {
        return;
    }
    atomic_store(&nl->stop_req, 1);
    if (nl->multi) {
        (void)curl_multi_wakeup(nl->multi);
    }
}

int net_loader_join(bgm4_net_loader_t *nl, uint32_t timeout_ms) {
    if (!nl || !nl->started) {
        return 0;
    }
    pthread_mutex_lock(&nl->exit_mu);
    if (timeout_ms == 0) {
        while (!atomic_load(&nl->exited)) {
            pthread_cond_wait(&nl->exit_cv, &nl->exit_mu);
        }
    } else {
        struct timespec dl;
        clock_gettime(nl->exit_use_monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME, &dl);
        dl.tv_sec += (time_t)(timeout_ms / 1000U);
        dl.tv_nsec += (long)(timeout_ms % 1000U) * 1000000L;
        if (dl.tv_nsec >= 1000000000L) {
            dl.tv_sec += 1;
            dl.tv_nsec -= 1000000000L;
        }
        while (!atomic_load(&nl->exited)) {
            int rc = pthread_cond_timedwait(&nl->exit_cv, &nl->exit_mu, &dl);
            if (rc == ETIMEDOUT) {
                pthread_mutex_unlock(&nl->exit_mu);
                return -ETIMEDOUT;
            }
        }
    }
    pthread_mutex_unlock(&nl->exit_mu);

    (void)pthread_join(nl->thread, NULL);
    nl->started = 0;
    return 0;
}

int net_loader_submit_cmd(bgm4_net_loader_t *nl, const bgm4_loader_cmd_t *cmd) {
    if (!nl || !cmd) {
        return -EINVAL;
    }
    pthread_mutex_lock(&nl->cmd_mu);
    if (nl->cmd_count == BGM4_LOADER_CMD_CAP) {
        if (cmd->type == BGM4_LOADER_CMD_STOP || cmd->type == BGM4_LOADER_CMD_LOAD_TRACK) {
            nl->cmd_head = (nl->cmd_head + 1U) % BGM4_LOADER_CMD_CAP;
            nl->cmd_count--;
        } else {
            pthread_mutex_unlock(&nl->cmd_mu);
            return -EAGAIN;
        }
    }
    nl->cmds[nl->cmd_tail] = *cmd;
    nl->cmd_tail = (nl->cmd_tail + 1U) % BGM4_LOADER_CMD_CAP;
    nl->cmd_count++;
    pthread_mutex_unlock(&nl->cmd_mu);

    if (nl->multi) {
        (void)curl_multi_wakeup(nl->multi);
    }
    return 0;
}

void net_loader_notify_ring_space(bgm4_net_loader_t *nl) {
    if (nl && nl->multi) {
        (void)curl_multi_wakeup(nl->multi);
    }
}

void net_loader_notify_wake(bgm4_net_loader_t *nl) {
    if (!nl) {
        return;
    }
    atomic_store(&nl->wake_pending, 1);
    if (nl->multi) {
        (void)curl_multi_wakeup(nl->multi);
    }
}

/* ---- OpenSubsonic synchronous browse ---- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
    int overflow;
} browse_buf_t;

static size_t browse_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    browse_buf_t *b = (browse_buf_t *)userdata;
    if (size != 0 && nmemb > SIZE_MAX / size) {
        return 0;
    }
    size_t total = size * nmemb;
    if (total == 0) {
        return 0;
    }
    if (total > BGM4_BROWSE_MAX_BODY_BYTES || b->len > BGM4_BROWSE_MAX_BODY_BYTES - total) {
        b->overflow = 1;
        return 0;
    }
    size_t need = b->len + total + 1U;
    if (need > b->cap) {
        size_t new_cap = b->cap ? b->cap : 4096U;
        while (new_cap < need) {
            new_cap *= 2U;
        }
        if (new_cap > BGM4_BROWSE_MAX_BODY_BYTES + 1U) {
            new_cap = BGM4_BROWSE_MAX_BODY_BYTES + 1U;
        }
        char *grown = (char *)bgm4_tracked_realloc(b->data, new_cap);
        if (!grown) {
            return 0;
        }
        b->data = grown;
        b->cap = new_cap;
    }
    memcpy(b->data + b->len, ptr, total);
    b->len += total;
    b->data[b->len] = '\0';
    return total;
}

static int browse_xferinfo_cb(void *clientp, int64_t dltotal, int64_t dlnow,
                              int64_t ultotal, int64_t ulnow) {
    (void)dltotal;
    (void)dlnow;
    (void)ultotal;
    (void)ulnow;
    bgm4_net_loader_t *nl = (bgm4_net_loader_t *)clientp;
    if (!nl) {
        return 1;
    }
    if (atomic_load(&nl->stop_req) || (nl->ctx && bgm4_daemon_is_shutting_down(nl->ctx))) {
        return 1;
    }
    return 0;
}

int net_loader_subsonic_browse(bgm4_net_loader_t *nl, const char *mode,
                               const char *query, const char *playlist_id,
                               bgm4_track_t *out, uint32_t max_count, uint32_t *out_count) {
    if (!nl || !nl->ctx || !mode || !out || !out_count) {
        return -EINVAL;
    }
    *out_count = 0;

    bgm4_queue_state_t *qs = bgm4_daemon_queue(nl->ctx);
    if (!qs) {
        return -EINVAL;
    }
    bgm4_config_t *cfg = (bgm4_config_t *)calloc(1, sizeof(*cfg));
    if (!cfg) {
        return -ENOMEM;
    }
    int rc = queue_state_get_config(qs, cfg, 1);
    if (rc != 0 || cfg->subsonic_url[0] == '\0') {
        secure_zero(cfg, sizeof(*cfg));
        free(cfg);
        return rc != 0 ? rc : -EINVAL;
    }

    const char *endpoint = NULL;
    char enc[BGM4_MAX_STR_LEN * 3U + 1U];
    char extra[BGM4_MAX_STR_LEN * 3U + 16U];
    extra[0] = '\0';

    if (strcmp(mode, "playlist") == 0 || strcmp(mode, "getPlaylist") == 0) {
        if (!playlist_id || playlist_id[0] == '\0') {
            secure_zero(cfg, sizeof(*cfg));
            free(cfg);
            return -EINVAL;
        }
        endpoint = "getPlaylist";
        rc = bgm4_url_encode(playlist_id, enc, sizeof(enc));
        if (rc == 0) snprintf(extra, sizeof(extra), "id=%s", enc);
    } else if (strcmp(mode, "album") == 0 || strcmp(mode, "getAlbum") == 0) {
        const char *id = (playlist_id && playlist_id[0] != '\0') ? playlist_id : query;
        if (!id || id[0] == '\0') {
            secure_zero(cfg, sizeof(*cfg));
            free(cfg);
            return -EINVAL;
        }
        endpoint = "getAlbum";
        rc = bgm4_url_encode(id, enc, sizeof(enc));
        if (rc == 0) snprintf(extra, sizeof(extra), "id=%s", enc);
    } else if (strcmp(mode, "search") == 0 || strcmp(mode, "search3") == 0) {
        endpoint = "search3";
        rc = bgm4_url_encode(query ? query : "", enc, sizeof(enc));
        if (rc == 0) snprintf(extra, sizeof(extra), "query=%s", enc);
    } else if (strcmp(mode, "random") == 0 || strcmp(mode, "getRandomSongs") == 0) {
        endpoint = "getRandomSongs";
        snprintf(extra, sizeof(extra), "size=25");
        rc = 0;
    } else {
        secure_zero(cfg, sizeof(*cfg));
        free(cfg);
        return -EINVAL;
    }

    if (rc != 0) {
        secure_zero(cfg, sizeof(*cfg));
        free(cfg);
        return rc;
    }

    char url[BGM4_MAX_URL_LEN];
    rc = bgm4_subsonic_build_url(cfg, endpoint, extra, url, sizeof(url));
    secure_zero(cfg, sizeof(*cfg));
    free(cfg);
    if (rc != 0) {
        return rc;
    }

    CURL *eh = curl_easy_init();
    if (!eh) {
        secure_zero(url, sizeof(url));
        return -ENOMEM;
    }

    browse_buf_t b;
    memset(&b, 0, sizeof(b));
    char errbuf[CURL_ERROR_SIZE];
    if (configure_common_curl_opts(eh, &nl->ca_blob, url, errbuf) != 0) {
        curl_easy_cleanup(eh);
        secure_zero(url, sizeof(url));
        return -EIO;
    }
    BGM4_SETOPT_GOTO(eh, CURLOPT_URL, url, errbuf, browse_opt_fail);
    BGM4_SETOPT_GOTO(eh, CURLOPT_TIMEOUT_MS, BGM4_BROWSE_TIMEOUT_MS, errbuf, browse_opt_fail);
    BGM4_SETOPT_GOTO(eh, CURLOPT_WRITEFUNCTION, browse_write_cb, errbuf, browse_opt_fail);
    BGM4_SETOPT_GOTO(eh, CURLOPT_WRITEDATA, &b, errbuf, browse_opt_fail);
    BGM4_SETOPT_GOTO(eh, CURLOPT_NOPROGRESS, 0L, errbuf, browse_opt_fail);
    BGM4_SETOPT_GOTO(eh, CURLOPT_XFERINFOFUNCTION, browse_xferinfo_cb, errbuf, browse_opt_fail);
    BGM4_SETOPT_GOTO(eh, CURLOPT_XFERINFODATA, nl, errbuf, browse_opt_fail);

    CURLcode cres = curl_easy_perform(eh);
    long http_code = 0;
    (void)curl_easy_getinfo(eh, CURLINFO_RESPONSE_CODE, &http_code);
    curl_easy_cleanup(eh);
    secure_zero(url, sizeof(url));

    if (b.overflow) {
        bgm4_tracked_free(b.data);
        return -EFBIG;
    }
    if (cres == CURLE_ABORTED_BY_CALLBACK) {
        bgm4_tracked_free(b.data);
        return -ECANCELED;
    }
    if (cres != CURLE_OK) {
        bgm4_tracked_free(b.data);
        return (cres == CURLE_OPERATION_TIMEDOUT) ? -ETIMEDOUT : -EIO;
    }
    if (http_code < 200 || http_code >= 300 || !b.data) {
        bgm4_tracked_free(b.data);
        return -EIO;
    }

    rc = bgm4_subsonic_parse_tracks_json(b.data, out, max_count, out_count);
    bgm4_tracked_free(b.data);
    return rc;

browse_opt_fail:
    curl_easy_cleanup(eh);
    secure_zero(url, sizeof(url));
    bgm4_tracked_free(b.data);
    return -EIO;
}

/* ---- Deterministic local-file fault-injection helper ---- */

int net_loader_test_stream_local_file(bgm4_net_loader_t *nl, const char *path, uint32_t epoch,
                                      int *out_errno) {
    if (out_errno) {
        *out_errno = 0;
    }
    if (!nl || !nl->ring || !path) {
        if (out_errno) *out_errno = EINVAL;
        return -EINVAL;
    }
    if (!bgm4_path_is_allowed(path)) {
        if (out_errno) *out_errno = EACCES;
        report_stream_error(nl, epoch, "local path denied");
        return -EACCES;
    }
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        int err = errno;
        if (out_errno) *out_errno = err;
        char msg[BGM4_MAX_STR_LEN];
        snprintf(msg, sizeof(msg), "local open failed: %s", strerror(err));
        report_stream_error(nl, epoch, msg);
        return -err;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int err = errno;
        close(fd);
        if (out_errno) *out_errno = err;
        report_stream_error(nl, epoch, "local stat failed");
        return -err;
    }
    if (!S_ISREG(st.st_mode)) {
        int err = S_ISDIR(st.st_mode) ? EISDIR : EINVAL;
        close(fd);
        if (out_errno) *out_errno = err;
        report_stream_error(nl, epoch, "local path not regular file");
        return -err;
    }

    uint8_t *buf = (uint8_t *)malloc(BGM4_LOADER_IO_CHUNK);
    if (!buf) {
        close(fd);
        if (out_errno) *out_errno = ENOMEM;
        report_stream_error(nl, epoch, "oom");
        return -ENOMEM;
    }

    uint32_t chunk = BGM4_LOADER_IO_CHUNK;
    if (chunk > nl->ring->cap / 2U && nl->ring->cap > 1U) {
        chunk = nl->ring->cap / 2U;
    }

    for (;;) {
        if (atomic_load(&nl->stop_req) || atomic_load(&nl->ring->aborted) ||
            atomic_load(&nl->ring->epoch) != epoch) {
            free(buf);
            close(fd);
            return -ECANCELED;
        }
        ssize_t n;
        do {
            n = read(fd, buf, chunk);
        } while (n < 0 && errno == EINTR);

        if (n == 0) {
            free(buf);
            close(fd);
            stream_ring_set_eof(nl->ring, epoch);
            return 0;
        }
        if (n < 0) {
            int err = errno;
            free(buf);
            close(fd);
            if (out_errno) *out_errno = err;
            char msg[BGM4_MAX_STR_LEN];
            snprintf(msg, sizeof(msg), "local read failed: %s", strerror(err));
            report_stream_error(nl, epoch, msg);
            return -err;
        }

        uint32_t off = 0;
        while (off < (uint32_t)n) {
            if (atomic_load(&nl->stop_req) || atomic_load(&nl->ring->aborted) ||
                atomic_load(&nl->ring->epoch) != epoch) {
                free(buf);
                close(fd);
                return -ECANCELED;
            }
            if (stream_ring_free_space(nl->ring, epoch) == 0) {
                if (atomic_load(&nl->stop_req) || atomic_load(&nl->ring->aborted) ||
                    atomic_load(&nl->ring->epoch) != epoch) {
                    free(buf);
                    close(fd);
                    return -ECANCELED;
                }
                struct timespec ts = { 0, 5000000L };
                nanosleep(&ts, NULL);
                continue;
            }
            uint32_t pushed = stream_ring_write(nl->ring, buf + off,
                                                (uint32_t)n - off, epoch);
            if (pushed == 0) {
                struct timespec ts = { 0, 5000000L };
                nanosleep(&ts, NULL);
                continue;
            }
            off += pushed;
        }
    }
}
