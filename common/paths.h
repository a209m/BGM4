#ifndef BGM4_PATHS_H
#define BGM4_PATHS_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BGM4_IPC_HOST "127.0.0.1"
#define BGM4_IPC_PORT 48120

#define BGM4_DEFAULT_ROOT_DIR    "/data/bgm4"
#define BGM4_DEFAULT_CACHE_DIR   "/data/bgm4/cache"
#define BGM4_DEFAULT_ART_DIR     "/data/bgm4/art"
#define BGM4_DEFAULT_STATE_PATH  "/data/bgm4/state.json"
#define BGM4_DEFAULT_CONFIG_PATH "/data/bgm4/config.json"
#define BGM4_DEFAULT_TOKEN_PATH  "/data/bgm4/ipc.token"
#define BGM4_DEFAULT_LOG_PATH    "/data/bgm4/bgm4.log"
#define BGM4_DEFAULT_USB0_ROOT   "/mnt/usb0"
#define BGM4_DEFAULT_USB1_ROOT   "/mnt/usb1"

#ifndef BGM4_HOST_TEST
#define BGM4_ROOT_DIR    BGM4_DEFAULT_ROOT_DIR
#define BGM4_CACHE_DIR   BGM4_DEFAULT_CACHE_DIR
#define BGM4_ART_DIR     BGM4_DEFAULT_ART_DIR
#define BGM4_STATE_PATH  BGM4_DEFAULT_STATE_PATH
#define BGM4_CONFIG_PATH BGM4_DEFAULT_CONFIG_PATH
#define BGM4_TOKEN_PATH  BGM4_DEFAULT_TOKEN_PATH
#define BGM4_LOG_PATH    BGM4_DEFAULT_LOG_PATH
#define BGM4_USB0_ROOT   BGM4_DEFAULT_USB0_ROOT
#define BGM4_USB1_ROOT   BGM4_DEFAULT_USB1_ROOT
#else
#define BGM4_ROOT_DIR    bgm4_path_root()
#define BGM4_CACHE_DIR   bgm4_path_cache()
#define BGM4_ART_DIR     bgm4_path_art()
#define BGM4_STATE_PATH  bgm4_path_state()
#define BGM4_CONFIG_PATH bgm4_path_config()
#define BGM4_TOKEN_PATH  bgm4_path_token()
#define BGM4_LOG_PATH    bgm4_path_log()
#define BGM4_USB0_ROOT   bgm4_path_usb0()
#define BGM4_USB1_ROOT   bgm4_path_usb1()
#endif

/* Always use absolute paths; never call getcwd() on OrbisOS. */
void bgm4_paths_set_test_root(const char *root, const char *usb0);
const char *bgm4_path_root(void);
const char *bgm4_path_cache(void);
const char *bgm4_path_art(void);
const char *bgm4_path_state(void);
const char *bgm4_path_config(void);
const char *bgm4_path_token(void);
const char *bgm4_path_log(void);
const char *bgm4_path_usb0(void);
const char *bgm4_path_usb1(void);

int bgm4_path_get_root(char *out, size_t out_sz);
int bgm4_path_get_cache(char *out, size_t out_sz);
int bgm4_path_get_art(char *out, size_t out_sz);
int bgm4_path_get_state(char *out, size_t out_sz);
int bgm4_path_get_config(char *out, size_t out_sz);
int bgm4_path_get_token(char *out, size_t out_sz);
int bgm4_path_get_log(char *out, size_t out_sz);
int bgm4_path_get_usb0(char *out, size_t out_sz);
int bgm4_path_get_usb1(char *out, size_t out_sz);

int bgm4_ensure_dirs(void);
int bgm4_path_is_allowed(const char *path);
int bgm4_sanitize_id(const char *in, char *out, size_t out_sz);

#ifdef __cplusplus
}
#endif

#endif /* BGM4_PATHS_H */
