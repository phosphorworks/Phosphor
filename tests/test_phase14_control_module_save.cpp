// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// Loads the real settings module, as the settings app does. A process can load it only once, because its QML types
// register once, so this test has a program of its own.

#include <PhosphorControl/ApplicationController.h>
#include <PhosphorControl/ModuleHost.h>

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
    /// The pages of the placement engine write files of their own. A save and an action that writes at once tell the
    /// engine to read them, because Phosphor does not watch them while `configWatchReload` is false.
    void aWriteReloadsThePlacementFiles()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString socketPath = dir.filePath(QStringLiteral("phosphor.sock"));
        const QList<std::pair<const char*, QByteArray>> variables{{"PHOSPHOR_CONTROL_SOCKET", socketPath.toUtf8()},
                                                                  {"XDG_CONFIG_HOME", dir.path().toUtf8()}};
        QList<QByteArray> before;
        for (const auto& [name, value] : variables) {
            before.append(qgetenv(name));
            qputenv(name, value);
        }
        const auto environmentGuard = qScopeGuard([&]() {
            for (qsizetype i = 0; i < variables.size(); ++i) {
                qputenv(variables.at(i).first, before.at(i));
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
        QTRY_VERIFY(received.contains("lockedChanged"));
        QVERIFY(!received.contains("\"reloadEngine\""));
        Q_EMIT app.applyAllComplete(true, {});
        QTRY_COMPARE(received.count("\"reloadEngine\""), 1);
        // An import and other actions of the pages write at once and not with a save.
        app.notifyFilesWritten();
        QTRY_COMPARE(received.count("\"reloadEngine\""), 2);
    }
};

QTEST_GUILESS_MAIN(TestPhase14ControlModuleSave)
#include "test_phase14_control_module_save.moc"
