// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QString>
#include <QStringList>

#include <expected>
#include <memory>
#include <optional>

namespace Phosphor {

/// Single client command and arguments launched in --kiosk mode.
struct KioskCommand
{
    QString program;
    QStringList arguments;

    [[nodiscard]] bool operator==(const KioskCommand&) const = default;
};

/// Validate --kiosk and --session CLI flags and extract the kiosk client command.
/// Returns std::nullopt when @p kiosk is false and @p positionalArguments is empty.
[[nodiscard]] std::expected<std::optional<KioskCommand>, QString>
parseKioskCommand(bool kiosk, bool session, const QStringList& positionalArguments);

/// Build the child process environment for the kiosk client from @p baseEnv.
/// Sets WAYLAND_DISPLAY and PHOSPHOR_SOCKET (or removes them when empty), and sets XDG_SESSION_TYPE=wayland.
/// Preserves GREETD_SOCK when present. Removes QT_QPA_PLATFORM when set to "phosphor",
/// PHOSPHOR_PLACEMENT_SOCKET, DISPLAY, and XAUTHORITY.
[[nodiscard]] QProcessEnvironment buildKioskChildEnvironment(const QProcessEnvironment& baseEnv,
                                                             const QString& waylandDisplay,
                                                             const QString& ipcSocketPath);

/// Owns and supervises the single client process started by Phosphor in --kiosk mode.
class KioskSession final : public QObject
{
    Q_OBJECT

public:
    static constexpr int kDefaultStopTimeoutMs = 3000;
    static constexpr int kKillWaitMs = 2000;
    static constexpr int kFailedToStartExitCode = 127;

    KioskSession(KioskCommand command, QProcessEnvironment environment, int stopTimeoutMs = kDefaultStopTimeoutMs,
                 QObject* parent = nullptr);
    ~KioskSession() override;

    KioskSession(const KioskSession&) = delete;
    KioskSession& operator=(const KioskSession&) = delete;

    /// Spawn the kiosk client process. Emits started() once running or exited() on failure/exit.
    bool start();

    /// Terminate the kiosk client cleanly (SIGTERM, bounded wait, SIGKILL fallback). Idempotent.
    void stop();

    [[nodiscard]] bool isRunning() const noexcept;
    [[nodiscard]] bool hasExited() const noexcept
    {
        return m_hasExited;
    }
    [[nodiscard]] int exitCode() const noexcept
    {
        return m_exitCode;
    }
    [[nodiscard]] qint64 processId() const noexcept;

    [[nodiscard]] const KioskCommand& command() const noexcept
    {
        return m_command;
    }
    [[nodiscard]] const QProcessEnvironment& environment() const noexcept
    {
        return m_environment;
    }

Q_SIGNALS:
    void started();
    void exited(int exitCode);

private:
    void handleFinished(int exitCode, QProcess::ExitStatus exitStatus);
    void handleErrorOccurred(QProcess::ProcessError error);

    KioskCommand m_command;
    QProcessEnvironment m_environment;
    int m_stopTimeoutMs = kDefaultStopTimeoutMs;
    std::unique_ptr<QProcess> m_process;
    bool m_started = false;
    bool m_stopping = false;
    bool m_hasExited = false;
    int m_exitCode = 0;
};

} // namespace Phosphor
