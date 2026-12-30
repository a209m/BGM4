#ifndef BGM4_IPC_SCHEMA_H
#define BGM4_IPC_SCHEMA_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BGM4_SCHEMA_VERSION       1
#define BGM4_IPC_MAX_BODY_BYTES   (2U * 1024U * 1024U)
#define BGM4_IPC_MAX_HEADER_BYTES 8192U
#define BGM4_IPC_MAX_CLIENTS      8
#define BGM4_IPC_READ_TIMEOUT_MS  5000
#define BGM4_QUEUE_MAX_TRACKS     1000
#define BGM4_MAX_STR_LEN          256
#define BGM4_MAX_URL_LEN          1024
#define BGM4_MAX_PATH_LEN         512
#define BGM4_TOKEN_HEX_LEN        32
#define BGM4_MAX_BOOKMARKS        64
#define BGM4_MAX_PINNED_PLAYLISTS 32
#define BGM4_MAX_RADIO_STATIONS   32

#define BGM4_AUDIO_SAMPLE_RATE    48000
#define BGM4_AUDIO_CHANNELS       2
#define BGM4_AUDIO_GRAIN_FRAMES   1024
#define BGM4_STREAM_RING_BYTES    (512U * 1024U)
#define BGM4_PROBE_WINDOW_BYTES   (64U * 1024U)
#define BGM4_PCM_RING_FRAMES      32768U

#define BGM4_HTTP_OK                    200
#define BGM4_HTTP_BAD_REQUEST           400
#define BGM4_HTTP_UNAUTHORIZED          401
#define BGM4_HTTP_FORBIDDEN             403
#define BGM4_HTTP_NOT_FOUND             404
#define BGM4_HTTP_METHOD_NOT_ALLOWED    405
#define BGM4_HTTP_CONFLICT              409
#define BGM4_HTTP_PAYLOAD_TOO_LARGE     413
#define BGM4_HTTP_INTERNAL_ERROR        500
#define BGM4_HTTP_SERVICE_UNAVAILABLE   503

#define BGM4_HDR_TOKEN "X-BGM4-Token"

/* API Routes */
#define BGM4_ROUTE_HEALTH          "/api/v1/health"
#define BGM4_ROUTE_STATE           "/api/v1/state"
#define BGM4_ROUTE_QUEUE           "/api/v1/queue"
#define BGM4_ROUTE_PLAY            "/api/v1/playback/play"
#define BGM4_ROUTE_PAUSE           "/api/v1/playback/pause"
#define BGM4_ROUTE_TOGGLE          "/api/v1/playback/toggle"
#define BGM4_ROUTE_STOP            "/api/v1/playback/stop"
#define BGM4_ROUTE_NEXT            "/api/v1/playback/next"
#define BGM4_ROUTE_PREV            "/api/v1/playback/prev"
#define BGM4_ROUTE_SEEK            "/api/v1/playback/seek"
#define BGM4_ROUTE_VOLUME          "/api/v1/playback/volume"
#define BGM4_ROUTE_MODE            "/api/v1/playback/mode"
#define BGM4_ROUTE_QUEUE_REPLACE   "/api/v1/queue/replace"
#define BGM4_ROUTE_QUEUE_APPEND    "/api/v1/queue/append"
#define BGM4_ROUTE_QUEUE_REMOVE    "/api/v1/queue/remove"
#define BGM4_ROUTE_QUEUE_CLEAR     "/api/v1/queue/clear"
#define BGM4_ROUTE_CACHE_NOTIFY    "/api/v1/cache/notify"
#define BGM4_ROUTE_LIBRARY_LOCAL   "/api/v1/library/local"
#define BGM4_ROUTE_CONFIG          "/api/v1/config"
#define BGM4_ROUTE_SUBSONIC_BROWSE "/api/v1/subsonic/browse"

/* JSON field names */
#define BGM4_JSON_SCHEMA_VERSION   "schema_version"
#define BGM4_JSON_STATE_REV        "state_rev"
#define BGM4_JSON_QUEUE_REV        "queue_rev"
#define BGM4_JSON_STATUS           "status"
#define BGM4_JSON_VOLUME           "volume"
#define BGM4_JSON_SHUFFLE          "shuffle"
#define BGM4_JSON_REPEAT           "repeat"
#define BGM4_JSON_CURRENT_INDEX    "current_index"
#define BGM4_JSON_POSITION_MS      "position_ms"
#define BGM4_JSON_DURATION_MS      "duration_ms"
#define BGM4_JSON_ICY_TITLE        "icy_title"
#define BGM4_JSON_NOW_PLAYING      "now_playing"
#define BGM4_JSON_TRACKS           "tracks"
#define BGM4_JSON_TRACK_ID         "track_id"
#define BGM4_JSON_SOURCE           "source"
#define BGM4_JSON_CODEC            "codec"
#define BGM4_JSON_TITLE            "title"
#define BGM4_JSON_ARTIST           "artist"
#define BGM4_JSON_ALBUM            "album"
#define BGM4_JSON_URL              "url"
#define BGM4_JSON_LOCAL_PATH       "local_path"
#define BGM4_JSON_ART_PATH         "art_path"
#define BGM4_JSON_SIZE_BYTES       "size_bytes"
#define BGM4_JSON_CACHED           "cached"
#define BGM4_JSON_INDEX            "index"
#define BGM4_JSON_ERROR            "error"
#define BGM4_JSON_OK               "ok"
#define BGM4_JSON_FW_PATCHED       "fw_patched"
#define BGM4_JSON_FW_VERSION       "fw_version"
#define BGM4_JSON_MUSIC_CORE_READY "music_core_ready"
#define BGM4_JSON_RAM_USED_BYTES   "ram_used_bytes"
#define BGM4_JSON_RAM_PEAK_BYTES   "ram_peak_bytes"
#define BGM4_JSON_HAS_PASSWORD     "has_password"
#define BGM4_JSON_SUBSONIC_URL     "subsonic_url"
#define BGM4_JSON_SUBSONIC_USER    "subsonic_user"
#define BGM4_JSON_SUBSONIC_PASS    "subsonic_pass"
#define BGM4_JSON_RADIO_STATIONS   "radio_stations"
#define BGM4_JSON_BOOKMARKS        "bookmarks"
#define BGM4_JSON_PINNED_PLAYLISTS "pinned_playlists"
#define BGM4_JSON_LAST_ERROR       "last_error"
#define BGM4_JSON_MODE             "mode"
#define BGM4_JSON_QUERY            "query"
#define BGM4_JSON_PLAYLIST_ID         "playlist_id"
#define BGM4_JSON_NAME                "name"
#define BGM4_JSON_SERVER_BOOT_ID      "server_boot_id"
#define BGM4_JSON_EXPECTED_TRACK_ID   "expected_track_id" /* Always a JSON string matching track.id. */
#define BGM4_JSON_IS_LIVE             "is_live"
#define BGM4_JSON_RAM_COMMITTED_BYTES "ram_committed_bytes"

typedef enum {
    BGM4_SOURCE_LOCAL = 0,
    BGM4_SOURCE_SUBSONIC = 1,
    BGM4_SOURCE_ICY = 2
} bgm4_source_type_t;

typedef enum {
    BGM4_STATUS_STOPPED = 0,
    BGM4_STATUS_BUFFERING = 1,
    BGM4_STATUS_PLAYING = 2,
    BGM4_STATUS_PAUSED = 3,
    BGM4_STATUS_ERROR = 4
} bgm4_status_t;

typedef enum {
    BGM4_REPEAT_OFF = 0,
    BGM4_REPEAT_ONE = 1,
    BGM4_REPEAT_ALL = 2
} bgm4_repeat_mode_t;

typedef enum {
    BGM4_CODEC_UNKNOWN = 0,
    BGM4_CODEC_MP3 = 1,
    BGM4_CODEC_FLAC = 2,
    BGM4_CODEC_WAV = 3,
    BGM4_CODEC_VORBIS = 4
} bgm4_audio_codec_t;

typedef struct {
    char id[BGM4_MAX_STR_LEN];
    bgm4_source_type_t source;
    bgm4_audio_codec_t codec;
    char title[BGM4_MAX_STR_LEN];
    char artist[BGM4_MAX_STR_LEN];
    char album[BGM4_MAX_STR_LEN];
    char url[BGM4_MAX_URL_LEN]; /* Never persisted with OpenSubsonic auth token/salt. */
    char local_path[BGM4_MAX_PATH_LEN];
    char art_path[BGM4_MAX_PATH_LEN];
    uint32_t duration_ms;
    uint64_t size_bytes;
    int cached;
} bgm4_track_t;

typedef struct {
    uint32_t schema_version;
    uint64_t state_rev;
    uint64_t queue_rev;
    bgm4_status_t status;
    int volume; /* 0..100 */
    int shuffle;
    bgm4_repeat_mode_t repeat;
    int current_index; /* -1 when empty */
    uint32_t position_ms;
    uint32_t duration_ms;
    uint32_t queue_count;
    char icy_title[BGM4_MAX_STR_LEN];
    char last_error[BGM4_MAX_STR_LEN];
    bgm4_track_t now_playing;
    int has_now_playing;
    int fw_patched;
    uint32_t fw_version;
    int music_core_ready;
    uint64_t ram_used_bytes;
    uint64_t ram_peak_bytes;
    char server_boot_id[BGM4_TOKEN_HEX_LEN + 1];
    int is_live;
    uint64_t ram_committed_bytes;
} bgm4_playback_state_t;

typedef struct {
    char name[BGM4_MAX_STR_LEN];
    char url[BGM4_MAX_URL_LEN];
} bgm4_radio_station_t;

typedef struct {
    char track_id[BGM4_MAX_STR_LEN];
    char title[BGM4_MAX_STR_LEN];
    uint32_t position_ms;
} bgm4_bookmark_t;

typedef struct {
    char id[BGM4_MAX_STR_LEN];
    char name[BGM4_MAX_STR_LEN];
} bgm4_pinned_playlist_t;

typedef struct {
    char subsonic_url[BGM4_MAX_URL_LEN];
    char subsonic_user[BGM4_MAX_STR_LEN];
    char subsonic_pass[BGM4_MAX_STR_LEN]; /* Never emitted by GET /api/v1/config. */
    int has_password;
    bgm4_radio_station_t stations[BGM4_MAX_RADIO_STATIONS];
    uint32_t station_count;
    bgm4_bookmark_t bookmarks[BGM4_MAX_BOOKMARKS];
    uint32_t bookmark_count;
    bgm4_pinned_playlist_t pinned[BGM4_MAX_PINNED_PLAYLISTS];
    uint32_t pinned_count;
} bgm4_config_t;

#ifdef __cplusplus
}
#endif

#endif /* BGM4_IPC_SCHEMA_H */
