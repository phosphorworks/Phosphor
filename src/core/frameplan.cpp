// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/Compositor.h>
#include <core/DecorationStyle.h>
#include <core/FramePlan.h>
#include <core/Trace.h>
#include <core/Visibility.h>

#include <wayland-server-protocol.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>

namespace Phosphor {

namespace {

/// Whether @p entry blurs the scene below it, not the cached static backdrop.
[[nodiscard]] bool isLiveBlur(const DrawListEntry& entry) noexcept
{
    return entry.kind == NodeKind::Blur && entry.blur.isActive() && entry.opacity > 0.0f
        && !entry.blur.optimizedStaticBackdrop;
}

[[nodiscard]] QuadFormatFlags formatFlagsForShm(std::uint32_t format) noexcept
{
    // ARGB8888 and XRGB8888 upload into QRhiTexture::BGRA8 (hardware swizzled).
    switch (format) {
    case WL_SHM_FORMAT_XRGB8888:
    case WL_SHM_FORMAT_XBGR8888:
        return QuadFormatFlags::IgnoreAlpha;
    case WL_SHM_FORMAT_ARGB8888:
    case WL_SHM_FORMAT_ABGR8888:
    default:
        return QuadFormatFlags::None;
    }
}

[[nodiscard]] QuadFormatFlags formatFlagsForDmabuf(std::uint32_t drmFormat, std::uint32_t dmabufFlags) noexcept
{
    QuadFormatFlags flags = QuadFormatFlags::None;
    // ARGB8888/XRGB8888 import natively as VK_FORMAT_B8G8R8A8_UNORM (hardware swizzled);
    // ARGB2101010/XRGB2101010 import as A2B10G10R10 and swap R/B in the shader (workspace#32).
    if (drmFormat == DRM_FORMAT_ARGB2101010 || drmFormat == DRM_FORMAT_XRGB2101010) {
        flags = flags | QuadFormatFlags::SwizzleRB;
    }
    if (isDrmFormatOpaque(drmFormat)) {
        flags = flags | QuadFormatFlags::IgnoreAlpha;
    }
    if ((dmabufFlags & kDmabufFlagYInvert) != 0) {
        flags = flags | QuadFormatFlags::YInvert;
    }
    return flags;
}

[[nodiscard]] bool isFractionalScale(double scale) noexcept
{
    return std::abs(scale - std::round(scale)) > 1e-4;
}

[[nodiscard]] bool isPureBlackColor(const std::array<float, 4>& rgba) noexcept
{
    return rgba[0] <= 1e-4f && rgba[1] <= 1e-4f && rgba[2] <= 1e-4f && rgba[3] >= 0.999f;
}

[[nodiscard]] bool isZeroCorners(const std::array<std::uint16_t, 4>& radii) noexcept
{
    return radii[0] == 0 && radii[1] == 0 && radii[2] == 0 && radii[3] == 0;
}

[[nodiscard]] bool isPureBlackOpaqueBackgroundEntry(const Compositor& compositor, const DrawListEntry& e,
                                                    const DrawVisibilityInfo& vis) noexcept
{
    if (!vis.fullyOpaque || e.opacity < 0.999f || !isZeroCorners(e.cornerRadii) || !e.cutoutGlobalGeometry.isEmpty()
        || e.shadowSoftness > 0.0f) {
        return false;
    }
    if (e.kind == NodeKind::Rect) {
        return isPureBlackColor(e.colorRgba);
    }
    if (e.kind == NodeKind::Surface && e.surface.isValid()) {
        const SurfaceHot* const sh = compositor.surfaces().hot(e.surface);
        return sh && sh->committed.mapped && sh->committed.isSinglePixel
            && isPureBlackColor(sh->committed.singlePixelRgba);
    }
    return false;
}

[[nodiscard]] bool edgesAlignToIntegerPixels(const RectI& logicalRect, const RectI& outputBounds, double scale) noexcept
{
    if (!isFractionalScale(scale)) {
        return true;
    }
    const auto isInt = [](double v) noexcept {
        return std::abs(v - std::round(v)) <= 1e-4;
    };
    const double x0 = static_cast<double>(logicalRect.x - outputBounds.x) * scale;
    const double y0 = static_cast<double>(logicalRect.y - outputBounds.y) * scale;
    const double x1 = static_cast<double>(logicalRect.right64() - outputBounds.x) * scale;
    const double y1 = static_cast<double>(logicalRect.bottom64() - outputBounds.y) * scale;
    return isInt(x0) && isInt(y0) && isInt(x1) && isInt(y1);
}

[[nodiscard]] RectI transformLogicalPixelsToPhysical(const RectI& r, std::int32_t logicalPixelW,
                                                     std::int32_t logicalPixelH, std::int32_t transform) noexcept
{
    if (r.isEmpty() || logicalPixelW <= 0 || logicalPixelH <= 0) {
        return {};
    }
    const std::int64_t x0 = r.x;
    const std::int64_t y0 = r.y;
    const std::int64_t x1 = r.right64();
    const std::int64_t y1 = r.bottom64();
    switch (transform) {
    case WL_OUTPUT_TRANSFORM_90:
        return RectI::fromEdges(y0, logicalPixelW - x1, y1, logicalPixelW - x0);
    case WL_OUTPUT_TRANSFORM_180:
        return RectI::fromEdges(logicalPixelW - x1, logicalPixelH - y1, logicalPixelW - x0, logicalPixelH - y0);
    case WL_OUTPUT_TRANSFORM_270:
        return RectI::fromEdges(logicalPixelH - y1, x0, logicalPixelH - y0, x1);
    case WL_OUTPUT_TRANSFORM_FLIPPED:
        return RectI::fromEdges(logicalPixelW - x1, y0, logicalPixelW - x0, y1);
    case WL_OUTPUT_TRANSFORM_FLIPPED_90:
        return RectI::fromEdges(y0, x0, y1, x1);
    case WL_OUTPUT_TRANSFORM_FLIPPED_180:
        return RectI::fromEdges(x0, logicalPixelH - y1, x1, logicalPixelH - y0);
    case WL_OUTPUT_TRANSFORM_FLIPPED_270:
        return RectI::fromEdges(logicalPixelH - y1, logicalPixelW - x1, logicalPixelH - y0, logicalPixelW - x0);
    case WL_OUTPUT_TRANSFORM_NORMAL:
    default:
        return r;
    }
}

} // namespace

WobblyMeshPixels WobblyMeshPixels::partOf(const RectI& rect) const noexcept
{
    const RectI& whole = surfaceRect;
    if (whole.isEmpty() || rect == whole) {
        return *this;
    }
    const auto u = [&](std::int64_t x) {
        return static_cast<float>(static_cast<double>(x - whole.x) / whole.width);
    };
    const auto v = [&](std::int64_t y) {
        return static_cast<float>(static_cast<double>(y - whole.y) / whole.height);
    };
    WobblyMeshPixels part = *this;
    part.surfaceRect = rect;
    cutBicubic(part.posX, u(rect.x), v(rect.y), u(rect.right64()), v(rect.bottom64()));
    cutBicubic(part.posY, u(rect.x), v(rect.y), u(rect.right64()), v(rect.bottom64()));
    return part;
}

RectI WobblyMeshPixels::bounds() const noexcept
{
    const auto [left, right] = std::ranges::minmax(posX);
    const auto [top, bottom] = std::ranges::minmax(posY);
    return RectI::fromEdges(static_cast<std::int64_t>(std::floor(left)), static_cast<std::int64_t>(std::floor(top)),
                            static_cast<std::int64_t>(std::ceil(right)), static_cast<std::int64_t>(std::ceil(bottom)));
}

DirectScanoutPlan queryDirectScanout(const Compositor& compositor, OutputId outputId,
                                     const std::pmr::vector<DrawListEntry>& drawList,
                                     const std::pmr::vector<DrawVisibilityInfo>& visInfo, bool cursorOnOutput,
                                     bool gammaLutActive, DebugRenderMode debugMode,
                                     const std::array<float, 4>& backgroundColor) noexcept
{
    PHOSPHOR_ZONE_SCOPED_N("FramePlan::queryDirectScanout");
    DirectScanoutPlan plan;
    const OutputHot* const oh = compositor.outputs().hot(outputId);
    if (!oh || !oh->enabled || !oh->powerOn || oh->pixelWidth <= 0 || oh->pixelHeight <= 0) {
        return plan;
    }
    const bool allowDirectScanout =
        oh->directScanoutOverride.value_or(compositor.renderCompatibilityConfig().directScanout);
    if (cursorOnOutput || gammaLutActive || !allowDirectScanout || compositor.isWorkspaceStreamActiveForOutput(outputId)
        || compositor.isDesktopPeekActive() || compositor.activeStripScrollForOutput(outputId) != nullptr
        || compositor.hasActivePointerTrail(outputId) || compositor.hasVisiblePortalMirrorOnOutput(outputId)
        || compositor.hasAccessibilityPostPass() || hasDebugMode(debugMode, DebugRenderMode::DamageHighlight)
        || hasDebugMode(debugMode, DebugRenderMode::HighlightTransparent)) {
        return plan;
    }
    if (drawList.size() != visInfo.size() || drawList.empty()) {
        return plan;
    }

    const RectI outputBounds = oh->logicalGeometry;
    const bool allowBlackElision = !isFractionalScale(oh->fractionalScale);

    // Find the single non-black visible candidate surface, eliding pure-black
    // opaque rects and black opaque single-pixel surfaces strictly below it.
    std::size_t candidateIdx = drawList.size();
    bool sawCandidate = false;
    bool elidedAnyBlack = false;
    UnderApproxRectList blackCoveredLogical;

    for (std::size_t i = 0; i < drawList.size(); ++i) {
        if (!visInfo[i].visible) {
            continue;
        }
        const DrawListEntry& e = drawList[i];
        if (!sawCandidate && e.crop.isEmpty() && isPureBlackOpaqueBackgroundEntry(compositor, e, visInfo[i])) {
            if (!allowBlackElision && !edgesAlignToIntegerPixels(e.globalGeometry, outputBounds, oh->fractionalScale)) {
                return plan;
            }
            const RectI clipped = e.globalGeometry.intersected(outputBounds);
            if (!clipped.isEmpty()) {
                blackCoveredLogical.add(clipped);
            }
            elidedAnyBlack = true;
            continue;
        }
        if (sawCandidate) {
            // Any second visible entry (including anything above the candidate) makes scanout ineligible.
            return plan;
        }
        candidateIdx = i;
        sawCandidate = true;
    }

    if (!sawCandidate || candidateIdx >= drawList.size()) {
        return plan;
    }

    const DrawListEntry& cand = drawList[candidateIdx];
    // A tab indicator needs a composited frame, unless the candidate and the black rects above the indicator hide it.
    if (std::ranges::any_of(compositor.tabIndicatorPlaces(*oh, drawList), [&](const TabIndicatorPlace& place) {
            if (place.index > candidateIdx) {
                return true;
            }
            OutputDamageRing::DamageList shown;
            shown.add(place.bar.intersected(outputBounds));
            shown.subtract(cand.globalGeometry);
            for (std::size_t i = place.index; i < candidateIdx; ++i) {
                if (visInfo[i].visible) {
                    shown.subtract(drawList[i].globalGeometry);
                }
            }
            return !shown.isEmpty();
        })) {
        return plan;
    }
    const DrawVisibilityInfo& candVis = visInfo[candidateIdx];
    // A plane shows its whole buffer.
    if (cand.kind != NodeKind::Surface || !cand.surface.isValid() || !candVis.fullyOpaque || cand.opacity < 0.999f
        || !cand.crop.isEmpty() || !isZeroCorners(cand.cornerRadii)
        || (cand.owner.isValid() && compositor.viewHasNonOpaqueEffect(cand.owner))) {
        return plan;
    }

    const SurfaceHot* const sh = compositor.surfaces().hot(cand.surface);
    if (!sh || !sh->committed.mapped || sh->committed.isSinglePixel || !sh->committed.buffer.isValid()
        || sh->committed.bufferWidth <= 0 || sh->committed.bufferHeight <= 0) {
        return plan;
    }
    if (sh->committed.isDmabuf && (sh->committed.dmabufFlags & kDmabufFlagYInvert) != 0) {
        return plan;
    }

    // Colorimetry mismatch guard (workspace#32 section 2): never scan out a surface whose
    // color image description disagrees with the output's active transfer or primaries.
    const ColorImageDescription surfColor = sh->committed.hasColorDescription
        ? sh->committed.colorDescription
        : makeDefaultSdrImageDescription(oh->sdrBrightnessNits, 1);
    if (!surfColor.matchesForDirectScanout(oh->colorDescription)) {
        return plan;
    }

    // Fractional-scale edge expansion prevents exact letterboxed scanout when
    // the candidate surface edges do not land on integer framebuffer pixels.
    if (elidedAnyBlack && !edgesAlignToIntegerPixels(cand.globalGeometry, outputBounds, oh->fractionalScale)) {
        return plan;
    }

    const double sx = static_cast<double>(cand.globalGeometry.x - outputBounds.x) * oh->fractionalScale;
    const double sy = static_cast<double>(cand.globalGeometry.y - outputBounds.y) * oh->fractionalScale;
    const double ex = static_cast<double>(cand.globalGeometry.right64() - outputBounds.x) * oh->fractionalScale;
    const double ey = static_cast<double>(cand.globalGeometry.bottom64() - outputBounds.y) * oh->fractionalScale;
    const RectI dstLogicalPx =
        RectI::fromEdges(static_cast<std::int64_t>(std::lround(sx)), static_cast<std::int64_t>(std::lround(sy)),
                         static_cast<std::int64_t>(std::lround(ex)), static_cast<std::int64_t>(std::lround(ey)));
    const bool swappedAxes =
        (oh->transform == WL_OUTPUT_TRANSFORM_90 || oh->transform == WL_OUTPUT_TRANSFORM_270
         || oh->transform == WL_OUTPUT_TRANSFORM_FLIPPED_90 || oh->transform == WL_OUTPUT_TRANSFORM_FLIPPED_270);
    const std::int32_t logicalPixelW = swappedAxes ? oh->pixelHeight : oh->pixelWidth;
    const std::int32_t logicalPixelH = swappedAxes ? oh->pixelWidth : oh->pixelHeight;
    if (dstLogicalPx.isEmpty() || dstLogicalPx.x < 0 || dstLogicalPx.y < 0 || dstLogicalPx.right64() > logicalPixelW
        || dstLogicalPx.bottom64() > logicalPixelH) {
        return plan;
    }
    const RectI dstPx = transformLogicalPixelsToPhysical(dstLogicalPx, logicalPixelW, logicalPixelH, oh->transform);
    if (dstPx.isEmpty() || dstPx.x < 0 || dstPx.y < 0 || dstPx.right64() > oh->pixelWidth
        || dstPx.bottom64() > oh->pixelHeight) {
        return plan;
    }

    const bool coversFullOutput =
        (dstPx.x == 0 && dstPx.y == 0 && dstPx.width == oh->pixelWidth && dstPx.height == oh->pixelHeight);
    if (!coversFullOutput) {
        // Letterboxed/centered scanout is valid only when every uncovered pixel on the
        // output is pure black (covered by elided black opaque entries or black clear color).
        if (!isPureBlackColor(backgroundColor)) {
            OutputDamageRing::DamageList uncovered;
            uncovered.add(outputBounds);
            uncovered.subtract(cand.globalGeometry.intersected(outputBounds));
            for (std::size_t b = 0; b < blackCoveredLogical.size() && !uncovered.isEmpty(); ++b) {
                uncovered.subtract(blackCoveredLogical[b]);
            }
            if (!uncovered.isEmpty()) {
                return plan;
            }
        }
    }

    // Compute source crop in buffer pixels (supporting wp_viewport source rects and scene clip UVs).
    const bool hasSubUv = (cand.srcUv != std::array<float, 4>{0.0f, 0.0f, 1.0f, 1.0f});
    if ((sh->committed.hasViewportSource || hasSubUv) && sh->committed.bufferTransform != WL_OUTPUT_TRANSFORM_NORMAL) {
        // Non-normal rotated buffer with viewport or scene crop falls back to composition.
        return plan;
    }
    double srcX = 0.0;
    double srcY = 0.0;
    double srcW = static_cast<double>(sh->committed.bufferWidth);
    double srcH = static_cast<double>(sh->committed.bufferHeight);
    if (sh->committed.hasViewportSource) {
        const double bScale = static_cast<double>(std::max<std::int32_t>(1, sh->committed.bufferScale));
        srcX = sh->committed.viewportSrcX * bScale;
        srcY = sh->committed.viewportSrcY * bScale;
        srcW = sh->committed.viewportSrcW * bScale;
        srcH = sh->committed.viewportSrcH * bScale;
    }
    if (hasSubUv) {
        const double baseX = srcX;
        const double baseY = srcY;
        const double baseW = srcW;
        const double baseH = srcH;
        srcX = baseX + static_cast<double>(cand.srcUv[0]) * baseW;
        srcY = baseY + static_cast<double>(cand.srcUv[1]) * baseH;
        srcW = static_cast<double>(cand.srcUv[2] - cand.srcUv[0]) * baseW;
        srcH = static_cast<double>(cand.srcUv[3] - cand.srcUv[1]) * baseH;
    }

    if (srcW <= 0.0 || srcH <= 0.0 || srcX < 0.0 || srcY < 0.0
        || srcX + srcW > static_cast<double>(sh->committed.bufferWidth) + 1e-3
        || srcY + srcH > static_cast<double>(sh->committed.bufferHeight) + 1e-3) {
        return plan;
    }
    srcW = std::min(srcW, static_cast<double>(sh->committed.bufferWidth) - srcX);
    srcH = std::min(srcH, static_cast<double>(sh->committed.bufferHeight) - srcY);

    plan.status = DirectScanoutStatus::Candidate;
    plan.surface = cand.surface;
    plan.buffer = sh->committed.buffer;
    plan.bufferTransform = sh->committed.bufferTransform;
    plan.drmFormat = sh->committed.drmFormat;
    if (const BufferHot* const bh = compositor.buffers().hot(sh->committed.buffer)) {
        plan.dmabufModifier = bh->dmabufModifier;
    }
    plan.yuvCoefficients = sh->committed.colorRepresentation.hasExplicitCoefficients
        ? sh->committed.colorRepresentation.coefficients
        : (isDrmFormatYuv(sh->committed.drmFormat) ? YuvCoefficients::Bt709 : YuvCoefficients::Identity);
    plan.colorRange = sh->committed.colorRepresentation.hasExplicitCoefficients
        ? sh->committed.colorRepresentation.range
        : (isDrmFormatYuv(sh->committed.drmFormat) ? ColorRange::Limited : ColorRange::Full);
    plan.dstPixels = dstPx;
    plan.srcX = srcX;
    plan.srcY = srcY;
    plan.srcW = srcW;
    plan.srcH = srcH;
    plan.isDmabuf = sh->committed.isDmabuf;
    plan.transformMatchesOutput = (sh->committed.bufferTransform == oh->transform);
    plan.elidedBlackBackground = elidedAnyBlack;
    return plan;
}

OverlayPlanePlan queryOverlayPlane(const Compositor& compositor, OutputId outputId,
                                   const std::pmr::vector<DrawListEntry>& drawList,
                                   const std::pmr::vector<DrawVisibilityInfo>& visInfo, bool cursorOnOutput,
                                   bool gammaLutActive, DebugRenderMode debugMode) noexcept
{
    OverlayPlanePlan plan;
    const OutputHot* const oh = compositor.outputs().hot(outputId);
    if (!oh || !oh->enabled || !oh->powerOn || oh->pixelWidth <= 0 || oh->pixelHeight <= 0) {
        return plan;
    }
    if (!compositor.backend() || !compositor.backend()->supportsOverlayPlanes(outputId)) {
        return plan;
    }
    if (cursorOnOutput || gammaLutActive || compositor.isWorkspaceStreamActiveForOutput(outputId)
        || compositor.hasActivePointerTrail(outputId) || compositor.hasVisiblePortalMirrorOnOutput(outputId)
        || compositor.hasAccessibilityPostPass() || hasDebugMode(debugMode, DebugRenderMode::DamageHighlight)
        || hasDebugMode(debugMode, DebugRenderMode::HighlightTransparent)) {
        return plan;
    }
    if (drawList.size() != visInfo.size() || drawList.empty()) {
        return plan;
    }

    const RectI outputBounds = oh->logicalGeometry;
    const bool swappedAxes =
        (oh->transform == WL_OUTPUT_TRANSFORM_90 || oh->transform == WL_OUTPUT_TRANSFORM_270
         || oh->transform == WL_OUTPUT_TRANSFORM_FLIPPED_90 || oh->transform == WL_OUTPUT_TRANSFORM_FLIPPED_270);
    const std::int32_t logicalPixelW = swappedAxes ? oh->pixelHeight : oh->pixelWidth;
    const std::int32_t logicalPixelH = swappedAxes ? oh->pixelWidth : oh->pixelHeight;

    const auto tabIndicators = compositor.tabIndicatorPlaces(*oh, drawList);

    // Pick the topmost unobstructed opaque dma-buf surface, preferring YUV video planes.
    auto trySelect = [&](bool requireYuv) noexcept -> bool {
        for (std::size_t rev = drawList.size(); rev > 0; --rev) {
            const std::size_t i = rev - 1;
            if (!visInfo[i].visible || !visInfo[i].fullyOpaque) {
                continue;
            }
            const DrawListEntry& e = drawList[i];
            if (e.kind != NodeKind::Surface || !e.surface.isValid() || e.opacity < 0.999f || !e.crop.isEmpty()
                || !isZeroCorners(e.cornerRadii) || (e.owner.isValid() && compositor.viewHasNonOpaqueEffect(e.owner))) {
                continue;
            }
            const SurfaceHot* const sh = compositor.surfaces().hot(e.surface);
            if (!sh || !sh->committed.mapped || sh->committed.isSinglePixel || !sh->committed.isDmabuf
                || !sh->committed.buffer.isValid() || sh->committed.bufferWidth <= 0 || sh->committed.bufferHeight <= 0
                || (sh->committed.dmabufFlags & kDmabufFlagYInvert) != 0
                || sh->committed.bufferTransform != oh->transform) {
                continue;
            }
            const bool isYuv = isDrmFormatYuv(sh->committed.drmFormat);
            if (requireYuv && !isYuv) {
                continue;
            }
            const ColorImageDescription surfColor = sh->committed.hasColorDescription
                ? sh->committed.colorDescription
                : makeDefaultSdrImageDescription(oh->sdrBrightnessNits, 1);
            if (!surfColor.matchesForDirectScanout(oh->colorDescription)) {
                continue;
            }
            // Reject if any visible draw entry above this surface overlaps it.
            bool occludedAbove = std::ranges::any_of(tabIndicators, [&](const TabIndicatorPlace& place) {
                return place.index > i && place.bar.intersects(e.globalGeometry);
            });
            for (std::size_t j = i + 1; j < drawList.size(); ++j) {
                // A live blur reads the pixels around it, and a surface on its own plane is not there.
                const RectI reads = isLiveBlur(drawList[j])
                    ? visInfo[j].shownRect.outset(blurReachLogical(drawList[j].blur, oh->fractionalScale))
                    : visInfo[j].shownRect;
                if (visInfo[j].visible && reads.intersects(e.globalGeometry)) {
                    occludedAbove = true;
                    break;
                }
            }
            if (occludedAbove) {
                continue;
            }
            const double sx = static_cast<double>(e.globalGeometry.x - outputBounds.x) * oh->fractionalScale;
            const double sy = static_cast<double>(e.globalGeometry.y - outputBounds.y) * oh->fractionalScale;
            const double ex = static_cast<double>(e.globalGeometry.right64() - outputBounds.x) * oh->fractionalScale;
            const double ey = static_cast<double>(e.globalGeometry.bottom64() - outputBounds.y) * oh->fractionalScale;
            const RectI dstLogicalPx = RectI::fromEdges(
                static_cast<std::int64_t>(std::lround(sx)), static_cast<std::int64_t>(std::lround(sy)),
                static_cast<std::int64_t>(std::lround(ex)), static_cast<std::int64_t>(std::lround(ey)));
            if (dstLogicalPx.isEmpty() || dstLogicalPx.x < 0 || dstLogicalPx.y < 0
                || dstLogicalPx.right64() > logicalPixelW || dstLogicalPx.bottom64() > logicalPixelH) {
                continue;
            }
            const RectI dstPx =
                transformLogicalPixelsToPhysical(dstLogicalPx, logicalPixelW, logicalPixelH, oh->transform);
            if (dstPx.isEmpty() || dstPx.x < 0 || dstPx.y < 0 || dstPx.right64() > oh->pixelWidth
                || dstPx.bottom64() > oh->pixelHeight) {
                continue;
            }
            const bool hasSubUv = (e.srcUv != std::array<float, 4>{0.0f, 0.0f, 1.0f, 1.0f});
            if ((sh->committed.hasViewportSource || hasSubUv)
                && sh->committed.bufferTransform != WL_OUTPUT_TRANSFORM_NORMAL) {
                continue;
            }
            double srcX = 0.0;
            double srcY = 0.0;
            double srcW = static_cast<double>(sh->committed.bufferWidth);
            double srcH = static_cast<double>(sh->committed.bufferHeight);
            if (sh->committed.hasViewportSource) {
                const double bScale = static_cast<double>(std::max<std::int32_t>(1, sh->committed.bufferScale));
                srcX = sh->committed.viewportSrcX * bScale;
                srcY = sh->committed.viewportSrcY * bScale;
                srcW = sh->committed.viewportSrcW * bScale;
                srcH = sh->committed.viewportSrcH * bScale;
            }
            if (hasSubUv) {
                const double baseX = srcX;
                const double baseY = srcY;
                const double baseW = srcW;
                const double baseH = srcH;
                srcX = baseX + static_cast<double>(e.srcUv[0]) * baseW;
                srcY = baseY + static_cast<double>(e.srcUv[1]) * baseH;
                srcW = static_cast<double>(e.srcUv[2] - e.srcUv[0]) * baseW;
                srcH = static_cast<double>(e.srcUv[3] - e.srcUv[1]) * baseH;
            }
            if (srcW <= 0.0 || srcH <= 0.0 || srcX < 0.0 || srcY < 0.0
                || srcX + srcW > static_cast<double>(sh->committed.bufferWidth) + 1e-3
                || srcY + srcH > static_cast<double>(sh->committed.bufferHeight) + 1e-3) {
                continue;
            }
            srcW = std::min(srcW, static_cast<double>(sh->committed.bufferWidth) - srcX);
            srcH = std::min(srcH, static_cast<double>(sh->committed.bufferHeight) - srcY);

            plan.eligible = true;
            plan.surface = e.surface;
            plan.buffer = sh->committed.buffer;
            plan.bufferTransform = sh->committed.bufferTransform;
            plan.drmFormat = sh->committed.drmFormat;
            if (const BufferHot* const bh = compositor.buffers().hot(sh->committed.buffer)) {
                plan.dmabufModifier = bh->dmabufModifier;
            }
            plan.dstPixels = dstPx;
            plan.srcX = srcX;
            plan.srcY = srcY;
            plan.srcW = srcW;
            plan.srcH = srcH;
            plan.yuvCoefficients = sh->committed.colorRepresentation.hasExplicitCoefficients
                ? sh->committed.colorRepresentation.coefficients
                : (isYuv ? YuvCoefficients::Bt709 : YuvCoefficients::Identity);
            plan.colorRange = sh->committed.colorRepresentation.hasExplicitCoefficients
                ? sh->committed.colorRepresentation.range
                : (isYuv ? ColorRange::Limited : ColorRange::Full);
            return true;
        }
        return false;
    };

    if (!trySelect(/*requireYuv=*/true)) {
        (void)trySelect(/*requireYuv=*/false);
    }
    return plan;
}

RectI logicalToOutputPixels(const RectI& logicalRect, const RectI& outputLogicalBounds, std::int32_t outputPixelW,
                            std::int32_t outputPixelH, double scale, bool expandForFractionalFilter) noexcept
{
    if (logicalRect.isEmpty() || outputPixelW <= 0 || outputPixelH <= 0 || scale <= 0.0) {
        return {};
    }
    const double relX0 = static_cast<double>(logicalRect.x - outputLogicalBounds.x) * scale;
    const double relY0 = static_cast<double>(logicalRect.y - outputLogicalBounds.y) * scale;
    const double relX1 = static_cast<double>(logicalRect.right64() - outputLogicalBounds.x) * scale;
    const double relY1 = static_cast<double>(logicalRect.bottom64() - outputLogicalBounds.y) * scale;

    std::int64_t px0 = static_cast<std::int64_t>(std::floor(relX0));
    std::int64_t py0 = static_cast<std::int64_t>(std::floor(relY0));
    std::int64_t px1 = static_cast<std::int64_t>(std::ceil(relX1));
    std::int64_t py1 = static_cast<std::int64_t>(std::ceil(relY1));

    if (expandForFractionalFilter && isFractionalScale(scale)) {
        px0 -= 1;
        py0 -= 1;
        px1 += 1;
        py1 += 1;
    }

    px0 = std::clamp<std::int64_t>(px0, 0, outputPixelW);
    py0 = std::clamp<std::int64_t>(py0, 0, outputPixelH);
    px1 = std::clamp<std::int64_t>(px1, 0, outputPixelW);
    py1 = std::clamp<std::int64_t>(py1, 0, outputPixelH);

    return RectI::fromEdges(px0, py0, px1, py1);
}

RectI logicalToOutputPixelsUnclamped(const RectI& logical, const RectI& outputLogicalBounds, double scale) noexcept
{
    const double sx = static_cast<double>(logical.x - outputLogicalBounds.x) * scale;
    const double sy = static_cast<double>(logical.y - outputLogicalBounds.y) * scale;
    const double ex = static_cast<double>(logical.right64() - outputLogicalBounds.x) * scale;
    const double ey = static_cast<double>(logical.bottom64() - outputLogicalBounds.y) * scale;
    return RectI::fromEdges(static_cast<std::int64_t>(std::lround(sx)), static_cast<std::int64_t>(std::lround(sy)),
                            static_cast<std::int64_t>(std::lround(ex)), static_cast<std::int64_t>(std::lround(ey)));
}

void collectBlurLogicalRects(const Compositor& compositor, const DrawListEntry& entry, const RectI& clipBounds,
                             BlurRectList& outRects, bool isAtRest) noexcept
{
    outRects.clear();
    const ViewPlacement placement = isAtRest ? ViewPlacement{} : viewPlacement(compositor, entry.owner);
    const auto shown = [&](const RectI& rect) noexcept {
        return placement.transformed(placement.morphed(entry, rect));
    };
    const RectI blurBounds = shown(entry.globalGeometry).intersected(clipBounds);
    if (blurBounds.isEmpty()) {
        return;
    }
    const SurfaceCold* const sc = entry.surface.isValid() ? compositor.surfaces().cold(entry.surface) : nullptr;
    if (!sc || sc->committedRegions.blurRegion.isEmpty()) {
        outRects.add(blurBounds);
        return;
    }
    // The blur region is in surface-local coordinates. A view blur node is in the view root, where the
    // frame (the xdg window geometry) is at the origin, so the surface gives the origin and the clip.
    const SurfaceHot* const sh = compositor.surfaces().hot(entry.surface);
    const RectI surfaceGlobal =
        sh ? compositor.scene().globalGeometry(sh->contentNode) : compositor.scene().globalGeometry(entry.node);
    const std::int64_t originX = surfaceGlobal.x;
    const std::int64_t originY = surfaceGlobal.y;
    // The blur node limits the region too (a crop clips it at the frame).
    const RectI nodeGlobal = compositor.scene().globalGeometry(entry.node);
    const RectI nodeInSurface = RectI::fromEdges(nodeGlobal.x - originX, nodeGlobal.y - originY,
                                                 nodeGlobal.right64() - originX, nodeGlobal.bottom64() - originY);
    const RectI surfaceLocal = RectI{0, 0, surfaceGlobal.width, surfaceGlobal.height}.intersected(nodeInSurface);
    for (const RectI& r : sc->committedRegions.blurRegion.rects()) {
        const RectI localClipped = r.intersected(surfaceLocal);
        if (localClipped.isEmpty()) {
            continue;
        }
        const RectI globalR =
            shown(RectI::fromEdges(static_cast<std::int64_t>(localClipped.x) + originX,
                                   static_cast<std::int64_t>(localClipped.y) + originY,
                                   localClipped.right64() + originX, localClipped.bottom64() + originY))
                .intersected(blurBounds);
        if (!globalR.isEmpty()) {
            outRects.add(globalR);
        }
    }
}

void linkBlurMask(const Compositor& compositor, const DrawListEntry& entry, QuadDrawItem& item) noexcept
{
    const SurfaceHot* const sh = entry.surface.isValid() ? compositor.surfaces().hot(entry.surface) : nullptr;
    if (!sh || !sh->committed.mapped) {
        return;
    }
    item.buffer = sh->committed.buffer;
    item.bufferTransform = sh->committed.bufferTransform;
    if (sh->committed.isSinglePixel) {
        if (sh->committed.singlePixelRgba[3] >= 0.999f) {
            item.formatFlags = QuadFormatFlags::IgnoreAlpha;
        }
    } else if (sh->committed.isShm) {
        item.formatFlags = formatFlagsForShm(sh->committed.shmFormat);
    } else if (sh->committed.isDmabuf) {
        item.formatFlags = formatFlagsForDmabuf(sh->committed.drmFormat, sh->committed.dmabufFlags);
    }
    // Map sub-region blur rect and wp_viewport crop into linked surface UV space
    // so blur_composite.frag samples uMaskTex accurately.
    std::array<float, 4> maskUv = entry.srcUv;
    const RectI surfGlobal = compositor.scene().globalGeometry(sh->contentNode);
    if (!surfGlobal.isEmpty() && surfGlobal != entry.globalGeometry) {
        const float invW = 1.0f / static_cast<float>(surfGlobal.width);
        const float invH = 1.0f / static_cast<float>(surfGlobal.height);
        maskUv = {
            std::clamp(static_cast<float>(entry.globalGeometry.x - surfGlobal.x) * invW, 0.0f, 1.0f),
            std::clamp(static_cast<float>(entry.globalGeometry.y - surfGlobal.y) * invH, 0.0f, 1.0f),
            std::clamp(static_cast<float>(entry.globalGeometry.right64() - surfGlobal.x) * invW, 0.0f, 1.0f),
            std::clamp(static_cast<float>(entry.globalGeometry.bottom64() - surfGlobal.y) * invH, 0.0f, 1.0f),
        };
    }
    if (sh->committed.hasViewportSource && sh->committed.bufferWidth > 0 && sh->committed.bufferHeight > 0) {
        const double scale = static_cast<double>(std::max<std::int32_t>(1, sh->committed.bufferScale));
        double baseW = static_cast<double>(sh->committed.bufferWidth) / scale;
        double baseH = static_cast<double>(sh->committed.bufferHeight) / scale;
        if (sh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_90
            || sh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_270
            || sh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_FLIPPED_90
            || sh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_FLIPPED_270) {
            std::swap(baseW, baseH);
        }
        if (baseW > 0.0 && baseH > 0.0) {
            const float vu0 = static_cast<float>(sh->committed.viewportSrcX / baseW);
            const float vv0 = static_cast<float>(sh->committed.viewportSrcY / baseH);
            const float vu1 = static_cast<float>((sh->committed.viewportSrcX + sh->committed.viewportSrcW) / baseW);
            const float vv1 = static_cast<float>((sh->committed.viewportSrcY + sh->committed.viewportSrcH) / baseH);
            const float vw = vu1 - vu0;
            const float vh = vv1 - vv0;
            maskUv = {
                vu0 + maskUv[0] * vw,
                vv0 + maskUv[1] * vh,
                vu0 + maskUv[2] * vw,
                vv0 + maskUv[3] * vh,
            };
        }
    }
    item.srcUv = maskUv;
}

namespace {

/// A rounded corner is in one part, so a margin has at least the size of its corners.
void keepCornersWhole(StretchMargins& margins, const std::array<std::uint16_t, 4>& cornerRadii) noexcept
{
    const auto fit = [&cornerRadii](std::int32_t& margin, std::size_t a, std::size_t b) noexcept {
        if (margin > 0) {
            margin = std::max<std::int32_t>(margin, std::max(cornerRadii[a], cornerRadii[b]));
        }
    };
    fit(margins.left, 0, 3);
    fit(margins.top, 0, 1);
    fit(margins.right, 1, 2);
    fit(margins.bottom, 2, 3);
}

} // namespace

StretchMargins windowStretchMargins(const Compositor& compositor, ViewId viewId, const ViewHot* vh, NodeId node,
                                    const RectI& geometry, const RectI& window,
                                    const std::array<std::uint16_t, 4>& cornerRadii) noexcept
{
    StretchMargins margins;
    if (vh && node == vh->ssdTitleBarTexNode) {
        std::int32_t titleLeft = 0;
        std::int32_t titleRight = 0;
        (void)computeSsdButtonLayout(geometry.width, geometry.height, compositor.decorationStyle(), titleLeft,
                                     titleRight);
        margins = {titleRight, 0, geometry.width - titleRight, 0};
    } else {
        margins = {RectI::clampInt32(static_cast<std::int64_t>(window.x) - geometry.x),
                   RectI::clampInt32(static_cast<std::int64_t>(window.y) - geometry.y),
                   RectI::clampInt32(geometry.right64() - window.right64()),
                   RectI::clampInt32(geometry.bottom64() - window.bottom64())};
        if (vh && node == vh->ssdFrameTexNode) {
            const WindowBorder border = compositor.decorationStyle().resolvedBorder(
                vh->borderRule, compositor.isViewTiled(viewId), compositor.activeView() == viewId,
                compositor.isViewMaximized(viewId), vh->urgent);
            const std::int32_t reach = std::ranges::max(border.frameRadii);
            margins.left += reach;
            margins.top += reach;
            margins.right += reach;
            margins.bottom += reach;
        }
    }
    keepCornersWhole(margins, cornerRadii);
    return margins;
}

namespace {
/// Larger than each place of a window, and small enough for the coordinates in pixels.
constexpr RectI kEverywhere{-(1 << 28), -(1 << 28), 1 << 29, 1 << 29};
} // namespace

void buildOutputFramePlan(const Compositor& compositor, OutputId outputId,
                          const OutputDamageRing::DamageList& bufferDamageLogical, const SoftwareCursorState& cursor,
                          DebugRenderMode debugMode, const std::array<float, 4>& backgroundColor, FrameArena& arena,
                          OutputFramePlan& outPlan, FrameArena* scratchArena) noexcept
{
    PHOSPHOR_ZONE_SCOPED_N("FramePlan::buildOutputFramePlan");
    FrameArena& tempArena = scratchArena ? *scratchArena : arena;
    outPlan.output = outputId;
    outPlan.draws.clear();
    outPlan.debugOverlays.clear();
    outPlan.renderDamagePx.clear();
    outPlan.fbDamageClipsPx.clear();
    outPlan.blurPaddingPx.clear();
    outPlan.clearDamagePx.clear();
    outPlan.needsBackgroundClear = false;
    outPlan.hasLiveBlur = false;
    outPlan.hasStaticBlur = false;
    outPlan.rebuildStaticBlurCache = false;
    outPlan.maxStaticBlurRadiusPx = 0;
    outPlan.staticBlurCacheRevision = compositor.staticBackdropRevision();
    outPlan.staticBackdropDraws.clear();
    outPlan.wobblyMeshes.clear();
    outPlan.quad3Ds.clear();
    outPlan.blurClipRectsPx.clear();
    outPlan.needsDepthBuffer = false;
    outPlan.directScanoutEligible = false;
    outPlan.directScanout = DirectScanoutPlan{};
    outPlan.overlayPlane = OverlayPlanePlan{};
    outPlan.accessibilityZoom = kMinZoomFactor;
    outPlan.accessibilityCenterX = 0.5f;
    outPlan.accessibilityCenterY = 0.5f;
    outPlan.accessibilityInvertColors = false;
    outPlan.accessibilityGrayscale = false;
    outPlan.backgroundColor = backgroundColor;

    const OutputHot* const oh = compositor.outputs().hot(outputId);
    if (!oh || !oh->enabled || oh->pixelWidth <= 0 || oh->pixelHeight <= 0) {
        return;
    }

    outPlan.pixelWidth = oh->pixelWidth;
    outPlan.pixelHeight = oh->pixelHeight;
    outPlan.scale = oh->fractionalScale;
    outPlan.transform = oh->transform;
    outPlan.hdrEnabled = oh->hdrEnabled;
    outPlan.sdrBrightnessNits = oh->sdrBrightnessNits;
    outPlan.colorDescription = oh->colorDescription;

    // DPMS power off (zwlr_output_power_v1): blank the output to opaque black with no surface draws
    // and without applying accessibility zoom or color inversion.
    if (!oh->powerOn) {
        const RectI fullPx{0, 0, oh->pixelWidth, oh->pixelHeight};
        outPlan.backgroundColor = {0.0f, 0.0f, 0.0f, 1.0f};
        outPlan.renderDamagePx.add(fullPx);
        outPlan.fbDamageClipsPx.add(fullPx);
        outPlan.clearDamagePx.add(fullPx);
        outPlan.needsBackgroundClear = true;
        return;
    }

    const AccessibilityState& a11y = compositor.accessibilityState();
    outPlan.accessibilityZoom = a11y.zoomFactor;
    outPlan.accessibilityCenterX = a11y.centerX;
    outPlan.accessibilityCenterY = a11y.centerY;
    outPlan.accessibilityInvertColors = a11y.invertColors;
    outPlan.accessibilityGrayscale = a11y.grayscale;

    const RectI outputBounds = oh->logicalGeometry;
    const bool forceRerender = hasDebugMode(debugMode, DebugRenderMode::DamageRerender);

    const OutputCold* const oc = compositor.outputs().cold(outputId);
    const bool hwGamma = compositor.backend() && compositor.backend()->supportsHardwareGamma(outputId);
    const bool gammaLutActive =
        !hwGamma && oh->nightLightEnabled && (oh->gammaGeneration != 0 && oc && !oc->gammaRed.empty());

    OutputDamageRing::DamageList logicalDamage;
    if (forceRerender) {
        logicalDamage.add(outputBounds);
    } else {
        logicalDamage = bufferDamageLogical;
        logicalDamage.intersectWith(outputBounds);
    }

    if (logicalDamage.isEmpty()) {
        return;
    }
    if (outPlan.hasAccessibilityPostPass()) {
        logicalDamage.clear();
        logicalDamage.add(outputBounds);
    }

    const std::size_t activeOutputs = std::max<std::size_t>(1, compositor.outputs().size());
    // Each output gets the nodes of every window that morphs or wobbles.
    const std::size_t drawListReserve =
        activeOutputs > 1 && compositor.activeLayoutCrossfades().empty() && !compositor.hasWobblyMeshes()
        ? std::min(compositor.scene().nodeCount(), compositor.scene().nodeCount() / activeOutputs + 128)
        : compositor.scene().nodeCount();
    auto drawList = tempArena.makeVector<DrawListEntry>(drawListReserve);
    const bool isWholeScene = !outPlan.onlyView.isValid();
    compositor.scene().flatten(compositor.scene().root(), isWholeScene ? outputBounds : RectI{}, drawList, RectI{},
                               FlattenCull::KeepDrawnElsewhere);
    std::size_t firstOfOnlyView = 0;
    outPlan.firstDrawOfOnlyView = std::numeric_limits<std::size_t>::max();
    if (!isWholeScene) {
        const auto isOfOnlyView = [&](const DrawListEntry& e) {
            const GhostHot* const ghost = e.ghost.isValid() ? compositor.activeGhost(e.ghost) : nullptr;
            return (ghost ? ghost->sourceView : e.owner) == outPlan.onlyView;
        };
        auto first = std::ranges::find_if(drawList, isOfOnlyView);
        // Only the glass of a floating window shows the windows behind it. A tiled window uses the static backdrop.
        const ViewHot* const view = compositor.views().hot(outPlan.onlyView);
        if (!view || !view->floating) {
            first = drawList.erase(drawList.begin(), first);
        }
        drawList.erase(std::remove_if(first, drawList.end(),
                                      [&](const DrawListEntry& e) {
                                          return !isOfOnlyView(e) || e.keepsSize || e.kind == NodeKind::Blur;
                                      }),
                       drawList.end());
        firstOfOnlyView = static_cast<std::size_t>(first - drawList.begin());
    }

    // Only the final frame has the content of the windows, so the chips blur here and not in an offscreen pass.
    auto tabIndicators = compositor.tabIndicatorPlaces(*oh, drawList);
    if (!isWholeScene) {
        tabIndicators.clear();
    }
    auto chipBlurs = tempArena.makeVector<DrawListEntry>(0);
    std::size_t insertedBlurs = 0;
    for (TabIndicatorPlace& place : tabIndicators) {
        chipBlurs.clear();
        compositor.appendTabChipBlurs(*oh, place.group, chipBlurs);
        place.index += insertedBlurs;
        drawList.insert(drawList.begin() + static_cast<std::ptrdiff_t>(place.index), chipBlurs.begin(),
                        chipBlurs.end());
        place.index += chipBlurs.size();
        insertedBlurs += chipBlurs.size();
    }
    const std::size_t firstAbove = compositor.firstEntryAboveWindows(drawList);

    // Two-step live blur damage expansion (workspace#32 section 7):
    // 1) Expand damage by blur sampling radius and intersect with live blur rects -> fbDamageLogical.
    // 2) Expand what each live blur draws by its sampling radius and subtract fbDamageLogical -> blurPaddingLogical.
    // Static-backdrop blur nodes sample the cached BACKGROUND+BOTTOM buffer and need zero damage expansion.
    const bool fullLogicalDamaged = logicalDamage.coversRect(outputBounds);
    OutputDamageRing::DamageList fbDamageLogical = logicalDamage;
    OutputDamageRing::DamageList blurPaddingLogical;
    BlurRectList blurLogicalRects;
    for (const DrawListEntry& e : drawList) {
        if (e.kind != NodeKind::Blur || !e.blur.isActive() || e.opacity <= 0.0f) {
            continue;
        }
        collectBlurLogicalRects(compositor, e, outputBounds, blurLogicalRects);
        if (blurLogicalRects.isEmpty()) {
            continue;
        }
        if (e.blur.optimizedStaticBackdrop) {
            outPlan.hasStaticBlur = true;
            outPlan.staticBlurCacheRevision = compositor.staticBackdropRevision();
            const auto scaledRadius = static_cast<std::uint16_t>(
                std::clamp<long>(std::lround(static_cast<double>(e.blur.radiusPx) * oh->fractionalScale), 1l, 64l));
            outPlan.maxStaticBlurRadiusPx = std::max(outPlan.maxStaticBlurRadiusPx, scaledRadius);
            continue;
        }
        outPlan.hasLiveBlur = true;
        if (fullLogicalDamaged) {
            continue;
        }
        const std::int32_t padLogical = blurReachLogical(e.blur, oh->fractionalScale);
        // The blurs below this one changed more than the damage, and this blur samples them.
        // The larger rects go in first, so that the ones inside them add no pieces.
        OutputDamageRing::DamageList grown;
        for (std::size_t d = 0; d < fbDamageLogical.size(); ++d) {
            const RectI expanded = fbDamageLogical[d].outset(padLogical);
            for (std::size_t r = 0; r < blurLogicalRects.size(); ++r) {
                grown.add(expanded.intersected(blurLogicalRects[r]));
            }
        }
        grown.unite(fbDamageLogical);
        fbDamageLogical = grown;
    }
    // From the top down, because a blur samples the pixels of the blurs below it, which sample a wider ring themselves.
    if (outPlan.hasLiveBlur && !fullLogicalDamaged) {
        for (auto entry = drawList.crbegin(); entry != drawList.crend(); ++entry) {
            if (!isLiveBlur(*entry)) {
                continue;
            }
            collectBlurLogicalRects(compositor, *entry, outputBounds, blurLogicalRects);
            const std::int32_t reach = blurReachLogical(entry->blur, oh->fractionalScale);
            OutputDamageRing::DamageList drawn = blurPaddingLogical;
            drawn.unite(fbDamageLogical);
            OutputDamageRing::DamageList grown;
            for (std::size_t d = 0; d < drawn.size(); ++d) {
                for (std::size_t r = 0; r < blurLogicalRects.size(); ++r) {
                    grown.add(drawn[d].intersected(blurLogicalRects[r]).outset(reach).intersected(outputBounds));
                }
            }
            grown.unite(blurPaddingLogical);
            blurPaddingLogical = grown;
        }
    }
    // The renderer puts the old pixels back in the padding, so the padding must never touch the damage. A list that has
    // no room for more pieces becomes its bounds, which can touch it. Then the frame repaints the full output.
    bool listsOverflow = false;
    if (!fullLogicalDamaged && !blurPaddingLogical.isEmpty()) {
        for (std::size_t i = 0; i < fbDamageLogical.size(); ++i) {
            listsOverflow = blurPaddingLogical.subtract(fbDamageLogical[i]) || listsOverflow;
        }
        blurPaddingLogical.intersectWith(outputBounds);
    } else {
        blurPaddingLogical.clear();
    }

    // Convert framebuffer clip damage and blur padding to framebuffer pixels.
    const auto toPixels = [&](const OutputDamageRing::DamageList& logical, OutputDamageRing::DamageList& pixels) {
        for (std::size_t i = 0; i < logical.size(); ++i) {
            pixels.add(logicalToOutputPixels(logical[i], outputBounds, oh->pixelWidth, oh->pixelHeight,
                                             oh->fractionalScale, /*expandForFractionalFilter=*/true));
        }
    };
    toPixels(fbDamageLogical, outPlan.fbDamageClipsPx);
    toPixels(blurPaddingLogical, outPlan.blurPaddingPx);
    // Keep blurPaddingPx strictly disjoint from fbDamageClipsPx after fractional-scale 1 px filter expansion.
    if (!outPlan.blurPaddingPx.isEmpty()) {
        for (std::size_t i = 0; i < outPlan.fbDamageClipsPx.size(); ++i) {
            listsOverflow = outPlan.blurPaddingPx.subtract(outPlan.fbDamageClipsPx[i]) || listsOverflow;
        }
    }
    outPlan.renderDamagePx = outPlan.fbDamageClipsPx;
    outPlan.renderDamagePx.unite(outPlan.blurPaddingPx);
    // Bounds in place of the pieces would draw pixels that nothing puts back.
    const bool damageCollapsed =
        !outPlan.blurPaddingPx.isEmpty() && outPlan.fbDamageClipsPx.size() == 1 && fbDamageLogical.size() > 1;
    listsOverflow = listsOverflow || damageCollapsed
        || outPlan.renderDamagePx.totalArea()
            != outPlan.fbDamageClipsPx.totalArea() + outPlan.blurPaddingPx.totalArea();
    if (listsOverflow) {
        fbDamageLogical.clear();
        fbDamageLogical.add(outputBounds);
        blurPaddingLogical.clear();
        outPlan.blurPaddingPx.clear();
        outPlan.fbDamageClipsPx.clear();
        toPixels(fbDamageLogical, outPlan.fbDamageClipsPx);
        outPlan.renderDamagePx = outPlan.fbDamageClipsPx;
    }

    OutputDamageRing::DamageList renderDamageLogical = fbDamageLogical;
    for (std::size_t i = 0; i < blurPaddingLogical.size(); ++i) {
        renderDamageLogical.add(blurPaddingLogical[i]);
    }

    auto visInfo = tempArena.makeVector<DrawVisibilityInfo>(drawList.size());
    OutputVisibilityResult visResult;
    computeOutputVisibility(compositor, outputId, drawList, renderDamageLogical, visInfo, visResult);
    if (!isWholeScene) {
        for (std::size_t i = 0; i < drawList.size(); ++i) {
            const DrawListEntry& e = drawList[i];
            if (i < firstOfOnlyView) {
                outPlan.isPrivateBehindOnlyView = outPlan.isPrivateBehindOnlyView
                    || (visInfo[i].visible && compositor.isDrawEntryBlockedFromScreencast(e.view, e.surface, e.ghost));
                continue;
            }
            outPlan.isOnlyViewShown = outPlan.isOnlyViewShown || visInfo[i].visible;
            visInfo[i].visible = true;
            visInfo[i].fullyOpaque = false;
        }
        outPlan.renderDamagePx.clear();
        outPlan.renderDamagePx.add(kEverywhere);
    }

    for (std::size_t i = 0; i < visResult.clearDamage.size(); ++i) {
        outPlan.clearDamagePx.add(logicalToOutputPixels(visResult.clearDamage[i], outputBounds, oh->pixelWidth,
                                                        oh->pixelHeight, oh->fractionalScale,
                                                        /*expandForFractionalFilter=*/true));
    }
    outPlan.needsBackgroundClear = !outPlan.clearDamagePx.isEmpty();

    const bool highlightTransparent = hasDebugMode(debugMode, DebugRenderMode::HighlightTransparent);
    const bool damageHighlight = hasDebugMode(debugMode, DebugRenderMode::DamageHighlight);

    // Pre-count visible entries intersecting damage (plus any transformed views/ghosts) so outPlan.draws
    // reserves tightly inside FrameArena instead of over-reserving for occluded or undamaged nodes.
    // Pad logical damage extents enough to cover pixel-space rounding and fractional-filter expansion
    // (1 px each side in output pixels, which can exceed 1 logical unit at fractional scales below 1.0).
    const RectI damageExtentsLogical = isWholeScene ? renderDamageLogical.extents() : kEverywhere;
    const std::int64_t logicalPad =
        std::max<std::int64_t>(2, static_cast<std::int64_t>(std::ceil(3.0 / std::max(0.01, oh->fractionalScale))));
    const RectI damageExtentsPadded = damageExtentsLogical.isEmpty()
        ? RectI{}
        : RectI::fromEdges(static_cast<std::int64_t>(damageExtentsLogical.x) - logicalPad,
                           static_cast<std::int64_t>(damageExtentsLogical.y) - logicalPad,
                           damageExtentsLogical.right64() + logicalPad, damageExtentsLogical.bottom64() + logicalPad);
    // A window that moves or stretches now draws its popups and subsurfaces away from their scene geometry. A pack can
    // draw a window itself anywhere.
    ViewId checkedOwner; // The entries of a view follow each other.
    bool ownerMoves = false;
    const auto drawsElsewhere = [&](const DrawListEntry& e) noexcept {
        if (e.ghost.isValid() || e.view.isValid()) {
            return true;
        }
        if (e.owner.isValid() && e.owner != checkedOwner) {
            checkedOwner = e.owner;
            ownerMoves = compositor.activeLayoutCrossfadeForView(e.owner) != nullptr
                || compositor.activeTransform2DForView(e.owner) != nullptr
                || compositor.activeTransform3DForView(e.owner) != nullptr
                || compositor.activeWobblyForView(e.owner) != nullptr;
        }
        return e.owner.isValid() && ownerMoves;
    };
    std::size_t estimatedDraws = 1;
    for (std::size_t i = 0; i < drawList.size(); ++i) {
        if (!visInfo[i].visible) {
            continue;
        }
        const DrawListEntry& e = drawList[i];
        if (drawsElsewhere(e) || e.globalGeometry.intersects(damageExtentsPadded)) {
            // A texture that stretches in a morph takes up to nine draws.
            const bool stretches = e.owner.isValid() && e.kind != NodeKind::Rect && e.kind != NodeKind::Blur
                && compositor.activeLayoutCrossfadeForView(e.owner) != nullptr;
            estimatedDraws += stretches ? 9 : 1;
        }
    }

    std::size_t totalVisibleEntries = 0;
    outPlan.draws.reserve(estimatedDraws);
    auto nextIndicator = tabIndicators.cbegin();
    const auto appendIndicatorsBelow = [&](std::size_t entry) {
        for (; nextIndicator != tabIndicators.cend() && nextIndicator->index == entry; ++nextIndicator) {
            const std::size_t first = outPlan.draws.size();
            compositor.appendTabIndicatorDraws(*oh, oh->fractionalScale, nextIndicator->group, 0, 0, outPlan.draws,
                                               /*blurredBelow=*/true, /*anyWorkspace=*/false);
            const RectI crop = compositor.viewCropOn(compositor.tabGroups().hot(nextIndicator->group)->activeView, *oh);
            for (std::size_t d = first; !crop.isEmpty() && d < outPlan.draws.size(); ++d) {
                outPlan.draws[d].cropPixels = logicalToOutputPixelsUnclamped(crop, outputBounds, oh->fractionalScale);
            }
        }
        if (isWholeScene && entry == firstAbove) {
            compositor.appendTabDropTargetDraw(*oh, 0, 0, outPlan.draws);
        }
    };
    ViewPlacement placement; // The entries of a view follow each other.
    ViewId warpedView; // The view of the last mesh
    std::int32_t warpedMeshIndex = -1;
    std::pair<ViewId, bool> solidity; // isWindowSolid() of the last tilted window
    for (std::size_t i = 0; i < drawList.size(); ++i) {
        appendIndicatorsBelow(i);
        if (i == firstOfOnlyView) {
            outPlan.firstDrawOfOnlyView = outPlan.draws.size();
        }
        if (!visInfo[i].visible) {
            continue;
        }
        ++totalVisibleEntries;
        const DrawListEntry& e = drawList[i];

        // Fast reject untransformed entries strictly outside the padded logical damage extents.
        if (!drawsElsewhere(e) && !e.globalGeometry.intersects(damageExtentsPadded)) {
            continue;
        }

        // Convert destination rect without clamping to output bounds so partially
        // off-screen surfaces map their UVs cleanly and scissor clips them.
        RectI geomLogical = e.globalGeometry;
        RectI cutoutLogical = e.cutoutGlobalGeometry;
        RectI morphedLogical = geomLogical;
        std::array<float, 4> srcUv = e.srcUv;
        const LayoutCrossfadeState* morph = nullptr;
        const Transform2DState* activeTr2d = nullptr;
        const Transform3DState* activeTr3d = nullptr;
        std::optional<ExactRect> picture; // Of a ghost. Its edges can be between two logical coordinates.
        const GhostHot* const ghost = e.ghost.isValid() ? compositor.activeGhost(e.ghost) : nullptr;
        if (e.ghost.isValid()) {
            if (ghost) {
                picture = ghost->transformed(ghost->canvasExact.isEmpty() ? ExactRect::from(geomLogical)
                                                                          : ghost->canvasExact);
                geomLogical = picture->roundedOut();
            }
        } else if (e.owner.isValid()) {
            if (placement.view != e.owner) {
                placement = viewPlacement(compositor, e.owner);
            }
            morph = placement.morph;
            activeTr2d = placement.transform2D;
            activeTr3d = placement.transform3D;
            morphedLogical = placement.morphed(e, geomLogical);
            if (const RectI part = placement.snapshotPart(e, morphedLogical); activeTr3d && part != morphedLogical) {
                // A scissor cannot follow a tilted edge, so the quad itself is only the part.
                if (part.isEmpty()) {
                    continue;
                }
                const auto at = [](std::int64_t v, std::int32_t begin, std::int32_t size, float uv0, float uv1) {
                    return uv0 + (uv1 - uv0) * static_cast<float>(static_cast<double>(v - begin) / size);
                };
                const RectI whole = morphedLogical;
                srcUv = {at(part.x, whole.x, whole.width, e.srcUv[0], e.srcUv[2]),
                         at(part.y, whole.y, whole.height, e.srcUv[1], e.srcUv[3]),
                         at(part.right64(), whole.x, whole.width, e.srcUv[0], e.srcUv[2]),
                         at(part.bottom64(), whole.y, whole.height, e.srcUv[1], e.srcUv[3])};
                morphedLogical = part;
            }
            geomLogical = placement.transformed(morphedLogical);
            cutoutLogical = placement.transformed(placement.morphed(e, cutoutLogical));
        }
        const RectI untransformedLogical = geomLogical;
        if (activeTr3d) {
            geomLogical = placement.projected(geomLogical);
            if (!cutoutLogical.isEmpty()) {
                cutoutLogical = placement.projected(cutoutLogical);
            }
        }
        const WindowWarp warp = windowWarp(compositor, placement, e, oh->bitIndex);
        if (warp.mesh) {
            geomLogical = untransformedLogical;
            activeTr3d = nullptr;
        }

        const auto toOutputPx = [&](const RectI& logicalRect) noexcept -> RectI {
            const double rx0 = static_cast<double>(logicalRect.x - outputBounds.x) * oh->fractionalScale;
            const double ry0 = static_cast<double>(logicalRect.y - outputBounds.y) * oh->fractionalScale;
            const double rx1 = static_cast<double>(logicalRect.right64() - outputBounds.x) * oh->fractionalScale;
            const double ry1 = static_cast<double>(logicalRect.bottom64() - outputBounds.y) * oh->fractionalScale;
            return RectI::fromEdges(
                static_cast<std::int64_t>(std::lround(rx0)), static_cast<std::int64_t>(std::lround(ry0)),
                static_cast<std::int64_t>(std::lround(rx1)), static_cast<std::int64_t>(std::lround(ry1)));
        };
        const auto pictureToOutputPx = [&](const ExactRect& rect) noexcept {
            const double left = (rect.x - outputBounds.x) * oh->fractionalScale;
            const double top = (rect.y - outputBounds.y) * oh->fractionalScale;
            return RectI::fromEdges(std::llround(left), std::llround(top),
                                    std::llround(left + rect.width * oh->fractionalScale),
                                    std::llround(top + rect.height * oh->fractionalScale));
        };
        const RectI dstPx = picture ? pictureToOutputPx(*picture) : toOutputPx(geomLogical);
        const RectI quad3dBasePx = activeTr3d ? toOutputPx(untransformedLogical) : dstPx;
        // Filter against expanded framebuffer-pixel damage so fractional-scale
        // 1px clear expansion never leaves abutting surfaces unredrawn.
        // A pack that draws the morph replaces the draw of the surface, also on an output that the window left.
        const bool packDrawsHere = morph && morph->drawnByPack && e.kind == NodeKind::Surface;
        const RectI shownPx = warp.mesh ? toOutputPx(warp.boundsOf(geomLogical)) : dstPx;
        if (dstPx.isEmpty() || (!packDrawsHere && !outPlan.renderDamagePx.intersects(shownPx))) {
            continue;
        }

        // In a morph, the shadows, the borders, the corners and the title keep their size. Only the content stretches.
        const auto appendTextured = [&](const QuadDrawItem& textured) {
            if (!morph || activeTr3d) {
                outPlan.draws.push_back(textured);
                return;
            }
            StretchMargins margins;
            std::int32_t sourceWidth = e.globalGeometry.width;
            std::int32_t sourceHeight = e.globalGeometry.height;
            const ViewHot* const vh = compositor.views().hot(e.owner);
            if (e.kind == NodeKind::Snapshot) {
                margins = {morph->canvasLeft, morph->canvasTop, morph->canvasRight, morph->canvasBottom};
                sourceWidth = morph->canvasLeft
                    + RectI::clampInt32(std::llround(morph->contentWidth * morph->contentScaleX)) + morph->canvasRight;
                sourceHeight = morph->canvasTop
                    + RectI::clampInt32(std::llround(morph->contentHeight * morph->contentScaleY))
                    + morph->canvasBottom;
                keepCornersWhole(margins, e.cornerRadii);
            } else {
                const MorphMap& map = placement.morphMap;
                margins = windowStretchMargins(compositor, e.view, vh, e.node, e.globalGeometry,
                                               e.surface.isValid() ? map.contentFrom : map.frameFrom, e.cornerRadii);
            }
            appendStretchedDraw(outPlan.draws, textured, morphedLogical, sourceWidth, sourceHeight, margins,
                                [&](const RectI& rect) noexcept {
                                    return toOutputPx(placement.transformed(rect));
                                });
        };

        const auto promoteItemToQuad3D = [&](QuadDrawItem& qItem, bool quadOpaque) noexcept {
            if (!activeTr3d || quad3dBasePx.isEmpty()) {
                return;
            }
            qItem.op = DrawOpKind::Quad3D;
            qItem.dstPixels = quad3dBasePx;
            qItem.opacity *= std::clamp(activeTr3d->opacity, 0.0f, 1.0f);
            qItem.opaque = quadOpaque && qItem.opacity >= 0.999f;
            // An opaque part of a see-through window hides no more than the rest of that window.
            if (e.owner.isValid() && solidity.first != e.owner) {
                solidity = {e.owner, isWindowSolid(compositor, e.owner)};
            }
            qItem.hidesFarther = e.owner.isValid() ? solidity.second : qItem.opaque;
            qItem.quad3DIndex = static_cast<std::int32_t>(outPlan.quad3Ds.size());
            outPlan.quad3Ds.push_back(
                Quad3DData::fromTransform3D(*activeTr3d, placement.pivot, outputBounds, oh->fractionalScale));
            outPlan.needsDepthBuffer = true;
        };

        const auto meshIndex = [&]() -> std::int32_t {
            if (warpedView == e.owner) {
                return warpedMeshIndex;
            }
            const WobblyMesh* const wobblyMesh = warp.mesh;
            WobblyMeshPixels mesh;
            mesh.surfaceRect = toOutputPx(warp.surfaceRect);
            for (std::size_t p = 0; p < WobblyMesh::VertexCount; ++p) {
                mesh.posX[p] =
                    static_cast<float>((static_cast<double>(wobblyMesh->posX[p]) - static_cast<double>(outputBounds.x))
                                       * oh->fractionalScale);
                mesh.posY[p] =
                    static_cast<float>((static_cast<double>(wobblyMesh->posY[p]) - static_cast<double>(outputBounds.y))
                                       * oh->fractionalScale);
            }
            if (placement.cropsSnapshot) {
                mesh.oldPictureCrop = toOutputPx(placement.transformed(placement.pivot));
            }
            warpedView = e.owner;
            warpedMeshIndex = static_cast<std::int32_t>(outPlan.wobblyMeshes.size());
            outPlan.wobblyMeshes.push_back(mesh);
            return warpedMeshIndex;
        };

        QuadDrawItem item;
        item.node = e.node;
        item.surface = e.surface;
        item.dstPixels = dstPx;
        const bool isUncropped =
            (!isWholeScene && i >= firstOfOnlyView) || (ghost && ghost->isUncroppedOn(oh->bitIndex));
        RectI crop = isUncropped ? RectI{} : placement.cropOn(oh->bitIndex, e);
        if (!activeTr3d && !warp.mesh && placement.cropsSnapshot && e.kind == NodeKind::Snapshot
            && e.owner == placement.view) {
            // Without a tilt, a scissor at the shown frame is the exact edge, also for the parts of a stretched draw.
            const RectI frame = placement.transformed(placement.pivot);
            crop = crop.isEmpty() ? frame : crop.intersected(frame);
            if (crop.isEmpty()) {
                continue;
            }
        }
        if (!crop.isEmpty()) {
            item.cropPixels = toOutputPx(crop);
            if (item.cropPixels.isEmpty()) {
                // Less than one pixel is left. An empty crop would show all of the draw.
                continue;
            }
        }
        item.srcUv = srcUv;
        item.opacity = e.opacity;
        item.opaque = visInfo[i].fullyOpaque;
        if (warp.mesh) {
            item.wobblyMeshIndex = meshIndex();
            item.opaque = false;
            item.crossfadeView = e.owner;
            item.crossfadePart = CrossfadePart::New;
        }
        // The decorations and the popups are not in the snapshot, so they do not fade.
        if (morph && (e.kind == NodeKind::Snapshot || (e.kind == NodeKind::Surface && !e.keepsSize))) {
            item.crossfadeView = e.owner;
            item.crossfadePart = e.kind == NodeKind::Snapshot ? CrossfadePart::Old : CrossfadePart::New;
            item.crossfadeProgress = std::clamp(morph->progress, 0.0f, 1.0f);
            if (const ViewHot* const owner = compositor.views().hot(e.owner);
                item.crossfadePart == CrossfadePart::Old && morph->hasOpacity && owner) {
                // A snapshot for a pack has the opacity of the window in it, and the pack is gone.
                item.opacity = std::min(1.0f, item.opacity / std::clamp(owner->opacity, 0.001f, 1.0f));
            }
        }
        item.analyticShadow = compositor.effectsConfig().analyticShadows;
        // The corners shrink with the box in an animation. A corner stays round when the two scales differ.
        const double reachScale = oh->fractionalScale * (activeTr2d ? activeTr2d->curScaleY : 1.0f);
        const double radiusScale =
            oh->fractionalScale * (activeTr2d ? std::min(activeTr2d->curScaleX, activeTr2d->curScaleY) : 1.0f);
        std::array<std::uint16_t, 4> scaledRadii{0, 0, 0, 0};
        for (std::size_t c = 0; c < 4; ++c) {
            scaledRadii[c] = static_cast<std::uint16_t>(
                std::clamp<long>(std::lround(static_cast<double>(e.cornerRadii[c]) * radiusScale), 0, 65535));
        }
        // Keep corner radii in the same unrotated logical-oriented pixel space as dstPixels/cutoutPixels.
        item.cornerRadiiPx = scaledRadii;
        item.cornerReachPx = static_cast<std::int32_t>(std::lround(e.cornerReach * reachScale));

        if (!cutoutLogical.isEmpty()) {
            // Use the exact same unclamped std::lround edge formula as dstPx so partially or wholly
            // off-screen cutouts stay aligned with dstPx under hardware scissor clipping.
            const double csx = static_cast<double>(cutoutLogical.x - outputBounds.x) * oh->fractionalScale;
            const double csy = static_cast<double>(cutoutLogical.y - outputBounds.y) * oh->fractionalScale;
            const double cex = static_cast<double>(cutoutLogical.right64() - outputBounds.x) * oh->fractionalScale;
            const double cey = static_cast<double>(cutoutLogical.bottom64() - outputBounds.y) * oh->fractionalScale;
            const RectI cutoutPx = RectI::fromEdges(
                static_cast<std::int64_t>(std::lround(csx)), static_cast<std::int64_t>(std::lround(csy)),
                static_cast<std::int64_t>(std::lround(cex)), static_cast<std::int64_t>(std::lround(cey)));
            if (!cutoutPx.isEmpty()) {
                item.cutoutPixels = cutoutPx;
                std::array<std::uint16_t, 4> scaledCutRadii{0, 0, 0, 0};
                for (std::size_t c = 0; c < 4; ++c) {
                    scaledCutRadii[c] = static_cast<std::uint16_t>(std::clamp<long>(
                        std::lround(static_cast<double>(e.cutoutCornerRadii[c]) * radiusScale), 0, 65535));
                }
                item.cutoutCornerRadiiPx = scaledCutRadii;
            }
        }
        if (e.shadowSoftness > 0.0f) {
            item.shadowSoftnessPx = static_cast<float>(static_cast<double>(e.shadowSoftness) * oh->fractionalScale);
            item.shadowOffsetPx[0] = static_cast<float>(static_cast<double>(e.shadowOffset[0]) * oh->fractionalScale);
            item.shadowOffsetPx[1] = static_cast<float>(static_cast<double>(e.shadowOffset[1]) * oh->fractionalScale);
            item.opaque = false;
        }

        if (e.kind == NodeKind::Rect) {
            item.op = DrawOpKind::SolidRect;
            item.colorRgba = e.colorRgba;
            if (activeTr3d && e.shadowSoftness <= 0.0f && cutoutLogical.isEmpty()) {
                const bool rectOpaque = hasNodeFlag(e.flags, NodeFlags::Opaque) || item.colorRgba[3] >= 0.999f;
                promoteItemToQuad3D(item, rectOpaque);
            }
            outPlan.draws.push_back(item);
        } else if (e.kind == NodeKind::Blur && e.blur.isActive()) {
            item.op = DrawOpKind::BlurBackdrop;
            item.blur = e.blur;
            // Scale logical blur radius into output framebuffer pixels (clamped to [1, 64]).
            item.blur.radiusPx = static_cast<std::uint16_t>(
                std::clamp<long>(std::lround(static_cast<double>(e.blur.radiusPx) * oh->fractionalScale), 1, 64));
            if (item.blur.optimizedStaticBackdrop) {
                outPlan.maxStaticBlurRadiusPx = std::max(outPlan.maxStaticBlurRadiusPx, item.blur.radiusPx);
            }
            // Preserve each ext_background_effect_v1 blur rectangle as pairwise-disjoint pixel clips.
            // Gaps between disconnected rectangles stay unblurred.
            if (e.surface.isValid()) {
                if (const SurfaceCold* const sc = compositor.surfaces().cold(e.surface);
                    sc && !sc->committedRegions.blurRegion.isEmpty()) {
                    collectBlurLogicalRects(compositor, e, untransformedLogical, blurLogicalRects);
                    BlurRectList clipPxList;
                    for (std::size_t b = 0; b < blurLogicalRects.size(); ++b) {
                        const RectI rPx = toOutputPx(blurLogicalRects[b]).intersected(dstPx);
                        if (!rPx.isEmpty()) {
                            clipPxList.add(rPx);
                        }
                    }
                    bool anyClipDamaged = false;
                    for (std::size_t c = 0; c < clipPxList.size(); ++c) {
                        if (outPlan.renderDamagePx.intersects(clipPxList[c])) {
                            anyClipDamaged = true;
                            break;
                        }
                    }
                    if (!anyClipDamaged) {
                        continue;
                    }
                    item.blurClipRectOffset = static_cast<std::uint32_t>(outPlan.blurClipRectsPx.size());
                    item.blurClipRectCount = static_cast<std::uint32_t>(clipPxList.size());
                    for (std::size_t c = 0; c < clipPxList.size(); ++c) {
                        outPlan.blurClipRectsPx.push_back(clipPxList[c]);
                    }
                }
            }
            linkBlurMask(compositor, e, item);
            item.opaque = false;
            outPlan.draws.push_back(item);
        } else if ((e.kind == NodeKind::Overlay || e.kind == NodeKind::Snapshot) && e.externalTextureId != 0) {
            item.op = DrawOpKind::ExternalTexture;
            item.externalTextureId = e.externalTextureId;
            if (e.kind == NodeKind::Snapshot && e.ghost.isValid()) {
                if (const GhostHot* const gh = compositor.ghosts().hot(e.ghost); gh && !gh->isCompositeTexture) {
                    item.bufferTransform = gh->bufferTransform;
                    item.formatFlags = gh->formatFlags;
                }
            } else if (e.kind == NodeKind::Snapshot && e.view.isValid()) {
                // The texture has the form that the capture gave it, not the form of the buffer of now.
                if (const LayoutCrossfadeState* const cf = compositor.activeLayoutCrossfadeForView(e.view)) {
                    item.bufferTransform = cf->snapshotBufferTransform;
                    item.formatFlags = cf->snapshotFormatFlags;
                }
            }
            item.opaque = false;
            if (activeTr3d) {
                item.colorRgba = {1.0f, 1.0f, 1.0f, 1.0f};
                promoteItemToQuad3D(item, /*quadOpaque=*/false);
            }
            appendTextured(item);
        } else if (e.kind == NodeKind::Surface && e.surface.isValid()) {
            const SurfaceHot* const sh = compositor.surfaces().hot(e.surface);
            if (!sh || !sh->committed.mapped) {
                continue;
            }
            if (sh->committed.isSinglePixel) {
                item.op = DrawOpKind::SolidRect;
                item.colorRgba = sh->committed.singlePixelRgba;
                item.hasColorDescription = sh->committed.hasColorDescription;
                item.colorDescription = sh->committed.colorDescription;
                item.renderIntent = sh->committed.renderIntent;
                item.colorRepresentation = sh->committed.colorRepresentation;
                if (activeTr3d) {
                    promoteItemToQuad3D(item, sh->committed.singlePixelRgba[3] >= 0.999f);
                }
                outPlan.draws.push_back(item);
            } else {
                item.op = DrawOpKind::TexturedSurface;
                item.buffer = sh->committed.buffer;
                item.bufferTransform = sh->committed.bufferTransform;
                if (sh->committed.hasViewportSource && sh->committed.bufferWidth > 0
                    && sh->committed.bufferHeight > 0) {
                    const double scale = static_cast<double>(std::max<std::int32_t>(1, sh->committed.bufferScale));
                    double baseW = static_cast<double>(sh->committed.bufferWidth) / scale;
                    double baseH = static_cast<double>(sh->committed.bufferHeight) / scale;
                    if (sh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_90
                        || sh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_270
                        || sh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_FLIPPED_90
                        || sh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_FLIPPED_270) {
                        std::swap(baseW, baseH);
                    }
                    if (baseW > 0.0 && baseH > 0.0) {
                        const float vu0 = static_cast<float>(sh->committed.viewportSrcX / baseW);
                        const float vv0 = static_cast<float>(sh->committed.viewportSrcY / baseH);
                        const float vu1 =
                            static_cast<float>((sh->committed.viewportSrcX + sh->committed.viewportSrcW) / baseW);
                        const float vv1 =
                            static_cast<float>((sh->committed.viewportSrcY + sh->committed.viewportSrcH) / baseH);
                        const float vw = vu1 - vu0;
                        const float vh = vv1 - vv0;
                        item.srcUv = {
                            vu0 + e.srcUv[0] * vw,
                            vv0 + e.srcUv[1] * vh,
                            vu0 + e.srcUv[2] * vw,
                            vv0 + e.srcUv[3] * vh,
                        };
                    }
                }
                if (sh->committed.isShm) {
                    item.formatFlags = formatFlagsForShm(sh->committed.shmFormat);
                } else if (sh->committed.isDmabuf) {
                    item.formatFlags = formatFlagsForDmabuf(sh->committed.drmFormat, sh->committed.dmabufFlags);
                    item.drmFormat = sh->committed.drmFormat;
                }
                if (opaqueRegionCoversSurface(compositor, e.surface)) {
                    item.formatFlags = item.formatFlags | QuadFormatFlags::IgnoreAlpha;
                }
                item.hasColorDescription = sh->committed.hasColorDescription;
                item.colorDescription = sh->committed.colorDescription;
                item.renderIntent = sh->committed.renderIntent;
                item.colorRepresentation = sh->committed.colorRepresentation;
                if (activeTr3d) {
                    item.colorRgba = {1.0f, 1.0f, 1.0f, 1.0f};
                    const bool surfOpaque = hasNodeFlag(e.flags, NodeFlags::Opaque)
                        || hasQuadFormatFlag(item.formatFlags, QuadFormatFlags::IgnoreAlpha);
                    promoteItemToQuad3D(item, surfOpaque);
                }
                appendTextured(item);
            }
        }

        if (highlightTransparent && !item.opaque) {
            QuadDrawItem tint;
            tint.op = DrawOpKind::SolidRect;
            tint.dstPixels = dstPx;
            tint.colorRgba = {0.35f, 0.0f, 0.35f, 0.35f}; // Premultiplied magenta tint
            tint.opacity = 1.0f;
            tint.opaque = false;
            outPlan.debugOverlays.push_back(tint);
        }
    }

    appendIndicatorsBelow(drawList.size());

    // Decorations or popups can be between the two pictures of a morph in the scene. The snapshot goes on the content.
    for (const LayoutCrossfadeState& cf : compositor.activeLayoutCrossfades()) {
        const auto rangeOf = [&](CrossfadePart part) {
            const auto isPart = [&](const QuadDrawItem& draw) {
                return draw.crossfadePart == part && draw.crossfadeView == cf.view;
            };
            const auto begin = std::ranges::find_if(outPlan.draws, isPart);
            return std::pair{begin, std::find_if_not(begin, outPlan.draws.end(), isPart)};
        };
        const auto [oldBegin, oldEnd] = rangeOf(CrossfadePart::Old);
        const auto [newBegin, newEnd] = rangeOf(CrossfadePart::New);
        if (oldBegin == oldEnd || newBegin == newEnd) {
            continue;
        }
        if (oldBegin < newBegin) {
            std::rotate(oldBegin, oldEnd, newEnd);
        } else {
            std::rotate(newEnd, oldBegin, oldEnd);
        }
    }

    // Zero-copy live PiP corner portals above all layers, below software cursor.
    if (isWholeScene) {
        compositor.appendPortalMirrorDraws(outputId, *oh, outPlan.draws);
    }

    // Software cursor drawn on top of all scene layers when intersecting this output
    // (omitted when the backend is actively displaying the hardware cursor plane).
    bool cursorOnOutput = false;
    const bool hwCursor = !outPlan.isOffscreenCapture && !compositor.isCursorEffectivelySoftwareForced(outputId)
        && compositor.backend() && compositor.backend()->usesHardwareCursor(outputId);
    if (!hwCursor && cursor.visible && cursor.width > 0 && cursor.height > 0) {
        const RectI cursorLogical = compositor.scaledCursorLogicalRect(cursor);
        if (cursorLogical.intersects(outputBounds)) {
            cursorOnOutput = true;
            const double sx = static_cast<double>(cursorLogical.x - outputBounds.x) * oh->fractionalScale;
            const double sy = static_cast<double>(cursorLogical.y - outputBounds.y) * oh->fractionalScale;
            const double ex = static_cast<double>(cursorLogical.right64() - outputBounds.x) * oh->fractionalScale;
            const double ey = static_cast<double>(cursorLogical.bottom64() - outputBounds.y) * oh->fractionalScale;
            const RectI cursorPx = RectI::fromEdges(
                static_cast<std::int64_t>(std::lround(sx)), static_cast<std::int64_t>(std::lround(sy)),
                static_cast<std::int64_t>(std::lround(ex)), static_cast<std::int64_t>(std::lround(ey)));
            if (!cursorPx.isEmpty() && outPlan.renderDamagePx.intersects(cursorPx)) {
                QuadDrawItem cursorItem;
                cursorItem.dstPixels = cursorPx;
                cursorItem.opacity = 1.0f;
                cursorItem.opaque = false;
                cursorItem.isSoftwareCursor = true;
                if (cursor.surface.isValid()) {
                    if (const SurfaceHot* const csh = compositor.surfaces().hot(cursor.surface);
                        csh && csh->committed.mapped) {
                        if (csh->committed.isSinglePixel) {
                            cursorItem.op = DrawOpKind::SolidRect;
                            cursorItem.colorRgba = csh->committed.singlePixelRgba;
                            cursorItem.opacity = csh->committed.alphaMultiplier;
                            cursorItem.hasColorDescription = csh->committed.hasColorDescription;
                            cursorItem.colorDescription = csh->committed.colorDescription;
                            cursorItem.renderIntent = csh->committed.renderIntent;
                            cursorItem.colorRepresentation = csh->committed.colorRepresentation;
                        } else {
                            cursorItem.op = DrawOpKind::TexturedSurface;
                            cursorItem.surface = cursor.surface;
                            cursorItem.buffer = csh->committed.buffer;
                            cursorItem.bufferTransform = csh->committed.bufferTransform;
                            cursorItem.opacity = csh->committed.alphaMultiplier;
                            if (csh->committed.hasViewportSource && csh->committed.bufferWidth > 0
                                && csh->committed.bufferHeight > 0) {
                                const double scale =
                                    static_cast<double>(std::max<std::int32_t>(1, csh->committed.bufferScale));
                                double baseW = static_cast<double>(csh->committed.bufferWidth) / scale;
                                double baseH = static_cast<double>(csh->committed.bufferHeight) / scale;
                                if (csh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_90
                                    || csh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_270
                                    || csh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_FLIPPED_90
                                    || csh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_FLIPPED_270) {
                                    std::swap(baseW, baseH);
                                }
                                if (baseW > 0.0 && baseH > 0.0) {
                                    cursorItem.srcUv = {
                                        static_cast<float>(csh->committed.viewportSrcX / baseW),
                                        static_cast<float>(csh->committed.viewportSrcY / baseH),
                                        static_cast<float>((csh->committed.viewportSrcX + csh->committed.viewportSrcW)
                                                           / baseW),
                                        static_cast<float>((csh->committed.viewportSrcY + csh->committed.viewportSrcH)
                                                           / baseH),
                                    };
                                }
                            }
                            if (csh->committed.isShm) {
                                cursorItem.formatFlags = formatFlagsForShm(csh->committed.shmFormat);
                            } else if (csh->committed.isDmabuf) {
                                cursorItem.formatFlags =
                                    formatFlagsForDmabuf(csh->committed.drmFormat, csh->committed.dmabufFlags);
                                cursorItem.drmFormat = csh->committed.drmFormat;
                            }
                            cursorItem.hasColorDescription = csh->committed.hasColorDescription;
                            cursorItem.colorDescription = csh->committed.colorDescription;
                            cursorItem.renderIntent = csh->committed.renderIntent;
                            cursorItem.colorRepresentation = csh->committed.colorRepresentation;
                        }
                    } else if (cursor.shape != 0) {
                        cursorItem.op = DrawOpKind::CursorSprite;
                        cursorItem.cursorShape = cursor.shape;
                    } else {
                        cursorItem.op = DrawOpKind::SolidRect;
                        cursorItem.colorRgba = cursor.fallbackColor;
                    }
                } else if (cursor.shape != 0) {
                    cursorItem.op = DrawOpKind::CursorSprite;
                    cursorItem.cursorShape = cursor.shape;
                } else {
                    cursorItem.op = DrawOpKind::SolidRect;
                    cursorItem.colorRgba = cursor.fallbackColor;
                }
                outPlan.draws.push_back(cursorItem);
            }
        }
    }

    if (damageHighlight) {
        for (std::size_t i = 0; i < outPlan.renderDamagePx.size(); ++i) {
            QuadDrawItem overlay;
            overlay.op = DrawOpKind::SolidRect;
            overlay.dstPixels = outPlan.renderDamagePx[i];
            overlay.colorRgba = {0.4f, 0.08f, 0.0f, 0.35f}; // Premultiplied amber/red damage highlight
            overlay.opacity = 1.0f;
            overlay.opaque = false;
            outPlan.debugOverlays.push_back(overlay);
        }
    }

    if (!outPlan.needsDepthBuffer) {
        outPlan.directScanout = queryDirectScanout(compositor, outputId, drawList, visInfo, cursorOnOutput,
                                                   gammaLutActive, debugMode, outPlan.backgroundColor);
        outPlan.directScanoutEligible = (outPlan.directScanout.status == DirectScanoutStatus::Candidate)
            && outPlan.directScanout.isDmabuf && outPlan.directScanout.transformMatchesOutput;
        if (!outPlan.directScanoutEligible) {
            outPlan.overlayPlane =
                queryOverlayPlane(compositor, outputId, drawList, visInfo, cursorOnOutput, gammaLutActive, debugMode);
        }
    }
    (void)totalVisibleEntries;
}

bool resolveFramePlanPassOrder(const FramePlan& plan, FrameArena& arena,
                               std::pmr::vector<std::size_t>& outOrder) noexcept
{
    PHOSPHOR_ZONE_SCOPED_N("FramePlan::resolvePassOrder");
    outOrder.clear();
    const std::size_t n = plan.offscreenPasses.size();
    if (n == 0) {
        return true;
    }
    if (n == 1) {
        // Check for a self-dependency on the single pass.
        const OffscreenPassPlan& only = plan.offscreenPasses[0];
        if (only.targetId != 0) {
            const std::size_t depCount =
                std::min<std::size_t>(only.dependsOnCount, OffscreenPassPlan::kMaxExplicitDependencies);
            for (std::size_t d = 0; d < depCount; ++d) {
                if (only.dependsOnTargets[d] == only.targetId) {
                    return false;
                }
            }
            for (const QuadDrawItem& item : only.draws) {
                if ((item.op == DrawOpKind::OffscreenTexture || item.op == DrawOpKind::Quad3D)
                    && item.offscreenTargetId == only.targetId) {
                    return false;
                }
            }
            for (const CustomShaderDrawData& cs : only.customShaderDraws) {
                if (cs.sourceOffscreenTargetId == only.targetId || cs.backdropOffscreenTargetId == only.targetId) {
                    return false;
                }
                for (const std::uint32_t ut : cs.userTextureOffscreenTargets) {
                    if (ut == only.targetId) {
                        return false;
                    }
                }
            }
        }
        outOrder.push_back(0);
        return true;
    }

    // Reject duplicate non-zero producer target IDs before building edges.
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint32_t tid = plan.offscreenPasses[i].targetId;
        if (tid == 0) {
            continue;
        }
        for (std::size_t j = i + 1; j < n; ++j) {
            if (plan.offscreenPasses[j].targetId == tid) {
                return false;
            }
        }
    }

    std::pmr::vector<std::size_t> inDegree(n, 0, arena.resource());
    std::pmr::vector<std::uint8_t> emitted(n, 0, arena.resource());
    struct PassEdge
    {
        std::size_t producer = 0;
        std::size_t consumer = 0;
    };
    std::pmr::vector<PassEdge> edges(arena.resource());
    edges.reserve(n * 2);

    const auto findProducer = [&](std::uint32_t targetId) noexcept -> std::size_t {
        if (targetId == 0) {
            return n;
        }
        for (std::size_t i = 0; i < n; ++i) {
            if (plan.offscreenPasses[i].targetId == targetId) {
                return i;
            }
        }
        return n;
    };

    const auto addDepEdge = [&](std::size_t consumerIdx, std::uint32_t targetId) noexcept -> bool {
        const std::size_t prodIdx = findProducer(targetId);
        if (prodIdx >= n) {
            return true; // External / unknown target ID is not an internal graph dependency.
        }
        if (prodIdx == consumerIdx) {
            return false; // Self-cycle.
        }
        for (const PassEdge& e : edges) {
            if (e.producer == prodIdx && e.consumer == consumerIdx) {
                return true;
            }
        }
        edges.push_back(PassEdge{prodIdx, consumerIdx});
        ++inDegree[consumerIdx];
        return true;
    };

    for (std::size_t i = 0; i < n; ++i) {
        const OffscreenPassPlan& pass = plan.offscreenPasses[i];
        const std::size_t depCount =
            std::min<std::size_t>(pass.dependsOnCount, OffscreenPassPlan::kMaxExplicitDependencies);
        for (std::size_t d = 0; d < depCount; ++d) {
            if (!addDepEdge(i, pass.dependsOnTargets[d])) {
                return false;
            }
        }
        for (const QuadDrawItem& item : pass.draws) {
            if ((item.op == DrawOpKind::OffscreenTexture || item.op == DrawOpKind::Quad3D)
                && item.offscreenTargetId != 0) {
                if (!addDepEdge(i, item.offscreenTargetId)) {
                    return false;
                }
            }
        }
        for (const CustomShaderDrawData& cs : pass.customShaderDraws) {
            if (cs.sourceOffscreenTargetId != 0 && !addDepEdge(i, cs.sourceOffscreenTargetId)) {
                return false;
            }
            if (cs.backdropOffscreenTargetId != 0 && !addDepEdge(i, cs.backdropOffscreenTargetId)) {
                return false;
            }
            for (const std::uint32_t ut : cs.userTextureOffscreenTargets) {
                if (ut != 0 && !addDepEdge(i, ut)) {
                    return false;
                }
            }
        }
    }

    outOrder.reserve(n);
    for (std::size_t step = 0; step < n; ++step) {
        std::size_t bestIdx = n;
        for (std::size_t i = 0; i < n; ++i) {
            if (emitted[i] != 0 || inDegree[i] != 0) {
                continue;
            }
            if (bestIdx == n) {
                bestIdx = i;
            } else {
                const auto stageI = static_cast<std::uint8_t>(plan.offscreenPasses[i].stageKind);
                const auto stageBest = static_cast<std::uint8_t>(plan.offscreenPasses[bestIdx].stageKind);
                if (stageI < stageBest) {
                    bestIdx = i;
                }
            }
        }
        if (bestIdx == n) {
            // Remaining passes form a dependency cycle.
            outOrder.clear();
            return false;
        }
        emitted[bestIdx] = 1;
        outOrder.push_back(bestIdx);
        for (const PassEdge& e : edges) {
            if (e.producer == bestIdx && inDegree[e.consumer] > 0) {
                --inDegree[e.consumer];
            }
        }
    }
    return true;
}

bool resolveFramePlanPasses(FramePlan& plan, FrameArena& arena) noexcept
{
    const std::size_t n = plan.offscreenPasses.size();
    std::pmr::vector<std::size_t> order(arena.resource());
    if (!resolveFramePlanPassOrder(plan, arena, order)) {
        return false;
    }
    bool alreadySorted = true;
    for (std::size_t i = 0; i < n; ++i) {
        if (order[i] != i) {
            alreadySorted = false;
            break;
        }
    }
    if (alreadySorted) {
        return true;
    }
    std::pmr::vector<OffscreenPassPlan> reordered(plan.offscreenPasses.get_allocator());
    reordered.reserve(n);
    for (const std::size_t idx : order) {
        reordered.push_back(std::move(plan.offscreenPasses[idx]));
    }
    plan.offscreenPasses.swap(reordered);
    return true;
}

} // namespace Phosphor
