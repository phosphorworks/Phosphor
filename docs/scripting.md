<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Luau scripting plugins

This page describes Phosphor's sandboxed Luau plugin host, plugin discovery, lifecycle hooks, validated actions, configuration keys, and `plugins` IPC commands. It is for users and developers who write or manage compositor plugins.

## Plugin isolation and prelude

Phosphor runs each loaded plugin in a dedicated `PhosphorScripting::LuauEngine` virtual machine. All plugin virtual machines share one `PhosphorScripting::LuauWatchdog` thread on the `ThreadCpu` clock so CPU time enforces hook budgets.

Before Phosphor executes untrusted plugin code, the host:

1. Initializes Luau's restricted standard libraries without `io`, `os.execute`, `os.getenv`, `loadfile`, or `dofile`.
2. Loads the read-only `phosphor` helper prelude (`phosphor.apiVersion == 2`).
3. Freezes the global environment and the `phosphor` table with `LuauEngine::sandbox()`.

Plugins never receive direct compositor pointers. Each hook receives immutable snapshots and returns either `nil`, one action table, or a list of action tables. `PluginHost` validates every returned field before mutating compositor state.

## Discovery and metadata

When `plugins.enabled` is `true`, Phosphor scans these directories in order for `*.luau` files sorted by file name:

1. `$XDG_CONFIG_HOME/phosphor/plugins`
2. Each directory listed in `plugins.paths`

Duplicate canonical file paths load once. `PluginHost` rejects duplicate plugin IDs with a warning.

Each plugin chunk returns a module table with optional metadata fields:

| Field | Type | Default | Description |
| --- | --- | --- | --- |
| `id` | string | File stem | Unique identifier using ASCII letters, digits, `.`, `_`, or `-`. |
| `name` | string | `id` | Display name shown in `plugins.list`. |
| `version` | string | `"0.0.0"` | Plugin version string. |
| `description` | string | `""` | Short summary of what the plugin does. |
| `author` | string | `""` | Plugin author name. |

Type declarations for Luau editors live in [types/phosphor.d.luau](../types/phosphor.d.luau), and a sample plugin lives in [examples/plugins/window_logger.luau](../examples/plugins/window_logger.luau).

## Lifecycle hooks

A plugin defines any subset of these optional module functions:

| Hook | Arguments | When it runs |
| --- | --- | --- |
| `onLoad` | `(context)` | After the plugin loads or is enabled. |
| `onUnload` | `(context)` | Before the plugin disables, unloads, or reloads. |
| `onWindowCreated` | `(window, context)` | When a Wayland or XWayland window maps. |
| `onWindowClosed` | `(window, context)` | When a mapped window unmaps or destroys. |
| `onWindowFocused` | `(window, context)` | When keyboard focus moves to a window or clears (`window` is `{}` when focus clears). |
| `onWindowMetadataChanged` | `(window, context)` | When a window title, `appId`, `windowTag`, or `windowDescription` changes. |
| `onWindowRuleMatch` | `(window, context)` | When a managed (non-shielded) window maps or updates metadata. |
| `onWorkspaceChanged` | `(workspace, context)` | When the active workspace changes. |
| `onOutputAdded` | `(output, context)` | When an output connects. |
| `onOutputRemoved` | `(output, context)` | When an output disconnects. |
| `onOutputProfileChanged` | `(output, context)` | When an output connects, disconnects, resizes, scales, rotates, moves, toggles, or changes primary (`output` is `{}` after removal). |
| `onTagChanged` | `(info, context)` | When active tags change on an output or globally. |
| `onTabGroupChanged` | `(groups, context)` | When a window tab group changes. |
| `onScratchpadChanged` | `(info, context)` | When a scratchpad binds, unbinds, shows, or hides. |
| `onAction` | `(actionName, args, context)` | When an IPC caller runs `plugins.invoke`. |

`context.compositor` holds an immutable snapshot with `locked`, `overviewActive`, `zoomFactor`, `invertColors`, `grayscale`, `activeWorkspace`, `activeWindowId`, `workspaces`, `outputs`, `windows`, `activeTags`, `knownTags`, `tabGroups`, `portals`, `scratchpads`, and `activeProject`.

The ID of a window (for example `activeWindowId`, `windowId` or the `id` of an entry in `windows`) is valid while the window is open. Each session makes new IDs, so do not save an ID for a later session. Match the application ID or the title of the window instead.

To prevent infinite recursion, `PluginHost` suppresses re-entrant compositor hook dispatch while a hook is already executing.

## Actions

Hooks return action tables constructed through the frozen `phosphor` global table:

| Helper | Arguments | Effect |
| --- | --- | --- |
| `phosphor.focusWindow` | `(windowId)` | Focuses the live window with `stableId == windowId`. |
| `phosphor.focusDirection` | `(direction)` | Moves focus to the nearest visible window in `left`, `right`, `up`, or `down`. |
| `phosphor.closeWindow` | `(windowId)` | Requests the live window to close. |
| `phosphor.moveWindowToWorkspace` | `(windowId, workspace)` | Moves the window to a workspace number or UUID. |
| `phosphor.setWindowGeometry` | `(windowId, x, y, width, height)` | Configures window geometry with bounded integer coordinates. |
| `phosphor.setWindowFloating` | `(windowId, floating)` | Sets floating state. |
| `phosphor.setWindowMaximized` | `(windowId, maximized)` | Sets maximized state. |
| `phosphor.setWindowFullscreen` | `(windowId, fullscreen)` | Sets fullscreen state. |
| `phosphor.setWindowMinimized` | `(windowId, minimized)` | Sets minimized state. |
| `phosphor.setWindowShaded` | `(windowId, shaded)` | Sets shaded state. |
| `phosphor.switchWorkspace` | `(workspace)` | Activates a workspace by number or UUID. |
| `phosphor.setOverview` | `(active)` | Toggles workspace overview mode. |
| `phosphor.setZoom` | `(factor)` | Sets accessibility zoom factor in `[1.0, 16.0]`. |
| `phosphor.setInvertColors` | `(enabled)` | Enables or disables accessibility color inversion. |
| `phosphor.setGrayscale` | `(enabled)` | Enables or disables accessibility grayscale filtering. |
| `phosphor.addWindowTag` | `(windowId, tag)` | Adds a normalized tag to the window. |
| `phosphor.removeWindowTag` | `(windowId, tag)` | Removes a tag from the window. |
| `phosphor.toggleActiveTag` | `(tag)` | Toggles an active tag filter on the active output or globally. |
| `phosphor.groupWindows` | `(anchorWindowId, windowId)` | Groups a managed window into the anchor window's tab group. |
| `phosphor.ungroupWindow` | `(windowId)` | Removes the window from its tab group. |
| `phosphor.setWorkspaceLayoutMode` | `(workspace?, mode, scriptId?)` | Sets the layout mode for a workspace (defaults to the active workspace). The action is rejected when the placement engine cannot save the mode. The workspace then keeps its old mode. On a split output, the mode applies to all parts and turns on the parts that are off. `parts` of a workspace in `ctx.compositor.workspaces` gives the `id` and the `layoutMode` of each part. |
| `phosphor.bindScratchpad` | `(name, windowId, scope?, project?)` | Binds a managed window to a global, workspace, or project scratchpad. |
| `phosphor.toggleScratchpad` | `(name)` | Shows or hides the highest-priority scratchpad matching `name`. |
| `phosphor.showScratchpad` | `(name)` | Shows and focuses the scratchpad matching `name`. |
| `phosphor.hideScratchpad` | `(name)` | Minimizes and stores geometry for the scratchpad matching `name`. |
| `phosphor.togglePortal` | `(windowId)` | Toggles a live picture-in-picture portal mirror for the window. |
| `phosphor.setWindowPrivate` | `(windowId, isPrivate)` | Marks or unmarks the window as private during screen capture. |
| `phosphor.log` | `(message)` | Writes a sanitized info message under `phosphor.scripting`. |

While the session is locked, `PluginHost` rejects every mutating action and allows only `phosphor.log`.

## Configuration

Add a `"plugins"` object to `$XDG_CONFIG_HOME/phosphor/config.json`:

```json
{
  "plugins": {
    "enabled": true,
    "paths": [],
    "disabled": [],
    "timeoutMs": 100,
    "memoryCapMiB": 16
  }
}
```

| Key | Type | Default | Description |
| --- | --- | --- | --- |
| `enabled` | boolean | `true` | Enables or disables plugin discovery and hook execution. |
| `paths` | string array | `[]` | Extra plugin directories scanned after `$XDG_CONFIG_HOME/phosphor/plugins`. Empty means only the default directory. |
| `disabled` | string array | `[]` | Plugin IDs (not file paths) that load in a disabled state until enabled with `plugins.enable`. Empty disables none. |
| `timeoutMs` | integer (ms) | `100` | Per-hook CPU time limit in milliseconds, clamped to `10` to `5000` ms. |
| `memoryCapMiB` | integer (MiB) | `16` | Per-plugin VM heap limit in MiB, clamped to `1` to `256` MiB. |

Wrong-type values log a warning and keep defaults. Out-of-range numeric values clamp to the limits below. Running `config.reload` or `binds.reload` reapplies the `"plugins"` section when the configuration parses cleanly and leaves running plugins untouched if parsing fails.

## IPC commands

Use `phosphorctl` with the `plugins` target to inspect, reload, toggle, or invoke plugins:

```sh
phosphorctl call plugins.status
phosphorctl call plugins.list
phosphorctl call plugins.reload
phosphorctl call plugins.enable --arg pluginId=example.window-logger
phosphorctl call plugins.disable --arg pluginId=example.window-logger
phosphorctl call plugins.invoke --arg pluginId=example.window-logger --arg actionName=toggle-zoom
```

Phosphor broadcasts a `plugins.changed` IPC event when plugins load, unload, reload, toggle, or auto-disable.

## Limits

| Item | Limit | Behavior at limit |
| --- | --- | --- |
| Script file size | 512 KiB | `PluginHost` refuses to load the file and logs a warning. |
| Plugin ID length | 64 characters | `PluginHost` rejects empty IDs, IDs longer than 64 characters, or IDs with disallowed characters. |
| Metadata string length | 256 characters | `PluginHost` truncates longer metadata strings to 256 characters. |
| Log message length | 512 characters (2048 characters input max) | `PluginHost` truncates messages of 513 to 2048 characters to 512 characters, replaces control characters with spaces, and rejects empty messages or messages longer than 2048 characters. |
| Hook CPU timeout (`timeoutMs`) | 10 ms to 5000 ms (default 100 ms) | The watchdog aborts the call. Three consecutive timeouts auto-disable the plugin. |
| VM memory cap (`memoryCapMiB`) | 1 MiB to 256 MiB (default 16 MiB) | Allocation fails inside pcall and auto-disables the plugin. |
| Actions per hook call | 64 actions | `PluginHost` rejects excess actions and counts them in `rejectedActionCount`. |
| Window coordinates (`x`, `y`) | `-32768` px to `32768` px | `PluginHost` rejects the action without modifying window geometry. |
| Window dimensions (`width`, `height`) | `1` px to `16384` px | `PluginHost` rejects the action without modifying window geometry. |

## See also

- [session.md](session.md)
- [input-methods-and-accessibility.md](input-methods-and-accessibility.md)
