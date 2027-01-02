# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later

find_package(Qt6 6.11.0 REQUIRED COMPONENTS Test)

# These tests use the test isolation of phosphor-libs without its private bus.
# They start the buses that they need. Each test gets its own XDG folders
# (test-xdg/<test>), HOME (test-home/<test>), and an XDG_DATA_DIRS with only
# the system mime and vulkan folders, so it reads no installed suite data. A
# test that reads data names its folders with phosphor_add_test_data_dirs().
# The root CMakeLists.txt checks the isolation of every test.
include("${PHOSPHOR_LIBS_CMAKE_DIR}/PhosphorTestIsolation.cmake")

# With the address sanitizer, the tests and the programs that they start keep
# the Vulkan driver of Mesa loaded, or each one that uses the GPU reports a leak
# in it. See keep_vulkan_driver.c for the reason.
set(PHOSPHOR_TEST_KEEPS_DRIVER OFF)
if(CMAKE_CXX_FLAGS MATCHES "-fsanitize=[a-z,-]*address")
    set(PHOSPHOR_TEST_KEEPS_DRIVER ON)
    add_library(phosphor_test_keep_vulkan_driver SHARED keep_vulkan_driver.c)
    # Programs without the sanitizer load it too, for example a shell.
    target_compile_options(phosphor_test_keep_vulkan_driver PRIVATE -fno-sanitize=all)
    target_link_options(phosphor_test_keep_vulkan_driver PRIVATE -fno-sanitize=all)
    target_link_libraries(phosphor_test_keep_vulkan_driver PRIVATE ${CMAKE_DL_LIBS})
endif()

function(phosphor_configure_test_properties target)
    phosphor_apply_command_test_isolation(${target})
    set(test_runtime_dir "${CMAKE_BINARY_DIR}/test-xdg/${target}/runtime")
    file(MAKE_DIRECTORY "${test_runtime_dir}")
    set_property(TEST ${target} APPEND PROPERTY ENVIRONMENT "XDG_RUNTIME_DIR=${test_runtime_dir}")
    set_tests_properties(${target} PROPERTIES
        TIMEOUT 60
        ENVIRONMENT_MODIFICATION "WAYLAND_DISPLAY=unset:;DBUS_SESSION_BUS_ADDRESS=unset:;AT_SPI_BUS_ADDRESS=unset:;QT_LINUX_ACCESSIBILITY_ALWAYS_ON=unset:;QT_QPA_PLATFORM=unset:;DISPLAY=unset:;PHOSPHOR_SOCKET=unset:;PHOSPHOR_PLACEMENT_SOCKET=unset:;PHOSPHOR_PLACEMENT_ENGINE_PLUGIN_DIR=unset:;PHOSPHOR_WORKS_PLUGIN_PATH=unset:;LAMBENT_SOCKET=unset:;PHOSPHOR_VULKAN_VALIDATION=unset:;PHOSPHOR_VKMS_DEVICE=unset:;XDG_VTNR=unset:;SEATD_SOCK=unset:;LIBSEAT_BACKEND=unset:;XKB_DEFAULT_RULES=unset:;XKB_DEFAULT_MODEL=unset:;XKB_DEFAULT_LAYOUT=unset:;XKB_DEFAULT_VARIANT=unset:;XKB_DEFAULT_OPTIONS=unset:;XCURSOR_THEME=unset:;XCURSOR_SIZE=unset:;XCURSOR_PATH=unset:"
    )
    if(PHOSPHOR_TEST_KEEPS_DRIVER)
        # The sanitizer accepts no library before its own without the option.
        set_property(TEST ${target} APPEND PROPERTY ENVIRONMENT_MODIFICATION
            "LD_PRELOAD=path_list_prepend:$<TARGET_FILE:phosphor_test_keep_vulkan_driver>"
            "ASAN_OPTIONS=path_list_append:verify_asan_link_order=0")
        # The entries of one program are the name of the program, a dot and the part.
        string(REGEX REPLACE "\\..*$" "" program "${target}")
        if(TARGET ${program})
            add_dependencies(${program} phosphor_test_keep_vulkan_driver)
        endif()
    endif()
endfunction()

# The limits of a test that starts phosphor. Each start and each answer is late when the driver of the GPU is busy with
# another program (see ProcessLimits.h). The second limit is the one that Qt Test has for each test function.
function(phosphor_allow_late_answers target)
    set_tests_properties(${target} PROPERTIES TIMEOUT 900)
    set_property(TEST ${target} APPEND PROPERTY ENVIRONMENT "QTEST_FUNCTION_TIMEOUT=840000")
endfunction()

# Shares the test functions of a program between PARTS entries of ctest, because one time limit is too short for all of
# them on a CI machine. REGEX finds the lines of the functions in the source file of the program.
function(phosphor_add_split_test program parts regex)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${program}.cpp")
    file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/${program}.cpp" tests REGEX "${regex}")
    list(TRANSFORM tests REPLACE "^    void ([A-Za-z0-9]+).*" "\\1")
    list(LENGTH tests count)
    foreach(part RANGE 1 ${parts})
        set(functions)
        math(EXPR index "${part} - 1")
        # With no function, the program runs all of them.
        if(index GREATER_EQUAL count)
            message(FATAL_ERROR "${program}.cpp has too few test functions for its entries")
        endif()
        while(index LESS count)
            list(GET tests ${index} test)
            list(APPEND functions ${test})
            math(EXPR index "${index} + ${parts}")
        endwhile()
        add_test(NAME ${program}.${part} COMMAND ${program} ${functions})
        phosphor_configure_test_properties(${program}.${part})
        set_tests_properties(${program}.${part} PROPERTIES TIMEOUT 180)
    endforeach()
    # A function that the expression does not find would run in no entry.
    list(JOIN tests "\n" lines)
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/${program}.functions" "${lines}\n")
    add_test(NAME ${program}.functions
        COMMAND "${CMAKE_COMMAND}" "-DPROGRAM=$<TARGET_FILE:${program}>"
            "-DLIST=${CMAKE_CURRENT_BINARY_DIR}/${program}.functions"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check_test_functions.cmake")
    phosphor_configure_test_properties(${program}.functions)
endfunction()

function(phosphor_add_test target source)
    add_executable(${target} ${source})
    target_link_libraries(${target}
        PRIVATE
            phosphor_core
            Qt6::Test
    )
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target} PRIVATE
            -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
        )
    endif()
    add_test(NAME ${target} COMMAND ${target})
    phosphor_configure_test_properties(${target})
endfunction()

phosphor_add_test(test_dod_core test_dod_core.cpp)
phosphor_add_test(test_commit_queue test_commit_queue.cpp)
phosphor_add_test(test_phase2_core test_phase2_core.cpp)
phosphor_add_test(test_config_file_watcher test_config_file_watcher.cpp)
target_link_libraries(test_config_file_watcher PRIVATE phosphor_session)
phosphor_add_test(test_config_mistakes test_config_mistakes.cpp)
target_link_libraries(test_config_mistakes PRIVATE phosphor_session)
phosphor_add_test(test_phosphor_apps test_phosphor_apps.cpp)
target_link_libraries(test_phosphor_apps PRIVATE phosphor_placement phosphor_session)

set(XDG_OUTPUT_CLIENT_HEADER "${PHOSPHOR_GENERATED_PROTOCOLS_DIR}/xdg-output-unstable-v1-client-protocol.h")

add_custom_command(
    OUTPUT "${XDG_OUTPUT_CLIENT_HEADER}"
    COMMAND "${WAYLAND_SCANNER}" client-header
            "${WAYLAND_PROTOCOLS_DATADIR}/unstable/xdg-output/xdg-output-unstable-v1.xml"
            "${XDG_OUTPUT_CLIENT_HEADER}"
    DEPENDS "${WAYLAND_PROTOCOLS_DATADIR}/unstable/xdg-output/xdg-output-unstable-v1.xml"
    VERBATIM
)

if(EXISTS "${PHOSPHOR_XDG_TOPLEVEL_TAG_V1_XML}")
    set(XDG_TOPLEVEL_TAG_CLIENT_HEADER "${PHOSPHOR_GENERATED_PROTOCOLS_DIR}/xdg-toplevel-tag-v1-client-protocol.h")
    add_custom_command(
        OUTPUT "${XDG_TOPLEVEL_TAG_CLIENT_HEADER}"
        COMMAND "${WAYLAND_SCANNER}" client-header
                "${PHOSPHOR_XDG_TOPLEVEL_TAG_V1_XML}"
                "${XDG_TOPLEVEL_TAG_CLIENT_HEADER}"
        DEPENDS "${PHOSPHOR_XDG_TOPLEVEL_TAG_V1_XML}"
        VERBATIM
    )
    add_custom_target(phosphor_test_xdg_toplevel_tag_client_header
        DEPENDS "${XDG_TOPLEVEL_TAG_CLIENT_HEADER}"
    )
endif()

if(EXISTS "${PHOSPHOR_XDG_SESSION_MANAGEMENT_V1_XML}")
    set(XDG_SESSION_MANAGEMENT_CLIENT_HEADER "${PHOSPHOR_GENERATED_PROTOCOLS_DIR}/xdg-session-management-v1-client-protocol.h")
    add_custom_command(
        OUTPUT "${XDG_SESSION_MANAGEMENT_CLIENT_HEADER}"
        COMMAND "${WAYLAND_SCANNER}" client-header
                "${PHOSPHOR_XDG_SESSION_MANAGEMENT_V1_XML}"
                "${XDG_SESSION_MANAGEMENT_CLIENT_HEADER}"
        DEPENDS "${PHOSPHOR_XDG_SESSION_MANAGEMENT_V1_XML}"
        COMMENT "Generating Wayland client header for xdg-session-management-v1"
        VERBATIM
    )
    add_custom_target(phosphor_test_xdg_session_management_client_header
        DEPENDS "${XDG_SESSION_MANAGEMENT_CLIENT_HEADER}"
    )
endif()

set(TEST_WAYLAND_PROTOCOLS_EXTRA_DEPS)
if(EXISTS "${PHOSPHOR_POINTER_WARP_V1_XML}")
    set(TEST_POINTER_WARP_CLIENT_HEADER "${PHOSPHOR_GENERATED_PROTOCOLS_DIR}/pointer-warp-v1-client-protocol.h")
    add_custom_command(
        OUTPUT "${TEST_POINTER_WARP_CLIENT_HEADER}"
        COMMAND "${WAYLAND_SCANNER}" client-header
                "${PHOSPHOR_POINTER_WARP_V1_XML}"
                "${TEST_POINTER_WARP_CLIENT_HEADER}"
        DEPENDS "${PHOSPHOR_POINTER_WARP_V1_XML}"
        COMMENT "Generating Wayland client header for pointer-warp-v1"
        VERBATIM
    )
    add_custom_target(phosphor_pointer_warp_client_protocol
        DEPENDS "${TEST_POINTER_WARP_CLIENT_HEADER}"
    )
    list(APPEND TEST_WAYLAND_PROTOCOLS_EXTRA_DEPS phosphor_pointer_warp_client_protocol)
endif()

if(EXISTS "${PHOSPHOR_XDG_SYSTEM_BELL_V1_XML}")
    set(XDG_SYSTEM_BELL_CLIENT_HEADER "${PHOSPHOR_GENERATED_PROTOCOLS_DIR}/xdg-system-bell-v1-client-protocol.h")
    add_custom_command(
        OUTPUT "${XDG_SYSTEM_BELL_CLIENT_HEADER}"
        COMMAND "${WAYLAND_SCANNER}" client-header
                "${PHOSPHOR_XDG_SYSTEM_BELL_V1_XML}"
                "${XDG_SYSTEM_BELL_CLIENT_HEADER}"
        DEPENDS "${PHOSPHOR_XDG_SYSTEM_BELL_V1_XML}"
        VERBATIM
    )
    add_custom_target(phosphor_test_xdg_system_bell_client_header
        DEPENDS "${XDG_SYSTEM_BELL_CLIENT_HEADER}"
    )
endif()

add_executable(test_wayland_protocols
    test_wayland_protocols.cpp
    "${XDG_OUTPUT_CLIENT_HEADER}"
)
add_dependencies(test_wayland_protocols phosphor phosphor_wayland_backend ${TEST_WAYLAND_PROTOCOLS_EXTRA_DEPS})
if(TARGET phosphor_test_xdg_toplevel_tag_client_header)
    add_dependencies(test_wayland_protocols phosphor_test_xdg_toplevel_tag_client_header)
endif()
if(TARGET phosphor_test_xdg_system_bell_client_header)
    add_dependencies(test_wayland_protocols phosphor_test_xdg_system_bell_client_header)
endif()
if(TARGET phosphor_test_xdg_session_management_client_header)
    add_dependencies(test_wayland_protocols phosphor_test_xdg_session_management_client_header)
endif()
target_link_libraries(test_wayland_protocols
    PRIVATE
        phosphor_core
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Test
)
target_compile_definitions(test_wayland_protocols
    PRIVATE
        PHOSPHOR_BINARY_PATH="$<TARGET_FILE:phosphor>"
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_wayland_protocols PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_wayland_protocols COMMAND test_wayland_protocols)
phosphor_configure_test_properties(test_wayland_protocols)
phosphor_allow_late_answers(test_wayland_protocols)

add_executable(test_phase2_gpu
    test_phase2_gpu.cpp
)
add_dependencies(test_phase2_gpu phosphor phosphorctl phosphor_wayland_backend)
target_link_libraries(test_phase2_gpu
    PRIVATE
        phosphor_core
        phosphor_qpa
        phosphor_gpu
        PkgConfig::WAYLAND_CLIENT
        Qt6::Gui
        Qt6::Test
)
target_compile_definitions(test_phase2_gpu
    PRIVATE
        PHOSPHOR_BINARY_PATH="$<TARGET_FILE:phosphor>"
        PHOSPHORCTL_BINARY_PATH="$<TARGET_FILE:phosphorctl>"
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase2_gpu PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase2_gpu COMMAND test_phase2_gpu)
phosphor_configure_test_properties(test_phase2_gpu)
phosphor_allow_late_answers(test_phase2_gpu)

add_executable(test_phase3_nested
    test_phase3_nested.cpp
)
add_dependencies(test_phase3_nested phosphor phosphorctl)
target_link_libraries(test_phase3_nested
    PRIVATE
        phosphor_core
        phosphor_wayland_backend
        phosphor_qpa
        phosphor_gpu
        PkgConfig::WAYLAND_CLIENT
        Qt6::Gui
        Qt6::Test
)
target_compile_definitions(test_phase3_nested
    PRIVATE
        PHOSPHOR_BINARY_PATH="$<TARGET_FILE:phosphor>"
        PHOSPHORCTL_BINARY_PATH="$<TARGET_FILE:phosphorctl>"
        PHOSPHOR_NESTED_SCRIPTS_DIR="${PROJECT_SOURCE_DIR}/scripts/nested"
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase3_nested PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase3_nested COMMAND test_phase3_nested)
phosphor_configure_test_properties(test_phase3_nested)
phosphor_allow_late_answers(test_phase3_nested)
# scripts/nested/record.sh encodes with ffmpeg and starts it with setsid and setpriv (util-linux). When CMake finds
# them, the test fails without them, so that a CI job cannot skip the record.sh cases without a trace.
find_program(PHOSPHOR_TEST_FFMPEG ffmpeg)
find_program(PHOSPHOR_TEST_SETSID setsid)
find_program(PHOSPHOR_TEST_SETPRIV setpriv)
if(PHOSPHOR_TEST_FFMPEG AND PHOSPHOR_TEST_SETSID AND PHOSPHOR_TEST_SETPRIV)
    message(STATUS "test_phase3_nested runs the record.sh cases with ${PHOSPHOR_TEST_FFMPEG}")
    set_property(TEST test_phase3_nested APPEND PROPERTY ENVIRONMENT "PHOSPHOR_TEST_REQUIRE_FFMPEG=1")
else()
    message(STATUS "test_phase3_nested skips the record.sh cases with ffmpeg, because ffmpeg, setsid or setpriv "
                   "is missing")
endif()

add_executable(test_phase3_dmabuf
    test_phase3_dmabuf.cpp
)
target_link_libraries(test_phase3_dmabuf
    PRIVATE
        phosphor_core
        phosphor_wayland_backend
        phosphor_qpa
        phosphor_gpu
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        PkgConfig::LIBDRM
        Qt6::Gui
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase3_dmabuf PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase3_dmabuf COMMAND test_phase3_dmabuf)
phosphor_configure_test_properties(test_phase3_dmabuf)

set(PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated-test-protocols")
file(MAKE_DIRECTORY "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}")

function(phosphor_add_test_client_header out_var xml_path base_name)
    set(hdr "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}/${base_name}-client-protocol.h")
    add_custom_command(
        OUTPUT "${hdr}"
        COMMAND "${WAYLAND_SCANNER}" client-header "${xml_path}" "${hdr}"
        DEPENDS "${xml_path}"
        VERBATIM
    )
    set(${out_var} "${hdr}" PARENT_SCOPE)
endfunction()

phosphor_add_test_client_header(TEST_SHORTCUTS_INHIBIT_CLIENT_HDR
    "${WAYLAND_PROTOCOLS_DATADIR}/unstable/keyboard-shortcuts-inhibit/keyboard-shortcuts-inhibit-unstable-v1.xml"
    "keyboard-shortcuts-inhibit-unstable-v1")
phosphor_add_test_client_header(TEST_POINTER_CONSTRAINTS_CLIENT_HDR
    "${WAYLAND_PROTOCOLS_DATADIR}/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml"
    "pointer-constraints-unstable-v1")
phosphor_add_test_client_header(TEST_REL_PTR_CLIENT_HDR
    "${WAYLAND_PROTOCOLS_DATADIR}/unstable/relative-pointer/relative-pointer-unstable-v1.xml"
    "relative-pointer-unstable-v1")
phosphor_add_test_client_header(TEST_VKB_CLIENT_HDR
    "${PROJECT_SOURCE_DIR}/protocols/virtual-keyboard-unstable-v1.xml"
    "virtual-keyboard-unstable-v1")
phosphor_add_test_client_header(TEST_VPTR_CLIENT_HDR
    "${PROJECT_SOURCE_DIR}/protocols/wlr-virtual-pointer-unstable-v1.xml"
    "wlr-virtual-pointer-unstable-v1")

add_executable(test_phase4_input
    test_phase4_input.cpp
    "${TEST_SHORTCUTS_INHIBIT_CLIENT_HDR}"
    "${TEST_POINTER_CONSTRAINTS_CLIENT_HDR}"
    "${TEST_REL_PTR_CLIENT_HDR}"
    "${TEST_VKB_CLIENT_HDR}"
    "${TEST_VPTR_CLIENT_HDR}"
)
if(TEST_WAYLAND_PROTOCOLS_EXTRA_DEPS)
    add_dependencies(test_phase4_input ${TEST_WAYLAND_PROTOCOLS_EXTRA_DEPS})
endif()
target_include_directories(test_phase4_input
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_phase4_input
    PRIVATE
        phosphor_core
        phosphor_wayland_backend
        phosphor_input
        PhosphorShortcuts::PhosphorShortcuts
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        PkgConfig::XKBCOMMON
        Qt6::Gui
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase4_input PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase4_input COMMAND test_phase4_input)
phosphor_configure_test_properties(test_phase4_input)

set(TEST_PHASE5_EXTRA_HEADERS)
if(EXISTS "${PHOSPHOR_FIFO_V1_XML}")
    phosphor_add_test_client_header(TEST_FIFO_CLIENT_HDR "${PHOSPHOR_FIFO_V1_XML}" "fifo-v1")
    list(APPEND TEST_PHASE5_EXTRA_HEADERS "${TEST_FIFO_CLIENT_HDR}")
endif()
if(EXISTS "${PHOSPHOR_COMMIT_TIMING_V1_XML}")
    phosphor_add_test_client_header(TEST_COMMIT_TIMING_CLIENT_HDR "${PHOSPHOR_COMMIT_TIMING_V1_XML}" "commit-timing-v1")
    list(APPEND TEST_PHASE5_EXTRA_HEADERS "${TEST_COMMIT_TIMING_CLIENT_HDR}")
endif()
if(EXISTS "${PHOSPHOR_ALPHA_MODIFIER_V1_XML}")
    phosphor_add_test_client_header(TEST_ALPHA_MODIFIER_CLIENT_HDR "${PHOSPHOR_ALPHA_MODIFIER_V1_XML}" "alpha-modifier-v1")
    list(APPEND TEST_PHASE5_EXTRA_HEADERS "${TEST_ALPHA_MODIFIER_CLIENT_HDR}")
endif()

add_executable(test_phase5_dmabuf_sync
    test_phase5_dmabuf_sync.cpp
    ${TEST_PHASE5_EXTRA_HEADERS}
)
target_include_directories(test_phase5_dmabuf_sync
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_phase5_dmabuf_sync
    PRIVATE
        phosphor_core
        phosphor_wayland_backend
        phosphor_qpa
        phosphor_gpu
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        PkgConfig::LIBDRM
        Vulkan::Headers
        Qt6::Gui
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase5_dmabuf_sync PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase5_dmabuf_sync COMMAND test_phase5_dmabuf_sync)
phosphor_configure_test_properties(test_phase5_dmabuf_sync)

phosphor_add_test_client_header(TEST_XDG_ACTIVATION_CLIENT_HDR
    "${WAYLAND_PROTOCOLS_DATADIR}/staging/xdg-activation/xdg-activation-v1.xml"
    "xdg-activation-v1")
phosphor_add_test_client_header(TEST_XDG_DIALOG_CLIENT_HDR
    "${WAYLAND_PROTOCOLS_DATADIR}/staging/xdg-dialog/xdg-dialog-v1.xml"
    "xdg-dialog-v1")
phosphor_add_test_client_header(TEST_XDG_TOPLEVEL_ICON_CLIENT_HDR
    "${WAYLAND_PROTOCOLS_DATADIR}/staging/xdg-toplevel-icon/xdg-toplevel-icon-v1.xml"
    "xdg-toplevel-icon-v1")
phosphor_add_test_client_header(TEST_XDG_FOREIGN_CLIENT_HDR
    "${WAYLAND_PROTOCOLS_DATADIR}/unstable/xdg-foreign/xdg-foreign-unstable-v2.xml"
    "xdg-foreign-unstable-v2")

phosphor_add_test_client_header(TEST_WLR_LAYER_SHELL_CLIENT_HDR
    "${PROJECT_SOURCE_DIR}/protocols/wlr-layer-shell-unstable-v1.xml"
    "wlr-layer-shell-unstable-v1")
add_executable(test_phase6_placement
    test_phase6_placement.cpp
    "${TEST_XDG_ACTIVATION_CLIENT_HDR}"
    "${TEST_XDG_DIALOG_CLIENT_HDR}"
    "${TEST_XDG_TOPLEVEL_ICON_CLIENT_HDR}"
    "${TEST_XDG_FOREIGN_CLIENT_HDR}"
    "${TEST_WLR_LAYER_SHELL_CLIENT_HDR}"
)
if(TEST_FIFO_CLIENT_HDR)
    target_sources(test_phase6_placement PRIVATE "${TEST_FIFO_CLIENT_HDR}")
endif()
add_dependencies(test_phase6_placement phosphor_wayland_backend)
target_include_directories(test_phase6_placement
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_phase6_placement
    PRIVATE
        phosphor_core
        phosphor_qpa
        phosphor_placement
        phosphor_scripting
        phosphor_ipc_targets
        PhosphorCompositor::PhosphorCompositor
        PhosphorEngine::PhosphorEngine
        PhosphorEngineRules::PhosphorEngineRules
        PhosphorEngineRuntime::PhosphorEngineRuntime
        PhosphorIpc::PhosphorIpc
        PhosphorRules::PhosphorRules
        PhosphorTileEngine::PhosphorTileEngine
        PhosphorTiles::PhosphorTiles
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Gui
        Qt6::Network
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase6_placement PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
phosphor_add_split_test(test_phase6_placement 5 "^    void test[A-Za-z0-9]+\\(\\)")

phosphor_add_test_client_header(TEST_SESSION_LOCK_CLIENT_HDR
    "${WAYLAND_PROTOCOLS_DATADIR}/staging/ext-session-lock/ext-session-lock-v1.xml"
    "ext-session-lock-v1")
phosphor_add_test_client_header(TEST_SECURITY_CONTEXT_CLIENT_HDR
    "${WAYLAND_PROTOCOLS_DATADIR}/staging/security-context/security-context-v1.xml"
    "security-context-v1")
phosphor_add_test_client_header(TEST_SINGLE_PIXEL_CLIENT_HDR
    "${WAYLAND_PROTOCOLS_DATADIR}/staging/single-pixel-buffer/single-pixel-buffer-v1.xml"
    "single-pixel-buffer-v1")
phosphor_add_test_client_header(TEST_IDLE_NOTIFY_CLIENT_HDR
    "${WAYLAND_PROTOCOLS_DATADIR}/staging/ext-idle-notify/ext-idle-notify-v1.xml"
    "ext-idle-notify-v1")
phosphor_add_test_client_header(TEST_IDLE_INHIBIT_CLIENT_HDR
    "${WAYLAND_PROTOCOLS_DATADIR}/unstable/idle-inhibit/idle-inhibit-unstable-v1.xml"
    "idle-inhibit-unstable-v1")
phosphor_add_test_client_header(TEST_CONTENT_TYPE_CLIENT_HDR
    "${WAYLAND_PROTOCOLS_DATADIR}/staging/content-type/content-type-v1.xml"
    "content-type-v1")
set(TEST_PHASE7A_EXTRA_HEADERS)
if(EXISTS "${PHOSPHOR_EXT_BACKGROUND_EFFECT_V1_XML}")
    phosphor_add_test_client_header(TEST_BG_EFFECT_CLIENT_HDR
        "${PHOSPHOR_EXT_BACKGROUND_EFFECT_V1_XML}"
        "ext-background-effect-v1")
    list(APPEND TEST_PHASE7A_EXTRA_HEADERS "${TEST_BG_EFFECT_CLIENT_HDR}")
endif()

add_executable(test_phase7a_shell
    test_phase7a_shell.cpp
    "${TEST_WLR_LAYER_SHELL_CLIENT_HDR}"
    "${TEST_SESSION_LOCK_CLIENT_HDR}"
    "${TEST_SECURITY_CONTEXT_CLIENT_HDR}"
    "${TEST_SINGLE_PIXEL_CLIENT_HDR}"
    "${TEST_IDLE_NOTIFY_CLIENT_HDR}"
    "${TEST_IDLE_INHIBIT_CLIENT_HDR}"
    "${TEST_CONTENT_TYPE_CLIENT_HDR}"
    ${TEST_PHASE7A_EXTRA_HEADERS}
)
add_dependencies(test_phase7a_shell phosphor_wayland_backend)
target_include_directories(test_phase7a_shell
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_phase7a_shell
    PRIVATE
        phosphor_core
        phosphor_qpa
        phosphor_gpu
        phosphor_placement
        phosphor_ipc_targets
        PhosphorCompositor::PhosphorCompositor
        PhosphorEngineRuntime::PhosphorEngineRuntime
        PhosphorIpc::PhosphorIpc
        PhosphorScreens::PhosphorScreens
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Gui
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase7a_shell PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase7a_shell COMMAND test_phase7a_shell)
phosphor_configure_test_properties(test_phase7a_shell)

phosphor_add_test_client_header(TEST_PRIMARY_SELECTION_CLIENT_HDR
    "${WAYLAND_PROTOCOLS_DATADIR}/unstable/primary-selection/primary-selection-unstable-v1.xml"
    "primary-selection-unstable-v1")
phosphor_add_test_client_header(TEST_WLR_DATA_CONTROL_CLIENT_HDR
    "${PROJECT_SOURCE_DIR}/protocols/wlr-data-control-unstable-v1.xml"
    "wlr-data-control-unstable-v1")
phosphor_add_test_client_header(TEST_XDG_TOPLEVEL_DRAG_CLIENT_HDR
    "${WAYLAND_PROTOCOLS_DATADIR}/staging/xdg-toplevel-drag/xdg-toplevel-drag-v1.xml"
    "xdg-toplevel-drag-v1")
phosphor_add_test_client_header(TEST_EXT_FOREIGN_TOPLEVEL_CLIENT_HDR
    "${WAYLAND_PROTOCOLS_DATADIR}/staging/ext-foreign-toplevel-list/ext-foreign-toplevel-list-v1.xml"
    "ext-foreign-toplevel-list-v1")
phosphor_add_test_client_header(TEST_WLR_FOREIGN_TOPLEVEL_CLIENT_HDR
    "${PROJECT_SOURCE_DIR}/protocols/wlr-foreign-toplevel-management-unstable-v1.xml"
    "wlr-foreign-toplevel-management-unstable-v1")
phosphor_add_test_client_header(TEST_WLR_OUTPUT_MGMT_CLIENT_HDR
    "${PROJECT_SOURCE_DIR}/protocols/wlr-output-management-unstable-v1.xml"
    "wlr-output-management-unstable-v1")
phosphor_add_test_client_header(TEST_WLR_OUTPUT_POWER_CLIENT_HDR
    "${PROJECT_SOURCE_DIR}/protocols/wlr-output-power-management-unstable-v1.xml"
    "wlr-output-power-management-unstable-v1")
phosphor_add_test_client_header(TEST_WLR_GAMMA_CONTROL_CLIENT_HDR
    "${PROJECT_SOURCE_DIR}/protocols/wlr-gamma-control-unstable-v1.xml"
    "wlr-gamma-control-unstable-v1")

set(TEST_PHASE7B_EXTRA_HEADERS)
if(EXISTS "${PHOSPHOR_EXT_DATA_CONTROL_V1_XML}")
    phosphor_add_test_client_header(TEST_EXT_DATA_CONTROL_CLIENT_HDR
        "${PHOSPHOR_EXT_DATA_CONTROL_V1_XML}"
        "ext-data-control-v1")
    list(APPEND TEST_PHASE7B_EXTRA_HEADERS "${TEST_EXT_DATA_CONTROL_CLIENT_HDR}")
endif()
if(EXISTS "${PHOSPHOR_EXT_WORKSPACE_V1_XML}")
    phosphor_add_test_client_header(TEST_EXT_WORKSPACE_CLIENT_HDR
        "${PHOSPHOR_EXT_WORKSPACE_V1_XML}"
        "ext-workspace-v1")
    list(APPEND TEST_PHASE7B_EXTRA_HEADERS "${TEST_EXT_WORKSPACE_CLIENT_HDR}")
endif()

add_executable(test_phase7b_shell
    test_phase7b_shell.cpp
    "${TEST_SECURITY_CONTEXT_CLIENT_HDR}"
    "${TEST_PRIMARY_SELECTION_CLIENT_HDR}"
    "${TEST_WLR_DATA_CONTROL_CLIENT_HDR}"
    "${TEST_XDG_TOPLEVEL_DRAG_CLIENT_HDR}"
    "${TEST_EXT_FOREIGN_TOPLEVEL_CLIENT_HDR}"
    "${TEST_WLR_FOREIGN_TOPLEVEL_CLIENT_HDR}"
    "${TEST_WLR_OUTPUT_MGMT_CLIENT_HDR}"
    "${TEST_WLR_OUTPUT_POWER_CLIENT_HDR}"
    "${TEST_WLR_GAMMA_CONTROL_CLIENT_HDR}"
    ${TEST_PHASE7B_EXTRA_HEADERS}
)
add_dependencies(test_phase7b_shell phosphor_wayland_backend)
target_include_directories(test_phase7b_shell
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_phase7b_shell
    PRIVATE
        phosphor_core
        phosphor_qpa
        phosphor_gpu
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Gui
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase7b_shell PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase7b_shell COMMAND test_phase7b_shell)
phosphor_configure_test_properties(test_phase7b_shell)

add_executable(test_phase7c_overlays
    test_phase7c_overlays.cpp
)
add_dependencies(test_phase7c_overlays phosphor_wayland_backend)
target_link_libraries(test_phase7c_overlays
    PRIVATE
        phosphor_core
        phosphor_qpa
        phosphor_gpu
        phosphor_placement
        phosphor_session
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Gui
        Qt6::Qml
        Qt6::Quick
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase7c_overlays PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase7c_overlays COMMAND test_phase7c_overlays)
phosphor_configure_test_properties(test_phase7c_overlays)
set_property(TEST test_phase7c_overlays APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
)

add_executable(test_phase7c_overview
    test_phase7c_overview.cpp
)
add_dependencies(test_phase7c_overview phosphor_wayland_backend)
target_link_libraries(test_phase7c_overview
    PRIVATE
        phosphor_core
        phosphor_qpa
        phosphor_gpu
        phosphor_placement
        phosphor_session
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Gui
        Qt6::Qml
        Qt6::Quick
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase7c_overview PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
# Each test function has an entry of its own, because one time limit is too short for all of them without a GPU.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS test_phase7c_overview.cpp)
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/test_phase7c_overview.cpp" overview_tests
    REGEX "^    void test[A-Za-z0-9]+\\(\\)$")
if(NOT overview_tests)
    message(FATAL_ERROR "test_phase7c_overview.cpp has no test function")
endif()
foreach(overview_test IN LISTS overview_tests)
    string(REGEX REPLACE "^    void ([A-Za-z0-9]+).*" "\\1" overview_test "${overview_test}")
    set(overview_entry "test_phase7c_overview.${overview_test}")
    add_test(NAME ${overview_entry} COMMAND test_phase7c_overview ${overview_test})
    phosphor_configure_test_properties(${overview_entry})
    set_property(TEST ${overview_entry} APPEND PROPERTY ENVIRONMENT_MODIFICATION
        "QT_QPA_PLATFORMTHEME=unset:"
        "QSG_RHI_BACKEND=unset:"
    )
endforeach()

add_executable(test_phase8_drm
    test_phase8_drm.cpp
    "${TEST_WLR_OUTPUT_MGMT_CLIENT_HDR}"
    "${TEST_WLR_OUTPUT_POWER_CLIENT_HDR}"
    "${TEST_WLR_GAMMA_CONTROL_CLIENT_HDR}"
    "${TEST_SESSION_LOCK_CLIENT_HDR}"
)
if(TEST_FIFO_CLIENT_HDR)
    target_sources(test_phase8_drm PRIVATE "${TEST_FIFO_CLIENT_HDR}")
endif()
add_dependencies(test_phase8_drm phosphor_wayland_backend)
target_include_directories(test_phase8_drm
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_phase8_drm
    PRIVATE
        phosphor_core
        phosphor_drm_backend
        phosphor_ipc_targets
        phosphor_session
        PhosphorIpc::PhosphorIpc
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        PkgConfig::LIBDRM
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase8_drm PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase8_drm COMMAND test_phase8_drm)
phosphor_configure_test_properties(test_phase8_drm)

add_executable(test_phase8_gpu_recovery
    test_phase8_gpu_recovery.cpp
)
add_dependencies(test_phase8_gpu_recovery phosphor_wayland_backend)
target_link_libraries(test_phase8_gpu_recovery
    PRIVATE
        phosphor_core
        phosphor_qpa
        phosphor_gpu
        phosphor_placement
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Gui
        Qt6::Quick
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase8_gpu_recovery PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase8_gpu_recovery COMMAND test_phase8_gpu_recovery)
phosphor_configure_test_properties(test_phase8_gpu_recovery)
set_property(TEST test_phase8_gpu_recovery APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
)

phosphor_add_test_client_header(TEST_POINTER_GESTURES_CLIENT_HDR
    "${WAYLAND_PROTOCOLS_DATADIR}/unstable/pointer-gestures/pointer-gestures-unstable-v1.xml"
    "pointer-gestures-unstable-v1")
if(EXISTS "${WAYLAND_PROTOCOLS_DATADIR}/stable/tablet/tablet-v2.xml")
    phosphor_add_test_client_header(TEST_TABLET_V2_CLIENT_HDR
        "${WAYLAND_PROTOCOLS_DATADIR}/stable/tablet/tablet-v2.xml"
        "tablet-v2")
else()
    phosphor_add_test_client_header(TEST_TABLET_V2_CLIENT_HDR
        "${WAYLAND_PROTOCOLS_DATADIR}/unstable/tablet/tablet-unstable-v2.xml"
        "tablet-v2")
endif()

add_executable(test_phase9_scanout_input
    test_phase9_scanout_input.cpp
    "${TEST_SINGLE_PIXEL_CLIENT_HDR}"
    "${TEST_POINTER_GESTURES_CLIENT_HDR}"
    "${TEST_TABLET_V2_CLIENT_HDR}"
)
add_dependencies(test_phase9_scanout_input phosphor_wayland_backend)
target_include_directories(test_phase9_scanout_input
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_phase9_scanout_input
    PRIVATE
        phosphor_core
        phosphor_drm_backend
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        PkgConfig::LIBDRM
        Qt6::Test
)
if(DEFINED PHOSPHOR_BRAND_CURSORS_DIR AND IS_DIRECTORY "${PHOSPHOR_BRAND_CURSORS_DIR}")
    target_compile_definitions(test_phase9_scanout_input
        PRIVATE
            "PHOSPHOR_BRAND_CURSORS_DIR=\"${PHOSPHOR_BRAND_CURSORS_DIR}\""
    )
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase9_scanout_input PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase9_scanout_input COMMAND test_phase9_scanout_input)
phosphor_configure_test_properties(test_phase9_scanout_input)

phosphor_add_test_client_header(TEST_XWAYLAND_SHELL_CLIENT_HDR
    "${WAYLAND_PROTOCOLS_DATADIR}/staging/xwayland-shell/xwayland-shell-v1.xml"
    "xwayland-shell-v1")

add_executable(test_phase10_xwayland
    test_phase10_xwayland.cpp
    "${TEST_XWAYLAND_SHELL_CLIENT_HDR}"
    "${TEST_PRIMARY_SELECTION_CLIENT_HDR}"
    "${TEST_EXT_FOREIGN_TOPLEVEL_CLIENT_HDR}"
)
add_dependencies(test_phase10_xwayland phosphor_wayland_backend)
target_include_directories(test_phase10_xwayland
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_phase10_xwayland
    PRIVATE
        phosphor_core
        phosphor_session
        phosphor_xwayland
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        PkgConfig::XCB
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase10_xwayland PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase10_xwayland COMMAND test_phase10_xwayland)
phosphor_configure_test_properties(test_phase10_xwayland)

add_executable(test_phase11_session
    test_phase11_session.cpp
    "${TEST_WLR_LAYER_SHELL_CLIENT_HDR}"
    "${TEST_SESSION_LOCK_CLIENT_HDR}"
    "${TEST_IDLE_INHIBIT_CLIENT_HDR}"
)
if(TEST_FIFO_CLIENT_HDR)
    target_sources(test_phase11_session PRIVATE "${TEST_FIFO_CLIENT_HDR}")
endif()
add_dependencies(test_phase11_session phosphor_wayland_backend)
if(TARGET phosphor_test_xdg_system_bell_client_header)
    add_dependencies(test_phase11_session phosphor_test_xdg_system_bell_client_header)
endif()
target_include_directories(test_phase11_session
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_compile_definitions(test_phase11_session
    PRIVATE
        PHOSPHOR_SESSION_DATA_DIR="${PROJECT_SOURCE_DIR}/data/session"
)
target_link_libraries(test_phase11_session
    PRIVATE
        phosphor_core
        phosphor_qpa
        phosphor_gpu
        phosphor_session
        phosphor_ipc_targets
        PhosphorIpc::PhosphorIpc
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        PkgConfig::XKBCOMMON
        Qt6::DBus
        Qt6::Gui
        Qt6::Network
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase11_session PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase11_session COMMAND test_phase11_session)
phosphor_configure_test_properties(test_phase11_session)
set_property(TEST test_phase11_session APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase11_session/config"
)
set_property(TEST test_phase11_session APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

set(TEST_PHASE12_EXTRA_HEADERS
    "${TEST_SESSION_LOCK_CLIENT_HDR}"
    "${TEST_WLR_LAYER_SHELL_CLIENT_HDR}"
)
if(DEFINED TEST_BG_EFFECT_CLIENT_HDR)
    list(APPEND TEST_PHASE12_EXTRA_HEADERS "${TEST_BG_EFFECT_CLIENT_HDR}")
endif()

add_executable(test_phase12_effects
    test_phase12_effects.cpp
    ${TEST_PHASE12_EXTRA_HEADERS}
)
add_dependencies(test_phase12_effects phosphor_wayland_backend)
target_include_directories(test_phase12_effects
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_phase12_effects
    PRIVATE
        phosphor_core
        phosphor_qpa
        phosphor_gpu
        phosphor_session
        phosphor_ipc_targets
        PhosphorIpc::PhosphorIpc
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Gui
        Qt6::Network
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase12_effects PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
phosphor_add_split_test(test_phase12_effects 3 "^    void [A-Za-z0-9]+\\(\\);$")
foreach(entry 1 2 3 functions)
    set_property(TEST test_phase12_effects.${entry} APPEND PROPERTY ENVIRONMENT
        "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase12_effects.${entry}/config"
    )
    set_property(TEST test_phase12_effects.${entry} APPEND PROPERTY ENVIRONMENT_MODIFICATION
        "QT_QPA_PLATFORMTHEME=unset:"
        "QSG_RHI_BACKEND=unset:"
        "XDG_SESSION_ID=unset:"
    )
endforeach()

add_executable(test_phase12_custom_shaders
    test_phase12_custom_shaders.cpp
)
target_compile_definitions(test_phase12_custom_shaders
    PRIVATE
        "PHOSPHOR_ANIMATION_PACKS_DIR=\"${PHOSPHOR_ANIMATION_PACKS_DIR}\""
        "PHOSPHOR_CURVES_DIR=\"${PHOSPHOR_CURVES_DIR}\""
)
target_link_libraries(test_phase12_custom_shaders
    PRIVATE
        phosphor_core
        phosphor_qpa
        phosphor_gpu
        PkgConfig::WAYLAND_SERVER
        Qt6::Gui
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase12_custom_shaders PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase12_custom_shaders COMMAND test_phase12_custom_shaders)
phosphor_configure_test_properties(test_phase12_custom_shaders)
set_property(TEST test_phase12_custom_shaders APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase12_custom_shaders/config"
    "PHOSPHOR_DISABLE_SHADER_DISK_CACHE=1"
)
set_property(TEST test_phase12_custom_shaders APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_phase12_animation_packs
    test_phase12_animation_packs.cpp
    ${TEST_PHASE12_EXTRA_HEADERS}
)
add_dependencies(test_phase12_animation_packs phosphor_wayland_backend)
target_include_directories(test_phase12_animation_packs
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_compile_definitions(test_phase12_animation_packs
    PRIVATE
        "PHOSPHOR_ANIMATION_PACKS_DIR=\"${PHOSPHOR_ANIMATION_PACKS_DIR}\""
        "PHOSPHOR_SURFACE_PACKS_DIR=\"${PHOSPHOR_SURFACE_PACKS_DIR}\""
)
target_link_libraries(test_phase12_animation_packs
    PRIVATE
        phosphor_core
        phosphor_qpa
        phosphor_gpu
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Gui
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase12_animation_packs PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
phosphor_add_split_test(test_phase12_animation_packs 4 "^    void [A-Za-z0-9]+\\(\\)$")
foreach(entry 1 2 3 4 functions)
    set_property(TEST test_phase12_animation_packs.${entry} APPEND PROPERTY ENVIRONMENT
        "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase12_animation_packs.${entry}/config"
        "PHOSPHOR_DISABLE_SHADER_DISK_CACHE=1"
    )
    set_property(TEST test_phase12_animation_packs.${entry} APPEND PROPERTY ENVIRONMENT_MODIFICATION
        "QT_QPA_PLATFORMTHEME=unset:"
        "QSG_RHI_BACKEND=unset:"
        "XDG_SESSION_ID=unset:"
    )
endforeach()

add_executable(test_phase12_surface_decorations
    test_phase12_surface_decorations.cpp
)
add_dependencies(test_phase12_surface_decorations phosphor_wayland_backend)
target_compile_definitions(test_phase12_surface_decorations
    PRIVATE
        "PHOSPHOR_SURFACE_PACKS_DIR=\"${PHOSPHOR_SURFACE_PACKS_DIR}\""
)
target_link_libraries(test_phase12_surface_decorations
    PRIVATE
        phosphor_core
        phosphor_qpa
        phosphor_gpu
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Gui
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase12_surface_decorations PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase12_surface_decorations COMMAND test_phase12_surface_decorations)
phosphor_configure_test_properties(test_phase12_surface_decorations)
set_tests_properties(test_phase12_surface_decorations PROPERTIES TIMEOUT 180)
set_property(TEST test_phase12_surface_decorations APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase12_surface_decorations/config"
    "PHOSPHOR_DISABLE_SHADER_DISK_CACHE=1"
)
set_property(TEST test_phase12_surface_decorations APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_phase12_pointer_packs
    test_phase12_pointer_packs.cpp
)
add_dependencies(test_phase12_pointer_packs phosphor_wayland_backend ${TEST_WAYLAND_PROTOCOLS_EXTRA_DEPS})
target_compile_definitions(test_phase12_pointer_packs
    PRIVATE
        "PHOSPHOR_POINTER_PACKS_DIR=\"${PHOSPHOR_POINTER_PACKS_DIR}\""
)
target_link_libraries(test_phase12_pointer_packs
    PRIVATE
        phosphor_core
        phosphor_qpa
        phosphor_gpu
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Gui
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase12_pointer_packs PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase12_pointer_packs COMMAND test_phase12_pointer_packs)
phosphor_configure_test_properties(test_phase12_pointer_packs)
set_tests_properties(test_phase12_pointer_packs PROPERTIES TIMEOUT 180)
set_property(TEST test_phase12_pointer_packs APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase12_pointer_packs/config"
    "PHOSPHOR_DISABLE_SHADER_DISK_CACHE=1"
)
set_property(TEST test_phase12_pointer_packs APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_phase12_rules_and_facet_sync
    test_phase12_rules_and_facet_sync.cpp
)
add_dependencies(test_phase12_rules_and_facet_sync phosphor_wayland_backend)
if(TARGET phosphor_test_xdg_toplevel_tag_client_header)
    add_dependencies(test_phase12_rules_and_facet_sync phosphor_test_xdg_toplevel_tag_client_header)
endif()
target_compile_definitions(test_phase12_rules_and_facet_sync
    PRIVATE
        "PHOSPHOR_ANIMATION_PACKS_DIR=\"${PHOSPHOR_ANIMATION_PACKS_DIR}\""
        "PHOSPHOR_SURFACE_PACKS_DIR=\"${PHOSPHOR_SURFACE_PACKS_DIR}\""
        "PHOSPHOR_POINTER_PACKS_DIR=\"${PHOSPHOR_POINTER_PACKS_DIR}\""
        "PHOSPHOR_CURVES_DIR=\"${PHOSPHOR_CURVES_DIR}\""
)
target_link_libraries(test_phase12_rules_and_facet_sync
    PRIVATE
        phosphor_core
        phosphor_session
        phosphor_qpa
        phosphor_gpu
        phosphor_placement
        phosphor_ipc_targets
        PhosphorAnimation::PhosphorAnimation
        PhosphorEngine::PhosphorEngine
        PhosphorEngineRules::PhosphorEngineRules
        PhosphorEngineRuntime::PhosphorEngineRuntime
        PhosphorIpc::PhosphorIpc
        PhosphorRules::PhosphorRules
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Gui
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase12_rules_and_facet_sync PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase12_rules_and_facet_sync COMMAND test_phase12_rules_and_facet_sync)
phosphor_configure_test_properties(test_phase12_rules_and_facet_sync)
set_tests_properties(test_phase12_rules_and_facet_sync PROPERTIES TIMEOUT 180)
set_property(TEST test_phase12_rules_and_facet_sync APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase12_rules_and_facet_sync/config"
    "PHOSPHOR_DISABLE_SHADER_DISK_CACHE=1"
)
set_property(TEST test_phase12_rules_and_facet_sync APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

set(TEST_PHASE13A_EXTRA_HEADERS
    "${TEST_SESSION_LOCK_CLIENT_HDR}"
    "${TEST_SECURITY_CONTEXT_CLIENT_HDR}"
    "${TEST_EXT_FOREIGN_TOPLEVEL_CLIENT_HDR}"
)
if(EXISTS "${PHOSPHOR_TEARING_CONTROL_V1_XML}")
    phosphor_add_test_client_header(TEST_TEARING_CONTROL_CLIENT_HDR
        "${PHOSPHOR_TEARING_CONTROL_V1_XML}"
        "tearing-control-v1")
    list(APPEND TEST_PHASE13A_EXTRA_HEADERS "${TEST_TEARING_CONTROL_CLIENT_HDR}")
endif()
if(EXISTS "${PHOSPHOR_EXT_IMAGE_CAPTURE_SOURCE_V1_XML}" AND EXISTS "${PHOSPHOR_EXT_IMAGE_COPY_CAPTURE_V1_XML}")
    phosphor_add_test_client_header(TEST_EXT_IMAGE_CAPTURE_SOURCE_CLIENT_HDR
        "${PHOSPHOR_EXT_IMAGE_CAPTURE_SOURCE_V1_XML}"
        "ext-image-capture-source-v1")
    phosphor_add_test_client_header(TEST_EXT_IMAGE_COPY_CAPTURE_CLIENT_HDR
        "${PHOSPHOR_EXT_IMAGE_COPY_CAPTURE_V1_XML}"
        "ext-image-copy-capture-v1")
    list(APPEND TEST_PHASE13A_EXTRA_HEADERS
        "${TEST_EXT_IMAGE_CAPTURE_SOURCE_CLIENT_HDR}"
        "${TEST_EXT_IMAGE_COPY_CAPTURE_CLIENT_HDR}")
endif()

add_executable(test_phase13a_capture_vrr_tearing
    test_phase13a_capture_vrr_tearing.cpp
    ${TEST_PHASE13A_EXTRA_HEADERS}
)
target_include_directories(test_phase13a_capture_vrr_tearing
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_phase13a_capture_vrr_tearing
    PRIVATE
        phosphor_core
        phosphor_wayland_backend
        phosphor_drm_backend
        phosphor_qpa
        phosphor_gpu
        phosphor_session
        phosphor_ipc_targets
        PhosphorIpc::PhosphorIpc
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        PkgConfig::LIBDRM
        Vulkan::Headers
        Qt6::Gui
        Qt6::Network
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase13a_capture_vrr_tearing PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase13a_capture_vrr_tearing COMMAND test_phase13a_capture_vrr_tearing)
phosphor_configure_test_properties(test_phase13a_capture_vrr_tearing)
set_property(TEST test_phase13a_capture_vrr_tearing APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase13a_capture_vrr_tearing/config"
)
set_property(TEST test_phase13a_capture_vrr_tearing APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

set(TEST_PHASE13B_EXTRA_HEADERS)
if(EXISTS "${PHOSPHOR_COLOR_MANAGEMENT_V1_XML}")
    phosphor_add_test_client_header(TEST_COLOR_MANAGEMENT_CLIENT_HDR
        "${PHOSPHOR_COLOR_MANAGEMENT_V1_XML}"
        "color-management-v1")
    list(APPEND TEST_PHASE13B_EXTRA_HEADERS "${TEST_COLOR_MANAGEMENT_CLIENT_HDR}")
endif()
if(EXISTS "${PHOSPHOR_COLOR_REPRESENTATION_V1_XML}")
    phosphor_add_test_client_header(TEST_COLOR_REPRESENTATION_CLIENT_HDR
        "${PHOSPHOR_COLOR_REPRESENTATION_V1_XML}"
        "color-representation-v1")
    list(APPEND TEST_PHASE13B_EXTRA_HEADERS "${TEST_COLOR_REPRESENTATION_CLIENT_HDR}")
endif()

add_executable(test_phase13b_hdr_color_yuv
    test_phase13b_hdr_color_yuv.cpp
    ${TEST_PHASE13B_EXTRA_HEADERS}
)
add_dependencies(test_phase13b_hdr_color_yuv phosphor_wayland_backend)
target_include_directories(test_phase13b_hdr_color_yuv
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_compile_definitions(test_phase13b_hdr_color_yuv
    PRIVATE
        "PHOSPHOR_SURFACE_PACKS_DIR=\"${PHOSPHOR_SURFACE_PACKS_DIR}\""
)
target_link_libraries(test_phase13b_hdr_color_yuv
    PRIVATE
        phosphor_core
        phosphor_drm_backend
        phosphor_qpa
        phosphor_gpu
        phosphor_session
        phosphor_ipc_targets
        PhosphorIpc::PhosphorIpc
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        PkgConfig::LIBDRM
        Vulkan::Headers
        Qt6::Gui
        Qt6::Network
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase13b_hdr_color_yuv PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase13b_hdr_color_yuv COMMAND test_phase13b_hdr_color_yuv)
phosphor_configure_test_properties(test_phase13b_hdr_color_yuv)
set_property(TEST test_phase13b_hdr_color_yuv APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase13b_hdr_color_yuv/config"
)
set_property(TEST test_phase13b_hdr_color_yuv APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

phosphor_add_test_client_header(TEST_TEXT_INPUT_V3_CLIENT_HDR
    "${WAYLAND_PROTOCOLS_DATADIR}/unstable/text-input/text-input-unstable-v3.xml"
    "text-input-unstable-v3")
phosphor_add_test_client_header(TEST_INPUT_METHOD_V2_CLIENT_HDR
    "${PROJECT_SOURCE_DIR}/protocols/input-method-unstable-v2.xml"
    "input-method-unstable-v2")

add_executable(test_phase13c_input_method_zoom
    test_phase13c_input_method_zoom.cpp
    "${TEST_TEXT_INPUT_V3_CLIENT_HDR}"
    "${TEST_INPUT_METHOD_V2_CLIENT_HDR}"
    "${TEST_VKB_CLIENT_HDR}"
)
add_dependencies(test_phase13c_input_method_zoom phosphor_wayland_backend)
target_include_directories(test_phase13c_input_method_zoom
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_phase13c_input_method_zoom
    PRIVATE
        phosphor_core
        phosphor_qpa
        phosphor_gpu
        phosphor_session
        phosphor_ipc_targets
        PhosphorIpc::PhosphorIpc
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Gui
        Qt6::Network
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase13c_input_method_zoom PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase13c_input_method_zoom COMMAND test_phase13c_input_method_zoom)
phosphor_configure_test_properties(test_phase13c_input_method_zoom)
set_property(TEST test_phase13c_input_method_zoom APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase13c_input_method_zoom/config"
)
set_property(TEST test_phase13c_input_method_zoom APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_phase13d_scripting
    test_phase13d_scripting.cpp
)
target_link_libraries(test_phase13d_scripting
    PRIVATE
        phosphor_core
        phosphor_session
        phosphor_scripting
        phosphor_ipc_targets
        PhosphorIpc::PhosphorIpc
        Qt6::Network
        Qt6::Test
)
target_compile_definitions(test_phase13d_scripting
    PRIVATE
        PHOSPHOR_EXAMPLES_PLUGINS_DIR="${PROJECT_SOURCE_DIR}/examples/plugins"
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase13d_scripting PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase13d_scripting COMMAND test_phase13d_scripting)
phosphor_configure_test_properties(test_phase13d_scripting)
set_property(TEST test_phase13d_scripting APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase13d_scripting/config"
)
set_property(TEST test_phase13d_scripting APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_phase13e_multigpu
    test_phase13e_multigpu.cpp
    "${TEST_SESSION_LOCK_CLIENT_HDR}"
)
target_include_directories(test_phase13e_multigpu
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_phase13e_multigpu
    PRIVATE
        phosphor_core
        phosphor_drm_backend
        phosphor_qpa
        phosphor_gpu
        PkgConfig::LIBDRM
        PkgConfig::WAYLAND_CLIENT
        PkgConfig::WAYLAND_SERVER
        Qt6::Gui
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase13e_multigpu PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase13e_multigpu COMMAND test_phase13e_multigpu)
phosphor_configure_test_properties(test_phase13e_multigpu)
set_property(TEST test_phase13e_multigpu APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase13e_multigpu/config"
)
set_property(TEST test_phase13e_multigpu APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_phase14_control_module_testhost
    test_phase14_control_module_testhost.cpp
)
add_dependencies(test_phase14_control_module_testhost phosphor_control_module)
target_link_libraries(test_phase14_control_module_testhost
    PRIVATE
        PhosphorControl::PhosphorControlTest
        Qt6::Test
)
target_compile_definitions(test_phase14_control_module_testhost
    PRIVATE
        PHOSPHOR_CONTROL_MODULE_PATH="$<TARGET_FILE:phosphor_control_module>"
        PHOSPHOR_CONTROL_MODULE_STAGING_DIR="${CMAKE_BINARY_DIR}/test-xdg/test_phase14_control_module_testhost/staging"
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase14_control_module_testhost PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase14_control_module_testhost COMMAND test_phase14_control_module_testhost)
phosphor_configure_test_properties(test_phase14_control_module_testhost)
set_property(TEST test_phase14_control_module_testhost APPEND PROPERTY ENVIRONMENT
    "PHOSPHOR_CONTROL_SOCKET="
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase14_control_module_testhost/config"
)
set_property(TEST test_phase14_control_module_testhost APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORM=set:offscreen"
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_phase14_control_module_prepare
    test_phase14_control_module_prepare.cpp
)
add_dependencies(test_phase14_control_module_prepare phosphor_control_module)
target_link_libraries(test_phase14_control_module_prepare
    PRIVATE
        phosphor_control_module_core
        PhosphorConfig::PhosphorConfig
        PhosphorControl::PhosphorControl
        PhosphorEngineRuntime::PhosphorEngineRuntime
        PhosphorIpc::PhosphorIpc
        PhosphorPlacementControlCore::PhosphorPlacementControlCore
        Qt6::Test
)
target_compile_definitions(test_phase14_control_module_prepare
    PRIVATE
        PHOSPHOR_CONTROL_MODULE_PATH="$<TARGET_FILE:phosphor_control_module>"
        PHOSPHOR_PLACEMENT_HOST_FILE="${PROJECT_SOURCE_DIR}/data/placement-hosts/phosphor.json"
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase14_control_module_prepare PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase14_control_module_prepare COMMAND test_phase14_control_module_prepare)
phosphor_configure_test_properties(test_phase14_control_module_prepare)
set_property(TEST test_phase14_control_module_prepare APPEND PROPERTY ENVIRONMENT
    "PHOSPHOR_CONTROL_SOCKET="
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase14_control_module_prepare/config"
)
set_property(TEST test_phase14_control_module_prepare APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORM=set:offscreen"
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_phase14_control_module_save
    test_phase14_control_module_save.cpp
)
add_dependencies(test_phase14_control_module_save phosphor_control_module)
target_link_libraries(test_phase14_control_module_save
    PRIVATE
        PhosphorControl::PhosphorControl
        Qt6::Network
        Qt6::Test
)
target_compile_definitions(test_phase14_control_module_save
    PRIVATE
        PHOSPHOR_CONTROL_MODULE_PATH="$<TARGET_FILE:phosphor_control_module>"
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase14_control_module_save PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase14_control_module_save COMMAND test_phase14_control_module_save)
phosphor_configure_test_properties(test_phase14_control_module_save)
set_property(TEST test_phase14_control_module_save APPEND PROPERTY ENVIRONMENT
    "PHOSPHOR_CONTROL_SOCKET="
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase14_control_module_save/config"
)
set_property(TEST test_phase14_control_module_save APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORM=set:offscreen"
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

add_library(test_shell_module MODULE fixtures/shellmodule.cpp)
set_target_properties(test_shell_module PROPERTIES
    PREFIX ""
    AUTOMOC ON
)
target_link_libraries(test_shell_module PRIVATE
    PhosphorControl::PhosphorControl
    Qt6::Core
)
phosphor_add_control_module_metadata(test_shell_module
    METADATA "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/shell-module.json"
)
phosphor_stamp_seam_plugin(test_shell_module)

add_executable(test_phase14_control_module_shell
    test_phase14_control_module_shell.cpp
)
add_dependencies(test_phase14_control_module_shell phosphor_control_module test_shell_module)
target_link_libraries(test_phase14_control_module_shell
    PRIVATE
        PhosphorControl::PhosphorControl
        PhosphorIpc::PhosphorIpc
        Qt6::Test
)
target_compile_definitions(test_phase14_control_module_shell
    PRIVATE
        PHOSPHOR_CONTROL_MODULE_PATH="$<TARGET_FILE:phosphor_control_module>"
        SHELL_MODULE_PATH="$<TARGET_FILE:test_shell_module>"
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase14_control_module_shell PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase14_control_module_shell COMMAND test_phase14_control_module_shell)
phosphor_configure_test_properties(test_phase14_control_module_shell)
set_property(TEST test_phase14_control_module_shell APPEND PROPERTY ENVIRONMENT
    "PHOSPHOR_CONTROL_SOCKET="
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase14_control_module_shell/config"
)
set_property(TEST test_phase14_control_module_shell APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORM=set:offscreen"
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

# The module of the window placement comes from the phosphor-engine-libs that this tree builds.
add_executable(test_phase14_control_module_placement
    test_phase14_control_module_placement.cpp
)
add_dependencies(test_phase14_control_module_placement phosphor_control_module PhosphorPlacementSettingsModule)
target_link_libraries(test_phase14_control_module_placement
    PRIVATE
        PhosphorControl::PhosphorControl
        PhosphorIpc::PhosphorIpc
        Qt6::Gui
        Qt6::Test
)
target_compile_definitions(test_phase14_control_module_placement
    PRIVATE
        PHOSPHOR_CONTROL_MODULE_PATH="$<TARGET_FILE:phosphor_control_module>"
        PLACEMENT_MODULE_PATH="$<TARGET_FILE:PhosphorPlacementSettingsModule>"
        PHOSPHOR_PLACEMENT_HOST_FILE="${PROJECT_SOURCE_DIR}/data/placement-hosts/phosphor.json"
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase14_control_module_placement PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase14_control_module_placement COMMAND test_phase14_control_module_placement)
phosphor_configure_test_properties(test_phase14_control_module_placement)
set_property(TEST test_phase14_control_module_placement APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase14_control_module_placement/config"
)
set_property(TEST test_phase14_control_module_placement APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORM=set:offscreen"
    "PHOSPHOR_CONTROL_SOCKET=unset:"
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_phase14_control_module
    test_phase14_control_module.cpp
)
target_link_libraries(test_phase14_control_module
    PRIVATE
        phosphor_control_module_core
        phosphor_core
        phosphor_scripting
        phosphor_session
        phosphor_ipc_targets
        PhosphorIpc::PhosphorIpc
        Qt6::Network
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase14_control_module PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase14_control_module COMMAND test_phase14_control_module)
phosphor_configure_test_properties(test_phase14_control_module)
set_property(TEST test_phase14_control_module APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase14_control_module/config"
)
set_property(TEST test_phase14_control_module APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORM=set:offscreen"
    "PHOSPHOR_CONTROL_SOCKET=unset:"
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_phase14_control_module_screens
    test_phase14_control_module_screens.cpp
)
target_link_libraries(test_phase14_control_module_screens
    PRIVATE
        phosphor_control_module_core
        phosphor_core
        phosphor_session
        phosphor_ipc_targets
        PhosphorIpc::PhosphorIpc
        Qt6::Network
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase14_control_module_screens PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase14_control_module_screens COMMAND test_phase14_control_module_screens)
phosphor_configure_test_properties(test_phase14_control_module_screens)
# Two functions wait until the time for an answer is over.
set_tests_properties(test_phase14_control_module_screens PROPERTIES TIMEOUT 120)
set_property(TEST test_phase14_control_module_screens APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase14_control_module_screens/config"
)
set_property(TEST test_phase14_control_module_screens APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORM=set:offscreen"
    "PHOSPHOR_CONTROL_SOCKET=unset:"
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_phase14_control_module_extensions
    test_phase14_control_module_extensions.cpp
)
target_link_libraries(test_phase14_control_module_extensions
    PRIVATE
        phosphor_core
        phosphor_session
        phosphor_control_module_core
        phosphor_control_module_qml
        phosphor_control_module_qmlplugin
        PhosphorSettings::PhosphorSettingsQml
        PhosphorSettingsQmlplugin
        PhosphorDesignQmlplugin
        PhosphorStyleQmlplugin
        PhosphorControlQmlplugin
        PhosphorControl::PhosphorControl
        PhosphorIpc::PhosphorIpc
        Qt6::Quick
        Qt6::QuickControls2
        Qt6::Test
)
target_compile_definitions(test_phase14_control_module_extensions
    PRIVATE
        PHOSPHOR_MODULE_METADATA_PATH="${PROJECT_SOURCE_DIR}/settings/modules/phosphor/phosphor-module.json"
        PHOSPHOR_MODULE_QML_DIR="${PROJECT_SOURCE_DIR}/settings/modules/phosphor/qml"
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase14_control_module_extensions PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase14_control_module_extensions COMMAND test_phase14_control_module_extensions)
phosphor_configure_test_properties(test_phase14_control_module_extensions)
set_property(TEST test_phase14_control_module_extensions APPEND PROPERTY ENVIRONMENT
    "PHOSPHOR_CONTROL_SOCKET="
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase14_control_module_extensions/config"
)
set_property(TEST test_phase14_control_module_extensions APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORM=set:offscreen"
    "QSG_RHI_BACKEND=set:software"
    "QT_QPA_PLATFORMTHEME=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_phase14_control_module_wave1_pages
    test_phase14_control_module_wave1_pages.cpp
)
target_link_libraries(test_phase14_control_module_wave1_pages
    PRIVATE
        phosphor_control_module_core
        phosphor_control_module_qml
        phosphor_control_module_qmlplugin
        PhosphorControl::PhosphorControl
        PhosphorControl::PhosphorControlQml
        PhosphorControlQmlplugin
        PhosphorDesign::PhosphorDesignQml
        PhosphorDesignQmlplugin
        PhosphorSettings::PhosphorSettingsQml
        PhosphorSettingsQmlplugin
        PhosphorStyle::PhosphorStyleQml
        PhosphorStyleQmlplugin
        Qt6::Core
        Qt6::Gui
        Qt6::Qml
        Qt6::Quick
        Qt6::QuickControls2
        Qt6::Test
)
target_compile_definitions(test_phase14_control_module_wave1_pages
    PRIVATE
        PHOSPHOR_CONTROL_MODULE_QML_DIR="${PROJECT_SOURCE_DIR}/settings/modules/phosphor/qml"
        PHOSPHOR_MODULE_JSON_PATH="${PROJECT_SOURCE_DIR}/settings/modules/phosphor/phosphor-module.json"
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase14_control_module_wave1_pages PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase14_control_module_wave1_pages COMMAND test_phase14_control_module_wave1_pages)
phosphor_configure_test_properties(test_phase14_control_module_wave1_pages)
set_property(TEST test_phase14_control_module_wave1_pages APPEND PROPERTY ENVIRONMENT
    "PHOSPHOR_CONTROL_SOCKET="
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase14_control_module_wave1_pages/config"
)
set_property(TEST test_phase14_control_module_wave1_pages APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORM=set:offscreen"
    "QSG_RHI_BACKEND=set:software"
    "QT_QPA_PLATFORMTHEME=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_phase14_control_module_wave2_pages
    test_phase14_control_module_wave2_pages.cpp
)
target_link_libraries(test_phase14_control_module_wave2_pages
    PRIVATE
        phosphor_control_module_core
        phosphor_control_module_qml
        phosphor_control_module_qmlplugin
        PhosphorSettings::PhosphorSettingsQml
        PhosphorSettingsQmlplugin
        PhosphorDesignQmlplugin
        PhosphorStyleQmlplugin
        PhosphorControlQmlplugin
        PhosphorControl::PhosphorControl
        Qt6::Quick
        Qt6::QuickControls2
        Qt6::Test
)
target_compile_definitions(test_phase14_control_module_wave2_pages
    PRIVATE
        PHOSPHOR_MODULE_METADATA_PATH="${PROJECT_SOURCE_DIR}/settings/modules/phosphor/phosphor-module.json"
        PHOSPHOR_MODULE_QML_DIR="${PROJECT_SOURCE_DIR}/settings/modules/phosphor/qml"
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase14_control_module_wave2_pages PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase14_control_module_wave2_pages COMMAND test_phase14_control_module_wave2_pages)
phosphor_configure_test_properties(test_phase14_control_module_wave2_pages)
set_property(TEST test_phase14_control_module_wave2_pages APPEND PROPERTY ENVIRONMENT
    "PHOSPHOR_CONTROL_SOCKET="
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase14_control_module_wave2_pages/config"
)
set_property(TEST test_phase14_control_module_wave2_pages APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORM=set:offscreen"
    "QSG_RHI_BACKEND=set:software"
    "QT_QPA_PLATFORMTHEME=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_phase14_control_module_wave3_pages
    test_phase14_control_module_wave3_pages.cpp
)
target_link_libraries(test_phase14_control_module_wave3_pages
    PRIVATE
        phosphor_control_module_core
        phosphor_control_module_qml
        phosphor_control_module_qmlplugin
        PhosphorControl::PhosphorControl
        PhosphorControl::PhosphorControlQml
        PhosphorControlQmlplugin
        PhosphorDesign::PhosphorDesignQml
        PhosphorDesignQmlplugin
        PhosphorIpc::PhosphorIpc
        PhosphorSettings::PhosphorSettingsQml
        PhosphorSettingsQmlplugin
        PhosphorStyle::PhosphorStyleQml
        PhosphorStyleQmlplugin
        Qt6::Core
        Qt6::Gui
        Qt6::Qml
        Qt6::Quick
        Qt6::QuickControls2
        Qt6::Test
)
target_compile_definitions(test_phase14_control_module_wave3_pages
    PRIVATE
        PHOSPHOR_CONTROL_MODULE_QML_DIR="${PROJECT_SOURCE_DIR}/settings/modules/phosphor/qml"
        PHOSPHOR_MODULE_JSON_PATH="${PROJECT_SOURCE_DIR}/settings/modules/phosphor/phosphor-module.json"
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase14_control_module_wave3_pages PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase14_control_module_wave3_pages COMMAND test_phase14_control_module_wave3_pages)
phosphor_configure_test_properties(test_phase14_control_module_wave3_pages)
set_property(TEST test_phase14_control_module_wave3_pages APPEND PROPERTY ENVIRONMENT
    "PHOSPHOR_CONTROL_SOCKET="
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase14_control_module_wave3_pages/config"
)
set_property(TEST test_phase14_control_module_wave3_pages APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORM=set:offscreen"
    "QSG_RHI_BACKEND=set:software"
    "QT_QPA_PLATFORMTHEME=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_phase14_control_module_tabs
    test_phase14_control_module_tabs.cpp
)
target_link_libraries(test_phase14_control_module_tabs
    PRIVATE
        phosphor_control_module_core
        phosphor_control_module_qml
        phosphor_control_module_qmlplugin
        PhosphorControl::PhosphorControl
        PhosphorControl::PhosphorControlQml
        PhosphorControlQmlplugin
        PhosphorDesign::PhosphorDesignQml
        PhosphorDesignQmlplugin
        PhosphorIpc::PhosphorIpc
        PhosphorSettings::PhosphorSettingsQml
        PhosphorSettingsQmlplugin
        PhosphorStyle::PhosphorStyleQml
        PhosphorStyleQmlplugin
        Qt6::Core
        Qt6::Gui
        Qt6::Qml
        Qt6::Quick
        Qt6::QuickControls2
        Qt6::Test
)
target_compile_definitions(test_phase14_control_module_tabs
    PRIVATE
        PHOSPHOR_CONTROL_MODULE_QML_DIR="${PROJECT_SOURCE_DIR}/settings/modules/phosphor/qml"
        PHOSPHOR_MODULE_JSON_PATH="${PROJECT_SOURCE_DIR}/settings/modules/phosphor/phosphor-module.json"
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase14_control_module_tabs PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase14_control_module_tabs COMMAND test_phase14_control_module_tabs)
phosphor_configure_test_properties(test_phase14_control_module_tabs)
set_property(TEST test_phase14_control_module_tabs APPEND PROPERTY ENVIRONMENT
    "PHOSPHOR_CONTROL_SOCKET="
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase14_control_module_tabs/config"
)
set_property(TEST test_phase14_control_module_tabs APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORM=set:offscreen"
    "QSG_RHI_BACKEND=set:software"
    "QT_QPA_PLATFORMTHEME=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_phase14_render_graph
    test_phase14_render_graph.cpp
)
target_link_libraries(test_phase14_render_graph
    PRIVATE
        phosphor_core
        phosphor_qpa
        phosphor_gpu
        Qt6::Gui
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase14_render_graph PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase14_render_graph COMMAND test_phase14_render_graph)
phosphor_configure_test_properties(test_phase14_render_graph)
set_property(TEST test_phase14_render_graph APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase14_render_graph/config"
)
set_property(TEST test_phase14_render_graph APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_phase14_shader_lifting
    test_phase14_shader_lifting.cpp
)
add_dependencies(test_phase14_shader_lifting phosphor_wayland_backend)
target_compile_definitions(test_phase14_shader_lifting
    PRIVATE
        "PHOSPHOR_SURFACE_PACKS_DIR=\"${PHOSPHOR_SURFACE_PACKS_DIR}\""
        "PHOSPHOR_ANIMATION_PACKS_DIR=\"${PHOSPHOR_ANIMATION_PACKS_DIR}\""
)
target_link_libraries(test_phase14_shader_lifting
    PRIVATE
        phosphor_core
        phosphor_qpa
        phosphor_gpu
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Gui
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase14_shader_lifting PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase14_shader_lifting COMMAND test_phase14_shader_lifting)
phosphor_configure_test_properties(test_phase14_shader_lifting)
set_tests_properties(test_phase14_shader_lifting PROPERTIES TIMEOUT 180)
set_property(TEST test_phase14_shader_lifting APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase14_shader_lifting/config"
    "PHOSPHOR_DISABLE_SHADER_DISK_CACHE=1"
)
set_property(TEST test_phase14_shader_lifting APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_phase14_transform3d_cube
    test_phase14_transform3d_cube.cpp
)
add_dependencies(test_phase14_transform3d_cube phosphor_wayland_backend)
target_compile_definitions(test_phase14_transform3d_cube
    PRIVATE
        "PHOSPHOR_SURFACE_PACKS_DIR=\"${PHOSPHOR_SURFACE_PACKS_DIR}\""
)
target_link_libraries(test_phase14_transform3d_cube
    PRIVATE
        phosphor_core
        phosphor_qpa
        phosphor_gpu
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Gui
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase14_transform3d_cube PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase14_transform3d_cube COMMAND test_phase14_transform3d_cube)
phosphor_configure_test_properties(test_phase14_transform3d_cube)
set_tests_properties(test_phase14_transform3d_cube PROPERTIES TIMEOUT 180)
set_property(TEST test_phase14_transform3d_cube APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase14_transform3d_cube/config"
    "PHOSPHOR_DISABLE_SHADER_DISK_CACHE=1"
)
set_property(TEST test_phase14_transform3d_cube APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_phase14_tracy_bench
    test_phase14_tracy_bench.cpp
)
add_dependencies(test_phase14_tracy_bench phosphor_bench_frame)
target_compile_definitions(test_phase14_tracy_bench
    PRIVATE
        "PHOSPHOR_BENCH_FRAME_PATH=\"$<TARGET_FILE:phosphor_bench_frame>\""
)
target_link_libraries(test_phase14_tracy_bench
    PRIVATE
        phosphor_core
        phosphor_qpa
        phosphor_gpu
        Qt6::Gui
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase14_tracy_bench PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase14_tracy_bench COMMAND test_phase14_tracy_bench)
phosphor_configure_test_properties(test_phase14_tracy_bench)
set_tests_properties(test_phase14_tracy_bench PROPERTIES TIMEOUT 180)
set_property(TEST test_phase14_tracy_bench APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase14_tracy_bench/config"
    "PHOSPHOR_DISABLE_SHADER_DISK_CACHE=1"
)
set_property(TEST test_phase14_tracy_bench APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

set(TEST_PHASE14_WS_EXTRA_HEADERS)
if(DEFINED TEST_EXT_WORKSPACE_CLIENT_HDR)
    list(APPEND TEST_PHASE14_WS_EXTRA_HEADERS "${TEST_EXT_WORKSPACE_CLIENT_HDR}")
endif()

add_executable(test_phase14_workspaces
    test_phase14_workspaces.cpp
    ${TEST_PHASE14_WS_EXTRA_HEADERS}
)
target_include_directories(test_phase14_workspaces
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_phase14_workspaces
    PRIVATE
        phosphor_core
        phosphor_session
        phosphor_qpa
        phosphor_placement
        phosphor_ipc_targets
        PhosphorIpc::PhosphorIpc
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Gui
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_phase14_workspaces PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_phase14_workspaces COMMAND test_phase14_workspaces)
phosphor_configure_test_properties(test_phase14_workspaces)
set_property(TEST test_phase14_workspaces APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_phase14_workspaces/config"
)
set_property(TEST test_phase14_workspaces APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_touchpad_gestures
    test_touchpad_gestures.cpp
    "${TEST_POINTER_GESTURES_CLIENT_HDR}"
)
add_dependencies(test_touchpad_gestures phosphor_wayland_backend)
target_include_directories(test_touchpad_gestures
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_touchpad_gestures
    PRIVATE
        phosphor_core
        phosphor_gpu
        phosphor_qpa
        phosphor_placement
        PhosphorEngine::PhosphorEngine
        PhosphorEngineRuntime::PhosphorEngineRuntime
        PhosphorZones::PhosphorZones
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Gui
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_touchpad_gestures PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
phosphor_add_split_test(test_touchpad_gestures 3 "^    void [A-Za-z0-9]+\\(\\);$")
foreach(entry 1 2 3 functions)
    set_property(TEST test_touchpad_gestures.${entry} APPEND PROPERTY ENVIRONMENT
        "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_touchpad_gestures.${entry}/config"
        "PHOSPHOR_DISABLE_SHADER_DISK_CACHE=1"
    )
    set_property(TEST test_touchpad_gestures.${entry} APPEND PROPERTY ENVIRONMENT_MODIFICATION
        "QT_QPA_PLATFORMTHEME=unset:"
        "QSG_RHI_BACKEND=unset:"
        "XDG_SESSION_ID=unset:"
    )
endforeach()

add_executable(test_native_overview
    test_native_overview.cpp
    "${TEST_WLR_LAYER_SHELL_CLIENT_HDR}"
)
add_dependencies(test_native_overview phosphor_wayland_backend)
target_include_directories(test_native_overview
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_native_overview
    PRIVATE
        phosphor_core
        phosphor_qpa
        phosphor_gpu
        phosphor_session
        phosphor_ipc_targets
        PhosphorIpc::PhosphorIpc
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Gui
        Qt6::Network
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_native_overview PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_native_overview COMMAND test_native_overview)
phosphor_configure_test_properties(test_native_overview)
set_property(TEST test_native_overview APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_native_overview/config"
    "PHOSPHOR_DISABLE_SHADER_DISK_CACHE=1"
)
set_property(TEST test_native_overview APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_input_triggers
    test_input_triggers.cpp
    "${TEST_POINTER_GESTURES_CLIENT_HDR}"
    "${TEST_SHORTCUTS_INHIBIT_CLIENT_HDR}"
)
add_dependencies(test_input_triggers phosphor_wayland_backend)
target_include_directories(test_input_triggers
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_input_triggers
    PRIVATE
        phosphor_core
        phosphor_session
        phosphor_ipc_targets
        PhosphorIpc::PhosphorIpc
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Core
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_input_triggers PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_input_triggers COMMAND test_input_triggers)
phosphor_configure_test_properties(test_input_triggers)
set_property(TEST test_input_triggers APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_input_triggers/config"
    "PHOSPHOR_DISABLE_SHADER_DISK_CACHE=1"
)
set_property(TEST test_input_triggers APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_global_shortcuts
    test_global_shortcuts.cpp
    "${TEST_SHORTCUTS_INHIBIT_CLIENT_HDR}"
)
add_dependencies(test_global_shortcuts phosphor_wayland_backend)
target_include_directories(test_global_shortcuts
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_global_shortcuts
    PRIVATE
        phosphor_core
        phosphor_input
        phosphor_ipc_targets
        PhosphorIpc::PhosphorIpc
        PhosphorShortcuts::PhosphorShortcuts
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        PkgConfig::XKBCOMMON
        Qt6::Core
        Qt6::Gui
        Qt6::Network
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_global_shortcuts PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_global_shortcuts COMMAND test_global_shortcuts)
phosphor_configure_test_properties(test_global_shortcuts)
set_property(TEST test_global_shortcuts APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-env/test_global_shortcuts/config"
    "PHOSPHOR_DISABLE_SHADER_DISK_CACHE=1"
)
set_property(TEST test_global_shortcuts APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_placement_drop_proxy
    test_placement_drop_proxy.cpp
)
add_dependencies(test_placement_drop_proxy phosphor_wayland_backend)
target_link_libraries(test_placement_drop_proxy
    PRIVATE
        phosphor_core
        phosphor_qpa
        phosphor_placement
        PhosphorCompositor::PhosphorCompositor
        PhosphorEngine::PhosphorEngine
        PhosphorEngineRuntime::PhosphorEngineRuntime
        PhosphorIpc::PhosphorIpc
        PhosphorPlacementIpcHost::PhosphorPlacementIpcHost
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Gui
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_placement_drop_proxy PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
if(NOT PHOSPHOR_ENGINE_LIBS_DATA_DIR OR NOT EXISTS "${PHOSPHOR_ENGINE_LIBS_DATA_DIR}/algorithms")
    message(FATAL_ERROR
        "PHOSPHOR_ENGINE_LIBS_DATA_DIR is not set or lacks algorithms/: "
        "the phosphor-engine-libs tree this build adds must export its data/ directory.")
endif()
target_compile_definitions(test_placement_drop_proxy
    PRIVATE "PHOSPHOR_ENGINE_DATA_DIR=\"${PHOSPHOR_ENGINE_LIBS_DATA_DIR}\""
)
add_test(NAME test_placement_drop_proxy COMMAND test_placement_drop_proxy)
phosphor_configure_test_properties(test_placement_drop_proxy)
set_property(TEST test_placement_drop_proxy APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_placement_drop_proxy/config"
    "PHOSPHOR_DISABLE_SHADER_DISK_CACHE=1"
)
set_property(TEST test_placement_drop_proxy APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

# The switches of a --test-mode Phosphor (--session-bus, --animations, config.reload of the engine settings), the config
# file that changes while the session is locked, the version of the programs, and the test recording.
# The test starts the phosphor binary on a private session bus of its own.
add_executable(test_test_mode
    test_test_mode.cpp
    "${TEST_SESSION_LOCK_CLIENT_HDR}"
)
add_dependencies(test_test_mode phosphor phosphorctl)
target_include_directories(test_test_mode
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_test_mode
    PRIVATE
        phosphor_core
        phosphor_gpu
        phosphor_session
        PkgConfig::WAYLAND_CLIENT
        Qt6::Core
        Qt6::DBus
        Qt6::Test
)
target_compile_definitions(test_test_mode
    PRIVATE
        PHOSPHOR_PROJECT_VERSION="${PROJECT_VERSION}"
        PHOSPHOR_BINARY_PATH="$<TARGET_FILE:phosphor>"
        PHOSPHORCTL_BINARY_PATH="$<TARGET_FILE:phosphorctl>"
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_test_mode PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
find_program(PHOSPHOR_DBUS_RUN_SESSION dbus-run-session)
set(test_test_mode_private_bus OFF)
if(PHOSPHOR_DBUS_RUN_SESSION AND EXISTS "${PHOSPHOR_LIBS_CMAKE_DIR}/test-session-bus.conf")
    add_test(NAME test_test_mode
        COMMAND "${PHOSPHOR_DBUS_RUN_SESSION}"
                "--config-file=${PHOSPHOR_LIBS_CMAKE_DIR}/test-session-bus.conf"
                "--"
                "$<TARGET_FILE:test_test_mode>"
    )
    set(test_test_mode_private_bus ON)
else()
    # The session bus cases then fail with a message that names the missing dbus-run-session.
    message(WARNING "test_test_mode cannot start a private bus, because dbus-run-session or "
                    "test-session-bus.conf is missing")
    add_test(NAME test_test_mode COMMAND test_test_mode)
endif()
phosphor_configure_test_properties(test_test_mode)
phosphor_allow_late_answers(test_test_mode)
set_property(TEST test_test_mode APPEND PROPERTY ENVIRONMENT "PHOSPHOR_DISABLE_SHADER_DISK_CACHE=1")
if(test_test_mode_private_bus)
    # The test trusts DBUS_SESSION_BUS_ADDRESS only with this mark. Outside ctest, the bus may be the user's own.
    set_property(TEST test_test_mode APPEND PROPERTY ENVIRONMENT "PHOSPHOR_TEST_PRIVATE_BUS=1")
endif()
# No Qt plugin of the child processes may reach a bus or a display of the user's desktop.
set_property(TEST test_test_mode APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

# The notifications of Phosphor, with a notification server of the test on a private session bus.
add_executable(test_desktop_notifier
    test_desktop_notifier.cpp
)
target_link_libraries(test_desktop_notifier
    PRIVATE
        phosphor_session
        Qt6::Core
        Qt6::DBus
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_desktop_notifier PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
set(test_desktop_notifier_private_bus OFF)
if(PHOSPHOR_DBUS_RUN_SESSION AND EXISTS "${PHOSPHOR_LIBS_CMAKE_DIR}/test-session-bus.conf")
    add_test(NAME test_desktop_notifier
        COMMAND "${PHOSPHOR_DBUS_RUN_SESSION}"
                "--config-file=${PHOSPHOR_LIBS_CMAKE_DIR}/test-session-bus.conf"
                "--"
                "$<TARGET_FILE:test_desktop_notifier>"
    )
    set(test_desktop_notifier_private_bus ON)
else()
    # The test then fails with a message that names the missing private bus.
    message(WARNING "test_desktop_notifier cannot start a private bus, because dbus-run-session or "
                    "test-session-bus.conf is missing")
    add_test(NAME test_desktop_notifier COMMAND test_desktop_notifier)
endif()
phosphor_configure_test_properties(test_desktop_notifier)
if(test_desktop_notifier_private_bus)
    set_property(TEST test_desktop_notifier APPEND PROPERTY ENVIRONMENT "PHOSPHOR_TEST_PRIVATE_BUS=1")
endif()

# Live org.freedesktop.ScreenSaver D-Bus integration test on a private session bus.
add_executable(test_session_screensaver
    test_session_screensaver.cpp
)
target_link_libraries(test_session_screensaver
    PRIVATE
        phosphor_core
        phosphor_session
        Qt6::Core
        Qt6::DBus
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_session_screensaver PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
set(test_session_screensaver_private_bus OFF)
if(PHOSPHOR_DBUS_RUN_SESSION AND EXISTS "${PHOSPHOR_LIBS_CMAKE_DIR}/test-session-bus.conf")
    add_test(NAME test_session_screensaver
        COMMAND "${PHOSPHOR_DBUS_RUN_SESSION}"
                "--config-file=${PHOSPHOR_LIBS_CMAKE_DIR}/test-session-bus.conf"
                "--"
                "$<TARGET_FILE:test_session_screensaver>"
    )
    set(test_session_screensaver_private_bus ON)
else()
    message(WARNING "test_session_screensaver cannot start a private bus, because dbus-run-session or "
                    "test-session-bus.conf is missing")
    add_test(NAME test_session_screensaver COMMAND test_session_screensaver)
endif()
phosphor_configure_test_properties(test_session_screensaver)
if(test_session_screensaver_private_bus)
    set_property(TEST test_session_screensaver APPEND PROPERTY ENVIRONMENT "PHOSPHOR_TEST_PRIVATE_BUS=1")
endif()
set_property(TEST test_session_screensaver APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

# The logind LockedHint, with a fake logind on a private bus.
add_executable(test_session_locked_hint
    test_session_locked_hint.cpp
)
target_link_libraries(test_session_locked_hint
    PRIVATE
        phosphor_core
        phosphor_session
        Qt6::Core
        Qt6::DBus
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_session_locked_hint PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
set(test_session_locked_hint_private_bus OFF)
if(PHOSPHOR_DBUS_RUN_SESSION AND EXISTS "${PHOSPHOR_LIBS_CMAKE_DIR}/test-session-bus.conf")
    add_test(NAME test_session_locked_hint
        COMMAND "${PHOSPHOR_DBUS_RUN_SESSION}"
                "--config-file=${PHOSPHOR_LIBS_CMAKE_DIR}/test-session-bus.conf"
                "--"
                "$<TARGET_FILE:test_session_locked_hint>"
    )
    set(test_session_locked_hint_private_bus ON)
else()
    message(WARNING "test_session_locked_hint cannot start a private bus, because dbus-run-session or "
                    "test-session-bus.conf is missing")
    add_test(NAME test_session_locked_hint COMMAND test_session_locked_hint)
endif()
phosphor_configure_test_properties(test_session_locked_hint)
if(test_session_locked_hint_private_bus)
    set_property(TEST test_session_locked_hint APPEND PROPERTY ENVIRONMENT "PHOSPHOR_TEST_PRIVATE_BUS=1")
endif()
set_property(TEST test_session_locked_hint APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

# The bridge to a screen reader, with a fake accessibility bus on a private bus.
add_executable(test_accessibility_bridge
    test_accessibility_bridge.cpp
)
target_link_libraries(test_accessibility_bridge
    PRIVATE
        phosphor_core
        phosphor_qpa
        Qt6::Core
        Qt6::DBus
        Qt6::Gui
        Qt6::Qml
        Qt6::Quick
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_accessibility_bridge PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
set(test_accessibility_bridge_private_bus OFF)
if(PHOSPHOR_DBUS_RUN_SESSION AND EXISTS "${PHOSPHOR_LIBS_CMAKE_DIR}/test-session-bus.conf")
    # The same private bus, with two services that it can start. The accessibility bus only leaves a file, which shows
    # that Phosphor does not start the real one. The registry never answers, so a program that waits for it stops. Both
    # end with an error, because the bus keeps the calls for a service that ends without one.
    set(test_accessibility_bridge_dir "${CMAKE_BINARY_DIR}/test-xdg/test_accessibility_bridge/bus")
    file(MAKE_DIRECTORY "${test_accessibility_bridge_dir}/services")
    file(READ "${PHOSPHOR_LIBS_CMAKE_DIR}/test-session-bus.conf" test_accessibility_bridge_conf)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${PHOSPHOR_LIBS_CMAKE_DIR}/test-session-bus.conf")
    string(REPLACE "<type>session</type>"
        "<type>session</type><servicedir>${test_accessibility_bridge_dir}/services</servicedir>"
        test_accessibility_bridge_conf "${test_accessibility_bridge_conf}")
    if(NOT test_accessibility_bridge_conf MATCHES "/services</servicedir>")
        message(FATAL_ERROR "test-session-bus.conf has no <type>session</type>, so test_accessibility_bridge gets no "
                            "service directory")
    endif()
    file(WRITE "${test_accessibility_bridge_dir}/session.conf" "${test_accessibility_bridge_conf}")
    file(WRITE "${test_accessibility_bridge_dir}/services/org.a11y.Bus.service"
        "[D-BUS Service]\nName=org.a11y.Bus\nExec=/bin/sh -c \"touch '${test_accessibility_bridge_dir}/started'; exit 1\"\n")
    file(WRITE "${test_accessibility_bridge_dir}/services/org.a11y.atspi.Registry.service"
        "[D-BUS Service]\nName=org.a11y.atspi.Registry\nExec=/bin/sh -c \"sleep 8; exit 1\"\n")
    add_test(NAME test_accessibility_bridge
        COMMAND "${PHOSPHOR_DBUS_RUN_SESSION}"
                "--config-file=${test_accessibility_bridge_dir}/session.conf"
                "--"
                "$<TARGET_FILE:test_accessibility_bridge>"
    )
    set(test_accessibility_bridge_private_bus ON)
else()
    message(WARNING "test_accessibility_bridge cannot start a private bus, because dbus-run-session or "
                    "test-session-bus.conf is missing")
    add_test(NAME test_accessibility_bridge COMMAND test_accessibility_bridge)
endif()
phosphor_configure_test_properties(test_accessibility_bridge)
if(test_accessibility_bridge_private_bus)
    set_property(TEST test_accessibility_bridge APPEND PROPERTY ENVIRONMENT
        "PHOSPHOR_TEST_PRIVATE_BUS=1"
        "PHOSPHOR_TEST_BUS_STARTED=${test_accessibility_bridge_dir}/started")
endif()
set_property(TEST test_accessibility_bridge APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

set(TEST_PROTOCOL_UPGRADES_EXTRA_HEADERS
    "${TEST_POINTER_CONSTRAINTS_CLIENT_HDR}"
    "${TEST_WLR_LAYER_SHELL_CLIENT_HDR}"
    "${TEST_TEXT_INPUT_V3_CLIENT_HDR}"
)
if(DEFINED TEST_COLOR_MANAGEMENT_CLIENT_HDR)
    list(APPEND TEST_PROTOCOL_UPGRADES_EXTRA_HEADERS "${TEST_COLOR_MANAGEMENT_CLIENT_HDR}")
endif()

add_executable(test_wayland_protocol_upgrades
    test_wayland_protocol_upgrades.cpp
    ${TEST_PROTOCOL_UPGRADES_EXTRA_HEADERS}
)
add_dependencies(test_wayland_protocol_upgrades phosphor_wayland_backend)
target_include_directories(test_wayland_protocol_upgrades
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_wayland_protocol_upgrades
    PRIVATE
        phosphor_core
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_wayland_protocol_upgrades PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_wayland_protocol_upgrades COMMAND test_wayland_protocol_upgrades)
phosphor_configure_test_properties(test_wayland_protocol_upgrades)

add_executable(test_session_management
    test_session_management.cpp
)
add_dependencies(test_session_management phosphor_wayland_backend)
if(TARGET phosphor_test_xdg_session_management_client_header)
    add_dependencies(test_session_management phosphor_test_xdg_session_management_client_header)
endif()
target_link_libraries(test_session_management
    PRIVATE
        phosphor_core
        phosphor_qpa
        phosphor_placement
        PhosphorEngineRuntime::PhosphorEngineRuntime
        PhosphorTileEngine::PhosphorTileEngine
        PhosphorTiles::PhosphorTiles
        PhosphorZones::PhosphorZones
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Core
        Qt6::Gui
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_session_management PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_session_management COMMAND test_session_management)
phosphor_configure_test_properties(test_session_management)
set_property(TEST test_session_management APPEND PROPERTY ENVIRONMENT
    "XDG_CONFIG_DIRS=${CMAKE_BINARY_DIR}/test-xdg/test_session_management/config"
)
set_property(TEST test_session_management APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_popup_placement
    test_popup_placement.cpp
    "${TEST_SESSION_LOCK_CLIENT_HDR}"
    "${TEST_TEXT_INPUT_V3_CLIENT_HDR}"
    "${TEST_WLR_FOREIGN_TOPLEVEL_CLIENT_HDR}"
    "${TEST_WLR_LAYER_SHELL_CLIENT_HDR}"
    "${TEST_XDG_ACTIVATION_CLIENT_HDR}"
)
add_dependencies(test_popup_placement phosphor_wayland_backend)
target_include_directories(test_popup_placement
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_popup_placement
    PRIVATE
        phosphor_core
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Core
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_popup_placement PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_popup_placement COMMAND test_popup_placement)
phosphor_configure_test_properties(test_popup_placement)

add_executable(test_floating_placement
    test_floating_placement.cpp
    "${TEST_WLR_LAYER_SHELL_CLIENT_HDR}"
)
add_dependencies(test_floating_placement phosphor_wayland_backend)
target_include_directories(test_floating_placement
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_floating_placement
    PRIVATE
        phosphor_core
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Core
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_floating_placement PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_floating_placement COMMAND test_floating_placement)
phosphor_configure_test_properties(test_floating_placement)

add_executable(test_stacking
    test_stacking.cpp
    "${TEST_SESSION_LOCK_CLIENT_HDR}"
    "${TEST_TEXT_INPUT_V3_CLIENT_HDR}"
    "${TEST_WLR_FOREIGN_TOPLEVEL_CLIENT_HDR}"
    "${TEST_WLR_LAYER_SHELL_CLIENT_HDR}"
    "${TEST_XDG_ACTIVATION_CLIENT_HDR}"
)
add_dependencies(test_stacking phosphor_wayland_backend)
target_include_directories(test_stacking
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_stacking
    PRIVATE
        phosphor_core
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Core
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_stacking PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_stacking COMMAND test_stacking)
phosphor_configure_test_properties(test_stacking)

if(TEST_FIFO_CLIENT_HDR AND TEST_COMMIT_TIMING_CLIENT_HDR)
    add_executable(test_waiting_commits
        test_waiting_commits.cpp
        "${TEST_COMMIT_TIMING_CLIENT_HDR}"
        "${TEST_FIFO_CLIENT_HDR}"
        "${TEST_SESSION_LOCK_CLIENT_HDR}"
        "${TEST_TEXT_INPUT_V3_CLIENT_HDR}"
        "${TEST_WLR_FOREIGN_TOPLEVEL_CLIENT_HDR}"
        "${TEST_WLR_LAYER_SHELL_CLIENT_HDR}"
        "${TEST_XDG_ACTIVATION_CLIENT_HDR}"
    )
    add_dependencies(test_waiting_commits phosphor_wayland_backend)
    target_include_directories(test_waiting_commits
        PRIVATE
            "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
    )
    target_link_libraries(test_waiting_commits
        PRIVATE
            phosphor_core
            PkgConfig::WAYLAND_SERVER
            PkgConfig::WAYLAND_CLIENT
            Qt6::Core
            Qt6::Test
    )
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(test_waiting_commits PRIVATE
            -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
        )
    endif()
    add_test(NAME test_waiting_commits COMMAND test_waiting_commits)
    phosphor_configure_test_properties(test_waiting_commits)
endif()

add_executable(test_drag_icon
    test_drag_icon.cpp
    "${TEST_SESSION_LOCK_CLIENT_HDR}"
    "${TEST_TEXT_INPUT_V3_CLIENT_HDR}"
    "${TEST_WLR_FOREIGN_TOPLEVEL_CLIENT_HDR}"
    "${TEST_WLR_LAYER_SHELL_CLIENT_HDR}"
    "${TEST_XDG_ACTIVATION_CLIENT_HDR}"
)
add_dependencies(test_drag_icon phosphor_wayland_backend)
target_include_directories(test_drag_icon
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_drag_icon
    PRIVATE
        phosphor_core
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Core
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_drag_icon PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_drag_icon COMMAND test_drag_icon)
phosphor_configure_test_properties(test_drag_icon)

add_executable(test_drag_modifiers
    test_drag_modifiers.cpp
)
add_dependencies(test_drag_modifiers phosphor_wayland_backend)
target_include_directories(test_drag_modifiers
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_drag_modifiers
    PRIVATE
        phosphor_core
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Core
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_drag_modifiers PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_drag_modifiers COMMAND test_drag_modifiers)
phosphor_configure_test_properties(test_drag_modifiers)

add_executable(test_focus_while_locked
    test_focus_while_locked.cpp
    "${TEST_SESSION_LOCK_CLIENT_HDR}"
    "${TEST_TEXT_INPUT_V3_CLIENT_HDR}"
    "${TEST_VKB_CLIENT_HDR}"
    "${TEST_WLR_FOREIGN_TOPLEVEL_CLIENT_HDR}"
    "${TEST_WLR_LAYER_SHELL_CLIENT_HDR}"
    "${TEST_XDG_ACTIVATION_CLIENT_HDR}"
)
add_dependencies(test_focus_while_locked phosphor_wayland_backend)
target_include_directories(test_focus_while_locked
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_focus_while_locked
    PRIVATE
        phosphor_core
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Core
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_focus_while_locked PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_focus_while_locked COMMAND test_focus_while_locked)
phosphor_configure_test_properties(test_focus_while_locked)

add_executable(test_focus_desktop
    test_focus_desktop.cpp
    "${TEST_SESSION_LOCK_CLIENT_HDR}"
    "${TEST_TEXT_INPUT_V3_CLIENT_HDR}"
    "${TEST_WLR_FOREIGN_TOPLEVEL_CLIENT_HDR}"
    "${TEST_WLR_LAYER_SHELL_CLIENT_HDR}"
    "${TEST_XDG_ACTIVATION_CLIENT_HDR}"
)
add_dependencies(test_focus_desktop phosphor_wayland_backend)
target_include_directories(test_focus_desktop
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_focus_desktop
    PRIVATE
        phosphor_core
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Core
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_focus_desktop PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_focus_desktop COMMAND test_focus_desktop)
phosphor_configure_test_properties(test_focus_desktop)

add_executable(test_session_lock_takeover
    test_session_lock_takeover.cpp
    "${TEST_SESSION_LOCK_CLIENT_HDR}"
    "${TEST_TEXT_INPUT_V3_CLIENT_HDR}"
    "${TEST_WLR_FOREIGN_TOPLEVEL_CLIENT_HDR}"
    "${TEST_WLR_LAYER_SHELL_CLIENT_HDR}"
    "${TEST_XDG_ACTIVATION_CLIENT_HDR}"
)
add_dependencies(test_session_lock_takeover phosphor_wayland_backend)
target_include_directories(test_session_lock_takeover
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_session_lock_takeover
    PRIVATE
        phosphor_core
        phosphor_ipc_targets
        phosphor_session
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Core
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_session_lock_takeover PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_session_lock_takeover COMMAND test_session_lock_takeover)
phosphor_configure_test_properties(test_session_lock_takeover)

# Every function of every IPC target: its errors, and what it does while the session is locked.
add_executable(test_ipc_contract
    test_ipc_contract.cpp
    "${TEST_SESSION_LOCK_CLIENT_HDR}"
    "${TEST_TEXT_INPUT_V3_CLIENT_HDR}"
    "${TEST_WLR_FOREIGN_TOPLEVEL_CLIENT_HDR}"
    "${TEST_WLR_LAYER_SHELL_CLIENT_HDR}"
    "${TEST_XDG_ACTIVATION_CLIENT_HDR}"
)
# It runs the program phosphorctl, and loads its completion scripts in their shells.
add_dependencies(test_ipc_contract phosphor_wayland_backend phosphorctl phosphorctl_completions)
target_include_directories(test_ipc_contract
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_ipc_contract
    PRIVATE
        phosphor_core
        phosphor_ipc_targets
        phosphor_placement
        phosphor_qpa
        phosphor_scripting
        phosphor_session
        phosphor_version
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        PhosphorConfig::PhosphorConfig
        PhosphorIpc::PhosphorIpc
        Qt6::Core
        Qt6::Gui
        Qt6::Test
)
target_compile_definitions(test_ipc_contract PRIVATE
    PHOSPHOR_IPC_SOURCE_DIR="${PROJECT_SOURCE_DIR}/src/ipc"
    PHOSPHOR_SCHEMAS_FILE="${PROJECT_SOURCE_DIR}/docs/phosphorctl.schemas.json"
    PHOSPHOR_PLACEMENT_HOST_FILE="${PROJECT_SOURCE_DIR}/data/placement-hosts/phosphor.json"
    PHOSPHORCTL_PROGRAM="$<TARGET_FILE:phosphorctl>"
    PHOSPHORCTL_COMPLETIONS_DIR="${PROJECT_BINARY_DIR}"
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_ipc_contract PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
phosphor_add_split_test(test_ipc_contract 3 "^    void [A-Za-z0-9]+\\(\\)$")

# Kiosk single-client mode (--kiosk), child environment/lifecycle, IPC allowlist, and multi-layout input.status.
add_executable(test_kiosk_mode
    test_kiosk_mode.cpp
)
add_dependencies(test_kiosk_mode phosphor phosphorctl)
target_link_libraries(test_kiosk_mode
    PRIVATE
        phosphor_core
        phosphor_ipc_targets
        phosphor_session
        PhosphorIpc::PhosphorIpc
        Qt6::Core
        Qt6::Test
)
target_compile_definitions(test_kiosk_mode
    PRIVATE
        PHOSPHOR_BINARY_PATH="$<TARGET_FILE:phosphor>"
        PHOSPHORCTL_BINARY_PATH="$<TARGET_FILE:phosphorctl>"
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_kiosk_mode PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_kiosk_mode COMMAND test_kiosk_mode)
phosphor_configure_test_properties(test_kiosk_mode)
phosphor_allow_late_answers(test_kiosk_mode)
set_property(TEST test_kiosk_mode APPEND PROPERTY ENVIRONMENT "PHOSPHOR_DISABLE_SHADER_DISK_CACHE=1")
set_property(TEST test_kiosk_mode APPEND PROPERTY ENVIRONMENT_MODIFICATION
    "QT_QPA_PLATFORMTHEME=unset:"
    "QSG_RHI_BACKEND=unset:"
    "XDG_SESSION_ID=unset:"
)

add_executable(test_touch_input
    test_touch_input.cpp
    "${TEST_IDLE_NOTIFY_CLIENT_HDR}"
    "${TEST_SESSION_LOCK_CLIENT_HDR}"
    "${TEST_TEXT_INPUT_V3_CLIENT_HDR}"
    "${TEST_WLR_FOREIGN_TOPLEVEL_CLIENT_HDR}"
    "${TEST_WLR_LAYER_SHELL_CLIENT_HDR}"
    "${TEST_XDG_ACTIVATION_CLIENT_HDR}"
)
target_include_directories(test_touch_input
    PRIVATE
        "${PHOSPHOR_TEST_GENERATED_PROTOCOLS_DIR}"
)
target_link_libraries(test_touch_input
    PRIVATE
        phosphor_core
        phosphor_ipc_targets
        phosphor_session
        phosphor_wayland_backend
        PhosphorIpc::PhosphorIpc
        PkgConfig::WAYLAND_SERVER
        PkgConfig::WAYLAND_CLIENT
        Qt6::Core
        Qt6::Test
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(test_touch_input PRIVATE
        -Wall -Wextra -Wpedantic -Wnon-virtual-dtor -Woverloaded-virtual -Werror=return-type
    )
endif()
add_test(NAME test_touch_input COMMAND test_touch_input)
phosphor_configure_test_properties(test_touch_input)

# The page has all that the schemas and the text about the program have.
add_test(NAME test_phosphorctl_page
    COMMAND PhosphorIpc::phosphor-ipc-reference markdown
        "${PROJECT_SOURCE_DIR}/src/ctl/phosphorctl.program.json" "${PROJECT_SOURCE_DIR}/docs/phosphorctl.schemas.json"
        --check "${PROJECT_SOURCE_DIR}/docs/phosphorctl.md"
)
phosphor_apply_command_test_isolation(test_phosphorctl_page)
