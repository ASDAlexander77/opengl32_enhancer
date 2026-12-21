cmake_minimum_required(VERSION 3.20)

# dlss5_host.exe: the x64 Vulkan process that runs DLSS 5 (DLSS-NR) for the 32-bit proxy - see
# include/dlss5_ipc.h for why it has to be a separate process. A project of its own because the
# top-level CMakeLists.txt is the x86 proxy build and refuses x64 outright.
#
# Build (from an x64 developer prompt, or with the "x64-host" preset in this folder):
#   cmake --preset x64-host -S host
#   cmake --build host/build-x64
#
# Needs, and does NOT vendor:
#   - the Vulkan SDK (VULKAN_SDK in the environment)
#   - the DLSS SDK and the DLSS-NR (DLSS 5) package. Both are under NVIDIA licenses that forbid
#     committing them here, so point at a checkout that already has them - by default the one
#     native_ts_graphics fetches into its own build folder.
project(dlss5_host CXX)

if (NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "dlss5_host must be built for x64: NGX and nvngx_dlssnr.dll are x64-only")
endif()

set(DLSS_SDK_DIR "I:/native_ts_graphics/build-release-rtx-own/_deps/dlss-src" CACHE PATH
    "The DLSS SDK (the folder with include/ and lib/Windows_x86_64/)")
set(DLSS_NR_SDK_DIR "I:/native_ts_graphics/build-release-rtx-own/_deps/dlss_nr-src" CACHE PATH
    "The DLSS-NR (DLSS 5) package (include/ and lib/Windows_x86_64/rel/nvngx_dlssnr.dll)")

foreach(required
        "${DLSS_SDK_DIR}/include/nvsdk_ngx_vk.h"
        "${DLSS_SDK_DIR}/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib"
        "${DLSS_NR_SDK_DIR}/include/nvsdk_ngx_helpers_dlssnr_vk.h"
        "${DLSS_NR_SDK_DIR}/lib/Windows_x86_64/rel/nvngx_dlssnr.dll")
    if (NOT EXISTS "${required}")
        message(FATAL_ERROR "Missing ${required} - set DLSS_SDK_DIR / DLSS_NR_SDK_DIR")
    endif()
endforeach()

find_package(Vulkan REQUIRED)

add_executable(dlss5_host
    dlss5_host.cpp
    ../src/dlss5_ipc.cpp
    ../src/frame_dump.cpp)
target_include_directories(dlss5_host PRIVATE
    ../include
    # The DLSS SDK's headers first: DLSS-NR's package carries older copies of a few of them.
    "${DLSS_SDK_DIR}/include"
    "${DLSS_NR_SDK_DIR}/include")
target_compile_definitions(dlss5_host PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
# nvsdk_ngx_s is built against the static CRT, so the host uses it too.
set_target_properties(dlss5_host PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
target_link_libraries(dlss5_host PRIVATE Vulkan::Vulkan
    "$<IF:$<CONFIG:Debug>,${DLSS_SDK_DIR}/lib/Windows_x86_64/x64/nvsdk_ngx_s_dbg.lib,${DLSS_SDK_DIR}/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib>")

# NGX loads nvngx_dlssnr.dll from the path handed to NVSDK_NGX_VULKAN_Init - the host's own
# folder. Copied at build time, never committed.
add_custom_command(TARGET dlss5_host POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${DLSS_NR_SDK_DIR}/lib/Windows_x86_64/rel/nvngx_dlssnr.dll" $<TARGET_FILE_DIR:dlss5_host>
    # DLSS Super Resolution, for the dlaa stage.
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${DLSS_SDK_DIR}/lib/Windows_x86_64/rel/nvngx_dlss.dll" $<TARGET_FILE_DIR:dlss5_host>)
