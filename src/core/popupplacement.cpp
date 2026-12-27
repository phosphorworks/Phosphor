// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/PopupPlacement.h>

#include "xdg-shell-server-protocol.h"

#include <algorithm>
#include <utility>

namespace Phosphor {

namespace {

/// One axis of a positioner. A direction is -1 for left or top, 1 for right or bottom, and 0 for the center.
struct Axis
{
    std::int64_t anchorStart = 0;
    std::int64_t anchorSize = 0;
    std::int64_t offset = 0;
    std::int64_t size = 0;
    int anchor = 0;
    int gravity = 0;
};

struct Span
{
    std::int64_t start = 0;
    std::int64_t size = 0;

    [[nodiscard]] std::int64_t end() const noexcept
    {
        return start + size;
    }
    [[nodiscard]] bool isIn(const Span& area) const noexcept
    {
        return start >= area.start && end() <= area.end();
    }
};

struct Direction
{
    int x = 0;
    int y = 0;
};

[[nodiscard]] Direction directionOfAnchor(std::uint32_t anchor) noexcept
{
    switch (anchor) {
    case XDG_POSITIONER_ANCHOR_TOP:
        return {0, -1};
    case XDG_POSITIONER_ANCHOR_BOTTOM:
        return {0, 1};
    case XDG_POSITIONER_ANCHOR_LEFT:
        return {-1, 0};
    case XDG_POSITIONER_ANCHOR_RIGHT:
        return {1, 0};
    case XDG_POSITIONER_ANCHOR_TOP_LEFT:
        return {-1, -1};
    case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT:
        return {-1, 1};
    case XDG_POSITIONER_ANCHOR_TOP_RIGHT:
        return {1, -1};
    case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT:
        return {1, 1};
    default:
        return {};
    }
}

[[nodiscard]] Direction directionOfGravity(std::uint32_t gravity) noexcept
{
    // The two enums of the protocol have the same values.
    static_assert(static_cast<int>(XDG_POSITIONER_GRAVITY_TOP) == static_cast<int>(XDG_POSITIONER_ANCHOR_TOP)
                  && static_cast<int>(XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT)
                      == static_cast<int>(XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT));
    return directionOfAnchor(gravity);
}

[[nodiscard]] Span placeOnAxis(const Axis& axis) noexcept
{
    std::int64_t start = axis.anchorStart + axis.offset;
    if (axis.anchor >= 0) {
        start += axis.anchor > 0 ? axis.anchorSize : axis.anchorSize / 2;
    }
    if (axis.gravity <= 0) {
        start -= axis.gravity < 0 ? axis.size : axis.size / 2;
    }
    return {start, axis.size};
}

struct Adjustments
{
    bool flip = false;
    bool slide = false;
    bool resize = false;
};

[[nodiscard]] Span placeOnAxisWithin(const Axis& axis, const Span& area, const Adjustments& allowed) noexcept
{
    Span place = placeOnAxis(axis);
    if (place.isIn(area)) {
        return place;
    }
    if (allowed.flip) {
        Axis flipped = axis;
        flipped.anchor = -axis.anchor;
        flipped.gravity = -axis.gravity;
        if (const Span other = placeOnAxis(flipped); other.isIn(area)) {
            return other;
        }
    }
    if (allowed.slide) {
        const std::int64_t last = area.end() - place.size;
        const bool fits = last >= area.start;
        place.start = fits ? std::clamp(place.start, area.start, last) : axis.gravity < 0 ? last : area.start;
    }
    if (allowed.resize) {
        const std::int64_t start = std::max(place.start, area.start);
        const std::int64_t end = std::min(place.end(), area.end());
        if (end > start) {
            place = {start, end - start};
        }
    }
    return place;
}

[[nodiscard]] std::pair<Axis, Axis> axesOf(const XdgPositionerHot& positioner) noexcept
{
    const Direction anchor = directionOfAnchor(positioner.anchor);
    const Direction gravity = directionOfGravity(positioner.gravity);
    return {Axis{.anchorStart = positioner.anchorRect.x,
                 .anchorSize = positioner.anchorRect.width,
                 .offset = positioner.offsetX,
                 .size = positioner.width,
                 .anchor = anchor.x,
                 .gravity = gravity.x},
            Axis{.anchorStart = positioner.anchorRect.y,
                 .anchorSize = positioner.anchorRect.height,
                 .offset = positioner.offsetY,
                 .size = positioner.height,
                 .anchor = anchor.y,
                 .gravity = gravity.y}};
}

[[nodiscard]] RectI rectOf(const Span& x, const Span& y) noexcept
{
    return RectI{RectI::clampInt32(x.start), RectI::clampInt32(y.start), RectI::clampInt32(x.size),
                 RectI::clampInt32(y.size)};
}

} // namespace

RectI popupPlace(const XdgPositionerHot& positioner) noexcept
{
    const auto [x, y] = axesOf(positioner);
    return rectOf(placeOnAxis(x), placeOnAxis(y));
}

RectI popupPlaceWithin(const XdgPositionerHot& positioner, const RectI& area) noexcept
{
    const auto [x, y] = axesOf(positioner);
    const auto isAllowed = [&positioner](std::uint32_t adjustment) {
        return (positioner.constraintAdjustment & adjustment) != 0;
    };
    return rectOf(placeOnAxisWithin(x, {area.x, area.width},
                                    {.flip = isAllowed(XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X),
                                     .slide = isAllowed(XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X),
                                     .resize = isAllowed(XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_X)}),
                  placeOnAxisWithin(y, {area.y, area.height},
                                    {.flip = isAllowed(XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y),
                                     .slide = isAllowed(XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y),
                                     .resize = isAllowed(XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_Y)}));
}

} // namespace Phosphor
