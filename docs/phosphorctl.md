<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# phosphorctl reference

This page lists the commands of `phosphorctl` and each function and event of the compositor. It is for the writers of scripts and of key binds.

<!-- phosphor-ipc-reference makes this page. Do not edit it. -->

## Synopsis

```text
phosphorctl [--socket PATH] TARGET FUNCTION [VALUE...] [options]
phosphorctl [--socket PATH] COMMAND [args]
```

## Description

`phosphorctl` controls a running Phosphor compositor through its IPC socket. A key bind can run it, and so can a script.

Phosphor has the functions in groups, which are the targets. `phosphorctl list` prints them, and `phosphorctl help TARGET` describes one.

Most functions fail with `SESSION_LOCKED` while the session is locked. The text of a function tells when it still works. No function unlocks the session.

Most changes last until Phosphor ends. The configuration file has the values for each start.

TARGET FUNCTION invokes a function on a target and prints its return value. Events the target sends to the call go to stderr.

## Commands

| Command | Meaning |
| --- | --- |
| `call <target>.<fn> [VALUE...] [options]` | The same as TARGET FUNCTION. |
| `list [--all]` | Print every registered target id, one per line. With --all, print each function with its arguments. |
| `schema <target>` | Pretty-print the target's JSON Schema. |
| `subscribe <target>.<event>... [options]` | Print each event as one line of JSON until Ctrl+C. '\<target\>.\*' is each event of the target. |
| `batch [--keep-going]` | Read one call from each line of stdin, as TARGET FUNCTION \[VALUE...\]. Stop at the first error, or go on with --keep-going. |
| `help [<target>[.<name>]]` | Describe a target, a function or an event. Without one, print the usage text. |
| `completion bash\|zsh\|fish` | Print the script that completes this program in the shell. |

## Options

### Options of a call

| Option | Meaning |
| --- | --- |
| `--arg NAME=VALUE, -a NAME=VALUE` | Give an argument by its name. |
| `--string NAME=VALUE` | The same, and VALUE is text. |
| `--timeout SECONDS` | Wait that long, 0 without a limit. The default is the time of the function, else 2 seconds. |
| `--` | The words after it are values. |
| `--help, -h` | Describe the function. It does not run. |

### Options of subscribe

| Option | Meaning |
| --- | --- |
| `--count N` | End after N events. |
| `--timeout SECONDS` | End after that time. It is an error when the N events did not come. |
| `--initial` | Print the state first, for events whose schema has a query. |
| `--reconnect` | Wait for the server, and subscribe again after an end. |

### Options of the output

| Option | Meaning |
| --- | --- |
| `--compact` | Print JSON on one line. |
| `--field PATH` | Print a part of the result, such as items.0.name. |
| `--quiet` | Print only errors. |

### Other options

| Option | Meaning |
| --- | --- |
| `--socket PATH, -s PATH` | Talk to the socket at PATH. |

## Functions and events

### accessibility

#### accessibility.status

```text
phosphorctl accessibility status
```

Gives the magnifier, the color filters and the input method.

Result: object. The state.

| Field | Value | Description |
| --- | --- | --- |
| `zoom` | number | The factor of the magnifier. 1: it is off. |
| `zoomStep` | number | The change of the factor for one step. |
| `zoomTracking` | string | centered, proportional or push. |
| `followPointer` | boolean | The magnifier follows the pointer. |
| `centerX` | number | The center of the magnifier, from 0 (left) to 1 (right). |
| `centerY` | number | The center of the magnifier, from 0 (top) to 1 (bottom). |
| `invertColors` | boolean |  |
| `grayscale` | boolean |  |
| `reducedMotion` | boolean |  |
| `activePostPass` | boolean | The magnifier or a color filter changes the picture. |
| `inputMethodBound` | boolean | An input method runs. |
| `inputMethodActive` | boolean | The input method has a text field. |
| `inputPopupCount` | integer | The number of windows of the input method. |

The function also works while the session is locked.

#### accessibility.setZoom

```text
phosphorctl accessibility setZoom <factor>
```

Sets the factor of the magnifier.

| Argument | Value | Description |
| --- | --- | --- |
| `factor` | number; from 1 to 16 | The factor. 1 turns the magnifier off. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | A value is not possible. |

The value is temporary. The function also works while the session is locked.

#### accessibility.zoomIn

```text
phosphorctl accessibility zoomIn
```

Makes the picture larger by one step.

Result: boolean. True.

The value is temporary. The function also works while the session is locked.

#### accessibility.zoomOut

```text
phosphorctl accessibility zoomOut
```

Makes the picture smaller by one step.

Result: boolean. True.

The value is temporary. The function also works while the session is locked.

#### accessibility.resetZoom

```text
phosphorctl accessibility resetZoom
```

Turns the magnifier off.

Result: boolean. True.

The value is temporary. The function also works while the session is locked.

#### accessibility.setZoomStep

```text
phosphorctl accessibility setZoomStep <step>
```

Sets the change of the factor for one step.

| Argument | Value | Description |
| --- | --- | --- |
| `step` | number; from 0.05 to 4 | The change. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | A value is not possible. |

The value is temporary. The function also works while the session is locked.

#### accessibility.setZoomTracking

```text
phosphorctl accessibility setZoomTracking <mode>
```

Sets how the magnifier follows the pointer.

| Argument | Value | Description |
| --- | --- | --- |
| `mode` | string; one of: centered, proportional, push | centered keeps the pointer in the center. proportional moves with the place of the pointer on the output. push moves when the pointer reaches the edge. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | A value is not possible. |

The value is temporary. The function also works while the session is locked.

#### accessibility.setZoomCenter

```text
phosphorctl accessibility setZoomCenter <centerX> <centerY>
```

Sets the center of the magnifier.

| Argument | Value | Description |
| --- | --- | --- |
| `centerX` | number; from 0 to 1 | From left to right. |
| `centerY` | number; from 0 to 1 | From top to bottom. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | A value is not possible. |

The value is temporary. The function also works while the session is locked.

#### accessibility.setFollowPointer

```text
phosphorctl accessibility setFollowPointer <follow>
```

Sets if the magnifier follows the pointer.

| Argument | Value | Description |
| --- | --- | --- |
| `follow` | boolean | True: it follows the pointer. |

Result: boolean. True.

The value is temporary. The function also works while the session is locked.

#### accessibility.setInvertColors

```text
phosphorctl accessibility setInvertColors <enabled>
```

Turns the inverted colors on or off.

| Argument | Value | Description |
| --- | --- | --- |
| `enabled` | boolean | True turns them on. |

Result: boolean. True.

The value is temporary. The function also works while the session is locked.

#### accessibility.setGrayscale

```text
phosphorctl accessibility setGrayscale <enabled>
```

Turns the picture with no colors on or off.

| Argument | Value | Description |
| --- | --- | --- |
| `enabled` | boolean | True turns it on. |

Result: boolean. True.

The value is temporary. The function also works while the session is locked.

#### accessibility.setReducedMotion

```text
phosphorctl accessibility setReducedMotion <enabled>
```

Sets if the animations are short or absent.

| Argument | Value | Description |
| --- | --- | --- |
| `enabled` | boolean | True: Phosphor shows less motion. |

Result: boolean. True.

The value is temporary. The function also works while the session is locked.

#### accessibility.changed

```text
phosphorctl subscribe accessibility.changed
```

The magnifier, a color filter or the reduced motion changed.

This is an event. With `--initial`, the state comes from `accessibility.status`.

### binds

#### binds.list

```text
phosphorctl binds list
```

Gives each bind.

Result: array. The binds.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The name of the bind in the configuration. |
| `kind` | string | action, command, or shortcut for one of an app. |
| `trigger` | string | key, mouse, wheel, switch or modifier-tap. |
| `mods` | array | The modifiers: Super, Ctrl, Alt and Shift. |
| `modsMask` | integer | The modifiers as bits. |
| `keysym` | integer | The number of the key symbol. |
| `key` | string | The key, button, wheel direction or switch. |
| `combo` | string | The modifiers and the key, such as Super+Q. |
| `action` | string | The action of Phosphor. |
| `command` | array | The program and its arguments. |
| `submap` | string | The submap that the bind needs. Empty: the bind works without a submap. |
| `allowWhenLocked` | boolean | The bind also works while the session is locked. |
| `repeat` | boolean | The bind repeats while the key is down. |
| `onRelease` | boolean | The bind runs when the key goes up. |
| `inhibitBypass` | boolean | The bind works when an app takes all shortcuts. |

While the session is locked, the call fails.

#### binds.reload

```text
phosphorctl binds reload
```

Reads the configuration file again and gives the binds. config.reload also runs the reload commands and reads the files of the placement engine.

Result: object. The state after the change.

| Field | Value | Description |
| --- | --- | --- |
| `ok` | boolean | The file has no error. |
| `usingDefaults` | boolean | The default values apply. |
| `lastError` | string | The error of the file. |
| `count` | integer | The number of binds. |
| `binds` | array | The binds, as binds.list gives them. |

| Error | Meaning |
| --- | --- |
| `INVALID_CONFIG` | The file has an error. The detail has the diagnostics. |

While the session is locked, the call fails.

#### binds.submap

```text
phosphorctl binds submap
```

Gives the active submap.

Result: string. The name of the submap. Empty: no submap is active.

The function also works while the session is locked.

#### binds.setSubmap

```text
phosphorctl binds setSubmap <name>
```

Changes to a submap of the binds. While the session is locked, only the empty name works.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The submap. An empty name, reset and default go back to no submap. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_SUBMAP` | No bind has this submap. |
| `INVALID_ARG` | The name is not 1 to 64 printable ASCII characters without a space. |

The value is temporary. While the session is locked, the function does less.

#### binds.reloaded

```text
phosphorctl subscribe binds.reloaded
```

The binds changed with the configuration.

| Argument | Value | Description |
| --- | --- | --- |
| `binds` | array | The binds, as binds.list gives them. |

This is an event. With `--initial`, the state comes from `binds.list`.

#### binds.submapChanged

```text
phosphorctl subscribe binds.submapChanged
```

Another submap is active, or none.

| Argument | Value | Description |
| --- | --- | --- |
| `submap` | string | The name of the submap. Empty: no submap is active. |

This is an event. With `--initial`, the state comes from `binds.submap`.

### config

#### config.list

```text
phosphorctl config list
```

Gives the configuration that applies now.

Result: object. Each section of the configuration, and these fields.

| Field | Value | Description |
| --- | --- | --- |
| `configPath` | string | The configuration file. |
| `engineConfigPath` | string | The settings file of the placement engine. The field is absent when no engine runs. |
| `usingDefaults` | boolean | The default values apply. |
| `lastError` | string | The error of the file. Empty: the file has no error. |

While the session is locked, the call fails.

#### config.reload

```text
phosphorctl config reload
```

Reads the configuration file and the changed files of the placement engine again, and runs the reload commands.

Result: object. The configuration, as config.list gives it, and ok.

| Field | Value | Description |
| --- | --- | --- |
| `configPath` | string | The configuration file. |
| `engineConfigPath` | string | The settings file of the placement engine. The field is absent when no engine runs. |
| `usingDefaults` | boolean | The default values apply. |
| `lastError` | string | The error of the file. Empty: the file has no error. |
| `ok` | boolean | The file has no error. |

| Error | Meaning |
| --- | --- |
| `INVALID_CONFIG` | The file has an error. The detail has the diagnostics. |

While the session is locked, the call fails.

#### config.reloadEngine

```text
phosphorctl config reloadEngine
```

Reads only the changed files of the placement engine: settings, rules, layouts and scripts.

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `UNAVAILABLE` | The placement engine does not run. |

While the session is locked, the call fails.

#### config.validate

```text
phosphorctl config validate [path]
```

Examines a configuration file. Nothing changes.

| Argument | Value | Description |
| --- | --- | --- |
| `path` | string; default "" | The file. An empty path is the file of the session. |

Result: object. The findings.

| Field | Value | Description |
| --- | --- | --- |
| `valid` | boolean | The file has no error. |
| `path` | string | The file that Phosphor examined. |
| `errors` | array | The errors, each with path, severity and message. |
| `warnings` | array | The warnings, in the same form. |

While the session is locked, the call fails.

#### config.schema

```text
phosphorctl config schema
```

Gives the JSON Schema of the configuration file.

Result: object. The JSON Schema.

While the session is locked, the call fails.

#### config.diagnostics

```text
phosphorctl config diagnostics
```

Gives the state of the configuration file and of the renderer.

Result: object. The state.

| Field | Value | Description |
| --- | --- | --- |
| `configPath` | string | The configuration file. |
| `engineConfigPath` | string | The settings file of the placement engine. The field is absent when no engine runs. |
| `usingDefaults` | boolean | The default values apply. |
| `lastError` | string | The error of the file. Empty: the file has no error. |
| `configWatchReload` | boolean | A change of the file applies at once. |
| `primaryGpu` | string | The GPU of the configuration. Empty: Phosphor chooses. |
| `directScanout` | boolean | A fullscreen window can go to the output directly. |
| `explicitSync` | boolean | Phosphor offers explicit synchronization to apps. |
| `vfrIdle` | boolean | An output with no change gets no new frame. |

While the session is locked, the call fails.

#### config.reloaded

```text
phosphorctl subscribe config.reloaded
```

Phosphor read the configuration file again.

| Argument | Value | Description |
| --- | --- | --- |
| `state` | object | The configuration, as config.list gives it, and ok. |

This is an event. With `--initial`, the state comes from `config.list`.

### effects

#### effects.status

```text
phosphorctl effects status
```

Gives the settings and the state of the effects.

Result: object. The state. The fields with a number of packs, curves or rules need the placement engine.

| Field | Value | Description |
| --- | --- | --- |
| `animationsEnabled` | boolean |  |
| `reducedMotion` | boolean | Phosphor shows less motion. |
| `blurEnabled` | boolean | The background of a transparent window is blurred. |
| `blurRadiusPx` | integer in px |  |
| `blurStrength` | number | From 0 to 1. |
| `blurNoise` | number |  |
| `blurBrightness` | number |  |
| `blurContrast` | number |  |
| `blurSaturation` | number |  |
| `analyticShadows` | boolean | Phosphor draws the shadows of the windows. |
| `wobblyEnabled` | boolean | A window wobbles when it moves. |
| `wobblyStiffness` | number |  |
| `wobblyDrag` | number |  |
| `layoutTransitionMs` | integer in ms | The time of a change of the layout. |
| `workspaceSwitchMs` | integer in ms | The time of a change of the workspace. |
| `windowAnimMs` | integer in ms | The time in which a window opens or closes. |
| `overviewActive` | boolean | The overview is open. |
| `overviewProgress` | number | From 0 (closed) to 1 (open). |
| `overviewAnimating` | boolean | The overview opens or closes now. |
| `selectedWorkspace` | string | The UUID of the workspace that is selected or active. |
| `selectedWorkspaceNumber` | integer | The number of this workspace. |
| `activeEffects` | boolean | An effect draws now. |
| `tabGroupCount` | integer | The number of tab groups. |
| `activePointerTrail` | boolean | A trail of the pointer shows now. |
| `ruleCount` | integer | The number of window rules. |
| `curveCount` | integer | The number of motion curves. |
| `animationPackCount` | integer | The number of packs for animations. |
| `surfacePackCount` | integer | The number of packs for windows. |
| `pausedSurfaceViews` | integer | The number of windows whose pack does not move now. |
| `pointerPackCount` | integer | The number of packs for the pointer. |

The function also works while the session is locked.

#### effects.packs

```text
phosphorctl effects packs
```

Gives the IDs of the shader packs and the motion curves.

Result: object. The IDs.

| Field | Value | Description |
| --- | --- | --- |
| `animation` | array | The packs for animations. |
| `surface` | array | The packs for windows. |
| `pointer` | array | The packs for the pointer. |
| `curves` | array | The motion curves. |

The function also works while the session is locked.

#### effects.windowEffects

```text
phosphorctl effects windowEffects <windowId>
```

Gives what the rules and effects do with a window.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |

Result: object. The state of the window. surfacePath and viewTimePaused need the placement engine.

| Field | Value | Description |
| --- | --- | --- |
| `opacity` | number | From 0 to 1. |
| `scrollFactor` | number | The factor of the scroll speed. |
| `keepPlacement` | boolean | The placement engine leaves the window alone. |
| `animationsExcluded` | boolean | The window has no animations. |
| `decorationsExcluded` | boolean | The window has no decorations. |
| `keepAbove` | boolean |  |
| `keepBelow` | boolean |  |
| `noBorder` | boolean |  |
| `ruleShielded` | boolean | No rule can change the window, as for the lock screen. |
| `surfacePath` | string | The place of the window in the tree of the packs. |
| `viewTimePaused` | boolean | The pack of the window does not move now. |

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |

While the session is locked, the call fails.

#### effects.reloadRules

```text
phosphorctl effects reloadRules
```

Applies the window rules and the effect settings of the placement engine again. It reads no file: config.reloadEngine does.

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `UNAVAILABLE` | The placement engine is not available. |

While the session is locked, the call fails.

#### effects.setOverview

```text
phosphorctl effects setOverview <active>
```

Opens or closes the overview. While the session is locked, it can only close.

| Argument | Value | Description |
| --- | --- | --- |
| `active` | boolean | True opens it. |

Result: boolean. True.

While the session is locked, the function does less.

#### effects.toggleOverview

```text
phosphorctl effects toggleOverview
```

Opens the overview, or closes it.

Result: boolean. True: the overview is open now.

While the session is locked, the call fails.

#### effects.overviewState

```text
phosphorctl effects overviewState
```

Gives the state of the overview.

Result: object. The state.

| Field | Value | Description |
| --- | --- | --- |
| `active` | boolean | The overview is open. |
| `overviewActive` | boolean | The same as active. |
| `progress` | number | From 0 (closed) to 1 (open). |
| `overviewProgress` | number | The same as progress. |
| `animating` | boolean | The overview opens or closes now. |
| `selectedWorkspace` | string | The UUID of the workspace that is selected or active. |
| `selectedWorkspaceName` | string | The name of this workspace. |
| `selectedWorkspaceNumber` | integer | The number of this workspace. |
| `hoveredWorkspace` | string | The UUID of the workspace below the pointer, or empty. |
| `hoveredWindowId` | string | The stableId of the window below the pointer, or empty. |

The function also works while the session is locked.

#### effects.setWobbly

```text
phosphorctl effects setWobbly <enabled>
```

Sets if a window wobbles when it moves.

| Argument | Value | Description |
| --- | --- | --- |
| `enabled` | boolean | True: it wobbles. |

Result: boolean. True.

The value is temporary. While the session is locked, the call fails.

#### effects.setAnimations

```text
phosphorctl effects setAnimations <enabled>
```

Turns the animations on or off.

| Argument | Value | Description |
| --- | --- | --- |
| `enabled` | boolean | True turns them on. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NOT_SUPPORTED` | The test mode keeps the animations off. |

The value is saved. While the session is locked, the call fails.

#### effects.setBlur

```text
phosphorctl effects setBlur <enabled> [radiusPx] [strength]
```

Sets the blur behind transparent windows.

| Argument | Value | Description |
| --- | --- | --- |
| `enabled` | boolean | True turns it on. |
| `radiusPx` | integer in px; from -1 to 64; default -1 | The radius from 0 to 64. -1 keeps the present one. |
| `strength` | number; from -1 to 1; default -1 | The strength from 0 to 1. -1 keeps the present one. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | A value is not possible. |

The value is temporary. While the session is locked, the call fails.

#### effects.shadeWindow

```text
phosphorctl effects shadeWindow <windowId> <shaded>
```

Rolls a window up to its title bar, or down again.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |
| `shaded` | boolean | True rolls it up. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NOT_SUPPORTED` | The window cannot roll up now. |

While the session is locked, the call fails.

#### effects.groupWindows

```text
phosphorctl effects groupWindows <firstWindowId> <secondWindowId>
```

Puts two windows into one tab group.

| Argument | Value | Description |
| --- | --- | --- |
| `firstWindowId` | string | The ID of the window whose group takes the other one, or active. |
| `secondWindowId` | string | The ID of the other window, or active. |

Result: string. The ID of the group, as effects.listTabGroups gives it.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NOT_SUPPORTED` | The two IDs are one window, or a window cannot be in a group. |

While the session is locked, the call fails.

#### effects.ungroupWindow

```text
phosphorctl effects ungroupWindow <windowId>
```

Takes a window out of its tab group.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NO_TAB_GROUP` | The window is not in a tab group. |

While the session is locked, the call fails.

#### effects.activateTab

```text
phosphorctl effects activateTab <windowId>
```

Shows the tab of a window.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NO_TAB_GROUP` | The window is not in a tab group. |

While the session is locked, the call fails.

#### effects.listTabGroups

```text
phosphorctl effects listTabGroups
```

Gives each tab group. windows.listGroups gives more.

Result: array. The groups.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string |  |
| `activeWindowId` | string | The stableId of the window that shows. |
| `windows` | array | The stableId of each window. |

While the session is locked, the call fails.

#### effects.overviewChanged

```text
phosphorctl subscribe effects.overviewChanged
```

The overview opened or closed.

| Argument | Value | Description |
| --- | --- | --- |
| `active` | boolean | True: the overview is open. |

This is an event. With `--initial`, the state comes from `effects.overviewState`.

#### effects.tabGroupsChanged

```text
phosphorctl subscribe effects.tabGroupsChanged
```

A tab group changed.

This is an event. With `--initial`, the state comes from `effects.listTabGroups`.

### input

#### input.devices

```text
phosphorctl input devices
```

Gives each input device.

Result: array. The devices.

| Field | Value | Description |
| --- | --- | --- |
| `sysname` | string | The name of the device in the kernel, such as event3. |
| `name` | string |  |
| `type` | string |  |
| `vendorId` | integer |  |
| `productId` | integer |  |
| `hasPointer` | boolean |  |
| `hasKeyboard` | boolean |  |
| `hasTouch` | boolean |  |
| `hasTablet` | boolean |  |
| `hasGesture` | boolean |  |

The function also works while the session is locked.

#### input.cursorThemes

```text
phosphorctl input cursorThemes
```

Gives the names of the installed cursor themes.

Result: array of string. The names.

The function also works while the session is locked.

#### input.status

```text
phosphorctl input status
```

Gives the state of the keyboard, the pointer and the cursor.

Result: object. The state.

| Field | Value | Description |
| --- | --- | --- |
| `layoutIndex` | integer | The active keyboard layout, from 0. |
| `layoutCount` | integer | The number of keyboard layouts. |
| `layoutName` | string | The name of the active keyboard layout. |
| `pointerX` | number in px | The place of the pointer. |
| `pointerY` | number in px | The place of the pointer. |
| `cursorTheme` | string |  |
| `cursorSize` | integer in px |  |
| `cursorHiddenByTyping` | boolean |  |
| `cursorHiddenByInactivity` | boolean |  |
| `cursorHardwarePolicy` | string | auto or software. |
| `middleClickPaste` | boolean | The middle button pastes the selection. |
| `focusStealingPrevention` | string | none, low, medium, high or extreme. |

The function also works while the session is locked.

#### input.setLayoutGroup

```text
phosphorctl input setLayoutGroup <group>
```

Changes to a keyboard layout.

| Argument | Value | Description |
| --- | --- | --- |
| `group` | integer; at least 0 | The layout, from 0 to layoutCount - 1 of input.status. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | There is no such layout. |

The value is temporary. The function also works while the session is locked.

#### input.layoutChanged

```text
phosphorctl subscribe input.layoutChanged
```

input.setLayoutGroup changed the keyboard layout.

| Argument | Value | Description |
| --- | --- | --- |
| `layout` | object | index and name of the layout. |

This is an event. With `--initial`, the state comes from `input.status`.

### outputs

#### outputs.list

```text
phosphorctl outputs list
```

Gives each output.

Result: array. The outputs.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID of the output until it goes away. |
| `name` | string | The connector, such as DP-1. |
| `description` | string |  |
| `make` | string |  |
| `model` | string |  |
| `serial` | string |  |
| `x` | integer in px | The place in the layout of all outputs. |
| `y` | integer in px | The place in the layout of all outputs. |
| `width` | integer in px | The size after the scale. |
| `height` | integer in px | The size after the scale. |
| `pixelWidth` | integer in px | The size of the mode. |
| `pixelHeight` | integer in px | The size of the mode. |
| `refreshMilliHz` | integer in mHz | The refresh rate. |
| `modes` | array | Each mode with width, height, refreshMilliHz and preferred. |
| `scale` | number |  |
| `wlScale` | integer | The scale for apps that take only whole numbers. |
| `transform` | string | The rotation, as outputs.setTransform takes it. |
| `enabled` | boolean | The output is on. |
| `primary` | boolean |  |
| `mirrorOf` | string | The name of the output that this one shows. Empty: it is no mirror. |
| `vrrCapable` | boolean | The output can change its refresh rate (VRR). |
| `adaptiveSync` | boolean | The output changes its refresh rate now. |
| `vrrMode` | string | The VRR mode of all outputs. |
| `vrrOverride` | string | The VRR mode of this output, or inherit. |
| `directScanoutOverride` | string | on, off or inherit. |
| `vfrOverride` | string | on, off or inherit. |
| `allowTearing` | boolean | A fullscreen app can show a frame before the output is ready. |
| `asyncPageFlip` | boolean | The hardware can show such a frame. |
| `hdrCapable` | boolean |  |
| `hdrEnabled` | boolean |  |
| `hdrMinLuminanceNits` | number in nits | The darkest value. |
| `hdrMaxLuminanceNits` | number in nits | The brightest value. |
| `sdrBrightnessNits` | number in nits | The brightness of normal content in HDR. |
| `nightLight` | boolean | The night light can change the colors of this output. |
| `usableArea` | object | x, y, width and height of the area without panels, relative to the output. |
| `exclusiveInsets` | object | top, bottom, left and right: the space of the panels. |

The function also works while the session is locked.

#### outputs.setMode

```text
phosphorctl outputs setMode <name> <width> <height> [refreshMilliHz]
```

Sets the size and the refresh rate of an output.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of an output, such as DP-1, or its ID. |
| `width` | integer in px; from 1 to 16384 | The width. |
| `height` | integer in px; from 1 to 16384 | The height. |
| `refreshMilliHz` | integer in mHz; at least 1; default 60000 | The refresh rate. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `INVALID_ARG` | A value is not possible. |
| `NOT_SUPPORTED` | The output is off, or cannot use this mode. |
| `UNAVAILABLE` | Another virtual terminal is active, so the outputs cannot change. |

The value is temporary. While the session is locked, the call fails.

#### outputs.setScale

```text
phosphorctl outputs setScale <name> <scale>
```

Sets the scale of an output.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of an output, such as DP-1, or its ID. |
| `scale` | number; from 0.1 to 16 | The scale. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `INVALID_ARG` | A value is not possible. |
| `NOT_SUPPORTED` | The scale cannot change. |

The value is temporary. While the session is locked, the call fails.

#### outputs.setTransform

```text
phosphorctl outputs setTransform <name> <transform>
```

Turns or mirrors the picture of an output.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of an output, such as DP-1, or its ID. |
| `transform` | string; one of: normal, 90, 180, 270, flipped, flipped-90, flipped-180, flipped-270 | The rotation in degrees. flipped also mirrors the picture. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `INVALID_ARG` | A value is not possible. |
| `NOT_SUPPORTED` | The rotation cannot change. |

The value is temporary. While the session is locked, the call fails.

#### outputs.setPosition

```text
phosphorctl outputs setPosition <name> <x> <y>
```

Moves an output in the layout of all outputs.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of an output, such as DP-1, or its ID. |
| `x` | integer in px | The left edge. |
| `y` | integer in px | The top edge. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `NOT_SUPPORTED` | The position cannot change. |

The value is temporary. While the session is locked, the call fails.

#### outputs.setEnabled

```text
phosphorctl outputs setEnabled <name> <enabled>
```

Turns an output on or off.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of an output, such as DP-1, or its ID. |
| `enabled` | boolean | True turns it on. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `NOT_SUPPORTED` | The hardware refused the change. |
| `UNAVAILABLE` | Another virtual terminal is active, so the outputs cannot change. |

The value is temporary. While the session is locked, the call fails.

#### outputs.setVrrMode

```text
phosphorctl outputs setVrrMode <mode>
```

Sets when the outputs change their refresh rate (VRR). An output with a mode of its own keeps it. When a display tool turns adaptive sync on for an output, it stays on in each mode.

| Argument | Value | Description |
| --- | --- | --- |
| `mode` | string; one of: off, fullscreen, on, on-demand | off is never, on is always, fullscreen and on-demand only while a fullscreen window shows. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | A value is not possible. |

The value is temporary. While the session is locked, the call fails.

#### outputs.setAllowTearing

```text
phosphorctl outputs setAllowTearing <allow>
```

Sets if a fullscreen app can show a frame before the output is ready.

| Argument | Value | Description |
| --- | --- | --- |
| `allow` | boolean | True: it can. |

Result: boolean. True.

The value is temporary. While the session is locked, the call fails.

#### outputs.setHdr

```text
phosphorctl outputs setHdr <name> <enabled>
```

Turns HDR on or off.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of an output, such as DP-1, or its ID. |
| `enabled` | boolean | True turns it on. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `NOT_SUPPORTED` | The output has no HDR, or the change failed. |

The value is temporary. While the session is locked, the call fails.

#### outputs.setSdrBrightness

```text
phosphorctl outputs setSdrBrightness <name> <nits>
```

Sets the brightness of normal content in HDR.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of an output, such as DP-1, or its ID. |
| `nits` | number in nits; from 80 to 600 | The brightness. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `INVALID_ARG` | A value is not possible. |
| `NOT_SUPPORTED` | The change failed. |

The value is temporary. While the session is locked, the call fails.

#### outputs.setPrimary

```text
phosphorctl outputs setPrimary <name>
```

Makes an output the primary one.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of an output, such as DP-1, or its ID. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `NOT_SUPPORTED` | The output cannot be the primary one. |

The value is temporary. While the session is locked, the call fails.

#### outputs.setMirror

```text
phosphorctl outputs setMirror <name> <sourceName>
```

Shows the picture of another output on an output.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of an output, such as DP-1, or its ID. |
| `sourceName` | string | The name of the other output. An empty name ends the mirror. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `NOT_SUPPORTED` | The other output cannot be the source. |

The value is temporary. While the session is locked, the call fails.

#### outputs.setOutputVrr

```text
phosphorctl outputs setOutputVrr <name> <mode>
```

Sets when one output changes its refresh rate (VRR).

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of an output, such as DP-1, or its ID. |
| `mode` | string; one of: inherit, off, fullscreen, on, on-demand | As outputs.setVrrMode. inherit takes the mode of all outputs. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `INVALID_ARG` | A value is not possible. |
| `NOT_SUPPORTED` | The change failed. |

The value is temporary. While the session is locked, the call fails.

#### outputs.setOutputDirectScanout

```text
phosphorctl outputs setOutputDirectScanout <name> <mode>
```

Sets if a fullscreen window can go to one output directly.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of an output, such as DP-1, or its ID. |
| `mode` | string; one of: inherit, on, off | inherit takes the value of the configuration. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `INVALID_ARG` | A value is not possible. |
| `NOT_SUPPORTED` | The change failed. |

The value is temporary. While the session is locked, the call fails.

#### outputs.setOutputVfr

```text
phosphorctl outputs setOutputVfr <name> <mode>
```

Sets if one output lets Phosphor draw nothing while nothing changes. Phosphor stops only when each output lets it.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of an output, such as DP-1, or its ID. |
| `mode` | string; one of: inherit, on, off | inherit takes the value of the configuration. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `INVALID_ARG` | A value is not possible. |
| `NOT_SUPPORTED` | The change failed. |

The value is temporary. While the session is locked, the call fails.

#### outputs.setColorManagement

```text
phosphorctl outputs setColorManagement <name> <hdrMinLuminance> <hdrMaxLuminance> <nightLight>
```

Sets the HDR range and the night light of an output.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of an output, such as DP-1, or its ID. |
| `hdrMinLuminance` | number in nits; from 0 to 100 | The darkest value. |
| `hdrMaxLuminance` | number in nits; from 0 to 10000 | The brightest value, not below the darkest one. 0: no value. |
| `nightLight` | boolean | True: the night light can change the colors. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `INVALID_ARG` | A value is not possible. |
| `NOT_SUPPORTED` | The change failed. |

The value is temporary. While the session is locked, the call fails.

#### outputs.addCustomMode

```text
phosphorctl outputs addCustomMode <name> <width> <height> <refreshMilliHz>
```

Adds a mode to an output. outputs.setMode can then use it.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of an output, such as DP-1, or its ID. |
| `width` | integer in px; from 320 to 16384 | The width. |
| `height` | integer in px; from 200 to 16384 | The height. |
| `refreshMilliHz` | integer in mHz; from 1000 to 1000000 | The refresh rate. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `INVALID_ARG` | A value is not possible. |
| `NOT_SUPPORTED` | The output cannot use this mode. |

The value is temporary. While the session is locked, the call fails.

#### outputs.outputAdded

```text
phosphorctl subscribe outputs.outputAdded
```

An output came.

| Argument | Value | Description |
| --- | --- | --- |
| `output` | object | The output, as outputs.list gives it. |

This is an event. With `--initial`, the state comes from `outputs.list`.

#### outputs.outputChanged

```text
phosphorctl subscribe outputs.outputChanged
```

An output changed.

| Argument | Value | Description |
| --- | --- | --- |
| `output` | object | The output, as outputs.list gives it. |

This is an event. With `--initial`, the state comes from `outputs.list`.

#### outputs.outputRemoved

```text
phosphorctl subscribe outputs.outputRemoved
```

An output went away.

| Argument | Value | Description |
| --- | --- | --- |
| `outputId` | string | The ID that the output had. |

This is an event. With `--initial`, the state comes from `outputs.list`.

### plugins

#### plugins.status

```text
phosphorctl plugins status
```

Gives the state of all plugins and their limits.

Result: object. The state.

| Field | Value | Description |
| --- | --- | --- |
| `enabled` | boolean | The configuration lets plugins run. |
| `timeoutMs` | integer in ms | The time that one call can take. |
| `memoryCapMiB` | integer in MiB | The memory that one plugin can use. |
| `pluginCount` | integer | The number of plugins. |
| `enabledCount` | integer | The number of plugins that run. |
| `paths` | array | The folders of the plugins. |
| `plugins` | array | The plugins, as plugins.list gives them. |

The function also works while the session is locked.

#### plugins.list

```text
phosphorctl plugins list
```

Gives each plugin.

Result: array. The plugins.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string |  |
| `name` | string |  |
| `version` | string |  |
| `description` | string |  |
| `author` | string |  |
| `path` | string | The file of the plugin. |
| `hooks` | array | The hooks that the plugin has. |
| `enabled` | boolean | The plugin runs. |
| `autoDisabled` | boolean | Phosphor stopped the plugin after too many timeouts, or because it used too much memory. |
| `callCount` | integer | The number of calls. |
| `errorCount` | integer | The number of errors. |
| `timeoutCount` | integer | The number of timeouts. |
| `rejectedActionCount` | integer | The number of actions that Phosphor refused. |
| `lastError` | string |  |
| `memoryUsedBytes` | integer in bytes | The memory of the plugin. |
| `peakMemoryBytes` | integer in bytes | The most memory that the plugin used. |

The function also works while the session is locked.

#### plugins.reload

```text
phosphorctl plugins reload
```

Reads all plugins again.

Result: object. The state after the change.

| Field | Value | Description |
| --- | --- | --- |
| `enabled` | boolean | The configuration lets plugins run. |
| `timeoutMs` | integer in ms | The time that one call can take. |
| `memoryCapMiB` | integer in MiB | The memory that one plugin can use. |
| `pluginCount` | integer | The number of plugins. |
| `enabledCount` | integer | The number of plugins that run. |
| `paths` | array | The folders of the plugins. |
| `plugins` | array | The plugins, as plugins.list gives them. |

While the session is locked, the call fails.

#### plugins.enable

```text
phosphorctl plugins enable <pluginId>
```

Starts a plugin.

| Argument | Value | Description |
| --- | --- | --- |
| `pluginId` | string | The ID of a plugin. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `CALL_FAILED` | There is no such plugin, the configuration turns plugins off, or the start failed. |

The value is temporary. While the session is locked, the call fails.

#### plugins.disable

```text
phosphorctl plugins disable <pluginId>
```

Stops a plugin.

| Argument | Value | Description |
| --- | --- | --- |
| `pluginId` | string | The ID of a plugin. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `CALL_FAILED` | There is no such plugin. |

The value is temporary. While the session is locked, the call fails.

#### plugins.invoke

```text
phosphorctl plugins invoke <pluginId> <actionName> [args]
```

Runs an action of a plugin.

| Argument | Value | Description |
| --- | --- | --- |
| `pluginId` | string | The ID of a plugin. |
| `actionName` | string | The name of the action. |
| `args` | object; default {} | The values that the action gets. |

Result: object. What the action did.

| Field | Value | Description |
| --- | --- | --- |
| `ok` | boolean | The action had no error. |
| `appliedActions` | integer | The number of changes that Phosphor made for it. |
| `rejectedActions` | integer | The number of changes that Phosphor refused. |
| `error` | string |  |
| `result` | any value | The value that the action returned. The field is absent when the action returned none. |

| Error | Meaning |
| --- | --- |
| `CALL_FAILED` | There is no such plugin or action, the plugin or all plugins are off, or the action had an error. |

While the session is locked, the call fails.

#### plugins.changed

```text
phosphorctl subscribe plugins.changed
```

A plugin came, went, started, stopped or was read again. It also comes when Phosphor stops a plugin after an error.

This is an event. With `--initial`, the state comes from `plugins.status`.

### session

#### session.quit

```text
phosphorctl session quit
```

Ends Phosphor. All apps of the session close.

Result: boolean. True.

While the session is locked, the call fails.

#### session.lock

```text
phosphorctl session lock
```

Locks the session. When the lock screen ended with an error, it starts again.

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `CALL_FAILED` | The lock command did not start. |

The function also works while the session is locked.

#### session.status

```text
phosphorctl session status
```

Gives the state of the session.

Result: object. The state.

| Field | Value | Description |
| --- | --- | --- |
| `running` | boolean |  |
| `locked` | boolean | The session is locked. |
| `waylandDisplay` | string | The name of the Wayland socket. |
| `ipcSocketPath` | string | The path of the socket of phosphorctl. |
| `x11Display` | string | The X11 display. Empty: XWayland does not run. |
| `currentDesktop` | string | The value of XDG_CURRENT_DESKTOP. |
| `lockCommand` | array | The lock screen and its arguments. |
| `lockBeforeSleep` | boolean | The session locks before the computer sleeps. |
| `idleLockTimeoutSec` | integer in s | The idle time before the lock. 0: never. |
| `idleDpmsTimeoutSec` | integer in s | The idle time before the outputs turn off. 0: never. |
| `sleepInhibitorHeld` | boolean | Phosphor can delay sleep to lock the session first. |
| `waitingForSleepLock` | boolean | The computer waits for the lock to sleep. |
| `screenSaverInhibitCount` | integer | The number of apps that stop the idle time through D-Bus. |
| `screenSaverThrottleCount` | integer | The number of requests to slow down the lock screen. |
| `idleInhibited` | boolean | Something stops the idle time. |
| `version` | string | The version of the running Phosphor. |

The function also works while the session is locked.

#### session.saveProjectSession

```text
phosphorctl session saveProjectSession <name>
```

Saves the workspaces, windows and tab groups under a name.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of a project session. |

Result: object. What was saved.

| Field | Value | Description |
| --- | --- | --- |
| `ok` | boolean |  |
| `name` | string |  |
| `path` | string | The file. |
| `workspaceCount` | integer | The number of workspaces. |
| `windowCount` | integer | The number of windows. |
| `groupCount` | integer | The number of tab groups. |
| `outputCount` | integer | The number of outputs. |

| Error | Meaning |
| --- | --- |
| `CALL_FAILED` | The name is not possible, or the file was not saved. |

While the session is locked, the call fails.

#### session.restoreProjectSession

```text
phosphorctl session restoreProjectSession <name>
```

Puts the open windows back into the places of a project session. It starts no app.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of a project session. |

Result: object. What came back.

| Field | Value | Description |
| --- | --- | --- |
| `ok` | boolean |  |
| `error` | string |  |
| `name` | string |  |
| `restoredWorkspaces` | integer | The number of workspaces that came back. |
| `matchedWindows` | integer | The number of open windows that got their place back. |
| `restoredGroups` | integer | The number of tab groups that came back. |
| `restoredActiveTags` | integer | The number of active tags that came back. |
| `transactionId` | integer | The ID of the change of the layout. |

| Error | Meaning |
| --- | --- |
| `CALL_FAILED` | There is no such project session, or its file has an error. |

While the session is locked, the call fails.

#### session.listProjectSessions

```text
phosphorctl session listProjectSessions
```

Gives the names of the project sessions.

Result: array of string. The names.

While the session is locked, the call fails.

#### session.deleteProjectSession

```text
phosphorctl session deleteProjectSession <name>
```

Deletes a project session. The windows stay.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of a project session. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `CALL_FAILED` | There is no such project session, or its file cannot be deleted. |

While the session is locked, the call fails.

#### session.lockedChanged

```text
phosphorctl subscribe session.lockedChanged
```

The session locked or unlocked.

| Argument | Value | Description |
| --- | --- | --- |
| `locked` | boolean | True: the session is locked. |

This is an event. With `--initial`, the state comes from `session.status`.

#### session.projectSessionSaved

```text
phosphorctl subscribe session.projectSessionSaved
```

A project session was saved.

| Argument | Value | Description |
| --- | --- | --- |
| `summary` | object | The result of session.saveProjectSession. |

This is an event.

#### session.projectSessionRestored

```text
phosphorctl subscribe session.projectSessionRestored
```

The windows went into the places of a project session.

| Argument | Value | Description |
| --- | --- | --- |
| `result` | object | The result of session.restoreProjectSession. |

This is an event.

#### session.systemBell

```text
phosphorctl subscribe session.systemBell
```

An app rang the bell.

| Argument | Value | Description |
| --- | --- | --- |
| `event` | object | windowId (the stableId of the window), appId, output and timestampMs. |

This is an event.

### shortcuts

#### shortcuts.createSession

```text
phosphorctl shortcuts createSession <sessionId> [appId]
```

Opens a shortcut session for an app. It closes with the connection that made it.

| Argument | Value | Description |
| --- | --- | --- |
| `sessionId` | string | The ID of the shortcut session. |
| `appId` | string; default "" | The ID of the app. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | An ID is not possible, or the session is there already. |
| `UNAVAILABLE` | There are 64 sessions already. |

The function also works while the session is locked.

#### shortcuts.closeSession

```text
phosphorctl shortcuts closeSession <sessionId>
```

Closes a shortcut session and removes its shortcuts.

| Argument | Value | Description |
| --- | --- | --- |
| `sessionId` | string | The ID of the shortcut session. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_SHORTCUT_SESSION` | There is no such shortcut session. |
| `INVALID_ARG` | The ID is not possible. |

The function also works while the session is locked.

#### shortcuts.bind

```text
phosphorctl shortcuts bind <sessionId> <shortcuts>
```

Sets the shortcuts of a session.

| Argument | Value | Description |
| --- | --- | --- |
| `sessionId` | string | The ID of the shortcut session. |
| `shortcuts` | array | At most 128 objects, each with id, and also description and preferredTrigger. |

Result: array. The shortcuts.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string |  |
| `description` | string |  |
| `triggerDescription` | string | The keys that start the shortcut. Empty: it has none. |
| `preferredTrigger` | string | The keys that the app asked for. |
| `bound` | boolean | The shortcut has keys. |

| Error | Meaning |
| --- | --- |
| `NO_SHORTCUT_SESSION` | There is no such shortcut session. |
| `INVALID_ARG` | An entry is not possible, or two have the same ID. |

The function also works while the session is locked.

#### shortcuts.list

```text
phosphorctl shortcuts list <sessionId>
```

Gives the shortcuts of a session.

| Argument | Value | Description |
| --- | --- | --- |
| `sessionId` | string | The ID of the shortcut session. |

Result: array. The shortcuts.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string |  |
| `description` | string |  |
| `triggerDescription` | string | The keys that start the shortcut. Empty: it has none. |
| `preferredTrigger` | string | The keys that the app asked for. |
| `bound` | boolean | The shortcut has keys. |

| Error | Meaning |
| --- | --- |
| `NO_SHORTCUT_SESSION` | There is no such shortcut session. |
| `INVALID_ARG` | The ID is not possible. |

The function also works while the session is locked.

#### shortcuts.sessions

```text
phosphorctl shortcuts sessions
```

Gives each shortcut session.

Result: array. The sessions.

| Field | Value | Description |
| --- | --- | --- |
| `sessionId` | string |  |
| `appId` | string |  |
| `shortcutCount` | integer | The number of shortcuts. |
| `boundCount` | integer | The number of shortcuts with keys. |

The function also works while the session is locked.

#### shortcuts.activated

```text
phosphorctl subscribe shortcuts.activated
```

The user pressed the keys of a shortcut.

| Argument | Value | Description |
| --- | --- | --- |
| `event` | object | sessionId, shortcutId and timestamp. |

This is an event.

#### shortcuts.deactivated

```text
phosphorctl subscribe shortcuts.deactivated
```

The user released the keys of a shortcut.

| Argument | Value | Description |
| --- | --- | --- |
| `event` | object | sessionId, shortcutId and timestamp. |

This is an event.

#### shortcuts.shortcutsChanged

```text
phosphorctl subscribe shortcuts.shortcutsChanged
```

The shortcuts of a session changed.

| Argument | Value | Description |
| --- | --- | --- |
| `event` | object | sessionId, and shortcuts as shortcuts.list gives them. |

This is an event.

### windows

#### windows.list

```text
phosphorctl windows list
```

Gives each window, from the lowest to the highest.

Result: array. The windows. While the session is locked, the private fields are absent.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID of the window until it closes. |
| `stableId` | string | The ID of the window in events and in other results. |
| `foreignToplevelId` | string | The ID in the Wayland protocol ext-foreign-toplevel-list. |
| `appId` | string | The ID of the app. |
| `iconName` | string |  |
| `hasIconBuffer` | boolean | The app gave a picture for the icon. |
| `iconRevision` | integer | The number changes with the icon. |
| `output` | string | The name of the output. |
| `workspace` | integer | The number of the workspace. |
| `workspaceUuid` | string | The UUID of the workspace. |
| `workspaces` | array | The numbers of all workspaces of the window. |
| `tags` | array |  |
| `tabGroup` | string | The ID of the tab group, or empty. |
| `tabIndex` | integer | The place in the tab group from 0, or -1. |
| `tabCount` | integer | The number of windows in the tab group. |
| `x` | integer in px | The place of the content. |
| `y` | integer in px | The place of the content. |
| `width` | integer in px | The size of the content. |
| `height` | integer in px | The size of the content. |
| `frameX` | integer in px | The place with the title bar and the border. |
| `frameY` | integer in px | The place with the title bar and the border. |
| `frameWidth` | integer in px | The size with the title bar and the border. |
| `frameHeight` | integer in px | The size with the title bar and the border. |
| `mapped` | boolean | The window has content. |
| `focused` | boolean |  |
| `floating` | boolean | The window is not in the layout. |
| `maximized` | boolean |  |
| `fullscreen` | boolean |  |
| `minimized` | boolean |  |
| `sticky` | boolean | The window shows on each workspace. |
| `dialog` | boolean |  |
| `modal` | boolean | The dialog blocks its parent window. |
| `urgent` | boolean | The window asks for attention. |
| `private` | boolean | windows.setPrivate hides the window from screen capture. |
| `blockedFromCapture` | boolean | Screen capture does not show the window, for any reason. |
| `scratchpad` | string | The name of the scratchpad, or empty. |
| `title` | string; not in a reduced answer | The title. |
| `windowTag` | string; not in a reduced answer | The tag that the app gave the window. |
| `windowDescription` | string; not in a reduced answer | The description that the app gave the window. |

While the session is locked, the function does less.

#### windows.get

```text
phosphorctl windows get <windowId>
```

Gives one window.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |

Result: object. The window. While the session is locked, the private fields are absent.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID of the window until it closes. |
| `stableId` | string | The ID of the window in events and in other results. |
| `foreignToplevelId` | string | The ID in the Wayland protocol ext-foreign-toplevel-list. |
| `appId` | string | The ID of the app. |
| `iconName` | string |  |
| `hasIconBuffer` | boolean | The app gave a picture for the icon. |
| `iconRevision` | integer | The number changes with the icon. |
| `output` | string | The name of the output. |
| `workspace` | integer | The number of the workspace. |
| `workspaceUuid` | string | The UUID of the workspace. |
| `workspaces` | array | The numbers of all workspaces of the window. |
| `tags` | array |  |
| `tabGroup` | string | The ID of the tab group, or empty. |
| `tabIndex` | integer | The place in the tab group from 0, or -1. |
| `tabCount` | integer | The number of windows in the tab group. |
| `x` | integer in px | The place of the content. |
| `y` | integer in px | The place of the content. |
| `width` | integer in px | The size of the content. |
| `height` | integer in px | The size of the content. |
| `frameX` | integer in px | The place with the title bar and the border. |
| `frameY` | integer in px | The place with the title bar and the border. |
| `frameWidth` | integer in px | The size with the title bar and the border. |
| `frameHeight` | integer in px | The size with the title bar and the border. |
| `mapped` | boolean | The window has content. |
| `focused` | boolean |  |
| `floating` | boolean | The window is not in the layout. |
| `maximized` | boolean |  |
| `fullscreen` | boolean |  |
| `minimized` | boolean |  |
| `sticky` | boolean | The window shows on each workspace. |
| `dialog` | boolean |  |
| `modal` | boolean | The dialog blocks its parent window. |
| `urgent` | boolean | The window asks for attention. |
| `private` | boolean | windows.setPrivate hides the window from screen capture. |
| `blockedFromCapture` | boolean | Screen capture does not show the window, for any reason. |
| `scratchpad` | string | The name of the scratchpad, or empty. |
| `title` | string; not in a reduced answer | The title. |
| `windowTag` | string; not in a reduced answer | The tag that the app gave the window. |
| `windowDescription` | string; not in a reduced answer | The description that the app gave the window. |

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |

While the session is locked, the function does less.

#### windows.focus

```text
phosphorctl windows focus <windowId>
```

Shows a window and gives it the focus. It changes the workspace when necessary.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NOT_SUPPORTED` | The window has no content yet. |

While the session is locked, the call fails.

#### windows.focusDirection

```text
phosphorctl windows focusDirection <direction>
```

Gives the focus to the next window in a direction.

| Argument | Value | Description |
| --- | --- | --- |
| `direction` | string; one of: left, right, up, down | The direction. |

Result: object. What happened.

| Field | Value | Description |
| --- | --- | --- |
| `changed` | boolean | False: there is no window in this direction. |

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | A value is not possible. |

While the session is locked, the call fails.

#### windows.close

```text
phosphorctl windows close <windowId>
```

Asks a window to close. Its app can ask the user first.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |

While the session is locked, the call fails.

#### windows.moveToWorkspace

```text
phosphorctl windows moveToWorkspace <windowId> <workspace>
```

Moves a window to a workspace.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |
| `workspace` | string | The number, the name or the UUID of a workspace. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NO_WORKSPACE` | There is no such workspace. |
| `NOT_SUPPORTED` | The window cannot move there. |

While the session is locked, the call fails.

#### windows.moveToOutput

```text
phosphorctl windows moveToOutput <windowId> <outputName>
```

Moves a window to an output.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |
| `outputName` | string | The name of the output, such as DP-1, or its ID. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NO_OUTPUT` | There is no such output. |
| `NOT_SUPPORTED` | The window cannot move there. |

While the session is locked, the call fails.

#### windows.setFloating

```text
phosphorctl windows setFloating <windowId> <floating>
```

Takes a window out of the layout, or puts it back.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |
| `floating` | boolean | True takes it out. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NOT_SUPPORTED` | The window cannot change. |

While the session is locked, the call fails.

#### windows.setFullscreen

```text
phosphorctl windows setFullscreen <windowId> <fullscreen>
```

Makes a window fill the output, or ends that.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |
| `fullscreen` | boolean | True: the window fills the output. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NOT_SUPPORTED` | The window cannot change. |

While the session is locked, the call fails.

#### windows.setMaximized

```text
phosphorctl windows setMaximized <windowId> <maximized>
```

Makes a window fill the area without the panels, or ends that.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |
| `maximized` | boolean | True: the window fills the area. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NOT_SUPPORTED` | The window cannot change. |

While the session is locked, the call fails.

#### windows.listGroups

```text
phosphorctl windows listGroups
```

Gives each tab group.

Result: array. The groups.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID of the group, such as group:1. |
| `activeWindow` | string | The stableId of the window that shows. |
| `workspace` | integer | The number of the workspace. |
| `windowCount` | integer | The number of windows. |
| `windows` | array | The stableId of each window, in the order of the tabs. |
| `x` | integer in px |  |
| `y` | integer in px |  |
| `width` | integer in px |  |
| `height` | integer in px |  |

While the session is locked, the function does less.

#### windows.createGroup

```text
phosphorctl windows createGroup <windowId>
```

Makes a tab group with one window. For a window in a group, it gives this group.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |

Result: string. The ID of the group.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NOT_SUPPORTED` | The window cannot be in a group. |

While the session is locked, the call fails.

#### windows.addToGroup

```text
phosphorctl windows addToGroup <groupOrWindowId> <windowId>
```

Puts a window into a tab group.

| Argument | Value | Description |
| --- | --- | --- |
| `groupOrWindowId` | string | The ID of a tab group, or of a window. A window with no group gets a new one. |
| `windowId` | string | The ID of a window, or active for the window with the focus. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NO_TAB_GROUP` | There is no such tab group, or the window is not in one. |
| `NOT_SUPPORTED` | The window cannot be in the group. |

While the session is locked, the call fails.

#### windows.removeFromGroup

```text
phosphorctl windows removeFromGroup <windowId>
```

Takes a window out of its tab group.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NO_TAB_GROUP` | There is no such tab group, or the window is not in one. |

While the session is locked, the call fails.

#### windows.activateTab

```text
phosphorctl windows activateTab <groupOrWindowId> [windowId]
```

Shows a tab of a group.

| Argument | Value | Description |
| --- | --- | --- |
| `groupOrWindowId` | string | The ID of a tab group, or of a window in it. Without windowId, this is the window to show. |
| `windowId` | string; default "" | The ID of the window to show. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NO_TAB_GROUP` | There is no such tab group, or the window is not in one. |
| `NOT_SUPPORTED` | The window is not in this group. |

While the session is locked, the call fails.

#### windows.cycleTab

```text
phosphorctl windows cycleTab <groupOrWindowId> [delta]
```

Shows the next or the previous tab of a group.

| Argument | Value | Description |
| --- | --- | --- |
| `groupOrWindowId` | string | The ID of a tab group, such as group:1, or of a window in it. |
| `delta` | integer; default 1 | The number of tabs to go on. A negative number goes back. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_TAB_GROUP` | There is no such tab group, or the window is not in one. |
| `NOT_SUPPORTED` | The group has only one window. |

While the session is locked, the call fails.

#### windows.addTag

```text
phosphorctl windows addTag <windowId> <tag>
```

Gives a tag to a window.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |
| `tag` | string | The tag. Capital letters become small. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `INVALID_ARG` | A tag is not possible, or there are too many. A tag has 1 to 48 letters from a to z, digits, -, \_ and . characters. A window has at most 16 tags, and the session has at most 64. |

While the session is locked, the call fails.

#### windows.removeTag

```text
phosphorctl windows removeTag <windowId> <tag>
```

Takes a tag from a window.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |
| `tag` | string | The tag. Capital letters become small. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `INVALID_ARG` | The tag is not possible. |

While the session is locked, the call fails.

#### windows.setTags

```text
phosphorctl windows setTags <windowId> <tags>
```

Sets all tags of a window.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |
| `tags` | array of string | The tags. An empty list takes all away. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `INVALID_ARG` | A tag is not possible, or there are too many. A tag has 1 to 48 letters from a to z, digits, -, \_ and . characters. A window has at most 16 tags, and the session has at most 64. |

While the session is locked, the call fails.

#### windows.setPrivate

```text
phosphorctl windows setPrivate <windowId> <isPrivate>
```

Hides a window from screen capture, or shows it again.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |
| `isPrivate` | boolean | True hides it. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NOT_SUPPORTED` | The window cannot change. |

The value is temporary. While the session is locked, the call fails.

#### windows.createPortal

```text
phosphorctl windows createPortal <windowId> [x] [y] [width] [height]
```

Makes a portal, a small live picture of a window. A window has only one: a second call moves it when it has a size, and gives it.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |
| `x` | integer in px; default -1 | The left edge. |
| `y` | integer in px; default -1 | The top edge. |
| `width` | integer in px; default 0 | The width from 160 to 960. With 0, Phosphor chooses the place and the size. |
| `height` | integer in px; default 0 | The height from 90 to 540. With 0, Phosphor chooses the place and the size. |

Result: object. The portal.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID of the portal, such as portal:1. |
| `windowId` | string | The stableId of the window that the portal shows. |
| `x` | integer in px |  |
| `y` | integer in px |  |
| `width` | integer in px |  |
| `height` | integer in px |  |
| `opacity` | number | From 0 to 1. |

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NOT_SUPPORTED` | There are 16 portals already, or the window cannot have one. |

While the session is locked, the call fails.

#### windows.removePortal

```text
phosphorctl windows removePortal <portalOrWindowId>
```

Removes a portal.

| Argument | Value | Description |
| --- | --- | --- |
| `portalOrWindowId` | string | The ID of a portal, such as portal:1, or of its window. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_PORTAL` | There is no such portal. |

While the session is locked, the call fails.

#### windows.togglePortal

```text
phosphorctl windows togglePortal <windowId>
```

Makes the portal of a window, or removes it.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NOT_SUPPORTED` | There are 16 portals already, or the window cannot have one. |

While the session is locked, the call fails.

#### windows.listPortals

```text
phosphorctl windows listPortals
```

Gives each portal.

Result: array. The portals.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID of the portal, such as portal:1. |
| `windowId` | string | The stableId of the window that the portal shows. |
| `x` | integer in px |  |
| `y` | integer in px |  |
| `width` | integer in px |  |
| `height` | integer in px |  |
| `opacity` | number | From 0 to 1. |

While the session is locked, the function does less.

#### windows.setPortalGeometry

```text
phosphorctl windows setPortalGeometry <portalId> <x> <y> <width> <height>
```

Moves a portal and changes its size.

| Argument | Value | Description |
| --- | --- | --- |
| `portalId` | string | The ID of a portal, such as portal:1. |
| `x` | integer in px | The left edge. |
| `y` | integer in px | The top edge. |
| `width` | integer in px; at least 1 | The width. Phosphor keeps it from 160 to 960. |
| `height` | integer in px; at least 1 | The height. Phosphor keeps it from 90 to 540. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_PORTAL` | There is no such portal. |
| `INVALID_ARG` | The width or the height is not positive. |

While the session is locked, the call fails.

#### windows.bindScratchpad

```text
phosphorctl windows bindScratchpad <name> <windowId> [scope] [project]
```

Makes a window a scratchpad, a window that a key shows and hides.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of the scratchpad: 1 to 64 letters from a to z, digits, -, \_ and . characters, but not . or .. alone. Capital letters become small. |
| `windowId` | string | The ID of a window, or active for the window with the focus. |
| `scope` | string; one of: global, workspace, project; default "global" | Where the name applies: everywhere, on the workspace of the window, or in a project. |
| `project` | string; default "" | The project for the scope project. An empty text is the active project. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `INVALID_ARG` | A value is not possible. |
| `NOT_SUPPORTED` | The name or the project is not possible, there are 32 scratchpads already, no project is active, or the window cannot be one. |

While the session is locked, the call fails.

#### windows.unbindScratchpad

```text
phosphorctl windows unbindScratchpad <name>
```

Ends a scratchpad. Its window stays.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of the scratchpad: 1 to 64 letters from a to z, digits, -, \_ and . characters, but not . or .. alone. Capital letters become small. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_SCRATCHPAD` | There is no such scratchpad. |

While the session is locked, the call fails.

#### windows.toggleScratchpad

```text
phosphorctl windows toggleScratchpad <name>
```

Shows a scratchpad, or hides it.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of the scratchpad: 1 to 64 letters from a to z, digits, -, \_ and . characters, but not . or .. alone. Capital letters become small. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_SCRATCHPAD` | There is no such scratchpad here, or it cannot show now. |

While the session is locked, the call fails.

#### windows.showScratchpad

```text
phosphorctl windows showScratchpad <name>
```

Shows a scratchpad.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of the scratchpad: 1 to 64 letters from a to z, digits, -, \_ and . characters, but not . or .. alone. Capital letters become small. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_SCRATCHPAD` | There is no such scratchpad here, or it cannot show now. |

While the session is locked, the call fails.

#### windows.hideScratchpad

```text
phosphorctl windows hideScratchpad <name>
```

Hides a scratchpad.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of the scratchpad: 1 to 64 letters from a to z, digits, -, \_ and . characters, but not . or .. alone. Capital letters become small. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_SCRATCHPAD` | There is no such scratchpad here, or it cannot show now. |

While the session is locked, the call fails.

#### windows.listScratchpads

```text
phosphorctl windows listScratchpads
```

Gives each scratchpad.

Result: array. The scratchpads.

| Field | Value | Description |
| --- | --- | --- |
| `name` | string |  |
| `scope` | string | global, workspace or project. |
| `project` | string | The project of the scope project. |
| `workspace` | integer | The number of the workspace of the scope workspace, or 0. |
| `windowId` | string | The stableId of the window. |
| `visible` | boolean | The window shows now. |

While the session is locked, the function does less.

#### windows.windowOpened

```text
phosphorctl subscribe windows.windowOpened
```

A window opened.

| Argument | Value | Description |
| --- | --- | --- |
| `window` | object | The window, as windows.get gives it. |

This is an event. With `--initial`, the state comes from `windows.list`.

#### windows.windowClosed

```text
phosphorctl subscribe windows.windowClosed
```

A window closed.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The stableId that the window had. |

This is an event. With `--initial`, the state comes from `windows.list`.

#### windows.windowFocused

```text
phosphorctl subscribe windows.windowFocused
```

Another window has the focus, or none.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The stableId of the window. Empty: no window has the focus. |

This is an event. With `--initial`, the state comes from `windows.list`.

#### windows.windowGeometryChanged

```text
phosphorctl subscribe windows.windowGeometryChanged
```

A window moved or changed its size.

| Argument | Value | Description |
| --- | --- | --- |
| `window` | object | The window, as windows.get gives it. |

This is an event. With `--initial`, the state comes from `windows.list`.

#### windows.windowMetadataChanged

```text
phosphorctl subscribe windows.windowMetadataChanged
```

The title, the icon or other data of a window changed. The event also comes after an unlock.

| Argument | Value | Description |
| --- | --- | --- |
| `window` | object | The window, as windows.get gives it. |

This is an event. With `--initial`, the state comes from `windows.list`.

#### windows.windowStateChanged

```text
phosphorctl subscribe windows.windowStateChanged
```

A window changed its state, such as fullscreen or its workspace.

| Argument | Value | Description |
| --- | --- | --- |
| `window` | object | The window, as windows.get gives it. |

This is an event. With `--initial`, the state comes from `windows.list`.

#### windows.tabGroupsChanged

```text
phosphorctl subscribe windows.tabGroupsChanged
```

A tab group changed.

| Argument | Value | Description |
| --- | --- | --- |
| `groups` | array | The groups, as windows.listGroups gives them. |

This is an event. With `--initial`, the state comes from `windows.listGroups`.

#### windows.portalsChanged

```text
phosphorctl subscribe windows.portalsChanged
```

A portal changed.

| Argument | Value | Description |
| --- | --- | --- |
| `portals` | array | The portals, as windows.listPortals gives them. |

This is an event. With `--initial`, the state comes from `windows.listPortals`.

#### windows.scratchpadsChanged

```text
phosphorctl subscribe windows.scratchpadsChanged
```

A scratchpad changed.

| Argument | Value | Description |
| --- | --- | --- |
| `scratchpads` | array | The scratchpads, as windows.listScratchpads gives them. |

This is an event. With `--initial`, the state comes from `windows.listScratchpads`.

### workspaces

#### workspaces.list

```text
phosphorctl workspaces list
```

Gives each workspace, in the order of the row.

Result: array. The workspaces.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID of the workspace until it goes away. |
| `uuid` | string | The ID of the workspace until it goes away or Phosphor ends. It stays when the number changes. |
| `number` | integer |  |
| `name` | string | The name, or empty. |
| `output` | string | The name of the output. Empty: the workspace is for all outputs. |
| `index` | integer | The place in the row. |
| `pinned` | boolean | The workspace stays when it is empty. |
| `active` | boolean |  |
| `layoutMode` | string | The layout mode that runs: autotile, scroll, snap, luau, default or off. |
| `parts` | array | Each part of the outputs with id and layoutMode. |
| `layoutScriptId` | string | The tiling algorithm for autotile, the layout script for luau, or empty. |
| `windowCount` | integer | The number of windows. |

While the session is locked, the function does less.

#### workspaces.settings

```text
phosphorctl workspaces settings
```

Gives the settings of the workspaces that apply now.

Result: object. The settings.

| Field | Value | Description |
| --- | --- | --- |
| `mode` | string | global: all outputs change together. per-output: each has its own. |
| `dynamic` | boolean | Workspaces come and go with their windows. |
| `count` | integer | The number of workspaces that are always there. |
| `wrap` | boolean | The first workspace comes after the last one. |
| `names` | array | The names from the configuration. |

While the session is locked, the function does less.

#### workspaces.setMode

```text
phosphorctl workspaces setMode <mode>
```

Sets if all outputs change their workspace together.

| Argument | Value | Description |
| --- | --- | --- |
| `mode` | string; one of: global, per-output | global: they change together. per-output: each output has its own workspaces. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | A value is not possible. |

The value is temporary. While the session is locked, the call fails.

#### workspaces.rename

```text
phosphorctl workspaces rename <workspace> <name>
```

Gives a name to a workspace until the session ends. A workspace with a name stays when it is empty.

| Argument | Value | Description |
| --- | --- | --- |
| `workspace` | string | The number, the name or the UUID of a workspace. |
| `name` | string | The name, at most 128 bytes. An empty name takes it away. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WORKSPACE` | There is no such workspace. |
| `INVALID_ARG` | The name is longer than 128 bytes. |

The value is temporary. While the session is locked, the call fails.

#### workspaces.setPinned

```text
phosphorctl workspaces setPinned <workspace> <pinned>
```

Keeps a workspace when it is empty, or lets it go.

| Argument | Value | Description |
| --- | --- | --- |
| `workspace` | string | The number, the name or the UUID of a workspace. |
| `pinned` | boolean | True keeps it. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WORKSPACE` | There is no such workspace. |
| `NOT_SUPPORTED` | The workspace cannot change. |

The value is temporary. While the session is locked, the call fails.

#### workspaces.activate

```text
phosphorctl workspaces activate <workspace>
```

Shows a workspace.

| Argument | Value | Description |
| --- | --- | --- |
| `workspace` | string | The number, the name or the UUID of a workspace. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WORKSPACE` | There is no such workspace. |
| `NOT_SUPPORTED` | The workspace cannot show. |

While the session is locked, the call fails.

#### workspaces.activateOnOutput

```text
phosphorctl workspaces activateOnOutput <workspace> <output>
```

Shows a workspace on an output. With the mode per-output, the workspace moves there.

| Argument | Value | Description |
| --- | --- | --- |
| `workspace` | string | The number, the name or the UUID of a workspace. |
| `output` | string | The name of the output, or its ID. With an empty text, Phosphor chooses. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WORKSPACE` | There is no such workspace. |
| `NO_OUTPUT` | There is no such output. |
| `NOT_SUPPORTED` | The workspace is the only one of its output, or it cannot show. |

While the session is locked, the call fails.

#### workspaces.activateDirection

```text
phosphorctl workspaces activateDirection <direction> [output] [wrap]
```

Shows the next workspace in a direction.

| Argument | Value | Description |
| --- | --- | --- |
| `direction` | string; one of: left, right | The direction in the row. up and down change nothing. |
| `output` | string; default "" | The name of the output, or its ID. With an empty text, Phosphor chooses. |
| `wrap` | boolean; default false | True goes from the last workspace to the first one. |

Result: object. What happened.

| Field | Value | Description |
| --- | --- | --- |
| `changed` | boolean | False: the row ends here. |

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `INVALID_ARG` | A value is not possible. |

While the session is locked, the call fails.

#### workspaces.create

```text
phosphorctl workspaces create [name]
```

Makes a workspace. With dynamic workspaces and no name, it gives the empty one at the end of the row.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string; default "" | The name, at most 128 bytes. |

Result: object. The workspace.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID of the workspace until it goes away. |
| `uuid` | string | The ID of the workspace until it goes away or Phosphor ends. It stays when the number changes. |
| `number` | integer |  |
| `name` | string | The name, or empty. |
| `output` | string | The name of the output. Empty: the workspace is for all outputs. |
| `index` | integer | The place in the row. |
| `pinned` | boolean | The workspace stays when it is empty. |
| `active` | boolean |  |
| `layoutMode` | string | The layout mode that runs: autotile, scroll, snap, luau, default or off. |
| `parts` | array | Each part of the outputs with id and layoutMode. |
| `layoutScriptId` | string | The tiling algorithm for autotile, the layout script for luau, or empty. |
| `windowCount` | integer | The number of windows. |

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | The name is longer than 128 bytes. |

While the session is locked, the call fails.

#### workspaces.createOnOutput

```text
phosphorctl workspaces createOnOutput <name> <output>
```

Makes a workspace on an output, as workspaces.create.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name, at most 128 bytes. |
| `output` | string | The name of the output, or its ID. With an empty text, Phosphor chooses. |

Result: object. The workspace.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID of the workspace until it goes away. |
| `uuid` | string | The ID of the workspace until it goes away or Phosphor ends. It stays when the number changes. |
| `number` | integer |  |
| `name` | string | The name, or empty. |
| `output` | string | The name of the output. Empty: the workspace is for all outputs. |
| `index` | integer | The place in the row. |
| `pinned` | boolean | The workspace stays when it is empty. |
| `active` | boolean |  |
| `layoutMode` | string | The layout mode that runs: autotile, scroll, snap, luau, default or off. |
| `parts` | array | Each part of the outputs with id and layoutMode. |
| `layoutScriptId` | string | The tiling algorithm for autotile, the layout script for luau, or empty. |
| `windowCount` | integer | The number of windows. |

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `INVALID_ARG` | The name is longer than 128 bytes. |

While the session is locked, the call fails.

#### workspaces.remove

```text
phosphorctl workspaces remove <workspace>
```

Removes a workspace. Its windows go to another one.

| Argument | Value | Description |
| --- | --- | --- |
| `workspace` | string | The number, the name or the UUID of a workspace. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WORKSPACE` | There is no such workspace. |
| `NOT_SUPPORTED` | It is the last workspace, or the last one of its output, or the configuration names it. |

While the session is locked, the call fails.

#### workspaces.moveWindow

```text
phosphorctl workspaces moveWindow <windowId> <workspace>
```

Moves a window to a workspace, as windows.moveToWorkspace.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |
| `workspace` | string | The number, the name or the UUID of a workspace. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NO_WORKSPACE` | There is no such workspace. |
| `NOT_SUPPORTED` | The window cannot move there. |

While the session is locked, the call fails.

#### workspaces.pinWindow

```text
phosphorctl workspaces pinWindow <windowId> <workspace>
```

Shows a window on one more workspace.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |
| `workspace` | string | The number, the name or the UUID of a workspace. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NO_WORKSPACE` | There is no such workspace. |
| `NOT_SUPPORTED` | The workspace is on a different output. |

While the session is locked, the call fails.

#### workspaces.unpinWindow

```text
phosphorctl workspaces unpinWindow <windowId> <workspace>
```

Takes a window away from one of its workspaces.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |
| `workspace` | string | The number, the name or the UUID of a workspace. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NO_WORKSPACE` | There is no such workspace. |
| `NOT_SUPPORTED` | The window needs at least one workspace. |

While the session is locked, the call fails.

#### workspaces.setWindowWorkspaces

```text
phosphorctl workspaces setWindowWorkspaces <windowId> <workspaces>
```

Sets all workspaces of a window.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |
| `workspaces` | array of string | The numbers, names or UUIDs of the workspaces. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NO_WORKSPACE` | There is no such workspace. |
| `INVALID_ARG` | The list is empty. |
| `NOT_SUPPORTED` | The workspaces are on different outputs. |

While the session is locked, the call fails.

#### workspaces.setWindowSticky

```text
phosphorctl workspaces setWindowSticky <windowId> <sticky>
```

Shows a window on each workspace, or ends that.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |
| `sticky` | boolean | True shows it on each workspace. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NOT_SUPPORTED` | The window cannot change. |

While the session is locked, the call fails.

#### workspaces.setLayoutMode

```text
phosphorctl workspaces setLayoutMode <workspace> <mode> [scriptId]
```

Sets how a workspace places its windows.

| Argument | Value | Description |
| --- | --- | --- |
| `workspace` | string | The number, the name or the UUID of a workspace. An empty text is the active workspace. |
| `mode` | string; one of: default, off, scroll, snap, autotile, luau | autotile tiles the windows, scroll puts them into columns, snap uses zones, luau runs a script, off places no window, and default takes the mode of the settings. |
| `scriptId` | string; default "" | The tiling algorithm for autotile, or the layout script for luau. Leave it empty for the other modes. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WORKSPACE` | There is no such workspace. |
| `INVALID_ARG` | The mode is not possible, or scriptId does not fit the mode. |
| `WRITE_FAILED` | The placement engine did not save the mode in its rules. |

The value is saved. While the session is locked, the call fails.

#### workspaces.layoutMode

```text
phosphorctl workspaces layoutMode <workspace>
```

Gives the layout mode of a workspace.

| Argument | Value | Description |
| --- | --- | --- |
| `workspace` | string | The number, the name or the UUID of a workspace. An empty text is the active workspace. |

Result: object. The mode.

| Field | Value | Description |
| --- | --- | --- |
| `workspace` | integer | The number of the workspace. |
| `uuid` | string |  |
| `mode` | string | The mode that runs. |
| `parts` | array | Each part of the outputs with id and layoutMode. |
| `assignedMode` | string | The mode that the workspace has. default: the settings tell. |
| `scriptId` | string | The tiling algorithm for autotile, the layout script for luau, or empty. |

| Error | Meaning |
| --- | --- |
| `NO_WORKSPACE` | There is no such workspace. |

While the session is locked, the call fails.

#### workspaces.cycleLayoutMode

```text
phosphorctl workspaces cycleLayoutMode [workspace]
```

Changes a workspace to the next layout mode.

| Argument | Value | Description |
| --- | --- | --- |
| `workspace` | string; default "" | The number, the name or the UUID of a workspace. An empty text is the active workspace. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WORKSPACE` | There is no such workspace. |
| `WRITE_FAILED` | The placement engine did not save the mode in its rules. |

The value is saved. While the session is locked, the call fails.

#### workspaces.listTags

```text
phosphorctl workspaces listTags [output]
```

Gives the tags and those that are active.

| Argument | Value | Description |
| --- | --- | --- |
| `output` | string; default "" | The name of the output, or its ID. An empty text is all outputs. |

Result: object. The tags.

| Field | Value | Description |
| --- | --- | --- |
| `tags` | array | Each tag of the session. |
| `activeTags` | array | The active tags of the output. With an empty output and the mode per-output, perOutputActiveTags has the tags of each output. |
| `tagViewActive` | boolean | The output shows the windows of its tags. |
| `perOutputActiveTags` | object | The active tags for each name of an output. |

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |

While the session is locked, the function does less.

#### workspaces.setActiveTags

```text
phosphorctl workspaces setActiveTags <tags> [output]
```

Shows the windows with one of these tags, from all workspaces.

| Argument | Value | Description |
| --- | --- | --- |
| `tags` | array of string | The tags. An empty list goes back to the workspace. |
| `output` | string; default "" | The name of the output, or its ID. An empty text is all outputs. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `INVALID_ARG` | A tag is not possible, or there are 64 tags. A tag has 1 to 48 letters from a to z, digits, -, \_ and . characters. |

The value is temporary. While the session is locked, the call fails.

#### workspaces.toggleActiveTag

```text
phosphorctl workspaces toggleActiveTag <tag> [output]
```

Adds a tag to the active ones, or takes it away.

| Argument | Value | Description |
| --- | --- | --- |
| `tag` | string | The tag. Capital letters become small. |
| `output` | string; default "" | The name of the output, or its ID. An empty text is all outputs. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `INVALID_ARG` | A tag is not possible, or there are 64 tags. A tag has 1 to 48 letters from a to z, digits, -, \_ and . characters. |

The value is temporary. While the session is locked, the call fails.

#### workspaces.clearActiveTags

```text
phosphorctl workspaces clearActiveTags [output]
```

Goes back from the tags to the workspace.

| Argument | Value | Description |
| --- | --- | --- |
| `output` | string; default "" | The name of the output, or its ID. An empty text is all outputs. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |

While the session is locked, the call fails.

#### workspaces.setTagPrivate

```text
phosphorctl workspaces setTagPrivate <tag> <isPrivate>
```

Hides the windows with a tag from screen capture, or shows them again.

| Argument | Value | Description |
| --- | --- | --- |
| `tag` | string | The tag. Capital letters become small. |
| `isPrivate` | boolean | True hides them. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | A tag is not possible, or there are 64 tags. A tag has 1 to 48 letters from a to z, digits, -, \_ and . characters. |

The value is temporary. While the session is locked, the call fails.

#### workspaces.privateTags

```text
phosphorctl workspaces privateTags
```

Gives the tags that workspaces.setTagPrivate hides.

Result: array of string. The tags.

While the session is locked, the call fails.

#### workspaces.setPrivacyRedactionMode

```text
phosphorctl workspaces setPrivacyRedactionMode <mode>
```

Sets how screen capture hides a private window.

| Argument | Value | Description |
| --- | --- | --- |
| `mode` | string; one of: omit, blur, blackout | omit leaves the window out, blur blurs it, and blackout makes it black. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | A value is not possible. |

The value is temporary. While the session is locked, the call fails.

#### workspaces.privacyRedactionMode

```text
phosphorctl workspaces privacyRedactionMode
```

Gives how screen capture hides a private window.

Result: string. omit, blur or blackout.

While the session is locked, the call fails.

#### workspaces.liveSnapshot

```text
phosphorctl workspaces liveSnapshot
```

Gives in one answer all that a shell shows.

Result: object. The state. While the session is locked, no window has its title, tag or description.

| Field | Value | Description |
| --- | --- | --- |
| `activeWorkspace` | integer | The number of the active workspace. |
| `activeOutput` | string | The name of the output of the active window, or of the one below the pointer when no window is active. |
| `activeProject` | string | The name of the active project, or empty. |
| `workspaces` | array | The workspaces, as workspaces.list gives them. |
| `tags` | object | The tags, as workspaces.listTags gives them. |
| `windows` | array | The windows, with a part of the fields of windows.list. |
| `tabGroups` | array | The tab groups, as windows.listGroups without their places. |
| `portals` | array | The portals, as windows.listPortals gives them. |
| `scratchpads` | array | The scratchpads, as windows.listScratchpads gives them. |
| `fullscreenOutputs` | array | The names of the outputs that show a fullscreen window now. |

While the session is locked, the function does less.

#### workspaces.workspaceChanged

```text
phosphorctl subscribe workspaces.workspaceChanged
```

Another workspace is active.

| Argument | Value | Description |
| --- | --- | --- |
| `workspace` | object | The workspace, as workspaces.list gives it. |

This is an event. With `--initial`, the state comes from `workspaces.list`.

#### workspaces.workspacesUpdated

```text
phosphorctl subscribe workspaces.workspacesUpdated
```

A workspace came, went or changed, also its layout mode. The event also comes when the active or the private tags change, and workspaces.listTags gives the tags.

| Argument | Value | Description |
| --- | --- | --- |
| `workspaces` | array | The workspaces, as workspaces.list gives them. |

This is an event. With `--initial`, the state comes from `workspaces.list`.

#### workspaces.activeOutputChanged

```text
phosphorctl subscribe workspaces.activeOutputChanged
```

The pointer went to another output while no window is active. windows.windowFocused tells that another window is active.

| Argument | Value | Description |
| --- | --- | --- |
| `output` | string | The name of the output. |

This is an event. With `--initial`, the state comes from `workspaces.liveSnapshot`.

## Exit codes

| Code | Meaning |
| --- | --- |
| `0` | Success, also when a function returns false. |
| `1` | An error from the server, or another failure. Also a connection that ended after the call went out. |
| `2` | Wrong usage. |
| `3` | No connection. The call did not go out. |
| `4` | No answer in time. The call can still run. |

## Environment

| Variable | Meaning |
| --- | --- |
| `PHOSPHOR_SOCKET` | The path of the socket of the compositor. Phosphor sets it for the programs that it starts. |
| `XDG_RUNTIME_DIR` | The directory of the socket when `PHOSPHOR_SOCKET` is not set. |
| `WAYLAND_DISPLAY` | The name of the Wayland socket. It is a part of the name `phosphor-$WAYLAND_DISPLAY.sock`. |

## Other targets

The targets `placement`, `screens`, `desktops`, `strip`, `layouts`, `assignments`, `rules`, `settings` and `overlay` are those of the placement engine. With `--test-mode`, Phosphor also has the target `test`. This page does not list the functions of these targets. `phosphorctl schema TARGET` prints them.

## Examples

Give the focus to the window on the right:

```text
phosphorctl windows focusDirection right
```

Set the mode of an output:

```text
phosphorctl outputs setMode DP-1 2560 1440 --arg refreshMilliHz=144000
```

Print the title of the active window:

```text
phosphorctl windows get active --field title
```

Lock the session:

```text
phosphorctl session lock
```

Print each change of the workspaces, and the current state first:

```text
phosphorctl subscribe workspaces.workspacesUpdated --initial
```

## See also

- [Session, configuration, and window decorations](<session.md>)
