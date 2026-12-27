<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Screen capture, VRR, and tearing control

This page explains how Phosphor exposes Wayland screen capture, variable refresh rate (VRR) policy, frame pacing, and asynchronous tearing page flips. It is for users and developers who configure displays or build capture clients.

## Screen capture protocols

Phosphor implements the `ext-image-capture-source-v1` and `ext-image-copy-capture-v1` Wayland protocols.

| Global | Version | Purpose |
| --- | --- | --- |
| `ext_output_image_capture_source_manager_v1` | 1 | Creates a capture source from a `wl_output` resource. |
| `ext_foreign_toplevel_image_capture_source_manager_v1` | 1 | Creates a capture source from an `ext_foreign_toplevel_handle_v1` resource. |
| `ext_image_copy_capture_manager_v1` | 1 | Opens frame capture sessions and cursor capture sessions for a source. |

All three capture globals are privileged. Phosphor hides them from clients that connect through `wp_security_context_v1` sandboxes.

Each capture session advertises the source buffer dimensions and supported `wl_shm` formats (`ARGB8888` and `XRGB8888`). When the active Vulkan device exposes a DRM node and importable capture formats, the session also advertises `dmabuf_device` and `dmabuf_format` events. Clients then capture frames on the GPU into `zwp_linux_dmabuf_v1` buffers. Null and software Vulkan renderers without a DRM device omit the DMA-BUF events and capture through `wl_shm`. The first frame captures the full source immediately. Each subsequent frame waits until the captured output or toplevel accumulates new damage.

Passing `EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS` composites the cursor onto captured output frames. Omitting the option renders the output without the cursor so a client can track the cursor separately through `create_pointer_cursor_session`.

When the session is locked through `ext_session_lock_v1`, Phosphor fills foreign toplevel captures with solid black instead of reading unlocked window contents. While locked, Phosphor also withholds cursor events on toplevel cursor sessions. When a captured output is removed or a captured toplevel closes, Phosphor sends `stopped` on the session and fails any pending frame with `STOPPED`.

`phosphorctl call session.captures` lists each open capture of an output or a window, with the program that made it. The event `session.capturesChanged` tells when a capture starts or ends. A session that copies only the pointer is not in the list. The shell copies windows for its own previews, so the list has these too.

## Tearing control

Phosphor implements `wp_tearing_control_manager_v1` v1. Phosphor publishes this global only when the active backend supports atomic asynchronous page flips. Headless and nested Wayland backends do not publish `wp_tearing_control_manager_v1`.

A client attaches a `wp_tearing_control_v1` object to a `wl_surface` and calls `set_presentation_hint` with `VSYNC` or `ASYNC`. The hint is double-buffered and takes effect on the next `wl_surface.commit`. Destroying the `wp_tearing_control_v1` object reverts the pending hint to `VSYNC`.

## Variable refresh rate and async flips

The DRM backend queries each connector's `vrr_capable` property and the kernel's `DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP` capability at startup.

| VRR mode | Behavior |
| --- | --- |
| `off` | Disables `VRR_ENABLED` unless an output explicitly enables adaptive sync through `zwlr_output_manager_v1`. |
| `fullscreen` | Enables `VRR_ENABLED` on any VRR-capable output that displays a visible fullscreen window. |
| `on` | Enables `VRR_ENABLED` on every active VRR-capable output. |

Asynchronous page flips require three conditions:

1. The `display.allowTearing` setting is `true`.
2. The active DRM backend reports `DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP`.
3. The fullscreen window or direct-scanout surface commits `WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC`.

Before submitting an asynchronous flip, the KMS backend builds a minimal atomic request that updates only primary-plane `FB_ID`, optional `IN_FENCE_FD`, and optional `FB_DAMAGE_CLIPS`. It validates the request with `DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_PAGE_FLIP_ASYNC` and retries without `FB_DAMAGE_CLIPS` if needed. If the test commit fails, the backend falls back to a normal synchronous flip for that frame. It also uses a synchronous flip when a modeset, VRR change, format change, or hardware cursor update is pending. When an asynchronous flip completes, `wp_presentation` omits `WP_PRESENTATION_FEEDBACK_KIND_VSYNC`.

## Frame pacing

Each output has a frame clock that ticks once for each refresh, at absolute `CLOCK_MONOTONIC` deadlines. A 60 Hz output gets 60 ticks per second, with no drift.

| Backend | What paces a frame | Present time in `wp_presentation` feedback |
| --- | --- | --- |
| Headless | A virtual vblank at each multiple of the refresh period | The vblank of the tick |
| Nested Wayland | The frame callback of the host compositor | The time of the render |
| DRM/KMS | The page flip of the kernel, and a tick half a period before each vblank | The hardware time of the page flip |

- The `seq` value of `wp_presentation_feedback.presented` counts refreshes. Its step between two frames is the number of refresh periods between their present times.
- `wp_commit_timing_v1`: a commit with a target time is ready when the next frame presents at or after the target. A frame never shows the commit before the target.
- A commit that changes nothing causes no render. A `wp_fifo_v1` client that sends a second, empty commit for each frame renders one frame.
- A fullscreen window draws above the top layer of `wlr-layer-shell` on its output. The overlay layer and a top-layer surface with exclusive keyboard interactivity still draw.

## Configuration and IPC

Configure VRR and tearing in `$XDG_CONFIG_HOME/phosphor/config.json`:

```json
{
  "display": {
    "vrr": "fullscreen",
    "allowTearing": false
  }
}
```

Inspect and update display settings at run time with `phosphorctl`:

```sh
phosphorctl call outputs.list
phosphorctl call config.set display.vrr fullscreen
phosphorctl call config.set display.allowTearing true
phosphorctl call outputs.setPower --arg on=false
```

`config.set` also saves the value. With `false` as the last argument, the value is temporary.
[phosphorctl.md](phosphorctl.md) lists each function and event of these targets with its arguments and errors.

## Test recording

`test.capture` reads one frame and writes a PNG. At 1920x1080 this takes tens of milliseconds, which is too slow for
video. In `--test-mode`, `test.recordStart` streams every frame of an output to a file or a FIFO instead.

The stream is raw RGBA8888 with premultiplied alpha, top row first, and no header. It has one frame for each refresh
period of the output, also while the screen does not change. So a player reads it at the output's refresh rate.

| Call | Arguments | Answer |
| --- | --- | --- |
| `test.recordStart` | `output` (empty: the first enabled output), `path` (absolute) | `ok`, `output`, `path`, `width`, `height`, `pixelFormat` (`rgba`), `refreshMilliHz`, `frameRate` |
| `test.recordStop` | `output` (empty: the only recording) | `ok`, `output`, `framesPresented`, `framesWritten`, `framesDropped`, `bytesWritten`, `readbacks`, `readbackMsAverage`, `error` (empty). When the stream ended with an error, the call fails with `WRITE_FAILED`. The detail then has these fields, and `error` has the reason |

- Phosphor copies each frame into a texture of its own before it presents the frame, and reads the copy back at the
  start of the next frame. So the read-back does not wait for a host compositor or the display to release the
  presented buffer. A writer thread writes the stream.
- The stream starts with the first frame after `test.recordStart`. Phosphor renders that frame at once.
- A recorded output uses neither direct scanout nor overlay planes, so that each frame goes through the compositor.
- An HDR output records the PQ-encoded BT.2020 frames that it presents, at 8 bits for each channel. A 10-bit buffer
  loses its 2 low bits. The stream does not tone-map them to SDR.
- A capture of a recorded output (`test.capture`, screencopy or the portal) does not change the recorded frames. In a
  windowed session, `test.capture` can present one more frame, and the recording then has that frame too.
- The frames form a grid of refresh periods from the first frame. When no new frame comes, the writer repeats the last
  one as real time passes, 200 ms behind it.
- The path can be a FIFO. Phosphor opens it when the reader opens it. The stream then starts at that time, with the
  newest frame.
- The stream ends with an error when it cannot open or write the path, when a frame cannot be copied or read back,
  when the output changes its mode or turns HDR on or off, when the output goes away, or when the GPU device is lost.
  `test.recordStop` then fails with that error, and its detail has the totals. The output can record again.

`scripts/nested/record.sh` records with `ffmpeg` (H.264), or keeps the raw stream for a path that ends in `.rgba`. The
H.264 path also needs `setsid` and `setpriv` from util-linux. The script stops the recording when it exits, also after
an error or a signal. When a SIGKILL ends the script, ffmpeg stops too, and the compositor ends the recording.

For H.264, the seconds count from when ffmpeg opens the stream.

To record 10 s of `HEADLESS-1`:

```sh
scripts/nested/record.sh demo.mp4 10 HEADLESS-1
```

## Limits

| Item | Limit | Behavior at limit |
| --- | --- | --- |
| Capture buffer transport | `wl_shm` (`ARGB8888`, `XRGB8888`) and `zwp_linux_dmabuf_v1` (`ARGB8888`, `XRGB8888`, `ABGR8888`, `XBGR8888` when a Vulkan DRM device is active) | Buffers with other formats, unsupported modifiers, or wrong dimensions fail with `BUFFER_CONSTRAINTS`. |
| Active frames per capture session | 1 `ext_image_copy_capture_frame_v1` | Calling `create_frame` again disconnects the client with `DUPLICATE_FRAME`. |
| Child sessions per cursor session | 1 `get_capture_session` call | Calling `get_capture_session` again disconnects the client with `DUPLICATE_SESSION`. |
| Tearing control objects per surface | 1 `wp_tearing_control_v1` | Calling `get_tearing_control` again disconnects the client with `TEARING_CONTROL_EXISTS`. |
| Asynchronous page flips | Native DRM/KMS backend only | Unsupported backends omit `wp_tearing_control_manager_v1` and commit synchronously. |
| Frames that wait for the writer of a test recording | 8 frames (about 66 MB at 1920x1080) | Phosphor drops the new frame, and the frame before it fills its periods. `framesDropped` counts the drops. |
| Start of `ffmpeg` in `record.sh` | 30 s until it reads the stream | The script ends with an error. |
| Stop of a test recording | 2 s for the reader to take the rest of the stream | The stream ends with an error, and the compositor goes on. |

## Troubleshooting

- If `wp_tearing_control_manager_v1` is absent in `wayland-info`, verify that Phosphor uses DRM with `DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP`.
- If a capture client cannot bind `ext_image_copy_capture_manager_v1`, verify that the client runs outside a `wp_security_context_v1` sandbox.
- If a monitor stays at a fixed refresh rate with `vrr` set to `fullscreen`, check `vrrCapable` in `outputs.list`. Then verify that Adaptive Sync is enabled in the monitor firmware.

## See also

- [session.md](session.md) for JSON configuration reload and IPC targets.
- [effects.md](effects.md) for compositor rendering effects.
