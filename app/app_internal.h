#ifndef BGM4_APP_INTERNAL_H
#define BGM4_APP_INTERNAL_H

#include "common/ipc_schema.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Obsidian Hi-Fi Deck locked palette tokens (0xAABBGGRR ImGui packed & RGB macros). */
#define BGM4_COL_BG_HEX           0x0C0E12U
#define BGM4_COL_SURFACE_HEX      0x151921U
#define BGM4_COL_SURFACE_ELEV_HEX 0x1D232EU
#define BGM4_COL_BORDER_HEX       0x2A3242U
#define BGM4_COL_TEXT_PRIMARY_HEX 0xF2F4F8U
#define BGM4_COL_TEXT_MUTED_HEX   0x8E99ADU
#define BGM4_COL_ACCENT_HEX       0xF0A830U
#define BGM4_COL_ACCENT_SOFT_HEX  0x332814U
#define BGM4_COL_STATUS_OK_HEX    0x4CD48AU
#define BGM4_COL_STATUS_ERR_HEX   0xE85D5DU

/* Layout geometry (1280x720 logical TV safe zone). */
#define BGM4_UI_WIDTH      1280
#define BGM4_UI_HEIGHT     720
#define BGM4_UI_SAFE_X     48.0f
#define BGM4_UI_SAFE_Y     36.0f
#define BGM4_UI_MINIDECK_H 64.0f
#define BGM4_UI_FOOTER_H   34.0f

typedef enum {
    BGM4_VIEW_NOW_PLAYING = 0,
    BGM4_VIEW_QUEUE = 1,
    BGM4_VIEW_LIBRARY = 2,
    BGM4_VIEW_DISCOVER = 3,
    BGM4_VIEW_BOOKMARKS = 4,
    BGM4_VIEW_OFFLINE = 5,
    BGM4_VIEW_SETTINGS = 6,
    BGM4_VIEW_COUNT = 7
} bgm4_ui_view_t;

typedef struct {
    int up;
    int down;
    int left;
    int right;
    int cross;
    int circle;
    int square;
    int triangle;
    int l1;
    int r1;
    int l2;
    int r2;
    int l3;
    int r3;
    int options;
} bgm4_input_t;

typedef enum {
    BGM4_DL_IDLE = 0,
    BGM4_DL_DOWNLOADING = 1,
    BGM4_DL_DONE = 2,
    BGM4_DL_ERROR = 3,
    BGM4_DL_CANCELLED = 4
} bgm4_dl_status_t;

typedef struct {
    bgm4_dl_status_t status;
    char active_track_id[BGM4_MAX_STR_LEN];
    uint64_t bytes_done;
    uint64_t bytes_total;
    uint32_t queued_count;
    uint32_t completed_count;
    uint32_t failed_count;
    char last_error[BGM4_MAX_STR_LEN];
} bgm4_dl_snapshot_t;

typedef struct bgm4_ipc_client bgm4_ipc_client_t;
typedef struct bgm4_offline_dl bgm4_offline_dl_t;

/* ---- app/ipc_client.c ---- */
bgm4_ipc_client_t *ipc_client_create(const char *host, uint16_t port);
void ipc_client_destroy(bgm4_ipc_client_t *cli);
int ipc_client_start(bgm4_ipc_client_t *cli);
void ipc_client_stop(bgm4_ipc_client_t *cli);
int ipc_client_is_connected(const bgm4_ipc_client_t *cli);
int ipc_client_get_state(bgm4_ipc_client_t *cli, bgm4_playback_state_t *out);
int ipc_client_get_queue(bgm4_ipc_client_t *cli, bgm4_track_t *out, uint32_t max_count,
                         uint32_t *out_count, uint64_t *out_rev);
int ipc_client_get_local_library(bgm4_ipc_client_t *cli, bgm4_track_t *out, uint32_t max_count,
                                 uint32_t *out_count);
int ipc_client_get_config(bgm4_ipc_client_t *cli, bgm4_config_t *out);
uint64_t ipc_client_get_queue_rev(const bgm4_ipc_client_t *cli);
uint64_t ipc_client_get_library_rev(const bgm4_ipc_client_t *cli);
uint64_t ipc_client_get_config_rev(const bgm4_ipc_client_t *cli);
uint64_t ipc_client_get_config_post_enq_rev(const bgm4_ipc_client_t *cli);
uint64_t ipc_client_get_config_post_ack_rev(const bgm4_ipc_client_t *cli);
int ipc_client_get_config_post_error(bgm4_ipc_client_t *cli, uint64_t min_seq,
                                     int *out_http_status);
int ipc_client_has_pending_config_post(bgm4_ipc_client_t *cli);
int ipc_client_post_action(bgm4_ipc_client_t *cli, const char *route, const char *json_body);
int ipc_client_request_refresh_library(bgm4_ipc_client_t *cli);
int ipc_client_sync_once(bgm4_ipc_client_t *cli);
int ipc_client_post_sync(bgm4_ipc_client_t *cli, const char *route, const char *json_body,
                         int *out_http_code);

/* ---- app/offline_downloader.c ---- */
int offline_dl_sweep_stale_parts(const char *cache_dir);
bgm4_offline_dl_t *offline_dl_create(bgm4_ipc_client_t *cli);
void offline_dl_destroy(bgm4_offline_dl_t *dl);
int offline_dl_start(bgm4_offline_dl_t *dl);
void offline_dl_stop(bgm4_offline_dl_t *dl);
int offline_dl_timed_out(const bgm4_offline_dl_t *dl);
int offline_dl_enqueue(bgm4_offline_dl_t *dl, const bgm4_track_t *track);
void offline_dl_cancel_current(bgm4_offline_dl_t *dl);
void offline_dl_get_snapshot(bgm4_offline_dl_t *dl, bgm4_dl_snapshot_t *out);
/* Synchronous single-item helper for deterministic host tests. */
int offline_dl_download_one_sync(bgm4_offline_dl_t *dl, const bgm4_track_t *track,
                                 char *out_local_path, size_t out_sz);

/* ---- app/ui_views.cpp ---- */
typedef struct {
    bgm4_ui_view_t active_view;
    int selected_row;
    int az_index; /* 0..25 ('A'..'Z'), 26 ('#') */
    int az_rail_open;
    int dirty;
    int config_dirty;
    uint64_t config_dirty_gen;
    uint64_t config_posted_gen;
    uint64_t config_ack_base_rev;
    uint32_t config_wait_ticks;
    char status_toast[BGM4_MAX_STR_LEN];
    bgm4_playback_state_t state;
    bgm4_track_t queue[BGM4_QUEUE_MAX_TRACKS];
    uint32_t queue_count;
    bgm4_track_t library[BGM4_QUEUE_MAX_TRACKS];
    uint32_t library_count;
    bgm4_config_t config;
    bgm4_dl_snapshot_t dl;
    int connected;
    uint64_t synced_queue_rev;
    uint64_t synced_server_queue_rev;
    uint64_t synced_library_rev;
    uint64_t synced_config_rev;
    int has_synced_queue;
    int has_synced_library;
    int has_synced_config;
} bgm4_ui_state_t;

void bgm4_ui_init(bgm4_ui_state_t *ui);
void bgm4_ui_apply_theme(void);
void bgm4_ui_sync_from_clients(bgm4_ui_state_t *ui, bgm4_ipc_client_t *cli,
                               bgm4_offline_dl_t *dl);
int bgm4_ui_az_jump(bgm4_ui_state_t *ui, int direction);
int bgm4_ui_toggle_bookmark(bgm4_ui_state_t *ui);
int bgm4_ui_toggle_pin(bgm4_ui_state_t *ui, const char *playlist_id, const char *name);
int bgm4_ui_flush_config_sync(bgm4_ui_state_t *ui, bgm4_ipc_client_t *cli);
int bgm4_ui_handle_input(bgm4_ui_state_t *ui, const bgm4_input_t *in,
                         bgm4_ipc_client_t *cli, bgm4_offline_dl_t *dl);
void bgm4_ui_render(bgm4_ui_state_t *ui);

#ifdef __cplusplus
}
#endif

#endif /* BGM4_APP_INTERNAL_H */
