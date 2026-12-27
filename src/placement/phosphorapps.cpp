// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <placement/PhosphorApps.h>

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QProcess>
#include <QStandardPaths>

#include <csignal>
#include <signal.h>
#include <utility>

namespace Phosphor {

namespace {

Q_LOGGING_CATEGORY(lcPhosphorApps, "phosphor.apps")

} // namespace

PhosphorApps::PhosphorApps(EnvironmentProvider environmentProvider, ProcessLauncher launcher,
                           ExecutableResolver executableResolver)
    : m_environmentProvider(std::move(environmentProvider))
    , m_launcher(std::move(launcher))
    , m_executableResolver(std::move(executableResolver))
{
}

bool PhosphorApps::openSettings()
{
    return false;
}

QString PhosphorApps::findEditorExecutable(const QString& applicationDir)
{
    const QString fromPath = QStandardPaths::findExecutable(QStringLiteral("mullion"));
    if (!fromPath.isEmpty()) {
        return fromPath;
    }
    const QString dir = applicationDir.isEmpty() ? QCoreApplication::applicationDirPath() : applicationDir;
    if (!dir.isEmpty()) {
        const QFileInfo local(QDir(dir).filePath(QStringLiteral("mullion")));
        if (local.isFile() && local.isExecutable()) {
            return local.filePath();
        }
    }
    return {};
}

QStringList PhosphorApps::buildEditorArguments(const EditorRequest& request)
{
    QStringList args;
    if (request.newScrollingTemplate) {
        args << QStringLiteral("--new-scrolling-template");
    } else if (!request.scrollingTemplateId.isEmpty()) {
        args << QStringLiteral("--scrolling-template") << request.scrollingTemplateId;
    } else {
        if (!request.layoutId.isEmpty()) {
            args << QStringLiteral("--layout") << request.layoutId;
        }
        if (!request.screenId.isEmpty()) {
            args << QStringLiteral("--screen") << request.screenId;
        }
    }
    return args;
}

QProcessEnvironment PhosphorApps::buildChildEnvironment() const
{
    QProcessEnvironment env =
        m_environmentProvider ? m_environmentProvider() : QProcessEnvironment::systemEnvironment();
    if (env.value(QStringLiteral("QT_QPA_PLATFORM")) == QLatin1String("phosphor")) {
        env.remove(QStringLiteral("QT_QPA_PLATFORM"));
    }
    return env;
}

bool PhosphorApps::openEditor(const EditorRequest& request)
{
    const QString program = m_executableResolver ? m_executableResolver() : findEditorExecutable();
    if (program.isEmpty()) {
        qCWarning(lcPhosphorApps) << "Cannot open layout editor because the mullion executable is missing";
        return false;
    }
    const QStringList arguments = buildEditorArguments(request);
    const QProcessEnvironment env = buildChildEnvironment();
    if (m_launcher) {
        if (!m_launcher(program, arguments, env)) {
            qCWarning(lcPhosphorApps) << "Cannot start layout editor" << program << arguments;
            return false;
        }
        return true;
    }
    QProcess process;
    process.setProgram(program);
    process.setArguments(arguments);
    process.setProcessEnvironment(env);
    process.setChildProcessModifier([]() {
        sigset_t emptyMask;
        sigemptyset(&emptyMask);
        (void)::sigprocmask(SIG_SETMASK, &emptyMask, nullptr);
        std::signal(SIGPIPE, SIG_DFL);
    });
    if (!process.startDetached()) {
        qCWarning(lcPhosphorApps) << "Cannot start layout editor" << program << arguments;
        return false;
    }
    return true;
}

} // namespace Phosphor
