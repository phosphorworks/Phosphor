// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/WindowsIpcTarget.h>

#include <core/Compositor.h>
#include <placement/PlacementController.h>

#include <PhosphorEngineRuntime/WindowTracker.h>
#include <PhosphorIpc/IpcRouter.h>

#include <QJsonArray>
#include <QJsonObject>

namespace Phosphor {

namespace {

[[nodiscard]] QString toQString(std::string_view sv)
{
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

} // namespace

WindowsIpcTarget::WindowsIpcTarget(Compositor* compositor, PlacementController* placement,
                                   PhosphorIpc::IpcRouter* router, QObject* parent)
    : QObject(parent)
    , m_compositor(compositor)
    , m_placement(placement)
    , m_router(router)
{
    if (m_placement) {
        QObject::connect(m_placement, &PlacementController::viewOpened, this, [this](ViewId id) {
            broadcastViewEvent(QStringLiteral("windowOpened"), id);
        });
        QObject::connect(m_placement, &PlacementController::viewClosed, this, [this](ViewId id) {
            QString stableId;
            if (m_compositor) {
                if (const ViewCold* const vc = m_compositor->views().cold(id)) {
                    stableId = toQString(vc->stableId);
                }
            }
            if (stableId.isEmpty()) {
                stableId = QString::number(id.raw);
            }
            Q_EMIT windowClosed(stableId);
            if (m_router) {
                m_router->broadcastEvent(QStringLiteral("windows"), QStringLiteral("windowClosed"),
                                         QJsonArray{stableId});
            }
        });
        QObject::connect(m_placement, &PlacementController::viewFocused, this, [this](ViewId id) {
            QString stableId;
            if (m_compositor && id.isValid()) {
                if (const ViewCold* const vc = m_compositor->views().cold(id)) {
                    stableId = toQString(vc->stableId);
                }
            }
            Q_EMIT windowFocused(stableId);
            if (m_router) {
                m_router->broadcastEvent(QStringLiteral("windows"), QStringLiteral("windowFocused"),
                                         QJsonArray{stableId});
            }
        });
        QObject::connect(m_placement, &PlacementController::viewGeometryChanged, this, [this](ViewId id) {
            broadcastViewEvent(QStringLiteral("windowGeometryChanged"), id);
        });
        QObject::connect(m_placement, &PlacementController::viewMetadataChanged, this, [this](ViewId id) {
            broadcastViewEvent(QStringLiteral("windowMetadataChanged"), id);
        });
        QObject::connect(m_placement, &PlacementController::viewStateChanged, this, [this](ViewId id) {
            broadcastViewEvent(QStringLiteral("windowStateChanged"), id);
        });
    }
}

void WindowsIpcTarget::broadcastViewEvent(const QString& signalName, ViewId id)
{
    const QVariantMap desc = describeView(id);
    if (desc.isEmpty()) {
        return;
    }
    if (signalName == QLatin1String("windowOpened")) {
        Q_EMIT windowOpened(desc);
    } else if (signalName == QLatin1String("windowGeometryChanged")) {
        Q_EMIT windowGeometryChanged(desc);
    } else if (signalName == QLatin1String("windowMetadataChanged")) {
        Q_EMIT windowMetadataChanged(desc);
    } else if (signalName == QLatin1String("windowStateChanged")) {
        Q_EMIT windowStateChanged(desc);
    }
    if (m_router) {
        m_router->broadcastEvent(QStringLiteral("windows"), signalName, QJsonArray{QJsonObject::fromVariantMap(desc)});
    }
}

ViewId WindowsIpcTarget::resolveView(const QString& windowId) const noexcept
{
    if (!m_compositor || windowId.isEmpty()) {
        return {};
    }
    if (m_placement) {
        const ViewId byStable = m_placement->resolveViewByWindowId(windowId);
        if (byStable.isValid()) {
            return byStable;
        }
    } else {
        const QByteArray utf8 = windowId.toUtf8();
        const ViewId byStable =
            m_compositor->viewIdFromStableId(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
        if (byStable.isValid()) {
            return byStable;
        }
    }
    bool ok = false;
    const quint64 raw = windowId.toULongLong(&ok);
    if (ok && raw != 0) {
        const ViewId vid{raw};
        if (m_compositor->views().alive(vid)) {
            return vid;
        }
    }
    return {};
}

WorkspaceId WindowsIpcTarget::resolveWorkspace(const QString& workspace) const noexcept
{
    if (!m_compositor || workspace.isEmpty()) {
        return {};
    }
    bool ok = false;
    const uint num = workspace.toUInt(&ok);
    if (ok && num > 0) {
        const WorkspaceId byNum = m_compositor->workspaceByNumber(num);
        if (byNum.isValid()) {
            return byNum;
        }
    }
    const QByteArray utf8 = workspace.toUtf8();
    const std::string_view sv(utf8.constData(), static_cast<std::size_t>(utf8.size()));
    const WorkspaceId byUuid = m_compositor->workspaceByUuid(sv);
    if (byUuid.isValid()) {
        return byUuid;
    }
    for (const WorkspaceId wid : m_compositor->orderedWorkspaces()) {
        if (const WorkspaceCold* const wc = m_compositor->workspaces().cold(wid); wc && wc->name == sv) {
            return wid;
        }
    }
    return {};
}

OutputId WindowsIpcTarget::resolveOutput(const QString& outputName) const noexcept
{
    if (!m_compositor || outputName.isEmpty()) {
        return {};
    }
    const QByteArray utf8 = outputName.toUtf8();
    const std::string_view sv(utf8.constData(), static_cast<std::size_t>(utf8.size()));
    for (const OutputId oid : m_compositor->outputs().ids()) {
        if (const OutputCold* const oc = m_compositor->outputs().cold(oid); oc && oc->name == sv) {
            return oid;
        }
    }
    return {};
}

QVariantMap WindowsIpcTarget::describeView(ViewId id) const
{
    if (!m_compositor || !id.isValid()) {
        return {};
    }
    const ViewHot* const vh = m_compositor->views().hot(id);
    const ViewCold* const vc = m_compositor->views().cold(id);
    if (!vh || !vc) {
        return {};
    }
    const XdgToplevelHot* const tl = m_compositor->xdgToplevels().hot(vh->toplevel);
    const XdgToplevelCold* const tlc = m_compositor->xdgToplevels().cold(vh->toplevel);

    QString outputName;
    if (const OutputCold* const oc = m_compositor->outputs().cold(vh->output)) {
        outputName = toQString(oc->name);
    }
    int workspaceNumber = 0;
    QString workspaceUuid;
    if (const WorkspaceHot* const wh = m_compositor->workspaces().hot(vh->workspace)) {
        workspaceNumber = static_cast<int>(wh->number);
    }
    if (const WorkspaceCold* const wc = m_compositor->workspaces().cold(vh->workspace)) {
        workspaceUuid = toQString(wc->uuid);
    }

    QVariantList workspaceNumbers;
    for (const WorkspaceId wid : m_compositor->viewWorkspaces(id)) {
        if (const WorkspaceHot* const wh = m_compositor->workspaces().hot(wid)) {
            workspaceNumbers.append(static_cast<int>(wh->number));
        }
    }

    return QVariantMap{
        {QStringLiteral("id"), QString::number(id.raw)},
        {QStringLiteral("stableId"), toQString(vc->stableId)},
        {QStringLiteral("appId"), toQString(vc->appId)},
        {QStringLiteral("title"), toQString(vc->title)},
        {QStringLiteral("iconName"), tlc ? toQString(tlc->icon.name) : QString()},
        {QStringLiteral("output"), outputName},
        {QStringLiteral("workspace"), workspaceNumber},
        {QStringLiteral("workspaceUuid"), workspaceUuid},
        {QStringLiteral("workspaces"), workspaceNumbers},
        {QStringLiteral("x"), vh->geometry.x},
        {QStringLiteral("y"), vh->geometry.y},
        {QStringLiteral("width"), vh->geometry.width},
        {QStringLiteral("height"), vh->geometry.height},
        {QStringLiteral("mapped"), vh->mapped},
        {QStringLiteral("focused"), m_compositor->activeView() == id},
        {QStringLiteral("floating"), vh->floating},
        {QStringLiteral("maximized"), m_compositor->isViewMaximized(id)},
        {QStringLiteral("fullscreen"), m_compositor->isViewFullscreen(id)},
        {QStringLiteral("minimized"), vh->minimized},
        {QStringLiteral("sticky"), vh->sticky},
        {QStringLiteral("dialog"), m_compositor->isEffectiveDialog(vh->toplevel)},
        {QStringLiteral("modal"), tl ? tl->isModal : false},
        {QStringLiteral("urgent"), vh->urgent},
    };
}

QVariantList WindowsIpcTarget::list()
{
    QVariantList result;
    if (!m_compositor) {
        return result;
    }
    for (const ViewId vid : m_compositor->stackingOrder()) {
        if (const ViewHot* const vh = m_compositor->views().hot(vid); vh && vh->mapped) {
            result.push_back(describeView(vid));
        }
    }
    return result;
}

bool WindowsIpcTarget::focus(const QString& windowId)
{
    const ViewId vid = resolveView(windowId);
    if (!m_compositor || !vid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window: %1").arg(windowId));
        return false;
    }
    const ViewHot* vh = m_compositor->views().hot(vid);
    if (!vh || !vh->mapped) {
        return false;
    }
    const WorkspaceId activeWs = m_compositor->activeWorkspaceForOutput(vh->output);
    if (vh->workspace.isValid() && !m_compositor->isViewOnWorkspace(vid, activeWs)) {
        (void)m_compositor->activateWorkspace(vh->workspace, vh->output);
        vh = m_compositor->views().hot(vid);
        if (!vh || !vh->mapped) {
            return false;
        }
    }
    if (vh->minimized) {
        (void)m_compositor->setViewMinimized(vid, false);
    }
    m_compositor->raiseView(vid);
    m_compositor->focusView(vid);
    return true;
}

bool WindowsIpcTarget::close(const QString& windowId)
{
    const ViewId vid = resolveView(windowId);
    if (!m_compositor || !vid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window: %1").arg(windowId));
        return false;
    }
    m_compositor->closeView(vid);
    return true;
}

bool WindowsIpcTarget::moveToWorkspace(const QString& windowId, const QString& workspace)
{
    const ViewId vid = resolveView(windowId);
    const WorkspaceId wid = resolveWorkspace(workspace);
    if (!m_compositor || !vid.isValid() || !wid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window '%1' or workspace '%2'").arg(windowId, workspace));
        return false;
    }
    return m_compositor->moveViewToWorkspace(vid, wid);
}

bool WindowsIpcTarget::moveToOutput(const QString& windowId, const QString& outputName)
{
    const ViewId vid = resolveView(windowId);
    const OutputId oid = resolveOutput(outputName);
    if (!m_compositor || !vid.isValid() || !oid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window '%1' or output '%2'").arg(windowId, outputName));
        return false;
    }
    return m_compositor->moveViewToOutput(vid, oid);
}

bool WindowsIpcTarget::setFloating(const QString& windowId, bool floating)
{
    const ViewId vid = resolveView(windowId);
    if (!m_compositor || !vid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window: %1").arg(windowId));
        return false;
    }
    if (m_placement && m_placement->isRunning() && m_placement->runtime() && m_placement->runtime()->windowTracker()) {
        const QString canonicalId = m_placement->canonicalIdForView(vid);
        if (!canonicalId.isEmpty()) {
            m_placement->runtime()->windowTracker()->setWindowFloating(canonicalId, floating);
            // Keep compositor view state in sync even if the screen is unmanaged by a tiling engine.
            (void)m_compositor->setViewFloating(vid, floating);
            return true;
        }
    }
    return m_compositor->setViewFloating(vid, floating);
}

bool WindowsIpcTarget::setFullscreen(const QString& windowId, bool fullscreen)
{
    const ViewId vid = resolveView(windowId);
    if (!m_compositor || !vid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window: %1").arg(windowId));
        return false;
    }
    return m_compositor->setViewFullscreen(vid, fullscreen);
}

bool WindowsIpcTarget::setMaximized(const QString& windowId, bool maximized)
{
    const ViewId vid = resolveView(windowId);
    if (!m_compositor || !vid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window: %1").arg(windowId));
        return false;
    }
    return m_compositor->setViewMaximized(vid, maximized);
}

} // namespace Phosphor
