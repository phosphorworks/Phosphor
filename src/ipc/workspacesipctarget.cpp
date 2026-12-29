// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/WorkspacesIpcTarget.h>

#include <core/Compositor.h>
#include <ipc/WindowsIpcTarget.h>
#include <placement/PlacementController.h>

#include <PhosphorIpc/IpcProtocol.h>
#include <PhosphorIpc/IpcRouter.h>
#include <PhosphorLayoutApi/ModeId.h>

#include <QJsonArray>
#include <QJsonObject>

#include <optional>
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
    , IpcTargetContext(compositor, placement)
    , m_router(router)
    , m_tags(
          this,
          [this]() {
              return describeTags({});
          },
          [this](const QVariantMap&, const QVariantMap& tags) {
              Q_EMIT tagsChanged(tags);
              if (m_router) {
                  m_router->broadcastEvent(QStringLiteral("workspaces"), QStringLiteral("tagsChanged"),
                                           QJsonArray{QJsonObject::fromVariantMap(tags)});
              }
          })
    , m_settings(
          this,
          [this]() {
              return describeSettings(!m_compositor || !m_compositor->isSessionLocked());
          },
          [this](const QVariantMap&, const QVariantMap& settings) {
              Q_EMIT settingsChanged(settings);
              if (m_router) {
                  m_router->broadcastEvent(QStringLiteral("workspaces"), QStringLiteral("settingsChanged"),
                                           QJsonArray{QJsonObject::fromVariantMap(settings)});
              }
          })
{
    if (m_compositor) {
        m_compositor->setStateObserver(StatePart::Tags,
                                       {this, [](void* userData) {
                                            static_cast<WorkspacesIpcTarget*>(userData)->m_tags.check();
                                        }});
        m_compositor->setStateObserver(StatePart::WorkspaceSettings,
                                       {this, [](void* userData) {
                                            static_cast<WorkspacesIpcTarget*>(userData)->m_settings.check();
                                        }});
    }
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
            const QVariantList all = describeAll();
            Q_EMIT workspacesUpdated(all);
            if (m_router) {
                m_router->broadcastEvent(QStringLiteral("workspaces"), QStringLiteral("workspacesUpdated"),
                                         QJsonArray{QJsonArray::fromVariantList(all)});
            }
        };
        QObject::connect(m_placement, &PlacementController::workspacesUpdated, this, broadcastAll);
        QObject::connect(m_placement, &PlacementController::activeOutputChanged, this, [this]() {
            const QString output = activeOutputName();
            Q_EMIT activeOutputChanged(output);
            if (m_router) {
                m_router->broadcastEvent(QStringLiteral("workspaces"), QStringLiteral("activeOutputChanged"),
                                         QJsonArray{output});
            }
        });
        // The tags have a list for each output.
        const auto checkTags = [this]() {
            m_tags.check();
        };
        QObject::connect(m_placement, &PlacementController::outputAdded, this, checkTags);
        QObject::connect(m_placement, &PlacementController::outputRemoved, this, checkTags);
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

WorkspacesIpcTarget::~WorkspacesIpcTarget()
{
    if (m_compositor) {
        m_compositor->setStateObserver(StatePart::Tags, {});
        m_compositor->setStateObserver(StatePart::WorkspaceSettings, {});
    }
}

WorkspaceLayoutMode WorkspacesIpcTarget::runningLayoutMode(WorkspaceId id) const
{
    return m_placement ? m_placement->runningLayoutMode(id) : m_compositor->workspaceLayoutMode(id);
}

QString WorkspacesIpcTarget::runningLayoutModeName(WorkspaceId id) const
{
    if (m_placement) {
        const QString modeId = m_placement->runningModeId(id);
        if (!modeId.isEmpty() && modeId != PhosphorLayout::ModeId::Snapping
            && modeId != PhosphorLayout::ModeId::Autotile && modeId != PhosphorLayout::ModeId::Scrolling) {
            return modeId;
        }
    }
    return toQString(workspaceLayoutModeName(runningLayoutMode(id)));
}

QString WorkspacesIpcTarget::activeOutputName() const
{
    const OutputCold* const cold = m_compositor->outputs().cold(m_compositor->activeOutput());
    return cold ? toQString(cold->name) : QString();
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
        {QStringLiteral("layoutMode"), runningLayoutModeName(id)},
        {QStringLiteral("parts"), m_placement ? m_placement->describeParts(id) : QVariantList{}},
        {QStringLiteral("layoutScriptId"), toQString(wc->layoutScriptId)},
        {QStringLiteral("windowCount"), windowCount},
    };
}

QVariantList WorkspacesIpcTarget::list()
{
    // It has no private field, so a reduced answer is the whole one.
    (void)isReduced();
    return describeAll();
}

QVariantList WorkspacesIpcTarget::describeAll() const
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
    const bool reduced = isReduced();
    return requireCompositor() ? describeSettings(!reduced) : QVariantMap{};
}

QVariantMap WorkspacesIpcTarget::describeSettings(bool withPrivateFields) const
{
    if (!m_compositor) {
        return {};
    }
    const WorkspaceConfig& cfg = m_compositor->workspaceConfig();
    QStringList names;
    for (const std::string& name : cfg.names) {
        names.append(toQString(name));
    }
    QVariantMap out{
        {QStringLiteral("mode"),
         cfg.mode == WorkspaceSwitchMode::PerOutput ? QStringLiteral("per-output") : QStringLiteral("global")},
        {QStringLiteral("dynamic"), cfg.dynamic},
        {QStringLiteral("count"), static_cast<int>(cfg.count)},
        {QStringLiteral("wrap"), cfg.wrap},
        {QStringLiteral("names"), names},
    };
    if (withPrivateFields) {
        QStringList privateTags;
        for (const std::string& tag : m_compositor->privateTags()) {
            privateTags.append(toQString(tag));
        }
        out.insert(QStringLiteral("privateTags"), privateTags);
        out.insert(QStringLiteral("redactionMode"),
                   toQString(privacyRedactionModeName(m_compositor->privacyRedactionMode())));
    }
    return out;
}

bool WorkspacesIpcTarget::setMode(const QString& mode)
{
    if (!requireCompositor()) {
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
    failArgument(QLatin1StringView("mode"), QStringLiteral("Unknown workspace mode: %1").arg(mode));
    return false;
}

bool WorkspacesIpcTarget::rename(const QString& workspace, const QString& name)
{
    const WorkspaceId wid = requireWorkspace(workspace);
    if (!wid.isValid()) {
        return false;
    }
    if (!m_compositor->setWorkspaceName(wid, name.trimmed().toStdString())) {
        failArgument(QLatin1StringView("name"),
                     QStringLiteral("The name is longer than %1 bytes").arg(WorkspaceConfig::kMaxNameBytes));
        return false;
    }
    return true;
}

bool WorkspacesIpcTarget::setPinned(const QString& workspace, bool pinned)
{
    const WorkspaceId wid = requireWorkspace(workspace);
    if (!wid.isValid()) {
        return false;
    }
    if (!m_compositor->setWorkspacePinned(wid, pinned)) {
        return fail(PhosphorIpc::ErrorCode::NotSupported, QStringLiteral("Cannot pin workspace: %1").arg(workspace));
    }
    return true;
}

bool WorkspacesIpcTarget::activate(const QString& workspace)
{
    const WorkspaceId wid = requireWorkspace(workspace);
    if (!wid.isValid()) {
        return false;
    }
    if (!m_compositor->activateWorkspace(wid)) {
        return fail(PhosphorIpc::ErrorCode::NotSupported,
                    QStringLiteral("Cannot activate workspace: %1").arg(workspace));
    }
    return true;
}

bool WorkspacesIpcTarget::activateOnOutput(const QString& workspace, const QString& output)
{
    const WorkspaceId wid = requireWorkspace(workspace);
    if (!wid.isValid()) {
        return false;
    }
    const std::optional<OutputId> oid = requireOutputOrNone(output);
    if (!oid) {
        return false;
    }
    // With workspaces for each output, the workspace moves to the output first. The last one of an output stays there,
    // and activateWorkspace() would then activate it on that output.
    const OutputId current = m_compositor->workspaces().hot(wid)->output;
    if (m_compositor->workspaceSwitchMode() == WorkspaceSwitchMode::PerOutput && oid->isValid() && current != *oid
        && m_compositor->outputs().alive(current) && !m_compositor->assignWorkspaceToOutput(wid, *oid)) {
        return fail(PhosphorIpc::ErrorCode::NotSupported,
                    QStringLiteral("Workspace '%1' is the only one of its output, so it cannot move to output '%2'")
                        .arg(workspace, output));
    }
    if (!m_compositor->activateWorkspace(wid, *oid)) {
        return fail(PhosphorIpc::ErrorCode::NotSupported,
                    QStringLiteral("Cannot activate workspace '%1' on output '%2'").arg(workspace, output));
    }
    return true;
}

bool WorkspacesIpcTarget::moveToOutput(const QString& workspace, const QString& output)
{
    const WorkspaceId wid = requireWorkspace(workspace);
    if (!wid.isValid()) {
        return false;
    }
    const OutputId oid = requireOutput(output);
    if (!oid.isValid()) {
        return false;
    }
    if (m_compositor->workspaceSwitchMode() != WorkspaceSwitchMode::PerOutput) {
        return fail(PhosphorIpc::ErrorCode::NotSupported,
                    QStringLiteral("All outputs show the same workspace. See workspaces.setMode"));
    }
    if (!m_compositor->assignWorkspaceToOutput(wid, oid)) {
        return fail(PhosphorIpc::ErrorCode::NotSupported,
                    QStringLiteral("Workspace '%1' is the only one of its output, so it cannot move to output '%2'")
                        .arg(workspace, output));
    }
    return true;
}

QVariantMap WorkspacesIpcTarget::activateDirection(const QString& direction, const QString& output, bool wrap)
{
    const std::optional<OutputId> oid = requireOutputOrNone(output);
    if (!oid) {
        return {};
    }
    const std::optional<WorkspaceDirection> dir = requireDirection(direction);
    if (!dir) {
        return {};
    }
    return {{QStringLiteral("changed"), m_compositor->activateWorkspaceInDirection(*dir, *oid, wrap)}};
}

QVariantMap WorkspacesIpcTarget::create(const QString& name)
{
    return createOnOutput(name, QString());
}

QVariantMap WorkspacesIpcTarget::createOnOutput(const QString& name, const QString& output)
{
    const std::optional<OutputId> found = requireOutputOrNone(output);
    if (!found) {
        return {};
    }
    const OutputId oid = *found;
    const std::string text = name.trimmed().toStdString();
    if (text.size() > WorkspaceConfig::kMaxNameBytes) {
        failArgument(QLatin1StringView("name"),
                     QStringLiteral("The name is longer than %1 bytes").arg(WorkspaceConfig::kMaxNameBytes));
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
    const WorkspaceId wid = requireWorkspace(workspace);
    if (!wid.isValid()) {
        return false;
    }
    if (!m_compositor->removeWorkspace(wid)) {
        fail(PhosphorIpc::ErrorCode::NotSupported,
             QStringLiteral("Cannot remove workspace: %1. It is the last one, the last one of its output, or the "
                            "configuration names it")
                 .arg(workspace));
        return false;
    }
    return true;
}

static QString layoutModeNotSaved()
{
    return QStringLiteral("The placement engine cannot save the layout mode. See its rules.json.");
}

bool WorkspacesIpcTarget::setLayoutMode(const QString& workspace, const QString& mode, const QString& scriptId)
{
    const WorkspaceId wid = requireWorkspaceOrActive(workspace);
    if (!wid.isValid()) {
        return false;
    }
    const QByteArray modeUtf8 = mode.toUtf8();
    WorkspaceLayoutMode parsed = WorkspaceLayoutMode::Default;
    if (!parseWorkspaceLayoutMode(std::string_view(modeUtf8.constData(), static_cast<std::size_t>(modeUtf8.size())),
                                  parsed)) {
        const QString normalizedMode = mode.trimmed();
        if (m_placement && m_placement->hasLoadedMode(normalizedMode)) {
            if (!scriptId.isEmpty()) {
                failArgument(QLatin1StringView("scriptId"),
                             QStringLiteral("Invalid layout script identifier: %1").arg(scriptId));
                return false;
            }
            const auto chosen = m_placement->chooseWorkspaceModeId(wid, normalizedMode);
            if (!chosen) {
                switch (chosen.error()) {
                case PlacementController::LayoutModeFault::NotSaved:
                    return fail(PhosphorIpc::ErrorCode::WriteFailed, layoutModeNotSaved());
                case PlacementController::LayoutModeFault::ModeOff:
                case PlacementController::LayoutModeFault::ScreenOff:
                case PlacementController::LayoutModeFault::ActivityOff:
                case PlacementController::LayoutModeFault::ModeRule:
                    return fail(PhosphorIpc::ErrorCode::NotSupported,
                                m_placement->layoutModeFaultTextForModeId(chosen.error(), normalizedMode));
                case PlacementController::LayoutModeFault::WrongValue:
                case PlacementController::LayoutModeFault::NoLayout:
                    return failArgument(QLatin1StringView("mode"),
                                        m_placement->layoutModeFaultTextForModeId(chosen.error(), normalizedMode));
                }
                return fail(PhosphorIpc::ErrorCode::WriteFailed, layoutModeNotSaved());
            }
            return true;
        }
        failArgument(QLatin1StringView("mode"), QStringLiteral("Unknown workspace layout mode: %1").arg(mode));
        return false;
    }
    const auto requiredModeId = [](WorkspaceLayoutMode parsedMode) -> QString {
        switch (parsedMode) {
        case WorkspaceLayoutMode::Snap:
            return QString(PhosphorLayout::ModeId::Snapping);
        case WorkspaceLayoutMode::Autotile:
        case WorkspaceLayoutMode::Luau:
            return QString(PhosphorLayout::ModeId::Autotile);
        case WorkspaceLayoutMode::Scroll:
            return QString(PhosphorLayout::ModeId::Scrolling);
        case WorkspaceLayoutMode::Default:
        case WorkspaceLayoutMode::Off:
            break;
        }
        return {};
    };
    if (const QString needed = requiredModeId(parsed);
        !needed.isEmpty() && m_placement && m_placement->isRunning() && !m_placement->hasLoadedMode(needed)) {
        failArgument(QLatin1StringView("mode"), QStringLiteral("Placement mode is not loaded: %1").arg(mode));
        return false;
    }
    const QByteArray scriptUtf8 = scriptId.toUtf8();
    bool refused = false;
    if (!m_compositor->setWorkspaceLayoutMode(
            wid, parsed, std::string_view(scriptUtf8.constData(), static_cast<std::size_t>(scriptUtf8.size())),
            /*chosen=*/true, &refused)) {
        return refused ? fail(PhosphorIpc::ErrorCode::WriteFailed, layoutModeNotSaved())
                       : failArgument(QLatin1StringView("scriptId"),
                                      QStringLiteral("Invalid layout script identifier: %1").arg(scriptId));
    }
    return true;
}

QVariantMap WorkspacesIpcTarget::layoutMode(const QString& workspace)
{
    const WorkspaceId wid = requireWorkspaceOrActive(workspace);
    const WorkspaceHot* const wh = wid.isValid() ? m_compositor->workspaces().hot(wid) : nullptr;
    const WorkspaceCold* const wc = wid.isValid() ? m_compositor->workspaces().cold(wid) : nullptr;
    if (!wh || !wc) {
        return {};
    }
    return QVariantMap{
        {QStringLiteral("workspace"), static_cast<int>(wh->number)},
        {QStringLiteral("uuid"), toQString(wc->uuid)},
        {QStringLiteral("mode"), runningLayoutModeName(wid)},
        {QStringLiteral("parts"), m_placement ? m_placement->describeParts(wid) : QVariantList{}},
        {QStringLiteral("assignedMode"), toQString(workspaceLayoutModeName(wh->layoutMode))},
        {QStringLiteral("scriptId"), toQString(wc->layoutScriptId)},
    };
}

bool WorkspacesIpcTarget::cycleLayoutMode(const QString& workspace)
{
    const WorkspaceId wid = requireWorkspaceOrActive(workspace);
    if (!wid.isValid()) {
        return false;
    }
    if (!m_compositor->cycleWorkspaceLayoutMode(wid)) {
        return fail(PhosphorIpc::ErrorCode::WriteFailed, layoutModeNotSaved());
    }
    return true;
}

QVariantMap WorkspacesIpcTarget::listTags(const QString& output)
{
    // It has no private field, so a reduced answer is the whole one.
    (void)isReduced();
    const std::optional<OutputId> found = requireOutputOrNone(output);
    if (!found) {
        return {};
    }
    return describeTags(*found);
}

QVariantMap WorkspacesIpcTarget::describeTags(OutputId oid) const
{
    if (!m_compositor) {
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
    const std::optional<OutputId> found = requireOutputOrNone(output);
    if (!found) {
        return false;
    }
    const OutputId oid = *found;
    std::vector<std::string> stdTags;
    stdTags.reserve(static_cast<std::size_t>(tags.size()));
    for (const QString& t : tags) {
        const QByteArray utf8 = t.toUtf8();
        stdTags.emplace_back(utf8.constData(), static_cast<std::size_t>(utf8.size()));
    }
    if (!m_compositor->setActiveTags(stdTags, oid)) {
        failArgument(QLatin1StringView("tags"), QStringLiteral("Invalid tag name or tag registry full"));
        return false;
    }
    return true;
}

bool WorkspacesIpcTarget::toggleActiveTag(const QString& tag, const QString& output)
{
    const std::optional<OutputId> found = requireOutputOrNone(output);
    if (!found) {
        return false;
    }
    const OutputId oid = *found;
    const QByteArray utf8 = tag.toUtf8();
    if (!m_compositor->toggleActiveTag(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())),
                                       oid)) {
        failArgument(QLatin1StringView("tag"), QStringLiteral("Invalid tag name: %1").arg(tag));
        return false;
    }
    return true;
}

bool WorkspacesIpcTarget::clearActiveTags(const QString& output)
{
    const std::optional<OutputId> found = requireOutputOrNone(output);
    if (!found) {
        return false;
    }
    const OutputId oid = *found;
    m_compositor->clearActiveTags(oid);
    return true;
}

bool WorkspacesIpcTarget::setTagPrivate(const QString& tag, bool isPrivate)
{
    if (!requireCompositor()) {
        return false;
    }
    const QByteArray utf8 = tag.toUtf8();
    if (!m_compositor->setTagPrivate(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())),
                                     isPrivate)) {
        failArgument(QLatin1StringView("tag"), QStringLiteral("Invalid tag name: %1").arg(tag));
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
    if (!requireCompositor()) {
        return false;
    }
    const QByteArray utf8 = mode.toUtf8();
    PrivacyRedactionMode parsed = PrivacyRedactionMode::Blackout;
    if (!parsePrivacyRedactionMode(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())), parsed)) {
        failArgument(QLatin1StringView("mode"), QStringLiteral("Unknown privacy redaction mode: %1").arg(mode));
        return false;
    }
    m_compositor->setPrivacyRedactionMode(parsed);
    return true;
}

QVariantMap WorkspacesIpcTarget::privacyRedactionMode()
{
    if (!m_compositor) {
        return {};
    }
    return {{QStringLiteral("mode"), toQString(privacyRedactionModeName(m_compositor->privacyRedactionMode()))}};
}

QVariantMap WorkspacesIpcTarget::liveSnapshot()
{
    const bool reduced = isReduced();
    if (!requireCompositor()) {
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
        QVariantMap window{
            {QStringLiteral("id"), QString::number(vid.raw)},
            {QStringLiteral("stableId"), toQString(vc->stableId)},
            {QStringLiteral("foreignToplevelId"), toQString(m_compositor->foreignToplevelIdForView(vid))},
            {QStringLiteral("appId"), toQString(vc->appId)},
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
        };
        if (!reduced) {
            addPrivateViewFields(window, *vc);
        }
        windowsList.append(window);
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
        {QStringLiteral("activeOutput"), activeOutputName()},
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
