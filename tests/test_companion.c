#define _POSIX_C_SOURCE 200809L

#include "common/atomic_file.h"
#include "common/paths.h"
#include "companion/companion_internal.h"
#include "third_party/curl_mbedtls/host_shim/curl/curl.h"

#include <assert.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern void mock_curl_reset(void);
extern int mock_curl_add_route(const char *match_substr, const char *headers,
                               const uint8_t *body, size_t body_len,
                               long http_code, size_t chunk_size,
                               int stall_forever, CURLcode force_err);
extern void mock_curl_get_stats(int *pause_events, int *resume_events, int *cainfo_seen,
                                int *redir_restricted, int *icy_alias, int *nosignal);

typedef struct {
    char title[BGM4_MAX_STR_LEN];
    int count;
} icy_capture_t;

static void on_icy(void *user, const char *title) {
    icy_capture_t *cap = (icy_capture_t *)user;
    strncpy(cap->title, title, sizeof(cap->title) - 1);
    cap->title[sizeof(cap->title) - 1] = '\0';
    cap->count++;
}

static uint8_t *make_test_wav(uint32_t frames, uint32_t sr, size_t *out_len) {
    uint32_t data_bytes = frames * 2U * 2U;
    uint32_t total = 44U + data_bytes;
    uint8_t *w = (uint8_t *)calloc(1, total);
    assert(w != NULL);
    memcpy(w + 0, "RIFF", 4);
    uint32_t riff_sz = total - 8U;
    memcpy(w + 4, &riff_sz, 4);
    memcpy(w + 8, "WAVEfmt ", 8);
    uint32_t fmt_sz = 16U;
    uint16_t audio_fmt = 1U, channels = 2U, block_align = 4U, bits = 16U;
    uint32_t byte_rate = sr * block_align;
    memcpy(w + 16, &fmt_sz, 4);
    memcpy(w + 20, &audio_fmt, 2);
    memcpy(w + 22, &channels, 2);
    memcpy(w + 24, &sr, 4);
    memcpy(w + 28, &byte_rate, 4);
    memcpy(w + 32, &block_align, 2);
    memcpy(w + 34, &bits, 2);
    memcpy(w + 36, "data", 4);
    memcpy(w + 40, &data_bytes, 4);
    int16_t *pcm = (int16_t *)(w + 44);
    for (uint32_t i = 0; i < frames; i++) {
        int16_t v = (int16_t)(12000.0 * sin(2.0 * 3.14159265 * 440.0 * (double)i / (double)sr));
        pcm[i * 2] = v;
        pcm[i * 2 + 1] = v;
    }
    *out_len = total;
    return w;
}

typedef struct {
    _Atomic uint64_t frames_written;
    _Atomic int closed;
} sink_state_t;

static int sink_write(void *ctx, const int16_t *pcm, uint32_t frames) {
    (void)pcm;
    sink_state_t *s = (sink_state_t *)ctx;
    atomic_fetch_add(&s->frames_written, frames);
    return (int)frames;
}

static void sink_close(void *ctx) {
    sink_state_t *s = (sink_state_t *)ctx;
    atomic_store(&s->closed, 1);
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void test_md5_and_subsonic(void) {
    char hex[33];
    bgm4_md5_hex((const uint8_t *)"", 0, hex);
    assert(strcmp(hex, "d41d8cd98f00b204e9800998ecf8427e") == 0);
    bgm4_md5_hex((const uint8_t *)"abc", 3, hex);
    assert(strcmp(hex, "900150983cd24fb0d6963f7d28e17f72") == 0);

    bgm4_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.subsonic_url, "https://music.example.com/");
    strcpy(cfg.subsonic_user, "alice");
    strcpy(cfg.subsonic_pass, "s3cr3t");
    char url[BGM4_MAX_URL_LEN];
    assert(bgm4_subsonic_build_url(&cfg, "stream", "id=42", url, sizeof(url)) == 0);
    assert(strstr(url, "https://music.example.com/rest/stream?u=alice&t=") == url);
    assert(strstr(url, "&id=42") != NULL);
    assert(strstr(url, "s3cr3t") == NULL);

    const char *json =
        "{\"subsonic-response\":{\"status\":\"ok\",\"playlist\":{\"entry\":["
        "{\"id\":\"t1\",\"title\":\"Midnight\",\"artist\":\"A\",\"album\":\"B\",\"duration\":120,\"size\":999,\"suffix\":\"mp3\"}"
        "]}}}";
    bgm4_track_t tracks[4];
    uint32_t count = 0;
    assert(bgm4_subsonic_parse_tracks_json(json, tracks, 4, &count) == 0);
    assert(count == 1 && strcmp(tracks[0].id, "t1") == 0 && tracks[0].codec == BGM4_CODEC_MP3);
    assert(tracks[0].duration_ms == 120000U && tracks[0].source == BGM4_SOURCE_SUBSONIC);
}

static void test_icy_one_byte_splits(void) {
    uint32_t metaint = 0;
    assert(bgm4_net_header_extract_icy_metaint("ICY-MetaInt: 16\r\n", 17, &metaint) == 1);
    assert(metaint == 16);

    icy_capture_t cap;
    memset(&cap, 0, sizeof(cap));
    bgm4_icy_demux_t d;
    bgm4_icy_demux_cb_t cb = { .on_icy_title = on_icy, .user = &cap };
    bgm4_icy_demux_init(&d, 4, cb);

    const char *meta_str = "StreamTitle='Test Song';";
    uint8_t meta_blocks = 2; /* 32 bytes */
    uint8_t wire[4 + 1 + 32 + 4];
    memcpy(wire, "ABCD", 4);
    wire[4] = meta_blocks;
    memset(wire + 5, 0, 32);
    memcpy(wire + 5, meta_str, strlen(meta_str));
    memcpy(wire + 37, "EFGH", 4);

    uint8_t audio[16];
    size_t ap = 0;
    for (size_t i = 0; i < sizeof(wire); i++) {
        size_t w = 0;
        assert(bgm4_icy_demux_feed(&d, wire + i, 1, audio + ap, sizeof(audio) - ap, &w) == 0);
        ap += w;
    }
    assert(ap == 8 && memcmp(audio, "ABCDEFGH", 8) == 0);
    assert(cap.count == 1 && strcmp(cap.title, "Test Song") == 0);
}

static void test_queue_state_caps_and_redaction(void) {
    bgm4_queue_state_t *qs = queue_state_create();
    assert(qs != NULL);

    bgm4_track_t *big = (bgm4_track_t *)calloc(BGM4_QUEUE_MAX_TRACKS + 1, sizeof(bgm4_track_t));
    assert(big != NULL);
    for (uint32_t i = 0; i < BGM4_QUEUE_MAX_TRACKS + 1; i++) {
        snprintf(big[i].id, sizeof(big[i].id), "trk_%u", i);
        snprintf(big[i].title, sizeof(big[i].title), "Track %u", i);
        big[i].source = BGM4_SOURCE_SUBSONIC;
        snprintf(big[i].url, sizeof(big[i].url), "https://srv/rest/stream?id=%u&t=secret&s=salt", i);
    }
    assert(queue_state_replace(qs, big, BGM4_QUEUE_MAX_TRACKS + 1, 0, NULL) == -EINVAL);
    assert(queue_state_replace(qs, big, BGM4_QUEUE_MAX_TRACKS, 0, NULL) == 0);
    free(big);

    bgm4_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.subsonic_url, "https://srv");
    strcpy(cfg.subsonic_user, "u");
    strcpy(cfg.subsonic_pass, "topsecret");
    assert(queue_state_update_config(qs, &cfg, 1) == 0);

    bgm4_config_t redacted;
    assert(queue_state_get_config(qs, &redacted, 0) == 0);
    assert(redacted.has_password == 1 && redacted.subsonic_pass[0] == '\0');

    assert(queue_state_toggle_shuffle(qs) == 1);
    assert(queue_state_cycle_repeat(qs) == BGM4_REPEAT_ONE);
    assert(queue_state_flush_if_dirty(qs, 1) == 0);

    char *state_json = NULL;
    size_t slen = 0;
    assert(bgm4_read_file_bounded(bgm4_path_state(), 1024 * 1024, &state_json, &slen) == 0);
    assert(strstr(state_json, "\"schema_version\":1") != NULL);
    assert(strstr(state_json, "topsecret") == NULL);
    assert(strstr(state_json, "t=secret") == NULL);
    free(state_json);

    queue_state_destroy(qs);
}

static void test_daemon_audio_backpressure_and_shutdown(const char *root) {
    mock_curl_reset();
    size_t wav_len = 0;
    uint8_t *wav = make_test_wav(12000, 48000, &wav_len);

    uint64_t dec_frames = 0;
    uint32_t dec_sr = 0;
    assert(audio_engine_decode_memory_wav_test(wav, wav_len, &dec_frames, &dec_sr) == 0);
    assert(dec_sr == 48000 && dec_frames == 12000);

    /* Write WAV to local cache and test daemon end-to-end playback + <2.5s shutdown */
    char wav_path[320];
    snprintf(wav_path, sizeof(wav_path), "%s/cache/tone.wav", root);
    assert(bgm4_atomic_write_file(wav_path, wav, wav_len, 0644) == 0);
    free(wav);

    /* Also register a stalled ICY route to confirm <2.5s CORE_EVENT_TERMINATE shutdown */
    assert(mock_curl_add_route("stalled.example", "ICY 200 OK\r\nicy-metaint: 0\r\n\r\n",
                               NULL, 0, 200, 1024, 1, CURLE_OK) == 0);

    /* Large WAV body route (> 512 KB ring) to exercise CURL_WRITEFUNC_PAUSE backpressure & resume */
    size_t bp_wav_len = 0;
    uint8_t *bp_wav = make_test_wav(160000, 48000, &bp_wav_len); /* ~640 KB > 512 KB ring */
    assert(bp_wav_len > BGM4_STREAM_RING_BYTES);
    assert(mock_curl_add_route("backpressure.example", "HTTP/1.1 200 OK\r\n\r\n",
                               bp_wav, bp_wav_len, 200, 32768, 0, CURLE_OK) == 0);
    free(bp_wav);

    sink_state_t sink;
    memset(&sink, 0, sizeof(sink));
    bgm4_daemon_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.ipc_port = 0;
    opts.skip_ucred = 1;
    opts.host_pcm_write = sink_write;
    opts.host_pcm_close = sink_close;
    opts.host_pcm_ctx = &sink;
    opts.shutdown_budget_ms = 2200;

    bgm4_daemon_ctx_t *ctx = bgm4_daemon_create(&opts);
    assert(ctx != NULL);
    assert(bgm4_daemon_start(ctx) == 0);

    bgm4_track_t t;
    memset(&t, 0, sizeof(t));
    strcpy(t.id, "tone1");
    strcpy(t.title, "Tone");
    t.source = BGM4_SOURCE_LOCAL;
    t.codec = BGM4_CODEC_WAV;
    strncpy(t.local_path, wav_path, sizeof(t.local_path) - 1);
    assert(bgm4_daemon_cmd_play_track(ctx, &t, 0) == 0);

    uint64_t deadline = now_ms() + 1500;
    while (now_ms() < deadline && atomic_load(&sink.frames_written) < 2048) {
        struct timespec ts = { 0, 20000000L };
        nanosleep(&ts, NULL);
    }
    assert(atomic_load(&sink.frames_written) >= 2048);

    /* Trigger backpressure route while audio is paused so 512 KB ring fills & triggers CURL_WRITEFUNC_PAUSE */
    bgm4_track_t bp_t;
    memset(&bp_t, 0, sizeof(bp_t));
    strcpy(bp_t.id, "bp1");
    bp_t.source = BGM4_SOURCE_ICY;
    bp_t.codec = BGM4_CODEC_WAV;
    strcpy(bp_t.url, "https://backpressure.example/stream");
    assert(bgm4_daemon_cmd_play_track(ctx, &bp_t, 0) == 0);
    assert(bgm4_daemon_cmd_pause(ctx, 1) == 0);
    uint64_t bp_deadline = now_ms() + 2000;
    int pauses = 0, resumes = 0, cainfo = 0, redir = 0, icy_alias = 0, nosig = 0;
    while (now_ms() < bp_deadline) {
        mock_curl_get_stats(&pauses, &resumes, &cainfo, &redir, &icy_alias, &nosig);
        if (pauses > 0) break;
        struct timespec bts = { 0, 10000000L };
        nanosleep(&bts, NULL);
    }
    assert(pauses > 0);
    /* Unpause audio so T2 drains ring and triggers edge-triggered curl_easy_pause(CURLPAUSE_CONT) */
    assert(bgm4_daemon_cmd_pause(ctx, 0) == 0);
    bp_deadline = now_ms() + 2000;
    while (now_ms() < bp_deadline) {
        mock_curl_get_stats(&pauses, &resumes, &cainfo, &redir, &icy_alias, &nosig);
        if (resumes > 0) break;
        struct timespec bts = { 0, 10000000L };
        nanosleep(&bts, NULL);
    }
    assert(pauses > 0 && resumes > 0);

    /* Trigger stalled ICY stream and verify security opts + <2.5s MusicPanel TERMINATE */
    bgm4_track_t icy_t;
    memset(&icy_t, 0, sizeof(icy_t));
    strcpy(icy_t.id, "icy1");
    icy_t.source = BGM4_SOURCE_ICY;
    strcpy(icy_t.url, "https://stalled.example/live");
    assert(bgm4_daemon_cmd_play_track(ctx, &icy_t, 0) == 0);
    struct timespec ts = { 0, 50000000L };
    nanosleep(&ts, NULL);

    /* Confirm MusicPanel TERMINATE path shuts down well under 2.5s */
    music_core_inject_event(bgm4_daemon_music_core(ctx), BGM4_PANEL_EVENT_TERMINATE, 0);
    bgm4_daemon_run_event_loop_once(ctx, 200);
    assert(bgm4_daemon_is_shutting_down(ctx) == 1);

    uint64_t t0 = now_ms();
    assert(bgm4_daemon_stop(ctx, 2200) == 0);
    uint64_t elapsed = now_ms() - t0;
    assert(elapsed < 2500);
    assert(atomic_load(&sink.closed) == 1);

    mock_curl_get_stats(&pauses, &resumes, &cainfo, &redir, &icy_alias, &nosig);
    assert(cainfo > 0 && redir > 0 && icy_alias > 0 && nosig > 0 && pauses > 0);

    /* Missing local file error handling (USB hot-unplug simulation) */
    bgm4_stream_ring_t ring;
    assert(stream_ring_init(&ring) == 0);
    bgm4_net_loader_t *nl = net_loader_create(ctx, &ring);
    int out_err = 0;
    char missing[320];
    snprintf(missing, sizeof(missing), "%s/missing_usb.mp3", root);
    uint32_t ep = stream_ring_reset(&ring, BGM4_CODEC_MP3);
    assert(net_loader_test_stream_local_file(nl, missing, ep, &out_err) < 0);
    assert(out_err == ENOENT);
    net_loader_destroy(nl);
    stream_ring_destroy(&ring);

    bgm4_daemon_destroy(ctx);
}

int main(void) {
    char root_tmpl[] = "/tmp/bgm4_comp_XXXXXX";
    char *root = mkdtemp(root_tmpl);
    assert(root != NULL);
    char usb0[300];
    snprintf(usb0, sizeof(usb0), "%s/usb0", root);
    bgm4_paths_set_test_root(root, usb0);
    assert(bgm4_ensure_dirs() == 0);

    test_md5_and_subsonic();
    test_icy_one_byte_splits();
    test_queue_state_caps_and_redaction();
    test_daemon_audio_backpressure_and_shutdown(root);

    printf("TEST_COMPANION_PASS\n");
    return 0;
}
