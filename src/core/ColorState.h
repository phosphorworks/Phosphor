// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cmath>
#include <cstdint>

namespace Phosphor {

/// Named color gamut primaries supported by wp_color_manager_v1.
enum class ColorPrimaries : std::uint8_t {
    Srgb = 0,
    Bt2020 = 1,
    DisplayP3 = 2,
    DciP3 = 3,
    AdobeRgb = 4,
    Custom = 5,
};

/// Named or parametric transfer functions supported by wp_color_manager_v1.
enum class TransferFunction : std::uint8_t {
    Srgb = 0,
    ExtLinear = 1,
    Gamma22 = 2,
    Gamma28 = 3,
    Bt1886 = 4,
    St2084Pq = 5,
    Hlg = 6,
    ExtSrgb = 7,
    CustomPower = 8,
    CompoundPower24 = 9,
};

/// Rendering intent attached to a surface image description.
enum class RenderIntent : std::uint8_t {
    Perceptual = 0,
    Relative = 1,
    Saturation = 2,
    Absolute = 3,
    RelativeBpc = 4,
    AbsoluteNoAdaptation = 5,
};

/// Alpha premultiplication mode from wp_color_representation_v1.
enum class AlphaMode : std::uint8_t {
    PremultipliedElectrical = 0,
    PremultipliedOptical = 1,
    Straight = 2,
};

/// Matrix coefficients for YUV-to-RGB conversion (wp_color_representation_v1).
enum class YuvCoefficients : std::uint8_t {
    Identity = 0,
    Bt709 = 1,
    Bt601 = 2,
    Bt2020 = 3,
};

/// Sample value quantization range (wp_color_representation_v1).
enum class ColorRange : std::uint8_t {
    Full = 0,
    Limited = 1,
};

/// Chroma sample siting (wp_color_representation_v1).
enum class ChromaLocation : std::uint8_t {
    Type0 = 0,
    Type1 = 1,
    Type2 = 2,
    Type3 = 3,
    Type4 = 4,
    Type5 = 5,
};

struct CieXy
{
    float x = 0.0f;
    float y = 0.0f;

    [[nodiscard]] bool operator==(const CieXy&) const noexcept = default;
};

struct ColorPrimariesCoords
{
    CieXy r{0.64f, 0.33f};
    CieXy g{0.30f, 0.60f};
    CieXy b{0.15f, 0.06f};
    CieXy w{0.3127f, 0.3290f};

    [[nodiscard]] bool operator==(const ColorPrimariesCoords&) const noexcept = default;
};

/// Return standard CIE 1931 xy chromaticity coordinates for a named gamut.
[[nodiscard]] ColorPrimariesCoords namedPrimariesCoords(ColorPrimaries primaries) noexcept;

/// Return default CIE 1931 xy coordinates for sRGB / BT.709.
[[nodiscard]] constexpr ColorPrimariesCoords srgbPrimariesCoords() noexcept
{
    return ColorPrimariesCoords{
        CieXy{0.64f, 0.33f},
        CieXy{0.30f, 0.60f},
        CieXy{0.15f, 0.06f},
        CieXy{0.3127f, 0.3290f},
    };
}

/// Complete POD color image description for surfaces and outputs.
struct ColorImageDescription
{
    std::uint64_t identity = 1;
    ColorPrimaries primaries = ColorPrimaries::Srgb;
    ColorPrimariesCoords primariesCoords = srgbPrimariesCoords();
    TransferFunction transfer = TransferFunction::Srgb;
    float customPower = 2.2f;
    float minLuminanceNits = 0.2f;
    float maxLuminanceNits = 80.0f;
    float referenceLuminanceNits = 80.0f;
    bool hasMasteringDisplay = false;
    ColorPrimariesCoords masteringPrimaries = srgbPrimariesCoords();
    float masteringMinLuminanceNits = 0.0f;
    float masteringMaxLuminanceNits = 0.0f;
    std::uint32_t maxCll = 0;
    std::uint32_t maxFall = 0;
    bool isWindowsScRgb = false;
    bool isWindowsBt2100 = false;

    [[nodiscard]] bool isDefaultSrgb() const noexcept
    {
        const bool isSrgbTf = (transfer == TransferFunction::Srgb || transfer == TransferFunction::CompoundPower24);
        return !isWindowsScRgb && !isWindowsBt2100 && primaries == ColorPrimaries::Srgb && isSrgbTf
            && std::abs(referenceLuminanceNits - 80.0f) < 1.0f && maxLuminanceNits <= 100.0f;
    }

    [[nodiscard]] bool isHdr() const noexcept
    {
        return transfer == TransferFunction::St2084Pq || transfer == TransferFunction::Hlg
            || transfer == TransferFunction::ExtLinear || transfer == TransferFunction::ExtSrgb
            || maxLuminanceNits > referenceLuminanceNits * 1.05f;
    }

    [[nodiscard]] bool operator==(const ColorImageDescription&) const noexcept = default;

    /// True when two color image descriptions are close enough for zero-copy direct scanout.
    [[nodiscard]] bool matchesForDirectScanout(const ColorImageDescription& other) const noexcept;
};

/// Double-buffered color representation state from wp_color_representation_v1.
struct ColorRepresentationState
{
    AlphaMode alphaMode = AlphaMode::PremultipliedElectrical;
    YuvCoefficients coefficients = YuvCoefficients::Identity;
    ColorRange range = ColorRange::Full;
    ChromaLocation chromaLocation = ChromaLocation::Type0;
    bool hasExplicitCoefficients = false;
    bool hasExplicitChromaLocation = false;

    [[nodiscard]] constexpr bool isDefaultRgb() const noexcept
    {
        return alphaMode == AlphaMode::PremultipliedElectrical && !hasExplicitCoefficients && !hasExplicitChromaLocation
            && coefficients == YuvCoefficients::Identity && range == ColorRange::Full;
    }
};

/// Single source of truth for SDR reference white brightness bounds and default (nits).
inline constexpr float kDefaultSdrBrightnessNits = 200.0f;
inline constexpr float kMinSdrBrightnessNits = 80.0f;
inline constexpr float kMaxSdrBrightnessNits = 600.0f;

/// Build the default SDR sRGB output image description for a given SDR reference brightness.
[[nodiscard]] ColorImageDescription makeDefaultSdrImageDescription(float sdrBrightnessNits = kDefaultSdrBrightnessNits,
                                                                   std::uint64_t identity = 1) noexcept;

/// Build an HDR BT.2020 + ST.2084 PQ output image description from display luminance capabilities.
[[nodiscard]] ColorImageDescription makeHdrPqImageDescription(float maxLuminanceNits, float maxFallNits,
                                                              float minLuminanceNits, float sdrBrightnessNits,
                                                              std::uint64_t identity = 2) noexcept;

/// Compute a 3x3 column-major std140-padded chromaticity conversion matrix (12 floats = 3 vec4 columns)
/// from @p src primaries to @p dst primaries. When @p adaptWhitePoint is true, applies Bradford
/// chromatic adaptation between white points (skipped for RenderIntent::Absolute and
/// RenderIntent::AbsoluteNoAdaptation).
[[nodiscard]] std::array<float, 12> computePrimariesMatrixStd140(const ColorPrimariesCoords& src,
                                                                 const ColorPrimariesCoords& dst,
                                                                 bool adaptWhitePoint = true) noexcept;

/// Check whether CIE 1931 xy primaries form a valid non-degenerate gamut triangle.
[[nodiscard]] bool arePrimariesCoordsValid(const ColorPrimariesCoords& coords) noexcept;

} // namespace Phosphor
