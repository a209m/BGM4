# OpenOrbis PS4 toolchain file for BGM4.
# Reads OO_PS4_TOOLCHAIN strictly from the environment (never -D).
#
# Thread-attr ABI note:
#   OrbisOS pthread_attr_t, pthread_mutexattr_t, and pthread_condattr_t are
#   8-byte opaque handles. common/ps4_runtime_hygiene.h enforces this via
#   _Static_assert under __ORBIS__, and third_party/sdl2/build_ps4_sdl2.sh and
#   third_party/curl_mbedtls/build_ps4_curl_mbedtls.sh run a prefix
#   _Static_assert compile check before configuring external libraries.

if(NOT DEFINED ENV{OO_PS4_TOOLCHAIN} OR "$ENV{OO_PS4_TOOLCHAIN}" STREQUAL "")
    message(FATAL_ERROR
        "OO_PS4_TOOLCHAIN environment variable is not set. "
        "Export OO_PS4_TOOLCHAIN=/path/to/OpenOrbis/PS4Toolchain before invoking CMake.")
endif()

set(OO_PS4_TOOLCHAIN "$ENV{OO_PS4_TOOLCHAIN}")
if(NOT EXISTS "${OO_PS4_TOOLCHAIN}")
    message(FATAL_ERROR
        "OO_PS4_TOOLCHAIN path does not exist: ${OO_PS4_TOOLCHAIN}")
endif()

set(CMAKE_SYSTEM_NAME FreeBSD)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(CMAKE_CROSSCOMPILING TRUE)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

find_program(BGM4_CLANG NAMES clang clang-18 REQUIRED)
find_program(BGM4_CLANGXX NAMES clang++ clang++-18 REQUIRED)
find_program(BGM4_LLD NAMES ld.lld ld.lld-18 REQUIRED)
find_program(BGM4_AR NAMES llvm-ar llvm-ar-18 REQUIRED)
find_program(BGM4_RANLIB NAMES llvm-ranlib llvm-ranlib-18 REQUIRED)
find_program(BGM4_NM NAMES llvm-nm llvm-nm-18 REQUIRED)
find_program(BGM4_STRIP NAMES llvm-strip llvm-strip-18 REQUIRED)

set(CMAKE_C_COMPILER "${BGM4_CLANG}")
set(CMAKE_CXX_COMPILER "${BGM4_CLANGXX}")
set(CMAKE_LINKER "${BGM4_LLD}")
set(CMAKE_AR "${BGM4_AR}" CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB "${BGM4_RANLIB}" CACHE FILEPATH "" FORCE)
set(CMAKE_NM "${BGM4_NM}" CACHE FILEPATH "" FORCE)
set(CMAKE_STRIP "${BGM4_STRIP}" CACHE FILEPATH "" FORCE)

get_filename_component(BGM4_ORBIS_OVERLAY_DIR "${CMAKE_CURRENT_LIST_DIR}/../common/orbis_overlay" ABSOLUTE)

set(BGM4_ORBIS_COMMON_FLAGS
    "-target x86_64-pc-freebsd12-elf -march=btver2 -fPIC -fno-plt -ffunction-sections -fdata-sections -funwind-tables -D__ORBIS__ -DBGM4_PS4=1 -isysroot \"${OO_PS4_TOOLCHAIN}\"")

set(CMAKE_C_FLAGS_INIT "${BGM4_ORBIS_COMMON_FLAGS} -isystem \"${BGM4_ORBIS_OVERLAY_DIR}\" -isystem \"${OO_PS4_TOOLCHAIN}/include\"")
set(CMAKE_CXX_FLAGS_INIT "${BGM4_ORBIS_COMMON_FLAGS} -stdlib=libc++ -fno-exceptions -fno-rtti -isystem \"${OO_PS4_TOOLCHAIN}/include/c++/v1\" -isystem \"${BGM4_ORBIS_OVERLAY_DIR}\" -isystem \"${OO_PS4_TOOLCHAIN}/include\"")

if(NOT EXISTS "${OO_PS4_TOOLCHAIN}/link.x")
    message(FATAL_ERROR
        "Required OpenOrbis linker script missing: ${OO_PS4_TOOLCHAIN}/link.x")
endif()
if(NOT EXISTS "${OO_PS4_TOOLCHAIN}/lib/crt1.o")
    message(FATAL_ERROR
        "Required OpenOrbis startup object missing: ${OO_PS4_TOOLCHAIN}/lib/crt1.o")
endif()

set(BGM4_ORBIS_SHARED_LINK_FLAGS
    "-target x86_64-pc-freebsd12-elf --ld-path=\"${BGM4_LLD}\" -L\"${OO_PS4_TOOLCHAIN}/lib\" -Wl,-z,max-page-size=0x4000 -Wl,-z,common-page-size=0x4000 -Wl,--no-undefined -Wl,--eh-frame-hdr -Wl,--gc-sections -T\"${OO_PS4_TOOLCHAIN}/link.x\"")
set(BGM4_ORBIS_LINK_FLAGS
    "${BGM4_ORBIS_SHARED_LINK_FLAGS} -Wl,--no-dynamic-linker -pie -nostdlib \"${OO_PS4_TOOLCHAIN}/lib/crt1.o\"")

set(CMAKE_EXE_LINKER_FLAGS_INIT "${BGM4_ORBIS_LINK_FLAGS}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${BGM4_ORBIS_SHARED_LINK_FLAGS}")

set(CMAKE_FIND_ROOT_PATH "${OO_PS4_TOOLCHAIN}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
