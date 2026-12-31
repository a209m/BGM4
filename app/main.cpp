#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <stddef.h>
#include "app/app_internal.h"
#include "common/paths.h"
#include "common/ps4_runtime_hygiene.h"

#include "imgui.h"
#include <SDL.h>

#ifndef BGM4_HOST_TEST
#include "backends/imgui_impl_sdl2.h"
#include "backends/imgui_impl_sdlrenderer2.h"
#endif

#ifdef __ORBIS__
#include <orbis/Pad.h>
#include <orbis/Sysmodule.h>
#include <orbis/UserService.h>
#endif

#include <memory>
#include <new>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __ORBIS__
#ifndef ORBIS_USER_SERVICE_ERROR_ALREADY_INITIALIZED
#define ORBIS_USER_SERVICE_ERROR_ALREADY_INITIALIZED ((int)0x80960003U)
#endif
#ifndef ORBIS_PAD_ERROR_ALREADY_INITIALIZED
#define ORBIS_PAD_ERROR_ALREADY_INITIALIZED ((int)0x80920004U)
#endif
#endif

#ifndef BGM4_HOST_TEST

namespace {

static constexpr uint32_t kFrameActiveMs = 33U;
static constexpr uint32_t kFrameIdleMs = 100U;
static constexpr uint64_t kActiveHoldMs = 1000U;

#ifdef __ORBIS__
static constexpr int kPadDeadzone = 8000;
static constexpr uint64_t kPadRepeatDelayMs = 350U;
static constexpr uint64_t kPadRepeatRateMs = 70U;
static constexpr uint64_t kPadReconnectIntervalMs = 1000U;

enum PadBtnIdx {
    PAD_BTN_UP = 0,
    PAD_BTN_DOWN,
    PAD_BTN_LEFT,
    PAD_BTN_RIGHT,
    PAD_BTN_CROSS,
    PAD_BTN_CIRCLE,
    PAD_BTN_SQUARE,
    PAD_BTN_TRIANGLE,
    PAD_BTN_L1,
    PAD_BTN_R1,
    PAD_BTN_L2,
    PAD_BTN_R2,
    PAD_BTN_L3,
    PAD_BTN_R3,
    PAD_BTN_OPTIONS,
    PAD_BTN_COUNT
};

struct PadState {
    int initialized;
    int handle;
    uint64_t last_open_try_ms;
    uint8_t prev_held[PAD_BTN_COUNT];
    uint64_t held_since_ms[PAD_BTN_COUNT];
    uint64_t last_fire_ms[PAD_BTN_COUNT];
};

static void pad_reset_buttons(PadState *ps) {
    memset(ps->prev_held, 0, sizeof(ps->prev_held));
    memset(ps->held_since_ms, 0, sizeof(ps->held_since_ms));
    memset(ps->last_fire_ms, 0, sizeof(ps->last_fire_ms));
}

static void pad_try_open(PadState *ps, uint64_t now_ms) {
    if (ps->handle >= 0) {
        return;
    }
    if (ps->last_open_try_ms != 0U && (now_ms - ps->last_open_try_ms) < kPadReconnectIntervalMs) {
        return;
    }
    ps->last_open_try_ms = now_ms;
    if (!ps->initialized) {
        int pad_rc = scePadInit();
        if (pad_rc == 0 || static_cast<uint32_t>(pad_rc) == static_cast<uint32_t>(ORBIS_PAD_ERROR_ALREADY_INITIALIZED)) {
            ps->initialized = 1;
        } else {
            return;
        }
    }
    OrbisUserServiceUserId user_id = 0;
    if (sceUserServiceGetInitialUser(&user_id) != 0) {
        return;
    }
    int h = scePadOpen(user_id, ORBIS_PAD_PORT_TYPE_STANDARD, 0, nullptr);
    if (h >= 0) {
        ps->handle = h;
        pad_reset_buttons(ps);
        bgm4_log(BGM4_LOG_INFO, "DualShock 4 pad opened (handle=%d)", h);
    }
}

static int pad_button_fires(PadState *ps, int idx, int held, int repeatable, uint64_t now_ms) {
    int fire = 0;
    if (held) {
        if (!ps->prev_held[idx]) {
            ps->held_since_ms[idx] = now_ms;
            ps->last_fire_ms[idx] = now_ms;
            fire = 1;
        } else if (repeatable &&
                   (now_ms - ps->held_since_ms[idx]) >= kPadRepeatDelayMs &&
                   (now_ms - ps->last_fire_ms[idx]) >= kPadRepeatRateMs) {
            ps->last_fire_ms[idx] = now_ms;
            fire = 1;
        }
    }
    ps->prev_held[idx] = static_cast<uint8_t>(held ? 1 : 0);
    return fire;
}

static void pad_poll(PadState *ps, uint64_t now_ms, bgm4_input_t *out) {
    if (ps->handle < 0) {
        pad_try_open(ps, now_ms);
        return;
    }
    OrbisPadData data;
    memset(&data, 0, sizeof(data));
    int rc = scePadReadState(ps->handle, &data);
    if (rc < 0 || !data.connected) {
        bgm4_log(BGM4_LOG_WARN, "DualShock 4 disconnected; will retry");
        scePadClose(ps->handle);
        ps->handle = -1;
        ps->last_open_try_ms = now_ms;
        pad_reset_buttons(ps);
        return;
    }

    int lx = (static_cast<int>(data.leftStick.x) - 128) * 256;
    int ly = (static_cast<int>(data.leftStick.y) - 128) * 256;
    uint32_t btn = data.buttons;

    out->up |= pad_button_fires(ps, PAD_BTN_UP,
                                (btn & ORBIS_PAD_BUTTON_UP) != 0 || ly < -kPadDeadzone, 1, now_ms);
    out->down |= pad_button_fires(ps, PAD_BTN_DOWN,
                                  (btn & ORBIS_PAD_BUTTON_DOWN) != 0 || ly > kPadDeadzone, 1, now_ms);
    out->left |= pad_button_fires(ps, PAD_BTN_LEFT,
                                  (btn & ORBIS_PAD_BUTTON_LEFT) != 0 || lx < -kPadDeadzone, 1, now_ms);
    out->right |= pad_button_fires(ps, PAD_BTN_RIGHT,
                                   (btn & ORBIS_PAD_BUTTON_RIGHT) != 0 || lx > kPadDeadzone, 1, now_ms);
    out->cross |= pad_button_fires(ps, PAD_BTN_CROSS,
                                   (btn & ORBIS_PAD_BUTTON_CROSS) != 0, 0, now_ms);
    out->circle |= pad_button_fires(ps, PAD_BTN_CIRCLE,
                                    (btn & ORBIS_PAD_BUTTON_CIRCLE) != 0, 0, now_ms);
    out->square |= pad_button_fires(ps, PAD_BTN_SQUARE,
                                    (btn & ORBIS_PAD_BUTTON_SQUARE) != 0, 0, now_ms);
    out->triangle |= pad_button_fires(ps, PAD_BTN_TRIANGLE,
                                      (btn & ORBIS_PAD_BUTTON_TRIANGLE) != 0, 0, now_ms);
    out->l1 |= pad_button_fires(ps, PAD_BTN_L1,
                                (btn & ORBIS_PAD_BUTTON_L1) != 0, 0, now_ms);
    out->r1 |= pad_button_fires(ps, PAD_BTN_R1,
                                (btn & ORBIS_PAD_BUTTON_R1) != 0, 0, now_ms);
    out->l2 |= pad_button_fires(ps, PAD_BTN_L2,
                                (btn & ORBIS_PAD_BUTTON_L2) != 0 || data.analogButtons.l2 > 128,
                                1, now_ms);
    out->r2 |= pad_button_fires(ps, PAD_BTN_R2,
                                (btn & ORBIS_PAD_BUTTON_R2) != 0 || data.analogButtons.r2 > 128,
                                1, now_ms);
    out->l3 |= pad_button_fires(ps, PAD_BTN_L3,
                                (btn & ORBIS_PAD_BUTTON_L3) != 0, 0, now_ms);
    out->r3 |= pad_button_fires(ps, PAD_BTN_R3,
                                (btn & ORBIS_PAD_BUTTON_R3) != 0, 0, now_ms);
    out->options |= pad_button_fires(ps, PAD_BTN_OPTIONS,
                                     (btn & ORBIS_PAD_BUTTON_OPTIONS) != 0, 0, now_ms);
}

static void pad_close(PadState *ps) {
    if (ps->handle >= 0) {
        scePadClose(ps->handle);
        ps->handle = -1;
    }
}
#else
static void map_host_key(int sym, bgm4_input_t *out) {
    switch (sym) {
        case SDLK_UP:     out->up = 1; break;
        case SDLK_DOWN:   out->down = 1; break;
        case SDLK_LEFT:   out->left = 1; break;
        case SDLK_RIGHT:  out->right = 1; break;
        case SDLK_RETURN: out->cross = 1; break;
        case SDLK_ESCAPE: out->circle = 1; break;
        case SDLK_x:      out->square = 1; break;
        case SDLK_r:      out->triangle = 1; break;
        case SDLK_q:      out->l1 = 1; break;
        case SDLK_e:      out->r1 = 1; break;
        case SDLK_z:      out->l2 = 1; break;
        case SDLK_c:      out->r2 = 1; break;
        case SDLK_p:      out->l3 = 1; break;
        case SDLK_b:      out->r3 = 1; break;
        case SDLK_SPACE:  out->options = 1; break;
        default:          break;
    }
}
#endif

static uint32_t frame_delay_ms(const bgm4_ui_state_t *ui, int had_input,
                               uint64_t now_ms, uint64_t last_active_ms) {
    if (had_input || ui->dirty || (now_ms - last_active_ms) < kActiveHoldMs) {
        return kFrameActiveMs;
    }
    if (ui->state.status == BGM4_STATUS_PLAYING ||
        ui->state.status == BGM4_STATUS_BUFFERING ||
        ui->dl.status == BGM4_DL_DOWNLOADING) {
        return kFrameActiveMs;
    }
    return kFrameIdleMs;
}

} // namespace

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    bgm4_stdio_lock_init();
#ifdef __ORBIS__
    if (sceSysmoduleIsLoaded(ORBIS_SYSMODULE_RANDOM) != 0) {
        int rnd_rc = sceSysmoduleLoadModule(ORBIS_SYSMODULE_RANDOM);
        if (rnd_rc != 0) {
            bgm4_log(BGM4_LOG_WARN,
                     "sceSysmoduleLoadModule(ORBIS_SYSMODULE_RANDOM) failed: 0x%08X",
                     static_cast<unsigned int>(rnd_rc));
        }
    }
#endif
    bgm4_ensure_dirs();
    offline_dl_sweep_stale_parts(BGM4_CACHE_DIR);

    /* Video subsystem only so SDL never touches Orbis pad handles. */
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        bgm4_log(BGM4_LOG_ERROR, "SDL_Init(SDL_INIT_VIDEO) failed: %s", SDL_GetError());
        return 1;
    }

    SDL_Window *window = SDL_CreateWindow("BGM4",
                                          SDL_WINDOWPOS_CENTERED,
                                          SDL_WINDOWPOS_CENTERED,
                                          BGM4_UI_WIDTH,
                                          BGM4_UI_HEIGHT,
                                          SDL_WINDOW_SHOWN);
    if (!window) {
        bgm4_log(BGM4_LOG_ERROR, "SDL_CreateWindow failed: %s", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    /* Software renderer strictly. */
    SDL_Renderer *renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
    if (!renderer) {
        bgm4_log(BGM4_LOG_ERROR, "SDL_CreateRenderer failed: %s", SDL_GetError());
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    SDL_RenderSetLogicalSize(renderer, BGM4_UI_WIDTH, BGM4_UI_HEIGHT);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;

    bgm4_ui_apply_theme();
    ImGui_ImplSDL2_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDL2_SetGamepadMode(ImGui_ImplSDL2_GamepadMode_Manual);
    ImGui_ImplSDLRenderer2_Init(renderer);

    bgm4_ipc_client_t *cli = ipc_client_create(BGM4_IPC_HOST, BGM4_IPC_PORT);
    if (cli) {
        ipc_client_start(cli);
    }
    bgm4_offline_dl_t *dl = offline_dl_create(cli);
    if (dl) {
        offline_dl_start(dl);
    }

    auto ui = std::unique_ptr<bgm4_ui_state_t>(new (std::nothrow) bgm4_ui_state_t());
    if (!ui) {
        bgm4_log(BGM4_LOG_ERROR, "Failed to allocate UI state");
        int dl_timed_out = 0;
        if (dl) {
            offline_dl_stop(dl);
            dl_timed_out = offline_dl_timed_out(dl);
            offline_dl_destroy(dl);
        }
        if (cli) {
            ipc_client_stop(cli);
            if (!dl_timed_out) {
                ipc_client_destroy(cli);
            }
        }
        ImGui_ImplSDLRenderer2_Shutdown();
        ImGui_ImplSDL2_Shutdown();
        ImGui::DestroyContext();
        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    bgm4_ui_init(ui.get());

#ifdef __ORBIS__
    int user_service_inited = 0;
    int us_rc = sceUserServiceInitialize(nullptr);
    if (us_rc == 0) {
        user_service_inited = 1;
    } else if (static_cast<uint32_t>(us_rc) != static_cast<uint32_t>(ORBIS_USER_SERVICE_ERROR_ALREADY_INITIALIZED)) {
        bgm4_log(BGM4_LOG_WARN, "sceUserServiceInitialize failed: 0x%08X",
                 static_cast<unsigned int>(us_rc));
    }
    PadState pad;
    memset(&pad, 0, sizeof(pad));
    pad.handle = -1;
    pad_try_open(&pad, SDL_GetTicks64());
#endif

    int running = 1;
    int in_background = 0;
    uint64_t last_active_ms = SDL_GetTicks64();

    while (running) {
        uint64_t frame_start = SDL_GetTicks64();
        bgm4_input_t input;
        memset(&input, 0, sizeof(input));

        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            ImGui_ImplSDL2_ProcessEvent(&ev);
            if (ev.type == SDL_QUIT || ev.type == SDL_APP_TERMINATING) {
                running = 0;
            } else if (ev.type == SDL_APP_WILLENTERBACKGROUND) {
                in_background = 1;
                if (cli && ui->config_dirty) {
                    (void)bgm4_ui_flush_config_sync(ui.get(), cli);
                }
            } else if (ev.type == SDL_APP_DIDENTERFOREGROUND) {
                in_background = 0;
                last_active_ms = frame_start;
                ui->dirty = 1;
#ifndef __ORBIS__
            } else if (ev.type == SDL_KEYDOWN) {
                map_host_key(ev.key.keysym.sym, &input);
#endif
            }
        }

        if (!running) {
            break;
        }
        if (in_background) {
            SDL_Delay(kFrameIdleMs);
            continue;
        }

#ifdef __ORBIS__
        pad_poll(&pad, frame_start, &input);
#endif

        bgm4_ui_sync_from_clients(ui.get(), cli, dl);
        int acted = bgm4_ui_handle_input(ui.get(), &input, cli, dl);
        if (acted || ui->dirty) {
            last_active_ms = frame_start;
        }

        ImGui_ImplSDLRenderer2_NewFrame();
        ImGui_ImplSDL2_NewFrame();
        ImGuiIO &frame_io = ImGui::GetIO();
        frame_io.DisplaySize = ImVec2(static_cast<float>(BGM4_UI_WIDTH),
                                      static_cast<float>(BGM4_UI_HEIGHT));
        frame_io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
        ImGui::NewFrame();

        bgm4_ui_render(ui.get());
        ui->dirty = 0;

        ImGui::Render();
        SDL_SetRenderDrawColor(renderer,
                               static_cast<uint8_t>((BGM4_COL_BG_HEX >> 16) & 0xFFU),
                               static_cast<uint8_t>((BGM4_COL_BG_HEX >> 8) & 0xFFU),
                               static_cast<uint8_t>(BGM4_COL_BG_HEX & 0xFFU),
                               255U);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData(), renderer);
        SDL_RenderPresent(renderer);

        uint32_t target_ms = frame_delay_ms(ui.get(), acted, frame_start, last_active_ms);
        uint64_t elapsed = SDL_GetTicks64() - frame_start;
        if (elapsed < target_ms) {
            SDL_Delay(static_cast<uint32_t>(target_ms - elapsed));
        }
    }

#ifdef __ORBIS__
    pad_close(&pad);
    if (user_service_inited) {
        sceUserServiceTerminate();
    }
#endif

    if (cli && ui->config_dirty) {
        (void)bgm4_ui_flush_config_sync(ui.get(), cli);
    }

    int dl_timed_out = 0;
    if (dl) {
        offline_dl_stop(dl);
        dl_timed_out = offline_dl_timed_out(dl);
        offline_dl_destroy(dl);
    }
    if (cli) {
        ipc_client_stop(cli);
        if (!dl_timed_out) {
            ipc_client_destroy(cli);
        }
    }

    ImGui_ImplSDLRenderer2_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();

    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}

#endif /* BGM4_HOST_TEST */
