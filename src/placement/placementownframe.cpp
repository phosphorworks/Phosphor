// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// The own size and place of a window that an engine places: PlacementController stores it before the window gets its
// place, and gives it back when the window floats.

#include <placement/PlacementController.h>
#include <PhosphorEngine/IPlacementEngine.h>
#include <PhosphorEngine/WindowPlacement.h>
#include <PhosphorEngine/WindowPlacementStore.h>
#include <PhosphorEngineRuntime/EngineRuntime.h>
#include <PhosphorEngineRuntime/WindowTracker.h>
#include <PhosphorPlacement/WindowTrackingService.h>
#include <algorithm>
#include <array>
#include <span>
#include <utility>
#include <vector>

namespace Phosphor {

void PlacementController::noteRecordsOfLastSession()
{
    m_recordsOfLastSession.clear();
    if (!m_runtime || !m_runtime->windowTracker()) {
        return;
    }
    const auto records = m_runtime->windowTracker()->service()->placementStore().records();
    for (const PhosphorEngine::WindowPlacement& record : records) {
        m_recordsOfLastSession.insert(record.windowId);
    }
}

QRect PlacementController::ownFrameFromRecord(const QString& windowId, const QString& screenId, bool hasTileGeometry)
{
    using PhosphorEngine::WindowPlacement;
    if (m_recordsOfLastSession.isEmpty() && !hasTileGeometry) {
        return {};
    }
    QString engineId;
    for (const PhosphorEngine::IPlacementEngine* const engine : std::array<const PhosphorEngine::IPlacementEngine*, 2>{
             m_runtime->autotileEngine(), m_runtime->scrollEngine()}) {
        if (engine && engine->isActiveOnScreen(screenId)) {
            engineId = engine->engineId();
            break;
        }
    }
    auto* const windows = m_runtime->windowTracker();
    if (engineId.isEmpty() || !windows->isWindowEligibleForTiling(windowId, screenId)) {
        return {};
    }
    // The engine claims this record when the window opens. The claim stays with the window, so it is the one of the
    // engine to make, and this is only a look at the newest record that no other window has.
    const auto* const service = windows->service();
    const auto record = service->placementStore().peekForReclaim(
        windowId, service->currentAppIdFor(windowId), [&](const WindowPlacement& candidate) {
            const auto slot = candidate.slotFor(engineId);
            return (candidate.screenId.isEmpty() || candidate.screenId == screenId)
                && (slot.state == WindowPlacement::stateTiled()
                    || (slot.state == WindowPlacement::stateFloating()
                        && candidate.freeGeometryFor(screenId).isValid()));
        });
    // A record is for one window. A later window of the application has a size of its own.
    const bool isOfLastSession = record && m_recordsOfLastSession.remove(record->windowId);
    if (!record || (!isOfLastSession && !hasTileGeometry)) {
        return {};
    }
    if (isOfLastSession && record->windowId != windowId) {
        m_usedRecord = record->windowId;
    }
    const QRect frame = record->freeGeometryFor(screenId);
    return frame.isValid() && service->geometryBelongsToScreen(frame, screenId) ? frame : QRect();
}

void PlacementController::dropUsedRecord()
{
    // The engine has the record too now. In the next session it would give this frame to a second window.
    if (const QString windowId = std::exchange(m_usedRecord, QString()); !windowId.isEmpty()) {
        (void)m_runtime->windowTracker()->service()->placementStore().clear(windowId);
    }
}

void PlacementController::storeOwnFrame(ViewId id)
{
    const ViewId shown = m_compositor ? m_compositor->shownTabFor(id) : id;
    const ViewHot* const vh = m_compositor ? m_compositor->views().hot(shown) : nullptr;
    if (!vh || !m_runtime || !m_runtime->windowTracker() || tileHolderFor(id) != id || vh->minimized
        || m_compositor->isViewMaximized(shown) || m_compositor->isViewFullscreen(shown)) {
        return;
    }
    const QString windowId = canonicalIdForView(id);
    const QString screenId = engineScreenForView(id);
    if (windowId.isEmpty() || screenId.isEmpty()) {
        return;
    }
    QRect own;
    // A window that opens maximized or fullscreen gets its first place later.
    if (m_openingView == id || (vh->hasTileGeometry && ownFrameOf(id).isEmpty())) {
        own = m_unmappedOwnFrames.take(id.raw);
        if (own.isEmpty() || !m_runtime->windowTracker()->service()->geometryBelongsToScreen(own, screenId)) {
            own = ownFrameFromRecord(windowId, screenId, vh->hasTileGeometry);
        }
    }
    // Below a state, the geometry can be the one of a place that the engine did not give yet.
    if (own.isEmpty() && !vh->hasTileGeometry && !vh->hasZoneFrame) {
        RectI content = vh->geometry;
        if (const OutputHot* const oh = m_compositor->outputs().hot(vh->output)) {
            // The user could not reach the edges of a window that is larger than the work area.
            content = m_compositor->clampContentGeometryToUsableArea(shown, content, oh->workArea());
        }
        const RectI frame = m_compositor->contentToFrameGeometry(shown, content);
        own = QRect(frame.x, frame.y, frame.width, frame.height);
    }
    if (own.isEmpty()) {
        return;
    }
    // The window can have a frame that the user gave it before. That one stays.
    m_runtime->windowTracker()->storePreTileGeometry(windowId, own.x(), own.y(), own.width(), own.height(), screenId,
                                                     /*overwrite=*/false);
}

void PlacementController::noteFreeFrame(ViewId id, bool isFromUser)
{
    ViewHot* const vh = m_compositor && m_running ? m_compositor->views().hot(id) : nullptr;
    if (!vh || !m_runtime || !m_runtime->windowTracker() || !m_liveViews.contains(id.raw) || m_openingView == id
        || !vh->mapped || vh->minimized || vh->interactiveMoving || vh->interactiveResizing
        || m_compositor->shownTabFor(id) != id || m_compositor->isViewMaximized(id)
        || m_compositor->isViewFullscreen(id)) {
        return;
    }
    // The engine keeps the place of a window that begins to float on a hidden workspace.
    if (vh->hasZoneFrame || (!vh->floating && enginePlaceFor(id).isHeld)) {
        // After the end of the place, the client can still answer with a size of its own near that of the tile.
        vh->hasTileGeometry = true;
        return;
    }
    if (isFromUser) {
        vh->hasTileGeometry = false;
    }
    const RectI frame = m_compositor->viewFrameGeometry(id);
    const QString windowId = engineWindowIdForView(id);
    const QString screenId = engineScreenForView(id);
    if (vh->hasTileGeometry || frame.isEmpty() || windowId.isEmpty() || screenId.isEmpty()
        || !m_runtime->windowTracker()->service()->geometryBelongsToScreen(
            QRect(frame.x, frame.y, frame.width, frame.height), screenId)) {
        return;
    }
    // The engine refuses the frame of a tile or a zone that the window left and did not move from.
    m_runtime->windowTracker()->storePreTileGeometry(windowId, frame.x, frame.y, frame.width, frame.height, screenId,
                                                     /*overwrite=*/true);
}

void PlacementController::queueFreeFrame(ViewId id, bool isFromUser)
{
    // The answer of the engine to a drop is queued, and it can give the window another size.
    QMetaObject::invokeMethod(
        this,
        [this, id, isFromUser]() {
            noteFreeFrame(id, isFromUser);
        },
        Qt::QueuedConnection);
}

void PlacementController::keepFrameForRemap(ViewId id)
{
    ViewHot* const vh = m_compositor && m_running ? m_compositor->views().hot(id) : nullptr;
    if (!vh) {
        return;
    }
    m_unmappedOwnFrames.remove(id.raw);
    if ((vh->hasTileGeometry || vh->floatsWithoutChoice) && tileHolderFor(id) == id) {
        if (const RectI own = ownFrameOf(id); !own.isEmpty()) {
            m_unmappedOwnFrames.insert(id.raw, QRect(own.x, own.y, own.width, own.height));
        }
    }
    vh->hasTileGeometry = false;
}

RectI PlacementController::ownFrameOf(ViewId id) const
{
    if (!m_runtime || !m_runtime->windowTracker()) {
        return {};
    }
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    const bool isKnown = m_runtime->windowTracker()->getValidatedPreTileGeometryForScreen(
        engineWindowIdForView(id), engineScreenForView(id), x, y, width, height);
    return isKnown ? RectI{x, y, width, height} : RectI{};
}

void PlacementController::giveFloatItsFrame(ViewId given)
{
    const ViewId id = m_compositor->shownTabFor(given);
    ViewHot* const vh = m_compositor->views().hot(id);
    if (!vh || !vh->floating) {
        return;
    }
    if (vh->minimized) {
        return; // It gets its frame when it shows again.
    }
    // From now on, its geometry is one of its own.
    vh->hasTileGeometry = false;
    if (const TabGroupCold* const group = m_compositor->tabGroups().cold(vh->tabGroup)) {
        for (const ViewId tab : group->views) {
            if (ViewHot* const tabVh = m_compositor->views().hot(tab)) {
                tabVh->hasTileGeometry = false;
            }
        }
    }
    // The user holds the window, or the caller gives it a place. A new window has its own size already.
    const bool keepsPlace =
        m_placedFloat == id || vh->interactiveMoving || vh->interactiveResizing || m_openingView == id;
    if (vh->interactiveMoving && m_moveStart.holder == tileHolderFor(id)) {
        m_moveStart.floated = true; // See endHeldFloat().
    }
    RectI own = keepsPlace ? RectI{} : ownFrameOf(id);
    const OutputHot* const oh = m_compositor->outputs().hot(vh->output);
    const bool isFullscreen = m_compositor->isViewFullscreen(id);
    if (isFullscreen || m_compositor->isViewMaximized(id)) {
        if (!own.isEmpty() && oh) {
            keepFrameForStateEnd(id, own);
        }
        return;
    }
    if (!own.isEmpty()) {
        // The content has to fit the border of a free window.
        updateZoneFrame(id, own);
    }
    const RectI wanted = own.isEmpty() ? vh->geometry : m_compositor->frameToContentGeometry(id, own);
    const RectI placed = fitToClientLimits(id, wanted);
    if (own.isEmpty() || placed != wanted) {
        if (placed != vh->geometry) {
            // An open layout would apply its target over this rect when it completes, and it sends nothing to an X11
            // window then.
            (void)m_compositor->releaseViewFromLayoutTransaction(id, placed);
        }
        return;
    }
    moveFloat({id, placed, /*resizing=*/false, own, vh->output});
}

void PlacementController::keepFrameForStateEnd(ViewId id, RectI own)
{
    const ViewHot* const vh = m_compositor->views().hot(id);
    const OutputHot* const oh = vh ? m_compositor->outputs().hot(vh->output) : nullptr;
    if (!oh) {
        return;
    }
    const QSize minimum = effectiveMinSizeForView(id);
    own.width = std::max(own.width, minimum.width());
    own.height = std::max(own.height, minimum.height());
    updateZoneFrame(id, own);
    const RectI shown = m_compositor->isViewFullscreen(id) ? own : oh->workArea();
    const LayoutTransactionTarget target{id, m_compositor->frameToContentGeometry(id, shown),
                                         /*resizing=*/false, own, vh->output};
    (void)m_compositor->beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1));
}

void PlacementController::endHeldFloat(ViewId id, const MoveStart& start, bool cancelled)
{
    const RectI& own = start.ownFrame;
    const ViewHot* const vh = m_compositor && m_running && m_runtime ? m_compositor->views().hot(id) : nullptr;
    if (!vh || own.isEmpty() || !m_runtime->windowTracker() || tileHolderFor(id) != start.holder) {
        return;
    }
    // The engine took the frame of the held window for its own one, because a tile that moved is no tile for it. It
    // stores no frame for a window that got its tile again, so this corrects the record itself.
    auto* const service = m_runtime->windowTracker()->service();
    if (auto record = service->placementStore().peekExact(canonicalIdForView(start.holder))) {
        record->freeGeometryByScreen.insert(start.engineScreenId, QRect(own.x, own.y, own.width, own.height));
        if (service->placementStore().record(*record)) {
            service->markDirty(PhosphorPlacement::WindowTrackingService::DirtyWindowPlacements);
        }
    }
    if (!vh->floating || vh->interactiveMoving || vh->interactiveResizing || enginePlaceFor(id).isHeld) {
        return;
    }
    if (cancelled) {
        giveFloatItsFrame(id);
    } else if (m_compositor->isViewMaximized(id) || m_compositor->isViewFullscreen(id)) {
        RectI place = own;
        if (const RectI area = workAreaForView(id); m_compositor->outputForFrame(own) != vh->output) {
            // The user dropped the window on another output, so it goes back to a place there.
            place.x = area.x + std::max(0, (area.width - own.width) / 2);
            place.y = area.y + std::max(0, (area.height - own.height) / 2);
        }
        keepFrameForStateEnd(id, place);
    } else {
        restoreFreeSize(id, own.width, own.height);
    }
}

void PlacementController::moveFloat(const LayoutTransactionTarget& target)
{
    recordEngineMoveTargets({target});
    // The engine and the controller can both send the window to its own frame. One message to the client is enough.
    const RectI& wanted = target.targetGeometry;
    const LayoutTransactionEntry* const open = m_compositor->layoutTransactions().entryFor(target.view);
    if (open && open->targetGeometry == wanted && open->placeFrame == target.placeFrame && !open->resizing) {
        return;
    }
    const ViewHot* const vh = m_compositor->views().hot(target.view);
    const XdgToplevelHot* const tl = vh ? m_compositor->xdgToplevels().hot(vh->toplevel) : nullptr;
    if (!open && tl && vh->geometry == wanted && m_compositor->requestedGeometry(target.view) == wanted
        && tl->lastConfiguredWidth == wanted.width && tl->lastConfiguredHeight == wanted.height && !tl->resizing
        && !vh->croppedLateClient) {
        return; // The window is there, and the client knows its size.
    }
    (void)m_compositor->beginLayoutTransaction(std::span<const LayoutTransactionTarget>(&target, 1));
}

void PlacementController::giveMinimizedFloatItsFrame(ViewId id)
{
    const ViewHot* const vh = m_compositor ? m_compositor->views().hot(id) : nullptr;
    const auto* const windows = m_running && m_runtime ? m_runtime->windowTracker() : nullptr;
    // The engine also floats a tile only for the time that it is minimized. That one gets its tile again.
    if (vh && windows && m_compositor->shownTabFor(id) == id && vh->floating && !vh->minimized && vh->hasTileGeometry
        && !windows->service()->isSuspensionFloat(engineWindowIdForView(id))) {
        giveFloatItsFrame(id);
    }
}

void PlacementController::giveKeptZoneItsFrame(ViewId id)
{
    if (!isPlacedByZone(id)) {
        return;
    }
    const auto* const service = m_runtime->windowTracker()->service();
    const QString windowId = canonicalIdForView(id);
    const QString screenId = engineScreenForView(id);
    const QRect zone = service->resolveZoneGeometry(service->zonesForWindow(windowId), screenId);
    if (zone.isValid()) {
        applyWindowGeometries({{windowId, zone.x(), zone.y(), zone.width(), zone.height(), screenId}},
                              FrameCause::Place);
    }
}

RectI PlacementController::fitToClientLimits(ViewId id, const RectI& content) const
{
    // The size can be below the minimum of the client: the engine floats a window whose minimum does not fit its tile
    // (overflow). A Wayland client draws its minimum on its own, but an X11 window keeps the size that the window
    // manager gives it. So the float fits its size to the limits of the client (minimum, maximum, increments). The
    // larger frame can go past the usable area of the output, so it moves back into it where its size lets it.
    RectI placed = clampRectToSizeHints(content, m_compositor->effectiveViewSizeHints(id));
    const ViewHot* const vh = m_compositor->views().hot(id);
    const OutputHot* const oh = vh ? m_compositor->outputs().hot(vh->output) : nullptr;
    if (placed != content && oh) {
        const RectI inside = m_compositor->clampContentGeometryToUsableArea(id, placed, oh->workArea());
        placed.x = inside.x;
        placed.y = inside.y;
    }
    return placed;
}

} // namespace Phosphor
