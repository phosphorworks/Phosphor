// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#version 450

layout(location = 0) in vec2 inUv;

layout(location = 0) out vec2 vTexCoord;

layout(std140, binding = 0) uniform WobblyParams {
    vec4 ctrlX[4];       // 4x4 bicubic Bezier control points X in output pixels
    vec4 ctrlY[4];       // 4x4 bicubic Bezier control points Y in output pixels
    vec4 outputSizePx;   // outW, outH, yFlip, opacity
    vec4 srcUv;          // u0, v0, u1, v1
    ivec4 flags;         // x = bufferTransform (0..7), y = formatFlags
};

vec4 bernstein3(float t)
{
    float u = 1.0 - t;
    float u2 = u * u;
    float t2 = t * t;
    return vec4(u2 * u, 3.0 * t * u2, 3.0 * t2 * u, t2 * t);
}

vec2 applyWaylandBufferTransform(vec2 uv, int t)
{
    if (t == 1) {
        return vec2(uv.y, 1.0 - uv.x);
    }
    if (t == 2) {
        return vec2(1.0 - uv.x, 1.0 - uv.y);
    }
    if (t == 3) {
        return vec2(1.0 - uv.y, uv.x);
    }
    if (t == 4) {
        return vec2(1.0 - uv.x, uv.y);
    }
    if (t == 5) {
        return vec2(uv.y, uv.x);
    }
    if (t == 6) {
        return vec2(uv.x, 1.0 - uv.y);
    }
    if (t == 7) {
        return vec2(1.0 - uv.y, 1.0 - uv.x);
    }
    return uv;
}

void main()
{
    vec4 bu = bernstein3(inUv.x);
    vec4 bv = bernstein3(inUv.y);

    float px = dot(vec4(dot(ctrlX[0], bu), dot(ctrlX[1], bu), dot(ctrlX[2], bu), dot(ctrlX[3], bu)), bv);
    float py = dot(vec4(dot(ctrlY[0], bu), dot(ctrlY[1], bu), dot(ctrlY[2], bu), dot(ctrlY[3], bu)), bv);

    vec2 ndc = (vec2(px, py) / max(outputSizePx.xy, vec2(1.0))) * 2.0 - 1.0;
    ndc.y *= outputSizePx.z;
    gl_Position = vec4(ndc, 0.0, 1.0);

    vec2 baseUv = mix(srcUv.xy, srcUv.zw, inUv);
    vTexCoord = applyWaylandBufferTransform(baseUv, flags.x);
    if ((flags.y & 4) != 0) {
        vTexCoord.y = 1.0 - vTexCoord.y;
    }
}
