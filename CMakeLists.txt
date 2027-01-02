# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.25)

project(Phosphor VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

find_program(CCACHE_PROGRAM ccache)
if(CCACHE_PROGRAM)
    set(CMAKE_CXX_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
    set(CMAKE_C_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
endif()

set(QT_MIN_VERSION "6.11.0")
set(KF_MIN_VERSION "6.26.0")

if(PROJECT_IS_TOP_LEVEL)
    find_package(ECM ${KF_MIN_VERSION} REQUIRED NO_MODULE)
    list(APPEND CMAKE_MODULE_PATH ${ECM_MODULE_PATH})
    set(QT_MAJOR_VERSION 6)
    option(BUILD_TESTING "Build the Phosphor test suite" OFF)
    include(KDEInstallDirs)
    include(KDECMakeSettings)
    include(FeatureSummary)
else()
    option(BUILD_TESTING "Build the Phosphor test suite" OFF)
endif()

set(QT_NO_PRIVATE_MODULE_WARNING ON)
find_package(Qt6 ${QT_MIN_VERSION} REQUIRED COMPONENTS
    Concurrent
    Core
    DBus
    Gui
    Network
    Qml
    Quick
    QuickControls2
    ShaderTools
    Svg
    WaylandClient
    Widgets
)
foreach(_phosphor_private GuiPrivate ShaderToolsPrivate WaylandClientPrivate)
    if(NOT TARGET Qt6::${_phosphor_private})
        find_package(Qt6${_phosphor_private} CONFIG REQUIRED)
    endif()
endforeach()

find_package(Vulkan REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND_SERVER REQUIRED IMPORTED_TARGET wayland-server>=1.22)
pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client>=1.22)
pkg_check_modules(WAYLAND_PROTOCOLS REQUIRED wayland-protocols>=1.37)
pkg_check_modules(LIBDRM REQUIRED IMPORTED_TARGET libdrm>=2.4.100)
pkg_check_modules(LIBUDEV REQUIRED IMPORTED_TARGET libudev)
pkg_check_modules(LIBINPUT REQUIRED IMPORTED_TARGET libinput)
pkg_check_modules(LIBSEAT REQUIRED IMPORTED_TARGET libseat)
pkg_check_modules(XKBCOMMON REQUIRED IMPORTED_TARGET xkbcommon>=1.5.0)
pkg_check_modules(XCB REQUIRED IMPORTED_TARGET xcb xcb-composite xcb-icccm xcb-sync xcb-xfixes)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

pkg_get_variable(WAYLAND_PROTOCOLS_DATADIR wayland-protocols pkgdatadir)

add_compile_definitions(
    QT_NO_CAST_FROM_ASCII
    QT_NO_CAST_TO_ASCII
    QT_NO_CAST_FROM_BYTEARRAY
    QT_NO_KEYWORDS
)

option(PHOSPHOR_TRACY "Enable opt-in Tracy CPU and Vulkan GPU frame profiling" OFF)
option(PHOSPHOR_TRACY_ON_DEMAND "Buffer Tracy profiling events only while a profiler client is connected" ON)
option(PHOSPHOR_BUILD_BENCHMARKS "Build standalone headless Phosphor frame benchmark targets" OFF)

include(cmake/PhosphorCompositorDependencies.cmake)
phosphor_compositor_fetch_dependency(phosphor-shader-packs)
include("${phosphor-shader-packs_SOURCE_DIR}/cmake/PhosphorShaderPacks.cmake")
phosphor_compositor_fetch_dependency(branding)
if(EXISTS "${branding_SOURCE_DIR}/cmake/PhosphorBranding.cmake")
    include("${branding_SOURCE_DIR}/cmake/PhosphorBranding.cmake")
endif()
if(IS_DIRECTORY "${branding_SOURCE_DIR}/cursors")
    set(PHOSPHOR_BRAND_CURSORS_DIR "${branding_SOURCE_DIR}/cursors")
endif()
phosphor_compositor_add_phosphor_libs()
phosphor_compositor_add_phosphor_engine_libs()
phosphor_compositor_add_phosphor_mode_scrolling()
phosphor_compositor_add_phosphor_mode_tiling()
phosphor_compositor_add_phosphor_components()
if(PHOSPHOR_TRACY)
    phosphor_compositor_add_tracy()
endif()

set(PHOSPHOR_GENERATED_PROTOCOLS_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated-protocols")
file(MAKE_DIRECTORY "${PHOSPHOR_GENERATED_PROTOCOLS_DIR}")

function(phosphor_add_wayland_server_protocol_file target xml_path base_name)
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

function(phosphor_add_wayland_server_protocol target xml_rel_path base_name)
    phosphor_add_wayland_server_protocol_file(${target} "${WAYLAND_PROTOCOLS_DATADIR}/${xml_rel_path}" "${base_name}")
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

# What the compositor and the module of the settings program share: the words of the input and workspace
# settings, without Qt, and the checks of config.json. The module is a plugin, so both are position independent. They need no other part of the
# compositor and no part of the settings program.
add_library(phosphor_input_words STATIC
    src/core/BindActions.h
    src/core/bindactions.cpp
    src/core/InputWords.h
    src/core/inputwords.cpp
    src/core/WorkspaceConfig.h
)
target_include_directories(phosphor_input_words PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(phosphor_input_words PUBLIC PkgConfig::XKBCOMMON)

add_library(phosphor_config_checks STATIC
    src/backend/VrrMode.h
    src/config/ConfigKeys.h
    src/config/configkeys.cpp
    src/config/PluginsConfig.h
)
target_link_libraries(phosphor_config_checks
    PUBLIC
        phosphor_input_words
        Qt6::Core
    PRIVATE
        Qt6::Gui
)

set_target_properties(phosphor_input_words phosphor_config_checks PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    foreach(_phosphor_checks_target IN ITEMS phosphor_input_words phosphor_config_checks)
        target_compile_options(${_phosphor_checks_target} PRIVATE
            -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
        )
    endforeach()
endif()

# phosphor_core deliberately does not link Qt6::Core so the Qt-free core
# boundary (workspace#32 rule 8) is enforced at compile time.
add_library(phosphor_core STATIC
    src/core/AccessibilityState.h
    src/core/Handle.h
    src/core/SlotMap.h
    src/core/RectRegion.h
    src/core/ColorState.h
    src/core/colorstate.cpp
    src/core/FrameArena.h
    src/core/Trace.h
    src/core/DamageRing.h
    src/core/DecorationStyle.h
    src/core/Effects.h
    src/core/OverviewLayout.h
    src/core/effects.cpp
    src/core/overviewlayout.cpp
    src/core/PopupPlacement.h
    src/core/popupplacement.cpp
    src/core/FrameScheduler.h
    src/core/Scene.h
    src/core/scene.cpp
    src/core/SurfaceState.h
    src/core/CommitQueue.h
    src/core/commitqueue.cpp
    src/core/Visibility.h
    src/core/visibility.cpp
    src/core/FramePlan.h
    src/core/ShaderParamBlock.h
    src/core/frameplan.cpp
    src/core/GlobalShortcuts.h
    src/core/globalshortcuts.cpp
    src/core/Input.h
    src/core/CursorTheme.h
    src/core/cursortheme.cpp
    src/core/input.cpp
    src/core/LayoutTransaction.h
    src/core/layouttransaction.cpp
    src/core/OutputChange.h
    src/core/OutputConfigStore.h
    src/core/outputconfigstore.cpp
    src/core/SessionStore.h
    src/core/sessionstore.cpp
    src/core/Compositor.h
    src/core/compositor.cpp
    src/core/compositor_effects.cpp
    src/core/compositor_outputs.cpp
    src/core/compositor_overview.cpp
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
    src/wayland/WlSeat.h
    src/wayland/wlseat.cpp
    src/wayland/TextInputMethod.h
    src/wayland/textinputmethod.cpp
    src/wayland/WlPointerGestures.h
    src/wayland/wlpointergestures.cpp
    src/wayland/WlTabletV2.h
    src/wayland/wltabletv2.cpp
    src/wayland/WlDmabuf.h
    src/wayland/wldmabuf.cpp
    src/wayland/WlSyncObj.h
    src/wayland/wlsyncobj.cpp
    src/wayland/WlFifo.h
    src/wayland/wlfifo.cpp
    src/wayland/WlCommitTiming.h
    src/wayland/wlcommittiming.cpp
    src/wayland/WlPresentation.h
    src/wayland/wlpresentation.cpp
    src/wayland/WlAlphaModifier.h
    src/wayland/wlalphamodifier.cpp
    src/wayland/WlViewporter.h
    src/wayland/wlviewporter.cpp
    src/wayland/WlFractionalScale.h
    src/wayland/wlfractionalscale.cpp
    src/wayland/WlSinglePixelBuffer.h
    src/wayland/wlsinglepixelbuffer.cpp
    src/wayland/WlContentType.h
    src/wayland/wlcontenttype.cpp
    src/wayland/ExtBackgroundEffect.h
    src/wayland/extbackgroundeffect.cpp
    src/wayland/ExtImageCopyCapture.h
    src/wayland/extimagecopycapture.cpp
    src/wayland/WpColorManagement.h
    src/wayland/wpcolormanagement.cpp
    src/wayland/WpColorRepresentation.h
    src/wayland/wpcolorrepresentation.cpp
    src/wayland/WpPointerWarp.h
    src/wayland/wppointerwarp.cpp
    src/wayland/WpTearingControl.h
    src/wayland/wptearingcontrol.cpp
    src/wayland/WlSecurityContext.h
    src/wayland/wlsecuritycontext.cpp
    src/wayland/ExtIdle.h
    src/wayland/extidle.cpp
    src/wayland/WlrLayerShell.h
    src/wayland/wlrlayershell.cpp
    src/wayland/ExtSessionLock.h
    src/wayland/extsessionlock.cpp
    src/wayland/WlDataDevice.h
    src/wayland/wldatadevice.cpp
    src/wayland/ForeignToplevel.h
    src/wayland/foreigntoplevel.cpp
    src/wayland/ExtWorkspace.h
    src/wayland/extworkspace.cpp
    src/wayland/WlrOutputManagement.h
    src/wayland/wlroutputmanagement.cpp
    src/wayland/WlrOutputPower.h
    src/wayland/wlroutputpower.cpp
    src/wayland/WlrGammaControl.h
    src/wayland/wlrgammacontrol.cpp
    src/wayland/XdgShell.h
    src/wayland/xdgshell.cpp
    src/wayland/XdgActivation.h
    src/wayland/xdgactivation.cpp
    src/wayland/XdgDecoration.h
    src/wayland/xdgdecoration.cpp
    src/wayland/XdgDialog.h
    src/wayland/xdgdialog.cpp
    src/wayland/XdgToplevelIcon.h
    src/wayland/xdgtoplevelicon.cpp
    src/wayland/XdgToplevelTag.h
    src/wayland/xdgtopleveltag.cpp
    src/wayland/XdgSessionManagement.h
    src/wayland/xdgsessionmanagement.cpp
    src/wayland/XdgSystemBell.h
    src/wayland/xdgsystembell.cpp
    src/wayland/XdgForeign.h
    src/wayland/xdgforeign.cpp
    src/wayland/XwaylandShell.h
    src/wayland/xwaylandshell.cpp
)

phosphor_add_wayland_server_protocol(phosphor_core "stable/xdg-shell/xdg-shell.xml" "xdg-shell")
phosphor_add_wayland_server_protocol(phosphor_core "stable/viewporter/viewporter.xml" "viewporter")
phosphor_add_wayland_server_protocol(phosphor_core "staging/fractional-scale/fractional-scale-v1.xml" "fractional-scale-v1")
phosphor_add_wayland_server_protocol(phosphor_core "staging/single-pixel-buffer/single-pixel-buffer-v1.xml" "single-pixel-buffer-v1")
phosphor_add_wayland_server_protocol(phosphor_core "staging/content-type/content-type-v1.xml" "content-type-v1")
phosphor_add_wayland_server_protocol(phosphor_core "staging/security-context/security-context-v1.xml" "security-context-v1")
phosphor_add_wayland_server_protocol(phosphor_core "staging/ext-idle-notify/ext-idle-notify-v1.xml" "ext-idle-notify-v1")
phosphor_add_wayland_server_protocol(phosphor_core "unstable/idle-inhibit/idle-inhibit-unstable-v1.xml" "idle-inhibit-unstable-v1")
phosphor_add_wayland_server_protocol(phosphor_core "staging/ext-session-lock/ext-session-lock-v1.xml" "ext-session-lock-v1")
phosphor_add_wayland_server_protocol(phosphor_core "unstable/xdg-decoration/xdg-decoration-unstable-v1.xml" "xdg-decoration-unstable-v1")
phosphor_add_wayland_server_protocol_file(phosphor_core "${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-layer-shell-unstable-v1.xml" "wlr-layer-shell-unstable-v1")
phosphor_add_wayland_server_protocol(phosphor_core "unstable/primary-selection/primary-selection-unstable-v1.xml" "primary-selection-unstable-v1")
phosphor_add_wayland_server_protocol(phosphor_core "staging/xdg-toplevel-drag/xdg-toplevel-drag-v1.xml" "xdg-toplevel-drag-v1")
phosphor_add_wayland_server_protocol(phosphor_core "staging/ext-foreign-toplevel-list/ext-foreign-toplevel-list-v1.xml" "ext-foreign-toplevel-list-v1")
phosphor_add_wayland_server_protocol_file(phosphor_core "${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-data-control-unstable-v1.xml" "wlr-data-control-unstable-v1")
phosphor_add_wayland_server_protocol_file(phosphor_core "${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-foreign-toplevel-management-unstable-v1.xml" "wlr-foreign-toplevel-management-unstable-v1")
phosphor_add_wayland_server_protocol_file(phosphor_core "${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-output-management-unstable-v1.xml" "wlr-output-management-unstable-v1")
phosphor_add_wayland_server_protocol_file(phosphor_core "${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-output-power-management-unstable-v1.xml" "wlr-output-power-management-unstable-v1")
phosphor_add_wayland_server_protocol_file(phosphor_core "${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-gamma-control-unstable-v1.xml" "wlr-gamma-control-unstable-v1")
phosphor_add_wayland_server_protocol(phosphor_core "staging/xdg-activation/xdg-activation-v1.xml" "xdg-activation-v1")
phosphor_add_wayland_server_protocol(phosphor_core "staging/xdg-dialog/xdg-dialog-v1.xml" "xdg-dialog-v1")
phosphor_add_wayland_server_protocol(phosphor_core "staging/xdg-toplevel-icon/xdg-toplevel-icon-v1.xml" "xdg-toplevel-icon-v1")
phosphor_add_wayland_server_protocol(phosphor_core "unstable/xdg-foreign/xdg-foreign-unstable-v2.xml" "xdg-foreign-unstable-v2")
phosphor_add_wayland_server_protocol(phosphor_core "staging/xwayland-shell/xwayland-shell-v1.xml" "xwayland-shell-v1")
phosphor_add_wayland_server_protocol(phosphor_core "unstable/xdg-output/xdg-output-unstable-v1.xml" "xdg-output-unstable-v1")
if(EXISTS "${WAYLAND_PROTOCOLS_DATADIR}/stable/tablet/tablet-v2.xml")
    phosphor_add_wayland_server_protocol(phosphor_core "stable/tablet/tablet-v2.xml" "tablet-v2")
else()
    phosphor_add_wayland_server_protocol(phosphor_core "unstable/tablet/tablet-unstable-v2.xml" "tablet-v2")
endif()
phosphor_add_wayland_server_protocol(phosphor_core "staging/cursor-shape/cursor-shape-v1.xml" "cursor-shape-v1")
phosphor_add_wayland_server_protocol(phosphor_core "unstable/keyboard-shortcuts-inhibit/keyboard-shortcuts-inhibit-unstable-v1.xml" "keyboard-shortcuts-inhibit-unstable-v1")
phosphor_add_wayland_server_protocol(phosphor_core "unstable/pointer-constraints/pointer-constraints-unstable-v1.xml" "pointer-constraints-unstable-v1")
phosphor_add_wayland_server_protocol(phosphor_core "unstable/pointer-gestures/pointer-gestures-unstable-v1.xml" "pointer-gestures-unstable-v1")
phosphor_add_wayland_server_protocol(phosphor_core "unstable/relative-pointer/relative-pointer-unstable-v1.xml" "relative-pointer-unstable-v1")
phosphor_add_wayland_server_protocol_file(phosphor_core "${CMAKE_CURRENT_SOURCE_DIR}/protocols/virtual-keyboard-unstable-v1.xml" "virtual-keyboard-unstable-v1")
phosphor_add_wayland_server_protocol_file(phosphor_core "${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-virtual-pointer-unstable-v1.xml" "wlr-virtual-pointer-unstable-v1")
phosphor_add_wayland_server_protocol(phosphor_core "unstable/text-input/text-input-unstable-v3.xml" "text-input-unstable-v3")
phosphor_add_wayland_server_protocol_file(phosphor_core "${CMAKE_CURRENT_SOURCE_DIR}/protocols/input-method-unstable-v2.xml" "input-method-unstable-v2")
phosphor_add_wayland_server_protocol(phosphor_core "stable/presentation-time/presentation-time.xml" "presentation-time")
if(EXISTS "${WAYLAND_PROTOCOLS_DATADIR}/stable/linux-dmabuf/linux-dmabuf-v1.xml")
    set(PHOSPHOR_LINUX_DMABUF_REL_XML "stable/linux-dmabuf/linux-dmabuf-v1.xml")
else()
    set(PHOSPHOR_LINUX_DMABUF_REL_XML "unstable/linux-dmabuf/linux-dmabuf-unstable-v1.xml")
endif()
set(PHOSPHOR_LINUX_DMABUF_XML "${WAYLAND_PROTOCOLS_DATADIR}/${PHOSPHOR_LINUX_DMABUF_REL_XML}")
phosphor_add_wayland_server_protocol(phosphor_core "${PHOSPHOR_LINUX_DMABUF_REL_XML}" "linux-dmabuf-v1")

set(PHOSPHOR_LINUX_DRM_SYNCOBJ_XML "${WAYLAND_PROTOCOLS_DATADIR}/staging/linux-drm-syncobj/linux-drm-syncobj-v1.xml")
if(EXISTS "${PHOSPHOR_LINUX_DRM_SYNCOBJ_XML}")
    phosphor_add_wayland_server_protocol(phosphor_core "staging/linux-drm-syncobj/linux-drm-syncobj-v1.xml" "linux-drm-syncobj-v1")
    target_compile_definitions(phosphor_core PUBLIC PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ=1)
endif()

set(PHOSPHOR_FIFO_V1_XML "${WAYLAND_PROTOCOLS_DATADIR}/staging/fifo/fifo-v1.xml")
if(EXISTS "${PHOSPHOR_FIFO_V1_XML}")
    phosphor_add_wayland_server_protocol(phosphor_core "staging/fifo/fifo-v1.xml" "fifo-v1")
    target_compile_definitions(phosphor_core PUBLIC PHOSPHOR_HAVE_FIFO_V1=1)
endif()

set(PHOSPHOR_COMMIT_TIMING_V1_XML "${WAYLAND_PROTOCOLS_DATADIR}/staging/commit-timing/commit-timing-v1.xml")
if(EXISTS "${PHOSPHOR_COMMIT_TIMING_V1_XML}")
    phosphor_add_wayland_server_protocol(phosphor_core "staging/commit-timing/commit-timing-v1.xml" "commit-timing-v1")
    target_compile_definitions(phosphor_core PUBLIC PHOSPHOR_HAVE_COMMIT_TIMING_V1=1)
endif()

set(PHOSPHOR_ALPHA_MODIFIER_V1_XML "${WAYLAND_PROTOCOLS_DATADIR}/staging/alpha-modifier/alpha-modifier-v1.xml")
if(EXISTS "${PHOSPHOR_ALPHA_MODIFIER_V1_XML}")
    phosphor_add_wayland_server_protocol(phosphor_core "staging/alpha-modifier/alpha-modifier-v1.xml" "alpha-modifier-v1")
    target_compile_definitions(phosphor_core PUBLIC PHOSPHOR_HAVE_ALPHA_MODIFIER_V1=1)
endif()

set(PHOSPHOR_EXT_BACKGROUND_EFFECT_V1_XML "${WAYLAND_PROTOCOLS_DATADIR}/staging/ext-background-effect/ext-background-effect-v1.xml")
if(EXISTS "${PHOSPHOR_EXT_BACKGROUND_EFFECT_V1_XML}")
    phosphor_add_wayland_server_protocol(phosphor_core "staging/ext-background-effect/ext-background-effect-v1.xml" "ext-background-effect-v1")
    target_compile_definitions(phosphor_core PUBLIC PHOSPHOR_HAVE_EXT_BACKGROUND_EFFECT=1)
endif()

set(PHOSPHOR_EXT_DATA_CONTROL_V1_XML "${WAYLAND_PROTOCOLS_DATADIR}/staging/ext-data-control/ext-data-control-v1.xml")
if(EXISTS "${PHOSPHOR_EXT_DATA_CONTROL_V1_XML}")
    phosphor_add_wayland_server_protocol(phosphor_core "staging/ext-data-control/ext-data-control-v1.xml" "ext-data-control-v1")
    target_compile_definitions(phosphor_core PUBLIC PHOSPHOR_HAVE_EXT_DATA_CONTROL=1)
endif()

set(PHOSPHOR_EXT_WORKSPACE_V1_XML "${WAYLAND_PROTOCOLS_DATADIR}/staging/ext-workspace/ext-workspace-v1.xml")
if(EXISTS "${PHOSPHOR_EXT_WORKSPACE_V1_XML}")
    phosphor_add_wayland_server_protocol(phosphor_core "staging/ext-workspace/ext-workspace-v1.xml" "ext-workspace-v1")
    target_compile_definitions(phosphor_core PUBLIC PHOSPHOR_HAVE_EXT_WORKSPACE=1)
endif()

set(PHOSPHOR_TEARING_CONTROL_V1_XML "${WAYLAND_PROTOCOLS_DATADIR}/staging/tearing-control/tearing-control-v1.xml")
if(EXISTS "${PHOSPHOR_TEARING_CONTROL_V1_XML}")
    phosphor_add_wayland_server_protocol(phosphor_core "staging/tearing-control/tearing-control-v1.xml" "tearing-control-v1")
    target_compile_definitions(phosphor_core PUBLIC PHOSPHOR_HAVE_TEARING_CONTROL=1)
endif()

set(PHOSPHOR_COLOR_MANAGEMENT_V1_XML "${WAYLAND_PROTOCOLS_DATADIR}/staging/color-management/color-management-v1.xml")
if(EXISTS "${PHOSPHOR_COLOR_MANAGEMENT_V1_XML}")
    phosphor_add_wayland_server_protocol(phosphor_core "staging/color-management/color-management-v1.xml" "color-management-v1")
    target_compile_definitions(phosphor_core PUBLIC PHOSPHOR_HAVE_COLOR_MANAGEMENT=1)
endif()

set(PHOSPHOR_COLOR_REPRESENTATION_V1_XML "${WAYLAND_PROTOCOLS_DATADIR}/staging/color-representation/color-representation-v1.xml")
if(EXISTS "${PHOSPHOR_COLOR_REPRESENTATION_V1_XML}")
    phosphor_add_wayland_server_protocol(phosphor_core "staging/color-representation/color-representation-v1.xml" "color-representation-v1")
    target_compile_definitions(phosphor_core PUBLIC PHOSPHOR_HAVE_COLOR_REPRESENTATION=1)
endif()

set(PHOSPHOR_EXT_IMAGE_CAPTURE_SOURCE_V1_XML "${WAYLAND_PROTOCOLS_DATADIR}/staging/ext-image-capture-source/ext-image-capture-source-v1.xml")
set(PHOSPHOR_EXT_IMAGE_COPY_CAPTURE_V1_XML "${WAYLAND_PROTOCOLS_DATADIR}/staging/ext-image-copy-capture/ext-image-copy-capture-v1.xml")
if(EXISTS "${PHOSPHOR_EXT_IMAGE_CAPTURE_SOURCE_V1_XML}" AND EXISTS "${PHOSPHOR_EXT_IMAGE_COPY_CAPTURE_V1_XML}")
    phosphor_add_wayland_server_protocol(phosphor_core "staging/ext-image-capture-source/ext-image-capture-source-v1.xml" "ext-image-capture-source-v1")
    phosphor_add_wayland_server_protocol(phosphor_core "staging/ext-image-copy-capture/ext-image-copy-capture-v1.xml" "ext-image-copy-capture-v1")
    target_compile_definitions(phosphor_core PUBLIC PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE=1)
endif()

set(PHOSPHOR_XDG_TOPLEVEL_TAG_V1_XML "${WAYLAND_PROTOCOLS_DATADIR}/staging/xdg-toplevel-tag/xdg-toplevel-tag-v1.xml")
if(EXISTS "${PHOSPHOR_XDG_TOPLEVEL_TAG_V1_XML}")
    phosphor_add_wayland_server_protocol(phosphor_core "staging/xdg-toplevel-tag/xdg-toplevel-tag-v1.xml" "xdg-toplevel-tag-v1")
    target_compile_definitions(phosphor_core PUBLIC PHOSPHOR_HAVE_XDG_TOPLEVEL_TAG=1)
endif()

set(PHOSPHOR_XDG_SESSION_MANAGEMENT_V1_XML "${WAYLAND_PROTOCOLS_DATADIR}/staging/xdg-session-management/xdg-session-management-v1.xml")
if(EXISTS "${PHOSPHOR_XDG_SESSION_MANAGEMENT_V1_XML}")
    phosphor_add_wayland_server_protocol(phosphor_core "staging/xdg-session-management/xdg-session-management-v1.xml" "xdg-session-management-v1")
    target_compile_definitions(phosphor_core PUBLIC PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT=1)
endif()

set(PHOSPHOR_POINTER_WARP_V1_XML "${WAYLAND_PROTOCOLS_DATADIR}/staging/pointer-warp/pointer-warp-v1.xml")
if(EXISTS "${PHOSPHOR_POINTER_WARP_V1_XML}")
    phosphor_add_wayland_server_protocol(phosphor_core "staging/pointer-warp/pointer-warp-v1.xml" "pointer-warp-v1")
    target_compile_definitions(phosphor_core PUBLIC PHOSPHOR_HAVE_WP_POINTER_WARP=1)
endif()

set(PHOSPHOR_XDG_SYSTEM_BELL_V1_XML "${WAYLAND_PROTOCOLS_DATADIR}/staging/xdg-system-bell/xdg-system-bell-v1.xml")
if(EXISTS "${PHOSPHOR_XDG_SYSTEM_BELL_V1_XML}")
    phosphor_add_wayland_server_protocol(phosphor_core "staging/xdg-system-bell/xdg-system-bell-v1.xml" "xdg-system-bell-v1")
    target_compile_definitions(phosphor_core PUBLIC PHOSPHOR_HAVE_XDG_SYSTEM_BELL=1)
endif()

target_include_directories(phosphor_core
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${PHOSPHOR_GENERATED_PROTOCOLS_DIR}"
)

target_link_libraries(phosphor_core
    PUBLIC
        phosphor_input_words
        PkgConfig::WAYLAND_SERVER
        PkgConfig::XKBCOMMON
        PkgConfig::LIBDRM
)
if(PHOSPHOR_TRACY)
    target_link_libraries(phosphor_core PUBLIC Tracy::TracyClient)
    target_compile_definitions(phosphor_core PUBLIC PHOSPHOR_TRACY_ENABLED=1)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(phosphor_core PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type>
    )
endif()

# Nested Wayland client backend (Qt-free, links wayland-client, Phases 3a, 3b & 4).
# Reuses protocol glue from phosphor_core for shared protocols to avoid duplicate interface symbols.
add_library(phosphor_wayland_backend STATIC
    src/backend/WaylandBackend.h
    src/backend/waylandbackend.cpp
)

phosphor_add_wayland_client_protocol(phosphor_wayland_backend "stable/xdg-shell/xdg-shell.xml" "xdg-shell" OFF)
phosphor_add_wayland_client_protocol(phosphor_wayland_backend "staging/cursor-shape/cursor-shape-v1.xml" "cursor-shape-v1" OFF)
phosphor_add_wayland_client_protocol(phosphor_wayland_backend "unstable/xdg-decoration/xdg-decoration-unstable-v1.xml" "xdg-decoration-unstable-v1" OFF)
phosphor_add_wayland_client_protocol(phosphor_wayland_backend "stable/presentation-time/presentation-time.xml" "presentation-time" OFF)
phosphor_add_wayland_client_protocol(phosphor_wayland_backend "staging/fractional-scale/fractional-scale-v1.xml" "fractional-scale-v1" OFF)
phosphor_add_wayland_client_protocol(phosphor_wayland_backend "stable/viewporter/viewporter.xml" "viewporter" OFF)
phosphor_add_wayland_client_protocol(phosphor_wayland_backend "${PHOSPHOR_LINUX_DMABUF_REL_XML}" "linux-dmabuf-v1" OFF)
phosphor_add_wayland_client_protocol(phosphor_wayland_backend "unstable/keyboard-shortcuts-inhibit/keyboard-shortcuts-inhibit-unstable-v1.xml" "keyboard-shortcuts-inhibit-unstable-v1" OFF)
phosphor_add_wayland_client_protocol(phosphor_wayland_backend "unstable/pointer-constraints/pointer-constraints-unstable-v1.xml" "pointer-constraints-unstable-v1" OFF)
phosphor_add_wayland_client_protocol(phosphor_wayland_backend "unstable/relative-pointer/relative-pointer-unstable-v1.xml" "relative-pointer-unstable-v1" OFF)

if(EXISTS "${PHOSPHOR_LINUX_DRM_SYNCOBJ_XML}")
    phosphor_add_wayland_client_protocol(phosphor_wayland_backend "staging/linux-drm-syncobj/linux-drm-syncobj-v1.xml" "linux-drm-syncobj-v1" OFF)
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

# Native Linux DRM/KMS + libseat + libinput + udev backend (Qt-free, Phase 8).
add_library(phosphor_drm_backend STATIC
    src/backend/drm/KmsTypes.h
    src/backend/drm/KmsHelpers.h
    src/backend/drm/kmshelpers.cpp
    src/backend/drm/KmsOps.h
    src/backend/drm/kmsops.cpp
    src/backend/drm/KmsDevice.h
    src/backend/drm/kmsdevice.cpp
    src/backend/drm/SeatSession.h
    src/backend/drm/seatsession.cpp
    src/backend/drm/UdevMonitor.h
    src/backend/drm/udevmonitor.cpp
    src/backend/drm/LibinputManager.h
    src/backend/drm/libinputmanager.cpp
    src/backend/drm/DrmBackend.h
    src/backend/drm/drmbackend.cpp
)

target_link_libraries(phosphor_drm_backend
    PUBLIC
        phosphor_core
        PkgConfig::LIBDRM
    PRIVATE
        PkgConfig::LIBUDEV
        PkgConfig::LIBINPUT
        PkgConfig::LIBSEAT
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(phosphor_drm_backend PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type>
    )
endif()

# Static `phosphor` QPA platform plugin (workspace#32 section 9).
add_library(phosphor_qpa STATIC
    src/qpa/PhosphorPlatformIntegration.h
    src/qpa/phosphorplatformintegration.cpp
    src/qpa/AccessibilityBridge.h
    src/qpa/accessibilitybridge.cpp
)

target_compile_definitions(phosphor_qpa PRIVATE QT_STATICPLUGIN)

target_link_libraries(phosphor_qpa
    PUBLIC
        phosphor_core
        Qt6::Core
        Qt6::DBus
        Qt6::Gui
        Qt6::GuiPrivate
        Vulkan::Headers
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(phosphor_qpa PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()

# QRhi + Vulkan device, render target pool, headless/dmabuf swapchains, custom shader baker/renderer, and motion runtime.
add_library(phosphor_gpu STATIC
    src/gpu/AsyncShaderBaker.h
    src/gpu/asyncshaderbaker.cpp
    src/gpu/ShaderParamDecode.h
    src/gpu/shaderparamdecode.cpp
    src/gpu/CustomShaderRenderer.h
    src/gpu/customshaderrenderer.cpp
    src/gpu/GpuDevice.h
    src/gpu/gpudevice.cpp
    src/gpu/GpuTrace.h
    src/gpu/gputrace.cpp
    src/gpu/ClientDmabufPool.h
    src/gpu/clientdmabufpool.cpp
    src/gpu/MotionRuntime.h
    src/gpu/motionruntime.cpp
    src/gpu/AnimationPackController.h
    src/gpu/animationpackcontroller.cpp
    src/gpu/DecorationThemePack.h
    src/gpu/decorationthemepack.cpp
    src/gpu/SsdChromeCache.h
    src/gpu/ssdchromecache.cpp
    src/gpu/SurfaceDecorationController.h
    src/gpu/surfacedecorationcontroller.cpp
    src/gpu/PointerTrailController.h
    src/gpu/pointertrailcontroller.cpp
    src/gpu/RenderTargetPool.h
    src/gpu/rendertargetpool.cpp
    src/gpu/HeadlessSwapchain.h
    src/gpu/headlessswapchain.cpp
    src/gpu/DmabufSwapchain.h
    src/gpu/dmabufswapchain.cpp
    src/gpu/SecondaryGpuBlitter.h
    src/gpu/secondarygpublitter.cpp
    src/gpu/UserTextureCache.h
    src/gpu/usertexturecache.cpp
    src/gpu/OutputRecorder.h
    src/gpu/outputrecorder.cpp
    src/gpu/PixelReadback.h
    src/gpu/pixelreadback.cpp
    src/gpu/TargetColors.h
    src/gpu/Renderer.h
    src/gpu/renderer.cpp
)

qt6_add_shaders(phosphor_gpu "phosphor_gpu_shaders"
    PREFIX "/phosphor/shaders"
    BASE "src/gpu/shaders"
    FILES
        src/gpu/shaders/quad.vert
        src/gpu/shaders/quad.frag
        src/gpu/shaders/quad3d.vert
        src/gpu/shaders/quad3d.frag
        src/gpu/shaders/solid.vert
        src/gpu/shaders/solid.frag
        src/gpu/shaders/gamma.frag
        src/gpu/shaders/box_shadow.frag
        src/gpu/shaders/kawase_down.frag
        src/gpu/shaders/kawase_up.frag
        src/gpu/shaders/blur_composite.frag
        src/gpu/shaders/wobbly.vert
        src/gpu/shaders/wobbly.frag
        src/gpu/shaders/color_quad.frag
        src/gpu/shaders/hdr_encode.frag
        src/gpu/shaders/yuv_quad.frag
        src/gpu/shaders/accessibility_zoom.frag
)

target_link_libraries(phosphor_gpu
    PUBLIC
        phosphor_core
        PhosphorAnimation::Core
        PhosphorAnimation::Shaders
        # <PhosphorDesign/Fonts.h>: the bundled fonts, for the titles that QPainter draws.
        PhosphorDesign::PhosphorDesignQml
        PhosphorFsLoader::PhosphorFsLoader
        PhosphorPaths::PhosphorPaths
        PhosphorPointer::PhosphorPointer
        PhosphorRendering::Core
        PhosphorShaders::PhosphorShaders
        PhosphorSurface::PhosphorSurface
        Qt6::Concurrent
        Qt6::Core
        Qt6::Gui
        Qt6::GuiPrivate
        Qt6::ShaderToolsPrivate
        Qt6::Svg
        Vulkan::Headers
        PkgConfig::LIBDRM
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(phosphor_gpu PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()

# Qt-boundary global shortcut backend implementing PhosphorShortcuts::IBackend.
add_library(phosphor_input STATIC
    src/input/PhosphorShortcutBackend.h
    src/input/phosphorshortcutbackend.cpp
)

target_link_libraries(phosphor_input
    PUBLIC
        phosphor_core
        PhosphorShortcuts::PhosphorShortcuts
        PkgConfig::XKBCOMMON
        Qt6::Core
        Qt6::Gui
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(phosphor_input PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()

# In-process placement bridge: PhosphorHost (IHost) + PlacementController (EngineRuntime +
# EnginePlacementTransport + PlacementDragTracker + PlacementIpcHost + InProcessOverlayHost).
add_library(phosphor_placement STATIC
    src/placement/InProcessOverlayHost.h
    src/placement/inprocessoverlayhost.cpp
    src/placement/OverlayBackdrops.h
    src/placement/overlaybackdrops.cpp
    src/placement/OverlayPalette.h
    src/placement/overlaypalette.cpp
    src/placement/OverlayPart.h
    src/placement/overlaypart.cpp
    src/placement/OverviewView.h
    src/placement/overviewview.cpp
    src/placement/phosphor_overview.qrc
    src/placement/SwitcherView.h
    src/placement/WindowIconProvider.h
    src/placement/switcherview.cpp
    src/placement/phosphor_switcher.qrc
    src/placement/CompositorWorkspaceHost.h
    src/placement/ShellCheatsheet.h
    src/placement/shellcheatsheet.cpp
    src/placement/ShellMessage.h
    src/placement/shellmessage.cpp
    src/placement/PhosphorApps.h
    src/placement/phosphorapps.cpp
    src/placement/ThemeDecorations.h
    src/placement/themedecorations.cpp
    src/placement/PhosphorHost.h
    src/placement/phosphorhost.cpp
    src/placement/PlacementController.h
    src/placement/placementcontroller.cpp
    src/placement/placementownframe.cpp
)

target_link_libraries(phosphor_placement
    PUBLIC
        phosphor_core
        phosphor_gpu
        phosphor_input
        PhosphorAnimation::PhosphorAnimation
        PhosphorAnimation::PhosphorAnimationQml
        PhosphorAnimationQmlplugin
        PhosphorComponents::PhosphorComponentsQml
        PhosphorComponentsQmlplugin
        PhosphorCompositor::PhosphorCompositor
        PhosphorDesign::PhosphorDesignQml
        PhosphorDesignQmlplugin
        PhosphorEngine::PhosphorEngine
        PhosphorEngineRules::PhosphorEngineRules
        PhosphorEngineRuntime::PhosphorEngineRuntime
        PhosphorFsLoader::PhosphorFsLoader
        PhosphorIdentity::PhosphorIdentity
        PhosphorLayoutApi::PhosphorLayoutApi
        PhosphorPlacementIpcHost::PhosphorPlacementIpcHost
        PhosphorProtocol::PhosphorProtocol
        PhosphorScreens::PhosphorScreens
        PhosphorWorkspaces::PhosphorWorkspaces
        PhosphorIpc::PhosphorIpc
        PhosphorLayer::PhosphorLayer
        PhosphorPaths::PhosphorPaths
        PhosphorRules::PhosphorRules
        PhosphorSurface::PhosphorSurface
        PhosphorSurfaceQuick::PhosphorSurfaceQuickQml
        PhosphorSurfaceQuickQmlplugin
        PhosphorZoneRendering::PhosphorZoneRendering
        PhosphorZoneRendering::PhosphorZoneRenderingQml
        PhosphorZoneRenderingQmlplugin
        PkgConfig::XKBCOMMON
        Qt6::Core
        Qt6::Gui
        Qt6::Qml
        Qt6::Quick
    PRIVATE
        PhosphorSnapEngine::PhosphorSnapEngine
        phosphor_version
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(phosphor_placement PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()

include(GNUInstallDirs)

if(PHOSPHOR_PLACEMENT_ENGINE_PLUGIN_INSTALL_DIR)
    if(IS_ABSOLUTE "${PHOSPHOR_PLACEMENT_ENGINE_PLUGIN_INSTALL_DIR}")
        set(_phosphor_plugin_dir_full "${PHOSPHOR_PLACEMENT_ENGINE_PLUGIN_INSTALL_DIR}")
    else()
        set(_phosphor_plugin_dir_full "${CMAKE_INSTALL_PREFIX}/${PHOSPHOR_PLACEMENT_ENGINE_PLUGIN_INSTALL_DIR}")
    endif()
elseif(PHOSPHOR_COMPOSITOR_EMBEDDED_DEPS)
    phosphor_embedded_dirs(LIBDIR _phosphor_placement_embed_libdir)
    if(IS_ABSOLUTE "${_phosphor_placement_embed_libdir}")
        set(_phosphor_plugin_dir_full "${_phosphor_placement_embed_libdir}/plugins/placement-engine")
    else()
        set(_phosphor_plugin_dir_full "${CMAKE_INSTALL_PREFIX}/${_phosphor_placement_embed_libdir}/plugins/placement-engine")
    endif()
else()
    set(_phosphor_plugin_dir_full "${CMAKE_INSTALL_FULL_LIBDIR}/phosphor-works/phosphor/plugins/placement-engine")
endif()
file(RELATIVE_PATH PHOSPHOR_PLACEMENT_PLUGIN_REL_DIR "${CMAKE_INSTALL_FULL_BINDIR}" "${_phosphor_plugin_dir_full}")
target_compile_definitions(phosphor_placement PRIVATE
    "PHOSPHOR_PLACEMENT_PLUGIN_REL_DIR=\"${PHOSPHOR_PLACEMENT_PLUGIN_REL_DIR}\""
    "PHOSPHOR_PLACEMENT_PLUGIN_DIR=\"${_phosphor_plugin_dir_full}\""
)
foreach(_mode_plugin PhosphorSnapModePlugin PhosphorAutotileModePlugin PhosphorScrollModePlugin)
    if(TARGET ${_mode_plugin})
        add_dependencies(phosphor_placement ${_mode_plugin})
    endif()
endforeach()

# Rootless XWayland server, X11 WM (EWMH/ICCCM/_NET_WM_SYNC_REQUEST), and
# CLIPBOARD/PRIMARY/XDND selection bridge (Qt-free, links libxcb, Phase 10).
add_library(phosphor_xwayland STATIC
    src/xwayland/XwaylandTypes.h
    src/xwayland/XwaylandServer.h
    src/xwayland/xwaylandserver.cpp
    src/xwayland/XwaylandWm.h
    src/xwayland/xwaylandwm.cpp
    src/xwayland/XwaylandSelection.h
    src/xwayland/xwaylandselection.cpp
    src/xwayland/XwaylandManager.h
    src/xwayland/xwaylandmanager.cpp
)

target_link_libraries(phosphor_xwayland
    PUBLIC
        phosphor_core
        PkgConfig::XCB
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(phosphor_xwayland PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()

# Session lifecycle, JSON config & reload, surface-pack theme loader, logind sleep
# lock inhibitor, XDG autostart, and org.freedesktop.ScreenSaver bridge (Phase 11).
add_library(phosphor_session STATIC
    src/config/ConfigFileFingerprint.h
    src/config/ConfigFileNotice.h
    src/config/configfilenotice.cpp
    src/config/ConfigFileWatcher.h
    src/config/configfilewatcher.cpp
    src/config/ProjectSessionStore.h
    src/config/projectsessionstore.cpp
    src/config/SurfacePackTheme.h
    src/config/surfacepacktheme.cpp
    src/config/PhosphorConfig.h
    src/config/phosphorconfig.cpp
    src/session/DesktopNotifier.h
    src/session/desktopnotifier.cpp
    src/session/IdleHolds.h
    src/session/idleholds.cpp
    src/session/KioskSession.h
    src/session/kiosksession.cpp
    src/session/SessionManager.h
    src/session/sessionmanager.cpp
    src/session/TestSessionBus.h
    src/session/testsessionbus.cpp
)

target_link_libraries(phosphor_session
    PUBLIC
        phosphor_config_checks
        phosphor_core
        phosphor_xwayland
        PhosphorFsLoader::PhosphorFsLoader
        PhosphorSurface::PhosphorSurface
        Qt6::Core
        Qt6::DBus
        Qt6::Gui
    PRIVATE
        PhosphorConfig::PhosphorConfig
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(phosphor_session PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()

# Qt-boundary sandboxed Luau scripting plugin host (Phase 13d).
add_library(phosphor_scripting STATIC
    src/scripting/PluginHost.h
    src/scripting/pluginhost.cpp
    src/scripting/phosphor_scripting.qrc
)

target_link_libraries(phosphor_scripting
    PUBLIC
        phosphor_core
        phosphor_session
        PhosphorScripting::PhosphorScripting
        Qt6::Core
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(phosphor_scripting PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()

# The version of the compositor and of phosphorctl, from the project() call above.
add_library(phosphor_version INTERFACE)
target_compile_definitions(phosphor_version INTERFACE PHOSPHOR_VERSION_STRING="${PROJECT_VERSION}")

# IPC target bridges (accessibility, outputs, windows, workspaces, plugins, session, config, binds, effects, and --test-mode test target).
add_library(phosphor_ipc_targets STATIC
    src/ipc/IpcFunctionTables.h
    src/ipc/ipcfunctiontables.cpp
    src/ipc/IpcTableRows.h
    src/ipc/ipctables_display.cpp
    src/ipc/ipctables_session.cpp
    src/ipc/ipctables_windows.cpp
    src/ipc/IpcTargetContext.h
    src/ipc/ipctargetcontext.cpp
    src/ipc/StateEvent.h
    src/ipc/stateevent.cpp
    src/ipc/AccessibilityIpcTarget.h
    src/ipc/accessibilityipctarget.cpp
    src/ipc/InputIpcTarget.h
    src/ipc/inputipctarget.cpp
    src/ipc/BindsIpcTarget.h
    src/ipc/bindsipctarget.cpp
    src/ipc/ConfigIpcTarget.h
    src/ipc/configipctarget.cpp
    src/ipc/EffectsIpcTarget.h
    src/ipc/effectsipctarget.cpp
    src/ipc/OutputsIpcTarget.h
    src/ipc/outputsipctarget.cpp
    src/ipc/PluginsIpcTarget.h
    src/ipc/pluginsipctarget.cpp
    src/ipc/SessionIpcTarget.h
    src/ipc/sessionipctarget.cpp
    src/ipc/ShortcutsIpcTarget.h
    src/ipc/shortcutsipctarget.cpp
    src/ipc/TestIpcTarget.h
    src/ipc/testipctarget.cpp
    src/ipc/WindowsIpcTarget.h
    src/ipc/windowsipctarget.cpp
    src/ipc/WorkspacesIpcTarget.h
    src/ipc/workspacesipctarget.cpp
)

target_link_libraries(phosphor_ipc_targets
    PUBLIC
        phosphor_gpu
        phosphor_placement
        phosphor_scripting
        phosphor_session
        PhosphorIpc::PhosphorIpc
        PkgConfig::XKBCOMMON
        Qt6::Core
        Qt6::Gui
    PRIVATE
        phosphor_version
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
        phosphor_drm_backend
        phosphor_xwayland
        phosphor_session
        phosphor_qpa
        phosphor_gpu
        phosphor_input
        phosphor_placement
        phosphor_scripting
        phosphor_ipc_targets
        phosphor_version
        PhosphorIpc::PhosphorIpc
        PhosphorShortcuts::PhosphorShortcuts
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
        phosphor_version
        PhosphorIpc::PhosphorIpc
        PhosphorIpc::PhosphorIpcCli
        Qt6::Core
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(phosphorctl PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()

add_subdirectory(settings/modules/phosphor)

# The completion scripts. At each Tab, a script asks phosphorctl for the words, and phosphorctl asks the compositor that
# runs. So the scripts name no function.
set(PHOSPHOR_ZSH_COMPLETION_DIR "" CACHE STRING
    "The folder for the zsh completion script. Empty: zsh/site-functions in the data folder")
set(_phosphor_zsh_completion_dir "${PHOSPHOR_ZSH_COMPLETION_DIR}")
if(_phosphor_zsh_completion_dir STREQUAL "")
    set(_phosphor_zsh_completion_dir "${CMAKE_INSTALL_DATADIR}/zsh/site-functions")
endif()
foreach(_phosphorctl_shell bash zsh fish)
    add_custom_command(OUTPUT phosphorctl.${_phosphorctl_shell}
        COMMAND phosphorctl completion ${_phosphorctl_shell} > phosphorctl.${_phosphorctl_shell}
        DEPENDS phosphorctl
        VERBATIM)
endforeach()
add_custom_target(phosphorctl_completions ALL DEPENDS phosphorctl.bash phosphorctl.zsh phosphorctl.fish)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/phosphorctl.bash"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/bash-completion/completions" RENAME phosphorctl)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/phosphorctl.zsh"
    DESTINATION "${_phosphor_zsh_completion_dir}" RENAME _phosphorctl)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/phosphorctl.fish"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/fish/vendor_completions.d")

# The man page and docs/phosphorctl.md, from two files: the text about the program, and the schemas of the targets.
# test_ipc_contract compares the schemas with the real targets, and writes them with PHOSPHOR_WRITE_SCHEMAS=1.
set(_phosphorctl_program "${PROJECT_SOURCE_DIR}/src/ctl/phosphorctl.program.json")
set(_phosphorctl_schemas "${PROJECT_SOURCE_DIR}/docs/phosphorctl.schemas.json")
set(_phosphorctl_page "${PROJECT_SOURCE_DIR}/docs/phosphorctl.md")

add_custom_command(OUTPUT phosphorctl.1
    COMMAND PhosphorIpc::phosphor-ipc-reference man "${_phosphorctl_program}" "${_phosphorctl_schemas}"
        --output phosphorctl.1
    DEPENDS PhosphorIpc::phosphor-ipc-reference "${_phosphorctl_program}" "${_phosphorctl_schemas}"
    VERBATIM)
add_custom_target(phosphorctl_man ALL DEPENDS phosphorctl.1)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/phosphorctl.1" DESTINATION "${CMAKE_INSTALL_MANDIR}/man1")

# `cmake --build build --target phosphorctl_page` writes the page. The test fails when the page does not match the two
# files.
add_custom_target(phosphorctl_page
    COMMAND PhosphorIpc::phosphor-ipc-reference markdown "${_phosphorctl_program}" "${_phosphorctl_schemas}"
        --output "${_phosphorctl_page}"
    VERBATIM)
if(DEFINED KDE_INSTALL_FULL_ICONDIR AND NOT "${KDE_INSTALL_FULL_ICONDIR}" STREQUAL "")
    set(_phosphor_install_icon_dir "${KDE_INSTALL_FULL_ICONDIR}")
else()
    set(_phosphor_install_icon_dir "${CMAKE_INSTALL_FULL_DATADIR}/icons")
endif()
target_compile_definitions(phosphor_core PRIVATE
    "PHOSPHOR_INSTALL_ICONDIR=\"${_phosphor_install_icon_dir}\""
)
if(PHOSPHOR_COMPOSITOR_EMBEDDED_DEPS)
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
option(PHOSPHOR_INSTALL_SHADER_PACKS
    "Install the shader packs and curves (off when the distribution packages phosphor-shader-packs on its own)"
    ON
)
if(PHOSPHOR_INSTALL_SHADER_PACKS)
    phosphor_install_shader_packs()
endif()
option(PHOSPHOR_INSTALL_BRAND_CURSORS
    "Install the Phosphor and Phosphor-Light XCursor themes (off when the distribution packages branding cursors separately)"
    ON
)
if(PHOSPHOR_INSTALL_BRAND_CURSORS)
    if(COMMAND phosphor_install_brand_cursors AND IS_DIRECTORY "${branding_SOURCE_DIR}/cursors")
        phosphor_install_brand_cursors()
        if(NOT EXISTS "${branding_SOURCE_DIR}/LICENSE")
            message(FATAL_ERROR
                "branding at ${branding_SOURCE_DIR} is missing LICENSE required for CC-BY-SA-4.0.txt.")
        endif()
        install(FILES "${branding_SOURCE_DIR}/LICENSE"
                DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/phosphor"
                RENAME "CC-BY-SA-4.0.txt")
    elseif(PROJECT_IS_TOP_LEVEL)
        message(FATAL_ERROR
            "branding at ${branding_SOURCE_DIR} lacks cursors/ or phosphor_install_brand_cursors(). "
            "Use a branding >= 0.4.0 release archive or pass -DPHOSPHOR_INSTALL_BRAND_CURSORS=OFF.")
    else()
        message(STATUS
            "Phosphor: skipping brand cursor install (branding at ${branding_SOURCE_DIR} has no cursors/ tree)")
    endif()
endif()
install(DIRECTORY data/placement-hosts/
    DESTINATION "${CMAKE_INSTALL_DATADIR}/phosphor-works/placement-hosts"
    FILES_MATCHING PATTERN "*.json")
if(PROJECT_IS_TOP_LEVEL)
    phosphor_install_abi_manifest(
        DESTINATION "${CMAKE_INSTALL_DATADIR}/${PHOSPHOR_SUITE_DIRECTORY_NAME}/phosphor"
        FOR phosphor_control_module
        FILENAME facet-abi.txt
    )
endif()
install(FILES data/session/phosphor.desktop
    DESTINATION "${CMAKE_INSTALL_DATADIR}/wayland-sessions")
if(DEFINED KDE_INSTALL_SYSTEMDUSERUNITDIR AND NOT "${KDE_INSTALL_SYSTEMDUSERUNITDIR}" STREQUAL "")
    set(_phosphor_systemd_user_unit_dir "${KDE_INSTALL_SYSTEMDUSERUNITDIR}")
else()
    set(_phosphor_systemd_user_unit_dir "lib/systemd/user")
endif()
install(FILES data/session/phosphor-session.target
    DESTINATION "${_phosphor_systemd_user_unit_dir}")
install(FILES data/session/phosphor-portals.conf
    DESTINATION "${CMAKE_INSTALL_DATADIR}/xdg-desktop-portal")

# Extract and install upstream copyright notices for bundled Wayland protocol XMLs.
file(GLOB _phosphor_proto_files LIST_DIRECTORIES false CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/protocols/*.xml")
list(SORT _phosphor_proto_files)
if(_phosphor_proto_files)
    string(CONCAT _phosphor_proto_license_text
        "The license notices of the Wayland protocols compiled into phosphor from the\n"
        "<copyright> block of each protocol XML in protocols/.\n")
    foreach(_phosphor_proto_file IN LISTS _phosphor_proto_files)
        get_filename_component(_phosphor_proto_name "${_phosphor_proto_file}" NAME)
        file(READ "${_phosphor_proto_file}" _phosphor_proto_xml)
        string(REGEX MATCH "<copyright>(.*)</copyright>" _phosphor_proto_match "${_phosphor_proto_xml}")
        if(NOT _phosphor_proto_match)
            message(FATAL_ERROR
                "Protocol ${_phosphor_proto_name} has no <copyright> block for LICENSE.phosphor-wayland-protocols.")
        endif()
        set(_phosphor_proto_notice "${CMAKE_MATCH_1}")
        string(REGEX REPLACE "\n[ \t]+" "\n" _phosphor_proto_notice "${_phosphor_proto_notice}")
        string(STRIP "${_phosphor_proto_notice}" _phosphor_proto_notice)
        string(REGEX REPLACE "[ \t\n]+" " " _phosphor_proto_flat "${_phosphor_proto_notice}")
        if(_phosphor_proto_flat MATCHES "Permission is hereby granted, free of charge, to any person obtaining a copy")
            set(_phosphor_proto_spdx "MIT")
        elseif(_phosphor_proto_flat MATCHES "Permission to use, copy, modify, distribute, and sell this software")
            set(_phosphor_proto_spdx "HPND-sell-variant")
        else()
            message(FATAL_ERROR
                "Protocol ${_phosphor_proto_name} uses an unrecognized license; update CMakeLists.txt.")
        endif()
        string(APPEND _phosphor_proto_license_text
            "\n----\n\n${_phosphor_proto_name} (${_phosphor_proto_spdx}):\n\n${_phosphor_proto_notice}\n")
    endforeach()
    set(_phosphor_proto_license_file "${CMAKE_CURRENT_BINARY_DIR}/LICENSE.phosphor-wayland-protocols")
    file(WRITE "${_phosphor_proto_license_file}" "${_phosphor_proto_license_text}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_phosphor_proto_files})
    install(FILES "${_phosphor_proto_license_file}" DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/phosphor")
endif()

if(PHOSPHOR_TRACY AND DEFINED PHOSPHOR_TRACY_SOURCE_DIR AND EXISTS "${PHOSPHOR_TRACY_SOURCE_DIR}/LICENSE")
    install(FILES "${PHOSPHOR_TRACY_SOURCE_DIR}/LICENSE"
            DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/phosphor"
            RENAME "LICENSE.Tracy")
endif()

if(BUILD_TESTING OR PHOSPHOR_BUILD_BENCHMARKS)
    add_executable(phosphor_bench_frame
        tests/bench_frame_plan.cpp
    )
    target_link_libraries(phosphor_bench_frame
        PRIVATE
            phosphor_core
            phosphor_qpa
            phosphor_gpu
            Qt6::Gui
    )
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(phosphor_bench_frame PRIVATE
            -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
        )
    endif()

    add_executable(phosphor_bench_overview
        tests/bench_overview.cpp
    )
    target_link_libraries(phosphor_bench_overview
        PRIVATE
            phosphor_core
            phosphor_qpa
            phosphor_gpu
            phosphor_placement
            PkgConfig::WAYLAND_SERVER
            PkgConfig::WAYLAND_CLIENT
            Qt6::Gui
    )
    # It makes the client header of xdg-shell.
    add_dependencies(phosphor_bench_overview phosphor_wayland_backend)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(phosphor_bench_overview PRIVATE
            -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
        )
    endif()
endif()

if(BUILD_TESTING)
    enable_testing()
    add_subdirectory(tests)
    # Last, so that it sees every test. The tests start the buses that they
    # need, so they have no launcher (tests/CMakeLists.txt).
    phosphor_check_test_isolation(NO_LAUNCHER)
endif()
