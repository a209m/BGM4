#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
ORBIS_OVERLAY_DIR="${REPO_ROOT}/common/orbis_overlay"
SDL2_SRC_DIR="${SDL2_SRC_DIR:-${SCRIPT_DIR}/SDL2}"
BUILD_DIR="${BUILD_DIR:-${SCRIPT_DIR}/build-ps4}"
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

USE_ORBIS_OVERLAY=0
EXTRA_SDL_FLAGS=()
SDL_RT_LIBS="-lc"
if [[ -f "${OO_PS4_TOOLCHAIN}/lib/libpthread.a" || -f "${OO_PS4_TOOLCHAIN}/lib/libpthread.so" ]]; then
    SDL_RT_LIBS+=" -lpthread"
fi
SDL_RT_LIBS+=" -lkernel"
SDL_LIBS="${SDL_RT_LIBS}"
if [[ -n "${SDL2_VIDEO_BACKEND_FLAG:-}" ]]; then
    VIDEO_BACKEND_FLAG="${SDL2_VIDEO_BACKEND_FLAG}"
elif grep -q -- "--enable-video-orbis" "${SDL2_SRC_DIR}/configure"; then
    VIDEO_BACKEND_FLAG="--enable-video-orbis"
elif grep -q -- "--enable-video-ps4" "${SDL2_SRC_DIR}/configure"; then
    VIDEO_BACKEND_FLAG="--enable-video-ps4"
elif [[ -f "${SCRIPT_DIR}/orbis_video/SDL_nullvideo.c" ]]; then
    VIDEO_BACKEND_FLAG="--enable-video-dummy"
    USE_ORBIS_OVERLAY=1
    EXTRA_SDL_FLAGS+=(--disable-video-offscreen --disable-loadso --disable-cpuinfo --disable-libiconv)
    SDL_LIBS="-lSceVideoOut -lSceSystemService ${SDL_RT_LIBS}"
else
    echo "ERROR: ${SDL2_SRC_DIR}/configure does not expose --enable-video-orbis or --enable-video-ps4." >&2
    echo "Use an OpenOrbis SDL2 fork exposing Orbis VideoOut (--enable-video-orbis / --enable-video-ps4), or set SDL2_VIDEO_BACKEND_FLAG explicitly." >&2
    exit 1
fi
echo "Detected SDL2 PS4 video flag: ${VIDEO_BACKEND_FLAG} (orbis_overlay=${USE_ORBIS_OVERLAY})"

rm -rf "${BUILD_DIR}"
mkdir -p "${BUILD_DIR}" "${INSTALL_DIR}"

EFFECTIVE_SRC_DIR="${SDL2_SRC_DIR}"
if [[ "${USE_ORBIS_OVERLAY}" -eq 1 ]]; then
    EFFECTIVE_SRC_DIR="${BUILD_DIR}/src"
    cp -a "${SDL2_SRC_DIR}" "${EFFECTIVE_SRC_DIR}"
    cp -f "${SCRIPT_DIR}/orbis_video/"*.c "${SCRIPT_DIR}/orbis_video/"*.h \
        "${EFFECTIVE_SRC_DIR}/src/video/dummy/"
fi

pushd "${BUILD_DIR}" >/dev/null
"${EFFECTIVE_SRC_DIR}/configure" \
    --host=x86_64-pc-freebsd12 \
    --prefix="${INSTALL_DIR}" \
    --enable-static \
    --disable-shared \
    --enable-render \
    "${VIDEO_BACKEND_FLAG}" \
    "${EXTRA_SDL_FLAGS[@]+"${EXTRA_SDL_FLAGS[@]}"}" \
    --disable-video-opengl \
    --disable-video-opengles \
    --disable-video-vulkan \
    --disable-video-x11 \
    --disable-video-wayland \
    --disable-video-kmsdrm \
    --disable-video-directfb \
    --disable-dbus \
    --disable-ibus \
    --disable-ime \
    --disable-libudev \
    --disable-misc \
    --disable-audio \
    --disable-pulseaudio \
    --disable-alsa \
    --disable-oss \
    --disable-jack \
    --disable-esd \
    --disable-arts \
    --disable-nas \
    --disable-sndio \
    --disable-pipewire \
    --disable-diskaudio \
    --disable-dummyaudio \
    --disable-joystick \
    --disable-haptic \
    --disable-hidapi \
    --disable-sensor \
    --disable-power \
    --disable-filesystem \
    --disable-locale \
    --without-x \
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
    CPPFLAGS="${ORBIS_CPPFLAGS_STR}" \
    CFLAGS="${ORBIS_CCFLAGS_STR}" \
    LDFLAGS="${ORBIS_LDFLAGS_STR}" \
    LIBS="${SDL_LIBS}" \
    ac_cv_header_linux_version_h=no \
    ac_cv_header_sys_inotify_h=no \
    ac_cv_func_sysctlbyname=no \
    ac_cv_func_getauxval=no \
    ac_cv_func_memfd_create=no \
    ac_cv_func_posix_fallocate=no

# OpenOrbis libkernel exports pthread_set_name_np without declaring it in headers.
if [[ -f include/SDL_config.h ]]; then
    sed -i -E 's/^#define[[:space:]]+HAVE_PTHREAD_SET_NAME_NP[[:space:]]+1$/\/* #undef HAVE_PTHREAD_SET_NAME_NP *\//' include/SDL_config.h
fi

make -j"${JOBS}"
make install
popd >/dev/null

test -f "${INSTALL_DIR}/lib/libSDL2.a"
grep -q "SDL_RenderGeometry" "${INSTALL_DIR}/include/SDL2/SDL_render.h"
if [[ "${USE_ORBIS_OVERLAY}" -eq 1 ]]; then
    grep -Eq '[[:space:]][Tt][[:space:]]+SDL_DUMMY_CreateWindowFramebuffer$' <<< "$("${NM}" --defined-only "${INSTALL_DIR}/lib/libSDL2.a")"
    grep -q "sceVideoOutSubmitFlip" <<< "$("${NM}" -u "${INSTALL_DIR}/lib/libSDL2.a")"
fi

echo "Installed PS4 software-only SDL2 to ${INSTALL_DIR}"
