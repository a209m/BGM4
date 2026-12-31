#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
ORBIS_OVERLAY_DIR="${REPO_ROOT}/common/orbis_overlay"
MBEDTLS_SRC_DIR="${MBEDTLS_SRC_DIR:-${SCRIPT_DIR}/mbedtls}"
CURL_SRC_DIR="${CURL_SRC_DIR:-${SCRIPT_DIR}/curl}"
MBEDTLS_BUILD_DIR="${MBEDTLS_BUILD_DIR:-${SCRIPT_DIR}/build-mbedtls-ps4}"
CURL_BUILD_DIR="${CURL_BUILD_DIR:-${SCRIPT_DIR}/build-curl-ps4}"
INSTALL_DIR="${INSTALL_DIR:-${SCRIPT_DIR}/install}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"

if [[ -z "${OO_PS4_TOOLCHAIN:-}" || ! -d "${OO_PS4_TOOLCHAIN}" ]]; then
    echo "ERROR: OO_PS4_TOOLCHAIN must be set to a valid OpenOrbis toolchain directory." >&2
    exit 1
fi

if [[ ! -f "${OO_PS4_TOOLCHAIN}/link.x" ]]; then
    echo "ERROR: Required OpenOrbis linker script missing: ${OO_PS4_TOOLCHAIN}/link.x" >&2
    exit 1
fi
if [[ ! -f "${OO_PS4_TOOLCHAIN}/lib/crt1.o" ]]; then
    echo "ERROR: Required OpenOrbis startup object missing: ${OO_PS4_TOOLCHAIN}/lib/crt1.o" >&2
    exit 1
fi

resolve_tool() {
    local name="$1"
    local resolved
    resolved="$(command -v "${name}" 2>/dev/null || true)"
    if [[ -z "${resolved}" ]]; then
        echo "ERROR: Required build tool not found in PATH: ${name}" >&2
        exit 1
    fi
    printf '%s\n' "${resolved}"
}

CC="$(resolve_tool "${CC:-clang}")"
AR="$(resolve_tool "${AR:-llvm-ar}")"
RANLIB="$(resolve_tool "${RANLIB:-llvm-ranlib}")"
LD="$(resolve_tool "${LD:-ld.lld}")"
NM="$(resolve_tool "${NM:-llvm-nm}")"
STRIP="$(resolve_tool "${STRIP:-llvm-strip}")"
OBJDUMP="$(resolve_tool "${OBJDUMP:-llvm-objdump}")"
PKG_CONFIG=false
PKG_CONFIG_LIBDIR=""
export LD NM STRIP OBJDUMP PKG_CONFIG PKG_CONFIG_LIBDIR

LD_PATH="${LD}"
ORBIS_CCFLAGS=(
    -target x86_64-pc-freebsd12-elf
    -march=btver2
    -fPIC -fno-plt -ffunction-sections -fdata-sections -funwind-tables
    -O2
)
ORBIS_CPPFLAGS=(
    -D__ORBIS__ -DBGM4_PS4=1
    -isysroot "${OO_PS4_TOOLCHAIN}"
    -isystem "${ORBIS_OVERLAY_DIR}"
    -isystem "${OO_PS4_TOOLCHAIN}/include"
)
ORBIS_CFLAGS=("${ORBIS_CCFLAGS[@]}" "${ORBIS_CPPFLAGS[@]}")
# Safe to include -pie/-nostdlib/crt1.o because --disable-shared is enforced below.
ORBIS_LDFLAGS=(
    -target x86_64-pc-freebsd12-elf
    "--ld-path=${LD_PATH}"
    "-L${OO_PS4_TOOLCHAIN}/lib"
    -Wl,-z,max-page-size=0x4000 -Wl,-z,common-page-size=0x4000
    "-T${OO_PS4_TOOLCHAIN}/link.x"
    -pie -nostdlib
    "${OO_PS4_TOOLCHAIN}/lib/crt1.o"
)
printf -v ORBIS_CCFLAGS_STR '%q ' "${ORBIS_CCFLAGS[@]}"
ORBIS_CCFLAGS_STR="${ORBIS_CCFLAGS_STR% }"
printf -v ORBIS_CPPFLAGS_STR '%q ' "${ORBIS_CPPFLAGS[@]}"
ORBIS_CPPFLAGS_STR="${ORBIS_CPPFLAGS_STR% }"
printf -v ORBIS_CFLAGS_STR '%q ' "${ORBIS_CFLAGS[@]}"
ORBIS_CFLAGS_STR="${ORBIS_CFLAGS_STR% }"
printf -v ORBIS_LDFLAGS_STR '%q ' "${ORBIS_LDFLAGS[@]}"
ORBIS_LDFLAGS_STR="${ORBIS_LDFLAGS_STR% }"

# Prefix ABI check: Orbis pthread_*attr_t must be exactly 8 bytes.
"${CC}" "${ORBIS_CFLAGS[@]}" -c -x c - -o /dev/null <<'EOF'
#include <pthread.h>
_Static_assert(sizeof(pthread_attr_t) == 8, "Orbis pthread_attr_t must be 8 bytes");
_Static_assert(sizeof(pthread_mutexattr_t) == 8, "Orbis pthread_mutexattr_t must be 8 bytes");
_Static_assert(sizeof(pthread_condattr_t) == 8, "Orbis pthread_condattr_t must be 8 bytes");
_Static_assert(sizeof(pthread_rwlockattr_t) == 8, "Orbis pthread_rwlockattr_t must be 8 bytes");
_Static_assert(sizeof(pthread_once_t) == 16, "Orbis pthread_once_t must be 16 bytes");
pthread_once_t _bgm4_once_chk = PTHREAD_ONCE_INIT;
EOF

if [[ ! -f "${MBEDTLS_SRC_DIR}/CMakeLists.txt" ]]; then
    echo "ERROR: mbedTLS 3.6 LTS source tree not found at ${MBEDTLS_SRC_DIR}" >&2
    echo "Set MBEDTLS_SRC_DIR=/path/to/mbedtls-3.6.x and re-run." >&2
    exit 1
fi
if [[ ! -f "${CURL_SRC_DIR}/configure" ]]; then
    echo "ERROR: curl >= 8.x source tree not found at ${CURL_SRC_DIR}" >&2
    echo "Set CURL_SRC_DIR=/path/to/curl-8.x.y and re-run." >&2
    exit 1
fi

# Verify curl >= 8.x.
python3 - "${CURL_SRC_DIR}/include/curl/curlver.h" <<'PY'
import re
import sys

text = open(sys.argv[1], "r", encoding="utf-8").read()
major = int(re.search(r"#define\s+LIBCURL_VERSION_MAJOR\s+(\d+)", text).group(1))
minor = int(re.search(r"#define\s+LIBCURL_VERSION_MINOR\s+(\d+)", text).group(1))
patch = int(re.search(r"#define\s+LIBCURL_VERSION_PATCH\s+(\d+)", text).group(1))
if major < 8:
    raise SystemExit(f"ERROR: libcurl >= 8.x required, found {major}.{minor}.{patch}")
print(f"Detected libcurl {major}.{minor}.{patch}")
PY

# 1. Build static mbedTLS 3.6 LTS.
rm -rf "${MBEDTLS_BUILD_DIR}"
mkdir -p "${MBEDTLS_BUILD_DIR}" "${INSTALL_DIR}/include"

# Enable pthread threading and Orbis hardware entropy via MBEDTLS_USER_CONFIG_FILE.
cat > "${MBEDTLS_BUILD_DIR}/bgm4_mbedtls_user_config.h" <<'EOF'
#ifndef BGM4_MBEDTLS_USER_CONFIG_H
#define BGM4_MBEDTLS_USER_CONFIG_H

#define MBEDTLS_THREADING_C
#define MBEDTLS_THREADING_PTHREAD
#define MBEDTLS_NO_PLATFORM_ENTROPY
#define MBEDTLS_ENTROPY_HARDWARE_ALT

#endif
EOF
cp "${MBEDTLS_BUILD_DIR}/bgm4_mbedtls_user_config.h" "${INSTALL_DIR}/include/bgm4_mbedtls_user_config.h"

cat > "${MBEDTLS_BUILD_DIR}/bgm4_user_cfg.cmake" <<'EOF'
add_compile_definitions(MBEDTLS_USER_CONFIG_FILE="bgm4_mbedtls_user_config.h")
EOF

cmake -S "${MBEDTLS_SRC_DIR}" -B "${MBEDTLS_BUILD_DIR}" \
    -DCMAKE_SYSTEM_NAME=FreeBSD \
    -DCMAKE_SYSTEM_PROCESSOR=x86_64 \
    -DCMAKE_CROSSCOMPILING=TRUE \
    -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
    -DCMAKE_PROJECT_INCLUDE="${MBEDTLS_BUILD_DIR}/bgm4_user_cfg.cmake" \
    -DCMAKE_C_COMPILER:FILEPATH="${CC}" \
    -DCMAKE_LINKER:FILEPATH="${LD_PATH}" \
    -DCMAKE_AR:FILEPATH="${AR}" \
    -DCMAKE_RANLIB:FILEPATH="${RANLIB}" \
    -DCMAKE_NM:FILEPATH="${NM}" \
    -DCMAKE_STRIP:FILEPATH="${STRIP}" \
    -DCMAKE_OBJDUMP:FILEPATH="${OBJDUMP}" \
    -DCMAKE_C_FLAGS="${ORBIS_CFLAGS_STR} -I${INSTALL_DIR}/include" \
    -DCMAKE_INSTALL_PREFIX="${INSTALL_DIR}" \
    -DUSE_STATIC_MBEDTLS_LIBRARY=ON \
    -DUSE_SHARED_MBEDTLS_LIBRARY=OFF \
    -DENABLE_TESTING=OFF \
    -DENABLE_PROGRAMS=OFF \
    -DMBEDTLS_FATAL_WARNINGS=OFF

cmake --build "${MBEDTLS_BUILD_DIR}" -j"${JOBS}"
cmake --install "${MBEDTLS_BUILD_DIR}"
mkdir -p "${INSTALL_DIR}/include"
cp "${MBEDTLS_BUILD_DIR}/bgm4_mbedtls_user_config.h" "${INSTALL_DIR}/include/bgm4_mbedtls_user_config.h"

# Provide Orbis hardware entropy backend (MBEDTLS_ENTROPY_HARDWARE_ALT) in libmbedcrypto.a.
cat > "${MBEDTLS_BUILD_DIR}/bgm4_mbedtls_entropy_orbis.c" <<'EOF'
#include <stddef.h>
#include <stdint.h>
#include "mbedtls/entropy.h"

/* OpenOrbis v0.5.4 <orbis/Random.h> declares untyped void sceRandomGetRandomNumber(). */
extern int32_t sceRandomGetRandomNumber(void *buf, size_t size);

#ifndef ORBIS_RANDOM_MAX_SIZE
#define ORBIS_RANDOM_MAX_SIZE 64
#endif

int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len, size_t *olen)
{
    (void)data;
    size_t offset = 0;
    *olen = 0;

    while (offset < len) {
        size_t chunk = len - offset;
        if (chunk > ORBIS_RANDOM_MAX_SIZE) {
            chunk = ORBIS_RANDOM_MAX_SIZE;
        }
        if (sceRandomGetRandomNumber(output + offset, chunk) != 0) {
            *olen = 0;
            return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
        }
        offset += chunk;
    }

    *olen = len;
    return 0;
}
EOF
"${CC}" "${ORBIS_CFLAGS[@]}" -I"${INSTALL_DIR}/include" -DMBEDTLS_USER_CONFIG_FILE='"bgm4_mbedtls_user_config.h"' \
    -c "${MBEDTLS_BUILD_DIR}/bgm4_mbedtls_entropy_orbis.c" \
    -o "${MBEDTLS_BUILD_DIR}/bgm4_mbedtls_entropy_orbis.o"
"${AR}" rcs "${INSTALL_DIR}/lib/libmbedcrypto.a" "${MBEDTLS_BUILD_DIR}/bgm4_mbedtls_entropy_orbis.o"
"${RANLIB}" "${INSTALL_DIR}/lib/libmbedcrypto.a"

# 2. Build static libcurl (HTTP/HTTPS, CURLOPT_CAINFO_BLOB, curl_multi_poll/wakeup).
rm -rf "${CURL_BUILD_DIR}"
mkdir -p "${CURL_BUILD_DIR}"

CURL_LIBS="-lSceRandom"
if [[ -f "${OO_PS4_TOOLCHAIN}/lib/libSceNet.a" || -f "${OO_PS4_TOOLCHAIN}/lib/libSceNet.so" ]]; then
    CURL_LIBS+=" -lSceNet"
fi
CURL_LIBS+=" -lc"
if [[ -f "${OO_PS4_TOOLCHAIN}/lib/libpthread.a" || -f "${OO_PS4_TOOLCHAIN}/lib/libpthread.so" ]]; then
    CURL_LIBS+=" -lpthread"
fi
CURL_LIBS+=" -lkernel"

pushd "${CURL_BUILD_DIR}" >/dev/null
"${CURL_SRC_DIR}/configure" \
    --host=x86_64-pc-freebsd12 \
    --prefix="${INSTALL_DIR}" \
    --enable-static \
    --disable-shared \
    --enable-http \
    --enable-threaded-resolver \
    --with-mbedtls="${INSTALL_DIR}" \
    --without-zlib \
    --without-brotli \
    --without-zstd \
    --without-libidn2 \
    --without-libpsl \
    --without-nghttp2 \
    --without-libssh2 \
    --without-libssh \
    --without-gssapi \
    --without-ca-bundle \
    --without-ca-path \
    --disable-ares \
    --disable-unix-sockets \
    --disable-libcurl-option \
    --disable-docs \
    --disable-ftp \
    --disable-ldap \
    --disable-ldaps \
    --disable-imap \
    --disable-smtp \
    --disable-pop3 \
    --disable-telnet \
    --disable-tftp \
    --disable-rtsp \
    --disable-dict \
    --disable-gopher \
    --disable-mqtt \
    --disable-file \
    --disable-manual \
    CC="${CC}" \
    CPP="${CC} -target x86_64-pc-freebsd12-elf -E" \
    LD="${LD_PATH}" \
    AR="${AR}" \
    RANLIB="${RANLIB}" \
    NM="${NM}" \
    STRIP="${STRIP}" \
    OBJDUMP="${OBJDUMP}" \
    PKG_CONFIG="${PKG_CONFIG}" \
    PKG_CONFIG_LIBDIR="${PKG_CONFIG_LIBDIR}" \
    CPPFLAGS="${ORBIS_CPPFLAGS_STR} -I${INSTALL_DIR}/include -DMBEDTLS_USER_CONFIG_FILE=\\\"bgm4_mbedtls_user_config.h\\\"" \
    CFLAGS="${ORBIS_CCFLAGS_STR}" \
    LDFLAGS="${ORBIS_LDFLAGS_STR} -L${INSTALL_DIR}/lib" \
    LIBS="${CURL_LIBS}" \
    ac_cv_header_sys_eventfd_h=no \
    ac_cv_func_eventfd=no \
    ac_cv_func_accept4=no \
    ac_cv_func_pipe2=no \
    ac_cv_func_sendmmsg=no

echo "--- Resolver configure check ---"
grep -E 'HAVE_(GETADDRINFO|GETHOSTBYNAME)' lib/curl_config.h || true
if ! grep -q '#define HAVE_GETADDRINFO 1' lib/curl_config.h; then
    echo "WARNING: HAVE_GETADDRINFO not defined; dumping getaddrinfo lines from config.log" >&2
    grep -n -C 5 'getaddrinfo' config.log || true
fi

make -C lib -j"${JOBS}"
make -C lib install
make -C include install
popd >/dev/null

# Verify required curl capabilities in installed headers (CURLOPT_CAINFO_BLOB + curl_multi_poll/wakeup).
grep -q "CURLOPT_CAINFO_BLOB" "${INSTALL_DIR}/include/curl/curl.h"
grep -q "curl_multi_poll" "${INSTALL_DIR}/include/curl/multi.h"
grep -q "curl_multi_wakeup" "${INSTALL_DIR}/include/curl/multi.h"

# Verify mbedTLS TLS linkage, pthread threading, threaded resolver, and Orbis hardware entropy symbols.
grep -q "mbedtls_ssl_init" <<< "$("${NM}" -u "${INSTALL_DIR}/lib/libcurl.a")"
grep -q "pthread_mutex" <<< "$("${NM}" -u "${INSTALL_DIR}/lib/libmbedcrypto.a")"
grep -Eq "(Curl_thread_create|init_resolve_thread|getaddrinfo_thread)" <<< "$("${NM}" "${INSTALL_DIR}/lib/libcurl.a")"
grep -Eq "[[:space:]]T[[:space:]]+mbedtls_hardware_poll" <<< "$("${NM}" "${INSTALL_DIR}/lib/libmbedcrypto.a")"

echo "Installed PS4 static mbedTLS + libcurl to ${INSTALL_DIR}"
