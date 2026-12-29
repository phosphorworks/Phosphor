// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/OverviewLayout.h>

#include <algorithm>
#include <cmath>

namespace Phosphor {

namespace {

// The measures of the design language.
constexpr std::int32_t kGap = 8;
constexpr std::int32_t kGapLoose = 12;
constexpr std::int32_t kGapSection = 24;
constexpr std::int32_t kPageMargin = 24;
constexpr std::int32_t kWindowCardHeight = 48; // a card of a window in no zone
constexpr std::int32_t kTrackLength = 200;
constexpr std::int32_t kTrackWidth = 4;
constexpr std::int32_t kPeek = 24; // the part of the next card that shows
constexpr std::int32_t kWindowCardWidth = 220; // the most, and a row always has space for three
constexpr std::int32_t kArrow = 28;

std::int32_t round(double value) noexcept
{
    return static_cast<std::int32_t>(std::lround(value));
}

} // namespace

RectI OverviewLayout::cardRect(std::size_t index, std::int32_t offset) const noexcept
{
    const std::int32_t at = static_cast<std::int32_t>(index) * step - offset;
    return RectI{column.x + (upright ? at : 0), column.y + (upright ? 0 : at), card.width, card.height};
}

std::int32_t OverviewLayout::offsetFor(std::size_t index, std::int32_t offset) const noexcept
{
    const std::int32_t start = static_cast<std::int32_t>(index) * step;
    const std::int32_t size = upright ? card.width : card.height;
    const std::int32_t next = std::min(std::max(offset, start + size + kPeek - view()), start - kPeek);
    return std::clamp(next, 0, maxOffset());
}

OverviewLayout computeOverviewLayout(const RectI& output, const RectI& work, std::size_t workspaces,
                                     std::int32_t chipsHeight, const OverviewMeasures& measures) noexcept
{
    OverviewLayout out;
    if (output.isEmpty()) {
        return out;
    }
    const RectI inside = output.intersected(work);
    const RectI area = inside.isEmpty() ? output : inside;
    // A workspace has the shape of the part of the screen that the windows use.
    const double shape = std::max(0.2, static_cast<double>(area.height) / area.width);
    out.upright = shape > 1.0;
    out.area = area;
    const auto heightOf = [shape, &measures](std::int32_t width) {
        return round((width - 2 * kOverviewCardPadding) * shape) + kOverviewNameGap + measures.nameHeight
            + 2 * kOverviewCardPadding;
    };

    const std::int32_t room = std::max<std::int32_t>(1, area.width - 2 * kPageMargin);
    // The work area starts below the panels and the gap after them. A screen with no panel has no gap.
    const std::int32_t start = area.y > output.y ? 0 : kPageMargin;
    if (chipsHeight > 0) {
        out.chips = RectI{area.x, area.y + start, area.width, chipsHeight};
    }
    const std::int32_t top = area.y + start + (chipsHeight > 0 ? chipsHeight + kGapLoose : 0);

    // The message of a refused mode has a place beside the controls when the screen is wide enough, else above them.
    // The place is always free, so a message moves nothing.
    out.messageBeside = (area.width - measures.modesWidth) / 2 - kGapSection - kPageMargin
        >= std::max(measures.actionsWidth, kOverviewMessageWidth);
    const std::int32_t controlsWidth = measures.modesWidth > 0
        ? measures.modesWidth + (measures.actionsWidth > 0 ? kGapSection + measures.actionsWidth : 0)
        : 0;
    const std::int32_t controlsHeight = measures.modesWidth > 0 ? measures.controlsHeight : 0;
    out.controls =
        RectI{area.x + (out.messageBeside ? (area.width - measures.modesWidth) / 2 : (area.width - controlsWidth) / 2),
              area.bottom() - kPageMargin - controlsHeight, controlsWidth, controlsHeight};
    const std::int32_t bottom = measures.modesWidth > 0
        ? (out.messageBeside ? out.controls.y + (controlsHeight - measures.messageHeight) / 2
                             : out.controls.y - kGapLoose - measures.messageHeight)
            - kGapLoose
        : area.bottom() - kPageMargin;

    constexpr std::int32_t slot = kGap + kWindowCardHeight;
    constexpr std::int32_t padding = 2 * kOverviewLargePadding;
    const std::int32_t rowCard = std::clamp((room + kGap) / 4 - kGap, 96, 140);
    const std::int32_t across = out.upright ? room : room - 132 - kGapLoose;
    const std::int32_t down = bottom - top - slot - (out.upright ? heightOf(rowCard) + 2 * kGapLoose : 0);
    const auto wide = static_cast<std::int32_t>(std::floor((down - padding) / shape)) + padding;
    const std::int32_t largeWidth = std::min(room, std::max(200, std::min(across, wide)));
    const std::int32_t largeHeight = std::max(1, round((largeWidth - padding) * shape)) + padding;

    // Four cards fit. A card has the same size for each number of workspaces, so a workspace that comes or goes does
    // not change the others.
    const std::int32_t beside = std::min(240, room - largeWidth - kGapLoose);
    const std::int32_t each = (largeHeight + slot + kGap) / 4 - kGap;
    const auto fitting = static_cast<std::int32_t>(std::floor((each - heightOf(2 * kOverviewCardPadding)) / shape))
        + 2 * kOverviewCardPadding;
    const std::int32_t cardWidth =
        std::max(2 * kOverviewCardPadding + 1, out.upright ? rowCard : std::min(beside, std::max(132, fitting)));
    out.card = RectI{0, 0, cardWidth, heightOf(cardWidth)};
    out.step = (out.upright ? out.card.width : out.card.height) + kGap;
    out.length = std::max(0, static_cast<std::int32_t>(std::min<std::size_t>(workspaces, 1024)) * out.step - kGap);

    const std::int32_t whole = largeHeight + slot + (out.upright ? out.card.height + 2 * kGapLoose : 0);
    out.large = RectI{area.x + (area.width - largeWidth - (out.upright ? 0 : beside + kGapLoose)) / 2,
                      top + std::max(0, (bottom - top - whole) / 2), largeWidth, largeHeight};
    out.picture = RectI{out.large.x + kOverviewLargePadding, out.large.y + kOverviewLargePadding, largeWidth - padding,
                        largeHeight - padding};
    const std::int32_t largeEnd = out.large.bottom();
    out.slot = RectI{out.large.x, largeEnd + kGap, largeWidth, kWindowCardHeight};
    out.stripTrack =
        RectI{out.large.x + (largeWidth - kTrackLength) / 2, largeEnd + kGapLoose, kTrackLength, kTrackWidth};

    if (out.upright) {
        const std::int32_t width = std::min(out.length, room);
        out.column = RectI{area.x + (area.width - width) / 2, largeEnd + slot + kGapLoose, width, out.card.height};
        if (out.maxOffset() > 0) {
            out.columnTrack =
                RectI{area.x + (area.width - kTrackLength) / 2, out.column.bottom() + kGap, kTrackLength, kTrackWidth};
        }
    } else {
        out.column =
            RectI{out.large.right() + kGapLoose, out.large.y, out.card.width, std::min(out.length, largeHeight + slot)};
        if (out.maxOffset() > 0) {
            const std::int32_t length = std::min(kTrackLength, out.column.height);
            out.columnTrack =
                RectI{out.column.right() + kGap, out.column.y + (out.column.height - length) / 2, kTrackWidth, length};
        }
    }
    return out;
}

RectI OverviewCardRow::cardRect(std::size_t index, std::int32_t offset) const noexcept
{
    return RectI{view.x + static_cast<std::int32_t>(index) * step - offset, view.y, width, view.height};
}

std::int32_t OverviewCardRow::offsetFor(std::size_t index, std::int32_t offset) const noexcept
{
    const std::int32_t start = static_cast<std::int32_t>(index) * step;
    return std::clamp(std::min(std::max(offset, start + width - view.width), start), 0, maxOffset());
}

std::int32_t OverviewCardRow::pageFrom(std::int32_t offset, int by) const noexcept
{
    if (step <= 0) {
        return 0;
    }
    const std::int32_t shown = (view.width + kGap) / step;
    // From the first whole card. A touchpad can stop the row in the middle of one.
    const std::int32_t first = by < 0 ? (offset + step - 1) / step - shown : offset / step + shown;
    return std::clamp(first * step, 0, maxOffset());
}

OverviewCardRow computeOverviewCardRow(const RectI& slot, std::size_t cards) noexcept
{
    OverviewCardRow out;
    if (slot.isEmpty() || cards == 0) {
        return out;
    }
    const auto count = static_cast<std::int32_t>(std::min<std::size_t>(cards, 1024));
    const auto widthIn = [](std::int32_t room) {
        return std::clamp((room - 2 * kGap) / 3, 1, kWindowCardWidth);
    };
    const bool overflows = count * (widthIn(slot.width) + kGap) - kGap > slot.width;
    const std::int32_t room = slot.width - (overflows ? 2 * (kArrow + kGap) : 0);
    out.width = widthIn(room);
    out.step = out.width + kGap;
    out.length = count * out.step - kGap;
    const std::int32_t shown = std::min(count, std::max(1, (room + kGap) / out.step));
    const std::int32_t width = shown * out.step - kGap;
    out.view = RectI{slot.x + (slot.width - width) / 2, slot.y, width, slot.height};
    if (overflows) {
        const std::int32_t y = slot.y + (slot.height - kArrow) / 2;
        out.before = RectI{out.view.x - kGap - kArrow, y, kArrow, kArrow};
        out.after = RectI{out.view.right() + kGap, y, kArrow, kArrow};
    }
    return out;
}

} // namespace Phosphor
