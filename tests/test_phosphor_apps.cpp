// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <placement/PhosphorApps.h>
#include <session/SessionManager.h>

#include <QDir>
#include <QFile>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>

using namespace Phosphor;
using EditorRequest = PhosphorEngineRuntime::IHostApps::EditorRequest;

namespace {

bool writeStubFile(const QString& path, bool executable)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return false;
    }
    if (file.write("#!/bin/sh\nexit 0\n") < 0) {
        return false;
    }
    file.close();
    QFileDevice::Permissions perms = QFileDevice::ReadOwner | QFileDevice::WriteOwner;
    if (executable) {
        perms |= QFileDevice::ExeOwner;
    }
    return file.setPermissions(perms);
}

} // namespace

class TestPhosphorApps : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testOpenSettingsLaunchesFacetWithActivationToken()
    {
        QString launchedProgram;
        QStringList launchedArgs;
        QProcessEnvironment launchedEnv;
        QString requestedAppId;
        QStringList revokedTokens;
        QString tokenToReturn = QStringLiteral("token-facet-123");
        bool shouldSucceed = true;
        QProcessEnvironment baseEnv;
        baseEnv.insert(QStringLiteral("XDG_ACTIVATION_TOKEN"), QStringLiteral("stale-inherited-token"));
        PhosphorApps apps(
            [&baseEnv]() {
                return baseEnv;
            },
            [&](const QString& program, const QStringList& args, const QProcessEnvironment& env) {
                launchedProgram = program;
                launchedArgs = args;
                launchedEnv = env;
                return shouldSucceed;
            },
            []() {
                return QStringLiteral("/usr/bin/mullion");
            },
            []() {
                return QStringLiteral("/usr/bin/facet");
            },
            [&](const QString& appId) {
                requestedAppId = appId;
                return tokenToReturn;
            },
            [&](const QString& token) {
                revokedTokens.append(token);
            });

        // Fresh token replaces any stale inherited XDG_ACTIVATION_TOKEN.
        QVERIFY(apps.openSettings());
        QCOMPARE(launchedProgram, QStringLiteral("/usr/bin/facet"));
        QCOMPARE(launchedArgs, (QStringList{QStringLiteral("--module"), QStringLiteral("phosphor")}));
        QCOMPARE(requestedAppId, QStringLiteral("org.phosphor_works.Facet"));
        QCOMPARE(launchedEnv.value(QStringLiteral("XDG_ACTIVATION_TOKEN")), QStringLiteral("token-facet-123"));
        QVERIFY(revokedTokens.isEmpty());

        // Stale inherited XDG_ACTIVATION_TOKEN is also scrubbed from openEditor().
        QVERIFY(apps.openEditor(EditorRequest{}));
        QVERIFY(!launchedEnv.contains(QStringLiteral("XDG_ACTIVATION_TOKEN")));

        // Empty activation token scrubs stale inherited XDG_ACTIVATION_TOKEN.
        tokenToReturn.clear();
        QVERIFY(apps.openSettings());
        QVERIFY(!launchedEnv.contains(QStringLiteral("XDG_ACTIVATION_TOKEN")));
        QVERIFY(revokedTokens.isEmpty());

        // Launcher failure propagates false and revokes the minted token.
        tokenToReturn = QStringLiteral("token-failed-launch");
        shouldSucceed = false;
        QVERIFY(!apps.openSettings());
        QCOMPARE(revokedTokens, QStringList{QStringLiteral("token-failed-launch")});

        // Launcher failure with empty token does not invoke revoker.
        tokenToReturn.clear();
        QVERIFY(!apps.openSettings());
        QCOMPARE(revokedTokens, QStringList{QStringLiteral("token-failed-launch")});
    }

    void testOpenSettingsMissingBinaryWarnsAndSkipsToken()
    {
        int launches = 0;
        int tokenCalls = 0;
        PhosphorApps apps(
            {},
            [&](const QString&, const QStringList&, const QProcessEnvironment&) {
                ++launches;
                return true;
            },
            {},
            []() {
                return QString();
            },
            [&](const QString&) {
                ++tokenCalls;
                return QStringLiteral("unused-token");
            });

        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("facet")));
        QVERIFY(!apps.openSettings());
        QCOMPARE(launches, 0);
        QCOMPARE(tokenCalls, 0);
    }

    void testFindSettingsExecutableDynamicDiscovery()
    {
        QTemporaryDir pathDir;
        QTemporaryDir appDir;
        QVERIFY(pathDir.isValid());
        QVERIFY(appDir.isValid());

        const bool hadPath = qEnvironmentVariableIsSet("PATH");
        const QByteArray oldPath = qgetenv("PATH");
        const auto restorePath = qScopeGuard([hadPath, oldPath]() {
            if (hadPath) {
                qputenv("PATH", oldPath);
            } else {
                qunsetenv("PATH");
            }
        });
        qputenv("PATH", pathDir.path().toUtf8());

        const auto resolveInAppDir = [&appDir]() {
            return PhosphorApps::findSettingsExecutable(appDir.path());
        };
        QCOMPARE(resolveInAppDir(), QString());

        int launches = 0;
        QString lastProgram;
        QStringList lastArgs;
        PhosphorApps apps(
            {},
            [&](const QString& program, const QStringList& args, const QProcessEnvironment&) {
                ++launches;
                lastProgram = program;
                lastArgs = args;
                return true;
            },
            {}, resolveInAppDir);
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("facet")));
        QVERIFY(!apps.openSettings());
        QCOMPARE(launches, 0);

        // Ignore a non-executable file on PATH and a directory named "facet" in appDir.
        const QString pathStub = QDir(pathDir.path()).filePath(QStringLiteral("facet"));
        QVERIFY(writeStubFile(pathStub, /*executable=*/false));
        QVERIFY(QDir(appDir.path()).mkdir(QStringLiteral("facet")));
        QCOMPARE(resolveInAppDir(), QString());

        // Fall back to an executable in applicationDir.
        QVERIFY(QDir(appDir.path()).rmdir(QStringLiteral("facet")));
        const QString appStub = QDir(appDir.path()).filePath(QStringLiteral("facet"));
        QVERIFY(writeStubFile(appStub, /*executable=*/true));
        QCOMPARE(resolveInAppDir(), appStub);

        // Once Facet appears on PATH, PATH wins and the existing PhosphorApps instance picks it up immediately.
        QVERIFY(writeStubFile(pathStub, /*executable=*/true));
        QCOMPARE(resolveInAppDir(), pathStub);
        QVERIFY(apps.openSettings());
        QCOMPARE(launches, 1);
        QCOMPARE(lastProgram, pathStub);
        QCOMPARE(lastArgs, (QStringList{QStringLiteral("--module"), QStringLiteral("phosphor")}));
    }

    void testBuildEditorArguments()
    {
        QCOMPARE(PhosphorApps::buildEditorArguments(EditorRequest{}), QStringList{});

        EditorRequest screenOnly;
        screenOnly.screenId = QStringLiteral("DP-1");
        QCOMPARE(PhosphorApps::buildEditorArguments(screenOnly),
                 (QStringList{QStringLiteral("--screen"), QStringLiteral("DP-1")}));

        EditorRequest layoutOnly;
        layoutOnly.layoutId = QStringLiteral("{11111111-1111-1111-1111-111111111111}");
        QCOMPARE(PhosphorApps::buildEditorArguments(layoutOnly),
                 (QStringList{QStringLiteral("--layout"), QStringLiteral("{11111111-1111-1111-1111-111111111111}")}));

        EditorRequest layoutAndScreen;
        layoutAndScreen.layoutId = QStringLiteral("{11111111-1111-1111-1111-111111111111}");
        layoutAndScreen.screenId = QStringLiteral("DP-1");
        QCOMPARE(PhosphorApps::buildEditorArguments(layoutAndScreen),
                 (QStringList{QStringLiteral("--layout"), QStringLiteral("{11111111-1111-1111-1111-111111111111}"),
                              QStringLiteral("--screen"), QStringLiteral("DP-1")}));

        EditorRequest scrollingTemplate;
        scrollingTemplate.scrollingTemplateId = QStringLiteral("{22222222-2222-2222-2222-222222222222}");
        scrollingTemplate.layoutId = QStringLiteral("{11111111-1111-1111-1111-111111111111}");
        scrollingTemplate.screenId = QStringLiteral("DP-1");
        QCOMPARE(PhosphorApps::buildEditorArguments(scrollingTemplate),
                 (QStringList{QStringLiteral("--scrolling-template"),
                              QStringLiteral("{22222222-2222-2222-2222-222222222222}")}));

        EditorRequest newTemplate;
        newTemplate.newScrollingTemplate = true;
        newTemplate.scrollingTemplateId = QStringLiteral("{22222222-2222-2222-2222-222222222222}");
        newTemplate.layoutId = QStringLiteral("{11111111-1111-1111-1111-111111111111}");
        newTemplate.screenId = QStringLiteral("DP-1");
        QCOMPARE(PhosphorApps::buildEditorArguments(newTemplate),
                 (QStringList{QStringLiteral("--new-scrolling-template")}));
    }

    void testOpenEditorDispatchesArgumentsAndPropagatesResult()
    {
        QString launchedProgram;
        QStringList launchedArgs;
        bool shouldSucceed = true;
        PhosphorApps apps(
            {},
            [&](const QString& program, const QStringList& args, const QProcessEnvironment&) {
                launchedProgram = program;
                launchedArgs = args;
                return shouldSucceed;
            },
            []() {
                return QStringLiteral("/usr/bin/mullion");
            });

        EditorRequest layoutReq;
        layoutReq.layoutId = QStringLiteral("{aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa}");
        layoutReq.screenId = QStringLiteral("HDMI-A-1");
        QVERIFY(apps.openEditor(layoutReq));
        QCOMPARE(launchedProgram, QStringLiteral("/usr/bin/mullion"));
        QCOMPARE(launchedArgs,
                 (QStringList{QStringLiteral("--layout"), QStringLiteral("{aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa}"),
                              QStringLiteral("--screen"), QStringLiteral("HDMI-A-1")}));

        EditorRequest tplReq;
        tplReq.scrollingTemplateId = QStringLiteral("{bbbbbbbb-bbbb-bbbb-bbbb-bbbbbbbbbbbb}");
        QVERIFY(apps.openEditor(tplReq));
        QCOMPARE(launchedArgs,
                 (QStringList{QStringLiteral("--scrolling-template"),
                              QStringLiteral("{bbbbbbbb-bbbb-bbbb-bbbb-bbbbbbbbbbbb}")}));

        EditorRequest newTplReq;
        newTplReq.newScrollingTemplate = true;
        QVERIFY(apps.openEditor(newTplReq));
        QCOMPARE(launchedArgs, (QStringList{QStringLiteral("--new-scrolling-template")}));

        shouldSucceed = false;
        QVERIFY(!apps.openEditor(layoutReq));
    }

    void testMissingBinaryAndDynamicDiscovery()
    {
        QTemporaryDir pathDir;
        QTemporaryDir appDir;
        QVERIFY(pathDir.isValid());
        QVERIFY(appDir.isValid());

        const bool hadPath = qEnvironmentVariableIsSet("PATH");
        const QByteArray oldPath = qgetenv("PATH");
        const auto restorePath = qScopeGuard([hadPath, oldPath]() {
            if (hadPath) {
                qputenv("PATH", oldPath);
            } else {
                qunsetenv("PATH");
            }
        });
        qputenv("PATH", pathDir.path().toUtf8());

        // Missing binary returns empty / false and never calls launcher.
        const auto resolveInAppDir = [&appDir]() {
            return PhosphorApps::findEditorExecutable(appDir.path());
        };
        QCOMPARE(resolveInAppDir(), QString());
        int launches = 0;
        QString lastProgram;
        PhosphorApps apps(
            {},
            [&](const QString& program, const QStringList&, const QProcessEnvironment&) {
                ++launches;
                lastProgram = program;
                return true;
            },
            resolveInAppDir);
        QVERIFY(!apps.openEditor(EditorRequest{}));
        QCOMPARE(launches, 0);

        // Ignore a non-executable file on PATH and a directory named "mullion" in appDir.
        const QString pathStub = QDir(pathDir.path()).filePath(QStringLiteral("mullion"));
        QVERIFY(writeStubFile(pathStub, /*executable=*/false));
        QVERIFY(QDir(appDir.path()).mkdir(QStringLiteral("mullion")));
        QCOMPARE(resolveInAppDir(), QString());

        // Fall back to an executable in applicationDir.
        QVERIFY(QDir(appDir.path()).rmdir(QStringLiteral("mullion")));
        const QString appStub = QDir(appDir.path()).filePath(QStringLiteral("mullion"));
        QVERIFY(writeStubFile(appStub, /*executable=*/true));
        QCOMPARE(resolveInAppDir(), appStub);

        // Once Mullion appears on PATH, PATH wins and the existing PhosphorApps instance picks it up immediately.
        QVERIFY(writeStubFile(pathStub, /*executable=*/true));
        QCOMPARE(resolveInAppDir(), pathStub);
        QVERIFY(apps.openEditor(EditorRequest{}));
        QCOMPARE(launches, 1);
        QCOMPARE(lastProgram, pathStub);
    }

    void testChildEnvironmentScrubsPhosphorQpa()
    {
        const bool hadQpa = qEnvironmentVariableIsSet("QT_QPA_PLATFORM");
        const QByteArray oldQpa = qgetenv("QT_QPA_PLATFORM");
        const auto restoreQpa = qScopeGuard([hadQpa, oldQpa]() {
            if (hadQpa) {
                qputenv("QT_QPA_PLATFORM", oldQpa);
            } else {
                qunsetenv("QT_QPA_PLATFORM");
            }
        });

        // Default environment scrubs QT_QPA_PLATFORM=phosphor.
        qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
        QProcessEnvironment capturedEnv;
        PhosphorApps defaultApps(
            {},
            [&](const QString&, const QStringList&, const QProcessEnvironment& env) {
                capturedEnv = env;
                return true;
            },
            []() {
                return QStringLiteral("/usr/bin/mullion");
            });
        QVERIFY(defaultApps.openEditor(EditorRequest{}));
        QVERIFY(!capturedEnv.contains(QStringLiteral("QT_QPA_PLATFORM")));

        // Keep a non-phosphor QT_QPA_PLATFORM value.
        qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("wayland"));
        QVERIFY(defaultApps.openEditor(EditorRequest{}));
        QCOMPARE(capturedEnv.value(QStringLiteral("QT_QPA_PLATFORM")), QStringLiteral("wayland"));

        // SessionManager::childProcessEnvironment() scrubs QT_QPA_PLATFORM=phosphor and exports session sockets.
        qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
        SessionManagerOptions sessionOpts;
        sessionOpts.waylandDisplay = QStringLiteral("wayland-phosphor-test");
        sessionOpts.ipcSocketPath = QStringLiteral("/tmp/phosphor-test.sock");
        sessionOpts.placementSocketPath = QStringLiteral("/tmp/phosphor-placement-test.sock");
        sessionOpts.currentDesktop = QStringLiteral("Phosphor");
        SessionManager sessionManager(/*compositor=*/nullptr, std::move(sessionOpts));

        PhosphorApps sessionApps(
            [&sessionManager]() {
                return sessionManager.childProcessEnvironment();
            },
            [&](const QString&, const QStringList&, const QProcessEnvironment& env) {
                capturedEnv = env;
                return true;
            },
            []() {
                return QStringLiteral("/usr/bin/mullion");
            });
        QVERIFY(sessionApps.openEditor(EditorRequest{}));
        QVERIFY(!capturedEnv.contains(QStringLiteral("QT_QPA_PLATFORM")));
        QCOMPARE(capturedEnv.value(QStringLiteral("WAYLAND_DISPLAY")), QStringLiteral("wayland-phosphor-test"));
        QCOMPARE(capturedEnv.value(QStringLiteral("PHOSPHOR_SOCKET")), QStringLiteral("/tmp/phosphor-test.sock"));
        QCOMPARE(capturedEnv.value(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET")),
                 QStringLiteral("/tmp/phosphor-placement-test.sock"));
        QCOMPARE(capturedEnv.value(QStringLiteral("XDG_CURRENT_DESKTOP")), QStringLiteral("Phosphor"));
        QCOMPARE(capturedEnv.value(QStringLiteral("XDG_SESSION_TYPE")), QStringLiteral("wayland"));
    }
};

QTEST_GUILESS_MAIN(TestPhosphorApps)
#include "test_phosphor_apps.moc"
