cmake_minimum_required(VERSION 3.16)
project(BGM4 LANGUAGES C CXX)

option(BGM4_HOST_TEST "Build host test binaries instead of PS4 eboot targets" OFF)
set(BGM4_HOST_SANITIZER "asan" CACHE STRING "Host test sanitizer: asan, tsan, or none")

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_compile_definitions(CJSON_NESTING_LIMIT=16)

set(BGM4_COMMON_SRCS
    common/paths.c
    common/atomic_file.c
    common/ps4_runtime_hygiene.c
    common/ucred_patch.c
    common/subsonic_auth.c
)

set(BGM4_COMPANION_SRCS
    companion/main.c
    companion/music_core_bridge.c
    companion/audio_engine.c
    companion/net_loader.c
    companion/ipc_server.c
    companion/queue_state.c
    third_party/cJSON.c
)

set(BGM4_IMGUI_CORE_SRCS
    third_party/imgui/imgui.cpp
    third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp
    third_party/imgui/imgui_widgets.cpp
)

set(BGM4_IMGUI_PS4_BACKEND_SRCS
    third_party/imgui/backends/imgui_impl_sdl2.cpp
    third_party/imgui/backends/imgui_impl_sdlrenderer2.cpp
)

set(BGM4_APP_SRCS
    app/main.cpp
    app/ui_views.cpp
    app/ipc_client.c
    app/offline_downloader.c
    third_party/cJSON.c
    ${BGM4_IMGUI_CORE_SRCS}
)

set(BGM4_THIRD_PARTY_SRCS
    third_party/cJSON.c
    ${BGM4_IMGUI_CORE_SRCS}
    ${BGM4_IMGUI_PS4_BACKEND_SRCS}
)

set(BGM4_PROJ_WARN_FLAGS -Wall -Wextra -Werror)

# Suppress warnings strictly on vendored third-party sources.
set_source_files_properties(${BGM4_THIRD_PARTY_SRCS} PROPERTIES COMPILE_OPTIONS "-w")

function(bgm4_apply_project_warnings target)
    get_target_property(_srcs "${target}" SOURCES)
    foreach(_src IN LISTS _srcs)
        if(NOT _src MATCHES "^third_party/")
            set_source_files_properties("${_src}" PROPERTIES COMPILE_OPTIONS "${BGM4_PROJ_WARN_FLAGS}")
        endif()
    endforeach()
endfunction()

if(BGM4_HOST_TEST)
    find_package(Threads REQUIRED)

    set(BGM4_HOST_INCLUDES
        "${CMAKE_SOURCE_DIR}"
        "${CMAKE_SOURCE_DIR}/third_party/imgui"
        "${CMAKE_SOURCE_DIR}/third_party/sdl2/host_shim"
        "${CMAKE_SOURCE_DIR}/third_party/curl_mbedtls/host_shim"
    )
    set(BGM4_THIRD_PARTY_SYSTEM_INCLUDE "${CMAKE_SOURCE_DIR}/third_party")

    if(BGM4_HOST_SANITIZER STREQUAL "asan")
        set(BGM4_SAN_FLAGS -fsanitize=address,undefined -fno-omit-frame-pointer -g -O1)
    elseif(BGM4_HOST_SANITIZER STREQUAL "tsan")
        set(BGM4_SAN_FLAGS -fsanitize=thread -fno-omit-frame-pointer -g -O1)
    else()
        set(BGM4_SAN_FLAGS -g -O1)
    endif()

    add_executable(test_common
        tests/test_common.c
        ${BGM4_COMMON_SRCS}
        third_party/cJSON.c
    )
    target_include_directories(test_common PRIVATE ${BGM4_HOST_INCLUDES})
    target_include_directories(test_common SYSTEM PRIVATE ${BGM4_THIRD_PARTY_SYSTEM_INCLUDE})
    target_compile_definitions(test_common PRIVATE BGM4_HOST_TEST)
    target_compile_options(test_common PRIVATE ${BGM4_SAN_FLAGS})
    target_link_options(test_common PRIVATE ${BGM4_SAN_FLAGS})
    target_link_libraries(test_common PRIVATE Threads::Threads m)
    bgm4_apply_project_warnings(test_common)

    add_executable(test_companion
        tests/test_companion.c
        ${BGM4_COMPANION_SRCS}
        tests/mock_curl.c
        ${BGM4_COMMON_SRCS}
    )
    target_include_directories(test_companion PRIVATE ${BGM4_HOST_INCLUDES})
    target_include_directories(test_companion SYSTEM PRIVATE ${BGM4_THIRD_PARTY_SYSTEM_INCLUDE})
    target_compile_definitions(test_companion PRIVATE BGM4_HOST_TEST)
    target_compile_options(test_companion PRIVATE ${BGM4_SAN_FLAGS})
    target_link_options(test_companion PRIVATE ${BGM4_SAN_FLAGS})
    target_link_libraries(test_companion PRIVATE Threads::Threads m)
    bgm4_apply_project_warnings(test_companion)

    add_executable(test_ipc_e2e
        tests/test_ipc_e2e.c
        ${BGM4_COMPANION_SRCS}
        app/ipc_client.c
        app/offline_downloader.c
        tests/mock_curl.c
        ${BGM4_COMMON_SRCS}
    )
    target_include_directories(test_ipc_e2e PRIVATE ${BGM4_HOST_INCLUDES})
    target_include_directories(test_ipc_e2e SYSTEM PRIVATE ${BGM4_THIRD_PARTY_SYSTEM_INCLUDE})
    target_compile_definitions(test_ipc_e2e PRIVATE BGM4_HOST_TEST)
    target_compile_options(test_ipc_e2e PRIVATE ${BGM4_SAN_FLAGS})
    target_link_options(test_ipc_e2e PRIVATE ${BGM4_SAN_FLAGS})
    target_link_libraries(test_ipc_e2e PRIVATE Threads::Threads m)
    bgm4_apply_project_warnings(test_ipc_e2e)

    add_executable(test_ui
        tests/test_ui.cpp
        app/ui_views.cpp
        app/ipc_client.c
        app/offline_downloader.c
        tests/mock_curl.c
        ${BGM4_COMMON_SRCS}
        third_party/cJSON.c
        ${BGM4_IMGUI_CORE_SRCS}
    )
    target_include_directories(test_ui PRIVATE ${BGM4_HOST_INCLUDES})
    target_include_directories(test_ui SYSTEM PRIVATE ${BGM4_THIRD_PARTY_SYSTEM_INCLUDE})
    target_compile_definitions(test_ui PRIVATE BGM4_HOST_TEST)
    target_compile_options(test_ui PRIVATE ${BGM4_SAN_FLAGS})
    target_link_options(test_ui PRIVATE ${BGM4_SAN_FLAGS})
    target_link_libraries(test_ui PRIVATE Threads::Threads m)
    bgm4_apply_project_warnings(test_ui)

    enable_testing()
    add_test(NAME common COMMAND test_common)
    add_test(NAME companion COMMAND test_companion)
    add_test(NAME ipc_e2e COMMAND test_ipc_e2e)
    add_test(NAME ui COMMAND test_ui)
else()
    if(NOT CMAKE_CROSSCOMPILING)
        message(FATAL_ERROR
            "PS4 build requires -DCMAKE_TOOLCHAIN_FILE=cmake/openorbis-toolchain.cmake "
            "or pass -DBGM4_HOST_TEST=ON for host unit tests.")
    endif()

    foreach(_req_lib
        "${CMAKE_SOURCE_DIR}/third_party/curl_mbedtls/install/lib/libcurl.a"
        "${CMAKE_SOURCE_DIR}/third_party/curl_mbedtls/install/lib/libmbedtls.a"
        "${CMAKE_SOURCE_DIR}/third_party/curl_mbedtls/install/lib/libmbedx509.a"
        "${CMAKE_SOURCE_DIR}/third_party/curl_mbedtls/install/lib/libmbedcrypto.a"
        "${CMAKE_SOURCE_DIR}/third_party/sdl2/install/lib/libSDL2.a"
    )
        if(NOT EXISTS "${_req_lib}")
            message(FATAL_ERROR
                "Required prebuilt PS4 static library missing: ${_req_lib}")
        endif()
    endforeach()

    set(BGM4_PS4_INCLUDES
        "${CMAKE_SOURCE_DIR}"
        "${CMAKE_SOURCE_DIR}/third_party/imgui"
        "${CMAKE_SOURCE_DIR}/third_party/imgui/backends"
        "${CMAKE_SOURCE_DIR}/third_party/curl_mbedtls/install/include"
    )
    set(BGM4_THIRD_PARTY_SYSTEM_INCLUDE "${CMAKE_SOURCE_DIR}/third_party")
    set(BGM4_PS4_LIBDIRS
        "${CMAKE_SOURCE_DIR}/third_party/curl_mbedtls/install/lib"
    )
    set(BGM4_PS4_SDL2_INCLUDES
        "${CMAKE_SOURCE_DIR}/third_party/sdl2/install/include"
        "${CMAKE_SOURCE_DIR}/third_party/sdl2/install/include/SDL2"
    )
    set(BGM4_PS4_SDL2_LIBDIRS
        "${CMAKE_SOURCE_DIR}/third_party/sdl2/install/lib"
    )
    set(BGM4_PS4_MBEDTLS_EXTRA_LIBS "")
    if(EXISTS "${CMAKE_SOURCE_DIR}/third_party/curl_mbedtls/install/lib/libeverest.a")
        list(APPEND BGM4_PS4_MBEDTLS_EXTRA_LIBS "${CMAKE_SOURCE_DIR}/third_party/curl_mbedtls/install/lib/libeverest.a")
    endif()
    if(EXISTS "${CMAKE_SOURCE_DIR}/third_party/curl_mbedtls/install/lib/libp256m.a")
        list(APPEND BGM4_PS4_MBEDTLS_EXTRA_LIBS "${CMAKE_SOURCE_DIR}/third_party/curl_mbedtls/install/lib/libp256m.a")
    endif()
    set(BGM4_PS4_RUNTIME_LIBS "")
    if(EXISTS "${OO_PS4_TOOLCHAIN}/lib/libSceNet.a" OR EXISTS "${OO_PS4_TOOLCHAIN}/lib/libSceNet.so")
        list(APPEND BGM4_PS4_RUNTIME_LIBS SceNet)
    endif()
    if(EXISTS "${OO_PS4_TOOLCHAIN}/lib/libm.a" OR EXISTS "${OO_PS4_TOOLCHAIN}/lib/libm.so")
        list(APPEND BGM4_PS4_RUNTIME_LIBS m)
    endif()
    list(APPEND BGM4_PS4_RUNTIME_LIBS c)
    if(EXISTS "${OO_PS4_TOOLCHAIN}/lib/libpthread.a" OR EXISTS "${OO_PS4_TOOLCHAIN}/lib/libpthread.so")
        list(APPEND BGM4_PS4_RUNTIME_LIBS pthread)
    endif()
    list(APPEND BGM4_PS4_RUNTIME_LIBS kernel)

    # eboot2: pure C11 companion daemon. Zero SDL2, zero ImGui, zero VideoOut (0 MB VRAM).
    add_executable(eboot2
        ${BGM4_COMPANION_SRCS}
        ${BGM4_COMMON_SRCS}
    )
    set_target_properties(eboot2 PROPERTIES
        OUTPUT_NAME "eboot2"
        SUFFIX ".elf"
        LINKER_LANGUAGE C
    )
    target_include_directories(eboot2 PRIVATE ${BGM4_PS4_INCLUDES})
    target_include_directories(eboot2 SYSTEM PRIVATE ${BGM4_THIRD_PARTY_SYSTEM_INCLUDE})
    target_link_directories(eboot2 PRIVATE ${BGM4_PS4_LIBDIRS})
    target_link_libraries(eboot2 PRIVATE
        # Link prebuilt static archives by absolute path ahead of PS4 stubs.
        "${CMAKE_SOURCE_DIR}/third_party/curl_mbedtls/install/lib/libcurl.a"
        "${CMAKE_SOURCE_DIR}/third_party/curl_mbedtls/install/lib/libmbedtls.a"
        "${CMAKE_SOURCE_DIR}/third_party/curl_mbedtls/install/lib/libmbedx509.a"
        "${CMAKE_SOURCE_DIR}/third_party/curl_mbedtls/install/lib/libmbedcrypto.a"
        ${BGM4_PS4_MBEDTLS_EXTRA_LIBS}
        SceAudioOut
        SceSystemService
        SceSysmodule
        SceRandom
        # SceCustomMusicCore loaded dynamically via sceKernelLoadStartModule/sceKernelDlsym
        # in companion/music_core_bridge.c (no hard link dependency on SDK stub archive).
        ${BGM4_PS4_RUNTIME_LIBS}
    )
    bgm4_apply_project_warnings(eboot2)

    # eboot: minimal C++17 + C11 UI app (SDL2 software renderer + Dear ImGui).
    add_executable(eboot
        ${BGM4_APP_SRCS}
        ${BGM4_IMGUI_PS4_BACKEND_SRCS}
        ${BGM4_COMMON_SRCS}
    )
    set_target_properties(eboot PROPERTIES
        OUTPUT_NAME "eboot"
        SUFFIX ".elf"
    )
    target_include_directories(eboot PRIVATE ${BGM4_PS4_INCLUDES} ${BGM4_PS4_SDL2_INCLUDES})
    target_include_directories(eboot SYSTEM PRIVATE ${BGM4_THIRD_PARTY_SYSTEM_INCLUDE})
    target_link_directories(eboot PRIVATE ${BGM4_PS4_LIBDIRS} ${BGM4_PS4_SDL2_LIBDIRS})
    target_link_libraries(eboot PRIVATE
        # Absolute archive paths prevent OpenOrbis bundled SDL2 (2.0.9) from shadowing 2.32.10.
        "${CMAKE_SOURCE_DIR}/third_party/sdl2/install/lib/libSDL2.a"
        "${CMAKE_SOURCE_DIR}/third_party/curl_mbedtls/install/lib/libcurl.a"
        "${CMAKE_SOURCE_DIR}/third_party/curl_mbedtls/install/lib/libmbedtls.a"
        "${CMAKE_SOURCE_DIR}/third_party/curl_mbedtls/install/lib/libmbedx509.a"
        "${CMAKE_SOURCE_DIR}/third_party/curl_mbedtls/install/lib/libmbedcrypto.a"
        ${BGM4_PS4_MBEDTLS_EXTRA_LIBS}
        ScePad
        SceUserService
        SceVideoOut
        SceSystemService
        SceSysmodule
        SceRandom
        c++
        c++abi
        ${BGM4_PS4_RUNTIME_LIBS}
    )
    bgm4_apply_project_warnings(eboot)

    add_custom_target(pkg
        COMMAND "${CMAKE_SOURCE_DIR}/pkg/make_pkg.sh"
            "${CMAKE_BINARY_DIR}/eboot.elf"
            "${CMAKE_BINARY_DIR}/eboot2.elf"
            "${CMAKE_BINARY_DIR}/pkg"
        DEPENDS eboot eboot2
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        COMMENT "Packaging BGM4.pkg via pkg/make_pkg.sh"
        VERBATIM
    )
endif()
