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

#include <algorithm>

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
        // The facts that the page About of the settings app shows.
        QVERIFY(!meta->version.isEmpty());
        QCOMPARE(meta->license, QStringLiteral("GPL-3.0-or-later"));
        QCOMPARE(meta->sourceUrl, QStringLiteral("https://github.com/phosphorworks/Phosphor"));
        QCOMPARE(meta->documentationUrl, QStringLiteral("https://phosphor-works.org/phosphor/"));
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
        QStringList extensionIds;
        for (const PhosphorControl::ModuleHost::ModuleExtension& extension : extensions) {
            extensionIds.append(extension.id);
            QVERIFY2(extension.domain, qPrintable(extension.id));
        }
        QCOMPARE(extensionIds,
                 (QStringList{QStringLiteral("nightLightScreens"), QStringLiteral("screensArrange"),
                              QStringLiteral("screensColor"), QStringLiteral("gesturesTouchpad"),
                              QStringLiteral("gesturesEdges"), QStringLiteral("compatibilityGraphics"),
                              QStringLiteral("compatibilityPlugins"), QStringLiteral("compatibilityConfiguration"),
                              QStringLiteral("shellSurfaces")}));

        // The pages of the headings System and Input, and the addresses of before.
        for (const QString& page :
             {QStringLiteral("accessibility"), QStringLiteral("session"), QStringLiteral("privacy")}) {
            const PhosphorControl::ModulePageMetadata* const pageMeta = meta->page(page);
            QVERIFY2(pageMeta, qPrintable(page));
            QCOMPARE(pageMeta->category, QStringLiteral("system"));
        }
        for (const QString& page : {QStringLiteral("keyboard"), QStringLiteral("pointer")}) {
            const PhosphorControl::ModulePageMetadata* const pageMeta = meta->page(page);
            QVERIFY2(pageMeta, qPrintable(page));
            QCOMPARE(pageMeta->category, QStringLiteral("input"));
        }
        QHash<QString, QString> addresses{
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
        // These anchors of the old pages Input and Cursor have their name on the new page.
        const auto move = [&addresses](const QString& from, const QString& to, const QStringList& anchors) {
            for (const QString& anchor : anchors) {
                addresses.insert(from + QLatin1Char('#') + anchor, to + QLatin1Char('#') + anchor);
            }
        };
        move(QStringLiteral("phosphor:input"), QStringLiteral("phosphor:focus"),
             {QStringLiteral("focusPolicy"), QStringLiteral("raiseOnClick"), QStringLiteral("raiseOnFocus"),
              QStringLiteral("warpMouseToFocus"), QStringLiteral("focusFollowsMouseDelayMs"),
              QStringLiteral("focusStealingPrevention")});
        move(QStringLiteral("phosphor:input"), QStringLiteral("phosphor:pointer"),
             {QStringLiteral("middleClickPaste"), QStringLiteral("touchpadTapToClick"),
              QStringLiteral("touchpadDisableWhileTyping"), QStringLiteral("tabletOutputName"),
              QStringLiteral("tabletArea"), QStringLiteral("deviceOverrides")});
        move(QStringLiteral("phosphor:cursor"), QStringLiteral("phosphor:pointer"),
             {QStringLiteral("cursorTheme"), QStringLiteral("cursorSize"), QStringLiteral("hideWhenTyping"),
              QStringLiteral("hideAfterInactiveMs"), QStringLiteral("shakeToFind")});
        addresses.insert(QStringLiteral("phosphor:input#mouseAccelSpeed"),
                         QStringLiteral("phosphor:pointer#pointerSpeed"));
        addresses.insert(QStringLiteral("phosphor:input#mouseNaturalScroll"),
                         QStringLiteral("phosphor:pointer#naturalScrolling"));
        addresses.insert(QStringLiteral("phosphor:input#touchpadNaturalScroll"),
                         QStringLiteral("phosphor:pointer#naturalScrolling"));
        addresses.insert(QStringLiteral("phosphor:cursor"), QStringLiteral("phosphor:pointer#cursorTheme"));
        QCOMPARE(host.resolvePageAlias(QStringLiteral("phosphor:input")), QStringLiteral("phosphor:pointer"));
        for (const QString& page : {QStringLiteral("startup"), QStringLiteral("input"), QStringLiteral("cursor"),
                                    QStringLiteral("outputs"), QStringLiteral("gestures"), QStringLiteral("xwayland"),
                                    QStringLiteral("plugins"), QStringLiteral("compatibility")}) {
            QVERIFY(!app.registry()->hasPage(QStringLiteral("phosphor:") + page));
        }
        // The old pages with the screens and the gestures are on pages of the placement module now.
        const auto moveToTab = [&addresses](const QString& from, const QString& to, const QStringList& anchors) {
            for (const QString& anchor : anchors) {
                addresses.insert(from + QLatin1Char('#') + anchor, to + QStringLiteral("#phosphor:") + anchor);
            }
        };
        addresses.insert(QStringLiteral("phosphor:outputs"),
                         QStringLiteral("placement:screens#phosphor:monitorArrangement"));
        moveToTab(QStringLiteral("phosphor:outputs"), QStringLiteral("placement:screens"),
                  {QStringLiteral("monitorArrangement"), QStringLiteral("vrrMode"), QStringLiteral("allowTearing"),
                   QStringLiteral("hdr"), QStringLiteral("sdrBrightness"), QStringLiteral("displayProfiles"),
                   QStringLiteral("connectedOutputs"), QStringLiteral("savedOutputs")});
        moveToTab(QStringLiteral("phosphor:compatibility"), QStringLiteral("placement:screens"),
                  {QStringLiteral("directScanout"), QStringLiteral("vfrIdle")});
        addresses.insert(QStringLiteral("phosphor:gestures"),
                         QStringLiteral("placement:gestures#phosphor:swipe3Horizontal"));
        moveToTab(QStringLiteral("phosphor:gestures"), QStringLiteral("placement:gestures"),
                  {QStringLiteral("swipe3Horizontal"), QStringLiteral("swipe3Vertical"),
                   QStringLiteral("swipe4Horizontal"), QStringLiteral("swipe4Vertical"),
                   QStringLiteral("swipeDistancePx"), QStringLiteral("gestureBindings"),
                   QStringLiteral("dndEdgeWorkspaceSwitch")});
        const QString compatibilityPage = QStringLiteral("placement:compatibility");
        addresses.insert(QStringLiteral("phosphor:xwayland"),
                         compatibilityPage + QStringLiteral("#phosphor:xwaylandEnabled"));
        moveToTab(QStringLiteral("phosphor:xwayland"), compatibilityPage,
                  {QStringLiteral("xwaylandEnabled"), QStringLiteral("xwaylandScaleMode")});
        addresses.insert(QStringLiteral("phosphor:plugins"),
                         compatibilityPage + QStringLiteral("#phosphor:pluginsEnabled"));
        moveToTab(QStringLiteral("phosphor:plugins"), compatibilityPage,
                  {QStringLiteral("pluginsEnabled"), QStringLiteral("pluginTimeout"), QStringLiteral("pluginMemoryCap"),
                   QStringLiteral("pluginPaths"), QStringLiteral("pluginsDisabled")});
        addresses.insert(QStringLiteral("phosphor:compatibility"),
                         compatibilityPage + QStringLiteral("#phosphor:primaryGpu"));
        moveToTab(QStringLiteral("phosphor:compatibility"), compatibilityPage,
                  {QStringLiteral("primaryGpu"), QStringLiteral("explicitSync"), QStringLiteral("configManagement"),
                   QStringLiteral("configWatchReload")});
        addresses.insert(QStringLiteral("phosphor:compatibility#validateConfig"),
                         compatibilityPage + QStringLiteral("#phosphor:configFile"));
        for (const QString& page : {QStringLiteral("phosphor:pointer"), QStringLiteral("phosphor:cursor")}) {
            moveToTab(page, compatibilityPage, {QStringLiteral("cursorHardwarePolicy")});
        }
        for (const QString& anchor : {QStringLiteral("hotCorners"), QStringLiteral("screenEdges")}) {
            addresses.insert(QStringLiteral("phosphor:gestures#") + anchor,
                             QStringLiteral("placement:gestures#phosphor:screenEdgeActions"));
        }
        for (auto it = addresses.cbegin(); it != addresses.cend(); ++it) {
            const QString target = host.resolvePageAlias(it.key());
            QCOMPARE(target, it.value());
            const QString targetPage = target.section(QLatin1Char('#'), 0, 0);
            if (!targetPage.startsWith(QLatin1String("phosphor:"))) {
                const QString anchor = target.section(QLatin1Char('#'), 1).section(QLatin1Char(':'), 1);
                QVERIFY2(std::ranges::any_of(extensions,
                                             [&](const PhosphorControl::ModuleHost::ModuleExtension& extension) {
                                                 const auto* const section = meta->extension(extension.id);
                                                 return section && section->target == targetPage
                                                     && section->anchors.contains(anchor);
                                             }),
                         qPrintable(target));
                continue;
            }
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

        // The look of the pointer is a part of the page Pointer.
        QObject* const pointer = app.registry()->controller(QStringLiteral("phosphor:pointer"));
        QVERIFY(pointer);
        auto* const look = pointer->property("look").value<QObject*>();
        QVERIFY(look);
        const QString pointerPage = QStringLiteral("phosphor:pointer");
        QVERIFY(!app.isPageOwnDirty(pointerPage));
        QVERIFY(look->setProperty("size", 48));
        QVERIFY(app.isPageOwnDirty(pointerPage));
        app.setCurrentPageId(pointerPage);
        app.resetCurrentPage();
        QCOMPARE(look->property("size"), QVariant(24));
        QVERIFY(!app.isPageOwnDirty(pointerPage));

        // An import replaces what the user changed, also in the part of a page and on the page Privacy.
        QObject* const privacy = app.registry()->controller(QStringLiteral("phosphor:privacy"));
        const auto configuration = std::ranges::find(extensions, QStringLiteral("compatibilityConfiguration"),
                                                     &PhosphorControl::ModuleHost::ModuleExtension::id);
        QVERIFY(configuration != extensions.cend());
        QObject* const compatibility = configuration->domain;
        QVERIFY(privacy && compatibility);
        QVERIFY(startup->setProperty("xdgAutostart", false));
        QVERIFY(look->setProperty("size", 48));
        QObject* const focus = app.registry()->controller(QStringLiteral("phosphor:focus"));
        QVERIFY(focus);
        QVERIFY(pointer->setProperty("mouseLeftHanded", true));
        QVERIFY(focus->setProperty("raiseOnFocus", true));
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
        QCOMPARE(look->property("size"), QVariant(24));
        QCOMPARE(pointer->property("mouseLeftHanded"), QVariant(false));
        QCOMPARE(focus->property("raiseOnFocus"), QVariant(false));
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
