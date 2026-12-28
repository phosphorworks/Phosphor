#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Dump committed outputs, views, surfaces, and renderer stats of a running
# --test-mode Phosphor instance as JSON via phosphorctl.

set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "${SCRIPT_DIR}/../.." && pwd)"
PHOSPHORCTL_BIN="${PHOSPHORCTL_BIN:-${PHOSPHOR_BUILD_DIR:-${REPO_ROOT}/build}/bin/phosphorctl}"

if [[ ! -x "${PHOSPHORCTL_BIN}" ]]; then
    echo "error: phosphorctl binary not found at ${PHOSPHORCTL_BIN}" >&2
    exit 1
fi

ARGS=()
if [[ -n "${PHOSPHOR_SOCKET:-}" ]]; then
    ARGS+=("--socket" "${PHOSPHOR_SOCKET}")
fi

exec "${PHOSPHORCTL_BIN}" "${ARGS[@]}" call test.dump --timeout 60
