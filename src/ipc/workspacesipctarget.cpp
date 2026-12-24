// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/WorkspacesIpcTarget.h>

#include <core/Compositor.h>
#include <placement/PlacementController.h>

#include <PhosphorIpc/IpcRouter.h>

#include <QJsonArray>
#include <QJsonObject>
#include <utility>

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
        const auto broadcastAll = [this]() {
            const QVariantList all = list();
            Q_EMIT workspacesUpdated(all);
            if (m_router) {
                m_router->broadcastEvent(QStringLiteral("workspaces"), QStringLiteral("workspacesUpdated"),
                                         QJsonArray{QJsonArray::fromVariantList(all)});
            }
        };
        QObject::connect(m_placement, &PlacementController::workspacesUpdated, this, broadcastAll);
        // One change of the mode can give several signals, and a reader needs the last state only.
        const auto broadcastSoon = [this, broadcastAll]() {
            if (std::exchange(m_broadcastQueued, true)) {
                return;
            }
            QMetaObject::invokeMethod(
                this,
                [this, broadcastAll]() {
                    m_broadcastQueued = false;
                    broadcastAll();
                },
                Qt::QueuedConnection);
        };
        QObject::connect(m_placement, &PlacementController::workspaceLayoutModeChanged, this, broadcastSoon);
        QObject::connect(m_placement, &PlacementController::runningLayoutModesChanged, this, broadcastSoon);
    }
}

WorkspaceLayoutMode WorkspacesIpcTarget::runningLayoutMode(WorkspaceId id) const
{
    return m_placement ? m_placement->runningLayoutMode(id) : m_compositor->workspaceLayoutMode(id);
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

OutputId WorkspacesIpcTarget::resolveOutput(const QString& output) const noexcept
{
    if (!m_compositor || output.isEmpty()) {
        return {};
    }
    const QByteArray utf8 = output.toUtf8();
    const std::string_view sv(utf8.constData(), static_cast<std::size_t>(utf8.size()));
    for (const OutputId oid : m_compositor->outputs().ids()) {
        if (const OutputCold* const oc = m_compositor->outputs().cold(oid); oc && oc->name == sv) {
            return oid;
        }
    }
    bool ok = false;
    const quint64 raw = output.toULongLong(&ok);
    if (ok && raw != 0) {
        const OutputId oid{raw};
        if (m_compositor->outputs().alive(oid)) {
            return oid;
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
        const ViewHot* const vh = m_compositor->views().hot(vid);
        if (!vh || !vh->mapped) {
            continue;
        }
        if (m_compositor->workspaceSwitchMode() == WorkspaceSwitchMode::PerOutput && wh->output.isValid()
            && vh->output.isValid() && vh->output != wh->output) {
            continue;
        }
        if (m_compositor->isViewOnWorkspace(vid, id)) {
            ++windowCount;
        }
    }
    QString outputName;
    if (wh->output.isValid()) {
        if (const OutputCold* const oc = m_compositor->outputs().cold(wh->output)) {
            outputName = toQString(oc->name);
        }
    }
    return QVariantMap{
        {QStringLiteral("id"), QString::number(id.raw)},
        {QStringLiteral("uuid"), toQString(wc->uuid)},
        {QStringLiteral("number"), static_cast<int>(wh->number)},
        {QStringLiteral("name"), toQString(wc->name)},
        {QStringLiteral("output"), outputName},
        {QStringLiteral("index"), static_cast<int>(wh->index)},
        {QStringLiteral("pinned"), wh->pinned},
        {QStringLiteral("active"), wh->active},
        {QStringLiteral("layoutMode"), toQString(workspaceLayoutModeName(runningLayoutMode(id)))},
        {QStringLiteral("layoutScriptId"), toQString(wc->layoutScriptId)},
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

QVariantMap WorkspacesIpcTarget::settings()
{
    if (!m_compositor) {
        return {};
    }
    const WorkspaceConfig& cfg = m_compositor->workspaceConfig();
    QStringList names;
    for (const std::string& name : cfg.names) {
        names.append(toQString(name));
    }
    return QVariantMap{
        {QStringLiteral("mode"),
         cfg.mode == WorkspaceSwitchMode::PerOutput ? QStringLiteral("per-output") : QStringLiteral("global")},
        {QStringLiteral("dynamic"), cfg.dynamic},
        {QStringLiteral("count"), static_cast<int>(cfg.count)},
        {QStringLiteral("wrap"), cfg.wrap},
        {QStringLiteral("names"), names},
    };
}

bool WorkspacesIpcTarget::setMode(const QString& mode)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    const QString norm = mode.trimmed().toLower();
    if (norm == QLatin1String("global") || norm == QLatin1String("global-sync")) {
        m_compositor->setWorkspaceSwitchMode(WorkspaceSwitchMode::GlobalSync);
        return true;
    }
    if (norm == QLatin1String("per-output") || norm == QLatin1String("per_output")) {
        m_compositor->setWorkspaceSwitchMode(WorkspaceSwitchMode::PerOutput);
        return true;
    }
    sendErrorReply(QStringLiteral("Unknown workspace mode: %1").arg(mode));
    return false;
}

bool WorkspacesIpcTarget::rename(const QString& workspace, const QString& name)
{
    const WorkspaceId wid = resolveWorkspace(workspace);
    if (!m_compositor || !wid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown workspace: %1").arg(workspace));
        return false;
    }
    if (!m_compositor->setWorkspaceName(wid, name.trimmed().toStdString())) {
        sendErrorReply(QStringLiteral("The name is longer than %1 bytes").arg(WorkspaceConfig::kMaxNameBytes));
        return false;
    }
    return true;
}

bool WorkspacesIpcTarget::setPinned(const QString& workspace, bool pinned)
{
    const WorkspaceId wid = resolveWorkspace(workspace);
    if (!m_compositor || !wid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown workspace: %1").arg(workspace));
        return false;
    }
    return m_compositor->setWorkspacePinned(wid, pinned);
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

bool WorkspacesIpcTarget::activateOnOutput(const QString& workspace, const QString& output)
{
    const WorkspaceId wid = resolveWorkspace(workspace);
    const OutputId oid = resolveOutput(output);
    if (!m_compositor || !wid.isValid() || (!output.isEmpty() && !oid.isValid())) {
        sendErrorReply(QStringLiteral("Unknown workspace '%1' or output '%2'").arg(workspace, output));
        return false;
    }
    return m_compositor->activateWorkspace(wid, oid);
}

bool WorkspacesIpcTarget::activateDirection(const QString& direction, const QString& output, bool wrap)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    const OutputId oid = output.isEmpty() ? OutputId{} : resolveOutput(output);
    if (!output.isEmpty() && !oid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown output: %1").arg(output));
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
    return m_compositor->activateWorkspaceInDirection(dir, oid, wrap);
}

QVariantMap WorkspacesIpcTarget::create(const QString& name)
{
    return createOnOutput(name, QString());
}

QVariantMap WorkspacesIpcTarget::createOnOutput(const QString& name, const QString& output)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return {};
    }
    const OutputId oid = output.isEmpty() ? OutputId{} : resolveOutput(output);
    if (!output.isEmpty() && !oid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown output: %1").arg(output));
        return {};
    }
    const std::string text = name.trimmed().toStdString();
    if (text.size() > WorkspaceConfig::kMaxNameBytes) {
        sendErrorReply(QStringLiteral("The name is longer than %1 bytes").arg(WorkspaceConfig::kMaxNameBytes));
        return {};
    }
    if (text.empty() && m_compositor->workspaceConfig().dynamic) {
        // The row always has one empty workspace at its end, and a second one goes away at once.
        return describeWorkspace(m_compositor->spareWorkspace(oid));
    }
    return describeWorkspace(m_compositor->createWorkspace(text, oid));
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

bool WorkspacesIpcTarget::pinWindow(const QString& windowId, const QString& workspace)
{
    const ViewId vid = resolveView(windowId);
    const WorkspaceId wid = resolveWorkspace(workspace);
    if (!m_compositor || !vid.isValid() || !wid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window '%1' or workspace '%2'").arg(windowId, workspace));
        return false;
    }
    return m_compositor->pinViewToWorkspace(vid, wid);
}

bool WorkspacesIpcTarget::unpinWindow(const QString& windowId, const QString& workspace)
{
    const ViewId vid = resolveView(windowId);
    const WorkspaceId wid = resolveWorkspace(workspace);
    if (!m_compositor || !vid.isValid() || !wid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window '%1' or workspace '%2'").arg(windowId, workspace));
        return false;
    }
    if (!m_compositor->unpinViewFromWorkspace(vid, wid)) {
        sendErrorReply(QStringLiteral("Cannot unpin window '%1' from its only workspace").arg(windowId));
        return false;
    }
    return true;
}

bool WorkspacesIpcTarget::setWindowWorkspaces(const QString& windowId, const QStringList& workspaces)
{
    const ViewId vid = resolveView(windowId);
    if (!m_compositor || !vid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window: %1").arg(windowId));
        return false;
    }
    std::vector<WorkspaceId> resolved;
    resolved.reserve(static_cast<std::size_t>(workspaces.size()));
    for (const QString& wsStr : workspaces) {
        const WorkspaceId wid = resolveWorkspace(wsStr);
        if (!wid.isValid()) {
            sendErrorReply(QStringLiteral("Unknown workspace: %1").arg(wsStr));
            return false;
        }
        resolved.push_back(wid);
    }
    if (resolved.empty() || !m_compositor->setViewWorkspaces(vid, resolved)) {
        sendErrorReply(QStringLiteral("Window must be assigned to at least one valid workspace"));
        return false;
    }
    return true;
}

bool WorkspacesIpcTarget::setWindowSticky(const QString& windowId, bool sticky)
{
    const ViewId vid = resolveView(windowId);
    if (!m_compositor || !vid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown window: %1").arg(windowId));
        return false;
    }
    return m_compositor->setViewSticky(vid, sticky);
}

bool WorkspacesIpcTarget::setLayoutMode(const QString& workspace, const QString& mode, const QString& scriptId)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    const WorkspaceId wid = workspace.isEmpty() ? m_compositor->activeWorkspace() : resolveWorkspace(workspace);
    if (!wid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown workspace: %1").arg(workspace));
        return false;
    }
    const QByteArray modeUtf8 = mode.toUtf8();
    WorkspaceLayoutMode parsed = WorkspaceLayoutMode::Default;
    if (!parseWorkspaceLayoutMode(std::string_view(modeUtf8.constData(), static_cast<std::size_t>(modeUtf8.size())),
                                  parsed)) {
        sendErrorReply(QStringLiteral("Unknown workspace layout mode: %1").arg(mode));
        return false;
    }
    const QByteArray scriptUtf8 = scriptId.toUtf8();
    if (!m_compositor->setWorkspaceLayoutMode(
            wid, parsed, std::string_view(scriptUtf8.constData(), static_cast<std::size_t>(scriptUtf8.size())))) {
        sendErrorReply(QStringLiteral("Invalid layout script identifier: %1").arg(scriptId));
        return false;
    }
    // The workspace can have this mode already from a try that the engine did not save.
    if (m_placement && !m_placement->isWorkspaceLayoutModeSaved(wid)
        && !m_placement->chooseWorkspaceLayoutMode(wid, parsed)) {
        sendErrorReply(QStringLiteral("The placement engine cannot save the layout mode. See its rules.json."));
        return false;
    }
    return true;
}

QVariantMap WorkspacesIpcTarget::layoutMode(const QString& workspace)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return {};
    }
    const WorkspaceId wid = workspace.isEmpty() ? m_compositor->activeWorkspace() : resolveWorkspace(workspace);
    const WorkspaceHot* const wh = wid.isValid() ? m_compositor->workspaces().hot(wid) : nullptr;
    const WorkspaceCold* const wc = wid.isValid() ? m_compositor->workspaces().cold(wid) : nullptr;
    if (!wh || !wc) {
        sendErrorReply(QStringLiteral("Unknown workspace: %1").arg(workspace));
        return {};
    }
    return QVariantMap{
        {QStringLiteral("workspace"), static_cast<int>(wh->number)},
        {QStringLiteral("uuid"), toQString(wc->uuid)},
        {QStringLiteral("mode"), toQString(workspaceLayoutModeName(runningLayoutMode(wid)))},
        {QStringLiteral("assignedMode"), toQString(workspaceLayoutModeName(wh->layoutMode))},
        {QStringLiteral("scriptId"), toQString(wc->layoutScriptId)},
    };
}

bool WorkspacesIpcTarget::cycleLayoutMode(const QString& workspace)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    const WorkspaceId wid = workspace.isEmpty() ? m_compositor->activeWorkspace() : resolveWorkspace(workspace);
    if (!wid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown workspace: %1").arg(workspace));
        return false;
    }
    return m_compositor->cycleWorkspaceLayoutMode(wid);
}

QVariantMap WorkspacesIpcTarget::listTags(const QString& output)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return {};
    }
    const OutputId oid = output.isEmpty() ? OutputId{} : resolveOutput(output);
    if (!output.isEmpty() && !oid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown output: %1").arg(output));
        return {};
    }
    QStringList allTags;
    for (const std::string& t : m_compositor->allKnownTags()) {
        allTags.append(toQString(t));
    }
    QStringList activeTags;
    for (const std::string& t : m_compositor->activeTagsForOutput(oid)) {
        activeTags.append(toQString(t));
    }
    QVariantMap perOut;
    for (const OutputId outId : m_compositor->outputs().ids()) {
        const OutputCold* const oc = m_compositor->outputs().cold(outId);
        if (!oc || oc->name.empty()) {
            continue;
        }
        QStringList oTags;
        for (const std::string& t : m_compositor->activeTagsForOutput(outId)) {
            oTags.append(toQString(t));
        }
        perOut.insert(toQString(oc->name), oTags);
    }
    return QVariantMap{
        {QStringLiteral("tags"), allTags},
        {QStringLiteral("activeTags"), activeTags},
        {QStringLiteral("tagViewActive"), m_compositor->isTagViewActive(oid)},
        {QStringLiteral("perOutputActiveTags"), perOut},
    };
}

bool WorkspacesIpcTarget::setActiveTags(const QStringList& tags, const QString& output)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    const OutputId oid = output.isEmpty() ? OutputId{} : resolveOutput(output);
    if (!output.isEmpty() && !oid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown output: %1").arg(output));
        return false;
    }
    std::vector<std::string> stdTags;
    stdTags.reserve(static_cast<std::size_t>(tags.size()));
    for (const QString& t : tags) {
        const QByteArray utf8 = t.toUtf8();
        stdTags.emplace_back(utf8.constData(), static_cast<std::size_t>(utf8.size()));
    }
    if (!m_compositor->setActiveTags(stdTags, oid)) {
        sendErrorReply(QStringLiteral("Invalid tag name or tag registry full"));
        return false;
    }
    return true;
}

bool WorkspacesIpcTarget::toggleActiveTag(const QString& tag, const QString& output)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    const OutputId oid = output.isEmpty() ? OutputId{} : resolveOutput(output);
    if (!output.isEmpty() && !oid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown output: %1").arg(output));
        return false;
    }
    const QByteArray utf8 = tag.toUtf8();
    if (!m_compositor->toggleActiveTag(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())),
                                       oid)) {
        sendErrorReply(QStringLiteral("Invalid tag name: %1").arg(tag));
        return false;
    }
    return true;
}

bool WorkspacesIpcTarget::clearActiveTags(const QString& output)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    const OutputId oid = output.isEmpty() ? OutputId{} : resolveOutput(output);
    if (!output.isEmpty() && !oid.isValid()) {
        sendErrorReply(QStringLiteral("Unknown output: %1").arg(output));
        return false;
    }
    m_compositor->clearActiveTags(oid);
    return true;
}

bool WorkspacesIpcTarget::setTagPrivate(const QString& tag, bool isPrivate)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    const QByteArray utf8 = tag.toUtf8();
    if (!m_compositor->setTagPrivate(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())),
                                     isPrivate)) {
        sendErrorReply(QStringLiteral("Invalid tag name: %1").arg(tag));
        return false;
    }
    return true;
}

QStringList WorkspacesIpcTarget::privateTags()
{
    QStringList out;
    if (!m_compositor) {
        return out;
    }
    for (const std::string& t : m_compositor->privateTags()) {
        out.append(toQString(t));
    }
    return out;
}

bool WorkspacesIpcTarget::setPrivacyRedactionMode(const QString& mode)
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return false;
    }
    const QByteArray utf8 = mode.toUtf8();
    PrivacyRedactionMode parsed = PrivacyRedactionMode::Blackout;
    if (!parsePrivacyRedactionMode(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())), parsed)) {
        sendErrorReply(QStringLiteral("Unknown privacy redaction mode: %1").arg(mode));
        return false;
    }
    m_compositor->setPrivacyRedactionMode(parsed);
    return true;
}

QString WorkspacesIpcTarget::privacyRedactionMode()
{
    if (!m_compositor) {
        return {};
    }
    return toQString(privacyRedactionModeName(m_compositor->privacyRedactionMode()));
}

QVariantMap WorkspacesIpcTarget::liveSnapshot()
{
    if (!m_compositor) {
        sendErrorReply(QStringLiteral("Compositor is unavailable"));
        return {};
    }

    int activeWsNum = 0;
    if (const WorkspaceHot* const awh = m_compositor->workspaces().hot(m_compositor->activeWorkspace())) {
        activeWsNum = static_cast<int>(awh->number);
    }

    QVariantList windowsList;
    for (const ViewId vid : m_compositor->stackingOrder()) {
        const ViewHot* const vh = m_compositor->views().hot(vid);
        const ViewCold* const vc = m_compositor->views().cold(vid);
        if (!vh || !vc || !vh->mapped) {
            continue;
        }
        int wsNum = 0;
        if (const WorkspaceHot* const wh = m_compositor->workspaces().hot(vh->workspace)) {
            wsNum = static_cast<int>(wh->number);
        }
        QString outName;
        if (const OutputCold* const oc = m_compositor->outputs().cold(vh->output)) {
            outName = toQString(oc->name);
        }
        QStringList tags;
        for (const std::string& t : vc->tags) {
            tags.append(toQString(t));
        }
        QString tabGroupStr;
        int tabIndex = -1;
        int tabCount = 0;
        if (vh->tabGroup.isValid()) {
            if (const TabGroupCold* const tgc = m_compositor->tabGroups().cold(vh->tabGroup)) {
                tabGroupStr = QStringLiteral("group:%1").arg(vh->tabGroup.raw);
                tabCount = static_cast<int>(tgc->views.size());
                for (std::size_t i = 0; i < tgc->views.size(); ++i) {
                    if (tgc->views[i] == vid) {
                        tabIndex = static_cast<int>(i);
                        break;
                    }
                }
            }
        }
        const XdgToplevelCold* const tlc = m_compositor->xdgToplevels().cold(vh->toplevel);
        const RectI frame = m_compositor->viewFrameGeometry(vid);
        windowsList.append(QVariantMap{
            {QStringLiteral("id"), QString::number(vid.raw)},
            {QStringLiteral("stableId"), toQString(vc->stableId)},
            {QStringLiteral("foreignToplevelId"), toQString(m_compositor->foreignToplevelIdForView(vid))},
            {QStringLiteral("appId"), toQString(vc->appId)},
            {QStringLiteral("title"), toQString(vc->title)},
            {QStringLiteral("windowTag"), toQString(vc->windowTag)},
            {QStringLiteral("windowDescription"), toQString(vc->windowDescription)},
            {QStringLiteral("iconName"), tlc ? toQString(tlc->icon.name) : QString()},
            {QStringLiteral("hasIconBuffer"), tlc ? !tlc->icon.buffers.empty() : false},
            {QStringLiteral("iconRevision"), static_cast<qulonglong>(vh->iconRevision)},
            {QStringLiteral("output"), outName},
            {QStringLiteral("workspace"), wsNum},
            {QStringLiteral("focused"), m_compositor->activeView() == vid},
            {QStringLiteral("floating"), vh->floating},
            {QStringLiteral("minimized"), vh->minimized},
            {QStringLiteral("urgent"), vh->urgent},
            {QStringLiteral("tags"), tags},
            {QStringLiteral("tabGroup"), tabGroupStr},
            {QStringLiteral("tabIndex"), tabIndex},
            {QStringLiteral("tabCount"), tabCount},
            {QStringLiteral("private"), vh->privateInCapture},
            {QStringLiteral("scratchpad"), toQString(m_compositor->scratchpadNameForView(vid))},
            {QStringLiteral("x"), vh->geometry.x},
            {QStringLiteral("y"), vh->geometry.y},
            {QStringLiteral("width"), vh->geometry.width},
            {QStringLiteral("height"), vh->geometry.height},
            {QStringLiteral("frameX"), frame.x},
            {QStringLiteral("frameY"), frame.y},
            {QStringLiteral("frameWidth"), frame.width},
            {QStringLiteral("frameHeight"), frame.height},
        });
    }

    QVariantList tabGroupsList;
    for (const TabGroupId gid : m_compositor->tabGroups().ids()) {
        const TabGroupHot* const gh = m_compositor->tabGroups().hot(gid);
        const TabGroupCold* const gc = m_compositor->tabGroups().cold(gid);
        if (!gh || !gc) {
            continue;
        }
        QStringList members;
        for (const ViewId vid : gc->views) {
            if (const ViewCold* const vc = m_compositor->views().cold(vid)) {
                members.append(toQString(vc->stableId));
            }
        }
        QString activeWin;
        if (const ViewCold* const avc = m_compositor->views().cold(gh->activeView)) {
            activeWin = toQString(avc->stableId);
        }
        int wsNum = 0;
        if (const WorkspaceHot* const wh = m_compositor->workspaces().hot(gh->workspace)) {
            wsNum = static_cast<int>(wh->number);
        }
        tabGroupsList.append(QVariantMap{
            {QStringLiteral("id"), QStringLiteral("group:%1").arg(gid.raw)},
            {QStringLiteral("activeWindow"), activeWin},
            {QStringLiteral("workspace"), wsNum},
            {QStringLiteral("windowCount"), static_cast<int>(gc->views.size())},
            {QStringLiteral("windows"), members},
        });
    }

    QVariantList portalsList;
    for (const PortalMirror& pm : m_compositor->portalMirrors()) {
        QString stableId;
        if (const ViewCold* const vc = m_compositor->views().cold(pm.sourceView)) {
            stableId = toQString(vc->stableId);
        }
        portalsList.append(QVariantMap{
            {QStringLiteral("id"), QStringLiteral("portal:%1").arg(pm.id)},
            {QStringLiteral("windowId"), stableId},
            {QStringLiteral("x"), pm.geometry.x},
            {QStringLiteral("y"), pm.geometry.y},
            {QStringLiteral("width"), pm.geometry.width},
            {QStringLiteral("height"), pm.geometry.height},
            {QStringLiteral("opacity"), static_cast<double>(pm.opacity)},
        });
    }

    QVariantList scratchpadsList;
    for (const ScratchpadEntry& entry : m_compositor->scratchpads()) {
        QString stableId;
        bool visibleNow = false;
        if (const ViewCold* const vc = m_compositor->views().cold(entry.view)) {
            stableId = toQString(vc->stableId);
        }
        if (const ViewHot* const vh = m_compositor->views().hot(entry.view)) {
            visibleNow = vh->mapped && !vh->minimized && m_compositor->isViewVisibleOnActiveWorkspace(entry.view);
        }
        int wsNum = 0;
        if (entry.boundWorkspace.isValid()) {
            if (const WorkspaceHot* const wh = m_compositor->workspaces().hot(entry.boundWorkspace)) {
                wsNum = static_cast<int>(wh->number);
            }
        }
        scratchpadsList.append(QVariantMap{
            {QStringLiteral("name"), toQString(entry.name)},
            {QStringLiteral("scope"), toQString(scratchpadScopeName(entry.scope))},
            {QStringLiteral("project"), toQString(entry.projectName)},
            {QStringLiteral("workspace"), wsNum},
            {QStringLiteral("windowId"), stableId},
            {QStringLiteral("visible"), visibleNow},
        });
    }

    // The outputs that show a fullscreen window now. Only the compositor knows this: the answer needs the
    // active workspace of the output, its tag view and the sticky windows. An output that sleeps keeps its
    // answer, because no event tells a client that it woke up.
    QStringList fullscreenOutputs;
    for (const OutputId oid : m_compositor->outputs().ids()) {
        if (const OutputCold* const oc = m_compositor->outputs().cold(oid);
            oc && m_compositor->fullscreenViewCoversOutput(oid)) {
            fullscreenOutputs.append(toQString(oc->name));
        }
    }

    return QVariantMap{
        {QStringLiteral("activeWorkspace"), activeWsNum},
        {QStringLiteral("activeProject"), toQString(m_compositor->activeProjectName())},
        {QStringLiteral("workspaces"), list()},
        {QStringLiteral("tags"), listTags()},
        {QStringLiteral("windows"), windowsList},
        {QStringLiteral("tabGroups"), tabGroupsList},
        {QStringLiteral("portals"), portalsList},
        {QStringLiteral("scratchpads"), scratchpadsList},
        {QStringLiteral("fullscreenOutputs"), fullscreenOutputs},
    };
}

} // namespace Phosphor
