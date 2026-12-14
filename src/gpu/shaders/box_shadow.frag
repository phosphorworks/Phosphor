// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#version 450

layout(location = 0) in vec2 vLocalPx;

layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform QuadParams {
    vec4 dstRectPx;
    vec4 outputSizePx;
    vec4 srcUv;
    vec4 colorRgba;
    vec4 cornerRadiiPx;
    ivec4 flags;
    vec4 cutoutRectPx;   // x, y (relative to dstRectPx.xy), width, height
    vec4 cutoutRadiiPx;  // TL, TR, BR, BL in framebuffer pixels
    vec4 shadowParams;   // x = shadowSoftnessPx, yz = shadowOffsetPx, w reserved
};

float roundedBoxSdf(vec2 p, vec2 halfSize, vec4 radii)
{
    float r = (p.x < 0.0) ? ((p.y < 0.0) ? radii.x : radii.w)
                          : ((p.y < 0.0) ? radii.y : radii.z);
    r = clamp(r, 0.0, max(0.0, min(halfSize.x, halfSize.y)));
    vec2 q = abs(p) - halfSize + vec2(r);
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;
}

// Fast polynomial approximation of erf(x) (max error < 1.5e-4, branch-free).
vec2 erfApprox(vec2 x)
{
    vec2 s = sign(x);
    vec2 a = abs(x);
    vec2 t = 1.0 + (0.278393 + (0.230389 + 0.078108 * (a * a)) * a) * a;
    t *= t;
    return s - s / (t * t);
}

// 1D analytical Gaussian integral across a horizontal slice of a rounded box
// with independent left/right corner radii for that vertical slice.
float roundedBoxShadowX(float x, float y, float sigma, vec4 radii, vec2 halfSize)
{
    float maxR = max(0.0, min(halfSize.x, halfSize.y));
    float rLeft = clamp((y < 0.0) ? radii.x : radii.w, 0.0, maxR);
    float rRight = clamp((y < 0.0) ? radii.y : radii.z, 0.0, maxR);

    float deltaL = min(halfSize.y - rLeft - abs(y), 0.0);
    float deltaR = min(halfSize.y - rRight - abs(y), 0.0);
    float leftEdge = -(halfSize.x - rLeft + sqrt(max(0.0, rLeft * rLeft - deltaL * deltaL)));
    float rightEdge = halfSize.x - rRight + sqrt(max(0.0, rRight * rRight - deltaR * deltaR));

    vec2 integral = 0.5 + 0.5 * erfApprox((vec2(x) - vec2(leftEdge, rightEdge)) * (0.70710678 / sigma));
    return integral.x - integral.y;
}

// Single-pass analytical Gaussian rounded-box shadow (1D erf + 4 vertical quadrature taps).
float roundedBoxShadow(vec2 p, vec2 halfSize, float sigma, vec4 radii)
{
    float low = p.y - halfSize.y;
    float high = p.y + halfSize.y;
    float start = clamp(-3.0 * sigma, low, high);
    float end = clamp(3.0 * sigma, low, high);
    float stepSize = (end - start) * 0.25;
    if (stepSize <= 1e-4) {
        return 0.0;
    }

    float y = start + stepSize * 0.5;
    float value = 0.0;
    float invTwoSigmaSq = 0.5 / (sigma * sigma);
    for (int i = 0; i < 4; ++i) {
        float weight = exp(-y * y * invTwoSigmaSq);
        value += roundedBoxShadowX(p.x, p.y - y, sigma, radii, halfSize) * weight;
        y += stepSize;
    }
    return clamp(value * (stepSize / (2.50662827 * sigma)), 0.0, 1.0);
}

void main()
{
    bool hasCutout = (cutoutRectPx.z > 0.0 && cutoutRectPx.w > 0.0);
    if (!hasCutout || shadowParams.x <= 0.0) {
        discard;
    }

    vec2 cutHalf = cutoutRectPx.zw * 0.5;
    vec2 cutCenter = cutoutRectPx.xy + cutHalf;

    // Un-offset interior cutout ensures translucent windows never receive interior shadow tint.
    float dCut = roundedBoxSdf(vLocalPx - cutCenter, cutHalf, cutoutRadiiPx);
    float cutMask = smoothstep(-0.5, 0.5, dCut);
    if (cutMask <= 0.0) {
        discard;
    }

    vec2 pShadow = vLocalPx - (cutCenter + shadowParams.yz);
    float radius = max(shadowParams.x, 1.0);
    float sigma = max(radius * 0.42, 0.75);
    float shadow = roundedBoxShadow(pShadow, cutHalf, sigma, cutoutRadiiPx);

    // Smoothly taper the Gaussian tail to zero before the shadow quad boundary.
    float dShadow = roundedBoxSdf(pShadow, cutHalf, cutoutRadiiPx);
    float edgeTaper = 1.0 - smoothstep(radius * 0.85, radius, max(0.0, dShadow));

    float mask = outputSizePx.w * cutMask * shadow * edgeTaper;
    if (mask <= 0.0) {
        discard;
    }
    fragColor = colorRgba * mask;
}
