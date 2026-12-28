// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorConfig/HostDirectory.h>
#include <PhosphorEngineRuntime/PlacementSettingsHost.h>

#include <QList>
#include <QString>
#include <QStringList>
#include <QtTypes>

#include <functional>
#include <optional>

namespace Phosphor::ControlModule {

/// Returns Phosphor's PlacementSettingsHost for the `placement` settings module.
/// Phosphor draws its own window decorations and manages workspaces natively.
/// Both appliesWindowAppearance and supportsDynamicWorkspaces stay false.
[[nodiscard]] PhosphorEngineRuntime::PlacementSettingsHost phosphorPlacementSettingsHost();

/// Probes the server PID of the phosphor-ipc Unix socket at @p socketPath via SO_PEERCRED.
/// Returns 0 when @p socketPath is not absolute, does not exist, refuses the connection, or
/// runs as another user.
[[nodiscard]] qint64 probePlacementSocketPid(const QString& socketPath);

/// Probes candidate socket roles from @p descriptors and checks the recorded host's role first.
/// Returns the first running server PID, or 0 when no placement host responds.
[[nodiscard]] qint64
probePlacementHostPid(const QList<PhosphorConfig::HostDescriptor>& descriptors,
                      const std::optional<PhosphorConfig::HostRecord>& record,
                      const std::function<QString(const QString& socketRole)>& socketPathForRole = {},
                      const std::function<qint64(const QString& socketPath)>& probeSocket = {});

/// Resolves the active placement host and installs phosphorPlacementSettingsHost() when the host id is "phosphor".
/// Uses @p installHost when set, or calls PhosphorEngineRuntime::setPlacementSettingsHost().
/// Returns true when Phosphor is active and this call installs the host.
bool preparePlacementHost(
    const QList<PhosphorConfig::HostDescriptor>& descriptors, const std::optional<PhosphorConfig::HostRecord>& record,
    qint64 hostPid, const QStringList& currentDesktops,
    const std::function<void(const PhosphorEngineRuntime::PlacementSettingsHost&)>& installHost = {});

/// Resolves the active placement host with HostDirectory("placement"), socket probing, and XDG_CURRENT_DESKTOP.
/// Installs phosphorPlacementSettingsHost() only when "phosphor" is the active host.
/// Returns true when Phosphor is active and this call installs the host.
bool preparePlacementHost();

} // namespace Phosphor::ControlModule
