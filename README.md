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
- Headless and nested Wayland backends (`--backend=headless|wayland`) with repeatable `--output WxH[@scale][+x,y]`
  definitions, `--test-mode` IPC (`test.capture`, `test.dump`), `phosphorctl`, and `scripts/nested/`.
- Core Wayland protocols: `wl_compositor` v6, `wl_subcompositor` v1, `wl_shm` v2, `wl_output` v4,
  `zxdg_output_manager_v1` v3, and `xdg_wm_base` v6 (`xdg_toplevel` and `xdg_popup`).

## Install

Phosphor does not publish packages yet. Build Phosphor from source during development.

## Build

Build requirements:

- CMake 3.25 or newer and Ninja
- A C/C++20 compiler
- Qt 6.11 or newer (`Core`, `Gui` with private headers, `Network`, `Qml`, `ShaderTools`, and `Test`)
- Vulkan headers and a Vulkan driver (with Khronos validation layers for tests)
- `pkg-config`, `wayland-server` 1.22 or newer, `wayland-client` 1.22 or newer, `wayland-protocols` 1.32 or newer, and `libdrm` 2.4.100 or newer
- `wayland-scanner` and optional `wayland-info`

1. Run the `dev` workflow to configure, build, and test:

   ```sh
   cmake --workflow --preset dev
   ```

2. Start a headless instance with two outputs:

   ```sh
   ./build/phosphor --output 1920x1080@1+0,0 --output 2560x1440@2+1920,0 --print-socket
   ```

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md).

## License

Phosphor, its tests, and its tools are licensed under `GPL-3.0-or-later`. See `LICENSES/`.
