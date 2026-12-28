// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/ExtImageCopyCapture.h>

#include <core/Compositor.h>

#include <wayland-server-protocol.h>

#ifdef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
#include "ext-image-capture-source-v1-server-protocol.h"
#include "ext-image-copy-capture-v1-server-protocol.h"
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <limits>
#include <unistd.h>

namespace Phosphor {

namespace {

[[nodiscard]] bool isSupportedCaptureShmFormat(std::uint32_t fmt) noexcept
{
    return fmt == WL_SHM_FORMAT_ARGB8888 || fmt == WL_SHM_FORMAT_XRGB8888;
}

[[nodiscard]] std::int64_t minPlane0BytesPerPixel(std::uint32_t drmFormat) noexcept
{
    switch (drmFormat) {
    case DRM_FORMAT_ABGR16161616F:
    case DRM_FORMAT_XBGR16161616F:
    case DRM_FORMAT_ARGB16161616F:
    case DRM_FORMAT_XRGB16161616F:
        return 8;
    case DRM_FORMAT_RGB565:
    case DRM_FORMAT_BGR565:
    case DRM_FORMAT_ARGB1555:
    case DRM_FORMAT_XRGB1555:
    case DRM_FORMAT_RGBA4444:
    case DRM_FORMAT_ARGB4444:
        return 2;
    default:
        return 4;
    }
}

[[nodiscard]] bool isTransformAxesSwapped(std::int32_t transform) noexcept
{
    return transform == WL_OUTPUT_TRANSFORM_90 || transform == WL_OUTPUT_TRANSFORM_270
        || transform == WL_OUTPUT_TRANSFORM_FLIPPED_90 || transform == WL_OUTPUT_TRANSFORM_FLIPPED_270;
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

void transformLogicalPointToPhysical(double lx, double ly, std::int32_t logicalPixelW, std::int32_t logicalPixelH,
                                     std::int32_t transform, std::int32_t& outX, std::int32_t& outY) noexcept
{
    double px = lx;
    double py = ly;
    switch (transform) {
    case WL_OUTPUT_TRANSFORM_90:
        px = ly;
        py = static_cast<double>(logicalPixelW) - lx;
        break;
    case WL_OUTPUT_TRANSFORM_180:
        px = static_cast<double>(logicalPixelW) - lx;
        py = static_cast<double>(logicalPixelH) - ly;
        break;
    case WL_OUTPUT_TRANSFORM_270:
        px = static_cast<double>(logicalPixelH) - ly;
        py = lx;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED:
        px = static_cast<double>(logicalPixelW) - lx;
        py = ly;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_90:
        px = ly;
        py = lx;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_180:
        px = lx;
        py = static_cast<double>(logicalPixelH) - ly;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_270:
        px = static_cast<double>(logicalPixelH) - ly;
        py = static_cast<double>(logicalPixelW) - lx;
        break;
    case WL_OUTPUT_TRANSFORM_NORMAL:
    default:
        break;
    }
    outX = static_cast<std::int32_t>(std::lround(px));
    outY = static_cast<std::int32_t>(std::lround(py));
}

void convertRgbaPremulToShmFormat(const std::uint8_t* srcRgba, std::uint8_t* dst, std::int32_t width,
                                  std::int32_t height, std::int32_t dstStride, std::uint32_t shmFormat) noexcept
{
    const std::size_t rowBytes = static_cast<std::size_t>(width) * 4u;
    for (std::int32_t y = 0; y < height; ++y) {
        const std::uint8_t* const sRow = srcRgba + static_cast<std::size_t>(y) * rowBytes;
        std::uint8_t* const dRow = dst + static_cast<std::size_t>(y) * static_cast<std::size_t>(dstStride);
        if (shmFormat == WL_SHM_FORMAT_ABGR8888) {
            std::memcpy(dRow, sRow, rowBytes);
        } else if (shmFormat == WL_SHM_FORMAT_XBGR8888) {
            for (std::int32_t x = 0; x < width; ++x) {
                dRow[x * 4 + 0] = sRow[x * 4 + 0];
                dRow[x * 4 + 1] = sRow[x * 4 + 1];
                dRow[x * 4 + 2] = sRow[x * 4 + 2];
                dRow[x * 4 + 3] = 0xFFu;
            }
        } else if (shmFormat == WL_SHM_FORMAT_ARGB8888) {
            for (std::int32_t x = 0; x < width; ++x) {
                dRow[x * 4 + 0] = sRow[x * 4 + 2];
                dRow[x * 4 + 1] = sRow[x * 4 + 1];
                dRow[x * 4 + 2] = sRow[x * 4 + 0];
                dRow[x * 4 + 3] = sRow[x * 4 + 3];
            }
        } else {
            // WL_SHM_FORMAT_XRGB8888
            for (std::int32_t x = 0; x < width; ++x) {
                dRow[x * 4 + 0] = sRow[x * 4 + 2];
                dRow[x * 4 + 1] = sRow[x * 4 + 1];
                dRow[x * 4 + 2] = sRow[x * 4 + 0];
                dRow[x * 4 + 3] = 0xFFu;
            }
        }
    }
}

struct ScopedOmitPrivateViews
{
    Compositor* comp = nullptr;
    bool prev = false;

    ScopedOmitPrivateViews(Compositor* c, bool enable) noexcept
        : comp(c)
        , prev(c ? c->isCapturingWithoutPrivateViews() : false)
    {
        if (comp && enable) {
            comp->setCapturingWithoutPrivateViews(true);
        }
    }

    ~ScopedOmitPrivateViews() noexcept
    {
        if (comp) {
            comp->setCapturingWithoutPrivateViews(prev);
        }
    }
};

[[nodiscard]] bool hasBlockedPrivacyTargetOnOutput(Compositor& comp, OutputId outputId, const OutputHot* oh,
                                                   bool streamActive)
{
    if (comp.isSessionLocked() || !comp.hasAnyScreencastPrivacyTargets() || !oh || oh->logicalGeometry.isEmpty()) {
        return false;
    }
    for (const ViewId vid : comp.views().ids()) {
        const ViewHot* const vh = comp.views().hot(vid);
        if (!vh || !vh->mapped || !comp.isViewBlockedFromScreencast(vid)) {
            continue;
        }
        if (streamActive || comp.isViewVisibleOnActiveWorkspace(vid) || comp.hasActiveMinimizeTransform(vid)) {
            return true;
        }
    }
    for (const PortalMirror& pm : comp.portalMirrors()) {
        if (pm.geometry.intersects(oh->logicalGeometry) && comp.isViewBlockedFromScreencast(pm.sourceView)) {
            return true;
        }
    }
    for (const GhostId gid : comp.ghosts().ids()) {
        const GhostHot* const gh = comp.ghosts().hot(gid);
        if (gh && gh->active && gh->blockedFromScreencast
            && (gh->output == outputId || gh->canvasRect.intersects(oh->logicalGeometry)
                || gh->frameRect.intersects(oh->logicalGeometry))) {
            return true;
        }
    }
    if (comp.hasBlockedTabSwitch()) {
        return true;
    }
    std::vector<RectI> tabSegments;
    for (const TabGroupId gid : comp.tabGroups().ids()) {
        const TabGroupCold* const gc = comp.tabGroups().cold(gid);
        if (!gc || gc->views.size() < 2) {
            continue;
        }
        bool groupHasPrivate = false;
        for (const ViewId tabVid : gc->views) {
            if (comp.isViewBlockedFromScreencast(tabVid)) {
                groupHasPrivate = true;
                break;
            }
        }
        if (!groupHasPrivate) {
            continue;
        }
        RectI barRect;
        if (comp.computeTabIndicatorLayout(gid, barRect, tabSegments) && barRect.intersects(oh->logicalGeometry)) {
            return true;
        }
    }
    return false;
}

void collectRedactedPhysicalRectsForOutput(Compositor& comp, const OutputHot& oh, std::int32_t bw, std::int32_t bh,
                                           std::vector<RectI>& outRects)
{
    outRects.clear();
    if (oh.logicalGeometry.isEmpty() || bw <= 0 || bh <= 0) {
        return;
    }
    const double scale = oh.fractionalScale > 0.0 ? oh.fractionalScale : 1.0;
    const bool swapped = isTransformAxesSwapped(oh.transform);
    const std::int32_t logicalPixelW = swapped ? bh : bw;
    const std::int32_t logicalPixelH = swapped ? bw : bh;

    auto addLogicalRect = [&](const RectI& rect) {
        if (rect.isEmpty() || !rect.intersects(oh.logicalGeometry)) {
            return;
        }
        const RectI clipped = rect.intersected(oh.logicalGeometry);
        const std::int32_t lx0 = std::clamp(
            static_cast<std::int32_t>(std::floor(static_cast<double>(clipped.x - oh.logicalGeometry.x) * scale)), 0,
            logicalPixelW);
        const std::int32_t ly0 = std::clamp(
            static_cast<std::int32_t>(std::floor(static_cast<double>(clipped.y - oh.logicalGeometry.y) * scale)), 0,
            logicalPixelH);
        const std::int32_t lx1 = std::clamp(
            static_cast<std::int32_t>(std::ceil(static_cast<double>(clipped.right64() - oh.logicalGeometry.x) * scale)),
            0, logicalPixelW);
        const std::int32_t ly1 =
            std::clamp(static_cast<std::int32_t>(
                           std::ceil(static_cast<double>(clipped.bottom64() - oh.logicalGeometry.y) * scale)),
                       0, logicalPixelH);
        const RectI phys = transformLogicalPixelsToPhysical(RectI::fromEdges(lx0, ly0, lx1, ly1), logicalPixelW,
                                                            logicalPixelH, oh.transform);
        const std::int32_t x0 = std::clamp(phys.x, 0, bw);
        const std::int32_t y0 = std::clamp(phys.y, 0, bh);
        const std::int32_t x1 = std::clamp(static_cast<std::int32_t>(phys.right64()), 0, bw);
        const std::int32_t y1 = std::clamp(static_cast<std::int32_t>(phys.bottom64()), 0, bh);
        if (x1 > x0 && y1 > y0) {
            outRects.push_back(RectI::fromEdges(x0, y0, x1, y1));
        }
    };

    const auto addCroppedRect = [&](const RectI& rect, const RectI& crop) {
        addLogicalRect(crop.isEmpty() ? rect : rect.intersected(crop));
    };

    for (const ViewId vid : comp.views().ids()) {
        const ViewHot* const vh = comp.views().hot(vid);
        if (!vh || !vh->mapped || !comp.isViewVisibleOnActiveWorkspace(vid) || !comp.isViewBlockedFromScreencast(vid)) {
            continue;
        }
        // The client draws past its frame (shadows), so redact everything it shows.
        addCroppedRect(comp.viewVisualBounds(vid, vh->geometry).united(comp.viewFrameGeometry(vid)),
                       comp.viewCrop(vid));
    }
    for (const PortalMirror& pm : comp.portalMirrors()) {
        if (comp.isViewBlockedFromScreencast(pm.sourceView)) {
            addLogicalRect(pm.geometry);
        }
    }
    for (const GhostId gid : comp.ghosts().ids()) {
        const GhostHot* const gh = comp.ghosts().hot(gid);
        if (gh && gh->active && gh->blockedFromScreencast) {
            addCroppedRect(!gh->canvasRect.isEmpty() ? gh->canvasRect : gh->frameRect,
                           comp.scene().cropOf(gh->sceneNode));
        }
    }
    auto isNodeEffectivelyEnabled = [&](NodeId node) noexcept -> bool {
        NodeId cur = node;
        for (int depth = 0; depth < 128 && cur.isValid(); ++depth) {
            const NodeHot* const nh = comp.scene().hot(cur);
            if (!nh || !hasNodeFlag(nh->flags, NodeFlags::Enabled)) {
                return false;
            }
            if (cur == comp.scene().root()) {
                return true;
            }
            cur = nh->parent;
        }
        return false;
    };
    {
        std::vector<RectI> tabSegments;
        for (const TabGroupId gid : comp.tabGroups().ids()) {
            const TabGroupCold* const gc = comp.tabGroups().cold(gid);
            if (!gc || gc->views.size() < 2) {
                continue;
            }
            bool groupHasPrivate = false;
            for (const ViewId tabVid : gc->views) {
                if (comp.isViewBlockedFromScreencast(tabVid)) {
                    groupHasPrivate = true;
                    break;
                }
            }
            if (!groupHasPrivate) {
                continue;
            }
            RectI barRect;
            if (comp.computeTabIndicatorLayout(gid, barRect, tabSegments)) {
                addCroppedRect(barRect, comp.viewCrop(comp.tabGroups().hot(gid)->activeView));
            }
        }
    }
    for (const SubsurfaceId subId : comp.subsurfaces().ids()) {
        const SubsurfaceHot* const subH = comp.subsurfaces().hot(subId);
        if (!subH || !subH->surface.isValid()) {
            continue;
        }
        const SurfaceHot* const sh = comp.surfaces().hot(subH->surface);
        if (!sh || !sh->committed.mapped || !isNodeEffectivelyEnabled(sh->contentNode)) {
            continue;
        }
        if (comp.isDrawEntryBlockedFromScreencast(ViewId{}, subH->surface)) {
            addCroppedRect(comp.scene().globalGeometry(sh->contentNode), comp.scene().cropOf(sh->contentNode));
        }
    }
    for (const XdgPopupId pid : comp.xdgPopups().ids()) {
        const XdgPopupHot* const ph = comp.xdgPopups().hot(pid);
        if (!ph) {
            continue;
        }
        const SurfaceHot* const sh = comp.surfaces().hot(ph->surface);
        if (!sh || !sh->committed.mapped || !isNodeEffectivelyEnabled(sh->contentNode)) {
            continue;
        }
        XdgSurfaceId ancXdg = ph->parentXdgSurface;
        bool blockedOwner = false;
        for (int depth = 0; depth < 8 && ancXdg.isValid(); ++depth) {
            const XdgSurfaceHot* const xsh = comp.xdgSurfaces().hot(ancXdg);
            if (!xsh) {
                break;
            }
            if (xsh->toplevel.isValid()) {
                if (const XdgToplevelHot* const tl = comp.xdgToplevels().hot(xsh->toplevel)) {
                    blockedOwner = comp.isViewBlockedFromScreencast(tl->view);
                }
                break;
            }
            if (xsh->popup.isValid()) {
                if (const XdgPopupHot* const pph = comp.xdgPopups().hot(xsh->popup)) {
                    ancXdg = pph->parentXdgSurface;
                    continue;
                }
            }
            break;
        }
        if (blockedOwner) {
            addLogicalRect(comp.scene().globalGeometry(sh->contentNode));
        }
    }
}

} // namespace

ExtImageCopyCaptureGlobal::~ExtImageCopyCaptureGlobal()
{
    destroy();
}

bool ExtImageCopyCaptureGlobal::init(Compositor& compositor, wl_display* display)
{
    const dev_t savedDevice = m_dmabufDevice;
    std::vector<DrmFormatModifier> savedFormats = std::move(m_dmabufFormats);
    destroy();
    m_compositor = &compositor;
    m_dmabufDevice = savedDevice;
    m_dmabufFormats = std::move(savedFormats);
#ifdef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
    if (!display) {
        return false;
    }
    m_outputSourceGlobal =
        wl_global_create(display, &ext_output_image_capture_source_manager_v1_interface, static_cast<int>(Version),
                         this, &ExtImageCopyCaptureGlobal::bindOutputSourceMgr);
    m_toplevelSourceGlobal =
        wl_global_create(display, &ext_foreign_toplevel_image_capture_source_manager_v1_interface,
                         static_cast<int>(Version), this, &ExtImageCopyCaptureGlobal::bindToplevelSourceMgr);
    m_captureMgrGlobal = wl_global_create(display, &ext_image_copy_capture_manager_v1_interface,
                                          static_cast<int>(Version), this, &ExtImageCopyCaptureGlobal::bindCaptureMgr);
    if (!m_outputSourceGlobal || !m_toplevelSourceGlobal || !m_captureMgrGlobal) {
        destroy();
        return false;
    }
    return true;
#else
    (void)display;
    return true;
#endif
}

void ExtImageCopyCaptureGlobal::clearBindings()
{
    for (auto& [res, f] : m_frames) {
        if (f) {
            detachFrameBuffer(*f);
        }
        wl_resource_set_user_data(res, nullptr);
    }
    m_frames.clear();
    for (auto& [res, _] : m_cursorSessions) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_cursorSessions.clear();
    for (auto& [res, _] : m_sessions) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_sessions.clear();
    for (auto& [res, _] : m_sources) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_sources.clear();
    m_pixelStaging.clear();
}

void ExtImageCopyCaptureGlobal::destroy()
{
    if (m_captureMgrGlobal) {
        wl_global_destroy(m_captureMgrGlobal);
        m_captureMgrGlobal = nullptr;
    }
    if (m_toplevelSourceGlobal) {
        wl_global_destroy(m_toplevelSourceGlobal);
        m_toplevelSourceGlobal = nullptr;
    }
    if (m_outputSourceGlobal) {
        wl_global_destroy(m_outputSourceGlobal);
        m_outputSourceGlobal = nullptr;
    }
    setObserver(nullptr, nullptr);
    clearBindings();
    m_dmabufDevice = 0;
    m_dmabufFormats.clear();
    m_redactionRectsScratch.clear();
    m_compositor = nullptr;
}

void ExtImageCopyCaptureGlobal::setDmabufConfig(dev_t deviceId, std::vector<DrmFormatModifier> formats)
{
    std::vector<DrmFormatModifier> uniqueFormats;
    if (deviceId != 0) {
        uniqueFormats.reserve(formats.size());
        for (const DrmFormatModifier& fm : formats) {
            if (fm.drmFormat == 0) {
                continue;
            }
            if (std::find(uniqueFormats.begin(), uniqueFormats.end(), fm) == uniqueFormats.end()) {
                uniqueFormats.push_back(fm);
            }
        }
    }
    const dev_t effectiveDevice = uniqueFormats.empty() ? 0 : deviceId;
    if (m_dmabufDevice == effectiveDevice && m_dmabufFormats == uniqueFormats) {
        return;
    }
    const bool deviceChanged = (m_dmabufDevice != effectiveDevice);
    m_dmabufDevice = effectiveDevice;
    m_dmabufFormats = std::move(uniqueFormats);

    for (auto& [res, s] : m_sessions) {
        if (!s || s->stopped || !s->resource || s->width <= 0 || s->height <= 0) {
            continue;
        }
        if (s->advertisedDmabuf || isDmabufSupportedForSession(s->kind)) {
            sendSessionConstraints(*s);
        }
    }
    failInvalidPendingDmabufFrames(deviceChanged);
}

void ExtImageCopyCaptureGlobal::onCaptureHooksChanged()
{
    for (auto& [res, s] : m_sessions) {
        if (!s || s->stopped || !s->resource || s->width <= 0 || s->height <= 0) {
            continue;
        }
        if (isDmabufSupportedForSession(s->kind) != s->advertisedDmabuf) {
            sendSessionConstraints(*s);
        }
    }
    failInvalidPendingDmabufFrames(/*deviceChanged=*/false);
}

void ExtImageCopyCaptureGlobal::failInvalidPendingDmabufFrames(bool deviceChanged)
{
#ifdef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
    for (auto& [res, f] : m_frames) {
        if (!f || !f->captured || f->finished || !f->session || f->session->stopped || !f->bufferRes
            || wl_shm_buffer_get(f->bufferRes) != nullptr) {
            continue;
        }
        BufferId bufId;
        const ClientDmabufDesc* desc = nullptr;
        if (deviceChanged || !validateDmabufCaptureBuffer(*f->session, f->bufferRes, bufId, desc)) {
            f->finished = true;
            detachFrameBuffer(*f);
            ext_image_copy_capture_frame_v1_send_failed(
                f->resource, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS);
        }
    }
#else
    (void)deviceChanged;
#endif
}

bool ExtImageCopyCaptureGlobal::isDmabufSupportedForSession(SourceKind kind) const noexcept
{
    if (!m_compositor || m_dmabufDevice == 0 || m_dmabufFormats.empty()) {
        return false;
    }
    const ImageCaptureHooks& hooks = m_compositor->imageCaptureHooks();
    switch (kind) {
    case SourceKind::Output:
        return hooks.captureOutputDmabuf != nullptr;
    case SourceKind::Toplevel:
        return hooks.captureViewDmabuf != nullptr;
    case SourceKind::Cursor:
        return hooks.captureCursorDmabuf != nullptr;
    }
    return false;
}

bool ExtImageCopyCaptureGlobal::isDmabufFormatAdvertised(std::uint32_t drmFormat, std::uint64_t modifier) const noexcept
{
    const DrmFormatModifier target{drmFormat, modifier};
    return std::find(m_dmabufFormats.begin(), m_dmabufFormats.end(), target) != m_dmabufFormats.end();
}

bool ExtImageCopyCaptureGlobal::validateDmabufCaptureBuffer(const CaptureSession& session, wl_resource* bufferRes,
                                                            BufferId& outBufId,
                                                            const ClientDmabufDesc*& outDesc) const noexcept
{
    outBufId = BufferId{};
    outDesc = nullptr;
    if (!m_compositor || !bufferRes || !isDmabufSupportedForSession(session.kind)) {
        return false;
    }
    const BufferId bufId = m_compositor->dmabuf().bufferIdFromResource(bufferRes);
    if (!bufId.isValid()) {
        return false;
    }
    const BufferHot* const bh = m_compositor->buffers().hot(bufId);
    const BufferCold* const bc = m_compositor->buffers().cold(bufId);
    if (!bh || !bc || !bh->isDmabuf) {
        return false;
    }
    const ClientDmabufDesc& desc = bc->dmabuf;
    if (desc.width <= 0 || desc.height <= 0 || desc.width != session.width || desc.height != session.height
        || desc.flags != 0 || desc.planeCount == 0 || desc.planeCount > 4) {
        return false;
    }
    if (!isDmabufFormatAdvertised(desc.drmFormat, desc.modifier)) {
        return false;
    }
    const bool isLinear =
        (desc.modifier == DRM_FORMAT_MOD_LINEAR || (desc.modifier == kDrmFormatModInvalid && desc.planeCount == 1));
    for (std::uint32_t i = 0; i < desc.planeCount; ++i) {
        const DmabufPlane& p = desc.planes[i];
        if (p.fd < 0 || p.stride == 0 || ::fcntl(p.fd, F_GETFD) < 0) {
            return false;
        }
        std::uint64_t requiredBytes = 0;
        if (isLinear && i == 0) {
            const std::int64_t minRowBytes =
                static_cast<std::int64_t>(desc.width) * minPlane0BytesPerPixel(desc.drmFormat);
            if (static_cast<std::int64_t>(p.stride) < minRowBytes) {
                return false;
            }
            const std::uint64_t planeBytes =
                static_cast<std::uint64_t>(p.stride) * static_cast<std::uint64_t>(desc.height);
            if (planeBytes > std::numeric_limits<std::uint64_t>::max() - static_cast<std::uint64_t>(p.offset)) {
                return false;
            }
            requiredBytes = static_cast<std::uint64_t>(p.offset) + planeBytes;
        } else {
            if (static_cast<std::uint64_t>(p.stride)
                > std::numeric_limits<std::uint64_t>::max() - static_cast<std::uint64_t>(p.offset)) {
                return false;
            }
            requiredBytes = static_cast<std::uint64_t>(p.offset) + static_cast<std::uint64_t>(p.stride);
        }
        const off_t fdSize = ::lseek(p.fd, 0, SEEK_END);
        if (fdSize >= 0) {
            (void)::lseek(p.fd, 0, SEEK_SET);
            if (static_cast<std::uint64_t>(fdSize) < requiredBytes) {
                return false;
            }
        }
    }
    outBufId = bufId;
    outDesc = &desc;
    return true;
}

void ExtImageCopyCaptureGlobal::detachFrameBuffer(CaptureFrame& frame) noexcept
{
    if (frame.bufferListenerLinked) {
        wl_list_remove(&frame.bufferDestroy.listener.link);
        frame.bufferListenerLinked = false;
    }
    frame.bufferRes = nullptr;
}

void ExtImageCopyCaptureGlobal::handleBufferDestroy(wl_listener* listener, void*)
{
    auto* const node = wl_container_of(listener, static_cast<BufferDestroyNode*>(nullptr), listener);
    wl_list_remove(&listener->link);
    wl_list_init(&listener->link);
    if (!node || !node->frame) {
        return;
    }
    node->frame->bufferListenerLinked = false;
    node->frame->bufferRes = nullptr;
}

bool ExtImageCopyCaptureGlobal::resolveSourceSize(SourceKind kind, OutputId output, ViewId view, std::int32_t& outW,
                                                  std::int32_t& outH) const noexcept
{
    outW = 0;
    outH = 0;
    if (!m_compositor) {
        return false;
    }
    if (kind == SourceKind::Output) {
        const OutputHot* const oh = m_compositor->outputs().hot(output);
        if (!oh || !oh->enabled || !oh->powerOn || oh->pixelWidth <= 0 || oh->pixelHeight <= 0) {
            return false;
        }
        outW = oh->pixelWidth;
        outH = oh->pixelHeight;
        return true;
    }
    if (kind == SourceKind::Toplevel) {
        const ViewHot* const vh = m_compositor->views().hot(view);
        if (!vh || !vh->mapped || !vh->surface.isValid()) {
            return false;
        }
        const SurfaceHot* const sh = m_compositor->surfaces().hot(vh->surface);
        if (!sh || !sh->committed.mapped) {
            return false;
        }
        const std::int32_t w = vh->geometry.width > 0 ? vh->geometry.width : sh->committed.surfaceWidth;
        const std::int32_t h = vh->geometry.height > 0 ? vh->geometry.height : sh->committed.surfaceHeight;
        if (w <= 0 || h <= 0) {
            return false;
        }
        outW = w;
        outH = h;
        return true;
    }
    // Cursor capture session dimensions.
    const SoftwareCursorState& cur = m_compositor->softwareCursor();
    outW = cur.width > 0 ? cur.width : 24;
    outH = cur.height > 0 ? cur.height : 24;
    return true;
}

void ExtImageCopyCaptureGlobal::sendSessionConstraints(CaptureSession& session)
{
#ifdef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
    if (!session.resource || session.stopped || session.width <= 0 || session.height <= 0) {
        return;
    }
    ext_image_copy_capture_session_v1_send_buffer_size(session.resource, static_cast<std::uint32_t>(session.width),
                                                       static_cast<std::uint32_t>(session.height));
    ext_image_copy_capture_session_v1_send_shm_format(session.resource, WL_SHM_FORMAT_ARGB8888);
    ext_image_copy_capture_session_v1_send_shm_format(session.resource, WL_SHM_FORMAT_XRGB8888);

    const bool advertiseDmabuf = isDmabufSupportedForSession(session.kind);
    bool sentDevice = false;
    if (advertiseDmabuf) {
        wl_array devArr;
        wl_array_init(&devArr);
        if (void* const ptr = wl_array_add(&devArr, sizeof(dev_t))) {
            std::memcpy(ptr, &m_dmabufDevice, sizeof(dev_t));
            ext_image_copy_capture_session_v1_send_dmabuf_device(session.resource, &devArr);
            sentDevice = true;
        }
        wl_array_release(&devArr);

        if (sentDevice) {
            std::vector<std::uint32_t> emittedFormats;
            emittedFormats.reserve(m_dmabufFormats.size());
            for (const DrmFormatModifier& fm : m_dmabufFormats) {
                if (std::find(emittedFormats.begin(), emittedFormats.end(), fm.drmFormat) != emittedFormats.end()) {
                    continue;
                }
                emittedFormats.push_back(fm.drmFormat);
                wl_array modArr;
                wl_array_init(&modArr);
                for (const DrmFormatModifier& entry : m_dmabufFormats) {
                    if (entry.drmFormat != fm.drmFormat) {
                        continue;
                    }
                    if (void* const ptr = wl_array_add(&modArr, sizeof(std::uint64_t))) {
                        std::memcpy(ptr, &entry.modifier, sizeof(std::uint64_t));
                    }
                }
                if (modArr.size > 0) {
                    ext_image_copy_capture_session_v1_send_dmabuf_format(session.resource, fm.drmFormat, &modArr);
                }
                wl_array_release(&modArr);
            }
        }
    }
    session.advertisedDmabuf = sentDevice;

    ext_image_copy_capture_session_v1_send_done(session.resource);
#else
    (void)session;
#endif
}

bool ExtImageCopyCaptureGlobal::isCapture(const CaptureSession& session) noexcept
{
    return session.resource && !session.stopped && session.kind != SourceKind::Cursor;
}

std::vector<ExtImageCopyCaptureGlobal::Capture> ExtImageCopyCaptureGlobal::captures() const
{
    std::vector<Capture> captures;
    for (const auto& [res, session] : m_sessions) {
        if (!session || !isCapture(*session)) {
            continue;
        }
        Capture capture;
        capture.id = session->id;
        capture.isWindow = session->kind == SourceKind::Toplevel;
        if (!capture.isWindow) {
            capture.output = session->output;
        } else if (const ViewHot* const view = m_compositor ? m_compositor->views().hot(session->view) : nullptr) {
            capture.output = view->output;
            capture.view = session->view;
        }
        wl_client_get_credentials(wl_resource_get_client(res), &capture.pid, nullptr, nullptr);
        captures.push_back(capture);
    }
    std::ranges::sort(captures, {}, &Capture::id);
    return captures;
}

std::size_t ExtImageCopyCaptureGlobal::captureCount() const noexcept
{
    return static_cast<std::size_t>(std::ranges::count_if(m_sessions, [](const auto& entry) {
        return entry.second && isCapture(*entry.second);
    }));
}

void ExtImageCopyCaptureGlobal::setObserver(void* userData, void (*onChanged)(void*)) noexcept
{
    m_observerData = userData;
    m_onChanged = onChanged;
}

void ExtImageCopyCaptureGlobal::notifyObserver()
{
    if (m_onChanged) {
        m_onChanged(m_observerData);
    }
}

void ExtImageCopyCaptureGlobal::stopSession(CaptureSession& session)
{
#ifdef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
    if (session.stopped) {
        return;
    }
    const bool wasCapture = isCapture(session);
    session.stopped = true;
    if (session.activeFrameRes) {
        if (const auto fit = m_frames.find(session.activeFrameRes);
            fit != m_frames.end() && fit->second && fit->second->captured && !fit->second->finished) {
            fit->second->finished = true;
            detachFrameBuffer(*fit->second);
            ext_image_copy_capture_frame_v1_send_failed(fit->second->resource,
                                                        EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED);
        }
    }
    if (session.resource) {
        ext_image_copy_capture_session_v1_send_stopped(session.resource);
    }
    if (wasCapture) {
        notifyObserver();
    }
#else
    session.stopped = true;
#endif
}

void ExtImageCopyCaptureGlobal::stopCursorSession(CursorSession& cursorSession)
{
#ifdef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
    if (cursorSession.stopped) {
        return;
    }
    cursorSession.stopped = true;
    if (cursorSession.entered && cursorSession.resource) {
        cursorSession.entered = false;
        ext_image_copy_capture_cursor_session_v1_send_leave(cursorSession.resource);
    }
    if (cursorSession.childSessionRes) {
        if (const auto sit = m_sessions.find(cursorSession.childSessionRes); sit != m_sessions.end() && sit->second) {
            stopSession(*sit->second);
        }
    }
#else
    cursorSession.stopped = true;
#endif
}

void ExtImageCopyCaptureGlobal::updateCursorSessionState(CursorSession& cs, bool forceNotify)
{
#ifdef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
    if (!m_compositor || cs.stopped || !cs.resource) {
        return;
    }
    RectI areaLogical;
    double scale = 1.0;
    std::int32_t transform = WL_OUTPUT_TRANSFORM_NORMAL;
    std::int32_t logicalPixelW = 0;
    std::int32_t logicalPixelH = 0;
    if (cs.sourceKind == SourceKind::Output) {
        const OutputHot* const oh = m_compositor->outputs().hot(cs.output);
        if (!oh || !oh->enabled || !oh->powerOn) {
            if (cs.entered) {
                cs.entered = false;
                ext_image_copy_capture_cursor_session_v1_send_leave(cs.resource);
            }
            return;
        }
        areaLogical = oh->logicalGeometry;
        scale = oh->fractionalScale;
        transform = oh->transform;
        const bool swapped = isTransformAxesSwapped(transform);
        logicalPixelW = swapped ? oh->pixelHeight : oh->pixelWidth;
        logicalPixelH = swapped ? oh->pixelWidth : oh->pixelHeight;
    } else if (cs.sourceKind == SourceKind::Toplevel) {
        if (m_compositor->isSessionLocked() || m_compositor->isViewBlockedFromScreencast(cs.view)) {
            if (cs.entered) {
                cs.entered = false;
                ext_image_copy_capture_cursor_session_v1_send_leave(cs.resource);
            }
            return;
        }
        const ViewHot* const vh = m_compositor->views().hot(cs.view);
        if (!vh || !vh->mapped) {
            if (cs.entered) {
                cs.entered = false;
                ext_image_copy_capture_cursor_session_v1_send_leave(cs.resource);
            }
            return;
        }
        areaLogical = vh->geometry;
        scale = 1.0;
        logicalPixelW = areaLogical.width;
        logicalPixelH = areaLogical.height;
    }

    const SoftwareCursorState& cur = m_compositor->softwareCursor();
    const RectI curRect{cur.logicalX - cur.hotspotX, cur.logicalY - cur.hotspotY, std::max(1, cur.width),
                        std::max(1, cur.height)};
    const bool inside = cur.visible && !areaLogical.isEmpty() && curRect.intersects(areaLogical);
    if (!inside) {
        if (cs.entered) {
            cs.entered = false;
            ext_image_copy_capture_cursor_session_v1_send_leave(cs.resource);
        }
        return;
    }

    const double logicalPxX = static_cast<double>(cur.logicalX - areaLogical.x) * scale;
    const double logicalPxY = static_cast<double>(cur.logicalY - areaLogical.y) * scale;
    std::int32_t relX = 0;
    std::int32_t relY = 0;
    transformLogicalPointToPhysical(logicalPxX, logicalPxY, logicalPixelW, logicalPixelH, transform, relX, relY);
    const std::int32_t hotX = static_cast<std::int32_t>(std::lround(cur.hotspotX * scale));
    const std::int32_t hotY = static_cast<std::int32_t>(std::lround(cur.hotspotY * scale));

    const bool justEntered = !cs.entered;
    if (justEntered) {
        cs.entered = true;
        ext_image_copy_capture_cursor_session_v1_send_enter(cs.resource);
    }
    if (justEntered || forceNotify || relX != cs.lastX || relY != cs.lastY) {
        cs.lastX = relX;
        cs.lastY = relY;
        ext_image_copy_capture_cursor_session_v1_send_position(cs.resource, relX, relY);
    }
    if (justEntered || forceNotify || hotX != cs.lastHotX || hotY != cs.lastHotY) {
        cs.lastHotX = hotX;
        cs.lastHotY = hotY;
        ext_image_copy_capture_cursor_session_v1_send_hotspot(cs.resource, hotX, hotY);
    }
#else
    (void)cs;
    (void)forceNotify;
#endif
}

void ExtImageCopyCaptureGlobal::onOutputUpdated(OutputId outputId)
{
    const OutputHot* const oh = m_compositor ? m_compositor->outputs().hot(outputId) : nullptr;
    const std::int32_t curTransform = oh ? oh->transform : WL_OUTPUT_TRANSFORM_NORMAL;
    for (auto& [res, s] : m_sessions) {
        if (!s || s->stopped || s->kind != SourceKind::Output || s->output != outputId) {
            continue;
        }
        std::int32_t newW = 0;
        std::int32_t newH = 0;
        if (!resolveSourceSize(SourceKind::Output, outputId, ViewId{}, newW, newH)) {
            continue;
        }
        if (newW != s->width || newH != s->height) {
            s->width = newW;
            s->height = newH;
            s->lastTransform = curTransform;
            s->firstFramePending = true;
            s->dirty = true;
            s->pendingDamage.clear();
            sendSessionConstraints(*s);
        } else if (curTransform != s->lastTransform) {
            s->lastTransform = curTransform;
            s->dirty = true;
            s->pendingDamage.add(RectI{0, 0, s->width, s->height});
        }
    }
    for (auto& [res, f] : m_frames) {
        if (!f || !f->session || f->session->resource || f->session->stopped || f->session->kind != SourceKind::Output
            || f->session->output != outputId) {
            continue;
        }
        std::int32_t newW = 0;
        std::int32_t newH = 0;
        if (!resolveSourceSize(SourceKind::Output, outputId, ViewId{}, newW, newH)) {
            continue;
        }
        if (newW != f->session->width || newH != f->session->height) {
            f->session->width = newW;
            f->session->height = newH;
            f->session->lastTransform = curTransform;
            f->session->firstFramePending = true;
            f->session->dirty = true;
            f->session->pendingDamage.clear();
        } else if (curTransform != f->session->lastTransform) {
            f->session->lastTransform = curTransform;
            f->session->dirty = true;
            f->session->pendingDamage.add(RectI{0, 0, f->session->width, f->session->height});
        }
    }
    for (auto& [res, cs] : m_cursorSessions) {
        if (cs && !cs->stopped && cs->sourceKind == SourceKind::Output && cs->output == outputId) {
            updateCursorSessionState(*cs, /*forceNotify=*/false);
        }
    }
}

void ExtImageCopyCaptureGlobal::stopSessionsForOutput(OutputId outputId)
{
    for (auto& [res, s] : m_sessions) {
        if (s && s->originSourceKind == SourceKind::Output && s->output == outputId) {
            stopSession(*s);
        }
    }
    // Also stop orphaned one-shot frames whose session resource was already destroyed by the client.
    for (auto& [res, f] : m_frames) {
        if (f && f->session && !f->session->stopped && f->session->originSourceKind == SourceKind::Output
            && f->session->output == outputId) {
            stopSession(*f->session);
        }
    }
    for (auto& [res, cs] : m_cursorSessions) {
        if (cs && cs->sourceKind == SourceKind::Output && cs->output == outputId) {
            stopCursorSession(*cs);
        }
    }
}

void ExtImageCopyCaptureGlobal::onOutputDisabled(OutputId outputId)
{
    // Stop active sessions without poisoning reusable ext_image_capture_source_v1 objects across DPMS/enable toggles.
    stopSessionsForOutput(outputId);
}

void ExtImageCopyCaptureGlobal::onOutputRemoved(OutputId outputId)
{
    for (auto& [res, src] : m_sources) {
        if (src && src->kind == SourceKind::Output && src->output == outputId) {
            src->stopped = true;
        }
    }
    stopSessionsForOutput(outputId);
}

void ExtImageCopyCaptureGlobal::onOutputDamaged(OutputId outputId, const RectI& logicalRect)
{
    if (!m_compositor || logicalRect.isEmpty()) {
        return;
    }
    const OutputHot* const oh = m_compositor->outputs().hot(outputId);
    if (!oh || !oh->enabled || !oh->powerOn) {
        return;
    }
    const RectI clipped = logicalRect.intersected(oh->logicalGeometry);
    if (clipped.isEmpty()) {
        return;
    }
    const double scale = oh->fractionalScale;
    const bool swapped = isTransformAxesSwapped(oh->transform);
    const std::int32_t logicalPixelW = swapped ? oh->pixelHeight : oh->pixelWidth;
    const std::int32_t logicalPixelH = swapped ? oh->pixelWidth : oh->pixelHeight;
    const std::int32_t px0 = std::clamp<std::int32_t>(
        static_cast<std::int32_t>(std::floor((clipped.x - oh->logicalGeometry.x) * scale)), 0, logicalPixelW);
    const std::int32_t py0 = std::clamp<std::int32_t>(
        static_cast<std::int32_t>(std::floor((clipped.y - oh->logicalGeometry.y) * scale)), 0, logicalPixelH);
    const std::int32_t px1 = std::clamp<std::int32_t>(
        static_cast<std::int32_t>(std::ceil((clipped.right64() - oh->logicalGeometry.x) * scale)), 0, logicalPixelW);
    const std::int32_t py1 = std::clamp<std::int32_t>(
        static_cast<std::int32_t>(std::ceil((clipped.bottom64() - oh->logicalGeometry.y) * scale)), 0, logicalPixelH);
    const RectI logicalDmgPx = RectI::fromEdges(px0, py0, px1, py1);
    const RectI dmgPx = transformLogicalPixelsToPhysical(logicalDmgPx, logicalPixelW, logicalPixelH, oh->transform);
    if (dmgPx.isEmpty()) {
        return;
    }

    for (auto& [res, s] : m_sessions) {
        if (s && !s->stopped && s->kind == SourceKind::Output && s->output == outputId) {
            s->dirty = true;
            s->pendingDamage.add(dmgPx);
        }
    }
    for (auto& [res, f] : m_frames) {
        if (f && f->session && !f->session->resource && !f->session->stopped && f->session->kind == SourceKind::Output
            && f->session->output == outputId) {
            f->session->dirty = true;
            f->session->pendingDamage.add(dmgPx);
        }
    }
}

void ExtImageCopyCaptureGlobal::onOutputPresented(OutputId outputId)
{
    for (auto& [res, s] : m_sessions) {
        if (s && !s->stopped && s->kind == SourceKind::Output && s->output == outputId) {
            s->dirty = true;
        }
    }
    for (auto& [res, f] : m_frames) {
        if (f && f->session && !f->session->resource && !f->session->stopped && f->session->kind == SourceKind::Output
            && f->session->output == outputId) {
            f->session->dirty = true;
        }
    }
}

void ExtImageCopyCaptureGlobal::onViewUpdated(ViewId viewId)
{
    for (auto& [res, s] : m_sessions) {
        if (!s || s->stopped || s->kind != SourceKind::Toplevel || s->view != viewId) {
            continue;
        }
        std::int32_t newW = 0;
        std::int32_t newH = 0;
        if (!resolveSourceSize(SourceKind::Toplevel, OutputId{}, viewId, newW, newH)) {
            continue;
        }
        if (newW != s->width || newH != s->height) {
            s->width = newW;
            s->height = newH;
            s->firstFramePending = true;
            s->dirty = true;
            s->pendingDamage.clear();
            sendSessionConstraints(*s);
        } else {
            s->dirty = true;
            s->pendingDamage.add(RectI{0, 0, s->width, s->height});
        }
    }
    for (auto& [res, f] : m_frames) {
        if (f && f->session && !f->session->resource && !f->session->stopped && f->session->kind == SourceKind::Toplevel
            && f->session->view == viewId) {
            std::int32_t newW = 0;
            std::int32_t newH = 0;
            if (resolveSourceSize(SourceKind::Toplevel, OutputId{}, viewId, newW, newH)) {
                f->session->width = newW;
                f->session->height = newH;
                f->session->dirty = true;
                f->session->pendingDamage.add(RectI{0, 0, newW, newH});
            }
        }
    }
}

void ExtImageCopyCaptureGlobal::onViewClosed(ViewId viewId)
{
    for (auto& [res, src] : m_sources) {
        if (src && src->kind == SourceKind::Toplevel && src->view == viewId) {
            src->stopped = true;
        }
    }
    for (auto& [res, s] : m_sessions) {
        if (s && s->originSourceKind == SourceKind::Toplevel && s->view == viewId) {
            stopSession(*s);
        }
    }
    for (auto& [res, f] : m_frames) {
        if (f && f->session && !f->session->stopped && f->session->originSourceKind == SourceKind::Toplevel
            && f->session->view == viewId) {
            stopSession(*f->session);
        }
    }
    for (auto& [res, cs] : m_cursorSessions) {
        if (cs && cs->sourceKind == SourceKind::Toplevel && cs->view == viewId) {
            stopCursorSession(*cs);
        }
    }
}

void ExtImageCopyCaptureGlobal::onCursorUpdated()
{
    for (auto& [res, cs] : m_cursorSessions) {
        if (cs && !cs->stopped) {
            updateCursorSessionState(*cs, /*forceNotify=*/false);
        }
    }
    std::int32_t cw = 0;
    std::int32_t ch = 0;
    if (!resolveSourceSize(SourceKind::Cursor, OutputId{}, ViewId{}, cw, ch)) {
        return;
    }
    for (auto& [res, s] : m_sessions) {
        if (!s || s->stopped) {
            continue;
        }
        if (s->kind == SourceKind::Cursor) {
            if (cw != s->width || ch != s->height) {
                s->width = cw;
                s->height = ch;
                s->firstFramePending = true;
                s->pendingDamage.clear();
                sendSessionConstraints(*s);
            }
            s->dirty = true;
            s->pendingDamage.add(RectI{0, 0, s->width, s->height});
        } else if (s->kind == SourceKind::Output && s->paintCursors) {
            s->dirty = true;
            s->pendingDamage.add(RectI{0, 0, s->width, s->height});
        }
    }
    for (auto& [res, f] : m_frames) {
        if (!f || !f->session || f->session->resource || f->session->stopped) {
            continue;
        }
        if (f->session->kind == SourceKind::Cursor) {
            if (cw != f->session->width || ch != f->session->height) {
                f->session->width = cw;
                f->session->height = ch;
                f->session->firstFramePending = true;
                f->session->pendingDamage.clear();
            }
            f->session->dirty = true;
            f->session->pendingDamage.add(RectI{0, 0, f->session->width, f->session->height});
        } else if (f->session->kind == SourceKind::Output && f->session->paintCursors) {
            f->session->dirty = true;
            f->session->pendingDamage.add(RectI{0, 0, f->session->width, f->session->height});
        }
    }
}

void ExtImageCopyCaptureGlobal::onSessionLockChanged(bool /*locked*/)
{
    for (auto& [res, cs] : m_cursorSessions) {
        if (cs && !cs->stopped) {
            updateCursorSessionState(*cs, /*forceNotify=*/false);
        }
    }
    bool anyToplevelDirty = false;
    for (auto& [res, s] : m_sessions) {
        if (s && !s->stopped && s->kind == SourceKind::Toplevel) {
            s->dirty = true;
            s->pendingDamage.add(RectI{0, 0, s->width, s->height});
            anyToplevelDirty = true;
        }
    }
    for (auto& [res, f] : m_frames) {
        if (f && f->session && !f->session->resource && !f->session->stopped
            && f->session->kind == SourceKind::Toplevel) {
            f->session->dirty = true;
            f->session->pendingDamage.add(RectI{0, 0, f->session->width, f->session->height});
            anyToplevelDirty = true;
        }
    }
    if (anyToplevelDirty && m_compositor && hasPendingCaptures()) {
        m_compositor->scheduleCaptureTick();
    }
}

void ExtImageCopyCaptureGlobal::onScreencastPolicyChanged()
{
    for (auto& [res, cs] : m_cursorSessions) {
        if (cs && !cs->stopped) {
            updateCursorSessionState(*cs, /*forceNotify=*/false);
        }
    }
    bool anyDirty = false;
    for (auto& [res, s] : m_sessions) {
        if (s && !s->stopped && (s->kind == SourceKind::Toplevel || s->kind == SourceKind::Output)) {
            s->dirty = true;
            s->pendingDamage.add(RectI{0, 0, s->width, s->height});
            anyDirty = true;
        }
    }
    for (auto& [res, f] : m_frames) {
        if (f && f->session && !f->session->resource && !f->session->stopped
            && (f->session->kind == SourceKind::Toplevel || f->session->kind == SourceKind::Output)) {
            f->session->dirty = true;
            f->session->pendingDamage.add(RectI{0, 0, f->session->width, f->session->height});
            anyDirty = true;
        }
    }
    if (anyDirty && m_compositor && hasPendingCaptures()) {
        m_compositor->scheduleCaptureTick();
    }
}

bool ExtImageCopyCaptureGlobal::hasPendingCaptures() const noexcept
{
    for (const auto& [res, f] : m_frames) {
        if (f && f->captured && !f->finished) {
            return true;
        }
    }
    return false;
}

void ExtImageCopyCaptureGlobal::fulfillPendingFrames(std::uint64_t presentTimeNs)
{
#ifdef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE
    if (!m_compositor || m_frames.empty()) {
        return;
    }
    std::vector<wl_resource*> pending;
    pending.reserve(m_frames.size());
    for (const auto& [res, f] : m_frames) {
        if (f && f->captured && !f->finished) {
            pending.push_back(res);
        }
    }
    if (pending.empty()) {
        return;
    }

    const ImageCaptureHooks& hooks = m_compositor->imageCaptureHooks();
    const std::uint64_t tvSec = presentTimeNs / 1'000'000'000ULL;
    const std::uint32_t tvSecHi = static_cast<std::uint32_t>(tvSec >> 32);
    const std::uint32_t tvSecLo = static_cast<std::uint32_t>(tvSec & 0xFFFFFFFFULL);
    const std::uint32_t tvNsec = static_cast<std::uint32_t>(presentTimeNs % 1'000'000'000ULL);

    for (wl_resource* frameRes : pending) {
        const auto fit = m_frames.find(frameRes);
        if (fit == m_frames.end() || !fit->second || fit->second->finished) {
            continue;
        }
        CaptureFrame& frame = *fit->second;
        if (!frame.session || frame.session->stopped) {
            frame.finished = true;
            detachFrameBuffer(frame);
            ext_image_copy_capture_frame_v1_send_failed(frameRes,
                                                        EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED);
            continue;
        }
        CaptureSession& session = *frame.session;
        if (!session.firstFramePending && !session.dirty) {
            continue;
        }
        if (!frame.bufferRes) {
            frame.finished = true;
            ext_image_copy_capture_frame_v1_send_failed(frameRes,
                                                        EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
            continue;
        }
        wl_shm_buffer* const shmBuf = wl_shm_buffer_get(frame.bufferRes);
        std::int32_t bw = 0;
        std::int32_t bh = 0;
        if (!shmBuf) {
            BufferId dmabufId;
            const ClientDmabufDesc* dmabufDesc = nullptr;
            if (!validateDmabufCaptureBuffer(session, frame.bufferRes, dmabufId, dmabufDesc)) {
                frame.finished = true;
                detachFrameBuffer(frame);
                ext_image_copy_capture_frame_v1_send_failed(
                    frameRes, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS);
                continue;
            }
            bw = dmabufDesc->width;
            bh = dmabufDesc->height;

            CaptureDmabufResult dmabufRes = CaptureDmabufResult::Failed;
            if (session.kind == SourceKind::Output) {
                if (hooks.captureOutputDmabuf) {
                    const OutputHot* const oh = m_compositor->outputs().hot(session.output);
                    const bool streamActive = m_compositor->isWorkspaceStreamActiveForOutput(session.output);
                    const bool anyBlockedPresent =
                        hasBlockedPrivacyTargetOnOutput(*m_compositor, session.output, oh, streamActive);
                    const PrivacyRedactionMode redactionMode = m_compositor->privacyRedactionMode();
                    const bool useOmitPass =
                        (anyBlockedPresent && !streamActive && redactionMode == PrivacyRedactionMode::Omit);

                    ImageCaptureDmabufRedaction redaction{};
                    if (anyBlockedPresent && oh && !oh->logicalGeometry.isEmpty() && !useOmitPass) {
                        const bool zoomedOrAnimated =
                            m_compositor->accessibilityState().zoomFactor > 1.0f || m_compositor->hasActiveEffects();
                        if (streamActive || zoomedOrAnimated) {
                            redaction.fullBlackout = true;
                        } else {
                            collectRedactedPhysicalRectsForOutput(*m_compositor, *oh, bw, bh, m_redactionRectsScratch);
                            redaction.blur = (redactionMode == PrivacyRedactionMode::Blur);
                            redaction.rects = m_redactionRectsScratch.data();
                            redaction.rectCount = m_redactionRectsScratch.size();
                        }
                    }

                    ScopedOmitPrivateViews omitGuard(m_compositor, useOmitPass);
                    dmabufRes = hooks.captureOutputDmabuf(hooks.userData, session.output, session.paintCursors,
                                                          dmabufId, *dmabufDesc, redaction);
                }
            } else if (session.kind == SourceKind::Toplevel) {
                if (hooks.captureViewDmabuf) {
                    ImageCaptureDmabufRedaction redaction{};
                    const RectI fullViewRect{0, 0, bw, bh};
                    if (m_compositor->isSessionLocked()) {
                        redaction.fullBlackout = true;
                    } else if (m_compositor->isViewBlockedFromScreencast(session.view)) {
                        if (m_compositor->privacyRedactionMode() == PrivacyRedactionMode::Blur) {
                            redaction.blur = true;
                            redaction.rects = &fullViewRect;
                            redaction.rectCount = 1;
                        } else {
                            redaction.fullBlackout = true;
                        }
                    }
                    dmabufRes = hooks.captureViewDmabuf(hooks.userData, session.view, dmabufId, *dmabufDesc, redaction);
                }
            } else if (session.kind == SourceKind::Cursor) {
                if (hooks.captureCursorDmabuf) {
                    dmabufRes = hooks.captureCursorDmabuf(hooks.userData, dmabufId, *dmabufDesc);
                }
            }

            if (dmabufRes != CaptureDmabufResult::Ok) {
                frame.finished = true;
                detachFrameBuffer(frame);
                const std::uint32_t reason = (dmabufRes == CaptureDmabufResult::BufferConstraints)
                    ? EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS
                    : EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN;
                ext_image_copy_capture_frame_v1_send_failed(frameRes, reason);
                continue;
            }
        } else {
            bw = wl_shm_buffer_get_width(shmBuf);
            bh = wl_shm_buffer_get_height(shmBuf);
            const std::int32_t bStride = wl_shm_buffer_get_stride(shmBuf);
            const std::uint32_t bFormat = wl_shm_buffer_get_format(shmBuf);
            if (bw != session.width || bh != session.height
                || static_cast<std::int64_t>(bStride) < static_cast<std::int64_t>(bw) * 4
                || !isSupportedCaptureShmFormat(bFormat)) {
                frame.finished = true;
                detachFrameBuffer(frame);
                ext_image_copy_capture_frame_v1_send_failed(
                    frameRes, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS);
                continue;
            }

            const std::size_t neededBytes = static_cast<std::size_t>(bw) * static_cast<std::size_t>(bh) * 4u;
            m_pixelStaging.assign(neededBytes, 0u);
            bool capturedOk = false;

            auto blurStagingRect = [&](std::int32_t rawX0, std::int32_t rawY0, std::int32_t rawX1, std::int32_t rawY1,
                                       std::int32_t radius, int passes) {
                const std::int32_t x0 = std::clamp(rawX0, 0, bw);
                const std::int32_t y0 = std::clamp(rawY0, 0, bh);
                const std::int32_t x1 = std::clamp(rawX1, 0, bw);
                const std::int32_t y1 = std::clamp(rawY1, 0, bh);
                const std::int32_t rw = x1 - x0;
                const std::int32_t rh = y1 - y0;
                if (rw <= 0 || rh <= 0 || radius <= 0 || passes <= 0) {
                    return;
                }
                if (rw == 1 && rh == 1) {
                    const std::size_t off =
                        (static_cast<std::size_t>(y0) * static_cast<std::size_t>(bw) + static_cast<std::size_t>(x0))
                        * 4u;
                    m_pixelStaging[off + 0u] = 0u;
                    m_pixelStaging[off + 1u] = 0u;
                    m_pixelStaging[off + 2u] = 0u;
                    return;
                }
                const std::int32_t effRx = (rw > 1) ? std::min(radius, rw - 1) : 0;
                const std::int32_t effRy = (rh > 1) ? std::min(radius, rh - 1) : 0;
                const std::size_t scratchBytes = static_cast<std::size_t>(rw) * static_cast<std::size_t>(rh) * 4u;
                if (m_blurScratch.size() < scratchBytes) {
                    m_blurScratch.resize(scratchBytes);
                }
                const std::size_t dstStride = static_cast<std::size_t>(bw) * 4u;
                const std::size_t scrStride = static_cast<std::size_t>(rw) * 4u;
                for (int pass = 0; pass < passes; ++pass) {
                    // O(1) sliding-window horizontal pass: m_pixelStaging -> m_blurScratch (4 premultiplied channels).
                    for (std::int32_t py = 0; py < rh; ++py) {
                        const std::uint8_t* const srcRow = m_pixelStaging.data()
                            + static_cast<std::size_t>(y0 + py) * dstStride + static_cast<std::size_t>(x0) * 4u;
                        std::uint8_t* const dstRow = m_blurScratch.data() + static_cast<std::size_t>(py) * scrStride;
                        if (effRx == 0) {
                            std::memcpy(dstRow, srcRow, scrStride);
                            continue;
                        }
                        std::uint32_t sumR = 0;
                        std::uint32_t sumG = 0;
                        std::uint32_t sumB = 0;
                        std::uint32_t sumA = 0;
                        const std::int32_t initEnd = std::min(rw - 1, effRx);
                        for (std::int32_t kx = 0; kx <= initEnd; ++kx) {
                            const std::size_t off = static_cast<std::size_t>(kx) * 4u;
                            sumR += srcRow[off + 0u];
                            sumG += srcRow[off + 1u];
                            sumB += srcRow[off + 2u];
                            sumA += srcRow[off + 3u];
                        }
                        for (std::int32_t px = 0; px < rw; ++px) {
                            if (px > 0) {
                                const std::int32_t addX = px + effRx;
                                if (addX < rw) {
                                    const std::size_t off = static_cast<std::size_t>(addX) * 4u;
                                    sumR += srcRow[off + 0u];
                                    sumG += srcRow[off + 1u];
                                    sumB += srcRow[off + 2u];
                                    sumA += srcRow[off + 3u];
                                }
                                const std::int32_t remX = px - effRx - 1;
                                if (remX >= 0) {
                                    const std::size_t off = static_cast<std::size_t>(remX) * 4u;
                                    sumR -= srcRow[off + 0u];
                                    sumG -= srcRow[off + 1u];
                                    sumB -= srcRow[off + 2u];
                                    sumA -= srcRow[off + 3u];
                                }
                            }
                            const std::int32_t sx0 = std::max<std::int32_t>(0, px - effRx);
                            const std::int32_t sx1 = std::min<std::int32_t>(rw - 1, px + effRx);
                            const std::uint32_t count = static_cast<std::uint32_t>(sx1 - sx0 + 1);
                            const std::size_t dOff = static_cast<std::size_t>(px) * 4u;
                            dstRow[dOff + 0u] = static_cast<std::uint8_t>(sumR / count);
                            dstRow[dOff + 1u] = static_cast<std::uint8_t>(sumG / count);
                            dstRow[dOff + 2u] = static_cast<std::uint8_t>(sumB / count);
                            dstRow[dOff + 3u] = static_cast<std::uint8_t>(sumA / count);
                        }
                    }
                    // O(1) sliding-window vertical pass: m_blurScratch -> m_pixelStaging (4 premultiplied channels).
                    if (effRy == 0) {
                        for (std::int32_t py = 0; py < rh; ++py) {
                            const std::uint8_t* const srcRow =
                                m_blurScratch.data() + static_cast<std::size_t>(py) * scrStride;
                            std::uint8_t* const dstRow = m_pixelStaging.data()
                                + static_cast<std::size_t>(y0 + py) * dstStride + static_cast<std::size_t>(x0) * 4u;
                            std::memcpy(dstRow, srcRow, scrStride);
                        }
                        continue;
                    }
                    for (std::int32_t px = 0; px < rw; ++px) {
                        std::uint32_t sumR = 0;
                        std::uint32_t sumG = 0;
                        std::uint32_t sumB = 0;
                        std::uint32_t sumA = 0;
                        const std::int32_t initEnd = std::min(rh - 1, effRy);
                        for (std::int32_t ky = 0; ky <= initEnd; ++ky) {
                            const std::size_t off =
                                static_cast<std::size_t>(ky) * scrStride + static_cast<std::size_t>(px) * 4u;
                            sumR += m_blurScratch[off + 0u];
                            sumG += m_blurScratch[off + 1u];
                            sumB += m_blurScratch[off + 2u];
                            sumA += m_blurScratch[off + 3u];
                        }
                        for (std::int32_t py = 0; py < rh; ++py) {
                            if (py > 0) {
                                const std::int32_t addY = py + effRy;
                                if (addY < rh) {
                                    const std::size_t off =
                                        static_cast<std::size_t>(addY) * scrStride + static_cast<std::size_t>(px) * 4u;
                                    sumR += m_blurScratch[off + 0u];
                                    sumG += m_blurScratch[off + 1u];
                                    sumB += m_blurScratch[off + 2u];
                                    sumA += m_blurScratch[off + 3u];
                                }
                                const std::int32_t remY = py - effRy - 1;
                                if (remY >= 0) {
                                    const std::size_t off =
                                        static_cast<std::size_t>(remY) * scrStride + static_cast<std::size_t>(px) * 4u;
                                    sumR -= m_blurScratch[off + 0u];
                                    sumG -= m_blurScratch[off + 1u];
                                    sumB -= m_blurScratch[off + 2u];
                                    sumA -= m_blurScratch[off + 3u];
                                }
                            }
                            const std::int32_t sy0 = std::max<std::int32_t>(0, py - effRy);
                            const std::int32_t sy1 = std::min<std::int32_t>(rh - 1, py + effRy);
                            const std::uint32_t count = static_cast<std::uint32_t>(sy1 - sy0 + 1);
                            const std::size_t dOff =
                                static_cast<std::size_t>(y0 + py) * dstStride + static_cast<std::size_t>(x0 + px) * 4u;
                            m_pixelStaging[dOff + 0u] = static_cast<std::uint8_t>(sumR / count);
                            m_pixelStaging[dOff + 1u] = static_cast<std::uint8_t>(sumG / count);
                            m_pixelStaging[dOff + 2u] = static_cast<std::uint8_t>(sumB / count);
                            m_pixelStaging[dOff + 3u] = static_cast<std::uint8_t>(sumA / count);
                        }
                    }
                }
            };

            if (session.kind == SourceKind::Output) {
                if (hooks.captureOutputRgba) {
                    const OutputHot* const oh = m_compositor->outputs().hot(session.output);
                    const bool streamActive = m_compositor->isWorkspaceStreamActiveForOutput(session.output);
                    const bool anyBlockedPresent =
                        hasBlockedPrivacyTargetOnOutput(*m_compositor, session.output, oh, streamActive);
                    const PrivacyRedactionMode redactionMode = m_compositor->privacyRedactionMode();
                    const bool useOmitPass =
                        (anyBlockedPresent && !streamActive && redactionMode == PrivacyRedactionMode::Omit);
                    {
                        ScopedOmitPrivateViews omitGuard(m_compositor, useOmitPass);
                        capturedOk = hooks.captureOutputRgba(hooks.userData, session.output, session.paintCursors,
                                                             m_pixelStaging.data(), bw, bh, bw * 4);
                    }

                    if (capturedOk && anyBlockedPresent && oh && !oh->logicalGeometry.isEmpty() && !useOmitPass) {
                        const bool zoomedOrAnimated =
                            m_compositor->accessibilityState().zoomFactor > 1.0f || m_compositor->hasActiveEffects();
                        if (streamActive || zoomedOrAnimated) {
                            std::fill(m_pixelStaging.begin(), m_pixelStaging.end(), std::uint8_t{0});
                            for (std::size_t i = 3; i < neededBytes; i += 4) {
                                m_pixelStaging[i] = 0xFFu;
                            }
                        } else {
                            collectRedactedPhysicalRectsForOutput(*m_compositor, *oh, bw, bh, m_redactionRectsScratch);
                            for (const RectI& phys : m_redactionRectsScratch) {
                                const std::int32_t x0 = phys.x;
                                const std::int32_t y0 = phys.y;
                                const std::int32_t x1 = static_cast<std::int32_t>(phys.right64());
                                const std::int32_t y1 = static_cast<std::int32_t>(phys.bottom64());
                                if (redactionMode == PrivacyRedactionMode::Blur) {
                                    blurStagingRect(x0, y0, x1, y1, /*radius=*/12, /*passes=*/2);
                                } else {
                                    for (std::int32_t py = y0; py < y1; ++py) {
                                        std::uint8_t* const row = m_pixelStaging.data()
                                            + static_cast<std::size_t>(py) * static_cast<std::size_t>(bw) * 4u;
                                        for (std::int32_t px = x0; px < x1; ++px) {
                                            row[static_cast<std::size_t>(px) * 4u + 0u] = 0u;
                                            row[static_cast<std::size_t>(px) * 4u + 1u] = 0u;
                                            row[static_cast<std::size_t>(px) * 4u + 2u] = 0u;
                                            row[static_cast<std::size_t>(px) * 4u + 3u] = 0xFFu;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            } else if (session.kind == SourceKind::Toplevel) {
                if (m_compositor->isSessionLocked()) {
                    std::fill(m_pixelStaging.begin(), m_pixelStaging.end(), std::uint8_t{0});
                    for (std::size_t i = 3; i < neededBytes; i += 4) {
                        m_pixelStaging[i] = 0xFFu;
                    }
                    capturedOk = true;
                } else if (m_compositor->isViewBlockedFromScreencast(session.view)) {
                    if (m_compositor->privacyRedactionMode() == PrivacyRedactionMode::Blur && hooks.captureViewRgba
                        && hooks.captureViewRgba(hooks.userData, session.view, m_pixelStaging.data(), bw, bh, bw * 4)) {
                        blurStagingRect(0, 0, bw, bh, /*radius=*/20, /*passes=*/3);
                        capturedOk = true;
                    } else {
                        std::fill(m_pixelStaging.begin(), m_pixelStaging.end(), std::uint8_t{0});
                        for (std::size_t i = 3; i < neededBytes; i += 4) {
                            m_pixelStaging[i] = 0xFFu;
                        }
                        capturedOk = true;
                    }
                } else if (hooks.captureViewRgba) {
                    capturedOk =
                        hooks.captureViewRgba(hooks.userData, session.view, m_pixelStaging.data(), bw, bh, bw * 4);
                }
            } else if (session.kind == SourceKind::Cursor) {
                if (hooks.captureCursorRgba) {
                    capturedOk = hooks.captureCursorRgba(hooks.userData, m_pixelStaging.data(), bw, bh, bw * 4);
                } else {
                    const SoftwareCursorState& cur = m_compositor->softwareCursor();
                    if (!cur.surface.isValid() && cur.shape != 0) {
                        const double scale =
                            (cur.width > 0) ? (static_cast<double>(bw) / static_cast<double>(cur.width)) : 1.0;
                        const CursorBitmap& bmp = m_compositor->resolveCursorSprite(cur.shape, scale);
                        if (bmp.isValid()) {
                            copyOrScaleRgbaPremul(bmp.rgbaPixels.data(), bmp.width, bmp.height, m_pixelStaging.data(),
                                                  bw, bh, bw * 4);
                            capturedOk = true;
                        }
                    }
                    if (!capturedOk) {
                        // Fallback cursor swatch when renderer hooks are not attached.
                        const auto& col = cur.fallbackColor;
                        const auto r = static_cast<std::uint8_t>(std::clamp(col[0], 0.0f, 1.0f) * 255.0f);
                        const auto g = static_cast<std::uint8_t>(std::clamp(col[1], 0.0f, 1.0f) * 255.0f);
                        const auto b = static_cast<std::uint8_t>(std::clamp(col[2], 0.0f, 1.0f) * 255.0f);
                        const auto a = static_cast<std::uint8_t>(std::clamp(col[3], 0.0f, 1.0f) * 255.0f);
                        for (std::size_t i = 0; i < neededBytes; i += 4) {
                            m_pixelStaging[i + 0] = r;
                            m_pixelStaging[i + 1] = g;
                            m_pixelStaging[i + 2] = b;
                            m_pixelStaging[i + 3] = a;
                        }
                        capturedOk = true;
                    }
                }
            }

            if (!capturedOk) {
                frame.finished = true;
                detachFrameBuffer(frame);
                ext_image_copy_capture_frame_v1_send_failed(frameRes,
                                                            EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
                continue;
            }

            wl_shm_buffer_begin_access(shmBuf);
            auto* const dstPtr = static_cast<std::uint8_t*>(wl_shm_buffer_get_data(shmBuf));
            if (dstPtr) {
                convertRgbaPremulToShmFormat(m_pixelStaging.data(), dstPtr, bw, bh, bStride, bFormat);
            }
            wl_shm_buffer_end_access(shmBuf);

            if (!dstPtr) {
                frame.finished = true;
                detachFrameBuffer(frame);
                ext_image_copy_capture_frame_v1_send_failed(frameRes,
                                                            EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
                continue;
            }
        }

        std::uint32_t outTransform = WL_OUTPUT_TRANSFORM_NORMAL;
        if (session.kind == SourceKind::Output) {
            if (const OutputHot* const oh = m_compositor->outputs().hot(session.output)) {
                outTransform = static_cast<std::uint32_t>(oh->transform);
            }
        }
        ext_image_copy_capture_frame_v1_send_transform(frameRes, outTransform);
        const RectI fullRect{0, 0, bw, bh};
        if (session.firstFramePending || session.pendingDamage.isEmpty()) {
            ext_image_copy_capture_frame_v1_send_damage(frameRes, 0, 0, bw, bh);
        } else {
            bool anyEmitted = false;
            for (const RectI& r : session.pendingDamage.rects()) {
                const RectI c = r.intersected(fullRect);
                if (!c.isEmpty()) {
                    ext_image_copy_capture_frame_v1_send_damage(frameRes, c.x, c.y, c.width, c.height);
                    anyEmitted = true;
                }
            }
            if (!anyEmitted) {
                ext_image_copy_capture_frame_v1_send_damage(frameRes, 0, 0, bw, bh);
            }
        }
        ext_image_copy_capture_frame_v1_send_presentation_time(frameRes, tvSecHi, tvSecLo, tvNsec);
        ext_image_copy_capture_frame_v1_send_ready(frameRes);

        frame.finished = true;
        detachFrameBuffer(frame);
        session.firstFramePending = false;
        session.dirty = false;
        session.pendingDamage.clear();
    }
#else
    (void)presentTimeNs;
#endif
}

#ifdef PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE

void ExtImageCopyCaptureGlobal::bindOutputSourceMgr(wl_client* client, void* data, std::uint32_t version,
                                                    std::uint32_t id)
{
    auto* self = static_cast<ExtImageCopyCaptureGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* res = wl_resource_create(client, &ext_output_image_capture_source_manager_v1_interface,
                                          static_cast<int>(std::min(version, Version)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct ext_output_image_capture_source_manager_v1_interface kIface = {
        .create_source = &outputSourceMgrCreateSource,
        .destroy = &genericDestroy,
    };
    wl_resource_set_implementation(res, &kIface, self, nullptr);
}

void ExtImageCopyCaptureGlobal::bindToplevelSourceMgr(wl_client* client, void* data, std::uint32_t version,
                                                      std::uint32_t id)
{
    auto* self = static_cast<ExtImageCopyCaptureGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* res = wl_resource_create(client, &ext_foreign_toplevel_image_capture_source_manager_v1_interface,
                                          static_cast<int>(std::min(version, Version)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct ext_foreign_toplevel_image_capture_source_manager_v1_interface kIface = {
        .create_source = &toplevelSourceMgrCreateSource,
        .destroy = &genericDestroy,
    };
    wl_resource_set_implementation(res, &kIface, self, nullptr);
}

void ExtImageCopyCaptureGlobal::bindCaptureMgr(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<ExtImageCopyCaptureGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* res = wl_resource_create(client, &ext_image_copy_capture_manager_v1_interface,
                                          static_cast<int>(std::min(version, Version)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct ext_image_copy_capture_manager_v1_interface kIface = {
        .create_session = &captureMgrCreateSession,
        .create_pointer_cursor_session = &captureMgrCreatePointerCursorSession,
        .destroy = &genericDestroy,
    };
    wl_resource_set_implementation(res, &kIface, self, nullptr);
}

void ExtImageCopyCaptureGlobal::genericDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void ExtImageCopyCaptureGlobal::outputSourceMgrCreateSource(wl_client* client, wl_resource* resource,
                                                            std::uint32_t sourceId, wl_resource* outputRes)
{
    auto* self = static_cast<ExtImageCopyCaptureGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    wl_resource* srcRes = wl_resource_create(client, &ext_image_capture_source_v1_interface, 1, sourceId);
    if (!srcRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto src = std::make_unique<CaptureSource>();
    src->owner = self;
    src->resource = srcRes;
    src->kind = SourceKind::Output;
    src->output = self->m_compositor->outputIdFromResource(outputRes);
    src->stopped = !src->output.isValid();
    CaptureSource* raw = src.get();
    self->m_sources.emplace(srcRes, std::move(src));

    static constexpr struct ext_image_capture_source_v1_interface kSrcIface = {
        .destroy = &genericDestroy,
    };
    wl_resource_set_implementation(srcRes, &kSrcIface, raw, [](wl_resource* r) {
        auto* s = static_cast<CaptureSource*>(wl_resource_get_user_data(r));
        if (s && s->owner) {
            s->owner->m_sources.erase(r);
        }
    });
}

void ExtImageCopyCaptureGlobal::toplevelSourceMgrCreateSource(wl_client* client, wl_resource* resource,
                                                              std::uint32_t sourceId, wl_resource* toplevelHandleRes)
{
    auto* self = static_cast<ExtImageCopyCaptureGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    wl_resource* srcRes = wl_resource_create(client, &ext_image_capture_source_v1_interface, 1, sourceId);
    if (!srcRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto src = std::make_unique<CaptureSource>();
    src->owner = self;
    src->resource = srcRes;
    src->kind = SourceKind::Toplevel;
    src->view = self->m_compositor->viewIdFromForeignToplevelHandle(toplevelHandleRes);
    src->stopped = !src->view.isValid();
    CaptureSource* raw = src.get();
    self->m_sources.emplace(srcRes, std::move(src));

    static constexpr struct ext_image_capture_source_v1_interface kSrcIface = {
        .destroy = &genericDestroy,
    };
    wl_resource_set_implementation(srcRes, &kSrcIface, raw, [](wl_resource* r) {
        auto* s = static_cast<CaptureSource*>(wl_resource_get_user_data(r));
        if (s && s->owner) {
            s->owner->m_sources.erase(r);
        }
    });
}

void ExtImageCopyCaptureGlobal::captureMgrCreateSession(wl_client* client, wl_resource* resource,
                                                        std::uint32_t sessionId, wl_resource* sourceRes,
                                                        std::uint32_t options)
{
    auto* self = static_cast<ExtImageCopyCaptureGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    if ((options & ~static_cast<std::uint32_t>(EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS)) != 0u) {
        wl_resource_post_error(resource, EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_ERROR_INVALID_OPTION,
                               "unknown ext_image_copy_capture_manager_v1 option bit");
        return;
    }
    const auto srcIt = self->m_sources.find(sourceRes);
    wl_resource* sessRes = wl_resource_create(client, &ext_image_copy_capture_session_v1_interface,
                                              wl_resource_get_version(resource), sessionId);
    if (!sessRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto sess = std::make_shared<CaptureSession>();
    sess->owner = self;
    sess->resource = sessRes;
    sess->paintCursors =
        (options & static_cast<std::uint32_t>(EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS)) != 0u;
    if (srcIt != self->m_sources.end() && srcIt->second) {
        sess->kind = srcIt->second->kind;
        sess->originSourceKind = srcIt->second->kind;
        sess->output = srcIt->second->output;
        sess->view = srcIt->second->view;
        sess->stopped = srcIt->second->stopped;
        if (sess->kind == SourceKind::Output) {
            if (const OutputHot* const oh = self->m_compositor->outputs().hot(sess->output)) {
                sess->lastTransform = oh->transform;
            }
        }
    } else {
        sess->stopped = true;
    }

    CaptureSession* raw = sess.get();
    self->m_sessions.emplace(sessRes, std::move(sess));

    static constexpr struct ext_image_copy_capture_session_v1_interface kSessIface = {
        .create_frame = &sessionCreateFrame,
        .destroy = &genericDestroy,
    };
    wl_resource_set_implementation(sessRes, &kSessIface, raw, [](wl_resource* r) {
        auto* s = static_cast<CaptureSession*>(wl_resource_get_user_data(r));
        if (!s || !s->owner) {
            return;
        }
        ExtImageCopyCaptureGlobal* owner = s->owner;
        const bool wasCapture = isCapture(*s);
        s->resource = nullptr;
        if (s->cursorSessionRes) {
            if (const auto cit = owner->m_cursorSessions.find(s->cursorSessionRes);
                cit != owner->m_cursorSessions.end() && cit->second) {
                cit->second->childSessionRes = nullptr;
            }
        }
        // Live CaptureFrames hold their own std::shared_ptr<CaptureSession> so destroying
        // the session object does not affect already-created frames.
        owner->m_sessions.erase(r);
        if (wasCapture) {
            owner->notifyObserver();
        }
    });

    if (raw->stopped || !self->resolveSourceSize(raw->kind, raw->output, raw->view, raw->width, raw->height)) {
        raw->stopped = true;
        ext_image_copy_capture_session_v1_send_stopped(sessRes);
    } else {
        raw->id = self->m_nextCaptureId++;
        self->sendSessionConstraints(*raw);
        self->notifyObserver();
    }
}

void ExtImageCopyCaptureGlobal::captureMgrCreatePointerCursorSession(wl_client* client, wl_resource* resource,
                                                                     std::uint32_t sessionId, wl_resource* sourceRes,
                                                                     wl_resource* /*pointerRes*/)
{
    auto* self = static_cast<ExtImageCopyCaptureGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    const auto srcIt = self->m_sources.find(sourceRes);
    wl_resource* csRes = wl_resource_create(client, &ext_image_copy_capture_cursor_session_v1_interface,
                                            wl_resource_get_version(resource), sessionId);
    if (!csRes) {
        wl_client_post_no_memory(client);
        return;
    }
    auto cs = std::make_unique<CursorSession>();
    cs->owner = self;
    cs->resource = csRes;
    if (srcIt != self->m_sources.end() && srcIt->second) {
        cs->sourceKind = srcIt->second->kind;
        cs->output = srcIt->second->output;
        cs->view = srcIt->second->view;
        cs->stopped = srcIt->second->stopped;
    } else {
        cs->stopped = true;
    }
    CursorSession* raw = cs.get();
    self->m_cursorSessions.emplace(csRes, std::move(cs));

    static constexpr struct ext_image_copy_capture_cursor_session_v1_interface kCsIface = {
        .destroy = &genericDestroy,
        .get_capture_session = &cursorSessionGetCaptureSession,
    };
    wl_resource_set_implementation(csRes, &kCsIface, raw, [](wl_resource* r) {
        auto* c = static_cast<CursorSession*>(wl_resource_get_user_data(r));
        if (!c || !c->owner) {
            return;
        }
        ExtImageCopyCaptureGlobal* owner = c->owner;
        if (c->childSessionRes) {
            if (const auto sit = owner->m_sessions.find(c->childSessionRes);
                sit != owner->m_sessions.end() && sit->second) {
                sit->second->cursorSessionRes = nullptr;
            }
        }
        owner->m_cursorSessions.erase(r);
    });

    if (!raw->stopped) {
        self->updateCursorSessionState(*raw, /*forceNotify=*/true);
    }
}

void ExtImageCopyCaptureGlobal::cursorSessionGetCaptureSession(wl_client* client, wl_resource* resource,
                                                               std::uint32_t sessionId)
{
    auto* cs = static_cast<CursorSession*>(wl_resource_get_user_data(resource));
    if (!cs || !cs->owner) {
        return;
    }
    if (cs->captureSessionCreated) {
        wl_resource_post_error(resource, EXT_IMAGE_COPY_CAPTURE_CURSOR_SESSION_V1_ERROR_DUPLICATE_SESSION,
                               "get_capture_session may only be called once");
        return;
    }
    cs->captureSessionCreated = true;

    ExtImageCopyCaptureGlobal* self = cs->owner;
    wl_resource* sessRes = wl_resource_create(client, &ext_image_copy_capture_session_v1_interface,
                                              wl_resource_get_version(resource), sessionId);
    if (!sessRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto sess = std::make_shared<CaptureSession>();
    sess->owner = self;
    sess->resource = sessRes;
    sess->kind = SourceKind::Cursor;
    sess->originSourceKind = cs->sourceKind;
    sess->output = cs->output;
    sess->view = cs->view;
    sess->stopped = cs->stopped;
    sess->cursorSessionRes = resource;
    cs->childSessionRes = sessRes;

    CaptureSession* raw = sess.get();
    self->m_sessions.emplace(sessRes, std::move(sess));

    static constexpr struct ext_image_copy_capture_session_v1_interface kSessIface = {
        .create_frame = &sessionCreateFrame,
        .destroy = &genericDestroy,
    };
    wl_resource_set_implementation(sessRes, &kSessIface, raw, [](wl_resource* r) {
        auto* s = static_cast<CaptureSession*>(wl_resource_get_user_data(r));
        if (!s || !s->owner) {
            return;
        }
        ExtImageCopyCaptureGlobal* owner = s->owner;
        s->resource = nullptr;
        if (s->cursorSessionRes) {
            if (const auto cit = owner->m_cursorSessions.find(s->cursorSessionRes);
                cit != owner->m_cursorSessions.end() && cit->second) {
                cit->second->childSessionRes = nullptr;
            }
        }
        owner->m_sessions.erase(r);
    });

    if (raw->stopped || !self->resolveSourceSize(SourceKind::Cursor, OutputId{}, ViewId{}, raw->width, raw->height)) {
        raw->stopped = true;
        ext_image_copy_capture_session_v1_send_stopped(sessRes);
    } else {
        self->sendSessionConstraints(*raw);
    }
}

void ExtImageCopyCaptureGlobal::sessionCreateFrame(wl_client* client, wl_resource* resource, std::uint32_t frameId)
{
    auto* sess = static_cast<CaptureSession*>(wl_resource_get_user_data(resource));
    if (!sess || !sess->owner) {
        return;
    }
    if (sess->activeFrameRes != nullptr) {
        wl_resource_post_error(resource, EXT_IMAGE_COPY_CAPTURE_SESSION_V1_ERROR_DUPLICATE_FRAME,
                               "previous ext_image_copy_capture_frame_v1 must be destroyed before create_frame");
        return;
    }

    ExtImageCopyCaptureGlobal* self = sess->owner;
    const auto sit = self->m_sessions.find(resource);
    if (sit == self->m_sessions.end() || !sit->second) {
        return;
    }
    wl_resource* frameRes = wl_resource_create(client, &ext_image_copy_capture_frame_v1_interface,
                                               wl_resource_get_version(resource), frameId);
    if (!frameRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto frame = std::make_unique<CaptureFrame>();
    frame->owner = self;
    frame->resource = frameRes;
    frame->session = sit->second;
    sess->activeFrameRes = frameRes;

    CaptureFrame* raw = frame.get();
    self->m_frames.emplace(frameRes, std::move(frame));

    static constexpr struct ext_image_copy_capture_frame_v1_interface kFrameIface = {
        .destroy = &genericDestroy,
        .attach_buffer = &frameAttachBuffer,
        .damage_buffer = &frameDamageBuffer,
        .capture = &frameCapture,
    };
    wl_resource_set_implementation(frameRes, &kFrameIface, raw, [](wl_resource* r) {
        auto* f = static_cast<CaptureFrame*>(wl_resource_get_user_data(r));
        if (!f || !f->owner) {
            return;
        }
        ExtImageCopyCaptureGlobal* owner = f->owner;
        owner->detachFrameBuffer(*f);
        if (f->session && f->session->activeFrameRes == r) {
            f->session->activeFrameRes = nullptr;
        }
        owner->m_frames.erase(r);
    });
}

void ExtImageCopyCaptureGlobal::frameAttachBuffer(wl_client*, wl_resource* resource, wl_resource* bufferRes)
{
    auto* f = static_cast<CaptureFrame*>(wl_resource_get_user_data(resource));
    if (!f || !f->owner) {
        return;
    }
    if (f->captured) {
        wl_resource_post_error(resource, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_ALREADY_CAPTURED,
                               "attach_buffer sent after capture");
        return;
    }
    f->owner->detachFrameBuffer(*f);
    f->bufferRes = bufferRes;
    if (bufferRes) {
        f->bufferDestroy.frame = f;
        f->bufferDestroy.listener.notify = &handleBufferDestroy;
        wl_resource_add_destroy_listener(bufferRes, &f->bufferDestroy.listener);
        f->bufferListenerLinked = true;
    }
}

void ExtImageCopyCaptureGlobal::frameDamageBuffer(wl_client*, wl_resource* resource, std::int32_t x, std::int32_t y,
                                                  std::int32_t width, std::int32_t height)
{
    auto* f = static_cast<CaptureFrame*>(wl_resource_get_user_data(resource));
    if (!f || !f->owner) {
        return;
    }
    if (f->captured) {
        wl_resource_post_error(resource, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_ALREADY_CAPTURED,
                               "damage_buffer sent after capture");
        return;
    }
    if (x < 0 || y < 0 || width <= 0 || height <= 0) {
        wl_resource_post_error(resource, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_INVALID_BUFFER_DAMAGE,
                               "damage_buffer requires non-negative origin and positive size");
        return;
    }
    f->clientBufferDamage.add(RectI{x, y, width, height});
}

void ExtImageCopyCaptureGlobal::frameCapture(wl_client*, wl_resource* resource)
{
    auto* f = static_cast<CaptureFrame*>(wl_resource_get_user_data(resource));
    if (!f || !f->owner) {
        return;
    }
    if (f->captured) {
        wl_resource_post_error(resource, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_ALREADY_CAPTURED,
                               "capture may only be sent once per frame");
        return;
    }
    if (!f->bufferRes) {
        wl_resource_post_error(resource, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_NO_BUFFER,
                               "capture sent without attach_buffer");
        return;
    }

    ExtImageCopyCaptureGlobal* self = f->owner;
    f->captured = true;

    if (!f->session || f->session->stopped) {
        f->finished = true;
        self->detachFrameBuffer(*f);
        ext_image_copy_capture_frame_v1_send_failed(resource, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED);
        return;
    }
    CaptureSession& sess = *f->session;

    wl_shm_buffer* const shmBuf = wl_shm_buffer_get(f->bufferRes);
    bool bufferValid = false;
    if (shmBuf) {
        bufferValid = wl_shm_buffer_get_width(shmBuf) == sess.width && wl_shm_buffer_get_height(shmBuf) == sess.height
            && static_cast<std::int64_t>(wl_shm_buffer_get_stride(shmBuf)) >= static_cast<std::int64_t>(sess.width) * 4
            && isSupportedCaptureShmFormat(wl_shm_buffer_get_format(shmBuf));
    } else {
        BufferId dmabufId;
        const ClientDmabufDesc* dmabufDesc = nullptr;
        bufferValid = self->validateDmabufCaptureBuffer(sess, f->bufferRes, dmabufId, dmabufDesc);
    }
    if (!bufferValid) {
        f->finished = true;
        self->detachFrameBuffer(*f);
        ext_image_copy_capture_frame_v1_send_failed(resource,
                                                    EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS);
        return;
    }

    // Wake output scheduler(s) directly without injecting synthetic damage into output damage rings.
    if ((sess.firstFramePending || sess.dirty) && self->m_compositor) {
        if (sess.kind == SourceKind::Output && sess.output.isValid()) {
            self->m_compositor->scheduleCaptureTick(sess.output);
        } else {
            self->m_compositor->scheduleCaptureTick();
        }
    }
}

#endif // PHOSPHOR_HAVE_EXT_IMAGE_COPY_CAPTURE

} // namespace Phosphor
