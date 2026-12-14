# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later

find_package(Qt6 6.11.0 REQUIRED COMPONENTS Test)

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

set(XDG_OUTPUT_CLIENT_HEADER "${PHOSPHOR_GENERATED_PROTOCOLS_DIR}/xdg-output-unstable-v1-client-protocol.h")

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
    "${XDG_OUTPUT_CLIENT_HEADER}"
)
add_dependencies(test_wayland_protocols phosphor phosphor_wayland_backend)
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

set(LINUX_DMABUF_SERVER_HEADER "${PHOSPHOR_GENERATED_PROTOCOLS_DIR}/linux-dmabuf-v1-server-protocol.h")
add_custom_command(
    OUTPUT "${LINUX_DMABUF_SERVER_HEADER}"
    COMMAND "${WAYLAND_SCANNER}" server-header
            "${PHOSPHOR_LINUX_DMABUF_XML}"
            "${LINUX_DMABUF_SERVER_HEADER}"
    DEPENDS "${PHOSPHOR_LINUX_DMABUF_XML}"
    VERBATIM
)

set(TEST_PHASE3_DMABUF_EXTRA_SOURCES)
if(EXISTS "${PHOSPHOR_LINUX_DRM_SYNCOBJ_XML}")
    set(LINUX_DRM_SYNCOBJ_SERVER_HEADER "${PHOSPHOR_GENERATED_PROTOCOLS_DIR}/linux-drm-syncobj-v1-server-protocol.h")
    add_custom_command(
        OUTPUT "${LINUX_DRM_SYNCOBJ_SERVER_HEADER}"
        COMMAND "${WAYLAND_SCANNER}" server-header
                "${PHOSPHOR_LINUX_DRM_SYNCOBJ_XML}"
                "${LINUX_DRM_SYNCOBJ_SERVER_HEADER}"
        DEPENDS "${PHOSPHOR_LINUX_DRM_SYNCOBJ_XML}"
        VERBATIM
    )
    list(APPEND TEST_PHASE3_DMABUF_EXTRA_SOURCES "${LINUX_DRM_SYNCOBJ_SERVER_HEADER}")
endif()

add_executable(test_phase3_dmabuf
    test_phase3_dmabuf.cpp
    "${LINUX_DMABUF_SERVER_HEADER}"
    ${TEST_PHASE3_DMABUF_EXTRA_SOURCES}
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
