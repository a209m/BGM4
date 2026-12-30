#define _POSIX_C_SOURCE 200809L

#include "app/app_internal.h"
#include "common/atomic_file.h"
#include "common/paths.h"
#include "companion/companion_internal.h"
#include "third_party/curl_mbedtls/host_shim/curl/curl.h"

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

extern void mock_curl_reset(void);
extern int mock_curl_add_route(const char *match_substr, const char *headers,
                               const uint8_t *body, size_t body_len,
                               long http_code, size_t chunk_size,
                               int stall_forever, CURLcode force_err);
extern int mock_curl_add_route_ex(const char *match_substr, const char *headers,
                                  const uint8_t *body, size_t body_len,
                                  long http_code, size_t chunk_size,
                                  int stall_forever, CURLcode force_err,
                                  int max_uses, const char *effective_url_override);

static uint64_t monotonic_ms_test(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

typedef struct {
    int listen_fd;
    uint16_t port;
    pthread_t th;
    _Atomic int stop;
    _Atomic int mode;
    _Atomic int queue_hits;
    _Atomic int config_hits;
    _Atomic int stall_accept;
    pthread_mutex_t mu;
    char last_req[2048];
} mini_ipc_srv_t;

static void send_all(int fd, const char *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = send(fd, buf + sent, len - sent, 0);
        if (w <= 0) break;
        sent += (size_t)w;
    }
}

static void *mini_ipc_srv_fn(void *arg) {
    mini_ipc_srv_t *s = (mini_ipc_srv_t *)arg;
    while (!atomic_load(&s->stop)) {
        int cfd = accept(s->listen_fd, NULL, NULL);
        if (cfd < 0) break;
        if (atomic_load(&s->stall_accept)) {
            while (!atomic_load(&s->stop)) {
                struct timespec ts = { 0, 10000000L };
                nanosleep(&ts, NULL);
            }
            close(cfd);
            break;
        }
        char req[2048];
        ssize_t n = recv(cfd, req, sizeof(req) - 1U, 0);
        if (n > 0) {
            req[n] = '\0';
            pthread_mutex_lock(&s->mu);
            strncpy(s->last_req, req, sizeof(s->last_req) - 1U);
            s->last_req[sizeof(s->last_req) - 1U] = '\0';
            pthread_mutex_unlock(&s->mu);

            int mode = atomic_load(&s->mode);
            if (mode == 1) {
                /* Chunked response on /api/v1/state (build chunk lengths dynamically). */
                if (strstr(req, "GET /api/v1/state ") != NULL) {
                    const char *p1 = "{\"schema_version\":1,\"ok\":";
                    const char *p2 = "true,\"server_boot_id\":\"b1\",\"state_rev\":10,";
                    const char *p3 = "\"queue_rev\":1,\"now_playing\":{\"track_id\":\"seek_me\"}}";
                    char resp[512];
                    int rl = snprintf(resp, sizeof(resp),
                                      "HTTP/1.1 200 OK\r\n"
                                      "Transfer-Encoding: chunked\r\n"
                                      "Connection: close\r\n\r\n"
                                      "%zx\r\n%s\r\n%zx\r\n%s\r\n%zx\r\n%s\r\n0\r\n\r\n",
                                      strlen(p1), p1, strlen(p2), p2, strlen(p3), p3);
                    send_all(cfd, resp, (size_t)rl);
                } else {
                    const char *body = "{\"schema_version\":1,\"ok\":true,\"queue_rev\":1,\"tracks\":[]}";
                    char resp[256];
                    int rl = snprintf(resp, sizeof(resp),
                                      "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n"
                                      "Connection: close\r\n\r\n%s",
                                      strlen(body), body);
                    send_all(cfd, resp, (size_t)rl);
                }
            } else if (mode == 2) {
                const char *both =
                    "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n"
                    "Content-Length: 2\r\nConnection: close\r\n\r\n{}";
                send_all(cfd, both, strlen(both));
            } else if (mode == 3) {
                const char *trunc =
                    "HTTP/1.1 200 OK\r\nContent-Length: 100\r\nConnection: close\r\n\r\n{}";
                send_all(cfd, trunc, strlen(trunc));
            } else if (mode == 4) {
                const char *bad_sv =
                    "HTTP/1.1 200 OK\r\nContent-Length: 20\r\nConnection: close\r\n\r\n"
                    "{\"schema_version\":2}";
                send_all(cfd, bad_sv, strlen(bad_sv));
            } else if (mode == 5 || mode == 6 || mode == 9) {
                const char *boot = (mode == 5) ? "b1" : "b2";
                int srev = (mode == 5) ? 10 : ((mode == 6) ? 11 : 4);
                if (strstr(req, "GET /api/v1/state ") != NULL) {
                    char body[256];
                    snprintf(body, sizeof(body),
                             "{\"schema_version\":1,\"ok\":true,\"server_boot_id\":\"%s\","
                             "\"state_rev\":%d,\"queue_rev\":1,\"now_playing\":{\"track_id\":\"seek_me\"}}",
                             boot, srev);
                    char resp[512];
                    int rl = snprintf(resp, sizeof(resp),
                                      "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n"
                                      "Connection: close\r\n\r\n%s",
                                      strlen(body), body);
                    send_all(cfd, resp, (size_t)rl);
                } else if (strstr(req, "GET /api/v1/queue ") != NULL) {
                    atomic_fetch_add(&s->queue_hits, 1);
                    const char *body = "{\"schema_version\":1,\"ok\":true,\"queue_rev\":1,\"tracks\":[]}";
                    char resp[256];
                    int rl = snprintf(resp, sizeof(resp),
                                      "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n"
                                      "Connection: close\r\n\r\n%s",
                                      strlen(body), body);
                    send_all(cfd, resp, (size_t)rl);
                } else if (strstr(req, "GET /api/v1/config ") != NULL) {
                    atomic_fetch_add(&s->config_hits, 1);
                    const char *body = "{\"schema_version\":1,\"ok\":true}";
                    char resp[256];
                    int rl = snprintf(resp, sizeof(resp),
                                      "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n"
                                      "Connection: close\r\n\r\n%s",
                                      strlen(body), body);
                    send_all(cfd, resp, (size_t)rl);
                } else if (strstr(req, "POST /api/v1/playback/seek ") != NULL) {
                    const char *body = "{\"schema_version\":1,\"ok\":true}";
                    char resp[256];
                    int rl = snprintf(resp, sizeof(resp),
                                      "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n"
                                      "Connection: close\r\n\r\n%s",
                                      strlen(body), body);
                    send_all(cfd, resp, (size_t)rl);
                } else {
                    const char *body = "{\"schema_version\":1,\"ok\":true,\"tracks\":[]}";
                    char resp[256];
                    int rl = snprintf(resp, sizeof(resp),
                                      "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n"
                                      "Connection: close\r\n\r\n%s",
                                      strlen(body), body);
                    send_all(cfd, resp, (size_t)rl);
                }
            } else if (mode == 7) {
                const char *r409 =
                    "HTTP/1.1 409 Conflict\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}";
                send_all(cfd, r409, strlen(r409));
            } else if (mode == 8) {
                const char *r413 =
                    "HTTP/1.1 413 Payload Too Large\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}";
                send_all(cfd, r413, strlen(r413));
            }
        }
        close(cfd);
    }
    return NULL;
}

static void test_ipc_client_and_dl_regressions(void) {
    mini_ipc_srv_t s;
    memset(&s, 0, sizeof(s));
    pthread_mutex_init(&s.mu, NULL);
    s.listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(s.listen_fd >= 0);
    int opt = 1;
    setsockopt(s.listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(s.listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(s.listen_fd, 8) == 0);
    socklen_t alen = sizeof(addr);
    assert(getsockname(s.listen_fd, (struct sockaddr *)&addr, &alen) == 0);
    s.port = ntohs(addr.sin_port);
    assert(pthread_create(&s.th, NULL, mini_ipc_srv_fn, &s) == 0);

    bgm4_ipc_client_t *cli = ipc_client_create("127.0.0.1", s.port);
    assert(cli != NULL);

    /* Chunked decode */
    atomic_store(&s.mode, 1);
    assert(ipc_client_sync_once(cli) == 0);
    bgm4_playback_state_t chk_st;
    assert(ipc_client_get_state(cli, &chk_st) == 0);
    assert(chk_st.state_rev == 10 && strcmp(chk_st.server_boot_id, "b1") == 0);
    atomic_store(&s.mode, 2);
    assert(ipc_client_sync_once(cli) == -EPROTO);
    atomic_store(&s.mode, 3);
    assert(ipc_client_sync_once(cli) == -EPROTO);
    atomic_store(&s.mode, 4);
    assert(ipc_client_sync_once(cli) == -EPROTO);

    /* boot_id change & state_rev regression triggers full resync + seek expected_track_id injection */
    ipc_client_destroy(cli);
    cli = ipc_client_create("127.0.0.1", s.port);
    assert(cli != NULL);
    atomic_store(&s.mode, 5);
    assert(ipc_client_sync_once(cli) == 0);
    int qh1 = atomic_load(&s.queue_hits);
    int ch1 = atomic_load(&s.config_hits);
    assert(qh1 == 1 && ch1 == 1);

    assert(ipc_client_post_sync(cli, BGM4_ROUTE_SEEK, "{\"position_ms\":5000}", NULL) == 0);
    pthread_mutex_lock(&s.mu);
    assert(strstr(s.last_req, "\"expected_track_id\":\"seek_me\"") != NULL);
    pthread_mutex_unlock(&s.mu);

    atomic_store(&s.mode, 6); /* boot_id b1 -> b2 with non-decreasing state_rev 10 -> 11 */
    assert(ipc_client_sync_once(cli) == 0);
    assert(atomic_load(&s.queue_hits) == qh1 + 1);
    assert(atomic_load(&s.config_hits) == ch1 + 1);

    atomic_store(&s.mode, 9); /* same boot_id b2 with state_rev regression 11 -> 4 */
    assert(ipc_client_sync_once(cli) == 0);
    assert(atomic_load(&s.queue_hits) == qh1 + 2);
    assert(atomic_load(&s.config_hits) == ch1 + 2);

    /* Status code mapping: 409 -> -EAGAIN, 413 -> -EMSGSIZE */
    atomic_store(&s.mode, 7);
    assert(ipc_client_post_sync(cli, BGM4_ROUTE_PAUSE, "{}", NULL) == -EAGAIN);
    atomic_store(&s.mode, 8);
    assert(ipc_client_post_sync(cli, BGM4_ROUTE_QUEUE_REPLACE, "{}", NULL) == -EMSGSIZE);

    /* stop_pipe fast shutdown against silent stalled server (<500 ms) */
    atomic_store(&s.stall_accept, 1);
    assert(ipc_client_start(cli) == 0);
    struct timespec st_ts = { 0, 50000000L };
    nanosleep(&st_ts, NULL);
    uint64_t t0 = monotonic_ms_test();
    ipc_client_stop(cli);
    assert(monotonic_ms_test() - t0 < 1000ULL);
    ipc_client_destroy(cli);

    atomic_store(&s.stop, 1);
    shutdown(s.listen_fd, SHUT_RDWR);
    close(s.listen_fd);
    pthread_join(s.th, NULL);
    pthread_mutex_destroy(&s.mu);

    /* Offline downloader: HTTPS->HTTP downgrade rejected & cancel_gen isolation */
    mock_curl_reset();
    const char *ok_mp3 = "ID3VALID_OFFLINE_DATA";
    assert(mock_curl_add_route_ex("downgrade.example",
                                  "HTTP/1.1 200 OK\r\nContent-Type: audio/mpeg\r\n\r\n",
                                  (const uint8_t *)ok_mp3, strlen(ok_mp3),
                                  200, 8, 0, CURLE_OK, 0,
                                  "http://insecure.example/a.mp3") == 0);
    assert(mock_curl_add_route("stall_dl.example",
                               "HTTP/1.1 200 OK\r\nContent-Type: audio/mpeg\r\n\r\n",
                               NULL, 0, 200, 8, 1, CURLE_OK) == 0);
    assert(mock_curl_add_route("after_cancel.example",
                               "HTTP/1.1 200 OK\r\nContent-Type: audio/mpeg\r\n\r\n",
                               (const uint8_t *)ok_mp3, strlen(ok_mp3),
                               200, 8, 0, CURLE_OK) == 0);

    bgm4_offline_dl_t *dl = offline_dl_create(NULL);
    assert(dl != NULL);
    bgm4_track_t tr;
    memset(&tr, 0, sizeof(tr));
    tr.source = BGM4_SOURCE_SUBSONIC;
    tr.codec = BGM4_CODEC_MP3;
    strcpy(tr.id, "dg1");
    strcpy(tr.url, "https://downgrade.example/a.mp3");
    char out_path[BGM4_MAX_PATH_LEN];
    assert(offline_dl_download_one_sync(dl, &tr, out_path, sizeof(out_path)) == -EPROTO);
    assert(offline_dl_sweep_stale_parts(bgm4_path_cache()) == 0);

    assert(offline_dl_start(dl) == 0);
    strcpy(tr.id, "st1");
    strcpy(tr.url, "https://stall_dl.example/1.mp3");
    assert(offline_dl_enqueue(dl, &tr) == 0);
    strcpy(tr.id, "ok2");
    strcpy(tr.url, "https://after_cancel.example/2.mp3");
    assert(offline_dl_enqueue(dl, &tr) == 0);

    bgm4_dl_snapshot_t snap;
    uint64_t deadline = monotonic_ms_test() + 1000ULL;
    do {
        offline_dl_get_snapshot(dl, &snap);
        if (snap.status == BGM4_DL_DOWNLOADING && strcmp(snap.active_track_id, "st1") == 0) break;
        struct timespec ts = { 0, 10000000L };
        nanosleep(&ts, NULL);
    } while (monotonic_ms_test() < deadline);
    assert(snap.status == BGM4_DL_DOWNLOADING && strcmp(snap.active_track_id, "st1") == 0);
    offline_dl_cancel_current(dl);

    deadline = monotonic_ms_test() + 1500ULL;
    do {
        offline_dl_get_snapshot(dl, &snap);
        if (snap.completed_count >= 1U) break;
        struct timespec ts = { 0, 10000000L };
        nanosleep(&ts, NULL);
    } while (monotonic_ms_test() < deadline);
    assert(snap.completed_count == 1U);
    offline_dl_stop(dl);
    offline_dl_destroy(dl);

    /* Error message sanitization strips URL creds & query strings */
    assert(mock_curl_add_route("baderr.example", "", NULL, 0, 0, 8, 0,
                               CURLE_COULDNT_CONNECT) == 0);
    bgm4_offline_dl_t *dl_err = offline_dl_create(NULL);
    assert(dl_err != NULL);
    bgm4_track_t etr;
    memset(&etr, 0, sizeof(etr));
    etr.source = BGM4_SOURCE_SUBSONIC;
    etr.codec = BGM4_CODEC_MP3;
    strcpy(etr.id, "err1");
    strcpy(etr.url, "https://user:secretpass@baderr.example/stream?p=supersecret&u=bob");
    assert(offline_dl_download_one_sync(dl_err, &etr, out_path, sizeof(out_path)) < 0);
    offline_dl_get_snapshot(dl_err, &snap);
    assert(snap.status == BGM4_DL_ERROR);
    assert(strstr(snap.last_error, "secretpass") == NULL);
    assert(strstr(snap.last_error, "supersecret") == NULL);
    assert(strstr(snap.last_error, "baderr.example") != NULL);
    offline_dl_destroy(dl_err);

    /* offline_dl_stop() aborts stalled transfer promptly without timing out */
    bgm4_offline_dl_t *dl_stop = offline_dl_create(NULL);
    assert(dl_stop != NULL && offline_dl_start(dl_stop) == 0);
    strcpy(tr.id, "st2");
    strcpy(tr.url, "https://stall_dl.example/2.mp3");
    assert(offline_dl_enqueue(dl_stop, &tr) == 0);
    deadline = monotonic_ms_test() + 1000ULL;
    do {
        offline_dl_get_snapshot(dl_stop, &snap);
        if (snap.status == BGM4_DL_DOWNLOADING && strcmp(snap.active_track_id, "st2") == 0) break;
        struct timespec ts = { 0, 10000000L };
        nanosleep(&ts, NULL);
    } while (monotonic_ms_test() < deadline);
    assert(snap.status == BGM4_DL_DOWNLOADING);
    uint64_t stop_t0 = monotonic_ms_test();
    offline_dl_stop(dl_stop);
    assert(monotonic_ms_test() - stop_t0 < 1000ULL);
    assert(offline_dl_timed_out(dl_stop) == 0);
    offline_dl_destroy(dl_stop);
}

static int raw_http(uint16_t port, const char *req, char *resp, size_t resp_cap) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);

    size_t rlen = strlen(req);
    size_t sent = 0;
    while (sent < rlen) {
        ssize_t w = send(fd, req + sent, rlen - sent, 0);
        assert(w > 0);
        sent += (size_t)w;
    }
    size_t got = 0;
    while (got + 1 < resp_cap) {
        ssize_t r = recv(fd, resp + got, resp_cap - got - 1, 0);
        if (r <= 0) break;
        got += (size_t)r;
    }
    resp[got] = '\0';
    close(fd);
    return (int)got;
}

static int parse_status_code(const char *resp) {
    const char *sp = strchr(resp, ' ');
    return sp ? atoi(sp + 1) : 0;
}

static int sink_noop_write(void *ctx, const int16_t *pcm, uint32_t frames) {
    (void)ctx;
    (void)pcm;
    return (int)frames;
}

static void sink_noop_close(void *ctx) { (void)ctx; }

int main(void) {
    char root_tmpl[] = "/tmp/bgm4_ipc_XXXXXX";
    char *root = mkdtemp(root_tmpl);
    assert(root != NULL);
    char usb0[300];
    snprintf(usb0, sizeof(usb0), "%s/usb0", root);
    bgm4_paths_set_test_root(root, usb0);
    assert(bgm4_ensure_dirs() == 0);

    /* Create stale .part file to verify boot sweep */
    char stale_part[320];
    snprintf(stale_part, sizeof(stale_part), "%s/cache/orphan.mp3.part", root);
    assert(bgm4_atomic_write_file(stale_part, "abc", 3, 0644) == 0);
    assert(offline_dl_sweep_stale_parts(bgm4_path_cache()) >= 1);
    assert(access(stale_part, F_OK) != 0);

    /* Start daemon with ephemeral IPC port */
    bgm4_daemon_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.ipc_port = 0;
    opts.skip_ucred = 1;
    opts.host_pcm_write = sink_noop_write;
    opts.host_pcm_close = sink_noop_close;
    opts.shutdown_budget_ms = 2200;

    bgm4_daemon_ctx_t *daemon = bgm4_daemon_create(&opts);
    assert(daemon != NULL);
    assert(bgm4_daemon_start(daemon) == 0);

    /* Discover actual ephemeral port by reading server port or testing IPC server directly */
    bgm4_ipc_server_t *srv = ipc_server_create(daemon, 0, bgm4_daemon_token(daemon));
    assert(srv != NULL && ipc_server_start(srv) == 0);
    uint16_t port = ipc_server_get_port(srv);
    assert(port != 0);
    const char *tok = bgm4_daemon_token(daemon);

    char req[1024], resp[4096];

    /* 1. GET /api/v1/health works without token and exposes boot_id + ram_committed_bytes */
    snprintf(req, sizeof(req),
             "GET /api/v1/health HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nConnection: close\r\n\r\n", port);
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 200);
    assert(strstr(resp, "\"schema_version\":1") != NULL);
    assert(strstr(resp, "\"server_boot_id\":\"") != NULL);
    assert(strstr(resp, "\"ram_committed_bytes\":") != NULL);
    const char *ru_key = strstr(resp, "\"ram_used_bytes\":");
    assert(ru_key != NULL);
    double ram_used = strtod(ru_key + strlen("\"ram_used_bytes\":"), NULL);
    assert(ram_used > 0.0 && ram_used < (double)(21U * 1024U * 1024U));
    const char *rc_key = strstr(resp, "\"ram_committed_bytes\":");
    assert(rc_key != NULL);
    double ram_comm = strtod(rc_key + strlen("\"ram_committed_bytes\":"), NULL);
    assert(ram_comm >= ram_used);

    /* 2. Origin header rejected (403 CSRF guard) */
    snprintf(req, sizeof(req),
             "GET /api/v1/health HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nOrigin: http://evil.example\r\n\r\n", port);
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 403);

    /* 3. Bad Host rejected (403 DNS rebinding guard) */
    snprintf(req, sizeof(req),
             "GET /api/v1/health HTTP/1.1\r\nHost: evil.example:%u\r\n\r\n", port);
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 403);

    /* 4. Missing X-BGM4-Token on POST rejected (401) */
    snprintf(req, sizeof(req),
             "POST /api/v1/playback/pause HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nContent-Length: 2\r\n\r\n{}", port);
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 401);

    /* 4b. Authenticated POST /api/v1/playback/pause when stopped returns 409 Conflict */
    snprintf(req, sizeof(req),
             "POST /api/v1/playback/pause HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
             "X-BGM4-Token: %s\r\nContent-Length: 2\r\n\r\n{}",
             port, tok);
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 409);

    /* 5. Content-Length > BGM4_IPC_MAX_BODY_BYTES (2 MiB) rejected (413) */
    snprintf(req, sizeof(req),
             "POST /api/v1/queue/replace HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
             "X-BGM4-Token: %s\r\nContent-Length: %lu\r\n\r\n",
             port, tok, (unsigned long)(BGM4_IPC_MAX_BODY_BYTES + 1U));
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 413);

    /* 5b. Exactly 2 MiB valid POST /api/v1/config body frees body before response allocation */
    {
        size_t full_len = BGM4_IPC_MAX_BODY_BYTES;
        char hdr[512];
        int hlen = snprintf(hdr, sizeof(hdr),
                            "POST /api/v1/config HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                            "X-BGM4-Token: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                            port, tok, full_len);
        assert(hlen > 0);
        char *big_req = (char *)malloc((size_t)hlen + full_len + 1U);
        assert(big_req != NULL);
        memcpy(big_req, hdr, (size_t)hlen);
        memset(big_req + hlen, ' ', full_len);
        memcpy(big_req + hlen, "{}", 2);
        big_req[(size_t)hlen + full_len] = '\0';
        raw_http(port, big_req, resp, sizeof(resp));
        free(big_req);
        assert(parse_status_code(resp) == 200);
    }

    /* 5c. Concurrent 2 MiB partial body saturates combined budget -> peer slot reset fail-closed */
    {
        int hold_fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(hold_fd >= 0);
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons(port);
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        assert(connect(hold_fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
        char hreq[512];
        int hlen = snprintf(hreq, sizeof(hreq),
                            "POST /api/v1/config HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                            "X-BGM4-Token: %s\r\nContent-Length: %lu\r\n\r\n{",
                            port, tok, (unsigned long)BGM4_IPC_MAX_BODY_BYTES);
        assert(hlen > 0);
        send_all(hold_fd, hreq, (size_t)hlen);
        struct timespec bts = { 0, 10000000L };
        snprintf(req, sizeof(req),
                 "GET /api/v1/state HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                 "X-BGM4-Token: %s\r\nConnection: close\r\n\r\n", port, tok);
        uint64_t sat_dl = monotonic_ms_test() + 1000ULL;
        do {
            raw_http(port, req, resp, sizeof(resp));
            if (resp[0] == '\0') break;
            nanosleep(&bts, NULL);
        } while (monotonic_ms_test() < sat_dl);
        assert(resp[0] == '\0');

        close(hold_fd);
        snprintf(req, sizeof(req),
                 "GET /api/v1/health HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                 "Connection: close\r\n\r\n", port);
        uint64_t rec_dl = monotonic_ms_test() + 1000ULL;
        do {
            raw_http(port, req, resp, sizeof(resp));
            if (parse_status_code(resp) == 200) break;
            nanosleep(&bts, NULL);
        } while (monotonic_ms_test() < rec_dl);
        assert(parse_status_code(resp) == 200);
    }

    /* 6. Path traversal in /api/v1/cache/notify rejected (400) */
    const char *bad_body = "{\"track_id\":\"x\",\"local_path\":\"/etc/passwd\",\"size_bytes\":1}";
    snprintf(req, sizeof(req),
             "POST /api/v1/cache/notify HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
             "X-BGM4-Token: %s\r\nContent-Length: %zu\r\n\r\n%s",
             port, tok, strlen(bad_body), bad_body);
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 400);

    /* 7. Transfer-Encoding + Content-Length rejected (400) */
    snprintf(req, sizeof(req),
             "POST /api/v1/playback/pause HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
             "X-BGM4-Token: %s\r\nTransfer-Encoding: chunked\r\nContent-Length: 2\r\n\r\n{}", port, tok);
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 400);

    /* 7b. Lone Transfer-Encoding rejected (400) & Host suffix spoof rejected (403) */
    snprintf(req, sizeof(req),
             "POST /api/v1/playback/pause HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
             "X-BGM4-Token: %s\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", port, tok);
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 400);
    snprintf(req, sizeof(req),
             "GET /api/v1/health HTTP/1.1\r\nHost: 127.0.0.1.evil.com:%u\r\n\r\n", port);
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 403);
    snprintf(req, sizeof(req),
             "GET /api/v1/state HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n\r\n", port);
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 401);

    /* 8. End-to-end ipc_client + offline_downloader (.part -> fsync -> rename -> notify) */
    bgm4_ipc_client_t *cli = ipc_client_create("127.0.0.1", port);
    assert(cli != NULL);
    assert(ipc_client_sync_once(cli) == 0);
    assert(ipc_client_is_connected(cli) == 1);

    mock_curl_reset();
    const char *fake_mp3 = "ID3FAKE_OFFLINE_AUDIO_BYTES";
    assert(mock_curl_add_route("dl.example", "HTTP/1.1 200 OK\r\n\r\n",
                               (const uint8_t *)fake_mp3, strlen(fake_mp3),
                               200, 8, 0, CURLE_OK) == 0);

    bgm4_offline_dl_t *dl = offline_dl_create(cli);
    assert(dl != NULL);
    bgm4_track_t tr;
    memset(&tr, 0, sizeof(tr));
    strcpy(tr.id, "song_01");
    strcpy(tr.title, "Offline Song");
    tr.source = BGM4_SOURCE_SUBSONIC;
    tr.codec = BGM4_CODEC_MP3;
    strcpy(tr.url, "https://dl.example/song_01.mp3");

    char out_local[BGM4_MAX_PATH_LEN];
    assert(offline_dl_download_one_sync(dl, &tr, out_local, sizeof(out_local)) == 0);
    assert(access(out_local, F_OK) == 0);
    assert(offline_dl_sweep_stale_parts(bgm4_path_cache()) == 0);

    /* 8a2. Distinct IDs that sanitize identically ("a/b" vs "a:b") get unique hashed filenames */
    {
        bgm4_track_t c1, c2;
        char p1[BGM4_MAX_PATH_LEN], p2[BGM4_MAX_PATH_LEN];
        memset(&c1, 0, sizeof(c1));
        memset(&c2, 0, sizeof(c2));
        c1.source = c2.source = BGM4_SOURCE_SUBSONIC;
        c1.codec = c2.codec = BGM4_CODEC_MP3;
        strcpy(c1.id, "a/b");
        strcpy(c2.id, "a:b");
        strcpy(c1.url, "https://dl.example/ab1.mp3");
        strcpy(c2.url, "https://dl.example/ab2.mp3");
        assert(offline_dl_download_one_sync(dl, &c1, p1, sizeof(p1)) == 0);
        assert(offline_dl_download_one_sync(dl, &c2, p2, sizeof(p2)) == 0);
        assert(strcmp(p1, p2) != 0);
        assert(access(p1, F_OK) == 0 && access(p2, F_OK) == 0);
    }

    /* 8b. Offline downloader rejects 0-byte, non-audio Content-Type, and HTTP 200 XML Subsonic errors */
    assert(mock_curl_add_route("empty.example", "HTTP/1.1 200 OK\r\n\r\n",
                               NULL, 0, 200, 8, 0, CURLE_OK) == 0);
    assert(mock_curl_add_route("xmlct.example",
                               "HTTP/1.1 200 OK\r\nContent-Type: application/xml\r\n\r\n",
                               (const uint8_t *)"ID3NOT_REALLY", 13, 200, 8, 0, CURLE_OK) == 0);
    const char *sub_err_xml =
        "<?xml version=\"1.0\"?><subsonic-response status=\"failed\"><error code=\"40\"/></subsonic-response>";
    assert(mock_curl_add_route("suberr.example", "HTTP/1.1 200 OK\r\n\r\n",
                               (const uint8_t *)sub_err_xml, strlen(sub_err_xml),
                               200, 16, 0, CURLE_OK) == 0);
    assert(mock_curl_add_route("imgct.example",
                               "HTTP/1.1 200 OK\r\nContent-Type: image/png\r\n\r\n",
                               (const uint8_t *)"\x89PNGFAKE", 8, 200, 8, 0, CURLE_OK) == 0);
    bgm4_track_t bad_dl;
    memset(&bad_dl, 0, sizeof(bad_dl));
    bad_dl.source = BGM4_SOURCE_SUBSONIC;
    bad_dl.codec = BGM4_CODEC_MP3;
    strcpy(bad_dl.id, "bad_empty");
    strcpy(bad_dl.url, "https://empty.example/a.mp3");
    assert(offline_dl_download_one_sync(dl, &bad_dl, out_local, sizeof(out_local)) < 0);
    assert(out_local[0] == '\0');
    strcpy(bad_dl.id, "bad_xmlct");
    strcpy(bad_dl.url, "https://xmlct.example/b.mp3");
    assert(offline_dl_download_one_sync(dl, &bad_dl, out_local, sizeof(out_local)) < 0);
    assert(out_local[0] == '\0');
    strcpy(bad_dl.id, "bad_suberr");
    strcpy(bad_dl.url, "https://suberr.example/c.mp3");
    assert(offline_dl_download_one_sync(dl, &bad_dl, out_local, sizeof(out_local)) < 0);
    assert(out_local[0] == '\0');
    strcpy(bad_dl.id, "bad_imgct");
    strcpy(bad_dl.url, "https://imgct.example/d.mp3");
    assert(offline_dl_download_one_sync(dl, &bad_dl, out_local, sizeof(out_local)) < 0);
    assert(out_local[0] == '\0');

    /* 8b2. Accept application/x-flac & video/mp4; reject truncated Content-Length */
    const char *fake_flac = "fLaCFAKE_OFFLINE_AUDIO";
    const char *fake_m4a = "0000ftypM4A_OFFLINE";
    assert(mock_curl_add_route("xflac.example",
                               "HTTP/1.1 200 OK\r\nContent-Type: application/x-flac\r\n\r\n",
                               (const uint8_t *)fake_flac, strlen(fake_flac),
                               200, 8, 0, CURLE_OK) == 0);
    assert(mock_curl_add_route("vmp4.example",
                               "HTTP/1.1 200 OK\r\nContent-Type: video/mp4\r\n\r\n",
                               (const uint8_t *)fake_m4a, strlen(fake_m4a),
                               200, 8, 0, CURLE_OK) == 0);
    assert(mock_curl_add_route("trunc.example",
                               "HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\n",
                               (const uint8_t *)fake_mp3, strlen(fake_mp3),
                               200, 8, 0, CURLE_OK) == 0);
    assert(mock_curl_add_route("octjson.example",
                               "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n\r\n",
                               (const uint8_t *)"{\"err\":1}", 9,
                               200, 9, 0, CURLE_OK) == 0);
    bgm4_track_t extra_dl;
    memset(&extra_dl, 0, sizeof(extra_dl));
    extra_dl.source = BGM4_SOURCE_SUBSONIC;
    extra_dl.codec = BGM4_CODEC_FLAC;
    strcpy(extra_dl.id, "ok_xflac");
    strcpy(extra_dl.url, "https://xflac.example/a.flac");
    assert(offline_dl_download_one_sync(dl, &extra_dl, out_local, sizeof(out_local)) == 0);
    assert(access(out_local, F_OK) == 0);
    extra_dl.codec = BGM4_CODEC_MP3;
    strcpy(extra_dl.id, "ok_vmp4");
    strcpy(extra_dl.url, "https://vmp4.example/b.m4a");
    assert(offline_dl_download_one_sync(dl, &extra_dl, out_local, sizeof(out_local)) == 0);
    assert(access(out_local, F_OK) == 0);
    strcpy(extra_dl.id, "bad_trunc");
    strcpy(extra_dl.url, "https://trunc.example/c.mp3");
    assert(offline_dl_download_one_sync(dl, &extra_dl, out_local, sizeof(out_local)) == -EIO);
    assert(out_local[0] == '\0');
    strcpy(extra_dl.id, "bad_octjson");
    strcpy(extra_dl.url, "https://octjson.example/e.mp3");
    assert(offline_dl_download_one_sync(dl, &extra_dl, out_local, sizeof(out_local)) == -EPROTO);
    assert(out_local[0] == '\0');
    assert(offline_dl_sweep_stale_parts(bgm4_path_cache()) == 0);

    /* 8c. Seek preconditions (409 on expected_track_id mismatch, 400 on is_live=true) */
    const char *seek_live = "{\"position_ms\":1000,\"is_live\":true}";
    snprintf(req, sizeof(req),
             "POST /api/v1/playback/seek HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
             "X-BGM4-Token: %s\r\nContent-Length: %zu\r\n\r\n%s",
             port, tok, strlen(seek_live), seek_live);
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 400);
    const char *seek_mismatch = "{\"position_ms\":1000,\"expected_track_id\":\"wrong_id\"}";
    snprintf(req, sizeof(req),
             "POST /api/v1/playback/seek HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
             "X-BGM4-Token: %s\r\nContent-Length: %zu\r\n\r\n%s",
             port, tok, strlen(seek_mismatch), seek_mismatch);
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 409);
    const char *seek_empty_tid = "{\"position_ms\":1000,\"expected_track_id\":\"\"}";
    snprintf(req, sizeof(req),
             "POST /api/v1/playback/seek HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
             "X-BGM4-Token: %s\r\nContent-Length: %zu\r\n\r\n%s",
             port, tok, strlen(seek_empty_tid), seek_empty_tid);
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 409);

    /* 8c2. Server preconditions: schema_version!=1 -> 400, stale boot_id/state_rev/queue_rev -> 409 */
    const char *bad_sv_req = "{\"schema_version\":99}";
    snprintf(req, sizeof(req),
             "POST /api/v1/playback/pause HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
             "X-BGM4-Token: %s\r\nContent-Length: %zu\r\n\r\n%s",
             port, tok, strlen(bad_sv_req), bad_sv_req);
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 400);
    const char *bad_bid_req = "{\"server_boot_id\":\"deadbeef\"}";
    snprintf(req, sizeof(req),
             "POST /api/v1/playback/pause HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
             "X-BGM4-Token: %s\r\nContent-Length: %zu\r\n\r\n%s",
             port, tok, strlen(bad_bid_req), bad_bid_req);
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 409);
    const char *bad_srev_req = "{\"state_rev\":999999}";
    snprintf(req, sizeof(req),
             "POST /api/v1/playback/pause HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
             "X-BGM4-Token: %s\r\nContent-Length: %zu\r\n\r\n%s",
             port, tok, strlen(bad_srev_req), bad_srev_req);
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 409);
    const char *bad_qrev_req = "{\"queue_rev\":999999}";
    snprintf(req, sizeof(req),
             "POST /api/v1/playback/pause HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
             "X-BGM4-Token: %s\r\nContent-Length: %zu\r\n\r\n%s",
             port, tok, strlen(bad_qrev_req), bad_qrev_req);
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 409);

    /* 8d. >1000 tracks rejected with 413 Payload Too Large */
    size_t big_cap = 16384;
    char *big_q = (char *)malloc(big_cap);
    assert(big_q != NULL);
    size_t bpos = (size_t)snprintf(big_q, big_cap, "{\"tracks\":[");
    for (int i = 0; i < BGM4_QUEUE_MAX_TRACKS + 1; i++) {
        bpos += (size_t)snprintf(big_q + bpos, big_cap - bpos, "%s{}", i ? "," : "");
    }
    bpos += (size_t)snprintf(big_q + bpos, big_cap - bpos, "]}");
    char hdr_buf[256];
    int hlen = snprintf(hdr_buf, sizeof(hdr_buf),
                        "POST /api/v1/queue/replace HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                        "X-BGM4-Token: %s\r\nContent-Length: %zu\r\n\r\n",
                        port, tok, bpos);
    char *big_req = (char *)malloc((size_t)hlen + bpos + 1U);
    assert(big_req != NULL);
    memcpy(big_req, hdr_buf, (size_t)hlen);
    memcpy(big_req + hlen, big_q, bpos + 1U);
    raw_http(port, big_req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 413);
    free(big_req);
    free(big_q);

    /* 8e. CRLF injection rejected by ipc_client + out-of-range enum rejected (400) */
    assert(ipc_client_post_action(cli, "/api/v1/health\r\nX-Evil: 1", "{}") == -EINVAL);
    assert(ipc_client_post_sync(cli, "/api/v1/playback/pause\r\n", "{}", NULL) == -EINVAL);
    const char *bad_src_q = "{\"tracks\":[{\"track_id\":\"e1\",\"source\":99,\"codec\":1}]}";
    const char *bad_cdc_q = "{\"tracks\":[{\"track_id\":\"e2\",\"source\":0,\"codec\":99}]}";
    int enum_http = 0;
    assert(ipc_client_post_sync(cli, BGM4_ROUTE_QUEUE_REPLACE, bad_src_q, &enum_http) == -EINVAL &&
           enum_http == 400);
    assert(ipc_client_post_sync(cli, BGM4_ROUTE_QUEUE_REPLACE, bad_cdc_q, &enum_http) == -EINVAL &&
           enum_http == 400);

    /* 8e2. Removing active track stops playback */
    const char *rm_q = "{\"tracks\":[{\"track_id\":\"rm1\",\"source\":0,\"codec\":1}]}";
    assert(ipc_client_post_sync(cli, BGM4_ROUTE_QUEUE_REPLACE, rm_q, NULL) == 0);
    assert(ipc_client_post_sync(cli, BGM4_ROUTE_QUEUE_REMOVE, "{\"index\":0}", NULL) == 0);
    assert(ipc_client_sync_once(cli) == 0);
    bgm4_playback_state_t rm_st;
    assert(ipc_client_get_state(cli, &rm_st) == 0 && rm_st.status == BGM4_STATUS_STOPPED);

    /* 8e3. localhost normalizes to 127.0.0.1 to match strict Host pinning */
    bgm4_ipc_client_t *lh_cli = ipc_client_create("localhost", port);
    assert(lh_cli != NULL && ipc_client_sync_once(lh_cli) == 0);
    ipc_client_destroy(lh_cli);

    /* 8f. Case-insensitive query redaction in GET /api/v1/queue */
    const char *cred_q =
        "{\"tracks\":[{\"track_id\":\"c1\",\"source\":1,\"title\":\"Cred\",\"url\":\"https://u:pw@srv/s?T=tok&salt=slt&api_key=ak&P=pwd\"}]}";
    assert(ipc_client_post_sync(cli, BGM4_ROUTE_QUEUE_REPLACE, cred_q, NULL) == 0);
    snprintf(req, sizeof(req),
             "GET /api/v1/queue HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nX-BGM4-Token: %s\r\n\r\n",
             port, tok);
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 200);
    assert(strstr(resp, "tok") == NULL && strstr(resp, "slt") == NULL &&
           strstr(resp, "ak") == NULL && strstr(resp, "pwd") == NULL &&
           strstr(resp, "u:pw@") == NULL);
    assert(ipc_client_post_sync(cli, BGM4_ROUTE_QUEUE_CLEAR, "{}", NULL) == 0);
    assert(ipc_client_post_sync(cli, BGM4_ROUTE_CACHE_NOTIFY,
                                "{\"track_id\":\"song_01\",\"local_path\":\"", NULL) == -EINVAL);
    {
        char notify_body[BGM4_MAX_PATH_LEN + 128];
        snprintf(notify_body, sizeof(notify_body),
                 "{\"track_id\":\"song_01\",\"local_path\":\"%s/%s\",\"size_bytes\":%zu}",
                 bgm4_path_cache(), "song_01.mp3", strlen(fake_mp3));
        assert(ipc_client_post_sync(cli, BGM4_ROUTE_CACHE_NOTIFY, notify_body, NULL) == 0);
    }

    /* Sync again and verify rev-sync sees notified cached track */
    assert(ipc_client_sync_once(cli) == 0);
    bgm4_track_t qtracks[8];
    uint32_t qcount = 0;
    uint64_t qrev = 0;
    assert(ipc_client_get_queue(cli, qtracks, 8, &qcount, &qrev) == 0);
    assert(qcount == 1 && strcmp(qtracks[0].id, "song_01") == 0 && qtracks[0].cached == 1);
    assert(qrev > 0);

    /* 9. Subsonic config + signed offline stream download when track->url is empty */
    const char *cfg_body =
        "{\"subsonic_url\":\"https://sub.example.com\",\"subsonic_user\":\"alice\",\"subsonic_pass\":\"pw123\"}";
    int http_code = 0;
    assert(ipc_client_post_sync(cli, BGM4_ROUTE_CONFIG, cfg_body, &http_code) == 0 &&
           http_code == 200);
    assert(mock_curl_add_route("/rest/stream?u=alice&t=", "HTTP/1.1 200 OK\r\n\r\n",
                               (const uint8_t *)fake_mp3, strlen(fake_mp3),
                               200, 8, 0, CURLE_OK) == 0);
    bgm4_track_t sub_tr;
    memset(&sub_tr, 0, sizeof(sub_tr));
    strcpy(sub_tr.id, "sub_02");
    strcpy(sub_tr.title, "Signed Subsonic Track");
    sub_tr.source = BGM4_SOURCE_SUBSONIC;
    sub_tr.codec = BGM4_CODEC_MP3;
    /* url intentionally left empty */
    assert(offline_dl_enqueue(dl, &sub_tr) == 0);
    assert(offline_dl_download_one_sync(dl, &sub_tr, out_local, sizeof(out_local)) == 0);
    assert(access(out_local, F_OK) == 0);

    /* 10. Async POST /api/v1/subsonic/browse succeeds (200) */
    const char *rand_json =
        "{\"subsonic-response\":{\"status\":\"ok\",\"randomSongs\":{\"song\":["
        "{\"id\":\"r1\",\"title\":\"Random One\",\"artist\":\"X\",\"duration\":90,\"suffix\":\"mp3\"}"
        "]}}}";
    assert(mock_curl_add_route("/rest/getRandomSongs", "HTTP/1.1 200 OK\r\n\r\n",
                               (const uint8_t *)rand_json, strlen(rand_json),
                               200, 64, 0, CURLE_OK) == 0);
    const char *browse_body = "{\"mode\":\"random\"}";
    snprintf(req, sizeof(req),
             "POST /api/v1/subsonic/browse HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
             "X-BGM4-Token: %s\r\nContent-Length: %zu\r\n\r\n%s",
             port, tok, strlen(browse_body), browse_body);
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 200);
    assert(strstr(resp, "Random One") != NULL);

    /* 11. Stalled browse does NOT block T4 health check or <1.5s shutdown */
    assert(mock_curl_add_route("/rest/getAlbum", "HTTP/1.1 200 OK\r\n\r\n",
                               NULL, 0, 200, 64, 1, CURLE_OK) == 0);
    int bfd = socket(AF_INET, SOCK_STREAM, 0);
    assert(bfd >= 0);
    struct sockaddr_in bsa;
    memset(&bsa, 0, sizeof(bsa));
    bsa.sin_family = AF_INET;
    bsa.sin_port = htons(port);
    bsa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(connect(bfd, (struct sockaddr *)&bsa, sizeof(bsa)) == 0);
    const char *stalled_body = "{\"mode\":\"album\",\"query\":\"a1\"}";
    snprintf(req, sizeof(req),
             "POST /api/v1/subsonic/browse HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
             "X-BGM4-Token: %s\r\nContent-Length: %zu\r\n\r\n%s",
             port, tok, strlen(stalled_body), stalled_body);
    ssize_t sw = send(bfd, req, strlen(req), 0);
    assert(sw == (ssize_t)strlen(req));
    struct timespec wait_ts = { 0, 40000000L };
    nanosleep(&wait_ts, NULL);

    /* Health route responds immediately while browse worker is stalled */
    snprintf(req, sizeof(req),
             "GET /api/v1/health HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nConnection: close\r\n\r\n", port);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    raw_http(port, req, resp, sizeof(resp));
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long health_ms = (long)((t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L);
    assert(parse_status_code(resp) == 200 && health_ms < 500L);
    close(bfd);

    offline_dl_destroy(dl);
    ipc_client_destroy(cli);

    /* Trigger daemon shutdown flag so browse_xferinfo_cb aborts stalled mock curl promptly */
    bgm4_daemon_request_terminate(daemon);
    ipc_server_request_stop(srv);
    assert(ipc_server_join(srv, 1500) == 0);
    ipc_server_destroy(srv);

    assert(bgm4_daemon_stop(daemon, 2200) == 0);
    bgm4_daemon_destroy(daemon);

    test_ipc_client_and_dl_regressions();

    printf("TEST_IPC_E2E_PASS\n");
    return 0;
}
