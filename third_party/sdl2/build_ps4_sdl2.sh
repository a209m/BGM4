#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SDL2_SRC_DIR="${SDL2_SRC_DIR:-${SCRIPT_DIR}/SDL2}"
BUILD_DIR="${BUILD_DIR:-${SCRIPT_DIR}/build-ps4}"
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

if [[ ! -f "${SDL2_SRC_DIR}/configure" ]]; then
    echo "ERROR: SDL2 source tree (>= 2.0.19) not found at ${SDL2_SRC_DIR}" >&2
    echo "Set SDL2_SRC_DIR=/path/to/SDL2-2.x.y and re-run." >&2
    exit 1
fi

# Verify SDL2 >= 2.0.19 from include/SDL_version.h.
python3 - "${SDL2_SRC_DIR}/include/SDL_version.h" <<'PY'
import re
import sys

text = open(sys.argv[1], "r", encoding="utf-8").read()
major = int(re.search(r"#define\s+SDL_MAJOR_VERSION\s+(\d+)", text).group(1))
minor = int(re.search(r"#define\s+SDL_MINOR_VERSION\s+(\d+)", text).group(1))
patch = int(re.search(r"#define\s+SDL_PATCHLEVEL\s+(\d+)", text).group(1))
if (major, minor, patch) < (2, 0, 19):
    raise SystemExit(f"ERROR: SDL2 >= 2.0.19 required, found {major}.{minor}.{patch}")
print(f"Detected SDL2 {major}.{minor}.{patch}")
PY

rm -rf "${BUILD_DIR}"
mkdir -p "${BUILD_DIR}" "${INSTALL_DIR}"

pushd "${BUILD_DIR}" >/dev/null
"${SDL2_SRC_DIR}/configure" \
    --host=x86_64-pc-freebsd12-elf \
    --prefix="${INSTALL_DIR}" \
    --enable-static \
    --disable-shared \
    --enable-render \
    --disable-video-opengl \
    --disable-video-opengles \
    --disable-video-vulkan \
    --disable-audio \
    --disable-joystick \
    --disable-haptic \
    CC="${CC}" \
    AR="${AR}" \
    RANLIB="${RANLIB}" \
    CFLAGS="${ORBIS_CFLAGS}" \
    LDFLAGS="${ORBIS_LDFLAGS}"

make -j"${JOBS}"
make install
popd >/dev/null

echo "Installed PS4 software-only SDL2 to ${INSTALL_DIR}"
