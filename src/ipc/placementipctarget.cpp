// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/PlacementIpcTarget.h>

#include <core/Compositor.h>
#include <placement/PlacementController.h>

#include <PhosphorEngine/InteractiveResize.h>
#include <PhosphorEngineRuntime/AutotileService.h>
#include <PhosphorEngineRuntime/ScrollingService.h>
#include <PhosphorEngineRuntime/Settings.h>
#include <PhosphorEngineRuntime/TilingService.h>
#include <PhosphorEngineRuntime/WindowTracker.h>
#include <PhosphorScreens/Manager.h>

#include <QPoint>
#include <QStringList>

namespace Phosphor {

namespace {

[[nodiscard]] PhosphorEngine::ResizeEdges parseResizeEdges(const QString& spec)
{
    PhosphorEngine::ResizeEdges edges;
    const QStringList tokens = spec.toLower().split(QLatin1Char(','), Qt::SkipEmptyParts);
    for (const QString& raw : tokens) {
        const QString tok = raw.trimmed();
        if (tok == QLatin1String("left")) {
            edges |= PhosphorEngine::ResizeEdge::Left;
        } else if (tok == QLatin1String("right")) {
            edges |= PhosphorEngine::ResizeEdge::Right;
        } else if (tok == QLatin1String("top")) {
            edges |= PhosphorEngine::ResizeEdge::Top;
        } else if (tok == QLatin1String("bottom")) {
            edges |= PhosphorEngine::ResizeEdge::Bottom;
        }
    }
    return edges;
}

} // namespace

PlacementIpcTarget::PlacementIpcTarget(Compositor* compositor, PlacementController* placement, QObject* parent)
    : QObject(parent)
    , m_compositor(compositor)
    , m_placement(placement)
{
}

QVariantMap PlacementIpcTarget::status()
{
    QVariantMap out;
    const bool running = (m_placement != nullptr && m_placement->isRunning() && m_placement->runtime() != nullptr);
    out.insert(QStringLiteral("running"), running);
    out.insert(QStringLiteral("inProcess"), true);
    if (m_compositor) {
        out.insert(QStringLiteral("layoutTransactionsCompleted"),
                   static_cast<qulonglong>(m_compositor->layoutTransactions().completedCount()));
        out.insert(QStringLiteral("layoutTransactionsTimedOut"),
                   static_cast<qulonglong>(m_compositor->layoutTransactions().timedOutCount()));
        out.insert(QStringLiteral("hasActiveTransaction"), m_compositor->layoutTransactions().hasActiveTransaction());
    }
    if (running) {
        auto* rt = m_placement->runtime();
        out.insert(QStringLiteral("interactiveResizeTransactions"),
                   static_cast<qulonglong>(m_placement->interactiveResizeTransactionsStarted()));
        if (auto* sm = rt->screenManager()) {
            out.insert(QStringLiteral("screens"), sm->effectiveScreenIds());
        }
        if (auto* ts = rt->tilingService()) {
            out.insert(QStringLiteral("tilingEnabled"), ts->enabled());
            out.insert(QStringLiteral("managedScreens"), ts->managedScreens());
        }
        if (auto* ss = rt->scrollingService()) {
            out.insert(QStringLiteral("scrollingEnabled"),
                       rt->settings() != nullptr && rt->settings()->scrollingEnabled());
            out.insert(QStringLiteral("scrollingScreens"), ss->scrollingScreens());
        }
    }
    return out;
}

bool PlacementIpcTarget::retile(const QString& screenId)
{
    if (!m_placement || !m_placement->isRunning() || !m_placement->runtime()) {
        sendErrorReply(QStringLiteral("Placement runtime is not running"));
        return false;
    }
    if (auto* ts = m_placement->runtime()->tilingService()) {
        ts->retile(screenId);
        return true;
    }
    return false;
}

bool PlacementIpcTarget::toggleFloat(const QString& windowId)
{
    if (!m_compositor || !m_placement) {
        sendErrorReply(QStringLiteral("Placement runtime is not running"));
        return false;
    }
    const ViewId vid = m_placement->resolveViewByWindowId(windowId);
    const ViewHot* const vh = m_compositor->views().hot(vid);
    if (!vh) {
        sendErrorReply(QStringLiteral("Unknown window: %1").arg(windowId));
        return false;
    }
    const bool nextFloating = !vh->floating;
    if (m_placement->isRunning() && m_placement->runtime() && m_placement->runtime()->windowTracker()) {
        if (const ViewCold* const vc = m_compositor->views().cold(vid)) {
            const QString stableId =
                QString::fromUtf8(vc->stableId.data(), static_cast<qsizetype>(vc->stableId.size()));
            const QString appId = QString::fromUtf8(vc->appId.data(), static_cast<qsizetype>(vc->appId.size()));
            const QString canonicalId = appId.isEmpty() ? stableId : (appId + QLatin1Char('|') + stableId);
            m_placement->runtime()->windowTracker()->setWindowFloating(canonicalId, nextFloating);
            (void)m_compositor->setViewFloating(vid, nextFloating);
            return true;
        }
    }
    return m_compositor->setViewFloating(vid, nextFloating);
}

bool PlacementIpcTarget::resizeStep(const QString& windowId, const QString& edges, int dx, int dy)
{
    if (!m_placement || !m_placement->isRunning() || !m_placement->runtime()
        || !m_placement->runtime()->windowTracker()) {
        sendErrorReply(QStringLiteral("Placement runtime is not running"));
        return false;
    }
    const PhosphorEngine::ResizeEdges parsed = parseResizeEdges(edges);
    if (parsed == PhosphorEngine::ResizeEdges{}) {
        sendErrorReply(QStringLiteral("edges must contain one or more of left,right,top,bottom"));
        return false;
    }
    QString targetId = windowId;
    if (m_compositor) {
        const ViewId vid = m_placement->resolveViewByWindowId(windowId);
        if (const ViewCold* const vc = m_compositor->views().cold(vid)) {
            const QString stableId =
                QString::fromUtf8(vc->stableId.data(), static_cast<qsizetype>(vc->stableId.size()));
            const QString appId = QString::fromUtf8(vc->appId.data(), static_cast<qsizetype>(vc->appId.size()));
            targetId = appId.isEmpty() ? stableId : (appId + QLatin1Char('|') + stableId);
        }
    }
    auto* wt = m_placement->runtime()->windowTracker();
    if (wt->resizeWindowInteractiveStep(targetId, parsed, QPoint(dx, dy))) {
        return true;
    }
    if (targetId != windowId) {
        return wt->resizeWindowInteractiveStep(windowId, parsed, QPoint(dx, dy));
    }
    return false;
}

} // namespace Phosphor
