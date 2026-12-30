#include "app/app_internal.h"
#include "imgui.h"

#include <cassert>
#include <cstdio>
#include <cstring>

int main() {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.DisplaySize = ImVec2(static_cast<float>(BGM4_UI_WIDTH),
                            static_cast<float>(BGM4_UI_HEIGHT));

    /* Build default font atlas without any GPU/SDL backend */
    unsigned char *pixels = nullptr;
    int w = 0, h = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    assert(pixels != nullptr && w > 0 && h > 0);

    bgm4_ui_state_t ui;
    bgm4_ui_init(&ui);
    bgm4_ui_apply_theme();

    /* Populate sample library for A-Z jump rail test */
    ui.library_count = 3;
    std::strcpy(ui.library[0].id, "t1");
    std::strcpy(ui.library[0].title, "Alpha");
    std::strcpy(ui.library[1].id, "t2");
    std::strcpy(ui.library[1].title, "Gamma");
    std::strcpy(ui.library[2].id, "t3");
    std::strcpy(ui.library[2].title, "Zephyr");

    ui.state.has_now_playing = 1;
    std::strcpy(ui.state.now_playing.id, "t2");
    std::strcpy(ui.state.now_playing.title, "Gamma");
    ui.state.position_ms = 42000;
    ui.state.duration_ms = 180000;
    std::strcpy(ui.state.icy_title, "Live DJ Set");

    /* L1/R1 view navigation */
    bgm4_input_t in{};
    in.r1 = 1;
    assert(bgm4_ui_handle_input(&ui, &in, nullptr, nullptr) == 1);
    assert(ui.active_view == BGM4_VIEW_QUEUE);
    in = bgm4_input_t{};
    in.r1 = 1;
    bgm4_ui_handle_input(&ui, &in, nullptr, nullptr);
    assert(ui.active_view == BGM4_VIEW_LIBRARY);

    /* L2/R2 A-Z jump rail */
    ui.az_index = 0;
    ui.selected_row = 0;
    assert(bgm4_ui_az_jump(&ui, 1) == 1);
    assert(ui.selected_row == 1 || ui.selected_row == 2 || ui.az_index > 0);

    /* R3 bookmark toggle (returns 1 on add, 0 on remove) & sets config_dirty */
    assert(bgm4_ui_toggle_bookmark(&ui) == 1);
    assert(ui.config.bookmark_count == 1 && ui.config_dirty == 1);
    ui.config_dirty = 0;
    assert(bgm4_ui_toggle_bookmark(&ui) == 0);
    assert(ui.config.bookmark_count == 0 && ui.config_dirty == 1);

    /* Pinned playlist toggle sets config_dirty */
    ui.config_dirty = 0;
    assert(bgm4_ui_toggle_pin(&ui, "pl1", "Favorites") >= 0);
    assert(ui.config.pinned_count == 1 && ui.config_dirty == 1);
    ui.config_dirty = 0;
    assert(bgm4_ui_toggle_pin(&ui, "pl1", "Favorites") >= 0);
    assert(ui.config.pinned_count == 0 && ui.config_dirty == 1);

    /* Large escaped track payload via cJSON (no 4096-byte truncation) */
    std::memset(ui.library[0].title, '"', BGM4_MAX_STR_LEN - 1);
    ui.library[0].title[BGM4_MAX_STR_LEN - 1] = '\0';
    std::memset(ui.library[0].artist, '\\', BGM4_MAX_STR_LEN - 1);
    ui.library[0].artist[BGM4_MAX_STR_LEN - 1] = '\0';
    ui.active_view = BGM4_VIEW_LIBRARY;
    ui.selected_row = 0;
    bgm4_ipc_client_t *cli = ipc_client_create("127.0.0.1", 48120);
    assert(cli != nullptr);
    in = bgm4_input_t{};
    in.cross = 1;
    assert(bgm4_ui_handle_input(&ui, &in, cli, nullptr) == 1);
    in = bgm4_input_t{};
    in.square = 1;
    assert(bgm4_ui_handle_input(&ui, &in, cli, nullptr) == 1);
    ui.active_view = BGM4_VIEW_DISCOVER;
    in = bgm4_input_t{};
    in.triangle = 1;
    assert(bgm4_ui_handle_input(&ui, &in, cli, nullptr) == 1);
    ipc_client_destroy(cli);

    /* Render every single view headlessly under ImGui */
    for (int v = 0; v < BGM4_VIEW_COUNT; v++) {
        ui.active_view = static_cast<bgm4_ui_view_t>(v);
        ImGui::NewFrame();
        bgm4_ui_render(&ui);
        ImGui::Render();
        ImDrawData *dd = ImGui::GetDrawData();
        assert(dd != nullptr && dd->TotalVtxCount > 0);
    }

    ImGui::DestroyContext();
    std::printf("TEST_UI_PASS\n");
    return 0;
}
