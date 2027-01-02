// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/Compositor.h>
#include <core/Trace.h>

#include <drm_fourcc.h>
#include <wayland-server-protocol.h>

#include <algorithm>
#include <limits>
#include <span>
#include <cmath>

namespace Phosphor {

namespace {

// The corners and the ground of the large workspace of the overview, as in the design language.
constexpr double kOverviewCardRadius = 14.0;
constexpr double kOverviewWindowRadius = 10.0;
constexpr float kOverviewSelectedAlpha = 0.2f;
/// The part of the desktop color of the theme over the wallpaper. The names and the actions have the text colors of the
/// theme, so they must show on each wallpaper: a dark one in the light scheme, and a light one in the dark scheme.
constexpr float kOverviewDesktopAlpha = 0.94f;

[[nodiscard]] QuadFormatFlags shmFormatFlags(std::uint32_t format) noexcept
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

/// The place and the shape of @p e in the pixels of a pass. Its destination is empty when the pass does not show it.
[[nodiscard]] QuadDrawItem scaledDrawItem(const DrawListEntry& e, const RectI& outputBounds, double effScale,
                                          bool analyticShadows) noexcept
{
    QuadDrawItem item;
    const double sx = static_cast<double>(e.globalGeometry.x - outputBounds.x) * effScale;
    const double sy = static_cast<double>(e.globalGeometry.y - outputBounds.y) * effScale;
    const double ex = static_cast<double>(e.globalGeometry.right64() - outputBounds.x) * effScale;
    const double ey = static_cast<double>(e.globalGeometry.bottom64() - outputBounds.y) * effScale;
    const RectI dstPx =
        RectI::fromEdges(static_cast<std::int64_t>(std::lround(sx)), static_cast<std::int64_t>(std::lround(sy)),
                         static_cast<std::int64_t>(std::lround(ex)), static_cast<std::int64_t>(std::lround(ey)));
    if (dstPx.isEmpty()) {
        return item;
    }

    item.node = e.node;
    item.surface = e.surface;
    item.dstPixels = dstPx;
    if (!e.crop.isEmpty()) {
        item.cropPixels = logicalToOutputPixelsUnclamped(e.crop, outputBounds, effScale);
    }
    item.srcUv = e.srcUv;
    item.opacity = e.opacity;
    item.analyticShadow = analyticShadows;
    for (std::size_t c = 0; c < 4; ++c) {
        item.cornerRadiiPx[c] = static_cast<std::uint16_t>(
            std::clamp<long>(std::lround(static_cast<double>(e.cornerRadii[c]) * effScale), 0, 65535));
    }
    item.cornerReachPx = static_cast<std::int32_t>(std::lround(e.cornerReach * effScale));

    if (!e.cutoutGlobalGeometry.isEmpty()) {
        const double csx = static_cast<double>(e.cutoutGlobalGeometry.x - outputBounds.x) * effScale;
        const double csy = static_cast<double>(e.cutoutGlobalGeometry.y - outputBounds.y) * effScale;
        const double cex = static_cast<double>(e.cutoutGlobalGeometry.right64() - outputBounds.x) * effScale;
        const double cey = static_cast<double>(e.cutoutGlobalGeometry.bottom64() - outputBounds.y) * effScale;
        const RectI cutoutPx =
            RectI::fromEdges(static_cast<std::int64_t>(std::lround(csx)), static_cast<std::int64_t>(std::lround(csy)),
                             static_cast<std::int64_t>(std::lround(cex)), static_cast<std::int64_t>(std::lround(cey)));
        if (!cutoutPx.isEmpty()) {
            item.cutoutPixels = cutoutPx;
            for (std::size_t c = 0; c < 4; ++c) {
                item.cutoutCornerRadiiPx[c] = static_cast<std::uint16_t>(
                    std::clamp<long>(std::lround(static_cast<double>(e.cutoutCornerRadii[c]) * effScale), 0, 65535));
            }
        }
    }

    if (e.shadowSoftness > 0.0f) {
        item.shadowSoftnessPx = static_cast<float>(static_cast<double>(e.shadowSoftness) * effScale);
        item.shadowOffsetPx[0] = static_cast<float>(static_cast<double>(e.shadowOffset[0]) * effScale);
        item.shadowOffsetPx[1] = static_cast<float>(static_cast<double>(e.shadowOffset[1]) * effScale);
    }
    return item;
}

/// The part of its buffer that the client shows.
[[nodiscard]] std::array<float, 4> clientSourceUv(const CommittedSurfaceHot& committed) noexcept
{
    if (!committed.hasViewportSource || committed.bufferWidth <= 0 || committed.bufferHeight <= 0) {
        return {0.0f, 0.0f, 1.0f, 1.0f};
    }
    const double scale = static_cast<double>(std::max<std::int32_t>(1, committed.bufferScale));
    double width = static_cast<double>(committed.bufferWidth) / scale;
    double height = static_cast<double>(committed.bufferHeight) / scale;
    if (committed.bufferTransform == WL_OUTPUT_TRANSFORM_90 || committed.bufferTransform == WL_OUTPUT_TRANSFORM_270
        || committed.bufferTransform == WL_OUTPUT_TRANSFORM_FLIPPED_90
        || committed.bufferTransform == WL_OUTPUT_TRANSFORM_FLIPPED_270) {
        std::swap(width, height);
    }
    return {
        static_cast<float>(committed.viewportSrcX / width),
        static_cast<float>(committed.viewportSrcY / height),
        static_cast<float>((committed.viewportSrcX + committed.viewportSrcW) / width),
        static_cast<float>((committed.viewportSrcY + committed.viewportSrcH) / height),
    };
}

/// What the client says about the colors of its pixels.
void takeClientColors(QuadDrawItem& item, const CommittedSurfaceHot& committed) noexcept
{
    item.hasColorDescription = committed.hasColorDescription;
    item.colorDescription = committed.colorDescription;
    item.renderIntent = committed.renderIntent;
    item.colorRepresentation = committed.colorRepresentation;
    item.drmFormat = committed.isDmabuf ? committed.drmFormat : 0; // Says where the planes of YUV are
}

void appendDrawEntryScaled(const Compositor& compositor, const DrawListEntry& e, const RectI& outputBounds,
                           double effScale, bool analyticShadows, std::pmr::vector<QuadDrawItem>& outDraws) noexcept
{
    QuadDrawItem item = scaledDrawItem(e, outputBounds, effScale, analyticShadows);
    if (item.dstPixels.isEmpty()) {
        return;
    }

    if (e.kind == NodeKind::Rect) {
        item.op = DrawOpKind::SolidRect;
        item.colorRgba = e.colorRgba;
        item.opaque = (e.shadowSoftness <= 0.0f && e.cutoutGlobalGeometry.isEmpty() && e.opacity >= 0.999f
                       && e.colorRgba[3] >= 0.999f);
        outDraws.push_back(item);
    } else if (e.kind == NodeKind::Overlay && e.externalTextureId != 0) {
        item.op = DrawOpKind::ExternalTexture;
        item.externalTextureId = e.externalTextureId;
        item.opaque = false;
        outDraws.push_back(item);
    } else if (e.kind == NodeKind::Surface && e.surface.isValid()) {
        const SurfaceHot* const sh = compositor.surfaces().hot(e.surface);
        if (!sh || !sh->committed.mapped) {
            return;
        }
        takeClientColors(item, sh->committed);
        if (sh->committed.isSinglePixel) {
            item.op = DrawOpKind::SolidRect;
            item.colorRgba = sh->committed.singlePixelRgba;
            item.opaque = (e.opacity >= 0.999f && sh->committed.singlePixelRgba[3] >= 0.999f);
            outDraws.push_back(item);
            return;
        }
        if (!sh->committed.buffer.isValid()) {
            return;
        }
        item.op = DrawOpKind::TexturedSurface;
        item.buffer = sh->committed.buffer;
        item.bufferTransform = sh->committed.bufferTransform;
        const std::array<float, 4> source = clientSourceUv(sh->committed);
        const float width = source[2] - source[0];
        const float height = source[3] - source[1];
        item.srcUv = {
            source[0] + item.srcUv[0] * width,
            source[1] + item.srcUv[1] * height,
            source[0] + item.srcUv[2] * width,
            source[1] + item.srcUv[3] * height,
        };
        if (sh->committed.isShm) {
            item.formatFlags = shmFormatFlags(sh->committed.shmFormat);
        } else if (sh->committed.isDmabuf) {
            if (sh->committed.drmFormat == DRM_FORMAT_ARGB2101010
                || sh->committed.drmFormat == DRM_FORMAT_XRGB2101010) {
                item.formatFlags = item.formatFlags | QuadFormatFlags::SwizzleRB;
            }
            if (isDrmFormatOpaque(sh->committed.drmFormat)) {
                item.formatFlags = item.formatFlags | QuadFormatFlags::IgnoreAlpha;
            }
            if ((sh->committed.dmabufFlags & kDmabufFlagYInvert) != 0) {
                item.formatFlags = item.formatFlags | QuadFormatFlags::YInvert;
            }
        }
        outDraws.push_back(item);
    }
}

/// Adds an entry of the top or the overlay layer to the pass of an output. Such a pass draws the full output, so a blur
/// node needs no more damage than the pass has.
void appendScreenEntry(const Compositor& compositor, const DrawListEntry& e, const OutputHot& output,
                       bool analyticShadows, OutputFramePlan& pass) noexcept
{
    if (e.kind != NodeKind::Blur) {
        appendDrawEntryScaled(compositor, e, output.logicalGeometry, output.fractionalScale, analyticShadows,
                              pass.draws);
        return;
    }
    if (!e.blur.isActive() || e.opacity <= 0.0f) {
        return;
    }
    QuadDrawItem item = scaledDrawItem(e, output.logicalGeometry, output.fractionalScale, analyticShadows);
    BlurRectList parts;
    collectBlurLogicalRects(compositor, e, output.logicalGeometry, parts);
    BlurRectList clips;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const RectI clip = logicalToOutputPixelsUnclamped(parts[i], output.logicalGeometry, output.fractionalScale)
                               .intersected(item.dstPixels);
        if (!clip.isEmpty()) {
            clips.add(clip);
        }
    }
    if (clips.isEmpty()) {
        return;
    }
    item.op = DrawOpKind::BlurBackdrop;
    item.opaque = false;
    item.blur = e.blur;
    item.blur.radiusPx = static_cast<std::uint16_t>(
        std::clamp<long>(std::lround(static_cast<double>(e.blur.radiusPx) * output.fractionalScale), 1, 64));
    linkBlurMask(compositor, e, item);
    item.blurClipRectOffset = static_cast<std::uint32_t>(pass.blurClipRectsPx.size());
    item.blurClipRectCount = static_cast<std::uint32_t>(clips.size());
    for (std::size_t i = 0; i < clips.size(); ++i) {
        pass.blurClipRectsPx.push_back(clips[i]);
    }
    pass.hasLiveBlur = true;
    pass.draws.push_back(item);
}

} // namespace

void Compositor::setAnimationsForcedOff(bool forcedOff)
{
    if (m_animationsForcedOff == forcedOff) {
        return;
    }
    m_animationsForcedOff = forcedOff;
    if (forcedOff) {
        setEffectsConfig(m_effectsConfig);
    }
}

void Compositor::setEffectsConfig(const EffectsConfig& config)
{
    EffectsConfig clamped = config;
    clamped.blurRadiusPx = std::clamp<std::uint16_t>(clamped.blurRadiusPx, 0, 64);
    clamped.blurStrength = std::clamp(clamped.blurStrength, 0.0f, 1.0f);
    clamped.blurNoise = std::clamp(clamped.blurNoise, 0.0f, 0.25f);
    clamped.blurBrightness = std::clamp(clamped.blurBrightness, 0.2f, 2.0f);
    clamped.blurContrast = std::clamp(clamped.blurContrast, 0.2f, 2.0f);
    clamped.blurSaturation = std::clamp(clamped.blurSaturation, 0.0f, 2.0f);
    clamped.wobblyStiffness = std::clamp(clamped.wobblyStiffness, 0.02f, 0.40f);
    clamped.wobblyDrag = std::clamp(clamped.wobblyDrag, 0.50f, 0.98f);
    clamped.layoutTransitionMs = std::clamp<std::uint32_t>(clamped.layoutTransitionMs, 0, 2000);
    clamped.workspaceSwitchMs = std::clamp<std::uint32_t>(clamped.workspaceSwitchMs, 0, 2000);
    clamped.windowAnimMs = std::clamp<std::uint32_t>(clamped.windowAnimMs, 0, 2000);
    if (m_animationsForcedOff) {
        clamped.animationsEnabled = false;
    }

    if (m_effectsConfig == clamped) {
        return;
    }
    const bool prevBlurAvail = isBackgroundBlurAvailable();
    const bool staticCacheBlurChanged =
        (m_effectsConfig.blurEnabled != clamped.blurEnabled || m_effectsConfig.blurRadiusPx != clamped.blurRadiusPx);
    const bool anyBlurChanged = staticCacheBlurChanged || m_effectsConfig.blurStrength != clamped.blurStrength
        || m_effectsConfig.blurNoise != clamped.blurNoise || m_effectsConfig.blurBrightness != clamped.blurBrightness
        || m_effectsConfig.blurContrast != clamped.blurContrast
        || m_effectsConfig.blurSaturation != clamped.blurSaturation;
    m_effectsConfig = clamped;
    notifyStateChanged(StatePart::Effects);

    if (!m_effectsConfig.wobblyEnabled && !m_heldMoveAnimationEnabled) {
        removeAllWobblyMeshes();
    }
    if (!m_effectsConfig.animationsEnabled) {
        for (Transform2DState& tr : m_transform2Ds) {
            destroyMotionTrack(tr.motionTrackId);
            if (const ViewHot* const vh = m_views.hot(tr.view)) {
                m_scene.setOpacity(vh->viewRootNode, vh->opacity);
            }
        }
        const std::vector<Transform2DState> prevTransforms = m_transform2Ds;
        m_transform2Ds.clear();
        for (const Transform2DState& tr : prevTransforms) {
            if (tr.kind == TransformAnimationKind::Minimize && m_views.alive(tr.view)) {
                syncViewVisibility(tr.view);
            }
        }
        destroyAllGhosts();
        cancelAllLayoutCrossfades();
        cancelAllTabSwitches();
        m_heldMoves.clear();
        endStripScrolls();
        destroyMotionTrack(m_desktopPeek.motionTrackId);
        if (m_desktopPeek.active) {
            m_desktopPeek.active = false;
            m_desktopPeek.showingBareDesktop = m_desktopPeek.hiding;
            m_desktopPeek.progress = m_desktopPeek.hiding ? 1.0f : 0.0f;
        }
        if (m_workspaceStream.mode == WorkspaceStreamMode::SwitchSlide) {
            destroyMotionTrack(m_workspaceStream.motionTrackId);
            m_workspaceStream.mode =
                m_workspaceStream.overviewActive ? WorkspaceStreamMode::Overview : WorkspaceStreamMode::None;
            m_workspaceStream.progress = 1.0f;
        }
        if (m_workspaceStream.cubeYawAnimating || m_workspaceStream.cubePitchAnimating) {
            m_workspaceStream.cubeYawDeg = m_workspaceStream.cubeTargetYawDeg;
            m_workspaceStream.cubePitchDeg = m_workspaceStream.cubeTargetPitchDeg;
            resetWorkspaceCubeTracks();
        }
        snapOverviewAnimationToTarget();
    } else if (m_effectsConfig.workspaceSwitchMs == 0 && m_workspaceStream.overviewAnimating) {
        snapOverviewAnimationToTarget();
    }
    syncAllBuiltInViewTransformers();
    if (staticCacheBlurChanged) {
        markStaticBackdropDirty();
    }
    if (anyBlurChanged) {
        for (const SurfaceId sid : m_surfaces.ids()) {
            syncSurfaceBackgroundBlur(sid);
        }
    }
    if (prevBlurAvail != isBackgroundBlurAvailable()) {
        m_extBackgroundEffect.notifyCapabilitiesChanged();
        // The glass colors depend on the blur.
        setDecorationStyle(DecorationStyle(m_configuredDecorationStyle));
    }
    damageAllOutputs();
}

void Compositor::setLayerRules(std::vector<LayerRule> rules)
{
    if (m_layerRules == rules) {
        return;
    }
    m_layerRules = std::move(rules);
    if (m_workspaceStream.mode == WorkspaceStreamMode::Overview) {
        updatePointerAfterGrabOrUnlock(0);
    }
    damageAllOutputs();
}

bool Compositor::resolveLayerOverviewRule(SurfaceId surfaceId, bool& outOverviewBackdrop,
                                          bool& outHideInOverview) const noexcept
{
    outOverviewBackdrop = false;
    outHideInOverview = false;
    if (!surfaceId.isValid()) {
        return false;
    }

    SurfaceId cur = surfaceId;
    LayerSurfaceId layerId;
    for (int depth = 0; depth < 32 && cur.isValid(); ++depth) {
        const SurfaceHot* const sh = m_surfaces.hot(cur);
        if (!sh) {
            break;
        }
        if (sh->layerSurface.isValid()) {
            layerId = sh->layerSurface;
            break;
        }
        if (sh->subsurface.isValid()) {
            if (const SubsurfaceHot* const sub = m_subsurfaces.hot(sh->subsurface)) {
                cur = sub->parentSurface;
                continue;
            }
        }
        if (sh->xdgSurface.isValid()) {
            if (const XdgSurfaceHot* const xsh = m_xdgSurfaces.hot(sh->xdgSurface); xsh && xsh->popup.isValid()) {
                if (const XdgPopupHot* const ph = m_xdgPopups.hot(xsh->popup)) {
                    if (ph->parentLayerSurface.isValid()) {
                        layerId = ph->parentLayerSurface;
                        break;
                    }
                    if (ph->parentXdgSurface.isValid()) {
                        if (const XdgSurfaceHot* const parentXsh = m_xdgSurfaces.hot(ph->parentXdgSurface)) {
                            cur = parentXsh->surface;
                            continue;
                        }
                    }
                }
            }
        }
        break;
    }
    if (!layerId.isValid()) {
        return false;
    }
    const LayerSurfaceCold* const lc = m_layerSurfaces.cold(layerId);
    if (!lc) {
        return true;
    }
    for (const LayerRule& rule : m_layerRules) {
        if (layerNamespaceMatchesPattern(lc->namespaceName, rule.namespacePattern)) {
            if (rule.overviewBackdrop) {
                outOverviewBackdrop = true;
            }
            if (rule.hideInOverview) {
                outHideInOverview = true;
            }
        }
    }
    return true;
}

bool Compositor::hasActiveEffects() const noexcept
{
    for (const StripScrollState& ss : m_stripScrollStates) {
        if (ss.active) {
            return true;
        }
    }
    for (const ViewId vid : m_views.ids()) {
        if (const ViewHot* const vh = m_views.hot(vid); vh && vh->focusFadeActive) {
            return true;
        }
    }
    return !m_transform2Ds.empty() || !m_transform3Ds.empty() || !m_ghosts.empty() || !m_layoutCrossfades.empty()
        || !m_wobblyMeshes.empty() || !m_heldMoves.empty() || !m_tabSwitches.empty() || m_desktopPeek.active
        || m_workspaceStream.mode == WorkspaceStreamMode::SwitchSlide || m_workspaceStream.overviewAnimating
        || m_workspaceStream.overviewInteractive || isOverviewScrolling() || m_workspaceStream.cubeYawAnimating
        || m_workspaceStream.cubePitchAnimating || m_cursorShakeScale > 1.001f;
}

float Compositor::nextLegSeed() noexcept
{
    // Weyl sequence (golden ratio conjugate) yields well-distributed seeds in [0, 1).
    const std::uint64_t n = m_legSeedCounter++;
    const double frac = std::fmod(static_cast<double>(n) * 0.6180339887498949, 1.0);
    return static_cast<float>(frac);
}

const GhostHot* Compositor::activeGhost(GhostId id) const noexcept
{
    const GhostHot* const gh = m_ghosts.hot(id);
    return (gh && gh->active) ? gh : nullptr;
}

bool Compositor::hasActiveMinimizeTransform(ViewId viewId) const noexcept
{
    for (const Transform2DState& tr : m_transform2Ds) {
        if (tr.view == viewId && tr.active && tr.kind == TransformAnimationKind::Minimize) {
            return true;
        }
    }
    return false;
}

bool Compositor::captureForAnimation(ViewId viewId, SnapshotCaptureFlags flags, SnapshotCaptureResult& outResult,
                                     float& outOpacity)
{
    const ViewHot* const vh = m_views.hot(viewId);
    const NodeHot* const root = vh ? m_scene.hot(vh->viewRootNode) : nullptr;
    const float shownOpacity = root ? root->opacity : 1.0f;
    if (shownOpacity < 1.0f) {
        m_scene.setOpacity(vh->viewRootNode, 1.0f);
    }
    const bool isCaptured = captureViewComposite(viewId, flags, outResult);
    if (shownOpacity < 1.0f) {
        m_scene.setOpacity(vh->viewRootNode, shownOpacity);
    }
    outOpacity = vh && !outResult.hasOpacity ? std::clamp(vh->opacity, 0.0f, 1.0f) : 1.0f;
    return isCaptured;
}

bool Compositor::captureViewComposite(ViewId viewId, SnapshotCaptureFlags flags, SnapshotCaptureResult& outResult) const
{
    outResult = SnapshotCaptureResult{};
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || vh->geometry.isEmpty()) {
        return false;
    }
    if (m_snapshotHooks.onCaptureViewComposite) {
        return m_snapshotHooks.onCaptureViewComposite(m_snapshotHooks.userData, viewId, flags, &outResult)
            && outResult.textureId != 0;
    }
    if (m_snapshotHooks.onCaptureViewSnapshot) {
        const std::uint64_t texId = m_snapshotHooks.onCaptureViewSnapshot(m_snapshotHooks.userData, viewId);
        if (texId == 0) {
            return false;
        }
        outResult.textureId = texId;
        outResult.frameRect = vh->geometry;
        // The snapshot is the texture of the main surface, which holds the client-side shadows around the frame.
        outResult.canvasRect = viewSurfaceRect(viewId, vh->geometry);
        outResult.isComposite = false;
        if (vh->surface.isValid()) {
            if (const SurfaceHot* const sh = m_surfaces.hot(vh->surface)) {
                outResult.bufferTransform = sh->committed.bufferTransform;
                if (sh->committed.isShm) {
                    outResult.formatFlags = shmFormatFlags(sh->committed.shmFormat);
                } else if (sh->committed.isDmabuf) {
                    if (sh->committed.drmFormat == DRM_FORMAT_ARGB2101010
                        || sh->committed.drmFormat == DRM_FORMAT_XRGB2101010) {
                        outResult.formatFlags = outResult.formatFlags | QuadFormatFlags::SwizzleRB;
                    }
                    if (isDrmFormatOpaque(sh->committed.drmFormat)) {
                        outResult.formatFlags = outResult.formatFlags | QuadFormatFlags::IgnoreAlpha;
                    }
                    if ((sh->committed.dmabufFlags & kDmabufFlagYInvert) != 0) {
                        outResult.formatFlags = outResult.formatFlags | QuadFormatFlags::YInvert;
                    }
                }
            }
        }
        return true;
    }
    return false;
}

RectI Compositor::resolveMinimizeIconRect(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return {};
    }
    if (!vh->iconGeometry.isEmpty()) {
        return vh->iconGeometry;
    }
    // Fallback to the bottom edge of the view's output, centered under the view.
    OutputId oid = vh->output;
    if (!oid.isValid() && !m_outputs.empty()) {
        oid = m_outputs.ids().front();
    }
    RectI outGeom;
    if (const OutputHot* const oh = m_outputs.hot(oid)) {
        outGeom = oh->logicalGeometry;
    }
    if (outGeom.isEmpty()) {
        const RectI frame = vh->geometry;
        if (frame.isEmpty()) {
            return {};
        }
        constexpr std::int32_t kFallbackW = 48;
        constexpr std::int32_t kFallbackH = 6;
        return RectI{frame.x + (frame.width - kFallbackW) / 2, frame.y + frame.height - kFallbackH, kFallbackW,
                     kFallbackH};
    }
    constexpr std::int32_t kFallbackW = 48;
    constexpr std::int32_t kFallbackH = 6;
    const std::int32_t w = std::min(kFallbackW, std::max<std::int32_t>(1, outGeom.width));
    const std::int32_t h = std::min(kFallbackH, std::max<std::int32_t>(1, outGeom.height));
    const std::int32_t viewCenterX =
        vh->geometry.isEmpty() ? (outGeom.x + outGeom.width / 2) : (vh->geometry.x + vh->geometry.width / 2);
    const std::int32_t minX = outGeom.x;
    const std::int32_t maxX = outGeom.x + std::max<std::int32_t>(0, outGeom.width - w);
    const std::int32_t clampedX = std::clamp(viewCenterX - w / 2, minX, maxX);
    return RectI{clampedX, outGeom.y + outGeom.height - h, w, h};
}

RectI Compositor::shownGeometry(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return {};
    }
    for (const GhostId id : m_ghosts.ids()) {
        if (const GhostHot* const gh = activeGhost(id); gh && gh->sourceView == viewId) {
            return gh->transformed(ExactRect::from(gh->frameRect)).roundedOut();
        }
    }
    const LayoutCrossfadeState* const cf = activeLayoutCrossfadeForView(viewId);
    const RectI rect = cf ? cf->interpolatedRect() : vh->geometry;
    const Transform2DState* const tr = activeTransform2DForView(viewId);
    return tr ? tr->apply(rect, rect) : rect;
}

std::uint64_t Compositor::uncroppedOutputs(ViewId viewId) const noexcept
{
    for (const GhostId id : m_ghosts.ids()) {
        if (const GhostHot* const gh = activeGhost(id); gh && gh->sourceView == viewId) {
            return gh->uncroppedOutputs;
        }
    }
    const LayoutCrossfadeState* const cf = activeLayoutCrossfadeForView(viewId);
    const ViewHot* const vh = m_views.hot(viewId);
    const OutputHot* const oh = vh ? m_outputs.hot(vh->output) : nullptr;
    const std::uint64_t own = oh && oh->bitIndex < 64 ? std::uint64_t{1} << oh->bitIndex : 0;
    return cf ? cf->leftOutputs & ~own : 0;
}

bool Compositor::captureShownView(ViewId viewId, SnapshotCaptureFlags flags, SnapshotCaptureResult& outResult)
{
    outResult = SnapshotCaptureResult{};
    const auto running = std::ranges::find(m_tabSwitches, viewId, &TabSwitchState::incomingView);
    const bool isInSwitch = running != m_tabSwitches.end();
    const GhostHot* ghost = nullptr;
    for (const GhostId id : m_ghosts.ids()) {
        if (const GhostHot* const gh = activeGhost(id); gh && gh->sourceView == viewId) {
            ghost = gh;
        }
    }
    if (!isInSwitch && !ghost && !activeLayoutCrossfadeForView(viewId) && !activeTransform2DForView(viewId)
        && !activeHeldMoveForView(viewId) && !activeWobblyForView(viewId)) {
        return false;
    }
    if (!m_snapshotHooks.onCaptureViewComposite
        || !captureViewComposite(viewId, flags | SnapshotCaptureFlags::AsShown, outResult)) {
        return false;
    }
    outResult.isPrivate = outResult.isPrivate || (ghost && ghost->blockedFromScreencast)
        || (isInSwitch && (running->blockedFromScreencast || isViewBlockedFromScreencast(running->outgoingView)));
    return true;
}

GhostId Compositor::spawnCloseGhostIfEligible(ViewId viewId)
{
    if (!m_effectsConfig.animationsEnabled || m_effectsConfig.windowAnimMs == 0 || m_shuttingDown) {
        return {};
    }
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->mapped || vh->minimized || vh->geometry.isEmpty() || !vh->viewRootNode.isValid()
        || !isViewVisibleOnActiveWorkspace(viewId) || vh->animationsExcluded) {
        return {};
    }
    constexpr SnapshotCaptureFlags kFlags = SnapshotCaptureFlags::Immediate | SnapshotCaptureFlags::IncludeDecorations;
    float initialOpacity = 1.0f;
    if (const Transform2DState* const tr = activeTransform2DForView(viewId)) {
        initialOpacity = std::clamp(tr->curOpacity, 0.0f, 1.0f);
        if (initialOpacity * vh->opacity < 0.01f) {
            cancelLayoutCrossfade(viewId);
            return {};
        }
    }
    SnapshotCaptureResult cap;
    std::uint64_t uncropped = 0;
    if (captureShownView(viewId, kFlags, cap)) {
        initialOpacity = 1.0f;
        uncropped = uncroppedOutputs(viewId);
        cancelLayoutCrossfade(viewId);
    } else {
        cancelLayoutCrossfade(viewId);
        float pictureOpacity = 1.0f;
        if (!captureForAnimation(viewId, kFlags, cap, pictureOpacity)) {
            return {};
        }
        initialOpacity *= pictureOpacity;
    }
    if (cap.canvasRect.isEmpty()) {
        cap.canvasRect = vh->geometry;
    }
    if (cap.frameRect.isEmpty()) {
        cap.frameRect = vh->geometry;
    }

    const NodeId ghostNode = m_scene.createNode(NodeKind::Snapshot, m_layerWindows, "close-ghost");
    if (!ghostNode.isValid()) {
        if (m_snapshotHooks.onReleaseSnapshot) {
            m_snapshotHooks.onReleaseSnapshot(m_snapshotHooks.userData, cap.textureId);
        }
        return {};
    }
    // Preserve exact stacking slot by placing right beside the closing view before viewRootNode is disabled/destroyed.
    m_scene.placeBefore(ghostNode, vh->viewRootNode);

    GhostHot hot;
    hot.sceneNode = ghostNode;
    hot.output = vh->output;
    hot.workspace = vh->workspace;
    hot.sourceView = {}; // Detached from ViewId lifetime on close
    hot.frameRect = cap.frameRect;
    hot.canvasRect = cap.canvasRect;
    hot.canvasExact = cap.canvasExact;
    hot.snapshotTextureId = cap.textureId;
    hot.bufferTransform = cap.bufferTransform;
    hot.formatFlags = cap.formatFlags;
    const std::uint32_t closeDurMs = m_accessibility.reducedMotion
        ? std::min<std::uint32_t>(m_effectsConfig.windowAnimMs, kReducedMotionFadeMs)
        : m_effectsConfig.windowAnimMs;
    // Plain opacity fade fallback (used under reduced motion or without an animation pack).
    // AnimationPackController upgrades WindowClose ghosts to the default "fade" animation pack.
    hot.fromScaleX = 1.0f;
    hot.fromScaleY = 1.0f;
    hot.toScaleX = 1.0f;
    hot.toScaleY = 1.0f;
    hot.fromOpacity = initialOpacity;
    hot.toOpacity = 0.0f;
    hot.curScaleX = 1.0f;
    hot.curScaleY = 1.0f;
    hot.curOpacity = initialOpacity;
    hot.progress = 0.0f;
    hot.startTimeNs = currentMonotonicNs();
    hot.durationNs = static_cast<std::uint64_t>(closeDurMs) * 1'000'000ULL;
    hot.motionTrackId = startMotionTrack(vh->output, MotionEventKind::WindowClose, closeDurMs, viewId);
    hot.legSeed = nextLegSeed();
    hot.kind = GhostKind::Close;
    hot.isReversed = true;
    hot.isCompositeTexture = cap.isComposite;
    hot.blockedFromScreencast = cap.isPrivate || isViewBlockedFromScreencast(viewId);
    hot.uncroppedOutputs = uncropped;
    hot.sticky = vh->sticky;
    hot.active = true;

    GhostCold cold;
    if (const ViewCold* const vc = m_views.cold(viewId)) {
        cold.debugLabel = vc->title.empty() ? vc->appId : vc->title;
    }

    const GhostId gid = m_ghosts.emplace(std::move(hot), std::move(cold));
    m_scene.setView(ghostNode, ViewId{}); // Non-interactive
    m_scene.setGhost(ghostNode, gid);
    m_scene.setCrop(ghostNode, viewCrop(viewId));
    m_scene.setDrawnElsewhere(ghostNode, uncropped != 0);
    m_scene.setExternalTextureId(ghostNode, cap.textureId);
    m_scene.setGeometry(ghostNode, cap.canvasRect);
    m_scene.setOpacity(ghostNode, initialOpacity);
    m_scene.setEnabled(ghostNode, true);
    damageGlobalRect(cap.canvasRect);
    return gid;
}

void Compositor::destroyGhost(GhostId ghostId)
{
    const GhostHot* const gh = m_ghosts.hot(ghostId);
    if (!gh) {
        return;
    }
    const RectI bounds = gh->transformedBounds();
    const NodeId sceneNode = gh->sceneNode;
    const std::uint64_t texId = gh->snapshotTextureId;
    std::uint64_t trackId = gh->motionTrackId;
    m_ghosts.erase(ghostId);
    destroyMotionTrack(trackId);
    if (sceneNode.isValid()) {
        m_scene.setEnabled(sceneNode, false);
        m_scene.setExternalTextureId(sceneNode, 0);
        m_scene.setGhost(sceneNode, GhostId{});
        m_scene.destroyNode(sceneNode);
    }
    if (texId != 0 && m_snapshotHooks.onReleaseSnapshot) {
        m_snapshotHooks.onReleaseSnapshot(m_snapshotHooks.userData, texId);
    }
    if (!bounds.isEmpty()) {
        damageGlobalRect(bounds);
    }
}

void Compositor::cancelGhostsForView(ViewId viewId)
{
    if (!viewId.isValid()) {
        return;
    }
    std::vector<GhostId> toRemove;
    for (const GhostId gid : m_ghosts.ids()) {
        if (const GhostHot* const gh = m_ghosts.hot(gid); gh && gh->sourceView == viewId) {
            toRemove.push_back(gid);
        }
    }
    for (const GhostId gid : toRemove) {
        destroyGhost(gid);
    }
}

void Compositor::destroyGhostsForOutput(OutputId outputId)
{
    if (!outputId.isValid()) {
        return;
    }
    std::vector<GhostId> toRemove;
    for (const GhostId gid : m_ghosts.ids()) {
        if (const GhostHot* const gh = m_ghosts.hot(gid); gh && gh->output == outputId) {
            toRemove.push_back(gid);
        }
    }
    for (const GhostId gid : toRemove) {
        destroyGhost(gid);
    }
}

void Compositor::destroyAllGhosts()
{
    const std::vector<GhostId> all(m_ghosts.ids().begin(), m_ghosts.ids().end());
    for (const GhostId gid : all) {
        destroyGhost(gid);
    }
}

void Compositor::releaseAllGhostsAndSnapshots()
{
    destroyAllGhosts();
    cancelAllLayoutCrossfades();
    cancelAllTabSwitches();
}

void Compositor::syncGhostVisibility()
{
    for (const GhostId gid : m_ghosts.ids()) {
        const GhostHot* const gh = m_ghosts.hot(gid);
        if (!gh || !gh->sceneNode.isValid()) {
            continue;
        }
        const WorkspaceId activeWs = (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput && gh->output.isValid())
            ? activeWorkspaceForOutput(gh->output)
            : m_activeWorkspace;
        const bool visible =
            gh->active && (gh->sticky || !activeWs.isValid() || !gh->workspace.isValid() || gh->workspace == activeWs);
        m_scene.setEnabled(gh->sceneNode, visible);
    }
}

std::uint64_t Compositor::startMotionTrack(OutputId outputId, MotionEventKind kind, std::uint32_t durationMs,
                                           ViewId viewId) noexcept
{
    if (!m_motionHooks.onStartTrack) {
        return 0;
    }
    OutputId oid = outputId;
    if (!oid.isValid() && !m_outputs.empty()) {
        oid = m_outputs.ids().front();
    }
    if (m_motionHooks.onTickOutputClock && oid.isValid()) {
        double refreshHz = 60.0;
        if (const OutputHot* const oh = m_outputs.hot(oid); oh && oh->refreshMilliHz > 0) {
            refreshHz = static_cast<double>(oh->refreshMilliHz) / 1000.0;
        }
        m_motionHooks.onTickOutputClock(m_motionHooks.userData, oid, currentMonotonicNs(), refreshHz);
    }
    return m_motionHooks.onStartTrack(m_motionHooks.userData, oid, kind, durationMs, viewId);
}

std::uint64_t Compositor::startMotionValueTrack(OutputId outputId, MotionEventKind kind, std::uint32_t durationMs,
                                                double fromValue, double toValue, ViewId viewId) noexcept
{
    if (!m_motionHooks.onStartValueTrack) {
        return 0;
    }
    OutputId oid = outputId;
    if (!oid.isValid() && !m_outputs.empty()) {
        oid = m_outputs.ids().front();
    }
    if (m_motionHooks.onTickOutputClock && oid.isValid()) {
        double refreshHz = 60.0;
        if (const OutputHot* const oh = m_outputs.hot(oid); oh && oh->refreshMilliHz > 0) {
            refreshHz = static_cast<double>(oh->refreshMilliHz) / 1000.0;
        }
        m_motionHooks.onTickOutputClock(m_motionHooks.userData, oid, currentMonotonicNs(), refreshHz);
    }
    return m_motionHooks.onStartValueTrack(m_motionHooks.userData, oid, kind, durationMs, fromValue, toValue, viewId);
}

void Compositor::resetWorkspaceCubeTracks() noexcept
{
    destroyMotionTrack(m_workspaceStream.cubeYawTrackId);
    destroyMotionTrack(m_workspaceStream.cubePitchTrackId);
    m_workspaceStream.cubeYawAnimating = false;
    m_workspaceStream.cubePitchAnimating = false;
}

void Compositor::animateCubeAnglesTo(float targetYawDeg, float targetPitchDeg) noexcept
{
    const float maxPitch = (m_workspaceStream.mode == WorkspaceStreamMode::Overview3D) ? 20.0f : 45.0f;
    const float clampedPitch = std::clamp(std::isfinite(targetPitchDeg) ? targetPitchDeg : 0.0f, -maxPitch, maxPitch);
    const float cleanYaw = std::isfinite(targetYawDeg) ? targetYawDeg : m_workspaceStream.cubeYawDeg;

    m_workspaceStream.cubeTargetYawDeg = cleanYaw;
    m_workspaceStream.cubeTargetPitchDeg = clampedPitch;

    if (!m_effectsConfig.animationsEnabled) {
        m_workspaceStream.cubeYawDeg = cleanYaw;
        m_workspaceStream.cubePitchDeg = clampedPitch;
        resetWorkspaceCubeTracks();
        damageAllOutputs();
        return;
    }

    const std::uint32_t baseDurMs = (m_effectsConfig.workspaceSwitchMs > 0) ? m_effectsConfig.workspaceSwitchMs : 250u;
    const std::uint32_t durMs =
        m_accessibility.reducedMotion ? std::min<std::uint32_t>(baseDurMs, kReducedMotionFadeMs) : baseDurMs;
    const std::uint64_t nowNs = currentMonotonicNs();
    const std::uint64_t durNs = static_cast<std::uint64_t>(durMs) * 1'000'000ULL;

    auto startOrRetargetAxis = [&](float& curVal, float& startVal, float targetVal, std::uint64_t& trackId,
                                   std::uint64_t& startNs, std::uint64_t& axisDurNs, bool& animating) noexcept {
        if (std::abs(targetVal - curVal) <= 1e-3f && !animating) {
            curVal = targetVal;
            destroyMotionTrack(trackId);
            animating = false;
            return;
        }
        if (m_motionHooks.onStartValueTrack) {
            if (trackId != 0 && m_motionHooks.onRetargetTrack
                && m_motionHooks.onRetargetTrack(m_motionHooks.userData, trackId, static_cast<double>(targetVal))) {
                animating = true;
                return;
            }
            destroyMotionTrack(trackId);
            trackId = startMotionValueTrack(OutputId{}, MotionEventKind::WorkspaceCube, durMs,
                                            static_cast<double>(curVal), static_cast<double>(targetVal));
            if (trackId != 0) {
                animating = true;
                return;
            }
            curVal = targetVal;
            animating = false;
            return;
        }
        if (durMs == 0) {
            curVal = targetVal;
            animating = false;
            return;
        }
        startVal = curVal;
        startNs = nowNs;
        axisDurNs = durNs;
        animating = true;
    };

    startOrRetargetAxis(m_workspaceStream.cubeYawDeg, m_workspaceStream.cubeStartYawDeg, cleanYaw,
                        m_workspaceStream.cubeYawTrackId, m_workspaceStream.cubeYawStartNs,
                        m_workspaceStream.cubeYawDurationNs, m_workspaceStream.cubeYawAnimating);
    startOrRetargetAxis(m_workspaceStream.cubePitchDeg, m_workspaceStream.cubeStartPitchDeg, clampedPitch,
                        m_workspaceStream.cubePitchTrackId, m_workspaceStream.cubePitchStartNs,
                        m_workspaceStream.cubePitchDurationNs, m_workspaceStream.cubePitchAnimating);
    damageAllOutputs();
}

void Compositor::destroyMotionTrack(std::uint64_t& trackId) noexcept
{
    if (trackId != 0 && m_motionHooks.onDestroyTrack) {
        m_motionHooks.onDestroyTrack(m_motionHooks.userData, trackId);
    }
    trackId = 0;
}

bool Compositor::stepMotionTrack(std::uint64_t trackId, float& outProgress, bool& outActive) noexcept
{
    if (trackId == 0 || !m_motionHooks.onStepTrack) {
        return false;
    }
    return m_motionHooks.onStepTrack(m_motionHooks.userData, trackId, &outProgress, &outActive);
}

void Compositor::advanceOverview(std::uint64_t nowNs)
{
    if (m_workspaceStream.mode != WorkspaceStreamMode::Overview) {
        return;
    }
    tickMotionClocks(nowNs);
    stepOverview(nowNs);
    m_overviewStepped = true;
}

void Compositor::stepOverview(std::uint64_t nowNs)
{
    stepOverviewScrolls(nowNs);
    if (m_workspaceStream.mode != WorkspaceStreamMode::Overview) {
        return;
    }
    if (!m_workspaceStream.overviewAnimating) {
        // A window can open, close or change its place below a pointer that does not move. A gesture and a drag ask at
        // their end.
        if (!m_workspaceStream.overviewInteractive && !m_overviewDrag.active) {
            refreshOverviewHover();
        }
        return;
    }
    float evalProgress = m_workspaceStream.overviewProgress;
    bool evalActive = false;
    const bool running = stepMotionTrack(m_workspaceStream.motionTrackId, evalProgress, evalActive)
        ? m_workspaceStream.applyOverviewProgress(evalProgress, evalActive)
        : m_workspaceStream.stepOverview(nowNs);
    if (!running) {
        destroyMotionTrack(m_workspaceStream.motionTrackId);
        if (!m_workspaceStream.overviewActive) {
            updatePointerAfterOverview();
        } else {
            // The large workspace covered the column until now, and a drag that ended during the zoom asked no overlay.
            refreshPointerOverOverlay();
            refreshOverviewHover();
        }
    }
    damageAllOutputs();
}

void Compositor::tickMotionClocks(std::uint64_t nowNs) noexcept
{
    if (!m_motionHooks.onTickOutputClock) {
        return;
    }
    if (m_outputs.empty()) {
        m_motionHooks.onTickOutputClock(m_motionHooks.userData, OutputId{}, nowNs, 60.0);
        return;
    }
    for (const OutputId oid : m_outputs.ids()) {
        const OutputHot* const oh = m_outputs.hot(oid);
        const double refreshHz =
            (oh && oh->refreshMilliHz > 0) ? (static_cast<double>(oh->refreshMilliHz) / 1000.0) : 60.0;
        m_motionHooks.onTickOutputClock(m_motionHooks.userData, oid, nowNs, refreshHz);
    }
}

bool Compositor::advanceEffects(std::uint64_t nowNs)
{
    PHOSPHOR_ZONE_SCOPED_N("Compositor::advanceEffects");
    tickMotionClocks(nowNs);
    advanceInputTimers(nowNs);
    settleStripPlaces();
    if (m_motionHooks.onAdvanceStripAnimations) {
        m_motionHooks.onAdvanceStripAnimations(m_motionHooks.userData, nowNs);
    }

    // 1. 2D view transformers (open / minimize / unminimize, z = 1).
    for (auto it = m_transform2Ds.begin(); it != m_transform2Ds.end();) {
        const ViewHot* const vh = m_views.hot(it->view);
        if (!vh || !vh->viewRootNode.isValid()) {
            const ViewId deadView = it->view;
            destroyMotionTrack(it->motionTrackId);
            it = m_transform2Ds.erase(it);
            syncBuiltInViewTransformers(deadView);
            continue;
        }
        const RectI prevBounds = shownViewBounds(it->view);
        float evalProgress = 0.0f;
        bool evalActive = false;
        const bool running = stepMotionTrack(it->motionTrackId, evalProgress, evalActive)
            ? it->applyProgress(evalProgress, evalActive)
            : it->step(nowNs);
        const RectI curBounds = shownViewBounds(it->view);
        m_scene.setOpacity(vh->viewRootNode, std::clamp(it->curOpacity * vh->opacity, 0.0f, 1.0f));
        if (!prevBounds.isEmpty()) {
            damageGlobalRect(prevBounds);
        }
        if (!curBounds.isEmpty()) {
            damageGlobalRect(curBounds);
        }
        if (!running) {
            const ViewId finishedView = it->view;
            const TransformAnimationKind finishedKind = it->kind;
            destroyMotionTrack(it->motionTrackId);
            m_scene.setOpacity(vh->viewRootNode, vh->opacity);
            it = m_transform2Ds.erase(it);
            syncBuiltInViewTransformers(finishedView);
            if (finishedKind == TransformAnimationKind::Minimize) {
                syncViewVisibility(finishedView);
            }
        } else {
            ++it;
        }
    }

    // 1b. Detached snapshot ghosts (close / minimize legs decoupled from ViewId lifetime).
    std::vector<GhostId> finishedGhosts;
    for (const GhostId gid : m_ghosts.ids()) {
        GhostHot* const gh = m_ghosts.hot(gid);
        if (!gh) {
            continue;
        }
        const RectI prevBounds = gh->transformedBounds();
        float evalProgress = 0.0f;
        bool evalActive = false;
        const bool running = stepMotionTrack(gh->motionTrackId, evalProgress, evalActive)
            ? gh->applyProgress(evalProgress, evalActive)
            : gh->step(nowNs);
        const RectI curBounds = gh->transformedBounds();
        if (gh->sceneNode.isValid()) {
            m_scene.setOpacity(gh->sceneNode, gh->curOpacity);
        }
        if (!prevBounds.isEmpty()) {
            damageGlobalRect(prevBounds);
        }
        if (!curBounds.isEmpty()) {
            damageGlobalRect(curBounds);
        }
        if (!running) {
            finishedGhosts.push_back(gid);
        }
    }
    for (const GhostId gid : finishedGhosts) {
        destroyGhost(gid);
    }

    // 2. Animated layout crossfades (stretched snapshot + fade, never during drag).
    for (auto it = m_layoutCrossfades.begin(); it != m_layoutCrossfades.end();) {
        ViewHot* const vh = m_views.hot(it->view);
        if (!vh || !vh->viewRootNode.isValid()) {
            destroyMotionTrack(it->motionTrackId);
            destroyMotionTrack(it->glideClock.trackId);
            if (it->snapshotTextureId != 0 && m_snapshotHooks.onReleaseSnapshot) {
                m_snapshotHooks.onReleaseSnapshot(m_snapshotHooks.userData, it->snapshotTextureId);
            }
            it = m_layoutCrossfades.erase(it);
            continue;
        }
        damageLayoutCrossfade(*it);
        if (!it->pathDone) {
            float evalProgress = 0.0f;
            bool evalActive = false;
            it->pathDone = stepMotionTrack(it->motionTrackId, evalProgress, evalActive)
                ? !it->applyProgress(evalProgress, evalActive)
                : !it->step(nowNs);
        }
        if (it->gliding) {
            stepMorphGlide(*it, nowNs);
        }
        followMorphTarget(*it, *vh);
        const bool running = !it->pathDone || it->gliding;
        it->active = running;
        it->advanceShare(committedFrameSize(*vh));
        if (vh->croppedLateClient) {
            it->cropsSnapshot = true;
            // The content stretches with the shown frame, so the clip at that frame moves over the content.
            setViewContentClipped(*vh, true);
        }
        const RectI curRect = it->interpolatedCanvasRect();
        damageLayoutCrossfade(*it);

        if (running) {
            if (vh->snapshotNode.isValid() && it->snapshotTextureId != 0) {
                const RectI localSnap{curRect.x - vh->geometry.x, curRect.y - vh->geometry.y, curRect.width,
                                      curRect.height};
                m_scene.setGeometry(vh->snapshotNode, localSnap);
                m_scene.setOpacity(vh->snapshotNode, 1.0f - it->progress);
                m_scene.setEnabled(vh->snapshotNode, true);
            }
            ++it;
        } else {
            if (vh->snapshotNode.isValid()) {
                m_scene.setEnabled(vh->snapshotNode, false);
                m_scene.setExternalTextureId(vh->snapshotNode, 0);
            }
            if (it->snapshotTextureId != 0 && m_snapshotHooks.onReleaseSnapshot) {
                m_snapshotHooks.onReleaseSnapshot(m_snapshotHooks.userData, it->snapshotTextureId);
            }
            destroyMotionTrack(it->motionTrackId);
            destroyMotionTrack(it->glideClock.trackId);
            const ViewId finishedView = it->view;
            it = m_layoutCrossfades.erase(it);
            syncDrawnElsewhere(finishedView);
        }
    }

    // 3. Wobbly 4x4 spring-mass meshes (z = 500).
    for (std::size_t i = 0; i < m_wobblyMeshes.size();) {
        WobblyMesh& mesh = m_wobblyMeshes[i];
        damageGlobalRect(mesh.boundingBox());
        damageGlobalRect(mesh.shownBounds);
        damageGlobalRect(std::exchange(mesh.staleBounds, {}));
        // A morph, a layout or a commit moves the window without a wobble.
        if (const RectI rect = wobblyMeshRect(mesh.view); !rect.isEmpty() && rect != mesh.targetGeometry) {
            mesh.rebase(rect);
        }
        if (!m_views.alive(mesh.view) || !mesh.step(nowNs)) {
            const ViewId finishedView = mesh.view;
            removeWobblyMesh(finishedView);
            continue;
        }
        if (mesh.shaderOutputs != 0) {
            // An output that the window left, or that is gone, gives no new report.
            std::uint64_t reached = 0;
            for (const OutputId id : m_outputs.ids()) {
                const OutputHot* const oh = m_outputs.hot(id);
                if (oh && oh->enabled && oh->bitIndex < 64 && oh->logicalGeometry.intersects(mesh.shownBounds)) {
                    reached |= std::uint64_t{1} << oh->bitIndex;
                }
            }
            mesh.mainOutputs &= reached;
            mesh.shaderOutputs &= mesh.mainOutputs != 0 ? mesh.mainOutputs : reached;
        }
        mesh.shownBounds = warpedWindowBounds(*this, mesh);
        damageGlobalRect(mesh.shownBounds);
        ++i;
    }

    // 3b. Held interactive move states (window.movement.move: wobble / phosphor-vortex).
    for (auto it = m_heldMoves.begin(); it != m_heldMoves.end();) {
        if (!m_views.alive(it->view)) {
            it = m_heldMoves.erase(it);
            continue;
        }
        const WobblyMesh* const mesh = activeWobblyForView(it->view);
        if (mesh) {
            it->syncMeshDeflections(*mesh);
        }
        const bool running = it->step(nowNs, mesh != nullptr);
        if (const ViewHot* const vh = m_views.hot(it->view)) {
            const OutputId oid =
                vh->output.isValid() ? vh->output : (m_outputs.empty() ? OutputId{} : m_outputs.ids().front());
            if (const OutputHot* const oh = m_outputs.hot(oid)) {
                damageGlobalRect(oh->logicalGeometry);
            } else {
                damageGlobalRect(vh->geometry);
            }
        }
        if (!running) {
            it = m_heldMoves.erase(it);
        } else {
            ++it;
        }
    }

    // 3c. Scrolling tab-switch transitions (scrolling.tabSwitch).
    for (auto it = m_tabSwitches.begin(); it != m_tabSwitches.end();) {
        const ViewHot* const vh = m_views.hot(it->incomingView);
        if (!vh || !vh->mapped) {
            destroyMotionTrack(it->motionTrackId);
            if (it->oldSnapshotTextureId != 0 && m_snapshotHooks.onReleaseSnapshot) {
                m_snapshotHooks.onReleaseSnapshot(m_snapshotHooks.userData, it->oldSnapshotTextureId);
            }
            it = m_tabSwitches.erase(it);
            continue;
        }
        float evalProgress = 0.0f;
        bool evalActive = false;
        const bool running = stepMotionTrack(it->motionTrackId, evalProgress, evalActive)
            ? it->applyProgress(evalProgress, evalActive)
            : it->step(nowNs);
        damageGlobalRect(viewDamageBounds(it->incomingView, vh->geometry)
                             .united(vh->ssdBounds)
                             .united(it->oldCanvasFor(vh->geometry).roundedOut()));
        if (!running) {
            destroyMotionTrack(it->motionTrackId);
            if (it->oldSnapshotTextureId != 0 && m_snapshotHooks.onReleaseSnapshot) {
                m_snapshotHooks.onReleaseSnapshot(m_snapshotHooks.userData, it->oldSnapshotTextureId);
            }
            it = m_tabSwitches.erase(it);
        } else {
            ++it;
        }
    }

    // 4. Workspace switch slide stream, 3D cube/overview springs & desktop peek transition.
    if (!std::exchange(m_overviewStepped, false)) {
        stepOverview(nowNs);
    }
    if (m_workspaceStream.mode == WorkspaceStreamMode::SwitchSlide) {
        const OutputId slideOut = m_workspaceStream.slideOutput;
        float evalProgress = 0.0f;
        bool evalActive = false;
        const bool running = stepMotionTrack(m_workspaceStream.motionTrackId, evalProgress, evalActive)
            ? m_workspaceStream.applyProgress(evalProgress, evalActive)
            : m_workspaceStream.step(nowNs);
        if (!running) {
            destroyMotionTrack(m_workspaceStream.motionTrackId);
            m_workspaceStream.slideOutput = {};
            // The slide kept the workspace that it left.
            settleWorkspaces();
        }
        if (slideOut.isValid()) {
            damageSingleOutput(slideOut);
        } else {
            damageAllOutputs();
        }
    } else if (m_workspaceStream.mode == WorkspaceStreamMode::Cube
               || m_workspaceStream.mode == WorkspaceStreamMode::Overview3D) {
        auto stepCubeAxis = [&](float& curVal, float startVal, float targetVal, std::uint64_t& trackId,
                                std::uint64_t startNs, std::uint64_t durNs, bool& animating) noexcept -> bool {
            if (!animating) {
                return false;
            }
            float evalVal = curVal;
            bool evalActive = false;
            if (stepMotionTrack(trackId, evalVal, evalActive)) {
                curVal = std::isfinite(evalVal) ? evalVal : targetVal;
                if (!evalActive) {
                    curVal = targetVal;
                    animating = false;
                    destroyMotionTrack(trackId);
                }
                return true;
            }
            if (durNs == 0 || (nowNs >= startNs && (nowNs - startNs) >= durNs)) {
                curVal = targetVal;
                animating = false;
                return true;
            }
            const float rawT = (nowNs > startNs)
                ? static_cast<float>(static_cast<double>(nowNs - startNs) / static_cast<double>(durNs))
                : 0.0f;
            const float inv = 1.0f - std::clamp(rawT, 0.0f, 1.0f);
            const float eased = 1.0f - inv * inv * inv;
            curVal = startVal + (targetVal - startVal) * eased;
            return true;
        };
        const bool yawStepped = stepCubeAxis(m_workspaceStream.cubeYawDeg, m_workspaceStream.cubeStartYawDeg,
                                             m_workspaceStream.cubeTargetYawDeg, m_workspaceStream.cubeYawTrackId,
                                             m_workspaceStream.cubeYawStartNs, m_workspaceStream.cubeYawDurationNs,
                                             m_workspaceStream.cubeYawAnimating);
        const bool pitchStepped = stepCubeAxis(
            m_workspaceStream.cubePitchDeg, m_workspaceStream.cubeStartPitchDeg, m_workspaceStream.cubeTargetPitchDeg,
            m_workspaceStream.cubePitchTrackId, m_workspaceStream.cubePitchStartNs,
            m_workspaceStream.cubePitchDurationNs, m_workspaceStream.cubePitchAnimating);
        if (yawStepped || pitchStepped) {
            damageAllOutputs();
        }
    }
    if (m_desktopPeek.active) {
        float evalProgress = 0.0f;
        bool evalActive = false;
        const bool running = stepMotionTrack(m_desktopPeek.motionTrackId, evalProgress, evalActive)
            ? m_desktopPeek.applyProgress(evalProgress, evalActive)
            : m_desktopPeek.step(nowNs);
        if (!running) {
            destroyMotionTrack(m_desktopPeek.motionTrackId);
        }
        damageAllOutputs();
    }

    // 5. Continuous focus tint & inactive-window dim fade on mapped views.
    const std::uint32_t effectiveFadeMs = effectiveFocusFadeMs();
    const std::uint64_t fadeDurNs =
        static_cast<std::uint64_t>(std::max<std::uint32_t>(1u, effectiveFadeMs)) * 1'000'000ULL;
    for (const ViewId vid : m_views.ids()) {
        ViewHot* const vh = m_views.hot(vid);
        if (!vh || !vh->focusFadeActive) {
            continue;
        }
        const float prevFade = vh->focusFade;
        if (!m_effectsConfig.animationsEnabled || effectiveFadeMs == 0
            || (nowNs >= vh->focusFadeStartNs && (nowNs - vh->focusFadeStartNs) >= fadeDurNs)) {
            vh->focusFade = vh->focusFadeTarget;
            vh->focusFadeActive = false;
        } else {
            const float rawT = (nowNs > vh->focusFadeStartNs)
                ? static_cast<float>(static_cast<double>(nowNs - vh->focusFadeStartNs) / static_cast<double>(fadeDurNs))
                : 0.0f;
            const float eased = 1.0f - (1.0f - rawT) * (1.0f - rawT);
            vh->focusFade = vh->focusFadeStart + (vh->focusFadeTarget - vh->focusFadeStart) * eased;
        }
        if (std::abs(vh->focusFade - prevFade) > 1e-4f || !vh->focusFadeActive) {
            ++vh->titlebarCacheRevision;
            syncViewDecorations(vid);
            syncViewInactiveDim(vid);
        }
    }

    return hasActiveEffects();
}

void Compositor::startViewTransform2D(ViewId viewId, float fromScaleX, float fromScaleY, float fromOpacity,
                                      std::uint32_t durationMs)
{
    if (!m_effectsConfig.animationsEnabled || durationMs == 0 || !m_views.alive(viewId)) {
        return;
    }
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || vh->animationsExcluded) {
        return;
    }
    for (Transform2DState& s : m_transform2Ds) {
        if (s.view == viewId) {
            destroyMotionTrack(s.motionTrackId);
        }
    }
    m_transform2Ds.erase(std::remove_if(m_transform2Ds.begin(), m_transform2Ds.end(),
                                        [viewId](const Transform2DState& s) {
                                            return s.view == viewId;
                                        }),
                         m_transform2Ds.end());

    const std::uint32_t effDurMs =
        m_accessibility.reducedMotion ? std::min<std::uint32_t>(durationMs, kReducedMotionFadeMs) : durationMs;
    Transform2DState tr;
    tr.view = viewId;
    tr.motionTrackId = startMotionTrack(vh->output, MotionEventKind::WindowOpen, effDurMs, viewId);
    tr.fromScaleX = m_accessibility.reducedMotion ? 1.0f : fromScaleX;
    tr.fromScaleY = m_accessibility.reducedMotion ? 1.0f : fromScaleY;
    tr.toScaleX = 1.0f;
    tr.toScaleY = 1.0f;
    tr.fromOpacity = std::clamp(fromOpacity, 0.0f, 1.0f);
    tr.toOpacity = 1.0f;
    tr.curScaleX = tr.fromScaleX;
    tr.curScaleY = tr.fromScaleY;
    tr.curOpacity = tr.fromOpacity;
    tr.legSeed = nextLegSeed();
    tr.startTimeNs = currentMonotonicNs();
    tr.durationNs = static_cast<std::uint64_t>(effDurMs) * 1'000'000ULL;
    tr.active = true;
    m_transform2Ds.push_back(tr);
    syncBuiltInViewTransformers(viewId);

    m_scene.setOpacity(vh->viewRootNode, std::clamp(tr.curOpacity * vh->opacity, 0.0f, 1.0f));
}

void Compositor::startViewFocusAnimation(ViewId viewId, std::uint32_t durationMs)
{
    const std::uint32_t effDuration = durationMs > 0 ? durationMs : m_effectsConfig.windowAnimMs;
    if (!m_effectsConfig.animationsEnabled || effDuration == 0 || m_accessibility.reducedMotion
        || !m_views.alive(viewId)) {
        return;
    }
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || vh->animationsExcluded) {
        return;
    }
    // Never interrupt an active open or minimize appearance leg with a focus reveal.
    for (const Transform2DState& s : m_transform2Ds) {
        if (s.view == viewId && s.active && s.kind != TransformAnimationKind::Focus) {
            return;
        }
    }
    for (Transform2DState& s : m_transform2Ds) {
        if (s.view == viewId && s.kind == TransformAnimationKind::Focus) {
            destroyMotionTrack(s.motionTrackId);
        }
    }
    m_transform2Ds.erase(std::remove_if(m_transform2Ds.begin(), m_transform2Ds.end(),
                                        [viewId](const Transform2DState& s) {
                                            return s.view == viewId && s.kind == TransformAnimationKind::Focus;
                                        }),
                         m_transform2Ds.end());

    Transform2DState tr;
    tr.view = viewId;
    tr.kind = TransformAnimationKind::Focus;
    tr.motionTrackId = startMotionTrack(vh->output, MotionEventKind::WindowFocus, effDuration, viewId);
    tr.fromScaleX = 1.0f;
    tr.fromScaleY = 1.0f;
    tr.toScaleX = 1.0f;
    tr.toScaleY = 1.0f;
    tr.fromOpacity = 1.0f;
    tr.toOpacity = 1.0f;
    tr.curScaleX = 1.0f;
    tr.curScaleY = 1.0f;
    tr.curOpacity = 1.0f;
    tr.legSeed = nextLegSeed();
    tr.startTimeNs = currentMonotonicNs();
    tr.durationNs = static_cast<std::uint64_t>(effDuration) * 1'000'000ULL;
    tr.active = true;
    m_transform2Ds.push_back(tr);
    syncBuiltInViewTransformers(viewId);
    if (vh) {
        damageGlobalRect(viewDamageBounds(viewId, vh->geometry).united(vh->ssdBounds));
    }
}

void Compositor::startLayoutCrossfadeIfEligible(ViewId viewId, const RectI& oldGeom, const RectI& newGeom,
                                                const std::array<std::int32_t, 2>& shownBy)
{
    startGeometryMorph(viewId, oldGeom, newGeom, LayoutCrossfadeKind::LayoutSwitch, shownBy);
}

void Compositor::startGeometryMorph(ViewId viewId, const RectI& oldGeom, const RectI& newGeom, LayoutCrossfadeKind kind,
                                    const std::optional<std::array<std::int32_t, 2>>& shownBy)
{
    if (!m_effectsConfig.animationsEnabled || m_effectsConfig.layoutTransitionMs == 0) {
        return;
    }
    // Never run a geometry morph during an interactive drag or edge-drag resize (workspace#6 item 12).
    if (m_interactiveGrab.kind != InteractiveGrabKind::None && m_interactiveGrab.view == viewId) {
        return;
    }
    if (oldGeom.isEmpty() || newGeom.isEmpty() || oldGeom == newGeom) {
        return;
    }
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->mapped || vh->shaded || !vh->viewRootNode.isValid() || vh->interactiveResizing
        || vh->interactiveMoving || vh->animationsExcluded) {
        return;
    }

    const auto runs = std::ranges::find(m_layoutCrossfades, viewId, &LayoutCrossfadeState::view);
    const LayoutCrossfadeState* const running = runs == m_layoutCrossfades.end() ? nullptr : &*runs;
    if (running && !running->pathDone) {
        // Only the pack knows where it draws in the middle of a path. The path stays, and its end glides to the new
        // place. See followMorphTarget().
        return;
    }
    // At the end of its path, each pack draws the window where the path ends. A new morph departs from there.
    std::optional<LayoutCrossfadeState> replaced = running ? std::optional(*running) : std::nullopt;
    // A window that the layout keeps out of view departs from its place in the strip, or goes there.
    const auto parkedAt = [&](const RectI& geometry) {
        return parkedOffset(viewId, vh->output, contentToFrameGeometry(viewId, geometry))
            .value_or(std::array<std::int32_t, 2>{});
    };
    const std::array<std::int32_t, 2> parkedAfter = parkedAt(newGeom);
    RectI departure;
    if (replaced) {
        replaced->parkBy(parkedAfter);
        departure = replaced->interpolatedRect();
    } else {
        std::array<std::int32_t, 2> shown;
        if (shownBy) {
            shown = *shownBy;
        } else {
            const std::array<std::int32_t, 2> parkedBefore = parkedAt(oldGeom);
            shown = {-parkedBefore[0], -parkedBefore[1]};
        }
        departure = oldGeom.translated(parkedAfter[0] + shown[0], parkedAfter[1] + shown[1]);
    }
    // The crop shows this part of the content now. The snapshot has to hold the same part.
    const RectI cropShown = contentClip(*vh);
    // Without a pack, the decoration goes around the mix of the two pictures. A pack gets each picture with its own.
    const bool isForPack =
        m_snapshotHooks.packDrawsMorph && m_snapshotHooks.packDrawsMorph(m_snapshotHooks.userData, viewId, kind);
    SnapshotCaptureResult cap;
    float oldOpacity = 1.0f;
    // The title bar and the border keep their size while the content of a late client is stretched. The new morph
    // starts from that look, and only the running morph knows it.
    bool isCaptured = replaced && isForPack
        && captureForAnimation(viewId,
                               SnapshotCaptureFlags::Immediate | SnapshotCaptureFlags::IncludeDecorations
                                   | SnapshotCaptureFlags::InMorph,
                               cap, oldOpacity);
    cancelLayoutCrossfade(viewId);
    const SurfaceHot* const cropped = vh->croppedLateClient ? m_surfaces.hot(vh->surface) : nullptr;
    if (cropped) {
        const RectI wg = viewWindowGeometry(*vh);
        m_scene.setClipChildrenRect(cropped->containerNode, cropShown.translated(wg.x, wg.y));
    }

    if (!isCaptured) {
        isCaptured =
            captureForAnimation(viewId,
                                isForPack ? SnapshotCaptureFlags::Immediate | SnapshotCaptureFlags::IncludeDecorations
                                          : SnapshotCaptureFlags::Immediate,
                                cap, oldOpacity);
    }
    const std::uint64_t snapTexId = isCaptured ? cap.textureId : 0;
    if (cropped) {
        setViewContentClipped(*vh, true);
    }
    // Skip crossfade when no GPU snapshot is available (for example single-pixel or non-copyable
    // dma-buf surfaces) so the view never blinks invisible while fading in from opacity 0.
    if (snapTexId == 0) {
        return;
    }

    if (!vh->snapshotNode.isValid()) {
        vh->snapshotNode = m_scene.createNode(NodeKind::Snapshot, vh->viewRootNode, "layout-snapshot");
        m_scene.setView(vh->snapshotNode, viewId);
    }
    const RectI decoratedFrame = cap.frameRect.isEmpty() ? oldGeom : cap.frameRect;
    const RectI capFrame = cap.contentRect.isEmpty() ? decoratedFrame : cap.contentRect;
    const RectI capCanvas = cap.canvasRect.isEmpty() ? decoratedFrame : cap.canvasRect;
    LayoutCrossfadeState cf;
    cf.fromRect = departure;
    cf.toRect = newGeom;
    cf.parkedBy = parkedAfter;
    cf.askedWidth = newGeom.width;
    cf.askedHeight = newGeom.height;
    // The content that the client drew is not as large as the captured frame when the client is late. A new morph
    // starts from the content at its own size. A morph that replaces another one keeps the content where that one
    // showed it. When the client drew a new size in between, the content fills the frame.
    const RectI committed = committedFrameSize(*vh);
    const RectI drawn = committed.isEmpty() ? capFrame : committed;
    cf.committedWidth = drawn.width;
    cf.committedHeight = drawn.height;
    if (!replaced) {
        cf.liveShareX = static_cast<double>(drawn.width) / capFrame.width;
        cf.liveShareY = static_cast<double>(drawn.height) / capFrame.height;
    } else {
        const auto [shareX, shareY] = replaced->liveShare(drawn);
        cf.liveShareX = shareX;
        cf.liveShareY = shareY;
    }
    cf.contentWidth = drawn.width;
    cf.contentHeight = drawn.height;
    cf.capturedWidth = drawn.width;
    cf.capturedHeight = drawn.height;
    cf.shownShareX = cf.liveShareX;
    cf.shownShareY = cf.liveShareY;
    // A crop hides the content outside the frame, so what is left of a large content fills the frame.
    if (vh->croppedLateClient) {
        cf.contentWidth = std::min(cf.contentWidth, cropShown.width);
        cf.contentHeight = std::min(cf.contentHeight, cropShown.height);
        cf.cropsSnapshot = true;
        cf.shownShareX = std::min(cf.shownShareX, 1.0);
        cf.shownShareY = std::min(cf.shownShareY, 1.0);
    }
    cf.waitsForClient = drawn.width != newGeom.width || drawn.height != newGeom.height;
    cf.bendShares(0.0f);
    // The view still has its old output here. A morph that replaces another one can still be on the outputs that the
    // first one leaves.
    for (const OutputId id : m_outputs.ids()) {
        const OutputHot* const oh = m_outputs.hot(id);
        if (!oh || oh->bitIndex >= 64) {
            continue;
        }
        const std::uint64_t bit = std::uint64_t{1} << oh->bitIndex;
        const bool stillLeaving =
            replaced && (replaced->leftOutputs & bit) != 0 && oh->logicalGeometry.intersects(departure);
        if (id == vh->output || stillLeaving) {
            cf.leftOutputs |= bit;
        }
    }
    // The snapshot holds its whole canvas (client shadows, server decorations), with the content inside it.
    const auto inset = [](std::int64_t v) noexcept {
        return static_cast<std::int32_t>(std::clamp<std::int64_t>(v, std::numeric_limits<std::int32_t>::min(),
                                                                  std::numeric_limits<std::int32_t>::max()));
    };
    cf.canvasLeft = inset(static_cast<std::int64_t>(capFrame.x) - capCanvas.x);
    cf.canvasTop = inset(static_cast<std::int64_t>(capFrame.y) - capCanvas.y);
    cf.contentScaleX = cap.contentScaleX;
    cf.contentScaleY = cap.contentScaleY;
    cf.canvasRight = inset(capCanvas.right64() - (capFrame.x + std::llround(cf.contentWidth * cf.contentScaleX)));
    cf.canvasBottom = inset(capCanvas.bottom64() - (capFrame.y + std::llround(cf.contentHeight * cf.contentScaleY)));
    if (const ExactRect& exact = cap.canvasExact; !exact.isEmpty()) {
        cf.canvasRest = {capCanvas.x - exact.x, capCanvas.y - exact.y, exact.x + exact.width - capCanvas.right64(),
                         exact.y + exact.height - capCanvas.bottom64()};
    }
    cf.hasOpacity = cap.hasOpacity;
    if (!cap.contentRect.isEmpty()) {
        cf.decorationSide = inset(static_cast<std::int64_t>(capFrame.x) - decoratedFrame.x);
        cf.decorationTop = inset(static_cast<std::int64_t>(capFrame.y) - decoratedFrame.y);
    }
    const RectI canvas = cf.canvasRectFor(departure);
    m_scene.setExternalTextureId(vh->snapshotNode, snapTexId);
    m_scene.setGeometry(vh->snapshotNode,
                        RectI{canvas.x - newGeom.x, canvas.y - newGeom.y, canvas.width, canvas.height});
    m_scene.setOpacity(vh->snapshotNode, 1.0f);
    m_scene.setEnabled(vh->snapshotNode, true);

    cf.view = viewId;
    cf.kind = kind;
    cf.snapshotTextureId = snapTexId;
    cf.snapshotBufferTransform = cap.isComposite ? 0 : cap.bufferTransform;
    cf.snapshotFormatFlags = cap.isComposite ? QuadFormatFlags::None : cap.formatFlags;
    // A copy of the client texture has square corners. A composite has the corners of the window in it.
    const SurfaceHot* const mainSurface = m_surfaces.hot(vh->surface);
    const NodeHot* const content = mainSurface ? m_scene.hot(mainSurface->contentNode) : nullptr;
    if (content && !cap.isComposite) {
        m_scene.setCornerRadii(vh->snapshotNode, content->cornerRadii, content->cornerReach);
    } else {
        m_scene.setCornerRadii(vh->snapshotNode, {0, 0, 0, 0});
    }
    cf.oldWindowOpacity = oldOpacity;
    cf.legSeed = nextLegSeed();
    const MorphClock clock = startMorphClock(kind, viewId, vh->output);
    cf.motionTrackId = clock.trackId;
    cf.startTimeNs = clock.startTimeNs;
    cf.durationNs = clock.durationNs;
    cf.output = vh->output;
    cf.active = true;
    cf.drawnByPack = replaced && replaced->drawnByPack;
    m_layoutCrossfades.push_back(cf);
    syncDrawnElsewhere(viewId);
}

MorphClock Compositor::startMorphClock(LayoutCrossfadeKind kind, ViewId viewId, OutputId output)
{
    MotionEventKind motionKind = MotionEventKind::WindowLayoutSwitch;
    if (kind == LayoutCrossfadeKind::PlaceIn) {
        motionKind = MotionEventKind::WindowPlaceIn;
    } else if (kind == LayoutCrossfadeKind::PlaceOut) {
        motionKind = MotionEventKind::WindowPlaceOut;
    }
    const std::uint32_t durationMs = m_accessibility.reducedMotion
        ? std::min<std::uint32_t>(m_effectsConfig.layoutTransitionMs, kReducedMotionFadeMs)
        : m_effectsConfig.layoutTransitionMs;
    return {.trackId = startMotionTrack(output, motionKind, durationMs, viewId),
            .startTimeNs = currentMonotonicNs(),
            .durationNs = static_cast<std::uint64_t>(durationMs) * 1'000'000ULL};
}

bool Compositor::owesFrameSize(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || vh->pendingGeometry.isEmpty()
        || (vh->pendingGeometry.width == vh->geometry.width && vh->pendingGeometry.height == vh->geometry.height)) {
        return false;
    }
    const XdgToplevelHot* const tl = m_xdgToplevels.hot(vh->toplevel);
    const XdgSurfaceHot* const xdg = tl ? m_xdgSurfaces.hot(tl->xdgSurface) : nullptr;
    if (!xdg) {
        return true;
    }
    // An acknowledged size that the client did not draw is a size that it does not want. A transaction that ended
    // without the client has a serial of its own.
    const auto waitsFor = [xdg](std::uint32_t serial) noexcept {
        return serial != 0 && static_cast<std::int32_t>(xdg->lastAckedSerial - serial) < 0;
    };
    return waitsFor(vh->geometryConfigureSerial) || waitsFor(vh->cropExpectedSerial);
}

void Compositor::stepMorphGlide(LayoutCrossfadeState& cf, std::uint64_t nowNs) noexcept
{
    float progress = 0.0f;
    bool active = false;
    if (!stepMotionTrack(cf.glideClock.trackId, progress, active)) {
        const std::optional<float> eased = cf.glideClock.progressAt(nowNs);
        progress = eased.value_or(1.0f);
        active = eased.has_value();
    }
    cf.applyGlide(progress, active);
}

void Compositor::followMorphTarget(LayoutCrossfadeState& cf, const ViewHot& vh)
{
    if (vh.output != cf.output) {
        if (const OutputHot* const left = m_outputs.hot(cf.output); left && left->bitIndex < 64) {
            cf.leftOutputs |= std::uint64_t{1} << left->bitIndex;
        }
        cf.output = vh.output;
    }
    // A window that waits for a layout is still at its place from before the scroll.
    if (!m_layoutTransactions.entryFor(cf.view)) {
        // The strip of a workspace that does not show has no places. The path then stays where the layout has the
        // window.
        cf.parkBy(parkedOffset(cf.view, vh.output, viewFrameGeometry(cf.view)).value_or(cf.parkedBy));
    }
    RectI target = vh.geometry;
    // A client that still has to answer can commit any size that it had to have before. The window goes on to the size
    // that it has to have now, as long as it moves.
    const bool moves = !cf.pathDone || cf.gliding;
    if (!moves || !owesFrameSize(cf.view)) {
        // At the end of the motion, the window takes the size that it has, also when the client did not answer.
        cf.askedWidth = target.width;
        cf.askedHeight = target.height;
    } else {
        target.width = cf.askedWidth;
        target.height = cf.askedHeight;
    }
    if (!target.isEmpty() && target != cf.toRect) {
        if (cf.followsResize) {
            // What is left of a glide stays, so the window comes nearer to its target with each step.
            cf.toRect = target;
        } else {
            cf.glideTo(target);
            destroyMotionTrack(cf.glideClock.trackId);
            cf.glideClock = startMorphClock(cf.kind, cf.view, vh.output);
        }
    }
}

std::vector<OverviewStripPlace> Compositor::stripPlacesOn(OutputId output) const
{
    std::vector<OverviewStripPlace> places;
    if (m_placementObserver.stripPlaces) {
        m_placementObserver.stripPlaces(m_placementObserver.userData, output, places);
    }
    return places;
}

bool Compositor::isOutOfView(const RectI& frame) const noexcept
{
    return std::ranges::none_of(m_outputs.ids(), [&](OutputId id) {
        const OutputHot* const output = m_outputs.hot(id);
        return output && output->enabled && frame.intersects(output->logicalGeometry);
    });
}

std::optional<std::array<std::int32_t, 2>> Compositor::parkedFrom(std::span<const OverviewStripPlace> places,
                                                                  ViewId viewId, const RectI& frame) noexcept
{
    const auto place = std::ranges::find(places, viewId, &OverviewStripPlace::view);
    if (place == places.end()) {
        return std::nullopt;
    }
    return place->overflows ? std::array<std::int32_t, 2>{} : std::array{frame.x - place->x, frame.y - place->y};
}

std::optional<std::array<std::int32_t, 2>> Compositor::parkedOffset(ViewId viewId, OutputId output,
                                                                    const RectI& frame) const
{
    return isOutOfView(frame) ? parkedFrom(stripPlacesOn(output), viewId, frame)
                              : std::optional(std::array<std::int32_t, 2>{});
}

std::array<std::int32_t, 2> Compositor::stripShift(ViewId viewId, const ViewHot& vh) const noexcept
{
    const std::array<std::int32_t, 2> left = vh.strip.left();
    // The picture shows the strip of the workspace that shows.
    const StripScrollState* const strip =
        isViewOfShownWorkspace(shownTabFor(viewId)) ? activeStripScroll(vh.strip.id) : nullptr;
    const std::array<std::int32_t, 2> offset = strip ? strip->shift() : std::array<std::int32_t, 2>{};
    return {offset[0] + left[0], offset[1] + left[1]};
}

std::optional<std::array<std::int32_t, 2>> Compositor::restShift(ViewId viewId, OutputId output) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !m_layoutTransactions.entryFor(viewId)) {
        return std::nullopt;
    }
    // A window that comes into a strip is at its own place until then.
    if (vh->strip.id.output != output) {
        return std::array<std::int32_t, 2>{};
    }
    const std::array<std::int32_t, 2> left = vh->strip.left();
    return std::array{left[0] - vh->strip.parked[0], left[1] - vh->strip.parked[1]};
}

std::optional<std::array<std::int32_t, 2>> Compositor::waitingShift(ViewId viewId, OutputId output) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    std::optional<std::array<std::int32_t, 2>> shift = restShift(viewId, output);
    if (shift && vh->strip.id.output == output) {
        const std::array<std::int32_t, 2> moving = stripShift(viewId, *vh);
        const std::array<std::int32_t, 2> left = vh->strip.left();
        (*shift)[0] += moving[0] - left[0];
        (*shift)[1] += moving[1] - left[1];
    }
    return shift;
}

void Compositor::appendWindowAtRest(const OutputHot& oh, double scale, ViewId viewId,
                                    std::pmr::vector<DrawListEntry>& scratch, OffscreenPassPlan& pass) const
{
    const auto [x, y] = restShift(viewId, pass.output).value_or(std::array<std::int32_t, 2>{});
    if (x != 0 || y != 0) {
        pass.stripShifts.push_back({.view = viewId, .x = x, .y = y});
    }
    appendWindowDraws(oh, scale, *m_views.hot(viewId), x, y, scratch, drawListsOf(pass), WindowPicture::MovingDesktop);
}

void Compositor::scrollStrip(const StripId& strip, std::int32_t x, std::int32_t y)
{
    for (const ViewId viewId : m_stackingOrder) {
        ViewHot* const vh = m_views.hot(viewId);
        // A workspace that does not show has a strip of its own.
        if (vh && vh->strip.id == strip && isViewOfShownWorkspace(shownTabFor(viewId))) {
            vh->strip.scrolled[0] += x;
            vh->strip.scrolled[1] += y;
        }
    }
    noteStripChange(strip.output);
}

void Compositor::noteStripChange(OutputId output)
{
    const std::vector<OutputId> changed = output.isValid() ? std::vector{output} : m_outputs.ids();
    for (const OutputId id : changed) {
        if (!std::ranges::contains(m_changedStrips, id)) {
            m_changedStrips.push_back(id);
        }
    }
}

void Compositor::refreshStripPlaces(std::span<const LayoutTransactionTarget> next)
{
    for (const OutputId output : std::exchange(m_changedStrips, {})) {
        const OutputHot* const oh = m_outputs.hot(output);
        if (!oh) {
            continue;
        }
        for (const OverviewStripPlace& place : stripPlacesOn(output)) {
            const ViewHot* const vh = m_views.hot(place.view);
            if (!vh || vh->floating || vh->interactiveMoving || vh->output != output) {
                continue;
            }
            const StripId strip{.output = output, .part = place.part};
            const RectI frame = viewFrameGeometry(place.view);
            StripPlace record = vh->strip;
            const auto target = std::ranges::find_if(next, [&](const LayoutTransactionTarget& candidate) {
                return shownTabFor(candidate.view) == place.view;
            });
            const bool waits = m_layoutTransactions.entryFor(place.view);
            const bool startsToWait =
                target != next.end() && record.id == strip && activeStripScroll(strip) && isOutOfView(frame);
            if (waits || startsToWait) {
                if (record.id != strip) {
                    continue;
                }
                // A window that the picture shows must not jump. One that stays out of view must not come in over the
                // others at its new place. The end of the wait brings these records up to date.
                const std::array<std::int32_t, 2> by = stripShift(place.view, *vh);
                const RectI shown = frame.translated(by[0] - record.parked[0], by[1] - record.parked[1]);
                const RectI area = place.area.isEmpty() ? oh->logicalGeometry : place.area;
                if (shown.intersects(area)
                    || isOutOfView(target != next.end() ? target->targetGeometry : vh->pendingGeometry)) {
                    continue;
                }
            } else if (record.id != strip) {
                // A move that the user cancels gives the tile its place back. A window that comes into the strip is
                // still at a place of its own.
                if (!isOutOfView(frame) && (frame.x != place.x || frame.y != place.y)) {
                    continue;
                }
                record = record.after(strip, record.scrolled);
            }
            record.parked = {};
            if (isOutOfView(frame) && !place.overflows) {
                // The place has the whole scroll of the strip, and the geometry does not have the part that is left.
                const std::array<std::int32_t, 2> left = record.left();
                record.parked = {frame.x - place.x + left[0], frame.y - place.y + left[1]};
            }
            if (record != vh->strip) {
                setStripPlace(place.view, record);
            }
        }
    }
}

void Compositor::setStripPlace(ViewId viewId, const StripPlace& place)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return;
    }
    const std::array<std::int32_t, 2> before = stripShift(viewId, *vh);
    vh->strip = place;
    const std::array<std::int32_t, 2> after = stripShift(viewId, *vh);
    const auto morph = std::ranges::find(m_layoutCrossfades, viewId, &LayoutCrossfadeState::view);
    if (morph != m_layoutCrossfades.end()) {
        morph->moveBy(before[0] - after[0], before[1] - after[1]);
    }
}

void Compositor::takeStripPlace(const LayoutTransactionEntry& entry)
{
    if (const ViewHot* const vh = m_views.hot(entry.view)) {
        StripPlace place = vh->strip.after(entry.strip, entry.scrolled);
        place.parked = entry.parked;
        setStripPlace(entry.view, place);
    }
}

void Compositor::settleStripPlaces()
{
    for (const ViewId viewId : m_stackingOrder) {
        const ViewHot* const vh = m_views.hot(viewId);
        if (!vh || !vh->strip.id.output.isValid()
            || (!vh->floating && vh->strip.left() == std::array<std::int32_t, 2>{})
            || m_layoutTransactions.entryFor(viewId)) {
            continue;
        }
        noteStripChange(vh->strip.id.output);
        setStripPlace(viewId, vh->strip.after(vh->floating ? StripId{} : vh->strip.id, vh->strip.scrolled));
    }
    refreshStripPlaces();
}

void Compositor::setMorphTargetSize(ViewId viewId, const RectI& target, bool followsResize) noexcept
{
    for (LayoutCrossfadeState& cf : m_layoutCrossfades) {
        if (cf.view == viewId) {
            cf.askedWidth = target.width;
            cf.askedHeight = target.height;
            cf.followsResize = followsResize;
        }
    }
}

std::array<std::int32_t, 2> Compositor::tabIndicatorMovement(ViewId viewId) const noexcept
{
    const LayoutCrossfadeState* const cf = activeLayoutCrossfadeForView(viewId);
    const ViewHot* const vh = m_views.hot(viewId);
    if (!cf || !vh || cf->drawnByPack) {
        return {0, 0};
    }
    // The indicator keeps its size and stays in the middle of its edge of the window.
    const RectI rest = vh->geometry;
    const RectI shown = cf->interpolatedRect();
    const bool vertical = m_tabIndicatorConfig.edge == TabIndicatorEdge::Left;
    return {shown.x - rest.x + (vertical ? 0 : (shown.width - rest.width) / 2),
            shown.y - rest.y + (vertical ? (shown.height - rest.height) / 2 : 0)};
}

RectI Compositor::viewCropOn(ViewId viewId, const OutputHot& oh) const noexcept
{
    const LayoutCrossfadeState* const cf = activeLayoutCrossfadeForView(viewId);
    const ViewHot* const vh = m_views.hot(viewId);
    if (cf && vh && m_outputs.hot(vh->output) != &oh && oh.bitIndex < 64
        && (cf->leftOutputs & (std::uint64_t{1} << oh.bitIndex)) != 0) {
        return {};
    }
    return viewCrop(viewId);
}

RectI Compositor::shownViewBounds(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || vh->geometry.isEmpty()) {
        return {};
    }
    const ViewPlacement placement = viewPlacement(*this, viewId);
    RectI bounds = viewDamageBounds(viewId, vh->geometry).united(vh->ssdBounds);
    if (placement.morph) {
        const MorphMap& map = placement.morphMap;
        bounds = map.stretched(bounds, /*isContent=*/false).united(map.stretched(bounds, /*isContent=*/true));
        bounds = bounds.united(placement.morph->interpolatedCanvasRect());
        for (const NodeId button : {vh->ssdBtnMinNode, vh->ssdBtnMaxNode, vh->ssdBtnCloseNode}) {
            const RectI rect = m_scene.globalGeometry(button);
            const auto [dx, dy] = map.movementOf(rect, /*isContent=*/false);
            bounds = bounds.united(rect.translated(dx, dy));
        }
    }
    if (placement.morph && vh->tabGroup.isValid() && !hasIntegratedSsdTabStrip(viewId)) {
        // The tab indicator keeps its size, so it can reach past a window that is smaller than at rest.
        RectI bar;
        if (layOutTabIndicator(vh->tabGroup, bar, /*outSegmentRects=*/nullptr, /*anyWorkspace=*/true)) {
            const auto [dx, dy] = tabIndicatorMovement(viewId);
            bounds = bounds.united(bar.translated(dx, dy));
        }
    }
    // The popups move with the window, and they reach past it.
    for (const XdgPopupId popupId : m_xdgPopups.ids()) {
        const XdgPopupHot* const pop = m_xdgPopups.hot(popupId);
        const SurfaceHot* const sh = pop ? m_surfaces.hot(pop->surface) : nullptr;
        const XdgSurfaceHot* const xdg = pop ? m_xdgSurfaces.hot(pop->xdgSurface) : nullptr;
        if (!sh || !xdg || !sh->committed.mapped || !m_scene.isAncestor(vh->viewRootNode, sh->containerNode)) {
            continue;
        }
        const RectI container = m_scene.globalGeometry(sh->containerNode);
        RectI tree =
            xdg->treeBounds.translated(container.x, container.y)
                .united(RectI{container.x, container.y, sh->committed.surfaceWidth, sh->committed.surfaceHeight});
        if (placement.morph) {
            // A nested popup moves with the outermost one.
            RectI outermost = container;
            for (NodeId node = sh->containerNode; node.isValid() && node != vh->viewRootNode;) {
                const NodeHot* const nh = m_scene.hot(node);
                if (!nh) {
                    break;
                }
                if (hasNodeFlag(nh->flags, NodeFlags::KeepsSize)) {
                    outermost = m_scene.globalGeometry(node);
                }
                node = nh->parent;
            }
            const auto [dx, dy] = placement.morphMap.movementOf(outermost, /*isContent=*/true);
            tree = tree.translated(dx, dy);
        }
        bounds = bounds.united(tree);
    }
    return placement.projected(placement.transformed(bounds));
}

void Compositor::damageLayoutCrossfade(const LayoutCrossfadeState& cf) noexcept
{
    damageGlobalRect(cf.interpolatedCanvasRect());
    damageGlobalRect(shownViewBounds(cf.view));
    if (cf.drawnByPack) {
        damageGlobalRect(cf.canvasRectFor(cf.fromRect));
        damageGlobalRect(cf.canvasRectFor(cf.pathEnd()));
        damageGlobalRect(morphTexture(cf).roundedOut());
    }
}

void Compositor::setLayoutCrossfadeDrawnByPack(ViewId viewId, bool drawnByPack) noexcept
{
    for (LayoutCrossfadeState& cf : m_layoutCrossfades) {
        if (cf.view == viewId) {
            cf.drawnByPack = drawnByPack;
        }
    }
}

void Compositor::cancelLayoutCrossfade(ViewId viewId)
{
    for (auto it = m_layoutCrossfades.begin(); it != m_layoutCrossfades.end();) {
        if (it->view == viewId) {
            destroyMotionTrack(it->motionTrackId);
            destroyMotionTrack(it->glideClock.trackId);
            if (it->snapshotTextureId != 0 && m_snapshotHooks.onReleaseSnapshot) {
                m_snapshotHooks.onReleaseSnapshot(m_snapshotHooks.userData, it->snapshotTextureId);
            }
            if (const ViewHot* const vh = m_views.hot(viewId)) {
                if (vh->snapshotNode.isValid()) {
                    m_scene.setEnabled(vh->snapshotNode, false);
                    m_scene.setExternalTextureId(vh->snapshotNode, 0);
                }
            }
            damageLayoutCrossfade(*it);
            it = m_layoutCrossfades.erase(it);
            syncDrawnElsewhere(viewId);
            if (ViewHot* const vh = m_views.hot(viewId); vh && vh->croppedLateClient) {
                setViewContentClipped(*vh, true);
            }
        } else {
            ++it;
        }
    }
}

void Compositor::cancelAllLayoutCrossfades()
{
    while (!m_layoutCrossfades.empty()) {
        cancelLayoutCrossfade(m_layoutCrossfades.back().view);
    }
}

void Compositor::beginWobblyGrabIfEnabled(ViewId viewId, double pointerX, double pointerY)
{
    if (!m_effectsConfig.wobblyEnabled || m_accessibility.reducedMotion) {
        return;
    }
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || vh->shaded || vh->geometry.isEmpty() || vh->animationsExcluded) {
        return;
    }
    const std::uint64_t nowNs = currentMonotonicNs();
    for (WobblyMesh& mesh : m_wobblyMeshes) {
        if (mesh.view == viewId) {
            mesh.stiffness = m_effectsConfig.wobblyStiffness;
            mesh.drag = m_effectsConfig.wobblyDrag;
            mesh.beginGrab(wobblyMeshRect(viewId), pointerX, pointerY, nowNs);
            syncBuiltInViewTransformers(viewId);
            return;
        }
    }
    const RectI meshRect = wobblyMeshRect(viewId);
    WobblyMesh mesh;
    mesh.init(viewId, meshRect, m_effectsConfig.wobblyStiffness, m_effectsConfig.wobblyDrag);
    mesh.beginGrab(meshRect, pointerX, pointerY, nowNs);
    m_wobblyMeshes.push_back(mesh);
    syncDrawnElsewhere(viewId);
    syncBuiltInViewTransformers(viewId);
}

void Compositor::removeWobblyMesh(ViewId viewId)
{
    const auto mesh = std::ranges::find(m_wobblyMeshes, viewId, &WobblyMesh::view);
    if (mesh == m_wobblyMeshes.end()) {
        return;
    }
    damageGlobalRect(mesh->boundingBox());
    damageGlobalRect(mesh->shownBounds);
    damageGlobalRect(mesh->staleBounds);
    m_wobblyMeshes.erase(mesh);
    // The window is at its geometry now.
    damageGlobalRect(shownViewBounds(viewId));
    syncDrawnElsewhere(viewId);
    syncBuiltInViewTransformers(viewId);
}

void Compositor::removeAllWobblyMeshes()
{
    while (!m_wobblyMeshes.empty()) {
        removeWobblyMesh(m_wobblyMeshes.back().view);
    }
}

void Compositor::syncDrawnElsewhere(ViewId viewId)
{
    if (const ViewHot* const vh = m_views.hot(viewId); vh && vh->viewRootNode.isValid()) {
        m_scene.setDrawnElsewhere(vh->viewRootNode,
                                  std::ranges::contains(m_layoutCrossfades, viewId, &LayoutCrossfadeState::view)
                                      || std::ranges::contains(m_wobblyMeshes, viewId, &WobblyMesh::view));
    }
}

RectI Compositor::viewSurfaceTextureRect(ViewId viewId, const RectI& frame) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    const SurfaceHot* const sh = (vh && vh->surface.isValid()) ? m_surfaces.hot(vh->surface) : nullptr;
    // A crop draws only the frame of the surface.
    if (!sh || vh->croppedLateClient) {
        return {};
    }
    const RectI wg = viewWindowGeometry(*vh);
    const RectI surfaceLocal{0, 0, sh->committed.surfaceWidth, sh->committed.surfaceHeight};
    // The surface texture covers the surface rect, which differs from the frame: client shadows make it larger,
    // and subsurfaces that make the frame larger leave it smaller.
    if (wg.isEmpty() || wg == surfaceLocal) {
        return {};
    }
    return viewSurfaceRect(viewId, frame);
}

ExactRect Compositor::morphTexture(const LayoutCrossfadeState& cf) const noexcept
{
    const ViewHot* const vh = m_views.hot(cf.view);
    const SurfaceHot* const sh = (vh && vh->surface.isValid()) ? m_surfaces.hot(vh->surface) : nullptr;
    const RectI committed = vh ? committedFrameSize(*vh) : RectI{};
    if (!sh || committed.isEmpty()) {
        return {};
    }
    const RectI end = cf.pathEnd();
    const RectI wg = viewWindowGeometry(*vh);
    const auto [shareX, shareY] = cf.liveShare(committed);
    const double scaleX = end.width * shareX / committed.width;
    const double scaleY = end.height * shareY / committed.height;
    return {end.x - wg.x * scaleX, end.y - wg.y * scaleY, sh->committed.surfaceWidth * scaleX,
            sh->committed.surfaceHeight * scaleY};
}

RectI Compositor::wobblyMeshRect(ViewId viewId) const noexcept
{
    const RectI surfaceRect = mainSurfaceRect(*this, viewPlacement(*this, viewId));
    const ViewHot* const vh = m_views.hot(viewId);
    return surfaceRect.isEmpty() && vh ? vh->geometry : surfaceRect;
}

bool Compositor::setWobblyMeshDrawnByShader(ViewId viewId, OutputId outputId,
                                            std::optional<bool> drawnByShader) noexcept
{
    const auto mesh = std::ranges::find(m_wobblyMeshes, viewId, &WobblyMesh::view);
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (mesh == m_wobblyMeshes.end() || !oh || oh->bitIndex >= 64) {
        return false;
    }
    const std::uint64_t bit = std::uint64_t{1} << oh->bitIndex;
    const bool wasDrawnByShader = mesh->isDrawnByShaderOn(oh->bitIndex);
    if (drawnByShader) {
        mesh->mainOutputs |= bit;
        mesh->shaderOutputs = *drawnByShader ? mesh->shaderOutputs | bit : mesh->shaderOutputs & ~bit;
    } else {
        mesh->mainOutputs &= ~bit;
    }
    if (mesh->mainOutputs != 0) {
        mesh->shaderOutputs &= mesh->mainOutputs;
    }
    if (mesh->isDrawnByShaderOn(oh->bitIndex) == wasDrawnByShader) {
        return false;
    }
    // The subsurfaces leave the mesh, or they go back to it.
    const RectI before = mesh->shownBounds;
    mesh->shownBounds = warpedWindowBounds(*this, *mesh);
    mesh->staleBounds = mesh->staleBounds.united(before).united(mesh->shownBounds);
    damageGlobalRect(mesh->staleBounds);
    return true;
}

void Compositor::updateWobblyTargetIfActive(ViewId viewId)
{
    for (WobblyMesh& mesh : m_wobblyMeshes) {
        if (mesh.view == viewId) {
            const RectI oldBounds = mesh.boundingBox();
            const RectI rect = wobblyMeshRect(viewId);
            if (rect.width != mesh.targetGeometry.width || rect.height != mesh.targetGeometry.height) {
                mesh.rebase(rect);
            } else {
                mesh.updateTarget(rect);
            }
            damageGlobalRect(oldBounds);
            damageGlobalRect(mesh.boundingBox());
            return;
        }
    }
}

void Compositor::endWobblyGrabIfActive(ViewId viewId)
{
    for (WobblyMesh& mesh : m_wobblyMeshes) {
        if (mesh.view == viewId) {
            mesh.endGrab();
            return;
        }
    }
}

const WobblyMesh* Compositor::activeWobblyForView(ViewId viewId) const noexcept
{
    for (const WobblyMesh& mesh : m_wobblyMeshes) {
        if (mesh.view == viewId && mesh.active) {
            return &mesh;
        }
    }
    return nullptr;
}

const Transform2DState* Compositor::activeTransform2DForView(ViewId viewId) const noexcept
{
    for (const Transform2DState& tr : m_transform2Ds) {
        if (tr.view == viewId && tr.active) {
            return &tr;
        }
    }
    return nullptr;
}

const Transform3DState* Compositor::activeTransform3DForView(ViewId viewId) const noexcept
{
    for (const Transform3DState& tr : m_transform3Ds) {
        if (tr.view == viewId && tr.active) {
            return &tr;
        }
    }
    return nullptr;
}

void Compositor::syncBuiltInViewTransformers(ViewId viewId)
{
    if (!viewId.isValid()) {
        return;
    }
    m_viewTransformers.erase(std::remove_if(m_viewTransformers.begin(), m_viewTransformers.end(),
                                            [viewId](const ViewTransformerEntry& e) {
                                                return e.view == viewId && e.kind != TransformerKind::CustomShader;
                                            }),
                             m_viewTransformers.end());

    if (const Transform2DState* const tr2d = activeTransform2DForView(viewId)) {
        m_viewTransformers.push_back(ViewTransformerEntry{
            .view = viewId,
            .id = 0,
            .zOrder = tr2d->zOrder,
            .kind = TransformerKind::Transform2D,
            .customTag = 0,
            .requiresOffscreen = false,
        });
    }
    if (const Transform3DState* const tr3d = activeTransform3DForView(viewId)) {
        m_viewTransformers.push_back(ViewTransformerEntry{
            .view = viewId,
            .id = 0,
            .zOrder = tr3d->zOrder,
            .kind = TransformerKind::Transform3D,
            .customTag = 0,
            .requiresOffscreen = false,
        });
    }
    if (const WobblyMesh* const wm = activeWobblyForView(viewId)) {
        m_viewTransformers.push_back(ViewTransformerEntry{
            .view = viewId,
            .id = 0,
            .zOrder = wm->zOrder,
            .kind = TransformerKind::Wobbly,
            .customTag = 0,
            .requiresOffscreen = false,
        });
    }
    if (const ViewHot* const vh = m_views.hot(viewId); vh && vh->blurNode.isValid()) {
        if (const NodeHot* const nh = m_scene.hot(vh->blurNode);
            nh && hasNodeFlag(nh->flags, NodeFlags::Enabled) && nh->blur.isActive()) {
            m_viewTransformers.push_back(ViewTransformerEntry{
                .view = viewId,
                .id = 0,
                .zOrder = kTransformerZOrderBlur,
                .kind = TransformerKind::Blur,
                .customTag = 0,
                .requiresOffscreen = false,
            });
        }
    }

    std::sort(m_viewTransformers.begin(), m_viewTransformers.end(),
              [](const ViewTransformerEntry& a, const ViewTransformerEntry& b) noexcept {
                  if (a.view != b.view) {
                      return a.view < b.view;
                  }
                  if (a.zOrder != b.zOrder) {
                      return a.zOrder < b.zOrder;
                  }
                  if (a.id != b.id) {
                      return a.id < b.id;
                  }
                  return static_cast<std::uint8_t>(a.kind) < static_cast<std::uint8_t>(b.kind);
              });
}

void Compositor::syncAllBuiltInViewTransformers()
{
    m_viewTransformers.erase(std::remove_if(m_viewTransformers.begin(), m_viewTransformers.end(),
                                            [](const ViewTransformerEntry& e) {
                                                return e.kind != TransformerKind::CustomShader;
                                            }),
                             m_viewTransformers.end());

    for (const Transform2DState& tr2d : m_transform2Ds) {
        if (tr2d.active && tr2d.view.isValid()) {
            m_viewTransformers.push_back(ViewTransformerEntry{
                .view = tr2d.view,
                .id = 0,
                .zOrder = tr2d.zOrder,
                .kind = TransformerKind::Transform2D,
                .customTag = 0,
                .requiresOffscreen = false,
            });
        }
    }
    for (const Transform3DState& tr3d : m_transform3Ds) {
        if (tr3d.active && tr3d.view.isValid()) {
            m_viewTransformers.push_back(ViewTransformerEntry{
                .view = tr3d.view,
                .id = 0,
                .zOrder = tr3d.zOrder,
                .kind = TransformerKind::Transform3D,
                .customTag = 0,
                .requiresOffscreen = false,
            });
        }
    }
    for (const WobblyMesh& wm : m_wobblyMeshes) {
        if (wm.active && wm.view.isValid()) {
            m_viewTransformers.push_back(ViewTransformerEntry{
                .view = wm.view,
                .id = 0,
                .zOrder = wm.zOrder,
                .kind = TransformerKind::Wobbly,
                .customTag = 0,
                .requiresOffscreen = false,
            });
        }
    }
    for (const ViewId vid : m_views.ids()) {
        if (const ViewHot* const vh = m_views.hot(vid); vh && vh->blurNode.isValid()) {
            if (const NodeHot* const nh = m_scene.hot(vh->blurNode);
                nh && hasNodeFlag(nh->flags, NodeFlags::Enabled) && nh->blur.isActive()) {
                m_viewTransformers.push_back(ViewTransformerEntry{
                    .view = vid,
                    .id = 0,
                    .zOrder = kTransformerZOrderBlur,
                    .kind = TransformerKind::Blur,
                    .customTag = 0,
                    .requiresOffscreen = false,
                });
            }
        }
    }

    std::sort(m_viewTransformers.begin(), m_viewTransformers.end(),
              [](const ViewTransformerEntry& a, const ViewTransformerEntry& b) noexcept {
                  if (a.view != b.view) {
                      return a.view < b.view;
                  }
                  if (a.zOrder != b.zOrder) {
                      return a.zOrder < b.zOrder;
                  }
                  if (a.id != b.id) {
                      return a.id < b.id;
                  }
                  return static_cast<std::uint8_t>(a.kind) < static_cast<std::uint8_t>(b.kind);
              });
}

void Compositor::setViewTransform3D(ViewId viewId, const Transform3DState& state)
{
    if (!viewId.isValid() || !m_views.alive(viewId)) {
        return;
    }
    const RectI oldBounds = shownViewBounds(viewId);
    Transform3DState copy = state;
    copy.view = viewId;
    if (!copy.active) {
        clearViewTransform3D(viewId);
        return;
    }
    bool updated = false;
    for (Transform3DState& existing : m_transform3Ds) {
        if (existing.view == viewId) {
            existing = copy;
            updated = true;
            break;
        }
    }
    if (!updated) {
        m_transform3Ds.push_back(copy);
    }
    syncBuiltInViewTransformers(viewId);
    damageGlobalRect(oldBounds);
    damageGlobalRect(shownViewBounds(viewId));
}

void Compositor::clearViewTransform3D(ViewId viewId)
{
    if (!viewId.isValid()) {
        return;
    }
    const RectI oldBounds = shownViewBounds(viewId);
    const std::size_t before = m_transform3Ds.size();
    m_transform3Ds.erase(std::remove_if(m_transform3Ds.begin(), m_transform3Ds.end(),
                                        [viewId](const Transform3DState& tr) {
                                            return tr.view == viewId;
                                        }),
                         m_transform3Ds.end());
    if (m_transform3Ds.size() != before) {
        syncBuiltInViewTransformers(viewId);
        damageGlobalRect(oldBounds);
        damageGlobalRect(shownViewBounds(viewId));
    }
}

std::uint64_t Compositor::addCustomViewTransformer(ViewId viewId, std::int32_t zOrder, std::uint64_t customTag,
                                                   bool requiresOffscreen)
{
    if (!viewId.isValid() || !m_views.alive(viewId)) {
        return 0;
    }
    const std::uint64_t id = m_nextTransformerId++;
    m_viewTransformers.push_back(ViewTransformerEntry{
        .view = viewId,
        .id = id,
        .zOrder = zOrder,
        .kind = TransformerKind::CustomShader,
        .customTag = customTag,
        .requiresOffscreen = requiresOffscreen,
    });
    std::sort(m_viewTransformers.begin(), m_viewTransformers.end(),
              [](const ViewTransformerEntry& a, const ViewTransformerEntry& b) noexcept {
                  if (a.view != b.view) {
                      return a.view < b.view;
                  }
                  if (a.zOrder != b.zOrder) {
                      return a.zOrder < b.zOrder;
                  }
                  if (a.id != b.id) {
                      return a.id < b.id;
                  }
                  return static_cast<std::uint8_t>(a.kind) < static_cast<std::uint8_t>(b.kind);
              });
    return id;
}

bool Compositor::removeCustomViewTransformer(ViewId viewId, std::uint64_t transformerId)
{
    if (!viewId.isValid() || transformerId == 0) {
        return false;
    }
    const std::size_t before = m_viewTransformers.size();
    m_viewTransformers.erase(std::remove_if(m_viewTransformers.begin(), m_viewTransformers.end(),
                                            [viewId, transformerId](const ViewTransformerEntry& e) {
                                                return e.view == viewId && e.kind == TransformerKind::CustomShader
                                                    && e.id == transformerId;
                                            }),
                             m_viewTransformers.end());
    return m_viewTransformers.size() != before;
}

void Compositor::viewTransformersFor(ViewId viewId, std::vector<ViewTransformerEntry>& out) const
{
    out.clear();
    if (!viewId.isValid() || m_viewTransformers.empty()) {
        return;
    }
    for (const ViewTransformerEntry& e : m_viewTransformers) {
        if (e.view == viewId) {
            out.push_back(e);
        }
    }
}

bool Compositor::hasActiveViewTransformers(ViewId viewId) const noexcept
{
    if (!viewId.isValid() || m_viewTransformers.empty()) {
        return false;
    }
    for (const ViewTransformerEntry& e : m_viewTransformers) {
        if (e.view == viewId) {
            return true;
        }
    }
    return false;
}

bool Compositor::canUseZeroCopyTransformerFastPath(ViewId viewId) const noexcept
{
    if (!viewId.isValid()) {
        return false;
    }
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->mapped || vh->shaded || !vh->surface.isValid() || !vh->viewRootNode.isValid()) {
        return false;
    }
    const SurfaceHot* const sh = m_surfaces.hot(vh->surface);
    if (!sh || !sh->committed.mapped) {
        return false;
    }
    for (const ViewTransformerEntry& e : m_viewTransformers) {
        if (e.view == viewId && e.requiresOffscreen) {
            return false;
        }
    }

    // Verify the view subtree contains only the single primary surface (no subsurfaces, SSD chrome, or blur).
    std::array<NodeId, 64> stack{};
    std::size_t top = 0;
    stack[top++] = vh->viewRootNode;
    std::size_t primarySurfaceNodes = 0;
    while (top > 0) {
        const NodeId nid = stack[--top];
        const NodeHot* const nh = m_scene.hot(nid);
        if (!nh || !hasNodeFlag(nh->flags, NodeFlags::Enabled)) {
            continue;
        }
        if (nid != vh->viewRootNode) {
            if (nh->kind == NodeKind::Rect || nh->kind == NodeKind::Overlay || nh->kind == NodeKind::Blur
                || nh->kind == NodeKind::Snapshot) {
                return false;
            }
            if (nh->kind == NodeKind::Surface) {
                if (nh->surface != vh->surface) {
                    return false; // Child subsurface present.
                }
                ++primarySurfaceNodes;
            }
        }
        for (NodeId child = nh->firstChild; child.isValid();) {
            const NodeHot* const ch = m_scene.hot(child);
            if (!ch) {
                break;
            }
            if (top >= stack.size()) {
                return false;
            }
            stack[top++] = child;
            child = ch->nextSibling;
        }
    }
    return primarySurfaceNodes == 1;
}

bool Compositor::isOnWobblyMesh(ViewId viewId, NodeId node, double globalX, double globalY) const noexcept
{
    const WobblyMesh* const mesh = activeWobblyForView(viewId);
    if (mesh == nullptr) {
        return false;
    }
    const OutputHot* oh = m_outputs.hot(outputAt(globalX, globalY));
    if (oh == nullptr) {
        oh = m_outputs.hot(m_views.hot(viewId)->output); // A drag can leave the outputs.
    }
    if (mesh->isDrawnByShaderOn(oh ? oh->bitIndex : 64)) {
        // Only a pack of a held move bends the main surface as the mesh does.
        const NodeHot* const nh = m_scene.hot(node);
        if (!nh || nh->surface != m_views.hot(viewId)->surface || activeHeldMoveForView(viewId) == nullptr) {
            return false;
        }
    }
    const NodeId root = m_views.hot(viewId)->viewRootNode;
    while (node.isValid() && node != root) {
        const NodeHot* const nh = m_scene.hot(node);
        if (!nh || hasNodeFlag(nh->flags, NodeFlags::KeepsSize)) {
            return false; // The popups are not on the mesh.
        }
        node = nh->parent;
    }
    return node.isValid();
}

bool Compositor::inverseTransformSurfacePoint(ViewId viewId, NodeId contentNode, double globalX, double globalY,
                                              double& outLocalGlobalX, double& outLocalGlobalY,
                                              bool mayBeOutside) const noexcept
{
    if (!isOnWobblyMesh(viewId, contentNode, globalX, globalY)) {
        return inverseTransformViewPoint(viewId, globalX, globalY, outLocalGlobalX, outLocalGlobalY,
                                         /*includeWobbly=*/false);
    }
    // The mesh has the morph and the transform of the window in it.
    const SurfaceHot* const main = m_surfaces.hot(m_views.hot(viewId)->surface);
    return main
        && activeWobblyForView(viewId)
               ->partOf(m_scene.globalGeometry(contentNode), m_scene.globalGeometry(main->contentNode))
               .inverseEvaluate(globalX, globalY, outLocalGlobalX, outLocalGlobalY, mayBeOutside);
}

bool Compositor::isInClips(NodeId node, double globalX, double globalY) const noexcept
{
    const NodeHot* nh = m_scene.hot(node);
    while (nh && nh->kind != NodeKind::ViewRoot) {
        node = nh->parent;
        nh = m_scene.hot(node);
        if (nh && hasNodeFlag(nh->flags, NodeFlags::ClipChildren)) {
            const RectI at = m_scene.globalGeometry(node);
            const RectI clip = nh->shownClipLocalGeometry.isEmpty() ? Scene::childClipRect(*nh, at.x, at.y)
                                                                    : nh->shownClipLocalGeometry.translated(at.x, at.y);
            if (globalX < static_cast<double>(clip.x) || globalY < static_cast<double>(clip.y)
                || globalX >= static_cast<double>(clip.right64()) || globalY >= static_cast<double>(clip.bottom64())) {
                return false;
            }
        }
    }
    return true;
}

bool Compositor::inverseTransformViewPoint(ViewId viewId, double globalX, double globalY, double& outLocalGlobalX,
                                           double& outLocalGlobalY, bool includeWobbly) const noexcept
{
    outLocalGlobalX = globalX;
    outLocalGlobalY = globalY;
    if (!viewId.isValid() || m_viewTransformers.empty()) {
        return true;
    }
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || vh->geometry.isEmpty()) {
        return true;
    }

    double px = globalX;
    double py = globalY;
    // Walk this view's active transformers in reverse z-order (outermost -> innermost).
    for (std::size_t idx = m_viewTransformers.size(); idx > 0; --idx) {
        const ViewTransformerEntry& e = m_viewTransformers[idx - 1];
        if (e.view != viewId) {
            continue;
        }
        switch (e.kind) {
        case TransformerKind::Wobbly: {
            if (!includeWobbly) {
                break;
            }
            if (const WobblyMesh* const wm = activeWobblyForView(viewId)) {
                double invX = px;
                double invY = py;
                if (!wm->inverseEvaluate(px, py, invX, invY)) {
                    return false;
                }
                px = invX;
                py = invY;
            }
            break;
        }
        case TransformerKind::Transform3D: {
            if (const Transform3DState* const tr3d = activeTransform3DForView(viewId); tr3d && !tr3d->isIdentity()) {
                double invX = px;
                double invY = py;
                if (!tr3d->unprojectPoint(vh->geometry, px, py, invX, invY)) {
                    return false;
                }
                px = invX;
                py = invY;
            }
            break;
        }
        case TransformerKind::Transform2D: {
            if (const Transform2DState* const tr2d = activeTransform2DForView(viewId)) {
                const bool hasScale =
                    (std::abs(tr2d->curScaleX - 1.0f) > 1e-4f || std::abs(tr2d->curScaleY - 1.0f) > 1e-4f);
                const bool hasOffset = (std::abs(tr2d->curOffsetX) > 1e-4f || std::abs(tr2d->curOffsetY) > 1e-4f);
                if (hasScale || hasOffset) {
                    if (std::abs(tr2d->curScaleX) <= 1e-4f || std::abs(tr2d->curScaleY) <= 1e-4f) {
                        return false;
                    }
                    const double cx =
                        static_cast<double>(vh->geometry.x) + static_cast<double>(vh->geometry.width) * 0.5;
                    const double cy =
                        static_cast<double>(vh->geometry.y) + static_cast<double>(vh->geometry.height) * 0.5;
                    px = cx + (px - static_cast<double>(tr2d->curOffsetX) - cx) / static_cast<double>(tr2d->curScaleX);
                    py = cy + (py - static_cast<double>(tr2d->curOffsetY) - cy) / static_cast<double>(tr2d->curScaleY);
                }
            }
            break;
        }
        case TransformerKind::Blur:
        case TransformerKind::CustomShader:
        default:
            break;
        }
    }

    outLocalGlobalX = px;
    outLocalGlobalY = py;
    return true;
}

const LayoutCrossfadeState* Compositor::activeLayoutCrossfadeForView(ViewId viewId) const noexcept
{
    for (const LayoutCrossfadeState& cf : m_layoutCrossfades) {
        if (cf.view == viewId && cf.active) {
            return &cf;
        }
    }
    return nullptr;
}

const HeldMoveState* Compositor::activeHeldMoveForView(ViewId viewId) const noexcept
{
    for (const HeldMoveState& hm : m_heldMoves) {
        if (hm.view == viewId && hm.active) {
            return &hm;
        }
    }
    return nullptr;
}

const TabSwitchState* Compositor::activeTabSwitchForView(ViewId viewId) const noexcept
{
    for (const TabSwitchState& ts : m_tabSwitches) {
        if (ts.incomingView == viewId && ts.active) {
            if (m_capturingWithoutPrivateViews
                && (ts.blockedFromScreencast || isViewBlockedFromScreencast(ts.outgoingView))) {
                return nullptr;
            }
            return &ts;
        }
    }
    return nullptr;
}

void Compositor::setHeldMoveAnimationEnabled(bool enabled) noexcept
{
    if (m_heldMoveAnimationEnabled == enabled) {
        return;
    }
    m_heldMoveAnimationEnabled = enabled;
    if (!m_heldMoveAnimationEnabled) {
        m_heldMoves.clear();
        if (!m_effectsConfig.wobblyEnabled) {
            removeAllWobblyMeshes();
            syncAllBuiltInViewTransformers();
        }
    }
}

void Compositor::beginHeldMove(ViewId viewId, double pointerX, double pointerY)
{
    if (!m_heldMoveAnimationEnabled || m_accessibility.reducedMotion) {
        return;
    }
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || vh->shaded || vh->geometry.isEmpty() || vh->animationsExcluded) {
        return;
    }
    const std::uint64_t nowNs = currentMonotonicNs();
    // Ensure a 4x4 WobblyMesh runs alongside HeldMoveState so iMoveMesh[16] stays populated,
    // including across mid-release regrabs.
    bool foundMesh = false;
    for (WobblyMesh& mesh : m_wobblyMeshes) {
        if (mesh.view == viewId) {
            mesh.stiffness = m_effectsConfig.wobblyStiffness;
            mesh.drag = m_effectsConfig.wobblyDrag;
            mesh.beginGrab(wobblyMeshRect(viewId), pointerX, pointerY, nowNs);
            foundMesh = true;
            break;
        }
    }
    if (!foundMesh) {
        const RectI meshRect = wobblyMeshRect(viewId);
        WobblyMesh mesh;
        mesh.init(viewId, meshRect, m_effectsConfig.wobblyStiffness, m_effectsConfig.wobblyDrag);
        mesh.beginGrab(meshRect, pointerX, pointerY, nowNs);
        m_wobblyMeshes.push_back(mesh);
        syncDrawnElsewhere(viewId);
    }
    syncBuiltInViewTransformers(viewId);
    for (HeldMoveState& hm : m_heldMoves) {
        if (hm.view == viewId) {
            hm.beginGrab(viewId, vh->geometry, pointerX, pointerY, nowNs, nextLegSeed());
            damageAllOutputs();
            return;
        }
    }
    HeldMoveState hm;
    hm.beginGrab(viewId, vh->geometry, pointerX, pointerY, nowNs, nextLegSeed());
    m_heldMoves.push_back(hm);
    damageAllOutputs();
}

void Compositor::updateHeldMove(ViewId viewId, const RectI& newGeom, double pointerX, double pointerY)
{
    const std::uint64_t nowNs = currentMonotonicNs();
    updateWobblyTargetIfActive(viewId);
    for (HeldMoveState& hm : m_heldMoves) {
        if (hm.view == viewId) {
            hm.updateMove(newGeom, pointerX, pointerY, nowNs);
            if (const WobblyMesh* const mesh = activeWobblyForView(viewId)) {
                hm.syncMeshDeflections(*mesh);
            }
            return;
        }
    }
}

void Compositor::endHeldMove(ViewId viewId)
{
    const std::uint64_t nowNs = currentMonotonicNs();
    endWobblyGrabIfActive(viewId);
    for (HeldMoveState& hm : m_heldMoves) {
        if (hm.view == viewId) {
            hm.endGrab(nowNs);
            return;
        }
    }
}

void Compositor::startTabSwitch(ViewId outgoingView, ViewId incomingView, bool reversed, std::uint32_t durationMs)
{
    const std::uint32_t effDuration = durationMs > 0 ? durationMs : m_effectsConfig.windowAnimMs;
    if (!m_effectsConfig.animationsEnabled || effDuration == 0 || !m_views.alive(incomingView)
        || outgoingView == incomingView) {
        return;
    }
    const ViewHot* const inVh = m_views.hot(incomingView);
    if (!inVh || inVh->animationsExcluded) {
        return;
    }
    const std::uint32_t tabDurMs =
        m_accessibility.reducedMotion ? std::min<std::uint32_t>(effDuration, kReducedMotionFadeMs) : effDuration;
    if (m_snapshotHooks.packDrawsTabSwitch
        && !m_snapshotHooks.packDrawsTabSwitch(m_snapshotHooks.userData, incomingView)) {
        cancelTabSwitch(incomingView);
        return;
    }

    SnapshotCaptureResult cap;
    float oldOpacity = 1.0f;
    if (outgoingView.isValid() && m_views.alive(outgoingView)) {
        constexpr SnapshotCaptureFlags kFlags = SnapshotCaptureFlags::Immediate
            | SnapshotCaptureFlags::IncludeDecorations | SnapshotCaptureFlags::WithoutMargin;
        if (!captureShownView(outgoingView, kFlags, cap)) {
            (void)captureForAnimation(outgoingView, kFlags, cap, oldOpacity);
            if (const Transform2DState* const fading = activeTransform2DForView(outgoingView)) {
                oldOpacity *= std::clamp(fading->curOpacity, 0.0f, 1.0f);
            }
        }
    }
    // The capture above needs the switch that still runs.
    cancelTabSwitch(incomingView);
    if (outgoingView.isValid()) {
        cancelTabSwitch(outgoingView);
    }
    if (cap.textureId == 0) {
        return;
    }

    TabSwitchState ts;
    ts.incomingView = incomingView;
    ts.outgoingView = outgoingView;
    ts.output = inVh->output;
    const RectI oldFrame = cap.frameRect.isEmpty() ? inVh->geometry : cap.frameRect;
    ts.oldCanvas = !cap.canvasExact.isEmpty() ? cap.canvasExact
                                              : ExactRect::from(cap.canvasRect.isEmpty() ? oldFrame : cap.canvasRect);
    ts.oldSnapshotTextureId = cap.textureId;
    ts.oldWindowOpacity = oldOpacity;
    ts.legSeed = nextLegSeed();
    ts.reversed = reversed;
    ts.blockedFromScreencast = cap.isPrivate || isViewBlockedFromScreencast(outgoingView);
    ts.motionTrackId = startMotionTrack(inVh->output, MotionEventKind::ScrollingTabSwitch, tabDurMs, incomingView);
    ts.startTimeNs = currentMonotonicNs();
    ts.durationNs = static_cast<std::uint64_t>(tabDurMs) * 1'000'000ULL;
    ts.progress = 0.0f;
    ts.active = true;
    m_tabSwitches.push_back(ts);
    damageGlobalRect(ts.oldCanvas.roundedOut());
}

void Compositor::cancelTabSwitch(ViewId viewId)
{
    for (auto it = m_tabSwitches.begin(); it != m_tabSwitches.end();) {
        if (it->incomingView == viewId || it->outgoingView == viewId) {
            // The mix of the two tabs is on the screen, and the old picture can be larger than the view.
            if (const ViewHot* const vh = m_views.hot(it->incomingView)) {
                damageGlobalRect(viewDamageBounds(it->incomingView, vh->geometry)
                                     .united(vh->ssdBounds)
                                     .united(it->oldCanvasFor(vh->geometry).roundedOut()));
            } else {
                damageGlobalRect(it->oldCanvas.roundedOut());
            }
            destroyMotionTrack(it->motionTrackId);
            if (it->oldSnapshotTextureId != 0 && m_snapshotHooks.onReleaseSnapshot) {
                m_snapshotHooks.onReleaseSnapshot(m_snapshotHooks.userData, it->oldSnapshotTextureId);
            }
            it = m_tabSwitches.erase(it);
        } else {
            ++it;
        }
    }
}

void Compositor::cancelAllTabSwitches()
{
    while (!m_tabSwitches.empty()) {
        cancelTabSwitch(m_tabSwitches.back().incomingView);
    }
}

void Compositor::setDesktopPeek(bool peek)
{
    if (m_sessionLocked) {
        return;
    }
    if (m_desktopPeek.active && m_desktopPeek.hiding == peek) {
        return;
    }
    if (!m_desktopPeek.active && m_desktopPeek.showingBareDesktop == peek) {
        return;
    }
    if (!m_effectsConfig.animationsEnabled || m_effectsConfig.workspaceSwitchMs == 0) {
        destroyMotionTrack(m_desktopPeek.motionTrackId);
        m_desktopPeek.hiding = peek;
        m_desktopPeek.showingBareDesktop = peek;
        m_desktopPeek.progress = peek ? 1.0f : 0.0f;
        m_desktopPeek.active = false;
        damageAllOutputs();
        return;
    }
    const bool reversingInFlight = m_desktopPeek.active;
    const float currentProgress = std::clamp(m_desktopPeek.progress, 0.0f, 1.0f);
    destroyMotionTrack(m_desktopPeek.motionTrackId);
    m_desktopPeek.hiding = peek;
    m_desktopPeek.active = true;
    const float remainingFrac = reversingInFlight ? (peek ? (1.0f - currentProgress) : currentProgress) : 1.0f;
    const std::uint32_t legDurMs =
        std::max<std::uint32_t>(1u,
                                static_cast<std::uint32_t>(std::lround(
                                    static_cast<double>(m_effectsConfig.workspaceSwitchMs) * remainingFrac)));
    m_desktopPeek.startTimeNs = currentMonotonicNs();
    m_desktopPeek.durationNs = static_cast<std::uint64_t>(legDurMs) * 1'000'000ULL;
    m_desktopPeek.motionTrackId = startMotionTrack(OutputId{}, MotionEventKind::DesktopPeek, legDurMs);
    m_desktopPeek.legSeed = nextLegSeed();
    m_desktopPeek.frameCounter = 0;
    m_desktopPeek.startProgress = reversingInFlight ? currentProgress : (peek ? 0.0f : 1.0f);
    m_desktopPeek.progress = m_desktopPeek.startProgress;
    damageAllOutputs();
}

void Compositor::setOutputStripScrollState(OutputId outputId, const StripScrollState& state)
{
    if (!outputId.isValid()) {
        return;
    }
    const auto known = std::ranges::find_if(m_stripScrollStates, [&](const StripScrollState& s) {
        return s.output == outputId && s.part == state.part;
    });
    StripScrollState& stored =
        known != m_stripScrollStates.end() ? *known : m_stripScrollStates.emplace_back(StripScrollState{});
    stored = state;
    stored.output = outputId;
    if (const OutputHot* const oh = m_outputs.hot(outputId)) {
        damageGlobalRect(oh->logicalGeometry);
    }
}

void Compositor::clearStripScrollState(const StripId& strip)
{
    const auto cleared = std::erase_if(m_stripScrollStates, [&](const StripScrollState& s) {
        return s.output == strip.output && s.part == strip.part;
    });
    if (const OutputHot* const oh = m_outputs.hot(strip.output); cleared > 0 && oh) {
        damageGlobalRect(oh->logicalGeometry);
    }
}

void Compositor::clearOutputStripScrollState(OutputId outputId)
{
    const auto cleared = std::erase_if(m_stripScrollStates, [outputId](const StripScrollState& s) {
        return s.output == outputId;
    });
    if (const OutputHot* const oh = m_outputs.hot(outputId); cleared > 0 && oh) {
        damageGlobalRect(oh->logicalGeometry);
    }
}

void Compositor::endStripScrolls()
{
    m_stripScrollStates.clear();
    if (m_motionHooks.onCancelStripAnimations) {
        m_motionHooks.onCancelStripAnimations(m_motionHooks.userData);
    }
}

const StripScrollState* Compositor::activeStripScrollForOutput(OutputId outputId) const noexcept
{
    if (m_sessionLocked) {
        return nullptr;
    }
    const auto it = std::ranges::find_if(m_stripScrollStates, [outputId](const StripScrollState& s) {
        return s.output == outputId && s.active;
    });
    return it == m_stripScrollStates.end() ? nullptr : &*it;
}

const StripScrollState* Compositor::activeStripScroll(const StripId& strip) const noexcept
{
    if (m_sessionLocked) {
        return nullptr;
    }
    const auto it = std::ranges::find_if(m_stripScrollStates, [&strip](const StripScrollState& s) {
        return s.output == strip.output && s.part == strip.part && s.active;
    });
    return it == m_stripScrollStates.end() ? nullptr : &*it;
}

bool Compositor::viewHasNonOpaqueEffect(ViewId viewId) const noexcept
{
    if (!viewId.isValid()) {
        return false;
    }
    if (activeWobblyForView(viewId) != nullptr || activeHeldMoveForView(viewId) != nullptr
        || activeTabSwitchForView(viewId) != nullptr) {
        return true;
    }
    if (const Transform3DState* const tr3d = activeTransform3DForView(viewId); tr3d && !tr3d->isIdentity()) {
        return true;
    }
    if (activeLayoutCrossfadeForView(viewId) != nullptr) {
        return true;
    }
    if (const Transform2DState* const tr = activeTransform2DForView(viewId)) {
        if (tr->kind == TransformAnimationKind::Focus || tr->curOpacity < 0.999f || tr->movesOrScales()) {
            return true;
        }
    }
    return false;
}

void Compositor::clearViewEffects(ViewId viewId)
{
    if (m_hoveredSsdView == viewId) {
        m_hoveredSsdView = ViewId{};
        m_hoveredSsdButton = SsdButton::None;
    }
    if (m_hoveredTabView == viewId) {
        m_hoveredTabView = ViewId{};
        m_hoveredTabIndex = -1;
        m_hoveredTabClose = false;
    }
    if (m_pressedSsdView == viewId) {
        m_pressedSsdView = ViewId{};
        m_pressedSsdButton = SsdButton::None;
    }
    if (m_interactiveGrab.tabDropTarget == viewId) {
        const RectI targetBounds = viewFrameGeometry(viewId);
        m_interactiveGrab.tabDropTarget = ViewId{};
        if (!targetBounds.isEmpty()) {
            damageGlobalRect(targetBounds);
        }
    }
    if (m_overviewDrag.active) {
        if (m_overviewDrag.draggedView == viewId) {
            cancelOverviewDrag();
        } else if (m_overviewDrag.hoverView == viewId) {
            m_overviewDrag.hoverView = {};
            damageAllOutputs();
        }
    }
    if (m_overviewTouch.active && (m_overviewTouch.view == viewId || m_overviewTouch.tab == viewId)) {
        m_overviewTouch = OverviewTouchState{};
    }
    if (m_workspaceStream.overviewHoveredView == viewId) {
        m_workspaceStream.overviewHoveredView = {};
        damageAllOutputs();
    }
    (void)removePortalsForView(viewId);
    (void)unbindScratchpadsForView(viewId);
    cancelGhostsForView(viewId);
    cancelLayoutCrossfade(viewId);
    cancelTabSwitch(viewId);
    m_heldMoves.erase(std::remove_if(m_heldMoves.begin(), m_heldMoves.end(),
                                     [viewId](const HeldMoveState& hm) {
                                         return hm.view == viewId;
                                     }),
                      m_heldMoves.end());
    for (Transform2DState& tr : m_transform2Ds) {
        if (tr.view == viewId) {
            destroyMotionTrack(tr.motionTrackId);
        }
    }
    const std::size_t prevTr = m_transform2Ds.size();
    m_transform2Ds.erase(std::remove_if(m_transform2Ds.begin(), m_transform2Ds.end(),
                                        [viewId](const Transform2DState& tr) {
                                            return tr.view == viewId;
                                        }),
                         m_transform2Ds.end());
    if (m_transform2Ds.size() != prevTr) {
        if (const ViewHot* const vh = m_views.hot(viewId); vh && vh->viewRootNode.isValid()) {
            m_scene.setOpacity(vh->viewRootNode, vh->opacity);
        }
    }
    removeWobblyMesh(viewId);
    m_transform3Ds.erase(std::remove_if(m_transform3Ds.begin(), m_transform3Ds.end(),
                                        [viewId](const Transform3DState& tr) {
                                            return tr.view == viewId;
                                        }),
                         m_transform3Ds.end());
    if (const ViewHot* const vh = m_views.hot(viewId); vh && vh->blurNode.isValid()) {
        if (const NodeHot* const nh = m_scene.hot(vh->blurNode); nh && hasNodeFlag(nh->flags, NodeFlags::Enabled)) {
            damageGlobalRect(m_scene.globalGeometry(vh->blurNode));
            m_scene.setEnabled(vh->blurNode, false);
        }
    }
    m_viewTransformers.erase(std::remove_if(m_viewTransformers.begin(), m_viewTransformers.end(),
                                            [viewId](const ViewTransformerEntry& e) {
                                                return e.view == viewId;
                                            }),
                             m_viewTransformers.end());
    (void)removeViewFromTabGroup(viewId);
}

bool Compositor::setViewShaded(ViewId viewId, bool shaded)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->mapped) {
        return false;
    }
    if (isViewFullscreen(viewId)) {
        return false;
    }
    if (vh->shaded == shaded) {
        return true;
    }

    // The surface (with any client shadows outside the frame) appears or disappears.
    const RectI oldGeom = viewDamageBounds(viewId, vh->geometry);
    const RectI oldSsd = vh->ssdBounds;
    vh->shaded = shaded;
    if (shaded) {
        cancelLayoutCrossfade(viewId);
        removeWobblyMesh(viewId);
        syncBuiltInViewTransformers(viewId);
    }

    if (vh->surface.isValid()) {
        if (const SurfaceHot* const sh = m_surfaces.hot(vh->surface)) {
            const bool showContent = !shaded && sh->committed.mapped;
            m_scene.setEnabled(sh->containerNode, showContent);
            m_scene.setEnabled(sh->contentNode, showContent);
        }
        syncSurfaceBackgroundBlur(vh->surface);
        if (shaded) {
            onTouchSurfaceUnmapped(vh->surface, /*includeSsd=*/false);
            updatePointerAfterGrabOrUnlock(0);
        }
    }

    syncViewDecorations(viewId);
    if (!oldGeom.isEmpty()) {
        damageGlobalRect(oldGeom);
    }
    if (!oldSsd.isEmpty()) {
        damageGlobalRect(oldSsd);
    }
    if (!vh->ssdBounds.isEmpty()) {
        damageGlobalRect(vh->ssdBounds);
    }
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

bool Compositor::isViewShaded(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    return vh && vh->shaded;
}

TabGroupId Compositor::createTabGroup(ViewId initialView)
{
    ViewHot* const vh = m_views.hot(initialView);
    if (!vh || !vh->mapped) {
        return {};
    }
    if (vh->tabGroup.isValid()) {
        return vh->tabGroup;
    }
    TabGroupHot hot;
    hot.activeView = initialView;
    hot.workspace = vh->workspace;
    hot.geometry = vh->geometry;
    hot.tabCount = 1;
    TabGroupCold cold;
    cold.views.push_back(initialView);
    const TabGroupId gid = m_tabGroups.emplace(std::move(hot), std::move(cold));
    vh->tabGroup = gid;
    syncViewVisibility(initialView);
    if (m_placementObserver.onTabGroupsChanged) {
        m_placementObserver.onTabGroupsChanged(m_placementObserver.userData);
    }
    if (m_scriptingObserver.onTabGroupChanged && !m_shuttingDown) {
        m_scriptingObserver.onTabGroupChanged(m_scriptingObserver.userData);
    }
    return gid;
}

RectI Compositor::ownTabGroupGeometry(const TabGroupHot& group) const noexcept
{
    const ViewHot* const vh = m_views.hot(group.activeView);
    const RectI own = ownGeometry(group.activeView);
    return own.isEmpty() && (!vh || vh->geometry.isEmpty()) ? group.geometry : own;
}

RectI Compositor::ownGeometry(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return {};
    }
    if (const RectI waiting = waitingPlace(viewId); !waiting.isEmpty()) {
        // The layout has a new place for the view, and waits for the client.
        return waiting;
    }
    if (isViewFullscreen(viewId)) {
        return vh->preFullscreenGeometry;
    }
    if (isViewMaximized(viewId)) {
        return vh->preMaximizedGeometry;
    }
    if (vh->waitsForClientSize()) {
        // The geometry is still that of the state that the view left, also when the view closes now.
        return {};
    }
    return requestedGeometry(viewId);
}

RectI Compositor::requestedGeometry(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return {};
    }
    const XdgToplevelHot* const tl = m_xdgToplevels.hot(vh->toplevel);
    const XdgSurfaceHot* const xdg = tl ? m_xdgSurfaces.hot(tl->xdgSurface) : nullptr;
    if (xdg && vh->geometryConfigureSerial != 0 && !vh->pendingGeometry.isEmpty()
        && static_cast<std::int32_t>(xdg->lastAckedSerial - vh->geometryConfigureSerial) < 0) {
        return vh->pendingGeometry;
    }
    return vh->geometry;
}

void Compositor::placeShownTab(ViewId viewId, RectI groupGeometry, OutputId groupOutput, WorkspaceId groupWorkspace,
                               bool skipAnimation)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return;
    }
    // The tab did not move with its group while it was hidden. It takes the workspace first, or the new output gives it
    // the one that shows.
    const OutputHot* const groupOh = m_outputs.hot(groupOutput);
    const OutputId output = groupOh && groupOh->enabled ? groupOutput : vh->output;
    RectI target = moveStateToOutput(viewId, vh->output, output);
    if (target.isEmpty()) {
        target = groupGeometry;
    } else if (!groupGeometry.isEmpty()) {
        // The group can have moved while the tab was hidden. The tab goes back to the place of its group.
        if (isViewFullscreen(viewId)) {
            vh->preFullscreenGeometry = groupGeometry;
        }
        if (isViewMaximized(viewId)) {
            vh->preMaximizedGeometry = groupGeometry;
        }
    }
    if (target.isEmpty() && vh->output != output) {
        if (const OutputHot* const outOh = m_outputs.hot(output)) {
            target = rectOnOutput(vh->geometry, m_outputs.hot(vh->output), *outOh);
        }
    }
    if (!isViewMaximized(viewId) && !isViewFullscreen(viewId)) {
        target = limitTabContent(viewId, target);
    }
    const bool willMoveGeometry = !target.isEmpty() && vh->geometry != target;
    OutputId resolvedOutput = tileOutput(viewId, output);
    if (!resolvedOutput.isValid() && !target.isEmpty()) {
        resolvedOutput = outputForFrame(target);
    }
    if (!resolvedOutput.isValid() && !willMoveGeometry) {
        resolvedOutput = output;
    }
    if (const OutputHot* const resolvedOh = m_outputs.hot(resolvedOutput); !resolvedOh || !resolvedOh->enabled) {
        resolvedOutput = vh->output;
    }
    // The workspaces that the user chose for this tab count, but not those of an output that it leaves.
    const auto isOnOutput = [this](WorkspaceId id, OutputId out) {
        const WorkspaceHot* const workspace = m_workspaces.hot(id);
        return workspace && workspace->output == out;
    };
    const ViewCold* const vc = m_views.cold(viewId);
    const bool keepsPins = vh->hasPinnedWorkspaces && vc
        && (m_workspaceConfig.mode != WorkspaceSwitchMode::PerOutput || isOnOutput(vh->workspace, resolvedOutput)
            || std::any_of(vc->pinnedWorkspaces.cbegin(), vc->pinnedWorkspaces.cend(), [&](WorkspaceId id) {
                   return isOnOutput(id, resolvedOutput);
               }));
    const bool groupWsMatchesOutput =
        m_workspaceConfig.mode != WorkspaceSwitchMode::PerOutput || isOnOutput(groupWorkspace, resolvedOutput);
    bool workspaceChanged =
        m_workspaces.alive(groupWorkspace) && groupWsMatchesOutput && !keepsPins && vh->workspace != groupWorkspace;
    if (workspaceChanged) {
        vh->workspace = groupWorkspace;
    }
    bool stateNotified = false;
    if (willMoveGeometry) {
        (void)setViewGeometryImpl(viewId, target, /*interactive=*/false, /*forceConfigure=*/true, skipAnimation,
                                  tileOutput(viewId, output), &stateNotified);
    } else {
        settleXwaylandTab(viewId, target);
        const OutputId prevOutput = vh->output;
        OutputId nextOutput = tileOutput(viewId, output);
        if (!nextOutput.isValid() && !target.isEmpty()) {
            nextOutput = outputForFrame(target);
        }
        if (!nextOutput.isValid()) {
            nextOutput = output;
        }
        if (const OutputHot* const nextOh = m_outputs.hot(nextOutput);
            nextOh && nextOh->enabled && nextOutput != prevOutput) {
            vh->output = nextOutput;
            const bool outputWsChanged = reconcileViewOutputWorkspaces(viewId, prevOutput);
            syncViewDecorations(viewId);
            (void)syncViewCrop(viewId);
            if (vh->surface.isValid()) {
                syncSurfaceTreeMoved(vh->surface);
            }
            notifyViewOutputChange(viewId, prevOutput, outputWsChanged);
            stateNotified = outputWsChanged;
        }
    }
    if (const ViewHot* const curVh = m_views.hot(viewId); curVh
        && m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput && !m_suppressWorkspaceReconcile
        && reconcileViewWorkspacesForOutput(viewId, curVh->output)) {
        syncViewVisibility(viewId);
        workspaceChanged = true;
        stateNotified = false;
    }
    if (workspaceChanged && !stateNotified && m_placementObserver.onViewStateChanged && m_views.alive(viewId)) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    // The place can change while the area of a state stays.
    if (const ViewHot* const shown = m_views.hot(viewId); shown && shown->mapped && shown->toplevel.isValid()) {
        m_xdgSessionManagement.onToplevelStateChanged(shown->toplevel, /*persistNow=*/true);
    }
}

bool Compositor::addViewToTabGroup(TabGroupId groupId, ViewId viewId)
{
    if (!m_tabGroups.alive(groupId)) {
        return false;
    }
    ViewHot* vh = m_views.hot(viewId);
    if (!vh || !vh->mapped) {
        return false;
    }
    if (vh->tabGroup == groupId) {
        return true;
    }
    if (m_placementObserver.onViewJoinedTabGroup && m_views.alive(viewId)) {
        m_placementObserver.onViewJoinedTabGroup(m_placementObserver.userData, viewId);
    }
    vh = m_views.hot(viewId);
    if (!vh || !vh->mapped || !m_tabGroups.alive(groupId)) {
        return false;
    }
    // Remove from any previous tab group BEFORE caching SlotMap pointers to groupId,
    // because dissolving the previous group calls SlotMap::erase (swap-and-pop).
    if (vh->tabGroup.isValid()) {
        (void)removeViewFromTabGroup(viewId);
    }

    TabGroupHot* gh = m_tabGroups.hot(groupId);
    TabGroupCold* gc = m_tabGroups.cold(groupId);
    vh = m_views.hot(viewId);
    if (!gh || !gc || !vh || !vh->mapped) {
        return false;
    }

    const RectI groupGeom = ownTabGroupGeometry(*gh);
    const TabFrames shownFrames = tabFrames(gh->activeView);
    const WorkspaceId groupWs = gh->workspace;
    bool groupFloating = vh->floating;
    bool groupFloatsWithoutChoice = vh->floatsWithoutChoice;
    bool groupHasTileGeometry = vh->hasTileGeometry;
    const OutputId groupOutput = ownTileOutput(gh->activeView);
    if (const ViewHot* const activeVh = gh->activeView.isValid() ? m_views.hot(gh->activeView) : nullptr) {
        groupFloating = activeVh->floating;
        groupFloatsWithoutChoice = activeVh->floatsWithoutChoice;
        groupHasTileGeometry = activeVh->hasZoneFrame || activeVh->hasTileGeometry;
        // The next frame is that of a tile or a zone, and not one of the window itself.
        vh->hasTileGeometry = vh->hasTileGeometry || groupHasTileGeometry;
    }
    if (!groupGeom.isEmpty() && vh->geometry != groupGeom) {
        (void)setViewGeometry(viewId, groupGeom, /*interactive=*/false, /*forceConfigure=*/true,
                              /*skipAnimation=*/false, groupOutput);
    }

    gh = m_tabGroups.hot(groupId);
    gc = m_tabGroups.cold(groupId);
    vh = m_views.hot(viewId);
    if (!gh || !gc || !vh || !vh->mapped || vh->tabGroup.isValid()) {
        return false;
    }
    const bool floatingChanged = (vh->floating != groupFloating);
    const bool workspaceChanged = (groupWs.isValid() && m_workspaces.alive(groupWs) && vh->workspace != groupWs);
    const TabFrames joinedFrames = tabFrames(viewId);
    vh->tabGroup = groupId;
    vh->floating = groupFloating;
    vh->floatsWithoutChoice = groupFloatsWithoutChoice;
    vh->hasTileGeometry = groupHasTileGeometry;
    if (floatingChanged) {
        if (XdgToplevelHot* const tl = vh->toplevel.isValid() ? m_xdgToplevels.hot(vh->toplevel) : nullptr) {
            tl->autoFloatedByDialog = false;
        }
        if (vh->surface.isValid()) {
            syncSurfaceBackgroundBlur(vh->surface);
        }
    }
    if (workspaceChanged) {
        vh->workspace = groupWs;
    }
    gc->views.push_back(viewId);
    gh->tabCount = static_cast<std::uint32_t>(gc->views.size());
    ++gh->indicatorCacheRevision;

    // Keep the newly added tab inactive unless group had no active view.
    if (!gh->activeView.isValid()) {
        gh->activeView = viewId;
    }
    const ViewId shown = gh->activeView;
    if (shown != viewId) {
        shareOutputReturn(viewId, shown);
        // The group keeps its frame, and the indicator takes its part from the windows.
        fitTabToFrame(shown, shownFrames);
        fitTabToFrame(viewId, TabFrames{shownFrames.place, joinedFrames.waitingArea});
        gc = m_tabGroups.cold(groupId);
        if (!gc) {
            return false;
        }
    }
    const std::vector<ViewId> members = gc->views;
    for (const ViewId member : members) {
        if (ViewHot* const mvh = m_views.hot(member)) {
            ++mvh->titlebarCacheRevision;
        }
        syncViewVisibility(member);
    }
    damageAllOutputs();
    if ((floatingChanged || workspaceChanged) && m_placementObserver.onViewStateChanged && m_views.alive(viewId)) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    if (m_placementObserver.onTabGroupsChanged) {
        m_placementObserver.onTabGroupsChanged(m_placementObserver.userData);
    }
    if (m_scriptingObserver.onTabGroupChanged && !m_shuttingDown) {
        m_scriptingObserver.onTabGroupChanged(m_scriptingObserver.userData);
    }
    return true;
}

void Compositor::passMinimizedState(ViewId leaving)
{
    const ViewHot* const vh = m_views.hot(leaving);
    const TabGroupHot* const group = vh ? m_tabGroups.hot(vh->tabGroup) : nullptr;
    const TabGroupCold* const tabs = group ? m_tabGroups.cold(vh->tabGroup) : nullptr;
    if (!tabs) {
        return;
    }
    if (group->activeView != leaving) {
        const ViewHot* const shown = m_views.hot(group->activeView);
        if (shown && !shown->minimized) {
            (void)setViewMinimized(leaving, false);
        }
        return;
    }
    const auto next = std::ranges::find_if(tabs->views, [leaving](ViewId tab) {
        return tab != leaving;
    });
    if (next != tabs->views.end()) {
        (void)setViewMinimized(*next, vh->minimized);
    }
}

bool Compositor::removeViewFromTabGroup(ViewId viewId)
{
    passMinimizedState(viewId);
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->tabGroup.isValid()) {
        return false;
    }
    const TabGroupId gid = vh->tabGroup;
    TabGroupHot* gh = m_tabGroups.hot(gid);
    TabGroupCold* gc = m_tabGroups.cold(gid);
    const TabFrames ownFrames = tabFrames(viewId);
    const RectI groupFrame = gh ? tabFrames(gh->activeView).place : RectI{};
    // The insets of a group with two tabs end for both of them.
    RectI otherArea;
    if (gc && gc->views.size() == 2) {
        otherArea = tabFrames(gc->views.front() == viewId ? gc->views.back() : gc->views.front()).waitingArea;
    }
    const ViewId shownBefore = gh ? gh->activeView : ViewId{};
    const ViewHot* const shownBeforeVh = m_views.hot(shownBefore);
    const TabPlace shownBeforePlace = tabPlace(shownBefore);
    const OutputId placeOutput = shownBeforePlace.output;
    const WorkspaceId placeWorkspace = shownBeforePlace.workspace;
    // The first tab has the zone of the group and takes it along.
    const bool inZone = shownBeforeVh && shownBeforeVh->hasZoneFrame;
    const bool isFirst = gc && !gc->views.empty() && gc->views.front() == viewId;
    if (inZone && gc) {
        // Each tab that shows next takes the frame of the group, which is that of a tile or a zone.
        for (const ViewId tab : gc->views) {
            if (ViewHot* const tabVh = m_views.hot(tab)) {
                tabVh->hasTileGeometry = true;
            }
        }
    }
    vh->tabGroup = {};
    if (!groupFrame.isEmpty() && !ownFrames.place.isEmpty()) {
        // The next lines fit the tab to a frame with this border.
        vh->hasZoneFrame = inZone && isFirst;
    }
    if (shownBefore != viewId) {
        // The tab did not move with its group while it was hidden, so it takes the place of now.
        RectI frame = groupFrame;
        if (frame.isEmpty()) {
            // The tab that shows opened maximized or fullscreen. This tab keeps its own place, on the output of now.
            const OutputHot* const from = m_outputs.hot(vh->output);
            const OutputHot* const to = m_outputs.hot(placeOutput);
            frame = to && vh->output != placeOutput && !ownFrames.place.isEmpty()
                ? rectOnOutput(ownFrames.place, from, *to)
                : ownFrames.place;
        }
        if (vh->mapped) {
            placeShownTab(viewId, placeGeometry(viewId, frame), placeOutput, placeWorkspace, /*skipAnimation=*/true);
        } else if (m_outputs.alive(placeOutput)) {
            // The tab closes where its group is, so it opens there again.
            (void)moveStateToOutput(viewId, vh->output, placeOutput);
            vh->output = placeOutput;
            if (m_workspaces.alive(placeWorkspace) && !vh->hasPinnedWorkspaces) {
                vh->workspace = placeWorkspace;
            }
        }
        fitTabToFrame(viewId, TabFrames{frame, ownFrames.waitingArea});
    } else {
        fitTabToFrame(viewId, ownFrames);
    }
    gh = m_tabGroups.hot(gid);
    gc = m_tabGroups.cold(gid);
    if (!gh || !gc) {
        syncViewVisibility(viewId);
        return true;
    }

    const TabPlace groupPlace = tabPlace(gh->activeView);
    const OutputId groupOutput = groupPlace.output;
    const WorkspaceId groupWorkspace = groupPlace.workspace;
    gc->views.erase(std::remove(gc->views.begin(), gc->views.end(), viewId), gc->views.end());
    gh->tabCount = static_cast<std::uint32_t>(gc->views.size());

    if (gc->views.size() <= 1) {
        // Dissolve single-view or empty tab group cleanly.
        const std::vector<ViewId> remaining = gc->views;
        for (const ViewId rem : remaining) {
            if (m_hoveredTabView == rem) {
                m_hoveredTabView = ViewId{};
                m_hoveredTabIndex = -1;
                m_hoveredTabClose = false;
            }
            if (ViewHot* const rvh = m_views.hot(rem)) {
                rvh->tabGroup = {};
                rvh->hoveredTabIndex = -1;
                rvh->hoveredTabClose = false;
                ++rvh->titlebarCacheRevision;
            }
        }
        if (m_hoveredTabView == viewId) {
            m_hoveredTabView = ViewId{};
            m_hoveredTabIndex = -1;
            m_hoveredTabClose = false;
        }
        if (ViewHot* const removedVh = m_views.hot(viewId)) {
            removedVh->hoveredTabIndex = -1;
            removedVh->hoveredTabClose = false;
            ++removedVh->titlebarCacheRevision;
        }
        m_tabGroups.erase(gid);
        syncViewVisibility(viewId);
        for (const ViewId rem : remaining) {
            if (ViewHot* const rvh = m_views.hot(rem); rvh && !groupFrame.isEmpty()) {
                rvh->hasZoneFrame = inZone && !isFirst;
            }
            if (waitingPlace(rem).isEmpty()) {
                // The next line gives the view this place. A place that waits stays until fitTabToFrame().
                shiftGrabStart(rem, ownGeometry(rem), placeGeometry(rem, groupFrame));
            }
            placeShownTab(rem, placeGeometry(rem, groupFrame), groupOutput, groupWorkspace, /*skipAnimation=*/false);
            fitTabToFrame(rem, TabFrames{groupFrame, otherArea});
            syncViewVisibility(rem);
        }
    } else {
        const bool activeChanged = (gh->activeView == viewId);
        if (activeChanged) {
            gh->activeView = gc->views.front();
            if (ViewHot* const nextVh = m_views.hot(gh->activeView)) {
                if (!groupFrame.isEmpty()) {
                    nextVh->hasZoneFrame = inZone && !isFirst;
                }
                const RectI place = placeGeometry(gh->activeView, groupFrame);
                gh->geometry = place.isEmpty() ? nextVh->geometry : place;
            }
            if (groupWorkspace.isValid() && m_workspaces.alive(groupWorkspace)) {
                gh->workspace = groupWorkspace;
            }
        }
        ++gh->indicatorCacheRevision;
        const ViewId newActive = gh->activeView;
        const std::vector<ViewId> members = gc->views;
        if (activeChanged && newActive.isValid()) {
            keepTabFrameSize(newActive, groupFrame);
            placeShownTab(newActive, placeGeometry(newActive, groupFrame), groupOutput, groupWorkspace,
                          /*skipAnimation=*/false);
            if (TabGroupHot* const refreshedGh = m_tabGroups.hot(gid)) {
                if (const ViewHot* const shownVh = m_views.hot(newActive);
                    shownVh && shownVh->workspace.isValid() && m_workspaces.alive(shownVh->workspace)) {
                    refreshedGh->workspace = shownVh->workspace;
                }
            }
        }
        if (m_hoveredTabView == viewId) {
            m_hoveredTabView = ViewId{};
            m_hoveredTabIndex = -1;
            m_hoveredTabClose = false;
        }
        if (ViewHot* const removedVh = m_views.hot(viewId)) {
            removedVh->hoveredTabIndex = -1;
            removedVh->hoveredTabClose = false;
            ++removedVh->titlebarCacheRevision;
        }
        syncViewVisibility(viewId);
        for (const ViewId member : members) {
            if (m_hoveredTabView == member) {
                m_hoveredTabView = ViewId{};
                m_hoveredTabIndex = -1;
                m_hoveredTabClose = false;
            }
            if (ViewHot* const mvh = m_views.hot(member)) {
                mvh->hoveredTabIndex = -1;
                mvh->hoveredTabClose = false;
                ++mvh->titlebarCacheRevision;
            }
            syncViewVisibility(member);
        }
        if (m_input.activeView() == viewId && newActive.isValid()) {
            focusView(newActive);
        }
    }

    damageAllOutputs();
    if (m_placementObserver.onTabGroupsChanged) {
        m_placementObserver.onTabGroupsChanged(m_placementObserver.userData);
    }
    if (m_scriptingObserver.onTabGroupChanged && !m_shuttingDown) {
        m_scriptingObserver.onTabGroupChanged(m_scriptingObserver.userData);
    }
    return true;
}

bool Compositor::activateTabInGroup(TabGroupId groupId, ViewId viewId)
{
    if (const ViewHot* const next = m_views.hot(viewId); next && next->tabGroup == groupId) {
        endFreeResizeBeforeTab(viewId);
        // A tab can have the minimized state from a time when it showed, or from before it joined. The group shows now.
        const TabGroupHot* const group = m_tabGroups.hot(groupId);
        const ViewHot* const shown = group ? m_views.hot(group->activeView) : nullptr;
        if (shown && !shown->minimized) {
            (void)setViewMinimized(viewId, false);
        }
    }
    TabGroupHot* const gh = m_tabGroups.hot(groupId);
    TabGroupCold* const gc = m_tabGroups.cold(groupId);
    if (!gh || !gc) {
        return false;
    }
    if (std::find(gc->views.begin(), gc->views.end(), viewId) == gc->views.end()) {
        return false;
    }
    if (gh->activeView == viewId) {
        return true;
    }

    const ViewId prevActive = gh->activeView;
    const auto prevIt = std::find(gc->views.begin(), gc->views.end(), prevActive);
    const auto nextIt = std::find(gc->views.begin(), gc->views.end(), viewId);
    const bool reversedTab = (prevIt != gc->views.end() && nextIt != gc->views.end() && nextIt < prevIt);
    // The tabs can have different insets, so the group keeps its frame and not the geometry of its content.
    const RectI groupFrame = tabFrames(prevActive).place;
    const TabPlace groupPlace = tabPlace(prevActive);
    if (ViewHot* const nextVh = m_views.hot(viewId); nextVh && !groupFrame.isEmpty()) {
        const ViewHot* const prevVh = m_views.hot(prevActive);
        nextVh->hasZoneFrame = prevVh && prevVh->hasZoneFrame;
    }
    const RectI groupGeom = placeGeometry(viewId, groupFrame);
    const OutputId groupOutput = groupPlace.output;
    const WorkspaceId groupWorkspace = groupPlace.workspace;
    if (const ViewHot* const nextVh = m_views.hot(viewId)) {
        gh->geometry = groupGeom.isEmpty() ? nextVh->geometry : groupGeom;
    }
    if (groupWorkspace.isValid() && m_workspaces.alive(groupWorkspace)) {
        gh->workspace = groupWorkspace;
    }
    keepTabFrameSize(viewId, groupFrame);
    const std::vector<ViewId> members = gc->views;
    startTabSwitch(prevActive, viewId, reversedTab);
    gh->activeView = viewId;
    ++gh->indicatorCacheRevision;
    m_layoutTransactions.cancelView(*this, prevActive, /*getsTarget=*/false);

    placeShownTab(viewId, groupGeom, groupOutput, groupWorkspace, /*skipAnimation=*/true);
    if (const ViewHot* const shownVh = m_views.hot(viewId)) {
        for (TabSwitchState& ts : m_tabSwitches) {
            if (ts.incomingView == viewId) {
                ts.incomingPlace = shownVh->geometry;
            }
        }
    }
    if (TabGroupHot* const refreshedGh = m_tabGroups.hot(groupId)) {
        if (const ViewHot* const shownVh = m_views.hot(viewId);
            shownVh && shownVh->workspace.isValid() && m_workspaces.alive(shownVh->workspace)) {
            refreshedGh->workspace = shownVh->workspace;
        }
    }
    for (const ViewId member : members) {
        if (m_hoveredTabView == member) {
            m_hoveredTabView = ViewId{};
            m_hoveredTabIndex = -1;
            m_hoveredTabClose = false;
        }
        if (ViewHot* const mvh = m_views.hot(member)) {
            mvh->hoveredTabIndex = -1;
            mvh->hoveredTabClose = false;
            ++mvh->titlebarCacheRevision;
            syncViewVisibility(member);
        }
    }
    raiseView(viewId);
    focusView(viewId);
    damageAllOutputs();
    if (m_placementObserver.onTabGroupsChanged) {
        m_placementObserver.onTabGroupsChanged(m_placementObserver.userData);
    }
    if (m_scriptingObserver.onTabGroupChanged && !m_shuttingDown) {
        m_scriptingObserver.onTabGroupChanged(m_scriptingObserver.userData);
    }
    (void)tryCompleteLayoutTransaction(currentMonotonicNs());
    return true;
}

ExclusiveInsets Compositor::tabStrip(const ViewHot& vh) const noexcept
{
    const std::int32_t inset = tabIndicatorInset(vh);
    ExclusiveInsets strip;
    (m_tabIndicatorConfig.edge == TabIndicatorEdge::Left ? strip.left : strip.top) = inset;
    return strip;
}

RectI Compositor::askedTabContent(const ViewHot& vh) const noexcept
{
    if (vh.tabWidth.place <= 0 || vh.tabHeight.place <= 0) {
        return {};
    }
    const ExclusiveInsets strip = tabStrip(vh);
    return RectI{0, 0, std::max(1, vh.tabWidth.place - strip.left), std::max(1, vh.tabHeight.place - strip.top)};
}

Compositor::TabSides Compositor::belongsToTabPlace(ViewId viewId, const RectI& own) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    const RectI asked = vh ? askedTabContent(*vh) : RectI{};
    if (asked.isEmpty() || own.isEmpty()) {
        return {};
    }
    const RectI limited = clampRectToSizeHints(asked, effectiveViewSizeHints(viewId));
    return TabSides{
        .width = own.width == asked.width || own.width == limited.width || own.width == vh->tabWidth.content,
        .height = own.height == asked.height || own.height == limited.height || own.height == vh->tabHeight.content};
}

RectI Compositor::tabFrameOf(ViewId viewId, const RectI& own) const noexcept
{
    RectI frame = placeFrame(viewId, own);
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || frame.isEmpty()) {
        return frame;
    }
    // A client can keep its minimum size, or round the size down to its own steps. The window must not grow or shrink
    // each time that it gets and loses a tab, so the place that was chosen counts, and not the size of the client.
    const ExclusiveInsets strip = tabStrip(*vh);
    const TabSides belongs = belongsToTabPlace(viewId, own);
    if (belongs.width) {
        frame.width += vh->tabWidth.place - strip.left - own.width;
    }
    if (belongs.height) {
        frame.height += vh->tabHeight.place - strip.top - own.height;
    }
    return frame;
}

Compositor::TabFrames Compositor::tabFrames(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return {};
    }
    const LayoutTransactionEntry* const entry = m_layoutTransactions.entryFor(viewId);
    const bool hasLiveWaitingOutput =
        entry && (tileOutput(viewId, entry->output).isValid() || outputForFrame(entry->targetGeometry).isValid());
    const TabGroupHot* const group = m_tabGroups.hot(vh->tabGroup);
    RectI own;
    if (entry && !hasLiveWaitingOutput) {
        // Ignore a waiting layout whose target output is disabled or removed, so tabFrames() agrees with tabPlace().
        if (isViewFullscreen(viewId)) {
            own = vh->preFullscreenGeometry;
        } else if (isViewMaximized(viewId)) {
            own = vh->preMaximizedGeometry;
        } else if (!vh->waitsForClientSize()) {
            own = vh->geometry;
        }
        if (own.isEmpty() && group && group->activeView == viewId && vh->geometry.isEmpty()) {
            own = group->geometry;
        }
    } else {
        own = group && group->activeView == viewId ? ownTabGroupGeometry(*group) : ownGeometry(viewId);
    }
    TabFrames frames;
    frames.place = tabFrameOf(viewId, own);
    if (hasLiveWaitingOutput) {
        if (!entry->placeFrame.isEmpty()) {
            // The target has the limits of the client in it, and the frame has not.
            frames.place = entry->placeFrame;
        }
        if (isViewMaximized(viewId)) {
            frames.waitingArea = contentToFrameGeometry(viewId, entry->targetGeometry);
        }
    }
    return frames;
}

Compositor::TabPlace Compositor::tabPlace(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return {};
    }
    const auto liveEnabledOutput = [this](OutputId id) noexcept -> OutputId {
        const OutputHot* const oh = m_outputs.hot(id);
        return oh && oh->enabled ? id : OutputId{};
    };
    OutputId output = liveEnabledOutput(vh->fullscreenHomeOutput);
    if (!output.isValid()) {
        output = liveEnabledOutput(vh->output);
    }
    if (const LayoutTransactionEntry* const entry = m_layoutTransactions.entryFor(viewId)) {
        const OutputId ofTile = tileOutput(viewId, entry->output);
        const OutputId waitingOutput = ofTile.isValid() ? ofTile : outputForFrame(entry->targetGeometry);
        if (waitingOutput.isValid()) {
            output = waitingOutput;
        }
    }
    WorkspaceId workspace = vh->workspace;
    if (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput && output.isValid()) {
        const WorkspaceHot* const wh = m_workspaces.hot(workspace);
        if (!wh || wh->output != output) {
            if (const WorkspaceId targetWs = activeWorkspaceForOutput(output); targetWs.isValid()) {
                workspace = targetWs;
            }
        }
    }
    return TabPlace{.output = output, .workspace = workspace};
}

RectI Compositor::ownFrame(ViewId viewId) const noexcept
{
    return tabFrameOf(viewId, ownGeometry(viewId));
}

void Compositor::keepTabFrameSize(ViewId viewId, const RectI& frame) noexcept
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return;
    }
    const bool keeps = vh->tabGroup.isValid() && !frame.isEmpty();
    // The strip stays in the size. The frame can be smaller than the strip, and it must not grow with each group.
    const ExclusiveInsets insets = decorationInsetsFor(*vh, hasTileFrame(viewId), /*maximized=*/false);
    const ExclusiveInsets strip = tabStrip(*vh);
    const std::int32_t width = std::max(1, frame.width - insets.left - insets.right + strip.left);
    const std::int32_t height = std::max(1, frame.height - insets.top - insets.bottom + strip.top);
    const auto keep = [keeps](TabSize& tab, TabSize& start, bool isGrabbed, std::int32_t size) {
        const std::int32_t next = keeps ? size : 0;
        if (tab.place == next) {
            return;
        }
        tab = TabSize{.place = next, .before = keeps ? tab.before : 0};
        if (isGrabbed && keeps) {
            // The start of the grab has the place of another group. Without a group it is still that of the window.
            start = TabSize{};
        }
    };
    const bool isGrabbed = m_interactiveGrab.view == viewId;
    keep(vh->tabWidth, m_interactiveGrab.startTabWidth, isGrabbed, width);
    keep(vh->tabHeight, m_interactiveGrab.startTabHeight, isGrabbed, height);
}

void Compositor::requestTabSize(ViewId viewId, const RectI& requested) noexcept
{
    ViewHot* const vh = m_views.hot(viewId);
    // The area of a state is not the place in the group.
    if (!vh || requested.isEmpty() || isViewMaximized(viewId) || isViewFullscreen(viewId)) {
        return;
    }
    const ExclusiveInsets strip = tabStrip(*vh);
    const TabSides belongs = belongsToTabPlace(viewId, requested);
    const auto request = [](TabSize& tab, bool belongsToPlace, std::int32_t stripSize, std::int32_t drawn,
                            std::int32_t size) {
        if (tab.place == 0) {
            return;
        }
        if (belongsToPlace && size == drawn) {
            // A view that only moves gets no question, so its client gives no answer.
            return;
        }
        if (size != tab.content) {
            tab.before = tab.content > 0 ? tab.content : drawn;
        }
        if (!belongsToPlace) {
            tab.place = size + stripSize;
            tab.content = size;
        }
        tab.settled = false;
    };
    request(vh->tabWidth, belongs.width, strip.left, vh->geometry.width, requested.width);
    request(vh->tabHeight, belongs.height, strip.top, vh->geometry.height, requested.height);
    settleXwaylandTab(viewId, requested);
}

void Compositor::settleXwaylandTab(ViewId viewId, const RectI& content) noexcept
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->isXwayland || content.isEmpty() || isViewMaximized(viewId) || isViewFullscreen(viewId)) {
        return;
    }
    const auto settle = [](TabSize& tab, std::int32_t size) {
        if (tab.place > 0) {
            tab.content = size;
            tab.settled = true;
        }
    };
    settle(vh->tabWidth, content.width);
    settle(vh->tabHeight, content.height);
}

RectI Compositor::limitTabContent(ViewId viewId, const RectI& place) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    return vh && vh->isXwayland && !place.isEmpty() ? clampRectToSizeHints(place, effectiveViewSizeHints(viewId))
                                                    : place;
}

RectI Compositor::takeTabPlace(ViewId viewId, const RectI& place) noexcept
{
    if (const ViewHot* const vh = m_views.hot(viewId); vh && vh->tabGroup.isValid() && !place.isEmpty()) {
        keepTabFrameSize(viewId, tabFrameOf(viewId, place));
    }
    return limitTabContent(viewId, place);
}

RectI Compositor::takeWaitingPlace(ViewId viewId) noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    const LayoutTransactionEntry* const entry = m_layoutTransactions.entryFor(viewId);
    if (!vh || !entry || !vh->tabGroup.isValid() || entry->placeFrame.isEmpty()) {
        return waitingPlace(viewId);
    }
    // The target has the limits of the client in it, and the frame has not.
    keepTabFrameSize(viewId, entry->placeFrame);
    return placeGeometry(viewId, entry->placeFrame);
}

void Compositor::takeXwaylandTabSize(ViewId viewId, const RectI& size) noexcept
{
    ViewHot* const vh = m_views.hot(viewId);
    // An open layout settles the size when it applies.
    if (!vh || size.isEmpty() || isViewMaximized(viewId) || isViewFullscreen(viewId)
        || m_layoutTransactions.entryFor(viewId)) {
        return;
    }
    const ExclusiveInsets strip = tabStrip(*vh);
    const TabSides belongs = belongsToTabPlace(viewId, size);
    const auto take = [](TabSize& tab, bool belongsToPlace, std::int32_t next, std::int32_t stripSize) {
        if (tab.place == 0 || (tab.settled && next == tab.content)) {
            return;
        }
        // An X11 client first gets the new size, and can then ask for the size of before. That is a refusal, and not a
        // size that it chose.
        if (tab.settled && !belongsToPlace && next != tab.before) {
            tab.place = next + stripSize;
        }
        if (tab.settled) {
            tab.before = 0;
        }
        tab.content = next;
        tab.settled = true;
    };
    take(vh->tabWidth, belongs.width, size.width, strip.left);
    take(vh->tabHeight, belongs.height, size.height, strip.top);
}

void Compositor::takeTabSize(ViewId viewId, bool acknowledged, bool drew) noexcept
{
    ViewHot* const vh = m_views.hot(viewId);
    const XdgToplevelHot* const tl = vh ? m_xdgToplevels.hot(vh->toplevel) : nullptr;
    const XdgSurfaceHot* const xdg = tl ? m_xdgSurfaces.hot(tl->xdgSurface) : nullptr;
    // A frame from before the acknowledgement has the old size, and the area of a state is not the place in the group.
    if (!xdg || vh->geometry.isEmpty() || isViewMaximized(viewId) || isViewFullscreen(viewId)
        || static_cast<std::int32_t>(xdg->lastAckedSerial - vh->geometryConfigureSerial) < 0
        || (!acknowledged && m_layoutTransactions.entryFor(viewId))) {
        return;
    }
    const ExclusiveInsets strip = tabStrip(*vh);
    const RectI asked = askedTabContent(*vh);
    const RectI limited = clampRectToSizeHints(asked, effectiveViewSizeHints(viewId));
    const auto take = [acknowledged, drew](TabSize& tab, std::int32_t size, std::int32_t stripSize,
                                           std::int32_t askedSize, std::int32_t limitedSize) {
        if (tab.place == 0 || (tab.settled && size == tab.content)) {
            return;
        }
        if (!tab.settled) {
            if (size == askedSize || size == limitedSize) {
                tab.content = size;
                tab.settled = true;
                return;
            }
            // The answer can come after the acknowledgement, and in several steps. Each of them is nearer to the size
            // asked for. A client that draws the same size again stays at it.
            if (acknowledged || tab.content == 0 || std::abs(size - askedSize) < std::abs(tab.content - askedSize)) {
                tab.content = size;
                return;
            }
            if (size == tab.content) {
                tab.settled = drew;
                return;
            }
        }
        // The client chose this size itself.
        tab = TabSize{.place = size + stripSize, .content = size, .settled = true};
    };
    take(vh->tabWidth, vh->geometry.width, strip.left, asked.width, limited.width);
    take(vh->tabHeight, vh->geometry.height, strip.top, asked.height, limited.height);
}

void Compositor::fitTabToFrame(ViewId viewId, const TabFrames& frames, bool skipAnimation)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return;
    }
    keepTabFrameSize(viewId, frames.place);
    const RectI place = placeGeometry(viewId, frames.place);
    const bool inState = isViewMaximized(viewId) || isViewFullscreen(viewId);
    if (!vh->mapped) {
        // The view closes, and its session keeps this place.
        if (inState) {
            storePlace(viewId, place);
            if (vh->isXwayland && isViewMaximized(viewId) && !isViewFullscreen(viewId)) {
                // An X11 window stays maximized for its next map, without the strip and on the output of now.
                if (const RectI area = maximizedGeometryFor(viewId); !area.isEmpty()) {
                    placeUnmappedView(*vh, area, /*isStateGeometry=*/true);
                }
            }
        } else if (!place.isEmpty()) {
            placeUnmappedView(*vh, limitTabContent(viewId, place), vh->geometryIsState);
        }
        return;
    }
    shiftGrabStart(viewId, ownGeometry(viewId), place);
    if (const LayoutTransactionEntry* const entry = m_layoutTransactions.entryFor(viewId)) {
        // A layout waits for the client with the insets of before. The new target takes the place of the old one, and
        // the other windows of the layout keep theirs.
        const LayoutTransactionTarget target{
            .view = viewId,
            .targetGeometry = inState ? frameToContentGeometry(viewId, frames.waitingArea) : place,
            .resizing = entry->resizing,
            .placeFrame = frames.place,
            .output = entry->output,
        };
        const RectI wanted = inState ? target.targetGeometry
                                     : clampRectToSizeHints(target.targetGeometry, effectiveViewSizeHints(viewId));
        const bool isSame =
            wanted == entry->targetGeometry && (entry->placeFrame.isEmpty() || entry->placeFrame == target.placeFrame);
        const std::uint64_t nowNs = currentMonotonicNs();
        // An unchanged target keeps the commit that waits for the other windows.
        if (!isSame && m_layoutTransactions.replaceTarget(*this, target, nowNs)) {
            (void)tryCompleteLayoutTransaction(nowNs);
        }
    } else {
        if (inState) {
            storePlace(viewId, place);
        } else if (const RectI target = limitTabContent(viewId, place); !target.isEmpty() && vh->geometry != target) {
            (void)setViewGeometry(viewId, target, /*interactive=*/false, /*forceConfigure=*/true, skipAnimation,
                                  ownTileOutput(viewId));
        } else {
            settleXwaylandTab(viewId, target);
        }
        if (isViewMaximized(viewId)) {
            (void)clampMappedViewToOutputUsableArea(viewId);
        }
    }
    notifyViewSizeHintsChanged(viewId);
}

void Compositor::setViewZoneFrame(ViewId viewId, bool hasZone, bool fits)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || vh->hasZoneFrame == hasZone) {
        return;
    }
    const bool hadTileFrame = hasTileFrame(viewId);
    const TabFrames frames = tabFrames(viewId);
    vh->hasZoneFrame = hasZone;
    if (hasTileFrame(viewId) == hadTileFrame) {
        return;
    }
    if (fits && vh->mapped && !frames.place.isEmpty()) {
        fitTabToFrame(viewId, frames, /*skipAnimation=*/true);
    }
    if (!fits) {
        // The configure of the next geometry carries the tiled states.
        holdTiledStates(viewId);
    }
    syncViewDecorations(viewId);
    if (!fits) {
        releaseTiledStates(viewId);
    }
}

ViewId Compositor::shownTabFor(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    const TabGroupHot* const gh = vh && vh->tabGroup.isValid() ? m_tabGroups.hot(vh->tabGroup) : nullptr;
    return gh && gh->activeView.isValid() ? gh->activeView : viewId;
}

bool Compositor::cycleTabInGroup(TabGroupId groupId, std::int32_t delta)
{
    const TabGroupHot* const gh = m_tabGroups.hot(groupId);
    const TabGroupCold* const gc = m_tabGroups.cold(groupId);
    if (!gh || !gc || gc->views.size() < 2) {
        return false;
    }
    auto it = std::find(gc->views.begin(), gc->views.end(), gh->activeView);
    const std::ptrdiff_t idx = (it != gc->views.end()) ? std::distance(gc->views.begin(), it) : 0;
    const auto n = static_cast<std::ptrdiff_t>(gc->views.size());
    const std::ptrdiff_t nextIdx = ((idx + delta) % n + n) % n;
    return activateTabInGroup(groupId, gc->views[static_cast<std::size_t>(nextIdx)]);
}

ViewId Compositor::findTabDropTarget(ViewId draggedView, double globalX, double globalY) const
{
    if (m_sessionLocked || !draggedView.isValid()) {
        return {};
    }
    const ViewHot* const dragVh = m_views.hot(draggedView);
    if (!dragVh || !dragVh->mapped || isRuleShieldedView(draggedView)) {
        return {};
    }
    const TabGroupId draggedGroup = dragVh->tabGroup;
    const std::int32_t px = static_cast<std::int32_t>(std::floor(globalX));
    const std::int32_t py = static_cast<std::int32_t>(std::floor(globalY));
    std::vector<RectI> segments;
    for (auto it = m_stackingOrder.rbegin(); it != m_stackingOrder.rend(); ++it) {
        const ViewId cand = *it;
        if (cand == draggedView || !isViewVisibleOnActiveWorkspace(cand)) {
            continue;
        }
        const ViewHot* const cvh = m_views.hot(cand);
        if (!cvh || !cvh->mapped || cvh->minimized || !isViewShownAt(cand, globalX, globalY)) {
            continue;
        }
        if (draggedGroup.isValid() && cvh->tabGroup == draggedGroup) {
            continue;
        }
        const RectI frame = viewFrameGeometry(cand);
        const bool eligible = !isViewFullscreen(cand) && !isRuleShieldedView(cand);
        if (eligible) {
            if (cvh->tabGroup.isValid()) {
                RectI barRect;
                if (computeTabIndicatorLayout(cvh->tabGroup, barRect, segments) && barRect.contains(px, py)) {
                    return cand;
                }
            }
            if (!frame.isEmpty()) {
                const ExclusiveInsets ins = viewDecorationInsets(cand);
                const std::int32_t dropBandHeight = std::min(frame.height, std::max<std::int32_t>(ins.top, 36));
                const RectI dropZone{frame.x, frame.y, frame.width, dropBandHeight};
                if (dropZone.contains(px, py)) {
                    return cand;
                }
            }
        }
        // Stop at the topmost visible window covering the pointer so occluded windows behind it are never targeted.
        if (!frame.isEmpty() && frame.contains(px, py)) {
            return {};
        }
    }
    return {};
}

bool Compositor::canMergeViews(ViewId draggedView, ViewId targetView) const noexcept
{
    const ViewHot* const dragVh = m_views.hot(draggedView);
    const ViewHot* const targetVh = m_views.hot(targetView);
    return draggedView != targetView && dragVh && dragVh->mapped && targetVh && targetVh->mapped
        && !isViewFullscreen(draggedView) && !isViewFullscreen(targetView) && !isRuleShieldedView(draggedView)
        && !isRuleShieldedView(targetView);
}

bool Compositor::mergeViewOrGroupIntoTarget(ViewId draggedView, ViewId targetView)
{
    if (!canMergeViews(draggedView, targetView)) {
        return false;
    }
    const ViewHot* const dragVh = m_views.hot(draggedView);
    const ViewHot* const targetVh = m_views.hot(targetView);
    if (dragVh->tabGroup.isValid() && dragVh->tabGroup == targetVh->tabGroup) {
        return true;
    }

    // Collect all views to move before modifying groups (handles dragging a whole group onto another).
    std::vector<ViewId> toAttach;
    if (dragVh->tabGroup.isValid()) {
        if (const TabGroupCold* const gc = m_tabGroups.cold(dragVh->tabGroup)) {
            toAttach = gc->views;
        }
    }
    if (toAttach.empty()) {
        toAttach.push_back(draggedView);
    }

    TabGroupId targetGroup = targetVh->tabGroup;
    const bool createdTargetGroup = !targetGroup.isValid();
    if (createdTargetGroup) {
        targetGroup = createTabGroup(targetView);
        if (!targetGroup.isValid()) {
            return false;
        }
    }

    bool attachedAny = false;
    for (const ViewId vid : toAttach) {
        if (vid == targetView || !m_views.alive(vid)) {
            continue;
        }
        if (addViewToTabGroup(targetGroup, vid)) {
            attachedAny = true;
        }
    }
    if (!attachedAny) {
        if (createdTargetGroup) {
            (void)removeViewFromTabGroup(targetView);
        }
        return false;
    }
    (void)activateTabInGroup(targetGroup, draggedView);
    return true;
}

void Compositor::snapOverviewAnimationToTarget()
{
    if (!m_workspaceStream.overviewAnimating) {
        return;
    }
    destroyMotionTrack(m_workspaceStream.motionTrackId);
    m_workspaceStream.overviewAnimating = false;
    m_workspaceStream.overviewProgress = m_workspaceStream.overviewActive ? 1.0f : 0.0f;
    m_workspaceStream.overviewStartProgress = m_workspaceStream.overviewProgress;
    m_workspaceStream.overviewTargetProgress = m_workspaceStream.overviewProgress;
    m_workspaceStream.progress = m_workspaceStream.overviewProgress;
    if (!m_workspaceStream.overviewActive && m_workspaceStream.mode == WorkspaceStreamMode::Overview) {
        m_workspaceStream.mode = WorkspaceStreamMode::None;
        updatePointerAfterOverview();
    } else {
        // A drag that ended during the zoom asked no overlay.
        refreshPointerOverOverlay();
    }
    refreshOverviewHover();
    damageAllOutputs();
}

void Compositor::resetOverviewState() noexcept
{
    m_workspaceStream.overviewActive = false;
    m_workspaceStream.overviewAnimating = false;
    m_workspaceStream.overviewInteractive = false;
    m_workspaceStream.overviewProgress = 0.0f;
    m_workspaceStream.overviewStartProgress = 0.0f;
    m_workspaceStream.overviewTargetProgress = 0.0f;
    m_workspaceStream.overviewStartTimeNs = 0;
    m_workspaceStream.overviewDurationNs = 0;
    m_workspaceStream.overviewOriginalWorkspace = {};
    m_workspaceStream.overviewSelectedWorkspace = {};
    m_workspaceStream.overviewHoveredWorkspace = {};
    m_workspaceStream.overviewHoveredArrow = 0;
    m_workspaceStream.overviewHoveredZone = -1;
    m_workspaceStream.overviewHoveredView = {};
    m_workspaceStream.overviewRenamedWorkspace = {};
    m_workspaceStream.overviewRenamedOutput = {};
    m_workspaceStream.overviewMenuView = {};
    m_workspaceStream.overviewMenuOutput = {};
    m_overviewTouch = OverviewTouchState{};
    clearOverviewCursor();
}

OutputId Compositor::overviewFocusOutput() const noexcept
{
    // A menu or the controls of an output have the keyboard, so the pointer does not choose one.
    if (const OutputHot* const oh = m_outputs.hot(m_workspaceStream.overviewMenuOutput); oh && oh->enabled) {
        return m_workspaceStream.overviewMenuOutput;
    }
    if (const OutputHot* const oh = m_outputs.hot(m_workspaceStream.overviewControlsOutput); oh && oh->enabled) {
        return m_workspaceStream.overviewControlsOutput;
    }
    const double px = m_input.pointerX();
    const double py = m_input.pointerY();
    if (std::isfinite(px) && std::isfinite(py)) {
        const auto gx = static_cast<std::int32_t>(std::floor(px));
        const auto gy = static_cast<std::int32_t>(std::floor(py));
        for (const OutputId oid : m_outputs.ids()) {
            if (const OutputHot* const oh = m_outputs.hot(oid);
                oh && oh->enabled && oh->logicalGeometry.contains(gx, gy)) {
                return oid;
            }
        }
    }
    return defaultWorkspaceOutput();
}

OutputId Compositor::overviewCursorOutput() const noexcept
{
    const OutputId focus = overviewFocusOutput();
    const WorkspaceHot* const hot = m_workspaces.hot(m_workspaceStream.overviewSelectedWorkspace);
    if (m_workspaceConfig.mode != WorkspaceSwitchMode::PerOutput || !hot
        || m_workspaceStream.overviewControlsOutput == focus) {
        return focus;
    }
    const OutputHot* const oh = m_outputs.hot(hot->output);
    return oh && oh->enabled ? hot->output : focus;
}

void Compositor::updateOverviewHoverAt(double globalX, double globalY) noexcept
{
    // The menu covers all windows.
    if (!m_workspaceStream.overviewActive || m_sessionLocked || m_workspaceStream.overviewMenuView.isValid()) {
        return;
    }
    // The large workspace has no hover color, only its windows have an edge.
    const OverviewHit hit = overviewHitAt(globalX, globalY);
    const WorkspaceId hovered = hit.isCard ? hit.workspace : WorkspaceId{};
    // A press on a zone does nothing for a dialog or without a window, so the zone shows no hover color then.
    const int zone = hit.hasEmptyZone() && canFillOverviewZone(overviewSections(hit.output)) ? hit.zone : -1;
    if (hovered != m_workspaceStream.overviewHoveredWorkspace || hit.view != m_workspaceStream.overviewHoveredView
        || hit.output != m_workspaceStream.overviewHoveredOutput || hit.arrow != m_workspaceStream.overviewHoveredArrow
        || zone != m_workspaceStream.overviewHoveredZone) {
        if (m_workspaceStream.overviewKeyIsLast) {
            clearOverviewHover();
            return;
        }
        m_workspaceStream.overviewHoveredOutput = hit.output;
        m_workspaceStream.overviewHoveredArrow = hit.arrow;
        m_workspaceStream.overviewHoveredZone = zone;
        m_workspaceStream.overviewHoveredWorkspace = hovered;
        m_workspaceStream.overviewHoveredView = hit.view;
        damageAllOutputs();
    }
}

void Compositor::clearOverviewHover() noexcept
{
    WorkspaceStreamState& stream = m_workspaceStream;
    if (stream.overviewHoveredWorkspace.isValid() || stream.overviewHoveredView.isValid()
        || stream.overviewHoveredArrow != 0 || stream.overviewHoveredZone >= 0) {
        stream.overviewHoveredWorkspace = {};
        stream.overviewHoveredArrow = 0;
        stream.overviewHoveredZone = -1;
        stream.overviewHoveredView = {};
        damageAllOutputs();
    }
}

void Compositor::setWorkspaceOverview(bool active)
{
    if (active && m_sessionLocked) {
        return;
    }
    if (m_workspaceStream.overviewInteractive) {
        m_swipeOverviewInteractive = false;
        m_pinchOverviewInteractive = false;
        cancelActivePointerGestures(0);
        if (m_workspaceStream.overviewActive == active) {
            endOverviewInteractiveZoom(active);
            return;
        }
        m_workspaceStream.overviewInteractive = false;
    }
    if (m_workspaceStream.overviewActive == active) {
        return;
    }
    if (active && m_interactiveGrab.kind != InteractiveGrabKind::None) {
        endInteractiveGrab(/*cancelled=*/true);
    }
    if (active) {
        cancelActiveTouches();
    } else {
        cancelOverviewDrag();
        m_overviewTouch = OverviewTouchState{};
    }
    resetWorkspaceCubeTracks();
    m_workspaceStream.cubeDragging = false;
    m_workspaceStream.overviewInteractive = false;
    const bool wasOverviewMode = (m_workspaceStream.mode == WorkspaceStreamMode::Overview);
    const float startProgress = wasOverviewMode ? std::clamp(m_workspaceStream.overviewProgress, 0.0f, 1.0f) : 0.0f;
    const float targetProgress = active ? 1.0f : 0.0f;

    m_workspaceStream.overviewActive = active;
    m_workspaceStream.overviewRenamedWorkspace = {};
    m_workspaceStream.overviewRenamedOutput = {};
    m_workspaceStream.overviewMenuView = {};
    m_workspaceStream.overviewMenuOutput = {};
    m_workspaceStream.overviewHoveredWorkspace = {};
    m_workspaceStream.overviewHoveredArrow = 0;
    m_workspaceStream.overviewHoveredZone = -1;
    m_workspaceStream.overviewHoveredView = {};
    clearOverviewCursor();
    if (active) {
        const OutputId focusOut = overviewFocusOutput();
        const WorkspaceId curWs = activeWorkspaceForOutput(focusOut);
        m_workspaceStream.overviewOriginalWorkspace = curWs;
        keepOverviewOriginals();
        m_workspaceStream.overviewSelectedWorkspace = curWs;
        // When the user opens the overview again during its zoom, the strip is still at its scroll position.
        if (m_workspaceStream.mode != WorkspaceStreamMode::Overview) {
            m_overviewScrolls.clear();
        }
        revealOverviewSelection(/*animate=*/false);
    } else {
        m_workspaceStream.overviewOriginalWorkspace = {};
        m_workspaceStream.overviewSelectedWorkspace = {};
    }

    const bool animate = m_effectsConfig.animationsEnabled && m_effectsConfig.workspaceSwitchMs > 0
        && !m_accessibility.reducedMotion && std::abs(targetProgress - startProgress) > 1e-3f;

    if (animate) {
        const std::uint32_t durMs = m_effectsConfig.workspaceSwitchMs;
        m_workspaceStream.mode = WorkspaceStreamMode::Overview;
        m_workspaceStream.overviewStartProgress = startProgress;
        m_workspaceStream.overviewTargetProgress = targetProgress;
        m_workspaceStream.overviewProgress = startProgress;
        m_workspaceStream.progress = startProgress;
        m_workspaceStream.overviewStartTimeNs = currentMonotonicNs();
        m_workspaceStream.overviewDurationNs = static_cast<std::uint64_t>(durMs) * 1'000'000ULL;
        m_workspaceStream.overviewAnimating = true;
        if (m_motionHooks.onStartValueTrack) {
            if (wasOverviewMode && m_workspaceStream.motionTrackId != 0 && m_motionHooks.onRetargetTrack
                && m_motionHooks.onRetargetTrack(m_motionHooks.userData, m_workspaceStream.motionTrackId,
                                                 static_cast<double>(targetProgress))) {
                // Reusing in-flight track with velocity preservation.
            } else {
                destroyMotionTrack(m_workspaceStream.motionTrackId);
                m_workspaceStream.motionTrackId =
                    startMotionValueTrack(OutputId{}, MotionEventKind::WorkspaceOverview, durMs,
                                          static_cast<double>(startProgress), static_cast<double>(targetProgress));
            }
        } else {
            destroyMotionTrack(m_workspaceStream.motionTrackId);
        }
    } else {
        destroyMotionTrack(m_workspaceStream.motionTrackId);
        m_workspaceStream.overviewAnimating = false;
        m_workspaceStream.overviewStartProgress = targetProgress;
        m_workspaceStream.overviewTargetProgress = targetProgress;
        m_workspaceStream.overviewProgress = targetProgress;
        m_workspaceStream.progress = targetProgress;
        m_workspaceStream.mode = active ? WorkspaceStreamMode::Overview : WorkspaceStreamMode::None;
    }

    cancelActivePointerGestures(0);
    if (active || !m_workspaceStream.overviewAnimating) {
        updatePointerAfterOverview();
    }
    damageAllOutputs();
    if (m_effectsObserver.onOverviewChanged) {
        m_effectsObserver.onOverviewChanged(m_effectsObserver.userData, active);
    }
}

void Compositor::beginOverviewInteractiveZoom()
{
    if (m_sessionLocked) {
        return;
    }
    if (m_interactiveGrab.kind != InteractiveGrabKind::None) {
        endInteractiveGrab(/*cancelled=*/true);
    }
    resetWorkspaceCubeTracks();
    m_workspaceStream.cubeDragging = false;
    destroyMotionTrack(m_workspaceStream.motionTrackId);
    m_workspaceStream.overviewAnimating = false;
    m_workspaceStream.overviewInteractive = true;
    if (!m_workspaceStream.overviewActive) {
        cancelActiveTouches();
        const OutputId focusOut = overviewFocusOutput();
        const WorkspaceId curWs = activeWorkspaceForOutput(focusOut);
        m_workspaceStream.overviewOriginalWorkspace = curWs;
        keepOverviewOriginals();
        m_workspaceStream.overviewSelectedWorkspace = curWs;
        // When the user opens the overview again during its zoom, the strip is still at its scroll position.
        if (m_workspaceStream.mode != WorkspaceStreamMode::Overview) {
            m_overviewScrolls.clear();
        }
        revealOverviewSelection(/*animate=*/false);
    }
    m_workspaceStream.mode = WorkspaceStreamMode::Overview;
    damageAllOutputs();
}

void Compositor::updateOverviewInteractiveZoom(float progress)
{
    if (!m_workspaceStream.overviewInteractive || m_sessionLocked) {
        return;
    }
    const float clamped = std::isfinite(progress) ? std::clamp(progress, 0.0f, 1.0f) : 0.0f;
    m_workspaceStream.mode = WorkspaceStreamMode::Overview;
    m_workspaceStream.overviewProgress = clamped;
    m_workspaceStream.progress = clamped;
    damageAllOutputs();
}

void Compositor::endOverviewInteractiveZoom(bool commitOpen)
{
    const bool wasInteractive = m_workspaceStream.overviewInteractive;
    m_workspaceStream.overviewInteractive = false;
    if (!wasInteractive) {
        return;
    }
    if (m_sessionLocked) {
        m_workspaceStream.mode = WorkspaceStreamMode::None;
        resetOverviewState();
        damageAllOutputs();
        return;
    }
    if (commitOpen != m_workspaceStream.overviewActive) {
        setWorkspaceOverview(commitOpen);
        return;
    }

    // Reverting to the starting overview state (cancelled gesture or below commit threshold).
    const float startProgress = std::clamp(m_workspaceStream.overviewProgress, 0.0f, 1.0f);
    const float targetProgress = commitOpen ? 1.0f : 0.0f;
    const bool animate = m_effectsConfig.animationsEnabled && m_effectsConfig.workspaceSwitchMs > 0
        && !m_accessibility.reducedMotion && std::abs(targetProgress - startProgress) > 1e-3f;
    if (animate) {
        const std::uint32_t durMs = m_effectsConfig.workspaceSwitchMs;
        m_workspaceStream.mode = WorkspaceStreamMode::Overview;
        m_workspaceStream.overviewStartProgress = startProgress;
        m_workspaceStream.overviewTargetProgress = targetProgress;
        m_workspaceStream.overviewProgress = startProgress;
        m_workspaceStream.progress = startProgress;
        m_workspaceStream.overviewStartTimeNs = currentMonotonicNs();
        m_workspaceStream.overviewDurationNs = static_cast<std::uint64_t>(durMs) * 1'000'000ULL;
        m_workspaceStream.overviewAnimating = true;
        destroyMotionTrack(m_workspaceStream.motionTrackId);
        if (m_motionHooks.onStartValueTrack) {
            m_workspaceStream.motionTrackId =
                startMotionValueTrack(OutputId{}, MotionEventKind::WorkspaceOverview, durMs,
                                      static_cast<double>(startProgress), static_cast<double>(targetProgress));
        }
    } else {
        destroyMotionTrack(m_workspaceStream.motionTrackId);
        m_workspaceStream.overviewAnimating = false;
        m_workspaceStream.overviewStartProgress = targetProgress;
        m_workspaceStream.overviewTargetProgress = targetProgress;
        m_workspaceStream.overviewProgress = targetProgress;
        m_workspaceStream.progress = targetProgress;
        m_workspaceStream.mode = commitOpen ? WorkspaceStreamMode::Overview : WorkspaceStreamMode::None;
        if (!commitOpen) {
            m_workspaceStream.overviewOriginalWorkspace = {};
            m_workspaceStream.overviewSelectedWorkspace = {};
            m_workspaceStream.overviewHoveredWorkspace = {};
            m_workspaceStream.overviewHoveredArrow = 0;
            m_workspaceStream.overviewHoveredZone = -1;
            m_workspaceStream.overviewHoveredView = {};
            clearOverviewCursor();
            updatePointerAfterOverview();
        } else {
            // No overlay was asked during the gesture.
            refreshPointerOverOverlay();
        }
    }
    damageAllOutputs();
}

void Compositor::setWorkspaceCube(bool active)
{
    if (active && m_sessionLocked) {
        return;
    }
    if (isWorkspaceCubeActive() == active) {
        return;
    }
    if (active && m_interactiveGrab.kind != InteractiveGrabKind::None) {
        endInteractiveGrab(/*cancelled=*/true);
    }
    const bool wasOverview = m_workspaceStream.overviewActive;
    cancelOverviewDrag();
    destroyMotionTrack(m_workspaceStream.motionTrackId);
    resetWorkspaceCubeTracks();
    m_workspaceStream.cubeDragging = false;
    resetOverviewState();
    m_workspaceStream.progress = 1.0f;

    if (active) {
        cancelActiveTouches();
        cancelActivePointerGestures(0);
        m_workspaceStream.mode = WorkspaceStreamMode::Cube;
        const OutputId cubeOut = defaultWorkspaceOutput();
        const std::vector<WorkspaceId> cubeWorkspaces = workspacesForOutput(cubeOut);
        const WorkspaceId cubeActiveWs = activeWorkspaceForOutput(cubeOut);
        const std::size_t n = cubeWorkspaces.size();
        std::size_t activeIdx = 0;
        for (std::size_t i = 0; i < n; ++i) {
            if (cubeWorkspaces[i] == cubeActiveWs) {
                activeIdx = i;
                break;
            }
        }
        const float faceStep = (n >= 2) ? (360.0f / static_cast<float>(n)) : 0.0f;
        const float initYaw = static_cast<float>(activeIdx) * faceStep;
        m_workspaceStream.cubeYawDeg = initYaw;
        m_workspaceStream.cubeTargetYawDeg = initYaw;
        m_workspaceStream.cubeStartYawDeg = initYaw;
        m_workspaceStream.cubePitchDeg = 0.0f;
        m_workspaceStream.cubeTargetPitchDeg = 0.0f;
        m_workspaceStream.cubeStartPitchDeg = 0.0f;
        m_wlSeat.setPointerFocus(SurfaceId{}, 0.0, 0.0);
    } else {
        m_workspaceStream.mode = WorkspaceStreamMode::None;
        updatePointerAfterOverview();
    }
    damageAllOutputs();
    if (wasOverview && m_effectsObserver.onOverviewChanged) {
        m_effectsObserver.onOverviewChanged(m_effectsObserver.userData, false);
    }
}

void Compositor::rotateWorkspaceCubeBy(float deltaYawDeg, float deltaPitchDeg)
{
    if (m_sessionLocked
        || (m_workspaceStream.mode != WorkspaceStreamMode::Cube
            && m_workspaceStream.mode != WorkspaceStreamMode::Overview3D)) {
        return;
    }
    if (!std::isfinite(deltaYawDeg) || !std::isfinite(deltaPitchDeg)) {
        return;
    }
    m_workspaceStream.cubeDragging = false;
    const float baseYaw =
        m_workspaceStream.cubeYawAnimating ? m_workspaceStream.cubeTargetYawDeg : m_workspaceStream.cubeYawDeg;
    const float basePitch =
        m_workspaceStream.cubePitchAnimating ? m_workspaceStream.cubeTargetPitchDeg : m_workspaceStream.cubePitchDeg;
    animateCubeAnglesTo(baseYaw + deltaYawDeg, basePitch + deltaPitchDeg);
}

void Compositor::rotateWorkspaceCubeToWorkspace(WorkspaceId id)
{
    if (m_sessionLocked || m_workspaceStream.mode != WorkspaceStreamMode::Cube || !id.isValid()) {
        return;
    }
    const WorkspaceHot* const targetWh = m_workspaces.hot(id);
    const std::vector<WorkspaceId> cubeWorkspaces =
        (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput && targetWh && targetWh->output.isValid())
        ? workspacesForOutput(targetWh->output)
        : m_workspaceOrder;
    const std::size_t n = cubeWorkspaces.size();
    if (n == 0) {
        return;
    }
    std::size_t targetIdx = n;
    for (std::size_t i = 0; i < n; ++i) {
        if (cubeWorkspaces[i] == id) {
            targetIdx = i;
            break;
        }
    }
    if (targetIdx >= n) {
        return;
    }
    m_workspaceStream.cubeDragging = false;
    const float faceAngle = (n >= 2) ? (static_cast<float>(targetIdx) * 360.0f / static_cast<float>(n)) : 0.0f;
    const float cur = m_workspaceStream.cubeYawDeg;
    float delta = std::fmod(faceAngle - cur, 360.0f);
    if (delta > 180.0f) {
        delta -= 360.0f;
    } else if (delta < -180.0f) {
        delta += 360.0f;
    }
    animateCubeAnglesTo(cur + delta, 0.0f);
}

void Compositor::beginWorkspaceCubeDrag(double globalX, double globalY)
{
    if (m_sessionLocked || !std::isfinite(globalX) || !std::isfinite(globalY)) {
        return;
    }
    if (m_workspaceStream.mode != WorkspaceStreamMode::Cube
        && m_workspaceStream.mode != WorkspaceStreamMode::Overview3D) {
        return;
    }
    resetWorkspaceCubeTracks();
    m_workspaceStream.cubeDragging = true;
    m_workspaceStream.cubeDragLastX = globalX;
    m_workspaceStream.cubeDragLastY = globalY;
}

void Compositor::updateWorkspaceCubeDrag(double globalX, double globalY)
{
    if (!m_workspaceStream.cubeDragging || m_sessionLocked || !std::isfinite(globalX) || !std::isfinite(globalY)) {
        return;
    }
    if (m_workspaceStream.mode != WorkspaceStreamMode::Cube
        && m_workspaceStream.mode != WorkspaceStreamMode::Overview3D) {
        m_workspaceStream.cubeDragging = false;
        return;
    }
    const double dx = globalX - m_workspaceStream.cubeDragLastX;
    const double dy = globalY - m_workspaceStream.cubeDragLastY;
    m_workspaceStream.cubeDragLastX = globalX;
    m_workspaceStream.cubeDragLastY = globalY;

    constexpr double kDragSensitivityDegPerPx = 0.35;
    const float maxPitch = (m_workspaceStream.mode == WorkspaceStreamMode::Overview3D) ? 20.0f : 45.0f;
    m_workspaceStream.cubeYawDeg -= static_cast<float>(dx * kDragSensitivityDegPerPx);
    m_workspaceStream.cubePitchDeg = std::clamp(
        m_workspaceStream.cubePitchDeg + static_cast<float>(dy * kDragSensitivityDegPerPx * 0.5), -maxPitch, maxPitch);
    m_workspaceStream.cubeTargetYawDeg = m_workspaceStream.cubeYawDeg;
    m_workspaceStream.cubeTargetPitchDeg = m_workspaceStream.cubePitchDeg;
    damageAllOutputs();
}

void Compositor::endWorkspaceCubeDrag()
{
    if (!m_workspaceStream.cubeDragging) {
        return;
    }
    m_workspaceStream.cubeDragging = false;
    if (m_workspaceStream.mode == WorkspaceStreamMode::Cube) {
        const std::size_t n = workspacesForOutput(defaultWorkspaceOutput()).size();
        if (n >= 2) {
            const float step = 360.0f / static_cast<float>(n);
            const float nearestYaw = std::round(m_workspaceStream.cubeYawDeg / step) * step;
            animateCubeAnglesTo(nearestYaw, 0.0f);
        } else {
            animateCubeAnglesTo(0.0f, 0.0f);
        }
    } else if (m_workspaceStream.mode == WorkspaceStreamMode::Overview3D) {
        animateCubeAnglesTo(0.0f, 0.0f);
    }
}

void Compositor::setWorkspaceOverview3D(bool active)
{
    if (active && m_sessionLocked) {
        return;
    }
    if (isWorkspaceOverview3DActive() == active) {
        return;
    }
    if (active && m_interactiveGrab.kind != InteractiveGrabKind::None) {
        endInteractiveGrab(/*cancelled=*/true);
    }
    const bool wasOverview = m_workspaceStream.overviewActive;
    cancelOverviewDrag();
    destroyMotionTrack(m_workspaceStream.motionTrackId);
    resetWorkspaceCubeTracks();
    m_workspaceStream.cubeDragging = false;
    resetOverviewState();
    m_workspaceStream.progress = 1.0f;

    if (active) {
        cancelActiveTouches();
        cancelActivePointerGestures(0);
        m_workspaceStream.mode = WorkspaceStreamMode::Overview3D;
        m_workspaceStream.cubeYawDeg = 0.0f;
        m_workspaceStream.cubeTargetYawDeg = 0.0f;
        m_workspaceStream.cubeStartYawDeg = 0.0f;
        m_workspaceStream.cubePitchDeg = 0.0f;
        m_workspaceStream.cubeTargetPitchDeg = 0.0f;
        m_workspaceStream.cubeStartPitchDeg = 0.0f;
        m_wlSeat.setPointerFocus(SurfaceId{}, 0.0, 0.0);
    } else {
        m_workspaceStream.mode = WorkspaceStreamMode::None;
        updatePointerAfterOverview();
    }
    damageAllOutputs();
    if (wasOverview && m_effectsObserver.onOverviewChanged) {
        m_effectsObserver.onOverviewChanged(m_effectsObserver.userData, false);
    }
}

bool Compositor::hitTestWorkspaceStream3D(double globalX, double globalY, WorkspaceId& outWorkspace, double& outLocalX,
                                          double& outLocalY) const
{
    outWorkspace = WorkspaceId{};
    outLocalX = 0.0;
    outLocalY = 0.0;
    if (m_sessionLocked || !std::isfinite(globalX) || !std::isfinite(globalY)) {
        return false;
    }
    if (m_workspaceStream.mode != WorkspaceStreamMode::Cube
        && m_workspaceStream.mode != WorkspaceStreamMode::Overview3D) {
        return false;
    }
    const auto gx = static_cast<std::int32_t>(std::floor(globalX));
    const auto gy = static_cast<std::int32_t>(std::floor(globalY));
    std::vector<WorkspaceCubeFace> faces;
    for (const OutputId oid : m_outputs.ids()) {
        const OutputHot* const oh = m_outputs.hot(oid);
        if (!oh || !oh->enabled || !oh->logicalGeometry.contains(gx, gy)) {
            continue;
        }
        const std::vector<WorkspaceId> outWorkspaces = workspacesForOutput(oid);
        const WorkspaceId outActiveWs = activeWorkspaceForOutput(oid);
        if (m_workspaceStream.mode == WorkspaceStreamMode::Cube) {
            m_workspaceStream.computeCubeFaces(outWorkspaces, outActiveWs, oh->logicalGeometry, faces);
        } else {
            m_workspaceStream.computeOverview3DFaces(outWorkspaces, outActiveWs, oh->logicalGeometry, faces);
        }
        return WorkspaceStreamState::hitTestFaces(faces, globalX, globalY, outWorkspace, outLocalX, outLocalY);
    }
    return false;
}

bool Compositor::handleWorkspaceStream3DClick(double globalX, double globalY)
{
    WorkspaceId hitWs;
    double lx = 0.0;
    double ly = 0.0;
    if (!hitTestWorkspaceStream3D(globalX, globalY, hitWs, lx, ly) || !hitWs.isValid()) {
        return false;
    }
    const auto gx = static_cast<std::int32_t>(std::floor(globalX));
    const auto gy = static_cast<std::int32_t>(std::floor(globalY));
    OutputId hitOutput;
    for (const OutputId oid : m_outputs.ids()) {
        if (const OutputHot* const oh = m_outputs.hot(oid); oh && oh->enabled && oh->logicalGeometry.contains(gx, gy)) {
            hitOutput = oid;
            break;
        }
    }
    // Activate before exiting 3D mode so activateWorkspace does not launch a 2D SwitchSlide on exit.
    (void)activateWorkspace(hitWs, hitOutput);
    if (m_workspaceStream.mode == WorkspaceStreamMode::Cube) {
        setWorkspaceCube(false);
    } else if (m_workspaceStream.mode == WorkspaceStreamMode::Overview3D) {
        setWorkspaceOverview3D(false);
    }
    return true;
}

void Compositor::markStaticBackdropDirty() noexcept
{
    ++m_staticBackdropRevision;
    if (m_staticBackdropRevision == 0) {
        m_staticBackdropRevision = 1;
    }
}

void Compositor::syncSurfaceBackgroundBlur(SurfaceId surfaceId)
{
    SurfaceHot* const sh = m_surfaces.hot(surfaceId);
    if (!sh) {
        return;
    }

    const SurfaceCold* const sc = m_surfaces.cold(surfaceId);
    const ViewId vid = viewIdFromSurface(surfaceId);
    ViewHot* const vh = vid.isValid() ? m_views.hot(vid) : nullptr;
    const bool wantsBlur = m_effectsConfig.blurEnabled && m_effectsConfig.blurStrength > 0.001f
        && m_effectsConfig.blurRadiusPx > 0 && sh->committed.hasBlurRegion && sh->committed.mapped;

    const auto computeBlurLocalRect = [&](std::int32_t maxW, std::int32_t maxH) noexcept -> RectI {
        const RectI full{0, 0, maxW, maxH};
        if (sc && !sc->committedRegions.blurRegion.isEmpty()) {
            // Per ext-background-effect-v1, clip each blur_region rect strictly to surface extents
            // (never fall back to full surface when all rects are out of bounds).
            // FramePlan preserves every individual rect in blurClipRectsPx so gaps stay unblurred.
            RectI bounds;
            for (const RectI& r : sc->committedRegions.blurRegion.rects()) {
                const RectI hit = r.intersected(full);
                if (!hit.isEmpty()) {
                    bounds = bounds.united(hit);
                }
            }
            return bounds;
        }
        return full;
    };

    const auto disableBlurAndDamage = [&](NodeId blurNode) {
        if (!blurNode.isValid()) {
            return;
        }
        if (const NodeHot* const nh = m_scene.hot(blurNode); nh && hasNodeFlag(nh->flags, NodeFlags::Enabled)) {
            damageGlobalRect(m_scene.globalGeometry(blurNode));
            m_scene.setEnabled(blurNode, false);
        }
    };

    if (!vh) {
        // Layer surface background blur: place a Blur node inside sh->containerNode before sh->contentNode.
        if (sh->role != SurfaceRole::LayerSurface) {
            return;
        }
        NodeId existingBlur;
        if (const NodeHot* const ch = m_scene.hot(sh->containerNode)) {
            NodeId cur = ch->firstChild;
            while (cur.isValid()) {
                const NodeHot* const nh = m_scene.hot(cur);
                if (nh && nh->kind == NodeKind::Blur) {
                    existingBlur = cur;
                    break;
                }
                cur = nh ? nh->nextSibling : NodeId{};
            }
        }
        const RectI blurLocal =
            wantsBlur ? computeBlurLocalRect(sh->committed.surfaceWidth, sh->committed.surfaceHeight) : RectI{};
        if (!wantsBlur || blurLocal.isEmpty()) {
            disableBlurAndDamage(existingBlur);
            return;
        }
        const NodeHot* const prevNode = existingBlur.isValid() ? m_scene.hot(existingBlur) : nullptr;
        const bool wasEnabled = prevNode && hasNodeFlag(prevNode->flags, NodeFlags::Enabled);
        const BlurParams prevBlur = prevNode ? prevNode->blur : BlurParams{};
        const RectI prevGlobal = existingBlur.isValid() ? m_scene.globalGeometry(existingBlur) : RectI{};
        if (!existingBlur.isValid()) {
            existingBlur = m_scene.createNode(NodeKind::Blur, sh->containerNode, "layer-blur");
            if (sh->contentNode.isValid()) {
                m_scene.placeBefore(existingBlur, sh->contentNode);
            }
        }
        BlurParams bp = blurParams(m_effectsConfig);
        bp.ignoreAlphaThreshold = 0.05f;
        // Layer surfaces on TOP/OVERLAY sit above normal windows, so blur the live
        // composited backdrop (windows + wallpaper) rather than only the static wallpaper.
        bp.optimizedStaticBackdrop = false;
        m_scene.setSurface(existingBlur, surfaceId);
        m_scene.setGeometry(existingBlur, blurLocal);
        m_scene.setBlurParams(existingBlur, bp);
        m_scene.setEnabled(existingBlur, true);
        const RectI curGlobal = m_scene.globalGeometry(existingBlur);
        if (!prevGlobal.isEmpty() && prevGlobal != curGlobal) {
            damageGlobalRect(prevGlobal);
        }
        if (!curGlobal.isEmpty() && (!wasEnabled || prevBlur != bp || prevGlobal != curGlobal)) {
            damageGlobalRect(curGlobal);
        }
        return;
    }

    // The blur node is in the view root, where the frame (the window geometry) is at the origin. A client blur
    // region is surface-local and can reach the shadows outside the frame. With no region the frame is blurred, and
    // a crop clips the blur at the frame as it clips the content.
    RectI blurLocal;
    if (wantsBlur && !vh->shaded) {
        const RectI frameLocal{0, 0, std::max(0, vh->geometry.width), std::max(0, vh->geometry.height)};
        if (sc && !sc->committedRegions.blurRegion.isEmpty()) {
            const RectI windowGeometry = viewWindowGeometry(vid);
            const RectI region = computeBlurLocalRect(sh->committed.surfaceWidth, sh->committed.surfaceHeight);
            blurLocal = RectI::fromEdges(static_cast<std::int64_t>(region.x) - windowGeometry.x,
                                         static_cast<std::int64_t>(region.y) - windowGeometry.y,
                                         region.right64() - windowGeometry.x, region.bottom64() - windowGeometry.y);
            if (vh->croppedLateClient) {
                blurLocal = blurLocal.intersected(contentClip(*vh));
            }
        } else {
            blurLocal = frameLocal;
        }
    }
    if (!wantsBlur || vh->shaded || blurLocal.isEmpty()) {
        disableBlurAndDamage(vh->blurNode);
        syncBuiltInViewTransformers(vid);
        return;
    }

    const NodeHot* const prevNode = vh->blurNode.isValid() ? m_scene.hot(vh->blurNode) : nullptr;
    const bool wasEnabled = prevNode && hasNodeFlag(prevNode->flags, NodeFlags::Enabled);
    const BlurParams prevBlur = prevNode ? prevNode->blur : BlurParams{};
    const RectI prevGlobal = vh->blurNode.isValid() ? m_scene.globalGeometry(vh->blurNode) : RectI{};
    if (!vh->blurNode.isValid()) {
        vh->blurNode = m_scene.createNode(NodeKind::Blur, vh->viewRootNode, "view-blur");
        m_scene.setView(vh->blurNode, vid);
        if (sh->containerNode.isValid()) {
            m_scene.placeBefore(vh->blurNode, sh->containerNode);
        }
    }
    BlurParams bp = blurParams(m_effectsConfig);
    bp.ignoreAlphaThreshold = 0.05f;
    // Tiled non-floating windows blur only BACKGROUND+BOTTOM (fast cached static backdrop);
    // floating windows use live backdrop blur with two-step blur damage.
    bp.optimizedStaticBackdrop = !vh->floating;
    m_scene.setSurface(vh->blurNode, surfaceId);
    m_scene.setGeometry(vh->blurNode, blurLocal);
    clipViewBlur(*vh);
    m_scene.setBlurParams(vh->blurNode, bp);
    m_scene.setEnabled(vh->blurNode, true);
    syncBuiltInViewTransformers(vid);
    const RectI curGlobal = m_scene.globalGeometry(vh->blurNode);
    if (!prevGlobal.isEmpty() && prevGlobal != curGlobal) {
        damageGlobalRect(prevGlobal);
    }
    if (!curGlobal.isEmpty() && (!wasEnabled || prevBlur != bp || prevGlobal != curGlobal)) {
        damageGlobalRect(curGlobal);
    }
}

void Compositor::buildStaticBackdropDraws(OutputId outputId, FrameArena& arena,
                                          std::pmr::vector<QuadDrawItem>& outDraws) const noexcept
{
    outDraws.clear();
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || !oh->enabled) {
        return;
    }

    auto bgLayerEntries = arena.makeVector<DrawListEntry>(m_scene.nodeCount());
    auto bottomLayerEntries = arena.makeVector<DrawListEntry>(m_scene.nodeCount());
    if (m_layerBackground.isValid()) {
        m_scene.flatten(m_layerBackground, oh->logicalGeometry, bgLayerEntries);
    }
    if (m_layerBottom.isValid()) {
        m_scene.flatten(m_layerBottom, oh->logicalGeometry, bottomLayerEntries);
    }

    outDraws.reserve(bgLayerEntries.size() + bottomLayerEntries.size());
    for (const DrawListEntry& e : bgLayerEntries) {
        appendDrawEntryScaled(*this, e, oh->logicalGeometry, oh->fractionalScale, m_effectsConfig.analyticShadows,
                              outDraws);
    }
    for (const DrawListEntry& e : bottomLayerEntries) {
        appendDrawEntryScaled(*this, e, oh->logicalGeometry, oh->fractionalScale, m_effectsConfig.analyticShadows,
                              outDraws);
    }
}

bool Compositor::hasWideStaticBackdrop(OutputId outputId) const
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || !oh->enabled) {
        return false;
    }
    std::pmr::vector<DrawListEntry> entries(std::pmr::get_default_resource());
    for (const NodeId layer : {m_layerBackground, m_layerBottom}) {
        if (layer.isValid()) {
            m_scene.flatten(layer, oh->logicalGeometry, entries);
        }
    }
    return std::ranges::any_of(entries, [this](const DrawListEntry& entry) {
        const SurfaceHot* const sh = entry.surface.isValid() ? m_surfaces.hot(entry.surface) : nullptr;
        return sh && sh->committed.hasColorDescription && !sh->committed.colorDescription.isDefaultSrgb();
    });
}

bool Compositor::computeTabIndicatorLayout(TabGroupId groupId, RectI& outBarRect, std::vector<RectI>& outSegmentRects,
                                           bool anyWorkspace) const
{
    return layOutTabIndicator(groupId, outBarRect, &outSegmentRects, anyWorkspace);
}

bool Compositor::layOutTabIndicator(TabGroupId groupId, RectI& outBarRect, std::vector<RectI>* outSegmentRects,
                                    bool anyWorkspace) const
{
    outBarRect = RectI{};
    if (outSegmentRects) {
        outSegmentRects->clear();
    }
    if (m_sessionLocked) {
        return false;
    }
    const TabGroupHot* const gh = m_tabGroups.hot(groupId);
    const TabGroupCold* const gc = m_tabGroups.cold(groupId);
    if (!gh || !gc || gc->views.size() < 2) {
        return false;
    }
    const ViewHot* const activeVh = m_views.hot(gh->activeView);
    if (!activeVh || !activeVh->mapped || activeVh->minimized
        || !(anyWorkspace || isViewVisibleOnActiveWorkspace(gh->activeView)) || isViewFullscreen(gh->activeView)) {
        return false;
    }
    RectI col = activeVh->geometry;
    if (col.width <= 0 || col.height <= 0) {
        return false;
    }

    // Integrated SSD titlebar TabStrip (TitleBar.qml & TabStrip.qml in design-language#22):
    // when SSD titlebar is active, tabs live inside the single 36/30 px titlebar rather than a second bar.
    if (hasIntegratedSsdTabStrip(gh->activeView)) {
        const std::int32_t tbH = m_decorationStyle.resolvedTitleBarHeight();
        int currentIdx = 0;
        for (std::size_t i = 0; i < gc->views.size(); ++i) {
            if (gc->views[i] == gh->activeView) {
                currentIdx = static_cast<int>(i);
                break;
            }
        }
        const SsdTitlebarTabStripLayout strip =
            computeSsdTitlebarTabStripLayout(col.width, tbH, gc->views.size(), currentIdx, m_decorationStyle);
        if (strip.tabs.empty()) {
            return false;
        }
        const std::int32_t originX = col.x;
        const std::int32_t originY = col.y - tbH;
        outBarRect = strip.stripRect.translated(originX, originY);
        if (!outSegmentRects) {
            return true;
        }
        outSegmentRects->reserve(strip.tabs.size());
        for (const SsdTabSlot& slot : strip.tabs) {
            outSegmentRects->push_back(slot.tabRect.translated(originX, originY));
        }
        return true;
    }

    if (!m_tabIndicatorConfig.enabled) {
        return false;
    }
    const bool vertical = (m_tabIndicatorConfig.edge == TabIndicatorEdge::Left);
    const std::int32_t thickness = m_tabIndicatorConfig.thicknessPx();
    col = contentToFrameGeometry(gh->activeView, col);
    const std::int32_t spacing = m_tabIndicatorConfig.spacingPx;
    const std::int32_t count = static_cast<std::int32_t>(gc->views.size());
    const std::int32_t fullEdge = vertical ? col.height : col.width;
    const std::int32_t extent = std::max<std::int32_t>(
        count + (count - 1) * spacing,
        static_cast<std::int32_t>(
            std::lround(static_cast<double>(fullEdge) * static_cast<double>(m_tabIndicatorConfig.fraction))));
    const std::int32_t clampedExtent = std::min(fullEdge, extent);
    const std::int32_t totalGap = (count - 1) * spacing;
    const double alongF =
        static_cast<double>(std::max<std::int32_t>(count, clampedExtent - totalGap)) / static_cast<double>(count);

    // Place bar/chips centered along the column edge matching TabIndicator.qml, in the gap beside the window.
    const std::int32_t gap = m_tabIndicatorConfig.edgeGapPx;
    const std::int32_t barX = vertical ? col.x + gap : (col.x + (col.width - clampedExtent) / 2);
    const std::int32_t barY = vertical ? (col.y + (col.height - clampedExtent) / 2) : col.y + gap;
    outBarRect = RectI{barX, barY, vertical ? thickness : clampedExtent, vertical ? clampedExtent : thickness};

    if (!outSegmentRects) {
        return true;
    }
    outSegmentRects->reserve(gc->views.size());
    for (std::int32_t i = 0; i < count; ++i) {
        const std::int32_t segStart =
            static_cast<std::int32_t>(std::lround(static_cast<double>(i) * (alongF + static_cast<double>(spacing))));
        const std::int32_t segEnd = static_cast<std::int32_t>(
            std::lround(static_cast<double>(i + 1) * alongF + static_cast<double>(i) * static_cast<double>(spacing)));
        const std::int32_t segLen = std::max<std::int32_t>(1, segEnd - segStart);
        if (vertical) {
            outSegmentRects->push_back(RectI{barX, barY + segStart, thickness, segLen});
        } else {
            outSegmentRects->push_back(RectI{barX + segStart, barY, segLen, thickness});
        }
    }
    return true;
}

bool Compositor::hitTestIntegratedTabStrip(double globalX, double globalY, TabGroupId& outGroup, ViewId& outView,
                                           int& outTabIndex, bool& outOnCloseButton, bool forHover) const
{
    outGroup = TabGroupId{};
    outView = ViewId{};
    outTabIndex = -1;
    outOnCloseButton = false;
    if (m_sessionLocked || !m_decorationStyle.enabled) {
        return false;
    }
    const std::int32_t tbH = m_decorationStyle.resolvedTitleBarHeight();
    if (tbH <= 0) {
        return false;
    }
    for (auto it = m_stackingOrder.rbegin(); it != m_stackingOrder.rend(); ++it) {
        const ViewId vid = *it;
        const ViewHot* const vh = m_views.hot(vid);
        if (!vh || !vh->mapped || vh->minimized || !isViewVisibleOnActiveWorkspace(vid) || vh->geometry.width <= 0
            || vh->geometry.height <= 0) {
            continue;
        }
        if (!isViewShownAt(vid, globalX, globalY)) {
            continue;
        }
        double testX = globalX;
        double testY = globalY;
        if (hasActiveViewTransformers(vid)) {
            if (!inverseTransformViewPoint(vid, globalX, globalY, testX, testY, /*includeWobbly=*/false)) {
                continue;
            }
        }
        const double fx = std::floor(testX);
        const double fy = std::floor(testY);
        constexpr double kMinInt32 = static_cast<double>(std::numeric_limits<std::int32_t>::min());
        constexpr double kMaxInt32 = static_cast<double>(std::numeric_limits<std::int32_t>::max());
        if (!std::isfinite(fx) || !std::isfinite(fy) || fx < kMinInt32 || fx > kMaxInt32 || fy < kMinInt32
            || fy > kMaxInt32) {
            continue;
        }
        const std::int32_t px = static_cast<std::int32_t>(fx);
        const std::int32_t py = static_cast<std::int32_t>(fy);

        if (vh->tabGroup.isValid() && !hasIntegratedSsdTabStrip(vid)) {
            // The indicator of a higher group is beside its window, and covers the title bars below.
            RectI bar;
            std::vector<RectI> segments;
            if (computeTabIndicatorLayout(vh->tabGroup, bar, segments) && bar.contains(px, py)) {
                return false;
            }
        }

        // Compute the full interactive bounds of this view so any higher window's body, SSD titlebar, buttons,
        // or resize border occludes lower tabbed windows cleanly.
        const bool hasSsd = vh->serverDecorations && !vh->noBorder && !isViewFullscreen(vid);
        const bool maximized = isViewMaximized(vid);
        const std::int32_t viewTbH = hasSsd ? tbH : 0;
        const std::int32_t bw =
            hasSsd ? m_decorationStyle.resolvedBorderWidth(isViewTiled(vid), /*active=*/true, maximized) : 0;
        const std::int32_t resizeGrab = (hasSsd && !maximized && !vh->shaded)
            ? std::max<std::int32_t>(bw, std::clamp<std::int32_t>(m_windowBehavior.resizeBorderPx, 0, 32))
            : 0;
        const std::int32_t bodyH = vh->shaded ? 0 : vh->geometry.height;
        const RectI frame{vh->geometry.x, vh->geometry.y - viewTbH, vh->geometry.width, bodyH + viewTbH};
        const RectI outer{frame.x - resizeGrab, frame.y - resizeGrab, frame.width + 2 * resizeGrab,
                          frame.height + 2 * resizeGrab};
        if (!outer.contains(px, py)) {
            continue;
        }

        if (!vh->tabGroup.isValid() || !hasIntegratedSsdTabStrip(vid)) {
            // A higher non-tabbed (or CSD) window covers this point. Do not click through to lower tabs.
            return false;
        }
        const TabGroupHot* const gh = m_tabGroups.hot(vh->tabGroup);
        const TabGroupCold* const gc = m_tabGroups.cold(vh->tabGroup);
        if (!gh || !gc || gh->activeView != vid || gc->views.size() < 2) {
            return false;
        }

        const std::int32_t originX = vh->geometry.x;
        const std::int32_t originY = vh->geometry.y - tbH;
        const RectI tbGlobal{originX, originY, vh->geometry.width, tbH};
        if (!tbGlobal.contains(px, py)) {
            // Pointer is over this higher tabbed view's body or resize border, not its tab strip.
            return false;
        }

        int currentIdx = 0;
        for (std::size_t i = 0; i < gc->views.size(); ++i) {
            if (gc->views[i] == gh->activeView) {
                currentIdx = static_cast<int>(i);
                break;
            }
        }
        const SsdTitlebarTabStripLayout strip =
            computeSsdTitlebarTabStripLayout(vh->geometry.width, tbH, gc->views.size(), currentIdx, m_decorationStyle);
        const std::int32_t lx = px - originX;
        const std::int32_t ly = py - originY;
        if (!strip.stripRect.contains(lx, ly)) {
            return false;
        }
        for (const SsdTabSlot& slot : strip.tabs) {
            if (!slot.tabRect.contains(lx, ly) || slot.tabIndex >= gc->views.size()) {
                continue;
            }
            const bool isCurrent = (static_cast<int>(slot.tabIndex) == currentIdx);
            const bool isHovered = forHover || (vh->hoveredTabIndex == static_cast<std::int16_t>(slot.tabIndex));
            const bool closeVisible = !slot.closeButtonRect.isEmpty() && (isCurrent || isHovered);
            outGroup = vh->tabGroup;
            outView = gc->views[slot.tabIndex];
            outTabIndex = static_cast<int>(slot.tabIndex);
            outOnCloseButton = closeVisible && slot.closeButtonRect.contains(lx, ly);
            return true;
        }
        // Inside this higher view's titlebar strip background (not on a tab pill), so stop walking lower views.
        return false;
    }
    return false;
}

bool Compositor::hitTestTabIndicator(double globalX, double globalY, TabGroupId& outGroup, ViewId& outView) const
{
    outGroup = TabGroupId{};
    outView = ViewId{};
    if (m_sessionLocked) {
        return false;
    }
    int tabIdx = -1;
    bool onClose = false;
    if (hitTestIntegratedTabStrip(globalX, globalY, outGroup, outView, tabIdx, onClose)) {
        return true;
    }
    if (!m_tabIndicatorConfig.enabled) {
        return false;
    }
    const std::int32_t px = static_cast<std::int32_t>(std::floor(globalX));
    const std::int32_t py = static_cast<std::int32_t>(std::floor(globalY));
    std::vector<RectI> segments;
    for (auto it = m_stackingOrder.rbegin(); it != m_stackingOrder.rend(); ++it) {
        const ViewHot* const vh = m_views.hot(*it);
        if (!vh || !vh->tabGroup.isValid() || hasIntegratedSsdTabStrip(*it)) {
            continue;
        }
        const TabGroupHot* const gh = m_tabGroups.hot(vh->tabGroup);
        const TabGroupCold* const gc = m_tabGroups.cold(vh->tabGroup);
        if (!gh || !gc || gh->activeView != *it || !isViewShownAt(*it, globalX, globalY)) {
            continue;
        }
        RectI barRect;
        if (!computeTabIndicatorLayout(vh->tabGroup, barRect, segments)) {
            continue;
        }
        if (!barRect.contains(px, py)) {
            continue;
        }
        // The space after a tab belongs to it, so no window behind gets a press between two tabs.
        const bool vertical = m_tabIndicatorConfig.edge == TabIndicatorEdge::Left;
        std::size_t tab = 0;
        for (std::size_t s = 1; s < segments.size() && s < gc->views.size(); ++s) {
            if (vertical ? py >= segments[s].y : px >= segments[s].x) {
                tab = s;
            }
        }
        outGroup = vh->tabGroup;
        outView = gc->views[tab];
        return true;
    }
    return false;
}

bool Compositor::tabIndicatorLayoutOn(const OutputHot& oh, TabGroupId gid, std::int32_t shiftX, std::int32_t shiftY,
                                      RectI& outBar, std::vector<RectI>& outSegments, WindowPicture picture) const
{
    const TabGroupHot* const gh = m_tabGroups.hot(gid);
    const TabGroupCold* const gc = m_tabGroups.cold(gid);
    // SSD views render their tabs integrated inside the titlebar (no stacked second tab bar).
    if (!gh || !gc || gc->views.size() < 2 || hasIntegratedSsdTabStrip(gh->activeView)
        || (m_capturingWithoutPrivateViews && isViewBlockedFromScreencast(gh->activeView))
        || !(viewCropOn(gh->activeView, oh).isEmpty() || isViewShownOn(gh->activeView, oh))
        || !computeTabIndicatorLayout(gid, outBar, outSegments, /*anyWorkspace=*/picture != WindowPicture::Screen)) {
        return false;
    }
    if (picture != WindowPicture::Overview) {
        const auto [dx, dy] = tabIndicatorMovement(gh->activeView);
        outBar = outBar.translated(dx, dy);
        for (RectI& segment : outSegments) {
            segment = segment.translated(dx, dy);
        }
    }
    outBar = outBar.translated(shiftX, shiftY);
    return outBar.intersects(oh.logicalGeometry);
}

void Compositor::insertDesktopMenus(const OutputHot& oh, std::pmr::vector<DrawListEntry>& above) const
{
    if (m_xdgPopups.size() == 0) {
        return;
    }
    std::pmr::vector<DrawListEntry> menus(above.get_allocator());
    m_scene.flatten(m_scene.root(), oh.logicalGeometry, menus);
    std::erase_if(menus, [this](const DrawListEntry& entry) {
        return !isDesktopMenuNode(entry.node);
    });
    above.insert(above.begin(), menus.begin(), menus.end());
}

std::size_t Compositor::firstEntryAboveWindows(const std::pmr::vector<DrawListEntry>& drawList) const noexcept
{
    const auto above = std::ranges::find_if(drawList, [this](const DrawListEntry& entry) {
        NodeId layer = entry.node;
        for (const NodeHot* node = m_scene.hot(layer); node && node->parent.isValid() && node->parent != m_scene.root();
             node = m_scene.hot(layer)) {
            if (hasNodeFlag(node->flags, NodeFlags::InFrontOfLayer)) {
                return true;
            }
            layer = node->parent;
        }
        return isLayerAboveWindows(layer);
    });
    return static_cast<std::size_t>(above - drawList.begin());
}

bool Compositor::isAboveTabIndicator(const ViewHot& window, const DrawListEntry& entry) const noexcept
{
    if (entry.node == window.ssdDimOverlayNode) {
        return true;
    }
    const SurfaceHot* const root = m_surfaces.hot(rootSurfaceOf(entry.surface));
    return root && root->role == SurfaceRole::XdgPopup;
}

std::pmr::vector<TabIndicatorPlace>
Compositor::tabIndicatorPlaces(const OutputHot& oh, const std::pmr::vector<DrawListEntry>& drawList) const
{
    std::pmr::vector<TabIndicatorPlace> places(drawList.get_allocator());
    if (m_sessionLocked || !m_tabIndicatorConfig.enabled) {
        return places;
    }
    RectI bar;
    std::vector<RectI> segments;
    for (const TabGroupId gid : m_tabGroups.ids()) {
        if (!tabIndicatorLayoutOn(oh, gid, 0, 0, bar, segments)) {
            continue;
        }
        const ViewId owner = m_tabGroups.hot(gid)->activeView;
        const ViewHot* const window = m_views.hot(owner);
        std::optional<std::size_t> found;
        for (std::size_t i = 0; window && i < drawList.size(); ++i) {
            const DrawListEntry& entry = drawList[i];
            // The nodes of the subsurfaces and the popups do not name the window.
            if (entry.view.isValid() ? entry.view != owner : !m_scene.isAncestor(window->viewRootNode, entry.node)) {
                continue;
            }
            if (isAboveTabIndicator(*window, entry)) {
                // The popups are above the other windows too. See NodeFlags::InFrontOfLayer.
                if (entry.node == window->ssdDimOverlayNode) {
                    found = i;
                }
                break;
            }
            found = i + 1;
        }
        std::size_t index = found.value_or(0);
        if (!found) {
            // The window itself is outside the output. The next window above it takes its position.
            index = firstEntryAboveWindows(drawList);
            const auto stacked = std::ranges::find(m_stackingOrder, owner);
            for (std::size_t i = 0; i < index; ++i) {
                if (drawList[i].view.isValid()
                    && std::find(stacked, m_stackingOrder.end(), drawList[i].view) != m_stackingOrder.end()) {
                    index = i;
                }
            }
        }
        places.insert(std::ranges::upper_bound(places, index, {}, &TabIndicatorPlace::index),
                      TabIndicatorPlace{.group = gid, .bar = bar, .index = index});
    }
    return places;
}

bool Compositor::isGlassChip(const TabGroupHot& group, ViewId tab) const
{
    const ViewHot* const view = m_views.hot(tab);
    return m_tabIndicatorConfig.style == TabIndicatorStyle::Chips && isBackgroundBlurAvailable()
        && tab != group.activeView && !(view && view->urgent);
}

void Compositor::appendTabChipBlurs(const OutputHot& oh, TabGroupId group, std::pmr::vector<DrawListEntry>& outEntries,
                                    std::int32_t shiftX, std::int32_t shiftY, WindowPicture picture) const
{
    RectI bar;
    std::vector<RectI> segments;
    if (m_sessionLocked || !m_tabIndicatorConfig.enabled
        || !tabIndicatorLayoutOn(oh, group, shiftX, shiftY, bar, segments, picture)) {
        return;
    }
    const std::vector<ViewId>& tabs = m_tabGroups.cold(group)->views;
    for (std::size_t s = 0; s < segments.size() && s < tabs.size(); ++s) {
        if (!isGlassChip(*m_tabGroups.hot(group), tabs[s])
            || !segments[s].translated(shiftX, shiftY).intersects(oh.logicalGeometry)) {
            continue;
        }
        DrawListEntry entry;
        entry.kind = NodeKind::Blur;
        entry.globalGeometry = segments[s];
        entry.blur = blurParams(m_effectsConfig);
        entry.cornerRadii.fill(m_tabIndicatorConfig.chipRadiusPx);
        entry.crop = viewCropOn(m_tabGroups.hot(group)->activeView, oh);
        outEntries.push_back(entry);
    }
}

void Compositor::appendTabIndicatorDraws(const OutputHot& oh, double scale, TabGroupId group, std::int32_t shiftX,
                                         std::int32_t shiftY, std::pmr::vector<QuadDrawItem>& outDraws,
                                         bool blurredBelow, WindowPicture picture, const OverviewMove& move) const
{
    std::vector<RectI> segments;
    RectI shiftedBar;
    if (m_sessionLocked || oh.pixelWidth <= 0 || oh.pixelHeight <= 0 || !m_tabIndicatorConfig.enabled
        || !tabIndicatorLayoutOn(oh, group, shiftX - move.scrollX, shiftY - move.scrollY, shiftedBar, segments,
                                 picture)) {
        return;
    }
    const double effScale = (std::isfinite(scale) && scale > 0.01) ? scale : 1.0;
    const auto pixels = [&](const RectI& place) {
        return logicalToOutputPixelsUnclamped(place, oh.logicalGeometry, effScale)
            .translated(-overviewPixel(move.scrollX, 0, effScale), -overviewPixel(move.scrollY, 0, effScale));
    };
    const TabGroupHot* const gh = m_tabGroups.hot(group);
    const TabGroupCold* const gc = m_tabGroups.cold(group);

    bool anyPrivateTab = false;
    if (m_capturingWithoutPrivateViews) {
        for (const ViewId tabVid : gc->views) {
            if (isViewBlockedFromScreencast(tabVid)) {
                anyPrivateTab = true;
                break;
            }
        }
    }
    if (!blurredBelow) {
        const auto radius = static_cast<std::uint16_t>(
            std::clamp<long>(std::lround(static_cast<double>(m_tabIndicatorConfig.chipRadiusPx) * effScale), 0, 65535));
        for (std::size_t s = 0; s < segments.size() && s < gc->views.size(); ++s) {
            if (!isGlassChip(*gh, gc->views[s])) {
                continue;
            }
            QuadDrawItem back;
            back.op = DrawOpKind::SolidRect;
            back.dstPixels = pixels(segments[s].translated(shiftX, shiftY));
            if (!back.dstPixels.intersects(RectI{0, 0, oh.pixelWidth, oh.pixelHeight})) {
                continue;
            }
            back.cornerRadiiPx = {radius, radius, radius, radius};
            back.colorRgba = m_decorationPalette.surface;
            back.opaque = false;
            outDraws.push_back(back);
        }
    }
    if (m_tabIndicatorConfig.style == TabIndicatorStyle::Chips && gh->indicatorTextureId != 0 && !anyPrivateTab) {
        const RectI dstPx = pixels(shiftedBar.translated(move.scrollX, move.scrollY));
        if (!dstPx.isEmpty()) {
            QuadDrawItem item;
            item.op = DrawOpKind::ExternalTexture;
            item.externalTextureId = gh->indicatorTextureId;
            item.dstPixels = dstPx;
            item.srcUv = {0.0f, 0.0f, 1.0f, 1.0f};
            item.opacity = 1.0f;
            item.opaque = false;
            outDraws.push_back(item);
        }
        return;
    }

    const std::uint16_t rawRad = (m_tabIndicatorConfig.style == TabIndicatorStyle::Bar)
        ? static_cast<std::uint16_t>(
              std::min<std::int32_t>(m_tabIndicatorConfig.barRadiusPx, m_tabIndicatorConfig.barThicknessPx / 2))
        : m_tabIndicatorConfig.chipRadiusPx;
    const auto scaledRad =
        static_cast<std::uint16_t>(std::clamp<long>(std::lround(static_cast<double>(rawRad) * effScale), 0, 65535));
    const std::array<std::uint16_t, 4> segRadii{scaledRad, scaledRad, scaledRad, scaledRad};

    for (std::size_t s = 0; s < segments.size() && s < gc->views.size(); ++s) {
        const ViewId tabVid = gc->views[s];
        const ViewHot* const tvh = m_views.hot(tabVid);
        const bool isCurrent = (tabVid == gh->activeView);
        const bool isUrgent = (tvh && tvh->urgent);
        const RectI segPx = pixels(segments[s].translated(shiftX, shiftY));
        if (!segPx.intersects(RectI{0, 0, oh.pixelWidth, oh.pixelHeight})) {
            continue;
        }
        QuadDrawItem item;
        item.op = DrawOpKind::SolidRect;
        item.dstPixels = segPx;
        item.cornerRadiiPx = segRadii;
        item.opacity = 1.0f;
        auto premulRgba = [](const std::array<float, 4>& c, float scaleAlpha = 1.0f) noexcept -> std::array<float, 4> {
            const float a = std::clamp(c[3] * scaleAlpha, 0.0f, 1.0f);
            return {c[0] * a, c[1] * a, c[2] * a, a};
        };
        if (isUrgent) {
            item.colorRgba = premulRgba(m_decorationStyle.dangerColor);
            item.opaque = (item.colorRgba[3] >= 0.999f && scaledRad == 0);
        } else if (isCurrent) {
            item.colorRgba = premulRgba(m_decorationStyle.accentColor);
            item.opaque = (item.colorRgba[3] >= 0.999f && scaledRad == 0);
        } else if (m_tabIndicatorConfig.style == TabIndicatorStyle::Bar) {
            // Theme.tint(Theme.text, 0.35) over Theme.desktop. The bar is above the wallpaper, which can have the
            // color of the text, so it is not transparent.
            const std::array<float, 4>& text = m_decorationStyle.textColor;
            const std::array<float, 4>& desktop = m_decorationStyle.desktopColor;
            for (std::size_t c = 0; c < 3; ++c) {
                item.colorRgba[c] = desktop[c] + (text[c] - desktop[c]) * 0.35f;
            }
            item.colorRgba[3] = 1.0f;
            item.opaque = scaledRad == 0;
        } else {
            item.colorRgba = premulRgba(m_decorationStyle.chipColor);
            item.opaque = (item.colorRgba[3] >= 0.999f && scaledRad == 0);
        }
        outDraws.push_back(item);
    }
}

void Compositor::appendWindowDraws(const OutputHot& oh, double scale, const ViewHot& window, std::int32_t shiftX,
                                   std::int32_t shiftY, std::pmr::vector<DrawListEntry>& scratch,
                                   const DrawLists& lists, WindowPicture picture, const OverviewMove& move,
                                   bool cropped, const RectI& area) const
{
    const NodeHot* const rootHot = m_scene.hot(window.viewRootNode);
    if (!rootHot) {
        return;
    }
    const bool isAtRest = picture == WindowPicture::Overview;
    // The window keeps its own coordinates, because its animations have them too. The picture shows another area.
    const SceneView view{.area = oh.logicalGeometry.translated(-shiftX, -shiftY),
                         .scale = scale,
                         .staticBlurScale = oh.fractionalScale,
                         .outputBit = oh.bitIndex,
                         .isAtRest = isAtRest};
    // Content above the output can go down into it.
    RectI shownArea = view.area.translated(move.scrollX, move.scrollY - move.lowered);
    shownArea.height += move.lowered;
    const RectI shownIn = !area.isEmpty() ? area : cropped ? rootHot->crop : RectI{};
    const RectI crop = shownIn.isEmpty() ? RectI{} : shownIn.translated(-shiftX, -shiftY);
    // A window that leaves the output is not cut there, and its tab indicator is not either.
    const bool isIndicatorCut = !crop.isEmpty() && (!area.isEmpty() || !viewCropOn(rootHot->view, oh).isEmpty());
    const RectI indicatorCrop = isIndicatorCut ? crop : RectI{};
    OutputDamageRing::DamageList shownPx;
    shownPx.add(logicalToOutputPixelsUnclamped(shownArea, view.area, scale).outset(2)); // For the rounding
    const std::size_t first = lists.draws.size();
    EntryDrawer drawer(*this, view, shownPx, lists);
    // The tab indicator is above the window and below its popups, as in a frame on the screen.
    bool indicatorPending = true;
    const auto appendIndicator = [&] {
        if (!std::exchange(indicatorPending, false)) {
            return;
        }
        if (!isAtRest) {
            std::pmr::vector<DrawListEntry> chips(scratch.get_allocator());
            appendTabChipBlurs(oh, window.tabGroup, chips, shiftX, shiftY, picture);
            for (DrawListEntry& chip : chips) {
                chip.crop = indicatorCrop;
                (void)drawer.append(chip, /*isOpaque=*/false);
            }
        }
        const std::size_t firstOfIndicator = lists.draws.size();
        appendTabIndicatorDraws(oh, scale, window.tabGroup, shiftX, shiftY, lists.draws, /*blurredBelow=*/!isAtRest,
                                picture, move);
        for (std::size_t i = firstOfIndicator; isIndicatorCut && i < lists.draws.size(); ++i) {
            lists.draws[i].cropPixels = logicalToOutputPixelsUnclamped(shownIn, oh.logicalGeometry, scale);
        }
    };
    const std::int32_t scrollPxX = overviewPixel(move.scrollX, 0, scale);
    const std::int32_t scrollPxY = overviewPixel(move.scrollY, 0, scale);
    m_scene.flatten(window.viewRootNode, shownArea, scratch, crop,
                    isAtRest ? FlattenCull::ByGeometry : FlattenCull::KeepDrawnElsewhere, FlattenRoot::Always);
    for (const DrawListEntry& entry : scratch) {
        if ((isAtRest && (entry.kind == NodeKind::Blur || entry.kind == NodeKind::Snapshot))
            || (m_capturingWithoutPrivateViews
                && isDrawEntryBlockedFromScreencast(entry.view, entry.surface, entry.ghost))) {
            continue;
        }
        if (isAboveTabIndicator(window, entry)) {
            appendIndicator();
        }
        const std::size_t next = lists.draws.size();
        (void)drawer.append(entry, /*isOpaque=*/false);
        for (std::size_t i = next; i < lists.draws.size(); ++i) {
            QuadDrawItem& draw = lists.draws[i];
            draw.dstPixels = draw.dstPixels.translated(-scrollPxX, -scrollPxY);
            if (!draw.cutoutPixels.isEmpty()) {
                draw.cutoutPixels = draw.cutoutPixels.translated(-scrollPxX, -scrollPxY);
            }
        }
    }
    appendIndicator();
    if (!isAtRest) {
        joinCrossfadeParts(std::span(lists.draws).subspan(first), rootHot->view);
    }
}

void Compositor::appendTabDropTargetDraw(const OutputHot& oh, std::int32_t shiftX, std::int32_t shiftY,
                                         std::pmr::vector<QuadDrawItem>& outDraws, const RectI& area) const
{
    if (m_sessionLocked || oh.pixelWidth <= 0 || oh.pixelHeight <= 0) {
        return;
    }
    const double effScale = (std::isfinite(oh.fractionalScale) && oh.fractionalScale > 0.01) ? oh.fractionalScale : 1.0;
    // Highlight active drag-to-group drop target band while dragging a window over another window's titlebar/tab bar.
    if (m_interactiveGrab.kind == InteractiveGrabKind::Move && m_interactiveGrab.tabDropTarget.isValid()
        && !(m_capturingWithoutPrivateViews && isViewBlockedFromScreencast(m_interactiveGrab.tabDropTarget))
        && isViewVisibleOnActiveWorkspace(m_interactiveGrab.tabDropTarget)
        && !isViewFullscreen(m_interactiveGrab.tabDropTarget) && !isRuleShieldedView(m_interactiveGrab.tabDropTarget)) {
        const RectI targetFrame = viewFrameGeometry(m_interactiveGrab.tabDropTarget);
        if (!targetFrame.isEmpty()) {
            const ExclusiveInsets ins = viewDecorationInsets(m_interactiveGrab.tabDropTarget);
            const std::int32_t bandH = std::min(targetFrame.height, std::max<std::int32_t>(ins.top, 36));
            const RectI bandLogical =
                RectI{targetFrame.x, targetFrame.y, targetFrame.width, bandH}.translated(shiftX, shiftY);
            if (bandLogical.intersects(oh.logicalGeometry) && isViewShownOn(m_interactiveGrab.tabDropTarget, oh)) {
                const RectI bandPx =
                    logicalToOutputPixels(bandLogical, oh.logicalGeometry, oh.pixelWidth, oh.pixelHeight, effScale,
                                          /*expandForFractionalFilter=*/false);
                if (!bandPx.isEmpty()) {
                    const float alpha = std::clamp(m_decorationStyle.accentColor[3] * 0.35f, 0.0f, 1.0f);
                    QuadDrawItem dropOverlay;
                    dropOverlay.op = DrawOpKind::SolidRect;
                    dropOverlay.dstPixels = bandPx;
                    if (const RectI crop = area.isEmpty() ? viewCrop(m_interactiveGrab.tabDropTarget) : area;
                        !crop.isEmpty()) {
                        dropOverlay.cropPixels = logicalToOutputPixelsUnclamped(crop, oh.logicalGeometry, effScale);
                    }
                    dropOverlay.colorRgba = {m_decorationStyle.accentColor[0] * alpha,
                                             m_decorationStyle.accentColor[1] * alpha,
                                             m_decorationStyle.accentColor[2] * alpha, alpha};
                    dropOverlay.opacity = 1.0f;
                    dropOverlay.opaque = false;
                    outDraws.push_back(dropOverlay);
                }
            }
        }
    }
}

namespace {

constexpr std::int32_t kPortalBorderDamagePad = 4;
constexpr std::int32_t kPortalMinVisiblePx = 48;

[[nodiscard]] RectI portalDamageRect(const RectI& geom) noexcept
{
    if (geom.isEmpty()) {
        return {};
    }
    return RectI{geom.x - kPortalBorderDamagePad, geom.y - kPortalBorderDamagePad,
                 geom.width + 2 * kPortalBorderDamagePad, geom.height + 2 * kPortalBorderDamagePad};
}

bool populateSurfaceQuadDrawItem(QuadDrawItem& item, SurfaceId surfaceId, const SurfaceHot& sh) noexcept
{
    item.srcUv = {0.0f, 0.0f, 1.0f, 1.0f};
    if (sh.committed.isSinglePixel) {
        item.op = DrawOpKind::SolidRect;
        item.colorRgba = sh.committed.singlePixelRgba;
        return true;
    }
    if (!sh.committed.buffer.isValid()) {
        return false;
    }
    item.op = DrawOpKind::TexturedSurface;
    item.surface = surfaceId;
    item.buffer = sh.committed.buffer;
    item.bufferTransform = sh.committed.bufferTransform;
    if (sh.committed.hasViewportSource && sh.committed.bufferWidth > 0 && sh.committed.bufferHeight > 0) {
        const double scale = static_cast<double>(std::max<std::int32_t>(1, sh.committed.bufferScale));
        double baseW = static_cast<double>(sh.committed.bufferWidth) / scale;
        double baseH = static_cast<double>(sh.committed.bufferHeight) / scale;
        if (sh.committed.bufferTransform == WL_OUTPUT_TRANSFORM_90
            || sh.committed.bufferTransform == WL_OUTPUT_TRANSFORM_270
            || sh.committed.bufferTransform == WL_OUTPUT_TRANSFORM_FLIPPED_90
            || sh.committed.bufferTransform == WL_OUTPUT_TRANSFORM_FLIPPED_270) {
            std::swap(baseW, baseH);
        }
        if (baseW > 0.0 && baseH > 0.0) {
            const float vu0 = static_cast<float>(sh.committed.viewportSrcX / baseW);
            const float vv0 = static_cast<float>(sh.committed.viewportSrcY / baseH);
            const float vu1 = static_cast<float>((sh.committed.viewportSrcX + sh.committed.viewportSrcW) / baseW);
            const float vv1 = static_cast<float>((sh.committed.viewportSrcY + sh.committed.viewportSrcH) / baseH);
            item.srcUv = {vu0, vv0, vu1, vv1};
        }
    }
    if (sh.committed.isShm) {
        item.formatFlags = shmFormatFlags(sh.committed.shmFormat);
    } else if (sh.committed.isDmabuf) {
        item.drmFormat = sh.committed.drmFormat;
        QuadFormatFlags flags = QuadFormatFlags::None;
        if (sh.committed.drmFormat == DRM_FORMAT_ARGB2101010 || sh.committed.drmFormat == DRM_FORMAT_XRGB2101010) {
            flags = flags | QuadFormatFlags::SwizzleRB;
        }
        if (isDrmFormatOpaque(sh.committed.drmFormat)) {
            flags = flags | QuadFormatFlags::IgnoreAlpha;
        }
        if ((sh.committed.dmabufFlags & kDmabufFlagYInvert) != 0) {
            flags = flags | QuadFormatFlags::YInvert;
        }
        item.formatFlags = flags;
    }
    takeClientColors(item, sh.committed);
    return true;
}

} // namespace

std::uint64_t Compositor::createPortalMirror(ViewId sourceView, const RectI& geometry, OutputId output)
{
    const ViewHot* const vh = m_views.hot(sourceView);
    if (!vh || !vh->mapped || isRuleShieldedView(sourceView)) {
        return 0;
    }
    for (const PortalMirror& existing : m_portalMirrors) {
        if (existing.sourceView == sourceView) {
            if (!geometry.isEmpty()) {
                (void)setPortalMirrorGeometry(existing.id, geometry);
            }
            return existing.id;
        }
    }
    if (m_portalMirrors.size() >= PortalMirror::kMaxPortals) {
        return 0;
    }

    OutputId targetOut = (output.isValid() && m_outputs.alive(output)) ? output : defaultWorkspaceOutput();
    if (!targetOut.isValid() && !m_outputs.empty()) {
        targetOut = m_outputs.ids().front();
    }
    RectI outArea{0, 0, 1920, 1080};
    if (const OutputHot* const oh = targetOut.isValid() ? m_outputs.hot(targetOut) : nullptr) {
        outArea = oh->workArea();
    }

    RectI finalGeom = geometry;
    if (finalGeom.width <= 0 || finalGeom.height <= 0) {
        const std::int32_t w =
            std::min(PortalMirror::kDefaultWidth, std::max(PortalMirror::kMinWidth, outArea.width / 4));
        const std::int32_t h =
            std::min(PortalMirror::kDefaultHeight, std::max(PortalMirror::kMinHeight, outArea.height / 4));
        constexpr std::int32_t kMargin = 20;
        const std::int32_t stackOffset = static_cast<std::int32_t>(m_portalMirrors.size()) * 24;
        const std::int32_t x = std::max(outArea.x, outArea.right() - w - kMargin);
        const std::int32_t y = std::max(outArea.y, outArea.bottom() - h - kMargin - stackOffset);
        finalGeom = RectI{x, y, w, h};
    } else {
        finalGeom.width = std::clamp(finalGeom.width, PortalMirror::kMinWidth, PortalMirror::kMaxWidth);
        finalGeom.height = std::clamp(finalGeom.height, PortalMirror::kMinHeight, PortalMirror::kMaxHeight);
    }

    // Ensure at least kPortalMinVisiblePx stays on an enabled output.
    OutputId chosenOut = targetOut;
    bool overlapsAnyEnabled = false;
    OutputId firstEnabled;
    for (const OutputId oid : m_outputs.ids()) {
        const OutputHot* const oh = m_outputs.hot(oid);
        if (!oh || !oh->enabled || oh->logicalGeometry.isEmpty()) {
            continue;
        }
        if (!firstEnabled.isValid()) {
            firstEnabled = oid;
        }
        const RectI inter = finalGeom.intersected(oh->logicalGeometry);
        if (inter.width >= std::min(kPortalMinVisiblePx, finalGeom.width)
            && inter.height >= std::min(kPortalMinVisiblePx, finalGeom.height)) {
            overlapsAnyEnabled = true;
            chosenOut = oid;
            break;
        }
    }
    if (!overlapsAnyEnabled && firstEnabled.isValid()) {
        chosenOut = (targetOut.isValid() && m_outputs.hot(targetOut) && m_outputs.hot(targetOut)->enabled)
            ? targetOut
            : firstEnabled;
        if (const OutputHot* const oh = m_outputs.hot(chosenOut); oh && !oh->logicalGeometry.isEmpty()) {
            const RectI bounds = oh->logicalGeometry;
            const std::int32_t minVisW = std::min(kPortalMinVisiblePx, finalGeom.width);
            const std::int32_t minVisH = std::min(kPortalMinVisiblePx, finalGeom.height);
            finalGeom.x = std::clamp(finalGeom.x, bounds.x - finalGeom.width + minVisW, bounds.right() - minVisW);
            finalGeom.y = std::clamp(finalGeom.y, bounds.y - finalGeom.height + minVisH, bounds.bottom() - minVisH);
        }
    }

    PortalMirror pm;
    pm.id = m_nextPortalMirrorId++;
    pm.sourceView = sourceView;
    pm.output = chosenOut;
    pm.geometry = finalGeom;
    m_portalMirrors.push_back(pm);
    damageGlobalRect(portalDamageRect(finalGeom));
    if (m_placementObserver.onPortalsChanged) {
        m_placementObserver.onPortalsChanged(m_placementObserver.userData);
    }
    return pm.id;
}

bool Compositor::removePortalMirror(std::uint64_t portalId)
{
    const auto it = std::find_if(m_portalMirrors.begin(), m_portalMirrors.end(), [portalId](const PortalMirror& pm) {
        return pm.id == portalId;
    });
    if (it == m_portalMirrors.end()) {
        return false;
    }
    const RectI oldGeom = it->geometry;
    m_portalMirrors.erase(it);
    if (!oldGeom.isEmpty()) {
        damageGlobalRect(portalDamageRect(oldGeom));
    }
    if ((m_interactiveGrab.kind == InteractiveGrabKind::PortalMove
         || m_interactiveGrab.kind == InteractiveGrabKind::PortalResize)
        && m_interactiveGrab.portalId == portalId) {
        endInteractiveGrab(/*cancelled=*/true);
    }
    if (m_placementObserver.onPortalsChanged) {
        m_placementObserver.onPortalsChanged(m_placementObserver.userData);
    }
    return true;
}

bool Compositor::removePortalsForView(ViewId sourceView)
{
    if (!sourceView.isValid()) {
        return false;
    }
    bool removedAny = false;
    bool cancelActivePortalGrab = false;
    for (auto it = m_portalMirrors.begin(); it != m_portalMirrors.end();) {
        if (it->sourceView == sourceView) {
            const RectI oldGeom = it->geometry;
            const std::uint64_t removedId = it->id;
            it = m_portalMirrors.erase(it);
            if (!oldGeom.isEmpty()) {
                damageGlobalRect(portalDamageRect(oldGeom));
            }
            if ((m_interactiveGrab.kind == InteractiveGrabKind::PortalMove
                 || m_interactiveGrab.kind == InteractiveGrabKind::PortalResize)
                && m_interactiveGrab.portalId == removedId) {
                cancelActivePortalGrab = true;
            }
            removedAny = true;
        } else {
            ++it;
        }
    }
    if (cancelActivePortalGrab) {
        endInteractiveGrab(/*cancelled=*/true);
    }
    if (removedAny && m_placementObserver.onPortalsChanged) {
        m_placementObserver.onPortalsChanged(m_placementObserver.userData);
    }
    return removedAny;
}

bool Compositor::togglePortalMirror(ViewId sourceView)
{
    for (const PortalMirror& pm : m_portalMirrors) {
        if (pm.sourceView == sourceView) {
            return removePortalMirror(pm.id);
        }
    }
    return createPortalMirror(sourceView) != 0;
}

bool Compositor::setPortalMirrorGeometry(std::uint64_t portalId, const RectI& geometry)
{
    if (geometry.width <= 0 || geometry.height <= 0) {
        return false;
    }
    for (PortalMirror& pm : m_portalMirrors) {
        if (pm.id != portalId) {
            continue;
        }
        const RectI oldGeom = pm.geometry;
        RectI clamped = geometry;
        clamped.width = std::clamp(clamped.width, PortalMirror::kMinWidth, PortalMirror::kMaxWidth);
        clamped.height = std::clamp(clamped.height, PortalMirror::kMinHeight, PortalMirror::kMaxHeight);

        OutputId bestOut;
        std::int64_t bestArea = 0;
        OutputId fallbackOut;
        for (const OutputId oid : m_outputs.ids()) {
            const OutputHot* const oh = m_outputs.hot(oid);
            if (!oh || !oh->enabled || oh->logicalGeometry.isEmpty()) {
                continue;
            }
            if (!fallbackOut.isValid() || oid == pm.output) {
                fallbackOut = oid;
            }
            const RectI inter = clamped.intersected(oh->logicalGeometry);
            const std::int64_t area = static_cast<std::int64_t>(inter.width) * static_cast<std::int64_t>(inter.height);
            if (area > bestArea) {
                bestArea = area;
                bestOut = oid;
            }
        }
        OutputId anchorOut = bestOut.isValid() ? bestOut : fallbackOut;
        if (anchorOut.isValid()) {
            if (const OutputHot* const oh = m_outputs.hot(anchorOut); oh && !oh->logicalGeometry.isEmpty()) {
                const RectI inter = clamped.intersected(oh->logicalGeometry);
                const std::int32_t minVisW = std::min(kPortalMinVisiblePx, clamped.width);
                const std::int32_t minVisH = std::min(kPortalMinVisiblePx, clamped.height);
                if (inter.width < minVisW || inter.height < minVisH) {
                    const RectI bounds = oh->logicalGeometry;
                    clamped.x = std::clamp(clamped.x, bounds.x - clamped.width + minVisW, bounds.right() - minVisW);
                    clamped.y = std::clamp(clamped.y, bounds.y - clamped.height + minVisH, bounds.bottom() - minVisH);
                }
            }
            pm.output = anchorOut;
        }

        if (clamped == oldGeom) {
            return true;
        }
        pm.geometry = clamped;
        if (!oldGeom.isEmpty()) {
            damageGlobalRect(portalDamageRect(oldGeom));
        }
        damageGlobalRect(portalDamageRect(clamped));
        if (m_placementObserver.onPortalsChanged) {
            m_placementObserver.onPortalsChanged(m_placementObserver.userData);
        }
        return true;
    }
    return false;
}

void Compositor::damagePortalsForView(ViewId sourceView) noexcept
{
    if (!sourceView.isValid() || m_portalMirrors.empty() || m_sessionLocked) {
        return;
    }
    for (const PortalMirror& pm : m_portalMirrors) {
        if (pm.sourceView == sourceView && !pm.geometry.isEmpty()) {
            damageGlobalRect(portalDamageRect(pm.geometry));
        }
    }
}

void Compositor::relocatePortalsForOutputs()
{
    if (m_portalMirrors.empty()) {
        return;
    }
    OutputId firstEnabled;
    for (const OutputId oid : m_outputs.ids()) {
        if (const OutputHot* const oh = m_outputs.hot(oid); oh && oh->enabled && !oh->logicalGeometry.isEmpty()) {
            firstEnabled = oid;
            break;
        }
    }
    if (!firstEnabled.isValid()) {
        return;
    }
    bool anyChanged = false;
    for (PortalMirror& pm : m_portalMirrors) {
        const RectI oldGeom = pm.geometry;
        const OutputId oldOut = pm.output;
        OutputId targetOut;
        bool hasVisiblePart = false;
        for (const OutputId oid : m_outputs.ids()) {
            const OutputHot* const oh = m_outputs.hot(oid);
            if (!oh || !oh->enabled || oh->logicalGeometry.isEmpty()) {
                continue;
            }
            const RectI inter = pm.geometry.intersected(oh->logicalGeometry);
            if (inter.width >= std::min(kPortalMinVisiblePx, pm.geometry.width)
                && inter.height >= std::min(kPortalMinVisiblePx, pm.geometry.height)) {
                targetOut = oid;
                hasVisiblePart = true;
                break;
            }
        }
        if (!hasVisiblePart) {
            targetOut = (pm.output.isValid() && m_outputs.hot(pm.output) && m_outputs.hot(pm.output)->enabled)
                ? pm.output
                : firstEnabled;
            if (const OutputHot* const oh = m_outputs.hot(targetOut); oh && !oh->logicalGeometry.isEmpty()) {
                const RectI bounds = oh->logicalGeometry;
                const std::int32_t minVisW = std::min(kPortalMinVisiblePx, pm.geometry.width);
                const std::int32_t minVisH = std::min(kPortalMinVisiblePx, pm.geometry.height);
                pm.geometry.x =
                    std::clamp(pm.geometry.x, bounds.x - pm.geometry.width + minVisW, bounds.right() - minVisW);
                pm.geometry.y =
                    std::clamp(pm.geometry.y, bounds.y - pm.geometry.height + minVisH, bounds.bottom() - minVisH);
            }
        }
        pm.output = targetOut;
        if (pm.geometry != oldGeom || pm.output != oldOut) {
            if (!oldGeom.isEmpty()) {
                damageGlobalRect(portalDamageRect(oldGeom));
            }
            if (!pm.geometry.isEmpty()) {
                damageGlobalRect(portalDamageRect(pm.geometry));
            }
            anyChanged = true;
        }
    }
    if (anyChanged && m_placementObserver.onPortalsChanged) {
        m_placementObserver.onPortalsChanged(m_placementObserver.userData);
    }
}

bool Compositor::isSurfaceMirroredByVisiblePortal(SurfaceId surfaceId, OutputId onlyOutput) const noexcept
{
    if (m_sessionLocked || m_portalMirrors.empty() || !surfaceId.isValid()) {
        return false;
    }
    SurfaceId rootSurf = surfaceId;
    for (int depth = 0; depth < 64; ++depth) {
        const SurfaceHot* const curSh = m_surfaces.hot(rootSurf);
        if (!curSh || !curSh->subsurface.isValid()) {
            break;
        }
        const SubsurfaceHot* const subH = m_subsurfaces.hot(curSh->subsurface);
        if (!subH || !subH->parentSurface.isValid() || subH->parentSurface == rootSurf) {
            break;
        }
        rootSurf = subH->parentSurface;
    }
    const ViewId vid = viewIdFromSurface(rootSurf);
    if (!vid.isValid()) {
        return false;
    }
    for (const PortalMirror& pm : m_portalMirrors) {
        if (pm.sourceView != vid || pm.geometry.isEmpty()) {
            continue;
        }
        if (onlyOutput.isValid()) {
            if (const OutputHot* const oh = m_outputs.hot(onlyOutput);
                oh && oh->enabled && oh->powerOn && pm.geometry.intersects(oh->logicalGeometry)) {
                return true;
            }
        } else {
            for (const OutputId oid : m_outputs.ids()) {
                if (const OutputHot* const oh = m_outputs.hot(oid);
                    oh && oh->enabled && oh->powerOn && pm.geometry.intersects(oh->logicalGeometry)) {
                    return true;
                }
            }
        }
    }
    return false;
}

const PortalMirror* Compositor::findPortalMirror(std::uint64_t portalId) const noexcept
{
    for (const PortalMirror& pm : m_portalMirrors) {
        if (pm.id == portalId) {
            return &pm;
        }
    }
    return nullptr;
}

bool Compositor::hasVisiblePortalMirrorOnOutput(OutputId outputId) const noexcept
{
    if (m_sessionLocked || m_portalMirrors.empty()) {
        return false;
    }
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || !oh->enabled) {
        return false;
    }
    for (const PortalMirror& pm : m_portalMirrors) {
        const ViewHot* const vh = m_views.hot(pm.sourceView);
        if (!vh || !vh->mapped || !vh->surface.isValid()) {
            continue;
        }
        const SurfaceHot* const sh = m_surfaces.hot(vh->surface);
        if (!sh || !sh->committed.mapped) {
            continue;
        }
        if (pm.geometry.intersects(oh->logicalGeometry)) {
            return true;
        }
    }
    return false;
}

bool Compositor::hitTestPortalMirror(double globalX, double globalY, std::uint64_t& outPortalId,
                                     bool& outResizeCorner) const noexcept
{
    outPortalId = 0;
    outResizeCorner = false;
    if (m_sessionLocked || m_portalMirrors.empty() || !std::isfinite(globalX) || !std::isfinite(globalY)
        || isDesktopPeekActive()) {
        return false;
    }
    const std::int32_t px = static_cast<std::int32_t>(std::floor(globalX));
    const std::int32_t py = static_cast<std::int32_t>(std::floor(globalY));
    for (const OutputId oid : m_outputs.ids()) {
        const OutputHot* const oh = m_outputs.hot(oid);
        if (oh && oh->enabled && oh->logicalGeometry.contains(px, py)) {
            if (activeStripScrollForOutput(oid) != nullptr || isWorkspaceStreamActiveForOutput(oid)) {
                return false;
            }
            break;
        }
    }
    for (auto it = m_portalMirrors.rbegin(); it != m_portalMirrors.rend(); ++it) {
        const PortalMirror& pm = *it;
        const ViewHot* const vh = m_views.hot(pm.sourceView);
        if (!vh || !vh->mapped || !vh->surface.isValid()) {
            continue;
        }
        const SurfaceHot* const sh = m_surfaces.hot(vh->surface);
        if (!sh || !sh->committed.mapped) {
            continue;
        }
        if (!pm.geometry.contains(px, py)) {
            continue;
        }
        outPortalId = pm.id;
        const std::int32_t rx0 = pm.geometry.right() - PortalMirror::kResizeHandlePx;
        const std::int32_t ry0 = pm.geometry.bottom() - PortalMirror::kResizeHandlePx;
        outResizeCorner = (px >= rx0 && py >= ry0);
        return true;
    }
    return false;
}

void Compositor::cropSurfaceQuadToFrame(QuadDrawItem& item, const ViewHot& vh, const SurfaceHot& sh) const noexcept
{
    // A copy of the window shows its frame: the window geometry inside the surface, without the client shadows.
    // srcUv is a fraction of the surface, so the frame is a fraction of it.
    if (item.op != DrawOpKind::TexturedSurface || sh.committed.surfaceWidth <= 0 || sh.committed.surfaceHeight <= 0) {
        return;
    }
    const RectI wg = viewWindowGeometry(vh);
    const RectI surfaceLocal{0, 0, sh.committed.surfaceWidth, sh.committed.surfaceHeight};
    if (wg.isEmpty() || wg == surfaceLocal) {
        return;
    }
    // A frame that lies outside the main surface (on a subsurface) has no part of this texture to show.
    const RectI frame = wg.intersected(surfaceLocal);
    if (frame.isEmpty()) {
        return;
    }
    const float invW = 1.0f / static_cast<float>(surfaceLocal.width);
    const float invH = 1.0f / static_cast<float>(surfaceLocal.height);
    const float f0 = static_cast<float>(frame.x) * invW;
    const float f1 = static_cast<float>(frame.y) * invH;
    const float f2 = static_cast<float>(frame.right64()) * invW;
    const float f3 = static_cast<float>(frame.bottom64()) * invH;
    const std::array<float, 4> uv = item.srcUv;
    const float uSpan = uv[2] - uv[0];
    const float vSpan = uv[3] - uv[1];
    item.srcUv = {uv[0] + f0 * uSpan, uv[1] + f1 * vSpan, uv[0] + f2 * uSpan, uv[1] + f3 * vSpan};
}

void Compositor::appendPortalMirrorDraws(OutputId outputId, const OutputHot& oh,
                                         std::pmr::vector<QuadDrawItem>& outDraws) const
{
    (void)outputId;
    if (m_sessionLocked || m_portalMirrors.empty() || oh.pixelWidth <= 0 || oh.pixelHeight <= 0) {
        return;
    }
    const double effScale = (std::isfinite(oh.fractionalScale) && oh.fractionalScale > 0.01) ? oh.fractionalScale : 1.0;
    const auto borderRadiusPx = static_cast<std::uint16_t>(std::clamp<long>(std::lround(10.0 * effScale), 0, 65535));
    const std::array<std::uint16_t, 4> radii{borderRadiusPx, borderRadiusPx, borderRadiusPx, borderRadiusPx};
    const std::int32_t borderPadPx = std::max<std::int32_t>(2, static_cast<std::int32_t>(std::lround(2.0 * effScale)));

    for (const PortalMirror& pm : m_portalMirrors) {
        if (m_capturingWithoutPrivateViews && isViewBlockedFromScreencast(pm.sourceView)) {
            continue;
        }
        const ViewHot* const vh = m_views.hot(pm.sourceView);
        if (!vh || !vh->mapped || !vh->surface.isValid()) {
            continue;
        }
        const SurfaceHot* const sh = m_surfaces.hot(vh->surface);
        if (!sh || !sh->committed.mapped) {
            continue;
        }
        if (!pm.geometry.intersects(oh.logicalGeometry)) {
            continue;
        }
        const RectI dstPx = logicalToOutputPixelsUnclamped(pm.geometry, oh.logicalGeometry, effScale);
        if (dstPx.isEmpty()) {
            continue;
        }

        // Frame border behind the zero-copy live surface quad.
        QuadDrawItem frameItem;
        frameItem.op = DrawOpKind::SolidRect;
        frameItem.dstPixels = RectI{dstPx.x - borderPadPx, dstPx.y - borderPadPx, dstPx.width + 2 * borderPadPx,
                                    dstPx.height + 2 * borderPadPx};
        frameItem.cutoutPixels = dstPx;
        frameItem.cornerRadiiPx = radii;
        frameItem.cutoutCornerRadiiPx = radii;
        frameItem.colorRgba = {m_decorationStyle.accentColor[0] * 0.9f, m_decorationStyle.accentColor[1] * 0.9f,
                               m_decorationStyle.accentColor[2] * 0.9f, 0.9f};
        frameItem.opacity = pm.opacity;
        frameItem.opaque = false;
        outDraws.push_back(frameItem);

        // Zero-copy live surface draw referencing the target view's SurfaceId and BufferId directly on QRhi.
        QuadDrawItem surfItem;
        surfItem.dstPixels = dstPx;
        surfItem.cornerRadiiPx = radii;
        surfItem.opacity = pm.opacity;
        surfItem.opaque = false;
        if (populateSurfaceQuadDrawItem(surfItem, vh->surface, *sh)) {
            cropSurfaceQuadToFrame(surfItem, *vh, *sh);
            outDraws.push_back(surfItem);
        }

        // Bottom-right resize grip indicator.
        const std::int32_t gripPx = std::max<std::int32_t>(4, static_cast<std::int32_t>(std::lround(10.0 * effScale)));
        QuadDrawItem grip;
        grip.op = DrawOpKind::SolidRect;
        grip.dstPixels =
            RectI{dstPx.right() - gripPx - borderPadPx, dstPx.bottom() - gripPx - borderPadPx, gripPx, gripPx};
        grip.colorRgba = {0.85f, 0.90f, 1.0f, 0.75f};
        grip.opacity = pm.opacity;
        grip.opaque = false;
        outDraws.push_back(grip);
    }
}

void Compositor::consumeButtonRelease(std::uint32_t button) noexcept
{
    const auto& pressed = m_input.pressedButtons();
    if (button == 0 || std::find(pressed.begin(), pressed.end(), button) == pressed.end()
        || m_input.isButtonSuppressed(button)) {
        return;
    }
    const auto last = m_ssdConsumedButtons.begin() + m_ssdConsumedButtonCount;
    if (std::find(m_ssdConsumedButtons.begin(), last, button) == last
        && m_ssdConsumedButtonCount < m_ssdConsumedButtons.size()) {
        m_ssdConsumedButtons[m_ssdConsumedButtonCount++] = button;
    }
}

void Compositor::cancelOverviewDrag() noexcept
{
    m_overviewTouch = OverviewTouchState{};
    if (m_overviewDrag.active) {
        const std::uint32_t triggerButton = m_overviewDrag.triggerButton;
        m_overviewDrag = OverviewDragState{};
        consumeButtonRelease(triggerButton);
        damageAllOutputs();
    }
}

void Compositor::setOverviewRenamedWorkspace(WorkspaceId workspace)
{
    const WorkspaceId next = (m_workspaceStream.overviewActive && !m_sessionLocked && m_workspaces.alive(workspace))
        ? workspace
        : WorkspaceId{};
    // One output has the field: that of the workspace, or the one in use when each output shows the same row.
    OutputId output;
    if (next.isValid()) {
        output = m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput ? m_workspaces.hot(next)->output
                                                                          : overviewFocusOutput();
    }
    if (m_workspaceStream.overviewRenamedWorkspace != next || m_workspaceStream.overviewRenamedOutput != output) {
        m_workspaceStream.overviewRenamedWorkspace = next;
        m_workspaceStream.overviewRenamedOutput = output;
        if (next.isValid()) {
            // The field is on the small card, so the column brings it into view and then stays there.
            const OverviewSections sections = overviewSections(output);
            const auto card = std::ranges::find(sections.workspaces, next);
            OverviewScrollAxis& column = overviewScrollOf(output).column;
            if (card != sections.workspaces.end()) {
                column.target = sections.layout.offsetFor(
                    static_cast<std::size_t>(std::distance(sections.workspaces.begin(), card)),
                    static_cast<std::int32_t>(std::lround(column.target)));
                column.at = column.target;
                refreshOverviewHover();
            }
        }
        damageAllOutputs();
    }
}

void Compositor::appendOverviewEdge(const RectI& target, std::uint16_t radius, double scale, float opacity,
                                    std::pmr::vector<QuadDrawItem>& outDraws) const
{
    const std::int32_t width = std::max<std::int32_t>(2, static_cast<std::int32_t>(std::lround(2.0 * scale)));
    QuadDrawItem edge;
    edge.op = DrawOpKind::SolidRect;
    edge.dstPixels = RectI{target.x - width, target.y - width, target.width + 2 * width, target.height + 2 * width};
    edge.cutoutPixels = target;
    edge.colorRgba = {m_decorationStyle.accentColor[0], m_decorationStyle.accentColor[1],
                      m_decorationStyle.accentColor[2], 1.0f};
    edge.opacity = opacity;
    const auto outer = static_cast<std::uint16_t>(radius + width);
    edge.cornerRadiiPx = {outer, outer, outer, outer};
    edge.cutoutCornerRadiiPx = {radius, radius, radius, radius};
    edge.opaque = false;
    outDraws.push_back(edge);
}

void Compositor::lowerOverviewContent(const OutputHot& oh, double scale, const OverviewWindow& window,
                                      const RectI& framePx, std::size_t first,
                                      std::pmr::vector<QuadDrawItem>& draws) const
{
    const TabGroupId tabs = m_views.hot(window.view)->tabGroup;
    const TabGroupCold* const group = tabs.isValid() ? m_tabGroups.cold(tabs) : nullptr;
    const std::int32_t title = kOverviewTitleHeight + (group && group->views.size() > 1 ? kOverviewTabsHeight : 0);
    // The title starts below the line of the edge. It can end inside a pixel, and the content is below that part too.
    const double titleEnd = std::floor((title + 1) * oh.fractionalScale);
    const std::int32_t start = oh.logicalGeometry.y;
    const std::int64_t content = std::int64_t{window.frame.y} + viewDecorationInsets(window.view).top;
    const std::int32_t contentTop = overviewPixel(content, start, scale) - overviewPixel(window.frame.y, start, scale);
    const double progress = std::clamp(m_workspaceStream.overviewProgress, 0.0f, 1.0f);
    if (progress <= 0.0) {
        return;
    }
    const auto by = std::max(0, static_cast<std::int32_t>(std::lround((titleEnd - contentTop) * progress)));
    const SurfaceId main = m_views.hot(window.view)->surface;
    const SurfaceHot* const mainHot = m_surfaces.hot(main);
    const std::int32_t surfaceHeight = mainHot ? mainHot->committed.surfaceHeight : 0;
    const std::int32_t shadowAbove = viewWindowGeometry(window.view).y;
    // The cut comes with the zoom. A shadow that the client draws around its frame goes in the same way.
    const auto cut = [progress](std::int64_t from, std::int64_t to) {
        return std::llround(static_cast<double>(from) + static_cast<double>(to - from) * progress);
    };
    for (std::size_t i = first; i < draws.size(); ++i) {
        QuadDrawItem& item = draws[i];
        if (!item.surface.isValid() || item.dstPixels.isEmpty()) {
            continue; // The decoration stays at the frame.
        }
        const RectI whole = item.dstPixels.translated(0, by);
        if (isPopupDraw(item)) {
            item.dstPixels = whole;
            continue;
        }
        const std::int64_t frameEnd = framePx.bottom64();
        const std::int64_t contentStart = std::int64_t{framePx.y} + contentTop + by;
        const std::int64_t left = cut(whole.x, std::max<std::int64_t>(whole.x, framePx.x));
        const std::int64_t top = cut(whole.y, std::max<std::int64_t>(whole.y, contentStart));
        const std::int64_t right = cut(whole.right64(), std::min(whole.right64(), framePx.right64()));
        // The line starts at the end of the content before the move, or at the end of the frame when that is lower.
        const std::int64_t bottom =
            std::min<std::int64_t>(whole.bottom64(), cut(std::max(item.dstPixels.bottom64(), frameEnd), frameEnd));
        if (right <= left || bottom <= top) {
            item.dstPixels = RectI{};
            continue;
        }
        item.dstPixels = RectI::fromEdges(left, top, right, bottom);
        const std::array<float, 4> uv = item.srcUv;
        const float perPixelX = (uv[2] - uv[0]) / static_cast<float>(whole.width);
        const float perPixelY = (uv[3] - uv[1]) / static_cast<float>(whole.height);
        item.srcUv = {uv[0] + perPixelX * static_cast<float>(left - whole.x),
                      uv[1] + perPixelY * static_cast<float>(top - whole.y),
                      uv[2] - perPixelX * static_cast<float>(whole.right64() - right),
                      uv[3] - perPixelY * static_cast<float>(whole.bottom64() - bottom)};
        // The shadow above the frame ends inside a pixel, and the first row below the title has no part of it.
        if (item.surface == main && surfaceHeight > 0) {
            const double shadow = static_cast<double>(shadowAbove) / surfaceHeight;
            item.srcUv[1] = std::min(std::max(item.srcUv[1], static_cast<float>(shadow * progress)), item.srcUv[3]);
        }
        // The title is above the upper corners.
        for (const std::size_t corner : {0U, 1U}) {
            item.cornerRadiiPx[corner] =
                static_cast<std::uint16_t>(std::lround(item.cornerRadiiPx[corner] * (1.0 - progress)));
        }
    }
    const auto isCut = [](const QuadDrawItem& item) {
        return item.surface.isValid() && item.dstPixels.isEmpty();
    };
    draws.erase(std::remove_if(draws.begin() + static_cast<std::ptrdiff_t>(first), draws.end(), isCut), draws.end());
}

bool Compositor::isPopupDraw(const QuadDrawItem& item) const noexcept
{
    const SurfaceHot* const root = m_surfaces.hot(rootSurfaceOf(item.surface));
    return root && root->role == SurfaceRole::XdgPopup;
}

void Compositor::roundOverviewCorners(const OutputHot& oh, const RectI& framePx, std::size_t first,
                                      std::pmr::vector<QuadDrawItem>& draws) const
{
    const double progress = std::clamp(m_workspaceStream.overviewProgress, 0.0f, 1.0f);
    // One pixel more than the edge, so that no soft pixel of the window shows outside of it.
    const std::int64_t radius = std::lround((kOverviewWindowRadius * oh.fractionalScale + 1.0) * progress);
    const auto round = [&](const RectI& rect, std::array<std::uint16_t, 4>& radii) {
        const std::int64_t left = std::abs(rect.x - framePx.x);
        const std::int64_t top = std::abs(rect.y - framePx.y);
        const std::int64_t right = std::abs(rect.right64() - framePx.right64());
        const std::int64_t bottom = std::abs(rect.bottom64() - framePx.bottom64());
        const std::array<std::int64_t, 4> away{std::max(left, top), std::max(right, top), std::max(right, bottom),
                                               std::max(left, bottom)};
        bool isRound = false;
        for (std::size_t corner = 0; corner < radii.size(); ++corner) {
            if (const std::int64_t least = radius - away[corner]; least > radii[corner]) {
                radii[corner] = static_cast<std::uint16_t>(least);
                isRound = true;
            }
        }
        return isRound;
    };
    for (std::size_t i = first; i < draws.size(); ++i) {
        QuadDrawItem& item = draws[i];
        if (item.dstPixels.isEmpty() || item.shadowSoftnessPx > 0.0f || isPopupDraw(item)) {
            continue;
        }
        if (round(item.dstPixels, item.cornerRadiiPx)) {
            item.opaque = false;
        }
        if (!item.cutoutPixels.isEmpty()) {
            round(item.cutoutPixels, item.cutoutCornerRadiiPx);
        }
    }
}

void Compositor::appendOverviewWindowEdge(const OutputHot& oh, double scale, ViewId view, bool isSelected,
                                          const RectI& framePx, std::pmr::vector<QuadDrawItem>& outDraws) const
{
    const float progress = std::clamp(m_workspaceStream.overviewProgress, 0.0f, 1.0f);
    if (progress <= 0.05f || (m_capturingWithoutPrivateViews && isViewBlockedFromScreencast(view))) {
        return;
    }
    // An accent edge for the selected window and for the one below the pointer, and a quiet line for the others.
    const bool isHovered = !m_overviewDrag.dragging && m_workspaceStream.overviewHoveredView == view;
    const bool hasAccent = isHovered || isSelected;
    const RectI& outer = framePx;
    const auto line =
        std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround((hasAccent ? 2.0 : 1.0) * oh.fractionalScale)));
    const RectI inner{outer.x + line, outer.y + line, outer.width - 2 * line, outer.height - 2 * line};
    if (inner.isEmpty()) {
        return;
    }
    // The quiet line is on the ground of the card, as in the design language, and not on the window. The color of the
    // desktop has no alpha, so the ground covers what is below it.
    const std::array<float, 4>& accent = m_decorationStyle.accentColor;
    const std::array<float, 4> ground =
        colorOver({accent[0], accent[1], accent[2], kOverviewSelectedAlpha},
                  colorOver(m_decorationStyle.shadeColor, m_decorationStyle.desktopColor));
    const auto radius = static_cast<std::uint16_t>(std::lround(kOverviewWindowRadius * oh.fractionalScale * progress));
    const auto appendRing = [&](const RectI& inside, const std::array<float, 4>& color) {
        const auto width = static_cast<std::int32_t>(inside.x - outer.x);
        const auto innerRadius = static_cast<std::uint16_t>(std::max<std::int32_t>(0, radius - width));
        QuadDrawItem edge;
        edge.op = DrawOpKind::SolidRect;
        edge.dstPixels = outer;
        edge.cutoutPixels = inside;
        edge.colorRgba = {color[0], color[1], color[2], 1.0f};
        edge.opacity = color[3] * progress;
        edge.cornerRadiiPx = {radius, radius, radius, radius};
        edge.cutoutCornerRadiiPx = {innerRadius, innerRadius, innerRadius, innerRadius};
        edge.opaque = false;
        outDraws.push_back(edge);
    };
    if (hasAccent) {
        appendRing(inner, accent);
        return;
    }
    // The border that the compositor gives a window can be wider than the line, and the ground shows through it. The
    // left inset can also have the place of the tab indicator, and the right one has only the border.
    if (const std::int32_t width = viewDecorationInsets(view).right; width > 0) {
        // The most pixels that the border can have, because both of its edges are on whole pixels.
        const auto cover = std::max(line, static_cast<std::int32_t>(std::ceil(width * scale)));
        const RectI border{outer.x + cover, outer.y + cover, outer.width - 2 * cover, outer.height - 2 * cover};
        if (cover > line && !border.isEmpty()) {
            appendRing(border, m_decorationStyle.inactiveTitleColor);
        }
    }
    appendRing(inner, colorOver(m_decorationStyle.inactiveBorderColor, ground));
}

namespace {

/// A picture of the desktop goes back into the scene of the same output, so it has the colors of that scene. Shadows
/// and translucent windows must blend in them too, or they change when a transition starts and ends.
[[nodiscard]] PassColors scenePassColors(const OutputHot& output) noexcept
{
    return output.hdrEnabled ? PassColors::Scene : PassColors::Srgb;
}

} // namespace

void Compositor::buildWorkspaceStreamPlan(OutputId outputId, FrameArena& arena, FramePlan& outPlan) const noexcept
{
    if (m_sessionLocked) {
        return;
    }
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || !oh->enabled || oh->pixelWidth <= 0 || oh->pixelHeight <= 0) {
        return;
    }

    // DPMS power off: blank the output to opaque black with no workspace offscreen passes.
    if (!oh->powerOn) {
        OutputFramePlan blankPass(arena.resource());
        describeOutput(outputId, *oh, blankPass);
        blankPass.backgroundColor = {0.0f, 0.0f, 0.0f, 1.0f};
        const RectI fullPx{0, 0, oh->pixelWidth, oh->pixelHeight};
        blankPass.renderDamagePx.add(fullPx);
        blankPass.fbDamageClipsPx.add(fullPx);
        blankPass.clearDamagePx.add(fullPx);
        blankPass.needsBackgroundClear = true;
        outPlan.outputPasses.push_back(std::move(blankPass));
        return;
    }

    auto emitWorkspaceOffscreenPass =
        [&](WorkspaceId wsId, std::int32_t rtW, std::int32_t rtH, double effScale, PassStageKind stageKind,
            const std::pmr::vector<DrawListEntry>& bgList, const std::pmr::vector<DrawListEntry>& bottomList,
            std::pmr::vector<DrawListEntry>& childScratch, const std::array<float, 4>& clearColor,
            const OverviewSections* overview = nullptr) noexcept -> std::uint32_t {
        const std::uint32_t targetId = static_cast<std::uint32_t>(outPlan.offscreenPasses.size()) + 1u;
        OffscreenPassPlan offPass(arena.resource());
        offPass.output = outputId;
        offPass.colors = scenePassColors(*oh);
        offPass.targetId = targetId;
        offPass.stageKind = stageKind;
        offPass.pixelWidth = rtW;
        offPass.pixelHeight = rtH;
        offPass.scale = effScale;
        offPass.clearColor = clearColor;

        for (const DrawListEntry& e : bgList) {
            appendDrawEntryScaled(*this, e, oh->logicalGeometry, effScale, m_effectsConfig.analyticShadows,
                                  offPass.draws);
        }
        for (const DrawListEntry& e : bottomList) {
            appendDrawEntryScaled(*this, e, oh->logicalGeometry, effScale, m_effectsConfig.analyticShadows,
                                  offPass.draws);
        }

        if (overview) {
            // A window that gets a card fades out where it is, also between the other windows.
            const float shown = 1.0f - std::clamp(m_workspaceStream.overviewProgress, 0.0f, 1.0f);
            const auto heightOf = [this](ViewId view) {
                return std::ranges::find(m_stackingOrder, view) - m_stackingOrder.begin();
            };
            std::vector<OverviewWindow> cards;
            std::size_t nextCard = 0;
            if (shown > 0.0f) {
                cards = overview->cards;
                std::ranges::sort(cards, {}, [&heightOf](const OverviewWindow& card) {
                    return heightOf(card.view);
                });
            }
            const auto appendCard = [&](const OverviewWindow& card) {
                const std::size_t first = offPass.draws.size();
                appendWindowDraws(*oh, effScale, *m_views.hot(card.view), 0, 0, childScratch, drawListsOf(offPass),
                                  WindowPicture::Overview);
                for (std::size_t i = first; i < offPass.draws.size(); ++i) {
                    offPass.draws[i].opacity *= shown;
                    offPass.draws[i].opaque = false;
                }
            };
            const auto lowered = static_cast<std::int32_t>(
                std::ceil((kOverviewTitleHeight + kOverviewTabsHeight + 1) * oh->fractionalScale / effScale));
            for (const OverviewWindow& window : overview->windows) {
                while (nextCard < cards.size() && heightOf(cards[nextCard].view) < heightOf(window.view)) {
                    appendCard(cards[nextCard++]);
                }
                const std::int32_t stripX = window.onStrip ? overview->stripX : 0;
                const std::int32_t stripY = window.onStrip ? overview->stripY : 0;
                const RectI framePx =
                    overviewPixels(window.frame, oh->logicalGeometry, effScale)
                        .translated(-overviewPixel(stripX, 0, effScale), -overviewPixel(stripY, 0, effScale));
                const std::size_t first = offPass.draws.size();
                appendWindowDraws(*oh, effScale, *m_views.hot(window.view), window.shiftX, window.shiftY, childScratch,
                                  drawListsOf(offPass), WindowPicture::Overview, OverviewMove{stripX, stripY, lowered},
                                  /*cropped=*/false);
                lowerOverviewContent(*oh, effScale, window, framePx, first, offPass.draws);
                roundOverviewCorners(*oh, framePx, first, offPass.draws);
                appendOverviewWindowEdge(*oh, effScale, window.view, window.view == overview->selectedView, framePx,
                                         offPass.draws);
            }
            while (nextCard < cards.size()) {
                appendCard(cards[nextCard++]);
            }
            outPlan.offscreenPasses.push_back(std::move(offPass));
            return targetId;
        }
        offPass.isDesktopPicture = true;
        for (const ViewId vid : m_stackingOrder) {
            const ViewHot* const vh = m_views.hot(vid);
            if (!vh || !vh->mapped || vh->minimized || !vh->viewRootNode.isValid()) {
                continue;
            }
            if (!isViewOnWorkspace(vid, wsId)) {
                continue;
            }
            if (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput && vh->output.isValid()
                && vh->output != outputId) {
                continue;
            }
            if (vh->tabGroup.isValid()) {
                if (const TabGroupHot* const tgh = m_tabGroups.hot(vh->tabGroup); tgh && tgh->activeView != vid) {
                    continue;
                }
            }
            appendWindowAtRest(*oh, effScale, vid, childScratch, offPass);
        }
        outPlan.offscreenPasses.push_back(std::move(offPass));
        return targetId;
    };

    const std::vector<WorkspaceId> outWorkspaces = workspacesForOutput(outputId);
    const WorkspaceId outActiveWs = activeWorkspaceForOutput(outputId);

    // The top and overlay layers belong to the output, not to a workspace. Every stream keeps them fixed on
    // the screen above the workspaces: the bar, the OSD, the popouts and the drag icon do not slide, turn
    // or shrink with them. The layer rules of the overview apply to the two overview modes only.
    auto topEntries = arena.makeVector<DrawListEntry>(m_scene.nodeCount());
    auto ovEntries = arena.makeVector<DrawListEntry>(m_scene.nodeCount());
    if (m_layerTop.isValid()) {
        m_scene.flatten(m_layerTop, oh->logicalGeometry, topEntries);
    }
    if (!isWorkspaceOverviewShown()) {
        insertDesktopMenus(*oh, topEntries);
    }
    if (m_layerOverlay.isValid()) {
        m_scene.flatten(m_layerOverlay, oh->logicalGeometry, ovEntries);
    }
    const bool overviewRules = isWorkspaceOverviewShown();
    // The drag icon and its subsurfaces are no layer surfaces, but they belong to the screen too.
    const auto isUnderDragIcon = [this](SurfaceId surface) {
        SurfaceId cur = surface;
        for (int depth = 0; depth < 32 && cur.isValid(); ++depth) {
            const SurfaceHot* const sh = m_surfaces.hot(cur);
            if (!sh) {
                return false;
            }
            if (sh->role == SurfaceRole::DragIcon) {
                return true;
            }
            const SubsurfaceHot* const sub = sh->subsurface.isValid() ? m_subsurfaces.hot(sh->subsurface) : nullptr;
            if (!sub) {
                return false;
            }
            cur = sub->parentSurface;
        }
        return false;
    };
    auto appendScreenLayers = [&](OutputFramePlan& pass) {
        for (const auto* entries : {&topEntries, &ovEntries}) {
            for (const DrawListEntry& e : *entries) {
                bool isBackdrop = false;
                bool hideInOverview = false;
                const bool isLayerSurf = resolveLayerOverviewRule(e.surface, isBackdrop, hideInOverview);
                // An XWayland override-redirect window sits in the top layer but belongs to its workspace.
                if ((e.surface.isValid() && !isLayerSurf && !isUnderDragIcon(e.surface))
                    || (overviewRules && (isBackdrop || hideInOverview))
                    || (m_capturingWithoutPrivateViews
                        && isDrawEntryBlockedFromScreencast(e.view, e.surface, e.ghost))) {
                    continue;
                }
                appendScreenEntry(*this, e, *oh, m_effectsConfig.analyticShadows, pass);
            }
        }
    };

    if (m_workspaceStream.mode == WorkspaceStreamMode::Cube
        || m_workspaceStream.mode == WorkspaceStreamMode::Overview3D) {
        std::vector<WorkspaceCubeFace> faces;
        if (m_workspaceStream.mode == WorkspaceStreamMode::Cube) {
            m_workspaceStream.computeCubeFaces(outWorkspaces, outActiveWs, oh->logicalGeometry, faces);
        } else {
            m_workspaceStream.computeOverview3DFaces(outWorkspaces, outActiveWs, oh->logicalGeometry, faces);
        }
        if (faces.empty()) {
            return;
        }

        auto bgEntries = arena.makeVector<DrawListEntry>(m_scene.nodeCount());
        auto bottomEntries = arena.makeVector<DrawListEntry>(m_scene.nodeCount());
        if (m_layerBackground.isValid()) {
            m_scene.flatten(m_layerBackground, oh->logicalGeometry, bgEntries);
        }
        if (m_layerBottom.isValid()) {
            m_scene.flatten(m_layerBottom, oh->logicalGeometry, bottomEntries);
        }
        auto childEntries = arena.makeVector<DrawListEntry>(32);

        OutputFramePlan outPass(arena.resource());
        describeOutput(outputId, *oh, outPass);
        outPass.backgroundColor = {0.03f, 0.04f, 0.07f, 1.0f};
        const RectI fullPx{0, 0, oh->pixelWidth, oh->pixelHeight};
        outPass.renderDamagePx.add(fullPx);
        outPass.fbDamageClipsPx.add(fullPx);
        outPass.clearDamagePx.add(fullPx);
        outPass.needsBackgroundClear = true;
        outPass.needsDepthBuffer = true;

        const bool isOverview3D = (m_workspaceStream.mode == WorkspaceStreamMode::Overview3D);
        if (isOverview3D) {
            // Sort Overview3D cards back-to-front so blended rounded corners compose cleanly without clipping.
            std::stable_sort(faces.begin(), faces.end(),
                             [](const WorkspaceCubeFace& a, const WorkspaceCubeFace& b) noexcept {
                                 return a.transform.translateZ < b.transform.translateZ;
                             });
        }

        outPass.quad3Ds.reserve(faces.size());
        outPass.draws.reserve(faces.size() + 1 + topEntries.size() + ovEntries.size());
        for (const WorkspaceCubeFace& face : faces) {
            if (!isOverview3D && face.transform.backfaceCull) {
                const std::array<float, 16> m = face.transform.computeModelMatrix(face.logicalBounds);
                const double d = static_cast<double>(face.transform.cameraDistancePx);
                const bool isBackFacing = (std::isfinite(d) && d > 1e-3)
                    ? ((static_cast<double>(face.transform.translateX) * static_cast<double>(m[8])
                        + static_cast<double>(face.transform.translateY) * static_cast<double>(m[9])
                        + (static_cast<double>(face.transform.translateZ) - d) * static_cast<double>(m[10]))
                       >= 0.0)
                    : (static_cast<double>(m[10]) <= 0.0);
                if (isBackFacing) {
                    continue;
                }
            }

            const float rtScale = isOverview3D
                ? std::clamp(std::max(face.transform.scaleX, face.transform.scaleY) * 1.15f, 0.15f, 1.0f)
                : 1.0f;
            const std::int32_t passW =
                std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(oh->pixelWidth * rtScale)));
            const std::int32_t passH =
                std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(oh->pixelHeight * rtScale)));
            const double passEffScale = oh->fractionalScale * static_cast<double>(rtScale);
            const std::uint32_t targetId =
                emitWorkspaceOffscreenPass(face.workspace, passW, passH, passEffScale, PassStageKind::WorkspaceStream,
                                           bgEntries, bottomEntries, childEntries, m_backgroundColor);

            QuadDrawItem faceItem;
            faceItem.op = DrawOpKind::Quad3D;
            faceItem.offscreenTargetId = targetId;
            faceItem.dstPixels = fullPx;
            faceItem.srcUv = {0.0f, 0.0f, 1.0f, 1.0f};
            faceItem.colorRgba = {1.0f, 1.0f, 1.0f, 1.0f};
            faceItem.opacity = std::clamp(face.transform.opacity, 0.0f, 1.0f);
            faceItem.opaque = (!isOverview3D && faceItem.opacity >= 0.999f);
            faceItem.hidesFarther = faceItem.opaque; // The cards of the overview are sorted.
            if (isOverview3D) {
                const double scaledRad =
                    (8.0 * oh->fractionalScale) / static_cast<double>(std::max(face.transform.scaleX, 0.15f));
                const auto cardCornerRad =
                    static_cast<std::uint16_t>(std::clamp<long>(std::lround(scaledRad), 0, 65535));
                faceItem.cornerRadiiPx = {cardCornerRad, cardCornerRad, cardCornerRad, cardCornerRad};
            }
            faceItem.quad3DIndex = static_cast<std::int32_t>(outPass.quad3Ds.size());
            outPass.quad3Ds.push_back(Quad3DData::fromTransform3D(
                face.transform, face.logicalBounds, oh->logicalGeometry, oh->fractionalScale, face.shadingFactor));
            outPass.draws.push_back(faceItem);
        }

        appendScreenLayers(outPass);
        appendSoftwareCursorDraw(outputId, *oh, outPass);
        outPlan.outputPasses.push_back(std::move(outPass));
        return;
    }

    std::vector<WorkspaceStreamTile> tiles;
    const bool isOverview = (m_workspaceStream.mode == WorkspaceStreamMode::Overview);
    const float overviewT = isOverview ? std::clamp(m_workspaceStream.overviewProgress, 0.0f, 1.0f) : 1.0f;
    const OverviewSections sections = isOverview ? overviewSections(outputId) : OverviewSections{};
    if (isOverview) {
        computeOverviewTiles(outputId, sections, tiles);
    } else if (m_workspaceStream.mode == WorkspaceStreamMode::SwitchSlide) {
        m_workspaceStream.computeSwitchSlideLayout(oh->logicalGeometry, tiles);
    }
    if (tiles.empty()) {
        return;
    }

    // Emit one offscreen pass per visible workspace tile scaled by tile.zoomScale (Wayfire render-scale rule).
    // Assign FramePlan-unique offscreenTargetId values so multi-output frames never collide.
    auto bgEntries = arena.makeVector<DrawListEntry>(m_scene.nodeCount());
    auto bottomEntries = arena.makeVector<DrawListEntry>(m_scene.nodeCount());
    if (m_layerBackground.isValid()) {
        m_scene.flatten(m_layerBackground, oh->logicalGeometry, bgEntries);
    }
    if (m_layerBottom.isValid()) {
        m_scene.flatten(m_layerBottom, oh->logicalGeometry, bottomEntries);
    }

    // The large workspace of the overview has its own ground and no copy of the wallpaper, so its pass has only the
    // windows. The interface draws the small ones.
    const auto noEntries = arena.makeVector<DrawListEntry>(0);
    auto childEntries = arena.makeVector<DrawListEntry>(32);
    for (WorkspaceStreamTile& tile : tiles) {
        if (isOverview && tile.zoomScale <= 0.0f) {
            tile.offscreenTargetId = 0;
            continue;
        }
        const std::int32_t rtW =
            std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(oh->pixelWidth * tile.zoomScale)));
        const std::int32_t rtH =
            std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(oh->pixelHeight * tile.zoomScale)));
        const double effScale = oh->fractionalScale * static_cast<double>(tile.zoomScale);
        tile.offscreenTargetId = emitWorkspaceOffscreenPass(
            tile.workspace, rtW, rtH, effScale, PassStageKind::WorkspaceStream, isOverview ? noEntries : bgEntries,
            isOverview ? noEntries : bottomEntries, childEntries,
            isOverview ? std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f} : m_backgroundColor,
            isOverview ? &sections : nullptr);
    }

    // Build final output pass compositing the workspace stream tiles.
    OutputFramePlan outPass(arena.resource());
    describeOutput(outputId, *oh, outPass);
    outPass.backgroundColor = {0.03f, 0.04f, 0.07f, 1.0f};
    const RectI fullPx{0, 0, oh->pixelWidth, oh->pixelHeight};
    outPass.renderDamagePx.add(fullPx);
    outPass.fbDamageClipsPx.add(fullPx);
    outPass.clearDamagePx.add(fullPx);
    outPass.needsBackgroundClear = true;

    if (isOverview) {
        // Render BACKGROUND, BOTTOM, and explicit overviewBackdrop layer-shell surfaces behind the workspaces.
        bool hasOwnBackdrop = false;
        for (const DrawListEntry& e : bgEntries) {
            bool isBackdrop = false;
            bool hideInOverview = false;
            (void)resolveLayerOverviewRule(e.surface, isBackdrop, hideInOverview);
            if (hideInOverview
                || (m_capturingWithoutPrivateViews && isDrawEntryBlockedFromScreencast(e.view, e.surface, e.ghost))) {
                continue;
            }
            hasOwnBackdrop |= isBackdrop;
            appendDrawEntryScaled(*this, e, oh->logicalGeometry, oh->fractionalScale, m_effectsConfig.analyticShadows,
                                  outPass.draws);
        }
        for (const DrawListEntry& e : bottomEntries) {
            bool isBackdrop = false;
            bool hideInOverview = false;
            (void)resolveLayerOverviewRule(e.surface, isBackdrop, hideInOverview);
            if (hideInOverview
                || (m_capturingWithoutPrivateViews && isDrawEntryBlockedFromScreencast(e.view, e.surface, e.ghost))) {
                continue;
            }
            hasOwnBackdrop |= isBackdrop;
            appendDrawEntryScaled(*this, e, oh->logicalGeometry, oh->fractionalScale, m_effectsConfig.analyticShadows,
                                  outPass.draws);
        }
        for (const DrawListEntry& e : topEntries) {
            bool isBackdrop = false;
            bool hideInOverview = false;
            if (!resolveLayerOverviewRule(e.surface, isBackdrop, hideInOverview) || !isBackdrop || hideInOverview
                || (m_capturingWithoutPrivateViews && isDrawEntryBlockedFromScreencast(e.view, e.surface, e.ghost))) {
                continue;
            }
            hasOwnBackdrop |= isBackdrop;
            appendDrawEntryScaled(*this, e, oh->logicalGeometry, oh->fractionalScale, m_effectsConfig.analyticShadows,
                                  outPass.draws);
        }
        for (const DrawListEntry& e : ovEntries) {
            bool isBackdrop = false;
            bool hideInOverview = false;
            if (!resolveLayerOverviewRule(e.surface, isBackdrop, hideInOverview) || !isBackdrop || hideInOverview
                || (m_capturingWithoutPrivateViews && isDrawEntryBlockedFromScreencast(e.view, e.surface, e.ghost))) {
                continue;
            }
            hasOwnBackdrop |= isBackdrop;
            appendDrawEntryScaled(*this, e, oh->logicalGeometry, oh->fractionalScale, m_effectsConfig.analyticShadows,
                                  outPass.draws);
        }
        if (overviewT > 0.001f) {
            const auto cover = [&](const std::array<float, 4>& color, float alpha) {
                QuadDrawItem scrim;
                scrim.op = DrawOpKind::SolidRect;
                scrim.dstPixels = fullPx;
                scrim.colorRgba = {color[0], color[1], color[2], 1.0f};
                scrim.opacity = alpha * overviewT;
                scrim.opaque = false;
                outPass.draws.push_back(scrim);
            };
            // A surface with the rule overviewBackdrop is the choice of the user, so it shows.
            if (!hasOwnBackdrop) {
                cover(m_decorationStyle.desktopColor, kOverviewDesktopAlpha);
            }
            cover(m_decorationStyle.shadeColor, m_decorationStyle.shadeColor[3]);
        }
    }

    if (m_workspaceStream.mode == WorkspaceStreamMode::SwitchSlide && tiles.size() >= 2) {
        outPass.transitionFromTargetId = tiles[0].offscreenTargetId;
        outPass.transitionToTargetId = tiles[1].offscreenTargetId;
    }

    for (const WorkspaceStreamTile& tile : tiles) {
        if (tile.offscreenTargetId == 0) {
            continue;
        }
        // Compute unclamped pixel coordinates so SwitchSlide tiles slide smoothly off-screen
        // under hardware scissor clipping instead of squishing against output edges.
        const double sx = static_cast<double>(tile.dstRect.x - oh->logicalGeometry.x) * oh->fractionalScale;
        const double sy = static_cast<double>(tile.dstRect.y - oh->logicalGeometry.y) * oh->fractionalScale;
        const double ex = static_cast<double>(tile.dstRect.right64() - oh->logicalGeometry.x) * oh->fractionalScale;
        const double ey = static_cast<double>(tile.dstRect.bottom64() - oh->logicalGeometry.y) * oh->fractionalScale;
        const RectI tilePx =
            RectI::fromEdges(static_cast<std::int64_t>(std::lround(sx)), static_cast<std::int64_t>(std::lround(sy)),
                             static_cast<std::int64_t>(std::lround(ex)), static_cast<std::int64_t>(std::lround(ey)));
        if (tilePx.isEmpty() || !tilePx.intersects(fullPx)) {
            continue;
        }
        const auto cardRadius =
            static_cast<std::uint16_t>(std::lround(kOverviewCardRadius * oh->fractionalScale * overviewT));
        if (isOverview && overviewT > 0.001f) {
            QuadDrawItem ground;
            ground.op = DrawOpKind::SolidRect;
            ground.dstPixels = tilePx;
            ground.colorRgba = {m_decorationStyle.accentColor[0], m_decorationStyle.accentColor[1],
                                m_decorationStyle.accentColor[2], 1.0f};
            ground.opacity = kOverviewSelectedAlpha * overviewT;
            ground.cornerRadiiPx = {cardRadius, cardRadius, cardRadius, cardRadius};
            ground.opaque = false;
            outPass.draws.push_back(ground);
        }

        QuadDrawItem tileItem;
        tileItem.op = DrawOpKind::OffscreenTexture;
        tileItem.offscreenTargetId = tile.offscreenTargetId;
        tileItem.dstPixels = tilePx;
        tileItem.srcUv = {0.0f, 0.0f, 1.0f, 1.0f};
        tileItem.opacity = 1.0f;
        tileItem.opaque = !isOverview;
        if (isOverview) {
            // The picture has the size of its target, so no pixel is resampled. The card cuts what is outside it.
            const double scale = oh->fractionalScale;
            const RectI picture{tilePx.x + static_cast<std::int32_t>(std::lround(tile.insetX * scale)),
                                tilePx.y + static_cast<std::int32_t>(std::lround(tile.insetY * scale)),
                                std::max(1, static_cast<std::int32_t>(std::lround(oh->pixelWidth * tile.zoomScale))),
                                std::max(1, static_cast<std::int32_t>(std::lround(oh->pixelHeight * tile.zoomScale)))};
            // The margin of the card stays free, so a column at the edge of the strip ends before it.
            const auto margin =
                static_cast<std::int32_t>(std::lround(kOverviewLargePadding * scale * static_cast<double>(overviewT)));
            tileItem.dstPixels = picture.intersected(
                RectI{tilePx.x + margin, tilePx.y + margin, tilePx.width - 2 * margin, tilePx.height - 2 * margin});
            if (tileItem.dstPixels.isEmpty()) {
                continue;
            }
            const auto part = [](std::int64_t at, std::int32_t start, std::int32_t length) {
                return static_cast<float>(static_cast<double>(at - start) / length);
            };
            tileItem.srcUv = {part(tileItem.dstPixels.x, picture.x, picture.width),
                              part(tileItem.dstPixels.y, picture.y, picture.height),
                              part(tileItem.dstPixels.right64(), picture.x, picture.width),
                              part(tileItem.dstPixels.bottom64(), picture.y, picture.height)};
        }
        outPass.draws.push_back(tileItem);
    }

    // The edge of the tag chip below the dragged window.
    if (isOverview) {
        if (m_overviewDrag.dragging && !m_overviewDrag.hoverTag.empty()) {
            for (const OverviewTagPill& pill : sections.pills) {
                if (pill.tag == m_overviewDrag.hoverTag) {
                    const RectI pillPx = logicalToOutputPixels(pill.rect, oh->logicalGeometry, oh->pixelWidth,
                                                               oh->pixelHeight, oh->fractionalScale, false);
                    appendOverviewEdge(pillPx, static_cast<std::uint16_t>(pillPx.height / 2), oh->fractionalScale,
                                       overviewT, outPass.draws);
                }
            }
        }
    }

    appendScreenLayers(outPass);
    // The interface draws the small workspaces and the titles, and the dragged window is above them.
    if (isOverview) {
        if (m_overviewDrag.dragging && m_overviewDrag.draggedView.isValid()) {
            const ViewHot* const dvh = m_views.hot(m_overviewDrag.draggedView);
            const SurfaceHot* const dsh = (dvh && dvh->surface.isValid()) ? m_surfaces.hot(dvh->surface) : nullptr;
            if (dvh && dvh->mapped && !dvh->minimized && dsh && dsh->committed.mapped) {
                constexpr std::int32_t kThumbW = 240;
                constexpr std::int32_t kThumbH = 150;
                const RectI thumbLogical{
                    static_cast<std::int32_t>(std::lround(m_overviewDrag.currentX)) - kThumbW / 2,
                    static_cast<std::int32_t>(std::lround(m_overviewDrag.currentY)) - kThumbH / 2,
                    kThumbW,
                    kThumbH,
                };
                // The interface shows a card for the window at a zone and at another workspace.
                const bool hasCard = m_overviewDrag.hoverZone >= 0
                    || (m_overviewDrag.hoverIsCard && m_overviewDrag.hoverWorkspace != m_overviewDrag.sourceWorkspace);
                if (!hasCard && thumbLogical.intersects(oh->logicalGeometry)) {
                    const double effScale =
                        (std::isfinite(oh->fractionalScale) && oh->fractionalScale > 0.01) ? oh->fractionalScale : 1.0;
                    const RectI thumbPx = logicalToOutputPixelsUnclamped(thumbLogical, oh->logicalGeometry, effScale);
                    if (!thumbPx.isEmpty()) {
                        const auto thumbRad =
                            static_cast<std::uint16_t>(std::clamp<long>(std::lround(8.0 * effScale), 0, 65535));
                        QuadDrawItem thumb;
                        thumb.dstPixels = thumbPx;
                        thumb.cornerRadiiPx = {thumbRad, thumbRad, thumbRad, thumbRad};
                        thumb.opacity = 0.88f;
                        thumb.opaque = false;
                        if (populateSurfaceQuadDrawItem(thumb, dvh->surface, *dsh)) {
                            cropSurfaceQuadToFrame(thumb, *dvh, *dsh);
                            outPass.draws.push_back(thumb);
                        }
                    }
                }
            }
        }
    }
    appendSoftwareCursorDraw(outputId, *oh, outPass);

    outPlan.outputPasses.push_back(std::move(outPass));
}

void Compositor::describeOutput(OutputId outputId, const OutputHot& oh, OutputFramePlan& outPass) const noexcept
{
    outPass.output = outputId;
    outPass.pixelWidth = oh.pixelWidth;
    outPass.pixelHeight = oh.pixelHeight;
    outPass.scale = oh.fractionalScale;
    outPass.transform = oh.transform;
    outPass.hdrEnabled = oh.hdrEnabled;
    outPass.sdrBrightnessNits = oh.sdrBrightnessNits;
    outPass.colorDescription = oh.colorDescription;
    if (oh.powerOn) {
        outPass.accessibilityZoom = m_accessibility.zoomFactor;
        outPass.accessibilityCenterX = m_accessibility.centerX;
        outPass.accessibilityCenterY = m_accessibility.centerY;
        outPass.accessibilityInvertColors = m_accessibility.invertColors;
        outPass.accessibilityGrayscale = m_accessibility.grayscale;
    }
}

void Compositor::appendSoftwareCursorDraw(OutputId outputId, const OutputHot& oh,
                                          OutputFramePlan& outPass) const noexcept
{
    const bool hwCursor = !outPass.isOffscreenCapture && !isCursorEffectivelySoftwareForced(outputId) && m_backend
        && m_backend->usesHardwareCursor(outputId);
    if (hwCursor || !m_cursor.visible || m_cursor.width <= 0 || m_cursor.height <= 0) {
        return;
    }
    const RectI cursorLogical = scaledCursorLogicalRect(m_cursor);
    if (!cursorLogical.intersects(oh.logicalGeometry)) {
        return;
    }
    const double csx = static_cast<double>(cursorLogical.x - oh.logicalGeometry.x) * oh.fractionalScale;
    const double csy = static_cast<double>(cursorLogical.y - oh.logicalGeometry.y) * oh.fractionalScale;
    const double cex = static_cast<double>(cursorLogical.right64() - oh.logicalGeometry.x) * oh.fractionalScale;
    const double cey = static_cast<double>(cursorLogical.bottom64() - oh.logicalGeometry.y) * oh.fractionalScale;
    const RectI cursorPx =
        RectI::fromEdges(static_cast<std::int64_t>(std::lround(csx)), static_cast<std::int64_t>(std::lround(csy)),
                         static_cast<std::int64_t>(std::lround(cex)), static_cast<std::int64_t>(std::lround(cey)));
    if (cursorPx.isEmpty()) {
        return;
    }
    QuadDrawItem cursorItem;
    cursorItem.dstPixels = cursorPx;
    cursorItem.opacity = 1.0f;
    cursorItem.opaque = false;
    cursorItem.isSoftwareCursor = true;
    if (m_cursor.surface.isValid()) {
        if (const SurfaceHot* const csh = m_surfaces.hot(m_cursor.surface); csh && csh->committed.mapped) {
            takeClientColors(cursorItem, csh->committed);
            if (csh->committed.isSinglePixel) {
                cursorItem.op = DrawOpKind::SolidRect;
                cursorItem.colorRgba = csh->committed.singlePixelRgba;
                cursorItem.opacity = csh->committed.alphaMultiplier;
            } else {
                cursorItem.op = DrawOpKind::TexturedSurface;
                cursorItem.surface = m_cursor.surface;
                cursorItem.buffer = csh->committed.buffer;
                cursorItem.srcUv = clientSourceUv(csh->committed);
                cursorItem.bufferTransform = csh->committed.bufferTransform;
                cursorItem.opacity = csh->committed.alphaMultiplier;
                if (csh->committed.isShm) {
                    cursorItem.formatFlags = shmFormatFlags(csh->committed.shmFormat);
                } else if (csh->committed.isDmabuf) {
                    if (isDrmFormatOpaque(csh->committed.drmFormat)) {
                        cursorItem.formatFlags = QuadFormatFlags::IgnoreAlpha;
                    }
                    if (csh->committed.drmFormat == DRM_FORMAT_ARGB2101010
                        || csh->committed.drmFormat == DRM_FORMAT_XRGB2101010) {
                        cursorItem.formatFlags = cursorItem.formatFlags | QuadFormatFlags::SwizzleRB;
                    }
                    if ((csh->committed.dmabufFlags & kDmabufFlagYInvert) != 0) {
                        cursorItem.formatFlags = cursorItem.formatFlags | QuadFormatFlags::YInvert;
                    }
                }
            }
        } else if (m_cursor.shape != 0) {
            cursorItem.op = DrawOpKind::CursorSprite;
            cursorItem.cursorShape = m_cursor.shape;
        } else {
            cursorItem.op = DrawOpKind::SolidRect;
            cursorItem.colorRgba = m_cursor.fallbackColor;
        }
    } else if (m_cursor.shape != 0) {
        cursorItem.op = DrawOpKind::CursorSprite;
        cursorItem.cursorShape = m_cursor.shape;
    } else {
        cursorItem.op = DrawOpKind::SolidRect;
        cursorItem.colorRgba = m_cursor.fallbackColor;
    }
    outPass.draws.push_back(cursorItem);
}

void Compositor::buildDesktopPeekPlan(OutputId outputId, FrameArena& arena, FramePlan& outPlan) const noexcept
{
    if (m_sessionLocked) {
        return;
    }
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || !oh->enabled || oh->pixelWidth <= 0 || oh->pixelHeight <= 0) {
        return;
    }

    auto bgEntries = arena.makeVector<DrawListEntry>(m_scene.nodeCount());
    auto bottomEntries = arena.makeVector<DrawListEntry>(m_scene.nodeCount());
    if (m_layerBackground.isValid()) {
        m_scene.flatten(m_layerBackground, oh->logicalGeometry, bgEntries);
    }
    if (m_layerBottom.isValid()) {
        m_scene.flatten(m_layerBottom, oh->logicalGeometry, bottomEntries);
    }

    const float winOpacity = std::clamp(1.0f - m_desktopPeek.progress, 0.0f, 1.0f);
    const bool needWindowsPass = m_desktopPeek.active || winOpacity > 0.001f;

    std::uint32_t windowsTargetId = 0;
    if (needWindowsPass) {
        // Target 1 (uFromDesktop): full windows scene on active workspace.
        windowsTargetId = static_cast<std::uint32_t>(outPlan.offscreenPasses.size()) + 1u;
        OffscreenPassPlan windowsPass(arena.resource());
        windowsPass.output = outputId;
        windowsPass.colors = scenePassColors(*oh);
        windowsPass.targetId = windowsTargetId;
        windowsPass.pixelWidth = oh->pixelWidth;
        windowsPass.pixelHeight = oh->pixelHeight;
        windowsPass.scale = oh->fractionalScale;
        windowsPass.clearColor = m_backgroundColor;
        windowsPass.isDesktopPicture = true;
        for (const DrawListEntry& e : bgEntries) {
            appendDrawEntryScaled(*this, e, oh->logicalGeometry, oh->fractionalScale, m_effectsConfig.analyticShadows,
                                  windowsPass.draws);
        }
        for (const DrawListEntry& e : bottomEntries) {
            appendDrawEntryScaled(*this, e, oh->logicalGeometry, oh->fractionalScale, m_effectsConfig.analyticShadows,
                                  windowsPass.draws);
        }
        auto childEntries = arena.makeVector<DrawListEntry>(32);
        for (const ViewId vid : m_stackingOrder) {
            if (m_capturingWithoutPrivateViews && isViewBlockedFromScreencast(vid)) {
                continue;
            }
            const ViewHot* const vh = m_views.hot(vid);
            if (!vh || !vh->mapped || vh->minimized || !vh->viewRootNode.isValid()) {
                continue;
            }
            if (!isViewOnWorkspace(vid, activeWorkspaceForOutput(outputId))) {
                continue;
            }
            if (vh->tabGroup.isValid()) {
                if (const TabGroupHot* const tgh = m_tabGroups.hot(vh->tabGroup); tgh && tgh->activeView != vid) {
                    continue;
                }
            }
            appendWindowAtRest(*oh, oh->fractionalScale, vid, childEntries, windowsPass);
        }
        outPlan.offscreenPasses.push_back(std::move(windowsPass));
    }

    // Target 2 (uToDesktop): bare desktop (BACKGROUND + BOTTOM layers only).
    const std::uint32_t bareTargetId = static_cast<std::uint32_t>(outPlan.offscreenPasses.size()) + 1u;
    OffscreenPassPlan barePass(arena.resource());
    barePass.output = outputId;
    barePass.colors = scenePassColors(*oh);
    barePass.targetId = bareTargetId;
    barePass.pixelWidth = oh->pixelWidth;
    barePass.pixelHeight = oh->pixelHeight;
    barePass.scale = oh->fractionalScale;
    barePass.clearColor = m_backgroundColor;
    for (const DrawListEntry& e : bgEntries) {
        appendDrawEntryScaled(*this, e, oh->logicalGeometry, oh->fractionalScale, m_effectsConfig.analyticShadows,
                              barePass.draws);
    }
    for (const DrawListEntry& e : bottomEntries) {
        appendDrawEntryScaled(*this, e, oh->logicalGeometry, oh->fractionalScale, m_effectsConfig.analyticShadows,
                              barePass.draws);
    }
    outPlan.offscreenPasses.push_back(std::move(barePass));

    OutputFramePlan outPass(arena.resource());
    describeOutput(outputId, *oh, outPass);
    outPass.backgroundColor = m_backgroundColor;
    const RectI fullPx{0, 0, oh->pixelWidth, oh->pixelHeight};
    outPass.renderDamagePx.add(fullPx);
    outPass.fbDamageClipsPx.add(fullPx);
    outPass.clearDamagePx.add(fullPx);
    outPass.needsBackgroundClear = true;
    if (needWindowsPass) {
        outPass.transitionFromTargetId = windowsTargetId;
        outPass.transitionToTargetId = bareTargetId;
    }

    // Emit bareTargetId first, windowsTargetId second so fallback crossfade matches desktop.peek progress.
    QuadDrawItem bareItem;
    bareItem.op = DrawOpKind::OffscreenTexture;
    bareItem.offscreenTargetId = bareTargetId;
    bareItem.dstPixels = fullPx;
    bareItem.opacity = 1.0f;
    bareItem.opaque = true;
    outPass.draws.push_back(bareItem);

    if (needWindowsPass) {
        QuadDrawItem winItem;
        winItem.op = DrawOpKind::OffscreenTexture;
        winItem.offscreenTargetId = windowsTargetId;
        winItem.dstPixels = fullPx;
        winItem.opacity = winOpacity;
        winItem.opaque = false;
        outPass.draws.push_back(winItem);
    }

    // Keep TOP and OVERLAY layer-shell surfaces (panels, docks, OSDs) visible above peek.
    auto topEntries = arena.makeVector<DrawListEntry>(m_scene.nodeCount());
    auto ovEntries = arena.makeVector<DrawListEntry>(m_scene.nodeCount());
    if (m_layerTop.isValid()) {
        m_scene.flatten(m_layerTop, oh->logicalGeometry, topEntries);
    }
    insertDesktopMenus(*oh, topEntries);
    if (m_layerOverlay.isValid()) {
        m_scene.flatten(m_layerOverlay, oh->logicalGeometry, ovEntries);
    }
    for (const DrawListEntry& e : topEntries) {
        if (m_capturingWithoutPrivateViews && isDrawEntryBlockedFromScreencast(e.view, e.surface, e.ghost)) {
            continue;
        }
        appendScreenEntry(*this, e, *oh, m_effectsConfig.analyticShadows, outPass);
    }
    for (const DrawListEntry& e : ovEntries) {
        if (m_capturingWithoutPrivateViews && isDrawEntryBlockedFromScreencast(e.view, e.surface, e.ghost)) {
            continue;
        }
        appendScreenEntry(*this, e, *oh, m_effectsConfig.analyticShadows, outPass);
    }

    appendSoftwareCursorDraw(outputId, *oh, outPass);
    outPlan.outputPasses.push_back(std::move(outPass));
}

void Compositor::buildStripScrollPlan(OutputId outputId, FrameArena& arena, FramePlan& outPlan) const noexcept
{
    if (m_sessionLocked) {
        return;
    }
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (activeStripScrollForOutput(outputId) == nullptr || !oh || !oh->enabled || oh->pixelWidth <= 0
        || oh->pixelHeight <= 0) {
        return;
    }

    const RectI fullPx{0, 0, oh->pixelWidth, oh->pixelHeight};

    // Pass 1 (uBelow): undisplaced BACKGROUND + BOTTOM layers.
    auto bgEntries = arena.makeVector<DrawListEntry>(m_scene.nodeCount());
    auto bottomEntries = arena.makeVector<DrawListEntry>(m_scene.nodeCount());
    if (m_layerBackground.isValid()) {
        m_scene.flatten(m_layerBackground, oh->logicalGeometry, bgEntries);
    }
    if (m_layerBottom.isValid()) {
        m_scene.flatten(m_layerBottom, oh->logicalGeometry, bottomEntries);
    }
    const std::uint32_t belowTargetId = static_cast<std::uint32_t>(outPlan.offscreenPasses.size()) + 1u;
    OffscreenPassPlan belowPass(arena.resource());
    belowPass.output = outputId;
    belowPass.colors = scenePassColors(*oh);
    belowPass.targetId = belowTargetId;
    belowPass.pixelWidth = oh->pixelWidth;
    belowPass.pixelHeight = oh->pixelHeight;
    belowPass.scale = oh->fractionalScale;
    belowPass.clearColor = m_backgroundColor;
    for (const DrawListEntry& e : bgEntries) {
        appendDrawEntryScaled(*this, e, oh->logicalGeometry, oh->fractionalScale, m_effectsConfig.analyticShadows,
                              belowPass.draws);
    }
    for (const DrawListEntry& e : bottomEntries) {
        appendDrawEntryScaled(*this, e, oh->logicalGeometry, oh->fractionalScale, m_effectsConfig.analyticShadows,
                              belowPass.draws);
    }
    outPlan.offscreenPasses.push_back(std::move(belowPass));

    // Pass 2 (uStrip): uBelow RGB with zeroed alpha, then shifted strip columns composited over it.
    // This matches strip_transition.glsl so getStripColor() recovers exact column RGB and alpha,
    // including translucent columns and strip-chromatic fringe compensation over uBelow.
    const std::uint32_t stripTargetId = static_cast<std::uint32_t>(outPlan.offscreenPasses.size()) + 1u;
    OffscreenPassPlan stripPass(arena.resource());
    stripPass.output = outputId;
    stripPass.colors = scenePassColors(*oh);
    stripPass.hasCoverageAlpha = true;
    stripPass.targetId = stripTargetId;
    stripPass.pixelWidth = oh->pixelWidth;
    stripPass.pixelHeight = oh->pixelHeight;
    stripPass.scale = oh->fractionalScale;
    stripPass.clearColor = {0.0f, 0.0f, 0.0f, 0.0f};

    QuadDrawItem belowBase;
    belowBase.op = DrawOpKind::OffscreenTexture;
    belowBase.offscreenTargetId = belowTargetId;
    belowBase.dstPixels = fullPx;
    belowBase.opacity = 1.0f;
    belowBase.opaque = true;
    belowBase.formatFlags = QuadFormatFlags::ZeroAlpha;
    stripPass.draws.push_back(belowBase);

    stripPass.isDesktopPicture = true;
    const std::vector<OverviewStripPlace> places = stripPlacesOn(outputId);
    // The strip that has the window, and how far it is from its place at rest. A strip that stands still has no state.
    const auto placeOf = [&places](ViewId view) -> const OverviewStripPlace* {
        const auto place = std::ranges::find(places, view, &OverviewStripPlace::view);
        return place == places.end() ? nullptr : &*place;
    };
    const auto stripOf = [&](const OverviewStripPlace* place) {
        return activeStripScroll({outputId, place ? place->part : 0});
    };
    const auto shiftOf = [](const StripScrollState* strip) {
        return strip ? strip->shift() : std::array<std::int32_t, 2>{};
    };
    // At rest the layout keeps a column in its part. On the way it can be over the part beside it.
    const auto partOfColumn = [&](ViewId view, const ViewHot& window) {
        const OverviewStripPlace* const place = placeOf(view);
        const bool isFree = window.interactiveMoving || window.interactiveResizing || isViewFullscreen(view)
            || m_layoutTransactions.entryFor(view);
        return place && !isFree && stripOf(place) ? place->area : RectI{};
    };
    const auto [wholeX, wholeY] = shiftOf(activeStripScroll({outputId}));
    stripPass.windowShiftX = wholeX;
    stripPass.windowShiftY = wholeY;

    auto childEntries = arena.makeVector<DrawListEntry>(32);
    for (const ViewId vid : m_stackingOrder) {
        if (m_capturingWithoutPrivateViews && isViewBlockedFromScreencast(vid)) {
            continue;
        }
        const ViewHot* const vh = m_views.hot(vid);
        if (!vh || !vh->mapped || vh->minimized || vh->floating || !vh->viewRootNode.isValid()) {
            continue;
        }
        if (!isViewOnWorkspace(vid, activeWorkspaceForOutput(outputId))) {
            continue;
        }
        if (vh->tabGroup.isValid()) {
            if (const TabGroupHot* const tgh = m_tabGroups.hot(vh->tabGroup); tgh && tgh->activeView != vid) {
                continue;
            }
        }
        const OverviewStripPlace* const place = placeOf(vid);
        const StripScrollState* const strip = stripOf(place);
        auto [x, y] = shiftOf(strip);
        RectI area;
        const auto waiting = waitingShift(vid, outputId);
        if (const RectI frame = viewFrameGeometry(vid); isOutOfView(frame)) {
            if (waiting && vh->strip.parked != std::array<std::int32_t, 2>{}) {
                // Its new target can be out of the strip.
                x = (*waiting)[0];
                y = (*waiting)[1];
                const StripScrollState* const own = activeStripScroll(vh->strip.id);
                area = own ? own->partLogical : RectI{};
            } else if (strip && place && !place->overflows) {
                x += place->x - frame.x;
                y += place->y - frame.y;
                area = place->area;
            } else if (!activeLayoutCrossfadeForView(vid)) {
                // The layout also hides windows below the outputs that the strip did not carry there. A morph shows
                // such a window until it is there.
                continue;
            }
        } else {
            area = partOfColumn(vid, *vh);
            // The picture has the scroll already, and a window that waits for its client has its old place.
            // Its target can be out of the strip.
            if (waiting) {
                x = (*waiting)[0];
                y = (*waiting)[1];
            }
        }
        if (x != wholeX || y != wholeY) {
            stripPass.stripShifts.push_back({.view = vid, .x = x - wholeX, .y = y - wholeY});
        }
        appendWindowDraws(*oh, oh->fractionalScale, *vh, x, y, childEntries, drawListsOf(stripPass),
                          WindowPicture::MovingDesktop, OverviewMove{}, /*cropped=*/true, area);
    }
    outPlan.offscreenPasses.push_back(std::move(stripPass));

    OutputFramePlan outPass(arena.resource());
    describeOutput(outputId, *oh, outPass);
    outPass.backgroundColor = m_backgroundColor;
    outPass.renderDamagePx.add(fullPx);
    outPass.fbDamageClipsPx.add(fullPx);
    outPass.clearDamagePx.add(fullPx);
    outPass.needsBackgroundClear = true;
    outPass.transitionFromTargetId = stripTargetId;
    outPass.transitionToTargetId = belowTargetId;

    // 1. Blit stripTargetId as the opaque fallback because its RGB already composites columns over below.
    // AnimationPackController replaces this draw with FullscreenTransitionPass when a strip pack is ready.
    QuadDrawItem stripItem;
    stripItem.op = DrawOpKind::OffscreenTexture;
    stripItem.offscreenTargetId = stripTargetId;
    stripItem.dstPixels = fullPx;
    stripItem.opacity = 1.0f;
    stripItem.opaque = true;
    outPass.draws.push_back(stripItem);

    // 2. Sharp floating windows, TOP, OVERLAY, and software cursor on top.
    outPass.hasFloatingWindows = true;
    for (const ViewId vid : m_stackingOrder) {
        if (m_capturingWithoutPrivateViews && isViewBlockedFromScreencast(vid)) {
            continue;
        }
        const ViewHot* const vh = m_views.hot(vid);
        if (!vh || !vh->mapped || vh->minimized || !vh->floating || !vh->viewRootNode.isValid()) {
            continue;
        }
        if (!isViewOnWorkspace(vid, activeWorkspaceForOutput(outputId))) {
            continue;
        }
        if (vh->tabGroup.isValid()) {
            if (const TabGroupHot* const tgh = m_tabGroups.hot(vh->tabGroup); tgh && tgh->activeView != vid) {
                continue;
            }
        }
        // A window that starts to float stays where the strip showed it, until its client answers.
        const auto [x, y] = waitingShift(vid, outputId).value_or(std::array<std::int32_t, 2>{});
        if (x != 0 || y != 0) {
            outPass.stripShifts.push_back({.view = vid, .x = x, .y = y});
        }
        appendWindowDraws(*oh, oh->fractionalScale, *vh, x, y, childEntries, drawListsOf(outPass),
                          WindowPicture::MovingDesktop);
    }
    // The pass keeps its picture, which the blur behind a floating window reads.
    outPass.hasLiveBlur = std::ranges::any_of(outPass.draws, [](const QuadDrawItem& item) {
        return item.op == DrawOpKind::BlurBackdrop && !item.blur.optimizedStaticBackdrop;
    });
    if (const ViewHot* const target = m_views.hot(m_interactiveGrab.tabDropTarget)) {
        const auto [x, y] = target->floating ? std::array<std::int32_t, 2>{}
                                             : shiftOf(stripOf(placeOf(m_interactiveGrab.tabDropTarget)));
        appendTabDropTargetDraw(*oh, x, y, outPass.draws,
                                target->floating ? RectI{} : partOfColumn(m_interactiveGrab.tabDropTarget, *target));
    }
    auto topEntries = arena.makeVector<DrawListEntry>(m_scene.nodeCount());
    auto ovEntries = arena.makeVector<DrawListEntry>(m_scene.nodeCount());
    if (m_layerTop.isValid()) {
        m_scene.flatten(m_layerTop, oh->logicalGeometry, topEntries);
    }
    insertDesktopMenus(*oh, topEntries);
    if (m_layerOverlay.isValid()) {
        m_scene.flatten(m_layerOverlay, oh->logicalGeometry, ovEntries);
    }
    for (const DrawListEntry& e : topEntries) {
        if (m_capturingWithoutPrivateViews && isDrawEntryBlockedFromScreencast(e.view, e.surface, e.ghost)) {
            continue;
        }
        appendScreenEntry(*this, e, *oh, m_effectsConfig.analyticShadows, outPass);
    }
    for (const DrawListEntry& e : ovEntries) {
        if (m_capturingWithoutPrivateViews && isDrawEntryBlockedFromScreencast(e.view, e.surface, e.ghost)) {
            continue;
        }
        appendScreenEntry(*this, e, *oh, m_effectsConfig.analyticShadows, outPass);
    }

    appendSoftwareCursorDraw(outputId, *oh, outPass);
    outPlan.outputPasses.push_back(std::move(outPass));
}

// ── Smart dropdown scratchpads (workspace#106) ───────────────────────────────

std::string_view scratchpadScopeName(ScratchpadScope scope) noexcept
{
    switch (scope) {
    case ScratchpadScope::Global:
        return "global";
    case ScratchpadScope::Workspace:
        return "workspace";
    case ScratchpadScope::Project:
        return "project";
    }
    return "global";
}

bool parseScratchpadScope(std::string_view name, ScratchpadScope& outScope) noexcept
{
    auto trimWs = [](std::string_view sv) noexcept {
        while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
            sv.remove_prefix(1);
        }
        while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
            sv.remove_suffix(1);
        }
        return sv;
    };
    const std::string_view t = trimWs(name);
    if (t.empty()) {
        outScope = ScratchpadScope::Global;
        return true;
    }
    auto eq = [](std::string_view a, std::string_view b) noexcept {
        if (a.size() != b.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i) {
            const char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
            if (ca != b[i]) {
                return false;
            }
        }
        return true;
    };
    if (eq(t, "global")) {
        outScope = ScratchpadScope::Global;
        return true;
    }
    if (eq(t, "workspace")) {
        outScope = ScratchpadScope::Workspace;
        return true;
    }
    if (eq(t, "project")) {
        outScope = ScratchpadScope::Project;
        return true;
    }
    return false;
}

std::string Compositor::normalizeScratchpadName(std::string_view raw)
{
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t' || raw.front() == '\r' || raw.front() == '\n')) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t' || raw.back() == '\r' || raw.back() == '\n')) {
        raw.remove_suffix(1);
    }
    if (raw.empty() || raw.size() > ScratchpadEntry::kMaxNameLen || raw == "." || raw == "..") {
        return {};
    }
    std::string out;
    out.reserve(raw.size());
    for (const char ch : raw) {
        if (ch >= 'A' && ch <= 'Z') {
            out.push_back(static_cast<char>(ch - 'A' + 'a'));
        } else if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.') {
            out.push_back(ch);
        } else {
            return {};
        }
    }
    return out;
}

ScratchpadEntry* Compositor::resolveScratchpadMutable(std::string_view normalizedName) noexcept
{
    if (normalizedName.empty()) {
        return nullptr;
    }
    const OutputId activeOut = defaultWorkspaceOutput();
    const WorkspaceId activeWs = activeOut.isValid() ? activeWorkspaceForOutput(activeOut) : m_activeWorkspace;

    if (!m_activeProjectName.empty()) {
        for (ScratchpadEntry& e : m_scratchpads) {
            if (e.name == normalizedName && e.scope == ScratchpadScope::Project
                && e.projectName == m_activeProjectName) {
                return &e;
            }
        }
    }
    if (activeWs.isValid()) {
        for (ScratchpadEntry& e : m_scratchpads) {
            if (e.name == normalizedName && e.scope == ScratchpadScope::Workspace && e.boundWorkspace == activeWs) {
                return &e;
            }
        }
    }
    for (ScratchpadEntry& e : m_scratchpads) {
        if (e.name == normalizedName && e.scope == ScratchpadScope::Global) {
            return &e;
        }
    }
    return nullptr;
}

bool Compositor::isScratchpadActivelyShown(ViewId viewId) const noexcept
{
    if (!viewId.isValid()) {
        return false;
    }
    for (const ScratchpadEntry& e : m_scratchpads) {
        if (e.view == viewId && e.visible) {
            return true;
        }
    }
    return false;
}

RectI Compositor::computeScratchpadDropdownGeometry(const ScratchpadEntry& entry, OutputId outputId) const noexcept
{
    RectI area{0, 0, 1920, 1080};
    const OutputHot* oh = outputId.isValid() ? m_outputs.hot(outputId) : nullptr;
    if (!oh || !oh->enabled) {
        oh = nullptr;
        for (const OutputId oid : m_outputs.ids()) {
            if (const OutputHot* const cand = m_outputs.hot(oid); cand && cand->enabled) {
                oh = cand;
                break;
            }
        }
    }
    if (oh) {
        area = oh->workArea();
    }
    if (area.width <= 0 || area.height <= 0) {
        area = RectI{0, 0, 1920, 1080};
    }

    // Reserve SSD decoration insets so the frame (including title bar) stays inside usableArea.
    const ExclusiveInsets decInsets = viewDecorationInsets(entry.view);
    const std::int32_t insetW = decInsets.left + decInsets.right;
    const std::int32_t insetH = decInsets.top + decInsets.bottom;
    area.x += decInsets.left;
    area.y += decInsets.top;
    area.width = std::max<std::int32_t>(1, area.width - insetW);
    area.height = std::max<std::int32_t>(1, area.height - insetH);

    constexpr std::int32_t kTopMargin = 16;
    constexpr std::int32_t kMinW = 320;
    constexpr std::int32_t kMinH = 200;

    std::int32_t w = entry.savedGeometry.width > 0 ? entry.savedGeometry.width : (area.width * 7) / 10;
    std::int32_t h = entry.savedGeometry.height > 0 ? entry.savedGeometry.height : (area.height * 55) / 100;
    w = std::clamp(w, std::min(kMinW, area.width), area.width);
    h = std::clamp(h, std::min(kMinH, area.height), area.height);

    std::int32_t x = area.x + (area.width - w) / 2;
    std::int32_t y = area.y + std::min(kTopMargin, std::max<std::int32_t>(0, area.height - h));
    if (entry.savedGeometry.width > 0 && entry.savedGeometry.height > 0) {
        const std::int32_t maxX = area.x + std::max<std::int32_t>(0, area.width - w);
        const std::int32_t maxY = area.y + std::max<std::int32_t>(0, area.height - h);
        if (entry.savedGeometry.x >= area.x && entry.savedGeometry.x <= maxX && entry.savedGeometry.y >= area.y
            && entry.savedGeometry.y <= maxY) {
            x = entry.savedGeometry.x;
            y = entry.savedGeometry.y;
        }
    }
    return RectI{x, y, w, h};
}

bool Compositor::bindScratchpad(std::string_view name, ViewId viewId, ScratchpadScope scope,
                                std::string_view projectName)
{
    const std::string normName = normalizeScratchpadName(name);
    if (normName.empty()) {
        return false;
    }
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->mapped || isRuleShieldedView(viewId)) {
        return false;
    }

    std::string normProject;
    WorkspaceId boundWs;
    if (scope == ScratchpadScope::Project) {
        normProject = projectName.empty() ? m_activeProjectName : normalizeScratchpadName(projectName);
        if (normProject.empty()) {
            return false;
        }
    } else if (scope == ScratchpadScope::Workspace) {
        boundWs = vh->workspace.isValid() ? vh->workspace : activeWorkspaceForOutput(defaultWorkspaceOutput());
        if (!boundWs.isValid() || !m_workspaces.alive(boundWs)) {
            return false;
        }
    }

    // A view may only belong to one scratchpad entry at a time. Collect displaced names for hooks.
    std::vector<std::string> displacedNames;
    for (auto it = m_scratchpads.begin(); it != m_scratchpads.end();) {
        if (it->view == viewId) {
            const bool sameTuple = (it->name == normName && it->scope == scope && it->projectName == normProject
                                    && it->boundWorkspace == boundWs);
            if (!sameTuple) {
                displacedNames.push_back(it->name);
            }
            it = m_scratchpads.erase(it);
        } else {
            ++it;
        }
    }

    // Replace existing binding with identical (name, scope, scope-key).
    for (ScratchpadEntry& e : m_scratchpads) {
        if (e.name == normName && e.scope == scope && e.projectName == normProject && e.boundWorkspace == boundWs) {
            e.view = viewId;
            e.savedGeometry = vh->geometry;
            e.visible = !vh->minimized && isViewVisibleOnActiveWorkspace(viewId);
            const bool visibleNow = e.visible;
            if (m_placementObserver.onScratchpadsChanged) {
                m_placementObserver.onScratchpadsChanged(m_placementObserver.userData);
            }
            if (m_scriptingObserver.onScratchpadChanged && !m_shuttingDown) {
                for (const std::string& oldName : displacedNames) {
                    m_scriptingObserver.onScratchpadChanged(m_scriptingObserver.userData, oldName, false);
                }
                m_scriptingObserver.onScratchpadChanged(m_scriptingObserver.userData, normName, visibleNow);
            }
            return true;
        }
    }

    if (m_scratchpads.size() >= ScratchpadEntry::kMaxScratchpads) {
        return false;
    }

    ScratchpadEntry entry;
    entry.name = normName;
    entry.scope = scope;
    entry.projectName = std::move(normProject);
    entry.boundWorkspace = boundWs;
    entry.view = viewId;
    entry.savedGeometry = vh->geometry;
    entry.visible = !vh->minimized && isViewVisibleOnActiveWorkspace(viewId);
    const bool visibleNow = entry.visible;
    m_scratchpads.push_back(std::move(entry));

    if (m_placementObserver.onScratchpadsChanged) {
        m_placementObserver.onScratchpadsChanged(m_placementObserver.userData);
    }
    if (m_scriptingObserver.onScratchpadChanged && !m_shuttingDown) {
        for (const std::string& oldName : displacedNames) {
            m_scriptingObserver.onScratchpadChanged(m_scriptingObserver.userData, oldName, false);
        }
        m_scriptingObserver.onScratchpadChanged(m_scriptingObserver.userData, normName, visibleNow);
    }
    return true;
}

bool Compositor::unbindScratchpad(std::string_view name)
{
    const std::string normName = normalizeScratchpadName(name);
    if (normName.empty()) {
        return false;
    }
    ScratchpadEntry* const target = resolveScratchpadMutable(normName);
    if (!target) {
        return false;
    }
    const std::size_t idx = static_cast<std::size_t>(target - m_scratchpads.data());
    m_scratchpads.erase(m_scratchpads.begin() + static_cast<std::ptrdiff_t>(idx));
    if (m_placementObserver.onScratchpadsChanged) {
        m_placementObserver.onScratchpadsChanged(m_placementObserver.userData);
    }
    if (m_scriptingObserver.onScratchpadChanged && !m_shuttingDown) {
        m_scriptingObserver.onScratchpadChanged(m_scriptingObserver.userData, normName, false);
    }
    return true;
}

bool Compositor::unbindScratchpadsForView(ViewId viewId)
{
    if (!viewId.isValid() || m_scratchpads.empty()) {
        return false;
    }
    std::vector<std::string> removedNames;
    for (auto it = m_scratchpads.begin(); it != m_scratchpads.end();) {
        if (it->view == viewId) {
            removedNames.push_back(it->name);
            it = m_scratchpads.erase(it);
        } else {
            ++it;
        }
    }
    if (removedNames.empty()) {
        return false;
    }
    if (m_placementObserver.onScratchpadsChanged) {
        m_placementObserver.onScratchpadsChanged(m_placementObserver.userData);
    }
    if (m_scriptingObserver.onScratchpadChanged && !m_shuttingDown) {
        for (const std::string& spName : removedNames) {
            m_scriptingObserver.onScratchpadChanged(m_scriptingObserver.userData, spName, false);
        }
    }
    return true;
}

bool Compositor::showScratchpad(std::string_view name)
{
    if (m_sessionLocked) {
        return false;
    }
    const std::string normName = normalizeScratchpadName(name);
    if (normName.empty()) {
        return false;
    }
    ScratchpadEntry* entry = resolveScratchpadMutable(normName);
    if (!entry) {
        return false;
    }
    const ViewId viewId = entry->view;
    const ViewHot* vh = m_views.hot(viewId);
    if (!vh || !vh->mapped) {
        (void)unbindScratchpadsForView(viewId);
        return false;
    }

    const OutputId targetOut = defaultWorkspaceOutput();
    const WorkspaceId targetWs = targetOut.isValid() ? activeWorkspaceForOutput(targetOut) : m_activeWorkspace;
    const ScratchpadEntry entrySnapshot = *entry;

    // Mark visible before mutating view visibility/focus so active-tag filters do not suppress it.
    entry->visible = true;

    if (isViewFullscreen(viewId)) {
        (void)setViewFullscreen(viewId, false);
    }
    if (isViewMaximized(viewId)) {
        (void)setViewMaximized(viewId, false);
    }
    (void)setViewFloating(viewId, true);
    if (targetWs.isValid() && !isViewOnWorkspace(viewId, targetWs)) {
        (void)moveViewToWorkspace(viewId, targetWs);
    }
    if (targetOut.isValid() && m_outputs.alive(targetOut)) {
        if (ViewHot* const curVh = m_views.hot(viewId); curVh && curVh->output != targetOut) {
            curVh->output = targetOut;
        }
    }
    // Compute dropdown geometry after exiting fullscreen/maximized so SSD decoration insets are live.
    const RectI dropGeom = computeScratchpadDropdownGeometry(entrySnapshot, targetOut);
    (void)setViewGeometry(viewId, dropGeom, /*interactive=*/false, /*forceConfigure=*/true);
    if (const ViewHot* const afterGeom = m_views.hot(viewId); afterGeom && afterGeom->minimized) {
        (void)setViewMinimized(viewId, false);
    }
    if (const ViewHot* const afterUnmin = m_views.hot(viewId); afterUnmin && afterUnmin->tabGroup.isValid()) {
        if (const TabGroupHot* const tgh = m_tabGroups.hot(afterUnmin->tabGroup); tgh && tgh->activeView != viewId) {
            (void)activateTabInGroup(afterUnmin->tabGroup, viewId);
            if (const ViewHot* const afterTab = m_views.hot(viewId);
                afterTab && afterTab->mapped && afterTab->geometry != dropGeom) {
                (void)setViewGeometry(viewId, dropGeom, /*interactive=*/false, /*forceConfigure=*/true,
                                      /*skipAnimation=*/true);
            }
        }
    }
    if (const ViewHot* const liveVh = m_views.hot(viewId); !liveVh || !liveVh->mapped) {
        for (ScratchpadEntry& e : m_scratchpads) {
            if (e.view == viewId && e.name == normName) {
                e.visible = false;
                break;
            }
        }
        return false;
    }
    syncViewVisibility(viewId);
    raiseView(viewId);
    focusView(viewId);

    // Re-lookup in case observers mutated or unbound m_scratchpads.
    bool found = false;
    for (ScratchpadEntry& e : m_scratchpads) {
        if (e.view == viewId && e.name == normName) {
            e.visible = true;
            e.savedGeometry = dropGeom;
            found = true;
            break;
        }
    }
    if (!found) {
        return false;
    }
    if (m_placementObserver.onScratchpadsChanged) {
        m_placementObserver.onScratchpadsChanged(m_placementObserver.userData);
    }
    if (m_scriptingObserver.onScratchpadChanged && !m_shuttingDown) {
        m_scriptingObserver.onScratchpadChanged(m_scriptingObserver.userData, normName, true);
    }
    return true;
}

bool Compositor::hideScratchpad(std::string_view name)
{
    if (m_sessionLocked) {
        return false;
    }
    const std::string normName = normalizeScratchpadName(name);
    if (normName.empty()) {
        return false;
    }
    ScratchpadEntry* entry = resolveScratchpadMutable(normName);
    if (!entry) {
        return false;
    }
    const ViewId viewId = entry->view;
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->mapped) {
        (void)unbindScratchpadsForView(viewId);
        return false;
    }
    const bool changed = !vh->minimized || entry->visible;
    if (!vh->geometry.isEmpty()) {
        entry->savedGeometry = vh->geometry;
    }
    entry->visible = false;
    if (!vh->minimized) {
        (void)setViewMinimized(viewId, true);
    } else {
        syncViewVisibility(viewId);
    }

    bool found = false;
    for (ScratchpadEntry& e : m_scratchpads) {
        if (e.view == viewId && e.name == normName) {
            e.visible = false;
            found = true;
            break;
        }
    }
    if (!found) {
        return false;
    }
    if (changed) {
        if (m_placementObserver.onScratchpadsChanged) {
            m_placementObserver.onScratchpadsChanged(m_placementObserver.userData);
        }
        if (m_scriptingObserver.onScratchpadChanged && !m_shuttingDown) {
            m_scriptingObserver.onScratchpadChanged(m_scriptingObserver.userData, normName, false);
        }
    }
    return true;
}

bool Compositor::toggleScratchpad(std::string_view name)
{
    if (m_sessionLocked) {
        return false;
    }
    const std::string normName = normalizeScratchpadName(name);
    if (normName.empty()) {
        return false;
    }
    ScratchpadEntry* const entry = resolveScratchpadMutable(normName);
    if (!entry) {
        return false;
    }
    const ViewHot* const vh = m_views.hot(entry->view);
    if (!vh || !vh->mapped) {
        (void)unbindScratchpadsForView(entry->view);
        return false;
    }
    const bool currentlyShown = !vh->minimized && isViewVisibleOnActiveWorkspace(entry->view);
    return currentlyShown ? hideScratchpad(normName) : showScratchpad(normName);
}

std::string_view Compositor::scratchpadNameForView(ViewId viewId) const noexcept
{
    if (!viewId.isValid()) {
        return {};
    }
    for (const ScratchpadEntry& e : m_scratchpads) {
        if (e.view == viewId) {
            return e.name;
        }
    }
    return {};
}

void Compositor::setActiveProjectName(std::string_view projectName)
{
    const std::string next = projectName.empty() ? std::string{} : normalizeScratchpadName(projectName);
    if (!projectName.empty() && next.empty()) {
        return;
    }
    if (m_activeProjectSession != projectName) {
        m_activeProjectSession = projectName;
        notifyStateChanged(StatePart::ActiveProject);
    }
    if (m_activeProjectName == next) {
        return;
    }
    m_activeProjectName = next;
    if (m_placementObserver.onScratchpadsChanged) {
        m_placementObserver.onScratchpadsChanged(m_placementObserver.userData);
    }
}

} // namespace Phosphor
