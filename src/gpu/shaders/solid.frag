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
    if (any(greaterThan(cornerRadiiPx, vec4(0.0)))) {
        vec2 halfSize = dstRectPx.zw * 0.5;
        float d = roundedBoxSdf(vLocalPx - halfSize, halfSize, cornerRadiiPx);
        mask *= 1.0 - smoothstep(-0.5, 0.5, d);
    }
    fragColor = colorRgba * mask;
}
