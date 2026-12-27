// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <placement/PhosphorHost.h>

#include <PhosphorScreens/ScreenIdentity.h>

#include <PhosphorIdentity/WindowId.h>

#include "xdg-shell-server-protocol.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace Phosphor {

using PhosphorCompositor::ClientProtocol;
using PhosphorCompositor::GeometryApplyFlags;
using PhosphorCompositor::hasFlag;
using PhosphorCompositor::IHostObserver;
using PhosphorCompositor::MoveResizeEdge;
using PhosphorCompositor::OutputSnapshot;
using PhosphorCompositor::TimerToken;
using PhosphorCompositor::WindowChangeFlags;
using PhosphorCompositor::WindowId;
using PhosphorCompositor::WindowRoleFlags;
using PhosphorCompositor::WindowSnapshot;
using PhosphorCompositor::WindowStateFlags;

void PhosphorHost::setCanonicalIdResolver(CanonicalIdResolver resolver)
{
    m_canonicalIdResolver = std::move(resolver);
}

QString PhosphorHost::canonicalIdFor(ViewId vid, const ViewCold& vc) const
{
    if (m_canonicalIdResolver) {
        const QString resolved = m_canonicalIdResolver(vid);
        if (!resolved.isEmpty()) {
            return resolved;
        }
    }
    const QString stableId = toQString(vc.stableId);
    const QString appId = toQString(vc.appId);
    return appId.isEmpty() ? stableId : PhosphorIdentity::WindowId::buildCompositeId(appId, stableId);
}

PhosphorHost::PhosphorHost(Compositor* compositor, QObject* parent)
    : QObject(parent)
    , m_compositor(compositor)
{
}

PhosphorHost::~PhosphorHost()
{
    m_timers.clear();
    m_observers.clear();
}

QString PhosphorHost::toQString(std::string_view sv)
{
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

MoveResizeEdge PhosphorHost::toMoveResizeEdge(std::uint32_t xdgEdges) noexcept
{
    MoveResizeEdge edges = MoveResizeEdge::None;
    if ((xdgEdges & XDG_TOPLEVEL_RESIZE_EDGE_LEFT) != 0) {
        edges |= MoveResizeEdge::Left;
    }
    if ((xdgEdges & XDG_TOPLEVEL_RESIZE_EDGE_RIGHT) != 0) {
        edges |= MoveResizeEdge::Right;
    }
    if ((xdgEdges & XDG_TOPLEVEL_RESIZE_EDGE_TOP) != 0) {
        edges |= MoveResizeEdge::Top;
    }
    if ((xdgEdges & XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM) != 0) {
        edges |= MoveResizeEdge::Bottom;
    }
    return edges;
}

template<typename Fn>
void PhosphorHost::dispatchToObservers(Fn&& fn)
{
    const QVector<IHostObserver*> snapshot = m_observers;
    for (IHostObserver* observer : snapshot) {
        if (observer && m_observers.contains(observer)) {
            fn(observer);
        }
    }
}

void PhosphorHost::addObserver(IHostObserver* observer)
{
    if (!observer || m_observers.contains(observer)) {
        return;
    }
    m_observers.push_back(observer);
}

void PhosphorHost::removeObserver(IHostObserver* observer)
{
    if (!observer) {
        return;
    }
    m_observers.removeAll(observer);
}

void PhosphorHost::notifyWindowAdded(ViewId id)
{
    const WindowId wid = toWindowId(id);
    if (!wid.isValid()) {
        return;
    }
    dispatchToObservers([wid](IHostObserver* obs) {
        obs->onWindowAdded(wid);
    });
}

void PhosphorHost::notifyWindowClosed(ViewId id)
{
    const WindowId wid = toWindowId(id);
    if (!wid.isValid()) {
        return;
    }
    dispatchToObservers([wid](IHostObserver* obs) {
        obs->onWindowClosed(wid);
    });
}

void PhosphorHost::notifyWindowChanged(ViewId id, WindowChangeFlags changes)
{
    const WindowId wid = toWindowId(id);
    if (!wid.isValid() || changes == WindowChangeFlags::None) {
        return;
    }
    dispatchToObservers([wid, changes](IHostObserver* obs) {
        obs->onWindowChanged(wid, changes);
    });
}

void PhosphorHost::notifyWindowMoveResizeStarted(ViewId id, bool isResize, MoveResizeEdge edges)
{
    const WindowId wid = toWindowId(id);
    if (!wid.isValid()) {
        return;
    }
    dispatchToObservers([wid, isResize, edges](IHostObserver* obs) {
        obs->onWindowMoveResizeStarted(wid, isResize, edges);
    });
}

void PhosphorHost::notifyWindowMoveResizeEnded(ViewId id, bool isResize)
{
    const WindowId wid = toWindowId(id);
    if (!wid.isValid()) {
        return;
    }
    dispatchToObservers([wid, isResize](IHostObserver* obs) {
        obs->onWindowMoveResizeEnded(wid, isResize);
    });
}

void PhosphorHost::notifyOutputsChanged()
{
    dispatchToObservers([](IHostObserver* obs) {
        obs->onOutputsChanged();
    });
}

void PhosphorHost::notifyOutputRemoved(OutputId id)
{
    const PhosphorCompositor::OutputId oid = toOutputId(id);
    for (auto it = m_timers.begin(); it != m_timers.end();) {
        if (it->second.outputId == oid) {
            it = m_timers.erase(it);
        } else {
            ++it;
        }
    }
    notifyOutputsChanged();
}

void PhosphorHost::notifyCurrentDesktopChanged(WorkspaceId activeWorkspace)
{
    QString desktopUuid;
    PhosphorCompositor::OutputId targetOutput{};
    if (m_compositor) {
        if (const WorkspaceCold* const wc = m_compositor->workspaces().cold(activeWorkspace)) {
            desktopUuid = toQString(wc->uuid);
        }
        if (m_compositor->workspaceSwitchMode() == WorkspaceSwitchMode::PerOutput) {
            if (const WorkspaceHot* const wh = m_compositor->workspaces().hot(activeWorkspace);
                wh && wh->output.isValid()) {
                targetOutput = toOutputId(wh->output);
            }
        }
    }
    dispatchToObservers([&desktopUuid, targetOutput](IHostObserver* obs) {
        obs->onCurrentDesktopChanged(desktopUuid, targetOutput);
    });
}

bool PhosphorHost::isWindowAlive(WindowId id) const
{
    if (!m_compositor || !id.isValid()) {
        return false;
    }
    const ViewHot* const vh = m_compositor->views().hot(toViewId(id));
    return vh != nullptr && vh->mapped;
}

bool PhosphorHost::isOutputAlive(PhosphorCompositor::OutputId id) const
{
    if (!m_compositor || !id.isValid()) {
        return false;
    }
    const OutputHot* const oh = m_compositor->outputs().hot(toCompositorOutputId(id));
    return oh != nullptr && oh->enabled;
}

std::optional<WindowSnapshot> PhosphorHost::windowSnapshot(WindowId id) const
{
    if (!m_compositor || !id.isValid()) {
        return std::nullopt;
    }
    const ViewId vid = toViewId(id);
    const ViewHot* const vh = m_compositor->views().hot(vid);
    const ViewCold* const vc = m_compositor->views().cold(vid);
    if (!vh || !vc || !vh->mapped) {
        return std::nullopt;
    }

    WindowSnapshot snap;
    snap.id = id;
    snap.outputId = toOutputId(vh->output);
    const RectI frameGeom = m_compositor->contentToFrameGeometry(vid, vh->geometry);
    snap.frameGeometry = QRectF(frameGeom.x, frameGeom.y, frameGeom.width, frameGeom.height);
    const RectI pendingContent = vh->pendingGeometry.isEmpty() ? vh->geometry : vh->pendingGeometry;
    const RectI pendingFrame = m_compositor->contentToFrameGeometry(vid, pendingContent);
    snap.pendingGeometry = QRectF(pendingFrame.x, pendingFrame.y, pendingFrame.width, pendingFrame.height);
    snap.protocol = ClientProtocol::Wayland;
    snap.stableId = canonicalIdFor(vid, *vc);
    snap.appId = toQString(vc->appId);
    snap.windowClass = snap.appId;
    snap.caption = toQString(vc->title);

    // An output that is off is no screen for the engine. Its windows stay on it, and get their places when it is on.
    if (const OutputCold* const oc = m_compositor->outputs().cold(vh->output); oc && isOutputAlive(snap.outputId)) {
        snap.screenId = PhosphorScreens::ScreenIdentity::idForName(toQString(oc->name));
    }

    for (const WorkspaceId wid : m_compositor->viewWorkspaces(vid)) {
        if (const WorkspaceCold* const wc = m_compositor->workspaces().cold(wid)) {
            snap.desktops.push_back(toQString(wc->uuid));
        }
    }

    WindowRoleFlags role = WindowRoleFlags::Normal;
    WindowStateFlags state = WindowStateFlags::None;
    if (vh->minimized) {
        state |= WindowStateFlags::Minimized;
    }
    if (vh->keepAbove) {
        state |= WindowStateFlags::KeepAbove;
    }
    if (vh->keepBelow) {
        state |= WindowStateFlags::KeepBelow;
    }
    if (vh->interactiveMoving) {
        state |= WindowStateFlags::InteractiveMove;
    }
    if (vh->interactiveResizing) {
        state |= WindowStateFlags::InteractiveResize;
    }
    if (vh->noBorder) {
        state |= WindowStateFlags::NoBorder;
    }
    if (vh->serverDecorations) {
        state |= WindowStateFlags::HasServerDecoration | WindowStateFlags::UserCanSetNoBorder;
    }
    if (vh->sticky) {
        state |= WindowStateFlags::OnAllDesktops;
    }
    if (m_compositor->activeView() == vid) {
        state |= WindowStateFlags::Active;
    }

    const ViewSizeHints hints = m_compositor->effectiveViewSizeHints(vid);
    // The tile insets, as PlacementController::effectiveMinSizeForView gives the engines, so a
    // window has one minimum wherever placement reads it. The engines read both limits to lay
    // out a window that they manage, which draws the tile insets, also a window that floats now.
    const ExclusiveInsets insets = m_compositor->viewTileDecorationInsets(vid);
    const auto addClamped = [](std::int32_t base, std::int64_t inset) noexcept -> double {
        if (base <= 0) {
            return 0.0;
        }
        const std::int64_t sum = static_cast<std::int64_t>(base) + inset;
        return static_cast<double>(
            std::min<std::int64_t>(sum, static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max())));
    };
    const std::int64_t insetW = static_cast<std::int64_t>(insets.left) + static_cast<std::int64_t>(insets.right);
    const std::int64_t insetH = static_cast<std::int64_t>(insets.top) + static_cast<std::int64_t>(insets.bottom);
    snap.minSize = QSizeF(addClamped(hints.minWidth, insetW), addClamped(hints.minHeight, insetH));
    snap.maxSize = QSizeF(addClamped(hints.maxWidth, insetW), addClamped(hints.maxHeight, insetH));
    if (m_compositor->isViewMaximized(vid)) {
        state |= WindowStateFlags::Maximized | WindowStateFlags::RequestedMaximized;
    }
    if (m_compositor->isViewFullscreen(vid)) {
        state |= WindowStateFlags::Fullscreen | WindowStateFlags::RequestedFullscreen;
    }

    if (const XdgToplevelHot* const tl = m_compositor->xdgToplevels().hot(vh->toplevel)) {
        const bool hasParent =
            m_compositor->xdgToplevels().alive(tl->parent) || m_compositor->xdgToplevels().alive(tl->foreignParent);
        if (m_compositor->isEffectiveDialog(vh->toplevel)) {
            role = WindowRoleFlags::Dialog;
        }
        if (tl->isModal) {
            role |= WindowRoleFlags::Modal;
        }
        if (hasParent) {
            role |= WindowRoleFlags::Transient;
        }
    }

    snap.role = role;
    snap.state = state;
    return snap;
}

std::optional<OutputSnapshot> PhosphorHost::outputSnapshot(PhosphorCompositor::OutputId id) const
{
    if (!m_compositor || !id.isValid()) {
        return std::nullopt;
    }
    const OutputId oid = toCompositorOutputId(id);
    const OutputHot* const oh = m_compositor->outputs().hot(oid);
    const OutputCold* const oc = m_compositor->outputs().cold(oid);
    if (!oh || !oc || !oh->enabled) {
        return std::nullopt;
    }

    OutputSnapshot snap;
    snap.id = id;
    snap.geometry =
        QRectF(oh->logicalGeometry.x, oh->logicalGeometry.y, oh->logicalGeometry.width, oh->logicalGeometry.height);
    const RectI workRect = oh->workArea();
    snap.workArea = QRectF(workRect.x, workRect.y, workRect.width, workRect.height);
    snap.scale = oh->fractionalScale;
    snap.pixelSize = QSize(oh->pixelWidth, oh->pixelHeight);
    snap.refreshRateMilliHz = oh->refreshMilliHz;
    snap.name = toQString(oc->name);
    snap.screenId = PhosphorScreens::ScreenIdentity::idForName(snap.name);
    return snap;
}

QVector<WindowId> PhosphorHost::stackingOrder() const
{
    QVector<WindowId> result;
    if (!m_compositor) {
        return result;
    }
    const auto& stack = m_compositor->stackingOrder();
    result.reserve(static_cast<qsizetype>(stack.size()));
    for (const ViewId vid : stack) {
        if (const ViewHot* const vh = m_compositor->views().hot(vid); vh && vh->mapped) {
            result.push_back(toWindowId(vid));
        }
    }
    return result;
}

WindowId PhosphorHost::findWindowByStableId(const QString& stableId) const
{
    if (!m_compositor || stableId.isEmpty()) {
        return {};
    }
    const QString instanceId = PhosphorIdentity::WindowId::extractInstanceId(stableId);
    if (instanceId.isEmpty()) {
        return {};
    }
    const QByteArray utf8 = instanceId.toUtf8();
    const ViewId vid =
        m_compositor->viewIdFromStableId(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
    if (!vid.isValid()) {
        return {};
    }
    const ViewHot* const vh = m_compositor->views().hot(vid);
    const ViewCold* const vc = m_compositor->views().cold(vid);
    if (!vh || !vh->mapped || !vc) {
        return {};
    }
    return canonicalIdFor(vid, *vc) == stableId ? toWindowId(vid) : WindowId{};
}

WindowId PhosphorHost::activeWindow() const
{
    if (!m_compositor) {
        return {};
    }
    return toWindowId(m_compositor->activeView());
}

QPointF PhosphorHost::cursorPosition() const
{
    if (!m_compositor) {
        return {};
    }
    return QPointF(m_compositor->input().pointerX(), m_compositor->input().pointerY());
}

QVector<OutputSnapshot> PhosphorHost::outputs() const
{
    QVector<OutputSnapshot> result;
    if (!m_compositor) {
        return result;
    }
    const auto& ids = m_compositor->outputs().ids();
    result.reserve(static_cast<qsizetype>(ids.size()));
    for (const OutputId oid : ids) {
        if (auto snap = outputSnapshot(toOutputId(oid)); snap.has_value()) {
            result.push_back(std::move(*snap));
        }
    }
    return result;
}

PhosphorCompositor::OutputId PhosphorHost::outputAt(const QPointF& point) const
{
    if (!m_compositor) {
        return {};
    }
    const std::int32_t px = static_cast<std::int32_t>(std::floor(point.x()));
    const std::int32_t py = static_cast<std::int32_t>(std::floor(point.y()));
    for (const OutputId oid : m_compositor->outputs().ids()) {
        if (const OutputHot* const oh = m_compositor->outputs().hot(oid);
            oh && oh->enabled && oh->logicalGeometry.contains(px, py)) {
            return toOutputId(oid);
        }
    }
    return {};
}

QString PhosphorHost::currentDesktop(PhosphorCompositor::OutputId outputId) const
{
    if (!m_compositor) {
        return {};
    }
    if (outputId.isValid() && !isOutputAlive(outputId)) {
        return {};
    }
    const WorkspaceId activeWs = outputId.isValid()
        ? m_compositor->activeWorkspaceForOutput(toCompositorOutputId(outputId))
        : m_compositor->activeWorkspace();
    if (const WorkspaceCold* const wc = m_compositor->workspaces().cold(activeWs)) {
        return toQString(wc->uuid);
    }
    return {};
}

QString PhosphorHost::currentActivity() const
{
    return {};
}

bool PhosphorHost::isShowingDesktop() const
{
    return false;
}

void PhosphorHost::applyGeometry(WindowId id, const QRectF& geometry, GeometryApplyFlags flags)
{
    if (!m_compositor || !id.isValid() || !geometry.isValid()) {
        return;
    }
    const ViewId vid = toViewId(id);
    const RectI frameRect{
        static_cast<std::int32_t>(std::lround(geometry.x())),
        static_cast<std::int32_t>(std::lround(geometry.y())),
        std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(geometry.width()))),
        std::max<std::int32_t>(1, static_cast<std::int32_t>(std::lround(geometry.height()))),
    };
    const RectI contentRect = m_compositor->frameToContentGeometry(vid, frameRect);
    const bool raw = hasFlag(flags, GeometryApplyFlags::Raw);
    const bool interactive = !raw && hasFlag(flags, GeometryApplyFlags::Interactive);
    const bool skipAnim = raw || hasFlag(flags, GeometryApplyFlags::SkipAnimation);
    (void)m_compositor->setViewGeometry(vid, contentRect, interactive, /*forceConfigure=*/false, skipAnim);
}

void PhosphorHost::moveToOutput(WindowId id, PhosphorCompositor::OutputId outputId)
{
    if (!m_compositor || !id.isValid() || !outputId.isValid()) {
        return;
    }
    (void)m_compositor->moveViewToOutput(toViewId(id), toCompositorOutputId(outputId));
}

void PhosphorHost::moveToDesktop(WindowId id, const QString& desktopId)
{
    if (!m_compositor || !id.isValid() || desktopId.isEmpty()) {
        return;
    }
    const QByteArray utf8 = desktopId.toUtf8();
    const WorkspaceId ws =
        m_compositor->workspaceByUuid(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
    if (ws.isValid()) {
        (void)m_compositor->moveViewToWorkspace(toViewId(id), ws);
    }
}

void PhosphorHost::setMaximized(WindowId id, bool horizontal, bool vertical)
{
    if (!m_compositor || !id.isValid()) {
        return;
    }
    (void)m_compositor->setViewMaximized(toViewId(id), horizontal || vertical);
}

void PhosphorHost::setFullscreen(WindowId id, bool fullscreen)
{
    if (!m_compositor || !id.isValid()) {
        return;
    }
    (void)m_compositor->setViewFullscreen(toViewId(id), fullscreen);
}

void PhosphorHost::setKeepAbove(WindowId id, bool keepAbove)
{
    if (!m_compositor || !id.isValid()) {
        return;
    }
    (void)m_compositor->setViewKeepAbove(toViewId(id), keepAbove);
}

void PhosphorHost::setKeepBelow(WindowId id, bool keepBelow)
{
    if (!m_compositor || !id.isValid()) {
        return;
    }
    (void)m_compositor->setViewKeepBelow(toViewId(id), keepBelow);
}

void PhosphorHost::setNoBorder(WindowId id, bool noBorder)
{
    if (!m_compositor || !id.isValid()) {
        return;
    }
    const ViewHot* const vh = m_compositor->views().hot(toViewId(id));
    // The end of a rule does not give a border to a client that asked for none.
    (void)m_compositor->setViewNoBorder(toViewId(id), noBorder || (vh && vh->clientNoBorder));
}

void PhosphorHost::activateWindow(WindowId id)
{
    if (!m_compositor || !id.isValid()) {
        return;
    }
    const ViewId vid = toViewId(id);
    if (m_compositor->isViewVisibleOnActiveWorkspace(vid)) {
        m_compositor->raiseView(vid);
        m_compositor->focusView(vid);
    }
}

void PhosphorHost::raiseWindow(WindowId id)
{
    if (!m_compositor || !id.isValid()) {
        return;
    }
    m_compositor->raiseView(toViewId(id));
}

std::int64_t PhosphorHost::monotonicMs() const
{
    if (!m_compositor) {
        return 0;
    }
    return static_cast<std::int64_t>(m_compositor->currentMonotonicNs() / 1'000'000ULL);
}

TimerToken PhosphorHost::scheduleOutputTimer(PhosphorCompositor::OutputId outputId, int delayMs)
{
    if (!isOutputAlive(outputId)) {
        return {};
    }
    const TimerToken token{m_nextTimerToken++};
    auto timer = std::make_unique<QTimer>();
    timer->setSingleShot(true);
    timer->setInterval(std::max(0, delayMs));
    QTimer* raw = timer.get();
    QObject::connect(raw, &QTimer::timeout, this, [this, outputId, token]() {
        const auto it = m_timers.find(token);
        if (it == m_timers.end()) {
            return;
        }
        std::unique_ptr<QTimer> finished = std::move(it->second.timer);
        m_timers.erase(it);
        if (finished) {
            finished->stop();
            finished.release()->deleteLater();
        }
        if (!isOutputAlive(outputId)) {
            return;
        }
        dispatchToObservers([outputId, token](IHostObserver* obs) {
            obs->onOutputTimerFired(outputId, token);
        });
    });
    m_timers.emplace(token, PendingTimer{outputId, std::move(timer)});
    raw->start();
    return token;
}

void PhosphorHost::cancelOutputTimer(TimerToken token)
{
    if (!token.isValid()) {
        return;
    }
    m_timers.erase(token);
}

void PhosphorHost::requestRepaint(PhosphorCompositor::OutputId outputId)
{
    if (!m_compositor) {
        return;
    }
    if (!outputId.isValid()) {
        m_compositor->damageAllOutputs();
        return;
    }
    const OutputId oid = toCompositorOutputId(outputId);
    if (OutputDamageRing* const ring = m_compositor->outputDamageRing(oid)) {
        ring->addWhole();
    }
    if (OutputFrameScheduler* const sched = m_compositor->outputScheduler(oid)) {
        sched->markDamage();
    }
}

} // namespace Phosphor
