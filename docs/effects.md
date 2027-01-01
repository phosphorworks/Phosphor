<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Effects

This page describes the compositor visual effects, window transformers, workspace streams, tab groups, and shading controls in Phosphor. Users and integrators read this page to configure effects or drive them through IPC.

## Analytic rounded-box shadows

Phosphor renders rounded-box drop shadows in a single fragment pass (`box_shadow.frag`). The shader evaluates a 1D Gaussian error-function integral along the horizontal axis with 4 Gaussian-weighted vertical taps.

Each shadow quad carries an un-offset inner cutout matching the window frame. Pixels inside the cutout discard before blending, so translucent windows never receive interior shadow tint.

## Backdrop blur

Phosphor wires `ext_background_effect_v1` blur regions and explicit scene `NodeKind::Blur` nodes to two blur paths:

- **Static backdrop cache**: Tiled windows sample a per-output cached blur buffer (`optimized_blur_buffer`). Phosphor builds this buffer from the `BACKGROUND` and `BOTTOM` layers only, and rebuilds it only when those layers or the blur radius change. Static blur draws require zero Kawase passes per frame and zero damage expansion.
- **Live backdrop blur**: Floating windows and layer surfaces copy the framebuffer backdrop, run Dual-Kawase passes (`kawase_down.frag`, `kawase_up.frag`), and composite with `blur_composite.frag`. Panels, popouts, and drawers blur the live windows and wallpaper beneath them. Each Kawase pass clamps UV coordinates to texel centers (`[0.5 / tex_w, (valid_w - 0.5) / tex_w]`) to prevent edge bleed. Multi-rect `ext_background_effect_v1` blur regions preserve every clipped rectangle as pairwise-disjoint scissor clips so gaps between disconnected rectangles stay unblurred.

The top and overlay layers keep their blur while an animation or the overview draws the output: a workspace switch, the overview, the desktop peek and a scroll of the strip.

The panels that Phosphor draws itself use the same blur. An overlay item with the property `backdropBlurred` gets one blur node, which follows its place, corners (`backdropRadius`, or `radius`), scale and opacity. Phosphor sets the property to `true` while the blur shows, and the item then uses its glass color. While blur is off, the property is `false` and the item uses its solid color. The chips of tabs that are not current blur the scene behind them too. While the strip scrolls, they are solid. Blur nodes with no other draw between them share one Dual-Kawase pass.

Live backdrop blur uses two-step damage expansion:

1. For each blur from the bottom to the top, expand the damage below it by the blur sampling extent and intersect the result with the blur bounds (`fbDamageClipsPx`).
2. Expand that intersected region again by the blur sampling extent and subtract `fbDamageClipsPx` (`blurPaddingPx`).

When only part of an output is damaged, Phosphor saves `blurPaddingPx` before rendering the expanded backdrop and restores it after compositing the blur. When the full output is damaged, Phosphor skips the save and restore copies.

Direct surface-alpha masking discards blur fragments where the linked surface alpha is at or below `ignoreAlphaThreshold`. Post-blur grading (`blurNoise`, `blurBrightness`, `blurContrast`, `blurSaturation`) runs only when at least one grading parameter differs from its neutral value.

## View transformers and layout transitions

Phosphor stores active view transformers in flat data-oriented arrays ordered by standard z-order:

| Transformer | Z-order | Behavior |
| --- | --- | --- |
| `Transform2D` | 1 | Scales and fades newly mapped windows over `windowAnimMs`. |
| `LayoutCrossfade` | 1 | Captures a GPU snapshot of a window before a programmatic geometry change and crossfades to the new rectangle over `layoutTransitionMs`. The renderer mixes the snapshot and the live content in a layer and draws the result one time, so nothing behind the window shows through. A new target in the middle does not start it again: its end glides to the new target. Cancels immediately when an interactive move or resize grab starts. |
| `Wobbly` | 500 | Simulates a 4x4 damped spring-mass lattice during interactive moves and renders the window as a bicubic Bezier mesh (`wobbly.vert`). The subsurfaces of the window are on the same mesh, and pointer and touch input goes to the place where the mesh shows them. Phosphor draws the window into a layer, and the mesh bends that layer one time. A window that is one sRGB surface with square corners needs no layer on an SDR output. |
| `Blur` | 1000 | Composites static or live backdrop blur behind the linked surface. |

Layout changes, workspace switches, and the overview move with the spring of the design language. A curve that the user sets in the animation settings replaces it.

Phosphor excludes views with active non-opaque transformers from opaque occlusion culling and direct scanout until their animations settle.

## Tab groups and window shading

- **Window shading**: The title bar action `shade` (or a call of `windows.setShaded`) collapses the client body to zero height. The title bar, window buttons, and border stay interactive.
- **Tab groups**: Grouping two or more mapped windows (`windows.addToGroup`) shares one geometry rectangle and shows only the active tab. Removing tabs until one window remains dissolves the group automatically.

## Workspace streams

An animated workspace switch (`workspaceSwitchMs`) renders each participating workspace into a pooled offscreen render target. The workspace overview (`effects.setOverview`) renders the selected workspace into one such target. Phosphor animates overview entry and exit smoothly and completes immediately when reduced motion or a zero duration is active. A window keeps its own animation, such as an open, a morph or a wobble, while a switch, a strip scroll, the desktop peek, the cube or the 3D overview moves its desktop. The flat overview shows the windows without animations.

The overview shows the selected workspace large, with its live windows. Each window has its icon, its title and its tabs. All workspaces are small cards in a column at the right, or in a row below the large workspace on an upright output. A small card shows the places and the icons of its windows, and the name of the workspace or its number. It does not show a window in no zone when another window has a place. When all its windows are in no zone, it shows their icons in a row, and a number such as `+3` for those that do not fit. Nothing changes its place when you select a different workspace.

- A click on a small card makes that workspace large. A click on a window of the large workspace goes to that window. A click on an empty place there does nothing, and a click beside the workspaces closes the overview, as `Escape` does.
- A window that you drag to a small card goes to that workspace. A window that you drag to a different window makes a tab group with it. In a zone, this needs `Shift`.
- When the column of the workspaces is too long, the wheel moves it while the pointer is over the column. A bar beside the column shows the part in view.
- A workspace in mode `Scroll` can have a strip that is wider than the output. When the pointer is over the large workspace, the wheel moves the strip. A bar below the workspace shows the part in view. Phosphor does not show such a strip on a split output.
- A zone of a snapping layout that has no window shows its number. A click on it puts the selected window there.
- On a workspace that snaps, each window in no zone is a card below the large workspace. A click on a card goes to its window. When the cards do not all fit, the arrows at the sides or the wheel show the others.
- A window that you drag to a zone goes there. The windows in that zone get the place of the dragged one. When the dragged window was in no zone, they are then in no zone. With `Shift`, the dragged window makes a tab group with the window below the pointer. A dialog does not go to a zone. When the shown workspace does not snap, Phosphor also shows the selected one.
- A click on a tab goes to the window of that tab.
- A click with the right button on a window opens its menu. A card has the same menu. The menu goes to the window or moves it to another workspace. On a workspace that snaps, it also puts the window in a zone, but not a dialog. On a split output, a line is between the zones of the parts. When two parts have a zone with the same number, the entry also has the name of the part. This is the name in the settings, or the place of the part.
- A red dot marks a window that wants attention. When that window is on a small card or in no part in view, its card, the bar or the arrow has the dot.

The chips at the top show the tags. A click on a chip shows the windows of that tag, and a window that you drop on a chip gets the tag.

The controls at the bottom work on the selected workspace. They set the placement mode (`Off`, `Snap`, `Tile`, or `Scroll`) and run the actions of that mode. Mode `Off` leaves the windows where they are. When the workspace cannot have a mode, a message beside the controls or above them shows the reason, and the workspace keeps its mode. The message `No layout for this mode` tells that Phosphor saved the mode, but that the windows do not tile. Another choice, another workspace or the button of the message removes it.

The key `layout-mode-next` passes over a mode that is off in the placement settings or for the screen. When a key cannot give the screen a mode, nothing changes and the shell shows the reason. Examples are a mode that is off in the settings or for the screen, and a rule that sets the mode. When no shell shows it, the reason is in the log of Phosphor. Tiling also needs an algorithm. When the workspace has none and gets no default one, the key saves the mode, but the windows do not tile. The shell then shows `No layout for this mode`. A tiling algorithm that a key names and that Phosphor does not have is only in the log. A script that the mode cannot have is also only in the log.

A split output has parts, and each part acts like an output of its own. The controls and the keys then use the part that you work in. This is the part of the active window, or the part below the pointer when no window is active there. `Off` turns off only that part, also after a restart. The key action `layout-mode-next` turns it on again with the mode that it had. When that mode is off now, the part gets the next one that is on, or the shell shows the reason. Another mode applies to the workspace and turns on the part in use, and the other parts that are off stay off. Another output that is off in the settings for that mode also stays off. After `Off` on an output without parts, the whole workspace is off, and another mode turns on all parts. The overview takes the part of the window that had the focus last on the selected workspace. A split with other parts turns on all parts. Another size or name of a part does not. When the split changes while Phosphor does not run, a part that is off stays off if the new split has a part with the same number.

Press `F2` to rename the selected workspace. `Return` stores the name, and `Escape` keeps the old one.

These keys work in the overview:

| Key | What it does |
| --- | --- |
| Arrow keys | Go to the next window in that direction. Windows with the same place come one after the other. At the edge, `Left` and `Right` go to the next workspace. |
| `Page Up`, `Page Down` | Go to the previous or the next workspace. |
| `Return`, `Space` | Go to the selected window. On an empty workspace, they go to that workspace. |
| `1` to `9` | Go to the workspace with that number. |
| `Tab`, `Shift+Tab` | Go to the controls and back to the windows. In the controls, `Space` presses a button, and `Left` and `Right` change the mode. |
| `F2` | Renames the selected workspace. |
| `Menu` | Opens the menu of the selected window. |
| `Escape` | Closes the overview and goes back to the workspace that you came from. |

The actions of the controls work on the selected window. The tag chips have no key. The arrow keys stop at the first and at the last workspace. The strip or the row of cards moves when the selected window is out of view. Phosphor keeps `TOP` and `OVERLAY` layer surfaces visible and pointer-reachable above the overview. `BACKGROUND` and `BOTTOM` layer surfaces render behind it with a dim scrim.

## Configuration

Set effect options under the `"effects"` object and per-namespace layer-shell overview rules under the `"layerRules"` array in `$XDG_CONFIG_HOME/phosphor/config.json`:

```json
{
  "effects": {
    "blurEnabled": true,
    "blurRadiusPx": 12,
    "blurStrength": 1.0,
    "blurNoise": 0.0,
    "blurBrightness": 1.0,
    "blurContrast": 1.0,
    "blurSaturation": 1.0,
    "analyticShadows": true,
    "wobblyEnabled": false,
    "wobblyStiffness": 0.15,
    "wobblyDrag": 0.80,
    "layoutTransitionMs": 200,
    "workspaceSwitchMs": 250,
    "windowAnimMs": 160
  },
  "layerRules": [
    { "namespace": "shell-backdrop", "overviewBackdrop": true },
    { "namespace": "shell-osd*", "hideInOverview": true }
  ]
}
```

Each `layerRules` entry requires a non-empty `namespace` string (1 to 128 characters, supporting `*` and `?` wildcards). Set `overviewBackdrop` to place matching layer surfaces behind the overview. The overview covers the wallpaper with the desktop color of the theme, so that its text shows on each wallpaper. It does not do this when a surface with `overviewBackdrop` shows. Set `hideInOverview` to hide matching layer surfaces while overview is active.

## IPC verbs

Drive effects at runtime through `phosphorctl` on the `effects` target:

```bash
phosphorctl effects status
phosphorctl effects toggleOverview
phosphorctl effects setBlur true --arg radiusPx=12
```

[phosphorctl.md](phosphorctl.md) lists each function and event of the target with its arguments and errors.

`effects.setWobbly`, `effects.setBlur` and `effects.setAnimations` change only the running state. Their changes end at
the next `config.reload`. The placement settings own the animation switch, so `config.reloadEngine` and
`effects.reloadRules` also end a change of it. Test mode without a config file and without `--animations` refuses
`enabled=true` for `effects.setAnimations`.

Each window argument takes the same forms as in the `windows` target:

- The stable ID, or the foreign toplevel ID.
- `appId|ID` with one of these two.
- The raw ID.
- `active` for the active window.

## Limits

| Setting | Valid range | At the limit |
| --- | --- | --- |
| `blurRadiusPx` | 0 to 64 px | Phosphor clamps values to the nearest bound. A value of 0 disables blur. |
| `blurStrength` | 0.0 to 1.0 | Phosphor clamps values to the nearest bound. A value of 0.0 bypasses blur. |
| `blurNoise` | 0.0 to 0.25 | Phosphor clamps values to the nearest bound. |
| `blurBrightness` | 0.2 to 2.0 | Phosphor clamps values to the nearest bound. |
| `blurContrast` | 0.2 to 2.0 | Phosphor clamps values to the nearest bound. |
| `blurSaturation` | 0.0 to 2.0 | Phosphor clamps values to the nearest bound. |
| `wobblyStiffness` | 0.02 to 0.40 | Phosphor clamps values to the nearest bound. |
| `wobblyDrag` | 0.50 to 0.98 | Phosphor clamps values to the nearest bound. |
| `layoutTransitionMs` | 0 to 2000 ms | Phosphor clamps values to the nearest bound. A value of 0 disables layout crossfades. |
| `workspaceSwitchMs` | 0 to 2000 ms | Phosphor clamps values to the nearest bound. A value of 0 disables workspace slide streams. |
| `windowAnimMs` | 0 to 2000 ms | Phosphor clamps values to the nearest bound. A value of 0 disables window open animations. |
| `layerRules[].namespace` | 1 to 128 characters | Phosphor ignores entries with an empty or oversized namespace and logs a warning. |

## Troubleshooting

- If blur does not appear behind a window, verify `effects.blurEnabled` is `true` and `effects.blurRadiusPx` is positive. Confirm that the client committed a blur region via `ext_background_effect_v1`.
- If wobbly windows stay rigid during drags, enable `effects.wobblyEnabled` in `config.json` or call `phosphorctl call effects.setWobbly --arg enabled=true`.
- If the static blur cache shows a stale wallpaper, make the background client commit on the `BACKGROUND` or `BOTTOM` layer.

## See also

- [session.md](session.md)
- [xwayland.md](xwayland.md)
