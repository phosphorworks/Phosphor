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
    ivec4 flags;         // y bit0 = ignoreAlpha, z bit0 = invertColors, z bit1 = grayscale
    vec4 cutoutRectPx;
    vec4 cutoutRadiiPx;
    vec4 shadowParams;
};

layout(binding = 1) uniform sampler2D uTexture;

void main()
{
    vec4 c = texture(uTexture, vTexCoord);
    bool ignoreAlpha = ((flags.y & 1) != 0);
    float outAlpha = ignoreAlpha ? 1.0 : c.a;
    vec3 rgb = c.rgb;
    if (!ignoreAlpha) {
        if (outAlpha <= 0.0) {
            fragColor = vec4(0.0);
            return;
        }
        rgb = rgb / outAlpha;
    }
    rgb = clamp(rgb, 0.0, 1.0);
    if ((flags.z & 2) != 0) {
        float luma = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
        rgb = vec3(luma);
    }
    if ((flags.z & 1) != 0) {
        rgb = vec3(1.0) - rgb;
    }
    fragColor = ignoreAlpha ? vec4(rgb, 1.0) : vec4(rgb * outAlpha, outAlpha);
}
