#include <stddef.h>
#include "app/app_internal.h"
#include "common/ipc_schema.h"
#include "cJSON.h"

#include "imgui.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

static const char *const kLegendText =
    "[X] Play  [O] Back  [Sq] Queue  [Tri] Cache  "
    "[L1/R1] Views  [L2/R2] A-Z  [R3] Bookmark  [OPTIONS] Play/Pause";

static ImVec4 col_from_hex(uint32_t rgb, float a = 1.0f) {
    return ImVec4(
        static_cast<float>((rgb >> 16) & 0xFFU) / 255.0f,
        static_cast<float>((rgb >> 8) & 0xFFU) / 255.0f,
        static_cast<float>(rgb & 0xFFU) / 255.0f,
        a);
}

static ImU32 col_u32(uint32_t rgb, float a = 1.0f) {
    return ImGui::ColorConvertFloat4ToU32(col_from_hex(rgb, a));
}

static void copy_str(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, dst_sz, "%s", src);
}

static void set_toast(bgm4_ui_state_t *ui, const char *msg) {
    if (!ui) {
        return;
    }
    copy_str(ui->status_toast, sizeof(ui->status_toast), msg ? msg : "");
}

static void format_ms(uint32_t ms, char *buf, size_t sz) {
    uint32_t total_sec = ms / 1000U;
    uint32_t h = total_sec / 3600U;
    uint32_t m = (total_sec % 3600U) / 60U;
    uint32_t s = total_sec % 60U;
    if (h > 0U) {
        snprintf(buf, sz, "%u:%02u:%02u", h, m, s);
    } else {
        snprintf(buf, sz, "%02u:%02u", m, s);
    }
}

static void format_bytes(uint64_t bytes, char *buf, size_t sz) {
    static const char *const units[] = {"B", "KB", "MB", "GB"};
    double val = static_cast<double>(bytes);
    size_t u = 0;
    while (val >= 1024.0 && u < 3U) {
        val /= 1024.0;
        u++;
    }
    if (u == 0U) {
        snprintf(buf, sz, "%llu %s", static_cast<unsigned long long>(bytes), units[u]);
    } else {
        snprintf(buf, sz, "%.1f %s", val, units[u]);
    }
}

static const char *source_label(bgm4_source_type_t s) {
    switch (s) {
        case BGM4_SOURCE_LOCAL:    return "LOCAL";
        case BGM4_SOURCE_SUBSONIC: return "SUBSONIC";
        case BGM4_SOURCE_ICY:      return "ICY";
        default:                   return "LOCAL";
    }
}

static const char *status_label(bgm4_status_t s) {
    switch (s) {
        case BGM4_STATUS_STOPPED:   return "STOPPED";
        case BGM4_STATUS_BUFFERING: return "BUFFERING";
        case BGM4_STATUS_PLAYING:   return "PLAYING";
        case BGM4_STATUS_PAUSED:    return "PAUSED";
        case BGM4_STATUS_ERROR:     return "ERROR";
        default:                    return "STOPPED";
    }
}

static const char *dl_status_label(bgm4_dl_status_t s) {
    switch (s) {
        case BGM4_DL_IDLE:        return "IDLE";
        case BGM4_DL_DOWNLOADING: return "DOWNLOADING";
        case BGM4_DL_DONE:        return "DONE";
        case BGM4_DL_ERROR:       return "ERROR";
        case BGM4_DL_CANCELLED:   return "CANCELLED";
        default:                  return "IDLE";
    }
}

static const char *repeat_label(bgm4_repeat_mode_t r) {
    switch (r) {
        case BGM4_REPEAT_OFF: return "OFF";
        case BGM4_REPEAT_ONE: return "ONE";
        case BGM4_REPEAT_ALL: return "ALL";
        default:              return "OFF";
    }
}

static const char *view_label(bgm4_ui_view_t v) {
    switch (v) {
        case BGM4_VIEW_NOW_PLAYING: return "Now Playing";
        case BGM4_VIEW_QUEUE:       return "Queue";
        case BGM4_VIEW_LIBRARY:     return "Library";
        case BGM4_VIEW_DISCOVER:    return "Discover";
        case BGM4_VIEW_BOOKMARKS:   return "Bookmarks";
        case BGM4_VIEW_OFFLINE:     return "Offline";
        case BGM4_VIEW_SETTINGS:    return "Settings";
        default:                    return "Now Playing";
    }
}

static int track_bucket(const bgm4_track_t *t) {
    if (!t || t->title[0] == '\0') {
        return 26;
    }
    unsigned char ch = static_cast<unsigned char>(t->title[0]);
    if (isalpha(ch)) {
        return toupper(ch) - 'A';
    }
    return 26;
}

static void az_label(int idx, char out[2]) {
    if (idx >= 0 && idx < 26) {
        out[0] = static_cast<char>('A' + idx);
    } else {
        out[0] = '#';
    }
    out[1] = '\0';
}

static char *build_single_track_payload(const bgm4_track_t *t, int replace_mode) {
    if (!t) {
        return nullptr;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return nullptr;
    }
    if (replace_mode) {
        cJSON_AddNumberToObject(root, BGM4_JSON_INDEX, 0);
    }
    cJSON *arr = cJSON_AddArrayToObject(root, BGM4_JSON_TRACKS);
    cJSON *item = cJSON_CreateObject();
    if (!arr || !item) {
        cJSON_Delete(item);
        cJSON_Delete(root);
        return nullptr;
    }
    cJSON_AddStringToObject(item, BGM4_JSON_TRACK_ID, t->id);
    cJSON_AddNumberToObject(item, BGM4_JSON_SOURCE, static_cast<int>(t->source));
    cJSON_AddNumberToObject(item, BGM4_JSON_CODEC, static_cast<int>(t->codec));
    cJSON_AddStringToObject(item, BGM4_JSON_TITLE, t->title);
    cJSON_AddStringToObject(item, BGM4_JSON_ARTIST, t->artist);
    cJSON_AddStringToObject(item, BGM4_JSON_ALBUM, t->album);
    cJSON_AddStringToObject(item, BGM4_JSON_URL, t->url);
    cJSON_AddStringToObject(item, BGM4_JSON_LOCAL_PATH, t->local_path);
    cJSON_AddStringToObject(item, BGM4_JSON_ART_PATH, t->art_path);
    cJSON_AddNumberToObject(item, BGM4_JSON_DURATION_MS, static_cast<double>(t->duration_ms));
    cJSON_AddNumberToObject(item, BGM4_JSON_SIZE_BYTES, static_cast<double>(t->size_bytes));
    cJSON_AddNumberToObject(item, BGM4_JSON_CACHED, t->cached);
    cJSON_AddItemToArray(arr, item);

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

static void mark_config_dirty(bgm4_ui_state_t *ui) {
    if (!ui) {
        return;
    }
    ui->config_dirty = 1;
    ui->config_dirty_gen++;
}

static char *build_config_sync_json(const bgm4_config_t *cfg) {
    if (!cfg) {
        return nullptr;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return nullptr;
    }
    /* Patch only bookmarks/pinned_playlists so server URL, user, stations, and password are never wiped. */

    cJSON *bms = cJSON_AddArrayToObject(root, BGM4_JSON_BOOKMARKS);
    if (bms) {
        for (uint32_t i = 0; i < cfg->bookmark_count && i < BGM4_MAX_BOOKMARKS; ++i) {
            cJSON *bm = cJSON_CreateObject();
            if (!bm) break;
            cJSON_AddStringToObject(bm, BGM4_JSON_TRACK_ID, cfg->bookmarks[i].track_id);
            cJSON_AddStringToObject(bm, BGM4_JSON_TITLE, cfg->bookmarks[i].title);
            cJSON_AddNumberToObject(bm, BGM4_JSON_POSITION_MS,
                                    static_cast<double>(cfg->bookmarks[i].position_ms));
            cJSON_AddItemToArray(bms, bm);
        }
    }

    cJSON *pins = cJSON_AddArrayToObject(root, BGM4_JSON_PINNED_PLAYLISTS);
    if (pins) {
        for (uint32_t i = 0; i < cfg->pinned_count && i < BGM4_MAX_PINNED_PLAYLISTS; ++i) {
            cJSON *pn = cJSON_CreateObject();
            if (!pn) break;
            cJSON_AddStringToObject(pn, BGM4_JSON_PLAYLIST_ID, cfg->pinned[i].id);
            cJSON_AddStringToObject(pn, BGM4_JSON_NAME, cfg->pinned[i].name);
            cJSON_AddItemToArray(pins, pn);
        }
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

static int post_config_sync(bgm4_ipc_client_t *cli, const bgm4_config_t *cfg) {
    if (!cli || !cfg) {
        return -1;
    }
    char *json = build_config_sync_json(cfg);
    if (!json) {
        return -1;
    }
    int rc = ipc_client_post_action(cli, BGM4_ROUTE_CONFIG, json);
    cJSON_free(json);
    return rc;
}

static void sync_pending_config(bgm4_ui_state_t *ui, bgm4_ipc_client_t *cli) {
    if (!ui || !cli || !ui->config_dirty) {
        return;
    }
    if (ui->config_dirty_gen == 0U) {
        ui->config_dirty_gen = 1U;
    }
    if (ui->config_posted_gen < ui->config_dirty_gen) {
        if (post_config_sync(cli, &ui->config) == 0) {
            ui->config_posted_gen = ui->config_dirty_gen;
            ui->config_ack_base_rev = ipc_client_get_config_post_enq_rev(cli);
            ui->config_wait_ticks = 0U;
        }
    } else {
        uint64_t cur_ack = ipc_client_get_config_post_ack_rev(cli);
        if (ui->config_ack_base_rev > 0U && cur_ack >= ui->config_ack_base_rev) {
            ui->config_dirty = 0;
            ui->config_wait_ticks = 0U;
            if (ipc_client_get_config(cli, &ui->config) == 0) {
                ui->synced_config_rev = ipc_client_get_config_rev(cli);
                ui->has_synced_config = 1;
                ui->dirty = 1;
            }
        } else {
            int err_http = 0;
            if (ui->config_ack_base_rev > 0U &&
                ipc_client_get_config_post_error(cli, ui->config_ack_base_rev, &err_http)) {
                ui->config_dirty = 0;
                ui->config_wait_ticks = 0U;
                ui->config_posted_gen = ui->config_dirty_gen;
                if (ipc_client_get_config(cli, &ui->config) == 0) {
                    ui->synced_config_rev = ipc_client_get_config_rev(cli);
                    ui->has_synced_config = 1;
                } else {
                    ui->has_synced_config = 0;
                }
                char msg[BGM4_MAX_STR_LEN];
                snprintf(msg, sizeof(msg), "Config save failed (HTTP %d)", err_http);
                set_toast(ui, msg);
                ui->dirty = 1;
            } else if (ipc_client_has_pending_config_post(cli)) {
                ui->config_wait_ticks = 0U;
            } else {
                ui->config_wait_ticks++;
                if (ui->config_wait_ticks >= 60U) {
                    ui->config_posted_gen = 0U;
                    ui->config_wait_ticks = 0U;
                }
            }
        }
    }
}

static void make_station_track(const bgm4_radio_station_t *st, uint32_t idx, bgm4_track_t *out) {
    memset(out, 0, sizeof(*out));
    snprintf(out->id, sizeof(out->id), "icy-%u", idx);
    out->source = BGM4_SOURCE_ICY;
    out->codec = BGM4_CODEC_MP3;
    copy_str(out->title, sizeof(out->title), st->name[0] ? st->name : "Radio Station");
    copy_str(out->artist, sizeof(out->artist), "Live Stream");
    copy_str(out->url, sizeof(out->url), st->url);
}

static int active_list_count(const bgm4_ui_state_t *ui) {
    switch (ui->active_view) {
        case BGM4_VIEW_QUEUE:
            return static_cast<int>(ui->queue_count);
        case BGM4_VIEW_LIBRARY:
            return static_cast<int>(ui->library_count);
        case BGM4_VIEW_DISCOVER:
            return static_cast<int>(ui->config.station_count);
        case BGM4_VIEW_BOOKMARKS:
            return static_cast<int>(ui->config.bookmark_count);
        case BGM4_VIEW_OFFLINE:
            return static_cast<int>(ui->library_count > 0U ? ui->library_count : ui->queue_count);
        default:
            return 0;
    }
}

static void clamp_selected_row(bgm4_ui_state_t *ui) {
    int count = active_list_count(ui);
    if (count <= 0) {
        ui->selected_row = 0;
        return;
    }
    if (ui->selected_row < 0) {
        ui->selected_row = 0;
    } else if (ui->selected_row >= count) {
        ui->selected_row = count - 1;
    }
}

static const bgm4_track_t *offline_selected_track(const bgm4_ui_state_t *ui) {
    if (ui->library_count > 0U) {
        if (ui->selected_row >= 0 && static_cast<uint32_t>(ui->selected_row) < ui->library_count) {
            return &ui->library[ui->selected_row];
        }
        return &ui->library[0];
    }
    if (ui->queue_count > 0U) {
        if (ui->selected_row >= 0 && static_cast<uint32_t>(ui->selected_row) < ui->queue_count) {
            return &ui->queue[ui->selected_row];
        }
        return &ui->queue[0];
    }
    return nullptr;
}

static const bgm4_track_t *bookmark_target_track(const bgm4_ui_state_t *ui) {
    if (ui->state.has_now_playing && ui->state.now_playing.id[0] != '\0') {
        return &ui->state.now_playing;
    }
    if (ui->state.current_index >= 0 &&
        static_cast<uint32_t>(ui->state.current_index) < ui->queue_count) {
        return &ui->queue[ui->state.current_index];
    }
    if (ui->active_view == BGM4_VIEW_QUEUE && ui->selected_row >= 0 &&
        static_cast<uint32_t>(ui->selected_row) < ui->queue_count) {
        return &ui->queue[ui->selected_row];
    }
    if (ui->active_view == BGM4_VIEW_LIBRARY && ui->selected_row >= 0 &&
        static_cast<uint32_t>(ui->selected_row) < ui->library_count) {
        return &ui->library[ui->selected_row];
    }
    return nullptr;
}

static int post_volume(bgm4_ipc_client_t *cli, int vol) {
    if (!cli) {
        return 0;
    }
    char body[64];
    snprintf(body, sizeof(body), "{\"%s\":%d}", BGM4_JSON_VOLUME, vol);
    return ipc_client_post_action(cli, BGM4_ROUTE_VOLUME, body);
}

static int post_seek(bgm4_ipc_client_t *cli, uint32_t pos_ms, const char *expected_track_id) {
    if (!cli) {
        return 0;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return -1;
    }
    cJSON_AddNumberToObject(root, BGM4_JSON_POSITION_MS, static_cast<double>(pos_ms));
    if (expected_track_id && expected_track_id[0] != '\0') {
        cJSON_AddStringToObject(root, "expected_track_id", expected_track_id);
    }
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) {
        return -1;
    }
    int rc = ipc_client_post_action(cli, BGM4_ROUTE_SEEK, body);
    cJSON_free(body);
    return rc;
}

static int post_mode(bgm4_ipc_client_t *cli, int shuffle, bgm4_repeat_mode_t repeat) {
    if (!cli) {
        return 0;
    }
    char body[96];
    snprintf(body, sizeof(body), "{\"%s\":%d,\"%s\":%d}",
             BGM4_JSON_SHUFFLE, shuffle ? 1 : 0,
             BGM4_JSON_REPEAT, static_cast<int>(repeat));
    return ipc_client_post_action(cli, BGM4_ROUTE_MODE, body);
}

static void draw_pill(const char *label, uint32_t bg_hex, uint32_t fg_hex, uint32_t border_hex,
                      float pad_x = 8.0f, float pad_y = 3.0f) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImVec2 ts = ImGui::CalcTextSize(label);
    ImVec2 q(p.x + ts.x + pad_x * 2.0f, p.y + ts.y + pad_y * 2.0f);
    dl->AddRectFilled(p, q, col_u32(bg_hex), 4.0f);
    dl->AddRect(p, q, col_u32(border_hex), 4.0f);
    dl->AddText(ImVec2(p.x + pad_x, p.y + pad_y), col_u32(fg_hex), label);
    ImGui::Dummy(ImVec2(q.x - p.x, q.y - p.y));
}

static void draw_bar(float width, float height, float frac, uint32_t fill_hex) {
    if (frac < 0.0f) {
        frac = 0.0f;
    } else if (frac > 1.0f) {
        frac = 1.0f;
    }
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImVec2 q(p.x + width, p.y + height);
    dl->AddRectFilled(p, q, col_u32(BGM4_COL_SURFACE_ELEV_HEX), 3.0f);
    dl->AddRect(p, q, col_u32(BGM4_COL_BORDER_HEX), 3.0f);
    if (frac > 0.001f) {
        float fw = width * frac;
        if (fw < 4.0f) {
            fw = 4.0f;
        }
        dl->AddRectFilled(p, ImVec2(p.x + fw, q.y), col_u32(fill_hex), 3.0f);
    }
    ImGui::Dummy(ImVec2(width, height));
}

static void draw_card_begin(const char *id, ImVec2 size, uint32_t bg_hex) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, col_from_hex(bg_hex));
    ImGui::PushStyleColor(ImGuiCol_Border, col_from_hex(BGM4_COL_BORDER_HEX));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f, 14.0f));
    ImGui::BeginChild(id, size, ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar);
}

static void draw_card_end(void) {
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
}

static void render_header(bgm4_ui_state_t *ui, float width, float height) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 origin = ImGui::GetCursorScreenPos();
    dl->AddRectFilled(origin, ImVec2(origin.x + width, origin.y + height),
                      col_u32(BGM4_COL_SURFACE_HEX), 6.0f);
    dl->AddRect(origin, ImVec2(origin.x + width, origin.y + height),
                col_u32(BGM4_COL_BORDER_HEX), 6.0f);
    dl->AddRectFilled(ImVec2(origin.x + 12.0f, origin.y + 11.0f),
                      ImVec2(origin.x + 16.0f, origin.y + height - 11.0f),
                      col_u32(BGM4_COL_ACCENT_HEX), 2.0f);

    ImGui::SetCursorScreenPos(ImVec2(origin.x + 26.0f, origin.y + (height - ImGui::GetTextLineHeight()) * 0.5f));
    ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_PRIMARY_HEX), "BGM4");

    float tab_x = origin.x + 92.0f;
    for (int i = 0; i < BGM4_VIEW_COUNT; ++i) {
        bgm4_ui_view_t v = static_cast<bgm4_ui_view_t>(i);
        const char *lbl = view_label(v);
        ImVec2 ts = ImGui::CalcTextSize(lbl);
        float tw = ts.x + 20.0f;
        ImVec2 p(tab_x, origin.y + 7.0f);
        ImVec2 q(tab_x + tw, origin.y + height - 7.0f);
        bool active = (ui->active_view == v);
        if (active) {
            dl->AddRectFilled(p, q, col_u32(BGM4_COL_ACCENT_SOFT_HEX), 4.0f);
            dl->AddRectFilled(ImVec2(p.x + 4.0f, q.y - 2.0f), ImVec2(q.x - 4.0f, q.y),
                              col_u32(BGM4_COL_ACCENT_HEX), 1.0f);
        }
        ImGui::SetCursorScreenPos(p);
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("tab", ImVec2(tw, q.y - p.y))) {
            ui->active_view = v;
            ui->selected_row = 0;
            ui->az_rail_open = 0;
            ui->dirty = 1;
        }
        ImGui::PopID();
        dl->AddText(ImVec2(p.x + 10.0f, p.y + (q.y - p.y - ts.y) * 0.5f),
                    col_u32(active ? BGM4_COL_TEXT_PRIMARY_HEX : BGM4_COL_TEXT_MUTED_HEX), lbl);
        tab_x += tw + 6.0f;
    }

    const char *conn_lbl = ui->connected ? "COMPANION ONLINE" : "COMPANION OFFLINE";
    uint32_t conn_col = ui->connected ? BGM4_COL_STATUS_OK_HEX : BGM4_COL_STATUS_ERR_HEX;
    ImVec2 cs = ImGui::CalcTextSize(conn_lbl);
    float pill_w = cs.x + 32.0f;
    ImGui::SetCursorScreenPos(ImVec2(origin.x + width - pill_w - 12.0f,
                                     origin.y + (height - (cs.y + 6.0f)) * 0.5f));
    draw_pill(conn_lbl, BGM4_COL_SURFACE_ELEV_HEX, conn_col, BGM4_COL_BORDER_HEX, 16.0f, 3.0f);
    dl->AddCircleFilled(ImVec2(origin.x + width - pill_w - 4.0f, origin.y + height * 0.5f),
                        3.5f, col_u32(conn_col));

    if (ui->status_toast[0] != '\0') {
        ImVec2 toast_sz = ImGui::CalcTextSize(ui->status_toast);
        float max_toast_w = (origin.x + width - pill_w - 24.0f) - (tab_x + 10.0f);
        if (max_toast_w > 90.0f && toast_sz.x + 16.0f <= max_toast_w) {
            ImGui::SetCursorScreenPos(ImVec2(origin.x + width - pill_w - 24.0f - (toast_sz.x + 16.0f),
                                             origin.y + (height - (toast_sz.y + 6.0f)) * 0.5f));
            draw_pill(ui->status_toast, BGM4_COL_ACCENT_SOFT_HEX, BGM4_COL_ACCENT_HEX,
                      BGM4_COL_BORDER_HEX, 8.0f, 3.0f);
        }
    }

    ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + height));
    ImGui::Dummy(ImVec2(width, 0.0f));
}

static void render_now_playing(bgm4_ui_state_t *ui, float width, float height) {
    float gap = 16.0f;
    float left_w = width * 0.62f;
    float right_w = width - left_w - gap;
    const bgm4_track_t *tr = ui->state.has_now_playing ? &ui->state.now_playing : nullptr;

    draw_card_begin("##np_hero", ImVec2(left_w, height), BGM4_COL_SURFACE_HEX);
    {
        draw_pill(source_label(tr ? tr->source : BGM4_SOURCE_LOCAL),
                  BGM4_COL_SURFACE_ELEV_HEX, BGM4_COL_TEXT_PRIMARY_HEX, BGM4_COL_BORDER_HEX);
        ImGui::SameLine(0.0f, 8.0f);
        uint32_t st_col = BGM4_COL_TEXT_MUTED_HEX;
        if (ui->state.status == BGM4_STATUS_PLAYING) {
            st_col = BGM4_COL_STATUS_OK_HEX;
        } else if (ui->state.status == BGM4_STATUS_ERROR) {
            st_col = BGM4_COL_STATUS_ERR_HEX;
        } else if (ui->state.status == BGM4_STATUS_BUFFERING ||
                   ui->state.status == BGM4_STATUS_PAUSED) {
            st_col = BGM4_COL_ACCENT_HEX;
        }
        draw_pill(status_label(ui->state.status), BGM4_COL_SURFACE_ELEV_HEX, st_col,
                  BGM4_COL_BORDER_HEX);
        if (ui->state.icy_title[0] != '\0') {
            ImGui::SameLine(0.0f, 8.0f);
            draw_pill("ICY LIVE", BGM4_COL_ACCENT_SOFT_HEX, BGM4_COL_ACCENT_HEX,
                      BGM4_COL_ACCENT_HEX);
        }

        ImGui::Spacing();
        ImGui::Spacing();
        ImGui::Spacing();

        const char *title = (tr && tr->title[0] != '\0') ? tr->title : "No Track Loaded";
        const char *artist = (tr && tr->artist[0] != '\0') ? tr->artist : "Press R1 for Library or Discover";
        const char *album = (tr && tr->album[0] != '\0') ? tr->album : "";

        ImGui::SetWindowFontScale(2.1f);
        ImGui::PushTextWrapPos(left_w - 32.0f);
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_PRIMARY_HEX), "%s", title);
        ImGui::PopTextWrapPos();
        ImGui::SetWindowFontScale(1.0f);

        ImGui::Spacing();
        ImGui::SetWindowFontScale(1.25f);
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX), "%s", artist);
        if (album[0] != '\0') {
            ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX, 0.85f), "%s", album);
        }
        ImGui::SetWindowFontScale(1.0f);

        if (ui->state.icy_title[0] != '\0') {
            ImGui::Spacing();
            ImGui::TextColored(col_from_hex(BGM4_COL_ACCENT_HEX), "LIVE: %s", ui->state.icy_title);
        }

        ImGui::SetCursorPosY(height - 76.0f);
        float bar_w = left_w - 32.0f;
        uint32_t dur = ui->state.duration_ms ? ui->state.duration_ms : (tr ? tr->duration_ms : 0U);
        float frac = (dur > 0U)
            ? static_cast<float>(ui->state.position_ms) / static_cast<float>(dur)
            : (ui->state.status == BGM4_STATUS_PLAYING ? 1.0f : 0.0f);
        draw_bar(bar_w, 12.0f, frac, BGM4_COL_ACCENT_HEX);

        char pos_buf[32];
        char dur_buf[32];
        format_ms(ui->state.position_ms, pos_buf, sizeof(pos_buf));
        if (dur > 0U) {
            format_ms(dur, dur_buf, sizeof(dur_buf));
        } else if (tr && tr->source == BGM4_SOURCE_ICY) {
            copy_str(dur_buf, sizeof(dur_buf), "LIVE");
        } else {
            copy_str(dur_buf, sizeof(dur_buf), "--:--");
        }
        ImGui::Spacing();
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_PRIMARY_HEX), "%s", pos_buf);
        ImVec2 ds = ImGui::CalcTextSize(dur_buf);
        ImGui::SameLine(bar_w - ds.x + 16.0f);
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX), "%s", dur_buf);
    }
    draw_card_end();

    ImGui::SameLine(0.0f, gap);

    draw_card_begin("##np_side", ImVec2(right_w, height), BGM4_COL_SURFACE_HEX);
    {
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX), "DECK CONTROLS");
        ImGui::Separator();
        ImGui::Spacing();

        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX), "VOLUME");
        ImGui::SameLine(right_w - 72.0f);
        ImGui::TextColored(col_from_hex(BGM4_COL_ACCENT_HEX), "%d%%", ui->state.volume);
        draw_bar(right_w - 32.0f, 10.0f, static_cast<float>(ui->state.volume) / 100.0f,
                 BGM4_COL_ACCENT_HEX);

        ImGui::Spacing();
        ImGui::Spacing();
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX), "SHUFFLE");
        ImGui::SameLine(right_w - 92.0f);
        draw_pill(ui->state.shuffle ? "ON" : "OFF",
                  ui->state.shuffle ? BGM4_COL_ACCENT_SOFT_HEX : BGM4_COL_SURFACE_ELEV_HEX,
                  ui->state.shuffle ? BGM4_COL_ACCENT_HEX : BGM4_COL_TEXT_MUTED_HEX,
                  ui->state.shuffle ? BGM4_COL_ACCENT_HEX : BGM4_COL_BORDER_HEX);

        ImGui::Spacing();
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX), "REPEAT");
        ImGui::SameLine(right_w - 92.0f);
        bool rep_on = (ui->state.repeat != BGM4_REPEAT_OFF);
        draw_pill(repeat_label(ui->state.repeat),
                  rep_on ? BGM4_COL_ACCENT_SOFT_HEX : BGM4_COL_SURFACE_ELEV_HEX,
                  rep_on ? BGM4_COL_ACCENT_HEX : BGM4_COL_TEXT_MUTED_HEX,
                  rep_on ? BGM4_COL_ACCENT_HEX : BGM4_COL_BORDER_HEX);

        ImGui::Spacing();
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX), "QUEUE");
        ImGui::SameLine(right_w - 110.0f);
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_PRIMARY_HEX), "%u / %u",
                           ui->queue_count, BGM4_QUEUE_MAX_TRACKS);

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX), "D-PAD L/R   Seek -/+ 10s");
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX), "[Sq]        Toggle Shuffle");
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX), "[Tri]       Cycle Repeat");
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX), "[R3]        Save Bookmark");
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX), "[OPTIONS]   Play / Pause");

        if (ui->state.last_error[0] != '\0') {
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();
            ImGui::PushTextWrapPos(right_w - 32.0f);
            ImGui::TextColored(col_from_hex(BGM4_COL_STATUS_ERR_HEX), "ERR: %s",
                               ui->state.last_error);
            ImGui::PopTextWrapPos();
        }
    }
    draw_card_end();
}

static void draw_track_row(int idx, const bgm4_track_t *tr, bool selected, bool active,
                           const char *badge, uint32_t badge_col, float width) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float row_h = 34.0f;
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImVec2 q(p.x + width, p.y + row_h);

    if (selected) {
        dl->AddRectFilled(p, q, col_u32(BGM4_COL_ACCENT_SOFT_HEX), 4.0f);
        dl->AddRect(p, q, col_u32(BGM4_COL_BORDER_HEX), 4.0f);
    } else if ((idx % 2) == 1) {
        dl->AddRectFilled(p, q, col_u32(BGM4_COL_SURFACE_ELEV_HEX, 0.35f), 2.0f);
    }
    if (active) {
        dl->AddRectFilled(p, ImVec2(p.x + 4.0f, q.y), col_u32(BGM4_COL_ACCENT_HEX), 2.0f);
    } else if (selected) {
        dl->AddRectFilled(p, ImVec2(p.x + 3.0f, q.y), col_u32(BGM4_COL_ACCENT_HEX, 0.7f), 1.0f);
    }

    float text_y = p.y + (row_h - ImGui::GetTextLineHeight()) * 0.5f;
    char idx_buf[16];
    snprintf(idx_buf, sizeof(idx_buf), "%d", idx + 1);
    dl->AddText(ImVec2(p.x + 12.0f, text_y),
                col_u32(active ? BGM4_COL_ACCENT_HEX : BGM4_COL_TEXT_MUTED_HEX), idx_buf);

    const char *title = tr->title[0] ? tr->title : tr->id;
    uint32_t tcol = active ? BGM4_COL_ACCENT_HEX : BGM4_COL_TEXT_PRIMARY_HEX;
    dl->AddText(ImVec2(p.x + 56.0f, text_y), col_u32(tcol), title);

    if (tr->artist[0] != '\0') {
        dl->AddText(ImVec2(p.x + width * 0.48f, text_y),
                    col_u32(BGM4_COL_TEXT_MUTED_HEX), tr->artist);
    }

    if (badge && badge[0] != '\0') {
        dl->AddText(ImVec2(p.x + width - 170.0f, text_y), col_u32(badge_col), badge);
    }

    char dur_buf[32];
    if (tr->duration_ms > 0U) {
        format_ms(tr->duration_ms, dur_buf, sizeof(dur_buf));
    } else if (tr->source == BGM4_SOURCE_ICY) {
        copy_str(dur_buf, sizeof(dur_buf), "LIVE");
    } else {
        copy_str(dur_buf, sizeof(dur_buf), "--:--");
    }
    ImVec2 ds = ImGui::CalcTextSize(dur_buf);
    dl->AddText(ImVec2(p.x + width - ds.x - 14.0f, text_y),
                col_u32(BGM4_COL_TEXT_MUTED_HEX), dur_buf);

    ImGui::Dummy(ImVec2(width, row_h + 2.0f));
}

static void render_queue(bgm4_ui_state_t *ui, float width, float height) {
    draw_card_begin("##view_queue", ImVec2(width, height), BGM4_COL_SURFACE_HEX);
    ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_PRIMARY_HEX), "QUEUE");
    ImGui::SameLine(0.0f, 12.0f);
    char cnt_buf[32];
    snprintf(cnt_buf, sizeof(cnt_buf), "%u / %u", ui->queue_count, BGM4_QUEUE_MAX_TRACKS);
    draw_pill(cnt_buf, BGM4_COL_SURFACE_ELEV_HEX, BGM4_COL_ACCENT_HEX, BGM4_COL_BORDER_HEX);
    ImGui::SameLine(width - 330.0f);
    ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX),
                       "[X] Play  [Sq] Remove  [Tri] Clear");
    ImGui::Separator();
    ImGui::Spacing();

    ImGui::BeginChild("##queue_scroll", ImVec2(width - 32.0f, height - 74.0f),
                      ImGuiChildFlags_None);
    if (ui->queue_count == 0U) {
        ImGui::Spacing();
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX),
                           "Queue is empty. Add tracks from Library or Discover.");
    } else {
        float row_w = width - 48.0f;
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(ui->queue_count));
        if (ui->selected_row >= 0 && ui->selected_row < static_cast<int>(ui->queue_count)) {
            clipper.IncludeItemByIndex(ui->selected_row);
        }
        while (clipper.Step()) {
            for (int idx = clipper.DisplayStart; idx < clipper.DisplayEnd; ++idx) {
                bool sel = (idx == ui->selected_row);
                bool act = (idx == ui->state.current_index);
                draw_track_row(idx, &ui->queue[idx], sel, act,
                               source_label(ui->queue[idx].source),
                               BGM4_COL_TEXT_MUTED_HEX, row_w);
                if (sel) {
                    ImGui::SetScrollHereY(0.5f);
                }
            }
        }
    }
    ImGui::EndChild();
    draw_card_end();
}

static void render_az_rail(bgm4_ui_state_t *ui, float rail_w, float rail_h) {
    int present[27];
    memset(present, 0, sizeof(present));
    for (uint32_t i = 0; i < ui->library_count; ++i) {
        present[track_bucket(&ui->library[i])] = 1;
    }

    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImVec2 q(p.x + rail_w, p.y + rail_h);
    dl->AddRectFilled(p, q, col_u32(BGM4_COL_SURFACE_ELEV_HEX), 6.0f);
    dl->AddRect(p, q,
                col_u32(ui->az_rail_open ? BGM4_COL_ACCENT_HEX : BGM4_COL_BORDER_HEX), 6.0f);

    float slot_h = (rail_h - 8.0f) / 27.0f;
    for (int i = 0; i < 27; ++i) {
        char ch[2];
        az_label(i, ch);
        ImVec2 ts = ImGui::CalcTextSize(ch);
        ImVec2 sp(p.x + 4.0f, p.y + 4.0f + slot_h * static_cast<float>(i));
        ImVec2 sq(p.x + rail_w - 4.0f, sp.y + slot_h);
        bool active = (ui->az_index == i);
        if (active) {
            dl->AddRectFilled(sp, sq,
                              col_u32(ui->az_rail_open ? BGM4_COL_ACCENT_HEX : BGM4_COL_ACCENT_SOFT_HEX),
                              3.0f);
        }
        uint32_t fg = BGM4_COL_TEXT_MUTED_HEX;
        float alpha = present[i] ? 1.0f : 0.45f;
        if (active) {
            fg = ui->az_rail_open ? BGM4_COL_BG_HEX : BGM4_COL_ACCENT_HEX;
            alpha = 1.0f;
        } else if (present[i]) {
            fg = BGM4_COL_TEXT_PRIMARY_HEX;
        }
        dl->AddText(ImVec2(sp.x + (rail_w - 8.0f - ts.x) * 0.5f,
                           sp.y + (slot_h - ts.y) * 0.5f),
                    col_u32(fg, alpha), ch);
    }
    ImGui::Dummy(ImVec2(rail_w, rail_h));
}

static void render_library(bgm4_ui_state_t *ui, float width, float height) {
    float strip_h = 52.0f;
    draw_card_begin("##lib_pins", ImVec2(width, strip_h), BGM4_COL_SURFACE_HEX);
    ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX), "PINNED:");
    ImGui::SameLine(0.0f, 10.0f);
    if (ui->config.pinned_count == 0U) {
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX), "None");
    } else {
        for (uint32_t i = 0; i < ui->config.pinned_count && i < 6U; ++i) {
            draw_pill(ui->config.pinned[i].name[0]
                          ? ui->config.pinned[i].name
                          : ui->config.pinned[i].id,
                      BGM4_COL_ACCENT_SOFT_HEX, BGM4_COL_ACCENT_HEX, BGM4_COL_BORDER_HEX);
            ImGui::SameLine(0.0f, 8.0f);
        }
    }
    ImGui::SameLine(width - 190.0f);
    if (ImGui::SmallButton("[L3] Pin USB0 Local")) {
        bgm4_ui_toggle_pin(ui, "usb0-local", "USB0 Local");
    }
    draw_card_end();

    ImGui::Spacing();
    float body_h = height - strip_h - 8.0f;
    float rail_w = 40.0f;
    float gap = 10.0f;
    float list_w = width - rail_w - gap;

    draw_card_begin("##lib_list", ImVec2(list_w, body_h), BGM4_COL_SURFACE_HEX);
    char hdr_buf[64];
    snprintf(hdr_buf, sizeof(hdr_buf), "LOCAL CACHE & USB0 (%u)", ui->library_count);
    ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_PRIMARY_HEX), "%s", hdr_buf);
    ImGui::SameLine(list_w - 380.0f);
    ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX),
                       "[L3] Pin  [L2/R2] A-Z  [X] Play  [Sq] Queue");
    ImGui::Separator();
    ImGui::Spacing();

    ImGui::BeginChild("##lib_scroll", ImVec2(list_w - 32.0f, body_h - 70.0f),
                      ImGuiChildFlags_None);
    if (ui->library_count == 0U) {
        ImGui::Spacing();
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX),
                           "No local or USB0 tracks indexed yet.");
    } else {
        float row_w = list_w - 48.0f;
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(ui->library_count));
        if (ui->selected_row >= 0 && ui->selected_row < static_cast<int>(ui->library_count)) {
            clipper.IncludeItemByIndex(ui->selected_row);
        }
        while (clipper.Step()) {
            for (int idx = clipper.DisplayStart; idx < clipper.DisplayEnd; ++idx) {
                bool sel = (idx == ui->selected_row);
                const char *badge = ui->library[idx].cached ? "CACHED" : "USB0";
                uint32_t bcol = ui->library[idx].cached ? BGM4_COL_STATUS_OK_HEX : BGM4_COL_TEXT_MUTED_HEX;
                draw_track_row(idx, &ui->library[idx], sel, false,
                               badge, bcol, row_w);
                if (sel) {
                    ImGui::SetScrollHereY(0.5f);
                }
            }
        }
    }
    ImGui::EndChild();
    draw_card_end();

    ImGui::SameLine(0.0f, gap);
    render_az_rail(ui, rail_w, body_h);
}

static void render_discover(bgm4_ui_state_t *ui, float width, float height) {
    float top_h = 84.0f;
    draw_card_begin("##disc_sub", ImVec2(width, top_h), BGM4_COL_SURFACE_HEX);
    ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_PRIMARY_HEX), "OPENSUBSONIC SERVER");
    ImGui::SameLine(0.0f, 12.0f);
    bool cfg_ok = (ui->config.subsonic_url[0] != '\0');
    draw_pill(cfg_ok ? "CONFIGURED" : "NOT SET",
              BGM4_COL_SURFACE_ELEV_HEX,
              cfg_ok ? BGM4_COL_STATUS_OK_HEX : BGM4_COL_TEXT_MUTED_HEX,
              BGM4_COL_BORDER_HEX);
    ImGui::Spacing();
    ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX), "%s  |  User: %s  |  [Tri] Browse",
                       cfg_ok ? ui->config.subsonic_url : "No server URL configured",
                       ui->config.subsonic_user[0] ? ui->config.subsonic_user : "(none)");
    draw_card_end();

    ImGui::Spacing();
    float list_h = height - top_h - 8.0f;
    draw_card_begin("##disc_radio", ImVec2(width, list_h), BGM4_COL_SURFACE_HEX);
    ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_PRIMARY_HEX), "ICECAST / SHOUTCAST PRESETS");
    ImGui::SameLine(width - 250.0f);
    ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX), "[X] Tune  [Sq] Queue");
    ImGui::Separator();
    ImGui::Spacing();

    ImGui::BeginChild("##radio_scroll", ImVec2(width - 32.0f, list_h - 70.0f),
                      ImGuiChildFlags_None);
    if (ui->config.station_count == 0U) {
        ImGui::Spacing();
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX),
                           "No preset stations in config.json.");
    } else {
        float row_w = width - 48.0f;
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(ui->config.station_count));
        if (ui->selected_row >= 0 && ui->selected_row < static_cast<int>(ui->config.station_count)) {
            clipper.IncludeItemByIndex(ui->selected_row);
        }
        while (clipper.Step()) {
            for (int idx = clipper.DisplayStart; idx < clipper.DisplayEnd; ++idx) {
                bgm4_track_t st_tr;
                make_station_track(&ui->config.stations[idx], static_cast<uint32_t>(idx), &st_tr);
                copy_str(st_tr.artist, sizeof(st_tr.artist), ui->config.stations[idx].url);
                bool sel = (idx == ui->selected_row);
                draw_track_row(idx, &st_tr, sel, false,
                               "ICY", BGM4_COL_ACCENT_HEX, row_w);
                if (sel) {
                    ImGui::SetScrollHereY(0.5f);
                }
            }
        }
    }
    ImGui::EndChild();
    draw_card_end();
}

static void render_bookmarks(bgm4_ui_state_t *ui, float width, float height) {
    draw_card_begin("##view_bookmarks", ImVec2(width, height), BGM4_COL_SURFACE_HEX);
    ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_PRIMARY_HEX), "BOOKMARKS");
    ImGui::SameLine(0.0f, 12.0f);
    char cnt_buf[32];
    snprintf(cnt_buf, sizeof(cnt_buf), "%u / %u", ui->config.bookmark_count, BGM4_MAX_BOOKMARKS);
    draw_pill(cnt_buf, BGM4_COL_SURFACE_ELEV_HEX, BGM4_COL_ACCENT_HEX, BGM4_COL_BORDER_HEX);
    ImGui::SameLine(width - 330.0f);
    ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX),
                       "[R3] Save/Remove  [X] Jump  [Sq] Delete");
    ImGui::Separator();
    ImGui::Spacing();

    ImGui::BeginChild("##bm_scroll", ImVec2(width - 32.0f, height - 74.0f),
                      ImGuiChildFlags_None);
    if (ui->config.bookmark_count == 0U) {
        ImGui::Spacing();
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX),
                           "No bookmarks yet. Press [R3] during playback to save position.");
    } else {
        float row_w = width - 48.0f;
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(ui->config.bookmark_count));
        if (ui->selected_row >= 0 && ui->selected_row < static_cast<int>(ui->config.bookmark_count)) {
            clipper.IncludeItemByIndex(ui->selected_row);
        }
        while (clipper.Step()) {
            for (int idx = clipper.DisplayStart; idx < clipper.DisplayEnd; ++idx) {
                bgm4_track_t tr;
                memset(&tr, 0, sizeof(tr));
                copy_str(tr.id, sizeof(tr.id), ui->config.bookmarks[idx].track_id);
                copy_str(tr.title, sizeof(tr.title),
                         ui->config.bookmarks[idx].title[0]
                             ? ui->config.bookmarks[idx].title
                             : ui->config.bookmarks[idx].track_id);
                copy_str(tr.artist, sizeof(tr.artist), ui->config.bookmarks[idx].track_id);
                tr.duration_ms = ui->config.bookmarks[idx].position_ms;
                bool sel = (idx == ui->selected_row);
                draw_track_row(idx, &tr, sel, false,
                               "BOOKMARK", BGM4_COL_ACCENT_HEX, row_w);
                if (sel) {
                    ImGui::SetScrollHereY(0.5f);
                }
            }
        }
    }
    ImGui::EndChild();
    draw_card_end();
}

static void render_offline(bgm4_ui_state_t *ui, float width, float height) {
    float top_h = 148.0f;
    draw_card_begin("##dl_status", ImVec2(width, top_h), BGM4_COL_SURFACE_HEX);
    ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_PRIMARY_HEX), "OFFLINE CACHE");
    ImGui::SameLine(0.0f, 12.0f);
    uint32_t dcol = BGM4_COL_TEXT_MUTED_HEX;
    if (ui->dl.status == BGM4_DL_DOWNLOADING) {
        dcol = BGM4_COL_ACCENT_HEX;
    } else if (ui->dl.status == BGM4_DL_DONE) {
        dcol = BGM4_COL_STATUS_OK_HEX;
    } else if (ui->dl.status == BGM4_DL_ERROR) {
        dcol = BGM4_COL_STATUS_ERR_HEX;
    }
    draw_pill(dl_status_label(ui->dl.status), BGM4_COL_SURFACE_ELEV_HEX, dcol, BGM4_COL_BORDER_HEX);
    ImGui::SameLine(width - 260.0f);
    ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX),
                       "[Tri] Enqueue  [Sq] Cancel");

    ImGui::Spacing();
    const char *act_id = ui->dl.active_track_id[0] ? ui->dl.active_track_id : "(idle)";
    char done_buf[32];
    char tot_buf[32];
    format_bytes(ui->dl.bytes_done, done_buf, sizeof(done_buf));
    format_bytes(ui->dl.bytes_total, tot_buf, sizeof(tot_buf));
    ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX),
                       "Active .part: %s    |    %s / %s", act_id, done_buf, tot_buf);

    float frac = (ui->dl.bytes_total > 0U)
        ? static_cast<float>(ui->dl.bytes_done) / static_cast<float>(ui->dl.bytes_total)
        : 0.0f;
    draw_bar(width - 32.0f, 12.0f, frac, BGM4_COL_ACCENT_HEX);

    ImGui::Spacing();
    ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_PRIMARY_HEX),
                       "Queued: %u    Completed: %u    Failed: %u",
                       ui->dl.queued_count, ui->dl.completed_count, ui->dl.failed_count);
    if (ui->dl.last_error[0] != '\0') {
        ImGui::SameLine(0.0f, 20.0f);
        ImGui::TextColored(col_from_hex(BGM4_COL_STATUS_ERR_HEX), "ERR: %s", ui->dl.last_error);
    }
    draw_card_end();

    ImGui::Spacing();
    float list_h = height - top_h - 8.0f;
    draw_card_begin("##dl_items", ImVec2(width, list_h), BGM4_COL_SURFACE_HEX);
    const bgm4_track_t *src = (ui->library_count > 0U) ? ui->library : ui->queue;
    uint32_t count = (ui->library_count > 0U) ? ui->library_count : ui->queue_count;
    ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX),
                       "%s (%u) - press [Tri] to cache offline",
                       (ui->library_count > 0U) ? "LIBRARY TRACKS" : "QUEUE TRACKS", count);
    ImGui::Separator();
    ImGui::Spacing();

    ImGui::BeginChild("##dl_scroll", ImVec2(width - 32.0f, list_h - 68.0f),
                      ImGuiChildFlags_None);
    if (count == 0U) {
        ImGui::Spacing();
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX),
                           "No tracks available to enqueue.");
    } else {
        float row_w = width - 48.0f;
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(count));
        if (ui->selected_row >= 0 && ui->selected_row < static_cast<int>(count)) {
            clipper.IncludeItemByIndex(ui->selected_row);
        }
        while (clipper.Step()) {
            for (int idx = clipper.DisplayStart; idx < clipper.DisplayEnd; ++idx) {
                bool sel = (idx == ui->selected_row);
                const char *badge = src[idx].cached ? "CACHED" : "PENDING";
                uint32_t bcol = src[idx].cached ? BGM4_COL_STATUS_OK_HEX : BGM4_COL_TEXT_MUTED_HEX;
                draw_track_row(idx, &src[idx], sel, false,
                               badge, bcol, row_w);
                if (sel) {
                    ImGui::SetScrollHereY(0.5f);
                }
            }
        }
    }
    ImGui::EndChild();
    draw_card_end();
}

static void render_kv(const char *label, const char *value, uint32_t val_hex) {
    ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX), "%-18s", label);
    ImGui::SameLine(0.0f, 8.0f);
    ImGui::TextColored(col_from_hex(val_hex), "%s", value);
}

static void render_settings(bgm4_ui_state_t *ui, float width, float height) {
    float gap = 16.0f;
    float col_w = (width - gap) * 0.5f;

    draw_card_begin("##set_sys", ImVec2(col_w, height), BGM4_COL_SURFACE_HEX);
    {
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_PRIMARY_HEX), "SYSTEM & COMPANION");
        ImGui::Separator();
        ImGui::Spacing();

        render_kv("Companion", ui->connected ? "CONNECTED" : "DISCONNECTED",
                  ui->connected ? BGM4_COL_STATUS_OK_HEX : BGM4_COL_STATUS_ERR_HEX);
        ImGui::Spacing();

        char fw_buf[48];
        snprintf(fw_buf, sizeof(fw_buf), "%s (0x%08X)",
                 ui->state.fw_patched ? "PATCHED" : "UNPATCHED", ui->state.fw_version);
        render_kv("FW Patch", fw_buf,
                  ui->state.fw_patched ? BGM4_COL_STATUS_OK_HEX : BGM4_COL_ACCENT_HEX);
        ImGui::Spacing();

        render_kv("MusicCore", ui->state.music_core_ready ? "READY" : "NOT READY",
                  ui->state.music_core_ready ? BGM4_COL_STATUS_OK_HEX : BGM4_COL_TEXT_MUTED_HEX);
        ImGui::Spacing();

        char used_buf[32];
        char peak_buf[32];
        char ram_buf[80];
        format_bytes(ui->state.ram_used_bytes, used_buf, sizeof(used_buf));
        format_bytes(ui->state.ram_peak_bytes, peak_buf, sizeof(peak_buf));
        snprintf(ram_buf, sizeof(ram_buf), "%s  (peak %s)", used_buf, peak_buf);
        render_kv("RAM Usage", ram_buf, BGM4_COL_TEXT_PRIMARY_HEX);
        ImGui::Spacing();

        char rev_buf[64];
        snprintf(rev_buf, sizeof(rev_buf), "state=%llu  queue=%llu",
                 static_cast<unsigned long long>(ui->state.state_rev),
                 static_cast<unsigned long long>(ui->state.queue_rev));
        render_kv("Revisions", rev_buf, BGM4_COL_TEXT_MUTED_HEX);

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_MUTED_HEX),
                           "Press [X] here to request local library refresh.");
    }
    draw_card_end();

    ImGui::SameLine(0.0f, gap);

    draw_card_begin("##set_cfg", ImVec2(col_w, height), BGM4_COL_SURFACE_HEX);
    {
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_PRIMARY_HEX), "OPENSUBSONIC");
        ImGui::Separator();
        ImGui::Spacing();

        render_kv("Server URL",
                  ui->config.subsonic_url[0] ? ui->config.subsonic_url : "(not configured)",
                  BGM4_COL_TEXT_PRIMARY_HEX);
        ImGui::Spacing();
        render_kv("Username",
                  ui->config.subsonic_user[0] ? ui->config.subsonic_user : "(none)",
                  BGM4_COL_TEXT_PRIMARY_HEX);
        ImGui::Spacing();
        render_kv("Password", ui->config.has_password ? "SET (hidden)" : "NOT SET",
                  ui->config.has_password ? BGM4_COL_STATUS_OK_HEX : BGM4_COL_TEXT_MUTED_HEX);

        ImGui::Spacing();
        ImGui::Spacing();
        ImGui::TextColored(col_from_hex(BGM4_COL_TEXT_PRIMARY_HEX), "DUALSHOCK 4 MAP");
        ImGui::Separator();
        ImGui::Spacing();
        render_kv("[X]", "Play / Select", BGM4_COL_TEXT_MUTED_HEX);
        render_kv("[O]", "Back / Close A-Z", BGM4_COL_TEXT_MUTED_HEX);
        render_kv("[Sq]", "Queue / Remove / Shuffle", BGM4_COL_TEXT_MUTED_HEX);
        render_kv("[Tri]", "Cache / Clear / Repeat", BGM4_COL_TEXT_MUTED_HEX);
        render_kv("[L1 / R1]", "Switch Views", BGM4_COL_TEXT_MUTED_HEX);
        render_kv("[L2 / R2]", "A-Z Jump Rail", BGM4_COL_TEXT_MUTED_HEX);
        render_kv("[L3]", "Pin USB0 Local", BGM4_COL_TEXT_MUTED_HEX);
        render_kv("[R3]", "Toggle Bookmark", BGM4_COL_TEXT_MUTED_HEX);
        render_kv("[OPTIONS]", "Play / Pause", BGM4_COL_TEXT_MUTED_HEX);
    }
    draw_card_end();
}

static void render_minideck(const bgm4_ui_state_t *ui, float width, float height) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImVec2 q(p.x + width, p.y + height);
    dl->AddRectFilled(p, q, col_u32(BGM4_COL_SURFACE_HEX), 6.0f);
    dl->AddRect(p, q, col_u32(BGM4_COL_BORDER_HEX), 6.0f);

    uint32_t dot_col = BGM4_COL_TEXT_MUTED_HEX;
    if (ui->state.status == BGM4_STATUS_PLAYING) {
        dot_col = BGM4_COL_STATUS_OK_HEX;
    } else if (ui->state.status == BGM4_STATUS_BUFFERING || ui->state.status == BGM4_STATUS_PAUSED) {
        dot_col = BGM4_COL_ACCENT_HEX;
    } else if (ui->state.status == BGM4_STATUS_ERROR) {
        dot_col = BGM4_COL_STATUS_ERR_HEX;
    }
    dl->AddCircleFilled(ImVec2(p.x + 22.0f, p.y + height * 0.5f), 5.0f, col_u32(dot_col));

    const bgm4_track_t *tr = ui->state.has_now_playing ? &ui->state.now_playing : nullptr;
    const char *title = (tr && tr->title[0]) ? tr->title : "Idle";
    const char *sub = (ui->state.icy_title[0])
        ? ui->state.icy_title
        : ((tr && tr->artist[0]) ? tr->artist : status_label(ui->state.status));
    dl->AddText(ImVec2(p.x + 38.0f, p.y + 14.0f), col_u32(BGM4_COL_TEXT_PRIMARY_HEX), title);
    dl->AddText(ImVec2(p.x + 38.0f, p.y + 34.0f), col_u32(BGM4_COL_TEXT_MUTED_HEX), sub);

    float bar_x = p.x + width * 0.38f;
    float bar_w = width * 0.32f;
    uint32_t dur = ui->state.duration_ms ? ui->state.duration_ms : (tr ? tr->duration_ms : 0U);
    float frac = (dur > 0U)
        ? static_cast<float>(ui->state.position_ms) / static_cast<float>(dur)
        : 0.0f;
    ImGui::SetCursorScreenPos(ImVec2(bar_x, p.y + 20.0f));
    draw_bar(bar_w, 8.0f, frac, BGM4_COL_ACCENT_HEX);

    char pos_buf[32];
    char dur_buf[32];
    char time_buf[72];
    format_ms(ui->state.position_ms, pos_buf, sizeof(pos_buf));
    if (dur > 0U) {
        format_ms(dur, dur_buf, sizeof(dur_buf));
    } else if (tr && tr->source == BGM4_SOURCE_ICY) {
        copy_str(dur_buf, sizeof(dur_buf), "LIVE");
    } else {
        copy_str(dur_buf, sizeof(dur_buf), "--:--");
    }
    snprintf(time_buf, sizeof(time_buf), "%s / %s", pos_buf, dur_buf);
    dl->AddText(ImVec2(bar_x, p.y + 36.0f), col_u32(BGM4_COL_TEXT_MUTED_HEX), time_buf);

    char vol_buf[32];
    snprintf(vol_buf, sizeof(vol_buf), "VOL %d%%", ui->state.volume);
    dl->AddText(ImVec2(p.x + width - 196.0f, p.y + 24.0f),
                col_u32(BGM4_COL_TEXT_PRIMARY_HEX), vol_buf);

    ImGui::SetCursorScreenPos(ImVec2(p.x + width - 106.0f, p.y + 20.0f));
    draw_pill(source_label(tr ? tr->source : BGM4_SOURCE_LOCAL),
              BGM4_COL_SURFACE_ELEV_HEX, BGM4_COL_ACCENT_HEX, BGM4_COL_BORDER_HEX);

    ImGui::SetCursorScreenPos(ImVec2(p.x, q.y));
    ImGui::Dummy(ImVec2(width, 0.0f));
}

static void render_footer(float width, float height) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImVec2 ts = ImGui::CalcTextSize(kLegendText);
    dl->AddText(ImVec2(p.x + (width - ts.x) * 0.5f, p.y + (height - ts.y) * 0.5f),
                col_u32(BGM4_COL_TEXT_MUTED_HEX), kLegendText);
    ImGui::Dummy(ImVec2(width, height));
}

} // namespace

extern "C" void bgm4_ui_init(bgm4_ui_state_t *ui) {
    if (!ui) {
        return;
    }
    memset(ui, 0, sizeof(*ui));
    ui->active_view = BGM4_VIEW_NOW_PLAYING;
    ui->selected_row = 0;
    ui->az_index = 0;
    ui->az_rail_open = 0;
    ui->dirty = 1;
    ui->state.schema_version = BGM4_SCHEMA_VERSION;
    ui->state.current_index = -1;
    ui->state.volume = 80;
}

extern "C" void bgm4_ui_apply_theme(void) {
    ImGuiStyle &style = ImGui::GetStyle();
    style.WindowRounding = 0.0f;
    style.ChildRounding = 6.0f;
    style.FrameRounding = 4.0f;
    style.PopupRounding = 4.0f;
    style.GrabRounding = 4.0f;
    style.ScrollbarRounding = 4.0f;
    style.WindowBorderSize = 0.0f;
    style.ChildBorderSize = 1.0f;
    style.FrameBorderSize = 1.0f;
    style.WindowPadding = ImVec2(0.0f, 0.0f);
    style.FramePadding = ImVec2(10.0f, 6.0f);
    style.ItemSpacing = ImVec2(10.0f, 8.0f);
    style.ScrollbarSize = 8.0f;

    ImVec4 *c = style.Colors;
    c[ImGuiCol_Text] = col_from_hex(BGM4_COL_TEXT_PRIMARY_HEX);
    c[ImGuiCol_TextDisabled] = col_from_hex(BGM4_COL_TEXT_MUTED_HEX);
    c[ImGuiCol_WindowBg] = col_from_hex(BGM4_COL_BG_HEX);
    c[ImGuiCol_ChildBg] = col_from_hex(BGM4_COL_SURFACE_HEX);
    c[ImGuiCol_PopupBg] = col_from_hex(BGM4_COL_SURFACE_ELEV_HEX);
    c[ImGuiCol_Border] = col_from_hex(BGM4_COL_BORDER_HEX);
    c[ImGuiCol_BorderShadow] = col_from_hex(BGM4_COL_BG_HEX, 0.0f);
    c[ImGuiCol_FrameBg] = col_from_hex(BGM4_COL_SURFACE_ELEV_HEX);
    c[ImGuiCol_FrameBgHovered] = col_from_hex(BGM4_COL_BORDER_HEX);
    c[ImGuiCol_FrameBgActive] = col_from_hex(BGM4_COL_ACCENT_SOFT_HEX);
    c[ImGuiCol_TitleBg] = col_from_hex(BGM4_COL_SURFACE_HEX);
    c[ImGuiCol_TitleBgActive] = col_from_hex(BGM4_COL_SURFACE_HEX);
    c[ImGuiCol_TitleBgCollapsed] = col_from_hex(BGM4_COL_SURFACE_HEX);
    c[ImGuiCol_MenuBarBg] = col_from_hex(BGM4_COL_SURFACE_HEX);
    c[ImGuiCol_ScrollbarBg] = col_from_hex(BGM4_COL_BG_HEX);
    c[ImGuiCol_ScrollbarGrab] = col_from_hex(BGM4_COL_BORDER_HEX);
    c[ImGuiCol_ScrollbarGrabHovered] = col_from_hex(BGM4_COL_TEXT_MUTED_HEX);
    c[ImGuiCol_ScrollbarGrabActive] = col_from_hex(BGM4_COL_ACCENT_HEX);
    c[ImGuiCol_CheckMark] = col_from_hex(BGM4_COL_ACCENT_HEX);
    c[ImGuiCol_SliderGrab] = col_from_hex(BGM4_COL_ACCENT_HEX);
    c[ImGuiCol_SliderGrabActive] = col_from_hex(BGM4_COL_ACCENT_HEX);
    c[ImGuiCol_Button] = col_from_hex(BGM4_COL_SURFACE_ELEV_HEX);
    c[ImGuiCol_ButtonHovered] = col_from_hex(BGM4_COL_ACCENT_SOFT_HEX);
    c[ImGuiCol_ButtonActive] = col_from_hex(BGM4_COL_ACCENT_HEX);
    c[ImGuiCol_Header] = col_from_hex(BGM4_COL_ACCENT_SOFT_HEX);
    c[ImGuiCol_HeaderHovered] = col_from_hex(BGM4_COL_BORDER_HEX);
    c[ImGuiCol_HeaderActive] = col_from_hex(BGM4_COL_ACCENT_HEX);
    c[ImGuiCol_Separator] = col_from_hex(BGM4_COL_BORDER_HEX);
    c[ImGuiCol_SeparatorHovered] = col_from_hex(BGM4_COL_ACCENT_HEX);
    c[ImGuiCol_SeparatorActive] = col_from_hex(BGM4_COL_ACCENT_HEX);
    c[ImGuiCol_PlotHistogram] = col_from_hex(BGM4_COL_ACCENT_HEX);
    c[ImGuiCol_PlotHistogramHovered] = col_from_hex(BGM4_COL_ACCENT_HEX);
    c[ImGuiCol_TableHeaderBg] = col_from_hex(BGM4_COL_SURFACE_ELEV_HEX);
    c[ImGuiCol_TableBorderStrong] = col_from_hex(BGM4_COL_BORDER_HEX);
    c[ImGuiCol_TableBorderLight] = col_from_hex(BGM4_COL_BORDER_HEX);
    c[ImGuiCol_TableRowBg] = col_from_hex(BGM4_COL_BG_HEX, 0.0f);
    c[ImGuiCol_TableRowBgAlt] = col_from_hex(BGM4_COL_SURFACE_ELEV_HEX, 0.35f);
    c[ImGuiCol_TextSelectedBg] = col_from_hex(BGM4_COL_ACCENT_SOFT_HEX);
    c[ImGuiCol_NavHighlight] = col_from_hex(BGM4_COL_ACCENT_HEX);
}

extern "C" void bgm4_ui_sync_from_clients(bgm4_ui_state_t *ui, bgm4_ipc_client_t *cli,
                                          bgm4_offline_dl_t *dl) {
    if (!ui) {
        return;
    }
    if (cli) {
        int conn = ipc_client_is_connected(cli);
        if (conn != ui->connected) {
            ui->connected = conn;
            ui->dirty = 1;
        }
        bgm4_playback_state_t st;
        if (ipc_client_get_state(cli, &st) == 0) {
            if (strcmp(st.server_boot_id, ui->state.server_boot_id) != 0 ||
                st.state_rev < ui->state.state_rev) {
                ui->has_synced_queue = 0;
                ui->has_synced_library = 0;
                ui->has_synced_config = 0;
                ui->dirty = 1;
            }
            if (st.state_rev != ui->state.state_rev ||
                st.position_ms != ui->state.position_ms ||
                st.status != ui->state.status ||
                st.volume != ui->state.volume ||
                strcmp(st.icy_title, ui->state.icy_title) != 0) {
                ui->dirty = 1;
            }
            ui->state = st;
        }
        uint64_t cli_qrev = ipc_client_get_queue_rev(cli);
        if (!ui->has_synced_queue || cli_qrev != ui->synced_queue_rev) {
            uint32_t qcnt = 0;
            uint64_t qrev = 0;
            if (ipc_client_get_queue(cli, ui->queue, BGM4_QUEUE_MAX_TRACKS, &qcnt, &qrev) == 0) {
                if (!ui->has_synced_queue || qcnt != ui->queue_count ||
                    qrev != ui->synced_server_queue_rev) {
                    ui->dirty = 1;
                }
                ui->queue_count = qcnt;
                ui->synced_queue_rev = cli_qrev;
                ui->synced_server_queue_rev = qrev;
                ui->has_synced_queue = 1;
            }
        }
        uint64_t cli_lrev = ipc_client_get_library_rev(cli);
        if (!ui->has_synced_library || cli_lrev != ui->synced_library_rev) {
            uint32_t lcnt = 0;
            if (ipc_client_get_local_library(cli, ui->library, BGM4_QUEUE_MAX_TRACKS, &lcnt) == 0) {
                if (!ui->has_synced_library || lcnt != ui->library_count) {
                    ui->dirty = 1;
                }
                ui->library_count = lcnt;
                ui->synced_library_rev = cli_lrev;
                ui->has_synced_library = 1;
            }
        }
        if (ui->config_dirty) {
            sync_pending_config(ui, cli);
        } else {
            uint64_t cli_crev = ipc_client_get_config_rev(cli);
            if (!ui->has_synced_config || cli_crev != ui->synced_config_rev) {
                if (ipc_client_get_config(cli, &ui->config) == 0) {
                    ui->synced_config_rev = cli_crev;
                    ui->has_synced_config = 1;
                    ui->dirty = 1;
                }
            }
        }
    } else {
        ui->connected = 0;
    }

    if (dl) {
        bgm4_dl_snapshot_t snap;
        offline_dl_get_snapshot(dl, &snap);
        if (snap.status != ui->dl.status ||
            snap.bytes_done != ui->dl.bytes_done ||
            snap.bytes_total != ui->dl.bytes_total ||
            snap.queued_count != ui->dl.queued_count ||
            snap.completed_count != ui->dl.completed_count ||
            snap.failed_count != ui->dl.failed_count) {
            ui->dirty = 1;
        }
        ui->dl = snap;
    }
    clamp_selected_row(ui);
}

extern "C" int bgm4_ui_az_jump(bgm4_ui_state_t *ui, int direction) {
    if (!ui) {
        return -1;
    }
    const bgm4_track_t *tracks = (ui->active_view == BGM4_VIEW_QUEUE) ? ui->queue : ui->library;
    uint32_t count = (ui->active_view == BGM4_VIEW_QUEUE) ? ui->queue_count : ui->library_count;

    int step = (direction > 0) ? 1 : ((direction < 0) ? -1 : 0);
    int cur = ui->az_index;
    if (cur < 0 || cur > 26) {
        cur = 0;
    }
    ui->az_rail_open = 1;
    ui->dirty = 1;

    if (count == 0U) {
        ui->az_index = (cur + step + 27) % 27;
        return -1;
    }

    for (int offset = 0; offset < 27; ++offset) {
        int b = (step == 0)
            ? (cur + offset) % 27
            : (cur + step * (offset + 1) + 27 * 2) % 27;
        for (uint32_t i = 0; i < count; ++i) {
            if (track_bucket(&tracks[i]) == b) {
                ui->az_index = b;
                ui->selected_row = static_cast<int>(i);
                char lbl[2];
                char toast[32];
                az_label(b, lbl);
                snprintf(toast, sizeof(toast), "Jump: %s", lbl);
                set_toast(ui, toast);
                return static_cast<int>(i);
            }
        }
    }

    ui->az_index = (cur + step + 27) % 27;
    return -1;
}

extern "C" int bgm4_ui_toggle_bookmark(bgm4_ui_state_t *ui) {
    if (!ui) {
        return -1;
    }
    const bgm4_track_t *tr = bookmark_target_track(ui);
    if (!tr) {
        if (ui->active_view == BGM4_VIEW_BOOKMARKS &&
            ui->selected_row >= 0 &&
            static_cast<uint32_t>(ui->selected_row) < ui->config.bookmark_count) {
            uint32_t idx = static_cast<uint32_t>(ui->selected_row);
            for (uint32_t i = idx; i + 1U < ui->config.bookmark_count; ++i) {
                ui->config.bookmarks[i] = ui->config.bookmarks[i + 1U];
            }
            ui->config.bookmark_count--;
            clamp_selected_row(ui);
            ui->dirty = 1;
            mark_config_dirty(ui);
            set_toast(ui, "Bookmark removed");
            return 0;
        }
        return -1;
    }

    for (uint32_t i = 0; i < ui->config.bookmark_count; ++i) {
        if (strcmp(ui->config.bookmarks[i].track_id, tr->id) == 0) {
            for (uint32_t j = i; j + 1U < ui->config.bookmark_count; ++j) {
                ui->config.bookmarks[j] = ui->config.bookmarks[j + 1U];
            }
            ui->config.bookmark_count--;
            clamp_selected_row(ui);
            ui->dirty = 1;
            mark_config_dirty(ui);
            set_toast(ui, "Bookmark removed");
            return 0;
        }
    }

    if (ui->config.bookmark_count >= BGM4_MAX_BOOKMARKS) {
        set_toast(ui, "Bookmark limit reached");
        return -1;
    }
    bgm4_bookmark_t *bm = &ui->config.bookmarks[ui->config.bookmark_count++];
    copy_str(bm->track_id, sizeof(bm->track_id), tr->id);
    copy_str(bm->title, sizeof(bm->title), tr->title[0] ? tr->title : tr->id);
    bm->position_ms = ui->state.position_ms;
    ui->dirty = 1;
    mark_config_dirty(ui);
    set_toast(ui, "Bookmark saved");
    return 1;
}

extern "C" int bgm4_ui_toggle_pin(bgm4_ui_state_t *ui, const char *playlist_id, const char *name) {
    if (!ui || !playlist_id || playlist_id[0] == '\0') {
        return -1;
    }
    for (uint32_t i = 0; i < ui->config.pinned_count; ++i) {
        if (strcmp(ui->config.pinned[i].id, playlist_id) == 0) {
            for (uint32_t j = i; j + 1U < ui->config.pinned_count; ++j) {
                ui->config.pinned[j] = ui->config.pinned[j + 1U];
            }
            ui->config.pinned_count--;
            ui->dirty = 1;
            mark_config_dirty(ui);
            set_toast(ui, "Playlist unpinned");
            return 0;
        }
    }

    if (ui->config.pinned_count >= BGM4_MAX_PINNED_PLAYLISTS) {
        set_toast(ui, "Pin limit reached");
        return -1;
    }
    bgm4_pinned_playlist_t *pin = &ui->config.pinned[ui->config.pinned_count++];
    copy_str(pin->id, sizeof(pin->id), playlist_id);
    copy_str(pin->name, sizeof(pin->name), (name && name[0]) ? name : playlist_id);
    ui->dirty = 1;
    mark_config_dirty(ui);
    set_toast(ui, "Playlist pinned");
    return 1;
}

extern "C" int bgm4_ui_flush_config_sync(bgm4_ui_state_t *ui, bgm4_ipc_client_t *cli) {
    if (!ui || !cli) {
        return -1;
    }
    if (!ui->config_dirty) {
        return 0;
    }
    char *json = build_config_sync_json(&ui->config);
    if (!json) {
        return -1;
    }
    int rc = ipc_client_post_sync(cli, BGM4_ROUTE_CONFIG, json, nullptr);
    cJSON_free(json);
    if (rc == 0) {
        ui->config_dirty = 0;
        ui->config_posted_gen = ui->config_dirty_gen;
        ui->config_wait_ticks = 0U;
    }
    return rc;
}

extern "C" int bgm4_ui_handle_input(bgm4_ui_state_t *ui, const bgm4_input_t *in,
                                    bgm4_ipc_client_t *cli, bgm4_offline_dl_t *dl) {
    if (!ui || !in) {
        return 0;
    }
    int changed = 0;

    if (in->l1) {
        int next = (static_cast<int>(ui->active_view) + BGM4_VIEW_COUNT - 1) % BGM4_VIEW_COUNT;
        ui->active_view = static_cast<bgm4_ui_view_t>(next);
        ui->selected_row = 0;
        ui->az_rail_open = 0;
        changed = 1;
    }
    if (in->r1) {
        int next = (static_cast<int>(ui->active_view) + 1) % BGM4_VIEW_COUNT;
        ui->active_view = static_cast<bgm4_ui_view_t>(next);
        ui->selected_row = 0;
        ui->az_rail_open = 0;
        changed = 1;
    }
    if (in->l2) {
        bgm4_ui_az_jump(ui, -1);
        changed = 1;
    }
    if (in->r2) {
        bgm4_ui_az_jump(ui, 1);
        changed = 1;
    }
    if (in->l3 && ui->active_view == BGM4_VIEW_LIBRARY) {
        bgm4_ui_toggle_pin(ui, "usb0-local", "USB0 Local");
        changed = 1;
    }
    if (in->r3) {
        bgm4_ui_toggle_bookmark(ui);
        changed = 1;
    }
    if (in->options) {
        int rc = cli ? ipc_client_post_action(cli, BGM4_ROUTE_TOGGLE, "{}") : 0;
        if (rc == 0) {
            if (ui->state.status == BGM4_STATUS_PLAYING) {
                ui->state.status = BGM4_STATUS_PAUSED;
            } else if (ui->state.status == BGM4_STATUS_PAUSED ||
                       ui->state.status == BGM4_STATUS_STOPPED) {
                ui->state.status = BGM4_STATUS_PLAYING;
            }
            set_toast(ui, "Play / Pause");
        } else {
            set_toast(ui, "Action failed");
        }
        changed = 1;
    }
    if (in->up) {
        if (ui->selected_row > 0) {
            ui->selected_row--;
            changed = 1;
        }
    }
    if (in->down) {
        int cnt = active_list_count(ui);
        if (cnt > 0 && ui->selected_row + 1 < cnt) {
            ui->selected_row++;
            changed = 1;
        }
    }
    if (in->left) {
        if (ui->active_view == BGM4_VIEW_NOW_PLAYING) {
            uint32_t next_pos = (ui->state.position_ms >= 10000U)
                ? (ui->state.position_ms - 10000U)
                : 0U;
            if (post_seek(cli, next_pos,
                          ui->state.has_now_playing ? ui->state.now_playing.id : nullptr) == 0) {
                ui->state.position_ms = next_pos;
                set_toast(ui, "Seek -10s");
            } else {
                set_toast(ui, "Action failed");
            }
        } else {
            int next_vol = (ui->state.volume >= 5) ? (ui->state.volume - 5) : 0;
            if (post_volume(cli, next_vol) == 0) {
                ui->state.volume = next_vol;
                set_toast(ui, "Volume -5%");
            } else {
                set_toast(ui, "Action failed");
            }
        }
        changed = 1;
    }
    if (in->right) {
        if (ui->active_view == BGM4_VIEW_NOW_PLAYING) {
            uint32_t next_pos = ui->state.position_ms + 10000U;
            if (ui->state.duration_ms > 0U && next_pos > ui->state.duration_ms) {
                next_pos = ui->state.duration_ms;
            }
            if (post_seek(cli, next_pos,
                          ui->state.has_now_playing ? ui->state.now_playing.id : nullptr) == 0) {
                ui->state.position_ms = next_pos;
                set_toast(ui, "Seek +10s");
            } else {
                set_toast(ui, "Action failed");
            }
        } else {
            int next_vol = (ui->state.volume <= 95) ? (ui->state.volume + 5) : 100;
            if (post_volume(cli, next_vol) == 0) {
                ui->state.volume = next_vol;
                set_toast(ui, "Volume +5%");
            } else {
                set_toast(ui, "Action failed");
            }
        }
        changed = 1;
    }
    if (in->circle) {
        if (ui->az_rail_open) {
            ui->az_rail_open = 0;
            changed = 1;
        } else if (ui->active_view != BGM4_VIEW_NOW_PLAYING) {
            ui->active_view = BGM4_VIEW_NOW_PLAYING;
            ui->selected_row = 0;
            changed = 1;
        }
    }
    if (in->cross) {
        char payload[128];
        switch (ui->active_view) {
            case BGM4_VIEW_NOW_PLAYING: {
                int rc = cli ? ipc_client_post_action(cli, BGM4_ROUTE_TOGGLE, "{}") : 0;
                if (rc == 0) {
                    if (ui->state.status == BGM4_STATUS_PLAYING) {
                        ui->state.status = BGM4_STATUS_PAUSED;
                    } else {
                        ui->state.status = BGM4_STATUS_PLAYING;
                    }
                    set_toast(ui, "Play / Pause");
                } else {
                    set_toast(ui, "Action failed");
                }
                break;
            }
            case BGM4_VIEW_QUEUE:
                if (ui->selected_row >= 0 &&
                    static_cast<uint32_t>(ui->selected_row) < ui->queue_count) {
                    int rc = 0;
                    if (cli) {
                        snprintf(payload, sizeof(payload), "{\"%s\":%d}",
                                 BGM4_JSON_INDEX, ui->selected_row);
                        rc = ipc_client_post_action(cli, BGM4_ROUTE_PLAY, payload);
                    }
                    if (rc == 0) {
                        ui->state.current_index = ui->selected_row;
                        ui->state.now_playing = ui->queue[ui->selected_row];
                        ui->state.has_now_playing = 1;
                        ui->state.status = BGM4_STATUS_PLAYING;
                        set_toast(ui, "Playing queue item");
                    } else {
                        set_toast(ui, "Action failed");
                    }
                }
                break;
            case BGM4_VIEW_LIBRARY:
                if (ui->selected_row >= 0 &&
                    static_cast<uint32_t>(ui->selected_row) < ui->library_count) {
                    const bgm4_track_t *tr = &ui->library[ui->selected_row];
                    int rc = 0;
                    if (cli) {
                        char *json = build_single_track_payload(tr, 1);
                        if (!json) {
                            rc = -1;
                        } else {
                            rc = ipc_client_post_action(cli, BGM4_ROUTE_QUEUE_REPLACE, json);
                            cJSON_free(json);
                        }
                    }
                    if (rc == 0) {
                        ui->state.now_playing = *tr;
                        ui->state.has_now_playing = 1;
                        ui->state.status = BGM4_STATUS_PLAYING;
                        set_toast(ui, "Playing track");
                    } else {
                        set_toast(ui, "Action failed");
                    }
                }
                break;
            case BGM4_VIEW_DISCOVER:
                if (ui->selected_row >= 0 &&
                    static_cast<uint32_t>(ui->selected_row) < ui->config.station_count) {
                    bgm4_track_t tr;
                    make_station_track(&ui->config.stations[ui->selected_row],
                                       static_cast<uint32_t>(ui->selected_row), &tr);
                    int rc = 0;
                    if (cli) {
                        char *json = build_single_track_payload(&tr, 1);
                        if (!json) {
                            rc = -1;
                        } else {
                            rc = ipc_client_post_action(cli, BGM4_ROUTE_QUEUE_REPLACE, json);
                            cJSON_free(json);
                        }
                    }
                    if (rc == 0) {
                        ui->state.now_playing = tr;
                        ui->state.has_now_playing = 1;
                        ui->state.status = BGM4_STATUS_BUFFERING;
                        set_toast(ui, "Tuning station");
                    } else {
                        set_toast(ui, "Action failed");
                    }
                } else if (cli) {
                    if (ipc_client_post_action(cli, BGM4_ROUTE_SUBSONIC_BROWSE,
                                               "{\"mode\":\"random\"}") == 0) {
                        set_toast(ui, "Subsonic browse requested");
                    } else {
                        set_toast(ui, "Action failed");
                    }
                }
                break;
            case BGM4_VIEW_BOOKMARKS:
                if (ui->selected_row >= 0 &&
                    static_cast<uint32_t>(ui->selected_row) < ui->config.bookmark_count) {
                    const bgm4_bookmark_t *bm = &ui->config.bookmarks[ui->selected_row];
                    bool found = false;
                    uint32_t found_idx = 0U;
                    for (uint32_t i = 0; i < ui->queue_count; ++i) {
                        if (strcmp(ui->queue[i].id, bm->track_id) == 0) {
                            found = true;
                            found_idx = i;
                            break;
                        }
                    }
                    if (found) {
                        int rc = 0;
                        if (cli) {
                            snprintf(payload, sizeof(payload), "{\"%s\":%u}",
                                     BGM4_JSON_INDEX, found_idx);
                            rc = ipc_client_post_action(cli, BGM4_ROUTE_PLAY, payload);
                        }
                        if (rc != 0) {
                            set_toast(ui, "Action failed");
                        } else {
                            ui->state.current_index = static_cast<int>(found_idx);
                            if (post_seek(cli, bm->position_ms, bm->track_id) == 0) {
                                ui->state.position_ms = bm->position_ms;
                                set_toast(ui, "Jumped to bookmark");
                            } else {
                                set_toast(ui, "Action failed");
                            }
                        }
                    } else {
                        set_toast(ui, "Bookmarked track not in queue");
                    }
                }
                break;
            case BGM4_VIEW_OFFLINE: {
                const bgm4_track_t *tr = offline_selected_track(ui);
                if (tr && dl) {
                    if (offline_dl_enqueue(dl, tr) == 0) {
                        set_toast(ui, "Queued for offline cache");
                    } else {
                        set_toast(ui, "Offline enqueue failed");
                    }
                }
                break;
            }
            case BGM4_VIEW_SETTINGS:
                if (cli) {
                    if (ipc_client_request_refresh_library(cli) == 0) {
                        set_toast(ui, "Library refresh requested");
                    } else {
                        set_toast(ui, "Action failed");
                    }
                }
                break;
            default:
                break;
        }
        changed = 1;
    }
    if (in->square) {
        char payload[128];
        switch (ui->active_view) {
            case BGM4_VIEW_NOW_PLAYING: {
                int next_shuffle = ui->state.shuffle ? 0 : 1;
                if (post_mode(cli, next_shuffle, ui->state.repeat) == 0) {
                    ui->state.shuffle = next_shuffle;
                    set_toast(ui, ui->state.shuffle ? "Shuffle ON" : "Shuffle OFF");
                } else {
                    set_toast(ui, "Action failed");
                }
                break;
            }
            case BGM4_VIEW_QUEUE:
                if (ui->selected_row >= 0 &&
                    static_cast<uint32_t>(ui->selected_row) < ui->queue_count) {
                    uint32_t rm = static_cast<uint32_t>(ui->selected_row);
                    int rc = 0;
                    if (cli) {
                        snprintf(payload, sizeof(payload), "{\"%s\":%u}", BGM4_JSON_INDEX, rm);
                        rc = ipc_client_post_action(cli, BGM4_ROUTE_QUEUE_REMOVE, payload);
                    }
                    if (rc == 0) {
                        for (uint32_t i = rm; i + 1U < ui->queue_count; ++i) {
                            ui->queue[i] = ui->queue[i + 1U];
                        }
                        ui->queue_count--;
                        if (ui->state.current_index == static_cast<int>(rm)) {
                            ui->state.current_index = -1;
                        } else if (ui->state.current_index > static_cast<int>(rm)) {
                            ui->state.current_index--;
                        }
                        set_toast(ui, "Removed from queue");
                    } else {
                        set_toast(ui, "Action failed");
                    }
                }
                break;
            case BGM4_VIEW_LIBRARY:
                if (ui->selected_row >= 0 &&
                    static_cast<uint32_t>(ui->selected_row) < ui->library_count) {
                    if (ui->queue_count >= BGM4_QUEUE_MAX_TRACKS) {
                        set_toast(ui, "Queue full");
                        break;
                    }
                    const bgm4_track_t *tr = &ui->library[ui->selected_row];
                    int rc = 0;
                    if (cli) {
                        char *json = build_single_track_payload(tr, 0);
                        if (!json) {
                            rc = -1;
                        } else {
                            rc = ipc_client_post_action(cli, BGM4_ROUTE_QUEUE_APPEND, json);
                            cJSON_free(json);
                        }
                    }
                    if (rc == 0) {
                        ui->queue[ui->queue_count++] = *tr;
                        set_toast(ui, "Added to queue");
                    } else {
                        set_toast(ui, "Action failed");
                    }
                }
                break;
            case BGM4_VIEW_DISCOVER:
                if (ui->selected_row >= 0 &&
                    static_cast<uint32_t>(ui->selected_row) < ui->config.station_count) {
                    if (ui->queue_count >= BGM4_QUEUE_MAX_TRACKS) {
                        set_toast(ui, "Queue full");
                        break;
                    }
                    bgm4_track_t tr;
                    make_station_track(&ui->config.stations[ui->selected_row],
                                       static_cast<uint32_t>(ui->selected_row), &tr);
                    int rc = 0;
                    if (cli) {
                        char *json = build_single_track_payload(&tr, 0);
                        if (!json) {
                            rc = -1;
                        } else {
                            rc = ipc_client_post_action(cli, BGM4_ROUTE_QUEUE_APPEND, json);
                            cJSON_free(json);
                        }
                    }
                    if (rc == 0) {
                        ui->queue[ui->queue_count++] = tr;
                        set_toast(ui, "Station added to queue");
                    } else {
                        set_toast(ui, "Action failed");
                    }
                }
                break;
            case BGM4_VIEW_BOOKMARKS:
                if (ui->selected_row >= 0 &&
                    static_cast<uint32_t>(ui->selected_row) < ui->config.bookmark_count) {
                    uint32_t rm = static_cast<uint32_t>(ui->selected_row);
                    for (uint32_t i = rm; i + 1U < ui->config.bookmark_count; ++i) {
                        ui->config.bookmarks[i] = ui->config.bookmarks[i + 1U];
                    }
                    ui->config.bookmark_count--;
                    mark_config_dirty(ui);
                    set_toast(ui, "Bookmark deleted");
                }
                break;
            case BGM4_VIEW_OFFLINE:
                if (dl) {
                    offline_dl_cancel_current(dl);
                    set_toast(ui, "Download cancelled");
                }
                break;
            default:
                break;
        }
        changed = 1;
    }
    if (in->triangle) {
        switch (ui->active_view) {
            case BGM4_VIEW_NOW_PLAYING: {
                bgm4_repeat_mode_t next_rep = static_cast<bgm4_repeat_mode_t>(
                    (static_cast<int>(ui->state.repeat) + 1) % 3);
                if (post_mode(cli, ui->state.shuffle, next_rep) == 0) {
                    ui->state.repeat = next_rep;
                    set_toast(ui, repeat_label(ui->state.repeat));
                } else {
                    set_toast(ui, "Action failed");
                }
                break;
            }
            case BGM4_VIEW_QUEUE: {
                int rc = cli ? ipc_client_post_action(cli, BGM4_ROUTE_QUEUE_CLEAR, "{}") : 0;
                if (rc == 0) {
                    ui->queue_count = 0U;
                    ui->state.current_index = -1;
                    ui->selected_row = 0;
                    set_toast(ui, "Queue cleared");
                } else {
                    set_toast(ui, "Action failed");
                }
                break;
            }
            case BGM4_VIEW_LIBRARY:
                if (ui->selected_row >= 0 &&
                    static_cast<uint32_t>(ui->selected_row) < ui->library_count) {
                    if (dl && offline_dl_enqueue(dl, &ui->library[ui->selected_row]) == 0) {
                        set_toast(ui, "Queued for offline cache");
                    } else {
                        set_toast(ui, dl ? "Offline enqueue failed" : "Downloader unavailable");
                    }
                }
                break;
            case BGM4_VIEW_DISCOVER: {
                int rc = cli ? ipc_client_post_action(cli, BGM4_ROUTE_SUBSONIC_BROWSE,
                                                      "{\"mode\":\"random\"}") : 0;
                if (rc == 0) {
                    set_toast(ui, "Subsonic browse requested");
                } else {
                    set_toast(ui, "Action failed");
                }
                break;
            }
            case BGM4_VIEW_OFFLINE: {
                const bgm4_track_t *tr = offline_selected_track(ui);
                if (tr) {
                    if (dl && offline_dl_enqueue(dl, tr) == 0) {
                        set_toast(ui, "Queued for offline cache");
                    } else {
                        set_toast(ui, dl ? "Offline enqueue failed" : "Downloader unavailable");
                    }
                }
                break;
            }
            default:
                break;
        }
        changed = 1;
    }

    if (changed) {
        if (cli && ui->config_dirty) {
            sync_pending_config(ui, cli);
        }
        ui->dirty = 1;
        clamp_selected_row(ui);
    }
    return changed;
}

extern "C" void bgm4_ui_render(bgm4_ui_state_t *ui) {
    if (!ui) {
        return;
    }
    ImVec2 disp = ImGui::GetIO().DisplaySize;
    if (disp.x <= 0.0f || disp.y <= 0.0f) {
        disp = ImVec2(static_cast<float>(BGM4_UI_WIDTH), static_cast<float>(BGM4_UI_HEIGHT));
    }

    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(disp);
    ImGuiWindowFlags root_flags = ImGuiWindowFlags_NoTitleBar |
                                  ImGuiWindowFlags_NoResize |
                                  ImGuiWindowFlags_NoMove |
                                  ImGuiWindowFlags_NoCollapse |
                                  ImGuiWindowFlags_NoSavedSettings |
                                  ImGuiWindowFlags_NoBringToFrontOnFocus |
                                  ImGuiWindowFlags_NoScrollbar |
                                  ImGuiWindowFlags_NoScrollWithMouse;

    ImGui::PushStyleColor(ImGuiCol_WindowBg, col_from_hex(BGM4_COL_BG_HEX));
    ImGui::Begin("##bgm4_root", nullptr, root_flags);

    float safe_x = BGM4_UI_SAFE_X;
    float safe_y = BGM4_UI_SAFE_Y;
    float content_w = disp.x - safe_x * 2.0f;
    float header_h = 46.0f;
    float minideck_h = BGM4_UI_MINIDECK_H;
    float footer_h = BGM4_UI_FOOTER_H;
    float gap_y = 10.0f;
    float body_y = safe_y + header_h + gap_y;
    float minideck_y = disp.y - safe_y - footer_h - 4.0f - minideck_h;
    float body_h = minideck_y - gap_y - body_y;
    if (body_h < 120.0f) {
        body_h = 120.0f;
    }

    ImGui::SetCursorScreenPos(ImVec2(safe_x, safe_y));
    render_header(ui, content_w, header_h);

    ImGui::SetCursorScreenPos(ImVec2(safe_x, body_y));
    switch (ui->active_view) {
        case BGM4_VIEW_NOW_PLAYING:
            render_now_playing(ui, content_w, body_h);
            break;
        case BGM4_VIEW_QUEUE:
            render_queue(ui, content_w, body_h);
            break;
        case BGM4_VIEW_LIBRARY:
            render_library(ui, content_w, body_h);
            break;
        case BGM4_VIEW_DISCOVER:
            render_discover(ui, content_w, body_h);
            break;
        case BGM4_VIEW_BOOKMARKS:
            render_bookmarks(ui, content_w, body_h);
            break;
        case BGM4_VIEW_OFFLINE:
            render_offline(ui, content_w, body_h);
            break;
        case BGM4_VIEW_SETTINGS:
            render_settings(ui, content_w, body_h);
            break;
        default:
            render_now_playing(ui, content_w, body_h);
            break;
    }

    ImGui::SetCursorScreenPos(ImVec2(safe_x, minideck_y));
    render_minideck(ui, content_w, minideck_h);

    ImGui::SetCursorScreenPos(ImVec2(safe_x, disp.y - safe_y - footer_h));
    render_footer(content_w, footer_h);

    ImGui::End();
    ImGui::PopStyleColor();
}
