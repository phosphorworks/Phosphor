// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#version 450

layout(location = 0) in vec2 inPos;

layout(location = 0) out vec2 vLocalPx;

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

void main()
{
    vec2 localPx = inPos * dstRectPx.zw;
    vec2 fbPx = dstRectPx.xy + localPx;
    vec2 ndc = (fbPx / max(outputSizePx.xy, vec2(1.0))) * 2.0 - 1.0;
    ndc.y *= outputSizePx.z;
    gl_Position = vec4(ndc, 0.0, 1.0);
    vLocalPx = localPx;
}
