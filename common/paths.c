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

static int copy_path_locked(char *out, size_t out_sz, const char *src) {
    if (!out || out_sz == 0) {
        return -EINVAL;
    }
    size_t len = strlen(src);
    if (len >= out_sz) {
        return -ENAMETOOLONG;
    }
    memcpy(out, src, len + 1U);
    return 0;
}

#define BGM4_GET_PATH_BUF(fn, field)                   \
    int fn(char *out, size_t out_sz) {                 \
        if (!out || out_sz == 0) {                     \
            return -EINVAL;                            \
        }                                              \
        pthread_mutex_lock(&g_paths_mu);               \
        init_defaults_locked();                        \
        int rc = copy_path_locked(out, out_sz, field); \
        pthread_mutex_unlock(&g_paths_mu);             \
        return rc;                                     \
    }

BGM4_GET_PATH_BUF(bgm4_path_get_root, g_root_dir)
BGM4_GET_PATH_BUF(bgm4_path_get_cache, g_cache_dir)
BGM4_GET_PATH_BUF(bgm4_path_get_art, g_art_dir)
BGM4_GET_PATH_BUF(bgm4_path_get_state, g_state_path)
BGM4_GET_PATH_BUF(bgm4_path_get_config, g_config_path)
BGM4_GET_PATH_BUF(bgm4_path_get_token, g_token_path)
BGM4_GET_PATH_BUF(bgm4_path_get_log, g_log_path)
BGM4_GET_PATH_BUF(bgm4_path_get_usb0, g_usb0_root)
BGM4_GET_PATH_BUF(bgm4_path_get_usb1, g_usb1_root)

#ifdef BGM4_HOST_TEST
#define BGM4_GET_PATH(fn, field, def)                  \
    const char *fn(void) {                             \
        static _Thread_local char tls[288];            \
        pthread_mutex_lock(&g_paths_mu);               \
        init_defaults_locked();                        \
        (void)copy_path_locked(tls, sizeof(tls), field); \
        pthread_mutex_unlock(&g_paths_mu);             \
        return tls;                                    \
    }
#else
#define BGM4_GET_PATH(fn, field, def)                  \
    const char *fn(void) {                             \
        (void)field;                                   \
        return def;                                    \
    }
#endif

BGM4_GET_PATH(bgm4_path_root, g_root_dir, BGM4_DEFAULT_ROOT_DIR)
BGM4_GET_PATH(bgm4_path_cache, g_cache_dir, BGM4_DEFAULT_CACHE_DIR)
BGM4_GET_PATH(bgm4_path_art, g_art_dir, BGM4_DEFAULT_ART_DIR)
BGM4_GET_PATH(bgm4_path_state, g_state_path, BGM4_DEFAULT_STATE_PATH)
BGM4_GET_PATH(bgm4_path_config, g_config_path, BGM4_DEFAULT_CONFIG_PATH)
BGM4_GET_PATH(bgm4_path_token, g_token_path, BGM4_DEFAULT_TOKEN_PATH)
BGM4_GET_PATH(bgm4_path_log, g_log_path, BGM4_DEFAULT_LOG_PATH)
BGM4_GET_PATH(bgm4_path_usb0, g_usb0_root, BGM4_DEFAULT_USB0_ROOT)
BGM4_GET_PATH(bgm4_path_usb1, g_usb1_root, BGM4_DEFAULT_USB1_ROOT)

static int mkdir_ok(const char *path) {
    if (mkdir(path, 0755) == 0) {
        return 0;
    }
    int err = errno;
    if (err == EEXIST) {
        struct stat st;
        if (stat(path, &st) != 0) {
            return -errno;
        }
        return S_ISDIR(st.st_mode) ? 0 : -ENOTDIR;
    }
    return -err;
}

int bgm4_ensure_dirs(void) {
    char root[288], cache[288], art[288];
    int rc = bgm4_path_get_root(root, sizeof(root));
    if (rc != 0) return rc;
    rc = bgm4_path_get_cache(cache, sizeof(cache));
    if (rc != 0) return rc;
    rc = bgm4_path_get_art(art, sizeof(art));
    if (rc != 0) return rc;
    rc = mkdir_ok(root);
    if (rc != 0) return rc;
    rc = mkdir_ok(cache);
    if (rc != 0) return rc;
    return mkdir_ok(art);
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
    char root[288], usb0[288], usb1[288], tok[288], cfg[288];
    if (bgm4_path_get_root(root, sizeof(root)) != 0 ||
        bgm4_path_get_usb0(usb0, sizeof(usb0)) != 0 ||
        bgm4_path_get_usb1(usb1, sizeof(usb1)) != 0 ||
        bgm4_path_get_token(tok, sizeof(tok)) != 0 ||
        bgm4_path_get_config(cfg, sizeof(cfg)) != 0) {
        return 0;
    }
    if (has_prefix_segment(path, tok) || has_prefix_segment(path, cfg)) {
        return 0;
    }
    return has_prefix_segment(path, root) ||
           has_prefix_segment(path, usb0) ||
           has_prefix_segment(path, usb1);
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
