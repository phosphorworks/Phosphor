// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/IpcTargetContext.h>

#include <core/Compositor.h>
#include <placement/PlacementController.h>

#include <PhosphorIpc/IpcProtocol.h>

#include <QByteArray>

#include <string_view>

namespace Phosphor {

namespace {

[[nodiscard]] std::string_view viewOf(const QByteArray& utf8) noexcept
{
    return {utf8.constData(), static_cast<std::size_t>(utf8.size())};
}

} // namespace

IpcTargetContext::IpcTargetContext(Compositor* compositor, PlacementController* placement)
    : m_compositor(compositor)
    , m_placement(placement)
{
}

IpcTargetContext::~IpcTargetContext() = default;

bool IpcTargetContext::fail(const char* code, const QString& message, const QJsonObject& detail)
{
    sendErrorReply(QString::fromLatin1(code), message, detail);
    return false;
}

bool IpcTargetContext::failArgument(QLatin1StringView argument, const QString& message)
{
    return fail(PhosphorIpc::ErrorCode::InvalidArg, message,
                QJsonObject{{QLatin1StringView(PhosphorIpc::ErrorDetail::Argument), QString(argument)}});
}

bool IpcTargetContext::requireCompositor()
{
    return m_compositor || fail(PhosphorIpc::ErrorCode::Unavailable, QStringLiteral("Compositor is unavailable"));
}

ViewId IpcTargetContext::resolveView(const QString& windowId) const
{
    if (!m_compositor || windowId.isEmpty()) {
        return {};
    }
    if (windowId == QLatin1String("active")) {
        const ViewId active = m_compositor->activeView();
        return m_compositor->views().alive(active) ? active : ViewId{};
    }
    if (m_placement) {
        return m_placement->resolveViewByWindowId(windowId);
    }
    const auto byText = [this](const QString& text) {
        const QByteArray utf8 = text.toUtf8();
        const ViewId stable = m_compositor->viewIdFromStableId(viewOf(utf8));
        return stable.isValid() ? stable : m_compositor->viewIdFromForeignIdentifier(viewOf(utf8));
    };
    if (const ViewId vid = byText(windowId); vid.isValid()) {
        return vid;
    }
    if (const qsizetype pipe = windowId.lastIndexOf(QLatin1Char('|')); pipe >= 0 && pipe + 1 < windowId.size()) {
        if (const ViewId vid = byText(windowId.mid(pipe + 1)); vid.isValid()) {
            return vid;
        }
    }
    bool ok = false;
    const ViewId raw{windowId.toULongLong(&ok)};
    return ok && raw.isValid() && m_compositor->views().alive(raw) ? raw : ViewId{};
}

ViewId IpcTargetContext::requireView(const QString& windowId)
{
    if (!requireCompositor()) {
        return {};
    }
    const ViewId vid = resolveView(windowId);
    if (!vid.isValid()) {
        fail(PhosphorIpc::ErrorCode::NoWindow,
             windowId == QLatin1String("active") ? QStringLiteral("No window is active")
                                                 : QStringLiteral("Unknown window: %1").arg(windowId));
    }
    return vid;
}

OutputId IpcTargetContext::resolveOutput(const QString& output) const
{
    if (!m_compositor || output.isEmpty()) {
        return {};
    }
    const QByteArray utf8 = output.toUtf8();
    if (const OutputId byName = m_compositor->outputByName(viewOf(utf8)); byName.isValid()) {
        return byName;
    }
    bool ok = false;
    const OutputId raw{output.toULongLong(&ok)};
    return ok && raw.isValid() && m_compositor->outputs().alive(raw) ? raw : OutputId{};
}

OutputId IpcTargetContext::requireOutput(const QString& output)
{
    if (!requireCompositor()) {
        return {};
    }
    const OutputId oid = resolveOutput(output);
    if (!oid.isValid()) {
        fail(PhosphorIpc::ErrorCode::NoOutput, QStringLiteral("Unknown output: %1").arg(output));
    }
    return oid;
}

std::optional<OutputId> IpcTargetContext::requireOutputOrNone(const QString& output)
{
    if (!requireCompositor()) {
        return std::nullopt;
    }
    if (output.isEmpty()) {
        return OutputId{};
    }
    const OutputId oid = requireOutput(output);
    return oid.isValid() ? std::optional(oid) : std::nullopt;
}

WorkspaceId IpcTargetContext::resolveWorkspace(const QString& workspace) const
{
    if (!m_compositor || workspace.isEmpty()) {
        return {};
    }
    bool ok = false;
    if (const uint number = workspace.toUInt(&ok); ok && number > 0) {
        if (const WorkspaceId byNumber = m_compositor->workspaceByNumber(number); byNumber.isValid()) {
            return byNumber;
        }
    }
    const QByteArray utf8 = workspace.toUtf8();
    if (const WorkspaceId byUuid = m_compositor->workspaceByUuid(viewOf(utf8)); byUuid.isValid()) {
        return byUuid;
    }
    for (const WorkspaceId wid : m_compositor->orderedWorkspaces()) {
        if (const WorkspaceCold* const wc = m_compositor->workspaces().cold(wid); wc && wc->name == viewOf(utf8)) {
            return wid;
        }
    }
    return {};
}

WorkspaceId IpcTargetContext::requireWorkspace(const QString& workspace)
{
    if (!requireCompositor()) {
        return {};
    }
    const WorkspaceId wid = resolveWorkspace(workspace);
    if (!wid.isValid()) {
        fail(PhosphorIpc::ErrorCode::NoWorkspace, QStringLiteral("Unknown workspace: %1").arg(workspace));
    }
    return wid;
}

WorkspaceId IpcTargetContext::requireWorkspaceOrActive(const QString& workspace)
{
    if (workspace.isEmpty() && m_compositor && m_compositor->activeWorkspace().isValid()) {
        return m_compositor->activeWorkspace();
    }
    return requireWorkspace(workspace);
}

std::optional<WorkspaceDirection> IpcTargetContext::requireDirection(const QString& direction)
{
    const QString name = direction.trimmed().toLower();
    if (name == QLatin1String("left")) {
        return WorkspaceDirection::Left;
    }
    if (name == QLatin1String("right")) {
        return WorkspaceDirection::Right;
    }
    if (name == QLatin1String("up")) {
        return WorkspaceDirection::Up;
    }
    if (name == QLatin1String("down")) {
        return WorkspaceDirection::Down;
    }
    failArgument(QLatin1StringView("direction"),
                 QStringLiteral("Unknown direction: %1. Use left, right, up or down").arg(direction));
    return std::nullopt;
}

} // namespace Phosphor
