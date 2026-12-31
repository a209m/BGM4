#include "../../SDL_internal.h"

#ifdef SDL_VIDEO_DRIVER_DUMMY

#include "../SDL_sysvideo.h"
#include "SDL_nullframebuffer_c.h"
#include "SDL_orbisvideo_priv.h"

#define ORBIS_FB_KEY              "_SDL_OrbisVideoOutFB"
#define ORBIS_VOUT_BUFFERS        2U
#define ORBIS_VOUT_ALIGN          (2U * 1024U * 1024U)
#define ORBIS_VOUT_PITCH_ALIGN    64U
#define ORBIS_VOUT_FMT_ARGB8888   0x80000000U
#define ORBIS_VOUT_FLIP_WAIT_US   100000U
#define ORBIS_VOUT_FLIP_MAX_WAITS 4

typedef struct {
    SDL_Surface *surface;
    void *map_addr;
    off_t phy_addr;
    size_t mem_size;
    size_t buf_stride_bytes;
    uint32_t width;
    uint32_t height;
    uint32_t pitch_px;
    uint8_t *bufs[ORBIS_VOUT_BUFFERS];
    OrbisVideoOutBufferAttribute attr;
    int registered;
    uint32_t curr_buf;
    int64_t flip_arg;
    int flip_pending;
} SDL_OrbisFB;

static int align_up_checked(size_t val, size_t align, size_t *out)
{
    if (align == 0U || val > SIZE_MAX - (align - 1U)) {
        return -1;
    }
    *out = (val + align - 1U) & ~(align - 1U);
    return 0;
}

static void release_direct_buffers(int32_t vout, SDL_OrbisFB *fb)
{
    if (fb->registered) {
        if (vout < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_VIDEO,
                         "Orbis VideoOut handle invalid; skipping munmap/release for live buffers");
            return;
        }
        if (sceVideoOutUnregisterBuffers(vout, 0) != 0) {
            SDL_LogError(SDL_LOG_CATEGORY_VIDEO,
                         "sceVideoOutUnregisterBuffers failed; skipping munmap/release");
            return;
        }
        fb->registered = 0;
    }
    if (fb->map_addr && fb->mem_size > 0U) {
        if (sceKernelMunmap(fb->map_addr, fb->mem_size) != 0) {
            SDL_LogError(SDL_LOG_CATEGORY_VIDEO,
                         "sceKernelMunmap failed; skipping direct memory release");
            return;
        }
        fb->map_addr = NULL;
    }
    if (fb->mem_size > 0U) {
        if (sceKernelReleaseDirectMemory(fb->phy_addr, fb->mem_size) != 0) {
            SDL_LogError(SDL_LOG_CATEGORY_VIDEO, "sceKernelReleaseDirectMemory failed");
        }
        fb->mem_size = 0U;
    }
}

static int wait_for_flip_arg(SDL_OrbisVideoData *vd, int64_t target_arg)
{
    int waits;
    for (waits = 0; waits < ORBIS_VOUT_FLIP_MAX_WAITS; waits++) {
        OrbisVideoOutFlipStatus status;
        OrbisKernelEvent ev;
        OrbisKernelUseconds timeout = ORBIS_VOUT_FLIP_WAIT_US;
        int out_count = 0;
        SDL_zero(status);
        if (sceVideoOutGetFlipStatus(vd->vout, &status) == 0 &&
            status.flipArg >= target_arg) {
            return 1;
        }
        if (!vd->flip_eq_created ||
            sceKernelWaitEqueue(vd->flip_eq, &ev, 1, &out_count, &timeout) != 0) {
            break;
        }
    }
    {
        OrbisVideoOutFlipStatus status;
        SDL_zero(status);
        if (sceVideoOutGetFlipStatus(vd->vout, &status) == 0 &&
            status.flipArg >= target_arg) {
            return 1;
        }
    }
    return 0;
}

int SDL_DUMMY_CreateWindowFramebuffer(_THIS, SDL_Window *window, Uint32 *format,
                                      void **pixels, int *pitch)
{
    SDL_OrbisVideoData *vd = (SDL_OrbisVideoData *)_this->driverdata;
    SDL_OrbisFB *fb;
    int w = 0, h = 0;
    size_t pitch_sz = 0U, single_bytes = 0U, aligned_single = 0U, mem_size = 0U;
    int32_t rc;
    uint32_t i;

    if (!vd || vd->vout < 0 || !vd->flip_eq_created) {
        return SDL_SetError("Orbis VideoOut is not initialized");
    }

    SDL_DUMMY_DestroyWindowFramebuffer(_this, window);

    SDL_GetWindowSizeInPixels(window, &w, &h);
    if (w <= 0 || h <= 0) {
        return SDL_SetError("Invalid window size: %dx%d", w, h);
    }

    if (align_up_checked((size_t)w, ORBIS_VOUT_PITCH_ALIGN, &pitch_sz) != 0 ||
        pitch_sz > (size_t)UINT32_MAX ||
        pitch_sz > SIZE_MAX / 4U ||
        (pitch_sz * 4U) > SIZE_MAX / (size_t)h) {
        return SDL_SetError("Framebuffer dimensions overflow: %dx%d", w, h);
    }
    single_bytes = (pitch_sz * 4U) * (size_t)h;
    if (align_up_checked(single_bytes, ORBIS_VOUT_ALIGN, &aligned_single) != 0 ||
        aligned_single > SIZE_MAX / ORBIS_VOUT_BUFFERS) {
        return SDL_SetError("Framebuffer alignment overflow: %dx%d", w, h);
    }
    mem_size = aligned_single * ORBIS_VOUT_BUFFERS;

    fb = (SDL_OrbisFB *)SDL_calloc(1, sizeof(*fb));
    if (!fb) {
        return SDL_OutOfMemory();
    }
    fb->width = (uint32_t)w;
    fb->height = (uint32_t)h;
    fb->pitch_px = (uint32_t)pitch_sz;
    fb->buf_stride_bytes = pitch_sz * 4U;
    fb->mem_size = mem_size;

    rc = sceKernelAllocateDirectMemory(0, (off_t)sceKernelGetDirectMemorySize(),
                                       mem_size, ORBIS_VOUT_ALIGN, 3, &fb->phy_addr);
    if (rc != 0) {
        SDL_free(fb);
        return SDL_SetError("sceKernelAllocateDirectMemory failed: 0x%08X", (unsigned int)rc);
    }

    rc = sceKernelMapDirectMemory(&fb->map_addr, mem_size,
                                  ORBIS_KERNEL_PROT_CPU_RW | ORBIS_KERNEL_PROT_GPU_RW,
                                  0, fb->phy_addr, ORBIS_VOUT_ALIGN);
    if (rc != 0 || !fb->map_addr) {
        fb->map_addr = NULL;
        release_direct_buffers(vd->vout, fb);
        SDL_free(fb);
        return SDL_SetError("sceKernelMapDirectMemory failed: 0x%08X", (unsigned int)rc);
    }

    for (i = 0; i < ORBIS_VOUT_BUFFERS; i++) {
        fb->bufs[i] = (uint8_t *)fb->map_addr + ((size_t)i * aligned_single);
        SDL_memset(fb->bufs[i], 0, single_bytes);
    }

    SDL_zero(fb->attr);
    sceVideoOutSetBufferAttribute(&fb->attr, ORBIS_VOUT_FMT_ARGB8888,
                                  ORBIS_VIDEO_OUT_TILING_MODE_LINEAR,
                                  ORBIS_VIDEO_OUT_ASPECT_RATIO_16_9,
                                  fb->width, fb->height, fb->pitch_px);
    rc = sceVideoOutRegisterBuffers(vd->vout, 0, (void * const *)fb->bufs,
                                    (int32_t)ORBIS_VOUT_BUFFERS, &fb->attr);
    if (rc != 0) {
        release_direct_buffers(vd->vout, fb);
        SDL_free(fb);
        return SDL_SetError("sceVideoOutRegisterBuffers failed: 0x%08X", (unsigned int)rc);
    }
    fb->registered = 1;

    fb->surface = SDL_CreateRGBSurfaceWithFormat(0, w, h, 0, SDL_PIXELFORMAT_ARGB8888);
    if (!fb->surface) {
        release_direct_buffers(vd->vout, fb);
        SDL_free(fb);
        return -1;
    }

    SDL_SetWindowData(window, ORBIS_FB_KEY, fb);
    *format = SDL_PIXELFORMAT_ARGB8888;
    *pixels = fb->surface->pixels;
    *pitch = fb->surface->pitch;
    return 0;
}

int SDL_DUMMY_UpdateWindowFramebuffer(_THIS, SDL_Window *window,
                                      const SDL_Rect *rects, int numrects)
{
    SDL_OrbisVideoData *vd = (SDL_OrbisVideoData *)_this->driverdata;
    SDL_OrbisFB *fb = (SDL_OrbisFB *)SDL_GetWindowData(window, ORBIS_FB_KEY);
    uint8_t *dst;
    int64_t target_arg;
    int32_t rc;

    (void)rects;
    (void)numrects;

    if (!vd || vd->vout < 0 || !fb || !fb->surface) {
        return SDL_SetError("Orbis framebuffer unavailable");
    }

    /* Ensure the previous flip retired before swapping to the alternate scanout buffer. */
    if (fb->flip_pending) {
        if (!wait_for_flip_arg(vd, fb->flip_arg)) {
            return SDL_SetError("Previous Orbis VideoOut flip has not retired");
        }
        fb->flip_pending = 0;
        fb->curr_buf ^= 1U;
    }

    dst = fb->bufs[fb->curr_buf];
    if ((size_t)fb->surface->pitch == fb->buf_stride_bytes) {
        SDL_memcpy(dst, fb->surface->pixels, fb->buf_stride_bytes * (size_t)fb->height);
    } else {
        uint32_t y;
        const uint8_t *src = (const uint8_t *)fb->surface->pixels;
        size_t copy_w = fb->buf_stride_bytes;
        if ((size_t)fb->surface->pitch < copy_w) {
            copy_w = (size_t)fb->surface->pitch;
        }
        for (y = 0; y < fb->height; y++) {
            SDL_memcpy(dst + ((size_t)y * fb->buf_stride_bytes),
                       src + ((size_t)y * (size_t)fb->surface->pitch),
                       copy_w);
        }
    }

    target_arg = fb->flip_arg + 1;
    rc = sceVideoOutSubmitFlip(vd->vout, (int32_t)fb->curr_buf,
                               ORBIS_VIDEO_OUT_FLIP_VSYNC, target_arg);
    if (rc != 0) {
        return SDL_SetError("sceVideoOutSubmitFlip failed: 0x%08X", (unsigned int)rc);
    }
    fb->flip_arg = target_arg;

    if (wait_for_flip_arg(vd, target_arg)) {
        fb->flip_pending = 0;
        fb->curr_buf ^= 1U;
    } else {
        fb->flip_pending = 1;
    }
    return 0;
}

void SDL_DUMMY_DestroyWindowFramebuffer(_THIS, SDL_Window *window)
{
    SDL_OrbisVideoData *vd = (SDL_OrbisVideoData *)_this->driverdata;
    SDL_OrbisFB *fb = (SDL_OrbisFB *)SDL_SetWindowData(window, ORBIS_FB_KEY, NULL);
    if (!fb) {
        return;
    }
    release_direct_buffers(vd ? vd->vout : -1, fb);
    if (fb->surface) {
        SDL_FreeSurface(fb->surface);
        fb->surface = NULL;
    }
    SDL_free(fb);
}

#endif /* SDL_VIDEO_DRIVER_DUMMY */
