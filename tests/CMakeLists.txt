# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later

find_package(Qt6 6.11.0 REQUIRED COMPONENTS Test)
pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client>=1.22)

function(phosphor_configure_test_properties target)
    set(test_env_dir "${CMAKE_BINARY_DIR}/test-env/${target}")
    file(MAKE_DIRECTORY
        "${test_env_dir}/home"
        "${test_env_dir}/config"
        "${test_env_dir}/cache"
        "${test_env_dir}/data"
        "${test_env_dir}/state"
    )
    set_tests_properties(${target} PROPERTIES
        TIMEOUT 60
        ENVIRONMENT "HOME=${test_env_dir}/home;XDG_CONFIG_HOME=${test_env_dir}/config;XDG_CACHE_HOME=${test_env_dir}/cache;XDG_DATA_HOME=${test_env_dir}/data;XDG_STATE_HOME=${test_env_dir}/state"
        ENVIRONMENT_MODIFICATION "WAYLAND_DISPLAY=unset:;DBUS_SESSION_BUS_ADDRESS=unset:;QT_QPA_PLATFORM=unset:;DISPLAY=unset:;PHOSPHOR_SOCKET=unset:;PHOSPHOR_VK_VALIDATION=unset:"
    )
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

set(XDG_SHELL_CLIENT_HEADER "${PHOSPHOR_GENERATED_PROTOCOLS_DIR}/xdg-shell-client-protocol.h")
set(XDG_OUTPUT_CLIENT_HEADER "${PHOSPHOR_GENERATED_PROTOCOLS_DIR}/xdg-output-unstable-v1-client-protocol.h")

add_custom_command(
    OUTPUT "${XDG_SHELL_CLIENT_HEADER}"
    COMMAND "${WAYLAND_SCANNER}" client-header
            "${WAYLAND_PROTOCOLS_DATADIR}/stable/xdg-shell/xdg-shell.xml"
            "${XDG_SHELL_CLIENT_HEADER}"
    DEPENDS "${WAYLAND_PROTOCOLS_DATADIR}/stable/xdg-shell/xdg-shell.xml"
    VERBATIM
)

add_custom_command(
    OUTPUT "${XDG_OUTPUT_CLIENT_HEADER}"
    COMMAND "${WAYLAND_SCANNER}" client-header
            "${WAYLAND_PROTOCOLS_DATADIR}/unstable/xdg-output/xdg-output-unstable-v1.xml"
            "${XDG_OUTPUT_CLIENT_HEADER}"
    DEPENDS "${WAYLAND_PROTOCOLS_DATADIR}/unstable/xdg-output/xdg-output-unstable-v1.xml"
    VERBATIM
)

add_executable(test_wayland_protocols
    test_wayland_protocols.cpp
    "${XDG_SHELL_CLIENT_HEADER}"
    "${XDG_OUTPUT_CLIENT_HEADER}"
)
add_dependencies(test_wayland_protocols phosphor)
target_link_libraries(test_wayland_protocols
    PRIVATE
        phosphor_core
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

add_executable(test_phase2_gpu
    test_phase2_gpu.cpp
    "${XDG_SHELL_CLIENT_HEADER}"
)
add_dependencies(test_phase2_gpu phosphor phosphorctl)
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
