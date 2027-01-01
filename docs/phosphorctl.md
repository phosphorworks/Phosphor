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

The magnifier, a color filter or the reduced motion changed. A center that follows the pointer and the input method give no event.

| Argument | Value | Description |
| --- | --- | --- |
| `status` | object | The state, as accessibility.status gives it. |

This is an event. With `--initial`, the state comes from `accessibility.status`.

### assignments

#### assignments.list

```text
phosphorctl assignments list
```

The assignments. One whose rule is off is in the list too.

Result: array. One entry for each assignment.

| Field | Value | Description |
| --- | --- | --- |
| `screen` | string | The ID of the screen. |
| `desktop` | integer | The number of the desktop. Without it, each desktop. |
| `activity` | string | The ID of the activity. Without it, each activity. |
| `mode` | string | `snapping`, `tiling` or `scrolling`. |
| `layout` | string | The ID in `layouts`, or `none`. Without it, the one of a wider assignment, or the default one. |
| `template` | string | The same for a screen that scrolls. |
| `source` | string | `saved`, or `session` until the host stops. |

The function also works while the session is locked.

#### assignments.states

```text
phosphorctl assignments states
```

The live assignment state of each effective screen on its active desktop. The event changed tells another assignment or algorithm in effect. Another layout of a mode that does not run there, or a mode that the user turns on or off, brings the event rules.changed or settings.changed. The events desktops.changed, layouts.changed and placement.windowsChanged tell another desktop, name or number of windows.

Result: array. One ScreenStateInfo entry for each effective screen.

| Field | Value | Description |
| --- | --- | --- |
| `screen` | string | The ID of the screen. |
| `desktop` | integer | The active desktop of the screen, or 0 without a desktop manager. |
| `activity` | string | The active activity ID, or empty without activities. |
| `mode` | string | `snapping`, `tiling`, `scrolling`, or `off` where the user turned the placement off. |
| `assignedMode` | string | The mode of the assignment, which runs when the placement is on. |
| `layoutsAvailable` | boolean | Whether layouts are available on the screen. |
| `layoutId` | string | The resolved snapping layout ID, or empty. |
| `layoutName` | string | The display name of `layoutId`, or empty. |
| `snappingLayoutId` | string | The raw cascade snapping layout ID (`none`, ID, or empty). |
| `layoutIdExplicit` | boolean | Whether the saved exact context pins the snapping layout. |
| `algorithmId` | string | The resolved tiling algorithm ID (`none`, ID, or empty). |
| `algorithmName` | string | The display name of `algorithmId`, or empty. |
| `algorithmIdExplicit` | boolean | Whether the saved exact context pins the algorithm. |
| `scrollingTemplateId` | string | The raw cascade scrolling template ID (`none`, ID, or empty). |
| `scrollingTemplateName` | string | The display name of `scrollingTemplateId`, or empty. |
| `scrollingTemplateExplicit` | boolean | Whether the saved exact context pins the template. |
| `activeScrollingTemplateId` | string | The resolved scrolling template ID in use, or empty. |
| `activeAlgorithmId` | string | The algorithm that tiles, or empty when nothing tiles. |
| `tiledWindowCount` | integer | The live tiled window count. Missing when no tiling engine runs on the screen. |

The function also works while the session is locked.

#### assignments.resolve

```text
phosphorctl assignments resolve [screen] [desktop] [activity]
```

What places the windows of a screen. The event changed tells another answer in the current activity. No event tells that an empty `screen` is another one, because placement.focusChanged tells only another window.

| Argument | Value | Description |
| --- | --- | --- |
| `screen` | string; optional | The ID. Empty is the screen with the focus. |
| `desktop` | integer; at least 0; optional | The number. 0 is the one that the screen shows. |
| `activity` | string; optional | The ID. Empty is the current one. |

Result: object. The entry in effect.

| Field | Value | Description |
| --- | --- | --- |
| `screen` | string | The ID of the screen. |
| `desktop` | integer | The number of the desktop. |
| `activity` | string | The ID of the activity. It is missing without activities. |
| `mode` | string | `snapping`, `tiling` or `scrolling`. |
| `layout` | string | The ID in `layouts`, or `none` when nothing places them. It is missing in the mode `scrolling`. |
| `template` | string | The same for the mode `scrolling`. It is missing in each other mode. |
| `source` | string | `saved`, `session`, or `default` without an assignment. |
| `enabled` | boolean | False where nothing places windows because the user turned the placement off for this screen, desktop or activity. A desktop where only tiling or scrolling is off snaps, and `mode` stays the assigned one. `layoutsAvailable` of `states` tells about the main switches of all modes. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |
| `INVALID_ARG` | The desktop is less than 0. |

The function also works while the session is locked.

#### assignments.apply

```text
phosphorctl assignments apply <changes> [sessionOnly]
```

Changes assignments, all of them or none, and then moves the windows.

| Argument | Value | Description |
| --- | --- | --- |
| `changes` | array | Objects with `screen`, `desktop` and `activity`, as `list` has them, and `mode` with `layout` or `template`, or `clear` as true. Without `desktop` or `activity`, it is for each one. `none` is no layout. Without a layout, it is the one of a wider assignment for the mode, or the default one. For the session, a saved assignment is wider. |
| `sessionOnly` | boolean; optional | Until the host stops. The saved assignments stay. |

Result: object. The state after it.

| Field | Value | Description |
| --- | --- | --- |
| `revision` | integer | The one of the last event `changed`. |

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | A change is wrong. The detail has its position in `index` and its member in `path`. No change was made. |
| `WRITE_FAILED` | The file was not written. No change was made. |

While the session is locked, the call fails.

#### assignments.choose

```text
phosphorctl assignments choose <screen> <desktop> <activity> <mode> [layout]
```

Gives a desktop the mode that the user picks, and turns the placement on where the user turned it off for this desktop. A choice of only the mode goes past a lock of the layout.

| Argument | Value | Description |
| --- | --- | --- |
| `screen` | string | The ID. Empty is the screen with the focus. |
| `desktop` | integer; at least 0 | The number. 0 is the one that the screen shows. |
| `activity` | string | The ID. Empty is each one, except where the current one has an assignment of its own. |
| `mode` | string; one of: snapping, tiling, scrolling | The mode. |
| `layout` | string; optional | The layout, the algorithm or the template for the mode. `none` is none of them. Empty keeps the one that the desktop has. |

Result: object. The entry in effect.

| Field | Value | Description |
| --- | --- | --- |
| `screen` | string | The ID of the screen. |
| `desktop` | integer | The number of the desktop. |
| `activity` | string | The ID of the activity. It is missing without activities. |
| `mode` | string | `snapping`, `tiling` or `scrolling`. |
| `layout` | string | The ID in `layouts`, or `none` when nothing places them. It is missing in the mode `scrolling`. |
| `template` | string | The same for the mode `scrolling`. It is missing in each other mode. |
| `source` | string | `saved`, `session`, or `default` without an assignment. |
| `enabled` | boolean | False where nothing places windows because the user turned the placement off for this screen, desktop or activity. A desktop where only tiling or scrolling is off snaps, and `mode` stays the assigned one. `layoutsAvailable` of `states` tells about the main switches of all modes. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |
| `INVALID_ARG` | There is no such desktop, activity, mode or layout. |
| `REFUSED` | The `reason` is in the detail. With `mode_off`, `screen_off`, `activity_off`, `mode_rule` or `wrong_value`, nothing changed. With `no_layout`, the assignment is saved with the mode tiling, but the desktop has no algorithm. It snaps until it gets one. |
| `WRITE_FAILED` | The file was not written. No change was made. The `reason` is `not_saved`. |

The value is saved. While the session is locked, the call fails.

#### assignments.slots

```text
phosphorctl assignments slots
```

The layouts of the number keys.

Result: object. For each mode, an object from the number to the ID of the layout.

| Field | Value | Description |
| --- | --- | --- |
| `snapping` | object | Layouts with zones. |
| `tiling` | object | Algorithms. |
| `scrolling` | object | Templates. |

The function also works while the session is locked.

#### assignments.setSlots

```text
phosphorctl assignments setSlots <changes>
```

Changes the layouts of the number keys, all of them or none.

| Argument | Value | Description |
| --- | --- | --- |
| `changes` | array | Objects with `mode`, `slot` from 1 to 9, and `layout`, or `clear` as true. A template is a `layout` too. |

Result: object. The same as from `slots`.

| Field | Value | Description |
| --- | --- | --- |
| `snapping` | object | Layouts with zones. |
| `tiling` | object | Algorithms. |
| `scrolling` | object | Templates. |

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | A change is wrong. The detail has its position in `index` and its member in `path`. No change was made. |
| `WRITE_FAILED` | The file was not written. No change was made. |

The value is saved. While the session is locked, the call fails.

#### assignments.applySlot

```text
phosphorctl assignments applySlot <mode> <slot> [screen]
```

Gives the layout of a number key, and its mode, to the desktop that the screen shows. A user setting decides whether it is saved.

| Argument | Value | Description |
| --- | --- | --- |
| `mode` | string; one of: snapping, tiling, scrolling | The mode of the layout. |
| `slot` | integer; from 1 to 9 | The number. |
| `screen` | string; optional | The ID. Empty is the screen with the focus. |

Result: object. The entry in effect.

| Field | Value | Description |
| --- | --- | --- |
| `screen` | string | The ID of the screen. |
| `desktop` | integer | The number of the desktop. |
| `activity` | string | The ID of the activity. It is missing without activities. |
| `mode` | string | `snapping`, `tiling` or `scrolling`. |
| `layout` | string | The ID in `layouts`, or `none` when nothing places them. It is missing in the mode `scrolling`. |
| `template` | string | The same for the mode `scrolling`. It is missing in each other mode. |
| `source` | string | `saved`, `session`, or `default` without an assignment. |
| `enabled` | boolean | False where nothing places windows because the user turned the placement off for this screen, desktop or activity. A desktop where only tiling or scrolling is off snaps, and `mode` stays the assigned one. `layoutsAvailable` of `states` tells about the main switches of all modes. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |
| `INVALID_ARG` | There is no such mode or number. |
| `EMPTY_SLOT` | The number has no layout for the mode. |
| `REFUSED` | The mode is off, the layout is locked or gone. The detail has the `reason`. |
| `WRITE_FAILED` | The file was not written. No change was made. |

While the session is locked, the call fails.

#### assignments.changed

```text
phosphorctl subscribe assignments.changed
```

The assignments of a screen changed, or another one is in effect on one of its desktops in the current activity, or the user turned the placement on or off there. The event also comes when the algorithm that tiles changes. `states` and `resolve` have what is in effect.

| Argument | Value | Description |
| --- | --- | --- |
| `change` | object | `revision` grows by one with each event. `screens` has the IDs of the screens. |

This is an event. With `--initial`, the state comes from `assignments.list`.

#### assignments.slotsChanged

```text
phosphorctl subscribe assignments.slotsChanged
```

A number key has another layout.

| Argument | Value | Description |
| --- | --- | --- |
| `change` | object | `revision` grows by one with each event. |

This is an event. With `--initial`, the state comes from `assignments.slots`.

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

#### binds.actions

```text
phosphorctl binds actions
```

Gives each action that a bind can have. The actions of plugins are not in it. No event tells another answer, because it belongs to the version of Phosphor.

Result: array. The actions.

| Field | Value | Description |
| --- | --- | --- |
| `name` | string | The first word of the action in a bind and in binds.run. |
| `arguments` | array | The words that follow the name. Each has name, description and optional. |
| `description` | string |  |
| `allowedWhenLocked` | boolean | The action also works while the session is locked. |

The function also works while the session is locked.

#### binds.run

```text
phosphorctl binds run <action> [confirm]
```

Runs an action, as a bind does. While the session is locked, only the actions with allowedWhenLocked of binds.actions work.

| Argument | Value | Description |
| --- | --- | --- |
| `action` | string | The text of the action in a bind, such as workspace 3. |
| `confirm` | boolean; default false | True: do it. Only quit needs it. |

Result: object. What happened.

| Field | Value | Description |
| --- | --- | --- |
| `changed` | boolean | False: there was nothing to change, such as no next window. |

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | No action has this name, or its argument is wrong. |
| `NO_WINDOW` | The action needs an active window. |
| `NO_WORKSPACE` | There is no such workspace. |
| `NO_TAB_GROUP` | The active window is in no tab group. |
| `NO_SCRATCHPAD` | No window has this scratchpad. |
| `NO_SUBMAP` | No bind has this submap. |
| `NOT_SUPPORTED` | The settings do not let the layout mode run here, or it is an action of a plugin. plugins.invoke runs those. |
| `NOT_CONFIRMED` | The action is quit, and confirm is not true. |
| `INVALID_CONFIG` | The action is reload-config, and the file has an error. config.diagnostics gives it. |
| `CALL_FAILED` | The action did not work, such as a layout mode that was not saved. |

While the session is locked, the function does less.

#### binds.submap

```text
phosphorctl binds submap
```

Gives the active submap.

Result: object. The submap.

| Field | Value | Description |
| --- | --- | --- |
| `name` | string | The name of the submap. Empty: no submap is active. |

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

The binds changed with the configuration. binds.list gives them.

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

#### config.get

```text
phosphorctl config get <path>
```

Gives one setting of the configuration. The event changed names the settings with another value. No event tells another default or saved alone.

| Argument | Value | Description |
| --- | --- | --- |
| `path` | string; one of: decorations.mode, decorations.enabled, decorations.compact, decorations.titleBarHeight, decorations.borderWidth, decorations.inactiveBorderWidth, decorations.cornerRadius, decorations.cornerRadii, decorations.activeTitleColor, decorations.inactiveTitleColor, decorations.activeBorderColor, decorations.inactiveBorderColor, decorations.shadowColor, decorations.shadowEnabled, decorations.themeFollowsPalette, decorations.shadowRadius, decorations.shadowOffsetX, decorations.shadowOffsetY, decorations.leftButtons, decorations.rightButtons, decorations.decorationTheme, decorations.borderPack, decorations.shadowPack, decorations.surfacePackPaths, decorations.themeSearchPaths, decorations.packParameters, windows.titlebarDoubleClick, windows.titlebarMiddleClick, windows.titlebarWheelUp, windows.titlebarWheelDown, windows.floatingPlacement, windows.resizeBorderPx, windows.snapResistancePx, windows.inactiveDimStrength, windows.inactiveDimDurationMs, input.focusPolicy, input.raiseOnClick, input.raiseOnFocus, input.warpMouseToFocus, input.middleClickPaste, input.numlockOnStartup, input.perWindowLayout, input.focusFollowsMouseDelayMs, input.focusFollowsMouseMaxScrollAmount, input.focusStealingPrevention, input.xkbRules, input.xkbModel, input.xkbLayout, input.xkbVariant, input.xkbOptions, input.layoutToggleShortcut, input.composeKey, input.repeatRate, input.repeatDelayMs, input.mouse.accelSpeed, input.mouse.accelProfile, input.mouse.scrollFactor, input.mouse.naturalScroll, input.touchpad.accelSpeed, input.touchpad.accelProfile, input.touchpad.scrollFactor, input.touchpad.naturalScroll, input.trackpoint.accelSpeed, input.trackpoint.accelProfile, input.trackpoint.scrollFactor, input.trackpoint.naturalScroll, input.mouse.scrollMethod, input.mouse.leftHanded, input.mouse.middleEmulation, input.touchpad.scrollMethod, input.touchpad.leftHanded, input.touchpad.middleEmulation, input.mouse.scrollButton, input.mouse.scrollButtonLock, input.trackpoint.scrollButton, input.trackpoint.scrollButtonLock, input.touchpad.tapToClick, input.touchpad.tapAndDrag, input.touchpad.tapDragLock, input.touchpad.disableWhileTyping, input.touchpad.tapButtonMap, input.touchpad.clickMethod, input.touchpad.sendEventsMode, input.tablet.outputName, input.tablet.leftHanded, input.tablet.relativeMode, input.tablet.rotationDegrees, input.tablet.calibrationMatrix, input.tablet.regionX, input.tablet.regionY, input.tablet.regionW, input.tablet.regionH, input.tablet.pressureMin, input.tablet.pressureMax, input.tablet.pressureGamma, input.touch.outputName, input.touch.calibrationMatrix, input.devices, cursor.theme, cursor.size, cursor.hideAfterInactiveMs, cursor.hideWhenTyping, cursor.shakeToFind, cursor.hardwarePolicy, binds, switches, layerRules, outputs, displayProfiles, useDefaultBinds, configWatchReload, activeDisplayProfile, gestures.swipe3Horizontal, gestures.swipe3Vertical, gestures.swipe4Horizontal, gestures.swipe4Vertical, gestures.swipeDistancePx, gestures.pinchThreshold, gestures.invertHorizontal, gestures.invertVertical, gestures.dndEdgeWorkspaceSwitch, gestures.dndEdgeDelayMs, gestures.hotCornerDelayMs, gestures.hotCornerCooldownMs, gestures.hotCornerBarrierPx, gestures.bindings, gestures.hotCorners.topLeft, gestures.hotCorners.topRight, gestures.hotCorners.bottomLeft, gestures.hotCorners.bottomRight, gestures.screenEdges.top, gestures.screenEdges.bottom, gestures.screenEdges.left, gestures.screenEdges.right, xwayland.enabled, xwayland.scaleMode, session.lockCommand, session.lockBeforeSleep, session.idleLockTimeoutSec, session.idleDpmsTimeoutSec, startup.execOnce, startup.execOnReload, startup.xdgAutostart, startup.environment, privacy.screencastBlockAppIds, render.primaryGpu, render.directScanout, render.explicitSync, render.vfrIdle, effects.blurEnabled, effects.analyticShadows, effects.wobblyEnabled, effects.blurRadiusPx, effects.blurStrength, effects.blurNoise, effects.blurBrightness, effects.blurContrast, effects.blurSaturation, effects.wobblyStiffness, effects.wobblyDrag, effects.layoutTransitionMs, effects.workspaceSwitchMs, effects.windowAnimMs, display.vrr, display.allowTearing, display.hdr, display.sdrBrightnessNits, display.newOutputFallback.placement, display.newOutputFallback.scale, display.newOutputFallback.transform, display.newOutputFallback.vrr, display.newOutputFallback.hdr, accessibility.zoom, accessibility.zoomStep, accessibility.zoomTracking, accessibility.followPointer, accessibility.invertColors, accessibility.grayscale, accessibility.reducedMotion, plugins.enabled, plugins.paths, plugins.disabled, plugins.timeoutMs, plugins.memoryCapMiB, workspaces.mode, workspaces.dynamic, workspaces.wrap, workspaces.count, workspaces.names, appearance.fixedWidthFont, appearance.fixedWidthFontSize, appearance.iconTheme, appearance.subpixelRendering, appearance.fontHinting, appearance.portalColorScheme | The sections and the name of the setting. |

Result: object. The setting. A setting with no value has null.

| Field | Value | Description |
| --- | --- | --- |
| `value` | any value | The value that the configuration gives. A change by another function is not in it, such as accessibility.setZoom. |
| `default` | any value | The value without this setting. It can depend on other settings: a border pack gives the default border. |
| `saved` | boolean | The file has a good value for this setting, and no temporary value replaces it. |

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | There is no such setting. |

While the session is locked, the call fails.

#### config.set

```text
phosphorctl config set <path> <value> [persist]
```

Changes one setting and applies it. All else in the file stays, and no reload is necessary. Some settings apply at the next start of Phosphor or for the next new output.

| Argument | Value | Description |
| --- | --- | --- |
| `path` | string; one of: decorations.mode, decorations.enabled, decorations.compact, decorations.titleBarHeight, decorations.borderWidth, decorations.inactiveBorderWidth, decorations.cornerRadius, decorations.cornerRadii, decorations.activeTitleColor, decorations.inactiveTitleColor, decorations.activeBorderColor, decorations.inactiveBorderColor, decorations.shadowColor, decorations.shadowEnabled, decorations.themeFollowsPalette, decorations.shadowRadius, decorations.shadowOffsetX, decorations.shadowOffsetY, decorations.leftButtons, decorations.rightButtons, decorations.decorationTheme, decorations.borderPack, decorations.shadowPack, decorations.surfacePackPaths, decorations.themeSearchPaths, decorations.packParameters, windows.titlebarDoubleClick, windows.titlebarMiddleClick, windows.titlebarWheelUp, windows.titlebarWheelDown, windows.floatingPlacement, windows.resizeBorderPx, windows.snapResistancePx, windows.inactiveDimStrength, windows.inactiveDimDurationMs, input.focusPolicy, input.raiseOnClick, input.raiseOnFocus, input.warpMouseToFocus, input.middleClickPaste, input.numlockOnStartup, input.perWindowLayout, input.focusFollowsMouseDelayMs, input.focusFollowsMouseMaxScrollAmount, input.focusStealingPrevention, input.xkbRules, input.xkbModel, input.xkbLayout, input.xkbVariant, input.xkbOptions, input.layoutToggleShortcut, input.composeKey, input.repeatRate, input.repeatDelayMs, input.mouse.accelSpeed, input.mouse.accelProfile, input.mouse.scrollFactor, input.mouse.naturalScroll, input.touchpad.accelSpeed, input.touchpad.accelProfile, input.touchpad.scrollFactor, input.touchpad.naturalScroll, input.trackpoint.accelSpeed, input.trackpoint.accelProfile, input.trackpoint.scrollFactor, input.trackpoint.naturalScroll, input.mouse.scrollMethod, input.mouse.leftHanded, input.mouse.middleEmulation, input.touchpad.scrollMethod, input.touchpad.leftHanded, input.touchpad.middleEmulation, input.mouse.scrollButton, input.mouse.scrollButtonLock, input.trackpoint.scrollButton, input.trackpoint.scrollButtonLock, input.touchpad.tapToClick, input.touchpad.tapAndDrag, input.touchpad.tapDragLock, input.touchpad.disableWhileTyping, input.touchpad.tapButtonMap, input.touchpad.clickMethod, input.touchpad.sendEventsMode, input.tablet.outputName, input.tablet.leftHanded, input.tablet.relativeMode, input.tablet.rotationDegrees, input.tablet.calibrationMatrix, input.tablet.regionX, input.tablet.regionY, input.tablet.regionW, input.tablet.regionH, input.tablet.pressureMin, input.tablet.pressureMax, input.tablet.pressureGamma, input.touch.outputName, input.touch.calibrationMatrix, input.devices, cursor.theme, cursor.size, cursor.hideAfterInactiveMs, cursor.hideWhenTyping, cursor.shakeToFind, cursor.hardwarePolicy, binds, switches, layerRules, outputs, displayProfiles, useDefaultBinds, configWatchReload, activeDisplayProfile, gestures.swipe3Horizontal, gestures.swipe3Vertical, gestures.swipe4Horizontal, gestures.swipe4Vertical, gestures.swipeDistancePx, gestures.pinchThreshold, gestures.invertHorizontal, gestures.invertVertical, gestures.dndEdgeWorkspaceSwitch, gestures.dndEdgeDelayMs, gestures.hotCornerDelayMs, gestures.hotCornerCooldownMs, gestures.hotCornerBarrierPx, gestures.bindings, gestures.hotCorners.topLeft, gestures.hotCorners.topRight, gestures.hotCorners.bottomLeft, gestures.hotCorners.bottomRight, gestures.screenEdges.top, gestures.screenEdges.bottom, gestures.screenEdges.left, gestures.screenEdges.right, xwayland.enabled, xwayland.scaleMode, session.lockCommand, session.lockBeforeSleep, session.idleLockTimeoutSec, session.idleDpmsTimeoutSec, startup.execOnce, startup.execOnReload, startup.xdgAutostart, startup.environment, privacy.screencastBlockAppIds, render.primaryGpu, render.directScanout, render.explicitSync, render.vfrIdle, effects.blurEnabled, effects.analyticShadows, effects.wobblyEnabled, effects.blurRadiusPx, effects.blurStrength, effects.blurNoise, effects.blurBrightness, effects.blurContrast, effects.blurSaturation, effects.wobblyStiffness, effects.wobblyDrag, effects.layoutTransitionMs, effects.workspaceSwitchMs, effects.windowAnimMs, display.vrr, display.allowTearing, display.hdr, display.sdrBrightnessNits, display.newOutputFallback.placement, display.newOutputFallback.scale, display.newOutputFallback.transform, display.newOutputFallback.vrr, display.newOutputFallback.hdr, accessibility.zoom, accessibility.zoomStep, accessibility.zoomTracking, accessibility.followPointer, accessibility.invertColors, accessibility.grayscale, accessibility.reducedMotion, plugins.enabled, plugins.paths, plugins.disabled, plugins.timeoutMs, plugins.memoryCapMiB, workspaces.mode, workspaces.dynamic, workspaces.wrap, workspaces.count, workspaces.names, appearance.fixedWidthFont, appearance.fixedWidthFontSize, appearance.iconTheme, appearance.subpixelRendering, appearance.fontHinting, appearance.portalColorScheme | The sections and the name of the setting. |
| `value` | any value | The value. A list is one value. |
| `persist` | boolean; default true | Save the value. False: it ends at the next reload that finds no syntax mistake. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | There is no such setting, or the value is not possible. |
| `INVALID_CONFIG` | The configuration file has a mistake that Phosphor cannot write over. |
| `WRITE_FAILED` | The file was not written, for example because another program uses it now. |

The value is saved. While the session is locked, the call fails.

#### config.unset

```text
phosphorctl config unset <path> [persist]
```

Goes back to the default of one setting and applies it.

| Argument | Value | Description |
| --- | --- | --- |
| `path` | string; one of: decorations.mode, decorations.enabled, decorations.compact, decorations.titleBarHeight, decorations.borderWidth, decorations.inactiveBorderWidth, decorations.cornerRadius, decorations.cornerRadii, decorations.activeTitleColor, decorations.inactiveTitleColor, decorations.activeBorderColor, decorations.inactiveBorderColor, decorations.shadowColor, decorations.shadowEnabled, decorations.themeFollowsPalette, decorations.shadowRadius, decorations.shadowOffsetX, decorations.shadowOffsetY, decorations.leftButtons, decorations.rightButtons, decorations.decorationTheme, decorations.borderPack, decorations.shadowPack, decorations.surfacePackPaths, decorations.themeSearchPaths, decorations.packParameters, windows.titlebarDoubleClick, windows.titlebarMiddleClick, windows.titlebarWheelUp, windows.titlebarWheelDown, windows.floatingPlacement, windows.resizeBorderPx, windows.snapResistancePx, windows.inactiveDimStrength, windows.inactiveDimDurationMs, input.focusPolicy, input.raiseOnClick, input.raiseOnFocus, input.warpMouseToFocus, input.middleClickPaste, input.numlockOnStartup, input.perWindowLayout, input.focusFollowsMouseDelayMs, input.focusFollowsMouseMaxScrollAmount, input.focusStealingPrevention, input.xkbRules, input.xkbModel, input.xkbLayout, input.xkbVariant, input.xkbOptions, input.layoutToggleShortcut, input.composeKey, input.repeatRate, input.repeatDelayMs, input.mouse.accelSpeed, input.mouse.accelProfile, input.mouse.scrollFactor, input.mouse.naturalScroll, input.touchpad.accelSpeed, input.touchpad.accelProfile, input.touchpad.scrollFactor, input.touchpad.naturalScroll, input.trackpoint.accelSpeed, input.trackpoint.accelProfile, input.trackpoint.scrollFactor, input.trackpoint.naturalScroll, input.mouse.scrollMethod, input.mouse.leftHanded, input.mouse.middleEmulation, input.touchpad.scrollMethod, input.touchpad.leftHanded, input.touchpad.middleEmulation, input.mouse.scrollButton, input.mouse.scrollButtonLock, input.trackpoint.scrollButton, input.trackpoint.scrollButtonLock, input.touchpad.tapToClick, input.touchpad.tapAndDrag, input.touchpad.tapDragLock, input.touchpad.disableWhileTyping, input.touchpad.tapButtonMap, input.touchpad.clickMethod, input.touchpad.sendEventsMode, input.tablet.outputName, input.tablet.leftHanded, input.tablet.relativeMode, input.tablet.rotationDegrees, input.tablet.calibrationMatrix, input.tablet.regionX, input.tablet.regionY, input.tablet.regionW, input.tablet.regionH, input.tablet.pressureMin, input.tablet.pressureMax, input.tablet.pressureGamma, input.touch.outputName, input.touch.calibrationMatrix, input.devices, cursor.theme, cursor.size, cursor.hideAfterInactiveMs, cursor.hideWhenTyping, cursor.shakeToFind, cursor.hardwarePolicy, binds, switches, layerRules, outputs, displayProfiles, useDefaultBinds, configWatchReload, activeDisplayProfile, gestures.swipe3Horizontal, gestures.swipe3Vertical, gestures.swipe4Horizontal, gestures.swipe4Vertical, gestures.swipeDistancePx, gestures.pinchThreshold, gestures.invertHorizontal, gestures.invertVertical, gestures.dndEdgeWorkspaceSwitch, gestures.dndEdgeDelayMs, gestures.hotCornerDelayMs, gestures.hotCornerCooldownMs, gestures.hotCornerBarrierPx, gestures.bindings, gestures.hotCorners.topLeft, gestures.hotCorners.topRight, gestures.hotCorners.bottomLeft, gestures.hotCorners.bottomRight, gestures.screenEdges.top, gestures.screenEdges.bottom, gestures.screenEdges.left, gestures.screenEdges.right, xwayland.enabled, xwayland.scaleMode, session.lockCommand, session.lockBeforeSleep, session.idleLockTimeoutSec, session.idleDpmsTimeoutSec, startup.execOnce, startup.execOnReload, startup.xdgAutostart, startup.environment, privacy.screencastBlockAppIds, render.primaryGpu, render.directScanout, render.explicitSync, render.vfrIdle, effects.blurEnabled, effects.analyticShadows, effects.wobblyEnabled, effects.blurRadiusPx, effects.blurStrength, effects.blurNoise, effects.blurBrightness, effects.blurContrast, effects.blurSaturation, effects.wobblyStiffness, effects.wobblyDrag, effects.layoutTransitionMs, effects.workspaceSwitchMs, effects.windowAnimMs, display.vrr, display.allowTearing, display.hdr, display.sdrBrightnessNits, display.newOutputFallback.placement, display.newOutputFallback.scale, display.newOutputFallback.transform, display.newOutputFallback.vrr, display.newOutputFallback.hdr, accessibility.zoom, accessibility.zoomStep, accessibility.zoomTracking, accessibility.followPointer, accessibility.invertColors, accessibility.grayscale, accessibility.reducedMotion, plugins.enabled, plugins.paths, plugins.disabled, plugins.timeoutMs, plugins.memoryCapMiB, workspaces.mode, workspaces.dynamic, workspaces.wrap, workspaces.count, workspaces.names, appearance.fixedWidthFont, appearance.fixedWidthFontSize, appearance.iconTheme, appearance.subpixelRendering, appearance.fontHinting, appearance.portalColorScheme | The sections and the name of the setting. |
| `persist` | boolean; default true | Take the setting out of the file. False: the value of the file comes back at the next reload that finds no syntax mistake. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | There is no such setting, or the value is not possible. |
| `INVALID_CONFIG` | The configuration file has a mistake that Phosphor cannot write over. |
| `WRITE_FAILED` | The file was not written, for example because another program uses it now. |

The value is saved. While the session is locked, the call fails.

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

Examines a configuration file. Nothing changes. The event reloaded tells that Phosphor read the file of the session again, and the event changed tells most changes by config.set and config.unset. No event tells a change of another file, because Phosphor reads it only for this call.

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

Gives the JSON Schema of the configuration file. No event tells another answer, because it belongs to the version of Phosphor.

Result: object. The JSON Schema.

While the session is locked, the call fails.

#### config.diagnostics

```text
phosphorctl config diagnostics
```

Gives the state of the configuration file and of the renderer. The event reloaded tells that Phosphor read the file again, and changed names the settings with another value. No event tells another change, such as the end of lastError after config.set.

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
| `state` | object | ok is true when the file has no error. usingDefaults is as config.list gives it. |

This is an event. With `--initial`, the state comes from `config.list`.

#### config.changed

```text
phosphorctl subscribe config.changed
```

Settings have another value, after a call or a reload of the configuration.

| Argument | Value | Description |
| --- | --- | --- |
| `paths` | array of string | The paths of the settings. config.get gives the value. |

This is an event. With `--initial`, the state comes from `config.list`.

### desktops

#### desktops.list

```text
phosphorctl desktops list
```

The virtual desktops, in their order.

Result: array. One entry for each desktop.

| Field | Value | Description |
| --- | --- | --- |
| `number` | integer | From 1. |
| `id` | string | Stays when the desktop moves. Empty without IDs. |
| `name` | string | The name. |
| `current` | array | The IDs of the screens that show it. |

The function also works while the session is locked.

#### desktops.activities

```text
phosphorctl desktops activities
```

The activities.

Result: object. The activities of the desktop environment.

| Field | Value | Description |
| --- | --- | --- |
| `available` | boolean | Whether the desktop environment can have activities. |
| `current` | string | The ID of the current activity. |
| `activities` | array | Objects with id, name and icon. |

The function also works while the session is locked.

#### desktops.changed

```text
phosphorctl subscribe desktops.changed
```

The desktops changed, or a screen shows another one.

| Argument | Value | Description |
| --- | --- | --- |
| `change` | object | `revision` grows by one with each event. |

This is an event. With `--initial`, the state comes from `desktops.list`.

#### desktops.activitiesChanged

```text
phosphorctl subscribe desktops.activitiesChanged
```

An activity came or went, or another one is current. A new name or icon alone can send it later, with the next query.

| Argument | Value | Description |
| --- | --- | --- |
| `change` | object | `current` is the ID of the current activity. |

This is an event. With `--initial`, the state comes from `desktops.activities`.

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

Gives the IDs of the shader packs and the motion curves. The event reloaded tells that the packs changed.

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

Gives what the rules and effects do with a window. The event windows.windowStateChanged tells another opacity, scrollFactor, keepAbove, keepBelow or noBorder, and the event reloaded tells that the rules were loaded again. No event tells another one of the other fields alone, because Phosphor has no signal for them.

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

The value is temporary. While the session is locked, the call fails.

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

#### effects.overviewChanged

```text
phosphorctl subscribe effects.overviewChanged
```

The overview opened or closed.

| Argument | Value | Description |
| --- | --- | --- |
| `active` | boolean | True: the overview is open. |

This is an event. With `--initial`, the state comes from `effects.overviewState`.

#### effects.statusChanged

```text
phosphorctl subscribe effects.statusChanged
```

The settings of the animations, the blur, the shadows or the wobbly windows changed.

| Argument | Value | Description |
| --- | --- | --- |
| `status` | object | The state, as effects.status gives it. |

This is an event. With `--initial`, the state comes from `effects.status`.

#### effects.reloaded

```text
phosphorctl subscribe effects.reloaded
```

The window rules were loaded again, or the effect packs changed.

| Argument | Value | Description |
| --- | --- | --- |
| `status` | object | The state, as effects.status gives it. |

This is an event. With `--initial`, the state comes from `effects.status`.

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
| `settings` | object | The settings that count for the device, with their names in the configuration. An entry of input.devices wins over the settings of the type. |

The function also works while the session is locked.

#### input.cursorThemes

```text
phosphorctl input cursorThemes
```

Gives the names of the installed cursor themes. No event tells another answer, because Phosphor reads the folders only for this call.

Result: array of string. The names.

The function also works while the session is locked.

#### input.status

```text
phosphorctl input status
```

Gives the state of the keyboard, the pointer, the cursor and touch screens.

Result: object. The state.

| Field | Value | Description |
| --- | --- | --- |
| `layoutIndex` | integer | The active keyboard layout, from 0. |
| `layoutCount` | integer | The number of keyboard layouts. |
| `layoutName` | string | The name of the active keyboard layout. |
| `layouts` | array | The names of all keyboard layouts, in index order. |
| `pointerX` | number in px | The place of the pointer. |
| `pointerY` | number in px | The place of the pointer. |
| `cursorTheme` | string |  |
| `cursorSize` | integer in px |  |
| `cursorHiddenByTyping` | boolean |  |
| `cursorHiddenByInactivity` | boolean |  |
| `cursorHardwarePolicy` | string | auto or software. |
| `middleClickPaste` | boolean | The middle button pastes the selection. |
| `focusStealingPrevention` | string | none, low, medium, high or extreme. |
| `hasTouch` | boolean | True when a touch screen or virtual touch device is active. |
| `touchDeviceCount` | integer | The number of connected touch devices. |
| `activeTouchPoints` | integer | The number of active touch points. |
| `touch` | object | outputName, hasCalibrationMatrix and calibrationMatrix (when set) of input.touch. |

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

#### input.nextLayout

```text
phosphorctl input nextLayout
```

Changes to the next keyboard layout. After the last one comes the first.

Result: object. What happened.

| Field | Value | Description |
| --- | --- | --- |
| `changed` | boolean | False: there is only one layout. |

The value is temporary. The function also works while the session is locked.

#### input.previousLayout

```text
phosphorctl input previousLayout
```

Changes to the keyboard layout before. Before the first one comes the last.

Result: object. What happened.

| Field | Value | Description |
| --- | --- | --- |
| `changed` | boolean | False: there is only one layout. |

The value is temporary. The function also works while the session is locked.

#### input.layoutChanged

```text
phosphorctl subscribe input.layoutChanged
```

Another keyboard layout is active: after a call, a key binding, a key of the layout, or a change to a window with a layout of its own.

| Argument | Value | Description |
| --- | --- | --- |
| `layout` | object | index and name of the layout. |

This is an event. With `--initial`, the state comes from `input.status`.

#### input.statusChanged

```text
phosphorctl subscribe input.statusChanged
```

A setting or touch state in input.status changed. This covers keyboard layouts, cursor theme, size, hardware policy, middleClickPaste, focusStealingPrevention, touch, hasTouch and touchDeviceCount. The other fields give no event.

| Argument | Value | Description |
| --- | --- | --- |
| `status` | object | The state, as input.status gives it. |

This is an event. With `--initial`, the state comes from `input.status`.

#### input.deviceAdded

```text
phosphorctl subscribe input.deviceAdded
```

An input device came.

| Argument | Value | Description |
| --- | --- | --- |
| `device` | object | The device, as input.devices gives it. |

This is an event. With `--initial`, the state comes from `input.devices`.

#### input.deviceRemoved

```text
phosphorctl subscribe input.deviceRemoved
```

An input device went away.

| Argument | Value | Description |
| --- | --- | --- |
| `device` | object | id (the sysname that the device had) and name. |

This is an event. With `--initial`, the state comes from `input.devices`.

### layouts

#### layouts.list

```text
phosphorctl layouts list [kind]
```

The layouts, in the order for the user.

| Argument | Value | Description |
| --- | --- | --- |
| `kind` | string; one of: , zones, template, algorithm; optional | Empty is each kind. |

Result: array. One entry for each layout, with what a preview needs. An algorithm has more members, which tell what it supports.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID for each argument `layout` or `template`. |
| `kind` | string | `zones`, `template` or `algorithm`. |
| `name` | string | The name. |
| `description` | string | Only when it has one. |
| `zones` | array | The preview: x, y, width and height from 0 to 1, and `zoneNumber`. |
| `hidden` | boolean | Whether the layout picker leaves it out. |
| `autoAssign` | boolean | Whether new windows go to an empty zone. |
| `aspectRatio` | string | The class of the screens that it is for. |
| `isSystem` | boolean | Whether it comes with the program. |

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | There is no such kind. |

The function also works while the session is locked.

#### layouts.get

```text
phosphorctl layouts get <id>
```

One layout with everything that its file has. For an algorithm, it is the preview with the saved settings. The event changed has the ID of a layout that changed. For an algorithm, another number of windows in the settings brings the event settings.changed.

| Argument | Value | Description |
| --- | --- | --- |
| `id` | string | The ID. |

Result: object. The members of the layout, and `kind`.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID. |
| `kind` | string | `zones`, `template` or `algorithm`. |
| `name` | string | The name. |

| Error | Meaning |
| --- | --- |
| `NO_LAYOUT` | There is no such layout. |

The function also works while the session is locked.

#### layouts.save

```text
phosphorctl layouts save <layout>
```

Replaces the layout with the same ID, or makes a new one. Of an algorithm, only the gaps, `overlayDisplayMode` and the allowed screens, desktops and activities can change.

| Argument | Value | Description |
| --- | --- | --- |
| `layout` | object | All of the layout, as `get` gives it. Without an `id`, it is a new one with zones, or a template with the `kind` `template`. A member that is left out gets its default. Of a layout with zones, `description`, `showZoneNumbers`, `defaultOrder`, `minAspectRatio`, `maxAspectRatio`, `hiddenFromSelector` and `autoAssign` stay. Of an algorithm, leave out `zones`: it is a preview, and an old one is `READ_ONLY`. A zone with the ID of a zone in another layout gets a new ID. |

Result: object. The layout, as from `get`.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID. |
| `kind` | string | `zones`, `template` or `algorithm`. |
| `name` | string | The name. |

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | The layout is wrong, or no layout has the ID. The detail has the place in `path`, for example `zones[1].name`. No change was made. |
| `READ_ONLY` | A client cannot change this member of an algorithm. The detail has its name in `path`. |
| `WRITE_FAILED` | The file was not written. No change was made. |

The value is saved. While the session is locked, the call fails.

#### layouts.setFlags

```text
phosphorctl layouts setFlags <id> <flags>
```

Changes the switches of a layout, all of the given ones or none. `aspectRatio` of a layout of the program makes a file of the user.

| Argument | Value | Description |
| --- | --- | --- |
| `id` | string | The ID. |
| `flags` | object | `hidden` and `autoAssign` as a bool, and `aspectRatio` as `any`, `standard`, `ultrawide`, `super-ultrawide` or `portrait`. An algorithm has only `hidden`, and a template has none. |

Result: object. The entry of the layout in `list`.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID. |
| `hidden` | boolean | Whether the layout picker leaves it out. |
| `autoAssign` | boolean | Whether new windows go to an empty zone. |
| `aspectRatio` | string | The class of the screens that it is for. |

| Error | Meaning |
| --- | --- |
| `NO_LAYOUT` | There is no such layout. |
| `INVALID_ARG` | A switch is wrong. The detail has its name in `path`. No change was made. |
| `WRITE_FAILED` | The file was not written. No change was made. |

The value is saved. While the session is locked, the call fails.

#### layouts.duplicate

```text
phosphorctl layouts duplicate <id>
```

Makes a copy, which each screen, desktop and activity can use.

| Argument | Value | Description |
| --- | --- | --- |
| `id` | string | The ID. |

Result: object. The copy, as from `get`.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID. |
| `kind` | string | `zones`, `template` or `algorithm`. |
| `name` | string | The name. |

| Error | Meaning |
| --- | --- |
| `NO_LAYOUT` | There is no such layout. |
| `READ_ONLY` | It is an algorithm. |
| `WRITE_FAILED` | The file was not written. No change was made. |

The value is saved. While the session is locked, the call fails.

#### layouts.remove

```text
phosphorctl layouts remove <id>
```

Deletes the file of the user. A changed layout of the program is then as the program has it.

| Argument | Value | Description |
| --- | --- | --- |
| `id` | string | The ID. |

Result: any value. Nothing.

| Error | Meaning |
| --- | --- |
| `NO_LAYOUT` | There is no such layout. |
| `READ_ONLY` | The program owns it, and it has no file of the user. |
| `WRITE_FAILED` | The file was not written. No change was made. |

The value is saved. While the session is locked, the call fails.

#### layouts.importFile

```text
phosphorctl layouts importFile <path>
```

Makes a layout or a template from a file. It gets a new ID when the ID is in use, and a template always does. A layout is then for each screen, desktop and activity, and it is not hidden. A long name is cut. A wrong value that the format of the file allows is repaired or left out, as with each layout file.

| Argument | Value | Description |
| --- | --- | --- |
| `path` | string | The absolute path. |

Result: object. The layout, as from `get`.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID. |
| `kind` | string | `zones`, `template` or `algorithm`. |
| `name` | string | The name. |

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | The path is not absolute. |
| `FILE_ERROR` | The file cannot be read, or it does not have the format of a layout. |
| `WRITE_FAILED` | The file was not written. No change was made. |

The value is saved. While the session is locked, the call fails.

#### layouts.exportFile

```text
phosphorctl layouts exportFile <id> <path>
```

Writes a layout or a template to a file, and replaces one that is there.

| Argument | Value | Description |
| --- | --- | --- |
| `id` | string | The ID. |
| `path` | string | The absolute path. |

Result: any value. Nothing.

| Error | Meaning |
| --- | --- |
| `NO_LAYOUT` | There is no such layout. |
| `INVALID_ARG` | The path is not absolute, or it is an algorithm. |
| `FILE_ERROR` | The file was not written. |

While the session is locked, the call fails.

#### layouts.edit

```text
phosphorctl layouts edit [id] [screen] [kind]
```

Starts the layout editor of the host. A host with the capability `editor` has one.

| Argument | Value | Description |
| --- | --- | --- |
| `id` | string; optional | The layout to open. Empty opens the editor as it is. |
| `screen` | string; optional | The screen to edit for. The editor of a template does not use it. |
| `kind` | string; one of: , zones, template, algorithm; optional | The kind of the layout. `template` without an ID opens a new template, and the other kinds need an ID. |

Result: any value. Nothing.

| Error | Meaning |
| --- | --- |
| `NO_LAYOUT` | There is no such layout. |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |
| `INVALID_ARG` | The kind is wrong. |
| `NO_EDITOR` | The host has no editor, or it did not start. |

While the session is locked, the call fails.

#### layouts.changed

```text
phosphorctl subscribe layouts.changed
```

Layouts came, went or changed, or the preview in the summary of an algorithm did. A new order alone sends no event.

| Argument | Value | Description |
| --- | --- | --- |
| `change` | object | `revision` grows by one with each event. `changed` and `removed` have IDs. |

This is an event. With `--initial`, the state comes from `layouts.list`.

### modes

#### modes.list

```text
phosphorctl modes list
```

Loaded placement mode descriptors, fallback mode ID, advertised host capabilities, and rejected plugin diagnostics.

Result: object. Loaded placement modes and host discovery diagnostics.

| Field | Value | Description |
| --- | --- | --- |
| `modes` | array | Loaded placement mode descriptors ordered by (order, id). |
| `fallbackModeId` | string | Canonical ID of the fallback mode, or empty when none. |
| `hostCapabilities` | array | Host capabilities advertised to mode plugins. |
| `rejectedPlugins` | array; not in a reduced answer | Diagnostics for skipped plugin files. The host omits this field while locked. |

While the session is locked, the function does less.

#### modes.state

```text
phosphorctl modes state [screen] [modeId]
```

Runtime state, presets, and overview actions of a placement mode on a screen.

| Argument | Value | Description |
| --- | --- | --- |
| `screen` | string; optional | The screen ID. Empty uses the focused screen. |
| `modeId` | string; optional | Canonical mode ID. Empty uses the screen's active mode. |

Result: object. Mode state snapshot for the screen.

| Field | Value | Description |
| --- | --- | --- |
| `modeId` | string | Canonical mode ID, or empty when modeless. |
| `screen` | string | Resolved effective screen ID. |
| `active` | boolean | Whether this mode currently owns the screen. |
| `enabled` | boolean | Whether this mode's global switch is on. |
| `state` | object | Structured engine state from queryModeState(). |
| `presets` | array | Available presets for the screen. |
| `overviewActions` | array | Overview actions declared by the mode. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |
| `INVALID_ARG` | An argument is invalid. The detail names the argument. |
| `MODE_UNAVAILABLE` | The requested placement mode is not loaded or is disabled. |

The function also works while the session is locked.

#### modes.invoke

```text
phosphorctl modes invoke <actionId> [params] [modeId] [screen]
```

Invoke a named action on a placement mode engine.

| Argument | Value | Description |
| --- | --- | --- |
| `actionId` | string | The mode action identifier to invoke. |
| `params` | object; optional | Optional JSON object of action parameters. |
| `modeId` | string; optional | Canonical mode ID. Empty uses the screen's active mode. |
| `screen` | string; optional | The screen ID. Empty uses the focused screen. |

Result: object. Structured action result.

| Field | Value | Description |
| --- | --- | --- |
| `modeId` | string | Canonical mode ID that handled the action. |
| `actionId` | string | Invoked action identifier. |
| `screen` | string | Resolved effective screen ID, or empty. |
| `handled` | boolean | True when the mode engine handled the action. |
| `result` | object | Raw result payload returned by invokeModeAction(). |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |
| `INVALID_ARG` | An argument is invalid. The detail names the argument. |
| `MODE_UNAVAILABLE` | The requested placement mode is not loaded or is disabled. |
| `REFUSED` | The engine refuses the action. The detail holds `reason` when set. |
| `WRONG_MODE` | The target placement mode is not active on the screen. |
| `NO_WINDOW` | No target window exists for the action. |
| `NOT_SUPPORTED` | The target placement mode does not handle the action. |

While the session is locked, the call fails.

#### modes.setScreenMode

```text
phosphorctl modes setScreenMode <screen> <modeId> [desktop] [activity] [sessionOnly]
```

Assign a screen context to any loaded placement mode by canonical mode ID.

| Argument | Value | Description |
| --- | --- | --- |
| `screen` | string | The screen ID. Empty uses the focused screen. |
| `modeId` | string | Canonical mode ID of a loaded placement mode. |
| `desktop` | integer; at least 0; optional | Virtual desktop number. 0 uses the screen's current desktop. |
| `activity` | string; optional | Activity ID. Empty applies to all activities. |
| `sessionOnly` | boolean; optional | Keep the mode switch in memory for this session only. |

Result: object. Applied mode assignment summary.

| Field | Value | Description |
| --- | --- | --- |
| `screen` | string | Resolved effective screen ID. |
| `desktop` | integer | Resolved virtual desktop number. |
| `activity` | string | Assigned activity ID, or empty when applied to all activities. |
| `modeId` | string | Assigned canonical mode ID. |
| `activeModeId` | string | Live active mode ID on the screen after applying. |
| `sessionOnly` | boolean | Whether the assignment was session-only. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |
| `INVALID_ARG` | An argument is invalid. The detail names the argument. |
| `MODE_UNAVAILABLE` | The requested placement mode is not loaded or is disabled. |
| `REFUSED` | The engine refuses the action. The detail holds `reason` when set. |
| `UNAVAILABLE` | Required placement assignment services are unavailable. |
| `WRITE_FAILED` | The assignment file could not be written. |

While the session is locked, the call fails.

#### modes.changed

```text
phosphorctl subscribe modes.changed
```

The loaded mode registry, mode enablement, or active screen membership changed.

| Argument | Value | Description |
| --- | --- | --- |
| `change` | object | `revision` grows by one with each event. |

This is an event. With `--initial`, the state comes from `modes.list`.

#### modes.stateChanged

```text
phosphorctl subscribe modes.stateChanged
```

A screen's active placement mode or mode state changed.

| Argument | Value | Description |
| --- | --- | --- |
| `change` | object | `screen` is the screen ID and `modeId` is its active mode. |

This is an event. With `--initial`, the state comes from `modes.state`.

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
| `modes` | array | Each mode with width, height, refreshMilliHz, preferred and custom. outputs.addCustomMode adds a custom one. |
| `scale` | number |  |
| `wlScale` | integer | The scale for apps that take only whole numbers. |
| `transform` | string | The rotation, as outputs.setTransform takes it. |
| `enabled` | boolean | The output is on. |
| `fullscreen` | boolean | A fullscreen window covers the output. |
| `powered` | boolean | The output shows a picture. False: it is off, or a command or the idle time made it dark. |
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
phosphorctl outputs setMode <output> <width> <height> [refreshMilliHz]
```

Sets the size and the refresh rate of an output.

| Argument | Value | Description |
| --- | --- | --- |
| `output` | string | The name of an output, such as DP-1, or its ID. |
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
phosphorctl outputs setScale <output> <scale>
```

Sets the scale of an output.

| Argument | Value | Description |
| --- | --- | --- |
| `output` | string | The name of an output, such as DP-1, or its ID. |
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
phosphorctl outputs setTransform <output> <transform>
```

Turns or mirrors the picture of an output.

| Argument | Value | Description |
| --- | --- | --- |
| `output` | string | The name of an output, such as DP-1, or its ID. |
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
phosphorctl outputs setPosition <output> <x> <y>
```

Moves an output in the layout of all outputs.

| Argument | Value | Description |
| --- | --- | --- |
| `output` | string | The name of an output, such as DP-1, or its ID. |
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
phosphorctl outputs setEnabled <output> <enabled>
```

Turns an output on or off. Its windows go to another output. outputs.setPower only makes it dark.

| Argument | Value | Description |
| --- | --- | --- |
| `output` | string | The name of an output, such as DP-1, or its ID. |
| `enabled` | boolean | True turns it on. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `NOT_SUPPORTED` | The hardware refused the change, or no other output is on. |
| `UNAVAILABLE` | Another virtual terminal is active, so the outputs cannot change. |

The value is temporary. While the session is locked, the call fails.

#### outputs.setHdr

```text
phosphorctl outputs setHdr <output> <enabled>
```

Turns HDR on or off.

| Argument | Value | Description |
| --- | --- | --- |
| `output` | string | The name of an output, such as DP-1, or its ID. |
| `enabled` | boolean | True turns it on. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `NOT_SUPPORTED` | The output has no HDR, or the change failed. |

The value is temporary. While the session is locked, the call fails.

#### outputs.setSdrBrightness

```text
phosphorctl outputs setSdrBrightness <output> <nits>
```

Sets the brightness of normal content in HDR.

| Argument | Value | Description |
| --- | --- | --- |
| `output` | string | The name of an output, such as DP-1, or its ID. |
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
phosphorctl outputs setPrimary <output>
```

Makes an output the primary one.

| Argument | Value | Description |
| --- | --- | --- |
| `output` | string | The name of an output, such as DP-1, or its ID. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `NOT_SUPPORTED` | The output cannot be the primary one. |

The value is temporary. While the session is locked, the call fails.

#### outputs.setMirror

```text
phosphorctl outputs setMirror <output> <sourceOutput>
```

Shows the picture of another output on an output.

| Argument | Value | Description |
| --- | --- | --- |
| `output` | string | The name of an output, such as DP-1, or its ID. |
| `sourceOutput` | string | The name of the other output. An empty name ends the mirror. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `NOT_SUPPORTED` | The other output cannot be the source. |

The value is temporary. While the session is locked, the call fails.

#### outputs.setVrr

```text
phosphorctl outputs setVrr <output> <mode>
```

Sets when one output changes its refresh rate (VRR).

| Argument | Value | Description |
| --- | --- | --- |
| `output` | string | The name of an output, such as DP-1, or its ID. |
| `mode` | string; one of: inherit, off, fullscreen, on, on-demand | off is never, on is always, fullscreen and on-demand only while a fullscreen window shows. inherit takes the setting display.vrr. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `INVALID_ARG` | A value is not possible. |
| `NOT_SUPPORTED` | The change failed. |

The value is temporary. While the session is locked, the call fails.

#### outputs.setDirectScanout

```text
phosphorctl outputs setDirectScanout <output> <mode>
```

Sets if a fullscreen window can go to one output directly.

| Argument | Value | Description |
| --- | --- | --- |
| `output` | string | The name of an output, such as DP-1, or its ID. |
| `mode` | string; one of: inherit, on, off | inherit takes the value of the configuration. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `INVALID_ARG` | A value is not possible. |
| `NOT_SUPPORTED` | The change failed. |

The value is temporary. While the session is locked, the call fails.

#### outputs.setVfr

```text
phosphorctl outputs setVfr <output> <mode>
```

Sets if one output lets Phosphor draw nothing while nothing changes. Phosphor stops only when each output lets it.

| Argument | Value | Description |
| --- | --- | --- |
| `output` | string | The name of an output, such as DP-1, or its ID. |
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
phosphorctl outputs setColorManagement <output> <hdrMinLuminance> <hdrMaxLuminance> <nightLight>
```

Sets the HDR range and the night light of an output.

| Argument | Value | Description |
| --- | --- | --- |
| `output` | string | The name of an output, such as DP-1, or its ID. |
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
phosphorctl outputs addCustomMode <output> <width> <height> <refreshMilliHz>
```

Adds a mode to an output. outputs.setMode can then use it.

| Argument | Value | Description |
| --- | --- | --- |
| `output` | string | The name of an output, such as DP-1, or its ID. |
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

#### outputs.removeCustomMode

```text
phosphorctl outputs removeCustomMode <output> <width> <height> <refreshMilliHz>
```

Removes a custom mode. One of the configuration file comes back later, for example at a reload.

| Argument | Value | Description |
| --- | --- | --- |
| `output` | string | The name of an output, such as DP-1, or its ID. |
| `width` | integer in px; from 320 to 16384 | The width. |
| `height` | integer in px; from 200 to 16384 | The height. |
| `refreshMilliHz` | integer in mHz; from 1000 to 1000000 | The refresh rate. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `INVALID_ARG` | A value is not possible. |
| `NOT_SUPPORTED` | The output has no such mode, uses it or can go back to it, or its monitor reports it. |

The value is temporary. While the session is locked, the call fails.

#### outputs.setPower

```text
phosphorctl outputs setPower <on> [output] [wake]
```

Makes outputs dark, or turns them on again. The windows stay on them. An output that cannot sleep shows black, and its backlight stays on. When the last output with a picture goes away, the dark ones come on.

| Argument | Value | Description |
| --- | --- | --- |
| `on` | boolean | True turns them on. |
| `output` | string; default "" | The name of an output, such as DP-1, or its ID. Empty: all outputs. |
| `wake` | boolean; default true | True: the next key press, click or movement turns them on. False: input does not, but another command or the end of a sleep does. While the session is locked, input always turns them on. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |
| `NOT_SUPPORTED` | The output is off, or the hardware refused. |

The value is temporary. The function also works while the session is locked.

#### outputs.layers

```text
phosphorctl outputs layers [output]
```

Gives each surface of a panel, a wallpaper or another part of the shell. The event outputChanged tells that they leave other space for the windows. No event tells another change, because Phosphor has no signal for these surfaces.

| Argument | Value | Description |
| --- | --- | --- |
| `output` | string; default "" | The name of an output, such as DP-1, or its ID. Empty: all outputs. |

Result: array. The surfaces.

| Field | Value | Description |
| --- | --- | --- |
| `output` | string | The name of the output. |
| `layer` | string | background, bottom, top or overlay. |
| `namespace` | string | The name that the program gives the surface. |
| `geometry` | object | x, y, width and height, relative to the output. |
| `exclusiveZone` | integer in px | The space that windows leave free. -1: the surface ignores the space of others. |
| `keyboard` | string | none, exclusive or on-demand. |

| Error | Meaning |
| --- | --- |
| `NO_OUTPUT` | There is no such output. |

The function also works while the session is locked.

#### outputs.configure

```text
phosphorctl outputs configure <changes> [test] [persist] [revertAfter]
```

Changes several outputs in one step. All changes apply, or none. The old state comes back unless outputs.confirm comes in time, also when the caller is gone. What the user changed since then stays. A second call starts the time again.

| Argument | Value | Description |
| --- | --- | --- |
| `changes` | array | A list of objects. output is the name or the ID. The other members are optional. enabled and hdr are true or false, and primary can only be true. mode has width, height and refreshMilliHz, which is 60000 without a value. position has x and y, and ends a mirror. mirror is the name of the output to show, or empty. transform is as in outputs.setTransform, and vrr as in outputs.setVrr. scale and sdrBrightness are numbers. |
| `test` | boolean; default false | True checks the changes and applies nothing. |
| `persist` | boolean; default false | True keeps the changes for this set of monitors after outputs.confirm. A value of the configuration file still wins at the next start. |
| `revertAfter` | integer in s; from 0 to 3600; default 15 | The time to confirm. 0: the changes need no confirmation, and one that waits is confirmed too. |

Result: object. What happened.

| Field | Value | Description |
| --- | --- | --- |
| `applied` | boolean | False: it was a test. |
| `revertsInSeconds` | integer in s | The time to confirm. 0: no confirmation is necessary. |

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | A change is not possible, or no output would stay on. The detail has output and field. |
| `NO_OUTPUT` | There is no such output. |
| `NOT_SUPPORTED` | The monitor or the hardware cannot do it, or this session keeps no changes. The detail has output and field if one is the reason. |
| `UNAVAILABLE` | Another virtual terminal is active, so the outputs cannot change. |
| `WRITE_FAILED` | The changes apply, but are not in the file. |

The value is temporary. While the session is locked, the call fails.

#### outputs.confirm

```text
phosphorctl outputs confirm
```

Keeps the changes of outputs.configure or outputs.applyProfile.

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NOTHING_TO_CONFIRM` | No change waits for it. |
| `UNAVAILABLE` | The monitors changed after the call, so the file does not keep the changes. |
| `WRITE_FAILED` | The changes apply, but are not in the file. A display profile goes back instead. |
| `INVALID_CONFIG` | The configuration file has a mistake, so it cannot keep the display profile. |

The value is temporary. While the session is locked, the call fails.

#### outputs.profiles

```text
phosphorctl outputs profiles
```

Gives each display profile of the configuration.

Result: array. The display profiles.

| Field | Value | Description |
| --- | --- | --- |
| `name` | string | The name of the profile. |
| `active` | boolean | The outputs use this profile. |
| `matches` | boolean | Each connected monitor has an entry in the profile, and each entry has its monitor. |

| Error | Meaning |
| --- | --- |
| `UNAVAILABLE` | There is no configuration. |

While the session is locked, the call fails.

#### outputs.applyProfile

```text
phosphorctl outputs applyProfile <name> [revertAfter]
```

Changes the outputs to a display profile in one step. The old state comes back unless outputs.confirm comes in time. The confirmation makes the profile the active one in the configuration file. A second call starts the time again, and a call of outputs.configure takes the place of the profile. config.set with activeDisplayProfile also changes the profile, but it saves at once, the old state does not come back, and its answer does not name the monitors that are not connected.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of the profile. Empty: the outputs of the configuration without a profile. |
| `revertAfter` | integer in s; from 0 to 3600; default 15 | The time to confirm. 0: the profile is saved at once. |

Result: object. What happened.

| Field | Value | Description |
| --- | --- | --- |
| `revertsInSeconds` | integer in s | The time to confirm. 0: no confirmation is necessary. |
| `missing` | array | The monitors of the profile that are not connected. The others have their values. |

| Error | Meaning |
| --- | --- |
| `NO_PROFILE` | There is no profile with this name. |
| `INVALID_ARG` | The profile has no entry for a connected monitor, turns every connected monitor off, or has values that do not work together. Nothing changed. |
| `NOT_SUPPORTED` | The monitor or the hardware cannot do it, or this session uses no configuration file. |
| `UNAVAILABLE` | Another virtual terminal is active, so the outputs cannot change. |
| `INVALID_CONFIG` | Without a time: the configuration file has a mistake. The old state is back. |
| `WRITE_FAILED` | Without a time: the file cannot change. The old state is back. |

The value is saved. While the session is locked, the call fails.

#### outputs.saveProfile

```text
phosphorctl outputs saveProfile <name> [replace]
```

Saves the present state of the connected monitors as a display profile. The profile does not become the active one. outputs.applyProfile does that.

| Argument | Value | Description |
| --- | --- | --- |
| `name` | string | The name of the profile, with 1 to 64 characters. |
| `replace` | boolean; default false | True replaces a profile that has this name. This removes the entries of monitors that are not connected, also those that you wrote. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | The name is not possible, or a profile has it already. |
| `NO_OUTPUT` | There is no such output. |
| `NOT_SUPPORTED` | This session uses no configuration file. |
| `INVALID_CONFIG` | The configuration file has a mistake. It did not change. |
| `WRITE_FAILED` | The file cannot change. |
| `UNAVAILABLE` | There is no configuration, or a change waits for outputs.confirm and this is the active profile. |

The value is saved. While the session is locked, the call fails.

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
| `output` | object | id and name that the output had. |

This is an event. With `--initial`, the state comes from `outputs.list`.

#### outputs.configurationReverted

```text
phosphorctl subscribe outputs.configurationReverted
```

Nobody confirmed the changes of outputs.configure or outputs.applyProfile, so the old state is back.

| Argument | Value | Description |
| --- | --- | --- |
| `state` | object | outputs has the name of each output that changed. |

This is an event. With `--initial`, the state comes from `outputs.list`.

#### outputs.profileChanged

```text
phosphorctl subscribe outputs.profileChanged
```

Another display profile is the active one. This event does not come before the confirmation.

| Argument | Value | Description |
| --- | --- | --- |
| `profile` | object | name is the name of the profile, or empty without a profile. |

This is an event. With `--initial`, the state comes from `outputs.profiles`.

### overlay

#### overlay.show

```text
phosphorctl overlay show [screen]
```

Shows the zones of a screen until hide(). With the setting for it, each monitor shows its zones.

| Argument | Value | Description |
| --- | --- | --- |
| `screen` | string; optional | The ID. Empty is the screen with the focus. |

Result: object. The screen.

| Field | Value | Description |
| --- | --- | --- |
| `screen` | string | Its ID. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |
| `WRONG_MODE` | The screen has no zones, or the user turned snapping off. |
| `REFUSED` | The overlay cannot show there. |

The value is temporary. While the session is locked, the call fails.

#### overlay.hide

```text
phosphorctl overlay hide
```

Hides the zones.

The value is temporary. The function also works while the session is locked.

#### overlay.highlight

```text
phosphorctl overlay highlight <zones>
```

Highlights only these zones where the overlay shows them, in place of the zones of another client. It ends when the connection closes.

| Argument | Value | Description |
| --- | --- | --- |
| `zones` | array of string | The IDs of the zones. An empty list ends the highlight of this client. |

| Error | Meaning |
| --- | --- |
| `NO_ZONE` | No layout has one of the zones. |

The value is temporary. While the session is locked, the call fails.

### placement

#### placement.status

```text
phosphorctl placement status
```

The state of the placement engine and of its host.

Result: object. The state.

| Field | Value | Description |
| --- | --- | --- |
| `running` | boolean | True. |
| `locked` | boolean | The session is locked. |
| `api` | object | `major` and `minor` of this interface. |
| `host` | object | `name` and `version` of the program, for a report. |
| `inProcess` | boolean | The host is the compositor. |
| `capabilities` | array | The optional parts that the host has. |
| `revision` | integer | The one of the last event `windowsChanged`. |
| `tilingEnabled` | boolean | A screen tiles or scrolls now. |
| `managedScreens` | array | The IDs of the screens that tile or scroll. |
| `scrollingEnabled` | boolean | The setting for scrolling is on. |
| `scrollingScreens` | array | The IDs of the screens that scroll. |
| `screens` | array | The IDs of the screens, with the parts of a split monitor. |
| `focusedWindow` | string | The ID of the window with the focus. |
| `modes` | array | Summaries of loaded placement modes in descriptor order. |
| `activeModeByScreen` | object | Active placement mode ID keyed by effective screen ID. |

The function also works while the session is locked.

#### placement.windows

```text
phosphorctl placement windows [filter]
```

The windows that the engine places, the free ones on a desktop with zones, and the ones that wait for a monitor that is off.

| Argument | Value | Description |
| --- | --- | --- |
| `filter` | object; optional | `screen` is an ID, and empty for the screen with the focus. `desktop` is a number, and 0 for the one that the screen shows. Without a member, the list has every one. |

Result: array. One entry for each window.

| Field | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID for each argument `windowId`. |
| `appId` | string | The ID of the app. |
| `desktopFile` | string | The name of the desktop file of the app. |
| `title` | string; not in a reduced answer | The title. An event while the session is locked has an empty one. |
| `screen` | string | The ID of its screen. With the state `waiting`, the ID of a monitor that is off. |
| `desktop` | integer | The number of its desktop, from 1. 0 is every desktop. |
| `desktops` | array | Only for a window on some of the desktops: all of their numbers. |
| `state` | string | `snapped`, `tiled`, `floating`, `free` for a window in no zone, or `waiting` on a monitor that is off. |
| `zones` | array | The IDs of its zones. |
| `geometry` | object | x, y, width and height, as the compositor reported them last. |
| `floating` | boolean | Whether it floats. |
| `urgent` | boolean | Whether it asks for attention. |

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | The filter is wrong. The detail names the member. |

While the session is locked, the function does less.

#### placement.window

```text
phosphorctl placement window <windowId>
```

One window. The event windowsChanged tells its changes, but not one of only the geometry. For `active`, the event focusChanged tells another window.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID, or `active` for the window with the focus. |

Result: object. The window.

| Field | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID for each argument `windowId`. |
| `appId` | string | The ID of the app. |
| `desktopFile` | string | The name of the desktop file of the app. |
| `title` | string; not in a reduced answer | The title. An event while the session is locked has an empty one. |
| `screen` | string | The ID of its screen. With the state `waiting`, the ID of a monitor that is off. |
| `desktop` | integer | The number of its desktop, from 1. 0 is every desktop. |
| `desktops` | array | Only for a window on some of the desktops: all of their numbers. |
| `state` | string | `snapped`, `tiled`, `floating`, `free` for a window in no zone, or `waiting` on a monitor that is off. |
| `zones` | array | The IDs of its zones. |
| `geometry` | object | x, y, width and height, as the compositor reported them last. |
| `floating` | boolean | Whether it floats. |
| `urgent` | boolean | Whether it asks for attention. |

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | windows() has no such window. |

While the session is locked, the function does less.

#### placement.zones

```text
phosphorctl placement zones [screen]
```

The zones of a screen on the desktop that it shows. The event windowsChanged tells other windows in them. Other zones bring the event assignments.changed, layouts.changed, desktops.changed or settings.changed. Another free area brings the event screens.changed, and other gaps bring the event settings.changed, layouts.changed or rules.changed. No event comes when the gaps of only one monitor change, because settings.changed has only the settings that settings.get gives. Ask again after such a change. No event tells that an empty `screen` is another one, because placement.focusChanged tells only another window.

| Argument | Value | Description |
| --- | --- | --- |
| `screen` | string; optional | The ID. Empty is the screen with the focus. |

Result: array. One entry for each zone. Empty on a screen without zones.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID of the zone. |
| `number` | integer | From 1. |
| `geometry` | object | x, y, width and height, without the gaps. |
| `windows` | array | The IDs of its windows. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |

The function also works while the session is locked.

#### placement.tiles

```text
phosphorctl placement tiles [screen]
```

The windows of a screen that tiles or scrolls, where the engine puts them.

| Argument | Value | Description |
| --- | --- | --- |
| `screen` | string; optional | The ID. Empty is the screen with the focus. |

Result: array. One entry for each window. Empty on a screen with zones.

| Field | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of the window. |
| `geometry` | object | x, y, width and height. All 0 for a floating window. |
| `floating` | boolean | Whether it floats. |
| `monocle` | boolean | Whether it is one of several that fill the screen. |
| `maximized` | boolean | Whether it goes to the edges of the screen. |
| `focused` | boolean | Whether it has the focus of this screen. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |

The function also works while the session is locked.

#### placement.shortcuts

```text
phosphorctl placement shortcuts
```

The actions that a key can start, in the order for the user.

Result: array. One entry for each action.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID of the action. |
| `group` | string | The name of its group. |
| `label` | string | Its name. |
| `description` | string | What it does. |
| `templateDescription` | string | What it does on a screen with a scrolling template. |
| `mode` | string | Where it works: `all`, `snapping`, `tiling`, `scrolling`, `layouts` or `managed`. |
| `sequences` | array | Each key sequence that starts it. Empty without one. |

The function also works while the session is locked.

#### placement.activate

```text
phosphorctl placement activate <windowId>
```

Asks the compositor to give a window the focus.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID, or `active` for the window with the focus. |

Result: object. The window.

| Field | Value | Description |
| --- | --- | --- |
| `windowId` | string | Its ID. |

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window. |

While the session is locked, the call fails.

#### placement.setFloating

```text
phosphorctl placement setFloating <windowId> <floating>
```

Takes a window out of the layout, or puts it back.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID, or `active` for the window with the focus. |
| `floating` | boolean | True takes it out. |

Result: object. The window.

| Field | Value | Description |
| --- | --- | --- |
| `windowId` | string | Its ID. |
| `floating` | boolean | Its new state. |

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window. |
| `WRONG_MODE` | The user turned the mode of the screen off. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |

While the session is locked, the call fails.

#### placement.toggleFloating

```text
phosphorctl placement toggleFloating <windowId>
```

Takes a window out of the layout, or puts it back.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID, or `active` for the window with the focus. |

Result: object. The window.

| Field | Value | Description |
| --- | --- | --- |
| `windowId` | string | Its ID. |
| `floating` | boolean | Its new state. |

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window. |
| `WRONG_MODE` | The user turned the mode of the screen off. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |

While the session is locked, the call fails.

#### placement.moveToZone

```text
phosphorctl placement moveToZone <windowId> <zone> [screen]
```

Puts a window into a zone, in the layout for its desktop.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID, or `active` for the window with the focus. |
| `zone` | any value | The number of the zone from 1, or its ID. |
| `screen` | string; optional | The ID of the screen. Empty is the one of the window, or the one with the ID. |

Result: object. The window.

| Field | Value | Description |
| --- | --- | --- |
| `windowId` | string | Its ID. |
| `zones` | array | The IDs of its zones. |

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window. |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |
| `WRONG_MODE` | The screen has no zones, or the user turned snapping off. |
| `NO_ZONE` | There is no such zone. |
| `INVALID_ARG` | An argument is wrong. The detail names it. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |

While the session is locked, the call fails.

#### placement.moveToDesktop

```text
phosphorctl placement moveToDesktop <windowId> <desktop>
```

Asks the compositor to move a window. The event windowsChanged tells when it is there.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID, or `active` for the window with the focus. |
| `desktop` | integer; at least 1 | The number of the desktop. |

Result: object. The window.

| Field | Value | Description |
| --- | --- | --- |
| `windowId` | string | Its ID. |

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window. |
| `NO_DESKTOP` | There is no such desktop. |

While the session is locked, the call fails.

#### placement.swap

```text
phosphorctl placement swap <windowId> <otherWindowId>
```

Lets two windows change their places. Both snap, or both tile on one screen.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID, or `active` for the window with the focus. |
| `otherWindowId` | string | The ID of the other window, or `active`. |

Result: object. The window.

| Field | Value | Description |
| --- | --- | --- |
| `windowId` | string | Its ID. |

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window. |
| `WRONG_MODE` | They have other modes, or the screen scrolls. |
| `INVALID_ARG` | An argument is wrong. The detail names it. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |

While the session is locked, the call fails.

#### placement.restoreSize

```text
phosphorctl placement restoreSize
```

Takes the window with the focus out of its place, with its own size. A floating window that was tiled goes back.

Result: object. The window.

| Field | Value | Description |
| --- | --- | --- |
| `windowId` | string | Its ID. |

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window. |
| `WRONG_MODE` | The user turned the mode of the screen off. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |

While the session is locked, the call fails.

#### placement.promote

```text
phosphorctl placement promote <windowId>
```

Makes a window the first tile of its screen.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID, or `active` for the window with the focus. |

Result: object. The window.

| Field | Value | Description |
| --- | --- | --- |
| `windowId` | string | Its ID. |

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window. |
| `WRONG_MODE` | The screen does not tile, or the user turned tiling off. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |

While the session is locked, the call fails.

#### placement.focusDirection

```text
phosphorctl placement focusDirection <direction> [screen]
```

Gives the next window in a direction the focus. When the focus is on another screen, it goes to a window of this one.

| Argument | Value | Description |
| --- | --- | --- |
| `direction` | string; one of: left, right, up, down, next, previous | Where the next window is. |
| `screen` | string; optional | The ID. Empty is the screen with the focus. |

Result: object. The window that gets the focus.

| Field | Value | Description |
| --- | --- | --- |
| `windowId` | string | Its ID. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |
| `WRONG_MODE` | The user turned the mode of the screen off. |
| `INVALID_ARG` | An argument is wrong. The detail names it. |
| `NO_TARGET` | No window is there. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |

While the session is locked, the call fails.

#### placement.resizeStep

```text
phosphorctl placement resizeStep <windowId> <edges> <dx> <dy>
```

Moves the edges of a window, and what is next to them.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID, or `active` for the window with the focus. |
| `edges` | array of string; each one of: left, right, top, bottom | One edge, or two that meet in a corner. |
| `dx` | integer in px | The distance to the right. |
| `dy` | integer in px | The distance to the bottom. |

Result: object. The window.

| Field | Value | Description |
| --- | --- | --- |
| `windowId` | string | Its ID. |

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window. |
| `WRONG_MODE` | The user turned the mode of the screen off. |
| `INVALID_ARG` | An argument is wrong. The detail names it. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |

While the session is locked, the call fails.

#### placement.snapAll

```text
phosphorctl placement snapAll [screen]
```

Puts each window that is in no zone into an empty one.

| Argument | Value | Description |
| --- | --- | --- |
| `screen` | string; optional | The ID. Empty is the screen with the focus. |

Result: object. The screen.

| Field | Value | Description |
| --- | --- | --- |
| `screen` | string | Its ID. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |
| `WRONG_MODE` | The screen has no zones, or the user turned snapping off. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |

While the session is locked, the call fails.

#### placement.resnap

```text
phosphorctl placement resnap [screen]
```

Puts the windows in zones back to the size of their zones.

| Argument | Value | Description |
| --- | --- | --- |
| `screen` | string; optional | The ID. Empty is the screen with the focus. |

Result: object. The screen.

| Field | Value | Description |
| --- | --- | --- |
| `screen` | string | Its ID. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |
| `WRONG_MODE` | The screen has no zones, or the user turned snapping off. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |

While the session is locked, the call fails.

#### placement.retile

```text
phosphorctl placement retile [screen]
```

Places the windows of a screen again.

| Argument | Value | Description |
| --- | --- | --- |
| `screen` | string; optional | The ID. Empty is the screen with the focus. |

Result: object. The screen.

| Field | Value | Description |
| --- | --- | --- |
| `screen` | string | Its ID. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |
| `WRONG_MODE` | The screen has zones, or the user turned its mode off. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |

While the session is locked, the call fails.

#### placement.toggleTiling

```text
phosphorctl placement toggleTiling [screen]
```

Changes the mode of a screen between `snapping` and `tiling`. A screen that scrolls changes to `tiling`. A user setting decides whether it is saved. A desktop that is off comes on, and its mode is then always saved. With the `reason` `no_layout`, the assignment can have the mode `tiling`, but nothing tiles.

| Argument | Value | Description |
| --- | --- | --- |
| `screen` | string; optional | The ID. Empty is the screen with the focus. |

Result: object. The new mode.

| Field | Value | Description |
| --- | --- | --- |
| `screen` | string | The ID of the screen. |
| `mode` | string | The mode. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |
| `WRITE_FAILED` | The file was not written. No change was made. The `reason` is `not_saved`. |

While the session is locked, the call fails.

#### placement.setDropProxy

```text
phosphorctl placement setDropProxy <screen> <proxy>
```

Registers a picture of the windows on a monitor, which takes the windows that the user drops on it. It ends when the connection closes.

| Argument | Value | Description |
| --- | --- | --- |
| `screen` | string | The ID of the monitor. Empty is the one with the focus. |
| `proxy` | object | The place of the picture and of its cells. The keys are the ones of PhosphorProtocol::Service::DropProxyKey. |

Result: object. The screen.

| Field | Value | Description |
| --- | --- | --- |
| `screen` | string | Its ID. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such monitor. |
| `ACCESS_DENIED` | Another client gave the one of this monitor. |
| `INVALID_ARG` | An argument is wrong. The detail names it. |

While the session is locked, the call fails.

#### placement.clearDropProxy

```text
phosphorctl placement clearDropProxy [screen]
```

Ends setDropProxy().

| Argument | Value | Description |
| --- | --- | --- |
| `screen` | string; optional | The ID of the monitor. Empty is the one with the focus. |

Result: object. The screen.

| Field | Value | Description |
| --- | --- | --- |
| `screen` | string | Its ID. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such monitor. |
| `ACCESS_DENIED` | Another client gave the one of this monitor. |
| `INVALID_ARG` | An argument is wrong. The detail names it. |

While the session is locked, the call fails.

#### placement.statusChanged

```text
phosphorctl subscribe placement.statusChanged
```

The status changed. A change of only `focusedWindow` or `revision` sends no event.

| Argument | Value | Description |
| --- | --- | --- |
| `status` | object | The result of status(). |

This is an event. With `--initial`, the state comes from `placement.status`.

#### placement.windowsChanged

```text
phosphorctl subscribe placement.windowsChanged
```

Windows came, went or changed. A change of only the geometry sends no event.

| Argument | Value | Description |
| --- | --- | --- |
| `change` | object | `revision` grows by one with each event. `changed` has the windows, as windows() gives them, and `removed` has IDs. A title comes only while the session is not locked. |

This is an event. With `--initial`, the state comes from `placement.windows`.

#### placement.focusChanged

```text
phosphorctl subscribe placement.focusChanged
```

Another window has the focus.

| Argument | Value | Description |
| --- | --- | --- |
| `change` | object | `windowId` is the window, and `screen` is its screen. |

This is an event. With `--initial`, the state comes from `placement.status`.

#### placement.tilesChanged

```text
phosphorctl subscribe placement.tilesChanged
```

The answer of tiles() is another one for a screen.

| Argument | Value | Description |
| --- | --- | --- |
| `change` | object | `screen` is the ID of the screen. |

This is an event. With `--initial`, the state comes from `placement.tiles`.

#### placement.shortcutsChanged

```text
phosphorctl subscribe placement.shortcutsChanged
```

The answer of shortcuts() is another one.

| Argument | Value | Description |
| --- | --- | --- |
| `change` | object | An empty object. |

This is an event. With `--initial`, the state comes from `placement.shortcuts`.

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
| `paths` | array; not in a reduced answer | The folders of the plugins. |
| `plugins` | array | The plugins, as plugins.list gives them. |
| `plugins.path` | string; not in a reduced answer | The file of the plugin. |
| `plugins.lastError` | string; not in a reduced answer | The last error of the script. It can name the file. |

While the session is locked, the function does less.

#### plugins.list

```text
phosphorctl plugins list
```

Gives each plugin. The event changed tells that one came, went, started, stopped or was read again. No event tells another lastError or another number alone, because a call of the plugin can change them each time.

Result: array. The plugins.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string |  |
| `name` | string |  |
| `version` | string |  |
| `description` | string |  |
| `author` | string |  |
| `path` | string; not in a reduced answer | The file of the plugin. |
| `hooks` | array | The hooks that the plugin has. |
| `enabled` | boolean | The plugin runs. |
| `autoDisabled` | boolean | Phosphor stopped the plugin after too many timeouts, or because it used too much memory. |
| `callCount` | integer | The number of calls. |
| `errorCount` | integer | The number of errors. |
| `timeoutCount` | integer | The number of timeouts. |
| `rejectedActionCount` | integer | The number of actions that Phosphor refused. |
| `lastError` | string; not in a reduced answer | The last error of the script. It can name the file. |
| `memoryUsedBytes` | integer in bytes | The memory of the plugin. |
| `peakMemoryBytes` | integer in bytes | The most memory that the plugin used. |

While the session is locked, the function does less.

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
| `paths` | array; not in a reduced answer | The folders of the plugins. |
| `plugins` | array | The plugins, as plugins.list gives them. |
| `plugins.path` | string; not in a reduced answer | The file of the plugin. |
| `plugins.lastError` | string; not in a reduced answer | The last error of the script. It can name the file. |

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
| `NO_PLUGIN` | There is no such plugin. |
| `UNAVAILABLE` | The configuration turns all plugins off. |
| `CALL_FAILED` | The plugin had an error at its start. |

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
| `NO_PLUGIN` | There is no such plugin. |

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
| `NO_PLUGIN` | There is no such plugin. |
| `UNAVAILABLE` | The configuration turns all plugins off. |
| `NOT_SUPPORTED` | The plugin is off, or it has no actions. |
| `INVALID_ARG` | The name of the action is empty or too long. |
| `CALL_FAILED` | The action had an error or took too long. |

While the session is locked, the call fails.

#### plugins.changed

```text
phosphorctl subscribe plugins.changed
```

A plugin came, went, started, stopped or was read again. It also comes when Phosphor stops a plugin after an error, and after an unlock when an answer left something out.

This is an event. With `--initial`, the state comes from `plugins.status`.

### rules

#### rules.status

```text
phosphorctl rules status
```

The state of the rules, without their content.

Result: object. The state.

| Field | Value | Description |
| --- | --- | --- |
| `revision` | integer | The one of the last event `changed`. |
| `count` | integer | How many there are. |
| `persisted` | boolean | False when the file does not have the last change since the start of the host. |
| `windowRulesHeldOnRenumber` | boolean | Whether the last new numbers of the desktops left the rules for windows as they are. |

The function also works while the session is locked.

#### rules.list

```text
phosphorctl rules list
```

The rules in their order. A match can hold the title of a window. The event changed tells another answer.

Result: array. One entry for each rule.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID of the rule. |
| `name` | string | The name for the user. |
| `enabled` | boolean | Whether it is on. |
| `priority` | integer | The highest one wins. |
| `match` | object | What it is for. |
| `actions` | array | What it does. |
| `managed` | boolean | True for a rule of the program, and missing for each other one. A client cannot change it. |

While the session is locked, the call fails.

#### rules.get

```text
phosphorctl rules get <id>
```

One rule. The event changed has the ID of a rule that changed.

| Argument | Value | Description |
| --- | --- | --- |
| `id` | string | The ID. |

Result: object. The rule.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID of the rule. |
| `name` | string | The name for the user. |
| `enabled` | boolean | Whether it is on. |
| `priority` | integer | The highest one wins. |
| `match` | object | What it is for. |
| `actions` | array | What it does. |
| `managed` | boolean | True for a rule of the program, and missing for each other one. A client cannot change it. |

| Error | Meaning |
| --- | --- |
| `NO_RULE` | There is no such rule. |

While the session is locked, the call fails.

#### rules.save

```text
phosphorctl rules save <rule>
```

Replaces the rule with the same ID, or makes a new one.

| Argument | Value | Description |
| --- | --- | --- |
| `rule` | object | All of the rule, as `get` gives it. Without an `id`, it is a new one. Without the others, it is on, its priority is 0 and it has no name. |

Result: object. The rule.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID of the rule. |
| `name` | string | The name for the user. |
| `enabled` | boolean | Whether it is on. |
| `priority` | integer | The highest one wins. |
| `match` | object | What it is for. |
| `actions` | array | What it does. |
| `managed` | boolean | True for a rule of the program, and missing for each other one. A client cannot change it. |

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | The rule is wrong, or no rule has the ID. The detail has the place in `path`, for example `actions[1]`. No change was made. |
| `WRITE_FAILED` | The file was not written. No change was made. |

The value is saved. While the session is locked, the call fails.

#### rules.setEnabled

```text
phosphorctl rules setEnabled <id> <enabled>
```

Turns a rule on or off.

| Argument | Value | Description |
| --- | --- | --- |
| `id` | string | The ID. |
| `enabled` | boolean | Whether it is on. |

Result: object. The rule.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID of the rule. |
| `name` | string | The name for the user. |
| `enabled` | boolean | Whether it is on. |
| `priority` | integer | The highest one wins. |
| `match` | object | What it is for. |
| `actions` | array | What it does. |
| `managed` | boolean | True for a rule of the program, and missing for each other one. A client cannot change it. |

| Error | Meaning |
| --- | --- |
| `NO_RULE` | There is no such rule. |
| `WRITE_FAILED` | The file was not written. No change was made. |

The value is saved. While the session is locked, the call fails.

#### rules.remove

```text
phosphorctl rules remove <id>
```

Deletes a rule.

| Argument | Value | Description |
| --- | --- | --- |
| `id` | string | The ID. |

Result: object. Nothing.

| Error | Meaning |
| --- | --- |
| `NO_RULE` | There is no such rule. |
| `WRITE_FAILED` | The file was not written. No change was made. |

The value is saved. While the session is locked, the call fails.

#### rules.changed

```text
phosphorctl subscribe rules.changed
```

Rules came, went, changed or have another order, or the status changed.

| Argument | Value | Description |
| --- | --- | --- |
| `change` | object | `revision` grows by one with each event. `changed` and `removed` have IDs, and both are empty for a new order or status. `persisted` is false when the file was not written. |

This is an event. With `--initial`, the state comes from `rules.status`.

### screens

#### screens.list

```text
phosphorctl screens list
```

The monitors, with their parts.

Result: array. One entry for each monitor.

| Field | Value | Description |
| --- | --- | --- |
| `screen` | string | The ID for each argument `screen`. |
| `output` | string | The name of the connector. |
| `name` | string | The name for the user. |
| `geometry` | object | x, y, width and height. |
| `availableGeometry` | object | The area without the panels. |
| `primary` | boolean | Whether it is the primary screen. |
| `pixelSize` | object | Width and height in device pixels, when known or estimated. |
| `pixelSizeKnown` | boolean | Whether `pixelSize` comes from an accepted report or seed. |
| `stripAxis` | string | The configured scrolling strip axis (`horizontal` or `vertical`) from settings and geometry. Excludes per-desktop and per-activity rules. The reply omits it when geometry is empty under Auto. |
| `parts` | array | The parts of a split monitor, each with its ID, index, name, region from 0 to 1, geometry, availableGeometry, primary, pixelSize, pixelSizeKnown and stripAxis. |

The function also works while the session is locked.

#### screens.get

```text
phosphorctl screens get <screen>
```

One monitor, or one part of a monitor. The event changed has the ID of a monitor that changed. No event tells that an empty `screen` is another one, because placement.focusChanged tells only another window.

| Argument | Value | Description |
| --- | --- | --- |
| `screen` | string | The ID. Empty is the screen with the focus. |

Result: object. The monitor, with `parts`, or the part, with `monitor`.

| Field | Value | Description |
| --- | --- | --- |
| `screen` | string | The ID for each argument `screen`. |
| `output` | string | The name of the connector. |
| `name` | string | The name for the user. |
| `geometry` | object | x, y, width and height. |
| `availableGeometry` | object | The area without the panels. |
| `primary` | boolean | Whether it is the primary screen. |
| `pixelSize` | object | Width and height in device pixels, when known or estimated. |
| `pixelSizeKnown` | boolean | Whether `pixelSize` comes from an accepted report or seed. |
| `stripAxis` | string | The configured scrolling strip axis (`horizontal` or `vertical`) from settings and geometry. Excludes per-desktop and per-activity rules. The reply omits it when geometry is empty under Auto. |
| `parts` | array | The parts of a split monitor, each with its ID, index, name, region from 0 to 1, geometry, availableGeometry, primary, pixelSize, pixelSizeKnown and stripAxis. |
| `monitor` | string | Only for a part: the ID of its monitor. |
| `index` | integer | Only for a part: its number in the ID. |
| `region` | object | Only for a part: its share of the monitor, from 0 to 1. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. |

The function also works while the session is locked.

#### screens.setVirtual

```text
phosphorctl screens setVirtual <screen> <parts>
```

Splits a monitor into parts, or removes the split.

| Argument | Value | Description |
| --- | --- | --- |
| `screen` | string | The ID of the monitor. Empty is the one with the focus. |
| `parts` | array | Two or more objects with `region` ({x, y, width, height} from 0 to 1), and optionally `name`. The position in the list is the number in the ID. An empty list removes the split. |

Result: object. The monitor.

| Field | Value | Description |
| --- | --- | --- |
| `screen` | string | The ID for each argument `screen`. |
| `output` | string | The name of the connector. |
| `name` | string | The name for the user. |
| `geometry` | object | x, y, width and height. |
| `availableGeometry` | object | The area without the panels. |
| `primary` | boolean | Whether it is the primary screen. |
| `pixelSize` | object | Width and height in device pixels, when known or estimated. |
| `pixelSizeKnown` | boolean | Whether `pixelSize` comes from an accepted report or seed. |
| `stripAxis` | string | The configured scrolling strip axis (`horizontal` or `vertical`) from settings and geometry. Excludes per-desktop and per-activity rules. The reply omits it when geometry is empty under Auto. |
| `parts` | array | The parts of a split monitor, each with its ID, index, name, region from 0 to 1, geometry, availableGeometry, primary, pixelSize, pixelSizeKnown and stripAxis. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. |
| `INVALID_ARG` | The parts are wrong. The detail names the entry and its member. |
| `WRITE_FAILED` | The settings file was not written. The old parts stay. |

The value is saved. While the session is locked, the call fails.

#### screens.changed

```text
phosphorctl subscribe screens.changed
```

Monitors came, went or changed, or a split changed.

| Argument | Value | Description |
| --- | --- | --- |
| `change` | object | `revision` grows by one with each event. `changed` and `removed` have the IDs of monitors. |

This is an event. With `--initial`, the state comes from `screens.list`.

### session

#### session.quit

```text
phosphorctl session quit [confirm]
```

Ends Phosphor. All apps of the session close.

| Argument | Value | Description |
| --- | --- | --- |
| `confirm` | boolean; default false | It must be true, because all apps close. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NOT_CONFIRMED` | confirm is not true. |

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
| `fullSession` | boolean | Phosphor runs the desktop of this computer. False: it is a window in another session, a test or a kiosk, so a shell must not suspend the computer. |
| `locked` | boolean | The session is locked. |
| `waylandDisplay` | string | The name of the Wayland socket. |
| `ipcSocketPath` | string; not in a reduced answer | The path of the socket of phosphorctl. |
| `x11Display` | string | The X11 display. Empty: XWayland does not run. |
| `currentDesktop` | string | The value of XDG_CURRENT_DESKTOP. |
| `lockCommand` | array; not in a reduced answer | The lock screen and its arguments. |
| `lockBeforeSleep` | boolean | The session locks before the computer sleeps. |
| `idleLockTimeoutSec` | integer in s | The idle time before the lock. 0: never. |
| `idleDpmsTimeoutSec` | integer in s | The idle time before the outputs turn off. 0: never. |
| `idleClaimed` | boolean | A program runs the idle times (session.claimIdle), so the two idle times of Phosphor have no effect. |
| `idleClaimedBy` | string | The program that runs the idle times. Empty: Phosphor. |
| `sleepInhibitorHeld` | boolean | Phosphor can delay sleep to lock the session first. |
| `waitingForSleepLock` | boolean | The computer waits for the lock to sleep. |
| `screenSaverInhibitCount` | integer | The number of apps that stop the idle time through D-Bus. |
| `screenSaverThrottleCount` | integer | The number of requests to slow down the lock screen. |
| `idle` | boolean | The time before the lock or before the outputs turn off ended, with no input since. It does not become true while another program runs the idle times. |
| `idleInhibited` | boolean | Something stops the idle time. |
| `idleInhibitorCount` | integer | The number of entries that session.inhibitors gives. |
| `version` | string | The version of the running Phosphor. |

While the session is locked, the function does less.

#### session.inhibitIdle

```text
phosphorctl session inhibitIdle <reason> [minutes] [untilDisconnect]
```

Stops the idle time, so the session does not lock and the outputs do not turn off by themselves. The hold ends with session.releaseIdle, after its time, or with Phosphor.

| Argument | Value | Description |
| --- | --- | --- |
| `reason` | string | Why the session must stay awake, for session.inhibitors. Phosphor keeps the first 256 characters. |
| `minutes` | integer in min; from 0 to 10080; default 0 | The hold ends after this time. 0: no limit. |
| `untilDisconnect` | boolean; default false | The hold also ends when the connection that made it closes. A phosphorctl call closes its connection at once. |

Result: object. The hold.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID for session.releaseIdle. |

| Error | Meaning |
| --- | --- |
| `INVALID_ARG` | The reason is empty, or the time is not possible. |
| `UNAVAILABLE` | There are 256 holds already. |

The function also works while the session is locked.

#### session.releaseIdle

```text
phosphorctl session releaseIdle <id>
```

Ends a hold of session.inhibitIdle. Other apps end their own inhibitors.

| Argument | Value | Description |
| --- | --- | --- |
| `id` | string | The ID that session.inhibitIdle gave. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_IDLE_HOLD` | There is no such hold, or it ended. |

The function also works while the session is locked.

#### session.claimIdle

```text
phosphorctl session claimIdle
```

Lets a shell run the idle times. Phosphor then does not lock the session or turn the outputs off after a time. The claim ends when the connection that made it closes. The idle times of Phosphor then start again from zero. A phosphorctl call closes its connection at once.

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `UNAVAILABLE` | The session does not run. |

The function also works while the session is locked.

#### session.inhibitors

```text
phosphorctl session inhibitors
```

Gives everything that stops the idle time now. The event idleChanged tells that the number changed.

Result: array. The inhibitors.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string |  |
| `app` | string | The app or the program. Empty: Phosphor does not know it. |
| `kind` | string | command for session.inhibitIdle, dbus for org.freedesktop.ScreenSaver, or wayland for a visible window. |
| `reason` | string; not in a reduced answer | The reason. Empty: the app gave none. |

While the session is locked, the function does less.

#### session.captures

```text
phosphorctl session captures
```

Gives each open capture of an output or a window. The previews of the shell are captures too.

Result: array. The captures.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string |  |
| `app` | string | The program that copies the image. For a call through a portal, it is the program of the portal. Empty: Phosphor does not know it. |
| `source` | string | output or window. |
| `output` | string | The output, or the one that the window is on. Empty: there is none. |
| `windowId` | string | The stableId of the window. Empty for an output. |

While the session is locked, the function does less.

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
| `INVALID_ARG` | The name is not possible. |
| `WRITE_FAILED` | The file was not saved. |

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
| `INVALID_ARG` | The name is not possible. |
| `NO_PROJECT_SESSION` | There is no such project session. |
| `INVALID_PROJECT_SESSION` | The file of the project session has an error, or Phosphor cannot read it. |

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
| `INVALID_ARG` | The name is not possible. |
| `NO_PROJECT_SESSION` | There is no such project session. |
| `WRITE_FAILED` | The file was not deleted. |

While the session is locked, the call fails.

#### session.activeProject

```text
phosphorctl session activeProject
```

Gives the project session that was saved or restored last.

Result: object. The project session.

| Field | Value | Description |
| --- | --- | --- |
| `name` | string | The name. Empty: this session saved or restored none. It stays after session.deleteProjectSession. |

The function also works while the session is locked.

#### session.lockedChanged

```text
phosphorctl subscribe session.lockedChanged
```

The session locked or unlocked. After a lock that ended before the outputs showed it, it comes only when session.status left something out.

| Argument | Value | Description |
| --- | --- | --- |
| `locked` | boolean | True: the session is locked. |

This is an event. With `--initial`, the state comes from `session.status`.

#### session.idleChanged

```text
phosphorctl subscribe session.idleChanged
```

The session became idle or active, or the number of inhibitors changed. It also comes after an unlock when session.inhibitors left out a reason.

| Argument | Value | Description |
| --- | --- | --- |
| `state` | object | idle, inhibited and inhibitorCount. They are idle, idleInhibited and idleInhibitorCount of session.status. |

This is an event. With `--initial`, the state comes from `session.status`.

#### session.idleClaimChanged

```text
phosphorctl subscribe session.idleClaimChanged
```

A program started to run the idle times, or stopped. The next program with a claim can follow it.

| Argument | Value | Description |
| --- | --- | --- |
| `claim` | object | claimed and claimedBy. They are idleClaimed and idleClaimedBy of session.status. |

This is an event. With `--initial`, the state comes from `session.status`.

#### session.capturesChanged

```text
phosphorctl subscribe session.capturesChanged
```

A capture started or ended.

| Argument | Value | Description |
| --- | --- | --- |
| `state` | object | count, the number of entries of session.captures. |

This is an event. With `--initial`, the state comes from `session.captures`.

#### session.projectSessionSaved

```text
phosphorctl subscribe session.projectSessionSaved
```

A project session was saved.

| Argument | Value | Description |
| --- | --- | --- |
| `summary` | object | The result of session.saveProjectSession, without path. |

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

#### session.projectSessionDeleted

```text
phosphorctl subscribe session.projectSessionDeleted
```

A project session was deleted.

| Argument | Value | Description |
| --- | --- | --- |
| `project` | object | name, the name that it had. |

This is an event. With `--initial`, the state comes from `session.listProjectSessions`.

#### session.activeProjectChanged

```text
phosphorctl subscribe session.activeProjectChanged
```

Another project session was saved or restored.

| Argument | Value | Description |
| --- | --- | --- |
| `project` | object | The project session, as session.activeProject gives it. |

This is an event. With `--initial`, the state comes from `session.activeProject`.

#### session.systemBell

```text
phosphorctl subscribe session.systemBell
```

An app rang the bell.

| Argument | Value | Description |
| --- | --- | --- |
| `event` | object | windowId (the stableId of the window), appId, output and timestampMs. |

This is an event.

### settings

#### settings.get

```text
phosphorctl settings get [keys]
```

The values in effect.

| Argument | Value | Description |
| --- | --- | --- |
| `keys` | array; optional | The names. An empty list gives all of them. |

Result: object. The value for each name. A color that follows the theme is the one of the theme. While the session is locked, a setting that can have a path is not in it.

| Error | Meaning |
| --- | --- |
| `NO_KEY` | No setting has the name. The detail has it in `key`. |
| `INVALID_ARG` | A name is no text. |

While the session is locked, the function does less.

#### settings.schema

```text
phosphorctl settings schema [keys]
```

What each setting takes. No event tells another answer, because it stays the same while the program runs.

| Argument | Value | Description |
| --- | --- | --- |
| `keys` | array; optional | The names. An empty list gives all of them. |

Result: object. For each name, an object with the `type`, the `default`, `min` and `max` for a range, and `values` for a list of the good ones. `readOnly` is true for one that `set` refuses, and `preview` is true for one that `preview` takes.

| Error | Meaning |
| --- | --- |
| `NO_KEY` | No setting has the name. The detail has it in `key`. |
| `INVALID_ARG` | A name is no text. |

The function also works while the session is locked.

#### settings.set

```text
phosphorctl settings set <values>
```

Changes the settings and writes them, all of them or none.

| Argument | Value | Description |
| --- | --- | --- |
| `values` | object | The new value for each name. Of the two names of a color, the one with `Raw` counts. |

Result: object. The value in effect for each name.

| Error | Meaning |
| --- | --- |
| `NO_KEY` | No setting has the name. The detail has it in `key`. |
| `INVALID_ARG` | A setting does not take its value. The detail has its name in `path`. No change was made. |
| `WRITE_FAILED` | A file was not written. No change was made. |

The value is saved. While the session is locked, the call fails.

#### settings.preview

```text
phosphorctl settings preview <values>
```

Uses the values and writes them to no file. It ends at `endPreview`, when the connection closes, or when `set` or a change of the file gives one of its settings another value. `preview` in the schema tells which settings it takes.

| Argument | Value | Description |
| --- | --- | --- |
| `values` | object | The value for each name. They replace the last preview. |

Result: any value. Nothing.

| Error | Meaning |
| --- | --- |
| `NO_KEY` | No setting has the name. The detail has it in `key`. |
| `INVALID_ARG` | A setting does not take its value. The detail has its name in `path`. No change was made. |
| `BUSY` | Another client has a preview. |

The value is temporary. While the session is locked, the call fails.

#### settings.endPreview

```text
phosphorctl settings endPreview
```

Uses the values of the file again.

Result: any value. Nothing.

| Error | Meaning |
| --- | --- |
| `BUSY` | Another client has a preview. |

The value is temporary. While the session is locked, the call fails.

#### settings.status

```text
phosphorctl settings status
```

What the engine took from its files.

Result: object. The state.

| Field | Value | Description |
| --- | --- | --- |
| `revision` | integer | The one of the last event `changed`. |
| `applied` | array | The last event `applied` of each file. |

The function also works while the session is locked.

#### settings.runningWindows

```text
phosphorctl settings runningWindows
```

The windows that the compositor has, to choose one for a rule. No event tells another answer, because the program asks the compositor only for this call.

Result: array. One entry for each window.

| Field | Value | Description |
| --- | --- | --- |
| `appId` | string | The program. |
| `title` | string | The title. |
| `windowClass` | string | The class that a rule compares. |

| Error | Meaning |
| --- | --- |
| `NO_COMPOSITOR` | No compositor is there, or it does not answer. |
| `UNAVAILABLE` | The program stops. |

While the session is locked, the call fails.

#### settings.changed

```text
phosphorctl subscribe settings.changed
```

Settings have other values. After an unlock, it also names the ones that an answer left out.

| Argument | Value | Description |
| --- | --- | --- |
| `change` | object | `revision` grows by one with each event. `keys` has the names. `get` has the values. |

This is an event. With `--initial`, the state comes from `settings.get`.

#### settings.applied

```text
phosphorctl subscribe settings.applied
```

The engine read a file of settings with another content.

| Argument | Value | Description |
| --- | --- | --- |
| `file` | object | `file` is its name, `revision` grows by one with each event, and `hash` is the SHA-256 of the bytes. `errors` has the `key` and the `reason` of each value that is not in effect: `refused` when the default is, `changed` when another value is, and `unreadable` with an empty key for the whole file. Of an object, only the numbers and switches that the setting keeps are compared, and nothing of `motionProfileTree`. |

This is an event. With `--initial`, the state comes from `settings.status`.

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

Gives the shortcuts of a session. The event shortcutsChanged tells that they changed.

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

Gives each shortcut session. The event shortcutsChanged tells that the shortcuts of one changed. No event tells that a session came or went, because Phosphor has no signal for it.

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

### strip

#### strip.get

```text
phosphorctl strip get [screen]
```

The strip of a screen that scrolls.

| Argument | Value | Description |
| --- | --- | --- |
| `screen` | string; optional | The ID. Empty is the screen with the focus. |

Result: object. The strip.

| Field | Value | Description |
| --- | --- | --- |
| `model` | object | Every column with its tiles, and the part that shows, in pixels along the strip. The keys are the ones of PhosphorProtocol::Service::StripModelKey. |
| `visible` | array | The tiles that show, each with `zoneNumber`, and with x, y, width and height from 0 to 1. |
| `blueprint` | object | The columns of the template: `total` and `used`. |
| `presets` | object | `columnWidths` and `windowHeights` for the shortcuts, from 0 to 1. |
| `groups` | array | The groups of linked columns. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |
| `WRONG_MODE` | The screen does not scroll, or the user turned scrolling off. |

The function also works while the session is locked.

#### strip.focus

```text
phosphorctl strip focus <column> [screen]
```

Gives a column the focus.

| Argument | Value | Description |
| --- | --- | --- |
| `column` | integer; at least 0 | The `index` of the column in the model. |
| `screen` | string; optional | The ID. Empty is the screen with the focus. |

Result: object. The column with the focus.

| Field | Value | Description |
| --- | --- | --- |
| `screen` | string | Its ID. |
| `column` | integer | Its index. Not there when the focus went to a screen that does not scroll. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |
| `WRONG_MODE` | The screen does not scroll, or the user turned scrolling off. |
| `NO_COLUMN` | There is no such column. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |

While the session is locked, the call fails.

#### strip.focusStep

```text
phosphorctl strip focusStep <delta> [screen]
```

Gives the next column the focus. At the end of the strip, it can go to the next monitor.

| Argument | Value | Description |
| --- | --- | --- |
| `delta` | integer; one of: -1, 1 | 1 for the next column, and -1 for the one before. |
| `screen` | string; optional | The ID. Empty is the screen with the focus. |

Result: object. The column with the focus.

| Field | Value | Description |
| --- | --- | --- |
| `screen` | string | Its ID. |
| `column` | integer | Its index. Not there when the focus went to a screen that does not scroll. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |
| `WRONG_MODE` | The screen does not scroll, or the user turned scrolling off. |
| `INVALID_ARG` | The number is not 1 or -1. |
| `NO_TARGET` | Nothing more is there. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |

While the session is locked, the call fails.

#### strip.moveColumn

```text
phosphorctl strip moveColumn <from> <to> [screen]
```

Moves a column to the place of another one.

| Argument | Value | Description |
| --- | --- | --- |
| `from` | integer; at least 0 | The `index` of the column in the model. |
| `to` | integer; at least 0 | Its new index. |
| `screen` | string; optional | The ID. Empty is the screen with the focus. |

Result: object. The screen.

| Field | Value | Description |
| --- | --- | --- |
| `screen` | string | Its ID. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |
| `WRONG_MODE` | The screen does not scroll, or the user turned scrolling off. |
| `NO_COLUMN` | There is no such column. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |

While the session is locked, the call fails.

#### strip.moveToTab

```text
phosphorctl strip moveToTab <windowId> <column>
```

Moves a window into a column of its screen, as a tab.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID, or `active` for the window with the focus. |
| `column` | integer; at least 0 | The `index` of the column in the model. |

Result: object. The window.

| Field | Value | Description |
| --- | --- | --- |
| `windowId` | string | Its ID. |

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window. |
| `WRONG_MODE` | The screen does not scroll, or the user turned scrolling off. |
| `NO_COLUMN` | There is no such column. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |

While the session is locked, the call fails.

#### strip.scroll

```text
phosphorctl strip scroll <delta> [screen]
```

Moves the view by one step of the setting, and not the focus.

| Argument | Value | Description |
| --- | --- | --- |
| `delta` | integer; one of: -1, 1 | 1 for a step to the end, and -1 for one to the start. |
| `screen` | string; optional | The ID. Empty is the screen with the focus. |

Result: object. The screen.

| Field | Value | Description |
| --- | --- | --- |
| `screen` | string | Its ID. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |
| `WRONG_MODE` | The screen does not scroll, or the user turned scrolling off. |
| `INVALID_ARG` | The number is not 1 or -1. |
| `NO_TARGET` | Nothing more is there. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |

While the session is locked, the call fails.

#### strip.scrollPixels

```text
phosphorctl strip scrollPixels <pixels> [screen]
```

Moves the view, and not the focus.

| Argument | Value | Description |
| --- | --- | --- |
| `pixels` | integer in px | The distance to the end. A negative one goes to the start. |
| `screen` | string; optional | The ID. Empty is the screen with the focus. |

Result: object. The screen.

| Field | Value | Description |
| --- | --- | --- |
| `screen` | string | Its ID. |

| Error | Meaning |
| --- | --- |
| `NO_SCREEN` | There is no such screen. A split monitor has only its parts. |
| `WRONG_MODE` | The screen does not scroll, or the user turned scrolling off. |
| `NO_TARGET` | Nothing more is there. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |

While the session is locked, the call fails.

#### strip.toggleMaximizeToEdges

```text
phosphorctl strip toggleMaximizeToEdges <windowId>
```

Maximizes the column of a window to the edges of the screen, or ends that, as the maximize button of a window. `maximized` tells the state.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID, or `active` for the window with the focus. |

Result: object. The window.

| Field | Value | Description |
| --- | --- | --- |
| `windowId` | string | Its ID. |

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window. |
| `WRONG_MODE` | The screen does not scroll, or the user turned scrolling off. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |

While the session is locked, the call fails.

#### strip.toggleMaximizeColumn

```text
phosphorctl strip toggleMaximizeColumn <windowId>
```

Gives the column of a window the whole width of the strip with the gaps, or ends that. `maximized` does not change.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID, or `active` for the window with the focus. |

Result: object. The window.

| Field | Value | Description |
| --- | --- | --- |
| `windowId` | string | Its ID. |

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window. |
| `WRONG_MODE` | The screen does not scroll, or the user turned scrolling off. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |

While the session is locked, the call fails.

#### strip.link

```text
phosphorctl strip link <windowId> <delta>
```

Links the column of a window with the next one or the one before, so that they move together.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID, or `active` for the window with the focus. |
| `delta` | integer; one of: -1, 1 | 1 for the next column, and -1 for the one before. |

Result: object. The window.

| Field | Value | Description |
| --- | --- | --- |
| `windowId` | string | Its ID. |

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window. |
| `WRONG_MODE` | The screen does not scroll, or the user turned scrolling off. |
| `INVALID_ARG` | The number is not 1 or -1. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |

While the session is locked, the call fails.

#### strip.unlink

```text
phosphorctl strip unlink <windowId>
```

Takes the column of a window out of its group.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID, or `active` for the window with the focus. |

Result: object. The window.

| Field | Value | Description |
| --- | --- | --- |
| `windowId` | string | Its ID. |

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window. |
| `WRONG_MODE` | The screen does not scroll, or the user turned scrolling off. |
| `REFUSED` | The engine did not do it. The detail has a `reason` where the engine gives one. |

While the session is locked, the call fails.

#### strip.changed

```text
phosphorctl subscribe strip.changed
```

A strip can have changed, or the screen starts or stops to scroll. New pixel sizes alone, of a column or of the screen, can come with no event.

| Argument | Value | Description |
| --- | --- | --- |
| `change` | object | `screen` is the ID of the screen. |

This is an event. With `--initial`, the state comes from `strip.get`.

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
| `shaded` | boolean | The window is rolled up to its title bar. |
| `keepAbove` | boolean | The window stays above the others. |
| `keepBelow` | boolean | The window stays below the others. |
| `noBorder` | boolean | The window has no title bar and no border from Phosphor. |
| `opacity` | number | From 0 to 1. |
| `scrollFactor` | number | The scroll distance of the window is multiplied by this number. |
| `minSize` | object in px | The least width and height that the app allows. 0 is no limit. |
| `maxSize` | object in px | The largest width and height that the app allows. 0 is no limit. |
| `focusOrder` | integer | 0 for the window that had the focus last, 1 for the one before it, and so on. -1: it had no focus yet. windows.windowFocused tells about a change. |
| `pid` | integer | The process of the app, or 0 when it is not known. |
| `xwayland` | boolean | The app uses X11. |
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

Gives one window. The event windowStateChanged and the other events of the windows have its ID.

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
| `shaded` | boolean | The window is rolled up to its title bar. |
| `keepAbove` | boolean | The window stays above the others. |
| `keepBelow` | boolean | The window stays below the others. |
| `noBorder` | boolean | The window has no title bar and no border from Phosphor. |
| `opacity` | number | From 0 to 1. |
| `scrollFactor` | number | The scroll distance of the window is multiplied by this number. |
| `minSize` | object in px | The least width and height that the app allows. 0 is no limit. |
| `maxSize` | object in px | The largest width and height that the app allows. 0 is no limit. |
| `focusOrder` | integer | 0 for the window that had the focus last, 1 for the one before it, and so on. -1: it had no focus yet. windows.windowFocused tells about a change. |
| `pid` | integer | The process of the app, or 0 when it is not known. |
| `xwayland` | boolean | The app uses X11. |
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

#### windows.active

```text
phosphorctl windows active
```

Gives the window with the focus. The event windowFocused tells that it is another one.

Result: object. The window, or an empty object when no window has the focus. While the session is locked, the private fields are absent.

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
| `shaded` | boolean | The window is rolled up to its title bar. |
| `keepAbove` | boolean | The window stays above the others. |
| `keepBelow` | boolean | The window stays below the others. |
| `noBorder` | boolean | The window has no title bar and no border from Phosphor. |
| `opacity` | number | From 0 to 1. |
| `scrollFactor` | number | The scroll distance of the window is multiplied by this number. |
| `minSize` | object in px | The least width and height that the app allows. 0 is no limit. |
| `maxSize` | object in px | The largest width and height that the app allows. 0 is no limit. |
| `focusOrder` | integer | 0 for the window that had the focus last, 1 for the one before it, and so on. -1: it had no focus yet. windows.windowFocused tells about a change. |
| `pid` | integer | The process of the app, or 0 when it is not known. |
| `xwayland` | boolean | The app uses X11. |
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

#### windows.createActivationToken

```text
phosphorctl windows createActivationToken [appId]
```

Makes a token for the Wayland protocol xdg-activation. With it, an app can give the focus to its own window. Use it for a command of the user, because a command has no input event.

| Argument | Value | Description |
| --- | --- | --- |
| `appId` | string; default "" | The ID of the app that gets the token. |

Result: object. The token.

| Field | Value | Description |
| --- | --- | --- |
| `token` | string | It counts one time, for 30 seconds. |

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
phosphorctl windows moveToOutput <windowId> <output>
```

Moves a window to an output.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |
| `output` | string | The name of the output, such as DP-1, or its ID. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NO_OUTPUT` | There is no such output. |
| `NOT_SUPPORTED` | The window cannot move there. |

While the session is locked, the call fails.

#### windows.pinToWorkspace

```text
phosphorctl windows pinToWorkspace <windowId> <workspace>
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

#### windows.unpinFromWorkspace

```text
phosphorctl windows unpinFromWorkspace <windowId> <workspace>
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

#### windows.setWorkspaces

```text
phosphorctl windows setWorkspaces <windowId> <workspaces>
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

#### windows.setSticky

```text
phosphorctl windows setSticky <windowId> <sticky>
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

#### windows.setFloating

```text
phosphorctl windows setFloating <windowId> <floating>
```

Takes a window out of the layout with its own size, or puts it back.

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

#### windows.setShaded

```text
phosphorctl windows setShaded <windowId> <shaded>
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

#### windows.setMinimized

```text
phosphorctl windows setMinimized <windowId> <minimized>
```

Hides a window, or shows it again. windows.focus also shows it. A tab group changes as one window.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |
| `minimized` | boolean | True hides it. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NOT_SUPPORTED` | The window cannot change. |

While the session is locked, the call fails.

#### windows.setGeometry

```text
phosphorctl windows setGeometry <windowId> <x> <y> <width> <height>
```

Moves a window and changes its size. The numbers are those of the content, without the title bar and the border. The size stays in the limits of the app. A tab group changes as one window.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |
| `x` | integer in px; from -32768 to 32768 | The left edge. |
| `y` | integer in px; from -32768 to 32768 | The top edge. |
| `width` | integer in px; from 1 to 16384 | The width. |
| `height` | integer in px; from 1 to 16384 | The height. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `INVALID_ARG` | A number is out of range. |
| `NOT_SUPPORTED` | No output shows the place, or the window is tiled, maximized or fullscreen, or it has no content yet. windows.setFloating takes it out of the layout. |

While the session is locked, the call fails.

#### windows.raise

```text
phosphorctl windows raise <windowId>
```

Puts a window in front of the others that do not stay above it. Its dialogs come with it.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NOT_SUPPORTED` | The window has no content yet. |

While the session is locked, the call fails.

#### windows.lower

```text
phosphorctl windows lower <windowId>
```

Puts a window behind the others that do not stay below it. A dialog stays in front of its window.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `NOT_SUPPORTED` | The window has no content yet. |

While the session is locked, the call fails.

#### windows.setProperties

```text
phosphorctl windows setProperties <windowId> <properties>
```

Changes properties of a window until it closes. A value wins over the window rules. A null gives the property back to the rules. When one part is wrong, nothing changes. A tab group has the layer of the tab that shows.

| Argument | Value | Description |
| --- | --- | --- |
| `windowId` | string | The ID of a window, or active for the window with the focus. |
| `properties` | object | An object with one or more of keepAbove, keepBelow, noBorder and urgent (true or false), opacity (0 to 1) and scrollFactor (0.05 to 10). urgent also ends when the window gets the focus. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WINDOW` | There is no such window, or no window is active. |
| `INVALID_ARG` | A property has a different name or a value that is not possible. |
| `NOT_SUPPORTED` | The window has no content yet, window rules cannot change it, it decides about its border itself, or it or its modal dialog has the focus, so it cannot be urgent. |

The value is temporary. While the session is locked, the call fails.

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

Result: object. The group.

| Field | Value | Description |
| --- | --- | --- |
| `id` | string | The ID of the group, such as group:1. |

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

#### windows.stackingChanged

```text
phosphorctl subscribe windows.stackingChanged
```

The windows have another order, or a window came or went.

| Argument | Value | Description |
| --- | --- | --- |
| `order` | object | windowIds, the stableId of each window from the lowest to the highest. |

This is an event. With `--initial`, the state comes from `windows.list`.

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
| `layoutMode` | string | The layout mode that runs: autotile, scroll, snap, luau, default, off, or a loaded placement mode ID. |
| `parts` | array | Each part of the outputs with id and layoutMode. |
| `layoutScriptId` | string | The tiling algorithm for autotile, the layout script for luau, or empty. |
| `windowCount` | integer | The number of windows. |

While the session is locked, the function does less.

#### workspaces.settings

```text
phosphorctl workspaces settings
```

Gives the settings of the workspaces that apply now.

Result: object. The settings. While the session is locked, the private fields are absent.

| Field | Value | Description |
| --- | --- | --- |
| `mode` | string | global: all outputs change together. per-output: each has its own. |
| `dynamic` | boolean | Workspaces come and go with their windows. |
| `count` | integer | The number of workspaces that are always there. |
| `wrap` | boolean | The first workspace comes after the last one. |
| `names` | array | The names from the configuration. |
| `privateTags` | array; not in a reduced answer | The tags that workspaces.setTagPrivate hides. |
| `redactionMode` | string; not in a reduced answer | How screen capture hides a private window: omit, blur or blackout. |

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

#### workspaces.moveToOutput

```text
phosphorctl workspaces moveToOutput <workspace> <output>
```

Moves a workspace with its windows to an output. The output shows the same workspace as before.

| Argument | Value | Description |
| --- | --- | --- |
| `workspace` | string | The number, the name or the UUID of a workspace. |
| `output` | string | The name of the output, or its ID. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WORKSPACE` | There is no such workspace. |
| `NO_OUTPUT` | There is no such output. |
| `NOT_SUPPORTED` | The mode is not per-output, or the workspace is the only one of its output. |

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
| `layoutMode` | string | The layout mode that runs: autotile, scroll, snap, luau, default, off, or a loaded placement mode ID. |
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
| `layoutMode` | string | The layout mode that runs: autotile, scroll, snap, luau, default, off, or a loaded placement mode ID. |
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

#### workspaces.setLayoutMode

```text
phosphorctl workspaces setLayoutMode <workspace> <mode> [scriptId]
```

Sets how a workspace places its windows. The settings or a rule can stop the mode on a screen, and autotile needs an algorithm. workspaces.layoutMode gives the mode that runs on the main screen of the workspace and on each part.

| Argument | Value | Description |
| --- | --- | --- |
| `workspace` | string | The number, the name or the UUID of a workspace. An empty text is the active workspace. |
| `mode` | string | One of autotile, scroll, snap, luau, off, default, or a loaded placement mode ID from modes.list. default uses the mode from settings. |
| `scriptId` | string; default "" | The tiling algorithm for autotile, or the layout script for luau. Leave it empty for the other modes. |

Result: boolean. True.

| Error | Meaning |
| --- | --- |
| `NO_WORKSPACE` | There is no such workspace. |
| `INVALID_ARG` | The mode is not possible, or scriptId does not fit the mode. |
| `NOT_SUPPORTED` | The placement mode is disabled or stopped by a rule. |
| `WRITE_FAILED` | The placement engine did not save the mode in its rules. |

The value is saved. While the session is locked, the call fails.

#### workspaces.layoutMode

```text
phosphorctl workspaces layoutMode <workspace>
```

Gives the layout mode of a workspace. The event workspacesUpdated also tells another mode.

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

Gives the tags that workspaces.setTagPrivate hides. The event settingsChanged also tells other ones.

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

Gives how screen capture hides a private window. The event settingsChanged also tells another mode.

Result: object. The mode.

| Field | Value | Description |
| --- | --- | --- |
| `mode` | string | omit, blur or blackout. |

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
| `windows.title` | string; not in a reduced answer | The title. |
| `windows.windowTag` | string; not in a reduced answer | The tag that the app gave the window. |
| `windows.windowDescription` | string; not in a reduced answer | The description that the app gave the window. |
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

A workspace came, went or changed, also its layout mode. The event also comes when the active or the private tags change. tagsChanged and settingsChanged have their data.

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

#### workspaces.tagsChanged

```text
phosphorctl subscribe workspaces.tagsChanged
```

A new tag came, or other tags are active.

| Argument | Value | Description |
| --- | --- | --- |
| `tags` | object | The tags, as workspaces.listTags gives them for no output. |

This is an event. With `--initial`, the state comes from `workspaces.listTags`.

#### workspaces.settingsChanged

```text
phosphorctl subscribe workspaces.settingsChanged
```

The settings of the workspaces, the private tags or the redaction mode changed. A change while the session is locked gives the event again after the unlock, with the private fields.

| Argument | Value | Description |
| --- | --- | --- |
| `settings` | object | The settings, as workspaces.settings gives them. |

This is an event. With `--initial`, the state comes from `workspaces.settings`.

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

The targets `placement`, `screens`, `desktops`, `strip`, `layouts`, `assignments`, `rules`, `settings` and `overlay` are those of the placement engine. The socket `phosphor-placement` has them too. With `--test-mode`, Phosphor also has the target `test`. This page does not list its functions. `phosphorctl schema test` prints them.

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
