#define _POSIX_C_SOURCE 200809L

#include "companion/companion_internal.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef __ORBIS__
#include <orbis/AudioOut.h>
#include <orbis/Sysmodule.h>
#include <orbis/libkernel.h>
#define BGM4_SYSMODULE_CUSTOM_MUSIC_CORE 0x800000E6U
#endif

#define BGM4_PANEL_EVENT_CAP 32U

/*
 * [⚠️ UNVERIFIED] Exact argument ABI for libSceCustomMusicCore exports
 * (including NID 4VoG2aG23vk) must be verified on real jailbroken PS4 FW
 * before enabling non-fallback panel calls. All calls are null-checked and
 * degrade gracefully to sceAudioOut BGM output + local IPC state.
 */
typedef int (*orbis_mc_nid_4VoG2aG23vk_fn)(void *arg0, void *arg1);
typedef int (*orbis_mc_bgm_output_fn)(const int16_t *pcm, uint32_t frames, uint32_t rate);
typedef int (*orbis_mc_set_meta_fn)(const char *title, const char *artist, const char *album,
                                    const char *art_path, int play_state, int shuffle,
                                    int repeat, int volume);

struct bgm4_music_core {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bgm4_panel_event_t events[BGM4_PANEL_EVENT_CAP];
    uint32_t head;
    uint32_t tail;
    uint32_t count;
    int wake_pending;
    int ready;
#ifdef __ORBIS__
    int sysmodule_loaded;
    int module_handle;
    orbis_mc_nid_4VoG2aG23vk_fn fn_nid_4VoG2aG23vk;
    orbis_mc_bgm_output_fn fn_bgm_output;
    orbis_mc_set_meta_fn fn_set_meta;
    int audio_out_handle;
    int bgm_using_music_core;
#endif
};

bgm4_music_core_t *music_core_create(void) {
    bgm4_music_core_t *mc = (bgm4_music_core_t *)calloc(1, sizeof(*mc));
    if (!mc) {
        return NULL;
    }
    if (pthread_mutex_init(&mc->mu, NULL) != 0) {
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
        pthread_mutex_destroy(&mc->mu);
        free(mc);
        return NULL;
    }

#ifdef __ORBIS__
    mc->audio_out_handle = -1;
    mc->module_handle = -1;
    int s_rc = sceSysmoduleLoadModule(BGM4_SYSMODULE_CUSTOM_MUSIC_CORE);
    if (s_rc == 0) {
        mc->sysmodule_loaded = 1;
    } else {
        bgm4_log(BGM4_LOG_WARN, "CustomMusicCore sysmodule load failed: 0x%x", (unsigned)s_rc);
    }

    int mod = sceKernelLoadStartModule("/system/common/lib/libSceCustomMusicCore.sprx",
                                       0, NULL, 0, NULL, NULL);
    if (mod >= 0) {
        mc->module_handle = mod;
        void *sym = NULL;
        if (sceKernelDlsym(mod, "4VoG2aG23vk", &sym) == 0 && sym) {
            mc->fn_nid_4VoG2aG23vk = (orbis_mc_nid_4VoG2aG23vk_fn)sym;
        }
        sym = NULL;
        if (sceKernelDlsym(mod, "sceCustomMusicCoreBgmOutput", &sym) == 0 && sym) {
            mc->fn_bgm_output = (orbis_mc_bgm_output_fn)sym;
        }
        sym = NULL;
        if (sceKernelDlsym(mod, "sceCustomMusicCoreSetMetadata", &sym) == 0 && sym) {
            mc->fn_set_meta = (orbis_mc_set_meta_fn)sym;
        }
        if (mc->fn_nid_4VoG2aG23vk || mc->fn_bgm_output || mc->fn_set_meta) {
            mc->ready = 1;
        } else {
            bgm4_log(BGM4_LOG_WARN, "libSceCustomMusicCore loaded but expected exports missing");
        }
    } else {
        bgm4_log(BGM4_LOG_WARN, "libSceCustomMusicCore.sprx unavailable: 0x%x", (unsigned)mod);
    }
#endif
    return mc;
}

void music_core_destroy(bgm4_music_core_t *mc) {
    if (!mc) {
        return;
    }
    music_core_bgm_close(mc);
#ifdef __ORBIS__
    if (mc->module_handle >= 0) {
        (void)sceKernelStopUnloadModule(mc->module_handle, 0, NULL, 0, NULL, NULL);
        mc->module_handle = -1;
    }
    if (mc->sysmodule_loaded) {
        (void)sceSysmoduleUnloadModule(BGM4_SYSMODULE_CUSTOM_MUSIC_CORE);
        mc->sysmodule_loaded = 0;
    }
#endif
    pthread_cond_destroy(&mc->cv);
    pthread_mutex_destroy(&mc->mu);
    free(mc);
}

int music_core_is_ready(const bgm4_music_core_t *mc) {
    return mc ? mc->ready : 0;
}

void music_core_notify_metadata(bgm4_music_core_t *mc, const bgm4_playback_state_t *st) {
    if (!mc || !st) {
        return;
    }
    pthread_mutex_lock(&mc->mu);
#ifdef __ORBIS__
    if (!mc->ready) {
        pthread_mutex_unlock(&mc->mu);
        return;
    }
    const char *title = st->icy_title[0] ? st->icy_title
                        : (st->has_now_playing ? st->now_playing.title : "");
    const char *artist = st->has_now_playing ? st->now_playing.artist : "";
    const char *album = st->has_now_playing ? st->now_playing.album : "";
    const char *art = st->has_now_playing ? st->now_playing.art_path : "";

    if (mc->fn_set_meta) {
        /* [⚠️ UNVERIFIED] Confirm MusicPanel metadata ABI on target FW. */
        (void)mc->fn_set_meta(title, artist, album, art, (int)st->status,
                              st->shuffle, (int)st->repeat, st->volume);
    } else if (mc->fn_nid_4VoG2aG23vk) {
        /* [⚠️ UNVERIFIED] Placeholder dispatch guarded until NID 4VoG2aG23vk ABI confirmed. */
        (void)title;
        (void)artist;
        (void)album;
        (void)art;
    }
#else
    (void)st;
#endif
    pthread_mutex_unlock(&mc->mu);
}

void music_core_inject_event(bgm4_music_core_t *mc, bgm4_panel_event_type_t type, int value) {
    if (!mc || type == BGM4_PANEL_EVENT_NONE) {
        return;
    }
    pthread_mutex_lock(&mc->mu);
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
    pthread_mutex_unlock(&mc->mu);
}

void music_core_wake(bgm4_music_core_t *mc) {
    if (!mc) {
        return;
    }
    pthread_mutex_lock(&mc->mu);
    mc->wake_pending = 1;
    pthread_cond_broadcast(&mc->cv);
    pthread_mutex_unlock(&mc->mu);
}

int music_core_poll_event(bgm4_music_core_t *mc, bgm4_panel_event_t *out, int timeout_ms) {
    if (!mc || !out) {
        return -EINVAL;
    }
    out->type = BGM4_PANEL_EVENT_NONE;
    out->value = 0;

    pthread_mutex_lock(&mc->mu);
    if (mc->count == 0 && !mc->wake_pending && timeout_ms != 0) {
        if (timeout_ms < 0) {
            while (mc->count == 0 && !mc->wake_pending) {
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
            while (mc->count == 0 && !mc->wake_pending) {
                int wrc = pthread_cond_timedwait(&mc->cv, &mc->mu, &ts);
                if (wrc == ETIMEDOUT) {
                    break;
                }
            }
        }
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
#ifdef __ORBIS__
    if (mc->fn_bgm_output) {
        mc->bgm_using_music_core = 1;
        return 0;
    }
    if (mc->audio_out_handle >= 0) {
        return 0;
    }
    /* [⚠️ UNVERIFIED] Confirm userId/grain flags on target OpenOrbis AudioOut headers. */
    int rc = sceAudioOutInit();
    if (rc != 0 && rc != (int)0x80260004U) {
        bgm4_log(BGM4_LOG_WARN, "sceAudioOutInit returned 0x%x", (unsigned)rc);
    }
    int h = sceAudioOutOpen(0xFF, ORBIS_AUDIO_OUT_PORT_TYPE_BGM, 0,
                            BGM4_AUDIO_GRAIN_FRAMES, BGM4_AUDIO_SAMPLE_RATE,
                            ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
    if (h < 0) {
        bgm4_log(BGM4_LOG_ERROR, "sceAudioOutOpen(BGM) failed: 0x%x", (unsigned)h);
        return h;
    }
    mc->audio_out_handle = h;
    mc->bgm_using_music_core = 0;
    return 0;
#else
    return 0;
#endif
}

int music_core_bgm_write(bgm4_music_core_t *mc, const int16_t *pcm, uint32_t frames) {
    if (!mc || !pcm || frames == 0) {
        return -EINVAL;
    }
#ifdef __ORBIS__
    if (mc->bgm_using_music_core && mc->fn_bgm_output) {
        /* [⚠️ UNVERIFIED] Confirm sceCustomMusicCoreBgmOutput return convention. */
        return mc->fn_bgm_output(pcm, frames, BGM4_AUDIO_SAMPLE_RATE);
    }
    if (mc->audio_out_handle < 0) {
        int rc = music_core_bgm_open(mc);
        if (rc != 0) {
            return rc;
        }
    }
    return sceAudioOutOutput(mc->audio_out_handle, pcm);
#else
    (void)mc;
    (void)pcm;
    (void)frames;
    return 0;
#endif
}

void music_core_bgm_close(bgm4_music_core_t *mc) {
    if (!mc) {
        return;
    }
#ifdef __ORBIS__
    mc->bgm_using_music_core = 0;
    if (mc->audio_out_handle >= 0) {
        (void)sceAudioOutClose(mc->audio_out_handle);
        mc->audio_out_handle = -1;
    }
#endif
}
