// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/Compositor.h>
#include <core/Trace.h>
#include <core/Visibility.h>

#include <wayland-server-protocol.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <memory_resource>

namespace Phosphor {

namespace {

[[nodiscard]] bool isShmFormatOpaque(std::uint32_t format) noexcept
{
    return format == WL_SHM_FORMAT_XRGB8888 || format == WL_SHM_FORMAT_XBGR8888 || format == WL_SHM_FORMAT_RGBX8888
        || format == WL_SHM_FORMAT_BGRX8888;
}

/// The geometry of an entry without the clip of its container. A surface has its coordinates from here.
[[nodiscard]] RectI unclippedGeometry(const Compositor& compositor, const DrawListEntry& entry) noexcept
{
    constexpr std::array<float, 4> kWhole{0.0f, 0.0f, 1.0f, 1.0f};
    return entry.srcUv == kWhole ? entry.globalGeometry : compositor.scene().globalGeometry(entry.node);
}

/// Calls @p take with each rectangle where the buffer of a surface entry has no translucent pixel. They can overlap.
template<typename Take>
void forEachOpaqueRect(const Compositor& compositor, const DrawListEntry& entry, Take&& take)
{
    const SurfaceHot* const sh = compositor.surfaces().hot(entry.surface);
    if (!sh || !sh->committed.mapped) {
        return;
    }
    const CommittedSurfaceHot& committed = sh->committed;
    if ((committed.isShm && isShmFormatOpaque(committed.shmFormat))
        || (committed.isDmabuf && isDrmFormatOpaque(committed.drmFormat))
        || (committed.isSinglePixel && committed.singlePixelRgba[3] >= 0.999f)
        || hasNodeFlag(entry.flags, NodeFlags::Opaque)) {
        take(entry.globalGeometry);
        return;
    }
    if (const SurfaceCold* const sc = compositor.surfaces().cold(entry.surface)) {
        const RectI whole = unclippedGeometry(compositor, entry);
        for (const RectI& rect : sc->committedRegions.opaqueRegion.rects()) {
            const RectI part = rect.translated(whole.x, whole.y).intersected(entry.globalGeometry);
            if (!part.isEmpty()) {
                take(part);
            }
        }
    }
}

/// Build the under-approximated opaque region (in global logical coordinates)
/// for one draw entry. Never over-approximates on overflow.
void buildEntryOpaqueRegion(const Compositor& compositor, const DrawListEntry& entry, const RectI& clipBounds,
                            UnderApproxRectList& outOpaque) noexcept
{
    outOpaque.clear();
    if (entry.opacity < 0.999f || entry.globalGeometry.isEmpty()) {
        return;
    }
    if (entry.owner.isValid() && compositor.viewHasNonOpaqueEffect(entry.owner)) {
        return;
    }

    if (entry.kind == NodeKind::Rect) {
        if (entry.shadowSoftness <= 0.0f
            && (hasNodeFlag(entry.flags, NodeFlags::Opaque) || entry.colorRgba[3] >= 0.999f)) {
            outOpaque.add(entry.globalGeometry);
        }
    } else if (entry.kind == NodeKind::Surface && entry.surface.isValid()) {
        forEachOpaqueRect(compositor, entry, [&outOpaque](const RectI& rect) {
            outOpaque.add(rect);
        });
    }

    if (!outOpaque.isEmpty()) {
        if (!entry.cutoutGlobalGeometry.isEmpty()) {
            outOpaque.subtract(entry.cutoutGlobalGeometry);
        }
        RectI cornerBox = entry.globalGeometry;
        cornerBox.y += std::min(entry.cornerReach, 0);
        cornerBox.height += std::abs(entry.cornerReach);
        subtractCornerSquares(outOpaque, cornerBox, entry.cornerRadii);
        // What is behind the window can show through a border that covers its edge.
        if (const RectI inner = compositor.viewRectInsideBorder(entry.view); !inner.isEmpty()) {
            outOpaque.intersectWith(inner);
        }
        outOpaque.intersectWith(clipBounds);
    }
}

[[nodiscard]] bool regionCoversRect(const UnderApproxRectList& region, const RectI& rect) noexcept
{
    if (rect.isEmpty()) {
        return true;
    }
    if (region.isEmpty()) {
        return false;
    }
    // Single-rect fast path covers the common axis-aligned opaque window case.
    if (region.containsRect(rect)) {
        return true;
    }
    const RectI ext = region.extents();
    if (ext.x > rect.x || ext.y > rect.y || ext.right64() < rect.right64() || ext.bottom64() < rect.bottom64()) {
        return false;
    }
    OutputDamageRing::DamageList rem;
    rem.add(rect);
    for (std::size_t i = 0; i < region.size(); ++i) {
        if (!rem.extents().intersects(region[i])) {
            continue;
        }
        rem.subtract(region[i]);
        if (rem.isEmpty()) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool isFractionalScale(double scale) noexcept
{
    return std::abs(scale - std::round(scale)) > 1e-4;
}

} // namespace

bool opaqueRegionCoversSurface(const Compositor& compositor, SurfaceId surface) noexcept
{
    const SurfaceHot* const sh = compositor.surfaces().hot(surface);
    const SurfaceCold* const sc = compositor.surfaces().cold(surface);
    if (!sh || !sc || sc->committedRegions.opaqueRegion.isEmpty()) {
        return false;
    }
    const RectI whole{0, 0, sh->committed.surfaceWidth, sh->committed.surfaceHeight};
    UnderApproxRectList opaque;
    for (const RectI& rect : sc->committedRegions.opaqueRegion.rects()) {
        if (const RectI part = rect.intersected(whole); !part.isEmpty()) {
            opaque.add(part);
        }
    }
    return !whole.isEmpty() && regionCoversRect(opaque, whole);
}

bool isWindowSolid(const Compositor& compositor, ViewId view) noexcept
{
    const ViewHot* const vh = compositor.views().hot(view);
    if (!vh) {
        return false;
    }
    if (vh->shaded) { // Only the title bar shows. The node keeps its flag also while a texture replaces it.
        const NodeHot* const bar = compositor.scene().hot(vh->ssdTitleBarNode);
        return bar && hasNodeFlag(bar->flags, NodeFlags::Opaque);
    }
    std::array<std::byte, 16 * 1024> memory;
    std::pmr::monotonic_buffer_resource resource(memory.data(), memory.size());
    std::pmr::vector<DrawListEntry> entries(&resource);
    compositor.scene().flatten(vh->viewRootNode, RectI{}, entries, RectI{}, FlattenCull::KeepDrawnElsewhere,
                               FlattenRoot::Always);
    const auto main = std::ranges::find(entries, vh->surface, &DrawListEntry::surface);
    if (main == entries.end()) {
        return false;
    }
    // An X11 window has no window geometry. All of its surface is the window.
    const RectI whole = unclippedGeometry(compositor, *main);
    RectI frame = compositor.viewWindowGeometry(view).translated(whole.x, whole.y);
    if (frame.isEmpty()) {
        frame = whole;
    }
    const auto isPart = [](const DrawListEntry& entry) {
        return entry.kind == NodeKind::Surface && !entry.keepsSize;
    };
    // Only the part that shows counts. The client can be late with a smaller size.
    RectI shown;
    for (const DrawListEntry& entry : entries) {
        shown = isPart(entry) ? shown.united(entry.globalGeometry) : shown;
    }
    frame = frame.intersected(shown);
    // A client leaves its round corners and its shadow out of the opaque region.
    UnderApproxRectList solid;
    for (const DrawListEntry& entry : entries) {
        if (isPart(entry) && entry.opacity >= 0.999f) {
            forEachOpaqueRect(compositor, entry, [&](const RectI& rect) {
                if (const RectI part = rect.intersected(frame); !part.isEmpty()) {
                    solid.add(part);
                }
            });
        }
    }
    return 2 * solid.totalArea() > static_cast<std::int64_t>(frame.width) * frame.height;
}

void subtractCornerSquares(UnderApproxRectList& region, const RectI& bounds,
                           const std::array<std::uint16_t, 4>& radii) noexcept
{
    if (region.isEmpty() || bounds.isEmpty()) {
        return;
    }
    const std::int32_t maxR = std::min(bounds.width, bounds.height);
    // Clockwise: 0=top-left, 1=top-right, 2=bottom-right, 3=bottom-left.
    const std::int32_t rTL = std::min<std::int32_t>(radii[0], maxR);
    const std::int32_t rTR = std::min<std::int32_t>(radii[1], maxR);
    const std::int32_t rBR = std::min<std::int32_t>(radii[2], maxR);
    const std::int32_t rBL = std::min<std::int32_t>(radii[3], maxR);

    if (rTL > 0) {
        region.subtract(RectI{bounds.x, bounds.y, rTL, rTL});
    }
    if (rTR > 0) {
        region.subtract(RectI{RectI::clampInt32(bounds.right64() - rTR), bounds.y, rTR, rTR});
    }
    if (rBR > 0) {
        region.subtract(
            RectI{RectI::clampInt32(bounds.right64() - rBR), RectI::clampInt32(bounds.bottom64() - rBR), rBR, rBR});
    }
    if (rBL > 0) {
        region.subtract(RectI{bounds.x, RectI::clampInt32(bounds.bottom64() - rBL), rBL, rBL});
    }
}

RectI ViewPlacement::cropOn(std::uint32_t outputBit, const DrawListEntry& entry) const noexcept
{
    const bool leaves = entry.owner == view && outputBit < 64 && (leftOutputs & (std::uint64_t{1} << outputBit)) != 0;
    return leaves ? RectI{} : entry.crop;
}

RectI ViewPlacement::snapshotPart(const DrawListEntry& entry, const RectI& rect) const noexcept
{
    const bool cut = cropsSnapshot && entry.kind == NodeKind::Snapshot && entry.owner == view;
    return cut ? rect.intersected(pivot) : rect;
}

RectI ViewPlacement::morphed(const DrawListEntry& entry, const RectI& rect) const noexcept
{
    if (!morph || rect.isEmpty()) {
        return rect;
    }
    if (entry.kind == NodeKind::Snapshot) {
        // The node gets its place in a step of the morph. The view can have a new geometry since the last one.
        return morph->interpolatedCanvasRect();
    }
    const bool isContent = entry.surface.isValid();
    if (entry.keepsSize) {
        const auto [dx, dy] = morphMap.movementOf(entry.keepsSizeGeometry, isContent);
        return rect.translated(dx, dy);
    }
    return morphMap.stretched(rect, isContent);
}

RectI ViewPlacement::transformed(const RectI& rect) const noexcept
{
    return transform2D ? transform2D->apply(rect, pivot) : rect;
}

RectI ViewPlacement::projected(const RectI& rect) const noexcept
{
    if (!transform3D) {
        return rect;
    }
    const RectI bounds = transform3D->projectedBounds(pivot, rect);
    return bounds.isEmpty() ? rect : bounds;
}

ViewPlacement viewPlacement(const Compositor& compositor, ViewId viewId, VisibilityBasis basis) noexcept
{
    ViewPlacement placement;
    placement.view = viewId;
    const ViewHot* const vh = viewId.isValid() ? compositor.views().hot(viewId) : nullptr;
    if (!vh || vh->geometry.isEmpty()) {
        return placement;
    }
    placement.pivot = vh->geometry;
    if (const LayoutCrossfadeState* const cf = compositor.activeLayoutCrossfadeForView(viewId);
        cf && basis == VisibilityBasis::Shown) {
        placement.morph = cf;
        placement.leftOutputs = cf->leftOutputs;
        if (const OutputHot* const oh = compositor.outputs().hot(vh->output); oh && oh->bitIndex < 64) {
            placement.leftOutputs &= ~(std::uint64_t{1} << oh->bitIndex);
        }
        placement.morphMap = cf->liveMap(vh->geometry, compositor.committedFrameSize(*vh));
        placement.pivot = placement.morphMap.frameTo;
        placement.cropsSnapshot = vh->croppedLateClient || cf->cropsSnapshot;
    }
    if (const Transform2DState* const tr = compositor.activeTransform2DForView(viewId); tr && tr->movesOrScales()) {
        placement.transform2D = tr;
    }
    if (const Transform3DState* const tr = compositor.activeTransform3DForView(viewId); tr && !tr->isIdentity()) {
        placement.transform3D = tr;
    }
    return placement;
}

RectI mainSurfaceRect(const Compositor& compositor, const ViewPlacement& placement) noexcept
{
    const ViewHot* const vh = placement.view.isValid() ? compositor.views().hot(placement.view) : nullptr;
    const SurfaceHot* const sh = vh && vh->surface.isValid() ? compositor.surfaces().hot(vh->surface) : nullptr;
    if (!sh) {
        return {};
    }
    DrawListEntry main;
    main.surface = vh->surface;
    return placement.transformed(placement.morphed(main, compositor.scene().globalGeometry(sh->contentNode)));
}

/// The warp of @p entry if no shader draws the window.
static WindowWarp meshWarp(const Compositor& compositor, const ViewPlacement& placement,
                           const DrawListEntry& entry) noexcept
{
    const bool isSurface = entry.kind == NodeKind::Surface && entry.surface.isValid() && !entry.keepsSize;
    const bool isOldPicture = entry.kind == NodeKind::Snapshot && placement.morph != nullptr;
    if (entry.ghost.isValid() || !entry.owner.isValid() || placement.view != entry.owner
        || !(isSurface || isOldPicture)) {
        return {};
    }
    const WobblyMesh* const mesh = compositor.activeWobblyForView(entry.owner);
    if (!mesh || mesh->boundingBox().isEmpty()) {
        return {};
    }
    const RectI surfaceRect = mainSurfaceRect(compositor, placement);
    return surfaceRect.isEmpty() ? WindowWarp{} : WindowWarp{.mesh = mesh, .surfaceRect = surfaceRect};
}

WindowWarp windowWarp(const Compositor& compositor, const ViewPlacement& placement, const DrawListEntry& entry,
                      std::uint32_t outputBit) noexcept
{
    WindowWarp warp = meshWarp(compositor, placement, entry);
    if (warp.mesh && warp.mesh->shaderOutputs != 0) {
        const ViewHot* const vh = compositor.views().hot(entry.owner);
        // The bounds are the same on each output, so the plan of an output does not depend on its own report.
        warp.isAlsoFlat = vh && entry.surface == vh->surface;
        if (!warp.isAlsoFlat && warp.mesh->isDrawnByShaderOn(outputBit)) {
            return {};
        }
    }
    return warp;
}

RectI warpedWindowBounds(const Compositor& compositor, const WobblyMesh& mesh)
{
    RectI bounds = mesh.boundingBox();
    const ViewHot* const vh = compositor.views().hot(mesh.view);
    if (!vh) {
        return bounds;
    }
    const ViewPlacement placement = viewPlacement(compositor, mesh.view);
    std::array<std::byte, 16 * 1024> buffer;
    std::pmr::monotonic_buffer_resource resource(buffer.data(), buffer.size());
    std::pmr::vector<DrawListEntry> entries(&resource);
    entries.reserve(16);
    compositor.scene().flatten(vh->viewRootNode, {}, entries, RectI{}, FlattenCull::KeepDrawnElsewhere);
    for (const DrawListEntry& entry : entries) {
        if (const WindowWarp warp = meshWarp(compositor, placement, entry); warp.mesh == &mesh) {
            const RectI flat = placement.transformed(placement.morphed(entry, entry.globalGeometry));
            bounds = bounds.united(warp.boundsOf(flat));
            if (mesh.shaderOutputs != 0) {
                bounds = bounds.united(placement.projected(flat));
            }
        }
    }
    return bounds;
}

void computeOutputVisibility(const Compositor& compositor, OutputId outputId,
                             const std::pmr::vector<DrawListEntry>& drawList,
                             const OutputDamageRing::DamageList& outputDamage,
                             std::pmr::vector<DrawVisibilityInfo>& outInfo, OutputVisibilityResult& outResult,
                             VisibilityBasis basis) noexcept
{
    PHOSPHOR_ZONE_SCOPED_N("Visibility::computeOutputVisibility");
    outInfo.assign(drawList.size(), DrawVisibilityInfo{});
    outResult.output = outputId;
    outResult.clearDamage = outputDamage;
    outResult.needsBackgroundClear = !outResult.clearDamage.isEmpty();

    const OutputHot* const outHot = compositor.outputs().hot(outputId);
    if (!outHot || !outHot->enabled || outHot->logicalGeometry.isEmpty()) {
        return;
    }
    const RectI outputBounds = outHot->logicalGeometry;
    const bool fractional = isFractionalScale(outHot->fractionalScale);

    // Front-to-back walk over stacking order: accumulate under-approximated
    // opaque occluders so overflow drops excess occluders rather than fabricating
    // occlusion across gaps, and subtract visible opaque regions from clearDamage.
    UnderApproxRectList occluded;
    OutputDamageRing::DamageList visibleRegion;
    UnderApproxRectList entryOpaque;
    bool clearOverflowed = false;

    const bool omitPrivate = compositor.isCapturingWithoutPrivateViews();
    ViewPlacement placement; // The entries of a view follow each other.
    for (std::size_t idx = drawList.size(); idx-- > 0;) {
        const DrawListEntry& entry = drawList[idx];
        if (omitPrivate && compositor.isDrawEntryBlockedFromScreencast(entry.view, entry.surface, entry.ghost)) {
            continue;
        }
        RectI entryGeom = entry.globalGeometry;
        const GhostHot* const gh = entry.ghost.isValid() ? compositor.activeGhost(entry.ghost) : nullptr;
        if (entry.ghost.isValid()) {
            if (gh) {
                const RectI gb = gh->transformedBounds();
                if (!gb.isEmpty()) {
                    entryGeom = gb;
                }
            }
        } else if (entry.owner.isValid()) {
            if (placement.view != entry.owner) {
                placement = viewPlacement(compositor, entry.owner, basis);
            }
            entryGeom = placement.transformed(placement.snapshotPart(entry, placement.morphed(entry, entryGeom)));
            // The outputs of a surface do not follow the wobble.
            const WindowWarp warp = basis == VisibilityBasis::Shown
                ? windowWarp(compositor, placement, entry, outHot->bitIndex)
                : WindowWarp{};
            if (warp.mesh && !entryGeom.isEmpty()) {
                entryGeom = warp.boundsOf(entryGeom);
            } else {
                entryGeom = placement.projected(entryGeom);
            }
        }
        const bool packDraws = entry.kind == NodeKind::Surface && entry.view.isValid() && placement.view == entry.view
            && placement.morph && placement.morph->drawnByPack;
        const RectI crop =
            gh && gh->isUncroppedOn(outHot->bitIndex) ? RectI{} : placement.cropOn(outHot->bitIndex, entry);
        const RectI shownIn = crop.isEmpty() ? outputBounds : outputBounds.intersected(crop);
        RectI clippedGeom = entryGeom.intersected(shownIn);
        if (packDraws) {
            // The pack can draw anywhere from the old rect to the new one. Each rect counts alone: their union can
            // reach an output that neither of them reaches.
            clippedGeom = clippedGeom.united(entry.globalGeometry.intersected(shownIn))
                              .united(placement.morph->canvasRectFor(placement.morph->fromRect).intersected(shownIn))
                              .united(placement.morph->canvasRectFor(placement.morph->pathEnd()).intersected(shownIn))
                              .united(compositor.morphTexture(*placement.morph).roundedOut().intersected(shownIn));
        }
        const bool keepZeroOpacityForShader = (entry.kind == NodeKind::Surface && entry.view.isValid()
                                               && (compositor.activeTransform2DForView(entry.view) != nullptr
                                                   || compositor.activeLayoutCrossfadeForView(entry.view) != nullptr));
        if (clippedGeom.isEmpty() || (entry.opacity <= 0.0f && !keepZeroOpacityForShader)) {
            continue;
        }

        // Fast rejection when the occluded bounding box does not overlap or wholly covers clippedGeom.
        if (occluded.containsRect(clippedGeom)) {
            continue;
        }
        visibleRegion.clear();
        visibleRegion.add(clippedGeom);
        if (!occluded.isEmpty() && occluded.extents().intersects(clippedGeom)) {
            for (std::size_t o = 0; o < occluded.size(); ++o) {
                if (!clippedGeom.intersects(occluded[o])) {
                    continue;
                }
                visibleRegion.subtract(occluded[o]);
                if (visibleRegion.isEmpty()) {
                    break;
                }
            }
        }
        if (visibleRegion.isEmpty()) {
            continue;
        }

        DrawVisibilityInfo& info = outInfo[idx];
        info.visible = true;
        info.visibleArea = visibleRegion.totalArea();
        info.shownRect = clippedGeom;

        buildEntryOpaqueRegion(compositor, entry, shownIn, entryOpaque);
        if (!entryOpaque.isEmpty()) {
            bool allOpaque = true;
            for (std::size_t v = 0; v < visibleRegion.size(); ++v) {
                if (!regionCoversRect(entryOpaque, visibleRegion[v])) {
                    allOpaque = false;
                    break;
                }
            }
            info.fullyOpaque = allOpaque;

            for (std::size_t op = 0; op < entryOpaque.size(); ++op) {
                const RectI r = entryOpaque[op];
                occluded.add(r);
                if (!outResult.clearDamage.isEmpty() && !clearOverflowed) {
                    if (fractional) {
                        if (r.width > 2 && r.height > 2) {
                            if (outResult.clearDamage.subtract(RectI{r.x + 1, r.y + 1, r.width - 2, r.height - 2})) {
                                clearOverflowed = true;
                            }
                        }
                    } else if (outResult.clearDamage.subtract(r)) {
                        clearOverflowed = true;
                    }
                }
            }
        }
    }

    if (clearOverflowed) {
        // Never let clearDamage expand outside outputDamage on subtract overflow.
        outResult.clearDamage = outputDamage;
    }
    outResult.clearDamage.intersectWith(outputBounds);
    outResult.needsBackgroundClear = !outResult.clearDamage.isEmpty();
}

void updateGlobalSurfaceVisibility(Compositor& compositor) noexcept
{
    PHOSPHOR_ZONE_SCOPED_N("Visibility::updateGlobalSurfaceVisibility");
    const auto& outputs = compositor.outputs();
    const auto& surfaces = compositor.surfaces();
    if (surfaces.empty()) {
        return;
    }

    // Build compact enabled-output list and O(1) surface-index table inside the temporary
    // scratch arena so steady-state visibility uses zero FrameArena bytes and zero heap allocations.
    struct ActiveOutputEntry
    {
        OutputId id;
        std::uint32_t bitIndex = 0;
        RectI logicalGeometry;
    };

    FrameArena& scratch = compositor.scratchArena();
    {
        auto activeOutputs = scratch.makeVector<ActiveOutputEntry>(outputs.size());
        std::array<OutputId, 64> outputByBit{};
        for (const OutputId oid : outputs.ids()) {
            const OutputHot* const oh = outputs.hot(oid);
            if (!oh || oh->bitIndex >= 64) {
                continue;
            }
            // Always record outputByBit before skipping disabled outputs so
            // disabling an output emits wl_surface.leave to surfaces that left it.
            outputByBit[oh->bitIndex] = oid;
            if (!oh->enabled) {
                continue;
            }
            activeOutputs.push_back(ActiveOutputEntry{oid, oh->bitIndex, oh->logicalGeometry});
        }

        const std::size_t surfaceCount = surfaces.size();
        const std::size_t outputCount = activeOutputs.size();

        std::uint32_t maxSurfaceSlot = 0;
        for (const SurfaceId sid : surfaces.ids()) {
            maxSurfaceSlot = std::max(maxSurfaceSlot, sid.index());
        }

        auto slotToDense = scratch.makeVector<std::int32_t>(static_cast<std::size_t>(maxSurfaceSlot) + 1);
        slotToDense.assign(static_cast<std::size_t>(maxSurfaceSlot) + 1, -1);

        auto surfaceIds = scratch.makeVector<SurfaceId>(surfaceCount);
        for (const SurfaceId sid : surfaces.ids()) {
            const std::int32_t dense = static_cast<std::int32_t>(surfaceIds.size());
            slotToDense[sid.index()] = dense;
            surfaceIds.push_back(sid);
        }

        auto totalVisibleArea = scratch.makeVector<std::int64_t>(surfaceCount);
        totalVisibleArea.assign(surfaceCount, 0);

        auto perOutputArea = scratch.makeVector<std::int64_t>(surfaceCount * std::max<std::size_t>(1, outputCount));
        perOutputArea.assign(surfaceCount * std::max<std::size_t>(1, outputCount), 0);

        auto drawList = scratch.makeVector<DrawListEntry>(compositor.scene().nodeCount());
        auto visInfo = scratch.makeVector<DrawVisibilityInfo>(compositor.scene().nodeCount());

        for (std::size_t outIdx = 0; outIdx < outputCount; ++outIdx) {
            const ActiveOutputEntry& outEntry = activeOutputs[outIdx];
            compositor.scene().flatten(compositor.scene().root(), outEntry.logicalGeometry, drawList);
            OutputDamageRing::DamageList wholeDamage;
            wholeDamage.add(outEntry.logicalGeometry);
            OutputVisibilityResult visRes;
            computeOutputVisibility(compositor, outEntry.id, drawList, wholeDamage, visInfo, visRes,
                                    VisibilityBasis::Settled);

            for (std::size_t i = 0; i < drawList.size(); ++i) {
                if (!visInfo[i].visible || visInfo[i].visibleArea <= 0) {
                    continue;
                }
                const DrawListEntry& e = drawList[i];
                if (e.kind != NodeKind::Surface || !e.surface.isValid() || e.surface.index() > maxSurfaceSlot) {
                    continue;
                }
                const std::int32_t dense = slotToDense[e.surface.index()];
                if (dense < 0 || surfaceIds[static_cast<std::size_t>(dense)] != e.surface) {
                    continue;
                }
                const std::size_t d = static_cast<std::size_t>(dense);
                perOutputArea[d * outputCount + outIdx] += visInfo[i].visibleArea;
                totalVisibleArea[d] += visInfo[i].visibleArea;
            }
        }

        // Apply >10% visible overlap filter and pick primaryOutput (largest overlap).
        for (std::size_t d = 0; d < surfaceCount; ++d) {
            const SurfaceId sid = surfaceIds[d];
            SurfaceHot* const sh = compositor.surfaces().hot(sid);
            const SurfaceCold* const sc = compositor.surfaces().cold(sid);
            if (!sh) {
                continue;
            }

            const std::int64_t totalArea = totalVisibleArea[d];
            const bool isVisible = sh->committed.mapped && totalArea > 0;
            sh->committed.visible = isVisible;

            std::uint64_t newMask = 0;
            OutputId newPrimary;
            std::int64_t bestArea = 0;

            if (isVisible && outputCount > 0) {
                // Ignore outputs with <= 10% of the surface's visible area (workspace#32 sec 1 & 2).
                for (std::size_t outIdx = 0; outIdx < outputCount; ++outIdx) {
                    const std::int64_t area = perOutputArea[d * outputCount + outIdx];
                    if (area <= 0) {
                        continue;
                    }
                    const ActiveOutputEntry& outEntry = activeOutputs[outIdx];
                    if (area * 10 > totalArea) {
                        newMask |= (std::uint64_t{1} << outEntry.bitIndex);
                        if (area > bestArea) {
                            bestArea = area;
                            newPrimary = outEntry.id;
                        }
                    }
                }
                // Fallback: if every output had <= 10%, pick the single largest overlap.
                if (!newPrimary.isValid()) {
                    for (std::size_t outIdx = 0; outIdx < outputCount; ++outIdx) {
                        const std::int64_t area = perOutputArea[d * outputCount + outIdx];
                        if (area > bestArea) {
                            bestArea = area;
                            const ActiveOutputEntry& outEntry = activeOutputs[outIdx];
                            newPrimary = outEntry.id;
                            newMask = (std::uint64_t{1} << outEntry.bitIndex);
                        }
                    }
                }
            }

            const std::uint64_t oldMask = sh->committed.activeOutputsMask;
            const OutputId oldPrimary = sh->committed.primaryOutput;
            sh->committed.primaryOutput = newPrimary;
            sh->committed.activeOutputsMask = newMask;

            if (sc && sc->resource && (newMask != oldMask || newPrimary != oldPrimary)) {
                wl_client* const client = wl_resource_get_client(sc->resource);
                const std::uint64_t entered = newMask & ~oldMask;
                const std::uint64_t left = oldMask & ~newMask;

                for (std::uint32_t bit = 0; bit < 64; ++bit) {
                    const std::uint64_t flag = std::uint64_t{1} << bit;
                    if ((entered & flag) != 0 && outputByBit[bit].isValid()) {
                        for (wl_resource* outRes :
                             compositor.outputManager().outputResourcesForClient(outputByBit[bit], client)) {
                            wl_surface_send_enter(sc->resource, outRes);
                        }
                    }
                    if ((left & flag) != 0 && outputByBit[bit].isValid()) {
                        for (wl_resource* outRes :
                             compositor.outputManager().outputResourcesForClient(outputByBit[bit], client)) {
                            wl_surface_send_leave(sc->resource, outRes);
                        }
                    }
                }

                if (newPrimary.isValid()) {
                    if (const OutputHot* const primHot = outputs.hot(newPrimary)) {
                        const int surfVer = wl_resource_get_version(sc->resource);
                        if (surfVer >= WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION
                            && sh->committed.lastSentPreferredScale != primHot->wlScale) {
                            wl_surface_send_preferred_buffer_scale(sc->resource, primHot->wlScale);
                            sh->committed.lastSentPreferredScale = primHot->wlScale;
                        }
                        const std::int32_t prefTransform =
                            (sh->committed.isDmabuf && compositor.isSurfaceScanoutCandidate(sid))
                            ? primHot->transform
                            : WL_OUTPUT_TRANSFORM_NORMAL;
                        if (surfVer >= WL_SURFACE_PREFERRED_BUFFER_TRANSFORM_SINCE_VERSION
                            && sh->committed.lastSentPreferredTransform != prefTransform) {
                            wl_surface_send_preferred_buffer_transform(sc->resource,
                                                                       static_cast<std::uint32_t>(prefTransform));
                            sh->committed.lastSentPreferredTransform = prefTransform;
                        }
                        compositor.fractionalScale().sendPreferredScale(sid, primHot->fractionalScale);
                    }
                }
            }
        }
    }
    scratch.reset();
}

} // namespace Phosphor
