#define _POSIX_C_SOURCE 200809L

#include "companion/companion_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef __ORBIS__
#include <orbis/AudioOut.h>
#include <orbis/Sysmodule.h>
#include <orbis/libkernel.h>
#ifndef ORBIS_AUDIO_OUT_PORT_TYPE_BGM
#define ORBIS_AUDIO_OUT_PORT_TYPE_BGM 1
#endif
#define BGM4_SYSMODULE_CUSTOM_MUSIC_CORE 0x800000E6U
#endif

#define BGM4_PANEL_EVENT_CAP 32U

/*
 * [⚠️ UNVERIFIED] Exact field layouts and argument ABIs for
 * libSceCustomMusicCore exports (including NID 4VoG2aG23vk) must be verified
 * on real jailbroken PS4 FW before defining BGM4_ENABLE_VERIFIED_MUSIC_CORE_ABI.
 * All SDK calls are gated behind that macro; default runtime falls back to
 * sceAudioOut BGM output + local IPC state.
 */
#pragma pack(push, 1)
typedef struct {
    uint32_t size;           /* 0x000: sizeof(bgm4_mc_track_info_t) */
    uint32_t track_type;     /* 0x004 */
    char title[0x100];       /* 0x008 */
    char artist[0x100];      /* 0x108 */
    char album[0x100];       /* 0x208 */
    char art_path[0x200];    /* 0x308 */
    uint8_t reserved[0x310]; /* 0x508..0x817 */
} bgm4_mc_track_info_t;

typedef struct {
    uint32_t size;           /* 0x00: sizeof(bgm4_mc_play_status_info2_t) */
    int32_t play_state;      /* 0x04 */
    uint32_t position_ms;    /* 0x08 */
    uint32_t duration_ms;    /* 0x0C */
    int32_t shuffle;         /* 0x10 */
    int32_t repeat;          /* 0x14 */
    int32_t volume;          /* 0x18 */
    uint8_t reserved[0x14];  /* 0x1C..0x2F */
} bgm4_mc_play_status_info2_t;

/* NID 4VoG2aG23vk */
typedef struct {
    uint32_t size;           /* 0x00: sizeof(bgm4_mc_core_buttons_t) */
    uint32_t flags;          /* 0x04 */
    uint8_t reserved[0x48];  /* 0x08..0x4F */
} bgm4_mc_core_buttons_t;
#pragma pack(pop)

_Static_assert(sizeof(bgm4_mc_track_info_t) == 0x818U,
               "bgm4_mc_track_info_t must be 0x818 bytes");
_Static_assert(sizeof(bgm4_mc_play_status_info2_t) == 0x30U,
               "bgm4_mc_play_status_info2_t must be 0x30 bytes");
_Static_assert(sizeof(bgm4_mc_core_buttons_t) == 0x50U,
               "bgm4_mc_core_buttons_t must be 0x50 bytes");

/* [⚠️ UNVERIFIED] Confirm numeric MusicCore event IDs on target PS4 FW. */
#ifndef CORE_EVENT_PLAY
#define CORE_EVENT_PLAY      1
#endif
#ifndef CORE_EVENT_PAUSE
#define CORE_EVENT_PAUSE     2
#endif
#ifndef CORE_EVENT_TOGGLE
#define CORE_EVENT_TOGGLE    3
#endif
#ifndef CORE_EVENT_NEXT
#define CORE_EVENT_NEXT      4
#endif
#ifndef CORE_EVENT_PREV
#define CORE_EVENT_PREV      5
#endif
#ifndef CORE_EVENT_SHUFFLE
#define CORE_EVENT_SHUFFLE   6
#endif
#ifndef CORE_EVENT_REPEAT
#define CORE_EVENT_REPEAT    7
#endif
#ifndef CORE_EVENT_VOLUME
#define CORE_EVENT_VOLUME    8
#endif
#ifndef CORE_EVENT_TERMINATE
#define CORE_EVENT_TERMINATE 9
#endif

/* [⚠️ UNVERIFIED] Confirm MusicCore button flag bit positions on target PS4 FW. */
#ifndef CORE_BTN_PLAY
#define CORE_BTN_PLAY        (1U << 0)
#endif
#ifndef CORE_BTN_PAUSE
#define CORE_BTN_PAUSE       (1U << 1)
#endif
#ifndef CORE_BTN_TOGGLE
#define CORE_BTN_TOGGLE      (1U << 2)
#endif
#ifndef CORE_BTN_NEXT
#define CORE_BTN_NEXT        (1U << 3)
#endif
#ifndef CORE_BTN_PREV
#define CORE_BTN_PREV        (1U << 4)
#endif

typedef void (*orbis_mc_event_cb_t)(int32_t event_id, int32_t value, void *user_arg);

typedef int (*orbis_mc_initialize_fn)(orbis_mc_event_cb_t cb, void *user_arg);
typedef int (*orbis_mc_terminate_fn)(void);
typedef int (*orbis_mc_bgm_open_fn)(void);
typedef int (*orbis_mc_bgm_start_fn)(void);
typedef int (*orbis_mc_bgm_stop_fn)(void);
typedef int (*orbis_mc_bgm_close_fn)(void);
typedef int (*orbis_mc_bgm_output_fn)(const int16_t *pcm, uint32_t frames);
typedef int (*orbis_mc_set_track_info_fn)(const bgm4_mc_track_info_t *info);
typedef int (*orbis_mc_set_play_status_info2_fn)(const bgm4_mc_play_status_info2_t *status);
typedef int (*orbis_mc_get_bgm_authority_status_fn)(int32_t *out_banned);
typedef int (*orbis_mc_nid_4VoG2aG23vk_fn)(bgm4_mc_core_buttons_t *buttons);

struct bgm4_music_core {
    pthread_mutex_t mu;       /* Leaf lock: event ring and wake_pending only. */
    pthread_mutex_t audio_mu; /* Protects audio_out_handle, bgm_using_music_core, mc_bgm_started, pad_buf, BGM I/O. */
    pthread_mutex_t sdk_mu;   /* Protects mc_initialized, last_button_flags, MusicCore SDK lifecycle/metadata/authority/buttons. Lock order: audio_mu -> sdk_mu; never hold with mu. */
    pthread_cond_t cv;
    bgm4_panel_event_t events[BGM4_PANEL_EVENT_CAP];
    uint32_t head;
    uint32_t tail;
    uint32_t count;
    int wake_pending;
    int wake_pipe[2]; /* Owned self-pipe (O_NONBLOCK | FD_CLOEXEC) for pollable wake. */
    int signal_fd;    /* Non-owned signal self-pipe read end, guarded by mu. */
    _Atomic int terminate_pending;
    _Atomic int ready;
    _Atomic int bgm_banned;
    int16_t pad_buf[BGM4_AUDIO_GRAIN_FRAMES * BGM4_AUDIO_CHANNELS];
    uint32_t last_button_flags;
#ifdef __ORBIS__
    int sysmodule_loaded;
    int sprx_loaded_by_us;
    int module_handle;
    int mc_initialized;
    int mc_bgm_started;
    int audio_out_handle;
    int bgm_using_music_core;
    orbis_mc_initialize_fn fn_initialize;
    orbis_mc_terminate_fn fn_terminate;
    orbis_mc_bgm_open_fn fn_bgm_open;
    orbis_mc_bgm_start_fn fn_bgm_start;
    orbis_mc_bgm_stop_fn fn_bgm_stop;
    orbis_mc_bgm_close_fn fn_bgm_close;
    orbis_mc_bgm_output_fn fn_bgm_output;
    orbis_mc_set_track_info_fn fn_set_track_info;
    orbis_mc_set_play_status_info2_fn fn_set_play_status_info2;
    orbis_mc_get_bgm_authority_status_fn fn_get_bgm_authority_status;
    orbis_mc_nid_4VoG2aG23vk_fn fn_nid_4VoG2aG23vk;
#endif
};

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

static void write_wake_byte(int fd) {
    if (fd < 0) {
        return;
    }
    unsigned char b = 1;
    ssize_t r = write(fd, &b, 1);
    (void)r;
}

static void drain_pipe_fd(int fd) {
    if (fd < 0) {
        return;
    }
    unsigned char buf[64];
    for (;;) {
        ssize_t r = read(fd, buf, sizeof(buf));
        if (r > 0) {
            continue;
        }
        if (r < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
}

static void drain_signal_fd(int fd) {
    if (fd < 0) {
        return;
    }
    unsigned char buf[64];
    struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
    while (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
        ssize_t r = read(fd, buf, sizeof(buf));
        if (r > 0) {
            pfd.revents = 0;
            continue;
        }
        if (r < 0 && errno == EINTR) {
            pfd.revents = 0;
            continue;
        }
        break;
    }
}

static uint64_t mc_monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

/* Returns 1 on POLLIN (drained), -1 on POLLHUP|POLLERR|POLLNVAL without POLLIN, 0 otherwise. */
static int poll_signal_fd_nonblock(int sfd) {
    if (sfd < 0) {
        return 0;
    }
    struct pollfd pfd;
    pfd.fd = sfd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int prc = poll(&pfd, 1, 0);
    if (prc > 0) {
        if (pfd.revents & POLLIN) {
            drain_signal_fd(sfd);
            return 1;
        }
        if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
            return -1;
        }
    }
    return 0;
}

static bgm4_panel_event_type_t map_core_event_to_panel(int32_t event_id) {
    switch (event_id) {
        case CORE_EVENT_PLAY:      return BGM4_PANEL_EVENT_PLAY;
        case CORE_EVENT_PAUSE:     return BGM4_PANEL_EVENT_PAUSE;
        case CORE_EVENT_TOGGLE:    return BGM4_PANEL_EVENT_TOGGLE;
        case CORE_EVENT_NEXT:      return BGM4_PANEL_EVENT_NEXT;
        case CORE_EVENT_PREV:      return BGM4_PANEL_EVENT_PREV;
        case CORE_EVENT_SHUFFLE:   return BGM4_PANEL_EVENT_SHUFFLE;
        case CORE_EVENT_REPEAT:    return BGM4_PANEL_EVENT_REPEAT;
        case CORE_EVENT_VOLUME:    return BGM4_PANEL_EVENT_VOLUME;
        case CORE_EVENT_TERMINATE: return BGM4_PANEL_EVENT_TERMINATE;
        default:                   return BGM4_PANEL_EVENT_NONE;
    }
}

#if defined(__GNUC__)
__attribute__((unused))
#endif
static void music_core_forward_button_event(int32_t event_id, int32_t value, void *user_arg) {
    bgm4_music_core_t *mc = (bgm4_music_core_t *)user_arg;
    bgm4_panel_event_type_t ev = map_core_event_to_panel(event_id);
    if (!mc || !atomic_load(&mc->ready) || ev == BGM4_PANEL_EVENT_NONE) {
        return;
    }
    /* Never touch audio_mu or invoke external SDK calls from button callback context. */
    music_core_inject_event(mc, ev, (int)value);
}

#ifdef __ORBIS__
static int find_loaded_module(const char *name_substr) {
    OrbisKernelModule mods[256];
    size_t actual = 0;
    int rc = sceKernelGetModuleList(mods, sizeof(mods) / sizeof(mods[0]), &actual);
    if (rc != 0) {
        bgm4_log(BGM4_LOG_WARN, "sceKernelGetModuleList failed: 0x%x", (unsigned)rc);
        return -1;
    }
    if (actual > sizeof(mods) / sizeof(mods[0])) {
        actual = sizeof(mods) / sizeof(mods[0]);
    }
    for (size_t i = 0; i < actual; i++) {
        OrbisKernelModuleInfo info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        if (sceKernelGetModuleInfo(mods[i], &info) == 0 &&
            strstr(info.name, name_substr) != NULL) {
            return (int)mods[i];
        }
    }
    return -1;
}

static int dlsym_opt(int mod, const char *name, void **out_sym) {
    void *sym = NULL;
    if (sceKernelDlsym(mod, name, &sym) == 0 && sym) {
        *out_sym = sym;
        return 1;
    }
    *out_sym = NULL;
    return 0;
}

/* Caller must hold mc->sdk_mu. */
static void music_core_refresh_authority_locked(bgm4_music_core_t *mc) {
#ifdef BGM4_ENABLE_VERIFIED_MUSIC_CORE_ABI
    if (!mc || !atomic_load(&mc->ready) || !mc->mc_initialized ||
        !mc->fn_get_bgm_authority_status) {
        return;
    }
    int32_t banned = 0;
    if (mc->fn_get_bgm_authority_status(&banned) == 0) {
        atomic_store(&mc->bgm_banned, banned ? 1 : 0);
    }
#else
    (void)mc;
#endif
}

static int bgm_open_locked(bgm4_music_core_t *mc) {
    if (!mc) {
        return -EINVAL;
    }
#ifdef BGM4_ENABLE_VERIFIED_MUSIC_CORE_ABI
    pthread_mutex_lock(&mc->sdk_mu);
    if (atomic_load(&mc->ready) && mc->mc_initialized &&
        mc->fn_bgm_open && mc->fn_bgm_start && mc->fn_bgm_output) {
        if (mc->bgm_using_music_core && mc->mc_bgm_started) {
            pthread_mutex_unlock(&mc->sdk_mu);
            return 0;
        }
        int orc = mc->fn_bgm_open();
        if (orc == 0) {
            int src = mc->fn_bgm_start();
            if (src == 0) {
                mc->mc_bgm_started = 1;
                mc->bgm_using_music_core = 1;
                music_core_refresh_authority_locked(mc);
                pthread_mutex_unlock(&mc->sdk_mu);
                return 0;
            }
            if (mc->fn_bgm_close) {
                (void)mc->fn_bgm_close();
            }
            pthread_mutex_unlock(&mc->sdk_mu);
            bgm4_log(BGM4_LOG_WARN,
                     "sceCustomMusicCoreBgmStart failed: 0x%x; falling back to sceAudioOut",
                     (unsigned)src);
        } else {
            pthread_mutex_unlock(&mc->sdk_mu);
            bgm4_log(BGM4_LOG_WARN,
                     "sceCustomMusicCoreBgmOpen failed: 0x%x; falling back to sceAudioOut",
                     (unsigned)orc);
        }
    } else {
        pthread_mutex_unlock(&mc->sdk_mu);
    }
#endif
    mc->bgm_using_music_core = 0;
    if (mc->audio_out_handle >= 0) {
        return 0;
    }
    /* [⚠️ UNVERIFIED] Confirm userId/grain flags on target OpenOrbis AudioOut headers. */
    int rc = sceAudioOutInit();
    if (rc != 0 && rc != (int)0x80260004U) {
        bgm4_log(BGM4_LOG_WARN, "sceAudioOutInit returned 0x%x", (unsigned)rc);
    }
    int h = sceAudioOutOpen(0xFF, (enum OrbisAudioOutPort)ORBIS_AUDIO_OUT_PORT_TYPE_BGM, 0,
                            BGM4_AUDIO_GRAIN_FRAMES, BGM4_AUDIO_SAMPLE_RATE,
                            ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
    if (h < 0) {
        bgm4_log(BGM4_LOG_ERROR, "sceAudioOutOpen(BGM) failed: 0x%x", (unsigned)h);
        return h;
    }
    mc->audio_out_handle = h;
    return 0;
}
#endif

static void music_core_poll_buttons_stub(bgm4_music_core_t *mc) {
#if defined(__ORBIS__) && defined(BGM4_ENABLE_VERIFIED_MUSIC_CORE_ABI)
    if (!mc) {
        return;
    }
    uint32_t pressed = 0;
    pthread_mutex_lock(&mc->sdk_mu);
    if (atomic_load(&mc->ready) && mc->mc_initialized) {
        music_core_refresh_authority_locked(mc);
        if (mc->fn_nid_4VoG2aG23vk) {
            bgm4_mc_core_buttons_t btns;
            memset(&btns, 0, sizeof(btns));
            btns.size = (uint32_t)sizeof(btns);
            int rc = mc->fn_nid_4VoG2aG23vk(&btns);
            if (rc == 0) {
                pressed = btns.flags & ~mc->last_button_flags;
                mc->last_button_flags = btns.flags;
            }
        }
    }
    pthread_mutex_unlock(&mc->sdk_mu);

    if (pressed & CORE_BTN_PLAY)   music_core_forward_button_event(CORE_EVENT_PLAY, 0, mc);
    if (pressed & CORE_BTN_PAUSE)  music_core_forward_button_event(CORE_EVENT_PAUSE, 0, mc);
    if (pressed & CORE_BTN_TOGGLE) music_core_forward_button_event(CORE_EVENT_TOGGLE, 0, mc);
    if (pressed & CORE_BTN_NEXT)   music_core_forward_button_event(CORE_EVENT_NEXT, 0, mc);
    if (pressed & CORE_BTN_PREV)   music_core_forward_button_event(CORE_EVENT_PREV, 0, mc);
#else
    (void)mc;
#endif
}

bgm4_music_core_t *music_core_create(void) {
    bgm4_music_core_t *mc = (bgm4_music_core_t *)calloc(1, sizeof(*mc));
    if (!mc) {
        return NULL;
    }
    mc->wake_pipe[0] = -1;
    mc->wake_pipe[1] = -1;
    mc->signal_fd = -1;
    atomic_init(&mc->terminate_pending, 0);
    atomic_init(&mc->ready, 0);
    atomic_init(&mc->bgm_banned, 0);
    if (pthread_mutex_init(&mc->mu, NULL) != 0) {
        free(mc);
        return NULL;
    }
    if (pthread_mutex_init(&mc->audio_mu, NULL) != 0) {
        pthread_mutex_destroy(&mc->mu);
        free(mc);
        return NULL;
    }
    if (pthread_mutex_init(&mc->sdk_mu, NULL) != 0) {
        pthread_mutex_destroy(&mc->audio_mu);
        pthread_mutex_destroy(&mc->mu);
        free(mc);
        return NULL;
    }
    pthread_condattr_t cattr;
    int cv_rc = -1;
    if (pthread_condattr_init(&cattr) == 0) {
#ifndef __ORBIS__
        (void)pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
#endif
        cv_rc = pthread_cond_init(&mc->cv, &cattr);
        pthread_condattr_destroy(&cattr);
    }
    if (cv_rc != 0 && pthread_cond_init(&mc->cv, NULL) != 0) {
        pthread_mutex_destroy(&mc->sdk_mu);
        pthread_mutex_destroy(&mc->audio_mu);
        pthread_mutex_destroy(&mc->mu);
        free(mc);
        return NULL;
    }
    if (pipe(mc->wake_pipe) == 0) {
        if (set_nonblock_cloexec(mc->wake_pipe[0]) != 0 ||
            set_nonblock_cloexec(mc->wake_pipe[1]) != 0) {
            close(mc->wake_pipe[0]);
            close(mc->wake_pipe[1]);
            mc->wake_pipe[0] = -1;
            mc->wake_pipe[1] = -1;
        }
    } else {
        mc->wake_pipe[0] = -1;
        mc->wake_pipe[1] = -1;
    }

#ifdef __ORBIS__
    mc->audio_out_handle = -1;
    mc->module_handle = -1;
    int s_rc = (int)sceSysmoduleLoadModuleInternal((enum OrbisSysModuleInternal)BGM4_SYSMODULE_CUSTOM_MUSIC_CORE);
    if (s_rc == 0) {
        mc->sysmodule_loaded = 1;
        mc->module_handle = find_loaded_module("libSceCustomMusicCore");
        if (mc->module_handle < 0) {
            bgm4_log(BGM4_LOG_WARN,
                     "CustomMusicCore sysmodule loaded but handle not found in module list");
        }
    } else {
        bgm4_log(BGM4_LOG_WARN,
                 "CustomMusicCore sysmodule load failed: 0x%x; trying SPRX fallback",
                 (unsigned)s_rc);
        int mod = (int)sceKernelLoadStartModule("/system/common/lib/libSceCustomMusicCore.sprx",
                                                0, NULL, 0, NULL, NULL);
        if (mod >= 0) {
            mc->module_handle = mod;
            mc->sprx_loaded_by_us = 1;
        } else {
            bgm4_log(BGM4_LOG_WARN, "libSceCustomMusicCore.sprx unavailable: 0x%x", (unsigned)mod);
        }
    }

    if (mc->module_handle >= 0) {
        void *s_init = NULL, *s_term = NULL, *s_open = NULL, *s_start = NULL;
        void *s_stop = NULL, *s_close = NULL, *s_out = NULL, *s_track = NULL;
        void *s_status = NULL, *s_auth = NULL, *s_btns = NULL;
        int ok = 1;
        ok &= dlsym_opt(mc->module_handle, "sceCustomMusicCoreInitialize", &s_init);
        ok &= dlsym_opt(mc->module_handle, "sceCustomMusicCoreTerminate", &s_term);
        ok &= dlsym_opt(mc->module_handle, "sceCustomMusicCoreBgmOpen", &s_open);
        ok &= dlsym_opt(mc->module_handle, "sceCustomMusicCoreBgmStart", &s_start);
        ok &= dlsym_opt(mc->module_handle, "sceCustomMusicCoreBgmStop", &s_stop);
        ok &= dlsym_opt(mc->module_handle, "sceCustomMusicCoreBgmClose", &s_close);
        ok &= dlsym_opt(mc->module_handle, "sceCustomMusicCoreBgmOutput", &s_out);
        ok &= dlsym_opt(mc->module_handle, "sceCustomMusicCoreSetTrackInfo", &s_track);
        ok &= dlsym_opt(mc->module_handle, "sceCustomMusicCoreSetPlayStatusInfo2", &s_status);
        ok &= dlsym_opt(mc->module_handle, "sceCustomMusicCoreGetBgmAuthorityStatus", &s_auth);
        ok &= dlsym_opt(mc->module_handle, "4VoG2aG23vk", &s_btns);

        mc->fn_initialize = (orbis_mc_initialize_fn)s_init;
        mc->fn_terminate = (orbis_mc_terminate_fn)s_term;
        mc->fn_bgm_open = (orbis_mc_bgm_open_fn)s_open;
        mc->fn_bgm_start = (orbis_mc_bgm_start_fn)s_start;
        mc->fn_bgm_stop = (orbis_mc_bgm_stop_fn)s_stop;
        mc->fn_bgm_close = (orbis_mc_bgm_close_fn)s_close;
        mc->fn_bgm_output = (orbis_mc_bgm_output_fn)s_out;
        mc->fn_set_track_info = (orbis_mc_set_track_info_fn)s_track;
        mc->fn_set_play_status_info2 = (orbis_mc_set_play_status_info2_fn)s_status;
        mc->fn_get_bgm_authority_status = (orbis_mc_get_bgm_authority_status_fn)s_auth;
        mc->fn_nid_4VoG2aG23vk = (orbis_mc_nid_4VoG2aG23vk_fn)s_btns;

        if (!ok) {
            bgm4_log(BGM4_LOG_WARN,
                     "libSceCustomMusicCore missing required exports; staying in sceAudioOut fallback");
        } else {
#ifdef BGM4_ENABLE_VERIFIED_MUSIC_CORE_ABI
            pthread_mutex_lock(&mc->sdk_mu);
            int irc = mc->fn_initialize(music_core_forward_button_event, mc);
            if (irc == 0) {
                mc->mc_initialized = 1;
                atomic_store(&mc->ready, 1);
                music_core_refresh_authority_locked(mc);
            } else {
                bgm4_log(BGM4_LOG_WARN,
                         "sceCustomMusicCoreInitialize failed: 0x%x; using sceAudioOut fallback",
                         (unsigned)irc);
            }
            pthread_mutex_unlock(&mc->sdk_mu);
#else
            bgm4_log(BGM4_LOG_WARN,
                     "libSceCustomMusicCore symbols resolved, but BGM4_ENABLE_VERIFIED_MUSIC_CORE_ABI is disabled; using sceAudioOut fallback");
#endif
        }
    }
#endif
    return mc;
}

void music_core_destroy(bgm4_music_core_t *mc) {
    if (!mc) {
        return;
    }
    atomic_store(&mc->ready, 0);
    music_core_bgm_close(mc);
#ifdef __ORBIS__
    pthread_mutex_lock(&mc->sdk_mu);
    orbis_mc_terminate_fn term_fn = (mc->mc_initialized ? mc->fn_terminate : NULL);
    mc->mc_initialized = 0;
    int sprx_loaded = mc->sprx_loaded_by_us;
    int sysmod_loaded = mc->sysmodule_loaded;
    int mod_handle = mc->module_handle;
    mc->sprx_loaded_by_us = 0;
    mc->sysmodule_loaded = 0;
    mc->module_handle = -1;
    pthread_mutex_unlock(&mc->sdk_mu);

#ifdef BGM4_ENABLE_VERIFIED_MUSIC_CORE_ABI
    if (term_fn) {
        (void)term_fn();
    }
#else
    (void)term_fn;
#endif

    if (sprx_loaded && mod_handle >= 0) {
        (void)sceKernelStopUnloadModule((OrbisKernelModule)mod_handle, 0, NULL, 0, NULL, NULL);
    } else if (sysmod_loaded) {
        (void)sceSysmoduleUnloadModuleInternal((enum OrbisSysModuleInternal)BGM4_SYSMODULE_CUSTOM_MUSIC_CORE);
    }
#endif
    if (mc->wake_pipe[0] >= 0) {
        close(mc->wake_pipe[0]);
        mc->wake_pipe[0] = -1;
    }
    if (mc->wake_pipe[1] >= 0) {
        close(mc->wake_pipe[1]);
        mc->wake_pipe[1] = -1;
    }
    pthread_cond_destroy(&mc->cv);
    pthread_mutex_destroy(&mc->sdk_mu);
    pthread_mutex_destroy(&mc->audio_mu);
    pthread_mutex_destroy(&mc->mu);
    free(mc);
}

int music_core_is_ready(const bgm4_music_core_t *mc) {
    return mc ? atomic_load(&mc->ready) : 0;
}

int music_core_is_bgm_banned(const bgm4_music_core_t *mc) {
    return mc ? atomic_load(&mc->bgm_banned) : 0;
}

void music_core_notify_metadata(bgm4_music_core_t *mc, const bgm4_playback_state_t *st) {
    if (!mc || !st) {
        return;
    }
    pthread_mutex_lock(&mc->sdk_mu);
#ifdef __ORBIS__
    if (!atomic_load(&mc->ready) || !mc->mc_initialized) {
        pthread_mutex_unlock(&mc->sdk_mu);
        return;
    }
    music_core_refresh_authority_locked(mc);
#ifdef BGM4_ENABLE_VERIFIED_MUSIC_CORE_ABI
    const char *title = st->icy_title[0] ? st->icy_title
                        : (st->has_now_playing ? st->now_playing.title : "");
    const char *artist = st->has_now_playing ? st->now_playing.artist : "";
    const char *album = st->has_now_playing ? st->now_playing.album : "";
    const char *art = st->has_now_playing ? st->now_playing.art_path : "";

    if (mc->fn_set_track_info) {
        bgm4_mc_track_info_t ti;
        memset(&ti, 0, sizeof(ti));
        ti.size = (uint32_t)sizeof(ti);
        snprintf(ti.title, sizeof(ti.title), "%s", title);
        snprintf(ti.artist, sizeof(ti.artist), "%s", artist);
        snprintf(ti.album, sizeof(ti.album), "%s", album);
        snprintf(ti.art_path, sizeof(ti.art_path), "%s", art);
        (void)mc->fn_set_track_info(&ti);
    }
    if (mc->fn_set_play_status_info2) {
        bgm4_mc_play_status_info2_t ps;
        memset(&ps, 0, sizeof(ps));
        ps.size = (uint32_t)sizeof(ps);
        ps.play_state = (int32_t)st->status;
        ps.position_ms = st->position_ms;
        ps.duration_ms = st->duration_ms;
        ps.shuffle = st->shuffle;
        ps.repeat = (int32_t)st->repeat;
        ps.volume = st->volume;
        (void)mc->fn_set_play_status_info2(&ps);
    }
#endif
#else
    (void)st;
#endif
    pthread_mutex_unlock(&mc->sdk_mu);
}

void music_core_inject_event(bgm4_music_core_t *mc, bgm4_panel_event_type_t type, int value) {
    if (!mc || type == BGM4_PANEL_EVENT_NONE) {
        return;
    }
    pthread_mutex_lock(&mc->mu);
    if (type == BGM4_PANEL_EVENT_TERMINATE) {
        atomic_store_explicit(&mc->terminate_pending, 1, memory_order_release);
        pthread_cond_broadcast(&mc->cv);
        write_wake_byte(mc->wake_pipe[1]);
        pthread_mutex_unlock(&mc->mu);
        return;
    }
    if (mc->count == BGM4_PANEL_EVENT_CAP) {
        /* Drop oldest so recent button presses (especially TERMINATE) survive. */
        mc->tail = (mc->tail + 1U) % BGM4_PANEL_EVENT_CAP;
        mc->count--;
    }
    mc->events[mc->head].type = type;
    mc->events[mc->head].value = value;
    mc->head = (mc->head + 1U) % BGM4_PANEL_EVENT_CAP;
    mc->count++;
    pthread_cond_signal(&mc->cv);
    write_wake_byte(mc->wake_pipe[1]);
    pthread_mutex_unlock(&mc->mu);
}

void music_core_wake(bgm4_music_core_t *mc) {
    if (!mc) {
        return;
    }
    pthread_mutex_lock(&mc->mu);
    mc->wake_pending = 1;
    pthread_cond_broadcast(&mc->cv);
    write_wake_byte(mc->wake_pipe[1]);
    pthread_mutex_unlock(&mc->mu);
}

void music_core_set_signal_fd(bgm4_music_core_t *mc, int fd) {
    if (!mc) {
        return;
    }
    pthread_mutex_lock(&mc->mu);
    mc->signal_fd = fd;
    pthread_cond_broadcast(&mc->cv);
    write_wake_byte(mc->wake_pipe[1]);
    pthread_mutex_unlock(&mc->mu);
}

int music_core_poll_event(bgm4_music_core_t *mc, bgm4_panel_event_t *out, int timeout_ms) {
    if (!mc || !out) {
        return -EINVAL;
    }
    out->type = BGM4_PANEL_EVENT_NONE;
    out->value = 0;

    /* Poll MusicCore buttons/authority under sdk_mu before taking leaf lock mu. */
    music_core_poll_buttons_stub(mc);

    pthread_mutex_lock(&mc->mu);
    if (mc->signal_fd >= 0 &&
        !atomic_load_explicit(&mc->terminate_pending, memory_order_acquire) &&
        (timeout_ms == 0 || mc->count > 0 || mc->wake_pending || mc->wake_pipe[0] < 0)) {
        int sfd = mc->signal_fd;
        pthread_mutex_unlock(&mc->mu);
        int sr = poll_signal_fd_nonblock(sfd);
        pthread_mutex_lock(&mc->mu);
        if (sr > 0) {
            atomic_store_explicit(&mc->terminate_pending, 1, memory_order_release);
        } else if (sr < 0 && mc->signal_fd == sfd) {
            mc->signal_fd = -1;
        }
    }

    if (mc->count == 0 && !mc->wake_pending &&
        !atomic_load_explicit(&mc->terminate_pending, memory_order_acquire) &&
        timeout_ms != 0) {
        if (mc->wake_pipe[0] >= 0) {
            uint64_t deadline = (timeout_ms > 0)
                                    ? (mc_monotonic_ms() + (uint64_t)timeout_ms)
                                    : 0ULL;
            while (mc->count == 0 && !mc->wake_pending &&
                   !atomic_load_explicit(&mc->terminate_pending, memory_order_acquire)) {
                int wfd = mc->wake_pipe[0];
                int sfd = mc->signal_fd;
                pthread_mutex_unlock(&mc->mu);

                int wait_ms = -1;
                if (timeout_ms > 0) {
                    uint64_t now = mc_monotonic_ms();
                    if (now >= deadline) {
                        pthread_mutex_lock(&mc->mu);
                        break;
                    }
                    wait_ms = (int)(deadline - now);
                }

                struct pollfd pfds[2];
                nfds_t nfds = 0;
                pfds[nfds].fd = wfd;
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                nfds++;
                if (sfd >= 0) {
                    pfds[nfds].fd = sfd;
                    pfds[nfds].events = POLLIN;
                    pfds[nfds].revents = 0;
                    nfds++;
                }

                int prc = poll(pfds, nfds, wait_ms);
                if (prc < 0) {
                    int err = errno;
                    pthread_mutex_lock(&mc->mu);
                    if (err == EINTR) {
                        continue;
                    }
                    break;
                }
                if (prc == 0) {
                    pthread_mutex_lock(&mc->mu);
                    break;
                }

                int wake_err = 0;
                if (pfds[0].revents & POLLIN) {
                    drain_pipe_fd(wfd);
                } else if (pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) {
                    wake_err = 1;
                }

                int sig_hit = 0;
                int sig_err = 0;
                if (nfds == 2) {
                    if (pfds[1].revents & POLLIN) {
                        drain_signal_fd(sfd);
                        sig_hit = 1;
                    } else if (pfds[1].revents & (POLLHUP | POLLERR | POLLNVAL)) {
                        sig_err = 1;
                    }
                }

                pthread_mutex_lock(&mc->mu);
                if (sig_hit) {
                    atomic_store_explicit(&mc->terminate_pending, 1, memory_order_release);
                    break;
                }
                if (sig_err && mc->signal_fd == sfd) {
                    mc->signal_fd = -1;
                }
                if (wake_err) {
                    break;
                }
            }
        } else if (timeout_ms < 0) {
            while (mc->count == 0 && !mc->wake_pending &&
                   !atomic_load_explicit(&mc->terminate_pending, memory_order_acquire)) {
                pthread_cond_wait(&mc->cv, &mc->mu);
            }
        } else {
            struct timespec ts;
#ifndef __ORBIS__
            clock_gettime(CLOCK_MONOTONIC, &ts);
#else
            clock_gettime(CLOCK_REALTIME, &ts);
#endif
            ts.tv_sec += timeout_ms / 1000;
            ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec += 1;
                ts.tv_nsec -= 1000000000L;
            }
            while (mc->count == 0 && !mc->wake_pending &&
                   !atomic_load_explicit(&mc->terminate_pending, memory_order_acquire)) {
                int wrc = pthread_cond_timedwait(&mc->cv, &mc->mu, &ts);
                if (wrc == ETIMEDOUT) {
                    break;
                }
            }
        }
    }

    if (atomic_exchange_explicit(&mc->terminate_pending, 0, memory_order_acq_rel)) {
        out->type = BGM4_PANEL_EVENT_TERMINATE;
        out->value = 0;
        pthread_mutex_unlock(&mc->mu);
        return 1;
    }
    if (mc->count > 0) {
        *out = mc->events[mc->tail];
        mc->tail = (mc->tail + 1U) % BGM4_PANEL_EVENT_CAP;
        mc->count--;
        pthread_mutex_unlock(&mc->mu);
        return 1;
    }
    if (mc->wake_pending) {
        mc->wake_pending = 0;
    }
    pthread_mutex_unlock(&mc->mu);
    return 0;
}

int music_core_bgm_open(bgm4_music_core_t *mc) {
    if (!mc) {
        return -EINVAL;
    }
    pthread_mutex_lock(&mc->audio_mu);
#ifdef __ORBIS__
    int rc = bgm_open_locked(mc);
#else
    int rc = 0;
#endif
    pthread_mutex_unlock(&mc->audio_mu);
    return rc;
}

int music_core_bgm_write(bgm4_music_core_t *mc, const int16_t *pcm, uint32_t frames) {
    if (!mc || !pcm || frames == 0) {
        return -EINVAL;
    }
    pthread_mutex_lock(&mc->audio_mu);
    int rc = 0;
#ifdef __ORBIS__
    int use_mc = 0;
#ifdef BGM4_ENABLE_VERIFIED_MUSIC_CORE_ABI
    pthread_mutex_lock(&mc->sdk_mu);
    use_mc = (atomic_load(&mc->ready) && mc->mc_initialized &&
              mc->bgm_using_music_core && mc->mc_bgm_started && mc->fn_bgm_output);
    pthread_mutex_unlock(&mc->sdk_mu);
#endif
    if (!use_mc && mc->audio_out_handle < 0 && !mc->bgm_using_music_core) {
        rc = bgm_open_locked(mc);
        if (rc != 0) {
            pthread_mutex_unlock(&mc->audio_mu);
            return rc;
        }
#ifdef BGM4_ENABLE_VERIFIED_MUSIC_CORE_ABI
        pthread_mutex_lock(&mc->sdk_mu);
        use_mc = (atomic_load(&mc->ready) && mc->mc_initialized &&
                  mc->bgm_using_music_core && mc->mc_bgm_started && mc->fn_bgm_output);
        pthread_mutex_unlock(&mc->sdk_mu);
#endif
    }
    if (!use_mc && mc->audio_out_handle < 0) {
        pthread_mutex_unlock(&mc->audio_mu);
        return -ENODEV;
    }

#ifdef BGM4_ENABLE_VERIFIED_MUSIC_CORE_ABI
    int banned = music_core_is_bgm_banned(mc);
    if (banned) {
        memset(mc->pad_buf, 0, sizeof(mc->pad_buf));
    }
#endif

    uint32_t offset = 0;
    while (offset < frames) {
        uint32_t chunk = frames - offset;
        if (chunk > BGM4_AUDIO_GRAIN_FRAMES) {
            chunk = BGM4_AUDIO_GRAIN_FRAMES;
        }
        const int16_t *out_ptr = pcm + (size_t)offset * BGM4_AUDIO_CHANNELS;
#ifdef BGM4_ENABLE_VERIFIED_MUSIC_CORE_ABI
        if (banned) {
            out_ptr = mc->pad_buf;
        } else
#endif
        if (chunk < BGM4_AUDIO_GRAIN_FRAMES) {
            size_t copy_bytes = (size_t)chunk * BGM4_AUDIO_CHANNELS * sizeof(int16_t);
            size_t rem_bytes = (size_t)(BGM4_AUDIO_GRAIN_FRAMES - chunk) *
                               BGM4_AUDIO_CHANNELS * sizeof(int16_t);
            memcpy(mc->pad_buf, out_ptr, copy_bytes);
            memset((uint8_t *)mc->pad_buf + copy_bytes, 0, rem_bytes);
            out_ptr = mc->pad_buf;
        }

#ifdef BGM4_ENABLE_VERIFIED_MUSIC_CORE_ABI
        if (use_mc) {
            orbis_mc_bgm_output_fn out_fn = NULL;
            pthread_mutex_lock(&mc->sdk_mu);
            if (atomic_load(&mc->ready) && mc->mc_initialized &&
                mc->bgm_using_music_core && mc->mc_bgm_started && mc->fn_bgm_output) {
                out_fn = mc->fn_bgm_output;
            }
            pthread_mutex_unlock(&mc->sdk_mu);
            if (out_fn) {
                rc = out_fn(out_ptr, BGM4_AUDIO_GRAIN_FRAMES);
            } else {
                use_mc = 0;
                if (mc->audio_out_handle < 0) {
                    rc = -ENODEV;
                } else {
                    rc = sceAudioOutOutput(mc->audio_out_handle, out_ptr);
                }
            }
        } else
#endif
        {
            rc = sceAudioOutOutput(mc->audio_out_handle, out_ptr);
        }
        if (rc < 0) {
            if (use_mc) {
#ifdef BGM4_ENABLE_VERIFIED_MUSIC_CORE_ABI
                /* audio_mu serializes open/write/close, and music_core_destroy()
                 * closes BGM before calling fn_terminate(); guard started state
                 * under sdk_mu so stop/close run at most once. */
                orbis_mc_bgm_stop_fn stop_fn = NULL;
                orbis_mc_bgm_close_fn close_fn = NULL;
                pthread_mutex_lock(&mc->sdk_mu);
                if (mc->mc_bgm_started) {
                    stop_fn = mc->fn_bgm_stop;
                    close_fn = mc->fn_bgm_close;
                    mc->mc_bgm_started = 0;
                }
                mc->bgm_using_music_core = 0;
                pthread_mutex_unlock(&mc->sdk_mu);
                if (stop_fn) {
                    (void)stop_fn();
                }
                if (close_fn) {
                    (void)close_fn();
                }
#endif
            } else if (mc->audio_out_handle >= 0) {
                (void)sceAudioOutClose(mc->audio_out_handle);
                mc->audio_out_handle = -1;
            }
            break;
        }
        rc = 0;
        offset += chunk;
    }
#else
    (void)pcm;
    (void)frames;
#endif
    pthread_mutex_unlock(&mc->audio_mu);
    return rc;
}

void music_core_bgm_close(bgm4_music_core_t *mc) {
    if (!mc) {
        return;
    }
    pthread_mutex_lock(&mc->audio_mu);
#ifdef __ORBIS__
#ifdef BGM4_ENABLE_VERIFIED_MUSIC_CORE_ABI
    pthread_mutex_lock(&mc->sdk_mu);
    if (mc->mc_bgm_started) {
        if (mc->fn_bgm_stop) {
            (void)mc->fn_bgm_stop();
        }
        if (mc->fn_bgm_close) {
            (void)mc->fn_bgm_close();
        }
        mc->mc_bgm_started = 0;
    }
    pthread_mutex_unlock(&mc->sdk_mu);
#endif
    mc->bgm_using_music_core = 0;
    if (mc->audio_out_handle >= 0) {
        (void)sceAudioOutClose(mc->audio_out_handle);
        mc->audio_out_handle = -1;
    }
#endif
    pthread_mutex_unlock(&mc->audio_mu);
}
