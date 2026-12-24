// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#version 450

layout(location = 0) in vec2 vTexCoord;
layout(location = 1) in vec2 vLocalPx;

layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform QuadParams {
    vec4 dstRectPx;
    vec4 outputSizePx;   // outW, outH, yFlip, opacity
    vec4 srcUv;          // linked mask surface UV
    vec4 colorRgba;      // x = strength, y = noise, z = brightness, w = contrast
    vec4 cornerRadiiPx;  // TL, TR, BR, BL
    ivec4 flags;         // x = maskBufferTransform, y = maskFormatFlags, z = hasMaskTex, w = hasGrading
    vec4 cutoutRectPx;   // optional local cutout x, y, w, h
    vec4 cutoutRadiiPx;  // cutout radii
    vec4 shadowParams;   // x = saturation, y = ignoreAlphaThreshold, z = backdropYFlip (0 or 1), w = corner reach px
};

layout(binding = 1) uniform sampler2D uBlurTex;
layout(binding = 2) uniform sampler2D uNoBlurTex;
layout(binding = 3) uniform sampler2D uMaskTex;

float roundedBoxSdf(vec2 p, vec2 halfSize, vec4 radii)
{
    float r = (p.x < 0.0) ? ((p.y < 0.0) ? radii.x : radii.w)
                          : ((p.y < 0.0) ? radii.y : radii.z);
    r = clamp(r, 0.0, max(0.0, min(halfSize.x, halfSize.y)));
    vec2 q = abs(p) - halfSize + vec2(r);
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;
}

float hash12(vec2 p)
{
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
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
    if (cutoutRectPx.z > 0.0 && cutoutRectPx.w > 0.0) {
        vec2 cutHalf = cutoutRectPx.zw * 0.5;
        vec2 cutCenter = cutoutRectPx.xy + cutHalf;
        float dCut = roundedBoxSdf(vLocalPx - cutCenter, cutHalf, cutoutRadiiPx);
        mask *= smoothstep(-0.5, 0.5, dCut);
    }
    if (mask <= 0.0) {
        discard;
    }

    // Direct surface-alpha transparency masking (workspace#32 section 7):
    // skip blur where the linked window surface is transparent at or below ignoreAlphaThreshold.
    if (flags.z != 0 && shadowParams.y > 0.0) {
        float surfAlpha = ((flags.y & 1) != 0) ? 1.0 : texture(uMaskTex, vTexCoord).a;
        if (surfAlpha <= shadowParams.y) {
            discard;
        }
    }

    vec2 fbPx = dstRectPx.xy + vLocalPx;
    vec2 invOut = 1.0 / max(outputSizePx.xy, vec2(1.0));
    vec2 bgUv = fbPx * invOut;
    if (shadowParams.z > 0.5) {
        bgUv.y = 1.0 - bgUv.y;
    }
    bgUv = clamp(bgUv, invOut * 0.5, vec2(1.0) - invOut * 0.5);

    float strength = clamp(colorRgba.x, 0.0, 1.0);
    vec4 blurCol = texture(uBlurTex, bgUv);
    vec3 rgb = (strength >= 0.999) ? blurCol.rgb : mix(texture(uNoBlurTex, bgUv).rgb, blurCol.rgb, strength);

    // Optional post-blur grading (skipped when all grading parameters are neutral).
    if (flags.w != 0) {
        float noise = colorRgba.y;
        float brightness = colorRgba.z;
        float contrast = colorRgba.w;
        float saturation = shadowParams.x;

        rgb *= brightness;
        rgb = (rgb - 0.5) * contrast + 0.5;
        float luma = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
        rgb = mix(vec3(luma), rgb, saturation);
        if (noise > 0.0005) {
            float grain = (hash12(floor(fbPx)) - 0.5) * 2.0 * noise;
            rgb += vec3(grain);
        }
        rgb = clamp(rgb, 0.0, 1.0);
    }

    fragColor = vec4(rgb * mask, mask);
}
