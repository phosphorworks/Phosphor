// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>
#include <core/RectRegion.h>

#include <cmath>
#include <cstddef>
#include <cstdint>

namespace Phosphor {

/// The sizes of the parts of the overview that only the interface knows. It tells them after its first layout.
struct OverviewMeasures
{
    std::int32_t modesWidth = 257; ///< The control with the placement modes
    std::int32_t actionsWidth = 404; ///< The longest row of actions beside it
    std::int32_t controlsHeight = 30;
    std::int32_t messageHeight = 60; ///< The message of a refused mode, with two lines of text
    std::int32_t nameHeight = 14; ///< The line below the picture of a small card, with its name or its number

    [[nodiscard]] bool operator==(const OverviewMeasures&) const noexcept = default;
};

/// The place of each part of the overview on one output, in global logical coordinates. The selected workspace is
/// large. All workspaces are small cards in a column at its right, or in a row below it on an upright output. No place
/// depends on the workspace or on the window that the user selected.
struct OverviewLayout
{
    bool upright = false; ///< The cards are a row below the large workspace
    RectI area; ///< The part of the screen that the windows use
    RectI chips; ///< The line of the chips, or empty
    RectI large; ///< The card of the selected workspace
    RectI picture; ///< The work area of the output inside `large`
    RectI slot; ///< The place below `large`, also when nothing is there
    RectI stripTrack; ///< The bar of a strip that is wider than the output
    RectI column; ///< The part of the screen that shows the small cards
    RectI card; ///< The size of a small card
    std::int32_t step = 0; ///< From one small card to the next
    std::int32_t length = 0; ///< Of all small cards
    RectI columnTrack; ///< The bar of the column, or empty when all cards fit
    RectI controls; ///< The modes and the actions
    /// The message of a refused mode is beside `controls`, and not above it. Its place is free also without a message.
    bool messageBeside = false;

    /// The length of the column that the screen shows.
    [[nodiscard]] std::int32_t view() const noexcept
    {
        return upright ? column.width : column.height;
    }
    /// How far the column can scroll.
    [[nodiscard]] std::int32_t maxOffset() const noexcept
    {
        return length > view() ? length - view() : 0;
    }
    /// The small card at @p index when the column has the scroll position @p offset.
    [[nodiscard]] RectI cardRect(std::size_t index, std::int32_t offset) const noexcept;
    /// The scroll position nearest to @p offset that shows the card at @p index and a part of the next ones.
    [[nodiscard]] std::int32_t offsetFor(std::size_t index, std::int32_t offset) const noexcept;
};

/// The row of cards below the large workspace, one for each window in no zone. It shows only whole cards. When they do
/// not all fit, the row has an arrow at each side.
struct OverviewCardRow
{
    RectI view; ///< The part of the screen that shows the cards, or empty
    std::int32_t width = 0; ///< Of a card
    std::int32_t step = 0; ///< From one card to the next
    std::int32_t length = 0; ///< Of all cards
    RectI before; ///< The arrows, or empty when all cards fit
    RectI after;

    [[nodiscard]] std::int32_t maxOffset() const noexcept
    {
        return length > view.width ? length - view.width : 0;
    }
    /// The card at @p index when the row has the scroll position @p offset.
    [[nodiscard]] RectI cardRect(std::size_t index, std::int32_t offset) const noexcept;
    /// The scroll position nearest to @p offset that shows the whole card at @p index.
    [[nodiscard]] std::int32_t offsetFor(std::size_t index, std::int32_t offset) const noexcept;
    /// The scroll position that shows the next cards in the direction @p by, which is -1 or 1.
    [[nodiscard]] std::int32_t pageFrom(std::int32_t offset, int by) const noexcept;
};

/// The row of @p cards cards in the place @p slot.
[[nodiscard]] OverviewCardRow computeOverviewCardRow(const RectI& slot, std::size_t cards) noexcept;

/// The width of the message of a refused mode.
inline constexpr std::int32_t kOverviewMessageWidth = 320;
/// The space from the edge of the large card to its picture, and from the edge of a small card.
inline constexpr std::int32_t kOverviewLargePadding = 8;
inline constexpr std::int32_t kOverviewCardPadding = 6;
/// The space above the name of a small card.
inline constexpr std::int32_t kOverviewNameGap = 4;
/// The title of a window in the large workspace, and the row of its tabs below it.
inline constexpr std::int32_t kOverviewTitleHeight = 36;
inline constexpr std::int32_t kOverviewTabsHeight = 26;

/// The pixel of @p value in the picture of the large workspace, which starts at @p start and has @p scale pixels for
/// each logical pixel. The compositor and the interface both use it, so that their parts meet at the same pixel.
[[nodiscard]] inline std::int32_t overviewPixel(std::int64_t value, std::int32_t start, double scale) noexcept
{
    return static_cast<std::int32_t>(std::lround(static_cast<double>(value - start) * scale));
}
[[nodiscard]] inline RectI overviewPixels(const RectI& rect, const RectI& screen, double scale) noexcept
{
    return RectI::fromEdges(overviewPixel(rect.x, screen.x, scale), overviewPixel(rect.y, screen.y, scale),
                            overviewPixel(rect.right64(), screen.x, scale),
                            overviewPixel(rect.bottom64(), screen.y, scale));
}

/// The layout of the overview for @p workspaces workspaces on an output that has the work area @p work. @p chipsHeight
/// is the height of the chips at the top, or 0.
[[nodiscard]] OverviewLayout computeOverviewLayout(const RectI& output, const RectI& work, std::size_t workspaces,
                                                   std::int32_t chipsHeight,
                                                   const OverviewMeasures& measures = {}) noexcept;

} // namespace Phosphor
