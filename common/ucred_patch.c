#define _POSIX_C_SOURCE 200809L

#include "common/ucred_patch.h"
#include "common/paths.h"

#include <fcntl.h>
#include <stddef.h>
#include <sys/socket.h>
#include <unistd.h>

/*
 * [⚠️ UNVERIFIED] Per-firmware prison0_rva / rootvnode_rva and exact kexec
 * trampoline target must be verified on real jailbroken PS4 hardware against
 * GoldHEN/jkpatch symbols for each FW. Entries remain verified_hw = 0 until
 * empirically confirmed so unknown or unverified firmwares degrade safely
 * instead of panicking the kernel.
 */
static const bgm4_fw_offsets_t k_fw_table[] = {
    { 0x05050000U, 0x04, 0x08, 0x0C, 0x14, 0x18, 0x30, 0x58, 0x60, 0x68, 0x83, 0x0ULL, 0x0ULL, 0 },
    { 0x06720000U, 0x04, 0x08, 0x0C, 0x14, 0x18, 0x30, 0x58, 0x60, 0x68, 0x83, 0x0ULL, 0x0ULL, 0 },
    { 0x07020000U, 0x04, 0x08, 0x0C, 0x14, 0x18, 0x30, 0x58, 0x60, 0x68, 0x83, 0x0ULL, 0x0ULL, 0 },
    { 0x07550000U, 0x04, 0x08, 0x0C, 0x14, 0x18, 0x30, 0x58, 0x60, 0x68, 0x83, 0x0ULL, 0x0ULL, 0 },
    { 0x09000000U, 0x04, 0x08, 0x0C, 0x14, 0x18, 0x30, 0x58, 0x60, 0x68, 0x83, 0x0ULL, 0x0ULL, 0 },
    { 0x09600000U, 0x04, 0x08, 0x0C, 0x14, 0x18, 0x30, 0x58, 0x60, 0x68, 0x83, 0x0ULL, 0x0ULL, 0 },
    { 0x10010000U, 0x04, 0x08, 0x0C, 0x14, 0x18, 0x30, 0x58, 0x60, 0x68, 0x83, 0x0ULL, 0x0ULL, 0 },
    { 0x11000000U, 0x04, 0x08, 0x0C, 0x14, 0x18, 0x30, 0x58, 0x60, 0x68, 0x83, 0x0ULL, 0x0ULL, 0 },
};

const bgm4_fw_offsets_t *bgm4_ucred_lookup_fw(uint32_t fw_version) {
    size_t count = sizeof(k_fw_table) / sizeof(k_fw_table[0]);
    for (size_t i = 0; i < count; i++) {
        if (k_fw_table[i].fw_version == fw_version) {
            return &k_fw_table[i];
        }
    }
    return NULL;
}

static int default_get_uid(void *ctx) {
    (void)ctx;
    return (int)getuid();
}

static int default_can_access_data(void *ctx) {
    (void)ctx;
    return access("/data", R_OK | W_OK | X_OK) == 0 ? 1 : 0;
}

static uint32_t default_get_fw_version(void *ctx) {
    (void)ctx;
#ifdef __ORBIS__
    /* [⚠️ UNVERIFIED] Populate via sceKernelGetSystemSwVersion() on OpenOrbis SDK. */
    return 0U;
#else
    return 0U;
#endif
}

static int default_detect_goldhen(void *ctx) {
    (void)ctx;
#ifdef __ORBIS__
    /* [⚠️ UNVERIFIED] Probe GoldHEN syscall 11 / jkpatch marker safely on console. */
    return 0;
#else
    return 0;
#endif
}

static int default_kexec_patch(void *ctx, const bgm4_fw_offsets_t *off) {
    (void)ctx;
    if (!off) {
        return -1;
    }
#ifdef __ORBIS__
    /*
     * [⚠️ UNVERIFIED] GoldHEN kexec syscall 11 routine:
     * Patches td->td_proc->p_ucred fields at off->cr_* offsets
     * (cr_uid=0, cr_ruid=0, cr_svuid=0, cr_rgid=0, cr_svgid=0,
     * cr_sceAuthID=0x3800000000000010ULL / system BGM capability auth,
     * cr_sceCaps[0..1]=~0ULL, cr_sceAttr[0]|=0x80) and resets
     * fd_rdir/fd_jdir = *rootvnode once verified RVAs are populated.
     */
    if (off->prison0_rva == 0ULL || off->rootvnode_rva == 0ULL) {
        return -1;
    }
    return -1;
#else
    return -1;
#endif
}

static int default_escape_sandbox(void *ctx) {
    (void)ctx;
#ifdef __ORBIS__
    if (setuid(0) != 0) {
        return -1;
    }
    int root_fd = open("/", O_RDONLY);
    if (root_fd < 0) {
        return -1;
    }
    /* Switch cwd to real root after kexec fd_rdir/fd_jdir escape. */
    int rc = fchdir(root_fd);
    close(root_fd);
    return rc == 0 ? 0 : -1;
#else
    return -1;
#endif
}

bgm4_ucred_result_t bgm4_ucred_apply(const bgm4_ucred_ops_t *ops, uint32_t *out_fw_version) {
    bgm4_ucred_ops_t eff = {
        .get_uid = default_get_uid,
        .can_access_data = default_can_access_data,
        .get_fw_version = default_get_fw_version,
        .detect_goldhen = default_detect_goldhen,
        .kexec_patch = default_kexec_patch,
        .escape_sandbox = default_escape_sandbox,
        .ctx = NULL
    };
    if (ops) {
        if (ops->get_uid) eff.get_uid = ops->get_uid;
        if (ops->can_access_data) eff.can_access_data = ops->can_access_data;
        if (ops->get_fw_version) eff.get_fw_version = ops->get_fw_version;
        if (ops->detect_goldhen) eff.detect_goldhen = ops->detect_goldhen;
        if (ops->kexec_patch) eff.kexec_patch = ops->kexec_patch;
        if (ops->escape_sandbox) eff.escape_sandbox = ops->escape_sandbox;
        eff.ctx = ops->ctx;
    }

    uint32_t fw = eff.get_fw_version(eff.ctx);
    if (out_fw_version) {
        *out_fw_version = fw;
    }

    /* Idempotent guard for concurrent eboot.bin + eboot2.bin startup. */
    if (eff.get_uid(eff.ctx) == 0 && eff.can_access_data(eff.ctx)) {
        return BGM4_UCRED_ALREADY_PRIVILEGED;
    }

    const bgm4_fw_offsets_t *off = bgm4_ucred_lookup_fw(fw);
    if (!off || off->prison0_rva == 0ULL || off->rootvnode_rva == 0ULL) {
        return BGM4_UCRED_ERR_UNSUPPORTED_FW;
    }
#ifndef BGM4_ALLOW_UNVERIFIED_FW_OFFSETS
    if (!off->verified_hw) {
        return BGM4_UCRED_ERR_UNSUPPORTED_FW;
    }
#endif

    if (!eff.detect_goldhen(eff.ctx)) {
        return BGM4_UCRED_ERR_NO_GOLDHEN;
    }

    if (eff.kexec_patch(eff.ctx, off) != 0) {
        return BGM4_UCRED_ERR_KEXEC_FAILED;
    }

    if (eff.escape_sandbox(eff.ctx) != 0) {
        return BGM4_UCRED_ERR_ESCAPE_FAILED;
    }

    return BGM4_UCRED_OK;
}
