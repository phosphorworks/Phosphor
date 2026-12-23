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
        QObject::connect(m_placement, &PlacementController::tabGroupsChanged, this, [this]() {
            const QVariantList groups = listGroups();
            Q_EMIT tabGroupsChanged(groups);
            if (m_router) {
                m_router->broadcastEvent(QStringLiteral("windows"), QStringLiteral("tabGroupsChanged"),
                                         QJsonArray{QJsonArray::fromVariantList(groups)});
            }
        });
        QObject::connect(m_placement, &PlacementController::portalsChanged, this, [this]() {
            const QVariantList portals = listPortals();
            Q_EMIT portalsChanged(portals);
            if (m_router) {
                m_router->broadcastEvent(QStringLiteral("windows"), QStringLiteral("portalsChanged"),
                                         QJsonArray{QJsonArray::fromVariantList(portals)});
            }
        });
        QObject::connect(m_placement, &PlacementController::scratchpadsChanged, this, [this]() {
            const QVariantList pads = listScratchpads();
            Q_EMIT scratchpadsChanged(pads);
            if (m_router) {
                m_router->broadcastEvent(QStringLiteral("windows"), QStringLiteral("scratchpadsChanged"),
                                         QJsonArray{QJsonArray::fromVariantList(pads)});
            }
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
        return m_placement->resolveViewByWindowId(windowId);
    }
    const QByteArray utf8 = windowId.toUtf8();
    const std::string_view utf8View(utf8.constData(), static_cast<std::size_t>(utf8.size()));
    const ViewId byStable = m_compositor->viewIdFromStableId(utf8View);
    if (byStable.isValid()) {
        return byStable;
    }
    const ViewId byForeign = m_compositor->viewIdFromForeignIdentifier(utf8View);
    if (byForeign.isValid()) {
        return byForeign;
    }
    const qsizetype pipe = windowId.lastIndexOf(QLatin1Char('|'));
    if (pipe >= 0 && pipe + 1 < windowId.size()) {
        const QByteArray suffix = windowId.mid(pipe + 1).toUtf8();
        const std::string_view suffixView(suffix.constData(), static_cast<std::size_t>(suffix.size()));
        const ViewId bySuffix = m_compositor->viewIdFromStableId(suffixView);
        if (bySuffix.isValid()) {
            return bySuffix;
        }
        const ViewId bySuffixForeign = m_compositor->viewIdFromForeignIdentifier(suffixView);
        if (bySuffixForeign.isValid()) {
            return bySuffixForeign;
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

TabGroupId WindowsIpcTarget::resolveGroup(const QString& groupOrWindowId) const noexcept
{
    if (!m_compositor || groupOrWindowId.isEmpty()) {
        return {};
    }
    static constexpr QLatin1StringView kGroupPrefix("group:");
    if (groupOrWindowId.startsWith(kGroupPrefix)) {
        bool ok = false;
        const quint64 raw = groupOrWindowId.mid(kGroupPrefix.size()).toULongLong(&ok);
        if (ok && raw != 0) {
            const TabGroupId gid{raw};
            if (m_compositor->tabGroups().alive(gid)) {
                return gid;
            }
        }
        return {};
    }
    const ViewId vid = resolveView(groupOrWindowId);
    if (vid.isValid()) {
        if (const ViewHot* const vh = m_compositor->views().hot(vid);
            vh && vh->tabGroup.isValid() && m_compositor->tabGroups().alive(vh->tabGroup)) {
            return vh->tabGroup;
        }
        return {};
    }
    bool ok = false;
    const quint64 raw = groupOrWindowId.toULongLong(&ok);
    if (ok && raw != 0) {
        const TabGroupId gid{raw};
        if (m_compositor->tabGroups().alive(gid)) {
            return gid;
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

    QString tabGroupStr;
    int tabIndex = -1;
    int tabCount = 0;
    if (vh->tabGroup.isValid()) {
        if (const TabGroupCold* const tgc = m_compositor->tabGroups().cold(vh->tabGroup)) {
            tabGroupStr = QStringLiteral("group:%1").arg(vh->tabGroup.raw);
            tabCount = static_cast<int>(tgc->views.size());
            for (std::size_t i = 0; i < tgc->views.size(); ++i) {
                if (tgc->views[i] == id) {
                    tabIndex = static_cast<int>(i);
                    break;
                }
            }
        }
    }

    QStringList tags;
    for (const std::string& t : vc->tags) {
        tags.append(toQString(t));
    }

    const RectI frame = m_compositor->viewFrameGeometry(id);

    return QVariantMap{
        {QStringLiteral("id"), QString::number(id.raw)},
        {QStringLiteral("stableId"), toQString(vc->stableId)},
        {QStringLiteral("foreignToplevelId"), toQString(m_compositor->foreignToplevelIdForView(id))},
        {QStringLiteral("appId"), toQString(vc->appId)},
        {QStringLiteral("title"), toQString(vc->title)},
        {QStringLiteral("windowTag"), toQString(vc->windowTag)},
        {QStringLiteral("windowDescription"), toQString(vc->windowDescription)},
        {QStringLiteral("iconName"), tlc ? toQString(tlc->icon.name) : QString()},
        {QStringLiteral("hasIconBuffer"), tlc ? !tlc->icon.buffers.empty() : false},
        {QStringLiteral("iconRevision"), static_cast<qulonglong>(vh->iconRevision)},
        {QStringLiteral("output"), outputName},
        {QStringLiteral("workspace"), workspaceNumber},
        {QStringLiteral("workspaceUuid"), workspaceUuid},
        {QStringLiteral("workspaces"), workspaceNumbers},
        {QStringLiteral("tags"), tags},
        {QStringLiteral("tabGroup"), tabGroupStr},
        {QStringLiteral("tabIndex"), tabIndex},
        {QStringLiteral("tabCount"), tabCount},
        {QStringLiteral("x"), vh->geometry.x},
        {QStringLiteral("y"), vh->geometry.y},
        {QStringLiteral("width"), vh->geometry.width},
        {QStringLiteral("height"), vh->geometry.height},
        {QStringLiteral("frameX"), frame.x},
        {QStringLiteral("frameY"), frame.y},
        {QStringLiteral("frameWidth"), frame.width},
        {QStringLiteral("frameHeight"), frame.height},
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
        {QStringLiteral("private"), vh->privateInCapture},
        {QStringLiteral("blockedFromCapture"), m_compositor->isViewBlockedFromScreencast(id)},
        {QStringLiteral("scratchpad"), toQString(m_compositor->scratchpadNameForView(id))},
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

QVariantMap WindowsIpcTarget::get(const QString& windowId)
{
    const ViewId vid = resolveView(windowId);
    if (!m_compositor || !vid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window: %1").arg(windowId));
        return {};
    }
    return describeView(vid);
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
    if (vh->minimized) {
        (void)m_compositor->setViewMinimized(vid, false);
        vh = m_compositor->views().hot(vid);
        if (!vh || !vh->mapped) {
            return false;
        }
    }
    if (vh->tabGroup.isValid()) {
        if (const TabGroupHot* const tgh = m_compositor->tabGroups().hot(vh->tabGroup); tgh && tgh->activeView != vid) {
            (void)m_compositor->activateTabInGroup(vh->tabGroup, vid);
            vh = m_compositor->views().hot(vid);
            if (!vh || !vh->mapped) {
                return false;
            }
        }
    }
    if (!m_compositor->isViewVisibleOnActiveWorkspace(vid) && vh->workspace.isValid()) {
        (void)m_compositor->activateWorkspace(vh->workspace, vh->output);
        vh = m_compositor->views().hot(vid);
        if (!vh || !vh->mapped) {
            return false;
        }
    }
    m_compositor->raiseView(vid);
    m_compositor->focusView(vid);
    return true;
}

bool WindowsIpcTarget::focusDirection(const QString& direction)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    const QString norm = direction.trimmed().toLower();
    WorkspaceDirection dir = WorkspaceDirection::Right;
    if (norm == QLatin1String("left")) {
        dir = WorkspaceDirection::Left;
    } else if (norm == QLatin1String("right")) {
        dir = WorkspaceDirection::Right;
    } else if (norm == QLatin1String("up")) {
        dir = WorkspaceDirection::Up;
    } else if (norm == QLatin1String("down")) {
        dir = WorkspaceDirection::Down;
    } else {
        sendErrorReply(QStringLiteral("Unknown direction: %1").arg(direction));
        return false;
    }
    return m_compositor->focusViewInDirection(dir);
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
        const QString canonicalId = m_placement->engineWindowIdForView(vid);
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

QVariantList WindowsIpcTarget::listGroups()
{
    QVariantList result;
    if (!m_compositor) {
        return result;
    }
    for (const TabGroupId gid : m_compositor->tabGroups().ids()) {
        const TabGroupHot* const gh = m_compositor->tabGroups().hot(gid);
        const TabGroupCold* const gc = m_compositor->tabGroups().cold(gid);
        if (!gh || !gc) {
            continue;
        }
        QStringList windows;
        for (const ViewId vid : gc->views) {
            if (const ViewCold* const vc = m_compositor->views().cold(vid)) {
                windows.append(toQString(vc->stableId));
            }
        }
        QString activeWindow;
        if (const ViewCold* const avc = m_compositor->views().cold(gh->activeView)) {
            activeWindow = toQString(avc->stableId);
        }
        int wsNumber = 0;
        if (const WorkspaceHot* const wh = m_compositor->workspaces().hot(gh->workspace)) {
            wsNumber = static_cast<int>(wh->number);
        }
        const RectI own = m_compositor->ownTabGroupGeometry(*gh);
        const RectI place = own.isEmpty() ? gh->geometry : own;
        result.append(QVariantMap{
            {QStringLiteral("id"), QStringLiteral("group:%1").arg(gid.raw)},
            {QStringLiteral("activeWindow"), activeWindow},
            {QStringLiteral("workspace"), wsNumber},
            {QStringLiteral("windowCount"), static_cast<int>(gc->views.size())},
            {QStringLiteral("windows"), windows},
            {QStringLiteral("x"), place.x},
            {QStringLiteral("y"), place.y},
            {QStringLiteral("width"), place.width},
            {QStringLiteral("height"), place.height},
        });
    }
    return result;
}

QString WindowsIpcTarget::createGroup(const QString& windowId)
{
    const ViewId vid = resolveView(windowId);
    if (!m_compositor || !vid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window: %1").arg(windowId));
        return {};
    }
    const TabGroupId gid = m_compositor->createTabGroup(vid);
    if (!gid.isValid()) {
        sendErrorReply(QStringLiteral("Cannot create tab group for window: %1").arg(windowId));
        return {};
    }
    return QStringLiteral("group:%1").arg(gid.raw);
}

bool WindowsIpcTarget::addToGroup(const QString& groupOrWindowId, const QString& windowId)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    const ViewId vid = resolveView(windowId);
    if (!vid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window: %1").arg(windowId));
        return false;
    }
    TabGroupId gid = resolveGroup(groupOrWindowId);
    ViewId createdAnchor;
    if (!gid.isValid()) {
        const ViewId anchorVid = resolveView(groupOrWindowId);
        if (!anchorVid.isValid() || anchorVid == vid) {
            sendErrorReply(QStringLiteral("Unknown tab group or anchor window: %1").arg(groupOrWindowId));
            return false;
        }
        gid = m_compositor->createTabGroup(anchorVid);
        if (!gid.isValid()) {
            sendErrorReply(QStringLiteral("Cannot create tab group for anchor window: %1").arg(groupOrWindowId));
            return false;
        }
        createdAnchor = anchorVid;
    }
    if (!m_compositor->addViewToTabGroup(gid, vid)) {
        if (createdAnchor.isValid()) {
            (void)m_compositor->removeViewFromTabGroup(createdAnchor);
        }
        sendErrorReply(QStringLiteral("Failed to add window '%1' to group").arg(windowId));
        return false;
    }
    return true;
}

bool WindowsIpcTarget::removeFromGroup(const QString& windowId)
{
    const ViewId vid = resolveView(windowId);
    if (!m_compositor || !vid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window: %1").arg(windowId));
        return false;
    }
    if (!m_compositor->removeViewFromTabGroup(vid)) {
        sendErrorReply(QStringLiteral("Window is not in a tab group: %1").arg(windowId));
        return false;
    }
    return true;
}

bool WindowsIpcTarget::activateTab(const QString& groupOrWindowId, const QString& windowId)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    const ViewId targetView = windowId.isEmpty() ? resolveView(groupOrWindowId) : resolveView(windowId);
    TabGroupId gid;
    if (windowId.isEmpty()) {
        if (const ViewHot* const vh = targetView.isValid() ? m_compositor->views().hot(targetView) : nullptr) {
            gid = vh->tabGroup;
        }
    } else {
        gid = resolveGroup(groupOrWindowId);
    }
    if (!gid.isValid() || !targetView.isValid()) {
        sendErrorReply(QStringLiteral("Unknown tab group or window"));
        return false;
    }
    if (!m_compositor->activateTabInGroup(gid, targetView)) {
        sendErrorReply(QStringLiteral("Window does not belong to the specified tab group"));
        return false;
    }
    return true;
}

bool WindowsIpcTarget::cycleTab(const QString& groupOrWindowId, int delta)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    const TabGroupId gid = resolveGroup(groupOrWindowId);
    if (!gid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown tab group or grouped window: %1").arg(groupOrWindowId));
        return false;
    }
    if (!m_compositor->cycleTabInGroup(gid, delta)) {
        sendErrorReply(QStringLiteral("Tab group requires at least two windows to cycle"));
        return false;
    }
    return true;
}

bool WindowsIpcTarget::addTag(const QString& windowId, const QString& tag)
{
    const ViewId vid = resolveView(windowId);
    if (!m_compositor || !vid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window: %1").arg(windowId));
        return false;
    }
    const QByteArray utf8 = tag.toUtf8();
    if (!m_compositor->addViewTag(vid, std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())))) {
        sendErrorReply(QStringLiteral("Invalid tag name or tag limit reached: %1").arg(tag));
        return false;
    }
    return true;
}

bool WindowsIpcTarget::removeTag(const QString& windowId, const QString& tag)
{
    const ViewId vid = resolveView(windowId);
    if (!m_compositor || !vid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window: %1").arg(windowId));
        return false;
    }
    const QByteArray utf8 = tag.toUtf8();
    if (!m_compositor->removeViewTag(vid, std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())))) {
        sendErrorReply(QStringLiteral("Invalid tag name: %1").arg(tag));
        return false;
    }
    return true;
}

bool WindowsIpcTarget::setTags(const QString& windowId, const QStringList& tags)
{
    const ViewId vid = resolveView(windowId);
    if (!m_compositor || !vid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window: %1").arg(windowId));
        return false;
    }
    std::vector<std::string> stdTags;
    stdTags.reserve(static_cast<std::size_t>(tags.size()));
    for (const QString& t : tags) {
        const QByteArray utf8 = t.toUtf8();
        stdTags.emplace_back(utf8.constData(), static_cast<std::size_t>(utf8.size()));
    }
    if (!m_compositor->setViewTags(vid, stdTags)) {
        sendErrorReply(QStringLiteral("Invalid tag list or tag limit reached"));
        return false;
    }
    return true;
}

bool WindowsIpcTarget::setPrivate(const QString& windowId, bool isPrivate)
{
    const ViewId vid = resolveView(windowId);
    if (!m_compositor || !vid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window: %1").arg(windowId));
        return false;
    }
    return m_compositor->setViewPrivate(vid, isPrivate);
}

QVariantMap WindowsIpcTarget::createPortal(const QString& windowId, int x, int y, int width, int height)
{
    const ViewId vid = resolveView(windowId);
    if (!m_compositor || !vid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window: %1").arg(windowId));
        return {};
    }
    RectI geom;
    if (width > 0 && height > 0) {
        geom = RectI{x, y, width, height};
    }
    const std::uint64_t pid = m_compositor->createPortalMirror(vid, geom);
    if (pid == 0) {
        sendErrorReply(QStringLiteral("Cannot create portal mirror for window: %1").arg(windowId));
        return {};
    }
    const PortalMirror* const pm = m_compositor->findPortalMirror(pid);
    if (!pm) {
        return {};
    }
    QString stableId;
    if (const ViewCold* const vc = m_compositor->views().cold(pm->sourceView)) {
        stableId = toQString(vc->stableId);
    }
    return QVariantMap{
        {QStringLiteral("id"), QStringLiteral("portal:%1").arg(pm->id)},
        {QStringLiteral("windowId"), stableId},
        {QStringLiteral("x"), pm->geometry.x},
        {QStringLiteral("y"), pm->geometry.y},
        {QStringLiteral("width"), pm->geometry.width},
        {QStringLiteral("height"), pm->geometry.height},
        {QStringLiteral("opacity"), static_cast<double>(pm->opacity)},
    };
}

bool WindowsIpcTarget::removePortal(const QString& portalOrWindowId)
{
    if (!m_compositor || portalOrWindowId.isEmpty()) {
        sendErrorReply(QStringLiteral("Unknown portal or window"));
        return false;
    }
    static constexpr QLatin1StringView kPortalPrefix("portal:");
    if (portalOrWindowId.startsWith(kPortalPrefix)) {
        bool ok = false;
        const quint64 pid = portalOrWindowId.mid(kPortalPrefix.size()).toULongLong(&ok);
        if (ok && pid != 0 && m_compositor->removePortalMirror(pid)) {
            return true;
        }
        sendErrorReply(QStringLiteral("Unknown portal: %1").arg(portalOrWindowId));
        return false;
    }
    const ViewId vid = resolveView(portalOrWindowId);
    if (vid.isValid()) {
        if (m_compositor->removePortalsForView(vid)) {
            return true;
        }
        sendErrorReply(QStringLiteral("Window has no active portal mirror: %1").arg(portalOrWindowId));
        return false;
    }
    bool ok = false;
    const quint64 pid = portalOrWindowId.toULongLong(&ok);
    if (ok && pid != 0 && m_compositor->removePortalMirror(pid)) {
        return true;
    }
    sendErrorReply(QStringLiteral("Unknown portal or window: %1").arg(portalOrWindowId));
    return false;
}

bool WindowsIpcTarget::togglePortal(const QString& windowId)
{
    const ViewId vid = resolveView(windowId);
    if (!m_compositor || !vid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window: %1").arg(windowId));
        return false;
    }
    if (!m_compositor->togglePortalMirror(vid)) {
        sendErrorReply(QStringLiteral("Cannot toggle portal mirror for window: %1").arg(windowId));
        return false;
    }
    return true;
}

QVariantList WindowsIpcTarget::listPortals()
{
    QVariantList out;
    if (!m_compositor) {
        return out;
    }
    for (const PortalMirror& pm : m_compositor->portalMirrors()) {
        QString stableId;
        if (const ViewCold* const vc = m_compositor->views().cold(pm.sourceView)) {
            stableId = toQString(vc->stableId);
        }
        out.append(QVariantMap{
            {QStringLiteral("id"), QStringLiteral("portal:%1").arg(pm.id)},
            {QStringLiteral("windowId"), stableId},
            {QStringLiteral("x"), pm.geometry.x},
            {QStringLiteral("y"), pm.geometry.y},
            {QStringLiteral("width"), pm.geometry.width},
            {QStringLiteral("height"), pm.geometry.height},
            {QStringLiteral("opacity"), static_cast<double>(pm.opacity)},
        });
    }
    return out;
}

bool WindowsIpcTarget::setPortalGeometry(const QString& portalId, int x, int y, int width, int height)
{
    if (!m_compositor || portalId.isEmpty() || width <= 0 || height <= 0) {
        sendErrorReply(QStringLiteral("Invalid portal id or geometry"));
        return false;
    }
    static constexpr QLatin1StringView kPortalPrefix("portal:");
    const QString numStr = portalId.startsWith(kPortalPrefix) ? portalId.mid(kPortalPrefix.size()) : portalId;
    bool ok = false;
    const quint64 pid = numStr.toULongLong(&ok);
    if (!ok || pid == 0 || !m_compositor->setPortalMirrorGeometry(pid, RectI{x, y, width, height})) {
        sendErrorReply(QStringLiteral("Unknown portal: %1").arg(portalId));
        return false;
    }
    return true;
}

bool WindowsIpcTarget::bindScratchpad(const QString& name, const QString& windowId, const QString& scope,
                                      const QString& project)
{
    const ViewId vid = resolveView(windowId);
    if (!m_compositor || !vid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window: %1").arg(windowId));
        return false;
    }
    const QByteArray scopeUtf8 = scope.toUtf8();
    ScratchpadScope parsedScope = ScratchpadScope::Global;
    if (!parseScratchpadScope(std::string_view(scopeUtf8.constData(), static_cast<std::size_t>(scopeUtf8.size())),
                              parsedScope)) {
        sendErrorReply(QStringLiteral("Unknown scratchpad scope: %1").arg(scope));
        return false;
    }
    const QByteArray nameUtf8 = name.toUtf8();
    const QByteArray projectUtf8 = project.toUtf8();
    if (!m_compositor->bindScratchpad(
            std::string_view(nameUtf8.constData(), static_cast<std::size_t>(nameUtf8.size())), vid, parsedScope,
            std::string_view(projectUtf8.constData(), static_cast<std::size_t>(projectUtf8.size())))) {
        sendErrorReply(QStringLiteral("Failed to bind scratchpad: %1").arg(name));
        return false;
    }
    return true;
}

bool WindowsIpcTarget::unbindScratchpad(const QString& name)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    const QByteArray nameUtf8 = name.toUtf8();
    if (!m_compositor->unbindScratchpad(
            std::string_view(nameUtf8.constData(), static_cast<std::size_t>(nameUtf8.size())))) {
        sendErrorReply(QStringLiteral("Unknown scratchpad: %1").arg(name));
        return false;
    }
    return true;
}

bool WindowsIpcTarget::toggleScratchpad(const QString& name)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    const QByteArray nameUtf8 = name.toUtf8();
    if (!m_compositor->toggleScratchpad(
            std::string_view(nameUtf8.constData(), static_cast<std::size_t>(nameUtf8.size())))) {
        sendErrorReply(QStringLiteral("Unknown or unavailable scratchpad: %1").arg(name));
        return false;
    }
    return true;
}

bool WindowsIpcTarget::showScratchpad(const QString& name)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    const QByteArray nameUtf8 = name.toUtf8();
    if (!m_compositor->showScratchpad(
            std::string_view(nameUtf8.constData(), static_cast<std::size_t>(nameUtf8.size())))) {
        sendErrorReply(QStringLiteral("Unknown or unavailable scratchpad: %1").arg(name));
        return false;
    }
    return true;
}

bool WindowsIpcTarget::hideScratchpad(const QString& name)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    const QByteArray nameUtf8 = name.toUtf8();
    if (!m_compositor->hideScratchpad(
            std::string_view(nameUtf8.constData(), static_cast<std::size_t>(nameUtf8.size())))) {
        sendErrorReply(QStringLiteral("Unknown or unavailable scratchpad: %1").arg(name));
        return false;
    }
    return true;
}

QVariantList WindowsIpcTarget::listScratchpads()
{
    QVariantList out;
    if (!m_compositor) {
        return out;
    }
    for (const ScratchpadEntry& entry : m_compositor->scratchpads()) {
        QString stableId;
        bool visibleNow = false;
        if (const ViewCold* const vc = m_compositor->views().cold(entry.view)) {
            stableId = toQString(vc->stableId);
        }
        if (const ViewHot* const vh = m_compositor->views().hot(entry.view)) {
            visibleNow = vh->mapped && !vh->minimized && m_compositor->isViewVisibleOnActiveWorkspace(entry.view);
        }
        int wsNumber = 0;
        if (entry.boundWorkspace.isValid()) {
            if (const WorkspaceHot* const wh = m_compositor->workspaces().hot(entry.boundWorkspace)) {
                wsNumber = static_cast<int>(wh->number);
            }
        }
        out.append(QVariantMap{
            {QStringLiteral("name"), toQString(entry.name)},
            {QStringLiteral("scope"), toQString(scratchpadScopeName(entry.scope))},
            {QStringLiteral("project"), toQString(entry.projectName)},
            {QStringLiteral("workspace"), wsNumber},
            {QStringLiteral("windowId"), stableId},
            {QStringLiteral("visible"), visibleNow},
        });
    }
    return out;
}

} // namespace Phosphor
