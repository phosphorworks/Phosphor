#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Record one output of a running --test-mode Phosphor instance for some seconds.
# The compositor streams one raw RGBA8888 frame for each refresh period (test.recordStart).
# A path that ends in .rgba keeps the raw stream. Any other path goes through ffmpeg (H.264, yuv420p).
# The script always stops the recording when it exits, also after an error or a signal.
# Usage: record.sh <video-path> <seconds> [output-name]

set -euo pipefail

if [[ $# -lt 2 ]]; then
    echo "usage: $0 <video-path> <seconds> [output-name]" >&2
    exit 2
fi

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd -- "${SCRIPT_DIR}/../.." && pwd)"
PHOSPHORCTL_BIN="${PHOSPHORCTL_BIN:-${PHOSPHOR_BUILD_DIR:-${REPO_ROOT}/build}/bin/phosphorctl}"

VIDEO_PATH="$1"
if [[ "${VIDEO_PATH}" != /* ]]; then
    VIDEO_PATH="${PWD}/${VIDEO_PATH}"
fi
SECONDS_TO_RECORD="$2"
OUTPUT_NAME="${3:-}"

if [[ ! "${SECONDS_TO_RECORD}" =~ ^[0-9]+([.][0-9]+)?$ ]]; then
    echo "error: <seconds> must be a number, not '${SECONDS_TO_RECORD}'" >&2
    exit 2
fi
if [[ ! -x "${PHOSPHORCTL_BIN}" ]]; then
    echo "error: phosphorctl binary not found at ${PHOSPHORCTL_BIN}" >&2
    exit 1
fi

RAW=0
if [[ "${VIDEO_PATH}" == *.rgba ]]; then
    RAW=1
elif ! command -v ffmpeg >/dev/null 2>&1; then
    echo "error: ffmpeg not found in PATH. Record to a .rgba path for the raw stream" >&2
    exit 1
elif ! command -v setsid >/dev/null 2>&1 || ! command -v setpriv >/dev/null 2>&1; then
    echo "error: setsid or setpriv (util-linux) not found in PATH. Record to a .rgba path for the raw stream" >&2
    exit 1
fi

CTL=("${PHOSPHORCTL_BIN}")
if [[ -n "${PHOSPHOR_SOCKET:-}" ]]; then
    CTL+=("--socket" "${PHOSPHOR_SOCKET}")
fi

WORK_DIR="$(mktemp -d)"
FIFO="${WORK_DIR}/frames.fifo"
STREAM_PATH="${VIDEO_PATH}"
if [[ "${RAW}" == 0 ]]; then
    mkfifo "${FIFO}"
    STREAM_PATH="${FIFO}"
fi

RECORDING=0
FFMPEG_PID=""
SLEEP_PID=""
STOP_JSON=""

# Run "$@" without the file descriptors that this script inherited, such as the lock of a run-slot slot. A child
# that outlives the script then holds none of them. Call it in a subshell: it replaces the shell with "$@".
without_inherited_fds() {
    local fd
    for fd in /proc/"${BASHPID}"/fd/*; do
        fd="${fd##*/}"
        if [[ "${fd}" =~ ^[0-9]+$ && "${fd}" -gt 2 && "${fd}" != 255 ]]; then
            eval "exec ${fd}>&-" 2>/dev/null || true
        fi
    done
    exec "$@"
}

# Stop the recording, then let ffmpeg finish its file. Runs once, from the EXIT trap.
cleanup() {
    local status=$?
    # A second signal must not end the cleanup before it stops the recording and ffmpeg.
    trap '' INT TERM
    if [[ -n "${SLEEP_PID}" ]]; then
        kill "${SLEEP_PID}" 2>/dev/null || true
        wait "${SLEEP_PID}" 2>/dev/null || true
    fi
    if [[ "${RECORDING}" == 1 ]]; then
        RECORDING=0
        STOP_JSON="$("${CTL[@]}" call test.recordStop --timeout 60 --arg "output=${OUTPUT_NAME}" 2>&1)" || status=1
        printf '%s\n' "${STOP_JSON}"
        if ! grep -q '"ok": true' <<<"${STOP_JSON}"; then
            status=1
        fi
    fi
    if [[ -n "${FFMPEG_PID}" ]]; then
        # An ffmpeg that has not opened the FIFO yet waits for a writer. A short read-write open lets its open
        # return. ffmpeg then reads the end of the stream, writes the trailer of its file and exits. ffmpeg can
        # start its open at any time, so the loop opens the FIFO again until ffmpeg exits.
        local waited=0 probe
        while kill -0 "${FFMPEG_PID}" 2>/dev/null && [[ "${waited}" -lt 300 ]]; do
            { exec {probe}<>"${FIFO}"; exec {probe}>&-; } 2>/dev/null || true
            sleep 0.1
            waited=$((waited + 1))
        done
        if kill -0 "${FFMPEG_PID}" 2>/dev/null; then
            echo "error: ffmpeg did not finish within 30 s" >&2
            kill "${FFMPEG_PID}" 2>/dev/null || true
            sleep 2
            kill -KILL "${FFMPEG_PID}" 2>/dev/null || true
            status=1
        fi
        wait "${FFMPEG_PID}" 2>/dev/null || status=1
    fi
    rm -rf -- "${WORK_DIR}"
    exit "${status}"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# For a FIFO, the compositor opens the stream from its writer thread when ffmpeg opens the FIFO for reading.
# A signal during the start call waits until RECORDING is set, so that cleanup stops the recording. phosphorctl
# ignores INT and TERM, so the call always completes. RECORDING stays 0 when the call fails. The recording that the
# compositor reports can belong to another caller.
PENDING_STATUS=""
trap 'PENDING_STATUS=130' INT
trap 'PENDING_STATUS=143' TERM
START_JSON="$(
    trap '' INT TERM
    "${CTL[@]}" call test.recordStart --timeout 60 --arg "output=${OUTPUT_NAME}" --arg "path=${STREAM_PATH}"
)"
RECORDING=1
trap 'exit 130' INT
trap 'exit 143' TERM
if [[ -n "${PENDING_STATUS}" ]]; then
    exit "${PENDING_STATUS}"
fi
printf '%s\n' "${START_JSON}"

if [[ "${RAW}" == 0 ]]; then
    # phosphorctl prints indented JSON with one key per line, which this reads without jq.
    json_field() {
        sed -n "s/^ *\"$1\": *\"\{0,1\}\([^\",]*\)\"\{0,1\},\{0,1\}$/\1/p" <<<"${START_JSON}" | head -n 1
    }
    WIDTH="$(json_field width)"
    HEIGHT="$(json_field height)"
    REFRESH_MILLIHZ="$(json_field refreshMilliHz)"
    if [[ -z "${WIDTH}" || -z "${HEIGHT}" || -z "${REFRESH_MILLIHZ}" ]]; then
        echo "error: unexpected test.recordStart answer: ${START_JSON}" >&2
        exit 1
    fi
    # ffmpeg runs in a session of its own, so that a Ctrl-C from the terminal does not reach it. cleanup then stops
    # the recording first, and ffmpeg reads the end of the stream. When this script dies without its cleanup, the
    # kernel sends ffmpeg SIGTERM (setpriv --pdeathsig). ffmpeg then closes the FIFO, and the recording ends.
    # The subshell is not a process group leader, so setsid does not fork, and the parent of ffmpeg is this script.
    # A script that dies before setpriv sets the signal sends none. So sh checks, after setpriv, that this script is
    # still its parent.
    # shellcheck disable=SC2016 # sh expands these, not this script.
    (without_inherited_fds setsid --wait setpriv --pdeathsig TERM \
        sh -c '[ "${PPID}" = "$1" ] || exit 1; shift; exec "$@"' sh "$$" \
        ffmpeg -nostdin -hide_banner -loglevel error -y -f rawvideo -pixel_format rgba \
        -video_size "${WIDTH}x${HEIGHT}" -framerate "${REFRESH_MILLIHZ}/1000" -i "${FIFO}" -c:v libx264 \
        -preset veryfast -pix_fmt yuv420p "${VIDEO_PATH}") &
    FFMPEG_PID=$!
    # The seconds count from the moment when ffmpeg reads the stream. On a busy machine ffmpeg can start later than
    # the recording should end, and a stop before that leaves no video.
    ffmpeg_reads() {
        local fd
        for fd in /proc/"${FFMPEG_PID}"/fd/*; do
            [[ "${fd}" -ef "${FIFO}" ]] && return 0
        done
        return 1
    }
    READ_DEADLINE=$((SECONDS + 30))
    while ! ffmpeg_reads; do
        if ! kill -0 "${FFMPEG_PID}" 2>/dev/null; then
            echo "error: ffmpeg ended before it read the stream" >&2
            exit 1
        fi
        if ((SECONDS >= READ_DEADLINE)); then
            echo "error: the stream did not start within 30 s" >&2
            exit 1
        fi
        sleep 0.05
    done
fi

# A background sleep lets the INT and TERM traps run at once.
(without_inherited_fds sleep "${SECONDS_TO_RECORD}") &
SLEEP_PID=$!
wait "${SLEEP_PID}"
SLEEP_PID=""
