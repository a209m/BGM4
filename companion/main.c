#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "companion/companion_internal.h"
#include "common/atomic_file.h"
#include "common/paths.h"
#include "cJSON.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__) && !defined(__ORBIS__)
#include <sys/random.h>
#endif

#ifdef __ORBIS__
#include <orbis/Sysmodule.h>
/* Verified against shadPS4 SystemService ABI; OpenOrbis SystemService.h declares untyped void fn(). */
typedef struct {
    int32_t event_type;
    uint8_t param[8192];
} bgm4_orbis_sys_event_t;
#define BGM4_ORBIS_SYS_EVENT_ON_RESUME 0x10000000
extern int32_t sceSystemServiceReceiveEvent(bgm4_orbis_sys_event_t *event);
#endif

struct bgm4_daemon_ctx {
    bgm4_daemon_opts_t opts;
    uint16_t ipc_port;
    char token[BGM4_TOKEN_HEX_LEN + 1];
    _Atomic int shutdown_requested;
    pthread_mutex_t cmd_mu;
    int cmd_mu_inited;
    pthread_mutex_t meta_mu;
    int meta_mu_inited;
    uint64_t last_meta_rev;
    int resume_after_suspend;
    bgm4_status_t suspend_prev_status;
    _Atomic int started;
    _Atomic int stop_timed_out;
    bgm4_queue_state_t *queue;
    bgm4_music_core_t *music_core;
    bgm4_stream_ring_t ring;
    int ring_inited;
    bgm4_audio_engine_t *audio;
    bgm4_net_loader_t *loader;
    bgm4_ipc_server_t *ipc;
};

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static uint32_t remaining_budget_ms(uint64_t deadline_ms) {
    uint64_t now = monotonic_ms();
    if (now >= deadline_ms) {
        return 1U; /* Never pass 0 (infinite wait) to *_join(). */
    }
    uint64_t rem = deadline_ms - now;
    return (rem == 0U) ? 1U : (uint32_t)rem;
}

static void generate_token_hex(char out[BGM4_TOKEN_HEX_LEN + 1]) {
    static const char k_hex[] = "0123456789abcdef";
    unsigned char raw[16];
    size_t got = 0;

#if defined(__linux__) && !defined(__ORBIS__)
    while (got < sizeof(raw)) {
        ssize_t r = getrandom(raw + got, sizeof(raw) - got, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        got += (size_t)r;
    }
#endif
    if (got < sizeof(raw)) {
        int fd = open("/dev/urandom", O_RDONLY);
        if (fd >= 0) {
            while (got < sizeof(raw)) {
                ssize_t r = read(fd, raw + got, sizeof(raw) - got);
                if (r < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (r == 0) break;
                got += (size_t)r;
            }
            close(fd);
        }
    }
    if (got < sizeof(raw)) {
        bgm4_log(BGM4_LOG_WARN, "CSPRNG unavailable, mixing clock fallback for IPC token");
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        uint64_t s = (uint64_t)ts.tv_nsec ^ ((uint64_t)ts.tv_sec << 32) ^
                     ((uint64_t)getpid() << 16) ^ (uint64_t)(uintptr_t)out;
        while (got < sizeof(raw)) {
            s ^= s << 13;
            s ^= s >> 7;
            s ^= s << 17;
            raw[got++] = (unsigned char)(s & 0xFFU);
        }
    }
    for (size_t i = 0; i < sizeof(raw); i++) {
        out[i * 2] = k_hex[(raw[i] >> 4) & 0xFU];
        out[i * 2 + 1] = k_hex[raw[i] & 0xFU];
    }
    out[BGM4_TOKEN_HEX_LEN] = '\0';
}

static void push_metadata_snap(bgm4_daemon_ctx_t *ctx, const bgm4_playback_state_t *st) {
    if (!ctx || !st || !ctx->music_core || !ctx->meta_mu_inited) {
        return;
    }
    pthread_mutex_lock(&ctx->meta_mu);
    if (st->state_rev >= ctx->last_meta_rev) {
        ctx->last_meta_rev = st->state_rev;
        music_core_notify_metadata(ctx->music_core, st);
    }
    pthread_mutex_unlock(&ctx->meta_mu);
}

static pthread_once_t g_cjson_hooks_once = PTHREAD_ONCE_INIT;

static void init_cjson_hooks_once(void) {
    cJSON_Hooks hooks;
    hooks.malloc_fn = bgm4_tracked_alloc;
    hooks.free_fn = bgm4_tracked_free;
    cJSON_InitHooks(&hooks);
}

bgm4_daemon_ctx_t *bgm4_daemon_create(const bgm4_daemon_opts_t *opts) {
    (void)bgm4_stdio_lock_init();
#ifdef __ORBIS__
    if (sceSysmoduleIsLoaded(ORBIS_SYSMODULE_RANDOM) != 0) {
        int rnd_rc = sceSysmoduleLoadModule(ORBIS_SYSMODULE_RANDOM);
        if (rnd_rc != 0) {
            bgm4_log(BGM4_LOG_WARN,
                     "sceSysmoduleLoadModule(ORBIS_SYSMODULE_RANDOM) failed: 0x%08X",
                     (unsigned int)rnd_rc);
        }
    }
#endif
    pthread_once(&g_cjson_hooks_once, init_cjson_hooks_once);
    int heap_rc = bgm4_flex_heap_init(BGM4_COMPANION_HEAP_BUDGET);
    if (heap_rc != 0) {
        bgm4_log(BGM4_LOG_ERROR, "flex heap init failed: %d", heap_rc);
        return NULL;
    }
    bgm4_daemon_ctx_t *ctx = (bgm4_daemon_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) {
        bgm4_flex_heap_destroy();
        return NULL;
    }
    if (opts) {
        ctx->opts = *opts;
    }
    if (pthread_mutex_init(&ctx->cmd_mu, NULL) != 0) {
        free(ctx);
        bgm4_flex_heap_destroy();
        return NULL;
    }
    ctx->cmd_mu_inited = 1;
    if (pthread_mutex_init(&ctx->meta_mu, NULL) != 0) {
        pthread_mutex_destroy(&ctx->cmd_mu);
        free(ctx);
        bgm4_flex_heap_destroy();
        return NULL;
    }
    ctx->meta_mu_inited = 1;
    atomic_init(&ctx->shutdown_requested, 0);
    atomic_init(&ctx->started, 0);
    atomic_init(&ctx->stop_timed_out, 0);
    ctx->ipc_port = (ctx->opts.ipc_port != 0) ? ctx->opts.ipc_port : (uint16_t)BGM4_IPC_PORT;
    if (ctx->opts.shutdown_budget_ms == 0) {
        ctx->opts.shutdown_budget_ms = 2200U;
    }

    /* Escape sandbox BEFORE touching /data/bgm4 or /dev/urandom. */
    int fw_patched = 0;
    uint32_t fw_ver = 0;
    if (!ctx->opts.skip_ucred) {
        bgm4_ucred_result_t urc = bgm4_ucred_apply(ctx->opts.ucred_ops, &fw_ver);
        if (urc == BGM4_UCRED_OK || urc == BGM4_UCRED_ALREADY_PRIVILEGED) {
            fw_patched = 1;
        } else {
            bgm4_log(BGM4_LOG_WARN,
                     "ucred patch skipped/failed (rc=%d, fw=0x%08x); running degraded",
                     (int)urc, (unsigned)fw_ver);
        }
    }

    int dir_rc = bgm4_ensure_dirs();
    if (dir_rc != 0) {
        bgm4_log(BGM4_LOG_WARN, "ensure_dirs returned %d (continuing degraded)", dir_rc);
    }

    generate_token_hex(ctx->token);

    if (stream_ring_init(&ctx->ring) != 0) {
        bgm4_log(BGM4_LOG_ERROR, "stream_ring_init failed");
        goto fail;
    }
    ctx->ring_inited = 1;

    ctx->queue = queue_state_create();
    if (!ctx->queue) {
        goto fail;
    }
    (void)queue_state_load_disk(ctx->queue);

    ctx->music_core = music_core_create();
    if (!ctx->music_core) {
        goto fail;
    }
    queue_state_set_runtime_info(ctx->queue, fw_patched, fw_ver,
                                 music_core_is_ready(ctx->music_core));

    ctx->audio = audio_engine_create(ctx, &ctx->ring);
    if (!ctx->audio) {
        goto fail;
    }
    bgm4_playback_state_t st;
    queue_state_get_snapshot(ctx->queue, &st);
    audio_engine_set_volume(ctx->audio, st.volume);

    ctx->loader = net_loader_create(ctx, &ctx->ring);
    if (!ctx->loader) {
        goto fail;
    }

    ctx->ipc = ipc_server_create(ctx, ctx->ipc_port, ctx->token);
    if (!ctx->ipc) {
        goto fail;
    }
    return ctx;

fail:
    bgm4_daemon_destroy(ctx);
    bgm4_flex_heap_destroy();
    return NULL;
}

int bgm4_daemon_start(bgm4_daemon_ctx_t *ctx) {
    if (!ctx) {
        return -EINVAL;
    }
    if (atomic_load(&ctx->started)) {
        return 0;
    }
    atomic_store(&ctx->shutdown_requested, 0);

    int rc = ipc_server_bind(ctx->ipc);
    if (rc != 0) {
        bgm4_log(BGM4_LOG_ERROR, "ipc_server_bind failed: %d", rc);
        return rc;
    }
    (void)unlink(BGM4_TOKEN_PATH);

    rc = ipc_server_start(ctx->ipc);
    if (rc != 0) {
        bgm4_log(BGM4_LOG_ERROR, "ipc_server_start failed: %d", rc);
        return rc;
    }
    int tok_rc = bgm4_atomic_write_file(BGM4_TOKEN_PATH, ctx->token, BGM4_TOKEN_HEX_LEN, 0600);
    if (tok_rc != 0) {
        bgm4_log(BGM4_LOG_WARN, "failed to write token file %s: %d", BGM4_TOKEN_PATH, tok_rc);
    }
    rc = net_loader_start(ctx->loader);
    if (rc != 0) {
        bgm4_log(BGM4_LOG_ERROR, "net_loader_start failed: %d", rc);
        (void)unlink(BGM4_TOKEN_PATH);
        ipc_server_request_stop(ctx->ipc);
        if (ipc_server_join(ctx->ipc, 500U) != 0) {
            bgm4_log(BGM4_LOG_WARN, "ipc_server_join timed out during start unwind");
            atomic_store(&ctx->stop_timed_out, 1);
        }
        return rc;
    }
    rc = audio_engine_start(ctx->audio);
    if (rc != 0) {
        bgm4_log(BGM4_LOG_ERROR, "audio_engine_start failed: %d", rc);
        (void)unlink(BGM4_TOKEN_PATH);
        net_loader_request_stop(ctx->loader);
        ipc_server_request_stop(ctx->ipc);
        if (ipc_server_join(ctx->ipc, 500U) != 0) {
            bgm4_log(BGM4_LOG_WARN, "ipc_server_join timed out during start unwind");
            atomic_store(&ctx->stop_timed_out, 1);
        }
        if (net_loader_join(ctx->loader, 500U) != 0) {
            bgm4_log(BGM4_LOG_WARN, "net_loader_join timed out during start unwind");
            atomic_store(&ctx->stop_timed_out, 1);
        }
        return rc;
    }
    atomic_store(&ctx->started, 1);
    return 0;
}

void bgm4_daemon_request_terminate(bgm4_daemon_ctx_t *ctx) {
    if (!ctx) {
        return;
    }
    atomic_store(&ctx->shutdown_requested, 1);
    if (ctx->music_core) {
        music_core_wake(ctx->music_core);
    }
}

int bgm4_daemon_stop(bgm4_daemon_ctx_t *ctx, uint32_t timeout_ms) {
    if (!ctx) {
        return -EINVAL;
    }
    uint32_t budget = timeout_ms ? timeout_ms : ctx->opts.shutdown_budget_ms;
    if (budget == 0) {
        budget = 2200U;
    }
    uint64_t deadline = monotonic_ms() + budget;

    atomic_store(&ctx->shutdown_requested, 1);
    if (ctx->music_core) {
        music_core_wake(ctx->music_core);
    }

    int rc = 0;
    if (atomic_load(&ctx->started)) {
        /* Signal all workers first so teardown runs concurrently, then join T4 -> T3 -> T2. */
        if (ctx->ipc) ipc_server_request_stop(ctx->ipc);
        if (ctx->loader) net_loader_request_stop(ctx->loader);
        if (ctx->audio) audio_engine_request_stop(ctx->audio);
        if (ctx->ring_inited) stream_ring_wake(&ctx->ring);

        if (ctx->ipc) {
            uint32_t ipc_lim = remaining_budget_ms(deadline);
            uint32_t ipc_cap = budget / 2U;
            if (ipc_cap == 0U) {
                ipc_cap = 1U;
            }
            if (ipc_lim > ipc_cap) {
                ipc_lim = ipc_cap;
            }
            if (ipc_server_join(ctx->ipc, ipc_lim) != 0) {
                bgm4_log(BGM4_LOG_WARN, "ipc_server_join timed out");
                rc = -ETIMEDOUT;
            }
        }
        if (ctx->loader) {
            uint32_t nl_rem = remaining_budget_ms(deadline);
            uint32_t nl_lim = nl_rem / 2U;
            if (nl_lim == 0U) {
                nl_lim = 1U;
            }
            if (net_loader_join(ctx->loader, nl_lim) != 0) {
                bgm4_log(BGM4_LOG_WARN, "net_loader_join timed out");
                rc = -ETIMEDOUT;
            }
        }
        if (ctx->audio && audio_engine_join(ctx->audio, remaining_budget_ms(deadline)) != 0) {
            bgm4_log(BGM4_LOG_WARN, "audio_engine_join timed out");
            rc = -ETIMEDOUT;
        }
        if (rc == 0) {
            atomic_store(&ctx->started, 0);
            atomic_store(&ctx->stop_timed_out, 0);
        } else {
            atomic_store(&ctx->stop_timed_out, 1);
        }
    }

    (void)unlink(BGM4_TOKEN_PATH);

    if (ctx->queue && monotonic_ms() + 150U < deadline) {
        int frc = queue_state_flush_if_dirty(ctx->queue, 1);
        if (frc != 0) {
            bgm4_log(BGM4_LOG_WARN, "final state.json flush failed: %d", frc);
        }
    } else if (ctx->queue) {
        bgm4_log(BGM4_LOG_WARN, "skipping final state.json flush near shutdown deadline");
    }
    return rc;
}

void bgm4_daemon_destroy(bgm4_daemon_ctx_t *ctx) {
    if (!ctx) {
        return;
    }
    if (atomic_load(&ctx->stop_timed_out)) {
        bgm4_log(BGM4_LOG_WARN, "daemon destroy skipping free after previous stop timeout");
        return;
    }
    if (atomic_load(&ctx->started)) {
        int stop_rc = bgm4_daemon_stop(ctx, ctx->opts.shutdown_budget_ms);
        if (stop_rc != 0 || atomic_load(&ctx->stop_timed_out)) {
            bgm4_log(BGM4_LOG_WARN,
                     "daemon destroy skipping free while worker join timed out (rc=%d)",
                     stop_rc);
            return;
        }
    }
    if (ctx->ipc) ipc_server_destroy(ctx->ipc);
    if (ctx->loader) net_loader_destroy(ctx->loader);
    if (ctx->audio) audio_engine_destroy(ctx->audio);
    if (ctx->ring_inited) stream_ring_destroy(&ctx->ring);
    if (ctx->music_core) music_core_destroy(ctx->music_core);
    if (ctx->queue) queue_state_destroy(ctx->queue);
    if (ctx->meta_mu_inited) pthread_mutex_destroy(&ctx->meta_mu);
    if (ctx->cmd_mu_inited) pthread_mutex_destroy(&ctx->cmd_mu);
    free(ctx);
}

bgm4_queue_state_t *bgm4_daemon_queue(bgm4_daemon_ctx_t *ctx) {
    return ctx ? ctx->queue : NULL;
}

bgm4_music_core_t *bgm4_daemon_music_core(bgm4_daemon_ctx_t *ctx) {
    return ctx ? ctx->music_core : NULL;
}

bgm4_audio_engine_t *bgm4_daemon_audio(bgm4_daemon_ctx_t *ctx) {
    return ctx ? ctx->audio : NULL;
}

bgm4_net_loader_t *bgm4_daemon_loader(bgm4_daemon_ctx_t *ctx) {
    return ctx ? ctx->loader : NULL;
}

bgm4_stream_ring_t *bgm4_daemon_ring(bgm4_daemon_ctx_t *ctx) {
    return ctx ? &ctx->ring : NULL;
}

const char *bgm4_daemon_token(const bgm4_daemon_ctx_t *ctx) {
    return ctx ? ctx->token : "";
}

int bgm4_daemon_is_shutting_down(const bgm4_daemon_ctx_t *ctx) {
    return ctx ? atomic_load(&ctx->shutdown_requested) : 1;
}

static int cmd_play_track_locked(bgm4_daemon_ctx_t *ctx, const bgm4_track_t *track,
                                 uint32_t seek_ms, bgm4_playback_state_t *out_st,
                                 int *out_need_push) {
    if (out_need_push) {
        *out_need_push = 0;
    }
    if (atomic_load(&ctx->shutdown_requested)) {
        return -ECANCELED;
    }

    ctx->resume_after_suspend = 0;
    ctx->suspend_prev_status = BGM4_STATUS_STOPPED;
    uint32_t epoch = stream_ring_reset(&ctx->ring, (int)track->codec);
    queue_state_set_status(ctx->queue, BGM4_STATUS_BUFFERING, NULL);
    queue_state_set_position(ctx->queue, seek_ms, track->duration_ms);
    if (seek_ms == 0) {
        queue_state_set_icy_title(ctx->queue, "");
    }

    audio_engine_on_track_begin(ctx->audio, epoch, track->codec, seek_ms);
    audio_engine_set_paused(ctx->audio, 0);

    bgm4_loader_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.type = BGM4_LOADER_CMD_LOAD_TRACK;
    cmd.epoch = epoch;
    cmd.seek_ms = seek_ms;
    cmd.track = *track;

    int rc = net_loader_submit_cmd(ctx->loader, &cmd);
    if (rc != 0) {
        audio_engine_on_track_stop(ctx->audio);
        queue_state_set_status(ctx->queue, BGM4_STATUS_ERROR, "loader submit failed");
        if (out_st && out_need_push) {
            queue_state_get_snapshot(ctx->queue, out_st);
            *out_need_push = 1;
        }
        return rc;
    }
    if (out_st && out_need_push) {
        queue_state_get_snapshot(ctx->queue, out_st);
        *out_need_push = 1;
    }
    return 0;
}

static int cmd_stop_locked(bgm4_daemon_ctx_t *ctx, bgm4_playback_state_t *out_st,
                           int *out_need_push) {
    ctx->resume_after_suspend = 0;
    ctx->suspend_prev_status = BGM4_STATUS_STOPPED;
    uint32_t epoch = stream_ring_reset(&ctx->ring, BGM4_CODEC_UNKNOWN);
    bgm4_loader_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.type = BGM4_LOADER_CMD_STOP;
    cmd.epoch = epoch;
    (void)net_loader_submit_cmd(ctx->loader, &cmd);

    audio_engine_on_track_stop(ctx->audio);
    queue_state_set_status(ctx->queue, BGM4_STATUS_STOPPED, NULL);
    queue_state_set_position(ctx->queue, 0, 0);
    if (out_st && out_need_push) {
        queue_state_get_snapshot(ctx->queue, out_st);
        *out_need_push = 1;
    }
    return 0;
}

static int cmd_next_locked(bgm4_daemon_ctx_t *ctx, int user_initiated,
                           bgm4_playback_state_t *out_st, int *out_need_push) {
    if (out_need_push) {
        *out_need_push = 0;
    }
    bgm4_track_t next;
    int has_next = 0;
    int rc = queue_state_advance(ctx->queue, 1, user_initiated, &next, &has_next);
    if (rc != 0) {
        return rc;
    }
    if (has_next) {
        return cmd_play_track_locked(ctx, &next, 0, out_st, out_need_push);
    }
    return cmd_stop_locked(ctx, out_st, out_need_push);
}

int bgm4_daemon_cmd_play_track(bgm4_daemon_ctx_t *ctx, const bgm4_track_t *track,
                               uint32_t seek_ms) {
    if (!ctx || !track) {
        return -EINVAL;
    }
    bgm4_playback_state_t st;
    int need_push = 0;
    pthread_mutex_lock(&ctx->cmd_mu);
    int rc = cmd_play_track_locked(ctx, track, seek_ms, &st, &need_push);
    pthread_mutex_unlock(&ctx->cmd_mu);
    if (need_push) {
        push_metadata_snap(ctx, &st);
    }
    return rc;
}

int bgm4_daemon_cmd_stop(bgm4_daemon_ctx_t *ctx) {
    if (!ctx) {
        return -EINVAL;
    }
    bgm4_playback_state_t st;
    int need_push = 0;
    pthread_mutex_lock(&ctx->cmd_mu);
    int rc = cmd_stop_locked(ctx, &st, &need_push);
    pthread_mutex_unlock(&ctx->cmd_mu);
    if (need_push) {
        push_metadata_snap(ctx, &st);
    }
    return rc;
}

int bgm4_daemon_cmd_pause(bgm4_daemon_ctx_t *ctx, int paused) {
    if (!ctx) {
        return -EINVAL;
    }
    bgm4_playback_state_t st;
    pthread_mutex_lock(&ctx->cmd_mu);
    if (atomic_load(&ctx->shutdown_requested)) {
        pthread_mutex_unlock(&ctx->cmd_mu);
        return -ECANCELED;
    }
    queue_state_get_snapshot(ctx->queue, &st);
    if (!st.has_now_playing || st.status == BGM4_STATUS_STOPPED ||
        st.status == BGM4_STATUS_ERROR) {
        pthread_mutex_unlock(&ctx->cmd_mu);
        return -EAGAIN;
    }
    if (paused) {
        ctx->resume_after_suspend = 0;
        ctx->suspend_prev_status = BGM4_STATUS_STOPPED;
    }
    audio_engine_set_paused(ctx->audio, paused ? 1 : 0);
    queue_state_set_status(ctx->queue, paused ? BGM4_STATUS_PAUSED : BGM4_STATUS_PLAYING, NULL);
    queue_state_get_snapshot(ctx->queue, &st);
    pthread_mutex_unlock(&ctx->cmd_mu);
    push_metadata_snap(ctx, &st);
    return 0;
}

int bgm4_daemon_cmd_next(bgm4_daemon_ctx_t *ctx, int user_initiated) {
    if (!ctx) {
        return -EINVAL;
    }
    bgm4_playback_state_t st;
    int need_push = 0;
    pthread_mutex_lock(&ctx->cmd_mu);
    int rc = cmd_next_locked(ctx, user_initiated, &st, &need_push);
    pthread_mutex_unlock(&ctx->cmd_mu);
    if (need_push) {
        push_metadata_snap(ctx, &st);
    }
    return rc;
}

int bgm4_daemon_cmd_prev(bgm4_daemon_ctx_t *ctx) {
    if (!ctx) {
        return -EINVAL;
    }
    bgm4_playback_state_t st;
    int need_push = 0;
    pthread_mutex_lock(&ctx->cmd_mu);
    bgm4_track_t prev;
    int has_prev = 0;
    int rc = queue_state_advance(ctx->queue, -1, 1, &prev, &has_prev);
    if (rc == 0) {
        rc = has_prev ? cmd_play_track_locked(ctx, &prev, 0, &st, &need_push)
                      : cmd_stop_locked(ctx, &st, &need_push);
    }
    pthread_mutex_unlock(&ctx->cmd_mu);
    if (need_push) {
        push_metadata_snap(ctx, &st);
    }
    return rc;
}

int bgm4_daemon_cmd_seek_checked(bgm4_daemon_ctx_t *ctx, uint32_t pos_ms,
                                 const char *expected_track_id) {
    if (!ctx) {
        return -EINVAL;
    }
    bgm4_playback_state_t push_st;
    int need_push = 0;
    pthread_mutex_lock(&ctx->cmd_mu);
    bgm4_playback_state_t st;
    queue_state_get_snapshot(ctx->queue, &st);
    int rc;
    if (!st.has_now_playing ||
        (expected_track_id && expected_track_id[0] != '\0' &&
         strcmp(st.now_playing.id, expected_track_id) != 0)) {
        rc = -EAGAIN;
    } else if (st.now_playing.source == BGM4_SOURCE_ICY || st.is_live) {
        rc = -ENOTSUP;
    } else {
        rc = cmd_play_track_locked(ctx, &st.now_playing, pos_ms, &push_st, &need_push);
    }
    pthread_mutex_unlock(&ctx->cmd_mu);
    if (need_push) {
        push_metadata_snap(ctx, &push_st);
    }
    return rc;
}

int bgm4_daemon_cmd_seek(bgm4_daemon_ctx_t *ctx, uint32_t pos_ms) {
    return bgm4_daemon_cmd_seek_checked(ctx, pos_ms, NULL);
}

int bgm4_daemon_cmd_volume(bgm4_daemon_ctx_t *ctx, int volume) {
    if (!ctx) {
        return -EINVAL;
    }
    pthread_mutex_lock(&ctx->cmd_mu);
    int rc = queue_state_set_volume(ctx->queue, volume);
    if (rc == 0) {
        bgm4_playback_state_t st;
        queue_state_get_snapshot(ctx->queue, &st);
        audio_engine_set_volume(ctx->audio, st.volume);
        pthread_mutex_unlock(&ctx->cmd_mu);
        push_metadata_snap(ctx, &st);
        return 0;
    }
    pthread_mutex_unlock(&ctx->cmd_mu);
    return rc;
}

int bgm4_daemon_cmd_mode(bgm4_daemon_ctx_t *ctx, int shuffle, bgm4_repeat_mode_t repeat) {
    if (!ctx) {
        return -EINVAL;
    }
    bgm4_playback_state_t st;
    int need_push = 0;
    pthread_mutex_lock(&ctx->cmd_mu);
    int rc = queue_state_set_mode(ctx->queue, shuffle, repeat);
    if (rc == 0) {
        queue_state_get_snapshot(ctx->queue, &st);
        need_push = 1;
    }
    pthread_mutex_unlock(&ctx->cmd_mu);
    if (need_push) {
        push_metadata_snap(ctx, &st);
    }
    return rc;
}

int bgm4_daemon_cmd_remove_index(bgm4_daemon_ctx_t *ctx, int index) {
    if (!ctx || index < 0) {
        return -EINVAL;
    }
    bgm4_playback_state_t push_st;
    int need_push = 0;
    pthread_mutex_lock(&ctx->cmd_mu);
    bgm4_playback_state_t st;
    queue_state_get_snapshot(ctx->queue, &st);
    int was_active = (st.status == BGM4_STATUS_PLAYING || st.status == BGM4_STATUS_BUFFERING);
    int removed_current = 0;
    int rc = queue_state_remove(ctx->queue, index, &removed_current);
    if (rc == 0 && removed_current) {
        queue_state_get_snapshot(ctx->queue, &st);
        if (st.has_now_playing && was_active) {
            (void)cmd_play_track_locked(ctx, &st.now_playing, 0, &push_st, &need_push);
        } else {
            (void)cmd_stop_locked(ctx, &push_st, &need_push);
        }
    }
    pthread_mutex_unlock(&ctx->cmd_mu);
    if (need_push) {
        push_metadata_snap(ctx, &push_st);
    }
    return rc;
}

void bgm4_daemon_on_position(bgm4_daemon_ctx_t *ctx, uint32_t epoch, uint32_t pos_ms) {
    if (!ctx || epoch == 0U || atomic_load(&ctx->shutdown_requested)) {
        return;
    }
    if (pthread_mutex_trylock(&ctx->cmd_mu) != 0) {
        return;
    }
    if (!atomic_load(&ctx->shutdown_requested) &&
        epoch == atomic_load_explicit(&ctx->ring.epoch, memory_order_acquire)) {
        bgm4_playback_state_t snap;
        queue_state_get_snapshot(ctx->queue, &snap);
        queue_state_set_position(ctx->queue, pos_ms, snap.duration_ms);
    }
    pthread_mutex_unlock(&ctx->cmd_mu);
}

void bgm4_daemon_on_track_eof(bgm4_daemon_ctx_t *ctx, uint32_t epoch) {
    if (!ctx || atomic_load(&ctx->shutdown_requested)) {
        return;
    }
    bgm4_playback_state_t st;
    int need_push = 0;
    pthread_mutex_lock(&ctx->cmd_mu);
    if (!atomic_load(&ctx->shutdown_requested) && epoch == atomic_load(&ctx->ring.epoch)) {
        (void)cmd_next_locked(ctx, 0, &st, &need_push);
    }
    pthread_mutex_unlock(&ctx->cmd_mu);
    if (need_push) {
        push_metadata_snap(ctx, &st);
    }
}

void bgm4_daemon_on_track_error(bgm4_daemon_ctx_t *ctx, uint32_t epoch, const char *err_msg) {
    if (!ctx || atomic_load(&ctx->shutdown_requested)) {
        return;
    }
    bgm4_playback_state_t st;
    int need_push = 0;
    pthread_mutex_lock(&ctx->cmd_mu);
    if (!atomic_load(&ctx->shutdown_requested) && epoch == atomic_load(&ctx->ring.epoch)) {
        audio_engine_on_track_stop(ctx->audio);
        queue_state_set_status(ctx->queue, BGM4_STATUS_ERROR, err_msg ? err_msg : "playback error");
        queue_state_get_snapshot(ctx->queue, &st);
        need_push = 1;
    }
    pthread_mutex_unlock(&ctx->cmd_mu);
    if (need_push) {
        push_metadata_snap(ctx, &st);
    }
}

void bgm4_daemon_on_icy_title(bgm4_daemon_ctx_t *ctx, uint32_t epoch, const char *title) {
    if (!ctx || !title || atomic_load(&ctx->shutdown_requested)) {
        return;
    }
    bgm4_playback_state_t st;
    int need_push = 0;
    pthread_mutex_lock(&ctx->cmd_mu);
    if (!atomic_load(&ctx->shutdown_requested) &&
        epoch != 0U &&
        epoch == atomic_load_explicit(&ctx->ring.epoch, memory_order_acquire)) {
        queue_state_set_icy_title(ctx->queue, title);
        queue_state_get_snapshot(ctx->queue, &st);
        need_push = 1;
    }
    pthread_mutex_unlock(&ctx->cmd_mu);
    if (need_push) {
        push_metadata_snap(ctx, &st);
    }
}

int bgm4_daemon_on_playing(bgm4_daemon_ctx_t *ctx, uint32_t epoch) {
    if (!ctx || epoch == 0U || atomic_load(&ctx->shutdown_requested)) {
        return 0;
    }
    bgm4_playback_state_t st;
    int need_push = 0;
    int active_playing = 0;
    pthread_mutex_lock(&ctx->cmd_mu);
    if (!atomic_load(&ctx->shutdown_requested) && ctx->queue && ctx->ring_inited &&
        atomic_load_explicit(&ctx->ring.epoch, memory_order_acquire) == epoch &&
        (!ctx->audio || !audio_engine_is_paused(ctx->audio))) {
        queue_state_get_snapshot(ctx->queue, &st);
        if (st.status == BGM4_STATUS_BUFFERING) {
            queue_state_set_status(ctx->queue, BGM4_STATUS_PLAYING, NULL);
            queue_state_get_snapshot(ctx->queue, &st);
            need_push = 1;
            active_playing = 1;
        } else if (st.status == BGM4_STATUS_PLAYING) {
            active_playing = 1;
        }
    }
    pthread_mutex_unlock(&ctx->cmd_mu);
    if (need_push) {
        push_metadata_snap(ctx, &st);
    }
    return active_playing;
}

void bgm4_daemon_on_suspend(bgm4_daemon_ctx_t *ctx) {
    if (!ctx) {
        return;
    }
    bgm4_playback_state_t st;
    int need_push = 0;
    pthread_mutex_lock(&ctx->cmd_mu);
    if (!atomic_load(&ctx->shutdown_requested) && ctx->queue) {
        queue_state_get_snapshot(ctx->queue, &st);
        if (st.status == BGM4_STATUS_PLAYING || st.status == BGM4_STATUS_BUFFERING) {
            ctx->resume_after_suspend = 1;
            ctx->suspend_prev_status = st.status;
            if (ctx->audio) {
                audio_engine_set_paused(ctx->audio, 1);
            }
            queue_state_set_status(ctx->queue, BGM4_STATUS_PAUSED, NULL);
            queue_state_get_snapshot(ctx->queue, &st);
            need_push = 1;
        } else if (ctx->resume_after_suspend && st.status == BGM4_STATUS_PAUSED) {
            /* Double-suspend idempotency: preserve prior resume latch and status. */
        } else {
            ctx->resume_after_suspend = 0;
            ctx->suspend_prev_status = BGM4_STATUS_STOPPED;
        }
    } else {
        ctx->resume_after_suspend = 0;
        ctx->suspend_prev_status = BGM4_STATUS_STOPPED;
    }
    pthread_mutex_unlock(&ctx->cmd_mu);
    if (need_push) {
        push_metadata_snap(ctx, &st);
    }
    if (ctx->queue) {
        (void)queue_state_flush_if_dirty(ctx->queue, 1);
    }
}

void bgm4_daemon_on_resume(bgm4_daemon_ctx_t *ctx) {
    if (!ctx) {
        return;
    }
    if (ctx->loader) {
        net_loader_notify_wake(ctx->loader);
    }
    bgm4_playback_state_t st;
    int need_push = 0;
    pthread_mutex_lock(&ctx->cmd_mu);
    if (!atomic_load(&ctx->shutdown_requested) && ctx->resume_after_suspend) {
        bgm4_status_t target = (ctx->suspend_prev_status == BGM4_STATUS_BUFFERING)
                                   ? BGM4_STATUS_BUFFERING
                                   : BGM4_STATUS_PLAYING;
        ctx->resume_after_suspend = 0;
        ctx->suspend_prev_status = BGM4_STATUS_STOPPED;
        if (ctx->queue) {
            queue_state_get_snapshot(ctx->queue, &st);
            if (st.status == BGM4_STATUS_PAUSED && st.has_now_playing) {
                if (ctx->audio) {
                    audio_engine_set_paused(ctx->audio, 0);
                }
                queue_state_set_status(ctx->queue, target, NULL);
                queue_state_get_snapshot(ctx->queue, &st);
                need_push = 1;
            }
        }
    }
    pthread_mutex_unlock(&ctx->cmd_mu);
    if (need_push) {
        push_metadata_snap(ctx, &st);
    }
}

void bgm4_daemon_notify_ring_space(bgm4_daemon_ctx_t *ctx) {
    if (ctx && ctx->loader) {
        net_loader_notify_ring_space(ctx->loader);
    }
}

int bgm4_daemon_pcm_sink_write(bgm4_daemon_ctx_t *ctx, const int16_t *pcm, uint32_t frames) {
    if (!ctx) {
        return -EINVAL;
    }
    if (ctx->opts.host_pcm_write) {
        return ctx->opts.host_pcm_write(ctx->opts.host_pcm_ctx, pcm, frames);
    }
    return music_core_bgm_write(ctx->music_core, pcm, frames);
}

void bgm4_daemon_pcm_sink_close(bgm4_daemon_ctx_t *ctx) {
    if (!ctx) {
        return;
    }
    if (ctx->opts.host_pcm_close) {
        ctx->opts.host_pcm_close(ctx->opts.host_pcm_ctx);
        return;
    }
    music_core_bgm_close(ctx->music_core);
}

void bgm4_daemon_run_event_loop_once(bgm4_daemon_ctx_t *ctx, int timeout_ms) {
    if (!ctx) {
        return;
    }
    bgm4_panel_event_t ev;
    int got = music_core_poll_event(ctx->music_core, &ev, timeout_ms);
    if (got > 0) {
        bgm4_playback_state_t st;
        switch (ev.type) {
            case BGM4_PANEL_EVENT_PLAY:
                queue_state_get_snapshot(ctx->queue, &st);
                if (st.status == BGM4_STATUS_PAUSED) {
                    (void)bgm4_daemon_cmd_pause(ctx, 0);
                } else if (st.has_now_playing &&
                           (st.status == BGM4_STATUS_STOPPED || st.status == BGM4_STATUS_ERROR)) {
                    (void)bgm4_daemon_cmd_play_track(ctx, &st.now_playing, 0);
                } else if (!st.has_now_playing) {
                    (void)bgm4_daemon_cmd_next(ctx, 1);
                }
                break;
            case BGM4_PANEL_EVENT_PAUSE:
                (void)bgm4_daemon_cmd_pause(ctx, 1);
                break;
            case BGM4_PANEL_EVENT_TOGGLE:
                queue_state_get_snapshot(ctx->queue, &st);
                if (st.status == BGM4_STATUS_PLAYING || st.status == BGM4_STATUS_BUFFERING) {
                    (void)bgm4_daemon_cmd_pause(ctx, 1);
                } else if (st.status == BGM4_STATUS_PAUSED) {
                    (void)bgm4_daemon_cmd_pause(ctx, 0);
                } else if (st.has_now_playing) {
                    (void)bgm4_daemon_cmd_play_track(ctx, &st.now_playing, 0);
                } else {
                    (void)bgm4_daemon_cmd_next(ctx, 1);
                }
                break;
            case BGM4_PANEL_EVENT_NEXT:
                (void)bgm4_daemon_cmd_next(ctx, 1);
                break;
            case BGM4_PANEL_EVENT_PREV:
                (void)bgm4_daemon_cmd_prev(ctx);
                break;
            case BGM4_PANEL_EVENT_SHUFFLE:
                if (queue_state_toggle_shuffle(ctx->queue) == 0) {
                    queue_state_get_snapshot(ctx->queue, &st);
                    push_metadata_snap(ctx, &st);
                }
                break;
            case BGM4_PANEL_EVENT_REPEAT:
                if (queue_state_cycle_repeat(ctx->queue) == 0) {
                    queue_state_get_snapshot(ctx->queue, &st);
                    push_metadata_snap(ctx, &st);
                }
                break;
            case BGM4_PANEL_EVENT_VOLUME:
                (void)bgm4_daemon_cmd_volume(ctx, ev.value);
                break;
            case BGM4_PANEL_EVENT_TERMINATE:
                bgm4_daemon_request_terminate(ctx);
                break;
            case BGM4_PANEL_EVENT_NONE:
            default:
                break;
        }
    }
    (void)queue_state_flush_if_dirty(ctx->queue, 0);
}

#ifndef BGM4_HOST_TEST
static volatile sig_atomic_t g_sig_terminate = 0;
static volatile sig_atomic_t g_sig_pipe_wr = -1;

static int set_nonblock_cloexec(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
        return -1;
    }
    int fdl = fcntl(fd, F_GETFD, 0);
    if (fdl < 0 || fcntl(fd, F_SETFD, fdl | FD_CLOEXEC) < 0) {
        return -1;
    }
    return 0;
}

static void handle_term_signal(int sig) {
    int saved_errno = errno;
    (void)sig;
    g_sig_terminate = 1;
    int wr = (int)g_sig_pipe_wr;
    if (wr >= 0) {
        unsigned char b = 1;
        ssize_t r = write(wr, &b, 1);
        (void)r;
    }
    errno = saved_errno;
}

static void cleanup_signal_pipe(bgm4_daemon_ctx_t *ctx, int sig_pipe[2]) {
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    g_sig_pipe_wr = -1;
    if (ctx && ctx->music_core) {
        music_core_set_signal_fd(ctx->music_core, -1);
    }
    if (sig_pipe[0] >= 0) {
        close(sig_pipe[0]);
        sig_pipe[0] = -1;
    }
    if (sig_pipe[1] >= 0) {
        close(sig_pipe[1]);
        sig_pipe[1] = -1;
    }
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);

    int sig_pipe[2] = { -1, -1 };
    if (pipe(sig_pipe) == 0) {
        if (set_nonblock_cloexec(sig_pipe[0]) != 0 || set_nonblock_cloexec(sig_pipe[1]) != 0) {
            close(sig_pipe[0]);
            close(sig_pipe[1]);
            sig_pipe[0] = -1;
            sig_pipe[1] = -1;
        }
    }
    g_sig_pipe_wr = (sig_atomic_t)sig_pipe[1];
    signal(SIGTERM, handle_term_signal);
    signal(SIGINT, handle_term_signal);

    bgm4_daemon_ctx_t *ctx = bgm4_daemon_create(NULL);
    if (!ctx) {
        cleanup_signal_pipe(NULL, sig_pipe);
        return 1;
    }
    if (sig_pipe[0] >= 0) {
        music_core_set_signal_fd(ctx->music_core, sig_pipe[0]);
    }
    if (bgm4_daemon_start(ctx) != 0) {
        if (atomic_load(&ctx->stop_timed_out)) {
            bgm4_log(BGM4_LOG_WARN, "start unwind timed out; exiting fast via _exit(1)");
            cleanup_signal_pipe(ctx, sig_pipe);
            _exit(1);
        }
        cleanup_signal_pipe(ctx, sig_pipe);
        bgm4_daemon_destroy(ctx);
        bgm4_flex_heap_destroy();
        return 1;
    }
    bgm4_log(BGM4_LOG_INFO, "bgm4 companion started on %s:%u", BGM4_IPC_HOST,
             (unsigned)ipc_server_get_port(ctx->ipc));

    while (!bgm4_daemon_is_shutting_down(ctx) && !g_sig_terminate) {
#ifdef __ORBIS__
        /* [⏳ ACK] Verify ON_RESUME delivery in companion daemon on PS4 hardware;
         * OrbisOS suspends via kernel (no ON_SUSPEND SystemServiceEvent), so net_loader
         * clock-jump wake remains as belt-and-suspenders fallback. */
        static bgm4_orbis_sys_event_t sev;
        for (int ev_i = 0; ev_i < 16; ev_i++) {
            memset(&sev, 0, sizeof(sev));
            if (sceSystemServiceReceiveEvent(&sev) != 0) {
                break;
            }
            if (sev.event_type == BGM4_ORBIS_SYS_EVENT_ON_RESUME) {
                bgm4_daemon_on_resume(ctx);
            }
        }
#endif
        bgm4_daemon_run_event_loop_once(ctx, 100);
    }

    int stop_rc = bgm4_daemon_stop(ctx, 2200U);
    cleanup_signal_pipe(ctx, sig_pipe);
    if (stop_rc != 0 || atomic_load(&ctx->stop_timed_out)) {
        bgm4_log(BGM4_LOG_WARN, "shutdown hit deadline (rc=%d); exiting fast via _exit(0)",
                 stop_rc);
        _exit(0);
    }
    bgm4_daemon_destroy(ctx);
    bgm4_flex_heap_destroy();
    return 0;
}
#endif
