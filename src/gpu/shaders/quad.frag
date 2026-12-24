// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#version 450

layout(location = 0) in vec2 vTexCoord;
layout(location = 1) in vec2 vLocalPx;

layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform QuadParams {
    vec4 dstRectPx;
    vec4 outputSizePx;
    vec4 srcUv;
    vec4 colorRgba;
    vec4 cornerRadiiPx;
    ivec4 flags;
    vec4 cutoutRectPx;
    vec4 cutoutRadiiPx;
    vec4 shadowParams;
};

layout(binding = 1) uniform sampler2D uTexture;

float roundedBoxSdf(vec2 p, vec2 halfSize, vec4 radii)
{
    // radii: x=TL, y=TR, z=BR, w=BL (Y-down local coordinates)
    float r = (p.x < 0.0) ? ((p.y < 0.0) ? radii.x : radii.w)
                          : ((p.y < 0.0) ? radii.y : radii.z);
    r = clamp(r, 0.0, max(0.0, min(halfSize.x, halfSize.y)));
    vec2 q = abs(p) - halfSize + vec2(r);
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;
}

void main()
{
    float mask = outputSizePx.w;
    if (any(greaterThan(cornerRadiiPx, vec4(0.0)))) {
        // The corners can belong to a box that is taller than this quad: below it by w > 0, above it by w < 0.
        float reach = shadowParams.w;
        vec2 halfSize = vec2(dstRectPx.z, dstRectPx.w + abs(reach)) * 0.5;
        float d = roundedBoxSdf(vLocalPx - vec2(0.0, min(reach, 0.0)) - halfSize, halfSize, cornerRadiiPx);
        mask *= 1.0 - smoothstep(-0.5, 0.5, d);
    }
    if (mask <= 0.0) {
        discard;
    }

    vec4 c = texture(uTexture, vTexCoord);
    // Bit 1: swizzle R/B (ARGB8888 / XRGB8888 in RGBA8, ARGB2101010 / XRGB2101010 in A2B10G10R10).
    c = ((flags.y & 2) != 0) ? c.bgra : c;
    // Bit 0: ignore alpha for X* or opaque surfaces (non-arithmetic select avoids NaN/Inf in XBGR16F).
    c.a = ((flags.y & 1) != 0) ? 1.0 : c.a;
    // Bit 3: zero alpha while preserving RGB (strip backdrop base before column composite).
    c.a = ((flags.y & 8) != 0) ? 0.0 : c.a;

    fragColor = c * mask;
}
