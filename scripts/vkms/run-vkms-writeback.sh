#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Run Phosphor's live vkms DRM atomic scanout and writeback pixel test.
#
# Usage:
#   scripts/vkms/run-vkms-writeback.sh [--vm] [--build-dir DIR]
#
# Without --vm, this script uses PHOSPHOR_VKMS_DEVICE when set or searches
# /sys/class/drm/card* for an accessible vkms node. With --vm, this script
# boots a lightweight virtme-ng VM, loads vkms with enable_writeback=1, and
# runs test_phase8_drm inside the VM.

set -euo pipefail

REPO=$(cd "$(dirname "$0")/../.." && pwd)
BUILD_DIR="${PHOSPHOR_BUILD_DIR:-$REPO/build}"
USE_VM=0

while [ $# -gt 0 ]; do
    case "$1" in
        --vm)
            USE_VM=1
            shift
            ;;
        --build-dir)
            if [ $# -lt 2 ]; then
                echo "Missing value after --build-dir." >&2
                exit 2
            fi
            BUILD_DIR="$2"
            shift 2
            ;;
        -h|--help)
            echo "Usage: $0 [--vm] [--build-dir DIR]"
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            exit 2
            ;;
    esac
done

if [ ! -d "$BUILD_DIR" ]; then
    echo "Build directory not found at $BUILD_DIR. Build Phosphor first." >&2
    exit 1
fi
BUILD_DIR=$(cd "$BUILD_DIR" && pwd)

TEST_BIN="$BUILD_DIR/bin/test_phase8_drm"
if [ ! -f "$TEST_BIN" ] || [ ! -x "$TEST_BIN" ]; then
    echo "test_phase8_drm not found at $TEST_BIN. Build Phosphor first." >&2
    exit 1
fi

find_vkms_card() {
    for sys_card in /sys/class/drm/card[0-9]*; do
        [ -d "$sys_card/device" ] || continue
        case "${sys_card##*/}" in
            *-*) continue ;;
        esac
        local modalias=""
        if [ -r "$sys_card/device/modalias" ]; then
            modalias=$(cat "$sys_card/device/modalias" 2>/dev/null || true)
        fi
        if [ "$modalias" = "platform:vkms" ]; then
            local dev_node="/dev/dri/${sys_card##*/}"
            if [ -c "$dev_node" ] && [ -r "$dev_node" ] && [ -w "$dev_node" ]; then
                printf '%s\n' "$dev_node"
                return 0
            fi
        fi
    done
    return 1
}

if [ "$USE_VM" = 1 ]; then
    if ! command -v vng >/dev/null 2>&1; then
        echo "virtme-ng (vng) is not installed. Install virtme-ng to run --vm." >&2
        exit 1
    fi
    exec vng --root / --rwdir "$BUILD_DIR" -- bash -euo pipefail -c '
        modprobe vkms enable_writeback=1
        card=""
        for _ in $(seq 1 50); do
            for sys_card in /sys/class/drm/card[0-9]*; do
                [ -r "$sys_card/device/modalias" ] || continue
                modalias=$(cat "$sys_card/device/modalias" 2>/dev/null || true)
                if [ "$modalias" = "platform:vkms" ]; then
                    dev_node="/dev/dri/${sys_card##*/}"
                    if [ -c "$dev_node" ]; then
                        card="$dev_node"
                        break
                    fi
                fi
            done
            [ -n "$card" ] && break
            sleep 0.1
        done
        if [ -z "$card" ]; then
            echo "vkms DRM device did not appear inside VM." >&2
            exit 1
        fi
        exec env PHOSPHOR_VKMS_DEVICE="$card" "$1" testLiveVkmsAtomicScanoutAndWriteback
    ' _ "$TEST_BIN"
fi

CARD="${PHOSPHOR_VKMS_DEVICE:-}"
if [ -z "$CARD" ]; then
    if ! CARD=$(find_vkms_card); then
        echo "No vkms DRM device found. Load vkms with enable_writeback=1 or pass --vm." >&2
        exit 77
    fi
fi

exec env PHOSPHOR_VKMS_DEVICE="$CARD" "$TEST_BIN" testLiveVkmsAtomicScanoutAndWriteback
