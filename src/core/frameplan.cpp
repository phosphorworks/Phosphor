// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/Compositor.h>
#include <core/FramePlan.h>
#include <core/Visibility.h>

#include <wayland-server-protocol.h>

#include <algorithm>
#include <cmath>

namespace Phosphor {

namespace {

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

} // namespace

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

void buildOutputFramePlan(const Compositor& compositor, OutputId outputId,
                          const OutputDamageRing::DamageList& bufferDamageLogical, const SoftwareCursorState& cursor,
                          DebugRenderMode debugMode, const std::array<float, 4>& backgroundColor, FrameArena& arena,
                          OutputFramePlan& outPlan) noexcept
{
    outPlan.output = outputId;
    outPlan.draws.clear();
    outPlan.debugOverlays.clear();
    outPlan.renderDamagePx.clear();
    outPlan.clearDamagePx.clear();
    outPlan.needsBackgroundClear = false;
    outPlan.directScanoutEligible = false;
    outPlan.backgroundColor = backgroundColor;

    const OutputHot* const oh = compositor.outputs().hot(outputId);
    if (!oh || !oh->enabled || oh->pixelWidth <= 0 || oh->pixelHeight <= 0) {
        return;
    }

    outPlan.pixelWidth = oh->pixelWidth;
    outPlan.pixelHeight = oh->pixelHeight;
    outPlan.scale = oh->fractionalScale;
    outPlan.transform = oh->transform;

    // DPMS power off (zwlr_output_power_v1): blank the output to opaque black with no surface draws.
    if (!oh->powerOn) {
        const RectI fullPx{0, 0, oh->pixelWidth, oh->pixelHeight};
        outPlan.backgroundColor = {0.0f, 0.0f, 0.0f, 1.0f};
        outPlan.renderDamagePx.add(fullPx);
        outPlan.clearDamagePx.add(fullPx);
        outPlan.needsBackgroundClear = true;
        return;
    }

    const RectI outputBounds = oh->logicalGeometry;
    const bool forceRerender = hasDebugMode(debugMode, DebugRenderMode::DamageRerender);

    const OutputCold* const oc = compositor.outputs().cold(outputId);
    const bool hwGamma = compositor.backend() && compositor.backend()->supportsHardwareGamma(outputId);
    const bool gammaLutActive = !hwGamma && (oh->gammaGeneration != 0 && oc && !oc->gammaRed.empty());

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

    auto drawList = arena.makeVector<DrawListEntry>(compositor.scene().nodeCount());
    compositor.scene().flatten(compositor.scene().root(), outputBounds, drawList);

    auto visInfo = arena.makeVector<DrawVisibilityInfo>(drawList.size());
    OutputVisibilityResult visResult;
    computeOutputVisibility(compositor, outputId, drawList, logicalDamage, visInfo, visResult);

    // Convert logical damage and background clear damage to framebuffer pixels.
    for (std::size_t i = 0; i < logicalDamage.size(); ++i) {
        outPlan.renderDamagePx.add(logicalToOutputPixels(logicalDamage[i], outputBounds, oh->pixelWidth,
                                                         oh->pixelHeight, oh->fractionalScale,
                                                         /*expandForFractionalFilter=*/true));
    }
    for (std::size_t i = 0; i < visResult.clearDamage.size(); ++i) {
        outPlan.clearDamagePx.add(logicalToOutputPixels(visResult.clearDamage[i], outputBounds, oh->pixelWidth,
                                                        oh->pixelHeight, oh->fractionalScale,
                                                        /*expandForFractionalFilter=*/true));
    }
    outPlan.needsBackgroundClear = !outPlan.clearDamagePx.isEmpty();

    const bool highlightTransparent = hasDebugMode(debugMode, DebugRenderMode::HighlightTransparent);
    const bool damageHighlight = hasDebugMode(debugMode, DebugRenderMode::DamageHighlight);

    std::size_t totalVisibleEntries = 0;
    outPlan.draws.reserve(drawList.size() + 1);
    for (std::size_t i = 0; i < drawList.size(); ++i) {
        if (!visInfo[i].visible) {
            continue;
        }
        ++totalVisibleEntries;
        const DrawListEntry& e = drawList[i];

        // Convert destination rect without clamping to output bounds so partially
        // off-screen surfaces map their UVs cleanly and scissor clips them.
        const double sx = static_cast<double>(e.globalGeometry.x - outputBounds.x) * oh->fractionalScale;
        const double sy = static_cast<double>(e.globalGeometry.y - outputBounds.y) * oh->fractionalScale;
        const double ex = static_cast<double>(e.globalGeometry.right64() - outputBounds.x) * oh->fractionalScale;
        const double ey = static_cast<double>(e.globalGeometry.bottom64() - outputBounds.y) * oh->fractionalScale;
        const RectI dstPx =
            RectI::fromEdges(static_cast<std::int64_t>(std::lround(sx)), static_cast<std::int64_t>(std::lround(sy)),
                             static_cast<std::int64_t>(std::lround(ex)), static_cast<std::int64_t>(std::lround(ey)));
        // Filter against expanded framebuffer-pixel damage so fractional-scale
        // 1px clear expansion never leaves abutting surfaces unredrawn.
        if (dstPx.isEmpty() || !outPlan.renderDamagePx.intersects(dstPx)) {
            continue;
        }

        QuadDrawItem item;
        item.node = e.node;
        item.surface = e.surface;
        item.dstPixels = dstPx;
        item.srcUv = e.srcUv;
        item.opacity = e.opacity;
        item.opaque = visInfo[i].fullyOpaque;
        for (std::size_t c = 0; c < 4; ++c) {
            item.cornerRadiiPx[c] = static_cast<std::uint16_t>(
                std::clamp<long>(std::lround(static_cast<double>(e.cornerRadii[c]) * oh->fractionalScale), 0, 65535));
        }

        if (e.kind == NodeKind::Rect) {
            item.op = DrawOpKind::SolidRect;
            item.colorRgba = e.colorRgba;
            outPlan.draws.push_back(item);
        } else if (e.kind == NodeKind::Overlay && e.externalTextureId != 0) {
            item.op = DrawOpKind::ExternalTexture;
            item.externalTextureId = e.externalTextureId;
            item.opaque = false;
            outPlan.draws.push_back(item);
        } else if (e.kind == NodeKind::Surface && e.surface.isValid()) {
            const SurfaceHot* const sh = compositor.surfaces().hot(e.surface);
            if (!sh || !sh->committed.mapped) {
                continue;
            }
            if (sh->committed.isSinglePixel) {
                item.op = DrawOpKind::SolidRect;
                item.colorRgba = sh->committed.singlePixelRgba;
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
                }
                outPlan.draws.push_back(item);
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

    // Software cursor drawn on top of all scene layers when intersecting this output
    // (omitted when the backend is actively displaying the hardware cursor plane).
    bool cursorOnOutput = false;
    const bool hwCursor = compositor.backend() && compositor.backend()->usesHardwareCursor(outputId);
    if (!hwCursor && cursor.visible && cursor.width > 0 && cursor.height > 0) {
        const RectI cursorLogical{cursor.logicalX - cursor.hotspotX, cursor.logicalY - cursor.hotspotY, cursor.width,
                                  cursor.height};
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
                if (cursor.surface.isValid()) {
                    if (const SurfaceHot* const csh = compositor.surfaces().hot(cursor.surface);
                        csh && csh->committed.mapped) {
                        if (csh->committed.isSinglePixel) {
                            cursorItem.op = DrawOpKind::SolidRect;
                            cursorItem.colorRgba = csh->committed.singlePixelRgba;
                            cursorItem.opacity = csh->committed.alphaMultiplier;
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
                            }
                        }
                    } else {
                        cursorItem.op = DrawOpKind::SolidRect;
                        cursorItem.colorRgba = cursor.fallbackColor;
                    }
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

    // Direct scanout requires exactly one visible opaque full-output surface,
    // matching output transform, no cursor on output, no debug overlays, and no software gamma LUT.
    outPlan.directScanoutEligible = totalVisibleEntries == 1 && !cursorOnOutput && !gammaLutActive
        && outPlan.debugOverlays.empty() && outPlan.draws.size() == 1
        && outPlan.draws[0].op == DrawOpKind::TexturedSurface && outPlan.draws[0].opaque
        && outPlan.draws[0].opacity >= 0.999f && outPlan.draws[0].bufferTransform == oh->transform
        && !hasQuadFormatFlag(outPlan.draws[0].formatFlags, QuadFormatFlags::YInvert)
        && outPlan.draws[0].dstPixels.x == 0 && outPlan.draws[0].dstPixels.y == 0
        && outPlan.draws[0].dstPixels.width == oh->pixelWidth && outPlan.draws[0].dstPixels.height == oh->pixelHeight
        && outPlan.draws[0].srcUv == std::array<float, 4>{0.0f, 0.0f, 1.0f, 1.0f}
        && outPlan.draws[0].cornerRadiiPx == std::array<std::uint16_t, 4>{0, 0, 0, 0};
}

} // namespace Phosphor
