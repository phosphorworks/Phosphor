# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The `phosphor` control module: a plugin of the `control` seam that a
# phosphor-control ModuleHost (Facet) loads. It exposes screens, keyboard, pointer,
# focus, key bindings, gestures, workspaces, decorations, compositor effects,
# accessibility, XWayland, session and power, privacy, plugins, system and
# compatibility, and about pages backed by Phosphor's JSON config and live
# PhosphorIpc socket.

include("${PHOSPHOR_LIBS_CMAKE_DIR}/PhosphorSuite.cmake")
include("${PHOSPHOR_LIBS_CMAKE_DIR}/PhosphorLinkFirewall.cmake")

set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(_phosphor_control_qml_import_paths "${CMAKE_BINARY_DIR}/qml" "${CMAKE_BINARY_DIR}/qml_install")
foreach(_phosphor_qml_import_var
    PhosphorControl_STATIC_QML_IMPORT_PATH
    PhosphorDesign_STATIC_QML_IMPORT_PATH
    PhosphorSettings_STATIC_QML_IMPORT_PATH
    PhosphorStyle_STATIC_QML_IMPORT_PATH
)
    if(DEFINED ${_phosphor_qml_import_var})
        list(APPEND _phosphor_control_qml_import_paths "${${_phosphor_qml_import_var}}")
    endif()
endforeach()
list(REMOVE_DUPLICATES _phosphor_control_qml_import_paths)

add_library(phosphor_control_module_qml STATIC
    phosphorqmli18n.cpp
    phosphorqmli18n.h
)
target_link_libraries(phosphor_control_module_qml PUBLIC Qt6::Core Qt6::Qml)
qt_policy(SET QTP0004 NEW)
qt_add_qml_module(phosphor_control_module_qml
    URI org.phosphor.compositor.controlmodule
    VERSION 1.0
    IMPORT_PATH ${_phosphor_control_qml_import_paths}
    RESOURCE_PREFIX /qt/qml
    OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/qml/org/phosphor/compositor/controlmodule
    QML_FILES
        qml/AboutPage.qml
        qml/AccessibilityPage.qml
        qml/AppearancePage.qml
        qml/BindsPage.qml
        qml/ChoiceRow.qml
        qml/CompatibilityPage.qml
        qml/DecorationsPage.qml
        qml/DeviceColumns.qml
        qml/EffectsPage.qml
        qml/EnvironmentTab.qml
        qml/ExtensionPage.qml
        qml/FocusPage.qml
        qml/GesturesEdgesTab.qml
        qml/GesturesTouchpadSection.qml
        qml/IdleLockTab.qml
        qml/KeepSettingsDialog.qml
        qml/KeyboardPage.qml
        qml/NameField.qml
        qml/NightLightScreensExtension.qml
        qml/NumberField.qml
        qml/PageRow.qml
        qml/PickDialog.qml
        qml/PluginsPage.qml
        qml/PointerDevicesTab.qml
        qml/PointerLookTab.qml
        qml/PointerPage.qml
        qml/PointerTabletTab.qml
        qml/PrivacyPage.qml
        qml/RowPlaces.qml
        qml/ScreenArrangement.qml
        qml/ScreensArrangeTab.qml
        qml/ScreensColorTab.qml
        qml/SessionPage.qml
        qml/SliderRow.qml
        qml/StartupTab.qml
        qml/SwitchRow.qml
        qml/ValueList.qml
        qml/ValueListRow.qml
        qml/WorkspacesBehaviorTab.qml
        qml/WorkspacesNamedTab.qml
        qml/WorkspacesPage.qml
        qml/XwaylandPage.qml
)
foreach(_phosphor_qml_dep
    PhosphorControlQmlSharedplugin
    PhosphorDesignQmlSharedplugin
    PhosphorSettingsQmlSharedplugin
    PhosphorStyleQmlSharedplugin
    PhosphorDesignQmlplugin
    PhosphorSettingsQmlplugin
    PhosphorStyleQmlplugin
)
    if(TARGET ${_phosphor_qml_dep})
        add_dependencies(phosphor_control_module_qml ${_phosphor_qml_dep})
    endif()
endforeach()
target_include_directories(phosphor_control_module_qml PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(phosphor_control_module_qml PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()

add_library(phosphor_control_module_core STATIC
    aboutpagecontroller.cpp
    aboutpagecontroller.h
    accessibilitypagecontroller.cpp
    accessibilitypagecontroller.h
    appearancepagecontroller.cpp
    appearancepagecontroller.h
    bindspagecontroller.cpp
    bindspagecontroller.h
    commandtext.cpp
    commandtext.h
    compatibilitypagecontroller.cpp
    compatibilitypagecontroller.h
    decorationspagecontroller.cpp
    decorationspagecontroller.h
    effectspagecontroller.cpp
    effectspagecontroller.h
    focuspagecontroller.cpp
    focuspagecontroller.h
    gesturesdomain.cpp
    gesturesdomain.h
    keyboardcatalog.cpp
    keyboardcatalog.h
    keyboardpagecontroller.cpp
    keyboardpagecontroller.h
    nightlightscreensdomain.cpp
    nightlightscreensdomain.h
    phosphorcomposition.cpp
    phosphorcomposition.h
    jsonedit.cpp
    jsonedit.h
    phosphorconfigstore.cpp
    phosphorconfigstore.h
    phosphoripcbridge.cpp
    phosphoripcbridge.h
    phosphormodulelogging.h
    phosphorplacementhost.cpp
    phosphorplacementhost.h
    pluginspagecontroller.cpp
    pluginspagecontroller.h
    pointerlookdomain.cpp
    pointerlookdomain.h
    pointerpagecontroller.cpp
    pointerpagecontroller.h
    privacypagecontroller.cpp
    privacypagecontroller.h
    screenentries.cpp
    screenentries.h
    screensdomain.cpp
    screensdomain.h
    screensdomain_screens.cpp
    sessionpagecontroller.cpp
    sessionpagecontroller.h
    shareddomain.h
    startupdomain.cpp
    startupdomain.h
    workspacespagecontroller.cpp
    workspacespagecontroller.h
    writablevalues.h
    xwaylandpagecontroller.cpp
    xwaylandpagecontroller.h
)
target_include_directories(phosphor_control_module_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(phosphor_control_module_core PRIVATE
    PHOSPHOR_VERSION_STRING="${PROJECT_VERSION}"
)
target_link_libraries(phosphor_control_module_core
    PUBLIC
        PhosphorConfig::PhosphorConfig
        PhosphorControl::PhosphorControl
        PhosphorEngineRuntime::PhosphorEngineRuntime
        PhosphorIpc::PhosphorIpc
        Qt6::Core
    PRIVATE
        Qt6::Gui
        PkgConfig::XKBCOMMON
        phosphor_config_checks
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(phosphor_control_module_core PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()

add_library(phosphor_control_module MODULE
    phosphormodule.cpp
    phosphormodule.h
)
target_link_libraries(phosphor_control_module
    PRIVATE
        phosphor_control_module_core
        phosphor_control_module_qml
        phosphor_control_module_qmlplugin
        PhosphorControl::PhosphorControl
        Qt6::Core
)
set_target_properties(phosphor_control_module PROPERTIES
    PREFIX ""
    OUTPUT_NAME phosphor
    AUTOMOC ON
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(phosphor_control_module PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()

phosphor_add_control_module_metadata(phosphor_control_module
    METADATA ${CMAKE_CURRENT_SOURCE_DIR}/phosphor-module.json
)

phosphor_install_seam_plugin(phosphor_control_module SEAM control)

phosphor_link_firewall(phosphor_control_module_placement
    TARGETS phosphor_control_module phosphor_control_module_core phosphor_control_module_qml
    FORBID "^PhosphorPlacementSettings"
    REASON "the phosphor module meets the placement module only through extension slots and configuration files"
)

phosphor_link_firewall(phosphor_control_module_compositor
    TARGETS phosphor_control_module phosphor_control_module_core phosphor_control_module_qml phosphor_config_checks
    FORBID "^phosphor_(core|session|xwayland|gpu|qpa|input|placement|scripting|ipc_targets|wayland_backend|drm_backend)$"
    REASON "the phosphor module shares only the checks of config.json with the compositor"
)
