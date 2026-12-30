#define _POSIX_C_SOURCE 200809L

#include "companion/companion_internal.h"
#include "common/atomic_file.h"
#include "common/paths.h"
#include "cJSON.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

#define BGM4_STATE_FLUSH_DEBOUNCE_MS 1000ULL
#define BGM4_STATE_MAX_FILE_BYTES    (4U * 1024U * 1024U)
#define BGM4_CONFIG_MAX_FILE_BYTES   (512U * 1024U)
#define BGM4_SCAN_MAX_DEPTH          3

struct bgm4_queue_state {
    pthread_mutex_t mu;
    pthread_mutex_t flush_mu;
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
};

typedef struct {
    bgm4_playback_state_t state;
    uint64_t snap_rev;
    uint32_t count;
    bgm4_track_t *tracks;
} state_snapshot_t;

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

static void sync_now_playing_locked(bgm4_queue_state_t *qs) {
    if (qs->count == 0 || qs->state.current_index < 0 ||
        (uint32_t)qs->state.current_index >= qs->count) {
        qs->state.current_index = -1;
        qs->state.has_now_playing = 0;
        memset(&qs->state.now_playing, 0, sizeof(qs->state.now_playing));
        qs->state.duration_ms = 0;
        return;
    }
    qs->state.has_now_playing = 1;
    qs->state.now_playing = qs->tracks[qs->state.current_index];
    qs->state.duration_ms = qs->tracks[qs->state.current_index].duration_ms;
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

static int has_sensitive_query(const char *query) {
    const char *p = query;
    while (p && *p) {
        if ((p[0] == 't' || p[0] == 's' || p[0] == 'p') && p[1] == '=') {
            return 1;
        }
        if (strncmp(p, "pass=", 5) == 0 || strncmp(p, "password=", 9) == 0 ||
            strncmp(p, "token=", 6) == 0) {
            return 1;
        }
        const char *amp = strchr(p, '&');
        if (!amp) {
            break;
        }
        p = amp + 1;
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
    const char *q = strchr(t->url, '?');
    const char *h = strchr(t->url, '#');
    const char *cut = NULL;
    if (t->source == BGM4_SOURCE_SUBSONIC) {
        cut = q;
        if (h && (!cut || h < cut)) {
            cut = h;
        }
    } else if (q && has_sensitive_query(q + 1)) {
        cut = q;
    }
    size_t len = cut ? (size_t)(cut - t->url) : strlen(t->url);
    if (len >= out_sz) {
        len = out_sz - 1;
    }
    memcpy(out, t->url, len);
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
        if (track_list_has_path(out, *io_count, full)) {
            continue;
        }
        init_local_track(&out[*io_count], full, name, codec,
                         st.st_size > 0 ? (uint64_t)st.st_size : 0ULL);
        (*io_count)++;
    }
    closedir(dir);
}

static void cjson_add_track_fields(cJSON *obj, const bgm4_track_t *t) {
    char safe_url[BGM4_MAX_URL_LEN];
    sanitize_url_for_state(t, safe_url, sizeof(safe_url));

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
    cJSON_AddBoolToObject(obj, BGM4_JSON_CACHED, t->cached ? 1 : 0);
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
        return it->valueint;
    }
    if (cJSON_IsBool(it)) {
        return cJSON_IsTrue(it) ? 1 : 0;
    }
    return def;
}

static uint64_t json_get_u64(const cJSON *obj, const char *key, uint64_t def) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsNumber(it) && it->valuedouble >= 0.0) {
        return (uint64_t)it->valuedouble;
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
    t->duration_ms = (uint32_t)json_get_u64(obj, BGM4_JSON_DURATION_MS, 0);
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

static int write_state_snapshot(const state_snapshot_t *snap) {
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return -ENOMEM;
    }
    cJSON_AddNumberToObject(root, BGM4_JSON_SCHEMA_VERSION, BGM4_SCHEMA_VERSION);
    cJSON_AddNumberToObject(root, BGM4_JSON_STATE_REV, (double)snap->state.state_rev);
    cJSON_AddNumberToObject(root, BGM4_JSON_QUEUE_REV, (double)snap->state.queue_rev);
    cJSON_AddNumberToObject(root, BGM4_JSON_STATUS, (double)snap->state.status);
    cJSON_AddNumberToObject(root, BGM4_JSON_VOLUME, snap->state.volume);
    cJSON_AddBoolToObject(root, BGM4_JSON_SHUFFLE, snap->state.shuffle ? 1 : 0);
    cJSON_AddNumberToObject(root, BGM4_JSON_REPEAT, (double)snap->state.repeat);
    cJSON_AddNumberToObject(root, BGM4_JSON_CURRENT_INDEX, snap->state.current_index);
    cJSON_AddNumberToObject(root, BGM4_JSON_POSITION_MS, (double)snap->state.position_ms);
    cJSON_AddNumberToObject(root, BGM4_JSON_DURATION_MS, (double)snap->state.duration_ms);
    cJSON_AddStringToObject(root, BGM4_JSON_ICY_TITLE, snap->state.icy_title);

    cJSON *arr = cJSON_CreateArray();
    if (!arr) {
        cJSON_Delete(root);
        return -ENOMEM;
    }
    cJSON_AddItemToObject(root, BGM4_JSON_TRACKS, arr);
    for (uint32_t i = 0; i < snap->count; i++) {
        cJSON *obj = cJSON_CreateObject();
        if (!obj) {
            cJSON_Delete(root);
            return -ENOMEM;
        }
        cjson_add_track_fields(obj, &snap->tracks[i]);
        cJSON_AddItemToArray(arr, obj);
    }

    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text) {
        return -ENOMEM;
    }
    int rc = bgm4_atomic_write_file(BGM4_STATE_PATH, text, strlen(text), 0644);
    free(text);
    return rc;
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
    cJSON_Delete(root);
    if (!text) {
        return -ENOMEM;
    }
    int rc = bgm4_atomic_write_file(BGM4_CONFIG_PATH, text, strlen(text), 0600);
    free(text);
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
    free(buf);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        bgm4_log(BGM4_LOG_WARN, "config.json invalid JSON, using defaults");
        return;
    }
    int ver = json_get_int(root, BGM4_JSON_SCHEMA_VERSION, 0);
    if (ver != BGM4_SCHEMA_VERSION) {
        cJSON_Delete(root);
        bgm4_log(BGM4_LOG_WARN, "config.json schema_version=%d unsupported", ver);
        return;
    }

    bgm4_config_t *cfg = (bgm4_config_t *)calloc(1, sizeof(*cfg));
    if (!cfg) {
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
            b->position_ms = (uint32_t)json_get_u64(it, BGM4_JSON_POSITION_MS, 0);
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
    cJSON_Delete(root);

    pthread_mutex_lock(&qs->mu);
    qs->config = *cfg;
    qs->state.state_rev++;
    pthread_mutex_unlock(&qs->mu);
    free(cfg);
}

static void load_state_file(bgm4_queue_state_t *qs) {
    char *buf = NULL;
    size_t len = 0;
    int rc = bgm4_read_file_bounded(BGM4_STATE_PATH, BGM4_STATE_MAX_FILE_BYTES, &buf, &len);
    if (rc != 0) {
        if (rc != -ENOENT) {
            bgm4_log(BGM4_LOG_WARN, "state load failed: %d", rc);
        }
        return;
    }
    cJSON *root = cJSON_ParseWithLength(buf, len);
    free(buf);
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
    uint32_t loaded_count = 0;
    if (cJSON_IsArray(tracks)) {
        int total = cJSON_GetArraySize(tracks);
        if (total > 0) {
            uint32_t cap = (uint32_t)total;
            if (cap > BGM4_QUEUE_MAX_TRACKS) cap = BGM4_QUEUE_MAX_TRACKS;
            loaded = (bgm4_track_t *)calloc(cap, sizeof(*loaded));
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
    qs->state.position_ms = (uint32_t)json_get_u64(root, BGM4_JSON_POSITION_MS, 0);
    json_copy_str(root, BGM4_JSON_ICY_TITLE, qs->state.icy_title, sizeof(qs->state.icy_title));
    rebuild_order_locked(qs);
    sync_now_playing_locked(qs);
    pthread_mutex_unlock(&qs->mu);

    free(loaded);
    cJSON_Delete(root);
}

typedef struct {
    char local_path[BGM4_MAX_PATH_LEN];
    int exists;
    uint64_t size_bytes;
} path_probe_t;

static void heal_cache_on_startup(bgm4_queue_state_t *qs) {
    bgm4_track_t *found = (bgm4_track_t *)calloc(BGM4_QUEUE_MAX_TRACKS, sizeof(*found));
    path_probe_t *probes = (path_probe_t *)calloc(BGM4_QUEUE_MAX_TRACKS, sizeof(*probes));
    if (!found || !probes) {
        free(found);
        free(probes);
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
    free(probes);
    free(found);
}

bgm4_queue_state_t *queue_state_create(void) {
    bgm4_queue_state_t *qs = (bgm4_queue_state_t *)calloc(1, sizeof(*qs));
    if (!qs) {
        return NULL;
    }
    if (pthread_mutex_init(&qs->mu, NULL) != 0) {
        free(qs);
        return NULL;
    }
    if (pthread_mutex_init(&qs->flush_mu, NULL) != 0) {
        pthread_mutex_destroy(&qs->mu);
        free(qs);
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
    pthread_mutex_destroy(&qs->flush_mu);
    pthread_mutex_destroy(&qs->mu);
    free(qs);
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
    /* Serialize disk writes so T1 and T4 never collide on state.json.tmp.<pid> or regress rev. */
    pthread_mutex_lock(&qs->flush_mu);
    uint64_t now = monotonic_ms();
    state_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));

    pthread_mutex_lock(&qs->mu);
    if (!qs->dirty_state) {
        pthread_mutex_unlock(&qs->mu);
        pthread_mutex_unlock(&qs->flush_mu);
        return 0;
    }
    if (!force && (now < qs->dirty_since_ms ||
                   (now - qs->dirty_since_ms) < BGM4_STATE_FLUSH_DEBOUNCE_MS)) {
        pthread_mutex_unlock(&qs->mu);
        pthread_mutex_unlock(&qs->flush_mu);
        return 0;
    }
    if (qs->state.state_rev <= qs->last_flushed_rev && !force) {
        qs->dirty_state = 0;
        qs->dirty_since_ms = 0;
        pthread_mutex_unlock(&qs->mu);
        pthread_mutex_unlock(&qs->flush_mu);
        return 0;
    }
    snap.state = qs->state;
    snap.snap_rev = qs->state.state_rev;
    snap.count = qs->count;
    if (snap.count > 0) {
        snap.tracks = (bgm4_track_t *)malloc(snap.count * sizeof(*snap.tracks));
        if (!snap.tracks) {
            pthread_mutex_unlock(&qs->mu);
            pthread_mutex_unlock(&qs->flush_mu);
            return -ENOMEM;
        }
        memcpy(snap.tracks, qs->tracks, snap.count * sizeof(*snap.tracks));
    }
    pthread_mutex_unlock(&qs->mu);

    int rc = write_state_snapshot(&snap);
    free(snap.tracks);

    pthread_mutex_lock(&qs->mu);
    if (rc == 0) {
        if (snap.snap_rev > qs->last_flushed_rev) {
            qs->last_flushed_rev = snap.snap_rev;
        }
        if (qs->state.state_rev == snap.snap_rev) {
            qs->dirty_state = 0;
            qs->dirty_since_ms = 0;
        } else {
            qs->dirty_state = 1;
            qs->dirty_since_ms = monotonic_ms();
        }
    }
    pthread_mutex_unlock(&qs->mu);
    pthread_mutex_unlock(&qs->flush_mu);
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

int queue_state_remove(bgm4_queue_state_t *qs, int index) {
    if (!qs || index < 0) {
        return -EINVAL;
    }
    pthread_mutex_lock(&qs->mu);
    if ((uint32_t)index >= qs->count) {
        pthread_mutex_unlock(&qs->mu);
        return -EINVAL;
    }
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
    int changed = 0;
    if (qs->state.position_ms != pos_ms) {
        qs->state.position_ms = pos_ms;
        changed = 1;
    }
    if (dur_ms > 0 && qs->state.duration_ms != dur_ms) {
        qs->state.duration_ms = dur_ms;
        if (qs->state.has_now_playing) {
            qs->state.now_playing.duration_ms = dur_ms;
            if (qs->state.current_index >= 0 && (uint32_t)qs->state.current_index < qs->count) {
                qs->tracks[qs->state.current_index].duration_ms = dur_ms;
            }
        }
        changed = 1;
    }
    if (changed) {
        mark_dirty_locked(qs);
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

int queue_state_scan_local(bgm4_queue_state_t *qs, bgm4_track_t *out, uint32_t max_count,
                           uint32_t *out_count) {
    (void)qs;
    if (!out_count || (max_count > 0 && !out)) {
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
        memset(out->subsonic_pass, 0, sizeof(out->subsonic_pass));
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
    free(snap);
    return rc;
}
