#define _POSIX_C_SOURCE 200809L

#include "app/app_internal.h"
#include "common/atomic_file.h"
#include "common/paths.h"
#include "companion/companion_internal.h"
#include "third_party/curl_mbedtls/host_shim/curl/curl.h"

#include <arpa/inet.h>
#include <assert.h>
#include <fcntl.h>
#include <netinet/in.h>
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

    /* 1. GET /api/v1/health works without token */
    snprintf(req, sizeof(req),
             "GET /api/v1/health HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nConnection: close\r\n\r\n", port);
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 200);
    assert(strstr(resp, "\"schema_version\":1") != NULL);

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

    /* 5. Content-Length > 1 MB rejected (413) */
    snprintf(req, sizeof(req),
             "POST /api/v1/queue/replace HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
             "X-BGM4-Token: %s\r\nContent-Length: 1048577\r\n\r\n", port, tok);
    raw_http(port, req, resp, sizeof(resp));
    assert(parse_status_code(resp) == 413);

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
    char part_check[BGM4_MAX_PATH_LEN + 8];
    snprintf(part_check, sizeof(part_check), "%s.part", out_local);
    assert(access(part_check, F_OK) != 0);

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

    printf("TEST_IPC_E2E_PASS\n");
    return 0;
}
