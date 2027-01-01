// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <core/Compositor.h>

#include <core/InputWords.h>
#include <core/Trace.h>

#include "cursor-shape-v1-server-protocol.h"
#include "ext-session-lock-v1-server-protocol.h"
#include "presentation-time-server-protocol.h"
#include "viewporter-server-protocol.h"
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wkeyword-macro"
#endif
#define namespace namespace_
#include "wlr-layer-shell-unstable-v1-server-protocol.h"
#undef namespace
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
#include "xdg-shell-server-protocol.h"
#include <wayland-server-protocol.h>
#include <xf86drm.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <random>
#include <algorithm>
#include <functional>
#include <ranges>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <utility>

namespace Phosphor {

namespace {

/// The time in which a client asks for the focus of a window that opens, and in which a rule places it.
constexpr std::uint64_t kOpeningNs = 5'000'000'000ULL;

/// The deepest subsurface tree that the walks of a tree follow.
constexpr int kMaxSubsurfaceDepth = 64;

constexpr double kMinOutputScale = 0.1;
constexpr double kMaxOutputScale = 16.0;
constexpr std::int32_t kMaxOutputPixels = 16384;

struct OutputOrderScope
{
    const PlacementObserver& observer;
    bool active;
    ViewId view;
    OutputId output;
    WorkspaceId workspace;
    bool movesWholeGroup;
    bool& ok;

    ~OutputOrderScope()
    {
        if (active && observer.onViewOutputOrderFinished) {
            observer.onViewOutputOrderFinished(observer.userData, view, output, workspace, movesWholeGroup, ok);
        }
    }
};

[[nodiscard]] std::int32_t logicalSizeFromPixels(std::int32_t pixels, double scale) noexcept
{
    if (!std::isfinite(scale) || scale <= 0.0) {
        return std::max<std::int32_t>(1, pixels);
    }
    const double clampedScale = std::clamp(scale, kMinOutputScale, kMaxOutputScale);
    const double raw = std::round(static_cast<double>(std::max<std::int32_t>(1, pixels)) / clampedScale);
    return std::max<std::int32_t>(
        1,
        static_cast<std::int32_t>(std::clamp(raw, 1.0, static_cast<double>(std::numeric_limits<std::int32_t>::max()))));
}

[[nodiscard]] std::int32_t wlScaleFromFractional(double scale) noexcept
{
    if (!std::isfinite(scale) || scale <= 0.0) {
        return 1;
    }
    const double clampedScale = std::clamp(scale, kMinOutputScale, kMaxOutputScale);
    return std::max<std::int32_t>(1, static_cast<std::int32_t>(std::ceil(clampedScale)));
}

[[nodiscard]] bool isRotated90Or270(std::int32_t transform) noexcept
{
    return transform == WL_OUTPUT_TRANSFORM_90 || transform == WL_OUTPUT_TRANSFORM_270
        || transform == WL_OUTPUT_TRANSFORM_FLIPPED_90 || transform == WL_OUTPUT_TRANSFORM_FLIPPED_270;
}

[[nodiscard]] RectI bufferRectToSurfaceRect(const RectI& r, std::int32_t bufW, std::int32_t bufH, std::int32_t scale,
                                            std::int32_t transform) noexcept
{
    if (r.isEmpty() || bufW <= 0 || bufH <= 0 || scale <= 0) {
        return {};
    }
    const std::int64_t x0 = std::clamp<std::int64_t>(r.x, 0, bufW);
    const std::int64_t y0 = std::clamp<std::int64_t>(r.y, 0, bufH);
    const std::int64_t x1 = std::clamp<std::int64_t>(r.right64(), 0, bufW);
    const std::int64_t y1 = std::clamp<std::int64_t>(r.bottom64(), 0, bufH);
    if (x1 <= x0 || y1 <= y0) {
        return {};
    }

    std::int64_t tx0 = x0;
    std::int64_t ty0 = y0;
    std::int64_t tx1 = x1;
    std::int64_t ty1 = y1;
    switch (transform) {
    case WL_OUTPUT_TRANSFORM_90:
        tx0 = bufH - y1;
        ty0 = x0;
        tx1 = bufH - y0;
        ty1 = x1;
        break;
    case WL_OUTPUT_TRANSFORM_180:
        tx0 = bufW - x1;
        ty0 = bufH - y1;
        tx1 = bufW - x0;
        ty1 = bufH - y0;
        break;
    case WL_OUTPUT_TRANSFORM_270:
        tx0 = y0;
        ty0 = bufW - x1;
        tx1 = y1;
        ty1 = bufW - x0;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED:
        tx0 = bufW - x1;
        tx1 = bufW - x0;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_90:
        tx0 = y0;
        ty0 = x0;
        tx1 = y1;
        ty1 = x1;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_180:
        ty0 = bufH - y1;
        ty1 = bufH - y0;
        break;
    case WL_OUTPUT_TRANSFORM_FLIPPED_270:
        tx0 = bufH - y1;
        ty0 = bufW - x1;
        tx1 = bufH - y0;
        ty1 = bufW - x0;
        break;
    case WL_OUTPUT_TRANSFORM_NORMAL:
    default:
        break;
    }

    const std::int64_t sx0 = tx0 / scale;
    const std::int64_t sy0 = ty0 / scale;
    const std::int64_t sx1 = (tx1 + scale - 1) / scale;
    const std::int64_t sy1 = (ty1 + scale - 1) / scale;
    return RectI{
        static_cast<std::int32_t>(sx0),
        static_cast<std::int32_t>(sy0),
        static_cast<std::int32_t>(std::max<std::int64_t>(0, sx1 - sx0)),
        static_cast<std::int32_t>(std::max<std::int64_t>(0, sy1 - sy0)),
    };
}

} // namespace

Compositor::Compositor()
{
    m_outputs.reserve(8);
    m_workspaces.reserve(8);
    m_surfaces.reserve(128);
    m_subsurfaces.reserve(64);
    m_buffers.reserve(128);
    m_frameCallbacks.reserve(128);
    m_regions.reserve(64);
    m_layerSurfaces.reserve(32);
    m_sessionLockSurfaces.reserve(8);
    m_views.reserve(64);
    initSceneLayers();
    m_input.setActionRunner(&Compositor::handleBindAction, this);
    m_input.keymap().setLayoutObserver(this, [](void* userData) {
        static_cast<Compositor*>(userData)->notifyStateChanged(StatePart::KeyboardLayout);
    });
    m_globalShortcuts.setConflictChecker(
        [](void* userData, std::uint32_t mods, std::uint32_t keysym) -> bool {
            const auto* const self = static_cast<const Compositor*>(userData);
            return self && self->m_input.hasCompositorKeyBind(mods, keysym);
        },
        this);
}

Compositor::~Compositor()
{
    shutdown();
}

bool Compositor::init(std::unique_ptr<IBackend> backend, std::string_view preferredSocket)
{
    if (m_initialized) {
        return true;
    }
    if (!backend) {
        return false;
    }
    if (!m_display.create()) {
        return false;
    }
    wl_display* const dpy = m_display.wlDisplay();

    if (!m_input.init()) {
        shutdown();
        return false;
    }

    if (!m_shmManager.init(dpy) || !m_wlCompositor.init(*this, dpy) || !m_wlSubcompositor.init(*this, dpy)
        || !m_outputManager.init(*this, dpy) || !m_xdgShell.init(*this, dpy) || !m_xdgActivation.init(*this, dpy)
        || !m_xdgDecoration.init(this, dpy) || !m_xdgDialog.init(*this, dpy) || !m_xdgToplevelIcon.init(*this, dpy)
        || !m_xdgToplevelTag.init(*this, dpy) || !m_xdgSystemBell.init(*this, dpy)
        || !m_xdgSessionManagement.init(*this, dpy) || !m_xdgForeign.init(*this, dpy) || !m_wlSeat.init(*this, dpy)
        || !m_wpPointerWarp.init(this, dpy) || !m_textInputMethod.init(this, dpy)
        || !m_wlPointerGestures.init(*this, dpy) || !m_wlTabletV2.init(*this, dpy) || !m_wlDmabuf.init(this, dpy)
        || !m_wlSyncObj.init(this, dpy) || !m_wlFifo.init(this, dpy) || !m_wlCommitTiming.init(this, dpy)
        || !m_wlPresentation.init(this, dpy) || !m_wlAlphaModifier.init(this, dpy) || !m_wlViewporter.init(this, dpy)
        || !m_wlFractionalScale.init(this, dpy) || !m_wlSinglePixelBuffer.init(this, dpy)
        || !m_wlContentType.init(this, dpy) || !m_extBackgroundEffect.init(this, dpy)
        || !m_extImageCopyCapture.init(*this, dpy) || !m_wlSecurityContext.init(this, dpy) || !m_extIdle.init(this, dpy)
        || !m_wlrLayerShell.init(this, dpy) || !m_extSessionLock.init(this, dpy) || !m_wlDataDevice.init(*this, dpy)
        || !m_foreignToplevel.init(*this, dpy) || !m_extWorkspace.init(*this, dpy)
        || !m_wlrOutputManagement.init(*this, dpy) || !m_wlrOutputPower.init(*this, dpy)
        || !m_wlrGammaControl.init(*this, dpy) || !m_xwaylandShell.init(*this, dpy)) {
        shutdown();
        return false;
    }
    wl_display_set_global_filter(dpy, &Compositor::filterGlobal, this);

    if (!m_wpColorManagement.init(this, dpy)) {
        shutdown();
        return false;
    }
    if (!m_wpColorRepresentation.init(this, dpy)) {
        shutdown();
        return false;
    }
    m_fallbackSdrColorDesc =
        makeDefaultSdrImageDescription(m_globalSdrBrightnessNits, m_wpColorManagement.allocateIdentity());
    m_decorationStyle.chipColor = chipColor();

    // Ensure at least one workspace exists before backend outputs and views attach.
    if (m_workspaces.empty()) {
        const WorkspaceId ws = createWorkspace();
        m_activeWorkspace = ws;
        if (WorkspaceHot* const wh = m_workspaces.hot(ws)) {
            wh->active = true;
        }
    }

    m_backend = std::move(backend);
    if (!m_backend->start(*this)) {
        shutdown();
        return false;
    }

    // Offer wp_tearing_control_manager_v1 only when the active backend supports
    // asynchronous page flips (workspace#6 line 163).
    if (m_backend->supportsAsyncPageFlip()) {
        if (!m_wpTearingControl.init(this, dpy)) {
            shutdown();
            return false;
        }
    }

    if (!m_display.openSocket(preferredSocket)) {
        shutdown();
        return false;
    }

    m_initialized = true;
    return true;
}

void Compositor::shutdown()
{
    m_shuttingDown = true;
    releaseAllDirectScanoutPins();
    if (m_backend) {
        m_backend->stop(*this);
        m_backend.reset();
    }

    m_layoutTransactions.cancel(*this);
    m_globalShortcuts.clearAll(currentMonotonicNs() / 1'000'000ULL);
    m_interactiveGrab = InteractiveGrabState{};
    clearOverlayPointerFocus();
    m_overlayInputHooks = OverlayInputHooks{};

    if (m_motionHooks.onOutputRemoved || m_observer.onOutputRemoved || m_placementObserver.onOutputRemoved) {
        const std::vector<OutputId> remainingOutputs = m_outputs.ids();
        for (const OutputId oid : remainingOutputs) {
            if (m_motionHooks.onOutputRemoved) {
                m_motionHooks.onOutputRemoved(m_motionHooks.userData, oid);
            }
            if (m_placementObserver.onOutputRemoved) {
                m_placementObserver.onOutputRemoved(m_placementObserver.userData, oid);
            }
            if (m_observer.onOutputRemoved) {
                m_observer.onOutputRemoved(m_observer.userData, oid);
            }
        }
    }

    for (Transform2DState& tr : m_transform2Ds) {
        destroyMotionTrack(tr.motionTrackId);
    }
    for (LayoutCrossfadeState& cf : m_layoutCrossfades) {
        destroyMotionTrack(cf.motionTrackId);
        destroyMotionTrack(cf.glideClock.trackId);
    }
    cancelAllTabSwitches();
    for (const GhostId gid : m_ghosts.ids()) {
        if (GhostHot* const gh = m_ghosts.hot(gid)) {
            destroyMotionTrack(gh->motionTrackId);
        }
    }
    destroyMotionTrack(m_desktopPeek.motionTrackId);
    destroyMotionTrack(m_workspaceStream.motionTrackId);
    resetWorkspaceCubeTracks();
    m_heldMoves.clear();
    m_tabSwitches.clear();
    m_stripScrollStates.clear();
    m_desktopPeek = DesktopPeekState{};
    m_tagRegistry.clear();
    m_globalActiveTagMask = 0;
    m_privateTagMask = 0;
    m_capturingWithoutPrivateViews = false;
    m_portalMirrors.clear();
    m_scratchpads.clear();
    m_activeProjectName.clear();
    m_activeProjectSession.clear();
    m_overviewDrag = OverviewDragState{};
    m_overviewTouch = OverviewTouchState{};
    m_activeTouchPoints.fill(ActiveTouchPoint{});
    m_activeTouchCount = 0;
    m_touchDevices.clear();
    m_hostTouchCapable = false;
    m_tabletDevices.clear();
    m_hoveredSsdView = ViewId{};
    m_hoveredSsdButton = SsdButton::None;
    m_hoveredTabView = ViewId{};
    m_hoveredTabIndex = -1;
    m_hoveredTabClose = false;
    m_pressedSsdView = ViewId{};
    m_pressedSsdButton = SsdButton::None;
    m_motionHooks = MotionHooks{};
    m_xwaylandHooks = XwaylandHooks{};
    m_imageCaptureHooks = ImageCaptureHooks{};
    m_displayPolicyObserver = DisplayPolicyObserver{};
    m_accessibilityObserver = AccessibilityObserver{};
    m_stateObservers.fill({});
    m_fullscreenOutputBits = 0;
    m_systemBellObserver = SystemBellObserver{};
    m_extImageCopyCapture.setObserver(nullptr, nullptr);
    m_sessionUnlockObservers.clear();
    m_outputConfigurationObserver = OutputConfigurationObserver{};
    m_dueOutputConfigurations.clear();
    m_unconfirmedOutputs.reset();
    m_keptOutputValues.clear();
    m_storedOutputConfigDue = false;
    m_outputKeptOn = {};
    m_outputsKeptOnTold.clear();
    m_outputToLeave = {};
    m_scriptingObserver = ScriptingObserver{};
    m_bindActionHooks = BindActionHooks{};
    m_vrrMode = VrrMode::Off;
    m_allowTearing = false;
    m_globalHdrEnabled = false;
    m_globalSdrBrightnessNits = kDefaultSdrBrightnessNits;
    m_fallbackSdrColorDesc = makeDefaultSdrImageDescription(kDefaultSdrBrightnessNits, 1);
    m_accessibility = AccessibilityState{};
    m_wlDataDevice.setBridgeHooks(DataBridgeHooks{});
    m_wlDataDevice.setHostClipboardHooks(HostClipboardHooks{});
    setXwaylandClient(nullptr);
    m_xwaylandShell.destroy();
    m_wpTearingControl.destroy();
    m_wpPointerWarp.destroy();
    m_wpColorRepresentation.destroy();
    m_wpColorManagement.destroy();
    m_extImageCopyCapture.destroy();
    m_wlrGammaControl.destroy();
    m_wlrOutputPower.destroy();
    m_wlrOutputManagement.destroy();
    m_extWorkspace.destroy();
    m_foreignToplevel.destroy();
    m_wlDataDevice.destroy();
    m_extSessionLock.destroy();
    m_wlrLayerShell.destroy();
    m_extIdle.destroy();
    m_wlSecurityContext.destroy();
    m_extBackgroundEffect.destroy();
    m_wlContentType.destroy();
    m_wlSinglePixelBuffer.destroy();
    m_wlFractionalScale.destroy();
    m_wlViewporter.destroy();
    m_wlAlphaModifier.shutdown();
    for (auto& pending : m_pendingFlipFeedbacks) {
        pending.clear();
    }
    m_wlPresentation.shutdown();
    m_wlCommitTiming.shutdown();
    m_wlFifo.shutdown();
    m_wlSyncObj.destroyGlobal();
    m_wlDmabuf.shutdown();
    m_wlTabletV2.destroy();
    m_wlPointerGestures.destroy();
    m_textInputMethod.destroy();
    m_wlSeat.destroy();
    m_xdgForeign.destroy();
    m_xdgSessionManagement.snapshotAllAndFlush();
    m_xdgSessionManagement.destroy();
    m_xdgSystemBell.destroy();
    m_xdgToplevelTag.destroy();
    m_xdgToplevelIcon.destroy();
    m_xdgDialog.destroy();
    m_xdgDecoration.destroy();
    m_xdgActivation.destroy();
    m_xdgShell.destroy();
    m_outputManager.destroy();
    m_wlSubcompositor.destroy();
    m_wlCompositor.destroy();

    // Destroying the display invokes client resource destructors while slot maps,
    // protocol binding maps, and m_wlSyncObj's DRM fd are still alive.
    m_display.destroy();

    // Release any remaining syncobj handles before m_wlSyncObj.shutdown() closes the DRM fd.
    m_syncTimelines.forEach([this](SyncTimelineId, const SyncTimelineHot& th, const SyncTimelineCold&) {
        if (th.drmHandle != 0) {
            m_wlSyncObj.destroyDrmHandle(th.drmHandle);
        }
    });
    m_wlSyncObj.shutdown();

    m_wlrGammaControl.clearBindings();
    m_wlrOutputPower.clearBindings();
    m_wlrOutputManagement.clearBindings();
    m_extWorkspace.clearBindings();
    m_foreignToplevel.clearBindings();
    m_wlDataDevice.clearBindings();
    m_extSessionLock.clearBindings();
    m_wlrLayerShell.clearBindings();
    m_extIdle.clearBindings();
    m_wlSecurityContext.clearBindings();
    m_wpTearingControl.clearBindings();
    m_wpPointerWarp.clearBindings();
    m_wpColorRepresentation.clearBindings();
    m_wpColorManagement.clearBindings();
    m_extImageCopyCapture.clearBindings();
    m_extBackgroundEffect.clearBindings();
    m_wlContentType.clearBindings();
    m_wlFractionalScale.clearBindings();
    m_wlViewporter.clearBindings();
    m_wlSeat.clearBindings();
    m_textInputMethod.clearBindings();
    m_xwaylandShell.clearBindings();
    m_wlPointerGestures.clearBindings();
    m_wlTabletV2.clearBindings();
    m_padToTabletId.clear();
    m_scanoutDeferredReleases.clear();
    m_bufferPendingReleaseCallbacks.clear();
    m_outputScanoutStates = {};
    m_xdgForeign.clearBindings();
    m_xdgSessionManagement.clearBindings();
    m_xdgSystemBell.clearBindings();
    m_xdgToplevelTag.clearBindings();
    m_xdgToplevelIcon.clearBindings();
    m_xdgDialog.clearBindings();
    m_xdgDecoration.clearBindings();
    m_xdgActivation.clearBindings();
    m_xdgShell.clearBindings();
    m_wlSubcompositor.clearBindings();
    m_wlCompositor.clearBindings();
    m_input.shutdown();
    resetGestureAndEdgeState();
    m_lastHotCornerFireNs = 0;
    m_hasLastHotCornerFire = false;

    for (auto& [id, node] : m_bufferDestroyNodes) {
        if (node) {
            wl_list_remove(&node->listener.link);
        }
    }
    m_bufferDestroyNodes.clear();

    if (m_dmabufHooks.destroyDmabuf) {
        for (const BufferId bid : m_buffers.ids()) {
            if (const BufferHot* const bh = m_buffers.hot(bid); bh && bh->isDmabuf) {
                m_dmabufHooks.destroyDmabuf(m_dmabufHooks.userData, bid);
            }
        }
    }

    m_commitQueues.clear();
    m_pendingFrameCallbacks.clear();
    m_flushCallbacksScratch.clear();
    m_presentedFeedbacksScratch.clear();
    m_stackingOrder.clear();
    m_raiseOrder.clear();
    m_bufferResourceMap.clear();
    destroyAllGhosts();
    for (const LayoutCrossfadeState& cf : m_layoutCrossfades) {
        if (cf.snapshotTextureId != 0 && m_snapshotHooks.onReleaseSnapshot) {
            m_snapshotHooks.onReleaseSnapshot(m_snapshotHooks.userData, cf.snapshotTextureId);
        }
    }
    m_layoutCrossfades.clear();
    m_transform2Ds.clear();
    m_transform3Ds.clear();
    m_viewTransformers.clear();
    m_wobblyMeshes.clear();
    m_tabGroups.clear();
    m_workspaceStream = WorkspaceStreamState{};
    m_staticBackdropRevision = 1;
    m_views.clear();
    m_sessionLockSurfaces.clear();
    m_layerSurfaces.clear();
    m_xdgPopups.clear();
    m_xdgToplevels.clear();
    m_xdgSurfaces.clear();
    m_xdgPositioners.clear();
    m_regions.clear();
    m_presentationFeedbacks.clear();
    m_syncTimelines.clear();
    m_frameCallbacks.clear();
    m_buffers.clear();
    m_subsurfaces.clear();
    m_surfaces.clear();
    m_workspaces.clear();
    m_workspaceOrder.clear();
    m_workspaceConfig = WorkspaceConfig{};
    m_activeWorkspace = {};
    m_nextWorkspaceSerial = 1;
    m_sessionSeed = 0;
    m_nextStableViewId = 1;
    m_floatingCascadeIndex = 0;
    m_outputs.clear();
    m_outputDamageRings = {};
    m_outputSchedulers = {};
    m_cursor = SoftwareCursorState{};
    m_cursorThemeCache.clear();
    m_appliedCursorTheme.clear();
    m_compositorCursorShape = 0;
    m_cursorHiddenByClient = false;
    m_cursorHiddenByTyping = false;
    m_cursorHiddenByInactivity = false;
    m_cursorWasVisibleBeforeAutoHide = false;
    m_numlockStartupApplied = false;
    m_inPointerFocusUpdate = false;
    m_screencastBlockAppIds.clear();
    m_privateTagMask = 0;
    m_privacyRedactionMode = PrivacyRedactionMode::Blackout;
    m_capturingWithoutPrivateViews = false;
    m_portalMirrors.clear();
    m_nextPortalMirrorId = 1;
    m_scratchpads.clear();
    m_activeProjectName.clear();
    m_activeProjectSession.clear();
    m_overviewDrag = OverviewDragState{};
    m_overviewTouch = OverviewTouchState{};
    m_activeTouchPoints.fill(ActiveTouchPoint{});
    m_activeTouchCount = 0;
    m_touchDevices.clear();
    m_hostTouchCapable = false;
    m_tabletDevices.clear();
    m_hoveredSsdView = ViewId{};
    m_renderCompat = RenderCompatibilityConfig{};
    m_windowBehavior = WindowBehaviorConfig{};
    m_appearanceConfig = AppearanceConfig{};
    m_pluginActionInvoker = {};
    resetGestureAndEdgeState();
    m_lastPointerActivityNs = 0;
    m_lastUserInputNs = 0;
    m_pointerView = ViewId{};
    m_pendingFfmView = ViewId{};
    m_pendingFfmClearFocus = false;
    m_pendingFfmDeadlineNs = 0;
    m_ffmScrollAccum = 0.0;
    m_lastScrollNs = 0;
    m_scrollOriginX = 0.0;
    m_scrollOriginY = 0.0;
    m_shakeLastDx = 0.0;
    m_shakeLastDy = 0.0;
    m_shakeLastMotionNs = 0;
    m_shakePeakNs = 0;
    m_shakeReversals = 0;
    m_shakeDistance = 0.0;
    m_shakePeakScale = 1.0f;
    m_cursorShakeScale = 1.0f;
    m_hwCursorPixels.clear();
    m_hwCursorWidth = 0;
    m_hwCursorHeight = 0;
    m_hwCursorStride = 0;
    m_hwCursorCachedSurface = SurfaceId{};
    m_hwCursorCachedSurfaceSerial = 0;
    m_hwCursorCachedFallback = false;
    m_hwCursorCachedSpriteBitmap = false;
    m_hwCursorCachedSpriteSerial = 0;
    m_hwCursorValid = false;
    m_pointerForceSwCursorOutputs.clear();
    m_pointerActiveTrailOutputs.clear();
    m_pointerNeedsCursorSprite = false;
    m_sessionLocked = false;
    m_sessionLockLatchedNotified = false;
    m_activatedView = {};
    m_ssdConsumedButtonCount = 0;
    m_overviewConsumedKeyCount = 0;
    m_layerRules.clear();
    m_scene.clear();
    initSceneLayers();
    m_frameArena.reset();
    m_scratchArena.reset();
    m_usedOutputBits = 0;
    m_lastFlattenedDrawCount = 0;
    m_presentedFrameSequence = 0;
    m_initialized = false;
    m_shuttingDown = false;
}

OutputId Compositor::addOutput(const OutputSpec& spec, const std::function<void(OutputId)>& bindBackend)
{
    // A host that answers the new output with its configuration (the outputAdded handler of
    // main.cpp) applies it inside this scope, so XWayland hears of the output once, configured.
    const OutputChangeScope changes(*this);
    std::uint32_t bitIndex = 64;
    for (std::uint32_t i = 0; i < 64; ++i) {
        if ((m_usedOutputBits & (std::uint64_t{1} << i)) == 0) {
            bitIndex = i;
            break;
        }
    }
    if (bitIndex >= 64) {
        return {};
    }
    m_usedOutputBits |= (std::uint64_t{1} << bitIndex);

    OutputHot hot;
    hot.pixelWidth = spec.width;
    hot.pixelHeight = spec.height;
    hot.refreshMilliHz = spec.refreshMilliHz;
    hot.physicalWidthMm = spec.physicalWidthMm;
    hot.physicalHeightMm = spec.physicalHeightMm;
    hot.fractionalScale = spec.scale;
    hot.wlScale = wlScaleFromFractional(spec.scale);
    hot.activeTagMask = (m_workspaceConfig.mode == WorkspaceSwitchMode::GlobalSync) ? m_globalActiveTagMask : 0;
    hot.logicalGeometry = RectI{
        spec.x,
        spec.y,
        logicalSizeFromPixels(spec.width, spec.scale),
        logicalSizeFromPixels(spec.height, spec.scale),
    };
    hot.usableArea = hot.logicalGeometry;
    hot.bitIndex = bitIndex;
    hot.enabled = true;
    hot.hdrCapable = spec.hdrCapable;
    hot.hdrMaxLuminanceNits = spec.hdrMaxLuminanceNits;
    hot.hdrMaxFallNits = spec.hdrMaxFallNits;
    hot.hdrMinLuminanceNits = spec.hdrMinLuminanceNits;
    hot.sdrBrightnessNits = m_globalSdrBrightnessNits;
    hot.colorDescription =
        makeDefaultSdrImageDescription(hot.sdrBrightnessNits, m_wpColorManagement.allocateIdentity());
    hot.primary = !primaryOutput().isValid();

    const std::string backendName = m_backend ? std::string(m_backend->name()) : std::string("headless");
    OutputCold cold;
    cold.name = spec.name;
    cold.description = "Phosphor " + backendName + " output " + spec.name;
    cold.make = spec.make.empty() ? std::string("Phosphor") : spec.make;
    cold.model = spec.model.empty() ? backendName : spec.model;
    cold.serial = spec.serial.empty() ? spec.name : spec.serial;
    cold.edidHdrMaxLuminanceNits = spec.hdrMaxLuminanceNits;
    cold.edidHdrMinLuminanceNits = spec.hdrMinLuminanceNits;
    cold.modes = spec.modes;
    if (cold.modes.empty()) {
        cold.modes.push_back(OutputModeInfo{spec.width, spec.height, spec.refreshMilliHz, true});
    }

    const OutputId id = m_outputs.emplace(hot, std::move(cold));
    const NodeId outNode = m_scene.createNode(NodeKind::Output, m_scene.root(), spec.name);
    m_scene.setGeometry(outNode, hot.logicalGeometry);
    m_scene.setOutput(outNode, id);
    if (OutputHot* h = m_outputs.hot(id)) {
        h->sceneNode = outNode;
        if (m_backend && m_backend->supportsHdr(id)) {
            h->hdrCapable = true;
        }
        if (m_globalHdrEnabled && h->hdrCapable) {
            const ColorImageDescription hdrDesc =
                makeHdrPqImageDescription(h->hdrMaxLuminanceNits, h->hdrMaxFallNits, h->hdrMinLuminanceNits,
                                          h->sdrBrightnessNits, m_wpColorManagement.allocateIdentity());
            if (!m_backend || !m_backend->supportsHdr(id) || m_backend->setOutputHdr(id, true, hdrDesc)) {
                h->hdrEnabled = true;
                h->colorDescription = hdrDesc;
            }
        }
    }

    m_outputDamageRings[bitIndex] = OutputDamageRing{};
    m_outputDamageRings[bitIndex].setBounds(hot.logicalGeometry);
    m_outputSchedulers[bitIndex] = OutputFrameScheduler{};
    m_outputSchedulers[bitIndex].configure(id, hot.refreshMilliHz);
    m_outputSchedulers[bitIndex].pacing = m_backend ? m_backend->framePacing() : FramePacing::VirtualVblank;
    m_outputSchedulers[bitIndex].markDamage();

    if (!m_outputManager.publishOutput(id)) {
        removeOutput(id);
        return {};
    }
    bool createdOrChangedWs = false;
    if (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput) {
        createdOrChangedWs = ensurePerOutputWorkspaces();
    } else if (OutputHot* const oh = m_outputs.hot(id)) {
        oh->activeWorkspace = m_activeWorkspace;
    }
    syncLockBackdrops();
    m_wlrOutputManagement.notifyOutputsChanged();
    m_foreignToplevel.onOutputsChanged();
    m_extWorkspace.notifyWorkspacesChanged();
    if (createdOrChangedWs && m_placementObserver.onWorkspacesUpdated) {
        m_placementObserver.onWorkspacesUpdated(m_placementObserver.userData);
    }
    if (m_observer.onOutputAdded) {
        m_observer.onOutputAdded(m_observer.userData, id, *m_outputs.hot(id), *m_outputs.cold(id));
    }
    if (bindBackend) {
        bindBackend(id);
    }
    if (m_placementObserver.onOutputAdded) {
        m_placementObserver.onOutputAdded(m_placementObserver.userData, id, *m_outputs.hot(id), *m_outputs.cold(id));
    }
    notifyXwaylandOutputsChanged();
    if (m_scriptingObserver.onOutputAdded && !m_shuttingDown) {
        m_scriptingObserver.onOutputAdded(m_scriptingObserver.userData, id);
    }
    if (m_scriptingObserver.onOutputProfileChanged && !m_shuttingDown) {
        m_scriptingObserver.onOutputProfileChanged(m_scriptingObserver.userData, id);
    }
    // The windows return at the end of the scope, when the output has its stored place and scale.
    m_appearedOutputs.push_back(id);
    return id;
}

bool Compositor::resizeOutput(OutputId id, std::int32_t pixelWidth, std::int32_t pixelHeight, double fractionalScale)
{
    OutputHot* const oh = m_outputs.hot(id);
    const OutputCold* const oc = m_outputs.cold(id);
    if (!oh || !oc || pixelWidth <= 0 || pixelHeight <= 0 || pixelWidth > kMaxOutputPixels
        || pixelHeight > kMaxOutputPixels || !std::isfinite(fractionalScale) || fractionalScale < kMinOutputScale
        || fractionalScale > kMaxOutputScale) {
        return false;
    }

    std::int32_t logicalW = logicalSizeFromPixels(pixelWidth, fractionalScale);
    std::int32_t logicalH = logicalSizeFromPixels(pixelHeight, fractionalScale);
    if (isRotated90Or270(oh->transform)) {
        std::swap(logicalW, logicalH);
    }
    const std::int32_t wlScale = wlScaleFromFractional(fractionalScale);
    const RectI newLogical{oh->logicalGeometry.x, oh->logicalGeometry.y, logicalW, logicalH};

    if (oh->pixelWidth == pixelWidth && oh->pixelHeight == pixelHeight
        && std::abs(oh->fractionalScale - fractionalScale) < 1e-4 && oh->logicalGeometry == newLogical) {
        return true;
    }

    oh->pixelWidth = pixelWidth;
    oh->pixelHeight = pixelHeight;
    oh->fractionalScale = fractionalScale;
    oh->wlScale = wlScale;
    oh->logicalGeometry = newLogical;

    if (oh->sceneNode.isValid()) {
        m_scene.setGeometry(oh->sceneNode, newLogical);
    }
    if (oh->bitIndex < 64) {
        m_outputDamageRings[oh->bitIndex].setBounds(newLogical);
        m_outputDamageRings[oh->bitIndex].invalidateAll();
        if (!isOutputHardwareSleeping(id, *oh)) {
            m_outputSchedulers[oh->bitIndex].markDamage();
        }
    }
    markStaticBackdropDirty();

    m_outputManager.notifyOutputUpdated(id);
    m_wlrOutputManagement.notifyOutputsChanged();
    m_extImageCopyCapture.onOutputUpdated(id);
    recomputeOutputLayers(id, /*notifyWorkArea=*/false);
    m_extSessionLock.onOutputResized(id);
    syncLockBackdrops();
    for (const SurfaceId sid : m_surfaces.ids()) {
        const SurfaceHot* const sh = m_surfaces.hot(sid);
        if (sh && sh->committed.mapped) {
            updateSurfacePrimaryOutput(sid);
        }
    }
    relocatePortalsForOutputs();
    clearPendingCornerAndEdgeDwell();
    notifyOutputStateChanged(id);
    notifyXwaylandOutputsChanged();
    return true;
}

OutputId Compositor::outputByName(std::string_view name) const noexcept
{
    if (name.empty()) {
        return {};
    }
    for (const OutputId oid : m_outputs.ids()) {
        if (const OutputCold* const oc = m_outputs.cold(oid); oc && oc->name == name) {
            return oid;
        }
    }
    return {};
}

bool Compositor::setOutputMode(OutputId id, std::int32_t pixelWidth, std::int32_t pixelHeight,
                               std::int32_t refreshMilliHz)
{
    OutputHot* const oh = m_outputs.hot(id);
    const OutputCold* const oc = m_outputs.cold(id);
    if (!oh || !oc || pixelWidth <= 0 || pixelHeight <= 0 || pixelWidth > kMaxOutputPixels
        || pixelHeight > kMaxOutputPixels || refreshMilliHz <= 0) {
        return false;
    }
    const bool refreshChanged = (oh->refreshMilliHz != refreshMilliHz);
    oh->refreshMilliHz = refreshMilliHz;
    if (oh->bitIndex < 64) {
        m_outputSchedulers[oh->bitIndex].configure(id, refreshMilliHz);
    }
    const bool dimsChanged = (oh->pixelWidth != pixelWidth || oh->pixelHeight != pixelHeight);
    if (dimsChanged) {
        return resizeOutput(id, pixelWidth, pixelHeight, oh->fractionalScale);
    }
    if (refreshChanged) {
        m_outputManager.notifyOutputUpdated(id);
        m_wlrOutputManagement.notifyOutputsChanged();
        notifyOutputStateChanged(id);
        notifyXwaylandOutputsChanged();
    }
    return true;
}

bool Compositor::setOutputModes(OutputId id, std::vector<OutputModeInfo> modes)
{
    OutputCold* const oc = m_outputs.cold(id);
    if (!oc) {
        return false;
    }
    if (oc->modes == modes) {
        return true;
    }
    oc->modes = std::move(modes);
    m_wlrOutputManagement.notifyOutputsChanged();
    notifyOutputStateChanged(id);
    notifyXwaylandOutputsChanged();
    return true;
}
bool Compositor::setOutputScale(OutputId id, double fractionalScale)
{
    const OutputHot* const oh = m_outputs.hot(id);
    if (!oh || !std::isfinite(fractionalScale) || fractionalScale < kMinOutputScale
        || fractionalScale > kMaxOutputScale) {
        return false;
    }
    return resizeOutput(id, oh->pixelWidth, oh->pixelHeight, fractionalScale);
}

bool Compositor::setOutputTransform(OutputId id, std::int32_t transform)
{
    OutputHot* const oh = m_outputs.hot(id);
    const OutputCold* const oc = m_outputs.cold(id);
    if (!oh || !oc || transform < 0 || transform > 7) {
        return false;
    }
    if (oh->transform == transform) {
        return true;
    }
    oh->transform = transform;
    std::int32_t logicalW = logicalSizeFromPixels(oh->pixelWidth, oh->fractionalScale);
    std::int32_t logicalH = logicalSizeFromPixels(oh->pixelHeight, oh->fractionalScale);
    if (isRotated90Or270(transform)) {
        std::swap(logicalW, logicalH);
    }
    oh->logicalGeometry.width = logicalW;
    oh->logicalGeometry.height = logicalH;
    if (oh->sceneNode.isValid()) {
        m_scene.setGeometry(oh->sceneNode, oh->logicalGeometry);
    }
    if (oh->bitIndex < 64) {
        m_outputDamageRings[oh->bitIndex].setBounds(oh->logicalGeometry);
        m_outputDamageRings[oh->bitIndex].invalidateAll();
        if (!isOutputHardwareSleeping(id, *oh)) {
            m_outputSchedulers[oh->bitIndex].markDamage();
        }
    }
    markStaticBackdropDirty();
    m_outputManager.notifyOutputUpdated(id);
    m_wlrOutputManagement.notifyOutputsChanged();
    m_extImageCopyCapture.onOutputUpdated(id);
    recomputeOutputLayers(id, /*notifyWorkArea=*/false);
    m_extSessionLock.onOutputResized(id);
    syncLockBackdrops();
    for (const SurfaceId sid : m_surfaces.ids()) {
        if (const SurfaceHot* const sh = m_surfaces.hot(sid); sh && sh->committed.mapped) {
            updateSurfacePrimaryOutput(sid);
        }
    }
    cancelOverviewDrag();
    relocatePortalsForOutputs();
    clearPendingCornerAndEdgeDwell();
    notifyOutputStateChanged(id);
    notifyXwaylandOutputsChanged();
    return true;
}

bool Compositor::setOutputPosition(OutputId id, std::int32_t x, std::int32_t y)
{
    OutputHot* const oh = m_outputs.hot(id);
    const OutputCold* const oc = m_outputs.cold(id);
    if (!oh || !oc) {
        return false;
    }
    if (oh->logicalGeometry.x == x && oh->logicalGeometry.y == y) {
        return true;
    }
    oh->logicalGeometry.x = x;
    oh->logicalGeometry.y = y;
    if (oh->sceneNode.isValid()) {
        m_scene.setGeometry(oh->sceneNode, oh->logicalGeometry);
    }
    if (oh->bitIndex < 64) {
        m_outputDamageRings[oh->bitIndex].setBounds(oh->logicalGeometry);
        m_outputDamageRings[oh->bitIndex].invalidateAll();
        if (!isOutputHardwareSleeping(id, *oh)) {
            m_outputSchedulers[oh->bitIndex].markDamage();
        }
    }
    markStaticBackdropDirty();
    m_outputManager.notifyOutputUpdated(id);
    m_wlrOutputManagement.notifyOutputsChanged();
    m_extImageCopyCapture.onOutputUpdated(id);
    recomputeOutputLayers(id, /*notifyWorkArea=*/false);
    for (const SessionLockSurfaceId lsid : m_sessionLockSurfaces.ids()) {
        const SessionLockSurfaceHot* const lh = m_sessionLockSurfaces.hot(lsid);
        if (lh && lh->active && lh->output == id) {
            if (const SurfaceHot* const sh = m_surfaces.hot(lh->surface)) {
                m_scene.setPosition(sh->containerNode, x, y);
            }
        }
    }
    syncLockBackdrops();
    cancelOverviewDrag();
    relocatePortalsForOutputs();
    clearPendingCornerAndEdgeDwell();
    notifyOutputStateChanged(id);
    notifyXwaylandOutputsChanged();
    // Keep mirroring outputs aligned with their source output's desktop position.
    std::vector<OutputId> mirrorDependents;
    for (const OutputId otherId : m_outputs.ids()) {
        if (otherId == id) {
            continue;
        }
        if (const OutputHot* const otherHot = m_outputs.hot(otherId); otherHot && otherHot->mirrorOf == id) {
            mirrorDependents.push_back(otherId);
        }
    }
    for (const OutputId depId : mirrorDependents) {
        (void)setOutputPosition(depId, x, y);
    }
    return true;
}

bool Compositor::setOutputEnabled(OutputId id, bool enabled)
{
    OutputHot* const oh = m_outputs.hot(id);
    const OutputCold* const oc = m_outputs.cold(id);
    if (!oh || !oc) {
        return false;
    }
    if (oh->enabled == enabled) {
        return true;
    }
    if (!enabled) {
        releaseOutputDirectScanoutPins(id);
        clearOutputStripScrollState(id);
        cancelOverviewDrag();
        m_extImageCopyCapture.onOutputDisabled(id);
    }
    oh->enabled = enabled;
    if (!enabled) {
        if (m_workspaceStream.overviewRenamedOutput == id) {
            setOverviewRenamedWorkspace({});
        }
        if (m_workspaceStream.overviewMenuOutput == id) {
            closeOverviewMenu();
        }
        if (m_workspaceStream.overviewControlsOutput == id) {
            setOverviewControlsFocus({});
        }
        relocatePortalsForOutputs();
    }
    if (oh->bitIndex < 64) {
        m_outputDamageRings[oh->bitIndex].invalidateAll();
        if (!isOutputHardwareSleeping(id, *oh)) {
            m_outputSchedulers[oh->bitIndex].markDamage();
        }
    }
    syncLockBackdrops();
    m_extSessionLock.onOutputAvailabilityChanged();
    m_wlrOutputManagement.notifyOutputsChanged();
    m_foreignToplevel.onOutputsChanged();
    m_extWorkspace.notifyWorkspacesChanged();
    notifyOutputStateChanged(id);
    notifyXwaylandOutputsChanged();
    if (enabled) {
        if (!primaryOutput().isValid()) {
            (void)setOutputPrimary(id); // The primary output went while no other one was on.
        }
        const bool hadHdr = oh->hdrEnabled;
        if (const std::optional<bool> hdr = dueOutputHdr(id)) {
            (void)setOutputHdr(id, *hdr);
        }
        if (hadHdr && oh->hdrEnabled && m_backend && m_backend->supportsHdr(id)) {
            syncBackendOutputHdr(id); // The backend turned the output on without it.
        }
        const OutputChangeScope changes(*this);
        m_appearedOutputs.push_back(id);
    } else {
        m_litOutputWentAway |= oh->powerOn;
        if (m_outputChangeDepth == 0) {
            keepOneOutputLit();
        }
    }
    return true;
}

void Compositor::onHardwareOutputPoweredOff(OutputId id)
{
    const OutputHot* const oh = m_outputs.hot(id);
    if (!oh || oh->bitIndex >= 64) {
        return;
    }
    const std::uint64_t outBit = std::uint64_t{1} << oh->bitIndex;
    for (const SurfaceId sid : m_surfaces.ids()) {
        const SurfaceHot* const sh = m_surfaces.hot(sid);
        SurfaceCold* const sc = m_surfaces.cold(sid);
        if (!sh || !sc || sc->latchedPresentationFeedbacks.empty()) {
            continue;
        }
        bool targetsOnlySleeping = false;
        if (sh->committed.primaryOutput == id) {
            targetsOnlySleeping = true;
        } else if (!sh->committed.primaryOutput.isValid() && (sh->committed.activeOutputsMask & outBit) != 0) {
            bool hasAwakeOutput = false;
            for (const OutputId oid : m_outputs.ids()) {
                if (oid == id) {
                    continue;
                }
                if (const OutputHot* const other = m_outputs.hot(oid); other && other->enabled && other->bitIndex < 64
                    && (sh->committed.activeOutputsMask & (std::uint64_t{1} << other->bitIndex)) != 0
                    && !isOutputHardwareSleeping(oid, *other)) {
                    hasAwakeOutput = true;
                    break;
                }
            }
            targetsOnlySleeping = !hasAwakeOutput;
        }
        if (targetsOnlySleeping) {
            m_wlPresentation.sendDiscarded(sc->latchedPresentationFeedbacks);
            sc->latchedPresentationFeedbacks.clear();
        }
    }
    // No flush here: a request of a client can come to this place, and a flush can destroy that client.
    m_extSessionLock.onOutputAvailabilityChanged();
}

bool Compositor::setOutputPowerMode(OutputId id, bool powerOn)
{
    OutputHot* oh = m_outputs.hot(id);
    if (!oh) {
        return false;
    }
    const auto forgetWaits = [&]() {
        std::erase(m_outputsToTurnOn, id);
        if (powerOn) {
            forgetDarkOutput(id);
        }
    };
    // A later request decides about the output, and not the unlock.
    if (oh->powerOn == powerOn) {
        forgetWaits();
        return true;
    }
    const bool hwPower = m_backend && m_backend->supportsHardwareOutputPower(id);
    const bool prevPowerOn = oh->powerOn;
    const std::uint32_t savedBitIndex = oh->bitIndex;
    std::uint64_t prevServedTickNs = 0;
    std::uint64_t prevVblankAnchorNs = 0;
    bool prevFrameInFlight = false;
    bool prevDamagePending = false;
    bool savedScheduler = false;
    oh->powerOn = powerOn;
    if (powerOn && savedBitIndex < 64) {
        OutputFrameScheduler& sched = m_outputSchedulers[savedBitIndex];
        prevServedTickNs = sched.servedTickNs;
        prevVblankAnchorNs = sched.vblankAnchorNs;
        prevFrameInFlight = sched.frameInFlight;
        prevDamagePending = sched.damagePending;
        savedScheduler = true;
        m_outputDamageRings[savedBitIndex].invalidateAll();
        sched.servedTickNs = 0;
        sched.vblankAnchorNs = 0;
        sched.frameInFlight = false;
        sched.markDamage();
    }
    if (m_backend && !m_backend->setOutputPowerMode(id, powerOn)) {
        if (OutputHot* const rollbackOh = m_outputs.hot(id)) {
            rollbackOh->powerOn = prevPowerOn;
            if (savedScheduler && rollbackOh->bitIndex < 64) {
                OutputFrameScheduler& sched = m_outputSchedulers[rollbackOh->bitIndex];
                sched.servedTickNs = prevServedTickNs;
                sched.vblankAnchorNs = prevVblankAnchorNs;
                sched.frameInFlight = prevFrameInFlight;
                sched.damagePending = prevDamagePending;
            }
        }
        return false;
    }
    forgetWaits();
    oh = m_outputs.hot(id);
    if (!oh) {
        return false;
    }
    if (!powerOn) {
        const bool hasPendingFlip = m_backend && m_backend->hasPendingPageFlip(id);
        if (!hasPendingFlip) {
            onBackendPageFlipDiscarded(id);
            releaseOutputDirectScanoutPins(id);
        }
        m_extImageCopyCapture.onOutputDisabled(id);
        oh = m_outputs.hot(id);
        if (!oh) {
            return false;
        }
        if (oh->bitIndex < 64) {
            m_outputDamageRings[oh->bitIndex].invalidateAll();
            if (hwPower) {
                m_outputSchedulers[oh->bitIndex].damagePending = false;
                m_outputSchedulers[oh->bitIndex].frameCallbackPending = false;
                m_outputSchedulers[oh->bitIndex].frameInFlight = false;
                m_outputSchedulers[oh->bitIndex].vblankAnchorNs = 0;
            } else {
                m_outputSchedulers[oh->bitIndex].markDamage();
            }
        }
        if (hwPower && !hasPendingFlip) {
            onHardwareOutputPoweredOff(id);
        }
    }
    notifyOutputPowerChanged(id, powerOn);
    return true;
}

void Compositor::notifyOutputPowerChanged(OutputId id, bool powerOn)
{
    m_wlrOutputPower.onOutputPowerChanged(id, powerOn);
    if (m_displayPolicyObserver.onOutputPowerChanged) {
        m_displayPolicyObserver.onOutputPowerChanged(m_displayPolicyObserver.userData, id);
    }
}

void Compositor::syncBackendOutputPowerMode(OutputId id, bool powerOn)
{
    OutputHot* oh = m_outputs.hot(id);
    if (!oh || oh->powerOn == powerOn) {
        return;
    }
    if (powerOn) {
        forgetDarkOutput(id);
    }
    const bool hwPower = m_backend && m_backend->supportsHardwareOutputPower(id);
    oh->powerOn = powerOn;
    const bool hasPendingFlip = !powerOn && m_backend && m_backend->hasPendingPageFlip(id);
    if (!powerOn) {
        if (!hasPendingFlip) {
            onBackendPageFlipDiscarded(id);
            releaseOutputDirectScanoutPins(id);
        }
        m_extImageCopyCapture.onOutputDisabled(id);
        oh = m_outputs.hot(id);
        if (!oh) {
            return;
        }
    }
    if (oh->bitIndex < 64) {
        m_outputDamageRings[oh->bitIndex].invalidateAll();
        if (!powerOn && hwPower) {
            m_outputSchedulers[oh->bitIndex].damagePending = false;
            m_outputSchedulers[oh->bitIndex].frameCallbackPending = false;
            m_outputSchedulers[oh->bitIndex].frameInFlight = false;
            m_outputSchedulers[oh->bitIndex].vblankAnchorNs = 0;
        } else {
            if (powerOn) {
                m_outputSchedulers[oh->bitIndex].servedTickNs = 0;
                m_outputSchedulers[oh->bitIndex].vblankAnchorNs = 0;
                m_outputSchedulers[oh->bitIndex].frameInFlight = false;
            }
            m_outputSchedulers[oh->bitIndex].markDamage();
        }
    }
    if (!powerOn && hwPower && !hasPendingFlip) {
        onHardwareOutputPoweredOff(id);
    }
    notifyOutputPowerChanged(id, powerOn);
}

bool Compositor::setOutputAdaptiveSync(OutputId id, bool enabled)
{
    OutputHot* const oh = m_outputs.hot(id);
    if (!oh) {
        return false;
    }
    if (oh->adaptiveSync == enabled) {
        return true;
    }
    oh->adaptiveSync = enabled;
    syncOutputsAdaptiveSync();
    if (oh->bitIndex < 64) {
        m_outputDamageRings[oh->bitIndex].addDamage(oh->logicalGeometry);
        if (!isOutputHardwareSleeping(id, *oh)) {
            m_outputSchedulers[oh->bitIndex].markDamage();
        }
    }
    m_wlrOutputManagement.notifyOutputsChanged();
    notifyXwaylandOutputsChanged();
    if (m_displayPolicyObserver.onDisplayPolicyChanged) {
        m_displayPolicyObserver.onDisplayPolicyChanged(m_displayPolicyObserver.userData);
    }
    if (m_scriptingObserver.onOutputProfileChanged && !m_shuttingDown) {
        m_scriptingObserver.onOutputProfileChanged(m_scriptingObserver.userData, id);
    }
    return true;
}

bool Compositor::setOutputGammaLut(OutputId id, std::vector<std::uint16_t> red, std::vector<std::uint16_t> green,
                                   std::vector<std::uint16_t> blue)
{
    constexpr std::size_t kMaxGammaLutSize = 16384;
    OutputHot* const oh = m_outputs.hot(id);
    OutputCold* const oc = m_outputs.cold(id);
    if (!oh || !oc || red.empty() || red.size() > kMaxGammaLutSize || red.size() != green.size()
        || red.size() != blue.size()) {
        return false;
    }
    if (m_backend && m_backend->supportsHardwareGamma(id)) {
        if (oh->nightLightEnabled) {
            if (!m_backend->setOutputGammaLut(id, red, green, blue)) {
                return false;
            }
        } else {
            (void)m_backend->setOutputGammaLut(id, {}, {}, {});
        }
    }
    oc->gammaRed = std::move(red);
    oc->gammaGreen = std::move(green);
    oc->gammaBlue = std::move(blue);
    ++oh->gammaGeneration;
    if (oh->gammaGeneration == 0) {
        oh->gammaGeneration = 1;
    }
    if (oh->nightLightEnabled && oh->bitIndex < 64) {
        m_outputDamageRings[oh->bitIndex].invalidateAll();
        if (!isOutputHardwareSleeping(id, *oh)) {
            m_outputSchedulers[oh->bitIndex].markDamage();
        }
    }
    return true;
}

bool Compositor::clearOutputGammaLut(OutputId id)
{
    OutputHot* const oh = m_outputs.hot(id);
    OutputCold* const oc = m_outputs.cold(id);
    if (!oh || !oc) {
        return false;
    }
    if (oc->gammaRed.empty() && oc->gammaGreen.empty() && oc->gammaBlue.empty()) {
        return true;
    }
    if (m_backend && m_backend->supportsHardwareGamma(id)) {
        (void)m_backend->setOutputGammaLut(id, {}, {}, {});
    }
    oc->gammaRed.clear();
    oc->gammaGreen.clear();
    oc->gammaBlue.clear();
    ++oh->gammaGeneration;
    if (oh->gammaGeneration == 0) {
        oh->gammaGeneration = 1;
    }
    if (oh->bitIndex < 64) {
        m_outputDamageRings[oh->bitIndex].invalidateAll();
        if (!isOutputHardwareSleeping(id, *oh)) {
            m_outputSchedulers[oh->bitIndex].markDamage();
        }
    }
    return true;
}

bool Compositor::setOutputConfigPath(std::filesystem::path path)
{
    m_outputConfigStore.setPath(std::move(path));
    return m_outputConfigStore.load();
}

bool Compositor::setSessionStorePath(std::filesystem::path path)
{
    return m_xdgSessionManagement.setStorePath(std::move(path));
}

std::string Compositor::currentMonitorSetKey() const
{
    std::vector<OutputIdentity> ids;
    for (const OutputId oid : m_outputs.ids()) {
        if (const OutputCold* const oc = m_outputs.cold(oid)) {
            ids.push_back(OutputIdentity{oc->name, oc->make, oc->model, oc->serial});
        }
    }
    return OutputConfigStore::makeMonitorSetKey(ids);
}

std::optional<StoredOutputEntry> Compositor::currentOutputEntry(OutputId id) const
{
    const OutputHot* const oh = m_outputs.hot(id);
    const OutputCold* const oc = m_outputs.cold(id);
    if (!oh || !oc) {
        return std::nullopt;
    }
    const bool isFollowing = followsMirrorSource(id);
    return StoredOutputEntry{
        .name = oc->name,
        .enabled = oh->enabled,
        .width = oh->pixelWidth,
        .height = oh->pixelHeight,
        .refreshMilliHz = oh->refreshMilliHz,
        .hasPosition = !isFollowing,
        .mirrorOf = isFollowing ? m_outputs.cold(oh->mirrorOf)->name : std::string{},
        .x = oh->logicalGeometry.x,
        .y = oh->logicalGeometry.y,
        .scale = oh->fractionalScale,
        .transform = oh->transform,
        .adaptiveSync = oh->adaptiveSync,
    };
}

bool Compositor::saveCurrentOutputConfigProfile(std::span<const OutputId> turnedOff,
                                                std::span<const OutputChange> chosen)
{
    if (m_outputConfigStore.path().empty() || m_outputs.empty()) {
        return true;
    }
    StoredOutputProfile profile;
    profile.monitorSetKey = currentMonitorSetKey();
    const StoredOutputProfile* const before = m_outputConfigStore.findProfile(profile.monitorSetKey);
    const bool hasNewPrimary = std::ranges::any_of(chosen, &OutputChange::primary);
    for (OutputState& state : revertedOutputStates()) {
        StoredOutputEntry& entry = state.entry;
        const std::span<const StoredOutputEntry> old =
            before ? std::span(before->outputs) : std::span<const StoredOutputEntry>{};
        if (const auto stored = std::ranges::find(old, entry.name, &StoredOutputEntry::name); stored != old.end()) {
            // An output that is off cannot take its stored mode, so the one that it has is no choice of the user.
            if (!entry.enabled && !std::ranges::contains(turnedOff, state.output) && stored->width > 0
                && stored->height > 0) {
                entry.width = stored->width;
                entry.height = stored->height;
                entry.refreshMilliHz = stored->refreshMilliHz;
            }
            entry.vrr = stored->vrr;
            entry.hdr = stored->hdr;
            entry.sdrBrightnessNits = stored->sdrBrightnessNits;
            entry.primary = stored->primary && !hasNewPrimary;
        }
        for (const OutputChange& change : chosen) {
            if (change.output != state.output) {
                continue;
            }
            if (change.vrr) {
                entry.vrr.emplace(state.vrr);
            }
            if (change.hdr) {
                entry.hdr = state.hdr;
            }
            if (change.sdrBrightnessNits) {
                entry.sdrBrightnessNits = state.sdrBrightnessNits;
            }
        }
        entry.primary |= hasNewPrimary && state.output == primaryOutput();
        if (!chosen.empty()) {
            // The output can still have a value of another set of monitors.
            KeptOutputValues kept = keptOutputValues(state.output);
            kept.hasVrr |= entry.vrr.has_value();
            kept.hasHdr |= entry.hdr.has_value();
            kept.hasSdrBrightness |= entry.sdrBrightnessNits.has_value();
            rememberKeptOutputValues(kept);
        }
        profile.outputs.push_back(std::move(entry));
    }
    if (m_outputConfigStore.saveProfile(std::move(profile))) {
        return true;
    }
    reportStoredProblem({}, StoredOutputProblem::NotSaved);
    return false;
}

void Compositor::reportStoredProblem(std::string_view name, StoredOutputProblem problem) const
{
    if (m_outputConfigurationObserver.onStoredProblem) {
        m_outputConfigurationObserver.onStoredProblem(m_outputConfigurationObserver.userData, name, problem);
    }
}

void Compositor::setOutputKeptOn(OutputId id)
{
    if (const OutputId before = std::exchange(m_outputKeptOn, id); before != id) {
        m_outputToLeave = before;
    }
    if (m_outputChangeDepth == 0) {
        reportOutputKeptOn();
        leaveOutputKeptOn();
    }
}

void Compositor::reportOutputKeptOn()
{
    if (!m_outputKeptOn.isValid()) {
        m_outputsKeptOnTold.clear();
        return;
    }
    const OutputHot* const hot = m_outputs.hot(m_outputKeptOn);
    if (!hot || !hot->enabled) {
        return; // It went, or it is not on yet.
    }
    const std::string name = m_outputs.cold(m_outputKeptOn)->name;
    if (!std::ranges::contains(m_outputsKeptOnTold, name)) {
        m_outputsKeptOnTold.push_back(name);
        reportStoredProblem(name, StoredOutputProblem::AllOff);
    }
}

void Compositor::leaveOutputKeptOn()
{
    const OutputHot* const left = m_outputs.hot(m_outputToLeave);
    if (!left || left->enabled) {
        // The hardware can refuse to turn it off while another virtual terminal is active. Without that, it stays on,
        // and only the user turns it off later.
        if (!std::ranges::contains(m_dueOutputConfigurations, m_outputToLeave)) {
            m_outputToLeave = {};
        }
        return;
    }
    OutputId target = primaryOutput();
    if (const OutputHot* const primary = m_outputs.hot(target); !primary || !primary->enabled) {
        const auto enabled = std::ranges::find_if(m_outputs.ids(), [this](OutputId id) {
            return m_outputs.hot(id)->enabled;
        });
        target = enabled != m_outputs.ids().end() ? *enabled : OutputId{};
    }
    if (!target.isValid()) {
        return;
    }
    const OutputId from = std::exchange(m_outputToLeave, OutputId{});
    std::vector<std::pair<ViewId, RectI>> moved;
    for (const ViewId viewId : m_views.ids()) {
        const ViewHot& view = *m_views.hot(viewId);
        if (view.output != from) {
            continue;
        }
        moved.emplace_back(viewId, view.geometry);
        if (!std::ranges::contains(m_outputReturns, viewId, &OutputReturn::view)) {
            OutputReturn& entry = m_outputReturns.emplace_back();
            entry.view = viewId;
            entry.refuge = from;
            entry.refugeGeometry = m_outputs.hot(from)->logicalGeometry;
        }
    }
    returnViewsToOutput(target);
    // Both outputs can cover the same area. A view that keeps its place there still has a new output.
    const bool wasMoving = std::exchange(m_isMovingViewsForOutput, true);
    for (const auto& [viewId, before] : moved) {
        const ViewHot* const view = m_views.hot(viewId);
        if (!view || view->output == from) {
            continue;
        }
        const RectI now = view->geometry;
        m_foreignToplevel.onViewUpdated(viewId);
        if (view->mapped && now == before && m_placementObserver.onViewGeometryChanged) {
            m_placementObserver.onViewGeometryChanged(m_placementObserver.userData, viewId, now);
        }
    }
    m_isMovingViewsForOutput = wasMoving;
}

void Compositor::setOutputConfigurationDue(OutputId id, bool due)
{
    std::erase(m_dueOutputConfigurations, id);
    if (due) {
        m_dueOutputConfigurations.push_back(id);
    }
}

void Compositor::forgetDueOutputConfiguration(OutputId id)
{
    setOutputConfigurationDue(id, false);
    m_storedOutputConfigDue = false;
}

void Compositor::applyDueOutputConfigurations()
{
    const std::vector<OutputId> outputs = std::exchange(m_dueOutputConfigurations, {});
    const bool storedConfigDue = std::exchange(m_storedOutputConfigDue, false);
    const auto isOn = [this](OutputId id) {
        const OutputHot* const hot = m_outputs.hot(id);
        return hot && hot->enabled;
    };
    const bool wasPrimaryLeftOff = !isOn(primaryOutput()) && std::ranges::any_of(m_outputs.ids(), isOn);
    const OutputChangeScope changes(*this);
    if (m_unconfirmedOutputs && m_unconfirmedOutputs->isRevertDue) {
        revertOutputChanges();
    }
    for (const OutputId id : outputs) {
        if (m_outputs.alive(id)) {
            requestOutputConfiguration(id);
        }
    }
    if (storedConfigDue || std::ranges::none_of(m_outputs.ids(), isOn)) {
        (void)applyStoredOutputConfigForCurrentSet();
    }
    // The primary output can go off here before another one is on. The host decides about its role now. One that was
    // off before stays as the user left it.
    if (!wasPrimaryLeftOff && primaryOutput().isValid() && !isOn(primaryOutput())) {
        requestOutputConfiguration(primaryOutput());
    }
}

void Compositor::applyHostToStoredEntries(std::vector<StoredOutputEntry>& entries) const
{
    const auto applyHost = [this, &entries]() {
        for (StoredOutputEntry& entry : entries) {
            if (const OutputId oid = outputByName(entry.name);
                oid.isValid() && m_outputConfigurationObserver.onStoredEntry) {
                m_outputConfigurationObserver.onStoredEntry(m_outputConfigurationObserver.userData, oid, entry);
            }
        }
    };
    applyHost();
    const auto staysOn = [this, &entries](OutputId id) {
        const auto entry = std::ranges::find(entries, m_outputs.cold(id)->name, &StoredOutputEntry::name);
        return entry != entries.end() ? entry->enabled : m_outputs.hot(id)->enabled;
    };
    if (std::ranges::none_of(m_outputs.ids(), staysOn)) {
        // With every output off, the user has no picture to turn one on again.
        for (StoredOutputEntry& entry : entries) {
            entry.enabled = true;
        }
        applyHost();
    }
    openMirrorCircles(entries);
}

void Compositor::openMirrorCircles(std::vector<StoredOutputEntry>& entries) const
{
    for (const StoredOutputEntry& start : entries) {
        StoredOutputEntry* storedLink = nullptr;
        auto entry = std::ranges::find(entries, start.name, &StoredOutputEntry::name);
        for (std::size_t steps = 0; steps < entries.size() && entry != entries.end() && !entry->mirrorOf.empty();
             ++steps) {
            if (!storedLink && !entry->isMirrorOfHost) {
                storedLink = &*entry;
            }
            entry = std::ranges::find(entries, entry->mirrorOf, &StoredOutputEntry::name);
            if (entry == entries.end() || entry->name != start.name) {
                continue;
            }
            if (const OutputHot* const hot = storedLink ? m_outputs.hot(outputByName(storedLink->name)) : nullptr) {
                storedLink->mirrorOf.clear();
                storedLink->hasPosition = true;
                storedLink->x = hot->logicalGeometry.x;
                storedLink->y = hot->logicalGeometry.y;
            }
            break;
        }
    }
}

std::optional<StoredOutputEntry> Compositor::storedOutputEntry(OutputId id) const
{
    const OutputCold* const oc = m_outputs.cold(id);
    const StoredOutputProfile* const profile = m_outputConfigStore.findProfile(currentMonitorSetKey());
    if (!oc || !profile) {
        return std::nullopt;
    }
    const auto stored = std::ranges::find(profile->outputs, oc->name, &StoredOutputEntry::name);
    if (stored == profile->outputs.end()) {
        return std::nullopt;
    }
    StoredOutputEntry entry = *stored;
    if (m_outputConfigurationObserver.onStoredEntry) {
        m_outputConfigurationObserver.onStoredEntry(m_outputConfigurationObserver.userData, id, entry);
    }
    return entry;
}

std::optional<OutputModeInfo> Compositor::storedOutputMode(OutputId id) const
{
    const std::optional<StoredOutputEntry> entry = storedOutputEntry(id);
    if (!entry || entry->width <= 0 || entry->height <= 0) {
        return std::nullopt;
    }
    return outputModeFor(id, entry->width, entry->height, entry->refreshMilliHz);
}

bool Compositor::commitStoredEntries(std::span<const StoredOutputEntry> entries, bool commit)
{
    if (!m_backend) {
        return true;
    }
    std::vector<OutputConfigProposal> proposals;
    proposals.reserve(entries.size());
    for (const StoredOutputEntry& e : entries) {
        const OutputId oid = outputByName(e.name);
        if (!oid.isValid()) {
            continue;
        }
        const OutputHot& hot = *m_outputs.hot(oid);
        if (hot.enabled == e.enabled
            && (!e.enabled
                || (hot.pixelWidth == e.width && hot.pixelHeight == e.height && hot.refreshMilliHz == e.refreshMilliHz
                    && hot.adaptiveSync == e.adaptiveSync))) {
            continue; // The hardware has it already.
        }
        OutputConfigProposal prop;
        prop.output = oid;
        prop.enabled = e.enabled;
        if (e.enabled) {
            prop.hasMode = (e.width > 0 && e.height > 0);
            prop.width = e.width;
            prop.height = e.height;
            prop.refreshMilliHz = e.refreshMilliHz;
            prop.hasPosition = e.hasPosition;
            prop.x = e.x;
            prop.y = e.y;
            prop.hasTransform = e.transform >= 0;
            prop.transform = e.transform;
            prop.hasScale = e.scale > 0.0;
            prop.scale = e.scale;
            prop.hasAdaptiveSync = true;
            prop.adaptiveSync = e.adaptiveSync;
        }
        proposals.push_back(prop);
    }
    return proposals.empty() || m_backend->applyOutputConfiguration(proposals, commit);
}

bool Compositor::turnOnWithOtherModes(std::vector<StoredOutputEntry>& entries)
{
    const auto useMode = [](StoredOutputEntry& entry, const OutputModeInfo& mode) {
        entry.width = mode.width;
        entry.height = mode.height;
        entry.refreshMilliHz = mode.refreshMilliHz;
        entry.adaptiveSync = false;
    };
    // The mode that each monitor asks for is the most probable one to work.
    std::vector<StoredOutputEntry*> wanted;
    for (StoredOutputEntry& entry : entries) {
        if (const OutputId oid = outputByName(entry.name); oid.isValid() && entry.enabled) {
            useMode(entry, preferredOutputMode(oid));
            wanted.push_back(&entry);
        }
    }
    if (commitStoredEntries(entries)) {
        return true;
    }
    // One monitor that does not work, or too many for the hardware, must not keep all of them off.
    bool isOneOn = false;
    for (StoredOutputEntry* const entry : wanted) {
        entry->enabled = commitStoredEntries({entry, 1});
        isOneOn |= entry->enabled;
    }
    for (StoredOutputEntry* const entry : wanted) {
        if (isOneOn) {
            break;
        }
        const std::vector<OutputModeInfo> modes = m_outputs.cold(outputByName(entry->name))->modes;
        entry->enabled = true;
        isOneOn = std::ranges::any_of(modes, [&](const OutputModeInfo& mode) {
            useMode(*entry, mode);
            return commitStoredEntries({entry, 1});
        });
        entry->enabled = isOneOn;
    }
    return isOneOn;
}

bool Compositor::applyStoredOutputConfigForCurrentSet()
{
    if (m_outputs.empty()) {
        return false;
    }
    m_storedOutputConfigDue = false;
    std::vector<StoredOutputEntry> entries;
    const StoredOutputProfile* const profile = m_outputConfigStore.findProfile(currentMonitorSetKey());
    if (profile) {
        entries = profile->outputs;
    }
    // A new set has no entry, and a damaged one can miss some.
    for (const OutputId oid : m_outputs.ids()) {
        std::optional<StoredOutputEntry> entry = currentOutputEntry(oid);
        if (entry && !std::ranges::contains(entries, entry->name, &StoredOutputEntry::name)) {
            entries.push_back(std::move(*entry));
        }
    }
    // In a new set, the monitor that was on can be the one that went.
    if (!profile && std::ranges::any_of(entries, &StoredOutputEntry::enabled)) {
        return false;
    }
    applyHostToStoredEntries(entries);
    // One monitor that does not have its stored size must not keep the others from their configuration.
    std::vector<std::string> outputsWithoutMode;
    for (StoredOutputEntry& e : entries) {
        const OutputId oid = outputByName(e.name);
        if (!oid.isValid() || !e.enabled) {
            continue;
        }
        const OutputModeInfo mode = outputModeFor(oid, e.width, e.height, e.refreshMilliHz);
        if (mode.width != e.width || mode.height != e.height) {
            outputsWithoutMode.push_back(e.name);
        }
        e.width = mode.width;
        e.height = mode.height;
        e.refreshMilliHz = mode.refreshMilliHz;
    }
    if (!commitStoredEntries(entries)) {
        m_storedOutputConfigDue = true;
        if (!m_backend->canConfigureOutputs()) {
            return false;
        }
        reportStoredProblem({}, StoredOutputProblem::Refused);
        const bool isOneOn = std::ranges::any_of(m_outputs.ids(), [this](OutputId id) {
            return m_outputs.hot(id)->enabled;
        });
        if (isOneOn) {
            // The refusal is about the modes. The host left these values to this function.
            applyKeptOutputValues(entries);
            return false;
        }
        if (!turnOnWithOtherModes(entries)) {
            return false;
        }
    }
    for (const std::string& name : outputsWithoutMode) {
        reportStoredProblem(name, StoredOutputProblem::ModeMissing);
    }
    const OutputChangeScope changes(*this);
    applyStoredEntries(entries);
    applyKeptOutputValues(entries);
    if (const auto kept = std::ranges::find_if(entries, &StoredOutputEntry::isKeptOn); kept != entries.end()) {
        setOutputKeptOn(outputByName(kept->name));
    }
    return true;
}

void Compositor::applyStoredEntries(std::span<const StoredOutputEntry> entries)
{
    const OutputChangeScope changes(*this);
    // The rule for new outputs can have made other links, also the reverse of a stored one. All of them end first, so
    // that no output moves with a source that it does not have, and no stored link closes a circle.
    for (const StoredOutputEntry& e : entries) {
        const OutputHot* const hot = m_outputs.hot(outputByName(e.name));
        const OutputCold* const source = hot ? m_outputs.cold(hot->mirrorOf) : nullptr;
        if (source && source->name != e.mirrorOf && (e.hasPosition || !e.mirrorOf.empty())) {
            (void)setOutputMirror(outputByName(e.name), OutputId{});
        }
    }
    for (const StoredOutputEntry& e : entries) {
        const OutputId oid = outputByName(e.name);
        if (!oid.isValid()) {
            continue;
        }
        (void)setOutputEnabled(oid, e.enabled);
        if (e.enabled) {
            (void)setOutputMode(oid, e.width, e.height, e.refreshMilliHz);
        }
        // An output that is off gets the rest too, so that it has its values when a tool turns it on.
        (void)setOutputTransform(oid, e.transform);
        (void)setOutputScale(oid, e.scale);
        if (e.hasPosition) {
            (void)setOutputPosition(oid, e.x, e.y);
        }
        (void)setOutputAdaptiveSync(oid, e.adaptiveSync);
    }
    for (const StoredOutputEntry& e : entries) {
        const OutputId oid = outputByName(e.name);
        const OutputHot* const hot = m_outputs.hot(oid);
        if (!hot) {
            continue;
        }
        if (const OutputId source = outputByName(e.mirrorOf);
            source.isValid() && (hot->mirrorOf != source || !followsMirrorSource(oid))) {
            (void)setOutputMirror(oid, OutputId{});
            (void)setOutputMirror(oid, source);
        }
    }
    // The commit gave the backend the stored flag, but a VRR mode of the host decides over it.
    syncOutputsAdaptiveSync();
}

void Compositor::attachDragIconNode(SurfaceId surfaceId)
{
    const SurfaceHot* const hot = m_surfaces.hot(surfaceId);
    if (!hot || !hot->containerNode.isValid() || !m_layerOverlay.isValid()) {
        return;
    }
    const NodeId nodeId = hot->containerNode;
    m_scene.reparent(nodeId, m_layerOverlay);
    m_scene.setPosition(nodeId, static_cast<std::int32_t>(std::floor(m_input.pointerX())),
                        static_cast<std::int32_t>(std::floor(m_input.pointerY())));
    m_scene.setEnabled(nodeId, true);
    // A commit from before the start had no role yet, so it left the content hidden.
    m_scene.setEnabled(hot->contentNode, hot->committed.mapped);
    damageAllOutputs();
}

void Compositor::onWlOutputResourceBound(OutputId /*outputId*/, wl_resource* /*outputRes*/)
{
    m_foreignToplevel.onOutputsChanged();
    m_extWorkspace.notifyWorkspacesChanged();
}

void Compositor::onWlOutputResourceDestroyed(wl_resource* outputRes)
{
    m_foreignToplevel.onWlOutputResourceDestroyed(outputRes);
    m_extWorkspace.onWlOutputResourceDestroyed(outputRes);
}

bool Compositor::removeOutput(OutputId id)
{
    const OutputHot* h = m_outputs.hot(id);
    if (!h) {
        return false;
    }
    std::string removedOutputName;
    if (const OutputCold* const oc = m_outputs.cold(id)) {
        removedOutputName = oc->name;
    }
    if (const ViewHot* const grabbed = m_views.hot(m_interactiveGrab.view); !m_shuttingDown && grabbed
        && (grabbed->output == id || m_interactiveGrab.startOutput == id) && m_interactiveGrab.portalId == 0) {
        // The grab holds coordinates of this output, or a cancel would go back to it.
        endInteractiveGrab(/*cancelled=*/true);
        h = m_outputs.hot(id);
    }
    releaseOutputDirectScanoutPins(id);
    m_wpColorManagement.onOutputRemoved(id);
    m_extImageCopyCapture.onOutputRemoved(id);
    if (m_observer.onOutputRemoved) {
        m_observer.onOutputRemoved(m_observer.userData, id);
    }
    if (m_pointerObserver.onOutputRemoved) {
        m_pointerObserver.onOutputRemoved(m_pointerObserver.userData, id);
    }
    setPointerForceSoftwareCursor(id, false);
    setPointerTrailActive(id, false);
    if (m_placementObserver.onOutputAboutToBeRemoved) {
        m_placementObserver.onOutputAboutToBeRemoved(m_placementObserver.userData, id);
    }
    const std::uint32_t bitIndex = h->bitIndex;
    const NodeId sceneNode = h->sceneNode;
    const bool wasPrimary = h->primary;
    const std::uint64_t bit = bitIndex < 64 ? (std::uint64_t{1} << bitIndex) : 0;
    if (bitIndex < 64) {
        m_lockedFlipMask &= ~bit;
        m_lockedFrameDiscards[bitIndex] = 0;
        m_lockedFrameFailures[bitIndex] = {};
    }

    // Clear any mirror links pointing to the removed output and promote a replacement primary if needed.
    OutputId nextPrimaryCandidate;
    std::vector<OutputId> modifiedSurvivors;
    for (const OutputId otherId : m_outputs.ids()) {
        if (otherId == id) {
            continue;
        }
        if (OutputHot* const oh = m_outputs.hot(otherId)) {
            if (oh->mirrorOf == id) {
                oh->mirrorOf = OutputId{};
                modifiedSurvivors.push_back(otherId);
            }
            if (wasPrimary && !nextPrimaryCandidate.isValid() && oh->enabled) {
                nextPrimaryCandidate = otherId;
            }
        }
    }
    if (wasPrimary && nextPrimaryCandidate.isValid()) {
        if (OutputHot* const nh = m_outputs.hot(nextPrimaryCandidate)) {
            nh->primary = true;
            if (std::find(modifiedSurvivors.begin(), modifiedSurvivors.end(), nextPrimaryCandidate)
                == modifiedSurvivors.end()) {
                modifiedSurvivors.push_back(nextPrimaryCandidate);
            }
        }
    }

    // Emit wl_surface.leave to every surface currently tracking this output before
    // unpublishing the wl_output global.
    for (const SurfaceId sid : m_surfaces.ids()) {
        SurfaceHot* const sh = m_surfaces.hot(sid);
        const SurfaceCold* const sc = m_surfaces.cold(sid);
        if (!sh) {
            continue;
        }
        if (bit != 0 && (sh->committed.activeOutputsMask & bit) != 0) {
            sh->committed.activeOutputsMask &= ~bit;
            if (sc && sc->resource) {
                wl_client* const client = wl_resource_get_client(sc->resource);
                for (wl_resource* outRes : m_outputManager.outputResourcesForClient(id, client)) {
                    wl_surface_send_leave(sc->resource, outRes);
                }
            }
        }
        if (sh->committed.primaryOutput == id) {
            sh->committed.primaryOutput = {};
        }
    }

    // Close and unmap any layer surfaces bound to this output before unpublishing it.
    bool closedAnyLayer = false;
    for (const LayerSurfaceId lsid : m_layerSurfaces.ids()) {
        if (LayerSurfaceHot* const lh = m_layerSurfaces.hot(lsid); lh && lh->output == id) {
            closedAnyLayer = true;
            const SurfaceId surfId = lh->surface;
            lh->output = {};
            m_wlrLayerShell.sendClosed(lsid);
            std::vector<XdgPopupId> childPopups;
            for (const XdgPopupId popId : m_xdgPopups.ids()) {
                if (const XdgPopupHot* const pop = m_xdgPopups.hot(popId); pop && pop->parentLayerSurface == lsid) {
                    childPopups.push_back(popId);
                }
            }
            for (const XdgPopupId popId : childPopups) {
                m_xdgShell.sendPopupDone(popId);
                if (XdgPopupHot* const pop = m_xdgPopups.hot(popId)) {
                    pop->parentLayerSurface = {};
                    if (SurfaceHot* const popSurf = m_surfaces.hot(pop->surface)) {
                        m_wlSeat.onSurfaceUnmapped(pop->surface);
                        popSurf->committed.mapped = false;
                        m_scene.setEnabled(popSurf->containerNode, false);
                        m_scene.setEnabled(popSurf->contentNode, false);
                        m_scene.reparent(popSurf->containerNode, m_scene.root());
                        clearSurfaceOutputs(pop->surface);
                    }
                }
            }
            if (SurfaceHot* const sh = m_surfaces.hot(surfId)) {
                m_wlSeat.onSurfaceUnmapped(surfId);
                sh->committed.mapped = false;
                m_scene.setEnabled(sh->containerNode, false);
                m_scene.setEnabled(sh->contentNode, false);
                clearSurfaceOutputs(surfId);
            }
        }
    }
    bool unmappedAnyLock = false;
    for (const SessionLockSurfaceId lsid : m_sessionLockSurfaces.ids()) {
        if (SessionLockSurfaceHot* const lh = m_sessionLockSurfaces.hot(lsid); lh && lh->output == id) {
            unmappedAnyLock = true;
            const SurfaceId surfId = lh->surface;
            lh->output = {};
            lh->active = false;
            if (SessionLockSurfaceCold* const lc = m_sessionLockSurfaces.cold(lsid)) {
                lc->pendingConfigures.clear();
            }
            if (SurfaceHot* const sh = m_surfaces.hot(surfId)) {
                m_wlSeat.onSurfaceUnmapped(surfId);
                sh->committed.mapped = false;
                m_scene.setEnabled(sh->containerNode, false);
                m_scene.setEnabled(sh->contentNode, false);
                m_scene.reparent(sh->containerNode, m_scene.root());
                clearSurfaceOutputs(surfId);
            }
        }
    }

    destroyGhostsForOutput(id);
    if (m_pendingHotCornerOutput == id) {
        m_pendingHotCorner = HotCornerSlot::None;
        m_pendingHotCornerOutput = OutputId{};
        m_pendingHotCornerDeadlineNs = 0;
    }
    if (m_latchedHotCornerOutput == id) {
        m_latchedHotCorner = HotCornerSlot::None;
        m_latchedHotCornerOutput = OutputId{};
    }
    if (m_pendingDndEdgeOutput == id) {
        m_pendingDndEdgeActive = false;
        m_dndEdgeLatched = false;
        m_pendingDndEdgeOutput = OutputId{};
        m_pendingDndEdgeDeadlineNs = 0;
    }
    m_outputManager.unpublishOutput(id);
    m_wlrOutputPower.onOutputRemoved(id);
    m_wlrGammaControl.onOutputRemoved(id);
    if (sceneNode.isValid()) {
        m_scene.destroyNode(sceneNode);
    }
    const OutputHot removedOutput = *h;
    m_outputs.erase(id);
    forgetDarkOutput(id);
    std::erase_if(m_keptOutputValues, [id](const KeptOutputValues& values) {
        return values.output == id;
    });
    // When only outputs that are off are left, one of them keeps the views until another output comes or goes on.
    OutputId fallbackOutput = m_outputs.empty() ? OutputId{} : m_outputs.ids().front();
    for (const OutputId oid : m_outputs.ids()) {
        if (const OutputHot* const oh = m_outputs.hot(oid); oh && oh->enabled) {
            fallbackOutput = oid;
            break;
        }
    }
    bool migratedWorkspaces = false;
    if (m_workspaceStream.mode == WorkspaceStreamMode::SwitchSlide && m_workspaceStream.slideOutput == id) {
        destroyMotionTrack(m_workspaceStream.motionTrackId);
        m_workspaceStream.mode =
            m_workspaceStream.overviewActive ? WorkspaceStreamMode::Overview : WorkspaceStreamMode::None;
        m_workspaceStream.slideOutput = {};
        m_workspaceStream.fromWorkspace = {};
        m_workspaceStream.toWorkspace = {};
        m_workspaceStream.progress = 1.0f;
    }
    if (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput) {
        OutputHot* const fallbackOh = fallbackOutput.isValid() ? m_outputs.hot(fallbackOutput) : nullptr;
        bool fallbackHasActive =
            fallbackOh && fallbackOh->activeWorkspace.isValid() && m_workspaces.alive(fallbackOh->activeWorkspace);
        for (const WorkspaceId wid : m_workspaceOrder) {
            WorkspaceHot* const wh = m_workspaces.hot(wid);
            if (!wh || wh->output != id) {
                continue;
            }
            wh->output = fallbackOutput;
            migratedWorkspaces = true;
            if (fallbackOh && !fallbackHasActive) {
                fallbackOh->activeWorkspace = wid;
                wh->active = true;
                fallbackHasActive = true;
            } else if (!fallbackOh) {
                wh->active = (wid == m_activeWorkspace);
            } else {
                wh->active = false;
            }
        }
        if (migratedWorkspaces) {
            renumberWorkspaces();
        }
        if (fallbackOh && fallbackOh->activeWorkspace.isValid()) {
            m_activeWorkspace = fallbackOh->activeWorkspace;
        }
    }
    syncLockBackdrops();
    m_extSessionLock.onOutputAvailabilityChanged();
    m_wlrOutputManagement.notifyOutputsChanged();
    m_extWorkspace.notifyWorkspacesChanged();
    if (migratedWorkspaces && m_placementObserver.onWorkspacesUpdated) {
        m_placementObserver.onWorkspacesUpdated(m_placementObserver.userData);
    }
    if (bitIndex < 64) {
        if (!m_pendingFlipFeedbacks[bitIndex].empty()) {
            m_wlPresentation.sendDiscarded(m_pendingFlipFeedbacks[bitIndex]);
            m_pendingFlipFeedbacks[bitIndex].clear();
        }
        m_outputDamageRings[bitIndex] = OutputDamageRing{};
        m_outputSchedulers[bitIndex] = OutputFrameScheduler{};
        m_usedOutputBits &= ~bit;
        m_fullscreenOutputBits &= ~bit;
        // The next new output can get this bit.
        for (LayoutCrossfadeState& cf : m_layoutCrossfades) {
            cf.leftOutputs &= ~bit;
        }
        for (const GhostId ghost : m_ghosts.ids()) {
            m_ghosts.hot(ghost)->uncroppedOutputs &= ~bit;
        }
    }

    for (const SurfaceId sid : m_surfaces.ids()) {
        const SurfaceHot* const sh = m_surfaces.hot(sid);
        if (sh && sh->committed.mapped && !sh->committed.primaryOutput.isValid()) {
            updateSurfacePrimaryOutput(sid);
        }
    }
    m_wpColorManagement.syncAllSurfaceFeedbackPreferred();
    struct Orphan
    {
        ViewId view;
        RectI from; ///< The output that its places are on.
        bool onlyNewOutput = false; ///< It goes to its new output, also when another one shows its place.
    };
    std::vector<Orphan> orphans;
    const bool oneRow = m_workspaceConfig.mode != WorkspaceSwitchMode::PerOutput;
    for (const ViewId vid : m_views.ids()) {
        ViewHot* const vh = m_views.hot(vid);
        if (!vh || shownTabFor(vid) != vid) {
            continue;
        }
        const OutputId homeId = vh->fullscreenHomeOutput;
        const OutputHot* const home = m_outputs.hot(homeId);
        const OutputCold* const homeCold = m_outputs.cold(homeId);
        if (homeId.isValid() && !home) {
            vh->fullscreenHomeOutput = {};
        }
        if (vh->output != id) {
            if (homeId == id && !m_shuttingDown) {
                // The view is fullscreen on another output. It keeps that one until its home comes back.
                orphans.push_back({.view = vid, .from = removedOutput.logicalGeometry});
                rememberOutputOfView(vid, id, removedOutputName, removedOutput.logicalGeometry, /*homeOnly=*/true);
            }
        } else if (oneRow && home && homeCold) {
            // A client made the view fullscreen here, so its own output is the home and not this one.
            vh->output = home->enabled ? homeId : fallbackOutput;
            vh->fullscreenHomeOutput = {};
            if (!m_shuttingDown) {
                orphans.push_back({.view = vid,
                                   .from = home->enabled ? removedOutput.logicalGeometry : home->logicalGeometry,
                                   .onlyNewOutput = true});
                if (!home->enabled) {
                    rememberOutputOfView(vid, homeId, homeCold->name, home->logicalGeometry, /*homeOnly=*/true);
                }
            }
        } else {
            // Another output can cover the same area.
            const OutputId covering = oneRow ? outputForFrame(vh->geometry) : OutputId{};
            vh->output = covering.isValid() ? covering : fallbackOutput;
            if (!m_shuttingDown) {
                orphans.push_back({.view = vid, .from = removedOutput.logicalGeometry});
                rememberOutputOfView(vid, id, removedOutputName, removedOutput.logicalGeometry);
            }
            if (!oneRow) {
                syncViewVisibility(vid);
            }
        }
    }
    // A hidden tab does not follow the moves of its group, so the shown tab tells where the group is.
    std::vector<ViewId> regrouped;
    for (const ViewId vid : m_views.ids()) {
        const ViewId shown = shownTabFor(vid);
        ViewHot* const vh = m_views.hot(vid);
        const ViewHot* const shownHot = m_views.hot(shown);
        if (!vh || !shownHot || shown == vid) {
            continue;
        }
        if (vh->output == id || !m_outputs.alive(vh->fullscreenHomeOutput)) {
            vh->fullscreenHomeOutput = {};
        }
        const bool moves = vh->output == id;
        if (moves) {
            vh->output = shownHot->output;
            const ViewCold* const shownCold = m_views.cold(shown);
            ViewCold* const vc = m_views.cold(vid);
            if (!oneRow && shownCold && vc && vh->workspace != shownHot->workspace) {
                vh->workspace = shownHot->workspace;
                vh->hasPinnedWorkspaces = shownHot->hasPinnedWorkspaces;
                vc->pinnedWorkspaces = shownCold->pinnedWorkspaces;
                regrouped.push_back(vid);
            }
        }
        if (!m_shuttingDown) {
            if (moves) {
                orphans.push_back({.view = vid, .from = removedOutput.logicalGeometry, .onlyNewOutput = true});
            }
            shareOutputReturn(vid, shown);
        }
        if (moves && !oneRow) {
            syncViewVisibility(vid);
        }
    }
    if (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput) {
        syncGhostVisibility();
        if (m_input.activeView().isValid() && !isViewVisibleOnActiveWorkspace(m_input.activeView())) {
            focusTopmostMappedView();
        }
    }
    if (migratedWorkspaces) {
        damageAllOutputs();
    }
    m_foreignToplevel.onOutputsChanged();
    if (unmappedAnyLock && m_sessionLocked) {
        focusLockSurface();
    } else if (closedAnyLayer) {
        updateLayerKeyboardFocus();
    }
    clearOutputStripScrollState(id);
    if (m_workspaceStream.overviewRenamedOutput == id) {
        setOverviewRenamedWorkspace({});
    }
    if (m_workspaceStream.overviewMenuOutput == id) {
        closeOverviewMenu();
    }
    if (m_workspaceStream.overviewControlsOutput == id) {
        setOverviewControlsFocus({});
    }
    cancelOverviewDrag();
    relocatePortalsForOutputs();
    if (migratedWorkspaces && !m_shuttingDown) {
        // The output gets its own number of workspaces again when it returns.
        trimFixedWorkspaces();
    }
    if (m_motionHooks.onOutputRemoved) {
        m_motionHooks.onOutputRemoved(m_motionHooks.userData, id);
    }
    if (m_placementObserver.onOutputRemoved) {
        m_placementObserver.onOutputRemoved(m_placementObserver.userData, id);
    }
    notifyXwaylandOutputsChanged();
    // The observers know the new output of the views by now, so they do not take this for a move by the user.
    for (const Orphan& orphan : orphans) {
        bringViewFromRemovedOutput(orphan.view, orphan.from, orphan.onlyNewOutput);
    }
    if (m_placementObserver.onViewStateChanged && !m_shuttingDown) {
        for (const ViewId vid : regrouped) {
            if (m_views.alive(vid)) {
                m_placementObserver.onViewStateChanged(m_placementObserver.userData, vid);
            }
        }
    }
    if (m_scriptingObserver.onOutputRemoved && !m_shuttingDown) {
        m_scriptingObserver.onOutputRemoved(m_scriptingObserver.userData, id, removedOutputName);
    }
    if (m_scriptingObserver.onOutputProfileChanged && !m_shuttingDown) {
        m_scriptingObserver.onOutputProfileChanged(m_scriptingObserver.userData, OutputId{});
    }
    for (const OutputId survId : modifiedSurvivors) {
        notifyOutputStateChanged(survId);
    }
    m_litOutputWentAway |= removedOutput.enabled && removedOutput.powerOn;
    if (m_outputChangeDepth == 0) {
        keepOneOutputLit();
    }
    if (wasPrimary && nextPrimaryCandidate.isValid() && !m_placementObserver.onOutputUpdated
        && m_displayPolicyObserver.onDisplayPolicyChanged) {
        m_displayPolicyObserver.onDisplayPolicyChanged(m_displayPolicyObserver.userData);
    }
    return true;
}

SurfaceId Compositor::surfaceIdFromResource(wl_resource* resource) const noexcept
{
    return m_wlCompositor.surfaceIdFromResource(resource);
}

SurfaceId Compositor::createSurface(wl_resource* resource)
{
    SurfaceHot hot;
    hot.containerNode = m_scene.createNode(NodeKind::Layer, m_scene.root(), "surface-container");
    hot.contentNode = m_scene.createNode(NodeKind::Surface, hot.containerNode, "surface");
    m_scene.setEnabled(hot.containerNode, false);
    m_scene.setEnabled(hot.contentNode, false);

    SurfaceCold cold;
    cold.resource = resource;

    const SurfaceId id = m_surfaces.emplace(hot, std::move(cold));
    if (SurfaceHot* const h = m_surfaces.hot(id)) {
        m_scene.setSurface(h->contentNode, id);
    }
    return id;
}

void Compositor::destroySurface(SurfaceId id)
{
    SurfaceHot* const h = m_surfaces.hot(id);
    SurfaceCold* const sc = m_surfaces.cold(id);
    if (!h || !sc) {
        return;
    }

    const NodeId containerNode = h->containerNode;
    const SubsurfaceId ownSubsurface = h->subsurface;
    const XdgSurfaceId ownXdgSurface = h->xdgSurface;
    const LayerSurfaceId ownLayerSurface = h->layerSurface;
    // A subsurface surface leaves the tree of its root, with all of its own subsurfaces.
    const SurfaceId treeRoot = rootSurfaceOf(id);
    const SessionLockSurfaceId ownLockSurface = h->lockSurface;
    const BufferId committedBuffer = h->committed.buffer;
    if (h->committed.mapped) {
        damageGlobalRect(m_scene.globalGeometry(h->contentNode));
    }
    // Capture any close ghost BEFORE onSurfaceDestroyed erases GPU textures,
    // detaches XWayland views, or orphans child subsurfaces.
    if (ownXdgSurface.isValid()) {
        if (const XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(ownXdgSurface)) {
            if (const XdgToplevelHot* const tl = m_xdgToplevels.hot(xdg->toplevel)) {
                if (const ViewHot* const vh = m_views.hot(tl->view); vh && vh->mapped) {
                    (void)spawnCloseGhostIfEligible(tl->view);
                }
            }
        }
    } else if (h->xwaylandView.isValid()) {
        const ViewId xwView = h->xwaylandView;
        if (const ViewHot* const vh = m_views.hot(xwView); vh && vh->mapped) {
            setXwaylandViewMapped(xwView, false);
        }
    }
    if (m_observer.onSurfaceDestroyed) {
        m_observer.onSurfaceDestroyed(m_observer.userData, id);
    }
    m_wlSeat.onSurfaceDestroyed(id);
    m_textInputMethod.onSurfaceDestroyed(id);
    m_wlPointerGestures.onSurfaceDestroyed(id);
    m_wlTabletV2.onSurfaceDestroyed(id);
    m_wlDataDevice.onSurfaceDestroyed(id);
    m_xwaylandShell.onSurfaceDestroyed(id);
    if (h->xwaylandView.isValid()) {
        if (ViewHot* const vh = m_views.hot(h->xwaylandView); vh && vh->surface == id) {
            vh->surface = {};
        }
        h->xwaylandView = {};
    }
    h->xwaylandOverrideRedirect = false;
    if (m_xwaylandHooks.onSurfaceDestroyed) {
        m_xwaylandHooks.onSurfaceDestroyed(m_xwaylandHooks.userData, id);
    }
    for (std::uint32_t bit = 0; bit < 64; ++bit) {
        auto& st = m_outputScanoutStates[bit];
        if (st.candidateSurface == id) {
            st.candidateSurface = {};
            st.debounceCounter = 0;
        }
        if (st.feedbackSurface == id) {
            st.feedbackSurface = {};
            st.feedbackActive = false;
        }
    }

    // Detach and unmap child subsurfaces before destroying this surface's containerNode.
    std::vector<SurfaceId> orphanedSubsurfaces;
    for (const SubsurfaceId subId : m_subsurfaces.ids()) {
        SubsurfaceHot* const sub = m_subsurfaces.hot(subId);
        if (!sub || sub->parentSurface != id) {
            continue;
        }
        sub->parentSurface = {};
        if (SurfaceHot* const childSurf = m_surfaces.hot(sub->surface)) {
            m_wlSeat.onSurfaceUnmapped(sub->surface);
            childSurf->committed.mapped = false;
            m_scene.setEnabled(childSurf->containerNode, false);
            m_scene.setEnabled(childSurf->contentNode, false);
            m_scene.reparent(childSurf->containerNode, m_scene.root());
            clearSurfaceOutputs(sub->surface);
            orphanedSubsurfaces.push_back(sub->surface);
        }
    }

    // Dismiss child popups attached to this xdg_surface before tearing down the container.
    if (ownXdgSurface.isValid()) {
        std::vector<XdgPopupId> childPopups;
        for (const XdgPopupId popId : m_xdgPopups.ids()) {
            const XdgPopupHot* const pop = m_xdgPopups.hot(popId);
            if (pop && pop->parentXdgSurface == ownXdgSurface) {
                childPopups.push_back(popId);
            }
        }
        for (const XdgPopupId popId : childPopups) {
            m_xdgShell.sendPopupDone(popId);
            if (XdgPopupHot* const pop = m_xdgPopups.hot(popId)) {
                pop->parentXdgSurface = {};
                if (SurfaceHot* const popSurf = m_surfaces.hot(pop->surface)) {
                    m_wlSeat.onSurfaceUnmapped(pop->surface);
                    popSurf->committed.mapped = false;
                    m_scene.setEnabled(popSurf->containerNode, false);
                    m_scene.setEnabled(popSurf->contentNode, false);
                    m_scene.reparent(popSurf->containerNode, m_scene.root());
                    clearSurfaceOutputs(pop->surface);
                }
            }
        }

        ViewId unmappedView;
        if (const XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(ownXdgSurface)) {
            if (const XdgToplevelHot* const tl = m_xdgToplevels.hot(xdg->toplevel)) {
                if (ViewHot* const vh = m_views.hot(tl->view)) {
                    if (vh->mapped) {
                        unmappedView = tl->view;
                    }
                    if (!vh->ssdBounds.isEmpty()) {
                        damageGlobalRect(vh->ssdBounds);
                        vh->ssdBounds = RectI{};
                    }
                    vh->mapped = false;
                    vh->croppedLateClient = false;
                    vh->cropExpectedSerial = 0;
                    setViewContentClipped(*vh, false);
                    m_scene.setEnabled(vh->viewRootNode, false);
                }
            }
        }
        if (unmappedView.isValid()) {
            releaseUnmappedView(unmappedView);
            if (const ViewHot* const uvh = m_views.hot(unmappedView); uvh && uvh->toplevel.isValid()) {
                m_xdgSessionManagement.onToplevelUnmapped(uvh->toplevel);
                m_wlDataDevice.onToplevelUnmappedOrDestroyed(uvh->toplevel);
            }
            m_foreignToplevel.onViewClosed(unmappedView);
            m_extImageCopyCapture.onViewClosed(unmappedView);
            if (m_input.activeView() == unmappedView) {
                focusTopmostMappedView(focusHeirOf(unmappedView));
            }
            if (m_placementObserver.onViewUnmapped) {
                m_placementObserver.onViewUnmapped(m_placementObserver.userData, unmappedView);
            }
            if (m_scriptingObserver.onViewUnmapped && !m_shuttingDown) {
                m_scriptingObserver.onViewUnmapped(m_scriptingObserver.userData, unmappedView);
            }
        }
    }

    if (ownSubsurface.isValid()) {
        if (SubsurfaceHot* const sub = m_subsurfaces.hot(ownSubsurface)) {
            sub->surface = {};
            sub->parentSurface = {};
        }
    }

    if (ownLayerSurface.isValid()) {
        OutputId layerOutput;
        bool wasStaticLayer = false;
        if (LayerSurfaceHot* const lh = m_layerSurfaces.hot(ownLayerSurface)) {
            layerOutput = lh->output;
            wasStaticLayer =
                (lh->layer == ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND || lh->layer == ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM);
            lh->surface = {};
        }
        std::vector<XdgPopupId> childPopups;
        for (const XdgPopupId popId : m_xdgPopups.ids()) {
            const XdgPopupHot* const pop = m_xdgPopups.hot(popId);
            if (pop && pop->parentLayerSurface == ownLayerSurface) {
                childPopups.push_back(popId);
            }
        }
        for (const XdgPopupId popId : childPopups) {
            m_xdgShell.sendPopupDone(popId);
            if (XdgPopupHot* const pop = m_xdgPopups.hot(popId)) {
                pop->parentLayerSurface = {};
                if (SurfaceHot* const popSurf = m_surfaces.hot(pop->surface)) {
                    m_wlSeat.onSurfaceUnmapped(pop->surface);
                    popSurf->committed.mapped = false;
                    m_scene.setEnabled(popSurf->containerNode, false);
                    m_scene.setEnabled(popSurf->contentNode, false);
                    m_scene.reparent(popSurf->containerNode, m_scene.root());
                    clearSurfaceOutputs(pop->surface);
                }
            }
        }
        if (wasStaticLayer) {
            markStaticBackdropDirty();
        }
        if (layerOutput.isValid()) {
            recomputeOutputLayers(layerOutput);
        }
        updateLayerKeyboardFocus();
    }

    if (ownLockSurface.isValid()) {
        if (SessionLockSurfaceHot* const lh = m_sessionLockSurfaces.hot(ownLockSurface)) {
            lh->surface = {};
        }
        if (m_sessionLocked) {
            focusLockSurface();
        }
    }

    // Destroy uncommitted and queued frame callbacks, presentation feedbacks, and sync refs for this surface.
    m_xdgActivation.onSurfaceDestroyed(id);
    m_xdgForeign.onSurfaceDestroyed(id);
    m_wlDmabuf.onSurfaceDestroyed(id);
    m_wlSyncObj.onSurfaceDestroyed(id);
    m_wlFifo.onSurfaceDestroyed(id);
    m_wlCommitTiming.onSurfaceDestroyed(id);
    m_wlAlphaModifier.onSurfaceDestroyed(id);
    m_wlViewporter.onSurfaceDestroyed(id);
    m_wlFractionalScale.onSurfaceDestroyed(id);
    m_wlContentType.onSurfaceDestroyed(id);
    m_extBackgroundEffect.onSurfaceDestroyed(id);
    m_wpTearingControl.onSurfaceDestroyed(id);
    m_wpColorManagement.onSurfaceDestroyed(id);
    m_wpColorRepresentation.onSurfaceDestroyed(id);
    m_extIdle.onSurfaceDestroyed(id);
    clearSyncPointRefs(sc->pending.syncPoints);
    destroyFrameCallbackList(sc->pending.frameCallbacks);
    destroyFrameCallbackList(sc->pending.releaseCallbacks);
    m_wlPresentation.sendDiscarded(sc->pending.presentationFeedbacks);
    sc->pending.presentationFeedbacks.clear();
    m_wlPresentation.sendDiscarded(sc->latchedPresentationFeedbacks);
    sc->latchedPresentationFeedbacks.clear();
    auto dropped = m_commitQueues.purgeSurface(id);
    for (SurfaceStateSnapshot& snap : dropped) {
        if (snap.syncPoints.hasRelease && snap.syncPoints.releaseTimeline.isValid()) {
            m_wlSyncObj.signalReleasePointCpu(snap.syncPoints.releaseTimeline, snap.syncPoints.releasePoint);
        }
        clearSyncPointRefs(snap.syncPoints);
        destroyFrameCallbackList(snap.frameCallbacks);
        fireReleaseCallbacks(snap.releaseCallbacks);
        m_wlPresentation.sendDiscarded(snap.presentationFeedbacks);
        snap.presentationFeedbacks.clear();
    }

    std::vector<SyncChildLock> lockedChildren;
    lockedChildren.swap(sc->syncChildLockedCommits);

    std::vector<FrameCallbackId> committedReleaseCbs = std::move(sc->committedReleaseCallbacks);
    sc->committedReleaseCallbacks.clear();
    if (committedBuffer.isValid()) {
        const bool wasHeld = h->committed.bufferHeld;
        const bool hadRel = h->committed.hasExplicitRelease;
        const SyncTimelineId relTl = h->committed.releaseTimeline;
        const std::uint64_t relPt = h->committed.releasePoint;
        h->committed.buffer = {};
        h->committed.bufferHeld = false;
        h->committed.hasExplicitRelease = false;
        h->committed.releaseTimeline = {};
        h->committed.releasePoint = 0;
        if (wasHeld) {
            releaseSurfaceBuffer(committedBuffer, hadRel, relTl, relPt, std::move(committedReleaseCbs));
        } else {
            fireReleaseCallbacks(committedReleaseCbs);
        }
    } else {
        fireReleaseCallbacks(committedReleaseCbs);
    }
    if (containerNode.isValid()) {
        m_scene.destroyNode(containerNode);
    }

    m_surfaces.erase(id);

    for (const SyncChildLock& entry : lockedChildren) {
        m_commitQueues.unlock(entry.commit);
    }
    for (const SurfaceId childSurfId : orphanedSubsurfaces) {
        unlockDesyncedDescendants(childSurfId);
    }
    if (!lockedChildren.empty() || !orphanedSubsurfaces.empty()) {
        drainCommits();
    }
    if (treeRoot != id) {
        refreshTreeWindowGeometry(treeRoot);
    }
}

bool Compositor::isEffectivelySynchronized(SurfaceId surface) const noexcept
{
    SurfaceId cur = surface;
    std::uint32_t depth = 0;
    while (cur.isValid() && depth < 64) {
        const SurfaceHot* const sh = m_surfaces.hot(cur);
        if (!sh || !sh->subsurface.isValid()) {
            return false;
        }
        const SubsurfaceHot* const sub = m_subsurfaces.hot(sh->subsurface);
        if (!sub || !m_surfaces.alive(sub->parentSurface)) {
            return false;
        }
        if (sub->synchronized) {
            return true;
        }
        cur = sub->parentSurface;
        ++depth;
    }
    return false;
}

bool Compositor::isSubsurfaceAncestor(SurfaceId candidateAncestor, SurfaceId surface) const noexcept
{
    if (!candidateAncestor.isValid() || !surface.isValid()) {
        return false;
    }
    SurfaceId cur = surface;
    std::uint32_t depth = 0;
    while (cur.isValid() && depth < 64) {
        if (cur == candidateAncestor) {
            return true;
        }
        const SurfaceHot* const sh = m_surfaces.hot(cur);
        if (!sh || !sh->subsurface.isValid()) {
            return false;
        }
        const SubsurfaceHot* const sub = m_subsurfaces.hot(sh->subsurface);
        if (!sub) {
            return false;
        }
        cur = sub->parentSurface;
        ++depth;
    }
    return false;
}

bool Compositor::isToplevelAncestor(XdgToplevelId candidateAncestor, XdgToplevelId toplevel) const noexcept
{
    if (!candidateAncestor.isValid() || !toplevel.isValid()) {
        return false;
    }
    std::array<XdgToplevelId, 64> stack{};
    std::array<XdgToplevelId, 64> visited{};
    std::size_t sp = 0;
    std::size_t visitedCount = 0;
    auto pushUnique = [&](XdgToplevelId id) -> bool {
        for (std::size_t i = 0; i < visitedCount; ++i) {
            if (visited[i] == id) {
                return true;
            }
        }
        if (visitedCount >= visited.size() || sp >= stack.size()) {
            // Fail closed on cycle/depth limit so parent assignment cannot create cycles.
            return false;
        }
        visited[visitedCount++] = id;
        stack[sp++] = id;
        return true;
    };
    (void)pushUnique(toplevel);
    std::uint32_t steps = 0;
    while (sp > 0) {
        if (steps >= 64) {
            return true;
        }
        const XdgToplevelId cur = stack[--sp];
        ++steps;
        if (cur == candidateAncestor) {
            return true;
        }
        const XdgToplevelHot* const tl = m_xdgToplevels.hot(cur);
        if (!tl) {
            continue;
        }
        if (tl->parent.isValid() && !pushUnique(tl->parent)) {
            return true;
        }
        if (tl->foreignParent.isValid() && tl->foreignParent != tl->parent && !pushUnique(tl->foreignParent)) {
            return true;
        }
    }
    return false;
}

void Compositor::setSubsurfaceSync(SubsurfaceId id, bool synchronized)
{
    SubsurfaceHot* const sub = m_subsurfaces.hot(id);
    if (!sub) {
        return;
    }
    const SurfaceId surfId = sub->surface;
    const SurfaceId parentId = sub->parentSurface;
    const bool wasEffective = isEffectivelySynchronized(surfId);
    sub->synchronized = synchronized;
    const bool isEffective = isEffectivelySynchronized(surfId);

    if (wasEffective && !isEffective) {
        unlockDesyncedSubtree(surfId, parentId);
        drainCommits();
    }
}

void Compositor::unlockSyncCommitsForChild(SurfaceId parentSurface, SurfaceId childSurface)
{
    SurfaceCold* const parentCold = m_surfaces.cold(parentSurface);
    if (!parentCold || parentCold->syncChildLockedCommits.empty()) {
        return;
    }
    std::vector<CommitId> toUnlock;
    auto& locks = parentCold->syncChildLockedCommits;
    locks.erase(std::remove_if(locks.begin(), locks.end(),
                               [&](const SyncChildLock& entry) {
                                   if (entry.childSurface == childSurface) {
                                       toUnlock.push_back(entry.commit);
                                       return true;
                                   }
                                   return false;
                               }),
                locks.end());
    for (const CommitId cid : toUnlock) {
        m_commitQueues.unlock(cid);
    }
}

void Compositor::unlockDesyncedDescendants(SurfaceId parentSurface)
{
    std::vector<SurfaceId> stack;
    stack.push_back(parentSurface);
    std::uint32_t visited = 0;
    while (!stack.empty() && visited < 256) {
        const SurfaceId cur = stack.back();
        stack.pop_back();
        ++visited;

        for (const SubsurfaceId childSubId : m_subsurfaces.ids()) {
            const SubsurfaceHot* const childSub = m_subsurfaces.hot(childSubId);
            if (!childSub || childSub->parentSurface != cur) {
                continue;
            }
            if (!childSub->synchronized && !isEffectivelySynchronized(childSub->surface)) {
                unlockSyncCommitsForChild(cur, childSub->surface);
                stack.push_back(childSub->surface);
            }
        }
    }
}

void Compositor::unlockDesyncedSubtree(SurfaceId surfaceId, SurfaceId parentSurface)
{
    unlockSyncCommitsForChild(parentSurface, surfaceId);
    unlockDesyncedDescendants(surfaceId);
}

bool Compositor::commitSurface(SurfaceId id)
{
    SurfaceHot* const sh = m_surfaces.hot(id);
    SurfaceCold* const sc = m_surfaces.cold(id);
    if (!sh || !sc) {
        return false;
    }

    SurfaceStateSnapshot snap = std::move(sc->pending);
    sc->pending = SurfaceStateSnapshot{};
    snap.iconDrag = m_wlDataDevice.dragOfIcon(id);

    const bool hasNonNullBuffer = snap.bufferAttached && snap.buffer.isValid();
    bool isDmabufBuffer = false;
    if (hasNonNullBuffer) {
        if (const BufferHot* const bh = m_buffers.hot(snap.buffer)) {
            isDmabufBuffer = bh->isDmabuf;
        }
    }
#ifdef WL_SURFACE_GET_RELEASE_SINCE_VERSION
    if (!snap.releaseCallbacks.empty() && !hasNonNullBuffer) {
        clearSyncPointRefs(snap.syncPoints);
        destroyFrameCallbackList(snap.frameCallbacks);
        destroyFrameCallbackList(snap.releaseCallbacks);
        m_wlPresentation.sendDiscarded(snap.presentationFeedbacks);
        if (sc->resource) {
            wl_resource_post_error(sc->resource, WL_SURFACE_ERROR_NO_BUFFER,
                                   "wl_surface.get_release requires a non-null buffer in the same commit");
        }
        return false;
    }
#endif
    if (!m_wlSyncObj.validateCommit(id, hasNonNullBuffer, isDmabufBuffer, snap.syncPoints)) {
        clearSyncPointRefs(snap.syncPoints);
        destroyFrameCallbackList(snap.frameCallbacks);
        destroyFrameCallbackList(snap.releaseCallbacks);
        m_wlPresentation.sendDiscarded(snap.presentationFeedbacks);
        return false;
    }

    const BufferId attachedBuf = hasNonNullBuffer ? snap.buffer : BufferId{};
    const SyncPointSnapshot syncPoints = snap.syncPoints;
    const bool hasFifoSet = snap.fifoSetBarrier;
    const bool wantFifoWait = snap.fifoWaitBarrier;
    const bool hasCommitTs = snap.hasCommitTimestamp;
    const std::uint64_t targetTimeNs = snap.commitTargetTimeNs;
    const bool hasAckedConfigure = snap.xdgState.hasAckedSerial;
    const std::uint32_t ackedConfigureSerial = snap.xdgState.ackedSerial;
    const bool isNullBufferCommit = snap.bufferAttached && !snap.buffer.isValid();

    const bool syncLocked = isEffectivelySynchronized(id);
    const std::uint32_t initialLocks = syncLocked ? 1u : 0u;
    const CommitId commitId = m_commitQueues.enqueue(id, std::move(snap), initialLocks);
    if (!commitId.isValid()) {
        clearSyncPointRefs(snap.syncPoints);
        destroyFrameCallbackList(snap.frameCallbacks);
        destroyFrameCallbackList(snap.releaseCallbacks);
        m_wlPresentation.sendDiscarded(snap.presentationFeedbacks);
        if (sc->resource) {
            wl_client_post_no_memory(wl_resource_get_client(sc->resource));
        }
        return false;
    }
    if (XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(sh->xdgSurface)) {
        if (XdgToplevelHot* const tl = xdg->toplevel.isValid() ? m_xdgToplevels.hot(xdg->toplevel) : nullptr) {
            tl->committedAfterCreate = true;
            tl->wasModal = tl->wasModal && isNullBufferCommit;
        }
        if (isNullBufferCommit) {
            // A reset that is queued after another one discards the requests that came between them.
            if (xdg->queuedResets > 0) {
                if (XdgToplevelCold* const tlc = m_xdgToplevels.cold(xdg->toplevel)) {
                    tlc->maximizedAfterReset.reset();
                    tlc->fullscreenAfterReset.reset();
                    tlc->fullscreenOutputAfterReset = {};
                }
            }
            ++xdg->queuedResets;
        }
    }
    if (LayerSurfaceHot* const layer = isNullBufferCommit ? m_layerSurfaces.hot(sh->layerSurface) : nullptr) {
        ++layer->queuedResets;
    }

    if (syncLocked) {
        if (const SubsurfaceHot* const sub = m_subsurfaces.hot(sh->subsurface)) {
            if (SurfaceCold* const parentCold = m_surfaces.cold(sub->parentSurface)) {
                parentCold->syncChildLockedCommits.push_back(SyncChildLock{id, commitId});
            }
        }
    }

    if (attachedBuf.isValid()) {
        m_wlSyncObj.armAcquireWaiter(id, commitId, attachedBuf, syncPoints);
    }
    if (hasFifoSet || wantFifoWait) {
        m_wlFifo.onCommitEnqueued(id, commitId, hasFifoSet, wantFifoWait);
    }
    if (hasCommitTs) {
        m_wlCommitTiming.gateCommit(id, commitId, targetTimeNs, currentMonotonicNs());
    }
    if (hasAckedConfigure) {
        (void)m_layoutTransactions.onSurfaceCommitQueued(id, ackedConfigureSerial, commitId, m_commitQueues);
        (void)tryCompleteLayoutTransaction(currentMonotonicNs());
    } else if (sh->role == SurfaceRole::XwaylandSurface) {
        (void)m_layoutTransactions.onXwaylandSurfaceCommitQueued(id, commitId, m_commitQueues);
        (void)tryCompleteLayoutTransaction(currentMonotonicNs());
    }

    drainCommits();
    return true;
}

void Compositor::applyCommitsBeforeRole(SurfaceId surfaceId)
{
    if (m_commitQueues.pendingCount(surfaceId) == 0) {
        return;
    }
    // The surface is not visible without a role, so no commit needs to wait for its fence, its frame or its time. In
    // the new role, a frame of the old one would be a frame before the first configure.
    m_wlFifo.forgetBlockedCommits(surfaceId);
    m_commitQueues.applyAllForSurface(surfaceId, [this](SurfaceId sid, SurfaceStateSnapshot&& ready) {
        applyCommittedSnapshot(sid, std::move(ready));
    });
    drainCommits();
}

void Compositor::resetXdgSurfaceBeforeRole(XdgSurfaceId id)
{
    XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(id);
    XdgSurfaceCold* const xdgc = m_xdgSurfaces.cold(id);
    if (!xdg || !xdgc) {
        return;
    }
    // The xdg_surface can have had another role object before, whose end unmapped it.
    applyCommitsBeforeRole(xdg->surface);
    if (SurfaceHot* const sh = m_surfaces.hot(xdg->surface)) {
        // A frame that applied after the end of that role does not map the new one.
        sh->committed.mapped = false;
    }
    if (SurfaceCold* const sc = m_surfaces.cold(xdg->surface)) {
        sc->pending.xdgState.hasAckedSerial = false;
    }
    xdg->configured = false;
    xdg->initialConfigureSent = false;
    xdg->queuedResets = 0;
    xdgc->configureSerials.reset();
}

bool Compositor::hasAttachedBuffer(SurfaceId surface) const noexcept
{
    const SurfaceHot* const sh = m_surfaces.hot(surface);
    const SurfaceCold* const sc = m_surfaces.cold(surface);
    if (!sh || !sc) {
        return false;
    }
    if (sc->pending.bufferAttached && sc->pending.buffer.isValid()) {
        return true;
    }
    const SurfaceStateSnapshot* const waiting = m_commitQueues.newestAttach(surface);
    return waiting ? waiting->buffer.isValid() : sh->committed.mapped || sh->committed.buffer.isValid();
}

bool Compositor::isMappedAfterCommits(SurfaceId surface) const noexcept
{
    if (const SurfaceStateSnapshot* const waiting = m_commitQueues.newestAttach(surface)) {
        return waiting->buffer.isValid();
    }
    const SurfaceHot* const sh = m_surfaces.hot(surface);
    return sh && sh->committed.mapped;
}

void Compositor::drainCommits()
{
    m_commitQueues.drainReady([this](SurfaceId sid, SurfaceStateSnapshot&& ready) {
        applyCommittedSnapshot(sid, std::move(ready));
    });
}

void Compositor::unlockSynchronizedChildren(SurfaceId parentSurface)
{
    SurfaceCold* const parentCold = m_surfaces.cold(parentSurface);
    if (!parentCold || parentCold->syncChildLockedCommits.empty()) {
        return;
    }
    std::vector<SyncChildLock> locked;
    locked.swap(parentCold->syncChildLockedCommits);
    for (const SyncChildLock& entry : locked) {
        m_commitQueues.unlock(entry.commit);
    }
}

void Compositor::applyCommittedSnapshot(SurfaceId surfaceId, SurfaceStateSnapshot&& snapshot)
{
    m_wlFifo.onCommitApplied(surfaceId, snapshot.fifoSetBarrier);

    // Acquire point has already signaled by the time this commit is applied.
    if (snapshot.syncPoints.hasAcquire && snapshot.syncPoints.acquireTimeline.isValid()) {
        unrefSyncTimeline(snapshot.syncPoints.acquireTimeline);
        snapshot.syncPoints.acquireTimeline = {};
        snapshot.syncPoints.hasAcquire = false;
    }

    auto discardUnsignaledRelease = [&]() {
        if (snapshot.syncPoints.hasRelease && snapshot.syncPoints.releaseTimeline.isValid()) {
            m_wlSyncObj.signalReleasePointCpu(snapshot.syncPoints.releaseTimeline, snapshot.syncPoints.releasePoint);
        }
        clearSyncPointRefs(snapshot.syncPoints);
        destroyFrameCallbackList(snapshot.releaseCallbacks);
    };

    SurfaceHot* sh = m_surfaces.hot(surfaceId);
    SurfaceCold* sc = m_surfaces.cold(surfaceId);
    // What a subsurface commit can change in the bounds of its tree: its size, its mapped state and the positions
    // of its own subsurfaces.
    const std::int32_t treeOldWidth = sh ? sh->committed.surfaceWidth : 0;
    const std::int32_t treeOldHeight = sh ? sh->committed.surfaceHeight : 0;
    const bool treeOldMapped = sh && sh->committed.mapped;
    bool childPositionsChanged = false;
    // Subsurfaces that this commit moved: their trees can enter or leave outputs.
    std::vector<SurfaceId> movedChildren;
    // The client acked a new position of its popup. Its outputs follow once its size and window geometry apply.
    bool popupRepositioned = false;
    if (!sh || !sc) {
        discardUnsignaledRelease();
        destroyFrameCallbackList(snapshot.frameCallbacks);
        m_wlPresentation.sendDiscarded(snapshot.presentationFeedbacks);
        return;
    }

    // Validate wp_color_representation_surface_v1 pixel format compatibility when the
    // commit is applied (after synchronized subsurface / explicit-sync / FIFO / timing queues).
    {
        const ColorRepresentationState effRep =
            snapshot.colorRepresentationChanged ? snapshot.colorRepresentation : sh->committed.colorRepresentation;
        bool hasContentBuf = false;
        bool bufIsYuv = false;
        if (snapshot.bufferAttached) {
            if (snapshot.buffer.isValid()) {
                if (const BufferHot* const bh = m_buffers.hot(snapshot.buffer)) {
                    hasContentBuf = true;
                    bufIsYuv = bh->isDmabuf && isDrmFormatYuv(bh->drmFormat);
                }
            }
        } else if (sh->committed.mapped) {
            hasContentBuf = true;
            bufIsYuv = sh->committed.isDmabuf && isDrmFormatYuv(sh->committed.drmFormat);
        }
        if (hasContentBuf) {
            const bool coeffMismatch = effRep.hasExplicitCoefficients
                && ((effRep.coefficients == YuvCoefficients::Identity && bufIsYuv)
                    || (effRep.coefficients != YuvCoefficients::Identity && !bufIsYuv));
            const bool chromaMismatch = effRep.hasExplicitChromaLocation && !bufIsYuv;
            if (coeffMismatch || chromaMismatch) {
                const char* const msg = coeffMismatch ? "matrix coefficients incompatible with buffer pixel format"
                                                      : "chroma location requires a 4:2:0 YCbCr pixel format";
                if (!m_wpColorRepresentation.postPixelFormatError(surfaceId, msg) && sc->resource) {
                    wl_client_post_implementation_error(wl_resource_get_client(sc->resource), "%s", msg);
                }
                discardUnsignaledRelease();
                destroyFrameCallbackList(snapshot.frameCallbacks);
                m_wlPresentation.sendDiscarded(snapshot.presentationFeedbacks);
                return;
            }
        }
    }

    if (snapshot.scaleChanged) {
        sh->committed.bufferScale = std::max<std::int32_t>(1, snapshot.bufferScale);
    }
    if (snapshot.transformChanged) {
        sh->committed.bufferTransform = snapshot.bufferTransform;
    }
    if (snapshot.alphaMultiplierChanged) {
        sh->committed.alphaMultiplier = std::clamp(snapshot.alphaMultiplier, 0.0f, 1.0f);
        m_scene.setOpacity(sh->contentNode, sh->committed.alphaMultiplier);
    }
    if (snapshot.colorDescriptionChanged) {
        sh->committed.hasColorDescription = snapshot.hasColorDescription;
        sh->committed.colorDescription = snapshot.colorDescription;
        sh->committed.renderIntent = snapshot.renderIntent;
        if (sh->committed.mapped) {
            damageGlobalRect(m_scene.globalGeometry(sh->contentNode));
        }
    }
    if (snapshot.colorRepresentationChanged) {
        sh->committed.colorRepresentation = snapshot.colorRepresentation;
        if (sh->committed.mapped) {
            damageGlobalRect(m_scene.globalGeometry(sh->contentNode));
        }
    }
    if (snapshot.viewportSourceChanged) {
        sh->committed.hasViewportSource = snapshot.hasViewportSource;
        sh->committed.viewportSrcX = snapshot.viewportSrcX;
        sh->committed.viewportSrcY = snapshot.viewportSrcY;
        sh->committed.viewportSrcW = snapshot.viewportSrcW;
        sh->committed.viewportSrcH = snapshot.viewportSrcH;
    }
    if (snapshot.viewportDestChanged) {
        sh->committed.hasViewportDest = snapshot.hasViewportDest;
        sh->committed.viewportDestW = snapshot.viewportDestW;
        sh->committed.viewportDestH = snapshot.viewportDestH;
    }
    if (snapshot.contentTypeChanged) {
        sh->committed.contentType = snapshot.contentType;
    }
    if (snapshot.tearingHintChanged) {
        sh->committed.tearingHint = snapshot.tearingHint;
    }
    if (snapshot.blurRegionChanged) {
        sh->committed.hasBlurRegion = snapshot.hasBlurRegion;
        sc->committedRegions.blurRegion = std::move(snapshot.blurRegion);
    }

    // Process xdg_surface ack_configure before validating buffer attachment so
    // ack_configure + attach + commit in the same commit is valid.
    XdgSurfaceHot* xdg = sh->xdgSurface.isValid() ? m_xdgSurfaces.hot(sh->xdgSurface) : nullptr;
    XdgSurfaceCold* const xdgc = sh->xdgSurface.isValid() ? m_xdgSurfaces.cold(sh->xdgSurface) : nullptr;
    if (xdg && snapshot.xdgState.hasAckedSerial) {
        xdg->lastAckedSerial = snapshot.xdgState.ackedSerial;
        sh->committed.lastAckedConfigureSerial = snapshot.xdgState.ackedSerial;
        xdg->configured = true;
        if (xdg->popup.isValid()) {
            if (XdgPopupHot* const pop = m_xdgPopups.hot(xdg->popup)) {
                if (pop->hasPendingGeometry && pop->pendingGeometrySerial
                    && static_cast<std::int32_t>(snapshot.xdgState.ackedSerial - *pop->pendingGeometrySerial) >= 0) {
                    pop->geometry = pop->pendingGeometry;
                    pop->hasPendingGeometry = false;
                    syncXdgPopupPosition(xdg->popup);
                    popupRepositioned = true;
                }
            }
        }
    }

    if (xdg && snapshot.bufferAttached && snapshot.buffer.isValid() && !xdg->configured) {
        discardUnsignaledRelease();
        destroyFrameCallbackList(snapshot.frameCallbacks);
        m_wlPresentation.sendDiscarded(snapshot.presentationFeedbacks);
        if (xdgc && xdgc->resource) {
            wl_resource_post_error(xdgc->resource, XDG_SURFACE_ERROR_UNCONFIGURED_BUFFER,
                                   "buffer attached before xdg_surface configure was acknowledged");
        }
        return;
    }

    LayerSurfaceHot* layerSurf = sh->layerSurface.isValid() ? m_layerSurfaces.hot(sh->layerSurface) : nullptr;
    LayerSurfaceCold* const layerSurfCold =
        sh->layerSurface.isValid() ? m_layerSurfaces.cold(sh->layerSurface) : nullptr;
    if (layerSurf && !layerSurf->closed && snapshot.layerState.hasAckedSerial) {
        layerSurf->lastAckedSerial = snapshot.layerState.ackedSerial;
        sh->committed.lastAckedConfigureSerial = snapshot.layerState.ackedSerial;
        layerSurf->configured = true;
    }
    if (layerSurf && !layerSurf->closed && snapshot.bufferAttached && snapshot.buffer.isValid()
        && !layerSurf->configured) {
        discardUnsignaledRelease();
        destroyFrameCallbackList(snapshot.frameCallbacks);
        m_wlPresentation.sendDiscarded(snapshot.presentationFeedbacks);
        if (layerSurfCold && layerSurfCold->resource) {
            wl_resource_post_error(layerSurfCold->resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE,
                                   "buffer attached before layer_surface configure was acknowledged");
        }
        return;
    }

    SessionLockSurfaceHot* lockSurf = sh->lockSurface.isValid() ? m_sessionLockSurfaces.hot(sh->lockSurface) : nullptr;
    SessionLockSurfaceCold* const lockSurfCold =
        sh->lockSurface.isValid() ? m_sessionLockSurfaces.cold(sh->lockSurface) : nullptr;
    if (lockSurf) {
        if (!lockSurf->active) {
            fireReleaseCallbacks(snapshot.releaseCallbacks);
            discardUnsignaledRelease();
            destroyFrameCallbackList(snapshot.frameCallbacks);
            m_wlPresentation.sendDiscarded(snapshot.presentationFeedbacks);
            // The commit left the queue. A commit that waits behind it must not keep its locks.
            unlockSynchronizedChildren(surfaceId);
            m_wlFifo.unlockNextBlockedIfBarrierClear(surfaceId);
            return;
        }
        if (snapshot.lockState.hasAckedSerial) {
            lockSurf->lastAckedSerial = snapshot.lockState.ackedSerial;
            lockSurf->configuredWidth = snapshot.lockState.ackedWidth;
            lockSurf->configuredHeight = snapshot.lockState.ackedHeight;
            sh->committed.lastAckedConfigureSerial = snapshot.lockState.ackedSerial;
            lockSurf->configured = true;
        }
        if (!lockSurf->configured) {
            discardUnsignaledRelease();
            destroyFrameCallbackList(snapshot.frameCallbacks);
            m_wlPresentation.sendDiscarded(snapshot.presentationFeedbacks);
            if (lockSurfCold && lockSurfCold->resource) {
                wl_resource_post_error(lockSurfCold->resource,
                                       EXT_SESSION_LOCK_SURFACE_V1_ERROR_COMMIT_BEFORE_FIRST_ACK,
                                       "ext_session_lock_surface_v1 committed before first ack_configure");
            }
            return;
        }
        const bool lockHasBuffer = (snapshot.bufferAttached && snapshot.buffer.isValid())
            || (!snapshot.bufferAttached && (sh->committed.mapped || sh->committed.buffer.isValid()));
        if (!lockHasBuffer) {
            discardUnsignaledRelease();
            destroyFrameCallbackList(snapshot.frameCallbacks);
            m_wlPresentation.sendDiscarded(snapshot.presentationFeedbacks);
            if (lockSurfCold && lockSurfCold->resource) {
                wl_resource_post_error(lockSurfCold->resource, EXT_SESSION_LOCK_SURFACE_V1_ERROR_NULL_BUFFER,
                                       "ext_session_lock_surface_v1 committed with null buffer");
            }
            return;
        }
    }

    bool xwaylandScaleChanged = false;
    if (snapshot.hasXwaylandSerial) {
        if (sh->committed.xwaylandSerial != 0) {
            discardUnsignaledRelease();
            destroyFrameCallbackList(snapshot.frameCallbacks);
            m_wlPresentation.sendDiscarded(snapshot.presentationFeedbacks);
            if (!m_xwaylandShell.postAlreadyAssociatedError(surfaceId) && sc->resource) {
                wl_client_post_implementation_error(wl_resource_get_client(sc->resource),
                                                    "wl_surface is already associated with an X11 window");
            }
            return;
        }
        sh->committed.xwaylandSerial = snapshot.xwaylandSerial;
    }
    if (sh->role == SurfaceRole::XwaylandSurface) {
        if (std::abs(sh->committed.xwaylandScale - m_xwaylandScale) > 1e-6) {
            sh->committed.xwaylandScale = m_xwaylandScale;
            xwaylandScaleChanged = true;
        }
    }

    const bool wasMapped = sh->committed.mapped;
    const RectI oldGlobalRect = wasMapped ? m_scene.globalGeometry(sh->contentNode) : RectI{};
    const std::int32_t oldBufW = sh->committed.bufferWidth;
    const std::int32_t oldBufH = sh->committed.bufferHeight;

    const bool isNullBufferUnmap = snapshot.bufferAttached && !snapshot.buffer.isValid();
    if (isNullBufferUnmap && xdg && xdg->toplevel.isValid()) {
        if (const XdgToplevelHot* const tl = m_xdgToplevels.hot(xdg->toplevel)) {
            (void)spawnCloseGhostIfEligible(tl->view);
        }
    }
    if (snapshot.bufferAttached) {
        const BufferId oldBuffer = sh->committed.buffer;
        const bool hadHold = sh->committed.bufferHeld;
        const bool oldHasRel = sh->committed.hasExplicitRelease;
        const SyncTimelineId oldRelTl = sh->committed.releaseTimeline;
        const std::uint64_t oldRelPt = sh->committed.releasePoint;
        std::vector<FrameCallbackId> oldReleaseCallbacks = std::move(sc->committedReleaseCallbacks);
        sc->committedReleaseCallbacks.clear();

        sh->committed.buffer = {};
        sh->committed.bufferHeld = false;
        sh->committed.hasExplicitRelease = false;
        sh->committed.releaseTimeline = {};
        sh->committed.releasePoint = 0;

        // Acquire new buffer hold BEFORE releasing oldBuffer so committing the
        // same buffer twice before upload transitions busyCount 1 -> 2 -> 1
        // without emitting a premature wl_buffer.release.
        if (snapshot.buffer.isValid()) {
            if (BufferHot* const newBh = m_buffers.hot(snapshot.buffer)) {
                ++newBh->busyCount;
                sh->committed.buffer = snapshot.buffer;
                sh->committed.bufferHeld = true;
                sh->committed.isShm = newBh->isShm;
                sh->committed.shmFormat = newBh->shmFormat;
                sh->committed.isDmabuf = newBh->isDmabuf;
                sh->committed.drmFormat = newBh->drmFormat;
                sh->committed.dmabufFlags = newBh->dmabufFlags;
                sh->committed.isSinglePixel = newBh->isSinglePixel;
                sh->committed.singlePixelRgba = newBh->singlePixelRgba;
                sc->committedReleaseCallbacks = std::move(snapshot.releaseCallbacks);
                snapshot.releaseCallbacks.clear();
                if (snapshot.syncPoints.hasRelease) {
                    sh->committed.hasExplicitRelease = true;
                    sh->committed.releaseTimeline = snapshot.syncPoints.releaseTimeline;
                    sh->committed.releasePoint = snapshot.syncPoints.releasePoint;
                    snapshot.syncPoints.hasRelease = false;
                    snapshot.syncPoints.releaseTimeline = {};
                    snapshot.syncPoints.releasePoint = 0;
                }
            } else {
                // Buffer was already destroyed before this queued commit applied.
                fireReleaseCallbacks(snapshot.releaseCallbacks);
                discardUnsignaledRelease();
            }
        } else {
            discardUnsignaledRelease();
        }
        if (hadHold && oldBuffer.isValid()) {
            releaseSurfaceBuffer(oldBuffer, oldHasRel, oldRelTl, oldRelPt, std::move(oldReleaseCallbacks));
        } else {
            fireReleaseCallbacks(oldReleaseCallbacks);
            if (oldHasRel && oldRelTl.isValid()) {
                m_wlSyncObj.signalReleasePointCpu(oldRelTl, oldRelPt);
                unrefSyncTimeline(oldRelTl);
            }
        }
        if (isNullBufferUnmap) {
            sh->committed.bufferWidth = 0;
            sh->committed.bufferHeight = 0;
            sh->committed.surfaceWidth = 0;
            sh->committed.surfaceHeight = 0;
            sh->committed.isShm = false;
            sh->committed.shmFormat = 0;
            sh->committed.isDmabuf = false;
            sh->committed.drmFormat = 0;
            sh->committed.dmabufFlags = 0;
            sh->committed.isSinglePixel = false;
            sh->committed.singlePixelRgba = {0.0f, 0.0f, 0.0f, 0.0f};
            sh->committed.fifoBarrierActive = false;
            sh->committed.mapped = false;
            sh->committed.shmUploadNeeded = false;
            sc->committedRegions.pendingUploadDamage.clear();
            m_scene.setSize(sh->contentNode, 0, 0);
            m_scene.setEnabled(sh->containerNode, false);
            m_scene.setEnabled(sh->contentNode, false);
            clearSurfaceOutputs(surfaceId);

            // Attaching a null buffer resets an xdg_surface so the next empty commit
            // starts a fresh initial configure sequence.
            if (xdg) {
                xdg->configured = false;
                xdg->initialConfigureSent = false;
                if (xdg->queuedResets > 0) {
                    --xdg->queuedResets;
                }
                if (xdgc) {
                    xdgc->configureSerials.reset();
                }
            }
            if (layerSurf) {
                layerSurf->configured = false;
                layerSurf->initialCommitted = false;
                layerSurf->initialConfigureSent = false;
                if (layerSurf->queuedResets > 0) {
                    --layerSurf->queuedResets;
                }
                if (layerSurfCold) {
                    layerSurfCold->configureSerials.reset();
                }
            }
        }
    } else if (snapshot.syncPoints.hasRelease) {
        discardUnsignaledRelease();
    }

    // A buffer that stays after the end of a role does not map the next role of the xdg_surface.
    const bool keepsUnmapped = xdg && !snapshot.bufferAttached && !sh->committed.mapped;
    if (!isNullBufferUnmap && !keepsUnmapped
        && (snapshot.bufferAttached || snapshot.scaleChanged || snapshot.transformChanged
            || snapshot.viewportSourceChanged || snapshot.viewportDestChanged || xwaylandScaleChanged)) {
        std::int32_t bufW = 0;
        std::int32_t bufH = 0;
        bool hasBufferDims = false;
        const BufferHot* bh = sh->committed.buffer.isValid() ? m_buffers.hot(sh->committed.buffer) : nullptr;
        if (bh) {
            bufW = bh->width;
            bufH = bh->height;
            hasBufferDims = true;
        } else if (!snapshot.bufferAttached && sh->committed.mapped && sh->committed.bufferWidth > 0
                   && sh->committed.bufferHeight > 0) {
            // Released SHM buffer may already have been destroyed while the surface stays mapped.
            bufW = sh->committed.bufferWidth;
            bufH = sh->committed.bufferHeight;
            hasBufferDims = true;
        }

        if (hasBufferDims) {
            const std::int32_t scale = std::max<std::int32_t>(1, sh->committed.bufferScale);
            const bool relaxScaleMultiple =
                sh->committed.isSinglePixel || sh->committed.hasViewportDest || sh->committed.hasViewportSource;
            if (!relaxScaleMultiple && ((bufW % scale) != 0 || (bufH % scale) != 0)) {
                destroyFrameCallbackList(snapshot.frameCallbacks);
                m_wlPresentation.sendDiscarded(snapshot.presentationFeedbacks);
                if (sc->resource) {
                    wl_resource_post_error(sc->resource, WL_SURFACE_ERROR_INVALID_SIZE,
                                           "buffer dimensions must be a multiple of buffer scale");
                }
                return;
            }
            const double xwScale = (sh->role == SurfaceRole::XwaylandSurface && sh->committed.xwaylandScale > 1.0001)
                ? sh->committed.xwaylandScale
                : 1.0;
            const double effectiveScale = static_cast<double>(scale) * xwScale;
            double baseW = static_cast<double>(bufW) / effectiveScale;
            double baseH = static_cast<double>(bufH) / effectiveScale;
            if (isRotated90Or270(sh->committed.bufferTransform)) {
                std::swap(baseW, baseH);
            }
            std::int32_t surfW = std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(baseW)));
            std::int32_t surfH = std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(baseH)));

            if (sh->committed.hasViewportSource) {
                if (sh->committed.viewportSrcX + sh->committed.viewportSrcW > baseW + 1e-6
                    || sh->committed.viewportSrcY + sh->committed.viewportSrcH > baseH + 1e-6) {
                    destroyFrameCallbackList(snapshot.frameCallbacks);
                    m_wlPresentation.sendDiscarded(snapshot.presentationFeedbacks);
                    m_wlViewporter.postError(surfaceId, WP_VIEWPORT_ERROR_OUT_OF_BUFFER,
                                             "viewport source rectangle extends outside buffer");
                    return;
                }
                if (!sh->committed.hasViewportDest) {
                    const double rw = std::round(sh->committed.viewportSrcW);
                    const double rh = std::round(sh->committed.viewportSrcH);
                    if (std::abs(sh->committed.viewportSrcW - rw) > 1e-6
                        || std::abs(sh->committed.viewportSrcH - rh) > 1e-6) {
                        destroyFrameCallbackList(snapshot.frameCallbacks);
                        m_wlPresentation.sendDiscarded(snapshot.presentationFeedbacks);
                        m_wlViewporter.postError(surfaceId, WP_VIEWPORT_ERROR_BAD_SIZE,
                                                 "viewport source size must be integer when destination is unset");
                        return;
                    }
                    surfW = std::max<std::int32_t>(1, static_cast<std::int32_t>(rw));
                    surfH = std::max<std::int32_t>(1, static_cast<std::int32_t>(rh));
                }
            }
            if (sh->committed.hasViewportDest) {
                surfW = std::max<std::int32_t>(1, sh->committed.viewportDestW);
                surfH = std::max<std::int32_t>(1, sh->committed.viewportDestH);
            }

            if (lockSurf && (surfW != lockSurf->configuredWidth || surfH != lockSurf->configuredHeight)) {
                destroyFrameCallbackList(snapshot.frameCallbacks);
                m_wlPresentation.sendDiscarded(snapshot.presentationFeedbacks);
                if (lockSurfCold && lockSurfCold->resource) {
                    wl_resource_post_error(lockSurfCold->resource,
                                           EXT_SESSION_LOCK_SURFACE_V1_ERROR_DIMENSIONS_MISMATCH,
                                           "lock surface dimensions do not match configured size");
                }
                return;
            }

            sh->committed.bufferWidth = bufW;
            sh->committed.bufferHeight = bufH;
            sh->committed.surfaceWidth = surfW;
            sh->committed.surfaceHeight = surfH;
            sh->committed.mapped = true;
            m_scene.setSize(sh->contentNode, surfW, surfH);

            if (bh && bh->isSinglePixel && snapshot.bufferAttached) {
                ++sh->committed.contentSerial;
                sh->committed.shmUploadNeeded = false;
                sc->committedRegions.pendingUploadDamage.clear();
            } else if (bh && bh->isDmabuf && snapshot.bufferAttached) {
                ++sh->committed.contentSerial;
                sh->committed.shmUploadNeeded = false;
                sc->committedRegions.pendingUploadDamage.clear();
            } else if (bh && bh->isShm && snapshot.bufferAttached) {
                sh->committed.shmUploadNeeded = true;
                ++sh->committed.contentSerial;
                const RectI fullBuf{0, 0, bufW, bufH};
                if (!wasMapped || oldBufW != bufW || oldBufH != bufH) {
                    sc->committedRegions.pendingUploadDamage.clear();
                    sc->committedRegions.pendingUploadDamage.add(fullBuf);
                } else {
                    bool anyDamage = false;
                    if (!snapshot.bufferDamage.isEmpty()) {
                        anyDamage = true;
                        for (const RectI& r : snapshot.bufferDamage.rects()) {
                            const RectI clipped = r.intersected(fullBuf);
                            if (!clipped.isEmpty()) {
                                sc->committedRegions.pendingUploadDamage.add(clipped);
                            }
                        }
                    }
                    if (!snapshot.surfaceDamage.isEmpty()) {
                        anyDamage = true;
                        if (sh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_NORMAL
                            && !sh->committed.hasViewportSource && !sh->committed.hasViewportDest) {
                            const std::int64_t scale64 = scale;
                            for (const RectI& r : snapshot.surfaceDamage.rects()) {
                                const RectI scaled = RectI::fromEdges(static_cast<std::int64_t>(r.x) * scale64,
                                                                      static_cast<std::int64_t>(r.y) * scale64,
                                                                      r.right64() * scale64, r.bottom64() * scale64);
                                const RectI clipped = scaled.intersected(fullBuf);
                                if (!clipped.isEmpty()) {
                                    sc->committedRegions.pendingUploadDamage.add(clipped);
                                }
                            }
                        } else {
                            sc->committedRegions.pendingUploadDamage.add(fullBuf);
                        }
                    }
                    if (!anyDamage && sh->committed.contentSerial == 1) {
                        sc->committedRegions.pendingUploadDamage.add(fullBuf);
                    }
                }
            }
        }
    }

    // Validate lock-surface dimensions even when ack_configure arrives without a new buffer.
    if (lockSurf && lockSurf->active
        && (sh->committed.surfaceWidth != lockSurf->configuredWidth
            || sh->committed.surfaceHeight != lockSurf->configuredHeight)) {
        destroyFrameCallbackList(snapshot.frameCallbacks);
        m_wlPresentation.sendDiscarded(snapshot.presentationFeedbacks);
        if (lockSurfCold && lockSurfCold->resource) {
            wl_resource_post_error(lockSurfCold->resource, EXT_SESSION_LOCK_SURFACE_V1_ERROR_DIMENSIONS_MISMATCH,
                                   "lock surface dimensions do not match acked size");
        }
        return;
    }

    const double xwScale = (sh->role == SurfaceRole::XwaylandSurface && sh->committed.xwaylandScale > 1.0001)
        ? sh->committed.xwaylandScale
        : 1.0;
    auto scaleRectOutward = [](const RectI& r, double s) -> RectI {
        if (r.isEmpty() || !(s > 1.0001)) {
            return r;
        }
        const std::int64_t x0 = static_cast<std::int64_t>(std::floor(static_cast<double>(r.x) / s));
        const std::int64_t y0 = static_cast<std::int64_t>(std::floor(static_cast<double>(r.y) / s));
        const std::int64_t x1 = static_cast<std::int64_t>(std::ceil(static_cast<double>(r.right64()) / s));
        const std::int64_t y1 = static_cast<std::int64_t>(std::ceil(static_cast<double>(r.bottom64()) / s));
        return RectI::fromEdges(x0, y0, x1, y1);
    };
    auto scaleRectInward = [](const RectI& r, double s) -> RectI {
        if (r.isEmpty() || !(s > 1.0001)) {
            return r;
        }
        const std::int64_t x0 = static_cast<std::int64_t>(std::ceil(static_cast<double>(r.x) / s));
        const std::int64_t y0 = static_cast<std::int64_t>(std::ceil(static_cast<double>(r.y) / s));
        const std::int64_t x1 = static_cast<std::int64_t>(std::floor(static_cast<double>(r.right64()) / s));
        const std::int64_t y1 = static_cast<std::int64_t>(std::floor(static_cast<double>(r.bottom64()) / s));
        return (x1 > x0 && y1 > y0) ? RectI::fromEdges(x0, y0, x1, y1) : RectI{};
    };

    if (snapshot.opaqueRegionChanged) {
        if (xwScale > 1.0001) {
            sc->committedRegions.opaqueRegion.clear();
            for (const RectI& r : snapshot.opaqueRegion.rects()) {
                const RectI scaled = scaleRectInward(r, xwScale);
                if (!scaled.isEmpty()) {
                    sc->committedRegions.opaqueRegion.add(scaled);
                }
            }
        } else {
            sc->committedRegions.opaqueRegion = std::move(snapshot.opaqueRegion);
        }
    }
    if (snapshot.inputRegionChanged) {
        sh->committed.hasInputRegion = snapshot.hasInputRegion;
        sc->committedRegions.inputRegion = std::move(snapshot.inputRegion);
    }
    if (!snapshot.surfaceDamage.isEmpty()) {
        if (xwScale > 1.0001) {
            for (const RectI& r : snapshot.surfaceDamage.rects()) {
                const RectI scaled = scaleRectOutward(r, xwScale);
                if (!scaled.isEmpty()) {
                    sc->committedRegions.accumulatedDamage.add(scaled);
                }
            }
        } else {
            sc->committedRegions.accumulatedDamage.unite(snapshot.surfaceDamage);
        }
    }
    if (!snapshot.bufferDamage.isEmpty() && sh->committed.bufferWidth > 0 && sh->committed.bufferHeight > 0) {
        if (sh->committed.hasViewportSource || sh->committed.hasViewportDest) {
            const double scale = static_cast<double>(std::max<std::int32_t>(1, sh->committed.bufferScale)) * xwScale;
            double baseW = static_cast<double>(sh->committed.bufferWidth) / scale;
            double baseH = static_cast<double>(sh->committed.bufferHeight) / scale;
            if (isRotated90Or270(sh->committed.bufferTransform)) {
                std::swap(baseW, baseH);
            }
            const double srcX = sh->committed.hasViewportSource ? sh->committed.viewportSrcX : 0.0;
            const double srcY = sh->committed.hasViewportSource ? sh->committed.viewportSrcY : 0.0;
            const double srcW = sh->committed.hasViewportSource ? sh->committed.viewportSrcW : baseW;
            const double srcH = sh->committed.hasViewportSource ? sh->committed.viewportSrcH : baseH;
            const double dstW = static_cast<double>(std::max<std::int32_t>(1, sh->committed.surfaceWidth));
            const double dstH = static_cast<double>(std::max<std::int32_t>(1, sh->committed.surfaceHeight));
            const RectI fullSurf{0, 0, sh->committed.surfaceWidth, sh->committed.surfaceHeight};
            if (srcW > 0.0 && srcH > 0.0) {
                const double sx = dstW / srcW;
                const double sy = dstH / srcH;
                for (const RectI& r : snapshot.bufferDamage.rects()) {
                    const RectI t = scaleRectOutward(
                        bufferRectToSurfaceRect(r, sh->committed.bufferWidth, sh->committed.bufferHeight,
                                                sh->committed.bufferScale, sh->committed.bufferTransform),
                        xwScale);
                    if (t.isEmpty()) {
                        continue;
                    }
                    const double fx0 = std::clamp((static_cast<double>(t.x) - srcX) * sx, 0.0, dstW);
                    const double fy0 = std::clamp((static_cast<double>(t.y) - srcY) * sy, 0.0, dstH);
                    const double fx1 = std::clamp((static_cast<double>(t.right64()) - srcX) * sx, 0.0, dstW);
                    const double fy1 = std::clamp((static_cast<double>(t.bottom64()) - srcY) * sy, 0.0, dstH);
                    const std::int64_t x0 = static_cast<std::int64_t>(std::floor(fx0));
                    const std::int64_t y0 = static_cast<std::int64_t>(std::floor(fy0));
                    const std::int64_t x1 = static_cast<std::int64_t>(std::ceil(fx1));
                    const std::int64_t y1 = static_cast<std::int64_t>(std::ceil(fy1));
                    const RectI mapped = RectI::fromEdges(x0, y0, x1, y1).intersected(fullSurf);
                    if (!mapped.isEmpty()) {
                        sc->committedRegions.accumulatedDamage.add(mapped);
                    }
                }
            }
        } else {
            for (const RectI& r : snapshot.bufferDamage.rects()) {
                const RectI transformed =
                    scaleRectOutward(bufferRectToSurfaceRect(r, sh->committed.bufferWidth, sh->committed.bufferHeight,
                                                             sh->committed.bufferScale, sh->committed.bufferTransform),
                                     xwScale);
                if (!transformed.isEmpty()) {
                    sc->committedRegions.accumulatedDamage.add(transformed);
                }
            }
        }
    }

    for (const FrameCallbackId cbId : snapshot.frameCallbacks) {
        if (cbId.isValid()) {
            m_pendingFrameCallbacks.push_back(cbId);
        }
    }

    // Any previous commit's presentation feedbacks that were never presented are
    // superseded by this newly applied content update.
    if (!sc->latchedPresentationFeedbacks.empty()) {
        m_wlPresentation.sendDiscarded(sc->latchedPresentationFeedbacks);
        sc->latchedPresentationFeedbacks.clear();
    }
    sc->latchedPresentationFeedbacks = std::move(snapshot.presentationFeedbacks);

    if (snapshot.fifoSetBarrier && !isNullBufferUnmap) {
        sh->committed.fifoBarrierActive = true;
    }

    // Apply synced subsurface z-order ops queued on this parent surface.
    for (const SubsurfaceOrderOp& op : snapshot.subsurfaceOrderOps) {
        const SubsurfaceHot* const sub = m_subsurfaces.hot(op.subsurface);
        if (!sub || sub->parentSurface != surfaceId) {
            continue;
        }
        const SurfaceHot* const subSurf = m_surfaces.hot(sub->surface);
        const SurfaceHot* const sibSurf = m_surfaces.hot(op.sibling);
        if (!subSurf || !sibSurf) {
            continue;
        }
        NodeId targetNode;
        if (op.sibling == surfaceId) {
            targetNode = sh->contentNode;
        } else {
            const SubsurfaceHot* const sibSub = m_subsurfaces.hot(sibSurf->subsurface);
            if (!sibSub || sibSub->parentSurface != surfaceId) {
                continue;
            }
            targetNode = sibSurf->containerNode;
        }
        if (op.kind == SubsurfaceOrderOp::Kind::PlaceAbove) {
            m_scene.placeAfter(subSurf->containerNode, targetNode);
        } else {
            m_scene.placeBefore(subSurf->containerNode, targetNode);
        }
    }

    // Apply synced subsurface position updates captured at this parent commit.
    for (const SubsurfacePositionOp& op : snapshot.subsurfacePositionOps) {
        SubsurfaceHot* const sub = m_subsurfaces.hot(op.subsurface);
        if (!sub || sub->parentSurface != surfaceId) {
            continue;
        }
        if (sub->x != op.x || sub->y != op.y) {
            childPositionsChanged = true;
            movedChildren.push_back(sub->surface);
        }
        sub->x = op.x;
        sub->y = op.y;
        if (const SurfaceHot* const childSurf = m_surfaces.hot(sub->surface)) {
            m_scene.setPosition(childSurf->containerNode, op.x, op.y);
        }
    }

    // Apply synced xdg_surface / xdg_toplevel / xdg_popup extension state.
    // A view whose committed xdg_toplevel min or max size changed. Notified after the map below.
    ViewId sizeHintsChangedView;
    if (xdg) {
        if (snapshot.xdgState.hasWindowGeometry) {
            xdg->windowGeometry = snapshot.xdgState.windowGeometry;
            sh->committed.windowGeometry = snapshot.xdgState.windowGeometry;
        }
        if (sh->committed.mapped) {
            // The surface and its subsurfaces have their sizes and positions of this commit. A new window geometry
            // origin moves the whole tree, so the old and the new visual bounds are damaged.
            const XdgToplevelHot* const wgTl = xdg->toplevel.isValid() ? m_xdgToplevels.hot(xdg->toplevel) : nullptr;
            const ViewId wgView = wgTl ? wgTl->view : ViewId{};
            const ViewHot* const wgVh = wgView.isValid() ? m_views.hot(wgView) : nullptr;
            const RectI oldVisual = (wgVh && wgVh->mapped) ? viewDamageBounds(wgView, wgVh->geometry) : RectI{};
            if (applyXdgWindowGeometry(sh->xdgSurface) && !oldVisual.isEmpty()) {
                damageGlobalRect(oldVisual);
                if (const ViewHot* const movedVh = m_views.hot(wgView)) {
                    damageGlobalRect(viewDamageBounds(wgView, movedVh->geometry));
                }
            }
        }
        // The repositioned popup moved with its subsurfaces and child popups, at their final sizes.
        if (popupRepositioned && sh->committed.mapped) {
            syncSurfaceTreeMoved(surfaceId);
        }
        if (xdg->toplevel.isValid()) {
            if (XdgToplevelHot* const tl = m_xdgToplevels.hot(xdg->toplevel)) {
                bool sizeHintsChanged = false;
                if (snapshot.xdgState.hasMinSize) {
                    sizeHintsChanged = sizeHintsChanged || tl->minWidth != snapshot.xdgState.minWidth
                        || tl->minHeight != snapshot.xdgState.minHeight;
                    tl->minWidth = snapshot.xdgState.minWidth;
                    tl->minHeight = snapshot.xdgState.minHeight;
                }
                if (snapshot.xdgState.hasMaxSize) {
                    sizeHintsChanged = sizeHintsChanged || tl->maxWidth != snapshot.xdgState.maxWidth
                        || tl->maxHeight != snapshot.xdgState.maxHeight;
                    tl->maxWidth = snapshot.xdgState.maxWidth;
                    tl->maxHeight = snapshot.xdgState.maxHeight;
                }
                if ((tl->maxWidth > 0 && tl->minWidth > tl->maxWidth)
                    || (tl->maxHeight > 0 && tl->minHeight > tl->maxHeight)) {
                    if (const XdgToplevelCold* const tlc = m_xdgToplevels.cold(xdg->toplevel)) {
                        if (tlc->resource) {
                            wl_resource_post_error(tlc->resource, XDG_TOPLEVEL_ERROR_INVALID_SIZE,
                                                   "min size cannot exceed max size");
                            return;
                        }
                    }
                }
                if (sizeHintsChanged) {
                    sizeHintsChangedView = tl->view;
                }
                if (snapshot.xdgState.hasIcon) {
                    setToplevelIcon(xdg->toplevel, std::move(snapshot.xdgState.icon));
                }
            }
        }

        // Send initial preferred output hints and initial configure on the first empty commit after role creation. When
        // another null buffer waits, the first empty commit after that one gets them.
        if (!xdg->initialConfigureSent && !sh->committed.mapped && !isNullBufferUnmap && xdg->queuedResets == 0) {
            bool sessionRestored = false;
            const RectI restoredGeom = xdg->toplevel.isValid()
                ? m_xdgSessionManagement.applyPendingRestore(xdg->toplevel, sessionRestored)
                : RectI{};
            const RectI stateInitial = xdg->toplevel.isValid() ? placeToplevelForInitialState(xdg->toplevel) : RectI{};
            RectI initial = !stateInitial.isEmpty() ? stateInitial : restoredGeom;
            if (const XdgToplevelHot* const tl = m_xdgToplevels.hot(xdg->toplevel); tl && stateInitial.isEmpty()) {
                if (const RectI opening = openingGeometryFor(tl->view); !opening.isEmpty()) {
                    initial = opening;
                }
            }
            OutputId hintOutput = m_outputs.empty() ? OutputId{} : m_outputs.ids().front();
            if (const XdgToplevelHot* const tl = m_xdgToplevels.hot(xdg->toplevel)) {
                const ViewHot* const vh = m_views.hot(tl->view);
                if (const OutputHot* const oh = vh ? m_outputs.hot(vh->output) : nullptr; oh && oh->enabled) {
                    hintOutput = vh->output;
                }
            }
            if (hintOutput.isValid()) {
                sendPreferredOutputHints(surfaceId, hintOutput);
            }
            if (xdg->toplevel.isValid()) {
                if (sessionRestored) {
                    m_xdgSessionManagement.emitPendingToplevelRestored(xdg->toplevel);
                }
                const std::uint32_t serial =
                    m_xdgShell.sendToplevelConfigure(xdg->toplevel, initial.width, initial.height);
                xdg->initialConfigureSent = true;
                if (const XdgToplevelHot* const tl = m_xdgToplevels.hot(xdg->toplevel)) {
                    if (ViewHot* const vh = m_views.hot(tl->view); vh && vh->fitAtInitialConfigure) {
                        vh->fitAtInitialConfigure = false;
                        if (initial.isEmpty()) {
                            vh->fitAfterConfigureSerial = serial;
                        }
                    }
                }
            } else if (xdg->popup.isValid()) {
                if (XdgPopupHot* const pop = m_xdgPopups.hot(xdg->popup)) {
                    const bool hasLiveParent =
                        (pop->parentXdgSurface.isValid() && m_xdgSurfaces.alive(pop->parentXdgSurface))
                        || (pop->parentLayerSurface.isValid() && m_layerSurfaces.alive(pop->parentLayerSurface));
                    if (!hasLiveParent) {
                        m_xdgShell.postWmBaseError(sh->xdgSurface, XDG_WM_BASE_ERROR_INVALID_POPUP_PARENT,
                                                   "xdg_popup committed without a live parent");
                        return;
                    }
                    // Only now the popup has each parent. A place that waits for the client is out of date.
                    pop->hasPendingGeometry = false;
                    pop->geometry = placeXdgPopup(xdg->popup);
                    syncXdgPopupPosition(xdg->popup);
                    m_xdgShell.sendPopupConfigure(xdg->popup, pop->geometry.x, pop->geometry.y, pop->geometry.width,
                                                  pop->geometry.height);
                    xdg->initialConfigureSent = true;
                }
            }
        }
    }

    bool layerNeedsRecompute = false;
    bool staticBackdropTouched = false;
    OutputId layerRecomputeOutput;
    if (layerSurf && !layerSurf->closed) {
        const std::uint32_t prevLayer = layerSurf->layer;
        const bool wasStaticLayer =
            (prevLayer == ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND || prevLayer == ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM);
        const auto& ls = snapshot.layerState;
        if (ls.sizeChanged) {
            layerSurf->desiredWidth = ls.desiredWidth;
            layerSurf->desiredHeight = ls.desiredHeight;
            layerNeedsRecompute = true;
        }
        if (ls.anchorChanged) {
            layerSurf->anchor = ls.anchor;
            layerNeedsRecompute = true;
        }
        if (ls.exclusiveZoneChanged) {
            layerSurf->exclusiveZone = ls.exclusiveZone;
            layerNeedsRecompute = true;
        }
        if (ls.exclusiveEdgeChanged) {
            layerSurf->exclusiveEdge = ls.exclusiveEdge;
            layerNeedsRecompute = true;
        }
        if (ls.marginChanged) {
            layerSurf->marginTop = ls.marginTop;
            layerSurf->marginRight = ls.marginRight;
            layerSurf->marginBottom = ls.marginBottom;
            layerSurf->marginLeft = ls.marginLeft;
            layerNeedsRecompute = true;
        }
        if (ls.keyboardInteractivityChanged) {
            layerSurf->keyboardInteractivity = ls.keyboardInteractivity;
        }
        if (ls.layerChanged) {
            layerSurf->layer = ls.layer;
            m_scene.reparent(sh->containerNode, layerRootNode(layerSurf->layer));
            layerNeedsRecompute = true;
        }

        const bool horizAnchored =
            (layerSurf->anchor & (ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT))
            == (ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
        const bool vertAnchored =
            (layerSurf->anchor & (ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM))
            == (ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM);
        if ((layerSurf->desiredWidth == 0 && !horizAnchored) || (layerSurf->desiredHeight == 0 && !vertAnchored)) {
            if (layerSurfCold && layerSurfCold->resource) {
                wl_resource_post_error(layerSurfCold->resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SIZE,
                                       "zero layer surface dimension requires opposing anchors");
                return;
            }
        }
#ifdef ZWLR_LAYER_SURFACE_V1_SET_EXCLUSIVE_EDGE_SINCE_VERSION
        if (layerSurf->exclusiveEdge != 0
            && (layerSurf->anchor & layerSurf->exclusiveEdge) != layerSurf->exclusiveEdge) {
            if (layerSurfCold && layerSurfCold->resource) {
                wl_resource_post_error(layerSurfCold->resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_EXCLUSIVE_EDGE,
                                       "exclusive edge must be one of the surface's anchored edges");
                return;
            }
        }
#endif

        if (!isNullBufferUnmap) {
            layerSurf->initialCommitted = true;
        }
        // The place of a mapped surface depends on its committed size, which a client can change in a later commit than
        // the one of its request.
        const bool hasNewSize = sh->committed.mapped
            && (layerSurf->geometry.width != sh->committed.surfaceWidth
                || layerSurf->geometry.height != sh->committed.surfaceHeight);
        if ((!layerSurf->initialConfigureSent && !isNullBufferUnmap) || layerNeedsRecompute || hasNewSize
            || (wasMapped != sh->committed.mapped)) {
            layerNeedsRecompute = true;
            layerRecomputeOutput = layerSurf->output;
        }
        const bool isStaticLayer = (layerSurf->layer == ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND
                                    || layerSurf->layer == ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM);
        if (wasStaticLayer || isStaticLayer) {
            staticBackdropTouched = true;
        }
    }

    // Notify XWayland WM before computing visibility so WL_SURFACE_SERIAL
    // association and initial map take effect for this commit's visibility,
    // output enter, and presentation feedback latching.
    if (snapshot.hasXwaylandSerial && m_xwaylandHooks.onSurfaceSerialCommitted) {
        m_xwaylandHooks.onSurfaceSerialCommitted(m_xwaylandHooks.userData, surfaceId, sh->committed.xwaylandSerial);
    }
    if (sh->role == SurfaceRole::XwaylandSurface && m_xwaylandHooks.onSurfaceCommitted) {
        m_xwaylandHooks.onSurfaceCommitted(m_xwaylandHooks.userData, surfaceId);
    }
    sh = m_surfaces.hot(surfaceId);
    sc = m_surfaces.cold(surfaceId);
    if (!sh || !sc) {
        return;
    }
    xdg = sh->xdgSurface.isValid() ? m_xdgSurfaces.hot(sh->xdgSurface) : nullptr;
    layerSurf = sh->layerSurface.isValid() ? m_layerSurfaces.hot(sh->layerSurface) : nullptr;
    lockSurf = sh->lockSurface.isValid() ? m_sessionLockSurfaces.hot(sh->lockSurface) : nullptr;

    bool hasLiveMappableRole = (sh->role != SurfaceRole::None);
    if (sh->role == SurfaceRole::Subsurface) {
        const SubsurfaceHot* const sub = m_subsurfaces.hot(sh->subsurface);
        hasLiveMappableRole = (sub != nullptr && sub->parentSurface.isValid() && m_surfaces.alive(sub->parentSurface));
    } else if (sh->role == SurfaceRole::XdgPopup) {
        const XdgPopupHot* const pop = (xdg && xdg->popup.isValid()) ? m_xdgPopups.hot(xdg->popup) : nullptr;
        hasLiveMappableRole = pop != nullptr
            && ((pop->parentXdgSurface.isValid() && m_xdgSurfaces.alive(pop->parentXdgSurface))
                || (pop->parentLayerSurface.isValid() && m_layerSurfaces.alive(pop->parentLayerSurface)));
    } else if (sh->role == SurfaceRole::LayerSurface) {
        hasLiveMappableRole = (layerSurf != nullptr && layerSurf->configured && !layerSurf->closed);
    } else if (sh->role == SurfaceRole::SessionLock) {
        hasLiveMappableRole = (lockSurf != nullptr && lockSurf->active && lockSurf->configured && m_sessionLocked);
    } else if (sh->role == SurfaceRole::DragIcon) {
        hasLiveMappableRole = (m_wlDataDevice.isDragActive() && m_wlDataDevice.dragIconSurface() == surfaceId);
    } else if (sh->role == SurfaceRole::XwaylandSurface) {
        const ViewHot* const xvh = sh->xwaylandView.isValid() ? m_views.hot(sh->xwaylandView) : nullptr;
        hasLiveMappableRole = (xvh != nullptr && xvh->mapped) || sh->xwaylandOverrideRedirect;
    } else if (sh->role == SurfaceRole::InputPopup) {
        hasLiveMappableRole = m_textInputMethod.isPopupActive(surfaceId);
    }
    const bool isCursorRole = (sh->role == SurfaceRole::Cursor);
    bool isShadedView = false;
    if (const ViewId vid = viewIdFromSurface(surfaceId); vid.isValid()) {
        if (const ViewHot* const vh = m_views.hot(vid)) {
            isShadedView = vh->shaded;
        }
    }
    if (!staticBackdropTouched && sh->containerNode.isValid() && !m_scene.isInFrontOfLayer(sh->containerNode)
        && (m_scene.isAncestor(m_layerBackground, sh->containerNode)
            || m_scene.isAncestor(m_layerBottom, sh->containerNode))) {
        staticBackdropTouched = true;
    }
    const bool contentVisible = sh->committed.mapped && hasLiveMappableRole && (!xdg || xdg->configured);
    const bool hiddenTopLayer = layerSurf != nullptr && layerSurf->hiddenByFullscreen;
    const bool sceneVisible = contentVisible && !isCursorRole && !isShadedView && !hiddenTopLayer;
    m_scene.setEnabled(sh->containerNode, sceneVisible);
    m_scene.setEnabled(sh->contentNode, sceneVisible);
    // A commit can wait in its queue until a later drag, so the drag of the commit counts.
    if (snapshot.iconDrag != 0 && snapshot.iconDrag == m_wlDataDevice.dragOfIcon(surfaceId)) {
        m_wlDataDevice.moveDragIcon(snapshot.offsetX, snapshot.offsetY);
    }

    if (layerNeedsRecompute && layerRecomputeOutput.isValid()) {
        if (layerSurf && !layerSurf->initialConfigureSent) {
            sendPreferredOutputHints(surfaceId, layerRecomputeOutput);
        }
        recomputeOutputLayers(layerRecomputeOutput);
    }
    if (layerSurf) {
        updateLayerKeyboardFocus();
    }
    if (lockSurf && contentVisible) {
        if (const OutputHot* const oh = m_outputs.hot(lockSurf->output)) {
            m_scene.setPosition(sh->containerNode, oh->logicalGeometry.x, oh->logicalGeometry.y);
        }
        if (m_sessionLocked) {
            focusLockSurface();
        }
    }

    if (xdg && xdg->toplevel.isValid()) {
        if (const XdgToplevelHot* const tl = m_xdgToplevels.hot(xdg->toplevel)) {
            if (ViewHot* const vh = m_views.hot(tl->view)) {
                const bool viewWasMapped = vh->mapped;
                const RectI prevGeom = vh->geometry;
                vh->mapped = contentVisible;
                if (contentVisible) {
                    if (vh->croppedLateClient) {
                        const bool ackReached = snapshot.xdgState.hasAckedSerial
                            && static_cast<std::int32_t>(snapshot.xdgState.ackedSerial - vh->cropExpectedSerial) >= 0;
                        const bool syntheticFits = vh->cropExpectedSerial == 0 && committedFrameFits(*vh);
                        if (ackReached || syntheticFits) {
                            vh->croppedLateClient = false;
                            vh->cropExpectedSerial = 0;
                            setViewContentClipped(*vh, false);
                            vh->geometry.width = xdg->effectiveGeometry.width;
                            vh->geometry.height = xdg->effectiveGeometry.height;
                            takeTabSize(tl->view, /*acknowledged=*/true, snapshot.bufferAttached);
                            m_scene.setSize(vh->viewRootNode, vh->geometry.width, vh->geometry.height);
                        } else {
                            // The crop clips at the frame, and the window geometry of this commit moved it.
                            setViewContentClipped(*vh, true);
                        }
                    } else {
                        // The frame of the view is the window geometry, not the surface with its shadows.
                        vh->geometry.width = xdg->effectiveGeometry.width;
                        vh->geometry.height = xdg->effectiveGeometry.height;
                        takeTabSize(tl->view, snapshot.xdgState.hasAckedSerial, snapshot.bufferAttached);
                        m_scene.setSize(vh->viewRootNode, vh->geometry.width, vh->geometry.height);
                    }
                } else {
                    vh->croppedLateClient = false;
                    vh->cropExpectedSerial = 0;
                    setViewContentClipped(*vh, false);
                    if (viewWasMapped) {
                        releaseUnmappedView(tl->view);
                    }
                }
                syncViewVisibility(tl->view);
                if (contentVisible && !viewWasMapped) {
                    // Place newly mapped unplaced floating windows using m_windowBehavior.floatingPlacement.
                    // Keep the outer frame inside usableArea so neither CSD nor SSD windows clip behind an
                    // exclusive zone.
                    if (!vh->hasExplicitGeometry && !isViewFullscreen(tl->view) && !isViewMaximized(tl->view)
                        && vh->geometry.x == 0 && vh->geometry.y == 0) {
                        if (!vh->outputChosen
                            && m_windowBehavior.floatingPlacement == FloatingPlacementPolicy::UnderCursor) {
                            const std::int32_t ptrX = static_cast<std::int32_t>(std::lround(m_input.pointerX()));
                            const std::int32_t ptrY = static_cast<std::int32_t>(std::lround(m_input.pointerY()));
                            for (const OutputId oid : m_outputs.ids()) {
                                const OutputHot* const candOh = m_outputs.hot(oid);
                                if (candOh && candOh->enabled && candOh->logicalGeometry.contains(ptrX, ptrY)) {
                                    if (vh->output != oid) {
                                        vh->output = oid;
                                        if (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput) {
                                            const WorkspaceId outWs = activeWorkspaceForOutput(oid);
                                            if (outWs.isValid()) {
                                                vh->workspace = outWs;
                                            }
                                        }
                                        syncViewVisibility(tl->view);
                                    }
                                    break;
                                }
                            }
                        }
                        const OutputHot* const oh = m_outputs.hot(vh->output);
                        const RectI area = oh ? oh->workArea() : RectI{};
                        const ExclusiveInsets insets = viewDecorationInsets(tl->view);
                        const std::int32_t insetW = insets.left + insets.right;
                        const std::int32_t insetH = insets.top + insets.bottom;
                        if (!area.isEmpty() && area.width >= 640 && area.height >= 480
                            && area.width >= vh->geometry.width + std::max<std::int32_t>(64, insetW)
                            && area.height >= vh->geometry.height + insetH + 48) {
                            const std::int32_t minX = area.x + std::max<std::int32_t>(16, insets.left);
                            const std::int32_t minY = area.y + insets.top + 12;
                            const std::int32_t maxX = std::max(minX,
                                                               area.x + area.width - vh->geometry.width
                                                                   - std::max<std::int32_t>(16, insets.right));
                            const std::int32_t maxY = std::max(minY,
                                                               area.y + area.height - vh->geometry.height
                                                                   - std::max<std::int32_t>(16, insets.bottom));
                            std::int32_t placedX = minX;
                            std::int32_t placedY = minY;
                            switch (m_windowBehavior.floatingPlacement) {
                            case FloatingPlacementPolicy::Centered:
                                placedX = area.x + insets.left + (area.width - insetW - vh->geometry.width) / 2;
                                placedY = area.y + insets.top + (area.height - insetH - vh->geometry.height) / 2;
                                break;
                            case FloatingPlacementPolicy::UnderCursor:
                                placedX =
                                    static_cast<std::int32_t>(std::lround(m_input.pointerX())) - vh->geometry.width / 2;
                                placedY = static_cast<std::int32_t>(std::lround(m_input.pointerY()))
                                    - vh->geometry.height / 2;
                                break;
                            case FloatingPlacementPolicy::Smart: {
                                // Pick the candidate position in usableArea with minimum overlap against visible views.
                                std::vector<RectI> obstacles;
                                for (const ViewId otherId : m_stackingOrder) {
                                    if (otherId == tl->view || !isViewVisibleOnActiveWorkspace(otherId)) {
                                        continue;
                                    }
                                    const RectI frame = viewFrameGeometry(otherId);
                                    if (!frame.isEmpty()) {
                                        obstacles.push_back(frame);
                                    }
                                }
                                auto overlapArea = [&](std::int32_t cx, std::int32_t cy) -> std::int64_t {
                                    const RectI cand = contentToFrameGeometry(
                                        tl->view, RectI{cx, cy, vh->geometry.width, vh->geometry.height});
                                    std::int64_t total = 0;
                                    for (const RectI& ob : obstacles) {
                                        const RectI inter = cand.intersected(ob);
                                        if (!inter.isEmpty()) {
                                            total += static_cast<std::int64_t>(inter.width)
                                                * static_cast<std::int64_t>(inter.height);
                                        }
                                    }
                                    return total;
                                };
                                const std::int32_t midX =
                                    area.x + insets.left + (area.width - insetW - vh->geometry.width) / 2;
                                const std::int32_t midY =
                                    area.y + insets.top + (area.height - insetH - vh->geometry.height) / 2;
                                std::vector<std::pair<std::int32_t, std::int32_t>> candidates{
                                    {minX, minY}, {maxX, minY}, {minX, maxY}, {maxX, maxY}, {midX, midY},
                                };
                                for (const RectI& ob : obstacles) {
                                    candidates.emplace_back(ob.right() + insets.left + 12,
                                                            std::max(minY, ob.y + insets.top));
                                    candidates.emplace_back(ob.x - vh->geometry.width - insets.right - 12,
                                                            std::max(minY, ob.y + insets.top));
                                    candidates.emplace_back(ob.x + insets.left, ob.bottom() + insets.top + 12);
                                }
                                std::int64_t bestOverlap = std::numeric_limits<std::int64_t>::max();
                                for (const auto& [rawX, rawY] : candidates) {
                                    const std::int32_t cx = std::clamp(rawX, minX, maxX);
                                    const std::int32_t cy = std::clamp(rawY, minY, maxY);
                                    const std::int64_t ov = overlapArea(cx, cy);
                                    if (ov < bestOverlap) {
                                        bestOverlap = ov;
                                        placedX = cx;
                                        placedY = cy;
                                        if (ov == 0) {
                                            break;
                                        }
                                    }
                                }
                                break;
                            }
                            case FloatingPlacementPolicy::Cascade:
                            default: {
                                const std::uint64_t seq = m_floatingCascadeIndex++;
                                const std::int32_t step = static_cast<std::int32_t>(seq % 6) * 40;
                                placedX = area.x + std::max<std::int32_t>(48, insets.left) + step;
                                placedY = area.y + insets.top + 36 + step;
                                break;
                            }
                            }
                            vh->geometry.x = std::clamp(placedX, minX, maxX);
                            vh->geometry.y = std::clamp(placedY, minY, maxY);
                            vh->pendingGeometry = vh->geometry;
                            m_scene.setGeometry(vh->viewRootNode, vh->geometry);
                            syncViewDecorations(tl->view);
                        } else if (!area.isEmpty()) {
                            const RectI clamped = clampContentGeometryToUsableArea(tl->view, vh->geometry, area);
                            if (clamped != vh->geometry) {
                                const bool sizeChanged =
                                    (clamped.width != vh->geometry.width || clamped.height != vh->geometry.height);
                                vh->geometry = clamped;
                                vh->pendingGeometry = clamped;
                                m_scene.setGeometry(vh->viewRootNode, vh->geometry);
                                // A sized configure that carries the tiled states follows.
                                const bool configureFollows = sizeChanged && xdg->initialConfigureSent;
                                if (configureFollows) {
                                    holdTiledStates(tl->view);
                                }
                                syncViewDecorations(tl->view);
                                if (configureFollows) {
                                    releaseTiledStates(tl->view);
                                    const std::uint32_t serial =
                                        m_xdgShell.sendToplevelConfigure(xdg->toplevel, clamped.width, clamped.height);
                                    if (serial != 0) {
                                        vh->croppedLateClient = true;
                                        vh->cropExpectedSerial = serial;
                                        setViewContentClipped(*vh, true);
                                    }
                                }
                            }
                        }
                    }
                    vh->outputChosen = false;
                    prepareViewStableIdForMap(tl->view);
                    offerFocusToNewView(tl->view);
                    m_foreignToplevel.onViewMapped(tl->view);
                    if (m_placementObserver.onViewMapped) {
                        m_placementObserver.onViewMapped(m_placementObserver.userData, tl->view);
                    }
                    m_xdgSessionManagement.onToplevelStateChanged(xdg->toplevel, /*persistNow=*/true);
                    if (const ViewHot* const postMapVh = m_views.hot(tl->view); postMapVh && postMapVh->mapped
                        && m_effectsConfig.animationsEnabled && m_effectsConfig.windowAnimMs > 0) {
                        // Plain opacity fade fallback (used under reduced motion or without an animation pack).
                        // AnimationPackController upgrades WindowOpen to the default "fade" animation pack.
                        startViewTransform2D(tl->view, 1.0f, 1.0f, 0.0f, m_effectsConfig.windowAnimMs);
                    }
                    if (m_scriptingObserver.onViewMapped && !m_shuttingDown) {
                        m_scriptingObserver.onViewMapped(m_scriptingObserver.userData, tl->view);
                    }
                    applyActivationsBeforeMap(tl->view);
                } else if (!contentVisible && viewWasMapped) {
                    m_xdgSessionManagement.onToplevelUnmapped(xdg->toplevel);
                    m_wlDataDevice.onToplevelUnmappedOrDestroyed(xdg->toplevel);
                    m_foreignToplevel.onViewClosed(tl->view);
                    m_extImageCopyCapture.onViewClosed(tl->view);
                    if (m_input.activeView() == tl->view) {
                        focusTopmostMappedView(focusHeirOf(tl->view));
                    }
                    if (m_placementObserver.onViewUnmapped) {
                        m_placementObserver.onViewUnmapped(m_placementObserver.userData, tl->view);
                    }
                    if (m_scriptingObserver.onViewUnmapped && !m_shuttingDown) {
                        m_scriptingObserver.onViewUnmapped(m_scriptingObserver.userData, tl->view);
                    }
                } else if (contentVisible && vh->geometry != prevGeom) {
                    // The client changed the size of its frame, which can move most of it to another output.
                    // Placement hears of the change with the new output.
                    if (vh->geometry.width != prevGeom.width || vh->geometry.height != prevGeom.height) {
                        syncViewOutputToClientFrame(tl->view, /*moved=*/false);
                    }
                    if (const ViewHot* const changed = m_views.hot(tl->view);
                        changed && m_placementObserver.onViewGeometryChanged) {
                        m_placementObserver.onViewGeometryChanged(m_placementObserver.userData, tl->view,
                                                                  changed->geometry);
                    }
                    if (const ViewHot* const changed = m_views.hot(tl->view)) {
                        m_xdgSessionManagement.onToplevelStateChanged(
                            xdg->toplevel,
                            /*persistNow=*/!(changed->interactiveMoving || changed->interactiveResizing));
                    }
                }
                // The client acked a 0x0 configure (in this commit or an earlier one) and shows a size of its own:
                // fit it into the usable area, so that a title bar at the output origin does not stay above the
                // top edge. At the first map this runs after floating placement. The observers above may have
                // changed the view table, so read the row again.
                if (ViewHot* const fitVh = m_views.hot(tl->view); fitVh && contentVisible
                    && fitVh->fitAfterConfigureSerial != 0 && xdg->configured
                    && static_cast<std::int32_t>(xdg->lastAckedSerial - fitVh->fitAfterConfigureSerial) >= 0) {
                    fitVh->fitAfterConfigureSerial = 0;
                    (void)clampMappedViewToOutputUsableArea(tl->view);
                }
                if (isNullBufferUnmap) {
                    // After the unmap observers above, so that they see the state that the window had.
                    discardToplevelState(xdg->toplevel);
                }
            }
        }
    }
    // After the map and geometry notifications above: the placement handler can float or
    // relayout the view at once, and the code above holds slot pointers. On a map commit the
    // map handler already took this minimum, so the report finds no change.
    if (sizeHintsChangedView.isValid()) {
        notifyViewSizeHintsChanged(sizeHintsChangedView);
        sh = m_surfaces.hot(surfaceId);
        sc = m_surfaces.cold(surfaceId);
        if (!sh || !sc) {
            return;
        }
    }

    if (sh->role == SurfaceRole::XwaylandSurface && sh->xwaylandView.isValid()) {
        if (ViewHot* const vh = m_views.hot(sh->xwaylandView); vh && contentVisible && vh->croppedLateClient) {
            if (sh->committed.surfaceWidth <= vh->geometry.width
                && sh->committed.surfaceHeight <= vh->geometry.height) {
                vh->croppedLateClient = false;
                vh->cropExpectedSerial = 0;
                setViewContentClipped(*vh, false);
            }
        }
    }

    if (sh->role == SurfaceRole::Subsurface
        && (childPositionsChanged || sh->committed.mapped != treeOldMapped || sh->committed.surfaceWidth != treeOldWidth
            || sh->committed.surfaceHeight != treeOldHeight)) {
        // A synced subsurface applies after its parent, so the bounds of the tree change here. A commit that
        // changes none of them (a new frame of a video) does not walk the tree.
        refreshTreeWindowGeometry(surfaceId);
        sh = m_surfaces.hot(surfaceId);
        sc = m_surfaces.cold(surfaceId);
        if (!sh || !sc) {
            return;
        }
    }

    if (staticBackdropTouched) {
        markStaticBackdropDirty();
    }
    syncSurfaceBackgroundBlur(surfaceId);

    if (contentVisible) {
        if (const ViewId updatedView = viewIdFromSurface(rootSurfaceOf(surfaceId)); updatedView.isValid()) {
            m_extImageCopyCapture.onViewUpdated(updatedView);
            damagePortalsForView(updatedView);
        }
        if (isCursorRole) {
            sc->committedRegions.accumulatedDamage.clear();
            notifyCursorChanged();
            if (m_cursor.visible && m_cursor.surface == surfaceId && m_cursor.width > 0 && m_cursor.height > 0) {
                damageGlobalRect(RectI{m_cursor.logicalX - m_cursor.hotspotX, m_cursor.logicalY - m_cursor.hotspotY,
                                       m_cursor.width, m_cursor.height});
            }
        } else if (hiddenTopLayer) {
            // A top-layer surface under a fullscreen view is not on screen. Its commits damage nothing.
            // The scene change that shows it again damages every output.
            sc->committedRegions.accumulatedDamage.clear();
        } else {
            // The glass above the static backdrop blurs these pixels, and shows them around the damage.
            const std::int32_t blurReach = staticBackdropTouched && isBackgroundBlurAvailable()
                ? blurReachLogical(blurParams(m_effectsConfig), 1.0)
                : 0;
            const RectI newGlobalRect = m_scene.globalGeometry(sh->contentNode);
            const RectI crop = m_scene.cropOf(sh->contentNode);
            if (!wasMapped || oldGlobalRect != newGlobalRect || snapshot.scaleChanged || snapshot.transformChanged
                || snapshot.opaqueRegionChanged || snapshot.alphaMultiplierChanged || snapshot.viewportSourceChanged
                || snapshot.viewportDestChanged || snapshot.blurRegionChanged) {
                if (!oldGlobalRect.isEmpty()) {
                    damageCroppedRect(oldGlobalRect.outset(blurReach), crop);
                }
                if (!newGlobalRect.isEmpty()) {
                    damageCroppedRect(newGlobalRect.outset(blurReach), crop);
                }
                sc->committedRegions.accumulatedDamage.clear();
            } else if (!sc->committedRegions.accumulatedDamage.isEmpty()) {
                for (const RectI& r : sc->committedRegions.accumulatedDamage.rects()) {
                    const RectI globalDmg = r.translated(newGlobalRect.x, newGlobalRect.y).intersected(newGlobalRect);
                    if (!globalDmg.isEmpty()) {
                        damageCroppedRect(globalDmg.outset(blurReach), crop);
                    }
                }
                sc->committedRegions.accumulatedDamage.clear();
            }
            // A surface that maps, moves or changes its size can enter or leave an output. When it moves, its
            // subsurfaces and popups move with it.
            if (!wasMapped || oldGlobalRect.x != newGlobalRect.x || oldGlobalRect.y != newGlobalRect.y) {
                syncSurfaceTreeMoved(surfaceId);
            } else if (oldGlobalRect != newGlobalRect) {
                updateSurfacePrimaryOutput(surfaceId);
            }
            if (!sc->latchedPresentationFeedbacks.empty()) {
                bool targetSleeping = false;
                if (sh->committed.primaryOutput.isValid()) {
                    const OutputHot* const poh = m_outputs.hot(sh->committed.primaryOutput);
                    targetSleeping = poh && isOutputHardwareSleeping(sh->committed.primaryOutput, *poh);
                } else if (sh->committed.activeOutputsMask != 0) {
                    bool anySleeping = false;
                    bool anyAwake = false;
                    for (const OutputId oid : m_outputs.ids()) {
                        if (const OutputHot* const aoh = m_outputs.hot(oid); aoh && aoh->enabled && aoh->bitIndex < 64
                            && (sh->committed.activeOutputsMask & (std::uint64_t{1} << aoh->bitIndex)) != 0) {
                            if (isOutputHardwareSleeping(oid, *aoh)) {
                                anySleeping = true;
                            } else {
                                anyAwake = true;
                                break;
                            }
                        }
                    }
                    targetSleeping = anySleeping && !anyAwake;
                }
                if (targetSleeping) {
                    m_wlPresentation.sendDiscarded(sc->latchedPresentationFeedbacks);
                    sc->latchedPresentationFeedbacks.clear();
                }
            }
        }
    } else {
        if (wasMapped) {
            m_wlSeat.onSurfaceUnmapped(surfaceId);
        }
        if (!sc->latchedPresentationFeedbacks.empty()) {
            m_wlPresentation.sendDiscarded(sc->latchedPresentationFeedbacks);
            sc->latchedPresentationFeedbacks.clear();
        }
        if (isCursorRole) {
            if (m_cursor.visible && m_cursor.surface == surfaceId && m_cursor.width > 0 && m_cursor.height > 0) {
                damageGlobalRect(RectI{m_cursor.logicalX - m_cursor.hotspotX, m_cursor.logicalY - m_cursor.hotspotY,
                                       m_cursor.width, m_cursor.height});
            }
        } else if (!oldGlobalRect.isEmpty()) {
            damageGlobalRect(oldGlobalRect);
        }
        if (isNullBufferUnmap) {
            sc->committedRegions.accumulatedDamage.clear();
        }
        clearSurfaceOutputs(surfaceId);
    }

    for (const SurfaceId child : movedChildren) {
        if (const SurfaceHot* const childSh = m_surfaces.hot(child); childSh && childSh->committed.mapped) {
            syncSurfaceTreeMoved(child);
        }
    }

    // Apply double-buffered pointer constraint region/hint committed with this surface.
    m_wlSeat.onSurfaceCommitted(surfaceId);
    m_textInputMethod.onSurfaceCommitted(surfaceId);
    m_xdgDecoration.onSurfaceCommitted(surfaceId);

    // Unlock any synchronized child subsurface commits gated on this parent commit.
    unlockSynchronizedChildren(surfaceId);

    // If no FIFO barrier is active (normal commit without set_barrier, or null-buffer unmap),
    // unlock the next queued wait_barrier commit without re-entering drainReady().
    m_wlFifo.unlockNextBlockedIfBarrierClear(surfaceId);
}

void Compositor::sendPreferredOutputHints(SurfaceId surfaceId, OutputId outputId)
{
    SurfaceHot* const sh = m_surfaces.hot(surfaceId);
    const SurfaceCold* const sc = m_surfaces.cold(surfaceId);
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!sh || !sc || !sc->resource || !oh) {
        return;
    }
    const bool isScaledXwayland = (sh->role == SurfaceRole::XwaylandSurface && sh->committed.xwaylandScale > 1.0001);
    const std::int32_t prefScale = isScaledXwayland ? 1 : oh->wlScale;
    const double prefFracScale = isScaledXwayland ? 1.0 : oh->fractionalScale;
    const int surfaceVersion = wl_resource_get_version(sc->resource);
    if (surfaceVersion >= WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION
        && sh->committed.lastSentPreferredScale != prefScale) {
        sh->committed.lastSentPreferredScale = prefScale;
        wl_surface_send_preferred_buffer_scale(sc->resource, prefScale);
    }
    const std::int32_t prefTransform =
        (sh->committed.isDmabuf && isSurfaceScanoutCandidate(surfaceId)) ? oh->transform : WL_OUTPUT_TRANSFORM_NORMAL;
    if (surfaceVersion >= WL_SURFACE_PREFERRED_BUFFER_TRANSFORM_SINCE_VERSION
        && sh->committed.lastSentPreferredTransform != prefTransform) {
        sh->committed.lastSentPreferredTransform = prefTransform;
        wl_surface_send_preferred_buffer_transform(sc->resource, static_cast<std::uint32_t>(prefTransform));
    }
    m_wlFractionalScale.sendPreferredScale(surfaceId, prefFracScale);
}

void Compositor::clearSurfaceOutputs(SurfaceId surfaceId)
{
    SurfaceHot* const sh = m_surfaces.hot(surfaceId);
    const SurfaceCold* const sc = m_surfaces.cold(surfaceId);
    if (!sh) {
        return;
    }
    const std::uint64_t oldMask = sh->committed.activeOutputsMask;
    sh->committed.activeOutputsMask = 0;
    sh->committed.primaryOutput = {};
    m_wpColorManagement.notifySurfacePreferredChanged(surfaceId,
                                                      preferredColorDescriptionForSurface(surfaceId).identity);
    if (oldMask == 0 || !sc || !sc->resource) {
        return;
    }

    wl_client* const client = wl_resource_get_client(sc->resource);
    for (const OutputId outId : m_outputs.ids()) {
        const OutputHot* const oh = m_outputs.hot(outId);
        if (!oh || oh->bitIndex >= 64) {
            continue;
        }
        if ((oldMask & (std::uint64_t{1} << oh->bitIndex)) != 0) {
            for (wl_resource* outRes : m_outputManager.outputResourcesForClient(outId, client)) {
                wl_surface_send_leave(sc->resource, outRes);
            }
        }
    }
}

void Compositor::syncViewOutputToFrame(ViewId viewId)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return;
    }
    const OutputId prevOutput = vh->output;
    if (const OutputId frameOutput = outputForFrame(vh->geometry); frameOutput.isValid()) {
        vh->output = frameOutput;
    }
    finishViewOutputChange(viewId, prevOutput);
}

void Compositor::syncViewOutputToClientFrame(ViewId viewId, bool moved)
{
    // Placement keeps a tile on the output of its tile, and a maximized or fullscreen view stays on the output of its
    // state, while a part of the frame is on that output. A client that moves its frame off that output moves the view.
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || (!moved && tileOutput(viewId, vh->output).isValid())) {
        return;
    }
    if (hasTiledPlace(viewId) || isViewMaximized(viewId) || isViewFullscreen(viewId)) {
        const OutputHot* const oh = m_outputs.hot(vh->output);
        if (oh && oh->enabled && !vh->geometry.intersected(oh->logicalGeometry).isEmpty()) {
            return;
        }
    }
    syncViewOutputToFrame(viewId);
}

void Compositor::finishViewOutputChange(ViewId viewId, OutputId prevOutput)
{
    notifyViewOutputChange(viewId, prevOutput, reconcileViewOutputWorkspaces(viewId, prevOutput));
}

bool Compositor::reconcileViewOutputWorkspaces(ViewId viewId, OutputId prevOutput)
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || vh->output == prevOutput || m_suppressWorkspaceReconcile) {
        return false;
    }
    return reconcileViewWorkspacesForOutput(viewId, vh->output);
}

void Compositor::notifyViewOutputChange(ViewId viewId, OutputId prevOutput, bool wsChanged)
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || vh->output == prevOutput) {
        return;
    }
    if (wsChanged) {
        syncViewVisibility(viewId);
    }
    m_foreignToplevel.onViewUpdated(viewId);
    if (wsChanged && m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
}

OutputId Compositor::outputForFrame(const RectI& frame) const noexcept
{
    // The output of a view is the output with the most of its frame. Client shadows outside the frame do not count.
    OutputId best;
    std::int64_t bestArea = 0;
    for (const OutputId outId : m_outputs.ids()) {
        const OutputHot* const oh = m_outputs.hot(outId);
        if (!oh || !oh->enabled) {
            continue;
        }
        const RectI overlap = frame.intersected(oh->logicalGeometry);
        const std::int64_t area = static_cast<std::int64_t>(overlap.width) * static_cast<std::int64_t>(overlap.height);
        if (area > bestArea) {
            bestArea = area;
            best = outId;
        }
    }
    return best;
}

void Compositor::updateSurfacePrimaryOutput(SurfaceId surfaceId)
{
    SurfaceHot* const sh = m_surfaces.hot(surfaceId);
    const SurfaceCold* const sc = m_surfaces.cold(surfaceId);
    if (!sh) {
        return;
    }
    if (!sh->committed.mapped) {
        clearSurfaceOutputs(surfaceId);
        return;
    }

    RectI surfRect = m_scene.globalGeometry(sh->contentNode);
    if (const RectI crop = m_scene.cropOf(sh->contentNode); !crop.isEmpty()) {
        surfRect = surfRect.intersected(crop);
    }
    const auto& outIds = m_outputs.ids();

    std::int64_t totalOverlap = 0;
    for (const OutputId outId : outIds) {
        const OutputHot* const oh = m_outputs.hot(outId);
        if (!oh || !oh->enabled || oh->bitIndex >= 64) {
            continue;
        }
        const RectI overlap = surfRect.intersected(oh->logicalGeometry);
        totalOverlap += static_cast<std::int64_t>(overlap.width) * static_cast<std::int64_t>(overlap.height);
    }

    std::uint64_t newMask = 0;
    OutputId bestOutput;
    std::int64_t bestArea = 0;

    if (totalOverlap > 0) {
        for (const OutputId outId : outIds) {
            const OutputHot* const oh = m_outputs.hot(outId);
            if (!oh || !oh->enabled || oh->bitIndex >= 64) {
                continue;
            }
            const RectI overlap = surfRect.intersected(oh->logicalGeometry);
            const std::int64_t area =
                static_cast<std::int64_t>(overlap.width) * static_cast<std::int64_t>(overlap.height);
            if (area > 0 && area * 10 > totalOverlap) {
                newMask |= (std::uint64_t{1} << oh->bitIndex);
                if (area > bestArea) {
                    bestArea = area;
                    bestOutput = outId;
                }
            }
        }
        if (!bestOutput.isValid()) {
            for (const OutputId outId : outIds) {
                const OutputHot* const oh = m_outputs.hot(outId);
                if (!oh || !oh->enabled || oh->bitIndex >= 64) {
                    continue;
                }
                const RectI overlap = surfRect.intersected(oh->logicalGeometry);
                const std::int64_t area =
                    static_cast<std::int64_t>(overlap.width) * static_cast<std::int64_t>(overlap.height);
                if (area > bestArea) {
                    bestArea = area;
                    bestOutput = outId;
                    newMask = (std::uint64_t{1} << oh->bitIndex);
                }
            }
        }
    }

    const std::uint64_t oldMask = sh->committed.activeOutputsMask;
    const OutputId prevPrimary = sh->committed.primaryOutput;
    sh->committed.activeOutputsMask = newMask;
    sh->committed.primaryOutput = bestOutput;
    if (bestOutput != prevPrimary) {
        m_wpColorManagement.notifySurfacePreferredChanged(surfaceId,
                                                          preferredColorDescriptionForSurface(surfaceId).identity);
    }

    if (bestOutput.isValid()) {
        sendPreferredOutputHints(surfaceId, bestOutput);
    }

    if (oldMask != newMask && sc && sc->resource) {
        wl_client* const client = wl_resource_get_client(sc->resource);
        for (const OutputId outId : outIds) {
            const OutputHot* const oh = m_outputs.hot(outId);
            if (!oh || oh->bitIndex >= 64) {
                continue;
            }
            const std::uint64_t bit = std::uint64_t{1} << oh->bitIndex;
            const bool had = (oldMask & bit) != 0;
            const bool has = (newMask & bit) != 0;
            if (had == has) {
                continue;
            }
            for (wl_resource* outRes : m_outputManager.outputResourcesForClient(outId, client)) {
                if (has) {
                    wl_surface_send_enter(sc->resource, outRes);
                } else {
                    wl_surface_send_leave(sc->resource, outRes);
                }
            }
        }
    }
}

void Compositor::releaseSurfaceBuffer(BufferId bufferId, bool hasExplicitRelease, SyncTimelineId releaseTimeline,
                                      std::uint64_t releasePoint, std::vector<FrameCallbackId> releaseCallbacks)
{
    const SyncTimelineId relTl = hasExplicitRelease ? releaseTimeline : SyncTimelineId{};
    const std::uint64_t relPt = hasExplicitRelease ? releasePoint : 0;

    auto appendPendingReleaseCallbacks = [&]() {
        if (!releaseCallbacks.empty()) {
            auto& dst = m_bufferPendingReleaseCallbacks[bufferId];
            dst.insert(dst.end(), releaseCallbacks.begin(), releaseCallbacks.end());
            releaseCallbacks.clear();
        }
    };
    auto fireBufferPendingReleaseCallbacks = [&]() {
        if (const auto it = m_bufferPendingReleaseCallbacks.find(bufferId);
            it != m_bufferPendingReleaseCallbacks.end()) {
            std::vector<FrameCallbackId> pending;
            pending.swap(it->second);
            m_bufferPendingReleaseCallbacks.erase(it);
            fireReleaseCallbacks(pending);
        }
    };

    BufferHot* const bh = m_buffers.hot(bufferId);
    if (!bh || bh->busyCount == 0) {
        if (relTl.isValid()) {
            m_wlSyncObj.signalReleasePointCpu(relTl, relPt);
            unrefSyncTimeline(relTl);
        }
        fireReleaseCallbacks(releaseCallbacks);
        fireBufferPendingReleaseCallbacks();
        return;
    }
    --bh->busyCount;
    const bool stillHeld = (bh->busyCount > 0);

    // A buffer pinned on a KMS direct-scanout plane cannot signal its explicit
    // release timeline or wl_buffer.release until the replacing flip completes.
    if (bh->directScanoutPins > 0) {
        if (relTl.isValid()) {
            m_scanoutDeferredReleases[bufferId].push_back(DeferredScanoutRelease{relTl, relPt});
        }
        appendPendingReleaseCallbacks();
        return;
    }

    if (bh->isDmabuf) {
        if (!stillHeld || relTl.isValid() || !releaseCallbacks.empty()) {
            if (m_dmabufHooks.queueDmabufRelease
                && m_dmabufHooks.queueDmabufRelease(m_dmabufHooks.userData, bufferId, relTl, relPt,
                                                    /*releaseOwnership=*/!stillHeld)) {
                ++bh->pendingAsyncReleases;
                appendPendingReleaseCallbacks();
                return;
            }
            // Buffer was never sampled by the GPU: signal explicit release on CPU immediately.
            if (relTl.isValid()) {
                m_wlSyncObj.signalReleasePointCpu(relTl, relPt);
                unrefSyncTimeline(relTl);
            }
            fireReleaseCallbacks(releaseCallbacks);
        }
        if (stillHeld) {
            return;
        }
    } else {
        if (relTl.isValid()) {
            m_wlSyncObj.signalReleasePointCpu(relTl, relPt);
            unrefSyncTimeline(relTl);
        }
        fireReleaseCallbacks(releaseCallbacks);
        if (stillHeld) {
            return;
        }
    }

    if (bh->pendingAsyncReleases == 0) {
        fireBufferPendingReleaseCallbacks();
        if (bh->clientDestroyed) {
            finalizeDestroyedBuffer(bufferId);
        } else if (const BufferCold* const bc = m_buffers.cold(bufferId); bc && bc->resource) {
            wl_buffer_send_release(bc->resource);
        }
    }
}

void Compositor::completeDmabufRelease(BufferId bufferId, int renderDoneSyncFd, SyncTimelineId releaseTimeline,
                                       std::uint64_t releasePoint)
{
    if (releaseTimeline.isValid()) {
        m_wlSyncObj.signalReleasePointFromSyncFd(releaseTimeline, releasePoint, renderDoneSyncFd);
        unrefSyncTimeline(releaseTimeline);
    } else if (renderDoneSyncFd >= 0) {
        if (const BufferCold* const bc = m_buffers.cold(bufferId)) {
            for (std::uint32_t i = 0; i < bc->dmabuf.planeCount && i < 4; ++i) {
                const int planeFd = bc->dmabuf.planes[i].fd;
                if (planeFd < 0) {
                    continue;
                }
                bool duplicate = false;
                for (std::uint32_t j = 0; j < i; ++j) {
                    if (bc->dmabuf.planes[j].fd == planeFd) {
                        duplicate = true;
                        break;
                    }
                }
                if (!duplicate) {
                    (void)importDmabufSyncFile(planeFd, renderDoneSyncFd, /*writeFence=*/false);
                }
            }
        }
    }

    // Watch the render-done fence before sending wl_buffer.release (workspace#32:
    // never send wl_buffer.release until the release barrier frame's fence signals).
    m_wlSyncObj.watchReleaseFence(bufferId, renderDoneSyncFd);
}

void Compositor::finishDmabufAsyncRelease(BufferId bufferId)
{
    BufferHot* const bh = m_buffers.hot(bufferId);
    if (!bh) {
        return;
    }
    if (bh->pendingAsyncReleases > 0) {
        --bh->pendingAsyncReleases;
    }
    if (bh->pendingAsyncReleases == 0 && bh->directScanoutPins == 0) {
        if (const auto it = m_bufferPendingReleaseCallbacks.find(bufferId);
            it != m_bufferPendingReleaseCallbacks.end()) {
            std::vector<FrameCallbackId> pending;
            pending.swap(it->second);
            m_bufferPendingReleaseCallbacks.erase(it);
            fireReleaseCallbacks(pending);
        }
    }
    if (bh->busyCount == 0 && bh->pendingAsyncReleases == 0) {
        if (bh->clientDestroyed) {
            finalizeDestroyedBuffer(bufferId);
        } else if (const BufferCold* const bc = m_buffers.cold(bufferId); bc && bc->resource) {
            wl_buffer_send_release(bc->resource);
        }
    }
}

void Compositor::markSurfaceShmUploaded(SurfaceId surfaceId)
{
    SurfaceHot* sh = m_surfaces.hot(surfaceId);
    SurfaceCold* sc = m_surfaces.cold(surfaceId);
    if (!sh || !sc) {
        return;
    }
    sh->committed.shmUploadNeeded = false;
    sc->committedRegions.pendingUploadDamage.clear();
    if (sh->committed.bufferHeld && sh->committed.buffer.isValid()) {
        if (const BufferHot* const bh = m_buffers.hot(sh->committed.buffer); bh && bh->isShm) {
            sh->committed.bufferHeld = false;
            std::vector<FrameCallbackId> releaseCbs = std::move(sc->committedReleaseCallbacks);
            sc->committedReleaseCallbacks.clear();
            releaseSurfaceBuffer(sh->committed.buffer, false, {}, 0, std::move(releaseCbs));
        }
    }
}

void Compositor::damageGlobalRect(const RectI& globalLogicalRect) noexcept
{
    damageCroppedRect(globalLogicalRect, RectI{});
}

void Compositor::damageCroppedRect(const RectI& globalLogicalRect, const RectI& crop) noexcept
{
    if (globalLogicalRect.isEmpty()) {
        return;
    }
    for (const OutputId oid : m_outputs.ids()) {
        const OutputHot* const oh = m_outputs.hot(oid);
        if (!oh || !oh->enabled || oh->bitIndex >= 64) {
            continue;
        }
        if (!crop.isEmpty() && !crop.intersects(oh->logicalGeometry)) {
            continue;
        }
        const RectI hit = globalLogicalRect.intersected(oh->logicalGeometry);
        if (!hit.isEmpty()) {
            m_outputDamageRings[oh->bitIndex].addDamage(hit);
            if (!isOutputHardwareSleeping(oid, *oh)) {
                m_outputSchedulers[oh->bitIndex].markDamage();
                m_extImageCopyCapture.onOutputDamaged(oid, hit);
            }
        }
    }
}

void Compositor::damageAllOutputs() noexcept
{
    for (const OutputId oid : m_outputs.ids()) {
        const OutputHot* const oh = m_outputs.hot(oid);
        if (!oh || !oh->enabled || oh->bitIndex >= 64) {
            continue;
        }
        m_outputDamageRings[oh->bitIndex].addWhole();
        if (!isOutputHardwareSleeping(oid, *oh)) {
            m_outputSchedulers[oh->bitIndex].markDamage();
            m_extImageCopyCapture.onOutputDamaged(oid, oh->logicalGeometry);
        }
    }
}

void Compositor::invalidateOutputBuffers(OutputId outputId) noexcept
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || oh->bitIndex >= 64) {
        return;
    }
    m_outputDamageRings[oh->bitIndex].invalidateAll();
    if (!isOutputHardwareSleeping(outputId, *oh)) {
        m_outputSchedulers[oh->bitIndex].markDamage();
    }
}

OutputDamageRing* Compositor::outputDamageRing(OutputId outputId) noexcept
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || oh->bitIndex >= 64) {
        return nullptr;
    }
    return &m_outputDamageRings[oh->bitIndex];
}

const OutputDamageRing* Compositor::outputDamageRing(OutputId outputId) const noexcept
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || oh->bitIndex >= 64) {
        return nullptr;
    }
    return &m_outputDamageRings[oh->bitIndex];
}

OutputFrameScheduler* Compositor::outputScheduler(OutputId outputId) noexcept
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || oh->bitIndex >= 64) {
        return nullptr;
    }
    return &m_outputSchedulers[oh->bitIndex];
}

const OutputFrameScheduler* Compositor::outputScheduler(OutputId outputId) const noexcept
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || oh->bitIndex >= 64) {
        return nullptr;
    }
    return &m_outputSchedulers[oh->bitIndex];
}

void Compositor::beginFrameTick(std::uint64_t nowNs) noexcept
{
    m_outputs.forEach([&](OutputId oid, const OutputHot& oh, const OutputCold&) {
        if (oh.bitIndex < 64 && oh.enabled && !isOutputHardwareSleeping(oid, oh)) {
            m_outputSchedulers[oh.bitIndex].beginTick(nowNs);
        }
    });
}

void Compositor::endFrameTick() noexcept
{
    m_outputs.forEach([&](OutputId, const OutputHot& oh, const OutputCold&) {
        if (oh.bitIndex < 64) {
            m_outputSchedulers[oh.bitIndex].endTick();
        }
    });
}

std::uint64_t Compositor::nextFrameTickNs(std::uint64_t nowNs) const noexcept
{
    std::uint64_t next = 0;
    m_outputs.forEach([&](OutputId oid, const OutputHot& oh, const OutputCold&) {
        if (!oh.enabled || oh.bitIndex >= 64 || isOutputHardwareSleeping(oid, oh)) {
            return;
        }
        const std::uint64_t tick = m_outputSchedulers[oh.bitIndex].nextTickNs(nowNs);
        if (next == 0 || tick < next) {
            next = tick;
        }
    });
    // With no enabled output the clock still ticks, at 60 Hz, for commits, frame callbacks and timers.
    return next != 0 ? next : OutputFrameScheduler{}.nextTickNs(nowNs);
}

bool Compositor::hasPendingOutputDamage() const noexcept
{
    bool pending = false;
    m_outputs.forEach([&](OutputId id, const OutputHot& oh, const OutputCold&) {
        if (oh.enabled && oh.powerOn && oh.bitIndex < 64 && m_outputDamageRings[oh.bitIndex].hasCurrentDamage()
            && (!m_backend || m_backend->canPresentOutput(id) || m_backend->hasPendingPageFlip(id))) {
            pending = true;
        }
    });
    return pending;
}

bool Compositor::hasPendingInputTimers() const noexcept
{
    const bool hotCornerArmed = (m_pendingHotCorner != HotCornerSlot::None && m_pendingHotCornerDeadlineNs > 0);
    const bool dndEdgeArmed = (m_pendingDndEdgeActive && m_pendingDndEdgeDeadlineNs > 0);
    const bool ffmArmed = ((m_pendingFfmView.isValid() || m_pendingFfmClearFocus) && m_pendingFfmDeadlineNs > 0);
    return hotCornerArmed || dndEdgeArmed || m_input.hasActiveKeybindRepeat() || ffmArmed;
}

bool Compositor::frameClockMayStepDown(std::uint32_t renderedOutputs) const noexcept
{
    // A frame callback that waits for a tick of its own output needs that tick at once: nothing else
    // wakes the clock for it.
    return isIdleVfrAllowed() && renderedOutputs == 0 && !m_frameCallbacksDeferredForTick && !hasPendingOutputDamage()
        && !hasActiveEffects() && !hasPendingCaptures() && !hasPendingInputTimers();
}

bool Compositor::isOutputSkippedThisTick(OutputId outputId) const noexcept
{
    const OutputFrameScheduler* const sched = outputId.isValid() ? outputScheduler(outputId) : nullptr;
    return sched && sched->isSkippedThisTick();
}

bool Compositor::isOutputDueThisTick(OutputId outputId) const noexcept
{
    const OutputFrameScheduler* const sched = outputScheduler(outputId);
    return !sched || sched->isDueThisTick();
}

std::uint64_t Compositor::framePresentTimeNs(OutputId outputId, std::uint64_t nowNs) const noexcept
{
    const OutputFrameScheduler* const sched = outputScheduler(outputId);
    return sched ? sched->framePresentTimeNs(nowNs) : nowNs;
}

std::uint64_t Compositor::predictedPresentNs(SurfaceId surfaceId, std::uint64_t nowNs) const noexcept
{
    OutputId outputId;
    if (const SurfaceHot* const sh = m_surfaces.hot(surfaceId); sh && sh->committed.primaryOutput.isValid()) {
        outputId = sh->committed.primaryOutput;
    }
    const OutputHot* oh = outputId.isValid() ? m_outputs.hot(outputId) : nullptr;
    if (!oh || !oh->enabled || oh->bitIndex >= 64 || isOutputHardwareSleeping(outputId, *oh)) {
        // A surface that is on no active output yet presents with the first frame of any active output.
        std::uint64_t earliest = 0;
        m_outputs.forEach([&](OutputId candId, const OutputHot& cand, const OutputCold&) {
            if (!cand.enabled || cand.bitIndex >= 64 || isOutputHardwareSleeping(candId, cand)) {
                return;
            }
            const std::uint64_t t = m_outputSchedulers[cand.bitIndex].predictedPresentNs(
                nowNs, cand.adaptiveSync || shouldAllowAsyncFlip(candId));
            if (earliest == 0 || t < earliest) {
                earliest = t;
            }
        });
        return earliest != 0 ? earliest : nowNs;
    }
    // An output with adaptive sync or a tearing flip can show a frame between two vblanks of the grid.
    return m_outputSchedulers[oh->bitIndex].predictedPresentNs(nowNs,
                                                               oh->adaptiveSync || shouldAllowAsyncFlip(outputId));
}

RectI Compositor::scaledCursorLogicalRect(const SoftwareCursorState& cursor) const noexcept
{
    const float shakeScale = std::max(1.0f, m_cursorShakeScale);
    const std::int32_t scaledW =
        std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(cursor.width * shakeScale)));
    const std::int32_t scaledH =
        std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(cursor.height * shakeScale)));
    const std::int32_t scaledHotX = static_cast<std::int32_t>(std::lround(cursor.hotspotX * shakeScale));
    const std::int32_t scaledHotY = static_cast<std::int32_t>(std::lround(cursor.hotspotY * shakeScale));
    return RectI{cursor.logicalX - scaledHotX, cursor.logicalY - scaledHotY, scaledW, scaledH};
}

void Compositor::setSoftwareCursor(const SoftwareCursorState& cursor) noexcept
{
    const bool bothHidden = !m_cursor.visible && !cursor.visible;
    const bool identical =
        (m_cursor.visible == cursor.visible && m_cursor.surface == cursor.surface && m_cursor.shape == cursor.shape
         && m_cursor.spriteSerial == cursor.spriteSerial && m_cursor.logicalX == cursor.logicalX
         && m_cursor.logicalY == cursor.logicalY && m_cursor.hotspotX == cursor.hotspotX
         && m_cursor.hotspotY == cursor.hotspotY && m_cursor.width == cursor.width && m_cursor.height == cursor.height);
    if (bothHidden || identical) {
        m_cursor = cursor;
        return;
    }
    if (m_cursor.visible && m_cursor.width > 0 && m_cursor.height > 0) {
        damageGlobalRect(scaledCursorLogicalRect(m_cursor));
    }
    m_cursor = cursor;
    if (m_cursor.visible && m_cursor.width > 0 && m_cursor.height > 0) {
        damageGlobalRect(scaledCursorLogicalRect(m_cursor));
    }
    m_extImageCopyCapture.onCursorUpdated();
}

void Compositor::setDebugRenderMode(DebugRenderMode mode) noexcept
{
    if (m_debugMode == mode) {
        return;
    }
    m_debugMode = mode;
    damageAllOutputs();
}

void Compositor::setBackgroundColor(const std::array<float, 4>& rgba) noexcept
{
    if (m_backgroundColor == rgba) {
        return;
    }
    m_backgroundColor = rgba;
    markStaticBackdropDirty();
    damageAllOutputs();
}

SubsurfaceId Compositor::createSubsurface(SurfaceId surface, SurfaceId parent, wl_resource* resource)
{
    SurfaceHot* const sh = m_surfaces.hot(surface);
    const SurfaceHot* const ph = m_surfaces.hot(parent);
    if (!sh || !ph || sh->role != SurfaceRole::None || sh->xdgSurface.isValid()) {
        return {};
    }
    if (surface == parent || isSubsurfaceAncestor(surface, parent)) {
        return {};
    }

    if (!m_scene.reparent(sh->containerNode, ph->containerNode)) {
        return {};
    }
    // The open popups of the parent stay above a subsurface that comes later. They are the last children.
    const auto isPopup = [&](NodeId node) {
        return std::ranges::any_of(m_xdgPopups.ids(), [&](XdgPopupId id) {
            const SurfaceHot* const popup = m_surfaces.hot(m_xdgPopups.hot(id)->surface);
            return popup && popup->containerNode == node;
        });
    };
    const NodeHot* below = m_scene.hot(sh->containerNode);
    NodeId lowestPopup;
    while (below && below->prevSibling.isValid() && isPopup(below->prevSibling)) {
        lowestPopup = below->prevSibling;
        below = m_scene.hot(lowestPopup);
    }
    if (lowestPopup.isValid()) {
        m_scene.placeBefore(sh->containerNode, lowestPopup);
    }

    SubsurfaceHot hot;
    hot.surface = surface;
    hot.parentSurface = parent;
    hot.synchronized = true;

    SubsurfaceCold cold;
    cold.resource = resource;

    const SubsurfaceId id = m_subsurfaces.emplace(hot, cold);
    sh->role = SurfaceRole::Subsurface;
    sh->subsurface = id;
    return id;
}

void Compositor::destroySubsurface(SubsurfaceId id)
{
    const SubsurfaceHot* const sub = m_subsurfaces.hot(id);
    if (!sub) {
        return;
    }
    const SurfaceId surfId = sub->surface;
    const SurfaceId parentId = sub->parentSurface;
    if (SurfaceHot* const sh = m_surfaces.hot(surfId)) {
        m_wlSeat.onSurfaceUnmapped(surfId);
        sh->subsurface = {};
        if (sh->role == SurfaceRole::Subsurface) {
            sh->role = SurfaceRole::None;
        }
        sh->committed.mapped = false;
        m_scene.setEnabled(sh->containerNode, false);
        m_scene.setEnabled(sh->contentNode, false);
        m_scene.reparent(sh->containerNode, m_scene.root());
        clearSurfaceOutputs(surfId);
    }
    m_subsurfaces.erase(id);
    // The tree of the parent lost this subsurface at once, so its bounds and window geometry change here.
    if (parentId.isValid()) {
        refreshTreeWindowGeometry(parentId);
    }

    if (surfId.isValid()) {
        unlockDesyncedSubtree(surfId, parentId);
        drainCommits();
    }
}

FrameCallbackId Compositor::createFrameCallback(SurfaceId surface, wl_resource* resource)
{
    FrameCallbackHot hot;
    hot.surface = surface;
    FrameCallbackCold cold;
    cold.resource = resource;
    return m_frameCallbacks.emplace(hot, cold);
}

void Compositor::unregisterFrameCallback(FrameCallbackId id)
{
    m_frameCallbacks.erase(id);
}

void Compositor::destroyFrameCallbackList(std::vector<FrameCallbackId>& callbacks)
{
    for (const FrameCallbackId cbId : callbacks) {
        if (const FrameCallbackCold* const c = m_frameCallbacks.cold(cbId)) {
            wl_resource* const res = c->resource;
            m_frameCallbacks.erase(cbId);
            if (res) {
                wl_resource_destroy(res);
            }
        }
    }
    callbacks.clear();
}

void Compositor::fireReleaseCallbacks(std::vector<FrameCallbackId>& callbacks)
{
    for (const FrameCallbackId cbId : callbacks) {
        if (const FrameCallbackCold* const c = m_frameCallbacks.cold(cbId)) {
            wl_resource* const res = c->resource;
            m_frameCallbacks.erase(cbId);
            if (res) {
                wl_callback_send_done(res, 0);
                wl_resource_destroy(res);
            }
        }
    }
    callbacks.clear();
}

void Compositor::handleBufferDestroyed(wl_listener* listener, void* /*data*/)
{
    BufferDestroyNode* node = nullptr;
    node = wl_container_of(listener, node, listener);
    wl_list_remove(&node->listener.link);

    Compositor* const comp = node->compositor;
    const BufferId id = node->id;
    wl_resource* const res = node->resource;
    if (!comp) {
        return;
    }

    comp->m_bufferResourceMap.erase(res);
    comp->m_xdgToplevelIcon.onBufferDestroyed(id);
    if (const auto relIt = comp->m_bufferPendingReleaseCallbacks.find(id);
        relIt != comp->m_bufferPendingReleaseCallbacks.end()) {
        std::vector<FrameCallbackId> pending;
        pending.swap(relIt->second);
        comp->m_bufferPendingReleaseCallbacks.erase(relIt);
        comp->fireReleaseCallbacks(pending);
    }
    for (const SurfaceId sid : comp->m_surfaces.ids()) {
        if (SurfaceHot* const sh = comp->m_surfaces.hot(sid)) {
            if (sh->committed.buffer == id) {
                sh->committed.buffer = {};
                sh->committed.bufferHeld = false;
                if (SurfaceCold* const sc = comp->m_surfaces.cold(sid)) {
                    comp->fireReleaseCallbacks(sc->committedReleaseCallbacks);
                }
            }
        }
        if (SurfaceCold* const sc = comp->m_surfaces.cold(sid)) {
            if (sc->pending.buffer == id) {
                sc->pending.buffer = {};
            }
        }
    }
    comp->m_buffers.erase(id);
    comp->m_bufferDestroyNodes.erase(id);
}

BufferId Compositor::registerBuffer(wl_resource* resource, const BufferHot& hot)
{
    if (!resource) {
        return {};
    }
    if (const BufferId existing = findBufferByResource(resource); existing.isValid()) {
        if (BufferHot* const h = m_buffers.hot(existing)) {
            const std::uint32_t preservedBusy = h->busyCount;
            const std::uint32_t preservedAsync = h->pendingAsyncReleases;
            *h = hot;
            h->busyCount = preservedBusy;
            h->pendingAsyncReleases = preservedAsync;
        }
        return existing;
    }
    BufferCold cold;
    cold.resource = resource;
    const BufferId id = m_buffers.emplace(hot, std::move(cold));
    m_bufferResourceMap.emplace(resource, id);

    auto node = std::make_unique<BufferDestroyNode>();
    node->listener.notify = &Compositor::handleBufferDestroyed;
    node->compositor = this;
    node->resource = resource;
    node->id = id;
    wl_resource_add_destroy_listener(resource, &node->listener);
    m_bufferDestroyNodes.emplace(id, std::move(node));
    return id;
}

BufferId Compositor::createDmabufBuffer(ClientDmabufDesc&& desc, wl_resource* resource)
{
    if (!resource || desc.width <= 0 || desc.height <= 0 || desc.planeCount == 0 || desc.planeCount > 4) {
        desc.closeFds();
        return {};
    }

    BufferHot hot;
    hot.width = desc.width;
    hot.height = desc.height;
    hot.stride = static_cast<std::int32_t>(desc.planes[0].stride);
    hot.drmFormat = desc.drmFormat;
    hot.dmabufModifier = desc.modifier;
    hot.dmabufFlags = desc.flags;
    hot.isDmabuf = true;

    BufferCold cold;
    cold.resource = resource;
    cold.dmabuf = desc;
    for (std::uint32_t i = 0; i < 4; ++i) {
        desc.planes[i].fd = -1;
    }
    desc.planeCount = 0;

    const BufferId id = m_buffers.emplace(hot, std::move(cold));

    // Validate and import into Vulkan + QRhiTexture immediately at params.create
    // so an unsupported or invalid dma-buf fails before the first commit (workspace#32).
    // Plane-only formats advertised in a scanout tranche (such as NV12) may bypass
    // QRhi texture import when direct scanout is supported by the backend.
    if (m_dmabufHooks.importDmabuf) {
        const BufferCold* const storedCold = m_buffers.cold(id);
        const bool imported = storedCold && m_dmabufHooks.importDmabuf(m_dmabufHooks.userData, id, storedCold->dmabuf);
        if (!imported) {
            const DrmFormatModifier fm{storedCold ? storedCold->dmabuf.drmFormat : 0u,
                                       storedCold ? storedCold->dmabuf.modifier : kDrmFormatModInvalid};
            if (storedCold && m_wlDmabuf.isScanoutOnlyFormat(fm) && backendSupportsDirectScanoutAny()) {
                if (BufferHot* const storedHot = m_buffers.hot(id)) {
                    storedHot->dmabufImported = false;
                    storedHot->scanoutOnly = true;
                }
            } else {
                m_buffers.erase(id);
                return {};
            }
        } else if (BufferHot* const storedHot = m_buffers.hot(id)) {
            storedHot->dmabufImported = true;
        }
    }

    m_bufferResourceMap.emplace(resource, id);
    return id;
}

void Compositor::destroyBuffer(BufferId id)
{
    if (!id.isValid()) {
        return;
    }
    BufferHot* const bh = m_buffers.hot(id);
    BufferCold* const bc = m_buffers.cold(id);
    if (!bh || !bc) {
        return;
    }
    m_xdgToplevelIcon.onBufferDestroyed(id);
    if (bc->resource) {
        m_bufferResourceMap.erase(bc->resource);
        bc->resource = nullptr;
    }
    if (const auto nodeIt = m_bufferDestroyNodes.find(id); nodeIt != m_bufferDestroyNodes.end()) {
        if (nodeIt->second) {
            wl_list_remove(&nodeIt->second->listener.link);
        }
        m_bufferDestroyNodes.erase(nodeIt);
    }
    bh->clientDestroyed = true;

    // For a dma-buf still latched on a surface or awaiting a GPU release barrier,
    // keep the internal BufferId and Vulkan texture alive until busyCount and
    // pendingAsyncReleases reach 0 so GPU reads and release timeline signals finish safely.
    if (bh->isDmabuf && (bh->busyCount > 0 || bh->pendingAsyncReleases > 0)) {
        return;
    }
    finalizeDestroyedBuffer(id);
}

void Compositor::finalizeDestroyedBuffer(BufferId id)
{
    const BufferHot* const bh = m_buffers.hot(id);
    if (!bh) {
        return;
    }
    const bool isDmabuf = bh->isDmabuf;
    const bool kmsImported = bh->kmsImportedForScanout;

    if (kmsImported && m_backend) {
        const std::uint64_t scanoutKey = clientScanoutBufferKey(id);
        for (const OutputId oid : m_outputs.ids()) {
            m_backend->retireDmabufBuffer(oid, scanoutKey);
        }
    }
    if (const auto defIt = m_scanoutDeferredReleases.find(id); defIt != m_scanoutDeferredReleases.end()) {
        for (const DeferredScanoutRelease& rel : defIt->second) {
            if (rel.timeline.isValid()) {
                m_wlSyncObj.signalReleasePointCpu(rel.timeline, rel.point);
                unrefSyncTimeline(rel.timeline);
            }
        }
        m_scanoutDeferredReleases.erase(defIt);
    }
    if (const auto relIt = m_bufferPendingReleaseCallbacks.find(id); relIt != m_bufferPendingReleaseCallbacks.end()) {
        std::vector<FrameCallbackId> pending;
        pending.swap(relIt->second);
        m_bufferPendingReleaseCallbacks.erase(relIt);
        fireReleaseCallbacks(pending);
    }

    m_wlSyncObj.onBufferDestroyed(id);
    if (isDmabuf && m_dmabufHooks.destroyDmabuf) {
        m_dmabufHooks.destroyDmabuf(m_dmabufHooks.userData, id);
    }

    for (const SurfaceId sid : m_surfaces.ids()) {
        if (SurfaceHot* const sh = m_surfaces.hot(sid)) {
            if (sh->committed.buffer == id) {
                sh->committed.buffer = {};
                sh->committed.bufferHeld = false;
                if (sh->committed.hasExplicitRelease && sh->committed.releaseTimeline.isValid()) {
                    m_wlSyncObj.signalReleasePointCpu(sh->committed.releaseTimeline, sh->committed.releasePoint);
                    unrefSyncTimeline(sh->committed.releaseTimeline);
                }
                sh->committed.hasExplicitRelease = false;
                sh->committed.releaseTimeline = {};
                sh->committed.releasePoint = 0;
                if (SurfaceCold* const sc = m_surfaces.cold(sid)) {
                    fireReleaseCallbacks(sc->committedReleaseCallbacks);
                }
            }
        }
        if (SurfaceCold* const sc = m_surfaces.cold(sid)) {
            if (sc->pending.buffer == id) {
                sc->pending.buffer = {};
            }
        }
    }
    m_buffers.erase(id);
}

void Compositor::unregisterBufferByResource(wl_resource* resource)
{
    const auto it = m_bufferResourceMap.find(resource);
    if (it == m_bufferResourceMap.end()) {
        return;
    }
    destroyBuffer(it->second);
}

BufferId Compositor::findBufferByResource(wl_resource* resource) const noexcept
{
    const auto it = m_bufferResourceMap.find(resource);
    return it == m_bufferResourceMap.end() ? BufferId{} : it->second;
}

BufferId Compositor::resolveBufferResource(wl_resource* resource)
{
    if (!resource) {
        return {};
    }
    if (const BufferId existing = findBufferByResource(resource); existing.isValid()) {
        return existing;
    }
    return m_shmManager.trackBufferResource(*this, resource);
}

void Compositor::setDmabufConfig(dev_t mainDeviceId, std::string_view drmRenderNodePath,
                                 std::vector<DrmFormatModifier> formats, const DmabufBackendHooks& hooks)
{
    m_dmabufHooks = hooks;
    m_wlDmabuf.setFeedbackConfig(mainDeviceId, std::move(formats));
    if (!drmRenderNodePath.empty()) {
        m_wlSyncObj.setDrmRenderNodePath(drmRenderNodePath);
    }
}

SyncTimelineId Compositor::createSyncTimeline(std::uint32_t drmHandle, wl_resource* resource)
{
    SyncTimelineHot hot;
    hot.drmHandle = drmHandle;
    hot.refCount = 1;
    SyncTimelineCold cold;
    cold.resource = resource;
    return m_syncTimelines.emplace(hot, cold);
}

void Compositor::refSyncTimeline(SyncTimelineId id) noexcept
{
    if (SyncTimelineHot* const th = m_syncTimelines.hot(id)) {
        ++th->refCount;
    }
}

void Compositor::unrefSyncTimeline(SyncTimelineId id)
{
    SyncTimelineHot* const th = m_syncTimelines.hot(id);
    if (!th) {
        return;
    }
    if (th->refCount > 1) {
        --th->refCount;
        return;
    }
    destroySyncTimeline(id);
}

void Compositor::detachSyncTimelineResource(SyncTimelineId id)
{
    if (SyncTimelineCold* const tc = m_syncTimelines.cold(id)) {
        tc->resource = nullptr;
    }
    unrefSyncTimeline(id);
}

void Compositor::clearSyncPointRefs(SyncPointSnapshot& points)
{
    if (points.hasAcquire && points.acquireTimeline.isValid()) {
        unrefSyncTimeline(points.acquireTimeline);
    }
    if (points.hasRelease && points.releaseTimeline.isValid()) {
        unrefSyncTimeline(points.releaseTimeline);
    }
    points = SyncPointSnapshot{};
}

void Compositor::destroySyncTimeline(SyncTimelineId id)
{
    const SyncTimelineHot* const th = m_syncTimelines.hot(id);
    if (!th) {
        return;
    }
    const std::uint32_t handle = th->drmHandle;
    m_syncTimelines.erase(id);
    if (handle != 0) {
        m_wlSyncObj.destroyDrmHandle(handle);
    }
}

PresentationFeedbackId Compositor::createPresentationFeedback(SurfaceId surface, wl_resource* resource)
{
    PresentationFeedbackHot hot;
    hot.surface = surface;
    PresentationFeedbackCold cold;
    cold.resource = resource;
    return m_presentationFeedbacks.emplace(hot, cold);
}

void Compositor::destroyPresentationFeedback(PresentationFeedbackId id)
{
    m_presentationFeedbacks.erase(id);
}

std::uint64_t Compositor::currentMonotonicNs() const noexcept
{
    if (m_clockOverrideNs.has_value()) {
        return *m_clockOverrideNs;
    }
    struct timespec ts{};
    if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ULL + static_cast<std::uint64_t>(ts.tv_nsec);
}

RegionId Compositor::createRegion(wl_resource* resource)
{
    RegionHot hot;
    RegionCold cold;
    cold.resource = resource;
    return m_regions.emplace(hot, std::move(cold));
}

void Compositor::destroyRegion(RegionId id)
{
    m_regions.erase(id);
}

XdgPositionerId Compositor::createXdgPositioner(wl_resource* resource)
{
    XdgPositionerHot hot;
    XdgPositionerCold cold;
    cold.resource = resource;
    return m_xdgPositioners.emplace(hot, cold);
}

void Compositor::destroyXdgPositioner(XdgPositionerId id)
{
    m_xdgPositioners.erase(id);
}

XdgSurfaceId Compositor::createXdgSurface(SurfaceId surface, wl_resource* resource)
{
    SurfaceHot* const sh = m_surfaces.hot(surface);
    if (!sh || sh->xdgSurface.isValid() || sh->role != SurfaceRole::None || hasAttachedBuffer(surface)) {
        return {};
    }
    applyCommitsBeforeRole(surface);
    XdgSurfaceHot hot;
    hot.surface = surface;
    XdgSurfaceCold cold;
    cold.resource = resource;
    const XdgSurfaceId id = m_xdgSurfaces.emplace(hot, std::move(cold));
    sh->xdgSurface = id;
    return id;
}

void Compositor::destroyXdgSurface(XdgSurfaceId id)
{
    const XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(id);
    if (!xdg) {
        return;
    }
    if (SurfaceHot* const sh = m_surfaces.hot(xdg->surface)) {
        sh->xdgSurface = {};
    }
    m_xdgSurfaces.erase(id);
}

XdgToplevelId Compositor::createXdgToplevel(XdgSurfaceId xdgSurface, wl_resource* resource)
{
    XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(xdgSurface);
    if (!xdg || xdg->toplevel.isValid() || xdg->popup.isValid()) {
        return {};
    }
    SurfaceHot* const sh = m_surfaces.hot(xdg->surface);
    if (!sh || sh->role != SurfaceRole::None) {
        return {};
    }
    resetXdgSurfaceBeforeRole(xdgSurface);

    const NodeId viewRoot = m_scene.createNode(NodeKind::ViewRoot, m_layerWindows, "view");
    m_scene.setEnabled(viewRoot, false);
    m_scene.reparent(sh->containerNode, viewRoot);

    ViewHot viewHot;
    viewHot.surface = xdg->surface;
    viewHot.viewRootNode = viewRoot;
    viewHot.output = activeOutput();
    viewHot.workspace = activeWorkspaceForOutput(viewHot.output);
    ViewCold viewCold;
    viewHot.openSerial = m_nextStableViewId;
    viewCold.stableId = nextStableViewId(/*isXwayland=*/false);
    const ViewId viewId = m_views.emplace(viewHot, std::move(viewCold));
    m_scene.setView(viewRoot, viewId);
    m_scene.setView(sh->contentNode, viewId);
    stackNewView(viewId);

    XdgToplevelHot hot;
    hot.xdgSurface = xdgSurface;
    hot.surface = xdg->surface;
    hot.view = viewId;
    XdgToplevelCold cold;
    cold.resource = resource;
    const XdgToplevelId id = m_xdgToplevels.emplace(hot, std::move(cold));

    if (ViewHot* const vh = m_views.hot(viewId)) {
        vh->toplevel = id;
    }
    xdg->toplevel = id;
    sh->role = SurfaceRole::XdgToplevel;
    return id;
}

void Compositor::releaseUnmappedView(ViewId viewId)
{
    if (m_interactiveGrab.view == viewId) {
        const bool placementResizes =
            m_interactiveGrab.kind == InteractiveGrabKind::Resize && m_interactiveGrab.handledByPlacement;
        const InteractiveGrabState grab = m_interactiveGrab;
        // The engine takes back its tiles before the next tab of the group opens in it.
        endInteractiveGrab(/*cancelled=*/true);
        ViewHot* const vh = m_views.hot(viewId);
        if (placementResizes && vh && !grab.startGeometry.isEmpty()) {
            // The layout of the cancel leaves out a view that is not mapped, and the group reads its place from here.
            m_layoutTransactions.onViewDestroyed(*this, viewId);
            damageGlobalRect(viewDamageBounds(viewId, vh->geometry));
            // A view that took a state during the resize has a place in the middle of the resize.
            const RectI start = settleGrabGeometry(grab, /*cancelled=*/true);
            placeUnmappedView(*vh, start, vh->geometryIsState);
            vh->geometryConfigureSerial = 0;
            if (vh->isXwayland && m_xwaylandHooks.onViewConfigure) {
                m_xwaylandHooks.onViewConfigure(m_xwaylandHooks.userData, viewId, start, /*interactive=*/false);
            }
        }
    }
    // While a layout is open, only its place fits the border of now, and the strip of a tab goes with the group.
    const ViewHot* const shown = m_views.hot(viewId);
    const LayoutTransactionEntry* const entry = m_layoutTransactions.entryFor(viewId);
    const bool hasNewPlace = shown && (shown->hasZoneFrame || entry);
    const TabFrames frames = tabFrames(viewId);
    const OutputId placeOutput = entry ? entry->output : OutputId{};
    const bool hasLayoutPlace = entry && !entry->placeFrame.isEmpty();
    const RectI asked = shown ? shown->pendingGeometry : RectI{};
    // The group reads its new place from the open layout, so the view leaves the layout after the group.
    clearViewEffects(viewId);
    m_layoutTransactions.onViewDestroyed(*this, viewId);
    if (ViewHot* const vh = m_views.hot(viewId)) {
        vh->hasRestoredFreePlace = false;
        if (std::exchange(vh->urgent, false)) {
            if (TabGroupHot* const tgh = m_tabGroups.hot(vh->tabGroup)) {
                ++tgh->indicatorCacheRevision;
            }
        }
        if (hasNewPlace || vh->hasZoneFrame) {
            // A new map is a new window for the engine, and it has no zone yet. The frame of the place stays the same.
            vh->hasZoneFrame = false;
            const OutputId outputBefore = vh->output;
            (void)assignViewOutput(viewId, placeOutput);
            fitTabToFrame(viewId, frames);
            if (vh->output != outputBefore) {
                // A layout can have no place for a view in a state. Then the place of the view follows it here.
                (void)moveStateToOutput(viewId, hasLayoutPlace ? vh->output : outputBefore, vh->output);
            }
        }
        if (vh->isXwayland && vh->geometry != asked && m_xwaylandHooks.onViewConfigure) {
            m_xwaylandHooks.onViewConfigure(m_xwaylandHooks.userData, viewId, vh->geometry, /*interactive=*/false);
        }
    }
    // During a session lock, another view can be the active one already, and then no focus change follows.
    if (m_sessionLocked && m_activatedView == viewId) {
        sendViewActivation(viewId, false);
    }
}

void Compositor::destroyXdgToplevel(XdgToplevelId id)
{
    const XdgToplevelHot* const tl = m_xdgToplevels.hot(id);
    if (!tl) {
        return;
    }
    const ViewId viewId = tl->view;
    const bool wasActive = (m_input.activeView() == viewId);
    const ViewId heir = focusHeirOf(viewId);
    bool wasMapped = false;
    if (const ViewHot* const vh = m_views.hot(viewId); vh && vh->mapped) {
        (void)spawnCloseGhostIfEligible(viewId);
    }
    if (ViewHot* const vh = m_views.hot(viewId)) {
        wasMapped = vh->mapped;
        vh->mapped = false;
    }
    const SurfaceId surfId = tl->surface;
    releaseUnmappedView(viewId);
    if (wasMapped) {
        // The end of a grab gave the view its place back, so the session takes the place after it.
        m_xdgSessionManagement.onToplevelUnmapped(id);
    }
    m_xdgSessionManagement.onToplevelDestroyed(id);
    m_wlDataDevice.onToplevelUnmappedOrDestroyed(id);
    m_xdgDecoration.onToplevelDestroyed(id);
    m_xdgDialog.onToplevelDestroyed(id);
    m_xdgForeign.onToplevelDestroyed(id);
    std::vector<ViewId> affectedChildren;
    for (const XdgToplevelId otherId : m_xdgToplevels.ids()) {
        if (otherId == id) {
            continue;
        }
        if (XdgToplevelHot* const other = m_xdgToplevels.hot(otherId)) {
            bool parentCleared = false;
            if (other->parent == id) {
                other->parent = {};
                parentCleared = true;
            }
            if (other->foreignParent == id) {
                other->foreignParent = {};
                parentCleared = true;
            }
            if (parentCleared && other->view.isValid()) {
                (void)syncToplevelDialogFloating(otherId);
                affectedChildren.push_back(other->view);
            }
        }
    }
    // Placement places each child for its new state, with configures that carry the tiled states.
    for (const ViewId childView : affectedChildren) {
        holdTiledStates(childView);
    }
    for (const ViewId childView : affectedChildren) {
        if (m_views.alive(childView)) {
            m_foreignToplevel.onViewUpdated(childView);
            if (m_placementObserver.onViewStateChanged) {
                m_placementObserver.onViewStateChanged(m_placementObserver.userData, childView);
            }
        }
    }
    for (const ViewId childView : affectedChildren) {
        releaseTiledStates(childView);
        syncViewTiledStates(childView);
    }
    m_foreignToplevel.onViewDestroyed(viewId);
    m_extImageCopyCapture.onViewClosed(viewId);
    if (m_placementObserver.onViewDestroyed) {
        m_placementObserver.onViewDestroyed(m_placementObserver.userData, viewId);
    }
    if (m_scriptingObserver.onViewDestroyed && !m_shuttingDown) {
        m_scriptingObserver.onViewDestroyed(m_scriptingObserver.userData, viewId, wasMapped);
    }
    if (surfId.isValid()) {
        m_wlSeat.onSurfaceUnmapped(surfId);
    }
    if (XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(tl->xdgSurface)) {
        xdg->toplevel = {};
    }
    if (SurfaceHot* const sh = m_surfaces.hot(tl->surface)) {
        if (sh->role == SurfaceRole::XdgToplevel) {
            sh->role = SurfaceRole::None;
        }
        sh->committed.mapped = false;
        m_scene.setClipChildren(sh->containerNode, false);
        m_scene.setCornerRadii(sh->contentNode, {0, 0, 0, 0});
        m_scene.setEnabled(sh->containerNode, false);
        m_scene.setEnabled(sh->contentNode, false);
        m_scene.reparent(sh->containerNode, m_scene.root());
        m_scene.setView(sh->contentNode, {});
        clearSurfaceOutputs(tl->surface);
    }
    if (ViewHot* const vh = m_views.hot(viewId)) {
        if (!vh->ssdBounds.isEmpty()) {
            damageGlobalRect(vh->ssdBounds);
            vh->ssdBounds = RectI{};
        }
        if (!vh->geometry.isEmpty()) {
            damageGlobalRect(viewDamageBounds(viewId, vh->geometry));
        }
        if (vh->viewRootNode.isValid()) {
            m_scene.destroyNode(vh->viewRootNode);
        }
    }
    unstackView(viewId);
    m_views.erase(viewId);
    m_xdgToplevels.erase(id);
    if (wasActive || m_input.activeView() == viewId) {
        focusTopmostMappedView(heir);
    }
}

XdgPopupId Compositor::createXdgPopup(XdgSurfaceId xdgSurface, XdgSurfaceId parentXdgSurface,
                                      const XdgPositionerHot& positioner, wl_resource* resource)
{
    XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(xdgSurface);
    if (!xdg || xdg->toplevel.isValid() || xdg->popup.isValid()) {
        return {};
    }
    SurfaceHot* const sh = m_surfaces.hot(xdg->surface);
    if (!sh || sh->role != SurfaceRole::None) {
        return {};
    }
    resetXdgSurfaceBeforeRole(xdgSurface);

    if (parentXdgSurface.isValid()) {
        const XdgSurfaceHot* const parentXdg = m_xdgSurfaces.hot(parentXdgSurface);
        const SurfaceHot* const parentSurf = parentXdg ? m_surfaces.hot(parentXdg->surface) : nullptr;
        if (!parentSurf || !m_scene.reparent(sh->containerNode, parentSurf->containerNode)) {
            return {};
        }
        // A menu is above all windows. It keeps the place, the opacity and the effects of its own one, but not a
        // stretch.
        m_scene.setKeepsSize(sh->containerNode, true);
        m_scene.setInFrontOfLayer(sh->containerNode, m_scene.isAncestor(m_layerWindows, sh->containerNode));
    }

    XdgPopupHot hot;
    hot.xdgSurface = xdgSurface;
    hot.surface = xdg->surface;
    hot.parentXdgSurface = parentXdgSurface;
    hot.positioner = positioner;
    hot.geometry = popupPlace(positioner);
    XdgPopupCold cold;
    cold.resource = resource;
    const XdgPopupId id = m_xdgPopups.emplace(hot, cold);

    xdg->popup = id;
    sh->role = SurfaceRole::XdgPopup;
    syncXdgPopupPosition(id);
    return id;
}

void Compositor::destroyXdgPopup(XdgPopupId id)
{
    const XdgPopupHot* const pop = m_xdgPopups.hot(id);
    if (!pop) {
        return;
    }
    if (XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(pop->xdgSurface)) {
        xdg->popup = {};
    }
    if (SurfaceHot* const sh = m_surfaces.hot(pop->surface)) {
        m_wlSeat.onSurfaceUnmapped(pop->surface);
        if (sh->role == SurfaceRole::XdgPopup) {
            sh->role = SurfaceRole::None;
        }
        // Behind a fullscreen window, a menu of the desktop is in the cached picture of the desktop.
        if (sh->committed.mapped && !m_scene.isInFrontOfLayer(sh->containerNode)
            && (m_scene.isAncestor(m_layerBackground, sh->containerNode)
                || m_scene.isAncestor(m_layerBottom, sh->containerNode))) {
            markStaticBackdropDirty();
        }
        sh->committed.mapped = false;
        m_scene.setEnabled(sh->containerNode, false);
        m_scene.setEnabled(sh->contentNode, false);
        m_scene.reparent(sh->containerNode, m_scene.root());
        m_scene.setInFrontOfLayer(sh->containerNode, false);
        m_scene.setKeepsSize(sh->containerNode, false);
        clearSurfaceOutputs(pop->surface);
    }
    m_xdgPopups.erase(id);
}

void Compositor::raiseView(ViewId id)
{
    const auto it = std::ranges::find(m_raiseOrder, id);
    if (it == m_raiseOrder.end()) {
        return;
    }
    std::rotate(it, it + 1, m_raiseOrder.end());
    if (m_userActs) {
        coverNewViews(id);
    } else {
        keepNewViewsRaised(id);
    }
    restackViews();
    // The picture of a window that closes can still be above it or its dialogs, also when no window moved.
    NodeId above;
    for (const ViewId view : m_stackingOrder | std::views::reverse) {
        const NodeId root = m_views.hot(view)->viewRootNode;
        if (view == id || isDialogOf(view, id)) {
            if (!above.isValid()) {
                m_scene.raiseToTop(root);
            } else if (m_scene.hot(above)->prevSibling != root) {
                m_scene.placeBefore(root, above);
            }
        }
        if (view == id) {
            break;
        }
        above = root;
    }
}

void Compositor::lowerView(ViewId id)
{
    const auto it = std::ranges::find(m_raiseOrder, id);
    if (it == m_raiseOrder.end()) {
        return;
    }
    std::rotate(m_raiseOrder.begin(), it, it + 1);
    m_views.hot(id)->mapSerial = 0;
    restackViews();
    if (m_stackingOrder.front() == id) {
        m_scene.lowerToBottom(m_views.hot(id)->viewRootNode);
    }
}

void Compositor::stackNewView(ViewId id)
{
    m_raiseOrder.push_back(id);
    m_stackingOrder.push_back(id);
    restackViews();
    notifyStateChanged(StatePart::StackingOrder);
}

void Compositor::unstackView(ViewId id)
{
    std::erase(m_raiseOrder, id);
    std::erase(m_stackingOrder, id);
    notifyStateChanged(StatePart::StackingOrder);
}

ViewId Compositor::parentViewOf(ViewId id) const noexcept
{
    const ViewHot* const vh = m_views.hot(id);
    if (!vh) {
        return {};
    }
    if (vh->isXwayland) {
        return m_views.cold(id)->xwaylandParent;
    }
    const XdgToplevelHot* const own = m_xdgToplevels.hot(vh->toplevel);
    if (!own) {
        return {};
    }
    const XdgToplevelHot* const parent = m_xdgToplevels.hot(own->parent);
    const XdgToplevelHot* const foreign = m_xdgToplevels.hot(own->foreignParent);
    return parent ? parent->view : foreign ? foreign->view : ViewId{};
}

bool Compositor::isDialogOf(ViewId id, ViewId owner) const noexcept
{
    for (int depth = 0; depth < MaxParentDepth && id.isValid(); ++depth) {
        id = parentViewOf(id);
        if (id == owner) {
            return true;
        }
    }
    return false;
}

bool Compositor::isActiveFullscreen(ViewId id) const noexcept
{
    // The focus can be on no window, for example with the pointer over the wallpaper of another output. The last
    // active window counts then.
    ViewId view = m_input.activeView();
    if (!view.isValid()) {
        const auto last = std::ranges::find_if(m_focusHistory, [this](ViewId other) {
            return m_views.alive(other);
        });
        view = last != m_focusHistory.end() ? *last : ViewId{};
    }
    const ViewHot* const active = m_views.hot(view);
    if (!active || !isViewFullscreen(id)) {
        return false;
    }
    if (active->output != m_views.hot(id)->output) {
        return true;
    }
    for (int depth = 0; depth < MaxParentDepth && view.isValid(); ++depth) {
        if (view == id) {
            return true;
        }
        view = parentViewOf(view);
    }
    return false;
}

ViewId Compositor::fullscreenViewOf(ViewId id) const noexcept
{
    for (int depth = 0; depth < MaxParentDepth && id.isValid() && !isViewFullscreen(id); ++depth) {
        id = parentViewOf(id);
    }
    return isViewFullscreen(id) ? id : ViewId{};
}

void Compositor::coverNewViews(ViewId id)
{
    if (ViewHot* const fullscreen = m_views.hot(fullscreenViewOf(id))) {
        fullscreen->coverSerial = ++m_stackSerial;
    }
}

void Compositor::keepNewViewsRaised(ViewId id)
{
    const ViewId shown = fullscreenViewOf(id);
    // A window that does not show is over no other one.
    const ViewHot* const fullscreen = isViewVisibleOnActiveWorkspace(shown) ? m_views.hot(shown) : nullptr;
    const auto isNew = [&](ViewId other) {
        const ViewHot* const vh = m_views.hot(other);
        return vh->output == fullscreen->output && isViewVisibleOnActiveWorkspace(other)
            && vh->mapSerial > fullscreen->coverSerial;
    };
    // A dialog that opens is new too, and comes in front of the others.
    if (fullscreen && fullscreen->coverSerial != 0 && !isNew(id)) {
        std::ranges::stable_partition(m_raiseOrder, std::not_fn(isNew));
    }
}

void Compositor::syncNewViews()
{
    for (const ViewId id : m_raiseOrder) {
        ViewHot* const vh = m_views.hot(id);
        // A rule can give a window that opens another place some time after the map.
        if (!vh->mapOutput.isValid() || currentMonotonicNs() - vh->mapNs <= kOpeningNs) {
            vh->mapOutput = vh->output;
            vh->mapWorkspace = vh->workspace;
        } else if (vh->mapOutput != vh->output || vh->mapWorkspace != vh->workspace) {
            vh->mapSerial = 0;
        }
        if (!isViewFullscreen(id)) {
            vh->coverSerial = 0;
        } else if (vh->coverSerial == 0 || vh->coverOutput != vh->output || vh->coverWorkspace != vh->workspace) {
            vh->coverSerial = ++m_stackSerial;
            vh->coverOutput = vh->output;
            vh->coverWorkspace = vh->workspace;
        }
    }
}

bool Compositor::isNewOverFullscreen(ViewId id) const noexcept
{
    const ViewHot* const vh = m_views.hot(id);
    if (vh->mapSerial == 0 || std::ranges::contains(m_restackFullscreen, id)) {
        return false;
    }
    bool isNew = false;
    for (const ViewId other : m_restackFullscreen) {
        const ViewHot* const fullscreen = m_views.hot(other);
        if (fullscreen->output != vh->output) {
            continue;
        }
        if (fullscreen->coverSerial == 0 || fullscreen->coverSerial > vh->mapSerial) {
            return false;
        }
        isNew = true;
    }
    return isNew;
}

Compositor::StackLayer Compositor::stackLayerOf(ViewId id) const noexcept
{
    if (const ViewHot* const own = m_views.hot(id); own && own->keepBelow) {
        return StackLayer::Below;
    } else if (own && isNewOverFullscreen(id)) {
        return StackLayer::New;
    }
    // A dialog goes with its parent, or the parent would cover it.
    StackLayer layer = StackLayer::Normal;
    for (int depth = 0; depth < MaxParentDepth; ++depth) {
        const ViewHot* const view = m_views.hot(id);
        if (!view) {
            break;
        }
        if (!view->keepBelow && isActiveFullscreen(id)) {
            return StackLayer::ActiveFullscreen;
        }
        if (!view->keepBelow && isNewOverFullscreen(id)) {
            return StackLayer::New;
        }
        if (view->keepAbove) {
            layer = StackLayer::Above;
        }
        id = parentViewOf(id);
    }
    return layer;
}

void Compositor::restackViews()
{
    // The layers part the order in which the windows came to the front. So a window that leaves its layer goes back
    // to its place between the others.
    m_restackFullscreen.clear();
    std::ranges::copy_if(m_raiseOrder, std::back_inserter(m_restackFullscreen), [this](ViewId id) {
        return isViewFullscreen(id) && !m_views.hot(id)->keepBelow && isViewVisibleOnActiveWorkspace(id)
            && isActiveFullscreen(id);
    });
    m_restackLayers.clear();
    std::ranges::transform(m_raiseOrder, std::back_inserter(m_restackLayers), [this](ViewId id) {
        return stackLayerOf(id);
    });
    m_restackScratch.clear();
    for (const StackLayer layer :
         {StackLayer::Below, StackLayer::Normal, StackLayer::Above, StackLayer::ActiveFullscreen, StackLayer::New}) {
        const auto first = std::ssize(m_restackScratch);
        for (std::size_t i = 0; i < m_raiseOrder.size(); ++i) {
            if (m_restackLayers[i] == layer) {
                const ViewId id = m_raiseOrder[i];
                m_restackScratch.push_back(id);
                // Its dialogs come with it. They keep their order. In a ring of parents, no window is the dialog.
                auto at = m_restackScratch.begin() + first;
                for (auto left = m_restackScratch.end() - at - 1; left > 0; --left) {
                    if (isDialogOf(*at, id) && !isDialogOf(id, *at)) {
                        std::rotate(at, at + 1, m_restackScratch.end());
                    } else {
                        ++at;
                    }
                }
            }
        }
    }
    if (m_restackScratch == m_stackingOrder) {
        return;
    }
    // The scene has other nodes between the windows, so only the windows that move get a new place in it.
    const auto rootOf = [this](ViewId id) {
        return m_views.hot(id)->viewRootNode;
    };
    // Each loop puts one window at its place from the top down.
    for (auto i = std::ssize(m_restackScratch) - 1; i >= 0; --i) {
        const ViewId id = m_restackScratch[i];
        const ViewId now = m_stackingOrder[i];
        if (now == id) {
            continue;
        }
        const auto at = m_stackingOrder.begin() + i;
        // One window goes down: the ones that it leaves behind keep their nodes.
        const auto below = std::ranges::find(m_restackScratch, now) - m_restackScratch.begin();
        if (std::equal(m_stackingOrder.begin() + below, at, m_restackScratch.begin() + below + 1)) {
            m_scene.placeBefore(rootOf(now), rootOf(m_restackScratch[below + 1]));
            std::rotate(m_stackingOrder.begin() + below, at, at + 1);
            continue;
        }
        if (i + 1 == std::ssize(m_restackScratch)) {
            m_scene.raiseToTop(rootOf(id));
        } else {
            m_scene.placeBefore(rootOf(id), rootOf(m_restackScratch[i + 1]));
        }
        const auto from = std::ranges::find(m_stackingOrder, id);
        std::rotate(from, from + 1, at + 1);
    }
    notifyStateChanged(StatePart::StackingOrder);
}

void Compositor::syncFullscreenOutputs()
{
    std::uint64_t bits = 0;
    for (const OutputId id : m_outputs.ids()) {
        if (const OutputHot* const oh = m_outputs.hot(id); oh->bitIndex < 64 && fullscreenViewCoversOutput(id)) {
            bits |= std::uint64_t{1} << oh->bitIndex;
        }
    }
    if (std::exchange(m_fullscreenOutputBits, bits) != bits) {
        notifyStateChanged(StatePart::FullscreenOutputs);
    }
}

bool Compositor::syncViewCrop(ViewId id)
{
    const ViewHot* const vh = m_views.hot(id);
    if (!vh || !vh->mapped || !vh->viewRootNode.isValid()) {
        return false;
    }
    RectI crop;
    if (m_placementObserver.viewCrop && !vh->floating && !vh->interactiveMoving && !vh->interactiveResizing
        && !isViewFullscreen(id)) {
        if (m_layoutTransactions.entryFor(id)) {
            // The view is still at the place from before the layout, and the crop belongs to that place. After an
            // order it can be on another output already, where the old crop would hide it.
            const OutputHot* const oh = m_outputs.hot(vh->output);
            if (oh && isViewShownOn(id, *oh)) {
                return false;
            }
        } else {
            crop = m_placementObserver.viewCrop(m_placementObserver.userData, id);
        }
    }
    if (viewCrop(id) == crop) {
        return false;
    }
    m_scene.setCrop(vh->viewRootNode, crop);
    return true;
}

void Compositor::syncViewCrops()
{
    for (const ViewId id : m_views.ids()) {
        if (syncViewCrop(id)) {
            if (const ViewHot* const vh = m_views.hot(id); vh && vh->surface.isValid()) {
                syncSurfaceTreeMoved(vh->surface);
            }
        }
    }
}

void Compositor::flushFrameCallbacks(std::uint32_t timestampMs, OutputId onlyOutput)
{
    if (!onlyOutput.isValid()) {
        m_frameCallbacksDeferredForTick = false;
    }
    if (m_pendingFrameCallbacks.empty()) {
        return;
    }
    const bool haveOutputs = !m_outputs.empty();
    const bool asyncBackend = (m_backend != nullptr && m_backend->deliversAsyncPresentation());
    std::uint64_t onlyOutputBit = 0;
    if (onlyOutput.isValid()) {
        if (const OutputHot* const oh = m_outputs.hot(onlyOutput); oh && oh->bitIndex < 64) {
            onlyOutputBit = std::uint64_t{1} << oh->bitIndex;
        }
    }

    m_flushCallbacksScratch.clear();
    m_flushCallbacksScratch.swap(m_pendingFrameCallbacks);
    for (const FrameCallbackId cbId : m_flushCallbacksScratch) {
        const FrameCallbackHot* const fh = m_frameCallbacks.hot(cbId);
        const FrameCallbackCold* const fc = m_frameCallbacks.cold(cbId);
        if (!fh || !fc) {
            continue;
        }
        // Throttle callbacks for mapped surfaces that are completely occluded
        // or offscreen (workspace#32 section 1: visibility).
        bool deliver = true;
        if (haveOutputs && fh->surface.isValid()) {
            if (const SurfaceHot* const sh = m_surfaces.hot(fh->surface); sh && sh->committed.mapped) {
                const bool mirroredByPortal = isSurfaceMirroredByVisiblePortal(fh->surface, onlyOutput);
                deliver = sh->committed.visible || mirroredByPortal;
                if (deliver && !mirroredByPortal && onlyOutput.isValid()) {
                    const bool onThisOutput = sh->committed.primaryOutput == onlyOutput
                        || (!sh->committed.primaryOutput.isValid() && onlyOutputBit != 0
                            && (sh->committed.activeOutputsMask & onlyOutputBit) != 0);
                    deliver = onThisOutput;
                } else if (deliver && !mirroredByPortal && isOutputSkippedThisTick(sh->committed.primaryOutput)) {
                    // This tick of the frame clock is for other outputs. The callback waits for a tick
                    // of the output of the surface, so a client draws at the rate of its own output.
                    deliver = false;
                    m_frameCallbacksDeferredForTick = true;
                } else if (deliver && !onlyOutput.isValid() && asyncBackend) {
                    // Defer callbacks while every enabled output hosting this surface is
                    // hardware-sleeping, waiting on a page flip, or unable to present.
                    bool anyCheckedOutput = false;
                    bool allDeferred = true;
                    auto checkOutputDefer = [&](OutputId oid) {
                        if (!oid.isValid()) {
                            return;
                        }
                        const OutputHot* const oh = m_outputs.hot(oid);
                        if (!oh || !oh->enabled) {
                            return;
                        }
                        if (oh->powerOn) {
                            anyCheckedOutput = true;
                            if (!m_backend->hasPendingPageFlip(oid) && m_backend->canPresentOutput(oid)) {
                                allDeferred = false;
                            }
                        } else if (m_backend->supportsHardwareOutputPower(oid)) {
                            anyCheckedOutput = true;
                        }
                    };
                    if (sh->committed.visible) {
                        if (sh->committed.activeOutputsMask != 0) {
                            for (const OutputId oid : m_outputs.ids()) {
                                if (const OutputHot* const oh = m_outputs.hot(oid); oh && oh->bitIndex < 64
                                    && (sh->committed.activeOutputsMask & (std::uint64_t{1} << oh->bitIndex)) != 0) {
                                    checkOutputDefer(oid);
                                }
                            }
                        } else if (sh->committed.primaryOutput.isValid()) {
                            checkOutputDefer(sh->committed.primaryOutput);
                        }
                    }
                    if (mirroredByPortal) {
                        for (const OutputId oid : m_outputs.ids()) {
                            if (isSurfaceMirroredByVisiblePortal(fh->surface, oid)) {
                                checkOutputDefer(oid);
                            }
                        }
                    }
                    if (anyCheckedOutput && allDeferred) {
                        deliver = false;
                    }
                }
            } else if (onlyOutput.isValid()) {
                deliver = false;
            }
        } else if (onlyOutput.isValid()) {
            deliver = false;
        }
        if (!deliver) {
            m_pendingFrameCallbacks.push_back(cbId);
            continue;
        }
        wl_resource* const res = fc->resource;
        m_frameCallbacks.erase(cbId);
        if (res) {
            wl_callback_send_done(res, timestampMs);
            wl_resource_destroy(res);
        }
    }
    m_flushCallbacksScratch.clear();
}

void Compositor::applyCommits()
{
    PHOSPHOR_ZONE_SCOPED_N("Compositor::applyCommits");
    for (const OutputId id : std::exchange(m_outputsRefusedHdr, {})) {
        showInSdr(id);
    }
    const std::uint64_t nowNs = currentMonotonicNs();
    (void)m_wlCommitTiming.advanceTime(nowNs);
    (void)tryCompleteLayoutTransaction(nowNs);
    drainCommits();
    settleWorkspaces();
    // A window can go to another output, and a dialog can lose its parent.
    syncNewViews();
    restackViews();
    // A panel that hides again after the overview is no motion of the pointer.
    syncTopLayerFullscreenVisibility(/*mayMoveFocus=*/!m_focusWaitsForPointer);
    syncReactivePopups();
    syncFullscreenOutputs();
    syncViewCrops();
    if (m_scene.isDirty()) {
        damageAllOutputs();
    }
}

void Compositor::runVisibilityAndDamage()
{
    PHOSPHOR_ZONE_SCOPED_N("Compositor::runVisibilityAndDamage");
    // Placement tells the compositor when it changes the tiled views. Each frame also brings the tiled states of the
    // clients up to date, as it does the decorations.
    syncAllViewTiledStates();
    updateGlobalSurfaceVisibility(*this);
    advanceIdleTimers(currentMonotonicNs());

    // Arm frame-callback demand on outputs hosting visible surfaces with
    // pending wl_surface.frame callbacks (workspace#32 section 2).
    for (const OutputId oid : m_outputs.ids()) {
        if (const OutputHot* const oh = m_outputs.hot(oid); oh && oh->bitIndex < 64) {
            m_outputSchedulers[oh->bitIndex].setFrameCallbackPending(false);
        }
    }
    for (const FrameCallbackId cbId : m_pendingFrameCallbacks) {
        const FrameCallbackHot* const fh = m_frameCallbacks.hot(cbId);
        if (!fh || !fh->surface.isValid()) {
            continue;
        }
        const SurfaceHot* const sh = m_surfaces.hot(fh->surface);
        if (!sh || !sh->committed.mapped) {
            continue;
        }
        if (sh->committed.visible && sh->committed.primaryOutput.isValid()) {
            const OutputId primId = sh->committed.primaryOutput;
            if (const OutputHot* const oh = m_outputs.hot(primId);
                oh && oh->enabled && oh->bitIndex < 64 && !isOutputHardwareSleeping(primId, *oh)) {
                m_outputSchedulers[oh->bitIndex].setFrameCallbackPending(true);
            }
        }
        if (!m_sessionLocked && !m_portalMirrors.empty()) {
            for (const OutputId oid : m_outputs.ids()) {
                if (const OutputHot* const oh = m_outputs.hot(oid); oh && oh->enabled && oh->powerOn
                    && oh->bitIndex < 64 && isSurfaceMirroredByVisiblePortal(fh->surface, oid)) {
                    m_outputSchedulers[oh->bitIndex].setFrameCallbackPending(true);
                }
            }
        }
    }

    // Update lastFlattenedDrawCount without materializing a redundant DrawListEntry array.
    m_lastFlattenedDrawCount = m_scene.countRenderableDraws(m_scratchArena.resource());
    m_scratchArena.reset();
    m_scene.clearDirty();
}

void Compositor::buildOutputPlan(OutputId outputId, std::uint64_t bufferKey, OutputFramePlan& outPlan)
{
    PHOSPHOR_ZONE_SCOPED_N("Compositor::buildOutputPlan");
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || !oh->enabled || oh->bitIndex >= 64) {
        outPlan.draws.clear();
        outPlan.debugOverlays.clear();
        outPlan.renderDamagePx.clear();
        outPlan.clearDamagePx.clear();
        outPlan.needsBackgroundClear = false;
        return;
    }
    OutputDamageRing::DamageList bufferDamage;
    const bool forceFull = hasDebugMode(m_debugMode, DebugRenderMode::DamageRerender);
    m_outputDamageRings[oh->bitIndex].acquireBufferDamage(bufferKey, bufferDamage, forceFull);
    buildOutputFramePlan(*this, outputId, bufferDamage, m_cursor, m_debugMode, m_backgroundColor, m_frameArena, outPlan,
                         &m_scratchArena);
    m_scratchArena.reset();
}

void Compositor::commitOutputFrame(OutputId outputId, std::uint64_t bufferKey, std::uint64_t presentTimeNs,
                                   bool isDirectScanout)
{
    PHOSPHOR_ZONE_SCOPED_N("Compositor::commitOutputFrame");
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || oh->bitIndex >= 64) {
        return;
    }
    m_outputDamageRings[oh->bitIndex].commitFrame(bufferKey);
    m_outputSchedulers[oh->bitIndex].onFramePresented(presentTimeNs);

    const bool asyncPresent = m_backend && m_backend->deliversAsyncPresentation();
    if (!asyncPresent) {
        auto& scanState = m_outputScanoutStates[oh->bitIndex];
        const BufferId prevActive = scanState.activeScanoutBuffer;
        scanState.activeScanoutBuffer = scanState.pendingScanoutBuffer;
        scanState.pendingScanoutBuffer = {};
        if (prevActive.isValid()) {
            unpinDirectScanoutBuffer(prevActive);
        }
    }

    const std::uint64_t effectiveTimeNs = presentTimeNs != 0 ? presentTimeNs : currentMonotonicNs();
    const std::uint32_t nominalRefreshNs =
        oh->refreshMilliHz > 0 ? static_cast<std::uint32_t>(1'000'000'000'000ULL / oh->refreshMilliHz) : 16'666'667u;
#if defined(WP_PRESENTATION_FEEDBACK_KIND_FIXED_RATE_SINCE_VERSION)                                                    \
    && defined(WP_PRESENTATION_FEEDBACK_KIND_VARIABLE_RATE_SINCE_VERSION)
    const std::uint32_t refreshNs = nominalRefreshNs;
#else
    const std::uint32_t refreshNs = oh->adaptiveSync ? 0u : nominalRefreshNs;
#endif
    // The refresh counter of the output, not the count of rendered frames: a client reads the
    // number of refreshes between two frames from it.
    const std::uint64_t seq = m_outputSchedulers[oh->bitIndex].msc;
    const std::uint64_t outBit = std::uint64_t{1} << oh->bitIndex;

    m_presentedFeedbacksScratch.clear();
    for (const SurfaceId sid : m_surfaces.ids()) {
        const SurfaceHot* const sh = m_surfaces.hot(sid);
        SurfaceCold* const sc = m_surfaces.cold(sid);
        if (!sh || !sc || sc->latchedPresentationFeedbacks.empty()) {
            continue;
        }
        const bool onOutput = sh->committed.primaryOutput == outputId
            || (!sh->committed.primaryOutput.isValid() && (sh->committed.activeOutputsMask & outBit) != 0);
        if (onOutput) {
            m_presentedFeedbacksScratch.insert(m_presentedFeedbacksScratch.end(),
                                               sc->latchedPresentationFeedbacks.begin(),
                                               sc->latchedPresentationFeedbacks.end());
            sc->latchedPresentationFeedbacks.clear();
        }
    }
    if (!m_presentedFeedbacksScratch.empty()) {
        if (asyncPresent) {
            auto& pending = m_pendingFlipFeedbacks[oh->bitIndex];
            pending.insert(pending.end(), m_presentedFeedbacksScratch.begin(), m_presentedFeedbacksScratch.end());
            m_presentedFeedbacksScratch.clear();
        } else {
            std::uint32_t presFlags = static_cast<std::uint32_t>(WP_PRESENTATION_FEEDBACK_KIND_VSYNC)
                | (isDirectScanout ? static_cast<std::uint32_t>(WP_PRESENTATION_FEEDBACK_KIND_ZERO_COPY) : 0u);
#if defined(WP_PRESENTATION_FEEDBACK_KIND_FIXED_RATE_SINCE_VERSION)                                                    \
    && defined(WP_PRESENTATION_FEEDBACK_KIND_VARIABLE_RATE_SINCE_VERSION)
            if (refreshNs > 0u) {
                presFlags |= oh->adaptiveSync ? static_cast<std::uint32_t>(WP_PRESENTATION_FEEDBACK_KIND_VARIABLE_RATE)
                                              : static_cast<std::uint32_t>(WP_PRESENTATION_FEEDBACK_KIND_FIXED_RATE);
            }
#endif
            m_wlPresentation.sendPresented(m_presentedFeedbacksScratch, outputId, effectiveTimeNs, refreshNs, seq,
                                           presFlags);
            m_presentedFeedbacksScratch.clear();
        }
    }

    m_wlFifo.onOutputPresented(outputId);
    if (!asyncPresent) {
        m_extSessionLock.onOutputPresented(outputId);
    } else if (m_sessionLocked) {
        // The output still shows the frame before this one. One flip is in flight at most, so the next flip of the
        // primary plane is the one of this frame.
        m_lockedFlipMask |= outBit;
        m_lockedFrameFailures[oh->bitIndex] = {};
    }
    m_extImageCopyCapture.onOutputPresented(outputId);
}

void Compositor::onBackendPageFlipped(OutputId outputId, std::uint64_t presentTimeNs, std::uint64_t sequence,
                                      std::uint32_t flags, bool primaryPlaneFlipped)
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || oh->bitIndex >= 64) {
        return;
    }

    if (primaryPlaneFlipped) {
        auto& scanState = m_outputScanoutStates[oh->bitIndex];
        const BufferId prevActive = scanState.activeScanoutBuffer;
        scanState.activeScanoutBuffer = scanState.pendingScanoutBuffer;
        scanState.pendingScanoutBuffer = {};
        if (prevActive.isValid()) {
            unpinDirectScanoutBuffer(prevActive);
        }
        const BufferId prevOverlay = scanState.activeOverlayBuffer;
        scanState.activeOverlayBuffer = scanState.pendingOverlayBuffer;
        scanState.pendingOverlayBuffer = {};
        if (prevOverlay.isValid()) {
            unpinDirectScanoutBuffer(prevOverlay);
        }
    }

    m_outputSchedulers[oh->bitIndex].onVblank(presentTimeNs);

    std::uint32_t effectiveFlags = flags;
    std::uint64_t effectiveTimeNs = presentTimeNs;
    if (effectiveTimeNs == 0) {
        effectiveTimeNs = currentMonotonicNs();
        effectiveFlags &= ~WP_PRESENTATION_FEEDBACK_KIND_HW_CLOCK;
    }
    const std::uint32_t nominalRefreshNs =
        oh->refreshMilliHz > 0 ? static_cast<std::uint32_t>(1'000'000'000'000ULL / oh->refreshMilliHz) : 16'666'667u;
#if defined(WP_PRESENTATION_FEEDBACK_KIND_FIXED_RATE_SINCE_VERSION)                                                    \
    && defined(WP_PRESENTATION_FEEDBACK_KIND_VARIABLE_RATE_SINCE_VERSION)
    const bool hasVsync = (effectiveFlags & WP_PRESENTATION_FEEDBACK_KIND_VSYNC) != 0;
    const std::uint32_t refreshNs = (oh->adaptiveSync && !hasVsync) ? 0u : nominalRefreshNs;
    if (refreshNs > 0u && hasVsync) {
        effectiveFlags |= oh->adaptiveSync ? static_cast<std::uint32_t>(WP_PRESENTATION_FEEDBACK_KIND_VARIABLE_RATE)
                                           : static_cast<std::uint32_t>(WP_PRESENTATION_FEEDBACK_KIND_FIXED_RATE);
    }
#else
    const std::uint32_t refreshNs = oh->adaptiveSync ? 0u : nominalRefreshNs;
#endif

    if (primaryPlaneFlipped) {
        auto& pending = m_pendingFlipFeedbacks[oh->bitIndex];
        if (!pending.empty()) {
            std::vector<PresentationFeedbackId> toSend;
            toSend.swap(pending);
            m_wlPresentation.sendPresented(toSend, outputId, effectiveTimeNs, refreshNs, sequence, effectiveFlags);
        }
        const std::uint32_t tsMs = static_cast<std::uint32_t>(effectiveTimeNs / 1'000'000ULL);
        flushFrameCallbacks(tsMs, outputId);
        const std::uint64_t outBit = std::uint64_t{1} << oh->bitIndex;
        if ((m_lockedFlipMask & outBit) != 0) {
            m_lockedFlipMask &= ~outBit;
            m_lockedFrameDiscards[oh->bitIndex] = 0;
            m_extSessionLock.onOutputPresented(outputId);
        }
    }
    m_display.flushClients();
}

void Compositor::onBackendPageFlipDiscarded(OutputId outputId)
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || oh->bitIndex >= 64) {
        return;
    }
    const std::uint64_t outBit = std::uint64_t{1} << oh->bitIndex;
    bool cannotShowLock = false;
    if ((m_lockedFlipMask & outBit) != 0) {
        m_lockedFlipMask &= ~outBit;
        cannotShowLock = ++m_lockedFrameDiscards[oh->bitIndex] >= MaxLockedFrameDiscards;
    }
    auto& scanState = m_outputScanoutStates[oh->bitIndex];
    if (scanState.pendingScanoutBuffer.isValid()) {
        const BufferId pendingBuf = scanState.pendingScanoutBuffer;
        scanState.pendingScanoutBuffer = {};
        unpinDirectScanoutBuffer(pendingBuf);
    }
    if (scanState.pendingOverlayBuffer.isValid()) {
        const BufferId pendingOv = scanState.pendingOverlayBuffer;
        scanState.pendingOverlayBuffer = {};
        unpinDirectScanoutBuffer(pendingOv);
    }
    auto& pending = m_pendingFlipFeedbacks[oh->bitIndex];
    if (!pending.empty()) {
        std::vector<PresentationFeedbackId> toDiscard;
        toDiscard.swap(pending);
        m_wlPresentation.sendDiscarded(toDiscard);
        m_display.flushClients();
    }
    if (cannotShowLock) {
        m_lockedFrameDiscards[oh->bitIndex] = 0;
        giveUpOnLockedFrame(outputId);
    }
}

void Compositor::onOutputFrameFailed(OutputId outputId)
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || !m_extSessionLock.isWaitingFor(oh->bitIndex)) {
        return;
    }
    // A longer pause means that nothing asked for a frame, for example on another VT.
    constexpr std::uint64_t MaxPauseNs = 1'000'000'000ULL;
    const std::uint64_t nowNs = currentMonotonicNs();
    LockedFrameFailure& failure = m_lockedFrameFailures[oh->bitIndex];
    if (failure.lastNs == 0 || nowNs - failure.lastNs > MaxPauseNs) {
        failure.firstNs = nowNs;
    }
    failure.lastNs = nowNs;
    if (nowNs - failure.firstNs >= MaxLockedFrameFailureNs) {
        failure = {};
        giveUpOnLockedFrame(outputId);
    }
}

void Compositor::giveUpOnLockedFrame(OutputId outputId)
{
    // An output that does not go off either can still show the desktop. Then the lock waits, and this runs again after
    // the next dropped frames.
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || !oh->powerOn || !m_extSessionLock.isWaitingFor(oh->bitIndex)) {
        return;
    }
    // The lock stops waiting when the hardware is off, which can be after a flip in flight. A backend that cannot turn
    // the hardware off shows a black frame, and the lock waits for that frame.
    if (setOutputPowerMode(outputId, false)) {
        m_outputsToTurnOn.push_back(outputId);
        m_outputsOffByLock.push_back(outputId);
    }
}

void Compositor::retryOutputsToTurnOn(std::uint64_t nowNs)
{
    m_outputsToTurnOnTriedNs = nowNs;
    for (const OutputId id : std::exchange(m_outputsToTurnOn, {})) {
        if (std::ranges::contains(m_outputsOffByLock, id) || (!setOutputPowerMode(id, true) && m_outputs.hot(id))) {
            m_outputsToTurnOn.push_back(id);
        }
    }
}

void Compositor::requestAllViewsReconfigure()
{
    for (const SurfaceId sid : m_surfaces.ids()) {
        if (SurfaceHot* const sh = m_surfaces.hot(sid);
            sh && sh->committed.mapped && sh->committed.isShm && sh->committed.bufferHeld) {
            sh->committed.shmUploadNeeded = true;
            if (SurfaceCold* const sc = m_surfaces.cold(sid)) {
                sc->committedRegions.pendingUploadDamage.clear();
            }
        }
    }
    for (const OutputId oid : m_outputs.ids()) {
        invalidateOutputBuffers(oid);
        recomputeOutputLayers(oid, /*notifyWorkArea=*/false);
        m_extSessionLock.onOutputResized(oid);
    }
    for (const LayerSurfaceId lsid : m_layerSurfaces.ids()) {
        const LayerSurfaceHot* const lh = m_layerSurfaces.hot(lsid);
        if (!lh || lh->closed || !lh->configured || !lh->surface.isValid()) {
            continue;
        }
        if (const SurfaceHot* const sh = m_surfaces.hot(lh->surface); sh && sh->committed.mapped) {
            (void)m_wlrLayerShell.sendConfigure(lsid, lh->lastSentWidth, lh->lastSentHeight);
        }
    }
    damageAllOutputs();
    for (const ViewId vid : m_views.ids()) {
        const ViewHot* const vh = m_views.hot(vid);
        if (!vh || !vh->mapped || !vh->toplevel.isValid()) {
            continue;
        }
        (void)m_xdgShell.sendToplevelStateConfigure(vh->toplevel);
    }
    m_display.flushClients();
}

void Compositor::releaseAllPressedInput(std::uint32_t timeMs)
{
    endWindowSwitch(false);
    cancelActivePointerGestures(timeMs);
    m_pendingHotCorner = HotCornerSlot::None;
    m_pendingHotCornerOutput = OutputId{};
    m_pendingHotCornerDeadlineNs = 0;
    m_pendingDndEdgeActive = false;
    m_dndEdgeLatched = false;
    m_pendingDndEdgeOutput = OutputId{};
    m_pendingDndEdgeDeadlineNs = 0;
    m_wlTabletV2.releaseAllProximityAndPadFocus(timeMs);
    cancelOverviewDrag();
    cancelActiveTouches(/*cancelTouchGrabs=*/true);
    if (m_interactiveGrab.kind != InteractiveGrabKind::None) {
        endInteractiveGrab(/*cancelled=*/true);
    }
    m_input.clearKeybindRepeat();
    m_input.clearPendingReleaseBinds();
    const std::vector<std::uint32_t> heldKeys = m_input.pressedKeys();
    for (const std::uint32_t key : heldKeys) {
        injectKey(timeMs, key, false);
    }
    m_globalShortcuts.deactivateAllHeld(static_cast<std::uint64_t>(timeMs));
    const std::vector<std::uint32_t> heldButtons = m_input.pressedButtons();
    if (!heldButtons.empty()) {
        for (const std::uint32_t button : heldButtons) {
            injectPointerButton(timeMs, button, false);
        }
        injectPointerFrame();
    }
    m_display.flushClients();
}

void Compositor::syncBackendHardwareCursor()
{
    if (!m_backend || !m_backend->supportsHardwareCursor()) {
        return;
    }

    std::uint32_t maxCursorW = 64;
    std::uint32_t maxCursorH = 64;
    m_backend->hardwareCursorLimits(maxCursorW, maxCursorH);
    if (maxCursorW == 0 || maxCursorH == 0) {
        return;
    }
    maxCursorW = std::min<std::uint32_t>(maxCursorW, 256);
    maxCursorH = std::min<std::uint32_t>(maxCursorH, 256);

    bool pixelsUsable = false;
    if (!m_cursor.visible) {
        m_hwCursorValid = false;
    } else if (m_cursor.surface.isValid()) {
        const SurfaceHot* const csh = m_surfaces.hot(m_cursor.surface);
        const bool transformCompatible = csh && csh->committed.mapped && csh->committed.isShm
            && csh->committed.bufferScale == 1 && csh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_NORMAL
            && !csh->committed.hasViewportSource && !csh->committed.hasViewportDest;
        if (transformCompatible) {
            const bool cacheHit = m_hwCursorValid && !m_hwCursorCachedFallback
                && m_hwCursorCachedSurface == m_cursor.surface
                && m_hwCursorCachedSurfaceSerial == csh->committed.contentSerial;
            if (cacheHit) {
                pixelsUsable = true;
            } else if (csh->committed.bufferHeld && csh->committed.buffer.isValid()) {
                const BufferCold* const bc = m_buffers.cold(csh->committed.buffer);
                if (bc && bc->resource) {
                    if (wl_shm_buffer* const shm = wl_shm_buffer_get(bc->resource)) {
                        const std::int32_t w = wl_shm_buffer_get_width(shm);
                        const std::int32_t h = wl_shm_buffer_get_height(shm);
                        const std::int32_t stride = wl_shm_buffer_get_stride(shm);
                        const std::uint32_t fmt = wl_shm_buffer_get_format(shm);
                        const bool formatOk = (fmt == WL_SHM_FORMAT_ARGB8888 || fmt == WL_SHM_FORMAT_XRGB8888
                                               || fmt == WL_SHM_FORMAT_ABGR8888 || fmt == WL_SHM_FORMAT_XBGR8888);
                        if (formatOk && w > 0 && h > 0 && static_cast<std::uint32_t>(w) <= maxCursorW
                            && static_cast<std::uint32_t>(h) <= maxCursorH
                            && static_cast<std::int64_t>(stride) >= static_cast<std::int64_t>(w) * 4) {
                            const std::int32_t dstStride = w * 4;
                            const std::size_t dstBytes =
                                static_cast<std::size_t>(dstStride) * static_cast<std::size_t>(h);
                            // Allocate before wl_shm_buffer_begin_access so bad_alloc never skips end_access.
                            m_hwCursorPixels.resize(dstBytes);

                            struct ShmAccessGuard
                            {
                                wl_shm_buffer* buf = nullptr;
                                explicit ShmAccessGuard(wl_shm_buffer* b) noexcept
                                    : buf(b)
                                {
                                    wl_shm_buffer_begin_access(buf);
                                }
                                ~ShmAccessGuard()
                                {
                                    wl_shm_buffer_end_access(buf);
                                }
                            };
                            bool copied = false;
                            {
                                ShmAccessGuard guard(shm);
                                const auto* const src = static_cast<const std::uint8_t*>(wl_shm_buffer_get_data(shm));
                                if (src) {
                                    const bool isBgra =
                                        (fmt == WL_SHM_FORMAT_ARGB8888 || fmt == WL_SHM_FORMAT_XRGB8888);
                                    const bool forceOpaque =
                                        (fmt == WL_SHM_FORMAT_XRGB8888 || fmt == WL_SHM_FORMAT_XBGR8888);
                                    for (std::int32_t y = 0; y < h; ++y) {
                                        const std::uint8_t* const srow = src + static_cast<std::ptrdiff_t>(y) * stride;
                                        std::uint8_t* const drow =
                                            m_hwCursorPixels.data() + static_cast<std::ptrdiff_t>(y) * dstStride;
                                        for (std::int32_t x = 0; x < w; ++x) {
                                            const std::uint8_t c0 = srow[x * 4 + 0];
                                            const std::uint8_t c1 = srow[x * 4 + 1];
                                            const std::uint8_t c2 = srow[x * 4 + 2];
                                            const std::uint8_t c3 = forceOpaque ? 0xFFu : srow[x * 4 + 3];
                                            drow[x * 4 + 0] = isBgra ? c2 : c0;
                                            drow[x * 4 + 1] = c1;
                                            drow[x * 4 + 2] = isBgra ? c0 : c2;
                                            drow[x * 4 + 3] = c3;
                                        }
                                    }
                                    copied = true;
                                }
                            }
                            if (copied) {
                                m_hwCursorWidth = w;
                                m_hwCursorHeight = h;
                                m_hwCursorStride = dstStride;
                                m_hwCursorCachedSurface = m_cursor.surface;
                                m_hwCursorCachedSurfaceSerial = csh->committed.contentSerial;
                                m_hwCursorCachedFallback = false;
                                m_hwCursorCachedSpriteBitmap = false;
                                m_hwCursorCachedSpriteSerial = 0;
                                m_hwCursorValid = true;
                                ++m_hwCursorContentSerial;
                                pixelsUsable = true;
                            }
                        }
                    }
                }
            }
        }
        if (!pixelsUsable) {
            m_hwCursorValid = false;
        }
    } else if (m_cursor.shape != 0) {
        const CursorBitmap& spriteBmp = resolveCursorSprite(m_cursor.shape, 1.0);
        const bool spriteFits = spriteBmp.isValid() && static_cast<std::uint32_t>(spriteBmp.width) <= maxCursorW
            && static_cast<std::uint32_t>(spriteBmp.height) <= maxCursorH;
        if (spriteFits) {
            const bool cacheHit = m_hwCursorValid && m_hwCursorCachedSpriteBitmap
                && m_hwCursorCachedSpriteSerial == spriteBmp.contentSerial && m_hwCursorWidth == spriteBmp.width
                && m_hwCursorHeight == spriteBmp.height;
            if (!cacheHit) {
                m_hwCursorPixels = spriteBmp.rgbaPixels;
                m_hwCursorWidth = spriteBmp.width;
                m_hwCursorHeight = spriteBmp.height;
                m_hwCursorStride = spriteBmp.width * 4;
                m_hwCursorCachedSurface = {};
                m_hwCursorCachedSurfaceSerial = 0;
                m_hwCursorCachedFallback = false;
                m_hwCursorCachedSpriteBitmap = true;
                m_hwCursorCachedSpriteSerial = spriteBmp.contentSerial;
                m_hwCursorValid = true;
                ++m_hwCursorContentSerial;
            }
            pixelsUsable = true;
        } else {
            m_hwCursorValid = false;
        }
    } else {
        const std::int32_t w = std::clamp<std::int32_t>(m_cursor.width, 1, static_cast<std::int32_t>(maxCursorW));
        const std::int32_t h = std::clamp<std::int32_t>(m_cursor.height, 1, static_cast<std::int32_t>(maxCursorH));
        if (!m_hwCursorValid || !m_hwCursorCachedFallback || m_hwCursorWidth != w || m_hwCursorHeight != h) {
            const std::int32_t dstStride = w * 4;
            m_hwCursorPixels.resize(static_cast<std::size_t>(dstStride) * static_cast<std::size_t>(h));
            const auto r = static_cast<std::uint8_t>(std::clamp(m_cursor.fallbackColor[0], 0.0f, 1.0f) * 255.0f);
            const auto g = static_cast<std::uint8_t>(std::clamp(m_cursor.fallbackColor[1], 0.0f, 1.0f) * 255.0f);
            const auto b = static_cast<std::uint8_t>(std::clamp(m_cursor.fallbackColor[2], 0.0f, 1.0f) * 255.0f);
            const auto a = static_cast<std::uint8_t>(std::clamp(m_cursor.fallbackColor[3], 0.0f, 1.0f) * 255.0f);
            for (std::size_t i = 0; i < m_hwCursorPixels.size(); i += 4) {
                m_hwCursorPixels[i + 0] = r;
                m_hwCursorPixels[i + 1] = g;
                m_hwCursorPixels[i + 2] = b;
                m_hwCursorPixels[i + 3] = a;
            }
            m_hwCursorWidth = w;
            m_hwCursorHeight = h;
            m_hwCursorStride = dstStride;
            m_hwCursorCachedSurface = {};
            m_hwCursorCachedSurfaceSerial = 0;
            m_hwCursorCachedFallback = true;
            m_hwCursorCachedSpriteBitmap = false;
            m_hwCursorCachedSpriteSerial = 0;
            m_hwCursorValid = true;
            ++m_hwCursorContentSerial;
        }
        pixelsUsable = true;
    }

    const bool forceSoftwareCursor = isCursorEffectivelySoftwareForced();
    SoftwareCursorState activeHwCursorState = m_cursor;
    if (pixelsUsable && m_hwCursorCachedSpriteBitmap && !m_cursor.surface.isValid() && m_cursor.shape != 0) {
        const CursorBitmap& spriteBmp = resolveCursorSprite(m_cursor.shape, 1.0);
        if (spriteBmp.isValid()) {
            activeHwCursorState.width = spriteBmp.width;
            activeHwCursorState.height = spriteBmp.height;
            activeHwCursorState.hotspotX = spriteBmp.hotspotX;
            activeHwCursorState.hotspotY = spriteBmp.hotspotY;
        }
    }
    SoftwareCursorState hiddenCursorState = activeHwCursorState;
    hiddenCursorState.visible = false;

    bool anyPoweredEnabledOutput = false;
    bool allPoweredUseHwCursor = !forceSoftwareCursor;
    for (const OutputId oid : m_outputs.ids()) {
        const bool outputForceSw = isCursorEffectivelySoftwareForced(oid);
        const SoftwareCursorState& hwCursorState = outputForceSw ? hiddenCursorState : activeHwCursorState;
        const std::uint8_t* const pixelPtr = (!outputForceSw && pixelsUsable) ? m_hwCursorPixels.data() : nullptr;
        const std::int32_t pW = (!outputForceSw && pixelsUsable) ? m_hwCursorWidth : 0;
        const std::int32_t pH = (!outputForceSw && pixelsUsable) ? m_hwCursorHeight : 0;
        const std::int32_t pStride = (!outputForceSw && pixelsUsable) ? m_hwCursorStride : 0;
        const bool hadHwCursor = m_backend->usesHardwareCursor(oid);
        const bool nowHwCursor =
            m_backend->updateHardwareCursor(oid, hwCursorState, pixelPtr, pW, pH, pStride, m_hwCursorContentSerial);
        if (const OutputHot* const oh = m_outputs.hot(oid); oh && oh->enabled && oh->powerOn) {
            anyPoweredEnabledOutput = true;
            if (!nowHwCursor) {
                allPoweredUseHwCursor = false;
            }
        }
        if (hadHwCursor != nowHwCursor) {
            if (const OutputHot* const oh = m_outputs.hot(oid)) {
                damageGlobalRect(oh->logicalGeometry);
            }
        }
    }
    const bool allEnabledUseHwCursor = anyPoweredEnabledOutput && allPoweredUseHwCursor;

    // Release the client's SHM cursor wl_buffer once hardware cursor owns the copied pixels
    // on every active output (unless a live pointer shader pack needs the GPU cursor texture).
    if (pixelsUsable && allEnabledUseHwCursor && !m_pointerNeedsCursorSprite && m_cursor.surface.isValid()) {
        if (const SurfaceHot* const csh = m_surfaces.hot(m_cursor.surface);
            csh && csh->committed.isShm && csh->committed.shmUploadNeeded) {
            markSurfaceShmUploaded(m_cursor.surface);
        }
    }
}

void Compositor::setPointerForceSoftwareCursor(OutputId outputId, bool force)
{
    if (!outputId.isValid()) {
        return;
    }
    const auto it = std::find(m_pointerForceSwCursorOutputs.begin(), m_pointerForceSwCursorOutputs.end(), outputId);
    if (force) {
        if (it == m_pointerForceSwCursorOutputs.end()) {
            m_pointerForceSwCursorOutputs.push_back(outputId);
        }
    } else if (it != m_pointerForceSwCursorOutputs.end()) {
        m_pointerForceSwCursorOutputs.erase(it);
    }
}

void Compositor::clearPointerForceSoftwareCursor() noexcept
{
    m_pointerForceSwCursorOutputs.clear();
}

bool Compositor::isPointerForcingSoftwareCursor(OutputId outputId) const noexcept
{
    if (!outputId.isValid()) {
        return false;
    }
    return std::find(m_pointerForceSwCursorOutputs.begin(), m_pointerForceSwCursorOutputs.end(), outputId)
        != m_pointerForceSwCursorOutputs.end();
}

void Compositor::setPointerTrailActive(OutputId outputId, bool active)
{
    if (!outputId.isValid()) {
        return;
    }
    const auto it = std::find(m_pointerActiveTrailOutputs.begin(), m_pointerActiveTrailOutputs.end(), outputId);
    if (active) {
        if (it == m_pointerActiveTrailOutputs.end()) {
            m_pointerActiveTrailOutputs.push_back(outputId);
        }
    } else if (it != m_pointerActiveTrailOutputs.end()) {
        m_pointerActiveTrailOutputs.erase(it);
    }
}

void Compositor::clearPointerTrailActive() noexcept
{
    m_pointerActiveTrailOutputs.clear();
}

bool Compositor::hasActivePointerTrail(OutputId outputId) const noexcept
{
    if (!outputId.isValid()) {
        return false;
    }
    return std::find(m_pointerActiveTrailOutputs.begin(), m_pointerActiveTrailOutputs.end(), outputId)
        != m_pointerActiveTrailOutputs.end();
}

bool Compositor::outputHasFullscreenView(OutputId outputId) const noexcept
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    return oh && oh->powerOn && fullscreenViewCoversOutput(outputId);
}

bool Compositor::fullscreenViewCoversOutput(OutputId outputId) const noexcept
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || !oh->enabled) {
        return false;
    }
    for (const ViewId vid : m_stackingOrder) {
        const ViewHot* const vh = m_views.hot(vid);
        if (!vh || !isViewVisibleOnActiveWorkspace(vid) || !isViewFullscreen(vid)) {
            continue;
        }
        if (vh->geometry.intersects(oh->logicalGeometry)) {
            return true;
        }
    }
    return false;
}

void Compositor::finishFrame(std::uint32_t timestampMs)
{
    PHOSPHOR_ZONE_SCOPED_N("Compositor::finishFrame");
    m_wlFifo.releaseOccludedBarriers();
    flushFrameCallbacks(timestampMs);
    ++m_presentedFrameSequence;
    if (m_placementObserver.onFrameFinished) {
        m_placementObserver.onFrameFinished(m_placementObserver.userData, m_presentedFrameSequence);
    }
    if (m_interactiveGrab.kind == InteractiveGrabKind::Resize && !m_interactiveGrab.handledByPlacement
        && m_interactiveGrab.hasPendingResizeGeometry && !layoutWaitsFor(m_interactiveGrab.view)) {
        dispatchInteractiveResizeGeometry(m_interactiveGrab.pendingResizeGeometry);
    }
    m_display.flushClients();
    m_frameArena.reset();
}

void Compositor::tickFrame(std::uint32_t timestampMs)
{
    // Fixed system order (workspace#32 rule 5):
    // applyCommits -> visibilityAndDamage -> finishFrame (callbacks + flush + arena reset)
    applyCommits();
    runVisibilityAndDamage();
    finishFrame(timestampMs);
}

const RegionCold* Compositor::regionColdFromResource(wl_resource* resource) const noexcept
{
    const RegionId id = m_wlCompositor.regionIdFromResource(resource);
    return id.isValid() ? m_regions.cold(id) : nullptr;
}

bool Compositor::filterGlobal(const wl_client* client, const wl_global* global, void* data)
{
    const auto* self = static_cast<const Compositor*>(data);
    if (!self || !global) {
        return false;
    }
    if (self->m_xwaylandShell.isGlobal(global)) {
        return self->m_xwaylandShell.isClientAllowed(client);
    }
    if (self->m_wlSyncObj.isGlobal(global)) {
        // libwayland ends a client that binds a global which the filter hides from it since the announcement.
        return self->m_renderCompat.explicitSync || self->m_display.keepsExplicitSync(const_cast<wl_client*>(client));
    }
    if (self->m_wlSeat.isPrivilegedGlobal(global) || self->m_textInputMethod.isPrivilegedGlobal(global)
        || self->m_extSessionLock.isPrivilegedGlobal(global) || self->m_wlSecurityContext.isPrivilegedGlobal(global)
        || self->m_wlDataDevice.isPrivilegedGlobal(global) || self->m_foreignToplevel.isPrivilegedGlobal(global)
        || self->m_wlrOutputManagement.isPrivilegedGlobal(global) || self->m_wlrOutputPower.isPrivilegedGlobal(global)
        || self->m_wlrGammaControl.isPrivilegedGlobal(global)
        || self->m_extImageCopyCapture.isPrivilegedGlobal(global)) {
        return self->isClientPrivileged(const_cast<wl_client*>(client));
    }
    return true;
}

bool Compositor::isClientPrivileged(wl_client* client) const noexcept
{
    if (!client) {
        return false;
    }
    // Clients accepted via wp_security_context_v1 or explicitly marked sandboxed
    // are always denied privileged protocols, even in --test-mode.
    if (m_display.isClientSandboxed(client)) {
        return false;
    }
    if (m_testMode) {
        return true;
    }
    return m_display.findClient(client).isValid();
}

void Compositor::setClientSandboxed(wl_client* client, bool sandboxed) noexcept
{
    m_display.setClientSandboxed(client, sandboxed);
}

bool Compositor::setKeyboardConfig(const KeyboardConfig& config)
{
    if (!m_input.setKeyboardConfig(config)) {
        return false;
    }
    for (const std::uint32_t keycode : m_input.pressedKeys()) {
        (void)m_input.keymap().updateKey(keycode, true);
    }
    if (config.numlockOnStartup && !m_numlockStartupApplied) {
        (void)m_input.keymap().setNumLock(true);
        m_numlockStartupApplied = true;
    }
    m_wlSeat.broadcastKeymap();
    m_wlSeat.broadcastRepeatInfo();
    m_textInputMethod.broadcastKeymap();
    m_textInputMethod.broadcastRepeatInfo();
    const XkbModifierWireState mods = m_input.keymap().wireState();
    m_wlSeat.sendModifiers(mods);
    (void)m_textInputMethod.forwardModifiersToGrab(mods);
    notifyStateChanged(StatePart::Input);
    return true;
}

void Compositor::setKeyboardRepeat(std::int32_t rate, std::int32_t delayMs)
{
    m_input.setKeyboardRepeat(rate, delayMs);
    m_wlSeat.broadcastRepeatInfo();
    m_textInputMethod.broadcastRepeatInfo();
}

void Compositor::setFocusConfig(const FocusConfig& config)
{
    m_input.setFocusConfig(config);
    m_wlDataDevice.setPrimarySelectionEnabled(config.middleClickPaste);
    if (config.policy == FocusPolicy::Click) {
        m_pendingFfmView = ViewId{};
        m_pendingFfmClearFocus = false;
        m_pendingFfmDeadlineNs = 0;
    }
    notifyStateChanged(StatePart::Input);
}

void Compositor::setCursorConfig(const CursorConfig& config)
{
    const CursorConfig prev = m_input.cursorConfig();
    const std::int32_t prevEffectiveSize = effectiveCursorBaseSize();
    m_input.setCursorConfig(config);
    const CursorConfig& cur = m_input.cursorConfig();
    const std::string nextEffectiveTheme = effectiveCursorTheme();
    const std::int32_t nextEffectiveSize = effectiveCursorBaseSize();
    const bool appearanceChanged = (prev.theme != cur.theme || m_appliedCursorTheme != nextEffectiveTheme
                                    || prevEffectiveSize != nextEffectiveSize);
    m_appliedCursorTheme = nextEffectiveTheme;
    if (appearanceChanged) {
        m_cursorThemeCache.clear();
        m_hwCursorCachedSpriteBitmap = false;
        m_hwCursorCachedSpriteSerial = 0;
        m_hwCursorValid = false;
        if (m_cursor.visible && m_cursor.width > 0 && m_cursor.height > 0) {
            damageGlobalRect(scaledCursorLogicalRect(m_cursor));
        }
    }
    bool visibilityChanged = false;
    if (!cur.hideWhenTyping && m_cursorHiddenByTyping) {
        m_cursorHiddenByTyping = false;
        visibilityChanged = true;
    }
    if (cur.hideAfterInactiveMs == 0 && m_cursorHiddenByInactivity) {
        m_cursorHiddenByInactivity = false;
        visibilityChanged = true;
    }
    if (!cur.shakeToFind && m_cursorShakeScale > 1.0f) {
        m_cursorShakeScale = 1.0f;
        m_shakeReversals = 0;
        m_shakeDistance = 0.0;
        damageAllOutputs();
    }
    if (prev != cur || appearanceChanged || visibilityChanged) {
        notifyCursorChanged();
        syncBackendHardwareCursor();
    }
    notifyStateChanged(StatePart::Input);
}

void Compositor::setGestureConfig(const GestureConfig& config)
{
    cancelActivePointerGestures(0);
    m_input.setGestureConfig(config);
    resetGestureAndEdgeState();
}

void Compositor::setScreencastBlockAppIds(std::vector<std::string> patterns)
{
    std::vector<std::string> cleaned;
    cleaned.reserve(patterns.size());
    for (std::string& pat : patterns) {
        std::size_t start = 0;
        while (start < pat.size() && (pat[start] == ' ' || pat[start] == '\t')) {
            ++start;
        }
        std::size_t end = pat.size();
        while (end > start && (pat[end - 1] == ' ' || pat[end - 1] == '\t')) {
            --end;
        }
        if (end > start) {
            cleaned.emplace_back(pat.substr(start, end - start));
        }
    }
    if (m_screencastBlockAppIds == cleaned) {
        return;
    }
    m_screencastBlockAppIds = std::move(cleaned);
    damageAllOutputs();
    m_extImageCopyCapture.onScreencastPolicyChanged();
}

std::string_view privacyRedactionModeName(PrivacyRedactionMode mode) noexcept
{
    switch (mode) {
    case PrivacyRedactionMode::Omit:
        return "omit";
    case PrivacyRedactionMode::Blur:
        return "blur";
    case PrivacyRedactionMode::Blackout:
    default:
        return "blackout";
    }
}

bool parsePrivacyRedactionMode(std::string_view name, PrivacyRedactionMode& outMode) noexcept
{
    while (!name.empty() && (name.front() == ' ' || name.front() == '\t')) {
        name.remove_prefix(1);
    }
    while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) {
        name.remove_suffix(1);
    }
    auto eq = [](std::string_view a, std::string_view b) noexcept -> bool {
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
    if (eq(name, "blackout") || eq(name, "black")) {
        outMode = PrivacyRedactionMode::Blackout;
        return true;
    }
    if (eq(name, "omit") || eq(name, "hide")) {
        outMode = PrivacyRedactionMode::Omit;
        return true;
    }
    if (eq(name, "blur")) {
        outMode = PrivacyRedactionMode::Blur;
        return true;
    }
    return false;
}

bool Compositor::setViewPrivate(ViewId viewId, bool isPrivate)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (vh->privateInCapture == isPrivate) {
        return true;
    }
    vh->privateInCapture = isPrivate;
    m_extImageCopyCapture.onScreencastPolicyChanged();
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

bool Compositor::isViewPrivate(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    return vh && vh->privateInCapture;
}

bool Compositor::setTagPrivate(std::string_view tag, bool isPrivate)
{
    const std::string norm = normalizeTagName(tag);
    if (norm.empty()) {
        return false;
    }
    std::optional<std::uint8_t> bit = findTagBit(norm);
    if (!bit.has_value()) {
        if (!isPrivate) {
            return true;
        }
        bit = internTagBit(norm);
        if (!bit.has_value()) {
            return false;
        }
    }
    const std::uint64_t mask = (std::uint64_t{1} << *bit);
    const std::uint64_t next = isPrivate ? (m_privateTagMask | mask) : (m_privateTagMask & ~mask);
    if (next == m_privateTagMask) {
        return true;
    }
    m_privateTagMask = next;
    m_extImageCopyCapture.onScreencastPolicyChanged();
    notifyStateChanged(StatePart::WorkspaceSettings);
    if (m_placementObserver.onWorkspacesUpdated) {
        m_placementObserver.onWorkspacesUpdated(m_placementObserver.userData);
    }
    return true;
}

bool Compositor::isTagPrivate(std::string_view tag) const noexcept
{
    const std::string norm = normalizeTagName(tag);
    if (norm.empty()) {
        return false;
    }
    const auto bit = findTagBit(norm);
    return bit.has_value() && ((m_privateTagMask & (std::uint64_t{1} << *bit)) != 0);
}

std::vector<std::string> Compositor::privateTags() const
{
    std::vector<std::string> out;
    for (std::size_t i = 0; i < m_tagRegistry.size(); ++i) {
        if ((m_privateTagMask & (std::uint64_t{1} << i)) != 0) {
            out.push_back(m_tagRegistry[i]);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

void Compositor::setPrivacyRedactionMode(PrivacyRedactionMode mode)
{
    if (m_privacyRedactionMode == mode) {
        return;
    }
    m_privacyRedactionMode = mode;
    m_extImageCopyCapture.onScreencastPolicyChanged();
    notifyStateChanged(StatePart::WorkspaceSettings);
}

bool Compositor::hasBlockedTabSwitch() const noexcept
{
    for (const TabSwitchState& ts : m_tabSwitches) {
        if (ts.active && (ts.blockedFromScreencast || isViewBlockedFromScreencast(ts.outgoingView))) {
            return true;
        }
    }
    return false;
}

bool Compositor::hasAnyScreencastPrivacyTargets() const noexcept
{
    if (!m_screencastBlockAppIds.empty() || m_privateTagMask != 0) {
        return true;
    }
    for (const ViewId vid : m_views.ids()) {
        if (const ViewHot* const vh = m_views.hot(vid); vh && vh->mapped && vh->privateInCapture) {
            return true;
        }
    }
    for (const GhostId gid : m_ghosts.ids()) {
        if (const GhostHot* const gh = m_ghosts.hot(gid); gh && gh->active && gh->blockedFromScreencast) {
            return true;
        }
    }
    if (hasBlockedTabSwitch()) {
        return true;
    }
    return false;
}

bool Compositor::isViewBlockedFromScreencast(ViewId viewId) const noexcept
{
    if (!viewId.isValid()) {
        return false;
    }
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (vh->privateInCapture || ((vh->tagMask & m_privateTagMask) != 0)) {
        return true;
    }
    if (m_screencastBlockAppIds.empty()) {
        return false;
    }
    const ViewCold* const vc = m_views.cold(viewId);
    if (!vc || vc->appId.empty()) {
        return false;
    }
    auto toLowerAscii = [](char ch) noexcept -> char {
        return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
    };
    for (const std::string& pat : m_screencastBlockAppIds) {
        if (pat.empty() || vc->appId.size() < pat.size()) {
            continue;
        }
        for (std::size_t i = 0; i + pat.size() <= vc->appId.size(); ++i) {
            bool match = true;
            for (std::size_t j = 0; j < pat.size(); ++j) {
                if (toLowerAscii(vc->appId[i + j]) != toLowerAscii(pat[j])) {
                    match = false;
                    break;
                }
            }
            if (match) {
                return true;
            }
        }
    }
    return false;
}

bool Compositor::isDrawEntryBlockedFromScreencast(ViewId viewId, SurfaceId surfaceId, GhostId ghostId) const noexcept
{
    if (viewId.isValid() && isViewBlockedFromScreencast(viewId)) {
        return true;
    }
    if (ghostId.isValid()) {
        if (const GhostHot* const gh = m_ghosts.hot(ghostId); gh
            && (gh->blockedFromScreencast
                || (gh->sourceView.isValid() && isViewBlockedFromScreencast(gh->sourceView)))) {
            return true;
        }
    }
    if (!surfaceId.isValid()) {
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
    const SurfaceHot* const sh = m_surfaces.hot(rootSurf);
    if (!sh) {
        return false;
    }
    if (sh->xwaylandView.isValid() && isViewBlockedFromScreencast(sh->xwaylandView)) {
        return true;
    }
    if (sh->xdgSurface.isValid()) {
        XdgSurfaceId ancXdg = sh->xdgSurface;
        for (int depth = 0; depth < 8 && ancXdg.isValid(); ++depth) {
            const XdgSurfaceHot* const xsh = m_xdgSurfaces.hot(ancXdg);
            if (!xsh) {
                break;
            }
            if (xsh->toplevel.isValid()) {
                if (const XdgToplevelHot* const tl = m_xdgToplevels.hot(xsh->toplevel)) {
                    return isViewBlockedFromScreencast(tl->view);
                }
                break;
            }
            if (xsh->popup.isValid()) {
                if (const XdgPopupHot* const ph = m_xdgPopups.hot(xsh->popup)) {
                    ancXdg = ph->parentXdgSurface;
                    continue;
                }
            }
            break;
        }
    }
    if (const ViewId resolvedView = viewIdFromSurface(rootSurf); resolvedView.isValid()) {
        return isViewBlockedFromScreencast(resolvedView);
    }
    return false;
}

void Compositor::setRenderCompatibilityConfig(const RenderCompatibilityConfig& config)
{
    if (m_renderCompat == config) {
        return;
    }
    if (m_renderCompat.explicitSync && !config.explicitSync) {
        m_display.keepExplicitSyncOfClients();
    }
    m_renderCompat = config;
    damageAllOutputs();
}

void Compositor::resetGestureAndEdgeState() noexcept
{
    m_swipeGestureActive = false;
    m_swipeFired = false;
    m_swipeConsumedByPlacement = false;
    m_swipeOverviewInteractive = false;
    m_swipeOverviewStartOpen = false;
    m_swipeLockedAxis = 0;
    m_swipeDirection = GestureDirection::None;
    m_swipeFingers = 0;
    m_swipeBeginTimeMs = 0;
    m_swipeAccumX = 0.0;
    m_swipeAccumY = 0.0;
    m_swipeBufferedUpdates.clear();
    m_pinchGestureActive = false;
    m_pinchFired = false;
    m_pinchConsumedByPlacement = false;
    m_pinchOverviewInteractive = false;
    m_pinchOverviewStartOpen = false;
    m_pinchFingers = 0;
    m_pinchBeginTimeMs = 0;
    m_pinchScale = 1.0;
    m_pinchDirection = GestureDirection::None;
    m_pinchBufferedUpdates.clear();
    m_pendingHotCorner = HotCornerSlot::None;
    m_latchedHotCorner = HotCornerSlot::None;
    m_pendingHotCornerOutput = OutputId{};
    m_latchedHotCornerOutput = OutputId{};
    m_pendingHotCornerDeadlineNs = 0;
    m_pendingDndEdgeActive = false;
    m_dndEdgeLatched = false;
    m_pendingDndEdgeOutput = OutputId{};
    m_pendingDndEdgeDeadlineNs = 0;
}

void Compositor::clearPendingCornerAndEdgeDwell() noexcept
{
    m_pendingHotCorner = HotCornerSlot::None;
    m_pendingHotCornerOutput = OutputId{};
    m_pendingHotCornerDeadlineNs = 0;
    m_pendingDndEdgeActive = false;
    m_pendingDndEdgeOutput = OutputId{};
    m_pendingDndEdgeDeadlineNs = 0;
}

void Compositor::executeHotCornerAction(HotCornerAction action)
{
    switch (action) {
    case HotCornerAction::Overview:
        (void)executeBindAction("overview");
        break;
    case HotCornerAction::WorkspaceNext:
        (void)executeBindAction("workspace-next");
        break;
    case HotCornerAction::WorkspacePrev:
        (void)executeBindAction("workspace-prev");
        break;
    case HotCornerAction::Lock:
        (void)executeBindAction("lock");
        break;
    case HotCornerAction::Close:
        (void)executeBindAction("close");
        break;
    case HotCornerAction::None:
    default:
        break;
    }
}

void Compositor::updateHotCornersAndDndEdge(double globalX, double globalY, std::uint64_t nowNs)
{
    const GestureConfig& cfg = m_input.gestureConfig();
    OutputId outId;
    m_outputs.forEach([&](OutputId id, const OutputHot& oh, const OutputCold&) {
        if (outId.isValid() || !oh.enabled || oh.logicalGeometry.isEmpty()) {
            return;
        }
        const double ox0 = static_cast<double>(oh.logicalGeometry.x);
        const double oy0 = static_cast<double>(oh.logicalGeometry.y);
        const double ox1 = static_cast<double>(oh.logicalGeometry.right64());
        const double oy1 = static_cast<double>(oh.logicalGeometry.bottom64());
        if (globalX >= ox0 && globalX < ox1 && globalY >= oy0 && globalY < oy1) {
            outId = id;
        }
    });
    const OutputHot* const oh = outId.isValid() ? m_outputs.hot(outId) : nullptr;
    if (!oh || !oh->enabled || oh->logicalGeometry.isEmpty()) {
        m_pendingHotCorner = HotCornerSlot::None;
        m_latchedHotCorner = HotCornerSlot::None;
        m_pendingHotCornerOutput = OutputId{};
        m_latchedHotCornerOutput = OutputId{};
        m_pendingHotCornerDeadlineNs = 0;
        m_pendingDndEdgeActive = false;
        m_dndEdgeLatched = false;
        return;
    }

    const RectI& g = oh->logicalGeometry;
    auto hasAdjacentOutputOnVerticalEdge = [&](bool leftEdge) noexcept -> bool {
        bool adjacent = false;
        m_outputs.forEach([&](OutputId otherId, const OutputHot& ooh, const OutputCold&) {
            if (adjacent || otherId == outId || !ooh.enabled || ooh.logicalGeometry.isEmpty()) {
                return;
            }
            const RectI& og = ooh.logicalGeometry;
            const bool yOverlap = og.y < g.bottom64() && og.bottom64() > g.y;
            if (!yOverlap) {
                return;
            }
            if (leftEdge ? (og.right64() == g.x) : (og.x == g.right64())) {
                adjacent = true;
            }
        });
        return adjacent;
    };
    auto hasAdjacentOutputOnHorizontalEdge = [&](bool topEdge) noexcept -> bool {
        bool adjacent = false;
        m_outputs.forEach([&](OutputId otherId, const OutputHot& ooh, const OutputCold&) {
            if (adjacent || otherId == outId || !ooh.enabled || ooh.logicalGeometry.isEmpty()) {
                return;
            }
            const RectI& og = ooh.logicalGeometry;
            const bool xOverlap = og.x < g.right64() && og.right64() > g.x;
            if (!xOverlap) {
                return;
            }
            if (topEdge ? (og.bottom64() == g.y) : (og.y == g.bottom64())) {
                adjacent = true;
            }
        });
        return adjacent;
    };
    auto hasAdjacentOutputAtVerticalEdgeY = [&](bool leftEdge, std::int64_t yCoord) noexcept -> bool {
        bool adjacent = false;
        m_outputs.forEach([&](OutputId otherId, const OutputHot& ooh, const OutputCold&) {
            if (adjacent || otherId == outId || !ooh.enabled || ooh.logicalGeometry.isEmpty()) {
                return;
            }
            const RectI& og = ooh.logicalGeometry;
            if (og.y > yCoord || og.bottom64() <= yCoord) {
                return;
            }
            if (leftEdge ? (og.right64() == g.x) : (og.x == g.right64())) {
                adjacent = true;
            }
        });
        return adjacent;
    };
    auto hasAdjacentOutputAtHorizontalEdgeX = [&](bool topEdge, std::int64_t xCoord) noexcept -> bool {
        bool adjacent = false;
        m_outputs.forEach([&](OutputId otherId, const OutputHot& ooh, const OutputCold&) {
            if (adjacent || otherId == outId || !ooh.enabled || ooh.logicalGeometry.isEmpty()) {
                return;
            }
            const RectI& og = ooh.logicalGeometry;
            if (og.x > xCoord || og.right64() <= xCoord) {
                return;
            }
            if (topEdge ? (og.bottom64() == g.y) : (og.y == g.bottom64())) {
                adjacent = true;
            }
        });
        return adjacent;
    };

    if (m_wlDataDevice.isDragActive()) {
        m_pendingHotCorner = HotCornerSlot::None;
        m_latchedHotCorner = HotCornerSlot::None;
        m_pendingHotCornerOutput = OutputId{};
        m_latchedHotCornerOutput = OutputId{};
        m_pendingHotCornerDeadlineNs = 0;
        if (!cfg.dndEdgeWorkspaceSwitch || m_sessionLocked) {
            m_pendingDndEdgeActive = false;
            m_dndEdgeLatched = false;
            m_pendingDndEdgeOutput = OutputId{};
            return;
        }
        const double edgeMargin = static_cast<double>(cfg.hotCornerBarrierPx);
        const bool onLeft = globalX <= static_cast<double>(g.x) + edgeMargin && !hasAdjacentOutputOnVerticalEdge(true);
        const bool onRight =
            globalX >= static_cast<double>(g.right64()) - 1.0 - edgeMargin && !hasAdjacentOutputOnVerticalEdge(false);
        if (onLeft || onRight) {
            const WorkspaceDirection dir = onLeft ? WorkspaceDirection::Left : WorkspaceDirection::Right;
            if (!m_dndEdgeLatched
                && (!m_pendingDndEdgeActive || m_pendingDndEdgeDir != dir || m_pendingDndEdgeOutput != outId)) {
                m_pendingDndEdgeActive = true;
                m_pendingDndEdgeDir = dir;
                m_pendingDndEdgeOutput = outId;
                m_pendingDndEdgeDeadlineNs = nowNs + static_cast<std::uint64_t>(cfg.dndEdgeDelayMs) * 1'000'000ULL;
            }
        } else {
            m_pendingDndEdgeActive = false;
            m_dndEdgeLatched = false;
            m_pendingDndEdgeOutput = OutputId{};
            m_pendingDndEdgeDeadlineNs = 0;
        }
        return;
    }

    m_pendingDndEdgeActive = false;
    m_dndEdgeLatched = false;
    m_pendingDndEdgeOutput = OutputId{};
    m_pendingDndEdgeDeadlineNs = 0;

    if (m_sessionLocked || m_interactiveGrab.kind != InteractiveGrabKind::None || m_overviewDrag.active
        || m_pointerOverOverlay || m_wlSeat.isPointerLocked() || isShortcutsInhibitedEffective()
        || isWorkspaceCubeActive() || isWorkspaceOverview3DActive() || m_workspaceStream.overviewInteractive
        || (!m_workspaceStream.overviewActive && outputHasFullscreenView(outId))) {
        m_pendingHotCorner = HotCornerSlot::None;
        m_pendingHotCornerOutput = OutputId{};
        m_pendingHotCornerDeadlineNs = 0;
        return;
    }

    const double margin = static_cast<double>(cfg.hotCornerBarrierPx);
    const double exitMargin = margin + std::max<double>(16.0, margin * 2.0);
    const bool nearLeft = globalX <= static_cast<double>(g.x) + margin;
    const bool nearRight = globalX >= static_cast<double>(g.right64()) - 1.0 - margin;
    const bool nearTop = globalY <= static_cast<double>(g.y) + margin;
    const bool nearBottom = globalY >= static_cast<double>(g.bottom64()) - 1.0 - margin;

    const std::int64_t topY = g.y;
    const std::int64_t bottomY = g.bottom64() - 1;
    const std::int64_t leftX = g.x;
    const std::int64_t rightX = g.right64() - 1;

    HotCornerSlot corner = HotCornerSlot::None;
    HotCornerAction action = HotCornerAction::None;
    // Outer corners take precedence over outer screen edges when both match.
    // Interior corners shared with an adjacent output are never treated as hot corners.
    if (cfg.topLeft != HotCornerAction::None && nearLeft && nearTop && !hasAdjacentOutputAtVerticalEdgeY(true, topY)
        && !hasAdjacentOutputAtHorizontalEdgeX(true, leftX)) {
        corner = HotCornerSlot::TopLeft;
        action = cfg.topLeft;
    } else if (cfg.topRight != HotCornerAction::None && nearRight && nearTop
               && !hasAdjacentOutputAtVerticalEdgeY(false, topY) && !hasAdjacentOutputAtHorizontalEdgeX(true, rightX)) {
        corner = HotCornerSlot::TopRight;
        action = cfg.topRight;
    } else if (cfg.bottomLeft != HotCornerAction::None && nearLeft && nearBottom
               && !hasAdjacentOutputAtVerticalEdgeY(true, bottomY)
               && !hasAdjacentOutputAtHorizontalEdgeX(false, leftX)) {
        corner = HotCornerSlot::BottomLeft;
        action = cfg.bottomLeft;
    } else if (cfg.bottomRight != HotCornerAction::None && nearRight && nearBottom
               && !hasAdjacentOutputAtVerticalEdgeY(false, bottomY)
               && !hasAdjacentOutputAtHorizontalEdgeX(false, rightX)) {
        corner = HotCornerSlot::BottomRight;
        action = cfg.bottomRight;
    } else if (cfg.edgeTop != HotCornerAction::None && nearTop && !hasAdjacentOutputOnHorizontalEdge(true)) {
        corner = HotCornerSlot::EdgeTop;
        action = cfg.edgeTop;
    } else if (cfg.edgeBottom != HotCornerAction::None && nearBottom && !hasAdjacentOutputOnHorizontalEdge(false)) {
        corner = HotCornerSlot::EdgeBottom;
        action = cfg.edgeBottom;
    } else if (cfg.edgeLeft != HotCornerAction::None && nearLeft && !hasAdjacentOutputOnVerticalEdge(true)) {
        corner = HotCornerSlot::EdgeLeft;
        action = cfg.edgeLeft;
    } else if (cfg.edgeRight != HotCornerAction::None && nearRight && !hasAdjacentOutputOnVerticalEdge(false)) {
        corner = HotCornerSlot::EdgeRight;
        action = cfg.edgeRight;
    }

    auto insideHysteresisZone = [&](HotCornerSlot slot) noexcept -> bool {
        if (m_latchedHotCornerOutput != outId) {
            return false;
        }
        const bool inLeft = globalX <= static_cast<double>(g.x) + exitMargin;
        const bool inRight = globalX >= static_cast<double>(g.right64()) - 1.0 - exitMargin;
        const bool inTop = globalY <= static_cast<double>(g.y) + exitMargin;
        const bool inBottom = globalY >= static_cast<double>(g.bottom64()) - 1.0 - exitMargin;
        switch (slot) {
        case HotCornerSlot::TopLeft:
            return inLeft && inTop;
        case HotCornerSlot::TopRight:
            return inRight && inTop;
        case HotCornerSlot::BottomLeft:
            return inLeft && inBottom;
        case HotCornerSlot::BottomRight:
            return inRight && inBottom;
        case HotCornerSlot::EdgeTop:
            return inTop;
        case HotCornerSlot::EdgeBottom:
            return inBottom;
        case HotCornerSlot::EdgeLeft:
            return inLeft;
        case HotCornerSlot::EdgeRight:
            return inRight;
        case HotCornerSlot::None:
        default:
            return false;
        }
    };

    if (corner == HotCornerSlot::None || action == HotCornerAction::None) {
        m_pendingHotCorner = HotCornerSlot::None;
        m_pendingHotCornerOutput = OutputId{};
        m_pendingHotCornerDeadlineNs = 0;
        if (m_latchedHotCorner != HotCornerSlot::None && !insideHysteresisZone(m_latchedHotCorner)) {
            m_latchedHotCorner = HotCornerSlot::None;
            m_latchedHotCornerOutput = OutputId{};
        }
        return;
    }

    if (m_latchedHotCorner == corner && m_latchedHotCornerOutput == outId) {
        return;
    }
    if (cfg.hotCornerCooldownMs > 0 && m_hasLastHotCornerFire) {
        const std::uint64_t cooldownNs = static_cast<std::uint64_t>(cfg.hotCornerCooldownMs) * 1'000'000ULL;
        if (nowNs >= m_lastHotCornerFireNs && (nowNs - m_lastHotCornerFireNs) < cooldownNs) {
            return;
        }
    }
    if (cfg.hotCornerDelayMs == 0) {
        m_pendingHotCorner = HotCornerSlot::None;
        m_pendingHotCornerOutput = OutputId{};
        m_pendingHotCornerDeadlineNs = 0;
        m_latchedHotCorner = corner;
        m_latchedHotCornerOutput = outId;
        m_lastHotCornerFireNs = nowNs;
        m_hasLastHotCornerFire = true;
        executeHotCornerAction(action);
        return;
    }
    if (m_pendingHotCorner != corner || m_pendingHotCornerOutput != outId) {
        m_pendingHotCorner = corner;
        m_pendingHotCornerOutput = outId;
        m_pendingHotCornerDeadlineNs = nowNs + static_cast<std::uint64_t>(cfg.hotCornerDelayMs) * 1'000'000ULL;
    }
}

bool Compositor::isCursorEffectivelySoftwareForced(OutputId outputId) const noexcept
{
    if (m_accessibility.hasPostPass()) {
        return true;
    }
    if (m_input.cursorConfig().hardwarePolicy == HardwareCursorPolicy::ForceSoftware) {
        return true;
    }
    if (m_cursorShakeScale > 1.01f) {
        return true;
    }
    if (outputId.isValid() && isPointerForcingSoftwareCursor(outputId)) {
        return true;
    }
    return false;
}

std::string Compositor::effectiveCursorTheme() const
{
    return resolveEffectiveCursorTheme(m_input.cursorConfig().theme);
}

std::int32_t Compositor::effectiveCursorBaseSize() const noexcept
{
    if (!m_input.cursorConfig().sizeExplicit) {
        if (const char* envSize = std::getenv("XCURSOR_SIZE"); envSize && envSize[0] != '\0') {
            char* end = nullptr;
            const long parsed = std::strtol(envSize, &end, 10);
            if (end != envSize && *end == '\0' && parsed > 0) {
                return std::clamp<std::int32_t>(static_cast<std::int32_t>(parsed), 16, 96);
            }
        }
    }
    return std::clamp(m_input.cursorConfig().size, 16, 96);
}

double Compositor::outputScaleAtPointer() const noexcept
{
    const std::int32_t px = static_cast<std::int32_t>(std::lround(m_input.pointerX()));
    const std::int32_t py = static_cast<std::int32_t>(std::lround(m_input.pointerY()));
    double bestScale = 1.0;
    bool foundContaining = false;
    m_outputs.forEach([&](OutputId, const OutputHot& oh, const OutputCold&) {
        if (!oh.enabled || !oh.powerOn) {
            return;
        }
        const double sc = (std::isfinite(oh.fractionalScale) && oh.fractionalScale > 0.01) ? oh.fractionalScale : 1.0;
        if (oh.logicalGeometry.contains(px, py)) {
            bestScale = sc;
            foundContaining = true;
        } else if (!foundContaining && sc > bestScale) {
            bestScale = sc;
        }
    });
    return bestScale;
}

const CursorBitmap& Compositor::resolveCursorSprite(std::uint32_t shape, double outputScale) const
{
    const std::int32_t baseSize = effectiveCursorBaseSize();
    const double effScale = (std::isfinite(outputScale) && outputScale > 0.01) ? outputScale : 1.0;
    const std::int32_t targetSize = std::clamp<std::int32_t>(
        static_cast<std::int32_t>(std::lround(baseSize * effScale)), kMinCursorSize, kMaxCursorSize);
    return m_cursorThemeCache.resolveOrFallback(effectiveCursorTheme(), targetSize, normalizeCursorShape(shape));
}

void Compositor::resolveDefaultCursorMetrics(std::uint32_t shape, std::int32_t& outW, std::int32_t& outH,
                                             std::int32_t& outHotX, std::int32_t& outHotY,
                                             std::uint64_t& outSpriteSerial) noexcept
{
    const std::int32_t baseSize = effectiveCursorBaseSize();
    const double effScale = outputScaleAtPointer();
    const std::uint32_t effectiveShape = normalizeCursorShape(shape);
    try {
        const CursorBitmap& bmp = resolveCursorSprite(effectiveShape, effScale);
        if (bmp.isValid()) {
            double imgScale = 1.0;
            if (!bmp.fromXCursor) {
                imgScale = effScale;
            } else if (effScale > 1.001 && bmp.nominalSize > static_cast<std::uint32_t>(baseSize)) {
                imgScale = static_cast<double>(bmp.nominalSize) / static_cast<double>(baseSize);
            }
            outW = std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(bmp.width / imgScale)));
            outH = std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(bmp.height / imgScale)));
            outHotX =
                std::clamp<std::int32_t>(static_cast<std::int32_t>(std::lround(bmp.hotspotX / imgScale)), 0, outW);
            outHotY =
                std::clamp<std::int32_t>(static_cast<std::int32_t>(std::lround(bmp.hotspotY / imgScale)), 0, outH);
            outSpriteSerial = bmp.contentSerial;
            return;
        }
    } catch (...) {
    }
    outW = baseSize;
    outH = baseSize;
    outHotX = 0;
    outHotY = 0;
    outSpriteSerial = 0;
}

void Compositor::setFocusPolicy(FocusPolicy policy) noexcept
{
    m_input.setFocusPolicy(policy);
    if (policy == FocusPolicy::Click) {
        m_pendingFfmView = ViewId{};
        m_pendingFfmClearFocus = false;
        m_pendingFfmDeadlineNs = 0;
    }
}

void Compositor::setRaiseOnClick(bool enabled) noexcept
{
    m_input.setRaiseOnClick(enabled);
}

void Compositor::setRaiseOnFocus(bool enabled) noexcept
{
    m_input.setRaiseOnFocus(enabled);
}

namespace {

[[nodiscard]] bool containsPoint(const RectI& rect, double x, double y) noexcept
{
    return x >= static_cast<double>(rect.x) && y >= static_cast<double>(rect.y)
        && x < static_cast<double>(rect.right64()) && y < static_cast<double>(rect.bottom64());
}

} // namespace

SurfaceId Compositor::hitTestNodeReverse(NodeId nodeId, std::int64_t originX, std::int64_t originY, double globalX,
                                         double globalY, double screenX, double screenY, ViewId currentView,
                                         std::uint32_t depth, double& outLocalX, double& outLocalY, ViewId* outView,
                                         ViewId excludeView, HitPart part) const noexcept
{
    // The picture of a drag is below the pointer, and no part of it is a place for the drop.
    if (const SurfaceHot* const icon = m_surfaces.hot(m_wlDataDevice.dragIconSurface());
        icon && icon->containerNode == nodeId) {
        return {};
    }
    constexpr std::uint32_t MaxSceneDepth = 128;
    if (depth >= MaxSceneDepth) {
        return {};
    }
    const NodeHot* const nh = m_scene.hot(nodeId);
    if (!nh || !hasNodeFlag(nh->flags, NodeFlags::Enabled)) {
        return {};
    }
    if (hasNodeFlag(nh->flags, NodeFlags::InFrontOfLayer)) {
        if (part == HitPart::BehindFront) {
            return {};
        }
        part = HitPart::All;
    }
    const std::int64_t gx = originX + static_cast<std::int64_t>(nh->localGeometry.x);
    const std::int64_t gy = originY + static_cast<std::int64_t>(nh->localGeometry.y);
    const ViewId effectiveView = nh->view.isValid() ? nh->view : currentView;
    if (excludeView.isValid() && effectiveView == excludeView) {
        return {};
    }
    if (effectiveView.isValid()) {
        if (const ViewHot* const vh = m_views.hot(effectiveView); vh && vh->minimized) {
            return {};
        }
    }
    double testX = globalX;
    double testY = globalY;
    if (nh->kind == NodeKind::ViewRoot && nh->view.isValid() && nh->view != currentView
        && hasActiveViewTransformers(nh->view)) {
        // Apply view-wide transforms (Transform3D, Transform2D) at the ViewRoot for non-wobbly children.
        // Wobbly deforms the surfaces of the window in screen space and is inverted in full reverse z-order below.
        if (!inverseTransformViewPoint(nh->view, globalX, globalY, testX, testY, /*includeWobbly=*/false)) {
            if (activeWobblyForView(nh->view) == nullptr) {
                return {};
            }
            // The surfaces on the mesh have no transform. No point is in the other nodes.
            testX = std::numeric_limits<double>::quiet_NaN();
            testY = testX;
        }
    }
    if (!nh->crop.isEmpty() && !containsPoint(nh->crop, screenX, screenY)) {
        // Only the menus of the window show here.
        if (part == HitPart::BehindFront) {
            return {};
        }
        part = HitPart::Front;
    }
    if (hasNodeFlag(nh->flags, NodeFlags::ClipChildren)) {
        const RectI clip = Scene::childClipRect(*nh, gx, gy);
        const bool isOutside = testX < static_cast<double>(clip.x) || testY < static_cast<double>(clip.y)
            || testX >= static_cast<double>(clip.right64()) || testY >= static_cast<double>(clip.bottom64());
        // The mesh moves the clip too. Each surface of a wobbling window checks its clips below.
        if (isOutside && (!effectiveView.isValid() || activeWobblyForView(effectiveView) == nullptr)) {
            return {};
        }
    }

    // Walk children top-to-bottom (lastChild -> prevSibling).
    const auto hitChildren = [&](HitPart childPart) -> SurfaceId {
        for (NodeId child = nh->lastChild; child.isValid();) {
            const NodeHot* const ch = m_scene.hot(child);
            if (!ch) {
                break;
            }
            const NodeId prev = ch->prevSibling;
            const SurfaceId hit = hitTestNodeReverse(child, gx, gy, testX, testY, screenX, screenY, effectiveView,
                                                     depth + 1, outLocalX, outLocalY, outView, excludeView, childPart);
            if (hit.isValid()) {
                return hit;
            }
            child = prev;
        }
        return {};
    };
    if (nodeId == m_layerWindows && m_xdgPopups.size() > 0) {
        // The order of Scene::flatten(): the menus of all windows are in front of the windows, and those of the
        // desktop are between them.
        if (const SurfaceId hit = hitChildren(HitPart::Front); hit.isValid()) {
            return hit;
        }
        for (const NodeId desktop : {m_layerBottom, m_layerBackground}) {
            if (const SurfaceId hit =
                    hitTestNodeReverse(desktop, originX, originY, globalX, globalY, screenX, screenY, currentView,
                                       depth, outLocalX, outLocalY, outView, excludeView, HitPart::Front);
                hit.isValid()) {
                return hit;
            }
        }
        part = HitPart::BehindFront;
    } else if ((nodeId == m_layerBottom || nodeId == m_layerBackground) && part == HitPart::All) {
        part = HitPart::BehindFront;
    }
    if (const SurfaceId hit = hitChildren(part); hit.isValid()) {
        return hit;
    }

    if (part == HitPart::Front) {
        return {};
    }
    if (nh->kind == NodeKind::Surface && nh->surface.isValid()) {
        const SurfaceHot* const sh = m_surfaces.hot(nh->surface);
        const SurfaceCold* const sc = m_surfaces.cold(nh->surface);
        if (sh && sc && sh->committed.mapped && sh->role != SurfaceRole::Cursor && sh->role != SurfaceRole::DragIcon) {
            double surfX = testX;
            double surfY = testY;
            if (effectiveView.isValid() && isOnWobblyMesh(effectiveView, nodeId, screenX, screenY)) {
                // The mesh starts from the untransformed screen coordinates.
                if (!inverseTransformSurfacePoint(effectiveView, nodeId, screenX, screenY, surfX, surfY)) {
                    return {};
                }
            }
            if (effectiveView.isValid() && activeWobblyForView(effectiveView) != nullptr
                && !isInClips(nodeId, surfX, surfY)) {
                return {};
            }
            const double lx = surfX - static_cast<double>(gx);
            const double ly = surfY - static_cast<double>(gy);
            if (lx >= 0.0 && ly >= 0.0 && lx < static_cast<double>(nh->localGeometry.width)
                && ly < static_cast<double>(nh->localGeometry.height)) {
                bool inInput = true;
                if (sh->committed.hasInputRegion) {
                    const double inputScale =
                        (sh->role == SurfaceRole::XwaylandSurface && sh->committed.xwaylandScale > 1.0001)
                        ? sh->committed.xwaylandScale
                        : 1.0;
                    const std::int32_t ix = static_cast<std::int32_t>(std::floor(lx * inputScale));
                    const std::int32_t iy = static_cast<std::int32_t>(std::floor(ly * inputScale));
                    inInput = false;
                    for (const RectI& r : sc->committedRegions.inputRegion.rects()) {
                        if (r.contains(ix, iy)) {
                            inInput = true;
                            break;
                        }
                    }
                }
                if (inInput) {
                    outLocalX = lx;
                    outLocalY = ly;
                    if (outView) {
                        *outView = effectiveView;
                    }
                    return nh->surface;
                }
            }
        }
    }
    return {};
}

SurfaceId Compositor::surfaceAt(double globalX, double globalY, double& outLocalX, double& outLocalY, ViewId* outView,
                                ViewId excludeView) const noexcept
{
    outLocalX = 0.0;
    outLocalY = 0.0;
    if (outView) {
        *outView = ViewId{};
    }
    return hitTestNodeReverse(m_scene.root(), 0, 0, globalX, globalY, globalX, globalY, ViewId{}, 0, outLocalX,
                              outLocalY, outView, excludeView);
}

SurfaceId Compositor::topOrOverlayLayerSurfaceAt(double globalX, double globalY, double& outLocalX,
                                                 double& outLocalY) const noexcept
{
    outLocalX = 0.0;
    outLocalY = 0.0;
    if (m_sessionLocked || !std::isfinite(globalX) || !std::isfinite(globalY)) {
        return {};
    }
    auto hitTestLayer = [&](NodeId layerNode) noexcept -> SurfaceId {
        const NodeHot* const lh = m_scene.hot(layerNode);
        if (!lh || !hasNodeFlag(lh->flags, NodeFlags::Enabled)) {
            return {};
        }
        const std::int64_t ox = lh->localGeometry.x;
        const std::int64_t oy = lh->localGeometry.y;
        for (NodeId child = lh->lastChild; child.isValid();) {
            const NodeHot* const ch = m_scene.hot(child);
            if (!ch) {
                break;
            }
            const NodeId prev = ch->prevSibling;
            SurfaceId childSurf = ch->surface;
            if (!childSurf.isValid()) {
                for (NodeId gc = ch->firstChild; gc.isValid();) {
                    const NodeHot* const gch = m_scene.hot(gc);
                    if (!gch) {
                        break;
                    }
                    if (gch->kind == NodeKind::Surface && gch->surface.isValid()) {
                        childSurf = gch->surface;
                        break;
                    }
                    gc = gch->nextSibling;
                }
            }
            bool isBackdrop = false;
            bool hideInOverview = false;
            const bool isLayerSurf =
                childSurf.isValid() && resolveLayerOverviewRule(childSurf, isBackdrop, hideInOverview);
            if ((!childSurf.isValid() || isLayerSurf) && !isBackdrop && !hideInOverview) {
                double lx = 0.0;
                double ly = 0.0;
                const SurfaceId hit = hitTestNodeReverse(child, ox, oy, globalX, globalY, globalX, globalY, ViewId{}, 0,
                                                         lx, ly, nullptr, ViewId{});
                if (hit.isValid()) {
                    bool hitBackdrop = false;
                    bool hitHide = false;
                    if (resolveLayerOverviewRule(hit, hitBackdrop, hitHide) && !hitBackdrop && !hitHide) {
                        outLocalX = lx;
                        outLocalY = ly;
                        return hit;
                    }
                }
            }
            child = prev;
        }
        return {};
    };
    if (const SurfaceId ovHit = hitTestLayer(m_layerOverlay); ovHit.isValid()) {
        return ovHit;
    }
    return hitTestLayer(m_layerTop);
}

void Compositor::focusTopmostMappedView(ViewId heir)
{
    // The compositor chooses here, also when the user closed a window.
    const UserAct userActs(*this, false);
    if (isViewVisibleOnActiveWorkspace(heir)) {
        raiseView(heir);
        focusView(heir);
        return;
    }
    // The window that came to the front last, and not one that only stays above.
    for (auto it = m_raiseOrder.rbegin(); it != m_raiseOrder.rend(); ++it) {
        if (isViewVisibleOnActiveWorkspace(*it)) {
            focusView(*it);
            return;
        }
    }
    focusView(ViewId{});
}

void Compositor::sendToplevelActivation(XdgToplevelId toplevelId, bool activated)
{
    XdgToplevelHot* const tl = m_xdgToplevels.hot(toplevelId);
    if (!tl || tl->activated == activated) {
        return;
    }
    tl->activated = activated;
    const XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(tl->xdgSurface);
    const ViewHot* const vh = m_views.hot(tl->view);
    if (!xdg || !xdg->configured || !vh || !vh->mapped) {
        return;
    }
    if (const LayoutTransactionEntry* const entry = m_layoutTransactions.entryFor(tl->view);
        entry && !entry->targetGeometry.isEmpty()) {
        (void)m_xdgShell.sendToplevelConfigure(toplevelId, entry->targetGeometry.width, entry->targetGeometry.height);
        return;
    }
    // Only the activated state changes. vh->geometry follows the committed size, which is the old
    // size while a resize (for example to fullscreen) is pending, so it must not go into this configure.
    (void)m_xdgShell.sendToplevelStateConfigure(toplevelId);
}

void Compositor::sendViewActivation(ViewId viewId, bool activated)
{
    const ViewHot* const vh = m_views.hot(viewId);
    // The unlock tells the windows. Only a window that is no longer mapped loses the state now, or it would have the
    // state when it maps again.
    if (m_sessionLocked && (activated || (vh && vh->mapped))) {
        return;
    }
    if (activated) {
        m_activatedView = viewId;
    } else if (m_activatedView == viewId) {
        m_activatedView = {};
    }
    if (!vh) {
        return;
    }
    if (vh->toplevel.isValid()) {
        sendToplevelActivation(vh->toplevel, activated);
    } else if (vh->isXwayland && m_xwaylandHooks.onViewActivated) {
        m_xwaylandHooks.onViewActivated(m_xwaylandHooks.userData, viewId, activated);
    }
}

void Compositor::saveKeyboardLayoutOf(ViewId viewId)
{
    // The layout that the user selects on the lock screen belongs to no window.
    if (ViewHot* const vh = m_views.hot(viewId); vh && !m_sessionLocked && m_input.keyboardConfig().perWindowLayout) {
        vh->xkbLayoutGroup = m_input.keymap().wireState().group;
    }
}

void Compositor::useKeyboardLayoutOf(ViewId viewId)
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || m_sessionLocked || !m_input.keyboardConfig().perWindowLayout || m_input.keymap().layoutCount() <= 1
        || !m_input.keymap().setActiveGroup(vh->xkbLayoutGroup)) {
        return;
    }
    const XkbModifierWireState mods = m_input.keymap().wireState();
    if (!m_textInputMethod.forwardModifiersToGrab(mods)) {
        m_wlSeat.sendModifiers(mods);
    }
}

void Compositor::warpPointerToView(ViewId viewId)
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (vh && !m_inPointerFocusUpdate && m_input.focusConfig().warpMouseToFocus && !m_sessionLocked
        && m_interactiveGrab.kind == InteractiveGrabKind::None && !m_wlSeat.isPointerLocked()
        && !m_wlDataDevice.isDragActive() && !vh->geometry.isEmpty()) {
        const auto curPx = static_cast<std::int32_t>(std::lround(m_input.pointerX()));
        const auto curPy = static_cast<std::int32_t>(std::lround(m_input.pointerY()));
        const RectI frameGeom = viewFrameGeometry(viewId);
        const RectI crop = viewCrop(viewId);
        const RectI shown = crop.isEmpty() ? vh->geometry : vh->geometry.intersected(crop);
        const auto isOnView = [&] {
            const double x = m_input.pointerX();
            const double y = m_input.pointerY();
            if ((vh->geometry.contains(curPx, curPy) || frameGeom.contains(curPx, curPy))
                && isViewShownAt(viewId, x, y)) {
                return true;
            }
            // A menu has no crop.
            double localX = 0.0;
            double localY = 0.0;
            ViewId under;
            return !crop.isEmpty() && surfaceAt(x, y, localX, localY, &under).isValid() && under == viewId;
        };
        if (!isOnView()) {
            const RectI& target = shown.isEmpty() ? vh->geometry : shown;
            double cx = static_cast<double>(target.x) + static_cast<double>(target.width) * 0.5;
            double cy = static_cast<double>(target.y) + static_cast<double>(target.height) * 0.5;
            if (shown.isEmpty()) {
                // The strip scrolls the column in after this, so the pointer goes to the screen of the strip.
                cx = std::clamp(cx, static_cast<double>(crop.x), static_cast<double>(crop.right() - 1));
                cy = std::clamp(cy, static_cast<double>(crop.y), static_cast<double>(crop.bottom() - 1));
            }
            clampPointerToOutputs(cx, cy);
            putPointerAt(cx, cy);
            syncSoftwareCursorPosition();
            m_inPointerFocusUpdate = true;
            double lx = 0.0;
            double ly = 0.0;
            const SurfaceId warpSurf = surfaceAt(cx, cy, lx, ly);
            if (warpSurf != m_input.pointerFocus()) {
                m_wlPointerGestures.onPointerFocusChanged(warpSurf, 0);
                m_wlSeat.setPointerFocus(warpSurf, lx, ly);
                m_wlSeat.sendPointerFrame();
            }
            m_inPointerFocusUpdate = false;
            syncBackendHardwareCursor();
        }
    }
}

bool Compositor::showAndFocusView(ViewId viewId)
{
    // Each step can tell observers, which can close the window.
    const auto mappedView = [this, viewId]() {
        const ViewHot* const vh = m_views.hot(viewId);
        return vh && vh->mapped ? vh : nullptr;
    };
    const ViewHot* vh = mappedView();
    if (vh && vh->minimized) {
        (void)setViewMinimized(viewId, false);
        vh = mappedView();
    }
    if (vh && vh->tabGroup.isValid()) {
        if (const TabGroupHot* const group = m_tabGroups.hot(vh->tabGroup); group && group->activeView != viewId) {
            (void)activateTabInGroup(vh->tabGroup, viewId);
            vh = mappedView();
        }
    }
    if (vh && vh->workspace.isValid() && !isViewVisibleOnActiveWorkspace(viewId)) {
        (void)activateWorkspace(vh->workspace, vh->output);
        vh = mappedView();
    }
    if (!vh) {
        return false;
    }
    raiseView(viewId);
    focusView(viewId);
    return true;
}

ViewId Compositor::focusTargetOf(ViewId viewId) const
{
    return isViewVisibleOnActiveWorkspace(viewId) ? lastModalDialogOf(viewId) : viewId;
}

ViewId Compositor::lastModalDialogOf(ViewId viewId) const
{
    ViewId target = viewId;
    for (int depth = 0; depth < MaxParentDepth; ++depth) {
        // The dialog that came to the front last, when the window has more than one.
        const auto dialog = std::find_if(m_raiseOrder.crbegin(), m_raiseOrder.crend(), [this, target](ViewId id) {
            return isModalView(id) && parentViewOf(id) == target && canTakeFocus(id);
        });
        if (dialog == m_raiseOrder.crend()) {
            break;
        }
        // An X11 client can make a ring of parents.
        if (*dialog == viewId) {
            return viewId;
        }
        target = *dialog;
    }
    return target;
}

bool Compositor::canKeepFocus(ViewId viewId) const
{
    return canTakeFocus(viewId) && focusTargetOf(viewId) == viewId;
}

bool Compositor::isModalView(ViewId viewId) const
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (vh->isXwayland) {
        return m_views.cold(viewId)->xwaylandIsModal;
    }
    const XdgToplevelHot* const tl = m_xdgToplevels.hot(vh->toplevel);
    return tl && tl->isModal;
}

ViewId Compositor::windowBlockedBy(ViewId viewId) const
{
    return isModalView(viewId) ? parentViewOf(viewId) : ViewId{};
}

ViewId Compositor::focusHeirOf(ViewId closing) const
{
    const ViewHot* const vh = m_views.hot(closing);
    const XdgToplevelHot* const tl = vh ? m_xdgToplevels.hot(vh->toplevel) : nullptr;
    return tl && tl->wasModal ? parentViewOf(closing) : windowBlockedBy(closing);
}

bool Compositor::isBlockedByActiveView(ViewId viewId) const
{
    ViewId window = windowBlockedBy(activeView());
    for (int depth = 0; window.isValid() && depth < MaxParentDepth; ++depth) {
        if (window == viewId) {
            return true;
        }
        window = windowBlockedBy(window);
    }
    return false;
}

void Compositor::answerBlockedWindows()
{
    ViewId window = windowBlockedBy(activeView());
    for (int depth = 0; window.isValid() && depth < MaxParentDepth; ++depth) {
        (void)setViewUrgent(window, false);
        window = windowBlockedBy(window);
    }
}

void Compositor::focusView(ViewId viewId)
{
    // The client ignores the input of a window with a modal dialog.
    viewId = focusTargetOf(viewId);
    // During a session lock, this records the active view. The keyboard stays with the lock surface that has it, and
    // setSessionLocked() gives the view the rest.
    const bool suppressWaylandKb =
        m_sessionLocked || exclusiveLayerKeyboardTarget().isValid() || hasExclusiveOverlayKeyboard();
    const ViewId prevView = m_input.activeView();
    if (prevView == viewId) {
        if (viewId.isValid()) {
            if (const ViewHot* vh = m_views.hot(viewId); vh && isViewVisibleOnActiveWorkspace(viewId)) {
                if (m_userActs) {
                    coverNewViews(viewId);
                    restackViews();
                }
                if (!suppressWaylandKb) {
                    m_wlSeat.setKeyboardFocus(vh->surface);
                }
            } else {
                m_input.setActiveView(ViewId{});
                restackViews();
                if (!suppressWaylandKb) {
                    m_wlSeat.setKeyboardFocus(SurfaceId{});
                }
            }
        } else if (!suppressWaylandKb) {
            m_wlSeat.setKeyboardFocus(SurfaceId{});
        }
        return;
    }

    m_pendingFfmView = ViewId{};
    m_pendingFfmClearFocus = false;
    m_pendingFfmDeadlineNs = 0;

    m_input.setActiveView(ViewId{});

    saveKeyboardLayoutOf(prevView);
    sendViewActivation(prevView, false);
    if (ViewHot* prevVh = m_views.hot(prevView)) {
        if (m_effectsConfig.animationsEnabled && effectiveFocusFadeMs() > 0) {
            prevVh->focusFadeStart = prevVh->focusFade;
            prevVh->focusFadeTarget = 0.0f;
            prevVh->focusFadeStartNs = currentMonotonicNs();
            prevVh->focusFadeActive = (prevVh->focusFade > 0.001f);
        } else {
            prevVh->focusFade = 0.0f;
            prevVh->focusFadeTarget = 0.0f;
            prevVh->focusFadeActive = false;
        }
        ++prevVh->titlebarCacheRevision;
        syncViewDecorations(prevView);
        syncViewInactiveDim(prevView);
        m_foreignToplevel.onViewUpdated(prevView);
    }

    if (!viewId.isValid()) {
        m_input.setActiveView(ViewId{});
        restackViews();
        if (!suppressWaylandKb) {
            m_wlSeat.setKeyboardFocus(SurfaceId{});
        }
        if (m_placementObserver.onViewFocusChanged) {
            m_placementObserver.onViewFocusChanged(m_placementObserver.userData, ViewId{});
        }
        if (m_scriptingObserver.onViewFocusChanged && !m_shuttingDown) {
            m_scriptingObserver.onViewFocusChanged(m_scriptingObserver.userData, ViewId{});
        }
        return;
    }

    ViewHot* const nextVh = m_views.hot(viewId);
    if (!nextVh || !isViewVisibleOnActiveWorkspace(viewId)) {
        m_input.setActiveView(ViewId{});
        restackViews();
        if (!suppressWaylandKb) {
            m_wlSeat.setKeyboardFocus(SurfaceId{});
        }
        if (m_placementObserver.onViewFocusChanged) {
            m_placementObserver.onViewFocusChanged(m_placementObserver.userData, ViewId{});
        }
        if (m_scriptingObserver.onViewFocusChanged && !m_shuttingDown) {
            m_scriptingObserver.onViewFocusChanged(m_scriptingObserver.userData, ViewId{});
        }
        return;
    }

    const bool wasUrgent = nextVh->urgent;
    nextVh->urgent = false;
    nextVh->mappedWithoutFocusNs = 0;
    if (wasUrgent && nextVh->tabGroup.isValid()) {
        if (TabGroupHot* const tgh = m_tabGroups.hot(nextVh->tabGroup)) {
            ++tgh->indicatorCacheRevision;
        }
    }
    m_input.setActiveView(viewId);
    if (m_userActs) {
        coverNewViews(viewId);
    }
    restackViews();
    std::erase_if(m_focusHistory, [this, viewId](ViewId id) {
        return id == viewId || !m_views.alive(id);
    });
    m_focusHistory.insert(m_focusHistory.begin(), viewId);
    if (m_effectsConfig.animationsEnabled && effectiveFocusFadeMs() > 0) {
        nextVh->focusFadeStart = nextVh->focusFade;
        nextVh->focusFadeTarget = 1.0f;
        nextVh->focusFadeStartNs = currentMonotonicNs();
        nextVh->focusFadeActive = (nextVh->focusFade < 0.999f);
    } else {
        nextVh->focusFade = 1.0f;
        nextVh->focusFadeTarget = 1.0f;
        nextVh->focusFadeActive = false;
    }
    ++nextVh->titlebarCacheRevision;
    sendViewActivation(viewId, true);
    syncViewDecorations(viewId);
    syncViewInactiveDim(viewId);
    if (!suppressWaylandKb) {
        m_wlSeat.setKeyboardFocus(nextVh->surface);
    }
    useKeyboardLayoutOf(viewId);
    warpPointerToView(viewId);
    m_foreignToplevel.onViewUpdated(viewId);
    if (m_placementObserver.onViewFocusChanged) {
        m_placementObserver.onViewFocusChanged(m_placementObserver.userData, viewId);
    }
    if (m_views.alive(viewId) && m_focusAnimationEnabled && m_effectsConfig.animationsEnabled && !m_shuttingDown) {
        startViewFocusAnimation(viewId);
    }
    if (m_scriptingObserver.onViewFocusChanged && !m_shuttingDown) {
        m_scriptingObserver.onViewFocusChanged(m_scriptingObserver.userData, viewId);
    }
    if (wasUrgent && m_views.alive(viewId) && m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    answerBlockedWindows();
}

void Compositor::moveActiveViewToAdjacentWorkspace(WorkspaceDirection direction)
{
    const ViewId view = activeView();
    const ViewHot* const vh = m_views.hot(view);
    if (!vh) {
        return;
    }
    const OutputId output = vh->output;
    const WorkspaceId target = workspaceInDirection(activeWorkspaceForOutput(output), direction, false);
    if (target.isValid() && moveViewToWorkspace(view, target) && activateWorkspace(target, output)) {
        raiseView(view);
        focusView(view);
    }
}

bool Compositor::canTakeFocus(ViewId viewId) const
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->mapped || vh->minimized || vh->geometry.isEmpty() || !isViewVisibleOnActiveWorkspace(viewId)) {
        return false;
    }
    if (vh->tabGroup.isValid()) {
        const TabGroupHot* const tgh = m_tabGroups.hot(vh->tabGroup);
        if (tgh && tgh->activeView.isValid() && tgh->activeView != viewId) {
            return false;
        }
    }
    return true;
}

int Compositor::focusOrderOf(ViewId viewId) const
{
    // The history can hold views that closed since the last change of the focus.
    int order = 0;
    for (const ViewId id : m_focusHistory) {
        if (id == viewId) {
            return order;
        }
        order += m_views.alive(id) ? 1 : 0;
    }
    return -1;
}

std::int32_t Compositor::viewProcessId(ViewId viewId) const
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return 0;
    }
    if (vh->isXwayland) {
        // The Wayland client of an X11 window is Xwayland.
        return m_views.cold(viewId)->xwaylandProcessId;
    }
    const SurfaceCold* const surface = m_surfaces.cold(vh->surface);
    pid_t pid = 0;
    if (surface && surface->resource) {
        wl_client_get_credentials(wl_resource_get_client(surface->resource), &pid, nullptr, nullptr);
    }
    return pid;
}

void Compositor::setXwaylandProcessId(ViewId viewId, std::int32_t processId)
{
    if (ViewCold* const vc = m_views.cold(viewId)) {
        vc->xwaylandProcessId = processId;
    }
}

ViewId Compositor::lastFocusedView(WorkspaceId workspace, OutputId output) const
{
    const auto it = std::ranges::find_if(m_focusHistory, [&](ViewId id) {
        const ViewHot* const vh = m_views.hot(id);
        return vh && vh->mapped && !vh->minimized && vh->output == output && (vh->workspace == workspace || vh->sticky);
    });
    return it == m_focusHistory.end() ? ViewId{} : *it;
}

bool Compositor::focusLastView()
{
    if (m_sessionLocked) {
        return false;
    }
    const bool fromLayer = layerGivesKeyboardBack();
    const auto it = std::find_if(m_focusHistory.cbegin(), m_focusHistory.cend(), [this, fromLayer](ViewId id) {
        return (fromLayer || id != activeView()) && canKeepFocus(id);
    });
    if (it == m_focusHistory.cend()) {
        return false;
    }
    const ViewId target = *it;
    raiseView(target);
    focusView(target);
    return true;
}

bool Compositor::focusDesktop()
{
    // The overview has the keyboard for itself.
    if (m_sessionLocked || m_workspaceStream.overviewActive) {
        return false;
    }
    if (desktopHasKeyboard()) {
        return focusLastView();
    }
    const OutputId output = activeOutput();
    if (fullscreenViewCoversOutput(output)) {
        return false;
    }
    // The order of hitTestNodeReverse(), so that a click gives the keyboard to the same surface.
    for (const NodeId layer : {m_layerBottom, m_layerBackground}) {
        const NodeHot* const root = m_scene.hot(layer);
        for (NodeId child = root ? root->lastChild : NodeId{}; child.isValid();
             child = m_scene.hot(child)->prevSibling) {
            for (const LayerSurfaceId id : m_layerSurfaces.ids()) {
                const LayerSurfaceHot* const lh = m_layerSurfaces.hot(id);
                const SurfaceHot* const sh = m_surfaces.hot(lh->surface);
                if (lh->output == output && sh && sh->containerNode == child && sh->committed.mapped
                    && focusLayerSurface(lh->surface)) {
                    return true;
                }
            }
        }
    }
    return false;
}

bool Compositor::canSwitchTo(ViewId viewId) const
{
    const ViewHot* const vh = m_views.hot(viewId);
    return vh && (vh->minimized ? isViewOfShownWorkspace(viewId) : canTakeFocus(viewId));
}

const WindowSwitch& Compositor::windowSwitch()
{
    WindowSwitch& run = m_windowSwitch;
    if (!run.active) {
        return run;
    }
    for (auto& [window, dialog] : run.standIns) {
        // The dialog closed or is minimized, so its window takes the place back, or the next dialog of the window does.
        const ViewId shown = lastModalDialogOf(window);
        if (shown == dialog || !canSwitchTo(shown)) {
            continue;
        }
        const ViewId before = std::exchange(dialog, shown);
        const auto place = std::ranges::find(run.views, before);
        if (place == run.views.end() || std::ranges::contains(run.views, shown)) {
            continue;
        }
        *place = shown;
        if (canSwitchTo(before)) {
            run.views.push_back(before);
        }
    }
    const auto before = static_cast<std::size_t>(std::count_if(
        run.views.cbegin(), run.views.cbegin() + static_cast<std::ptrdiff_t>(run.current), [this](ViewId id) {
            return canSwitchTo(id);
        }));
    std::erase_if(run.views, [this](ViewId id) {
        return !canSwitchTo(id);
    });
    // The window after a selected one that closes takes its place.
    run.current = run.views.empty() ? 0 : std::min(before, run.views.size() - 1);
    if (run.views.empty() || !m_outputs.alive(run.output)) {
        endWindowSwitch(false);
    }
    return run;
}

void Compositor::windowSwitchChanged()
{
    if (m_placementObserver.onWindowSwitchChanged) {
        m_placementObserver.onWindowSwitchChanged(m_placementObserver.userData);
    }
}

bool Compositor::stepWindowSwitch(int step, bool sameApp)
{
    if (m_sessionLocked || m_workspaceStream.overviewActive || m_interactiveGrab.kind != InteractiveGrabKind::None) {
        return false;
    }
    if (!windowSwitch().active) {
        WindowSwitch run;
        const auto appOf = [this](ViewId id) {
            const ViewCold* const cold = m_views.cold(id);
            return cold ? std::string_view(cold->appId) : std::string_view();
        };
        const auto add = [&](ViewId id) {
            if (!canSwitchTo(id) || (sameApp && appOf(id) != appOf(activeView()))) {
                return;
            }
            // A modal dialog takes the place of its window, as in KWin. The choice of the window gives it the focus.
            const ViewId shown = lastModalDialogOf(id);
            if (shown != id) {
                run.standIns.push_back({.window = id, .dialog = shown});
            }
            if (std::find(run.views.cbegin(), run.views.cend(), shown) == run.views.cend()) {
                run.views.push_back(shown);
            }
        };
        std::for_each(m_focusHistory.cbegin(), m_focusHistory.cend(), add);
        // The windows that never had the focus come last.
        std::for_each(m_stackingOrder.crbegin(), m_stackingOrder.crend(), add);
        if (run.views.empty()) {
            return false;
        }
        run.active = true;
        run.output = defaultWorkspaceOutput();
        run.heldMods = m_input.keymap().activeModifiers() & ~static_cast<std::uint32_t>(ModShift);
        m_windowSwitch = std::move(run);
        // The steps start at the active window. Without one, or from the desktop, the first step selects the last used
        // window.
        if (m_windowSwitch.views.front() != activeView() || desktopHasKeyboard()) {
            m_windowSwitch.current = step > 0 ? m_windowSwitch.views.size() - 1 : 0;
        }
    }
    const auto count = static_cast<std::ptrdiff_t>(m_windowSwitch.views.size());
    m_windowSwitch.current =
        static_cast<std::size_t>((static_cast<std::ptrdiff_t>(m_windowSwitch.current) + step % count + count) % count);
    if (m_windowSwitch.heldMods == ModNone) {
        endWindowSwitch(true);
    } else {
        windowSwitchChanged();
    }
    return true;
}

void Compositor::selectWindowSwitch(ViewId view)
{
    const std::vector<ViewId>& views = windowSwitch().views;
    if (const auto it = std::find(views.cbegin(), views.cend(), view); it != views.cend()) {
        m_windowSwitch.current = static_cast<std::size_t>(it - views.cbegin());
        windowSwitchChanged();
    }
}

void Compositor::endWindowSwitch(bool accept)
{
    if (accept) {
        // The selected window can be gone since the last step.
        (void)windowSwitch();
    }
    if (!m_windowSwitch.active) {
        return;
    }
    const WindowSwitch run = std::exchange(m_windowSwitch, WindowSwitch{});
    m_input.clearKeybindRepeat();
    windowSwitchChanged();
    // Before the change of the focus: with focus that follows the mouse, the chosen window must win.
    refreshPointerOverOverlay();
    const ViewId target = accept && run.current < run.views.size() ? run.views[run.current] : ViewId{};
    if (m_sessionLocked || !canSwitchTo(target)) {
        return;
    }
    if (m_views.hot(target)->minimized) {
        (void)setViewMinimized(target, false);
    }
    const UserAct userActs(*this);
    raiseView(target);
    focusView(target);
}

void Compositor::handleWindowSwitchKey(std::uint32_t evdevKeycode, std::uint32_t mods, std::uint64_t nowNs)
{
    constexpr std::uint32_t kEvdevEsc = 1;
    constexpr std::uint32_t kEvdevTab = 15;
    constexpr std::uint32_t kEvdevEnter = 28;
    constexpr std::uint32_t kEvdevKpEnter = 96;
    constexpr std::uint32_t kEvdevUp = 103;
    constexpr std::uint32_t kEvdevLeft = 105;
    constexpr std::uint32_t kEvdevRight = 106;
    constexpr std::uint32_t kEvdevDown = 108;
    m_input.clearKeybindRepeat();
    std::string action;
    switch (evdevKeycode) {
    case kEvdevEsc:
        endWindowSwitch(false);
        return;
    case kEvdevEnter:
    case kEvdevKpEnter:
        endWindowSwitch(true);
        return;
    case kEvdevTab:
    case kEvdevKeyAboveTab:
        action = (mods & ModShift) != 0 ? "switch-windows-prev" : "switch-windows";
        break;
    case kEvdevRight:
    case kEvdevDown:
        action = "switch-windows";
        break;
    case kEvdevLeft:
    case kEvdevUp:
        action = "switch-windows-prev";
        break;
    default:
        // The user can give the switch another key.
        action = m_input.boundKeyAction(evdevKeycode);
        if (!action.starts_with("switch-windows") && !action.starts_with("switch-app-windows")) {
            return;
        }
        break;
    }
    m_input.armKeybindRepeat(evdevKeycode, action, nowNs);
    (void)executeBindAction(action);
}

bool Compositor::focusAdjacentView(int step)
{
    if (m_sessionLocked) {
        return false;
    }
    std::vector<ViewId> order;
    for (const ViewId id : m_stackingOrder) {
        // A window with a modal dialog gives the focus to the dialog, which has its own step.
        if (canKeepFocus(id)) {
            order.push_back(id);
        }
    }
    std::sort(order.begin(), order.end(), [this](ViewId a, ViewId b) {
        return m_views.hot(a)->openSerial < m_views.hot(b)->openSerial;
    });
    const auto count = static_cast<std::ptrdiff_t>(order.size());
    const auto current = std::find(order.cbegin(), order.cend(), activeView());
    if (count == 0 || (count == 1 && current != order.cend() && !layerGivesKeyboardBack())) {
        return false;
    }
    // Without an active window, the first step gives the first or the last window.
    const std::ptrdiff_t from = current != order.cend() ? current - order.cbegin() : (step > 0 ? -1 : count);
    const ViewId target = order[static_cast<std::size_t>((from + step + count) % count)];
    raiseView(target);
    focusView(target);
    return true;
}

bool Compositor::focusViewInDirection(WorkspaceDirection direction)
{
    if (m_sessionLocked) {
        return false;
    }

    auto isCandidate = [this](ViewId vid) {
        return canKeepFocus(vid);
    };

    auto effectiveRect = [this](ViewId vid) -> RectI {
        const RectI frame = viewFrameGeometry(vid);
        if (!frame.isEmpty()) {
            return frame;
        }
        const ViewHot* const vh = m_views.hot(vid);
        return vh ? vh->geometry : RectI{};
    };

    const ViewId current = activeView();
    if (!current.isValid() || !isCandidate(current)) {
        for (auto it = m_raiseOrder.rbegin(); it != m_raiseOrder.rend(); ++it) {
            if (isCandidate(*it)) {
                const ViewId target = *it;
                raiseView(target);
                focusView(target);
                return true;
            }
        }
        return false;
    }

    const RectI curRect = effectiveRect(current);
    const double curCx = static_cast<double>(curRect.x) + static_cast<double>(curRect.width) * 0.5;
    const double curCy = static_cast<double>(curRect.y) + static_cast<double>(curRect.height) * 0.5;

    ViewId best;
    int bestTier = 2;
    double bestScore = std::numeric_limits<double>::infinity();

    for (const ViewId vid : m_stackingOrder) {
        if (vid == current || !isCandidate(vid)) {
            continue;
        }
        const RectI candRect = effectiveRect(vid);
        const double candCx = static_cast<double>(candRect.x) + static_cast<double>(candRect.width) * 0.5;
        const double candCy = static_cast<double>(candRect.y) + static_cast<double>(candRect.height) * 0.5;
        const double dx = candCx - curCx;
        const double dy = candCy - curCy;

        double primary = 0.0;
        double secondary = 0.0;
        std::int32_t orthoOverlap = 0;
        std::int32_t edgeGap = 0;

        switch (direction) {
        case WorkspaceDirection::Left:
            if (dx >= -1.0) {
                continue;
            }
            primary = -dx;
            secondary = std::abs(dy);
            orthoOverlap =
                std::min(curRect.y + curRect.height, candRect.y + candRect.height) - std::max(curRect.y, candRect.y);
            edgeGap = curRect.x - (candRect.x + candRect.width);
            break;
        case WorkspaceDirection::Right:
            if (dx <= 1.0) {
                continue;
            }
            primary = dx;
            secondary = std::abs(dy);
            orthoOverlap =
                std::min(curRect.y + curRect.height, candRect.y + candRect.height) - std::max(curRect.y, candRect.y);
            edgeGap = candRect.x - (curRect.x + curRect.width);
            break;
        case WorkspaceDirection::Up:
            if (dy >= -1.0) {
                continue;
            }
            primary = -dy;
            secondary = std::abs(dx);
            orthoOverlap =
                std::min(curRect.x + curRect.width, candRect.x + candRect.width) - std::max(curRect.x, candRect.x);
            edgeGap = curRect.y - (candRect.y + candRect.height);
            break;
        case WorkspaceDirection::Down:
            if (dy <= 1.0) {
                continue;
            }
            primary = dy;
            secondary = std::abs(dx);
            orthoOverlap =
                std::min(curRect.x + curRect.width, candRect.x + candRect.width) - std::max(curRect.x, candRect.x);
            edgeGap = candRect.y - (curRect.y + curRect.height);
            break;
        }

        const int tier = (orthoOverlap > 0) ? 0 : 1;
        const double clampedGap = static_cast<double>(std::max<std::int32_t>(0, edgeGap));
        const double score = clampedGap * 1000.0 + primary + secondary * 2.0;
        if (tier < bestTier || (tier == bestTier && score < bestScore)) {
            bestTier = tier;
            bestScore = score;
            best = vid;
        }
    }

    if (!best.isValid()) {
        if (!layerGivesKeyboardBack()) {
            return false;
        }
        best = current;
    }
    raiseView(best);
    focusView(best);
    return true;
}

bool Compositor::hasExclusiveOverlayKeyboard() const noexcept
{
    return !m_sessionLocked && m_overlayInputHooks.hasExclusiveKeyboard
        && m_overlayInputHooks.hasExclusiveKeyboard(m_overlayInputHooks.userData);
}

void Compositor::clearOverlayPointerFocus()
{
    const bool wasOver = m_pointerOverOverlay;
    m_pointerOverOverlay = false;
    if (wasOver && m_overlayInputHooks.onPointerLeave) {
        m_overlayInputHooks.onPointerLeave(m_overlayInputHooks.userData);
    }
}

bool Compositor::overlaysTakePointer() const noexcept
{
    return !m_sessionLocked && !m_workspaceStream.overviewInteractive && m_overlayInputHooks.onPointerMotion;
}

void Compositor::updatePointerAfterGrabOrUnlock(std::uint32_t timeMs, bool mayMoveFocus)
{
    if (isWorkspaceCubeActive() || isWorkspaceOverview3DActive()) {
        m_pointerOverOverlay = false;
        if (m_input.pointerFocus().isValid()) {
            m_wlSeat.setPointerFocus({}, 0.0, 0.0);
        }
        setCompositorCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
        return;
    }
    if (overlaysTakePointer()
        && m_overlayInputHooks.onPointerMotion(m_overlayInputHooks.userData, timeMs, m_input.pointerX(),
                                               m_input.pointerY())) {
        enterPointerOverOverlay(timeMs);
        if (m_input.pointerFocus().isValid()) {
            m_wlSeat.setPointerFocus({}, 0.0, 0.0);
        }
        setCompositorCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
        return;
    }
    m_pointerOverOverlay = false;
    updatePointerFocusAt(m_input.pointerX(), m_input.pointerY(), timeMs, /*sendMotion=*/false, mayMoveFocus);
}

void Compositor::updatePointerAfterOverview()
{
    m_focusWaitsForPointer = true;
    updatePointerAfterGrabOrUnlock(0, /*mayMoveFocus=*/false);
}

void Compositor::clampPointerToOutputs(double& globalX, double& globalY) const noexcept
{
    bool insideAny = false;
    bool haveBest = false;
    double bestDistSq = std::numeric_limits<double>::infinity();
    double bestX = globalX;
    double bestY = globalY;
    m_outputs.forEach([&](OutputId, const OutputHot& oh, const OutputCold&) {
        if (insideAny || !oh.enabled || oh.logicalGeometry.isEmpty()) {
            return;
        }
        const double ox0 = static_cast<double>(oh.logicalGeometry.x);
        const double oy0 = static_cast<double>(oh.logicalGeometry.y);
        const double ox1 = static_cast<double>(oh.logicalGeometry.right() - 1);
        const double oy1 = static_cast<double>(oh.logicalGeometry.bottom() - 1);
        const double cx = std::clamp(globalX, ox0, std::max(ox0, ox1));
        const double cy = std::clamp(globalY, oy0, std::max(oy0, oy1));
        const double dx = globalX - cx;
        const double dy = globalY - cy;
        const double distSq = dx * dx + dy * dy;
        if (distSq == 0.0) {
            insideAny = true;
            return;
        }
        if (!haveBest || distSq < bestDistSq) {
            haveBest = true;
            bestDistSq = distSq;
            bestX = cx;
            bestY = cy;
        }
    });
    if (!insideAny && haveBest) {
        globalX = bestX;
        globalY = bestY;
    }
}

namespace {

[[nodiscard]] std::uint32_t cursorShapeForDecorationPart(DecorationHitPart part) noexcept
{
    switch (part) {
    case DecorationHitPart::ResizeTop:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE;
    case DecorationHitPart::ResizeBottom:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_S_RESIZE;
    case DecorationHitPart::ResizeLeft:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_W_RESIZE;
    case DecorationHitPart::ResizeRight:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE;
    case DecorationHitPart::ResizeTopLeft:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NW_RESIZE;
    case DecorationHitPart::ResizeTopRight:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NE_RESIZE;
    case DecorationHitPart::ResizeBottomLeft:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SW_RESIZE;
    case DecorationHitPart::ResizeBottomRight:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE;
    case DecorationHitPart::ButtonClose:
    case DecorationHitPart::ButtonMaximize:
    case DecorationHitPart::ButtonMinimize:
    case DecorationHitPart::ButtonPin:
    case DecorationHitPart::ButtonShade:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER;
    case DecorationHitPart::TitleBar:
    case DecorationHitPart::None:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    }
    return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
}

[[nodiscard]] std::uint32_t cursorShapeForResizeEdges(std::uint32_t edges) noexcept
{
    const bool top = (edges & XDG_TOPLEVEL_RESIZE_EDGE_TOP) != 0;
    const bool bottom = (edges & XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM) != 0;
    const bool left = (edges & XDG_TOPLEVEL_RESIZE_EDGE_LEFT) != 0;
    const bool right = (edges & XDG_TOPLEVEL_RESIZE_EDGE_RIGHT) != 0;
    if (top && left) {
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NW_RESIZE;
    }
    if (top && right) {
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NE_RESIZE;
    }
    if (bottom && left) {
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SW_RESIZE;
    }
    if (bottom && right) {
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE;
    }
    if (top) {
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE;
    }
    if (bottom) {
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_S_RESIZE;
    }
    if (left) {
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_W_RESIZE;
    }
    if (right) {
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE;
    }
    return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
}

} // namespace

PointerCursorState Compositor::effectiveCursorState() const noexcept
{
    if (m_compositorCursorShape != 0) {
        PointerCursorState overrideCursor;
        overrideCursor.shape = m_compositorCursorShape;
        overrideCursor.hasSurface = false;
        overrideCursor.hidden = false;
        return overrideCursor;
    }
    return m_input.cursorState();
}

void Compositor::setCompositorCursorShape(std::uint32_t shape) noexcept
{
    if (m_compositorCursorShape == shape) {
        return;
    }
    m_compositorCursorShape = shape;
    notifyCursorChanged();
}

void Compositor::notifyCursorChanged(bool ensureVisible) noexcept
{
    const PointerCursorState cs = effectiveCursorState();
    const SurfaceHot* const cursorSh = (cs.hasSurface && cs.surface.isValid()) ? m_surfaces.hot(cs.surface) : nullptr;
    const bool hasMappedSurface = (cursorSh != nullptr && cursorSh->committed.mapped);
    const bool hiddenByClient = cs.hidden || (cs.hasSurface && !hasMappedSurface);
    const bool hiddenByPolicy = m_cursorHiddenByTyping || m_cursorHiddenByInactivity;

    SoftwareCursorState sw = m_cursor;
    if (hiddenByClient) {
        if (sw.visible || ensureVisible) {
            m_cursorHiddenByClient = true;
        }
        sw.visible = false;
    } else if (hiddenByPolicy) {
        m_cursorHiddenByClient = false;
        sw.visible = false;
    } else if (ensureVisible || m_cursorHiddenByClient || m_cursorWasVisibleBeforeAutoHide) {
        sw.visible = true;
        m_cursorHiddenByClient = false;
        m_cursorWasVisibleBeforeAutoHide = false;
    }
    sw.logicalX = static_cast<std::int32_t>(std::lround(m_input.pointerX()));
    sw.logicalY = static_cast<std::int32_t>(std::lround(m_input.pointerY()));
    if (hasMappedSurface) {
        sw.surface = cs.surface;
        sw.shape = 0;
        sw.spriteSerial = 0;
        sw.hotspotX = cs.hotspotX;
        sw.hotspotY = cs.hotspotY;
        sw.width = std::max<std::int32_t>(1, cursorSh->committed.surfaceWidth);
        sw.height = std::max<std::int32_t>(1, cursorSh->committed.surfaceHeight);
    } else {
        sw.surface = SurfaceId{};
        sw.shape = normalizeCursorShape(cs.shape);
        resolveDefaultCursorMetrics(sw.shape, sw.width, sw.height, sw.hotspotX, sw.hotspotY, sw.spriteSerial);
    }
    setSoftwareCursor(sw);
    m_extImageCopyCapture.onCursorUpdated();
    if (m_backend) {
        PointerCursorState backendCs = cs;
        if (hiddenByClient || hiddenByPolicy) {
            backendCs.hidden = true;
        }
        m_backend->onCursorChanged(backendCs);
    }
}

void Compositor::notifyHostPointerConstraint(HostPointerConstraint constraint)
{
    if (m_backend) {
        m_backend->setHostPointerConstraint(constraint);
    }
}

void Compositor::syncSoftwareCursorPosition() noexcept
{
    SoftwareCursorState sw = m_cursor;
    sw.logicalX = static_cast<std::int32_t>(std::lround(m_input.pointerX()));
    sw.logicalY = static_cast<std::int32_t>(std::lround(m_input.pointerY()));
    const PointerCursorState cs = effectiveCursorState();
    if (cs.hasSurface && cs.surface.isValid()) {
        sw.surface = cs.surface;
        sw.shape = 0;
        sw.spriteSerial = 0;
        sw.hotspotX = cs.hotspotX;
        sw.hotspotY = cs.hotspotY;
        if (const SurfaceHot* sh = m_surfaces.hot(cs.surface); sh && sh->committed.mapped) {
            sw.width = std::max<std::int32_t>(1, sh->committed.surfaceWidth);
            sw.height = std::max<std::int32_t>(1, sh->committed.surfaceHeight);
        }
    } else if (m_cursor.shape != 0 || !m_cursor.visible) {
        sw.surface = SurfaceId{};
        sw.shape = normalizeCursorShape(cs.shape);
        resolveDefaultCursorMetrics(sw.shape, sw.width, sw.height, sw.hotspotX, sw.hotspotY, sw.spriteSerial);
    }
    setSoftwareCursor(sw);
}

bool Compositor::warpPointerForClient(wl_client* client, wl_resource* surfaceRes, wl_resource* pointerRes,
                                      double surfaceX, double surfaceY, std::uint32_t serial)
{
    if (m_shuttingDown || !client || !surfaceRes || !pointerRes) {
        return false;
    }
    if (!std::isfinite(surfaceX) || !std::isfinite(surfaceY)) {
        return false;
    }
    if (wl_resource_get_client(surfaceRes) != client || wl_resource_get_client(pointerRes) != client) {
        return false;
    }
    if (m_interactiveGrab.kind != InteractiveGrabKind::None || m_overviewDrag.active || m_wlDataDevice.isDragActive()
        || isWorkspaceCubeActive() || isWorkspaceOverview3DActive() || m_workspaceStream.overviewInteractive
        || m_pointerOverOverlay || m_wlSeat.isPointerLocked()) {
        return false;
    }

    const SurfaceId surfId = surfaceIdFromResource(surfaceRes);
    if (!surfId.isValid() || m_input.pointerFocus() != surfId) {
        return false;
    }
    if (!m_wlSeat.matchesPointerWarpSerial(pointerRes, client, serial)) {
        return false;
    }

    const SurfaceHot* const sh = m_surfaces.hot(surfId);
    const SurfaceCold* const sc = m_surfaces.cold(surfId);
    if (!sh || !sc || !sh->committed.mapped || !sh->contentNode.isValid() || sh->role == SurfaceRole::Cursor
        || sh->role == SurfaceRole::DragIcon) {
        return false;
    }
    const RectI surfRect = m_scene.globalGeometry(sh->contentNode);
    if (surfRect.isEmpty()) {
        return false;
    }

    const double scale = (sh->role == SurfaceRole::XwaylandSurface && sh->committed.xwaylandScale > 1.0001)
        ? sh->committed.xwaylandScale
        : 1.0;
    const double localX = surfaceX / scale;
    const double localY = surfaceY / scale;
    if (localX < 0.0 || localY < 0.0 || localX >= static_cast<double>(surfRect.width)
        || localY >= static_cast<double>(surfRect.height)) {
        return false;
    }

    auto insideInputRegion = [&](double lx, double ly) noexcept -> bool {
        if (!sh->committed.hasInputRegion) {
            return true;
        }
        const std::int32_t ix = static_cast<std::int32_t>(std::floor(lx * scale));
        const std::int32_t iy = static_cast<std::int32_t>(std::floor(ly * scale));
        for (const RectI& r : sc->committedRegions.inputRegion.rects()) {
            if (r.contains(ix, iy)) {
                return true;
            }
        }
        return false;
    };
    if (!insideInputRegion(localX, localY)) {
        return false;
    }

    double globalX = static_cast<double>(surfRect.x) + localX;
    double globalY = static_cast<double>(surfRect.y) + localY;
    const bool confined = m_wlSeat.clampConfinedPointer(globalX, globalY);
    clampPointerToOutputs(globalX, globalY);
    if (confined) {
        double checkX = globalX;
        double checkY = globalY;
        if (!m_wlSeat.clampConfinedPointer(checkX, checkY) || std::abs(checkX - globalX) > 1e-6
            || std::abs(checkY - globalY) > 1e-6) {
            return false;
        }
    }

    const double finalLocalX = globalX - static_cast<double>(surfRect.x);
    const double finalLocalY = globalY - static_cast<double>(surfRect.y);
    if (finalLocalX < 0.0 || finalLocalY < 0.0 || finalLocalX >= static_cast<double>(surfRect.width)
        || finalLocalY >= static_cast<double>(surfRect.height) || !insideInputRegion(finalLocalX, finalLocalY)) {
        return false;
    }

    // Verify that the clamped target coordinate still resolves to surfId under current
    // stacking, clipping, portal mirrors, decorations, transforms, and overview rules.
    double hitLx = 0.0;
    double hitLy = 0.0;
    if (m_workspaceStream.overviewActive || m_workspaceStream.mode == WorkspaceStreamMode::Overview) {
        if (m_sessionLocked || topOrOverlayLayerSurfaceAt(globalX, globalY, hitLx, hitLy) != surfId) {
            return false;
        }
    } else {
        if (!m_sessionLocked) {
            std::uint64_t hoveredPortalId = 0;
            bool overPortalResize = false;
            if (hitTestPortalMirror(globalX, globalY, hoveredPortalId, overPortalResize)) {
                return false;
            }
        }
        ViewId hitView;
        if (surfaceAt(globalX, globalY, hitLx, hitLy, &hitView) != surfId) {
            return false;
        }
        if (hitView.isValid() && (hasActiveViewTransformers(hitView) || activeWobblyForView(hitView) != nullptr)) {
            return false;
        }
        if (!m_sessionLocked) {
            TabGroupId indicatorGroup;
            ViewId indicatorTab;
            if (tabIndicatorUnder(globalX, globalY, surfId, hitView, indicatorGroup, indicatorTab)) {
                return false;
            }
            ViewId decView;
            const DecorationHitPart decPart = hitTestDecoration(globalX, globalY, decView);
            if (decPart != DecorationHitPart::None && decView.isValid()
                && !isSurfaceAboveViewDecoration(surfId, hitView, decView)) {
                return false;
            }
        }
    }

    putPointerAt(globalX, globalY);
    syncSoftwareCursorPosition();
    updateAccessibilityZoomForPointer(globalX, globalY);
    syncBackendHardwareCursor();
    if (m_pointerObserver.onPointerWarp) {
        m_pointerObserver.onPointerWarp(m_pointerObserver.userData, globalX, globalY);
    }
    m_wlSeat.sendPointerWarp(finalLocalX, finalLocalY);
    m_wlSeat.onPointerMoved(globalX, globalY);
    return true;
}

bool Compositor::tabIndicatorUnder(double globalX, double globalY, SurfaceId hitSurf, ViewId hitView,
                                   TabGroupId& outGroup, ViewId& outTab) const
{
    if (!hitTestTabIndicator(globalX, globalY, outGroup, outTab)) {
        return false;
    }
    const TabGroupHot* const group = m_tabGroups.hot(outGroup);
    const ViewId owner = group ? group->activeView : ViewId{};
    if (!owner.isValid() || hasIntegratedSsdTabStrip(owner)) {
        return false;
    }
    const SurfaceHot* const hitSh = hitSurf.isValid() ? m_surfaces.hot(hitSurf) : nullptr;
    // The content of a menu can be in a subsurface.
    const SurfaceHot* const hitRoot = m_surfaces.hot(rootSurfaceOf(hitSurf));
    const bool isOwnClientBody = hitView == owner && hitSh && hitRoot && hitRoot->role != SurfaceRole::XdgPopup
        && hitSh->role != SurfaceRole::InputPopup
        && !(hitSh->role == SurfaceRole::XwaylandSurface && hitSh->xwaylandOverrideRedirect);
    if (!isOwnClientBody && isSurfaceAboveViewDecoration(hitSurf, hitView, owner)) {
        return false;
    }
    ViewId decView;
    const DecorationHitPart part = hitTestDecoration(globalX, globalY, decView);
    if (part == DecorationHitPart::None || decView == owner) {
        // The indicator has no part in a title bar, so its own window has only the resize border here.
        return true;
    }
    const auto order = [this](ViewId view) {
        return std::find(m_stackingOrder.begin(), m_stackingOrder.end(), view);
    };
    return order(decView) < order(owner);
}

bool Compositor::isSurfaceAboveViewDecoration(SurfaceId hitSurf, ViewId hitView, ViewId decView) const noexcept
{
    if (!hitSurf.isValid()) {
        return false;
    }
    const SurfaceHot* const hitSh = m_surfaces.hot(hitSurf);
    if (!hitSh) {
        return false;
    }
    if (hitSh->role == SurfaceRole::SessionLock || hitSh->role == SurfaceRole::InputPopup
        || isDesktopMenuNode(hitSh->containerNode)) {
        return true;
    }
    if (hitSh->role == SurfaceRole::LayerSurface) {
        const LayerSurfaceHot* const lh = m_layerSurfaces.hot(hitSh->layerSurface);
        if (!lh) {
            return false;
        }
        return lh->layer == ZWLR_LAYER_SHELL_V1_LAYER_TOP || lh->layer == ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
    }
    if (hitSh->role == SurfaceRole::XwaylandSurface && hitSh->xwaylandOverrideRedirect) {
        return true;
    }
    if (hitSh->role == SurfaceRole::XdgPopup) {
        if (!hitView.isValid()) {
            // Popup anchored to a layer-shell surface: check root layer surface.
            XdgSurfaceId cur = hitSh->xdgSurface;
            for (int depth = 0; depth < 32 && cur.isValid(); ++depth) {
                const XdgSurfaceHot* const xsh = m_xdgSurfaces.hot(cur);
                if (!xsh || !xsh->popup.isValid()) {
                    break;
                }
                const XdgPopupHot* const ph = m_xdgPopups.hot(xsh->popup);
                if (!ph) {
                    break;
                }
                if (ph->parentLayerSurface.isValid()) {
                    const LayerSurfaceHot* const lh = m_layerSurfaces.hot(ph->parentLayerSurface);
                    return lh
                        && (lh->layer == ZWLR_LAYER_SHELL_V1_LAYER_TOP
                            || lh->layer == ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY);
                }
                cur = ph->parentXdgSurface;
            }
            return true;
        }
    }
    if (const SurfaceHot* const root = m_surfaces.hot(rootSurfaceOf(hitSurf));
        root && root->role == SurfaceRole::XdgPopup && hitView.isValid()) {
        return true; // A menu is in front of all windows.
    }
    if (hitView.isValid()) {
        if (hitView == decView) {
            // Decoration hit-test only matches outside client geometry; any same-view surface
            // hit there (e.g. popup or out-of-bounds subsurface) is above SSD chrome.
            return true;
        }
        const auto decIt = std::find(m_stackingOrder.begin(), m_stackingOrder.end(), decView);
        const auto hitIt = std::find(m_stackingOrder.begin(), m_stackingOrder.end(), hitView);
        return hitIt != m_stackingOrder.end() && (decIt == m_stackingOrder.end() || hitIt > decIt);
    }
    // Any non-view surface or child wl_subsurface living under top, overlay, or lock layers
    // (for example QtWayland/GTK subsurfaces on a top panel) sits above managed view SSDs.
    return hitSh->containerNode.isValid()
        && (m_scene.isAncestor(m_layerTop, hitSh->containerNode)
            || m_scene.isAncestor(m_layerOverlay, hitSh->containerNode)
            || m_scene.isAncestor(m_layerLock, hitSh->containerNode));
}

void Compositor::updatePointerFocusAt(double globalX, double globalY, std::uint32_t timeMs, bool sendMotion,
                                      bool mayMoveFocus)
{
    if (isWorkspaceCubeActive() || isWorkspaceOverview3DActive()) {
        if (m_input.pointerFocus().isValid()) {
            m_wlPointerGestures.onPointerFocusChanged(SurfaceId{}, timeMs);
            m_wlSeat.setPointerFocus(SurfaceId{}, 0.0, 0.0);
        }
        setCompositorCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
        return;
    }
    if (m_workspaceStream.overviewActive || m_workspaceStream.mode == WorkspaceStreamMode::Overview) {
        // A window that waits for the focus since before the overview must not take it after the overview.
        m_pendingFfmView = ViewId{};
        m_pendingFfmClearFocus = false;
        m_pendingFfmDeadlineNs = 0;
        if (!m_overviewDrag.active && !m_sessionLocked) {
            double layerLx = 0.0;
            double layerLy = 0.0;
            const SurfaceId layerSurf = topOrOverlayLayerSurfaceAt(globalX, globalY, layerLx, layerLy);
            if (layerSurf.isValid()) {
                clearOverviewHover();
                const SurfaceId prevFocus = m_input.pointerFocus();
                if (layerSurf != prevFocus) {
                    m_wlPointerGestures.onPointerFocusChanged(layerSurf, timeMs);
                    m_wlSeat.setPointerFocus(layerSurf, layerLx, layerLy);
                } else if (sendMotion) {
                    m_wlSeat.sendPointerMotion(timeMs, layerLx, layerLy);
                    m_wlSeat.onPointerMoved(globalX, globalY);
                }
                setCompositorCursorShape(0);
                return;
            }
        }
        if (m_input.pointerFocus().isValid()) {
            m_wlPointerGestures.onPointerFocusChanged(SurfaceId{}, timeMs);
            m_wlSeat.setPointerFocus(SurfaceId{}, 0.0, 0.0);
        }
        setCompositorCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
        if (m_workspaceStream.overviewActive && !m_overviewDrag.active) {
            updateOverviewHoverAt(globalX, globalY);
        }
        return;
    }
    double localX = 0.0;
    double localY = 0.0;
    ViewId hitView;
    SurfaceId hitSurf = surfaceAt(globalX, globalY, localX, localY, &hitView);
    ViewId focusTargetView = hitView;
    DecorationHitPart activeDecPart = DecorationHitPart::None;

    ViewId hoveredSsdView;
    SsdButton hoveredSsdBtn = SsdButton::None;
    ViewId hoveredTabView;
    std::int16_t hoveredTabIdx = -1;
    bool hoveredTabClose = false;
    bool overPortal = false;
    bool overPortalResize = false;
    bool overTabIndicator = false;
    if (!m_sessionLocked) {
        std::uint64_t hoveredPortalId = 0;
        TabGroupId indicatorGroup;
        ViewId indicatorTab;
        if (hitTestPortalMirror(globalX, globalY, hoveredPortalId, overPortalResize)) {
            overPortal = true;
            hitSurf = SurfaceId{};
            localX = 0.0;
            localY = 0.0;
            focusTargetView = ViewId{};
        } else if (tabIndicatorUnder(globalX, globalY, hitSurf, hitView, indicatorGroup, indicatorTab)) {
            // The indicator is a part of the window that shows, and not of a window behind the gap.
            overTabIndicator = true;
            hitSurf = SurfaceId{};
            localX = 0.0;
            localY = 0.0;
            focusTargetView = m_tabGroups.hot(indicatorGroup)->activeView;
        } else {
            ViewId decView;
            const DecorationHitPart decPart = hitTestDecoration(globalX, globalY, decView);
            if (decPart != DecorationHitPart::None && decView.isValid()
                && !isSurfaceAboveViewDecoration(hitSurf, hitView, decView)) {
                hitSurf = SurfaceId{};
                localX = 0.0;
                localY = 0.0;
                focusTargetView = decView;
                activeDecPart = decPart;
                if (const SsdButton hoverBtn = ssdButtonForHitPart(decPart); hoverBtn != SsdButton::None) {
                    hoveredSsdView = decView;
                    hoveredSsdBtn = hoverBtn;
                } else if (decPart == DecorationHitPart::TitleBar && hasIntegratedSsdTabStrip(decView)) {
                    TabGroupId tabGid;
                    ViewId tabVid;
                    int tabIdx = -1;
                    bool onClose = false;
                    if (hitTestIntegratedTabStrip(globalX, globalY, tabGid, tabVid, tabIdx, onClose,
                                                  /*forHover=*/true)) {
                        const TabGroupHot* const tgh = m_tabGroups.hot(tabGid);
                        if (tgh && tgh->activeView == decView) {
                            hoveredTabView = decView;
                            hoveredTabIdx = static_cast<std::int16_t>(tabIdx);
                            hoveredTabClose = onClose;
                        }
                    }
                }
            }
        }
    }
    if (hoveredSsdView != m_hoveredSsdView || hoveredSsdBtn != m_hoveredSsdButton) {
        if (m_hoveredSsdView.isValid()) {
            if (ViewHot* const oldVh = m_views.hot(m_hoveredSsdView)) {
                oldVh->hoveredSsdButton = SsdButton::None;
                ++oldVh->titlebarCacheRevision;
                if (!oldVh->ssdBounds.isEmpty()) {
                    damageGlobalRect(oldVh->ssdBounds);
                }
            }
        }
        m_hoveredSsdView = hoveredSsdView;
        m_hoveredSsdButton = hoveredSsdBtn;
        if (m_hoveredSsdView.isValid()) {
            if (ViewHot* const newVh = m_views.hot(m_hoveredSsdView)) {
                newVh->hoveredSsdButton = m_hoveredSsdButton;
                ++newVh->titlebarCacheRevision;
                if (!newVh->ssdBounds.isEmpty()) {
                    damageGlobalRect(newVh->ssdBounds);
                }
            }
        }
    }
    if (hoveredTabView != m_hoveredTabView || hoveredTabIdx != m_hoveredTabIndex
        || hoveredTabClose != m_hoveredTabClose) {
        if (m_hoveredTabView.isValid()) {
            if (ViewHot* const oldVh = m_views.hot(m_hoveredTabView)) {
                oldVh->hoveredTabIndex = -1;
                oldVh->hoveredTabClose = false;
                ++oldVh->titlebarCacheRevision;
                if (!oldVh->ssdBounds.isEmpty()) {
                    damageGlobalRect(oldVh->ssdBounds);
                }
            }
        }
        m_hoveredTabView = hoveredTabView;
        m_hoveredTabIndex = hoveredTabIdx;
        m_hoveredTabClose = hoveredTabClose;
        if (m_hoveredTabView.isValid()) {
            if (ViewHot* const newVh = m_views.hot(m_hoveredTabView)) {
                newVh->hoveredTabIndex = m_hoveredTabIndex;
                newVh->hoveredTabClose = m_hoveredTabClose;
                ++newVh->titlebarCacheRevision;
                if (!newVh->ssdBounds.isEmpty()) {
                    damageGlobalRect(newVh->ssdBounds);
                }
            }
        }
    }

    const bool entersView = std::exchange(m_pointerView, focusTargetView) != focusTargetView;
    const SurfaceId prevFocus = m_input.pointerFocus();

    if (hitSurf != prevFocus) {
        m_wlPointerGestures.onPointerFocusChanged(hitSurf, timeMs);
        m_wlSeat.setPointerFocus(hitSurf, localX, localY);
    } else if (sendMotion && hitSurf.isValid()) {
        m_wlSeat.sendPointerMotion(timeMs, localX, localY);
        m_wlSeat.onPointerMoved(globalX, globalY);
    }

    if (overPortal) {
        setCompositorCursorShape(overPortalResize ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE
                                                  : WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER);
    } else if (overTabIndicator || (m_hoveredTabView.isValid() && m_hoveredTabIndex >= 0)) {
        setCompositorCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER);
    } else if (activeDecPart != DecorationHitPart::None) {
        setCompositorCursorShape(cursorShapeForDecorationPart(activeDecPart));
    } else if (hitSurf.isValid()) {
        setCompositorCursorShape(0);
    } else {
        setCompositorCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
    }

    const FocusConfig& focusCfg = m_input.focusConfig();
    const FocusPolicy policy = focusCfg.policy;
    if (!mayMoveFocus) {
        // A target from before must not take the focus later either.
        m_pendingFfmView = ViewId{};
        m_pendingFfmClearFocus = false;
        m_pendingFfmDeadlineNs = 0;
    } else if (policy == FocusPolicy::FollowMouse || policy == FocusPolicy::Sloppy) {
        const std::uint64_t nowNs = currentMonotonicNs();
        constexpr std::uint64_t kScrollSuppressWindowNs = 500ULL * 1'000'000ULL;
        const bool scrollSuppressed = focusCfg.focusFollowsMouseMaxScrollAmount > 0.0
            && m_ffmScrollAccum > focusCfg.focusFollowsMouseMaxScrollAmount && m_lastScrollNs > 0
            && nowNs >= m_lastScrollNs && (nowNs - m_lastScrollNs) <= kScrollSuppressWindowNs;
        if (!scrollSuppressed) {
            bool wantChange = false;
            bool clearFocus = false;
            ViewId targetView;
            if (focusTargetView.isValid()) {
                // The active window can be without the keyboard. It gets it back when the pointer comes from the
                // desktop or a panel, but not for a motion inside the window.
                if (m_input.activeView() != focusTargetOf(focusTargetView)
                    || (((sendMotion && entersView) || m_pendingFfmView == focusTargetView)
                        && layerGivesKeyboardBack())) {
                    wantChange = true;
                    targetView = focusTargetView;
                }
            } else if (!overPortal && policy == FocusPolicy::FollowMouse && m_input.activeView().isValid()) {
                const SurfaceHot* const hitHot = hitSurf.isValid() ? m_surfaces.hot(hitSurf) : nullptr;
                if (!hitHot || hitHot->role != SurfaceRole::InputPopup) {
                    wantChange = true;
                    clearFocus = true;
                }
            }
            if (!wantChange) {
                m_pendingFfmView = ViewId{};
                m_pendingFfmClearFocus = false;
                m_pendingFfmDeadlineNs = 0;
            } else if (focusCfg.focusFollowsMouseDelayMs == 0) {
                applyDeferredFocusTarget(targetView, clearFocus, sendMotion);
            } else if (m_pendingFfmView != targetView || m_pendingFfmClearFocus != clearFocus
                       || m_pendingFfmDeadlineNs == 0) {
                m_pendingFfmView = targetView;
                m_pendingFfmClearFocus = clearFocus;
                m_pendingFfmByMotion = sendMotion;
                m_pendingFfmDeadlineNs =
                    nowNs + static_cast<std::uint64_t>(focusCfg.focusFollowsMouseDelayMs) * 1'000'000ULL;
            } else {
                m_pendingFfmByMotion = m_pendingFfmByMotion || sendMotion;
            }
        }
    }
}

void Compositor::applyDeferredFocusTarget(ViewId target, bool clearFocus, bool byMotion)
{
    m_pendingFfmView = ViewId{};
    m_pendingFfmClearFocus = false;
    m_pendingFfmDeadlineNs = 0;
    if (m_input.focusPolicy() == FocusPolicy::Click || m_sessionLocked || m_pointerOverOverlay
        || m_interactiveGrab.kind != InteractiveGrabKind::None || m_wlDataDevice.isDragActive() || m_overviewDrag.active
        || m_workspaceStream.overviewActive) {
        return;
    }
    const bool prevInPointerUpdate = m_inPointerFocusUpdate;
    m_inPointerFocusUpdate = true;
    const UserAct userActs(*this, byMotion);
    if (clearFocus) {
        // A surface below the pointer that has the keyboard keeps it, as the desktop after a click on it. Its menus are
        // parts of it.
        const SurfaceHot* const keyboard = m_surfaces.hot(m_input.keyboardFocus());
        const SurfaceHot* const pointer = m_surfaces.hot(m_input.pointerFocus());
        const bool keepsKeyboard =
            keyboard && pointer && m_scene.isAncestor(keyboard->containerNode, pointer->containerNode);
        if (m_input.activeView().isValid() && !keepsKeyboard) {
            focusView(ViewId{});
        }
    } else if (target.isValid() && m_views.alive(target)
               && (m_input.activeView() != focusTargetOf(target) || (byMotion && layerGivesKeyboardBack()))) {
        focusView(target);
        if (m_input.raiseOnFocus()) {
            raiseView(target);
        }
    }
    m_inPointerFocusUpdate = prevInPointerUpdate;
}

void Compositor::recordPointerActivityForCursor(std::uint64_t nowNs, double dx, double dy)
{
    m_lastPointerActivityNs = nowNs;
    const bool wasHidden = m_cursorHiddenByTyping || m_cursorHiddenByInactivity;
    if (wasHidden) {
        m_cursorHiddenByTyping = false;
        m_cursorHiddenByInactivity = false;
        notifyCursorChanged();
    }
    if (dx != 0.0 || dy != 0.0) {
        if (m_ffmScrollAccum > 0.0
            && std::hypot(m_input.pointerX() - m_scrollOriginX, m_input.pointerY() - m_scrollOriginY) >= 16.0) {
            m_ffmScrollAccum = 0.0;
        }
        updateShakeToFind(nowNs, dx, dy);
    }
}

void Compositor::updateShakeToFind(std::uint64_t nowNs, double dx, double dy)
{
    if (!m_input.cursorConfig().shakeToFind) {
        return;
    }
    const double step = std::hypot(dx, dy);
    if (step < 2.0) {
        return;
    }
    constexpr std::uint64_t kGapResetNs = 250ULL * 1'000'000ULL;
    if (m_shakeLastMotionNs == 0 || nowNs < m_shakeLastMotionNs || (nowNs - m_shakeLastMotionNs) > kGapResetNs) {
        m_shakeReversals = 0;
        m_shakeDistance = 0.0;
        m_shakeLastDx = dx;
        m_shakeLastDy = dy;
        m_shakeLastMotionNs = nowNs;
        return;
    }
    const double dot = dx * m_shakeLastDx + dy * m_shakeLastDy;
    if (dot < -16.0) {
        ++m_shakeReversals;
    }
    m_shakeDistance += step;
    m_shakeLastDx = dx;
    m_shakeLastDy = dy;
    m_shakeLastMotionNs = nowNs;
    if (m_shakeReversals >= 3 && m_shakeDistance >= 180.0) {
        const float prevScale = m_cursorShakeScale;
        m_shakePeakNs = nowNs;
        m_cursorShakeScale = std::min(3.0f, std::max(m_cursorShakeScale, 2.5f) + 0.15f);
        m_shakePeakScale = m_cursorShakeScale;
        if (std::abs(m_cursorShakeScale - prevScale) > 0.005f) {
            syncBackendHardwareCursor();
            damageAllOutputs();
        }
    }
}

bool Compositor::isModifierEvdevKeycode(std::uint32_t evdevKeycode) const noexcept
{
    switch (evdevKeycode) {
    case 29: // KEY_LEFTCTRL
    case 42: // KEY_LEFTSHIFT
    case 54: // KEY_RIGHTSHIFT
    case 56: // KEY_LEFTALT
    case 58: // KEY_CAPSLOCK
    case 69: // KEY_NUMLOCK
    case 70: // KEY_SCROLLLOCK
    case 97: // KEY_RIGHTCTRL
    case 100: // KEY_RIGHTALT
    case 125: // KEY_LEFTMETA
    case 126: // KEY_RIGHTMETA
        return true;
    default:
        return false;
    }
}

bool Compositor::shouldAllowActivation(SurfaceId targetSurface, SurfaceId sourceSurface, bool isNewView,
                                       bool byUserAction) const noexcept
{
    const ViewId activeVid = m_input.activeView();
    if (!activeVid.isValid()) {
        return true;
    }
    const ViewHot* const activeVh = m_views.hot(activeVid);
    if (!activeVh) {
        return true;
    }
    if (activeVh->surface == targetSurface) {
        return true;
    }
    const FocusStealingPrevention policy = m_input.focusConfig().focusStealingPrevention;
    if (policy == FocusStealingPrevention::None) {
        return true;
    }
    // A client that only wants attention asks for its token without a serial.
    if (policy == FocusStealingPrevention::Extreme || (!byUserAction && !isNewView)) {
        return false;
    }
    if (policy == FocusStealingPrevention::Low) {
        return true;
    }

    auto surfaceClient = [this](SurfaceId sid) noexcept -> wl_client* {
        if (!sid.isValid()) {
            return nullptr;
        }
        const SurfaceCold* const sc = m_surfaces.cold(sid);
        return (sc && sc->resource) ? wl_resource_get_client(sc->resource) : nullptr;
    };
    const wl_client* const activeClient = surfaceClient(activeVh->surface);
    const wl_client* const sourceClient = surfaceClient(sourceSurface);
    const bool sourceMatchesActive = sourceSurface.isValid()
        && (sourceSurface == activeVh->surface || (activeClient != nullptr && sourceClient == activeClient));
    if (sourceMatchesActive) {
        return true;
    }
    if (policy == FocusStealingPrevention::High) {
        return false;
    }
    const std::uint64_t nowNs = currentMonotonicNs();
    const std::uint64_t quietNs =
        (m_lastUserInputNs > 0 && nowNs >= m_lastUserInputNs) ? (nowNs - m_lastUserInputNs) : UINT64_MAX;
    return quietNs >= 1'000ULL * 1'000'000ULL;
}

void Compositor::injectPointerMotionAbsolute(std::uint32_t timeMs, double globalX, double globalY, double dxUnaccel,
                                             double dyUnaccel)
{
    if (!std::isfinite(globalX) || !std::isfinite(globalY)) {
        return;
    }
    notifyUserActivity();
    if (!std::isfinite(dxUnaccel)) {
        dxUnaccel = 0.0;
    }
    if (!std::isfinite(dyUnaccel)) {
        dyUnaccel = 0.0;
    }

    const double dx = globalX - m_input.pointerX();
    const double dy = globalY - m_input.pointerY();
    const std::uint64_t timeUsec = static_cast<std::uint64_t>(timeMs) * 1000ULL;
    const double unaccelX = (dxUnaccel != 0.0 || dyUnaccel != 0.0) ? dxUnaccel : dx;
    const double unaccelY = (dxUnaccel != 0.0 || dyUnaccel != 0.0) ? dyUnaccel : dy;

    if (dx != 0.0 || dy != 0.0 || unaccelX != 0.0 || unaccelY != 0.0) {
        m_wlSeat.sendRelativeMotion(timeUsec, dx, dy, unaccelX, unaccelY);
    }
    if (m_wlSeat.isPointerLocked()) {
        return;
    }

    if (!m_wlSeat.clampConfinedPointer(globalX, globalY)) {
        clampPointerToOutputs(globalX, globalY);
    }
    putPointerAt(globalX, globalY);
    const std::uint64_t motionNowNs = currentMonotonicNs();
    recordPointerActivityForCursor(motionNowNs, dx, dy);
    m_focusWaitsForPointer = false;
    m_workspaceStream.overviewKeyIsLast = false;
    syncSoftwareCursorPosition();
    updateAccessibilityZoomForPointer(globalX, globalY);
    if (m_pointerObserver.onPointerMotion) {
        m_pointerObserver.onPointerMotion(m_pointerObserver.userData, timeMs, globalX, globalY);
    }
    if (m_interactiveGrab.kind != InteractiveGrabKind::None && !m_interactiveGrab.isTouchGrab) {
        updateInteractiveGrabMotion(globalX, globalY);
        return;
    }
    if (m_overviewDrag.active && m_workspaceStream.overviewActive && !m_sessionLocked) {
        m_overviewDrag.currentX = globalX;
        m_overviewDrag.currentY = globalY;
        if (!m_overviewDrag.dragging && m_overviewDrag.draggedView.isValid()) {
            const double dist = std::hypot(globalX - m_overviewDrag.startX, globalY - m_overviewDrag.startY);
            if (dist >= OverviewDragState::kDragThresholdPx) {
                m_overviewDrag.dragging = true;
            }
        }
        if (m_overviewDrag.dragging) {
            updateOverviewDragHover();
        }
        return;
    }
    if (m_wlDataDevice.isDragActive()) {
        updateHotCornersAndDndEdge(globalX, globalY, motionNowNs);
        m_wlDataDevice.onPointerMotion(timeMs, globalX, globalY);
        return;
    }
    if (overlaysTakePointer()
        && m_overlayInputHooks.onPointerMotion(m_overlayInputHooks.userData, timeMs, globalX, globalY)) {
        enterPointerOverOverlay(timeMs);
        if (m_input.pointerFocus().isValid()) {
            m_wlSeat.setPointerFocus({}, 0.0, 0.0);
        }
        setCompositorCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
        return;
    }
    m_pointerOverOverlay = false;
    updateHotCornersAndDndEdge(globalX, globalY, motionNowNs);
    updatePointerFocusAt(globalX, globalY, timeMs, /*sendMotion=*/true);
}

void Compositor::injectPointerMotionRelative(std::uint32_t timeMs, double dx, double dy, double dxUnaccel,
                                             double dyUnaccel)
{
    if (!std::isfinite(dx) || !std::isfinite(dy)) {
        return;
    }
    notifyUserActivity();
    if (!std::isfinite(dxUnaccel)) {
        dxUnaccel = 0.0;
    }
    if (!std::isfinite(dyUnaccel)) {
        dyUnaccel = 0.0;
    }

    const std::uint64_t timeUsec = static_cast<std::uint64_t>(timeMs) * 1000ULL;
    const double unaccelX = (dxUnaccel != 0.0 || dyUnaccel != 0.0) ? dxUnaccel : dx;
    const double unaccelY = (dxUnaccel != 0.0 || dyUnaccel != 0.0) ? dyUnaccel : dy;
    m_wlSeat.sendRelativeMotion(timeUsec, dx, dy, unaccelX, unaccelY);

    if (m_wlSeat.isPointerLocked()) {
        return;
    }

    double nextX = m_input.pointerX() + dx;
    double nextY = m_input.pointerY() + dy;
    if (!m_wlSeat.clampConfinedPointer(nextX, nextY)) {
        clampPointerToOutputs(nextX, nextY);
    }
    putPointerAt(nextX, nextY);
    const std::uint64_t motionNowNs = currentMonotonicNs();
    recordPointerActivityForCursor(motionNowNs, dx, dy);
    m_focusWaitsForPointer = false;
    m_workspaceStream.overviewKeyIsLast = false;
    syncSoftwareCursorPosition();
    updateAccessibilityZoomForPointer(nextX, nextY);
    if (m_pointerObserver.onPointerMotion) {
        m_pointerObserver.onPointerMotion(m_pointerObserver.userData, timeMs, nextX, nextY);
    }
    if (m_interactiveGrab.kind != InteractiveGrabKind::None && !m_interactiveGrab.isTouchGrab) {
        updateInteractiveGrabMotion(nextX, nextY);
        return;
    }
    if (m_overviewDrag.active && m_workspaceStream.overviewActive && !m_sessionLocked) {
        m_overviewDrag.currentX = nextX;
        m_overviewDrag.currentY = nextY;
        if (!m_overviewDrag.dragging && m_overviewDrag.draggedView.isValid()) {
            const double dist = std::hypot(nextX - m_overviewDrag.startX, nextY - m_overviewDrag.startY);
            if (dist >= OverviewDragState::kDragThresholdPx) {
                m_overviewDrag.dragging = true;
            }
        }
        if (m_overviewDrag.dragging) {
            updateOverviewDragHover();
        }
        return;
    }
    if (m_wlDataDevice.isDragActive()) {
        updateHotCornersAndDndEdge(nextX, nextY, motionNowNs);
        m_wlDataDevice.onPointerMotion(timeMs, nextX, nextY);
        return;
    }
    if (overlaysTakePointer()
        && m_overlayInputHooks.onPointerMotion(m_overlayInputHooks.userData, timeMs, nextX, nextY)) {
        enterPointerOverOverlay(timeMs);
        if (m_input.pointerFocus().isValid()) {
            m_wlSeat.setPointerFocus({}, 0.0, 0.0);
        }
        setCompositorCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
        return;
    }
    m_pointerOverOverlay = false;
    updateHotCornersAndDndEdge(nextX, nextY, motionNowNs);
    updatePointerFocusAt(nextX, nextY, timeMs, /*sendMotion=*/true);
}

void Compositor::injectPointerButton(std::uint32_t timeMs, std::uint32_t button, bool pressed)
{
    const UserAct userActs(*this);
    if (!m_input.trackButtonState(button, pressed)) {
        return;
    }
    notifyUserActivity(pressed ? UserActivity::Input : UserActivity::Other);
    if (pressed) {
        m_focusWaitsForPointer = false;
        m_workspaceStream.overviewKeyIsLast = false;
        m_input.cancelPendingModifierTap();
        // A press beside the switcher ends it, and the window under the pointer gets the press.
        if (m_windowSwitch.active) {
            refreshPointerOverOverlay();
            if (!m_pointerOverOverlay) {
                endWindowSwitch(false);
            }
        }
    }
    recordPointerActivityForCursor(currentMonotonicNs(), 0.0, 0.0);
    if (pressed) {
        m_pendingFfmView = ViewId{};
        m_pendingFfmClearFocus = false;
        m_pendingFfmDeadlineNs = 0;
    }
    if (m_pointerObserver.onPointerButton) {
        m_pointerObserver.onPointerButton(m_pointerObserver.userData, timeMs, button, pressed, m_input.pointerX(),
                                          m_input.pointerY());
    }
    if (!pressed) {
        const bool inhibited = isShortcutsInhibitedEffective();
        if (m_input.interceptPointerButton(button, false, inhibited, m_sessionLocked)) {
            if (m_wlDataDevice.isDragActive() && m_input.pressedButtons().empty()) {
                m_wlDataDevice.onPointerButtonReleased();
                updatePointerAfterGrabOrUnlock(timeMs, /*mayMoveFocus=*/!m_focusWaitsForPointer);
            } else if (m_overviewDrag.active && m_input.pressedButtons().empty()) {
                cancelOverviewDrag();
                updatePointerAfterGrabOrUnlock(timeMs);
            } else if (m_interactiveGrab.kind != InteractiveGrabKind::None && !m_interactiveGrab.isTouchGrab
                       && m_input.pressedButtons().empty()) {
                endInteractiveGrab(/*cancelled=*/false, /*restorePointerFocus=*/false);
                updatePointerAfterGrabOrUnlock(timeMs);
            }
            return;
        }
    }
    if (m_wlDataDevice.isDragActive()) {
        if (!pressed && m_input.pressedButtons().empty()) {
            m_wlDataDevice.onPointerButtonReleased();
            updatePointerAfterGrabOrUnlock(timeMs, /*mayMoveFocus=*/!m_focusWaitsForPointer);
        }
        return;
    }
    if (!pressed) {
        for (std::uint8_t i = 0; i < m_ssdConsumedButtonCount; ++i) {
            if (m_ssdConsumedButtons[i] == button) {
                m_ssdConsumedButtons[i] = m_ssdConsumedButtons[m_ssdConsumedButtonCount - 1];
                --m_ssdConsumedButtonCount;
                if (button == 272 /* BTN_LEFT */ && m_pressedSsdView.isValid()
                    && m_pressedSsdButton != SsdButton::None) {
                    const ViewId pressedView = m_pressedSsdView;
                    const SsdButton pressedBtn = m_pressedSsdButton;
                    m_pressedSsdView = ViewId{};
                    m_pressedSsdButton = SsdButton::None;
                    if (ViewHot* const pvh = m_views.hot(pressedView)) {
                        pvh->pressedSsdButton = SsdButton::None;
                        ++pvh->titlebarCacheRevision;
                        if (!pvh->ssdBounds.isEmpty()) {
                            damageGlobalRect(pvh->ssdBounds);
                        }
                    }
                    if (!m_sessionLocked) {
                        ViewId relView;
                        const DecorationHitPart relPart =
                            hitTestDecoration(m_input.pointerX(), m_input.pointerY(), relView);
                        if (relView == pressedView && ssdButtonForHitPart(relPart) == pressedBtn) {
                            if (pressedBtn == SsdButton::Close) {
                                closeView(pressedView);
                            } else if (pressedBtn == SsdButton::Maximize) {
                                (void)setViewMaximized(pressedView, !isViewMaximized(pressedView));
                            } else if (pressedBtn == SsdButton::Minimize) {
                                (void)setViewMinimized(pressedView, true);
                            } else if (pressedBtn == SsdButton::Pin) {
                                if (const ViewHot* const pvh2 = m_views.hot(pressedView)) {
                                    (void)setViewSticky(pressedView, !pvh2->sticky);
                                }
                            } else if (pressedBtn == SsdButton::Shade) {
                                if (const ViewHot* const pvh2 = m_views.hot(pressedView)) {
                                    (void)setViewShaded(pressedView, !pvh2->shaded);
                                }
                            }
                        }
                    }
                }
                // The overview can close while the user holds the button. The chosen window keeps the focus then.
                updatePointerAfterGrabOrUnlock(timeMs, /*mayMoveFocus=*/!m_focusWaitsForPointer);
                return;
            }
        }
    }
    if (!pressed && m_overviewDrag.active) {
        if (m_overviewDrag.triggerButton == 0 || m_overviewDrag.triggerButton == button
            || m_input.pressedButtons().empty()) {
            if (m_overviewDrag.dragging && !m_sessionLocked && m_workspaceStream.overviewActive) {
                // A key or a new layout can change what is below the pointer without a motion.
                updateOverviewDragHover();
            }
            const bool makesTab = overviewDragMakesTab();
            const OverviewDragState drag = std::move(m_overviewDrag);
            m_overviewDrag = OverviewDragState{};
            if (!m_sessionLocked && m_workspaceStream.overviewActive) {
                const ViewHot* const dragVh = drag.draggedView.isValid() ? m_views.hot(drag.draggedView) : nullptr;
                if (drag.dragging && dragVh && dragVh->mapped && !dragVh->minimized) {
                    if (!drag.hoverTag.empty()) {
                        (void)addViewTag(drag.draggedView, drag.hoverTag);
                    } else if (drag.hoverZone >= 0 && !makesTab) {
                        placeInOverviewZone(drag.hoverOutput, drag.draggedView, drag.hoverZone);
                    } else if (drag.hoverView.isValid() && drag.hoverView != drag.draggedView
                               && m_views.alive(drag.hoverView)) {
                        if (drag.hoverWorkspace.isValid() && drag.hoverWorkspace != drag.sourceWorkspace) {
                            (void)moveViewToWorkspace(drag.draggedView, drag.hoverWorkspace);
                        }
                        (void)mergeViewOrGroupIntoTarget(drag.draggedView, drag.hoverView);
                    } else if (drag.hoverWorkspace.isValid() && drag.hoverWorkspace != drag.sourceWorkspace) {
                        (void)moveViewToWorkspace(drag.draggedView, drag.hoverWorkspace);
                    }
                    damageAllOutputs();
                } else {
                    const double dragDist = std::hypot(drag.currentX - drag.startX, drag.currentY - drag.startY);
                    if (dragDist < OverviewDragState::kDragThresholdPx) {
                        if (!drag.hoverTag.empty()) {
                            setWorkspaceOverview(false);
                            (void)toggleActiveTag(drag.hoverTag, drag.output);
                        } else if (drag.startsOnCard) {
                            selectOverviewWorkspace(drag.sourceWorkspace);
                        } else if (drag.arrow != 0) {
                            stepOverviewCards(drag.output, drag.arrow);
                        } else if (drag.sourceWorkspace.isValid() && m_workspaces.alive(drag.sourceWorkspace)) {
                            // A press on an empty place of the large workspace does nothing.
                            if (drag.draggedView.isValid()) {
                                openFromOverview(drag.sourceWorkspace, drag.output,
                                                 m_views.alive(drag.tab) ? drag.tab : drag.draggedView);
                            } else if (const OverviewHit hit = overviewHitAt(drag.currentX, drag.currentY);
                                       hit.hasEmptyZone() && hit.workspace == drag.sourceWorkspace) {
                                placeInOverviewZone(hit.output, overviewSections(hit.output).selectedView, hit.zone);
                            }
                        } else {
                            // A press beside the workspaces and the tag chips closes the overview, as Escape does.
                            dismissOverview();
                        }
                    }
                }
            }
            if (!m_workspaceStream.overviewAnimating) {
                // A click that closed the overview chose the window, and the mouse did not move.
                updatePointerAfterGrabOrUnlock(timeMs, /*mayMoveFocus=*/false);
            }
            return;
        }
    }
    if (!pressed && m_interactiveGrab.kind != InteractiveGrabKind::None && !m_interactiveGrab.isTouchGrab) {
        if (m_interactiveGrab.triggerButton == 0 || m_interactiveGrab.triggerButton == button
            || m_input.pressedButtons().empty()) {
            endInteractiveGrab(/*cancelled=*/false, /*restorePointerFocus=*/false);
            updatePointerAfterGrabOrUnlock(timeMs);
            return;
        }
    }
    if (pressed && m_interactiveGrab.kind == InteractiveGrabKind::None && !m_overviewDrag.active) {
        const bool inhibited = isShortcutsInhibitedEffective();
        if (m_input.interceptPointerButton(button, true, inhibited, m_sessionLocked)) {
            return;
        }
    }
    if (pressed && !m_sessionLocked && m_workspaceStream.overviewMenuView.isValid()) {
        const OutputHot* const oh = m_outputs.hot(m_workspaceStream.overviewMenuOutput);
        if (oh
            && !oh->logicalGeometry.contains(static_cast<std::int32_t>(std::floor(m_input.pointerX())),
                                             static_cast<std::int32_t>(std::floor(m_input.pointerY())))) {
            // A press on another output only closes the menu, also on the controls or a bar there.
            closeOverviewMenu();
            if (m_ssdConsumedButtonCount < m_ssdConsumedButtons.size()) {
                m_ssdConsumedButtons[m_ssdConsumedButtonCount++] = button;
            }
            return;
        }
    }
    if (!m_sessionLocked && !m_wlSeat.isPointerLocked() && m_interactiveGrab.kind == InteractiveGrabKind::None
        && !m_overviewDrag.active && m_overlayInputHooks.onPointerButton) {
        if (m_overlayInputHooks.onPointerButton(m_overlayInputHooks.userData, timeMs, button, pressed,
                                                m_input.pointerX(), m_input.pointerY())) {
            enterPointerOverOverlay(timeMs);
            if (m_input.pointerFocus().isValid()) {
                m_wlSeat.setPointerFocus({}, 0.0, 0.0);
            }
            return;
        }
        m_pointerOverOverlay = false;
    }
    if (pressed) {
        if (m_interactiveGrab.kind != InteractiveGrabKind::None) {
            return;
        }
        if (m_overviewDrag.active) {
            if (m_ssdConsumedButtonCount < m_ssdConsumedButtons.size()) {
                m_ssdConsumedButtons[m_ssdConsumedButtonCount++] = button;
            }
            return;
        }
        if (!m_sessionLocked && !m_wlSeat.isPointerLocked()
            && (m_workspaceStream.overviewActive || m_workspaceStream.mode == WorkspaceStreamMode::Overview
                || isWorkspaceCubeActive() || isWorkspaceOverview3DActive())) {
            if (m_workspaceStream.overviewActive || m_workspaceStream.mode == WorkspaceStreamMode::Overview) {
                // Keep TOP and OVERLAY layer-shell surfaces (bar, popouts) clickable while overview is visible.
                double layerLx = 0.0;
                double layerLy = 0.0;
                const SurfaceId layerSurf =
                    topOrOverlayLayerSurfaceAt(m_input.pointerX(), m_input.pointerY(), layerLx, layerLy);
                if (layerSurf.isValid()) {
                    if (layerSurf != m_input.pointerFocus()) {
                        m_wlPointerGestures.onPointerFocusChanged(layerSurf, timeMs);
                        m_wlSeat.setPointerFocus(layerSurf, layerLx, layerLy);
                    }
                    setCompositorCursorShape(0);
                    (void)focusLayerSurface(layerSurf);
                    m_wlSeat.sendPointerButton(timeMs, button, true);
                    return;
                }
            }
            if (m_workspaceStream.overviewActive) {
                m_workspaceStream.overviewShowsCursor = false;
                setOverviewControlsFocus({});
                damageAllOutputs();
                // Clicking the overview canvas releases ON_DEMAND layer keyboard focus so overview regains keyboard
                // navigation (unless a visible EXCLUSIVE layer surface holds focus).
                if (isTopOrOverlayLayerKeyboardFocused()) {
                    const SurfaceId excl = exclusiveLayerKeyboardTarget();
                    bool exclBackdrop = false;
                    bool exclHide = false;
                    const bool exclVisibleInOverview = excl.isValid()
                        && resolveLayerOverviewRule(excl, exclBackdrop, exclHide) && !exclBackdrop && !exclHide;
                    if (!exclVisibleInOverview) {
                        const ViewId activeView = m_input.activeView();
                        const ViewHot* const avh = activeView.isValid() ? m_views.hot(activeView) : nullptr;
                        m_wlSeat.setKeyboardFocus((avh && isViewVisibleOnActiveWorkspace(activeView)) ? avh->surface
                                                                                                      : SurfaceId{});
                    }
                }
                if (m_workspaceStream.overviewMenuView.isValid()) {
                    // Without an interface that shows the menu, a press closes it.
                    closeOverviewMenu();
                } else if (button == 273 /* BTN_RIGHT */) {
                    const OverviewHit hit = overviewHitAt(m_input.pointerX(), m_input.pointerY());
                    if (hit.view.isValid() && !hit.isCard) {
                        openOverviewMenu(hit.output, hit.view,
                                         static_cast<std::int32_t>(std::floor(m_input.pointerX())),
                                         static_cast<std::int32_t>(std::floor(m_input.pointerY())));
                    }
                } else if (button == 272 /* BTN_LEFT */) {
                    OverviewHit hit = overviewHitAt(m_input.pointerX(), m_input.pointerY());
                    m_overviewDrag = OverviewDragState{};
                    m_overviewDrag.active = true;
                    m_overviewDrag.dragging = false;
                    m_overviewDrag.draggedView = hit.view;
                    m_overviewDrag.sourceWorkspace = hit.workspace;
                    m_overviewDrag.hoverWorkspace = hit.workspace;
                    m_overviewDrag.hoverTag = std::move(hit.tag);
                    m_overviewDrag.hoverOutput = hit.output;
                    m_overviewDrag.startsOnCard = hit.isCard;
                    m_overviewDrag.arrow = hit.arrow;
                    m_overviewDrag.tab = hit.tab;
                    m_overviewDrag.output = hit.output;
                    m_overviewDrag.startX = m_input.pointerX();
                    m_overviewDrag.startY = m_input.pointerY();
                    m_overviewDrag.currentX = m_input.pointerX();
                    m_overviewDrag.currentY = m_input.pointerY();
                    m_overviewDrag.triggerButton = button;
                    clearOverlayPointerFocus();
                    cancelActivePointerGestures(timeMs);
                    m_wlSeat.setPointerFocus(SurfaceId{}, 0.0, 0.0);
                    return;
                }
            } else if ((isWorkspaceCubeActive() || isWorkspaceOverview3DActive()) && button == 272 /* BTN_LEFT */) {
                (void)handleWorkspaceStream3DClick(m_input.pointerX(), m_input.pointerY());
            }
            if (m_ssdConsumedButtonCount < m_ssdConsumedButtons.size()) {
                m_ssdConsumedButtons[m_ssdConsumedButtonCount++] = button;
            }
            return;
        }
        if (!m_sessionLocked && !m_wlSeat.isPointerLocked()) {
            std::uint64_t hitPortalId = 0;
            bool hitPortalResize = false;
            if (hitTestPortalMirror(m_input.pointerX(), m_input.pointerY(), hitPortalId, hitPortalResize)) {
                if (button == 272 /* BTN_LEFT */) {
                    if (const PortalMirror* const pm = findPortalMirror(hitPortalId)) {
                        m_interactiveGrab = InteractiveGrabState{};
                        m_interactiveGrab.kind =
                            hitPortalResize ? InteractiveGrabKind::PortalResize : InteractiveGrabKind::PortalMove;
                        m_interactiveGrab.portalId = hitPortalId;
                        m_interactiveGrab.view = pm->sourceView;
                        m_interactiveGrab.portalDragged = false;
                        m_interactiveGrab.triggerButton = button;
                        m_interactiveGrab.startPointerX = m_input.pointerX();
                        m_interactiveGrab.startPointerY = m_input.pointerY();
                        m_interactiveGrab.startGeometry = pm->geometry;
                        clearOverlayPointerFocus();
                        cancelActivePointerGestures(timeMs);
                        m_wlSeat.setPointerFocus(SurfaceId{}, 0.0, 0.0);
                        setCompositorCursorShape(hitPortalResize ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE
                                                                 : WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING);
                        return;
                    }
                }
                if (m_ssdConsumedButtonCount < m_ssdConsumedButtons.size()) {
                    m_ssdConsumedButtons[m_ssdConsumedButtonCount++] = button;
                }
                return;
            }
        }
        double lx = 0.0;
        double ly = 0.0;
        ViewId hitView;
        const SurfaceId hitSurf = surfaceAt(m_input.pointerX(), m_input.pointerY(), lx, ly, &hitView);
        TabGroupId hitTabGroup;
        ViewId hitTabView;
        const bool onTabIndicator = !m_wlSeat.isPointerLocked()
            && tabIndicatorUnder(m_input.pointerX(), m_input.pointerY(), hitSurf, hitView, hitTabGroup, hitTabView);
        if (onTabIndicator && button != 272 /* BTN_LEFT */) {
            // The window behind the indicator gets nothing of this press.
            if (const ViewHot* const owner = m_views.hot(m_tabGroups.hot(hitTabGroup)->activeView)) {
                m_wlSeat.recordPressFor(owner->surface);
            }
            if (m_ssdConsumedButtonCount < m_ssdConsumedButtons.size()) {
                m_ssdConsumedButtons[m_ssdConsumedButtonCount++] = button;
            }
            return;
        }
        if (!m_sessionLocked && !m_wlSeat.isPointerLocked() && !onTabIndicator) {
            ViewId pressedView;
            const DecorationHitPart part = hitTestDecoration(m_input.pointerX(), m_input.pointerY(), pressedView);
            const ViewHot* const pressedHot = part != DecorationHitPart::None ? m_views.hot(pressedView) : nullptr;
            if (pressedHot && !isSurfaceAboveViewDecoration(hitSurf, hitView, pressedView)) {
                m_wlSeat.recordPressFor(pressedHot->surface);
                const bool onTitleBar =
                    part == DecorationHitPart::TitleBar || ssdButtonForHitPart(part) != SsdButton::None;
                const bool hasAction = button == 272 /* BTN_LEFT */
                    || (button == 274 /* BTN_MIDDLE */ && part == DecorationHitPart::TitleBar
                        && m_windowBehavior.titlebarMiddleClick != TitlebarAction::None);
                if (onTitleBar && !hasAction) {
                    // The window below the title bar gets nothing of this press.
                    if (m_ssdConsumedButtonCount < m_ssdConsumedButtons.size()) {
                        m_ssdConsumedButtons[m_ssdConsumedButtonCount++] = button;
                    }
                    return;
                }
            }
        }
        if (!m_sessionLocked && !m_wlSeat.isPointerLocked() && button == 274 /* BTN_MIDDLE */
            && m_windowBehavior.titlebarMiddleClick != TitlebarAction::None) {
            ViewId midView;
            const DecorationHitPart midPart = hitTestDecoration(m_input.pointerX(), m_input.pointerY(), midView);
            if (midPart == DecorationHitPart::TitleBar && midView.isValid()
                && !isSurfaceAboveViewDecoration(hitSurf, hitView, midView)) {
                executeTitlebarAction(midView, m_windowBehavior.titlebarMiddleClick);
                if (m_ssdConsumedButtonCount < m_ssdConsumedButtons.size()) {
                    m_ssdConsumedButtons[m_ssdConsumedButtonCount++] = button;
                }
                return;
            }
        }
        if (!m_sessionLocked && !m_wlSeat.isPointerLocked() && button == 272 /* BTN_LEFT */) {
            ViewId decView;
            const DecorationHitPart part = hitTestDecoration(m_input.pointerX(), m_input.pointerY(), decView);
            const bool decValid = (!onTabIndicator && part != DecorationHitPart::None && decView.isValid()
                                   && !isSurfaceAboveViewDecoration(hitSurf, hitView, decView));

            if (decValid && part == DecorationHitPart::TitleBar && hasIntegratedSsdTabStrip(decView)) {
                int hitTabIdx = -1;
                bool hitTabClose = false;
                if (hitTestIntegratedTabStrip(m_input.pointerX(), m_input.pointerY(), hitTabGroup, hitTabView,
                                              hitTabIdx, hitTabClose)) {
                    const TabGroupHot* const hitGh = m_tabGroups.hot(hitTabGroup);
                    if (hitGh && hitGh->activeView == decView) {
                        if (hitTabClose) {
                            closeView(hitTabView);
                            if (m_ssdConsumedButtonCount < m_ssdConsumedButtons.size()) {
                                m_ssdConsumedButtons[m_ssdConsumedButtonCount++] = button;
                            }
                            return;
                        }
                        if (m_input.raiseOnClick()) {
                            raiseView(decView);
                        }
                        if (hitGh->activeView != hitTabView) {
                            const bool prevInPointerUpdate = std::exchange(m_inPointerFocusUpdate, true);
                            (void)activateTabInGroup(hitTabGroup, hitTabView);
                            m_inPointerFocusUpdate = prevInPointerUpdate;
                        } else {
                            const bool prevInPointerUpdate = m_inPointerFocusUpdate;
                            m_inPointerFocusUpdate = true;
                            focusView(hitTabView);
                            m_inPointerFocusUpdate = prevInPointerUpdate;
                        }
                        // The press is for the tab that shows now, not for the one before.
                        m_wlSeat.recordPressFor(m_input.keyboardFocus());
                        const ViewHot* const tvh = m_views.hot(hitTabView);
                        if (!m_sessionLocked && tvh && tvh->mapped && tvh->tabGroup == hitTabGroup) {
                            // Begin a lightweight TabTearOff grab: releasing before kTabTearOffThresholdPx
                            // keeps this as a plain tab click; dragging past the threshold detaches the tab
                            // into a standalone interactive move.
                            m_interactiveGrab = InteractiveGrabState{};
                            m_interactiveGrab.kind = InteractiveGrabKind::TabTearOff;
                            m_interactiveGrab.view = hitTabView;
                            m_interactiveGrab.tabGroup = hitTabGroup;
                            m_interactiveGrab.triggerButton = button;
                            m_interactiveGrab.startPointerX = m_input.pointerX();
                            m_interactiveGrab.startPointerY = m_input.pointerY();
                            m_interactiveGrab.startGeometry = tvh->geometry;
                            clearOverlayPointerFocus();
                            cancelActivePointerGestures(timeMs);
                            m_wlSeat.setPointerFocus(SurfaceId{}, 0.0, 0.0);
                        } else if (m_ssdConsumedButtonCount < m_ssdConsumedButtons.size()) {
                            m_ssdConsumedButtons[m_ssdConsumedButtonCount++] = button;
                        }
                        return;
                    }
                }
            }

            if (onTabIndicator) {
                const TabGroupHot* const hitGh = m_tabGroups.hot(hitTabGroup);
                const ViewId tabOwnerView = hitGh->activeView;
                if (m_input.raiseOnClick()) {
                    raiseView(tabOwnerView);
                }
                if (hitGh->activeView != hitTabView) {
                    const bool prevInPointerUpdate = std::exchange(m_inPointerFocusUpdate, true);
                    (void)activateTabInGroup(hitTabGroup, hitTabView);
                    m_inPointerFocusUpdate = prevInPointerUpdate;
                } else {
                    const bool prevInPointerUpdate = m_inPointerFocusUpdate;
                    m_inPointerFocusUpdate = true;
                    focusView(hitTabView);
                    m_inPointerFocusUpdate = prevInPointerUpdate;
                }
                m_wlSeat.recordPressFor(m_input.keyboardFocus());
                const ViewHot* const tvh = m_views.hot(hitTabView);
                if (!m_sessionLocked && tvh && tvh->mapped && tvh->tabGroup == hitTabGroup) {
                    m_interactiveGrab = InteractiveGrabState{};
                    m_interactiveGrab.kind = InteractiveGrabKind::TabTearOff;
                    m_interactiveGrab.view = hitTabView;
                    m_interactiveGrab.tabGroup = hitTabGroup;
                    m_interactiveGrab.triggerButton = button;
                    m_interactiveGrab.startPointerX = m_input.pointerX();
                    m_interactiveGrab.startPointerY = m_input.pointerY();
                    m_interactiveGrab.startGeometry = tvh->geometry;
                    clearOverlayPointerFocus();
                    cancelActivePointerGestures(timeMs);
                    m_wlSeat.setPointerFocus(SurfaceId{}, 0.0, 0.0);
                } else if (m_ssdConsumedButtonCount < m_ssdConsumedButtons.size()) {
                    m_ssdConsumedButtons[m_ssdConsumedButtonCount++] = button;
                }
                return;
            }
            if (decValid) {
                if (m_input.raiseOnClick()) {
                    raiseView(decView);
                }
                {
                    const bool prevInPointerUpdate = m_inPointerFocusUpdate;
                    m_inPointerFocusUpdate = true;
                    focusView(decView);
                    m_inPointerFocusUpdate = prevInPointerUpdate;
                }
                bool startedGrab = false;
                if (const SsdButton btn = ssdButtonForHitPart(part); btn != SsdButton::None) {
                    m_pressedSsdView = decView;
                    m_pressedSsdButton = btn;
                    if (ViewHot* const dvh = m_views.hot(decView)) {
                        dvh->pressedSsdButton = btn;
                        ++dvh->titlebarCacheRevision;
                        if (!dvh->ssdBounds.isEmpty()) {
                            damageGlobalRect(dvh->ssdBounds);
                        }
                    }
                } else if (part == DecorationHitPart::TitleBar) {
                    ViewHot* const dvh = m_views.hot(decView);
                    const bool isDoubleClick = dvh && dvh->lastTitleBarClickMs != 0
                        && static_cast<std::uint32_t>(timeMs - dvh->lastTitleBarClickMs) <= 400u;
                    if (isDoubleClick) {
                        dvh->lastTitleBarClickMs = 0;
                        executeTitlebarAction(decView, m_windowBehavior.titlebarDoubleClick);
                    } else {
                        if (dvh) {
                            dvh->lastTitleBarClickMs = timeMs;
                        }
                        startedGrab = beginInteractiveMove(decView, button);
                    }
                } else {
                    std::uint32_t edges = 0;
                    switch (part) {
                    case DecorationHitPart::ResizeTop:
                        edges = XDG_TOPLEVEL_RESIZE_EDGE_TOP;
                        break;
                    case DecorationHitPart::ResizeBottom:
                        edges = XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM;
                        break;
                    case DecorationHitPart::ResizeLeft:
                        edges = XDG_TOPLEVEL_RESIZE_EDGE_LEFT;
                        break;
                    case DecorationHitPart::ResizeRight:
                        edges = XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
                        break;
                    case DecorationHitPart::ResizeTopLeft:
                        edges = XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT;
                        break;
                    case DecorationHitPart::ResizeTopRight:
                        edges = XDG_TOPLEVEL_RESIZE_EDGE_TOP_RIGHT;
                        break;
                    case DecorationHitPart::ResizeBottomLeft:
                        edges = XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_LEFT;
                        break;
                    case DecorationHitPart::ResizeBottomRight:
                        edges = XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT;
                        break;
                    default:
                        break;
                    }
                    if (edges != 0) {
                        startedGrab = beginInteractiveResize(decView, edges, button);
                    }
                }
                if (!startedGrab && m_ssdConsumedButtonCount < m_ssdConsumedButtons.size()) {
                    m_ssdConsumedButtons[m_ssdConsumedButtonCount++] = button;
                }
                return;
            }
        }
        if (hitSurf != m_input.pointerFocus()) {
            m_wlSeat.setPointerFocus(hitSurf, lx, ly);
        }
        if (m_sessionLocked) {
            if (const SurfaceHot* const sh = m_surfaces.hot(hitSurf); sh && sh->role == SurfaceRole::SessionLock) {
                m_wlSeat.setKeyboardFocus(hitSurf);
            }
        } else if (hitView.isValid()) {
            if (m_input.raiseOnClick()) {
                raiseView(hitView);
            }
            const bool prevInPointerUpdate = m_inPointerFocusUpdate;
            m_inPointerFocusUpdate = true;
            focusView(hitView);
            m_inPointerFocusUpdate = prevInPointerUpdate;
        } else {
            (void)focusLayerSurface(hitSurf);
        }
    }
    m_wlSeat.sendPointerButton(timeMs, button, pressed);
}

float Compositor::activePointerScrollFactor() const noexcept
{
    const SurfaceId focus = m_input.pointerFocus();
    if (!focus.isValid()) {
        return 1.0f;
    }
    SurfaceId rootSurf = focus;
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
    if (!vid.isValid() || isRuleShieldedView(vid)) {
        return 1.0f;
    }
    const ViewHot* const vh = m_views.hot(vid);
    if (!vh || !std::isfinite(vh->scrollFactor)) {
        return 1.0f;
    }
    return std::clamp(vh->scrollFactor, kMinViewScrollFactor, kMaxViewScrollFactor);
}

void Compositor::injectPointerAxis(std::uint32_t timeMs, std::uint32_t axis, double value)
{
    notifyUserActivity(value != 0.0 ? UserActivity::Input : UserActivity::Other);
    if (std::isfinite(value) && std::abs(value) > 1e-6) {
        m_input.cancelPendingModifierTap();
    }
    const std::uint64_t scrollNowNs = currentMonotonicNs();
    recordPointerActivityForCursor(scrollNowNs, 0.0, 0.0);
    if (m_input.focusConfig().focusFollowsMouseMaxScrollAmount > 0.0 && std::isfinite(value)) {
        const double delta = std::abs(value);
        if (delta > 0.0) {
            if (m_ffmScrollAccum == 0.0) {
                m_scrollOriginX = m_input.pointerX();
                m_scrollOriginY = m_input.pointerY();
            }
            m_ffmScrollAccum += delta;
            m_lastScrollNs = scrollNowNs;
        }
    }
    if (m_overviewDrag.active || isWorkspaceCubeActive() || isWorkspaceOverview3DActive()) {
        return;
    }
    if (m_workspaceStream.overviewMenuView.isValid() && !m_sessionLocked) {
        // Nothing behind the open menu moves.
        if (m_overlayInputHooks.onPointerAxis) {
            (void)m_overlayInputHooks.onPointerAxis(m_overlayInputHooks.userData, timeMs, axis, value,
                                                    m_input.pointerX(), m_input.pointerY());
        }
        return;
    }
    if (m_workspaceStream.overviewActive || m_workspaceStream.mode == WorkspaceStreamMode::Overview) {
        double layerLx = 0.0;
        double layerLy = 0.0;
        if (!topOrOverlayLayerSurfaceAt(m_input.pointerX(), m_input.pointerY(), layerLx, layerLy).isValid()) {
            const bool isVertical = axis == WL_POINTER_AXIS_VERTICAL_SCROLL;
            (void)scrollOverviewAt(m_input.pointerX(), m_input.pointerY(), isVertical ? 0.0 : value,
                                   isVertical ? value : 0.0, /*isSmooth=*/false);
            return;
        }
        if (std::isfinite(value) && std::abs(value) > 1e-6) {
            WheelDirection dir = WheelDirection::None;
            if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) {
                dir = (value < 0.0) ? WheelDirection::Up : WheelDirection::Down;
            } else if (axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL) {
                dir = (value < 0.0) ? WheelDirection::Left : WheelDirection::Right;
            }
            if (m_input.interceptPointerWheel(dir, isShortcutsInhibitedEffective(), m_sessionLocked)) {
                return;
            }
        }
        const double scaled = value * static_cast<double>(activePointerScrollFactor());
        m_wlSeat.sendPointerAxis(timeMs, axis, scaled);
        return;
    }
    if (!m_sessionLocked && !m_wlSeat.isPointerLocked() && m_interactiveGrab.kind == InteractiveGrabKind::None
        && !m_wlDataDevice.isDragActive() && m_overlayInputHooks.onPointerAxis) {
        if (m_overlayInputHooks.onPointerAxis(m_overlayInputHooks.userData, timeMs, axis, value, m_input.pointerX(),
                                              m_input.pointerY())) {
            enterPointerOverOverlay(timeMs);
            return;
        }
        m_pointerOverOverlay = false;
    }
    if (!m_sessionLocked && !m_wlSeat.isPointerLocked() && m_interactiveGrab.kind == InteractiveGrabKind::None) {
        std::uint64_t portalId = 0;
        bool portalResize = false;
        if (hitTestPortalMirror(m_input.pointerX(), m_input.pointerY(), portalId, portalResize)) {
            return;
        }
    }
    if (std::isfinite(value) && std::abs(value) > 1e-6) {
        WheelDirection dir = WheelDirection::None;
        if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) {
            dir = (value < 0.0) ? WheelDirection::Up : WheelDirection::Down;
        } else if (axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL) {
            dir = (value < 0.0) ? WheelDirection::Left : WheelDirection::Right;
        }
        const bool scrollInhibited = isShortcutsInhibitedEffective();
        if (m_input.interceptPointerWheel(dir, scrollInhibited, m_sessionLocked)) {
            return;
        }
        if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL && tryHandleTitlebarWheel(value)) {
            return;
        }
    }
    const double scaled = value * static_cast<double>(activePointerScrollFactor());
    m_wlSeat.sendPointerAxis(timeMs, axis, scaled);
}

void Compositor::injectPointerAxisSource(std::uint32_t source)
{
    if (m_pointerOverOverlay) {
        return;
    }
    m_wlSeat.sendPointerAxisSource(source);
}

void Compositor::injectPointerAxisStop(std::uint32_t timeMs, std::uint32_t axis)
{
    if (m_pointerOverOverlay) {
        return;
    }
    m_wlSeat.sendPointerAxisStop(timeMs, axis);
}

void Compositor::injectPointerAxisDiscrete(std::uint32_t axis, std::int32_t discrete)
{
    notifyUserActivity();
    if (discrete != 0) {
        m_input.cancelPendingModifierTap();
    }
    if (m_pointerOverOverlay) {
        return;
    }
    const float factor = activePointerScrollFactor();
    if (std::abs(factor - 1.0f) <= 1e-4f) {
        m_wlSeat.sendPointerAxisDiscrete(axis, discrete);
        return;
    }
    if (discrete == 0) {
        return;
    }
    const double raw120 = static_cast<double>(discrete) * 120.0 * static_cast<double>(factor);
    std::int32_t scaled120 = static_cast<std::int32_t>(std::clamp<long long>(
        std::llround(raw120), std::numeric_limits<std::int32_t>::min(), std::numeric_limits<std::int32_t>::max()));
    if (scaled120 == 0) {
        scaled120 = (discrete > 0) ? 1 : -1;
    }
    m_wlSeat.sendPointerAxisValue120(axis, scaled120);
}

void Compositor::injectPointerAxisValue120(std::uint32_t axis, std::int32_t value120)
{
    notifyUserActivity(value120 != 0 ? UserActivity::Input : UserActivity::Other);
    if (value120 != 0) {
        m_input.cancelPendingModifierTap();
    }
    if (m_pointerOverOverlay) {
        return;
    }
    if (value120 == 0) {
        return;
    }
    const float factor = activePointerScrollFactor();
    std::int32_t scaled120 = value120;
    if (std::abs(factor - 1.0f) > 1e-4f) {
        const double raw120 = static_cast<double>(value120) * static_cast<double>(factor);
        scaled120 = static_cast<std::int32_t>(std::clamp<long long>(
            std::llround(raw120), std::numeric_limits<std::int32_t>::min(), std::numeric_limits<std::int32_t>::max()));
        if (scaled120 == 0) {
            scaled120 = (value120 > 0) ? 1 : -1;
        }
    }
    m_wlSeat.sendPointerAxisValue120(axis, scaled120);
}

void Compositor::injectPointerScrollGroup(std::uint32_t timeMs, std::uint32_t source, bool hasVert, double vertVal,
                                          bool hasVertV120, std::int32_t vertV120, bool vertStop, bool hasHoriz,
                                          double horizVal, bool hasHorizV120, std::int32_t horizV120, bool horizStop)
{
    if (!hasVert && !hasHoriz) {
        return;
    }
    // The fingers can leave the touchpad after a command made the outputs dark.
    const bool isScrolling = (hasVert && !vertStop) || (hasHoriz && !horizStop);
    notifyUserActivity(isScrolling ? UserActivity::Input : UserActivity::Other);
    if ((hasVert && !vertStop && std::abs(vertVal) > 1e-6) || (hasHoriz && !horizStop && std::abs(horizVal) > 1e-6)) {
        m_input.cancelPendingModifierTap();
    }
    const std::uint64_t scrollNowNs = currentMonotonicNs();
    recordPointerActivityForCursor(scrollNowNs, 0.0, 0.0);
    if (m_input.focusConfig().focusFollowsMouseMaxScrollAmount > 0.0) {
        const double delta =
            (hasVert && !vertStop ? std::abs(vertVal) : 0.0) + (hasHoriz && !horizStop ? std::abs(horizVal) : 0.0);
        if (delta > 0.0) {
            if (m_ffmScrollAccum == 0.0) {
                m_scrollOriginX = m_input.pointerX();
                m_scrollOriginY = m_input.pointerY();
            }
            m_ffmScrollAccum += delta;
            m_lastScrollNs = scrollNowNs;
        }
    }
    if (m_overviewDrag.active || isWorkspaceCubeActive() || isWorkspaceOverview3DActive()) {
        return;
    }
    const bool inOverviewStream =
        (m_workspaceStream.overviewActive || m_workspaceStream.mode == WorkspaceStreamMode::Overview);
    if (m_workspaceStream.overviewMenuView.isValid() && !m_sessionLocked) {
        // Nothing behind the open menu moves.
        const auto toMenu = [&](std::uint32_t axis, double value) {
            if (m_overlayInputHooks.onPointerAxis) {
                (void)m_overlayInputHooks.onPointerAxis(m_overlayInputHooks.userData, timeMs, axis, value,
                                                        m_input.pointerX(), m_input.pointerY());
            }
        };
        if (hasVert && !vertStop) {
            toMenu(WL_POINTER_AXIS_VERTICAL_SCROLL, vertVal);
        }
        if (hasHoriz && !horizStop) {
            toMenu(WL_POINTER_AXIS_HORIZONTAL_SCROLL, horizVal);
        }
        return;
    }
    if (inOverviewStream) {
        double layerLx = 0.0;
        double layerLy = 0.0;
        if (!topOrOverlayLayerSurfaceAt(m_input.pointerX(), m_input.pointerY(), layerLx, layerLy).isValid()) {
            (void)scrollOverviewAt(m_input.pointerX(), m_input.pointerY(), hasHoriz && !horizStop ? horizVal : 0.0,
                                   hasVert && !vertStop ? vertVal : 0.0,
                                   /*isSmooth=*/source != WL_POINTER_AXIS_SOURCE_WHEEL);
            return;
        }
    }
    if (!inOverviewStream && !m_sessionLocked && !m_wlSeat.isPointerLocked()
        && m_interactiveGrab.kind == InteractiveGrabKind::None && !m_wlDataDevice.isDragActive()
        && m_overlayInputHooks.onPointerAxis) {
        bool consumed = false;
        if (hasVert && !vertStop
            && m_overlayInputHooks.onPointerAxis(m_overlayInputHooks.userData, timeMs, WL_POINTER_AXIS_VERTICAL_SCROLL,
                                                 vertVal, m_input.pointerX(), m_input.pointerY())) {
            consumed = true;
        }
        if (hasHoriz && !horizStop
            && m_overlayInputHooks.onPointerAxis(m_overlayInputHooks.userData, timeMs,
                                                 WL_POINTER_AXIS_HORIZONTAL_SCROLL, horizVal, m_input.pointerX(),
                                                 m_input.pointerY())) {
            consumed = true;
        }
        if (consumed) {
            enterPointerOverOverlay(timeMs);
            return;
        }
        m_pointerOverOverlay = false;
    }
    if (!inOverviewStream && !m_sessionLocked && !m_wlSeat.isPointerLocked()
        && m_interactiveGrab.kind == InteractiveGrabKind::None) {
        std::uint64_t portalId = 0;
        bool portalResize = false;
        if (hitTestPortalMirror(m_input.pointerX(), m_input.pointerY(), portalId, portalResize)) {
            return;
        }
    }
    if (m_pointerOverOverlay) {
        return;
    }
    const bool scrollInhibited = isShortcutsInhibitedEffective();
    if (hasVert && !vertStop && std::abs(vertVal) > 1e-6) {
        const WheelDirection dir = (vertVal < 0.0) ? WheelDirection::Up : WheelDirection::Down;
        if (m_input.interceptPointerWheel(dir, scrollInhibited, m_sessionLocked)
            || (!inOverviewStream && tryHandleTitlebarWheel(vertVal))) {
            hasVert = false;
        }
    }
    if (hasHoriz && !horizStop && std::abs(horizVal) > 1e-6) {
        const WheelDirection dir = (horizVal < 0.0) ? WheelDirection::Left : WheelDirection::Right;
        if (m_input.interceptPointerWheel(dir, scrollInhibited, m_sessionLocked)) {
            hasHoriz = false;
        }
    }
    if (!hasVert && !hasHoriz) {
        return;
    }
    const float factor = activePointerScrollFactor();
    const auto scaleV120 = [factor](std::int32_t v120) noexcept -> std::int32_t {
        if (v120 == 0 || std::abs(factor - 1.0f) <= 1e-4f) {
            return v120;
        }
        const double raw = static_cast<double>(v120) * static_cast<double>(factor);
        std::int32_t out = static_cast<std::int32_t>(std::clamp<long long>(
            std::llround(raw), std::numeric_limits<std::int32_t>::min(), std::numeric_limits<std::int32_t>::max()));
        return out == 0 ? (v120 > 0 ? 1 : -1) : out;
    };
    m_wlSeat.sendPointerAxisSource(source);
    if (hasVert) {
        if (vertStop) {
            m_wlSeat.sendPointerAxisStop(timeMs, WL_POINTER_AXIS_VERTICAL_SCROLL);
        } else {
            if (hasVertV120) {
                m_wlSeat.sendPointerAxisValue120(WL_POINTER_AXIS_VERTICAL_SCROLL, scaleV120(vertV120));
            }
            m_wlSeat.sendPointerAxis(timeMs, WL_POINTER_AXIS_VERTICAL_SCROLL, vertVal * static_cast<double>(factor));
        }
    }
    if (hasHoriz) {
        if (horizStop) {
            m_wlSeat.sendPointerAxisStop(timeMs, WL_POINTER_AXIS_HORIZONTAL_SCROLL);
        } else {
            if (hasHorizV120) {
                m_wlSeat.sendPointerAxisValue120(WL_POINTER_AXIS_HORIZONTAL_SCROLL, scaleV120(horizV120));
            }
            m_wlSeat.sendPointerAxis(timeMs, WL_POINTER_AXIS_HORIZONTAL_SCROLL, horizVal * static_cast<double>(factor));
        }
    }
    m_wlSeat.sendPointerFrame();
}

void Compositor::injectPointerFrame()
{
    if (m_pointerOverOverlay) {
        return;
    }
    m_wlSeat.sendPointerFrame();
}

bool Compositor::isKeyOverviewConsumed(std::uint32_t evdevKeycode) const noexcept
{
    for (std::uint8_t i = 0; i < m_overviewConsumedKeyCount; ++i) {
        if (m_overviewConsumedKeys[i] == evdevKeycode) {
            return true;
        }
    }
    return false;
}

bool Compositor::isShortcutsInhibitedEffective() const noexcept
{
    if (m_workspaceStream.overviewActive && !isTopOrOverlayLayerKeyboardFocused()) {
        return false;
    }
    return m_wlSeat.isShortcutsInhibited(m_input.keyboardFocus());
}

bool Compositor::isTopOrOverlayLayerKeyboardFocused() const noexcept
{
    auto isVisibleTopOrOverlayLayer = [&](SurfaceId surf) noexcept -> bool {
        if (!surf.isValid()) {
            return false;
        }
        const SurfaceHot* const sh = m_surfaces.hot(surf);
        if (!sh || sh->role != SurfaceRole::LayerSurface || !sh->layerSurface.isValid()) {
            return false;
        }
        const LayerSurfaceHot* const lh = m_layerSurfaces.hot(sh->layerSurface);
        if (!lh || lh->closed || lh->keyboardInteractivity == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE) {
            return false;
        }
        if (lh->layer != ZWLR_LAYER_SHELL_V1_LAYER_TOP && lh->layer != ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY) {
            return false;
        }
        bool isBackdrop = false;
        bool hideInOverview = false;
        return resolveLayerOverviewRule(surf, isBackdrop, hideInOverview) && !isBackdrop && !hideInOverview;
    };

    if (const SurfaceId excl = exclusiveLayerKeyboardTarget(); excl.isValid() && isVisibleTopOrOverlayLayer(excl)) {
        return true;
    }
    return isVisibleTopOrOverlayLayer(m_input.keyboardFocus());
}

bool Compositor::handleOverviewKey(std::uint32_t evdevKeycode, std::uint32_t keysym, std::uint32_t mods)
{
    if (!m_workspaceStream.overviewActive || m_sessionLocked) {
        return false;
    }

    constexpr std::uint32_t kEvdevEsc = 1;
    constexpr std::uint32_t kEvdev1 = 2;
    constexpr std::uint32_t kEvdev9 = 10;
    constexpr std::uint32_t kEvdevTab = 15;
    constexpr std::uint32_t kEvdevEnter = 28;
    constexpr std::uint32_t kEvdevSpace = 57;
    constexpr std::uint32_t kEvdevKpEnter = 96;
    constexpr std::uint32_t kEvdevUp = 103;
    constexpr std::uint32_t kEvdevLeft = 105;
    constexpr std::uint32_t kEvdevRight = 106;
    constexpr std::uint32_t kEvdevDown = 108;
    constexpr std::uint32_t kEvdevPageUp = 104;
    constexpr std::uint32_t kEvdevPageDown = 109;

    const OutputId focusOut = overviewFocusOutput();
    const std::vector<WorkspaceId> outWorkspaces = workspacesForOutput(focusOut);

    if (m_workspaceStream.overviewMenuView.isValid()) {
        // The menu is open, but its window comes with the next frame and takes the keys only then.
        if (keysym == XKB_KEY_Escape || evdevKeycode == kEvdevEsc) {
            closeOverviewMenu();
        }
        return true;
    }

    if (keysym == XKB_KEY_Escape || evdevKeycode == kEvdevEsc) {
        dismissOverview();
        return true;
    }

    // Return, KP_Enter and Space go to the selected window, or to the selected workspace when it has no window.
    if (keysym == XKB_KEY_Return || keysym == XKB_KEY_KP_Enter || keysym == XKB_KEY_space
        || (keysym == XKB_KEY_NoSymbol
            && (evdevKeycode == kEvdevEnter || evdevKeycode == kEvdevKpEnter || evdevKeycode == kEvdevSpace))) {
        const OutputId output = overviewCursorOutput();
        const OverviewSections sections = overviewSections(output);
        openFromOverview(sections.selected < sections.workspaces.size() ? sections.workspaces[sections.selected]
                                                                        : WorkspaceId{},
                         output, sections.selectedView);
        return true;
    }

    // F2 gives the highlighted workspace a name.
    constexpr std::uint32_t kEvdevF2 = 60;
    if (mods == ModNone && (keysym == XKB_KEY_F2 || (keysym == XKB_KEY_NoSymbol && evdevKeycode == kEvdevF2))) {
        const WorkspaceId selected = m_workspaceStream.overviewSelectedWorkspace;
        setOverviewRenamedWorkspace(m_workspaces.alive(selected) ? selected : activeWorkspaceForOutput(focusOut));
        return true;
    }

    // Menu opens the menu of the selected window.
    constexpr std::uint32_t kEvdevCompose = 127;
    if (mods == ModNone && (keysym == XKB_KEY_Menu || (keysym == XKB_KEY_NoSymbol && evdevKeycode == kEvdevCompose))) {
        const OutputId output = overviewCursorOutput();
        const OverviewSections sections = overviewSections(output);
        const RectI& picture = sections.layout.picture;
        const RectI& area = sections.layout.area;
        std::int32_t x = picture.x + picture.width / 2;
        std::int32_t y = picture.y + picture.height / 2;
        if (const auto window = std::ranges::find(sections.windows, sections.selectedView, &OverviewWindow::view);
            window != sections.windows.end() && !area.isEmpty()) {
            const RectI frame = sections.shownFrame(*window);
            const double zoom = static_cast<double>(picture.width) / area.width;
            x = picture.x + static_cast<std::int32_t>(std::lround((frame.x - area.x + frame.width / 2.0) * zoom));
            y = picture.y + static_cast<std::int32_t>(std::lround((frame.y - area.y + frame.height / 3.0) * zoom));
        }
        openOverviewMenu(output, sections.selectedView, x, y);
        return true;
    }

    // Number keys 1-9 (with no modifiers) jump directly to workspace 1-9 and close overview.
    if (mods == ModNone) {
        std::size_t numIdx = std::string::npos;
        if (keysym >= XKB_KEY_1 && keysym <= XKB_KEY_9) {
            numIdx = static_cast<std::size_t>(keysym - XKB_KEY_1);
        } else if (keysym == XKB_KEY_NoSymbol && evdevKeycode >= kEvdev1 && evdevKeycode <= kEvdev9) {
            numIdx = static_cast<std::size_t>(evdevKeycode - kEvdev1);
        }
        if (numIdx != std::string::npos) {
            if (numIdx < outWorkspaces.size()) {
                const WorkspaceId targetWs = outWorkspaces[numIdx];
                m_workspaceStream.overviewSelectedWorkspace = targetWs;
                (void)activateWorkspace(targetWs);
                setWorkspaceOverview(false);
            }
            return true;
        }
    }

    if (outWorkspaces.empty()) {
        return true;
    }
    // A key shows the cursor, also when the pointer selected something before.
    m_workspaceStream.overviewKeyIsLast = true;
    if (!std::exchange(m_workspaceStream.overviewShowsCursor, true)) {
        damageAllOutputs();
    }

    const bool isShiftTab = (keysym == XKB_KEY_ISO_Left_Tab)
        || ((keysym == XKB_KEY_Tab || (keysym == XKB_KEY_NoSymbol && evdevKeycode == kEvdevTab))
            && (mods & ModShift) != 0);
    const bool isTab =
        !isShiftTab && (keysym == XKB_KEY_Tab || (keysym == XKB_KEY_NoSymbol && evdevKeycode == kEvdevTab));
    const bool isRight = (keysym == XKB_KEY_Right || (keysym == XKB_KEY_NoSymbol && evdevKeycode == kEvdevRight));
    const bool isLeft = (keysym == XKB_KEY_Left || (keysym == XKB_KEY_NoSymbol && evdevKeycode == kEvdevLeft));
    const bool isDown = (keysym == XKB_KEY_Down || (keysym == XKB_KEY_NoSymbol && evdevKeycode == kEvdevDown));
    const bool isUp = (keysym == XKB_KEY_Up || (keysym == XKB_KEY_NoSymbol && evdevKeycode == kEvdevUp));

    const bool isNext = keysym == XKB_KEY_Next || (keysym == XKB_KEY_NoSymbol && evdevKeycode == kEvdevPageDown);
    const bool isPrior = keysym == XKB_KEY_Prior || (keysym == XKB_KEY_NoSymbol && evdevKeycode == kEvdevPageUp);

    if (isTab || isShiftTab) {
        // The controls are for the workspace of their output.
        if (const OverviewSections sections = overviewSections(focusOut);
            sections.selected < sections.workspaces.size()) {
            selectOverviewWorkspace(sections.workspaces[sections.selected]);
        }
        setOverviewControlsFocus(focusOut, isShiftTab);
    } else if (isRight) {
        moveOverviewSelection(WorkspaceDirection::Right);
    } else if (isLeft) {
        moveOverviewSelection(WorkspaceDirection::Left);
    } else if (isDown) {
        moveOverviewSelection(WorkspaceDirection::Down);
    } else if (isUp) {
        moveOverviewSelection(WorkspaceDirection::Up);
    } else if (isNext) {
        navigateOverviewSelection(WorkspaceDirection::Right);
    } else if (isPrior) {
        navigateOverviewSelection(WorkspaceDirection::Left);
    }
    return true;
}

void Compositor::injectKey(std::uint32_t timeMs, std::uint32_t evdevKeycode, bool pressed, bool fromVirtualKeyboard)
{
    const UserAct userActs(*this);
    if (fromVirtualKeyboard) {
        notifyUserActivity(pressed ? UserActivity::Input : UserActivity::Other);
        // Virtual keyboard keys (including keys forwarded by an input method during an active
        // keyboard grab) are deduplicated per virtual keyboard in WlSeatGlobal::vkbKey and
        // bypass physical m_input key tracking and the IM grab to prevent drops and loops.
        const bool modsChanged =
            !m_textInputMethod.isKeyGrabbed(evdevKeycode) && m_input.keymap().updateKey(evdevKeycode, pressed);
        m_wlSeat.sendKey(timeMs, evdevKeycode, pressed);
        if (modsChanged) {
            m_wlSeat.sendModifiers(m_input.keymap().wireState());
            if (m_overviewDrag.dragging) {
                damageAllOutputs();
            }
        }
        return;
    }

    if (!m_input.trackKeyState(evdevKeycode, pressed)) {
        return;
    }
    notifyUserActivity(pressed ? UserActivity::Input : UserActivity::Other);
    if (pressed && m_input.cursorConfig().hideWhenTyping && !isModifierEvdevKeycode(evdevKeycode)
        && !m_cursorHiddenByTyping) {
        m_cursorWasVisibleBeforeAutoHide = m_cursorWasVisibleBeforeAutoHide || m_cursor.visible;
        m_cursorHiddenByTyping = true;
        notifyCursorChanged();
    }

    // Pressing Escape (evdev KEY_ESC = 1) cancels an active interactive move/resize grab.
    constexpr std::uint32_t kEvdevKeyEsc = 1;
    if (pressed && evdevKeycode == kEvdevKeyEsc && m_interactiveGrab.kind != InteractiveGrabKind::None) {
        m_input.cancelPendingModifierTap();
        endInteractiveGrab(/*cancelled=*/true);
        return;
    }

    // Resolve keysym and UTF-8 text against the pre-key modifier state (for key events)
    // before updating modifier state.
    char utf8Buf[32];
    std::uint32_t keysym = 0;
    const std::size_t utf8Len = m_input.keymap().lookupKeyUtf8(evdevKeycode, keysym, utf8Buf, sizeof(utf8Buf));
    const std::uint32_t modsBefore = m_input.keymap().activeModifiers();

    // Dispatch keybinds (allowWhenLocked / inhibitBypass / repeat / onRelease / submaps handled in InputManager).
    // On release, update XKB modifier state before running release/modifier-tap binds so any focus change
    // delivers a clean wl_keyboard.enter + modifiers snapshot without the just-released key.
    const SurfaceId focusBefore = m_input.keyboardFocus();
    const bool inhibited = isShortcutsInhibitedEffective();
    bool consumed = false;
    bool modsChanged = false;
    if (!pressed) {
        modsChanged = m_input.keymap().updateKey(evdevKeycode, false);
        if (modsChanged) {
            m_input.syncKeybindRepeatModifiers();
            if (m_windowSwitch.active
                && (m_input.keymap().activeModifiers() & m_windowSwitch.heldMods) != m_windowSwitch.heldMods) {
                endWindowSwitch(true);
            }
        }
        consumed = m_input.interceptKey(evdevKeycode, false, inhibited, m_sessionLocked, currentMonotonicNs());
        if (m_globalShortcuts.handleKeyRelease(evdevKeycode, static_cast<std::uint64_t>(timeMs))) {
            consumed = true;
        }
    } else {
        // While the user chooses a window, no key goes to an app and no other bind runs.
        const bool switching = m_windowSwitch.active && !isModifierEvdevKeycode(evdevKeycode);
        if (switching) {
            m_input.suppressKey(evdevKeycode);
            handleWindowSwitchKey(evdevKeycode, modsBefore, currentMonotonicNs());
            consumed = true;
        } else {
            consumed = m_input.interceptKey(evdevKeycode, true, inhibited, m_sessionLocked, currentMonotonicNs());
        }
        if (!consumed && !m_sessionLocked && !inhibited && m_input.activeSubmap().empty()
            && m_interactiveGrab.kind == InteractiveGrabKind::None && !hasExclusiveOverlayKeyboard()
            && !exclusiveLayerKeyboardTarget().isValid() && !m_workspaceStream.overviewActive) {
            std::uint32_t baseSym = 0;
            std::uint32_t stateSym = 0;
            m_input.keymap().lookupMatchKeysyms(evdevKeycode, baseSym, stateSym);
            if (m_globalShortcuts.canHandleKeyPress(evdevKeycode, modsBefore, baseSym, stateSym)) {
                m_input.suppressKey(evdevKeycode);
                consumed = m_globalShortcuts.handleKeyPress(evdevKeycode, modsBefore, baseSym, stateSym,
                                                            static_cast<std::uint64_t>(timeMs));
            }
        }
        modsChanged = m_input.keymap().updateKey(evdevKeycode, true);
        if (modsChanged) {
            m_input.syncKeybindRepeatModifiers();
        }
    }

    if (modsChanged && m_overviewDrag.dragging) {
        // Shift changes what the drop does, and the card of the window shows that.
        damageAllOutputs();
    }

    bool overlayConsumed = false;
    if (!consumed && !m_sessionLocked && m_overlayInputHooks.hasExclusiveKeyboard && m_overlayInputHooks.onKey
        && m_overlayInputHooks.hasExclusiveKeyboard(m_overlayInputHooks.userData)) {
        if (pressed && m_workspaceStream.overviewActive && !isKeyOverviewConsumed(evdevKeycode)
            && m_overviewConsumedKeyCount < m_overviewConsumedKeys.size()) {
            // The key can give a window the focus, and the window must not hear of it.
            m_overviewConsumedKeys[m_overviewConsumedKeyCount++] = evdevKeycode;
        }
        overlayConsumed = m_overlayInputHooks.onKey(m_overlayInputHooks.userData, timeMs, evdevKeycode, keysym,
                                                    modsBefore, std::string_view(utf8Buf, utf8Len), pressed);
    }

    bool overviewConsumed = false;
    if (!pressed) {
        for (std::uint8_t i = 0; i < m_overviewConsumedKeyCount; ++i) {
            if (m_overviewConsumedKeys[i] == evdevKeycode) {
                m_overviewConsumedKeys[i] = m_overviewConsumedKeys[m_overviewConsumedKeyCount - 1];
                --m_overviewConsumedKeyCount;
                overviewConsumed = true;
                break;
            }
        }
    }
    if (pressed && !consumed && !overlayConsumed && !m_sessionLocked && m_workspaceStream.overviewActive
        && !isTopOrOverlayLayerKeyboardFocused()) {
        // Record before handleOverviewKey so any focus change (wl_keyboard.enter) excludes this key.
        if (!isKeyOverviewConsumed(evdevKeycode) && m_overviewConsumedKeyCount < m_overviewConsumedKeys.size()) {
            m_overviewConsumedKeys[m_overviewConsumedKeyCount++] = evdevKeycode;
        }
        if (!isModifierEvdevKeycode(evdevKeycode)) {
            (void)handleOverviewKey(evdevKeycode, keysym, modsBefore);
        }
        overviewConsumed = true;
    }

    const bool skipReleaseAfterFocusChange = (!pressed && m_input.keyboardFocus() != focusBefore);
    if (!consumed && !overlayConsumed && !overviewConsumed && !skipReleaseAfterFocusChange) {
        const bool grabbed = m_textInputMethod.forwardKeyToGrab(timeMs, evdevKeycode, pressed);
        if (!grabbed) {
            m_wlSeat.sendKey(timeMs, evdevKeycode, pressed);
        } else if (pressed) {
            m_wlSeat.recordPressFor(m_input.keyboardFocus());
        }
    }
    if (skipReleaseAfterFocusChange && m_textInputMethod.isKeyGrabbed(evdevKeycode)) {
        // The new client never had the key, but the input method did.
        (void)m_textInputMethod.forwardKeyToGrab(timeMs, evdevKeycode, false);
        if (modsChanged) {
            (void)m_textInputMethod.forwardModifiersToGrab(m_input.keymap().wireState());
        }
    }
    if (modsChanged && !skipReleaseAfterFocusChange) {
        const XkbModifierWireState mods = m_input.keymap().wireState();
        const bool grabbedMods = m_textInputMethod.forwardModifiersToGrab(mods);
        if (!grabbedMods) {
            m_wlSeat.sendModifiers(mods);
        }
    }
}

void Compositor::injectKeyRepeat(std::uint32_t timeMs, std::uint32_t evdevKeycode)
{
    const UserAct userActs(*this);
    const auto& pressed = m_input.pressedKeys();
    if (std::find(pressed.begin(), pressed.end(), evdevKeycode) == pressed.end()) {
        return;
    }
    if (m_input.isKeySuppressed(evdevKeycode) || isKeyOverviewConsumed(evdevKeycode)
        || m_textInputMethod.isKeyGrabbed(evdevKeycode)) {
        return;
    }
    m_wlSeat.sendKeyRepeat(timeMs, evdevKeycode);
}

void Compositor::reconcileGlobalShortcutConflicts()
{
    m_globalShortcuts.reconcileCompositorConflicts(currentMonotonicNs() / 1'000'000ULL);
}

void Compositor::injectSwitchToggle(SwitchEventKind ev)
{
    if (ev != SwitchEventKind::LidClose) {
        notifyUserActivity();
    }
    (void)m_input.dispatchSwitchEvent(ev, m_sessionLocked);
}

void Compositor::handleBindAction(void* userData, std::string_view action)
{
    if (auto* const self = static_cast<Compositor*>(userData)) {
        (void)self->executeBindAction(action);
    }
}

std::expected<bool, BindActionError> Compositor::executeBindAction(std::string_view action)
{
    const UserAct userActs(*this);
    const auto parsed = parseBindAction(action);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    return runBindAction(*parsed);
}

bool Compositor::setKeyboardLayout(std::uint32_t group)
{
    if (group >= m_input.keymap().layoutCount() || !m_input.keymap().setActiveGroup(group)) {
        return false;
    }
    const XkbModifierWireState mods = m_input.keymap().wireState();
    if (!m_textInputMethod.forwardModifiersToGrab(mods)) {
        m_wlSeat.sendModifiers(mods);
    }
    m_display.flushClients();
    return true;
}

bool Compositor::stepKeyboardLayout(int step)
{
    const auto count = static_cast<std::int64_t>(m_input.keymap().layoutCount());
    if (count < 2) {
        return false;
    }
    const auto from = static_cast<std::int64_t>(m_input.keymap().wireState().group);
    return setKeyboardLayout(static_cast<std::uint32_t>(((from + step) % count + count) % count));
}

std::expected<bool, BindActionError> Compositor::runLayoutModeAction(std::string_view argument)
{
    std::optional<WorkspaceLayoutMode> mode;
    std::string_view script;
    if (!argument.empty()) {
        const std::size_t space = argument.find(' ');
        WorkspaceLayoutMode parsed = WorkspaceLayoutMode::Default;
        if (!parseWorkspaceLayoutMode(argument.substr(0, space), parsed)) {
            return std::unexpected(BindActionError::BadArgument);
        }
        mode = parsed;
        if (space != std::string_view::npos) {
            script = trimAscii(argument.substr(space + 1));
        }
    }
    const OutputId output = layoutModeOutput();
    const WorkspaceId workspace = activeWorkspaceForOutput(output);
    if (!workspace.isValid()) {
        return std::unexpected(BindActionError::NoWorkspace);
    }
    if (m_placementObserver.onLayoutModeKey) {
        switch (m_placementObserver.onLayoutModeKey(m_placementObserver.userData, workspace, output,
                                                    mode ? &*mode : nullptr, script)) {
        case LayoutModeKeyResult::NotRunning:
            break;
        case LayoutModeKeyResult::Unchanged:
            return false;
        case LayoutModeKeyResult::Changed:
            return true;
        case LayoutModeKeyResult::Refused:
            return std::unexpected(BindActionError::Refused);
        case LayoutModeKeyResult::NotSaved:
            return std::unexpected(BindActionError::Failed);
        }
    }
    const WorkspaceLayoutMode modeBefore = workspaceLayoutMode(workspace);
    const std::string scriptBefore(workspaceLayoutScriptId(workspace));
    if (!(mode ? setWorkspaceLayoutMode(workspace, *mode, script) : cycleWorkspaceLayoutMode(workspace))) {
        return std::unexpected(BindActionError::Refused);
    }
    return workspaceLayoutMode(workspace) != modeBefore || workspaceLayoutScriptId(workspace) != scriptBefore;
}

Compositor::ShownState Compositor::shownState() const
{
    ShownState state{.workspace = m_activeWorkspace, .tags = m_globalActiveTagMask, .outputs = {}};
    for (const OutputId id : m_outputs.ids()) {
        state.outputs.emplace_back(activeWorkspaceForOutput(id), m_outputs.hot(id)->activeTagMask);
    }
    return state;
}

Compositor::ViewPlace Compositor::viewPlace(ViewId view) const
{
    const ViewHot* const hot = m_views.hot(view);
    return hot ? ViewPlace{hot->workspace, hot->output, hot->hasPinnedWorkspaces} : ViewPlace{};
}

std::expected<bool, BindActionError> Compositor::runWindowAction(BindActionVerb verb, ViewId view)
{
    const TabGroupId group = m_views.hot(view)->tabGroup;
    switch (verb) {
    case BindActionVerb::Close:
        closeView(view);
        return true;
    case BindActionVerb::Maximize: {
        const bool before = isViewMaximized(view);
        (void)setViewMaximized(view, !before);
        return isViewMaximized(view) != before;
    }
    case BindActionVerb::Fullscreen: {
        const bool before = isViewFullscreen(view);
        (void)setViewFullscreen(view, !before);
        return isViewFullscreen(view) != before;
    }
    case BindActionVerb::Minimize:
        return setViewMinimized(view, true);
    case BindActionVerb::ToggleFloating: {
        const bool before = m_views.hot(view)->floating;
        (void)setViewFloating(view, !before);
        const ViewHot* const after = m_views.hot(view);
        return after && after->floating != before;
    }
    case BindActionVerb::MoveToWorkspaceNext:
    case BindActionVerb::MoveToWorkspacePrev: {
        // The window can also go to the shown workspace that is its home already.
        const ShownState shownBefore = shownState();
        const ViewPlace before = viewPlace(view);
        moveActiveViewToAdjacentWorkspace(verb == BindActionVerb::MoveToWorkspaceNext ? WorkspaceDirection::Right
                                                                                      : WorkspaceDirection::Left);
        return viewPlace(view) != before || shownState() != shownBefore;
    }
    case BindActionVerb::TabGroupCreate:
        return !group.isValid() && createTabGroup(view).isValid();
    case BindActionVerb::TabGroupNext:
    case BindActionVerb::TabGroupPrev:
        if (!group.isValid()) {
            return std::unexpected(BindActionError::NoTabGroup);
        }
        return cycleTabInGroup(group, verb == BindActionVerb::TabGroupNext ? 1 : -1);
    case BindActionVerb::TabGroupUngroup:
        if (!group.isValid()) {
            return std::unexpected(BindActionError::NoTabGroup);
        }
        return removeViewFromTabGroup(view);
    case BindActionVerb::TogglePip:
        if (!togglePortalMirror(view)) {
            return std::unexpected(BindActionError::Failed);
        }
        return true;
    case BindActionVerb::TogglePrivate:
        return setViewPrivate(view, !isViewPrivate(view));
    default:
        return std::unexpected(BindActionError::Unknown);
    }
}

std::expected<bool, BindActionError> Compositor::runBindAction(const ParsedBindAction& action)
{
    if (!action.info) {
        if (m_sessionLocked) {
            return std::unexpected(BindActionError::SessionLocked);
        }
        if (!m_pluginActionInvoker || !m_pluginActionInvoker(action.plugin, action.pluginAction, action.argument)) {
            return std::unexpected(BindActionError::Failed);
        }
        return true;
    }
    const BindActionInfo& info = *action.info;
    if (m_sessionLocked && !info.allowedWhenLocked) {
        return std::unexpected(BindActionError::SessionLocked);
    }
    const ViewId view = activeView();
    if (info.needsWindow && !m_views.hot(view)) {
        return std::unexpected(BindActionError::NoWindow);
    }
    const auto runHook = [this](bool (*hook)(void*)) -> std::expected<bool, BindActionError> {
        if (!hook || !hook(m_bindActionHooks.userData)) {
            return std::unexpected(BindActionError::Failed);
        }
        return true;
    };
    const auto changesZoom = [this](void (Compositor::*zoom)()) {
        const float before = m_accessibility.zoomFactor;
        (this->*zoom)();
        return m_accessibility.zoomFactor != before;
    };
    const auto stepsWorkspace = [this](WorkspaceDirection direction) {
        const ShownState before = shownState();
        (void)stepWorkspace(direction);
        return shownState() != before;
    };
    const auto switchesWindow = [this, view](int step, bool isSameApp) {
        const SurfaceId keyboard = m_input.keyboardFocus();
        // The switch stays open while the user holds a modifier. Without one, it ends at once.
        return stepWindowSwitch(step, isSameApp)
            && (windowSwitch().active || activeView() != view || m_input.keyboardFocus() != keyboard);
    };
    const auto changesTags = [this](auto&& change) -> std::expected<bool, BindActionError> {
        const ShownState before = shownState();
        if (!change(defaultWorkspaceOutput())) {
            return std::unexpected(BindActionError::Failed);
        }
        return shownState() != before;
    };
    const auto changesSubmap = [this](std::string_view name) {
        const std::string before = m_input.activeSubmap();
        m_input.setActiveSubmap(std::string(name));
        return m_input.activeSubmap() != before;
    };
    const auto numberedWorkspace = [this, &action]() {
        std::uint32_t number = 0;
        for (const char ch : action.argument) {
            number = number * 10u + static_cast<std::uint32_t>(ch - '0');
        }
        return workspaceByNumber(number);
    };

    switch (info.verb) {
    case BindActionVerb::Close:
    case BindActionVerb::Maximize:
    case BindActionVerb::Fullscreen:
    case BindActionVerb::Minimize:
    case BindActionVerb::ToggleFloating:
    case BindActionVerb::MoveToWorkspaceNext:
    case BindActionVerb::MoveToWorkspacePrev:
    case BindActionVerb::TabGroupCreate:
    case BindActionVerb::TabGroupNext:
    case BindActionVerb::TabGroupPrev:
    case BindActionVerb::TabGroupUngroup:
    case BindActionVerb::TogglePip:
    case BindActionVerb::TogglePrivate:
        return runWindowAction(info.verb, view);
    case BindActionVerb::WorkspaceNext:
        return stepsWorkspace(WorkspaceDirection::Right);
    case BindActionVerb::WorkspacePrev:
        return stepsWorkspace(WorkspaceDirection::Left);
    case BindActionVerb::Workspace: {
        const WorkspaceId workspace = numberedWorkspace();
        if (!workspace.isValid()) {
            return std::unexpected(BindActionError::NoWorkspace);
        }
        const ShownState before = shownState();
        (void)activateWorkspace(workspace);
        return shownState() != before;
    }
    case BindActionVerb::MoveToWorkspace: {
        const WorkspaceId workspace = numberedWorkspace();
        if (!workspace.isValid()) {
            return std::unexpected(BindActionError::NoWorkspace);
        }
        const ViewPlace before = viewPlace(view);
        (void)moveViewToWorkspace(view, workspace);
        return viewPlace(view) != before;
    }
    case BindActionVerb::FocusLast:
        return focusLastView();
    case BindActionVerb::FocusNext:
        return focusAdjacentView(1);
    case BindActionVerb::FocusPrev:
        return focusAdjacentView(-1);
    case BindActionVerb::FocusDesktop:
        return focusDesktop();
    case BindActionVerb::SwitchWindows:
        return switchesWindow(1, false);
    case BindActionVerb::SwitchWindowsPrev:
        return switchesWindow(-1, false);
    case BindActionVerb::SwitchAppWindows:
        return switchesWindow(1, true);
    case BindActionVerb::SwitchAppWindowsPrev:
        return switchesWindow(-1, true);
    case BindActionVerb::Overview: {
        const bool before = isWorkspaceOverview();
        setWorkspaceOverview(!before);
        return isWorkspaceOverview() != before;
    }
    case BindActionVerb::LayoutModeNext:
    case BindActionVerb::LayoutMode:
        return runLayoutModeAction(action.argument);
    case BindActionVerb::TagClear:
        return changesTags([this](OutputId output) {
            clearActiveTags(output);
            return true;
        });
    case BindActionVerb::TagView:
        return changesTags([this, &action](OutputId output) {
            const std::array<std::string, 1> tags{normalizeTagName(action.argument)};
            return setActiveTags(tags, output);
        });
    case BindActionVerb::TagToggle:
        return changesTags([this, &action](OutputId output) {
            return toggleActiveTag(action.argument, output);
        });
    case BindActionVerb::FocusLeft:
        return focusViewInDirection(WorkspaceDirection::Left);
    case BindActionVerb::FocusRight:
        return focusViewInDirection(WorkspaceDirection::Right);
    case BindActionVerb::FocusUp:
        return focusViewInDirection(WorkspaceDirection::Up);
    case BindActionVerb::FocusDown:
        return focusViewInDirection(WorkspaceDirection::Down);
    case BindActionVerb::Scratchpad:
        if (!toggleScratchpad(action.argument)) {
            return std::unexpected(BindActionError::NoScratchpad);
        }
        return true;
    case BindActionVerb::ZoomIn:
        return changesZoom(&Compositor::zoomIn);
    case BindActionVerb::ZoomOut:
        return changesZoom(&Compositor::zoomOut);
    case BindActionVerb::ZoomReset:
        return changesZoom(&Compositor::resetZoom);
    case BindActionVerb::LayoutNext:
        return stepKeyboardLayout(1);
    case BindActionVerb::Lock: {
        const bool wasLocked = m_sessionLocked;
        const auto locked = runHook(m_bindActionHooks.onLock);
        return locked ? std::expected<bool, BindActionError>(!wasLocked) : locked;
    }
    case BindActionVerb::ReloadConfig:
        return runHook(m_bindActionHooks.onReloadConfig);
    case BindActionVerb::Submap:
        return changesSubmap(action.argument);
    case BindActionVerb::SubmapReset:
        return changesSubmap({});
    case BindActionVerb::Quit:
        return runHook(m_bindActionHooks.onQuit);
    }
    return std::unexpected(BindActionError::Unknown);
}

void Compositor::injectModifiers(std::uint32_t depressed, std::uint32_t latched, std::uint32_t locked,
                                 std::uint32_t group, bool fromVirtualKeyboard)
{
    if (fromVirtualKeyboard) {
        XkbModifierWireState mods;
        mods.depressed = depressed;
        mods.latched = latched;
        mods.locked = locked;
        mods.group = group;
        m_wlSeat.sendModifiers(mods);
        return;
    }
    if (m_input.keymap().updateMask(depressed, latched, locked, group)) {
        m_input.syncKeybindRepeatModifiers();
        const XkbModifierWireState mods = m_input.keymap().wireState();
        const bool grabbedMods = m_textInputMethod.forwardModifiersToGrab(mods);
        if (!grabbedMods) {
            m_wlSeat.sendModifiers(mods);
        }
    }
}

// ── Phase 6: Workspaces, View Commands, Transactions & Protocol Hooks ────────

OutputId Compositor::defaultWorkspaceOutput() const noexcept
{
    if (const ViewId activeVid = m_input.activeView(); activeVid.isValid()) {
        if (const ViewHot* const vh = m_views.hot(activeVid);
            vh && vh->output.isValid() && m_outputs.alive(vh->output)) {
            if (const OutputHot* const oh = m_outputs.hot(vh->output); oh && oh->enabled) {
                return vh->output;
            }
        }
    }
    for (const OutputId oid : m_outputs.ids()) {
        if (const OutputHot* const oh = m_outputs.hot(oid); oh && oh->enabled) {
            return oid;
        }
    }
    return m_outputs.empty() ? OutputId{} : m_outputs.ids().front();
}

OutputId Compositor::pointerOutput() const noexcept
{
    return outputAt(m_input.pointerX(), m_input.pointerY());
}

OutputId Compositor::outputAt(double globalX, double globalY) const noexcept
{
    const auto x = static_cast<std::int32_t>(std::floor(globalX));
    const auto y = static_cast<std::int32_t>(std::floor(globalY));
    for (const OutputId oid : m_outputs.ids()) {
        if (const OutputHot* const oh = m_outputs.hot(oid); oh && oh->enabled && oh->logicalGeometry.contains(x, y)) {
            return oid;
        }
    }
    return {};
}

OutputId Compositor::layoutModeOutput() const noexcept
{
    if (const ViewId activeVid = m_input.activeView(); activeVid.isValid()) {
        if (const ViewHot* const vh = m_views.hot(activeVid);
            vh && vh->output.isValid() && m_outputs.alive(vh->output)) {
            if (const OutputHot* const oh = m_outputs.hot(vh->output); oh && oh->enabled) {
                return vh->output;
            }
        }
    }
    if (const OutputId below = pointerOutput(); below.isValid()) {
        return below;
    }
    return defaultWorkspaceOutput();
}

void Compositor::putPointerAt(double globalX, double globalY)
{
    const OutputId before = activeOutput();
    // The keys of the overview can follow the pointer to another output. The overview draws its cursor there, and tells
    // a screen reader about it.
    const bool hasOverview = m_workspaceStream.overviewActive;
    const OutputId cursorOutput = hasOverview ? overviewCursorOutput() : OutputId{};
    m_input.setPointerPosition(globalX, globalY);
    if (hasOverview && overviewCursorOutput() != cursorOutput) {
        damageAllOutputs();
    }
    if (activeOutput() != before && m_placementObserver.onActiveOutputChanged) {
        m_placementObserver.onActiveOutputChanged(m_placementObserver.userData);
    }
}

void Compositor::damageSingleOutput(OutputId outputId) noexcept
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || !oh->enabled || oh->bitIndex >= 64) {
        return;
    }
    m_outputDamageRings[oh->bitIndex].addWhole();
    if (!isOutputHardwareSleeping(outputId, *oh)) {
        m_outputSchedulers[oh->bitIndex].markDamage();
        m_extImageCopyCapture.onOutputDamaged(outputId, oh->logicalGeometry);
    }
}

RectI Compositor::rectOnOutput(const RectI& rect, const OutputHot* source, const OutputHot& target) noexcept
{
    const RectI dst = target.logicalGeometry;
    const std::int32_t w = std::min(rect.width > 0 ? rect.width : dst.width / 2, dst.width);
    const std::int32_t h = std::min(rect.height > 0 ? rect.height : dst.height / 2, dst.height);
    const std::int32_t freeX = std::max<std::int32_t>(0, dst.width - w);
    const std::int32_t freeY = std::max<std::int32_t>(0, dst.height - h);
    if (!source || source->logicalGeometry.isEmpty() || rect.isEmpty()) {
        return {dst.x + freeX / 2, dst.y + freeY / 2, w, h};
    }
    return {dst.x + std::clamp(rect.x - source->logicalGeometry.x, 0, freeX),
            dst.y + std::clamp(rect.y - source->logicalGeometry.y, 0, freeY), w, h};
}

RectI Compositor::moveStateToOutput(ViewId viewId, OutputId source, OutputId target)
{
    ViewHot* const vh = m_views.hot(viewId);
    const OutputHot* const targetOh = m_outputs.hot(target);
    // A client state that is only a flag before the initial configure moves the view's own geometry. The initial
    // configure then places the state on the new output.
    if (!vh || !targetOh || (!vh->geometryIsState && isBeforeInitialConfigure(*vh))
        || (!isViewFullscreen(viewId) && !isViewMaximized(viewId))) {
        return {};
    }
    vh->fullscreenHomeOutput = {};
    for (RectI* const place : {&vh->preFullscreenGeometry, &vh->preMaximizedGeometry}) {
        // A client can ask for fullscreen on another output than that of its place.
        const OutputId placeOutput = enabledOutputAt(*place, source);
        if (!place->isEmpty() && placeOutput != target) {
            *place = rectOnOutput(*place, m_outputs.hot(placeOutput), *targetOh);
        }
    }
    return isViewFullscreen(viewId) ? targetOh->logicalGeometry : frameToContentGeometry(viewId, targetOh->workArea());
}

void Compositor::keepFullscreenOutput(ViewId viewId)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->fullscreenHomeOutput.isValid() || m_workspaceConfig.mode != WorkspaceSwitchMode::PerOutput) {
        return;
    }
    (void)moveStateToOutput(viewId, vh->fullscreenHomeOutput, vh->output);
    vh->fullscreenHomeOutput = {};
}

bool Compositor::setGeometryOnNewOutput(ViewId viewId, const RectI& geometry)
{
    if (!m_layoutTransactions.entryFor(viewId)) {
        return setViewGeometry(viewId, geometry, /*interactive=*/false);
    }
    // The layout is one of the output that the view leaves. It would take the view back when it completes.
    return releaseViewFromLayoutTransaction(viewId, geometry);
}

void Compositor::relocateViewGeometryToOutput(ViewId viewId, OutputId targetOutput)
{
    ViewHot* const vh = m_views.hot(viewId);
    const OutputHot* const dstOh = m_outputs.hot(targetOutput);
    if (!vh || !dstOh) {
        return;
    }
    const OutputId prevOutput = vh->output;
    vh->output = targetOutput;
    vh->outputChosen = !vh->mapped;
    if (!dstOh->logicalGeometry.isEmpty()) {
        const OutputHot* const srcOh = m_outputs.hot(prevOutput);
        const RectI stateGeom = moveStateToOutput(viewId, prevOutput, targetOutput);
        const bool clientChooses = stateGeom.isEmpty() && hasNoSizeYet(*vh);
        const RectI nextGeom = stateGeom.isEmpty() ? rectOnOutput(vh->geometry, srcOh, *dstOh) : stateGeom;
        if (clientChooses) {
            fitAtMapOnChosenOutput(*vh);
        } else if (vh->geometry != nextGeom || m_layoutTransactions.entryFor(viewId)) {
            const bool prevSuppress = m_suppressWorkspaceReconcile;
            m_suppressWorkspaceReconcile = true;
            (void)setGeometryOnNewOutput(viewId, nextGeom);
            m_suppressWorkspaceReconcile = prevSuppress;
            if (ViewHot* const refreshed = m_views.hot(viewId)) {
                refreshed->output = targetOutput;
            }
        }
    }
    if (prevOutput != targetOutput) {
        m_foreignToplevel.onViewUpdated(viewId);
    }
}

void Compositor::bringViewFromRemovedOutput(ViewId viewId, const RectI& removedGeometry, bool onlyNewOutput)
{
    ViewHot* const vh = m_views.hot(viewId);
    const OutputHot* const target = vh ? m_outputs.hot(vh->output) : nullptr;
    if (!target || target->logicalGeometry.isEmpty()) {
        return;
    }
    // An observer can have laid the view out again, and another output can cover the same area.
    // With onlyNewOutput, no other output counts. The place of a view that never had an output says nothing.
    const auto isLeftBehind = [this, onlyNewOutput, isFirst = removedGeometry.isEmpty(),
                               output = vh->output](const RectI& rect) noexcept {
        const OutputId at = enabledOutputAt(rect, OutputId{});
        return !rect.isEmpty() && (isFirst || (onlyNewOutput ? at != output : !at.isValid()));
    };
    const auto fitsNewOutput = [&](const RectI& rect) {
        // A place that was not on the output that went is right already.
        const bool wasThere = removedGeometry.contains(rect.x + rect.width / 2, rect.y + rect.height / 2);
        return !wasThere || target->logicalGeometry == removedGeometry
            ? rect
            : clampContentGeometryToUsableArea(viewId, rect, target->workArea());
    };
    for (RectI* const place : {&vh->preFullscreenGeometry, &vh->preMaximizedGeometry}) {
        if (isLeftBehind(*place)) {
            *place = placeOnOutput(viewId, *place, removedGeometry, *target);
        } else if (onlyNewOutput) {
            *place = fitsNewOutput(*place);
        }
    }
    const RectI waiting = takeWaitingPlace(viewId);
    // A layout that waits for the client and has a place on a live output moves the view itself.
    if (waiting.isEmpty() ? !isLeftBehind(vh->geometry) : !isLeftBehind(waiting)) {
        // The new output can cover the same area with another size.
        if (onlyNewOutput && waiting.isEmpty() && !m_layoutTransactions.entryFor(viewId)) {
            const RectI fitting = fitsNewOutput(vh->geometry);
            if (vh->geometryIsState || fitting != vh->geometry) {
                putViewOnOutput(viewId, fitting, *target);
            }
        }
        return;
    }
    putViewOnOutput(viewId, placeOnOutput(viewId, waiting.isEmpty() ? vh->geometry : waiting, removedGeometry, *target),
                    *target);
}

RectI Compositor::placeOnOutput(ViewId viewId, const RectI& place, const RectI& sourceGeometry,
                                const OutputHot& target) const noexcept
{
    OutputHot source;
    source.logicalGeometry = sourceGeometry;
    const RectI moved = rectOnOutput(place, &source, target);
    const RectI area = target.workArea();
    return area.isEmpty() ? moved : clampContentGeometryToUsableArea(viewId, moved, area);
}

void Compositor::putViewOnOutput(ViewId viewId, const RectI& place, const OutputHot& target)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return;
    }
    const RectI next = !vh->geometryIsState ? takeTabPlace(viewId, place)
        : isViewFullscreen(viewId)          ? target.logicalGeometry
                                            : frameToContentGeometry(viewId, target.workArea());
    const bool waitsForLayout = m_layoutTransactions.entryFor(viewId) != nullptr;
    if (waitsForLayout) {
        if (vh->geometryIsState) {
            storePlace(viewId, place);
        }
        (void)releaseViewFromLayoutTransaction(viewId, next);
        return;
    }
    // A view of the same size gets no configure, so a client that still chooses its size goes on with that.
    const bool sameSize = next.width == vh->geometry.width && next.height == vh->geometry.height;
    const std::uint32_t fitSerial = vh->fitAfterConfigureSerial;
    const bool fitAtInitial = vh->fitAtInitialConfigure;
    (void)setViewGeometry(viewId, next, /*interactive=*/false);
    if (ViewHot* const moved = m_views.hot(viewId); moved && sameSize) {
        moved->fitAfterConfigureSerial = fitSerial;
        moved->fitAtInitialConfigure = fitAtInitial;
    }
}

void Compositor::rememberOutputOfView(ViewId viewId, OutputId removed, const std::string& outputName,
                                      const RectI& outputGeometry, bool homeOnly)
{
    const ViewHot* const vh = m_views.hot(viewId);
    const OutputHot* const now = vh ? m_outputs.hot(vh->output) : nullptr;
    if (!vh || (!vh->mapped && !vh->minimized && now && now->enabled)) {
        return; // A view that maps later is placed on the output that it has then, so it only needs one that is on.
    }
    if (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput && vh->output.isValid()) {
        return; // The view stays with its workspace, on the output that took it.
    }
    if (const auto it = std::find_if(m_outputReturns.begin(), m_outputReturns.end(),
                                     [viewId](const OutputReturn& entry) {
                                         return entry.view == viewId;
                                     });
        it != m_outputReturns.end()) {
        if (it->refuge == removed) {
            // The view is a guest on the output that goes away now. It still goes back to its first output.
            it->refuge = vh->output;
            it->refugeGeometry = outputGeometry;
            it->homeOnly = it->homeOnly || homeOnly;
            return;
        }
        m_outputReturns.erase(it); // It was moved to the output that goes away now.
    }
    RectI place = takeWaitingPlace(viewId);
    if (!place.isEmpty() && enabledOutputAt(place, OutputId{}).isValid()) {
        return; // A layout moves it to another output already.
    }
    if (place.isEmpty()) {
        place = !vh->geometryIsState   ? vh->geometry
            : isViewFullscreen(viewId) ? vh->preFullscreenGeometry
                                       : vh->preMaximizedGeometry;
    }
    // A layout can have given a view that is fullscreen on another output a place there.
    const OutputHot* const placeOutput = homeOnly ? m_outputs.hot(enabledOutputAt(place, OutputId{})) : nullptr;
    m_outputReturns.push_back({.view = viewId,
                               .outputName = outputName,
                               .outputGeometry = placeOutput ? placeOutput->logicalGeometry : outputGeometry,
                               .placeFrame = tabFrameOf(viewId, place),
                               .refuge = vh->output,
                               .refugeGeometry = outputGeometry,
                               .homeOnly = homeOnly});
}

void Compositor::forgetOutputOfView(ViewId viewId) noexcept
{
    // The tabs of a group move together.
    const ViewHot* const vh = m_views.hot(viewId);
    const TabGroupId group = vh ? vh->tabGroup : TabGroupId{};
    std::erase_if(m_outputReturns, [&](const OutputReturn& entry) {
        const ViewHot* const other = m_views.hot(entry.view);
        return entry.view == viewId || (group.isValid() && other && other->tabGroup == group);
    });
}

void Compositor::shareOutputReturn(ViewId hiddenTab, ViewId shownTab)
{
    std::erase_if(m_outputReturns, [hiddenTab](const OutputReturn& entry) {
        return entry.view == hiddenTab;
    });
    const auto it = std::find_if(m_outputReturns.begin(), m_outputReturns.end(), [shownTab](const OutputReturn& entry) {
        return entry.view == shownTab;
    });
    if (it != m_outputReturns.end()) {
        OutputReturn shared = *it;
        shared.view = hiddenTab;
        m_outputReturns.push_back(std::move(shared));
    }
}

void Compositor::returnViewsToOutput(OutputId id)
{
    const OutputHot* const oh = m_outputs.hot(id);
    const OutputCold* const oc = m_outputs.cold(id);
    if (m_shuttingDown || !oh || !oc || !oh->enabled) {
        return;
    }
    const bool perOutput = m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput;
    const OutputHot target = *oh;
    const std::string name = oc->name;
    const bool moves =
        m_interactiveGrab.kind == InteractiveGrabKind::Move || m_interactiveGrab.kind == InteractiveGrabKind::Resize;
    const ViewId grabbedView = m_interactiveGrab.view;
    const ViewHot* const grabbedHot = m_views.hot(grabbedView);
    const TabGroupId grabbedGroup = grabbedHot ? grabbedHot->tabGroup : TabGroupId{};
    // The observers can move views, so the entries are taken out first.
    std::vector<OutputReturn> entries;
    std::swap(entries, m_outputReturns);
    // A view that opened while no output was on has none to go back to, so it takes this one.
    for (const ViewId viewId : m_views.ids()) {
        const ViewHot* const vh = m_views.hot(viewId);
        if (vh && !vh->output.isValid() && !std::ranges::contains(entries, viewId, &OutputReturn::view)) {
            entries.emplace_back().view = viewId;
        }
    }
    const bool wasMoving = std::exchange(m_isMovingViewsForOutput, true);
    for (OutputReturn& entry : entries) {
        ViewHot* const vh = m_views.hot(entry.view);
        const OutputHot* const now = vh ? m_outputs.hot(vh->output) : nullptr;
        const bool homeless = vh && vh->output == entry.refuge && (!now || !now->enabled);
        const bool grabbed =
            vh && moves && (entry.view == grabbedView || (grabbedGroup.isValid() && vh->tabGroup == grabbedGroup));
        if (grabbed && vh->output.isValid()) {
            m_outputReturns.push_back(std::move(entry)); // The end of the grab decides, wherever the view is now.
            continue;
        }
        // A client can make the view fullscreen on another output while it waits.
        const bool isGuest = vh && vh->fullscreenHomeOutput.isValid() && vh->fullscreenHomeOutput == entry.refuge
            && vh->output.isValid();
        if (!vh || (vh->output != entry.refuge && !isGuest)) {
            continue; // Something else moved the view since.
        }
        if (perOutput) {
            // The workspaces of a removed output stay on the output that took them, and their windows stay with them.
            // So only a view that had no output left gets one, that of its workspace.
            const WorkspaceHot* const workspace = m_workspaces.hot(vh->workspace);
            if (vh->output.isValid()) {
                continue;
            }
            if (workspace && workspace->output.isValid() && workspace->output != id) {
                m_outputReturns.push_back(std::move(entry));
                continue;
            }
            vh->output = id;
            bringViewFromRemovedOutput(entry.view, entry.refugeGeometry, /*onlyNewOutput=*/true);
            syncViewVisibility(entry.view);
            continue;
        }
        const RectI refugeArea = now ? now->logicalGeometry : entry.refugeGeometry;
        if (!vh->mapped && !vh->minimized) {
            if (homeless) {
                vh->output = id;
                bringViewFromRemovedOutput(entry.view, refugeArea, /*onlyNewOutput=*/true);
            }
            continue;
        }
        if (entry.outputName == name) {
            const RectI from = m_outputs.alive(entry.refuge) ? m_outputs.hot(entry.refuge)->logicalGeometry : RectI{};
            const RectI own = placeGeometry(entry.view, entry.placeFrame);
            const RectI place = own.isEmpty() ? RectI{} : placeOnOutput(entry.view, own, entry.outputGeometry, target);
            for (RectI* const state : {&vh->preFullscreenGeometry, &vh->preMaximizedGeometry}) {
                if (!state->isEmpty()) {
                    *state = place.isEmpty() ? placeOnOutput(entry.view, *state, from, target) : place;
                }
            }
            if ((entry.homeOnly || isGuest) && !homeless && vh->output != id && isViewFullscreen(entry.view)) {
                vh->fullscreenHomeOutput = id;
                continue;
            }
            putViewOnOutput(entry.view, place.isEmpty() ? placeOnOutput(entry.view, vh->geometry, from, target) : place,
                            target);
            continue;
        }
        if (homeless) {
            // No output that is on was left for the view, so this one takes it until its own output comes back.
            vh->output = id;
            entry.refuge = id;
            bringViewFromRemovedOutput(entry.view, refugeArea, /*onlyNewOutput=*/true);
        }
        if (!entry.outputName.empty()) {
            m_outputReturns.push_back(std::move(entry));
        }
    }
    m_isMovingViewsForOutput = wasMoving;
}

bool Compositor::reconcileViewWorkspacesForOutput(ViewId viewId, OutputId outputId)
{
    if (m_workspaceConfig.mode != WorkspaceSwitchMode::PerOutput || !outputId.isValid() || !m_outputs.alive(outputId)) {
        return false;
    }
    ViewHot* const vh = m_views.hot(viewId);
    ViewCold* const vc = m_views.cold(viewId);
    if (!vh || !vc) {
        return false;
    }
    bool changed = false;
    const auto belongsToOutput = [&](WorkspaceId wid) noexcept -> bool {
        const WorkspaceHot* const wh = m_workspaces.hot(wid);
        return wh != nullptr && wh->output == outputId;
    };
    if (!vc->pinnedWorkspaces.empty()) {
        const auto oldSize = vc->pinnedWorkspaces.size();
        vc->pinnedWorkspaces.erase(std::remove_if(vc->pinnedWorkspaces.begin(), vc->pinnedWorkspaces.end(),
                                                  [&](WorkspaceId wid) noexcept {
                                                      return !belongsToOutput(wid);
                                                  }),
                                   vc->pinnedWorkspaces.end());
        if (vc->pinnedWorkspaces.size() != oldSize) {
            changed = true;
        }
    }
    if (!belongsToOutput(vh->workspace)) {
        if (!vc->pinnedWorkspaces.empty()) {
            vh->workspace = vc->pinnedWorkspaces.front();
            vc->pinnedWorkspaces.erase(vc->pinnedWorkspaces.begin());
        } else if (const WorkspaceId targetWs = activeWorkspaceForOutput(outputId); targetWs.isValid()) {
            vh->workspace = targetWs;
        }
        changed = true;
    }
    if (!vc->pinnedWorkspaces.empty()) {
        const auto oldSize = vc->pinnedWorkspaces.size();
        vc->pinnedWorkspaces.erase(std::remove(vc->pinnedWorkspaces.begin(), vc->pinnedWorkspaces.end(), vh->workspace),
                                   vc->pinnedWorkspaces.end());
        if (vc->pinnedWorkspaces.size() != oldSize) {
            changed = true;
        }
    }
    vh->hasPinnedWorkspaces = !vc->pinnedWorkspaces.empty();
    return changed;
}

void Compositor::renumberWorkspaces() noexcept
{
    std::uint32_t number = 0;
    for (const WorkspaceId wid : m_workspaceOrder) {
        WorkspaceHot* const wh = m_workspaces.hot(wid);
        if (!wh) {
            continue;
        }
        wh->number = ++number;
        wh->index = 0;
        for (const WorkspaceId before : m_workspaceOrder) {
            if (before == wid) {
                break;
            }
            if (const WorkspaceHot* const bh = m_workspaces.hot(before); bh && bh->output == wh->output) {
                ++wh->index;
            }
        }
    }
}

bool Compositor::ensurePerOutputWorkspaces()
{
    if (m_workspaceConfig.mode != WorkspaceSwitchMode::PerOutput) {
        return false;
    }
    bool changed = false;
    const OutputId primaryOut = defaultWorkspaceOutput();
    if (primaryOut.isValid()) {
        for (const WorkspaceId wid : m_workspaceOrder) {
            if (WorkspaceHot* const wh = m_workspaces.hot(wid);
                wh && (!wh->output.isValid() || !m_outputs.alive(wh->output))) {
                wh->output = primaryOut;
                changed = true;
            }
        }
    }

    for (const OutputId oid : m_outputs.ids()) {
        OutputHot* const oh = m_outputs.hot(oid);
        if (!oh) {
            continue;
        }
        WorkspaceId firstOnOutput;
        for (const WorkspaceId wid : m_workspaceOrder) {
            if (const WorkspaceHot* const wh = m_workspaces.hot(wid); wh && wh->output == oid) {
                firstOnOutput = wid;
                break;
            }
        }
        if (!firstOnOutput.isValid()) {
            WorkspaceHot hot;
            hot.output = oid;
            hot.active = true;
            WorkspaceCold cold;
            cold.uuid = nextWorkspaceUuid();
            firstOnOutput = m_workspaces.emplace(hot, std::move(cold));
            m_workspaceOrder.push_back(firstOnOutput);
            changed = true;
        }
        const WorkspaceHot* const curActiveHot =
            oh->activeWorkspace.isValid() ? m_workspaces.hot(oh->activeWorkspace) : nullptr;
        if (!curActiveHot || curActiveHot->output != oid) {
            oh->activeWorkspace = firstOnOutput;
            changed = true;
        }
    }

    for (const WorkspaceId wid : m_workspaceOrder) {
        if (WorkspaceHot* const wh = m_workspaces.hot(wid)) {
            const OutputHot* const oh = wh->output.isValid() ? m_outputs.hot(wh->output) : nullptr;
            wh->active = oh ? (oh->activeWorkspace == wid) : (wid == m_activeWorkspace);
        }
    }

    if (primaryOut.isValid()) {
        if (const OutputHot* const primaryOh = m_outputs.hot(primaryOut);
            primaryOh && primaryOh->activeWorkspace.isValid()) {
            m_activeWorkspace = primaryOh->activeWorkspace;
        }
    }
    renumberWorkspaces();
    return changed;
}

void Compositor::setWorkspaceConfig(const WorkspaceConfig& config)
{
    WorkspaceConfig sanitized = config;
    sanitized.count = std::clamp<std::uint32_t>(config.count, 1, WorkspaceConfig::kMaxCount);
    if (sanitized == m_workspaceConfig) {
        return;
    }
    const bool modeChanged = (m_workspaceConfig.mode != sanitized.mode);
    const std::vector<std::string> namesBefore = std::move(m_workspaceConfig.names);
    m_workspaceConfig = std::move(sanitized);
    if (modeChanged) {
        m_workspaceStream.slideOutput = {};
        // The windows stay where the old mode left them. Only those with no output still wait for one.
        std::erase_if(m_outputReturns, [](const OutputReturn& entry) {
            return entry.refuge.isValid();
        });
    }
    std::vector<ViewId> remappedViews;
    if (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput) {
        (void)ensurePerOutputWorkspaces();
        if (modeChanged) {
            for (const ViewId vid : m_views.ids()) {
                if (const ViewHot* const vh = m_views.hot(vid); vh && vh->output.isValid()) {
                    if (reconcileViewWorkspacesForOutput(vid, vh->output)) {
                        remappedViews.push_back(vid);
                    }
                }
            }
        }
    } else {
        if (!m_activeWorkspace.isValid() && !m_workspaceOrder.empty()) {
            m_activeWorkspace = m_workspaceOrder.front();
        }
        for (const OutputId oid : m_outputs.ids()) {
            if (OutputHot* const oh = m_outputs.hot(oid)) {
                oh->activeWorkspace = m_activeWorkspace;
                oh->activeTagMask = m_globalActiveTagMask;
            }
        }
        for (const WorkspaceId wid : m_workspaceOrder) {
            if (WorkspaceHot* const wh = m_workspaces.hot(wid)) {
                wh->output = OutputId{};
                wh->active = (wid == m_activeWorkspace);
            }
        }
        renumberWorkspaces();
    }
    const std::vector<WorkspaceId> orderBefore = m_workspaceOrder;
    applyConfiguredWorkspaceNames(namesBefore);
    if (m_workspaceOrder != orderBefore) {
        // The settings of a workspace follow its number, and the trim asks for them.
        notifyWorkspacesChanged();
    }
    trimFixedWorkspaces();
    settleWorkspaces();

    for (const ViewId vid : m_views.ids()) {
        syncViewVisibility(vid);
    }
    syncGhostVisibility();
    damageAllOutputs();
    if (m_input.activeView().isValid() && !isViewVisibleOnActiveWorkspace(m_input.activeView())) {
        focusTopmostMappedView();
    }
    // The row first: the state of a view names its workspace by the place in the new row.
    notifyWorkspacesChanged();
    if (m_placementObserver.onViewStateChanged) {
        const bool wasMoving = std::exchange(m_isMovingViewsForOutput, true);
        for (const ViewId vid : remappedViews) {
            if (m_views.alive(vid)) {
                m_placementObserver.onViewStateChanged(m_placementObserver.userData, vid);
            }
        }
        m_isMovingViewsForOutput = wasMoving;
    }
    notifyStateChanged(StatePart::WorkspaceSettings);
    // The outputs can get other active tags with the mode.
    notifyStateChanged(StatePart::Tags);
}

void Compositor::setWorkspaceSwitchMode(WorkspaceSwitchMode mode)
{
    WorkspaceConfig next = m_workspaceConfig;
    next.mode = mode;
    setWorkspaceConfig(next);
}

void Compositor::notifyWorkspacesChanged()
{
    m_extWorkspace.notifyWorkspacesChanged();
    if (m_placementObserver.onWorkspacesUpdated) {
        m_placementObserver.onWorkspacesUpdated(m_placementObserver.userData);
    }
}

bool Compositor::setWorkspaceName(WorkspaceId id, std::string_view name)
{
    WorkspaceCold* const wc = m_workspaces.cold(id);
    if (!wc || name.size() > WorkspaceConfig::kMaxNameBytes) {
        return false;
    }
    if (wc->name != name) {
        wc->name = std::string(name);
        if (isWorkspaceOverviewShown()) {
            damageAllOutputs();
        }
        notifyWorkspacesChanged();
    }
    return true;
}

bool Compositor::setWorkspacePinned(WorkspaceId id, bool pinned)
{
    WorkspaceHot* const wh = m_workspaces.hot(id);
    if (!wh) {
        return false;
    }
    if (wh->pinned != pinned) {
        wh->pinned = pinned;
        notifyWorkspacesChanged();
    }
    return true;
}

void Compositor::updateWorkspaceOccupancy() noexcept
{
    for (const WorkspaceId wid : m_workspaceOrder) {
        if (WorkspaceHot* const wh = m_workspaces.hot(wid)) {
            wh->occupied = false;
        }
    }
    const auto occupy = [this](WorkspaceId wid) noexcept {
        if (WorkspaceHot* const wh = m_workspaces.hot(wid)) {
            wh->occupied = true;
        }
    };
    for (const ViewId vid : m_views.ids()) {
        const ViewHot* const vh = m_views.hot(vid);
        // A Wayland window that is not mapped yet opens on the workspace where its client made it. An X11
        // client keeps withdrawn windows for as long as it runs.
        if (!vh || vh->sticky || (vh->isXwayland && !vh->mapped && !vh->minimized)) {
            continue;
        }
        if (std::any_of(m_scratchpads.begin(), m_scratchpads.end(), [vid](const ScratchpadEntry& entry) {
                return entry.view == vid;
            })) {
            continue;
        }
        occupy(vh->workspace);
        if (vh->hasPinnedWorkspaces) {
            if (const ViewCold* const vc = m_views.cold(vid)) {
                for (const WorkspaceId wid : vc->pinnedWorkspaces) {
                    occupy(wid);
                }
            }
        }
    }
    for (const ScratchpadEntry& entry : m_scratchpads) {
        if (entry.scope == ScratchpadScope::Workspace) {
            occupy(entry.boundWorkspace);
        }
    }
}

std::uint64_t Compositor::sessionSeed()
{
    while (m_sessionSeed == 0) {
        std::random_device device;
        m_sessionSeed = (static_cast<std::uint64_t>(device()) << 32) | device();
    }
    return m_sessionSeed;
}

std::string Compositor::nextStableViewId(bool isXwayland)
{
    // ext-foreign-toplevel-list-v1 allows 32 bytes, and no identifier that an earlier window had.
    char buffer[48];
    std::snprintf(buffer, sizeof(buffer), "%s-%08x-%llu", isXwayland ? "x11" : "phosphor-view",
                  static_cast<unsigned>(sessionSeed() >> 32), static_cast<unsigned long long>(m_nextStableViewId++));
    return buffer;
}

std::string Compositor::nextWorkspaceUuid()
{
    const std::uint64_t seed = sessionSeed();
    char buffer[40];
    std::snprintf(buffer, sizeof(buffer), "%08x-%04x-4%03x-8000-%012u", static_cast<unsigned>(seed >> 32),
                  static_cast<unsigned>((seed >> 16) & 0xFFFFu), static_cast<unsigned>(seed & 0xFFFu),
                  m_nextWorkspaceSerial++);
    return buffer;
}

bool Compositor::isConfiguredWorkspace(WorkspaceId id) const noexcept
{
    const WorkspaceCold* const wc = m_workspaces.cold(id);
    return wc && !wc->name.empty()
        && std::find(m_workspaceConfig.names.begin(), m_workspaceConfig.names.end(), wc->name)
        != m_workspaceConfig.names.end();
}

void Compositor::setWorkspaceSettlingPaused(bool paused)
{
    m_workspaceSettlingPaused = paused;
    if (!paused) {
        settleWorkspaces();
    }
}

void Compositor::settleWorkspaces()
{
    // The faces of the cube and of the 3D overview have fixed angles, so their number does not change.
    if (m_shuttingDown || m_settlingWorkspaces || m_workspaceSettlingPaused || m_workspaceOrder.empty()
        || m_overviewDrag.active || m_workspaceStream.mode == WorkspaceStreamMode::Cube
        || m_workspaceStream.mode == WorkspaceStreamMode::Overview3D) {
        return;
    }
    m_settlingWorkspaces = true;
    if (m_workspaceConfig.dynamic) {
        updateWorkspaceOccupancy();
    }
    const auto settleRow = [this](OutputId rowOutput) {
        const auto inRow = [&](const WorkspaceHot* wh) noexcept {
            return wh && (!rowOutput.isValid() || wh->output == rowOutput);
        };
        if (!m_workspaceConfig.dynamic) {
            std::uint32_t size = 0;
            for (const WorkspaceId wid : m_workspaceOrder) {
                size += inRow(m_workspaces.hot(wid)) ? 1u : 0u;
            }
            for (; size < m_workspaceConfig.count; ++size) {
                (void)createWorkspace({}, rowOutput);
            }
            return;
        }
        const auto idle = [&](WorkspaceId wid) noexcept {
            const WorkspaceHot* const wh = m_workspaces.hot(wid);
            const WorkspaceCold* const wc = m_workspaces.cold(wid);
            return wh && wc && !wh->occupied && !wh->pinned && wc->name.empty();
        };
        const WorkspaceId current = activeWorkspaceForOutput(rowOutput);
        // The spare is the empty workspace at the end: the current one when nothing after it is in use, or
        // else the first idle one of the tail.
        WorkspaceId spare;
        for (const WorkspaceId wid : m_workspaceOrder) {
            if (!inRow(m_workspaces.hot(wid))) {
                continue;
            }
            if (!idle(wid)) {
                spare = {};
            } else if (!spare.isValid() || wid == current) {
                spare = wid;
            }
        }
        if (!spare.isValid()) {
            spare = createWorkspace({}, rowOutput);
        }
        const bool sliding = m_workspaceStream.mode == WorkspaceStreamMode::SwitchSlide;
        for (std::size_t i = 0; i < m_workspaceOrder.size();) {
            const WorkspaceId wid = m_workspaceOrder[i];
            const bool shown = wid == current
                || (m_workspaceStream.overviewActive && wid == m_workspaceStream.overviewSelectedWorkspace)
                || (sliding && (wid == m_workspaceStream.fromWorkspace || wid == m_workspaceStream.toWorkspace));
            if (inRow(m_workspaces.hot(wid)) && idle(wid) && wid != spare && !shown && !losesSettingsWith(wid)
                && removeWorkspace(wid)) {
                i = 0; // The observers can change the order.
                continue;
            }
            ++i;
        }
    };
    if (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput) {
        for (std::size_t i = 0; i < m_outputs.ids().size(); ++i) {
            settleRow(m_outputs.ids()[i]);
        }
    } else {
        settleRow(OutputId{});
    }
    m_settlingWorkspaces = false;
}

bool Compositor::losesSettingsWith(WorkspaceId id) const
{
    return id != m_workspaceOrder.back() && m_placementObserver.workspaceHasSettings
        && m_placementObserver.workspaceHasSettings(m_placementObserver.userData, id);
}

WorkspaceId Compositor::spareWorkspace(OutputId output, bool besideActive)
{
    // The row does not settle in some states, so the last workspace can be in use.
    settleWorkspaces();
    updateWorkspaceOccupancy();
    const WorkspaceHot* const current = m_workspaces.hot(activeWorkspaceForOutput(output));
    WorkspaceId last;
    for (const WorkspaceId wid : m_workspaceOrder) {
        if (const WorkspaceHot* const wh = m_workspaces.hot(wid); wh && current && wh->output == current->output) {
            last = wid;
        }
    }
    const WorkspaceHot* const wh = m_workspaces.hot(last);
    const WorkspaceCold* const wc = m_workspaces.cold(last);
    const bool spare = wh && wc && !wh->occupied && !wh->pinned && wc->name.empty() && !(besideActive && wh == current);
    return spare ? last : createWorkspace({}, current ? current->output : output);
}

void Compositor::trimFixedWorkspaces()
{
    if (m_workspaceConfig.dynamic) {
        return;
    }
    updateWorkspaceOccupancy();
    for (std::size_t i = m_workspaceOrder.size(); i-- > 0;) {
        const WorkspaceId wid = m_workspaceOrder[i];
        const WorkspaceHot* const wh = m_workspaces.hot(wid);
        const WorkspaceCold* const wc = m_workspaces.cold(wid);
        if (wh && wc && wh->index >= m_workspaceConfig.count && !wh->occupied && !wh->pinned && wc->name.empty()
            && activeWorkspaceForOutput(wh->output) != wid && !losesSettingsWith(wid)) {
            (void)removeWorkspace(wid);
            i = std::min(i, m_workspaceOrder.size());
        }
    }
}

void Compositor::applyConfiguredWorkspaceNames(const std::vector<std::string>& before)
{
    const std::vector<std::string>& names = m_workspaceConfig.names;
    if (names == before) {
        return;
    }
    const auto contains = [](const std::vector<std::string>& list, const std::string& name) {
        return std::find(list.begin(), list.end(), name) != list.end();
    };
    const auto byName = [this](const std::string& name) -> WorkspaceId {
        for (const WorkspaceId wid : m_workspaceOrder) {
            if (const WorkspaceCold* const wc = m_workspaces.cold(wid); wc && wc->name == name) {
                return wid;
            }
        }
        return {};
    };
    updateWorkspaceOccupancy();
    const OutputId primary = primaryOutput();
    const OutputHot* const primaryHot = m_outputs.hot(primary);
    const OutputId mainOutput = primaryHot && primaryHot->enabled ? primary : defaultWorkspaceOutput();
    std::vector<WorkspaceId> front;
    front.reserve(names.size());
    for (std::size_t i = 0; i < names.size(); ++i) {
        WorkspaceId target = byName(names[i]);
        if (!target.isValid() && i < before.size() && !contains(names, before[i])) {
            target = byName(before[i]); // The user renamed this entry, so its windows stay with it.
        }
        for (std::size_t k = 0; !target.isValid() && k < m_workspaceOrder.size(); ++k) {
            const WorkspaceId wid = m_workspaceOrder[k];
            const WorkspaceHot* const wh = m_workspaces.hot(wid);
            const WorkspaceCold* const wc = m_workspaces.cold(wid);
            const bool inRow =
                m_workspaceConfig.mode != WorkspaceSwitchMode::PerOutput || (wh && wh->output == mainOutput);
            if (wh && wc && inRow && wc->name.empty() && !wh->occupied && !wh->pinned) {
                target = wid;
            }
        }
        if (!target.isValid()) {
            target = createWorkspace(names[i], mainOutput);
        }
        if (WorkspaceCold* const wc = m_workspaces.cold(target)) {
            wc->name = names[i];
            front.push_back(target);
        }
    }
    for (const std::string& name : before) {
        if (!contains(names, name)) {
            if (WorkspaceCold* const wc = m_workspaces.cold(byName(name))) {
                wc->name.clear();
            }
        }
    }
    std::stable_partition(m_workspaceOrder.begin(), m_workspaceOrder.end(), [&front](WorkspaceId wid) {
        return std::find(front.begin(), front.end(), wid) != front.end();
    });
    std::copy(front.begin(), front.end(), m_workspaceOrder.begin());
    renumberWorkspaces();
}

WorkspaceId Compositor::createWorkspace(std::string_view name, OutputId targetOutput)
{
    OutputId ownerOut;
    if (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput) {
        if (targetOutput.isValid() && m_outputs.alive(targetOutput)) {
            ownerOut = targetOutput;
        } else {
            ownerOut = defaultWorkspaceOutput();
        }
    }

    WorkspaceHot hot;
    hot.output = ownerOut;
    if (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput && ownerOut.isValid()) {
        const OutputHot* const oh = m_outputs.hot(ownerOut);
        hot.active = (!oh || !oh->activeWorkspace.isValid() || !m_workspaces.alive(oh->activeWorkspace));
    } else {
        hot.active = m_workspaces.empty();
    }

    WorkspaceCold cold;
    cold.name = std::string(name);
    cold.uuid = nextWorkspaceUuid();

    const WorkspaceId id = m_workspaces.emplace(hot, std::move(cold));
    m_workspaceOrder.push_back(id);
    if (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput && ownerOut.isValid()) {
        if (OutputHot* const oh = m_outputs.hot(ownerOut); oh && hot.active) {
            oh->activeWorkspace = id;
        }
    } else {
        for (const OutputId oid : m_outputs.ids()) {
            if (OutputHot* const oh = m_outputs.hot(oid); oh && !oh->activeWorkspace.isValid()) {
                oh->activeWorkspace = id;
            }
        }
    }
    if (!m_activeWorkspace.isValid()) {
        m_activeWorkspace = id;
    }
    renumberWorkspaces();
    if (m_workspaceStream.mode == WorkspaceStreamMode::Overview) {
        damageAllOutputs();
    }
    m_extWorkspace.notifyWorkspacesChanged();
    if (m_placementObserver.onWorkspacesUpdated) {
        m_placementObserver.onWorkspacesUpdated(m_placementObserver.userData);
    }
    return id;
}

bool Compositor::removeWorkspace(WorkspaceId id)
{
    const WorkspaceHot* const targetHot = m_workspaces.hot(id);
    if (!targetHot || m_workspaces.size() <= 1 || isConfiguredWorkspace(id)) {
        return false;
    }
    const OutputId ownerOut = targetHot->output;
    WorkspaceId fallback;
    if (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput && ownerOut.isValid()) {
        for (const WorkspaceId wid : m_workspaceOrder) {
            if (wid != id) {
                if (const WorkspaceHot* const wh = m_workspaces.hot(wid); wh && wh->output == ownerOut) {
                    fallback = wid;
                    break;
                }
            }
        }
    } else {
        for (const WorkspaceId wid : m_workspaceOrder) {
            if (wid != id && m_workspaces.alive(wid)) {
                fallback = wid;
                break;
            }
        }
    }
    if (!fallback.isValid()) {
        return false;
    }

    std::vector<ViewId> relocatedViews;
    bool anyMappedRelocated = false;
    for (const ViewId vid : m_views.ids()) {
        ViewHot* const vh = m_views.hot(vid);
        ViewCold* const vc = m_views.cold(vid);
        if (!vh) {
            continue;
        }
        bool changed = false;
        if (vc && !vc->pinnedWorkspaces.empty()) {
            const auto oldSize = vc->pinnedWorkspaces.size();
            vc->pinnedWorkspaces.erase(std::remove(vc->pinnedWorkspaces.begin(), vc->pinnedWorkspaces.end(), id),
                                       vc->pinnedWorkspaces.end());
            if (vc->pinnedWorkspaces.size() != oldSize) {
                changed = true;
            }
        }
        if (vh->workspace == id) {
            if (vc && !vc->pinnedWorkspaces.empty()) {
                vh->workspace = vc->pinnedWorkspaces.front();
                vc->pinnedWorkspaces.erase(vc->pinnedWorkspaces.begin());
            } else {
                vh->workspace = fallback;
            }
            changed = true;
        }
        if (vc) {
            vh->hasPinnedWorkspaces = !vc->pinnedWorkspaces.empty();
        }
        if (changed) {
            relocatedViews.push_back(vid);
            if (vh->mapped) {
                anyMappedRelocated = true;
            }
        }
    }

    const bool wasActiveOnOutput = (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput && ownerOut.isValid())
        ? (activeWorkspaceForOutput(ownerOut) == id)
        : (m_activeWorkspace == id);
    const bool wasGlobalActive = (m_activeWorkspace == id);
    for (const TabGroupId gid : m_tabGroups.ids()) {
        if (TabGroupHot* const tgh = m_tabGroups.hot(gid); tgh && tgh->workspace == id) {
            tgh->workspace = fallback;
        }
    }
    if (m_workspaceStream.mode == WorkspaceStreamMode::SwitchSlide
        && (m_workspaceStream.fromWorkspace == id || m_workspaceStream.toWorkspace == id)) {
        destroyMotionTrack(m_workspaceStream.motionTrackId);
        m_workspaceStream.mode =
            m_workspaceStream.overviewActive ? WorkspaceStreamMode::Overview : WorkspaceStreamMode::None;
        m_workspaceStream.slideOutput = {};
        m_workspaceStream.fromWorkspace = {};
        m_workspaceStream.toWorkspace = {};
        m_workspaceStream.progress = 1.0f;
    }
    if (m_workspaceStream.overviewOriginalWorkspace == id) {
        m_workspaceStream.overviewOriginalWorkspace = fallback;
    }
    if (m_workspaceStream.overviewSelectedWorkspace == id) {
        m_workspaceStream.overviewSelectedWorkspace = fallback;
    }
    if (m_workspaceStream.overviewHoveredWorkspace == id) {
        m_workspaceStream.overviewHoveredWorkspace = {};
        m_workspaceStream.overviewHoveredArrow = 0;
        m_workspaceStream.overviewHoveredZone = -1;
        m_workspaceStream.overviewHoveredView = {};
    }
    cancelOverviewDrag();
    m_workspaces.erase(id);
    m_workspaceOrder.erase(std::remove(m_workspaceOrder.begin(), m_workspaceOrder.end(), id), m_workspaceOrder.end());
    std::vector<std::string> removedScratchpads;
    for (auto it = m_scratchpads.begin(); it != m_scratchpads.end();) {
        if (it->scope == ScratchpadScope::Workspace && it->boundWorkspace == id) {
            removedScratchpads.push_back(it->name);
            it = m_scratchpads.erase(it);
        } else {
            ++it;
        }
    }
    renumberWorkspaces();
    if (wasActiveOnOutput) {
        if (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput && ownerOut.isValid()) {
            if (OutputHot* const oh = m_outputs.hot(ownerOut)) {
                oh->activeWorkspace = {};
            }
        }
        if (wasGlobalActive) {
            m_activeWorkspace = {};
        }
        (void)activateWorkspace(fallback, ownerOut);
    } else {
        if (wasGlobalActive) {
            m_activeWorkspace = fallback;
        }
        for (const ViewId vid : m_views.ids()) {
            syncViewVisibility(vid);
        }
        if (anyMappedRelocated || m_workspaceStream.mode == WorkspaceStreamMode::Overview) {
            damageAllOutputs();
        }
    }
    if (m_workspaceStream.overviewActive) {
        // The column is shorter, and the selection can be another workspace.
        revealOverviewSelection(/*animate=*/true);
    }
    if (m_placementObserver.onViewStateChanged) {
        for (const ViewId vid : relocatedViews) {
            if (m_views.alive(vid)) {
                m_placementObserver.onViewStateChanged(m_placementObserver.userData, vid);
            }
        }
    }
    if (!removedScratchpads.empty()) {
        if (m_placementObserver.onScratchpadsChanged) {
            m_placementObserver.onScratchpadsChanged(m_placementObserver.userData);
        }
        if (m_scriptingObserver.onScratchpadChanged && !m_shuttingDown) {
            for (const std::string& spName : removedScratchpads) {
                m_scriptingObserver.onScratchpadChanged(m_scriptingObserver.userData, spName, false);
            }
        }
    }
    m_extWorkspace.notifyWorkspacesChanged();
    if (m_placementObserver.onWorkspacesUpdated) {
        m_placementObserver.onWorkspacesUpdated(m_placementObserver.userData);
    }
    return true;
}

bool Compositor::assignWorkspaceToOutput(WorkspaceId id, OutputId outputId)
{
    WorkspaceHot* const wh = m_workspaces.hot(id);
    OutputHot* const dstOh = m_outputs.hot(outputId);
    if (!wh || !dstOh) {
        return false;
    }
    if (m_workspaceConfig.mode != WorkspaceSwitchMode::PerOutput) {
        return false;
    }
    const OutputId srcOut = wh->output;
    if (srcOut == outputId) {
        return true;
    }
    // Keep at least one workspace on the source output.
    WorkspaceId srcFallback;
    if (srcOut.isValid() && m_outputs.alive(srcOut)) {
        for (const WorkspaceId wid : m_workspaceOrder) {
            if (wid != id) {
                if (const WorkspaceHot* const other = m_workspaces.hot(wid); other && other->output == srcOut) {
                    srcFallback = wid;
                    break;
                }
            }
        }
        if (!srcFallback.isValid()) {
            return false;
        }
    }

    const bool wasActiveOnSrc = (srcOut.isValid() && activeWorkspaceForOutput(srcOut) == id);
    wh->output = outputId;
    wh->active = (!dstOh->activeWorkspace.isValid() || !m_workspaces.alive(dstOh->activeWorkspace));
    if (wh->active) {
        dstOh->activeWorkspace = id;
    }

    if (wasActiveOnSrc && srcFallback.isValid()) {
        if (OutputHot* const srcOh = m_outputs.hot(srcOut)) {
            srcOh->activeWorkspace = srcFallback;
        }
        if (WorkspaceHot* const fbHot = m_workspaces.hot(srcFallback)) {
            fbHot->active = true;
        }
        if (m_activeWorkspace == id) {
            m_activeWorkspace = srcFallback;
        }
    }

    if (m_workspaceStream.mode == WorkspaceStreamMode::SwitchSlide
        && (m_workspaceStream.fromWorkspace == id || m_workspaceStream.toWorkspace == id)) {
        destroyMotionTrack(m_workspaceStream.motionTrackId);
        m_workspaceStream.mode =
            m_workspaceStream.overviewActive ? WorkspaceStreamMode::Overview : WorkspaceStreamMode::None;
        m_workspaceStream.slideOutput = {};
        m_workspaceStream.fromWorkspace = {};
        m_workspaceStream.toWorkspace = {};
        m_workspaceStream.progress = 1.0f;
    }

    std::vector<ViewId> viewsToRelocate;
    for (const ViewId vid : m_views.ids()) {
        if (const ViewHot* const vh = m_views.hot(vid); vh && vh->workspace == id && !vh->sticky) {
            viewsToRelocate.push_back(vid);
        }
    }
    for (const ViewId vid : viewsToRelocate) {
        relocateViewGeometryToOutput(vid, outputId);
        (void)reconcileViewWorkspacesForOutput(vid, outputId);
    }
    std::vector<ViewId> notifiedViews = viewsToRelocate;
    for (const ViewId vid : m_views.ids()) {
        if (const ViewHot* const vh = m_views.hot(vid); vh && vh->output.isValid() && vh->output != outputId) {
            if (reconcileViewWorkspacesForOutput(vid, vh->output)
                && std::find(notifiedViews.begin(), notifiedViews.end(), vid) == notifiedViews.end()) {
                notifiedViews.push_back(vid);
            }
        }
    }
    for (const ViewId vid : m_views.ids()) {
        syncViewVisibility(vid);
    }
    syncGhostVisibility();
    renumberWorkspaces();
    damageAllOutputs();
    if (m_input.activeView().isValid() && !isViewVisibleOnActiveWorkspace(m_input.activeView())) {
        focusTopmostMappedView();
    }
    if (m_placementObserver.onViewStateChanged) {
        for (const ViewId vid : notifiedViews) {
            if (m_views.alive(vid)) {
                m_placementObserver.onViewStateChanged(m_placementObserver.userData, vid);
            }
        }
    }
    m_extWorkspace.notifyWorkspacesChanged();
    if (m_placementObserver.onWorkspacesUpdated) {
        m_placementObserver.onWorkspacesUpdated(m_placementObserver.userData);
    }
    return true;
}

bool Compositor::activateWorkspace(WorkspaceId id, OutputId targetOutput)
{
    WorkspaceHot* const target = m_workspaces.hot(id);
    if (!target) {
        return false;
    }
    const bool perOutput = (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput);
    OutputId outId;
    if (perOutput) {
        if (targetOutput.isValid() && m_outputs.alive(targetOutput)) {
            outId = targetOutput;
        } else if (target->output.isValid() && m_outputs.alive(target->output)) {
            outId = target->output;
        } else {
            outId = defaultWorkspaceOutput();
        }
        if (outId.isValid() && target->output != outId) {
            if (!target->output.isValid() || !m_outputs.alive(target->output)) {
                target->output = outId;
                renumberWorkspaces();
            } else if (targetOutput.isValid() && targetOutput == outId) {
                if (!assignWorkspaceToOutput(id, outId)) {
                    outId = target->output;
                }
            } else {
                outId = target->output;
            }
        }
    }

    OutputHot* const targetOh = (perOutput && outId.isValid()) ? m_outputs.hot(outId) : nullptr;
    const WorkspaceId prevWs = targetOh ? targetOh->activeWorkspace : m_activeWorkspace;
    const bool hadActiveTagView = targetOh ? (targetOh->activeTagMask != 0) : (m_globalActiveTagMask != 0);
    if (prevWs == id && target->active && !hadActiveTagView) {
        return true;
    }
    if (m_interactiveGrab.kind != InteractiveGrabKind::None) {
        endInteractiveGrab(/*cancelled=*/true);
    }
    m_input.clearKeybindRepeat();
    if (targetOh) {
        targetOh->activeTagMask = 0;
    } else {
        m_globalActiveTagMask = 0;
        for (const OutputId oid : m_outputs.ids()) {
            if (OutputHot* const oh = m_outputs.hot(oid)) {
                oh->activeTagMask = 0;
            }
        }
    }
    if (hadActiveTagView) {
        notifyStateChanged(StatePart::Tags);
    }

    std::int32_t prevIndex = static_cast<std::int32_t>(target->index);
    if (WorkspaceHot* const prev = m_workspaces.hot(prevWs)) {
        prevIndex = static_cast<std::int32_t>(prev->index);
        prev->active = false;
    }
    target->active = true;
    if (targetOh) {
        targetOh->activeWorkspace = id;
        if (outId == defaultWorkspaceOutput() || !m_activeWorkspace.isValid()
            || !m_workspaces.alive(m_activeWorkspace)) {
            m_activeWorkspace = id;
        }
    } else {
        m_activeWorkspace = id;
        for (const OutputId oid : m_outputs.ids()) {
            if (OutputHot* const oh = m_outputs.hot(oid)) {
                oh->activeWorkspace = id;
            }
        }
    }

    if (!m_sessionLocked && prevWs.isValid() && m_workspaces.alive(prevWs) && prevWs != id
        && m_effectsConfig.animationsEnabled && m_effectsConfig.workspaceSwitchMs > 0
        && !m_workspaceStream.overviewActive && m_workspaceStream.mode != WorkspaceStreamMode::Overview
        && m_workspaceStream.mode != WorkspaceStreamMode::Cube
        && m_workspaceStream.mode != WorkspaceStreamMode::Overview3D) {
        std::int32_t dx = static_cast<std::int32_t>(target->index) - prevIndex;
        if (dx == 0) {
            dx = 1;
        }
        const std::int32_t dir = (dx > 0) ? 1 : -1;

        const OutputId prevSlideOut =
            (m_workspaceStream.mode == WorkspaceStreamMode::SwitchSlide) ? m_workspaceStream.slideOutput : OutputId{};
        destroyMotionTrack(m_workspaceStream.motionTrackId);
        m_workspaceStream.mode = WorkspaceStreamMode::SwitchSlide;
        m_workspaceStream.slideOutput = perOutput ? outId : OutputId{};
        m_workspaceStream.fromWorkspace = prevWs;
        m_workspaceStream.toWorkspace = id;
        m_workspaceStream.slideDirection = dir;
        m_workspaceStream.switchDelta = {static_cast<float>(dx), 0.0f, static_cast<float>(dir), 0.0f};
        const std::uint32_t wsDurMs = m_accessibility.reducedMotion
            ? std::min<std::uint32_t>(m_effectsConfig.workspaceSwitchMs, kReducedMotionFadeMs)
            : m_effectsConfig.workspaceSwitchMs;
        m_workspaceStream.startTimeNs = currentMonotonicNs();
        m_workspaceStream.durationNs = static_cast<std::uint64_t>(wsDurMs) * 1'000'000ULL;
        m_workspaceStream.motionTrackId =
            startMotionTrack(perOutput ? outId : OutputId{}, MotionEventKind::WorkspaceSwitch, wsDurMs);
        m_workspaceStream.progress = 0.0f;
        m_workspaceStream.legSeed = nextLegSeed();
        m_workspaceStream.frameCounter = 0;
        if (prevSlideOut.isValid() && prevSlideOut != m_workspaceStream.slideOutput) {
            damageSingleOutput(prevSlideOut);
        }
    }

    for (const ViewId vid : m_views.ids()) {
        syncViewVisibility(vid);
    }
    syncGhostVisibility();
    if (perOutput && targetOh && targetOh->enabled && targetOh->bitIndex < 64) {
        damageSingleOutput(outId);
    } else {
        damageAllOutputs();
    }

    if (!isViewVisibleOnActiveWorkspace(m_input.activeView())) {
        focusTopmostMappedView();
    }
    m_extWorkspace.notifyWorkspacesChanged();
    if (m_placementObserver.onWorkspaceChanged) {
        m_placementObserver.onWorkspaceChanged(m_placementObserver.userData, id);
    }
    if (m_scriptingObserver.onWorkspaceChanged && !m_shuttingDown) {
        m_scriptingObserver.onWorkspaceChanged(m_scriptingObserver.userData, id);
    }
    return true;
}

bool Compositor::activateWorkspaceByNumber(std::uint32_t number, OutputId targetOutput)
{
    const WorkspaceId id = workspaceByNumber(number);
    return id.isValid() && activateWorkspace(id, targetOutput);
}

WorkspaceId Compositor::activeWorkspaceForOutput(OutputId outputId) const noexcept
{
    if (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput && outputId.isValid()) {
        if (const OutputHot* const oh = m_outputs.hot(outputId);
            oh && oh->activeWorkspace.isValid() && m_workspaces.alive(oh->activeWorkspace)) {
            return oh->activeWorkspace;
        }
    }
    return m_activeWorkspace;
}

std::vector<WorkspaceId> Compositor::workspacesForOutput(OutputId outputId) const
{
    if (m_workspaceConfig.mode != WorkspaceSwitchMode::PerOutput || !outputId.isValid()) {
        return m_workspaceOrder;
    }
    std::vector<WorkspaceId> out;
    for (const WorkspaceId wid : m_workspaceOrder) {
        if (const WorkspaceHot* const wh = m_workspaces.hot(wid); wh && wh->output == outputId) {
            out.push_back(wid);
        }
    }
    return out;
}

WorkspaceId Compositor::workspaceInDirection(WorkspaceId from, WorkspaceDirection direction, bool wrap) const noexcept
{
    const WorkspaceHot* const fromHot = m_workspaces.hot(from);
    if (!fromHot || (direction != WorkspaceDirection::Left && direction != WorkspaceDirection::Right)) {
        return {};
    }
    WorkspaceId first;
    WorkspaceId last;
    WorkspaceId previous;
    WorkspaceId next;
    for (const WorkspaceId wid : m_workspaceOrder) {
        const WorkspaceHot* const wh = m_workspaces.hot(wid);
        if (!wh || wh->output != fromHot->output) {
            continue;
        }
        if (!first.isValid()) {
            first = wid;
        }
        last = wid;
        if (wh->index + 1 == fromHot->index) {
            previous = wid;
        } else if (wh->index == fromHot->index + 1) {
            next = wid;
        }
    }
    const bool left = direction == WorkspaceDirection::Left;
    if (const WorkspaceId neighbor = left ? previous : next; neighbor.isValid()) {
        return neighbor;
    }
    const WorkspaceId other = left ? last : first;
    return wrap && other != from ? other : WorkspaceId{};
}

bool Compositor::stepWorkspace(WorkspaceDirection direction, OutputId targetOutput)
{
    return activateWorkspaceInDirection(direction, targetOutput, m_workspaceConfig.wrap);
}

bool Compositor::activateWorkspaceInDirection(WorkspaceDirection direction, OutputId targetOutput, bool wrap)
{
    const OutputId outId =
        (targetOutput.isValid() && m_outputs.alive(targetOutput)) ? targetOutput : defaultWorkspaceOutput();
    const WorkspaceId cur = activeWorkspaceForOutput(outId);
    const WorkspaceId next = workspaceInDirection(cur, direction, wrap);
    if (!next.isValid()) {
        return false;
    }
    return activateWorkspace(next, outId);
}

WorkspaceId Compositor::workspaceByNumber(std::uint32_t number) const noexcept
{
    for (const WorkspaceId wid : m_workspaces.ids()) {
        if (const WorkspaceHot* const wh = m_workspaces.hot(wid); wh && wh->number == number) {
            return wid;
        }
    }
    return {};
}

WorkspaceId Compositor::workspaceByUuid(std::string_view uuid) const noexcept
{
    if (uuid.empty()) {
        return {};
    }
    for (const WorkspaceId wid : m_workspaceOrder) {
        if (const WorkspaceCold* const wc = m_workspaces.cold(wid); wc && wc->uuid == uuid) {
            return wid;
        }
    }
    return {};
}

std::uint32_t Compositor::workspacePosition(WorkspaceId id) const noexcept
{
    for (std::size_t i = 0; i < m_workspaceOrder.size(); ++i) {
        if (m_workspaceOrder[i] == id) {
            return static_cast<std::uint32_t>(i + 1);
        }
    }
    return 0;
}

WorkspaceId Compositor::workspaceAtPosition(std::uint32_t position) const noexcept
{
    if (position == 0 || position > m_workspaceOrder.size()) {
        return {};
    }
    return m_workspaceOrder[position - 1];
}

bool Compositor::isViewOnWorkspace(ViewId viewId, WorkspaceId workspaceId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (vh->sticky || !workspaceId.isValid()) {
        return true;
    }
    if (vh->workspace == workspaceId) {
        return true;
    }
    if (vh->hasPinnedWorkspaces) {
        if (const ViewCold* const vc = m_views.cold(viewId)) {
            for (const WorkspaceId pinned : vc->pinnedWorkspaces) {
                if (pinned == workspaceId) {
                    return true;
                }
            }
        }
    }
    return false;
}

bool Compositor::isViewVisibleOnActiveWorkspace(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    return vh && !vh->minimized && isViewOfShownWorkspace(viewId);
}

bool Compositor::isViewOfShownWorkspace(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->mapped) {
        return false;
    }
    if (vh->tabGroup.isValid()) {
        if (const TabGroupHot* const tgh = m_tabGroups.hot(vh->tabGroup); tgh && tgh->activeView != viewId) {
            return false;
        }
    }
    const std::uint64_t activeTags = activeTagMaskForOutput(vh->output);
    if (activeTags != 0 && !isScratchpadActivelyShown(viewId)) {
        return vh->sticky || ((vh->tagMask & activeTags) != 0);
    }
    const WorkspaceId activeWs = (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput && vh->output.isValid())
        ? activeWorkspaceForOutput(vh->output)
        : m_activeWorkspace;
    return isViewOnWorkspace(viewId, activeWs);
}

RectI Compositor::openingGeometryFor(ViewId viewId)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || vh->mapped || !m_placementObserver.onViewOpening) {
        return {};
    }
    if (!vh->hasStableIdForMap) {
        prepareViewStableIdForMap(viewId);
        vh->hasStableIdForMap = true;
    }
    const RectI content = m_placementObserver.onViewOpening(m_placementObserver.userData, viewId);
    ViewHot* const placed = m_views.hot(viewId);
    if (content.isEmpty() || !placed) {
        return {};
    }
    (void)assignViewOutput(viewId, outputForFrame(content));
    placeUnmappedView(*placed, content, /*isStateGeometry=*/false);
    placed->hasExplicitGeometry = true;
    placed->fitAtInitialConfigure = false;
    return content;
}

bool Compositor::placeOpeningView(ViewId viewId, const RectI& content)
{
    if (!setViewGeometry(viewId, content, /*interactive=*/false, /*forceConfigure=*/false, /*skipAnimation=*/true)) {
        return false;
    }
    ViewHot* const vh = m_views.hot(viewId);
    if (vh && vh->mapped && vh->surface.isValid() && !committedFrameFits(*vh)) {
        vh->croppedLateClient = true;
        // An X11 client acknowledges no configure, so the crop ends when its size fits.
        vh->cropExpectedSerial = vh->isXwayland ? 0 : vh->geometryConfigureSerial;
        setViewContentClipped(*vh, true);
    }
    return true;
}

void Compositor::setXwaylandViewSecondary(ViewId viewId, bool secondary, ViewId parent)
{
    if (ViewHot* const vh = m_views.hot(viewId); vh && vh->isXwayland) {
        vh->isSecondaryXwayland = secondary;
        m_views.cold(viewId)->xwaylandParent = parent;
        restackViews();
        answerBlockedWindows();
    }
}

void Compositor::setXwaylandViewModal(ViewId viewId, bool modal)
{
    if (const ViewHot* const vh = m_views.hot(viewId); vh && vh->isXwayland) {
        ViewCold* const vc = m_views.cold(viewId);
        vc->xwaylandIsModal = modal;
        answerBlockedWindows();
    }
}

void Compositor::prepareViewStableIdForMap(ViewId viewId)
{
    ViewHot* const vh = m_views.hot(viewId);
    ViewCold* const vc = m_views.cold(viewId);
    if (!vh || !vc || std::exchange(vh->hasStableIdForMap, false)) {
        return;
    }
    if (vc->mapGeneration > 0 || vc->stableId.empty()) {
        vc->stableId = nextStableViewId(vh->isXwayland);
    }
    ++vc->mapGeneration;
}

void Compositor::offerFocusToNewView(ViewId viewId)
{
    if (ViewHot* const vh = m_views.hot(viewId)) {
        vh->mappedWithoutFocusNs = currentMonotonicNs();
        vh->mapSerial = ++m_stackSerial;
        vh->mapNs = currentMonotonicNs();
        vh->mapOutput = {};
        if (isViewFullscreen(viewId)) {
            vh->coverSerial = ++m_stackSerial;
            vh->coverOutput = vh->output;
            vh->coverWorkspace = vh->workspace;
        }
        // A motion from before is no choice between the fullscreen window and this one.
        m_pendingFfmByMotion = false;
        // The order can be from before a fullscreen window, when a client shows its window again.
        if (const auto it = std::ranges::find(m_raiseOrder, viewId);
            it != m_raiseOrder.end() && std::ranges::any_of(m_raiseOrder, [this](ViewId other) {
                return isViewFullscreen(other) && m_views.hot(other)->mapped;
            })) {
            std::rotate(it, it + 1, m_raiseOrder.end());
        }
        restackViews();
    }
    if (!m_input.activeView().isValid()) {
        focusView(viewId);
    }
}

void Compositor::applyActivationsBeforeMap(ViewId viewId)
{
    ViewCold* const vc = m_views.cold(viewId);
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vc || !vh || !vh->mapped) {
        return;
    }
    const SurfaceId surface = vh->surface;
    const std::vector<ViewCold::ActivationRequest> requests = std::exchange(vc->activationsBeforeMap, {});
    for (const ViewCold::ActivationRequest& request : requests) {
        handleSurfaceActivationRequest(surface, request.sourceSurface, request.appId, request.byUserAction);
    }
}

bool Compositor::awaitsFirstActivation(const ViewHot& view) const noexcept
{
    // Clients ask when they show the window. A later request is a call for attention.
    return view.mappedWithoutFocusNs != 0 && currentMonotonicNs() - view.mappedWithoutFocusNs <= kOpeningNs;
}

void Compositor::syncViewVisibility(ViewId viewId)
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return;
    }
    bool minimizeRetained = false;
    if (vh->mapped && hasActiveMinimizeTransform(viewId)) {
        bool tabActive = true;
        if (vh->tabGroup.isValid()) {
            if (const TabGroupHot* const tgh = m_tabGroups.hot(vh->tabGroup); tgh && tgh->activeView != viewId) {
                tabActive = false;
            }
        }
        const std::uint64_t activeTags = activeTagMaskForOutput(vh->output);
        bool wsActive = false;
        if (activeTags != 0 && !isScratchpadActivelyShown(viewId)) {
            wsActive = vh->sticky || ((vh->tagMask & activeTags) != 0);
        } else {
            const WorkspaceId activeWs =
                (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput && vh->output.isValid())
                ? activeWorkspaceForOutput(vh->output)
                : m_activeWorkspace;
            wsActive = isViewOnWorkspace(viewId, activeWs);
        }
        minimizeRetained = tabActive && wsActive;
    }
    const bool interactive = isViewVisibleOnActiveWorkspace(viewId);
    const bool visible = interactive || minimizeRetained;
    const SurfaceId viewSurface = vh->surface;
    m_scene.setEnabled(vh->viewRootNode, visible);
    if (viewSurface.isValid()) {
        if (const SurfaceHot* const sh = m_surfaces.hot(viewSurface)) {
            const bool showContent = !vh->shaded && sh->committed.mapped;
            m_scene.setEnabled(sh->containerNode, showContent);
            m_scene.setEnabled(sh->contentNode, showContent);
        }
        if (!interactive) {
            onTouchSurfaceUnmapped(viewSurface, /*includeSsd=*/true);
        } else if (vh->shaded) {
            onTouchSurfaceUnmapped(viewSurface, /*includeSsd=*/false);
        }
    }
    syncViewDecorations(viewId);
}

bool Compositor::setWorkspaceLayoutMode(WorkspaceId id, WorkspaceLayoutMode mode, std::string_view scriptId,
                                        bool chosen, bool* refused)
{
    if (refused) {
        *refused = false;
    }
    // Placement can change the row of the workspaces here, so look the workspace up after it.
    // A saved session without a mode gives none back, so an assignment of the settings stays.
    const bool isSaved = (!chosen && mode == WorkspaceLayoutMode::Default)
        || !m_placementObserver.isWorkspaceLayoutModeSaved
        || m_placementObserver.isWorkspaceLayoutModeSaved(m_placementObserver.userData, id);
    WorkspaceHot* const wh = m_workspaces.hot(id);
    WorkspaceCold* const wc = m_workspaces.cold(id);
    if (!wh || !wc) {
        return false;
    }
    while (!scriptId.empty() && (scriptId.front() == ' ' || scriptId.front() == '\t')) {
        scriptId.remove_prefix(1);
    }
    while (!scriptId.empty() && (scriptId.back() == ' ' || scriptId.back() == '\t')) {
        scriptId.remove_suffix(1);
    }
    std::string cleanedScript;
    if (!scriptId.empty()) {
        if (mode != WorkspaceLayoutMode::Luau && mode != WorkspaceLayoutMode::Autotile) {
            return false;
        }
        if (!isValidLayoutScriptId(scriptId)) {
            return false;
        }
        cleanedScript.assign(scriptId.data(), scriptId.size());
    }
    if (isSaved && wh->layoutMode == mode && wc->layoutScriptId == cleanedScript) {
        return true;
    }
    const WorkspaceLayoutMode oldMode = std::exchange(wh->layoutMode, mode);
    const std::string oldScript = std::exchange(wc->layoutScriptId, std::move(cleanedScript));
    std::vector<ViewId> workspaceViews;
    for (const ViewId vid : m_views.ids()) {
        ViewHot* const vh = m_views.hot(vid);
        if (!vh || vh->workspace != id || !vh->mapped) {
            continue;
        }
        // Placement lays the views out for the new mode, with configures that carry the tiled states. The tiled
        // states are sent after it.
        workspaceViews.push_back(vid);
        holdTiledStates(vid);
        if (vh->serverDecorations) {
            ++vh->titlebarCacheRevision;
            syncViewDecorations(vid);
        }
    }
    const bool taken = !m_placementObserver.onWorkspaceLayoutModeChanged
        || m_placementObserver.onWorkspaceLayoutModeChanged(m_placementObserver.userData, id, wh->layoutMode,
                                                            wc->layoutScriptId, chosen);
    if (!taken) {
        // Placement can have changed the row of the workspaces, so look the workspace up again.
        if (WorkspaceHot* const hot = m_workspaces.hot(id)) {
            hot->layoutMode = oldMode;
        }
        if (WorkspaceCold* const cold = m_workspaces.cold(id)) {
            cold->layoutScriptId = oldScript;
        }
        for (const ViewId vid : workspaceViews) {
            if (ViewHot* const vh = m_views.hot(vid); vh && vh->serverDecorations) {
                ++vh->titlebarCacheRevision;
                syncViewDecorations(vid);
            }
        }
    }
    if (refused) {
        *refused = !taken;
    }
    for (const ViewId vid : workspaceViews) {
        releaseTiledStates(vid);
        syncViewTiledStates(vid);
    }
    if (m_placementObserver.onWorkspacesUpdated) {
        m_placementObserver.onWorkspacesUpdated(m_placementObserver.userData);
    }
    return taken;
}

WorkspaceLayoutMode Compositor::workspaceLayoutMode(WorkspaceId id) const noexcept
{
    const WorkspaceHot* const wh = m_workspaces.hot(id);
    return wh ? wh->layoutMode : WorkspaceLayoutMode::Default;
}

std::string_view Compositor::workspaceLayoutScriptId(WorkspaceId id) const noexcept
{
    const WorkspaceCold* const wc = m_workspaces.cold(id);
    return wc ? std::string_view(wc->layoutScriptId) : std::string_view{};
}

WorkspaceLayoutMode Compositor::layoutModeAfter(WorkspaceLayoutMode mode) noexcept
{
    switch (mode) {
    case WorkspaceLayoutMode::Scroll:
        return WorkspaceLayoutMode::Snap;
    case WorkspaceLayoutMode::Snap:
        return WorkspaceLayoutMode::Autotile;
    case WorkspaceLayoutMode::Default:
    case WorkspaceLayoutMode::Autotile:
    case WorkspaceLayoutMode::Luau:
    case WorkspaceLayoutMode::Off:
        break;
    }
    return WorkspaceLayoutMode::Scroll;
}

WorkspaceLayoutMode Compositor::nextWorkspaceLayoutMode(WorkspaceId id) const
{
    const WorkspaceLayoutMode first = layoutModeAfter(workspaceLayoutMode(id));
    WorkspaceLayoutMode next = first;
    do {
        if (!m_placementObserver.isLayoutModeEnabled
            || m_placementObserver.isLayoutModeEnabled(m_placementObserver.userData, next)) {
            return next;
        }
        next = layoutModeAfter(next);
    } while (next != first);
    return first;
}

bool Compositor::cycleWorkspaceLayoutMode(WorkspaceId id)
{
    if (!m_workspaces.hot(id)) {
        return false;
    }
    const WorkspaceLayoutMode stored = workspaceLayoutMode(id);
    const WorkspaceLayoutMode next = nextWorkspaceLayoutMode(id);
    if (next == stored || (next == WorkspaceLayoutMode::Autotile && stored == WorkspaceLayoutMode::Luau)) {
        // No other mode is on, so the workspace keeps its mode and the script of the user.
        const std::string script(workspaceLayoutScriptId(id));
        return setWorkspaceLayoutMode(id, stored, script);
    }
    return setWorkspaceLayoutMode(id, next, {});
}

std::string Compositor::normalizeTagName(std::string_view raw)
{
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t')) {
        raw.remove_suffix(1);
    }
    if (raw.empty() || raw.size() > 48) {
        return {};
    }
    std::string out;
    out.reserve(raw.size());
    for (const char ch : raw) {
        char c = ch;
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        if (!ok) {
            return {};
        }
        out.push_back(c);
    }
    return out;
}

std::optional<std::uint8_t> Compositor::findTagBit(std::string_view normalized) const noexcept
{
    for (std::size_t i = 0; i < m_tagRegistry.size(); ++i) {
        if (m_tagRegistry[i] == normalized) {
            return static_cast<std::uint8_t>(i);
        }
    }
    return std::nullopt;
}

std::optional<std::uint8_t> Compositor::internTagBit(std::string_view normalized)
{
    if (normalized.empty()) {
        return std::nullopt;
    }
    if (const auto existing = findTagBit(normalized)) {
        return existing;
    }
    if (m_tagRegistry.size() >= kMaxKnownTags) {
        return std::nullopt;
    }
    const auto bit = static_cast<std::uint8_t>(m_tagRegistry.size());
    m_tagRegistry.emplace_back(normalized.data(), normalized.size());
    notifyStateChanged(StatePart::Tags);
    return bit;
}

void Compositor::syncAllViewVisibilitiesAfterTagChange()
{
    notifyStateChanged(StatePart::Tags);
    if (m_interactiveGrab.kind != InteractiveGrabKind::None
        && !isViewVisibleOnActiveWorkspace(m_interactiveGrab.view)) {
        endInteractiveGrab(/*cancelled=*/true);
    }
    for (const ViewId vid : m_views.ids()) {
        syncViewVisibility(vid);
    }
    syncGhostVisibility();
    damageAllOutputs();
    if (m_input.activeView().isValid() && !isViewVisibleOnActiveWorkspace(m_input.activeView())) {
        focusTopmostMappedView();
    }
    if (m_placementObserver.onWorkspacesUpdated) {
        m_placementObserver.onWorkspacesUpdated(m_placementObserver.userData);
    }
}

bool Compositor::addViewTag(ViewId viewId, std::string_view tag)
{
    ViewHot* const vh = m_views.hot(viewId);
    ViewCold* const vc = m_views.cold(viewId);
    if (!vh || !vc) {
        return false;
    }
    const std::string norm = normalizeTagName(tag);
    if (norm.empty()) {
        return false;
    }
    if (std::find(vc->tags.begin(), vc->tags.end(), norm) != vc->tags.end()) {
        return true;
    }
    if (vc->tags.size() >= kMaxTagsPerView) {
        return false;
    }
    const auto bit = internTagBit(norm);
    if (!bit.has_value()) {
        return false;
    }
    const bool wasBlocked = isViewBlockedFromScreencast(viewId);
    vc->tags.push_back(norm);
    std::sort(vc->tags.begin(), vc->tags.end());
    vh->tagMask |= (std::uint64_t{1} << *bit);
    syncViewVisibility(viewId);
    damageAllOutputs();
    if (isViewBlockedFromScreencast(viewId) != wasBlocked) {
        m_extImageCopyCapture.onScreencastPolicyChanged();
    }
    if (m_input.activeView() == viewId && !isViewVisibleOnActiveWorkspace(viewId)) {
        focusTopmostMappedView();
    }
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

bool Compositor::removeViewTag(ViewId viewId, std::string_view tag)
{
    ViewHot* const vh = m_views.hot(viewId);
    ViewCold* const vc = m_views.cold(viewId);
    if (!vh || !vc) {
        return false;
    }
    const std::string norm = normalizeTagName(tag);
    if (norm.empty()) {
        return false;
    }
    const auto it = std::find(vc->tags.begin(), vc->tags.end(), norm);
    if (it == vc->tags.end()) {
        return true;
    }
    const bool wasBlocked = isViewBlockedFromScreencast(viewId);
    vc->tags.erase(it);
    if (const auto bit = findTagBit(norm)) {
        vh->tagMask &= ~(std::uint64_t{1} << *bit);
    }
    syncViewVisibility(viewId);
    damageAllOutputs();
    if (isViewBlockedFromScreencast(viewId) != wasBlocked) {
        m_extImageCopyCapture.onScreencastPolicyChanged();
    }
    if (m_input.activeView() == viewId && !isViewVisibleOnActiveWorkspace(viewId)) {
        focusTopmostMappedView();
    }
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

bool Compositor::setViewTags(ViewId viewId, std::span<const std::string> tags)
{
    ViewHot* const vh = m_views.hot(viewId);
    ViewCold* const vc = m_views.cold(viewId);
    if (!vh || !vc) {
        return false;
    }
    std::vector<std::string> normalized;
    normalized.reserve(tags.size());
    std::size_t newTagCount = 0;
    for (const std::string& raw : tags) {
        const std::string norm = normalizeTagName(raw);
        if (norm.empty()) {
            return false;
        }
        if (std::find(normalized.begin(), normalized.end(), norm) != normalized.end()) {
            continue;
        }
        if (normalized.size() >= kMaxTagsPerView) {
            return false;
        }
        if (!findTagBit(norm).has_value()) {
            ++newTagCount;
        }
        normalized.push_back(norm);
    }
    if (m_tagRegistry.size() + newTagCount > kMaxKnownTags) {
        return false;
    }
    std::uint64_t newMask = 0;
    for (const std::string& norm : normalized) {
        const auto bit = internTagBit(norm);
        if (!bit.has_value()) {
            return false;
        }
        newMask |= (std::uint64_t{1} << *bit);
    }
    std::sort(normalized.begin(), normalized.end());
    if (vc->tags == normalized && vh->tagMask == newMask) {
        return true;
    }
    const bool wasBlocked = isViewBlockedFromScreencast(viewId);
    vc->tags = std::move(normalized);
    vh->tagMask = newMask;
    syncViewVisibility(viewId);
    damageAllOutputs();
    if (isViewBlockedFromScreencast(viewId) != wasBlocked) {
        m_extImageCopyCapture.onScreencastPolicyChanged();
    }
    if (m_input.activeView() == viewId && !isViewVisibleOnActiveWorkspace(viewId)) {
        focusTopmostMappedView();
    }
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

std::vector<std::string> Compositor::viewTags(ViewId viewId) const
{
    const ViewCold* const vc = m_views.cold(viewId);
    return vc ? vc->tags : std::vector<std::string>{};
}

std::vector<std::string> Compositor::allKnownTags() const
{
    std::vector<std::string> out = m_tagRegistry;
    std::sort(out.begin(), out.end());
    return out;
}

std::uint64_t Compositor::activeTagMaskForOutput(OutputId outputId) const noexcept
{
    if (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput && outputId.isValid()) {
        if (const OutputHot* const oh = m_outputs.hot(outputId)) {
            return oh->activeTagMask;
        }
    }
    return m_globalActiveTagMask;
}

bool Compositor::isTagViewActive(OutputId outputId) const noexcept
{
    if (outputId.isValid()) {
        return activeTagMaskForOutput(outputId) != 0;
    }
    if (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput) {
        for (const OutputId oid : m_outputs.ids()) {
            if (const OutputHot* const oh = m_outputs.hot(oid); oh && oh->activeTagMask != 0) {
                return true;
            }
        }
        return false;
    }
    return m_globalActiveTagMask != 0;
}

std::vector<std::string> Compositor::activeTagsForOutput(OutputId outputId) const
{
    const std::uint64_t mask = outputId.isValid() ? activeTagMaskForOutput(outputId) : m_globalActiveTagMask;
    std::vector<std::string> out;
    for (std::size_t i = 0; i < m_tagRegistry.size(); ++i) {
        if ((mask & (std::uint64_t{1} << i)) != 0) {
            out.push_back(m_tagRegistry[i]);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool Compositor::setActiveTags(std::span<const std::string> tags, OutputId targetOutput)
{
    const bool perOutput = (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput);
    OutputHot* targetOh = nullptr;
    if (perOutput && targetOutput.isValid()) {
        targetOh = m_outputs.hot(targetOutput);
        if (!targetOh) {
            return false;
        }
    }
    std::vector<std::string> normalized;
    normalized.reserve(tags.size());
    std::size_t newTagCount = 0;
    for (const std::string& raw : tags) {
        const std::string norm = normalizeTagName(raw);
        if (norm.empty()) {
            return false;
        }
        if (std::find(normalized.begin(), normalized.end(), norm) != normalized.end()) {
            continue;
        }
        if (!findTagBit(norm).has_value()) {
            ++newTagCount;
        }
        normalized.push_back(norm);
    }
    if (m_tagRegistry.size() + newTagCount > kMaxKnownTags) {
        return false;
    }
    std::uint64_t mask = 0;
    for (const std::string& norm : normalized) {
        const auto bit = internTagBit(norm);
        if (!bit.has_value()) {
            return false;
        }
        mask |= (std::uint64_t{1} << *bit);
    }
    if (targetOh) {
        if (targetOh->activeTagMask == mask) {
            return true;
        }
        targetOh->activeTagMask = mask;
    } else {
        bool anyChanged = (m_globalActiveTagMask != mask);
        m_globalActiveTagMask = mask;
        for (const OutputId oid : m_outputs.ids()) {
            if (OutputHot* const oh = m_outputs.hot(oid)) {
                if (oh->activeTagMask != mask) {
                    oh->activeTagMask = mask;
                    anyChanged = true;
                }
            }
        }
        if (!anyChanged) {
            return true;
        }
    }
    syncAllViewVisibilitiesAfterTagChange();
    if (m_scriptingObserver.onTagChanged && !m_shuttingDown) {
        m_scriptingObserver.onTagChanged(m_scriptingObserver.userData, targetOutput);
    }
    return true;
}

bool Compositor::toggleActiveTag(std::string_view tag, OutputId targetOutput)
{
    const bool perOutput = (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput);
    OutputHot* targetOh = nullptr;
    if (perOutput && targetOutput.isValid()) {
        targetOh = m_outputs.hot(targetOutput);
        if (!targetOh) {
            return false;
        }
    }
    const std::string norm = normalizeTagName(tag);
    if (norm.empty()) {
        return false;
    }
    const auto bit = internTagBit(norm);
    if (!bit.has_value()) {
        return false;
    }
    const std::uint64_t bitMask = (std::uint64_t{1} << *bit);
    if (targetOh) {
        targetOh->activeTagMask ^= bitMask;
    } else {
        m_globalActiveTagMask ^= bitMask;
        for (const OutputId oid : m_outputs.ids()) {
            if (OutputHot* const oh = m_outputs.hot(oid)) {
                oh->activeTagMask = m_globalActiveTagMask;
            }
        }
    }
    syncAllViewVisibilitiesAfterTagChange();
    if (m_scriptingObserver.onTagChanged && !m_shuttingDown) {
        m_scriptingObserver.onTagChanged(m_scriptingObserver.userData, targetOutput);
    }
    return true;
}

void Compositor::clearActiveTags(OutputId targetOutput)
{
    const bool perOutput = (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput);
    bool changed = false;
    if (perOutput && targetOutput.isValid()) {
        if (OutputHot* const oh = m_outputs.hot(targetOutput); oh && oh->activeTagMask != 0) {
            oh->activeTagMask = 0;
            changed = true;
        }
    } else {
        if (m_globalActiveTagMask != 0) {
            m_globalActiveTagMask = 0;
            changed = true;
        }
        for (const OutputId oid : m_outputs.ids()) {
            if (OutputHot* const oh = m_outputs.hot(oid); oh && oh->activeTagMask != 0) {
                oh->activeTagMask = 0;
                changed = true;
            }
        }
    }
    if (changed) {
        syncAllViewVisibilitiesAfterTagChange();
        if (m_scriptingObserver.onTagChanged && !m_shuttingDown) {
            m_scriptingObserver.onTagChanged(m_scriptingObserver.userData, targetOutput);
        }
    }
}

bool Compositor::moveViewToWorkspace(ViewId viewId, WorkspaceId workspaceId)
{
    ViewHot* vh = m_views.hot(viewId);
    const WorkspaceHot* const wsHot = m_workspaces.hot(workspaceId);
    if (!vh || !wsHot) {
        return false;
    }
    const OutputId wsOutput = (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput) ? wsHot->output : OutputId{};
    const bool notifiesOutputOrder = wsOutput.isValid() && m_outputs.alive(wsOutput);
    bool orderSucceeded = false;
    OutputOrderScope orderScope{m_placementObserver, notifiesOutputOrder,      viewId,        wsOutput,
                                workspaceId,         /*movesWholeGroup=*/true, orderSucceeded};
    if (notifiesOutputOrder && m_placementObserver.onViewOutputOrderAboutToRun) {
        m_placementObserver.onViewOutputOrderAboutToRun(m_placementObserver.userData, viewId, wsOutput, workspaceId,
                                                        /*movesWholeGroup=*/true);
        vh = m_views.hot(viewId);
        if (!vh || !m_workspaces.alive(workspaceId) || !m_outputs.alive(wsOutput)) {
            return false;
        }
    }
    const bool alreadySingle = (vh->workspace == workspaceId && !vh->hasPinnedWorkspaces);
    // A workspace of one output is a choice of that output too, also when the view has it already.
    vh->outputChosen = !vh->mapped && (vh->outputChosen || wsOutput.isValid());
    if (alreadySingle && (!wsOutput.isValid() || vh->output == wsOutput)) {
        orderSucceeded = true;
        return true;
    }
    if (vh->tabGroup.isValid()) {
        const TabGroupId gid = vh->tabGroup;
        if (TabGroupHot* const tgh = m_tabGroups.hot(gid)) {
            tgh->workspace = workspaceId;
        }
        std::vector<ViewId> members;
        if (const TabGroupCold* const tgc = m_tabGroups.cold(gid)) {
            members = tgc->views;
        }
        for (const ViewId member : members) {
            bool crossOutput = false;
            if (ViewHot* const mvh = m_views.hot(member)) {
                mvh->workspace = workspaceId;
                mvh->hasPinnedWorkspaces = false;
                crossOutput = (wsOutput.isValid() && m_outputs.alive(wsOutput) && mvh->output != wsOutput);
            }
            if (ViewCold* const mvc = m_views.cold(member)) {
                mvc->pinnedWorkspaces.clear();
            }
            if (crossOutput) {
                relocateViewGeometryToOutput(member, wsOutput);
            } else {
                keepFullscreenOutput(member);
            }
            syncViewVisibility(member);
        }
        damageAllOutputs();
        if (m_input.activeView().isValid() && !isViewVisibleOnActiveWorkspace(m_input.activeView())) {
            focusTopmostMappedView();
        }
        if (m_placementObserver.onViewStateChanged) {
            for (const ViewId member : members) {
                if (m_views.alive(member)) {
                    m_placementObserver.onViewStateChanged(m_placementObserver.userData, member);
                }
            }
        }
        for (const ViewId member : members) {
            if (const ViewHot* const mvh = m_views.hot(member); mvh && mvh->mapped && mvh->toplevel.isValid()) {
                m_xdgSessionManagement.onToplevelStateChanged(mvh->toplevel, /*persistNow=*/true);
            }
        }
        orderSucceeded = true;
        return true;
    }
    const bool crossOutput = (wsOutput.isValid() && m_outputs.alive(wsOutput) && vh->output != wsOutput);
    vh->workspace = workspaceId;
    vh->hasPinnedWorkspaces = false;
    if (ViewCold* const vc = m_views.cold(viewId)) {
        vc->pinnedWorkspaces.clear();
    }
    if (crossOutput) {
        relocateViewGeometryToOutput(viewId, wsOutput);
    } else {
        keepFullscreenOutput(viewId);
    }
    syncViewVisibility(viewId);
    damageAllOutputs();
    if (m_input.activeView() == viewId && !isViewVisibleOnActiveWorkspace(viewId)) {
        focusTopmostMappedView();
    }
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    if (const ViewHot* const curVh = m_views.hot(viewId); curVh && curVh->mapped && curVh->toplevel.isValid()) {
        m_xdgSessionManagement.onToplevelStateChanged(curVh->toplevel, /*persistNow=*/true);
    }
    orderSucceeded = true;
    return true;
}

bool Compositor::pinViewToWorkspace(ViewId viewId, WorkspaceId workspaceId)
{
    ViewHot* const vh = m_views.hot(viewId);
    ViewCold* const vc = m_views.cold(viewId);
    const WorkspaceHot* const wsHot = m_workspaces.hot(workspaceId);
    if (!vh || !vc || !wsHot) {
        return false;
    }
    // In PerOutput mode, pins stay within the view's owning output so a single view
    // is never split across two monitors.
    if (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput && vh->output.isValid() && wsHot->output.isValid()
        && wsHot->output != vh->output) {
        return false;
    }
    bool changed = false;
    if (!vh->workspace.isValid() || !m_workspaces.alive(vh->workspace)) {
        vh->workspace = workspaceId;
        changed = true;
    } else if (vh->workspace != workspaceId
               && std::find(vc->pinnedWorkspaces.begin(), vc->pinnedWorkspaces.end(), workspaceId)
                   == vc->pinnedWorkspaces.end()) {
        vc->pinnedWorkspaces.push_back(workspaceId);
        changed = true;
    }
    vh->hasPinnedWorkspaces = !vc->pinnedWorkspaces.empty();
    if (!changed) {
        return true;
    }
    syncViewVisibility(viewId);
    damageAllOutputs();
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

bool Compositor::unpinViewFromWorkspace(ViewId viewId, WorkspaceId workspaceId)
{
    ViewHot* const vh = m_views.hot(viewId);
    ViewCold* const vc = m_views.cold(viewId);
    if (!vh || !vc || !workspaceId.isValid()) {
        return false;
    }
    bool changed = false;
    if (vh->workspace == workspaceId) {
        if (vc->pinnedWorkspaces.empty()) {
            // A view must remain assigned to at least one workspace.
            return false;
        }
        vh->workspace = vc->pinnedWorkspaces.front();
        vc->pinnedWorkspaces.erase(vc->pinnedWorkspaces.begin());
        changed = true;
    } else {
        const auto oldSize = vc->pinnedWorkspaces.size();
        vc->pinnedWorkspaces.erase(std::remove(vc->pinnedWorkspaces.begin(), vc->pinnedWorkspaces.end(), workspaceId),
                                   vc->pinnedWorkspaces.end());
        changed = (vc->pinnedWorkspaces.size() != oldSize);
    }
    vh->hasPinnedWorkspaces = !vc->pinnedWorkspaces.empty();
    if (!changed) {
        return true;
    }
    syncViewVisibility(viewId);
    damageAllOutputs();
    if (m_input.activeView() == viewId && !isViewVisibleOnActiveWorkspace(viewId)) {
        focusTopmostMappedView();
    }
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

bool Compositor::setViewWorkspaces(ViewId viewId, std::span<const WorkspaceId> workspaces)
{
    ViewHot* const vh = m_views.hot(viewId);
    ViewCold* const vc = m_views.cold(viewId);
    if (!vh || !vc) {
        return false;
    }
    std::vector<WorkspaceId> deduped;
    deduped.reserve(workspaces.size());
    OutputId groupOutput;
    for (const WorkspaceId wid : workspaces) {
        const WorkspaceHot* const wsHot = m_workspaces.hot(wid);
        if (!wsHot) {
            continue;
        }
        if (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput && wsHot->output.isValid()) {
            if (!groupOutput.isValid()) {
                groupOutput = wsHot->output;
            } else if (wsHot->output != groupOutput) {
                return false;
            }
        }
        if (std::find(deduped.begin(), deduped.end(), wid) == deduped.end()) {
            deduped.push_back(wid);
        }
    }
    if (deduped.empty()) {
        return false;
    }
    const bool notifiesOutputOrder = (m_workspaceConfig.mode == WorkspaceSwitchMode::PerOutput && groupOutput.isValid()
                                      && m_outputs.alive(groupOutput));
    bool orderSucceeded = false;
    OutputOrderScope orderScope{m_placementObserver,       notifiesOutputOrder, viewId, groupOutput, deduped.front(),
                                /*movesWholeGroup=*/false, orderSucceeded};
    if (notifiesOutputOrder && m_placementObserver.onViewOutputOrderAboutToRun) {
        m_placementObserver.onViewOutputOrderAboutToRun(m_placementObserver.userData, viewId, groupOutput,
                                                        deduped.front(), /*movesWholeGroup=*/false);
    }
    ViewHot* const curView = m_views.hot(viewId);
    ViewCold* const curCold = m_views.cold(viewId);
    if (!curView || !curCold || (notifiesOutputOrder && !m_outputs.alive(groupOutput))) {
        return false;
    }
    for (const WorkspaceId wid : deduped) {
        if (!m_workspaces.alive(wid)) {
            return false;
        }
    }
    const bool crossOutput = (notifiesOutputOrder && curView->output != groupOutput);
    curView->workspace = deduped.front();
    curCold->pinnedWorkspaces.assign(deduped.begin() + 1, deduped.end());
    curView->hasPinnedWorkspaces = !curCold->pinnedWorkspaces.empty();
    curView->outputChosen = !curView->mapped && (curView->outputChosen || groupOutput.isValid());
    if (crossOutput) {
        relocateViewGeometryToOutput(viewId, groupOutput);
    } else {
        keepFullscreenOutput(viewId);
    }
    syncViewVisibility(viewId);
    damageAllOutputs();
    if (m_input.activeView() == viewId && !isViewVisibleOnActiveWorkspace(viewId)) {
        focusTopmostMappedView();
    }
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    orderSucceeded = true;
    return true;
}

std::vector<WorkspaceId> Compositor::viewWorkspaces(ViewId viewId) const
{
    std::vector<WorkspaceId> out;
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return out;
    }
    if (vh->workspace.isValid() && m_workspaces.alive(vh->workspace)) {
        out.push_back(vh->workspace);
    }
    if (vh->hasPinnedWorkspaces) {
        if (const ViewCold* const vc = m_views.cold(viewId)) {
            for (const WorkspaceId wid : vc->pinnedWorkspaces) {
                if (m_workspaces.alive(wid) && std::find(out.begin(), out.end(), wid) == out.end()) {
                    out.push_back(wid);
                }
            }
        }
    }
    return out;
}

ViewId Compositor::viewIdFromStableId(std::string_view stableId) const noexcept
{
    if (stableId.empty()) {
        return {};
    }
    for (const ViewId vid : m_views.ids()) {
        if (const ViewCold* const vc = m_views.cold(vid); vc && vc->stableId == stableId) {
            return vid;
        }
    }
    return {};
}

ViewId Compositor::viewIdFromSurface(SurfaceId surface) const noexcept
{
    const SurfaceHot* const sh = m_surfaces.hot(surface);
    if (!sh) {
        return {};
    }
    if (sh->xwaylandView.isValid()) {
        return sh->xwaylandView;
    }
    if (!sh->xdgSurface.isValid()) {
        return {};
    }
    const XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(sh->xdgSurface);
    if (!xdg || !xdg->toplevel.isValid()) {
        return {};
    }
    const XdgToplevelHot* const tl = m_xdgToplevels.hot(xdg->toplevel);
    return tl ? tl->view : ViewId{};
}

RectI clampRectToSizeHints(const RectI& target, const ViewSizeHints& hints) noexcept
{
    if (target.width <= 0 || target.height <= 0) {
        return target;
    }
    std::int64_t w = target.width;
    std::int64_t h = target.height;

    const std::int64_t minW = (hints.minWidth > 0) ? hints.minWidth : 1;
    const std::int64_t minH = (hints.minHeight > 0) ? hints.minHeight : 1;
    const std::int64_t maxW = (hints.maxWidth > 0) ? std::max(minW, static_cast<std::int64_t>(hints.maxWidth)) : 0;
    const std::int64_t maxH = (hints.maxHeight > 0) ? std::max(minH, static_cast<std::int64_t>(hints.maxHeight)) : 0;

    if (hints.fixedSize && hints.minWidth > 0 && hints.minHeight > 0) {
        return RectI{target.x, target.y, hints.minWidth, hints.minHeight};
    }

    if (w < minW) {
        w = minW;
    }
    if (h < minH) {
        h = minH;
    }
    if (maxW > 0 && w > maxW) {
        w = maxW;
    }
    if (maxH > 0 && h > maxH) {
        h = maxH;
    }

    if (hints.minAspectNum > 0 && hints.minAspectDen > 0) {
        const double minAspect = static_cast<double>(hints.minAspectNum) / static_cast<double>(hints.minAspectDen);
        if (static_cast<double>(w) / static_cast<double>(h) < minAspect) {
            const std::int64_t adjH =
                std::max<std::int64_t>(minH, static_cast<std::int64_t>(std::floor(static_cast<double>(w) / minAspect)));
            h = (maxH > 0) ? std::min(adjH, maxH) : adjH;
        }
    }
    if (hints.maxAspectNum > 0 && hints.maxAspectDen > 0) {
        const double maxAspect = static_cast<double>(hints.maxAspectNum) / static_cast<double>(hints.maxAspectDen);
        if (static_cast<double>(w) / static_cast<double>(h) > maxAspect) {
            const std::int64_t adjW =
                std::max<std::int64_t>(minW, static_cast<std::int64_t>(std::floor(static_cast<double>(h) * maxAspect)));
            w = (maxW > 0) ? std::min(adjW, maxW) : adjW;
        }
    }

    if (hints.widthInc > 1) {
        const std::int64_t baseW = (hints.baseWidth > 0) ? hints.baseWidth : minW;
        if (w > baseW) {
            const std::int64_t steps = (w - baseW) / hints.widthInc;
            w = std::max(minW, baseW + steps * hints.widthInc);
        }
    }
    if (hints.heightInc > 1) {
        const std::int64_t baseH = (hints.baseHeight > 0) ? hints.baseHeight : minH;
        if (h > baseH) {
            const std::int64_t steps = (h - baseH) / hints.heightInc;
            h = std::max(minH, baseH + steps * hints.heightInc);
        }
    }

    if (maxW > 0 && w > maxW) {
        w = maxW;
    }
    if (maxH > 0 && h > maxH) {
        h = maxH;
    }
    w = std::max<std::int64_t>(1, w);
    h = std::max<std::int64_t>(1, h);
    return RectI{target.x, target.y, static_cast<std::int32_t>(w), static_cast<std::int32_t>(h)};
}

bool Compositor::isViewMaximized(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (const XdgToplevelHot* const tl = vh->toplevel.isValid() ? m_xdgToplevels.hot(vh->toplevel) : nullptr) {
        return tl->maximized;
    }
    return vh->xwaylandMaximized;
}

bool Compositor::isViewFullscreen(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (const XdgToplevelHot* const tl = vh->toplevel.isValid() ? m_xdgToplevels.hot(vh->toplevel) : nullptr) {
        return tl->fullscreen;
    }
    return vh->xwaylandFullscreen;
}

ViewSizeHints Compositor::effectiveViewSizeHints(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return {};
    }
    ViewSizeHints hints = vh->sizeHints;
    if (const XdgToplevelHot* const tl = vh->toplevel.isValid() ? m_xdgToplevels.hot(vh->toplevel) : nullptr) {
        if (tl->minWidth > hints.minWidth) {
            hints.minWidth = tl->minWidth;
        }
        if (tl->minHeight > hints.minHeight) {
            hints.minHeight = tl->minHeight;
        }
        if (tl->maxWidth > 0 && (hints.maxWidth == 0 || tl->maxWidth < hints.maxWidth)) {
            hints.maxWidth = tl->maxWidth;
        }
        if (tl->maxHeight > 0 && (hints.maxHeight == 0 || tl->maxHeight < hints.maxHeight)) {
            hints.maxHeight = tl->maxHeight;
        }
    }
    return hints;
}

void Compositor::noteChosenGeometry(ViewId viewId, bool fromUser)
{
    if (ViewHot* const vh = m_views.hot(viewId); vh && !vh->hasZoneFrame) {
        vh->hasTileGeometry = false;
    }
    if (fromUser && m_placementObserver.onViewGeometryChosen && m_views.alive(viewId)) {
        m_placementObserver.onViewGeometryChosen(m_placementObserver.userData, viewId);
    }
}

bool Compositor::setViewGeometry(ViewId viewId, const RectI& geometry, bool interactive, bool forceConfigure,
                                 bool skipAnimation, OutputId layoutOutput)
{
    return setViewGeometryImpl(viewId, geometry, interactive, forceConfigure, skipAnimation, layoutOutput, nullptr);
}

bool Compositor::setViewGeometryImpl(ViewId viewId, const RectI& geometry, bool interactive, bool forceConfigure,
                                     bool skipAnimation, OutputId layoutOutput, bool* outputStateNotified)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || geometry.width <= 0 || geometry.height <= 0) {
        return false;
    }
    const RectI oldGeom = vh->geometry;
    const bool sizeChanged = (vh->geometry.width != geometry.width || vh->geometry.height != geometry.height);
    // A geometry that the compositor sets replaces a size that the client was to choose.
    vh->fitAfterConfigureSerial = 0;
    vh->fitAtInitialConfigure = false;
    // Before the initial configure, a state that the client set is a flag that the initial configure applies, so
    // a geometry that a caller sets then is the view's own. A state that the compositor applied keeps its mark:
    // setViewMaximized() and setViewFullscreen() mark the geometry that they set as that of the state.
    const bool inState = isViewMaximized(viewId) || isViewFullscreen(viewId);
    vh->geometryIsState = inState && (!isBeforeInitialConfigure(*vh) || vh->geometryIsState);

    if (skipAnimation && oldGeom != geometry) {
        cancelLayoutCrossfade(viewId);
    } else if (!interactive && !skipAnimation && !oldGeom.isEmpty() && oldGeom != geometry) {
        startLayoutCrossfadeIfEligible(viewId, oldGeom, geometry);
    }
    if (!interactive) {
        setMorphTargetSize(viewId, geometry, /*followsResize=*/false);
    }

    requestTabSize(viewId, geometry);
    vh->geometry = geometry;
    vh->pendingGeometry = geometry;
    vh->hasExplicitGeometry = true;
    if (vh->tabGroup.isValid()) {
        if (TabGroupHot* const tgh = m_tabGroups.hot(vh->tabGroup); tgh && tgh->activeView == viewId) {
            tgh->geometry = geometry;
        }
    }
    m_scene.setGeometry(vh->viewRootNode, geometry);
    if (vh->croppedLateClient) {
        setViewContentClipped(*vh, true);
    }
    // The output and the workspaces of the view follow its frame before the configure, because the tiled states of
    // the configure depend on them. The observers hear of the change after the configure.
    const OutputId prevOutput = vh->output;
    bool wsChanged = false;
    if (vh->surface.isValid()) {
        const OutputHot* const layoutOh = m_outputs.hot(layoutOutput);
        const OutputId nextOutput = layoutOh && layoutOh->enabled ? layoutOutput : outputForFrame(geometry);
        if (nextOutput.isValid()) {
            vh->output = nextOutput;
        }
        wsChanged = reconcileViewOutputWorkspaces(viewId, prevOutput);
    }
    if (!oldGeom.isEmpty()) {
        damageGlobalRect(viewDamageBounds(viewId, oldGeom));
    }
    damageGlobalRect(viewDamageBounds(viewId, geometry));
    {
        // A size configure follows: it carries the tiled states, so the decorations send no configure before it.
        bool configureFollows = false;
        if (const XdgToplevelHot* const tl = vh->toplevel.isValid() ? m_xdgToplevels.hot(vh->toplevel) : nullptr) {
            const XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(tl->xdgSurface);
            configureFollows =
                xdg && xdg->initialConfigureSent && (sizeChanged || interactive != tl->resizing || forceConfigure);
        }
        if (configureFollows) {
            holdTiledStates(viewId);
        }
        syncViewDecorations(viewId);
        if (configureFollows) {
            releaseTiledStates(viewId);
        }
    }
    if (vh->surface.isValid() && vh->blurNode.isValid()) {
        syncSurfaceBackgroundBlur(vh->surface);
    }

    if (vh->toplevel.isValid()) {
        if (XdgToplevelHot* const tl = m_xdgToplevels.hot(vh->toplevel)) {
            const bool resizingChanged = (interactive != tl->resizing);
            if (resizingChanged) {
                tl->resizing = interactive;
            }
            const XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(tl->xdgSurface);
            if ((sizeChanged || resizingChanged || forceConfigure) && xdg && xdg->initialConfigureSent) {
                vh->geometryConfigureSerial =
                    m_xdgShell.sendToplevelConfigure(vh->toplevel, geometry.width, geometry.height);
            }
        }
    } else if (vh->isXwayland && m_xwaylandHooks.onViewConfigure) {
        if (oldGeom != geometry || forceConfigure) {
            m_xwaylandHooks.onViewConfigure(m_xwaylandHooks.userData, viewId, geometry, interactive);
        }
    }

    if (vh->surface.isValid()) {
        if (vh->output != prevOutput) {
            (void)syncViewCrop(viewId);
        }
        syncSurfaceTreeMoved(vh->surface);
        if (outputStateNotified) {
            *outputStateNotified = (vh->output != prevOutput && wsChanged);
        }
        notifyViewOutputChange(viewId, prevOutput, wsChanged);
    }

    if (oldGeom != geometry && m_placementObserver.onViewGeometryChanged) {
        m_placementObserver.onViewGeometryChanged(m_placementObserver.userData, viewId, geometry);
    }
    if (const ViewHot* const curVh = m_views.hot(viewId); curVh && curVh->mapped && curVh->toplevel.isValid()) {
        m_xdgSessionManagement.onToplevelStateChanged(curVh->toplevel, /*persistNow=*/!interactive
                                                          && !curVh->interactiveMoving && !curVh->interactiveResizing);
    }
    return true;
}

bool Compositor::setViewFloating(ViewId viewId, bool floating)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (vh->floating == floating) {
        // The user asks for the float that the view has. It is the one of the user from now on.
        if (std::exchange(vh->floatsWithoutChoice, false)) {
            if (const TabGroupCold* const group = m_tabGroups.cold(vh->tabGroup)) {
                for (const ViewId tab : group->views) {
                    if (ViewHot* const tabVh = m_views.hot(tab)) {
                        tabVh->floatsWithoutChoice = false;
                    }
                }
            }
            if (vh->mapped && vh->toplevel.isValid()) {
                m_xdgSessionManagement.onToplevelStateChanged(vh->toplevel, /*persistNow=*/true);
            }
        }
        if (m_placementObserver.onViewFloatChosen) {
            m_placementObserver.onViewFloatChosen(m_placementObserver.userData, viewId, floating);
        }
        return true;
    }
    const TabGroupId gid = vh->tabGroup;
    std::vector<ViewId> affected;
    if (gid.isValid()) {
        if (const TabGroupCold* const tgc = m_tabGroups.cold(gid)) {
            affected = tgc->views;
        }
    }
    if (affected.empty()) {
        affected.push_back(viewId);
    }
    for (const ViewId member : affected) {
        // Placement can change the geometry of the view for its new state, with a configure that carries the
        // tiled states. The tiled states are sent after it.
        holdTiledStates(member);
        ViewHot* const mvh = m_views.hot(member);
        if (!mvh) {
            continue;
        }
        if (floating && hasTiledPlace(member)) {
            // The content of the tile stays, with the border of a free window. A zone keeps its outer frame.
            mvh->hasZoneFrame = false;
        }
        mvh->floating = floating;
        mvh->floatsWithoutChoice = mvh->floatsWithoutChoice && floating;
        if (XdgToplevelHot* const tl = mvh->toplevel.isValid() ? m_xdgToplevels.hot(mvh->toplevel) : nullptr) {
            tl->autoFloatedByDialog = false;
        }
        if (mvh->surface.isValid()) {
            syncSurfaceBackgroundBlur(mvh->surface);
        }
        ++mvh->titlebarCacheRevision;
        syncViewDecorations(member);
    }
    if (m_placementObserver.onViewStateChanged) {
        for (const ViewId member : affected) {
            if (m_views.alive(member)) {
                m_placementObserver.onViewStateChanged(m_placementObserver.userData, member);
            }
        }
    }
    for (const ViewId member : affected) {
        releaseTiledStates(member);
        syncViewTiledStates(member);
        if (const ViewHot* const mvh = m_views.hot(member); mvh && mvh->mapped && mvh->toplevel.isValid()) {
            m_xdgSessionManagement.onToplevelStateChanged(mvh->toplevel, /*persistNow=*/true);
        }
    }
    return true;
}

bool Compositor::setViewMaximized(ViewId viewId, bool maximized, bool forceConfigure)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    XdgToplevelHot* const tl = vh->toplevel.isValid() ? m_xdgToplevels.hot(vh->toplevel) : nullptr;
    const XdgSurfaceHot* const xdg = tl ? m_xdgSurfaces.hot(tl->xdgSurface) : nullptr;
    const bool prevMax = tl ? tl->maximized : vh->xwaylandMaximized;
    if (prevMax == maximized) {
        if (forceConfigure && tl && vh->toplevel.isValid() && xdg && xdg->initialConfigureSent) {
            (void)m_xdgShell.sendToplevelStateConfigure(vh->toplevel);
        }
        return true;
    }
    // A tile goes back to the output of its layout, also when its column is over another one.
    const OutputId placeOutput = ownTileOutput(viewId);
    OutputId targetLayoutOutput;
    // A layout that waits for the client already gave the view a new place.
    const RectI waiting = takeWaitingPlace(viewId);
    storePlace(viewId, waiting);
    if (!waiting.isEmpty()) {
        keepGrabLayout(viewId, waiting, placeOutput.isValid() ? placeOutput : outputForFrame(waiting), {});
    }
    if (tl) {
        tl->maximized = maximized;
    } else if (vh->isXwayland) {
        vh->xwaylandMaximized = maximized;
    }
    // While a mapped client chooses its size after a state, the geometry is still that of the state, not its own.
    // An unmapped view has its own geometry or none.
    const RectI ownGeometry = !waiting.isEmpty() ? waiting
        : vh->mapped && vh->waitsForClientSize() ? RectI{}
                                                 : requestedGeometry(viewId);
    // The new state decides the size. letClientChooseSize() sets the serial again when the client chooses.
    vh->fitAfterConfigureSerial = 0;
    if (prevMax && !maximized) {
        dropPendingResize(viewId);
    }

    RectI target = vh->geometry;
    bool clientChoosesSize = false;
    if (isViewFullscreen(viewId)) {
        // Fullscreen keeps the output geometry. Only record what leaving fullscreen goes back to: the maximized
        // area (setViewFullscreen reads the state), or the size from before both states.
        if (maximized) {
            // A client fullscreen before the initial configure is only a flag: the geometry is still its own.
            if (!vh->geometryIsState) {
                vh->preFullscreenGeometry = ownGeometry;
            }
            vh->preMaximizedGeometry = vh->preFullscreenGeometry;
        } else if (!vh->preMaximizedGeometry.isEmpty()) {
            vh->preFullscreenGeometry = vh->preMaximizedGeometry;
        }
        // The client can still commit frames of its size from before fullscreen, and the geometry takes that size.
        if (const RectI area = fullscreenGeometryFor(viewId); vh->geometryIsState && !area.isEmpty()) {
            target = area;
        }
    } else if (maximized) {
        vh->preMaximizedGeometry = ownGeometry;
        if (const RectI area = maximizedGeometryFor(viewId); !area.isEmpty()) {
            target = area;
        }
    } else if (!vh->preMaximizedGeometry.isEmpty()) {
        target = vh->preMaximizedGeometry;
        targetLayoutOutput = placeOutput;
        const OutputId clampOutput = placeOutput.isValid() ? placeOutput : enabledOutputAt(target, vh->output);
        if (const OutputHot* const oh = m_outputs.hot(clampOutput)) {
            const RectI area = oh->workArea();
            target = clampContentGeometryToUsableArea(viewId, target, area);
        }
        target = takeTabPlace(viewId, target);
    } else {
        // Maximized from the initial configure: no size of its own to go back to, so the client chooses one. A
        // geometry that is already its own (a rule placed it before the initial configure) stays.
        clientChoosesSize = tl != nullptr && vh->geometryIsState;
    }

    if (clientChoosesSize) {
        // A layout that still waits for the client must not apply its target over the size that the client chooses.
        m_layoutTransactions.removeView(*this, viewId);
        letClientChooseSize(*vh);
    } else {
        if (!target.isEmpty() && (target != vh->geometry || target != vh->pendingGeometry)) {
            // A layout that still waits for the client must not apply its target over the new state.
            (void)releaseViewFromLayoutTransaction(viewId, target, targetLayoutOutput);
        } else if (tl && vh->toplevel.isValid() && xdg && xdg->initialConfigureSent) {
            (void)m_xdgShell.sendToplevelConfigure(vh->toplevel, vh->geometry.width, vh->geometry.height);
        }
        // The geometry, changed or not, belongs to the new state.
        if (ViewHot* const stateVh = m_views.hot(viewId)) {
            stateVh->geometryIsState = isViewMaximized(viewId) || isViewFullscreen(viewId);
        }
    }
    if (vh->isXwayland && m_xwaylandHooks.onViewStateChanged) {
        m_xwaylandHooks.onViewStateChanged(m_xwaylandHooks.userData, viewId, vh->xwaylandMaximized,
                                           vh->xwaylandFullscreen, vh->minimized);
    }

    if (ViewHot* const afterVh = m_views.hot(viewId)) {
        ++afterVh->titlebarCacheRevision;
    }
    syncViewDecorations(viewId);
    m_foreignToplevel.onViewUpdated(viewId);
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    if (prevMax && !maximized) {
        restartResizeGrab(viewId);
    }
    if (const ViewHot* const curVh = m_views.hot(viewId); curVh && curVh->mapped && curVh->toplevel.isValid()) {
        m_xdgSessionManagement.onToplevelStateChanged(curVh->toplevel, /*persistNow=*/true);
    }
    return true;
}

bool Compositor::setViewFullscreen(ViewId viewId, bool fullscreen, bool forceConfigure, OutputId targetOutput)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    const OutputHot* const targetOh = fullscreen ? m_outputs.hot(targetOutput) : nullptr;
    const bool hasValidTargetOutput = targetOh && targetOh->enabled;
    const bool outputChanged = hasValidTargetOutput && vh->output != targetOutput;
    XdgToplevelHot* const tl = vh->toplevel.isValid() ? m_xdgToplevels.hot(vh->toplevel) : nullptr;
    const XdgSurfaceHot* const xdg = tl ? m_xdgSurfaces.hot(tl->xdgSurface) : nullptr;
    const bool prevFs = tl ? tl->fullscreen : vh->xwaylandFullscreen;
    if (prevFs == fullscreen && !outputChanged) {
        if (forceConfigure && tl && vh->toplevel.isValid() && xdg && xdg->initialConfigureSent) {
            (void)m_xdgShell.sendToplevelStateConfigure(vh->toplevel);
        }
        return true;
    }
    // A tile goes back to the output of its layout, also when its column is over another one.
    const OutputId placeOutput = ownTileOutput(viewId);
    OutputId targetLayoutOutput;
    if (fullscreen && vh->shaded) {
        (void)setViewShaded(viewId, false);
    }
    // A layout that waits for the client already gave the view a new place.
    const RectI waiting = takeWaitingPlace(viewId);
    storePlace(viewId, waiting);
    if (!waiting.isEmpty()) {
        keepGrabLayout(viewId, waiting, placeOutput.isValid() ? placeOutput : outputForFrame(waiting), {});
    }
    bool workspaceChanged = false;
    if (fullscreen) {
        if (!prevFs) {
            vh->fullscreenHomeOutput = {};
        }
        if (outputChanged) {
            if (!vh->fullscreenHomeOutput.isValid()) {
                vh->fullscreenHomeOutput = vh->output;
            }
            workspaceChanged = assignViewOutput(viewId, targetOutput);
            if (vh->output == vh->fullscreenHomeOutput) {
                vh->fullscreenHomeOutput = {};
            }
        }
    } else {
        // The area of a maximized view is that of its output, so the output comes back before the area is computed.
        const OutputId leftOutput = vh->output;
        workspaceChanged = isViewMaximized(viewId) && assignViewOutput(viewId, vh->fullscreenHomeOutput);
        vh->fullscreenHomeOutput = {};
        // A layout can have given the view a place on the output that it leaves.
        RectI& place = vh->preMaximizedGeometry;
        const OutputHot* const homeOh = m_outputs.hot(vh->output);
        if (const OutputId storedOn = enabledOutputAt(place, leftOutput);
            homeOh && vh->output != leftOutput && !place.isEmpty() && storedOn != vh->output) {
            place = rectOnOutput(place, m_outputs.hot(storedOn), *homeOh);
        }
    }
    // The geometry to go back to: that from before maximize, and none while the client chooses its size after
    // a state, because the geometry is still that of the state.
    // A client maximize before the initial configure is only a flag: the geometry is still its own, and it is
    // also the geometry that leaving maximize goes back to.
    RectI ownGeometry = waiting.isEmpty() ? requestedGeometry(viewId) : waiting;
    if (isViewMaximized(viewId) && vh->geometryIsState) {
        ownGeometry = vh->preMaximizedGeometry;
    } else if (isViewMaximized(viewId)) {
        if (fullscreen && !prevFs) {
            vh->preMaximizedGeometry = ownGeometry;
        }
    } else if (waiting.isEmpty() && vh->mapped && vh->waitsForClientSize()) {
        ownGeometry = {};
    }
    if (tl) {
        tl->fullscreen = fullscreen;
    } else if (vh->isXwayland) {
        vh->xwaylandFullscreen = fullscreen;
    }
    // A player can end the state for a moment. So the serial goes away with the next commit only, and the state that
    // comes back covers no new window.
    if (fullscreen && vh->coverSerial == 0) {
        vh->coverSerial = ++m_stackSerial;
        vh->coverOutput = vh->output;
        vh->coverWorkspace = vh->workspace;
    }
    restackViews();
    // The new state decides the size. letClientChooseSize() sets the serial again when the client chooses.
    vh->fitAfterConfigureSerial = 0;
    if (prevFs && !fullscreen) {
        dropPendingResize(viewId);
    }

    RectI target = vh->geometry;
    bool clientChoosesSize = false;
    if (fullscreen) {
        if (!prevFs) {
            vh->preFullscreenGeometry = ownGeometry;
        }
        if (const RectI area = fullscreenGeometryFor(viewId); !area.isEmpty()) {
            target = area;
        }
    } else if (isViewMaximized(viewId)) {
        if (const RectI area = maximizedGeometryFor(viewId); !area.isEmpty()) {
            target = area;
        }
    } else if (vh->preFullscreenGeometry.isEmpty()) {
        // Fullscreen from the initial configure: no size of its own to go back to, so the client chooses one. A
        // geometry that is already its own (a rule placed it before the initial configure) stays.
        clientChoosesSize = tl != nullptr && vh->geometryIsState;
    } else {
        target = vh->preFullscreenGeometry;
        targetLayoutOutput = placeOutput;
        const OutputId clampOutput = placeOutput.isValid() ? placeOutput : enabledOutputAt(target, vh->output);
        if (const OutputHot* const oh = m_outputs.hot(clampOutput)) {
            const RectI area = oh->workArea();
            if (!area.isEmpty()) {
                target = clampContentGeometryToUsableArea(viewId, target, area);
            }
        }
        target = takeTabPlace(viewId, target);
    }

    if (clientChoosesSize) {
        // A layout that still waits for the client must not apply its target over the size that the client chooses.
        m_layoutTransactions.removeView(*this, viewId);
        letClientChooseSize(*vh);
    } else {
        if (!target.isEmpty() && (target != vh->geometry || target != vh->pendingGeometry)) {
            // A layout that still waits for the client must not apply its target over the new state.
            (void)releaseViewFromLayoutTransaction(viewId, target, targetLayoutOutput);
        } else if (tl && vh->toplevel.isValid() && xdg && xdg->initialConfigureSent) {
            (void)m_xdgShell.sendToplevelConfigure(vh->toplevel, vh->geometry.width, vh->geometry.height);
        }
        // The geometry, changed or not, belongs to the new state.
        if (ViewHot* const stateVh = m_views.hot(viewId)) {
            stateVh->geometryIsState = isViewMaximized(viewId) || isViewFullscreen(viewId);
        }
    }
    if (vh->isXwayland && m_xwaylandHooks.onViewStateChanged) {
        m_xwaylandHooks.onViewStateChanged(m_xwaylandHooks.userData, viewId, vh->xwaylandMaximized,
                                           vh->xwaylandFullscreen, vh->minimized);
    }

    if (workspaceChanged) {
        syncViewVisibility(viewId);
    }
    syncViewDecorations(viewId);
    m_foreignToplevel.onViewUpdated(viewId);
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    if (prevFs && !fullscreen) {
        restartResizeGrab(viewId);
    }
    if (const ViewHot* const curVh = m_views.hot(viewId); curVh && curVh->mapped && curVh->toplevel.isValid()) {
        m_xdgSessionManagement.onToplevelStateChanged(curVh->toplevel, /*persistNow=*/true);
    }
    return true;
}

RectI Compositor::maximizedGeometryFor(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    const OutputHot* const oh = vh ? m_outputs.hot(vh->output) : nullptr;
    if (!oh) {
        return {};
    }
    return frameToContentGeometry(viewId, oh->workArea());
}

RectI Compositor::fullscreenGeometryFor(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    const OutputHot* const oh = vh ? m_outputs.hot(vh->output) : nullptr;
    return oh ? oh->logicalGeometry : RectI{};
}

RectI Compositor::placeToplevelForInitialState(XdgToplevelId toplevelId)
{
    XdgToplevelHot* const tl = m_xdgToplevels.hot(toplevelId);
    if (!tl) {
        return {};
    }
    const ViewId viewId = tl->view;
    OutputId requestedOutput;
    if (XdgToplevelCold* const tlc = m_xdgToplevels.cold(toplevelId)) {
        requestedOutput = tlc->requestedFullscreenOutput;
        tlc->requestedFullscreenOutput = {};
    }
    if (!tl->fullscreen && !tl->maximized) {
        return {};
    }
    if (tl->fullscreen && requestedOutput.isValid()) {
        ViewHot* const requesting = m_views.hot(viewId);
        const OutputId ownOutput = requesting ? requesting->output : OutputId{};
        (void)assignViewOutput(viewId, requestedOutput);
        // A remap has a geometry of its own on the output that it leaves.
        if (requesting && requesting->output != ownOutput && !requesting->geometryIsState
            && !requesting->geometry.isEmpty()) {
            requesting->fullscreenHomeOutput = ownOutput;
        }
    }
    // xdg-shell: a client may set a state before its initial commit, and the initial configure must honor it
    // with the size of that state. With 0x0 the client keeps its own size and only draws as fullscreen.
    const RectI target = tl->fullscreen ? fullscreenGeometryFor(viewId) : maximizedGeometryFor(viewId);
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || target.isEmpty()) {
        return {};
    }
    // A remap, or a view that IPC placed before its initial commit, goes back to its own geometry when it leaves
    // the state. A state that the compositor applied already recorded that geometry. A restore geometry of a
    // state that already ended is older than the current one.
    if (!vh->geometryIsState && !vh->geometry.isEmpty()) {
        if (tl->maximized) {
            vh->preMaximizedGeometry = vh->geometry;
        }
        if (tl->fullscreen) {
            vh->preFullscreenGeometry = vh->geometry;
        }
    }
    // A client maximize over a fullscreen that the compositor applied: leaving both goes back to the geometry from
    // before fullscreen, as setViewMaximized() records it.
    if (tl->maximized && tl->fullscreen && vh->preMaximizedGeometry.isEmpty()) {
        vh->preMaximizedGeometry = vh->preFullscreenGeometry;
    }
    vh->fitAtInitialConfigure = false;
    ++vh->titlebarCacheRevision;
    placeUnmappedView(*vh, target, /*isStateGeometry=*/true);
    return target;
}

void Compositor::discardToplevelState(XdgToplevelId toplevelId)
{
    XdgToplevelHot* const tl = m_xdgToplevels.hot(toplevelId);
    if (!tl) {
        return;
    }
    const bool wasMaximized = tl->maximized;
    const bool wasFullscreen = tl->fullscreen;
    tl->maximized = false;
    tl->fullscreen = false;
    if (XdgToplevelCold* const tlc = m_xdgToplevels.cold(toplevelId)) {
        tlc->requestedFullscreenOutput = {};
    }
    ViewHot* const vh = m_views.hot(tl->view);
    if (!vh) {
        return;
    }
    vh->fitAfterConfigureSerial = 0;
    if (wasMaximized || wasFullscreen) {
        // Go back to the geometry from before the state, on the enabled output that holds it. The client
        // chooses its size again, and that size is fitted.
        vh->fitAtInitialConfigure = true;
        RectI restore = wasMaximized ? vh->preMaximizedGeometry : vh->preFullscreenGeometry;
        if (!restore.isEmpty()) {
            const OutputId restoreOutput = enabledOutputAt(restore, vh->output);
            (void)assignViewOutput(tl->view, restoreOutput);
            if (const OutputHot* const oh = m_outputs.hot(vh->output)) {
                restore = clampContentGeometryToUsableArea(tl->view, restore, oh->workArea());
            }
        } else {
            (void)assignViewOutput(tl->view, vh->fullscreenHomeOutput);
            vh->hasExplicitGeometry = false;
        }
        placeUnmappedView(*vh, restore, /*isStateGeometry=*/false);
        ++vh->titlebarCacheRevision;
    }
    vh->preMaximizedGeometry = {};
    vh->preFullscreenGeometry = {};
    vh->fullscreenHomeOutput = {};
    // The requests that came after the last queued reset are for the remap. Apply them at that reset only.
    const XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(tl->xdgSurface);
    if (xdg && xdg->queuedResets > 0) {
        return;
    }
    if (XdgToplevelCold* const tlc = m_xdgToplevels.cold(toplevelId)) {
        if (tlc->maximizedAfterReset) {
            tl->maximized = *tlc->maximizedAfterReset;
        }
        if (tlc->fullscreenAfterReset) {
            tl->fullscreen = *tlc->fullscreenAfterReset;
            tlc->requestedFullscreenOutput = tlc->fullscreenOutputAfterReset;
        }
        tlc->maximizedAfterReset.reset();
        tlc->fullscreenAfterReset.reset();
        tlc->fullscreenOutputAfterReset = {};
    }
}

bool Compositor::isBeforeInitialConfigure(const ViewHot& vh) const noexcept
{
    const XdgToplevelHot* const tl = vh.toplevel.isValid() ? m_xdgToplevels.hot(vh.toplevel) : nullptr;
    const XdgSurfaceHot* const xdg = tl ? m_xdgSurfaces.hot(tl->xdgSurface) : nullptr;
    return xdg && !xdg->initialConfigureSent;
}

bool Compositor::hasNoSizeYet(const ViewHot& vh) const noexcept
{
    return vh.toplevel.isValid() && !vh.mapped && vh.geometry.isEmpty();
}

void Compositor::fitAtMapOnChosenOutput(ViewHot& vh)
{
    const XdgToplevelHot* const tl = m_xdgToplevels.hot(vh.toplevel);
    const XdgSurfaceHot* const xdg = tl ? m_xdgSurfaces.hot(tl->xdgSurface) : nullptr;
    if (xdg && xdg->initialConfigureSent) {
        // The client has its 0x0 already, and it can be drawing its first buffer for it.
        vh.fitAfterConfigureSerial = xdg->lastSentSerial;
    } else {
        vh.fitAtInitialConfigure = true;
    }
}

void Compositor::placeUnmappedView(ViewHot& vh, const RectI& target, bool isStateGeometry)
{
    vh.geometryIsState = isStateGeometry;
    vh.geometry = target;
    vh.pendingGeometry = target;
    m_scene.setGeometry(vh.viewRootNode, target);
}

void Compositor::letClientChooseSize(ViewHot& vh)
{
    // The next size is the client's own.
    vh.geometryIsState = false;
    if (!vh.mapped) {
        // The state ended before the first buffer: the placement at map chooses the position.
        placeUnmappedView(vh, RectI{}, /*isStateGeometry=*/false);
        vh.hasExplicitGeometry = false;
    }
    const XdgToplevelHot* const tl = m_xdgToplevels.hot(vh.toplevel);
    const XdgSurfaceHot* const xdg = tl ? m_xdgSurfaces.hot(tl->xdgSurface) : nullptr;
    if (!xdg || !xdg->initialConfigureSent || xdg->queuedResets > 0) {
        // The initial configure sends the 0x0 and sets the fit.
        vh.fitAfterConfigureSerial = 0;
        vh.fitAtInitialConfigure = true;
        return;
    }
    vh.fitAfterConfigureSerial = m_xdgShell.sendToplevelConfigure(vh.toplevel, 0, 0);
}

void Compositor::handleToplevelStateRequest(XdgToplevelId toplevelId, bool fullscreen, bool enable, OutputId output)
{
    XdgToplevelHot* const tl = m_xdgToplevels.hot(toplevelId);
    XdgToplevelCold* const tlc = m_xdgToplevels.cold(toplevelId);
    const XdgSurfaceHot* const xdg = tl ? m_xdgSurfaces.hot(tl->xdgSurface) : nullptr;
    if (!tl || !tlc || !xdg) {
        return;
    }
    if (xdg->queuedResets > 0) {
        // A null-buffer commit waits in the queue: the request is for the remap, after that reset.
        if (fullscreen) {
            tlc->fullscreenAfterReset = enable;
            tlc->fullscreenOutputAfterReset = enable ? output : OutputId{};
        } else {
            tlc->maximizedAfterReset = enable;
        }
        return;
    }
    if (xdg->initialConfigureSent) {
        if (fullscreen) {
            (void)setViewFullscreen(tl->view, enable, /*forceConfigure=*/true, enable ? output : OutputId{});
        } else {
            (void)setViewMaximized(tl->view, enable, /*forceConfigure=*/true);
        }
        return;
    }
    if (!enable) {
        unsetToplevelStateBeforeConfigure(toplevelId, fullscreen);
        return;
    }
    // The initial configure applies the state, with the size of this output for fullscreen.
    if (fullscreen) {
        tl->fullscreen = true;
        tlc->requestedFullscreenOutput = output;
    } else {
        tl->maximized = true;
    }
}

void Compositor::unsetToplevelStateBeforeConfigure(XdgToplevelId toplevelId, bool fullscreen)
{
    XdgToplevelHot* const tl = m_xdgToplevels.hot(toplevelId);
    if (!tl) {
        return;
    }
    if (fullscreen) {
        if (XdgToplevelCold* const tlc = m_xdgToplevels.cold(toplevelId)) {
            tlc->requestedFullscreenOutput = {};
        }
    }
    if (const ViewHot* const vh = m_views.hot(tl->view); vh && vh->geometryIsState) {
        (void)(fullscreen ? setViewFullscreen(tl->view, false) : setViewMaximized(tl->view, false));
        return;
    }
    (fullscreen ? tl->fullscreen : tl->maximized) = false;
}

OutputId Compositor::enabledOutputAt(const RectI& rect, OutputId fallback) const noexcept
{
    const std::int32_t cx = rect.x + rect.width / 2;
    const std::int32_t cy = rect.y + rect.height / 2;
    for (const OutputId oid : m_outputs.ids()) {
        const OutputHot* const oh = m_outputs.hot(oid);
        if (oh && oh->enabled && oh->logicalGeometry.contains(cx, cy)) {
            return oid;
        }
    }
    return fallback;
}

bool Compositor::assignViewOutput(ViewId viewId, OutputId outputId)
{
    ViewHot* const vh = m_views.hot(viewId);
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!vh || !oh || !oh->enabled || vh->output == outputId) {
        return false;
    }
    vh->output = outputId;
    return !m_suppressWorkspaceReconcile && reconcileViewWorkspacesForOutput(viewId, outputId);
}

bool Compositor::setViewIconGeometry(ViewId viewId, const RectI& iconRect)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    vh->iconGeometry = iconRect;
    return true;
}

RectI Compositor::viewIconGeometry(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    return vh ? vh->iconGeometry : RectI{};
}

bool Compositor::setViewMinimized(ViewId viewId, bool minimized)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (vh->minimized == minimized) {
        return true;
    }
    if (minimized) {
        if (m_workspaceStream.overviewHoveredView == viewId) {
            m_workspaceStream.overviewHoveredView = {};
            damageAllOutputs();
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
    }

    // A window that still fades in goes on from the opacity that it shows.
    const Transform2DState* const fading = activeTransform2DForView(viewId);
    const float fadeOpacity = fading ? std::clamp(fading->curOpacity, 0.0f, 1.0f) : 1.0f;
    const bool animate = m_effectsConfig.animationsEnabled && m_effectsConfig.windowAnimMs > 0 && !m_shuttingDown
        && vh->mapped && !vh->geometry.isEmpty() && !vh->animationsExcluded;
    const bool wasVisibleOnWs = isViewVisibleOnActiveWorkspace(viewId);
    const bool needsGhost = minimized && animate && wasVisibleOnWs && vh->viewRootNode.isValid();
    SnapshotCaptureResult cap;
    const bool isShownPicture = needsGhost
        && captureShownView(viewId, SnapshotCaptureFlags::Immediate | SnapshotCaptureFlags::IncludeDecorations, cap);
    const std::uint64_t uncropped = isShownPicture ? uncroppedOutputs(viewId) : 0;
    // Cancel any in-flight minimize/unminimize ghost, layout crossfade, or 2D transform on this view.
    cancelGhostsForView(viewId);
    cancelLayoutCrossfade(viewId);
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
    if (vh->viewRootNode.isValid()) {
        m_scene.setOpacity(vh->viewRootNode, vh->opacity);
    }

    const std::uint32_t minDurMs = m_accessibility.reducedMotion
        ? std::min<std::uint32_t>(m_effectsConfig.windowAnimMs, kReducedMotionFadeMs)
        : m_effectsConfig.windowAnimMs;
    const float viewBaseOpacity = std::clamp(vh->opacity, 0.0f, 1.0f);
    const RectI iconRect = resolveMinimizeIconRect(viewId);
    const RectI departure = isShownPicture && !cap.frameRect.isEmpty() ? cap.frameRect : vh->geometry;

    float offsetToIconX = 0.0f;
    float offsetToIconY = 0.0f;
    if (!m_accessibility.reducedMotion && !iconRect.isEmpty() && !vh->geometry.isEmpty()) {
        const float frameCx = static_cast<float>(departure.x) + static_cast<float>(departure.width) * 0.5f;
        const float frameCy = static_cast<float>(departure.y) + static_cast<float>(departure.height) * 0.5f;
        const float iconCx = static_cast<float>(iconRect.x) + static_cast<float>(iconRect.width) * 0.5f;
        const float iconCy = static_cast<float>(iconRect.y) + static_cast<float>(iconRect.height) * 0.5f;
        offsetToIconX = iconCx - frameCx;
        offsetToIconY = iconCy - frameCy;
    }

    bool spawnedMinimizeGhost = false;
    if (needsGhost) {
        float pictureOpacity = 1.0f;
        if (isShownPicture
            || captureForAnimation(viewId, SnapshotCaptureFlags::Immediate | SnapshotCaptureFlags::IncludeDecorations,
                                   cap, pictureOpacity)) {
            if (!isShownPicture) {
                pictureOpacity *= fadeOpacity;
            }
            if (cap.canvasRect.isEmpty()) {
                cap.canvasRect = vh->geometry;
            }
            if (cap.frameRect.isEmpty()) {
                cap.frameRect = vh->geometry;
            }
            const NodeId ghostNode = m_scene.createNode(NodeKind::Snapshot, m_layerWindows, "minimize-ghost");
            if (ghostNode.isValid()) {
                m_scene.placeBefore(ghostNode, vh->viewRootNode);
                GhostHot hot;
                hot.sceneNode = ghostNode;
                hot.output = vh->output;
                hot.workspace = vh->workspace;
                hot.sourceView = viewId;
                hot.frameRect = cap.frameRect;
                hot.canvasRect = cap.canvasRect;
                hot.canvasExact = cap.canvasExact;
                hot.iconRect = iconRect;
                hot.snapshotTextureId = cap.textureId;
                hot.bufferTransform = cap.bufferTransform;
                hot.formatFlags = cap.formatFlags;
                hot.fromScaleX = 1.0f;
                hot.fromScaleY = 1.0f;
                hot.toScaleX = m_accessibility.reducedMotion ? 1.0f : 0.25f;
                hot.toScaleY = m_accessibility.reducedMotion ? 1.0f : 0.25f;
                hot.fromOffsetX = 0.0f;
                hot.fromOffsetY = 0.0f;
                hot.toOffsetX = offsetToIconX;
                hot.toOffsetY = offsetToIconY;
                hot.fromOpacity = pictureOpacity;
                hot.toOpacity = 0.0f;
                hot.curScaleX = 1.0f;
                hot.curScaleY = 1.0f;
                hot.curOpacity = pictureOpacity;
                hot.progress = 0.0f;
                hot.startTimeNs = currentMonotonicNs();
                hot.durationNs = static_cast<std::uint64_t>(minDurMs) * 1'000'000ULL;
                hot.motionTrackId = startMotionTrack(vh->output, MotionEventKind::WindowMinimize, minDurMs, viewId);
                hot.legSeed = nextLegSeed();
                hot.kind = GhostKind::Minimize;
                hot.isReversed = true;
                hot.isCompositeTexture = cap.isComposite;
                hot.sticky = vh->sticky;
                hot.blockedFromScreencast = cap.isPrivate || isViewBlockedFromScreencast(viewId);
                hot.uncroppedOutputs = uncropped;
                hot.active = true;

                GhostCold cold;
                if (const ViewCold* const vc = m_views.cold(viewId)) {
                    cold.debugLabel = vc->title.empty() ? vc->appId : vc->title;
                }
                const GhostId gid = m_ghosts.emplace(std::move(hot), std::move(cold));
                m_scene.setView(ghostNode, ViewId{}); // Non-interactive
                m_scene.setGhost(ghostNode, gid);
                // The icon can be in another part of the output.
                const RectI crop = viewCrop(viewId);
                const OutputHot* const oh = m_outputs.hot(vh->output);
                const bool leavesCrop =
                    !crop.isEmpty() && !iconRect.isEmpty() && iconRect.intersected(crop) != iconRect;
                m_scene.setCrop(ghostNode, leavesCrop && oh ? oh->logicalGeometry : crop);
                m_scene.setDrawnElsewhere(ghostNode, uncropped != 0);
                m_scene.setExternalTextureId(ghostNode, cap.textureId);
                m_scene.setGeometry(ghostNode, cap.canvasRect);
                m_scene.setOpacity(ghostNode, pictureOpacity);
                m_scene.setEnabled(ghostNode, true);
                spawnedMinimizeGhost = true;
            } else if (m_snapshotHooks.onReleaseSnapshot) {
                m_snapshotHooks.onReleaseSnapshot(m_snapshotHooks.userData, cap.textureId);
            }
        }
    }

    vh->minimized = minimized;

    if (minimized && animate && wasVisibleOnWs && !spawnedMinimizeGhost && vh->viewRootNode.isValid()) {
        // When no GPU snapshot hook is installed, keep the live view visible
        // and non-interactive via hitTestNodeReverse until the minimize transform finishes.
        Transform2DState tr;
        tr.view = viewId;
        tr.iconRect = iconRect;
        tr.fromScaleX = 1.0f;
        tr.fromScaleY = 1.0f;
        tr.toScaleX = m_accessibility.reducedMotion ? 1.0f : 0.25f;
        tr.toScaleY = m_accessibility.reducedMotion ? 1.0f : 0.25f;
        tr.fromOffsetX = 0.0f;
        tr.fromOffsetY = 0.0f;
        tr.toOffsetX = offsetToIconX;
        tr.toOffsetY = offsetToIconY;
        tr.fromOpacity = fadeOpacity;
        tr.toOpacity = 0.0f;
        tr.curScaleX = 1.0f;
        tr.curScaleY = 1.0f;
        tr.curOpacity = fadeOpacity;
        tr.progress = 0.0f;
        tr.startTimeNs = currentMonotonicNs();
        tr.durationNs = static_cast<std::uint64_t>(minDurMs) * 1'000'000ULL;
        tr.motionTrackId = startMotionTrack(vh->output, MotionEventKind::WindowMinimize, minDurMs, viewId);
        tr.legSeed = nextLegSeed();
        tr.kind = TransformAnimationKind::Minimize;
        tr.isReversed = true;
        tr.active = true;
        m_transform2Ds.push_back(tr);
    }

    syncBuiltInViewTransformers(viewId);
    syncViewVisibility(viewId);

    if (!minimized && animate && isViewVisibleOnActiveWorkspace(viewId) && vh->viewRootNode.isValid()) {
        Transform2DState tr;
        tr.view = viewId;
        tr.iconRect = iconRect;
        tr.fromScaleX = m_accessibility.reducedMotion ? 1.0f : 0.25f;
        tr.fromScaleY = m_accessibility.reducedMotion ? 1.0f : 0.25f;
        tr.toScaleX = 1.0f;
        tr.toScaleY = 1.0f;
        tr.fromOffsetX = offsetToIconX;
        tr.fromOffsetY = offsetToIconY;
        tr.toOffsetX = 0.0f;
        tr.toOffsetY = 0.0f;
        tr.fromOpacity = 0.0f;
        tr.toOpacity = 1.0f;
        tr.curScaleX = tr.fromScaleX;
        tr.curScaleY = tr.fromScaleY;
        tr.curOffsetX = tr.fromOffsetX;
        tr.curOffsetY = tr.fromOffsetY;
        tr.curOpacity = tr.fromOpacity;
        tr.progress = 0.0f;
        tr.startTimeNs = currentMonotonicNs();
        tr.durationNs = static_cast<std::uint64_t>(minDurMs) * 1'000'000ULL;
        tr.motionTrackId = startMotionTrack(vh->output, MotionEventKind::WindowUnminimize, minDurMs, viewId);
        tr.legSeed = nextLegSeed();
        tr.kind = TransformAnimationKind::Unminimize;
        tr.isReversed = false;
        tr.active = true;
        m_transform2Ds.push_back(tr);
        syncBuiltInViewTransformers(viewId);
        m_scene.setOpacity(vh->viewRootNode, tr.curOpacity * viewBaseOpacity);
    }

    damageAllOutputs();
    if (minimized && m_input.activeView() == viewId) {
        focusTopmostMappedView();
    }
    if (vh->isXwayland && m_xwaylandHooks.onViewStateChanged) {
        m_xwaylandHooks.onViewStateChanged(m_xwaylandHooks.userData, viewId, vh->xwaylandMaximized,
                                           vh->xwaylandFullscreen, vh->minimized);
    }
    m_foreignToplevel.onViewUpdated(viewId);
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    if (const ViewHot* const curVh = m_views.hot(viewId); curVh && curVh->mapped && curVh->toplevel.isValid()) {
        m_xdgSessionManagement.onToplevelStateChanged(curVh->toplevel, /*persistNow=*/true);
    }
    return true;
}

void Compositor::notifyXwaylandViewState(ViewId viewId)
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (vh && vh->isXwayland && m_xwaylandHooks.onViewStateChanged) {
        m_xwaylandHooks.onViewStateChanged(m_xwaylandHooks.userData, viewId, vh->xwaylandMaximized,
                                           vh->xwaylandFullscreen, vh->minimized);
    }
}

bool Compositor::setViewSticky(ViewId viewId, bool sticky)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (vh->sticky == sticky) {
        return true;
    }
    vh->sticky = sticky;
    ++vh->titlebarCacheRevision;
    if (!sticky) {
        (void)reconcileViewWorkspacesForOutput(viewId, vh->output);
        // The window stays where the user sees it. Its own workspace can be gone.
        if (const WorkspaceId shown = activeWorkspaceForOutput(vh->output); !isViewOnWorkspace(viewId, shown)) {
            (void)moveViewToWorkspace(viewId, shown);
        }
    }
    syncViewVisibility(viewId);
    syncViewDecorations(viewId);
    damageAllOutputs();
    if (m_input.activeView() == viewId && !isViewVisibleOnActiveWorkspace(viewId)) {
        focusTopmostMappedView();
    }
    m_foreignToplevel.onViewUpdated(viewId);
    notifyXwaylandViewState(viewId);
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

bool Compositor::setViewKeepAbove(ViewId viewId, bool keepAbove)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (vh->keepAbove == keepAbove) {
        return true;
    }
    vh->keepAbove = keepAbove;
    ++vh->titlebarCacheRevision;
    if (keepAbove) {
        vh->keepBelow = false;
        raiseView(viewId);
    } else {
        restackViews();
    }
    if (!vh->ssdBounds.isEmpty()) {
        damageGlobalRect(vh->ssdBounds);
    }
    notifyXwaylandViewState(viewId);
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

bool Compositor::setViewKeepBelow(ViewId viewId, bool keepBelow)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (vh->keepBelow == keepBelow) {
        return true;
    }
    vh->keepBelow = keepBelow;
    if (keepBelow) {
        const bool wasKeepAbove = vh->keepAbove;
        vh->keepAbove = false;
        lowerView(viewId);
        if (wasKeepAbove) {
            ++vh->titlebarCacheRevision;
            if (!vh->ssdBounds.isEmpty()) {
                damageGlobalRect(vh->ssdBounds);
            }
        }
    } else {
        restackViews();
    }
    notifyXwaylandViewState(viewId);
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

bool Compositor::setViewNoBorder(ViewId viewId, bool noBorder)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (vh->noBorder == noBorder) {
        return true;
    }
    const ExclusiveInsets prevInsets = viewDecorationInsets(viewId);
    vh->noBorder = noBorder;
    syncViewDecorations(viewId);
    if (vh->mapped && prevInsets != viewDecorationInsets(viewId)) {
        const bool clamped = clampMappedViewToOutputUsableArea(viewId);
        if (!clamped) {
            if (const ViewHot* const afterVh = m_views.hot(viewId);
                afterVh && m_placementObserver.onViewGeometryChanged) {
                m_placementObserver.onViewGeometryChanged(m_placementObserver.userData, viewId, afterVh->geometry);
            }
        }
    }
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

bool Compositor::setViewClientNoBorder(ViewId viewId, bool noBorder)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (vh->clientNoBorder == noBorder) {
        return true; // A client can write the same hint again, and that is no new wish.
    }
    vh->clientNoBorder = noBorder;
    return setViewNoBorder(viewId, noBorder || vh->borderHiddenByRule);
}

bool Compositor::setViewOpacity(ViewId viewId, float opacity)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    const float clamped = std::isfinite(opacity) ? std::clamp(opacity, 0.0f, 1.0f) : 1.0f;
    if (std::abs(vh->opacity - clamped) <= 1e-4f) {
        return true;
    }
    vh->opacity = clamped;
    if (vh->viewRootNode.isValid()) {
        float effective = clamped;
        if (const Transform2DState* const tr = activeTransform2DForView(viewId)) {
            effective = std::clamp(tr->curOpacity * clamped, 0.0f, 1.0f);
        }
        m_scene.setOpacity(vh->viewRootNode, effective);
    }
    const RectI dmg = viewDamageBounds(viewId, vh->geometry).united(vh->ssdBounds);
    if (!dmg.isEmpty()) {
        damageGlobalRect(dmg);
    }
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

float Compositor::viewOpacity(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    return vh ? vh->opacity : 1.0f;
}

bool Compositor::setViewScrollFactor(ViewId viewId, float factor)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    const float clamped = std::isfinite(factor) ? std::clamp(factor, kMinViewScrollFactor, kMaxViewScrollFactor) : 1.0f;
    if (vh->scrollFactor == clamped) {
        return true;
    }
    vh->scrollFactor = clamped;
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

float Compositor::viewScrollFactor(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    return vh ? vh->scrollFactor : 1.0f;
}

bool Compositor::setViewKeepPlacement(ViewId viewId, bool keep)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    vh->keepPlacement = keep;
    return true;
}

bool Compositor::isViewKeepPlacement(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    return vh && vh->keepPlacement;
}

bool Compositor::setViewAnimationsExcluded(ViewId viewId, bool excluded)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (vh->animationsExcluded == excluded) {
        return true;
    }
    vh->animationsExcluded = excluded;
    if (excluded) {
        cancelLayoutCrossfade(viewId);
        cancelTabSwitch(viewId);
        m_heldMoves.erase(std::remove_if(m_heldMoves.begin(), m_heldMoves.end(),
                                         [viewId](const HeldMoveState& hm) {
                                             return hm.view == viewId;
                                         }),
                          m_heldMoves.end());
        bool canceledMinimize = false;
        for (Transform2DState& tr : m_transform2Ds) {
            if (tr.view == viewId) {
                if (tr.kind == TransformAnimationKind::Minimize) {
                    canceledMinimize = true;
                }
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
            if (vh->viewRootNode.isValid()) {
                m_scene.setOpacity(vh->viewRootNode, vh->opacity);
            }
            const RectI dmg = viewDamageBounds(viewId, vh->geometry).united(vh->ssdBounds);
            if (!dmg.isEmpty()) {
                damageGlobalRect(dmg);
            }
            if (canceledMinimize) {
                syncViewVisibility(viewId);
            }
        }
        removeWobblyMesh(viewId);
        syncBuiltInViewTransformers(viewId);
    }
    return true;
}

bool Compositor::isViewAnimationsExcluded(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    return vh && vh->animationsExcluded;
}

bool Compositor::setViewDecorationsExcluded(ViewId viewId, bool excluded)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (vh->decorationsExcluded == excluded) {
        return true;
    }
    vh->decorationsExcluded = excluded;
    const RectI dmg = viewDamageBounds(viewId, vh->geometry).united(vh->ssdBounds);
    if (!dmg.isEmpty()) {
        damageGlobalRect(dmg);
    }
    return true;
}

bool Compositor::isViewDecorationsExcluded(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    return vh && vh->decorationsExcluded;
}

bool Compositor::isRuleShieldedSurface(SurfaceId surfaceId) const noexcept
{
    if (!surfaceId.isValid()) {
        return true;
    }
    const SurfaceHot* const sh = m_surfaces.hot(surfaceId);
    if (!sh) {
        return true;
    }
    switch (sh->role) {
    case SurfaceRole::XdgToplevel:
        return false;
    case SurfaceRole::XwaylandSurface:
        return sh->xwaylandOverrideRedirect;
    case SurfaceRole::None:
    case SurfaceRole::Subsurface:
    case SurfaceRole::XdgPopup:
    case SurfaceRole::Cursor:
    case SurfaceRole::LayerSurface:
    case SurfaceRole::SessionLock:
    case SurfaceRole::DragIcon:
    case SurfaceRole::InputPopup:
        return true;
    }
    return true;
}

bool Compositor::isRuleShieldedView(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->surface.isValid()) {
        return true;
    }
    return isRuleShieldedSurface(vh->surface);
}

bool Compositor::moveViewToOutput(ViewId viewId, OutputId outputId)
{
    forgetOutputOfView(viewId);
    ViewHot* vh = m_views.hot(viewId);
    const OutputHot* oh = m_outputs.hot(outputId);
    if (!vh || !oh) {
        return false;
    }
    bool orderSucceeded = false;
    OutputOrderScope orderScope{m_placementObserver, /*active=*/true,           viewId,        outputId,
                                WorkspaceId{},       /*movesWholeGroup=*/false, orderSucceeded};
    if (m_placementObserver.onViewOutputOrderAboutToRun) {
        m_placementObserver.onViewOutputOrderAboutToRun(m_placementObserver.userData, viewId, outputId, WorkspaceId{},
                                                        /*movesWholeGroup=*/false);
        vh = m_views.hot(viewId);
        oh = m_outputs.hot(outputId);
        if (!vh || !oh) {
            return false;
        }
    }
    const OutputId prevOutput = vh->output;
    vh->output = outputId;
    vh->outputChosen = !vh->mapped;
    bool wsChanged = false;
    if (prevOutput != outputId) {
        wsChanged = reconcileViewWorkspacesForOutput(viewId, outputId);
    }
    const RectI area = oh->workArea();
    RectI target = moveStateToOutput(viewId, prevOutput, outputId);
    if (prevOutput == outputId && vh->mapped && target.isEmpty()) {
        // A waiting layout can take the view away. A free view that lies outside the output comes back to it.
        bool staysThere = false;
        if (const LayoutTransactionEntry* const entry = m_layoutTransactions.entryFor(viewId)) {
            const OutputId ofTile = tileOutput(viewId, entry->output);
            staysThere = (ofTile.isValid() ? ofTile : outputForFrame(entry->targetGeometry)) == outputId;
        } else {
            staysThere = hasTiledPlace(viewId) || viewFrameGeometry(viewId).intersects(oh->logicalGeometry);
        }
        if (staysThere) {
            orderSucceeded = true;
            return true; // The view keeps its tile, its zone or its free place.
        }
    }
    const bool clientChooses = target.isEmpty() && hasNoSizeYet(*vh);
    if (target.isEmpty()) {
        const ExclusiveInsets insets = viewDecorationInsets(viewId);
        const std::int32_t availW = std::max<std::int32_t>(1, area.width - insets.left - insets.right);
        const std::int32_t availH = std::max<std::int32_t>(1, area.height - insets.top - insets.bottom);
        const std::int32_t w =
            std::min(vh->geometry.width > 0 ? vh->geometry.width : std::max<std::int32_t>(1, availW / 2), availW);
        const std::int32_t h =
            std::min(vh->geometry.height > 0 ? vh->geometry.height : std::max<std::int32_t>(1, availH / 2), availH);
        const std::int32_t nx = area.x + insets.left + std::max<std::int32_t>(0, (availW - w) / 2);
        const std::int32_t ny = area.y + insets.top + std::max<std::int32_t>(0, (availH - h) / 2);
        target = RectI{nx, ny, w, h};
    }
    if (clientChooses) {
        fitAtMapOnChosenOutput(*vh);
    }
    const bool endsLayout = !clientChooses && prevOutput == outputId && m_layoutTransactions.entryFor(viewId);
    const bool ok = clientChooses || setGeometryOnNewOutput(viewId, target);
    if (ok && endsLayout && m_placementObserver.onLayoutEndedByOrder) {
        m_placementObserver.onLayoutEndedByOrder(m_placementObserver.userData, viewId);
    }
    if (ok && prevOutput != outputId) {
        syncViewVisibility(viewId);
        if (const ViewHot* const curVh = m_views.hot(viewId); curVh && curVh->output == outputId) {
            m_foreignToplevel.onViewUpdated(viewId);
        }
        if (wsChanged && m_placementObserver.onViewStateChanged) {
            m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
        }
    }
    if (ok) {
        if (const ViewHot* const curVh = m_views.hot(viewId); curVh && curVh->mapped && curVh->toplevel.isValid()) {
            m_xdgSessionManagement.onToplevelStateChanged(curVh->toplevel, /*persistNow=*/true);
        }
    }
    orderSucceeded = ok;
    return ok;
}

void Compositor::closeView(ViewId viewId)
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return;
    }
    if (vh->toplevel.isValid()) {
        m_xdgShell.sendToplevelClose(vh->toplevel);
    } else if (vh->isXwayland && m_xwaylandHooks.onViewClose) {
        m_xwaylandHooks.onViewClose(m_xwaylandHooks.userData, viewId);
    }
}

void Compositor::setDecorationMode(DecorationMode mode)
{
    if (m_decorationMode == mode) {
        return;
    }
    m_decorationMode = mode;
    m_xdgDecoration.reconfigureAll();
    const std::vector<ViewId> viewIds = m_views.ids();
    for (const ViewId vid : viewIds) {
        if (ViewHot* const vh = m_views.hot(vid);
            vh && vh->isXwayland && vh->serverDecorations != (mode != DecorationMode::ClientSide)) {
            const ExclusiveInsets prevInsets = viewDecorationInsets(vid);
            const ExclusiveInsets prevTileInsets = viewTileDecorationInsets(vid);
            vh->serverDecorations = (mode != DecorationMode::ClientSide);
            syncViewDecorations(vid);
            const bool insetsChanged = (prevInsets != viewDecorationInsets(vid));
            const bool tileInsetsChanged = (prevTileInsets != viewTileDecorationInsets(vid));
            const bool mapped = vh->mapped;
            if (mapped && insetsChanged) {
                const bool clamped = clampMappedViewToOutputUsableArea(vid);
                if (!clamped) {
                    if (const ViewHot* const afterVh = m_views.hot(vid);
                        afterVh && m_placementObserver.onViewGeometryChanged) {
                        m_placementObserver.onViewGeometryChanged(m_placementObserver.userData, vid, afterVh->geometry);
                    }
                }
            }
            // The engines lay out the minimum with the tile insets. A fullscreen or maximized
            // view keeps its current insets, so this is the only report of the change.
            if (mapped && tileInsetsChanged) {
                notifyViewSizeHintsChanged(vid);
            }
            // A rule can hide the border only from now on.
            if (mapped && m_views.hot(vid) && m_placementObserver.onViewStateChanged) {
                m_placementObserver.onViewStateChanged(m_placementObserver.userData, vid);
            }
        }
    }
    damageAllOutputs();
}

void Compositor::setDecorationPalette(const DecorationPalette& palette)
{
    if (m_decorationPalette == palette) {
        return;
    }
    m_decorationPalette = palette;
    setDecorationStyle(DecorationStyle(m_configuredDecorationStyle));
}

const std::array<float, 4>& Compositor::chipColor() const noexcept
{
    return isBackgroundBlurAvailable() ? m_decorationPalette.shellSurface : m_decorationPalette.surface;
}

void Compositor::setDecorationStyle(const DecorationStyle& style)
{
    const bool enabledChanged = (m_decorationStyle.enabled != style.enabled);
    const std::int32_t prevTbH = m_decorationStyle.resolvedTitleBarHeight();
    const std::int32_t prevBw = m_decorationStyle.borderWidth;
    const std::uint64_t nextThemeRev = m_decorationStyle.themeRevision + 1;
    const float textScale = m_decorationStyle.textScale;
    const std::vector<ViewId> viewIds = m_views.ids();
    struct ViewDecorationSnapshot
    {
        ViewId id;
        ExclusiveInsets insets;
        ExclusiveInsets tileInsets;
        bool serverDecorations = false;
    };
    std::vector<ViewDecorationSnapshot> prevSnapshots;
    prevSnapshots.reserve(viewIds.size());
    for (const ViewId vid : viewIds) {
        const ViewHot* const vh = m_views.hot(vid);
        prevSnapshots.push_back(ViewDecorationSnapshot{
            .id = vid,
            .insets = viewDecorationInsets(vid),
            .tileInsets = viewTileDecorationInsets(vid),
            .serverDecorations = vh ? vh->serverDecorations : false,
        });
    }

    m_configuredDecorationStyle = style;
    m_decorationStyle = style.withPalette(m_decorationPalette);
    m_decorationStyle.chipColor = chipColor();
    m_decorationStyle.textScale = textScale;
    m_decorationStyle.titleBarHeight = std::clamp<std::int32_t>(m_decorationStyle.titleBarHeight, 0, 128);
    m_decorationStyle.borderWidth = std::clamp<std::int32_t>(m_decorationStyle.borderWidth, 0, 32);
    m_decorationStyle.inactiveBorderWidth = std::clamp<std::int32_t>(m_decorationStyle.inactiveBorderWidth, 0, 32);
    m_decorationStyle.shadowRadius = std::clamp<std::int32_t>(m_decorationStyle.shadowRadius, 0, 128);
    m_decorationStyle.leftButtonCount = std::min<std::uint8_t>(m_decorationStyle.leftButtonCount, 5u);
    m_decorationStyle.rightButtonCount = std::min<std::uint8_t>(m_decorationStyle.rightButtonCount, 5u);
    m_decorationStyle.themeRevision = nextThemeRev;
    const bool insetsMayHaveChanged = enabledChanged || (prevTbH != m_decorationStyle.resolvedTitleBarHeight())
        || (prevBw != m_decorationStyle.borderWidth);
    if (enabledChanged) {
        m_xdgDecoration.reconfigureAll();
    }
    for (const ViewDecorationSnapshot& snap : prevSnapshots) {
        if (ViewHot* const vh = m_views.hot(snap.id)) {
            ++vh->titlebarCacheRevision;
        }
        syncViewDecorations(snap.id);
        if (insetsMayHaveChanged) {
            if (const ViewHot* const vh = m_views.hot(snap.id); vh && vh->mapped) {
                const bool handledByReconfigure =
                    m_decorationStyle.enabled && (vh->serverDecorations != snap.serverDecorations);
                if (!handledByReconfigure && snap.insets != viewDecorationInsets(snap.id)) {
                    const bool clamped = clampMappedViewToOutputUsableArea(snap.id);
                    if (!clamped) {
                        if (const ViewHot* const afterVh = m_views.hot(snap.id);
                            afterVh && m_placementObserver.onViewGeometryChanged) {
                            m_placementObserver.onViewGeometryChanged(m_placementObserver.userData, snap.id,
                                                                      afterVh->geometry);
                        }
                    }
                }
            }
        }
    }
    // The minimum a view tiles at counts the tile insets, which change with the style even
    // where the current insets do not (a floating, maximized or fullscreen view), so no
    // geometry change reports them.
    for (const ViewDecorationSnapshot& snap : prevSnapshots) {
        if (const ViewHot* const vh = m_views.hot(snap.id);
            vh && vh->mapped && snap.tileInsets != viewTileDecorationInsets(snap.id)) {
            notifyViewSizeHintsChanged(snap.id);
        }
    }
    for (const TabGroupId gid : m_tabGroups.ids()) {
        if (TabGroupHot* const tgh = m_tabGroups.hot(gid)) {
            ++tgh->indicatorCacheRevision;
        }
    }
    damageAllOutputs();
}

void Compositor::setActiveDecorationThemeRuntime(const DecorationThemeLayoutMetrics& layoutMetrics,
                                                 std::string_view surfaceShaderPack)
{
    const bool changed = (m_decorationStyle.themeLayout != layoutMetrics)
        || (m_decorationStyle.themeSurfaceShaderPack != surfaceShaderPack);
    if (!changed) {
        return;
    }
    m_decorationStyle.themeLayout = layoutMetrics;
    m_decorationStyle.themeSurfaceShaderPack = std::string(surfaceShaderPack);
    ++m_decorationStyle.themeRevision;
    for (const ViewId vid : m_views.ids()) {
        if (ViewHot* const vh = m_views.hot(vid)) {
            ++vh->titlebarCacheRevision;
        }
        syncViewDecorations(vid);
    }
    damageAllOutputs();
}

void Compositor::setAppearanceConfig(const AppearanceConfig& config)
{
    AppearanceConfig next = config;
    next.fixedWidthFontSize = std::clamp<std::int32_t>(next.fixedWidthFontSize, 6, 36);
    if (m_appearanceConfig == next) {
        return;
    }
    const bool chromeChanged = m_appearanceConfig.iconTheme != next.iconTheme;
    const bool fixedWidthFontChanged = m_appearanceConfig.fixedWidthFont != next.fixedWidthFont;
    m_appearanceConfig = std::move(next);
    if (fixedWidthFontChanged) {
        // The overlays take the font in the next frame. No title bar uses it.
        damageAllOutputs();
    }
    if (chromeChanged) {
        redrawTitlebars();
    }
}

void Compositor::setInterfaceFont(const std::string& family)
{
    if (m_interfaceFont == family) {
        return;
    }
    m_interfaceFont = family;
    // The overlays take the font in the next frame.
    redrawTitlebars();
}

void Compositor::setInterfaceTextScale(float scale)
{
    const float next = std::isfinite(scale) && scale > 0.0f ? std::clamp(scale, 0.5f, 3.0f) : 1.0f;
    if (m_decorationStyle.textScale == next) {
        return;
    }
    m_decorationStyle.textScale = next;
    redrawTitlebars();
}

void Compositor::redrawTitlebars()
{
    ++m_decorationStyle.themeRevision;
    for (const ViewId vid : m_views.ids()) {
        if (ViewHot* const vh = m_views.hot(vid)) {
            ++vh->titlebarCacheRevision;
        }
    }
    damageAllOutputs();
}

void Compositor::setViewTitlebarTexture(ViewId viewId, std::uint64_t externalTextureId)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || vh->titlebarTextureId == externalTextureId) {
        return;
    }
    vh->titlebarTextureId = externalTextureId;
    syncViewDecorations(viewId);
}

void Compositor::setViewFrameTexture(ViewId viewId, std::uint64_t externalTextureId)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || vh->frameTextureId == externalTextureId) {
        return;
    }
    vh->frameTextureId = externalTextureId;
    syncViewDecorations(viewId);
}

bool Compositor::setViewBorderRule(ViewId viewId, const WindowBorderRule& rule)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || vh->borderRule == rule) {
        return false;
    }
    vh->borderRule = rule;
    syncViewDecorations(viewId);
    return true;
}

RectI Compositor::viewRectInsideBorder(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || (vh->borderRule.width <= 0 && !vh->borderRule.shown) || !m_decorationStyle.enabled
        || !vh->serverDecorations || vh->noBorder || isViewFullscreen(viewId)) {
        return {};
    }
    const WindowBorder border =
        m_decorationStyle.resolvedBorder(vh->borderRule, isViewTiled(viewId), /*active=*/true, isViewMaximized(viewId));
    if (border.width <= border.outside) {
        return {};
    }
    // The inner edge of the border is soft for one more pixel.
    const std::int32_t cover = border.width - border.outside + 1;
    const std::int32_t tbH = m_decorationStyle.resolvedTitleBarHeight();
    const std::int32_t bodyH = vh->shaded ? 0 : vh->geometry.height;
    return RectI{vh->geometry.x + cover, vh->geometry.y - tbH + cover,
                 std::max<std::int32_t>(1, vh->geometry.width - 2 * cover),
                 std::max<std::int32_t>(1, bodyH + tbH - 2 * cover)};
}

void Compositor::setTabIndicatorConfig(const TabIndicatorConfig& config)
{
    TabIndicatorConfig next = config;
    next.fraction = std::clamp(next.fraction, 0.05f, 1.0f);
    next.spacingPx = std::clamp<std::int32_t>(next.spacingPx, 0, 64);
    next.barThicknessPx = std::clamp<std::int32_t>(next.barThicknessPx, 1, 64);
    next.chipThicknessPx = std::clamp<std::int32_t>(next.chipThicknessPx, 1, 64);
    next.edgeGapPx = std::clamp<std::int32_t>(next.edgeGapPx, 0, 64);
    next.barGapPx = std::clamp<std::int32_t>(next.barGapPx, 0, 64);
    next.chipGapPx = std::clamp<std::int32_t>(next.chipGapPx, 0, 64);
    if (next == m_tabIndicatorConfig) {
        return;
    }
    // Also the hidden tabs. A tab that shows later, or that leaves the group, reads its frame with the new insets.
    std::vector<std::pair<ViewId, TabFrames>> frames;
    for (const TabGroupId gid : m_tabGroups.ids()) {
        if (const TabGroupCold* const group = m_tabGroups.cold(gid)) {
            for (const ViewId member : group->views) {
                frames.emplace_back(member, tabFrames(member));
            }
        }
    }
    m_tabIndicatorConfig = next;
    for (const TabGroupId gid : m_tabGroups.ids()) {
        if (TabGroupHot* const tgh = m_tabGroups.hot(gid)) {
            ++tgh->indicatorCacheRevision;
        }
    }
    for (const auto& [view, viewFrames] : frames) {
        fitTabToFrame(view, viewFrames);
    }
    damageAllOutputs();
}

void Compositor::setTabGroupIndicatorTexture(TabGroupId groupId, std::uint64_t externalTextureId)
{
    TabGroupHot* const tgh = m_tabGroups.hot(groupId);
    if (!tgh || tgh->indicatorTextureId == externalTextureId) {
        return;
    }
    tgh->indicatorTextureId = externalTextureId;
    damageAllOutputs();
}

bool Compositor::setViewServerDecorations(ViewId viewId, bool enabled)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (vh->serverDecorations == enabled) {
        return false;
    }
    bool sentConfigure = false;
    const ExclusiveInsets prevInsets = viewDecorationInsets(viewId);
    const ExclusiveInsets prevTileInsets = viewTileDecorationInsets(viewId);
    vh->serverDecorations = enabled;
    syncViewDecorations(viewId);
    const bool tileInsetsChanged = (prevTileInsets != viewTileDecorationInsets(viewId));
    const bool mapped = vh->mapped;
    // A view that is maximized from its initial configure got that size with the insets of then. Refit it
    // before it maps, so its frame stays inside the usable area.
    if (!mapped && isViewMaximized(viewId) && !isViewFullscreen(viewId)) {
        const XdgToplevelHot* const tl = m_xdgToplevels.hot(vh->toplevel);
        const XdgSurfaceHot* const xdg = tl ? m_xdgSurfaces.hot(tl->xdgSurface) : nullptr;
        const RectI target = maximizedGeometryFor(viewId);
        if (xdg && xdg->initialConfigureSent && !target.isEmpty() && target != vh->geometry) {
            placeUnmappedView(*vh, target, /*isStateGeometry=*/true);
            sentConfigure = m_xdgShell.sendToplevelConfigure(vh->toplevel, target.width, target.height) != 0;
        }
    }
    if (mapped && prevInsets != viewDecorationInsets(viewId)) {
        const bool clamped = clampMappedViewToOutputUsableArea(viewId);
        if (!clamped) {
            if (const ViewHot* const afterVh = m_views.hot(viewId);
                afterVh && m_placementObserver.onViewGeometryChanged) {
                m_placementObserver.onViewGeometryChanged(m_placementObserver.userData, viewId, afterVh->geometry);
            }
        }
    }
    // The engines lay out the minimum with the tile insets. A fullscreen or maximized view keeps
    // its current insets, so this is the only report of the change.
    if (mapped && tileInsetsChanged && m_views.hot(viewId)) {
        notifyViewSizeHintsChanged(viewId);
    }
    // A rule can hide the border only from now on.
    if (mapped && m_views.hot(viewId) && m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return sentConfigure;
}

bool Compositor::isViewTiled(ViewId viewId) const noexcept
{
    return !isViewMaximized(viewId) && !isViewFullscreen(viewId) && (hasTileFrame(viewId) || hasTiledPlace(viewId));
}

bool Compositor::hasTileFrame(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    // Placement tells when the content fits the border of a tile. Its answer about the place can change before that.
    return vh && (vh->hasZoneFrame || (!m_placementObserver.isViewManagedByPlacement && hasTiledPlace(viewId)));
}

bool Compositor::hasTiledPlace(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || vh->floating) {
        return false;
    }
    if (m_placementObserver.isViewManagedByPlacement) {
        return m_placementObserver.isViewManagedByPlacement(m_placementObserver.userData, viewId);
    }
    if (const WorkspaceHot* const wh = m_workspaces.hot(vh->workspace)) {
        return wh->layoutMode == WorkspaceLayoutMode::Scroll || wh->layoutMode == WorkspaceLayoutMode::Autotile
            || wh->layoutMode == WorkspaceLayoutMode::Luau;
    }
    return false;
}

OutputId Compositor::tileOutput(ViewId viewId, OutputId layoutOutput) const noexcept
{
    const OutputHot* const oh = m_outputs.hot(layoutOutput);
    return oh && oh->enabled && hasTiledPlace(viewId) ? layoutOutput : OutputId{};
}

OutputId Compositor::ownTileOutput(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return {};
    }
    if (const LayoutTransactionEntry* const entry = m_layoutTransactions.entryFor(viewId)) {
        return tileOutput(viewId, entry->output);
    }
    return tileOutput(viewId, vh->fullscreenHomeOutput.isValid() ? vh->fullscreenHomeOutput : vh->output);
}

RectI Compositor::viewCrop(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    const NodeHot* const root = vh ? m_scene.hot(vh->viewRootNode) : nullptr;
    return root ? root->crop : RectI{};
}

bool Compositor::isViewShownAt(ViewId viewId, double globalX, double globalY) const noexcept
{
    const RectI crop = viewCrop(viewId);
    return crop.isEmpty() || containsPoint(crop, globalX, globalY);
}

bool Compositor::isViewShownOn(ViewId viewId, const OutputHot& oh) const noexcept
{
    const RectI crop = viewCrop(viewId);
    return crop.isEmpty() || crop.intersects(oh.logicalGeometry);
}

bool Compositor::hasIntegratedSsdTabStrip(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !m_decorationStyle.enabled || !vh->serverDecorations || vh->noBorder || isViewFullscreen(viewId)
        || m_decorationStyle.resolvedTitleBarHeight() <= 0 || !vh->tabGroup.isValid()) {
        return false;
    }
    const TabGroupCold* const gc = m_tabGroups.cold(vh->tabGroup);
    return gc && gc->views.size() >= 2;
}

bool Compositor::setViewUrgent(ViewId viewId, bool urgent)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return false;
    }
    if (vh->urgent == urgent) {
        return true;
    }
    if (urgent && isBlockedByActiveView(viewId)) {
        return false;
    }
    vh->urgent = urgent;
    ++vh->titlebarCacheRevision;
    if (vh->tabGroup.isValid()) {
        if (TabGroupHot* const tgh = m_tabGroups.hot(vh->tabGroup)) {
            ++tgh->indicatorCacheRevision;
            if (tgh->activeView.isValid() && tgh->activeView != viewId) {
                if (ViewHot* const avh = m_views.hot(tgh->activeView)) {
                    ++avh->titlebarCacheRevision;
                    if (!avh->ssdBounds.isEmpty()) {
                        damageGlobalRect(avh->ssdBounds);
                    }
                }
            }
        }
    }
    syncViewDecorations(viewId);
    damageAllOutputs();
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, viewId);
    }
    return true;
}

ExclusiveInsets Compositor::decorationInsetsFor(const ViewHot& vh, bool tiled, bool maximized) const noexcept
{
    ExclusiveInsets insets;
    if (m_decorationStyle.enabled && vh.serverDecorations && !vh.noBorder) {
        const std::int32_t tbH = m_decorationStyle.resolvedTitleBarHeight();
        const std::int32_t bw = m_decorationStyle.resolvedBorderWidth(tiled, /*active=*/true, maximized);
        insets = ExclusiveInsets{
            .top = tbH + bw,
            .bottom = bw,
            .left = bw,
            .right = bw,
        };
    }
    (m_tabIndicatorConfig.edge == TabIndicatorEdge::Left ? insets.left : insets.top) += tabIndicatorInset(vh);
    return insets;
}

std::int32_t Compositor::tabIndicatorInset(const ViewHot& vh) const noexcept
{
    if (!m_tabIndicatorConfig.enabled || !vh.tabGroup.isValid()) {
        return 0;
    }
    const TabGroupCold* const group = m_tabGroups.cold(vh.tabGroup);
    const bool tabsInTitleBar = m_decorationStyle.enabled && vh.serverDecorations && !vh.noBorder
        && m_decorationStyle.resolvedTitleBarHeight() > 0;
    return group && group->views.size() >= 2 && !tabsInTitleBar ? m_tabIndicatorConfig.insetPx() : 0;
}

ExclusiveInsets Compositor::viewDecorationInsets(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || isViewFullscreen(viewId)) {
        return {};
    }
    return decorationInsetsFor(*vh, isViewTiled(viewId), isViewMaximized(viewId));
}

ExclusiveInsets Compositor::viewTileDecorationInsets(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return {};
    }
    return decorationInsetsFor(*vh, /*tiled=*/true, /*maximized=*/false);
}

RectI Compositor::contentToFrameGeometry(ViewId viewId, const RectI& contentGeometry) const noexcept
{
    if (contentGeometry.isEmpty()) {
        return contentGeometry;
    }
    const ExclusiveInsets insets = viewDecorationInsets(viewId);
    return RectI{
        contentGeometry.x - insets.left,
        contentGeometry.y - insets.top,
        contentGeometry.width + insets.left + insets.right,
        contentGeometry.height + insets.top + insets.bottom,
    };
}

RectI Compositor::frameToContentGeometry(ViewId viewId, const RectI& frameGeometry) const noexcept
{
    if (frameGeometry.isEmpty()) {
        return frameGeometry;
    }
    const ExclusiveInsets insets = viewDecorationInsets(viewId);
    return RectI{
        frameGeometry.x + insets.left,
        frameGeometry.y + insets.top,
        std::max<std::int32_t>(1, frameGeometry.width - insets.left - insets.right),
        std::max<std::int32_t>(1, frameGeometry.height - insets.top - insets.bottom),
    };
}

RectI Compositor::viewFrameGeometry(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return {};
    }
    return contentToFrameGeometry(viewId, vh->geometry);
}

RectI Compositor::clampContentGeometryToUsableArea(ViewId viewId, const RectI& contentGeometry,
                                                   const RectI& usableArea) const noexcept
{
    if (contentGeometry.isEmpty() || usableArea.isEmpty()) {
        return contentGeometry;
    }
    const ExclusiveInsets insets = viewDecorationInsets(viewId);
    const std::int64_t insetL = insets.left;
    const std::int64_t insetR = insets.right;
    const std::int64_t insetT = insets.top;
    const std::int64_t insetB = insets.bottom;
    const std::int64_t maxContentW =
        std::max<std::int64_t>(1, static_cast<std::int64_t>(usableArea.width) - insetL - insetR);
    const std::int64_t maxContentH =
        std::max<std::int64_t>(1, static_cast<std::int64_t>(usableArea.height) - insetT - insetB);
    const std::int64_t clampedW = std::min<std::int64_t>(contentGeometry.width, maxContentW);
    const std::int64_t clampedH = std::min<std::int64_t>(contentGeometry.height, maxContentH);
    const std::int64_t frameW = clampedW + insetL + insetR;
    const std::int64_t frameH = clampedH + insetT + insetB;
    const std::int64_t frameX = static_cast<std::int64_t>(contentGeometry.x) - insetL;
    const std::int64_t frameY = static_cast<std::int64_t>(contentGeometry.y) - insetT;
    const std::int64_t usableX = usableArea.x;
    const std::int64_t usableY = usableArea.y;
    const std::int64_t maxFrameX = std::max(usableX, usableArea.right64() - frameW);
    const std::int64_t maxFrameY = std::max(usableY, usableArea.bottom64() - frameH);
    const std::int64_t clampedFrameX = std::clamp(frameX, usableX, maxFrameX);
    const std::int64_t clampedFrameY = std::clamp(frameY, usableY, maxFrameY);
    return RectI{
        RectI::clampInt32(clampedFrameX + insetL),
        RectI::clampInt32(clampedFrameY + insetT),
        RectI::clampInt32(clampedW),
        RectI::clampInt32(clampedH),
    };
}

bool Compositor::hasAdjacentOutput(OutputId outputId, std::uint32_t edge) const noexcept
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || !oh->enabled) {
        return false;
    }
    for (const OutputId oid : m_outputs.ids()) {
        if (oid == outputId) {
            continue;
        }
        const OutputHot* const other = m_outputs.hot(oid);
        if (!other || !other->enabled) {
            continue;
        }
        if (edge == XDG_TOPLEVEL_RESIZE_EDGE_TOP) {
            if (other->logicalGeometry.bottom64() <= oh->logicalGeometry.y
                && other->logicalGeometry.right64() > oh->logicalGeometry.x
                && other->logicalGeometry.x < oh->logicalGeometry.right64()) {
                return true;
            }
        } else if (edge == XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM) {
            if (other->logicalGeometry.y >= oh->logicalGeometry.bottom64()
                && other->logicalGeometry.right64() > oh->logicalGeometry.x
                && other->logicalGeometry.x < oh->logicalGeometry.right64()) {
                return true;
            }
        } else if (edge == XDG_TOPLEVEL_RESIZE_EDGE_LEFT) {
            if (other->logicalGeometry.right64() <= oh->logicalGeometry.x
                && other->logicalGeometry.bottom64() > oh->logicalGeometry.y
                && other->logicalGeometry.y < oh->logicalGeometry.bottom64()) {
                return true;
            }
        } else if (edge == XDG_TOPLEVEL_RESIZE_EDGE_RIGHT) {
            if (other->logicalGeometry.x >= oh->logicalGeometry.right64()
                && other->logicalGeometry.bottom64() > oh->logicalGeometry.y
                && other->logicalGeometry.y < oh->logicalGeometry.bottom64()) {
                return true;
            }
        }
    }
    return false;
}

bool Compositor::hasOutputAbove(OutputId outputId) const noexcept
{
    return hasAdjacentOutput(outputId, XDG_TOPLEVEL_RESIZE_EDGE_TOP);
}

bool Compositor::clampMappedViewToOutputUsableArea(ViewId viewId)
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->mapped || vh->interactiveMoving || vh->interactiveResizing || isViewFullscreen(viewId)) {
        return false;
    }
    const OutputHot* const oh = m_outputs.hot(vh->output);
    if (!oh) {
        return false;
    }
    const RectI area = oh->workArea();
    if (area.isEmpty()) {
        return false;
    }
    const auto fit = [&](const RectI& target, bool forceConfigure) {
        const bool wasMoving = std::exchange(m_isMovingViewsForOutput, true);
        const bool changed =
            setViewGeometry(viewId, target, /*interactive=*/false, forceConfigure, /*skipAnimation=*/true);
        m_isMovingViewsForOutput = wasMoving;
        return changed;
    };
    if (isViewMaximized(viewId)) {
        const RectI target = frameToContentGeometry(viewId, area);
        if (!target.isEmpty() && target != vh->geometry) {
            return fit(target, true);
        }
        return false;
    }
    if (m_placementObserver.isViewManagedByPlacement) {
        if (m_placementObserver.isViewManagedByPlacement(m_placementObserver.userData, viewId)) {
            return false;
        }
    } else if (!vh->floating) {
        if (const WorkspaceHot* const wh = m_workspaces.hot(vh->workspace)) {
            if (wh->layoutMode == WorkspaceLayoutMode::Scroll || wh->layoutMode == WorkspaceLayoutMode::Autotile) {
                return false;
            }
        }
    }
    const RectI clamped = clampContentGeometryToUsableArea(viewId, vh->geometry, area);
    if (!clamped.isEmpty() && clamped != vh->geometry) {
        const bool sizeChanged = (clamped.width != vh->geometry.width || clamped.height != vh->geometry.height);
        return fit(clamped, sizeChanged);
    }
    return false;
}

void Compositor::clampMappedViewsToOutputUsableArea(OutputId outputId)
{
    const std::vector<ViewId> viewIds = m_views.ids();
    for (const ViewId vid : viewIds) {
        if (const ViewHot* const vh = m_views.hot(vid); vh && vh->mapped && vh->output == outputId) {
            clampMappedViewToOutputUsableArea(vid);
        }
    }
}

void Compositor::holdTiledStates(ViewId viewId)
{
    m_tiledStatesHeld.push_back(viewId);
}

void Compositor::releaseTiledStates(ViewId viewId)
{
    if (const auto it = std::find(m_tiledStatesHeld.begin(), m_tiledStatesHeld.end(), viewId);
        it != m_tiledStatesHeld.end()) {
        m_tiledStatesHeld.erase(it);
    }
}

bool Compositor::tiledStatesHeld(ViewId viewId) const noexcept
{
    return std::find(m_tiledStatesHeld.cbegin(), m_tiledStatesHeld.cend(), viewId) != m_tiledStatesHeld.cend();
}

void Compositor::syncAllViewTiledStates()
{
    for (const ViewId vid : m_views.ids()) {
        const ViewHot* const vh = m_views.hot(vid);
        if (vh && vh->mapped && vh->toplevel.isValid() && !tiledStatesHeld(vid)) {
            syncViewTiledStates(vid);
        }
    }
}

void Compositor::syncViewTiledStates(ViewId viewId)
{
    // The tiled states of the client follow the view, as its decorations do. A change of the tiled state alone
    // sends a configure of the states. A held view gets them with the configure that follows.
    if (tiledStatesHeld(viewId)) {
        return;
    }
    const ViewHot* const vh = m_views.hot(viewId);
    const XdgToplevelHot* const tl = vh && vh->toplevel.isValid() ? m_xdgToplevels.hot(vh->toplevel) : nullptr;
    const XdgSurfaceHot* const xdg = tl ? m_xdgSurfaces.hot(tl->xdgSurface) : nullptr;
    // A client with a queued reset has unmapped: the configure of its next map carries the states.
    if (vh && vh->mapped && xdg && xdg->initialConfigureSent && xdg->queuedResets == 0
        && m_xdgShell.wantsTiledStates(vh->toplevel) != tl->lastConfiguredTiled) {
        (void)m_xdgShell.sendToplevelStateConfigure(vh->toplevel);
    }
}

void Compositor::clipViewBlur(const ViewHot& view)
{
    const NodeHot* const blur = m_scene.hot(view.blurNode);
    const SurfaceHot* const surface = m_surfaces.hot(view.surface);
    const NodeHot* const content = surface ? m_scene.hot(surface->contentNode) : nullptr;
    if (!blur || !content) {
        return;
    }
    const std::array<std::uint16_t, 4> radii = content->cornerRadii;
    RectI box;
    if (radii != std::array<std::uint16_t, 4>{0, 0, 0, 0}) {
        // The corners belong to the content and the title bar above it.
        const std::int32_t above = std::min(content->cornerReach, 0);
        std::int32_t width = content->localGeometry.width;
        std::int32_t height = content->localGeometry.height;
        if (view.croppedLateClient) {
            // The content is larger than the frame, and the round corners are at the crop.
            const RectI clip = contentClip(view);
            width = std::min(width, clip.width);
            height = std::min(height, clip.height);
        }
        box = RectI{content->localGeometry.x - blur->localGeometry.x,
                    content->localGeometry.y + above - blur->localGeometry.y, width, height - above};
    }
    m_scene.setCutout(view.blurNode, box, radii);
}

void Compositor::syncViewDecorations(ViewId viewId)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->viewRootNode.isValid()) {
        return;
    }
    if (!tiledStatesHeld(viewId)) {
        syncViewTiledStates(viewId);
    }

    const RectI prevSsdBounds = vh->ssdBounds;
    const bool visible = isViewVisibleOnActiveWorkspace(viewId);
    // Keep SSD child nodes enabled for mapped non-minimized views even on inactive workspaces
    // so zoom-scaled workspace streams (overview and switch slides) render full window chrome;
    // vh->viewRootNode still hides the entire view subtree on normal active-workspace frames.
    const bool renderable = vh->mapped && (!vh->minimized || hasActiveMinimizeTransform(viewId));
    const bool fullscreen = isViewFullscreen(viewId);
    const bool maximized = isViewMaximized(viewId);
    const bool showSsd = m_decorationStyle.enabled && vh->serverDecorations && renderable && !vh->noBorder
        && !fullscreen && vh->geometry.width > 0 && vh->geometry.height > 0;

    const auto disableNode = [&](NodeId id) {
        if (id.isValid()) {
            m_scene.setEnabled(id, false);
        }
    };

    if (!showSsd) {
        disableNode(vh->ssdTitleBarNode);
        disableNode(vh->ssdTitleBarTexNode);
        disableNode(vh->ssdFrameTexNode);
        disableNode(vh->ssdBtnCloseNode);
        disableNode(vh->ssdBtnMaxNode);
        disableNode(vh->ssdBtnMinNode);
        vh->ssdButtonsVisible = false;
        if (vh->surface.isValid()) {
            if (const SurfaceHot* const sh = m_surfaces.hot(vh->surface)) {
                m_scene.setCornerRadii(sh->contentNode, {0, 0, 0, 0});
            }
        }
        if (vh->blurNode.isValid()) {
            m_scene.setCutout(vh->blurNode, RectI{}, {0, 0, 0, 0});
        }
        vh->ssdBounds = RectI{};
        vh->ssdDamageKey = SsdDamageKey{};
        syncViewInactiveDim(viewId);
        if (!prevSsdBounds.isEmpty()) {
            damageGlobalRect(prevSsdBounds);
        }
        return;
    }

    const std::int32_t w = vh->geometry.width;
    const std::int32_t h = vh->geometry.height;
    const std::int32_t tbH = m_decorationStyle.resolvedTitleBarHeight();
    const bool isActive = (m_input.activeView() == viewId);
    const bool tiled = isViewTiled(viewId);
    const WindowBorder border =
        m_decorationStyle.resolvedBorder(vh->borderRule, tiled, isActive, maximized, vh->urgent);
    const std::int32_t bw = border.outside;
    const std::array<std::uint16_t, 4>& radii = border.frameRadii;

    // Lazily create SSD titlebar and button scene nodes inside viewRootNode.
    // Border and shadow rendering run through Tier 1 surface shader packs in SurfaceDecorationController.
    // Order: titlebar -> buttons -> client surface containerNode so xdg_popups render above SSD chrome.
    if (!vh->ssdTitleBarNode.isValid()) {
        vh->ssdTitleBarNode = m_scene.createNode(NodeKind::Rect, vh->viewRootNode, "ssd-titlebar");
        m_scene.setView(vh->ssdTitleBarNode, viewId);
    }
    if (!vh->ssdTitleBarTexNode.isValid()) {
        vh->ssdTitleBarTexNode = m_scene.createNode(NodeKind::Overlay, vh->viewRootNode, "ssd-titlebar-tex");
        m_scene.setView(vh->ssdTitleBarTexNode, viewId);
        m_scene.setEnabled(vh->ssdTitleBarTexNode, false);
    }
    if (!vh->ssdFrameTexNode.isValid()) {
        vh->ssdFrameTexNode = m_scene.createNode(NodeKind::Overlay, vh->viewRootNode, "ssd-frame-tex");
        m_scene.setView(vh->ssdFrameTexNode, viewId);
        m_scene.setEnabled(vh->ssdFrameTexNode, false);
    }
    if (!vh->ssdBtnMinNode.isValid()) {
        vh->ssdBtnMinNode = m_scene.createNode(NodeKind::Rect, vh->viewRootNode, "ssd-btn-min");
        m_scene.setView(vh->ssdBtnMinNode, viewId);
        m_scene.setKeepsSize(vh->ssdBtnMinNode, true);
    }
    if (!vh->ssdBtnMaxNode.isValid()) {
        vh->ssdBtnMaxNode = m_scene.createNode(NodeKind::Rect, vh->viewRootNode, "ssd-btn-max");
        m_scene.setView(vh->ssdBtnMaxNode, viewId);
        m_scene.setKeepsSize(vh->ssdBtnMaxNode, true);
    }
    if (!vh->ssdBtnCloseNode.isValid()) {
        vh->ssdBtnCloseNode = m_scene.createNode(NodeKind::Rect, vh->viewRootNode, "ssd-btn-close");
        m_scene.setView(vh->ssdBtnCloseNode, viewId);
        m_scene.setKeepsSize(vh->ssdBtnCloseNode, true);
    }

    // Content surface gets bottom corners when title bar is present, or all 4 when titleBarHeight == 0,
    // and stays last (topmost) in viewRootNode so its xdg_popups render above SSD chrome.
    if (vh->surface.isValid()) {
        if (const SurfaceHot* const sh = m_surfaces.hot(vh->surface)) {
            if (const NodeHot* const ch = m_scene.hot(sh->containerNode); ch && ch->parent == vh->viewRootNode) {
                // The dim overlay of an unfocused view stays above the content. Leave that order alone:
                // a raise here and a raise of the overlay after it mark the scene dirty on every call.
                const NodeHot* const dim =
                    vh->ssdDimOverlayNode.isValid() ? m_scene.hot(vh->ssdDimOverlayNode) : nullptr;
                const bool dimRightAbove = dim && dim->parent == vh->viewRootNode && !dim->nextSibling.isValid()
                    && dim->prevSibling == sh->containerNode;
                if (!dimRightAbove) {
                    m_scene.raiseToTop(sh->containerNode);
                }
            }
            // The radii round the corners of the surface. When the window geometry is inset in the surface, the
            // frame corners are not the surface corners, so the content keeps its own corners.
            const RectI wg = viewWindowGeometry(*vh);
            const bool frameIsSurface = wg.isEmpty()
                || (wg.x == 0 && wg.y == 0 && wg.width == sh->committed.surfaceWidth
                    && wg.height == sh->committed.surfaceHeight);
            const std::array<std::uint16_t, 4> contentRadii =
                !frameIsSurface ? std::array<std::uint16_t, 4>{0, 0, 0, 0} : contentCornerRadii(radii, tbH);
            const std::int32_t contentReach = frameIsSurface ? -tbH : 0;
            m_scene.setCornerRadii(sh->contentNode, contentRadii, contentReach);
            clipViewBlur(*vh);
        }
    }

    // Frame bounds in viewRootNode-local coordinates: [0, -tbH, w, bodyH + tbH].
    // When shaded, bodyH collapses to 0 so only the title bar and border remain visible.
    const std::int32_t bodyH = vh->shaded ? 0 : h;
    const RectI outerFrameLocal{-bw, -tbH - bw, w + 2 * bw, bodyH + tbH + 2 * bw};
    RectI totalLocal = outerFrameLocal;

    // Include optional floating shadow bounds in ssdBounds for damage tracking while the Tier 1 shadow pack renders it.
    const bool showShadow = m_decorationStyle.resolvedShadowEnabled(tiled, maximized);
    if (showShadow) {
        const std::int32_t sr = m_decorationStyle.shadowRadius;
        const std::int32_t sx = outerFrameLocal.x - sr + m_decorationStyle.shadowOffsetX;
        const std::int32_t sy = outerFrameLocal.y - sr + m_decorationStyle.shadowOffsetY;
        const std::int32_t sw = outerFrameLocal.width + 2 * sr;
        const std::int32_t shPx = outerFrameLocal.height + 2 * sr;
        totalLocal = totalLocal.united(RectI{sx, sy, sw, shPx});
    }

    auto premulRgba = [](const std::array<float, 4>& c) noexcept -> std::array<float, 4> {
        const float a = std::clamp(c[3], 0.0f, 1.0f);
        return {c[0] * a, c[1] * a, c[2] * a, a};
    };

    // Title bar and right-aligned window control buttons (WindowFrame.qml: 28 px buttons, 2 px gap, 8 px margin).
    if (tbH > 0) {
        const RectI tbLocal{0, -tbH, w, tbH};
        const std::array<std::uint16_t, 4> tbRadii = titleBarCornerRadii(radii, bodyH);
        const bool hasCachedChrome = (vh->titlebarTextureId != 0);

        const auto tbColor =
            premulRgba(isActive ? m_decorationStyle.activeTitleColor : m_decorationStyle.inactiveTitleColor);
        m_scene.setGeometry(vh->ssdTitleBarNode, tbLocal);
        m_scene.setColor(vh->ssdTitleBarNode, tbColor);
        m_scene.setOpaque(vh->ssdTitleBarNode, tbColor[3] >= 0.999f);
        m_scene.setCornerRadii(vh->ssdTitleBarNode, tbRadii, bodyH);
        m_scene.setCutout(vh->ssdTitleBarNode, RectI{}, {0, 0, 0, 0});
        m_scene.setShadowSoftness(vh->ssdTitleBarNode, 0.0f);
        m_scene.setEnabled(vh->ssdTitleBarNode, !hasCachedChrome);

        m_scene.setGeometry(vh->ssdTitleBarTexNode, tbLocal);
        m_scene.setExternalTextureId(vh->ssdTitleBarTexNode, vh->titlebarTextureId);
        m_scene.setCornerRadii(vh->ssdTitleBarTexNode, tbRadii, bodyH);
        m_scene.setOpaque(vh->ssdTitleBarTexNode, false);
        m_scene.setOpacity(vh->ssdTitleBarTexNode, 1.0f);
        m_scene.setEnabled(vh->ssdTitleBarTexNode, hasCachedChrome);

        const bool isCompactBar = (tbH <= DecorationStyle::kCompactTitleBarHeight) || m_decorationStyle.compact;
        const std::uint16_t btnRad = ssdButtonCornerRadius(isCompactBar);
        const std::array<std::uint16_t, 4> btnRadii{btnRad, btnRad, btnRad, btnRad};
        std::int32_t unusedTitleL = 0;
        std::int32_t unusedTitleR = 0;
        const SsdButtonLayout btnSlots = computeSsdButtonLayout(w, tbH, m_decorationStyle, unusedTitleL, unusedTitleR);
        const bool showButtons = !btnSlots.empty();
        vh->ssdButtonsVisible = showButtons;
        // Set each button node once. A disable followed by an enable marks the scene dirty on every
        // call, and a dirty scene damages every output.
        bool showClose = false;
        bool showMax = false;
        bool showMin = false;
        for (const SsdButtonSlot& slot : btnSlots) {
            const RectI localInView{slot.localRect.x, slot.localRect.y - tbH, slot.localRect.width,
                                    slot.localRect.height};
            if (slot.button == SsdButton::Close) {
                m_scene.setGeometry(vh->ssdBtnCloseNode, localInView);
                m_scene.setColor(vh->ssdBtnCloseNode, premulRgba(m_decorationStyle.closeButtonColor));
                m_scene.setCornerRadii(vh->ssdBtnCloseNode, btnRadii);
                m_scene.setOpaque(vh->ssdBtnCloseNode, false);
                showClose = !hasCachedChrome;
            } else if (slot.button == SsdButton::Maximize) {
                m_scene.setGeometry(vh->ssdBtnMaxNode, localInView);
                m_scene.setColor(vh->ssdBtnMaxNode, premulRgba(m_decorationStyle.maximizeButtonColor));
                m_scene.setCornerRadii(vh->ssdBtnMaxNode, btnRadii);
                m_scene.setOpaque(vh->ssdBtnMaxNode, false);
                showMax = !hasCachedChrome;
            } else if (slot.button == SsdButton::Minimize) {
                m_scene.setGeometry(vh->ssdBtnMinNode, localInView);
                m_scene.setColor(vh->ssdBtnMinNode, premulRgba(m_decorationStyle.minimizeButtonColor));
                m_scene.setCornerRadii(vh->ssdBtnMinNode, btnRadii);
                m_scene.setOpaque(vh->ssdBtnMinNode, false);
                showMin = !hasCachedChrome;
            }
        }
        m_scene.setEnabled(vh->ssdBtnCloseNode, showClose);
        m_scene.setEnabled(vh->ssdBtnMaxNode, showMax);
        m_scene.setEnabled(vh->ssdBtnMinNode, showMin);
    } else {
        vh->ssdButtonsVisible = false;
        m_scene.setEnabled(vh->ssdTitleBarNode, false);
        m_scene.setEnabled(vh->ssdTitleBarTexNode, false);
        m_scene.setEnabled(vh->ssdBtnCloseNode, false);
        m_scene.setEnabled(vh->ssdBtnMaxNode, false);
        m_scene.setEnabled(vh->ssdBtnMinNode, false);
    }

    const RectI newSsdBounds = totalLocal.translated(vh->geometry.x, vh->geometry.y);
    if (vh->ssdFrameTexNode.isValid()) {
        const bool showFrameTex = (vh->frameTextureId != 0) && !maximized && !outerFrameLocal.isEmpty();
        m_scene.setGeometry(vh->ssdFrameTexNode, outerFrameLocal);
        m_scene.setExternalTextureId(vh->ssdFrameTexNode, vh->frameTextureId);
        m_scene.setColor(vh->ssdFrameTexNode, {1.0f, 1.0f, 1.0f, 1.0f});
        m_scene.setOpaque(vh->ssdFrameTexNode, false);
        m_scene.setCornerRadii(vh->ssdFrameTexNode, {0, 0, 0, 0});
        m_scene.setEnabled(vh->ssdFrameTexNode, showFrameTex);
    }
    vh->ssdBounds = newSsdBounds;
    syncViewInactiveDim(viewId);
    // Damage the decoration only when something that it draws changed. This function runs on
    // every commit of the toplevel, and a commit that changes nothing must not cause a render.
    const SsdDamageKey damageKey{
        .bounds = newSsdBounds,
        .titlebarTextureId = vh->titlebarTextureId,
        .frameTextureId = vh->frameTextureId,
        .titlebarCacheRevision = vh->titlebarCacheRevision,
        .themeRevision = m_decorationStyle.themeRevision,
        .radii = radii,
        .borderWidth = border.width,
        .titleBarHeight = tbH,
        .active = isActive,
        .tiled = tiled,
        .maximized = maximized,
        .urgent = vh->urgent,
        .shaded = vh->shaded,
        .shadow = showShadow,
    };
    if (damageKey == vh->ssdDamageKey) {
        return;
    }
    if (visible || isWorkspaceStreamActive()) {
        vh->ssdDamageKey = damageKey;
        if (!prevSsdBounds.isEmpty() && prevSsdBounds != newSsdBounds) {
            damageGlobalRect(prevSsdBounds);
        }
        if (!newSsdBounds.isEmpty()) {
            damageGlobalRect(newSsdBounds);
        }
    }
}

DecorationHitPart Compositor::hitTestDecoration(double globalX, double globalY, ViewId& outView) const noexcept
{
    outView = ViewId{};
    if (!m_decorationStyle.enabled) {
        return DecorationHitPart::None;
    }

    for (auto it = m_stackingOrder.rbegin(); it != m_stackingOrder.rend(); ++it) {
        const ViewId vid = *it;
        const ViewHot* const vh = m_views.hot(vid);
        if (!vh || !vh->serverDecorations || vh->noBorder || isViewFullscreen(vid)
            || !isViewVisibleOnActiveWorkspace(vid) || vh->geometry.width <= 0 || vh->geometry.height <= 0) {
            continue;
        }
        if (!isViewShownAt(vid, globalX, globalY)) {
            continue;
        }
        double testX = globalX;
        double testY = globalY;
        if (hasActiveViewTransformers(vid)) {
            // Wobbly only deforms the primary client surface, not SSD titlebars or borders.
            if (!inverseTransformViewPoint(vid, globalX, globalY, testX, testY, /*includeWobbly=*/false)) {
                continue;
            }
        }
        constexpr double kMinInt32 = static_cast<double>(std::numeric_limits<std::int32_t>::min());
        constexpr double kMaxInt32 = static_cast<double>(std::numeric_limits<std::int32_t>::max());
        const double fx = std::floor(testX);
        const double fy = std::floor(testY);
        if (!std::isfinite(fx) || !std::isfinite(fy) || fx < kMinInt32 || fx > kMaxInt32 || fy < kMinInt32
            || fy > kMaxInt32) {
            continue;
        }
        const std::int32_t px = static_cast<std::int32_t>(fx);
        const std::int32_t py = static_cast<std::int32_t>(fy);
        const bool maximized = isViewMaximized(vid);
        const bool tiled = isViewTiled(vid);
        const std::int32_t tbH = m_decorationStyle.resolvedTitleBarHeight();
        const std::int32_t bw = m_decorationStyle.resolvedBorderWidth(tiled, /*active=*/true, maximized);
        const std::int32_t resizeGrab = maximized
            ? 0
            : std::max<std::int32_t>(bw, std::clamp<std::int32_t>(m_windowBehavior.resizeBorderPx, 0, 32));

        const std::int32_t bodyH = vh->shaded ? 0 : vh->geometry.height;
        const RectI frame{vh->geometry.x, vh->geometry.y - tbH, vh->geometry.width, bodyH + tbH};
        const RectI outer{frame.x - resizeGrab, frame.y - resizeGrab, frame.width + 2 * resizeGrab,
                          frame.height + 2 * resizeGrab};
        if (!outer.contains(px, py)) {
            continue;
        }

        // Check configured left/right titlebar buttons first (top-most interactive targets).
        if (tbH > 0 && vh->ssdButtonsVisible) {
            std::int32_t unusedL = 0;
            std::int32_t unusedR = 0;
            const SsdButtonLayout btnSlots =
                computeSsdButtonLayout(vh->geometry.width, tbH, m_decorationStyle, unusedL, unusedR);
            for (const SsdButtonSlot& slot : btnSlots) {
                const RectI globalBtn = slot.localRect.translated(vh->geometry.x, vh->geometry.y - tbH);
                if (globalBtn.contains(px, py)) {
                    outView = vid;
                    return hitPartForSsdButton(slot.button);
                }
            }
        }

        // Check border resize band outside frame (when not maximized or shaded).
        if (!maximized && !vh->shaded && !frame.contains(px, py)) {
            const bool onLeft = (px < frame.x);
            const bool onRight = (px >= frame.right());
            const bool onTop = (py < frame.y);
            const bool onBottom = (py >= frame.bottom());
            outView = vid;
            if (onTop && onLeft) {
                return DecorationHitPart::ResizeTopLeft;
            }
            if (onTop && onRight) {
                return DecorationHitPart::ResizeTopRight;
            }
            if (onBottom && onLeft) {
                return DecorationHitPart::ResizeBottomLeft;
            }
            if (onBottom && onRight) {
                return DecorationHitPart::ResizeBottomRight;
            }
            if (onTop) {
                return DecorationHitPart::ResizeTop;
            }
            if (onBottom) {
                return DecorationHitPart::ResizeBottom;
            }
            if (onLeft) {
                return DecorationHitPart::ResizeLeft;
            }
            if (onRight) {
                return DecorationHitPart::ResizeRight;
            }
        }

        // Check title bar body.
        if (tbH > 0) {
            const RectI tbGlobal{vh->geometry.x, vh->geometry.y - tbH, vh->geometry.width, tbH};
            if (tbGlobal.contains(px, py)) {
                outView = vid;
                return DecorationHitPart::TitleBar;
            }
        }
    }
    return DecorationHitPart::None;
}

void Compositor::onXwaylandClientDestroyed(wl_listener* listener, void* /*data*/)
{
    auto* node = reinterpret_cast<XwaylandClientDestroyNode*>(reinterpret_cast<char*>(listener)
                                                              - offsetof(XwaylandClientDestroyNode, listener));
    if (node && node->owner) {
        node->owner->m_xwaylandClientDestroyHooked = false;
        node->owner->m_xwaylandClient = nullptr;
        node->owner->m_xwaylandShell.setAllowedClient(nullptr);
        node->owner->m_outputManager.setXwaylandClient(nullptr);
        node->owner->m_wlDataDevice.setXwaylandClient(nullptr);
    }
}

void Compositor::setXwaylandClient(wl_client* client) noexcept
{
    if (m_xwaylandClientDestroyHooked) {
        wl_list_remove(&m_xwaylandClientDestroyNode.listener.link);
        m_xwaylandClientDestroyHooked = false;
    }
    m_xwaylandClient = client;
    if (client) {
        m_xwaylandClientDestroyNode.owner = this;
        m_xwaylandClientDestroyNode.listener.notify = &Compositor::onXwaylandClientDestroyed;
        wl_client_add_destroy_listener(client, &m_xwaylandClientDestroyNode.listener);
        m_xwaylandClientDestroyHooked = true;
    }
    m_xwaylandShell.setAllowedClient(client);
    m_outputManager.setXwaylandClient(client);
    m_wlDataDevice.setXwaylandClient(client);
}

void Compositor::setXwaylandScale(double scale)
{
    const double clamped = (std::isfinite(scale) && scale >= 1.0) ? std::clamp(scale, 1.0, 4.0) : 1.0;
    m_xwaylandScale = clamped;
    m_outputManager.setXwaylandScale(clamped);

    // Update existing XWayland surfaces' logical sizes cleanly when the global X11 scale changes.
    for (const SurfaceId sid : m_surfaces.ids()) {
        SurfaceHot* const sh = m_surfaces.hot(sid);
        if (!sh || sh->role != SurfaceRole::XwaylandSurface) {
            continue;
        }
        sh->committed.xwaylandScale = clamped;
        if (sh->committed.bufferWidth > 0 && sh->committed.bufferHeight > 0 && !sh->committed.hasViewportDest) {
            const double effectiveScale =
                static_cast<double>(std::max<std::int32_t>(1, sh->committed.bufferScale)) * clamped;
            const std::int32_t newW =
                std::max<std::int32_t>(1,
                                       static_cast<std::int32_t>(std::lround(
                                           static_cast<double>(sh->committed.bufferWidth) / effectiveScale)));
            const std::int32_t newH =
                std::max<std::int32_t>(1,
                                       static_cast<std::int32_t>(std::lround(
                                           static_cast<double>(sh->committed.bufferHeight) / effectiveScale)));
            sh->committed.surfaceWidth = newW;
            sh->committed.surfaceHeight = newH;
            m_scene.setSize(sh->contentNode, newW, newH);
        }
    }
    damageAllOutputs();
}

ViewId Compositor::createXwaylandView(SurfaceId surfaceId, const RectI& geometry, std::string_view title,
                                      std::string_view appId, const ViewSizeHints& hints)
{
    ViewHot vh;
    vh.surface = surfaceId;
    vh.viewRootNode = m_scene.createNode(NodeKind::ViewRoot, m_layerWindows);
    vh.geometry = geometry;
    vh.pendingGeometry = geometry;
    vh.sizeHints = hints;
    vh.isXwayland = true;
    vh.serverDecorations = (m_decorationMode != DecorationMode::ClientSide);
    vh.mapped = false;

    OutputId initialOut = outputForFrame(geometry);
    if (!initialOut.isValid()) {
        initialOut = activeOutput();
    }
    vh.output = initialOut;
    vh.workspace = activeWorkspaceForOutput(initialOut);
    if (geometry.width > 0 && geometry.height > 0) {
        m_scene.setGeometry(vh.viewRootNode, geometry);
    }
    m_scene.setEnabled(vh.viewRootNode, false);

    ViewCold vc;
    vh.openSerial = m_nextStableViewId;
    vc.stableId = nextStableViewId(/*isXwayland=*/true);
    vc.title = std::string(title);
    vc.appId = std::string(appId);

    const ViewId viewId = m_views.emplace(vh, std::move(vc));
    m_scene.setView(vh.viewRootNode, viewId);
    stackNewView(viewId);

    if (surfaceId.isValid()) {
        attachXwaylandViewSurface(viewId, surfaceId);
    }
    return viewId;
}

void Compositor::attachXwaylandViewSurface(ViewId viewId, SurfaceId surfaceId)
{
    ViewHot* const vh = m_views.hot(viewId);
    SurfaceHot* const sh = m_surfaces.hot(surfaceId);
    if (!vh || !sh || !vh->isXwayland) {
        return;
    }
    if (vh->surface.isValid() && vh->surface != surfaceId) {
        detachXwaylandViewSurface(viewId);
    }
    vh->surface = surfaceId;
    sh->role = SurfaceRole::XwaylandSurface;
    sh->xwaylandView = viewId;
    sh->xwaylandOverrideRedirect = false;
    const bool scaleChanged = std::abs(sh->committed.xwaylandScale - m_xwaylandScale) > 1e-6;
    sh->committed.xwaylandScale = m_xwaylandScale;
    if (scaleChanged && sh->committed.bufferWidth > 0 && sh->committed.bufferHeight > 0
        && !sh->committed.hasViewportDest) {
        const double effectiveScale =
            static_cast<double>(std::max<std::int32_t>(1, sh->committed.bufferScale)) * m_xwaylandScale;
        double baseW = static_cast<double>(sh->committed.bufferWidth) / effectiveScale;
        double baseH = static_cast<double>(sh->committed.bufferHeight) / effectiveScale;
        if (isRotated90Or270(sh->committed.bufferTransform)) {
            std::swap(baseW, baseH);
        }
        sh->committed.surfaceWidth = std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(baseW)));
        sh->committed.surfaceHeight = std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(baseH)));
        m_scene.setSize(sh->contentNode, sh->committed.surfaceWidth, sh->committed.surfaceHeight);
    }
    m_scene.setView(sh->contentNode, viewId);
    m_scene.reparent(sh->containerNode, vh->viewRootNode);
    m_scene.setPosition(sh->containerNode, 0, 0);
    if (sh->committed.mapped) {
        m_scene.setEnabled(sh->containerNode, vh->mapped);
        m_scene.setEnabled(sh->contentNode, vh->mapped);
        updateSurfacePrimaryOutput(surfaceId);
    }
    syncViewDecorations(viewId);
}

void Compositor::detachXwaylandViewSurface(ViewId viewId)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->surface.isValid()) {
        return;
    }
    const SurfaceId oldSurface = vh->surface;
    if (SurfaceHot* const sh = m_surfaces.hot(oldSurface)) {
        if (sh->xwaylandView == viewId) {
            sh->xwaylandView = {};
        }
        m_scene.setView(sh->contentNode, ViewId{});
        m_scene.setClipChildren(sh->containerNode, false);
        m_scene.setCornerRadii(sh->contentNode, {0, 0, 0, 0});
        m_wlSeat.onSurfaceUnmapped(oldSurface);
        clearSurfaceOutputs(oldSurface);
        m_scene.setEnabled(sh->containerNode, false);
        m_scene.setEnabled(sh->contentNode, false);
        m_scene.reparent(sh->containerNode, m_scene.root());
    }
    vh->surface = {};
}

void Compositor::updateXwaylandViewMetadata(ViewId viewId, std::string_view title, std::string_view appId,
                                            const ViewSizeHints& hints)
{
    ViewHot* const vh = m_views.hot(viewId);
    ViewCold* const vc = m_views.cold(viewId);
    if (!vh || !vc) {
        return;
    }
    const bool metaChanged = (vc->title != title || vc->appId != appId);
    const bool sizeHintsChanged = (vh->sizeHints != hints);
    vh->sizeHints = hints;
    vc->title = std::string(title);
    vc->appId = std::string(appId);
    if (metaChanged) {
        notifyViewMetadataChanged(viewId);
    }
    if (sizeHintsChanged) {
        notifyViewSizeHintsChanged(viewId);
    }
}

bool Compositor::setXwaylandViewSizeHints(ViewId viewId, const ViewSizeHints& hints)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || vh->sizeHints == hints) {
        return false;
    }
    vh->sizeHints = hints;
    return true;
}

void Compositor::updateXwaylandViewGeometryFromClient(ViewId viewId, const RectI& geometry)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || geometry.width <= 0 || geometry.height <= 0) {
        return;
    }
    if (!vh->mapped && (isViewMaximized(viewId) || isViewFullscreen(viewId))) {
        // The state gives the area at the map, and setPlaceOfUnmappedState() takes what the client asks for.
        return;
    }
    const RectI oldGeom = vh->geometry;
    takeXwaylandTabSize(viewId, geometry);
    vh->geometry = geometry;
    vh->pendingGeometry = geometry;
    vh->hasExplicitGeometry = true;
    if (vh->tabGroup.isValid()) {
        if (TabGroupHot* const tgh = m_tabGroups.hot(vh->tabGroup); tgh && tgh->activeView == viewId) {
            tgh->geometry = geometry;
        }
    }
    m_scene.setGeometry(vh->viewRootNode, geometry);
    if (!m_layoutTransactions.entryFor(viewId)) {
        endCropIfContentFits(*vh);
    } else if (vh->croppedLateClient) {
        // A commit of an older target can still come. The crop stays until the layout is complete.
        setViewContentClipped(*vh, true);
    }
    if (!oldGeom.isEmpty()) {
        damageGlobalRect(viewDamageBounds(viewId, oldGeom));
    }
    damageGlobalRect(viewDamageBounds(viewId, geometry));
    syncViewDecorations(viewId);
    if (vh->surface.isValid() && vh->blurNode.isValid()) {
        syncSurfaceBackgroundBlur(vh->surface);
    }
    if (vh->surface.isValid()) {
        syncSurfaceTreeMoved(vh->surface);
    }
    // The surface goes away at the unmap, and the client can move its window to another output after that.
    if (vh->surface.isValid()) {
        syncViewOutputToClientFrame(viewId, geometry.x != oldGeom.x || geometry.y != oldGeom.y);
    } else {
        syncViewOutputToFrame(viewId);
    }
    if (oldGeom != geometry && m_placementObserver.onViewGeometryChanged) {
        m_placementObserver.onViewGeometryChanged(m_placementObserver.userData, viewId, geometry);
    }
}

RectI Compositor::placeOfState(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return {};
    }
    return isViewMaximized(viewId) ? vh->preMaximizedGeometry
        : isViewFullscreen(viewId) ? vh->preFullscreenGeometry
                                   : RectI{};
}

void Compositor::setPlaceOfUnmappedState(ViewId viewId, const RectI& place, bool stateEnds)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || vh->mapped || (!isViewMaximized(viewId) && !isViewFullscreen(viewId))) {
        return;
    }
    const OutputId output = outputForFrame(place);
    if (output.isValid() && output != vh->output) {
        (void)moveStateToOutput(viewId, vh->output, output);
        (void)assignViewOutput(viewId, output);
    }
    if (output.isValid()) {
        // The client chose this output, so the view does not go back to the one from before fullscreen.
        vh->fullscreenHomeOutput = {};
    }
    if (stateEnds) {
        // Outside of the outputs, only the size counts.
        const RectI old = placeOfState(viewId);
        storePlace(viewId, output.isValid() ? place : RectI{old.x, old.y, place.width, place.height});
    }
}

void Compositor::setXwaylandViewMapped(ViewId viewId, bool mapped)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->isXwayland) {
        return;
    }
    const bool wasMapped = vh->mapped;
    if (!mapped && wasMapped) {
        (void)spawnCloseGhostIfEligible(viewId);
    }
    bool surfaceShowChanged = false;
    vh->mapped = mapped;
    if (vh->surface.isValid()) {
        if (SurfaceHot* const sh = m_surfaces.hot(vh->surface)) {
            const bool show = mapped && sh->committed.mapped;
            const NodeHot* const nh = m_scene.hot(sh->contentNode);
            const bool wasShown = nh && hasNodeFlag(nh->flags, NodeFlags::Enabled);
            surfaceShowChanged = (show != wasShown);
            m_scene.setEnabled(sh->containerNode, show);
            m_scene.setEnabled(sh->contentNode, show);
            if (!mapped) {
                m_wlSeat.onSurfaceUnmapped(vh->surface);
            }
        }
    }
    if (!mapped) {
        vh->croppedLateClient = false;
        vh->cropExpectedSerial = 0;
        setViewContentClipped(*vh, false);
        releaseUnmappedView(viewId);
    }
    syncViewVisibility(viewId);
    if (wasMapped != mapped || surfaceShowChanged) {
        damageGlobalRect(vh->geometry);
    }

    if (mapped && !wasMapped) {
        prepareViewStableIdForMap(viewId);
        // An X11 window keeps its state while it is not mapped. Its area can change in that time, and the client can
        // give its window another size.
        if (const RectI area = isViewFullscreen(viewId) ? fullscreenGeometryFor(viewId)
                : isViewMaximized(viewId)               ? maximizedGeometryFor(viewId)
                                                        : RectI{};
            !area.isEmpty()) {
            (void)setViewGeometry(viewId, area, /*interactive=*/false, /*forceConfigure=*/true, /*skipAnimation=*/true);
        }
        offerFocusToNewView(viewId);
        m_foreignToplevel.onViewMapped(viewId);
        if (m_placementObserver.onViewMapped) {
            m_placementObserver.onViewMapped(m_placementObserver.userData, viewId);
        }
        if (m_scriptingObserver.onViewMapped && !m_shuttingDown) {
            m_scriptingObserver.onViewMapped(m_scriptingObserver.userData, viewId);
        }
    } else if (!mapped && wasMapped) {
        m_foreignToplevel.onViewClosed(viewId);
        m_extImageCopyCapture.onViewClosed(viewId);
        if (m_input.activeView() == viewId) {
            focusTopmostMappedView(focusHeirOf(viewId));
        }
        if (m_placementObserver.onViewUnmapped) {
            const ViewId outer = std::exchange(m_unmappingXwaylandView, viewId);
            m_placementObserver.onViewUnmapped(m_placementObserver.userData, viewId);
            m_unmappingXwaylandView = outer;
        }
        if (m_scriptingObserver.onViewUnmapped && !m_shuttingDown) {
            m_scriptingObserver.onViewUnmapped(m_scriptingObserver.userData, viewId);
        }
    }
}

void Compositor::destroyXwaylandView(ViewId viewId)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->isXwayland) {
        return;
    }
    const NodeId rootNode = vh->viewRootNode;
    const bool wasMapped = vh->mapped;
    const bool wasActive = (m_input.activeView() == viewId);
    if (wasMapped) {
        setXwaylandViewMapped(viewId, false);
    } else {
        if (m_interactiveGrab.view == viewId) {
            endInteractiveGrab(/*cancelled=*/true);
        }
        m_layoutTransactions.onViewDestroyed(*this, viewId);
    }
    detachXwaylandViewSurface(viewId);
    clearViewEffects(viewId);
    m_foreignToplevel.onViewDestroyed(viewId);
    if (m_placementObserver.onViewDestroyed) {
        m_placementObserver.onViewDestroyed(m_placementObserver.userData, viewId);
    }
    if (m_scriptingObserver.onViewDestroyed && !m_shuttingDown) {
        m_scriptingObserver.onViewDestroyed(m_scriptingObserver.userData, viewId, false);
    }
    unstackView(viewId);
    m_views.erase(viewId);
    if (rootNode.isValid()) {
        m_scene.destroyNode(rootNode);
    }
    if (wasActive && m_input.activeView() == viewId) {
        focusTopmostMappedView();
    }
}

void Compositor::mapXwaylandOverrideRedirect(SurfaceId surfaceId, const RectI& geometry)
{
    SurfaceHot* const sh = m_surfaces.hot(surfaceId);
    if (!sh) {
        return;
    }
    const bool wasOr = sh->xwaylandOverrideRedirect;
    const NodeHot* const nh = m_scene.hot(sh->containerNode);
    const bool alreadyInTop = nh && nh->parent == m_layerTop;
    const bool posChanged = !nh || nh->localGeometry.x != geometry.x || nh->localGeometry.y != geometry.y;
    const bool wasShown = nh && hasNodeFlag(nh->flags, NodeFlags::Enabled);

    sh->role = SurfaceRole::XwaylandSurface;
    sh->xwaylandOverrideRedirect = true;
    const bool scaleChanged = std::abs(sh->committed.xwaylandScale - m_xwaylandScale) > 1e-6;
    sh->committed.xwaylandScale = m_xwaylandScale;
    if (scaleChanged && sh->committed.bufferWidth > 0 && sh->committed.bufferHeight > 0
        && !sh->committed.hasViewportDest) {
        const double effectiveScale =
            static_cast<double>(std::max<std::int32_t>(1, sh->committed.bufferScale)) * m_xwaylandScale;
        double baseW = static_cast<double>(sh->committed.bufferWidth) / effectiveScale;
        double baseH = static_cast<double>(sh->committed.bufferHeight) / effectiveScale;
        if (isRotated90Or270(sh->committed.bufferTransform)) {
            std::swap(baseW, baseH);
        }
        sh->committed.surfaceWidth = std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(baseW)));
        sh->committed.surfaceHeight = std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(baseH)));
        m_scene.setSize(sh->contentNode, sh->committed.surfaceWidth, sh->committed.surfaceHeight);
    }
    if (!alreadyInTop) {
        m_scene.reparent(sh->containerNode, m_layerTop);
    }
    if (posChanged) {
        m_scene.setPosition(sh->containerNode, geometry.x, geometry.y);
    }
    const bool show = sh->committed.mapped;
    m_scene.setEnabled(sh->containerNode, show);
    m_scene.setEnabled(sh->contentNode, show);
    if ((!wasOr || !wasShown || posChanged || scaleChanged) && !geometry.isEmpty()) {
        damageGlobalRect(geometry);
    }
    if (!wasOr || posChanged || !wasShown) {
        updateSurfacePrimaryOutput(surfaceId);
    }
}

void Compositor::updateXwaylandOverrideRedirect(SurfaceId surfaceId, const RectI& geometry)
{
    SurfaceHot* const sh = m_surfaces.hot(surfaceId);
    if (!sh || !sh->xwaylandOverrideRedirect) {
        return;
    }
    const RectI oldRect = m_scene.globalGeometry(sh->contentNode);
    m_scene.setPosition(sh->containerNode, geometry.x, geometry.y);
    if (!oldRect.isEmpty()) {
        damageGlobalRect(oldRect);
    }
    if (!geometry.isEmpty()) {
        damageGlobalRect(geometry);
    }
    updateSurfacePrimaryOutput(surfaceId);
}

void Compositor::unmapXwaylandOverrideRedirect(SurfaceId surfaceId)
{
    SurfaceHot* const sh = m_surfaces.hot(surfaceId);
    if (!sh) {
        return;
    }
    const RectI oldRect = m_scene.globalGeometry(sh->contentNode);
    sh->xwaylandOverrideRedirect = false;
    m_wlSeat.onSurfaceUnmapped(surfaceId);
    m_scene.setEnabled(sh->containerNode, false);
    m_scene.setEnabled(sh->contentNode, false);
    m_scene.reparent(sh->containerNode, m_scene.root());
    if (!oldRect.isEmpty()) {
        damageGlobalRect(oldRect);
    }
}

bool Compositor::beginXwaylandTransactionConfigure(ViewId viewId, const RectI& targetRect, bool resizing,
                                                   std::uint64_t& outSyncSerial)
{
    outSyncSerial = 0;
    if (!m_xwaylandHooks.onBeginTransactionConfigure) {
        if (m_xwaylandHooks.onViewConfigure) {
            m_xwaylandHooks.onViewConfigure(m_xwaylandHooks.userData, viewId, targetRect, resizing);
        }
        return false;
    }
    return m_xwaylandHooks.onBeginTransactionConfigure(m_xwaylandHooks.userData, viewId, targetRect, resizing,
                                                       &outSyncSerial);
}

void Compositor::endXwaylandTransactionConfigure(ViewId viewId, std::uint64_t syncSerial)
{
    if (m_xwaylandHooks.onEndTransactionConfigure) {
        m_xwaylandHooks.onEndTransactionConfigure(m_xwaylandHooks.userData, viewId, syncSerial);
    }
}

void Compositor::onXwaylandSyncAcked(ViewId viewId, std::uint64_t syncSerial)
{
    if (m_layoutTransactions.onXwaylandSyncAcked(viewId, syncSerial, m_commitQueues)) {
        (void)tryCompleteLayoutTransaction(currentMonotonicNs());
    }
}

void Compositor::notifyViewSizeHintsChanged(ViewId viewId)
{
    if (m_placementObserver.onViewSizeHintsChanged && !m_shuttingDown) {
        m_placementObserver.onViewSizeHintsChanged(m_placementObserver.userData, viewId);
    }
}

void Compositor::notifyViewMetadataChanged(ViewId viewId)
{
    if (!m_screencastBlockAppIds.empty()) {
        damageAllOutputs();
        m_extImageCopyCapture.onScreencastPolicyChanged();
    }
    if (ViewHot* const vh = m_views.hot(viewId)) {
        ++vh->titlebarCacheRevision;
        if (m_workspaceStream.overviewActive) {
            // The overview shows the title and the icon of each window, also of one that draws its own title bar.
            damageAllOutputs();
        }
        if (vh->tabGroup.isValid()) {
            if (TabGroupHot* const tgh = m_tabGroups.hot(vh->tabGroup)) {
                ++tgh->indicatorCacheRevision;
                if (tgh->activeView.isValid() && tgh->activeView != viewId) {
                    if (ViewHot* const avh = m_views.hot(tgh->activeView)) {
                        ++avh->titlebarCacheRevision;
                        if (!avh->ssdBounds.isEmpty()) {
                            damageGlobalRect(avh->ssdBounds);
                        }
                    }
                }
            }
        }
        if (!vh->ssdBounds.isEmpty()) {
            damageGlobalRect(vh->ssdBounds);
        }
        m_foreignToplevel.onViewUpdated(viewId);
        if (m_placementObserver.onViewMetadataChanged) {
            m_placementObserver.onViewMetadataChanged(m_placementObserver.userData, viewId);
        }
        if (m_scriptingObserver.onViewMetadataChanged && !m_shuttingDown && m_views.alive(viewId)) {
            m_scriptingObserver.onViewMetadataChanged(m_scriptingObserver.userData, viewId);
        }
    }
}

bool Compositor::layoutWaitsFor(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    return m_layoutTransactions.entryFor(viewId) || (vh && m_layoutTransactions.hasTransactionOn(vh->output));
}

bool Compositor::tryCompleteLayoutTransaction(std::uint64_t nowNs)
{
    bool completedAny = false;
    while (const auto completion = m_layoutTransactions.tryComplete(*this, nowNs)) {
        completedAny = true;
        if (m_interactiveGrab.kind == InteractiveGrabKind::Resize && !m_interactiveGrab.handledByPlacement
            && m_interactiveGrab.inFlightResizeTxId == completion->id) {
            m_interactiveGrab.inFlightResizeTxId = 0;
        }

        if (m_placementObserver.onLayoutTransactionCompleted) {
            m_placementObserver.onLayoutTransactionCompleted(m_placementObserver.userData, completion->id,
                                                             completion->timedOut);
        }

        if (m_interactiveGrab.kind == InteractiveGrabKind::Resize && !m_interactiveGrab.handledByPlacement
            && m_interactiveGrab.hasPendingResizeGeometry && !layoutWaitsFor(m_interactiveGrab.view)
            && (m_presentedFrameSequence == 0 || m_interactiveGrab.lastResizeTxFrame != m_presentedFrameSequence)) {
            dispatchInteractiveResizeGeometry(m_interactiveGrab.pendingResizeGeometry);
        }
    }
    return completedAny;
}

void Compositor::dispatchInteractiveResizeGeometry(const RectI& geometry)
{
    if (m_interactiveGrab.kind != InteractiveGrabKind::Resize || m_interactiveGrab.handledByPlacement) {
        return;
    }
    const ViewId grabbedView = m_interactiveGrab.view;
    m_interactiveGrab.hasPendingResizeGeometry = false;
    m_interactiveGrab.inFlightResizeTxId = 0;
    // The resize belongs to the output of the view, as layoutWaitsFor() judges it, also when an edge leaves that
    // output. It replaces a layout that takes a tile to another output.
    const ViewHot* const grabbed = m_views.hot(grabbedView);
    const LayoutTransactionEntry* const waiting = m_layoutTransactions.entryFor(grabbedView);
    const OutputId ofTile = waiting ? tileOutput(grabbedView, waiting->output) : OutputId{};
    const LayoutTransactionTarget target{.view = grabbedView,
                                         .targetGeometry = geometry,
                                         .resizing = true,
                                         .output = ofTile.isValid() ? ofTile
                                             : grabbed              ? grabbed->output
                                                                    : OutputId{}};
    const std::uint64_t txId = beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1),
                                                      LayoutTransactionManager::kInteractiveResizeTimeoutNs);
    if (txId != 0 && m_interactiveGrab.kind == InteractiveGrabKind::Resize && !m_interactiveGrab.handledByPlacement
        && m_interactiveGrab.view == grabbedView) {
        m_interactiveGrab.lastResizeTxFrame = m_presentedFrameSequence;
        if (m_layoutTransactions.isActive(txId)) {
            m_interactiveGrab.inFlightResizeTxId = txId;
        }
    }
}

std::uint64_t Compositor::beginLayoutTransaction(std::span<const LayoutTransactionTarget> targets,
                                                 std::uint64_t timeoutNs)
{
    // The tabs of a group share one frame, so the tab that shows takes the target of a hidden one. A fullscreen view
    // keeps the area of its output.
    std::vector<LayoutTransactionTarget> shownTargets;
    if (std::any_of(targets.begin(), targets.end(), [this](const LayoutTransactionTarget& target) {
            return shownTabFor(target.view) != target.view || isViewFullscreen(target.view);
        })) {
        shownTargets.reserve(targets.size());
        for (LayoutTransactionTarget target : targets) {
            const ViewId shown = shownTabFor(target.view);
            if (shown != target.view) {
                // The caller judged the hidden tab. The pointer can hold the one that shows.
                if (const ViewHot* const shownHot = m_views.hot(shown); !shownHot || shownHot->interactiveMoving) {
                    continue;
                }
                if (std::any_of(targets.begin(), targets.end(), [shown](const LayoutTransactionTarget& other) {
                        return other.view == shown;
                    })) {
                    continue;
                }
                target.targetGeometry =
                    frameToContentGeometry(shown, contentToFrameGeometry(target.view, target.targetGeometry));
                target.view = shown;
            }
            if (isViewFullscreen(target.view)) {
                placeFullscreenView(target);
                continue;
            }
            shownTargets.push_back(target);
        }
        if (shownTargets.empty()) {
            return 0;
        }
        targets = shownTargets;
    }
    const std::uint64_t nowNs = currentMonotonicNs();
    const std::uint64_t txId = m_layoutTransactions.beginTransaction(*this, targets, nowNs, timeoutNs);
    if (txId != 0) {
        (void)tryCompleteLayoutTransaction(nowNs);
        if (m_layoutTransactions.hasActiveTransaction()) {
            m_display.flushClients();
        }
    }
    return txId;
}

void Compositor::setViewContentClipped(ViewHot& vh, bool clipped)
{
    m_scene.setClipChildren(vh.viewRootNode, false);
    if (!vh.surface.isValid()) {
        return;
    }
    if (const SurfaceHot* const sh = m_surfaces.hot(vh.surface)) {
        if (clipped) {
            // The container is at the window geometry position negated, so that the frame is at the view origin.
            // The clip is the frame: at the window geometry position in the coordinates of the container.
            const RectI wg = viewWindowGeometry(vh);
            m_scene.setSize(sh->containerNode, vh.geometry.width, vh.geometry.height);
            m_scene.setClipChildrenRect(
                sh->containerNode, RectI{wg.x, wg.y, std::max(0, vh.geometry.width), std::max(0, vh.geometry.height)});
            m_scene.setShownClip(sh->containerNode, contentClip(vh).translated(wg.x, wg.y));
        } else {
            m_scene.setClipChildren(sh->containerNode, false);
            m_scene.setShownClip(sh->containerNode, {});
        }
        // The view blur is outside the container, so it follows the crop on its own.
        syncSurfaceBackgroundBlur(vh.surface);
    }
}

RectI Compositor::viewWindowGeometry(const ViewHot& vh) const noexcept
{
    const XdgToplevelHot* const tl = vh.toplevel.isValid() ? m_xdgToplevels.hot(vh.toplevel) : nullptr;
    const XdgSurfaceHot* const xdg = tl ? m_xdgSurfaces.hot(tl->xdgSurface) : nullptr;
    return xdg ? xdg->effectiveGeometry : RectI{};
}

RectI Compositor::viewWindowGeometry(ViewId viewId) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    return vh ? viewWindowGeometry(*vh) : RectI{};
}

RectI Compositor::viewSurfaceRect(ViewId viewId, const RectI& frame) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    const SurfaceHot* const sh = (vh && vh->surface.isValid()) ? m_surfaces.hot(vh->surface) : nullptr;
    if (!sh) {
        return {};
    }
    const RectI wg = viewWindowGeometry(*vh);
    return RectI{RectI::clampInt32(static_cast<std::int64_t>(frame.x) - wg.x),
                 RectI::clampInt32(static_cast<std::int64_t>(frame.y) - wg.y), sh->committed.surfaceWidth,
                 sh->committed.surfaceHeight};
}

RectI Compositor::viewDamageBounds(ViewId viewId, const RectI& frame) const noexcept
{
    const RectI bounds = viewVisualBounds(viewId, frame);
    const ViewHot* const vh = m_views.hot(viewId);
    const std::int32_t inset = vh ? tabIndicatorInset(*vh) : 0;
    if (inset == 0 || frame.isEmpty()) {
        return bounds;
    }
    const bool atLeft = m_tabIndicatorConfig.edge == TabIndicatorEdge::Left;
    return bounds.united(RectI{frame.x - (atLeft ? inset : 0), frame.y - (atLeft ? 0 : inset),
                               frame.width + (atLeft ? inset : 0), frame.height + (atLeft ? 0 : inset)});
}

RectI Compositor::viewVisualBounds(ViewId viewId, const RectI& frame) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return frame;
    }
    const XdgToplevelHot* const tl = vh->toplevel.isValid() ? m_xdgToplevels.hot(vh->toplevel) : nullptr;
    if (const XdgSurfaceHot* const xdg = tl ? m_xdgSurfaces.hot(tl->xdgSurface) : nullptr) {
        const RectI tree = xdg->treeBounds.translated(
            RectI::clampInt32(static_cast<std::int64_t>(frame.x) - xdg->effectiveGeometry.x),
            RectI::clampInt32(static_cast<std::int64_t>(frame.y) - xdg->effectiveGeometry.y));
        return frame.united(tree);
    }
    return frame.united(viewSurfaceRect(viewId, frame));
}

template<typename Visit>
void Compositor::forEachMappedSubsurface(SurfaceId surfaceId, Visit&& visit) const
{
    const SurfaceHot* const sh = m_surfaces.hot(surfaceId);
    if (!sh) {
        return;
    }
    // The container of a surface holds its content node and the containers of its subsurfaces and popups. A walk
    // of the scene visits only this tree. A subsurface counts when it and every subsurface above it are mapped.
    const auto addChildren = [&](const auto& self, SurfaceId parent, NodeId parentContainer, std::int64_t originX,
                                 std::int64_t originY, int depth) -> void {
        if (depth >= kMaxSubsurfaceDepth) {
            return;
        }
        const NodeHot* const containerHot = m_scene.hot(parentContainer);
        for (NodeId child = containerHot ? containerHot->firstChild : NodeId{}; child.isValid();) {
            const NodeHot* const childHot = m_scene.hot(child);
            if (!childHot) {
                break;
            }
            const NodeId next = childHot->nextSibling;
            if (childHot->kind == NodeKind::Layer) {
                SurfaceId childSurface;
                for (NodeId inner = childHot->firstChild; inner.isValid();) {
                    const NodeHot* const innerHot = m_scene.hot(inner);
                    if (!innerHot) {
                        break;
                    }
                    if (innerHot->kind == NodeKind::Surface && innerHot->surface.isValid()) {
                        childSurface = innerHot->surface;
                        break;
                    }
                    inner = innerHot->nextSibling;
                }
                const SurfaceHot* const childSh = m_surfaces.hot(childSurface);
                const SubsurfaceHot* const sub =
                    (childSh && childSh->role == SurfaceRole::Subsurface && childSh->committed.mapped)
                    ? m_subsurfaces.hot(childSh->subsurface)
                    : nullptr;
                if (sub && sub->parentSurface == parent && sub->surface == childSurface) {
                    const std::int64_t childX = originX + sub->x;
                    const std::int64_t childY = originY + sub->y;
                    visit(childSurface, *childSh, childX, childY);
                    self(self, childSurface, childSh->containerNode, childX, childY, depth + 1);
                }
            }
            child = next;
        }
    };
    addChildren(addChildren, surfaceId, sh->containerNode, 0, 0, 0);
}

RectI Compositor::surfaceTreeBounds(SurfaceId surfaceId) const noexcept
{
    const SurfaceHot* const sh = m_surfaces.hot(surfaceId);
    if (!sh) {
        return {};
    }
    RectI bounds{0, 0, sh->committed.surfaceWidth, sh->committed.surfaceHeight};
    forEachMappedSubsurface(surfaceId, [&bounds](SurfaceId, const SurfaceHot& childSh, std::int64_t x, std::int64_t y) {
        bounds = bounds.united(RectI{RectI::clampInt32(x), RectI::clampInt32(y), childSh.committed.surfaceWidth,
                                     childSh.committed.surfaceHeight});
    });
    return bounds;
}

void Compositor::syncSurfaceTreeMoved(SurfaceId surfaceId)
{
    // A surface tree moved: each of its surfaces has new outputs, and a text input popup follows its surface. The
    // xdg popups of a surface are in its scene tree, so they and their own trees moved too.
    std::vector<SurfaceId> moved;
    std::vector<SurfaceId> roots{surfaceId};
    for (std::size_t i = 0; i < roots.size() && i < m_surfaces.ids().size(); ++i) {
        const SurfaceId root = roots[i];
        moved.push_back(root);
        forEachMappedSubsurface(root, [&moved](SurfaceId child, const SurfaceHot&, std::int64_t, std::int64_t) {
            moved.push_back(child);
        });
        for (const XdgPopupId popupId : m_xdgPopups.ids()) {
            const XdgPopupHot* const pop = m_xdgPopups.hot(popupId);
            const XdgSurfaceHot* const parent = pop ? m_xdgSurfaces.hot(pop->parentXdgSurface) : nullptr;
            const LayerSurfaceHot* const parentLayer = pop ? m_layerSurfaces.hot(pop->parentLayerSurface) : nullptr;
            const SurfaceHot* const popSh = pop ? m_surfaces.hot(pop->surface) : nullptr;
            const bool childOfRoot =
                (parent && parent->surface == root) || (parentLayer && parentLayer->surface == root);
            if (childOfRoot && popSh && popSh->committed.mapped) {
                roots.push_back(pop->surface);
            }
        }
    }
    for (const SurfaceId id : moved) {
        updateSurfacePrimaryOutput(id);
        m_textInputMethod.onSurfaceMoved(id);
    }
}

RectI Compositor::committedFrameSize(const ViewHot& vh) const noexcept
{
    const SurfaceHot* const sh = vh.surface.isValid() ? m_surfaces.hot(vh.surface) : nullptr;
    if (!sh) {
        return {};
    }
    const RectI wg = viewWindowGeometry(vh);
    return wg.isEmpty() ? RectI{0, 0, sh->committed.surfaceWidth, sh->committed.surfaceHeight}
                        : RectI{0, 0, wg.width, wg.height};
}

RectI Compositor::contentClip(const ViewHot& vh) const noexcept
{
    const RectI committed = committedFrameSize(vh);
    for (const LayoutCrossfadeState& cf : m_layoutCrossfades) {
        if (!cf.active || committed.isEmpty() || m_views.hot(cf.view) != &vh) {
            continue;
        }
        const auto [shareX, shareY] = cf.liveShare(committed);
        return RectI{0, 0, RectI::clampInt32(std::max(1LL, std::llround(committed.width / std::max(shareX, 1.0e-3)))),
                     RectI::clampInt32(std::max(1LL, std::llround(committed.height / std::max(shareY, 1.0e-3))))};
    }
    return RectI{0, 0, std::max(0, vh.geometry.width), std::max(0, vh.geometry.height)};
}

bool Compositor::committedFrameFits(const ViewHot& vh) const noexcept
{
    if (!vh.surface.isValid() || !m_surfaces.hot(vh.surface)) {
        return false;
    }
    const RectI drawn = committedFrameSize(vh);
    return drawn.width <= vh.geometry.width && drawn.height <= vh.geometry.height;
}

bool Compositor::applyXdgWindowGeometry(XdgSurfaceId xdgSurfaceId)
{
    XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(xdgSurfaceId);
    const SurfaceHot* const sh = xdg ? m_surfaces.hot(xdg->surface) : nullptr;
    if (!sh) {
        return false;
    }
    // xdg-shell: the window geometry is clamped to the bounds of the surface tree, and a surface with no
    // window geometry has those bounds as its window geometry.
    const RectI tree = surfaceTreeBounds(xdg->surface);
    RectI effective = xdg->windowGeometry ? xdg->windowGeometry->intersected(tree) : tree;
    if (effective.isEmpty()) {
        effective = tree;
    }
    const bool originChanged = effective.x != xdg->effectiveGeometry.x || effective.y != xdg->effectiveGeometry.y;
    const bool changed = effective != xdg->effectiveGeometry || tree != xdg->treeBounds;
    xdg->effectiveGeometry = effective;
    xdg->treeBounds = tree;
    if (xdg->toplevel.isValid()) {
        // The frame is at the view origin, so the surface origin is at the window geometry position negated.
        m_scene.setPosition(sh->containerNode, RectI::clampInt32(-static_cast<std::int64_t>(effective.x)),
                            RectI::clampInt32(-static_cast<std::int64_t>(effective.y)));
    } else if (xdg->popup.isValid()) {
        syncXdgPopupPosition(xdg->popup);
    }
    if (originChanged) {
        // The surface tree moved with the origin, though the frame stays. A child popup keeps its place in the
        // parent frame: its position in the parent surface changes, and its place on the outputs does not. The
        // popups get their positions first, so the outputs of the tree come from the final places. A toplevel that
        // maps gets its outputs after placement places it.
        for (const XdgPopupId popupId : m_xdgPopups.ids()) {
            if (const XdgPopupHot* const pop = m_xdgPopups.hot(popupId); pop && pop->parentXdgSurface == xdgSurfaceId) {
                syncXdgPopupPosition(popupId);
            }
        }
        const XdgToplevelHot* const tl = xdg->toplevel.isValid() ? m_xdgToplevels.hot(xdg->toplevel) : nullptr;
        const ViewHot* const vh = tl ? m_views.hot(tl->view) : nullptr;
        if (!tl || (vh && vh->mapped)) {
            syncSurfaceTreeMoved(xdg->surface);
        }
    }
    return changed;
}

SurfaceId Compositor::rootSurfaceOf(SurfaceId surfaceId) const noexcept
{
    SurfaceId root = surfaceId;
    for (int depth = 0; depth < kMaxSubsurfaceDepth; ++depth) {
        const SurfaceHot* const cur = m_surfaces.hot(root);
        const SubsurfaceHot* const sub =
            (cur && cur->subsurface.isValid()) ? m_subsurfaces.hot(cur->subsurface) : nullptr;
        if (!sub || !sub->parentSurface.isValid() || sub->parentSurface == root) {
            break;
        }
        root = sub->parentSurface;
    }
    return root;
}

void Compositor::refreshTreeWindowGeometry(SurfaceId surfaceId)
{
    const SurfaceHot* const rootSh = m_surfaces.hot(rootSurfaceOf(surfaceId));
    if (!rootSh || !rootSh->committed.mapped || !rootSh->xdgSurface.isValid()) {
        return;
    }
    const XdgSurfaceId xdgId = rootSh->xdgSurface;
    const XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(xdgId);
    const XdgToplevelHot* const tl = (xdg && xdg->toplevel.isValid()) ? m_xdgToplevels.hot(xdg->toplevel) : nullptr;
    const ViewId viewId = tl ? tl->view : ViewId{};
    const ViewHot* const oldVh = viewId.isValid() ? m_views.hot(viewId) : nullptr;
    const RectI oldVisual = oldVh ? viewDamageBounds(viewId, oldVh->geometry) : RectI{};
    if (!applyXdgWindowGeometry(xdgId) || !viewId.isValid()) {
        return;
    }
    ViewHot* const vh = m_views.hot(viewId);
    const XdgSurfaceHot* const applied = m_xdgSurfaces.hot(xdgId);
    if (!vh || !applied || !vh->mapped) {
        return;
    }
    damageGlobalRect(oldVisual);
    const SurfaceId rootSurface = vh->surface;
    if (vh->croppedLateClient) {
        // The crop keeps the geometry of the layout, and clips at its frame, which moved.
        setViewContentClipped(*vh, true);
        damageGlobalRect(viewDamageBounds(viewId, vh->geometry));
        m_extImageCopyCapture.onViewUpdated(viewId);
        return;
    }
    const RectI oldGeometry = vh->geometry;
    vh->geometry.width = applied->effectiveGeometry.width;
    vh->geometry.height = applied->effectiveGeometry.height;
    takeTabSize(viewId, /*acknowledged=*/false, /*drew=*/true);
    m_scene.setSize(vh->viewRootNode, vh->geometry.width, vh->geometry.height);
    damageGlobalRect(viewDamageBounds(viewId, vh->geometry));
    const bool frameChanged = vh->geometry != oldGeometry;
    if (frameChanged) {
        syncViewDecorations(viewId);
    }
    // The blur node and a toplevel capture follow the frame, which the window geometry moved or resized.
    syncSurfaceBackgroundBlur(rootSurface);
    m_extImageCopyCapture.onViewUpdated(viewId);
    // A subsurface can leave while its client disconnects or the compositor shuts down. Placement hears of the
    // frame only from a live compositor.
    if (frameChanged && !m_shuttingDown) {
        syncViewOutputToClientFrame(viewId, /*moved=*/false);
    }
    if (frameChanged && !m_shuttingDown && m_placementObserver.onViewGeometryChanged) {
        if (const ViewHot* const changed = m_views.hot(viewId)) {
            m_placementObserver.onViewGeometryChanged(m_placementObserver.userData, viewId, changed->geometry);
        }
    }
}

void Compositor::syncXdgPopupPosition(XdgPopupId popupId)
{
    const XdgPopupHot* const pop = m_xdgPopups.hot(popupId);
    const SurfaceHot* const sh = pop ? m_surfaces.hot(pop->surface) : nullptr;
    if (!sh) {
        return;
    }
    // The positioner places the window geometry of the popup relative to the window geometry of its parent.
    // A layer surface parent has no window geometry.
    const XdgSurfaceHot* const own = m_xdgSurfaces.hot(pop->xdgSurface);
    const XdgSurfaceHot* const parent =
        pop->parentXdgSurface.isValid() ? m_xdgSurfaces.hot(pop->parentXdgSurface) : nullptr;
    const std::int64_t x = static_cast<std::int64_t>(pop->geometry.x) + (parent ? parent->effectiveGeometry.x : 0)
        - (own ? own->effectiveGeometry.x : 0);
    const std::int64_t y = static_cast<std::int64_t>(pop->geometry.y) + (parent ? parent->effectiveGeometry.y : 0)
        - (own ? own->effectiveGeometry.y : 0);
    m_scene.setPosition(sh->containerNode, RectI::clampInt32(x), RectI::clampInt32(y));
}

std::optional<RectI> Compositor::areaForPopup(const XdgPopupHot& popup) const
{
    // The place of the direct parent on the screens, from the window or the panel at the end of the chain.
    std::int64_t x = 0;
    std::int64_t y = 0;
    OutputId output;
    bool wholeOutput = false;
    RectI panel;
    ViewId fullscreen;
    const XdgPopupHot* current = &popup;
    for (std::size_t depth = 0; current && depth <= m_xdgPopups.size(); ++depth) {
        if (const LayerSurfaceHot* const layer = m_layerSurfaces.hot(current->parentLayerSurface)) {
            const SurfaceHot* const sh = m_surfaces.hot(layer->surface);
            if (!sh || layer->closed) {
                return std::nullopt;
            }
            panel = m_scene.globalGeometry(sh->containerNode);
            panel.width = sh->committed.surfaceWidth;
            panel.height = sh->committed.surfaceHeight;
            x += panel.x;
            y += panel.y;
            output = layer->output;
            // This surface ignores the other panels itself.
            wholeOutput = layer->exclusiveZone == -1;
            break;
        }
        const XdgSurfaceHot* const parent = m_xdgSurfaces.hot(current->parentXdgSurface);
        if (!parent) {
            return std::nullopt;
        }
        if (const XdgToplevelHot* const toplevel = m_xdgToplevels.hot(parent->toplevel)) {
            const ViewHot* const vh = m_views.hot(toplevel->view);
            if (!vh || !vh->mapped) {
                return std::nullopt;
            }
            x += vh->geometry.x;
            y += vh->geometry.y;
            output = vh->output;
            wholeOutput = isViewFullscreen(toplevel->view);
            fullscreen = fullscreenViewOf(toplevel->view);
            break;
        }
        current = m_xdgPopups.hot(parent->popup);
        if (!current) {
            return std::nullopt;
        }
        x += current->geometry.x;
        y += current->geometry.y;
    }
    // A window can be on two screens. The popup stays on the one that has the center of its anchor.
    if (!wholeOutput) {
        const RectI& anchor = popup.positioner.anchorRect;
        output = enabledOutputAt(RectI{RectI::clampInt32(x + anchor.x + anchor.width / 2),
                                       RectI::clampInt32(y + anchor.y + anchor.height / 2), 0, 0},
                                 output);
        // A dialog of a fullscreen window has the whole output too, but not on another output.
        const ViewHot* const cover = m_views.hot(fullscreen);
        wholeOutput = cover && cover->output == output;
    }
    const OutputHot* const oh = m_outputs.hot(output);
    if (!oh || oh->logicalGeometry.isEmpty()) {
        return std::nullopt;
    }
    RectI area = wholeOutput || oh->usableArea.isEmpty() ? oh->logicalGeometry : oh->usableArea;
    if (const RectI own = panel.intersected(oh->logicalGeometry); !own.isEmpty()) {
        // The usable area leaves out each panel. A menu can cover the panel that it belongs to.
        area = area.united(own);
    }
    return RectI{RectI::clampInt32(area.x - x), RectI::clampInt32(area.y - y), area.width, area.height};
}

RectI Compositor::placeXdgPopup(XdgPopupId popupId) const
{
    const XdgPopupHot* const popup = m_xdgPopups.hot(popupId);
    if (!popup) {
        return {};
    }
    const std::optional<RectI> area = areaForPopup(*popup);
    return area ? popupPlaceWithin(popup->positioner, *area) : popupPlace(popup->positioner);
}

void Compositor::syncReactivePopups()
{
    for (const XdgPopupId id : m_xdgPopups.ids()) {
        XdgPopupHot* const popup = m_xdgPopups.hot(id);
        const XdgSurfaceHot* const xdg = popup ? m_xdgSurfaces.hot(popup->xdgSurface) : nullptr;
        if (!xdg || !popup->positioner.reactive || !xdg->initialConfigureSent || xdg->queuedResets > 0) {
            continue;
        }
        if (popup->hasPendingGeometry) {
            continue; // The client gets the newest place after its answer, so a slow one still follows.
        }
        const std::optional<RectI> area = areaForPopup(*popup);
        const RectI place = area ? popupPlaceWithin(popup->positioner, *area) : popup->geometry;
        if (place == popup->geometry) {
            continue;
        }
        popup->pendingGeometry = place;
        popup->hasPendingGeometry = true;
        popup->pendingGeometrySerial = m_xdgShell.sendPopupConfigure(id, place.x, place.y, place.width, place.height);
    }
}

void Compositor::cropViewUntilLayoutCompletes(ViewId viewId, std::uint32_t expectedSerial)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return;
    }
    vh->croppedLateClient = true;
    vh->cropExpectedSerial = expectedSerial;
    setViewContentClipped(*vh, true);
}

bool Compositor::releaseViewFromLayoutTransaction(ViewId viewId, const RectI& geometry, OutputId layoutOutput)
{
    if (const LayoutTransactionEntry* const entry = m_layoutTransactions.entryFor(viewId);
        entry && entry->isXwayland && entry->lockedCommit.isValid()) {
        cropViewUntilLayoutCompletes(viewId);
    }
    m_layoutTransactions.removeView(*this, viewId);
    const bool changed = setViewGeometry(viewId, geometry, /*interactive=*/false, /*forceConfigure=*/true,
                                         /*skipAnimation=*/false, layoutOutput);
    // Observers of the geometry can change the view slots, so the view is read again. The crop
    // clips to the new geometry, or ends when the committed content fits it.
    if (ViewHot* const vh = m_views.hot(viewId)) {
        endCropIfContentFits(*vh);
    }
    return changed;
}

void Compositor::restoreXwaylandViewAfterCancelledLayout(ViewId viewId)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->isXwayland || !vh->mapped) {
        return;
    }
    if (m_xwaylandHooks.onViewConfigure) {
        m_xwaylandHooks.onViewConfigure(m_xwaylandHooks.userData, viewId, vh->geometry, /*interactive=*/false);
    }
    // Content larger than the geometry stays cropped: the configure above asks the client for a
    // commit that fits, and that commit ends the crop.
    endCropIfContentFits(*vh);
}

void Compositor::endCropIfContentFits(ViewHot& vh)
{
    if (!vh.croppedLateClient) {
        return;
    }
    // A commit still in the queue (one that a cancel released) is not drawn yet, so its fit is
    // not known.
    if (vh.surface.isValid() && m_commitQueues.pendingCount(vh.surface) == 0 && committedFrameFits(vh)) {
        vh.croppedLateClient = false;
        vh.cropExpectedSerial = 0;
        setViewContentClipped(vh, false);
    } else {
        // The crop stays: it clips to the view's geometry as it is now.
        setViewContentClipped(vh, true);
    }
}

RectI Compositor::placeGeometry(ViewId viewId, const RectI& placeFrame) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || placeFrame.isEmpty()) {
        return {};
    }
    // The place has a border, which the state has not.
    const ExclusiveInsets insets = decorationInsetsFor(*vh, hasTileFrame(viewId), /*maximized=*/false);
    return RectI{placeFrame.x + insets.left, placeFrame.y + insets.top,
                 std::max<std::int32_t>(1, placeFrame.width - insets.left - insets.right),
                 std::max<std::int32_t>(1, placeFrame.height - insets.top - insets.bottom)};
}

RectI Compositor::placeFrame(ViewId viewId, const RectI& place) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || place.isEmpty()) {
        return {};
    }
    const ExclusiveInsets insets = decorationInsetsFor(*vh, hasTileFrame(viewId), /*maximized=*/false);
    return RectI{place.x - insets.left, place.y - insets.top, place.width + insets.left + insets.right,
                 place.height + insets.top + insets.bottom};
}

RectI Compositor::placeWithoutTabs(ViewId viewId, const RectI& place) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    const std::int32_t inset = vh && !place.isEmpty() ? tabIndicatorInset(*vh) : 0;
    if (inset == 0) {
        return place;
    }
    const RectI plain = placeFrame(viewId, place);
    const RectI frame = tabFrameOf(viewId, place);
    const std::int32_t width = place.width + frame.width - plain.width;
    const std::int32_t height = place.height + frame.height - plain.height;
    return m_tabIndicatorConfig.edge == TabIndicatorEdge::Left ? RectI{place.x - inset, place.y, width + inset, height}
                                                               : RectI{place.x, place.y - inset, width, height + inset};
}

RectI Compositor::placeBesideTabs(ViewId viewId, const RectI& place) const noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    const std::int32_t inset = vh && !place.isEmpty() ? tabIndicatorInset(*vh) : 0;
    return m_tabIndicatorConfig.edge == TabIndicatorEdge::Left
        ? RectI{place.x + inset, place.y, std::max<std::int32_t>(inset > 0 ? 1 : 0, place.width - inset), place.height}
        : RectI{place.x, place.y + inset, place.width, std::max<std::int32_t>(inset > 0 ? 1 : 0, place.height - inset)};
}

RectI Compositor::waitingPlace(ViewId viewId) const noexcept
{
    const LayoutTransactionEntry* const entry = m_layoutTransactions.entryFor(viewId);
    if (!entry) {
        return {};
    }
    // The target of a view in a state can be the area of that state.
    return isViewMaximized(viewId) || isViewFullscreen(viewId) ? placeGeometry(viewId, entry->placeFrame)
                                                               : entry->targetGeometry;
}

void Compositor::storePlace(ViewId viewId, const RectI& place) noexcept
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || place.isEmpty()) {
        return;
    }
    if (isViewMaximized(viewId)) {
        vh->preMaximizedGeometry = place;
    }
    if (isViewFullscreen(viewId)) {
        vh->preFullscreenGeometry = place;
    }
}

void Compositor::keepGrabLayout(ViewId viewId, const RectI& place, OutputId output, const RectI& area) noexcept
{
    const ViewHot* const vh = m_views.hot(viewId);
    InteractiveGrabState& grab = m_interactiveGrab;
    if (!vh || grab.kind != InteractiveGrabKind::Move || grab.view != viewId) {
        return;
    }
    grab.gotLayout = true;
    const bool sameStates =
        isViewMaximized(viewId) == grab.startedMaximized && isViewFullscreen(viewId) == grab.startedFullscreen;
    grab.layoutArea = sameStates ? area : RectI{};
    if (output.isValid()) {
        grab.startOutput = output;
    }
    if (!place.isEmpty()) {
        grab.startPlace = place;
        keepGrabTabInsets();
        grab.startTabWidth = vh->tabWidth;
        grab.startTabHeight = vh->tabHeight;
    }
}

void Compositor::placeFullscreenView(const LayoutTransactionTarget& target)
{
    const ViewHot* const vh = m_views.hot(target.view);
    if (!vh || !vh->mapped) {
        return;
    }
    OutputId output = outputForFrame(target.targetGeometry);
    if (const OutputId ofTile = tileOutput(target.view, target.output); output.isValid() && ofTile.isValid()) {
        output = ofTile;
    }
    if (output.isValid() && output != vh->output) {
        (void)moveStateToOutput(target.view, vh->output, output);
        (void)setViewFullscreen(target.view, true, /*forceConfigure=*/false, output);
        // The layout moved the view, so the new output is its own.
        if (ViewHot* const moved = m_views.hot(target.view)) {
            moved->fullscreenHomeOutput = {};
        }
    }
    if (!target.placeFrame.isEmpty()) {
        keepTabFrameSize(target.view, target.placeFrame);
        storePlace(target.view, placeGeometry(target.view, target.placeFrame));
    }
    keepGrabLayout(target.view, ownGeometry(target.view), output, {});
    if (const ViewHot* const placed = m_views.hot(target.view); placed && placed->toplevel.isValid()) {
        m_xdgSessionManagement.onToplevelStateChanged(placed->toplevel, /*persistNow=*/true);
    }
}

void Compositor::applyTransactionViewGeometry(ViewId viewId, const RectI& targetRect, bool cropLateClient,
                                              std::uint32_t expectedSerial, const RectI& placeFrame,
                                              OutputId layoutOutput)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return;
    }
    const OutputId ofTile = tileOutput(viewId, layoutOutput);
    const OutputId targetOutput = ofTile.isValid() ? ofTile : outputForFrame(targetRect);
    // The places that a maximized or fullscreen view goes back to follow it to the output of the target.
    if (targetOutput.isValid() && targetOutput != vh->output) {
        (void)moveStateToOutput(viewId, vh->output, targetOutput);
    }
    const RectI oldGeom = vh->geometry;
    requestTabSize(viewId, targetRect);
    vh->geometry = targetRect;
    vh->pendingGeometry = targetRect;
    vh->hasExplicitGeometry = true;
    if (vh->tabGroup.isValid()) {
        if (TabGroupHot* const tgh = m_tabGroups.hot(vh->tabGroup); tgh && tgh->activeView == viewId) {
            tgh->geometry = targetRect;
        }
    }
    vh->croppedLateClient = cropLateClient;
    vh->cropExpectedSerial = cropLateClient ? expectedSerial : 0;

    m_scene.setGeometry(vh->viewRootNode, targetRect);
    setViewContentClipped(*vh, cropLateClient);
    if (!oldGeom.isEmpty()) {
        damageGlobalRect(viewDamageBounds(viewId, oldGeom));
    }
    damageGlobalRect(viewDamageBounds(viewId, targetRect));
    syncViewDecorations(viewId);
    if (vh->surface.isValid() && vh->blurNode.isValid()) {
        syncSurfaceBackgroundBlur(vh->surface);
    }

    const OutputId prevOutput = vh->output;
    if (vh->surface.isValid()) {
        syncSurfaceTreeMoved(vh->surface);
        if (targetOutput.isValid()) {
            vh->output = targetOutput;
        }
        finishViewOutputChange(viewId, prevOutput);
    }
    if (!placeFrame.isEmpty()) {
        // The view goes back to that place, and its tab group has it. The border depends on the output, so this is
        // last.
        keepTabFrameSize(viewId, placeFrame);
        storePlace(viewId, placeGeometry(viewId, placeFrame));
    }
    // The place can be new.
    settleXwaylandTab(viewId, targetRect);
    const bool inState = isViewMaximized(viewId) || isViewFullscreen(viewId);
    keepGrabLayout(viewId, inState ? ownGeometry(viewId) : targetRect, vh->output, inState ? targetRect : RectI{});
    if (oldGeom != targetRect && m_placementObserver.onViewGeometryChanged) {
        m_placementObserver.onViewGeometryChanged(m_placementObserver.userData, viewId, targetRect);
    }
    if (const ViewHot* const curVh = m_views.hot(viewId); curVh && curVh->mapped && curVh->toplevel.isValid()
        && (oldGeom != targetRect || curVh->output != prevOutput || !placeFrame.isEmpty())) {
        m_xdgSessionManagement.onToplevelStateChanged(
            curVh->toplevel, /*persistNow=*/!(curVh->interactiveMoving || curVh->interactiveResizing));
    }
}

void Compositor::drainUnlockedCommits()
{
    if (m_shuttingDown) {
        return;
    }
    drainCommits();
}

void Compositor::requestInteractiveMove(XdgToplevelId toplevelId, wl_client* client, std::uint32_t serial)
{
    const XdgToplevelHot* const tl = m_xdgToplevels.hot(toplevelId);
    if (!tl || !tl->view.isValid()) {
        return;
    }
    const ViewId viewId = tl->view;
    std::uint32_t triggerButton = 0;
    if (m_wlSeat.matchesLastButtonPress(client, serial, &triggerButton)) {
        const auto& pressed = m_input.pressedButtons();
        if (std::find(pressed.begin(), pressed.end(), triggerButton) != pressed.end()) {
            (void)beginInteractiveMove(viewId, triggerButton);
            return;
        }
    }
    if (!client || serial == 0) {
        return;
    }
    ActiveTouchPoint* matchedPt = nullptr;
    for (ActiveTouchPoint& pt : m_activeTouchPoints) {
        if (!pt.active || pt.kind != TouchTargetKind::ClientSurface || pt.downSerial != serial) {
            continue;
        }
        if (m_wlSeat.clientForSurface(pt.surface) != client) {
            continue;
        }
        if (pt.view != viewId) {
            continue;
        }
        matchedPt = &pt;
        break;
    }
    if (!matchedPt) {
        return;
    }
    const std::int32_t touchId = matchedPt->id;
    const double startX = matchedPt->globalX;
    const double startY = matchedPt->globalY;
    if (!beginInteractiveMoveInternal(viewId, /*triggerButton=*/0, startX, startY, /*isTouchGrab=*/true, touchId)) {
        return;
    }
    if (!matchedPt->active || matchedPt->id != touchId) {
        endInteractiveGrab(/*cancelled=*/true, /*restorePointerFocus=*/false);
        return;
    }
    for (ActiveTouchPoint& pt : m_activeTouchPoints) {
        if (!pt.active || &pt == matchedPt || pt.kind != TouchTargetKind::ClientSurface) {
            continue;
        }
        if (m_wlSeat.clientForSurface(pt.surface) == client) {
            pt.kind = TouchTargetKind::None;
            pt.surface = SurfaceId{};
            pt.view = ViewId{};
            pt.downSerial = 0;
        }
    }
    matchedPt->kind = TouchTargetKind::SsdTitleBar;
    matchedPt->view = viewId;
    matchedPt->surface = SurfaceId{};
    matchedPt->downSerial = 0;
    m_wlSeat.sendTouchCancelToClient(client);
}

void Compositor::requestInteractiveResize(XdgToplevelId toplevelId, wl_client* client, std::uint32_t serial,
                                          std::uint32_t edges)
{
    const XdgToplevelHot* const tl = m_xdgToplevels.hot(toplevelId);
    constexpr std::uint32_t kAllEdges = XDG_TOPLEVEL_RESIZE_EDGE_TOP | XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM
        | XDG_TOPLEVEL_RESIZE_EDGE_LEFT | XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
    constexpr std::uint32_t kVerticalBoth = XDG_TOPLEVEL_RESIZE_EDGE_TOP | XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM;
    constexpr std::uint32_t kHorizontalBoth = XDG_TOPLEVEL_RESIZE_EDGE_LEFT | XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
    if (!tl || !tl->view.isValid() || edges == 0 || (edges & ~kAllEdges) != 0
        || (edges & kVerticalBoth) == kVerticalBoth || (edges & kHorizontalBoth) == kHorizontalBoth) {
        return;
    }
    const ViewId viewId = tl->view;
    std::uint32_t triggerButton = 0;
    if (m_wlSeat.matchesLastButtonPress(client, serial, &triggerButton)) {
        const auto& pressed = m_input.pressedButtons();
        if (std::find(pressed.begin(), pressed.end(), triggerButton) != pressed.end()) {
            (void)beginInteractiveResize(viewId, edges, triggerButton);
            return;
        }
    }
    if (!client || serial == 0) {
        return;
    }
    ActiveTouchPoint* matchedPt = nullptr;
    for (ActiveTouchPoint& pt : m_activeTouchPoints) {
        if (!pt.active || pt.kind != TouchTargetKind::ClientSurface || pt.downSerial != serial) {
            continue;
        }
        if (m_wlSeat.clientForSurface(pt.surface) != client) {
            continue;
        }
        if (pt.view != viewId) {
            continue;
        }
        matchedPt = &pt;
        break;
    }
    if (!matchedPt) {
        return;
    }
    const std::int32_t touchId = matchedPt->id;
    const double startX = matchedPt->globalX;
    const double startY = matchedPt->globalY;
    if (!beginInteractiveResizeInternal(viewId, edges, /*triggerButton=*/0, startX, startY, /*isTouchGrab=*/true,
                                        touchId)) {
        return;
    }
    if (!matchedPt->active || matchedPt->id != touchId) {
        endInteractiveGrab(/*cancelled=*/true, /*restorePointerFocus=*/false);
        return;
    }
    for (ActiveTouchPoint& pt : m_activeTouchPoints) {
        if (!pt.active || &pt == matchedPt || pt.kind != TouchTargetKind::ClientSurface) {
            continue;
        }
        if (m_wlSeat.clientForSurface(pt.surface) == client) {
            pt.kind = TouchTargetKind::None;
            pt.surface = SurfaceId{};
            pt.view = ViewId{};
            pt.downSerial = 0;
        }
    }
    matchedPt->kind = TouchTargetKind::SsdResize;
    matchedPt->view = viewId;
    matchedPt->surface = SurfaceId{};
    matchedPt->downSerial = 0;
    m_wlSeat.sendTouchCancelToClient(client);
}

bool Compositor::beginInteractiveMove(ViewId viewId, std::uint32_t triggerButton)
{
    return beginInteractiveMoveInternal(viewId, triggerButton, m_input.pointerX(), m_input.pointerY(),
                                        /*isTouchGrab=*/false, /*touchId=*/-1);
}

bool Compositor::beginInteractiveMoveInternal(ViewId viewId, std::uint32_t triggerButton, double startX, double startY,
                                              bool isTouchGrab, std::int32_t touchId)
{
    if (m_sessionLocked || !isViewVisibleOnActiveWorkspace(viewId)) {
        return false;
    }
    m_input.cancelPendingModifierTap();
    m_pendingHotCorner = HotCornerSlot::None;
    m_pendingHotCornerOutput = OutputId{};
    m_pendingHotCornerDeadlineNs = 0;
    const bool endedPriorGrab = (m_interactiveGrab.kind != InteractiveGrabKind::None);
    if (endedPriorGrab) {
        endInteractiveGrab(/*cancelled=*/true, /*restorePointerFocus=*/false);
    }
    ViewHot* vh = m_views.hot(viewId);
    if (!vh || !isViewVisibleOnActiveWorkspace(viewId)) {
        if (endedPriorGrab && !m_shuttingDown) {
            if (m_sessionLocked) {
                setCompositorCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
            } else {
                updatePointerAfterGrabOrUnlock(0);
            }
        }
        return false;
    }

    vh->interactiveMoving = true;
    vh->interactiveResizing = false;
    vh->resizeEdges = 0;
    cancelLayoutCrossfade(viewId);
    beginWobblyGrabIfEnabled(viewId, startX, startY);
    beginHeldMove(viewId, startX, startY);

    m_interactiveGrab = InteractiveGrabState{};
    m_interactiveGrab.kind = InteractiveGrabKind::Move;
    m_interactiveGrab.view = viewId;
    m_interactiveGrab.triggerButton = triggerButton;
    m_interactiveGrab.startPointerX = startX;
    m_interactiveGrab.startPointerY = startY;
    m_interactiveGrab.isTouchGrab = isTouchGrab;
    m_interactiveGrab.touchId = touchId;
    m_interactiveGrab.currentTouchX = startX;
    m_interactiveGrab.currentTouchY = startY;
    // An open layout did not move the view yet, and the view moves from where the user sees it.
    m_interactiveGrab.startedInLayout = m_layoutTransactions.entryFor(viewId) != nullptr;
    m_interactiveGrab.startGeometry = m_interactiveGrab.startedInLayout ? vh->geometry : requestedGeometry(viewId);
    m_interactiveGrab.startPlace = ownGeometry(viewId);
    keepGrabTabInsets();
    // A tab in an open layout has the place that the layout gives it.
    (void)takeWaitingPlace(viewId);
    m_interactiveGrab.startTabWidth = vh->tabWidth;
    m_interactiveGrab.startTabHeight = vh->tabHeight;
    m_interactiveGrab.startOutput = vh->output;
    m_interactiveGrab.startedMaximized = isViewMaximized(viewId);
    m_interactiveGrab.startedFullscreen = isViewFullscreen(viewId);

    if (!isTouchGrab) {
        // Revoke client and overlay pointer focus while the compositor owns the interactive grab.
        clearOverlayPointerFocus();
        cancelActivePointerGestures(0);
        m_wlSeat.setPointerFocus(SurfaceId{}, 0.0, 0.0);
        setCompositorCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING);
    }
    raiseView(viewId);
    {
        const bool prevInPointerUpdate = m_inPointerFocusUpdate;
        if (isTouchGrab) {
            m_inPointerFocusUpdate = true;
        }
        focusView(viewId);
        m_inPointerFocusUpdate = prevInPointerUpdate;
    }

    vh = m_views.hot(viewId);
    if (!vh || m_interactiveGrab.kind != InteractiveGrabKind::Move || m_interactiveGrab.view != viewId) {
        return false;
    }
    if (m_placementObserver.onViewMoveResizeStarted) {
        m_interactiveGrab.handledByPlacement = m_placementObserver.onViewMoveResizeStarted(
            m_placementObserver.userData, viewId, /*isResize=*/false, 0, vh->geometry);
    }
    return true;
}

bool Compositor::beginInteractiveResize(ViewId viewId, std::uint32_t edges, std::uint32_t triggerButton)
{
    return beginInteractiveResizeInternal(viewId, edges, triggerButton, m_input.pointerX(), m_input.pointerY(),
                                          /*isTouchGrab=*/false, /*touchId=*/-1);
}

bool Compositor::beginInteractiveResizeInternal(ViewId viewId, std::uint32_t edges, std::uint32_t triggerButton,
                                                double startX, double startY, bool isTouchGrab, std::int32_t touchId)
{
    constexpr std::uint32_t kAllEdges = XDG_TOPLEVEL_RESIZE_EDGE_TOP | XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM
        | XDG_TOPLEVEL_RESIZE_EDGE_LEFT | XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
    constexpr std::uint32_t kVerticalBoth = XDG_TOPLEVEL_RESIZE_EDGE_TOP | XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM;
    constexpr std::uint32_t kHorizontalBoth = XDG_TOPLEVEL_RESIZE_EDGE_LEFT | XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
    if (m_sessionLocked || edges == 0 || (edges & ~kAllEdges) != 0 || (edges & kVerticalBoth) == kVerticalBoth
        || (edges & kHorizontalBoth) == kHorizontalBoth || !isViewVisibleOnActiveWorkspace(viewId)) {
        return false;
    }
    m_input.cancelPendingModifierTap();
    m_pendingHotCorner = HotCornerSlot::None;
    m_pendingHotCornerOutput = OutputId{};
    m_pendingHotCornerDeadlineNs = 0;
    const bool endedPriorGrab = (m_interactiveGrab.kind != InteractiveGrabKind::None);
    if (endedPriorGrab) {
        endInteractiveGrab(/*cancelled=*/true, /*restorePointerFocus=*/false);
    }
    ViewHot* vh = m_views.hot(viewId);
    if (!vh || !isViewVisibleOnActiveWorkspace(viewId)) {
        if (endedPriorGrab && !m_shuttingDown) {
            if (m_sessionLocked) {
                setCompositorCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
            } else {
                updatePointerAfterGrabOrUnlock(0);
            }
        }
        return false;
    }

    vh->interactiveMoving = false;
    vh->interactiveResizing = true;
    vh->resizeEdges = edges;
    cancelLayoutCrossfade(viewId);
    if (XdgToplevelHot* const tl = vh->toplevel.isValid() ? m_xdgToplevels.hot(vh->toplevel) : nullptr) {
        tl->resizing = true;
    }

    m_interactiveGrab = InteractiveGrabState{};
    m_interactiveGrab.kind = InteractiveGrabKind::Resize;
    m_interactiveGrab.view = viewId;
    m_interactiveGrab.edges = edges;
    m_interactiveGrab.triggerButton = triggerButton;
    m_interactiveGrab.startPointerX = startX;
    m_interactiveGrab.startPointerY = startY;
    m_interactiveGrab.isTouchGrab = isTouchGrab;
    m_interactiveGrab.touchId = touchId;
    m_interactiveGrab.currentTouchX = startX;
    m_interactiveGrab.currentTouchY = startY;
    // The end of the resize replaces the target of an open layout, so the resize starts from it.
    const LayoutTransactionEntry* const layout = m_layoutTransactions.entryFor(viewId);
    m_interactiveGrab.startGeometry = layout ? layout->targetGeometry : requestedGeometry(viewId);
    m_interactiveGrab.startOutput = layout && layout->output.isValid() ? layout->output : vh->output;
    m_interactiveGrab.startPlace = ownGeometry(viewId);
    keepGrabTabInsets();
    // A tab in an open layout has the place that the layout gives it.
    (void)takeWaitingPlace(viewId);
    m_interactiveGrab.startTabWidth = vh->tabWidth;
    m_interactiveGrab.startTabHeight = vh->tabHeight;
    m_interactiveGrab.startedMaximized = isViewMaximized(viewId);
    m_interactiveGrab.startedFullscreen = isViewFullscreen(viewId);
    m_interactiveGrab.lastRequestedGeometry = m_interactiveGrab.startGeometry;

    if (!isTouchGrab) {
        // Revoke client and overlay pointer focus while the compositor owns the interactive grab.
        clearOverlayPointerFocus();
        cancelActivePointerGestures(0);
        m_wlSeat.setPointerFocus(SurfaceId{}, 0.0, 0.0);
        setCompositorCursorShape(cursorShapeForResizeEdges(edges));
    }
    raiseView(viewId);
    {
        const bool prevInPointerUpdate = m_inPointerFocusUpdate;
        if (isTouchGrab) {
            m_inPointerFocusUpdate = true;
        }
        focusView(viewId);
        m_inPointerFocusUpdate = prevInPointerUpdate;
    }

    vh = m_views.hot(viewId);
    if (!vh || m_interactiveGrab.kind != InteractiveGrabKind::Resize || m_interactiveGrab.view != viewId) {
        return false;
    }
    if (m_placementObserver.onViewMoveResizeStarted) {
        m_interactiveGrab.handledByPlacement = m_placementObserver.onViewMoveResizeStarted(
            m_placementObserver.userData, viewId, /*isResize=*/true, edges, vh->geometry);
    }
    return true;
}

RectI Compositor::computeInteractiveResizeRect(ViewId viewId, const ViewHot& vh, const RectI& startGeom,
                                               std::uint32_t edges, std::int32_t dxTotal,
                                               std::int32_t dyTotal) const noexcept
{
    std::int64_t left = startGeom.x;
    std::int64_t top = startGeom.y;
    std::int64_t right = startGeom.right64();
    std::int64_t bottom = startGeom.bottom64();

    // The client's own minimum, with a 1 px floor for a client that sets none. The resize
    // never invents a minimum the client did not ask for.
    const ViewSizeHints hints = effectiveViewSizeHints(viewId);
    std::int64_t minW = std::max<std::int64_t>(1, hints.minWidth);
    std::int64_t minH = std::max<std::int64_t>(1, hints.minHeight);
    const std::int64_t maxW = hints.maxWidth;
    const std::int64_t maxH = hints.maxHeight;
    if (maxW > 0) {
        minW = std::max<std::int64_t>(1, std::min(minW, maxW));
    }
    if (maxH > 0) {
        minH = std::max<std::int64_t>(1, std::min(minH, maxH));
    }

    if ((edges & XDG_TOPLEVEL_RESIZE_EDGE_LEFT) != 0) {
        left += dxTotal;
        if (const OutputHot* const oh = m_outputs.hot(vh.output);
            oh && oh->exclusiveInsets.left > 0 && !hasAdjacentOutput(vh.output, XDG_TOPLEVEL_RESIZE_EDGE_LEFT)) {
            const RectI area = oh->workArea();
            if (!area.isEmpty()) {
                const ExclusiveInsets insets = viewDecorationInsets(viewId);
                const std::int64_t minLeft = static_cast<std::int64_t>(area.x) + static_cast<std::int64_t>(insets.left);
                if (left < minLeft) {
                    left = minLeft;
                }
            }
        }
        if (right - left < minW) {
            left = right - minW;
        }
        if (maxW > 0 && right - left > maxW) {
            left = right - maxW;
        }
    } else if ((edges & XDG_TOPLEVEL_RESIZE_EDGE_RIGHT) != 0) {
        right += dxTotal;
        if (const OutputHot* const oh = m_outputs.hot(vh.output);
            oh && oh->exclusiveInsets.right > 0 && !hasAdjacentOutput(vh.output, XDG_TOPLEVEL_RESIZE_EDGE_RIGHT)) {
            const RectI area = oh->workArea();
            if (!area.isEmpty()) {
                const ExclusiveInsets insets = viewDecorationInsets(viewId);
                const std::int64_t maxRight = area.right64() - static_cast<std::int64_t>(insets.right);
                if (right > maxRight) {
                    right = maxRight;
                }
            }
        }
        if (right - left < minW) {
            right = left + minW;
        }
        if (maxW > 0 && right - left > maxW) {
            right = left + maxW;
        }
    }

    if ((edges & XDG_TOPLEVEL_RESIZE_EDGE_TOP) != 0) {
        top += dyTotal;
        if (const OutputHot* const oh = m_outputs.hot(vh.output); oh && !hasOutputAbove(vh.output)) {
            const RectI area = oh->workArea();
            if (!area.isEmpty()) {
                const ExclusiveInsets insets = viewDecorationInsets(viewId);
                const std::int64_t minTop = static_cast<std::int64_t>(area.y) + static_cast<std::int64_t>(insets.top);
                if (top < minTop) {
                    top = minTop;
                }
            }
        }
        if (bottom - top < minH) {
            top = bottom - minH;
        }
        if (maxH > 0 && bottom - top > maxH) {
            top = bottom - maxH;
        }
    } else if ((edges & XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM) != 0) {
        bottom += dyTotal;
        if (const OutputHot* const oh = m_outputs.hot(vh.output);
            oh && oh->exclusiveInsets.bottom > 0 && !hasAdjacentOutput(vh.output, XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM)) {
            const RectI area = oh->workArea();
            if (!area.isEmpty()) {
                const ExclusiveInsets insets = viewDecorationInsets(viewId);
                const std::int64_t maxBottom = area.bottom64() - static_cast<std::int64_t>(insets.bottom);
                if (bottom > maxBottom) {
                    bottom = maxBottom;
                }
            }
        }
        if (bottom - top < minH) {
            bottom = top + minH;
        }
        if (maxH > 0 && bottom - top > maxH) {
            bottom = top + maxH;
        }
    }

    const std::int64_t clampedW = std::max<std::int64_t>(minW, right - left);
    const std::int64_t clampedH = std::max<std::int64_t>(minH, bottom - top);
    return RectI::fromEdges(left, top, left + clampedW, top + clampedH);
}

void Compositor::updateInteractiveGrabMotion(double globalX, double globalY)
{
    if (m_interactiveGrab.kind == InteractiveGrabKind::None) {
        return;
    }
    if (m_interactiveGrab.isTouchGrab) {
        m_interactiveGrab.currentTouchX = globalX;
        m_interactiveGrab.currentTouchY = globalY;
    }
    if (m_interactiveGrab.kind == InteractiveGrabKind::PortalMove
        || m_interactiveGrab.kind == InteractiveGrabKind::PortalResize) {
        if (!findPortalMirror(m_interactiveGrab.portalId)) {
            endInteractiveGrab(/*cancelled=*/true);
            return;
        }
        const std::int32_t dx = static_cast<std::int32_t>(std::lround(globalX - m_interactiveGrab.startPointerX));
        const std::int32_t dy = static_cast<std::int32_t>(std::lround(globalY - m_interactiveGrab.startPointerY));
        if (m_interactiveGrab.kind == InteractiveGrabKind::PortalMove) {
            if (!m_interactiveGrab.portalDragged && std::hypot(dx, dy) >= 6.0) {
                m_interactiveGrab.portalDragged = true;
            }
            if (m_interactiveGrab.portalDragged) {
                const RectI nextGeom{m_interactiveGrab.startGeometry.x + dx, m_interactiveGrab.startGeometry.y + dy,
                                     m_interactiveGrab.startGeometry.width, m_interactiveGrab.startGeometry.height};
                (void)setPortalMirrorGeometry(m_interactiveGrab.portalId, nextGeom);
            }
        } else {
            m_interactiveGrab.portalDragged = true;
            const std::int32_t nextW = std::clamp(m_interactiveGrab.startGeometry.width + dx, PortalMirror::kMinWidth,
                                                  PortalMirror::kMaxWidth);
            const std::int32_t nextH = std::clamp(m_interactiveGrab.startGeometry.height + dy, PortalMirror::kMinHeight,
                                                  PortalMirror::kMaxHeight);
            const RectI nextGeom{m_interactiveGrab.startGeometry.x, m_interactiveGrab.startGeometry.y, nextW, nextH};
            (void)setPortalMirrorGeometry(m_interactiveGrab.portalId, nextGeom);
        }
        return;
    }

    ViewHot* const vh = m_views.hot(m_interactiveGrab.view);
    if (!vh || !vh->mapped) {
        endInteractiveGrab(/*cancelled=*/true);
        return;
    }

    const std::int32_t dxTotal = static_cast<std::int32_t>(std::lround(globalX - m_interactiveGrab.startPointerX));
    const std::int32_t dyTotal = static_cast<std::int32_t>(std::lround(globalY - m_interactiveGrab.startPointerY));

    if (m_interactiveGrab.kind == InteractiveGrabKind::TabTearOff) {
        const double dist =
            std::hypot(globalX - m_interactiveGrab.startPointerX, globalY - m_interactiveGrab.startPointerY);
        if (dist >= kTabTearOffThresholdPx) {
            const ViewId tearView = m_interactiveGrab.view;
            const std::uint32_t triggerBtn = m_interactiveGrab.triggerButton;
            RectI origGeom = m_interactiveGrab.startGeometry;
            m_interactiveGrab = InteractiveGrabState{};
            bool transitioned = false;
            if (removeViewFromTabGroup(tearView)) {
                forgetOutputOfView(tearView);
                // The tab has the room of the indicator again.
                if (const ViewHot* const removed = m_views.hot(tearView)) {
                    const RectI own =
                        isViewMaximized(tearView) || isViewFullscreen(tearView) ? RectI{} : ownGeometry(tearView);
                    origGeom = own.isEmpty() ? removed->geometry : own;
                }
                if (!origGeom.isEmpty()) {
                    const ViewHot* const tvh = m_views.hot(tearView);
                    const std::int32_t tbH = (tvh && m_decorationStyle.enabled && tvh->serverDecorations
                                              && !tvh->noBorder && !isViewFullscreen(tearView))
                        ? m_decorationStyle.resolvedTitleBarHeight()
                        : 0;
                    const std::int32_t nextX = static_cast<std::int32_t>(std::lround(globalX)) - origGeom.width / 2;
                    const std::int32_t nextY = static_cast<std::int32_t>(std::lround(globalY)) + tbH / 2;
                    (void)setViewGeometry(tearView, RectI{nextX, nextY, origGeom.width, origGeom.height},
                                          /*interactive=*/false, /*forceConfigure=*/false, /*skipAnimation=*/true);
                }
                transitioned = beginInteractiveMove(tearView, triggerBtn);
                // The user already dragged the tab to this place.
                m_interactiveGrab.moved = transitioned;
            }
            if (!transitioned) {
                if (triggerBtn != 0 && m_ssdConsumedButtonCount < m_ssdConsumedButtons.size()) {
                    m_ssdConsumedButtons[m_ssdConsumedButtonCount++] = triggerBtn;
                }
                if (!m_shuttingDown) {
                    if (m_sessionLocked) {
                        setCompositorCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
                    } else {
                        updatePointerAfterGrabOrUnlock(0);
                    }
                }
            }
        }
        return;
    }

    if (m_interactiveGrab.kind == InteractiveGrabKind::Move) {
        if (!m_interactiveGrab.moved && dxTotal == 0 && dyTotal == 0) {
            // A click can have a motion of less than a pixel. The snap to an edge must not move the view then.
            return;
        }
        std::int32_t targetX = m_interactiveGrab.startGeometry.x + dxTotal;
        std::int32_t targetY = m_interactiveGrab.startGeometry.y + dyTotal;
        const std::int32_t snapPx = std::clamp<std::int32_t>(m_windowBehavior.snapResistancePx, 0, 64);
        // The top of the work area can hold the view while the user drags the pointer far away.
        m_interactiveGrab.moved = m_interactiveGrab.moved || std::abs(dxTotal) > snapPx || std::abs(dyTotal) > snapPx;
        if (snapPx > 0) {
            const ExclusiveInsets ins = viewDecorationInsets(m_interactiveGrab.view);
            const std::int32_t frameL = targetX - ins.left;
            const std::int32_t frameT = targetY - ins.top;
            const std::int32_t frameW = vh->geometry.width + ins.left + ins.right;
            const std::int32_t frameH = (vh->shaded ? 0 : vh->geometry.height) + ins.top + ins.bottom;
            std::int32_t bestDx = snapPx + 1;
            std::int32_t bestDy = snapPx + 1;
            auto considerX = [&](std::int32_t candidateFrameL) {
                const std::int32_t d = candidateFrameL - frameL;
                if (std::abs(d) <= snapPx && std::abs(d) < std::abs(bestDx)) {
                    bestDx = d;
                }
            };
            auto considerY = [&](std::int32_t candidateFrameT) {
                const std::int32_t d = candidateFrameT - frameT;
                if (std::abs(d) <= snapPx && std::abs(d) < std::abs(bestDy)) {
                    bestDy = d;
                }
            };
            // Snap against output usable areas.
            for (const OutputId oid : m_outputs.ids()) {
                const OutputHot* const oh = m_outputs.hot(oid);
                if (!oh || !oh->enabled) {
                    continue;
                }
                const RectI area = oh->workArea();
                if (area.isEmpty()) {
                    continue;
                }
                if (frameT < area.bottom() + snapPx && frameT + frameH > area.y - snapPx) {
                    considerX(area.x);
                    considerX(area.right() - frameW);
                }
                if (frameL < area.right() + snapPx && frameL + frameW > area.x - snapPx) {
                    considerY(area.y);
                    considerY(area.bottom() - frameH);
                }
            }
            // Snap against visible sibling window edges.
            for (const ViewId otherId : m_stackingOrder) {
                if (otherId == m_interactiveGrab.view || !isViewVisibleOnActiveWorkspace(otherId)) {
                    continue;
                }
                const RectI ob = viewFrameGeometry(otherId);
                if (ob.isEmpty()) {
                    continue;
                }
                if (frameT < ob.bottom() + snapPx && frameT + frameH > ob.y - snapPx) {
                    considerX(ob.right());
                    considerX(ob.x - frameW);
                }
                if (frameL < ob.right() + snapPx && frameL + frameW > ob.x - snapPx) {
                    considerY(ob.bottom());
                    considerY(ob.y - frameH);
                }
            }
            if (std::abs(bestDx) <= snapPx) {
                targetX += bestDx;
            }
            if (std::abs(bestDy) <= snapPx) {
                targetY += bestDy;
            }
        }
        {
            OutputId clampOut = vh->output;
            const std::int32_t ptrX = static_cast<std::int32_t>(std::lround(globalX));
            const std::int32_t ptrY = static_cast<std::int32_t>(std::lround(globalY));
            for (const OutputId oid : m_outputs.ids()) {
                if (const OutputHot* const candOh = m_outputs.hot(oid);
                    candOh && candOh->enabled && candOh->logicalGeometry.contains(ptrX, ptrY)) {
                    clampOut = oid;
                    break;
                }
            }
            if (const OutputHot* const oh = m_outputs.hot(clampOut); oh && !hasOutputAbove(clampOut)) {
                const RectI area = oh->workArea();
                if (!area.isEmpty()) {
                    const ExclusiveInsets ins = viewDecorationInsets(m_interactiveGrab.view);
                    const std::int32_t minY = area.y + ins.top;
                    if (targetY < minY) {
                        targetY = minY;
                    }
                }
            }
        }
        const RectI moved{targetX, targetY, vh->geometry.width, vh->geometry.height};
        if (moved != vh->geometry) {
            // The edge of a screen or of another window can hold the view while the pointer moves some pixels.
            m_interactiveGrab.moved = true;
            const RectI oldGeom = vh->geometry;
            // The client can still draw its old size. The move keeps the size that it was asked for.
            const RectI requested = requestedGeometry(m_interactiveGrab.view);
            vh->geometry = moved;
            vh->pendingGeometry = RectI{moved.x, moved.y, requested.width, requested.height};
            if (vh->tabGroup.isValid()) {
                if (TabGroupHot* const tgh = m_tabGroups.hot(vh->tabGroup);
                    tgh && tgh->activeView == m_interactiveGrab.view) {
                    tgh->geometry = moved;
                }
            }
            m_scene.setPosition(vh->viewRootNode, moved.x, moved.y);
            if (activeHeldMoveForView(m_interactiveGrab.view)) {
                updateHeldMove(m_interactiveGrab.view, moved, globalX, globalY);
            } else {
                updateWobblyTargetIfActive(m_interactiveGrab.view);
            }
            if (!oldGeom.isEmpty()) {
                damageGlobalRect(viewDamageBounds(m_interactiveGrab.view, oldGeom));
            }
            damageGlobalRect(viewDamageBounds(m_interactiveGrab.view, moved));
            syncViewDecorations(m_interactiveGrab.view);
            if (vh->surface.isValid()) {
                syncSurfaceTreeMoved(vh->surface);
                if (const OutputId frameOutput = outputForFrame(vh->geometry); frameOutput.isValid()) {
                    vh->output = frameOutput;
                }
            }
            if (m_placementObserver.onViewGeometryChanged) {
                m_placementObserver.onViewGeometryChanged(m_placementObserver.userData, m_interactiveGrab.view, moved);
            }
            if (m_interactiveGrab.kind != InteractiveGrabKind::Move) {
                return;
            }
        }
        const double dragDist =
            std::hypot(globalX - m_interactiveGrab.startPointerX, globalY - m_interactiveGrab.startPointerY);
        const ViewId nextDropTarget = (dragDist >= kTabDropMoveThresholdPx)
            ? findTabDropTarget(m_interactiveGrab.view, globalX, globalY)
            : ViewId{};
        if (nextDropTarget != m_interactiveGrab.tabDropTarget) {
            if (m_interactiveGrab.tabDropTarget.isValid()) {
                const RectI prevTargetBounds = viewFrameGeometry(m_interactiveGrab.tabDropTarget);
                if (!prevTargetBounds.isEmpty()) {
                    damageGlobalRect(prevTargetBounds);
                }
            }
            m_interactiveGrab.tabDropTarget = nextDropTarget;
            if (nextDropTarget.isValid()) {
                const RectI nextTargetBounds = viewFrameGeometry(nextDropTarget);
                if (!nextTargetBounds.isEmpty()) {
                    damageGlobalRect(nextTargetBounds);
                }
            }
        }
        if (m_placementObserver.onViewMoveResizeUpdated) {
            m_placementObserver.onViewMoveResizeUpdated(m_placementObserver.userData, m_interactiveGrab.view,
                                                        /*isResize=*/false, 0, globalX, globalY, dxTotal, dyTotal);
        }
        return;
    }

    if (m_interactiveGrab.kind == InteractiveGrabKind::Resize) {
        if (m_interactiveGrab.handledByPlacement) {
            if (m_placementObserver.onViewMoveResizeUpdated) {
                m_placementObserver.onViewMoveResizeUpdated(m_placementObserver.userData, m_interactiveGrab.view,
                                                            /*isResize=*/true, m_interactiveGrab.edges, globalX,
                                                            globalY, dxTotal, dyTotal);
            }
        } else {
            if (m_interactiveGrab.clientChooses && !isViewMaximized(m_interactiveGrab.view)
                && !isViewFullscreen(m_interactiveGrab.view)) {
                // The state ended and the client chooses its size. The resize waits, and goes on from that size.
                if (!vh->waitsForClientSize()) {
                    restartResizeGrab(m_interactiveGrab.view);
                }
                return;
            }
            const RectI nextRect =
                computeInteractiveResizeRect(m_interactiveGrab.view, *vh, m_interactiveGrab.startGeometry,
                                             m_interactiveGrab.edges, dxTotal, dyTotal);
            if (nextRect != m_interactiveGrab.lastRequestedGeometry) {
                m_interactiveGrab.lastRequestedGeometry = nextRect;
                const bool resizeTxInFlight = m_layoutTransactions.isActive(m_interactiveGrab.inFlightResizeTxId);
                const bool sameFramePaced =
                    m_presentedFrameSequence > 0 && m_interactiveGrab.lastResizeTxFrame == m_presentedFrameSequence;
                if (resizeTxInFlight || sameFramePaced) {
                    m_interactiveGrab.pendingResizeGeometry = nextRect;
                    m_interactiveGrab.hasPendingResizeGeometry = true;
                } else {
                    dispatchInteractiveResizeGeometry(nextRect);
                }
            }
            if (m_placementObserver.onViewMoveResizeUpdated) {
                m_placementObserver.onViewMoveResizeUpdated(m_placementObserver.userData, m_interactiveGrab.view,
                                                            /*isResize=*/true, m_interactiveGrab.edges, globalX,
                                                            globalY, dxTotal, dyTotal);
            }
        }
    }
}

void Compositor::finishResizeEarly()
{
    const std::uint32_t button = m_interactiveGrab.triggerButton;
    endInteractiveGrab(/*cancelled=*/false);
    if (button != 0) {
        consumeButtonRelease(button);
        return;
    }
    // An X11 window asks for the resize and names no button, so each button that is down can be the one.
    for (const std::uint32_t pressed : m_input.pressedButtons()) {
        consumeButtonRelease(pressed);
    }
}

void Compositor::endFreeResizeBeforeTab(ViewId next)
{
    const InteractiveGrabState& grab = m_interactiveGrab;
    if (grab.kind != InteractiveGrabKind::Resize || grab.handledByPlacement || grab.view == next) {
        return;
    }
    const ViewHot* const resized = m_views.hot(grab.view);
    const ViewHot* const shown = m_views.hot(next);
    if (resized && shown && resized->tabGroup.isValid() && resized->tabGroup == shown->tabGroup) {
        finishResizeEarly();
    }
}

void Compositor::dropPendingResize(ViewId viewId) noexcept
{
    if (m_interactiveGrab.kind == InteractiveGrabKind::Resize && m_interactiveGrab.view == viewId) {
        m_interactiveGrab.hasPendingResizeGeometry = false;
    }
}

void Compositor::shiftGrabStart(ViewId viewId, const RectI& from, const RectI& to) noexcept
{
    InteractiveGrabState& grab = m_interactiveGrab;
    if (grab.view != viewId || (grab.kind != InteractiveGrabKind::Move && grab.kind != InteractiveGrabKind::Resize)) {
        return;
    }
    const std::int32_t oldLeft = grab.startTabLeft;
    const std::int32_t oldTop = grab.startTabTop;
    keepGrabTabInsets();
    // A client can have drawn another size at the start than the one asked for. The start then follows the place.
    const auto followPlace = [&grab](RectI& start) {
        if (start.isEmpty()) {
            return;
        }
        if (grab.startTabWidth.place > 0) {
            start.width = std::max<std::int32_t>(1, grab.startTabWidth.place - grab.startTabLeft);
        }
        if (grab.startTabHeight.place > 0) {
            start.height = std::max<std::int32_t>(1, grab.startTabHeight.place - grab.startTabTop);
        }
    };
    if (isViewMaximized(viewId) || isViewFullscreen(viewId)) {
        // The area of the state does not move. Only what the indicator takes from it changed.
        const std::int32_t dx = grab.startTabLeft - oldLeft;
        const std::int32_t dy = grab.startTabTop - oldTop;
        const auto shift = [dx, dy](RectI& rect) {
            if (!rect.isEmpty()) {
                rect = RectI{rect.x + dx, rect.y + dy, std::max<std::int32_t>(1, rect.width - dx),
                             std::max<std::int32_t>(1, rect.height - dy)};
            }
        };
        shift(grab.layoutArea);
        shift(grab.startPlace);
        followPlace(grab.startPlace);
        if (!grab.startedFullscreen || grab.restarted) {
            // The end of the resize stores the last request as the place. A side that the user did not change can have
            // the limits of the client, so it takes that side of the place.
            const RectI start = grab.startGeometry;
            shift(grab.startGeometry);
            for (RectI* const rect : {&grab.lastRequestedGeometry, &grab.pendingResizeGeometry}) {
                // After a restart the start place is older than the start of the resize.
                const bool hasPlace = !rect->isEmpty() && !grab.startPlace.isEmpty() && !grab.restarted;
                const bool keepsWidth = hasPlace && rect->width == start.width;
                const bool keepsHeight = hasPlace && rect->height == start.height;
                shift(*rect);
                if (keepsWidth) {
                    rect->width = grab.startPlace.width;
                }
                if (keepsHeight) {
                    rect->height = grab.startPlace.height;
                }
            }
        }
        return;
    }
    if (from.isEmpty() || to.isEmpty()) {
        return;
    }
    // The size that the window had and the one that it gets, so a second call for the same change shifts nothing.
    const RectI had = limitTabContent(viewId, from);
    const RectI gets = limitTabContent(viewId, to);
    for (RectI* const rect :
         {&grab.startGeometry, &grab.startPlace, &grab.lastRequestedGeometry, &grab.pendingResizeGeometry}) {
        if (!rect->isEmpty()) {
            *rect = RectI{rect->x + gets.x - had.x, rect->y + gets.y - had.y,
                          std::max<std::int32_t>(1, rect->width + gets.width - had.width),
                          std::max<std::int32_t>(1, rect->height + gets.height - had.height)};
        }
    }
    followPlace(grab.startPlace);
    if (!grab.startedMaximized && !grab.startedFullscreen && !grab.restarted) {
        followPlace(grab.startGeometry);
        grab.startGeometry = limitTabContent(viewId, grab.startGeometry);
    }
    // The start place is a place, and it gets the limits when the window goes back to it.
    grab.lastRequestedGeometry = limitTabContent(viewId, grab.lastRequestedGeometry);
    grab.pendingResizeGeometry = limitTabContent(viewId, grab.pendingResizeGeometry);
}

void Compositor::keepGrabTabInsets() noexcept
{
    const ViewHot* const vh = m_views.hot(m_interactiveGrab.view);
    const std::int32_t inset = vh ? tabIndicatorInset(*vh) : 0;
    const bool left = m_tabIndicatorConfig.edge == TabIndicatorEdge::Left;
    m_interactiveGrab.startTabLeft = left ? inset : 0;
    m_interactiveGrab.startTabTop = left ? 0 : inset;
}

void Compositor::restartResizeGrab(ViewId viewId)
{
    InteractiveGrabState& grab = m_interactiveGrab;
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || grab.kind != InteractiveGrabKind::Resize || grab.view != viewId || grab.handledByPlacement
        || isViewMaximized(viewId) || isViewFullscreen(viewId)) {
        return;
    }
    if (hasTiledPlace(viewId)) {
        grab.takesTile = true;
        finishResizeEarly();
        return;
    }
    grab.restarted = true;
    grab.clientChooses = vh->waitsForClientSize();
    grab.startPointerX = grab.isTouchGrab ? grab.currentTouchX : m_input.pointerX();
    grab.startPointerY = grab.isTouchGrab ? grab.currentTouchY : m_input.pointerY();
    grab.startGeometry = vh->geometry;
    grab.lastRequestedGeometry = vh->geometry;
    grab.hasPendingResizeGeometry = false;
}

RectI Compositor::settleGrabGeometry(const InteractiveGrabState& grab, bool cancelled) noexcept
{
    ViewHot* const vh = m_views.hot(grab.view);
    if (!vh) {
        return {};
    }
    if (cancelled && vh->tabGroup.isValid()) {
        // A move asks the client for nothing. While its place stays, an answer during the move counts.
        const auto restore = [resizes = grab.kind == InteractiveGrabKind::Resize](TabSize& tab, const TabSize& start) {
            if (start.place > 0 && (resizes || tab.place != start.place)) {
                tab = start;
            }
        };
        restore(vh->tabWidth, grab.startTabWidth);
        restore(vh->tabHeight, grab.startTabHeight);
    }
    const bool fullscreen = isViewFullscreen(grab.view);
    const bool maximized = isViewMaximized(grab.view);
    const bool startedInState = grab.startedMaximized || grab.startedFullscreen;
    const bool resizes = grab.kind == InteractiveGrabKind::Resize;
    // The layout of a resize is the resize itself.
    const LayoutTransactionEntry* const waiting =
        cancelled && !resizes ? m_layoutTransactions.entryFor(grab.view) : nullptr;
    if (waiting && vh->isXwayland) {
        // An X11 window gets no other configure when the layout completes, so it must not get the old size here.
        const RectI target = waiting->targetGeometry;
        storePlace(grab.view, grab.startPlace);
        const OutputId ofTile = tileOutput(grab.view, waiting->output);
        if (const OutputId output = ofTile.isValid() ? ofTile : outputForFrame(target);
            output.isValid() && output != vh->output) {
            (void)moveStateToOutput(grab.view, vh->output, output);
        }
        storePlace(grab.view, takeWaitingPlace(grab.view));
        return target;
    }
    if (!fullscreen && !maximized) {
        // The start geometry is the area of a state that ended during the grab, or the place before a layout that
        // ended since.
        const bool layoutEnded = grab.gotLayout || (grab.startedInLayout && !m_layoutTransactions.entryFor(grab.view));
        const bool takesPlace = !grab.startPlace.isEmpty() && (startedInState || grab.restarted || layoutEnded);
        return !cancelled && resizes ? grab.lastRequestedGeometry
            : !cancelled             ? vh->geometry
            : takesPlace             ? takeTabPlace(grab.view, grab.startPlace)
                                     : grab.startGeometry;
    }
    if (cancelled) {
        storePlace(grab.view, grab.startPlace);
        if (!grab.restarted && fullscreen == grab.startedFullscreen && maximized == grab.startedMaximized) {
            // A strip can give a maximized view its column, so this is not always the area of the state.
            if (const RectI& area = grab.gotLayout ? grab.layoutArea : grab.startGeometry; !area.isEmpty()) {
                return area;
            }
        }
    } else if (resizes) {
        const bool userChoseNoSize = grab.clientChooses && grab.lastRequestedGeometry == grab.startGeometry;
        if ((!startedInState || grab.restarted) && !userChoseNoSize) {
            // The state began during the grab. The view goes back to the size that the user chose.
            RectI place = grab.lastRequestedGeometry;
            if (!grab.restarted && !grab.startPlace.isEmpty()) {
                // A side that the user does not drag has the limits of the client in the request, and not in the place.
                constexpr std::uint32_t horizontal = XDG_TOPLEVEL_RESIZE_EDGE_LEFT | XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
                constexpr std::uint32_t vertical = XDG_TOPLEVEL_RESIZE_EDGE_TOP | XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM;
                if ((grab.edges & horizontal) == 0) {
                    place.width = grab.startPlace.width;
                }
                if ((grab.edges & vertical) == 0) {
                    place.height = grab.startPlace.height;
                }
            }
            storePlace(grab.view, place);
        }
    } else if (vh->output != grab.startOutput) {
        // The view leaves the state on the output where the user dropped it.
        (void)moveStateToOutput(grab.view, grab.startOutput, vh->output);
    }
    // A cancelled move can have taken the view to another output.
    const OutputHot* const start = cancelled ? m_outputs.hot(grab.startOutput) : nullptr;
    const OutputHot* const output = start && start->enabled ? start : m_outputs.hot(vh->output);
    const RectI area = !output ? RectI{}
        : fullscreen           ? output->logicalGeometry
                               : frameToContentGeometry(grab.view, output->workArea());
    return area.isEmpty() ? grab.startGeometry : area;
}

void Compositor::endInteractiveGrab(bool cancelled, bool restorePointerFocus, std::uint32_t eventTimeMs)
{
    if (m_interactiveGrab.kind == InteractiveGrabKind::None) {
        return;
    }
    const InteractiveGrabState grab = m_interactiveGrab;
    m_interactiveGrab = InteractiveGrabState{};

    if (grab.kind == InteractiveGrabKind::PortalMove || grab.kind == InteractiveGrabKind::PortalResize) {
        if (cancelled) {
            (void)setPortalMirrorGeometry(grab.portalId, grab.startGeometry);
        } else if (grab.kind == InteractiveGrabKind::PortalMove && !grab.portalDragged && grab.view.isValid()
                   && m_views.alive(grab.view)) {
            // Plain click on a PiP corner portal jumps directly to the mirrored source view.
            const ViewHot* vh = m_views.hot(grab.view);
            if (vh && vh->mapped) {
                if (vh->minimized) {
                    (void)setViewMinimized(grab.view, false);
                    vh = m_views.hot(grab.view);
                }
                if (vh && vh->tabGroup.isValid()) {
                    if (const TabGroupHot* const tgh = m_tabGroups.hot(vh->tabGroup);
                        tgh && tgh->activeView != grab.view) {
                        (void)activateTabInGroup(vh->tabGroup, grab.view);
                        vh = m_views.hot(grab.view);
                    }
                }
                if (vh && !isViewVisibleOnActiveWorkspace(grab.view) && vh->workspace.isValid()) {
                    (void)activateWorkspace(vh->workspace, vh->output);
                }
                if (isViewVisibleOnActiveWorkspace(grab.view)) {
                    raiseView(grab.view);
                    focusView(grab.view);
                }
            }
        }
        if (!m_shuttingDown) {
            if (m_sessionLocked) {
                setCompositorCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
            } else if (restorePointerFocus) {
                updatePointerAfterGrabOrUnlock(0);
            }
        }
        return;
    }

    if (grab.kind == InteractiveGrabKind::TabTearOff) {
        if (!m_shuttingDown) {
            if (m_sessionLocked) {
                setCompositorCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
            } else if (restorePointerFocus) {
                updatePointerAfterGrabOrUnlock(0);
            }
        }
        return;
    }

    if (grab.tabDropTarget.isValid()) {
        const RectI targetBounds = viewFrameGeometry(grab.tabDropTarget);
        if (!targetBounds.isEmpty()) {
            damageGlobalRect(targetBounds);
        }
    }

    const bool isResize = (grab.kind == InteractiveGrabKind::Resize);
    // A move can end at the point where it began.
    const double endX = grab.isTouchGrab ? grab.currentTouchX : m_input.pointerX();
    const double endY = grab.isTouchGrab ? grab.currentTouchY : m_input.pointerY();
    const bool pointerMoved = isResize
        ? std::lround(endX - grab.startPointerX) != 0 || std::lround(endY - grab.startPointerY) != 0
        : grab.moved;
    const ViewHot* const grabbed = m_views.hot(grab.view);
    const OutputHot* const grabOutput = grabbed ? m_outputs.hot(grabbed->output) : nullptr;
    // An output that goes off during the grab shows no place that the user can choose.
    if (!cancelled && (pointerMoved || grab.restarted) && !(grabOutput && !grabOutput->enabled)) {
        // The user chose this place. A click on the title bar is a move without motion, and it chooses nothing.
        forgetOutputOfView(grab.view);
    }
    if (!isResize && activeHeldMoveForView(grab.view)) {
        endHeldMove(grab.view);
    } else {
        endWobblyGrabIfActive(grab.view);
    }
    if (ViewHot* const vh = m_views.hot(grab.view)) {
        vh->interactiveMoving = false;
        vh->interactiveResizing = false;
        vh->resizeEdges = 0;
        if (isResize) {
            XdgToplevelHot* const resizedTl = vh->toplevel.isValid() ? m_xdgToplevels.hot(vh->toplevel) : nullptr;
            // A new state can have begun after the client got the choice.
            const bool keepsClientSize =
                grab.clientChooses && !isViewMaximized(grab.view) && !isViewFullscreen(grab.view);
            if (grab.takesTile || keepsClientSize) {
                if (resizedTl) {
                    resizedTl->resizing = false;
                }
                if (keepsClientSize && vh->waitsForClientSize()) {
                    m_layoutTransactions.removeView(*this, grab.view);
                    letClientChooseSize(*vh);
                } else if (resizedTl) {
                    (void)m_xdgShell.sendToplevelStateConfigure(vh->toplevel);
                }
            } else if (!grab.handledByPlacement) {
                // The place of the start belongs to its output. The area of a state is that of the output that the view
                // is on. All other places belong to the output that the tile has now.
                const bool isInState = isViewMaximized(grab.view) || isViewFullscreen(grab.view);
                const OutputId home = cancelled ? tileOutput(grab.view, grab.startOutput)
                    : isInState                 ? OutputId{}
                                                : ownTileOutput(grab.view);
                const RectI finalRect = settleGrabGeometry(grab, cancelled);
                // The view takes finalRect at once, so the cancel sends it nothing first.
                m_layoutTransactions.cancelView(*this, grab.view);
                (void)setViewGeometry(grab.view, finalRect, /*interactive=*/false, /*forceConfigure=*/true,
                                      /*skipAnimation=*/false, home);
                // The cancel cropped the view at its old geometry. The client can have drawn
                // finalRect already, and then no commit follows to end the crop. Observers of
                // the geometry can change the view slots, so the view is read again.
                if (ViewHot* const resized = m_views.hot(grab.view)) {
                    endCropIfContentFits(*resized);
                }
            } else if (XdgToplevelHot* const tl = vh->toplevel.isValid() ? m_xdgToplevels.hot(vh->toplevel) : nullptr) {
                tl->resizing = false;
            }
        } else if (!grab.handledByPlacement
                   && (cancelled
                       || (!hasTiledPlace(grab.view) && (isViewMaximized(grab.view) || isViewFullscreen(grab.view))))) {
            // A move takes a maximized or fullscreen view to an output, where it has the area of its state.
            RectI finalRect = settleGrabGeometry(grab, cancelled);
            if (cancelled && !vh->isXwayland && m_layoutTransactions.entryFor(grab.view)) {
                // The layout gives the place and the size when the client answers. Another size here would be a second
                // configure, and the client would answer that one.
                finalRect.width = vh->geometry.width;
                finalRect.height = vh->geometry.height;
            }
            // A cancelled move gives a tile back to the output of its layout. settleGrabGeometry() gives an X11 window
            // the target of a layout that waits.
            const LayoutTransactionEntry* const waiting =
                vh->isXwayland ? m_layoutTransactions.entryFor(grab.view) : nullptr;
            const OutputId home = waiting ? waiting->output : grab.startOutput;
            (void)setViewGeometry(grab.view, finalRect, /*interactive=*/false, /*forceConfigure=*/false,
                                  /*skipAnimation=*/false, cancelled ? tileOutput(grab.view, home) : OutputId{});
        }
    }

    bool mergedIntoGroup = false;
    if (!isResize && !cancelled && grab.tabDropTarget.isValid() && m_views.alive(grab.view)
        && m_views.alive(grab.tabDropTarget) && isViewVisibleOnActiveWorkspace(grab.tabDropTarget)
        && !isViewFullscreen(grab.tabDropTarget) && !isRuleShieldedView(grab.view)
        && !isRuleShieldedView(grab.tabDropTarget)) {
        mergedIntoGroup = mergeViewOrGroupIntoTarget(grab.view, grab.tabDropTarget);
    }

    if (m_placementObserver.onViewMoveResizeFinished) {
        // A click on the title bar moves nothing. The frame can still differ from that of the start, because the client
        // can round its size or still draw an older one.
        const bool isClick = !isResize && !pointerMoved;
        m_placementObserver.onViewMoveResizeFinished(m_placementObserver.userData, grab.view, isResize,
                                                     cancelled || mergedIntoGroup || isClick);
    }
    if (!m_shuttingDown) {
        // Its output can have come back during the grab, or another one when the view was on an output that is off.
        const auto waits = std::find_if(m_outputReturns.begin(), m_outputReturns.end(), [&](const OutputReturn& entry) {
            return entry.view == grab.view;
        });
        if (waits != m_outputReturns.end()) {
            OutputId next = outputByName(waits->outputName);
            if (const OutputHot* const own = m_outputs.hot(next); !own || !own->enabled) {
                next = defaultWorkspaceOutput();
            }
            returnViewsToOutput(next);
        }
    }
    if (!m_shuttingDown) {
        if (const ViewHot* const curVh = m_views.hot(grab.view); curVh && curVh->mapped && curVh->toplevel.isValid()) {
            m_xdgSessionManagement.onToplevelStateChanged(curVh->toplevel, /*persistNow=*/true);
        }
    }
    if (!m_shuttingDown) {
        if (m_sessionLocked) {
            setCompositorCursorShape(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
        } else if (restorePointerFocus) {
            updatePointerAfterGrabOrUnlock(eventTimeMs);
        } else if (grab.isTouchGrab) {
            updatePointerAfterGrabOrUnlock(eventTimeMs, /*mayMoveFocus=*/false);
        }
    }
}

void Compositor::handleSurfaceActivationRequest(SurfaceId targetSurface, SurfaceId sourceSurface,
                                                std::string_view appId, bool byUserAction)
{
    const ViewId viewId = viewIdFromSurface(targetSurface);
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh) {
        return;
    }
    if (!vh->mapped) {
        ViewCold* const vc = m_views.cold(viewId);
        if (vc && vc->activationsBeforeMap.size() < ViewCold::MaxActivationsBeforeMap) {
            vc->activationsBeforeMap.push_back(
                {.sourceSurface = sourceSurface, .appId = std::string(appId), .byUserAction = byUserAction});
        }
        return;
    }
    const bool isNewView = awaitsFirstActivation(*vh);
    vh->mappedWithoutFocusNs = 0;
    if (isViewVisibleOnActiveWorkspace(viewId)
        && shouldAllowActivation(targetSurface, sourceSurface, isNewView, byUserAction)) {
        // A window that opens takes the focus with the token of the click that started it.
        const UserAct userActs(*this, m_userActs && !isNewView);
        raiseView(viewId);
        focusView(viewId);
    } else if (!vh->urgent) {
        (void)setViewUrgent(viewId, true);
    }
    if (m_placementObserver.onActivationRequested) {
        m_placementObserver.onActivationRequested(m_placementObserver.userData, viewId, appId);
    }
}

bool Compositor::isEffectiveDialog(XdgToplevelId toplevelId) const noexcept
{
    const XdgToplevelHot* const tl = m_xdgToplevels.hot(toplevelId);
    if (!tl) {
        return false;
    }
    if (tl->isModal) {
        return true;
    }
    if (!tl->isDialog) {
        return false;
    }
    return m_xdgToplevels.alive(tl->parent) || m_xdgToplevels.alive(tl->foreignParent);
}

bool Compositor::syncToplevelDialogFloating(XdgToplevelId toplevelId)
{
    XdgToplevelHot* const tl = m_xdgToplevels.hot(toplevelId);
    if (!tl) {
        return false;
    }
    ViewHot* const vh = m_views.hot(tl->view);
    if (!vh) {
        return false;
    }
    const bool effective = isEffectiveDialog(toplevelId);
    if (effective) {
        if (!vh->floating) {
            vh->floating = true;
            tl->autoFloatedByDialog = true;
            if (vh->surface.isValid()) {
                syncSurfaceBackgroundBlur(vh->surface);
            }
            ++vh->titlebarCacheRevision;
            // Placement places the view for its new state, with a configure that carries the tiled states. The
            // next frame sends them when no configure does.
            holdTiledStates(tl->view);
            syncViewDecorations(tl->view);
            releaseTiledStates(tl->view);
            return true;
        }
        return false;
    }
    if (tl->autoFloatedByDialog) {
        tl->autoFloatedByDialog = false;
        if (vh->floating) {
            vh->floating = false;
            if (vh->surface.isValid()) {
                syncSurfaceBackgroundBlur(vh->surface);
            }
            ++vh->titlebarCacheRevision;
            // Placement places the view for its new state, with a configure that carries the tiled states. The
            // next frame sends them when no configure does.
            holdTiledStates(tl->view);
            syncViewDecorations(tl->view);
            releaseTiledStates(tl->view);
            return true;
        }
    }
    return false;
}

void Compositor::setToplevelParent(XdgToplevelId childToplevel, XdgToplevelId parentToplevel)
{
    XdgToplevelHot* const tl = m_xdgToplevels.hot(childToplevel);
    if (!tl) {
        return;
    }
    if (tl->parent == parentToplevel && !tl->foreignParent.isValid()) {
        return;
    }
    tl->parent = parentToplevel;
    tl->foreignParent = {};
    restackViews();
    // Placement places the view for its new state, with a configure that carries the tiled states.
    const ViewId view = tl->view;
    holdTiledStates(view);
    (void)syncToplevelDialogFloating(childToplevel);
    if (view.isValid()) {
        m_foreignToplevel.onViewUpdated(view);
    }
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, view);
    }
    releaseTiledStates(view);
    syncViewTiledStates(view);
    answerBlockedWindows();
}

void Compositor::setToplevelDialog(XdgToplevelId toplevelId, bool isDialog)
{
    XdgToplevelHot* const tl = m_xdgToplevels.hot(toplevelId);
    if (!tl) {
        return;
    }
    bool changed = (tl->isDialog != isDialog);
    tl->isDialog = isDialog;
    const ViewId view = tl->view;
    holdTiledStates(view);
    if (syncToplevelDialogFloating(toplevelId)) {
        changed = true;
    }
    if (changed && m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, view);
    }
    releaseTiledStates(view);
    syncViewTiledStates(view);
}

void Compositor::setToplevelModal(XdgToplevelId toplevelId, bool isModal, bool roleEnds)
{
    XdgToplevelHot* const tl = m_xdgToplevels.hot(toplevelId);
    if (!tl) {
        return;
    }
    tl->wasModal = roleEnds && tl->isModal;
    if (tl->isModal == isModal) {
        return;
    }
    tl->isModal = isModal;
    const ViewId view = tl->view;
    holdTiledStates(view);
    (void)syncToplevelDialogFloating(toplevelId);
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, view);
    }
    releaseTiledStates(view);
    syncViewTiledStates(view);
    answerBlockedWindows();
}

void Compositor::setToplevelIcon(XdgToplevelId toplevelId, ToplevelIconData icon)
{
    XdgToplevelCold* const tlc = m_xdgToplevels.cold(toplevelId);
    const XdgToplevelHot* const tl = m_xdgToplevels.hot(toplevelId);
    if (!tl || !tlc) {
        return;
    }
    tlc->icon = std::move(icon);
    if (ViewHot* const vh = m_views.hot(tl->view)) {
        ++vh->iconRevision;
    }
    notifyViewMetadataChanged(tl->view);
}

void Compositor::setToplevelTag(XdgToplevelId toplevelId, std::string_view tag)
{
    XdgToplevelCold* const tlc = m_xdgToplevels.cold(toplevelId);
    const XdgToplevelHot* const tl = m_xdgToplevels.hot(toplevelId);
    if (!tl || !tlc) {
        return;
    }
    bool changed = (tlc->tag != tag);
    if (changed) {
        tlc->tag.assign(tag.data(), tag.size());
    }
    if (ViewCold* const vc = m_views.cold(tl->view)) {
        if (vc->windowTag != tag) {
            vc->windowTag.assign(tag.data(), tag.size());
            changed = true;
        }
    }
    if (changed) {
        notifyViewMetadataChanged(tl->view);
    }
}

void Compositor::setToplevelDescription(XdgToplevelId toplevelId, std::string_view description)
{
    XdgToplevelCold* const tlc = m_xdgToplevels.cold(toplevelId);
    const XdgToplevelHot* const tl = m_xdgToplevels.hot(toplevelId);
    if (!tl || !tlc) {
        return;
    }
    bool changed = (tlc->description != description);
    if (changed) {
        tlc->description.assign(description.data(), description.size());
    }
    if (ViewCold* const vc = m_views.cold(tl->view)) {
        if (vc->windowDescription != description) {
            vc->windowDescription.assign(description.data(), description.size());
            changed = true;
        }
    }
    if (changed) {
        notifyViewMetadataChanged(tl->view);
    }
}

void Compositor::handleSystemBell(SurfaceId surfaceId)
{
    SystemBellEvent event;
    event.timestampMs = currentMonotonicNs() / 1'000'000ULL;

    if (surfaceId.isValid()) {
        ViewId viewId;
        SurfaceId cur = surfaceId;
        for (int depth = 0; depth < 32 && cur.isValid(); ++depth) {
            viewId = viewIdFromSurface(cur);
            if (viewId.isValid()) {
                break;
            }
            const SurfaceHot* const sh = m_surfaces.hot(cur);
            if (!sh) {
                break;
            }
            if (sh->subsurface.isValid()) {
                const SubsurfaceHot* const sub = m_subsurfaces.hot(sh->subsurface);
                cur = sub ? sub->parentSurface : SurfaceId{};
            } else if (sh->xdgSurface.isValid()) {
                const XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(sh->xdgSurface);
                if (!xdg || !xdg->popup.isValid()) {
                    break;
                }
                const XdgPopupHot* const popup = m_xdgPopups.hot(xdg->popup);
                if (!popup || !popup->parentXdgSurface.isValid()) {
                    break;
                }
                const XdgSurfaceHot* const parentXdg = m_xdgSurfaces.hot(popup->parentXdgSurface);
                cur = parentXdg ? parentXdg->surface : SurfaceId{};
            } else {
                break;
            }
        }

        if (viewId.isValid()) {
            event.viewId = viewId;
            if (const ViewCold* const vc = m_views.cold(viewId)) {
                event.windowId = vc->stableId.empty() ? std::to_string(viewId.raw) : vc->stableId;
                event.appId = vc->appId;
            }
            if (const ViewHot* const vh = m_views.hot(viewId)) {
                if (const OutputCold* const oc = m_outputs.cold(vh->output)) {
                    event.outputName = oc->name;
                }
            }
        }
        if (event.outputName.empty()) {
            const OutputId prefOut = preferredOutputForSurface(surfaceId);
            if (const OutputCold* const oc = m_outputs.cold(prefOut)) {
                event.outputName = oc->name;
            }
        }
    }

    if (m_systemBellObserver.onSystemBell) {
        m_systemBellObserver.onSystemBell(m_systemBellObserver.userData, event);
    }
}

void Compositor::setForeignParent(XdgToplevelId childToplevel, XdgToplevelId parentToplevel)
{
    XdgToplevelHot* const tl = m_xdgToplevels.hot(childToplevel);
    if (!tl) {
        return;
    }
    if (tl->foreignParent == parentToplevel && !tl->parent.isValid()) {
        return;
    }
    tl->parent = {};
    tl->foreignParent = parentToplevel;
    restackViews();
    // Placement places the view for its new state, with a configure that carries the tiled states.
    const ViewId view = tl->view;
    holdTiledStates(view);
    (void)syncToplevelDialogFloating(childToplevel);
    if (view.isValid()) {
        m_foreignToplevel.onViewUpdated(view);
    }
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, view);
    }
    releaseTiledStates(view);
    syncViewTiledStates(view);
    answerBlockedWindows();
}

void Compositor::clearForeignParent(XdgToplevelId childToplevel, XdgToplevelId expectedParent)
{
    XdgToplevelHot* const tl = m_xdgToplevels.hot(childToplevel);
    if (!tl || !tl->foreignParent.isValid() || (expectedParent.isValid() && tl->foreignParent != expectedParent)) {
        return;
    }
    tl->foreignParent = {};
    restackViews();
    // Placement places the view for its new state, with a configure that carries the tiled states.
    const ViewId view = tl->view;
    holdTiledStates(view);
    (void)syncToplevelDialogFloating(childToplevel);
    if (view.isValid()) {
        m_foreignToplevel.onViewUpdated(view);
    }
    if (m_placementObserver.onViewStateChanged) {
        m_placementObserver.onViewStateChanged(m_placementObserver.userData, view);
    }
    releaseTiledStates(view);
    syncViewTiledStates(view);
}

// ── Phase 7a: Scene Layers, Layer Shell, Session Lock & Idle ─────────────────

void Compositor::initSceneLayers()
{
    m_layerBackground = m_scene.createNode(NodeKind::Layer, m_scene.root(), "layer-background");
    m_layerBottom = m_scene.createNode(NodeKind::Layer, m_scene.root(), "layer-bottom");
    m_layerWindows = m_scene.createNode(NodeKind::Layer, m_scene.root(), "layer-windows");
    m_layerTop = m_scene.createNode(NodeKind::Layer, m_scene.root(), "layer-top");
    m_layerOverlay = m_scene.createNode(NodeKind::Layer, m_scene.root(), "layer-overlay");
    m_layerLock = m_scene.createNode(NodeKind::Layer, m_scene.root(), "layer-lock");
    m_scene.setFrontAboveNextLayer(m_layerBackground);
    m_scene.setFrontAboveNextLayer(m_layerBottom);
    m_lockBackdropContainer = m_scene.createNode(NodeKind::Layer, m_layerLock, "lock-backdrop-container");
    m_scene.setEnabled(m_layerLock, m_sessionLocked);
}

void Compositor::syncLockBackdrops()
{
    if (!m_lockBackdropContainer.isValid() || !m_scene.isAlive(m_lockBackdropContainer)) {
        return;
    }
    // Recreate opaque black backdrop rects for every enabled output inside m_lockBackdropContainer.
    if (const NodeHot* const containerHot = m_scene.hot(m_lockBackdropContainer)) {
        std::vector<NodeId> oldChildren;
        NodeId cur = containerHot->firstChild;
        while (cur.isValid()) {
            oldChildren.push_back(cur);
            const NodeHot* const ch = m_scene.hot(cur);
            cur = ch ? ch->nextSibling : NodeId{};
        }
        for (const NodeId cid : oldChildren) {
            m_scene.destroyNode(cid);
        }
    }
    for (const OutputId oid : m_outputs.ids()) {
        const OutputHot* const oh = m_outputs.hot(oid);
        if (!oh || !oh->enabled || oh->logicalGeometry.isEmpty()) {
            continue;
        }
        const NodeId rectNode = m_scene.createNode(NodeKind::Rect, m_lockBackdropContainer, "lock-backdrop");
        m_scene.setGeometry(rectNode, oh->logicalGeometry);
        m_scene.setColor(rectNode, {0.0f, 0.0f, 0.0f, 1.0f});
        m_scene.setOpaque(rectNode, true);
    }
    if (m_sessionLocked) {
        damageAllOutputs();
    }
}

NodeId Compositor::layerRootNode(std::uint32_t layer) const noexcept
{
    switch (layer) {
    case ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND:
        return m_layerBackground;
    case ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM:
        return m_layerBottom;
    case ZWLR_LAYER_SHELL_V1_LAYER_TOP:
        return m_layerTop;
    case ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY:
        return m_layerOverlay;
    default:
        return m_layerTop;
    }
}

LayerSurfaceId Compositor::createLayerSurface(SurfaceId surface, OutputId output, std::uint32_t layer,
                                              std::string_view namespaceName, wl_resource* resource)
{
    SurfaceHot* const sh = m_surfaces.hot(surface);
    if (!sh || sh->role != SurfaceRole::None || sh->layerSurface.isValid()) {
        return {};
    }
    applyCommitsBeforeRole(surface);

    LayerSurfaceHot hot;
    hot.surface = surface;
    hot.output = output;
    hot.layer = layer;
    LayerSurfaceCold cold;
    cold.resource = resource;
    cold.namespaceName = std::string(namespaceName);

    const LayerSurfaceId id = m_layerSurfaces.emplace(hot, std::move(cold));
    sh->layerSurface = id;
    sh->role = SurfaceRole::LayerSurface;
    m_scene.reparent(sh->containerNode, layerRootNode(layer));
    m_scene.setEnabled(sh->containerNode, false);
    m_scene.setEnabled(sh->contentNode, false);
    return id;
}

void Compositor::destroyLayerSurface(LayerSurfaceId id)
{
    const LayerSurfaceHot* const lh = m_layerSurfaces.hot(id);
    if (!lh) {
        return;
    }
    const SurfaceId surfId = lh->surface;
    const OutputId outputId = lh->output;
    const bool wasStaticLayer =
        (lh->layer == ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND || lh->layer == ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM);

    // Dismiss any xdg_popups parented to this layer surface.
    std::vector<XdgPopupId> childPopups;
    for (const XdgPopupId popId : m_xdgPopups.ids()) {
        const XdgPopupHot* const pop = m_xdgPopups.hot(popId);
        if (pop && pop->parentLayerSurface == id) {
            childPopups.push_back(popId);
        }
    }
    for (const XdgPopupId popId : childPopups) {
        m_xdgShell.sendPopupDone(popId);
        if (XdgPopupHot* const pop = m_xdgPopups.hot(popId)) {
            pop->parentLayerSurface = {};
            if (SurfaceHot* const popSurf = m_surfaces.hot(pop->surface)) {
                m_wlSeat.onSurfaceUnmapped(pop->surface);
                popSurf->committed.mapped = false;
                m_scene.setEnabled(popSurf->containerNode, false);
                m_scene.setEnabled(popSurf->contentNode, false);
                m_scene.reparent(popSurf->containerNode, m_scene.root());
                clearSurfaceOutputs(pop->surface);
            }
        }
    }

    if (SurfaceHot* const sh = m_surfaces.hot(surfId)) {
        if (sh->committed.mapped) {
            damageGlobalRect(m_scene.globalGeometry(sh->contentNode));
        }
        m_wlSeat.onSurfaceUnmapped(surfId);
        sh->layerSurface = {};
        if (sh->role == SurfaceRole::LayerSurface) {
            sh->role = SurfaceRole::None;
        }
        sh->committed.mapped = false;
        m_scene.setEnabled(sh->containerNode, false);
        m_scene.setEnabled(sh->contentNode, false);
        m_scene.reparent(sh->containerNode, m_scene.root());
        clearSurfaceOutputs(surfId);
    }

    m_layerSurfaces.erase(id);
    if (wasStaticLayer) {
        markStaticBackdropDirty();
    }
    if (outputId.isValid()) {
        recomputeOutputLayers(outputId);
    }
    updateLayerKeyboardFocus();
}

void Compositor::recomputeOutputLayers(OutputId outputId, bool notifyWorkArea)
{
    if (m_shuttingDown) {
        return;
    }
    OutputHot* const oh = m_outputs.hot(outputId);
    const OutputCold* const oc = m_outputs.cold(outputId);
    if (!oh || !oc) {
        return;
    }

    const RectI fullBounds = oh->logicalGeometry;
    RectI usable = fullBounds;
    ExclusiveInsets insets{};

    constexpr std::uint32_t kTop = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP;
    constexpr std::uint32_t kBottom = ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM;
    constexpr std::uint32_t kLeft = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
    constexpr std::uint32_t kRight = ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
    constexpr std::int64_t kMaxDim = std::numeric_limits<std::int32_t>::max();

    auto layoutSurface = [&](LayerSurfaceId lsid, bool applyExclusive) {
        LayerSurfaceHot* const lh = m_layerSurfaces.hot(lsid);
        if (!lh || lh->closed || lh->output != outputId || !lh->initialCommitted) {
            return;
        }
        const SurfaceHot* const sh = m_surfaces.hot(lh->surface);
        if (!sh) {
            return;
        }

        const RectI bounds = (lh->exclusiveZone == -1) ? fullBounds : usable;
        const bool aTop = (lh->anchor & kTop) != 0;
        const bool aBottom = (lh->anchor & kBottom) != 0;
        const bool aLeft = (lh->anchor & kLeft) != 0;
        const bool aRight = (lh->anchor & kRight) != 0;

        const std::int64_t mTop = lh->marginTop;
        const std::int64_t mRight = lh->marginRight;
        const std::int64_t mBottom = lh->marginBottom;
        const std::int64_t mLeft = lh->marginLeft;
        const std::int64_t bW = bounds.width;
        const std::int64_t bH = bounds.height;

        std::int64_t cfgW64 = std::min<std::int64_t>(lh->desiredWidth, kMaxDim);
        if (cfgW64 == 0 && aLeft && aRight) {
            cfgW64 = std::clamp<std::int64_t>(bW - mLeft - mRight, 1, kMaxDim);
        }
        std::int64_t cfgH64 = std::min<std::int64_t>(lh->desiredHeight, kMaxDim);
        if (cfgH64 == 0 && aTop && aBottom) {
            cfgH64 = std::clamp<std::int64_t>(bH - mTop - mBottom, 1, kMaxDim);
        }
        const std::uint32_t cfgW = static_cast<std::uint32_t>(std::max<std::int64_t>(0, cfgW64));
        const std::uint32_t cfgH = static_cast<std::uint32_t>(std::max<std::int64_t>(0, cfgH64));

        const std::int64_t placeW64 =
            (sh->committed.mapped && sh->committed.surfaceWidth > 0) ? sh->committed.surfaceWidth : cfgW64;
        const std::int64_t placeH64 =
            (sh->committed.mapped && sh->committed.surfaceHeight > 0) ? sh->committed.surfaceHeight : cfgH64;
        const std::int32_t placeW = RectI::clampInt32(std::max<std::int64_t>(0, placeW64));
        const std::int32_t placeH = RectI::clampInt32(std::max<std::int64_t>(0, placeH64));

        std::int64_t x64 = bounds.x;
        if (aLeft && aRight) {
            x64 = static_cast<std::int64_t>(bounds.x) + mLeft
                + std::max<std::int64_t>(0, (bW - mLeft - mRight - placeW64) / 2);
        } else if (aLeft) {
            x64 = static_cast<std::int64_t>(bounds.x) + mLeft;
        } else if (aRight) {
            x64 = bounds.right64() - mRight - placeW64;
        } else {
            x64 = static_cast<std::int64_t>(bounds.x) + (bW - placeW64) / 2;
        }

        std::int64_t y64 = bounds.y;
        if (aTop && aBottom) {
            y64 = static_cast<std::int64_t>(bounds.y) + mTop
                + std::max<std::int64_t>(0, (bH - mTop - mBottom - placeH64) / 2);
        } else if (aTop) {
            y64 = static_cast<std::int64_t>(bounds.y) + mTop;
        } else if (aBottom) {
            y64 = bounds.bottom64() - mBottom - placeH64;
        } else {
            y64 = static_cast<std::int64_t>(bounds.y) + (bH - placeH64) / 2;
        }

        const std::int32_t x = RectI::clampInt32(x64);
        const std::int32_t y = RectI::clampInt32(y64);
        const RectI newGeom{x, y, placeW, placeH};
        if (lh->geometry != newGeom) {
            if (sh->committed.mapped && !lh->geometry.isEmpty()) {
                damageGlobalRect(lh->geometry);
            }
            lh->geometry = newGeom;
            m_scene.setPosition(sh->containerNode, x, y);
            if (sh->committed.mapped && !newGeom.isEmpty()) {
                damageGlobalRect(newGeom);
            }
        } else {
            m_scene.setPosition(sh->containerNode, x, y);
        }

        if (!lh->initialConfigureSent || lh->lastSentWidth != cfgW || lh->lastSentHeight != cfgH) {
            (void)m_wlrLayerShell.sendConfigure(lsid, cfgW, cfgH);
        }

        if (applyExclusive && lh->exclusiveZone > 0 && sh->committed.mapped) {
            const std::uint32_t a = lh->anchor;
            const std::int64_t zone64 = lh->exclusiveZone;
            std::uint32_t effectiveEdge = 0;
            if (lh->exclusiveEdge != 0 && (a & lh->exclusiveEdge) == lh->exclusiveEdge) {
                effectiveEdge = lh->exclusiveEdge;
            } else if (a == kTop || a == (kTop | kLeft | kRight)) {
                effectiveEdge = kTop;
            } else if (a == kBottom || a == (kBottom | kLeft | kRight)) {
                effectiveEdge = kBottom;
            } else if (a == kLeft || a == (kLeft | kTop | kBottom)) {
                effectiveEdge = kLeft;
            } else if (a == kRight || a == (kRight | kTop | kBottom)) {
                effectiveEdge = kRight;
            }

            if (effectiveEdge == kTop) {
                const std::int64_t reserve = std::max<std::int64_t>(0, zone64 + mTop);
                const std::int32_t clamped =
                    RectI::clampInt32(std::min<std::int64_t>(reserve, static_cast<std::int64_t>(usable.height)));
                insets.top = RectI::clampInt32(static_cast<std::int64_t>(insets.top) + clamped);
                usable.y = RectI::clampInt32(static_cast<std::int64_t>(usable.y) + clamped);
                usable.height -= clamped;
            } else if (effectiveEdge == kBottom) {
                const std::int64_t reserve = std::max<std::int64_t>(0, zone64 + mBottom);
                const std::int32_t clamped =
                    RectI::clampInt32(std::min<std::int64_t>(reserve, static_cast<std::int64_t>(usable.height)));
                insets.bottom = RectI::clampInt32(static_cast<std::int64_t>(insets.bottom) + clamped);
                usable.height -= clamped;
            } else if (effectiveEdge == kLeft) {
                const std::int64_t reserve = std::max<std::int64_t>(0, zone64 + mLeft);
                const std::int32_t clamped =
                    RectI::clampInt32(std::min<std::int64_t>(reserve, static_cast<std::int64_t>(usable.width)));
                insets.left = RectI::clampInt32(static_cast<std::int64_t>(insets.left) + clamped);
                usable.x = RectI::clampInt32(static_cast<std::int64_t>(usable.x) + clamped);
                usable.width -= clamped;
            } else if (effectiveEdge == kRight) {
                const std::int64_t reserve = std::max<std::int64_t>(0, zone64 + mRight);
                const std::int32_t clamped =
                    RectI::clampInt32(std::min<std::int64_t>(reserve, static_cast<std::int64_t>(usable.width)));
                insets.right = RectI::clampInt32(static_cast<std::int64_t>(insets.right) + clamped);
                usable.width -= clamped;
            }
        }
    };

    // Pass 1: positive exclusive-zone surfaces carve out usable area.
    for (const LayerSurfaceId lsid : m_layerSurfaces.ids()) {
        if (const LayerSurfaceHot* const lh = m_layerSurfaces.hot(lsid); lh && lh->exclusiveZone > 0) {
            layoutSurface(lsid, /*applyExclusive=*/true);
        }
    }
    // Pass 2: non-exclusive (0 respects final usable area, -1 uses fullBounds).
    for (const LayerSurfaceId lsid : m_layerSurfaces.ids()) {
        if (const LayerSurfaceHot* const lh = m_layerSurfaces.hot(lsid); lh && lh->exclusiveZone <= 0) {
            layoutSurface(lsid, /*applyExclusive=*/false);
        }
    }

    if (oh->usableArea != usable || oh->exclusiveInsets != insets) {
        oh->usableArea = usable;
        oh->exclusiveInsets = insets;
        clampMappedViewsToOutputUsableArea(outputId);
        if (notifyWorkArea && m_placementObserver.onOutputWorkAreaChanged) {
            if (const OutputHot* const curOh = m_outputs.hot(outputId)) {
                if (const OutputCold* const curOc = m_outputs.cold(outputId)) {
                    m_placementObserver.onOutputWorkAreaChanged(m_placementObserver.userData, outputId, *curOh, *curOc);
                }
            }
        }
    }
}

bool Compositor::attachPopupToLayerSurface(XdgPopupId popupId, LayerSurfaceId layerId)
{
    XdgPopupHot* const pop = m_xdgPopups.hot(popupId);
    const LayerSurfaceHot* const lh = m_layerSurfaces.hot(layerId);
    if (!pop || !lh || lh->closed || pop->parentXdgSurface.isValid() || pop->parentLayerSurface.isValid()) {
        return false;
    }
    if (const XdgSurfaceHot* const xdg = m_xdgSurfaces.hot(pop->xdgSurface); xdg && xdg->initialConfigureSent) {
        return false;
    }
    const SurfaceHot* const popSurf = m_surfaces.hot(pop->surface);
    const SurfaceHot* const layerSurf = m_surfaces.hot(lh->surface);
    if (!popSurf || !layerSurf) {
        return false;
    }
    if (!m_scene.reparent(popSurf->containerNode, layerSurf->containerNode)) {
        return false;
    }
    pop->parentLayerSurface = layerId;
    (void)syncDesktopMenu(popupId);
    syncXdgPopupPosition(popupId);
    return true;
}

SessionLockSurfaceId Compositor::createSessionLockSurface(SurfaceId surface, OutputId output, wl_resource* resource)
{
    SurfaceHot* const sh = m_surfaces.hot(surface);
    if (!sh || sh->role != SurfaceRole::None || sh->lockSurface.isValid()) {
        return {};
    }
    applyCommitsBeforeRole(surface);

    SessionLockSurfaceHot hot;
    hot.surface = surface;
    hot.output = output;
    SessionLockSurfaceCold cold;
    cold.resource = resource;

    const SessionLockSurfaceId id = m_sessionLockSurfaces.emplace(hot, std::move(cold));
    sh->lockSurface = id;
    sh->role = SurfaceRole::SessionLock;
    m_scene.reparent(sh->containerNode, m_layerLock);
    m_scene.setEnabled(sh->containerNode, false);
    m_scene.setEnabled(sh->contentNode, false);
    if (const OutputHot* const oh = m_outputs.hot(output)) {
        m_scene.setPosition(sh->containerNode, oh->logicalGeometry.x, oh->logicalGeometry.y);
    }
    return id;
}

void Compositor::destroySessionLockSurface(SessionLockSurfaceId id)
{
    const SessionLockSurfaceHot* const lh = m_sessionLockSurfaces.hot(id);
    if (!lh) {
        return;
    }
    const SurfaceId surfId = lh->surface;
    if (SurfaceHot* const sh = m_surfaces.hot(surfId)) {
        if (sh->committed.mapped) {
            damageGlobalRect(m_scene.globalGeometry(sh->contentNode));
        }
        m_wlSeat.onSurfaceUnmapped(surfId);
        sh->lockSurface = {};
        if (sh->role == SurfaceRole::SessionLock) {
            sh->role = SurfaceRole::None;
        }
        sh->committed.mapped = false;
        m_scene.setEnabled(sh->containerNode, false);
        m_scene.setEnabled(sh->contentNode, false);
        m_scene.reparent(sh->containerNode, m_scene.root());
        clearSurfaceOutputs(surfId);
    }
    m_sessionLockSurfaces.erase(id);
    if (m_sessionLocked) {
        focusLockSurface();
    }
}

void Compositor::setSessionLocked(bool locked)
{
    if (m_sessionLocked == locked) {
        return;
    }
    endWindowSwitch(false);
    if (locked) {
        saveKeyboardLayoutOf(m_input.activeView());
    }
    m_sessionLocked = locked;
    // Before the other events of the lock, so that none of them has private text.
    if (locked && m_placementObserver.onSessionLockedChanged) {
        m_placementObserver.onSessionLockedChanged(m_placementObserver.userData, true);
    }
    m_lockedFlipMask = 0;
    m_lockedFrameDiscards.fill(0);
    m_lockedFrameFailures.fill({});
    m_outputsOffByLock.clear();
    retryOutputsToTurnOn(currentMonotonicNs());
    if (!locked) {
        // An "off" of a client during the lock leaves an output in no list. The user must find the picture again.
        for (const OutputId id : m_outputs.ids()) {
            const OutputHot& hot = *m_outputs.hot(id);
            if (hot.enabled && !hot.powerOn && !std::ranges::contains(m_outputsToTurnOn, id)
                && !std::ranges::contains(m_outputsOffUntilInput, id)
                && !std::ranges::contains(m_outputsOffByIdle, id)) {
                m_outputsOffUntilInput.push_back(id);
            }
        }
    }

    if (locked) {
        // The user must find the lock screen again without a command.
        m_outputsOffUntilInput.append_range(std::exchange(m_outputsOffUntilCommand, {}));
        const bool wasOverview = m_workspaceStream.overviewActive;
        cancelOverviewDrag();
        destroyMotionTrack(m_workspaceStream.motionTrackId);
        resetWorkspaceCubeTracks();
        m_workspaceStream.cubeDragging = false;
        m_workspaceStream.mode = WorkspaceStreamMode::None;
        resetOverviewState();
        m_workspaceStream.fromWorkspace = {};
        m_workspaceStream.toWorkspace = {};
        m_workspaceStream.progress = 1.0f;
        m_overviewConsumedKeyCount = 0;
        if (wasOverview && m_effectsObserver.onOverviewChanged) {
            m_effectsObserver.onOverviewChanged(m_effectsObserver.userData, false);
        }
        m_ssdConsumedButtonCount = 0;
        m_input.setActiveSubmap({});
        m_input.clearKeybindRepeat();
        m_input.cancelPendingModifierTap();
        m_globalShortcuts.deactivateAllHeld(currentMonotonicNs() / 1'000'000ULL);
        resetGestureAndEdgeState();
        if (m_interactiveGrab.kind != InteractiveGrabKind::None) {
            endInteractiveGrab(/*cancelled=*/true);
        }
        clearOverlayPointerFocus();
        m_scene.setEnabled(m_layerBackground, false);
        m_scene.setEnabled(m_layerBottom, false);
        m_scene.setEnabled(m_layerWindows, false);
        m_scene.setEnabled(m_layerTop, false);
        m_scene.setEnabled(m_layerOverlay, false);
        syncLockBackdrops();
        m_scene.setEnabled(m_layerLock, true);
        cancelActivePointerGestures(0);
        cancelActiveTouches();
        m_wlTabletV2.releaseAllProximityAndPadFocus(0);
        m_wlSeat.setPointerFocus(SurfaceId{}, 0.0, 0.0);
        focusLockSurface();
    } else {
        cancelActiveTouches();
        m_scene.setEnabled(m_layerLock, false);
        retireSessionLockSurfaces();
        m_scene.setEnabled(m_layerBackground, true);
        m_scene.setEnabled(m_layerBottom, true);
        m_scene.setEnabled(m_layerWindows, true);
        m_scene.setEnabled(m_layerTop, true);
        m_scene.setEnabled(m_layerOverlay, true);
        const ViewId wasActivated = m_activatedView;
        const ViewId active = m_input.activeView();
        const bool activeChanged = wasActivated != active;
        if (activeChanged) {
            sendViewActivation(wasActivated, false);
            sendViewActivation(active, true);
            m_foreignToplevel.onViewUpdated(wasActivated);
            m_foreignToplevel.onViewUpdated(active);
        }
        // Before the keyboard moves, because a focus change saves the layout of the view that loses the focus.
        useKeyboardLayoutOf(active);
        updateLayerKeyboardFocus();
        // The active view can be another one now, when the recorded view does not show.
        if (activeChanged) {
            warpPointerToView(m_input.activeView());
        }
        // The unlock is no motion of the pointer, so focus-follows-mouse does not replace the active view. The lock
        // showed the top layer over fullscreen views. It hides here, because the next commit would move the focus.
        const bool mayMoveFocus = !active.isValid();
        syncTopLayerFullscreenVisibility(mayMoveFocus);
        updatePointerAfterGrabOrUnlock(0, mayMoveFocus);
        if (m_placementObserver.onSessionLockedChanged) {
            m_placementObserver.onSessionLockedChanged(m_placementObserver.userData, false);
        }
    }
    m_wlDataDevice.onSessionLockChanged(locked);
    m_extImageCopyCapture.onSessionLockChanged(locked);
    m_textInputMethod.onSessionLockChanged(locked);
    damageAllOutputs();
    if (locked) {
        if (!m_extSessionLock.hasPendingLockedOutputs()) {
            notifySessionLockLatched();
        }
    } else if (m_sessionLockLatchedNotified) {
        m_sessionLockLatchedNotified = false;
        if (m_sessionObserver.onSessionLockedChanged) {
            m_sessionObserver.onSessionLockedChanged(m_sessionObserver.userData, false);
        }
    }
    if (!m_sessionLocked) {
        notifyStateChanged(StatePart::WorkspaceSettings);
    }
    // An observer can lock the session again, above or in the loop, and it can add or remove observers.
    for (std::size_t i = 0; !locked && !m_sessionLocked && i < m_sessionUnlockObservers.size(); ++i) {
        const SessionUnlockObserver observer = m_sessionUnlockObservers[i];
        observer.onUnlocked(observer.userData);
    }
}

void Compositor::retireSessionLockSurfaces()
{
    for (const SessionLockSurfaceId lsid : m_sessionLockSurfaces.ids()) {
        if (SessionLockSurfaceHot* const lh = m_sessionLockSurfaces.hot(lsid)) {
            lh->active = false;
            lh->output = {};
            if (SessionLockSurfaceCold* const lc = m_sessionLockSurfaces.cold(lsid)) {
                lc->pendingConfigures.clear();
            }
            if (SurfaceHot* const sh = m_surfaces.hot(lh->surface)) {
                m_wlSeat.onSurfaceUnmapped(lh->surface);
                sh->committed.mapped = false;
                m_scene.setEnabled(sh->containerNode, false);
                m_scene.setEnabled(sh->contentNode, false);
                m_scene.reparent(sh->containerNode, m_scene.root());
                clearSurfaceOutputs(lh->surface);
            }
        }
    }
}

void Compositor::onSessionLockClientLost()
{
    if (!m_sessionLocked) {
        return;
    }
    retireSessionLockSurfaces();
    focusLockSurface();
    damageAllOutputs();
    if (m_sessionObserver.onSessionLockClientLost) {
        m_sessionObserver.onSessionLockClientLost(m_sessionObserver.userData);
    }
}

void Compositor::notifySessionLockLatched()
{
    if (!m_sessionLocked || m_sessionLockLatchedNotified) {
        return;
    }
    m_sessionLockLatchedNotified = true;
    if (m_sessionObserver.onSessionLockedChanged) {
        m_sessionObserver.onSessionLockedChanged(m_sessionObserver.userData, true);
    }
}

void Compositor::focusLockSurface()
{
    if (!m_sessionLocked) {
        return;
    }
    // The user can type on the lock surface of any output, so the one that has the keyboard keeps it.
    const SurfaceId current = m_input.keyboardFocus();
    SurfaceId target;
    for (const SessionLockSurfaceId lsid : m_sessionLockSurfaces.ids()) {
        const SessionLockSurfaceHot* const lh = m_sessionLockSurfaces.hot(lsid);
        if (!lh || !lh->active || !lh->configured) {
            continue;
        }
        const SurfaceHot* const sh = m_surfaces.hot(lh->surface);
        if (sh && sh->committed.mapped && (!target.isValid() || lh->surface == current)) {
            target = lh->surface;
        }
    }
    m_wlSeat.setKeyboardFocus(target);
}

void Compositor::syncTopLayerFullscreenVisibility(bool mayMoveFocus)
{
    // wlr-layer-shell order: a fullscreen view draws above the top layer and below the overlay layer.
    // A top-layer surface with exclusive keyboard interactivity (a launcher) stays visible, because
    // it holds the keyboard. The overview shows every window small, so it keeps the top layer. A workspace
    // slide or the cube shows the workspaces at full size, so a fullscreen view still covers the top layer.
    const bool canHide = !m_sessionLocked && !isWorkspaceOverviewShown();
    // One scan of the stacking order for each output, not for each layer surface.
    std::uint64_t scannedOutputs = 0;
    std::uint64_t fullscreenOutputs = 0;
    const auto outputIsFullscreen = [&](OutputId outputId) {
        const OutputHot* const oh = m_outputs.hot(outputId);
        if (!oh || oh->bitIndex >= 64) {
            return false;
        }
        const std::uint64_t bit = std::uint64_t{1} << oh->bitIndex;
        if ((scannedOutputs & bit) == 0) {
            scannedOutputs |= bit;
            if (outputHasFullscreenView(outputId)) {
                fullscreenOutputs |= bit;
            }
        }
        return (fullscreenOutputs & bit) != 0;
    };
    bool changed = false;
    for (const XdgPopupId popId : m_xdgPopups.ids()) {
        changed = syncDesktopMenu(popId) || changed;
    }
    for (const LayerSurfaceId lsid : m_layerSurfaces.ids()) {
        LayerSurfaceHot* const lh = m_layerSurfaces.hot(lsid);
        if (!lh || lh->closed) {
            continue;
        }
        const bool hide = canHide && lh->layer == ZWLR_LAYER_SHELL_V1_LAYER_TOP
            && lh->keyboardInteractivity != ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE
            && lh->output.isValid() && outputIsFullscreen(lh->output);
        if (hide == lh->hiddenByFullscreen) {
            continue;
        }
        lh->hiddenByFullscreen = hide;
        changed = true;
        const SurfaceHot* const sh = m_surfaces.hot(lh->surface);
        if (!sh) {
            continue;
        }
        const bool show = !hide && sh->committed.mapped && lh->configured;
        m_scene.setEnabled(sh->containerNode, show);
        m_scene.setEnabled(sh->contentNode, show);
        if (!hide) {
            continue;
        }
        // The popups of the surface hide with it. Dismiss them, so that none keeps a grab while it
        // is not on screen.
        for (const XdgPopupId popId : m_xdgPopups.ids()) {
            if (const XdgPopupHot* const pop = m_xdgPopups.hot(popId); pop && pop->parentLayerSurface == lsid) {
                m_xdgShell.sendPopupDone(popId);
                m_wlSeat.onSurfaceUnmapped(pop->surface);
            }
        }
        // Focus on the surface, or on a subsurface or popup under it, goes with it.
        const NodeId hiddenRoot = sh->containerNode;
        const auto isUnderHidden = [&](SurfaceId focus) {
            const SurfaceHot* const fh = focus.isValid() ? m_surfaces.hot(focus) : nullptr;
            return fh && (fh->containerNode == hiddenRoot || m_scene.isAncestor(hiddenRoot, fh->containerNode));
        };
        // The seat treats each of them as unmapped: it cancels a pointer gesture, ends a pointer
        // constraint and a tablet focus, and clears the pointer and keyboard focus.
        m_wlSeat.onSurfaceUnmapped(lh->surface);
        if (const SurfaceId kbd = m_input.keyboardFocus(); isUnderHidden(kbd)) {
            m_wlSeat.onSurfaceUnmapped(kbd);
        }
        if (const SurfaceId ptr = m_input.pointerFocus(); isUnderHidden(ptr)) {
            m_wlSeat.onSurfaceUnmapped(ptr);
        }
    }
    // The view covers the desktop too, so the keys of the user must not go there.
    const bool coversKeyboard = canHide && isDesktopWithKeyboardCovered();
    if ((changed || coversKeyboard) && !m_sessionLocked) {
        updateLayerKeyboardFocus();
        // The surface under a pointer that does not move changed. Pick it again. It does not take the keyboard that the
        // desktop gave back.
        if (changed && m_interactiveGrab.kind == InteractiveGrabKind::None) {
            updatePointerAfterGrabOrUnlock(0, mayMoveFocus && !coversKeyboard);
        }
    }
}

bool Compositor::syncDesktopMenu(XdgPopupId popupId)
{
    const XdgPopupHot* const pop = m_xdgPopups.hot(popupId);
    const LayerSurfaceHot* const lh = pop ? m_layerSurfaces.hot(pop->parentLayerSurface) : nullptr;
    const SurfaceHot* const sh = lh ? m_surfaces.hot(pop->surface) : nullptr;
    if (!sh) {
        return false;
    }
    const bool ofDesktop =
        lh->layer == ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND || lh->layer == ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM;
    // A fullscreen window covers the desktop, and so its menus.
    const bool inFront = ofDesktop && !outputHasFullscreenView(lh->output);
    if (inFront == m_scene.isInFrontOfLayer(sh->containerNode)) {
        return false;
    }
    m_scene.setInFrontOfLayer(sh->containerNode, inFront);
    if (sh->committed.mapped) {
        markStaticBackdropDirty();
    }
    if (ofDesktop && !inFront) {
        // Dismiss it, so that the client does not keep a menu that nobody sees.
        m_xdgShell.sendPopupDone(popupId);
        m_wlSeat.onSurfaceUnmapped(pop->surface);
    }
    return true;
}

bool Compositor::isDesktopMenuNode(NodeId node) const noexcept
{
    return m_scene.isInFrontOfLayer(node)
        && (m_scene.isAncestor(m_layerBackground, node) || m_scene.isAncestor(m_layerBottom, node));
}

SurfaceId Compositor::exclusiveLayerKeyboardTarget() const noexcept
{
    // Prefer OVERLAY then TOP mapped layer surfaces with EXCLUSIVE keyboard interactivity.
    for (std::uint32_t targetLayer : {ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, ZWLR_LAYER_SHELL_V1_LAYER_TOP}) {
        SurfaceId target;
        for (const LayerSurfaceId lsid : m_layerSurfaces.ids()) {
            const LayerSurfaceHot* const lh = m_layerSurfaces.hot(lsid);
            if (!lh || lh->closed || lh->layer != targetLayer
                || lh->keyboardInteractivity != ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE) {
                continue;
            }
            if (const SurfaceHot* const sh = m_surfaces.hot(lh->surface); sh && sh->committed.mapped) {
                target = lh->surface;
            }
        }
        if (target.isValid()) {
            return target;
        }
    }
    return {};
}

bool Compositor::focusLayerSurface(SurfaceId surface)
{
    const SurfaceHot* const sh = m_surfaces.hot(surface);
    const LayerSurfaceHot* const lh = sh ? m_layerSurfaces.hot(sh->layerSurface) : nullptr;
    if (!lh || lh->closed || lh->keyboardInteractivity == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE
        || hasExclusiveOverlayKeyboard()) {
        return false;
    }
    if (const SurfaceId exclusive = exclusiveLayerKeyboardTarget(); exclusive.isValid() && exclusive != surface) {
        return false;
    }
    m_wlSeat.setKeyboardFocus(surface);
    // A window that waits for the focus must not take it back.
    m_pendingFfmView = ViewId{};
    m_pendingFfmClearFocus = false;
    m_pendingFfmDeadlineNs = 0;
    return true;
}

bool Compositor::layerGivesKeyboardBack() const noexcept
{
    const SurfaceHot* const sh = m_surfaces.hot(m_input.keyboardFocus());
    return sh && sh->role == SurfaceRole::LayerSurface && !exclusiveLayerKeyboardTarget().isValid();
}

bool Compositor::desktopHasKeyboard() const noexcept
{
    const SurfaceHot* const sh = m_surfaces.hot(m_input.keyboardFocus());
    return sh
        && (m_scene.isAncestor(m_layerBackground, sh->containerNode)
            || m_scene.isAncestor(m_layerBottom, sh->containerNode));
}

bool Compositor::isDesktopWithKeyboardCovered() const noexcept
{
    const SurfaceHot* const sh = m_surfaces.hot(m_input.keyboardFocus());
    const LayerSurfaceHot* const lh = sh ? m_layerSurfaces.hot(sh->layerSurface) : nullptr;
    return lh && desktopHasKeyboard() && fullscreenViewCoversOutput(lh->output);
}

void Compositor::updateLayerKeyboardFocus()
{
    if (m_sessionLocked) {
        focusLockSurface();
        return;
    }
    if (hasExclusiveOverlayKeyboard()) {
        if (m_input.keyboardFocus().isValid()) {
            m_wlSeat.setKeyboardFocus({});
        }
        return;
    }
    const SurfaceId exclusiveTarget = exclusiveLayerKeyboardTarget();
    if (exclusiveTarget.isValid()) {
        m_wlSeat.setKeyboardFocus(exclusiveTarget);
        return;
    }

    // Preserve focus on a mapped layer surface that takes the keyboard across unrelated layer commits.
    // Restore focus to the active visible view only when focus is empty or held by an
    // unmapped/closed/NONE layer surface.
    const SurfaceId curFocus = m_input.keyboardFocus();
    const SurfaceHot* const curHot = curFocus.isValid() ? m_surfaces.hot(curFocus) : nullptr;
    bool shouldRestoreViewFocus = !curFocus.isValid();
    if (curHot && curHot->role == SurfaceRole::LayerSurface) {
        const LayerSurfaceHot* const curLayer = m_layerSurfaces.hot(curHot->layerSurface);
        const bool keepsKeyboard = curHot->committed.mapped && curLayer != nullptr && !curLayer->closed
            && curLayer->keyboardInteractivity != ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE
            && !isDesktopWithKeyboardCovered();
        shouldRestoreViewFocus = !keepsKeyboard;
    }
    if (shouldRestoreViewFocus) {
        const ViewId av = m_input.activeView();
        if (const ViewHot* const vh = av.isValid() ? m_views.hot(av) : nullptr;
            vh && isViewVisibleOnActiveWorkspace(av)) {
            m_wlSeat.setKeyboardFocus(vh->surface);
        } else {
            focusTopmostMappedView();
        }
    }
}

void Compositor::notifyUserActivity(UserActivity activity)
{
    const std::uint64_t nowNs = currentMonotonicNs();
    // Input on the lock screen is no use of a window, so it does not protect the focus of the active one.
    if (!m_sessionLocked) {
        m_lastUserInputNs = nowNs;
    }
    // Each try can be a modeset, so not for each input event.
    if (!m_outputsToTurnOn.empty() && nowNs - m_outputsToTurnOnTriedNs >= 1'000'000'000ULL) {
        retryOutputsToTurnOn(nowNs);
    }
    if (activity == UserActivity::Input) {
        turnOutputsOnForInput();
    }
    m_extIdle.notifyUserActivity(nowNs);
}

void Compositor::advanceIdleTimers(std::uint64_t nowNs)
{
    m_extIdle.advanceTimers(nowNs);
    advanceInputTimers(nowNs);
}

void Compositor::advanceInputTimers(std::uint64_t nowNs)
{
    m_input.advanceKeybindRepeat(nowNs, m_sessionLocked, isShortcutsInhibitedEffective());
    if (m_pendingHotCorner != HotCornerSlot::None && m_pendingHotCornerDeadlineNs > 0
        && nowNs >= m_pendingHotCornerDeadlineNs) {
        const HotCornerSlot corner = m_pendingHotCorner;
        const OutputId cornerOut = m_pendingHotCornerOutput;
        m_pendingHotCorner = HotCornerSlot::None;
        m_pendingHotCornerOutput = OutputId{};
        m_pendingHotCornerDeadlineNs = 0;
        const GestureConfig& gcfg = m_input.gestureConfig();
        const bool inCooldown = gcfg.hotCornerCooldownMs > 0 && m_hasLastHotCornerFire && nowNs >= m_lastHotCornerFireNs
            && (nowNs - m_lastHotCornerFireNs) < static_cast<std::uint64_t>(gcfg.hotCornerCooldownMs) * 1'000'000ULL;
        const OutputHot* const cornerOh = m_outputs.hot(cornerOut);
        const bool cornerOutputValid = (cornerOh && cornerOh->enabled && cornerOh->powerOn);
        const bool fsSuppressed = !m_workspaceStream.overviewActive && outputHasFullscreenView(cornerOut);
        if (cornerOutputValid && !m_sessionLocked && m_interactiveGrab.kind == InteractiveGrabKind::None
            && !m_overviewDrag.active && !m_pointerOverOverlay && !m_wlDataDevice.isDragActive()
            && !m_wlSeat.isPointerLocked() && !isShortcutsInhibitedEffective() && !isWorkspaceCubeActive()
            && !isWorkspaceOverview3DActive() && !m_workspaceStream.overviewInteractive && !fsSuppressed
            && !inCooldown) {
            m_latchedHotCorner = corner;
            m_latchedHotCornerOutput = cornerOut;
            m_lastHotCornerFireNs = nowNs;
            m_hasLastHotCornerFire = true;
            HotCornerAction action = HotCornerAction::None;
            if (corner == HotCornerSlot::TopLeft) {
                action = gcfg.topLeft;
            } else if (corner == HotCornerSlot::TopRight) {
                action = gcfg.topRight;
            } else if (corner == HotCornerSlot::BottomLeft) {
                action = gcfg.bottomLeft;
            } else if (corner == HotCornerSlot::BottomRight) {
                action = gcfg.bottomRight;
            } else if (corner == HotCornerSlot::EdgeTop) {
                action = gcfg.edgeTop;
            } else if (corner == HotCornerSlot::EdgeBottom) {
                action = gcfg.edgeBottom;
            } else if (corner == HotCornerSlot::EdgeLeft) {
                action = gcfg.edgeLeft;
            } else if (corner == HotCornerSlot::EdgeRight) {
                action = gcfg.edgeRight;
            }
            executeHotCornerAction(action);
        }
    }
    if (m_pendingDndEdgeActive && m_pendingDndEdgeDeadlineNs > 0 && nowNs >= m_pendingDndEdgeDeadlineNs) {
        const WorkspaceDirection dir = m_pendingDndEdgeDir;
        const OutputId targetOut = m_pendingDndEdgeOutput;
        m_pendingDndEdgeActive = false;
        m_pendingDndEdgeOutput = OutputId{};
        m_pendingDndEdgeDeadlineNs = 0;
        m_dndEdgeLatched = true;
        if (m_wlDataDevice.isDragActive() && !m_sessionLocked) {
            (void)stepWorkspace(dir, targetOut);
        }
    }
    if ((m_pendingFfmView.isValid() || m_pendingFfmClearFocus) && m_pendingFfmDeadlineNs > 0
        && nowNs >= m_pendingFfmDeadlineNs) {
        applyDeferredFocusTarget(m_pendingFfmView, m_pendingFfmClearFocus, m_pendingFfmByMotion);
    }
    const CursorConfig& cursorCfg = m_input.cursorConfig();
    if (cursorCfg.hideAfterInactiveMs > 0 && !m_cursorHiddenByInactivity) {
        // A pointer that has not moved since the start or a state reset
        // counts as idle from the first tick with the timeout on.
        if (m_lastPointerActivityNs == 0) {
            m_lastPointerActivityNs = nowNs;
        }
        const std::uint64_t timeoutNs = static_cast<std::uint64_t>(cursorCfg.hideAfterInactiveMs) * 1'000'000ULL;
        if (nowNs >= m_lastPointerActivityNs && (nowNs - m_lastPointerActivityNs) >= timeoutNs) {
            m_cursorWasVisibleBeforeAutoHide = m_cursorWasVisibleBeforeAutoHide || m_cursor.visible;
            m_cursorHiddenByInactivity = true;
            notifyCursorChanged();
        }
    }
    if (m_cursorShakeScale > 1.0f) {
        constexpr std::uint64_t kHoldNs = 350ULL * 1'000'000ULL;
        constexpr std::uint64_t kDecayNs = 450ULL * 1'000'000ULL;
        if (nowNs > m_shakePeakNs + kHoldNs) {
            const std::uint64_t elapsed = nowNs - (m_shakePeakNs + kHoldNs);
            const float t = std::min(1.0f, static_cast<float>(elapsed) / static_cast<float>(kDecayNs));
            const float nextScale = (t >= 1.0f) ? 1.0f : (1.0f + (m_shakePeakScale - 1.0f) * (1.0f - t));
            m_cursorShakeScale = (nextScale <= 1.01f) ? 1.0f : nextScale;
            if (m_cursorShakeScale == 1.0f) {
                m_shakePeakScale = 1.0f;
                m_shakeReversals = 0;
                m_shakeDistance = 0.0;
                syncBackendHardwareCursor();
            }
            damageAllOutputs();
        }
    }
}

// ── Phase 9: Direct Scanout & Debounced Feedback ─────────────────────────────

bool Compositor::backendSupportsDirectScanoutAny() const noexcept
{
    if (!m_backend) {
        return false;
    }
    for (const OutputId oid : m_outputs.ids()) {
        if (m_backend->supportsDirectScanout(oid)) {
            return true;
        }
    }
    return false;
}

bool Compositor::isSurfaceScanoutCandidate(SurfaceId surfaceId) const noexcept
{
    if (!surfaceId.isValid()) {
        return false;
    }
    for (const auto& st : m_outputScanoutStates) {
        if (st.feedbackActive && st.feedbackSurface == surfaceId) {
            return true;
        }
    }
    return false;
}

void Compositor::updateSurfacePreferredTransform(SurfaceId surfaceId, std::int32_t transform)
{
    SurfaceHot* const sh = m_surfaces.hot(surfaceId);
    const SurfaceCold* const sc = m_surfaces.cold(surfaceId);
    if (!sh || !sc || !sc->resource) {
        return;
    }
    const int surfVer = wl_resource_get_version(sc->resource);
    if (surfVer >= WL_SURFACE_PREFERRED_BUFFER_TRANSFORM_SINCE_VERSION
        && sh->committed.lastSentPreferredTransform != transform) {
        sh->committed.lastSentPreferredTransform = transform;
        wl_surface_send_preferred_buffer_transform(sc->resource, static_cast<std::uint32_t>(transform));
    }
}

void Compositor::clearOutputScanoutFeedback(std::uint32_t bitIndex)
{
    if (bitIndex >= 64) {
        return;
    }
    auto& st = m_outputScanoutStates[bitIndex];
    const SurfaceId prevFeedback = st.feedbackSurface;
    st.candidateSurface = {};
    st.feedbackSurface = {};
    st.debounceCounter = 0;
    const bool wasActive = st.feedbackActive;
    st.feedbackActive = false;

    if (wasActive && prevFeedback.isValid() && !isSurfaceScanoutCandidate(prevFeedback)) {
        m_wlDmabuf.setSurfaceScanoutTranche(prevFeedback, false, 0, {});
        updateSurfacePreferredTransform(prevFeedback, WL_OUTPUT_TRANSFORM_NORMAL);
    }
}

void Compositor::updateOutputScanoutDebounce(OutputId outputId, const DirectScanoutPlan& plan)
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || oh->bitIndex >= 64) {
        return;
    }
    if (!m_backend || !m_backend->supportsDirectScanout(outputId)) {
        clearOutputScanoutFeedback(oh->bitIndex);
        return;
    }
    auto& st = m_outputScanoutStates[oh->bitIndex];
    const bool eligible = (plan.status != DirectScanoutStatus::Ineligible && plan.surface.isValid());
    const std::int32_t desiredTransform = plan.isDmabuf ? oh->transform : WL_OUTPUT_TRANSFORM_NORMAL;

    if (eligible) {
        if (plan.surface == st.candidateSurface) {
            if (st.debounceCounter < OutputScanoutState::DebounceMax) {
                ++st.debounceCounter;
            }
        } else {
            st.candidateSurface = plan.surface;
            st.debounceCounter = 1;
        }

        if (st.debounceCounter >= OutputScanoutState::DebounceMax
            && (!st.feedbackActive || st.feedbackSurface != st.candidateSurface)) {
            const SurfaceId oldFeedback = st.feedbackSurface;
            st.feedbackSurface = st.candidateSurface;
            st.feedbackActive = true;

            if (oldFeedback.isValid() && oldFeedback != st.feedbackSurface && !isSurfaceScanoutCandidate(oldFeedback)) {
                m_wlDmabuf.setSurfaceScanoutTranche(oldFeedback, false, 0, {});
                updateSurfacePreferredTransform(oldFeedback, WL_OUTPUT_TRANSFORM_NORMAL);
            }

            std::vector<DrmFormatModifier> scanoutFormats = m_backend->scanoutDmabufFormats(outputId);
            if (scanoutFormats.empty()) {
                scanoutFormats = m_backend->preferredDmabufFormats(outputId);
            }
            for (const DrmFormatModifier& fm : m_backend->overlayPlaneFormats(outputId)) {
                if (std::find(scanoutFormats.begin(), scanoutFormats.end(), fm) == scanoutFormats.end()) {
                    scanoutFormats.push_back(fm);
                }
            }
            dev_t targetDev = m_wlDmabuf.mainDeviceId();
            if (const dev_t bkDev = m_backend->drmDeviceId(); bkDev != 0) {
                targetDev = bkDev;
            }
            if (scanoutFormats.empty()) {
                scanoutFormats = m_wlDmabuf.formats();
            }
            m_wlDmabuf.setSurfaceScanoutTranche(st.feedbackSurface, true, targetDev, scanoutFormats);
            updateSurfacePreferredTransform(st.feedbackSurface, desiredTransform);
        } else if (st.feedbackActive && st.feedbackSurface == plan.surface) {
            // Keep preferred_buffer_transform synced if output transform or buffer kind changed while scanning out.
            updateSurfacePreferredTransform(st.feedbackSurface, desiredTransform);
        }
    } else {
        if (st.debounceCounter > 0) {
            --st.debounceCounter;
        }
        if (st.debounceCounter == 0) {
            const SurfaceId oldFeedback = st.feedbackSurface;
            const bool wasActive = st.feedbackActive;
            st.candidateSurface = {};
            st.feedbackSurface = {};
            st.feedbackActive = false;

            if (wasActive && oldFeedback.isValid() && !isSurfaceScanoutCandidate(oldFeedback)) {
                m_wlDmabuf.setSurfaceScanoutTranche(oldFeedback, false, 0, {});
                updateSurfacePreferredTransform(oldFeedback, WL_OUTPUT_TRANSFORM_NORMAL);
            }
        }
    }
}

DirectScanoutPlan Compositor::evaluateOutputDirectScanout(OutputId outputId)
{
    DirectScanoutPlan plan;
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || !oh->enabled || !oh->powerOn || oh->pixelWidth <= 0 || oh->pixelHeight <= 0) {
        if (oh && oh->bitIndex < 64) {
            clearOutputScanoutFeedback(oh->bitIndex);
        }
        return plan;
    }
    if (!m_renderCompat.directScanout || hasActivePointerTrail(outputId) || hasVisiblePortalMirrorOnOutput(outputId)) {
        updateOutputScanoutDebounce(outputId, plan);
        return plan;
    }

    const RectI outputBounds = oh->logicalGeometry;
    const OutputCold* const oc = m_outputs.cold(outputId);
    const bool hwGamma = m_backend && m_backend->supportsHardwareGamma(outputId);
    const bool gammaLutActive =
        !hwGamma && oh->nightLightEnabled && (oh->gammaGeneration != 0 && oc && !oc->gammaRed.empty());

    bool cursorOnOutput = false;
    const bool hwCursor =
        !isCursorEffectivelySoftwareForced(outputId) && m_backend && m_backend->usesHardwareCursor(outputId);
    if (!hwCursor && m_cursor.visible && m_cursor.width > 0 && m_cursor.height > 0) {
        cursorOnOutput = scaledCursorLogicalRect(m_cursor).intersects(outputBounds);
    }

    auto drawList = m_frameArena.makeVector<DrawListEntry>(m_scene.nodeCount());
    m_scene.flatten(m_scene.root(), outputBounds, drawList, RectI{}, FlattenCull::KeepDrawnElsewhere);

    OutputDamageRing::DamageList wholeDamage;
    wholeDamage.add(outputBounds);
    auto visInfo = m_frameArena.makeVector<DrawVisibilityInfo>(drawList.size());
    OutputVisibilityResult visResult;
    computeOutputVisibility(*this, outputId, drawList, wholeDamage, visInfo, visResult);

    plan = queryDirectScanout(*this, outputId, drawList, visInfo, cursorOnOutput, gammaLutActive, m_debugMode,
                              m_backgroundColor);
    updateOutputScanoutDebounce(outputId, plan);
    return plan;
}

void Compositor::pinDirectScanoutBuffer(OutputId outputId, BufferId bufferId)
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    BufferHot* const bh = m_buffers.hot(bufferId);
    if (!oh || oh->bitIndex >= 64 || !bh) {
        return;
    }
    auto& st = m_outputScanoutStates[oh->bitIndex];
    if (st.pendingScanoutBuffer.isValid()) {
        const BufferId oldPending = st.pendingScanoutBuffer;
        st.pendingScanoutBuffer = {};
        unpinDirectScanoutBuffer(oldPending);
    }
    ++bh->busyCount;
    ++bh->directScanoutPins;
    bh->kmsImportedForScanout = true;
    st.pendingScanoutBuffer = bufferId;
}

void Compositor::unpinDirectScanoutBuffer(BufferId bufferId)
{
    BufferHot* const bh = m_buffers.hot(bufferId);
    if (!bh) {
        return;
    }
    if (bh->directScanoutPins > 0) {
        --bh->directScanoutPins;
    }
    if (bh->directScanoutPins == 0) {
        if (const auto defIt = m_scanoutDeferredReleases.find(bufferId); defIt != m_scanoutDeferredReleases.end()) {
            std::vector<DeferredScanoutRelease> deferred;
            deferred.swap(defIt->second);
            m_scanoutDeferredReleases.erase(defIt);
            for (const DeferredScanoutRelease& rel : deferred) {
                if (!rel.timeline.isValid()) {
                    continue;
                }
                if (bh->isDmabuf && m_dmabufHooks.queueDmabufRelease
                    && m_dmabufHooks.queueDmabufRelease(m_dmabufHooks.userData, bufferId, rel.timeline, rel.point,
                                                        /*releaseOwnership=*/false)) {
                    ++bh->pendingAsyncReleases;
                } else {
                    m_wlSyncObj.signalReleasePointCpu(rel.timeline, rel.point);
                    unrefSyncTimeline(rel.timeline);
                }
            }
        }
        if (const auto relIt = m_bufferPendingReleaseCallbacks.find(bufferId);
            relIt != m_bufferPendingReleaseCallbacks.end()) {
            if (relIt->second.empty()) {
                m_bufferPendingReleaseCallbacks.erase(relIt);
            } else if (bh->pendingAsyncReleases == 0) {
                if (bh->isDmabuf && m_dmabufHooks.queueDmabufRelease
                    && m_dmabufHooks.queueDmabufRelease(m_dmabufHooks.userData, bufferId, {}, 0,
                                                        /*releaseOwnership=*/false)) {
                    ++bh->pendingAsyncReleases;
                } else {
                    std::vector<FrameCallbackId> pending;
                    pending.swap(relIt->second);
                    m_bufferPendingReleaseCallbacks.erase(relIt);
                    fireReleaseCallbacks(pending);
                }
            }
        }
    }
    releaseSurfaceBuffer(bufferId);
}

void Compositor::pinOverlayBuffer(OutputId outputId, BufferId bufferId)
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    BufferHot* const bh = m_buffers.hot(bufferId);
    if (!oh || oh->bitIndex >= 64 || !bh) {
        return;
    }
    auto& st = m_outputScanoutStates[oh->bitIndex];
    if (st.pendingOverlayBuffer.isValid()) {
        const BufferId oldPending = st.pendingOverlayBuffer;
        st.pendingOverlayBuffer = {};
        unpinDirectScanoutBuffer(oldPending);
    }
    ++bh->busyCount;
    ++bh->directScanoutPins;
    bh->kmsImportedForScanout = true;
    st.pendingOverlayBuffer = bufferId;
}

void Compositor::releaseOutputDirectScanoutPins(OutputId outputId)
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || oh->bitIndex >= 64) {
        return;
    }
    auto& st = m_outputScanoutStates[oh->bitIndex];
    const BufferId pendingBuf = st.pendingScanoutBuffer;
    const BufferId activeBuf = st.activeScanoutBuffer;
    const BufferId pendingOv = st.pendingOverlayBuffer;
    const BufferId activeOv = st.activeOverlayBuffer;
    st.pendingScanoutBuffer = {};
    st.activeScanoutBuffer = {};
    st.pendingOverlayBuffer = {};
    st.activeOverlayBuffer = {};
    if (pendingBuf.isValid()) {
        unpinDirectScanoutBuffer(pendingBuf);
    }
    if (activeBuf.isValid()) {
        unpinDirectScanoutBuffer(activeBuf);
    }
    if (pendingOv.isValid()) {
        unpinDirectScanoutBuffer(pendingOv);
    }
    if (activeOv.isValid()) {
        unpinDirectScanoutBuffer(activeOv);
    }
    clearOutputScanoutFeedback(oh->bitIndex);
}

void Compositor::releaseAllDirectScanoutPins()
{
    for (const OutputId oid : m_outputs.ids()) {
        releaseOutputDirectScanoutPins(oid);
    }
}

bool Compositor::trySubmitDirectScanout(OutputId outputId, const DirectScanoutPlan& plan, std::uint64_t presentTimeNs,
                                        int acquireSyncFd)
{
    auto closeAcquireFence = [&]() {
        if (acquireSyncFd >= 0) {
            ::close(acquireSyncFd);
            acquireSyncFd = -1;
        }
    };
    if (!m_backend || !m_backend->supportsDirectScanout(outputId) || plan.status != DirectScanoutStatus::Candidate
        || !plan.isDmabuf || !plan.transformMatchesOutput || !plan.buffer.isValid()) {
        closeAcquireFence();
        return false;
    }
    const OutputHot* const oh = m_outputs.hot(outputId);
    BufferHot* const bh = m_buffers.hot(plan.buffer);
    const BufferCold* const bc = m_buffers.cold(plan.buffer);
    if (!oh || !oh->enabled || !oh->powerOn || oh->bitIndex >= 64 || !bh || !bc || !bh->isDmabuf
        || bc->dmabuf.planeCount == 0) {
        closeAcquireFence();
        return false;
    }

    DirectScanoutBuffer dsBuf;
    dsBuf.dmabuf.bufferKey = clientScanoutBufferKey(plan.buffer);
    dsBuf.dmabuf.width = bc->dmabuf.width;
    dsBuf.dmabuf.height = bc->dmabuf.height;
    dsBuf.dmabuf.drmFormat = bc->dmabuf.drmFormat;
    dsBuf.dmabuf.modifier = bc->dmabuf.modifier;
    dsBuf.dmabuf.planeCount = bc->dmabuf.planeCount;
    for (std::uint32_t i = 0; i < bc->dmabuf.planeCount && i < 4; ++i) {
        dsBuf.dmabuf.planes[i] = bc->dmabuf.planes[i];
    }
    dsBuf.crtcX = plan.dstPixels.x;
    dsBuf.crtcY = plan.dstPixels.y;
    dsBuf.crtcW = plan.dstPixels.width;
    dsBuf.crtcH = plan.dstPixels.height;
    const std::uint64_t maxSrcW16 = static_cast<std::uint64_t>(bc->dmabuf.width) << 16;
    const std::uint64_t maxSrcH16 = static_cast<std::uint64_t>(bc->dmabuf.height) << 16;
    const std::uint64_t rawSrcX16 =
        static_cast<std::uint64_t>(std::max<std::int64_t>(0, std::llround(plan.srcX * 65536.0)));
    const std::uint64_t rawSrcY16 =
        static_cast<std::uint64_t>(std::max<std::int64_t>(0, std::llround(plan.srcY * 65536.0)));
    const std::uint64_t rawSrcW16 =
        static_cast<std::uint64_t>(std::max<std::int64_t>(0, std::llround(plan.srcW * 65536.0)));
    const std::uint64_t rawSrcH16 =
        static_cast<std::uint64_t>(std::max<std::int64_t>(0, std::llround(plan.srcH * 65536.0)));
    const std::uint64_t clampedX16 = std::min(rawSrcX16, maxSrcW16);
    const std::uint64_t clampedY16 = std::min(rawSrcY16, maxSrcH16);
    const std::uint64_t clampedW16 = std::min(rawSrcW16, maxSrcW16 - clampedX16);
    const std::uint64_t clampedH16 = std::min(rawSrcH16, maxSrcH16 - clampedY16);
    if (clampedW16 == 0 || clampedH16 == 0 || clampedX16 > UINT32_MAX || clampedY16 > UINT32_MAX
        || clampedW16 > UINT32_MAX || clampedH16 > UINT32_MAX) {
        closeAcquireFence();
        return false;
    }
    dsBuf.srcX16 = static_cast<std::uint32_t>(clampedX16);
    dsBuf.srcY16 = static_cast<std::uint32_t>(clampedY16);
    dsBuf.srcW16 = static_cast<std::uint32_t>(clampedW16);
    dsBuf.srcH16 = static_cast<std::uint32_t>(clampedH16);
    dsBuf.bufferTransform = plan.bufferTransform;
    dsBuf.outputTransform = oh->transform;
    dsBuf.yuvCoefficients = plan.yuvCoefficients;
    dsBuf.colorRange = plan.colorRange;

    // Only emit FB_DAMAGE_CLIPS when the primary plane maps framebuffer pixels 1:1
    // with the unrotated output; otherwise pass empty damage so KMS treats the full SRC
    // rect as damaged instead of clipping to mismatched output coordinates.
    OutputDamageRing::DamageList damagePx;
    const bool identityMapping =
        (oh->transform == WL_OUTPUT_TRANSFORM_NORMAL && dsBuf.crtcX == 0 && dsBuf.crtcY == 0
         && dsBuf.crtcW == bc->dmabuf.width && dsBuf.crtcH == bc->dmabuf.height && dsBuf.srcX16 == 0
         && dsBuf.srcY16 == 0 && dsBuf.srcW16 == maxSrcW16 && dsBuf.srcH16 == maxSrcH16);
    if (identityMapping) {
        const OutputDamageRing& ring = m_outputDamageRings[oh->bitIndex];
        const auto& curLogical = ring.currentDamage();
        for (std::size_t i = 0; i < curLogical.size(); ++i) {
            damagePx.add(logicalToOutputPixels(curLogical[i], oh->logicalGeometry, oh->pixelWidth, oh->pixelHeight,
                                               oh->fractionalScale, /*expandForFractionalFilter=*/false));
        }
    }

    // Mark KMS scanout import before calling the backend so even a rejected commit
    // still retires any cached FB when the client destroys the wl_buffer.
    bh->kmsImportedForScanout = true;
    syncOutputsAdaptiveSync();
    const bool allowAsync = shouldAllowAsyncFlip(outputId, plan.surface);
    const int syncFdToPass = acquireSyncFd;
    acquireSyncFd = -1;
    if (!m_backend->presentDirectScanout(outputId, dsBuf, syncFdToPass, damagePx, allowAsync)) {
        return false;
    }

    pinDirectScanoutBuffer(outputId, plan.buffer);
    commitOutputFrame(outputId, /*bufferKey=*/0, presentTimeNs, /*isDirectScanout=*/true);
    // Mark all composed swapchain buffers as needing a full redraw when composition
    // resumes, without refilling current damage (which would trigger an idle flip loop).
    m_outputDamageRings[oh->bitIndex].invalidateTrackedBuffers();
    return true;
}

// ── Phase 9: Input Device Config, Pointer Gestures & Tablet v2 ───────────────

void Compositor::setInputDeviceConfigs(const InputDeviceConfigs& config)
{
    m_input.setInputDeviceConfigs(config);
    if (m_backend) {
        m_backend->applyInputDeviceConfig(m_input.inputDeviceConfigs());
    }
    notifyStateChanged(StatePart::Input);
}

void Compositor::setTouchpadConfig(const TouchpadConfig& config)
{
    m_input.setTouchpadConfig(config);
    if (m_backend) {
        m_backend->applyInputDeviceConfig(m_input.inputDeviceConfigs());
    }
}

void Compositor::setTabletConfig(const TabletConfig& config)
{
    m_input.setTabletConfig(config);
    if (m_backend) {
        m_backend->applyInputDeviceConfig(m_input.inputDeviceConfigs());
    }
}

void Compositor::replayBufferedSwipeToClient() noexcept
{
    if (pointerGesturesSuppressed()) {
        m_swipeBufferedUpdates.clear();
        return;
    }
    m_wlPointerGestures.sendSwipeBegin(m_swipeBeginTimeMs, m_swipeFingers);
    for (const BufferedSwipeEvent& ev : m_swipeBufferedUpdates) {
        m_wlPointerGestures.sendSwipeUpdate(ev.timeMs, ev.dx, ev.dy);
    }
    m_swipeBufferedUpdates.clear();
}

void Compositor::replayBufferedPinchToClient() noexcept
{
    if (pointerGesturesSuppressed()) {
        m_pinchBufferedUpdates.clear();
        return;
    }
    m_wlPointerGestures.sendPinchBegin(m_pinchBeginTimeMs, m_pinchFingers);
    for (const BufferedPinchEvent& ev : m_pinchBufferedUpdates) {
        m_wlPointerGestures.sendPinchUpdate(ev.timeMs, ev.dx, ev.dy, ev.scale, ev.rotation);
    }
    m_pinchBufferedUpdates.clear();
}

void Compositor::cancelActivePointerGestures(std::uint32_t timeMs)
{
    const bool revertSwipeOverview = m_swipeOverviewInteractive;
    const bool swipeStartOpen = m_swipeOverviewStartOpen;
    const bool revertPinchOverview = m_pinchOverviewInteractive;
    const bool pinchStartOpen = m_pinchOverviewStartOpen;

    m_swipeGestureActive = false;
    m_swipeFired = false;
    m_swipeConsumedByPlacement = false;
    m_swipeOverviewInteractive = false;
    m_swipeOverviewStartOpen = false;
    m_swipeLockedAxis = 0;
    m_swipeDirection = GestureDirection::None;
    m_swipeFingers = 0;
    m_swipeBeginTimeMs = 0;
    m_swipeAccumX = 0.0;
    m_swipeAccumY = 0.0;
    m_swipeBufferedUpdates.clear();

    m_pinchGestureActive = false;
    m_pinchFired = false;
    m_pinchConsumedByPlacement = false;
    m_pinchOverviewInteractive = false;
    m_pinchOverviewStartOpen = false;
    m_pinchFingers = 0;
    m_pinchBeginTimeMs = 0;
    m_pinchScale = 1.0;
    m_pinchDirection = GestureDirection::None;
    m_pinchBufferedUpdates.clear();

    if (revertSwipeOverview) {
        endOverviewInteractiveZoom(swipeStartOpen);
    } else if (revertPinchOverview) {
        endOverviewInteractiveZoom(pinchStartOpen);
    }

    m_wlPointerGestures.cancelActiveGesture(timeMs);
    if (m_placementObserver.onPointerGestureCancelled) {
        m_placementObserver.onPointerGestureCancelled(m_placementObserver.userData, timeMs);
    }
}

void Compositor::refreshPointerOverOverlay(bool mayMoveFocus)
{
    if (m_sessionLocked || m_wlSeat.isPointerLocked() || m_wlDataDevice.isDragActive() || m_overviewDrag.active
        || m_interactiveGrab.kind != InteractiveGrabKind::None) {
        return;
    }
    const bool over = overlaysTakePointer()
        && m_overlayInputHooks.onPointerMotion(m_overlayInputHooks.userData, 0, m_input.pointerX(), m_input.pointerY());
    // The overview marks the window below the pointer, also when the pointer was never on the overlay that closed.
    if (over || m_pointerOverOverlay || m_workspaceStream.overviewActive) {
        updatePointerAfterGrabOrUnlock(0, mayMoveFocus);
    }
}

void Compositor::enterPointerOverOverlay(std::uint32_t timeMs)
{
    m_pointerView = ViewId{};
    m_pendingFfmView = ViewId{};
    m_pendingFfmClearFocus = false;
    m_pendingFfmDeadlineNs = 0;
    m_pendingHotCorner = HotCornerSlot::None;
    m_pendingHotCornerOutput = OutputId{};
    m_pendingHotCornerDeadlineNs = 0;
    const bool wasOverOverlay = m_pointerOverOverlay;
    m_pointerOverOverlay = true;
    clearOverviewHover();
    if (!wasOverOverlay) {
        cancelActivePointerGestures(timeMs);
    }
}

bool Compositor::pointerGesturesSuppressed() const noexcept
{
    return m_sessionLocked || m_pointerOverOverlay || m_interactiveGrab.kind != InteractiveGrabKind::None
        || m_workspaceStream.overviewActive || isWorkspaceCubeActive() || isWorkspaceOverview3DActive()
        || m_wlDataDevice.isDragActive();
}

namespace {

[[nodiscard]] bool isOverviewActionString(std::string_view action) noexcept
{
    while (!action.empty() && (action.front() == ' ' || action.front() == '\t')) {
        action.remove_prefix(1);
    }
    while (!action.empty() && (action.back() == ' ' || action.back() == '\t')) {
        action.remove_suffix(1);
    }
    constexpr std::string_view kOverview = "overview";
    if (action.size() != kOverview.size()) {
        return false;
    }
    for (std::size_t i = 0; i < action.size(); ++i) {
        const char ch = (action[i] >= 'A' && action[i] <= 'Z') ? static_cast<char>(action[i] - 'A' + 'a') : action[i];
        if (ch != kOverview[i]) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] const CompositorGestureBind* findGestureBind(const GestureConfig& cfg, GestureKind kind,
                                                           std::uint32_t fingers, GestureDirection dir) noexcept
{
    for (const CompositorGestureBind& b : cfg.bindings) {
        if (b.kind == kind && b.fingers == fingers && b.direction == dir) {
            return &b;
        }
    }
    return nullptr;
}

[[nodiscard]] bool hasAnyGestureBind(const GestureConfig& cfg, GestureKind kind, std::uint32_t fingers) noexcept
{
    for (const CompositorGestureBind& b : cfg.bindings) {
        if (b.kind == kind && b.fingers == fingers) {
            return true;
        }
    }
    return false;
}

} // namespace

void Compositor::injectPointerSwipeBegin(std::uint32_t timeMs, std::uint32_t fingers)
{
    const UserAct userActs(*this);
    notifyUserActivity();
    m_input.cancelPendingModifierTap();
    if (m_swipeGestureActive || m_swipeConsumedByPlacement || m_swipeOverviewInteractive || m_pinchGestureActive
        || m_pinchConsumedByPlacement || m_pinchOverviewInteractive) {
        cancelActivePointerGestures(timeMs);
    }
    m_swipeGestureActive = false;
    m_swipeFired = false;
    m_swipeConsumedByPlacement = false;
    m_swipeOverviewInteractive = false;
    m_swipeOverviewStartOpen = false;
    m_swipeLockedAxis = 0;
    m_swipeDirection = GestureDirection::None;
    m_swipeFingers = fingers;
    m_swipeBeginTimeMs = timeMs;
    m_swipeAccumX = 0.0;
    m_swipeAccumY = 0.0;
    m_swipeBufferedUpdates.clear();

    const GestureConfig& gcfg = m_input.gestureConfig();
    SwipeGestureAction hAct = SwipeGestureAction::None;
    SwipeGestureAction vAct = SwipeGestureAction::None;
    if (fingers == 3u) {
        hAct = gcfg.swipe3Horizontal;
        vAct = gcfg.swipe3Vertical;
    } else if (fingers == 4u) {
        hAct = gcfg.swipe4Horizontal;
        vAct = gcfg.swipe4Vertical;
    }
    const bool hasCustomHorizontalSwipe =
        findGestureBind(gcfg, GestureKind::Swipe, fingers, GestureDirection::Left) != nullptr
        || findGestureBind(gcfg, GestureKind::Swipe, fingers, GestureDirection::Right) != nullptr;
    const bool hasCustomVerticalSwipe =
        findGestureBind(gcfg, GestureKind::Swipe, fingers, GestureDirection::Up) != nullptr
        || findGestureBind(gcfg, GestureKind::Swipe, fingers, GestureDirection::Down) != nullptr;
    const bool hasCustomSwipe = hasCustomHorizontalSwipe || hasCustomVerticalSwipe;

    const bool hardSuppressed = m_sessionLocked || m_pointerOverOverlay
        || m_interactiveGrab.kind != InteractiveGrabKind::None || isWorkspaceCubeActive()
        || isWorkspaceOverview3DActive() || m_wlDataDevice.isDragActive();
    if (hardSuppressed) {
        return;
    }
    if (m_workspaceStream.overviewActive) {
        const bool overviewNav =
            ((fingers == 3u || fingers == 4u)
             && (hAct == SwipeGestureAction::Overview || vAct == SwipeGestureAction::Overview
                 || hAct == SwipeGestureAction::WorkspaceSwitch || vAct == SwipeGestureAction::WorkspaceSwitch
                 || hAct == SwipeGestureAction::ScrollingPan))
            || hasCustomSwipe;
        if (overviewNav) {
            m_swipeGestureActive = true;
            m_wlPointerGestures.cancelActiveGesture(timeMs);
        }
        return;
    }
    if (isShortcutsInhibitedEffective()) {
        m_wlPointerGestures.sendSwipeBegin(timeMs, fingers);
        return;
    }

    const bool wantsPlacementPan = (hAct == SwipeGestureAction::ScrollingPan && !hasCustomHorizontalSwipe)
        || (vAct == SwipeGestureAction::ScrollingPan && !hasCustomVerticalSwipe)
        || (fingers != 3u && fingers != 4u && !hasCustomSwipe);
    const bool hasCompositorAction =
        (hAct == SwipeGestureAction::WorkspaceSwitch || hAct == SwipeGestureAction::Overview
         || vAct == SwipeGestureAction::WorkspaceSwitch || vAct == SwipeGestureAction::Overview || hasCustomSwipe);
    if (wantsPlacementPan && m_placementObserver.onPointerSwipeBegin
        && m_placementObserver.onPointerSwipeBegin(m_placementObserver.userData, timeMs, fingers)) {
        m_swipeConsumedByPlacement = true;
        m_swipeGestureActive = hasCompositorAction;
        m_wlPointerGestures.cancelActiveGesture(timeMs);
        return;
    }
    if (hasCompositorAction) {
        m_swipeGestureActive = true;
        return;
    }
    m_wlPointerGestures.sendSwipeBegin(timeMs, fingers);
}

void Compositor::injectPointerSwipeUpdate(std::uint32_t timeMs, double dx, double dy)
{
    const UserAct userActs(*this);
    notifyUserActivity();
    if (m_sessionLocked || m_pointerOverOverlay || m_interactiveGrab.kind != InteractiveGrabKind::None
        || m_wlDataDevice.isDragActive() || !std::isfinite(dx) || !std::isfinite(dy)) {
        return;
    }
    if (m_swipeConsumedByPlacement) {
        if (m_placementObserver.onPointerSwipeUpdate
            && m_placementObserver.onPointerSwipeUpdate(m_placementObserver.userData, timeMs, dx, dy)) {
            m_swipeAccumX += dx;
            m_swipeAccumY += dy;
            if (m_swipeGestureActive && m_swipeLockedAxis == 0u && m_swipeBufferedUpdates.size() < 64u) {
                m_swipeBufferedUpdates.push_back(BufferedSwipeEvent{timeMs, dx, dy});
            }
            m_wlPointerGestures.cancelActiveGesture(timeMs);
            return;
        }
        m_swipeConsumedByPlacement = false;
        if (m_swipeGestureActive) {
            m_wlPointerGestures.cancelActiveGesture(timeMs);
        }
    }
    if (m_swipeGestureActive) {
        if (m_swipeFired) {
            return;
        }
        constexpr double kAxisLockDeadzonePx = 12.0;
        m_swipeAccumX += dx;
        m_swipeAccumY += dy;
        const GestureConfig& gcfg = m_input.gestureConfig();
        const double effH = gcfg.invertHorizontal ? -m_swipeAccumX : m_swipeAccumX;
        const double effV = gcfg.invertVertical ? -m_swipeAccumY : m_swipeAccumY;

        bool justLocked = false;
        if (m_swipeLockedAxis == 0u) {
            if (m_swipeBufferedUpdates.size() < 64u) {
                m_swipeBufferedUpdates.push_back(BufferedSwipeEvent{timeMs, dx, dy});
            }
            if (std::hypot(m_swipeAccumX, m_swipeAccumY) < kAxisLockDeadzonePx) {
                return;
            }
            m_swipeLockedAxis = (std::abs(m_swipeAccumX) >= std::abs(m_swipeAccumY)) ? 1u : 2u;
            const bool lockedHorizontal = (m_swipeLockedAxis == 1u);
            m_swipeDirection = lockedHorizontal ? (effH >= 0.0 ? GestureDirection::Right : GestureDirection::Left)
                                                : (effV >= 0.0 ? GestureDirection::Down : GestureDirection::Up);
            justLocked = true;
        }

        const bool horizontal = (m_swipeLockedAxis == 1u);
        SwipeGestureAction act = SwipeGestureAction::None;
        if (m_swipeFingers == 3u) {
            act = horizontal ? gcfg.swipe3Horizontal : gcfg.swipe3Vertical;
        } else if (m_swipeFingers == 4u) {
            act = horizontal ? gcfg.swipe4Horizontal : gcfg.swipe4Vertical;
        }

        const CompositorGestureBind* const customBind =
            findGestureBind(gcfg, GestureKind::Swipe, m_swipeFingers, m_swipeDirection);

        const bool customOverview =
            customBind && customBind->command.empty() && isOverviewActionString(customBind->action);
        const bool builtInOverview = !customBind && (act == SwipeGestureAction::Overview);
        const bool axisOverview = customOverview || builtInOverview;
        const bool axisWs = !customBind
            && ((act == SwipeGestureAction::WorkspaceSwitch)
                || (m_workspaceStream.overviewActive && horizontal && act == SwipeGestureAction::ScrollingPan));

        if (!m_swipeOverviewInteractive && !axisOverview && !axisWs && !customBind) {
            m_swipeGestureActive = false;
            if (justLocked && !m_workspaceStream.overviewActive && !m_swipeBufferedUpdates.empty()) {
                replayBufferedSwipeToClient();
            } else {
                m_swipeBufferedUpdates.clear();
            }
            return;
        }
        m_swipeBufferedUpdates.clear();

        auto signedSwipeTravel = [&](GestureDirection d) noexcept -> double {
            switch (d) {
            case GestureDirection::Right:
                return effH;
            case GestureDirection::Left:
                return -effH;
            case GestureDirection::Down:
                return effV;
            case GestureDirection::Up:
                return -effV;
            case GestureDirection::None:
            case GestureDirection::In:
            case GestureDirection::Out:
            default:
                return 0.0;
            }
        };

        const double threshold = static_cast<double>(gcfg.swipeDistancePx);
        if (axisOverview || m_swipeOverviewInteractive) {
            if (!m_swipeOverviewInteractive && !m_swipeFired) {
                const bool canStart = customOverview
                    || (!m_workspaceStream.overviewActive
                            ? (horizontal ? (m_swipeDirection == GestureDirection::Right)
                                          : (m_swipeDirection == GestureDirection::Up))
                            : (horizontal ? (m_swipeDirection == GestureDirection::Left)
                                          : (m_swipeDirection == GestureDirection::Down)));
                if (!canStart) {
                    return;
                }
                m_swipeOverviewInteractive = true;
                m_swipeOverviewStartOpen = m_workspaceStream.overviewActive;
                m_wlPointerGestures.cancelActiveGesture(timeMs);
                beginOverviewInteractiveZoom();
            }
            if (m_swipeOverviewInteractive) {
                float progress = m_workspaceStream.overviewProgress;
                if (customOverview) {
                    const double dirTravel = signedSwipeTravel(m_swipeDirection);
                    const float norm = std::clamp(static_cast<float>(dirTravel / threshold), 0.0f, 1.0f);
                    progress = m_swipeOverviewStartOpen ? (1.0f - norm) : norm;
                } else if (!m_swipeOverviewStartOpen) {
                    const double openDelta = horizontal ? effH : -effV;
                    progress = std::clamp(static_cast<float>(openDelta / threshold), 0.0f, 1.0f);
                } else {
                    const double closeDelta = horizontal ? -effH : effV;
                    progress = std::clamp(1.0f - static_cast<float>(closeDelta / threshold), 0.0f, 1.0f);
                }
                updateOverviewInteractiveZoom(progress);
            }
            return;
        }

        const double dirTravel = signedSwipeTravel(m_swipeDirection);
        if (!m_swipeFired && dirTravel >= threshold) {
            m_swipeFired = true;
            m_wlPointerGestures.cancelActiveGesture(timeMs);
            if (customBind) {
                const std::string actionCopy = customBind->action;
                const std::vector<std::string> cmdCopy = customBind->command;
                m_input.invokeBindPayload(actionCopy, cmdCopy);
            } else if (axisWs) {
                WorkspaceDirection wsDir = WorkspaceDirection::Right;
                if (m_swipeDirection == GestureDirection::Left) {
                    wsDir = WorkspaceDirection::Left;
                } else if (m_swipeDirection == GestureDirection::Down) {
                    wsDir = WorkspaceDirection::Down;
                } else if (m_swipeDirection == GestureDirection::Up) {
                    wsDir = WorkspaceDirection::Up;
                }
                if (m_workspaceStream.overviewActive) {
                    navigateOverviewSelection(wsDir);
                } else {
                    (void)stepWorkspace(wsDir);
                }
            }
        }
        return;
    }
    m_wlPointerGestures.sendSwipeUpdate(timeMs, dx, dy);
}

void Compositor::injectPointerSwipeEnd(std::uint32_t timeMs, bool cancelled)
{
    const UserAct userActs(*this);
    notifyUserActivity(UserActivity::Other);
    const bool wasPlacement = m_swipeConsumedByPlacement;
    const bool wasCompositor = m_swipeGestureActive;
    const bool wasOverviewInteractive = m_swipeOverviewInteractive;
    const bool overviewStartOpen = m_swipeOverviewStartOpen;
    const std::uint8_t lockedAxis = m_swipeLockedAxis;
    const float curOverviewProgress = m_workspaceStream.overviewProgress;

    m_swipeConsumedByPlacement = false;
    // Keep m_swipeGestureActive set across onPointerSwipeEnd so placement's
    // replayBufferedSwipeToClients() stays suppressed when compositor owns an orthogonal action.
    const bool placementHandled = wasPlacement && m_placementObserver.onPointerSwipeEnd
        && m_placementObserver.onPointerSwipeEnd(m_placementObserver.userData, timeMs, cancelled);

    m_swipeGestureActive = false;
    m_swipeFired = false;
    m_swipeOverviewInteractive = false;
    m_swipeOverviewStartOpen = false;
    m_swipeLockedAxis = 0;
    m_swipeDirection = GestureDirection::None;

    if (placementHandled) {
        m_swipeFingers = 0;
        m_swipeBeginTimeMs = 0;
        m_swipeAccumX = 0.0;
        m_swipeAccumY = 0.0;
        m_swipeBufferedUpdates.clear();
        return;
    }
    if (wasOverviewInteractive) {
        m_swipeFingers = 0;
        m_swipeBeginTimeMs = 0;
        m_swipeAccumX = 0.0;
        m_swipeAccumY = 0.0;
        m_swipeBufferedUpdates.clear();
        const bool commitOpen = cancelled
            ? overviewStartOpen
            : (!overviewStartOpen ? (curOverviewProgress >= 0.5f) : (curOverviewProgress > 0.5f));
        endOverviewInteractiveZoom(commitOpen);
        m_wlPointerGestures.cancelActiveGesture(timeMs);
        return;
    }
    if (wasCompositor && lockedAxis == 0u && !m_workspaceStream.overviewActive) {
        replayBufferedSwipeToClient();
        m_swipeFingers = 0;
        m_swipeBeginTimeMs = 0;
        m_swipeAccumX = 0.0;
        m_swipeAccumY = 0.0;
        m_wlPointerGestures.sendSwipeEnd(timeMs, cancelled);
        return;
    }
    m_swipeFingers = 0;
    m_swipeBeginTimeMs = 0;
    m_swipeAccumX = 0.0;
    m_swipeAccumY = 0.0;
    m_swipeBufferedUpdates.clear();
    if (wasCompositor) {
        m_wlPointerGestures.cancelActiveGesture(timeMs);
        return;
    }
    m_wlPointerGestures.sendSwipeEnd(timeMs, cancelled);
}

void Compositor::injectPointerPinchBegin(std::uint32_t timeMs, std::uint32_t fingers)
{
    const UserAct userActs(*this);
    notifyUserActivity();
    m_input.cancelPendingModifierTap();
    if (m_swipeGestureActive || m_swipeConsumedByPlacement || m_swipeOverviewInteractive || m_pinchGestureActive
        || m_pinchConsumedByPlacement || m_pinchOverviewInteractive) {
        cancelActivePointerGestures(timeMs);
    }
    m_pinchGestureActive = false;
    m_pinchFired = false;
    m_pinchConsumedByPlacement = false;
    m_pinchOverviewInteractive = false;
    m_pinchOverviewStartOpen = false;
    m_pinchFingers = fingers;
    m_pinchBeginTimeMs = timeMs;
    m_pinchScale = 1.0;
    m_pinchDirection = GestureDirection::None;
    m_pinchBufferedUpdates.clear();

    const bool hardSuppressed = m_sessionLocked || m_pointerOverOverlay
        || m_interactiveGrab.kind != InteractiveGrabKind::None || isWorkspaceCubeActive()
        || isWorkspaceOverview3DActive() || m_wlDataDevice.isDragActive();
    if (hardSuppressed) {
        return;
    }
    const GestureConfig& gcfg = m_input.gestureConfig();
    const bool hasCustomPinch = hasAnyGestureBind(gcfg, GestureKind::Pinch, fingers);
    if (m_workspaceStream.overviewActive) {
        if (hasCustomPinch) {
            m_pinchGestureActive = true;
            m_wlPointerGestures.cancelActiveGesture(timeMs);
        }
        return;
    }
    if (isShortcutsInhibitedEffective()) {
        m_wlPointerGestures.sendPinchBegin(timeMs, fingers);
        return;
    }
    if (!hasCustomPinch && m_placementObserver.onPointerPinchBegin
        && m_placementObserver.onPointerPinchBegin(m_placementObserver.userData, timeMs, fingers)) {
        m_pinchConsumedByPlacement = true;
        m_wlPointerGestures.cancelActiveGesture(timeMs);
        return;
    }
    if (hasCustomPinch) {
        m_pinchGestureActive = true;
        return;
    }
    m_wlPointerGestures.sendPinchBegin(timeMs, fingers);
}

void Compositor::injectPointerPinchUpdate(std::uint32_t timeMs, double dx, double dy, double scale, double rotation)
{
    const UserAct userActs(*this);
    notifyUserActivity();
    if (m_sessionLocked || m_pointerOverOverlay || m_interactiveGrab.kind != InteractiveGrabKind::None
        || m_wlDataDevice.isDragActive() || !std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(scale)
        || !std::isfinite(rotation)) {
        return;
    }
    if (m_pinchConsumedByPlacement) {
        if (m_placementObserver.onPointerPinchUpdate
            && m_placementObserver.onPointerPinchUpdate(m_placementObserver.userData, timeMs, dx, dy, scale,
                                                        rotation)) {
            m_wlPointerGestures.cancelActiveGesture(timeMs);
            return;
        }
        m_pinchConsumedByPlacement = false;
    }
    if (m_pinchGestureActive) {
        if (m_pinchFired) {
            return;
        }
        constexpr double kPinchDeadzone = 0.05;
        m_pinchScale = scale;
        const double delta = scale - 1.0;
        bool justLocked = false;
        if (m_pinchDirection == GestureDirection::None) {
            if (m_pinchBufferedUpdates.size() < 64u) {
                m_pinchBufferedUpdates.push_back(BufferedPinchEvent{timeMs, dx, dy, scale, rotation});
            }
            if (std::abs(delta) < kPinchDeadzone) {
                return;
            }
            m_pinchDirection = (delta < 0.0) ? GestureDirection::In : GestureDirection::Out;
            justLocked = true;
        }
        const GestureConfig& gcfg = m_input.gestureConfig();
        const CompositorGestureBind* const customBind =
            findGestureBind(gcfg, GestureKind::Pinch, m_pinchFingers, m_pinchDirection);
        if (!m_pinchOverviewInteractive && !customBind) {
            m_pinchGestureActive = false;
            if (justLocked && !m_workspaceStream.overviewActive && !m_pinchBufferedUpdates.empty()) {
                replayBufferedPinchToClient();
            } else {
                m_pinchBufferedUpdates.clear();
            }
            return;
        }
        m_pinchBufferedUpdates.clear();

        const double dirTravel = (m_pinchDirection == GestureDirection::In) ? (1.0 - scale) : (scale - 1.0);
        const bool isOverview = customBind && customBind->command.empty() && isOverviewActionString(customBind->action);
        if (isOverview || m_pinchOverviewInteractive) {
            if (!m_pinchOverviewInteractive && !m_pinchFired) {
                m_pinchOverviewInteractive = true;
                m_pinchOverviewStartOpen = m_workspaceStream.overviewActive;
                m_wlPointerGestures.cancelActiveGesture(timeMs);
                beginOverviewInteractiveZoom();
            }
            if (m_pinchOverviewInteractive) {
                const double thresh = std::max(0.05, gcfg.pinchThreshold);
                const float norm = std::clamp(static_cast<float>(dirTravel / thresh), 0.0f, 1.0f);
                const float progress = m_pinchOverviewStartOpen ? (1.0f - norm) : norm;
                updateOverviewInteractiveZoom(progress);
            }
            return;
        }

        if (!m_pinchFired && dirTravel >= gcfg.pinchThreshold && customBind) {
            m_pinchFired = true;
            m_wlPointerGestures.cancelActiveGesture(timeMs);
            const std::string actionCopy = customBind->action;
            const std::vector<std::string> cmdCopy = customBind->command;
            m_input.invokeBindPayload(actionCopy, cmdCopy);
        }
        return;
    }
    m_wlPointerGestures.sendPinchUpdate(timeMs, dx, dy, scale, rotation);
}

void Compositor::injectPointerPinchEnd(std::uint32_t timeMs, bool cancelled)
{
    const UserAct userActs(*this);
    notifyUserActivity(UserActivity::Other);
    const bool wasPlacement = m_pinchConsumedByPlacement;
    const bool wasCompositor = m_pinchGestureActive;
    const bool wasOverviewInteractive = m_pinchOverviewInteractive;
    const bool overviewStartOpen = m_pinchOverviewStartOpen;
    const GestureDirection lockedDir = m_pinchDirection;
    const float curOverviewProgress = m_workspaceStream.overviewProgress;

    m_pinchConsumedByPlacement = false;
    m_pinchGestureActive = false;
    m_pinchFired = false;
    m_pinchOverviewInteractive = false;
    m_pinchOverviewStartOpen = false;
    m_pinchDirection = GestureDirection::None;

    if (wasPlacement && m_placementObserver.onPointerPinchEnd
        && m_placementObserver.onPointerPinchEnd(m_placementObserver.userData, timeMs, cancelled)) {
        m_pinchFingers = 0;
        m_pinchBeginTimeMs = 0;
        m_pinchScale = 1.0;
        m_pinchBufferedUpdates.clear();
        return;
    }
    if (wasOverviewInteractive) {
        m_pinchFingers = 0;
        m_pinchBeginTimeMs = 0;
        m_pinchScale = 1.0;
        m_pinchBufferedUpdates.clear();
        const bool commitOpen = cancelled
            ? overviewStartOpen
            : (!overviewStartOpen ? (curOverviewProgress >= 0.5f) : (curOverviewProgress > 0.5f));
        endOverviewInteractiveZoom(commitOpen);
        m_wlPointerGestures.cancelActiveGesture(timeMs);
        return;
    }
    if (wasCompositor && lockedDir == GestureDirection::None && !m_workspaceStream.overviewActive) {
        replayBufferedPinchToClient();
        m_pinchFingers = 0;
        m_pinchBeginTimeMs = 0;
        m_pinchScale = 1.0;
        m_wlPointerGestures.sendPinchEnd(timeMs, cancelled);
        return;
    }
    m_pinchFingers = 0;
    m_pinchBeginTimeMs = 0;
    m_pinchScale = 1.0;
    m_pinchBufferedUpdates.clear();
    if (wasCompositor) {
        m_wlPointerGestures.cancelActiveGesture(timeMs);
        return;
    }
    m_wlPointerGestures.sendPinchEnd(timeMs, cancelled);
}

void Compositor::injectPointerHoldBegin(std::uint32_t timeMs, std::uint32_t fingers)
{
    notifyUserActivity();
    m_input.cancelPendingModifierTap();
    if (pointerGesturesSuppressed()) {
        return;
    }
    if (m_placementObserver.onPointerHoldBegin
        && m_placementObserver.onPointerHoldBegin(m_placementObserver.userData, timeMs, fingers)) {
        m_wlPointerGestures.cancelActiveGesture(timeMs);
        return;
    }
    m_wlPointerGestures.sendHoldBegin(timeMs, fingers);
}

void Compositor::injectPointerHoldEnd(std::uint32_t timeMs, bool cancelled)
{
    notifyUserActivity(UserActivity::Other);
    if (m_placementObserver.onPointerHoldEnd
        && m_placementObserver.onPointerHoldEnd(m_placementObserver.userData, timeMs, cancelled)) {
        return;
    }
    m_wlPointerGestures.sendHoldEnd(timeMs, cancelled);
}

void Compositor::forwardPointerSwipeBeginToClients(std::uint32_t timeMs, std::uint32_t fingers)
{
    if (m_swipeGestureActive || pointerGesturesSuppressed()) {
        return;
    }
    m_wlPointerGestures.sendSwipeBegin(timeMs, fingers);
}

void Compositor::forwardPointerSwipeUpdateToClients(std::uint32_t timeMs, double dx, double dy)
{
    if (m_swipeGestureActive || m_sessionLocked || m_pointerOverOverlay) {
        return;
    }
    m_wlPointerGestures.sendSwipeUpdate(timeMs, dx, dy);
}

void Compositor::forwardPointerSwipeEndToClients(std::uint32_t timeMs, bool cancelled)
{
    if (m_swipeGestureActive) {
        return;
    }
    m_wlPointerGestures.sendSwipeEnd(timeMs, cancelled);
}

void Compositor::addTabletDevice(const TabletDeviceInfo& info)
{
    if (info.id != 0) {
        m_tabletDevices[info.id] = info;
    }
    m_wlTabletV2.addTablet(info);
}

void Compositor::removeTabletDevice(std::uint32_t tabletId)
{
    m_tabletDevices.erase(tabletId);
    m_wlTabletV2.removeTablet(tabletId);
}

void Compositor::addTabletTool(const TabletToolInfo& info)
{
    m_wlTabletV2.addTool(info);
}

void Compositor::removeTabletTool(std::uint32_t toolId)
{
    m_wlTabletV2.removeTool(toolId);
}

void Compositor::addTabletPad(const TabletPadInfo& info)
{
    if (info.id != 0) {
        m_padToTabletId[info.id] = info.tabletId;
    }
    m_wlTabletV2.addPad(info);
}

void Compositor::removeTabletPad(std::uint32_t padId)
{
    m_padToTabletId.erase(padId);
    m_wlTabletV2.removePad(padId);
}

RectI Compositor::resolveTabletTargetBounds(std::uint32_t tabletId) const noexcept
{
    const InputDeviceConfigs& cfgs = m_input.inputDeviceConfigs();
    std::string_view effectiveOutput = cfgs.tablet.outputName;
    if (tabletId != 0) {
        if (const auto it = m_tabletDevices.find(tabletId); it != m_tabletDevices.end()) {
            const ResolvedTouchTabletSettingsView resolved =
                resolveTouchTabletSettings(cfgs, "tablet", it->second.name, it->second.vendorId, it->second.productId);
            effectiveOutput = resolved.outputName;
        }
    }
    if (!effectiveOutput.empty()) {
        const OutputId targetOut = outputByName(effectiveOutput);
        if (const OutputHot* const oh = targetOut.isValid() ? m_outputs.hot(targetOut) : nullptr;
            oh && oh->enabled && !oh->logicalGeometry.isEmpty()) {
            return oh->logicalGeometry;
        }
    }

    std::int64_t minX = 0;
    std::int64_t minY = 0;
    std::int64_t maxX = 0;
    std::int64_t maxY = 0;
    bool any = false;
    m_outputs.forEach([&](OutputId, const OutputHot& oh, const OutputCold&) {
        if (!oh.enabled || oh.logicalGeometry.isEmpty()) {
            return;
        }
        if (!any) {
            minX = oh.logicalGeometry.x;
            minY = oh.logicalGeometry.y;
            maxX = oh.logicalGeometry.right64();
            maxY = oh.logicalGeometry.bottom64();
            any = true;
        } else {
            minX = std::min<std::int64_t>(minX, oh.logicalGeometry.x);
            minY = std::min<std::int64_t>(minY, oh.logicalGeometry.y);
            maxX = std::max<std::int64_t>(maxX, oh.logicalGeometry.right64());
            maxY = std::max<std::int64_t>(maxY, oh.logicalGeometry.bottom64());
        }
    });
    if (!any) {
        return RectI{0, 0, 1, 1};
    }
    return RectI::fromEdges(minX, minY, maxX, maxY);
}

TabletConfig Compositor::resolveTabletMapConfig(std::uint32_t tabletId, bool alreadyCalibrated,
                                                bool libinputLeftHandedApplied) const noexcept
{
    const InputDeviceConfigs& cfgs = m_input.inputDeviceConfigs();
    TabletConfig mapCfg;
    mapCfg.leftHanded = cfgs.tablet.leftHanded;
    mapCfg.rotationDegrees = cfgs.tablet.rotationDegrees;
    mapCfg.hasCalibrationMatrix = cfgs.tablet.hasCalibrationMatrix;
    mapCfg.calibrationMatrix = cfgs.tablet.calibrationMatrix;
    mapCfg.regionX = cfgs.tablet.regionX;
    mapCfg.regionY = cfgs.tablet.regionY;
    mapCfg.regionW = cfgs.tablet.regionW;
    mapCfg.regionH = cfgs.tablet.regionH;
    if (alreadyCalibrated) {
        mapCfg.hasCalibrationMatrix = true;
        mapCfg.calibrationMatrix = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
    } else {
        if (tabletId != 0) {
            if (const auto it = m_tabletDevices.find(tabletId); it != m_tabletDevices.end()) {
                const ResolvedTouchTabletSettingsView resolved = resolveTouchTabletSettings(
                    cfgs, "tablet", it->second.name, it->second.vendorId, it->second.productId);
                mapCfg.leftHanded = resolved.leftHanded;
                if (resolved.calibrationMatrix.has_value()) {
                    mapCfg.hasCalibrationMatrix = true;
                    mapCfg.calibrationMatrix = *resolved.calibrationMatrix;
                }
            }
        }
        if (libinputLeftHandedApplied) {
            mapCfg.leftHanded = false;
        }
    }
    return mapCfg;
}

void Compositor::syncTabletPadsFocusForTablet(std::uint32_t tabletId, SurfaceId surfaceId)
{
    for (const auto& [padId, linkedTablet] : m_padToTabletId) {
        if (linkedTablet == tabletId || linkedTablet == 0) {
            m_wlTabletV2.setPadFocus(padId, surfaceId);
        }
    }
}

void Compositor::injectTabletToolProximity(std::uint32_t toolId, std::uint32_t tabletId, bool inProximity, double normX,
                                           double normY, std::uint32_t timeMs, bool alreadyCalibrated,
                                           bool libinputLeftHandedApplied)
{
    notifyUserActivity(inProximity ? UserActivity::Input : UserActivity::Other);
    if (!inProximity) {
        m_wlTabletV2.sendToolProximityOut(toolId, timeMs);
        syncTabletPadsFocusForTablet(tabletId, SurfaceId{});
        return;
    }

    double gx = m_input.pointerX();
    double gy = m_input.pointerY();
    if (!m_input.tabletConfig().relativeMode) {
        if (!std::isfinite(normX) || !std::isfinite(normY)) {
            return;
        }
        const RectI targetBounds = resolveTabletTargetBounds(tabletId);
        const TabletConfig mapCfg = resolveTabletMapConfig(tabletId, alreadyCalibrated, libinputLeftHandedApplied);
        mapTabletNormalizedToGlobal(mapCfg, normX, normY, targetBounds, gx, gy);
    }
    if (!std::isfinite(gx) || !std::isfinite(gy)) {
        return;
    }
    clampPointerToOutputs(gx, gy);
    putPointerAt(gx, gy);
    m_workspaceStream.overviewKeyIsLast = false;
    syncSoftwareCursorPosition();

    double localX = 0.0;
    double localY = 0.0;
    ViewId hitView;
    TabGroupId tabGroup;
    ViewId tab;
    const SurfaceId hitSurf = surfaceAt(gx, gy, localX, localY, &hitView);
    if (hitSurf.isValid() && !tabIndicatorUnder(gx, gy, hitSurf, hitView, tabGroup, tab)) {
        m_wlTabletV2.sendToolProximityIn(toolId, tabletId, hitSurf, localX, localY);
        m_wlTabletV2.sendToolFrame(toolId, timeMs);
        syncTabletPadsFocusForTablet(tabletId, hitSurf);
    } else {
        m_wlTabletV2.sendToolProximityOut(toolId, timeMs);
        syncTabletPadsFocusForTablet(tabletId, SurfaceId{});
    }
}

void Compositor::injectTabletToolAxis(std::uint32_t toolId, std::uint32_t tabletId, const TabletToolAxisEvent& ev,
                                      bool alreadyCalibrated, bool libinputLeftHandedApplied)
{
    notifyUserActivity();
    if (ev.hasPosition) {
        double gx = m_input.pointerX();
        double gy = m_input.pointerY();
        if (m_input.tabletConfig().relativeMode) {
            if (!std::isfinite(ev.dx) || !std::isfinite(ev.dy)) {
                return;
            }
            gx += ev.dx;
            gy += ev.dy;
        } else {
            if (!std::isfinite(ev.normX) || !std::isfinite(ev.normY)) {
                return;
            }
            const RectI targetBounds = resolveTabletTargetBounds(tabletId);
            const TabletConfig mapCfg = resolveTabletMapConfig(tabletId, alreadyCalibrated, libinputLeftHandedApplied);
            mapTabletNormalizedToGlobal(mapCfg, ev.normX, ev.normY, targetBounds, gx, gy);
        }
        if (!std::isfinite(gx) || !std::isfinite(gy)) {
            return;
        }
        clampPointerToOutputs(gx, gy);
        putPointerAt(gx, gy);
        m_workspaceStream.overviewKeyIsLast = false;
        syncSoftwareCursorPosition();

        double localX = 0.0;
        double localY = 0.0;
        ViewId hitView;
        TabGroupId tabGroup;
        ViewId tab;
        const SurfaceId hitSurf = surfaceAt(gx, gy, localX, localY, &hitView);
        if (hitSurf.isValid() && !tabIndicatorUnder(gx, gy, hitSurf, hitView, tabGroup, tab)) {
            if (m_wlTabletV2.toolFocusSurface(toolId) != hitSurf) {
                m_wlTabletV2.sendToolProximityIn(toolId, tabletId, hitSurf, localX, localY);
                syncTabletPadsFocusForTablet(tabletId, hitSurf);
            } else {
                m_wlTabletV2.sendToolMotion(toolId, localX, localY);
            }
        } else {
            m_wlTabletV2.sendToolProximityOut(toolId, ev.timeMs);
            syncTabletPadsFocusForTablet(tabletId, SurfaceId{});
            return;
        }
    }

    if (ev.hasPressure) {
        m_wlTabletV2.sendToolPressure(toolId, ev.pressure);
    }
    if (ev.hasDistance) {
        m_wlTabletV2.sendToolDistance(toolId, ev.distance);
    }
    if (ev.hasTilt) {
        m_wlTabletV2.sendToolTilt(toolId, ev.tiltX, ev.tiltY);
    }
    if (ev.hasRotation) {
        m_wlTabletV2.sendToolRotation(toolId, ev.rotation);
    }
    if (ev.hasSlider) {
        m_wlTabletV2.sendToolSlider(toolId, ev.slider);
    }
    if (ev.hasWheel) {
        m_wlTabletV2.sendToolWheel(toolId, ev.wheelDegrees, ev.wheelClicks);
    }
    m_wlTabletV2.sendToolFrame(toolId, ev.timeMs);
}

void Compositor::injectTabletToolTip(std::uint32_t toolId, bool down, std::uint32_t timeMs)
{
    const UserAct userActs(*this);
    notifyUserActivity(down ? UserActivity::Input : UserActivity::Other);
    if (down) {
        m_workspaceStream.overviewKeyIsLast = false;
        m_input.cancelPendingModifierTap();
        double lx = 0.0;
        double ly = 0.0;
        ViewId hitView;
        const SurfaceId hitSurf = surfaceAt(m_input.pointerX(), m_input.pointerY(), lx, ly, &hitView);
        TabGroupId tabGroup;
        ViewId tab;
        if (tabIndicatorUnder(m_input.pointerX(), m_input.pointerY(), hitSurf, hitView, tabGroup, tab)) {
            // The pen has no surface here, as over a title bar. A tap shows the tab.
            const bool prevInPointerUpdate = std::exchange(m_inPointerFocusUpdate, true);
            (void)activateTabInGroup(tabGroup, tab);
            m_inPointerFocusUpdate = prevInPointerUpdate;
            hitView = tab;
        }
        if (!m_sessionLocked && hitView.isValid()) {
            if (m_input.raiseOnClick()) {
                raiseView(hitView);
            }
            const bool prevInPointerUpdate = std::exchange(m_inPointerFocusUpdate, true);
            focusView(hitView);
            m_inPointerFocusUpdate = prevInPointerUpdate;
        } else if (m_sessionLocked) {
            if (const SurfaceHot* const sh = m_surfaces.hot(hitSurf); sh && sh->role == SurfaceRole::SessionLock) {
                m_wlSeat.setKeyboardFocus(hitSurf);
            }
        }
        m_wlTabletV2.sendToolDown(toolId);
    } else {
        m_wlTabletV2.sendToolUp(toolId);
    }
    m_wlTabletV2.sendToolFrame(toolId, timeMs);
}

void Compositor::injectTabletToolButton(std::uint32_t toolId, std::uint32_t button, bool pressed, std::uint32_t timeMs)
{
    notifyUserActivity(pressed ? UserActivity::Input : UserActivity::Other);
    if (pressed) {
        m_input.cancelPendingModifierTap();
    }
    m_wlTabletV2.sendToolButton(toolId, button, pressed);
    m_wlTabletV2.sendToolFrame(toolId, timeMs);
}

void Compositor::injectTabletPadButton(std::uint32_t padId, std::uint32_t timeMs, std::uint32_t button, bool pressed)
{
    notifyUserActivity(pressed ? UserActivity::Input : UserActivity::Other);
    m_wlTabletV2.sendPadButton(padId, timeMs, button, pressed);
}

void Compositor::injectTabletPadRing(std::uint32_t padId, std::uint32_t groupIndex, std::uint32_t ringIndex,
                                     std::uint32_t source, double angleDegrees, bool stop, std::uint32_t timeMs)
{
    notifyUserActivity(stop ? UserActivity::Other : UserActivity::Input);
    m_wlTabletV2.sendPadRing(padId, groupIndex, ringIndex, source, angleDegrees, stop, timeMs);
}

void Compositor::injectTabletPadStrip(std::uint32_t padId, std::uint32_t groupIndex, std::uint32_t stripIndex,
                                      std::uint32_t source, double position, bool stop, std::uint32_t timeMs)
{
    notifyUserActivity(stop ? UserActivity::Other : UserActivity::Input);
    m_wlTabletV2.sendPadStrip(padId, groupIndex, stripIndex, source, position, stop, timeMs);
}

void Compositor::injectTabletPadModeSwitch(std::uint32_t padId, std::uint32_t groupIndex, std::uint32_t timeMs,
                                           std::uint32_t mode)
{
    notifyUserActivity();
    m_wlTabletV2.sendPadModeSwitch(padId, groupIndex, timeMs, mode);
}

// ── Touch screens & wl_touch routing ─────────────────────────────────────────

void Compositor::syncTouchSeatCapability()
{
    m_wlSeat.setHasTouchCapability(hasTouchCapability());
    notifyStateChanged(StatePart::Input);
}

bool Compositor::hasTouchCapability() const noexcept
{
    return !m_touchDevices.empty() || m_hostTouchCapable;
}

std::uint32_t Compositor::touchDeviceCount() const noexcept
{
    return static_cast<std::uint32_t>(m_touchDevices.size()) + (m_hostTouchCapable ? 1u : 0u);
}

void Compositor::addTouchDevice(const TouchDeviceInfo& info)
{
    if (info.id == 0) {
        return;
    }
    const auto it = std::ranges::find_if(m_touchDevices, [&info](const TouchDeviceInfo& d) {
        return d.id == info.id;
    });
    if (it != m_touchDevices.end()) {
        *it = info;
    } else {
        m_touchDevices.push_back(info);
    }
    syncTouchSeatCapability();
}

void Compositor::removeTouchDevice(std::uint32_t touchDeviceId)
{
    if (touchDeviceId == 0) {
        return;
    }
    cancelTouchesForDevice(touchDeviceId);
    const std::size_t removed = std::erase_if(m_touchDevices, [touchDeviceId](const TouchDeviceInfo& d) {
        return d.id == touchDeviceId;
    });
    if (removed > 0) {
        syncTouchSeatCapability();
    }
}

std::optional<TouchTargetKind> Compositor::touchTarget(std::int32_t touchId) const noexcept
{
    for (const ActiveTouchPoint& pt : m_activeTouchPoints) {
        if (pt.active && pt.id == touchId) {
            return pt.kind;
        }
    }
    return std::nullopt;
}

void Compositor::setVirtualTouchConnected(bool connected)
{
    if (connected) {
        TouchDeviceInfo info;
        info.id = kDefaultVirtualTouchDeviceId;
        info.sysname = "virtual-touch0";
        info.name = "Virtual Touch Screen";
        info.isVirtual = true;
        addTouchDevice(info);
    } else {
        removeTouchDevice(kDefaultVirtualTouchDeviceId);
    }
}

void Compositor::setHostTouchCapability(bool hasTouch)
{
    if (m_hostTouchCapable == hasTouch) {
        return;
    }
    m_hostTouchCapable = hasTouch;
    if (!hasTouch) {
        cancelTouchesForDevice(0);
    }
    syncTouchSeatCapability();
}

const TouchDeviceInfo* Compositor::findTouchDevice(std::uint32_t touchDeviceId) const noexcept
{
    if (touchDeviceId == 0) {
        return nullptr;
    }
    for (const TouchDeviceInfo& d : m_touchDevices) {
        if (d.id == touchDeviceId) {
            return &d;
        }
    }
    return nullptr;
}

OutputId Compositor::resolveTouchOutput(std::uint32_t touchDeviceId) const noexcept
{
    auto enabledOutputByName = [this](std::string_view name) noexcept -> OutputId {
        if (name.empty()) {
            return {};
        }
        const OutputId candidate = outputByName(name);
        if (const OutputHot* const oh = candidate.isValid() ? m_outputs.hot(candidate) : nullptr;
            oh && oh->enabled && !oh->logicalGeometry.isEmpty()) {
            return candidate;
        }
        return {};
    };

    const TouchDeviceInfo* const dev = findTouchDevice(touchDeviceId);
    const InputDeviceConfigs& cfgs = m_input.inputDeviceConfigs();

    // 1. Per-device input.devices[].outputName override (wins over global input.touch.outputName;
    //    an explicit empty "" override opts out of global input.touch.outputName).
    // 2. Global input.touch.outputName (when no per-device override explicitly sets outputName).
    std::string_view effectiveOutput = cfgs.touch.outputName;
    if (dev) {
        const ResolvedTouchTabletSettingsView resolved =
            resolveTouchTabletSettings(cfgs, "touch", dev->name, dev->vendorId, dev->productId);
        effectiveOutput = resolved.outputName;
    }
    if (const OutputId out = enabledOutputByName(effectiveOutput); out.isValid()) {
        return out;
    }

    // 3. Libinput/udev device output name.
    if (dev && !dev->udevOutputName.empty()) {
        if (const OutputId out = enabledOutputByName(dev->udevOutputName); out.isValid()) {
            return out;
        }
    }

    // 4. Focused output (active view), else primary enabled output, else first enabled output.
    if (const ViewId active = m_input.activeView(); active.isValid()) {
        if (const ViewHot* const vh = m_views.hot(active); vh && vh->output.isValid()) {
            if (const OutputHot* const oh = m_outputs.hot(vh->output);
                oh && oh->enabled && !oh->logicalGeometry.isEmpty()) {
                return vh->output;
            }
        }
    }
    OutputId firstEnabled;
    OutputId primaryEnabled;
    m_outputs.forEach([&](OutputId id, const OutputHot& oh, const OutputCold&) {
        if (!oh.enabled || oh.logicalGeometry.isEmpty()) {
            return;
        }
        if (!firstEnabled.isValid()) {
            firstEnabled = id;
        }
        if (oh.primary && !primaryEnabled.isValid()) {
            primaryEnabled = id;
        }
    });
    return primaryEnabled.isValid() ? primaryEnabled : firstEnabled;
}

bool Compositor::isSessionLockSurfaceTree(SurfaceId surfaceId) const noexcept
{
    SurfaceId cur = surfaceId;
    for (int depth = 0; depth < 64 && cur.isValid(); ++depth) {
        const SurfaceHot* const sh = m_surfaces.hot(cur);
        if (!sh) {
            return false;
        }
        if (sh->role == SurfaceRole::SessionLock) {
            return true;
        }
        if (!sh->subsurface.isValid()) {
            return false;
        }
        const SubsurfaceHot* const sub = m_subsurfaces.hot(sh->subsurface);
        if (!sub || !sub->parentSurface.isValid() || sub->parentSurface == cur) {
            return false;
        }
        cur = sub->parentSurface;
    }
    return false;
}

void Compositor::dismissGrabbedPopupsOutside(SurfaceId hitSurface)
{
    const SurfaceHot* const hitSh = hitSurface.isValid() ? m_surfaces.hot(hitSurface) : nullptr;
    const NodeId hitNode = hitSh ? hitSh->containerNode : NodeId{};
    std::vector<XdgPopupId> toDismiss;
    for (const XdgPopupId popId : m_xdgPopups.ids()) {
        const XdgPopupHot* const pop = m_xdgPopups.hot(popId);
        if (!pop || !pop->grabbed) {
            continue;
        }
        const SurfaceHot* const popSh = m_surfaces.hot(pop->surface);
        if (!popSh || !popSh->committed.mapped) {
            continue;
        }
        const bool insidePopup =
            hitNode.isValid() && (hitNode == popSh->containerNode || m_scene.isAncestor(popSh->containerNode, hitNode));
        if (!insidePopup) {
            toDismiss.push_back(popId);
        }
    }
    for (auto it = toDismiss.rbegin(); it != toDismiss.rend(); ++it) {
        if (XdgPopupHot* const pop = m_xdgPopups.hot(*it)) {
            const SurfaceId popSurf = pop->surface;
            pop->grabbed = false;
            m_xdgShell.sendPopupDone(*it);
            m_wlSeat.onSurfaceUnmapped(popSurf);
        }
    }
}

void Compositor::cancelActiveTouches(bool cancelTouchGrabs)
{
    std::array<wl_client*, MaxActiveTouchPoints> clients{};
    std::size_t clientCount = 0;
    bool hasTouchGrab = false;

    for (ActiveTouchPoint& pt : m_activeTouchPoints) {
        if (!pt.active) {
            continue;
        }
        if (pt.kind == TouchTargetKind::ClientSurface && pt.surface.isValid()) {
            if (wl_client* const c = m_wlSeat.clientForSurface(pt.surface)) {
                const bool seen =
                    std::any_of(clients.begin(), clients.begin() + static_cast<std::ptrdiff_t>(clientCount),
                                [c](wl_client* existing) {
                                    return existing == c;
                                });
                if (!seen && clientCount < clients.size()) {
                    clients[clientCount++] = c;
                }
            }
        } else if (pt.kind == TouchTargetKind::SsdButton && pt.view.isValid()) {
            if (ViewHot* const vh = m_views.hot(pt.view); vh && vh->pressedSsdButton == pt.ssdButton) {
                vh->pressedSsdButton = SsdButton::None;
                ++vh->titlebarCacheRevision;
                if (!vh->ssdBounds.isEmpty()) {
                    damageGlobalRect(vh->ssdBounds);
                }
            }
        } else if ((pt.kind == TouchTargetKind::SsdTitleBar || pt.kind == TouchTargetKind::SsdResize)
                   && m_interactiveGrab.kind != InteractiveGrabKind::None && m_interactiveGrab.isTouchGrab
                   && m_interactiveGrab.touchId == pt.id) {
            hasTouchGrab = true;
        }
        pt = ActiveTouchPoint{};
    }
    m_activeTouchCount = 0;
    m_overviewTouch = OverviewTouchState{};

    if (cancelTouchGrabs && hasTouchGrab && m_interactiveGrab.kind != InteractiveGrabKind::None
        && m_interactiveGrab.isTouchGrab) {
        endInteractiveGrab(/*cancelled=*/true, /*restorePointerFocus=*/false);
    }

    for (std::size_t i = 0; i < clientCount; ++i) {
        m_wlSeat.sendTouchCancelToClient(clients[i]);
    }
}

void Compositor::cancelTouchesForDevice(std::uint32_t touchDeviceId)
{
    std::array<wl_client*, MaxActiveTouchPoints> clients{};
    std::size_t clientCount = 0;
    bool cancelGrab = false;

    for (ActiveTouchPoint& pt : m_activeTouchPoints) {
        if (!pt.active || pt.deviceId != touchDeviceId) {
            continue;
        }
        if (pt.kind == TouchTargetKind::ClientSurface && pt.surface.isValid()) {
            if (wl_client* const c = m_wlSeat.clientForSurface(pt.surface)) {
                const bool seen =
                    std::any_of(clients.begin(), clients.begin() + static_cast<std::ptrdiff_t>(clientCount),
                                [c](wl_client* existing) {
                                    return existing == c;
                                });
                if (!seen && clientCount < clients.size()) {
                    clients[clientCount++] = c;
                }
            }
        } else if (pt.kind == TouchTargetKind::SsdButton && pt.view.isValid()) {
            if (ViewHot* const vh = m_views.hot(pt.view); vh && vh->pressedSsdButton == pt.ssdButton) {
                vh->pressedSsdButton = SsdButton::None;
                ++vh->titlebarCacheRevision;
                if (!vh->ssdBounds.isEmpty()) {
                    damageGlobalRect(vh->ssdBounds);
                }
            }
        } else if ((pt.kind == TouchTargetKind::SsdTitleBar || pt.kind == TouchTargetKind::SsdResize)
                   && m_interactiveGrab.kind != InteractiveGrabKind::None && m_interactiveGrab.isTouchGrab
                   && m_interactiveGrab.touchId == pt.id) {
            cancelGrab = true;
        } else if (pt.kind == TouchTargetKind::Overview && m_overviewTouch.active && m_overviewTouch.touchId == pt.id) {
            m_overviewTouch = OverviewTouchState{};
        }
        pt = ActiveTouchPoint{};
        if (m_activeTouchCount > 0) {
            --m_activeTouchCount;
        }
    }

    // wl_touch.cancel cancels all touch points for each affected client per Wayland spec,
    // so clear any remaining active touch points belonging to those clients too.
    if (clientCount > 0) {
        for (ActiveTouchPoint& pt : m_activeTouchPoints) {
            if (!pt.active || pt.kind != TouchTargetKind::ClientSurface || !pt.surface.isValid()) {
                continue;
            }
            wl_client* const c = m_wlSeat.clientForSurface(pt.surface);
            const bool affected = c
                && std::any_of(clients.begin(), clients.begin() + static_cast<std::ptrdiff_t>(clientCount),
                               [c](wl_client* existing) {
                                   return existing == c;
                               });
            if (affected) {
                pt = ActiveTouchPoint{};
                if (m_activeTouchCount > 0) {
                    --m_activeTouchCount;
                }
            }
        }
    }

    if (cancelGrab && m_interactiveGrab.kind != InteractiveGrabKind::None && m_interactiveGrab.isTouchGrab) {
        endInteractiveGrab(/*cancelled=*/true, /*restorePointerFocus=*/false);
    }

    for (std::size_t i = 0; i < clientCount; ++i) {
        m_wlSeat.sendTouchCancelToClient(clients[i]);
    }
}

void Compositor::onTouchSurfaceUnmapped(SurfaceId surfaceId, bool includeSsd)
{
    if (!surfaceId.isValid() || m_activeTouchCount == 0) {
        return;
    }
    const SurfaceHot* const unmappedSh = m_surfaces.hot(surfaceId);
    const NodeId unmappedNode = unmappedSh ? unmappedSh->containerNode : NodeId{};
    std::array<wl_client*, MaxActiveTouchPoints> cancelledClients{};
    std::size_t cancelledClientCount = 0;
    bool cancelGrab = false;

    auto recordCancelledClient = [&](wl_client* client) noexcept {
        if (!client) {
            return;
        }
        const bool seen = std::any_of(cancelledClients.begin(),
                                      cancelledClients.begin() + static_cast<std::ptrdiff_t>(cancelledClientCount),
                                      [client](wl_client* existing) {
                                          return existing == client;
                                      });
        if (!seen && cancelledClientCount < cancelledClients.size()) {
            cancelledClients[cancelledClientCount++] = client;
        }
    };

    for (ActiveTouchPoint& pt : m_activeTouchPoints) {
        if (!pt.active) {
            continue;
        }
        if (pt.kind == TouchTargetKind::ClientSurface && pt.surface.isValid()) {
            bool matches = (pt.surface == surfaceId);
            if (!matches && unmappedNode.isValid()) {
                if (const SurfaceHot* const ptSh = m_surfaces.hot(pt.surface); ptSh && ptSh->containerNode.isValid()) {
                    matches = m_scene.isAncestor(unmappedNode, ptSh->containerNode);
                }
            }
            if (matches) {
                wl_client* client = m_wlSeat.clientForSurface(pt.surface);
                if (!client) {
                    client = m_wlSeat.clientForSurface(surfaceId);
                }
                recordCancelledClient(client);
                pt = ActiveTouchPoint{};
                if (m_activeTouchCount > 0) {
                    --m_activeTouchCount;
                }
            }
        } else if (includeSsd
                   && (pt.kind == TouchTargetKind::SsdButton || pt.kind == TouchTargetKind::SsdTitleBar
                       || pt.kind == TouchTargetKind::SsdResize)
                   && pt.view.isValid()) {
            ViewHot* const vh = m_views.hot(pt.view);
            if (!vh || vh->surface == surfaceId) {
                if (pt.kind == TouchTargetKind::SsdButton && vh && vh->pressedSsdButton == pt.ssdButton) {
                    vh->pressedSsdButton = SsdButton::None;
                    ++vh->titlebarCacheRevision;
                    if (!vh->ssdBounds.isEmpty()) {
                        damageGlobalRect(vh->ssdBounds);
                    }
                }
                if ((pt.kind == TouchTargetKind::SsdTitleBar || pt.kind == TouchTargetKind::SsdResize)
                    && m_interactiveGrab.kind != InteractiveGrabKind::None && m_interactiveGrab.isTouchGrab
                    && m_interactiveGrab.touchId == pt.id) {
                    cancelGrab = true;
                }
                pt = ActiveTouchPoint{};
                if (m_activeTouchCount > 0) {
                    --m_activeTouchCount;
                }
            }
        }
    }

    if (cancelledClientCount > 0) {
        for (ActiveTouchPoint& pt : m_activeTouchPoints) {
            if (!pt.active || pt.kind != TouchTargetKind::ClientSurface || !pt.surface.isValid()) {
                continue;
            }
            wl_client* const c = m_wlSeat.clientForSurface(pt.surface);
            const bool affected = c
                && std::any_of(cancelledClients.begin(),
                               cancelledClients.begin() + static_cast<std::ptrdiff_t>(cancelledClientCount),
                               [c](wl_client* existing) {
                                   return existing == c;
                               });
            if (affected) {
                pt = ActiveTouchPoint{};
                if (m_activeTouchCount > 0) {
                    --m_activeTouchCount;
                }
            }
        }
        for (std::size_t i = 0; i < cancelledClientCount; ++i) {
            m_wlSeat.sendTouchCancelToClient(cancelledClients[i]);
        }
    }

    if (cancelGrab && m_interactiveGrab.kind != InteractiveGrabKind::None && m_interactiveGrab.isTouchGrab) {
        endInteractiveGrab(/*cancelled=*/true, /*restorePointerFocus=*/false);
    }
}

void Compositor::injectTouchDown(std::uint32_t timeMs, std::int32_t touchId, double normX, double normY,
                                 std::uint32_t touchDeviceId, bool alreadyCalibrated)
{
    if (!std::isfinite(normX) || !std::isfinite(normY) || touchId < 0) {
        return;
    }
    const OutputId targetOut = resolveTouchOutput(touchDeviceId);
    const OutputHot* const oh = targetOut.isValid() ? m_outputs.hot(targetOut) : nullptr;
    if (!oh || !oh->enabled || oh->logicalGeometry.isEmpty()) {
        notifyUserActivity(UserActivity::Input);
        return;
    }

    std::optional<std::array<float, 6>> calibMatrix;
    if (!alreadyCalibrated) {
        const InputDeviceConfigs& cfgs = m_input.inputDeviceConfigs();
        if (const TouchDeviceInfo* const dev = findTouchDevice(touchDeviceId)) {
            const ResolvedTouchTabletSettingsView resolved =
                resolveTouchTabletSettings(cfgs, "touch", dev->name, dev->vendorId, dev->productId);
            calibMatrix = resolved.calibrationMatrix;
        } else if (cfgs.touch.hasCalibrationMatrix) {
            calibMatrix = cfgs.touch.calibrationMatrix;
        }
    }

    double gx = 0.0;
    double gy = 0.0;
    mapTouchNormalizedToGlobal(calibMatrix, normX, normY, oh->transform, oh->logicalGeometry, gx, gy);
    injectTouchDownGlobal(timeMs, touchId, gx, gy, targetOut, touchDeviceId);
}

void Compositor::injectTouchMotion(std::uint32_t timeMs, std::int32_t touchId, double normX, double normY,
                                   std::uint32_t touchDeviceId, bool alreadyCalibrated)
{
    if (!std::isfinite(normX) || !std::isfinite(normY) || touchId < 0) {
        return;
    }
    const ActiveTouchPoint* existing = nullptr;
    for (const ActiveTouchPoint& pt : m_activeTouchPoints) {
        if (pt.active && pt.id == touchId) {
            existing = &pt;
            break;
        }
    }
    if (!existing) {
        notifyUserActivity(UserActivity::Input);
        return;
    }
    const std::uint32_t effDevId = touchDeviceId != 0 ? touchDeviceId : existing->deviceId;
    OutputId targetOut = existing->output;
    if (const OutputHot* const curOh = targetOut.isValid() ? m_outputs.hot(targetOut) : nullptr;
        !curOh || !curOh->enabled || curOh->logicalGeometry.isEmpty()) {
        targetOut = resolveTouchOutput(effDevId);
    }
    const OutputHot* const oh = targetOut.isValid() ? m_outputs.hot(targetOut) : nullptr;
    if (!oh || !oh->enabled || oh->logicalGeometry.isEmpty()) {
        notifyUserActivity(UserActivity::Input);
        return;
    }

    std::optional<std::array<float, 6>> calibMatrix;
    if (!alreadyCalibrated) {
        const InputDeviceConfigs& cfgs = m_input.inputDeviceConfigs();
        if (const TouchDeviceInfo* const dev = findTouchDevice(effDevId)) {
            const ResolvedTouchTabletSettingsView resolved =
                resolveTouchTabletSettings(cfgs, "touch", dev->name, dev->vendorId, dev->productId);
            calibMatrix = resolved.calibrationMatrix;
        } else if (cfgs.touch.hasCalibrationMatrix) {
            calibMatrix = cfgs.touch.calibrationMatrix;
        }
    }

    double gx = 0.0;
    double gy = 0.0;
    mapTouchNormalizedToGlobal(calibMatrix, normX, normY, oh->transform, oh->logicalGeometry, gx, gy);
    injectTouchMotionGlobal(timeMs, touchId, gx, gy);
}

void Compositor::injectTouchDownGlobal(std::uint32_t timeMs, std::int32_t touchId, double globalX, double globalY,
                                       OutputId targetOutput, std::uint32_t touchDeviceId)
{
    if (!std::isfinite(globalX) || !std::isfinite(globalY) || touchId < 0) {
        return;
    }
    const UserAct userActs(*this);
    notifyUserActivity(UserActivity::Input);
    m_workspaceStream.overviewKeyIsLast = false;
    m_input.cancelPendingModifierTap();

    // Ignore duplicate down for an already active touch slot.
    ActiveTouchPoint* freeSlot = nullptr;
    for (ActiveTouchPoint& pt : m_activeTouchPoints) {
        if (pt.active && pt.id == touchId) {
            return;
        }
        if (!pt.active && !freeSlot) {
            freeSlot = &pt;
        }
    }
    if (!freeSlot) {
        return;
    }

    if (!targetOutput.isValid()) {
        const RectI ptRect{static_cast<std::int32_t>(std::floor(globalX)),
                           static_cast<std::int32_t>(std::floor(globalY)), 1, 1};
        targetOutput = enabledOutputAt(ptRect, OutputId{});
    }

    ActiveTouchPoint& pt = *freeSlot;
    pt = ActiveTouchPoint{};
    pt.active = true;
    pt.id = touchId;
    pt.deviceId = touchDeviceId;
    pt.output = targetOutput;
    pt.globalX = globalX;
    pt.globalY = globalY;
    pt.startX = globalX;
    pt.startY = globalY;
    ++m_activeTouchCount;

    if (m_sessionLocked) {
        double lx = 0.0;
        double ly = 0.0;
        const SurfaceId hitSurf = surfaceAt(globalX, globalY, lx, ly);
        if (hitSurf.isValid() && isSessionLockSurfaceTree(hitSurf)) {
            if (const SurfaceHot* const sh = m_surfaces.hot(hitSurf); sh && sh->role == SurfaceRole::SessionLock) {
                m_wlSeat.setKeyboardFocus(hitSurf);
            }
            const std::uint32_t serial = m_wlSeat.sendTouchDown(hitSurf, timeMs, touchId, lx, ly);
            if (serial != 0) {
                pt.kind = TouchTargetKind::ClientSurface;
                pt.surface = hitSurf;
                pt.localX = lx;
                pt.localY = ly;
                pt.downSerial = serial;
            }
        }
        return;
    }

    if (m_interactiveGrab.kind != InteractiveGrabKind::None || m_wlDataDevice.isDragActive()) {
        return;
    }

    if (m_windowSwitch.active) {
        endWindowSwitch(false);
    }

    // Workspace overview / 3D overview / cube: never leak touches to underlying client surfaces.
    if (m_workspaceStream.overviewActive || m_workspaceStream.mode == WorkspaceStreamMode::Overview
        || isWorkspaceCubeActive() || isWorkspaceOverview3DActive()) {
        if (m_workspaceStream.overviewActive || m_workspaceStream.mode == WorkspaceStreamMode::Overview) {
            double layerLx = 0.0;
            double layerLy = 0.0;
            const SurfaceId layerSurf = topOrOverlayLayerSurfaceAt(globalX, globalY, layerLx, layerLy);
            if (layerSurf.isValid()) {
                (void)focusLayerSurface(layerSurf);
                if (!pt.active || pt.id != touchId) {
                    return;
                }
                const SurfaceHot* const layerSh = m_surfaces.hot(layerSurf);
                if (!layerSh || !layerSh->committed.mapped) {
                    return;
                }
                const std::uint32_t serial = m_wlSeat.sendTouchDown(layerSurf, timeMs, touchId, layerLx, layerLy);
                if (serial != 0) {
                    pt.kind = TouchTargetKind::ClientSurface;
                    pt.surface = layerSurf;
                    pt.localX = layerLx;
                    pt.localY = layerLy;
                    pt.downSerial = serial;
                }
                return;
            }
        }
        if (m_workspaceStream.overviewActive) {
            pt.kind = TouchTargetKind::Overview;
            m_workspaceStream.overviewShowsCursor = false;
            setOverviewControlsFocus({});
            damageAllOutputs();
            if (m_workspaceStream.overviewMenuView.isValid()) {
                closeOverviewMenu();
                return;
            }
            if (!m_overviewTouch.active) {
                OverviewHit hit = overviewHitAt(globalX, globalY);
                m_overviewTouch = OverviewTouchState{};
                m_overviewTouch.active = true;
                m_overviewTouch.touchId = touchId;
                m_overviewTouch.view = hit.view;
                m_overviewTouch.tab = hit.tab;
                m_overviewTouch.workspace = hit.workspace;
                m_overviewTouch.output = hit.output;
                m_overviewTouch.tag = std::move(hit.tag);
                m_overviewTouch.startsOnCard = hit.isCard;
                m_overviewTouch.arrow = hit.arrow;
                pt.view = hit.view;
            }
        }
        return;
    }

    double lx = 0.0;
    double ly = 0.0;
    ViewId hitView;
    const SurfaceId hitSurf = surfaceAt(globalX, globalY, lx, ly, &hitView);

    // Dismiss active grabbed XDG popups when touching outside them.
    dismissGrabbedPopupsOutside(hitSurf);

    // Compositor-drawn SSD title bar, buttons, and resize borders.
    if (m_interactiveGrab.kind == InteractiveGrabKind::None) {
        ViewId decView;
        const DecorationHitPart part = hitTestDecoration(globalX, globalY, decView);
        const bool decValid = (part != DecorationHitPart::None && decView.isValid()
                               && !isSurfaceAboveViewDecoration(hitSurf, hitView, decView));
        if (decValid) {
            if (const ViewHot* const dvh = m_views.hot(decView)) {
                m_wlSeat.recordPressFor(dvh->surface);
            }
            if (m_input.raiseOnClick()) {
                raiseView(decView);
            }
            {
                const bool prevInPointerUpdate = m_inPointerFocusUpdate;
                m_inPointerFocusUpdate = true;
                focusView(decView);
                m_inPointerFocusUpdate = prevInPointerUpdate;
            }
            if (!pt.active || pt.id != touchId || !isViewVisibleOnActiveWorkspace(decView)) {
                return;
            }

            if (const SsdButton btn = ssdButtonForHitPart(part); btn != SsdButton::None) {
                pt.kind = TouchTargetKind::SsdButton;
                pt.view = decView;
                pt.ssdButton = btn;
                if (ViewHot* const dvh = m_views.hot(decView)) {
                    dvh->pressedSsdButton = btn;
                    ++dvh->titlebarCacheRevision;
                    if (!dvh->ssdBounds.isEmpty()) {
                        damageGlobalRect(dvh->ssdBounds);
                    }
                }
                return;
            }
            if (part == DecorationHitPart::TitleBar) {
                if (beginInteractiveMoveInternal(decView, /*triggerButton=*/0, globalX, globalY, /*isTouchGrab=*/true,
                                                 touchId)) {
                    if (!pt.active || pt.id != touchId) {
                        endInteractiveGrab(/*cancelled=*/true, /*restorePointerFocus=*/false);
                        return;
                    }
                    pt.kind = TouchTargetKind::SsdTitleBar;
                    pt.view = decView;
                }
                return;
            }
            std::uint32_t edges = 0;
            switch (part) {
            case DecorationHitPart::ResizeTop:
                edges = XDG_TOPLEVEL_RESIZE_EDGE_TOP;
                break;
            case DecorationHitPart::ResizeBottom:
                edges = XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM;
                break;
            case DecorationHitPart::ResizeLeft:
                edges = XDG_TOPLEVEL_RESIZE_EDGE_LEFT;
                break;
            case DecorationHitPart::ResizeRight:
                edges = XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
                break;
            case DecorationHitPart::ResizeTopLeft:
                edges = XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT;
                break;
            case DecorationHitPart::ResizeTopRight:
                edges = XDG_TOPLEVEL_RESIZE_EDGE_TOP_RIGHT;
                break;
            case DecorationHitPart::ResizeBottomLeft:
                edges = XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_LEFT;
                break;
            case DecorationHitPart::ResizeBottomRight:
                edges = XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT;
                break;
            default:
                break;
            }
            if (edges != 0
                && beginInteractiveResizeInternal(decView, edges, /*triggerButton=*/0, globalX, globalY,
                                                  /*isTouchGrab=*/true, touchId)) {
                if (!pt.active || pt.id != touchId) {
                    endInteractiveGrab(/*cancelled=*/true, /*restorePointerFocus=*/false);
                    return;
                }
                pt.kind = TouchTargetKind::SsdResize;
                pt.view = decView;
            }
            return;
        }
    }

    if (!hitSurf.isValid()) {
        return;
    }

    // Focus/raise the touched client window or layer surface.
    if (hitView.isValid()) {
        if (m_input.raiseOnClick()) {
            raiseView(hitView);
        }
        const bool prevInPointerUpdate = m_inPointerFocusUpdate;
        m_inPointerFocusUpdate = true;
        focusView(hitView);
        m_inPointerFocusUpdate = prevInPointerUpdate;
    } else {
        (void)focusLayerSurface(hitSurf);
    }

    if (!pt.active || pt.id != touchId) {
        return;
    }
    if (m_sessionLocked || m_workspaceStream.overviewActive || m_workspaceStream.mode == WorkspaceStreamMode::Overview
        || isWorkspaceCubeActive() || isWorkspaceOverview3DActive()
        || (hitView.isValid() && !isViewVisibleOnActiveWorkspace(hitView))) {
        return;
    }

    // Re-check surface validity and local coordinates after focus/raise.
    const SurfaceHot* const sh = m_surfaces.hot(hitSurf);
    if (!sh || !sh->committed.mapped) {
        return;
    }
    const RectI surfRect = m_scene.globalGeometry(sh->contentNode);
    double surfGlobalX = globalX;
    double surfGlobalY = globalY;
    if (hitView.isValid() && hasActiveViewTransformers(hitView)) {
        double invX = globalX;
        double invY = globalY;
        if (inverseTransformSurfacePoint(hitView, sh->contentNode, globalX, globalY, invX, invY)) {
            surfGlobalX = invX;
            surfGlobalY = invY;
        }
    }
    const double finalLx = surfGlobalX - static_cast<double>(surfRect.x);
    const double finalLy = surfGlobalY - static_cast<double>(surfRect.y);

    const std::uint32_t serial = m_wlSeat.sendTouchDown(hitSurf, timeMs, touchId, finalLx, finalLy);
    if (serial != 0) {
        pt.kind = TouchTargetKind::ClientSurface;
        pt.surface = hitSurf;
        pt.view = hitView;
        pt.localX = finalLx;
        pt.localY = finalLy;
        pt.downSerial = serial;
    }
}

void Compositor::injectTouchMotionGlobal(std::uint32_t timeMs, std::int32_t touchId, double globalX, double globalY)
{
    if (!std::isfinite(globalX) || !std::isfinite(globalY) || touchId < 0) {
        return;
    }
    notifyUserActivity(UserActivity::Input);

    ActiveTouchPoint* activePt = nullptr;
    for (ActiveTouchPoint& pt : m_activeTouchPoints) {
        if (pt.active && pt.id == touchId) {
            activePt = &pt;
            break;
        }
    }
    if (!activePt) {
        return;
    }
    activePt->globalX = globalX;
    activePt->globalY = globalY;

    switch (activePt->kind) {
    case TouchTargetKind::ClientSurface: {
        const SurfaceHot* const sh = activePt->surface.isValid() ? m_surfaces.hot(activePt->surface) : nullptr;
        if (!sh || !sh->committed.mapped) {
            return;
        }
        const RectI surfRect = m_scene.globalGeometry(sh->contentNode);
        double surfGlobalX = globalX;
        double surfGlobalY = globalY;
        if (activePt->view.isValid() && hasActiveViewTransformers(activePt->view)) {
            double invX = globalX;
            double invY = globalY;
            if (inverseTransformSurfacePoint(activePt->view, sh->contentNode, globalX, globalY, invX, invY,
                                             /*mayBeOutside=*/true)) {
                surfGlobalX = invX;
                surfGlobalY = invY;
            }
        }
        activePt->localX = surfGlobalX - static_cast<double>(surfRect.x);
        activePt->localY = surfGlobalY - static_cast<double>(surfRect.y);
        m_wlSeat.sendTouchMotion(activePt->surface, timeMs, touchId, activePt->localX, activePt->localY);
        break;
    }
    case TouchTargetKind::SsdTitleBar:
    case TouchTargetKind::SsdResize: {
        if (m_interactiveGrab.kind != InteractiveGrabKind::None && m_interactiveGrab.isTouchGrab
            && m_interactiveGrab.touchId == touchId) {
            updateInteractiveGrabMotion(globalX, globalY);
        }
        break;
    }
    case TouchTargetKind::SsdButton:
    case TouchTargetKind::Overview:
    case TouchTargetKind::None:
    default:
        break;
    }
}

void Compositor::injectTouchUp(std::uint32_t timeMs, std::int32_t touchId)
{
    if (touchId < 0) {
        return;
    }
    const UserAct userActs(*this);
    notifyUserActivity(UserActivity::Other);

    ActiveTouchPoint* found = nullptr;
    for (ActiveTouchPoint& pt : m_activeTouchPoints) {
        if (pt.active && pt.id == touchId) {
            found = &pt;
            break;
        }
    }
    if (!found) {
        return;
    }
    const ActiveTouchPoint released = *found;
    *found = ActiveTouchPoint{};
    if (m_activeTouchCount > 0) {
        --m_activeTouchCount;
    }

    switch (released.kind) {
    case TouchTargetKind::ClientSurface: {
        if (released.surface.isValid()) {
            m_wlSeat.sendTouchUp(released.surface, timeMs, touchId);
        }
        break;
    }
    case TouchTargetKind::SsdButton: {
        if (ViewHot* const pvh = released.view.isValid() ? m_views.hot(released.view) : nullptr;
            pvh && pvh->pressedSsdButton == released.ssdButton) {
            pvh->pressedSsdButton = SsdButton::None;
            ++pvh->titlebarCacheRevision;
            if (!pvh->ssdBounds.isEmpty()) {
                damageGlobalRect(pvh->ssdBounds);
            }
        }
        if (!m_sessionLocked && released.view.isValid() && released.ssdButton != SsdButton::None) {
            ViewId relView;
            const DecorationHitPart relPart = hitTestDecoration(released.globalX, released.globalY, relView);
            if (relView == released.view && ssdButtonForHitPart(relPart) == released.ssdButton) {
                if (released.ssdButton == SsdButton::Close) {
                    closeView(released.view);
                } else if (released.ssdButton == SsdButton::Maximize) {
                    (void)setViewMaximized(released.view, !isViewMaximized(released.view));
                } else if (released.ssdButton == SsdButton::Minimize) {
                    (void)setViewMinimized(released.view, true);
                } else if (released.ssdButton == SsdButton::Pin) {
                    if (const ViewHot* const pvh2 = m_views.hot(released.view)) {
                        (void)setViewSticky(released.view, !pvh2->sticky);
                    }
                } else if (released.ssdButton == SsdButton::Shade) {
                    if (const ViewHot* const pvh2 = m_views.hot(released.view)) {
                        (void)setViewShaded(released.view, !pvh2->shaded);
                    }
                }
            }
        }
        break;
    }
    case TouchTargetKind::SsdTitleBar:
    case TouchTargetKind::SsdResize: {
        if (m_interactiveGrab.kind != InteractiveGrabKind::None && m_interactiveGrab.isTouchGrab
            && m_interactiveGrab.touchId == touchId) {
            endInteractiveGrab(/*cancelled=*/false, /*restorePointerFocus=*/false, timeMs);
        }
        break;
    }
    case TouchTargetKind::Overview: {
        if (m_overviewTouch.active && m_overviewTouch.touchId == touchId) {
            const OverviewTouchState tap = std::move(m_overviewTouch);
            m_overviewTouch = OverviewTouchState{};
            if (!m_sessionLocked && m_workspaceStream.overviewActive) {
                const double dragDist =
                    std::hypot(released.globalX - released.startX, released.globalY - released.startY);
                if (dragDist < OverviewDragState::kDragThresholdPx) {
                    if (!tap.tag.empty()) {
                        setWorkspaceOverview(false);
                        (void)toggleActiveTag(tap.tag, tap.output);
                    } else if (tap.startsOnCard) {
                        selectOverviewWorkspace(tap.workspace);
                    } else if (tap.arrow != 0) {
                        stepOverviewCards(tap.output, tap.arrow);
                    } else if (tap.workspace.isValid() && m_workspaces.alive(tap.workspace)) {
                        if (tap.view.isValid()) {
                            openFromOverview(tap.workspace, tap.output, m_views.alive(tap.tab) ? tap.tab : tap.view);
                        } else if (const OverviewHit hit = overviewHitAt(released.globalX, released.globalY);
                                   hit.hasEmptyZone() && hit.workspace == tap.workspace) {
                            placeInOverviewZone(hit.output, overviewSections(hit.output).selectedView, hit.zone);
                        } else {
                            dismissOverview();
                        }
                    } else {
                        dismissOverview();
                    }
                }
            }
        }
        break;
    }
    case TouchTargetKind::None:
    default:
        break;
    }
}

void Compositor::injectTouchFrame()
{
    m_wlSeat.sendTouchFrame();
}

void Compositor::injectTouchCancel()
{
    notifyUserActivity(UserActivity::Other);
    cancelActiveTouches(/*cancelTouchGrabs=*/true);
}

// ── Phase 13a: Tearing Control & Adaptive Sync (VRR) Policy ──────────────────

void Compositor::setSurfacePendingTearingHint(SurfaceId surfaceId, TearingHint hint)
{
    SurfaceCold* const sc = m_surfaces.cold(surfaceId);
    if (!sc) {
        return;
    }
    sc->pending.tearingHintChanged = true;
    sc->pending.tearingHint = hint;
}

void Compositor::setVrrMode(VrrMode mode)
{
    if (m_vrrMode == mode) {
        return;
    }
    const std::vector<OutputId> outputIds = m_outputs.ids();
    std::vector<std::pair<OutputId, bool>> beforeStates;
    beforeStates.reserve(outputIds.size());
    for (const OutputId oid : outputIds) {
        beforeStates.emplace_back(oid, resolveOutputAdaptiveSync(oid));
    }

    m_vrrMode = mode;
    syncOutputsAdaptiveSync();

    bool anyAdaptiveSyncChanged = false;
    for (const auto& [oid, prevVrr] : beforeStates) {
        const bool nextVrr = resolveOutputAdaptiveSync(oid);
        if (nextVrr != prevVrr) {
            anyAdaptiveSyncChanged = true;
            if (const OutputHot* const oh = m_outputs.hot(oid); oh && oh->bitIndex < 64) {
                m_outputDamageRings[oh->bitIndex].addDamage(oh->logicalGeometry);
                if (!isOutputHardwareSleeping(oid, *oh)) {
                    m_outputSchedulers[oh->bitIndex].markDamage();
                }
            }
        }
    }
    if (anyAdaptiveSyncChanged) {
        m_wlrOutputManagement.notifyOutputsChanged();
    }
    if (m_displayPolicyObserver.onDisplayPolicyChanged) {
        m_displayPolicyObserver.onDisplayPolicyChanged(m_displayPolicyObserver.userData);
    }
}

void Compositor::setAllowTearing(bool allow)
{
    if (m_allowTearing == allow) {
        return;
    }
    m_allowTearing = allow;
    if (m_displayPolicyObserver.onDisplayPolicyChanged) {
        m_displayPolicyObserver.onDisplayPolicyChanged(m_displayPolicyObserver.userData);
    }
}

void Compositor::scheduleCaptureTick(OutputId onlyOutput) noexcept
{
    if (onlyOutput.isValid()) {
        if (const OutputHot* const oh = m_outputs.hot(onlyOutput);
            oh && oh->enabled && oh->bitIndex < 64 && !isOutputHardwareSleeping(onlyOutput, *oh)) {
            m_outputSchedulers[oh->bitIndex].markDamage();
        }
        return;
    }
    for (const OutputId oid : m_outputs.ids()) {
        if (const OutputHot* const oh = m_outputs.hot(oid); oh && oh->enabled && oh->powerOn && oh->bitIndex < 64) {
            m_outputSchedulers[oh->bitIndex].markDamage();
        }
    }
}

bool Compositor::resolveOutputAdaptiveSync(OutputId outputId) const noexcept
{
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || !oh->enabled || !oh->powerOn) {
        return false;
    }
    if (!m_backend || !m_backend->supportsVrr(outputId)) {
        return false;
    }
    const VrrMode effectiveVrr = oh->vrrOverride.value_or(m_vrrMode);
    if (effectiveVrr == VrrMode::Off && !oh->adaptiveSync) {
        return false;
    }
    if (oh->adaptiveSync || effectiveVrr == VrrMode::On) {
        return true;
    }
    if (effectiveVrr == VrrMode::Fullscreen || effectiveVrr == VrrMode::OnDemand) {
        for (const ViewId vid : m_stackingOrder) {
            const ViewHot* const vh = m_views.hot(vid);
            if (!vh || !isViewVisibleOnActiveWorkspace(vid) || !isViewFullscreen(vid)) {
                continue;
            }
            if (vh->geometry.intersects(oh->logicalGeometry)) {
                return true;
            }
        }
    }
    return false;
}

void Compositor::beginOutputChanges() noexcept
{
    ++m_outputChangeDepth;
}

void Compositor::endOutputChanges() noexcept
{
    if (m_outputChangeDepth <= 0 || --m_outputChangeDepth > 0) {
        return;
    }
    keepOneOutputLit();
    reportOutputKeptOn();
    for (const OutputId id : std::exchange(m_appearedOutputs, {})) {
        returnViewsToOutput(id);
    }
    leaveOutputKeptOn();
    if (m_xwaylandOutputsPending) {
        m_xwaylandOutputsPending = false;
        notifyXwaylandOutputsChanged();
    }
}

void Compositor::notifyXwaylandOutputsChanged()
{
    if (m_outputChangeDepth > 0) {
        m_xwaylandOutputsPending = true;
        return;
    }
    if (m_xwaylandHooks.onOutputsChanged) {
        m_xwaylandHooks.onOutputsChanged(m_xwaylandHooks.userData);
    }
}

void Compositor::notifyOutputStateChanged(OutputId id)
{
    const OutputHot* const curHot = m_outputs.hot(id);
    const OutputCold* const curCold = m_outputs.cold(id);
    if (!curHot || !curCold) {
        return;
    }
    if (m_observer.onOutputUpdated) {
        m_observer.onOutputUpdated(m_observer.userData, id, *curHot, *curCold);
    }
    if (m_placementObserver.onOutputUpdated) {
        m_placementObserver.onOutputUpdated(m_placementObserver.userData, id, *curHot, *curCold);
    }
    if (m_scriptingObserver.onOutputProfileChanged && !m_shuttingDown) {
        m_scriptingObserver.onOutputProfileChanged(m_scriptingObserver.userData, id);
    }
}

bool Compositor::setOutputPrimary(OutputId id)
{
    OutputHot* const target = m_outputs.hot(id);
    if (!target) {
        return false;
    }
    bool changed = false;
    for (const OutputId oid : m_outputs.ids()) {
        if (OutputHot* const oh = m_outputs.hot(oid)) {
            const bool nextPrimary = (oid == id);
            if (oh->primary != nextPrimary) {
                oh->primary = nextPrimary;
                changed = true;
            }
        }
    }
    if (!changed) {
        return true;
    }
    if (m_displayPolicyObserver.onDisplayPolicyChanged) {
        m_displayPolicyObserver.onDisplayPolicyChanged(m_displayPolicyObserver.userData);
    }
    if (m_scriptingObserver.onOutputProfileChanged && !m_shuttingDown) {
        m_scriptingObserver.onOutputProfileChanged(m_scriptingObserver.userData, id);
    }
    return true;
}

OutputId Compositor::primaryOutput() const noexcept
{
    for (const OutputId oid : m_outputs.ids()) {
        if (const OutputHot* const oh = m_outputs.hot(oid); oh && oh->primary) {
            return oid;
        }
    }
    return {};
}

bool Compositor::setOutputMirror(OutputId id, OutputId sourceOutput)
{
    OutputHot* const target = m_outputs.hot(id);
    if (!target) {
        return false;
    }
    if (sourceOutput.isValid()) {
        if (sourceOutput == id || !m_outputs.alive(sourceOutput)) {
            return false;
        }
        // Reject mirror cycles (A -> B -> ... -> A) across the full active output set (fail closed).
        const std::size_t maxDepth = m_outputs.size();
        OutputId cursor = sourceOutput;
        for (std::size_t depth = 0; depth < maxDepth && cursor.isValid(); ++depth) {
            if (cursor == id) {
                return false;
            }
            const OutputHot* const ch = m_outputs.hot(cursor);
            cursor = ch ? ch->mirrorOf : OutputId{};
        }
        if (cursor.isValid()) {
            return false;
        }
    }
    if (target->mirrorOf == sourceOutput) {
        return true;
    }
    const std::int32_t prevX = target->logicalGeometry.x;
    const std::int32_t prevY = target->logicalGeometry.y;
    target->mirrorOf = sourceOutput;
    bool posChanged = false;
    if (sourceOutput.isValid()) {
        if (const OutputHot* const srcHot = m_outputs.hot(sourceOutput)) {
            posChanged = (srcHot->logicalGeometry.x != prevX || srcHot->logicalGeometry.y != prevY);
            (void)setOutputPosition(id, srcHot->logicalGeometry.x, srcHot->logicalGeometry.y);
        }
    }
    if (!posChanged) {
        notifyOutputStateChanged(id);
    }
    damageAllOutputs();
    return true;
}

bool Compositor::followsMirrorSource(OutputId id) const noexcept
{
    const OutputHot* const hot = m_outputs.hot(id);
    const OutputHot* const source = hot ? m_outputs.hot(hot->mirrorOf) : nullptr;
    return source && source->logicalGeometry.x == hot->logicalGeometry.x
        && source->logicalGeometry.y == hot->logicalGeometry.y;
}

bool Compositor::setOutputVrrMode(OutputId id, std::optional<VrrMode> mode)
{
    OutputHot* const oh = m_outputs.hot(id);
    if (!oh) {
        return false;
    }
    if (oh->vrrOverride == mode) {
        return true;
    }
    const bool prevVrr = resolveOutputAdaptiveSync(id);
    oh->vrrOverride = mode;
    syncOutputsAdaptiveSync();
    if (resolveOutputAdaptiveSync(id) != prevVrr) {
        if (oh->bitIndex < 64) {
            m_outputDamageRings[oh->bitIndex].addDamage(oh->logicalGeometry);
            if (!isOutputHardwareSleeping(id, *oh)) {
                m_outputSchedulers[oh->bitIndex].markDamage();
            }
        }
        m_wlrOutputManagement.notifyOutputsChanged();
    }
    if (m_displayPolicyObserver.onDisplayPolicyChanged) {
        m_displayPolicyObserver.onDisplayPolicyChanged(m_displayPolicyObserver.userData);
    }
    if (m_scriptingObserver.onOutputProfileChanged && !m_shuttingDown) {
        m_scriptingObserver.onOutputProfileChanged(m_scriptingObserver.userData, id);
    }
    return true;
}

bool Compositor::setOutputDirectScanout(OutputId id, std::optional<bool> enabled)
{
    OutputHot* const oh = m_outputs.hot(id);
    if (!oh) {
        return false;
    }
    if (oh->directScanoutOverride == enabled) {
        return true;
    }
    oh->directScanoutOverride = enabled;
    if (oh->bitIndex < 64) {
        m_outputDamageRings[oh->bitIndex].addDamage(oh->logicalGeometry);
        if (!isOutputHardwareSleeping(id, *oh)) {
            m_outputSchedulers[oh->bitIndex].markDamage();
        }
    }
    notifyOutputStateChanged(id);
    return true;
}

bool Compositor::setOutputVfrOverride(OutputId id, std::optional<bool> enabled)
{
    OutputHot* const oh = m_outputs.hot(id);
    if (!oh) {
        return false;
    }
    if (oh->vfrIdleOverride == enabled) {
        return true;
    }
    oh->vfrIdleOverride = enabled;
    notifyOutputStateChanged(id);
    return true;
}

bool Compositor::isIdleVfrAllowed() const noexcept
{
    const bool globalVfr = m_renderCompat.vfrIdle;
    bool hasEnabledOutput = false;
    bool allEnabledAllowVfr = true;
    m_outputs.forEach([&](OutputId, const OutputHot& oh, const OutputCold&) {
        if (!oh.enabled) {
            return;
        }
        hasEnabledOutput = true;
        if (!oh.vfrIdleOverride.value_or(globalVfr)) {
            allEnabledAllowVfr = false;
        }
    });
    return hasEnabledOutput ? allEnabledAllowVfr : globalVfr;
}

bool Compositor::setOutputColorManagement(OutputId id, float hdrMinLuminanceNits, float hdrMaxLuminanceNits,
                                          bool nightLightEnabled)
{
    OutputHot* const oh = m_outputs.hot(id);
    OutputCold* const oc = m_outputs.cold(id);
    if (!oh || !oc) {
        return false;
    }
    const float nextMinLum = (std::isfinite(hdrMinLuminanceNits) && hdrMinLuminanceNits >= 0.0f)
        ? std::clamp(hdrMinLuminanceNits, 0.0f, 100.0f)
        : oh->hdrMinLuminanceNits;
    const float nextMaxLum = (std::isfinite(hdrMaxLuminanceNits) && hdrMaxLuminanceNits >= 0.0f)
        ? std::clamp(hdrMaxLuminanceNits, 0.0f, 10000.0f)
        : oh->hdrMaxLuminanceNits;

    const bool hdrLumChanged = (std::abs(oh->hdrMinLuminanceNits - nextMinLum) >= 1e-4f)
        || (std::abs(oh->hdrMaxLuminanceNits - nextMaxLum) >= 1e-4f);
    const bool nightLightChanged = (oh->nightLightEnabled != nightLightEnabled);
    const bool changed = hdrLumChanged || nightLightChanged;
    if (!changed) {
        return true;
    }
    oh->hdrMinLuminanceNits = nextMinLum;
    oh->hdrMaxLuminanceNits = nextMaxLum;
    oh->nightLightEnabled = nightLightEnabled;
    if (nightLightChanged) {
        if (m_backend && m_backend->supportsHardwareGamma(id)) {
            if (nightLightEnabled && !oc->gammaRed.empty()) {
                (void)m_backend->setOutputGammaLut(id, oc->gammaRed, oc->gammaGreen, oc->gammaBlue);
            } else {
                (void)m_backend->setOutputGammaLut(id, {}, {}, {});
            }
        }
        ++oh->gammaGeneration;
        if (oh->gammaGeneration == 0) {
            oh->gammaGeneration = 1;
        }
        if (oh->bitIndex < 64) {
            m_outputDamageRings[oh->bitIndex].invalidateAll();
        }
    }
    if (oh->hdrEnabled && hdrLumChanged) {
        oh->colorDescription =
            makeHdrPqImageDescription(oh->hdrMaxLuminanceNits, oh->hdrMaxFallNits, oh->hdrMinLuminanceNits,
                                      oh->sdrBrightnessNits, m_wpColorManagement.allocateIdentity());
        if (m_backend && m_backend->supportsHdr(id)) {
            if (m_backend->setOutputHdr(id, true, oh->colorDescription)) {
                std::erase(m_outputsRefusedHdr, id);
            }
        }
        m_wpColorManagement.notifyOutputImageDescriptionChanged(id, oh->colorDescription.identity);
        m_outputManager.notifyOutputUpdated(id);
        invalidateOutputBuffers(id);
    }
    if (oh->bitIndex < 64) {
        m_outputDamageRings[oh->bitIndex].addDamage(oh->logicalGeometry);
        if (!isOutputHardwareSleeping(id, *oh)) {
            m_outputSchedulers[oh->bitIndex].markDamage();
        }
    }
    notifyOutputStateChanged(id);
    return true;
}

OutputModeInfo Compositor::preferredOutputMode(OutputId id) const
{
    if (const OutputCold* const oc = m_outputs.cold(id)) {
        if (const auto preferred = std::ranges::find_if(oc->modes, &OutputModeInfo::preferred);
            preferred != oc->modes.end()) {
            return *preferred;
        }
    }
    const OutputHot* const oh = m_outputs.hot(id);
    return oh ? OutputModeInfo{oh->pixelWidth, oh->pixelHeight, oh->refreshMilliHz, false} : OutputModeInfo{};
}

OutputModeInfo Compositor::outputModeFor(OutputId id, std::int32_t width, std::int32_t height,
                                         std::int32_t refreshMilliHz) const
{
    if (!m_backend || !m_outputs.alive(id)) {
        return OutputModeInfo{width, height, refreshMilliHz, false};
    }
    if (width > 0 && height > 0) {
        if (const auto mode = m_backend->findOutputMode(id, width, height, refreshMilliHz)) {
            return *mode;
        }
    }
    return preferredOutputMode(id);
}

std::int32_t Compositor::outputRefreshFor(OutputId id, std::int32_t width, std::int32_t height,
                                          std::int32_t refreshMilliHz) const
{
    const std::optional<OutputModeInfo> mode =
        m_backend ? m_backend->findOutputMode(id, width, height, refreshMilliHz) : std::nullopt;
    return mode ? mode->refreshMilliHz : refreshMilliHz;
}

bool Compositor::addCustomOutputMode(OutputId id, std::int32_t width, std::int32_t height, std::int32_t refreshMilliHz)
{
    OutputCold* const oc = m_outputs.cold(id);
    if (!oc || width < 320 || height < 200 || width > 16384 || height > 16384 || refreshMilliHz < 1000
        || refreshMilliHz > 1000000) {
        return false;
    }
    if (m_backend) {
        // A mode in the list that the hardware cannot show only gives an error when somebody selects it.
        const std::optional<OutputModeInfo> mode = m_backend->findOutputMode(id, width, height, refreshMilliHz);
        if (!mode || !isNearRefresh(mode->refreshMilliHz, refreshMilliHz)) {
            return false;
        }
        refreshMilliHz = mode->refreshMilliHz;
    }
    for (const OutputModeInfo& m : oc->modes) {
        if (m.width == width && m.height == height && m.refreshMilliHz == refreshMilliHz) {
            return true;
        }
    }
    oc->modes.push_back(OutputModeInfo{width, height, refreshMilliHz, /*preferred=*/false, /*isCustom=*/true});
    m_wlrOutputManagement.notifyOutputsChanged();
    notifyOutputStateChanged(id);
    notifyXwaylandOutputsChanged();
    return true;
}

std::uint32_t Compositor::effectiveFocusFadeMs() const noexcept
{
    return (m_windowBehavior.inactiveDimStrength > 0.001f)
        ? std::max(m_decorationStyle.focusFadeMs, m_windowBehavior.inactiveDimDurationMs)
        : m_decorationStyle.focusFadeMs;
}

bool Compositor::tryHandleTitlebarWheel(double vertValue)
{
    if (m_sessionLocked || m_wlSeat.isPointerLocked() || m_interactiveGrab.kind != InteractiveGrabKind::None
        || m_wlDataDevice.isDragActive() || !std::isfinite(vertValue) || std::abs(vertValue) <= 1e-6) {
        return false;
    }
    const TitlebarAction wheelAct =
        (vertValue < 0.0) ? m_windowBehavior.titlebarWheelUp : m_windowBehavior.titlebarWheelDown;
    if (wheelAct == TitlebarAction::None) {
        return false;
    }
    ViewId wheelView;
    const DecorationHitPart part = hitTestDecoration(m_input.pointerX(), m_input.pointerY(), wheelView);
    if (part != DecorationHitPart::TitleBar || !wheelView.isValid()) {
        return false;
    }
    double lx = 0.0;
    double ly = 0.0;
    ViewId hitV;
    const SurfaceId hitS = surfaceAt(m_input.pointerX(), m_input.pointerY(), lx, ly, &hitV);
    TabGroupId indicatorGroup;
    ViewId indicatorTab;
    if (isSurfaceAboveViewDecoration(hitS, hitV, wheelView)
        || tabIndicatorUnder(m_input.pointerX(), m_input.pointerY(), hitS, hitV, indicatorGroup, indicatorTab)) {
        return false;
    }
    executeTitlebarAction(wheelView, wheelAct);
    return true;
}

void Compositor::setWindowBehaviorConfig(const WindowBehaviorConfig& config)
{
    WindowBehaviorConfig next = config;
    next.resizeBorderPx = std::clamp<std::int32_t>(next.resizeBorderPx, 0, 32);
    next.snapResistancePx = std::clamp<std::int32_t>(next.snapResistancePx, 0, 64);
    next.inactiveDimStrength =
        std::isfinite(next.inactiveDimStrength) ? std::clamp(next.inactiveDimStrength, 0.0f, 0.85f) : 0.0f;
    next.inactiveDimDurationMs = std::min<std::uint32_t>(next.inactiveDimDurationMs, 2000u);
    if (m_windowBehavior == next) {
        return;
    }
    m_windowBehavior = next;
    for (const ViewId vid : m_views.ids()) {
        syncViewInactiveDim(vid);
    }
}

void Compositor::executeTitlebarAction(ViewId viewId, TitlebarAction action)
{
    const ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->mapped) {
        return;
    }
    switch (action) {
    case TitlebarAction::Maximize:
        (void)setViewMaximized(viewId, !isViewMaximized(viewId));
        break;
    case TitlebarAction::Shade:
        (void)setViewShaded(viewId, !vh->shaded);
        break;
    case TitlebarAction::Minimize:
        (void)setViewMinimized(viewId, true);
        break;
    case TitlebarAction::Close:
        closeView(viewId);
        break;
    case TitlebarAction::Pin:
        (void)setViewSticky(viewId, !vh->sticky);
        break;
    case TitlebarAction::Lower:
        lowerView(viewId);
        break;
    case TitlebarAction::ToggleFullscreen:
        (void)setViewFullscreen(viewId, !isViewFullscreen(viewId));
        break;
    case TitlebarAction::None:
    default:
        break;
    }
}

void Compositor::syncViewInactiveDim(ViewId viewId)
{
    ViewHot* const vh = m_views.hot(viewId);
    if (!vh || !vh->viewRootNode.isValid() || !m_scene.isAlive(vh->viewRootNode)) {
        return;
    }
    const bool isActive = (m_input.activeView() == viewId);
    const float focusVal = std::clamp(vh->focusFadeActive ? vh->focusFade : (isActive ? 1.0f : 0.0f), 0.0f, 1.0f);
    const float alpha = (1.0f - focusVal) * m_windowBehavior.inactiveDimStrength;
    const bool showDim = vh->mapped && !vh->shaded && !isViewFullscreen(viewId) && alpha > 0.001f
        && vh->geometry.width > 0 && vh->geometry.height > 0;
    // This function runs on every commit of the toplevel. Damage the view only when the dim changes.
    if (!showDim) {
        const bool wasShown = vh->inactiveDimKey.shown;
        vh->inactiveDimKey = InactiveDimKey{};
        if (vh->ssdDimOverlayNode.isValid() && m_scene.isAlive(vh->ssdDimOverlayNode)) {
            m_scene.setEnabled(vh->ssdDimOverlayNode, false);
            if (wasShown && !vh->geometry.isEmpty()) {
                damageGlobalRect(vh->geometry);
            }
        }
        return;
    }
    if (!vh->ssdDimOverlayNode.isValid() || !m_scene.isAlive(vh->ssdDimOverlayNode)) {
        vh->ssdDimOverlayNode = m_scene.createNode(NodeKind::Rect, vh->viewRootNode, "inactive-dim-overlay");
        m_scene.setView(vh->ssdDimOverlayNode, viewId);
    }
    std::array<std::uint16_t, 4> dimRadii{0, 0, 0, 0};
    std::int32_t dimReach = 0;
    const bool maximized = isViewMaximized(viewId);
    const bool showSsd = vh->serverDecorations && m_decorationStyle.enabled && !vh->noBorder && !maximized;
    if (showSsd) {
        const std::int32_t tbH = m_decorationStyle.resolvedTitleBarHeight();
        const auto radii =
            m_decorationStyle.resolvedBorder(vh->borderRule, isViewTiled(viewId), /*active=*/false, maximized)
                .frameRadii;
        dimRadii = contentCornerRadii(radii, tbH);
        dimReach = -tbH;
    }
    m_scene.raiseToTop(vh->ssdDimOverlayNode);
    m_scene.setGeometry(vh->ssdDimOverlayNode, RectI{0, 0, vh->geometry.width, vh->geometry.height});
    m_scene.setCornerRadii(vh->ssdDimOverlayNode, dimRadii, dimReach);
    m_scene.setColor(vh->ssdDimOverlayNode, {0.0f, 0.0f, 0.0f, alpha});
    m_scene.setOpaque(vh->ssdDimOverlayNode, false);
    m_scene.setEnabled(vh->ssdDimOverlayNode, true);
    const InactiveDimKey dimKey{.geometry = vh->geometry, .radii = dimRadii, .alpha = alpha, .shown = true};
    if (dimKey != vh->inactiveDimKey) {
        vh->inactiveDimKey = dimKey;
        damageGlobalRect(vh->geometry);
    }
}

bool Compositor::shouldAllowAsyncFlip(OutputId outputId, SurfaceId directScanoutSurface) const noexcept
{
    if (!m_allowTearing || m_sessionLocked || !m_backend || !m_backend->supportsAsyncPageFlip()) {
        return false;
    }
    const OutputHot* const oh = m_outputs.hot(outputId);
    if (!oh || !oh->enabled || !oh->powerOn) {
        return false;
    }
    if (directScanoutSurface.isValid()) {
        const SurfaceHot* const sh = m_surfaces.hot(directScanoutSurface);
        return sh && sh->committed.mapped && sh->committed.tearingHint == TearingHint::Async;
    }
    // Disallow composed tearing while any mapped top or overlay layer surface covers this output.
    bool hasTopOrOverlay = false;
    m_layerSurfaces.forEach([&](LayerSurfaceId, const LayerSurfaceHot& lh, const LayerSurfaceCold&) {
        if (hasTopOrOverlay || lh.layer < 2u || !lh.surface.isValid()) {
            return;
        }
        const SurfaceHot* const sh = m_surfaces.hot(lh.surface);
        if (!sh || !sh->committed.mapped) {
            return;
        }
        if (lh.output == outputId || m_scene.globalGeometry(sh->contentNode).intersects(oh->logicalGeometry)) {
            hasTopOrOverlay = true;
        }
    });
    if (hasTopOrOverlay) {
        return false;
    }
    // Only allow composed tearing when the TOPMOST visible mapped view intersecting the output
    // is fullscreen and explicitly committed TearingHint::Async.
    for (auto it = m_stackingOrder.rbegin(); it != m_stackingOrder.rend(); ++it) {
        const ViewId vid = *it;
        const ViewHot* const vh = m_views.hot(vid);
        if (!vh || !isViewVisibleOnActiveWorkspace(vid) || !vh->surface.isValid()) {
            continue;
        }
        if (!vh->geometry.intersects(oh->logicalGeometry) || !isViewShownOn(vid, *oh)) {
            continue;
        }
        if (!isViewFullscreen(vid)) {
            return false;
        }
        const SurfaceHot* const sh = m_surfaces.hot(vh->surface);
        return sh && sh->committed.mapped && sh->committed.tearingHint == TearingHint::Async;
    }
    return false;
}

void Compositor::syncOutputsAdaptiveSync()
{
    if (!m_backend) {
        return;
    }
    for (const OutputId oid : m_outputs.ids()) {
        const bool wantVrr = resolveOutputAdaptiveSync(oid);
        (void)m_backend->setOutputAdaptiveSync(oid, wantVrr);
    }
}

void Compositor::setSurfacePendingColorDescription(SurfaceId surfaceId, const ColorImageDescription& desc,
                                                   RenderIntent intent)
{
    if (SurfaceCold* const sc = m_surfaces.cold(surfaceId)) {
        sc->pending.colorDescriptionChanged = true;
        sc->pending.hasColorDescription = true;
        sc->pending.colorDescription = desc;
        sc->pending.renderIntent = intent;
    }
}

void Compositor::clearSurfacePendingColorDescription(SurfaceId surfaceId)
{
    if (SurfaceCold* const sc = m_surfaces.cold(surfaceId)) {
        sc->pending.colorDescriptionChanged = true;
        sc->pending.hasColorDescription = false;
        sc->pending.colorDescription = makeDefaultSdrImageDescription(80.0f, 1);
        sc->pending.renderIntent = RenderIntent::Perceptual;
    }
}

void Compositor::setSurfacePendingColorRepresentation(SurfaceId surfaceId, const ColorRepresentationState& state)
{
    if (SurfaceCold* const sc = m_surfaces.cold(surfaceId)) {
        sc->pending.colorRepresentationChanged = true;
        sc->pending.colorRepresentation = state;
    }
}

OutputId Compositor::preferredOutputForSurface(SurfaceId surfaceId) const noexcept
{
    if (const SurfaceHot* const sh = m_surfaces.hot(surfaceId)) {
        if (sh->committed.primaryOutput.isValid() && m_outputs.hot(sh->committed.primaryOutput) != nullptr) {
            return sh->committed.primaryOutput;
        }
    }
    for (const OutputId oid : m_outputs.ids()) {
        if (const OutputHot* const oh = m_outputs.hot(oid); oh && oh->enabled) {
            return oid;
        }
    }
    return {};
}

ColorImageDescription Compositor::preferredColorDescriptionForSurface(SurfaceId surfaceId) const noexcept
{
    const OutputId oid = preferredOutputForSurface(surfaceId);
    if (const OutputHot* const oh = m_outputs.hot(oid)) {
        return oh->colorDescription;
    }
    return m_fallbackSdrColorDesc;
}

void Compositor::syncBackendOutputHdr(OutputId id)
{
    OutputHot* const oh = m_outputs.hot(id);
    const OutputCold* const oc = m_outputs.cold(id);
    if (!oh || !oc || !m_backend) {
        return;
    }
    if (m_backend->supportsHdr(id)) {
        oh->hdrCapable = true;
    }
    if (!oh->hdrEnabled) {
        if (m_globalHdrEnabled && oh->hdrCapable) {
            (void)setOutputHdr(id, true);
        }
        return;
    }
    if (!m_backend->supportsHdr(id) || !m_backend->setOutputHdr(id, true, oh->colorDescription)) {
        showInSdr(id);
        return;
    }
    std::erase(m_outputsRefusedHdr, id);
}

void Compositor::onBackendHdrRefused(OutputId id)
{
    if (!std::ranges::contains(m_outputsRefusedHdr, id)) {
        m_outputsRefusedHdr.push_back(id);
    }
}

void Compositor::showInSdr(OutputId id)
{
    OutputHot* const oh = m_outputs.hot(id);
    const OutputCold* const oc = m_outputs.cold(id);
    if (!oh || !oc || !oh->hdrEnabled) {
        return;
    }
    oh->hdrEnabled = false;
    if (m_unconfirmedOutputs) {
        // The user did not choose this. When nobody confirms the change, the HDR from before comes back with the old
        // mode.
        const auto applied = std::ranges::find(m_unconfirmedOutputs->applied, id, &OutputState::output);
        if (applied != m_unconfirmedOutputs->applied.end()) {
            applied->hdr = false;
        }
    }
    oh->colorDescription =
        makeDefaultSdrImageDescription(oh->sdrBrightnessNits, m_wpColorManagement.allocateIdentity());
    m_wpColorManagement.notifyOutputImageDescriptionChanged(id, oh->colorDescription.identity);
    m_outputManager.notifyOutputUpdated(id);
    invalidateOutputBuffers(id);
    if (m_observer.onOutputUpdated) {
        m_observer.onOutputUpdated(m_observer.userData, id, *oh, *oc);
    }
    if (m_placementObserver.onOutputUpdated) {
        m_placementObserver.onOutputUpdated(m_placementObserver.userData, id, *oh, *oc);
    }
}

bool Compositor::setOutputHdr(OutputId id, bool enabled)
{
    OutputHot* const oh = m_outputs.hot(id);
    const OutputCold* const oc = m_outputs.cold(id);
    if (!oh || !oc) {
        return false;
    }
    if (enabled && !oh->hdrCapable) {
        return false;
    }
    if (oh->hdrEnabled == enabled) {
        return true;
    }
    const ColorImageDescription nextDesc = enabled
        ? makeHdrPqImageDescription(oh->hdrMaxLuminanceNits, oh->hdrMaxFallNits, oh->hdrMinLuminanceNits,
                                    oh->sdrBrightnessNits, m_wpColorManagement.allocateIdentity())
        : makeDefaultSdrImageDescription(oh->sdrBrightnessNits, m_wpColorManagement.allocateIdentity());

    if (m_backend && (m_backend->supportsHdr(id) || (!enabled && oh->hdrEnabled))) {
        if (!m_backend->setOutputHdr(id, enabled, nextDesc)) {
            return false;
        }
    }
    std::erase(m_outputsRefusedHdr, id);

    oh->hdrEnabled = enabled;
    oh->colorDescription = nextDesc;
    markStaticBackdropDirty();
    m_wpColorManagement.notifyOutputImageDescriptionChanged(id, nextDesc.identity);
    m_outputManager.notifyOutputUpdated(id);
    invalidateOutputBuffers(id);
    if (m_observer.onOutputUpdated) {
        m_observer.onOutputUpdated(m_observer.userData, id, *oh, *oc);
    }
    if (m_placementObserver.onOutputUpdated) {
        m_placementObserver.onOutputUpdated(m_placementObserver.userData, id, *oh, *oc);
    }
    return true;
}

bool Compositor::setOutputSdrBrightness(OutputId id, float nits)
{
    if (!std::isfinite(nits)) {
        return false;
    }
    OutputHot* const oh = m_outputs.hot(id);
    const OutputCold* const oc = m_outputs.cold(id);
    if (!oh || !oc) {
        return false;
    }
    const float clamped = std::clamp(nits, kMinSdrBrightnessNits, kMaxSdrBrightnessNits);
    if (std::abs(oh->sdrBrightnessNits - clamped) < 1e-3f) {
        return true;
    }
    const ColorImageDescription prevDesc = oh->colorDescription;
    oh->sdrBrightnessNits = clamped;
    oh->colorDescription = oh->hdrEnabled
        ? makeHdrPqImageDescription(oh->hdrMaxLuminanceNits, oh->hdrMaxFallNits, oh->hdrMinLuminanceNits, clamped,
                                    m_wpColorManagement.allocateIdentity())
        : makeDefaultSdrImageDescription(clamped, m_wpColorManagement.allocateIdentity());
    markStaticBackdropDirty();
    const bool drmMetadataChanged = prevDesc.maxCll != oh->colorDescription.maxCll
        || prevDesc.maxFall != oh->colorDescription.maxFall
        || std::abs(prevDesc.masteringMaxLuminanceNits - oh->colorDescription.masteringMaxLuminanceNits) > 1e-3f
        || std::abs(prevDesc.masteringMinLuminanceNits - oh->colorDescription.masteringMinLuminanceNits) > 1e-4f;
    if (oh->hdrEnabled && drmMetadataChanged && m_backend && m_backend->supportsHdr(id)) {
        if (m_backend->setOutputHdr(id, true, oh->colorDescription)) {
            std::erase(m_outputsRefusedHdr, id);
        }
    }
    m_wpColorManagement.notifyOutputImageDescriptionChanged(id, oh->colorDescription.identity);
    m_outputManager.notifyOutputUpdated(id);
    invalidateOutputBuffers(id);
    if (m_observer.onOutputUpdated) {
        m_observer.onOutputUpdated(m_observer.userData, id, *oh, *oc);
    }
    if (m_placementObserver.onOutputUpdated) {
        m_placementObserver.onOutputUpdated(m_placementObserver.userData, id, *oh, *oc);
    }
    return true;
}

void Compositor::setGlobalHdr(bool enabled, const std::function<bool(OutputId)>& valueFor)
{
    m_globalHdrEnabled = enabled;
    for (const OutputId oid : m_outputs.ids()) {
        // The value of one output wins, and a step over the global one would blank its monitor two times.
        const std::optional<StoredOutputEntry> stored = valueFor ? std::nullopt : storedOutputEntry(oid);
        const bool wanted = valueFor ? valueFor(oid) : enabled;
        if (const OutputHot* const oh = m_outputs.hot(oid);
            oh && (oh->hdrCapable || !wanted) && !(stored && stored->hdr)) {
            (void)setOutputHdr(oid, wanted);
        }
    }
}

void Compositor::setGlobalSdrBrightness(float nits, const std::function<float(OutputId)>& valueFor)
{
    if (!std::isfinite(nits)) {
        return;
    }
    const float clamped = std::clamp(nits, kMinSdrBrightnessNits, kMaxSdrBrightnessNits);
    if (std::abs(m_globalSdrBrightnessNits - clamped) >= 1e-3f) {
        m_globalSdrBrightnessNits = clamped;
        m_fallbackSdrColorDesc = makeDefaultSdrImageDescription(clamped, m_wpColorManagement.allocateIdentity());
        m_wpColorManagement.syncAllSurfaceFeedbackPreferred();
    }
    for (const OutputId oid : m_outputs.ids()) {
        if (valueFor) {
            (void)setOutputSdrBrightness(oid, valueFor(oid));
        } else if (const auto stored = storedOutputEntry(oid); !stored || !stored->sdrBrightnessNits) {
            (void)setOutputSdrBrightness(oid, m_globalSdrBrightnessNits);
        }
    }
}

bool Compositor::tryStageOverlayPlane(OutputId outputId, const OverlayPlanePlan& plan)
{
    if (!m_backend || !m_backend->supportsOverlayPlanes(outputId) || !plan.eligible || !plan.buffer.isValid()) {
        return false;
    }
    const OutputHot* const oh = m_outputs.hot(outputId);
    BufferHot* const bh = m_buffers.hot(plan.buffer);
    const BufferCold* const bc = m_buffers.cold(plan.buffer);
    if (!oh || !oh->enabled || !oh->powerOn || oh->bitIndex >= 64 || !bh || !bc || !bh->isDmabuf
        || bc->dmabuf.planeCount == 0) {
        return false;
    }

    OverlayPlaneBuffer ovBuf;
    ovBuf.dmabuf.bufferKey = clientScanoutBufferKey(plan.buffer);
    ovBuf.dmabuf.width = bc->dmabuf.width;
    ovBuf.dmabuf.height = bc->dmabuf.height;
    ovBuf.dmabuf.drmFormat = bc->dmabuf.drmFormat;
    ovBuf.dmabuf.modifier = bc->dmabuf.modifier;
    ovBuf.dmabuf.planeCount = bc->dmabuf.planeCount;
    for (std::uint32_t i = 0; i < bc->dmabuf.planeCount && i < 4; ++i) {
        ovBuf.dmabuf.planes[i] = bc->dmabuf.planes[i];
    }
    ovBuf.crtcX = plan.dstPixels.x;
    ovBuf.crtcY = plan.dstPixels.y;
    ovBuf.crtcW = plan.dstPixels.width;
    ovBuf.crtcH = plan.dstPixels.height;
    const std::uint64_t maxSrcW16 = static_cast<std::uint64_t>(bc->dmabuf.width) << 16;
    const std::uint64_t maxSrcH16 = static_cast<std::uint64_t>(bc->dmabuf.height) << 16;
    const std::uint64_t clampedX16 =
        std::min(static_cast<std::uint64_t>(std::max<std::int64_t>(0, std::llround(plan.srcX * 65536.0))), maxSrcW16);
    const std::uint64_t clampedY16 =
        std::min(static_cast<std::uint64_t>(std::max<std::int64_t>(0, std::llround(plan.srcY * 65536.0))), maxSrcH16);
    const std::uint64_t clampedW16 =
        std::min(static_cast<std::uint64_t>(std::max<std::int64_t>(0, std::llround(plan.srcW * 65536.0))),
                 maxSrcW16 - clampedX16);
    const std::uint64_t clampedH16 =
        std::min(static_cast<std::uint64_t>(std::max<std::int64_t>(0, std::llround(plan.srcH * 65536.0))),
                 maxSrcH16 - clampedY16);
    if (clampedW16 == 0 || clampedH16 == 0 || clampedX16 > UINT32_MAX || clampedY16 > UINT32_MAX
        || clampedW16 > UINT32_MAX || clampedH16 > UINT32_MAX) {
        return false;
    }
    ovBuf.srcX16 = static_cast<std::uint32_t>(clampedX16);
    ovBuf.srcY16 = static_cast<std::uint32_t>(clampedY16);
    ovBuf.srcW16 = static_cast<std::uint32_t>(clampedW16);
    ovBuf.srcH16 = static_cast<std::uint32_t>(clampedH16);
    ovBuf.bufferTransform = plan.bufferTransform;
    ovBuf.outputTransform = oh->transform;
    ovBuf.yuvCoefficients = plan.yuvCoefficients;
    ovBuf.colorRange = plan.colorRange;
    ovBuf.zpos = 1;

    bh->kmsImportedForScanout = true;
    if (!m_backend->testOverlayPlane(outputId, ovBuf)) {
        return false;
    }
    if (!m_backend->stageOverlayPlane(outputId, ovBuf, /*acquireSyncFd=*/-1)) {
        return false;
    }
    pinOverlayBuffer(outputId, plan.buffer);
    return true;
}

void Compositor::clearStagedOverlayPlane(OutputId outputId)
{
    if (m_backend) {
        m_backend->clearOverlayPlanes(outputId);
    }
    if (const OutputHot* const oh = m_outputs.hot(outputId); oh && oh->bitIndex < 64) {
        auto& st = m_outputScanoutStates[oh->bitIndex];
        if (st.pendingOverlayBuffer.isValid()) {
            const BufferId pendingOv = st.pendingOverlayBuffer;
            st.pendingOverlayBuffer = {};
            unpinDirectScanoutBuffer(pendingOv);
        }
    }
}

void Compositor::notifyAccessibilityChanged() noexcept
{
    if (m_accessibilityObserver.onAccessibilityChanged) {
        m_accessibilityObserver.onAccessibilityChanged(m_accessibilityObserver.userData, m_accessibility);
    }
}

void Compositor::setAccessibilityState(const AccessibilityState& state)
{
    AccessibilityState sanitized = state;
    sanitized.zoomFactor = clampZoomFactor(sanitized.zoomFactor);
    sanitized.zoomStep = clampZoomStep(sanitized.zoomStep);
    sanitized.centerX = clampNormalizedCoord(sanitized.centerX);
    sanitized.centerY = clampNormalizedCoord(sanitized.centerY);

    if (sanitized == m_accessibility) {
        return;
    }
    const bool hadPostPass = m_accessibility.hasPostPass();
    const bool wasReducedMotion = m_accessibility.reducedMotion;
    m_accessibility = sanitized;
    if (!wasReducedMotion && m_accessibility.reducedMotion) {
        // Disable decorative wobbly and held-move physics immediately under reduced motion.
        removeAllWobblyMeshes();
        m_heldMoves.clear();
        snapOverviewAnimationToTarget();
        syncAllBuiltInViewTransformers();
    }
    if (m_accessibility.followPointer && m_accessibility.isZoomed()) {
        updateAccessibilityZoomForPointer(m_input.pointerX(), m_input.pointerY(), /*notify=*/false);
    }
    if (hadPostPass != m_accessibility.hasPostPass()) {
        syncBackendHardwareCursor();
    }
    damageAllOutputs();
    notifyAccessibilityChanged();
}

void Compositor::setZoomFactor(float factor)
{
    AccessibilityState next = m_accessibility;
    next.zoomFactor = clampZoomFactor(factor);
    setAccessibilityState(next);
}

void Compositor::zoomIn()
{
    setZoomFactor(m_accessibility.zoomFactor + m_accessibility.zoomStep);
}

void Compositor::zoomOut()
{
    setZoomFactor(m_accessibility.zoomFactor - m_accessibility.zoomStep);
}

void Compositor::resetZoom()
{
    AccessibilityState next = m_accessibility;
    next.zoomFactor = kMinZoomFactor;
    next.centerX = 0.5f;
    next.centerY = 0.5f;
    setAccessibilityState(next);
}

void Compositor::setZoomStep(float step)
{
    AccessibilityState next = m_accessibility;
    next.zoomStep = clampZoomStep(step);
    setAccessibilityState(next);
}

void Compositor::setZoomTrackingMode(ZoomTrackingMode mode)
{
    AccessibilityState next = m_accessibility;
    next.trackingMode = mode;
    setAccessibilityState(next);
}

void Compositor::setZoomCenter(float centerX, float centerY)
{
    AccessibilityState next = m_accessibility;
    next.centerX = clampNormalizedCoord(centerX);
    next.centerY = clampNormalizedCoord(centerY);
    if (next == m_accessibility) {
        return;
    }
    m_accessibility = next;
    damageAllOutputs();
    notifyAccessibilityChanged();
}

void Compositor::setZoomFollowPointer(bool follow)
{
    AccessibilityState next = m_accessibility;
    next.followPointer = follow;
    setAccessibilityState(next);
}

void Compositor::setInvertColors(bool enabled)
{
    AccessibilityState next = m_accessibility;
    next.invertColors = enabled;
    setAccessibilityState(next);
}

void Compositor::setGrayscale(bool enabled)
{
    AccessibilityState next = m_accessibility;
    next.grayscale = enabled;
    setAccessibilityState(next);
}

void Compositor::setReducedMotion(bool enabled)
{
    AccessibilityState next = m_accessibility;
    next.reducedMotion = enabled;
    setAccessibilityState(next);
}

void Compositor::updateAccessibilityZoomForPointer(double globalX, double globalY, bool notify) noexcept
{
    if (!m_accessibility.followPointer || !m_accessibility.isZoomed()) {
        return;
    }
    RectI outputBounds;
    bool hasOutput = false;
    m_outputs.forEach([&](OutputId, const OutputHot& oh, const OutputCold&) {
        if (!oh.enabled || oh.logicalGeometry.width <= 0 || oh.logicalGeometry.height <= 0) {
            return;
        }
        if (!hasOutput) {
            outputBounds = oh.logicalGeometry;
            hasOutput = true;
        }
        const RectI& g = oh.logicalGeometry;
        if (globalX >= g.x && globalX < g.x + g.width && globalY >= g.y && globalY < g.y + g.height) {
            outputBounds = g;
        }
    });
    if (!hasOutput || outputBounds.width <= 0 || outputBounds.height <= 0) {
        return;
    }
    const float normX =
        static_cast<float>((globalX - static_cast<double>(outputBounds.x)) / static_cast<double>(outputBounds.width));
    const float normY =
        static_cast<float>((globalY - static_cast<double>(outputBounds.y)) / static_cast<double>(outputBounds.height));
    const float prevX = m_accessibility.centerX;
    const float prevY = m_accessibility.centerY;
    updateZoomCenterForPointer(m_accessibility, normX, normY);
    if (notify
        && (std::fabs(m_accessibility.centerX - prevX) > 1e-5f || std::fabs(m_accessibility.centerY - prevY) > 1e-5f)) {
        damageAllOutputs();
        notifyAccessibilityChanged();
    }
}

} // namespace Phosphor
