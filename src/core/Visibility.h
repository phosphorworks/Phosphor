// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/DamageRing.h>
#include <core/FrameArena.h>
#include <core/Handle.h>
#include <core/Scene.h>

#include <array>
#include <cstdint>
#include <memory_resource>

namespace Phosphor {

class Compositor;

/// Per-entry visibility and opacity result emitted into FrameArena in the same
/// stacking order (bottom to top) as the input DrawListEntry slice.
struct DrawVisibilityInfo
{
    /// True if at least one pixel of this draw entry is not occluded by higher
    /// opaque nodes on the target output.
    bool visible = false;
    /// True if the node's entire visible region on this output is opaque so the
    /// renderer can disable GPU alpha blending (BLEND_MODE_NONE).
    bool fullyOpaque = false;
    /// Visible (unoccluded) area in logical square pixels on this output.
    std::int64_t visibleArea = 0;
};

/// Result of running visibility, occlusion, and background-clear culling for
/// one output's flattened draw list.
struct OutputVisibilityResult
{
    OutputId output;
    /// Background clear rectangles after subtracting every visible opaque
    /// node's corner-subtracted opaque region from @p outputDamage.
    OutputDamageRing::DamageList clearDamage;
    /// True if any background pixels remain uncovered in @p clearDamage.
    bool needsBackgroundClear = false;
};

/**
 * @brief Subtract the 4 corner bounding squares of @p radii (clockwise:
 *        top-left, top-right, bottom-right, bottom-left) from @p region so
 *        occlusion culling and background clear culling never treat rounded
 *        corners as opaque (workspace#32 section 1 & 3).
 */
void subtractCornerSquares(UnderApproxRectList& region, const RectI& bounds,
                           const std::array<std::uint16_t, 4>& radii) noexcept;

/**
 * @brief Run front-to-back occlusion culling and opaque-region analysis on one
 *        output's draw list (zero heap allocations; writes into @p outInfo and
 *        @p outResult).
 *
 * Also computes background clear culling: subtracts visible opaque regions
 * from @p outputDamage (expanded by 1 logical pixel when fractionalScale is
 * non-integer, then re-intersected with outputDamage).
 */
void computeOutputVisibility(const Compositor& compositor, OutputId outputId,
                             const std::pmr::vector<DrawListEntry>& drawList,
                             const OutputDamageRing::DamageList& outputDamage,
                             std::pmr::vector<DrawVisibilityInfo>& outInfo, OutputVisibilityResult& outResult) noexcept;

/**
 * @brief Update every mapped surface's visible flag, activeOutputsMask, and
 *        primaryOutput across all enabled outputs, applying the >10% visible
 *        overlap rule (workspace#32 section 1 & 2).
 *
 * Sends wl_surface.enter/leave, preferred_buffer_scale, and
 * preferred_buffer_transform when active outputs or primary output change.
 */
void updateGlobalSurfaceVisibility(Compositor& compositor) noexcept;

} // namespace Phosphor
