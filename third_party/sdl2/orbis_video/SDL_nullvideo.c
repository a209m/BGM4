#include "../../SDL_internal.h"

#ifdef SDL_VIDEO_DRIVER_DUMMY

#include "SDL_video.h"
#include "SDL_mouse.h"
#include "../SDL_sysvideo.h"
#include "../SDL_pixels_c.h"
#include "../../events/SDL_events_c.h"

#include "SDL_nullvideo.h"
#include "SDL_nullevents_c.h"
#include "SDL_nullframebuffer_c.h"
#include "SDL_orbisvideo_priv.h"

extern int32_t sceSystemServiceHideSplashScreen(void);

#define ORBIS_VID_DRIVER_NAME "orbis_vout"

static int DUMMY_VideoInit(_THIS);
static void DUMMY_VideoQuit(_THIS);

static void DUMMY_DeleteDevice(SDL_VideoDevice *device)
{
    SDL_free(device->driverdata);
    SDL_free(device);
}

static SDL_VideoDevice *DUMMY_CreateDevice(void)
{
    SDL_VideoDevice *device = (SDL_VideoDevice *)SDL_calloc(1, sizeof(SDL_VideoDevice));
    if (!device) {
        SDL_OutOfMemory();
        return NULL;
    }

    /* Non-dummy so SDL selects the real PS4 VideoOut framebuffer path. */
    device->is_dummy = SDL_FALSE;
    device->VideoInit = DUMMY_VideoInit;
    device->VideoQuit = DUMMY_VideoQuit;
    device->PumpEvents = DUMMY_PumpEvents;
    device->CreateWindowFramebuffer = SDL_DUMMY_CreateWindowFramebuffer;
    device->UpdateWindowFramebuffer = SDL_DUMMY_UpdateWindowFramebuffer;
    device->DestroyWindowFramebuffer = SDL_DUMMY_DestroyWindowFramebuffer;
    device->free = DUMMY_DeleteDevice;
    return device;
}

VideoBootStrap DUMMY_bootstrap = {
    ORBIS_VID_DRIVER_NAME,
    "PS4 Orbis SceVideoOut software video driver",
    DUMMY_CreateDevice,
    NULL
};

static int DUMMY_VideoInit(_THIS)
{
    SDL_OrbisVideoData *vd;
    OrbisVideoOutResolutionStatus res;
    SDL_DisplayMode mode;

    (void)sceSystemServiceHideSplashScreen();

    vd = (SDL_OrbisVideoData *)SDL_calloc(1, sizeof(*vd));
    if (!vd) {
        return SDL_OutOfMemory();
    }
    vd->vout = sceVideoOutOpen(ORBIS_VIDEO_USER_MAIN, ORBIS_VIDEO_OUT_BUS_MAIN, 0, NULL);
    if (vd->vout < 0) {
        int32_t rc = vd->vout;
        SDL_free(vd);
        return SDL_SetError("sceVideoOutOpen failed: 0x%08X", (unsigned int)rc);
    }

    if (sceKernelCreateEqueue(&vd->flip_eq, "bgm4_vout") != 0) {
        (void)sceVideoOutClose(vd->vout);
        SDL_free(vd);
        return SDL_SetError("sceKernelCreateEqueue failed");
    }
    if (sceVideoOutAddFlipEvent(vd->flip_eq, vd->vout, NULL) != 0) {
        (void)sceKernelDeleteEqueue(vd->flip_eq);
        (void)sceVideoOutClose(vd->vout);
        SDL_free(vd);
        return SDL_SetError("sceVideoOutAddFlipEvent failed");
    }
    vd->flip_eq_created = 1;
    (void)sceVideoOutSetFlipRate(vd->vout, ORBIS_VIDEO_OUT_FLIP_60HZ);

    SDL_zero(res);
    if (sceVideoOutGetResolutionStatus(vd->vout, &res) == 0 && res.width > 0 && res.height > 0) {
        vd->native_w = res.width;
        vd->native_h = res.height;
    } else {
        vd->native_w = 1280U;
        vd->native_h = 720U;
    }

    _this->driverdata = vd;

    SDL_zero(mode);
    mode.format = SDL_PIXELFORMAT_ARGB8888;
    mode.w = 1280;
    mode.h = 720;
    mode.refresh_rate = 60;
    mode.driverdata = NULL;
    if (SDL_AddBasicVideoDisplay(&mode) < 0) {
        DUMMY_VideoQuit(_this);
        return -1;
    }
    SDL_AddDisplayMode(&_this->displays[0], &mode);

    if (vd->native_w != 1280U || vd->native_h != 720U) {
        SDL_DisplayMode native_mode;
        SDL_zero(native_mode);
        native_mode.format = SDL_PIXELFORMAT_ARGB8888;
        native_mode.w = (int)vd->native_w;
        native_mode.h = (int)vd->native_h;
        native_mode.refresh_rate = 60;
        native_mode.driverdata = NULL;
        SDL_AddDisplayMode(&_this->displays[0], &native_mode);
    }

    return 0;
}

static void DUMMY_VideoQuit(_THIS)
{
    SDL_OrbisVideoData *vd = (SDL_OrbisVideoData *)_this->driverdata;
    if (!vd) {
        return;
    }
    if (vd->flip_eq_created) {
        (void)sceKernelDeleteEqueue(vd->flip_eq);
        vd->flip_eq_created = 0;
    }
    if (vd->vout >= 0) {
        (void)sceVideoOutClose(vd->vout);
        vd->vout = -1;
    }
    SDL_free(vd);
    _this->driverdata = NULL;
}

#endif /* SDL_VIDEO_DRIVER_DUMMY */
