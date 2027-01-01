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
#include <QHash>
#include <QLocalServer>
#include <QLocalSocket>
#include <QScopeGuard>
#include <QString>
#include <QStringList>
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

        // The pages of the headings System and Input, and the addresses of before.
        for (const QString& page :
             {QStringLiteral("accessibility"), QStringLiteral("session"), QStringLiteral("privacy")}) {
            const PhosphorControl::ModulePageMetadata* const pageMeta = meta->page(page);
            QVERIFY2(pageMeta, qPrintable(page));
            QCOMPARE(pageMeta->category, QStringLiteral("system"));
        }
        const PhosphorControl::ModulePageMetadata* const keyboardMeta = meta->page(QStringLiteral("keyboard"));
        QVERIFY(keyboardMeta);
        QCOMPARE(keyboardMeta->category, QStringLiteral("input"));
        const QHash<QString, QString> addresses{
            {QStringLiteral("phosphor:startup"), QStringLiteral("phosphor:session#startupCommands")},
            {QStringLiteral("phosphor:startup#startupCommands"), QStringLiteral("phosphor:session#startupCommands")},
            {QStringLiteral("phosphor:startup#xdgAutostart"), QStringLiteral("phosphor:session#xdgAutostart")},
            {QStringLiteral("phosphor:startup#sessionEnvironment"),
             QStringLiteral("phosphor:session#sessionEnvironment")},
            {QStringLiteral("phosphor:startup#screencastPrivacy"),
             QStringLiteral("phosphor:privacy#screencastPrivacy")},
            {QStringLiteral("phosphor:accessibility#resetLiveZoom"),
             QStringLiteral("phosphor:accessibility#zoomFactor")},
            {QStringLiteral("phosphor:accessibility#followPointer"),
             QStringLiteral("phosphor:accessibility#zoomTracking")},
            {QStringLiteral("phosphor:accessibility#invertColors"),
             QStringLiteral("phosphor:accessibility#colorFilter")},
            {QStringLiteral("phosphor:accessibility#grayscale"), QStringLiteral("phosphor:accessibility#colorFilter")},
            {QStringLiteral("phosphor:input#xkbLayout"), QStringLiteral("phosphor:keyboard#keyboardLayouts")},
            {QStringLiteral("phosphor:input#layoutToggleShortcut"),
             QStringLiteral("phosphor:keyboard#layoutToggleShortcut")},
            {QStringLiteral("phosphor:input#composeKey"), QStringLiteral("phosphor:keyboard#composeKey")},
            {QStringLiteral("phosphor:input#numlockOnStartup"), QStringLiteral("phosphor:keyboard#numlockOnStartup")},
            {QStringLiteral("phosphor:input#perWindowLayout"), QStringLiteral("phosphor:keyboard#perWindowLayout")},
            {QStringLiteral("phosphor:input#repeatRate"), QStringLiteral("phosphor:keyboard#repeatRate")},
            {QStringLiteral("phosphor:input#repeatDelayMs"), QStringLiteral("phosphor:keyboard#repeatDelayMs")},
        };
        QVERIFY(!app.registry()->hasPage(QStringLiteral("phosphor:startup")));
        for (auto it = addresses.cbegin(); it != addresses.cend(); ++it) {
            const QString target = host.resolvePageAlias(it.key());
            QCOMPARE(target, it.value());
            const PhosphorControl::ModulePageMetadata* const pageMeta =
                meta->page(target.section(QLatin1Char(':'), 1).section(QLatin1Char('#'), 0, 0));
            QVERIFY2(pageMeta, qPrintable(target));
            QVERIFY2(pageMeta->anchors.contains(target.section(QLatin1Char('#'), 1)), qPrintable(target));
        }

        // The settings of the tabs Startup and Environment are a part of the page Session and power.
        auto* const startup = session->property("startup").value<QObject*>();
        QVERIFY(startup);
        const QString sessionPage = QStringLiteral("phosphor:session");
        QVERIFY(!app.isPageOwnDirty(sessionPage));
        QVERIFY(startup->setProperty("xdgAutostart", false));
        QVERIFY(app.isPageOwnDirty(sessionPage));
        QVERIFY(app.isDirty());
        app.setCurrentPageId(sessionPage);
        QVERIFY(app.canResetPage(sessionPage));
        app.resetCurrentPage();
        QCOMPARE(startup->property("xdgAutostart"), QVariant(true));
        QVERIFY(!app.isPageOwnDirty(sessionPage));

        // An import replaces what the user changed, also in the part of a page and on the page Privacy.
        QObject* const privacy = app.registry()->controller(QStringLiteral("phosphor:privacy"));
        QObject* const compatibility = app.registry()->controller(QStringLiteral("phosphor:compatibility"));
        QVERIFY(privacy && compatibility);
        QVERIFY(startup->setProperty("xdgAutostart", false));
        bool isDone = false;
        QVERIFY(QMetaObject::invokeMethod(privacy, "addBlockedAppId", Q_RETURN_ARG(bool, isDone),
                                          Q_ARG(QString, QStringLiteral("org.example.Staged"))));
        QVERIFY(isDone);
        QVERIFY(app.isDirty());
        const QString importPath = dir.filePath(QStringLiteral("import.json"));
        QFile importFile(importPath);
        QVERIFY(importFile.open(QIODevice::WriteOnly));
        importFile.write(R"json({"startup": {"execOnce": [["waybar"]]},
                                 "privacy": {"screencastBlockAppIds": ["org.example.Imported"]}})json");
        importFile.close();
        QVERIFY(QMetaObject::invokeMethod(compatibility, "importConfigFromFile", Q_RETURN_ARG(bool, isDone),
                                          Q_ARG(QString, importPath)));
        QVERIFY(isDone);
        QCOMPARE(startup->property("xdgAutostart"), QVariant(true));
        QCOMPARE(startup->property("commandCount"), QVariant(1));
        QCOMPARE(privacy->property("screencastBlockAppIds").toStringList(),
                 QStringList{QStringLiteral("org.example.Imported")});
        QVERIFY(!app.isDirty());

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
