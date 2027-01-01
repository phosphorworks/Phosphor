<!-- SPDX-FileCopyrightText: 2026 Phosphor Works Team -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# HDR, color management, and YUV scanout

This page describes Phosphor's Wayland color protocols, HDR compositing, YUV import, DRM HDR signaling, and hardware overlay planes.

## Wayland color protocols

Phosphor advertises `wp_color_manager_v1` (version 1) and `wp_color_representation_manager_v1` (version 1) on every Wayland display.

`wp_color_manager_v1` exposes these capabilities:

| Capability | Supported values |
| --- | --- |
| Rendering intents | `perceptual`, `relative`, `saturation`, `absolute`, `relative_bpc` |
| Features | `parametric`, `set_primaries`, `set_tf_power`, `set_luminances`, `set_mastering_display_primaries`, `windows_scrgb` |
| Named transfer functions | `bt1886`, `gamma22`, `gamma28`, `ext_linear`, `srgb`, `ext_srgb`, `st2084_pq`, `hlg` |
| Named primaries | `srgb`, `bt2020`, `dci_p3`, `display_p3`, `adobe_rgb` |

Each `wl_output` publishes its active `wp_image_description_v1`. When an output changes SDR/HDR mode or SDR brightness, Phosphor sends `image_description_changed` to `wp_color_management_output_v1` and `wl_output.done` to `wl_output`. It also sends `preferred_changed` to affected `wp_color_management_surface_feedback_v1` objects.

`wp_color_representation_manager_v1` advertises `premultiplied_electrical`, `premultiplied_optical`, and `straight` alpha modes. It advertises `identity` (full range) and `bt709`, `bt601`, and `bt2020` (limited and full range). On `wl_surface.commit`, Phosphor validates that the committed pixel format matches the matrix coefficients and chroma location and raises `pixel_format` on a mismatch.

## GPU HDR compositing and YUV sampling

When an output enables HDR, `Renderer` composes into a pooled `QRhiTexture::RGBA16F` linear BT.2020 target. In that target, `1.0` equals `sdrBrightnessNits`.

- Default sRGB premultiplied surfaces on SDR outputs stay on the fast `quad.frag` path.
- Surfaces with non-sRGB primaries, HDR transfer functions, or straight alpha use `color_quad.frag`. That shader applies the source EOTF, primaries matrix, and luminance-preserving tone mapping.
- Multi-plane YUV dma-buf surfaces (`NV12`, `P010`, `YUV420`, `YVU420`) import per-plane `VkImage` and `QRhiTexture` views (`R8`, `RG8`, `R16`, `RG16`) and sample through `yuv_quad.frag`.
- Window animations show a saved picture of the window. `Renderer` saves it as 8-bit sRGB for animation shaders and SDR outputs. For a window with a non-sRGB color description, a decoration with `"usesHighlights": true`, or glass in front of a wallpaper with highlights, it also saves one `RGBA16F` picture for each HDR output with different luminance settings or primaries. An HDR output draws its own picture, so highlights and wide colors stay the same.
- Shader packs (animations, pointer effects and decorations) also get the colors of the output. On an HDR output, a picture with HDR content that a pack reads is `RGBA16F` extended sRGB. A value above `1.0` is a highlight, and a value below `0.0` is a color that sRGB cannot hold. SDR colors have the same values as on an SDR output, so a picture of a window or a wallpaper with only SDR content stays 8-bit sRGB. A picture of the whole desktop is always `RGBA16F`. `PHOSPHOR_FINALIZE_COLOR` of the packs converts the result to the linear light and the primaries of the output. On an SDR output, the pictures stay 8-bit sRGB.
- The pictures of the whole desktop for a pack (the workspace switch, the peek and the strip) are drawn in the linear light of the output and then converted. Shadows and translucent windows thus blend the same during a transition.
- `outputPeak()` gives a pack the brightest value that a glow can have without a clipped color. It is `1.0` on an SDR output. A decoration uses `RGBA16F` only for an HDR window, for glass in front of a wallpaper or a window with highlights, and for a pack with `"usesHighlights": true` in its `metadata.json`.
- The overview, the workspace switch, the peek and the strip draw each window with the color description and the YUV format of its surface.
- The color and YUV shaders do not tilt a window. `Renderer` draws a tilted window that needs them into a flat `RGBA16F` layer first, and then tilts the layer.
- At the end of an HDR output pass, `hdr_encode.frag` encodes the linear scene into a 10-bit ST.2084 PQ BT.2020 swapchain. For 8-bit capture readback, it converts BT.2020 linear light to sRGB. Colors up to the white of SDR content have the same values as in a capture of an SDR output. A brighter color keeps its hue and gets closer to white. A gray that is brighter than that white is white in the capture.

## DRM HDR signaling and overlay planes

`parseEdidMetadata()` parses CTA-861.3 Extended Tag `0x06` HDR Static Metadata Data Blocks to detect PQ/HLG support and display luminance bounds (`hdrMaxLuminanceNits`, `hdrMaxFallNits`, `hdrMinLuminanceNits`).

When an output enables HDR on the DRM backend, `KmsDevice` atomically commits:

- `HDR_OUTPUT_METADATA` (Static Metadata Type 1, ST.2084 PQ EOTF, BT.2020 mastering display primaries, and luminance bounds).
- Connector `Colorspace` set to `BT2020_RGB` (or `RGB_Wide_Fixed` when `BT2020_RGB` is absent).
- Connector `max bpc` raised to at least `10` within the connector's supported range.

Direct scanout rejects any surface whose color image description disagrees with the output's active transfer function or primaries. When primary direct scanout is ineligible and the CRTC owns an overlay plane, `queryOverlayPlane()` selects an unobstructed opaque dma-buf surface. `KmsDevice` validates it with `TEST_ONLY` and commits `COLOR_ENCODING`, `COLOR_RANGE`, and `zpos` atomically.

## Configuration and IPC

Configure HDR defaults under the `"display"` object of `config.json`:

```json
{
  "display": {
    "hdr": true,
    "sdrBrightnessNits": 240
  }
}
```

Inspect or change per-output HDR settings at runtime through `phosphorctl`:

```sh
phosphorctl call outputs.list
phosphorctl call outputs.setHdr --arg output=DP-1 --arg enabled=true
phosphorctl call outputs.setSdrBrightness --arg output=DP-1 --arg nits=240
```

[phosphorctl.md](phosphorctl.md) lists each function and event of the target with its arguments and errors.

## Limits

| Parameter | Limit | Behavior at limit |
| --- | --- | --- |
| `display.sdrBrightnessNits` and `outputs.setSdrBrightness` | 80 to 600 cd/m² | Config values clamp to range. IPC rejects values outside range. |
| `set_tf_power` exponent | 1.0 to 10.0 (`10000` to `100000`) | Raises `wp_image_description_creator_params_v1::invalid_tf`. |
| YUV dma-buf dimensions | Even width and height, at least 2 px | Import fails cleanly and falls back or rejects buffer creation. |
| `wp_color_manager_v1` version | Version 1 | `create_icc_creator` raises `unsupported_feature`. |
| Hardware overlay promotion | One active overlay plane per output | Remaining surfaces compose normally into the primary swapchain. |

## See also

- [capture-and-display.md](capture-and-display.md)
- [session.md](session.md)
- [README.md](README.md)
