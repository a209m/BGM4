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

#define CLI_CMD_RING_CAP   16U
#define CLI_IO_TIMEOUT_MS  5000
#define CLI_MAX_RESP_BYTES (BGM4_IPC_MAX_HEADER_BYTES + BGM4_IPC_MAX_BODY_BYTES + 1U)

typedef struct {
    char route[128];
    char *body;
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
    pthread_t thread;
    int thread_started;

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
    if (cJSON_IsNumber(it)) return it->valuedouble != 0.0 ? 1 : 0;
    return def_val;
}

static int json_get_int(const cJSON *obj, const char *key, int def_val) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsNumber(it)) return (int)it->valuedouble;
    return def_val;
}

static uint64_t json_get_u64(const cJSON *obj, const char *key, uint64_t def_val) {
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsNumber(it) && it->valuedouble >= 0.0) return (uint64_t)it->valuedouble;
    return def_val;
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
    if (cli->wake_pipe[1] >= 0) {
        char b = 1;
        ssize_t ignored = write(cli->wake_pipe[1], &b, 1);
        (void)ignored;
    }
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

static int poll_fd(int fd, short events, int wake_fd, uint64_t deadline_ms) {
    for (;;) {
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
        if (wake_fd >= 0 && (pfds[1].revents & POLLIN)) {
            return -ECANCELED;
        }
        return 0;
    }
}

static int http_exchange(bgm4_ipc_client_t *cli, const char *method, const char *route,
                         const char *body, const char *token, int wake_fd, int timeout_ms,
                         int *out_status, char **out_body, size_t *out_len) {
    if (out_status) *out_status = 0;
    if (out_body) *out_body = NULL;
    if (out_len) *out_len = 0;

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
        int prc = poll_fd(fd, POLLOUT, wake_fd, deadline);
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
        ssize_t w = send(fd, req + sent, req_len - sent, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                int prc = poll_fd(fd, POLLOUT, wake_fd, deadline);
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
                int prc = poll_fd(fd, POLLIN, wake_fd, deadline);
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

    char *sep = strstr(resp, "\r\n\r\n");
    if (!sep) {
        free(resp);
        return -EPROTO;
    }
    int status = 0;
    if (sscanf(resp, "HTTP/%*d.%*d %d", &status) != 1 || status < 100) {
        free(resp);
        return -EPROTO;
    }
    if (out_status) *out_status = status;

    size_t hdr_len = (size_t)(sep - resp) + 4U;
    size_t rblen = total - hdr_len;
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
    memset(out, 0, sizeof(*out));
    out->schema_version = (uint32_t)json_get_u64(root, BGM4_JSON_SCHEMA_VERSION, BGM4_SCHEMA_VERSION);
    out->state_rev = json_get_u64(root, BGM4_JSON_STATE_REV, 0);
    out->queue_rev = json_get_u64(root, BGM4_JSON_QUEUE_REV, 0);
    out->status = (bgm4_status_t)json_get_int(root, BGM4_JSON_STATUS, BGM4_STATUS_STOPPED);
    out->volume = json_get_int(root, BGM4_JSON_VOLUME, 100);
    out->shuffle = json_get_bool(root, BGM4_JSON_SHUFFLE, 0);
    out->repeat = (bgm4_repeat_mode_t)json_get_int(root, BGM4_JSON_REPEAT, BGM4_REPEAT_OFF);
    out->current_index = json_get_int(root, BGM4_JSON_CURRENT_INDEX, -1);
    out->position_ms = (uint32_t)json_get_u64(root, BGM4_JSON_POSITION_MS, 0);
    out->duration_ms = (uint32_t)json_get_u64(root, BGM4_JSON_DURATION_MS, 0);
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
    pthread_mutex_lock(&cli->mu);
    need_queue = (!cli->has_queue || cli->queue_rev != st->queue_rev);
    need_config = (!cli->has_config || atomic_load(&cli->config_dirty));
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
        pthread_mutex_unlock(&cli->mu);
        free(tmp_q);
    }

    if (need_config) {
        resp = NULL;
        if (http_exchange_auth(cli, "GET", BGM4_ROUTE_CONFIG, NULL, wake_fd,
                               &status, &resp, &rlen) == 0 &&
            status == BGM4_HTTP_OK && resp) {
            bgm4_config_t *tmp_cfg = (bgm4_config_t *)calloc(1, sizeof(*tmp_cfg));
            if (tmp_cfg && parse_config_json(resp, tmp_cfg) == 0) {
                pthread_mutex_lock(&cli->mu);
                *cli->config = *tmp_cfg;
                cli->has_config = 1;
                pthread_mutex_unlock(&cli->mu);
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
    for (;;) {
        if (atomic_load(&cli->stop_requested)) return -ECANCELED;
        cli_cmd_t cmd;
        memset(&cmd, 0, sizeof(cmd));
        pthread_mutex_lock(&cli->mu);
        if (cli->cmd_count == 0) {
            pthread_mutex_unlock(&cli->mu);
            return 0;
        }
        cmd = cli->cmds[cli->cmd_tail];
        cli->cmds[cli->cmd_tail].body = NULL;
        cli->cmds[cli->cmd_tail].route[0] = '\0';
        cli->cmd_tail = (cli->cmd_tail + 1U) % CLI_CMD_RING_CAP;
        cli->cmd_count--;
        pthread_mutex_unlock(&cli->mu);

        int status = 0;
        int rc = http_exchange_auth(cli, "POST", cmd.route, cmd.body ? cmd.body : "{}",
                                    -1, &status, NULL, NULL);
        if (rc == 0 && status >= 200 && status < 300 &&
            strcmp(cmd.route, BGM4_ROUTE_CONFIG) == 0) {
            atomic_store(&cli->config_dirty, 1);
        }
        free(cmd.body);
        if (rc != 0) {
            atomic_store(&cli->connected, 0);
            return rc;
        }
    }
}

static void *ipc_client_thread(void *arg) {
    bgm4_ipc_client_t *cli = (bgm4_ipc_client_t *)arg;
    int backoff_ms = 250;
    char tok_tmp[BGM4_MAX_STR_LEN];
    reload_token(cli, tok_tmp);

    while (!atomic_load(&cli->stop_requested)) {
    /* Avoid wake_pipe cancelling in-flight HTTP calls on queued UI POSTs; pass -1 so only stop exits. */
    int cmd_rc = drain_commands(cli);
    int sync_rc = (cmd_rc == 0) ? sync_internal(cli, -1) : cmd_rc;
        if (atomic_load(&cli->stop_requested)) break;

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
    copy_str(cli->host, sizeof(cli->host), (host && host[0] != '\0') ? host : BGM4_IPC_HOST);
    cli->port = (port != 0) ? port : BGM4_IPC_PORT;
    cli->wake_pipe[0] = -1;
    cli->wake_pipe[1] = -1;
    atomic_store(&cli->connected, 0);
    atomic_store(&cli->stop_requested, 0);
    atomic_store(&cli->refresh_library_req, 0);
    atomic_store(&cli->config_dirty, 0);
    cli->state.current_index = -1;

    cli->queue = (bgm4_track_t *)calloc(BGM4_QUEUE_MAX_TRACKS, sizeof(bgm4_track_t));
    cli->library = (bgm4_track_t *)calloc(BGM4_QUEUE_MAX_TRACKS, sizeof(bgm4_track_t));
    cli->config = (bgm4_config_t *)calloc(1, sizeof(bgm4_config_t));
    if (!cli->queue || !cli->library || !cli->config || pthread_mutex_init(&cli->mu, NULL) != 0) {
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
    if (cli->thread_started) return 0;
    if (pipe(cli->wake_pipe) != 0) return -errno;
    if (set_nonblock_cloexec(cli->wake_pipe[0]) != 0 ||
        set_nonblock_cloexec(cli->wake_pipe[1]) != 0) {
        int err = -errno;
        close(cli->wake_pipe[0]);
        close(cli->wake_pipe[1]);
        cli->wake_pipe[0] = cli->wake_pipe[1] = -1;
        return err;
    }
    atomic_store(&cli->stop_requested, 0);
    int rc = bgm4_thread_spawn(&cli->thread, BGM4_DEFAULT_THREAD_STACK,
                               "bgm4_ipc_cli", ipc_client_thread, cli);
    if (rc != 0) {
        close(cli->wake_pipe[0]);
        close(cli->wake_pipe[1]);
        cli->wake_pipe[0] = cli->wake_pipe[1] = -1;
        return rc;
    }
    cli->thread_started = 1;
    return 0;
}

void ipc_client_stop(bgm4_ipc_client_t *cli) {
    if (!cli || !cli->thread_started) return;
    atomic_store(&cli->stop_requested, 1);
    wake_worker(cli);
    (void)pthread_join(cli->thread, NULL);
    cli->thread_started = 0;
    if (cli->wake_pipe[0] >= 0) {
        close(cli->wake_pipe[0]);
        cli->wake_pipe[0] = -1;
    }
    if (cli->wake_pipe[1] >= 0) {
        close(cli->wake_pipe[1]);
        cli->wake_pipe[1] = -1;
    }
}

void ipc_client_destroy(bgm4_ipc_client_t *cli) {
    if (!cli) return;
    ipc_client_stop(cli);
    for (uint32_t i = 0; i < CLI_CMD_RING_CAP; i++) {
        free(cli->cmds[i].body);
    }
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

int ipc_client_post_action(bgm4_ipc_client_t *cli, const char *route, const char *json_body) {
    if (!cli || !route || route[0] != '/') return -EINVAL;
    const char *src = json_body ? json_body : "{}";
    size_t blen = strlen(src);
    if (blen > BGM4_IPC_MAX_BODY_BYTES) return -EFBIG;
    char *copy = (char *)malloc(blen + 1U);
    if (!copy) return -ENOMEM;
    memcpy(copy, src, blen + 1U);

    pthread_mutex_lock(&cli->mu);
    if (cli->cmd_count >= CLI_CMD_RING_CAP) {
        pthread_mutex_unlock(&cli->mu);
        free(copy);
        return -ENOSPC;
    }
    cli_cmd_t *slot = &cli->cmds[cli->cmd_head];
    copy_str(slot->route, sizeof(slot->route), route);
    slot->body = copy;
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
    return sync_internal(cli, -1);
}

int ipc_client_post_sync(bgm4_ipc_client_t *cli, const char *route, const char *json_body,
                         int *out_http_code) {
    if (!cli || !route || route[0] != '/') return -EINVAL;
    int status = 0;
    int rc = http_exchange_auth(cli, "POST", route, json_body ? json_body : "{}",
                                -1, &status, NULL, NULL);
    if (out_http_code) *out_http_code = status;
    if (rc != 0) return rc;
    if (status >= 200 && status < 300) {
        if (strcmp(route, BGM4_ROUTE_CONFIG) == 0) {
            atomic_store(&cli->config_dirty, 1);
        }
        return 0;
    }
    if (status == BGM4_HTTP_UNAUTHORIZED || status == BGM4_HTTP_FORBIDDEN) return -EACCES;
    if (status == BGM4_HTTP_BAD_REQUEST) return -EINVAL;
    return -EIO;
}
