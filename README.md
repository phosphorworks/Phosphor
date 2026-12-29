<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Phosphor

Phosphor is the Wayland compositor of the phosphor-works suite. It uses a data-oriented core with generational handles,
structure-of-arrays tables, index-array scene trees, and per-frame arena allocation.

## Features

- Data-oriented compositor core with generational slot maps, flat component tables, and zero-allocation steady-state
  frame planning.
- Per-surface FIFO commit queues with ref-counted cached-state locks, synced extension state, and synchronized
  subsurfaces.
- Buffer-keyed output damage rings, front-to-back occlusion and background clear culling, corner-aware opaque regions,
  and per-surface output tracking.
- Static `phosphor` Qt QPA plugin and `QRhi::Vulkan` renderer with headless swapchains, `wl_shm` damage uploads,
  rounded-corner shaders, software cursor, and debug modes.
- Headless, nested Wayland, and native DRM/KMS backends (`--backend=headless|wayland|drm`) with repeatable
  `--output WxH[@scale][+x,y]` definitions, `--test-mode` IPC (`test.capture`, `test.dump`, `test.recordStart`,
  `test.recordStop`), `phosphorctl`, and `scripts/nested/`. The Vulkan validation layers load only with
  `--vulkan-validation` or `PHOSPHOR_VULKAN_VALIDATION=1`.
- Core shell and output protocols: `wl_compositor` v6, `wl_subcompositor` v1, `wl_shm` v2, `wl_output` v4,
  `zxdg_output_manager_v1` v3, `xdg_wm_base` v6, `xdg_session_manager_v1` v1, and `xdg_system_bell_v1` v1 (broadcasts
  `session.systemBell` IPC events).
- Seat and input protocols: `wl_seat` v11 (`wl_pointer`, `wl_keyboard`, `wl_touch`), relative pointer, pointer
  constraints, pointer warp (`wp_pointer_warp_v1` v1), pointer gestures (`zwp_pointer_gestures_v1` v3), drawing
  tablets (`zwp_tablet_manager_v2` v1), cursor shape, keyboard shortcut inhibit, and privileged virtual input
  (`zwp_virtual_keyboard_manager_v1` v1, `zwlr_virtual_pointer_manager_v1` v2).
- Input and binds: `xkbcommon` keymaps and repeat configuration, touchpad, touch screen, and tablet device
  configuration, click/follow-mouse/sloppy focus policies, `PhosphorShortcuts::IBackend` integration, user command binds,
  and host seat forwarding in nested mode.
- Client dma-buf, direct scanout, and sync protocols: `zwp_linux_dmabuf_v1` v5 with debounced scanout feedback
  tranches, black-opaque background elision, rotated `preferred_buffer_transform`, `wp_linux_drm_syncobj_manager_v1`
  v1, `wp_fifo_manager_v1` v1, `wp_commit_timing_manager_v1` v1, `wp_presentation` v2, and `wp_alpha_modifier_v1` v1.
- Client dma-buf ownership: Vulkan import at buffer creation, CPU-side fence waits before latch, acquire and release
  queue-family barriers, and `SYNC_FD` release signaling.
- Rootless XWayland (`phosphor_xwayland`): `xwayland_shell_v1` v1, ICCCM/EWMH window management, `_NET_WM_SYNC_REQUEST`
  layout transactions, and `WM_NORMAL_HINTS` constraints. Bidirectional `CLIPBOARD`, `PRIMARY`, and XDND v5 bridges with
  `INCR`, crash restarts, and configurable HiDPI scaling (`--xwayland-scale-mode=app|compositor`).
- Session and configuration (`phosphor_session`): `phosphor.desktop`, `phosphor-session.target`, `phosphor-portals.conf`,
  systemd/D-Bus activation environment export, XDG autostart, logind `PrepareForSleep` delay lock, and
  `org.freedesktop.ScreenSaver` idle inhibition. Live JSON configuration reload (`session`, `config`, `binds` IPC
  targets) and surface-pack server-side decorations with per-corner radii and cutout-clipped shadows.
- Effects (`effects` IPC target): single-pass analytical Gaussian rounded-box shadows, cached static-background and
  Dual-Kawase live backdrop blur with two-step blur damage and alpha masking, 2D view animations, layout snapshot
  crossfades, 4x4 spring-lattice wobbly windows, window shading, tab groups, and zoom-scaled workspace streams.
- Screen capture, VRR, and tearing (`outputs` IPC target): privileged `ext_image_capture_source_v1` and
  `ext_image_copy_capture_v1` output, foreign-toplevel, and pointer-cursor capture, conditional
  `wp_tearing_control_manager_v1`, DRM VRR policy (`off`, `fullscreen`, `on`), and validated async atomic page flips.
- HDR, color management, and YUV scanout: `wp_color_manager_v1` v1, `wp_color_representation_manager_v1` v1, linear
  `RGBA16F` HDR compositing, and 10-bit ST.2084 PQ encode. Supports multi-plane `NV12`, `P010`, and `YUV420` dma-buf
  import, EDID HDR parsing, DRM `HDR_OUTPUT_METADATA`, and KMS overlay planes.
- Input methods and accessibility (`accessibility` IPC target): `zwp_text_input_manager_v3` v1 and privileged
  `zwp_input_method_manager_v2` v1 with overlay-layer input popups and non-looping keyboard grabs. Supports GPU output
  magnification (`1.0x` to `16.0x`), pointer tracking (`centered`, `proportional`, `push`), color inversion, and
  grayscale filtering on SDR and HDR outputs. Screen readers get the QML surfaces of Phosphor over AT-SPI.
- Luau scripting plugins (`plugins` IPC target): isolated per-plugin `PhosphorScripting::LuauEngine` virtual machines
  with a shared `ThreadCpu` watchdog, configurable memory caps, frozen `phosphor` action prelude, strict host-side
  action validation, and auto-disable on repeated timeouts or memory exhaustion.

## Install

Phosphor does not publish packages yet. Build Phosphor from source during development.

## Build

Build requirements:

- CMake 3.25 or newer, Ninja, and Extra CMake Modules (ECM) 6.26 or newer
- A C/C++23 compiler
- Qt 6.11 or newer (`Concurrent`, `Core`, `DBus`, `Gui` with private headers, `Network`, `Qml`, `Quick`, `QuickControls2`, `ShaderTools` with private headers, `Svg`, `WaylandClient` with private headers, `Widgets`, and `Test`)
- Vulkan headers and a Vulkan driver (with Khronos validation layers for tests)
- `pkg-config`, `wayland-server` 1.22 or newer, `wayland-client` 1.22 or newer, `wayland-protocols` 1.37 or newer, `libdrm` 2.4.100 or newer, `libpipewire` 1.0 or newer, `libudev`, `libinput`, `libseat`, `xkbcommon` 1.5 or newer, and `libxcb` (`xcb`, `xcb-composite`, `xcb-icccm`, `xcb-sync`, `xcb-xfixes`)
- `wayland-scanner`, optional `Xwayland` for X11 clients, and optional `wayland-info`

1. Run the `dev` workflow to configure, build, and test:

   ```sh
   cmake --workflow --preset dev
   ```

2. Start a headless instance with two outputs:

   ```sh
   ./build/phosphor --output 1920x1080@1+0,0 --output 2560x1440@2+1920,0 --print-socket
   ```

## Documentation

See [docs/README.md](docs/README.md), [docs/capture-and-display.md](docs/capture-and-display.md), [docs/effects.md](docs/effects.md), [docs/hdr-and-color.md](docs/hdr-and-color.md), [docs/input-methods-and-accessibility.md](docs/input-methods-and-accessibility.md), [docs/phosphorctl.md](docs/phosphorctl.md), [docs/scripting.md](docs/scripting.md), [docs/session.md](docs/session.md), and [docs/xwayland.md](docs/xwayland.md).

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md).

## License

Phosphor, its tests, and its tools are licensed under `GPL-3.0-or-later`. See `LICENSES/`.
