#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Launch an isolated Phosphor session for automated or interactive nested testing.
# Defaults to --backend=headless. Set PHOSPHOR_NESTED_VISIBLE=1 to open host
# Wayland windows (--backend=wayland). Writes env.sh into the session directory.

set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "${SCRIPT_DIR}/../.." && pwd)"

PHOSPHOR_BIN="${PHOSPHOR_BIN:-${PHOSPHOR_BUILD_DIR:-${REPO_ROOT}/build}/bin/phosphor}"
PHOSPHORCTL_BIN="${PHOSPHORCTL_BIN:-${PHOSPHOR_BUILD_DIR:-${REPO_ROOT}/build}/bin/phosphorctl}"

if [[ ! -x "${PHOSPHOR_BIN}" ]]; then
    echo "error: phosphor binary not found at ${PHOSPHOR_BIN}" >&2
    exit 1
fi

OUTPUT_ARGS=()
EXTRA_ARGS=()
while [[ $# -gt 0 ]]; do
    case "$1" in
        -o|--output)
            if [[ $# -lt 2 ]]; then
                echo "error: --output requires a WxH[@scale][+x,y] argument" >&2
                exit 2
            fi
            OUTPUT_ARGS+=("--output" "$2")
            shift 2
            ;;
        --output=*)
            OUTPUT_VAL="${1#--output=}"
            if [[ -z "${OUTPUT_VAL}" ]]; then
                echo "error: --output requires a WxH[@scale][+x,y] argument" >&2
                exit 2
            fi
            OUTPUT_ARGS+=("--output" "${OUTPUT_VAL}")
            shift
            ;;
        *)
            EXTRA_ARGS+=("$1")
            shift
            ;;
    esac
done

if [[ ${#OUTPUT_ARGS[@]} -eq 0 ]]; then
    OUTPUT_ARGS=("--output" "1280x720")
fi

BACKEND="headless"
if [[ "${PHOSPHOR_NESTED_VISIBLE:-0}" == "1" ]]; then
    BACKEND="wayland"
fi

HOST_WAYLAND_DISPLAY="${WAYLAND_DISPLAY:-}"
HOST_XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-}"
if [[ "${BACKEND}" == "wayland" ]]; then
    if [[ -z "${HOST_WAYLAND_DISPLAY}" ]]; then
        echo "error: WAYLAND_DISPLAY must be set when PHOSPHOR_NESTED_VISIBLE=1" >&2
        exit 1
    fi
    if [[ "${HOST_WAYLAND_DISPLAY}" != /* && -n "${HOST_XDG_RUNTIME_DIR}" ]]; then
        HOST_WAYLAND_DISPLAY="${HOST_XDG_RUNTIME_DIR}/${HOST_WAYLAND_DISPLAY}"
    fi
fi

if [[ -n "${PHOSPHOR_SESSION_DIR:-}" ]]; then
    SESSION_DIR="${PHOSPHOR_SESSION_DIR}"
    mkdir -p "${SESSION_DIR}"
else
    SESSION_DIR="$(mktemp -d /tmp/phosphor-nested-XXXXXX)"
fi
chmod 700 "${SESSION_DIR}"

mkdir -p \
    "${SESSION_DIR}/home" \
    "${SESSION_DIR}/runtime" \
    "${SESSION_DIR}/config" \
    "${SESSION_DIR}/cache" \
    "${SESSION_DIR}/data" \
    "${SESSION_DIR}/state"
chmod 700 "${SESSION_DIR}/runtime"

CHILD_RUNTIME_DIR="${SESSION_DIR}/runtime"
STDOUT_LOG="${SESSION_DIR}/phosphor.stdout"
STDERR_LOG="${SESSION_DIR}/phosphor.stderr"
ENV_FILE="${SESSION_DIR}/env.sh"

CMD=(
    "${PHOSPHOR_BIN}"
    "--backend=${BACKEND}"
    "--test-mode"
    "--print-socket"
    "--print-ipc-socket"
    "${OUTPUT_ARGS[@]}"
    "${EXTRA_ARGS[@]}"
)

launch_inner() {
    export HOME="${SESSION_DIR}/home"
    export XDG_RUNTIME_DIR="${CHILD_RUNTIME_DIR}"
    export XDG_CONFIG_HOME="${SESSION_DIR}/config"
    export XDG_CACHE_HOME="${SESSION_DIR}/cache"
    export XDG_DATA_HOME="${SESSION_DIR}/data"
    export XDG_STATE_HOME="${SESSION_DIR}/state"
    unset DISPLAY PHOSPHOR_SOCKET PHOSPHOR_PLACEMENT_SOCKET QT_QPA_PLATFORM
    if [[ "${BACKEND}" == "wayland" ]]; then
        export WAYLAND_DISPLAY="${HOST_WAYLAND_DISPLAY}"
    else
        unset WAYLAND_DISPLAY
    fi

    "${CMD[@]}" >"${STDOUT_LOG}" 2>"${STDERR_LOG}" &
    PHOSPHOR_PID=$!

    cleanup() {
        if kill -0 "${PHOSPHOR_PID}" 2>/dev/null; then
            kill -TERM "${PHOSPHOR_PID}" 2>/dev/null || true
            wait "${PHOSPHOR_PID}" 2>/dev/null || true
        fi
    }
    trap cleanup EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM

    for _ in $(seq 1 100); do
        if ! kill -0 "${PHOSPHOR_PID}" 2>/dev/null; then
            echo "error: phosphor exited before becoming ready:" >&2
            cat "${STDERR_LOG}" >&2
            exit 1
        fi
        if [[ $(wc -l <"${STDOUT_LOG}") -ge 2 ]]; then
            break
        fi
        sleep 0.05
    done

    if [[ $(wc -l <"${STDOUT_LOG}") -lt 2 ]]; then
        echo "error: timed out waiting for phosphor sockets:" >&2
        cat "${STDERR_LOG}" >&2
        exit 1
    fi

    NESTED_WAYLAND_DISPLAY="$(sed -n '1p' "${STDOUT_LOG}")"
    NESTED_PHOSPHOR_SOCKET="$(sed -n '2p' "${STDOUT_LOG}")"
    if [[ -z "${NESTED_WAYLAND_DISPLAY}" || -z "${NESTED_PHOSPHOR_SOCKET}" ]]; then
        echo "error: phosphor did not print both socket names:" >&2
        cat "${STDERR_LOG}" >&2
        exit 1
    fi

    {
        printf 'export HOME=%q\n' "${SESSION_DIR}/home"
        printf 'export XDG_RUNTIME_DIR=%q\n' "${CHILD_RUNTIME_DIR}"
        printf 'export XDG_CONFIG_HOME=%q\n' "${SESSION_DIR}/config"
        printf 'export XDG_CACHE_HOME=%q\n' "${SESSION_DIR}/cache"
        printf 'export XDG_DATA_HOME=%q\n' "${SESSION_DIR}/data"
        printf 'export XDG_STATE_HOME=%q\n' "${SESSION_DIR}/state"
        printf 'export WAYLAND_DISPLAY=%q\n' "${NESTED_WAYLAND_DISPLAY}"
        printf 'export PHOSPHOR_SOCKET=%q\n' "${NESTED_PHOSPHOR_SOCKET}"
        # The instance has its own one, which clients find by WAYLAND_DISPLAY.
        printf 'unset PHOSPHOR_PLACEMENT_SOCKET\n'
        if [[ -n "${DBUS_SESSION_BUS_ADDRESS:-}" ]]; then
            printf 'export DBUS_SESSION_BUS_ADDRESS=%q\n' "${DBUS_SESSION_BUS_ADDRESS}"
        else
            printf 'unset DBUS_SESSION_BUS_ADDRESS\n'
        fi
        printf 'export PHOSPHORCTL_BIN=%q\n' "${PHOSPHORCTL_BIN}"
        printf 'export PHOSPHOR_SESSION_DIR=%q\n' "${SESSION_DIR}"
    } >"${ENV_FILE}"

    echo "PHOSPHOR_SESSION_DIR=${SESSION_DIR}"
    echo "PHOSPHOR_ENV=${ENV_FILE}"
    echo "WAYLAND_DISPLAY=${NESTED_WAYLAND_DISPLAY}"
    echo "PHOSPHOR_SOCKET=${NESTED_PHOSPHOR_SOCKET}"

    wait "${PHOSPHOR_PID}"
}

if command -v dbus-run-session >/dev/null 2>&1 && [[ "${PHOSPHOR_NO_DBUS_SESSION:-0}" != "1" ]]; then
    DBUS_CONF="${SESSION_DIR}/dbus-session.conf"
    cat >"${DBUS_CONF}" <<EOF
<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>session</type>
  <listen>unix:dir=${CHILD_RUNTIME_DIR}</listen>
  <policy context="default">
    <allow send_destination="*" eavesdrop="true"/>
    <allow eavesdrop="true"/>
    <allow own="*"/>
  </policy>
</busconfig>
EOF
    export -f launch_inner
    export CHILD_RUNTIME_DIR SESSION_DIR BACKEND HOST_WAYLAND_DISPLAY STDOUT_LOG STDERR_LOG ENV_FILE PHOSPHORCTL_BIN
    exec dbus-run-session --config-file="${DBUS_CONF}" -- bash -c '
        set -euo pipefail
        CMD=("$@")
        launch_inner
    ' -- "${CMD[@]}"
else
    unset DBUS_SESSION_BUS_ADDRESS
    launch_inner
fi
