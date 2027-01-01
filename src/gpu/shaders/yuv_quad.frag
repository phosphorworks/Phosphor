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
    vec4 encodeCol0;      // From the primaries of the output to sRGB, for colorFlags.y = 2
    vec4 cornerRadiiPx;
    ivec4 flags;          // x=bufferTransform, y=formatFlags
    vec4 encodeCol1;
    vec4 encodeCol2;
    vec4 shadowParams;

    vec4 primariesCol0;
    vec4 primariesCol1;
    vec4 primariesCol2;
    ivec4 colorFlags;     // x=srcTransfer, y=target (0=sRGB, 1=linear scene, 2=extended sRGB of an HDR output), z=yuvCoeffs (1=709,2=601,3=2020), w=bit0:limited, bit1:biplanar, bit2:swapUV, bit3:windowsAbsHdr, bit4:10bitP010
    vec4 srcLuminance;    // x=minNits, y=maxNits, z=refNits, w=customPower
    vec4 dstLuminance;    // x=minNits, y=maxNits, z=refNits, w=dstPeakRel
    vec4 colorExtra;      // x=renderIntent, y=srcPeakRel, z=chromaOffsetU, w=chromaOffsetV
};

layout(binding = 1) uniform sampler2D uPlaneY;
layout(binding = 2) uniform sampler2D uPlaneU;
layout(binding = 3) uniform sampler2D uPlaneV;

const float kPqM1 = 0.1593017578125;
const float kPqM2 = 78.84375;
const float kPqC1 = 0.8359375;
const float kPqC2 = 18.8515625;
const float kPqC3 = 18.6875;

float roundedBoxSdf(vec2 p, vec2 halfSize, vec4 radii)
{
    float r = (p.x < 0.0) ? ((p.y < 0.0) ? radii.x : radii.w)
                          : ((p.y < 0.0) ? radii.y : radii.z);
    r = clamp(r, 0.0, max(0.0, min(halfSize.x, halfSize.y)));
    vec2 q = abs(p) - halfSize + vec2(r);
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;
}

vec3 sanitizeNonNeg(vec3 v)
{
    vec3 safe = mix(v, vec3(0.0), isnan(v));
    vec3 infRepl = mix(vec3(0.0), vec3(65504.0), greaterThan(safe, vec3(0.0)));
    safe = mix(safe, infRepl, isinf(safe));
    return clamp(safe, vec3(0.0), vec3(65504.0));
}

vec3 srgbEotf(vec3 x)
{
    vec3 lo = x / 12.92;
    vec3 hi = pow(max((x + 0.055) / 1.055, vec3(0.0)), vec3(2.4));
    return mix(lo, hi, greaterThan(x, vec3(0.04045)));
}

vec3 srgbOetf(vec3 x)
{
    vec3 c = clamp(sanitizeNonNeg(x), 0.0, 1.0);
    vec3 lo = c * 12.92;
    vec3 hi = 1.055 * pow(max(c, vec3(0.0031308)), vec3(1.0 / 2.4)) - 0.055;
    return mix(lo, hi, greaterThan(c, vec3(0.0031308)));
}

vec3 extendedSrgbOetf(vec3 x)
{
    vec3 c = min(abs(x), vec3(65504.0));
    vec3 lo = c * 12.92;
    vec3 hi = 1.055 * pow(max(c, vec3(0.0031308)), vec3(1.0 / 2.4)) - 0.055;
    return sign(x) * mix(lo, hi, greaterThan(c, vec3(0.0031308)));
}

// The light as the values of the target.
vec3 encodeForTarget(vec3 lin)
{
    if (colorFlags.y == 1) {
        return sanitizeNonNeg(lin);
    }
    if (colorFlags.y == 2) {
        return extendedSrgbOetf(mat3(encodeCol0.xyz, encodeCol1.xyz, encodeCol2.xyz) * sanitizeNonNeg(lin));
    }
    return srgbOetf(lin);
}

vec3 pqEotfNits(vec3 e)
{
    vec3 p = pow(clamp(e, 0.0, 1.0), vec3(1.0 / kPqM2));
    vec3 num = max(p - vec3(kPqC1), vec3(0.0));
    vec3 den = max(vec3(kPqC2) - vec3(kPqC3) * p, vec3(1e-6));
    return 10000.0 * pow(num / den, vec3(1.0 / kPqM1));
}

vec3 hlgEotfNits(vec3 e)
{
    vec3 c = clamp(e, 0.0, 1.0);
    vec3 lo = (c * c) / 3.0;
    vec3 hi = (exp((c - 0.55991073) / 0.17883277) + 0.28466892) / 12.0;
    vec3 scene = mix(lo, hi, greaterThan(c, vec3(0.5)));
    float ys = max(dot(scene, vec3(0.2627, 0.6780, 0.0593)), 1e-6);
    float ootf = pow(ys, 0.2);
    return 1000.0 * scene * ootf;
}

vec3 yuvToRgbElectrical(float ySample, float cbSample, float crSample)
{
    bool limited = ((colorFlags.w & 1) != 0);
    bool is10Bit = ((colorFlags.w & 16) != 0);

    float y;
    float cb;
    float cr;
    if (limited) {
        if (is10Bit) {
            // P010 stores 10-bit values in MSB 10 bits of uint16 (64<<6..940<<6 / 65535).
            y = (ySample - (4096.0 / 65535.0)) / (56064.0 / 65535.0);
            cb = (cbSample - (32768.0 / 65535.0)) / (57344.0 / 65535.0);
            cr = (crSample - (32768.0 / 65535.0)) / (57344.0 / 65535.0);
        } else {
            y = (ySample - (16.0 / 255.0)) / (219.0 / 255.0);
            cb = (cbSample - (128.0 / 255.0)) / (224.0 / 255.0);
            cr = (crSample - (128.0 / 255.0)) / (224.0 / 255.0);
        }
    } else {
        if (is10Bit) {
            y = ySample / (65472.0 / 65535.0);
            cb = (cbSample - (32768.0 / 65535.0)) / (65472.0 / 65535.0);
            cr = (crSample - (32768.0 / 65535.0)) / (65472.0 / 65535.0);
        } else {
            y = ySample;
            cb = cbSample - (128.0 / 255.0);
            cr = crSample - (128.0 / 255.0);
        }
    }

    float kr = 0.2126;
    float kb = 0.0722;
    if (colorFlags.z == 2) {
        kr = 0.2990;
        kb = 0.1140;
    } else if (colorFlags.z == 3) {
        kr = 0.2627;
        kb = 0.0593;
    }
    float kg = 1.0 - kr - kb;

    float r = y + 2.0 * (1.0 - kr) * cr;
    float g = y - (2.0 * kb * (1.0 - kb) / kg) * cb - (2.0 * kr * (1.0 - kr) / kg) * cr;
    float b = y + 2.0 * (1.0 - kb) * cb;
    return clamp(vec3(r, g, b), 0.0, 1.0);
}

vec3 decodeTransferToRelLinear(vec3 rgb)
{
    int tf = colorFlags.x;
    float srcRef = max(srcLuminance.z, 1.0);
    float dispScale = max(srcLuminance.y, 1.0) / srcRef;
    if (tf == 0 || tf == 9) {
        return srgbEotf(rgb) * dispScale;
    }
    if (tf == 1) {
        return rgb * dispScale;
    }
    if (tf == 2) {
        return pow(max(rgb, vec3(0.0)), vec3(2.2)) * dispScale;
    }
    if (tf == 3) {
        return pow(max(rgb, vec3(0.0)), vec3(2.8)) * dispScale;
    }
    if (tf == 4) {
        return pow(max(rgb, vec3(0.0)), vec3(2.4)) * dispScale;
    }
    if (tf == 5) {
        float denom = ((colorFlags.w & 8) != 0 && colorFlags.y != 0) ? max(dstLuminance.z, 1.0) : srcRef;
        return pqEotfNits(rgb) / denom;
    }
    if (tf == 6) {
        return hlgEotfNits(rgb) / srcRef;
    }
    if (tf == 8) {
        return pow(max(rgb, vec3(0.0)), vec3(clamp(srcLuminance.w, 1.0, 10.0))) * dispScale;
    }
    return srgbEotf(rgb) * dispScale;
}

vec3 toneMapLuminance(vec3 rgb, float srcPeakRel, float dstPeakRel, bool bt2020Luma)
{
    vec3 clamped = sanitizeNonNeg(rgb);
    if (srcPeakRel <= dstPeakRel * 1.01) {
        return clamped;
    }
    vec3 w = bt2020Luma ? vec3(0.2627, 0.6780, 0.0593) : vec3(0.2126, 0.7152, 0.0722);
    float y = dot(clamped, w);
    int intent = int(colorExtra.x + 0.5);
    if (intent == 1 || intent == 3 || intent == 5) {
        if (y <= dstPeakRel || y <= 1e-6) {
            return clamped;
        }
        return clamped * (dstPeakRel / y);
    }
    float knee = (dstPeakRel <= 1.05) ? 0.5 : (0.75 * dstPeakRel);
    if (y <= knee || y <= 1e-6) {
        return clamped;
    }
    float span = max(dstPeakRel - knee, 1e-4);
    float excess = y - knee;
    float mappedY = knee + span * (1.0 - span / (excess + span));
    return clamped * (mappedY / y);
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
    if (mask <= 0.0) {
        discard;
    }

    float ySample = texture(uPlaneY, vTexCoord).r;
    vec2 uvCoord = vTexCoord + colorExtra.zw;
    float cbSample;
    float crSample;
    if ((colorFlags.w & 2) != 0) {
        vec2 uv = texture(uPlaneU, uvCoord).rg;
        cbSample = uv.x;
        crSample = uv.y;
    } else {
        float p1 = texture(uPlaneU, uvCoord).r;
        float p2 = texture(uPlaneV, uvCoord).r;
        if ((colorFlags.w & 4) != 0) {
            cbSample = p2;
            crSample = p1;
        } else {
            cbSample = p1;
            crSample = p2;
        }
    }

    vec3 rgbElec = yuvToRgbElectrical(ySample, cbSample, crSample);
    vec3 lin = decodeTransferToRelLinear(rgbElec);

    mat3 primMat = mat3(primariesCol0.xyz, primariesCol1.xyz, primariesCol2.xyz);
    lin = primMat * lin;

    bool dstIsHdr = (colorFlags.y != 0);
    float dstPeakRel = max(dstLuminance.w, 1.0);
    float srcPeakRel = max(colorExtra.y, 1.0);
    lin = toneMapLuminance(lin, srcPeakRel, dstPeakRel, dstIsHdr);

    fragColor = vec4(encodeForTarget(lin) * mask, mask);
}
