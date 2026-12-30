#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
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

CC="${CC:-clang}"
AR="${AR:-llvm-ar}"
RANLIB="${RANLIB:-llvm-ranlib}"

ORBIS_CFLAGS="-target x86_64-pc-freebsd12-elf -march=btver2 -fPIC -fno-plt -ffunction-sections -fdata-sections -funwind-tables -D__ORBIS__ -DBGM4_PS4=1 -O2 -isysroot ${OO_PS4_TOOLCHAIN} -isystem ${OO_PS4_TOOLCHAIN}/include"
ORBIS_LDFLAGS="-target x86_64-pc-freebsd12-elf -fuse-ld=lld -L${OO_PS4_TOOLCHAIN}/lib -Wl,-z,max-page-size=0x4000 -Wl,-z,common-page-size=0x4000"

# Prefix ABI check: Orbis pthread_*attr_t must be exactly 8 bytes.
# shellcheck disable=SC2086
"${CC}" ${ORBIS_CFLAGS} -c -x c - -o /dev/null <<'EOF'
#include <pthread.h>
_Static_assert(sizeof(pthread_attr_t) == 8, "Orbis pthread_attr_t must be 8 bytes");
_Static_assert(sizeof(pthread_mutexattr_t) == 8, "Orbis pthread_mutexattr_t must be 8 bytes");
_Static_assert(sizeof(pthread_condattr_t) == 8, "Orbis pthread_condattr_t must be 8 bytes");
_Static_assert(sizeof(pthread_rwlockattr_t) == 8, "Orbis pthread_rwlockattr_t must be 8 bytes");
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
mkdir -p "${MBEDTLS_BUILD_DIR}" "${INSTALL_DIR}"

cmake -S "${MBEDTLS_SRC_DIR}" -B "${MBEDTLS_BUILD_DIR}" \
    -DCMAKE_SYSTEM_NAME=FreeBSD \
    -DCMAKE_SYSTEM_PROCESSOR=x86_64 \
    -DCMAKE_CROSSCOMPILING=TRUE \
    -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
    -DCMAKE_C_COMPILER="${CC}" \
    -DCMAKE_AR="${AR}" \
    -DCMAKE_RANLIB="${RANLIB}" \
    -DCMAKE_C_FLAGS="${ORBIS_CFLAGS}" \
    -DCMAKE_INSTALL_PREFIX="${INSTALL_DIR}" \
    -DUSE_STATIC_MBEDTLS_LIBRARY=ON \
    -DUSE_SHARED_MBEDTLS_LIBRARY=OFF \
    -DENABLE_TESTING=OFF \
    -DENABLE_PROGRAMS=OFF \
    -DMBEDTLS_FATAL_WARNINGS=OFF

cmake --build "${MBEDTLS_BUILD_DIR}" -j"${JOBS}"
cmake --install "${MBEDTLS_BUILD_DIR}"

# 2. Build static libcurl (HTTP/HTTPS, CURLOPT_CAINFO_BLOB, curl_multi_poll/wakeup).
rm -rf "${CURL_BUILD_DIR}"
mkdir -p "${CURL_BUILD_DIR}"

pushd "${CURL_BUILD_DIR}" >/dev/null
"${CURL_SRC_DIR}/configure" \
    --host=x86_64-pc-freebsd12-elf \
    --prefix="${INSTALL_DIR}" \
    --enable-static \
    --disable-shared \
    --enable-http \
    --with-mbedtls="${INSTALL_DIR}" \
    --disable-ftp \
    --disable-ldap \
    --disable-ldaps \
    --disable-imap \
    --disable-smtp \
    --disable-pop3 \
    --disable-telnet \
    --disable-tftp \
    --disable-rtsp \
    --disable-smb \
    --disable-dict \
    --disable-gopher \
    --disable-mqtt \
    --disable-file \
    --disable-manual \
    CC="${CC}" \
    AR="${AR}" \
    RANLIB="${RANLIB}" \
    CFLAGS="${ORBIS_CFLAGS} -I${INSTALL_DIR}/include" \
    LDFLAGS="${ORBIS_LDFLAGS} -L${INSTALL_DIR}/lib"

make -j"${JOBS}"
make install
popd >/dev/null

# Verify required curl capabilities in installed headers (CURLOPT_CAINFO_BLOB + curl_multi_poll/wakeup).
grep -q "CURLOPT_CAINFO_BLOB" "${INSTALL_DIR}/include/curl/curl.h"
grep -q "curl_multi_poll" "${INSTALL_DIR}/include/curl/multi.h"
grep -q "curl_multi_wakeup" "${INSTALL_DIR}/include/curl/multi.h"

echo "Installed PS4 static mbedTLS + libcurl to ${INSTALL_DIR}"
