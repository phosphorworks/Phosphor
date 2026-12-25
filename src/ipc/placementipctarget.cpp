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
#include <PhosphorIpc/IpcProtocol.h>
#include <PhosphorScreens/Manager.h>

#include <QPoint>
#include <QStringList>

#include <optional>

namespace Phosphor {

namespace {

/// Nothing when @p spec names no edge, or anything that is no edge.
[[nodiscard]] std::optional<PhosphorEngine::ResizeEdges> parseResizeEdges(const QString& spec)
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
        } else {
            return std::nullopt;
        }
    }
    return edges == PhosphorEngine::ResizeEdges{} ? std::nullopt : std::optional(edges);
}

} // namespace

PlacementIpcTarget::PlacementIpcTarget(Compositor* compositor, PlacementController* placement, QObject* parent)
    : QObject(parent)
    , IpcTargetContext(compositor, placement)
{
}

bool PlacementIpcTarget::requireRuntime()
{
    return (m_placement && m_placement->isRunning() && m_placement->runtime())
        || fail(PhosphorIpc::ErrorCode::Unavailable, QStringLiteral("Placement runtime is not running"));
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

bool PlacementIpcTarget::reload()
{
    if (!requireRuntime()) {
        return false;
    }
    m_placement->runtime()->reloadChangedFiles();
    return true;
}

bool PlacementIpcTarget::retile(const QString& screenId)
{
    if (!requireRuntime()) {
        return false;
    }
    PhosphorEngineRuntime::EngineRuntime* const runtime = m_placement->runtime();
    if (auto* const screens = runtime->screenManager();
        !screenId.isEmpty() && screens && !screens->effectiveScreenIds().contains(screenId)) {
        return fail(PhosphorIpc::ErrorCode::NoScreen, QStringLiteral("Unknown screen: %1").arg(screenId));
    }
    auto* const tiling = runtime->tilingService();
    if (!tiling) {
        return fail(PhosphorIpc::ErrorCode::Unavailable, QStringLiteral("Tiling is not available"));
    }
    tiling->retile(screenId);
    return true;
}

bool PlacementIpcTarget::toggleFloat(const QString& windowId)
{
    const ViewId vid = requireView(windowId);
    if (!vid.isValid()) {
        return false;
    }
    const bool nextFloating = !m_compositor->views().hot(vid)->floating;
    if (m_placement && m_placement->isRunning() && m_placement->runtime() && m_placement->runtime()->windowTracker()) {
        const QString canonicalId = m_placement->engineWindowIdForView(vid);
        if (!canonicalId.isEmpty()) {
            m_placement->runtime()->windowTracker()->setWindowFloating(canonicalId, nextFloating);
            (void)m_compositor->setViewFloating(vid, nextFloating);
            return true;
        }
    }
    if (!m_compositor->setViewFloating(vid, nextFloating)) {
        return fail(PhosphorIpc::ErrorCode::NotSupported,
                    QStringLiteral("Cannot change the floating state of window: %1").arg(windowId));
    }
    return true;
}

bool PlacementIpcTarget::resizeStep(const QString& windowId, const QString& edges, int dx, int dy)
{
    if (!requireRuntime()) {
        return false;
    }
    auto* const tracker = m_placement->runtime()->windowTracker();
    if (!tracker) {
        return fail(PhosphorIpc::ErrorCode::Unavailable, QStringLiteral("Placement runtime is not running"));
    }
    const std::optional<PhosphorEngine::ResizeEdges> parsed = parseResizeEdges(edges);
    if (!parsed) {
        return failArgument(QLatin1StringView("edges"),
                            QStringLiteral("edges must contain one or more of left,right,top,bottom: %1").arg(edges));
    }
    const ViewId vid = requireView(windowId);
    if (!vid.isValid()) {
        return false;
    }
    const QString canonicalId = m_placement->engineWindowIdForView(vid);
    const QPoint step(dx, dy);
    if (!canonicalId.isEmpty() && tracker->resizeWindowInteractiveStep(canonicalId, *parsed, step)) {
        return true;
    }
    if (canonicalId != windowId && tracker->resizeWindowInteractiveStep(windowId, *parsed, step)) {
        return true;
    }
    return fail(PhosphorIpc::ErrorCode::NotSupported,
                QStringLiteral("The layout cannot resize this window: %1").arg(windowId));
}

} // namespace Phosphor
