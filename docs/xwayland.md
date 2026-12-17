<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# XWayland

This page describes how Phosphor runs rootless XWayland, manages X11 windows, bridges selections, and scales X11 applications on HiDPI and mixed-scale outputs. Developers and users who configure X11 scaling read this page.

## Architecture

Phosphor runs `Xwayland` as a rootless child process with `-rootless`, `-noreset`, `-auth`, `-listenfd`, and `-wm`. The `phosphor_xwayland` library links `libxcb` directly and stays free of Qt and `QObject`.

- `XwaylandServer` allocates a display lock file, a private Xauthority cookie, and X11 sockets. It waits for `SIGUSR1` readiness and restarts crashed servers with exponential backoff.
- `XwaylandShellGlobal` exposes `xwayland_shell_v1` only to the XWayland client and pairs each X11 window with its `wl_surface` through `WL_SURFACE_SERIAL`.
- `XwaylandWm` implements ICCCM, EWMH, override-redirect popups, `WM_NORMAL_HINTS` size constraints, and `_NET_WM_SYNC_REQUEST` synchronization inside `LayoutTransactionManager`.
- `XwaylandSelection` bridges `CLIPBOARD`, `PRIMARY`, and XDND v5 drag and drop in both directions with asynchronous `INCR` chunked transfers.

## Command-line options

| Option | Values | Effect |
| --- | --- | --- |
| `--no-xwayland` | flag | Disables rootless XWayland startup. |
| `--xwayland-scale-mode` | `app` (default), `compositor`, `unscaled` | Sets the X11 HiDPI and mixed-scale policy. |
| `--print-x11-display` | flag | Prints the assigned X11 `DISPLAY` name to standard output when XWayland is ready. |

## Fractional and mixed-scale policy

X11 uses one shared root coordinate space and has no per-output fractional scale protocol. Phosphor supports three modes through `--xwayland-scale-mode`:

| Mode | CLI value | Behavior |
| --- | --- | --- |
| App-scaled (default) | `app` | Sets XWayland output scale to `ceil(maxOutputScale)` (1 to 4) and writes `Xft.dpi` and `Xcursor.size` to root `RESOURCE_MANAGER`. X11 apps render natively at HiDPI resolution, and Phosphor maps X11 coordinates back to logical space. |
| Compositor-scaled | `compositor` | Keeps XWayland at scale 1 and `Xft.dpi: 96`. Phosphor scales X11 surfaces up in the GPU renderer on HiDPI and fractional outputs. |
| Unscaled (zero-scaling) | `unscaled` | Runs XWayland at the exact physical output scale (1 X11 pixel equals 1 physical pixel) while keeping `Xft.dpi: 96` and `Xcursor.size: 24`. |

Phosphor defaults to `app` mode so modern X11 toolkits and games render sharply on HiDPI outputs. Mixed-scale outputs keep matching logical window sizes. Switch to `compositor` mode for legacy X11 apps that ignore `Xft.dpi`.

## Limits

| Limit | Value | At the limit |
| --- | --- | --- |
| Crash restarts | 3 attempts (backoff starts at 500 ms, capped at 60 s) | `XwaylandServer` enters `Failed`, releases sockets and lock files, and stops restarting. |
| Selection payload size | 64 MiB (`INCR` starts above 64 KiB) | `XwaylandSelection` aborts the transfer and closes the pipe or ends the `INCR` sequence. |
| Global XWayland scale | 1.0 to 4.0 | Values outside this range clamp to 1.0 or 4.0. |

## See also

- [Documentation index](README.md)
