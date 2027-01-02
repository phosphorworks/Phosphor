<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Session, configuration, and window decorations

This page documents Phosphor's desktop session lifecycle, JSON configuration, IPC control targets, and basic
server-side decorations. Read it when packaging Phosphor, writing a session config, or integrating shell tools.

## Session files

Phosphor installs three session integration files for display managers, `systemd --user`, and `xdg-desktop-portal`.

| Installed path | Purpose |
| --- | --- |
| `${CMAKE_INSTALL_DATADIR}/wayland-sessions/phosphor.desktop` | Display manager entry that starts `phosphor --session` with `DesktopNames=Phosphor` |
| `lib/systemd/user/phosphor-session.target` | User unit (`BindsTo=graphical-session.target`, `Before=graphical-session.target`, `Wants=lambent.service`, `Before=lambent.service`) |
| `${CMAKE_INSTALL_DATADIR}/xdg-desktop-portal/phosphor-portals.conf` | Portal backend selection (`lambent;gtk;kde` for FileChooser, GlobalShortcuts, Inhibit, and Settings, `lambent;wlr;gtk;kde` for ScreenCast and Screenshot, `gtk;kde` default) |

## Session lifecycle

Pass `--session` to enable full desktop session integration. The native `drm` backend enables it automatically unless
`--test-mode` or `--kiosk` is set. Headless and nested sessions leave host systemd and logind untouched unless
`--session` is set.

When session integration is active, Phosphor performs these steps at startup:

1. Export `WAYLAND_DISPLAY`, `PHOSPHOR_SOCKET`, `PHOSPHOR_PLACEMENT_SOCKET`, `XDG_CURRENT_DESKTOP`, `XDG_SESSION_TYPE`, and `QT_QPA_PLATFORMTHEME` to D-Bus and `systemd --user`.
2. Start `phosphor-session.target` after the environment export finishes.
3. Re-export `DISPLAY` and `XAUTHORITY` after rootless XWayland binds its socket.
4. Register `org.freedesktop.ScreenSaver` (`Inhibit` and `UnInhibit`) on the session D-Bus and forward active inhibits to `ExtIdleGlobal`.
5. Acquire a `systemd-logind` sleep delay inhibitor asynchronously and subscribe to `PrepareForSleep`.
6. Read the session's logind `LockedHint` property asynchronously and launch the lock client when it is `true`. The
   hint is `true` when Phosphor ended while the session was locked. Phosphor tries the lock command up to eight more
   times. When no lock client locks the session, it clears the hint, and the session stays open.
7. Discover and launch XDG autostart entries from `$XDG_CONFIG_HOME/autostart` and `$XDG_CONFIG_DIRS/autostart`.

When `QT_QPA_PLATFORMTHEME` is unset, Phosphor defaults it to `xdgdesktopportal` so Qt applications route file dialogs to
Lambent. Any host or `startup.environment` value overrides this default.

Before system suspend, `PrepareForSleep(true)` checks whether `ext_session_lock_v1` is already active. When unlocked and
`session.lockBeforeSleep` is `true`, Phosphor launches `session.lockCommand`. When already locked, Phosphor skips
launching a duplicate lock command. Phosphor holds the sleep delay inhibitor until `ext_session_lock_v1.locked` latches
on all outputs or the 2000 ms timeout expires. On `PrepareForSleep(false)`, Phosphor turns all outputs back on, notifies
user activity, and re-acquires the delay inhibitor.

Phosphor sets the logind `LockedHint` when the lock is on all outputs, and clears it after the unlock. Tools such as
`loginctl show-session` read it.

While the session is locked, only the lock surfaces get input. Phosphor still records which window is active, with the
same focus rules as in an unlocked session. A window that opens behind the lock screen and may take the focus gets it
after the unlock. Until then, no window gets a key, the pointer or the activated state.

A layer surface that had the keyboard before the lock, such as an open quick terminal, gets it back after the unlock. It
must still show and take the keyboard. It does not get the keyboard back when a window took the focus during the lock,
such as a window that opened. A window that only replaces one that closed or hid does not count. A fullscreen window on
its output also keeps the keyboard, unless the surface is on the `overlay` layer or asks with `exclusive`.

A layer surface can also ask for the keyboard with `exclusive` during the lock. The last one that asked comes before the
surface that had the keyboard, also when it is `on_demand` by the unlock. Only a window that takes the focus after the
surface gave up `exclusive` gets the keyboard instead.

When you still hold a key at the unlock, such as Return of the password, no window and no layer surface gets a key event
for it.

### When the lock client dies

When the lock client dies, the session stays locked, also when it dies before the lock is complete. All outputs are
black, and no window gets input. Phosphor then starts `session.lockCommand` again. It makes up to eight tries in about
two minutes, and the wait between them grows from 1 s to 32 s. The next lock client takes over the lock. You unlock the
session as usual. The restart also runs at once after a system resume.

A lock client that lives keeps the lock, also when it does not answer. A second lock client then gets `finished`. Only
the current lock client can unlock the session.

When no lock client takes over, the session stays locked. `phosphorctl` has no command that unlocks it. To get back in:

1. Switch to a different VT, such as `Ctrl+Alt+F3`, and log in.
2. Set `PHOSPHOR_SOCKET` to the socket of the locked session, `$XDG_RUNTIME_DIR/phosphor-<WAYLAND_DISPLAY>.sock`.
3. Start the program that locks the session when it does not run. With the default lock command, that is
   `systemctl --user restart lambent.service`.
4. Run `phosphorctl call session.lock`. It starts the lock command again, and reports an error when the command does not
   start. A success says only that the command started.

You can also bind a key to the action `lock` with `allowWhenLocked` set to `true`. It starts the lock command again from
the black screen.

Each lock client can take over the lock, so a different one works too, such as `swaylock` in `session.lockCommand`. When
you start a lock client by hand and it dies, Phosphor starts the one in `session.lockCommand`. An empty
`session.lockCommand` is not valid, and Phosphor then uses the default.

A program of the same user can take the place of a lock client that died. It can then unlock the session, or show a
false lock screen that reads the password. Such a program has the rights of the user already. Sandboxed programs that
use the security context protocol cannot see the lock protocol.

On shutdown, Phosphor stops `phosphor-session.target` and unsets `WAYLAND_DISPLAY`, `DISPLAY`, `XAUTHORITY`,
`PHOSPHOR_SOCKET`, `PHOSPHOR_PLACEMENT_SOCKET`, and any Phosphor-defaulted `QT_QPA_PLATFORMTHEME` from the
`systemd --user` environment.

## Window session persistence

Phosphor advertises `xdg_session_manager_v1` v1 so clients can restore toplevel placement across application and
compositor restarts. Phosphor saves session records atomically with mode `0600` to
`$XDG_STATE_HOME/phosphor-works/phosphor/sessions.json` (or `$HOME/.local/state/phosphor-works/phosphor/sessions.json`
when `XDG_STATE_HOME` is unset or relative). In `--test-mode`, persistence stays in memory unless `XDG_STATE_HOME` is
explicitly set.

Each saved toplevel record stores the output name, workspace UUID and number, logical geometry, and floating, maximized,
fullscreen, minimized, and tiled flags. When a saved output is absent at restore time, Phosphor falls back to the
primary or first enabled output. It then clamps the restored geometry to that output's usable area. Updates debounce
over a 500 ms timer and flush immediately on session removal, session destruction, or compositor shutdown.

## Monitor changes at run time

A display tool can change the monitors with `wlr-output-management` (for example `wlr-randr` or `wdisplays`). Phosphor
keeps such a change in `$XDG_STATE_HOME/phosphor-works/phosphor/outputs.json`, beside `sessions.json`. It never writes
the change to `config.json`. A Phosphor that runs in a window or headless keeps no change. In `--test-mode`, Phosphor
keeps changes only when `XDG_STATE_HOME` is explicitly set.

- Each set of connected monitors has its own mode, position, scale, transform, on or off state and adaptive sync. The
  connector name, make, model and serial number identify a monitor.
- The values apply at the start, when a monitor comes or goes, and after a reload of the configuration.
- A value in an `outputs` entry of `config.json`, or in the active entry of `displayProfiles`, wins. The kept values
  fill what the entry does not set. They win over `display.newOutputFallback`.
- The configuration cannot turn every connected monitor off, also not with `config.set`. The primary monitor then stays
  on, or else another one, and a notification gives the reason. When a monitor comes that the configuration leaves on,
  this one goes off. The entries in the file stay as they are.
- A monitor with `mirrorOf` follows the monitor that it mirrors, and its kept position has no effect. Phosphor also
  keeps which monitor another one mirrors.
- A monitor that does not have its kept mode uses its preferred mode. When the hardware refuses the configuration of a
  set, the monitors stay as they are. Phosphor logs a warning in both cases.
- When the kept values turn all monitors off, Phosphor turns on each monitor that `config.json` does not turn off. It
  does the same when the last monitor that is on goes away. When the hardware then refuses the kept modes, the monitors
  use their preferred modes. When it refuses those too, Phosphor tries each monitor alone, and then the other modes.
- A monitor that a display tool turns on without a mode gets its kept mode.
- The setters of the `outputs` IPC target change a monitor for the session only. But the next change of a display tool
  keeps the whole present state of the set. A monitor that was off before that change keeps its kept mode.
- `outputs.configure` changes several monitors in one step. With `persist`, Phosphor keeps the state after
  `outputs.confirm`, or at once with a `revertAfter` of 0. It then also keeps a VRR mode, HDR, SDR brightness and the
  primary monitor from these calls. When a monitor comes or goes before the confirmation, Phosphor keeps nothing.
- Without `outputs.confirm`, the old state comes back after `revertAfter` seconds. A later choice of the user or of a
  display tool stays. While another virtual terminal is active, the old state comes back when Phosphor is active again.
  A reload of the configuration leaves the monitors as they are until then. They get the new configuration when the old
  state is back. After `outputs.confirm`, they get it with the next reload.
- `outputs.applyProfile` changes all monitors to an entry of `displayProfiles` in the same way. `outputs.confirm` then
  saves only `activeDisplayProfile`. The kept values do not change, and they fill what the profile does not set. The
  settings for the night light, direct scanout, `vfrIdle` and the HDR luminance change with the confirmation. The place
  that `display.newOutputFallback` gives a monitor without an entry also comes then. An error of the confirmation saves
  nothing, and the old state comes back.
- `outputs.configure` before the confirmation takes the place of the profile, so the profile does not become active.
  Another setter does not, and the confirmation can give the monitor the values of the profile again.
- A reload of the configuration ends the wait for a profile, and the configuration counts. The same happens when its
  active profile or the entries of the outputs change, or when the profile that waits goes away.
- `outputs.saveProfile` saves the present state as a profile, also changes that wait for a confirmation. It does not
  make the profile the active one, unless `activeDisplayProfile` already has this name. With `replace`, the entries of monitors that are not connected go away, also those
  that you wrote.
- `outputs.setEnabled` and `outputs.configure` never turn the last monitor off. When the last monitor with a picture
  goes off or away, the monitors that `outputs.setPower` made dark come on.
- While the session is locked, input always turns dark monitors on, also after `outputs.setPower` with `wake=false`. The
  lock ends `wake=false`, so after the unlock it applies only when a command sets it again. A monitor that could still
  show the desktop stays dark until the unlock, the end of a sleep, or a command that turns it on.
- A monitor that went off during the lock comes on with the first input after the unlock.
- A program can make monitors dark with `wlr-output-power-management`. It decides when they come on again. When
  the program ends or destroys its object, the next input turns them on. They stay dark while another program that
  also made them dark still runs. To keep a monitor dark, use `outputs.setPower` with `wake=false`.
- The kept mode, place, scale and transform include the values of an `outputs` entry. They stay when you remove the
  entry. Use a display tool to change them.

## Configuration

Phosphor reads JSON configuration from `--config <path>` or `$XDG_CONFIG_HOME/phosphor/config.json`. When the file is
missing, Phosphor uses the defaults.

A notification tells a mistake in this file and in the settings file and the rules file of the placement engine. It
names the file and the reason, and for a syntax mistake also the line. For a wrong value, Phosphor keeps the value in
use, or takes the default at the start, and every other change counts. When it cannot read a file, it keeps everything
that is in use, or takes the defaults at the start.

A wrong entry of a list, for example of `binds` or `outputs`, a wrong variable of `startup.environment`, or a wrong rule
keeps its version from before. An entry without one is left out. All other entries count. A list of plain values, for
example `plugins.paths` or `workspaces.names`, is one value, so one wrong item counts for the whole list. Phosphor finds
the version from before by the `id` or the shortcut of a key binding, the variable, the name of an output or a display
profile, the `namespace` of a layer rule, the `gesture`, the `switch`, and the name and numbers of an input device. A
save with both kinds gives two notifications.

`config.validate` lists the mistakes and the unknown keys of a file. `config.schema` gives each key with its type, its
range or its allowed words. The notification comes when Phosphor reads the file.
With `configWatchReload` set to `false`, that is only at the start and after a reload. The message waits until a
notification server runs and until the session is unlocked. A mistake from the time of the lock gives a notification
only when it is still in the file. A message that already waits for a server also comes when the file is correct again.

| Section | Keys | Default |
| --- | --- | --- |
| `decorations` | `mode` (`server`, `client`, `auto`), `enabled`, `compact`, `titleBarHeight`, `borderWidth`, `inactiveBorderWidth`, `cornerRadius`, `cornerRadii`, `activeTitleColor`, `inactiveTitleColor`, `activeBorderColor`, `inactiveBorderColor`, `shadowEnabled`, `shadowRadius`, `shadowOffsetX`, `shadowOffsetY`, `shadowColor`, `leftButtons`, `rightButtons`, `decorationTheme`, `borderPack`, `shadowPack`, `surfacePackPaths`, `packParameters` | `server`, `phosphor` preset: 36 px title bar (30 px compact), 1 px floating / 2 px active tiled border, 14 px floating / 10 px tiled / 0 px maximized radii, floating shadows on |
| `input` | `focusPolicy`, `raiseOnClick`, `raiseOnFocus`, `xkbLayout`, `xkbVariant`, `xkbOptions`, `repeatRate`, `repeatDelayMs` | `click`, `us`, 25 keys/s, 600 ms delay |
| `binds` | Array of `{ "id", "combo", "action", "command", "submap", "allowWhenLocked", "repeat", "onRelease", "inhibitBypass", "disabled" }` objects | Built-in session defaults when `binds` is omitted (CLI `--bind` entries stay active across reloads) |
| `useDefaultBinds` | Boolean controlling whether built-in session keybinds load alongside `binds` | `true` when `binds` is omitted, `false` when `binds` is present |
| `gestures` | `swipe3Horizontal`, `swipe3Vertical`, `swipe4Horizontal`, `swipe4Vertical`, `swipeDistancePx`, `pinchThreshold`, `invertHorizontal`, `invertVertical`, `bindings`, `dndEdgeWorkspaceSwitch`, `dndEdgeDelayMs`, `hotCorners`, `screenEdges`, `hotCornerDelayMs`, `hotCornerCooldownMs`, `hotCornerBarrierPx` | 3-finger horizontal `scrolling-pan`, 4-finger horizontal `workspace-switch`, 4-finger vertical `overview`, DnD edge switching on (450 ms), hot corners opt-in (`none`) |
| `workspaces` | `dynamic`, `count`, `mode` (`global`, `per-output`), `wrap`, `names` | `true`, 4 (used when `dynamic` is `false`), `global`, `false`, no names |
| `xwayland` | `enabled` (startup only), `scaleMode` (`app`, `compositor`, `unscaled`) | `true`, `app` |
| `session` | `lockCommand`, `lockBeforeSleep`, `idleLockTimeoutSec`, `idleDpmsTimeoutSec` | `["lambentctl", "call", "lock.lock"]`, `true`, 300 s, 600 s (0 and 0 in `--test-mode` and `--kiosk`) |

The settings pages have no control for `decorations.packParameters`, `gestures.pinchThreshold`,
`gestures.hotCornerCooldownMs`, `layerRules` and the `calibrationMatrix` of a tablet or a touch screen. Set these keys
in the file. The settings pages keep them.

Explicit CLI flags override loaded configuration values at startup. `SessionManager` enforces `idleLockTimeoutSec`
and `idleDpmsTimeoutSec` through internal `ExtIdleGlobal` watchers (0 disables a timer), and `config.list` and
`session.status` expose both values.

A shell can run the idle times itself with `session.claimIdle`. Phosphor then keeps its two watchers off, so only one
program locks the session and turns the outputs off. The claim belongs to the connection that made it. When the shell
ends or loses the connection, the two times of Phosphor start again from zero. Outputs that are dark at the claim stay
dark until the next input. `session.status` gives `idleClaimed` and `idleClaimedBy`, and the event
`session.idleClaimChanged` tells that they changed. `fullSession` of `session.status` is false in a nested session, a
test and a kiosk. A shell must not suspend the computer there.

When the settings module of Lambent is installed, the page Session does not show the two times while a program claims
them. Without a claim, the times of Phosphor run, so the page shows them. The page Appearance does not show the portal
color scheme when that module is installed.

## Workspaces

The workspaces are one row. By default they are dynamic. The row always has one empty workspace at its end, and another
empty workspace goes away when you leave it. A workspace with a name or a pin stays when it is empty. Set `dynamic` to
`false` for a fixed number of workspaces, which is `count` (1 to 32). The row can have more: a workspace that you create
stays, and a smaller `count` removes only empty workspaces that you do not look at.

With `mode` set to `per-output`, each output has a row of its own. `wrap` lets the step after the last workspace go to
the first one. `names` lists the workspaces that always exist, in their order at the start of the row. It has at most 32
different names of up to 128 bytes. With a row for each output, a new one of them goes to the primary output. An empty
workspace that has placement settings of its own, for example a layout, stays while another workspace follows it.

`workspaces.list` gives each workspace with its `number`, the 1-based place in the order, and its `name`. The name is an
empty string when the user gave none. The `ext-workspace-v1` protocol cannot show that a workspace has no name, so it
gets the number as its name there.

`activeOutput` of `workspaces.liveSnapshot` is the output of the active window, or the one below the pointer when no
window is active. The event `workspaces.activeOutputChanged` gives the name of the output when the pointer goes to
another one while no window is active. Read the snapshot again when another window is active, or when the active window
moves to another output.

`workspaces.list` and `workspaces.layoutMode` give `parts` too. It has the `id` and the `layoutMode` of each part of a
split output, and it is empty when no output is split. `workspaces.setLayoutMode` sets the mode on all outputs that the
workspace uses, and on all of their parts. It also turns on the parts that the user turned off with a key or in the
overview. A mode other than `default` and `off` also turns on an output or a part where the settings turn that mode off
for this workspace.

The `layoutMode` of a part is `off` when all placement modes are disabled there. The `mode` of `workspaces.layoutMode`
and the `layoutMode` of `workspaces.list` say what runs on the workspace, and they give `default` when no mode runs.
`assignedMode` gives `off` for a workspace that is off. After a restart it gives `default` for such a workspace, and
the parts still give `off`. The assignment states of the placement service give `off` also when only the mode that the
workspace uses and snapping are disabled.

| Verb | Description |
| --- | --- |
| `workspaces.settings` | The settings that apply now: `mode`, `dynamic`, `count`, `wrap`, `names`, `privateTags` and `redactionMode`. |
| `workspaces.create` | Create a workspace. Without a name and with dynamic workspaces, it gives the empty one at the end of the row. |
| `workspaces.rename` | Give a workspace a name until the session ends. An empty name takes the name away. |
| `workspaces.setPinned` | Keep a workspace when it is empty, or stop that. |

## Placement engine settings

The placement engine keeps its settings in a second file, `$XDG_CONFIG_HOME/phosphor-works/phosphor/config.json`. These
settings control snapping, tiling, scrolling, gaps and layouts. While the engine runs, `config.list` and
`config.diagnostics` give the path of this file as `engineConfigPath`.

Snapping takes precedence over tiling. A screen with no layout assignment of its own uses snapping while
`Snapping.Enabled` is `true`, which is the default. To tile every screen by default, turn snapping off and turn tiling
on:

```json
{
  "Snapping": { "Enabled": false },
  "Tiling": { "Enabled": true }
}
```

To tile some screens only, keep snapping on and assign a tiling layout to those screens.

A minimized window gives its space to the other windows of a tiling or scrolling layout. When the window is shown again,
it takes its place back.

Phosphor keeps the size and the place that a window has of its own before it gets a tile, a column or a zone. A window
that floats goes back to them. A window that the user drops outside of the layout gets that size at the pointer. The
snapping setting for the old size of a window can turn this off for a zone. The size of the zone is then its own. When
the user changes the size or the place of a floating window, that is its own one from then on. It stays over a restart.

Snapping, tiling and scrolling each keep their own float of a window on a workspace. A float in one of them does not
change what the others know of the window. A tiling or scrolling layout that does not know the window yet starts from the
float that the user made in snapping. A window that only had no zone, or that the user dragged out of one, gets a tile
there. The session keeps this difference. A window that joins a tab group takes the state of the group.

In a workspace that snaps, a window goes back to the zone that the last window of its application had there. This works
after the window closes and after a restart of the session. A window that the user floated goes back to its old place and
floats. The window opens in its place directly, and the first size that the client gets is the one of the zone. When
Phosphor does not know the own size of a window, the client chooses that size first.

A window opens on the workspace in view, unless a window rule names another one. It stays free when its old zone or its
old output no longer exists. A maximized window opens maximized, and goes to its zone when the user restores it. Dialogs,
windows with a parent, fullscreen windows and windows that stay above the others open where they are. The settings for
the return of windows, the last zone and the empty zones apply here as well, and so do the window rules.

## Input triggers and default session keybinds

Phosphor supports lone modifier tap binds such as `Super`, `Super_L`, or `Super_R`. A modifier tap fires on key
release only when no other key, pointer button, scroll, or gesture occurs during the press.

When `config.json` omits `binds`, Phosphor installs these default session keybinds and exposes them through `binds.list`:

| Combo | Action or command |
| --- | --- |
| `Super` | Native compositor `overview` toggle |
| `Super+space` | `lambentctl call launcher.toggle` |
| `Super+d` | `lambentctl call dashboard.toggle` |
| `Super+l` | `lambentctl call lock.lock` |
| `Super+c` | `lambentctl call panels.toggle quick-settings` |
| `Super+Escape` | `lambentctl call panels.toggle power` |
| `Super+slash` | `lambentctl call cheatsheet.toggle` |
| `Super+1` to `Super+9` | Show the workspace with that number |
| `Super+Shift+1` to `Super+Shift+9` | Move the window to that workspace |
| `Super+Ctrl+Up`, `Super+Ctrl+Down` | Show the previous or the next workspace |
| `Super+Ctrl+Alt+Page_Up`, `Super+Ctrl+Alt+Page_Down` | Move the window to the previous or the next workspace and go there |
| `Alt+Tab`, `Alt+Shift+Tab` | Switch windows, with the last used window first. From the desktop icons, the first step goes back to the last used window. An open dialog that blocks its window takes the place of the window |
| `Alt+Above_Tab`, `Alt+Shift+Above_Tab` | Switch the windows of the app. `Above_Tab` is the key above Tab in each keyboard layout |
| `Super+Tab`, `Super+Shift+Tab` | Focus the next or the previous window |
| `Super+Shift+D` | Give the keyboard to the desktop icons of the active output, or back to the last used window. A fullscreen window on that output keeps the keyboard |
| `Alt+F4` | Close the window |
| `Super+Page_Up`, `Super+Page_Down` | Maximize or minimize the window |
| `Super+Return` | Open a terminal with `xdg-terminal-exec`, or with `afterglow` when that program is not there |
| `XF86AudioRaiseVolume`, `XF86AudioLowerVolume`, `XF86AudioMute`, `XF86AudioMicMute` | Change the volume by 5 percent, or turn the sound or the microphone off and on, with `lambentctl call audio.changeVolume`, `audio.toggleMuted` or `audio.toggleInputMuted`. Without Lambent, use `wpctl` |
| `XF86AudioPlay` | Pause the player of the media panel, or start it again, with `lambentctl call media.playPause` |
| `XF86AudioPause` | Pause that player with `lambentctl call media.pause`. The key never starts it |
| `XF86AudioNext`, `XF86AudioPrev`, `XF86AudioStop` | Go to the next or the previous track, or stop the player, with `lambentctl call media.next`, `media.previous` or `media.stop` |
| `XF86MonBrightnessUp`, `XF86MonBrightnessDown` | Change the brightness by 5 percent with `lambentctl call brightness.change`. Without Lambent, use `brightnessctl` |

Lambent also shows the new volume or brightness on the screen. The keys use `wpctl` or `brightnessctl` only when the call
did not reach a function of Lambent. After another error or a timeout they do nothing more, because the change can be
made already.

The keys for the volume, the brightness and the player also work while the session is locked. The keys for the player do
nothing without Lambent.

The placement engine adds its own keys, which the placement settings change. Its key for the shortcuts opens the
cheatsheet of Lambent. The sheet of the engine opens only when Lambent does not run or cannot show its own.

When two binds have the same key, the first one in this order runs: a bind of your configuration, a key of the
placement settings, a default bind. A default bind never runs for a key that has another bind, also when that bind does
not run because the session is locked.

Set `"binds": []` or `"useDefaultBinds": false` to disable default binds. Set `"useDefaultBinds": true` alongside
`binds` to override individual defaults while keeping the remaining entries. Set `"disabled": true` on a bind entry
with a matching `combo` or `id` to remove one default bind without replacing it.

Touchpad gestures mapped to `overview` scrub `overviewProgress` interactively during swipe or pinch updates and commit
or revert on gesture end. Unmatched swipe axes and pinch directions replay cleanly to the focused Wayland client.
Add `gestures.bindings` entries with `"gesture": "swipe:3:up"` or `"gesture": "pinch:3:in"` to bind custom actions or
commands.

Hot corners (`gestures.hotCorners.topLeft`, `topRight`, `bottomLeft`, `bottomRight`) default to `none` so users opt in
explicitly. Phosphor triggers only outer output corners and latches each corner until the pointer leaves a hysteresis
zone. It suppresses triggers during session lock, grabs, fullscreen views, or shortcut inhibits.

## IPC targets

The page [phosphorctl.md](phosphorctl.md) and `man phosphorctl` list each function and event of the compositor and the
placement engine, with the arguments and the errors. It leaves out only `test`, the target of `--test-mode`.
In bash, zsh and fish 4 or later, the Tab key completes the functions, arguments and values of
the running Phosphor. The CMake option `PHOSPHOR_ZSH_COMPLETION_DIR` sets the folder of the zsh script.

The tables in `src/ipc/ipctables_*.cpp` describe the functions and events of the compositor. The library
`phosphor-placement-ipc` describes those of the placement engine. `test_ipc_contract` compares both with
`docs/phosphorctl.schemas.json`. The build makes the man page from that file and `src/ctl/phosphorctl.program.json`.
After a change of a function, write the file and then the page:

```bash
cmake --build build --target test_ipc_contract
PHOSPHOR_WRITE_SCHEMAS=1 ctest --test-dir build -R test_ipc_contract
cmake --build build --target phosphorctl_page
```

Each function that fails sends an error with a code and a reason. `phosphorctl` then exits with an error status.
`INVALID_ARG` names the argument in its detail. A function that gets the value that is already set succeeds.
`windows.focusDirection` and `workspaces.activateDirection` answer `{"changed": false}` at the end of the row.
`config.reload` of a file with an error sends `INVALID_CONFIG` with the diagnostics.
`binds.setSubmap` takes a submap that a bind has. An empty name goes back to no submap.

`binds.run` runs an action as a key binding does, and `binds.actions` lists each action with its arguments:

```bash
phosphorctl binds run "workspace 3"
phosphorctl binds run switch-app-windows
```

The answer has `changed`, which is false when there was nothing to change. `quit` also needs true for
its second argument `confirm`. An action of a plugin runs with `plugins.invoke`, and `binds.run` cannot start a
program.

### Events of the state

These events tell each change of a state, also one from a key binding, the configuration or a window. Several changes in
one turn of the event loop give one event. A change that ends at the state that the last event told gives none.

| Event | What changed |
| --- | --- |
| `input.layoutChanged` | The active keyboard layout |
| `input.statusChanged` | The list of the layouts, a setting of the cursor, the focus or touch, or the touch capability and device count |
| `input.deviceAdded`, `input.deviceRemoved` | The input devices |
| `workspaces.tagsChanged`, `workspaces.settingsChanged` | The tags, or the settings of the workspaces |
| `effects.statusChanged` | The settings of the effects |
| `accessibility.changed` | The magnifier, a color filter or the reduced motion |
| `session.activeProjectChanged` | The project session that was saved or restored last |
| `windows.stackingChanged` | The order of the windows |

`effects.reloaded` comes after each reload of the window rules or the effect packs, also when no value changed. The
field `fullscreen` of an output tells that a fullscreen window covers it, and `outputs.outputChanged` tells a change.

### Placement

The targets `placement`, `screens`, `desktops`, `strip`, `layouts`, `assignments`, `rules`, `settings` and `overlay` are
those of the placement engine. Each program that runs this engine has the same ones, for example:

```bash
phosphorctl call placement.windows
phosphorctl call layouts.list
phosphorctl call placement.toggleFloating --arg windowId=active
```

They are also on a socket of their own, `$XDG_RUNTIME_DIR/phosphor-placement-<WAYLAND_DISPLAY>.sock`. A client that
works with each host of the engine connects to it. `PHOSPHOR_PLACEMENT_SOCKET` names another path. Phosphor sets it for
the programs that it starts. When another process has the socket, Phosphor logs an error and runs without it. This also
occurs when you start Phosphor in a terminal of another Phosphor session, unless you unset the variable first.

### Calls while the session is locked

The schema of each target (`phosphorctl schema TARGET`) gives the lock class of each function.

| Class | What the function does | Functions |
| --- | --- | --- |
| `allowed` | The same as in an unlocked session | `accessibility.*`, `input.*`, `shortcuts.*`, `binds.submap`, `binds.actions`, `session.lock`, `session.inhibitIdle`, `session.releaseIdle`, `session.claimIdle`, `session.activeProject`, `outputs.list`, `outputs.setPower`, `outputs.layers`, `effects.status`, `effects.packs`, `effects.overviewState` |
| `reduced` | An answer leaves out the private fields, if it has any. An action does only the allowed part | `session.status`, `session.inhibitors`, `session.captures`, `windows.list`, `windows.get`, `windows.listGroups`, `windows.listPortals`, `windows.listScratchpads`, `workspaces.list`, `workspaces.settings`, `workspaces.listTags`, `workspaces.liveSnapshot`, `plugins.status`, `plugins.list`, `binds.setSubmap` (only the empty name), `binds.run` (only the actions with `allowedWhenLocked` in `binds.actions`), `effects.setOverview` (only `false`) |
| `refused` | Nothing. The error is `SESSION_LOCKED` | All others |

The table does not have the targets of the placement engine. Their queries work while the session is locked, except
`rules.list`, `rules.get` and `settings.runningWindows`. Their actions are refused, except `overlay.hide`. An answer has
no title of a window and no setting with a path.

While the session is locked, the answers and events of `windows` and `workspaces` have no `title`, `windowTag` or
`windowDescription`. After the unlock, `windows.windowMetadataChanged` comes for each mapped window.
`workspaces.settings` has no `privateTags` and no `redactionMode` then. When these settings change while the session is
locked, `workspaces.settingsChanged` comes again after the unlock.
`session.inhibitors` has no `reason`. When it left one out, `session.idleChanged` comes after the unlock.
`session.systemBell` never has the title of the window. With `--test-mode`, the `test` target works also while the
session is locked, and `test.dump` then leaves out the same fields.

While the session is locked, no answer has the path of a file, except those of the `test` target. `session.status` has
no `ipcSocketPath` and no `lockCommand`. `plugins.status` has no `paths`, and no plugin has its `path` or `lastError`.
When an answer left something out, `session.lockedChanged` or `plugins.changed` comes after the unlock.

An event never has the path of a file. The functions give it, such as `config.list` after `config.reloaded` and
`binds.list` after `binds.reloaded`.

The `version` field of `session.status` is the version of the running compositor. After an update, it can differ from
`phosphorctl --version` until the next login.

### One setting of the configuration

`config.get` gives the value of the configuration, the default, and whether the file has the value. `config.set`
changes one setting, saves it and applies it, and `config.unset` goes back to the default. A path has the sections and
the name of the setting:

```bash
phosphorctl call config.get display.vrr
phosphorctl call config.set display.vrr fullscreen
phosphorctl call config.set effects.blurRadiusPx 20 false
phosphorctl call config.unset display.vrr
```

With `false` as the last argument, the change is temporary. It ends at the next reload of the configuration that
finds no syntax mistake.

- All other values in the file stay, also a key that Phosphor does not know and a change that another program saved.
  Old names in the same group become the new ones.
- `config.unset` also removes a section that gets empty. Without a setting in `display.newOutputFallback`, the rule for
  new outputs is off.
- No reload is necessary, so `config.set` and `config.unset` work with `configWatchReload` set to `false`.
- A list, for example `binds`, is one value. A list in `binds` turns the built-in key bindings off, unless
  `useDefaultBinds` is `true`.
- A wrong value gives an error with the reason, and nothing changes.
- A faulty file gives the error `INVALID_CONFIG`, and Phosphor does not write over it. This is a file with a syntax
  mistake, an empty file, or one where a section of the path is no object. A temporary change does not need the file.
- When another program uses the file for more than 100 ms, the change gives `WRITE_FAILED`, and nothing changes.
- A change leaves what other functions set for other settings, for example the zoom from `accessibility.setZoom`.
  `config.get` does not give such a value.
- `display.hdr` and `display.sdrBrightnessNits` go to each output. A value in its `outputs` entry wins, and
  then one that the user kept with `outputs.configure`. For an output without an entry, `display.newOutputFallback.hdr`
  also wins over `display.hdr`.
- `outputs`, `displayProfiles` and `activeDisplayProfile` change the outputs whose entry is another one. If this set of
  monitors has stored values, they apply again for all outputs, together with the values of their entries. When an entry
  goes away and no value is stored, the mode, the scale, the rotation and the place of the output stay, unless
  `display.newOutputFallback` sets them. So an output that was a mirror stays at the place of its source.
- `render.primaryGpu`, `xwayland.enabled`, `startup.execOnce`, `startup.xdgAutostart` and `input.numlockOnStartup`
  apply at the next start of Phosphor. `render.explicitSync` applies to programs that start after the change.
- `display.newOutputFallback` applies to the next new output and to an output whose entry goes away. At the next reload,
  it applies to each output without an entry.
- `input.touch.outputName` maps touch screens to a named output. `input.touch.calibrationMatrix` sets a 6-number
  calibration matrix for touch screens. An `input.devices` entry can set `outputName` and `calibrationMatrix` for a
  matching touch screen or drawing tablet. A matching device entry wins over `input.touch` and `input.tablet`. When no
  output name matches, a touch screen uses the output that libinput reports, else the focused, primary, or first
  enabled output.

`config.changed` gives the paths of the settings that got another value, also after a reload. `input.devices` gives the
settings that count for each device in `settings`.

### Reload of the configuration

Call `config.reload` to reload the JSON file live. The targets `config` and `binds` broadcast their `reloaded` event
after Phosphor applies the configuration again. `config.reload` also reads the files of the placement engine again: its
settings, rules, layouts, templates and tiling scripts. `config.reloadEngine` reads only those. An engine setting that
changed in the last 500 ms and is not saved yet keeps its new value.

Phosphor watches the JSON file and those files. It reloads a file after a change, unless `configWatchReload` is
`false`. It does not do this while the session is locked, and reads the changed files after the unlock. The settings app
only writes the files, so its saves follow the same rule: they apply at once, or with the next reload when
`configWatchReload` is `false`. A change of the JSON file that sets `configWatchReload` back to `true` applies the whole
file without a reload.

When a `reload-config` bind with `allowWhenLocked` runs in a locked session, the `startup.execOnReload` commands run once
after the unlock.

## Test mode

`--test-mode` registers the `test` IPC target with `test.capture`, `test.dump`, `test.setDebugMode`, `test.renderNow`,
`test.recordStart`, and `test.recordStop` (see [capture-and-display.md](capture-and-display.md#test-recording)). It
also exposes virtual touch calls: `test.setTouchConnected`, `test.touchDown`, `test.touchMotion`, `test.touchUp`,
`test.touchFrame`, and `test.touchCancel`. Connect the touch screen with `test.setTouchConnected` before the first
touch. An app listens for touches only after Phosphor announces a touch screen. The `target` field of `test.touchDown`
is `client`, `compositor`, or `none`. When it is `none` directly after the connection, release the touch and try again.
Test mode also changes three defaults, so that a
test does not depend on animation timing or on how long it runs, and does not touch the user's desktop:

- Without a config file, test mode keeps the animations of windows and overlays off, also after `config.reload` and
  placement setting changes. Pass `--animations` to keep them on.
- Test mode turns the idle lock and idle DPMS timers off. A timer stays off unless the config file sets its key,
  `session.idleLockTimeoutSec` or `session.idleDpmsTimeoutSec`. A headless test session has no input that can wake
  it. With the normal defaults, it locks after 5 minutes and its outputs stay black after 10 minutes. The Session
  page of the settings app writes both keys, so applying that page in a test session turns the timers on again.
- By default, a screen reader cannot read Phosphor in test mode, and Phosphor shows no notifications. The session bus
  can be the bus of the user. To turn both on, pass `--session-bus` on a private session bus, such as that of a nested
  session.

With `--session-bus`, Phosphor checks `DBUS_SESSION_BUS_ADDRESS` before it connects to any bus. It exits when it
refuses the address:

| `DBUS_SESSION_BUS_ADDRESS` | Result |
| --- | --- |
| Unset | Refused |
| A path that is the same socket as `$XDG_RUNTIME_DIR/bus` or `/run/user/UID/bus`, also through a symbolic link | Refused |
| `unix:abstract=`, `tcp:`, another transport, or a path under `/tmp/dbus-` | Refused, unless `PHOSPHOR_PRIVATE_SESSION_BUS` has the same address |
| Another `unix:path=` socket | Accepted |

A bus of `dbus-launch` can have any address of the third row, so a harness confirms its own bus in
`PHOSPHOR_PRIVATE_SESSION_BUS`. Without `--test-mode`, Phosphor ignores `--session-bus` and `--animations` and prints a
warning.

## Kiosk mode

Pass `--kiosk` to run one client program in an isolated compositor session, such as a `greetd` greeter.

```sh
phosphor --kiosk -- lanthorn [args...]
```

Put the client command and its arguments after `--`. Phosphor exits with status `2` when `--kiosk` has no command or
when `--session` is also set. You can combine `--kiosk` with `--test-mode` for headless or nested tests, and with
`--config <path>` for a custom file.

### Disabled features

Kiosk mode disables desktop session services, default keybinds, default gestures, and persistent state so the client
runs alone.

- Full session integration stays off, even on the `drm` backend. Phosphor skips `systemd --user`, D-Bus environment
  export, `phosphor-session.target`, XDG autostart, startup commands, `systemd-logind`, and
  `org.freedesktop.ScreenSaver`.
- Phosphor ignores `$XDG_CONFIG_HOME/phosphor/config.json` unless `--config <path>` is set, and does not watch config
  files for reload.
- Default session keybinds stay off (`useDefaultBinds` is `false`), so shortcuts such as `Super+Return` or `Super` do
  not escape the client.
- Default workspace and overview swipe gestures and drag-and-drop edge workspace switching stay off.
- Idle lock timers stay off, and Phosphor refuses `session.lock`.
- XWayland, Luau plugins, `PlacementController` (`PHOSPHOR_PLACEMENT_SOCKET`), `sessions.json`, and `outputs.json` stay
  off.

### Kiosk IPC targets

In kiosk mode, Phosphor registers only a restricted set of IPC targets on `PHOSPHOR_SOCKET`.

| Target | Allowed functions |
| --- | --- |
| `input` | All functions (`devices`, `cursorThemes`, `status`, `setLayoutGroup`) |
| `accessibility` | All functions (`status`, zoom controls, color filters, `setReducedMotion`) |
| `outputs` | `list` only |
| `session` | `status`, `quit`, `inhibitIdle`, `releaseIdle`, `inhibitors`, `captures` |
| `test` | All functions when `--test-mode` is also set |

Phosphor does not register `binds`, `config`, `effects`, `plugins`, `shortcuts`, `windows`, `workspaces`, or placement
targets. Calls to unregistered targets fail with `NO_SUCH_TARGET`. Calls to restricted functions on `outputs` or
`session` fail with `NOT_SUPPORTED`.

### Client lifecycle and environment

Phosphor starts the kiosk client after the Wayland socket and IPC socket are ready.

- The child environment sets `WAYLAND_DISPLAY`, `PHOSPHOR_SOCKET`, and `XDG_SESSION_TYPE=wayland`, and keeps
  `GREETD_SOCK` when present.
- Phosphor removes `QT_QPA_PLATFORM` when its value is `phosphor`, and removes `PHOSPHOR_PLACEMENT_SOCKET`, `DISPLAY`,
  and `XAUTHORITY`.
- When the client exits normally, Phosphor exits with the same status code.
- When the client crashes or fails to start, Phosphor exits with a non-zero status code.
- When Phosphor receives `SIGTERM`, `SIGINT`, or `session.quit`, it sends `SIGTERM` to the client and waits up to
  3000 ms before sending `SIGKILL`.

## Server-side decorations

Phosphor answers `SERVER_SIDE` to `xdg-decoration-unstable-v1` by default. Clients that do not bind
`zxdg_toplevel_decoration_v1` keep client-side decorations.

The built-in `phosphor` chrome preset matches the Phosphor Window Chrome specification:

- Title bars default to 36 px in comfortable density and 30 px in compact density.
- A tiled window is one with a place in a layout: a tile, a column or a zone.
- Window corners default to 14 px when floating, 10 px when tiled, and 0 px when maximized or fullscreen.
- Outer borders default to a 1 px hairline on floating and unfocused windows, and a 2 px accent focus ring on active
  tiled panes.
- Floating windows cast drop shadows by default. Tiled and maximized windows disable shadows so gutters stay clean.
- Title bar buttons stay quiet at rest and use a neutral hover fill. Only the close button uses the danger tint on hover
  or press. Maximized windows switch the maximize glyph to a restore glyph.
- Urgent windows show a calm danger title bar wash, a danger hairline rim, and a 6 px danger status dot with no text
  badges.
- Tabbed SSD windows render an integrated tab strip inside the single title bar. Each tab supports active accents, inline
  close buttons, urgent dots, and overflow chips.
- The titles have the font and the text size that the shell publishes. The height of the title bar does not follow the
  text size. A larger text stops at three fifths of the height of its bar, tab or chip. The count of the hidden tabs
  stops at three fifths of the height of a tab, and at the width of its chip.
- The overview, the window switcher and the other overlays of the compositor use the same font and text size. In the
  overview, the room for the name of a small workspace follows the text size.

When `decorations.borderPack`, `decorations.shadowPack`, `decorations.surfacePackPaths`, or
`decorations.packParameters` are set, `SurfacePackTheme` resolves those surface packs over the `phosphor` preset.
Explicit `decorations` fields override both the preset and surface pack defaults, and `decorations.decorationTheme`
loads an optional SVG decoration theme pack.

- Per-corner radii (`uint16_t[4]`, clockwise from top-left) subtract corner squares from opaque regions.
- The colors follow the theme that the shell publishes, light and dark, while the session runs. A color in the
  configuration that differs from its default stays.
- A double click on a title bar maximizes the window, and a middle click lowers it. The keys `titlebarDoubleClick`
  and `titlebarMiddleClick` set other actions.
- Maximized views inset content below the title bar and drop rounded corners and shadows. Fullscreen and borderless
  views hide all decoration nodes.
- Clicking title bar buttons closes, maximizes, or minimizes the view. Dragging the title bar starts an interactive
  move, and dragging a border edge or corner starts an interactive resize.

## Limits

| Limit | Value | Behavior at the limit |
| --- | --- | --- |
| `titleBarHeight` | 0 to 128 px | Clamped to the range on config load |
| `borderWidth` / `inactiveBorderWidth` | 0 to 32 px | Clamped to the range on config load |
| `cornerRadius` / `cornerRadii` | 0 to 64 px | Clamped to the range on config load |
| `shadowRadius` | 0 to 128 px | Clamped to the range on config load |
| `shadowOffsetX` / `shadowOffsetY` | -64 to 64 px | Clamped to the range on config load |
| `repeatRate` | 0 to 200 keys/s | Clamped to the range on config load |
| `repeatDelayMs` | 100 to 5000 ms | Clamped to the range on config load |
| `swipeDistancePx` | 40 to 400 px | Clamped to the range on config load |
| `pinchThreshold` | 0.05 to 0.80 (scale delta from 1.0) | Clamped to the range on config load |
| `dndEdgeDelayMs` | 100 to 2000 ms | Clamped to the range on config load |
| `hotCornerDelayMs` | 0 to 2000 ms | Clamped to the range on config load |
| `hotCornerCooldownMs` | 0 to 5000 ms | Clamped to the range on config load |
| `hotCornerBarrierPx` | 0 to 64 px | Clamped to the range on config load |
| `idleLockTimeoutSec` / `idleDpmsTimeoutSec` | 0 to 86400 s | Clamped to the range on config load |
| Sleep lock wait timeout | 2000 ms | Releases the logind delay inhibitor so suspend does not hang |
| Kiosk client shutdown timeout | 3000 ms | Sends `SIGKILL` to the kiosk client if it does not exit after `SIGTERM` |
| Active holds of `session.inhibitIdle` | 256 total | Rejects further calls with `UNAVAILABLE` |
| Active ScreenSaver inhibits | 256 total, 32 per D-Bus peer | Rejects further `Inhibit` calls with `LimitsExceeded` |
| System bell cooldown (`xdg_system_bell_v1`) | 100 ms per client, 50 ms global | Drops excess `ring` requests without protocol errors |
| Tracked system bell clients (`xdg_system_bell_v1`) | 128 clients | Evicts the oldest tracked client entry (LRU) on overflow |
| Saved `xdg_session_manager_v1` sessions | 256 sessions | Evicts the oldest inactive session when full, or returns `no_memory` if all slots are active |
| Saved toplevels per session | 128 toplevels | Evicts the oldest inactive toplevel when full, or returns `no_memory` if all slots are active |
| Session ID and toplevel name length | 1024 UTF-8 bytes | Rejects invalid UTF-8, control bytes, empty strings, or oversized strings with a protocol error |
| Session store file size (`sessions.json`) | 4 MiB | Evicts oldest inactive entries before saving and rejects larger, symlink, or non-regular files on load |
| Active simultaneous touch points | 32 points | Ignores additional touch down events until an active contact releases or cancels |

## Troubleshooting

- If `phosphor` keeps defaults after a config edit, run `phosphorctl call config.list`. Check `lastError` for the JSON
  parse error and byte offset.
- If a media player does not inhibit idle timers, verify `phosphor` runs with `--session`. Then run
  `phosphorctl call session.inhibitors` and look for the player.
- If the session does not lock or the outputs do not turn off by themselves, run `phosphorctl call session.inhibitors`.
  It shows each program that stops the idle time.

## See also

- [xwayland.md](xwayland.md)
- [README.md](../README.md)
