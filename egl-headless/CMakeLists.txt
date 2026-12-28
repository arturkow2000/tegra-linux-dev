cmake_minimum_required(VERSION 3.20)
project(egl_headless C)

set(KHRONOS_INCLUDE_DIR "$ENV{KHRONOS_INCLUDE_DIR}" CACHE PATH
    "Khronos EGL/GLES2 headers (default: $KHRONOS_INCLUDE_DIR)")
set(NVIDIA_LIB_DIR "" CACHE PATH
    "Directory with the L4T libEGL.so.1, libGLESv2.so.2 and their dependencies")

if(NOT EXISTS "${KHRONOS_INCLUDE_DIR}/EGL/egl.h")
    message(FATAL_ERROR "EGL/egl.h not found, set KHRONOS_INCLUDE_DIR")
endif()
foreach(lib libEGL.so.1 libGLESv2.so.2)
    if(NOT EXISTS "${NVIDIA_LIB_DIR}/${lib}")
        message(FATAL_ERROR "${NVIDIA_LIB_DIR}/${lib} not found, set NVIDIA_LIB_DIR")
    endif()
endforeach()

# Programs linked straight against the NVIDIA libEGL and libGLESv2
foreach(app egl-headless triangle window platform dmabuf pitch fbo quads glslc fill)
    add_executable(${app})
    target_include_directories(${app} PRIVATE "${KHRONOS_INCLUDE_DIR}")
    target_compile_options(${app} PRIVATE -Wall -Wextra)
    # The blobs have SONAMEs, so linking by path records just the SONAME.
    target_link_libraries(${app} PRIVATE
        "${NVIDIA_LIB_DIR}/libEGL.so.1"
        "${NVIDIA_LIB_DIR}/libGLESv2.so.2")
    # The blobs pull in more NVIDIA libraries (libnvrm, libnvos, ...) and
    # libX11, which the linker must be able to see. The device's loader finds
    # them at runtime.
    target_link_options(${app} PRIVATE "-Wl,-rpath-link,${NVIDIA_LIB_DIR}")
    # It runs on the device, a RUNPATH into this machine's tree is useless there.
    set_target_properties(${app} PROPERTIES SKIP_BUILD_RPATH ON)
endforeach()
target_sources(egl-headless PRIVATE main.c)
target_sources(triangle PRIVATE triangle.c)
target_sources(window PRIVATE window.c)
target_sources(platform PRIVATE platform.c)
target_sources(dmabuf PRIVATE dmabuf.c)
target_sources(pitch PRIVATE pitch.c)
target_sources(fbo PRIVATE fbo.c)
target_sources(quads PRIVATE quads.c)
target_sources(glslc PRIVATE glslc.c)
target_sources(fill PRIVATE fill.c)

# Headless libnvwsi.so replacing the L4T one, which needs NVIDIA's X driver,
# with a GBM backend for Mesa's libgbm built in. Deployed to their own
# directories, ahead of the blobs in LD_LIBRARY_PATH and in GBM_BACKENDS_PATH.
set(GBM_INCLUDE_DIR "$ENV{GBM_INCLUDE_DIR}" CACHE PATH
    "gbm.h of Mesa's libgbm (default: $GBM_INCLUDE_DIR)")
set(LIBDRM_INCLUDE_DIR "$ENV{LIBDRM_INCLUDE_DIR}" CACHE PATH
    "libdrm headers (default: $LIBDRM_INCLUDE_DIR)")
if(NOT EXISTS "${GBM_INCLUDE_DIR}/gbm.h")
    message(FATAL_ERROR "gbm.h not found, set GBM_INCLUDE_DIR")
endif()
if(NOT EXISTS "${LIBDRM_INCLUDE_DIR}/libdrm/drm.h")
    message(FATAL_ERROR "libdrm/drm.h not found, set LIBDRM_INCLUDE_DIR")
endif()

# platform.c loads libgbm at run time, but needs gbm.h
target_include_directories(platform PRIVATE "${GBM_INCLUDE_DIR}")
# drm.h for dumb buffers
target_include_directories(dmabuf PRIVATE "${LIBDRM_INCLUDE_DIR}/libdrm")
target_include_directories(pitch PRIVATE "${LIBDRM_INCLUDE_DIR}/libdrm")

add_library(nvwsi SHARED nvwsi-null/nvwsi.c nvwsi-null/gbm.c)
target_include_directories(nvwsi PRIVATE
    "${GBM_INCLUDE_DIR}"
    "${LIBDRM_INCLUDE_DIR}/libdrm"
    # nvmap_abi.h
    "${CMAKE_CURRENT_SOURCE_DIR}/../nvhost-compat")
target_compile_options(nvwsi PRIVATE -Wall -Wextra -fvisibility=hidden)
# libnvrm for the window buffers, libnvrm_graphics for fences
target_link_libraries(nvwsi PRIVATE
    "${NVIDIA_LIB_DIR}/libnvrm.so"
    "${NVIDIA_LIB_DIR}/libnvrm_graphics.so")
target_link_options(nvwsi PRIVATE "-Wl,-rpath-link,${NVIDIA_LIB_DIR}")
set_target_properties(nvwsi PROPERTIES
    OUTPUT_NAME nvwsi
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/nvwsi-null"
    SKIP_BUILD_RPATH ON)

add_library(tegra_gbm SHARED nvwsi-null/tegra_gbm.c)
target_include_directories(tegra_gbm PRIVATE "${GBM_INCLUDE_DIR}")
target_compile_options(tegra_gbm PRIVATE -Wall -Wextra -fvisibility=hidden)
target_link_libraries(tegra_gbm PRIVATE nvwsi)
target_link_options(tegra_gbm PRIVATE "-Wl,-rpath-link,${NVIDIA_LIB_DIR}")
set_target_properties(tegra_gbm PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/gbm"
    SKIP_BUILD_RPATH ON)

# libEGL.so.1 proxy in front of the NVIDIA one, adding EGL_EXT_platform_base
# and the GBM platform. Deployed to its own directory, first in
# LD_LIBRARY_PATH; it loads the NVIDIA libEGL from ../lib.
add_library(egl_proxy SHARED egl-proxy/egl.c)
target_include_directories(egl_proxy PRIVATE "${KHRONOS_INCLUDE_DIR}")
target_compile_options(egl_proxy PRIVATE -Wall -Wextra -fvisibility=hidden)
set_target_properties(egl_proxy PROPERTIES
    OUTPUT_NAME EGL
    SOVERSION 1
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/egl-proxy"
    SKIP_BUILD_RPATH ON)

# wl-dmabuf: a Wayland client showing CPU-drawn dma-bufs through
# zwp_linux_dmabuf_v1, to test the compositor's import. Links against the
# device's own libwayland-client, which egl-deploy copies to sysroot/.
set(WAYLAND_INCLUDE_DIR "$ENV{WAYLAND_INCLUDE_DIR}" CACHE PATH
    "Wayland client headers (default: $WAYLAND_INCLUDE_DIR)")
set(WAYLAND_PROTOCOLS_DIR "$ENV{WAYLAND_PROTOCOLS_DIR}" CACHE PATH
    "wayland-protocols XML files (default: $WAYLAND_PROTOCOLS_DIR)")
# cached empty before the dev shell had them
foreach(var WAYLAND_INCLUDE_DIR WAYLAND_PROTOCOLS_DIR)
    if(NOT ${var} AND DEFINED ENV{${var}})
        set(${var} "$ENV{${var}}" CACHE PATH "" FORCE)
    endif()
endforeach()
set(WAYLAND_CLIENT_LIBRARY "${CMAKE_BINARY_DIR}/sysroot/libwayland-client.so.0"
    CACHE FILEPATH "The device's libwayland-client.so.0")
find_program(WAYLAND_SCANNER wayland-scanner)
if(NOT WAYLAND_SCANNER OR NOT EXISTS "${WAYLAND_INCLUDE_DIR}/wayland-client.h"
   OR NOT EXISTS "${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml")
    message(FATAL_ERROR "no wayland-scanner, Wayland headers or protocols, rebuild the dev container")
else()
    set(protocols
        "${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml"
        "${WAYLAND_PROTOCOLS_DIR}/stable/linux-dmabuf/linux-dmabuf-v1.xml"
        "${WAYLAND_PROTOCOLS_DIR}/staging/linux-drm-syncobj/linux-drm-syncobj-v1.xml")
    set(protocol_sources)
    foreach(xml ${protocols})
        get_filename_component(name "${xml}" NAME_WE)
        add_custom_command(
            OUTPUT "${name}-client.h" "${name}.c"
            COMMAND "${WAYLAND_SCANNER}" client-header "${xml}" "${name}-client.h"
            COMMAND "${WAYLAND_SCANNER}" private-code "${xml}" "${name}.c"
            DEPENDS "${xml}")
        list(APPEND protocol_sources "${CMAKE_CURRENT_BINARY_DIR}/${name}.c"
             "${CMAKE_CURRENT_BINARY_DIR}/${name}-client.h")
    endforeach()
    add_executable(wl-dmabuf wl-dmabuf.c ${protocol_sources})
    target_include_directories(wl-dmabuf PRIVATE
        "${CMAKE_CURRENT_BINARY_DIR}"
        "${WAYLAND_INCLUDE_DIR}"
        "${LIBDRM_INCLUDE_DIR}/libdrm"
        "${CMAKE_CURRENT_SOURCE_DIR}/../nvhost-compat")
    target_compile_options(wl-dmabuf PRIVATE -Wall -Wextra)
    target_link_libraries(wl-dmabuf PRIVATE "${WAYLAND_CLIENT_LIBRARY}")
    target_link_options(wl-dmabuf PRIVATE
        "-Wl,-rpath-link,${CMAKE_BINARY_DIR}/sysroot")
    set_target_properties(wl-dmabuf PROPERTIES SKIP_BUILD_RPATH ON)
    # wl-egl: a Wayland GLES2 client, through the EGL proxy
    set(WAYLAND_EGL_LIBRARY "${CMAKE_BINARY_DIR}/sysroot/libwayland-egl.so.1"
        CACHE FILEPATH "The device's libwayland-egl.so.1")
    add_executable(wl-egl wl-egl.c
        "${CMAKE_CURRENT_BINARY_DIR}/xdg-shell.c"
        "${CMAKE_CURRENT_BINARY_DIR}/xdg-shell-client.h")
    target_include_directories(wl-egl PRIVATE
        "${CMAKE_CURRENT_BINARY_DIR}" "${WAYLAND_INCLUDE_DIR}"
        "${KHRONOS_INCLUDE_DIR}")
    target_compile_options(wl-egl PRIVATE -Wall -Wextra)
    target_link_libraries(wl-egl PRIVATE
        "${NVIDIA_LIB_DIR}/libEGL.so.1" "${NVIDIA_LIB_DIR}/libGLESv2.so.2"
        "${WAYLAND_CLIENT_LIBRARY}" "${WAYLAND_EGL_LIBRARY}")
    target_link_options(wl-egl PRIVATE
        "-Wl,-rpath-link,${NVIDIA_LIB_DIR}"
        "-Wl,-rpath-link,${CMAKE_BINARY_DIR}/sysroot")
    set_target_properties(wl-egl PROPERTIES SKIP_BUILD_RPATH ON)

    # libnvwsi's Wayland windows
    target_sources(nvwsi PRIVATE nvwsi-null/wayland.c
        "${CMAKE_CURRENT_BINARY_DIR}/linux-dmabuf-v1.c"
        "${CMAKE_CURRENT_BINARY_DIR}/linux-dmabuf-v1-client.h"
        "${CMAKE_CURRENT_BINARY_DIR}/linux-drm-syncobj-v1.c"
        "${CMAKE_CURRENT_BINARY_DIR}/linux-drm-syncobj-v1-client.h")
    target_include_directories(nvwsi PRIVATE
        "${CMAKE_CURRENT_BINARY_DIR}" "${WAYLAND_INCLUDE_DIR}"
        "${LIBDRM_INCLUDE_DIR}/libdrm")
    target_link_libraries(nvwsi PRIVATE "${WAYLAND_CLIENT_LIBRARY}")
    target_link_options(nvwsi PRIVATE "-Wl,-rpath-link,${CMAKE_BINARY_DIR}/sysroot")
endif()

# libnvhook.so emulates /dev/nvmap and /dev/nvhost-* for the blobs on Tegra
# DRM: crates/nvhook, built with cargo (just egl-deploy does), linked into the
# EGL proxy, which reinstalls its hooks after loading the NVIDIA libEGL.
set(NVHOOK_LIBRARY "" CACHE FILEPATH "libnvhook.so built from crates/nvhook")
if(NOT EXISTS "${NVHOOK_LIBRARY}")
    message(FATAL_ERROR "libnvhook.so not found, build crates/nvhook and set NVHOOK_LIBRARY")
endif()
target_link_libraries(egl_proxy PRIVATE "${NVHOOK_LIBRARY}")
# libnvwsi and its GBM backend use the emulated nvmap too
target_link_libraries(nvwsi PRIVATE "${NVHOOK_LIBRARY}")

# CPU bandwidth of Tegra DRM GEM mappings
add_executable(wcbench wcbench.c)
target_compile_options(wcbench PRIVATE -Wall -Wextra -O2)

# Times syncpoint increments by polling
add_executable(spoll spoll.c)
target_compile_options(spoll PRIVATE -Wall -Wextra -O2)
