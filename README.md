<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Phosphor

Phosphor is the Wayland compositor of the phosphor-works suite. It uses a data-oriented core with generational handles,
structure-of-arrays tables, index-array scene trees, and per-frame arena allocation.

## Features

- Data-oriented compositor core with generational slot maps, flat component tables, and zero-allocation steady-state
  scene flattening.
- Per-surface FIFO commit queues with ref-counted cached-state locks, synced extension state, and synchronized
  subsurfaces.
- Headless backend with repeatable `--output WxH[@scale][+x,y]` output definitions for automated protocol testing.
- Core Wayland protocols: `wl_compositor` v6, `wl_subcompositor` v1, `wl_shm` v2, `wl_output` v4,
  `zxdg_output_manager_v1` v3, and `xdg_wm_base` v6 (`xdg_toplevel` and `xdg_popup`).

## Install

Phosphor does not publish packages yet. Build Phosphor from source during development.

## Build

Build requirements:

- CMake 3.25 or newer and Ninja
- A C/C++20 compiler
- Qt 6.11 or newer (`Core` and `Test`)
- `pkg-config`, `wayland-server` 1.22 or newer, and `wayland-protocols` 1.32 or newer
- `wayland-scanner`, `wayland-client` 1.22 or newer (for tests), and optional `wayland-info`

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
