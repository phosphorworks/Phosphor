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
| `LayoutCrossfade` | 1 | Captures a GPU snapshot of a window before a programmatic geometry change and crossfades to the new rectangle over `layoutTransitionMs`. Cancels immediately when an interactive move or resize grab starts. |
| `Wobbly` | 500 | Simulates a 4x4 damped spring-mass lattice during interactive moves and renders the window as a bicubic Bezier mesh (`wobbly.vert`). |
| `Blur` | 1000 | Composites static or live backdrop blur behind the linked surface. |

Layout changes, workspace switches, and the overview move with the spring of the design language. A curve that the user sets in the animation settings replaces it.

Phosphor excludes views with active non-opaque transformers from opaque occlusion culling and direct scanout until their animations settle.

## Tab groups and window shading

- **Window shading**: The title bar action `shade` (or a call of `effects.shadeWindow`) collapses the client body to zero height. The title bar, window buttons, and border stay interactive.
- **Tab groups**: Grouping two or more mapped windows (`effects.groupWindows`) shares one geometry rectangle and shows only the active tab. Removing tabs until one window remains dissolves the group automatically.

## Workspace streams

Workspace overview (`effects.setOverview`) and animated workspace switches (`workspaceSwitchMs`) render each participating workspace into a pooled offscreen render target scaled by its tile zoom factor. Phosphor animates overview entry and exit smoothly and completes immediately when reduced motion or a zero duration is active.

The tiles of the overview are one row. A row that is too long for the output scrolls to the selected workspace. A card shows the name of its workspace only when the user gave one. The chips above the row show the tags. A click on a chip shows the windows of that tag, and a window that you drop on a chip gets the tag.

The controls below the row work on the workspace that the output shows. They set the placement mode (`Off`, `Snap`, `Tile`, or `Scroll`) and run the actions of that mode. Mode `Off` leaves the windows where they are.

A split output has parts, and each part acts like an output of its own. The controls and the keys then use the part that you work in. This is the part of the active window, or the part below the pointer when no window is active there. `Off` turns off only that part, also after a restart. The key action `layout-mode-next` turns it on again. Another mode applies to the workspace and turns on the part in use, and the other parts that are off stay off. After `Off` on an output without parts, the whole workspace is off, and another mode turns on all parts. The overview takes the part of the window that had the focus last on the selected workspace. A split with other parts turns on all parts. Another size or name of a part does not. When the split changes while Phosphor does not run, a part that is off stays off if the new split has a part with the same number.

Press `F2` to rename the selected workspace. `Return` stores the name, and `Escape` keeps the old one.

Inside overview, Phosphor intercepts navigation keys (`Escape`, arrow keys, `Tab`, `Shift+Tab`, `Return`, `Space`, and unmodified `1` to `9`). Phosphor keeps `TOP` and `OVERLAY` layer surfaces visible and pointer-reachable above the zoomed tiles. `BACKGROUND` and `BOTTOM` layer surfaces render behind the tiles with a dim scrim.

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

Each `layerRules` entry requires a non-empty `namespace` string (1 to 128 characters, supporting `*` and `?` wildcards). Set `overviewBackdrop` to place matching layer surfaces behind zoomed overview tiles. The overview covers the wallpaper with the desktop color of the theme, so that its text shows on each wallpaper. It does not do this when a surface with `overviewBackdrop` shows. Set `hideInOverview` to hide matching layer surfaces while overview is active.

## IPC verbs

Drive effects at runtime through `phosphorctl` on the `effects` target:

| Command | Action |
| --- | --- |
| `phosphorctl call effects.status` | Return active effect settings, overview state, and tab group count. |
| `phosphorctl call effects.setOverview --arg active=true` | Enter or exit workspace overview mode. |
| `phosphorctl call effects.toggleOverview` | Toggle workspace overview mode. |
| `phosphorctl call effects.overviewState` | Return active overview status, zoom progress, and selected or hovered targets. |
| `phosphorctl call effects.setWobbly --arg enabled=true` | Enable or disable wobbly window physics. |
| `phosphorctl call effects.setAnimations --arg enabled=true` | Enable or disable view and workspace animations. The call writes the animation switch of the placement settings, which owns it. Test mode without a config file and without `--animations` refuses `enabled=true`. |
| `phosphorctl call effects.setBlur --arg enabled=true --arg radiusPx=12 --arg strength=1.0` | Configure blur enable state, radius (0 to 64 px), and strength (0.0 to 1.0). `-1` keeps the radius or the strength. Another value out of the range is an error. |
| `phosphorctl call effects.shadeWindow --arg windowId=ID --arg shaded=true` | Shade or unshade a window. |
| `phosphorctl call effects.groupWindows --arg firstWindowId=ID1 --arg secondWindowId=ID2` | Place two mapped windows into a tab group. |
| `phosphorctl call effects.ungroupWindow --arg windowId=ID` | Remove a window from its tab group. |
| `phosphorctl call effects.activateTab --arg windowId=ID` | Switch a tab group to the named window. |
| `phosphorctl call effects.listTabGroups` | List active tab groups and their member window IDs. |

Each window argument takes the same forms as in the `windows` target:

- The stable ID, or the foreign toplevel ID.
- `appId|ID` with one of these two.
- The raw ID.
- `active` for the active window.

Phosphor broadcasts `effects.overviewChanged(bool)` and `effects.tabGroupsChanged()` events over IPC when overview or tab groups change.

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
