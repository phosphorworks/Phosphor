// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/Compositor.h>

#include <wayland-server-protocol.h>

#include <algorithm>
#include <cmath>

namespace Phosphor {

namespace {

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

void appendDrawEntryScaled(const Compositor& compositor, const DrawListEntry& e, const RectI& outputBounds,
                           double effScale, bool analyticShadows, std::pmr::vector<QuadDrawItem>& outDraws) noexcept
{
    const double sx = static_cast<double>(e.globalGeometry.x - outputBounds.x) * effScale;
    const double sy = static_cast<double>(e.globalGeometry.y - outputBounds.y) * effScale;
    const double ex = static_cast<double>(e.globalGeometry.right64() - outputBounds.x) * effScale;
    const double ey = static_cast<double>(e.globalGeometry.bottom64() - outputBounds.y) * effScale;
    const RectI dstPx =
        RectI::fromEdges(static_cast<std::int64_t>(std::lround(sx)), static_cast<std::int64_t>(std::lround(sy)),
                         static_cast<std::int64_t>(std::lround(ex)), static_cast<std::int64_t>(std::lround(ey)));
    if (dstPx.isEmpty()) {
        return;
    }

    QuadDrawItem item;
    item.node = e.node;
    item.surface = e.surface;
    item.dstPixels = dstPx;
    item.srcUv = e.srcUv;
    item.opacity = e.opacity;
    item.analyticShadow = analyticShadows;
    for (std::size_t c = 0; c < 4; ++c) {
        item.cornerRadiiPx[c] = static_cast<std::uint16_t>(
            std::clamp<long>(std::lround(static_cast<double>(e.cornerRadii[c]) * effScale), 0, 65535));
    }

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

    if (e.kind == NodeKind::Rect) {
        item.op = DrawOpKind::SolidRect;
        item.colorRgba = e.colorRgba;
        item.opaque = (e.shadowSoftness <= 0.0f && e.cutoutGlobalGeometry.isEmpty() && e.opacity >= 0.999f
                       && e.colorRgba[3] >= 0.999f);
        outDraws.push_back(item);
    } else if (e.kind == NodeKind::Surface && e.surface.isValid()) {
        const SurfaceHot* const sh = compositor.surfaces().hot(e.surface);
        if (!sh || !sh->committed.mapped) {
            return;
        }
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
                item.srcUv = {
                    vu0 + e.srcUv[0] * vw,
                    vv0 + e.srcUv[1] * vh,
                    vu0 + e.srcUv[2] * vw,
                    vv0 + e.srcUv[3] * vh,
                };
            }
        }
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

} // namespace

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

    if (!m_effectsConfig.wobblyEnabled) {
        for (const WobblyMesh& mesh : m_wobblyMeshes) {
            damageGlobalRect(mesh.boundingBox());
        }
        m_wobblyMeshes.clear();
    }
    if (!m_effectsConfig.animationsEnabled) {
        for (const Transform2DState& tr : m_transform2Ds) {
            if (const ViewHot* const vh = m_views.hot(tr.view)) {
                m_scene.setOpacity(vh->viewRootNode, 1.0f);
            }
        }
        m_transform2Ds.clear();
        cancelAllLayoutCrossfades();
        if (m_workspaceStream.mode == WorkspaceStreamMode::SwitchSlide) {
            m_workspaceStream.mode =
                m_workspaceStream.overviewActive ? WorkspaceStreamMode::Overview : WorkspaceStreamMode::None;
            m_workspaceStream.progress = 1.0f;
        }
    }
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
    }
    damageAllOutputs();
}

bool Compositor::hasActiveEffects() const noexcept
{
    return !m_transform2Ds.empty() || !m_layoutCrossfades.empty() || !m_wobblyMeshes.empty()
        || m_workspaceStream.mode == WorkspaceStreamMode::SwitchSlide;
}

bool Compositor::advanceEffects(std::uint64_t nowNs)
{
    // 1. 2D view transformers (open / fade / scale, z = 1).
    for (auto it = m_transform2Ds.begin(); it != m_transform2Ds.end();) {
        const ViewHot* const vh = m_views.hot(it->view);
        if (!vh || !vh->viewRootNode.isValid()) {
            it = m_transform2Ds.erase(it);
            continue;
        }
        const bool running = it->step(nowNs);
        m_scene.setOpacity(vh->viewRootNode, it->curOpacity);
        if (!vh->geometry.isEmpty()) {
            damageGlobalRect(vh->geometry);
        }
        if (!vh->ssdBounds.isEmpty()) {
            damageGlobalRect(vh->ssdBounds);
        }
        if (!running) {
            m_scene.setOpacity(vh->viewRootNode, 1.0f);
            it = m_transform2Ds.erase(it);
        } else {
            ++it;
        }
    }

    // 2. Animated layout crossfades (stretched snapshot + fade, never during drag).
    for (auto it = m_layoutCrossfades.begin(); it != m_layoutCrossfades.end();) {
        ViewHot* const vh = m_views.hot(it->view);
        if (!vh || !vh->viewRootNode.isValid()) {
            if (it->snapshotTextureId != 0 && m_snapshotHooks.onReleaseSnapshot) {
                m_snapshotHooks.onReleaseSnapshot(m_snapshotHooks.userData, it->snapshotTextureId);
            }
            it = m_layoutCrossfades.erase(it);
            continue;
        }
        const RectI prevRect = it->interpolatedRect();
        const bool running = it->step(nowNs);
        const RectI curRect = it->interpolatedRect();
        damageGlobalRect(prevRect);
        damageGlobalRect(curRect);
        if (!vh->ssdBounds.isEmpty()) {
            damageGlobalRect(vh->ssdBounds);
        }

        if (running) {
            if (vh->snapshotNode.isValid() && it->snapshotTextureId != 0) {
                const RectI localSnap{curRect.x - vh->geometry.x, curRect.y - vh->geometry.y, curRect.width,
                                      curRect.height};
                m_scene.setGeometry(vh->snapshotNode, localSnap);
                m_scene.setOpacity(vh->snapshotNode, 1.0f - it->progress);
                m_scene.setEnabled(vh->snapshotNode, true);
            }
            if (vh->surface.isValid()) {
                if (const SurfaceHot* const sh = m_surfaces.hot(vh->surface)) {
                    m_scene.setOpacity(sh->containerNode, it->progress);
                }
            }
            ++it;
        } else {
            if (vh->snapshotNode.isValid()) {
                m_scene.setEnabled(vh->snapshotNode, false);
                m_scene.setExternalTextureId(vh->snapshotNode, 0);
            }
            if (vh->surface.isValid()) {
                if (const SurfaceHot* const sh = m_surfaces.hot(vh->surface)) {
                    m_scene.setOpacity(sh->containerNode, 1.0f);
                }
            }
            if (it->snapshotTextureId != 0 && m_snapshotHooks.onReleaseSnapshot) {
                m_snapshotHooks.onReleaseSnapshot(m_snapshotHooks.userData, it->snapshotTextureId);
            }
            it = m_layoutCrossfades.erase(it);
        }
    }

    // 3. Wobbly 4x4 spring-mass meshes (z = 500).
    for (auto it = m_wobblyMeshes.begin(); it != m_wobblyMeshes.end();) {
        if (!m_views.alive(it->view)) {
            it = m_wobblyMeshes.erase(it);
            continue;
        }
        const RectI oldBounds = it->boundingBox();
        const bool running = it->step(nowNs);
        const RectI newBounds = it->boundingBox();
        damageGlobalRect(oldBounds);
        damageGlobalRect(newBounds);
        if (!running) {
            it = m_wobblyMeshes.erase(it);
        } else {
            ++it;
        }
    }

    // 4. Workspace switch slide stream.
    if (m_workspaceStream.mode == WorkspaceStreamMode::SwitchSlide) {
        (void)m_workspaceStream.step(nowNs);
        damageAllOutputs();
    }

    return hasActiveEffects();
}

void Compositor::startViewTransform2D(ViewId viewId, float fromScaleX, float fromScaleY, float fromOpacity,
                                      std::uint32_t durationMs)
{
    if (!m_effectsConfig.animationsEnabled || durationMs == 0 || !m_views.alive(viewId)) {
        return;
    }
    m_transform2Ds.erase(std::remove_if(m_transform2Ds.begin(), m_transform2Ds.end(),
                                        [viewId](const Transform2DState& s) {
                                            return s.view == viewId;
                                        }),
                         m_transform2Ds.end());

    Transform2DState tr;
    tr.view = viewId;
    tr.fromScaleX = fromScaleX;
    tr.fromScaleY = fromScaleY;
    tr.toScaleX = 1.0f;
    tr.toScaleY = 1.0f;
    tr.fromOpacity = std::clamp(fromOpacity, 0.0f, 1.0f);
    tr.toOpacity = 1.0f;
    tr.curScaleX = tr.fromScaleX;
    tr.curScaleY = tr.fromScaleY;
    tr.curOpacity = tr.fromOpacity;
    tr.startTimeNs = currentMonotonicNs();
    tr.durationNs = static_cast<std::uint64_t>(durationMs) * 1'000'000ULL;
    tr.active = true;
    m_transform2Ds.push_back(tr);

    if (const ViewHot* const vh = m_views.hot(viewId)) {
        m_scene.setOpacity(vh->viewRootNode, tr.curOpacity);
    }
}

void Compositor::startLayoutCrossfadeIfEligible(ViewId viewId, const RectI& oldGeom, const RectI& newGeom)
{
    if (!m_effectsConfig.animationsEnabled || m_effectsConfig.layoutTransitionMs == 0) {
        return;
    }
    // Never run a stretched snapshot crossfade during an interactive drag (workspace#6 item 12).
    if (m_interactiveGrab.kind != InteractiveGrabKind::None && m_interactiveGrab.view == viewId) {
        return;
    }
    if (oldGeom.isEmpty() || newGeom.isEmpty() || oldGeom == newGeom) {
        return;
    }
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->mapped || vh->shaded || !vh->viewRootNode.isValid()) {
        return;
    }

    cancelLayoutCrossfade(viewId);

    std::uint64_t snapTexId = 0;
    if (m_snapshotHooks.onCaptureViewSnapshot) {
        snapTexId = m_snapshotHooks.onCaptureViewSnapshot(m_snapshotHooks.userData, viewId);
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
    m_scene.setExternalTextureId(vh->snapshotNode, snapTexId);
    m_scene.setGeometry(vh->snapshotNode,
                        RectI{oldGeom.x - newGeom.x, oldGeom.y - newGeom.y, oldGeom.width, oldGeom.height});
    m_scene.setOpacity(vh->snapshotNode, 1.0f);
    m_scene.setEnabled(vh->snapshotNode, true);

    LayoutCrossfadeState cf;
    cf.view = viewId;
    cf.fromRect = oldGeom;
    cf.toRect = newGeom;
    cf.snapshotTextureId = snapTexId;
    cf.startTimeNs = currentMonotonicNs();
    cf.durationNs = static_cast<std::uint64_t>(m_effectsConfig.layoutTransitionMs) * 1'000'000ULL;
    cf.progress = 0.0f;
    cf.active = true;
    m_layoutCrossfades.push_back(cf);
}

void Compositor::cancelLayoutCrossfade(ViewId viewId)
{
    for (auto it = m_layoutCrossfades.begin(); it != m_layoutCrossfades.end();) {
        if (it->view == viewId) {
            if (it->snapshotTextureId != 0 && m_snapshotHooks.onReleaseSnapshot) {
                m_snapshotHooks.onReleaseSnapshot(m_snapshotHooks.userData, it->snapshotTextureId);
            }
            if (const ViewHot* const vh = m_views.hot(viewId)) {
                if (vh->snapshotNode.isValid()) {
                    m_scene.setEnabled(vh->snapshotNode, false);
                    m_scene.setExternalTextureId(vh->snapshotNode, 0);
                }
                if (vh->surface.isValid()) {
                    if (const SurfaceHot* const sh = m_surfaces.hot(vh->surface)) {
                        m_scene.setOpacity(sh->containerNode, 1.0f);
                    }
                }
            }
            damageGlobalRect(it->interpolatedRect());
            it = m_layoutCrossfades.erase(it);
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
    if (!m_effectsConfig.wobblyEnabled) {
        return;
    }
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || vh->shaded || vh->geometry.isEmpty()) {
        return;
    }
    const std::uint64_t nowNs = currentMonotonicNs();
    for (WobblyMesh& mesh : m_wobblyMeshes) {
        if (mesh.view == viewId) {
            mesh.stiffness = m_effectsConfig.wobblyStiffness;
            mesh.drag = m_effectsConfig.wobblyDrag;
            mesh.beginGrab(vh->geometry, pointerX, pointerY, nowNs);
            return;
        }
    }
    WobblyMesh mesh;
    mesh.init(viewId, vh->geometry, m_effectsConfig.wobblyStiffness, m_effectsConfig.wobblyDrag);
    mesh.beginGrab(vh->geometry, pointerX, pointerY, nowNs);
    m_wobblyMeshes.push_back(mesh);
}

void Compositor::updateWobblyTargetIfActive(ViewId viewId, const RectI& newGeom)
{
    for (WobblyMesh& mesh : m_wobblyMeshes) {
        if (mesh.view == viewId) {
            const RectI oldBounds = mesh.boundingBox();
            mesh.updateTarget(newGeom);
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

const LayoutCrossfadeState* Compositor::activeLayoutCrossfadeForView(ViewId viewId) const noexcept
{
    for (const LayoutCrossfadeState& cf : m_layoutCrossfades) {
        if (cf.view == viewId && cf.active) {
            return &cf;
        }
    }
    return nullptr;
}

bool Compositor::viewHasNonOpaqueEffect(ViewId viewId) const noexcept
{
    if (!viewId.isValid()) {
        return false;
    }
    if (activeWobblyForView(viewId) != nullptr) {
        return true;
    }
    if (activeLayoutCrossfadeForView(viewId) != nullptr) {
        return true;
    }
    if (const Transform2DState* const tr = activeTransform2DForView(viewId)) {
        if (tr->curOpacity < 0.999f || std::abs(tr->curScaleX - 1.0f) > 1e-3f
            || std::abs(tr->curScaleY - 1.0f) > 1e-3f) {
            return true;
        }
    }
    return false;
}

void Compositor::clearViewEffects(ViewId viewId)
{
    cancelLayoutCrossfade(viewId);
    const std::size_t prevTr = m_transform2Ds.size();
    m_transform2Ds.erase(std::remove_if(m_transform2Ds.begin(), m_transform2Ds.end(),
                                        [viewId](const Transform2DState& tr) {
                                            return tr.view == viewId;
                                        }),
                         m_transform2Ds.end());
    if (m_transform2Ds.size() != prevTr) {
        if (const ViewHot* const vh = m_views.hot(viewId); vh && vh->viewRootNode.isValid()) {
            m_scene.setOpacity(vh->viewRootNode, 1.0f);
        }
    }
    m_wobblyMeshes.erase(std::remove_if(m_wobblyMeshes.begin(), m_wobblyMeshes.end(),
                                        [viewId](const WobblyMesh& m) {
                                            return m.view == viewId;
                                        }),
                         m_wobblyMeshes.end());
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

    const RectI oldGeom = vh->geometry;
    const RectI oldSsd = vh->ssdBounds;
    vh->shaded = shaded;
    if (shaded) {
        cancelLayoutCrossfade(viewId);
        m_wobblyMeshes.erase(std::remove_if(m_wobblyMeshes.begin(), m_wobblyMeshes.end(),
                                            [viewId](const WobblyMesh& m) {
                                                return m.view == viewId;
                                            }),
                             m_wobblyMeshes.end());
    }

    if (vh->surface.isValid()) {
        if (const SurfaceHot* const sh = m_surfaces.hot(vh->surface)) {
            const bool showContent = !shaded && sh->committed.mapped;
            m_scene.setEnabled(sh->containerNode, showContent);
            m_scene.setEnabled(sh->contentNode, showContent);
        }
        syncSurfaceBackgroundBlur(vh->surface);
        if (shaded) {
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
    if (m_effectsObserver.onTabGroupsChanged) {
        m_effectsObserver.onTabGroupsChanged(m_effectsObserver.userData);
    }
    return gid;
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

    const RectI groupGeom = gh->geometry;
    const WorkspaceId groupWs = gh->workspace;
    vh->tabGroup = groupId;
    if (groupWs.isValid() && m_workspaces.alive(groupWs) && vh->workspace != groupWs) {
        vh->workspace = groupWs;
    }
    if (!groupGeom.isEmpty() && vh->geometry != groupGeom) {
        (void)setViewGeometry(viewId, groupGeom, /*interactive=*/false, /*forceConfigure=*/true);
    }

    gh = m_tabGroups.hot(groupId);
    gc = m_tabGroups.cold(groupId);
    if (!gh || !gc) {
        return false;
    }
    gc->views.push_back(viewId);
    gh->tabCount = static_cast<std::uint32_t>(gc->views.size());

    // Keep the newly added tab inactive unless group had no active view.
    if (!gh->activeView.isValid()) {
        gh->activeView = viewId;
    }
    const std::vector<ViewId> members = gc->views;
    for (const ViewId member : members) {
        syncViewVisibility(member);
    }
    damageAllOutputs();
    if (m_effectsObserver.onTabGroupsChanged) {
        m_effectsObserver.onTabGroupsChanged(m_effectsObserver.userData);
    }
    return true;
}

bool Compositor::removeViewFromTabGroup(ViewId viewId)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->tabGroup.isValid()) {
        return false;
    }
    const TabGroupId gid = vh->tabGroup;
    vh->tabGroup = {};

    TabGroupHot* const gh = m_tabGroups.hot(gid);
    TabGroupCold* const gc = m_tabGroups.cold(gid);
    if (!gh || !gc) {
        syncViewVisibility(viewId);
        return true;
    }

    const RectI groupGeom = gh->geometry;
    gc->views.erase(std::remove(gc->views.begin(), gc->views.end(), viewId), gc->views.end());
    gh->tabCount = static_cast<std::uint32_t>(gc->views.size());

    if (gc->views.size() <= 1) {
        // Dissolve single-view or empty tab group cleanly.
        const std::vector<ViewId> remaining = gc->views;
        for (const ViewId rem : remaining) {
            if (ViewHot* const rvh = m_views.hot(rem)) {
                rvh->tabGroup = {};
            }
        }
        m_tabGroups.erase(gid);
        syncViewVisibility(viewId);
        for (const ViewId rem : remaining) {
            if (const ViewHot* const rvh = m_views.hot(rem);
                rvh && !groupGeom.isEmpty() && rvh->geometry != groupGeom) {
                (void)setViewGeometry(rem, groupGeom, /*interactive=*/false, /*forceConfigure=*/true);
            }
            syncViewVisibility(rem);
        }
    } else {
        const bool activeChanged = (gh->activeView == viewId);
        if (activeChanged) {
            gh->activeView = gc->views.front();
        }
        const ViewId newActive = gh->activeView;
        const std::vector<ViewId> members = gc->views;
        if (activeChanged && newActive.isValid()) {
            if (const ViewHot* const avh = m_views.hot(newActive);
                avh && !groupGeom.isEmpty() && avh->geometry != groupGeom) {
                (void)setViewGeometry(newActive, groupGeom, /*interactive=*/false, /*forceConfigure=*/true);
            }
        }
        syncViewVisibility(viewId);
        for (const ViewId member : members) {
            syncViewVisibility(member);
        }
        if (m_input.activeView() == viewId && newActive.isValid()) {
            focusView(newActive);
        }
    }

    damageAllOutputs();
    if (m_effectsObserver.onTabGroupsChanged) {
        m_effectsObserver.onTabGroupsChanged(m_effectsObserver.userData);
    }
    return true;
}

bool Compositor::activateTabInGroup(TabGroupId groupId, ViewId viewId)
{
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

    if (const ViewHot* const prevVh = m_views.hot(gh->activeView); prevVh && !prevVh->geometry.isEmpty()) {
        gh->geometry = prevVh->geometry;
    }
    gh->activeView = viewId;

    if (const ViewHot* const nextVh = m_views.hot(viewId);
        nextVh && !gh->geometry.isEmpty() && nextVh->geometry != gh->geometry) {
        (void)setViewGeometry(viewId, gh->geometry, /*interactive=*/false, /*forceConfigure=*/true);
    }
    for (const ViewId member : gc->views) {
        syncViewVisibility(member);
    }
    raiseView(viewId);
    focusView(viewId);
    damageAllOutputs();
    if (m_effectsObserver.onTabGroupsChanged) {
        m_effectsObserver.onTabGroupsChanged(m_effectsObserver.userData);
    }
    return true;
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

void Compositor::setWorkspaceOverview(bool active)
{
    if (active && m_sessionLocked) {
        return;
    }
    if (m_workspaceStream.overviewActive == active) {
        return;
    }
    if (active && m_interactiveGrab.kind != InteractiveGrabKind::None) {
        endInteractiveGrab(/*cancelled=*/true);
    }
    m_workspaceStream.overviewActive = active;
    m_workspaceStream.mode = active ? WorkspaceStreamMode::Overview : WorkspaceStreamMode::None;
    m_workspaceStream.progress = 1.0f;
    if (active) {
        m_wlSeat.setPointerFocus(SurfaceId{}, 0.0, 0.0);
    } else {
        updatePointerAfterGrabOrUnlock(0);
    }
    damageAllOutputs();
    if (m_effectsObserver.onOverviewChanged) {
        m_effectsObserver.onOverviewChanged(m_effectsObserver.userData, active);
    }
}

bool Compositor::handleOverviewClick(double globalX, double globalY)
{
    if (!m_workspaceStream.overviewActive) {
        return false;
    }
    std::vector<WorkspaceStreamTile> tiles;
    for (const OutputId oid : m_outputs.ids()) {
        const OutputHot* const oh = m_outputs.hot(oid);
        if (!oh || !oh->enabled) {
            continue;
        }
        if (!oh->logicalGeometry.contains(static_cast<std::int32_t>(std::floor(globalX)),
                                          static_cast<std::int32_t>(std::floor(globalY)))) {
            continue;
        }
        WorkspaceStreamState::computeOverviewLayout(m_workspaceOrder, m_activeWorkspace, oh->logicalGeometry, tiles);
        for (const WorkspaceStreamTile& tile : tiles) {
            if (tile.dstRect.contains(static_cast<std::int32_t>(std::floor(globalX)),
                                      static_cast<std::int32_t>(std::floor(globalY)))) {
                setWorkspaceOverview(false);
                (void)activateWorkspace(tile.workspace);
                return true;
            }
        }
    }
    return false;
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
            // Per ext-background-effect-v1, clip blur_region strictly to surface extents
            // (never fall back to full surface when the region is entirely out of bounds).
            return sc->committedRegions.blurRegion.extents().intersected(full);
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
        BlurParams bp;
        bp.strength = m_effectsConfig.blurStrength;
        bp.radiusPx = m_effectsConfig.blurRadiusPx;
        bp.noise = m_effectsConfig.blurNoise;
        bp.brightness = m_effectsConfig.blurBrightness;
        bp.contrast = m_effectsConfig.blurContrast;
        bp.saturation = m_effectsConfig.blurSaturation;
        bp.ignoreAlphaThreshold = 0.05f;
        // Panels on TOP/OVERLAY typically blur the static BACKGROUND+BOTTOM backdrop.
        bp.optimizedStaticBackdrop = true;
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

    const RectI blurLocal =
        (wantsBlur && !vh->shaded) ? computeBlurLocalRect(vh->geometry.width, vh->geometry.height) : RectI{};
    if (!wantsBlur || vh->shaded || blurLocal.isEmpty()) {
        disableBlurAndDamage(vh->blurNode);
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
    BlurParams bp;
    bp.strength = m_effectsConfig.blurStrength;
    bp.radiusPx = m_effectsConfig.blurRadiusPx;
    bp.noise = m_effectsConfig.blurNoise;
    bp.brightness = m_effectsConfig.blurBrightness;
    bp.contrast = m_effectsConfig.blurContrast;
    bp.saturation = m_effectsConfig.blurSaturation;
    bp.ignoreAlphaThreshold = 0.05f;
    // Tiled non-floating windows blur only BACKGROUND+BOTTOM (fast cached static backdrop);
    // floating windows use live backdrop blur with two-step blur damage.
    bp.optimizedStaticBackdrop = !vh->floating;
    m_scene.setSurface(vh->blurNode, surfaceId);
    m_scene.setGeometry(vh->blurNode, blurLocal);
    if (const NodeHot* const contentHot = m_scene.hot(sh->contentNode)) {
        m_scene.setCornerRadii(vh->blurNode, contentHot->cornerRadii);
    }
    m_scene.setBlurParams(vh->blurNode, bp);
    m_scene.setEnabled(vh->blurNode, true);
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
        blankPass.output = outputId;
        blankPass.pixelWidth = oh->pixelWidth;
        blankPass.pixelHeight = oh->pixelHeight;
        blankPass.scale = oh->fractionalScale;
        blankPass.transform = oh->transform;
        blankPass.backgroundColor = {0.0f, 0.0f, 0.0f, 1.0f};
        const RectI fullPx{0, 0, oh->pixelWidth, oh->pixelHeight};
        blankPass.renderDamagePx.add(fullPx);
        blankPass.fbDamageClipsPx.add(fullPx);
        blankPass.clearDamagePx.add(fullPx);
        blankPass.needsBackgroundClear = true;
        outPlan.outputPasses.push_back(std::move(blankPass));
        return;
    }

    std::vector<WorkspaceStreamTile> tiles;
    if (m_workspaceStream.mode == WorkspaceStreamMode::Overview) {
        WorkspaceStreamState::computeOverviewLayout(m_workspaceOrder, m_activeWorkspace, oh->logicalGeometry, tiles);
    } else if (m_workspaceStream.mode == WorkspaceStreamMode::SwitchSlide) {
        m_workspaceStream.computeSwitchSlideLayout(oh->logicalGeometry, tiles);
    }
    if (tiles.empty()) {
        return;
    }

    // Emit one offscreen pass per workspace tile scaled by tile.zoomScale (Wayfire render-scale rule).
    // Assign FramePlan-unique offscreenTargetId values so multi-output frames never collide.
    auto bgEntries = arena.makeVector<DrawListEntry>(m_scene.nodeCount());
    auto bottomEntries = arena.makeVector<DrawListEntry>(m_scene.nodeCount());
    if (m_layerBackground.isValid()) {
        m_scene.flatten(m_layerBackground, oh->logicalGeometry, bgEntries);
    }
    if (m_layerBottom.isValid()) {
        m_scene.flatten(m_layerBottom, oh->logicalGeometry, bottomEntries);
    }

    auto childEntries = arena.makeVector<DrawListEntry>(32);
    for (WorkspaceStreamTile& tile : tiles) {
        tile.offscreenTargetId = static_cast<std::uint32_t>(outPlan.offscreenPasses.size()) + 1u;
        const std::int32_t rtW =
            std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(oh->pixelWidth * tile.zoomScale)));
        const std::int32_t rtH =
            std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(oh->pixelHeight * tile.zoomScale)));
        const double effScale = oh->fractionalScale * static_cast<double>(tile.zoomScale);

        OffscreenPassPlan offPass(arena.resource());
        offPass.targetId = tile.offscreenTargetId;
        offPass.pixelWidth = rtW;
        offPass.pixelHeight = rtH;
        offPass.clearColor = m_backgroundColor;

        for (const DrawListEntry& e : bgEntries) {
            appendDrawEntryScaled(*this, e, oh->logicalGeometry, effScale, m_effectsConfig.analyticShadows,
                                  offPass.draws);
        }
        for (const DrawListEntry& e : bottomEntries) {
            appendDrawEntryScaled(*this, e, oh->logicalGeometry, effScale, m_effectsConfig.analyticShadows,
                                  offPass.draws);
        }

        // Render mapped views belonging to tile.workspace (or sticky views) in stacking order,
        // flattening each child of viewRootNode so child wl_subsurfaces, clips, and opacities stay intact
        // even while inactive workspaces' viewRootNodes are disabled.
        for (const ViewId vid : m_stackingOrder) {
            const ViewHot* const vh = m_views.hot(vid);
            if (!vh || !vh->mapped || vh->minimized || !vh->viewRootNode.isValid()) {
                continue;
            }
            if (!vh->sticky && vh->workspace != tile.workspace) {
                continue;
            }
            if (vh->tabGroup.isValid()) {
                if (const TabGroupHot* const tgh = m_tabGroups.hot(vh->tabGroup); tgh && tgh->activeView != vid) {
                    continue;
                }
            }
            const NodeHot* const rootHot = m_scene.hot(vh->viewRootNode);
            if (!rootHot) {
                continue;
            }
            const std::int32_t vx = rootHot->localGeometry.x;
            const std::int32_t vy = rootHot->localGeometry.y;
            const RectI localClip = oh->logicalGeometry.translated(-vx, -vy);
            NodeId child = rootHot->firstChild;
            while (child.isValid()) {
                const NodeHot* const ch = m_scene.hot(child);
                if (ch && ch->kind != NodeKind::Blur && ch->kind != NodeKind::Snapshot) {
                    m_scene.flatten(child, localClip, childEntries);
                    for (DrawListEntry& de : childEntries) {
                        de.globalGeometry = de.globalGeometry.translated(vx, vy);
                        if (!de.cutoutGlobalGeometry.isEmpty()) {
                            de.cutoutGlobalGeometry = de.cutoutGlobalGeometry.translated(vx, vy);
                        }
                        de.opacity *= rootHot->opacity;
                        appendDrawEntryScaled(*this, de, oh->logicalGeometry, effScale, m_effectsConfig.analyticShadows,
                                              offPass.draws);
                    }
                }
                child = ch ? ch->nextSibling : NodeId{};
            }
        }
        outPlan.offscreenPasses.push_back(std::move(offPass));
    }

    // Build final output pass compositing the workspace stream tiles.
    OutputFramePlan outPass(arena.resource());
    outPass.output = outputId;
    outPass.pixelWidth = oh->pixelWidth;
    outPass.pixelHeight = oh->pixelHeight;
    outPass.scale = oh->fractionalScale;
    outPass.transform = oh->transform;
    if (oh->powerOn) {
        outPass.accessibilityZoom = m_accessibility.zoomFactor;
        outPass.accessibilityCenterX = m_accessibility.centerX;
        outPass.accessibilityCenterY = m_accessibility.centerY;
        outPass.accessibilityInvertColors = m_accessibility.invertColors;
        outPass.accessibilityGrayscale = m_accessibility.grayscale;
    }
    outPass.backgroundColor = {0.03f, 0.04f, 0.07f, 1.0f};
    const RectI fullPx{0, 0, oh->pixelWidth, oh->pixelHeight};
    outPass.renderDamagePx.add(fullPx);
    outPass.fbDamageClipsPx.add(fullPx);
    outPass.clearDamagePx.add(fullPx);
    outPass.needsBackgroundClear = true;

    const bool isOverview = (m_workspaceStream.mode == WorkspaceStreamMode::Overview);
    for (const WorkspaceStreamTile& tile : tiles) {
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
        if (isOverview && tile.active) {
            const std::int32_t pad =
                std::max<std::int32_t>(2, static_cast<std::int32_t>(std::lround(3.0 * oh->fractionalScale)));
            QuadDrawItem border;
            border.op = DrawOpKind::SolidRect;
            border.dstPixels = RectI{tilePx.x - pad, tilePx.y - pad, tilePx.width + 2 * pad, tilePx.height + 2 * pad};
            border.cutoutPixels = tilePx;
            border.colorRgba = {0.48f, 0.64f, 0.97f, 1.0f};
            const auto r = static_cast<std::uint16_t>(std::lround(10.0 * oh->fractionalScale));
            border.cornerRadiiPx = {r, r, r, r};
            border.cutoutCornerRadiiPx = {r, r, r, r};
            border.opaque = false;
            outPass.draws.push_back(border);
        }

        QuadDrawItem tileItem;
        tileItem.op = DrawOpKind::OffscreenTexture;
        tileItem.offscreenTargetId = tile.offscreenTargetId;
        tileItem.dstPixels = tilePx;
        tileItem.srcUv = {0.0f, 0.0f, 1.0f, 1.0f};
        tileItem.opacity = 1.0f;
        tileItem.opaque = !isOverview;
        if (isOverview) {
            const auto r = static_cast<std::uint16_t>(std::lround(8.0 * oh->fractionalScale));
            tileItem.cornerRadiiPx = {r, r, r, r};
        }
        outPass.draws.push_back(tileItem);
    }

    // Emit software cursor on top of workspace streams when not using a hardware cursor plane.
    const bool hwCursor = !m_accessibility.hasPostPass() && m_backend && m_backend->usesHardwareCursor(outputId);
    if (!hwCursor && m_cursor.visible && m_cursor.width > 0 && m_cursor.height > 0) {
        const RectI cursorLogical{m_cursor.logicalX - m_cursor.hotspotX, m_cursor.logicalY - m_cursor.hotspotY,
                                  m_cursor.width, m_cursor.height};
        if (cursorLogical.intersects(oh->logicalGeometry)) {
            const double csx = static_cast<double>(cursorLogical.x - oh->logicalGeometry.x) * oh->fractionalScale;
            const double csy = static_cast<double>(cursorLogical.y - oh->logicalGeometry.y) * oh->fractionalScale;
            const double cex =
                static_cast<double>(cursorLogical.right64() - oh->logicalGeometry.x) * oh->fractionalScale;
            const double cey =
                static_cast<double>(cursorLogical.bottom64() - oh->logicalGeometry.y) * oh->fractionalScale;
            const RectI cursorPx = RectI::fromEdges(
                static_cast<std::int64_t>(std::lround(csx)), static_cast<std::int64_t>(std::lround(csy)),
                static_cast<std::int64_t>(std::lround(cex)), static_cast<std::int64_t>(std::lround(cey)));
            if (!cursorPx.isEmpty()) {
                QuadDrawItem cursorItem;
                cursorItem.dstPixels = cursorPx;
                cursorItem.opacity = 1.0f;
                cursorItem.opaque = false;
                if (m_cursor.surface.isValid()) {
                    if (const SurfaceHot* const csh = m_surfaces.hot(m_cursor.surface); csh && csh->committed.mapped) {
                        if (csh->committed.isSinglePixel) {
                            cursorItem.op = DrawOpKind::SolidRect;
                            cursorItem.colorRgba = csh->committed.singlePixelRgba;
                            cursorItem.opacity = csh->committed.alphaMultiplier;
                        } else {
                            cursorItem.op = DrawOpKind::TexturedSurface;
                            cursorItem.surface = m_cursor.surface;
                            cursorItem.buffer = csh->committed.buffer;
                            cursorItem.bufferTransform = csh->committed.bufferTransform;
                            cursorItem.opacity = csh->committed.alphaMultiplier;
                            if (csh->committed.isShm) {
                                cursorItem.formatFlags = shmFormatFlags(csh->committed.shmFormat);
                            } else if (csh->committed.isDmabuf) {
                                if (isDrmFormatOpaque(csh->committed.drmFormat)) {
                                    cursorItem.formatFlags = QuadFormatFlags::IgnoreAlpha;
                                }
                                if ((csh->committed.dmabufFlags & kDmabufFlagYInvert) != 0) {
                                    cursorItem.formatFlags = cursorItem.formatFlags | QuadFormatFlags::YInvert;
                                }
                            }
                        }
                    } else {
                        cursorItem.op = DrawOpKind::SolidRect;
                        cursorItem.colorRgba = m_cursor.fallbackColor;
                    }
                } else {
                    cursorItem.op = DrawOpKind::SolidRect;
                    cursorItem.colorRgba = m_cursor.fallbackColor;
                }
                outPass.draws.push_back(cursorItem);
            }
        }
    }

    outPlan.outputPasses.push_back(std::move(outPass));
}

} // namespace Phosphor
