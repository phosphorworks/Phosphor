// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#version 450

layout(location = 0) in vec2 inPos;

layout(location = 0) out vec2 vTexCoord;
layout(location = 1) out vec2 vLocalPx;

layout(std140, binding = 0) uniform QuadParams {
    vec4 dstRectPx;      // x, y, width, height in output framebuffer pixels (top-left origin)
    vec4 outputSizePx;   // outW, outH, yFlip, opacity
    vec4 srcUv;          // u0, v0, u1, v1
    vec4 colorRgba;      // solid.frag color, or gamma.frag x = 1.0 / lutSize (shared std140 layout)
    vec4 cornerRadiiPx;  // TL, TR, BR, BL in framebuffer pixels
    ivec4 flags;         // x = bufferTransform (0..7), y = formatFlags (bit0=ignoreAlpha, bit1=swizzleRB, bit2=yInvert), z = gammaLutSize
    vec4 cutoutRectPx;
    vec4 cutoutRadiiPx;
    vec4 shadowParams;
};

vec2 applyWaylandBufferTransform(vec2 uv, int t)
{
    if (t == 1) {
        return vec2(uv.y, 1.0 - uv.x);        // 90 CCW
    }
    if (t == 2) {
        return vec2(1.0 - uv.x, 1.0 - uv.y);  // 180
    }
    if (t == 3) {
        return vec2(1.0 - uv.y, uv.x);        // 270 CCW
    }
    if (t == 4) {
        return vec2(1.0 - uv.x, uv.y);        // FLIPPED
    }
    if (t == 5) {
        return vec2(uv.y, uv.x);              // FLIPPED_90
    }
    if (t == 6) {
        return vec2(uv.x, 1.0 - uv.y);        // FLIPPED_180
    }
    if (t == 7) {
        return vec2(1.0 - uv.y, 1.0 - uv.x);  // FLIPPED_270
    }
    return uv;                                // NORMAL
}

void main()
{
    vec2 localPx = inPos * dstRectPx.zw;
    vec2 fbPx = dstRectPx.xy + localPx;
    vec2 ndc = (fbPx / max(outputSizePx.xy, vec2(1.0))) * 2.0 - 1.0;
    ndc.y *= outputSizePx.z;
    gl_Position = vec4(ndc, 0.0, 1.0);

    vec2 baseUv = mix(srcUv.xy, srcUv.zw, inPos);
    vTexCoord = applyWaylandBufferTransform(baseUv, flags.x);
    if ((flags.y & 4) != 0) {
        vTexCoord.y = 1.0 - vTexCoord.y;
    }
    vLocalPx = localPx;
}
