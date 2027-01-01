// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/DamageRing.h>
#include <core/Effects.h>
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
    /// Where the entry can draw on this output, in global logical coordinates, with the animations applied.
    RectI shownRect;
};

/// True when the client says with its opaque region that no pixel of the surface is translucent. The alpha of the
/// buffer has no meaning then, also while an effect blends the surface.
[[nodiscard]] bool opaqueRegionCoversSurface(const Compositor& compositor, SurfaceId surface) noexcept;

/// True when most of the window has no translucent pixel. Its subsurfaces count too. Its shadow, its round corners and
/// its decorations can be translucent.
[[nodiscard]] bool isWindowSolid(const Compositor& compositor, ViewId view) noexcept;

/// Which places of the windows computeOutputVisibility() uses.
enum class VisibilityBasis : std::uint8_t {
    Shown, ///< Where the window is shown now
    Settled, ///< Where the window is after its geometry morph. The outputs of a surface do not follow the morph.
};

/// Where the parts of one view are shown now: a geometry morph moves and stretches them, and then the 2D and the 3D
/// transform apply around the center of the shown frame.
struct ViewPlacement
{
    ViewId view;
    const LayoutCrossfadeState* morph = nullptr;
    MorphMap morphMap;
    const Transform2DState* transform2D = nullptr; ///< Null at identity
    const Transform3DState* transform3D = nullptr; ///< Null at identity
    RectI pivot; ///< The shown frame
    std::uint64_t leftOutputs = 0; ///< See LayoutCrossfadeState::leftOutputs. Without the output of the view.
    bool cropsSnapshot = false; ///< The view has a crop, and the snapshot of its morph is only in the shown frame.

    /// The crop of @p entry on the output with the bit index @p outputBit. The window leaves an output whole: the crop
    /// belongs to the new one.
    [[nodiscard]] RectI cropOn(std::uint32_t outputBit, const DrawListEntry& entry) const noexcept;
    /// The part of @p rect that is shown of the snapshot of a cropped view: the part in the shown frame, or nothing.
    /// All of @p rect for another entry. Before the transforms, so a tilted window has the exact edge too.
    [[nodiscard]] RectI snapshotPart(const DrawListEntry& entry, const RectI& rect) const noexcept;
    /// @p rect, a part of @p entry, after the morph and before the transforms.
    [[nodiscard]] RectI morphed(const DrawListEntry& entry, const RectI& rect) const noexcept;
    /// A rect from morphed() after the 2D transform.
    [[nodiscard]] RectI transformed(const RectI& rect) const noexcept;
    /// The bounds of a rect from transformed() after the 3D transform.
    [[nodiscard]] RectI projected(const RectI& rect) const noexcept;
};

[[nodiscard]] ViewPlacement viewPlacement(const Compositor& compositor, ViewId viewId,
                                          VisibilityBasis basis = VisibilityBasis::Shown) noexcept;

/// How the mesh of a wobbling window warps a draw entry. The surfaces of the window and its old picture in a morph are
/// one picture on the mesh. The popups and the decorations are not on it.
struct WindowWarp
{
    const WobblyMesh* mesh = nullptr; ///< Null for an entry that is not on a mesh
    RectI surfaceRect; ///< Where the main surface is without the mesh
    bool isAlsoFlat = false; ///< A shader draws the entry on an output, with or without the mesh.

    /// The bounds of @p rect, a rect without the mesh, on the mesh. A shader can also draw it without the mesh.
    [[nodiscard]] RectI boundsOf(const RectI& rect) const noexcept
    {
        const RectI bounds = mesh->boundsOf(rect, surfaceRect);
        return isAlsoFlat ? bounds.united(rect) : bounds;
    }
};

/// Where the main surface of the view of @p placement is shown without its mesh. The mesh rests there.
[[nodiscard]] RectI mainSurfaceRect(const Compositor& compositor, const ViewPlacement& placement) noexcept;

/// The warp of @p entry on the output with @p outputBit. @p placement is the placement of its owner.
[[nodiscard]] WindowWarp windowWarp(const Compositor& compositor, const ViewPlacement& placement,
                                    const DrawListEntry& entry, std::uint32_t outputBit) noexcept;

/// The bounds of the whole wobbling window of @p mesh on the mesh, and without it if a shader draws the window.
[[nodiscard]] RectI warpedWindowBounds(const Compositor& compositor, const WobblyMesh& mesh);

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
                             std::pmr::vector<DrawVisibilityInfo>& outInfo, OutputVisibilityResult& outResult,
                             VisibilityBasis basis = VisibilityBasis::Shown) noexcept;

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
