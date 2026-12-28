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

constexpr QLatin1StringView kFacetAppId("org.phosphor_works.Facet");

[[nodiscard]] QString findExecutable(const QString& binaryName, const QString& applicationDir)
{
    const QString fromPath = QStandardPaths::findExecutable(binaryName);
    if (!fromPath.isEmpty()) {
        return fromPath;
    }
    const QString dir = applicationDir.isEmpty() ? QCoreApplication::applicationDirPath() : applicationDir;
    if (!dir.isEmpty()) {
        const QFileInfo local(QDir(dir).filePath(binaryName));
        if (local.isFile() && local.isExecutable()) {
            return local.filePath();
        }
    }
    return {};
}

} // namespace

PhosphorApps::PhosphorApps(EnvironmentProvider environmentProvider, ProcessLauncher launcher,
                           ExecutableResolver executableResolver, ExecutableResolver settingsExecutableResolver,
                           ActivationTokenProvider activationTokenProvider,
                           ActivationTokenRevoker activationTokenRevoker)
    : m_environmentProvider(std::move(environmentProvider))
    , m_launcher(std::move(launcher))
    , m_executableResolver(std::move(executableResolver))
    , m_settingsExecutableResolver(std::move(settingsExecutableResolver))
    , m_activationTokenProvider(std::move(activationTokenProvider))
    , m_activationTokenRevoker(std::move(activationTokenRevoker))
{
}

bool PhosphorApps::openSettings()
{
    const QString program = m_settingsExecutableResolver ? m_settingsExecutableResolver() : findSettingsExecutable();
    if (program.isEmpty()) {
        qCWarning(lcPhosphorApps)
            << "Cannot open settings because the facet executable is missing. Install the facet package.";
        return false;
    }
    const QStringList arguments{QStringLiteral("--module"), QStringLiteral("phosphor")};
    QProcessEnvironment env = buildChildEnvironment();
    QString token;
    if (m_activationTokenProvider) {
        token = m_activationTokenProvider(QString(kFacetAppId));
        if (!token.isEmpty()) {
            env.insert(QStringLiteral("XDG_ACTIVATION_TOKEN"), token);
        }
    }
    if (!launchDetached(program, arguments, env, QLatin1StringView("settings"))) {
        if (!token.isEmpty() && m_activationTokenRevoker) {
            m_activationTokenRevoker(token);
        }
        return false;
    }
    return true;
}

QString PhosphorApps::findSettingsExecutable(const QString& applicationDir)
{
    return findExecutable(QStringLiteral("facet"), applicationDir);
}

QString PhosphorApps::findEditorExecutable(const QString& applicationDir)
{
    return findExecutable(QStringLiteral("mullion"), applicationDir);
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
    env.remove(QStringLiteral("XDG_ACTIVATION_TOKEN"));
    return env;
}

bool PhosphorApps::launchDetached(const QString& program, const QStringList& arguments, const QProcessEnvironment& env,
                                  const QLatin1StringView label) const
{
    if (m_launcher) {
        if (!m_launcher(program, arguments, env)) {
            qCWarning(lcPhosphorApps) << "Cannot start" << label << program << arguments;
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
        qCWarning(lcPhosphorApps) << "Cannot start" << label << program << arguments;
        return false;
    }
    return true;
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
    return launchDetached(program, arguments, env, QLatin1StringView("layout editor"));
}

} // namespace Phosphor
