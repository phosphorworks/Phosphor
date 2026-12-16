<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Input methods and accessibility

This page describes Wayland input method protocols, output magnification, color filters, configuration keys, and `accessibility` IPC commands in Phosphor. It is for users and developers who configure input methods or accessibility features.

## Input method protocols

Phosphor implements two Wayland protocols for text composition on the seat:

| Protocol | Version | Access | Purpose |
| --- | --- | --- | --- |
| `zwp_text_input_manager_v3` | 1 | Unprivileged | Lets applications opt into text composition, report surrounding text, and set a cursor rectangle. |
| `zwp_input_method_manager_v2` | 1 | Privileged | Lets one input method daemon activate, commit or preedit text, grab hardware keys, and place candidate popups. |

`Compositor::filterGlobal()` hides `zwp_input_method_manager_v2` from sandboxed clients. At most one input method attaches to the seat at a time. A second `get_input_method` request receives `zwp_input_method_v2.unavailable` and stays inert.

### Keyboard grabs and virtual keyboards

An active input method can request `zwp_input_method_keyboard_grab_v2` to intercept physical keyboard events on the seat. Keys synthesized through `zwp_virtual_keyboard_v1` bypass the input method grab and go directly to the focused client. Compositor global shortcuts and exclusive overlays still run before the grab so lock, zoom, and VT bindings remain available.

### Input popup surfaces

`zwp_input_method_v2.get_input_popup_surface` assigns `SurfaceRole::InputPopup` to a `wl_surface` and attaches it to the overlay layer. Phosphor rejects surfaces that already hold a role with `ZWP_INPUT_METHOD_V2_ERROR_ROLE`.

Phosphor positions each mapped input popup below the active text input cursor rectangle. If the popup clips the bottom edge of the output, Phosphor flips it above the cursor rectangle and clamps it inside the output bounds. Phosphor hides all input popups whenever the input method deactivates or the session locks.

## Accessibility zoom and color filters

Phosphor applies magnification, color inversion, and grayscale filtering as a single output post-pass. When zoom is `1.0` and both filters are off, Phosphor skips the intermediate render target with zero extra GPU work.

While zoom or a color filter is active:

- Phosphor disables primary-plane direct scanout, hardware KMS overlay planes, and the hardware cursor plane.
- The software cursor composites into the scene before the post-pass so the cursor magnifies and filters with the scene.
- On HDR outputs, `hdr_encode.frag` samples the zoomed region, applies Rec. 2020 linear grayscale before PQ encode, and applies inversion in display-encoded space.
- On outputs with a software gamma LUT, `gamma.frag` samples the zoomed region and applies color filters before LUT lookup.

### Pointer tracking modes

| Mode | Behavior |
| --- | --- |
| `centered` | Keeps the magnified viewport centered on the pointer, clamped at output edges. |
| `proportional` | Maps the pointer position across the full output linearly to the viewport scroll range. |
| `push` | Keeps the viewport still inside an inner margin and pans only when the pointer pushes the margin edge. |

## Configuration

Add an `"accessibility"` object to `$XDG_CONFIG_HOME/phosphor/config.json`:

```json
{
  "accessibility": {
    "zoom": 1.0,
    "zoomStep": 0.25,
    "zoomTracking": "centered",
    "followPointer": true,
    "invertColors": false,
    "grayscale": false,
    "reducedMotion": false
  }
}
```

Wrong-type or unknown values log a warning and fall back to defaults without blocking startup or reload. Out-of-range numeric zoom values clamp to the limits below.

## IPC commands

Use `phosphorctl` with the `accessibility` target to inspect or update accessibility state at run time:

```sh
phosphorctl call accessibility.status
phosphorctl call accessibility.setZoom --arg factor=2.0
phosphorctl call accessibility.zoomIn
phosphorctl call accessibility.zoomOut
phosphorctl call accessibility.resetZoom
phosphorctl call accessibility.setZoomStep --arg step=0.5
phosphorctl call accessibility.setZoomTracking --arg mode=push
phosphorctl call accessibility.setFollowPointer --arg follow=false
phosphorctl call accessibility.setZoomCenter --arg centerX=0.25 --arg centerY=0.25
phosphorctl call accessibility.setInvertColors --arg enabled=true
phosphorctl call accessibility.setGrayscale --arg enabled=true
phosphorctl call accessibility.setReducedMotion --arg enabled=true
```

Phosphor broadcasts an `accessibility.changed` IPC event whenever accessibility state changes.

## Limits

| Item | Limit | Behavior at limit |
| --- | --- | --- |
| UTF-8 text (`surrounding_text`, `commit_string`, `preedit_string`) | 4000 bytes | Phosphor truncates text on a UTF-8 code-point boundary at 4000 bytes. |
| Active input methods per seat | 1 | Additional `get_input_method` requests receive `unavailable` and stay inert. |
| Zoom factor (`zoom`) | `1.0x` to `16.0x` | Config values clamp to range. IPC rejects values outside range. |
| Zoom step (`zoomStep`) | `0.05x` to `4.0x` | Config values clamp to range. IPC rejects values outside range. |
| Normalized zoom center (`centerX`, `centerY`) | `0.0` to `1.0` | Internal helpers clamp values to range. IPC rejects values outside range. |
| Push tracking margin | 15% per viewport edge | Viewport pans when the pointer enters the outer 15% band of the magnified view. |

## See also

- [session.md](session.md)
- [hdr-and-color.md](hdr-and-color.md)
