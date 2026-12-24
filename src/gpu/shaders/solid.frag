// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#version 450

layout(location = 0) in vec2 vLocalPx;

layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform QuadParams {
    vec4 dstRectPx;
    vec4 outputSizePx;
    vec4 srcUv;
    vec4 colorRgba;
    vec4 cornerRadiiPx;
    ivec4 flags;
    vec4 cutoutRectPx;   // x, y (relative to dstRectPx.xy), width, height
    vec4 cutoutRadiiPx;  // TL, TR, BR, BL in framebuffer pixels
    vec4 shadowParams;   // x = shadowSoftnessPx (0 = crisp solid/border), yz = shadowOffsetPx, w = corner reach px
};

float roundedBoxSdf(vec2 p, vec2 halfSize, vec4 radii)
{
    float r = (p.x < 0.0) ? ((p.y < 0.0) ? radii.x : radii.w)
                          : ((p.y < 0.0) ? radii.y : radii.z);
    r = clamp(r, 0.0, max(0.0, min(halfSize.x, halfSize.y)));
    vec2 q = abs(p) - halfSize + vec2(r);
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;
}

void main()
{
    float mask = outputSizePx.w;
    bool hasCutout = (cutoutRectPx.z > 0.0 && cutoutRectPx.w > 0.0);
    if (shadowParams.x > 0.0) {
        if (!hasCutout) {
            discard;
        }
        vec2 cutHalf = cutoutRectPx.zw * 0.5;
        vec2 cutCenter = cutoutRectPx.xy + cutHalf;
        float dCut = roundedBoxSdf(vLocalPx - cutCenter, cutHalf, cutoutRadiiPx);
        float cutMask = smoothstep(-0.5, 0.5, dCut);
        float dShadow = roundedBoxSdf(vLocalPx - (cutCenter + shadowParams.yz), cutHalf, cutoutRadiiPx);
        float s = max(shadowParams.x, 1.0);
        float t = clamp(max(0.0, dShadow) / s, 0.0, 1.0);
        float falloff = exp(-3.5 * t * t) * (1.0 - smoothstep(0.85, 1.0, t));
        mask *= cutMask * falloff;
    } else {
        if (any(greaterThan(cornerRadiiPx, vec4(0.0)))) {
            // The corners can belong to a box that is taller than this quad: below it by w > 0, above it by w < 0.
            float reach = shadowParams.w;
            vec2 halfSize = vec2(dstRectPx.z, dstRectPx.w + abs(reach)) * 0.5;
            float d = roundedBoxSdf(vLocalPx - vec2(0.0, min(reach, 0.0)) - halfSize, halfSize, cornerRadiiPx);
            mask *= 1.0 - smoothstep(-0.5, 0.5, d);
        }
        if (hasCutout) {
            vec2 cutHalf = cutoutRectPx.zw * 0.5;
            vec2 cutCenter = cutoutRectPx.xy + cutHalf;
            float dCut = roundedBoxSdf(vLocalPx - cutCenter, cutHalf, cutoutRadiiPx);
            mask *= smoothstep(-0.5, 0.5, dCut);
        }
    }
    if (mask <= 0.0) {
        discard;
    }
    fragColor = colorRgba * mask;
}
