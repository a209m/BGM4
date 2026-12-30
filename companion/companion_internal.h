#ifndef BGM4_COMPANION_INTERNAL_H
#define BGM4_COMPANION_INTERNAL_H

#include "common/ipc_schema.h"
#include "common/ps4_runtime_hygiene.h"
#include "common/ucred_patch.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct bgm4_daemon_ctx bgm4_daemon_ctx_t;

typedef enum {
    BGM4_PANEL_EVENT_NONE = 0,
    BGM4_PANEL_EVENT_PLAY = 1,
    BGM4_PANEL_EVENT_PAUSE = 2,
    BGM4_PANEL_EVENT_TOGGLE = 3,
    BGM4_PANEL_EVENT_NEXT = 4,
    BGM4_PANEL_EVENT_PREV = 5,
    BGM4_PANEL_EVENT_SHUFFLE = 6,
    BGM4_PANEL_EVENT_REPEAT = 7,
    BGM4_PANEL_EVENT_VOLUME = 8,
    BGM4_PANEL_EVENT_TERMINATE = 9
} bgm4_panel_event_type_t;

typedef struct {
    bgm4_panel_event_type_t type;
    int value; /* volume 0..100 for BGM4_PANEL_EVENT_VOLUME */
} bgm4_panel_event_t;

typedef enum {
    BGM4_LOADER_CMD_NONE = 0,
    BGM4_LOADER_CMD_LOAD_TRACK = 1,
    BGM4_LOADER_CMD_SEEK = 2,
    BGM4_LOADER_CMD_STOP = 3
} bgm4_loader_cmd_type_t;

typedef struct {
    bgm4_loader_cmd_type_t type;
    uint32_t epoch;
    uint32_t seek_ms;
    bgm4_track_t track;
} bgm4_loader_cmd_t;

/* SPSC lock-free byte ring (T3 net_loader -> T2 audio_engine) + 64 KB probe window. */
typedef struct {
    uint8_t *buf;
    uint32_t cap; /* power of two */
    int used_flex;
    _Atomic uint32_t head; /* producer writes */
    _Atomic uint32_t tail; /* consumer reads */
    uint8_t *probe;
    uint32_t probe_cap;
    _Atomic uint32_t probe_filled;
    _Atomic int eof;
    _Atomic int aborted;
    _Atomic uint32_t epoch;
    _Atomic uint32_t seek_fallback_epoch;
    _Atomic int codec_hint; /* bgm4_audio_codec_t */
    _Atomic uint64_t total_bytes_pushed;
    _Atomic int curl_paused_waiting;
    pthread_mutex_t wait_mu;
    pthread_cond_t wait_cv;
    int wait_use_monotonic;
} bgm4_stream_ring_t;

typedef struct bgm4_queue_state bgm4_queue_state_t;
typedef struct bgm4_audio_engine bgm4_audio_engine_t;
typedef struct bgm4_net_loader bgm4_net_loader_t;
typedef struct bgm4_ipc_server bgm4_ipc_server_t;
typedef struct bgm4_music_core bgm4_music_core_t;

/* Callback signatures for host testing / MusicCore abstraction. */
typedef int (*bgm4_pcm_sink_write_fn)(void *ctx, const int16_t *pcm, uint32_t frames);
typedef void (*bgm4_pcm_sink_close_fn)(void *ctx);

/* Daemon config options (used by main() and host tests). */
typedef struct {
    uint16_t ipc_port; /* 0 = BGM4_IPC_PORT */
    int skip_ucred;
    const bgm4_ucred_ops_t *ucred_ops;
    bgm4_pcm_sink_write_fn host_pcm_write;
    bgm4_pcm_sink_close_fn host_pcm_close;
    void *host_pcm_ctx;
    uint32_t shutdown_budget_ms; /* default 2200 */
} bgm4_daemon_opts_t;

/* ---- queue_state.c ---- */
bgm4_queue_state_t *queue_state_create(void);
void queue_state_destroy(bgm4_queue_state_t *qs);
int queue_state_load_disk(bgm4_queue_state_t *qs);
int queue_state_flush_if_dirty(bgm4_queue_state_t *qs, int force);
void queue_state_get_snapshot(bgm4_queue_state_t *qs, bgm4_playback_state_t *out);
int queue_state_get_tracks(bgm4_queue_state_t *qs, bgm4_track_t *out, uint32_t max_count,
                           uint32_t *out_count, uint64_t *out_queue_rev);
int queue_state_get_track_at(bgm4_queue_state_t *qs, int index, bgm4_track_t *out);
int queue_state_replace(bgm4_queue_state_t *qs, const bgm4_track_t *tracks, uint32_t count,
                        int start_index, bgm4_track_t *out_started);
int queue_state_append(bgm4_queue_state_t *qs, const bgm4_track_t *tracks, uint32_t count);
int queue_state_remove(bgm4_queue_state_t *qs, int index, int *out_removed_current);
int queue_state_clear(bgm4_queue_state_t *qs);
void queue_state_set_status(bgm4_queue_state_t *qs, bgm4_status_t st, const char *err_msg);
void queue_state_set_position(bgm4_queue_state_t *qs, uint32_t pos_ms, uint32_t dur_ms);
void queue_state_set_icy_title(bgm4_queue_state_t *qs, const char *icy_title);
int queue_state_set_volume(bgm4_queue_state_t *qs, int volume);
int queue_state_set_mode(bgm4_queue_state_t *qs, int shuffle, bgm4_repeat_mode_t repeat);
int queue_state_toggle_shuffle(bgm4_queue_state_t *qs);
int queue_state_cycle_repeat(bgm4_queue_state_t *qs);
int queue_state_advance(bgm4_queue_state_t *qs, int delta, int user_initiated,
                        bgm4_track_t *out_next, int *out_has_next);
int queue_state_select_index(bgm4_queue_state_t *qs, int index, bgm4_track_t *out_track);
void queue_state_set_runtime_info(bgm4_queue_state_t *qs, int fw_patched, uint32_t fw_ver,
                                  int music_core_ready);
int queue_state_notify_cached(bgm4_queue_state_t *qs, const char *track_id,
                              const char *local_path, const char *art_path, uint64_t size_bytes);
int queue_state_scan_local(bgm4_queue_state_t *qs, bgm4_track_t *out, uint32_t max_count,
                           uint32_t *out_count);
int bgm4_serialize_tracks_http_response(const bgm4_track_t *tracks, uint32_t count,
                                        const char *server_boot_id, int include_rev,
                                        uint64_t queue_rev, size_t max_resp_bytes,
                                        char **out_resp, size_t *out_len,
                                        int *out_used_flex);
int queue_state_export_queue_http(bgm4_queue_state_t *qs, size_t max_resp_bytes,
                                  char **out_resp, size_t *out_len,
                                  int *out_used_flex);
int queue_state_get_config(bgm4_queue_state_t *qs, bgm4_config_t *out, int include_password);
int queue_state_update_config(bgm4_queue_state_t *qs, const bgm4_config_t *cfg, int update_pass);
void queue_state_bulk_lock(bgm4_queue_state_t *qs);
void queue_state_bulk_unlock(bgm4_queue_state_t *qs);

/* ---- music_core_bridge.c ---- */
bgm4_music_core_t *music_core_create(void);
void music_core_destroy(bgm4_music_core_t *mc);
int music_core_is_ready(const bgm4_music_core_t *mc);
int music_core_is_bgm_banned(const bgm4_music_core_t *mc);
void music_core_notify_metadata(bgm4_music_core_t *mc, const bgm4_playback_state_t *st);
int music_core_poll_event(bgm4_music_core_t *mc, bgm4_panel_event_t *out, int timeout_ms);
void music_core_inject_event(bgm4_music_core_t *mc, bgm4_panel_event_type_t type, int value);
void music_core_wake(bgm4_music_core_t *mc);
void music_core_set_signal_fd(bgm4_music_core_t *mc, int fd);
int music_core_bgm_open(bgm4_music_core_t *mc);
int music_core_bgm_write(bgm4_music_core_t *mc, const int16_t *pcm, uint32_t frames);
void music_core_bgm_close(bgm4_music_core_t *mc);

/* ---- audio_engine.c ---- */
int stream_ring_init(bgm4_stream_ring_t *r);
void stream_ring_destroy(bgm4_stream_ring_t *r);
uint32_t stream_ring_reset(bgm4_stream_ring_t *r, int codec_hint);
uint32_t stream_ring_free_space(bgm4_stream_ring_t *r, uint32_t expected_epoch);
uint32_t stream_ring_used_space(bgm4_stream_ring_t *r, uint32_t expected_epoch);
uint32_t stream_ring_write(bgm4_stream_ring_t *r, const uint8_t *data, uint32_t len, uint32_t epoch);
void stream_ring_set_eof(bgm4_stream_ring_t *r, uint32_t epoch);
void stream_ring_set_aborted(bgm4_stream_ring_t *r, uint32_t epoch);
void stream_ring_wake(bgm4_stream_ring_t *r);

bgm4_audio_engine_t *audio_engine_create(bgm4_daemon_ctx_t *ctx, bgm4_stream_ring_t *ring);
void audio_engine_destroy(bgm4_audio_engine_t *ae);
int audio_engine_start(bgm4_audio_engine_t *ae);
void audio_engine_request_stop(bgm4_audio_engine_t *ae);
int audio_engine_join(bgm4_audio_engine_t *ae, uint32_t timeout_ms);
void audio_engine_set_paused(bgm4_audio_engine_t *ae, int paused);
int audio_engine_is_paused(const bgm4_audio_engine_t *ae);
void audio_engine_set_volume(bgm4_audio_engine_t *ae, int volume);
void audio_engine_on_track_begin(bgm4_audio_engine_t *ae, uint32_t epoch, bgm4_audio_codec_t codec,
                                 uint32_t seek_ms);
void audio_engine_on_track_stop(bgm4_audio_engine_t *ae);
uint64_t audio_engine_frames_output(const bgm4_audio_engine_t *ae);
int audio_engine_underrun_count(const bgm4_audio_engine_t *ae);
/* Direct PCM decode helper for deterministic host unit tests. */
int audio_engine_decode_memory_wav_test(const uint8_t *wav_data, size_t wav_len,
                                        uint64_t *out_frames, uint32_t *out_sample_rate);

/* ---- net_loader.c ---- */
typedef struct {
    void (*on_icy_title)(void *user, const char *title);
    void *user;
} bgm4_icy_demux_cb_t;

typedef enum {
    BGM4_ICY_AUDIO = 0,
    BGM4_ICY_META_LEN = 1,
    BGM4_ICY_META_BODY = 2
} bgm4_icy_state_t;

typedef struct {
    uint32_t metaint;
    uint32_t audio_rem;
    uint32_t meta_rem;
    uint32_t meta_pos;
    char meta_buf[4096];
    bgm4_icy_state_t state;
    bgm4_icy_demux_cb_t cb;
} bgm4_icy_demux_t;

void bgm4_icy_demux_init(bgm4_icy_demux_t *d, uint32_t metaint, bgm4_icy_demux_cb_t cb);
int bgm4_icy_demux_feed(bgm4_icy_demux_t *d, const uint8_t *in, size_t len,
                        uint8_t *audio_out, size_t audio_cap, size_t *audio_written);
void bgm4_md5_hex(const uint8_t *data, size_t len, char out_hex[33]);
int bgm4_url_encode(const char *in, char *out, size_t out_sz);
int bgm4_subsonic_build_url(const bgm4_config_t *cfg, const char *endpoint,
                            const char *extra_params, char *out_url, size_t out_sz);
int bgm4_subsonic_parse_tracks_json(const char *json_str, bgm4_track_t *out,
                                    uint32_t max_count, uint32_t *out_count);
int bgm4_net_header_extract_icy_metaint(const char *line, size_t len, uint32_t *out_metaint);

bgm4_net_loader_t *net_loader_create(bgm4_daemon_ctx_t *ctx, bgm4_stream_ring_t *ring);
void net_loader_destroy(bgm4_net_loader_t *nl);
int net_loader_start(bgm4_net_loader_t *nl);
void net_loader_request_stop(bgm4_net_loader_t *nl);
int net_loader_join(bgm4_net_loader_t *nl, uint32_t timeout_ms);
int net_loader_submit_cmd(bgm4_net_loader_t *nl, const bgm4_loader_cmd_t *cmd);
void net_loader_notify_ring_space(bgm4_net_loader_t *nl);
void net_loader_notify_wake(bgm4_net_loader_t *nl);
int net_loader_subsonic_browse(bgm4_net_loader_t *nl, const char *mode,
                               const char *query, const char *playlist_id,
                               bgm4_track_t *out, uint32_t max_count, uint32_t *out_count);
/* Exposed for host fault-injection tests. */
int net_loader_test_stream_local_file(bgm4_net_loader_t *nl, const char *path, uint32_t epoch,
                                      int *out_errno);

/* ---- ipc_server.c ---- */
bgm4_ipc_server_t *ipc_server_create(bgm4_daemon_ctx_t *ctx, uint16_t port, const char *token);
void ipc_server_destroy(bgm4_ipc_server_t *srv);
int ipc_server_bind(bgm4_ipc_server_t *srv);
int ipc_server_start(bgm4_ipc_server_t *srv);
void ipc_server_request_stop(bgm4_ipc_server_t *srv);
int ipc_server_join(bgm4_ipc_server_t *srv, uint32_t timeout_ms);
uint16_t ipc_server_get_port(const bgm4_ipc_server_t *srv);

/* ---- companion/main.c daemon API ---- */
bgm4_daemon_ctx_t *bgm4_daemon_create(const bgm4_daemon_opts_t *opts);
int bgm4_daemon_start(bgm4_daemon_ctx_t *ctx);
void bgm4_daemon_request_terminate(bgm4_daemon_ctx_t *ctx);
int bgm4_daemon_stop(bgm4_daemon_ctx_t *ctx, uint32_t timeout_ms);
void bgm4_daemon_destroy(bgm4_daemon_ctx_t *ctx);
void bgm4_daemon_on_suspend(bgm4_daemon_ctx_t *ctx);
void bgm4_daemon_on_resume(bgm4_daemon_ctx_t *ctx);

/* Coordinator helpers used by ipc_server / audio_engine / net_loader. */
bgm4_queue_state_t *bgm4_daemon_queue(bgm4_daemon_ctx_t *ctx);
bgm4_music_core_t *bgm4_daemon_music_core(bgm4_daemon_ctx_t *ctx);
bgm4_audio_engine_t *bgm4_daemon_audio(bgm4_daemon_ctx_t *ctx);
bgm4_net_loader_t *bgm4_daemon_loader(bgm4_daemon_ctx_t *ctx);
bgm4_stream_ring_t *bgm4_daemon_ring(bgm4_daemon_ctx_t *ctx);
const char *bgm4_daemon_token(const bgm4_daemon_ctx_t *ctx);
int bgm4_daemon_is_shutting_down(const bgm4_daemon_ctx_t *ctx);
int bgm4_daemon_cmd_play_track(bgm4_daemon_ctx_t *ctx, const bgm4_track_t *track, uint32_t seek_ms);
int bgm4_daemon_cmd_stop(bgm4_daemon_ctx_t *ctx);
int bgm4_daemon_cmd_pause(bgm4_daemon_ctx_t *ctx, int paused);
int bgm4_daemon_cmd_next(bgm4_daemon_ctx_t *ctx, int user_initiated);
int bgm4_daemon_cmd_prev(bgm4_daemon_ctx_t *ctx);
int bgm4_daemon_cmd_seek(bgm4_daemon_ctx_t *ctx, uint32_t pos_ms);
int bgm4_daemon_cmd_seek_checked(bgm4_daemon_ctx_t *ctx, uint32_t pos_ms,
                                 const char *expected_track_id);
int bgm4_daemon_cmd_volume(bgm4_daemon_ctx_t *ctx, int volume);
int bgm4_daemon_cmd_mode(bgm4_daemon_ctx_t *ctx, int shuffle, bgm4_repeat_mode_t repeat);
int bgm4_daemon_cmd_remove_index(bgm4_daemon_ctx_t *ctx, int index);
void bgm4_daemon_on_track_eof(bgm4_daemon_ctx_t *ctx, uint32_t epoch);
void bgm4_daemon_on_track_error(bgm4_daemon_ctx_t *ctx, uint32_t epoch, const char *err_msg);
void bgm4_daemon_on_icy_title(bgm4_daemon_ctx_t *ctx, uint32_t epoch, const char *title);
void bgm4_daemon_on_position(bgm4_daemon_ctx_t *ctx, uint32_t epoch, uint32_t pos_ms);
int bgm4_daemon_on_playing(bgm4_daemon_ctx_t *ctx, uint32_t epoch);
void bgm4_daemon_notify_ring_space(bgm4_daemon_ctx_t *ctx);
int bgm4_daemon_pcm_sink_write(bgm4_daemon_ctx_t *ctx, const int16_t *pcm, uint32_t frames);
void bgm4_daemon_pcm_sink_close(bgm4_daemon_ctx_t *ctx);
void bgm4_daemon_run_event_loop_once(bgm4_daemon_ctx_t *ctx, int timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* BGM4_COMPANION_INTERNAL_H */
