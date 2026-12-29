// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ProcessLimits.h"

#include <backend/HeadlessBackend.h>
#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <core/Input.h>
#include <ipc/AccessibilityIpcTarget.h>
#include <ipc/InputIpcTarget.h>
#include <ipc/IpcFunctionTables.h>
#include <ipc/OutputsIpcTarget.h>
#include <ipc/SessionIpcTarget.h>
#include <session/KioskSession.h>
#include <session/SessionManager.h>

#include <PhosphorIpc/IpcRouter.h>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QTest>
#include <QVariantList>
#include <QVariantMap>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <memory>
#include <sys/prctl.h>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace Phosphor;

namespace {

[[nodiscard]] QProcessEnvironment makeIsolatedProcessEnv(const QString& runtimeDir, const QString& homeDir)
{
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("XDG_RUNTIME_DIR"), runtimeDir);
    env.insert(QStringLiteral("HOME"), homeDir);
    env.insert(QStringLiteral("XDG_CONFIG_HOME"), homeDir + QStringLiteral("/.config"));
    env.insert(QStringLiteral("XDG_CACHE_HOME"), homeDir + QStringLiteral("/.cache"));
    env.insert(QStringLiteral("XDG_DATA_HOME"), homeDir + QStringLiteral("/.local/share"));
    env.insert(QStringLiteral("XDG_STATE_HOME"), homeDir + QStringLiteral("/.local/state"));
    env.insert(QStringLiteral("QT_FORCE_STDERR_LOGGING"), QStringLiteral("1"));
    env.insert(QStringLiteral("PHOSPHOR_DISABLE_SHADER_DISK_CACHE"), QStringLiteral("1"));
    for (const char* name : {"WAYLAND_DISPLAY", "DISPLAY", "XAUTHORITY", "PHOSPHOR_SOCKET", "PHOSPHOR_PLACEMENT_SOCKET",
                             "PHOSPHOR_VULKAN_VALIDATION", "QT_QPA_PLATFORM", "QT_QPA_PLATFORMTHEME", "QSG_RHI_BACKEND",
                             "XDG_SESSION_ID", "DBUS_SESSION_BUS_ADDRESS", "GREETD_SOCK"}) {
        env.remove(QString::fromLatin1(name));
    }
    return env;
}

[[nodiscard]] QString readTextFile(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    return QString::fromUtf8(file.readAll());
}

[[nodiscard]] bool writeTextFile(const QString& path, const QByteArray& content)
{
    const QFileInfo fi(path);
    if (!QDir().mkpath(fi.absolutePath())) {
        return false;
    }
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(content) == content.size();
}

void cleanupProcess(QProcess& proc)
{
    if (proc.state() == QProcess::NotRunning) {
        return;
    }
    proc.terminate();
    if (!proc.waitForFinished(ProcessLimits::kAnswerMs)) {
        proc.kill();
        (void)proc.waitForFinished(2000);
    }
}

} // namespace

class TestKioskMode : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testCliValidation();
    void testChildEnvironmentScrubbing();
    void testKioskSessionLifecycle();
    void testConfigManagerKioskDefaults();
    void testKioskIpcAllowlist();
    void testInputStatusLayouts();
    void testHeadlessKioskEndToEnd();
    void testHeadlessKioskShutdownTerminatesChild();
};

void TestKioskMode::testCliValidation()
{
    // Normal mode without positional args succeeds with no kiosk command.
    {
        const auto res = parseKioskCommand(false, false, {});
        QVERIFY(res.has_value());
        QVERIFY(!res->has_value());
    }

    // Normal mode rejects unexpected positional arguments.
    {
        const auto res = parseKioskCommand(false, false, {QStringLiteral("lanthorn")});
        QVERIFY(!res.has_value());
        QVERIFY(res.error().contains(QStringLiteral("--kiosk")));
    }

    // --kiosk without command is refused.
    {
        const auto res = parseKioskCommand(true, false, {});
        QVERIFY(!res.has_value());
        QVERIFY(res.error().contains(QStringLiteral("command")));
    }

    // --kiosk with empty command string is refused.
    {
        const auto res = parseKioskCommand(true, false, {QString()});
        QVERIFY(!res.has_value());
    }

    // --kiosk combined with --session is refused.
    {
        const auto res = parseKioskCommand(true, true, {QStringLiteral("lanthorn")});
        QVERIFY(!res.has_value());
        QVERIFY(res.error().contains(QStringLiteral("--session")));
    }

    // --kiosk with command and arguments parses cleanly.
    {
        const auto res = parseKioskCommand(
            true, false, {QStringLiteral("lanthorn"), QStringLiteral("--theme"), QStringLiteral("dark")});
        QVERIFY(res.has_value());
        QVERIFY(res->has_value());
        QCOMPARE((*res)->program, QStringLiteral("lanthorn"));
        QCOMPARE((*res)->arguments, (QStringList{QStringLiteral("--theme"), QStringLiteral("dark")}));
    }

    // Verify real binary rejects invalid kiosk CLI combinations with non-zero exit code.
    QTemporaryDir runtime(QStringLiteral("/tmp/phosphor-kiosk-cli-XXXXXX"));
    QTemporaryDir home;
    QVERIFY(runtime.isValid());
    QVERIFY(home.isValid());
    const QProcessEnvironment env = makeIsolatedProcessEnv(runtime.path(), home.path());

    const auto runBinary = [&](const QStringList& args) -> std::pair<int, QString> {
        QProcess proc;
        proc.setProcessEnvironment(env);
        proc.start(QStringLiteral(PHOSPHOR_BINARY_PATH), args);
        if (!proc.waitForStarted(ProcessLimits::kAnswerMs) || !proc.waitForFinished(ProcessLimits::kAnswerMs)) {
            proc.kill();
            (void)proc.waitForFinished(2000);
            return {-1, {}};
        }
        if (proc.exitStatus() != QProcess::NormalExit) {
            return {-1, QString::fromUtf8(proc.readAllStandardError())};
        }
        return {proc.exitCode(), QString::fromUtf8(proc.readAllStandardError())};
    };

    {
        const auto [code, err] = runBinary({QStringLiteral("--kiosk")});
        QCOMPARE(code, 2);
        QVERIFY2(err.contains(QStringLiteral("--kiosk")), qPrintable(err));
    }
    {
        const auto [code, err] = runBinary({QStringLiteral("--kiosk"), QStringLiteral("--")});
        QCOMPARE(code, 2);
        QVERIFY2(err.contains(QStringLiteral("command")), qPrintable(err));
    }
    {
        const auto [code, err] = runBinary({QStringLiteral("--kiosk"), QStringLiteral("--session"),
                                            QStringLiteral("--"), QStringLiteral("/bin/true")});
        QCOMPARE(code, 2);
        QVERIFY2(err.contains(QStringLiteral("--session")), qPrintable(err));
    }
    {
        const auto [code, err] = runBinary({QStringLiteral("--kiosk"), QStringLiteral("--"), QString()});
        QCOMPARE(code, 2);
        QVERIFY2(err.contains(QStringLiteral("command")), qPrintable(err));
    }
}

void TestKioskMode::testChildEnvironmentScrubbing()
{
    QProcessEnvironment base;
    base.insert(QStringLiteral("PATH"), QStringLiteral("/usr/bin:/bin"));
    base.insert(QStringLiteral("GREETD_SOCK"), QStringLiteral("/run/greetd-1234.sock"));
    base.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("phosphor"));
    base.insert(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET"), QStringLiteral("/run/user/1000/phosphor-placement.sock"));
    base.insert(QStringLiteral("PHOSPHOR_SOCKET"), QStringLiteral("/run/user/1000/old-phosphor.sock"));
    base.insert(QStringLiteral("DISPLAY"), QStringLiteral(":0"));
    base.insert(QStringLiteral("XAUTHORITY"), QStringLiteral("/home/user/.Xauthority"));
    base.insert(QStringLiteral("CUSTOM_KIOSK_FLAG"), QStringLiteral("present"));

    const QProcessEnvironment env =
        buildKioskChildEnvironment(base, QStringLiteral("wayland-kiosk-0"), QStringLiteral("/tmp/kiosk.sock"));

    QCOMPARE(env.value(QStringLiteral("WAYLAND_DISPLAY")), QStringLiteral("wayland-kiosk-0"));
    QCOMPARE(env.value(QStringLiteral("PHOSPHOR_SOCKET")), QStringLiteral("/tmp/kiosk.sock"));
    QCOMPARE(env.value(QStringLiteral("GREETD_SOCK")), QStringLiteral("/run/greetd-1234.sock"));
    QCOMPARE(env.value(QStringLiteral("CUSTOM_KIOSK_FLAG")), QStringLiteral("present"));
    QCOMPARE(env.value(QStringLiteral("XDG_SESSION_TYPE")), QStringLiteral("wayland"));
    QVERIFY(!env.contains(QStringLiteral("QT_QPA_PLATFORM")));
    QVERIFY(!env.contains(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET")));
    QVERIFY(!env.contains(QStringLiteral("DISPLAY")));
    QVERIFY(!env.contains(QStringLiteral("XAUTHORITY")));

    // Non-"phosphor" QT_QPA_PLATFORM values are preserved, and empty WAYLAND_DISPLAY/PHOSPHOR_SOCKET scrub inherited
    // values.
    QProcessEnvironment base2 = base;
    base2.insert(QStringLiteral("WAYLAND_DISPLAY"), QStringLiteral("wayland-parent"));
    base2.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("wayland"));
    const QProcessEnvironment env2 = buildKioskChildEnvironment(base2, QString(), QString());
    QCOMPARE(env2.value(QStringLiteral("QT_QPA_PLATFORM")), QStringLiteral("wayland"));
    QVERIFY(!env2.contains(QStringLiteral("WAYLAND_DISPLAY")));
    QVERIFY(!env2.contains(QStringLiteral("PHOSPHOR_SOCKET")));
}

void TestKioskMode::testKioskSessionLifecycle()
{
    const QProcessEnvironment env = QProcessEnvironment::systemEnvironment();

    // Clean exit with exit code 0.
    {
        KioskSession session({QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exit 0")}}, env);
        QSignalSpy exitedSpy(&session, &KioskSession::exited);
        QVERIFY(session.start());
        QVERIFY(QTest::qWaitFor(
            [&exitedSpy]() {
                return exitedSpy.count() == 1;
            },
            5000));
        QCOMPARE(exitedSpy.first().first().toInt(), 0);
        QVERIFY(session.hasExited());
        QCOMPARE(session.exitCode(), 0);
    }

    // Clean exit with non-zero exit code propagated verbatim.
    {
        KioskSession session({QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exit 42")}}, env);
        QSignalSpy exitedSpy(&session, &KioskSession::exited);
        QVERIFY(session.start());
        QVERIFY(QTest::qWaitFor(
            [&exitedSpy]() {
                return exitedSpy.count() == 1;
            },
            5000));
        QCOMPARE(exitedSpy.first().first().toInt(), 42);
        QCOMPARE(session.exitCode(), 42);
    }

    // Crash exit propagates non-zero exit code.
    {
        KioskSession session({QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("kill -9 $$")}}, env);
        QSignalSpy exitedSpy(&session, &KioskSession::exited);
        QVERIFY(session.start());
        QVERIFY(QTest::qWaitFor(
            [&exitedSpy]() {
                return exitedSpy.count() == 1;
            },
            5000));
        QVERIFY(exitedSpy.first().first().toInt() != 0);
        QCOMPARE(session.exitCode(), exitedSpy.first().first().toInt());
    }

    // Spawn failure emits exited with non-zero code (127).
    {
        KioskSession session({QStringLiteral("/nonexistent/phosphor-kiosk-missing-bin"), {}}, env);
        QSignalSpy exitedSpy(&session, &KioskSession::exited);
        (void)session.start();
        QVERIFY(QTest::qWaitFor(
            [&exitedSpy]() {
                return exitedSpy.count() == 1;
            },
            5000));
        QCOMPARE(exitedSpy.first().first().toInt(), KioskSession::kFailedToStartExitCode);
        QCOMPARE(session.exitCode(), KioskSession::kFailedToStartExitCode);
    }

    // stop() terminates a running child cleanly via SIGTERM.
    {
        KioskSession session({QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exec sleep 30")}}, env,
                             1000);
        QSignalSpy startedSpy(&session, &KioskSession::started);
        QVERIFY(session.start());
        QVERIFY(QTest::qWaitFor(
            [&startedSpy]() {
                return startedSpy.count() == 1;
            },
            5000));
        const qint64 pid = session.processId();
        QVERIFY(pid > 0);
        session.stop();
        QVERIFY(!session.isRunning());
        QVERIFY(::kill(static_cast<pid_t>(pid), 0) == -1 && errno == ESRCH);
    }

    // stop() falls back to SIGKILL when the child ignores SIGTERM.
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString readyFile = dir.filePath(QStringLiteral("ready"));
        const QString script = QStringLiteral("trap '' TERM; touch '%1'; while true; do sleep 1; done").arg(readyFile);
        KioskSession session({QStringLiteral("/bin/sh"), {QStringLiteral("-c"), script}}, env, 250);
        QVERIFY(session.start());
        QVERIFY(QTest::qWaitFor(
            [&readyFile]() {
                return QFileInfo::exists(readyFile);
            },
            5000));
        const qint64 pid = session.processId();
        QVERIFY(pid > 0);
        session.stop();
        QVERIFY(!session.isRunning());
        QVERIFY(::kill(static_cast<pid_t>(pid), 0) == -1 && errno == ESRCH);
    }

    // Calling stop() before start() prevents start() from spawning a process.
    {
        KioskSession session({QStringLiteral("/bin/sh"), {QStringLiteral("-c"), QStringLiteral("exit 0")}}, env);
        session.stop();
        QVERIFY(!session.start());
        QVERIFY(!session.isRunning());
    }
}

void TestKioskMode::testConfigManagerKioskDefaults()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString cfgPath = dir.filePath(QStringLiteral("config.json"));
    const QByteArray cfgJson = R"({
        "input": { "xkbLayout": "de" },
        "useDefaultBinds": true
    })";
    QVERIFY(writeTextFile(cfgPath, cfgJson));

    // With skipFileLoad + defaultBindsDisabled + defaultGesturesDisabled, config.json is ignored and defaults stay off.
    {
        PhosphorConfigManager mgr(cfgPath);
        mgr.setSkipFileLoad(true);
        mgr.setDefaultBindsDisabled(true);
        mgr.setDefaultGesturesDisabled(true);
        mgr.setIdleTimersOffByDefault(true);
        QVERIFY(mgr.reload());
        QVERIFY(mgr.usingDefaults());
        QCOMPARE(mgr.data().keyboard.layout, std::string("us"));
        QVERIFY(!mgr.data().useDefaultBinds);
        QVERIFY(mgr.data().binds.empty());
        QCOMPARE(mgr.data().gestures.swipe3Horizontal, SwipeGestureAction::None);
        QCOMPARE(mgr.data().gestures.swipe3Vertical, SwipeGestureAction::None);
        QCOMPARE(mgr.data().gestures.swipe4Horizontal, SwipeGestureAction::None);
        QCOMPARE(mgr.data().gestures.swipe4Vertical, SwipeGestureAction::None);
        QVERIFY(!mgr.data().gestures.dndEdgeWorkspaceSwitch);
        QCOMPARE(mgr.data().idleLockTimeoutSec, 0);
        QCOMPARE(mgr.data().idleDpmsTimeoutSec, 0);
    }

    // With explicit config (skipFileLoad=false) + defaultBindsDisabled + defaultGesturesDisabled, config values apply
    // while default binds and default gestures stay off.
    {
        PhosphorConfigManager mgr(cfgPath);
        mgr.setDefaultBindsDisabled(true);
        mgr.setDefaultGesturesDisabled(true);
        mgr.setIdleTimersOffByDefault(true);
        QVERIFY(mgr.reload());
        QVERIFY(!mgr.usingDefaults());
        QCOMPARE(mgr.data().keyboard.layout, std::string("de"));
        QVERIFY(!mgr.data().useDefaultBinds);
        QVERIFY(mgr.data().binds.empty());
        QCOMPARE(mgr.data().gestures.swipe3Horizontal, SwipeGestureAction::None);
        QCOMPARE(mgr.data().gestures.swipe3Vertical, SwipeGestureAction::None);
        QCOMPARE(mgr.data().gestures.swipe4Horizontal, SwipeGestureAction::None);
        QCOMPARE(mgr.data().gestures.swipe4Vertical, SwipeGestureAction::None);
        QVERIFY(!mgr.data().gestures.dndEdgeWorkspaceSwitch);
    }

    // SessionManager with enableLocking=false clears lockCommand and makes setLockCommand/requestLock no-ops.
    {
        SessionManagerOptions opts;
        opts.enableLocking = false;
        SessionManager sessionMgr(nullptr, std::move(opts));
        QVERIFY(sessionMgr.lockCommand().isEmpty());
        sessionMgr.setLockCommand({QStringLiteral("/bin/true")});
        QVERIFY(sessionMgr.lockCommand().isEmpty());
        QVERIFY(!sessionMgr.requestLock());
    }
}

void TestKioskMode::testKioskIpcAllowlist()
{
    // Target allowlist without --test-mode.
    QVERIFY(isKioskAllowedTarget(u"input", false));
    QVERIFY(isKioskAllowedTarget(u"accessibility", false));
    QVERIFY(isKioskAllowedTarget(u"outputs", false));
    QVERIFY(isKioskAllowedTarget(u"session", false));
    QVERIFY(!isKioskAllowedTarget(u"test", false));
    for (const QString& forbidden : {QStringLiteral("binds"), QStringLiteral("config"), QStringLiteral("effects"),
                                     QStringLiteral("plugins"), QStringLiteral("shortcuts"), QStringLiteral("windows"),
                                     QStringLiteral("workspaces"), QStringLiteral("placement")}) {
        QVERIFY2(!isKioskAllowedTarget(forbidden, false), qPrintable(forbidden));
        QVERIFY2(!isKioskAllowedTarget(forbidden, true), qPrintable(forbidden));
    }
    // Target allowlist with --test-mode allows "test".
    QVERIFY(isKioskAllowedTarget(u"test", true));

    // Exhaustive verb allowlist checks (fail-closed for unknown/restricted verbs).
    for (const QString& fn : {QStringLiteral("devices"), QStringLiteral("cursorThemes"), QStringLiteral("status"),
                              QStringLiteral("setLayoutGroup")}) {
        QVERIFY2(isKioskAllowedFunction(u"input", fn, false), qPrintable(fn));
    }
    QVERIFY(!isKioskAllowedFunction(u"input", u"unknownFutureVerb", false));

    for (const QString& fn :
         {QStringLiteral("status"), QStringLiteral("setZoom"), QStringLiteral("zoomIn"), QStringLiteral("zoomOut"),
          QStringLiteral("resetZoom"), QStringLiteral("setZoomStep"), QStringLiteral("setZoomTracking"),
          QStringLiteral("setZoomCenter"), QStringLiteral("setFollowPointer"), QStringLiteral("setInvertColors"),
          QStringLiteral("setGrayscale"), QStringLiteral("setReducedMotion")}) {
        QVERIFY2(isKioskAllowedFunction(u"accessibility", fn, false), qPrintable(fn));
    }
    QVERIFY(!isKioskAllowedFunction(u"accessibility", u"unknownFutureVerb", false));

    QVERIFY(isKioskAllowedFunction(u"outputs", u"list", false));
    for (const QString& fn :
         {QStringLiteral("setMode"), QStringLiteral("setScale"), QStringLiteral("setTransform"),
          QStringLiteral("setPosition"), QStringLiteral("setEnabled"), QStringLiteral("setHdr"),
          QStringLiteral("setSdrBrightness"), QStringLiteral("setPrimary"), QStringLiteral("setMirror"),
          QStringLiteral("setVrr"), QStringLiteral("setDirectScanout"), QStringLiteral("setVfr"),
          QStringLiteral("setColorManagement"), QStringLiteral("addCustomMode"), QStringLiteral("removeCustomMode"),
          QStringLiteral("setPower"), QStringLiteral("configure"), QStringLiteral("confirm"),
          QStringLiteral("layers")}) {
        QVERIFY2(!isKioskAllowedFunction(u"outputs", fn, false), qPrintable(fn));
        QVERIFY2(!isKioskAllowedFunction(u"outputs", fn, true), qPrintable(fn));
    }

    for (const QString& fn :
         {QStringLiteral("status"), QStringLiteral("quit"), QStringLiteral("inhibitIdle"),
          QStringLiteral("releaseIdle"), QStringLiteral("inhibitors"), QStringLiteral("captures")}) {
        QVERIFY2(isKioskAllowedFunction(u"session", fn, false), qPrintable(fn));
    }
    for (const QString& fn :
         {QStringLiteral("lock"), QStringLiteral("saveProjectSession"), QStringLiteral("restoreProjectSession"),
          QStringLiteral("listProjectSessions"), QStringLiteral("deleteProjectSession")}) {
        QVERIFY2(!isKioskAllowedFunction(u"session", fn, false), qPrintable(fn));
        QVERIFY2(!isKioskAllowedFunction(u"session", fn, true), qPrintable(fn));
    }

    for (const QString& fn : {QStringLiteral("capture"), QStringLiteral("dump"), QStringLiteral("setDebugMode"),
                              QStringLiteral("renderNow"), QStringLiteral("recordStart"), QStringLiteral("recordStop"),
                              QStringLiteral("touchDown"), QStringLiteral("touchMotion"), QStringLiteral("touchUp"),
                              QStringLiteral("touchFrame"), QStringLiteral("touchCancel")}) {
        QVERIFY2(!isKioskAllowedFunction(u"test", fn, false), qPrintable(fn));
        QVERIFY2(isKioskAllowedFunction(u"test", fn, true), qPrintable(fn));
    }
    QVERIFY(!isKioskAllowedFunction(u"test", u"unknownFutureVerb", true));

    // Verify router enforcement with kioskSessionCheck.
    QTemporaryDir runtime(QStringLiteral("/tmp/phosphor-kiosk-ipc-XXXXXX"));
    QVERIFY(runtime.isValid());
    const QByteArray oldRuntime = qgetenv("XDG_RUNTIME_DIR");
    qputenv("XDG_RUNTIME_DIR", runtime.path().toUtf8());
    const auto restoreRuntime = qScopeGuard([&oldRuntime]() {
        if (oldRuntime.isEmpty()) {
            qunsetenv("XDG_RUNTIME_DIR");
        } else {
            qputenv("XDG_RUNTIME_DIR", oldRuntime);
        }
    });

    Compositor comp;
    std::vector<OutputSpec> specs;
    specs.push_back(OutputSpec{.width = 320, .height = 240, .refreshMilliHz = 60000, .x = 0, .y = 0, .scale = 1.0});
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), {}));

    SessionManagerOptions sessionOpts;
    SessionManager sessionMgr(&comp, std::move(sessionOpts));
    PhosphorIpc::IpcRouter router;
    OutputsIpcTarget outputsTarget(&comp, nullptr, &router);
    SessionIpcTarget sessionTarget(&comp, &sessionMgr, &router);
    AccessibilityIpcTarget a11yTarget(&comp, &router);
    InputIpcTarget inputTarget(&comp, &router);

    QVERIFY(router.registerTarget(QStringLiteral("outputs"), &outputsTarget));
    QVERIFY(router.registerTarget(QStringLiteral("session"), &sessionTarget));
    QVERIFY(router.registerTarget(QStringLiteral("accessibility"), &a11yTarget));
    QVERIFY(router.registerTarget(QStringLiteral("input"), &inputTarget));
    setIpcFunctionTables(router);
    router.setAccessCheck(kioskSessionCheck(comp, /*testMode=*/false));

    using Outcome = PhosphorIpc::IpcRouter::InvokeOutcome;
    Outcome outcome = Outcome::Ok;

    // Allowed verbs succeed.
    (void)router.invoke(QStringLiteral("outputs"), QStringLiteral("list"), {}, &outcome);
    QCOMPARE(outcome, Outcome::Ok);
    (void)router.invoke(QStringLiteral("session"), QStringLiteral("status"), {}, &outcome);
    QCOMPARE(outcome, Outcome::Ok);
    (void)router.invoke(QStringLiteral("input"), QStringLiteral("status"), {}, &outcome);
    QCOMPARE(outcome, Outcome::Ok);
    (void)router.invoke(QStringLiteral("accessibility"), QStringLiteral("status"), {}, &outcome);
    QCOMPARE(outcome, Outcome::Ok);

    // Restricted verbs on registered targets are denied.
    (void)router.invoke(QStringLiteral("outputs"), QStringLiteral("setEnabled"), {QStringLiteral("HEADLESS-1"), false},
                        &outcome);
    QCOMPARE(outcome, Outcome::Denied);
    (void)router.invoke(QStringLiteral("session"), QStringLiteral("lock"), {}, &outcome);
    QCOMPARE(outcome, Outcome::Denied);
    (void)router.invoke(QStringLiteral("session"), QStringLiteral("saveProjectSession"), {QStringLiteral("work")},
                        &outcome);
    QCOMPARE(outcome, Outcome::Denied);

    // Unregistered user targets return NoSuchTarget.
    (void)router.invoke(QStringLiteral("binds"), QStringLiteral("list"), {}, &outcome);
    QCOMPARE(outcome, Outcome::NoSuchTarget);
    (void)router.invoke(QStringLiteral("windows"), QStringLiteral("list"), {}, &outcome);
    QCOMPARE(outcome, Outcome::NoSuchTarget);

    router.unregisterTarget(QStringLiteral("input"), &inputTarget);
    router.unregisterTarget(QStringLiteral("accessibility"), &a11yTarget);
    router.unregisterTarget(QStringLiteral("session"), &sessionTarget);
    router.unregisterTarget(QStringLiteral("outputs"), &outputsTarget);
    comp.shutdown();
}

void TestKioskMode::testInputStatusLayouts()
{
    QTemporaryDir runtime(QStringLiteral("/tmp/phosphor-kiosk-in-XXXXXX"));
    QVERIFY(runtime.isValid());
    const QByteArray oldRuntime = qgetenv("XDG_RUNTIME_DIR");
    qputenv("XDG_RUNTIME_DIR", runtime.path().toUtf8());
    const auto restoreRuntime = qScopeGuard([&oldRuntime]() {
        if (oldRuntime.isEmpty()) {
            qunsetenv("XDG_RUNTIME_DIR");
        } else {
            qputenv("XDG_RUNTIME_DIR", oldRuntime);
        }
    });

    Compositor comp;
    std::vector<OutputSpec> specs;
    specs.push_back(OutputSpec{.width = 320, .height = 240, .refreshMilliHz = 60000, .x = 0, .y = 0, .scale = 1.0});
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), {}));

    KeyboardConfig kb;
    kb.layout = "us,de";
    QVERIFY(comp.setKeyboardConfig(kb));
    QCOMPARE(comp.input().keymap().layoutCount(), 2u);

    PhosphorIpc::IpcRouter router;
    InputIpcTarget inputTarget(&comp, &router);
    QVERIFY(router.registerTarget(QStringLiteral("input"), &inputTarget));

    PhosphorIpc::IpcRouter::InvokeOutcome outcome = PhosphorIpc::IpcRouter::InvokeOutcome::Ok;
    const QVariantMap status0 = router.invoke(QStringLiteral("input"), QStringLiteral("status"), {}, &outcome).toMap();
    QCOMPARE(outcome, PhosphorIpc::IpcRouter::InvokeOutcome::Ok);
    QCOMPARE(status0.value(QStringLiteral("layoutIndex")).toInt(), 0);
    QCOMPARE(status0.value(QStringLiteral("layoutCount")).toInt(), 2);

    const QStringList layouts = status0.value(QStringLiteral("layouts")).toStringList();
    QCOMPARE(layouts.size(), 2);
    QCOMPARE(layouts.at(0), QString::fromStdString(comp.input().keymap().layoutName(0)));
    QCOMPARE(layouts.at(1), QString::fromStdString(comp.input().keymap().layoutName(1)));
    QCOMPARE(status0.value(QStringLiteral("layoutName")).toString(), layouts.at(0));

    // Switch layout group to 1 and confirm layoutIndex/layoutName update while layouts keeps full list.
    const QVariant setOk = router.invoke(QStringLiteral("input"), QStringLiteral("setLayoutGroup"), {1}, &outcome);
    QCOMPARE(outcome, PhosphorIpc::IpcRouter::InvokeOutcome::Ok);
    QVERIFY(setOk.toBool());

    const QVariantMap status1 = router.invoke(QStringLiteral("input"), QStringLiteral("status"), {}, &outcome).toMap();
    QCOMPARE(outcome, PhosphorIpc::IpcRouter::InvokeOutcome::Ok);
    QCOMPARE(status1.value(QStringLiteral("layoutIndex")).toInt(), 1);
    QCOMPARE(status1.value(QStringLiteral("layoutCount")).toInt(), 2);
    QCOMPARE(status1.value(QStringLiteral("layoutName")).toString(), layouts.at(1));
    QCOMPARE(status1.value(QStringLiteral("layouts")).toStringList(), layouts);

    router.unregisterTarget(QStringLiteral("input"), &inputTarget);
    comp.shutdown();
}

void TestKioskMode::testHeadlessKioskEndToEnd()
{
    QTemporaryDir runtime(QStringLiteral("/tmp/phosphor-kiosk-e2e-XXXXXX"));
    QTemporaryDir home;
    QVERIFY(runtime.isValid());
    QVERIFY(home.isValid());

    // Place a decoy user config.json under XDG_CONFIG_HOME; kiosk mode without --config must ignore it.
    const QString decoyConfigPath = home.path() + QStringLiteral("/.config/phosphor/config.json");
    QVERIFY(writeTextFile(decoyConfigPath, R"({ "input": { "xkbLayout": "fr" } })"));

    const QString reportDir = home.path() + QStringLiteral("/report");
    QVERIFY(QDir().mkpath(reportDir));

    const QString script =
        QStringLiteral(R"(
set -u
OUT='%1'
CTL='%2'
LIMIT='%3'
printf '%s\n' "${WAYLAND_DISPLAY:-}" > "$OUT/wayland_display"
printf '%s\n' "${PHOSPHOR_SOCKET:-}" > "$OUT/phosphor_socket"
printf '%s\n' "${GREETD_SOCK:-}" > "$OUT/greetd_sock"
printf '%s\n' "${QT_QPA_PLATFORM:-__UNSET__}" > "$OUT/qt_qpa"
printf '%s\n' "${PHOSPHOR_PLACEMENT_SOCKET:-__UNSET__}" > "$OUT/placement_sock"
printf '%s\n' "${DISPLAY:-__UNSET__}" > "$OUT/display"
printf '%s\n' "${XAUTHORITY:-__UNSET__}" > "$OUT/xauthority"
# The list subcommand has a fixed limit of 2 seconds.
TRIES=0
until "$CTL" list > "$OUT/targets.txt" 2> "$OUT/targets.err" || [ "$TRIES" -ge 30 ]; do TRIES=$((TRIES + 1)); done
"$CTL" call input.status --timeout "$LIMIT" > "$OUT/input_status0.json" 2> "$OUT/input_status0.err"
"$CTL" call input.setLayoutGroup --timeout "$LIMIT" --arg group=1 > "$OUT/set_layout.json" 2> "$OUT/set_layout.err"
"$CTL" call input.status --timeout "$LIMIT" > "$OUT/input_status1.json" 2> "$OUT/input_status1.err"
"$CTL" call outputs.list --timeout "$LIMIT" > "$OUT/outputs.json" 2> "$OUT/outputs.err"
"$CTL" call session.status --timeout "$LIMIT" > "$OUT/session.json" 2> "$OUT/session.err"
"$CTL" call binds.list --timeout "$LIMIT" > "$OUT/binds.out" 2> "$OUT/binds.err"; printf '%s' "$?" > "$OUT/binds.rc"
"$CTL" call session.lock --timeout "$LIMIT" > "$OUT/lock.out" 2> "$OUT/lock.err"; printf '%s' "$?" > "$OUT/lock.rc"
"$CTL" call outputs.setEnabled --timeout "$LIMIT" --arg output=HEADLESS-1 --arg enabled=false > "$OUT/out_set.out" 2> "$OUT/out_set.err"; printf '%s' "$?" > "$OUT/out_set.rc"
exit 37
)")
            .arg(reportDir, QStringLiteral(PHOSPHORCTL_BINARY_PATH), QString::number(ProcessLimits::kAnswerMs / 1000));

    QProcessEnvironment env = makeIsolatedProcessEnv(runtime.path(), home.path());
    env.insert(QStringLiteral("GREETD_SOCK"), QStringLiteral("/tmp/test-greetd.sock"));
    env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("phosphor"));
    env.insert(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET"), QStringLiteral("/tmp/stale-placement.sock"));
    env.insert(QStringLiteral("DISPLAY"), QStringLiteral(":42"));
    env.insert(QStringLiteral("XAUTHORITY"), QStringLiteral("/tmp/stale-xauth"));

    QProcess proc;
    const auto stopProc = qScopeGuard([&proc]() {
        cleanupProcess(proc);
    });
    proc.setProcessEnvironment(env);
    proc.setChildProcessModifier([]() {
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);
    });
    proc.start(QStringLiteral(PHOSPHOR_BINARY_PATH),
               {QStringLiteral("--backend=headless"), QStringLiteral("--kiosk"), QStringLiteral("--test-mode"),
                QStringLiteral("--output"), QStringLiteral("320x240"), QStringLiteral("--xkb-layout"),
                QStringLiteral("us,de"), QStringLiteral("--"), QStringLiteral("/bin/sh"), QStringLiteral("-c"),
                script});
    QVERIFY(proc.waitForStarted(ProcessLimits::kAnswerMs));
    QVERIFY2(proc.waitForFinished(ProcessLimits::kScriptMs),
             qPrintable(QString::fromUtf8(proc.readAllStandardError())));
    QCOMPARE(proc.exitStatus(), QProcess::NormalExit);
    QCOMPARE(proc.exitCode(), 37);

    // Environment checks.
    const QString waylandDisplay = readTextFile(reportDir + QStringLiteral("/wayland_display")).trimmed();
    const QString phosphorSocket = readTextFile(reportDir + QStringLiteral("/phosphor_socket")).trimmed();
    QVERIFY(!waylandDisplay.isEmpty());
    QVERIFY(!phosphorSocket.isEmpty());
    QCOMPARE(readTextFile(reportDir + QStringLiteral("/greetd_sock")).trimmed(),
             QStringLiteral("/tmp/test-greetd.sock"));
    QCOMPARE(readTextFile(reportDir + QStringLiteral("/qt_qpa")).trimmed(), QStringLiteral("__UNSET__"));
    QCOMPARE(readTextFile(reportDir + QStringLiteral("/placement_sock")).trimmed(), QStringLiteral("__UNSET__"));
    QCOMPARE(readTextFile(reportDir + QStringLiteral("/display")).trimmed(), QStringLiteral("__UNSET__"));
    QCOMPARE(readTextFile(reportDir + QStringLiteral("/xauthority")).trimmed(), QStringLiteral("__UNSET__"));

    // Target allowlist check (accessibility, input, outputs, session, test only).
    const QString targetsRaw = readTextFile(reportDir + QStringLiteral("/targets.txt")).trimmed();
    QStringList targets = targetsRaw.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    for (QString& t : targets) {
        t = t.trimmed();
    }
    std::sort(targets.begin(), targets.end());
    QCOMPARE(targets,
             (QStringList{QStringLiteral("accessibility"), QStringLiteral("input"), QStringLiteral("outputs"),
                          QStringLiteral("session"), QStringLiteral("test")}));

    // input.status layouts check (2 layouts from --xkb-layout us,de, decoy fr config ignored).
    const QJsonObject input0 =
        QJsonDocument::fromJson(readTextFile(reportDir + QStringLiteral("/input_status0.json")).toUtf8()).object();
    QCOMPARE(input0.value(QStringLiteral("layoutIndex")).toInt(), 0);
    QCOMPARE(input0.value(QStringLiteral("layoutCount")).toInt(), 2);
    const QJsonArray layouts0 = input0.value(QStringLiteral("layouts")).toArray();
    QCOMPARE(layouts0.size(), 2);
    QCOMPARE(input0.value(QStringLiteral("layoutName")).toString(), layouts0.at(0).toString());
    QVERIFY(!layouts0.at(0).toString().isEmpty());
    QVERIFY(!layouts0.at(1).toString().isEmpty());
    QVERIFY(layouts0.at(0).toString() != layouts0.at(1).toString());

    const QJsonObject input1 =
        QJsonDocument::fromJson(readTextFile(reportDir + QStringLiteral("/input_status1.json")).toUtf8()).object();
    QCOMPARE(input1.value(QStringLiteral("layoutIndex")).toInt(), 1);
    QCOMPARE(input1.value(QStringLiteral("layoutName")).toString(), layouts0.at(1).toString());
    QCOMPARE(input1.value(QStringLiteral("layouts")).toArray(), layouts0);

    // outputs.list check.
    const QJsonArray outputs =
        QJsonDocument::fromJson(readTextFile(reportDir + QStringLiteral("/outputs.json")).toUtf8()).array();
    QCOMPARE(outputs.size(), 1);
    QCOMPARE(outputs.at(0).toObject().value(QStringLiteral("width")).toInt(), 320);
    QCOMPARE(outputs.at(0).toObject().value(QStringLiteral("height")).toInt(), 240);

    // session.status check.
    const QJsonObject sessionStatus =
        QJsonDocument::fromJson(readTextFile(reportDir + QStringLiteral("/session.json")).toUtf8()).object();
    QVERIFY(sessionStatus.value(QStringLiteral("running")).toBool());
    QVERIFY(sessionStatus.value(QStringLiteral("lockCommand")).toArray().isEmpty());
    QCOMPARE(sessionStatus.value(QStringLiteral("idleLockTimeoutSec")).toInt(), 0);
    QCOMPARE(sessionStatus.value(QStringLiteral("lockBeforeSleep")).toBool(), false);

    // Forbidden targets & denied verbs checks.
    QVERIFY(readTextFile(reportDir + QStringLiteral("/binds.rc")).trimmed() != QLatin1String("0"));
    QVERIFY(readTextFile(reportDir + QStringLiteral("/binds.err")).contains(QStringLiteral("NO_SUCH_TARGET")));
    QVERIFY(readTextFile(reportDir + QStringLiteral("/lock.rc")).trimmed() != QLatin1String("0"));
    QVERIFY(readTextFile(reportDir + QStringLiteral("/lock.err")).contains(QStringLiteral("NOT_SUPPORTED")));
    QVERIFY(readTextFile(reportDir + QStringLiteral("/out_set.rc")).trimmed() != QLatin1String("0"));
    QVERIFY(readTextFile(reportDir + QStringLiteral("/out_set.err")).contains(QStringLiteral("NOT_SUPPORTED")));

    // State persistence files must not be created in kiosk mode.
    const QString stateDir = home.path() + QStringLiteral("/.local/state/phosphor-works/phosphor");
    QVERIFY(!QFileInfo::exists(stateDir + QStringLiteral("/sessions.json")));
    QVERIFY(!QFileInfo::exists(stateDir + QStringLiteral("/outputs.json")));

    // Explicit --config in kiosk mode IS loaded, while startup commands, locking, default binds, and kiosk IPC
    // restrictions stay enforced. Also verify Qt-like flags passed to the kiosk child after -- (such as -platform and
    // -session) are forwarded verbatim.
    {
        const QString explicitCfg = home.path() + QStringLiteral("/kiosk-explicit.json");
        const QString execOnceMarker = reportDir + QStringLiteral("/exec_once_ran");
        const QString execReloadMarker = reportDir + QStringLiteral("/exec_reload_ran");
        const QJsonObject explicitCfgObj{
            {QStringLiteral("input"), QJsonObject{{QStringLiteral("xkbLayout"), QStringLiteral("de,us")}}},
            {QStringLiteral("useDefaultBinds"), true},
            {QStringLiteral("startup"),
             QJsonObject{{QStringLiteral("execOnce"),
                          QJsonArray{QJsonArray{QStringLiteral("/bin/sh"), QStringLiteral("-c"),
                                                QStringLiteral("touch '%1'").arg(execOnceMarker)}}},
                         {QStringLiteral("execOnReload"),
                          QJsonArray{QJsonArray{QStringLiteral("/bin/sh"), QStringLiteral("-c"),
                                                QStringLiteral("touch '%1'").arg(execReloadMarker)}}}}},
            {QStringLiteral("session"),
             QJsonObject{{QStringLiteral("idleLockTimeoutSec"), 120},
                         {QStringLiteral("lockBeforeSleep"), true},
                         {QStringLiteral("lockCommand"), QJsonArray{QStringLiteral("/bin/true")}}}},
        };
        QVERIFY(writeTextFile(explicitCfg, QJsonDocument(explicitCfgObj).toJson()));
        const QString explicitOut = reportDir + QStringLiteral("/explicit_input.json");
        const QString explicitSessionOut = reportDir + QStringLiteral("/explicit_session.json");
        const QString explicitBindsErr = reportDir + QStringLiteral("/explicit_binds.err");
        const QString explicitBindsRc = reportDir + QStringLiteral("/explicit_binds.rc");
        const QString explicitLockErr = reportDir + QStringLiteral("/explicit_lock.err");
        const QString explicitLockRc = reportDir + QStringLiteral("/explicit_lock.rc");
        const QString argsOut = reportDir + QStringLiteral("/child_args.txt");
        const QString explicitScript =
            QStringLiteral(
                "printf '%s|%s' \"$1\" \"$2\" > '%3'\n"
                "'%1' call input.status --timeout %9 > '%2'\n"
                "'%1' call session.status --timeout %9 > '%4'\n"
                "'%1' call binds.list --timeout %9 > /dev/null 2> '%5'; printf '%s' \"$?\" > '%6'\n"
                "'%1' call session.lock --timeout %9 > /dev/null 2> '%7'; printf '%s' \"$?\" > '%8'\n")
                .arg(QStringLiteral(PHOSPHORCTL_BINARY_PATH), explicitOut, argsOut, explicitSessionOut,
                     explicitBindsErr, explicitBindsRc, explicitLockErr, explicitLockRc,
                     QString::number(ProcessLimits::kAnswerMs / 1000));

        QProcess explicitProc;
        const auto stopExplicitProc = qScopeGuard([&explicitProc]() {
            cleanupProcess(explicitProc);
        });
        explicitProc.setProcessEnvironment(makeIsolatedProcessEnv(runtime.path(), home.path()));
        explicitProc.setChildProcessModifier([]() {
            ::prctl(PR_SET_PDEATHSIG, SIGTERM);
        });
        explicitProc.start(QStringLiteral(PHOSPHOR_BINARY_PATH),
                           {QStringLiteral("--backend=headless"), QStringLiteral("--kiosk"),
                            QStringLiteral("--test-mode"), QStringLiteral("--output"), QStringLiteral("160x120"),
                            QStringLiteral("--config"), explicitCfg, QStringLiteral("--"), QStringLiteral("/bin/sh"),
                            QStringLiteral("-c"), explicitScript, QStringLiteral("sh"), QStringLiteral("-platform"),
                            QStringLiteral("-session")});
        QVERIFY(explicitProc.waitForStarted(ProcessLimits::kAnswerMs));
        QVERIFY2(explicitProc.waitForFinished(ProcessLimits::kScriptMs),
                 qPrintable(QString::fromUtf8(explicitProc.readAllStandardError())));
        QCOMPARE(explicitProc.exitStatus(), QProcess::NormalExit);
        QCOMPARE(explicitProc.exitCode(), 0);
        QCOMPARE(readTextFile(argsOut), QStringLiteral("-platform|-session"));

        const QJsonObject explicitInput = QJsonDocument::fromJson(readTextFile(explicitOut).toUtf8()).object();
        QCOMPARE(explicitInput.value(QStringLiteral("layoutCount")).toInt(), 2);
        const QJsonArray explicitLayouts = explicitInput.value(QStringLiteral("layouts")).toArray();
        QCOMPARE(explicitLayouts.size(), 2);
        // Layout 0 in "de,us" is German, whereas layout 0 in "us,de" above was English (US).
        QCOMPARE(explicitLayouts.at(0).toString(), layouts0.at(1).toString());

        // Startup commands must not execute in kiosk mode, and locking remains disabled.
        QVERIFY(!QFileInfo::exists(execOnceMarker));
        QVERIFY(!QFileInfo::exists(execReloadMarker));
        const QJsonObject explicitSession = QJsonDocument::fromJson(readTextFile(explicitSessionOut).toUtf8()).object();
        QCOMPARE(explicitSession.value(QStringLiteral("idleLockTimeoutSec")).toInt(), 0);
        QCOMPARE(explicitSession.value(QStringLiteral("lockBeforeSleep")).toBool(), false);
        QVERIFY(explicitSession.value(QStringLiteral("lockCommand")).toArray().isEmpty());
        QVERIFY(readTextFile(explicitBindsRc).trimmed() != QLatin1String("0"));
        QVERIFY(readTextFile(explicitBindsErr).contains(QStringLiteral("NO_SUCH_TARGET")));
        QVERIFY(readTextFile(explicitLockRc).trimmed() != QLatin1String("0"));
        QVERIFY(readTextFile(explicitLockErr).contains(QStringLiteral("NOT_SUPPORTED")));
    }
}

void TestKioskMode::testHeadlessKioskShutdownTerminatesChild()
{
    QTemporaryDir runtime(QStringLiteral("/tmp/phosphor-kiosk-stop-XXXXXX"));
    QTemporaryDir home;
    QVERIFY(runtime.isValid());
    QVERIFY(home.isValid());

    const QString pidFile = home.path() + QStringLiteral("/child.pid");
    // The child sleeps longer than each wait here, so only phosphor can end it in time.
    const QString script =
        QStringLiteral("printf '%s' \"$$\" > '%1.tmp' && mv '%1.tmp' '%1'; exec sleep 300").arg(pidFile);

    QProcess proc;
    pid_t childPid = 0;
    const auto cleanup = qScopeGuard([&proc, &childPid]() {
        cleanupProcess(proc);
        if (childPid > 0 && ::kill(childPid, 0) == 0) {
            (void)::kill(childPid, SIGKILL);
        }
    });
    proc.setProcessEnvironment(makeIsolatedProcessEnv(runtime.path(), home.path()));
    proc.setChildProcessModifier([]() {
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);
    });
    proc.start(QStringLiteral(PHOSPHOR_BINARY_PATH),
               {QStringLiteral("--backend=headless"), QStringLiteral("--kiosk"), QStringLiteral("--test-mode"),
                QStringLiteral("--output"), QStringLiteral("160x120"), QStringLiteral("--"), QStringLiteral("/bin/sh"),
                QStringLiteral("-c"), script});
    QVERIFY(proc.waitForStarted(ProcessLimits::kAnswerMs));
    QVERIFY2(QTest::qWaitFor(
                 [&pidFile]() {
                     return QFileInfo::exists(pidFile);
                 },
                 ProcessLimits::kAnswerMs),
             qPrintable(QString::fromUtf8(proc.readAllStandardError())));

    bool ok = false;
    childPid = static_cast<pid_t>(readTextFile(pidFile).trimmed().toLongLong(&ok));
    QVERIFY(ok && childPid > 0);
    QCOMPARE(::kill(childPid, 0), 0);

    // Send SIGTERM to phosphor and confirm both phosphor and the kiosk child terminate cleanly.
    proc.terminate();
    QVERIFY2(proc.waitForFinished(ProcessLimits::kAnswerMs),
             qPrintable(QString::fromUtf8(proc.readAllStandardError())));
    QCOMPARE(proc.exitStatus(), QProcess::NormalExit);
    QCOMPARE(proc.exitCode(), 0);
    QVERIFY(QTest::qWaitFor(
        [childPid]() {
            return ::kill(childPid, 0) == -1 && errno == ESRCH;
        },
        5000));
}

QTEST_GUILESS_MAIN(TestKioskMode)
#include "test_kiosk_mode.moc"
