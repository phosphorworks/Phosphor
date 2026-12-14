// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/WorkspacesIpcTarget.h>

#include <core/Compositor.h>
#include <placement/PlacementController.h>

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

WorkspacesIpcTarget::WorkspacesIpcTarget(Compositor* compositor, PlacementController* placement,
                                         PhosphorIpc::IpcRouter* router, QObject* parent)
    : QObject(parent)
    , m_compositor(compositor)
    , m_placement(placement)
    , m_router(router)
{
    if (m_placement) {
        QObject::connect(m_placement, &PlacementController::workspaceChanged, this, [this](WorkspaceId active) {
            const QVariantMap desc = describeWorkspace(active);
            Q_EMIT workspaceChanged(desc);
            if (m_router) {
                m_router->broadcastEvent(QStringLiteral("workspaces"), QStringLiteral("workspaceChanged"),
                                         QJsonArray{QJsonObject::fromVariantMap(desc)});
            }
        });
        QObject::connect(m_placement, &PlacementController::workspacesUpdated, this, [this]() {
            const QVariantList all = list();
            Q_EMIT workspacesUpdated(all);
            if (m_router) {
                m_router->broadcastEvent(QStringLiteral("workspaces"), QStringLiteral("workspacesUpdated"),
                                         QJsonArray{QJsonArray::fromVariantList(all)});
            }
        });
    }
}

WorkspaceId WorkspacesIpcTarget::resolveWorkspace(const QString& workspace) const noexcept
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

ViewId WorkspacesIpcTarget::resolveView(const QString& windowId) const noexcept
{
    if (!m_compositor || windowId.isEmpty()) {
        return {};
    }
    if (m_placement) {
        const ViewId vid = m_placement->resolveViewByWindowId(windowId);
        if (vid.isValid()) {
            return vid;
        }
    }
    const QByteArray utf8 = windowId.toUtf8();
    const ViewId byStable =
        m_compositor->viewIdFromStableId(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
    if (byStable.isValid()) {
        return byStable;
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

QVariantMap WorkspacesIpcTarget::describeWorkspace(WorkspaceId id) const
{
    if (!m_compositor || !id.isValid()) {
        return {};
    }
    const WorkspaceHot* const wh = m_compositor->workspaces().hot(id);
    const WorkspaceCold* const wc = m_compositor->workspaces().cold(id);
    if (!wh || !wc) {
        return {};
    }
    int windowCount = 0;
    for (const ViewId vid : m_compositor->views().ids()) {
        if (const ViewHot* const vh = m_compositor->views().hot(vid); vh && vh->mapped && vh->workspace == id) {
            ++windowCount;
        }
    }
    return QVariantMap{
        {QStringLiteral("id"), QString::number(id.raw)},
        {QStringLiteral("uuid"), toQString(wc->uuid)},
        {QStringLiteral("number"), static_cast<int>(wh->number)},
        {QStringLiteral("name"), toQString(wc->name)},
        {QStringLiteral("active"), wh->active},
        {QStringLiteral("windowCount"), windowCount},
    };
}

QVariantList WorkspacesIpcTarget::list()
{
    QVariantList result;
    if (!m_compositor) {
        return result;
    }
    for (const WorkspaceId wid : m_compositor->orderedWorkspaces()) {
        result.push_back(describeWorkspace(wid));
    }
    return result;
}

bool WorkspacesIpcTarget::activate(const QString& workspace)
{
    const WorkspaceId wid = resolveWorkspace(workspace);
    if (!m_compositor || !wid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown workspace: %1").arg(workspace));
        return false;
    }
    return m_compositor->activateWorkspace(wid);
}

QVariantMap WorkspacesIpcTarget::create(const QString& name)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return {};
    }
    const QByteArray utf8 = name.toUtf8();
    const WorkspaceId wid =
        m_compositor->createWorkspace(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
    return describeWorkspace(wid);
}

bool WorkspacesIpcTarget::remove(const QString& workspace)
{
    const WorkspaceId wid = resolveWorkspace(workspace);
    if (!m_compositor || !wid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown workspace: %1").arg(workspace));
        return false;
    }
    if (!m_compositor->removeWorkspace(wid)) {
        sendErrorReply(QStringLiteral("Cannot remove the last remaining workspace"));
        return false;
    }
    return true;
}

bool WorkspacesIpcTarget::moveWindow(const QString& windowId, const QString& workspace)
{
    const ViewId vid = resolveView(windowId);
    const WorkspaceId wid = resolveWorkspace(workspace);
    if (!m_compositor || !vid.isValid() || !wid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window '%1' or workspace '%2'").arg(windowId, workspace));
        return false;
    }
    return m_compositor->moveViewToWorkspace(vid, wid);
}

} // namespace Phosphor
