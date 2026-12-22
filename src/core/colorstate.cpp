// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/ColorState.h>

#include <algorithm>
#include <cmath>

namespace Phosphor {
namespace {

struct Mat3
{
    // Row-major 3x3 matrix.
    double m[3][3]{};
};

[[nodiscard]] Mat3 identityMat3() noexcept
{
    Mat3 r{};
    r.m[0][0] = 1.0;
    r.m[1][1] = 1.0;
    r.m[2][2] = 1.0;
    return r;
}

[[nodiscard]] Mat3 mulMat3(const Mat3& a, const Mat3& b) noexcept
{
    Mat3 r{};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
        }
    }
    return r;
}

[[nodiscard]] std::array<double, 3> mulMat3Vec(const Mat3& a, const std::array<double, 3>& v) noexcept
{
    return {
        a.m[0][0] * v[0] + a.m[0][1] * v[1] + a.m[0][2] * v[2],
        a.m[1][0] * v[0] + a.m[1][1] * v[1] + a.m[1][2] * v[2],
        a.m[2][0] * v[0] + a.m[2][1] * v[1] + a.m[2][2] * v[2],
    };
}

[[nodiscard]] bool invertMat3(const Mat3& a, Mat3& out) noexcept
{
    const double c00 = a.m[1][1] * a.m[2][2] - a.m[1][2] * a.m[2][1];
    const double c01 = -(a.m[1][0] * a.m[2][2] - a.m[1][2] * a.m[2][0]);
    const double c02 = a.m[1][0] * a.m[2][1] - a.m[1][1] * a.m[2][0];
    const double c10 = -(a.m[0][1] * a.m[2][2] - a.m[0][2] * a.m[2][1]);
    const double c11 = a.m[0][0] * a.m[2][2] - a.m[0][2] * a.m[2][0];
    const double c12 = -(a.m[0][0] * a.m[2][1] - a.m[0][1] * a.m[2][0]);
    const double c20 = a.m[0][1] * a.m[1][2] - a.m[0][2] * a.m[1][1];
    const double c21 = -(a.m[0][0] * a.m[1][2] - a.m[0][2] * a.m[1][0]);
    const double c22 = a.m[0][0] * a.m[1][1] - a.m[0][1] * a.m[1][0];

    const double det = a.m[0][0] * c00 + a.m[0][1] * c01 + a.m[0][2] * c02;
    if (!std::isfinite(det) || std::abs(det) < 1e-12) {
        return false;
    }
    const double invDet = 1.0 / det;
    out.m[0][0] = c00 * invDet;
    out.m[0][1] = c10 * invDet;
    out.m[0][2] = c20 * invDet;
    out.m[1][0] = c01 * invDet;
    out.m[1][1] = c11 * invDet;
    out.m[1][2] = c21 * invDet;
    out.m[2][0] = c02 * invDet;
    out.m[2][1] = c12 * invDet;
    out.m[2][2] = c22 * invDet;
    return true;
}

[[nodiscard]] std::array<double, 3> xyToXyz(const CieXy& p) noexcept
{
    const double x = static_cast<double>(p.x);
    const double y = static_cast<double>(p.y);
    return {x / y, 1.0, (1.0 - x - y) / y};
}

[[nodiscard]] bool rgbToXyzMatrix(const ColorPrimariesCoords& c, Mat3& out) noexcept
{
    if (!arePrimariesCoordsValid(c)) {
        return false;
    }
    const auto xr = xyToXyz(c.r);
    const auto xg = xyToXyz(c.g);
    const auto xb = xyToXyz(c.b);
    const auto xw = xyToXyz(c.w);

    Mat3 prim{};
    for (int row = 0; row < 3; ++row) {
        prim.m[row][0] = xr[static_cast<std::size_t>(row)];
        prim.m[row][1] = xg[static_cast<std::size_t>(row)];
        prim.m[row][2] = xb[static_cast<std::size_t>(row)];
    }
    Mat3 invPrim{};
    if (!invertMat3(prim, invPrim)) {
        return false;
    }
    const auto s = mulMat3Vec(invPrim, xw);
    if (s[0] <= 0.0 || s[1] <= 0.0 || s[2] <= 0.0) {
        return false;
    }
    for (int row = 0; row < 3; ++row) {
        out.m[row][0] = prim.m[row][0] * s[0];
        out.m[row][1] = prim.m[row][1] * s[1];
        out.m[row][2] = prim.m[row][2] * s[2];
    }
    return true;
}

[[nodiscard]] Mat3 bradfordAdapt(const CieXy& srcW, const CieXy& dstW) noexcept
{
    if (std::abs(srcW.x - dstW.x) < 1e-5f && std::abs(srcW.y - dstW.y) < 1e-5f) {
        return identityMat3();
    }
    // Standard Bradford cone response matrix.
    static constexpr Mat3 kBradford{
        {{0.8951000, 0.2664000, -0.1614000}, {-0.7502000, 1.7135000, 0.0367000}, {0.0389000, -0.0685000, 1.0296000}}};
    static constexpr Mat3 kBradfordInv{
        {{0.9869929, -0.1470543, 0.1599627}, {0.4323053, 0.5183603, 0.0492912}, {-0.0085287, 0.0400428, 0.9684867}}};
    const auto srcCone = mulMat3Vec(kBradford, xyToXyz(srcW));
    const auto dstCone = mulMat3Vec(kBradford, xyToXyz(dstW));
    if (std::abs(srcCone[0]) < 1e-9 || std::abs(srcCone[1]) < 1e-9 || std::abs(srcCone[2]) < 1e-9) {
        return identityMat3();
    }
    Mat3 diag{};
    diag.m[0][0] = dstCone[0] / srcCone[0];
    diag.m[1][1] = dstCone[1] / srcCone[1];
    diag.m[2][2] = dstCone[2] / srcCone[2];
    return mulMat3(kBradfordInv, mulMat3(diag, kBradford));
}

[[nodiscard]] bool coordsClose(const CieXy& a, const CieXy& b, float eps = 1e-3f) noexcept
{
    return std::abs(a.x - b.x) < eps && std::abs(a.y - b.y) < eps;
}

} // namespace

ColorPrimariesCoords namedPrimariesCoords(ColorPrimaries primaries) noexcept
{
    switch (primaries) {
    case ColorPrimaries::Bt2020:
        return ColorPrimariesCoords{
            CieXy{0.708f, 0.292f},
            CieXy{0.170f, 0.797f},
            CieXy{0.131f, 0.046f},
            CieXy{0.3127f, 0.3290f},
        };
    case ColorPrimaries::DisplayP3:
        return ColorPrimariesCoords{
            CieXy{0.680f, 0.320f},
            CieXy{0.265f, 0.690f},
            CieXy{0.150f, 0.060f},
            CieXy{0.3127f, 0.3290f},
        };
    case ColorPrimaries::DciP3:
        return ColorPrimariesCoords{
            CieXy{0.680f, 0.320f},
            CieXy{0.265f, 0.690f},
            CieXy{0.150f, 0.060f},
            CieXy{0.314f, 0.351f},
        };
    case ColorPrimaries::AdobeRgb:
        return ColorPrimariesCoords{
            CieXy{0.640f, 0.330f},
            CieXy{0.210f, 0.710f},
            CieXy{0.150f, 0.060f},
            CieXy{0.3127f, 0.3290f},
        };
    case ColorPrimaries::Srgb:
    case ColorPrimaries::Custom:
    default:
        return srgbPrimariesCoords();
    }
}

bool arePrimariesCoordsValid(const ColorPrimariesCoords& c) noexcept
{
    const auto validPt = [](const CieXy& p) noexcept {
        return std::isfinite(p.x) && std::isfinite(p.y) && p.x >= 0.0f && p.x <= 1.0f && p.y > 1e-4f && p.y <= 1.0f
            && (p.x + p.y) <= 1.0f + 1e-4f;
    };
    if (!validPt(c.r) || !validPt(c.g) || !validPt(c.b) || !validPt(c.w)) {
        return false;
    }
    const double area2 = static_cast<double>(c.g.x - c.r.x) * static_cast<double>(c.b.y - c.r.y)
        - static_cast<double>(c.g.y - c.r.y) * static_cast<double>(c.b.x - c.r.x);
    return std::abs(area2) > 1e-5;
}

bool ColorImageDescription::matchesForDirectScanout(const ColorImageDescription& other) const noexcept
{
    auto canonicalTf = [](TransferFunction tf) noexcept {
        return (tf == TransferFunction::CompoundPower24) ? TransferFunction::Srgb : tf;
    };
    if (canonicalTf(transfer) != canonicalTf(other.transfer)) {
        return false;
    }
    if (transfer == TransferFunction::CustomPower && std::abs(customPower - other.customPower) > 0.02f) {
        return false;
    }
    if (primaries != ColorPrimaries::Custom && other.primaries != ColorPrimaries::Custom) {
        if (primaries != other.primaries) {
            return false;
        }
    } else if (!coordsClose(primariesCoords.r, other.primariesCoords.r)
               || !coordsClose(primariesCoords.g, other.primariesCoords.g)
               || !coordsClose(primariesCoords.b, other.primariesCoords.b)
               || !coordsClose(primariesCoords.w, other.primariesCoords.w)) {
        return false;
    }
    return true;
}

ColorImageDescription makeDefaultSdrImageDescription(float sdrBrightnessNits, std::uint64_t identity) noexcept
{
    const float refNits = std::clamp(sdrBrightnessNits, kMinSdrBrightnessNits, kMaxSdrBrightnessNits);
    ColorImageDescription desc;
    desc.identity = identity;
    desc.primaries = ColorPrimaries::Srgb;
    desc.primariesCoords = namedPrimariesCoords(ColorPrimaries::Srgb);
    desc.transfer = TransferFunction::Srgb;
    desc.minLuminanceNits = 0.2f;
    desc.maxLuminanceNits = refNits;
    desc.referenceLuminanceNits = refNits;
    desc.hasMasteringDisplay = false;
    return desc;
}

ColorImageDescription makeHdrPqImageDescription(float maxLuminanceNits, float maxFallNits, float minLuminanceNits,
                                                float sdrBrightnessNits, std::uint64_t identity) noexcept
{
    const float refNits = std::clamp(sdrBrightnessNits, kMinSdrBrightnessNits, kMaxSdrBrightnessNits);
    const float peakNits = std::clamp(maxLuminanceNits > 0.0f ? maxLuminanceNits : 1000.0f, refNits, 10000.0f);
    const float minNits = std::clamp(minLuminanceNits, 0.0001f, 5.0f);
    const float fallNits = std::clamp(maxFallNits > 0.0f ? maxFallNits : peakNits * 0.5f, refNits, peakNits);
    ColorImageDescription desc;
    desc.identity = identity;
    desc.primaries = ColorPrimaries::Bt2020;
    desc.primariesCoords = namedPrimariesCoords(ColorPrimaries::Bt2020);
    desc.transfer = TransferFunction::St2084Pq;
    desc.minLuminanceNits = minNits;
    desc.maxLuminanceNits = peakNits;
    desc.referenceLuminanceNits = refNits;
    desc.hasMasteringDisplay = true;
    desc.masteringPrimaries = desc.primariesCoords;
    desc.masteringMinLuminanceNits = minNits;
    desc.masteringMaxLuminanceNits = peakNits;
    desc.maxCll = static_cast<std::uint32_t>(std::lround(peakNits));
    desc.maxFall = static_cast<std::uint32_t>(std::lround(fallNits));
    return desc;
}

std::array<float, 12> computePrimariesMatrixStd140(const ColorPrimariesCoords& src, const ColorPrimariesCoords& dst,
                                                   bool adaptWhitePoint) noexcept
{
    Mat3 result = identityMat3();
    if (!coordsClose(src.r, dst.r, 1e-5f) || !coordsClose(src.g, dst.g, 1e-5f) || !coordsClose(src.b, dst.b, 1e-5f)
        || !coordsClose(src.w, dst.w, 1e-5f)) {
        Mat3 srcToXyz{};
        Mat3 dstToXyz{};
        Mat3 xyzToDst{};
        if (rgbToXyzMatrix(src, srcToXyz) && rgbToXyzMatrix(dst, dstToXyz) && invertMat3(dstToXyz, xyzToDst)) {
            const Mat3 adapt = adaptWhitePoint ? bradfordAdapt(src.w, dst.w) : identityMat3();
            result = mulMat3(xyzToDst, mulMat3(adapt, srcToXyz));
        }
    }
    // Column-major 3x3 padded to 3 vec4s for GLSL std140 mat3 layout.
    return {
        static_cast<float>(result.m[0][0]), static_cast<float>(result.m[1][0]),
        static_cast<float>(result.m[2][0]), 0.0f,
        static_cast<float>(result.m[0][1]), static_cast<float>(result.m[1][1]),
        static_cast<float>(result.m[2][1]), 0.0f,
        static_cast<float>(result.m[0][2]), static_cast<float>(result.m[1][2]),
        static_cast<float>(result.m[2][2]), 0.0f,
    };
}

} // namespace Phosphor
