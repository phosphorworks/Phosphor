// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// Loads the real settings module, as the settings app does. A process can load it only once, because its QML types
// register once, so this test has a program of its own.

#include <PhosphorControl/ApplicationController.h>
#include <PhosphorControl/ModuleHost.h>
#include <PhosphorControl/ModuleMetadata.h>
#include <PhosphorControl/PageController.h>
#include <PhosphorControl/PageRegistry.h>
#include <PhosphorControl/StagingDomain.h>

#include <QDir>
#include <QFile>
#include <QLocalServer>
#include <QLocalSocket>
#include <QScopeGuard>
#include <QString>
#include <QTemporaryDir>
#include <QTest>

class TestPhase14ControlModuleSave final : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    /// Phosphor follows the files, so the pages of the app send no reload.
    void aWriteSendsNoReload()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString socketPath = dir.filePath(QStringLiteral("phosphor.sock"));
        const QList<std::pair<const char*, QByteArray>> variables{{"PHOSPHOR_CONTROL_SOCKET", socketPath.toUtf8()},
                                                                  {"XDG_CONFIG_HOME", dir.path().toUtf8()}};
        QList<QByteArray> oldValues;
        for (const auto& [name, value] : variables) {
            oldValues.append(qgetenv(name));
            qputenv(name, value);
        }
        const auto environmentGuard = qScopeGuard([&]() {
            for (qsizetype i = 0; i < variables.size(); ++i) {
                qputenv(variables.at(i).first, oldValues.at(i));
            }
        });
        QLocalServer server;
        QVERIFY2(server.listen(socketPath), qPrintable(server.errorString()));
        QByteArray received;
        connect(&server, &QLocalServer::newConnection, &server, [&server, &received]() {
            QLocalSocket* const socket = server.nextPendingConnection();
            connect(socket, &QLocalSocket::readyRead, socket, [socket, &received]() {
                received += socket->readAll();
            });
        });

        const QString modules = dir.filePath(QStringLiteral("modules"));
        const QString module = modules + QStringLiteral("/module.so");
        const QFileDevice::Permissions mode = QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner;
        QVERIFY(QDir().mkpath(modules));
        QVERIFY(QFile::setPermissions(modules, mode));
        QVERIFY(QFile::copy(QStringLiteral(PHOSPHOR_CONTROL_MODULE_PATH), module));
        QVERIFY(QFile::setPermissions(module, mode));

        PhosphorControl::ApplicationController app;
        PhosphorControl::ModuleHost host(&app);
        host.setSearchPaths({{modules, PhosphorRegistry::PluginOrigin::Development}});
        host.setSentinelPath(dir.filePath(QStringLiteral("loading")));
        host.setLiveReload(false);
        host.start();
        QCOMPARE(host.moduleIds().size(), 1);
        QString error;
        QVERIFY2(host.loadModule(host.moduleIds().constFirst(), &error), qPrintable(error));
        // With no module of a shell, the pages show all settings of Phosphor.
        const QObject* const session = app.registry()->controller(QStringLiteral("phosphor:session"));
        QVERIFY(session);
        QCOMPARE(session->property("idleTimesInShell"), QVariant(false));
        const QObject* const appearance = app.registry()->controller(QStringLiteral("phosphor:appearance"));
        QVERIFY(appearance);
        QCOMPARE(appearance->property("portalColorSchemeInShell"), QVariant(false));

        // Verify metadata and extension registration on the loaded plugin.
        const auto meta = host.metadata(QStringLiteral("phosphor"));
        QVERIFY(meta.has_value());
        QCOMPARE(meta->slotVersion(QStringLiteral("session"), QStringLiteral("idle-lock")), 1);
        QCOMPARE(meta->slotVersion(QStringLiteral("session"), QStringLiteral("tabs")), 1);
        const PhosphorControl::ModuleExtensionMetadata* const extMeta =
            meta->extension(QStringLiteral("nightLightScreens"));
        QVERIFY(extMeta != nullptr);
        QCOMPARE(extMeta->target, QStringLiteral("lambent:night-light"));
        QCOMPARE(extMeta->slot, QStringLiteral("screens"));
        QCOMPARE(extMeta->targetVersion, 1);

        const QList<PhosphorControl::ModuleHost::ModuleExtension> extensions =
            host.moduleExtensions(QStringLiteral("phosphor"));
        QCOMPARE(extensions.size(), 1);
        QCOMPARE(extensions.constFirst().id, QStringLiteral("nightLightScreens"));
        QVERIFY(extensions.constFirst().domain != nullptr);
        QVERIFY(static_cast<QObject*>(extensions.constFirst().domain)
                != app.registry()->controller(QStringLiteral("phosphor:outputs")));
        QTRY_VERIFY(received.contains("lockedChanged"));
        const qsizetype before = received.size();
        Q_EMIT app.applyAllComplete(true, {});
        // An import and other actions of the pages write at once and not with a save.
        app.notifyFilesWritten();
        QTest::qWait(300);
        QCOMPARE(received.mid(before), QByteArray());
    }
};

QTEST_GUILESS_MAIN(TestPhase14ControlModuleSave)
#include "test_phase14_control_module_save.moc"
