// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/IBackend.h>
#include <core/FramePlan.h>

#include <algorithm>
#include <optional>

namespace Phosphor {

/// True if the peak, the primaries and the SDR brightness of two pictures are the same.
[[nodiscard]] inline bool haveSameColors(const ColorImageDescription& a, const ColorImageDescription& b) noexcept
{
    return a.referenceLuminanceNits == b.referenceLuminanceNits
        && a.masteringMaxLuminanceNits == b.masteringMaxLuminanceNits && a.primariesCoords == b.primariesCoords;
}

/// What the pixels of the linear scene of an HDR output are.
[[nodiscard]] inline ColorImageDescription linearDescriptionOf(float sdrBrightnessNits,
                                                               const ColorImageDescription& output)
{
    const float reference = std::max(sdrBrightnessNits, 1.0f);
    ColorImageDescription color = output;
    color.transfer = TransferFunction::ExtLinear;
    color.hasMasteringDisplay = true;
    color.masteringMaxLuminanceNits = std::max(color.maxLuminanceNits, reference);
    color.maxLuminanceNits = reference;
    color.referenceLuminanceNits = reference;
    return color;
}

/// The same light as sRGB values. Highlights are larger than 1, and colors that sRGB cannot hold are negative.
[[nodiscard]] inline ColorImageDescription extendedSrgbDescriptionOf(float sdrBrightnessNits,
                                                                     const ColorImageDescription& output)
{
    ColorImageDescription color = linearDescriptionOf(sdrBrightnessNits, output);
    color.transfer = TransferFunction::ExtSrgb;
    color.primaries = ColorPrimaries::Srgb;
    color.primariesCoords = namedPrimariesCoords(ColorPrimaries::Srgb);
    return color;
}

/// The colors of the pixels that a pass writes.
struct TargetColors
{
    PassColors encoding = PassColors::Srgb;
    float sdrBrightnessNits = kDefaultSdrBrightnessNits;
    ColorImageDescription output = makeDefaultSdrImageDescription(kDefaultSdrBrightnessNits, 1);

    /// The colors of the scene of @p plan, which is linear when @p isHdr is set.
    [[nodiscard]] static TargetColors ofScene(const OutputFramePlan& plan, bool isHdr)
    {
        return {isHdr ? PassColors::Scene : PassColors::Srgb, plan.sdrBrightnessNits, plan.colorDescription};
    }

    /// The colors of an offscreen pass for @p output that asks for @p wanted.
    [[nodiscard]] static TargetColors ofPass(const OutputHot* output, PassColors wanted)
    {
        if (!output || !output->hdrEnabled || wanted == PassColors::Srgb) {
            return {};
        }
        return {wanted, output->sdrBrightnessNits, output->colorDescription};
    }

    /// The colors of the pictures that a pack reads when it draws into this target.
    [[nodiscard]] TargetColors ofPackPictures() const
    {
        return isWide() ? TargetColors{PassColors::ExtendedSrgb, sdrBrightnessNits, output} : TargetColors{};
    }

    [[nodiscard]] bool isLinear() const noexcept
    {
        return encoding == PassColors::Scene;
    }

    /// True if the target holds the highlights and the colors that 8-bit sRGB cannot hold.
    [[nodiscard]] bool isWide() const noexcept
    {
        return encoding != PassColors::Srgb;
    }

    [[nodiscard]] float peak() const noexcept
    {
        return isWide() ? std::max(output.maxLuminanceNits / std::max(sdrBrightnessNits, 1.0f), 1.0f) : 1.0f;
    }

    /// What the pixels are. Nothing stands for 8-bit sRGB.
    [[nodiscard]] std::optional<ColorImageDescription> description() const
    {
        switch (encoding) {
        case PassColors::Scene:
            return linearDescriptionOf(sdrBrightnessNits, output);
        case PassColors::ExtendedSrgb:
            return extendedSrgbDescriptionOf(sdrBrightnessNits, output);
        case PassColors::Srgb:
            break;
        }
        return std::nullopt;
    }

    /// True if the pixels of a picture go into the target as they are. Without a @p source, the picture is sRGB.
    [[nodiscard]] bool takesUnchanged(const ColorImageDescription* source) const
    {
        if (!source) {
            return !isLinear();
        }
        const std::optional<ColorImageDescription> own = description();
        return own && own->transfer == source->transfer && haveSameColors(*own, *source);
    }

    /// True if a picture has the highlights and the SDR brightness of this output, in either of the wide encodings.
    [[nodiscard]] bool isOfSameOutput(const ColorImageDescription& source) const
    {
        switch (source.transfer) {
        case TransferFunction::ExtLinear:
            return haveSameColors(linearDescriptionOf(sdrBrightnessNits, output), source);
        case TransferFunction::ExtSrgb:
            return haveSameColors(extendedSrgbDescriptionOf(sdrBrightnessNits, output), source);
        default:
            return false;
        }
    }

    /// True if the shader of tilted windows can draw a picture into the target. It changes the encoding to linear
    /// light, but it has no tone mapping. Without a @p source, the picture is sRGB.
    [[nodiscard]] bool canTilt(const ColorImageDescription* source) const
    {
        return !source || (isLinear() ? isOfSameOutput(*source) : takesUnchanged(source));
    }
};

} // namespace Phosphor
