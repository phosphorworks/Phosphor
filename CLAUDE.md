<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

<!-- BEGIN shared: tools/sync writes this block from workspace/sync/claude-header.md. Change it there. -->
# Phosphor

This file has two parts. The rules that every phosphor-works repository follows come first, from the conventions of
the workspace repository, imported below. The sections after them belong to this repository only: what it is, its
layout, how to build and test it, and its own rules, code, skills and agents, and links to the other repositories.
A section here does not repeat a convention. When a section and the conventions disagree, change one of them so
that they agree.

The Claude Code tooling comes from the plugins that `.claude/settings.json` enables and `workspace/tools/setup`
installs. The `phosphor-works` plugin has the command guard, the shared skills (`phosphor-works:build`, `debug`,
`code-audit`, `record-lesson`, `new-repo`), the shared reviewers, and the lesson index, which adds the lessons that
fit each prompt.

@../workspace/claude/conventions.md
<!-- END shared -->

## Overview

Phosphor is the Wayland compositor of the phosphor-works suite. It links `phosphor-engine-runtime` in later phases and
runs placement in-process with direct calls and no D-Bus between them. The app and repository are `Phosphor`, and its
package is `phosphor`.

Plans live in workspace issues:

- `workspace#6`: runtime seams, decisions, phases, session and protocols.
- `workspace#32`: data-oriented core, rendering, GPU, sync, backends and nested mode.

## Layout

| Path | What |
| --- | --- |
| `src/core/` | Qt-free data-oriented core: `AccessibilityState`, `Handle`, `SlotMap`, `RectRegion`, `ColorState`, `FrameArena`, `DamageRing`, `DecorationStyle`, `Effects`, `FrameScheduler`, `FrameTimer`, `VulkanValidationPolicy`, `Visibility`, `PopupPlacement`, `FramePlan`, `Input`, `InputWords`, `BindActions` and `WorkspaceConfig` (library `phosphor_input_words`), `SessionStore`, index-array `Scene`, `CommitQueueManager`, and `Compositor` |
| `src/backend/` | `IBackend`, `DmabufTypes`, `--output` spec parser, `HeadlessBackend`, nested `WaylandBackend`, and native `drm/` (`KmsDevice`, `SeatSession`, `UdevMonitor`, `LibinputManager`, `DrmBackend`) |
| `src/wayland/` | `Display`, `wl_compositor` v7, `wl_subcompositor` v1, `wl_shm` v2, `wl_output` v4, `zxdg_output_manager_v1` v3, `xdg_wm_base` v7, `xdg_toplevel_tag_manager_v1` v1, `xdg_session_manager_v1` v1, `xdg_system_bell_v1` v1, `zwlr_layer_shell_v1` v5, `zxdg_decoration_manager_v1` v2, `xwayland_shell_v1` v1, `wl_seat` v11, `wp_cursor_shape_manager_v1` v2, `wp_pointer_warp_v1` v1, `wl_data_device_manager` v4, `zwp_text_input_manager_v3` v2, `zwp_input_method_manager_v2` v1, `zwp_pointer_gestures_v1` v3, `zwp_tablet_manager_v2` v1, input extensions, `zwp_linux_dmabuf_v1` v6, `wp_linux_drm_syncobj_manager_v1` v1, `wp_fifo_manager_v1` v1, `wp_commit_timing_manager_v1` v1, `wp_presentation` v3, `wp_alpha_modifier_v1` v1, `wp_color_manager_v1` v3, `wp_color_representation_manager_v1` v1, `wp_tearing_control_manager_v1` v1, and privileged `ext_image_copy_capture_v1` |
| `src/xwayland/` | Qt-free rootless XWayland integration over `libxcb`: `XwaylandServer`, `XwaylandWm` (ICCCM, EWMH, `_NET_WM_SYNC_REQUEST`, `WM_NORMAL_HINTS`, HiDPI/mixed scaling), `XwaylandSelection` (`CLIPBOARD`, `PRIMARY`, XDND v5, `INCR`), and `XwaylandManager` |
| `src/config/` | JSON configuration loader and live reloader (`PhosphorConfigManager`), surface-pack theme loader (`SurfacePackTheme`), and the checks of `config.json` that the compositor and the settings pages share (`ConfigKeys`, library `phosphor_config_checks`) |
| `src/session/` | Session lifecycle manager (`SessionManager`): systemd/D-Bus activation environment export, XDG autostart, logind `PrepareForSleep` delay inhibitor and `LockedHint`, `org.freedesktop.ScreenSaver` idle-inhibit bridge, the sender of Phosphor's own notifications (`DesktopNotifier`), and the private-bus check of `--test-mode --session-bus` (`TestSessionBus`) |
| `src/scripting/` | Qt-boundary sandboxed Luau plugin host (`PluginHost`), bundled frozen prelude (`prelude/phosphor_prelude.luau`), and strict action validation |
| `src/input/` | Qt-boundary `PhosphorShortcutBackend` implementing `PhosphorShortcuts::IBackend` over `InputManager` |
| `src/qpa/` | Static `phosphor` Qt QPA platform plugin (`QVulkanInstance`, dynamic `QScreen` sync, offscreen windows) and `AccessibilityBridge`, which connects the QML surfaces to a screen reader |
| `src/gpu/` | `GpuDevice` (`VkDevice` wrapped into `QRhi::Vulkan`), `DeferredDestroyQueue`, `ClientDmabufPool`, `RenderTargetPool`, `HeadlessSwapchain`, `DmabufSwapchain`, `AsyncShaderBaker`, `UserTextureCache`, `CustomShaderRenderer`, `MotionRuntime`, `AnimationPackController`, `SsdChromeCache`, `SurfaceDecorationController`, `PointerTrailController`, the `--test-mode` frame recorder `OutputRecorder`, `Renderer`, and GLSL 450 shaders (`shaders/`) |
| `src/ipc/` | IPC targets on `IpcRouter`: `accessibility`, `outputs`, `windows`, `workspaces`, `plugins`, `session` (including `session.systemBell` bell events), `config`, `binds`, `effects`, and `--test-mode` `test` (capture, dump, recording). The tables `ipctables_*.cpp` describe them for `phosphorctl help` and `docs/phosphorctl.md` |
| `src/ctl/` | `phosphorctl` command-line client built on `PhosphorIpc::PhosphorIpcCli`, with `phosphorctl.program.json`, the text of the man page and of `docs/phosphorctl.md` |
| `src/main.cpp` | CLI entry point wiring `--backend=headless|wayland|drm`, `--drm-card`, `--config`, `--session`, `--decoration-mode`, `--vulkan-validation`, focus/XKB/bind options, the frame clock, `QGuiApplication` (`phosphor` QPA), `GpuDevice`, `Renderer`, `SessionManager`, `IpcRouter`, and `wl_event_loop` |
| `data/session/` | Installed desktop session files (`phosphor.desktop`, `phosphor-session.target`, `phosphor-portals.conf`) |
| `types/` | Luau plugin type declarations (`phosphor.d.luau`) |
| `examples/` | Standalone example plugins (`plugins/window_logger.luau`) |
| `protocols/` | Bundled upstream Wayland protocol XMLs (`input-method-unstable-v2.xml`, `virtual-keyboard-unstable-v1.xml`, `wlr-virtual-pointer-unstable-v1.xml`, and `wlr-*` shell/output/data protocols) |
| `scripts/nested/` | Isolated nested/headless test harness (`run-nested.sh`, `capture.sh`, `record.sh`, `dump-windows.sh`) |
| `cmake/` | `PhosphorCompositorDependencies.cmake` pinning `phosphor-libs`, `phosphor-engine-libs`, `phosphor-mode-scrolling`, `phosphor-mode-tiling`, `phosphor-components`, `phosphor-shader-packs`, and `branding` |
| `tests/` | Core DOD tests (`test_dod_core`, `test_commit_queue`, `test_phase2_core`), protocol tests (`test_wayland_protocols`, `test_session_management`), Vulkan/QPA/IPC pixel tests (`test_phase2_gpu`), nested Wayland tests (`test_phase3_nested`, `test_phase3_dmabuf`), input tests (`test_phase4_input`), dma-buf/sync tests (`test_phase5_dmabuf_sync`), session-lock focus tests (`test_focus_while_locked`), desktop focus tests (`test_focus_desktop`), window order tests (`test_stacking`), floating placement tests (`test_floating_placement`), menu place tests (`test_popup_placement`), tests of requests while commits wait (`test_waiting_commits`), placement/shell/overlay tests (`test_phase6_placement`, `test_phase7a_shell`, `test_phase7b_shell`, `test_phase7c_overlays`, `test_phase7c_overview`), DRM/GPU recovery tests (`test_phase8_drm`, `test_phase8_gpu_recovery`), direct scanout/input device tests (`test_phase9_scanout_input`), rootless XWayland tests (`test_phase10_xwayland`), session/config/SSD tests (`test_phase11_session`), effects, custom shader, animation pack, surface decoration, pointer pack, and rule/Facet sync tests (`test_phase12_effects`, `test_phase12_custom_shaders`, `test_phase12_animation_packs`, `test_phase12_surface_decorations`, `test_phase12_pointer_packs`, `test_phase12_rules_and_facet_sync`), capture/VRR/tearing tests (`test_phase13a_capture_vrr_tearing`), HDR/color/YUV tests (`test_phase13b_hdr_color_yuv`), input-method/accessibility tests (`test_phase13c_input_method_zoom`), Luau scripting plugin tests (`test_phase13d_scripting`), and `--test-mode` switch and recording tests (`test_test_mode`) |

## Build and test

Configure, build, and run tests with the `dev` preset inside `workspace/tools/run-slot`:

```sh
../workspace/tools/run-slot cmake --workflow --preset dev
```

## Rules

- Follow `workspace#32` Section 1 data-oriented design rules.
- Use generational handles instead of raw pointers, and separate hot and cold tables.
- Use tagged `NodeKind` values, an index-array scene tree, flat draw lists, and the per-frame `FrameArena`.
- Keep `src/core/`, `src/backend/`, `src/wayland/`, and `src/xwayland/` free of Qt and `QObject` types.
- Own entities in `SlotMap` tables and system objects in `std::unique_ptr`.
