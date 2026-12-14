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
| `src/core/` | Data-oriented core: `Handle`, `SlotMap`, `RectRegion`, `FrameArena`, index-array `Scene`, `CommitQueueManager`, and `Compositor` |
| `src/backend/` | `IBackend`, `--output` spec parser, and `HeadlessBackend` |
| `src/wayland/` | `Display`, `wl_compositor` v6, `wl_subcompositor` v1, `wl_shm` v2, `wl_output` v4, `zxdg_output_manager_v1` v3, and `xdg_wm_base` v6 |
| `src/main.cpp` | CLI entry point integrating `wl_event_loop` with `QSocketNotifier` |
| `tests/` | Unit tests (`test_dod_core`, `test_commit_queue`) and live protocol + `wayland-info` tests (`test_wayland_protocols`) |

## Build and test

Configure, build, and run tests with the `dev` preset inside `workspace/tools/run-slot`:

```sh
../workspace/tools/run-slot cmake --workflow --preset dev
```

## Rules

- Follow `workspace#32` Section 1 data-oriented design rules.
- Use generational handles instead of raw pointers, and separate hot and cold tables.
- Use tagged `NodeKind` values, an index-array scene tree, flat draw lists, and the per-frame `FrameArena`.
- Keep `src/core/`, `src/backend/`, and `src/wayland/` free of Qt and `QObject` types.
- Own entities in `SlotMap` tables and system objects in `std::unique_ptr`.
