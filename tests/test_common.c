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
    assert(bgm4_path_is_allowed(bgm4_path_token()) == 0);
    assert(bgm4_path_is_allowed(bgm4_path_config()) == 0);
    assert(bgm4_path_is_allowed("relative/path.mp3") == 0);
    assert(bgm4_path_is_allowed("/etc/passwd") == 0);

    /* mkdir_ok rejects regular file at root directory path */
    char file_as_dir[320];
    snprintf(file_as_dir, sizeof(file_as_dir), "%s/not_a_dir", root);
    FILE *fdf = fopen(file_as_dir, "wb");
    assert(fdf != NULL);
    fclose(fdf);
    bgm4_paths_set_test_root(file_as_dir, usb0);
    assert(bgm4_ensure_dirs() == -ENOTDIR);
    unlink(file_as_dir);
    bgm4_paths_set_test_root(root, usb0);

    char san[64];
    assert(bgm4_sanitize_id("../bad:id/01_ok-2!", san, sizeof(san)) == 0);
    assert(strcmp(san, "badid01_ok-2") == 0);
    assert(bgm4_sanitize_id("///", san, sizeof(san)) == -EINVAL);

    /* Atomic write + EEXIST retry + bounded read */
    char stale_tmp[640];
    snprintf(stale_tmp, sizeof(stale_tmp), "%s.tmp.%ld.1", bgm4_path_state(), (long)getpid());
    FILE *stf = fopen(stale_tmp, "wb");
    assert(stf != NULL);
    fclose(stf);
    const char *payload = "{\"ok\":true}";
    assert(bgm4_atomic_write_file(bgm4_path_state(), payload, strlen(payload), 0644) == 0);
    unlink(stale_tmp);
    const char *payload2 = "{\"ok\":true,\"seq\":2}";
    assert(bgm4_atomic_write_file(bgm4_path_state(), payload2, strlen(payload2), 0644) == 0);
    char state_copy[320];
    assert(bgm4_path_get_state(state_copy, sizeof(state_copy)) == 0);
    assert(strcmp(state_copy, bgm4_path_state()) == 0);
    char tiny[4];
    assert(bgm4_path_get_state(tiny, sizeof(tiny)) == -ENAMETOOLONG);
    char *buf = NULL;
    size_t blen = 0;
    assert(bgm4_read_file_bounded(state_copy, 1024, &buf, &blen) == 0);
    assert(blen == strlen(payload2) && strcmp(buf, payload2) == 0);
    free(buf);
    assert(bgm4_read_file_bounded(state_copy, 4, &buf, &blen) == -EFBIG);

    /* Flex heap tracking + calloc + split/coalesce + invalid-pointer free safety */
    assert(bgm4_flex_heap_is_ready() == 0);
    assert(bgm4_flex_heap_init(64 * 1024) == 0);
    void *c1 = bgm4_heap_alloc(16 * 1024);
    void *c2 = bgm4_heap_alloc(16 * 1024);
    void *c3 = bgm4_heap_alloc(16 * 1024);
    assert(c1 != NULL && c2 != NULL && c3 != NULL);
    bgm4_heap_free(c2);
    bgm4_heap_free(c1);
    bgm4_heap_free(c3);
    void *merged = bgm4_heap_alloc(48 * 1024);
    assert(merged != NULL);
    bgm4_heap_free(merged);
    bgm4_flex_heap_destroy();

    assert(bgm4_flex_heap_is_ready() == 0);
    assert(bgm4_flex_heap_init(1024 * 1024) == 0);
    assert(bgm4_flex_heap_is_ready() == 1);
    void *p = bgm4_heap_alloc(4096);
    assert(p != NULL);
    unsigned char *cz = (unsigned char *)bgm4_heap_calloc(16, 64);
    assert(cz != NULL && cz[0] == 0 && cz[1023] == 0);
    int stack_sentinel = 1234;
    bgm4_heap_free(&stack_sentinel); /* unaligned/foreign ptr must be ignored */
    bgm4_heap_free((unsigned char *)p + 8); /* unaligned ptr must be ignored */
    bgm4_heap_stats_t st;
    bgm4_heap_stats(&st);
    assert(st.budget_bytes == (uint64_t)(1024U * 1024U) + (uint64_t)BGM4_TRACKED_EXT_BUDGET);
    assert(st.used_bytes >= 5120 && st.peak_bytes >= 5120 && st.committed_bytes >= st.used_bytes);
    assert(bgm4_heap_alloc(2 * 1024 * 1024) == NULL); /* budget ceiling */
    bgm4_heap_free(cz);
    bgm4_heap_free(p);
    bgm4_heap_free(p); /* double-free must be ignored safely */
    bgm4_heap_stats(&st);
    assert(st.used_bytes == 0);
    bgm4_flex_heap_destroy();
    assert(bgm4_flex_heap_is_ready() == 0);

    /* Tracked libc allocator accounting (used by cJSON hooks) + delta realloc + budget ceiling */
    void *ext = bgm4_tracked_alloc(2048);
    assert(ext != NULL);
    bgm4_heap_stats(&st);
    assert(st.used_bytes >= 2048 && st.peak_bytes >= 2048 && st.committed_bytes >= 2048);
    bgm4_tracked_free(ext);
    bgm4_heap_stats(&st);
    assert(st.used_bytes == 0);
    assert(bgm4_tracked_alloc(BGM4_TRACKED_EXT_BUDGET + 1U) == NULL);
    assert(bgm4_tracked_alloc(BGM4_TRACKED_EXT_BUDGET) == NULL);
    void *rp = bgm4_tracked_realloc(NULL, 64);
    assert(rp != NULL && ((uintptr_t)rp & 15U) == 0U);
    memcpy(rp, "BGM4REALLOC", 12);
    void *rp2 = bgm4_tracked_realloc(rp, 512);
    assert(rp2 != NULL && ((uintptr_t)rp2 & 15U) == 0U && memcmp(rp2, "BGM4REALLOC", 12) == 0);
    assert(bgm4_tracked_realloc(rp2, BGM4_TRACKED_EXT_BUDGET) == NULL);
    assert(memcmp(rp2, "BGM4REALLOC", 12) == 0);
    void *rp3 = bgm4_tracked_realloc(rp2, 16);
    assert(rp3 != NULL && ((uintptr_t)rp3 & 15U) == 0U && memcmp(rp3, "BGM4REALLOC", 12) == 0);
    assert(bgm4_tracked_realloc(rp3, 0) == NULL);
    /* Grow past half-budget proves delta-only reservation (no double-counting). */
    size_t half_plus = (BGM4_TRACKED_EXT_BUDGET / 2U) + 1024U;
    void *rh1 = bgm4_tracked_alloc(half_plus);
    assert(rh1 != NULL);
    void *rh2 = bgm4_tracked_realloc(rh1, BGM4_TRACKED_EXT_BUDGET - 4096U);
    assert(rh2 != NULL);
    bgm4_heap_stats(&st);
    uint64_t grown_used = st.used_bytes;
    void *rh3 = bgm4_tracked_realloc(rh2, 1024U);
    assert(rh3 != NULL);
    bgm4_heap_stats(&st);
    assert(st.used_bytes < grown_used);
    bgm4_tracked_free(rh3);
    bgm4_heap_stats(&st);
    assert(st.used_bytes == 0);
    assert(bgm4_thread_spawn(NULL, 0, "bad", log_worker, NULL) < 0);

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
