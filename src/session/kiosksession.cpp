// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <session/KioskSession.h>

#include <QPointer>
#include <QTextStream>

#include <csignal>
#include <utility>

namespace Phosphor {

std::expected<std::optional<KioskCommand>, QString> parseKioskCommand(bool kiosk, bool session,
                                                                      const QStringList& positionalArguments)
{
    if (!kiosk) {
        if (!positionalArguments.isEmpty()) {
            return std::unexpected(
                QStringLiteral("Unexpected positional arguments without --kiosk: %1").arg(positionalArguments.first()));
        }
        return std::optional<KioskCommand>{};
    }

    if (session) {
        return std::unexpected(QStringLiteral("--kiosk cannot be combined with --session"));
    }

    if (positionalArguments.isEmpty() || positionalArguments.first().isEmpty()) {
        return std::unexpected(
            QStringLiteral("--kiosk requires a client command (for example: phosphor --kiosk -- lanthorn)"));
    }

    KioskCommand cmd;
    cmd.program = positionalArguments.first();
    cmd.arguments = positionalArguments.mid(1);
    return std::optional<KioskCommand>{std::move(cmd)};
}

QProcessEnvironment buildKioskChildEnvironment(const QProcessEnvironment& baseEnv, const QString& waylandDisplay,
                                               const QString& ipcSocketPath)
{
    QProcessEnvironment env = baseEnv;
    if (env.value(QStringLiteral("QT_QPA_PLATFORM")) == QLatin1String("phosphor")) {
        env.remove(QStringLiteral("QT_QPA_PLATFORM"));
    }
    env.remove(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET"));
    env.remove(QStringLiteral("DISPLAY"));
    env.remove(QStringLiteral("XAUTHORITY"));

    if (!waylandDisplay.isEmpty()) {
        env.insert(QStringLiteral("WAYLAND_DISPLAY"), waylandDisplay);
    } else {
        env.remove(QStringLiteral("WAYLAND_DISPLAY"));
    }
    if (!ipcSocketPath.isEmpty()) {
        env.insert(QStringLiteral("PHOSPHOR_SOCKET"), ipcSocketPath);
    } else {
        env.remove(QStringLiteral("PHOSPHOR_SOCKET"));
    }
    env.insert(QStringLiteral("XDG_SESSION_TYPE"), QStringLiteral("wayland"));
    return env;
}

KioskSession::KioskSession(KioskCommand command, QProcessEnvironment environment, int stopTimeoutMs, QObject* parent)
    : QObject(parent)
    , m_command(std::move(command))
    , m_environment(std::move(environment))
    , m_stopTimeoutMs(stopTimeoutMs > 0 ? stopTimeoutMs : kDefaultStopTimeoutMs)
{
}

KioskSession::~KioskSession()
{
    stop();
}

bool KioskSession::start()
{
    if (m_started || m_stopping) {
        return false;
    }
    m_started = true;
    m_hasExited = false;
    m_exitCode = 0;

    if (m_command.program.isEmpty()) {
        m_hasExited = true;
        m_exitCode = kFailedToStartExitCode;
        Q_EMIT exited(m_exitCode);
        return false;
    }

    m_process = std::make_unique<QProcess>();
    m_process->setProgram(m_command.program);
    m_process->setArguments(m_command.arguments);
    m_process->setProcessEnvironment(m_environment);
    m_process->setProcessChannelMode(QProcess::ForwardedChannels);
    m_process->setChildProcessModifier([]() {
        sigset_t emptyMask;
        sigemptyset(&emptyMask);
        (void)::sigprocmask(SIG_SETMASK, &emptyMask, nullptr);
        std::signal(SIGPIPE, SIG_DFL);
    });

    QObject::connect(m_process.get(), &QProcess::started, this, &KioskSession::started);
    QObject::connect(m_process.get(), &QProcess::finished, this, &KioskSession::handleFinished);
    QObject::connect(m_process.get(), &QProcess::errorOccurred, this, &KioskSession::handleErrorOccurred);

    const QPointer<KioskSession> self(this);
    m_process->start();
    return self && !self->m_hasExited;
}

void KioskSession::stop()
{
    m_stopping = true;
    if (!m_process || m_process->state() == QProcess::NotRunning) {
        return;
    }
    m_process->terminate();
    if (!m_process->waitForFinished(m_stopTimeoutMs)) {
        m_process->kill();
        (void)m_process->waitForFinished(kKillWaitMs);
    }
}

bool KioskSession::isRunning() const noexcept
{
    return m_process && m_process->state() != QProcess::NotRunning;
}

qint64 KioskSession::processId() const noexcept
{
    return m_process ? m_process->processId() : 0;
}

void KioskSession::handleFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    if (m_stopping || m_hasExited) {
        return;
    }
    int resolvedCode = exitCode;
    if (exitStatus == QProcess::CrashExit) {
        resolvedCode = (exitCode > 0 && exitCode < 128) ? (128 + exitCode) : 1;
    }
    m_hasExited = true;
    m_exitCode = resolvedCode;
    Q_EMIT exited(resolvedCode);
}

void KioskSession::handleErrorOccurred(QProcess::ProcessError error)
{
    if (error != QProcess::FailedToStart || m_stopping || m_hasExited) {
        return;
    }
    QTextStream(stderr) << "Failed to start kiosk command '" << m_command.program
                        << "': " << (m_process ? m_process->errorString() : QStringLiteral("unknown error")) << "\n";
    m_hasExited = true;
    m_exitCode = kFailedToStartExitCode;
    Q_EMIT exited(m_exitCode);
}

} // namespace Phosphor
