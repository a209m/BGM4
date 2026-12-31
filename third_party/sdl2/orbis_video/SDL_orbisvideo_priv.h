#ifndef BGM4_SDL_ORBISVIDEO_PRIV_H
#define BGM4_SDL_ORBISVIDEO_PRIV_H

#include <stdint.h>
#include <orbis/VideoOut.h>
#include <orbis/libkernel.h>

typedef struct {
    int32_t vout;
    OrbisKernelEqueue flip_eq;
    int flip_eq_created;
    uint32_t native_w;
    uint32_t native_h;
} SDL_OrbisVideoData;

#endif /* BGM4_SDL_ORBISVIDEO_PRIV_H */
