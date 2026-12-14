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
    vec4 colorRgba;      // x = precomputed 1.0 / lutSize
    vec4 cornerRadiiPx;
    ivec4 flags;         // y bit0 = ignoreAlpha, z = gammaLutSize, w bit0 = invertColors, w bit1 = grayscale
    vec4 cutoutRectPx;
    vec4 cutoutRadiiPx;
    vec4 shadowParams;
};

layout(binding = 1) uniform sampler2D uTexture;
layout(binding = 2) uniform sampler2D uGammaLut;

void main()
{
    vec4 c = texture(uTexture, vTexCoord);
    bool ignoreAlpha = ((flags.y & 1) != 0);
    float outAlpha = ignoreAlpha ? 1.0 : c.a;
    int lutSize = flags.z;
    if (lutSize <= 0) {
        fragColor = vec4(c.rgb, outAlpha);
        return;
    }

    vec3 rgb = c.rgb;
    if (!ignoreAlpha) {
        if (outAlpha <= 0.0) {
            fragColor = vec4(0.0);
            return;
        }
        rgb = rgb / outAlpha;
    }
    rgb = clamp(rgb, 0.0, 1.0);
    if ((flags.w & 2) != 0) {
        float luma = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
        rgb = vec3(luma);
    }
    if ((flags.w & 1) != 0) {
        rgb = vec3(1.0) - rgb;
    }

    float invSize = colorRgba.x;
    float maxIdx = float(lutSize - 1);
    vec3 f = rgb * maxIdx;
    vec3 i0 = floor(f);
    vec3 i1 = min(i0 + vec3(1.0), vec3(maxIdx));
    vec3 frac = f - i0;

    vec3 u0 = (i0 + vec3(0.5)) * invSize;
    vec3 u1 = (i1 + vec3(0.5)) * invSize;

    float r = mix(texture(uGammaLut, vec2(u0.r, 0.5)).r,
                  texture(uGammaLut, vec2(u1.r, 0.5)).r, frac.r);
    float g = mix(texture(uGammaLut, vec2(u0.g, 0.5)).g,
                  texture(uGammaLut, vec2(u1.g, 0.5)).g, frac.g);
    float b = mix(texture(uGammaLut, vec2(u0.b, 0.5)).b,
                  texture(uGammaLut, vec2(u1.b, 0.5)).b, frac.b);
    vec3 mapped = vec3(r, g, b);
    fragColor = ignoreAlpha ? vec4(mapped, 1.0) : vec4(mapped * outAlpha, outAlpha);
}
