#include "app/app_internal.h"
#include "imgui.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>
#include <netinet/in.h>
#include <new>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

struct MockUiServer {
    int listen_fd = -1;
    uint16_t port = 0;
    pthread_t th{};
    std::atomic<int> phase{0};
    std::atomic<int> stop{0};
    std::atomic<int> cfg_post_hits{0};
    std::atomic<int> prev_hits{0};
    std::atomic<int> next_hits{0};
};

static void send_http_json_code(int fd, int code, const char *reason, const char *body) {
    char hdr[256];
    size_t blen = std::strlen(body);
    int hlen = std::snprintf(hdr, sizeof(hdr),
                             "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\n"
                             "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                             code, reason, blen);
    ssize_t ignored = send(fd, hdr, static_cast<size_t>(hlen), 0);
    ignored = send(fd, body, blen, 0);
    (void)ignored;
}

static void send_http_json(int fd, const char *body) {
    send_http_json_code(fd, 200, "OK", body);
}

static void *mock_ui_server_fn(void *arg) {
    auto *srv = static_cast<MockUiServer *>(arg);
    while (!srv->stop.load()) {
        int cfd = accept(srv->listen_fd, nullptr, nullptr);
        if (cfd < 0) {
            break;
        }
        char buf[1024];
        ssize_t n = recv(cfd, buf, sizeof(buf) - 1, 0);
        if (n > 0) {
            buf[n] = '\0';
            int ph = srv->phase.load();
            if (std::strstr(buf, "GET /api/v1/state ") != nullptr) {
                if (ph == 0) {
                    send_http_json(cfd,
                        "{\"schema_version\":1,\"ok\":true,\"server_boot_id\":\"bootA\","
                        "\"state_rev\":5,\"queue_rev\":2,\"status\":0,\"volume\":80,"
                        "\"shuffle\":false,\"repeat\":0,\"current_index\":-1,"
                        "\"position_ms\":0,\"duration_ms\":0,\"queue_count\":1}");
                } else {
                    send_http_json(cfd,
                        "{\"schema_version\":1,\"ok\":true,\"server_boot_id\":\"bootA\","
                        "\"state_rev\":6,\"queue_rev\":3,\"status\":0,\"volume\":80,"
                        "\"shuffle\":false,\"repeat\":0,\"current_index\":-1,"
                        "\"position_ms\":0,\"duration_ms\":0,\"queue_count\":2}");
                }
            } else if (std::strstr(buf, "GET /api/v1/queue ") != nullptr) {
                if (ph == 0) {
                    send_http_json(cfd,
                        "{\"schema_version\":1,\"ok\":true,\"server_boot_id\":\"bootA\","
                        "\"queue_rev\":2,\"tracks\":[{\"track_id\":\"t1\",\"title\":\"One\"}]}");
                } else {
                    send_http_json(cfd,
                        "{\"schema_version\":1,\"ok\":true,\"server_boot_id\":\"bootA\","
                        "\"queue_rev\":3,\"tracks\":[{\"track_id\":\"t1\",\"title\":\"One\"},"
                        "{\"track_id\":\"t2\",\"title\":\"Two\"}]}");
                }
            } else if (std::strstr(buf, "POST /api/v1/config ") != nullptr) {
                srv->cfg_post_hits.fetch_add(1);
                if (ph == 2) {
                    send_http_json_code(cfd, 400, "Bad Request",
                                        "{\"schema_version\":1,\"ok\":false,\"error\":\"bad config\"}");
                } else if (ph == 4) {
                    close(cfd);
                    continue;
                } else {
                    send_http_json(cfd, "{\"schema_version\":1,\"ok\":true}");
                }
            } else if (std::strstr(buf, "POST /api/v1/playback/prev ") != nullptr) {
                srv->prev_hits.fetch_add(1);
                if (ph == 5) {
                    close(cfd);
                    continue;
                }
                send_http_json(cfd, "{\"schema_version\":1,\"ok\":true}");
            } else if (std::strstr(buf, "POST /api/v1/playback/next ") != nullptr) {
                int h = srv->next_hits.fetch_add(1);
                if (ph == 3 && h == 0) {
                    close(cfd);
                    continue;
                }
                send_http_json(cfd, "{\"schema_version\":1,\"ok\":true}");
            } else if (std::strstr(buf, "GET /api/v1/config ") != nullptr) {
                send_http_json(cfd, "{\"schema_version\":1,\"ok\":true}");
            } else {
                send_http_json(cfd, "{\"schema_version\":1,\"ok\":true,\"tracks\":[]}");
            }
        }
        close(cfd);
    }
    return nullptr;
}

static void test_ui_rev_sync_regression() {
    MockUiServer srv;
    srv.listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(srv.listen_fd >= 0);
    int opt = 1;
    setsockopt(srv.listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(srv.listen_fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0);
    assert(listen(srv.listen_fd, 8) == 0);
    socklen_t alen = sizeof(addr);
    assert(getsockname(srv.listen_fd, reinterpret_cast<struct sockaddr *>(&addr), &alen) == 0);
    srv.port = ntohs(addr.sin_port);
    assert(pthread_create(&srv.th, nullptr, mock_ui_server_fn, &srv) == 0);

    bgm4_ipc_client_t *cli = ipc_client_create("127.0.0.1", srv.port);
    assert(cli != nullptr);
    auto ui = std::unique_ptr<bgm4_ui_state_t>(new (std::nothrow) bgm4_ui_state_t());
    assert(ui != nullptr);
    bgm4_ui_init(ui.get());

    /* Fetch 1: server queue_rev=2, client queue_data_rev=1 */
    assert(ipc_client_sync_once(cli) == 0);
    bgm4_ui_sync_from_clients(ui.get(), cli, nullptr);
    assert(ui->queue_count == 1 && std::strcmp(ui->queue[0].id, "t1") == 0);
    assert(ui->synced_queue_rev == 1 && ui->synced_server_queue_rev == 2 && ui->has_synced_queue == 1);

    /* Unchanged rev keeps dirty==0 */
    ui->dirty = 0;
    bgm4_ui_sync_from_clients(ui.get(), cli, nullptr);
    assert(ui->dirty == 0);

    /* Fetch 2: server queue_rev=3, client queue_data_rev=2 (used to collide with stale synced_queue_rev=2) */
    srv.phase.store(1);
    assert(ipc_client_sync_once(cli) == 0);
    bgm4_ui_sync_from_clients(ui.get(), cli, nullptr);
    assert(ui->queue_count == 2 && std::strcmp(ui->queue[1].id, "t2") == 0);
    assert(ui->synced_queue_rev == 2 && ui->synced_server_queue_rev == 3);

    /* Pending config generation stays dirty across unrelated GET /config rev bumps, cleared only after POST ACK */
    ui->active_view = BGM4_VIEW_LIBRARY;
    ui->config_dirty = 0;
    ui->config_dirty_gen = 0;
    ui->config_posted_gen = 0;
    ui->config_ack_base_rev = 0;
    ui->config_wait_ticks = 0;
    bgm4_input_t lin{};
    lin.l3 = 1;
    assert(bgm4_ui_handle_input(ui.get(), &lin, cli, nullptr) == 1);
    assert(ui->config.pinned_count == 1 && std::strcmp(ui->config.pinned[0].id, "usb0-local") == 0);
    assert(ui->config_dirty == 1 && ui->config_posted_gen == ui->config_dirty_gen);
    assert(ui->config_ack_base_rev == ipc_client_get_config_post_enq_rev(cli));
    /* Unrelated GET /config refreshes config_data_rev but must NOT ack the queued POST */
    uint64_t cfg_rev_before = ipc_client_get_config_rev(cli);
    assert(ipc_client_sync_once(cli) == 0);
    (void)cfg_rev_before;
    assert(ipc_client_get_config_post_ack_rev(cli) < ui->config_ack_base_rev);
    bgm4_ui_sync_from_clients(ui.get(), cli, nullptr);
    assert(ui->config_dirty == 1);
    assert(bgm4_ui_flush_config_sync(ui.get(), cli) == 0);
    assert(ui->config_dirty == 0);

    /* Triangle in Library with dl == nullptr shows unavailable toast, not queued */
    ui->library_count = 1;
    ui->selected_row = 0;
    bgm4_input_t tin{};
    tin.triangle = 1;
    assert(bgm4_ui_handle_input(ui.get(), &tin, nullptr, nullptr) == 1);
    assert(std::strcmp(ui->status_toast, "Downloader unavailable") == 0);

    /* L3 again unpins USB0 Local */
    assert(bgm4_ui_handle_input(ui.get(), &lin, nullptr, nullptr) == 1);
    assert(ui->config.pinned_count == 0);

    /* Permanent config POST 4xx clears config_dirty with error toast; transient disconnect retries POST without loss */
    ipc_client_destroy(cli);
    srv.phase.store(2);
    srv.cfg_post_hits.store(0);
    srv.next_hits.store(0);
    bgm4_ipc_client_t *cli2 = ipc_client_create("127.0.0.1", srv.port);
    assert(cli2 != nullptr && ipc_client_start(cli2) == 0);
    ui->active_view = BGM4_VIEW_LIBRARY;
    ui->config_dirty = 0;
    ui->config_dirty_gen = 0;
    ui->config_posted_gen = 0;
    ui->config_ack_base_rev = 0;
    ui->config_wait_ticks = 0;
    ui->status_toast[0] = '\0';
    assert(bgm4_ui_handle_input(ui.get(), &lin, cli2, nullptr) == 1);
    assert(ui->config_dirty == 1 && ui->config_posted_gen == ui->config_dirty_gen);
    for (int i = 0; i < 80; i++) {
        bgm4_ui_sync_from_clients(ui.get(), cli2, nullptr);
        if (ui->config_dirty == 0 && ui->status_toast[0] != '\0' && ui->has_synced_config == 1) break;
        struct timespec wts = { 0, 15000000L };
        nanosleep(&wts, NULL);
    }
    assert(ui->config_dirty == 0);
    assert(ui->config.pinned_count == 0);
    assert(std::strcmp(ui->status_toast, "Config save failed (HTTP 400)") == 0);
    assert(srv.cfg_post_hits.load() == 1);

    /* Transient socket drop on first POST /api/v1/playback/next retains queued cmd and succeeds on retry */
    srv.phase.store(3);
    assert(ipc_client_post_action(cli2, BGM4_ROUTE_NEXT, "{}") == 0);
    for (int i = 0; i < 120; i++) {
        if (srv.next_hits.load() >= 2) break;
        struct timespec wts = { 0, 15000000L };
        nanosleep(&wts, NULL);
    }
    assert(srv.next_hits.load() >= 2);

    /* Pending config POST prevents 60-tick duplicate enqueue storm while retrying */
    srv.phase.store(4);
    srv.cfg_post_hits.store(0);
    ui->active_view = BGM4_VIEW_LIBRARY;
    ui->config_dirty = 0;
    ui->config_dirty_gen = 0;
    ui->config_posted_gen = 0;
    ui->config_ack_base_rev = 0;
    ui->config_wait_ticks = 0;
    ui->status_toast[0] = '\0';
    assert(bgm4_ui_handle_input(ui.get(), &lin, cli2, nullptr) == 1);
    uint64_t base_enq_rev = ipc_client_get_config_post_enq_rev(cli2);
    assert(base_enq_rev > 0U);
    for (int i = 0; i < 75; i++) {
        bgm4_ui_sync_from_clients(ui.get(), cli2, nullptr);
        struct timespec wts = { 0, 1000000L };
        nanosleep(&wts, NULL);
    }
    assert(ipc_client_get_config_post_enq_rev(cli2) == base_enq_rev);
    for (int i = 0; i < 200; i++) {
        if (!ipc_client_has_pending_config_post(cli2)) break;
        struct timespec wts = { 0, 20000000L };
        nanosleep(&wts, NULL);
    }
    assert(!ipc_client_has_pending_config_post(cli2));

    /* Persistent transport failure drops head command after CLI_CMD_MAX_RETRIES (3) and unblocks FIFO + sync */
    srv.phase.store(5);
    srv.prev_hits.store(0);
    srv.next_hits.store(0);
    assert(ipc_client_post_action(cli2, BGM4_ROUTE_PREV, "{}") == 0);
    assert(ipc_client_post_action(cli2, BGM4_ROUTE_NEXT, "{}") == 0);
    for (int i = 0; i < 250; i++) {
        if (srv.next_hits.load() >= 1 && ipc_client_is_connected(cli2) == 1) break;
        struct timespec wts = { 0, 20000000L };
        nanosleep(&wts, NULL);
    }
    assert(srv.prev_hits.load() == 4);
    assert(srv.next_hits.load() >= 1);
    assert(ipc_client_is_connected(cli2) == 1);

    ipc_client_stop(cli2);
    ipc_client_destroy(cli2);
    cli = nullptr;

    /* Failed offline_dl_enqueue does not show success toast */
    bgm4_offline_dl_t *dl = offline_dl_create(nullptr);
    assert(dl != nullptr);
    ui->active_view = BGM4_VIEW_OFFLINE;
    ui->library_count = 1;
    std::strcpy(ui->library[0].id, "bad_local");
    ui->library[0].source = BGM4_SOURCE_LOCAL;
    ui->library[0].url[0] = '\0';
    ui->selected_row = 0;
    bgm4_input_t oin{};
    oin.cross = 1;
    assert(bgm4_ui_handle_input(ui.get(), &oin, nullptr, dl) == 1);
    assert(std::strcmp(ui->status_toast, "Offline enqueue failed") == 0);
    offline_dl_destroy(dl);

    if (cli) ipc_client_destroy(cli);
    srv.stop.store(1);
    shutdown(srv.listen_fd, SHUT_RDWR);
    close(srv.listen_fd);
    pthread_join(srv.th, nullptr);
}

} // namespace

int main() {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    assert((io.ConfigFlags & ImGuiConfigFlags_NavEnableGamepad) == 0);
    io.DisplaySize = ImVec2(static_cast<float>(BGM4_UI_WIDTH),
                            static_cast<float>(BGM4_UI_HEIGHT));

    /* Build default font atlas without any GPU/SDL backend */
    unsigned char *pixels = nullptr;
    int w = 0, h = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    assert(pixels != nullptr && w > 0 && h > 0);

    auto ui = std::unique_ptr<bgm4_ui_state_t>(new (std::nothrow) bgm4_ui_state_t());
    assert(ui != nullptr);
    bgm4_ui_init(ui.get());
    bgm4_ui_apply_theme();

    /* Populate sample library for A-Z jump rail test */
    ui->library_count = 3;
    std::strcpy(ui->library[0].id, "t1");
    std::strcpy(ui->library[0].title, "Alpha");
    std::strcpy(ui->library[1].id, "t2");
    std::strcpy(ui->library[1].title, "Gamma");
    std::strcpy(ui->library[2].id, "t3");
    std::strcpy(ui->library[2].title, "Zephyr");

    ui->state.has_now_playing = 1;
    std::strcpy(ui->state.now_playing.id, "t2");
    std::strcpy(ui->state.now_playing.title, "Gamma");
    ui->state.position_ms = 42000;
    ui->state.duration_ms = 180000;
    std::strcpy(ui->state.icy_title, "Live DJ Set");

    /* L1/R1 view navigation */
    bgm4_input_t in{};
    in.r1 = 1;
    assert(bgm4_ui_handle_input(ui.get(), &in, nullptr, nullptr) == 1);
    assert(ui->active_view == BGM4_VIEW_QUEUE);
    in = bgm4_input_t{};
    in.r1 = 1;
    bgm4_ui_handle_input(ui.get(), &in, nullptr, nullptr);
    assert(ui->active_view == BGM4_VIEW_LIBRARY);

    /* L2/R2 A-Z jump rail */
    ui->az_index = 0;
    ui->selected_row = 0;
    assert(bgm4_ui_az_jump(ui.get(), 1) == 1);
    assert(ui->selected_row == 1 || ui->selected_row == 2 || ui->az_index > 0);

    /* R3 bookmark toggle (returns 1 on add, 0 on remove) & sets config_dirty */
    assert(bgm4_ui_toggle_bookmark(ui.get()) == 1);
    assert(ui->config.bookmark_count == 1 && ui->config_dirty == 1);
    ui->config_dirty = 0;
    assert(bgm4_ui_toggle_bookmark(ui.get()) == 0);
    assert(ui->config.bookmark_count == 0 && ui->config_dirty == 1);

    /* Pinned playlist toggle sets config_dirty */
    ui->config_dirty = 0;
    assert(bgm4_ui_toggle_pin(ui.get(), "pl1", "Favorites") >= 0);
    assert(ui->config.pinned_count == 1 && ui->config_dirty == 1);
    ui->config_dirty = 0;
    assert(bgm4_ui_toggle_pin(ui.get(), "pl1", "Favorites") >= 0);
    assert(ui->config.pinned_count == 0 && ui->config_dirty == 1);

    /* Large escaped track payload via cJSON (no 4096-byte truncation) */
    std::memset(ui->library[0].title, '"', BGM4_MAX_STR_LEN - 1);
    ui->library[0].title[BGM4_MAX_STR_LEN - 1] = '\0';
    std::memset(ui->library[0].artist, '\\', BGM4_MAX_STR_LEN - 1);
    ui->library[0].artist[BGM4_MAX_STR_LEN - 1] = '\0';
    ui->active_view = BGM4_VIEW_LIBRARY;
    ui->selected_row = 0;
    bgm4_ipc_client_t *cli = ipc_client_create("127.0.0.1", 48120);
    assert(cli != nullptr);
    in = bgm4_input_t{};
    in.cross = 1;
    assert(bgm4_ui_handle_input(ui.get(), &in, cli, nullptr) == 1);
    in = bgm4_input_t{};
    in.square = 1;
    assert(bgm4_ui_handle_input(ui.get(), &in, cli, nullptr) == 1);
    ui->active_view = BGM4_VIEW_DISCOVER;
    in = bgm4_input_t{};
    in.triangle = 1;
    assert(bgm4_ui_handle_input(ui.get(), &in, cli, nullptr) == 1);
    bgm4_ui_sync_from_clients(ui.get(), cli, nullptr);
    ipc_client_destroy(cli);

    /* Render every single view headlessly under ImGui with 1,000-row clipped library */
    ui->library_count = BGM4_QUEUE_MAX_TRACKS;
    for (uint32_t i = 0; i < BGM4_QUEUE_MAX_TRACKS; ++i) {
        std::snprintf(ui->library[i].id, sizeof(ui->library[i].id), "lib_%u", i);
        std::snprintf(ui->library[i].title, sizeof(ui->library[i].title), "Track %u", i);
    }
    ui->selected_row = 500;
    for (int v = 0; v < BGM4_VIEW_COUNT; v++) {
        ui->active_view = static_cast<bgm4_ui_view_t>(v);
        ImGui::NewFrame();
        bgm4_ui_render(ui.get());
        ImGui::Render();
        ImDrawData *dd = ImGui::GetDrawData();
        assert(dd != nullptr && dd->TotalVtxCount > 0);
    }

    /* Bookmark not in queue does not seek or overwrite position_ms */
    ui->queue_count = 0;
    ui->config.bookmark_count = 1;
    std::strcpy(ui->config.bookmarks[0].track_id, "missing_id");
    std::strcpy(ui->config.bookmarks[0].title, "Missing");
    ui->config.bookmarks[0].position_ms = 99999;
    ui->state.position_ms = 1234;
    ui->active_view = BGM4_VIEW_BOOKMARKS;
    ui->selected_row = 0;
    in = bgm4_input_t{};
    in.cross = 1;
    assert(bgm4_ui_handle_input(ui.get(), &in, nullptr, nullptr) == 1);
    assert(ui->state.position_ms == 1234);
    assert(std::strcmp(ui->status_toast, "Bookmarked track not in queue") == 0);

    test_ui_rev_sync_regression();
    ImGui::DestroyContext();
    std::printf("TEST_UI_PASS\n");
    return 0;
}
