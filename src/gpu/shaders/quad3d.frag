// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#version 450

layout(location = 0) in vec2 vTexCoord;
layout(location = 1) in vec2 vLocalPx;

layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform Quad3DParams {
    mat4 modelMatrix;
    vec4 dstRectPx;
    vec4 outputSizePx;
    vec4 cameraParams;
    vec4 srcUv;
    vec4 colorRgba;
    vec4 cornerRadiiPx;
    ivec4 flags;         // w = 1: only the pixels that hide what is behind them
};

layout(binding = 1) uniform sampler2D uTexture;

vec3 srgbEotf(vec3 x)
{
    vec3 lo = x / 12.92;
    vec3 hi = pow(max((x + 0.055) / 1.055, vec3(0.0)), vec3(2.4));
    return mix(lo, hi, greaterThan(x, vec3(0.04045)));
}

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
        // The corners can belong to a box that is taller than this quad: below it by z > 0, above it by z < 0.
        float reach = float(flags.z);
        vec2 halfSize = vec2(dstRectPx.z, dstRectPx.w + abs(reach)) * 0.5;
        float d = roundedBoxSdf(vLocalPx - vec2(0.0, min(reach, 0.0)) - halfSize, halfSize, cornerRadiiPx);
        float aa = max(fwidth(d) * 0.5, 0.5);
        mask *= 1.0 - smoothstep(-aa, aa, d);
    }
    if (mask <= 0.0) {
        discard;
    }

    vec4 c = texture(uTexture, vTexCoord);
    // Bit 1: swap R and B channels (ARGB2101010 / XRGB2101010).
    c = ((flags.y & 2) != 0) ? c.bgra : c;
    // Bit 0: force opaque alpha for X* or opaque surfaces.
    c.a = ((flags.y & 1) != 0) ? 1.0 : c.a;
    // Bit 4: decode premultiplied sRGB RGBA8 to linear BT.2020 for HDR RGBA16F targets.
    if ((flags.y & 16) != 0) {
        const mat3 kSrgbToBt2020 = mat3(
            vec3(0.6274039, 0.0690973, 0.0163914),
            vec3(0.3292830, 0.9195404, 0.0880133),
            vec3(0.0433131, 0.0113623, 0.8955953)
        );
        vec3 straight = max(c.rgb / max(c.a, 1e-5), vec3(0.0));
        vec3 linBt2020 = max(kSrgbToBt2020 * srgbEotf(straight), vec3(0.0));
        c.rgb = linBt2020 * c.a;
    }
    // Bit 3: zero alpha while preserving RGB (strip backdrop base before column composite).
    c.a = ((flags.y & 8) != 0) ? 0.0 : c.a;
    // Apply solid tint and directional face shading while preserving premultiplied alpha.
    c *= colorRgba;
    // The factor is an sRGB value. Linear light gets the linear factor, so a face is as dark on each output.
    c.rgb *= ((flags.y & 16) != 0) ? srgbEotf(vec3(cameraParams.w)) : vec3(cameraParams.w);

    vec4 outColor = c * mask;
    if (all(lessThanEqual(abs(outColor), vec4(1e-5)))) {
        discard;
    }
    if (flags.w == 1 && outColor.a < 0.999) {
        discard;
    }
    fragColor = outColor;
}
