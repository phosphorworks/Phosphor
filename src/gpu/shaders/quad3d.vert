// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#version 450

layout(location = 0) in vec2 inPos;

layout(location = 0) out vec2 vTexCoord;
layout(location = 1) out vec2 vLocalPx;

layout(std140, binding = 0) uniform Quad3DParams {
    mat4 modelMatrix;    // Column-major 4x4 model matrix in output framebuffer pixels
    vec4 dstRectPx;      // Untransformed quad x, y, width, height in output framebuffer pixels
    vec4 outputSizePx;   // outW, outH, yFlip, opacity
    vec4 cameraParams;   // camCenterX, camCenterY, cameraDistancePx (<= 0 = ortho), shadingFactor
    vec4 srcUv;          // u0, v0, u1, v1
    vec4 colorRgba;      // Premultiplied tint or solid color ({1, 1, 1, 1} for textured draws)
    vec4 cornerRadiiPx;  // TL, TR, BR, BL in framebuffer pixels
    ivec4 flags;         // x = bufferTransform (0..7), y = formatFlags, z = corner reach, w = 1: depth only
    vec4 primariesCol0;  // From linear sRGB to the primaries of a linear target
    vec4 primariesCol1;
    vec4 primariesCol2;
};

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
    vec2 localPx = inPos * dstRectPx.zw;
    vec2 fbPx = dstRectPx.xy + localPx;
    vec4 worldPos = modelMatrix * vec4(fbPx, 0.0, 1.0);

    vec2 outSize = max(outputSizePx.xy, vec2(1.0));
    float yFlip = outputSizePx.z;
    float d = cameraParams.z;

    if (d > 0.001) {
        float wClip = (d - worldPos.z) / d;
        vec2 camCenter = cameraParams.xy;
        vec2 camNdc = (camCenter / outSize) * 2.0 - 1.0;
        vec2 clipXy = ((worldPos.xy - camCenter) * (2.0 / outSize)) + camNdc * wClip;
        clipXy.y *= yFlip;

        // Vulkan [0, 1] hyperbolic depth: zEye = d - worldPos.z = d * wClip.
        // Closer vertices produce smaller ndcZ and win LessOrEqual depth tests.
        float zNear = d * 0.1;
        float zFar = d * 10.0;
        float clipZ = (zFar / (zFar - zNear)) * (wClip - (zNear / d));
        gl_Position = vec4(clipXy, clipZ, wClip);
    } else {
        vec2 ndc = (worldPos.xy / outSize) * 2.0 - 1.0;
        ndc.y *= yFlip;
        float zRange = max(max(outSize.x, outSize.y) * 4.0, 4096.0);
        float ndcZ = clamp(0.5 - worldPos.z / (2.0 * zRange), 0.0, 1.0);
        gl_Position = vec4(ndc, ndcZ, 1.0);
    }

    vec2 baseUv = mix(srcUv.xy, srcUv.zw, inPos);
    vTexCoord = applyWaylandBufferTransform(baseUv, flags.x);
    if ((flags.y & 4) != 0) {
        vTexCoord.y = 1.0 - vTexCoord.y;
    }
    vLocalPx = localPx;
}
