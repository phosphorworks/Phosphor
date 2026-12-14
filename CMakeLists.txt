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

find_package(Qt6 6.11.0 REQUIRED COMPONENTS Core)
find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND_SERVER REQUIRED IMPORTED_TARGET wayland-server>=1.22)
pkg_check_modules(WAYLAND_PROTOCOLS REQUIRED wayland-protocols>=1.32)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

pkg_get_variable(WAYLAND_PROTOCOLS_DATADIR wayland-protocols pkgdatadir)

add_compile_definitions(
    QT_NO_CAST_FROM_ASCII
    QT_NO_CAST_TO_ASCII
    QT_NO_CAST_FROM_BYTEARRAY
    QT_NO_KEYWORDS
)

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

# phosphor_core deliberately does not link Qt6::Core so the Qt-free core
# boundary (workspace#32 rule 8) is enforced at compile time.
add_library(phosphor_core STATIC
    src/core/Handle.h
    src/core/SlotMap.h
    src/core/RectRegion.h
    src/core/FrameArena.h
    src/core/Scene.h
    src/core/scene.cpp
    src/core/SurfaceState.h
    src/core/CommitQueue.h
    src/core/commitqueue.cpp
    src/core/Compositor.h
    src/core/compositor.cpp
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

add_executable(phosphor
    src/main.cpp
)

target_link_libraries(phosphor
    PRIVATE
        phosphor_core
        Qt6::Core
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(phosphor PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()

include(GNUInstallDirs)
install(TARGETS phosphor RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

if(BUILD_TESTING)
    enable_testing()
    add_subdirectory(tests)
endif()
