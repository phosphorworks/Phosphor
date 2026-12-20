// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// The switches of a --test-mode Phosphor that a nested test harness uses: --session-bus, --animations,
// config.reload of the placement engine's settings file, and the raw frame recording of test.recordStart. The
// process cases start the phosphor binary.

#include <session/TestSessionBus.h>

#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusInterface>
#include <QDBusReply>
#include <QDBusVariant>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QTest>
#include <QUrl>

#include <csignal>
#include <sys/prctl.h>
#include <unistd.h>
#include <vector>

using namespace Phosphor;

namespace {

const QString kPlacementService = QStringLiteral("org.phosphor_works.Placement");

constexpr char kNeedsPrivateBus[] =
    "This case needs the private session bus that ctest gives it. CMake finds dbus-run-session through PATH at "
    "configure time, so install dbus and configure again. Run the test through ctest.";

/// The private bus that ctest starts the test under, or an empty string. CMake sets PHOSPHOR_TEST_PRIVATE_BUS only
/// when it wraps the test in dbus-run-session. The bus of a test that runs outside ctest may be the user's own.
QString privateTestBus()
{
    const QString address = qEnvironmentVariable("DBUS_SESSION_BUS_ADDRESS");
    if (qEnvironmentVariable("PHOSPHOR_TEST_PRIVATE_BUS") != QLatin1String("1") || address.isEmpty()
        || classifyTestSessionBus(address, userSessionBusPaths(), address) != TestSessionBusVerdict::Private) {
        return {};
    }
    return address;
}

/// The answer of one phosphorctl call.
struct CallResult
{
    int exitCode = -1;
    QJsonObject object;
    QByteArray stderrText;
};

/// A phosphor process with its own runtime, home and config directories and no session bus.
class PhosphorProcess
{
public:
    PhosphorProcess()
        // The Wayland socket path must fit in 108 bytes, so the runtime directory is short and under /tmp.
        // QTemporaryDir creates it with mode 0700, as XDG_RUNTIME_DIR needs.
        : m_runtime(QStringLiteral("/tmp/phosphor-test-mode-XXXXXX"))
        // Under ctest, HOME is the test's own directory in the build tree.
        , m_home(QDir::homePath() + QStringLiteral("/phosphor-XXXXXX"))
    {
        m_env = QProcessEnvironment::systemEnvironment();
        m_env.insert(QStringLiteral("XDG_RUNTIME_DIR"), m_runtime.path());
        m_env.insert(QStringLiteral("HOME"), m_home.path());
        m_env.insert(QStringLiteral("XDG_CONFIG_HOME"), configHome());
        m_env.insert(QStringLiteral("XDG_CACHE_HOME"), m_home.path() + QStringLiteral("/.cache"));
        m_env.insert(QStringLiteral("XDG_DATA_HOME"), m_home.path() + QStringLiteral("/.local/share"));
        m_env.insert(QStringLiteral("XDG_STATE_HOME"), m_home.path() + QStringLiteral("/.local/state"));
        for (const char* name : {"WAYLAND_DISPLAY", "DISPLAY", "PHOSPHOR_SOCKET", "PHOSPHOR_VULKAN_VALIDATION",
                                 "QT_QPA_PLATFORM", "QT_QPA_PLATFORMTHEME", "QSG_RHI_BACKEND", "XDG_SESSION_ID",
                                 "DBUS_SESSION_BUS_ADDRESS", kPrivateSessionBusEnv}) {
            m_env.remove(QString::fromLatin1(name));
        }
        m_proc.setChildProcessModifier([]() {
            // A test that crashes leaves no compositor behind.
            ::prctl(PR_SET_PDEATHSIG, SIGTERM);
        });
    }

    ~PhosphorProcess()
    {
        stop();
    }

    PhosphorProcess(const PhosphorProcess&) = delete;
    PhosphorProcess& operator=(const PhosphorProcess&) = delete;

    [[nodiscard]] bool isValid() const
    {
        return m_runtime.isValid() && m_home.isValid();
    }

    QProcessEnvironment& env()
    {
        return m_env;
    }

    [[nodiscard]] QString runtimeDir() const
    {
        return m_runtime.path();
    }

    [[nodiscard]] QString configHome() const
    {
        return m_home.path() + QStringLiteral("/.config");
    }

    /// Give phosphor the private bus of the test and confirm it as private.
    void usePrivateBus(const QString& address)
    {
        m_env.insert(QStringLiteral("DBUS_SESSION_BUS_ADDRESS"), address);
        m_env.insert(QString::fromLatin1(kPrivateSessionBusEnv), address);
    }

    /// Start phosphor and wait for the IPC socket line. False when the process ends or prints nothing.
    bool start(const QStringList& extraArgs)
    {
        QStringList args{QStringLiteral("--backend=headless"), QStringLiteral("--test-mode"),
                         QStringLiteral("--output"),           QStringLiteral("160x120"),
                         QStringLiteral("--print-socket"),     QStringLiteral("--print-ipc-socket")};
        args.append(extraArgs);
        m_proc.setProcessEnvironment(m_env);
        m_proc.start(QStringLiteral(PHOSPHOR_BINARY_PATH), args);
        if (!m_proc.waitForStarted(5000)) {
            return false;
        }
        QByteArray buffer;
        QStringList lines;
        QElapsedTimer deadline;
        deadline.start();
        while (lines.size() < 2 && deadline.elapsed() < 20000 && m_proc.state() == QProcess::Running) {
            if (m_proc.waitForReadyRead(200) || m_proc.bytesAvailable() > 0) {
                buffer.append(m_proc.readAllStandardOutput());
                qsizetype nl = -1;
                while ((nl = buffer.indexOf('\n')) != -1) {
                    const QString line = QString::fromUtf8(buffer.left(nl)).trimmed();
                    buffer.remove(0, nl + 1);
                    if (!line.isEmpty()) {
                        lines.append(line);
                    }
                }
            }
        }
        if (lines.size() < 2) {
            return false;
        }
        m_ipcSocket = lines[1];
        return true;
    }

    /// Run phosphor with @p args until it exits on its own. Returns the exit code, or -1 when it keeps running.
    int runToExit(const QStringList& args, QByteArray& stderrOut)
    {
        m_proc.setProcessEnvironment(m_env);
        m_proc.start(QStringLiteral(PHOSPHOR_BINARY_PATH), args);
        if (!m_proc.waitForFinished(15000)) {
            stop();
            return -1;
        }
        stderrOut = m_proc.readAllStandardError();
        return m_proc.exitStatus() == QProcess::NormalExit ? m_proc.exitCode() : -1;
    }

    /// Call target.fn over phosphorctl and parse the JSON answer.
    CallResult call(const QString& function, const QStringList& args = {})
    {
        QStringList ctlArgs{QStringLiteral("--socket"), m_ipcSocket, QStringLiteral("call"), function};
        for (const QString& arg : args) {
            ctlArgs << QStringLiteral("--arg") << arg;
        }
        QProcess ctl;
        ctl.setProcessEnvironment(m_env);
        ctl.start(QStringLiteral(PHOSPHORCTL_BINARY_PATH), ctlArgs);
        CallResult result;
        if (!ctl.waitForFinished(10000)) {
            ctl.kill();
            ctl.waitForFinished(2000);
            return result;
        }
        result.exitCode = ctl.exitStatus() == QProcess::NormalExit ? ctl.exitCode() : -1;
        result.object = QJsonDocument::fromJson(ctl.readAllStandardOutput()).object();
        result.stderrText = ctl.readAllStandardError();
        return result;
    }

    QByteArray readStderr()
    {
        return m_proc.readAllStandardError();
    }

    void stop()
    {
        if (m_proc.state() != QProcess::NotRunning) {
            m_proc.terminate();
            if (!m_proc.waitForFinished(5000)) {
                m_proc.kill();
                m_proc.waitForFinished(2000);
            }
        }
    }

private:
    QTemporaryDir m_runtime;
    QTemporaryDir m_home;
    QProcessEnvironment m_env;
    QProcess m_proc;
    QString m_ipcSocket;
};

bool placementServiceRegistered()
{
    const QDBusConnection bus = QDBusConnection::sessionBus();
    return bus.isConnected() && bus.interface() && bus.interface()->isServiceRegistered(kPlacementService).value();
}

} // namespace

class TestTestMode : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void classifiesSessionBusAddresses();
    void sessionBusRefusesUnsafeBuses();
    void switchesWithoutTestModeWarn();
    void sessionBusPublishesPlacementOnlyWhenAsked();
    void animationsStayOnWithTheSwitch();
    void configReloadReloadsTheEngineSettings();
    void configReloadKeepsUnsavedEngineEdits();
};

void TestTestMode::classifiesSessionBusAddresses()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString userBus = dir.filePath(QStringLiteral("bus"));
    QFile busFile(userBus);
    QVERIFY(busFile.open(QIODevice::WriteOnly));
    busFile.close();
    const QString link = dir.filePath(QStringLiteral("link"));
    QVERIFY(QFile::link(dir.path(), link));
    const QStringList userBuses{userBus};
    const auto classify = [&userBuses](const QString& address, const QString& marker = {}) {
        return classifyTestSessionBus(address, userBuses, marker);
    };

    QCOMPARE(classify(QString()), TestSessionBusVerdict::Unset);
    QCOMPARE(classify(QStringLiteral("  ")), TestSessionBusVerdict::Unset);

    const QString userAddress = QStringLiteral("unix:path=") + userBus;
    QCOMPARE(classify(userAddress), TestSessionBusVerdict::UserBus);
    QCOMPARE(classify(QStringLiteral("unix:path=%1/./bus,guid=abc").arg(dir.path())), TestSessionBusVerdict::UserBus);
    QCOMPARE(classify(QStringLiteral("unix:path=") + QString::fromLatin1(QUrl::toPercentEncoding(userBus))),
             TestSessionBusVerdict::UserBus);
    // A path through a symbolic link, such as /var/run/user/UID/bus, is the same socket.
    QCOMPARE(classify(QStringLiteral("unix:path=%1/bus").arg(link)), TestSessionBusVerdict::UserBus);
    QCOMPARE(classify(QStringLiteral("unix:abstract=/tmp/x;") + userAddress), TestSessionBusVerdict::UserBus);
    // A marker never confirms the user's bus.
    QCOMPARE(classify(userAddress, userAddress), TestSessionBusVerdict::UserBus);

    QCOMPARE(classify(QStringLiteral("unix:path=/run/user/1000/phosphor-nested-a/runtime/dbus-1,guid=0123")),
             TestSessionBusVerdict::Private);

    // Addresses that a bus of dbus-launch can have.
    for (const QString& address :
         {QStringLiteral("unix:path=/tmp/dbus-AbC,guid=0123"), QStringLiteral("unix:abstract=/tmp/dbus-AbC"),
          QStringLiteral("tcp:host=localhost,port=4000"), QStringLiteral("unix:tmpdir=/tmp")}) {
        QCOMPARE(classify(address), TestSessionBusVerdict::Unconfirmed);
        QCOMPARE(classify(address, address), TestSessionBusVerdict::Private);
        QCOMPARE(classify(address, QStringLiteral("unix:abstract=/tmp/other")), TestSessionBusVerdict::Unconfirmed);
    }

    const QStringList defaults = userSessionBusPaths();
    QVERIFY(defaults.contains(QStringLiteral("/run/user/%1/bus").arg(::getuid())));
    if (qEnvironmentVariableIsSet("XDG_RUNTIME_DIR")) {
        QVERIFY(defaults.contains(qEnvironmentVariable("XDG_RUNTIME_DIR") + QStringLiteral("/bus")));
    }

    const auto requested = [](std::initializer_list<const char*> args) {
        std::vector<const char*> argv{"phosphor"};
        argv.insert(argv.end(), args.begin(), args.end());
        return argumentsRequestTestSessionBus(static_cast<int>(argv.size()), argv.data());
    };
    QVERIFY(requested({"--test-mode", "--output", "1x1", "--session-bus"}));
    QVERIFY(!requested({"--session-bus"}));
    QVERIFY(!requested({"--test-mode"}));
    QVERIFY(!requested({"--test-mode", "--", "--session-bus"}));
}

void TestTestMode::sessionBusRefusesUnsafeBuses()
{
    const QStringList args{QStringLiteral("--backend=headless"), QStringLiteral("--test-mode"),
                           QStringLiteral("--output"), QStringLiteral("64x64"), QStringLiteral("--session-bus")};
    {
        // The bus socket of the process's own runtime directory counts as the user's bus. No socket exists there,
        // so a broken refusal connects to nothing.
        PhosphorProcess phosphor;
        QVERIFY(phosphor.isValid());
        phosphor.env().insert(QStringLiteral("DBUS_SESSION_BUS_ADDRESS"),
                              QStringLiteral("unix:path=") + phosphor.runtimeDir() + QStringLiteral("/bus"));
        QByteArray err;
        QCOMPARE(phosphor.runToExit(args, err), 1);
        // The hint names the marker too. Phosphor still refuses a bus of dbus-run-session alone as unconfirmed.
        QVERIFY2(err.contains("refuses the user's own session bus") && err.contains(kPrivateSessionBusEnv),
                 err.constData());
    }
    {
        PhosphorProcess phosphor;
        QVERIFY(phosphor.isValid());
        QByteArray err;
        QCOMPARE(phosphor.runToExit(args, err), 1);
        QVERIFY2(err.contains("DBUS_SESSION_BUS_ADDRESS is unset"), err.constData());
    }
    {
        PhosphorProcess phosphor;
        QVERIFY(phosphor.isValid());
        phosphor.env().insert(QStringLiteral("DBUS_SESSION_BUS_ADDRESS"),
                              QStringLiteral("unix:abstract=/tmp/dbus-phosphor-test-no-such-bus"));
        QByteArray err;
        QCOMPARE(phosphor.runToExit(args, err), 1);
        QVERIFY2(err.contains("cannot tell that") && err.contains(kPrivateSessionBusEnv), err.constData());
    }
}

void TestTestMode::switchesWithoutTestModeWarn()
{
    PhosphorProcess phosphor;
    QVERIFY(phosphor.isValid());
    QByteArray err;
    // The unknown backend ends the process right after the command line is read.
    const int exitCode = phosphor.runToExit(
        {QStringLiteral("--backend=no-such-backend"), QStringLiteral("--session-bus"), QStringLiteral("--animations")},
        err);
    QVERIFY(exitCode > 0);
    QVERIFY2(err.contains("work only with --test-mode"), err.constData());
}

void TestTestMode::sessionBusPublishesPlacementOnlyWhenAsked()
{
    const QString address = privateTestBus();
    if (address.isEmpty()) {
        QFAIL(kNeedsPrivateBus);
    }
    QVERIFY(QDBusConnection::sessionBus().isConnected());
    QVERIFY(!placementServiceRegistered());

    {
        PhosphorProcess phosphor;
        QVERIFY(phosphor.isValid());
        phosphor.usePrivateBus(address);
        QVERIFY2(phosphor.start({}), phosphor.readStderr().constData());
        QVERIFY(phosphor.call(QStringLiteral("placement.status")).object.value(QStringLiteral("running")).toBool());
        QVERIFY(!placementServiceRegistered());
    }
    {
        PhosphorProcess phosphor;
        QVERIFY(phosphor.isValid());
        phosphor.usePrivateBus(address);
        QVERIFY2(phosphor.start({QStringLiteral("--session-bus")}), phosphor.readStderr().constData());
        QTRY_VERIFY_WITH_TIMEOUT(placementServiceRegistered(), 10000);
        phosphor.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!placementServiceRegistered(), 10000);
    }
}

void TestTestMode::animationsStayOnWithTheSwitch()
{
    {
        PhosphorProcess phosphor;
        QVERIFY(phosphor.isValid());
        QVERIFY2(phosphor.start({}), phosphor.readStderr().constData());
        const QJsonObject status = phosphor.call(QStringLiteral("effects.status")).object;
        QVERIFY(status.contains(QStringLiteral("animationsEnabled")));
        QCOMPARE(status.value(QStringLiteral("animationsEnabled")).toBool(true), false);
        // A call that turns them on fails and names the switch, so the caller does not wait for an animation.
        const CallResult enable =
            phosphor.call(QStringLiteral("effects.setAnimations"), {QStringLiteral("enabled=true")});
        QVERIFY(enable.exitCode != 0);
        QVERIFY2(enable.stderrText.contains("--animations"), enable.stderrText.constData());
        QVERIFY(phosphor.call(QStringLiteral("effects.setAnimations"), {QStringLiteral("enabled=false")}).exitCode
                == 0);
    }
    {
        PhosphorProcess phosphor;
        QVERIFY(phosphor.isValid());
        QVERIFY2(phosphor.start({QStringLiteral("--animations")}), phosphor.readStderr().constData());
        const QJsonObject status = phosphor.call(QStringLiteral("effects.status")).object;
        QVERIFY(status.contains(QStringLiteral("animationsEnabled")));
        QCOMPARE(status.value(QStringLiteral("animationsEnabled")).toBool(false), true);
    }
}

void TestTestMode::configReloadReloadsTheEngineSettings()
{
    PhosphorProcess phosphor;
    QVERIFY(phosphor.isValid());
    QVERIFY2(phosphor.start({}), phosphor.readStderr().constData());
    QCOMPARE(
        phosphor.call(QStringLiteral("placement.status")).object.value(QStringLiteral("tilingEnabled")).toBool(true),
        false);

    const QString engineDir = phosphor.configHome() + QStringLiteral("/phosphor-works/phosphor");
    const QString enginePath = engineDir + QStringLiteral("/config.json");
    QVERIFY(QDir().mkpath(engineDir));
    QFile engineFile(enginePath);
    QVERIFY(engineFile.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QVERIFY(engineFile.write(R"({"Snapping":{"Enabled":false},"Tiling":{"Enabled":true}})") > 0);
    engineFile.close();

    const QJsonObject reloaded = phosphor.call(QStringLiteral("config.reload")).object;
    const QJsonObject status = phosphor.call(QStringLiteral("placement.status")).object;
    QCOMPARE(status.value(QStringLiteral("tilingEnabled")).toBool(false), true);
    QCOMPARE(status.value(QStringLiteral("managedScreens")).toArray().size(), 1);

    // The answer and config.list name the engine file, which is not the compositor's own config file.
    QCOMPARE(reloaded.value(QStringLiteral("engineConfigPath")).toString(), enginePath);
    QCOMPARE(phosphor.call(QStringLiteral("config.list")).object.value(QStringLiteral("engineConfigPath")).toString(),
             enginePath);

    // A reload applies the compositor config again. Test mode without --animations keeps animations off.
    QCOMPARE(
        phosphor.call(QStringLiteral("effects.status")).object.value(QStringLiteral("animationsEnabled")).toBool(true),
        false);
}

void TestTestMode::configReloadKeepsUnsavedEngineEdits()
{
    const QString address = privateTestBus();
    if (address.isEmpty()) {
        QFAIL(kNeedsPrivateBus);
    }
    PhosphorProcess phosphor;
    QVERIFY(phosphor.isValid());
    phosphor.usePrivateBus(address);
    QVERIFY2(phosphor.start({QStringLiteral("--session-bus")}), phosphor.readStderr().constData());
    QTRY_VERIFY_WITH_TIMEOUT(placementServiceRegistered(), 10000);

    QDBusInterface settings(kPlacementService, QStringLiteral("/org/phosphor_works/Placement"),
                            QStringLiteral("org.phosphor_works.Placement.Settings"), QDBusConnection::sessionBus());
    QVERIFY2(settings.isValid(), qPrintable(settings.lastError().message()));
    const auto snappingEnabled = [&settings]() {
        const QDBusReply<QDBusVariant> reply =
            settings.call(QStringLiteral("getSetting"), QStringLiteral("snappingEnabled"));
        return reply.isValid() ? reply.value().variant().toBool() : true;
    };
    QCOMPARE(snappingEnabled(), true);
    const QDBusReply<bool> set = settings.call(QStringLiteral("setSetting"), QStringLiteral("snappingEnabled"),
                                               QVariant::fromValue(QDBusVariant(false)));
    QVERIFY2(set.isValid() && set.value(), qPrintable(set.error().message()));

    // The engine saves an edit after a short delay. A reload within that delay keeps the edit.
    QCOMPARE(phosphor.call(QStringLiteral("config.reload")).exitCode, 0);
    QCOMPARE(snappingEnabled(), false);
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    TestTestMode tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_test_mode.moc"
