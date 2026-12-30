#define _POSIX_C_SOURCE 200809L

#include "companion/companion_internal.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_DEVICE_IO
#define MA_NO_THREADING
#define MA_NO_GENERATION
#include <miniaudio.h>

#define AE_WAIT_SLICE_NS        (15L * 1000L * 1000L)
#define AE_PREBUFFER_BYTES      (16U * 1024U)
#define AE_POS_REPORT_FRAMES    (BGM4_AUDIO_SAMPLE_RATE / 4U)

typedef enum {
    AE_STATE_IDLE = 0,
    AE_STATE_INIT_DECODER = 1,
    AE_STATE_DECODING = 2
} ae_state_t;

struct bgm4_audio_engine {
    bgm4_daemon_ctx_t *ctx;
    bgm4_stream_ring_t *ring;
    bgm4_pcm_ring_t pcm_ring;
    ma_decoder decoder;
    int decoder_open;
    int used_flex;

    int16_t decode_buf[BGM4_AUDIO_GRAIN_FRAMES * BGM4_AUDIO_CHANNELS];
    int16_t drain_buf[BGM4_AUDIO_GRAIN_FRAMES * BGM4_AUDIO_CHANNELS];
    int16_t silence_buf[BGM4_AUDIO_GRAIN_FRAMES * BGM4_AUDIO_CHANNELS];

    pthread_t thread;
    int started;
    _Atomic int join_timed_out;
    pthread_mutex_t state_mu;
    pthread_cond_t state_cv;
    int state_cv_monotonic;
    _Atomic int thread_done;
    _Atomic int stop_requested;

    pthread_mutex_t cmd_mu;
    pthread_cond_t cmd_cv;
    int cmd_cv_monotonic;
    int cmd_pending;
    int cmd_stop;
    uint32_t cmd_epoch;
    bgm4_audio_codec_t cmd_codec;
    uint32_t cmd_seek_ms;

    _Atomic uint32_t cancel_gen;
    _Atomic int paused;
    _Atomic int volume; /* 0..100 */
    _Atomic uint64_t frames_output;
    _Atomic int underrun_count;

    /* T2-owned playback & byte-cursor state */
    ae_state_t state;
    uint32_t active_epoch;
    uint32_t active_cancel_gen;
    bgm4_audio_codec_t active_codec;
    uint32_t base_pos_ms;
    uint64_t decoded_frames;
    uint64_t last_pos_report_frames;
    uint64_t stream_pos;
    uint64_t ring_base_pos;
    int in_probe;
};

static int flex_heap_is_ready(void) {
    bgm4_heap_stats_t st;
    memset(&st, 0, sizeof(st));
    bgm4_heap_stats(&st);
    return st.budget_bytes != 0;
}

static void *ae_zalloc(size_t size, int use_flex) {
    if (use_flex) {
        void *p = bgm4_heap_alloc(size);
        if (p) {
            memset(p, 0, size);
        }
        return p;
    }
    return calloc(1, size);
}

static void ae_free_mem(void *ptr, int use_flex) {
    if (!ptr) {
        return;
    }
    if (use_flex) {
        bgm4_heap_free(ptr);
    } else {
        free(ptr);
    }
}

static int ae_cond_init_monotonic(pthread_cond_t *cv, int *out_use_mono) {
    *out_use_mono = 0;
#if !defined(__ORBIS__) && !defined(__APPLE__) && defined(CLOCK_MONOTONIC)
    pthread_condattr_t cattr;
    if (pthread_condattr_init(&cattr) == 0) {
        int attr_rc = pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
        if (attr_rc == 0 && pthread_cond_init(cv, &cattr) == 0) {
            pthread_condattr_destroy(&cattr);
            *out_use_mono = 1;
            return 0;
        }
        pthread_condattr_destroy(&cattr);
    }
#endif
    return pthread_cond_init(cv, NULL);
}

static void ae_deadline_after_ns(struct timespec *ts, long add_ns, int use_monotonic) {
    clock_gettime(use_monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME, ts);
    ts->tv_nsec += add_ns;
    while (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

static void ae_deadline_after_ms(struct timespec *ts, uint32_t ms, int use_monotonic) {
    clock_gettime(use_monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME, ts);
    ts->tv_sec += (time_t)(ms / 1000U);
    ts->tv_nsec += (long)(ms % 1000U) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

static void ring_copy_out(const bgm4_stream_ring_t *r, uint32_t ring_idx,
                          uint8_t *dst, size_t count) {
    uint32_t mask = r->cap - 1U;
    uint32_t pos = ring_idx & mask;
    size_t first = r->cap - pos;
    if (first > count) {
        first = count;
    }
    memcpy(dst, r->buf + pos, first);
    if (count > first) {
        memcpy(dst + first, r->buf, count - first);
    }
}

static void ring_copy_in(bgm4_stream_ring_t *r, uint32_t ring_idx,
                         const uint8_t *src, uint32_t count) {
    uint32_t mask = r->cap - 1U;
    uint32_t pos = ring_idx & mask;
    uint32_t first = r->cap - pos;
    if (first > count) {
        first = count;
    }
    memcpy(r->buf + pos, src, first);
    if (count > first) {
        memcpy(r->buf, src + first, count - first);
    }
}

/* ---- Lock-free SPSC stream ring + 64 KB probe window ---- */

int stream_ring_init(bgm4_stream_ring_t *r) {
    if (!r) {
        return -EINVAL;
    }
    memset(r, 0, sizeof(*r));
    int use_flex = flex_heap_is_ready();
    r->used_flex = use_flex;

    r->cap = BGM4_STREAM_RING_BYTES;
    r->probe_cap = BGM4_PROBE_WINDOW_BYTES;
    r->buf = (uint8_t *)ae_zalloc(r->cap, use_flex);
    r->probe = (uint8_t *)ae_zalloc(r->probe_cap, use_flex);
    if (!r->buf || !r->probe) {
        ae_free_mem(r->buf, use_flex);
        ae_free_mem(r->probe, use_flex);
        memset(r, 0, sizeof(*r));
        return -ENOMEM;
    }

    if (pthread_mutex_init(&r->wait_mu, NULL) != 0) {
        ae_free_mem(r->buf, use_flex);
        ae_free_mem(r->probe, use_flex);
        memset(r, 0, sizeof(*r));
        return -ENOMEM;
    }
    if (ae_cond_init_monotonic(&r->wait_cv, &r->wait_use_monotonic) != 0) {
        pthread_mutex_destroy(&r->wait_mu);
        ae_free_mem(r->buf, use_flex);
        ae_free_mem(r->probe, use_flex);
        memset(r, 0, sizeof(*r));
        return -ENOMEM;
    }

    atomic_init(&r->head, 0U);
    atomic_init(&r->tail, 0U);
    atomic_init(&r->probe_filled, 0U);
    atomic_init(&r->eof, 0);
    atomic_init(&r->aborted, 0);
    atomic_init(&r->epoch, 1U);
    atomic_init(&r->codec_hint, (int)BGM4_CODEC_UNKNOWN);
    atomic_init(&r->total_bytes_pushed, 0ULL);
    atomic_init(&r->curl_paused_waiting, 0);
    return 0;
}

void stream_ring_destroy(bgm4_stream_ring_t *r) {
    if (!r) {
        return;
    }
    int use_flex = r->used_flex;
    if (r->buf || r->probe) {
        pthread_cond_destroy(&r->wait_cv);
        pthread_mutex_destroy(&r->wait_mu);
    }
    ae_free_mem(r->buf, use_flex);
    ae_free_mem(r->probe, use_flex);
    memset(r, 0, sizeof(*r));
}

uint32_t stream_ring_reset(bgm4_stream_ring_t *r, int codec_hint) {
    if (!r) {
        return 0U;
    }
    pthread_mutex_lock(&r->wait_mu);
    uint32_t next_epoch = atomic_fetch_add_explicit(&r->epoch, 1U, memory_order_acq_rel) + 1U;
    if (next_epoch == 0U) {
        next_epoch = atomic_fetch_add_explicit(&r->epoch, 1U, memory_order_acq_rel) + 1U;
    }
    atomic_store_explicit(&r->head, 0U, memory_order_release);
    atomic_store_explicit(&r->tail, 0U, memory_order_release);
    atomic_store_explicit(&r->probe_filled, 0U, memory_order_release);
    atomic_store_explicit(&r->eof, 0, memory_order_release);
    atomic_store_explicit(&r->aborted, 0, memory_order_release);
    atomic_store_explicit(&r->total_bytes_pushed, 0ULL, memory_order_release);
    atomic_store_explicit(&r->curl_paused_waiting, 0, memory_order_release);
    atomic_store_explicit(&r->codec_hint, codec_hint, memory_order_release);
    pthread_cond_broadcast(&r->wait_cv);
    pthread_mutex_unlock(&r->wait_mu);
    return next_epoch;
}

uint32_t stream_ring_free_space(bgm4_stream_ring_t *r, uint32_t expected_epoch) {
    if (!r || !r->buf || r->cap == 0U) {
        return 0U;
    }
    pthread_mutex_lock(&r->wait_mu);
    if (expected_epoch != 0U &&
        atomic_load_explicit(&r->epoch, memory_order_acquire) != expected_epoch) {
        pthread_mutex_unlock(&r->wait_mu);
        return 0U;
    }
    uint32_t head = atomic_load_explicit(&r->head, memory_order_acquire);
    uint32_t tail = atomic_load_explicit(&r->tail, memory_order_acquire);
    uint32_t used = head - tail;
    if (used > r->cap) {
        used = r->cap;
    }
    uint32_t free_sp = r->cap - used;
    pthread_mutex_unlock(&r->wait_mu);
    return free_sp;
}

uint32_t stream_ring_used_space(bgm4_stream_ring_t *r, uint32_t expected_epoch) {
    if (!r || !r->buf || r->cap == 0U) {
        return 0U;
    }
    pthread_mutex_lock(&r->wait_mu);
    if (expected_epoch != 0U &&
        atomic_load_explicit(&r->epoch, memory_order_acquire) != expected_epoch) {
        pthread_mutex_unlock(&r->wait_mu);
        return 0U;
    }
    uint32_t head = atomic_load_explicit(&r->head, memory_order_acquire);
    uint32_t tail = atomic_load_explicit(&r->tail, memory_order_acquire);
    uint32_t used = head - tail;
    if (used > r->cap) {
        used = r->cap;
    }
    pthread_mutex_unlock(&r->wait_mu);
    return used;
}

uint32_t stream_ring_write(bgm4_stream_ring_t *r, const uint8_t *data, uint32_t len, uint32_t epoch) {
    if (!r || !r->buf || !data || len == 0U) {
        return 0U;
    }
    pthread_mutex_lock(&r->wait_mu);
    if (atomic_load_explicit(&r->epoch, memory_order_acquire) != epoch ||
        atomic_load_explicit(&r->aborted, memory_order_acquire)) {
        pthread_mutex_unlock(&r->wait_mu);
        return 0U;
    }

    uint32_t head = atomic_load_explicit(&r->head, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(&r->tail, memory_order_acquire);
    uint32_t used = head - tail;
    if (used >= r->cap) {
        pthread_mutex_unlock(&r->wait_mu);
        return 0U;
    }

    uint32_t free_sp = r->cap - used;
    uint32_t to_write = (len < free_sp) ? len : free_sp;

    ring_copy_in(r, head, data, to_write);

    uint64_t pushed = atomic_load_explicit(&r->total_bytes_pushed, memory_order_relaxed);
    if (r->probe && pushed < r->probe_cap) {
        uint32_t p_avail = r->probe_cap - (uint32_t)pushed;
        uint32_t p_copy = (to_write < p_avail) ? to_write : p_avail;
        memcpy(r->probe + (uint32_t)pushed, data, p_copy);
        atomic_store_explicit(&r->probe_filled, (uint32_t)pushed + p_copy, memory_order_release);
    }

    atomic_store_explicit(&r->total_bytes_pushed, pushed + (uint64_t)to_write, memory_order_release);
    atomic_store_explicit(&r->head, head + to_write, memory_order_release);

    if (to_write > 0U) {
        pthread_cond_broadcast(&r->wait_cv);
    }
    pthread_mutex_unlock(&r->wait_mu);
    return to_write;
}

void stream_ring_set_eof(bgm4_stream_ring_t *r, uint32_t epoch) {
    if (!r || !r->buf) {
        return;
    }
    pthread_mutex_lock(&r->wait_mu);
    if (atomic_load_explicit(&r->epoch, memory_order_acquire) == epoch) {
        atomic_store_explicit(&r->eof, 1, memory_order_release);
        pthread_cond_broadcast(&r->wait_cv);
    }
    pthread_mutex_unlock(&r->wait_mu);
}

void stream_ring_set_aborted(bgm4_stream_ring_t *r, uint32_t epoch) {
    if (!r || !r->buf) {
        return;
    }
    pthread_mutex_lock(&r->wait_mu);
    if (atomic_load_explicit(&r->epoch, memory_order_acquire) == epoch) {
        atomic_store_explicit(&r->aborted, 1, memory_order_release);
        pthread_cond_broadcast(&r->wait_cv);
    }
    pthread_mutex_unlock(&r->wait_mu);
}

void stream_ring_wake(bgm4_stream_ring_t *r) {
    if (!r || !r->buf) {
        return;
    }
    pthread_mutex_lock(&r->wait_mu);
    pthread_cond_broadcast(&r->wait_cv);
    pthread_mutex_unlock(&r->wait_mu);
}

/* ---- PCM ring helpers (SPSC stereo S16LE @ 48 kHz) ---- */

static uint32_t pcm_ring_push(bgm4_pcm_ring_t *pr, const int16_t *samples, uint32_t frames) {
    uint32_t head = atomic_load_explicit(&pr->head_frames, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(&pr->tail_frames, memory_order_acquire);
    uint32_t used = head - tail;
    uint32_t free_f = (used < pr->cap_frames) ? (pr->cap_frames - used) : 0U;
    uint32_t to_write = (frames < free_f) ? frames : free_f;
    if (to_write == 0U) {
        return 0U;
    }

    uint32_t mask = pr->cap_frames - 1U;
    uint32_t pos = head & mask;
    uint32_t first = pr->cap_frames - pos;
    if (first > to_write) {
        first = to_write;
    }
    memcpy(pr->samples + (size_t)pos * BGM4_AUDIO_CHANNELS,
           samples, (size_t)first * BGM4_AUDIO_CHANNELS * sizeof(int16_t));
    if (to_write > first) {
        memcpy(pr->samples,
               samples + (size_t)first * BGM4_AUDIO_CHANNELS,
               (size_t)(to_write - first) * BGM4_AUDIO_CHANNELS * sizeof(int16_t));
    }
    atomic_store_explicit(&pr->head_frames, head + to_write, memory_order_release);
    return to_write;
}

static uint32_t pcm_ring_pop(bgm4_pcm_ring_t *pr, int16_t *dst, uint32_t max_frames) {
    uint32_t head = atomic_load_explicit(&pr->head_frames, memory_order_acquire);
    uint32_t tail = atomic_load_explicit(&pr->tail_frames, memory_order_relaxed);
    uint32_t used = head - tail;
    uint32_t to_read = (used < max_frames) ? used : max_frames;
    if (to_read == 0U) {
        return 0U;
    }

    uint32_t mask = pr->cap_frames - 1U;
    uint32_t pos = tail & mask;
    uint32_t first = pr->cap_frames - pos;
    if (first > to_read) {
        first = to_read;
    }
    memcpy(dst, pr->samples + (size_t)pos * BGM4_AUDIO_CHANNELS,
           (size_t)first * BGM4_AUDIO_CHANNELS * sizeof(int16_t));
    if (to_read > first) {
        memcpy(dst + (size_t)first * BGM4_AUDIO_CHANNELS,
               pr->samples, (size_t)(to_read - first) * BGM4_AUDIO_CHANNELS * sizeof(int16_t));
    }
    atomic_store_explicit(&pr->tail_frames, tail + to_read, memory_order_release);
    return to_read;
}

static void pcm_ring_clear(bgm4_pcm_ring_t *pr) {
    atomic_store_explicit(&pr->head_frames, 0U, memory_order_release);
    atomic_store_explicit(&pr->tail_frames, 0U, memory_order_release);
}

static void ae_apply_volume(int16_t *pcm, uint32_t frames, int vol) {
    if (vol >= 100) {
        return;
    }
    size_t count = (size_t)frames * BGM4_AUDIO_CHANNELS;
    if (vol <= 0) {
        memset(pcm, 0, count * sizeof(int16_t));
        return;
    }
    for (size_t i = 0; i < count; i++) {
        int32_t v = ((int32_t)pcm[i] * vol) / 100;
        if (v > 32767) {
            v = 32767;
        } else if (v < -32768) {
            v = -32768;
        }
        pcm[i] = (int16_t)v;
    }
}

static void ae_drain_pcm_ring(bgm4_audio_engine_t *ae) {
    for (;;) {
        uint32_t got = pcm_ring_pop(&ae->pcm_ring, ae->drain_buf, BGM4_AUDIO_GRAIN_FRAMES);
        if (got == 0U) {
            break;
        }
        if (got < BGM4_AUDIO_GRAIN_FRAMES) {
            memset(ae->drain_buf + (size_t)got * BGM4_AUDIO_CHANNELS, 0,
                   (size_t)(BGM4_AUDIO_GRAIN_FRAMES - got) * BGM4_AUDIO_CHANNELS * sizeof(int16_t));
        }
        if (ae->ctx) {
            int rc = bgm4_daemon_pcm_sink_write(ae->ctx, ae->drain_buf, got);
            if (rc < 0) {
                bgm4_log(BGM4_LOG_WARN, "audio_engine: pcm sink write failed (%d)", rc);
            }
        }
        atomic_fetch_add_explicit(&ae->frames_output, (uint64_t)got, memory_order_relaxed);
    }
}

static void ae_emit_grain(bgm4_audio_engine_t *ae, const int16_t *pcm, uint32_t frames) {
    uint32_t sent = 0U;
    while (sent < frames) {
        uint32_t n = pcm_ring_push(&ae->pcm_ring,
                                   pcm + (size_t)sent * BGM4_AUDIO_CHANNELS,
                                   frames - sent);
        if (n == 0U) {
            ae_drain_pcm_ring(ae);
            continue;
        }
        sent += n;
    }
    ae_drain_pcm_ring(ae);
}

/* ---- Miniaudio stream callbacks & codec mapping ---- */

static ma_encoding_format map_codec_hint(bgm4_audio_codec_t codec) {
    switch (codec) {
    case BGM4_CODEC_MP3:
        return ma_encoding_format_mp3;
    case BGM4_CODEC_FLAC:
        return ma_encoding_format_flac;
    case BGM4_CODEC_WAV:
        return ma_encoding_format_wav;
    case BGM4_CODEC_VORBIS:
        return ma_encoding_format_vorbis;
    default:
        return ma_encoding_format_unknown;
    }
}

static int ae_is_cancelled(const bgm4_audio_engine_t *ae) {
    if (atomic_load_explicit(&ae->stop_requested, memory_order_acquire)) {
        return 1;
    }
    if (atomic_load_explicit(&ae->cancel_gen, memory_order_acquire) != ae->active_cancel_gen) {
        return 1;
    }
    if (atomic_load_explicit(&ae->ring->epoch, memory_order_acquire) != ae->active_epoch) {
        return 1;
    }
    if (atomic_load_explicit(&ae->ring->aborted, memory_order_acquire)) {
        return 1;
    }
    return 0;
}

static void ae_maybe_notify_ring_space(bgm4_audio_engine_t *ae,
                                       uint32_t prev_free, uint32_t new_free) {
    if (!ae->ctx) {
        return;
    }
    bgm4_stream_ring_t *r = ae->ring;
    uint32_t threshold = r->cap / 4U;
    if (new_free < threshold) {
        return;
    }
    int crossed = (prev_free < threshold);
    int expected = 1;
    int woke_paused = atomic_compare_exchange_strong_explicit(
        &r->curl_paused_waiting, &expected, 0, memory_order_acq_rel, memory_order_relaxed);
    if (crossed || woke_paused) {
        bgm4_daemon_notify_ring_space(ae->ctx);
    }
}

static int ae_advance_tail_locked(bgm4_audio_engine_t *ae, uint64_t target_pos,
                                  uint32_t *out_prev_free, uint32_t *out_new_free) {
    bgm4_stream_ring_t *r = ae->ring;
    if (atomic_load_explicit(&r->epoch, memory_order_acquire) != ae->active_epoch ||
        target_pos <= ae->ring_base_pos) {
        return 0;
    }
    uint32_t head = atomic_load_explicit(&r->head, memory_order_acquire);
    uint32_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
    uint32_t prev_used = head - tail;
    if (prev_used > r->cap) {
        prev_used = r->cap;
    }
    uint64_t ring_end = ae->ring_base_pos + (uint64_t)prev_used;
    uint64_t capped = (target_pos < ring_end) ? target_pos : ring_end;
    if (capped <= ae->ring_base_pos) {
        return 0;
    }
    uint64_t delta = capped - ae->ring_base_pos;
    uint32_t consume = (delta > (uint64_t)prev_used) ? prev_used : (uint32_t)delta;
    if (consume == 0U) {
        return 0;
    }
    uint32_t prev_free = r->cap - prev_used;
    tail += consume;
    ae->ring_base_pos += (uint64_t)consume;
    atomic_store_explicit(&r->tail, tail, memory_order_release);

    uint32_t new_used = head - tail;
    if (new_used > r->cap) {
        new_used = r->cap;
    }
    *out_prev_free = prev_free;
    *out_new_free = r->cap - new_used;
    return 1;
}

static void ae_advance_tail(bgm4_audio_engine_t *ae, uint64_t target_pos) {
    bgm4_stream_ring_t *r = ae->ring;
    uint32_t prev_free = 0U;
    uint32_t new_free = 0U;

    pthread_mutex_lock(&r->wait_mu);
    int notify = ae_advance_tail_locked(ae, target_pos, &prev_free, &new_free);
    pthread_mutex_unlock(&r->wait_mu);

    if (notify) {
        ae_maybe_notify_ring_space(ae, prev_free, new_free);
    }
}

static uint64_t ae_bytes_available_locked(const bgm4_audio_engine_t *ae,
                                          uint32_t *out_head, uint32_t *out_pf,
                                          uint32_t *out_tail, uint64_t *out_ring_end) {
    const bgm4_stream_ring_t *r = ae->ring;
    if (atomic_load_explicit(&r->epoch, memory_order_acquire) != ae->active_epoch) {
        if (out_head) *out_head = 0U;
        if (out_pf) *out_pf = 0U;
        if (out_tail) *out_tail = 0U;
        if (out_ring_end) *out_ring_end = 0ULL;
        return 0ULL;
    }
    uint32_t head = atomic_load_explicit(&r->head, memory_order_acquire);
    uint32_t pf = atomic_load_explicit(&r->probe_filled, memory_order_acquire);
    uint32_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
    uint32_t used = head - tail;
    if (used > r->cap) {
        used = r->cap;
    }
    uint64_t ring_end = ae->ring_base_pos + (uint64_t)used;

    if (out_head) *out_head = head;
    if (out_pf) *out_pf = pf;
    if (out_tail) *out_tail = tail;
    if (out_ring_end) *out_ring_end = ring_end;

    if (ae->stream_pos < (uint64_t)pf) {
        if (ring_end > (uint64_t)pf && (uint64_t)pf >= ae->ring_base_pos) {
            return ring_end - ae->stream_pos;
        }
        return (uint64_t)pf - ae->stream_pos;
    }
    if (ae->stream_pos >= ae->ring_base_pos && ae->stream_pos < ring_end) {
        return ring_end - ae->stream_pos;
    }
    return 0ULL;
}

static uint64_t ae_bytes_available(const bgm4_audio_engine_t *ae,
                                   uint32_t *out_head, uint32_t *out_pf,
                                   uint32_t *out_tail, uint64_t *out_ring_end) {
    bgm4_stream_ring_t *r = ae->ring;
    pthread_mutex_lock(&r->wait_mu);
    uint64_t avail = ae_bytes_available_locked(ae, out_head, out_pf, out_tail, out_ring_end);
    pthread_mutex_unlock(&r->wait_mu);
    return avail;
}

static void ae_wait_ring_15ms(bgm4_audio_engine_t *ae, int check_eof) {
    bgm4_stream_ring_t *r = ae->ring;
    struct timespec ts;
    ae_deadline_after_ns(&ts, AE_WAIT_SLICE_NS, r->wait_use_monotonic);
    pthread_mutex_lock(&r->wait_mu);
    if (!ae_is_cancelled(ae)) {
        int eof = check_eof ? atomic_load_explicit(&r->eof, memory_order_acquire) : 0;
        if (!eof && ae_bytes_available_locked(ae, NULL, NULL, NULL, NULL) == 0ULL) {
            pthread_cond_timedwait(&r->wait_cv, &r->wait_mu, &ts);
        }
    }
    pthread_mutex_unlock(&r->wait_mu);
}

static ma_result audio_engine_on_read(ma_decoder *pDecoder, void *pBufferOut,
                                      size_t bytesToRead, size_t *pBytesRead) {
    bgm4_audio_engine_t *ae = (bgm4_audio_engine_t *)pDecoder->pUserData;
    if (pBytesRead) {
        *pBytesRead = 0;
    }
    if (!ae || !ae->ring || (!pBufferOut && bytesToRead > 0)) {
        return MA_ERROR;
    }
    if (bytesToRead == 0) {
        return MA_SUCCESS;
    }

    bgm4_stream_ring_t *r = ae->ring;
    uint8_t *out = (uint8_t *)pBufferOut;
    size_t total_read = 0;
    int counted_underrun = 0;

    while (total_read < bytesToRead) {
        if (ae_is_cancelled(ae)) {
            if (pBytesRead) {
                *pBytesRead = 0;
            }
            return MA_AT_END;
        }

        uint32_t head = 0U, pf = 0U, tail = 0U;
        uint64_t ring_end = 0ULL;
        uint32_t prev_free = 0U, new_free = 0U;
        int notify = 0;
        size_t rem = bytesToRead - total_read;

        pthread_mutex_lock(&r->wait_mu);
        if (atomic_load_explicit(&r->epoch, memory_order_acquire) != ae->active_epoch ||
            atomic_load_explicit(&r->aborted, memory_order_acquire)) {
            pthread_mutex_unlock(&r->wait_mu);
            if (pBytesRead) {
                *pBytesRead = 0;
            }
            return MA_AT_END;
        }
        (void)ae_bytes_available_locked(ae, &head, &pf, &tail, &ring_end);

        if (ae->stream_pos < (uint64_t)pf) {
            size_t avail = (size_t)((uint64_t)pf - ae->stream_pos);
            size_t chunk = (rem < avail) ? rem : avail;
            memcpy(out + total_read, r->probe + (size_t)ae->stream_pos, chunk);
            ae->stream_pos += (uint64_t)chunk;
            total_read += chunk;
            if (!ae->in_probe) {
                notify = ae_advance_tail_locked(ae, ae->stream_pos, &prev_free, &new_free);
            }
            pthread_mutex_unlock(&r->wait_mu);
            if (notify) {
                ae_maybe_notify_ring_space(ae, prev_free, new_free);
            }
            continue;
        }

        if (ae->stream_pos >= ae->ring_base_pos && ae->stream_pos < ring_end) {
            uint32_t off = (uint32_t)(ae->stream_pos - ae->ring_base_pos);
            size_t avail = (size_t)(ring_end - ae->stream_pos);
            size_t chunk = (rem < avail) ? rem : avail;
            ring_copy_out(r, tail + off, out + total_read, chunk);
            ae->stream_pos += (uint64_t)chunk;
            total_read += chunk;
            uint32_t used = head - tail;
            if (used > r->cap) {
                used = r->cap;
            }
            if (!ae->in_probe || used > (r->cap - r->probe_cap)) {
                notify = ae_advance_tail_locked(ae, ae->stream_pos, &prev_free, &new_free);
            }
            pthread_mutex_unlock(&r->wait_mu);
            if (notify) {
                ae_maybe_notify_ring_space(ae, prev_free, new_free);
            }
            continue;
        }

        if (ae->stream_pos >= (uint64_t)pf && ae->stream_pos < ae->ring_base_pos) {
            pthread_mutex_unlock(&r->wait_mu);
            return MA_ERROR;
        }

        int eof = atomic_load_explicit(&r->eof, memory_order_acquire);
        pthread_mutex_unlock(&r->wait_mu);
        if (eof) {
            break;
        }

        if (!ae->in_probe && !atomic_load_explicit(&ae->paused, memory_order_acquire) &&
            !counted_underrun) {
            atomic_fetch_add_explicit(&ae->underrun_count, 1, memory_order_relaxed);
            counted_underrun = 1;
        }
        ae_wait_ring_15ms(ae, 1);
    }

    if (ae_is_cancelled(ae)) {
        if (pBytesRead) {
            *pBytesRead = 0;
        }
        return MA_AT_END;
    }
    if (pBytesRead) {
        *pBytesRead = total_read;
    }
    return (total_read == 0) ? MA_AT_END : MA_SUCCESS;
}

static int safe_add_nonneg_i64(uint64_t base, int64_t off, uint64_t *out) {
    if (base > (uint64_t)INT64_MAX) {
        return -1;
    }
    int64_t cur = (int64_t)base;
    if (off > 0) {
        if (cur > INT64_MAX - off) {
            return -1;
        }
    } else if (off < 0) {
        if (off < -cur) {
            return -1;
        }
    }
    *out = (uint64_t)(cur + off);
    return 0;
}

static ma_result audio_engine_on_seek(ma_decoder *pDecoder, ma_int64 byteOffset,
                                      ma_seek_origin origin) {
    bgm4_audio_engine_t *ae = (bgm4_audio_engine_t *)pDecoder->pUserData;
    if (!ae || !ae->ring) {
        return MA_ERROR;
    }
    if (ae_is_cancelled(ae)) {
        return MA_BAD_SEEK;
    }

    bgm4_stream_ring_t *r = ae->ring;
    uint32_t head = 0U, pf = 0U, tail = 0U;
    uint64_t ring_end = 0ULL;

    pthread_mutex_lock(&r->wait_mu);
    if (atomic_load_explicit(&r->epoch, memory_order_acquire) != ae->active_epoch ||
        atomic_load_explicit(&r->aborted, memory_order_acquire)) {
        pthread_mutex_unlock(&r->wait_mu);
        return MA_BAD_SEEK;
    }
    (void)ae_bytes_available_locked(ae, &head, &pf, &tail, &ring_end);
    int eof = atomic_load_explicit(&r->eof, memory_order_acquire);

    uint64_t utarget = 0ULL;
    if (origin == ma_seek_origin_start) {
        if (byteOffset < 0) {
            pthread_mutex_unlock(&r->wait_mu);
            return MA_BAD_SEEK;
        }
        utarget = (uint64_t)byteOffset;
    } else if (origin == ma_seek_origin_current) {
        if (safe_add_nonneg_i64(ae->stream_pos, (int64_t)byteOffset, &utarget) != 0) {
            pthread_mutex_unlock(&r->wait_mu);
            return MA_BAD_SEEK;
        }
    } else if (origin == ma_seek_origin_end) {
        if (!eof || safe_add_nonneg_i64(ring_end, (int64_t)byteOffset, &utarget) != 0) {
            pthread_mutex_unlock(&r->wait_mu);
            return MA_BAD_SEEK;
        }
    } else {
        pthread_mutex_unlock(&r->wait_mu);
        return MA_BAD_SEEK;
    }

    if (utarget < (uint64_t)pf) {
        ae->stream_pos = utarget;
        pthread_mutex_unlock(&r->wait_mu);
        return MA_SUCCESS;
    }
    if (utarget >= ae->ring_base_pos && utarget <= ring_end) {
        ae->stream_pos = utarget;
        pthread_mutex_unlock(&r->wait_mu);
        return MA_SUCCESS;
    }
    if (utarget < ae->ring_base_pos) {
        pthread_mutex_unlock(&r->wait_mu);
        return MA_BAD_SEEK;
    }
    pthread_mutex_unlock(&r->wait_mu);

    /* Forward seek past buffered data (e.g., large ID3v2 tag skip on stream). */
    while (ae->stream_pos < utarget) {
        if (ae_is_cancelled(ae)) {
            return MA_BAD_SEEK;
        }
        uint32_t prev_free = 0U, new_free = 0U;
        int notify = 0;

        pthread_mutex_lock(&r->wait_mu);
        if (atomic_load_explicit(&r->epoch, memory_order_acquire) != ae->active_epoch ||
            atomic_load_explicit(&r->aborted, memory_order_acquire)) {
            pthread_mutex_unlock(&r->wait_mu);
            return MA_BAD_SEEK;
        }
        (void)ae_bytes_available_locked(ae, &head, &pf, &tail, &ring_end);
        uint32_t used = head - tail;
        if (used > r->cap) {
            used = r->cap;
        }
        if (utarget <= ring_end) {
            ae->stream_pos = utarget;
            if (!ae->in_probe || used > (r->cap - r->probe_cap)) {
                notify = ae_advance_tail_locked(ae, ae->stream_pos, &prev_free, &new_free);
            }
            pthread_mutex_unlock(&r->wait_mu);
            if (notify) {
                ae_maybe_notify_ring_space(ae, prev_free, new_free);
            }
            return MA_SUCCESS;
        }
        if (ring_end > ae->stream_pos) {
            ae->stream_pos = ring_end;
            if (!ae->in_probe || used > (r->cap - r->probe_cap)) {
                notify = ae_advance_tail_locked(ae, ae->stream_pos, &prev_free, &new_free);
            }
        }
        int eof_now = atomic_load_explicit(&r->eof, memory_order_acquire);
        pthread_mutex_unlock(&r->wait_mu);
        if (notify) {
            ae_maybe_notify_ring_space(ae, prev_free, new_free);
        }
        if (eof_now) {
            return MA_BAD_SEEK;
        }
        ae_wait_ring_15ms(ae, 1);
    }
    return MA_SUCCESS;
}

/* ---- T2 worker thread ---- */

static void ae_close_decoder(bgm4_audio_engine_t *ae) {
    if (ae->decoder_open) {
        ma_decoder_uninit(&ae->decoder);
        ae->decoder_open = 0;
    }
}

static void ae_report_error(bgm4_audio_engine_t *ae, const char *msg) {
    if (ae->ctx) {
        bgm4_daemon_on_track_error(ae->ctx, ae->active_epoch, msg ? msg : "decode error");
    }
}

static void ae_wait_cmd_slice(bgm4_audio_engine_t *ae, long ns) {
    struct timespec ts;
    ae_deadline_after_ns(&ts, ns, ae->cmd_cv_monotonic);
    pthread_mutex_lock(&ae->cmd_mu);
    if (!ae->cmd_pending && !atomic_load_explicit(&ae->stop_requested, memory_order_acquire)) {
        pthread_cond_timedwait(&ae->cmd_cv, &ae->cmd_mu, &ts);
    }
    pthread_mutex_unlock(&ae->cmd_mu);
}

static void ae_consume_pending_cmd(bgm4_audio_engine_t *ae) {
    pthread_mutex_lock(&ae->cmd_mu);
    if (!ae->cmd_pending) {
        pthread_mutex_unlock(&ae->cmd_mu);
        return;
    }
    int is_stop = ae->cmd_stop;
    uint32_t epoch = ae->cmd_epoch;
    bgm4_audio_codec_t codec = ae->cmd_codec;
    uint32_t seek_ms = ae->cmd_seek_ms;
    uint32_t cgen = atomic_load_explicit(&ae->cancel_gen, memory_order_acquire);
    ae->cmd_pending = 0;
    pthread_mutex_unlock(&ae->cmd_mu);

    ae_close_decoder(ae);
    pcm_ring_clear(&ae->pcm_ring);

    if (is_stop) {
        ae->state = AE_STATE_IDLE;
        return;
    }

    ae->active_epoch = epoch;
    ae->active_cancel_gen = cgen;
    ae->active_codec = codec;
    ae->base_pos_ms = seek_ms;
    ae->decoded_frames = 0ULL;
    ae->last_pos_report_frames = 0ULL;
    ae->stream_pos = 0ULL;
    ae->ring_base_pos = 0ULL;
    ae->in_probe = 1;
    ae->state = AE_STATE_INIT_DECODER;
}

static int ae_handle_cancel_or_abort(bgm4_audio_engine_t *ae) {
    if (atomic_load_explicit(&ae->stop_requested, memory_order_acquire) ||
        atomic_load_explicit(&ae->cancel_gen, memory_order_acquire) != ae->active_cancel_gen ||
        atomic_load_explicit(&ae->ring->epoch, memory_order_acquire) != ae->active_epoch) {
        ae_close_decoder(ae);
        ae->state = AE_STATE_IDLE;
        return 1;
    }
    if (atomic_load_explicit(&ae->ring->aborted, memory_order_acquire)) {
        ae_close_decoder(ae);
        ae->state = AE_STATE_IDLE;
        ae_report_error(ae, "stream aborted");
        return 1;
    }
    return 0;
}

static void ae_step_init_decoder(bgm4_audio_engine_t *ae) {
    if (ae_handle_cancel_or_abort(ae)) {
        return;
    }

    bgm4_stream_ring_t *r = ae->ring;
    uint32_t avail = stream_ring_used_space(r, ae->active_epoch);
    int eof = atomic_load_explicit(&r->eof, memory_order_acquire);
    if (avail < AE_PREBUFFER_BYTES && !eof) {
        ae_emit_grain(ae, ae->silence_buf, BGM4_AUDIO_GRAIN_FRAMES);
        ae_wait_ring_15ms(ae, 1);
        return;
    }

    bgm4_audio_codec_t codec = ae->active_codec;
    if (codec == BGM4_CODEC_UNKNOWN) {
        codec = (bgm4_audio_codec_t)atomic_load_explicit(&r->codec_hint, memory_order_acquire);
    }

    ma_decoder_config cfg = ma_decoder_config_init(
        ma_format_s16, BGM4_AUDIO_CHANNELS, BGM4_AUDIO_SAMPLE_RATE);
    cfg.encodingFormat = map_codec_hint(codec);

    ma_result mr = ma_decoder_init(audio_engine_on_read, audio_engine_on_seek,
                                   ae, &cfg, &ae->decoder);
    if (ae_handle_cancel_or_abort(ae)) {
        if (mr == MA_SUCCESS) {
            ma_decoder_uninit(&ae->decoder);
        }
        return;
    }
    if (mr != MA_SUCCESS) {
        bgm4_log(BGM4_LOG_ERROR, "audio_engine: decoder init failed epoch=%u codec=%d: %s",
                 ae->active_epoch, (int)codec, ma_result_description(mr));
        ae->state = AE_STATE_IDLE;
        ae_report_error(ae, ma_result_description(mr));
        return;
    }

    ae->decoder_open = 1;
    ae->in_probe = 0;

    ae_advance_tail(ae, ae->stream_pos);

    if (ae->ctx && !atomic_load_explicit(&ae->paused, memory_order_acquire)) {
        bgm4_queue_state_t *qs = bgm4_daemon_queue(ae->ctx);
        if (qs) {
            queue_state_set_status(qs, BGM4_STATUS_PLAYING, NULL);
        }
    }
    ae->state = AE_STATE_DECODING;
}

static void ae_step_decode(bgm4_audio_engine_t *ae) {
    if (ae_handle_cancel_or_abort(ae)) {
        return;
    }

    if (atomic_load_explicit(&ae->paused, memory_order_acquire)) {
        ae_emit_grain(ae, ae->silence_buf, BGM4_AUDIO_GRAIN_FRAMES);
        ae_wait_cmd_slice(ae, AE_WAIT_SLICE_NS);
        return;
    }

    uint32_t head = 0U, pf = 0U, tail = 0U;
    uint64_t ring_end = 0ULL;
    uint64_t avail = ae_bytes_available(ae, &head, &pf, &tail, &ring_end);
    int eof = atomic_load_explicit(&ae->ring->eof, memory_order_acquire);
    if (avail == 0ULL && !eof) {
        atomic_fetch_add_explicit(&ae->underrun_count, 1, memory_order_relaxed);
        ae_emit_grain(ae, ae->silence_buf, BGM4_AUDIO_GRAIN_FRAMES);
        ae_wait_ring_15ms(ae, 1);
        return;
    }

    ma_uint64 got = 0;
    ma_result mr = ma_decoder_read_pcm_frames(
        &ae->decoder, ae->decode_buf, BGM4_AUDIO_GRAIN_FRAMES, &got);

    if (ae_handle_cancel_or_abort(ae)) {
        return;
    }

    if (got > 0) {
        int vol = atomic_load_explicit(&ae->volume, memory_order_relaxed);
        ae_apply_volume(ae->decode_buf, (uint32_t)got, vol);
        ae_emit_grain(ae, ae->decode_buf, (uint32_t)got);
        ae->decoded_frames += (uint64_t)got;

        if (ae->ctx && (ae->decoded_frames - ae->last_pos_report_frames) >= AE_POS_REPORT_FRAMES) {
            bgm4_queue_state_t *qs = bgm4_daemon_queue(ae->ctx);
            if (qs) {
                bgm4_playback_state_t snap;
                queue_state_get_snapshot(qs, &snap);
                uint32_t pos_ms = ae->base_pos_ms +
                    (uint32_t)((ae->decoded_frames * 1000ULL) / BGM4_AUDIO_SAMPLE_RATE);
                queue_state_set_position(qs, pos_ms, snap.duration_ms);
            }
            ae->last_pos_report_frames = ae->decoded_frames;
        }
    }

    if (mr == MA_AT_END || (mr == MA_SUCCESS && got == 0)) {
        uint32_t epoch = ae->active_epoch;
        ae_close_decoder(ae);
        ae->state = AE_STATE_IDLE;
        if (ae->ctx) {
            bgm4_daemon_on_track_eof(ae->ctx, epoch);
        }
        return;
    }

    if (mr != MA_SUCCESS) {
        bgm4_log(BGM4_LOG_ERROR, "audio_engine: decode failed epoch=%u: %s",
                 ae->active_epoch, ma_result_description(mr));
        ae_close_decoder(ae);
        ae->state = AE_STATE_IDLE;
        ae_report_error(ae, ma_result_description(mr));
    }
}

static void *audio_engine_thread_main(void *arg) {
    bgm4_audio_engine_t *ae = (bgm4_audio_engine_t *)arg;

    if (ae->ctx) {
        bgm4_music_core_t *mc = bgm4_daemon_music_core(ae->ctx);
        if (mc) {
            int rc = music_core_bgm_open(mc);
            if (rc < 0) {
                bgm4_log(BGM4_LOG_WARN, "audio_engine: music_core_bgm_open returned %d", rc);
            }
        }
    }

    while (!atomic_load_explicit(&ae->stop_requested, memory_order_acquire)) {
        ae_consume_pending_cmd(ae);
        if (atomic_load_explicit(&ae->stop_requested, memory_order_acquire)) {
            break;
        }
        switch (ae->state) {
        case AE_STATE_INIT_DECODER:
            ae_step_init_decoder(ae);
            break;
        case AE_STATE_DECODING:
            ae_step_decode(ae);
            break;
        case AE_STATE_IDLE:
        default:
            ae_wait_cmd_slice(ae, AE_WAIT_SLICE_NS);
            break;
        }
    }

    ae_close_decoder(ae);
    if (ae->ctx) {
        bgm4_daemon_pcm_sink_close(ae->ctx);
    }

    pthread_mutex_lock(&ae->state_mu);
    atomic_store_explicit(&ae->thread_done, 1, memory_order_release);
    pthread_cond_broadcast(&ae->state_cv);
    pthread_mutex_unlock(&ae->state_mu);
    return NULL;
}

/* ---- Public audio_engine API ---- */

bgm4_audio_engine_t *audio_engine_create(bgm4_daemon_ctx_t *ctx, bgm4_stream_ring_t *ring) {
    if (!ring) {
        return NULL;
    }
    int use_flex = flex_heap_is_ready();
    bgm4_audio_engine_t *ae = (bgm4_audio_engine_t *)ae_zalloc(sizeof(*ae), use_flex);
    if (!ae) {
        return NULL;
    }
    ae->used_flex = use_flex;
    ae->ctx = ctx;
    ae->ring = ring;
    ae->pcm_ring.cap_frames = BGM4_PCM_RING_FRAMES;
    ae->pcm_ring.samples = (int16_t *)ae_zalloc(
        (size_t)BGM4_PCM_RING_FRAMES * BGM4_AUDIO_CHANNELS * sizeof(int16_t), use_flex);
    if (!ae->pcm_ring.samples) {
        ae_free_mem(ae, use_flex);
        return NULL;
    }

    if (pthread_mutex_init(&ae->state_mu, NULL) != 0) {
        ae_free_mem(ae->pcm_ring.samples, use_flex);
        ae_free_mem(ae, use_flex);
        return NULL;
    }
    if (ae_cond_init_monotonic(&ae->state_cv, &ae->state_cv_monotonic) != 0) {
        pthread_mutex_destroy(&ae->state_mu);
        ae_free_mem(ae->pcm_ring.samples, use_flex);
        ae_free_mem(ae, use_flex);
        return NULL;
    }
    if (pthread_mutex_init(&ae->cmd_mu, NULL) != 0) {
        pthread_cond_destroy(&ae->state_cv);
        pthread_mutex_destroy(&ae->state_mu);
        ae_free_mem(ae->pcm_ring.samples, use_flex);
        ae_free_mem(ae, use_flex);
        return NULL;
    }
    if (ae_cond_init_monotonic(&ae->cmd_cv, &ae->cmd_cv_monotonic) != 0) {
        pthread_mutex_destroy(&ae->cmd_mu);
        pthread_cond_destroy(&ae->state_cv);
        pthread_mutex_destroy(&ae->state_mu);
        ae_free_mem(ae->pcm_ring.samples, use_flex);
        ae_free_mem(ae, use_flex);
        return NULL;
    }

    atomic_init(&ae->pcm_ring.head_frames, 0U);
    atomic_init(&ae->pcm_ring.tail_frames, 0U);
    atomic_init(&ae->join_timed_out, 0);
    atomic_init(&ae->thread_done, 0);
    atomic_init(&ae->stop_requested, 0);
    atomic_init(&ae->cancel_gen, 0U);
    atomic_init(&ae->paused, 0);
    atomic_init(&ae->volume, 100);
    atomic_init(&ae->frames_output, 0ULL);
    atomic_init(&ae->underrun_count, 0);
    ae->state = AE_STATE_IDLE;
    return ae;
}

void audio_engine_destroy(bgm4_audio_engine_t *ae) {
    if (!ae) {
        return;
    }
    if (atomic_load_explicit(&ae->join_timed_out, memory_order_acquire)) {
        bgm4_log(BGM4_LOG_WARN,
                 "audio_engine: previous join timed out; skipping destroy to avoid UAF");
        return;
    }
    if (ae->started) {
        audio_engine_request_stop(ae);
        int jrc = audio_engine_join(ae, 2000U);
        if (jrc != 0 || atomic_load_explicit(&ae->join_timed_out, memory_order_acquire)) {
            bgm4_log(BGM4_LOG_WARN,
                     "audio_engine: join failed (%d); skipping destroy to avoid UAF", jrc);
            return;
        }
    }
    ae_close_decoder(ae);
    pthread_cond_destroy(&ae->cmd_cv);
    pthread_mutex_destroy(&ae->cmd_mu);
    pthread_cond_destroy(&ae->state_cv);
    pthread_mutex_destroy(&ae->state_mu);
    int use_flex = ae->used_flex;
    ae_free_mem(ae->pcm_ring.samples, use_flex);
    ae_free_mem(ae, use_flex);
}

int audio_engine_start(bgm4_audio_engine_t *ae) {
    if (!ae) {
        return -EINVAL;
    }
    if (ae->started) {
        return 0;
    }
    atomic_store_explicit(&ae->join_timed_out, 0, memory_order_release);
    atomic_store_explicit(&ae->stop_requested, 0, memory_order_release);
    atomic_store_explicit(&ae->thread_done, 0, memory_order_release);
    int rc = bgm4_thread_spawn(&ae->thread, BGM4_DEFAULT_THREAD_STACK,
                               "bgm4_audio", audio_engine_thread_main, ae);
    if (rc == 0) {
        ae->started = 1;
    }
    return rc;
}

void audio_engine_request_stop(bgm4_audio_engine_t *ae) {
    if (!ae) {
        return;
    }
    atomic_store_explicit(&ae->stop_requested, 1, memory_order_release);
    atomic_fetch_add_explicit(&ae->cancel_gen, 1U, memory_order_acq_rel);
    pthread_mutex_lock(&ae->cmd_mu);
    pthread_cond_broadcast(&ae->cmd_cv);
    pthread_mutex_unlock(&ae->cmd_mu);
    stream_ring_wake(ae->ring);
}

int audio_engine_join(bgm4_audio_engine_t *ae, uint32_t timeout_ms) {
    if (!ae) {
        return -EINVAL;
    }
    if (!ae->started) {
        return 0;
    }

    struct timespec ts;
    if (timeout_ms > 0U) {
        ae_deadline_after_ms(&ts, timeout_ms, ae->state_cv_monotonic);
    }

    pthread_mutex_lock(&ae->state_mu);
    while (!atomic_load_explicit(&ae->thread_done, memory_order_acquire)) {
        if (timeout_ms == 0U) {
            pthread_cond_wait(&ae->state_cv, &ae->state_mu);
        } else {
            int rc = pthread_cond_timedwait(&ae->state_cv, &ae->state_mu, &ts);
            if (rc == ETIMEDOUT && !atomic_load_explicit(&ae->thread_done, memory_order_acquire)) {
                atomic_store_explicit(&ae->join_timed_out, 1, memory_order_release);
                pthread_mutex_unlock(&ae->state_mu);
                return -ETIMEDOUT;
            }
        }
    }
    pthread_mutex_unlock(&ae->state_mu);

    int jrc = pthread_join(ae->thread, NULL);
    if (jrc != 0) {
        return -jrc;
    }
    atomic_store_explicit(&ae->join_timed_out, 0, memory_order_release);
    ae->started = 0;
    return 0;
}

void audio_engine_set_paused(bgm4_audio_engine_t *ae, int paused) {
    if (!ae) {
        return;
    }
    atomic_store_explicit(&ae->paused, paused ? 1 : 0, memory_order_release);
    pthread_mutex_lock(&ae->cmd_mu);
    pthread_cond_broadcast(&ae->cmd_cv);
    pthread_mutex_unlock(&ae->cmd_mu);
}

void audio_engine_set_volume(bgm4_audio_engine_t *ae, int volume) {
    if (!ae) {
        return;
    }
    if (volume < 0) {
        volume = 0;
    } else if (volume > 100) {
        volume = 100;
    }
    atomic_store_explicit(&ae->volume, volume, memory_order_release);
}

void audio_engine_on_track_begin(bgm4_audio_engine_t *ae, uint32_t epoch,
                                 bgm4_audio_codec_t codec, uint32_t seek_ms) {
    if (!ae) {
        return;
    }
    pthread_mutex_lock(&ae->cmd_mu);
    atomic_fetch_add_explicit(&ae->cancel_gen, 1U, memory_order_acq_rel);
    ae->cmd_pending = 1;
    ae->cmd_stop = 0;
    ae->cmd_epoch = epoch;
    ae->cmd_codec = codec;
    ae->cmd_seek_ms = seek_ms;
    pthread_cond_broadcast(&ae->cmd_cv);
    pthread_mutex_unlock(&ae->cmd_mu);
    stream_ring_wake(ae->ring);
}

void audio_engine_on_track_stop(bgm4_audio_engine_t *ae) {
    if (!ae) {
        return;
    }
    pthread_mutex_lock(&ae->cmd_mu);
    atomic_fetch_add_explicit(&ae->cancel_gen, 1U, memory_order_acq_rel);
    ae->cmd_pending = 1;
    ae->cmd_stop = 1;
    pthread_cond_broadcast(&ae->cmd_cv);
    pthread_mutex_unlock(&ae->cmd_mu);
    stream_ring_wake(ae->ring);
}

uint64_t audio_engine_frames_output(const bgm4_audio_engine_t *ae) {
    if (!ae) {
        return 0ULL;
    }
    return atomic_load_explicit(&ae->frames_output, memory_order_acquire);
}

int audio_engine_underrun_count(const bgm4_audio_engine_t *ae) {
    if (!ae) {
        return 0;
    }
    return atomic_load_explicit(&ae->underrun_count, memory_order_acquire);
}

int audio_engine_decode_memory_wav_test(const uint8_t *wav_data, size_t wav_len,
                                        uint64_t *out_frames, uint32_t *out_sample_rate) {
    if (!wav_data || wav_len == 0) {
        return -EINVAL;
    }
    ma_decoder *dec = (ma_decoder *)calloc(1, sizeof(*dec));
    if (!dec) {
        return -ENOMEM;
    }
    ma_decoder_config cfg = ma_decoder_config_init(
        ma_format_s16, BGM4_AUDIO_CHANNELS, BGM4_AUDIO_SAMPLE_RATE);
    cfg.encodingFormat = ma_encoding_format_wav;

    ma_result mr = ma_decoder_init_memory(wav_data, wav_len, &cfg, dec);
    if (mr != MA_SUCCESS) {
        free(dec);
        return -EINVAL;
    }

    int16_t tmp[BGM4_AUDIO_GRAIN_FRAMES * BGM4_AUDIO_CHANNELS];
    uint64_t total_frames = 0ULL;
    for (;;) {
        ma_uint64 got = 0;
        mr = ma_decoder_read_pcm_frames(dec, tmp, BGM4_AUDIO_GRAIN_FRAMES, &got);
        total_frames += (uint64_t)got;
        if (got == 0 || mr != MA_SUCCESS) {
            break;
        }
    }

    if (out_sample_rate) {
        *out_sample_rate = dec->outputSampleRate;
    }
    ma_decoder_uninit(dec);
    free(dec);

    if (mr != MA_SUCCESS && mr != MA_AT_END) {
        return -EIO;
    }
    if (out_frames) {
        *out_frames = total_frames;
    }
    return 0;
}
