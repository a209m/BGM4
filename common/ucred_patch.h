#ifndef BGM4_UCRED_PATCH_H
#define BGM4_UCRED_PATCH_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BGM4_UCRED_OK = 0,
    BGM4_UCRED_ALREADY_PRIVILEGED = 1,
    BGM4_UCRED_ERR_UNSUPPORTED_FW = -1,
    BGM4_UCRED_ERR_NO_GOLDHEN = -2,
    BGM4_UCRED_ERR_KEXEC_FAILED = -3,
    BGM4_UCRED_ERR_ESCAPE_FAILED = -4
} bgm4_ucred_result_t;

typedef struct {
    uint32_t fw_version;       /* e.g. 0x09000000 for FW 9.00 */
    uint32_t cr_uid_off;       /* 0x04 */
    uint32_t cr_ruid_off;      /* 0x08 */
    uint32_t cr_svuid_off;     /* 0x0C */
    uint32_t cr_rgid_off;      /* 0x14 */
    uint32_t cr_svgid_off;     /* 0x18 */
    uint32_t cr_prison_off;    /* 0x30 */
    uint32_t cr_sce_authid;    /* 0x58 */
    uint32_t cr_sce_caps0;     /* 0x60 */
    uint32_t cr_sce_caps1;     /* 0x68 */
    uint32_t cr_sce_attr0;     /* 0x83 */
    uint64_t prison0_rva;      /* [⚠️ UNVERIFIED] Verify per-FW kernel RVA before enabling. */
    uint64_t rootvnode_rva;    /* [⚠️ UNVERIFIED] Verify per-FW kernel RVA before enabling. */
    int verified_hw;           /* Must be 1 before syscall(11) executes without override flag. */
} bgm4_fw_offsets_t;

typedef struct {
    int (*get_uid)(void *ctx);
    int (*can_access_data)(void *ctx);
    uint32_t (*get_fw_version)(void *ctx);
    int (*detect_goldhen)(void *ctx);
    int (*kexec_patch)(void *ctx, const bgm4_fw_offsets_t *off);
    int (*escape_sandbox)(void *ctx); /* setuid(0) + socketpair() + fchdir() */
    void *ctx;
} bgm4_ucred_ops_t;

const bgm4_fw_offsets_t *bgm4_ucred_lookup_fw(uint32_t fw_version);
bgm4_ucred_result_t bgm4_ucred_apply(const bgm4_ucred_ops_t *ops, uint32_t *out_fw_version);

#ifdef __cplusplus
}
#endif

#endif /* BGM4_UCRED_PATCH_H */
