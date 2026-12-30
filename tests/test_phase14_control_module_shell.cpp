// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// Loads the real settings module beside a module with the ID of the desktop shell. A process can load the real module
// only once, so this test has a program of its own. test_phase14_control_module_save loads the module alone.

#include <PhosphorControl/ApplicationController.h>
#include <PhosphorControl/ModuleHost.h>
#include <PhosphorControl/PageController.h>
#include <PhosphorControl/PageRegistry.h>
#include <PhosphorIpc/IpcRouter.h>

#include <QDir>
#include <QFile>
#include <QString>
#include <QTemporaryDir>
#include <QTest>
#include <QVariantMap>

/// The session of a compositor where a program runs the idle times.
class ClaimedSession final : public QObject
{
    Q_OBJECT

public:
    Q_INVOKABLE QVariantMap status() const
    {
        return {{QStringLiteral("idleClaimed"), true}};
    }
};

class TestPhase14ControlModuleShell final : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void theShellHasTheIdleTimesAndTheColorScheme()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString modules = dir.filePath(QStringLiteral("modules"));
        const QFileDevice::Permissions mode = QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner;
        QVERIFY(QDir().mkpath(modules));
        QVERIFY(QFile::setPermissions(modules, mode));
        const QList<std::pair<QString, QString>> files{
            {QStringLiteral(PHOSPHOR_CONTROL_MODULE_PATH), modules + QStringLiteral("/phosphor.so")},
            {QStringLiteral(SHELL_MODULE_PATH), modules + QStringLiteral("/lambent.so")}};
        for (const auto& [from, to] : files) {
            QVERIFY(QFile::copy(from, to));
            QVERIFY(QFile::setPermissions(to, mode));
        }

        const QString socket = dir.filePath(QStringLiteral("phosphor.sock"));
        ClaimedSession session;
        PhosphorIpc::IpcRouter router;
        QVERIFY(router.registerTarget(QStringLiteral("session"), &session));
        QVERIFY(router.start(socket));
        qputenv("PHOSPHOR_CONTROL_SOCKET", socket.toUtf8());

        PhosphorControl::ApplicationController app;
        PhosphorControl::ModuleHost host(&app);
        host.setSearchPaths({{modules, PhosphorRegistry::PluginOrigin::Development}});
        host.setSentinelPath(dir.filePath(QStringLiteral("loading")));
        host.setLiveReload(false);
        host.start();
        QCOMPARE(host.moduleIds(), (QStringList{QStringLiteral("lambent"), QStringLiteral("phosphor")}));
        QString error;
        QVERIFY2(host.loadModule(QStringLiteral("phosphor"), &error), qPrintable(error));

        const QObject* const page = app.registry()->controller(QStringLiteral("phosphor:session"));
        QVERIFY(page);
        QTRY_COMPARE(page->property("idleTimesInShell"), QVariant(true));
        const QObject* const appearance = app.registry()->controller(QStringLiteral("phosphor:appearance"));
        QVERIFY(appearance);
        QCOMPARE(appearance->property("portalColorSchemeInShell"), QVariant(true));
    }
};

QTEST_GUILESS_MAIN(TestPhase14ControlModuleShell)
#include "test_phase14_control_module_shell.moc"
