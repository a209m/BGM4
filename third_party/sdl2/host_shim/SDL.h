#ifndef BGM4_SDL2_HOST_SHIM_H
#define BGM4_SDL2_HOST_SHIM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SDL_INIT_VIDEO 0x00000020u
#define SDL_WINDOWPOS_CENTERED 0x2FFF0000u
#define SDL_WINDOW_SHOWN 0x00000004u
#define SDL_WINDOW_FULLSCREEN 0x00000001u
#define SDL_RENDERER_SOFTWARE 0x00000001u
#define SDL_RENDERER_ACCELERATED 0x00000002u

#define SDL_QUIT 0x100u
#define SDL_APP_TERMINATING 0x101u
#define SDL_APP_WILLENTERBACKGROUND 0x103u
#define SDL_APP_DIDENTERFOREGROUND 0x106u
#define SDL_KEYDOWN 0x300u
#define SDL_KEYUP 0x301u
#define SDL_WINDOWEVENT 0x200u

#define SDLK_RETURN 13
#define SDLK_ESCAPE 27
#define SDLK_SPACE 32
#define SDLK_UP 0x40000052
#define SDLK_DOWN 0x40000051
#define SDLK_LEFT 0x40000050
#define SDLK_RIGHT 0x4000004F
#define SDLK_q 'q'
#define SDLK_p 'p'
#define SDLK_e 'e'
#define SDLK_r 'r'
#define SDLK_c 'c'
#define SDLK_b 'b'
#define SDLK_x 'x'
#define SDLK_z 'z'
#define SDLK_TAB '\t'

typedef int SDL_bool;
#define SDL_FALSE 0
#define SDL_TRUE 1

typedef struct SDL_Window SDL_Window;
typedef struct SDL_Renderer SDL_Renderer;
typedef struct SDL_Texture SDL_Texture;

typedef struct SDL_Color {
    uint8_t r;
    uint8_t g;
    uint8_t b;
    uint8_t a;
} SDL_Color;

typedef struct SDL_FPoint {
    float x;
    float y;
} SDL_FPoint;

typedef struct SDL_Vertex {
    SDL_FPoint position;
    SDL_Color color;
    SDL_FPoint tex_coord;
} SDL_Vertex;

typedef struct SDL_Keysym {
    int sym;
    uint16_t mod;
} SDL_Keysym;

typedef struct SDL_KeyboardEvent {
    uint32_t type;
    SDL_Keysym keysym;
    uint8_t repeat;
} SDL_KeyboardEvent;

typedef union SDL_Event {
    uint32_t type;
    SDL_KeyboardEvent key;
    uint8_t padding[56];
} SDL_Event;

int SDL_Init(uint32_t flags);
void SDL_Quit(void);
const char *SDL_GetError(void);
SDL_Window *SDL_CreateWindow(const char *title, int x, int y, int w, int h, uint32_t flags);
void SDL_DestroyWindow(SDL_Window *window);
SDL_Renderer *SDL_CreateRenderer(SDL_Window *window, int index, uint32_t flags);
void SDL_DestroyRenderer(SDL_Renderer *renderer);
int SDL_RenderSetLogicalSize(SDL_Renderer *renderer, int w, int h);
int SDL_SetRenderDrawColor(SDL_Renderer *renderer, uint8_t r, uint8_t g, uint8_t b, uint8_t a);
int SDL_RenderClear(SDL_Renderer *renderer);
void SDL_RenderPresent(SDL_Renderer *renderer);
int SDL_RenderGeometry(SDL_Renderer *renderer, SDL_Texture *texture,
                       const SDL_Vertex *vertices, int num_vertices,
                       const int *indices, int num_indices);
int SDL_PollEvent(SDL_Event *event);
uint64_t SDL_GetTicks64(void);
uint32_t SDL_GetTicks(void);
void SDL_Delay(uint32_t ms);
void SDL_GetWindowSize(SDL_Window *window, int *w, int *h);
void SDL_GetRendererOutputSize(SDL_Renderer *renderer, int *w, int *h);

#ifdef __cplusplus
}
#endif

#endif /* BGM4_SDL2_HOST_SHIM_H */
