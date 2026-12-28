// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "phosphorplacementhost.h"

#include "phosphormodulelogging.h"

#include <PhosphorIpc/IpcClient.h>
#include <PhosphorIpc/IpcRouter.h>

#include <QFileInfo>
#include <QLatin1Char>
#include <QLatin1StringView>

namespace Phosphor::ControlModule {

namespace {

constexpr QLatin1StringView kPlacementHostApi("placement");
constexpr QLatin1StringView kPhosphorHostId("phosphor");

QStringList candidateSocketRoles(const QList<PhosphorConfig::HostDescriptor>& descriptors,
                                 const std::optional<PhosphorConfig::HostRecord>& record)
{
    QStringList roles;
    if (record.has_value()) {
        for (const PhosphorConfig::HostDescriptor& descriptor : descriptors) {
            if (descriptor.id == record->host && !descriptor.socketRole.isEmpty()) {
                roles.append(descriptor.socketRole);
                break;
            }
        }
    }
    for (const PhosphorConfig::HostDescriptor& descriptor : descriptors) {
        if (!descriptor.socketRole.isEmpty() && !roles.contains(descriptor.socketRole)) {
            roles.append(descriptor.socketRole);
        }
    }
    return roles;
}

QString resolveSocketPath(const QString& socketRole,
                          const std::function<QString(const QString& socketRole)>& socketPathForRole)
{
    if (socketRole.isEmpty()) {
        return {};
    }
    if (socketPathForRole) {
        return socketPathForRole(socketRole);
    }
    return PhosphorIpc::IpcRouter::displaySocketPathForApp(socketRole);
}

} // namespace

PhosphorEngineRuntime::PlacementSettingsHost phosphorPlacementSettingsHost()
{
    PhosphorEngineRuntime::PlacementSettingsHost host;
    host.createMoveLattice = nullptr;
    host.supportsDynamicWorkspaces = false;
    host.appliesWindowAppearance = false;
    host.layoutImportSources = {};
    return host;
}

qint64 probePlacementSocketPid(const QString& socketPath)
{
    // QLocalSocket::connectToServer() treats a path not starting with '/' as a
    // name under /tmp, while QFileInfo::exists() checks CWD or Qt resources.
    if (!socketPath.startsWith(QLatin1Char('/')) || !QFileInfo::exists(socketPath)) {
        return 0;
    }
    PhosphorIpc::IpcClient client;
    client.setConnectTimeout(0);
    if (!client.connectToServer(socketPath)) {
        return 0;
    }
    const qint64 pid = client.state() == PhosphorIpc::IpcClient::State::Connected ? client.serverPid() : 0;
    client.close();
    return pid;
}

qint64 probePlacementHostPid(const QList<PhosphorConfig::HostDescriptor>& descriptors,
                             const std::optional<PhosphorConfig::HostRecord>& record,
                             const std::function<QString(const QString& socketRole)>& socketPathForRole,
                             const std::function<qint64(const QString& socketPath)>& probeSocket)
{
    const QStringList roles = candidateSocketRoles(descriptors, record);
    for (const QString& role : roles) {
        const QString socketPath = resolveSocketPath(role, socketPathForRole);
        const qint64 pid = probeSocket ? probeSocket(socketPath) : probePlacementSocketPid(socketPath);
        if (pid > 0) {
            return pid;
        }
    }
    return 0;
}

bool preparePlacementHost(const QList<PhosphorConfig::HostDescriptor>& descriptors,
                          const std::optional<PhosphorConfig::HostRecord>& record, const qint64 hostPid,
                          const QStringList& currentDesktops,
                          const std::function<void(const PhosphorEngineRuntime::PlacementSettingsHost&)>& installHost)
{
    if (descriptors.isEmpty()) {
        return false;
    }
    const PhosphorConfig::HostResolution resolution =
        PhosphorConfig::HostDirectory::resolve(descriptors, record, hostPid, currentDesktops);
    if (!resolution.host.has_value() || resolution.configPath.isEmpty() || resolution.host->id != kPhosphorHostId) {
        qCDebug(lcPhosphorControlModule) << "Active placement host is not phosphor. Skipping PlacementSettingsHost.";
        return false;
    }
    const PhosphorEngineRuntime::PlacementSettingsHost host = phosphorPlacementSettingsHost();
    if (installHost) {
        installHost(host);
    } else {
        PhosphorEngineRuntime::setPlacementSettingsHost(host);
    }
    return true;
}

bool preparePlacementHost()
{
    const PhosphorConfig::HostDirectory directory{QString(kPlacementHostApi)};
    const QList<PhosphorConfig::HostDescriptor> descriptors = directory.descriptors();
    if (descriptors.isEmpty()) {
        return false;
    }
    const std::optional<PhosphorConfig::HostRecord> record = directory.record();
    const qint64 hostPid = probePlacementHostPid(descriptors, record);
    return preparePlacementHost(descriptors, record, hostPid, PhosphorConfig::HostDirectory::currentDesktops());
}

} // namespace Phosphor::ControlModule
