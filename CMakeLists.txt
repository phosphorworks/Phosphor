# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.25)

project(Phosphor VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTOMOC ON)

find_program(CCACHE_PROGRAM ccache)
if(CCACHE_PROGRAM)
    set(CMAKE_CXX_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
    set(CMAKE_C_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
endif()

option(BUILD_TESTING "Build the Phosphor test suite" OFF)

set(QT_NO_PRIVATE_MODULE_WARNING ON)
find_package(Qt6 6.11.0 REQUIRED COMPONENTS Core Gui Network Qml ShaderTools)
if(NOT TARGET Qt6::GuiPrivate)
    find_package(Qt6GuiPrivate CONFIG REQUIRED)
endif()

find_package(Vulkan REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND_SERVER REQUIRED IMPORTED_TARGET wayland-server>=1.22)
pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client>=1.22)
pkg_check_modules(WAYLAND_PROTOCOLS REQUIRED wayland-protocols>=1.32)
pkg_check_modules(LIBDRM REQUIRED IMPORTED_TARGET libdrm>=2.4.100)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

pkg_get_variable(WAYLAND_PROTOCOLS_DATADIR wayland-protocols pkgdatadir)

add_compile_definitions(
    QT_NO_CAST_FROM_ASCII
    QT_NO_CAST_TO_ASCII
    QT_NO_CAST_FROM_BYTEARRAY
    QT_NO_KEYWORDS
)

include(cmake/PhosphorCompositorDependencies.cmake)
phosphor_compositor_add_phosphor_ipc()

set(PHOSPHOR_GENERATED_PROTOCOLS_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated-protocols")
file(MAKE_DIRECTORY "${PHOSPHOR_GENERATED_PROTOCOLS_DIR}")

function(phosphor_add_wayland_server_protocol target xml_rel_path base_name)
    set(xml_path "${WAYLAND_PROTOCOLS_DATADIR}/${xml_rel_path}")
    set(header_path "${PHOSPHOR_GENERATED_PROTOCOLS_DIR}/${base_name}-server-protocol.h")
    set(code_path "${PHOSPHOR_GENERATED_PROTOCOLS_DIR}/${base_name}-protocol.c")

    add_custom_command(
        OUTPUT "${header_path}"
        COMMAND "${WAYLAND_SCANNER}" server-header "${xml_path}" "${header_path}"
        DEPENDS "${xml_path}"
        COMMENT "Generating Wayland server header for ${base_name}"
        VERBATIM
    )
    add_custom_command(
        OUTPUT "${code_path}"
        COMMAND "${WAYLAND_SCANNER}" private-code "${xml_path}" "${code_path}"
        DEPENDS "${xml_path}"
        COMMENT "Generating Wayland protocol glue for ${base_name}"
        VERBATIM
    )
    target_sources(${target} PRIVATE "${header_path}" "${code_path}")
endfunction()

function(phosphor_add_wayland_client_protocol target xml_rel_path base_name generate_code)
    set(xml_path "${WAYLAND_PROTOCOLS_DATADIR}/${xml_rel_path}")
    set(header_path "${PHOSPHOR_GENERATED_PROTOCOLS_DIR}/${base_name}-client-protocol.h")

    add_custom_command(
        OUTPUT "${header_path}"
        COMMAND "${WAYLAND_SCANNER}" client-header "${xml_path}" "${header_path}"
        DEPENDS "${xml_path}"
        COMMENT "Generating Wayland client header for ${base_name}"
        VERBATIM
    )
    target_sources(${target} PRIVATE "${header_path}")

    if(generate_code)
        set(code_path "${PHOSPHOR_GENERATED_PROTOCOLS_DIR}/${base_name}-client-protocol.c")
        add_custom_command(
            OUTPUT "${code_path}"
            COMMAND "${WAYLAND_SCANNER}" private-code "${xml_path}" "${code_path}"
            DEPENDS "${xml_path}"
            COMMENT "Generating Wayland client protocol glue for ${base_name}"
            VERBATIM
        )
        target_sources(${target} PRIVATE "${code_path}")
    endif()
endfunction()

# phosphor_core deliberately does not link Qt6::Core so the Qt-free core
# boundary (workspace#32 rule 8) is enforced at compile time.
add_library(phosphor_core STATIC
    src/core/Handle.h
    src/core/SlotMap.h
    src/core/RectRegion.h
    src/core/FrameArena.h
    src/core/DamageRing.h
    src/core/FrameScheduler.h
    src/core/Scene.h
    src/core/scene.cpp
    src/core/SurfaceState.h
    src/core/CommitQueue.h
    src/core/commitqueue.cpp
    src/core/Visibility.h
    src/core/visibility.cpp
    src/core/FramePlan.h
    src/core/frameplan.cpp
    src/core/Compositor.h
    src/core/compositor.cpp
    src/backend/DmabufTypes.h
    src/backend/IBackend.h
    src/backend/HeadlessBackend.h
    src/backend/headlessbackend.cpp
    src/wayland/Display.h
    src/wayland/display.cpp
    src/wayland/WlCompositor.h
    src/wayland/wlcompositor.cpp
    src/wayland/WlSubcompositor.h
    src/wayland/wlsubcompositor.cpp
    src/wayland/WlShm.h
    src/wayland/wlshm.cpp
    src/wayland/WlOutput.h
    src/wayland/wloutput.cpp
    src/wayland/XdgShell.h
    src/wayland/xdgshell.cpp
)

phosphor_add_wayland_server_protocol(phosphor_core "stable/xdg-shell/xdg-shell.xml" "xdg-shell")
phosphor_add_wayland_server_protocol(phosphor_core "unstable/xdg-output/xdg-output-unstable-v1.xml" "xdg-output-unstable-v1")

target_include_directories(phosphor_core
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${PHOSPHOR_GENERATED_PROTOCOLS_DIR}"
)

target_link_libraries(phosphor_core
    PUBLIC
        PkgConfig::WAYLAND_SERVER
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(phosphor_core PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type>
    )
endif()

# Nested Wayland client backend (Qt-free, links wayland-client, Phases 3a & 3b).
# Reuses xdg-shell-protocol.c from phosphor_core to avoid duplicate interface symbols.
add_library(phosphor_wayland_backend STATIC
    src/backend/WaylandBackend.h
    src/backend/waylandbackend.cpp
)

phosphor_add_wayland_client_protocol(phosphor_wayland_backend "stable/xdg-shell/xdg-shell.xml" "xdg-shell" OFF)
phosphor_add_wayland_client_protocol(phosphor_wayland_backend "unstable/xdg-decoration/xdg-decoration-unstable-v1.xml" "xdg-decoration-unstable-v1" ON)
phosphor_add_wayland_client_protocol(phosphor_wayland_backend "stable/presentation-time/presentation-time.xml" "presentation-time" ON)
phosphor_add_wayland_client_protocol(phosphor_wayland_backend "staging/fractional-scale/fractional-scale-v1.xml" "fractional-scale-v1" ON)
phosphor_add_wayland_client_protocol(phosphor_wayland_backend "stable/viewporter/viewporter.xml" "viewporter" ON)
if(EXISTS "${WAYLAND_PROTOCOLS_DATADIR}/stable/linux-dmabuf/linux-dmabuf-v1.xml")
    set(PHOSPHOR_LINUX_DMABUF_REL_XML "stable/linux-dmabuf/linux-dmabuf-v1.xml")
else()
    set(PHOSPHOR_LINUX_DMABUF_REL_XML "unstable/linux-dmabuf/linux-dmabuf-unstable-v1.xml")
endif()
set(PHOSPHOR_LINUX_DMABUF_XML "${WAYLAND_PROTOCOLS_DATADIR}/${PHOSPHOR_LINUX_DMABUF_REL_XML}")
phosphor_add_wayland_client_protocol(phosphor_wayland_backend "${PHOSPHOR_LINUX_DMABUF_REL_XML}" "linux-dmabuf-v1" ON)

set(PHOSPHOR_LINUX_DRM_SYNCOBJ_XML "${WAYLAND_PROTOCOLS_DATADIR}/staging/linux-drm-syncobj/linux-drm-syncobj-v1.xml")
if(EXISTS "${PHOSPHOR_LINUX_DRM_SYNCOBJ_XML}")
    phosphor_add_wayland_client_protocol(phosphor_wayland_backend "staging/linux-drm-syncobj/linux-drm-syncobj-v1.xml" "linux-drm-syncobj-v1" ON)
    target_compile_definitions(phosphor_wayland_backend PUBLIC PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ=1)
endif()

target_link_libraries(phosphor_wayland_backend
    PUBLIC
        phosphor_core
        PkgConfig::WAYLAND_CLIENT
        PkgConfig::LIBDRM
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(phosphor_wayland_backend PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type>
    )
endif()

# Static `phosphor` QPA platform plugin (workspace#32 section 9).
add_library(phosphor_qpa STATIC
    src/qpa/PhosphorPlatformIntegration.h
    src/qpa/phosphorplatformintegration.cpp
)

target_compile_definitions(phosphor_qpa PRIVATE QT_STATICPLUGIN)

target_link_libraries(phosphor_qpa
    PUBLIC
        phosphor_core
        Qt6::Core
        Qt6::Gui
        Qt6::GuiPrivate
        Vulkan::Headers
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(phosphor_qpa PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()

# QRhi + Vulkan device, render target pool, headless/dmabuf swapchains, and minimal renderer.
add_library(phosphor_gpu STATIC
    src/gpu/GpuDevice.h
    src/gpu/gpudevice.cpp
    src/gpu/RenderTargetPool.h
    src/gpu/rendertargetpool.cpp
    src/gpu/HeadlessSwapchain.h
    src/gpu/headlessswapchain.cpp
    src/gpu/DmabufSwapchain.h
    src/gpu/dmabufswapchain.cpp
    src/gpu/Renderer.h
    src/gpu/renderer.cpp
)

qt6_add_shaders(phosphor_gpu "phosphor_gpu_shaders"
    PREFIX "/phosphor/shaders"
    BASE "src/gpu/shaders"
    FILES
        src/gpu/shaders/quad.vert
        src/gpu/shaders/quad.frag
        src/gpu/shaders/solid.vert
        src/gpu/shaders/solid.frag
)

target_link_libraries(phosphor_gpu
    PUBLIC
        phosphor_core
        Qt6::Core
        Qt6::Gui
        Qt6::GuiPrivate
        Vulkan::Headers
        PkgConfig::LIBDRM
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(phosphor_gpu PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()

# Test-only IPC target bridge (only registered when --test-mode is active).
add_library(phosphor_ipc_targets STATIC
    src/ipc/TestIpcTarget.h
    src/ipc/testipctarget.cpp
)

target_link_libraries(phosphor_ipc_targets
    PUBLIC
        phosphor_gpu
        PhosphorIpc::PhosphorIpc
        Qt6::Core
        Qt6::Gui
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(phosphor_ipc_targets PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()

add_executable(phosphor
    src/main.cpp
)

target_link_libraries(phosphor
    PRIVATE
        phosphor_core
        phosphor_wayland_backend
        phosphor_qpa
        phosphor_gpu
        phosphor_ipc_targets
        PhosphorIpc::PhosphorIpc
        Qt6::Core
        Qt6::Gui
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(phosphor PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()

add_executable(phosphorctl
    src/ctl/main.cpp
)

target_link_libraries(phosphorctl
    PRIVATE
        PhosphorIpc::PhosphorIpc
        PhosphorIpc::PhosphorIpcCli
        Qt6::Core
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(phosphorctl PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()

include(GNUInstallDirs)
if(PHOSPHOR_COMPOSITOR_EMBEDDED_IPC)
    set(PHOSPHOR_EMBED_APP "phosphor")
    phosphor_embedded_dirs(LIBDIR PHOSPHOR_PRIVATE_LIBDIR)
    if(IS_ABSOLUTE "${PHOSPHOR_PRIVATE_LIBDIR}")
        set(_phosphor_private_libdir_full "${PHOSPHOR_PRIVATE_LIBDIR}")
    else()
        set(_phosphor_private_libdir_full "${CMAKE_INSTALL_PREFIX}/${PHOSPHOR_PRIVATE_LIBDIR}")
    endif()
    file(RELATIVE_PATH _phosphor_rpath "${CMAKE_INSTALL_FULL_BINDIR}" "${_phosphor_private_libdir_full}")
    set_target_properties(phosphor phosphorctl PROPERTIES
        INSTALL_RPATH "$ORIGIN/${_phosphor_rpath}"
    )
    phosphor_install_embedded(FOR phosphor phosphorctl)
endif()
install(TARGETS phosphor phosphorctl RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

if(BUILD_TESTING)
    enable_testing()
    add_subdirectory(tests)
endif()
