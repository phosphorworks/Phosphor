# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This module pins the external dependencies that Phosphor builds against.
# It pins phosphor-libs, phosphor-engine-libs, phosphor-mode-scrolling,
# phosphor-mode-tiling, phosphor-components, phosphor-shader-packs, and the
# branding release by version, URL and SHA-256.
#
# In the workspace superbuild or an outer project, existing targets already
# satisfy these dependencies. This module reuses those targets without fetching
# anything.
#
# How each dependency is obtained otherwise, in order:
#
#   1. PHOSPHOR_DEPS_ARCHIVES names a directory holding the pinned archives
#      under their FILE names. Checked against SHA-256 and extracted without
#      network access or CPM.
#   2. PHOSPHOR_LIBS_GIT_REF, PHOSPHOR_MODE_SCROLLING_GIT_REF, or
#      PHOSPHOR_MODE_TILING_GIT_REF names a branch, tag or commit for CPM to
#      clone that repository from.
#   3. Otherwise CPM.cmake (pinned by hash) downloads the pinned archive into
#      CPM_SOURCE_CACHE (.cache/cpm at this repository's root by default).
#
# CPM's own override applies to 2 and 3: -DCPM_phosphor-libs_SOURCE=<dir>,
# -DCPM_phosphor-engine-libs_SOURCE=<dir>,
# -DCPM_phosphor-mode-scrolling_SOURCE=<dir>,
# -DCPM_phosphor-mode-tiling_SOURCE=<dir>,
# -DCPM_phosphor-components_SOURCE=<dir>, and
# -DCPM_phosphor-shader-packs_SOURCE=<dir> build against local sibling
# checkouts.
#
# Script mode, for packagers and CI:
#
#   cmake -DPHOSPHOR_DEPS_FETCH=<dir> -P cmake/PhosphorCompositorDependencies.cmake

include_guard(GLOBAL)

if(NOT PHOSPHOR_FORGE)
    set(PHOSPHOR_FORGE "https://github.com/phosphorworks")
endif()

# ─── Pins ────────────────────────────────────────────────────────────────────
set(PHOSPHOR_COMPOSITOR_DEPS phosphor-libs phosphor-engine-libs phosphor-mode-scrolling phosphor-mode-tiling phosphor-components phosphor-shader-packs branding)

# The phosphor-libs commit (LGPL-2.1-or-later, phosphorworks/phosphor-libs)
# Phosphor builds against. A commit, not a release, so VERSION is the hash.
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-libs_VERSION "072cf53ac473a0bd7dd8164e7fa6a011f42a196c")
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-libs_URL "${PHOSPHOR_FORGE}/phosphor-libs/archive/072cf53ac473a0bd7dd8164e7fa6a011f42a196c.tar.gz")
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-libs_FILE "phosphor-libs-072cf53ac473a0bd7dd8164e7fa6a011f42a196c.tar.gz")
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-libs_SHA256 "285b6f095c7ae1cf9ee4abac9dadc100cac35cea3cc1bc75f71c12516932c8ce")

# The phosphor-engine-libs commit (LGPL-2.1-or-later, phosphorworks/phosphor-engine-libs)
# whose placement engines and EngineRuntime Phosphor embeds in-process.
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-engine-libs_VERSION "8e0c30942249d03965f07f57960e26e51de44a92")
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-engine-libs_URL "${PHOSPHOR_FORGE}/phosphor-engine-libs/archive/8e0c30942249d03965f07f57960e26e51de44a92.tar.gz")
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-engine-libs_FILE "phosphor-engine-libs-8e0c30942249d03965f07f57960e26e51de44a92.tar.gz")
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-engine-libs_SHA256 "717d20c80aa32ac81c3e0acfa05f630490f13fc856ee82d523ff11dd0e38383c")

# The phosphor-mode-scrolling commit (LGPL-2.1-or-later, phosphorworks/phosphor-mode-scrolling)
# whose PhosphorScrollModePlugin (scrolling.so) Phosphor embeds in-process.
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-mode-scrolling_VERSION "8466db98f3362b282402957b76ec11b4118b380f")
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-mode-scrolling_URL "${PHOSPHOR_FORGE}/phosphor-mode-scrolling/archive/8466db98f3362b282402957b76ec11b4118b380f.tar.gz")
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-mode-scrolling_FILE "phosphor-mode-scrolling-8466db98f3362b282402957b76ec11b4118b380f.tar.gz")
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-mode-scrolling_SHA256 "eccac9df62b6b4b5e9979ab87ade3b8377b9e778b412f7f1e9a2e689e05ac789")

# The phosphor-mode-tiling commit (LGPL-2.1-or-later, phosphorworks/phosphor-mode-tiling)
# whose PhosphorAutotileModePlugin (autotile.so) Phosphor embeds in-process.
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-mode-tiling_VERSION "2b82d26e4ed8dee9f978bed6dd501d5b594da63f")
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-mode-tiling_URL "${PHOSPHOR_FORGE}/phosphor-mode-tiling/archive/2b82d26e4ed8dee9f978bed6dd501d5b594da63f.tar.gz")
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-mode-tiling_FILE "phosphor-mode-tiling-2b82d26e4ed8dee9f978bed6dd501d5b594da63f.tar.gz")
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-mode-tiling_SHA256 "b7c55b71ac2906380d47c7f931888b0611af8e6cfdf85b946fc0112b0a57aa3e")

# The phosphor-components commit (LGPL-2.1-or-later, phosphorworks/phosphor-components)
# whose Phosphor.Components QML module the in-process overlays render with.
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-components_VERSION "7de49d94aeb0e34bdfa95fa5a8123073c1cd41ab")
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-components_URL "${PHOSPHOR_FORGE}/phosphor-components/archive/7de49d94aeb0e34bdfa95fa5a8123073c1cd41ab.tar.gz")
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-components_FILE "phosphor-components-7de49d94aeb0e34bdfa95fa5a8123073c1cd41ab.tar.gz")
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-components_SHA256 "ad9f4f770f7d8dc20e05965b8c7ffd2f854b0946579ced879d35b437d92cb290")

# The shader packs commit (LGPL-2.1-or-later with GPL-3.0-or-later and BSD-3-Clause
# files, phosphorworks/phosphor-shader-packs): animation, surface, pointer, overlay
# packs, and motion curves installed via its cmake/PhosphorShaderPacks.cmake.
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-shader-packs_VERSION "d169d3ca3213acb2ccdfd3608eb3fb12663e199c")
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-shader-packs_URL "${PHOSPHOR_FORGE}/phosphor-shader-packs/archive/d169d3ca3213acb2ccdfd3608eb3fb12663e199c.tar.gz")
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-shader-packs_FILE "phosphor-shader-packs-d169d3ca3213acb2ccdfd3608eb3fb12663e199c.tar.gz")
set(PHOSPHOR_COMPOSITOR_DEP_phosphor-shader-packs_SHA256 "2f8b6b149d38b99062cb05a27c44689505258875072b4b22fe0e0852ab89df40")

# The suite's branding release (CC-BY-SA-4.0, phosphorworks/branding): the
# Phosphor and Phosphor-Light XCursor themes, installed via its
# cmake/PhosphorBranding.cmake.
set(PHOSPHOR_COMPOSITOR_DEP_branding_VERSION "0.4.0")
set(PHOSPHOR_COMPOSITOR_DEP_branding_URL "${PHOSPHOR_FORGE}/branding/releases/download/v0.4.0/phosphor-branding-0.4.0.tar.gz")
set(PHOSPHOR_COMPOSITOR_DEP_branding_FILE "phosphor-branding-0.4.0.tar.gz")
set(PHOSPHOR_COMPOSITOR_DEP_branding_SHA256 "f0b7996f71a3916fb7ca6ccfe20f015011abc7369b1495a4cbe0da36114bd5e4")

# Optional Tracy profiler client (BSD-3-Clause, wolfpld/tracy). Not in
# PHOSPHOR_COMPOSITOR_DEPS because PHOSPHOR_TRACY is OFF by default and
# packaging builds do not fetch it.
set(PHOSPHOR_TRACY_VERSION "0.15.0")
set(PHOSPHOR_TRACY_URL "https://github.com/wolfpld/tracy/archive/refs/tags/v0.15.0.tar.gz")
set(PHOSPHOR_TRACY_FILE "tracy-v0.15.0.tar.gz")
set(PHOSPHOR_TRACY_SHA256 "3d57da54aa67d7875da1e8fecd0bd5957675cef73c27dd52bffb6ab8d290a5e6")

# CPM.cmake itself, matching the release pinned across the suite.
set(PHOSPHOR_COMPOSITOR_CPM_VERSION "0.43.2")
set(PHOSPHOR_COMPOSITOR_CPM_SHA256 "49a3bef91ceb65bb66d57255e12d1ffd22abc2f6408fa9fe4534c544a2f232aa")

get_filename_component(_PHOSPHOR_COMPOSITOR_DEPS_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

function(_phosphor_compositor_download name dir)
    set(_file "${dir}/${PHOSPHOR_COMPOSITOR_DEP_${name}_FILE}")
    set(_have "")
    if(EXISTS "${_file}")
        file(SHA256 "${_file}" _have)
    endif()
    if(NOT _have STREQUAL PHOSPHOR_COMPOSITOR_DEP_${name}_SHA256)
        message(STATUS "Downloading ${PHOSPHOR_COMPOSITOR_DEP_${name}_URL}")
        _phosphor_compositor_download_file("${PHOSPHOR_COMPOSITOR_DEP_${name}_URL}" "${_file}"
            "${PHOSPHOR_COMPOSITOR_DEP_${name}_SHA256}"
            "Run the script again: it keeps the archives that it has." INACTIVITY_TIMEOUT 60)
    endif()
    message(STATUS "${PHOSPHOR_COMPOSITOR_DEP_${name}_FILE}: ok")
endfunction()

function(_phosphor_compositor_extract archive dest stamp)
    if(EXISTS "${stamp}" AND IS_DIRECTORY "${dest}")
        return()
    endif()
    file(REMOVE_RECURSE "${dest}" "${dest}.tmp")
    file(ARCHIVE_EXTRACT INPUT "${archive}" DESTINATION "${dest}.tmp")
    file(GLOB _top LIST_DIRECTORIES true "${dest}.tmp/*")
    list(LENGTH _top _count)
    if(_count EQUAL 1 AND IS_DIRECTORY "${_top}")
        file(RENAME "${_top}" "${dest}")
        file(REMOVE_RECURSE "${dest}.tmp")
    else()
        file(RENAME "${dest}.tmp" "${dest}")
    endif()
    file(TOUCH "${stamp}")
endfunction()

# _phosphor_compositor_download_file(<url> <file> <sha256> <hint> <limit>...): <url> as <file>.
# To a .part file, renamed only once its hash checks, so a broken download
# never sits under the real name. Three tries, because a network fault is often
# short. A wrong hash or an HTTP error such as 404 gets no second one. <hint>
# ends the message of a failed download, and <limit> is the time limit that
# file(DOWNLOAD) gets.
function(_phosphor_compositor_download_file url file sha256 hint)
    foreach(try RANGE 1 3)
        file(DOWNLOAD "${url}" "${file}.part" ${ARGN} STATUS status LOG log)
        list(GET status 0 code)
        if(code EQUAL 0 OR try EQUAL 3
           OR (code EQUAL 22 AND NOT log MATCHES "returned error: (403|408|429|5[0-9][0-9])"))
            break()
        endif()
        message(STATUS "Could not download ${url} (${status}). Trying again in 5 seconds")
        execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 5)
    endforeach()
    if(NOT code EQUAL 0)
        file(REMOVE "${file}.part")
        list(GET status 1 why)
        message(FATAL_ERROR "Could not download ${url}: ${why}. ${hint}")
    endif()
    file(SHA256 "${file}.part" have)
    if(NOT have STREQUAL sha256)
        file(REMOVE "${file}.part")
        message(FATAL_ERROR "${url} does not match its pin:\n  expected ${sha256}\n  got      ${have}")
    endif()
    file(RENAME "${file}.part" "${file}")
endfunction()

# ─── Script mode: download pinned archives ───────────────────────────────────
if(CMAKE_SCRIPT_MODE_FILE)
    if(NOT PHOSPHOR_DEPS_FETCH)
        message(FATAL_ERROR "usage: cmake -DPHOSPHOR_DEPS_FETCH=<dir> -P ${CMAKE_CURRENT_LIST_FILE}")
    endif()
    get_filename_component(_dir "${PHOSPHOR_DEPS_FETCH}" ABSOLUTE)
    file(MAKE_DIRECTORY "${_dir}")
    foreach(_name IN LISTS PHOSPHOR_COMPOSITOR_DEPS)
        _phosphor_compositor_download(${_name} "${_dir}")
    endforeach()
    set(_libs_tmp "${_dir}/.phosphor-libs-${PHOSPHOR_COMPOSITOR_DEP_phosphor-libs_VERSION}")
    _phosphor_compositor_extract("${_dir}/${PHOSPHOR_COMPOSITOR_DEP_phosphor-libs_FILE}" "${_libs_tmp}"
                                 "${_libs_tmp}.stamp")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" "-DPHOSPHOR_DEPS_FETCH=${_dir}"
                "-DPHOSPHOR_FORGE=${PHOSPHOR_FORGE}"
                -P "${_libs_tmp}/cmake/PhosphorDependencies.cmake"
        RESULT_VARIABLE _rc)
    file(REMOVE_RECURSE "${_libs_tmp}" "${_libs_tmp}.stamp")
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "Fetching archives pinned by phosphor-libs ${PHOSPHOR_COMPOSITOR_DEP_phosphor-libs_VERSION} failed")
    endif()
    return()
endif()

# ─── Configure mode ──────────────────────────────────────────────────────────
set(PHOSPHOR_DEPS_ARCHIVES "" CACHE PATH
    "Directory holding the pinned dependency archives, for an offline build. Empty: download with CPM")
set(PHOSPHOR_LIBS_GIT_REF "" CACHE STRING
    "Build phosphor-libs from this git branch, tag or commit instead of the pinned archive.")
set(PHOSPHOR_MODE_SCROLLING_GIT_REF "" CACHE STRING
    "Build phosphor-mode-scrolling from this git branch, tag or commit instead of the pinned archive.")
set(PHOSPHOR_MODE_TILING_GIT_REF "" CACHE STRING
    "Build phosphor-mode-tiling from this git branch, tag or commit instead of the pinned archive.")

if(NOT PHOSPHOR_DEPS_ARCHIVES AND NOT COMMAND CPMAddPackage)
    if(NOT DEFINED CPM_SOURCE_CACHE AND NOT DEFINED ENV{CPM_SOURCE_CACHE})
        set(CPM_SOURCE_CACHE "${_PHOSPHOR_COMPOSITOR_DEPS_ROOT}/.cache/cpm" CACHE PATH
            "Where CPM.cmake keeps downloaded packages, shared by every build directory")
    endif()
    if(DEFINED CPM_SOURCE_CACHE)
        set(_pc_cpm "${CPM_SOURCE_CACHE}/cpm/CPM_${PHOSPHOR_COMPOSITOR_CPM_VERSION}.cmake")
    else()
        set(_pc_cpm "$ENV{CPM_SOURCE_CACHE}/cpm/CPM_${PHOSPHOR_COMPOSITOR_CPM_VERSION}.cmake")
    endif()
    set(_pc_cpm_have "")
    if(EXISTS "${_pc_cpm}")
        file(SHA256 "${_pc_cpm}" _pc_cpm_have)
    endif()
    if(NOT _pc_cpm_have STREQUAL PHOSPHOR_COMPOSITOR_CPM_SHA256)
        _phosphor_compositor_download_file(
            "https://github.com/cpm-cmake/CPM.cmake/releases/download/v${PHOSPHOR_COMPOSITOR_CPM_VERSION}/CPM.cmake"
            "${_pc_cpm}" "${PHOSPHOR_COMPOSITOR_CPM_SHA256}"
            "Configure with network access once, or pass -DPHOSPHOR_DEPS_ARCHIVES=<dir>."
            TIMEOUT 60)
    endif()
    include("${_pc_cpm}")
endif()

function(phosphor_compositor_fetch_dependency name)
    if(NOT name IN_LIST PHOSPHOR_COMPOSITOR_DEPS)
        message(FATAL_ERROR "phosphor_compositor_fetch_dependency: '${name}' is not pinned")
    endif()
    set(_version "${PHOSPHOR_COMPOSITOR_DEP_${name}_VERSION}")
    set(_sha "${PHOSPHOR_COMPOSITOR_DEP_${name}_SHA256}")

    if(PHOSPHOR_DEPS_ARCHIVES)
        set(_archive "${PHOSPHOR_DEPS_ARCHIVES}/${PHOSPHOR_COMPOSITOR_DEP_${name}_FILE}")
        if(NOT EXISTS "${_archive}")
            message(FATAL_ERROR
                "PHOSPHOR_DEPS_ARCHIVES is ${PHOSPHOR_DEPS_ARCHIVES}, which has no "
                "${PHOSPHOR_COMPOSITOR_DEP_${name}_FILE}. Fill it with "
                "cmake -DPHOSPHOR_DEPS_FETCH=<dir> -P cmake/PhosphorCompositorDependencies.cmake")
        endif()
        file(SHA256 "${_archive}" _have)
        if(NOT _have STREQUAL _sha)
            message(FATAL_ERROR "${_archive} does not match its pin:\n  expected ${_sha}\n  got      ${_have}")
        endif()
        set(_root "${CMAKE_BINARY_DIR}/_phosphor_deps")
        set(_dest "${_root}/${name}-${_version}")
        _phosphor_compositor_extract("${_archive}" "${_dest}" "${_root}/.${name}-${_version}-${_sha}")
        set(${name}_SOURCE_DIR "${_dest}" PARENT_SCOPE)
        return()
    endif()

    CPMAddPackage(NAME ${name}
                  URL "${PHOSPHOR_COMPOSITOR_DEP_${name}_URL}"
                  URL_HASH SHA256=${_sha}
                  DOWNLOAD_ONLY YES)
    set(${name}_SOURCE_DIR "${${name}_SOURCE_DIR}" PARENT_SCOPE)
endfunction()

option(PHOSPHOR_LIBS_INSTALLED
    "Link an installed phosphor-libs, built from the pinned commit, instead of building the pinned tree" OFF)

set(PHOSPHOR_COMPOSITOR_PHOSPHOR_PACKAGES
    PhosphorAnimation PhosphorAudio PhosphorCompositor PhosphorConfig PhosphorControl PhosphorDBus PhosphorFsLoader
    PhosphorGeometry PhosphorIdentity PhosphorIpc PhosphorLayer PhosphorLayoutApi PhosphorOverlay PhosphorPaths
    PhosphorPointer PhosphorProtocol PhosphorRegistry PhosphorRendering PhosphorRules PhosphorScreens
    PhosphorScripting PhosphorServiceIdle PhosphorShaders PhosphorShellPatterns PhosphorShortcuts PhosphorSurface
    PhosphorSurfaceQuick PhosphorSurfaces PhosphorWayland)

macro(phosphor_compositor_add_phosphor_libs)
    if(TARGET PhosphorIpc::PhosphorIpc AND TARGET PhosphorIpc::PhosphorIpcCli
       AND TARGET PhosphorShortcuts::PhosphorShortcuts AND TARGET PhosphorCompositor::PhosphorCompositor
       AND TARGET PhosphorScripting::PhosphorScripting)
        # Already added by the workspace superbuild or an outer project.
    else()
        set(PHOSPHORSHORTCUTS_USE_KGLOBALACCEL OFF)
        set(PHOSPHOR_EMBED_APP "phosphor")
        if(PHOSPHOR_LIBS_INSTALLED)
            foreach(_phosphor_package IN LISTS PHOSPHOR_COMPOSITOR_PHOSPHOR_PACKAGES)
                find_package(${_phosphor_package} CONFIG REQUIRED)
            endforeach()
            message(STATUS "Phosphor: links installed phosphor-libs in ${PhosphorPaths_DIR}")
            phosphor_compositor_fetch_dependency(phosphor-libs)
            set(PHOSPHOR_LIBS_CMAKE_DIR "${phosphor-libs_SOURCE_DIR}/cmake")
        elseif(PHOSPHOR_DEPS_ARCHIVES)
            phosphor_compositor_fetch_dependency(phosphor-libs)
            set(phosphor-libs_BINARY_DIR "${CMAKE_BINARY_DIR}/_deps/phosphor-libs-build")
            add_subdirectory("${phosphor-libs_SOURCE_DIR}" "${phosphor-libs_BINARY_DIR}")
        elseif(PHOSPHOR_LIBS_GIT_REF)
            CPMAddPackage(NAME phosphor-libs
                          GIT_REPOSITORY "${PHOSPHOR_FORGE}/phosphor-libs.git"
                          GIT_TAG "${PHOSPHOR_LIBS_GIT_REF}"
                          GIT_SHALLOW NO)
        else()
            CPMAddPackage(NAME phosphor-libs
                          URL "${PHOSPHOR_COMPOSITOR_DEP_phosphor-libs_URL}"
                          URL_HASH SHA256=${PHOSPHOR_COMPOSITOR_DEP_phosphor-libs_SHA256})
        endif()
        if(NOT PHOSPHOR_LIBS_CMAKE_DIR)
            message(FATAL_ERROR "phosphor-libs at ${phosphor-libs_SOURCE_DIR} did not set PHOSPHOR_LIBS_CMAKE_DIR")
        endif()
        list(APPEND CMAKE_MODULE_PATH "${PHOSPHOR_LIBS_CMAKE_DIR}")
        include("${PHOSPHOR_LIBS_CMAKE_DIR}/PhosphorSuite.cmake")
        set(PHOSPHOR_COMPOSITOR_EMBEDDED_DEPS ON)
    endif()
endmacro()

macro(phosphor_compositor_add_phosphor_engine_libs)
    if(TARGET PhosphorEngineRuntime::PhosphorEngineRuntime
       AND TARGET PhosphorEngineRules::PhosphorEngineRules
       AND TARGET PhosphorPlacementIpcHost::PhosphorPlacementIpcHost)
        # Already added by the workspace superbuild or an outer project.
    else()
        if(NOT TARGET PhosphorIpc::PhosphorIpc)
            message(FATAL_ERROR "phosphor_compositor_add_phosphor_engine_libs() requires phosphor-libs first")
        endif()
        if(PHOSPHOR_DEPS_ARCHIVES)
            phosphor_compositor_fetch_dependency(phosphor-engine-libs)
            set(phosphor-engine-libs_BINARY_DIR "${CMAKE_BINARY_DIR}/_deps/phosphor-engine-libs-build")
            add_subdirectory("${phosphor-engine-libs_SOURCE_DIR}" "${phosphor-engine-libs_BINARY_DIR}")
        else()
            CPMAddPackage(NAME phosphor-engine-libs
                          URL "${PHOSPHOR_COMPOSITOR_DEP_phosphor-engine-libs_URL}"
                          URL_HASH SHA256=${PHOSPHOR_COMPOSITOR_DEP_phosphor-engine-libs_SHA256})
        endif()
        if(NOT TARGET PhosphorEngineRuntime::PhosphorEngineRuntime
           OR NOT TARGET PhosphorEngineRules::PhosphorEngineRules
           OR NOT TARGET PhosphorPlacementIpcHost::PhosphorPlacementIpcHost)
            message(FATAL_ERROR "phosphor-engine-libs did not define PhosphorEngineRuntime/Rules/PlacementIpcHost targets")
        endif()
    endif()
endmacro()

macro(phosphor_compositor_add_phosphor_mode_scrolling)
    if(TARGET PhosphorScrollModePlugin)
        # Already added by the workspace superbuild or an outer project.
    else()
        if(NOT TARGET PhosphorEngineRuntime::PhosphorEngineRuntime)
            message(FATAL_ERROR "phosphor_compositor_add_phosphor_mode_scrolling() requires phosphor-engine-libs first")
        endif()
        if(PROJECT_IS_TOP_LEVEL AND NOT DEFINED PHOSPHOR_MODE_SCROLLING_BUILD_SETTINGS)
            set(PHOSPHOR_MODE_SCROLLING_BUILD_SETTINGS OFF CACHE BOOL
                "Build the placement-scrolling settings control module")
        endif()
        if(PHOSPHOR_DEPS_ARCHIVES)
            phosphor_compositor_fetch_dependency(phosphor-mode-scrolling)
            set(phosphor-mode-scrolling_BINARY_DIR "${CMAKE_BINARY_DIR}/_deps/phosphor-mode-scrolling-build")
            add_subdirectory("${phosphor-mode-scrolling_SOURCE_DIR}" "${phosphor-mode-scrolling_BINARY_DIR}")
        elseif(PHOSPHOR_MODE_SCROLLING_GIT_REF)
            CPMAddPackage(NAME phosphor-mode-scrolling
                          GIT_REPOSITORY "${PHOSPHOR_FORGE}/phosphor-mode-scrolling.git"
                          GIT_TAG "${PHOSPHOR_MODE_SCROLLING_GIT_REF}"
                          GIT_SHALLOW NO)
        else()
            CPMAddPackage(NAME phosphor-mode-scrolling
                          URL "${PHOSPHOR_COMPOSITOR_DEP_phosphor-mode-scrolling_URL}"
                          URL_HASH SHA256=${PHOSPHOR_COMPOSITOR_DEP_phosphor-mode-scrolling_SHA256})
        endif()
        if(NOT TARGET PhosphorScrollModePlugin)
            message(FATAL_ERROR "phosphor-mode-scrolling did not define PhosphorScrollModePlugin")
        endif()
    endif()
endmacro()

macro(phosphor_compositor_add_phosphor_mode_tiling)
    if(TARGET PhosphorAutotileModePlugin)
        # Already added by the workspace superbuild or an outer project.
    else()
        if(NOT TARGET PhosphorEngineRuntime::PhosphorEngineRuntime)
            message(FATAL_ERROR "phosphor_compositor_add_phosphor_mode_tiling() requires phosphor-engine-libs first")
        endif()
        if(PROJECT_IS_TOP_LEVEL AND NOT DEFINED PHOSPHOR_MODE_TILING_BUILD_SETTINGS)
            set(PHOSPHOR_MODE_TILING_BUILD_SETTINGS OFF CACHE BOOL
                "Build the placement-tiling settings control module")
        endif()
        if(PHOSPHOR_DEPS_ARCHIVES)
            phosphor_compositor_fetch_dependency(phosphor-mode-tiling)
            set(phosphor-mode-tiling_BINARY_DIR "${CMAKE_BINARY_DIR}/_deps/phosphor-mode-tiling-build")
            add_subdirectory("${phosphor-mode-tiling_SOURCE_DIR}" "${phosphor-mode-tiling_BINARY_DIR}")
        elseif(PHOSPHOR_MODE_TILING_GIT_REF)
            CPMAddPackage(NAME phosphor-mode-tiling
                          GIT_REPOSITORY "${PHOSPHOR_FORGE}/phosphor-mode-tiling.git"
                          GIT_TAG "${PHOSPHOR_MODE_TILING_GIT_REF}"
                          GIT_SHALLOW NO)
        else()
            CPMAddPackage(NAME phosphor-mode-tiling
                          URL "${PHOSPHOR_COMPOSITOR_DEP_phosphor-mode-tiling_URL}"
                          URL_HASH SHA256=${PHOSPHOR_COMPOSITOR_DEP_phosphor-mode-tiling_SHA256})
        endif()
        if(NOT TARGET PhosphorAutotileModePlugin)
            message(FATAL_ERROR "phosphor-mode-tiling did not define PhosphorAutotileModePlugin")
        endif()
    endif()
endmacro()

macro(phosphor_compositor_add_phosphor_components)
    if(TARGET PhosphorComponents::PhosphorComponentsQml)
        # Already added by the workspace superbuild or an outer project.
    else()
        if(NOT TARGET PhosphorAnimation::PhosphorAnimation)
            message(FATAL_ERROR "phosphor_compositor_add_phosphor_components() requires phosphor-libs first")
        endif()
        if(PHOSPHOR_DEPS_ARCHIVES)
            phosphor_compositor_fetch_dependency(phosphor-components)
            set(phosphor-components_BINARY_DIR "${CMAKE_BINARY_DIR}/_deps/phosphor-components-build")
            add_subdirectory("${phosphor-components_SOURCE_DIR}" "${phosphor-components_BINARY_DIR}")
        else()
            CPMAddPackage(NAME phosphor-components
                          URL "${PHOSPHOR_COMPOSITOR_DEP_phosphor-components_URL}"
                          URL_HASH SHA256=${PHOSPHOR_COMPOSITOR_DEP_phosphor-components_SHA256})
        endif()
        if(NOT TARGET PhosphorComponents::PhosphorComponentsQml)
            message(FATAL_ERROR "phosphor-components did not define PhosphorComponents::PhosphorComponentsQml")
        endif()
    endif()
endmacro()

macro(phosphor_compositor_add_tracy)
    if(TARGET Tracy::TracyClient)
        # Already added by the workspace superbuild or an outer project.
    else()
        find_package(Tracy ${PHOSPHOR_TRACY_VERSION} CONFIG QUIET)
        if(NOT TARGET Tracy::TracyClient)
            set(TRACY_ENABLE ON CACHE BOOL "" FORCE)
            set(TRACY_ON_DEMAND ${PHOSPHOR_TRACY_ON_DEMAND} CACHE BOOL "" FORCE)
            set(TRACY_STATIC ON CACHE BOOL "" FORCE)
            if(PHOSPHOR_DEPS_ARCHIVES)
                set(_tracy_archive "${PHOSPHOR_DEPS_ARCHIVES}/${PHOSPHOR_TRACY_FILE}")
                if(NOT EXISTS "${_tracy_archive}")
                    message(FATAL_ERROR
                        "PHOSPHOR_TRACY=ON with PHOSPHOR_DEPS_ARCHIVES=${PHOSPHOR_DEPS_ARCHIVES} requires "
                        "${PHOSPHOR_TRACY_FILE} (SHA-256 ${PHOSPHOR_TRACY_SHA256}) or an installed TracyConfig.cmake.")
                endif()
                file(SHA256 "${_tracy_archive}" _tracy_have)
                if(NOT _tracy_have STREQUAL PHOSPHOR_TRACY_SHA256)
                    message(FATAL_ERROR
                        "${_tracy_archive} does not match its pin:\n  expected ${PHOSPHOR_TRACY_SHA256}\n  got      ${_tracy_have}")
                endif()
                set(_tracy_root "${CMAKE_BINARY_DIR}/_phosphor_deps")
                set(_tracy_dest "${_tracy_root}/tracy-${PHOSPHOR_TRACY_VERSION}")
                _phosphor_compositor_extract("${_tracy_archive}" "${_tracy_dest}"
                                             "${_tracy_root}/.tracy-${PHOSPHOR_TRACY_VERSION}-${PHOSPHOR_TRACY_SHA256}")
                set(PHOSPHOR_TRACY_SOURCE_DIR "${_tracy_dest}")
                add_subdirectory("${_tracy_dest}" "${CMAKE_BINARY_DIR}/_deps/tracy-build" EXCLUDE_FROM_ALL)
            else()
                CPMAddPackage(NAME tracy
                              VERSION ${PHOSPHOR_TRACY_VERSION}
                              URL "${PHOSPHOR_TRACY_URL}"
                              URL_HASH SHA256=${PHOSPHOR_TRACY_SHA256}
                              EXCLUDE_FROM_ALL YES)
                set(PHOSPHOR_TRACY_SOURCE_DIR "${tracy_SOURCE_DIR}")
            endif()
        endif()
    endif()
    if(NOT TARGET Tracy::TracyClient)
        message(FATAL_ERROR "PHOSPHOR_TRACY=ON did not provide target Tracy::TracyClient")
    endif()
    # Resolve alias and verify TRACY_ENABLE is exported so macros never silently compile to no-ops.
    get_target_property(_tracy_real Tracy::TracyClient ALIASED_TARGET)
    if(NOT _tracy_real)
        set(_tracy_real Tracy::TracyClient)
    endif()
    get_target_property(_tracy_defs "${_tracy_real}" INTERFACE_COMPILE_DEFINITIONS)
    set(_tracy_has_enable FALSE)
    foreach(_tracy_def IN LISTS _tracy_defs)
        if(_tracy_def MATCHES "(^|[^A-Za-z0-9_])TRACY_ENABLE($|=)")
            set(_tracy_has_enable TRUE)
        endif()
    endforeach()
    if(NOT _tracy_has_enable)
        message(FATAL_ERROR
            "PHOSPHOR_TRACY=ON resolved Tracy::TracyClient without TRACY_ENABLE in INTERFACE_COMPILE_DEFINITIONS. "
            "Pass -DCMAKE_DISABLE_FIND_PACKAGE_Tracy=ON to build the pinned Tracy client with TRACY_ENABLE=ON.")
    endif()
    # Treat Tracy client headers as SYSTEM so Phosphor's -Wall -Wextra -Wpedantic stays warning-free.
    get_target_property(_tracy_inc "${_tracy_real}" INTERFACE_INCLUDE_DIRECTORIES)
    if(_tracy_inc)
        set_target_properties("${_tracy_real}" PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_tracy_inc}")
    endif()
endmacro()
