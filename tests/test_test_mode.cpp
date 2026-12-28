// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// The switches of a --test-mode Phosphor that a nested test harness uses: --session-bus, --animations,
// config.reload of the placement engine's settings file, the read of a config file that changed while the session was
// locked, and the raw frame recording of test.recordStart. The process cases start the phosphor binary.

#include <core/OutputConfigStore.h>
#include <gpu/OutputRecorder.h>
#include <session/TestSessionBus.h>

#include <QColor>
#include <QCryptographicHash>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusVirtualObject>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSaveFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <QUrl>

#include <wayland-client.h>

#include "ext-session-lock-v1-client-protocol.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <optional>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace Phosphor;

namespace {

const QString kPlacementService = QStringLiteral("org.phosphor_works.Placement");

const QString kFaultyEngineFileMessage =
    QStringLiteral("Mistake in a settings file | config.json, line 2: a comma is missing. Using the defaults.");

// The longest wait for phosphor or phosphorctl. Phosphor waits on its main thread when the driver of the GPU is busy
// with another program, and this can take many seconds. No case tests how fast an answer comes, so only a hang ends a
// wait.
constexpr int kLimitMs = 60000;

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
    QByteArray text;
    QJsonObject object;
    QJsonArray array;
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
        m_env.insert(QStringLiteral("XDG_STATE_HOME"), stateHome());
        // Qt writes its messages to the journal when the standard error is no terminal.
        m_env.insert(QStringLiteral("QT_FORCE_STDERR_LOGGING"), QStringLiteral("1"));
        for (const char* name :
             {"WAYLAND_DISPLAY", "DISPLAY", "PHOSPHOR_SOCKET", "PHOSPHOR_PLACEMENT_SOCKET",
              "PHOSPHOR_VULKAN_VALIDATION", "QT_QPA_PLATFORM", "QT_QPA_PLATFORMTHEME", "QSG_RHI_BACKEND",
              "XDG_SESSION_ID", "DBUS_SESSION_BUS_ADDRESS", kPrivateSessionBusEnv}) {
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

    /// The socket that each client of the placement engine finds by the name of the display, after start().
    [[nodiscard]] QString placementSocketPath() const
    {
        return QDir(m_runtime.path()).filePath(QStringLiteral("phosphor-placement-%1.sock").arg(m_waylandSocket));
    }

    /// Phosphor starts a program that tells its value of PHOSPHOR_PLACEMENT_SOCKET. Empty when it has none.
    std::optional<QString> placementSocketOfAProgram()
    {
        const QString path = m_home.path() + QStringLiteral("/placement-socket");
        if (call(QStringLiteral("session.lock")).exitCode != 0
            || !QTest::qWaitFor(
                [&path] {
                    return QFileInfo::exists(path);
                },
                kLimitMs)) {
            return std::nullopt;
        }
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? std::optional(QString::fromUtf8(file.readAll())) : std::nullopt;
    }

    /// The lock command of placementSocketOfAProgram(), before start()
    bool writeTellingLockCommand()
    {
        const QString path = m_home.path() + QStringLiteral("/placement-socket");
        const QString script = QStringLiteral("printf %s \"$PHOSPHOR_PLACEMENT_SOCKET\" > '%1.new' && mv '%1.new' '%1'")
                                   .replace(QStringLiteral("%1"), path);
        const QJsonObject config{{QStringLiteral("session"),
                                  QJsonObject{{QStringLiteral("lockCommand"),
                                               QJsonArray{QStringLiteral("sh"), QStringLiteral("-c"), script}}}}};
        const QString dir = configHome() + QStringLiteral("/phosphor");
        QFile file(dir + QStringLiteral("/config.json"));
        return QDir().mkpath(dir) && file.open(QIODevice::WriteOnly) && file.write(QJsonDocument(config).toJson()) > 0;
    }

    /// A settings file of the engine that nobody can read, before start(). See kFaultyEngineFileMessage.
    bool writeFaultyEngineFile()
    {
        const QString dir = configHome() + QStringLiteral("/phosphor-works/phosphor");
        QFile file(dir + QStringLiteral("/config.json"));
        return QDir().mkpath(dir) && file.open(QIODevice::WriteOnly)
            && file.write("{\n  \"a\": 1\n  \"b\": 2\n}\n") > 0;
    }

    /// The path of the Wayland socket, after start().
    [[nodiscard]] QString waylandSocketPath() const
    {
        return QDir(m_runtime.path()).filePath(m_waylandSocket);
    }

    /// The socket of the IPC router, after start().
    [[nodiscard]] QString ipcSocketPath() const
    {
        return m_ipcSocket;
    }

    [[nodiscard]] QString configHome() const
    {
        return m_home.path() + QStringLiteral("/.config");
    }

    [[nodiscard]] QString stateHome() const
    {
        return m_home.path() + QStringLiteral("/.local/state");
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
        if (!m_proc.waitForStarted(kLimitMs)) {
            return false;
        }
        QByteArray buffer;
        QStringList lines;
        QElapsedTimer deadline;
        deadline.start();
        while (lines.size() < 2 && deadline.elapsed() < kLimitMs && m_proc.state() == QProcess::Running) {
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
        m_waylandSocket = lines[0];
        m_ipcSocket = lines[1];
        m_checkExit = true;
        return true;
    }

    /// Run phosphor with @p args until it exits on its own. Returns the exit code, or -1 when it keeps running.
    int runToExit(const QStringList& args, QByteArray& stderrOut)
    {
        m_proc.setProcessEnvironment(m_env);
        m_proc.start(QStringLiteral(PHOSPHOR_BINARY_PATH), args);
        if (!m_proc.waitForFinished(kLimitMs)) {
            stop();
            return -1;
        }
        stderrOut = readStderr();
        return m_proc.exitStatus() == QProcess::NormalExit ? m_proc.exitCode() : -1;
    }

    [[nodiscard]] QJsonArray listOutputs()
    {
        return call(QStringLiteral("outputs.list")).array;
    }

    /// Call target.fn over phosphorctl and parse the JSON answer.
    CallResult call(const QString& function, const QStringList& args = {})
    {
        return callOn(m_ipcSocket, function, args);
    }

    CallResult callOn(const QString& socket, const QString& function, const QStringList& args = {})
    {
        QStringList ctlArgs{QStringLiteral("--socket"),  socket,
                            QStringLiteral("call"),      function,
                            QStringLiteral("--timeout"), QString::number(kLimitMs / 1000)};
        for (const QString& arg : args) {
            ctlArgs << QStringLiteral("--arg") << arg;
        }
        QProcess ctl;
        ctl.setProcessEnvironment(m_env);
        ctl.start(QStringLiteral(PHOSPHORCTL_BINARY_PATH), ctlArgs);
        CallResult result;
        // Longer than its own limit, so that phosphorctl tells what went wrong.
        if (!ctl.waitForFinished(kLimitMs + 10000)) {
            ctl.kill();
            ctl.waitForFinished(2000);
            return result;
        }
        result.exitCode = ctl.exitStatus() == QProcess::NormalExit ? ctl.exitCode() : -1;
        const QByteArray output = ctl.readAllStandardOutput();
        const QJsonDocument answer = QJsonDocument::fromJson(output);
        result.text = output.trimmed();
        result.object = answer.object();
        result.array = answer.array();
        result.stderrText = ctl.readAllStandardError();
        return result;
    }

    /// All that phosphor wrote to its standard error.
    QByteArray readStderr()
    {
        m_stderr += m_proc.readAllStandardError();
        return m_stderr;
    }

    bool waitForStderr(const QByteArray& text)
    {
        return QTest::qWaitFor(
            [this, &text] {
                return readStderr().contains(text);
            },
            kLimitMs);
    }

    /// True when phosphor ends on its own.
    bool waitForExit()
    {
        return m_proc.state() == QProcess::NotRunning || m_proc.waitForFinished(kLimitMs);
    }

    /// Ends phosphor. A process that start() began must end with status 0, so a crash at the exit fails the test.
    void stop()
    {
        if (m_proc.state() != QProcess::NotRunning) {
            m_proc.terminate();
            if (!m_proc.waitForFinished(kLimitMs)) {
                m_proc.kill();
                m_proc.waitForFinished(2000);
            }
        }
        if (std::exchange(m_checkExit, false)) {
            QVERIFY2(m_proc.exitStatus() == QProcess::NormalExit, readStderr().constData());
            QCOMPARE(m_proc.exitCode(), 0);
        }
    }

private:
    QTemporaryDir m_runtime;
    QTemporaryDir m_home;
    QProcessEnvironment m_env;
    QProcess m_proc;
    QByteArray m_stderr;
    QString m_waylandSocket;
    QString m_ipcSocket;
    bool m_checkExit = false;
};

/// A lock client. It locks the session of a phosphor process with ext_session_lock_v1.
class LockClient
{
public:
    explicit LockClient(const QString& socketPath)
        : m_display(wl_display_connect(QFile::encodeName(socketPath).constData()))
    {
        if (!m_display) {
            return;
        }
        m_registry = wl_display_get_registry(m_display);
        static const wl_registry_listener kListener = {
            [](void* data, wl_registry* registry, std::uint32_t name, const char* interface, std::uint32_t) {
                if (std::strcmp(interface, ext_session_lock_manager_v1_interface.name) == 0) {
                    static_cast<LockClient*>(data)->m_manager = static_cast<ext_session_lock_manager_v1*>(
                        wl_registry_bind(registry, name, &ext_session_lock_manager_v1_interface, 1));
                }
            },
            [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry_add_listener(m_registry, &kListener, this);
        wl_display_roundtrip(m_display);
    }

    ~LockClient()
    {
        if (m_lock) {
            (void)unlock();
        }
        if (m_manager) {
            ext_session_lock_manager_v1_destroy(m_manager);
        }
        if (m_registry) {
            wl_registry_destroy(m_registry);
        }
        if (m_display) {
            wl_display_disconnect(m_display);
        }
    }

    LockClient(const LockClient&) = delete;
    LockClient& operator=(const LockClient&) = delete;

    /// Lock the session. True when the compositor confirms the lock.
    [[nodiscard]] bool lock()
    {
        if (!m_manager || m_lock) {
            return false;
        }
        m_locked = false;
        m_lock = ext_session_lock_manager_v1_lock(m_manager);
        static const ext_session_lock_v1_listener kListener = {
            [](void* data, ext_session_lock_v1*) {
                static_cast<LockClient*>(data)->m_locked = true;
            },
            [](void*, ext_session_lock_v1*) { },
        };
        ext_session_lock_v1_add_listener(m_lock, &kListener, this);
        return wl_display_roundtrip(m_display) >= 0 && m_locked;
    }

    /// Unlock the session. True when the compositor handled the request.
    [[nodiscard]] bool unlock()
    {
        if (!m_lock) {
            return false;
        }
        ext_session_lock_v1_unlock_and_destroy(m_lock);
        m_lock = nullptr;
        return wl_display_roundtrip(m_display) >= 0;
    }

private:
    wl_display* m_display = nullptr;
    wl_registry* m_registry = nullptr;
    ext_session_lock_manager_v1* m_manager = nullptr;
    ext_session_lock_v1* m_lock = nullptr;
    bool m_locked = false;
};

QImage solidImage(int width, int height, QRgb color)
{
    QImage image(width, height, QImage::Format_RGBA8888_Premultiplied);
    image.fill(QColor(color)); // fill(uint) would write the raw value in the image's byte order
    return image;
}

/// Split a raw RGBA8888 stream into frames and name each frame by its first pixel's red value.
QList<int> frameReds(const QByteArray& stream, int width, int height)
{
    const qsizetype frameBytes = static_cast<qsizetype>(width) * height * 4;
    QList<int> reds;
    for (qsizetype offset = 0; offset + frameBytes <= stream.size(); offset += frameBytes) {
        reds.append(static_cast<unsigned char>(stream.at(offset)));
    }
    return reds;
}

QByteArray readFile(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

/// The read end of a FIFO, opened without blocking, so that no case waits for a writer that never comes.
class FifoReader
{
public:
    explicit FifoReader(const QString& fifo)
        : m_fd(::open(QFile::encodeName(fifo).constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC))
    {
    }
    ~FifoReader()
    {
        close();
    }
    FifoReader(const FifoReader&) = delete;
    FifoReader& operator=(const FifoReader&) = delete;

    [[nodiscard]] bool isOpen() const
    {
        return m_fd >= 0;
    }

    void close()
    {
        if (m_fd >= 0) {
            ::close(m_fd);
            m_fd = -1;
        }
    }

    /// Read until the writer closes the FIFO, @p limit bytes arrive, or @p timeoutMs passes. A FIFO reads as empty
    /// also before its writer opens it, so the end counts only after the first byte.
    QByteArray read(qsizetype limit, int timeoutMs)
    {
        QByteArray data;
        QElapsedTimer timer;
        timer.start();
        std::vector<char> buf(65536);
        while (m_fd >= 0 && data.size() < limit && timer.elapsed() < timeoutMs) {
            const std::size_t want = static_cast<std::size_t>(std::min<qsizetype>(65536, limit - data.size()));
            const ssize_t n = ::read(m_fd, buf.data(), want);
            if (n > 0) {
                data.append(buf.data(), n);
            } else if (n == 0 && !data.isEmpty()) {
                break;
            } else if (n == 0) {
                // No writer yet.
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            } else {
                struct pollfd pfd{m_fd, POLLIN, 0};
                (void)::poll(&pfd, 1, 20);
            }
        }
        return data;
    }

private:
    int m_fd = -1;
};

std::uint64_t zeroClock()
{
    // A clock that stays at 0 keeps the writer from repeating the last frame as real time passes.
    return 0;
}

/// The accessibility bus of a desktop without a screen reader. It counts the reads of its state.
class FakeAccessibilityBus : public QDBusVirtualObject
{
public:
    int statusCalls = 0;

    [[nodiscard]] QString introspect(const QString&) const override
    {
        return {};
    }

    bool handleMessage(const QDBusMessage& message, const QDBusConnection& connection) override
    {
        if (message.member() != QLatin1String("GetAll")) {
            return false;
        }
        ++statusCalls;
        const QVariantMap status{{QStringLiteral("ScreenReaderEnabled"), false}, {QStringLiteral("IsEnabled"), false}};
        return connection.send(message.createReply(status));
    }
};

/// The notification server of a desktop, on a connection of its own.
class FakeNotificationServer : public QDBusVirtualObject
{
public:
    ~FakeNotificationServer() override
    {
        QDBusConnection::disconnectFromBus(kConnection);
    }

    [[nodiscard]] bool start()
    {
        QDBusConnection bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, kConnection);
        return bus.registerVirtualObject(QStringLiteral("/org/freedesktop/Notifications"), this)
            && bus.registerService(QStringLiteral("org.freedesktop.Notifications"));
    }

    [[nodiscard]] QString introspect(const QString&) const override
    {
        return {};
    }

    bool handleMessage(const QDBusMessage& message, const QDBusConnection& connection) override
    {
        if (message.member() == QLatin1String("GetCapabilities")) {
            return connection.send(message.createReply(QVariant(QStringList{QStringLiteral("body")})));
        }
        if (message.member() != QLatin1String("Notify")) {
            return false;
        }
        const QVariantList args = message.arguments();
        shown.append(args.value(3).toString() + QLatin1String(" | ") + args.value(4).toString());
        return connection.send(message.createReply(QVariant::fromValue(uint(shown.size()))));
    }

    QStringList shown;

private:
    const QString kConnection = QStringLiteral("notification-server");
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
    void aScreenReaderNeedsTheSessionBusSwitch();
    void notificationsNeedTheSessionBusSwitch();
    void aNotificationWaitsForTheUnlock();
    void animationsStayOnWithTheSwitch();
    void quitAnswersItsCaller();
    void thePlacementSocketIsForItsDisplay();
    void anotherHolderKeepsThePlacementSocket();
    void theLockHoldsOnBothSockets();
    void configReloadReloadsTheEngineSettings();
    void configReloadEndsATemporaryChange();
    void configChangeWhileLockedAppliesAfterUnlock();
    void engineFilesFollowTheRulesOfTheConfigFile();
    void aFileThatTurnsTheWatchOnAppliesAsAWhole();
    void storedMonitorValuesApplyAtTheStart();
    void programsReportTheProjectVersion();
    void recorderRepeatsFramesOnTheGrid();
    void recorderKeepsTheDurationOffTheGrid();
    void recorderKeepsTheDurationWhenTheReaderIsSlow();
    void recorderRepeatsTheLastFrameLive();
    void recorderStartsWithItsReader_data();
    void recorderStartsWithItsReader();
    void recorderStopsWithoutAReader();
    void recorderGivesUpOnAStalledReader();
    void recordStartStreamsTheOutput();
    void recordingEndsOnErrorsAndModeChanges();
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

void TestTestMode::aScreenReaderNeedsTheSessionBusSwitch()
{
    const QString address = privateTestBus();
    if (address.isEmpty()) {
        QFAIL(kNeedsPrivateBus);
    }
    const QString connection = QStringLiteral("accessibility-bus");
    FakeAccessibilityBus fake;
    QDBusConnection bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, connection);
    const auto disconnect = qScopeGuard([&connection] {
        QDBusConnection::disconnectFromBus(connection);
    });
    QVERIFY(bus.registerVirtualObject(QStringLiteral("/org/a11y"), &fake, QDBusConnection::SubPath));
    QVERIFY(bus.registerService(QStringLiteral("org.a11y.Bus")));

    // The check of the placement service sees one that is there.
    QVERIFY(bus.registerService(kPlacementService));
    QVERIFY(placementServiceRegistered());
    QVERIFY(bus.unregisterService(kPlacementService));
    QVERIFY(!placementServiceRegistered());

    const auto engineRuns = [](PhosphorProcess& phosphor) {
        return phosphor.callOn(phosphor.placementSocketPath(), QStringLiteral("placement.status"))
            .object.value(QStringLiteral("running"))
            .toBool();
    };
    {
        PhosphorProcess phosphor;
        QVERIFY(phosphor.isValid());
        phosphor.usePrivateBus(address);
        QVERIFY2(phosphor.start({}), phosphor.readStderr().constData());
        QVERIFY(engineRuns(phosphor));
        QTest::qWait(300);
        QCOMPARE(fake.statusCalls, 0);
        QVERIFY(!placementServiceRegistered());
    }
    {
        PhosphorProcess phosphor;
        QVERIFY(phosphor.isValid());
        phosphor.usePrivateBus(address);
        QVERIFY2(phosphor.start({QStringLiteral("--session-bus")}), phosphor.readStderr().constData());
        // Phosphor asks on this bus whether a screen reader runs.
        QTRY_VERIFY_WITH_TIMEOUT(fake.statusCalls > 0, kLimitMs);
        QVERIFY(engineRuns(phosphor));
        QVERIFY(!placementServiceRegistered());
    }
}

void TestTestMode::notificationsNeedTheSessionBusSwitch()
{
    const QString address = privateTestBus();
    if (address.isEmpty()) {
        QFAIL(kNeedsPrivateBus);
    }
    FakeNotificationServer server;
    QVERIFY(server.start());
    {
        PhosphorProcess phosphor;
        QVERIFY(phosphor.isValid());
        QVERIFY(phosphor.writeFaultyEngineFile());
        phosphor.usePrivateBus(address);
        QVERIFY2(phosphor.start({}), phosphor.readStderr().constData());
        QVERIFY(phosphor.waitForStderr("a comma is missing"));
        QTest::qWait(500);
        QCOMPARE(server.shown, QStringList());
    }
    {
        PhosphorProcess phosphor;
        QVERIFY(phosphor.isValid());
        QVERIFY(phosphor.writeFaultyEngineFile());
        phosphor.usePrivateBus(address);
        QVERIFY2(phosphor.start({QStringLiteral("--session-bus")}), phosphor.readStderr().constData());
        QTRY_COMPARE_WITH_TIMEOUT(server.shown, QStringList{kFaultyEngineFileMessage}, kLimitMs);
    }
}

void TestTestMode::aNotificationWaitsForTheUnlock()
{
    const QString address = privateTestBus();
    if (address.isEmpty()) {
        QFAIL(kNeedsPrivateBus);
    }
    PhosphorProcess phosphor;
    QVERIFY(phosphor.isValid());
    QVERIFY(phosphor.writeFaultyEngineFile());
    phosphor.usePrivateBus(address);
    QVERIFY2(phosphor.start({QStringLiteral("--session-bus"), QStringLiteral("--null-rhi")}),
             phosphor.readStderr().constData());
    // The engine tells the mistake before the lock, and no server is there.
    QVERIFY(phosphor.waitForStderr("a comma is missing"));
    QTest::qWait(200);
    LockClient locker(phosphor.waylandSocketPath());
    QVERIFY(locker.lock());
    FakeNotificationServer server;
    QVERIFY(server.start());
    QTest::qWait(1000);
    QCOMPARE(server.shown, QStringList());
    QVERIFY(locker.unlock());
    QTRY_COMPARE_WITH_TIMEOUT(server.shown, QStringList{kFaultyEngineFileMessage}, kLimitMs);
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

// The call ends the event loop that writes its reply.
void TestTestMode::quitAnswersItsCaller()
{
    PhosphorProcess phosphor;
    QVERIFY(phosphor.isValid());
    QVERIFY2(phosphor.start({}), phosphor.readStderr().constData());
    const CallResult quit = phosphor.call(QStringLiteral("session.quit"), {QStringLiteral("confirm=true")});
    QVERIFY2(quit.exitCode == 0, quit.stderrText.constData());
    QCOMPARE(quit.text, QByteArrayLiteral("true"));
    QVERIFY(phosphor.waitForExit());
}

void TestTestMode::thePlacementSocketIsForItsDisplay()
{
    PhosphorProcess phosphor;
    QVERIFY(phosphor.isValid());
    // The display that Phosphor runs in has another placement engine.
    phosphor.env().insert(QStringLiteral("WAYLAND_DISPLAY"), QStringLiteral("wayland-outer"));
    QVERIFY(phosphor.writeTellingLockCommand());
    QVERIFY2(phosphor.start({}), phosphor.readStderr().constData());
    const QString socket = phosphor.placementSocketPath();
    QVERIFY(QFileInfo::exists(socket));
    QVERIFY(!QFileInfo::exists(phosphor.runtimeDir() + QStringLiteral("/phosphor-placement-wayland-outer.sock")));
    QVERIFY(
        phosphor.callOn(socket, QStringLiteral("placement.status")).object.value(QStringLiteral("running")).toBool());
    // The targets of the compositor are only on its own socket.
    QVERIFY(phosphor.callOn(socket, QStringLiteral("session.status")).exitCode != 0);
    QCOMPARE(phosphor.call(QStringLiteral("session.status")).exitCode, 0);
    QCOMPARE(phosphor.placementSocketOfAProgram(), socket);
    phosphor.stop();
    QVERIFY(!QFileInfo::exists(socket));
}

/// main.cpp gives each router its access check. The tests of the contract make their own routers.
void TestTestMode::theLockHoldsOnBothSockets()
{
    PhosphorProcess phosphor;
    QVERIFY(phosphor.isValid());
    QVERIFY2(phosphor.start({}), phosphor.readStderr().constData());
    const std::array calls{
        std::pair{phosphor.ipcSocketPath(), QStringLiteral("config.list")},
        std::pair{phosphor.ipcSocketPath(), QStringLiteral("settings.runningWindows")},
        std::pair{phosphor.placementSocketPath(), QStringLiteral("settings.runningWindows")},
    };
    const auto isRefused = [&phosphor](const std::pair<QString, QString>& call) {
        return phosphor.callOn(call.first, call.second).stderrText.contains("SESSION_LOCKED");
    };
    for (const auto& call : calls) {
        QVERIFY2(!isRefused(call), qPrintable(call.second));
    }
    LockClient locker(phosphor.waylandSocketPath());
    QVERIFY(locker.lock());
    for (const auto& call : calls) {
        QVERIFY2(isRefused(call), qPrintable(call.first + QLatin1Char(' ') + call.second));
    }
    QVERIFY(locker.unlock());
    for (const auto& call : calls) {
        QVERIFY2(!isRefused(call), qPrintable(call.second));
    }
}

void TestTestMode::anotherHolderKeepsThePlacementSocket()
{
    PhosphorProcess first;
    QVERIFY(first.isValid());
    first.env().insert(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET"), first.runtimeDir() + QStringLiteral("/role.sock"));
    QVERIFY2(first.start({}), first.readStderr().constData());
    const QString socket = first.env().value(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET"));
    QVERIFY(QFileInfo::exists(socket));
    QVERIFY(!QFileInfo::exists(first.placementSocketPath()));

    PhosphorProcess second;
    QVERIFY(second.isValid());
    second.env().insert(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET"), socket);
    QVERIFY(second.writeTellingLockCommand());
    // Two outputs tell it apart from the first one.
    QVERIFY2(second.start({QStringLiteral("--output"), QStringLiteral("160x120+160,0")}),
             second.readStderr().constData());
    // It says so, and works without it.
    QVERIFY(second.call(QStringLiteral("placement.status")).object.value(QStringLiteral("running")).toBool());
    QVERIFY(second.waitForStderr("placement socket"));
    const auto screensOn = [&first](const QString& path) {
        return first.callOn(path, QStringLiteral("placement.status"))
            .object.value(QStringLiteral("screens"))
            .toArray()
            .size();
    };
    QCOMPARE(screensOn(second.ipcSocketPath()), 2);
    QCOMPARE(screensOn(socket), 1);
    // Its programs do not get the socket of the other one.
    QCOMPARE(second.placementSocketOfAProgram(), QString());
    second.stop();
    QCOMPARE(screensOn(socket), 1);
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

void TestTestMode::engineFilesFollowTheRulesOfTheConfigFile()
{
    PhosphorProcess phosphor;
    QVERIFY(phosphor.isValid());
    const QString configDir = phosphor.configHome() + QStringLiteral("/phosphor");
    const QString engineDir = phosphor.configHome() + QStringLiteral("/phosphor-works/phosphor");
    QVERIFY(QDir().mkpath(configDir));
    QVERIFY(QDir().mkpath(engineDir));
    const auto write = [](const QString& path, const QByteArray& json) {
        QSaveFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(json) == json.size() && file.commit();
    };
    const auto writeWatch = [&](bool on) {
        return write(configDir + QStringLiteral("/config.json"),
                     on ? "{\"configWatchReload\":true}" : "{\"configWatchReload\":false}");
    };
    const auto writeTiling = [&](bool on) {
        return write(engineDir + QStringLiteral("/config.json"),
                     on ? "{\"Snapping\":{\"Enabled\":false},\"Tiling\":{\"Enabled\":true}}"
                        : "{\"Snapping\":{\"Enabled\":false},\"Tiling\":{\"Enabled\":false}}");
    };
    const auto tiles = [&phosphor]() {
        return phosphor.call(QStringLiteral("placement.status")).object.value(QStringLiteral("tilingEnabled")).toBool();
    };
    // The change stays away for longer than the delay of a reload.
    const auto staysOff = [&tiles]() {
        QTest::qWait(1000);
        return !tiles();
    };
    QVERIFY(writeWatch(false));
    QVERIFY(writeTiling(false));
    QVERIFY2(phosphor.start({QStringLiteral("--null-rhi")}), phosphor.readStderr().constData());
    QVERIFY(!tiles());

    // Without the watch, only a reload reads the engine files.
    QVERIFY(writeTiling(true));
    QVERIFY(staysOff());
    QCOMPARE(phosphor.call(QStringLiteral("config.reload")).exitCode, 0);
    QVERIFY(tiles());
    QVERIFY(writeTiling(false));
    QCOMPARE(phosphor.call(QStringLiteral("config.reloadEngine")).exitCode, 0);
    QVERIFY(!tiles());
    QVERIFY(writeTiling(true));
    QCOMPARE(phosphor.call(QStringLiteral("config.reloadEngine")).exitCode, 0);
    QVERIFY(tiles());

    // The switch itself applies without a reload, and then the watch works.
    QVERIFY(writeWatch(true));
    QTRY_VERIFY_WITH_TIMEOUT(
        phosphor.call(QStringLiteral("config.diagnostics")).object.value(QStringLiteral("configWatchReload")).toBool(),
        kLimitMs);
    QVERIFY(writeTiling(false));
    QTRY_VERIFY_WITH_TIMEOUT(!tiles(), kLimitMs);

    // A locked session keeps its windows, and the unlock applies the change.
    LockClient client(phosphor.waylandSocketPath());
    QVERIFY(client.lock());
    QVERIFY(writeTiling(true));
    QVERIFY(staysOff());
    QVERIFY(client.unlock());
    QTRY_VERIFY_WITH_TIMEOUT(tiles(), kLimitMs);
}

void TestTestMode::aFileThatTurnsTheWatchOnAppliesAsAWhole()
{
    PhosphorProcess phosphor;
    QVERIFY(phosphor.isValid());
    const QString configDir = phosphor.configHome() + QStringLiteral("/phosphor");
    QVERIFY(QDir().mkpath(configDir));
    const auto write = [&configDir](const QByteArray& text) {
        QSaveFile file(configDir + QStringLiteral("/config.json"));
        return file.open(QIODevice::WriteOnly) && file.write(text) == text.size() && file.commit();
    };
    const auto height = [&phosphor]() {
        return phosphor.call(QStringLiteral("config.list"))
            .object.value(QStringLiteral("decorations"))
            .toObject()
            .value(QStringLiteral("titleBarHeight"))
            .toInt();
    };
    // The height stays for longer than the delay of a reload.
    const auto staysAt = [&height](int expected) {
        QTest::qWait(1000);
        return height() == expected;
    };
    QVERIFY(write(R"({"configWatchReload": false, "decorations": {"titleBarHeight": 32}})"));
    QVERIFY2(phosphor.start({QStringLiteral("--null-rhi")}), phosphor.readStderr().constData());
    QCOMPARE(height(), 32);

    // While it is off, a save of another setting applies only with a reload.
    QVERIFY(write(R"({"configWatchReload": false, "decorations": {"titleBarHeight": 34}})"));
    QVERIFY(staysAt(32));
    QCOMPARE(phosphor.call(QStringLiteral("config.reload")).exitCode, 0);
    QCOMPARE(height(), 34);

    // A file with a syntax mistake waits until it is good. Then all of it applies.
    QVERIFY(write(R"({"configWatchReload": true, "decorations": {"titleBarHeight": 36})"));
    QVERIFY(staysAt(34));
    QVERIFY(write(R"({"configWatchReload": true, "decorations": {"titleBarHeight": 36}})"));
    QTRY_COMPARE_WITH_TIMEOUT(height(), 36, kLimitMs);
    QVERIFY(write(R"({"configWatchReload": true, "decorations": {"titleBarHeight": 38}})"));
    QTRY_COMPARE_WITH_TIMEOUT(height(), 38, kLimitMs);
}

void TestTestMode::configChangeWhileLockedAppliesAfterUnlock()
{
    PhosphorProcess phosphor;
    QVERIFY(phosphor.isValid());
    const QString configDir = phosphor.configHome() + QStringLiteral("/phosphor");
    QVERIFY(QDir().mkpath(configDir));
    // Different lengths, so that the size alone tells the versions apart.
    const auto writeConfig = [&configDir](int titleBarHeight) {
        QSaveFile file(configDir + QStringLiteral("/config.json"));
        const QByteArray json = "{\"decorations\":{\"titleBarHeight\":" + QByteArray::number(titleBarHeight) + "}"
            + QByteArray(titleBarHeight - 30, ' ') + "}";
        return file.open(QIODevice::WriteOnly) && file.write(json) == json.size() && file.commit();
    };
    const auto titleBarHeight = [&phosphor]() {
        return phosphor.call(QStringLiteral("config.list"))
            .object.value(QStringLiteral("decorations"))
            .toObject()
            .value(QStringLiteral("titleBarHeight"))
            .toInt();
    };
    const auto isLocked = [&phosphor]() {
        return phosphor.call(QStringLiteral("session.status")).object.value(QStringLiteral("locked")).toBool();
    };

    QVERIFY(writeConfig(32));
    QVERIFY2(phosphor.start({QStringLiteral("--null-rhi")}), phosphor.readStderr().constData());
    QCOMPARE(titleBarHeight(), 32);
    // An event tells of a reload also while the session is locked, when config.list does not work.
    QProcess events;
    events.setProcessEnvironment(phosphor.env());
    events.start(QStringLiteral(PHOSPHORCTL_BINARY_PATH),
                 {QStringLiteral("--socket"), phosphor.ipcSocketPath(), QStringLiteral("subscribe"),
                  QStringLiteral("config.reloaded")});
    QVERIFY(events.waitForStarted(kLimitMs));
    const auto stopEvents = qScopeGuard([&events]() {
        events.kill();
        events.waitForFinished(2000);
    });
    // The subscription is there when a reload gives an event.
    const auto reloadGivesAnEvent = [&]() {
        (void)phosphor.call(QStringLiteral("config.reload"));
        return events.waitForReadyRead(200);
    };
    QTRY_VERIFY_WITH_TIMEOUT(reloadGivesAnEvent(), kLimitMs);
    // While unlocked, the watcher applies a change.
    QVERIFY(writeConfig(40));
    QTRY_COMPARE_WITH_TIMEOUT(titleBarHeight(), 40, kLimitMs);

    LockClient locker(phosphor.waylandSocketPath());
    QVERIFY(locker.lock());
    QVERIFY(isLocked());
    // Nobody reads the configuration while the session is locked.
    const CallResult refused = phosphor.call(QStringLiteral("config.list"));
    QVERIFY(refused.exitCode != 0);
    QVERIFY2(refused.stderrText.contains("The session is locked"), refused.stderrText.constData());
    QTest::qWait(200);
    (void)events.readAllStandardOutput();
    QVERIFY(writeConfig(44));
    // Longer than the 150 ms that the watcher waits after a change.
    QTest::qWait(600);
    const QByteArray whileLocked = events.readAllStandardOutput();
    QVERIFY2(whileLocked.isEmpty(), whileLocked.constData());

    QVERIFY(locker.unlock());
    QVERIFY(!isLocked());
    QTRY_COMPARE_WITH_TIMEOUT(titleBarHeight(), 44, kLimitMs);
    QTRY_VERIFY_WITH_TIMEOUT(events.bytesAvailable() > 0, kLimitMs);
}

void TestTestMode::storedMonitorValuesApplyAtTheStart()
{
    PhosphorProcess phosphor;
    QVERIFY(phosphor.isValid());
    QVERIFY(phosphor.start({}));
    const QJsonObject output = phosphor.listOutputs().at(0).toObject();
    QVERIFY(!output.isEmpty());
    phosphor.stop();
    const auto text = [&output](QLatin1StringView field) {
        return output.value(field).toString().toStdString();
    };
    const QString path = phosphor.stateHome() + QStringLiteral("/phosphor-works/phosphor/outputs.json");
    Phosphor::StoredOutputProfile profile;
    profile.monitorSetKey = Phosphor::OutputConfigStore::makeMonitorSetKey({Phosphor::OutputIdentity{
        .name = text(QLatin1StringView("name")),
        .make = text(QLatin1StringView("make")),
        .model = text(QLatin1StringView("model")),
        .serial = text(QLatin1StringView("serial")),
    }});
    profile.outputs = {{.name = text(QLatin1StringView("name")),
                        .width = 320,
                        .height = 240,
                        .refreshMilliHz = 60000,
                        .mirrorOf = {},
                        .scale = 2.0}};
    Phosphor::OutputConfigStore store;
    store.setPath(path.toStdString());
    store.setProfile(profile);
    QVERIFY(store.save());

    QVERIFY(phosphor.start({}));
    const QJsonObject stored = phosphor.listOutputs().at(0).toObject();
    QCOMPARE(stored.value(QLatin1String("pixelWidth")).toInt(), 320);
    QCOMPARE(stored.value(QLatin1String("scale")).toDouble(), 2.0);
}

void TestTestMode::programsReportTheProjectVersion()
{
    const QString version = QStringLiteral(PHOSPHOR_PROJECT_VERSION);
    for (const QString& program : {QStringLiteral(PHOSPHOR_BINARY_PATH), QStringLiteral(PHOSPHORCTL_BINARY_PATH)}) {
        QProcess process;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
        process.setProcessEnvironment(env);
        process.start(program, {QStringLiteral("--version")});
        QVERIFY2(process.waitForFinished(kLimitMs), qPrintable(program));
        QCOMPARE(process.exitCode(), 0);
        const QString output = QString::fromUtf8(process.readAllStandardOutput()).trimmed();
        QVERIFY2(output.endsWith(QLatin1Char(' ') + version), qPrintable(output));
    }

    PhosphorProcess phosphor;
    QVERIFY(phosphor.isValid());
    QVERIFY2(phosphor.start({QStringLiteral("--null-rhi")}), phosphor.readStderr().constData());
    const QJsonObject status = phosphor.call(QStringLiteral("session.status")).object;
    QCOMPARE(status.value(QStringLiteral("version")).toString(), version);
}

void TestTestMode::configReloadEndsATemporaryChange()
{
    PhosphorProcess phosphor;
    QVERIFY(phosphor.isValid());
    QVERIFY2(phosphor.start({QStringLiteral("--animations")}), phosphor.readStderr().constData());
    const auto animates = [&phosphor]() -> std::optional<bool> {
        const QJsonValue value =
            phosphor.call(QStringLiteral("effects.status")).object.value(QStringLiteral("animationsEnabled"));
        return value.isBool() ? std::optional(value.toBool()) : std::nullopt;
    };
    QCOMPARE(animates(), std::optional(true));
    // A change of only the running state ends at the reload.
    const CallResult set = phosphor.call(QStringLiteral("effects.setAnimations"), {QStringLiteral("enabled=false")});
    QVERIFY2(set.exitCode == 0, set.stderrText.constData());
    QCOMPARE(animates(), std::optional(false));
    QCOMPARE(phosphor.call(QStringLiteral("config.reload")).exitCode, 0);
    QCOMPARE(animates(), std::optional(true));
}

void TestTestMode::recorderRepeatsFramesOnTheGrid()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("frames.rgba"));
    constexpr std::uint64_t kPeriod = 10'000'000; // 100 Hz
    OutputRecorder recorder(path, 4, 2, kPeriod, 8, &zeroClock);
    recorder.start();
    recorder.pushFrame(solidImage(4, 2, qRgb(10, 0, 0)), 0);
    recorder.pushFrame(solidImage(4, 2, qRgb(20, 0, 0)), 30'000'000); // Slot 3
    recorder.pushFrame(solidImage(4, 2, qRgb(30, 0, 0)), 34'000'000); // Slot 3 too: it replaces the one before
    recorder.pushFrame(solidImage(8, 8, qRgb(99, 0, 0)), 40'000'000); // Another size: ignored
    const OutputRecorder::Stats stats = recorder.finish(64'000'000); // Slot 6
    QVERIFY2(stats.error.isEmpty(), qPrintable(stats.error));
    QCOMPARE(stats.framesPresented, std::uint64_t{3});
    QCOMPARE(stats.framesWritten, std::uint64_t{6});
    QCOMPARE(stats.framesDropped, std::uint64_t{0});
    QCOMPARE(stats.bytesWritten, std::uint64_t{6 * 4 * 2 * 4});
    QCOMPARE(frameReds(readFile(path), 4, 2), (QList<int>{10, 10, 10, 30, 30, 30}));
}

void TestTestMode::recorderKeepsTheDurationOffTheGrid()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("frames.rgba"));
    constexpr std::uint64_t kPeriod = 10'000'000;
    OutputRecorder recorder(path, 2, 2, kPeriod, 64, &zeroClock);
    recorder.start();
    // A frame every 1.5 periods, and some closer than half a period. Rounding each interval on its own would give
    // 2 periods for each 1.5 and none for each short one.
    std::uint64_t t = 0;
    for (int i = 0; i < 20; ++i) {
        recorder.pushFrame(solidImage(2, 2, qRgb(i, 0, 0)), t);
        t += (i % 4 == 3) ? 4'000'000 : 15'000'000;
    }
    const std::uint64_t endNs = t;
    const OutputRecorder::Stats stats = recorder.finish(endNs);
    QVERIFY2(stats.error.isEmpty(), qPrintable(stats.error));
    QCOMPARE(stats.framesWritten, (endNs + kPeriod / 2) / kPeriod);
}

void TestTestMode::recorderKeepsTheDurationWhenTheReaderIsSlow()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString fifo = dir.filePath(QStringLiteral("frames.fifo"));
    QVERIFY(::mkfifo(QFile::encodeName(fifo).constData(), 0600) == 0);
    FifoReader reader(fifo);
    QVERIFY(reader.isOpen());
    // One frame (256 KiB) is more than the pipe holds, so the writer waits for the reader.
    constexpr int kSide = 256;
    constexpr std::uint64_t kPeriod = 1'000'000;
    OutputRecorder recorder(fifo, kSide, kSide, kPeriod, /*maxQueuedFrames=*/2, &zeroClock);
    recorder.start();
    for (int i = 0; i < 20; ++i) {
        recorder.pushFrame(solidImage(kSide, kSide, qRgb(i, 0, 0)), static_cast<std::uint64_t>(i) * kPeriod);
    }
    QByteArray stream;
    std::thread readerThread([&stream, &reader]() {
        stream = reader.read(std::numeric_limits<qsizetype>::max(), 20000);
    });
    const OutputRecorder::Stats stats = recorder.finish(20 * kPeriod, std::chrono::milliseconds(20000));
    readerThread.join();
    QVERIFY2(stats.error.isEmpty(), qPrintable(stats.error));
    QVERIFY(stats.framesDropped > 0);
    // 20 periods from the first frame to the end: the frames before dropped ones fill their slots.
    QCOMPARE(stats.framesWritten, std::uint64_t{20});
    const QList<int> reds = frameReds(stream, kSide, kSide);
    QCOMPARE(reds.size(), 20);
    QCOMPARE(reds.first(), 0);
}

void TestTestMode::recorderRepeatsTheLastFrameLive()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("frames.rgba"));
    constexpr std::uint64_t kPeriod = 10'000'000;
    OutputRecorder recorder(path, 2, 2, kPeriod);
    const auto nowNs = []() {
        struct timespec ts{};
        ::clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ULL + static_cast<std::uint64_t>(ts.tv_nsec);
    };
    recorder.start();
    const std::uint64_t startNs = nowNs();
    recorder.pushFrame(solidImage(2, 2, qRgb(1, 0, 0)), startNs);
    // With no new frame, the writer keeps up with real time, OutputRecorder::kLiveDelayNs behind it. So the tail
    // that finish() writes stays short, however long the screen stays the same.
    QTest::qWait(700);
    const qint64 sizeBeforeStop = QFileInfo(path).size();
    const std::uint64_t endNs = nowNs();
    const OutputRecorder::Stats stats = recorder.finish(endNs);
    QVERIFY2(stats.error.isEmpty(), qPrintable(stats.error));
    QVERIFY2(sizeBeforeStop >= 2 * 2 * 4 * 30,
             qPrintable(QStringLiteral("%1 bytes before the stop").arg(sizeBeforeStop)));
    const std::uint64_t expected = (endNs - startNs + kPeriod / 2) / kPeriod;
    QVERIFY2(stats.framesWritten + 1 >= expected && stats.framesWritten <= expected + 1,
             qPrintable(QStringLiteral("%1 frames, expected %2").arg(stats.framesWritten).arg(expected)));
}

void TestTestMode::recorderStartsWithItsReader_data()
{
    QTest::addColumn<bool>("imageBeforeReader");
    QTest::newRow("images before the reader") << true;
    QTest::newRow("no image before the reader") << false;
}

void TestTestMode::recorderStartsWithItsReader()
{
    QFETCH(const bool, imageBeforeReader);
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString fifo = dir.filePath(QStringLiteral("frames.fifo"));
    QVERIFY(::mkfifo(QFile::encodeName(fifo).constData(), 0600) == 0);
    constexpr std::uint64_t kPeriod = 1'000'000;
    // The reader opens the FIFO after 1000 periods. The writer reads the clock only after that.
    std::atomic<int> clockReads{0};
    OutputRecorder recorder(fifo, 2, 2, kPeriod, 64, [&clockReads]() {
        ++clockReads;
        return 1000 * kPeriod;
    });
    const auto pushBefore = [&](int from, int to) {
        for (int i = from; imageBeforeReader && i < to; ++i) {
            recorder.pushFrame(solidImage(2, 2, qRgb(i, 0, 0)), static_cast<std::uint64_t>(i) * kPeriod);
        }
    };
    // Some images come before the writer looks for a reader, and some after that. The newest one counts.
    pushBefore(0, 10);
    recorder.start();
    QTRY_VERIFY_WITH_TIMEOUT(recorder.waitsForReader(), 10000);
    pushBefore(10, 20);
    QCOMPARE(clockReads.load(), 0);
    FifoReader reader(fifo);
    QVERIFY(reader.isOpen());
    QTRY_VERIFY_WITH_TIMEOUT(clockReads > 0, 10000);
    if (!imageBeforeReader) {
        // The output presented this image before the reader came, but its read-back is late.
        recorder.pushFrame(solidImage(2, 2, qRgb(19, 0, 0)), 10 * kPeriod);
    }
    recorder.pushFrame(solidImage(2, 2, qRgb(50, 0, 0)), 1002 * kPeriod);
    const OutputRecorder::Stats stats = recorder.finish(1005 * kPeriod);
    QVERIFY2(stats.error.isEmpty(), qPrintable(stats.error));
    QCOMPARE(stats.framesPresented, imageBeforeReader ? std::uint64_t{21} : std::uint64_t{2});
    QCOMPARE(stats.framesDropped, std::uint64_t{0});
    QCOMPARE(frameReds(reader.read(std::numeric_limits<qsizetype>::max(), 10000), 2, 2),
             (QList<int>{19, 19, 50, 50, 50}));
}

void TestTestMode::recorderStopsWithoutAReader()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString fifo = dir.filePath(QStringLiteral("frames.fifo"));
    QVERIFY(::mkfifo(QFile::encodeName(fifo).constData(), 0600) == 0);
    {
        OutputRecorder recorder(fifo, 4, 4, 1'000'000);
        recorder.start();
        recorder.pushFrame(solidImage(4, 4, qRgb(1, 2, 3)), 0);
        QElapsedTimer timer;
        timer.start();
        const OutputRecorder::Stats stats = recorder.finish(5'000'000);
        QVERIFY(timer.elapsed() < 5000);
        QVERIFY2(stats.error.contains(QLatin1String("no reader")), qPrintable(stats.error));
        QCOMPARE(stats.framesWritten, std::uint64_t{0});
        QVERIFY(recorder.failed());
    }

    // A reader that goes away ends the stream with an error, not with SIGPIPE.
    FifoReader reader(fifo);
    QVERIFY(reader.isOpen());
    OutputRecorder gone(fifo, 64, 64, 1'000'000, 8, &zeroClock);
    gone.start();
    gone.pushFrame(solidImage(64, 64, qRgb(0, 0, 0)), 0);
    gone.pushFrame(solidImage(64, 64, qRgb(1, 0, 0)), 1'000'000);
    // The first frame arrives, so the writer has the FIFO open.
    QCOMPARE(reader.read(64 * 64 * 4, 10000).size(), 64 * 64 * 4);
    reader.close();
    for (int i = 2; i < 6; ++i) {
        gone.pushFrame(solidImage(64, 64, qRgb(i, 0, 0)), static_cast<std::uint64_t>(i) * 1'000'000);
    }
    QTRY_VERIFY_WITH_TIMEOUT(gone.failed(), 10000);
    const OutputRecorder::Stats goneStats = gone.finish(10'000'000);
    QVERIFY2(goneStats.error.contains(QLatin1String("cannot write")), qPrintable(goneStats.error));
}

void TestTestMode::recorderGivesUpOnAStalledReader()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString fifo = dir.filePath(QStringLiteral("frames.fifo"));
    QVERIFY(::mkfifo(QFile::encodeName(fifo).constData(), 0600) == 0);
    // The reader keeps the FIFO open but reads nothing.
    FifoReader reader(fifo);
    QVERIFY(reader.isOpen());
    constexpr int kSide = 256;
    OutputRecorder recorder(fifo, kSide, kSide, 1'000'000, 8, &zeroClock);
    recorder.start();
    for (int i = 0; i < 3; ++i) {
        recorder.pushFrame(solidImage(kSide, kSide, qRgb(i, 0, 0)), static_cast<std::uint64_t>(i) * 1'000'000);
    }
    std::atomic<bool> finished{false};
    OutputRecorder::Stats stats;
    QElapsedTimer timer;
    timer.start();
    std::thread stopper([&]() {
        stats = recorder.finish(1'000'000'000, std::chrono::milliseconds(300));
        finished = true;
    });
    while (!finished && timer.elapsed() < 10000) {
        QTest::qWait(20);
    }
    const bool finishedInTime = finished;
    if (!finishedInTime) {
        reader.close(); // The writer gets EPIPE, so the thread ends and the case fails cleanly.
    }
    stopper.join();
    QVERIFY2(finishedInTime, "finish() waited for a reader that reads nothing");
    QVERIFY2(stats.error.contains(QLatin1String("stop deadline")), qPrintable(stats.error));
}

void TestTestMode::recordStartStreamsTheOutput()
{
    PhosphorProcess phosphor;
    QVERIFY(phosphor.isValid());
    QVERIFY2(phosphor.start({}), phosphor.readStderr().constData());
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("out.rgba"));

    // The background fades in after the start. Wait until the screen stays the same.
    const auto captureHash = [&phosphor]() {
        return phosphor.call(QStringLiteral("test.capture")).object.value(QStringLiteral("sha256")).toString();
    };
    QString settledHash = captureHash();
    const auto settles = [&]() {
        QTest::qWait(200);
        const QString before = std::exchange(settledHash, captureHash());
        return !settledHash.isEmpty() && settledHash == before;
    };
    QVERIFY2(QTest::qWaitFor(settles, kLimitMs), "the screen did not settle");

    const CallResult relative =
        phosphor.call(QStringLiteral("test.recordStart"), {QStringLiteral("output="), QStringLiteral("path=out.rgba")});
    QVERIFY(relative.exitCode != 0);
    QVERIFY2(relative.stderrText.contains("must be absolute"), relative.stderrText.constData());

    const QStringList startArgs{QStringLiteral("output="), QStringLiteral("path=") + path};
    QElapsedTimer sinceStart;
    sinceStart.start();
    const QJsonObject started = phosphor.call(QStringLiteral("test.recordStart"), startArgs).object;
    QVERIFY2(started.value(QStringLiteral("ok")).toBool(), QJsonDocument(started).toJson().constData());
    const int width = started.value(QStringLiteral("width")).toInt();
    const int height = started.value(QStringLiteral("height")).toInt();
    QCOMPARE(QSize(width, height), QSize(160, 120));
    QCOMPARE(started.value(QStringLiteral("pixelFormat")).toString(), QStringLiteral("rgba"));
    const double frameRate = started.value(QStringLiteral("frameRate")).toDouble();
    QVERIFY(frameRate > 0.0);

    // A second recording of the same output is refused.
    const CallResult again = phosphor.call(QStringLiteral("test.recordStart"), startArgs);
    QVERIFY(again.exitCode != 0);
    QVERIFY2(again.stderrText.contains("recording already"), again.stderrText.constData());

    // The first frame can be late, so the stream is between these two times long.
    QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(path).size() > 0, kLimitMs);
    QElapsedTimer sinceFirstFrame;
    sinceFirstFrame.start();
    QTest::qWait(500);
    const double shortest = static_cast<double>(sinceFirstFrame.elapsed()) / 1000.0;
    const QJsonObject stopped = phosphor.call(QStringLiteral("test.recordStop")).object;
    const double longest = static_cast<double>(sinceStart.elapsed()) / 1000.0;
    QVERIFY2(stopped.value(QStringLiteral("ok")).toBool(), QJsonDocument(stopped).toJson().constData());
    QCOMPARE(stopped.value(QStringLiteral("output")).toString(), QStringLiteral("HEADLESS-1"));

    // The stream has one frame for each refresh period, also while nothing changes on the screen.
    const auto written = static_cast<qint64>(stopped.value(QStringLiteral("framesWritten")).toDouble());
    const double fewest = shortest * frameRate - 2.0;
    const double most = longest * frameRate + 2.0;
    QVERIFY2(written >= static_cast<qint64>(fewest) && written <= static_cast<qint64>(most),
             qPrintable(QStringLiteral("frames %1, expected %2 to %3").arg(written).arg(fewest).arg(most)));
    const QByteArray stream = readFile(path);
    QCOMPARE(stream.size(), written * width * height * 4);
    QCOMPARE(static_cast<qint64>(stopped.value(QStringLiteral("bytesWritten")).toDouble()), stream.size());

    // The screen did not change, so the first and the last frame are the picture that test.capture reads.
    const QString capturedHash = captureHash();
    QCOMPARE(capturedHash, settledHash);
    const qsizetype frameBytes = static_cast<qsizetype>(width) * height * 4;
    QCOMPARE(
        QString::fromLatin1(QCryptographicHash::hash(stream.first(frameBytes), QCryptographicHash::Sha256).toHex()),
        capturedHash);
    QCOMPARE(QString::fromLatin1(QCryptographicHash::hash(stream.last(frameBytes), QCryptographicHash::Sha256).toHex()),
             capturedHash);

    // Nothing records any more.
    const CallResult none = phosphor.call(QStringLiteral("test.recordStop"));
    QVERIFY(none.exitCode != 0);
    QVERIFY2(none.stderrText.contains("No single recording"), none.stderrText.constData());
}

void TestTestMode::recordingEndsOnErrorsAndModeChanges()
{
    PhosphorProcess phosphor;
    QVERIFY(phosphor.isValid());
    QVERIFY2(phosphor.start({}), phosphor.readStderr().constData());
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // A stream that cannot open ends at once. Its totals wait for recordStop, and the output can record again.
    const QString badPath = dir.filePath(QStringLiteral("no-such-dir/out.rgba"));
    QVERIFY(phosphor
                .call(QStringLiteral("test.recordStart"),
                      {QStringLiteral("output=HEADLESS-1"), QStringLiteral("path=") + badPath})
                .object.value(QStringLiteral("ok"))
                .toBool());
    QTest::qWait(300);
    const CallResult failed = phosphor.call(QStringLiteral("test.recordStop"), {QStringLiteral("output=HEADLESS-1")});
    QVERIFY(failed.exitCode != 0);
    QVERIFY2(failed.stderrText.contains("cannot open"), failed.stderrText.constData());
    QVERIFY2(failed.stderrText.contains("WRITE_FAILED") && failed.stderrText.contains("framesWritten"),
             failed.stderrText.constData());

    // A failed stream stops at once, so the output can record again before recordStop collects the totals.
    QVERIFY(phosphor
                .call(QStringLiteral("test.recordStart"),
                      {QStringLiteral("output=HEADLESS-1"), QStringLiteral("path=") + badPath})
                .object.value(QStringLiteral("ok"))
                .toBool());

    // A mode change ends the stream, because a raw stream has one frame size. The failed stream ends with the next
    // frame, and the output refuses a new one until then.
    const QString path = dir.filePath(QStringLiteral("out.rgba"));
    CallResult started;
    const auto starts = [&]() {
        started = phosphor.call(QStringLiteral("test.recordStart"),
                                {QStringLiteral("output=HEADLESS-1"), QStringLiteral("path=") + path});
        return started.object.value(QStringLiteral("ok")).toBool();
    };
    QVERIFY2(QTest::qWaitFor(starts, kLimitMs), started.stderrText.constData());
    QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(path).size() > 0, kLimitMs);
    QCOMPARE(phosphor
                 .call(QStringLiteral("outputs.setMode"),
                       {QStringLiteral("output=HEADLESS-1"), QStringLiteral("width=200"), QStringLiteral("height=150"),
                        QStringLiteral("refreshMilliHz=60000")})
                 .exitCode,
             0);
    QTest::qWait(300);
    const CallResult ended = phosphor.call(QStringLiteral("test.recordStop"));
    QVERIFY(ended.exitCode != 0);
    QVERIFY2(ended.stderrText.contains("changed its mode"), ended.stderrText.constData());
    QVERIFY2(ended.stderrText.contains("WRITE_FAILED") && ended.stderrText.contains("framesWritten"),
             ended.stderrText.constData());
    const qint64 size = QFileInfo(path).size();
    QVERIFY(size > 0);
    QCOMPARE(size % (160 * 120 * 4), 0);
}

int main(int argc, char** argv)
{
    // A FIFO whose reader went away must end a recording with EPIPE, as in phosphor, which ignores SIGPIPE.
    std::signal(SIGPIPE, SIG_IGN);
    QCoreApplication app(argc, argv);
    TestTestMode tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_test_mode.moc"
