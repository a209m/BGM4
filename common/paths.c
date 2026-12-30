#define _POSIX_C_SOURCE 200809L

#include "common/paths.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static pthread_mutex_t g_paths_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_paths_override_set = 0;

static char g_root_dir[256];
static char g_cache_dir[288];
static char g_art_dir[288];
static char g_state_path[288];
static char g_config_path[288];
static char g_token_path[288];
static char g_log_path[288];
static char g_usb0_root[256];
static char g_usb1_root[256];

static void copy_or_default(char *dst, size_t dst_sz, const char *src, const char *def) {
    const char *v = (src && src[0] == '/') ? src : def;
    size_t len = strnlen(v, dst_sz - 1);
    while (len > 1 && v[len - 1] == '/') {
        len--;
    }
    memcpy(dst, v, len);
    dst[len] = '\0';
}

static void init_defaults_locked(void) {
    if (g_paths_override_set) {
        return;
    }
    copy_or_default(g_root_dir, sizeof(g_root_dir), BGM4_DEFAULT_ROOT_DIR, BGM4_DEFAULT_ROOT_DIR);
    copy_or_default(g_usb0_root, sizeof(g_usb0_root), BGM4_DEFAULT_USB0_ROOT, BGM4_DEFAULT_USB0_ROOT);
    copy_or_default(g_usb1_root, sizeof(g_usb1_root), BGM4_DEFAULT_USB1_ROOT, BGM4_DEFAULT_USB1_ROOT);
    snprintf(g_cache_dir, sizeof(g_cache_dir), "%s/cache", g_root_dir);
    snprintf(g_art_dir, sizeof(g_art_dir), "%s/art", g_root_dir);
    snprintf(g_state_path, sizeof(g_state_path), "%s/state.json", g_root_dir);
    snprintf(g_config_path, sizeof(g_config_path), "%s/config.json", g_root_dir);
    snprintf(g_token_path, sizeof(g_token_path), "%s/ipc.token", g_root_dir);
    snprintf(g_log_path, sizeof(g_log_path), "%s/bgm4.log", g_root_dir);
    g_paths_override_set = 1;
}

void bgm4_paths_set_test_root(const char *root, const char *usb0) {
#ifdef BGM4_HOST_TEST
    pthread_mutex_lock(&g_paths_mu);
    copy_or_default(g_root_dir, sizeof(g_root_dir), root, BGM4_DEFAULT_ROOT_DIR);
    copy_or_default(g_usb0_root, sizeof(g_usb0_root), usb0, BGM4_DEFAULT_USB0_ROOT);
    copy_or_default(g_usb1_root, sizeof(g_usb1_root), BGM4_DEFAULT_USB1_ROOT, BGM4_DEFAULT_USB1_ROOT);
    snprintf(g_cache_dir, sizeof(g_cache_dir), "%s/cache", g_root_dir);
    snprintf(g_art_dir, sizeof(g_art_dir), "%s/art", g_root_dir);
    snprintf(g_state_path, sizeof(g_state_path), "%s/state.json", g_root_dir);
    snprintf(g_config_path, sizeof(g_config_path), "%s/config.json", g_root_dir);
    snprintf(g_token_path, sizeof(g_token_path), "%s/ipc.token", g_root_dir);
    snprintf(g_log_path, sizeof(g_log_path), "%s/bgm4.log", g_root_dir);
    g_paths_override_set = 1;
    pthread_mutex_unlock(&g_paths_mu);
#else
    (void)root;
    (void)usb0;
#endif
}

#define BGM4_GET_PATH(fn, field)                     \
    const char *fn(void) {                           \
        pthread_mutex_lock(&g_paths_mu);             \
        init_defaults_locked();                      \
        pthread_mutex_unlock(&g_paths_mu);           \
        return field;                                \
    }

BGM4_GET_PATH(bgm4_path_root, g_root_dir)
BGM4_GET_PATH(bgm4_path_cache, g_cache_dir)
BGM4_GET_PATH(bgm4_path_art, g_art_dir)
BGM4_GET_PATH(bgm4_path_state, g_state_path)
BGM4_GET_PATH(bgm4_path_config, g_config_path)
BGM4_GET_PATH(bgm4_path_token, g_token_path)
BGM4_GET_PATH(bgm4_path_log, g_log_path)
BGM4_GET_PATH(bgm4_path_usb0, g_usb0_root)
BGM4_GET_PATH(bgm4_path_usb1, g_usb1_root)

static int mkdir_ok(const char *path) {
    if (mkdir(path, 0755) == 0 || errno == EEXIST) {
        return 0;
    }
    return -errno;
}

int bgm4_ensure_dirs(void) {
    int rc = mkdir_ok(bgm4_path_root());
    if (rc != 0) return rc;
    rc = mkdir_ok(bgm4_path_cache());
    if (rc != 0) return rc;
    return mkdir_ok(bgm4_path_art());
}

static int has_prefix_segment(const char *path, const char *prefix) {
    size_t plen = strlen(prefix);
    if (plen == 0) {
        return 0;
    }
    if (strncmp(path, prefix, plen) != 0) {
        return 0;
    }
    return path[plen] == '\0' || path[plen] == '/';
}

int bgm4_path_is_allowed(const char *path) {
    if (!path || path[0] != '/') {
        return 0;
    }
    /* Reject empty/control chars and lexical traversal segments. */
    const char *p = path;
    while (*p != '\0') {
        if ((unsigned char)*p < 0x20 || *p == '\\') {
            return 0;
        }
        if (*p == '/') {
            const char *seg = p + 1;
            if (seg[0] == '.' && seg[1] == '.' && (seg[2] == '/' || seg[2] == '\0')) {
                return 0;
            }
            if (seg[0] == '.' && (seg[1] == '/' || seg[1] == '\0')) {
                return 0;
            }
            if (seg[0] == '/') {
                return 0;
            }
        }
        p++;
    }
    return has_prefix_segment(path, bgm4_path_root()) ||
           has_prefix_segment(path, bgm4_path_usb0()) ||
           has_prefix_segment(path, bgm4_path_usb1());
}

int bgm4_sanitize_id(const char *in, char *out, size_t out_sz) {
    if (!in || !out || out_sz < 2) {
        return -EINVAL;
    }
    size_t j = 0;
    for (size_t i = 0; in[i] != '\0' && j + 1 < out_sz; i++) {
        unsigned char c = (unsigned char)in[i];
        if (isalnum(c) || c == '-' || c == '_') {
            out[j++] = (char)c;
        }
    }
    if (j == 0) {
        return -EINVAL;
    }
    out[j] = '\0';
    return 0;
}
