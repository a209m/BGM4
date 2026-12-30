#define _POSIX_C_SOURCE 200809L

#include "common/atomic_file.h"
#include "common/paths.h"
#include "common/ps4_runtime_hygiene.h"
#include "common/ucred_patch.h"

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    int uid;
    int can_access;
    uint32_t fw;
    int goldhen;
    int kexec_calls;
    int escape_calls;
} mock_ucred_ctx_t;

static int m_get_uid(void *c) { return ((mock_ucred_ctx_t *)c)->uid; }
static int m_can_access(void *c) { return ((mock_ucred_ctx_t *)c)->can_access; }
static uint32_t m_get_fw(void *c) { return ((mock_ucred_ctx_t *)c)->fw; }
static int m_goldhen(void *c) { return ((mock_ucred_ctx_t *)c)->goldhen; }
static int m_kexec(void *c, const bgm4_fw_offsets_t *off) {
    mock_ucred_ctx_t *m = (mock_ucred_ctx_t *)c;
    assert(off != NULL && off->cr_uid_off == 0x04 && off->cr_sce_authid == 0x58);
    m->kexec_calls++;
    return 0;
}
static int m_escape(void *c) {
    mock_ucred_ctx_t *m = (mock_ucred_ctx_t *)c;
    m->escape_calls++;
    m->uid = 0;
    m->can_access = 1;
    return 0;
}

static void *log_worker(void *arg) {
    int id = *(int *)arg;
    for (int i = 0; i < 20; i++) {
        bgm4_log(BGM4_LOG_INFO, "worker=%d iter=%d", id, i);
    }
    return NULL;
}

int main(void) {
    char root_tmpl[] = "/tmp/bgm4_common_XXXXXX";
    char *root = mkdtemp(root_tmpl);
    assert(root != NULL);
    char usb0[300];
    snprintf(usb0, sizeof(usb0), "%s/usb0", root);
    bgm4_paths_set_test_root(root, usb0);
    assert(bgm4_ensure_dirs() == 0);

    /* Paths containment & traversal rejection */
    char good[320], bad_dotdot[320], bad_prefix[320];
    snprintf(good, sizeof(good), "%s/cache/track1.mp3", root);
    snprintf(bad_dotdot, sizeof(bad_dotdot), "%s/cache/../etc/passwd", root);
    snprintf(bad_prefix, sizeof(bad_prefix), "%s_evil/track1.mp3", root);
    assert(bgm4_path_is_allowed(good) == 1);
    assert(bgm4_path_is_allowed(bad_dotdot) == 0);
    assert(bgm4_path_is_allowed(bad_prefix) == 0);
    assert(bgm4_path_is_allowed("relative/path.mp3") == 0);
    assert(bgm4_path_is_allowed("/etc/passwd") == 0);

    char san[64];
    assert(bgm4_sanitize_id("../bad:id/01_ok-2!", san, sizeof(san)) == 0);
    assert(strcmp(san, "badid01_ok-2") == 0);
    assert(bgm4_sanitize_id("///", san, sizeof(san)) == -EINVAL);

    /* Atomic write + bounded read */
    const char *payload = "{\"ok\":true}";
    assert(bgm4_atomic_write_file(bgm4_path_state(), payload, strlen(payload), 0644) == 0);
    char *buf = NULL;
    size_t blen = 0;
    assert(bgm4_read_file_bounded(bgm4_path_state(), 1024, &buf, &blen) == 0);
    assert(blen == strlen(payload) && strcmp(buf, payload) == 0);
    free(buf);
    assert(bgm4_read_file_bounded(bgm4_path_state(), 4, &buf, &blen) == -EFBIG);

    /* Flex heap tracking */
    assert(bgm4_flex_heap_init(1024 * 1024) == 0);
    void *p = bgm4_heap_alloc(4096);
    assert(p != NULL);
    bgm4_heap_stats_t st;
    bgm4_heap_stats(&st);
    assert(st.used_bytes >= 4096 && st.peak_bytes >= 4096);
    assert(bgm4_heap_alloc(2 * 1024 * 1024) == NULL); /* budget ceiling */
    bgm4_heap_free(p);
    bgm4_heap_stats(&st);
    assert(st.used_bytes == 0);
    bgm4_flex_heap_destroy();

    /* Recursive stdio lock concurrency */
    assert(bgm4_stdio_lock_init() == 0);
    bgm4_stdio_lock();
    bgm4_stdio_lock();
    bgm4_stdio_unlock();
    bgm4_stdio_unlock();
    pthread_t th[4];
    int ids[4] = { 0, 1, 2, 3 };
    for (int i = 0; i < 4; i++) assert(bgm4_thread_spawn(&th[i], 64 * 1024, "log", log_worker, &ids[i]) == 0);
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);

    /* ucred_patch FW gate + idempotency */
    mock_ucred_ctx_t m = { .uid = 1000, .can_access = 0, .fw = 0x12020000U, .goldhen = 1 };
    bgm4_ucred_ops_t ops = {
        .get_uid = m_get_uid,
        .can_access_data = m_can_access,
        .get_fw_version = m_get_fw,
        .detect_goldhen = m_goldhen,
        .kexec_patch = m_kexec,
        .escape_sandbox = m_escape,
        .ctx = &m
    };
    uint32_t out_fw = 0;
    assert(bgm4_ucred_apply(&ops, &out_fw) == BGM4_UCRED_ERR_UNSUPPORTED_FW);
    assert(out_fw == 0x12020000U && m.kexec_calls == 0);

    /* Known FW table entry exists, stays gated while verified_hw==0 */
    m.fw = 0x09000000U;
    assert(bgm4_ucred_lookup_fw(0x09000000U) != NULL);
    assert(bgm4_ucred_apply(&ops, &out_fw) == BGM4_UCRED_ERR_UNSUPPORTED_FW);
    assert(m.kexec_calls == 0);

    /* Already privileged idempotency */
    m.uid = 0;
    m.can_access = 1;
    assert(bgm4_ucred_apply(&ops, &out_fw) == BGM4_UCRED_ALREADY_PRIVILEGED);

    /* Cleanup temp files */
    unlink(bgm4_path_state());
    rmdir(bgm4_path_cache());
    rmdir(bgm4_path_art());
    rmdir(root);

    printf("TEST_COMMON_PASS\n");
    return 0;
}
