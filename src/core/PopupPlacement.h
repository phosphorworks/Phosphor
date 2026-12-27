// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/RectRegion.h>

#include <cstdint>

namespace Phosphor {

/// The rules of an xdg_positioner. The places are relative to the window geometry of the parent.
struct XdgPositionerHot
{
    std::int32_t width = 0;
    std::int32_t height = 0;
    RectI anchorRect;
    bool hasAnchorRect = false;
    std::uint32_t anchor = 0;
    std::uint32_t gravity = 0;
    std::uint32_t constraintAdjustment = 0;
    std::int32_t offsetX = 0;
    std::int32_t offsetY = 0;
    bool reactive = false;
    bool hasParentSize = false;
    std::int32_t parentWidth = 0;
    std::int32_t parentHeight = 0;
    std::uint32_t parentConfigure = 0;
};

/// The place that the client asks for, on a screen without edges.
[[nodiscard]] RectI popupPlace(const XdgPositionerHot& positioner) noexcept;

/// The place of a popup in @p area, which is relative to the parent too. Each axis uses the first adjustment that the
/// client allows and that makes the popup fit: flip, then slide, then resize. A slide of a popup that is larger than
/// the area shows its start: the edge at the anchor.
[[nodiscard]] RectI popupPlaceWithin(const XdgPositionerHot& positioner, const RectI& area) noexcept;

} // namespace Phosphor
