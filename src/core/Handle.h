// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>

namespace Phosphor {

/**
 * @brief Strongly typed 64-bit generational handle into a SlotMap.
 *
 * Lower 32 bits store the slot index; upper 32 bits store a non-zero generation
 * counter (starting at 1 so generation 0 is always invalid). Tables refer to
 * other entities solely with handles, never raw pointers.
 */
template<typename Tag>
struct Handle
{
    std::uint64_t raw = 0;

    [[nodiscard]] constexpr bool isValid() const noexcept
    {
        return generation() != 0;
    }

    [[nodiscard]] explicit constexpr operator bool() const noexcept
    {
        return isValid();
    }

    [[nodiscard]] static constexpr Handle pack(std::uint32_t index, std::uint32_t generation) noexcept
    {
        return Handle{(static_cast<std::uint64_t>(generation) << 32) | static_cast<std::uint64_t>(index)};
    }

    [[nodiscard]] constexpr std::uint32_t index() const noexcept
    {
        return static_cast<std::uint32_t>(raw & 0xFFFFFFFFu);
    }

    [[nodiscard]] constexpr std::uint32_t generation() const noexcept
    {
        return static_cast<std::uint32_t>(raw >> 32);
    }

    constexpr auto operator<=>(const Handle&) const noexcept = default;
};

struct ClientTag
{
};
struct SurfaceTag
{
};
struct SubsurfaceTag
{
};
struct BufferTag
{
};
struct RegionTag
{
};
struct NodeTag
{
};
struct ViewTag
{
};
struct OutputTag
{
};
struct SeatTag
{
};
struct CommitTag
{
};
struct FrameCallbackTag
{
};
struct XdgSurfaceTag
{
};
struct XdgToplevelTag
{
};
struct XdgPopupTag
{
};
struct XdgPositionerTag
{
};
struct SyncTimelineTag
{
};
struct PresentationFeedbackTag
{
};
struct WorkspaceTag
{
};
struct LayerSurfaceTag
{
};
struct SessionLockSurfaceTag
{
};
struct TabGroupTag
{
};
struct GhostTag
{
};

using ClientId = Handle<ClientTag>;
using SurfaceId = Handle<SurfaceTag>;
using SubsurfaceId = Handle<SubsurfaceTag>;
using BufferId = Handle<BufferTag>;
using RegionId = Handle<RegionTag>;
using NodeId = Handle<NodeTag>;
using ViewId = Handle<ViewTag>;
using OutputId = Handle<OutputTag>;
using SeatId = Handle<SeatTag>;
using CommitId = Handle<CommitTag>;
using FrameCallbackId = Handle<FrameCallbackTag>;
using XdgSurfaceId = Handle<XdgSurfaceTag>;
using XdgToplevelId = Handle<XdgToplevelTag>;
using XdgPopupId = Handle<XdgPopupTag>;
using XdgPositionerId = Handle<XdgPositionerTag>;
using SyncTimelineId = Handle<SyncTimelineTag>;
using PresentationFeedbackId = Handle<PresentationFeedbackTag>;
using WorkspaceId = Handle<WorkspaceTag>;
using LayerSurfaceId = Handle<LayerSurfaceTag>;
using SessionLockSurfaceId = Handle<SessionLockSurfaceTag>;
using TabGroupId = Handle<TabGroupTag>;
using GhostId = Handle<GhostTag>;

} // namespace Phosphor

template<typename Tag>
struct std::hash<Phosphor::Handle<Tag>>
{
    [[nodiscard]] std::size_t operator()(Phosphor::Handle<Tag> h) const noexcept
    {
        return std::hash<std::uint64_t>{}(h.raw);
    }
};
