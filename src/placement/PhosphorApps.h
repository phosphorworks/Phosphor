// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorEngineRuntime/IHostApps.h>

#include <QProcessEnvironment>
#include <QString>
#include <QStringList>

#include <functional>

namespace Phosphor {

/// Launches host applications that EngineRuntime requests (such as Mullion).
class PhosphorApps final : public PhosphorEngineRuntime::IHostApps
{
public:
    using EnvironmentProvider = std::function<QProcessEnvironment()>;
    using ProcessLauncher =
        std::function<bool(const QString& program, const QStringList& arguments, const QProcessEnvironment& env)>;
    using ExecutableResolver = std::function<QString()>;

    explicit PhosphorApps(EnvironmentProvider environmentProvider = {}, ProcessLauncher launcher = {},
                          ExecutableResolver executableResolver = {});
    ~PhosphorApps() override = default;

    /// Returns false because Phosphor has no standalone settings binary.
    bool openSettings() override;

    /// Launches Mullion for @p request with the child process environment.
    /// Returns false when Mullion is missing or fails to start.
    bool openEditor(const EditorRequest& request) override;

    /// Locates the `mullion` executable on PATH, or in @p applicationDir (or the application directory when empty).
    /// Returns an empty string when no executable binary exists.
    [[nodiscard]] static QString findEditorExecutable(const QString& applicationDir = {});

    /// Builds Mullion command-line arguments for @p request.
    [[nodiscard]] static QStringList buildEditorArguments(const EditorRequest& request);

private:
    [[nodiscard]] QProcessEnvironment buildChildEnvironment() const;

    EnvironmentProvider m_environmentProvider;
    ProcessLauncher m_launcher;
    ExecutableResolver m_executableResolver;
};

} // namespace Phosphor
