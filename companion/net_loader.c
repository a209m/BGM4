#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include "companion/companion_internal.h"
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
#define BGM4_LOADER_STACK_BYTES (128U * 1024U)
#define BGM4_CURL_POLL_MS       50
#define BGM4_LOCAL_WAIT_POLL_MS 10
#define BGM4_BROWSE_TIMEOUT_MS  5000L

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
    size_t paused_need_bytes;
    int stream_abort;
    int active_http_checked;
    long active_http_code;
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
           atomic_load(&nl->ring->aborted) ||
           atomic_load(&nl->ring->epoch) != nl->active_epoch;
}

static void on_icy_title_cb(void *user, const char *title) {
    bgm4_net_loader_t *nl = (bgm4_net_loader_t *)user;
    if (!nl || !nl->ctx || !title || stream_epoch_cancelled(nl)) {
        return;
    }
    bgm4_queue_state_t *qs = bgm4_daemon_queue(nl->ctx);
    if (qs) {
        queue_state_set_icy_title(qs, title);
    }
}

static void configure_common_curl_opts(CURL *eh, const struct curl_blob *ca_blob,
                                       char errbuf[CURL_ERROR_SIZE]) {
    curl_easy_setopt(eh, CURLOPT_CAINFO_BLOB, ca_blob);
    curl_easy_setopt(eh, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(eh, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(eh, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(eh, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(eh, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(eh, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(eh, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(eh, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
    curl_easy_setopt(eh, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(eh, CURLOPT_LOW_SPEED_TIME, 15L);
    curl_easy_setopt(eh, CURLOPT_USERAGENT, "BGM4/1.0");
    if (errbuf) {
        errbuf[0] = '\0';
        curl_easy_setopt(eh, CURLOPT_ERRORBUFFER, errbuf);
    }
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

    uint32_t free_sp = stream_ring_free_space(nl->ring);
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

    size_t off = 0;
    while (off < total) {
        size_t chunk = total - off;
        if (chunk > sizeof(nl->io_buf)) {
            chunk = sizeof(nl->io_buf);
        }
        size_t audio_n = 0;
        int rc = bgm4_icy_demux_feed(&nl->icy, (const uint8_t *)ptr + off, chunk,
                                     nl->io_buf, sizeof(nl->io_buf), &audio_n);
        if (rc != 0) {
            return 0;
        }
        if (audio_n > 0) {
            uint32_t pushed = stream_ring_write(nl->ring, nl->io_buf, (uint32_t)audio_n,
                                                nl->active_epoch);
            if (pushed < (uint32_t)audio_n) {
                return 0;
            }
        }
        off += chunk;
    }
    return total;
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
    nl->paused_need_bytes = 0;
    nl->stream_abort = 0;
    nl->active_http_checked = 0;
    nl->active_http_code = 0;
    nl->local_file_size = 0;
    nl->local_eof_reached = 0;
    nl->active_has_track = 0;
    atomic_store(&nl->ring->curl_paused_waiting, 0);
}

static void report_stream_error(bgm4_net_loader_t *nl, uint32_t epoch, const char *msg) {
    stream_ring_set_aborted(nl->ring, epoch);
    if (nl->ctx) {
        bgm4_daemon_on_track_error(nl->ctx, epoch, msg ? msg : "stream error");
    }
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
    nl->active_track = *track;
    nl->active_has_track = 1;
    nl->stream_abort = 0;
    nl->handle_paused = 0;
    nl->paused_need_bytes = 0;
    nl->active_http_checked = 0;
    nl->active_http_code = 0;

    configure_common_curl_opts(eh, &nl->ca_blob, nl->active_errbuf);
    curl_easy_setopt(eh, CURLOPT_URL, nl->active_url);
    curl_easy_setopt(eh, CURLOPT_WRITEFUNCTION, stream_write_cb);
    curl_easy_setopt(eh, CURLOPT_WRITEDATA, nl);
    curl_easy_setopt(eh, CURLOPT_HEADERFUNCTION, stream_header_cb);
    curl_easy_setopt(eh, CURLOPT_HEADERDATA, nl);
    curl_easy_setopt(eh, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(eh, CURLOPT_XFERINFOFUNCTION, stream_xferinfo_cb);
    curl_easy_setopt(eh, CURLOPT_XFERINFODATA, nl);

    nl->active_http200_aliases = curl_slist_append(NULL, "ICY");
    if (nl->active_http200_aliases) {
        curl_easy_setopt(eh, CURLOPT_HTTP200ALIASES, nl->active_http200_aliases);
    }
    nl->active_headers = curl_slist_append(NULL, "Icy-MetaData: 1");
    if (nl->active_headers) {
        curl_easy_setopt(eh, CURLOPT_HTTPHEADER, nl->active_headers);
    }

    if (seek_ms > 0 && track->source != BGM4_SOURCE_ICY &&
        track->codec == BGM4_CODEC_MP3 &&
        track->duration_ms > 0 && track->size_bytes > 0) {
        double ratio = (double)seek_ms / (double)track->duration_ms;
        if (ratio > 1.0) ratio = 1.0;
        uint64_t off = (uint64_t)((double)track->size_bytes * ratio);
        if (off < track->size_bytes) {
            char range[64];
            snprintf(range, sizeof(range), "%llu-", (unsigned long long)off);
            curl_easy_setopt(eh, CURLOPT_RANGE, range);
        }
    }

    CURLMcode mc = curl_multi_add_handle(nl->multi, eh);
    if (mc != CURLM_OK) {
        curl_easy_cleanup(eh);
        close_active_stream(nl);
        report_stream_error(nl, epoch, curl_multi_strerror(mc));
        return -EIO;
    }
    nl->active_easy = eh;
    return 0;
}

static void start_stream_cmd(bgm4_net_loader_t *nl, const bgm4_track_t *track,
                             uint32_t epoch, uint32_t seek_ms) {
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
    uint32_t free_sp = stream_ring_free_space(nl->ring);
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
        atomic_store(&nl->ring->curl_paused_waiting, 0);
        curl_easy_pause(nl->active_easy, CURLPAUSE_CONT);
        return;
    }
    uint32_t free_sp = stream_ring_free_space(nl->ring);
    uint32_t thresh = nl->ring->cap / 4U;
    if (thresh > (uint32_t)CURL_MAX_WRITE_SIZE) {
        thresh = (uint32_t)CURL_MAX_WRITE_SIZE;
    }
    if ((size_t)free_sp >= thresh && (size_t)free_sp >= nl->paused_need_bytes) {
        nl->handle_paused = 0;
        nl->paused_need_bytes = 0;
        atomic_store(&nl->ring->curl_paused_waiting, 0);
        CURLcode pc = curl_easy_pause(nl->active_easy, CURLPAUSE_CONT);
        if (pc != CURLE_OK) {
            bgm4_log(BGM4_LOG_WARN, "net_loader: curl_easy_pause resume failed (%d)", (int)pc);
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
        close_active_stream(nl);

        if (cancelled) {
            continue;
        }
        if (res == CURLE_OK && (http_code == 0 || (http_code >= 200 && http_code < 400))) {
            stream_ring_set_eof(nl->ring, epoch);
        } else if (http_code >= 400) {
            char err_msg[64];
            snprintf(err_msg, sizeof(err_msg), "HTTP %ld", http_code);
            report_stream_error(nl, epoch, err_msg);
        } else {
            report_stream_error(nl, epoch, curl_easy_strerror(res));
        }
    }
}

static void *net_loader_thread_main(void *arg) {
    bgm4_net_loader_t *nl = (bgm4_net_loader_t *)arg;

    while (!atomic_load(&nl->stop_req)) {
        process_commands(nl);
        if (atomic_load(&nl->stop_req)) {
            break;
        }

        int local_state = pump_local_stream(nl);

        maybe_resume_paused_curl(nl);
        if (nl->active_easy) {
            int running = 0;
            (void)curl_multi_perform(nl->multi, &running);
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
        }
        int numfds = 0;
        (void)curl_multi_poll(nl->multi, NULL, 0, poll_ms, &numfds);
    }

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
    if (total > BGM4_IPC_MAX_BODY_BYTES || b->len > BGM4_IPC_MAX_BODY_BYTES - total) {
        b->overflow = 1;
        return 0;
    }
    size_t need = b->len + total + 1U;
    if (need > b->cap) {
        size_t new_cap = b->cap ? b->cap : 4096U;
        while (new_cap < need) {
            new_cap *= 2U;
        }
        if (new_cap > BGM4_IPC_MAX_BODY_BYTES + 1U) {
            new_cap = BGM4_IPC_MAX_BODY_BYTES + 1U;
        }
        char *grown = (char *)realloc(b->data, new_cap);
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
    configure_common_curl_opts(eh, &nl->ca_blob, errbuf);
    curl_easy_setopt(eh, CURLOPT_URL, url);
    curl_easy_setopt(eh, CURLOPT_TIMEOUT_MS, BGM4_BROWSE_TIMEOUT_MS);
    curl_easy_setopt(eh, CURLOPT_WRITEFUNCTION, browse_write_cb);
    curl_easy_setopt(eh, CURLOPT_WRITEDATA, &b);
    curl_easy_setopt(eh, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(eh, CURLOPT_XFERINFOFUNCTION, browse_xferinfo_cb);
    curl_easy_setopt(eh, CURLOPT_XFERINFODATA, nl);

    CURLcode cres = curl_easy_perform(eh);
    long http_code = 0;
    (void)curl_easy_getinfo(eh, CURLINFO_RESPONSE_CODE, &http_code);
    curl_easy_cleanup(eh);
    secure_zero(url, sizeof(url));

    if (b.overflow) {
        free(b.data);
        return -EFBIG;
    }
    if (cres == CURLE_ABORTED_BY_CALLBACK) {
        free(b.data);
        return -ECANCELED;
    }
    if (cres != CURLE_OK) {
        free(b.data);
        return (cres == CURLE_OPERATION_TIMEDOUT) ? -ETIMEDOUT : -EIO;
    }
    if (http_code < 200 || http_code >= 300 || !b.data) {
        free(b.data);
        return -EIO;
    }

    rc = bgm4_subsonic_parse_tracks_json(b.data, out, max_count, out_count);
    free(b.data);
    return rc;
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
            if (stream_ring_free_space(nl->ring) == 0) {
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
