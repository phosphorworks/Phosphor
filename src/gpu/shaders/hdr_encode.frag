// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#version 450

layout(location = 0) in vec2 vTexCoord;
layout(location = 1) in vec2 vLocalPx;

layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform ColorParams {
    vec4 dstRectPx;
    vec4 outputSizePx;
    vec4 srcUv;
    vec4 colorRgba;
    vec4 cornerRadiiPx;
    ivec4 flags;          // y bit1 = swizzleRB (XRGB2101010 / ARGB2101010), z bit0 = invertColors, z bit1 = grayscale
    vec4 cutoutRectPx;
    vec4 cutoutRadiiPx;
    vec4 shadowParams;

    vec4 primariesCol0;
    vec4 primariesCol1;
    vec4 primariesCol2;
    ivec4 colorFlags;     // y=dstTransfer (0=sRGB capture, 5=ST2084 PQ)
    vec4 srcLuminance;
    vec4 dstLuminance;    // x=minNits, y=maxNits, z=sdrBrightnessNits, w=dstPeakRel
    vec4 colorExtra;
};

layout(binding = 1) uniform sampler2D uTexture;

// A highlight in an sRGB capture is halfway to white when it is this much brighter than the white of SDR content.
const float kHalfWhiteExcess = 3.0;

const float kPqM1 = 0.1593017578125;
const float kPqM2 = 78.84375;
const float kPqC1 = 0.8359375;
const float kPqC2 = 18.8515625;
const float kPqC3 = 18.6875;

vec3 pqOetfFromNits(vec3 nits)
{
    vec3 l = clamp(nits / 10000.0, 0.0, 1.0);
    vec3 lm1 = pow(l, vec3(kPqM1));
    vec3 num = vec3(kPqC1) + vec3(kPqC2) * lm1;
    vec3 den = vec3(1.0) + vec3(kPqC3) * lm1;
    return pow(num / den, vec3(kPqM2));
}

vec3 sanitizeNonNeg(vec3 v)
{
    vec3 safe = mix(v, vec3(0.0), isnan(v));
    vec3 infRepl = mix(vec3(0.0), vec3(65504.0), greaterThan(safe, vec3(0.0)));
    safe = mix(safe, infRepl, isinf(safe));
    return clamp(safe, vec3(0.0), vec3(65504.0));
}

vec3 srgbOetf(vec3 x)
{
    vec3 c = clamp(sanitizeNonNeg(x), 0.0, 1.0);
    vec3 lo = c * 12.92;
    vec3 hi = 1.055 * pow(max(c, vec3(0.0031308)), vec3(1.0 / 2.4)) - 0.055;
    return mix(lo, hi, greaterThan(c, vec3(0.0031308)));
}

void main()
{
    vec4 c = texture(uTexture, vTexCoord);
    vec3 lin = sanitizeNonNeg(c.rgb);
    if ((flags.z & 2) != 0) {
        // Rec. 2020 luminance weights for the linear BT.2020 scene buffer.
        float luma = dot(lin, vec3(0.2627, 0.6780, 0.0593));
        lin = vec3(luma);
    }

    vec3 outRgb;
    if (colorFlags.y == 5) {
        float refNits = max(dstLuminance.z, 1.0);
        float maxNits = max(dstLuminance.y, refNits);
        vec3 nits = min(lin * refNits, vec3(maxNits));
        outRgb = pqOetfFromNits(nits);
        if ((flags.z & 1) != 0) {
            vec3 pqMax = pqOetfFromNits(vec3(maxNits));
            outRgb = max(pqMax - outRgb, vec3(0.0));
        }
    } else {
        // Tone-map HDR linear scene (BT.2020) to SDR sRGB (for 8-bit capture readback).
        mat3 primMat = mat3(primariesCol0.xyz, primariesCol1.xyz, primariesCol2.xyz);
        vec3 srgbLin = sanitizeNonNeg(primMat * lin);
        // Colors up to the white of SDR content stay as they are. A brighter gray becomes white. A highlight with a
        // color keeps its hue, and it gets closer to white the brighter it is.
        float brightest = max(srgbLin.r, max(srgbLin.g, srgbLin.b));
        if (brightest > 1.0) {
            float excess = brightest - 1.0;
            srgbLin = mix(srgbLin / brightest, vec3(1.0), excess / (excess + kHalfWhiteExcess));
        }
        outRgb = srgbOetf(srgbLin);
        if ((flags.z & 1) != 0) {
            outRgb = vec3(1.0) - clamp(outRgb, 0.0, 1.0);
        }
    }

    vec4 outColor = vec4(outRgb, 1.0);
    if ((flags.y & 2) != 0) {
        outColor = outColor.bgra;
    }
    fragColor = outColor;
}
