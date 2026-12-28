#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Capture one output of a running --test-mode Phosphor instance to a PNG file.
# Usage: capture.sh <png-path> [output-name]

set -euo pipefail

if [[ $# -lt 1 ]]; then
    echo "usage: $0 <png-path> [output-name]" >&2
    exit 2
fi

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "${SCRIPT_DIR}/../.." && pwd)"
PHOSPHORCTL_BIN="${PHOSPHORCTL_BIN:-${PHOSPHOR_BUILD_DIR:-${REPO_ROOT}/build}/bin/phosphorctl}"

PNG_PATH="$1"
if [[ "${PNG_PATH}" != /* ]]; then
    PNG_PATH="${PWD}/${PNG_PATH}"
fi
OUTPUT_NAME="${2:-}"

if [[ ! -x "${PHOSPHORCTL_BIN}" ]]; then
    echo "error: phosphorctl binary not found at ${PHOSPHORCTL_BIN}" >&2
    exit 1
fi

ARGS=()
if [[ -n "${PHOSPHOR_SOCKET:-}" ]]; then
    ARGS+=("--socket" "${PHOSPHOR_SOCKET}")
fi

exec "${PHOSPHORCTL_BIN}" "${ARGS[@]}" call test.capture --timeout 60 \
    --arg "output=${OUTPUT_NAME}" \
    --arg "pngPath=${PNG_PATH}"
