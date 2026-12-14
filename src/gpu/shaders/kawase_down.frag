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
    vec4 cutoutRectPx;   // minU, minV, maxU, maxV texel-center UV clamp
    vec4 cutoutRadiiPx;
    vec4 shadowParams;   // xy = halfPixel * offset in UV space
};

layout(binding = 1) uniform sampler2D uTexture;

void main()
{
    vec2 minUv = cutoutRectPx.xy;
    vec2 maxUv = cutoutRectPx.zw;
    vec2 hp = shadowParams.xy;

    vec2 uv = clamp(vTexCoord, minUv, maxUv);
    vec4 sum = texture(uTexture, uv) * 4.0;
    sum += texture(uTexture, clamp(uv - hp, minUv, maxUv));
    sum += texture(uTexture, clamp(uv + hp, minUv, maxUv));
    sum += texture(uTexture, clamp(uv + vec2(hp.x, -hp.y), minUv, maxUv));
    sum += texture(uTexture, clamp(uv - vec2(hp.x, -hp.y), minUv, maxUv));

    fragColor = sum * 0.125;
}
