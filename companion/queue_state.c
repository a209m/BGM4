#define _POSIX_C_SOURCE 200809L

#include "companion/companion_internal.h"
#include "common/atomic_file.h"
#include "common/paths.h"
#include "common/subsonic_auth.h"
#include "cJSON.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define BGM4_STATE_FLUSH_DEBOUNCE_MS 1000ULL
#define BGM4_POS_FLUSH_DEBOUNCE_MS   12000ULL
#define BGM4_STATE_MAX_FILE_BYTES    BGM4_IPC_MAX_BODY_BYTES
#define BGM4_CONFIG_MAX_FILE_BYTES   (512U * 1024U)
#define BGM4_SCAN_MAX_DEPTH          3

struct bgm4_queue_state {
    int used_flex;
    pthread_mutex_t mu;
    pthread_mutex_t flush_mu;
    pthread_mutex_t export_mu;
    uint64_t last_flushed_rev;
    bgm4_playback_state_t state;
    bgm4_track_t tracks[BGM4_QUEUE_MAX_TRACKS];
    uint32_t count;
    uint32_t order[BGM4_QUEUE_MAX_TRACKS];
    uint32_t order_pos;
    uint32_t rng_state;
    bgm4_config_t config;
    int dirty_state;
    uint64_t dirty_since_ms;
    int dirty_pos;
    uint64_t dirty_pos_since_ms;
};

static void *qs_calloc(size_t count, size_t size, int *out_used_flex) {
    if (bgm4_flex_heap_is_ready()) {
        void *p = bgm4_heap_calloc(count, size);
        if (out_used_flex) {
            *out_used_flex = (p != NULL) ? 1 : 0;
        }
        return p;
    }
    void *p = calloc(count, size);
    if (out_used_flex) {
        *out_used_flex = 0;
    }
    return p;
}

static void qs_free(void *ptr, int used_flex) {
    if (!ptr) {
        return;
    }
    if (used_flex) {
        bgm4_heap_free(ptr);
    } else {
        free(ptr);
    }
}

static void generate_boot_id(char out[BGM4_TOKEN_HEX_LEN + 1], const void *salt_ptr) {
    uint8_t bytes[BGM4_TOKEN_HEX_LEN / 2];
    memset(bytes, 0, sizeof(bytes));
    size_t got = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        while (got < sizeof(bytes)) {
            ssize_t n = read(fd, bytes + got, sizeof(bytes) - got);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) {
                    continue;
                }
                break;
            }
            got += (size_t)n;
        }
        close(fd);
    }
    if (got < sizeof(bytes)) {
        struct timespec rt;
        struct timespec mt;
        memset(&rt, 0, sizeof(rt));
        memset(&mt, 0, sizeof(mt));
        (void)clock_gettime(CLOCK_REALTIME, &rt);
        (void)clock_gettime(CLOCK_MONOTONIC, &mt);
        uint64_t s0 = ((uint64_t)rt.tv_sec * 1000000000ULL + (uint64_t)rt.tv_nsec) ^
                      ((uint64_t)getpid() << 32) ^ (uint64_t)(uintptr_t)salt_ptr;
        uint64_t s1 = ((uint64_t)mt.tv_sec * 1000000000ULL + (uint64_t)mt.tv_nsec) ^
                      0x9E3779B97F4A7C15ULL;
        for (size_t i = got; i < sizeof(bytes); i++) {
            uint64_t x = s0;
            s0 = s1;
            x ^= x << 23;
            x ^= x >> 17;
            x ^= s1 ^ (s1 >> 26);
            s1 = x;
            bytes[i] = (uint8_t)((s0 + s1) >> ((i & 7U) * 8U));
        }
    }
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(bytes); i++) {
        out[i * 2] = hex[(bytes[i] >> 4) & 0x0FU];
        out[i * 2 + 1] = hex[bytes[i] & 0x0FU];
    }
    out[BGM4_TOKEN_HEX_LEN] = '\0';
}

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void copy_str(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t len = strnlen(src, dst_sz - 1);
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static uint32_t xorshift32(uint32_t *state) {
    uint32_t x = *state;
    if (x == 0) {
        x = 0x9E3779B9U;
    }
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static void mark_dirty_locked(bgm4_queue_state_t *qs) {
    qs->state.state_rev++;
    if (!qs->dirty_state) {
        qs->dirty_state = 1;
        qs->dirty_since_ms = monotonic_ms();
    }
}

static void mark_pos_dirty_locked(bgm4_queue_state_t *qs) {
    qs->state.state_rev++;
    if (!qs->dirty_pos) {
        qs->dirty_pos = 1;
        qs->dirty_pos_since_ms = monotonic_ms();
    }
}

static void sync_now_playing_locked(bgm4_queue_state_t *qs) {
    if (qs->count == 0 || qs->state.current_index < 0 ||
        (uint32_t)qs->state.current_index >= qs->count) {
        qs->state.current_index = -1;
        qs->state.has_now_playing = 0;
        memset(&qs->state.now_playing, 0, sizeof(qs->state.now_playing));
        qs->state.duration_ms = 0;
        qs->state.is_live = 0;
        return;
    }
    qs->state.has_now_playing = 1;
    qs->state.now_playing = qs->tracks[qs->state.current_index];
    qs->state.duration_ms = qs->tracks[qs->state.current_index].duration_ms;
    qs->state.is_live = (qs->state.has_now_playing &&
                         qs->state.now_playing.source == BGM4_SOURCE_ICY) ? 1 : 0;
}

static void sync_order_pos_locked(bgm4_queue_state_t *qs) {
    if (qs->count == 0 || qs->state.current_index < 0) {
        qs->order_pos = 0;
        return;
    }
    uint32_t target = (uint32_t)qs->state.current_index;
    for (uint32_t i = 0; i < qs->count; i++) {
        if (qs->order[i] == target) {
            qs->order_pos = i;
            return;
        }
    }
    qs->order_pos = 0;
}

static void shuffle_range_locked(bgm4_queue_state_t *qs, uint32_t start, uint32_t end) {
    if (end <= start + 1) {
        return;
    }
    for (uint32_t i = start; i + 1 < end; i++) {
        uint32_t span = end - i;
        uint32_t j = i + (xorshift32(&qs->rng_state) % span);
        uint32_t tmp = qs->order[i];
        qs->order[i] = qs->order[j];
        qs->order[j] = tmp;
    }
}

static void rebuild_order_locked(bgm4_queue_state_t *qs) {
    for (uint32_t i = 0; i < qs->count; i++) {
        qs->order[i] = i;
    }
    if (qs->count == 0) {
        qs->order_pos = 0;
        return;
    }
    if (qs->state.shuffle) {
        if (qs->state.current_index >= 0 && (uint32_t)qs->state.current_index < qs->count) {
            uint32_t cur = (uint32_t)qs->state.current_index;
            uint32_t tmp = qs->order[0];
            qs->order[0] = qs->order[cur];
            qs->order[cur] = tmp;
            shuffle_range_locked(qs, 1, qs->count);
            qs->order_pos = 0;
        } else {
            shuffle_range_locked(qs, 0, qs->count);
            qs->order_pos = 0;
        }
    } else {
        sync_order_pos_locked(qs);
    }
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

static void sanitize_url_for_state(const bgm4_track_t *t, char *out, size_t out_sz) {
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
            prefix_len = out_sz - 1;
        }
        if (out != url && prefix_len > 0) {
            memcpy(out, url, prefix_len);
        }
        size_t rest_len = (size_t)(end - (at + 1));
        size_t avail = (out_sz - 1) - prefix_len;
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
        len = out_sz - 1;
    }
    if (out != url && len > 0) {
        memcpy(out, url, len);
    }
    out[len] = '\0';
}

static int is_temp_or_part_name(const char *name) {
    if (!name || name[0] == '\0') {
        return 1;
    }
    if (strncmp(name, ".tmp", 4) == 0 || strstr(name, ".tmp.") != NULL) {
        return 1;
    }
    size_t len = strlen(name);
    if (len >= 5 && strcasecmp(name + len - 5, ".part") == 0) {
        return 1;
    }
    if (len >= 4 && strcasecmp(name + len - 4, ".tmp") == 0) {
        return 1;
    }
    return 0;
}

static int match_audio_ext(const char *name, bgm4_audio_codec_t *out_codec) {
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name) {
        return 0;
    }
    if (strcasecmp(dot, ".mp3") == 0) {
        if (out_codec) *out_codec = BGM4_CODEC_MP3;
        return 1;
    }
    if (strcasecmp(dot, ".flac") == 0) {
        if (out_codec) *out_codec = BGM4_CODEC_FLAC;
        return 1;
    }
    if (strcasecmp(dot, ".wav") == 0) {
        if (out_codec) *out_codec = BGM4_CODEC_WAV;
        return 1;
    }
    if (strcasecmp(dot, ".ogg") == 0) {
        if (out_codec) *out_codec = BGM4_CODEC_VORBIS;
        return 1;
    }
    if (strcasecmp(dot, ".m4a") == 0) {
        if (out_codec) *out_codec = BGM4_CODEC_UNKNOWN;
        return 1;
    }
    return 0;
}

static void extract_stem(const char *path, char *out, size_t out_sz) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    const char *dot = strrchr(base, '.');
    size_t len = (dot && dot > base) ? (size_t)(dot - base) : strlen(base);
    if (len >= out_sz) {
        len = out_sz - 1;
    }
    memcpy(out, base, len);
    out[len] = '\0';
}

static void init_local_track(bgm4_track_t *t, const char *full_path, const char *name,
                             bgm4_audio_codec_t codec, uint64_t size_bytes) {
    memset(t, 0, sizeof(*t));
    char stem[BGM4_MAX_STR_LEN];
    extract_stem(name, stem, sizeof(stem));
    if (bgm4_sanitize_id(stem, t->id, sizeof(t->id)) != 0) {
        snprintf(t->id, sizeof(t->id), "local_%lu", (unsigned long)size_bytes);
    }
    t->source = BGM4_SOURCE_LOCAL;
    t->codec = codec;
    copy_str(t->title, sizeof(t->title), stem[0] ? stem : name);
    copy_str(t->local_path, sizeof(t->local_path), full_path);
    t->size_bytes = size_bytes;
    t->cached = 1;
}

static int track_list_has_path(const bgm4_track_t *list, uint32_t count, const char *path) {
    for (uint32_t i = 0; i < count; i++) {
        if (strcmp(list[i].local_path, path) == 0) {
            return 1;
        }
    }
    return 0;
}

static void scan_dir_recursive(const char *dir_path, int depth, bgm4_track_t *out,
                               uint32_t max_count, uint32_t *io_count) {
    if (!dir_path || depth > BGM4_SCAN_MAX_DEPTH || *io_count >= max_count) {
        return;
    }
    if (!bgm4_path_is_allowed(dir_path)) {
        return;
    }
    DIR *dir = opendir(dir_path);
    if (!dir) {
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && *io_count < max_count) {
        const char *name = ent->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            continue;
        }
        if (is_temp_or_part_name(name)) {
            continue;
        }
        char full[BGM4_MAX_PATH_LEN];
        int n = snprintf(full, sizeof(full), "%s/%s", dir_path, name);
        if (n < 0 || (size_t)n >= sizeof(full)) {
            continue;
        }
        if (!bgm4_path_is_allowed(full)) {
            continue;
        }
        struct stat st;
        if (lstat(full, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            if (depth < BGM4_SCAN_MAX_DEPTH) {
                scan_dir_recursive(full, depth + 1, out, max_count, io_count);
            }
            continue;
        }
        if (!S_ISREG(st.st_mode)) {
            continue;
        }
        bgm4_audio_codec_t codec = BGM4_CODEC_UNKNOWN;
        if (!match_audio_ext(name, &codec)) {
            continue;
        }
        if (out && track_list_has_path(out, *io_count, full)) {
            continue;
        }
        if (out) {
            init_local_track(&out[*io_count], full, name, codec,
                             st.st_size > 0 ? (uint64_t)st.st_size : 0ULL);
        }
        (*io_count)++;
    }
    closedir(dir);
}

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    int overflow;
} json_sb_t;

static void sb_raw(json_sb_t *sb, const char *s, size_t n) {
    if (sb->overflow) {
        return;
    }
    if (n > SIZE_MAX - sb->len) {
        sb->overflow = 1;
        return;
    }
    if (sb->buf) {
        if (sb->len + n > sb->cap) {
            sb->overflow = 1;
            return;
        }
        memcpy(sb->buf + sb->len, s, n);
    }
    sb->len += n;
}

static void sb_cstr(json_sb_t *sb, const char *s) {
    sb_raw(sb, s, strlen(s));
}

static void sb_str(json_sb_t *sb, const char *s) {
    static const char k_hex[] = "0123456789abcdef";
    sb_raw(sb, "\"", 1U);
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
            unsigned char c = *p;
            switch (c) {
                case '"':  sb_raw(sb, "\\\"", 2U); break;
                case '\\': sb_raw(sb, "\\\\", 2U); break;
                case '\b': sb_raw(sb, "\\b", 2U); break;
                case '\f': sb_raw(sb, "\\f", 2U); break;
                case '\n': sb_raw(sb, "\\n", 2U); break;
                case '\r': sb_raw(sb, "\\r", 2U); break;
                case '\t': sb_raw(sb, "\\t", 2U); break;
                default:
                    if (c < 0x20U) {
                        char esc[6] = { '\\', 'u', '0', '0', k_hex[c >> 4], k_hex[c & 0xFU] };
                        sb_raw(sb, esc, sizeof(esc));
                    } else {
                        sb_raw(sb, (const char *)p, 1U);
                    }
                    break;
            }
        }
    }
    sb_raw(sb, "\"", 1U);
}

static void sb_u64(json_sb_t *sb, uint64_t v) {
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%llu", (unsigned long long)v);
    if (n > 0) {
        sb_raw(sb, tmp, (size_t)n);
    }
}

static void sb_i64(json_sb_t *sb, int64_t v) {
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%lld", (long long)v);
    if (n > 0) {
        sb_raw(sb, tmp, (size_t)n);
    }
}

static void sb_track(json_sb_t *sb, const bgm4_track_t *t) {
    char safe_url[BGM4_MAX_URL_LEN];
    sanitize_url_for_state(t, safe_url, sizeof(safe_url));

    sb_cstr(sb, "{\"" BGM4_JSON_TRACK_ID "\":");
    sb_str(sb, t->id);
    sb_cstr(sb, ",\"" BGM4_JSON_SOURCE "\":");
    sb_i64(sb, (int64_t)t->source);
    sb_cstr(sb, ",\"" BGM4_JSON_CODEC "\":");
    sb_i64(sb, (int64_t)t->codec);
    sb_cstr(sb, ",\"" BGM4_JSON_TITLE "\":");
    sb_str(sb, t->title);
    sb_cstr(sb, ",\"" BGM4_JSON_ARTIST "\":");
    sb_str(sb, t->artist);
    sb_cstr(sb, ",\"" BGM4_JSON_ALBUM "\":");
    sb_str(sb, t->album);
    sb_cstr(sb, ",\"" BGM4_JSON_URL "\":");
    sb_str(sb, safe_url);
    sb_cstr(sb, ",\"" BGM4_JSON_LOCAL_PATH "\":");
    sb_str(sb, t->local_path);
    sb_cstr(sb, ",\"" BGM4_JSON_ART_PATH "\":");
    sb_str(sb, t->art_path);
    sb_cstr(sb, ",\"" BGM4_JSON_DURATION_MS "\":");
    sb_u64(sb, (uint64_t)t->duration_ms);
    sb_cstr(sb, ",\"" BGM4_JSON_SIZE_BYTES "\":");
    sb_u64(sb, t->size_bytes);
    sb_cstr(sb, ",\"" BGM4_JSON_CACHED "\":");
    sb_cstr(sb, t->cached ? "true}" : "false}");
}

static void sb_state_json(json_sb_t *sb, const bgm4_playback_state_t *st,
                          const bgm4_track_t *tracks, uint32_t count) {
    sb_cstr(sb, "{\"" BGM4_JSON_SCHEMA_VERSION "\":");
    sb_u64(sb, BGM4_SCHEMA_VERSION);
    sb_cstr(sb, ",\"" BGM4_JSON_STATE_REV "\":");
    sb_u64(sb, st->state_rev);
    sb_cstr(sb, ",\"" BGM4_JSON_QUEUE_REV "\":");
    sb_u64(sb, st->queue_rev);
    sb_cstr(sb, ",\"" BGM4_JSON_STATUS "\":");
    sb_i64(sb, (int64_t)st->status);
    sb_cstr(sb, ",\"" BGM4_JSON_VOLUME "\":");
    sb_i64(sb, (int64_t)st->volume);
    sb_cstr(sb, ",\"" BGM4_JSON_SHUFFLE "\":");
    sb_cstr(sb, st->shuffle ? "true" : "false");
    sb_cstr(sb, ",\"" BGM4_JSON_REPEAT "\":");
    sb_i64(sb, (int64_t)st->repeat);
    sb_cstr(sb, ",\"" BGM4_JSON_CURRENT_INDEX "\":");
    sb_i64(sb, (int64_t)st->current_index);
    sb_cstr(sb, ",\"" BGM4_JSON_POSITION_MS "\":");
    sb_u64(sb, (uint64_t)st->position_ms);
    sb_cstr(sb, ",\"" BGM4_JSON_DURATION_MS "\":");
    sb_u64(sb, (uint64_t)st->duration_ms);
    sb_cstr(sb, ",\"" BGM4_JSON_ICY_TITLE "\":");
    sb_str(sb, st->icy_title);
    sb_cstr(sb, ",\"" BGM4_JSON_TRACKS "\":[");
    for (uint32_t i = 0; i < count; i++) {
        if (i > 0U) {
            sb_raw(sb, ",", 1U);
        }
        sb_track(sb, &tracks[i]);
    }
    sb_cstr(sb, "]}");
}

static void sb_tracks_json(json_sb_t *sb, const bgm4_track_t *tracks, uint32_t count,
                           const char *server_boot_id, int include_rev, uint64_t queue_rev) {
    sb_cstr(sb, "{\"" BGM4_JSON_SCHEMA_VERSION "\":");
    sb_u64(sb, BGM4_SCHEMA_VERSION);
    sb_cstr(sb, ",\"" BGM4_JSON_OK "\":true");
    if (server_boot_id) {
        sb_cstr(sb, ",\"" BGM4_JSON_SERVER_BOOT_ID "\":");
        sb_str(sb, server_boot_id);
    }
    if (include_rev) {
        sb_cstr(sb, ",\"" BGM4_JSON_QUEUE_REV "\":");
        sb_u64(sb, queue_rev);
    }
    sb_cstr(sb, ",\"" BGM4_JSON_TRACKS "\":[");
    for (uint32_t i = 0; i < count; i++) {
        if (i > 0U) {
            sb_raw(sb, ",", 1U);
        }
        sb_track(sb, &tracks[i]);
    }
    sb_cstr(sb, "]}");
}

static void json_copy_str(const cJSON *obj, const char *key, char *dst, size_t dst_sz) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(it) && it->valuestring) {
        copy_str(dst, dst_sz, it->valuestring);
    }
}

static int json_get_int(const cJSON *obj, const char *key, int def) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsNumber(it)) {
        double d = it->valuedouble;
        if (!isfinite(d) || d < (double)INT_MIN || d > (double)INT_MAX) {
            return def;
        }
        return (int)d;
    }
    if (cJSON_IsBool(it)) {
        return cJSON_IsTrue(it) ? 1 : 0;
    }
    return def;
}

static uint64_t json_get_u64(const cJSON *obj, const char *key, uint64_t def) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsNumber(it)) {
        double d = it->valuedouble;
        if (!isfinite(d) || d < 0.0 || d >= (double)UINT64_MAX) {
            return def;
        }
        return (uint64_t)d;
    }
    return def;
}

static void parse_track_obj(const cJSON *obj, bgm4_track_t *t) {
    memset(t, 0, sizeof(*t));
    json_copy_str(obj, BGM4_JSON_TRACK_ID, t->id, sizeof(t->id));
    int src = json_get_int(obj, BGM4_JSON_SOURCE, BGM4_SOURCE_LOCAL);
    if (src < BGM4_SOURCE_LOCAL || src > BGM4_SOURCE_ICY) {
        src = BGM4_SOURCE_LOCAL;
    }
    t->source = (bgm4_source_type_t)src;

    int codec = json_get_int(obj, BGM4_JSON_CODEC, BGM4_CODEC_UNKNOWN);
    if (codec < BGM4_CODEC_UNKNOWN || codec > BGM4_CODEC_VORBIS) {
        codec = BGM4_CODEC_UNKNOWN;
    }
    t->codec = (bgm4_audio_codec_t)codec;

    json_copy_str(obj, BGM4_JSON_TITLE, t->title, sizeof(t->title));
    json_copy_str(obj, BGM4_JSON_ARTIST, t->artist, sizeof(t->artist));
    json_copy_str(obj, BGM4_JSON_ALBUM, t->album, sizeof(t->album));
    json_copy_str(obj, BGM4_JSON_URL, t->url, sizeof(t->url));
    sanitize_url_for_state(t, t->url, sizeof(t->url));

    json_copy_str(obj, BGM4_JSON_LOCAL_PATH, t->local_path, sizeof(t->local_path));
    json_copy_str(obj, BGM4_JSON_ART_PATH, t->art_path, sizeof(t->art_path));
    uint64_t dur = json_get_u64(obj, BGM4_JSON_DURATION_MS, 0);
    t->duration_ms = (dur > (uint64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)dur;
    t->size_bytes = json_get_u64(obj, BGM4_JSON_SIZE_BYTES, 0);
    t->cached = json_get_int(obj, BGM4_JSON_CACHED, 0) ? 1 : 0;

    if (t->local_path[0] != '\0' && !bgm4_path_is_allowed(t->local_path)) {
        t->local_path[0] = '\0';
        t->cached = 0;
    }
    if (t->art_path[0] != '\0' && !bgm4_path_is_allowed(t->art_path)) {
        t->art_path[0] = '\0';
    }
}

static void wipe_json_password(cJSON *root) {
    cJSON *pass = cJSON_GetObjectItemCaseSensitive(root, BGM4_JSON_SUBSONIC_PASS);
    if (cJSON_IsString(pass) && pass->valuestring) {
        bgm4_secure_zero(pass->valuestring, strlen(pass->valuestring));
    }
}

static int write_config_snapshot(const bgm4_config_t *cfg) {
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return -ENOMEM;
    }
    cJSON_AddNumberToObject(root, BGM4_JSON_SCHEMA_VERSION, BGM4_SCHEMA_VERSION);
    cJSON_AddStringToObject(root, BGM4_JSON_SUBSONIC_URL, cfg->subsonic_url);
    cJSON_AddStringToObject(root, BGM4_JSON_SUBSONIC_USER, cfg->subsonic_user);
    cJSON_AddStringToObject(root, BGM4_JSON_SUBSONIC_PASS, cfg->subsonic_pass);

    cJSON *stations = cJSON_CreateArray();
    cJSON *bookmarks = cJSON_CreateArray();
    cJSON *pinned = cJSON_CreateArray();
    if (!stations || !bookmarks || !pinned) {
        cJSON_Delete(stations);
        cJSON_Delete(bookmarks);
        cJSON_Delete(pinned);
        wipe_json_password(root);
        cJSON_Delete(root);
        return -ENOMEM;
    }
    cJSON_AddItemToObject(root, BGM4_JSON_RADIO_STATIONS, stations);
    cJSON_AddItemToObject(root, BGM4_JSON_BOOKMARKS, bookmarks);
    cJSON_AddItemToObject(root, BGM4_JSON_PINNED_PLAYLISTS, pinned);

    for (uint32_t i = 0; i < cfg->station_count && i < BGM4_MAX_RADIO_STATIONS; i++) {
        cJSON *o = cJSON_CreateObject();
        if (!o) break;
        cJSON_AddStringToObject(o, BGM4_JSON_NAME, cfg->stations[i].name);
        cJSON_AddStringToObject(o, BGM4_JSON_URL, cfg->stations[i].url);
        cJSON_AddItemToArray(stations, o);
    }
    for (uint32_t i = 0; i < cfg->bookmark_count && i < BGM4_MAX_BOOKMARKS; i++) {
        cJSON *o = cJSON_CreateObject();
        if (!o) break;
        cJSON_AddStringToObject(o, BGM4_JSON_TRACK_ID, cfg->bookmarks[i].track_id);
        cJSON_AddStringToObject(o, BGM4_JSON_TITLE, cfg->bookmarks[i].title);
        cJSON_AddNumberToObject(o, BGM4_JSON_POSITION_MS, (double)cfg->bookmarks[i].position_ms);
        cJSON_AddItemToArray(bookmarks, o);
    }
    for (uint32_t i = 0; i < cfg->pinned_count && i < BGM4_MAX_PINNED_PLAYLISTS; i++) {
        cJSON *o = cJSON_CreateObject();
        if (!o) break;
        cJSON_AddStringToObject(o, BGM4_JSON_PLAYLIST_ID, cfg->pinned[i].id);
        cJSON_AddStringToObject(o, BGM4_JSON_NAME, cfg->pinned[i].name);
        cJSON_AddItemToArray(pinned, o);
    }

    char *text = cJSON_PrintUnformatted(root);
    wipe_json_password(root);
    cJSON_Delete(root);
    if (!text) {
        return -ENOMEM;
    }
    size_t text_len = strlen(text);
    int rc = bgm4_atomic_write_file(BGM4_CONFIG_PATH, text, text_len, 0600);
    bgm4_secure_zero(text, text_len);
    cJSON_free(text);
    return rc;
}

static void load_config_file(bgm4_queue_state_t *qs) {
    char *buf = NULL;
    size_t len = 0;
    int rc = bgm4_read_file_bounded(BGM4_CONFIG_PATH, BGM4_CONFIG_MAX_FILE_BYTES, &buf, &len);
    if (rc != 0) {
        if (rc != -ENOENT) {
            bgm4_log(BGM4_LOG_WARN, "config load failed: %d", rc);
        }
        return;
    }
    cJSON *root = cJSON_ParseWithLength(buf, len);
    bgm4_secure_zero(buf, len);
    free(buf);
    if (!cJSON_IsObject(root)) {
        wipe_json_password(root);
        cJSON_Delete(root);
        bgm4_log(BGM4_LOG_WARN, "config.json invalid JSON, using defaults");
        return;
    }
    int ver = json_get_int(root, BGM4_JSON_SCHEMA_VERSION, 0);
    if (ver != BGM4_SCHEMA_VERSION) {
        wipe_json_password(root);
        cJSON_Delete(root);
        bgm4_log(BGM4_LOG_WARN, "config.json schema_version=%d unsupported", ver);
        return;
    }

    bgm4_config_t *cfg = (bgm4_config_t *)calloc(1, sizeof(*cfg));
    if (!cfg) {
        wipe_json_password(root);
        cJSON_Delete(root);
        return;
    }
    json_copy_str(root, BGM4_JSON_SUBSONIC_URL, cfg->subsonic_url, sizeof(cfg->subsonic_url));
    json_copy_str(root, BGM4_JSON_SUBSONIC_USER, cfg->subsonic_user, sizeof(cfg->subsonic_user));
    json_copy_str(root, BGM4_JSON_SUBSONIC_PASS, cfg->subsonic_pass, sizeof(cfg->subsonic_pass));
    cfg->has_password = cfg->subsonic_pass[0] != '\0' ? 1 : 0;

    const cJSON *stations = cJSON_GetObjectItemCaseSensitive(root, BGM4_JSON_RADIO_STATIONS);
    if (cJSON_IsArray(stations)) {
        const cJSON *it = NULL;
        cJSON_ArrayForEach(it, stations) {
            if (!cJSON_IsObject(it) || cfg->station_count >= BGM4_MAX_RADIO_STATIONS) break;
            bgm4_radio_station_t *s = &cfg->stations[cfg->station_count++];
            json_copy_str(it, BGM4_JSON_NAME, s->name, sizeof(s->name));
            json_copy_str(it, BGM4_JSON_URL, s->url, sizeof(s->url));
        }
    }
    const cJSON *bookmarks = cJSON_GetObjectItemCaseSensitive(root, BGM4_JSON_BOOKMARKS);
    if (cJSON_IsArray(bookmarks)) {
        const cJSON *it = NULL;
        cJSON_ArrayForEach(it, bookmarks) {
            if (!cJSON_IsObject(it) || cfg->bookmark_count >= BGM4_MAX_BOOKMARKS) break;
            bgm4_bookmark_t *b = &cfg->bookmarks[cfg->bookmark_count++];
            json_copy_str(it, BGM4_JSON_TRACK_ID, b->track_id, sizeof(b->track_id));
            json_copy_str(it, BGM4_JSON_TITLE, b->title, sizeof(b->title));
            uint64_t bpos = json_get_u64(it, BGM4_JSON_POSITION_MS, 0);
            b->position_ms = (bpos > (uint64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)bpos;
        }
    }
    const cJSON *pinned = cJSON_GetObjectItemCaseSensitive(root, BGM4_JSON_PINNED_PLAYLISTS);
    if (cJSON_IsArray(pinned)) {
        const cJSON *it = NULL;
        cJSON_ArrayForEach(it, pinned) {
            if (!cJSON_IsObject(it) || cfg->pinned_count >= BGM4_MAX_PINNED_PLAYLISTS) break;
            bgm4_pinned_playlist_t *p = &cfg->pinned[cfg->pinned_count++];
            json_copy_str(it, BGM4_JSON_PLAYLIST_ID, p->id, sizeof(p->id));
            json_copy_str(it, BGM4_JSON_NAME, p->name, sizeof(p->name));
        }
    }
    wipe_json_password(root);
    cJSON_Delete(root);

    pthread_mutex_lock(&qs->mu);
    qs->config = *cfg;
    qs->state.state_rev++;
    pthread_mutex_unlock(&qs->mu);
    bgm4_secure_zero(cfg, sizeof(*cfg));
    free(cfg);
}

#ifndef O_NOFOLLOW
#ifdef __ORBIS__
#define O_NOFOLLOW 0x0100
#else
#define O_NOFOLLOW 0
#endif
#endif

static int read_file_bounded_tracked(const char *path, size_t max_bytes,
                                     char **out_buf, size_t *out_len) {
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
    char *buf = (char *)bgm4_tracked_alloc(sz + 1U);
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
            bgm4_tracked_free(buf);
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

static void load_state_file(bgm4_queue_state_t *qs) {
    char *buf = NULL;
    size_t len = 0;
    int rc = read_file_bounded_tracked(BGM4_STATE_PATH, BGM4_STATE_MAX_FILE_BYTES, &buf, &len);
    if (rc != 0) {
        if (rc != -ENOENT) {
            bgm4_log(BGM4_LOG_WARN, "state load failed: %d", rc);
        }
        return;
    }
    cJSON *root = cJSON_ParseWithLength(buf, len);
    bgm4_tracked_free(buf);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        bgm4_log(BGM4_LOG_WARN, "state.json invalid JSON, starting clean");
        return;
    }
    int ver = json_get_int(root, BGM4_JSON_SCHEMA_VERSION, 0);
    if (ver != BGM4_SCHEMA_VERSION) {
        cJSON_Delete(root);
        bgm4_log(BGM4_LOG_WARN, "state.json schema_version=%d unsupported", ver);
        return;
    }

    const cJSON *tracks = cJSON_GetObjectItemCaseSensitive(root, BGM4_JSON_TRACKS);
    bgm4_track_t *loaded = NULL;
    int loaded_flex = 0;
    uint32_t loaded_count = 0;
    if (cJSON_IsArray(tracks)) {
        int total = cJSON_GetArraySize(tracks);
        if (total > 0) {
            uint32_t cap = (uint32_t)total;
            if (cap > BGM4_QUEUE_MAX_TRACKS) cap = BGM4_QUEUE_MAX_TRACKS;
            loaded = (bgm4_track_t *)qs_calloc(cap, sizeof(*loaded), &loaded_flex);
            if (loaded) {
                const cJSON *it = NULL;
                cJSON_ArrayForEach(it, tracks) {
                    if (!cJSON_IsObject(it) || loaded_count >= cap) break;
                    parse_track_obj(it, &loaded[loaded_count++]);
                }
            }
        }
    }

    pthread_mutex_lock(&qs->mu);
    uint64_t disk_srev = json_get_u64(root, BGM4_JSON_STATE_REV, 1);
    uint64_t disk_qrev = json_get_u64(root, BGM4_JSON_QUEUE_REV, 1);
    if (disk_srev > qs->state.state_rev) qs->state.state_rev = disk_srev;
    if (disk_qrev > qs->state.queue_rev) qs->state.queue_rev = disk_qrev;

    int vol = json_get_int(root, BGM4_JSON_VOLUME, 80);
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;
    qs->state.volume = vol;
    qs->state.shuffle = json_get_int(root, BGM4_JSON_SHUFFLE, 0) ? 1 : 0;

    int rep = json_get_int(root, BGM4_JSON_REPEAT, BGM4_REPEAT_OFF);
    if (rep < BGM4_REPEAT_OFF || rep > BGM4_REPEAT_ALL) rep = BGM4_REPEAT_OFF;
    qs->state.repeat = (bgm4_repeat_mode_t)rep;

    /* On cold boot nothing is actively decoding, so restore PLAYING/BUFFERING as STOPPED. */
    int st = json_get_int(root, BGM4_JSON_STATUS, BGM4_STATUS_STOPPED);
    if (st == BGM4_STATUS_PAUSED || st == BGM4_STATUS_ERROR) {
        qs->state.status = (bgm4_status_t)st;
    } else {
        qs->state.status = BGM4_STATUS_STOPPED;
    }

    qs->count = loaded_count;
    qs->state.queue_count = loaded_count;
    if (loaded && loaded_count > 0) {
        memcpy(qs->tracks, loaded, loaded_count * sizeof(*loaded));
    }

    int cur = json_get_int(root, BGM4_JSON_CURRENT_INDEX, -1);
    if (cur < 0 || (uint32_t)cur >= qs->count) {
        cur = -1;
    }
    qs->state.current_index = cur;
    uint64_t pos = json_get_u64(root, BGM4_JSON_POSITION_MS, 0);
    qs->state.position_ms = (pos > (uint64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)pos;
    json_copy_str(root, BGM4_JSON_ICY_TITLE, qs->state.icy_title, sizeof(qs->state.icy_title));
    rebuild_order_locked(qs);
    sync_now_playing_locked(qs);
    pthread_mutex_unlock(&qs->mu);

    qs_free(loaded, loaded_flex);
    cJSON_Delete(root);
}

typedef struct {
    char local_path[BGM4_MAX_PATH_LEN];
    int exists;
    uint64_t size_bytes;
} path_probe_t;

static void heal_cache_on_startup(bgm4_queue_state_t *qs) {
    int found_flex = 0;
    int probes_flex = 0;
    bgm4_track_t *found = (bgm4_track_t *)qs_calloc(BGM4_QUEUE_MAX_TRACKS, sizeof(*found), &found_flex);
    path_probe_t *probes = (path_probe_t *)qs_calloc(BGM4_QUEUE_MAX_TRACKS, sizeof(*probes), &probes_flex);
    if (!found || !probes) {
        qs_free(found, found_flex);
        qs_free(probes, probes_flex);
        return;
    }
    uint32_t found_count = 0;
    scan_dir_recursive(bgm4_path_cache(), 0, found, BGM4_QUEUE_MAX_TRACKS, &found_count);

    /* Snapshot local paths under lock, then stat outside mutex (no disk I/O under lock). */
    pthread_mutex_lock(&qs->mu);
    uint32_t probe_count = qs->count;
    for (uint32_t i = 0; i < probe_count; i++) {
        copy_str(probes[i].local_path, sizeof(probes[i].local_path), qs->tracks[i].local_path);
    }
    pthread_mutex_unlock(&qs->mu);

    for (uint32_t i = 0; i < probe_count; i++) {
        if (probes[i].local_path[0] == '\0') {
            continue;
        }
        struct stat st;
        if (lstat(probes[i].local_path, &st) == 0 && S_ISREG(st.st_mode)) {
            probes[i].exists = 1;
            probes[i].size_bytes = st.st_size > 0 ? (uint64_t)st.st_size : 0ULL;
        }
    }

    pthread_mutex_lock(&qs->mu);
    int changed = 0;
    for (uint32_t i = 0; i < probe_count && i < qs->count; i++) {
        if (strcmp(qs->tracks[i].local_path, probes[i].local_path) != 0) {
            continue;
        }
        if (probes[i].local_path[0] == '\0' || !probes[i].exists) {
            if (qs->tracks[i].cached) {
                qs->tracks[i].cached = 0;
                changed = 1;
            }
        } else if (!qs->tracks[i].cached || qs->tracks[i].size_bytes != probes[i].size_bytes) {
            qs->tracks[i].cached = 1;
            qs->tracks[i].size_bytes = probes[i].size_bytes;
            changed = 1;
        }
    }

    for (uint32_t j = 0; j < found_count; j++) {
        int matched = 0;
        for (uint32_t i = 0; i < qs->count; i++) {
            if (strcmp(qs->tracks[i].local_path, found[j].local_path) == 0 ||
                (qs->tracks[i].id[0] != '\0' && strcmp(qs->tracks[i].id, found[j].id) == 0)) {
                if (strcmp(qs->tracks[i].local_path, found[j].local_path) != 0 ||
                    (qs->tracks[i].codec == BGM4_CODEC_UNKNOWN && found[j].codec != BGM4_CODEC_UNKNOWN) ||
                    qs->tracks[i].size_bytes != found[j].size_bytes ||
                    !qs->tracks[i].cached) {
                    copy_str(qs->tracks[i].local_path, sizeof(qs->tracks[i].local_path),
                             found[j].local_path);
                    if (qs->tracks[i].codec == BGM4_CODEC_UNKNOWN) {
                        qs->tracks[i].codec = found[j].codec;
                    }
                    qs->tracks[i].size_bytes = found[j].size_bytes;
                    qs->tracks[i].cached = 1;
                    changed = 1;
                }
                matched = 1;
                break;
            }
        }
        if (!matched && qs->count < BGM4_QUEUE_MAX_TRACKS) {
            uint32_t idx = qs->count++;
            qs->tracks[idx] = found[j];
            qs->order[idx] = idx;
            qs->state.queue_count = qs->count;
            qs->state.queue_rev++;
            changed = 1;
        }
    }

    if (changed) {
        sync_now_playing_locked(qs);
        mark_dirty_locked(qs);
    }
    pthread_mutex_unlock(&qs->mu);
    qs_free(probes, probes_flex);
    qs_free(found, found_flex);
}

bgm4_queue_state_t *queue_state_create(void) {
    int used_flex = 0;
    bgm4_queue_state_t *qs = (bgm4_queue_state_t *)qs_calloc(1, sizeof(*qs), &used_flex);
    if (!qs) {
        return NULL;
    }
    qs->used_flex = used_flex;
    if (pthread_mutex_init(&qs->mu, NULL) != 0) {
        qs_free(qs, used_flex);
        return NULL;
    }
    if (pthread_mutex_init(&qs->flush_mu, NULL) != 0) {
        pthread_mutex_destroy(&qs->mu);
        qs_free(qs, used_flex);
        return NULL;
    }
    if (pthread_mutex_init(&qs->export_mu, NULL) != 0) {
        pthread_mutex_destroy(&qs->flush_mu);
        pthread_mutex_destroy(&qs->mu);
        qs_free(qs, used_flex);
        return NULL;
    }
    uint64_t now = monotonic_ms();
    qs->state.schema_version = BGM4_SCHEMA_VERSION;
    qs->state.state_rev = 1;
    qs->state.queue_rev = 1;
    qs->state.status = BGM4_STATUS_STOPPED;
    qs->state.volume = 80;
    qs->state.shuffle = 0;
    qs->state.repeat = BGM4_REPEAT_OFF;
    qs->state.current_index = -1;
    generate_boot_id(qs->state.server_boot_id, qs);
    qs->rng_state = (uint32_t)(now ^ (uintptr_t)qs ^ 0xA5A5A5A5U);
    if (qs->rng_state == 0) {
        qs->rng_state = 1U;
    }
    return qs;
}

void queue_state_destroy(bgm4_queue_state_t *qs) {
    if (!qs) {
        return;
    }
    int used_flex = qs->used_flex;
    bgm4_secure_zero(&qs->config, sizeof(qs->config));
    pthread_mutex_destroy(&qs->export_mu);
    pthread_mutex_destroy(&qs->flush_mu);
    pthread_mutex_destroy(&qs->mu);
    qs_free(qs, used_flex);
}

int queue_state_load_disk(bgm4_queue_state_t *qs) {
    if (!qs) {
        return -EINVAL;
    }
    load_config_file(qs);
    load_state_file(qs);
    heal_cache_on_startup(qs);
    return 0;
}

int queue_state_flush_if_dirty(bgm4_queue_state_t *qs, int force) {
    if (!qs) {
        return -EINVAL;
    }
    /* Serialize exports/disk writes (lock order: export_mu -> flush_mu -> mu). */
    pthread_mutex_lock(&qs->export_mu);
    pthread_mutex_lock(&qs->flush_mu);
    uint64_t now = monotonic_ms();

    pthread_mutex_lock(&qs->mu);
    if (!qs->dirty_state && !qs->dirty_pos) {
        pthread_mutex_unlock(&qs->mu);
        pthread_mutex_unlock(&qs->flush_mu);
        pthread_mutex_unlock(&qs->export_mu);
        return 0;
    }
    if (!force) {
        int state_due = (qs->dirty_state && now >= qs->dirty_since_ms &&
                         (now - qs->dirty_since_ms) >= BGM4_STATE_FLUSH_DEBOUNCE_MS);
        int pos_due = (qs->dirty_pos && now >= qs->dirty_pos_since_ms &&
                       (now - qs->dirty_pos_since_ms) >= BGM4_POS_FLUSH_DEBOUNCE_MS);
        if (!state_due && !pos_due) {
            pthread_mutex_unlock(&qs->mu);
            pthread_mutex_unlock(&qs->flush_mu);
            pthread_mutex_unlock(&qs->export_mu);
            return 0;
        }
    }
    if (!force && qs->state.state_rev <= qs->last_flushed_rev) {
        qs->dirty_state = 0;
        qs->dirty_since_ms = 0;
        qs->dirty_pos = 0;
        qs->dirty_pos_since_ms = 0;
        pthread_mutex_unlock(&qs->mu);
        pthread_mutex_unlock(&qs->flush_mu);
        pthread_mutex_unlock(&qs->export_mu);
        return 0;
    }
    uint64_t snap_rev = qs->state.state_rev;
    int had_state = qs->dirty_state;
    uint64_t snap_state_since = qs->dirty_since_ms;
    int had_pos = qs->dirty_pos;
    uint64_t snap_pos_since = qs->dirty_pos_since_ms;

    json_sb_t sb;
    memset(&sb, 0, sizeof(sb));
    sb_state_json(&sb, &qs->state, qs->tracks, qs->count);
    if (sb.overflow || sb.len == SIZE_MAX || sb.len > BGM4_STATE_MAX_FILE_BYTES) {
        pthread_mutex_unlock(&qs->mu);
        pthread_mutex_unlock(&qs->flush_mu);
        pthread_mutex_unlock(&qs->export_mu);
        return -EFBIG;
    }
    int buf_used_flex = 0;
    char *text = (char *)qs_calloc(sb.len + 1U, 1U, &buf_used_flex);
    if (!text) {
        pthread_mutex_unlock(&qs->mu);
        pthread_mutex_unlock(&qs->flush_mu);
        pthread_mutex_unlock(&qs->export_mu);
        return -ENOMEM;
    }
    size_t text_len = sb.len;
    sb.buf = text;
    sb.len = 0;
    sb.cap = text_len;
    sb.overflow = 0;
    sb_state_json(&sb, &qs->state, qs->tracks, qs->count);
    pthread_mutex_unlock(&qs->mu);

    int rc = (sb.overflow || sb.len != text_len)
             ? -EIO
             : bgm4_atomic_write_file(BGM4_STATE_PATH, text, sb.len, 0644);
    qs_free(text, buf_used_flex);

    pthread_mutex_lock(&qs->mu);
    if (rc == 0) {
        if (snap_rev > qs->last_flushed_rev) {
            qs->last_flushed_rev = snap_rev;
        }
        if (qs->state.state_rev == snap_rev) {
            qs->dirty_state = 0;
            qs->dirty_since_ms = 0;
            qs->dirty_pos = 0;
            qs->dirty_pos_since_ms = 0;
        } else {
            uint64_t done_ms = monotonic_ms();
            if (had_state && qs->dirty_state && qs->dirty_since_ms == snap_state_since) {
                qs->dirty_since_ms = done_ms;
            }
            if (had_pos && qs->dirty_pos && qs->dirty_pos_since_ms == snap_pos_since) {
                qs->dirty_pos_since_ms = done_ms;
            }
        }
    } else {
        if (had_state && !qs->dirty_state) {
            qs->dirty_state = 1;
            qs->dirty_since_ms = snap_state_since;
        }
        if (had_pos && !qs->dirty_pos) {
            qs->dirty_pos = 1;
            qs->dirty_pos_since_ms = snap_pos_since;
        }
    }
    pthread_mutex_unlock(&qs->mu);
    pthread_mutex_unlock(&qs->flush_mu);
    pthread_mutex_unlock(&qs->export_mu);
    return rc;
}

void queue_state_get_snapshot(bgm4_queue_state_t *qs, bgm4_playback_state_t *out) {
    if (!qs || !out) {
        return;
    }
    pthread_mutex_lock(&qs->mu);
    *out = qs->state;
    pthread_mutex_unlock(&qs->mu);

    bgm4_heap_stats_t hs;
    memset(&hs, 0, sizeof(hs));
    bgm4_heap_stats(&hs);
    out->ram_used_bytes = hs.used_bytes;
    out->ram_peak_bytes = hs.peak_bytes;
    out->ram_committed_bytes = hs.committed_bytes;
}

int queue_state_get_tracks(bgm4_queue_state_t *qs, bgm4_track_t *out, uint32_t max_count,
                           uint32_t *out_count, uint64_t *out_queue_rev) {
    if (!qs || (max_count > 0 && !out)) {
        return -EINVAL;
    }
    pthread_mutex_lock(&qs->mu);
    uint32_t n = qs->count;
    if (n > max_count) {
        n = max_count;
    }
    if (n > 0) {
        memcpy(out, qs->tracks, n * sizeof(*out));
    }
    if (out_count) {
        *out_count = n;
    }
    if (out_queue_rev) {
        *out_queue_rev = qs->state.queue_rev;
    }
    pthread_mutex_unlock(&qs->mu);
    return 0;
}

int queue_state_get_track_at(bgm4_queue_state_t *qs, int index, bgm4_track_t *out) {
    if (!qs || !out || index < 0) {
        return -EINVAL;
    }
    pthread_mutex_lock(&qs->mu);
    if ((uint32_t)index >= qs->count) {
        pthread_mutex_unlock(&qs->mu);
        return -ENOENT;
    }
    *out = qs->tracks[index];
    pthread_mutex_unlock(&qs->mu);
    return 0;
}

int queue_state_replace(bgm4_queue_state_t *qs, const bgm4_track_t *tracks, uint32_t count,
                        int start_index, bgm4_track_t *out_started) {
    if (!qs || (count > 0 && !tracks) || count > BGM4_QUEUE_MAX_TRACKS) {
        return -EINVAL;
    }
    if (count > 0 && start_index >= (int)count) {
        return -EINVAL;
    }
    if (out_started) {
        memset(out_started, 0, sizeof(*out_started));
    }

    pthread_mutex_lock(&qs->mu);
    qs->count = count;
    qs->state.queue_count = count;
    if (count > 0) {
        memcpy(qs->tracks, tracks, count * sizeof(*tracks));
    }
    if (count == 0) {
        qs->state.current_index = -1;
        qs->state.status = BGM4_STATUS_STOPPED;
        qs->state.position_ms = 0;
        qs->state.icy_title[0] = '\0';
    } else if (start_index >= 0) {
        qs->state.current_index = start_index;
        qs->state.position_ms = 0;
        qs->state.icy_title[0] = '\0';
    } else {
        qs->state.current_index = -1;
        qs->state.position_ms = 0;
        qs->state.icy_title[0] = '\0';
    }
    rebuild_order_locked(qs);
    sync_now_playing_locked(qs);
    if (out_started && qs->state.has_now_playing) {
        *out_started = qs->state.now_playing;
    }
    qs->state.queue_rev++;
    mark_dirty_locked(qs);
    pthread_mutex_unlock(&qs->mu);
    return 0;
}

int queue_state_append(bgm4_queue_state_t *qs, const bgm4_track_t *tracks, uint32_t count) {
    if (!qs || (count > 0 && !tracks)) {
        return -EINVAL;
    }
    if (count == 0) {
        return 0;
    }
    pthread_mutex_lock(&qs->mu);
    if (qs->count > BGM4_QUEUE_MAX_TRACKS || count > (uint32_t)(BGM4_QUEUE_MAX_TRACKS - qs->count)) {
        pthread_mutex_unlock(&qs->mu);
        return -EINVAL;
    }
    uint32_t old_count = qs->count;
    memcpy(qs->tracks + old_count, tracks, count * sizeof(*tracks));
    for (uint32_t i = 0; i < count; i++) {
        qs->order[old_count + i] = old_count + i;
    }
    qs->count = old_count + count;
    qs->state.queue_count = qs->count;
    if (qs->state.shuffle) {
        shuffle_range_locked(qs, old_count, qs->count);
    }
    qs->state.queue_rev++;
    mark_dirty_locked(qs);
    pthread_mutex_unlock(&qs->mu);
    return 0;
}

int queue_state_remove(bgm4_queue_state_t *qs, int index, int *out_removed_current) {
    if (out_removed_current) {
        *out_removed_current = 0;
    }
    if (!qs || index < 0) {
        return -EINVAL;
    }
    pthread_mutex_lock(&qs->mu);
    if ((uint32_t)index >= qs->count) {
        pthread_mutex_unlock(&qs->mu);
        return -EINVAL;
    }
    int removed_current = (qs->state.current_index == index) ? 1 : 0;
    uint32_t rm = (uint32_t)index;
    if (rm + 1 < qs->count) {
        memmove(&qs->tracks[rm], &qs->tracks[rm + 1], (qs->count - rm - 1) * sizeof(*qs->tracks));
    }
    /* Remove index from order[] and decrement indices above it to preserve shuffle order. */
    uint32_t w = 0;
    for (uint32_t i = 0; i < qs->count; i++) {
        if (qs->order[i] == rm) {
            continue;
        }
        uint32_t v = qs->order[i];
        qs->order[w++] = (v > rm) ? (v - 1) : v;
    }
    qs->count--;
    qs->state.queue_count = qs->count;

    if (qs->count == 0) {
        qs->state.current_index = -1;
        qs->state.status = BGM4_STATUS_STOPPED;
        qs->state.position_ms = 0;
        qs->state.icy_title[0] = '\0';
        qs->order_pos = 0;
    } else {
        if (qs->state.current_index > index) {
            qs->state.current_index--;
        } else if (qs->state.current_index == index) {
            if ((uint32_t)qs->state.current_index >= qs->count) {
                qs->state.current_index = (int)qs->count - 1;
            }
            qs->state.position_ms = 0;
            qs->state.icy_title[0] = '\0';
        }
        sync_order_pos_locked(qs);
    }
    sync_now_playing_locked(qs);
    qs->state.queue_rev++;
    mark_dirty_locked(qs);
    pthread_mutex_unlock(&qs->mu);
    if (out_removed_current) {
        *out_removed_current = removed_current;
    }
    return 0;
}

int queue_state_clear(bgm4_queue_state_t *qs) {
    if (!qs) {
        return -EINVAL;
    }
    pthread_mutex_lock(&qs->mu);
    qs->count = 0;
    qs->order_pos = 0;
    qs->state.queue_count = 0;
    qs->state.current_index = -1;
    qs->state.status = BGM4_STATUS_STOPPED;
    qs->state.position_ms = 0;
    qs->state.duration_ms = 0;
    qs->state.icy_title[0] = '\0';
    sync_now_playing_locked(qs);
    qs->state.queue_rev++;
    mark_dirty_locked(qs);
    pthread_mutex_unlock(&qs->mu);
    return 0;
}

void queue_state_set_status(bgm4_queue_state_t *qs, bgm4_status_t st, const char *err_msg) {
    if (!qs) {
        return;
    }
    pthread_mutex_lock(&qs->mu);
    qs->state.status = st;
    if (err_msg) {
        copy_str(qs->state.last_error, sizeof(qs->state.last_error), err_msg);
    } else if (st != BGM4_STATUS_ERROR) {
        qs->state.last_error[0] = '\0';
    }
    mark_dirty_locked(qs);
    pthread_mutex_unlock(&qs->mu);
}

void queue_state_set_position(bgm4_queue_state_t *qs, uint32_t pos_ms, uint32_t dur_ms) {
    if (!qs) {
        return;
    }
    pthread_mutex_lock(&qs->mu);
    int pos_changed = 0;
    int dur_changed = 0;
    if (qs->state.position_ms != pos_ms) {
        qs->state.position_ms = pos_ms;
        pos_changed = 1;
    }
    if (dur_ms > 0 && qs->state.duration_ms != dur_ms) {
        qs->state.duration_ms = dur_ms;
        if (qs->state.has_now_playing) {
            qs->state.now_playing.duration_ms = dur_ms;
            if (qs->state.current_index >= 0 && (uint32_t)qs->state.current_index < qs->count) {
                qs->tracks[qs->state.current_index].duration_ms = dur_ms;
            }
        }
        dur_changed = 1;
    }
    if (dur_changed) {
        mark_dirty_locked(qs);
    } else if (pos_changed) {
        mark_pos_dirty_locked(qs);
    }
    pthread_mutex_unlock(&qs->mu);
}

void queue_state_set_icy_title(bgm4_queue_state_t *qs, const char *icy_title) {
    if (!qs) {
        return;
    }
    pthread_mutex_lock(&qs->mu);
    copy_str(qs->state.icy_title, sizeof(qs->state.icy_title), icy_title);
    mark_dirty_locked(qs);
    pthread_mutex_unlock(&qs->mu);
}

int queue_state_set_volume(bgm4_queue_state_t *qs, int volume) {
    if (!qs) {
        return -EINVAL;
    }
    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    pthread_mutex_lock(&qs->mu);
    qs->state.volume = volume;
    mark_dirty_locked(qs);
    pthread_mutex_unlock(&qs->mu);
    return 0;
}

int queue_state_set_mode(bgm4_queue_state_t *qs, int shuffle, bgm4_repeat_mode_t repeat) {
    if (!qs) {
        return -EINVAL;
    }
    if (repeat < BGM4_REPEAT_OFF || repeat > BGM4_REPEAT_ALL) {
        return -EINVAL;
    }
    int norm_shuffle = shuffle ? 1 : 0;
    pthread_mutex_lock(&qs->mu);
    int shuffle_changed = (qs->state.shuffle != norm_shuffle);
    qs->state.shuffle = norm_shuffle;
    qs->state.repeat = repeat;
    if (shuffle_changed) {
        rebuild_order_locked(qs);
    }
    mark_dirty_locked(qs);
    pthread_mutex_unlock(&qs->mu);
    return 0;
}

int queue_state_toggle_shuffle(bgm4_queue_state_t *qs) {
    if (!qs) {
        return -EINVAL;
    }
    pthread_mutex_lock(&qs->mu);
    qs->state.shuffle = qs->state.shuffle ? 0 : 1;
    rebuild_order_locked(qs);
    int res = qs->state.shuffle;
    mark_dirty_locked(qs);
    pthread_mutex_unlock(&qs->mu);
    return res;
}

int queue_state_cycle_repeat(bgm4_queue_state_t *qs) {
    if (!qs) {
        return -EINVAL;
    }
    pthread_mutex_lock(&qs->mu);
    qs->state.repeat = (bgm4_repeat_mode_t)(((int)qs->state.repeat + 1) % 3);
    int res = (int)qs->state.repeat;
    mark_dirty_locked(qs);
    pthread_mutex_unlock(&qs->mu);
    return res;
}

int queue_state_advance(bgm4_queue_state_t *qs, int delta, int user_initiated,
                        bgm4_track_t *out_next, int *out_has_next) {
    if (!qs || !out_has_next) {
        return -EINVAL;
    }
    *out_has_next = 0;

    pthread_mutex_lock(&qs->mu);
    if (qs->count == 0) {
        qs->state.status = BGM4_STATUS_STOPPED;
        qs->state.current_index = -1;
        sync_now_playing_locked(qs);
        mark_dirty_locked(qs);
        pthread_mutex_unlock(&qs->mu);
        return 0;
    }

    if (qs->state.current_index < 0) {
        qs->order_pos = (delta >= 0) ? 0U : (qs->count - 1U);
        qs->state.current_index = (int)qs->order[qs->order_pos];
        qs->state.position_ms = 0;
        qs->state.icy_title[0] = '\0';
        sync_now_playing_locked(qs);
        if (out_next) *out_next = qs->state.now_playing;
        *out_has_next = 1;
        mark_dirty_locked(qs);
        pthread_mutex_unlock(&qs->mu);
        return 0;
    }

    if (!user_initiated && qs->state.repeat == BGM4_REPEAT_ONE) {
        qs->state.position_ms = 0;
        qs->state.icy_title[0] = '\0';
        sync_now_playing_locked(qs);
        if (out_next) *out_next = qs->state.now_playing;
        *out_has_next = 1;
        mark_dirty_locked(qs);
        pthread_mutex_unlock(&qs->mu);
        return 0;
    }

    int64_t c = (int64_t)qs->count;
    int64_t next_pos = (int64_t)qs->order_pos + (int64_t)delta;
    if (next_pos >= c) {
        if (qs->state.repeat == BGM4_REPEAT_ALL) {
            next_pos %= c;
        } else {
            qs->state.status = BGM4_STATUS_STOPPED;
            qs->state.position_ms = 0;
            mark_dirty_locked(qs);
            pthread_mutex_unlock(&qs->mu);
            return 0;
        }
    } else if (next_pos < 0) {
        if (qs->state.repeat == BGM4_REPEAT_ALL) {
            next_pos = ((next_pos % c) + c) % c;
        } else {
            next_pos = 0;
        }
    }

    qs->order_pos = (uint32_t)next_pos;
    qs->state.current_index = (int)qs->order[qs->order_pos];
    qs->state.position_ms = 0;
    qs->state.icy_title[0] = '\0';
    sync_now_playing_locked(qs);
    if (out_next) *out_next = qs->state.now_playing;
    *out_has_next = 1;
    mark_dirty_locked(qs);
    pthread_mutex_unlock(&qs->mu);
    return 0;
}

int queue_state_select_index(bgm4_queue_state_t *qs, int index, bgm4_track_t *out_track) {
    if (!qs || index < 0) {
        return -EINVAL;
    }
    pthread_mutex_lock(&qs->mu);
    if ((uint32_t)index >= qs->count) {
        pthread_mutex_unlock(&qs->mu);
        return -EINVAL;
    }
    qs->state.current_index = index;
    qs->state.position_ms = 0;
    qs->state.icy_title[0] = '\0';
    sync_order_pos_locked(qs);
    sync_now_playing_locked(qs);
    if (out_track) {
        *out_track = qs->state.now_playing;
    }
    mark_dirty_locked(qs);
    pthread_mutex_unlock(&qs->mu);
    return 0;
}

void queue_state_set_runtime_info(bgm4_queue_state_t *qs, int fw_patched, uint32_t fw_ver,
                                  int music_core_ready) {
    if (!qs) {
        return;
    }
    pthread_mutex_lock(&qs->mu);
    int fp = fw_patched ? 1 : 0;
    int mc = music_core_ready ? 1 : 0;
    if (qs->state.fw_patched != fp || qs->state.fw_version != fw_ver ||
        qs->state.music_core_ready != mc) {
        qs->state.fw_patched = fp;
        qs->state.fw_version = fw_ver;
        qs->state.music_core_ready = mc;
        qs->state.state_rev++;
    }
    pthread_mutex_unlock(&qs->mu);
}

int queue_state_notify_cached(bgm4_queue_state_t *qs, const char *track_id,
                              const char *local_path, const char *art_path, uint64_t size_bytes) {
    if (!qs || !track_id || track_id[0] == '\0' || !local_path || local_path[0] == '\0') {
        return -EINVAL;
    }
    if (!bgm4_path_is_allowed(local_path)) {
        return -EINVAL;
    }
    if (art_path && art_path[0] != '\0' && !bgm4_path_is_allowed(art_path)) {
        return -EINVAL;
    }

    bgm4_audio_codec_t inferred = BGM4_CODEC_UNKNOWN;
    match_audio_ext(local_path, &inferred);

    pthread_mutex_lock(&qs->mu);
    int found_idx = -1;
    for (uint32_t i = 0; i < qs->count; i++) {
        if (strcmp(qs->tracks[i].id, track_id) == 0 ||
            strcmp(qs->tracks[i].local_path, local_path) == 0) {
            found_idx = (int)i;
            break;
        }
    }
    if (found_idx >= 0) {
        bgm4_track_t *t = &qs->tracks[found_idx];
        copy_str(t->local_path, sizeof(t->local_path), local_path);
        if (art_path && art_path[0] != '\0') {
            copy_str(t->art_path, sizeof(t->art_path), art_path);
        }
        t->size_bytes = size_bytes;
        t->cached = 1;
        if (t->codec == BGM4_CODEC_UNKNOWN) {
            t->codec = inferred;
        }
        if (qs->state.current_index == found_idx) {
            sync_now_playing_locked(qs);
        }
    } else {
        if (qs->count >= BGM4_QUEUE_MAX_TRACKS) {
            pthread_mutex_unlock(&qs->mu);
            return -EINVAL;
        }
        uint32_t idx = qs->count++;
        bgm4_track_t *t = &qs->tracks[idx];
        memset(t, 0, sizeof(*t));
        copy_str(t->id, sizeof(t->id), track_id);
        t->source = BGM4_SOURCE_LOCAL;
        t->codec = inferred;
        extract_stem(local_path, t->title, sizeof(t->title));
        copy_str(t->local_path, sizeof(t->local_path), local_path);
        if (art_path && art_path[0] != '\0') {
            copy_str(t->art_path, sizeof(t->art_path), art_path);
        }
        t->size_bytes = size_bytes;
        t->cached = 1;
        qs->order[idx] = idx;
        qs->state.queue_count = qs->count;
    }
    qs->state.queue_rev++;
    mark_dirty_locked(qs);
    pthread_mutex_unlock(&qs->mu);
    return 0;
}

int bgm4_serialize_tracks_http_response(const bgm4_track_t *tracks, uint32_t count,
                                        const char *server_boot_id, int include_rev,
                                        uint64_t queue_rev, size_t max_resp_bytes,
                                        char **out_resp, size_t *out_len,
                                        int *out_used_flex) {
    if (!out_resp || !out_len || (count > 0U && !tracks)) {
        return -EINVAL;
    }
    *out_resp = NULL;
    *out_len = 0;
    if (out_used_flex) {
        *out_used_flex = 0;
    }

    json_sb_t sb;
    memset(&sb, 0, sizeof(sb));
    sb_tracks_json(&sb, tracks, count, server_boot_id, include_rev, queue_rev);
    if (sb.overflow) {
        return -EFBIG;
    }
    size_t body_len = sb.len;
    if (body_len > BGM4_IPC_MAX_BODY_BYTES) {
        return -EFBIG;
    }
    char hdr[256];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 200 OK\r\n"
                        "Content-Type: application/json\r\n"
                        "Content-Length: %zu\r\n"
                        "Cache-Control: no-store\r\n"
                        "Connection: close\r\n\r\n",
                        body_len);
    if (hlen < 0 || (size_t)hlen >= sizeof(hdr) || body_len > SIZE_MAX - (size_t)hlen - 1U) {
        return -ENOMEM;
    }
    int used_flex = 0;
    size_t total = (size_t)hlen + body_len;
    if (total > max_resp_bytes) {
        return -ENOSPC;
    }
    char *buf = (char *)qs_calloc(total + 1U, 1U, &used_flex);
    if (!buf) {
        return -ENOMEM;
    }
    memcpy(buf, hdr, (size_t)hlen);
    sb.buf = buf + (size_t)hlen;
    sb.len = 0;
    sb.cap = body_len;
    sb.overflow = 0;
    sb_tracks_json(&sb, tracks, count, server_boot_id, include_rev, queue_rev);
    if (sb.overflow || sb.len != body_len) {
        qs_free(buf, used_flex);
        return -EIO;
    }
    *out_resp = buf;
    *out_len = total;
    if (out_used_flex) {
        *out_used_flex = used_flex;
    }
    return 0;
}

int queue_state_export_queue_http(bgm4_queue_state_t *qs, size_t max_resp_bytes,
                                  char **out_resp, size_t *out_len,
                                  int *out_used_flex) {
    if (!qs || !out_resp || !out_len) {
        return -EINVAL;
    }
    pthread_mutex_lock(&qs->export_mu);
    pthread_mutex_lock(&qs->mu);
    int rc = bgm4_serialize_tracks_http_response(qs->tracks, qs->count,
                                                 qs->state.server_boot_id, 1,
                                                 qs->state.queue_rev, max_resp_bytes,
                                                 out_resp, out_len, out_used_flex);
    pthread_mutex_unlock(&qs->mu);
    pthread_mutex_unlock(&qs->export_mu);
    return rc;
}

int queue_state_scan_local(bgm4_queue_state_t *qs, bgm4_track_t *out, uint32_t max_count,
                           uint32_t *out_count) {
    (void)qs;
    if (!out_count) {
        return -EINVAL;
    }
    *out_count = 0;
    if (max_count == 0) {
        return 0;
    }
    uint32_t count = 0;
    scan_dir_recursive(bgm4_path_cache(), 0, out, max_count, &count);
    scan_dir_recursive(bgm4_path_usb0(), 0, out, max_count, &count);
    scan_dir_recursive(bgm4_path_usb1(), 0, out, max_count, &count);
    *out_count = count;
    return 0;
}

int queue_state_get_config(bgm4_queue_state_t *qs, bgm4_config_t *out, int include_password) {
    if (!qs || !out) {
        return -EINVAL;
    }
    pthread_mutex_lock(&qs->mu);
    *out = qs->config;
    out->has_password = qs->config.subsonic_pass[0] != '\0' ? 1 : 0;
    pthread_mutex_unlock(&qs->mu);
    if (!include_password) {
        bgm4_secure_zero(out->subsonic_pass, sizeof(out->subsonic_pass));
    }
    return 0;
}

int queue_state_update_config(bgm4_queue_state_t *qs, const bgm4_config_t *cfg, int update_pass) {
    if (!qs || !cfg) {
        return -EINVAL;
    }
    bgm4_config_t *snap = (bgm4_config_t *)calloc(1, sizeof(*snap));
    if (!snap) {
        return -ENOMEM;
    }

    pthread_mutex_lock(&qs->mu);
    copy_str(qs->config.subsonic_url, sizeof(qs->config.subsonic_url), cfg->subsonic_url);
    copy_str(qs->config.subsonic_user, sizeof(qs->config.subsonic_user), cfg->subsonic_user);
    if (update_pass) {
        copy_str(qs->config.subsonic_pass, sizeof(qs->config.subsonic_pass), cfg->subsonic_pass);
    }
    qs->config.has_password = qs->config.subsonic_pass[0] != '\0' ? 1 : 0;

    uint32_t sc = cfg->station_count;
    if (sc > BGM4_MAX_RADIO_STATIONS) sc = BGM4_MAX_RADIO_STATIONS;
    qs->config.station_count = sc;
    if (sc > 0) {
        memcpy(qs->config.stations, cfg->stations, sc * sizeof(cfg->stations[0]));
    }

    uint32_t bc = cfg->bookmark_count;
    if (bc > BGM4_MAX_BOOKMARKS) bc = BGM4_MAX_BOOKMARKS;
    qs->config.bookmark_count = bc;
    if (bc > 0) {
        memcpy(qs->config.bookmarks, cfg->bookmarks, bc * sizeof(cfg->bookmarks[0]));
    }

    uint32_t pc = cfg->pinned_count;
    if (pc > BGM4_MAX_PINNED_PLAYLISTS) pc = BGM4_MAX_PINNED_PLAYLISTS;
    qs->config.pinned_count = pc;
    if (pc > 0) {
        memcpy(qs->config.pinned, cfg->pinned, pc * sizeof(cfg->pinned[0]));
    }

    *snap = qs->config;
    qs->state.state_rev++;
    pthread_mutex_unlock(&qs->mu);

    int rc = write_config_snapshot(snap);
    bgm4_secure_zero(snap, sizeof(*snap));
    free(snap);
    return rc;
}

void queue_state_bulk_lock(bgm4_queue_state_t *qs) {
    if (!qs) {
        return;
    }
    pthread_mutex_lock(&qs->export_mu);
}

void queue_state_bulk_unlock(bgm4_queue_state_t *qs) {
    if (!qs) {
        return;
    }
    pthread_mutex_unlock(&qs->export_mu);
}
