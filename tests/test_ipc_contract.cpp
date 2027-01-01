// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// The contract of the IPC targets over a real socket: a call that fails tells its code and its reason, and while the
// session is locked, each function does what its lock class says.

#include "SessionLockClients.h"

#include <config/PhosphorConfig.h>
#include <ipc/AccessibilityIpcTarget.h>
#include <ipc/BindsIpcTarget.h>
#include <ipc/ConfigIpcTarget.h>
#include <ipc/EffectsIpcTarget.h>
#include <ipc/InputIpcTarget.h>
#include <ipc/IpcFunctionTables.h>
#include <ipc/OutputsIpcTarget.h>
#include <ipc/PluginsIpcTarget.h>
#include <ipc/SessionIpcTarget.h>
#include <ipc/ShortcutsIpcTarget.h>
#include <ipc/TestIpcTarget.h>
#include <ipc/WindowsIpcTarget.h>
#include <ipc/WorkspacesIpcTarget.h>
#include <placement/PlacementController.h>
#include <scripting/PluginHost.h>
#include <session/IdleHolds.h>
#include <session/SessionManager.h>

#include <PhosphorEngineRuntime/ConfigDefaults.h>
#include <PhosphorEngineRuntime/ConfigMigrationHost.h>
#include <PhosphorEngineRuntime/EngineRuntime.h>
#include <PhosphorEngineRuntime/RuleService.h>
#include <PhosphorEngineRuntime/Settings.h>
#include <PhosphorEngineRuntime/SettingsService.h>
#include <PhosphorEngineRuntime/WindowTracker.h>

#include <PhosphorConfig/HostDirectory.h>
#include <PhosphorConfig/JsonBackend.h>
#include <PhosphorEngine/IPlacementModePlugin.h>
#include <PhosphorEngine/PlacementEngineBase.h>
#include <PhosphorEngineRules/ActionParams.h>
#include <PhosphorEngineRules/ActionTypes.h>
#include <PhosphorIdentity/VirtualScreenId.h>
#include <PhosphorIpc/IpcClient.h>
#include <PhosphorIpc/IpcProtocol.h>
#include <PhosphorIpc/IpcRouter.h>
#include <PhosphorIpc/IpcSchemaFile.h>
#include <PhosphorPlacementIpc/Names.h>
#include <PhosphorRules/MatchExpression.h>
#include <PhosphorRules/Rule.h>
#include <PhosphorRules/RuleSet.h>
#include <PhosphorScreens/VirtualScreen.h>
#include <PhosphorZones/Layout.h>
#include <PhosphorZones/LayoutRegistry.h>

#include <QDir>
#include <QFileInfo>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaMethod>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSet>
#include <QSignalSpy>
#include <QSize>
#include <QStandardPaths>
#include <QtPlugin>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <optional>
#include <utility>

#include <csignal>
#include <fcntl.h>
#include <pty.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

using namespace Phosphor;
using namespace Phosphor::LockTest;

namespace Phosphor::IpcContractTest {

/// The names of the members of an answer, with a dot before those of an inner object. A list has those of its entries.
QSet<QString> pathsOf(const QJsonValue& value, const QString& prefix = {})
{
    QSet<QString> paths;
    if (value.isArray()) {
        const QJsonArray entries = value.toArray();
        for (const QJsonValue& entry : entries) {
            paths.unite(pathsOf(entry, prefix));
        }
        return paths;
    }
    const QJsonObject object = value.toObject();
    for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
        const QString path = prefix + it.key();
        paths.insert(path);
        paths.unite(pathsOf(it.value(), path + QLatin1Char('.')));
    }
    return paths;
}

/// The value at the first place that has @p path, as pathsOf() gives it.
QJsonValue valueAt(const QJsonValue& value, const QString& path)
{
    if (value.isArray()) {
        const QJsonArray entries = value.toArray();
        for (const QJsonValue& entry : entries) {
            if (const QJsonValue found = valueAt(entry, path); !found.isUndefined()) {
                return found;
            }
        }
        return QJsonValue::Undefined;
    }
    const qsizetype dot = path.indexOf(QLatin1Char('.'));
    const QJsonValue member = value.toObject().value(dot < 0 ? path : path.first(dot));
    return dot < 0 ? member : valueAt(member, path.sliced(dot + 1));
}

/// Settings and state in a directory of the test, so that no run sees those of the user or of another run.
class ScopedHome
{
public:
    explicit ScopedHome(const QString& home)
    {
        const auto set = [this](const char* name, const QString& path) {
            m_old.emplace_back(name, qEnvironmentVariableIsSet(name) ? std::optional(qgetenv(name)) : std::nullopt);
            qputenv(name, path.toUtf8());
        };
        const auto unset = [this](const char* name) {
            m_old.emplace_back(name, qEnvironmentVariableIsSet(name) ? std::optional(qgetenv(name)) : std::nullopt);
            qunsetenv(name);
        };
        set("HOME", home);
        set("XDG_CONFIG_HOME", home + QStringLiteral("/config"));
        set("XDG_DATA_HOME", home + QStringLiteral("/data"));
        set("XDG_STATE_HOME", home + QStringLiteral("/state"));
        set("XDG_CACHE_HOME", home + QStringLiteral("/cache"));
        unset("PHOSPHOR_PLACEMENT_ENGINE_PLUGIN_DIR");
        unset("PHOSPHOR_WORKS_PLUGIN_PATH");
    }

    ~ScopedHome()
    {
        for (const auto& [name, value] : m_old) {
            if (value) {
                qputenv(name, *value);
            } else {
                qunsetenv(name);
            }
        }
    }

    ScopedHome(const ScopedHome&) = delete;
    ScopedHome& operator=(const ScopedHome&) = delete;

private:
    std::vector<std::pair<const char*, std::optional<QByteArray>>> m_old;
};

/// A session with one window, every target on the socket of the compositor, and those of the placement engine also on
/// a second one, as in the program.
struct Fixture
{
    QTemporaryDir dir;
    ScopedHome home{dir.path()};
    Session s;
    std::unique_ptr<PhosphorConfigManager> config;
    std::unique_ptr<PlacementController> placement;
    std::unique_ptr<PluginHost> plugins;
    /// Only a test that needs it makes it, before init().
    std::unique_ptr<SessionManager> session;
    /// Optional plugin search directories override for dynamic placement mode tests.
    QStringList placementPluginSearchDirs;
    /// Optional programmatic placement mode plugins for dynamic placement mode tests.
    QList<std::shared_ptr<PhosphorEngine::IPlacementModePlugin>> placementModePlugins;
    PhosphorIpc::IpcRouter router;
    PhosphorIpc::IpcRouter placementRouter;
    /// The targets of the compositor, without those of the placement engine
    QMap<QString, QObject*> targets;
    std::vector<std::unique_ptr<QObject>> owned;
    PhosphorIpc::IpcClient client;
    PhosphorIpc::IpcClient placementClient;
    struct Event
    {
        QString name;
        QJsonArray args;
    };
    QList<Event> events;
    QList<Event> placementEvents;

    Fixture() = default;
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;

    ~Fixture()
    {
        client.close();
        placementClient.close();
        router.stop();
        placementRouter.stop();
        owned.clear();
        s.comp.setOutputConfigurationObserver(OutputConfigurationObserver{});
        session.reset();
        plugins.reset();
        if (placement) {
            placement->stop();
            placement.reset();
        }
    }

    [[nodiscard]] QString configPath() const
    {
        return dir.filePath(QStringLiteral("config.json"));
    }

    bool writeConfig(const QByteArray& json) const
    {
        QFile file(configPath());
        return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(json) == json.size();
    }

    [[nodiscard]] QJsonObject fileContent() const
    {
        QFile file(configPath());
        return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
    }

    /// Display profiles for OUT-1 and OUT-2. dock also has two other monitors.
    bool setProfiles()
    {
        QJsonObject content = fileContent();
        content.insert(
            QStringLiteral("outputs"),
            QJsonDocument::fromJson(R"([{"name": "OUT-1", "scale": 1}, {"name": "OUT-2", "scale": 1}])").array());
        content.insert(QStringLiteral("displayProfiles"),
                       QJsonDocument::fromJson(R"([
            {"name": "desk", "outputs": [
                {"name": "OUT-1", "scale": 1.5, "x": 0, "y": 0},
                {"name": "OUT-2", "scale": 1.25, "x": -1024, "y": 30, "primary": true, "nightLight": false}]},
            {"name": "alone", "outputs": [{"name": "OUT-1", "sdrBrightnessNits": 300}, {"name": "OUT-2", "enabled": false}]},
            {"name": "dock", "comment": "work", "outputs": [
                {"name": "OUT-1", "scale": 2, "note": "left"}, {"name": "OUT-2", "nightLight": false},
                {"name": "HDMI-9"}, {"make": "ACME", "model": "Panel"}]},
            {"name": "one", "outputs": [{"name": "OUT-1"}]},
            {"name": "off", "outputs": [{"name": "OUT-1", "enabled": false}, {"name": "OUT-2", "enabled": false}]}
            ])")
                           .array());
        return writeConfig(QJsonDocument(content).toJson())
            && !call(QStringLiteral("config"), QStringLiteral("reload")).isError();
    }

    template<typename Target, typename... Args>
    void add(const char* name, Args&&... args)
    {
        auto target = std::make_unique<Target>(std::forward<Args>(args)...);
        const QString key = QString::fromLatin1(name);
        targets.insert(key, target.get());
        QVERIFY(router.registerTarget(key, target.get()));
        owned.push_back(std::move(target));
    }

    bool init(bool confirmsLock = true, int outputs = 1)
    {
        if (!writeConfig(R"({"binds": [{"id": "grow", "combo": "Super+g", "submap": "resize", "action": "zoom-in"}]})")
            || !s.init(outputs, confirmsLock)) {
            return false;
        }
        config = std::make_unique<PhosphorConfigManager>(configPath());
        if (!config->reload()) {
            return false;
        }
        // As in the program: the entries of the configuration win over the kept values.
        s.comp.setOutputConfigurationObserver(OutputConfigurationObserver{
            .userData = this,
            .onStoredEntry =
                [](void* data, OutputId id, StoredOutputEntry& entry) {
                    auto* const self = static_cast<Fixture*>(data);
                    self->config->applyToStoredOutput(self->s.comp, id, entry);
                },
        });
        config->applyTo(s.comp, nullptr, nullptr);
        PlacementControllerOptions options;
        options.enableInProcessOverlays = false;
        options.enableEffectsRuntime = false;
        options.pluginSearchDirs = placementPluginSearchDirs;
        options.modePlugins = placementModePlugins;
        placement = std::make_unique<PlacementController>(&s.comp, options);
        if (!placement->start()) {
            return false;
        }
        plugins = std::make_unique<PluginHost>(&s.comp);
        Compositor* const comp = &s.comp;
        PlacementController* const pc = placement.get();
        add<OutputsIpcTarget>("outputs", comp, pc, &router);
        add<WindowsIpcTarget>("windows", comp, pc, &router);
        add<WorkspacesIpcTarget>("workspaces", comp, pc, &router);
        add<PluginsIpcTarget>("plugins", plugins.get(), &router);
        add<SessionIpcTarget>("session", comp, session.get(), &router);
        add<ConfigIpcTarget>("config", config.get(), comp, nullptr, nullptr, &router);
        static_cast<OutputsIpcTarget*>(targets.value(QStringLiteral("outputs")))
            ->setConfig(static_cast<ConfigIpcTarget*>(targets.value(QStringLiteral("config"))));
        add<BindsIpcTarget>("binds", comp, &router);
        add<EffectsIpcTarget>("effects", comp, &router);
        static_cast<EffectsIpcTarget*>(targets.value(QStringLiteral("effects")))->setPlacementController(pc);
        add<AccessibilityIpcTarget>("accessibility", comp, &router);
        add<InputIpcTarget>("input", comp, &router);
        add<ShortcutsIpcTarget>("shortcuts", comp, &router);
        add<TestIpcTarget>("test", comp, nullptr, nullptr, []() {
            return 0U;
        });
        setIpcFunctionTables(router);
        return open(router, client, events, QStringLiteral("ipc.sock"))
            && open(placementRouter, placementClient, placementEvents, QStringLiteral("placement.sock"));
    }

    bool open(PhosphorIpc::IpcRouter& on, PhosphorIpc::IpcClient& from, QList<Event>& received, const QString& name)
    {
        on.setAccessCheck(lockedSessionCheck(s.comp, *placement));
        QObject::connect(&from, &PhosphorIpc::IpcClient::eventReceived, &from,
                         [&received](qint64, const QString& target, const QString& event, const QJsonArray& args) {
                             received.append({target + QLatin1Char('.') + event, args});
                         });
        const QString path = dir.filePath(name);
        return placement->ipcHost()->registerOn(on) && on.start(path) && from.connectToServer(path)
            && QTest::qWaitFor([&from]() {
                   return from.state() == PhosphorIpc::IpcClient::State::Connected;
               });
    }

    /// One call over the socket. An answer that does not come gives the code "NO_ANSWER".
    PhosphorIpc::IpcReply call(const QString& target, const QString& function, const QJsonArray& args = {})
    {
        return callOn(client, target, function, args);
    }

    static PhosphorIpc::IpcReply callOn(PhosphorIpc::IpcClient& client, const QString& target, const QString& function,
                                        const QJsonArray& args = {})
    {
        std::optional<PhosphorIpc::IpcReply> answer;
        client.call(target, function, args, [&answer](const PhosphorIpc::IpcReply& reply) {
            answer = reply;
        });
        if (!QTest::qWaitFor([&answer]() {
                return answer.has_value();
            })) {
            client.close();
            PhosphorIpc::IpcReply none;
            none.errorCode = QStringLiteral("NO_ANSWER");
            return none;
        }
        return *answer;
    }

    bool subscribe(const QString& target, const QString& name)
    {
        return subscribeOn(client, target, name);
    }

    static bool subscribeOn(PhosphorIpc::IpcClient& client, const QString& target, const QString& name)
    {
        bool done = false;
        client.subscribe(target, name, [&done](const PhosphorIpc::IpcReply& reply) {
            done = !reply.isError();
        });
        return QTest::qWaitFor([&done]() {
            return done;
        });
    }

    /// The first argument of each event @p name since the last call. An answer comes after the events of the turns
    /// before it.
    QJsonArray take(const char* name)
    {
        (void)call(QStringLiteral("session"), QStringLiteral("status"));
        QJsonArray found;
        for (const Event& event : std::exchange(events, {})) {
            if (event.name == QLatin1StringView(name)) {
                found.append(event.args.first());
            }
        }
        return found;
    }

    [[nodiscard]] QString stableId() const
    {
        return QString::fromStdString(s.comp.views().cold(s.oldView)->stableId);
    }

    [[nodiscard]] QString outputName() const
    {
        return QString::fromStdString(s.comp.outputs().cold(s.comp.outputs().ids().front())->name);
    }

    /// The invokable functions of a target, each with an argument of its type for each parameter.
    [[nodiscard]] QMap<QString, QJsonArray> functionsOf(const QString& target) const
    {
        QMap<QString, QJsonArray> functions;
        const QMetaObject* const meta = targets.value(target)->metaObject();
        for (int i = QObject::staticMetaObject.methodCount(); i < meta->methodCount(); ++i) {
            const QMetaMethod method = meta->method(i);
            if (method.methodType() != QMetaMethod::Method || method.access() != QMetaMethod::Public) {
                continue;
            }
            QJsonArray args;
            for (int p = 0; p < method.parameterCount(); ++p) {
                args.append(QJsonValue::fromVariant(QVariant(method.parameterMetaType(p))));
            }
            const QString name = QString::fromLatin1(method.name());
            // moc makes one method for each default argument that a caller can leave out.
            if (!functions.contains(name) || functions.value(name).size() < args.size()) {
                functions.insert(name, args);
            }
        }
        return functions;
    }
};

/// phosphorctl as a child process. The event loop runs while the test waits, because the compositor is in this process.
class Ctl
{
public:
    Ctl(const Fixture& fixture, const QStringList& arguments)
    {
        QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
        environment.insert(QStringLiteral("PHOSPHOR_SOCKET"), fixture.dir.filePath(QStringLiteral("ipc.sock")));
        m_process.setProcessEnvironment(environment);
        QObject::connect(&m_process, &QProcess::readyReadStandardOutput, &m_process, [this]() {
            output += m_process.readAllStandardOutput();
        });
        QObject::connect(&m_process, &QProcess::readyReadStandardError, &m_process, [this]() {
            errors += m_process.readAllStandardError();
        });
        m_process.start(QStringLiteral(PHOSPHORCTL_PROGRAM), arguments);
        m_process.closeWriteChannel();
    }

    /// The exit code, or -1 for a program that did not start or did not end by itself.
    int wait()
    {
        const bool ended = QTest::qWaitFor(
            [this]() {
                return m_process.state() == QProcess::NotRunning;
            },
            10000);
        if (!ended) {
            m_process.kill();
            m_process.waitForFinished();
            return -1;
        }
        const bool started = m_process.error() != QProcess::FailedToStart;
        return started && m_process.exitStatus() == QProcess::NormalExit ? m_process.exitCode() : -1;
    }

    QByteArray output;
    QByteArray errors;

private:
    QProcess m_process;
};

/// An interactive shell on a pseudo terminal. It finds phosphorctl in $PATH.
class Terminal
{
public:
    Terminal() = default;
    Q_DISABLE_COPY_MOVE(Terminal)
    ~Terminal()
    {
        if (m_pid > 0) {
            ::kill(m_pid, SIGKILL);
            ::waitpid(m_pid, nullptr, 0);
        }
        if (m_fd >= 0) {
            ::close(m_fd);
        }
    }

    bool start(const QStringList& command, const QProcessEnvironment& environment)
    {
        // This process has threads, so the child only calls exec.
        std::vector<QByteArray> words;
        for (const QString& word : command) {
            words.push_back(QFile::encodeName(word));
        }
        std::vector<QByteArray> variables;
        for (const QString& variable : environment.toStringList()) {
            variables.push_back(QFile::encodeName(variable));
        }
        const auto pointers = [](std::vector<QByteArray>& texts) {
            std::vector<char*> all;
            for (QByteArray& text : texts) {
                all.push_back(text.data());
            }
            all.push_back(nullptr);
            return all;
        };
        const std::vector<char*> argv = pointers(words);
        const std::vector<char*> envp = pointers(variables);
        winsize size{};
        size.ws_row = 50;
        size.ws_col = 200;
        m_pid = ::forkpty(&m_fd, nullptr, nullptr, &size);
        if (m_pid == 0) {
            ::execvpe(argv.front(), argv.data(), envp.data());
            ::_exit(127);
        }
        return m_pid > 0 && ::fcntl(m_fd, F_SETFL, O_NONBLOCK) == 0;
    }

    /// Types the text, and waits until the shell shows @p expected after it.
    bool type(const QByteArray& text, const QByteArray& expected)
    {
        seen.clear();
        if (::write(m_fd, text.constData(), static_cast<std::size_t>(text.size())) != text.size()) {
            return false;
        }
        return QTest::qWaitFor(
            [this, &expected]() {
                char buffer[4096];
                for (ssize_t n = 0; (n = ::read(m_fd, buffer, sizeof buffer)) > 0;) {
                    seen.append(buffer, n);
                }
                return seen.contains(expected);
            },
            15000);
    }

    QByteArray seen;

private:
    pid_t m_pid = -1;
    int m_fd = -1;
};

/// The environment of a shell that finds phosphorctl and the compositor of the fixture.
inline QProcessEnvironment shellEnvironment(const Fixture& fixture)
{
    const QString bin = fixture.dir.filePath(QStringLiteral("bin"));
    QDir().mkpath(bin);
    QFile::link(QStringLiteral(PHOSPHORCTL_PROGRAM), bin + QStringLiteral("/phosphorctl"));
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QStringLiteral("PATH"), bin + QLatin1Char(':') + environment.value(QStringLiteral("PATH")));
    environment.insert(QStringLiteral("PHOSPHOR_SOCKET"), fixture.dir.filePath(QStringLiteral("ipc.sock")));
    // No shell reads or writes the files of the user.
    for (const QString& name : {QStringLiteral("HOME"), QStringLiteral("ZDOTDIR"), QStringLiteral("XDG_CONFIG_HOME"),
                                QStringLiteral("XDG_DATA_HOME"), QStringLiteral("XDG_CACHE_HOME")}) {
        environment.insert(name, fixture.dir.path());
    }
    environment.insert(QStringLiteral("TERM"), QStringLiteral("dumb"));
    environment.remove(QStringLiteral("INPUTRC"));
    return environment;
}

} // namespace Phosphor::IpcContractTest

using Ctl = IpcContractTest::Ctl;
using Fixture = IpcContractTest::Fixture;
using IpcContractTest::pathsOf;
using IpcContractTest::valueAt;

class TestIpcContract : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void everyFunctionHasALockClass()
    {
        Fixture f;
        QVERIFY(f.init());
        QCOMPARE(f.router.functionsWithoutClass(), QStringList());
        // A row whose function is gone, or has another name now, tells nothing.
        for (auto it = f.targets.cbegin(); it != f.targets.cend(); ++it) {
            const auto functions = f.functionsOf(it.key());
            for (const PhosphorIpc::IpcFunctionInfo& row : f.router.functionInfo(it.key())) {
                QVERIFY2(functions.contains(row.name), qPrintable(it.key() + QLatin1Char('.') + row.name));
            }
        }
    }

    void everyFunctionAndEventHasADescription()
    {
        Fixture f;
        QVERIFY(f.init());
        QCOMPARE(f.router.withoutDescription(), QStringList());
        // A row whose signal is gone, or has another name now, tells nothing. The query of an event is a function.
        for (auto it = f.targets.cbegin(); it != f.targets.cend(); ++it) {
            QSet<QString> declared;
            const QMetaObject* const meta = it.value()->metaObject();
            for (int i = QObject::staticMetaObject.methodCount(); i < meta->methodCount(); ++i) {
                if (meta->method(i).methodType() == QMetaMethod::Signal) {
                    declared.insert(QString::fromLatin1(meta->method(i).name()));
                }
            }
            const auto functions = f.functionsOf(it.key());
            for (const PhosphorIpc::IpcEventInfo& row : f.router.eventInfo(it.key())) {
                QVERIFY2(declared.contains(row.name), qPrintable(it.key() + QLatin1Char('.') + row.name));
                QVERIFY2(row.query.isEmpty() || functions.contains(row.query), qPrintable(row.query));
            }
        }
    }

    /// The values that a table allows are the ones that the function takes. A number outside the range is an error.
    void eachDescribedValueWorks()
    {
        Fixture f;
        QVERIFY(f.init());
        int values = 0;
        int ranges = 0;
        for (auto it = f.targets.cbegin(); it != f.targets.cend(); ++it) {
            const auto functions = f.functionsOf(it.key());
            for (const PhosphorIpc::IpcFunctionInfo& row : f.router.functionInfo(it.key())) {
                QJsonArray args = functions.value(row.name);
                QVERIFY2(args.size() == row.arguments.size(), qPrintable(it.key() + QLatin1Char('.') + row.name));
                for (qsizetype i = 0; i < args.size(); ++i) {
                    const PhosphorIpc::IpcArgumentInfo& argument = row.arguments.at(i);
                    if (argument.name == QLatin1String("windowId")) {
                        args[i] = f.stableId();
                    } else if (it.key() == QLatin1String("outputs") && argument.name == QLatin1String("output")) {
                        args[i] = f.outputName();
                    } else if (argument.name == QLatin1String("name")) {
                        args[i] = QStringLiteral("notes");
                    } else if (argument.name == QLatin1String("changes")) {
                        args[i] = QJsonArray{QJsonObject{{QStringLiteral("output"), f.outputName()}}};
                    } else if (argument.name == QLatin1String("reason")) {
                        args[i] = QStringLiteral("a film");
                    } else if (argument.name == QLatin1String("hdrMaxLuminance")) {
                        // The minimum cannot be above it.
                        args[i] = *argument.maximum;
                    } else if (argument.minimum) {
                        args[i] = *argument.minimum;
                    }
                }
                const auto callWith = [&](qsizetype index, const QJsonValue& value) {
                    QJsonArray changed = args;
                    changed[index] = value;
                    return f.call(it.key(), row.name, changed);
                };
                const auto label = [&](qsizetype index, const QJsonValue& value, const PhosphorIpc::IpcReply& reply) {
                    return QStringLiteral("%1.%2 %3=%4: %5 %6")
                        .arg(it.key(), row.name, row.arguments.at(index).name, value.toVariant().toString(),
                             reply.errorCode, reply.errorMessage);
                };
                for (qsizetype i = 0; i < args.size(); ++i) {
                    const PhosphorIpc::IpcArgumentInfo& argument = row.arguments.at(i);
                    if (it.key() == QLatin1String("config") && row.name == QLatin1String("set")
                        && argument.name == QLatin1String("path")) {
                        continue; // Each path needs a value of its own. See test_config_mistakes.
                    }
                    for (const QJsonValue& value : argument.allowedValues) {
                        const PhosphorIpc::IpcReply reply = callWith(i, value);
                        // The hardware or the state can refuse a value that is possible.
                        QVERIFY2(!reply.isError() || reply.errorCode == QLatin1String("NOT_SUPPORTED"),
                                 qPrintable(label(i, value, reply)));
                        ++values;
                    }
                    for (const auto& [bound, step] :
                         {std::pair{argument.minimum, -1.0}, std::pair{argument.maximum, 1.0}}) {
                        if (bound) {
                            const PhosphorIpc::IpcReply last = callWith(i, *bound);
                            QVERIFY2(last.errorCode != QLatin1String("INVALID_ARG"),
                                     qPrintable(label(i, *bound, last)));
                            const PhosphorIpc::IpcReply reply = callWith(i, *bound + step);
                            QVERIFY2(reply.errorCode == QLatin1String("INVALID_ARG")
                                         && reply.errorDetail.value(QStringLiteral("argument")).toString()
                                             == argument.name,
                                     qPrintable(label(i, *bound + step, reply)));
                            ++ranges;
                        }
                    }
                }
            }
        }
        QVERIFY(values > 40);
        QVERIFY(ranges > 30);
    }

    /// The fields that a table describes are those of the answer.
    void eachAnswerHasTheDescribedFields()
    {
        Fixture f;
        QVERIFY(f.init());
        const QString win = f.stableId();
        const auto objectOf = [](const QJsonValue& result) {
            return result.isArray() ? result.toArray().first().toObject() : result.toObject();
        };
        const auto typeFits = [](const QString& type, const QJsonValue& value) {
            if (type.isEmpty()) {
                return true; // The value of a setting can have each type.
            }
            switch (value.type()) {
            case QJsonValue::Bool:
                return type == QLatin1String("boolean");
            case QJsonValue::Double:
                return type == QLatin1String("number")
                    || (type == QLatin1String("integer") && value.toDouble() == std::floor(value.toDouble()));
            case QJsonValue::String:
                return type == QLatin1String("string");
            case QJsonValue::Array:
                return type == QLatin1String("array");
            case QJsonValue::Object:
                return type == QLatin1String("object");
            default:
                return false;
            }
        };
        struct Row
        {
            const char* function;
            QJsonArray args = {};
            /// Fields that only a part has that the fixture leaves out.
            QSet<QString> absent = {};
            /// The answer has more members, which the text tells about.
            bool hasMore = false;
        };
        const QString pad = QStringLiteral("notes");
        const QString sid = QStringLiteral("session1");
        const QJsonObject shortcut{{QStringLiteral("id"), QStringLiteral("one")}};
        // In this order: a call makes what a later one lists.
        const std::vector<Row> rows{
            {"accessibility.status"},
            {"binds.list"},
            {"binds.actions"},
            {"binds.submap"},
            {"binds.run", {QStringLiteral("zoom-reset")}},
            {"config.list", {}, {QStringLiteral("engineConfigPath")}, true},
            {"config.reload", {}, {QStringLiteral("engineConfigPath")}, true},
            {"config.get", {QStringLiteral("display.vrr")}},
            {"config.validate", {QString()}},
            {"config.diagnostics", {}, {QStringLiteral("engineConfigPath")}},
            {"effects.status",
             {},
             {QStringLiteral("ruleCount"), QStringLiteral("curveCount"), QStringLiteral("animationPackCount"),
              QStringLiteral("surfacePackCount"), QStringLiteral("pausedSurfaceViews"),
              QStringLiteral("pointerPackCount")}},
            {"effects.packs"},
            {"effects.windowEffects", {win}, {QStringLiteral("surfacePath"), QStringLiteral("viewTimePaused")}},
            {"effects.overviewState"},
            {"input.status"},
            {"input.nextLayout"},
            {"input.previousLayout"},
            {"outputs.list"},
            {"outputs.configure",
             {QJsonArray{QJsonObject{{QStringLiteral("output"), f.outputName()}}}, false, false, 0}},
            {"outputs.profiles"},
            {"outputs.applyProfile", {QStringLiteral("notes"), 0}},
            {"plugins.status"},
            {"plugins.list"},
            // It drops the plugin of the test, which has no file.
            {"plugins.reload", {}, {QStringLiteral("plugins.path"), QStringLiteral("plugins.lastError")}},
            {"shortcuts.bind", {sid, QJsonArray{shortcut}}},
            {"shortcuts.list", {sid}},
            {"shortcuts.sessions"},
            {"windows.list"},
            {"windows.get", {win}},
            {"windows.active"},
            {"windows.createActivationToken", {pad}},
            {"windows.createGroup", {win}},
            {"windows.focusDirection", {QStringLiteral("left")}},
            {"windows.listGroups"},
            {"windows.createPortal", {win, 0, 0, 0, 0}},
            {"windows.listPortals"},
            {"windows.listScratchpads"},
            {"workspaces.list"},
            {"workspaces.settings"},
            {"workspaces.privacyRedactionMode"},
            {"workspaces.activateDirection", {QStringLiteral("left"), QString(), false}},
            {"workspaces.create", {QStringLiteral("mail")}},
            {"workspaces.createOnOutput", {QStringLiteral("news"), f.outputName()}},
            {"workspaces.layoutMode", {QString()}},
            {"workspaces.listTags", {QString()}},
            {"workspaces.liveSnapshot"},
            {"session.saveProjectSession", {pad}},
            {"session.restoreProjectSession", {pad}, {QStringLiteral("error")}},
            {"session.activeProject"},
            {"test.dump"},
            {"test.setDebugMode", {QStringLiteral("none")}},
            {"test.setTouchConnected", {true}},
            {"test.touchDown", {0, 100.0, 100.0, f.outputName(), false}},
            {"test.touchMotion", {0, 120.0, 120.0, f.outputName(), false}},
            {"test.touchFrame"},
            {"test.touchUp", {0, true}},
            {"test.touchCancel"},
        };
        QVERIFY(!f.call(QStringLiteral("shortcuts"), QStringLiteral("createSession"), {sid, QString()}).isError());
        QVERIFY(!f.call(QStringLiteral("outputs"), QStringLiteral("saveProfile"), {pad}).isError());
        QVERIFY(!f.call(QStringLiteral("windows"), QStringLiteral("createGroup"), {win}).isError());
        QVERIFY(!f.call(QStringLiteral("windows"), QStringLiteral("bindScratchpad"),
                        {pad, win, QStringLiteral("global"), QString()})
                     .isError());
        QStringList wrong;
        QVERIFY(f.plugins->loadPluginSource(QStringLiteral("notes"), QByteArrayLiteral("return { id = \"notes\" }")));
        // Without a renderer, an action of a plugin or an input device, these give an error or an empty list. For
        // session.status, see the end of the test.
        QSet<QString> checked{QStringLiteral("test.capture"), QStringLiteral("test.renderNow"),
                              QStringLiteral("test.recordStart"), QStringLiteral("test.recordStop"),
                              QStringLiteral("plugins.invoke"), QStringLiteral("input.devices"),
                              QStringLiteral("session.status"),
                              // It needs a panel: thePartsOfTheShellAreListed() has it.
                              QStringLiteral("outputs.layers"),
                              // They need a session manager: anIdleHoldStopsTheIdleTime() has them.
                              QStringLiteral("session.inhibitIdle"), QStringLiteral("session.inhibitors"),
                              // aClaimStopsTheIdleTimesOfPhosphor() has it.
                              QStringLiteral("session.claimIdle"),
                              // It needs a client: capturesAreListed() of test_phase13a_capture_vrr_tearing has it.
                              QStringLiteral("session.captures")};
        for (const Row& row : rows) {
            const QString name = QString::fromLatin1(row.function);
            const QString target = name.section(QLatin1Char('.'), 0, 0);
            const PhosphorIpc::IpcReply reply = f.call(target, name.section(QLatin1Char('.'), 1), row.args);
            const auto functions = f.router.functionInfo(target);
            const auto info =
                std::ranges::find(functions, name.section(QLatin1Char('.'), 1), &PhosphorIpc::IpcFunctionInfo::name);
            QVERIFY2(info != functions.cend(), row.function);
            QSet<QString> described;
            for (const PhosphorIpc::IpcResultField& field : info->result.fields) {
                described.insert(field.name);
            }
            const QJsonObject answer = objectOf(reply.result);
            const QStringList keys = answer.keys();
            QSet<QString> found(keys.cbegin(), keys.cend());
            // The table can name a member of an inner object or of the entries of an inner list.
            const QSet<QString> inner = pathsOf(reply.result);
            for (const QString& path : std::as_const(described)) {
                if (path.contains(QLatin1Char('.')) && inner.contains(path)) {
                    found.insert(path);
                }
            }
            for (const PhosphorIpc::IpcResultField& field : info->result.fields) {
                if (found.contains(field.name) && !typeFits(field.type, valueAt(reply.result, field.name))) {
                    wrong.append(QStringLiteral("%1: %2 is no %3").arg(name, field.name, field.type));
                }
            }
            checked.insert(name);
            const QSet<QString> missing = described - found - row.absent;
            const QSet<QString> unknown = row.hasMore ? QSet<QString>{} : found - described;
            if (reply.isError() || found.isEmpty() || !missing.isEmpty() || !unknown.isEmpty()) {
                wrong.append(QStringLiteral("%1: %2, not in the answer: %3, not in the table: %4")
                                 .arg(name, reply.errorCode, QStringList(missing.values()).join(QLatin1Char(' ')),
                                      QStringList(unknown.values()).join(QLatin1Char(' '))));
            }
        }
        for (auto it = f.targets.cbegin(); it != f.targets.cend(); ++it) {
            for (const PhosphorIpc::IpcFunctionInfo& info : f.router.functionInfo(it.key())) {
                const QString name = it.key() + QLatin1Char('.') + info.name;
                if (!info.result.fields.isEmpty() && !checked.contains(name)) {
                    wrong.append(name + QStringLiteral(" has no row in this test"));
                }
            }
        }
        QVERIFY2(wrong.isEmpty(), qPrintable(wrong.join(QLatin1Char('\n'))));

        // The fixture has no session manager, so this one does not start.
        SessionManager manager(&f.s.comp);
        SessionIpcTarget session(&f.s.comp, &manager, nullptr);
        QStringList found = session.status().keys();
        QStringList described;
        for (const PhosphorIpc::IpcFunctionInfo& info : f.router.functionInfo(QStringLiteral("session"))) {
            if (info.name == QLatin1String("status")) {
                for (const PhosphorIpc::IpcResultField& field : info.result.fields) {
                    described.append(field.name);
                }
            }
        }
        found.sort();
        described.sort();
        QCOMPARE(described, found);
    }

    /// A client that reads the table knows which fields wait for the unlock.
    void theTablesMarkWhatALockedAnswerLeavesOut()
    {
        Fixture f;
        f.session = std::make_unique<SessionManager>(&f.s.comp);
        QVERIFY(f.init());
        QVERIFY(f.session->start());
        QVERIFY(!f.call(QStringLiteral("session"), QStringLiteral("inhibitIdle"), {QStringLiteral("Film"), 0, false})
                     .isError());
        QVERIFY(f.plugins->loadPluginSource(QStringLiteral("notes"), QByteArrayLiteral("return { id = \"notes\" }")));
        const QString win = f.stableId();
        const QString windows = QStringLiteral("windows");
        QVERIFY(!f.call(windows, QStringLiteral("createGroup"), {win}).isError());
        QVERIFY(!f.call(windows, QStringLiteral("createPortal"), {win, 0, 0, 0, 0}).isError());
        QVERIFY(!f.call(windows, QStringLiteral("bindScratchpad"),
                        {QStringLiteral("notes"), win, QStringLiteral("global"), QString()})
                     .isError());
        // It needs a client: capturesAreListed() of test_phase13a_capture_vrr_tearing has it.
        const QStringList empty{QStringLiteral("session.captures")};
        struct Query
        {
            QString target;
            PhosphorIpc::IpcFunctionInfo info;
            QSet<QString> open;
        };
        const auto ask = [&f, &win](const Query& query) {
            const bool isOfWindow = query.target == QLatin1String("windows") && query.info.name == QLatin1String("get");
            return pathsOf(f.call(query.target, query.info.name, isOfWindow ? QJsonArray{win} : QJsonArray()).result);
        };
        std::vector<Query> queries;
        for (auto it = f.targets.cbegin(); it != f.targets.cend(); ++it) {
            for (const PhosphorIpc::IpcFunctionInfo& info : f.router.functionInfo(it.key())) {
                const QString name = it.key() + QLatin1Char('.') + info.name;
                if (info.lockClass == PhosphorIpc::IpcLockClass::Reduced && !empty.contains(name)
                    && info.description.startsWith(QLatin1String("Gives "))) {
                    Query query{.target = it.key(), .info = info, .open = {}};
                    query.open = ask(query);
                    QVERIFY2(!query.open.isEmpty(), qPrintable(name));
                    queries.push_back(std::move(query));
                }
            }
        }
        QVERIFY(queries.size() > 5);
        LockScreen lock;
        QVERIFY(lock.lock(f.s.comp));
        QStringList wrong;
        for (const Query& query : queries) {
            QSet<QString> marked;
            for (const PhosphorIpc::IpcResultField& field : query.info.result.fields) {
                if (field.isPrivate) {
                    marked.insert(field.name);
                }
            }
            const QSet<QString> leftOut = query.open - ask(query);
            if (leftOut != marked) {
                const auto text = [](const QSet<QString>& names) {
                    return QStringList(names.values()).join(QLatin1Char(' '));
                };
                wrong.append(QStringLiteral("%1.%2 leaves out: %3, marked: %4")
                                 .arg(query.target, query.info.name, text(leftOut), text(marked)));
            }
        }
        lock.unlock(f.s.comp);
        QVERIFY2(wrong.isEmpty(), qPrintable(wrong.join(QLatin1Char('\n'))));
    }

    /// A client that keeps an answer needs to know when it is another one. The event of the query tells it, or the
    /// description names another event or the reason why there is none.
    void eachQueryHasAnEventOrTellsWhyNot()
    {
        Fixture f;
        QVERIFY(f.init());
        // They change something, and their description starts as that of a query.
        const QStringList actions{QStringLiteral("windows.addTag"), QStringLiteral("windows.focusDirection")};
        QStringList silent;
        int queries = 0;
        for (auto it = f.targets.cbegin(); it != f.targets.cend(); ++it) {
            if (it.key() == QLatin1String("test")) {
                continue; // Only a test session has it.
            }
            QSet<QString> told;
            // A description names an event of its target, or of another one with the name of that target.
            QStringList events{QStringLiteral("No event"), QStringLiteral("event windows.windowStateChanged")};
            for (const PhosphorIpc::IpcEventInfo& event : f.router.eventInfo(it.key())) {
                told.insert(event.query);
                events.append(QStringLiteral("event ") + event.name);
            }
            for (const PhosphorIpc::IpcFunctionInfo& info : f.router.functionInfo(it.key())) {
                const QString name = it.key() + QLatin1Char('.') + info.name;
                const bool isQuery = info.description.startsWith(QLatin1String("Gives "))
                    || info.description.startsWith(QLatin1String("Examines "));
                if (!isQuery || info.effect || actions.contains(name)) {
                    continue;
                }
                ++queries;
                const bool isExplained = std::ranges::any_of(events, [&info](const QString& event) {
                    return info.description.contains(event);
                });
                if (!told.contains(info.name) && !isExplained) {
                    silent.append(name);
                }
            }
        }
        QCOMPARE(silent, QStringList{});
        QVERIFY(queries > 30);
    }

    /// docs/phosphorctl.md and the man page come from this file. After a change of a function, build this test, run it
    /// with PHOSPHOR_WRITE_SCHEMAS=1 and build the target phosphorctl_page. The file has the targets of the compositor
    /// and of the placement engine, without the one that only --test-mode has.
    void theSchemaFileHasEachTarget()
    {
        Fixture f;
        QVERIFY(f.init());
        QList<QJsonObject> schemas;
        QStringList targets = f.router.listTargets();
        targets.sort();
        for (const QString& target : std::as_const(targets)) {
            if (target != QLatin1String("test")) {
                schemas.append(f.router.schemaFor(target));
            }
        }
        const QString path = QStringLiteral(PHOSPHOR_SCHEMAS_FILE);
        if (qEnvironmentVariableIsSet("PHOSPHOR_WRITE_SCHEMAS")) {
            const auto written = PhosphorIpc::IpcSchemaFile::write(path, schemas);
            QVERIFY2(written, qPrintable(written.error_or(QString())));
        }
        const auto same = PhosphorIpc::IpcSchemaFile::check(path, schemas);
        QVERIFY2(same, qPrintable(same.error_or(QString())));
    }

    /// A settings program finds the engine through this file.
    void theHostFileNamesThePlacementSocket()
    {
        QFile file(QStringLiteral(PHOSPHOR_PLACEMENT_HOST_FILE));
        QVERIFY2(file.open(QIODevice::ReadOnly), qPrintable(file.errorString()));
        QString why;
        const auto host = PhosphorConfig::HostDescriptor::parse(QJsonDocument::fromJson(file.readAll()).object(), &why);
        QVERIFY2(host, qPrintable(why));
        QCOMPARE(host->id, QStringLiteral("phosphor"));
        QCOMPARE(host->socketRole, QString(PhosphorPlacementIpc::SocketRole));
        // Phosphor installs no migration host, so its settings file has this version.
        QCOMPARE(host->configVersion, std::optional(PhosphorEngineRuntime::configSchemaVersion()));
        QCOMPARE(host->capabilities,
                 (QStringList{QStringLiteral("compositor-outputs"), QStringLiteral("external-window-decorations"),
                              QStringLiteral("virtual-screens")}));
        QVERIFY(host->hasCapability(QStringLiteral("compositor-outputs")));
        QVERIFY(host->hasCapability(QStringLiteral("external-window-decorations")));
        QVERIFY(host->hasCapability(QStringLiteral("virtual-screens")));
        QVERIFY(!host->hasCapability(QStringLiteral("dynamic-workspaces")));
        QVERIFY(!host->hasCapability(QStringLiteral("kwin-effects")));
    }

    void theProgramTalksToTheSocket()
    {
        Fixture f;
        QVERIFY(f.init());

        Ctl list(f, {QStringLiteral("list"), QStringLiteral("--all")});
        QCOMPARE(list.wait(), 0);
        for (auto it = f.targets.cbegin(); it != f.targets.cend(); ++it) {
            for (const QString& name : f.functionsOf(it.key()).keys()) {
                const QString line = it.key() + QLatin1Char('.') + name;
                QVERIFY2(list.output.contains(line.toUtf8()), qPrintable(line));
            }
        }

        Ctl help(f, {QStringLiteral("help"), QStringLiteral("outputs.setTransform")});
        QCOMPARE(help.wait(), 0);
        for (const char* text : {"Turns or mirrors the picture", "flipped-270", "NO_OUTPUT"}) {
            QVERIFY2(help.output.contains(text), help.output.constData());
        }

        Ctl call(f,
                 {QStringLiteral("call"), QStringLiteral("windows.get"), QStringLiteral("active"),
                  QStringLiteral("--field"), QStringLiteral("stableId")});
        QCOMPARE(call.wait(), 0);
        QCOMPARE(QString::fromUtf8(call.output).trimmed(), f.stableId());

        // --initial prints the answer of the query, and the call below makes the event.
        Ctl subscribe(f,
                      {QStringLiteral("subscribe"), QStringLiteral("effects.overviewChanged"),
                       QStringLiteral("--initial"), QStringLiteral("--count"), QStringLiteral("1")});
        QTRY_VERIFY(subscribe.output.contains("\"overviewActive\":false"));
        QVERIFY(!f.call(QStringLiteral("effects"), QStringLiteral("setOverview"), {true}).isError());
        QCOMPARE(subscribe.wait(), 0);
        QCOMPARE(subscribe.output.trimmed().count('\n'), 1);
    }

    /// Presses Tab in the shell, with the script that the build installs. The compositor then gets the call, so the
    /// whole line is right.
    void theShellCompletesALine_data()
    {
        QTest::addColumn<QStringList>("command");
        QTest::addColumn<QByteArray>("setup");
        const QByteArray scripts = QByteArrayLiteral(PHOSPHORCTL_COMPLETIONS_DIR "/phosphorctl.");
        QTest::newRow("bash") << QStringList{QStringLiteral("bash"), QStringLiteral("--norc"),
                                             QStringLiteral("--noprofile"), QStringLiteral("-i")}
                              << QByteArray("PS1=; bind 'set enable-bracketed-paste off'; source '" + scripts
                                            + "bash'");
        // In a folder of $fpath, as a package installs it.
        QTest::newRow("zsh") << QStringList{QStringLiteral("zsh"), QStringLiteral("-f"), QStringLiteral("-i")}
                             << QByteArray("PROMPT=; unset zle_bracketed_paste; mkdir ~/site; cp '" + scripts
                                           + "zsh' ~/site/_phosphorctl; fpath=(~/site $fpath); "
                                             "autoload -U compinit; compinit -u -D");
    }
    void theShellCompletesALine()
    {
        QFETCH(QStringList, command);
        QFETCH(QByteArray, setup);
        if (QStandardPaths::findExecutable(command.first()).isEmpty()) {
            QSKIP("The shell is not installed");
        }
        Fixture f;
        QVERIFY(f.init());
        if (command.first() == QLatin1StringView("bash")) {
            // A bash that is built only for scripts has no readline, and Tab is a plain character there.
            QProcess bash;
            bash.setProcessEnvironment(IpcContractTest::shellEnvironment(f));
            bash.start(
                command.first(),
                {QStringLiteral("--norc"), QStringLiteral("--noprofile"), QStringLiteral("-c"),
                 QStringLiteral("for name in bind complete; do "
                                "[[ $(type -t $name) == builtin ]] || { echo missing; exit; }; done; echo ready")});
            QVERIFY(bash.waitForFinished());
            const QByteArray answer = bash.readAllStandardOutput().trimmed();
            if (answer == "missing") {
                QSKIP("This bash has no line editing: it is built without readline");
            }
            QCOMPARE(answer, QByteArray("ready"));
        }
        IpcContractTest::Terminal shell;
        QVERIFY(shell.start(command, IpcContractTest::shellEnvironment(f)));
        // The echo of the line does not have the whole word.
        QVERIFY2(shell.type(setup + "; printf 'REA%s\\n' DY\n", "READY"), shell.seen.constData());
        QVERIFY2(shell.type("phosphorctl acc\t", "essibility"), shell.seen.constData());
        QVERIFY2(shell.type("setZoomT\t", "racking"), shell.seen.constData());
        QVERIFY2(shell.type("pu\t", "sh"), shell.seen.constData());
        QVERIFY2(shell.type("\n", "true"), shell.seen.constData());
        QCOMPARE(f.call(QStringLiteral("accessibility"), QStringLiteral("status"))
                     .result.toObject()
                     .value(QStringLiteral("zoomTracking"))
                     .toString(),
                 QStringLiteral("push"));
    }

    /// fish completes a line without a terminal.
    void fishCompletesALine()
    {
        if (QStandardPaths::findExecutable(QStringLiteral("fish")).isEmpty()) {
            QSKIP("fish is not installed");
        }
        Fixture f;
        QVERIFY(f.init());
        // Each fish makes files in its home, so also the first one gets the one of the test.
        const auto fish = [&f](const QString& script, const QString& line) {
            QProcess process;
            QProcessEnvironment environment = IpcContractTest::shellEnvironment(f);
            environment.insert(QStringLiteral("COMPLETED_LINE"), line);
            process.setProcessEnvironment(environment);
            QSignalSpy finished(&process, &QProcess::finished);
            process.start(QStringLiteral("fish"), {QStringLiteral("--no-config"), QStringLiteral("-c"), script});
            if (!process.waitForStarted() || !finished.wait(20000)) {
                return QByteArray("fish did not end");
            }
            return QByteArray(process.readAllStandardError() + process.readAllStandardOutput());
        };
        // The script needs "commandline -x" of fish 4.
        const QByteArray version = fish(QStringLiteral("echo $version"), QString());
        QVERIFY2(version.contains('.'), version.constData());
        if (version.split('.').first().toInt() < 4) {
            QSKIP("fish is older than version 4");
        }
        const auto complete = [&fish](const QString& line) {
            return fish(QStringLiteral("source '" PHOSPHORCTL_COMPLETIONS_DIR
                                       "/phosphorctl.fish'; complete -C \"$COMPLETED_LINE\""),
                        line);
        };
        QCOMPARE(complete(QStringLiteral("phosphorctl acc")).split('\t').first(), QByteArray("accessibility"));
        QCOMPARE(complete(QStringLiteral("phosphorctl accessibility setZoomT")),
                 QByteArray("setZoomTracking\tSets how the magnifier follows the pointer.\n"));
        QCOMPARE(complete(QStringLiteral("phosphorctl accessibility setZoomTracking pu")).split('\t').first(),
                 QByteArray("push"));
    }

    void theProgramTellsTheFailureWithItsExitCode_data()
    {
        QTest::addColumn<QStringList>("arguments");
        QTest::addColumn<int>("exitCode");
        QTest::addColumn<QByteArray>("message");
        QTest::newRow("an error of the function")
            << QStringList{QStringLiteral("call"), QStringLiteral("windows.get"), QStringLiteral("none")} << 1
            << QByteArrayLiteral("NO_WINDOW");
        QTest::newRow("a wrong command") << QStringList{QStringLiteral("call")} << 2 << QByteArrayLiteral("call");
        QTest::newRow("no compositor") << QStringList{QStringLiteral("--socket"),
                                                      QStringLiteral("/nonexistent/phosphor.sock"),
                                                      QStringLiteral("list")}
                                       << 3 << QByteArrayLiteral("/nonexistent/phosphor.sock");
        QTest::newRow("no event in the time")
            << QStringList{QStringLiteral("subscribe"), QStringLiteral("plugins.changed"), QStringLiteral("--count"),
                           QStringLiteral("1"),         QStringLiteral("--timeout"),       QStringLiteral("2")}
            << 4 << QByteArrayLiteral("event");
    }
    void theProgramTellsTheFailureWithItsExitCode()
    {
        QFETCH(QStringList, arguments);
        QFETCH(int, exitCode);
        QFETCH(QByteArray, message);
        Fixture f;
        QVERIFY(f.init());
        Ctl ctl(f, arguments);
        QCOMPARE(ctl.wait(), exitCode);
        QCOMPARE(ctl.output, QByteArray());
        QVERIFY(!ctl.errors.isEmpty());
        QVERIFY2(ctl.errors.contains(message), ctl.errors.constData());
    }

    /// The lists are those of the decision, not of the code, so a class that changes by accident fails here.
    void eachFunctionFollowsItsClassWhileLocked()
    {
        const QSet<QString> allowedTargets{QStringLiteral("accessibility"), QStringLiteral("input"),
                                           QStringLiteral("shortcuts"), QStringLiteral("test")};
        const QSet<QString> allowed{QStringLiteral("binds.actions"),        QStringLiteral("binds.submap"),
                                    QStringLiteral("session.lock"),         QStringLiteral("session.inhibitIdle"),
                                    QStringLiteral("session.releaseIdle"),  QStringLiteral("session.activeProject"),
                                    QStringLiteral("session.claimIdle"),    QStringLiteral("outputs.list"),
                                    QStringLiteral("outputs.setPower"),     QStringLiteral("outputs.layers"),
                                    QStringLiteral("effects.status"),       QStringLiteral("effects.packs"),
                                    QStringLiteral("effects.overviewState")};
        // With an empty name and with false, the last two do their allowed part. An empty action is a wrong one.
        const QSet<QString> reduced{QStringLiteral("windows.list"),        QStringLiteral("windows.get"),
                                    QStringLiteral("windows.active"),      QStringLiteral("windows.listGroups"),
                                    QStringLiteral("windows.listPortals"), QStringLiteral("windows.listScratchpads"),
                                    QStringLiteral("workspaces.list"),     QStringLiteral("workspaces.settings"),
                                    QStringLiteral("workspaces.listTags"), QStringLiteral("workspaces.liveSnapshot"),
                                    QStringLiteral("session.inhibitors"),  QStringLiteral("session.captures"),
                                    QStringLiteral("binds.run"),           QStringLiteral("binds.setSubmap"),
                                    QStringLiteral("effects.setOverview"), QStringLiteral("session.status"),
                                    QStringLiteral("plugins.status"),      QStringLiteral("plugins.list")};
        Fixture f;
        QVERIFY(f.init());
        LockScreen lock;
        QVERIFY(lock.lock(f.s.comp));
        QSet<QString> open;
        int calls = 0;
        for (auto target = f.targets.cbegin(); target != f.targets.cend(); ++target) {
            const auto functions = f.functionsOf(target.key());
            for (auto fn = functions.cbegin(); fn != functions.cend(); ++fn) {
                const QString name = target.key() + QLatin1Char('.') + fn.key();
                const PhosphorIpc::IpcReply reply = f.call(target.key(), fn.key(), fn.value());
                ++calls;
                const bool refused = reply.errorCode == QLatin1String("SESSION_LOCKED");
                QVERIFY2(reply.errorCode != QLatin1String("NO_ANSWER") && !reply.errorCode.startsWith(u"BAD_"),
                         qPrintable(name + QLatin1Char(' ') + reply.errorCode));
                const bool expected =
                    allowedTargets.contains(target.key()) || allowed.contains(name) || reduced.contains(name);
                QVERIFY2(refused != expected, qPrintable(name + QLatin1Char(' ') + reply.errorCode));
                if (!refused) {
                    open.insert(name);
                }
            }
        }
        QVERIFY(calls > 120);
        QVERIFY(open.contains(allowed) && open.contains(reduced));
        QVERIFY(f.s.comp.isSessionLocked());

        // The part of the two reduced actions that is refused.
        for (const auto& [target, function, value] :
             {std::tuple{"effects", "setOverview", QJsonValue(true)},
              std::tuple{"binds", "setSubmap", QJsonValue(QStringLiteral("resize"))}}) {
            const auto reply = f.call(QString::fromLatin1(target), QString::fromLatin1(function), {value});
            QCOMPARE(reply.errorCode, QStringLiteral("SESSION_LOCKED"));
        }
        QVERIFY(!f.s.comp.isWorkspaceOverview());
        QVERIFY(f.s.comp.input().activeSubmap().empty());

        lock.unlock(f.s.comp);
        QVERIFY(!f.call(QStringLiteral("config"), QStringLiteral("list")).isError());
        QVERIFY(!f.call(QStringLiteral("binds"), QStringLiteral("setSubmap"), {QStringLiteral("resize")}).isError());
        QCOMPARE(f.s.comp.input().activeSubmap(), std::string("resize"));
    }

    void badInputGivesACodeAndAReason()
    {
        Fixture f;
        QVERIFY(f.init());
        QStringList wrong;
        int rows = 0;
        // A call that fails changes nothing, so all of them use one session.
        const auto row = [&](const char* function, const QJsonArray& args, const char* code,
                             const char* argument = "") {
            const QString name = QString::fromLatin1(function);
            const PhosphorIpc::IpcReply reply =
                f.call(name.section(QLatin1Char('.'), 0, 0), name.section(QLatin1Char('.'), 1), args);
            ++rows;
            const QString badArgument = reply.errorDetail.value(QStringLiteral("argument")).toString();
            // The fixture leaves out parts of the program, so UNAVAILABLE needs no row in the table.
            const QString target = name.section(QLatin1Char('.'), 0, 0);
            if (f.targets.contains(target) && reply.errorCode != QLatin1String("UNAVAILABLE")) {
                const auto functions = f.router.functionInfo(target);
                const auto info = std::ranges::find(functions, name.section(QLatin1Char('.'), 1),
                                                    &PhosphorIpc::IpcFunctionInfo::name);
                if (info == functions.cend()
                    || !std::ranges::contains(info->errors, reply.errorCode, &PhosphorIpc::IpcErrorInfo::code)) {
                    wrong.append(QStringLiteral("%1 has no row for %2").arg(name, reply.errorCode));
                }
            }
            if (reply.errorCode != QLatin1String(code) || reply.errorMessage.isEmpty()
                || badArgument != QLatin1String(argument)) {
                wrong.append(QStringLiteral("%1 %2: %3 '%4' (%5)")
                                 .arg(name, QString::fromUtf8(QJsonDocument(args).toJson(QJsonDocument::Compact)),
                                      reply.errorCode, reply.errorMessage, badArgument));
            }
        };
        const QString none = QStringLiteral("nothing-has-this-id");
        const QString out = QStringLiteral("OUT-1");
        const QString win = QStringLiteral("active");
        const QString ws = QStringLiteral("1");

        for (const char* const function :
             {"windows.get", "windows.focus", "windows.close", "windows.raise", "windows.lower", "windows.createGroup",
              "windows.removeFromGroup", "windows.togglePortal", "effects.windowEffects", "placement.toggleFloating"}) {
            row(function, {none}, "NO_WINDOW");
        }
        for (const char* const function :
             {"windows.setFloating", "windows.setFullscreen", "windows.setMaximized", "windows.setPrivate",
              "windows.setSticky", "windows.setShaded", "windows.setMinimized"}) {
            row(function, {none, true}, "NO_WINDOW");
        }
        for (const char* const function : {"windows.addTag", "windows.removeTag"}) {
            row(function, {none, QStringLiteral("tag")}, "NO_WINDOW");
        }
        row("windows.setTags", {none, QJsonArray{}}, "NO_WINDOW");
        row("windows.addToGroup", {win, none}, "NO_WINDOW");
        row("windows.activateTab", {win, none}, "NO_WINDOW");
        row("windows.bindScratchpad", {QStringLiteral("notes"), none, QString(), QString()}, "NO_WINDOW");
        row("windows.moveToOutput", {none, out}, "NO_WINDOW");
        row("windows.moveToOutput", {win, none}, "NO_OUTPUT");
        row("windows.focusDirection", {QStringLiteral("sideways")}, "INVALID_ARG", "direction");
        row("windows.setGeometry", {none, 0, 0, 10, 10}, "NO_WINDOW");
        row("windows.setGeometry", {win, 40000, 0, 10, 10}, "INVALID_ARG", "x");
        row("windows.setGeometry", {win, 0, -40000, 10, 10}, "INVALID_ARG", "y");
        row("windows.setGeometry", {win, 0, 0, 0, 10}, "INVALID_ARG", "width");
        row("windows.setGeometry", {win, 0, 0, 10, 20000}, "INVALID_ARG", "height");
        row("windows.setGeometry", {win, 20000, 0, 10, 10}, "NOT_SUPPORTED");
        const auto properties = [&](const QString& name, const QJsonValue& value) {
            row("windows.setProperties", {win, QJsonObject{{name, value}}}, "INVALID_ARG", "properties");
        };
        row("windows.setProperties", {none, QJsonObject{}}, "NO_WINDOW");
        properties(QStringLiteral("sticky"), true);
        properties(QStringLiteral("keepAbove"), 1);
        properties(QStringLiteral("urgent"), QStringLiteral("yes"));
        properties(QStringLiteral("opacity"), true);
        properties(QStringLiteral("opacity"), 1.5);
        properties(QStringLiteral("scrollFactor"), 0);
        row("windows.setProperties",
            {win, QJsonObject{{QStringLiteral("keepAbove"), true}, {QStringLiteral("keepBelow"), true}}}, "INVALID_ARG",
            "properties");
        row("workspaces.moveToOutput", {none, out}, "NO_WORKSPACE");
        row("workspaces.moveToOutput", {ws, none}, "NO_OUTPUT");
        row("workspaces.moveToOutput", {ws, out}, "NOT_SUPPORTED");
        row("windows.cycleTab", {none, 1}, "NO_TAB_GROUP");
        row("windows.removeFromGroup", {win}, "NO_TAB_GROUP");
        row("windows.addTag", {win, QString()}, "INVALID_ARG", "tag");
        row("windows.removePortal", {none}, "NO_PORTAL");
        row("windows.setPortalGeometry", {none, 0, 0, 10, 10}, "NO_PORTAL");
        row("windows.setPortalGeometry", {none, 0, 0, 10, 0}, "INVALID_ARG", "height");
        for (const char* const function : {"windows.unbindScratchpad", "windows.toggleScratchpad",
                                           "windows.showScratchpad", "windows.hideScratchpad"}) {
            row(function, {none}, "NO_SCRATCHPAD");
        }
        for (const char* const function :
             {"workspaces.activate", "workspaces.remove", "workspaces.layoutMode", "workspaces.cycleLayoutMode"}) {
            row(function, {none}, "NO_WORKSPACE");
        }
        row("workspaces.rename", {none, QStringLiteral("x")}, "NO_WORKSPACE");
        row("workspaces.setPinned", {none, true}, "NO_WORKSPACE");
        row("workspaces.activateOnOutput", {none, out}, "NO_WORKSPACE");
        row("workspaces.activateOnOutput", {ws, none}, "NO_OUTPUT");
        row("workspaces.activateDirection", {QStringLiteral("sideways"), QString(), false}, "INVALID_ARG", "direction");
        row("workspaces.activateDirection", {QStringLiteral("left"), none, false}, "NO_OUTPUT");
        row("workspaces.createOnOutput", {QStringLiteral("x"), none}, "NO_OUTPUT");
        for (const char* const function :
             {"windows.moveToWorkspace", "windows.pinToWorkspace", "windows.unpinFromWorkspace"}) {
            row(function, {none, ws}, "NO_WINDOW");
            row(function, {win, none}, "NO_WORKSPACE");
        }
        row("windows.unpinFromWorkspace", {win, ws}, "NOT_SUPPORTED");
        row("windows.setWorkspaces", {win, QJsonArray{none}}, "NO_WORKSPACE");
        row("windows.setWorkspaces", {win, QJsonArray{}}, "INVALID_ARG", "workspaces");
        row("workspaces.setMode", {none}, "INVALID_ARG", "mode");
        row("workspaces.setLayoutMode", {ws, none, QString()}, "INVALID_ARG", "mode");
        row("workspaces.listTags", {none}, "NO_OUTPUT");
        row("workspaces.clearActiveTags", {none}, "NO_OUTPUT");
        row("workspaces.toggleActiveTag", {QString(), QString()}, "INVALID_ARG", "tag");
        row("workspaces.setTagPrivate", {QString(), true}, "INVALID_ARG", "tag");
        row("workspaces.setPrivacyRedactionMode", {none}, "INVALID_ARG", "mode");

        row("outputs.setMode", {none, 800, 600, 60000}, "NO_OUTPUT");
        row("outputs.setMode", {out, 0, 600, 60000}, "INVALID_ARG", "width");
        row("outputs.setMode", {out, 800, 600, 0}, "INVALID_ARG", "refreshMilliHz");
        row("outputs.setScale", {none, 1.0}, "NO_OUTPUT");
        row("outputs.setScale", {out, 99.0}, "INVALID_ARG", "scale");
        row("outputs.setTransform", {none, QStringLiteral("90")}, "NO_OUTPUT");
        // The number of the Wayland enumeration is no name.
        row("outputs.setTransform", {out, QStringLiteral("1")}, "INVALID_ARG", "transform");
        row("outputs.setPosition", {none, 0, 0}, "NO_OUTPUT");
        row("outputs.setEnabled", {none, true}, "NO_OUTPUT");
        row("outputs.setPrimary", {none}, "NO_OUTPUT");
        row("outputs.setHdr", {none, true}, "NO_OUTPUT");
        row("outputs.setHdr", {out, true}, "NOT_SUPPORTED");
        row("outputs.setSdrBrightness", {out, 1.0}, "INVALID_ARG", "nits");
        row("outputs.setMirror", {out, none}, "NO_OUTPUT");
        row("outputs.setVrr", {out, none}, "INVALID_ARG", "mode");
        row("outputs.setDirectScanout", {out, none}, "INVALID_ARG", "mode");
        row("outputs.setVfr", {out, none}, "INVALID_ARG", "mode");
        row("outputs.setColorManagement", {out, -1.0, 100.0, false}, "INVALID_ARG", "hdrMinLuminance");
        row("outputs.addCustomMode", {out, 1, 600, 60000}, "INVALID_ARG", "width");
        row("outputs.removeCustomMode", {none, 800, 600, 60000}, "NO_OUTPUT");
        row("outputs.removeCustomMode", {out, 800, 1, 60000}, "INVALID_ARG", "height");
        row("outputs.removeCustomMode", {out, 801, 601, 60000}, "NOT_SUPPORTED");
        row("outputs.setPower", {false, none}, "NO_OUTPUT");
        row("outputs.setEnabled", {out, false}, "NOT_SUPPORTED");
        row("outputs.layers", {none}, "NO_OUTPUT");
        row("outputs.confirm", {}, "NOTHING_TO_CONFIRM");
        row("outputs.configure", {QJsonValue(QJsonArray{})}, "INVALID_ARG", "changes");
        const QJsonArray noChange{QJsonObject{{QStringLiteral("output"), out}}};
        row("outputs.configure", {noChange, false, false, -1}, "INVALID_ARG", "revertAfter");
        // The fixture has no file for the state.
        row("outputs.configure", {noChange, false, true}, "NOT_SUPPORTED");
        row("outputs.applyProfile", {none}, "NO_PROFILE");
        row("outputs.applyProfile", {QString(), -1}, "INVALID_ARG", "revertAfter");
        row("outputs.saveProfile", {QString()}, "INVALID_ARG", "name");

        row("placement.retile", {none}, "NO_SCREEN");
        row("placement.resizeStep", {win, QJsonArray{QStringLiteral("middle")}, 10, 0}, "INVALID_ARG", "edges");
        row("placement.resizeStep", {win, QJsonArray{QStringLiteral("left"), QStringLiteral("middle")}, 10, 0},
            "INVALID_ARG", "edges");
        row("placement.resizeStep", {none, QJsonArray{QStringLiteral("left")}, 10, 0}, "NO_WINDOW");

        row("session.quit", {}, "NOT_CONFIRMED");
        row("session.quit", {false}, "NOT_CONFIRMED");
        row("config.reloadEngine", {}, "UNAVAILABLE");
        for (const char* const function : {"config.get", "config.unset"}) {
            for (const char* const path : {"", "none", "display", "display.none", "idle.lock", "startup.exec_once"}) {
                row(function, {QString::fromLatin1(path)}, "INVALID_ARG", "path");
            }
        }
        row("config.set", {none, 1}, "INVALID_ARG", "path");
        const auto refusedValue = [&row](const char* path, const QJsonValue& value) {
            row("config.set", {QString::fromLatin1(path), value}, "INVALID_ARG", "value");
        };
        refusedValue("display.vrr", QStringLiteral("sometimes"));
        refusedValue("display.vrr", QJsonValue::Null);
        refusedValue("effects.blurRadiusPx", 65);
        refusedValue("effects.blurRadiusPx", 1.5);
        refusedValue("outputs", QJsonArray{QJsonObject{{QStringLiteral("scale"), 2}}});
        refusedValue("input.devices",
                     QJsonArray{QJsonObject{{QStringLiteral("matchName"), QStringLiteral("Mouse")},
                                            {QStringLiteral("accelSped"), 1}}});
        refusedValue("startup.environment", QJsonObject{{QStringLiteral("LD_PRELOAD"), QStringLiteral("x")}});
        refusedValue("input.xkbLayout", QStringLiteral("no-such-layout"));

        row("effects.setBlur", {true, 65, 0.5}, "INVALID_ARG", "radiusPx");
        row("effects.setBlur", {true, -2, 0.5}, "INVALID_ARG", "radiusPx");
        row("effects.setBlur", {true, 10, 1.5}, "INVALID_ARG", "strength");
        row("effects.setBlur", {true, 10, -0.5}, "INVALID_ARG", "strength");
        row("binds.setSubmap", {none}, "NO_SUBMAP");
        row("binds.setSubmap", {QStringLiteral("bad space")}, "INVALID_ARG", "name");
        for (const char* const action : {"", "no-such-action", "close now", "workspace", "workspace 0", "workspace 65",
                                         "layout-mode bogus", "submap", "scratchpad ../escape", "plugin:onlyone"}) {
            row("binds.run", {QString::fromLatin1(action)}, "INVALID_ARG", "action");
        }
        row("binds.run", {QStringLiteral("workspace 64")}, "NO_WORKSPACE");
        row("binds.run", {QStringLiteral("scratchpad none")}, "NO_SCRATCHPAD");
        row("binds.run", {QStringLiteral("submap none")}, "NO_SUBMAP");
        row("binds.run", {QStringLiteral("tab-group-next")}, "NO_TAB_GROUP");
        row("binds.run", {QStringLiteral("plugin:demo:act left")}, "NOT_SUPPORTED");
        row("binds.run", {QStringLiteral("quit")}, "NOT_CONFIRMED");
        row("binds.run", {QStringLiteral("lock")}, "CALL_FAILED");
        row("binds.run", {QStringLiteral("reload-config")}, "INVALID_CONFIG");
        row("input.setLayoutGroup", {99}, "INVALID_ARG", "group");
        row("accessibility.setZoom", {-1.0}, "INVALID_ARG", "factor");
        row("accessibility.setZoomTracking", {none}, "INVALID_ARG", "mode");
        row("session.lock", {}, "UNAVAILABLE");
        row("test.touchDown", {0, 10.0, 20.0, none, true}, "NO_OUTPUT");
        row("test.touchDown", {0, 10.0, 20.0, QString(), true}, "NO_TOUCH_SCREEN");
        row("test.touchMotion", {0, 10.0, 20.0, none, true}, "NO_OUTPUT");
        row("session.inhibitIdle", {QStringLiteral(" "), 0, false}, "INVALID_ARG", "reason");
        row("session.inhibitIdle", {QStringLiteral("a film"), -1, false}, "INVALID_ARG", "minutes");
        row("session.releaseIdle", {none}, "NO_IDLE_HOLD");
        row("shortcuts.closeSession", {none}, "NO_SHORTCUT_SESSION");
        row("shortcuts.closeSession", {QString()}, "INVALID_ARG", "sessionId");
        row("plugins.enable", {none}, "NO_PLUGIN");
        row("test.capture", {QString(), QString()}, "UNAVAILABLE");
        QVERIFY2(wrong.isEmpty(), qPrintable(wrong.join(QLatin1Char('\n'))));
        QVERIFY(rows > 100);
    }

    /// Each action without an argument, with its effect. A new action needs a row here.
    void eachBindActionRuns()
    {
        Fixture f;
        QVERIFY(f.init());
        Compositor& comp = f.s.comp;
        comp.setWorkspaceConfig(WorkspaceConfig{.count = 3});
        struct Hooks
        {
            int locks = 0;
            int reloads = 0;
            int quits = 0;
        } hooks;
        comp.setBindActionHooks(BindActionHooks{
            .userData = &hooks,
            .onLock =
                [](void* data) {
                    return ++static_cast<Hooks*>(data)->locks > 0;
                },
            .onReloadConfig =
                [](void* data) {
                    return ++static_cast<Hooks*>(data)->reloads > 0;
                },
            .onQuit =
                [](void* data) {
                    return ++static_cast<Hooks*>(data)->quits > 0;
                },
        });
        const ViewId view = comp.activeView();
        QVERIFY(view.isValid());
        const auto number = [&comp](WorkspaceId id) {
            const WorkspaceHot* const hot = comp.workspaces().hot(id);
            return hot ? int(hot->number) : 0;
        };
        const auto shown = [&]() {
            return number(comp.activeWorkspaceForOutput(comp.outputs().ids().front()));
        };
        const auto home = [&]() {
            return number(comp.views().hot(view)->workspace);
        };
        const auto inGroup = [&]() {
            return comp.views().hot(view)->tabGroup.isValid();
        };
        const bool floats = comp.views().hot(view)->floating;
        const int windowsOfPip = int(comp.portalMirrors().size());
        const auto yes = []() {
            return true;
        };
        struct Row
        {
            const char* action;
            bool changed;
            std::function<bool()> worked;
        };
        // In this order: a row uses what the one before it left. The window is the only one, so no other gets the
        // focus.
        const std::vector<Row> rows{
            {"focus-last", false, yes},
            {"focus-next", false, yes},
            {"focus-prev", false, yes},
            {"focus-desktop", false, yes},
            {"focus-left", false, yes},
            {"focus-right", false, yes},
            {"focus-up", false, yes},
            {"focus-down", false, yes},
            {"switch-windows", false, yes},
            {"switch-windows-prev", false, yes},
            {"switch-app-windows", false, yes},
            {"switch-app-windows-prev", false, yes},
            {"maximize", true,
             [&]() {
                 return comp.isViewMaximized(view);
             }},
            {"maximize", true,
             [&]() {
                 return !comp.isViewMaximized(view);
             }},
            {"fullscreen", true,
             [&]() {
                 return comp.isViewFullscreen(view);
             }},
            {"fullscreen", true,
             [&]() {
                 return !comp.isViewFullscreen(view);
             }},
            {"toggle-floating", true,
             [&]() {
                 return comp.views().hot(view)->floating != floats;
             }},
            {"toggle-private", true,
             [&]() {
                 return comp.isViewPrivate(view);
             }},
            {"toggle-pip", true,
             [&]() {
                 return int(comp.portalMirrors().size()) == windowsOfPip + 1;
             }},
            {"tab-group-create", true, inGroup},
            {"tab-group-create", false, inGroup},
            {"tab-group-next", false, inGroup},
            {"tab-group-prev", false, inGroup},
            {"tab-group-ungroup", true,
             [&]() {
                 return !inGroup();
             }},
            {"workspace-prev", false,
             [&]() {
                 return shown() == 1;
             }},
            {"move-to-workspace-next", true,
             [&]() {
                 return home() == 2 && shown() == 2;
             }},
            {"move-to-workspace-prev", true,
             [&]() {
                 return home() == 1 && shown() == 1;
             }},
            {"workspace-next", true,
             [&]() {
                 return shown() == 2;
             }},
            {"workspace-prev", true,
             [&]() {
                 return shown() == 1;
             }},
            {"workspace 1", false, yes},
            {"workspace 3", true,
             [&]() {
                 return shown() == 3;
             }},
            {"workspace 1", true,
             [&]() {
                 return shown() == 1;
             }},
            {"move-to-workspace 1", false, yes},
            {"overview", true,
             [&]() {
                 return comp.isWorkspaceOverview();
             }},
            {"overview", true,
             [&]() {
                 return !comp.isWorkspaceOverview();
             }},
            {"tag-clear", false, yes},
            {"tag-view code", true, yes},
            {"tag-view code", false, yes},
            {"workspace 1", true, yes},
            {"workspace 1", false, yes},
            {"tag-clear", false, yes},
            {"tag-view code", true, yes},
            {"tag-clear", true, yes},
            {"tag-toggle code", true, yes},
            {"tag-toggle code", true, yes},
            {"layout-mode-next", true, yes},
            {"zoom-out", false, yes},
            {"zoom-in", true,
             [&]() {
                 return comp.accessibilityState().zoomFactor > 1.0F;
             }},
            {"zoom-reset", true,
             [&]() {
                 return comp.accessibilityState().zoomFactor == 1.0F;
             }},
            {"layout-next", false, yes},
            {"submap-reset", false, yes},
            {"submap resize", true,
             [&]() {
                 return comp.input().activeSubmap() == "resize";
             }},
            {"submap-reset", true,
             [&]() {
                 return comp.input().activeSubmap().empty();
             }},
            {"submap resize", true, yes},
            {"submap reset", true,
             [&]() {
                 return comp.input().activeSubmap().empty();
             }},
            {"submap default", false, yes},
            {"lock", true,
             [&]() {
                 return hooks.locks == 1;
             }},
            {"reload-config", true,
             [&]() {
                 return hooks.reloads == 1;
             }},
            {"quit", true,
             [&]() {
                 return hooks.quits == 1;
             }},
            {"minimize", true,
             [&]() {
                 return comp.views().hot(view)->minimized;
             }},
        };
        const QString binds = QStringLiteral("binds");
        const QString run = QStringLiteral("run");
        QStringList wrong;
        QSet<QString> ran;
        for (const Row& row : rows) {
            const QString action = QString::fromLatin1(row.action);
            if (!comp.activeView().isValid()) {
                comp.focusView(view);
            }
            const auto reply = f.call(binds, run, {action, action == QLatin1String("quit")});
            const QJsonValue changed = reply.result.toObject().value(QStringLiteral("changed"));
            if (reply.isError() || changed != QJsonValue(row.changed) || !row.worked()) {
                wrong.append(QStringLiteral("%1: %2 %3, changed %4, worked %5")
                                 .arg(action, reply.errorCode, reply.errorMessage)
                                 .arg(changed.toBool())
                                 .arg(row.worked()));
            }
            ran.insert(action.section(QLatin1Char(' '), 0, 0));
        }
        QVERIFY2(wrong.isEmpty(), qPrintable(wrong.join(QLatin1Char('\n'))));

        // Now no window is active.
        const auto windowless = f.call(binds, run, {QStringLiteral("close")});
        QCOMPARE(windowless.errorCode, QStringLiteral("NO_WINDOW"));
        ran.insert(QStringLiteral("close"));
        const QJsonArray actions = f.call(binds, QStringLiteral("actions")).result.toArray();
        QCOMPARE(actions.size(), qsizetype(bindActions().size()));
        for (const QJsonValue& action : actions) {
            const QString name = action.toObject().value(QStringLiteral("name")).toString();
            const bool hasArgument = !action.toObject().value(QStringLiteral("arguments")).toArray().isEmpty();
            QVERIFY2(hasArgument || ran.contains(name), qPrintable(name));
        }
        comp.setBindActionHooks({});
    }

    void aFocusActionTellsThatAnotherWindowIsActive_data()
    {
        QTest::addColumn<QString>("action");
        for (const char* const action :
             {"focus-last", "focus-next", "focus-prev", "focus-left", "switch-windows", "switch-windows-prev"}) {
            QTest::newRow(action) << QString::fromLatin1(action);
        }
    }
    void aFocusActionTellsThatAnotherWindowIsActive()
    {
        QFETCH(QString, action);
        Fixture f;
        QVERIFY(f.init());
        QVERIFY(f.s.openNew());
        f.s.comp.focusView(f.s.newView);
        // Placement can have moved the windows, and focus-left needs them side by side.
        QVERIFY(f.s.comp.setViewGeometry(f.s.oldView, RectI{100, 100, 300, 200}));
        QVERIFY(f.s.comp.setViewGeometry(f.s.newView, RectI{700, 100, 300, 200}));
        const auto reply = f.call(QStringLiteral("binds"), QStringLiteral("run"), {action});
        QVERIFY2(!reply.isError(), qPrintable(reply.errorMessage));
        QCOMPARE(reply.result.toObject().value(QStringLiteral("changed")), QJsonValue(true));
        QCOMPARE(f.s.comp.activeView(), f.s.oldView);
    }

    void aBindActionForTheWorkspaceEndsThePins()
    {
        Fixture f;
        QVERIFY(f.init());
        f.s.comp.setWorkspaceConfig(WorkspaceConfig{.count = 2});
        const ViewId view = f.s.comp.activeView();
        const std::array pins{f.s.comp.workspaceByNumber(1), f.s.comp.workspaceByNumber(2)};
        QVERIFY(f.s.comp.setViewWorkspaces(view, pins));
        for (const bool changed : {true, false}) {
            const auto reply =
                f.call(QStringLiteral("binds"), QStringLiteral("run"), {QStringLiteral("move-to-workspace 1")});
            QVERIFY2(!reply.isError(), qPrintable(reply.errorMessage));
            QCOMPARE(reply.result.toObject().value(QStringLiteral("changed")), QJsonValue(changed));
            QVERIFY(!f.s.comp.views().hot(view)->hasPinnedWorkspaces);
        }
        // The home of the window is the next workspace, and the pin shows it on this one.
        const std::array pinsHere{f.s.comp.workspaceByNumber(2), f.s.comp.workspaceByNumber(1)};
        QVERIFY(f.s.comp.setViewWorkspaces(view, pinsHere));
        QCOMPARE(f.s.comp.views().hot(view)->workspace, pinsHere.front());
        const auto reply =
            f.call(QStringLiteral("binds"), QStringLiteral("run"), {QStringLiteral("move-to-workspace-next")});
        QVERIFY2(!reply.isError(), qPrintable(reply.errorMessage));
        QCOMPARE(reply.result.toObject().value(QStringLiteral("changed")), QJsonValue(true));
        QCOMPARE(f.s.comp.activeWorkspace(), pinsHere.front());
        QVERIFY(!f.s.comp.views().hot(view)->hasPinnedWorkspaces);
    }

    void aTagThatDoesNotFitIsAnError()
    {
        Fixture f;
        QVERIFY(f.init());
        const OutputId output = f.s.comp.outputs().ids().front();
        for (int i = 0; i < 64; ++i) {
            const std::array tags{"tag" + std::to_string(i)};
            QVERIFY(f.s.comp.setActiveTags(tags, output));
        }
        for (const char* const action : {"tag-view more", "tag-toggle more"}) {
            const auto reply = f.call(QStringLiteral("binds"), QStringLiteral("run"), {QString::fromLatin1(action)});
            QCOMPARE(reply.errorCode, QStringLiteral("CALL_FAILED"));
        }
    }

    /// The action locks the session before its answer goes out. The answer is not a refusal then.
    void theLockActionAnswers()
    {
        Fixture f;
        QVERIFY(f.init());
        struct Lock
        {
            LockScreen screen;
            Compositor* comp = nullptr;
        } lock;
        lock.comp = &f.s.comp;
        f.s.comp.setBindActionHooks(BindActionHooks{.userData = &lock, .onLock = [](void* data) {
                                                        auto* const self = static_cast<Lock*>(data);
                                                        return self->screen.lock(*self->comp);
                                                    }});
        const auto reply = f.call(QStringLiteral("binds"), QStringLiteral("run"), {QStringLiteral("lock")});
        QVERIFY(f.s.comp.isSessionLocked());
        QVERIFY2(!reply.isError(), qPrintable(reply.errorCode));
        QCOMPARE(reply.result.toObject().value(QStringLiteral("changed")), QJsonValue(true));
        f.s.comp.setBindActionHooks({});
        lock.screen.unlock(f.s.comp);
    }

    /// The names that a configuration file can have. The parser takes these and no other ones.
    void theBindActionsAreTheKnownOnes()
    {
        const QStringList known{QStringLiteral("close"),
                                QStringLiteral("maximize"),
                                QStringLiteral("fullscreen"),
                                QStringLiteral("minimize"),
                                QStringLiteral("toggle-floating"),
                                QStringLiteral("workspace-next"),
                                QStringLiteral("workspace-prev"),
                                QStringLiteral("workspace 1"),
                                QStringLiteral("move-to-workspace 64"),
                                QStringLiteral("move-to-workspace-next"),
                                QStringLiteral("move-to-workspace-prev"),
                                QStringLiteral("focus-last"),
                                QStringLiteral("switch-windows"),
                                QStringLiteral("switch-windows-prev"),
                                QStringLiteral("switch-app-windows"),
                                QStringLiteral("switch-app-windows-prev"),
                                QStringLiteral("focus-next"),
                                QStringLiteral("focus-prev"),
                                QStringLiteral("focus-desktop"),
                                QStringLiteral("overview"),
                                QStringLiteral("layout-mode-next"),
                                QStringLiteral("layout-mode luau custom/deck.luau"),
                                QStringLiteral("tab-group-create"),
                                QStringLiteral("tab-group-next"),
                                QStringLiteral("tab-group-prev"),
                                QStringLiteral("tab-group-ungroup"),
                                QStringLiteral("tag-clear"),
                                QStringLiteral("tag-view code"),
                                QStringLiteral("tag-toggle docs"),
                                QStringLiteral("toggle-pip"),
                                QStringLiteral("toggle-private"),
                                QStringLiteral("focus-left"),
                                QStringLiteral("focus-right"),
                                QStringLiteral("focus-up"),
                                QStringLiteral("focus-down"),
                                QStringLiteral("scratchpad term"),
                                QStringLiteral("zoom-in"),
                                QStringLiteral("zoom-out"),
                                QStringLiteral("zoom-reset"),
                                QStringLiteral("layout-next"),
                                QStringLiteral("lock"),
                                QStringLiteral("reload-config"),
                                QStringLiteral("submap resize"),
                                QStringLiteral("submap-reset"),
                                QStringLiteral("quit")};
        QStringList names;
        for (const QString& action : known) {
            QVERIFY2(isValidCompositorAction(action.toStdString()), qPrintable(action));
            QVERIFY2(isValidCompositorAction(action.toUpper().toStdString()) || action.contains(QLatin1Char(' ')),
                     qPrintable(action));
            names.append(action.section(QLatin1Char(' '), 0, 0));
        }
        QStringList listed;
        for (const BindActionInfo& info : bindActions()) {
            listed.append(QString::fromLatin1(info.name));
        }
        QCOMPARE(listed, names);
    }

    void eachBindActionFollowsTheLock()
    {
        Fixture f;
        QVERIFY(f.init());
        LockScreen lock;
        QVERIFY(lock.lock(f.s.comp));
        const QSet<QString> allowed{QStringLiteral("zoom-in"),    QStringLiteral("zoom-out"),
                                    QStringLiteral("zoom-reset"), QStringLiteral("layout-next"),
                                    QStringLiteral("lock"),       QStringLiteral("submap-reset")};
        const QHash<QString, QString> arguments{{QStringLiteral("workspace"), QStringLiteral(" 1")},
                                                {QStringLiteral("move-to-workspace"), QStringLiteral(" 1")},
                                                {QStringLiteral("layout-mode"), QStringLiteral(" floating")},
                                                {QStringLiteral("tag-view"), QStringLiteral(" code")},
                                                {QStringLiteral("tag-toggle"), QStringLiteral(" code")},
                                                {QStringLiteral("scratchpad"), QStringLiteral(" term")},
                                                {QStringLiteral("submap"), QStringLiteral(" resize")}};
        for (const BindActionInfo& info : bindActions()) {
            const QString name = QString::fromLatin1(info.name);
            const auto reply =
                f.call(QStringLiteral("binds"), QStringLiteral("run"), {name + arguments.value(name), true});
            QCOMPARE(info.allowedWhenLocked, allowed.contains(name));
            QVERIFY2((reply.errorCode == QLatin1String("SESSION_LOCKED")) != info.allowedWhenLocked,
                     qPrintable(name + QLatin1Char(' ') + reply.errorCode));
        }
        QVERIFY(f.s.comp.isSessionLocked());
        lock.unlock(f.s.comp);
    }

    void theKeyboardLayoutSteps()
    {
        Fixture f;
        QVERIFY(f.init());
        const QString input = QStringLiteral("input");
        const auto step = [&](const char* function) {
            return f.call(input, QString::fromLatin1(function)).result;
        };
        const QJsonValue changed(QJsonObject{{QStringLiteral("changed"), true}});
        QCOMPARE(step("nextLayout"), QJsonValue(QJsonObject{{QStringLiteral("changed"), false}}));
        KeyboardConfig keyboard = f.s.comp.input().keyboardConfig();
        keyboard.layout = "us,de,fr";
        QVERIFY(f.s.comp.setKeyboardConfig(keyboard));
        QVERIFY(f.subscribe(input, QStringLiteral("layoutChanged")));
        const auto status = [&]() {
            return f.call(input, QStringLiteral("status")).result.toObject();
        };
        QCOMPARE(status().value(QStringLiteral("layouts")).toArray().size(), 3);
        QCOMPARE(step("previousLayout"), changed);
        QCOMPARE(status().value(QStringLiteral("layoutIndex")).toInt(), 2);
        QCOMPARE(step("nextLayout"), changed);
        QCOMPARE(status().value(QStringLiteral("layoutIndex")).toInt(), 0);
        QCOMPARE(step("nextLayout"), changed);
        QCOMPARE(status().value(QStringLiteral("layoutName")),
                 status().value(QStringLiteral("layouts")).toArray().at(1));
        QTRY_COMPARE(std::ranges::count(f.events, QStringLiteral("input.layoutChanged"), &Fixture::Event::name), 3);
    }

    void eachChangeOfTheLayoutGivesAnEvent()
    {
        Fixture f;
        QVERIFY(f.init());
        Compositor& comp = f.s.comp;
        QVERIFY(f.s.openNew());
        QVERIFY(f.subscribe(QStringLiteral("input"), QStringLiteral("layoutChanged")));
        QVERIFY(f.subscribe(QStringLiteral("input"), QStringLiteral("statusChanged")));
        KeyboardConfig keyboard = comp.input().keyboardConfig();
        keyboard.layout = "us,de";
        keyboard.perWindowLayout = true;
        QVERIFY(comp.setKeyboardConfig(keyboard));
        // The active layout is the same one, but there is a second one now.
        const QJsonArray settings = f.take("input.statusChanged");
        QCOMPARE(settings.size(), 1);
        QCOMPARE(settings.first().toObject().value(QStringLiteral("layoutCount")).toInt(), 2);
        QVERIFY(settings.first().toObject().contains(QStringLiteral("layoutName")));

        const auto indexes = [&f]() {
            QJsonArray all;
            for (const QJsonValue& layout : f.take("input.layoutChanged")) {
                all.append(layout.toObject().value(QStringLiteral("index")));
            }
            return all;
        };
        comp.focusView(f.s.oldView);
        QCOMPARE(indexes(), QJsonArray());
        QVERIFY(!f.call(QStringLiteral("input"), QStringLiteral("setLayoutGroup"), {1}).isError());
        QCOMPARE(indexes(), QJsonArray{1});
        QVERIFY(!f.call(QStringLiteral("binds"), QStringLiteral("run"), {QStringLiteral("layout-next")}).isError());
        QCOMPARE(indexes(), QJsonArray{0});
        QVERIFY(!f.call(QStringLiteral("binds"), QStringLiteral("run"), {QStringLiteral("layout-next")}).isError());
        QCOMPARE(indexes(), QJsonArray{1});
        // The other window has the first layout.
        comp.focusView(f.s.newView);
        QCOMPARE(indexes(), QJsonArray{0});
        comp.focusView(f.s.oldView);
        QCOMPARE(indexes(), QJsonArray{1});
        // Both changes come in one turn, and the end is the start.
        comp.focusView(f.s.newView);
        comp.focusView(f.s.oldView);
        QCOMPARE(indexes(), QJsonArray());

        // Another keymap with the same index has another name.
        QVERIFY(comp.setKeyboardLayout(0));
        QCOMPARE(indexes(), QJsonArray{0});
        keyboard.layout = "fr";
        QVERIFY(comp.setKeyboardConfig(keyboard));
        const QJsonArray french = f.take("input.layoutChanged");
        QCOMPARE(french.size(), 1);
        QCOMPARE(french.first().toObject().value(QStringLiteral("name")).toString(), QStringLiteral("French"));
    }

    void aCursorOrFocusSettingGivesAnEvent()
    {
        Fixture f;
        QVERIFY(f.init());
        QVERIFY(f.subscribe(QStringLiteral("input"), QStringLiteral("statusChanged")));
        CursorConfig cursor = f.s.comp.input().cursorConfig();
        cursor.size = 48;
        f.s.comp.setCursorConfig(cursor);
        FocusConfig focus = f.s.comp.input().focusConfig();
        focus.middleClickPaste = !focus.middleClickPaste;
        f.s.comp.setFocusConfig(focus);
        const QJsonArray changed = f.take("input.statusChanged");
        QCOMPARE(changed.size(), 1);
        QCOMPARE(changed.first().toObject().value(QStringLiteral("cursorSize")).toInt(), 48);
        QCOMPARE(changed.first().toObject().value(QStringLiteral("middleClickPaste")).toBool(), focus.middleClickPaste);
        QCOMPARE(changed.first().toObject().keys(),
                 f.call(QStringLiteral("input"), QStringLiteral("status")).result.toObject().keys());
        f.s.comp.setFocusConfig(focus);
        QCOMPARE(f.take("input.statusChanged"), QJsonArray());

        InputDeviceConfigs devCfg = f.s.comp.input().inputDeviceConfigs();
        devCfg.touch.outputName = "OUT-1";
        f.s.comp.setInputDeviceConfigs(devCfg);
        const QJsonArray touchChanged = f.take("input.statusChanged");
        QCOMPARE(touchChanged.size(), 1);
        QCOMPARE(touchChanged.first()
                     .toObject()
                     .value(QStringLiteral("touch"))
                     .toObject()
                     .value(QStringLiteral("outputName"))
                     .toString(),
                 QStringLiteral("OUT-1"));
        f.s.comp.setVirtualTouchConnected(true);
        const QJsonArray capChanged = f.take("input.statusChanged");
        QCOMPARE(capChanged.size(), 1);
        QCOMPARE(capChanged.first().toObject().value(QStringLiteral("hasTouch")).toBool(), true);
        QCOMPARE(capChanged.first().toObject().value(QStringLiteral("touchDeviceCount")).toInt(), 1);
    }

    void anInputDeviceComesAndGoes()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/false));
        auto* const backend = dynamic_cast<LockTest::PresentingMockBackend*>(f.s.comp.backend());
        QVERIFY(backend);
        const QString input = QStringLiteral("input");
        QVERIFY(f.subscribe(input, QStringLiteral("deviceAdded")));
        QVERIFY(f.subscribe(input, QStringLiteral("deviceRemoved")));
        const auto setDevices = [&](const std::vector<InputDeviceInfo>& devices) {
            backend->inputDevices = devices;
            f.s.comp.notifyStateChanged(StatePart::InputDevices);
            (void)f.call(input, QStringLiteral("devices"));
        };
        const InputDeviceInfo mouse{.sysname = "event3", .name = "Mouse", .type = "mouse", .hasPointer = true};
        const InputDeviceInfo board{.sysname = "event4", .name = "Keyboard", .type = "keyboard", .hasKeyboard = true};
        setDevices({mouse, board});
        QCOMPARE(f.events.size(), 2);
        const QJsonArray listed = f.call(input, QStringLiteral("devices")).result.toArray();
        QCOMPARE(f.take("input.deviceAdded"), listed);

        setDevices({board});
        QCOMPARE(f.events.size(), 1);
        QCOMPARE(f.take("input.deviceRemoved"),
                 (QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("event3")},
                                         {QStringLiteral("name"), QStringLiteral("Mouse")}}}));
        setDevices({board});
        QCOMPARE(f.events.size(), 0);

        // The settings of a device are those of its type, and an entry for the device wins. It stays the same device.
        setDevices({mouse, board});
        f.events.clear();
        const QJsonArray entries{QJsonObject{{QStringLiteral("matchName"), QStringLiteral("mouse")},
                                             {QStringLiteral("accelProfile"), QStringLiteral("flat")}}};
        const auto set = [&f](const QString& path, const QJsonValue& value) {
            return !f.call(QStringLiteral("config"), QStringLiteral("set"), {path, value, false}).isError();
        };
        QVERIFY(set(QStringLiteral("input.devices"), entries));
        QVERIFY(set(QStringLiteral("input.mouse.scrollFactor"), 2));
        setDevices({mouse, board});
        QCOMPARE(f.events.size(), 0);
        const QJsonArray now = f.call(input, QStringLiteral("devices")).result.toArray();
        const QJsonObject settings = now.first().toObject().value(QStringLiteral("settings")).toObject();
        QCOMPARE(settings.value(QStringLiteral("accelProfile")), QJsonValue(QStringLiteral("flat")));
        QCOMPARE(settings.value(QStringLiteral("scrollFactor")), QJsonValue(2));
        QCOMPARE(settings.value(QStringLiteral("naturalScroll")), QJsonValue(false));
        QVERIFY(!settings.contains(QStringLiteral("tapToClick")));
        QCOMPARE(now.last().toObject().value(QStringLiteral("settings")), QJsonValue(QJsonObject()));
        setDevices({board});
        f.events.clear();

        // Another device has the name in the kernel that the keyboard had.
        InputDeviceInfo pen = mouse;
        pen.sysname = board.sysname;
        setDevices({pen});
        QCOMPARE(f.events.size(), 2);
        QCOMPARE(f.events.at(0).name, QStringLiteral("input.deviceRemoved"));
        QCOMPARE(f.events.at(1).name, QStringLiteral("input.deviceAdded"));
    }

    void aChangeOfTheTagsGivesAnEvent()
    {
        Fixture f;
        QVERIFY(f.init());
        const QString workspaces = QStringLiteral("workspaces");
        const char* const changed = "workspaces.tagsChanged";
        QVERIFY(f.subscribe(workspaces, QStringLiteral("tagsChanged")));
        const auto listed = [&]() {
            return QJsonArray{f.call(workspaces, QStringLiteral("listTags")).result};
        };
        const auto call = [&](const char* function, const QJsonArray& args) {
            return !f.call(workspaces, QString::fromLatin1(function), args).isError();
        };
        QVERIFY(call("setActiveTags", {QJsonArray{QStringLiteral("mail")}}));
        const QJsonArray first = f.take(changed);
        QCOMPARE(first, listed());
        QCOMPARE(first.first().toObject().value(QStringLiteral("activeTags")).toArray(),
                 QJsonArray{QStringLiteral("mail")});
        QVERIFY(call("setActiveTags", {QJsonArray{QStringLiteral("mail")}}));
        QCOMPARE(f.take(changed), QJsonArray());
        QVERIFY(call("toggleActiveTag", {QStringLiteral("news")}));
        QCOMPARE(f.take(changed), listed());
        QVERIFY(call("clearActiveTags", {}));
        QCOMPARE(f.take(changed), listed());
        // A change of the workspace ends the view of the tags.
        for (const char* const mode : {"global", "per-output"}) {
            QVERIFY(call("setMode", {QString::fromLatin1(mode)}));
            QVERIFY(call("setActiveTags", {QJsonArray{QStringLiteral("mail")}, f.outputName()}));
            (void)f.take(changed);
            QVERIFY(!f.call(QStringLiteral("binds"), QStringLiteral("run"), {QStringLiteral("workspace 1")}).isError());
            const QJsonArray ended = f.take(changed);
            QCOMPARE(ended, listed());
            QCOMPARE(ended.first()
                         .toObject()
                         .value(QStringLiteral("perOutputActiveTags"))
                         .toObject()
                         .value(f.outputName())
                         .toArray(),
                     QJsonArray());
        }
        QVERIFY(call("setMode", {QStringLiteral("global")}));
        (void)f.take(changed);
        // A window brings a new tag.
        QVERIFY(f.s.comp.addViewTag(f.s.oldView, "chat"));
        QCOMPARE(f.take(changed), listed());
        // The list has a part for each output.
        const OutputId added = f.s.comp.addOutput(OutputSpec{.name = "OUT-9", .width = 800, .height = 600, .x = 1280});
        QVERIFY(added.isValid());
        QCOMPARE(f.take(changed), listed());
        QVERIFY(f.s.comp.removeOutput(added));
        QCOMPARE(f.take(changed), listed());
    }

    void aChangeOfTheWorkspaceSettingsGivesAnEvent()
    {
        Fixture f;
        QVERIFY(f.init());
        const QString workspaces = QStringLiteral("workspaces");
        const QString privateTags = QStringLiteral("privateTags");
        const QString redactionMode = QStringLiteral("redactionMode");
        const char* const changed = "workspaces.settingsChanged";
        QVERIFY(f.subscribe(workspaces, QStringLiteral("settingsChanged")));
        const auto settings = [&]() {
            return QJsonArray{f.call(workspaces, QStringLiteral("settings")).result};
        };
        QVERIFY(!f.call(workspaces, QStringLiteral("setMode"), {QStringLiteral("per-output")}).isError());
        QCOMPARE(f.take(changed), settings());
        QVERIFY(!f.call(workspaces, QStringLiteral("setMode"), {QStringLiteral("per-output")}).isError());
        QCOMPARE(f.take(changed), QJsonArray());
        QVERIFY(!f.call(workspaces, QStringLiteral("setTagPrivate"), {QStringLiteral("bank"), true}).isError());
        const QJsonArray tagged = f.take(changed);
        QCOMPARE(tagged, settings());
        QCOMPARE(tagged.first().toObject().value(privateTags).toArray(), QJsonArray{QStringLiteral("bank")});
        QVERIFY(!f.call(workspaces, QStringLiteral("setPrivacyRedactionMode"), {QStringLiteral("omit")}).isError());
        QCOMPARE(f.take(changed).first().toObject().value(redactionMode).toString(), QStringLiteral("omit"));

        // Which tags are private does not go out behind the lock.
        {
            LockScreen unchanged;
            QVERIFY(unchanged.lock(f.s.comp));
            unchanged.unlock(f.s.comp);
            QVERIFY(!f.s.comp.isSessionLocked());
            QCOMPARE(f.take(changed), QJsonArray());
        }
        LockScreen lock;
        QVERIFY(lock.lock(f.s.comp));
        QVERIFY(f.s.comp.setTagPrivate("doctor", true));
        for (const QJsonArray& all : {f.take(changed), settings()}) {
            QCOMPARE(all.size(), 1);
            QVERIFY(!all.first().toObject().contains(privateTags));
            QVERIFY(!all.first().toObject().contains(redactionMode));
            QVERIFY(all.first().toObject().contains(QStringLiteral("mode")));
        }
        lock.unlock(f.s.comp);
        QVERIFY(!f.s.comp.isSessionLocked());
        const QJsonArray after = f.take(changed);
        QCOMPARE(after, settings());
        QCOMPARE(after.first().toObject().value(privateTags).toArray().size(), 2);
    }

    void aChangeOfTheEffectsGivesAnEvent()
    {
        Fixture f;
        QVERIFY(f.init());
        const QString effects = QStringLiteral("effects");
        QVERIFY(f.subscribe(effects, QStringLiteral("statusChanged")));
        QVERIFY(f.subscribe(effects, QStringLiteral("reloaded")));
        const EffectsConfig before = f.s.comp.effectsConfig();
        const auto run = [&](const char* function, const QJsonArray& args) {
            return !f.call(effects, QString::fromLatin1(function), args).isError();
        };
        QVERIFY(run("setBlur", {!before.blurEnabled, 17}));
        QVERIFY(run("setWobbly", {!before.wobblyEnabled}));
        const QJsonArray changed = f.take("effects.statusChanged");
        QCOMPARE(changed.size(), 2);
        QCOMPARE(changed.at(0).toObject().value(QStringLiteral("blurRadiusPx")).toInt(), 17);
        QCOMPARE(changed.at(1).toObject().value(QStringLiteral("wobblyEnabled")).toBool(), !before.wobblyEnabled);
        QCOMPARE(changed.at(1).toObject().keys(), f.call(effects, QStringLiteral("status")).result.toObject().keys());
        QVERIFY(run("setWobbly", {!before.wobblyEnabled}));
        QCOMPARE(f.take("effects.statusChanged"), QJsonArray());

        // Several reloads in one turn give one event, also when no value changed.
        f.placement->reloadWindowRules();
        f.placement->reloadWindowRules();
        const QJsonArray reloaded = f.take("effects.reloaded");
        QCOMPARE(reloaded.size(), 1);
        QCOMPARE(reloaded.first().toObject().value(QStringLiteral("ruleCount")).toInt(-1),
                 f.placement->loadedRuleCount());
        QVERIFY(run("reloadRules", {}));
        QCOMPARE(f.take("effects.reloaded").size(), 1);
    }

    void aChangeOfTheMagnifierHasItsState()
    {
        Fixture f;
        QVERIFY(f.init());
        const QString accessibility = QStringLiteral("accessibility");
        QVERIFY(f.subscribe(accessibility, QStringLiteral("changed")));
        // Both in one turn.
        f.s.comp.setZoomFactor(2.0F);
        f.s.comp.setInvertColors(true);
        const QJsonArray changed = f.take("accessibility.changed");
        QCOMPARE(changed.size(), 1);
        QCOMPARE(changed, QJsonArray{f.call(accessibility, QStringLiteral("status")).result});
        QCOMPARE(changed.first().toObject().value(QStringLiteral("zoom")).toDouble(), 2.0);
        QVERIFY(changed.first().toObject().value(QStringLiteral("invertColors")).toBool());
    }

    void aCenterThatFollowsThePointerGivesNoEvent()
    {
        Fixture f;
        QVERIFY(f.init());
        QVERIFY(f.subscribe(QStringLiteral("accessibility"), QStringLiteral("changed")));
        f.s.comp.setZoomFactor(2.0F);
        for (const bool follows : {true, false}) {
            f.s.comp.setZoomFollowPointer(follows);
            f.s.comp.setZoomCenter(0.5F, 0.5F);
            (void)f.take("accessibility.changed");
            f.s.comp.setZoomCenter(0.25F, 0.25F);
            QCOMPARE(f.take("accessibility.changed").size(), follows ? 0 : 1);
        }
        // Nothing follows the pointer while the magnifier is off.
        f.s.comp.setZoomFollowPointer(true);
        f.s.comp.setZoomFactor(1.0F);
        (void)f.take("accessibility.changed");
        f.s.comp.setZoomCenter(0.75F, 0.75F);
        QCOMPARE(f.take("accessibility.changed").size(), 1);
    }

    void theActiveProjectGivesItsEvents()
    {
        Fixture f;
        QVERIFY(f.init());
        const QString session = QStringLiteral("session");
        for (const char* const event : {"activeProjectChanged", "projectSessionDeleted"}) {
            QVERIFY(f.subscribe(session, QString::fromLatin1(event)));
        }
        const auto active = [&]() {
            return f.call(session, QStringLiteral("activeProject")).result.toObject();
        };
        const auto run = [&](const char* function, const char* name) {
            return !f.call(session, QString::fromLatin1(function), {QString::fromLatin1(name)}).isError();
        };
        const auto project = [](const char* name) {
            return QJsonObject{{QStringLiteral("name"), QString::fromLatin1(name)}};
        };
        QCOMPARE(active(), project(""));
        QVERIFY(run("saveProjectSession", "work"));
        QCOMPARE(f.take("session.activeProjectChanged"), QJsonArray{project("work")});
        QVERIFY(run("saveProjectSession", "work"));
        QCOMPARE(f.take("session.activeProjectChanged"), QJsonArray());
        QVERIFY(run("saveProjectSession", "play"));
        QCOMPARE(f.take("session.activeProjectChanged"), QJsonArray{project("play")});
        QVERIFY(run("restoreProjectSession", "work"));
        QCOMPARE(f.take("session.activeProjectChanged"), QJsonArray{project("work")});
        // Capital letters make another project session.
        QVERIFY(run("saveProjectSession", "Work"));
        QCOMPARE(f.take("session.activeProjectChanged"), QJsonArray{project("Work")});
        QCOMPARE(active(), project("Work"));
        QVERIFY(run("restoreProjectSession", "work"));
        QCOMPARE(f.take("session.activeProjectChanged"), QJsonArray{project("work")});
        QVERIFY(run("deleteProjectSession", "work"));
        QCOMPARE(f.events.size(), 1);
        QCOMPARE(f.take("session.projectSessionDeleted"), QJsonArray{project("work")});
        QCOMPARE(active(), project("work"));
        QVERIFY(!run("deleteProjectSession", "work"));
        QCOMPARE(f.take("session.projectSessionDeleted"), QJsonArray());
    }

    void theOrderOfTheWindowsGivesAnEvent()
    {
        Fixture f;
        QVERIFY(f.init());
        const char* const changed = "windows.stackingChanged";
        QVERIFY(f.subscribe(QStringLiteral("windows"), QStringLiteral("stackingChanged")));
        const QString old = f.stableId();
        const auto order = [](const QStringList& ids) {
            return QJsonArray{QJsonObject{{QStringLiteral("windowIds"), QJsonArray::fromStringList(ids)}}};
        };
        QVERIFY(f.s.openNew());
        const QString opened = QString::fromStdString(f.s.comp.views().cold(f.s.newView)->stableId);
        const QJsonArray two = f.take(changed);
        QVERIFY(!two.isEmpty());
        QCOMPARE(QJsonArray{two.last()}, order({old, opened}));
        const auto raise = [&](const QString& window) {
            return !f.call(QStringLiteral("windows"), QStringLiteral("raise"), {window}).isError();
        };
        QVERIFY(raise(old));
        QCOMPARE(f.take(changed), order({opened, old}));
        QVERIFY(raise(old));
        QCOMPARE(f.take(changed), QJsonArray());
        f.s.newWindow.reset();
        f.s.pump();
        QCOMPARE(f.take(changed), order({old}));
    }

    void anOutputTellsItsFullscreenWindow()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        const QString outputs = QStringLiteral("outputs");
        QVERIFY(f.subscribe(outputs, QStringLiteral("outputChanged")));
        const auto fullscreen = [&]() {
            QJsonArray all;
            for (const QJsonValue& output : f.call(outputs, QStringLiteral("list")).result.toArray()) {
                all.append(output.toObject().value(QStringLiteral("fullscreen")));
            }
            return all;
        };
        // The outputs whose last event has the value.
        const auto told = [&](bool value) {
            QStringList names;
            f.s.pump();
            f.s.comp.applyCommits();
            for (const QJsonValue& output : f.take("outputs.outputChanged")) {
                if (output.toObject().value(QStringLiteral("fullscreen")).toBool() == value) {
                    names.append(output.toObject().value(QStringLiteral("name")).toString());
                }
            }
            names.removeDuplicates();
            return names;
        };
        QCOMPARE(fullscreen(), (QJsonArray{false, false}));
        (void)told(false);
        QVERIFY(f.s.comp.setViewFullscreen(f.s.oldView, true));
        QCOMPARE(told(true), QStringList{QStringLiteral("OUT-1")});
        QCOMPARE(fullscreen(), (QJsonArray{true, false}));
        QCOMPARE(told(true), QStringList());
        // Another workspace shows, and the window stays fullscreen.
        QVERIFY(!f.call(QStringLiteral("binds"), QStringLiteral("run"), {QStringLiteral("workspace 2")}).isError());
        QCOMPARE(told(false), QStringList{QStringLiteral("OUT-1")});
        QCOMPARE(fullscreen(), (QJsonArray{false, false}));
    }

    void anOutputThatGoesAwayHasItsName()
    {
        Fixture f;
        QVERIFY(f.init());
        QVERIFY(f.subscribe(QStringLiteral("outputs"), QStringLiteral("outputRemoved")));
        const OutputId added = f.s.comp.addOutput(OutputSpec{.name = "OUT-9", .width = 800, .height = 600, .x = 1280});
        QVERIFY(f.s.comp.removeOutput(added));
        QCOMPARE(f.take("outputs.outputRemoved"),
                 (QJsonArray{QJsonObject{{QStringLiteral("id"), QString::number(added.raw)},
                                         {QStringLiteral("name"), QStringLiteral("OUT-9")}}}));
    }

    void anIdleHoldStopsTheIdleTime()
    {
        const QString session = QStringLiteral("session");
        const QString inhibitIdle = QStringLiteral("inhibitIdle");
        const QString inhibitors = QStringLiteral("inhibitors");
        const QString idleChanged = QStringLiteral("idleChanged");
        const auto state = [](bool idle, int count) {
            return QJsonObject{{QStringLiteral("idle"), idle},
                               {QStringLiteral("inhibited"), count > 0},
                               {QStringLiteral("inhibitorCount"), count}};
        };
        int locks = 0;
        SessionManagerOptions options;
        options.idleLockTimeoutSec = 2;
        options.idleDpmsTimeoutSec = 60;
        options.processLauncher = [&locks](const QStringList&, const QProcessEnvironment&, const QString&) {
            ++locks;
            return true;
        };
        Fixture f;
        f.session = std::make_unique<SessionManager>(&f.s.comp, options);
        QVERIFY(f.init());
        QCOMPARE(f.call(session, inhibitIdle, {QStringLiteral("a film"), 0, false}).errorCode,
                 QStringLiteral("UNAVAILABLE"));
        // The compositor started on the clock of the system, which is ahead of the clock of the test.
        f.s.comp.idle().notifyUserActivity(f.s.nowNs);
        QVERIFY(f.session->start());
        QVERIFY(f.subscribe(session, idleChanged));
        const auto takeEvents = [&f]() {
            // The answer to a call comes after the events of the calls before it.
            (void)f.call(QStringLiteral("session"), QStringLiteral("status"));
            QJsonArray states;
            for (const auto& event : std::exchange(f.events, {})) {
                states.append(event.args.first());
            }
            return states;
        };
        const auto wait = [&f](int seconds) {
            f.s.nowNs += static_cast<std::uint64_t>(seconds) * 1'000'000'000ULL;
            f.s.comp.setClockOverrideNs(f.s.nowNs);
            f.s.comp.idle().advanceTimers(f.s.nowNs);
        };

        const auto made = f.call(session, inhibitIdle, {QStringLiteral("a film"), 0, false});
        QVERIFY2(!made.isError(), qPrintable(made.errorMessage));
        const QString id = made.result.toObject().value(QStringLiteral("id")).toString();
        QVERIFY(!id.isEmpty());
        QCOMPARE(takeEvents(), QJsonArray{state(false, 1)});
        const QJsonObject described{{QStringLiteral("id"), id},
                                    {QStringLiteral("app"), QStringLiteral("test_ipc_contract")},
                                    {QStringLiteral("kind"), QStringLiteral("command")},
                                    {QStringLiteral("reason"), QStringLiteral("a film")}};
        QCOMPARE(f.call(session, inhibitors).result.toArray(), QJsonArray{described});
        wait(30);
        QCOMPARE(locks, 0);
        QCOMPARE(takeEvents(), QJsonArray());

        // The idle time starts at the release.
        QCOMPARE(f.call(session, QStringLiteral("releaseIdle"), {id}).result, QJsonValue(true));
        QCOMPARE(takeEvents(), QJsonArray{state(false, 0)});
        QCOMPARE(f.call(session, QStringLiteral("releaseIdle"), {id}).errorCode, QStringLiteral("NO_IDLE_HOLD"));
        wait(1);
        QCOMPARE(locks, 0);
        wait(2);
        QCOMPARE(locks, 1);
        QCOMPARE(takeEvents(), QJsonArray{state(true, 0)});
        QVERIFY(f.call(session, QStringLiteral("status")).result.toObject().value(QStringLiteral("idle")).toBool());
        f.s.comp.idle().notifyUserActivity(f.s.nowNs);
        QCOMPARE(takeEvents(), QJsonArray{state(false, 0)});

        // The ID of another kind is no hold.
        QVERIFY(f.session->inhibitScreenSaver(QString(), QStringLiteral("player"), QStringLiteral("a song")) != 0);
        const QJsonObject player = f.call(session, inhibitors).result.toArray().first().toObject();
        QCOMPARE(player.value(QStringLiteral("kind")).toString(), QStringLiteral("dbus"));
        QCOMPARE(player.value(QStringLiteral("app")).toString(), QStringLiteral("player"));
        QCOMPARE(f.call(session, QStringLiteral("releaseIdle"), {player.value(QStringLiteral("id"))}).errorCode,
                 QStringLiteral("NO_IDLE_HOLD"));
        QCOMPARE(takeEvents(), QJsonArray{state(false, 1)});
        f.session->stop();
        QCOMPARE(takeEvents(), QJsonArray{state(false, 0)});
    }

    void anIdleHoldEndsWithItsConnection()
    {
        const QString session = QStringLiteral("session");
        Fixture f;
        f.session = std::make_unique<SessionManager>(&f.s.comp);
        QVERIFY(f.init());
        QVERIFY(f.session->start());
        PhosphorIpc::IpcClient other;
        QVERIFY(other.connectToServer(f.dir.filePath(QStringLiteral("ipc.sock"))));
        QTRY_COMPARE(other.state(), PhosphorIpc::IpcClient::State::Connected);
        for (const bool untilDisconnect : {true, false}) {
            QVERIFY(!Fixture::callOn(other, session, QStringLiteral("inhibitIdle"),
                                     {untilDisconnect ? QStringLiteral("until the end") : QStringLiteral("a talk"), 0,
                                      untilDisconnect})
                         .isError());
        }
        QVERIFY(!f.call(session, QStringLiteral("inhibitIdle"), {QStringLiteral("mine"), 0, true}).isError());
        QCOMPARE(f.session->idleState().inhibitorCount, 3U);
        other.close();
        QTRY_COMPARE(f.session->idleState().inhibitorCount, 2U);
        const auto left = f.session->idleInhibitors();
        QCOMPARE(left.front().reason, QStringLiteral("a talk"));
        QCOMPARE(left.back().reason, QStringLiteral("mine"));
    }

    void aClaimStopsTheIdleTimesOfPhosphor()
    {
        const QString session = QStringLiteral("session");
        int locks = 0;
        SessionManagerOptions options;
        options.idleLockTimeoutSec = 2;
        options.idleDpmsTimeoutSec = 4;
        options.processLauncher = [&locks](const QStringList&, const QProcessEnvironment&, const QString&) {
            ++locks;
            return true;
        };
        Fixture f;
        f.session = std::make_unique<SessionManager>(&f.s.comp, options);
        QVERIFY(f.init());
        QCOMPARE(f.call(session, QStringLiteral("claimIdle")).errorCode, QStringLiteral("UNAVAILABLE"));
        f.s.comp.idle().notifyUserActivity(f.s.nowNs);
        QVERIFY(f.session->start());
        const OutputId output = f.s.comp.outputs().ids().front();
        const auto isLit = [&f, output]() {
            return f.s.comp.outputs().hot(output)->powerOn;
        };
        const auto wait = [&f](int seconds) {
            f.s.nowNs += static_cast<std::uint64_t>(seconds) * 1'000'000'000ULL;
            f.s.comp.setClockOverrideNs(f.s.nowNs);
            f.s.comp.idle().advanceTimers(f.s.nowNs);
        };
        const auto claimedBy = [&f, &session]() {
            const QJsonObject status = f.call(session, QStringLiteral("status")).result.toObject();
            const QString app = status.value(QStringLiteral("idleClaimedBy")).toString();
            return status.value(QStringLiteral("idleClaimed")).toBool() == !app.isEmpty() ? app
                                                                                          : QStringLiteral("not equal");
        };
        const auto claim = [&f, &session](PhosphorIpc::IpcClient& shell) {
            return shell.connectToServer(f.dir.filePath(QStringLiteral("ipc.sock"))) && QTest::qWaitFor([&shell]() {
                       return shell.state() == PhosphorIpc::IpcClient::State::Connected;
                   })
                && Fixture::callOn(shell, session, QStringLiteral("claimIdle"), {}).result == QJsonValue(true);
        };
        QCOMPARE(claimedBy(), QString());
        QVERIFY(f.subscribe(session, QStringLiteral("idleClaimChanged")));
        const auto changes = [&f]() {
            QStringList apps;
            for (const QJsonValue& change : f.take("session.idleClaimChanged")) {
                const QString app = change.toObject().value(QStringLiteral("claimedBy")).toString();
                const bool claimed = change.toObject().value(QStringLiteral("claimed")).toBool();
                apps.append(claimed == !app.isEmpty() ? app : QStringLiteral("not equal"));
            }
            return apps;
        };

        PhosphorIpc::IpcClient shell;
        QVERIFY(claim(shell));
        // A second call on the same connection is the same claim.
        QCOMPARE(Fixture::callOn(shell, session, QStringLiteral("claimIdle"), {}).result, QJsonValue(true));
        QCOMPARE(claimedBy(), QStringLiteral("test_ipc_contract"));
        QCOMPARE(changes(), QStringList{QStringLiteral("test_ipc_contract")});
        wait(30);
        QCOMPARE(locks, 0);
        QVERIFY(isLit());
        // A change of the settings does not start the times.
        f.session->setIdleLockTimeoutSec(1);
        wait(30);
        QCOMPARE(locks, 0);

        // A new shell can claim before the old one is gone.
        PhosphorIpc::IpcClient next;
        QVERIFY(claim(next));
        shell.close();
        QTest::qWait(50);
        wait(30);
        QCOMPARE(locks, 0);
        QCOMPARE(claimedBy(), QStringLiteral("test_ipc_contract"));

        // The times of Phosphor start from zero when the last claim is lost.
        QCOMPARE(changes(), QStringList());
        next.close();
        QTRY_COMPARE(claimedBy(), QString());
        QCOMPARE(changes(), QStringList{QString()});
        QCOMPARE(locks, 0);
        QVERIFY(isLit());
        wait(2);
        QCOMPARE(locks, 1);
        wait(3);
        QVERIFY(!isLit());

        // A claim leaves the dark outputs dark, and the next activity turns them on.
        PhosphorIpc::IpcClient late;
        QVERIFY(claim(late));
        QVERIFY(!isLit());
        f.s.comp.idle().notifyUserActivity(f.s.nowNs);
        QVERIFY(isLit());
        wait(30);
        QVERIFY(isLit());
        QCOMPARE(locks, 1);
        f.session->stop();
        QCOMPARE(claimedBy(), QString());
    }

    void anIdleHoldEndsAfterItsTime()
    {
        IdleHolds holds;
        QSignalSpy changed(&holds, &IdleHolds::changed);
        const auto add = [&holds](const char* reason, int ms) {
            return holds.add(
                {.app = {}, .reason = QString::fromLatin1(reason), .duration = std::chrono::milliseconds(ms)});
        };
        QVERIFY(add("no limit", 0));
        QVERIFY(add("long", 60000));
        QVERIFY(add("short", 20));
        QCOMPARE(holds.size(), std::size_t{3});
        QTRY_COMPARE(holds.size(), std::size_t{2});
        QCOMPARE(changed.count(), 4);
        QCOMPARE(holds.list().back().reason, QStringLiteral("long"));
        while (holds.size() < IdleHolds::MaxHolds) {
            QVERIFY(add("more", 0));
        }
        QVERIFY(!add("too many", 0));
        QCOMPARE(holds.size(), IdleHolds::MaxHolds);
    }

    void noReasonGoesOutWhileLocked()
    {
        const QString session = QStringLiteral("session");
        const QString reason = QStringLiteral("reason");
        Fixture f;
        f.session = std::make_unique<SessionManager>(&f.s.comp);
        QVERIFY(f.init());
        QVERIFY(f.session->start());
        LockScreen lock;
        QVERIFY(lock.lock(f.s.comp));
        QVERIFY(!f.call(session, QStringLiteral("inhibitIdle"), {QStringLiteral("Letter to my doctor"), 0, false})
                     .isError());
        const auto first = [&f, &session]() {
            return f.call(session, QStringLiteral("inhibitors")).result.toArray().first().toObject();
        };
        const QJsonObject locked = first();
        QCOMPARE(locked.value(QStringLiteral("kind")).toString(), QStringLiteral("command"));
        QVERIFY(!locked.contains(reason));
        lock.unlock(f.s.comp);
        QCOMPARE(first().value(reason).toString(), QStringLiteral("Letter to my doctor"));
    }

    /// The unlock tells the clients to ask again, but only when an answer left out a reason.
    void theUnlockTellsOfTheReasons_data()
    {
        QTest::addColumn<bool>("confirmsLock");
        QTest::newRow("a lock that the outputs show") << true;
        // SessionManager::lockedChanged() does not come for this one.
        QTest::newRow("a lock that ends before the outputs show it") << false;
    }
    void theUnlockTellsOfTheReasons()
    {
        QFETCH(const bool, confirmsLock);
        const QString session = QStringLiteral("session");
        const char* const changed = "session.idleChanged";
        Fixture f;
        f.session = std::make_unique<SessionManager>(&f.s.comp);
        QVERIFY(f.init(confirmsLock));
        QVERIFY(f.session->start());
        QVERIFY(f.subscribe(session, QStringLiteral("idleChanged")));
        QVERIFY(!f.call(session, QStringLiteral("inhibitIdle"), {QStringLiteral("a film"), 0, false}).isError());
        QCOMPARE(f.take(changed).size(), 1);
        for (const bool asks : {false, true, false}) {
            LockScreen lock;
            QVERIFY(lock.lock(f.s.comp));
            if (asks) {
                QCOMPARE(f.call(session, QStringLiteral("inhibitors")).result.toArray().size(), 1);
            }
            QCOMPARE(f.take(changed), QJsonArray());
            if (confirmsLock) {
                lock.unlock(f.s.comp);
            } else {
                lock.giveUp(f.s.comp);
            }
            QVERIFY(!f.s.comp.isSessionLocked());
            const QJsonArray events = f.take(changed);
            QCOMPARE(events.size(), asks ? 1 : 0);
            QVERIFY(!asks || events.first().toObject().value(QStringLiteral("inhibitorCount")).toInt() == 1);
        }
    }

    void noPathGoesOutWhileLocked_data()
    {
        theUnlockTellsOfTheReasons_data();
    }
    /// Each event always, and each answer while the session is locked.
    void noPathGoesOutWhileLocked()
    {
        QFETCH(const bool, confirmsLock);
        const QString plugins = QStringLiteral("plugins");
        Fixture f;
        SessionManagerOptions options;
        options.ipcSocketPath = f.dir.filePath(QStringLiteral("ipc.sock"));
        options.lockCommand = {f.dir.filePath(QStringLiteral("lock"))};
        f.session = std::make_unique<SessionManager>(&f.s.comp, options);
        QVERIFY(f.init(confirmsLock));
        static_cast<ConfigIpcTarget*>(f.targets.value(QStringLiteral("config")))
            ->setPlacementController(f.placement.get());
        const auto endLock = [&](LockScreen& lock) {
            if (confirmsLock) {
                lock.unlock(f.s.comp);
            } else {
                lock.giveUp(f.s.comp);
            }
        };
        QVERIFY(f.session->start());
        QVERIFY(f.plugins->loadPluginSource(
            QStringLiteral("notes"),
            QByteArrayLiteral("return { id = \"notes\", onAction = function() error(\"no\") end }"),
            f.dir.filePath(QStringLiteral("notes.luau"))));
        for (auto target = f.targets.cbegin(); target != f.targets.cend(); ++target) {
            for (const PhosphorIpc::IpcEventInfo& event : f.router.eventInfo(target.key())) {
                QVERIFY(f.subscribe(target.key(), event.name));
            }
        }
        const auto hasPath = [&f](const QJsonValue& value) {
            const QByteArray json = QJsonDocument(QJsonArray{value}).toJson();
            return json.contains(f.dir.path().toUtf8()) || json.contains("\"/");
        };
        QStringList wrong;
        const auto checkEvents = [&](const QStringList& expected) {
            (void)f.call(QStringLiteral("session"), QStringLiteral("status"));
            QStringList missing = expected;
            for (const auto& event : std::exchange(f.events, {})) {
                missing.removeAll(event.name);
                if (hasPath(QJsonValue(event.args))) {
                    wrong.append(event.name);
                }
            }
            for (const QString& name : std::as_const(missing)) {
                wrong.append(name + QStringLiteral(" did not come"));
            }
        };

        // Before the lock, the answers have the paths.
        QCOMPARE(f.call(plugins, QStringLiteral("invoke"), {QStringLiteral("notes"), QStringLiteral("go")}).errorCode,
                 QStringLiteral("CALL_FAILED"));
        QVERIFY(hasPath(f.call(plugins, QStringLiteral("list")).result));
        QVERIFY(hasPath(f.call(plugins, QStringLiteral("status")).result));
        QVERIFY(hasPath(f.call(QStringLiteral("session"), QStringLiteral("status")).result));
        QVERIFY(!f.call(plugins, QStringLiteral("disable"), {QStringLiteral("notes")}).isError());
        const PhosphorIpc::IpcReply saved =
            f.call(QStringLiteral("session"), QStringLiteral("saveProjectSession"), {QStringLiteral("work")});
        QVERIFY(hasPath(saved.result));
        QVERIFY(f.writeConfig(R"({"binds": [{"id": "mail", "combo": "Super+m", "command": ["/usr/bin/true"]}]})"));
        QVERIFY(!f.call(QStringLiteral("config"), QStringLiteral("reload")).isError());
        QVERIFY(hasPath(f.call(QStringLiteral("binds"), QStringLiteral("list")).result));
        static_cast<BindsIpcTarget*>(f.targets.value(QStringLiteral("binds")))->emitReloaded(); // As main.cpp does
        QVERIFY(f.writeConfig("{ broken"));
        QCOMPARE(f.call(QStringLiteral("config"), QStringLiteral("reload")).errorCode,
                 QStringLiteral("INVALID_CONFIG"));
        checkEvents({QStringLiteral("plugins.changed"), QStringLiteral("session.projectSessionSaved"),
                     QStringLiteral("config.reloaded"), QStringLiteral("binds.reloaded")});

        LockScreen lock;
        QVERIFY(lock.lock(f.s.comp));
        int answers = 0;
        for (auto target = f.targets.cbegin(); target != f.targets.cend(); ++target) {
            for (const PhosphorIpc::IpcFunctionInfo& info : f.router.functionInfo(target.key())) {
                if (info.lockClass == PhosphorIpc::IpcLockClass::Refused || info.result.fields.isEmpty()
                    || target.key() == QLatin1String("test")) {
                    continue;
                }
                const PhosphorIpc::IpcReply reply =
                    f.call(target.key(), info.name, f.functionsOf(target.key()).value(info.name));
                ++answers;
                if (hasPath(reply.result)) {
                    wrong.append(target.key() + QLatin1Char('.') + info.name);
                }
            }
        }
        QVERIFY(answers > 20);
        checkEvents({});
        endLock(lock);
        checkEvents({QStringLiteral("plugins.changed")});
        QVERIFY2(wrong.isEmpty(), qPrintable(wrong.join(QLatin1Char('\n'))));
        QVERIFY(hasPath(f.call(plugins, QStringLiteral("status")).result));

        // No answer left something out behind this lock.
        LockScreen second;
        QVERIFY(second.lock(f.s.comp));
        endLock(second);
        QCOMPARE(f.take("plugins.changed"), QJsonArray());
    }

    /// SessionManager::lockedChanged() does not come for a lock that ends before the outputs show it.
    void theUnlockTellsOfTheStatus()
    {
        const QString session = QStringLiteral("session");
        Fixture f;
        f.session = std::make_unique<SessionManager>(&f.s.comp);
        QVERIFY(f.init(/*confirmsLock=*/false));
        QVERIFY(f.session->start());
        QVERIFY(f.subscribe(session, QStringLiteral("lockedChanged")));
        for (const bool asks : {false, true}) {
            LockScreen lock;
            QVERIFY(lock.lock(f.s.comp));
            if (asks) {
                const QJsonObject status = f.call(session, QStringLiteral("status")).result.toObject();
                QVERIFY(status.value(QStringLiteral("locked")).toBool());
                QVERIFY(!status.contains(QStringLiteral("lockCommand")));
            }
            lock.giveUp(f.s.comp);
            QVERIFY(!f.s.comp.isSessionLocked());
            QCOMPARE(f.take("session.lockedChanged"), asks ? QJsonArray{false} : QJsonArray());
        }
    }

    void aListIsOneArgumentOfItsEvent()
    {
        const QString windows = QStringLiteral("windows");
        Fixture f;
        QVERIFY(f.init());
        const QString win = f.stableId();
        for (const char* const event : {"tabGroupsChanged", "portalsChanged", "scratchpadsChanged"}) {
            QVERIFY(f.subscribe(windows, QString::fromLatin1(event)));
        }
        QVERIFY(f.subscribe(QStringLiteral("workspaces"), QStringLiteral("workspacesUpdated")));
        QVERIFY(!f.call(QStringLiteral("workspaces"), QStringLiteral("create"), {QStringLiteral("mail")}).isError());
        QVERIFY(!f.call(windows, QStringLiteral("createGroup"), {win}).isError());
        QVERIFY(!f.call(windows, QStringLiteral("createPortal"), {win, 0, 0, 0, 0}).isError());
        QVERIFY(!f.call(windows, QStringLiteral("bindScratchpad"),
                        {QStringLiteral("notes"), win, QStringLiteral("global"), QString()})
                     .isError());
        (void)f.call(QStringLiteral("session"), QStringLiteral("status"));
        QSet<QString> seen;
        for (const auto& event : std::as_const(f.events)) {
            QVERIFY2(event.args.size() == 1 && event.args.first().isArray(), qPrintable(event.name));
            seen.insert(event.name);
        }
        QCOMPARE(seen.size(), 4);
    }

    void aPluginCallTellsWhyItFailed()
    {
        const QString plugins = QStringLiteral("plugins");
        Fixture f;
        QVERIFY(f.init());
        QVERIFY(f.plugins->loadPluginSource(
            QStringLiteral("notes"),
            QByteArrayLiteral("return { id = \"notes\", onAction = function() error(\"no\") end }")));
        QVERIFY(f.plugins->loadPluginSource(QStringLiteral("quiet"), QByteArrayLiteral("return { id = \"quiet\" }")));
        const auto infos = f.router.functionInfo(plugins);
        const auto code = [&](const char* function, const QJsonArray& args) {
            const QString name = QString::fromLatin1(function);
            const PhosphorIpc::IpcReply reply = f.call(plugins, name, args);
            const auto info = std::ranges::find(infos, name, &PhosphorIpc::IpcFunctionInfo::name);
            const bool isDescribed = info != infos.cend()
                && std::ranges::contains(info->errors, reply.errorCode, &PhosphorIpc::IpcErrorInfo::code);
            return (isDescribed && !reply.errorMessage.isEmpty() ? QString() : QStringLiteral("no row for "))
                + reply.errorCode + reply.errorDetail.value(QStringLiteral("argument")).toString();
        };
        const QString notes = QStringLiteral("notes");
        const QString go = QStringLiteral("go");
        const QString none = QStringLiteral("none");
        QCOMPARE(code("enable", {none}), QStringLiteral("NO_PLUGIN"));
        QCOMPARE(code("disable", {none}), QStringLiteral("NO_PLUGIN"));
        QCOMPARE(code("invoke", {none, go}), QStringLiteral("NO_PLUGIN"));
        QCOMPARE(code("invoke", {notes, QString()}), QStringLiteral("INVALID_ARGactionName"));
        QCOMPARE(code("invoke", {QStringLiteral("quiet"), go}), QStringLiteral("NOT_SUPPORTED"));
        QCOMPARE(code("invoke", {notes, go}), QStringLiteral("CALL_FAILED"));
        QVERIFY(!f.call(plugins, QStringLiteral("disable"), {notes}).isError());
        QCOMPARE(code("invoke", {notes, go}), QStringLiteral("NOT_SUPPORTED"));
        PluginsConfig off = f.plugins->config();
        off.enabled = false;
        f.plugins->applyConfig(off);
        QVERIFY(f.plugins->hasPlugin(notes) || f.plugins->loadPluginSource(notes, QByteArrayLiteral("return {}")));
        QCOMPARE(code("enable", {notes}), QStringLiteral("UNAVAILABLE"));
        QCOMPARE(code("invoke", {notes, go}), QStringLiteral("UNAVAILABLE"));
    }

    void aProjectSessionCallTellsWhyItFailed()
    {
        const QString session = QStringLiteral("session");
        Fixture f;
        QVERIFY(f.init());
        const auto infos = f.router.functionInfo(session);
        const auto code = [&](const char* function, const QString& project) {
            const QString name = QString::fromLatin1(function);
            const PhosphorIpc::IpcReply reply = f.call(session, name, {project});
            const auto info = std::ranges::find(infos, name, &PhosphorIpc::IpcFunctionInfo::name);
            const bool isDescribed = info != infos.cend()
                && std::ranges::contains(info->errors, reply.errorCode, &PhosphorIpc::IpcErrorInfo::code);
            return (isDescribed && !reply.errorMessage.isEmpty() ? QString() : QStringLiteral("no row for "))
                + reply.errorCode + reply.errorDetail.value(QStringLiteral("argument")).toString();
        };
        const QString work = QStringLiteral("work");
        // The first session makes the folder.
        QCOMPARE(code("restoreProjectSession", work), QStringLiteral("NO_PROJECT_SESSION"));
        QCOMPARE(code("deleteProjectSession", work), QStringLiteral("NO_PROJECT_SESSION"));
        const PhosphorIpc::IpcReply saved = f.call(session, QStringLiteral("saveProjectSession"), {work});
        QVERIFY(!saved.isError());
        for (const char* const function : {"saveProjectSession", "restoreProjectSession", "deleteProjectSession"}) {
            QCOMPARE(code(function, QStringLiteral("../work")), QStringLiteral("INVALID_ARGname"));
        }
        QCOMPARE(code("restoreProjectSession", QStringLiteral("none")), QStringLiteral("NO_PROJECT_SESSION"));
        QCOMPARE(code("deleteProjectSession", QStringLiteral("none")), QStringLiteral("NO_PROJECT_SESSION"));

        QFile file(saved.result.toObject().value(QStringLiteral("path")).toString());
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write("{ broken") > 0);
        file.close();
        QCOMPARE(code("restoreProjectSession", work), QStringLiteral("INVALID_PROJECT_SESSION"));
        // Phosphor does not follow a link, so something is there that it cannot read or delete.
        QVERIFY(QFile::link(file.fileName(), QFileInfo(file).path() + QStringLiteral("/link.json")));
        QCOMPARE(code("restoreProjectSession", QStringLiteral("link")), QStringLiteral("INVALID_PROJECT_SESSION"));
        QCOMPARE(code("deleteProjectSession", QStringLiteral("link")), QStringLiteral("WRITE_FAILED"));

        // No file can be at the place of a folder.
        const QString blocked = QStringLiteral("blocked");
        QVERIFY(QFileInfo(file).dir().mkpath(blocked + QStringLiteral(".json")));
        QCOMPARE(code("saveProjectSession", blocked), QStringLiteral("WRITE_FAILED"));
        QCOMPARE(code("restoreProjectSession", blocked), QStringLiteral("INVALID_PROJECT_SESSION"));
        QCOMPARE(code("deleteProjectSession", blocked), QStringLiteral("WRITE_FAILED"));

        if (::geteuid() == 0) {
            return; // The rights of a file or a folder do not stop root.
        }
        QVERIFY(file.setPermissions(QFileDevice::Permissions()));
        const PhosphorIpc::IpcReply unreadable = f.call(session, QStringLiteral("restoreProjectSession"), {work});
        QCOMPARE(unreadable.errorCode, QStringLiteral("INVALID_PROJECT_SESSION"));
        QVERIFY2(!unreadable.errorMessage.contains(QLatin1String("not found")), qPrintable(unreadable.errorMessage));
        const QString folder = QFileInfo(file).path();
        QVERIFY(QFile::setPermissions(folder, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        const QString onSave = code("saveProjectSession", work);
        const QString onDelete = code("deleteProjectSession", work);
        QVERIFY(
            QFile::setPermissions(folder, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QCOMPARE(onSave, QStringLiteral("WRITE_FAILED"));
        QCOMPARE(onDelete, QStringLiteral("WRITE_FAILED"));
    }

    /// Each target takes each form of the ID.
    void oneWindowHasTheSameIdsEverywhere()
    {
        Fixture f;
        QVERIFY(f.init());
        const QString stable = f.stableId();
        const QStringList ids{stable, QString::fromUtf8(f.s.comp.foreignToplevelIdForView(f.s.oldView)),
                              QStringLiteral("old|") + stable, QString::number(f.s.oldView.raw),
                              QStringLiteral("active")};
        for (const QString& id : ids) {
            QVERIFY2(!id.isEmpty(), "a window has no ID of this form");
            for (const auto& [target, function, args] :
                 {std::tuple{"windows", "get", QJsonArray{id}}, std::tuple{"effects", "windowEffects", QJsonArray{id}},
                  std::tuple{"windows", "setShaded", QJsonArray{id, false}},
                  std::tuple{"windows", "setSticky", QJsonArray{id, false}},
                  std::tuple{"windows", "moveToOutput",
                             QJsonArray{id, QString::number(f.s.comp.outputs().ids().front().raw)}}}) {
                const auto reply = f.call(QString::fromLatin1(target), QString::fromLatin1(function), args);
                QVERIFY2(!reply.isError(), qPrintable(id + QLatin1Char(' ') + reply.errorMessage));
            }
        }
        f.s.comp.focusView(ViewId{});
        QCOMPARE(f.call(QStringLiteral("windows"), QStringLiteral("get"), {QStringLiteral("active")}).errorCode,
                 QStringLiteral("NO_WINDOW"));
    }

    void aSetterThatChangesNothingSucceeds()
    {
        Fixture f;
        QVERIFY(f.init());
        const QString id = f.stableId();
        const QString out = QStringLiteral("OUT-1");
        const QString one = QStringLiteral("1");
        const std::vector<std::tuple<const char*, const char*, QJsonArray>> calls{
            {"windows", "setFloating", {id, true}},
            {"windows", "setFullscreen", {id, true}},
            {"windows", "setMaximized", {id, true}},
            {"windows", "setMaximized", {id, false}},
            {"windows", "setFullscreen", {id, false}},
            {"windows", "setGeometry", {id, 50, 60, 300, 200}},
            {"windows", "setMinimized", {id, true}},
            {"windows", "setMinimized", {id, false}},
            {"windows", "raise", {id}},
            {"windows", "lower", {id}},
            {"windows", "setProperties", {id, QJsonObject{{QStringLiteral("opacity"), 0.5}}}},
            {"windows", "setProperties", {id, QJsonObject{}}},
            {"windows", "setPrivate", {id, true}},
            {"windows", "moveToWorkspace", {id, one}},
            {"windows", "moveToOutput", {id, out}},
            {"windows", "focus", {id}},
            {"workspaces", "setPinned", {one, true}},
            {"workspaces", "activate", {one}},
            {"workspaces", "activateOnOutput", {one, out}},
            {"windows", "pinToWorkspace", {id, one}},
            {"windows", "setSticky", {id, true}},
            {"outputs", "setMode", {out, 1920, 1080, 60000}},
            {"outputs", "setScale", {out, 1.25}},
            {"outputs", "setTransform", {out, QStringLiteral("flipped-90")}},
            {"outputs", "setPosition", {out, 10, 20}},
            {"outputs", "setEnabled", {out, true}},
            {"binds", "setSubmap", {QStringLiteral("resize")}},
            {"binds", "setSubmap", {QString()}},
            {"effects", "setBlur", {true, -1, -1.0}},
        };
        for (const auto& [target, function, args] : calls) {
            for (int i = 0; i < 2; ++i) {
                const auto reply = f.call(QString::fromLatin1(target), QString::fromLatin1(function), args);
                QVERIFY2(!reply.isError(),
                         qPrintable(QString::fromLatin1(function) + QLatin1Char(' ') + reply.errorMessage));
                QCOMPARE(reply.result, QJsonValue(true));
            }
        }
    }

    void aDarkOutputComesOnAgain()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        Compositor& comp = f.s.comp;
        const QString outputs = QStringLiteral("outputs");
        const QString setPower = QStringLiteral("setPower");
        const QString second = QStringLiteral("OUT-2");
        const auto powered = [&]() {
            QStringList names;
            for (const QJsonValue& output : f.call(outputs, QStringLiteral("list")).result.toArray()) {
                if (output[QStringLiteral("powered")].toBool()) {
                    names.append(output[QStringLiteral("name")].toString());
                }
            }
            return names;
        };
        const QStringList both{QStringLiteral("OUT-1"), second};
        QCOMPARE(powered(), both);
        QVERIFY(f.subscribe(outputs, QStringLiteral("outputChanged")));

        // The end of the key press that started the command does not wake them.
        comp.injectKey(1, KEY_A, true);
        QCOMPARE(f.call(outputs, setPower, {false}).result, QJsonValue(true));
        comp.injectKey(1, KEY_A, false);
        QCOMPARE(powered(), QStringList());
        QCOMPARE(f.events.size(), 2);
        QCOMPARE(f.events.first().args.first()[QStringLiteral("powered")], QJsonValue(false));
        comp.injectKey(1, KEY_B, true);
        comp.injectKey(1, KEY_B, false);
        QCOMPARE(powered(), both);

        // Only a command ends this one.
        QCOMPARE(f.call(outputs, setPower, {false, second, false}).result, QJsonValue(true));
        f.s.type(KEY_A);
        comp.injectPointerMotionAbsolute(1, 30, 30);
        QCOMPARE(powered(), QStringList{QStringLiteral("OUT-1")});
        QCOMPARE(f.call(outputs, setPower, {true}).result, QJsonValue(true));
        QCOMPARE(powered(), both);

        // The output with the picture goes off, so the dark one comes on.
        QCOMPARE(f.call(outputs, setPower, {false, second, false}).result, QJsonValue(true));
        QCOMPARE(f.call(outputs, QStringLiteral("setEnabled"), {QStringLiteral("OUT-1"), false}).result,
                 QJsonValue(true));
        QCOMPARE(powered(), QStringList{second});
        QCOMPARE(f.call(outputs, setPower, {true, QStringLiteral("OUT-1")}).errorCode, QStringLiteral("NOT_SUPPORTED"));

        LockScreen lock;
        QVERIFY(lock.lock(comp));
        QCOMPARE(f.call(outputs, setPower, {false}).result, QJsonValue(true));
        QCOMPARE(powered(), QStringList());
        f.s.type(KEY_A);
        QCOMPARE(powered(), QStringList{second});
        QVERIFY(comp.isSessionLocked());
    }

    void inputAlwaysWakesALockedSession()
    {
        SessionManagerOptions options;
        options.idleLockTimeoutSec = 0;
        options.idleDpmsTimeoutSec = 2;
        Fixture f;
        f.session = std::make_unique<SessionManager>(&f.s.comp, options);
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        Compositor& comp = f.s.comp;
        comp.idle().notifyUserActivity(f.s.nowNs);
        QVERIFY(f.session->start());
        const auto lit = [&comp]() {
            return std::ranges::count_if(comp.outputs().ids(), [&comp](OutputId id) {
                return comp.outputs().hot(id)->powerOn;
            });
        };
        const auto turnOff = [&f](const QString& output = {}) {
            return !f.call(QStringLiteral("outputs"), QStringLiteral("setPower"), {false, output, false}).isError();
        };
        const auto type = [&f]() {
            f.s.type(KEY_A);
        };

        // They are dark before the lock. The lock itself turns nothing on.
        QVERIFY(turnOff());
        type();
        QCOMPARE(lit(), 0);
        {
            LockScreen lock;
            QVERIFY(lock.lock(comp));
            QCOMPARE(lit(), 0);
            type();
            QCOMPARE(lit(), 2);

            // They go dark while the session is locked.
            QVERIFY(turnOff());
            QCOMPARE(lit(), 0);
            type();
            QCOMPARE(lit(), 2);
            for (const OutputId id : comp.outputs().ids()) {
                QVERIFY(comp.setOutputPowerMode(id, false)); // As a client does it.
                comp.forgetOutputWake(id);
            }
            type();
            QCOMPARE(lit(), 2);

            // The idle time ends. A program that asks for activity is no input.
            QVERIFY(turnOff(QStringLiteral("OUT-2")));
            f.s.advance(3 * LockTest::Second);
            QCOMPARE(lit(), 0);
            f.session->simulateUserActivity();
            QCOMPARE(lit(), 1);
            type();
            QCOMPARE(lit(), 2);

            // The unlock comes without input.
            QVERIFY(turnOff());
            const OutputId first = comp.outputs().ids().front();
            QVERIFY(comp.setOutputPowerMode(first, false)); // As a client does it.
            comp.forgetOutputWake(first);
            lock.unlock(comp);
            QVERIFY(!comp.isSessionLocked());
            QCOMPARE(lit(), 0);
        }
        type();
        QCOMPARE(lit(), 2);
        QVERIFY(turnOff());
        type();
        QCOMPARE(lit(), 0);
    }

    void aDarkOutputDoesNotFollowTheIdleTime()
    {
        SessionManagerOptions options;
        options.idleLockTimeoutSec = 0;
        options.idleDpmsTimeoutSec = 2;
        Fixture f;
        f.session = std::make_unique<SessionManager>(&f.s.comp, options);
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        Compositor& comp = f.s.comp;
        // The compositor started on the clock of the system, which is ahead of the clock of the test.
        comp.idle().notifyUserActivity(f.s.nowNs);
        QVERIFY(f.session->start());
        const auto isLit = [&comp](const char* name) {
            return comp.outputs().hot(comp.outputByName(name))->powerOn;
        };
        const auto turnOff = [&f](bool wake) {
            return !f.call(QStringLiteral("outputs"), QStringLiteral("setPower"),
                           {false, QStringLiteral("OUT-2"), wake})
                        .isError();
        };
        QVERIFY(turnOff(false));
        f.s.advance(3 * LockTest::Second);
        QVERIFY(!isLit("OUT-1"));
        f.s.type(KEY_A);
        QVERIFY(isLit("OUT-1"));
        QVERIFY(!isLit("OUT-2"));

        // A program that asks for activity is no input.
        QVERIFY(turnOff(true));
        f.s.advance(3 * LockTest::Second);
        QVERIFY(!isLit("OUT-1"));
        f.session->simulateUserActivity();
        QVERIFY(isLit("OUT-1"));
        QVERIFY(!isLit("OUT-2"));
        comp.injectPointerScrollGroup(1, 1, true, 0.0, false, 0, true, false, 0.0, false, 0, false);
        QVERIFY(!isLit("OUT-2"));
        comp.injectPointerScrollGroup(1, 1, true, 4.0, false, 0, false, false, 0.0, false, 0, false);
        QVERIFY(isLit("OUT-2"));

        // An output that comes and goes in the idle time wakes no other one.
        f.s.advance(3 * LockTest::Second);
        QVERIFY(!isLit("OUT-1") && !isLit("OUT-2"));
        const OutputId third = comp.addOutput(OutputSpec{.name = "OUT-3", .width = 1280, .height = 720});
        QVERIFY(comp.removeOutput(third));
        QVERIFY(!isLit("OUT-1") && !isLit("OUT-2"));
        f.s.type(KEY_A);
        QVERIFY(isLit("OUT-1") && isLit("OUT-2"));
        // The one with the picture goes away. A tool made the other one dark.
        QVERIFY(turnOff(true));
        QVERIFY(comp.setOutputPowerMode(comp.outputByName("OUT-2"), false));
        comp.forgetOutputWake(comp.outputByName("OUT-2"));
        f.s.type(KEY_A);
        QVERIFY(!isLit("OUT-2"));
        QVERIFY(comp.removeOutput(comp.outputByName("OUT-1")));
        QVERIFY(isLit("OUT-2"));
    }

    void changesOfOutputsNeedAConfirmation()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        const QString outputs = QStringLiteral("outputs");
        const QString configure = QStringLiteral("configure");
        const QString first = QStringLiteral("OUT-1");
        const QString second = QStringLiteral("OUT-2");
        const auto list = [&f]() {
            return f.call(QStringLiteral("outputs"), QStringLiteral("list")).result.toArray();
        };
        const auto scales = [&list]() {
            QList<double> all;
            for (const QJsonValue& output : list()) {
                all.append(output[QStringLiteral("scale")].toDouble());
            }
            return all;
        };
        const auto change = [](const QString& output, double scale) {
            return QJsonObject{{QStringLiteral("output"), output}, {QStringLiteral("scale"), scale}};
        };
        const QJsonArray changes{change(first, 1.25), change(second, 1.5)};
        const QJsonArray before = list();
        QVERIFY(f.subscribe(outputs, QStringLiteral("configurationReverted")));

        const auto tested = f.call(outputs, configure, {changes, true});
        QCOMPARE(tested.result.toObject(),
                 (QJsonObject{{QStringLiteral("applied"), false}, {QStringLiteral("revertsInSeconds"), 0}}));
        QCOMPARE(list(), before);

        // The time ends.
        const auto applied = f.call(outputs, configure, {changes, false, false, 1});
        QVERIFY2(!applied.isError(), qPrintable(applied.errorMessage));
        QCOMPARE(applied.result.toObject(),
                 (QJsonObject{{QStringLiteral("applied"), true}, {QStringLiteral("revertsInSeconds"), 1}}));
        QCOMPARE(scales(), (QList<double>{1.25, 1.5}));
        QTRY_COMPARE(f.events.size(), 1);
        QCOMPARE(f.events.first().args.first()[QStringLiteral("outputs")], QJsonValue(QJsonArray{first, second}));
        QCOMPARE(list(), before);
        QCOMPARE(f.call(outputs, QStringLiteral("confirm")).errorCode, QStringLiteral("NOTHING_TO_CONFIRM"));

        // The caller goes away. phosphorctl does that after each call.
        {
            PhosphorIpc::IpcClient caller;
            QVERIFY(caller.connectToServer(f.dir.filePath(QStringLiteral("ipc.sock"))));
            QTRY_COMPARE(caller.state(), PhosphorIpc::IpcClient::State::Connected);
            QVERIFY(!Fixture::callOn(caller, outputs, configure, {changes, false, false, 1}).isError());
            caller.close();
        }
        QCOMPARE(scales(), (QList<double>{1.25, 1.5}));
        QTRY_COMPARE(f.events.size(), 2);
        QCOMPARE(list(), before);

        // The user picks another scale for one of them, and that stays.
        QVERIFY(!f.call(outputs, configure, {changes, false, false, 1}).isError());
        QVERIFY(!f.call(outputs, QStringLiteral("setScale"), {second, 2.0}).isError());
        QTRY_COMPARE(f.events.size(), 3);
        QCOMPARE(f.events.last().args.first()[QStringLiteral("outputs")], QJsonValue(QJsonArray{first}));
        QCOMPARE(scales(), (QList<double>{1.0, 2.0}));

        // A second call before the confirmation goes back to the state before the first one.
        QVERIFY(!f.call(outputs, configure, {QJsonArray{change(first, 1.25)}, false, false, 60}).isError());
        QVERIFY(!f.call(outputs, configure, {QJsonArray{change(second, 1.5)}, false, false, 1}).isError());
        QCOMPARE(scales(), (QList<double>{1.25, 1.5}));
        QTRY_COMPARE(f.events.size(), 4);
        QCOMPARE(scales(), (QList<double>{1.0, 2.0}));

        // The confirmation comes in time.
        QVERIFY(!f.call(outputs, configure, {changes, false, false, 1}).isError());
        QCOMPARE(f.call(outputs, QStringLiteral("confirm")).result, QJsonValue(true));
        QTest::qWait(1200);
        QCOMPARE(f.events.size(), 4);
        QCOMPARE(scales(), (QList<double>{1.25, 1.5}));
        QVERIFY(!f.call(outputs, configure, {QJsonArray{change(first, 1.0)}, false, false, 0}).isError());
        QCOMPARE(f.call(outputs, QStringLiteral("confirm")).errorCode, QStringLiteral("NOTHING_TO_CONFIRM"));

        // The lock screen covers the question, so nobody can confirm.
        QVERIFY(!f.call(outputs, configure, {QJsonArray{change(first, 2.0)}, false, false, 1}).isError());
        LockScreen lock;
        QVERIFY(lock.lock(f.s.comp));
        QCOMPARE(f.call(outputs, QStringLiteral("confirm")).errorCode, QStringLiteral("SESSION_LOCKED"));
        QTRY_COMPARE(f.s.comp.outputs().hot(f.s.comp.outputByName("OUT-1"))->fractionalScale, 1.0);
    }

    void aDisplayProfileNeedsAConfirmation()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        QVERIFY(f.setProfiles());
        const Compositor& comp = f.s.comp;
        const auto hot = [&comp](const char* name) -> const OutputHot& {
            return *comp.outputs().hot(comp.outputByName(name));
        };
        const auto apply = [&f](const char* name, int revertAfter) {
            return f.call(QStringLiteral("outputs"), QStringLiteral("applyProfile"),
                          {QString::fromLatin1(name), revertAfter});
        };
        const auto list = [&f]() {
            return f.call(QStringLiteral("outputs"), QStringLiteral("list")).result;
        };
        const auto states = [&f]() {
            QStringList found;
            for (const QJsonValue& profile :
                 f.call(QStringLiteral("outputs"), QStringLiteral("profiles")).result.toArray()) {
                found.append(profile[QStringLiteral("name")].toString()
                             + (profile[QStringLiteral("active")].toBool() ? QStringLiteral(" active") : QString())
                             + (profile[QStringLiteral("matches")].toBool() ? QStringLiteral(" matches") : QString()));
            }
            return found;
        };
        const auto names = [&f]() {
            QStringList found;
            for (const QJsonValue& event : f.take("outputs.profileChanged")) {
                found.append(event[QStringLiteral("name")].toString());
            }
            return found;
        };
        QVERIFY(f.subscribe(QStringLiteral("outputs"), QStringLiteral("profileChanged")));
        QVERIFY(f.subscribe(QStringLiteral("outputs"), QStringLiteral("configurationReverted")));
        QCOMPARE(states(),
                 (QStringList{QStringLiteral("desk matches"), QStringLiteral("alone matches"), QStringLiteral("dock"),
                              QStringLiteral("one"), QStringLiteral("off matches")}));
        const QJsonValue before = list();
        const QJsonObject file = f.fileContent();

        // The time ends.
        const auto applied = apply("desk", 1);
        QVERIFY2(!applied.isError(), qPrintable(applied.errorMessage));
        QCOMPARE(applied.result.toObject(),
                 (QJsonObject{{QStringLiteral("revertsInSeconds"), 1}, {QStringLiteral("missing"), QJsonArray()}}));
        QCOMPARE(hot("OUT-1").fractionalScale, 1.5);
        QCOMPARE(hot("OUT-2").fractionalScale, 1.25);
        QCOMPARE(QPoint(hot("OUT-2").logicalGeometry.x, hot("OUT-2").logicalGeometry.y), QPoint(-1024, 30));
        QCOMPARE(comp.primaryOutput(), comp.outputByName("OUT-2"));
        QCOMPARE(states().first(), QStringLiteral("desk matches"));
        QTRY_VERIFY(
            std::ranges::contains(f.events, QStringLiteral("outputs.configurationReverted"), &Fixture::Event::name));
        QCOMPARE(names(), QStringList());
        QCOMPARE(list(), before);
        QCOMPARE(f.fileContent(), file);
        QCOMPARE(f.call(QStringLiteral("outputs"), QStringLiteral("confirm")).errorCode,
                 QStringLiteral("NOTHING_TO_CONFIRM"));

        // The confirmation comes in time. The file gets the name and nothing else.
        QVERIFY(!apply("desk", 1).isError());
        QCOMPARE(f.call(QStringLiteral("outputs"), QStringLiteral("confirm")).result, QJsonValue(true));
        QCOMPARE(names(), QStringList{QStringLiteral("desk")});
        QTest::qWait(1200);
        QCOMPARE(hot("OUT-1").fractionalScale, 1.5);
        QVERIFY(!hot("OUT-2").nightLightEnabled);
        QCOMPARE(states().first(), QStringLiteral("desk active matches"));
        QJsonObject expected = file;
        expected.insert(QStringLiteral("activeDisplayProfile"), QStringLiteral("desk"));
        QCOMPARE(f.fileContent(), expected);

        // A second profile before the confirmation: the time goes back to the state before both.
        const QJsonValue desk = list();
        QVERIFY(!apply("dock", 60).isError());
        QVERIFY(!apply("alone", 1).isError());
        QVERIFY(!hot("OUT-2").enabled);
        QCOMPARE(comp.primaryOutput(), comp.outputByName("OUT-1"));
        QTRY_VERIFY(hot("OUT-2").enabled);
        QCOMPARE(list(), desk);

        // Without a time, it is saved at once. An empty name is the normal list.
        const auto normal = apply("", 0);
        QVERIFY2(!normal.isError(), qPrintable(normal.errorMessage));
        QCOMPARE(names(), QStringList{QString()});
        QCOMPARE(hot("OUT-1").fractionalScale, 1.0);
        QCOMPARE(f.fileContent(), file);
        QCOMPARE(f.call(QStringLiteral("outputs"), QStringLiteral("confirm")).errorCode,
                 QStringLiteral("NOTHING_TO_CONFIRM"));

        // The other ways to change the profile give the event too.
        QVERIFY(!f.call(QStringLiteral("config"), QStringLiteral("set"),
                        {QStringLiteral("activeDisplayProfile"), QStringLiteral("alone")})
                     .isError());
        QCOMPARE(names(), QStringList{QStringLiteral("alone")});
        QVERIFY(f.writeConfig(QJsonDocument(expected).toJson()));
        QVERIFY(!f.call(QStringLiteral("config"), QStringLiteral("reload")).isError());
        QCOMPARE(names(), QStringList{QStringLiteral("desk")});
        QVERIFY(!f.call(QStringLiteral("config"), QStringLiteral("reload")).isError());
        QCOMPARE(names(), QStringList());
    }

    void aProfileWithAMissingMonitorApplies()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        QVERIFY(f.setProfiles());
        const auto applied =
            f.call(QStringLiteral("outputs"), QStringLiteral("applyProfile"), {QStringLiteral("dock"), 60});
        QVERIFY2(!applied.isError(), qPrintable(applied.errorMessage));
        QCOMPARE(applied.result[QStringLiteral("missing")],
                 QJsonValue(QJsonArray{QStringLiteral("HDMI-9"), QStringLiteral("ACME Panel")}));
        QCOMPARE(f.s.comp.outputs().hot(f.s.comp.outputByName("OUT-1"))->fractionalScale, 2.0);
        QCOMPARE(f.call(QStringLiteral("outputs"), QStringLiteral("confirm")).result, QJsonValue(true));
        QCOMPARE(f.fileContent().value(QStringLiteral("activeDisplayProfile")), QJsonValue(QStringLiteral("dock")));
    }

    void aProfileThatCannotApplyChangesNothing()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        QVERIFY(f.setProfiles());
        const QString outputs = QStringLiteral("outputs");
        const QString applyProfile = QStringLiteral("applyProfile");
        const auto list = [&]() {
            return f.call(outputs, QStringLiteral("list")).result;
        };
        const QJsonValue before = list();
        const QJsonObject file = f.fileContent();
        for (const auto& [name, code] :
             {std::pair{"none", "NO_PROFILE"}, std::pair{"off", "INVALID_ARG"}, std::pair{"one", "INVALID_ARG"}}) {
            const auto reply = f.call(outputs, applyProfile, {QString::fromLatin1(name)});
            QCOMPARE(reply.errorCode, QString::fromLatin1(code));
            QVERIFY(!reply.errorMessage.isEmpty());
            QCOMPARE(list(), before);
        }
        QCOMPARE(f.call(outputs, applyProfile, {QStringLiteral("desk"), 3601}).errorCode,
                 QStringLiteral("INVALID_ARG"));
        QCOMPARE(f.call(outputs, QStringLiteral("confirm")).errorCode, QStringLiteral("NOTHING_TO_CONFIRM"));

        // The file has a mistake, so nothing can be saved.
        QVERIFY(f.writeConfig("{"));
        QCOMPARE(f.call(outputs, applyProfile, {QStringLiteral("desk"), 0}).errorCode,
                 QStringLiteral("INVALID_CONFIG"));
        QCOMPARE(list(), before);
        QVERIFY(!f.call(outputs, applyProfile, {QStringLiteral("desk"), 1}).isError());
        QCOMPARE(f.call(outputs, QStringLiteral("confirm")).errorCode, QStringLiteral("INVALID_CONFIG"));
        QTRY_COMPARE(list(), before);
        QVERIFY(f.writeConfig(QJsonDocument(file).toJson()));

        // A monitor goes before the confirmation.
        QVERIFY(!f.call(outputs, applyProfile, {QStringLiteral("desk"), 1}).isError());
        QVERIFY(f.s.comp.removeOutput(f.s.comp.outputByName("OUT-2")));
        QCOMPARE(f.call(outputs, QStringLiteral("confirm")).errorCode, QStringLiteral("UNAVAILABLE"));
        QTRY_COMPARE(f.s.comp.outputs().hot(f.s.comp.outputByName("OUT-1"))->fractionalScale, 1.0);
        QCOMPARE(f.fileContent(), file);

        f.config->setSkipFileLoad(true);
        QCOMPARE(f.call(outputs, applyProfile, {QString()}).errorCode, QStringLiteral("NOT_SUPPORTED"));
        QCOMPARE(f.call(outputs, QStringLiteral("saveProfile"), {QStringLiteral("new")}).errorCode,
                 QStringLiteral("NOT_SUPPORTED"));
    }

    void aLaterChangeTakesThePlaceOfAProfile()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        QVERIFY(f.setProfiles());
        const QString outputs = QStringLiteral("outputs");
        const QString applyProfile = QStringLiteral("applyProfile");
        const auto scale = [&f]() {
            return f.s.comp.outputs().hot(f.s.comp.outputByName("OUT-1"))->fractionalScale;
        };
        const QJsonObject file = f.fileContent();
        // The picture that the user confirms stays, so the profile does not become active.
        const QJsonArray change{
            QJsonObject{{QStringLiteral("output"), QStringLiteral("OUT-1")}, {QStringLiteral("scale"), 1.75}}};
        QVERIFY(!f.call(outputs, applyProfile, {QStringLiteral("desk"), 60}).isError());
        QVERIFY(!f.call(outputs, QStringLiteral("configure"), {QJsonValue(change), true}).isError());
        QVERIFY(!f.call(outputs, QStringLiteral("configure"), {QJsonValue(change)}).isError());
        QCOMPARE(f.call(outputs, QStringLiteral("confirm")).result, QJsonValue(true));
        QCOMPARE(scale(), 1.75);
        QCOMPARE(f.fileContent(), file);

        // The configuration wins over a profile that waits. The new profile starts from the state before the wait, so
        // the monitor that the old one turned off comes on, and its brightness goes.
        const auto choose = [&f](const char* name) {
            return !f.call(QStringLiteral("config"), QStringLiteral("set"),
                           {QStringLiteral("activeDisplayProfile"), QString::fromLatin1(name)})
                        .isError();
        };
        const OutputHot& second = *f.s.comp.outputs().hot(f.s.comp.outputByName("OUT-2"));
        QVERIFY(choose("alone"));
        QVERIFY(!second.enabled);
        QCOMPARE(f.s.comp.outputs().hot(f.s.comp.outputByName("OUT-1"))->sdrBrightnessNits, 300.0F);
        QVERIFY(!f.call(outputs, applyProfile, {QStringLiteral("desk"), 60}).isError());
        QVERIFY(second.enabled);
        QVERIFY(choose("dock"));
        QVERIFY(second.enabled);
        QVERIFY(f.s.comp.outputs().hot(f.s.comp.outputByName("OUT-1"))->sdrBrightnessNits != 300.0F);
        QCOMPARE(scale(), 2.0);
        QCOMPARE(f.call(outputs, QStringLiteral("confirm")).errorCode, QStringLiteral("NOTHING_TO_CONFIRM"));

        // The same choice needs no confirmation, and no monitor goes back in between.
        QVERIFY(f.subscribe(outputs, QStringLiteral("configurationReverted")));
        QVERIFY(!f.call(outputs, applyProfile, {QStringLiteral("desk"), 60}).isError());
        QVERIFY(choose("desk"));
        QCOMPARE(scale(), 1.5);
        QCOMPARE(f.call(outputs, QStringLiteral("confirm")).errorCode, QStringLiteral("NOTHING_TO_CONFIRM"));
        QCOMPARE(f.take("outputs.configurationReverted"), QJsonArray());

        // A reload applies the file, also when it changes nothing or has a mistake. The profile no longer waits then.
        const QByteArray good = QJsonDocument(f.fileContent()).toJson();
        for (const QByteArray& content : {good, QByteArrayLiteral("{")}) {
            QVERIFY(!f.call(outputs, applyProfile, {QStringLiteral("dock"), 60}).isError());
            QCOMPARE(scale(), 2.0);
            QVERIFY(f.writeConfig(content));
            QCOMPARE(f.call(QStringLiteral("config"), QStringLiteral("reload")).isError(), content != good);
            QCOMPARE(scale(), 1.5);
            QCOMPARE(f.take("outputs.configurationReverted").size(), 1);
            QCOMPARE(f.call(outputs, QStringLiteral("confirm")).errorCode, QStringLiteral("NOTHING_TO_CONFIRM"));
        }
        QVERIFY(f.writeConfig(good));
        QVERIFY(!f.call(QStringLiteral("config"), QStringLiteral("reload")).isError());

        // A change of outputs.configure goes on waiting after a reload, because the user looks at it. The outputs get
        // the new file when the old state is back, and keep the change when the user confirms it.
        QJsonObject other = f.fileContent();
        other.insert(QStringLiteral("activeDisplayProfile"), QStringLiteral("dock"));
        QJsonObject display = other.value(QStringLiteral("display")).toObject();
        display.insert(QStringLiteral("sdrBrightnessNits"), 250);
        other.insert(QStringLiteral("display"), display);
        const auto brightness = [&f]() {
            return f.s.comp.outputs().hot(f.s.comp.outputByName("OUT-1"))->sdrBrightnessNits;
        };
        const float before = brightness();
        QVERIFY(before != 250.0F);
        for (const bool isKept : {false, true}) {
            QVERIFY(!f.call(outputs, QStringLiteral("configure"), {QJsonValue(change), false, false, isKept ? 60 : 1})
                         .isError());
            QVERIFY(f.writeConfig(QJsonDocument(other).toJson()));
            QVERIFY(!f.call(QStringLiteral("config"), QStringLiteral("reload")).isError());
            QCOMPARE(scale(), 1.75);
            QCOMPARE(brightness(), before);
            if (isKept) {
                QCOMPARE(f.call(outputs, QStringLiteral("confirm")).result, QJsonValue(true));
                QCOMPARE(scale(), 1.75);
            } else {
                QTRY_COMPARE(scale(), 2.0);
                QCOMPARE(brightness(), 250.0F);
                QCOMPARE(f.take("outputs.configurationReverted").size(), 1);
            }
            QVERIFY(f.writeConfig(good));
            QVERIFY(!f.call(QStringLiteral("config"), QStringLiteral("reload")).isError());
            QCOMPARE(scale(), 1.5);
        }

        // A setting for something else and a new profile do not end the wait.
        QVERIFY(!f.call(outputs, applyProfile, {QStringLiteral("dock"), 60}).isError());
        QVERIFY(
            !f.call(QStringLiteral("config"), QStringLiteral("set"), {QStringLiteral("cursor.size"), 32}).isError());
        QVERIFY(!f.call(outputs, QStringLiteral("saveProfile"), {QStringLiteral("extra")}).isError());
        QCOMPARE(scale(), 2.0);
        QCOMPARE(f.call(outputs, QStringLiteral("confirm")).result, QJsonValue(true));
        QVERIFY(choose("desk"));

        // The profile that waits goes away.
        QVERIFY(!f.call(outputs, applyProfile, {QStringLiteral("alone"), 60}).isError());
        QJsonArray others = f.fileContent().value(QStringLiteral("displayProfiles")).toArray();
        others.removeAt(1);
        QVERIFY(!f.call(QStringLiteral("config"), QStringLiteral("set"),
                        {QStringLiteral("displayProfiles"), QJsonValue(others)})
                     .isError());
        QCOMPARE(f.call(outputs, QStringLiteral("confirm")).errorCode, QStringLiteral("NOTHING_TO_CONFIRM"));
        QVERIFY(second.enabled);
        QCOMPARE(scale(), 1.5);
        QCOMPARE(f.fileContent().value(QStringLiteral("activeDisplayProfile")), QJsonValue(QStringLiteral("desk")));
    }

    void aProfileGoesBackAfterAnotherVirtualTerminal()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/false, /*outputs=*/2));
        QVERIFY(f.setProfiles());
        auto* const backend = dynamic_cast<LockTest::PresentingMockBackend*>(f.s.comp.backend());
        QVERIFY(backend);
        const QString outputs = QStringLiteral("outputs");
        const auto hot = [&f](const char* name) -> const OutputHot& {
            return *f.s.comp.outputs().hot(f.s.comp.outputByName(name));
        };
        // No entry names what the profile changes, so only the return can bring it back.
        QJsonObject content = f.fileContent();
        content.remove(outputs);
        QVERIFY(f.writeConfig(QJsonDocument(content).toJson()));
        QVERIFY(!f.call(QStringLiteral("config"), QStringLiteral("reload")).isError());
        const float nits = hot("OUT-1").sdrBrightnessNits;
        QVERIFY(!f.call(outputs, QStringLiteral("applyProfile"), {QStringLiteral("alone"), 60}).isError());
        QVERIFY(!hot("OUT-2").enabled);

        backend->sessionActive = false;
        content.insert(outputs, QJsonDocument::fromJson(R"([{"name": "OUT-1", "scale": 1.25}])").array());
        QVERIFY(f.writeConfig(QJsonDocument(content).toJson()));
        QVERIFY(!f.call(QStringLiteral("config"), QStringLiteral("reload")).isError());
        QCOMPARE(f.call(outputs, QStringLiteral("confirm")).errorCode, QStringLiteral("NOTHING_TO_CONFIRM"));

        backend->sessionActive = true;
        f.s.comp.applyDueOutputConfigurations();
        QVERIFY(hot("OUT-2").enabled);
        QCOMPARE(hot("OUT-1").fractionalScale, 1.25);
        QCOMPARE(hot("OUT-1").sdrBrightnessNits, nits);
        QCOMPARE(f.call(outputs, QStringLiteral("confirm")).errorCode, QStringLiteral("NOTHING_TO_CONFIRM"));
    }

    /// The confirmation applies the configuration, and the picture must not change then.
    void theConfirmationOfAProfileChangesNoPicture()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        QVERIFY(f.s.comp.setOutputConfigPath(f.dir.filePath(QStringLiteral("outputs.json")).toStdString()));
        const QString outputs = QStringLiteral("outputs");
        // The kept values: OUT-2 mirrors OUT-1, with a brightness of its own.
        const QJsonArray kept = QJsonDocument::fromJson(R"([{"output": "OUT-1", "scale": 1.75, "transform": "90"},
            {"output": "OUT-2", "mirror": "OUT-1", "sdrBrightness": 220}])")
                                    .array();
        QVERIFY(!f.call(outputs, QStringLiteral("configure"), {QJsonValue(kept), false, true, 0}).isError());
        QJsonObject content = f.fileContent();
        content.insert(QStringLiteral("displayProfiles"),
                       QJsonDocument::fromJson(R"([
            {"name": "swap", "outputs": [{"name": "OUT-1", "mirrorOf": "OUT-2"}, {"name": "OUT-2"}]},
            {"name": "off", "outputs": [{"name": "OUT-1", "enabled": false}, {"name": "OUT-2", "x": 5, "y": 6}]},
            {"name": "kept", "outputs": [{"name": "OUT-1"}, {"name": "OUT-2", "vrr": "on"}]},
            {"name": "two", "outputs": [{"name": "OUT-1", "primary": true, "x": 0, "y": 0},
                                        {"name": "OUT-2", "primary": true, "x": 2000, "y": 0}]}
            ])")
                           .array());
        QVERIFY(f.writeConfig(QJsonDocument(content).toJson()));
        QVERIFY(!f.call(QStringLiteral("config"), QStringLiteral("reload")).isError());
        const auto list = [&]() {
            return f.call(outputs, QStringLiteral("list")).result;
        };
        for (const char* const name : {"swap", "off", "kept", "two", "", "off", "two", "swap", ""}) {
            const auto applied = f.call(outputs, QStringLiteral("applyProfile"), {QString::fromLatin1(name), 60});
            QVERIFY2(!applied.isError(), qPrintable(QString::fromLatin1(name) + applied.errorMessage));
            const QJsonValue before = list();
            QCOMPARE(f.call(outputs, QStringLiteral("confirm")).result, QJsonValue(true));
            const QJsonValue after = list();
            for (const int i : {0, 1}) {
                const QJsonObject now = after[i].toObject();
                const QJsonObject old = before[i].toObject();
                for (const QString& key : old.keys()) {
                    QVERIFY2(now.value(key) == old.value(key),
                             qPrintable(QStringLiteral("%1: %2").arg(QLatin1StringView(name), key)));
                }
            }
        }
    }

    void aSavedProfileTellsTheMonitorsApart()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        const QString outputs = QStringLiteral("outputs");
        for (const OutputId id : f.s.comp.outputs().ids()) {
            OutputCold& cold = *f.s.comp.outputs().cold(id);
            cold.make = "ACME";
            cold.model = "Panel";
            cold.serial = "1";
        }
        // The link to the source stays, but the output has a place of its own.
        QVERIFY(!f.call(outputs, QStringLiteral("setMirror"), {QStringLiteral("OUT-2"), QStringLiteral("OUT-1")})
                     .isError());
        QVERIFY(!f.call(outputs, QStringLiteral("setPosition"), {QStringLiteral("OUT-2"), 2560, 7}).isError());
        QVERIFY(!f.call(outputs, QStringLiteral("setSdrBrightness"), {QStringLiteral("OUT-2"), 300}).isError());
        QVERIFY(!f.call(outputs, QStringLiteral("saveProfile"), {QStringLiteral("twins")}).isError());
        QCOMPARE(f.call(outputs, QStringLiteral("profiles")).result.toArray().first()[QStringLiteral("matches")],
                 QJsonValue(true));
        const QJsonObject second = f.fileContent()
                                       .value(QStringLiteral("displayProfiles"))
                                       .toArray()
                                       .first()[QStringLiteral("outputs")]
                                       .toArray()
                                       .last()
                                       .toObject();
        QCOMPARE(second.value(QStringLiteral("name")), QJsonValue(QStringLiteral("OUT-2")));
        QCOMPARE(second.value(QStringLiteral("x")), QJsonValue(2560));
        QCOMPARE(second.value(QStringLiteral("sdrBrightnessNits")), QJsonValue(300));
        QVERIFY(!second.contains(QStringLiteral("mirrorOf")));
        QVERIFY(!second.contains(QStringLiteral("serial")));

        // The active profile cannot take a state that can still go back.
        QVERIFY(!f.call(outputs, QStringLiteral("applyProfile"), {QStringLiteral("twins"), 0}).isError());
        const QJsonArray change{
            QJsonObject{{QStringLiteral("output"), QStringLiteral("OUT-1")}, {QStringLiteral("scale"), 1.75}}};
        QVERIFY(!f.call(outputs, QStringLiteral("configure"), {QJsonValue(change)}).isError());
        QCOMPARE(f.call(outputs, QStringLiteral("saveProfile"), {QStringLiteral("twins"), true}).errorCode,
                 QStringLiteral("UNAVAILABLE"));
        QVERIFY(!f.call(outputs, QStringLiteral("confirm")).isError());
        QVERIFY(!f.call(outputs, QStringLiteral("saveProfile"), {QStringLiteral("twins"), true}).isError());
    }

    void thePresentOutputsBecomeAProfile()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        QVERIFY(f.setProfiles());
        const QString outputs = QStringLiteral("outputs");
        const QString saveProfile = QStringLiteral("saveProfile");
        const auto profile = [&f](const char* name) {
            for (const QJsonValue& entry : f.fileContent().value(QStringLiteral("displayProfiles")).toArray()) {
                if (entry[QStringLiteral("name")] == QLatin1StringView(name)) {
                    return entry.toObject();
                }
            }
            return QJsonObject();
        };
        const QJsonObject file = f.fileContent();
        QVERIFY(f.subscribe(outputs, QStringLiteral("profileChanged")));
        for (const QString& name : {QString(), QStringLiteral(" "), QString(65, QLatin1Char('a')),
                                    QStringLiteral("dock"), QStringLiteral(" dock ")}) {
            const auto reply = f.call(outputs, saveProfile, {name});
            QCOMPARE(reply.errorCode, QStringLiteral("INVALID_ARG"));
            QCOMPARE(reply.errorDetail.value(QStringLiteral("argument")).toString(), QStringLiteral("name"));
        }
        QCOMPARE(f.fileContent(), file);

        const QJsonArray changes = QJsonDocument::fromJson(R"([{"output": "OUT-1", "scale": 1.5, "transform": "90"},
            {"output": "OUT-2", "mirror": "OUT-1", "vrr": "fullscreen"}])")
                                       .array();
        QVERIFY(!f.call(outputs, QStringLiteral("configure"), {QJsonValue(changes), false, false, 0}).isError());
        QCOMPARE(f.call(outputs, saveProfile, {QStringLiteral("new")}).result, QJsonValue(true));
        const QJsonArray saved = profile("new").value(QStringLiteral("outputs")).toArray();
        QCOMPARE(saved.size(), 2);
        QCOMPARE(saved[0][QStringLiteral("name")], QJsonValue(QStringLiteral("OUT-1")));
        QCOMPARE(saved[0][QStringLiteral("scale")], QJsonValue(1.5));
        QCOMPARE(saved[0][QStringLiteral("transform")], QJsonValue(QStringLiteral("90")));
        QCOMPARE(saved[0][QStringLiteral("enabled")], QJsonValue(true));
        QCOMPARE(saved[1][QStringLiteral("mirrorOf")], QJsonValue(QStringLiteral("OUT-1")));
        QCOMPARE(saved[1][QStringLiteral("vrr")], QJsonValue(QStringLiteral("fullscreen")));
        QVERIFY(saved[1][QStringLiteral("x")].isUndefined());
        // It is not the active one, and the rest of the file stays.
        QVERIFY(!f.fileContent().contains(QStringLiteral("activeDisplayProfile")));
        QCOMPARE(profile("desk"),
                 f.fileContent().value(QStringLiteral("displayProfiles")).toArray().first().toObject());
        QCOMPARE(f.fileContent().value(QStringLiteral("outputs")), file.value(QStringLiteral("outputs")));

        // The entries of monitors that are not connected go. A key that Phosphor does not know stays.
        QCOMPARE(f.call(outputs, saveProfile, {QStringLiteral("dock"), true}).result, QJsonValue(true));
        const QJsonObject dock = profile("dock");
        const QJsonArray entries = dock.value(QStringLiteral("outputs")).toArray();
        QCOMPARE(entries.size(), 2);
        QCOMPARE(entries[0][QStringLiteral("scale")], QJsonValue(1.5));
        QCOMPARE(entries[0][QStringLiteral("note")], QJsonValue(QStringLiteral("left")));
        QVERIFY(entries[1][QStringLiteral("nightLight")].isUndefined());
        QCOMPARE(dock.value(QStringLiteral("comment")), QJsonValue(QStringLiteral("work")));
        QCOMPARE(f.take("outputs.profileChanged"), QJsonArray());

        // The profile gives the same state again.
        const QJsonValue before = f.call(outputs, QStringLiteral("list")).result;
        QVERIFY(!f.call(outputs, QStringLiteral("applyProfile"), {QStringLiteral("alone"), 0}).isError());
        QVERIFY(!f.call(outputs, QStringLiteral("applyProfile"), {QStringLiteral("new"), 0}).isError());
        QCOMPARE(f.call(outputs, QStringLiteral("list")).result, before);

        // A list with a mistake stays as the user wrote it.
        QJsonObject faulty = f.fileContent();
        faulty.insert(QStringLiteral("displayProfiles"), QStringLiteral("none"));
        QVERIFY(f.writeConfig(QJsonDocument(faulty).toJson()));
        QCOMPARE(f.call(outputs, saveProfile, {QStringLiteral("other")}).errorCode, QStringLiteral("INVALID_CONFIG"));
        QCOMPARE(f.fileContent(), faulty);
    }

    void aLockedSessionHasNoDisplayProfiles()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        QVERIFY(f.setProfiles());
        QVERIFY(
            !f.call(QStringLiteral("outputs"), QStringLiteral("applyProfile"), {QStringLiteral("desk"), 1}).isError());
        LockScreen lock;
        QVERIFY(lock.lock(f.s.comp));
        for (const auto& [function, args] :
             {std::pair{"profiles", QJsonArray()}, std::pair{"applyProfile", QJsonArray{QStringLiteral("alone")}},
              std::pair{"saveProfile", QJsonArray{QStringLiteral("new")}}, std::pair{"confirm", QJsonArray()}}) {
            QCOMPARE(f.call(QStringLiteral("outputs"), QString::fromLatin1(function), args).errorCode,
                     QStringLiteral("SESSION_LOCKED"));
        }
        QTRY_COMPARE(f.s.comp.outputs().hot(f.s.comp.outputByName("OUT-1"))->fractionalScale, 1.0);
    }

    void eachMemberOfAChangeApplies()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        const auto call = [&f](const QByteArray& changes) {
            return f.call(QStringLiteral("outputs"), QStringLiteral("configure"),
                          {QJsonDocument::fromJson(changes).array(), false, false, 0});
        };
        const auto applied = call(R"([{"output": "OUT-2", "mode": {"width": 1920, "height": 1080}, "scale": 1.5,
            "position": {"x": 40, "y": 50}, "transform": "90", "vrr": "fullscreen", "sdrBrightness": 250,
            "primary": true}])");
        QVERIFY2(!applied.isError(), qPrintable(applied.errorMessage));
        const Compositor& comp = f.s.comp;
        const OutputId id = comp.outputByName("OUT-2");
        const auto hot = [&]() -> const OutputHot& {
            return *comp.outputs().hot(id);
        };
        QCOMPARE(QSize(hot().pixelWidth, hot().pixelHeight), QSize(1920, 1080));
        QCOMPARE(hot().fractionalScale, 1.5);
        QCOMPARE(QPoint(hot().logicalGeometry.x, hot().logicalGeometry.y), QPoint(40, 50));
        QCOMPARE(hot().transform, 1);
        QVERIFY(hot().vrrOverride == VrrMode::Fullscreen);
        QCOMPARE(hot().sdrBrightnessNits, 250.0F);
        QCOMPARE(comp.primaryOutput(), id);

        // The choice of a display tool ends.
        QVERIFY(f.s.comp.setOutputAdaptiveSync(id, true));
        QVERIFY(!call(R"([{"output": "OUT-2", "vrr": "off"}])").isError());
        QVERIFY(!hot().adaptiveSync);
        QVERIFY(hot().vrrOverride == VrrMode::Off);

        const OutputId first = comp.outputByName("OUT-1");
        QVERIFY(!call(R"([{"output": "OUT-2", "mirror": "OUT-1", "vrr": "inherit"}])").isError());
        QCOMPARE(hot().mirrorOf, first);
        QVERIFY(!hot().vrrOverride);
        QVERIFY(!call(R"([{"output": "OUT-2", "position": {"x": 1280, "y": 0}}])").isError());
        QVERIFY(!hot().mirrorOf.isValid());
        QCOMPARE(hot().logicalGeometry.x, 1280);
        QVERIFY(!call(R"([{"output": "OUT-2", "enabled": false}])").isError());
        QVERIFY(!hot().enabled);
        // One goes on while the other one goes off.
        QVERIFY(!call(R"([{"output": "OUT-1", "enabled": false}, {"output": "OUT-2", "enabled": true}])").isError());
        QVERIFY(hot().enabled && !comp.outputs().hot(first)->enabled);
    }

    void aWrongChangeChangesNothing_data()
    {
        QTest::addColumn<QByteArray>("change");
        QTest::addColumn<QString>("code");
        QTest::addColumn<QString>("field");
        const auto row = [](const char* name, const char* change, const char* code, const char* field) {
            QTest::newRow(name) << QByteArray(change) << QString::fromLatin1(code) << QString::fromLatin1(field);
        };
        row("no object", "3", "INVALID_ARG", "");
        row("no output", R"({"scale": 1.5})", "INVALID_ARG", "output");
        row("unknown output", R"({"output": "none", "scale": 1.5})", "NO_OUTPUT", "output");
        row("the same output", R"({"output": "OUT-1", "scale": 1.5})", "INVALID_ARG", "output");
        row("unknown member", R"({"output": "OUT-2", "size": 1.5})", "INVALID_ARG", "size");
        row("enabled", R"({"output": "OUT-2", "enabled": 1})", "INVALID_ARG", "enabled");
        row("scale", R"({"output": "OUT-2", "scale": 99})", "INVALID_ARG", "scale");
        row("scale as text", R"({"output": "OUT-2", "scale": "2"})", "INVALID_ARG", "scale");
        row("mode", R"({"output": "OUT-2", "mode": {"width": 800}})", "INVALID_ARG", "mode");
        row("mode with another member", R"({"output": "OUT-2", "mode": {"width": 800, "height": 600, "refresh": 60}})",
            "INVALID_ARG", "mode");
        row("mode of an output that goes off",
            R"({"output": "OUT-2", "enabled": false, "mode": {"width": 800, "height": 600}})", "NOT_SUPPORTED", "mode");
        row("position", R"({"output": "OUT-2", "position": {"x": 1.5, "y": 0}})", "INVALID_ARG", "position");
        row("position of a mirror", R"({"output": "OUT-2", "mirror": "OUT-1", "position": {"x": 1, "y": 0}})",
            "INVALID_ARG", "position");
        row("transform", R"({"output": "OUT-2", "transform": "1"})", "INVALID_ARG", "transform");
        row("vrr", R"({"output": "OUT-2", "vrr": "always"})", "INVALID_ARG", "vrr");
        row("hdr", R"({"output": "OUT-2", "hdr": true})", "NOT_SUPPORTED", "hdr");
        row("sdrBrightness", R"({"output": "OUT-2", "sdrBrightness": 1})", "INVALID_ARG", "sdrBrightness");
        row("mirror of nothing", R"({"output": "OUT-2", "mirror": "none"})", "INVALID_ARG", "mirror");
        row("mirror of itself", R"({"output": "OUT-2", "mirror": "OUT-2"})", "INVALID_ARG", "mirror");
        row("primary", R"({"output": "OUT-2", "primary": false})", "INVALID_ARG", "primary");
        row("primary that goes off", R"({"output": "OUT-2", "primary": true, "enabled": false})", "INVALID_ARG",
            "primary");
    }
    void aWrongChangeChangesNothing()
    {
        QFETCH(const QByteArray, change);
        QFETCH(const QString, code);
        QFETCH(const QString, field);
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        const auto list = [&f]() {
            return f.call(QStringLiteral("outputs"), QStringLiteral("list")).result;
        };
        const QJsonValue before = list();
        const QJsonArray changes =
            QJsonDocument::fromJson(R"([{"output": "OUT-1", "scale": 2, "position": {"x": 9, "y": 9}}, )" + change
                                    + "]")
                .array();
        QCOMPARE(changes.size(), 2);
        const auto reply = f.call(QStringLiteral("outputs"), QStringLiteral("configure"), {QJsonValue(changes)});
        QCOMPARE(reply.errorCode, code);
        QCOMPARE(reply.errorDetail.value(QStringLiteral("field")).toString(), field);
        QVERIFY(!reply.errorMessage.isEmpty());
        QCOMPARE(list(), before);
        QCOMPARE(f.call(QStringLiteral("outputs"), QStringLiteral("confirm")).errorCode,
                 QStringLiteral("NOTHING_TO_CONFIRM"));
    }

    void changesOfOutputsLeaveAPicture()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/false, /*outputs=*/2));
        auto* const backend = dynamic_cast<LockTest::PresentingMockBackend*>(f.s.comp.backend());
        QVERIFY(backend);
        const QString outputs = QStringLiteral("outputs");
        const auto configure = [&f](const QByteArray& changes, int revertAfter) {
            return f.call(QStringLiteral("outputs"), QStringLiteral("configure"),
                          {QJsonDocument::fromJson(changes).array(), false, false, revertAfter});
        };
        const auto isOn = [&f](const char* name) {
            return f.s.comp.outputs().hot(f.s.comp.outputByName(name))->enabled;
        };
        const QByteArray allOff = R"([{"output": "OUT-1", "enabled": false}, {"output": "OUT-2", "enabled": false}])";
        QCOMPARE(configure(allOff, 0).errorCode, QStringLiteral("INVALID_ARG"));
        QVERIFY(!configure(R"([{"output": "OUT-2", "mirror": "OUT-1"}])", 0).isError());
        QVERIFY(!configure(R"([{"output": "OUT-2", "mirror": ""}])", 0).isError());
        QVERIFY(isOn("OUT-1") && isOn("OUT-2"));

        const QByteArray mode = R"([{"output": "OUT-2", "mode": {"width": 1920, "height": 1080}}])";
        QVERIFY(!f.call(outputs, QStringLiteral("configure"), {QJsonDocument::fromJson(mode).array(), true}).isError());
        QVERIFY(!backend->lastWasCommit);
        // The hardware checks no mode for a dark output.
        QVERIFY(!f.call(outputs, QStringLiteral("setPower"), {false, QStringLiteral("OUT-2")}).isError());
        QCOMPARE(configure(mode, 0).errorCode, QStringLiteral("NOT_SUPPORTED"));
        QVERIFY(!configure(R"([{"output": "OUT-2", "mode": {"width": 1280, "height": 720}}])", 0).isError());
        QVERIFY(!f.call(outputs, QStringLiteral("setPower"), {true}).isError());
        backend->acceptsConfigurations = false;
        const auto refused = configure(mode, 0);
        QCOMPARE(refused.errorCode, QStringLiteral("NOT_SUPPORTED"));
        QCOMPARE(refused.errorDetail.value(QStringLiteral("output")).toString(), QStringLiteral("OUT-2"));
        QCOMPARE(refused.errorDetail.value(QStringLiteral("field")).toString(), QStringLiteral("mode"));
        backend->acceptsConfigurations = true;
        backend->sessionActive = false;
        QCOMPARE(configure(mode, 0).errorCode, QStringLiteral("UNAVAILABLE"));
        backend->sessionActive = true;

        // The output that was on before goes away, so the present one stays on.
        QVERIFY(!configure(R"([{"output": "OUT-2", "enabled": false}])", 0).isError());
        QVERIFY(!configure(R"([{"output": "OUT-1", "enabled": false}, {"output": "OUT-2", "enabled": true}])", 1)
                     .isError());
        QVERIFY(f.s.comp.removeOutput(f.s.comp.outputByName("OUT-1")));
        QTest::qWait(1200);
        QCOMPARE(f.call(outputs, QStringLiteral("confirm")).errorCode, QStringLiteral("NOTHING_TO_CONFIRM"));
        QVERIFY(isOn("OUT-2"));
    }

    void onlyACustomModeGoesAway()
    {
        Fixture f;
        QVERIFY(f.init());
        const QString outputs = QStringLiteral("outputs");
        const QString remove = QStringLiteral("removeCustomMode");
        const QJsonArray mode{QStringLiteral("OUT-1"), 1234, 778, 60000};
        const auto modes = [&]() {
            return f.call(outputs, QStringLiteral("list")).result.toArray().first()[QStringLiteral("modes")].toArray();
        };
        const QJsonArray before = modes();
        QVERIFY(!before.isEmpty());
        const QJsonObject own = before.first().toObject();
        QCOMPARE(own.value(QStringLiteral("custom")), QJsonValue(false));
        QCOMPARE(f.call(outputs, remove,
                        {QStringLiteral("OUT-1"), own.value(QStringLiteral("width")),
                         own.value(QStringLiteral("height")), own.value(QStringLiteral("refreshMilliHz"))})
                     .errorCode,
                 QStringLiteral("NOT_SUPPORTED"));
        QCOMPARE(f.call(outputs, QStringLiteral("addCustomMode"), mode).result, QJsonValue(true));
        QCOMPARE(modes().size(), before.size() + 1);
        QCOMPARE(modes().last()[QStringLiteral("custom")], QJsonValue(true));

        QVERIFY(!f.call(outputs, QStringLiteral("setMode"), mode).isError());
        QCOMPARE(f.call(outputs, remove, mode).errorCode, QStringLiteral("NOT_SUPPORTED"));
        // The output can go back to the mode while nobody confirmed the other one.
        const QJsonObject other{
            {QStringLiteral("output"), QStringLiteral("OUT-1")},
            {QStringLiteral("mode"), QJsonObject{{QStringLiteral("width"), 1920}, {QStringLiteral("height"), 1080}}}};
        QVERIFY(!f.call(outputs, QStringLiteral("configure"), {QJsonValue(QJsonArray{other})}).isError());
        QCOMPARE(f.call(outputs, remove, mode).errorCode, QStringLiteral("NOT_SUPPORTED"));
        QCOMPARE(f.call(outputs, QStringLiteral("confirm")).result, QJsonValue(true));
        QCOMPARE(f.call(outputs, remove, mode).result, QJsonValue(true));
        QCOMPARE(modes(), before);
    }

    void thePartsOfTheShellAreListed()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        const QString outputs = QStringLiteral("outputs");
        const QString layers = QStringLiteral("layers");
        QCOMPARE(f.call(outputs, layers).result, QJsonValue(QJsonArray()));
        // The geometry is relative to the output, wherever that is.
        for (const auto& [name, x] : {std::pair{"OUT-1", 300}, std::pair{"OUT-2", 2000}}) {
            QVERIFY(f.s.comp.setOutputPosition(f.s.comp.outputByName(name), x, 70));
        }
        LockTest::Panel panel(f.s.oldClient, 40);
        f.s.pump();
        const QJsonArray all = f.call(outputs, layers).result.toArray();
        QCOMPARE(all.size(), 1);
        QJsonObject found = all.first().toObject();
        const QString output = found.take(QStringLiteral("output")).toString();
        const QJsonObject geometry = found.take(QStringLiteral("geometry")).toObject();
        QCOMPARE(geometry.value(QStringLiteral("x")), QJsonValue(0));
        QCOMPARE(geometry.value(QStringLiteral("y")), QJsonValue(0));
        QCOMPARE(geometry.value(QStringLiteral("width")), QJsonValue(1280));
        QCOMPARE(geometry.value(QStringLiteral("height")), QJsonValue(40));
        QCOMPARE(found,
                 (QJsonObject{{QStringLiteral("layer"), QStringLiteral("top")},
                              {QStringLiteral("namespace"), QStringLiteral("panel")},
                              {QStringLiteral("exclusiveZone"), 40},
                              {QStringLiteral("keyboard"), QStringLiteral("none")}}));
        QCOMPARE(f.call(outputs, layers, {output}).result.toArray(), all);
        const QString other = output == QLatin1String("OUT-1") ? QStringLiteral("OUT-2") : QStringLiteral("OUT-1");
        QCOMPARE(f.call(outputs, layers, {other}).result, QJsonValue(QJsonArray()));
    }

    void eachActivationTokenIsNew()
    {
        Fixture f;
        QVERIFY(f.init());
        const auto token = [&f](const QJsonArray& args) {
            return f.call(QStringLiteral("windows"), QStringLiteral("createActivationToken"), args)
                .result.toObject()
                .value(QStringLiteral("token"))
                .toString();
        };
        const QString first = token({QStringLiteral("app.chat")});
        const QString second = token({});
        QVERIFY(!first.isEmpty());
        QVERIFY(!second.isEmpty());
        QVERIFY(first != second);
        QCOMPARE(f.s.comp.xdgActivation().activeTokenCount(), std::size_t{2});
    }

    void aModeThatTheHardwareRefusesChangesNothing()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/false));
        auto* const backend = dynamic_cast<LockTest::PresentingMockBackend*>(f.s.comp.backend());
        QVERIFY(backend);
        const OutputId oid = f.s.comp.outputs().ids().front();
        const auto setMode = [&f](int width, int height) {
            return f.call(QStringLiteral("outputs"), QStringLiteral("setMode"),
                          {QStringLiteral("OUT-1"), width, height, 60000});
        };
        const auto size = [&f, oid]() {
            const OutputHot& hot = *f.s.comp.outputs().hot(oid);
            return QSize(hot.pixelWidth, hot.pixelHeight);
        };
        const QSize before = size();
        backend->configurations.clear();
        backend->acceptsConfigurations = false;
        QCOMPARE(setMode(1234, 777).errorCode, QStringLiteral("NOT_SUPPORTED"));
        QCOMPARE(size(), before);
        QCOMPARE(backend->configurations.size(), 1U);

        // Another virtual terminal is active, so the mode is not the reason.
        backend->sessionActive = false;
        const auto unavailable = setMode(1920, 1080);
        QCOMPARE(unavailable.errorCode, QStringLiteral("UNAVAILABLE"));
        QVERIFY(unavailable.errorMessage.contains(QStringLiteral("virtual terminal")));
        const auto staysOn =
            f.call(QStringLiteral("outputs"), QStringLiteral("setEnabled"), {QStringLiteral("OUT-1"), false});
        QCOMPARE(staysOn.errorCode, QStringLiteral("UNAVAILABLE"));
        QCOMPARE(size(), before);
        QCOMPARE(backend->configurations.size(), 1U);
        backend->sessionActive = true;

        backend->acceptsConfigurations = true;
        QCOMPARE(setMode(1920, 1080).result, QJsonValue(true));
        QCOMPARE(size(), QSize(1920, 1080));
        QCOMPARE(backend->configurations.size(), 2U);
        const OutputConfigProposal& sent = backend->configurations.back().front();
        QVERIFY(sent.output == oid && sent.enabled && sent.hasMode);
        QCOMPARE(QSize(sent.width, sent.height), QSize(1920, 1080));
        QCOMPARE(sent.refreshMilliHz, 60000);
        // The mode that is already set does not go to the hardware.
        QCOMPARE(setMode(1920, 1080).result, QJsonValue(true));
        QCOMPARE(backend->configurations.size(), 2U);

        // An output that is off keeps its mode.
        QVERIFY(f.s.comp.setOutputEnabled(oid, false));
        QCOMPARE(setMode(1234, 777).errorCode, QStringLiteral("NOT_SUPPORTED"));
        QCOMPARE(size(), QSize(1920, 1080));
        QCOMPARE(backend->configurations.size(), 2U);
    }

    void aWorkspaceThatCannotGoToTheOutputIsAnError()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        Compositor& comp = f.s.comp;
        comp.setWorkspaceConfig(WorkspaceConfig{.mode = WorkspaceSwitchMode::PerOutput, .count = 1});
        const std::vector<OutputId> outputs{comp.outputs().ids().begin(), comp.outputs().ids().end()};
        QCOMPARE(outputs.size(), 2U);
        const WorkspaceId first = comp.activeWorkspaceForOutput(outputs[0]);
        const WorkspaceId second = comp.activeWorkspaceForOutput(outputs[1]);
        QVERIFY(first.isValid() && second.isValid() && first != second);
        QCOMPARE(comp.workspaces().ids().size(), 2U);
        const auto idOf = [&comp](WorkspaceId id) {
            return QString::fromStdString(comp.workspaces().cold(id)->uuid);
        };
        const QString workspaces = QStringLiteral("workspaces");
        QCOMPARE(f.call(QStringLiteral("windows"), QStringLiteral("setWorkspaces"),
                        {f.stableId(), QJsonArray{idOf(first), idOf(second)}})
                     .errorCode,
                 QStringLiteral("NOT_SUPPORTED"));

        const QString target = QString::fromStdString(comp.outputs().cold(outputs[1])->name);
        const auto activate = [&]() {
            return f.call(workspaces, QStringLiteral("activateOnOutput"), {idOf(first), target});
        };
        QCOMPARE(activate().errorCode, QStringLiteral("NOT_SUPPORTED"));
        QCOMPARE(comp.workspaces().hot(first)->output, outputs[0]);
        QCOMPARE(comp.activeWorkspaceForOutput(outputs[1]), second);

        // With a second workspace on its output, it moves.
        QVERIFY(!f.call(workspaces, QStringLiteral("createOnOutput"),
                        {QStringLiteral("more"), QString::fromStdString(comp.outputs().cold(outputs[0])->name)})
                     .isError());
        QCOMPARE(activate().result, QJsonValue(true));
        QCOMPARE(comp.activeWorkspaceForOutput(outputs[1]), first);
    }

    void aWorkspaceMovesToAnotherOutput()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        Compositor& comp = f.s.comp;
        comp.setWorkspaceConfig(WorkspaceConfig{.mode = WorkspaceSwitchMode::PerOutput, .count = 1});
        const std::vector<OutputId> outputs{comp.outputs().ids().begin(), comp.outputs().ids().end()};
        const WorkspaceId first = comp.activeWorkspaceForOutput(outputs[0]);
        const WorkspaceId second = comp.activeWorkspaceForOutput(outputs[1]);
        const auto nameOf = [&comp](OutputId id) {
            return QString::fromStdString(comp.outputs().cold(id)->name);
        };
        const QString uuid = QString::fromStdString(comp.workspaces().cold(first)->uuid);
        const auto move = [&] {
            return f.call(QStringLiteral("workspaces"), QStringLiteral("moveToOutput"), {uuid, nameOf(outputs[1])});
        };
        QCOMPARE(move().errorCode, QStringLiteral("NOT_SUPPORTED"));
        QCOMPARE(comp.workspaces().hot(first)->output, outputs[0]);
        QVERIFY(!f.call(QStringLiteral("workspaces"), QStringLiteral("createOnOutput"),
                        {QStringLiteral("more"), nameOf(outputs[0])})
                     .isError());
        QCOMPARE(move().result, QJsonValue(true));
        QCOMPARE(comp.workspaces().hot(first)->output, outputs[1]);
        QCOMPARE(comp.views().hot(f.s.oldView)->output, outputs[1]);
        // It moves without a change of what the output shows.
        QCOMPARE(comp.activeWorkspaceForOutput(outputs[1]), second);
        QVERIFY(comp.activeWorkspaceForOutput(outputs[0]) != first);
    }

    void aPropertyWinsOverTheWindowRules()
    {
        const auto action = [](QLatin1StringView type, const QJsonValue& value) {
            return PhosphorRules::RuleAction{QString(type),
                                             QJsonObject{{PhosphorEngineRules::ActionParam::Value, value}}};
        };
        Fixture f;
        QVERIFY(f.init());
        namespace ActionType = PhosphorEngineRules::ActionType;
        PhosphorRules::Rule rule;
        rule.id = QUuid::createUuid();
        rule.name = QStringLiteral("old");
        rule.match = PhosphorRules::MatchExpression::makeLeaf(PhosphorRules::Field::AppId,
                                                              PhosphorRules::Operator::Equals, QStringLiteral("old"));
        rule.actions = {action(ActionType::SetOpacity, 0.5), action(ActionType::ScrollFactor, 3),
                        action(ActionType::SetHideTitleBar, true),
                        action(ActionType::SetWindowLayer, QString(PhosphorEngineRules::WindowLayerToken::Above))};
        PhosphorRules::RuleSet rules;
        (void)rules.setRules({rule});
        QVERIFY(f.placement->runtime()->ruleService()->setAllRules(
            QString::fromUtf8(QJsonDocument(rules.toJson()).toJson(QJsonDocument::Compact))));

        const QString windows = QStringLiteral("windows");
        const QStringList names{QStringLiteral("opacity"),   QStringLiteral("scrollFactor"), QStringLiteral("noBorder"),
                                QStringLiteral("keepAbove"), QStringLiteral("keepBelow"),    QStringLiteral("urgent")};
        const auto state = [&] {
            const QJsonObject window = f.call(windows, QStringLiteral("get"), {f.stableId()}).result.toObject();
            QJsonObject some;
            for (const QString& name : names) {
                some.insert(name, window.value(name));
            }
            return some;
        };
        const auto of = [&names](const QJsonArray& values) {
            QJsonObject all;
            for (qsizetype i = 0; i < names.size(); ++i) {
                all.insert(names[i], values[i]);
            }
            return all;
        };
        const auto set = [&](const QJsonObject& properties) {
            return f.call(windows, QStringLiteral("setProperties"), {f.stableId(), properties});
        };
        // The title bar of a client is not a part that Phosphor can take away.
        QTRY_COMPARE(state(), of({0.5, 3, false, true, false, false}));
        QCOMPARE(set({{QStringLiteral("opacity"), 0.8}, {QStringLiteral("noBorder"), true}}).errorCode,
                 QStringLiteral("NOT_SUPPORTED"));
        QCOMPARE(state(), of({0.5, 3, false, true, false, false}));
        (void)f.s.comp.setViewServerDecorations(f.s.oldView, true);
        const QJsonObject ofRule = of({0.5, 3, true, true, false, false});
        QTRY_COMPARE(state(), ofRule);

        // A window with the focus asks for no attention.
        f.s.comp.focusView(ViewId{});
        const QJsonObject chosen = of({0.8, 2.5, false, false, true, true});
        QVERIFY(f.subscribe(windows, QStringLiteral("windowStateChanged")));
        f.events.clear();
        QCOMPARE(set(chosen).result, QJsonValue(true));
        QCOMPARE(state(), chosen);
        QTRY_VERIFY(!f.events.isEmpty()
                    && f.events.last().args.first().toObject().value(names.first()).toDouble() == 0.8);
        f.placement->reloadWindowRules();
        QCOMPARE(state(), chosen);

        // One wrong part, and nothing changes.
        QCOMPARE(set({{QStringLiteral("opacity"), 0.1}, {QStringLiteral("wrong"), true}}).errorCode,
                 QStringLiteral("INVALID_ARG"));
        QCOMPARE(state(), chosen);

        // The rules have it again, one property at a time.
        QVERIFY(!set({{QStringLiteral("opacity"), QJsonValue::Null}}).isError());
        QCOMPARE(state(), of({0.5, 2.5, false, false, true, true}));
        QVERIFY(!set({{QStringLiteral("scrollFactor"), QJsonValue::Null},
                      {QStringLiteral("noBorder"), QJsonValue::Null},
                      {QStringLiteral("keepAbove"), QJsonValue::Null},
                      {QStringLiteral("keepBelow"), QJsonValue::Null},
                      {QStringLiteral("urgent"), QJsonValue::Null}})
                     .isError());
        QCOMPARE(state(), ofRule);

        // The choice ends with the window.
        QVERIFY(!set({{QStringLiteral("opacity"), 0.8}}).isError());
        f.s.oldWindow->hide();
        wl_surface_commit(f.s.oldWindow->surface); // The next map starts with a commit without content.
        f.s.pump();
        QVERIFY(f.placement->windowProperties(f.s.oldView) == WindowProperties{});
        QCOMPARE(set({{QStringLiteral("opacity"), 0.8}}).errorCode, QStringLiteral("NOT_SUPPORTED"));
        QCOMPARE(f.s.map(f.s.oldClient, *f.s.oldWindow), f.s.oldView);
        QTRY_COMPARE(state(), ofRule);
    }

    void theLayerOfACommandEndsWithAChoiceOfTheUser()
    {
        Fixture f;
        QVERIFY(f.init());
        const auto set = [&f](const char* name, const QJsonValue& value) {
            return !f.call(QStringLiteral("windows"), QStringLiteral("setProperties"),
                           {f.stableId(), QJsonObject{{QLatin1StringView(name), value}}})
                        .isError();
        };
        const auto layer = [&f] {
            const ViewHot* const vh = f.s.comp.views().hot(f.s.oldView);
            return vh->keepAbove ? 1 : vh->keepBelow ? -1 : 0;
        };
        const int before = layer();
        QVERIFY(set("keepBelow", true));
        QCOMPARE(layer(), -1);
        QVERIFY(set("keepAbove", true));
        QCOMPARE(layer(), 1);
        QVERIFY(set("keepAbove", QJsonValue::Null));
        QCOMPARE(layer(), before);

        QVERIFY(set("keepAbove", true));
        QVERIFY(f.s.comp.setViewKeepBelow(f.s.oldView, true));
        QVERIFY(!f.placement->windowProperties(f.s.oldView).keepAbove);
        QCOMPARE(layer(), -1);
    }

    void theBorderAndTheUrgentStateOfACommandEndWithTheWindow()
    {
        Fixture f;
        QVERIFY(f.init());
        Compositor& comp = f.s.comp;
        const ViewId view = f.s.oldView;
        (void)comp.setViewServerDecorations(view, true);
        const auto set = [&f](const char* name, const QJsonValue& value) {
            return f
                .call(QStringLiteral("windows"), QStringLiteral("setProperties"),
                      {f.stableId(), QJsonObject{{QLatin1StringView(name), value}}})
                .errorCode;
        };
        const auto hasBorder = [&] {
            return !comp.views().hot(view)->noBorder;
        };
        comp.focusView(view);
        QCOMPARE(set("urgent", true), QStringLiteral("NOT_SUPPORTED"));
        {
            // The user is at the window with its modal dialog too.
            LockTest::Window dialogWindow(f.s.oldClient, "dialog");
            dialogWindow.setParent(*f.s.oldWindow);
            const ViewId dialog = f.s.map(f.s.oldClient, dialogWindow);
            comp.setToplevelModal(comp.views().hot(dialog)->toplevel, true);
            comp.focusView(view);
            QCOMPARE(comp.activeView(), dialog);
            QCOMPARE(set("urgent", true), QStringLiteral("NOT_SUPPORTED"));
            QVERIFY(!comp.views().hot(view)->urgent);
        }
        f.s.pump();
        comp.focusView(ViewId{});
        QCOMPARE(set("urgent", true), QString());
        QCOMPARE(set("noBorder", true), QString());
        QVERIFY(!hasBorder());
        QVERIFY(f.subscribe(QStringLiteral("windows"), QStringLiteral("windowStateChanged")));
        f.events.clear();
        comp.focusView(view);
        QTRY_VERIFY(!f.events.isEmpty()
                    && f.events.last().args.first().toObject().value(QStringLiteral("urgent")) == QJsonValue(false));

        comp.focusView(ViewId{});
        QCOMPARE(set("urgent", true), QString());
        f.s.oldWindow->hide();
        wl_surface_commit(f.s.oldWindow->surface); // The next map starts with a commit without content.
        f.s.pump();
        for (const char* const name : {"urgent", "noBorder", "opacity"}) {
            QCOMPARE(set(name, QJsonValue::Null), QStringLiteral("NOT_SUPPORTED"));
        }
        for (const char* const function : {"raise", "lower"}) {
            QCOMPARE(f.call(QStringLiteral("windows"), QString::fromLatin1(function), {f.stableId()}).errorCode,
                     QStringLiteral("NOT_SUPPORTED"));
        }
        QCOMPARE(f.s.map(f.s.oldClient, *f.s.oldWindow), view);
        QVERIFY(hasBorder());
        QVERIFY(!comp.views().hot(view)->urgent);
    }

    /// An X11 client can ask for no border, and it can change its mind while a command hides the border.
    void theBorderOfACommandComesBeforeTheOneOfTheClient()
    {
        Fixture f;
        QVERIFY(f.init());
        Compositor& comp = f.s.comp;
        const ViewId view = f.s.oldView;
        (void)comp.setViewServerDecorations(view, true);
        const auto set = [&f](const QJsonValue& value) {
            return f
                .call(QStringLiteral("windows"), QStringLiteral("setProperties"),
                      {f.stableId(), QJsonObject{{QStringLiteral("noBorder"), value}}})
                .errorCode;
        };
        const auto hasBorder = [&] {
            return !comp.views().hot(view)->noBorder;
        };
        const RectI content = comp.views().hot(view)->geometry;
        const RectI frame = comp.viewFrameGeometry(view);
        QVERIFY(content != frame);
        QCOMPARE(set(true), QString());
        QCOMPARE(comp.views().hot(view)->geometry, frame);
        QVERIFY(comp.setViewClientNoBorder(view, false));
        QVERIFY(!hasBorder());
        QVERIFY(comp.setViewClientNoBorder(view, true));
        QVERIFY(comp.setViewClientNoBorder(view, false));
        QVERIFY(!hasBorder());
        QCOMPARE(comp.views().hot(view)->geometry, frame);
        QCOMPARE(set(QJsonValue::Null), QString());
        QVERIFY(hasBorder());
        QCOMPARE(comp.views().hot(view)->geometry, content);

        QCOMPARE(set(true), QString());
        QVERIFY(comp.setViewClientNoBorder(view, true));
        QCOMPARE(set(QJsonValue::Null), QString());
        QVERIFY(!hasBorder());
        QCOMPARE(set(false), QStringLiteral("NOT_SUPPORTED"));
        QVERIFY(comp.setViewClientNoBorder(view, false));
        QVERIFY(hasBorder());
        QCOMPARE(set(false), QString());
    }

    void aTabGroupChangesAsOneWindow()
    {
        Fixture f;
        QVERIFY(f.init());
        QVERIFY(f.s.openNew(/*asks=*/false));
        Compositor& comp = f.s.comp;
        const TabGroupId group = comp.createTabGroup(f.s.oldView);
        QVERIFY(comp.addViewToTabGroup(group, f.s.newView));
        const ViewId shown = comp.shownTabFor(f.s.oldView);
        const ViewId hidden = shown == f.s.oldView ? f.s.newView : f.s.oldView;
        const auto call = [&](const char* function, QJsonArray args) {
            args.prepend(QString::number(hidden.raw));
            return f.call(QStringLiteral("windows"), QString::fromLatin1(function), args).errorCode;
        };
        const auto isMinimized = [&] {
            return comp.views().hot(shown)->minimized;
        };
        QCOMPARE(call("setMinimized", {true}), QString());
        QVERIFY(isMinimized());
        QCOMPARE(call("setMinimized", {false}), QString());
        QVERIFY(!isMinimized());
        QVERIFY(comp.setViewFloating(shown, true));
        QCOMPARE(call("setGeometry", {200, 210, 320, 240}), QString());
        f.s.pump();
        QCOMPARE(comp.views().hot(shown)->geometry, (RectI{200, 210, 320, 240}));
        QCOMPARE(call("raise", {}), QString());
        QCOMPARE(call("lower", {}), QString());
    }

    void aWindowGetsItsPlace()
    {
        Fixture f;
        QVERIFY(f.init());
        Compositor& comp = f.s.comp;
        const ViewId view = f.s.oldView;
        const QString windows = QStringLiteral("windows");
        const auto place = [&](int x, int y, int width, int height) {
            return f.call(windows, QStringLiteral("setGeometry"), {f.stableId(), x, y, width, height});
        };
        const auto refused = [&] {
            const RectI before = comp.views().hot(view)->geometry;
            const auto reply = place(200, 210, 320, 240);
            return reply.errorCode == QLatin1String("NOT_SUPPORTED")
                && reply.errorMessage.contains(QStringLiteral("windows.setFloating"))
                && comp.views().hot(view)->geometry == before;
        };
        const auto toggle = [&](const char* function, bool on) {
            return !f.call(windows, QString::fromLatin1(function), {f.stableId(), on}).isError();
        };
        QVERIFY(toggle("setFloating", true));
        QCOMPARE(place(200, 210, 320, 240).result, QJsonValue(true));
        QCOMPARE(comp.views().hot(view)->geometry, (RectI{200, 210, 320, 240}));
        QVERIFY(place(20000, 0, 320, 240).errorMessage.contains(QStringLiteral("No output")));

        f.s.oldWindow->setSizeLimits(250, 150, 400, 300);
        f.s.oldWindow->show(320, 240);
        f.s.pump();
        const QJsonObject window = f.call(windows, QStringLiteral("get"), {f.stableId()}).result.toObject();
        QCOMPARE(window.value(QStringLiteral("minSize")).toObject(),
                 (QJsonObject{{QStringLiteral("width"), 250}, {QStringLiteral("height"), 150}}));
        QCOMPARE(window.value(QStringLiteral("maxSize")).toObject(),
                 (QJsonObject{{QStringLiteral("width"), 400}, {QStringLiteral("height"), 300}}));
        QVERIFY(!place(200, 210, 100, 900).isError());
        QCOMPARE(comp.views().hot(view)->geometry, (RectI{200, 210, 250, 300}));
        // A terminal of X11 grows in steps.
        comp.views().hot(view)->sizeHints.widthInc = 30;
        QVERIFY(!place(200, 210, 300, 240).isError());
        QCOMPARE(comp.views().hot(view)->geometry, (RectI{200, 210, 280, 240}));
        comp.views().hot(view)->sizeHints = {};

        QVERIFY(toggle("setMaximized", true));
        QVERIFY(refused());
        QVERIFY(toggle("setMaximized", false));
        QVERIFY(toggle("setFullscreen", true));
        QVERIFY(refused());
        QVERIFY(toggle("setFullscreen", false));
        QVERIFY(!place(200, 210, 320, 240).isError());

        QVERIFY(comp.setWorkspaceLayoutMode(comp.activeWorkspace(), WorkspaceLayoutMode::Scroll));
        QVERIFY(toggle("setFloating", false));
        QTRY_VERIFY(f.placement->enginePlaceFor(view).isHeld);
        QVERIFY(refused());
        QVERIFY(toggle("setMinimized", true));
        QVERIFY(refused());
        QVERIFY(toggle("setMinimized", false));
        QTRY_VERIFY(f.placement->enginePlaceFor(view).isHeld);
        QVERIFY(toggle("setFloating", true));
        // The float gets its own frame in a layout that waits for the client.
        QVERIFY(comp.layoutTransactions().entryFor(view));
        QCOMPARE(place(300, 310, 320, 240).errorCode, QString());
        for (int i = 0; i < 5; ++i) {
            f.s.advance(100'000'000);
            f.s.pump();
        }
        QCOMPARE(comp.views().hot(view)->geometry, (RectI{300, 310, 320, 240}));
    }

    void theListTellsTheStateOfAWindow()
    {
        Fixture f;
        QVERIFY(f.init());
        QVERIFY(f.s.openNew());
        const QString windows = QStringLiteral("windows");
        const QString newId = QString::fromStdString(f.s.comp.views().cold(f.s.newView)->stableId);
        const auto value = [&](const QString& id, const char* field) {
            return f.call(windows, QStringLiteral("get"), {id}).result.toObject().value(QLatin1StringView(field));
        };
        f.s.comp.focusView(f.s.newView);
        QCOMPARE(value(newId, "focusOrder"), QJsonValue(0));
        QCOMPARE(value(f.stableId(), "focusOrder"), QJsonValue(1));
        // The clients of the test are in this process.
        QCOMPARE(value(newId, "pid"), QJsonValue(static_cast<qint64>(::getpid())));
        QCOMPARE(value(newId, "xwayland"), QJsonValue(false));

        const auto active = [&] {
            const auto reply = f.call(windows, QStringLiteral("active"));
            return reply.isError() ? reply.errorCode
                                   : reply.result.toObject().value(QStringLiteral("stableId")).toString();
        };
        QCOMPARE(active(), newId);
        f.s.comp.focusView(ViewId{});
        QCOMPARE(active(), QString());

        QVERIFY(!f.call(windows, QStringLiteral("setMinimized"), {newId, true}).isError());
        QCOMPARE(value(newId, "minimized"), QJsonValue(true));
        QVERIFY(!f.call(windows, QStringLiteral("setMinimized"), {newId, false}).isError());
        QCOMPARE(value(newId, "minimized"), QJsonValue(false));
        QVERIFY(!f.call(windows, QStringLiteral("setShaded"), {newId, true}).isError());
        QCOMPARE(value(newId, "shaded"), QJsonValue(true));
    }

    /// The order of windows.list is the one that the screen shows.
    void aWindowThatStaysAboveKeepsItsPlace()
    {
        Fixture f;
        QVERIFY(f.init());
        QVERIFY(f.s.openNew(/*asks=*/false));
        Compositor& comp = f.s.comp;
        const ViewId a = f.s.oldView;
        const ViewId b = f.s.newView;
        Window third(f.s.newClient, "third");
        const ViewId c = f.s.map(f.s.newClient, third);
        const auto setLayer = [&](ViewId view, const char* name, bool on) {
            return !f.call(QStringLiteral("windows"), QStringLiteral("setProperties"),
                           {QString::number(view.raw), QJsonObject{{QLatin1StringView(name), on}}})
                        .isError();
        };
        for (const ViewId view : {a, b, c}) {
            // Without this, a window that floats stays above.
            QVERIFY(setLayer(view, "keepAbove", false));
        }
        const auto call = [&](const char* function, ViewId view) {
            return !f.call(QStringLiteral("windows"), QString::fromLatin1(function), {QString::number(view.raw)})
                        .isError();
        };
        const auto order = [&] {
            // The nodes of the scene must have the order of the list.
            std::vector<ViewId> drawn;
            const NodeId parent = comp.scene().hot(comp.views().hot(a)->viewRootNode)->parent;
            for (NodeId node = comp.scene().hot(parent)->firstChild; node.isValid();
                 node = comp.scene().hot(node)->nextSibling) {
                for (const ViewId view : comp.views().ids()) {
                    if (comp.views().hot(view)->viewRootNode == node) {
                        drawn.push_back(view);
                    }
                }
            }
            return drawn == comp.stackingOrder() ? drawn : std::vector<ViewId>{};
        };
        using Order = std::vector<ViewId>;
        QVERIFY(call("raise", a) && call("raise", b) && call("raise", c));
        QCOMPARE(order(), (Order{a, b, c}));
        QVERIFY(call("raise", a));
        QCOMPARE(order(), (Order{b, c, a}));
        QVERIFY(call("lower", a));
        QCOMPARE(order(), (Order{a, b, c}));

        QVERIFY(setLayer(a, "keepAbove", true));
        QCOMPARE(order(), (Order{b, c, a}));
        QVERIFY(call("raise", b));
        QCOMPARE(order(), (Order{c, b, a}));
        comp.focusView(c);
        QVERIFY(call("raise", c) && call("lower", a));
        QCOMPARE(order(), (Order{b, c, a}));
    }

    void theEndOfTheRowIsNoError()
    {
        Fixture f;
        QVERIFY(f.init());
        const QJsonObject unchanged{{QStringLiteral("changed"), false}};
        QCOMPARE(f.call(QStringLiteral("windows"), QStringLiteral("focusDirection"), {QStringLiteral("left")}).result,
                 QJsonValue(unchanged));
        QCOMPARE(f.call(QStringLiteral("workspaces"), QStringLiteral("activateDirection"),
                        {QStringLiteral("left"), QString(), false})
                     .result,
                 QJsonValue(unchanged));
    }

    static QJsonObject readFile(const QString& path)
    {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
    }

    static QJsonObject settingOf(Fixture& f, const char* path)
    {
        return f.call(QStringLiteral("config"), QStringLiteral("get"), {QString::fromLatin1(path)}).result.toObject();
    }

    static QJsonObject settingWith(const QJsonValue& value, const QJsonValue& otherwise, bool isSaved)
    {
        return {{QStringLiteral("value"), value},
                {QStringLiteral("default"), otherwise},
                {QStringLiteral("saved"), isSaved}};
    }

    void oneSettingChangesAndGoesBack()
    {
        Fixture f;
        QVERIFY(f.init());
        const QString config = QStringLiteral("config");
        QVERIFY(f.writeConfig(R"({"mine": [1], "display": {"note": "x", "hdr": false}})"));
        QVERIFY(!f.call(config, QStringLiteral("reload")).isError());
        QVERIFY(f.subscribe(config, QStringLiteral("changed")));
        const QString on = QStringLiteral("on");
        const QString off = QStringLiteral("off");
        const QString vrr = QStringLiteral("display.vrr");
        QCOMPARE(settingOf(f, "display.vrr"), settingWith(off, off, false));
        QCOMPARE(settingOf(f, "display.hdr"), settingWith(false, false, true));

        const auto set = f.call(config, QStringLiteral("set"), {vrr, on, true});
        QVERIFY2(!set.isError(), qPrintable(set.errorMessage));
        QCOMPARE(f.s.comp.vrrMode(), VrrMode::On);
        QCOMPARE(settingOf(f, "display.vrr"), settingWith(on, off, true));
        QCOMPARE(f.take("config.changed"), QJsonArray{QJsonValue(QJsonArray{vrr})});
        const QJsonObject changed =
            QJsonDocument::fromJson(R"({"mine": [1], "display": {"note": "x", "hdr": false, "vrr": "on"}})").object();
        QCOMPARE(readFile(f.configPath()), changed);
        // The watcher has nothing to read again.
        QCOMPARE(f.config->loadedFingerprint(), ConfigFileFingerprint::read(f.configPath()));

        // The same value again is no change.
        QVERIFY(!f.call(config, QStringLiteral("set"), {vrr, on, true}).isError());
        QCOMPARE(f.take("config.changed"), QJsonArray());

        QVERIFY(!f.call(config, QStringLiteral("unset"), {vrr, true}).isError());
        QCOMPARE(f.s.comp.vrrMode(), VrrMode::Off);
        QCOMPARE(settingOf(f, "display.vrr"), settingWith(off, off, false));
        QCOMPARE(readFile(f.configPath()).value(QStringLiteral("display")).toObject().contains(QStringLiteral("vrr")),
                 false);
        // To take out what is not there writes nothing.
        QVERIFY(!f.call(config, QStringLiteral("unset"), {QStringLiteral("cursor.size"), true}).isError());
        QVERIFY(!readFile(f.configPath()).contains(QStringLiteral("cursor")));
    }

    void aTemporaryValueEndsWithTheNextReload()
    {
        Fixture f;
        QVERIFY(f.init());
        const QString config = QStringLiteral("config");
        QVERIFY(f.writeConfig(R"({"display": {"vrr": "on"}})"));
        QVERIFY(!f.call(config, QStringLiteral("reload")).isError());
        const QJsonObject file = readFile(f.configPath());
        const QString vrr = QStringLiteral("display.vrr");
        const QString off = QStringLiteral("off");
        const QString fullscreen = QStringLiteral("fullscreen");

        QVERIFY(!f.call(config, QStringLiteral("set"), {vrr, fullscreen, false}).isError());
        QCOMPARE(f.s.comp.vrrMode(), VrrMode::Fullscreen);
        QCOMPARE(readFile(f.configPath()), file);
        QCOMPARE(settingOf(f, "display.vrr"), settingWith(fullscreen, off, false));
        // The change of another setting keeps it.
        QVERIFY(!f.call(config, QStringLiteral("set"), {QStringLiteral("display.allowTearing"), true, true}).isError());
        QCOMPARE(settingOf(f, "display.vrr"), settingWith(fullscreen, off, false));
        QCOMPARE(readFile(f.configPath()).value(QStringLiteral("display")).toObject().value(QStringLiteral("vrr")),
                 QJsonValue(QStringLiteral("on")));

        QVERIFY(!f.call(config, QStringLiteral("unset"), {vrr, false}).isError());
        QCOMPARE(f.s.comp.vrrMode(), VrrMode::Off);
        QCOMPARE(settingOf(f, "display.vrr"), settingWith(off, off, false));

        QVERIFY(f.subscribe(config, QStringLiteral("changed")));
        QVERIFY(!f.call(config, QStringLiteral("reload")).isError());
        QCOMPARE(f.s.comp.vrrMode(), VrrMode::On);
        QCOMPARE(settingOf(f, "display.vrr"), settingWith(QStringLiteral("on"), off, true));
        QCOMPARE(f.take("config.changed"), QJsonArray{QJsonValue(QJsonArray{vrr})});
        QVERIFY(f.s.comp.allowTearing());
    }

    void aChangeKeepsWhatAnotherProgramSaved()
    {
        Fixture f;
        QVERIFY(f.init());
        const QString config = QStringLiteral("config");
        const QString set = QStringLiteral("set");
        // A settings page that read the file before the call and saves after it.
        PhosphorConfig::JsonBackend page(f.configPath());
        QVERIFY(!f.call(config, set, {QStringLiteral("display.vrr"), QStringLiteral("on"), true}).isError());
        QJsonObject root = page.jsonRootSnapshot();
        root.insert(QStringLiteral("cursor"), QJsonObject{{QStringLiteral("size"), 48}});
        page.replaceRoot(root);
        QVERIFY(page.commit());
        // Phosphor did not read this save yet. It keeps it, and the watcher still sees a new file.
        QVERIFY(!f.call(config, set, {QStringLiteral("display.allowTearing"), true, true}).isError());
        const QJsonObject file = readFile(f.configPath());
        QCOMPARE(file.value(QStringLiteral("cursor")).toObject().value(QStringLiteral("size")), QJsonValue(48));
        QCOMPARE(file.value(QStringLiteral("display")).toObject(),
                 (QJsonObject{{QStringLiteral("vrr"), QStringLiteral("on")}, {QStringLiteral("allowTearing"), true}}));
        QVERIFY(file.contains(QStringLiteral("binds")));
        QVERIFY(f.config->loadedFingerprint() != ConfigFileFingerprint::read(f.configPath()));
        QCOMPARE(settingOf(f, "cursor.size").value(QStringLiteral("saved")), QJsonValue(false));
        QVERIFY(!f.call(config, QStringLiteral("reload")).isError());
        QCOMPARE(settingOf(f, "cursor.size").value(QStringLiteral("value")), QJsonValue(48));
    }

    void aChangeLeavesWhatOtherFunctionsSet()
    {
        Fixture f;
        QVERIFY(f.init());
        const auto set = [&f](const char* path, const QJsonValue& value) {
            return !f.call(QStringLiteral("config"), QStringLiteral("set"), {QString::fromLatin1(path), value, true})
                        .isError();
        };
        QVERIFY(!f.call(QStringLiteral("accessibility"), QStringLiteral("setZoom"), {2.0}).isError());
        QVERIFY(!f.call(QStringLiteral("effects"), QStringLiteral("setBlur"), {false, 20, 0.5}).isError());
        const bool hasAnimations = f.s.comp.effectsConfig().animationsEnabled;
        QVERIFY(set("accessibility.grayscale", true));
        QVERIFY(set("effects.windowAnimMs", 70));
        QVERIFY(set("display.vrr", QStringLiteral("on")));
        QCOMPARE(f.s.comp.accessibilityState().zoomFactor, 2.0F);
        QVERIFY(f.s.comp.accessibilityState().grayscale);
        QCOMPARE(f.s.comp.effectsConfig().blurEnabled, false);
        QCOMPARE(f.s.comp.effectsConfig().blurRadiusPx, 20);
        QCOMPARE(f.s.comp.effectsConfig().windowAnimMs, 70U);
        QCOMPARE(f.s.comp.effectsConfig().animationsEnabled, hasAnimations);

        // The command line can set these at the start.
        FocusConfig focus = f.s.comp.input().focusConfig();
        focus.policy = FocusPolicy::Sloppy;
        f.s.comp.setFocusConfig(focus);
        f.s.comp.setDecorationMode(DecorationMode::ClientSide);
        QVERIFY(set("input.xkbLayout", QStringLiteral("us,de")));
        QVERIFY(f.s.comp.input().keymap().setActiveGroup(1));
        QVERIFY(set("input.repeatRate", 31));
        QVERIFY(set("input.perWindowLayout", true));
        QVERIFY(set("input.raiseOnFocus", true));
        QVERIFY(set("decorations.borderWidth", 3));
        QCOMPARE(f.s.comp.input().keymap().wireState().group, 1U);
        QCOMPARE(f.s.comp.input().keyboardConfig().repeatRate, 31);
        QVERIFY(f.s.comp.input().keyboardConfig().perWindowLayout);
        QCOMPARE(f.s.comp.input().focusConfig().policy, FocusPolicy::Sloppy);
        QVERIFY(f.s.comp.input().focusConfig().raiseOnFocus);
        QCOMPARE(f.s.comp.decorationMode(), DecorationMode::ClientSide);
        QCOMPARE(f.s.comp.decorationStyle().borderWidth, 3);

        // The value of the setting itself counts, also when the configuration had it before.
        QVERIFY(set("accessibility.zoom", 1));
        QCOMPARE(f.s.comp.accessibilityState().zoomFactor, 1.0F);
    }

    void aNewListOfOutputsChangesOnlyTheOutputsInIt()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        const std::vector<OutputId> ids(f.s.comp.outputs().ids().begin(), f.s.comp.outputs().ids().end());
        const auto nameOf = [&f](OutputId id) {
            return QString::fromStdString(f.s.comp.outputs().cold(id)->name);
        };
        const auto nitsOf = [&f](OutputId id) {
            return f.call(QStringLiteral("outputs"), QStringLiteral("list"))
                .result.toArray()
                .at(id == f.s.comp.outputs().ids().front() ? 0 : 1)
                .toObject()
                .value(QStringLiteral("sdrBrightnessNits"))
                .toDouble();
        };
        const auto set = [&f](const char* path, const QJsonValue& value) {
            return !f.call(QStringLiteral("config"), QStringLiteral("set"), {QString::fromLatin1(path), value, true})
                        .isError();
        };
        QVERIFY(
            !f.call(QStringLiteral("outputs"), QStringLiteral("setSdrBrightness"), {nameOf(ids[1]), 300}).isError());
        QVERIFY(set("outputs",
                    QJsonArray{QJsonObject{{QStringLiteral("name"), nameOf(ids[0])},
                                           {QStringLiteral("sdrBrightnessNits"), 250},
                                           {QStringLiteral("nightLight"), false}}}));
        QVERIFY(!f.s.comp.outputs().hot(ids[0])->nightLightEnabled);
        QCOMPARE(nitsOf(ids[0]), 250.0);
        QCOMPARE(nitsOf(ids[1]), 300.0);
        // The value of the entry wins over the global one.
        const auto description = f.s.comp.outputs().hot(ids[0])->colorDescription.identity;
        QVERIFY(set("display.sdrBrightnessNits", 180));
        QCOMPARE(f.s.comp.outputs().hot(ids[0])->colorDescription.identity, description);
        QCOMPARE(nitsOf(ids[0]), 250.0);
        QCOMPARE(nitsOf(ids[1]), 180.0);
        // An entry that goes away takes its value along.
        QVERIFY(set("outputs", QJsonArray()));
        QCOMPARE(nitsOf(ids[0]), 180.0);
        QVERIFY(f.s.comp.outputs().hot(ids[0])->nightLightEnabled);
        QVERIFY(
            set("outputs",
                QJsonArray{QJsonObject{{QStringLiteral("name"), nameOf(ids[1])}, {QStringLiteral("enabled"), false}}}));
        QVERIFY(!f.s.comp.outputs().hot(ids[1])->enabled);
        QVERIFY(set("outputs", QJsonArray()));
        QVERIFY(f.s.comp.outputs().hot(ids[1])->enabled);

        // A temporary entry ends at the reload with all that it set.
        QVERIFY(!f.call(QStringLiteral("config"), QStringLiteral("set"),
                        {QStringLiteral("outputs"),
                         QJsonArray{QJsonObject{{QStringLiteral("name"), nameOf(ids[1])},
                                                {QStringLiteral("vrr"), QStringLiteral("on")},
                                                {QStringLiteral("mirrorOf"), nameOf(ids[0])}}},
                         false})
                     .isError());
        QVERIFY(f.s.comp.outputs().hot(ids[1])->vrrOverride);
        QCOMPARE(f.s.comp.outputs().hot(ids[1])->mirrorOf, ids[0]);
        QVERIFY(!f.call(QStringLiteral("config"), QStringLiteral("reload")).isError());
        QVERIFY(!f.s.comp.outputs().hot(ids[1])->vrrOverride);
        QVERIFY(!f.s.comp.outputs().hot(ids[1])->mirrorOf.isValid());

        // The rule for new outputs places the output again after its entry.
        const auto mirrorsFirst = [&] {
            return f.s.comp.outputs().hot(ids[1])->mirrorOf == ids[0];
        };
        QVERIFY(f.s.comp.setOutputPrimary(ids[0]));
        QVERIFY(set("display.newOutputFallback.placement", QStringLiteral("mirror-primary")));
        QVERIFY(!f.call(QStringLiteral("config"), QStringLiteral("reload")).isError());
        QVERIFY(mirrorsFirst());
        QVERIFY(set("outputs", QJsonArray{QJsonObject{{QStringLiteral("name"), nameOf(ids[1])}}}));
        QVERIFY(!mirrorsFirst());
        QVERIFY(set("outputs", QJsonArray()));
        QVERIFY(mirrorsFirst());

        // Num Lock waits for the next start, also when the keymap changes later.
        f.s.comp.endKeyboardStartup();
        const std::uint32_t locked = f.s.comp.input().keymap().wireState().locked;
        QVERIFY(set("input.numlockOnStartup", true));
        QVERIFY(set("input.xkbLayout", QStringLiteral("de")));
        QCOMPARE(f.s.comp.input().keymap().wireState().locked, locked);
    }

    void aRefusedChangeLeavesTheFileAndTheValue()
    {
        Fixture f;
        QVERIFY(f.init());
        const QString config = QStringLiteral("config");
        const auto codeOf = [&](const char* path, const QJsonValue& value) {
            return f.call(config, QStringLiteral("set"), {QString::fromLatin1(path), value, true}).errorCode;
        };
        const auto stays = [&](const QByteArray& file) {
            QFile now(f.configPath());
            return now.open(QIODevice::ReadOnly) && now.readAll() == file && f.s.comp.vrrMode() == VrrMode::Off
                && settingOf(f, "display.vrr").value(QStringLiteral("value")) == QJsonValue(QStringLiteral("off"));
        };
        const QByteArray radii = R"({"decorations": {"cornerRadii": [1, 2, 3, 4]}})";
        QVERIFY(f.writeConfig(radii));
        QVERIFY(!f.call(config, QStringLiteral("reload")).isError());
        QCOMPARE(codeOf("decorations.cornerRadius", 5), QStringLiteral("INVALID_ARG"));
        QCOMPARE(codeOf("display.vrr", QStringLiteral("never")), QStringLiteral("INVALID_ARG"));
        QVERIFY(stays(radii));
        const QString idle =
            f.call(config, QStringLiteral("set"), {QStringLiteral("idle.lockTimeoutSec"), 5, true}).errorMessage;
        QVERIFY2(idle.contains(QStringLiteral("session.idleLockTimeoutSec")), qPrintable(idle));
        const QString section = f.call(config, QStringLiteral("get"), {QStringLiteral("cursor.none")}).errorMessage;
        QVERIFY2(section.contains(QStringLiteral("cursor.size")), qPrintable(section));

        for (const QByteArray& faulty : {QByteArray("{ not json"), QByteArray(), QByteArray(R"({"display": 5})")}) {
            QVERIFY(f.writeConfig(faulty));
            QCOMPARE(codeOf("display.vrr", QStringLiteral("on")), QStringLiteral("INVALID_CONFIG"));
            QVERIFY2(stays(faulty), faulty.constData());
        }

        QVERIFY(f.writeConfig("{}"));
        QFile lock(f.configPath() + QStringLiteral(".lock"));
        QVERIFY(lock.open(QIODevice::ReadWrite));
        QCOMPARE(::flock(lock.handle(), LOCK_EX | LOCK_NB), 0);
        QElapsedTimer timer;
        timer.start();
        const auto busy =
            f.call(config, QStringLiteral("set"), {QStringLiteral("display.vrr"), QStringLiteral("on"), true});
        QVERIFY2(timer.elapsed() < 2000, qPrintable(QString::number(timer.elapsed())));
        QCOMPARE(busy.errorCode, QStringLiteral("WRITE_FAILED"));
        QVERIFY2(busy.errorMessage.contains(QStringLiteral("Another program")), qPrintable(busy.errorMessage));
        QVERIFY(stays("{}"));
        QVERIFY(lock.remove());

        if (::geteuid() == 0) {
            return; // Root can write to a folder that is read-only.
        }
        QVERIFY(QFile::setPermissions(f.dir.path(), QFile::ReadOwner | QFile::ExeOwner));
        const QString code = codeOf("display.vrr", QStringLiteral("on"));
        QVERIFY(QFile::setPermissions(f.dir.path(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QCOMPARE(code, QStringLiteral("WRITE_FAILED"));
        QVERIFY(stays("{}"));
    }

    void aSettingWithAnOldNameMovesToTheNewOne()
    {
        Fixture f;
        QVERIFY(f.init());
        QVERIFY(f.writeConfig(R"({"gestures": {"topLeft": "overview", "topRight": "lock"}})"));
        QVERIFY(!f.call(QStringLiteral("config"), QStringLiteral("reload")).isError());
        const QString topLeft = QStringLiteral("gestures.hotCorners.topLeft");
        QCOMPARE(settingOf(f, "gestures.hotCorners.topLeft"),
                 settingWith(QStringLiteral("overview"), QStringLiteral("none"), true));
        QVERIFY(!f.call(QStringLiteral("config"), QStringLiteral("set"), {topLeft, QStringLiteral("close"), true})
                     .isError());
        QCOMPARE(f.s.comp.input().gestureConfig().topLeft, HotCornerAction::Close);
        QCOMPARE(f.s.comp.input().gestureConfig().topRight, HotCornerAction::Lock);
        QVERIFY(!f.call(QStringLiteral("config"), QStringLiteral("unset"), {topLeft, true}).isError());
        QCOMPARE(f.s.comp.input().gestureConfig().topLeft, HotCornerAction::None);
        QCOMPARE(readFile(f.configPath()),
                 QJsonDocument::fromJson(R"({"gestures": {"hotCorners": {"topRight": "lock"}}})").object());
    }

    void aReloadOfABadFileGivesTheDiagnostics()
    {
        Fixture f;
        QVERIFY(f.init());
        QVERIFY(f.writeConfig("{ not json"));
        const auto reply = f.call(QStringLiteral("config"), QStringLiteral("reload"));
        QCOMPARE(reply.errorCode, QStringLiteral("INVALID_CONFIG"));
        QVERIFY(!reply.errorMessage.isEmpty());
        QCOMPARE(reply.errorDetail.value(QStringLiteral("configPath")).toString(), f.configPath());
        QCOMPARE(reply.errorDetail.value(QStringLiteral("usingDefaults")).toBool(true), false);
    }

    void noTitleGoesOutWhileLocked_data()
    {
        QTest::addColumn<bool>("confirmsLock");
        QTest::newRow("a lock that the outputs show") << true;
        // SessionManager::lockedChanged() does not come for this one.
        QTest::newRow("a lock that ends before the outputs show it") << false;
    }

    void noTitleGoesOutWhileLocked()
    {
        QFETCH(const bool, confirmsLock);
        const QStringList privateFields{QStringLiteral("title"), QStringLiteral("windowTag"),
                                        QStringLiteral("windowDescription")};
        const auto hasPrivateField = [&privateFields](const QJsonValue& window) {
            return std::ranges::any_of(privateFields, [&window](const QString& field) {
                return window.toObject().contains(field);
            });
        };
        const QString windows = QStringLiteral("windows");
        const QString changed = QStringLiteral("windowMetadataChanged");
        Fixture f;
        QVERIFY(f.init(confirmsLock));
        f.s.oldWindow->setTitle("Letter to my doctor");
        f.s.pump();
        QVERIFY(f.subscribe(windows, changed));
        QVERIFY(f.subscribe(windows, QStringLiteral("windowOpened")));
        const auto snapshotWindows = [&f]() {
            return f.call(QStringLiteral("workspaces"), QStringLiteral("liveSnapshot"))
                .result.toObject()
                .value(QStringLiteral("windows"))
                .toArray();
        };
        QCOMPARE(snapshotWindows().first().toObject().value(QStringLiteral("title")).toString(),
                 QStringLiteral("Letter to my doctor"));

        LockScreen lock;
        QVERIFY(lock.lock(f.s.comp));
        QCOMPARE(lock.confirmed, confirmsLock);
        f.events.clear();
        // A change of a window, and a new window.
        f.s.oldWindow->setTitle("Second letter");
        QVERIFY(f.s.openNew());
        QTRY_VERIFY(f.events.size() >= 2);
        for (const auto& event : std::as_const(f.events)) {
            QVERIFY2(!hasPrivateField(event.args.first()), qPrintable(event.name));
        }
        const QJsonArray snapshot = snapshotWindows();
        const QJsonArray list = f.call(windows, QStringLiteral("list")).result.toArray();
        QCOMPARE(snapshot.size(), 2);
        QCOMPARE(list.size(), 2);
        const QJsonArray dump = f.call(QStringLiteral("test"), QStringLiteral("dump"))
                                    .result.toObject()
                                    .value(QStringLiteral("views"))
                                    .toArray();
        QCOMPARE(dump.size(), 2);
        for (const QJsonArray& all :
             {snapshot, list, dump, QJsonArray{f.call(windows, QStringLiteral("get"), {f.stableId()}).result}}) {
            for (const QJsonValue& window : all) {
                QVERIFY(!hasPrivateField(window));
                QVERIFY(!window.toObject().value(QStringLiteral("appId")).toString().isEmpty());
            }
        }

        f.events.clear();
        if (confirmsLock) {
            lock.unlock(f.s.comp);
        } else {
            lock.giveUp(f.s.comp);
        }
        QVERIFY(!f.s.comp.isSessionLocked());
        const auto titled = [&f]() {
            QSet<QString> ids;
            for (const auto& event : std::as_const(f.events)) {
                const QJsonObject window = event.args.first().toObject();
                if (event.name == QLatin1String("windows.windowMetadataChanged")
                    && window.contains(QStringLiteral("title"))) {
                    ids.insert(window.value(QStringLiteral("stableId")).toString());
                }
            }
            return ids.size();
        };
        QTRY_COMPARE(titled(), 2);
        QCOMPARE(snapshotWindows().first().toObject().value(QStringLiteral("title")).toString(),
                 QStringLiteral("Second letter"));
    }

    void thePlacementTargetsAreOnBothSockets()
    {
        Fixture f;
        QVERIFY(f.init());
        const QStringList shared{QStringLiteral("assignments"), QStringLiteral("desktops"), QStringLiteral("layouts"),
                                 QStringLiteral("modes"),       QStringLiteral("overlay"),  QStringLiteral("placement"),
                                 QStringLiteral("rules"),       QStringLiteral("screens"),  QStringLiteral("settings"),
                                 QStringLiteral("strip")};
        // The socket for each client has no target that is only for this compositor.
        QStringList onRole = f.placementRouter.listTargets();
        onRole.sort();
        QCOMPARE(onRole, shared);
        QStringList both = shared + f.targets.keys();
        both.sort();
        QStringList onOwn = f.router.listTargets();
        onOwn.sort();
        QCOMPARE(onOwn, both);

        const QString placement = QStringLiteral("placement");
        for (PhosphorIpc::IpcClient* const client : {&f.client, &f.placementClient}) {
            const QJsonObject status = Fixture::callOn(*client, placement, QStringLiteral("status")).result.toObject();
            QVERIFY(status.value(QStringLiteral("running")).toBool());
            QVERIFY(status.value(QStringLiteral("inProcess")).toBool());
            QVERIFY(!status.value(QStringLiteral("locked")).toBool(true));
            const QJsonObject host = status.value(QStringLiteral("host")).toObject();
            QCOMPARE(host.value(QStringLiteral("name")).toString(), QStringLiteral("phosphor"));
            QCOMPARE(host.value(QStringLiteral("version")).toString(), QStringLiteral(PHOSPHOR_VERSION_STRING));
            QCOMPARE(Fixture::callOn(*client, placement, QStringLiteral("windows")).result.toArray().size(), 1);
        }

        // A change through one socket tells the clients of both.
        const QString changed = QStringLiteral("changed");
        QVERIFY(f.subscribe(QStringLiteral("assignments"), changed));
        QVERIFY(Fixture::subscribeOn(f.placementClient, QStringLiteral("assignments"), changed));
        const QJsonObject change{{QStringLiteral("screen"), QStringLiteral("OUT-1")},
                                 {QStringLiteral("mode"), QStringLiteral("tiling")}};
        const auto applied = Fixture::callOn(f.placementClient, QStringLiteral("assignments"), QStringLiteral("apply"),
                                             QJsonArray{QJsonValue(QJsonArray{change})});
        QVERIFY2(!applied.isError(), qPrintable(applied.errorMessage));
        QTRY_VERIFY(!f.events.isEmpty() && !f.placementEvents.isEmpty());
        QCOMPARE(f.events.first().name, QStringLiteral("assignments.changed"));
        QCOMPARE(f.placementEvents.first().name, QStringLiteral("assignments.changed"));
        QCOMPARE(f.call(QStringLiteral("assignments"), QStringLiteral("resolve"), {QStringLiteral("OUT-1")})
                     .result.toObject()
                     .value(QStringLiteral("mode"))
                     .toString(),
                 QStringLiteral("tiling"));
    }

    void aWindowWaitsForItsOutputThatIsOff_data()
    {
        QTest::addColumn<QString>("mode");
        QTest::addColumn<QString>("state");
        QTest::addColumn<bool>("isSent");
        for (const bool isSent : {false, true}) {
            const char* const end = isSent ? "sent to the other output" : "on again";
            QTest::addRow("no zone, %s", end) << QStringLiteral("snapping") << QStringLiteral("free") << isSent;
            QTest::addRow("zone, %s", end) << QStringLiteral("snapping") << QStringLiteral("snapped") << isSent;
            QTest::addRow("tiling, %s", end) << QStringLiteral("tiling") << QStringLiteral("tiled") << isSent;
            QTest::addRow("scrolling, %s", end) << QStringLiteral("scrolling") << QStringLiteral("tiled") << isSent;
        }
    }

    /// The answer and the events name the output that is off. They tell the place as soon as the window has one again.
    void aWindowWaitsForItsOutputThatIsOff()
    {
        QFETCH(const QString, mode);
        QFETCH(const QString, state);
        QFETCH(const bool, isSent);
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        Compositor& comp = f.s.comp;
        f.placement->runtime()->settings()->setAutotileEnabled(true);
        f.placement->runtime()->settings()->setScrollingEnabled(true);
        const QString placement = QStringLiteral("placement");
        const QString off = QStringLiteral("OUT-2");
        const QString stateKey = QStringLiteral("state");
        const QString screenKey = QStringLiteral("screen");
        for (const QString& screen : {QStringLiteral("OUT-1"), off}) {
            const QJsonObject change{{screenKey, screen}, {QStringLiteral("mode"), mode}};
            const auto applied = f.call(QStringLiteral("assignments"), QStringLiteral("apply"),
                                        QJsonArray{QJsonValue(QJsonArray{change})});
            QVERIFY2(!applied.isError(), qPrintable(applied.errorMessage));
        }
        if (mode == QLatin1String("snapping")) {
            auto* const layouts = f.placement->runtime()->layoutService();
            const QString layout = layouts->createLayout(QStringLiteral("Two"), QStringLiteral("columns"));
            layouts->setAssignmentEntry(off, 1, QString(), 0, layout, QString());
            layouts->applyAssignmentChanges();
        }
        const OutputId first = comp.outputByName("OUT-1");
        const OutputId second = comp.outputByName("OUT-2");
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        QVERIFY(comp.moveViewToOutput(f.s.oldView, second));
        const auto window = [&] {
            f.s.pump();
            const QJsonArray all = f.call(placement, QStringLiteral("windows")).result.toArray();
            return all.size() == 1 ? all.first().toObject() : QJsonObject();
        };
        QTRY_COMPARE(window().value(screenKey).toString(), off);
        if (state == QLatin1String("snapped")) {
            const auto moved =
                f.call(placement, QStringLiteral("moveToZone"), {window().value(QStringLiteral("windowId")), 1, off});
            QVERIFY2(!moved.isError(), qPrintable(moved.errorMessage));
        }
        QTRY_COMPARE(window().value(stateKey).toString(), state);
        const QJsonValue zones = window().value(QStringLiteral("zones"));
        QVERIFY(f.subscribe(placement, QStringLiteral("windowsChanged")));
        // What a client knows that reads only the events.
        const auto told = [&] {
            f.s.pump();
            QJsonObject last;
            for (const auto& event : std::as_const(f.events)) {
                const QJsonArray changed = event.args.first().toObject().value(QStringLiteral("changed")).toArray();
                for (const QJsonValue& entry : changed) {
                    last = entry.toObject();
                }
            }
            return last;
        };

        QVERIFY(comp.setOutputEnabled(second, false));
        QTRY_COMPARE(told().value(stateKey).toString(), QStringLiteral("waiting"));
        QCOMPARE(told().value(screenKey).toString(), off);
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        QCOMPARE(window().value(stateKey).toString(), QStringLiteral("waiting"));
        QCOMPARE(window().value(screenKey).toString(), off);
        QCOMPARE(window().value(QStringLiteral("zones")).toArray(), QJsonArray());
        QCOMPARE(comp.views().hot(f.s.oldView)->output, second);

        QVERIFY(isSent ? comp.moveViewToOutput(f.s.oldView, first) : comp.setOutputEnabled(second, true));
        const QString screenAfter = isSent ? QStringLiteral("OUT-1") : off;
        QTRY_COMPARE(told().value(screenKey).toString(), screenAfter);
        const QString stateAfter = isSent && state == QLatin1String("snapped") ? QStringLiteral("free") : state;
        QTRY_COMPARE(told().value(stateKey).toString(), stateAfter);
        QCOMPARE(window().value(screenKey).toString(), screenAfter);
        QCOMPARE(window().value(stateKey).toString(), stateAfter);
        if (!isSent) {
            QCOMPARE(window().value(QStringLiteral("zones")), zones);
        }
    }

    /// The engine knows a group by its first tab, and a hidden tab does not follow the group to another output.
    void aTabGroupWaitsWithItsShownTab()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        Compositor& comp = f.s.comp;
        const OutputId first = comp.outputByName("OUT-1");
        const OutputId second = comp.outputByName("OUT-2");
        f.s.newWindow = std::make_unique<Window>(f.s.newClient, "new");
        f.s.newView = f.s.map(f.s.newClient, *f.s.newWindow);
        QVERIFY(f.s.newView.isValid());
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        const TabGroupId group = comp.createTabGroup(f.s.oldView);
        QVERIFY(comp.addViewToTabGroup(group, f.s.newView));
        QVERIFY(comp.activateTabInGroup(group, f.s.newView));
        const auto states = [&] {
            f.s.pump();
            QStringList all;
            const QJsonArray windows = f.call(QStringLiteral("placement"), QStringLiteral("windows")).result.toArray();
            for (const QJsonValue& window : windows) {
                all.append(window[QLatin1StringView("state")].toString() + QLatin1Char(' ')
                           + window[QLatin1StringView("screen")].toString());
            }
            return all;
        };
        const QStringList waits{QStringLiteral("waiting OUT-2")};
        QVERIFY(comp.moveViewToOutput(f.s.newView, second));
        f.s.pump();
        QVERIFY(comp.setOutputEnabled(second, false));
        QTRY_COMPARE(states(), waits);
        QVERIFY(comp.moveViewToOutput(f.s.newView, first));
        QTRY_VERIFY(states().size() == 1 && states().first().endsWith(QLatin1String(" OUT-1")));
        QVERIFY(!states().first().startsWith(QLatin1String("waiting")));
    }

    /// The other output covers the window already, so the window does not move when its own output goes away.
    void aWindowLeavesAnUnpluggedOutputThatWasOff()
    {
        Fixture f;
        QVERIFY(f.init(/*confirmsLock=*/true, /*outputs=*/2));
        Compositor& comp = f.s.comp;
        const OutputId first = comp.outputByName("OUT-1");
        const OutputId second = comp.outputByName("OUT-2");
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        QVERIFY(comp.moveViewToOutput(f.s.oldView, second));
        QVERIFY(f.subscribe(QStringLiteral("placement"), QStringLiteral("windowsChanged")));
        const auto told = [&] {
            f.s.pump();
            QString last;
            for (const auto& event : std::as_const(f.events)) {
                const QJsonArray changed = event.args.first().toObject().value(QStringLiteral("changed")).toArray();
                for (const QJsonValue& window : changed) {
                    last = window[QLatin1StringView("state")].toString() + QLatin1Char(' ')
                        + window[QLatin1StringView("screen")].toString();
                }
            }
            return last;
        };
        QVERIFY(comp.setOutputEnabled(second, false));
        QTRY_COMPARE(told(), QStringLiteral("waiting OUT-2"));
        // The primary output stays, so nothing of it changes when the other one goes.
        QVERIFY(comp.setOutputPosition(first, 1280, 0));
        f.s.pump();
        QTRY_VERIFY(!f.placement->screenChangeHandler()->isScreenChangeInProgress());
        QTest::qWait(50);
        const RectI frame = comp.viewFrameGeometry(f.s.oldView);
        QVERIFY(comp.removeOutput(second));
        QTRY_COMPARE(told(), QStringLiteral("free OUT-1"));
        QCOMPARE(comp.viewFrameGeometry(f.s.oldView), frame);
    }

    /// The compositor is in the same process, so its answers do not wait for another program.
    void theCompositorAnswersThePlacementTargets()
    {
        Fixture f;
        QVERIFY(f.init());
        Compositor& comp = f.s.comp;
        f.s.oldWindow->setTitle("First title");
        f.s.pump();
        const QJsonArray windows =
            f.call(QStringLiteral("settings"), QStringLiteral("runningWindows")).result.toArray();
        QCOMPARE(windows.size(), 1);
        QCOMPARE(windows.first().toObject().value(QStringLiteral("title")).toString(), QStringLiteral("First title"));
        QCOMPARE(windows.first().toObject().value(QStringLiteral("appId")).toString(),
                 QString::fromStdString(comp.views().cold(f.s.oldView)->appId));

        // A window on another workspace, and one that is minimized
        const WorkspaceId first = comp.activeWorkspace();
        QVERIFY(!f.call(QStringLiteral("workspaces"), QStringLiteral("create"), {QStringLiteral("more")}).isError());
        QVERIFY(!f.call(QStringLiteral("workspaces"), QStringLiteral("activate"), {QStringLiteral("2")}).isError());
        QVERIFY(comp.activeWorkspace() != first);
        const QString id = f.call(QStringLiteral("placement"), QStringLiteral("windows"))
                               .result.toArray()
                               .first()
                               .toObject()
                               .value(QStringLiteral("windowId"))
                               .toString();
        QVERIFY(!id.isEmpty());
        QVERIFY(!f.call(QStringLiteral("placement"), QStringLiteral("activate"), {id}).isError());
        QTRY_COMPARE(comp.activeView(), f.s.oldView);
        QCOMPARE(comp.activeWorkspace(), first);
        QVERIFY(comp.setViewMinimized(f.s.oldView, true));
        QVERIFY(!f.call(QStringLiteral("placement"), QStringLiteral("activate"), {id}).isError());
        QTRY_VERIFY(!comp.views().hot(f.s.oldView)->minimized);
        QCOMPARE(comp.activeView(), f.s.oldView);

        // The top window comes first. A minimized window and one of another workspace are in the list.
        QVERIFY(f.s.openNew());
        f.s.newWindow->setTitle("Second title");
        f.s.pump();
        const auto runningTitles = [&f]() {
            QStringList all;
            const QJsonArray rows =
                f.call(QStringLiteral("settings"), QStringLiteral("runningWindows")).result.toArray();
            for (const QJsonValue& row : rows) {
                all.append(row.toObject().value(QStringLiteral("title")).toString());
            }
            return all;
        };
        const QStringList both{QStringLiteral("Second title"), QStringLiteral("First title")};
        QCOMPARE(runningTitles(), both);
        QVERIFY(comp.setViewMinimized(f.s.oldView, true));
        QCOMPARE(runningTitles().size(), 2);
        QVERIFY(!f.call(QStringLiteral("workspaces"), QStringLiteral("activate"), {QStringLiteral("2")}).isError());
        QCOMPARE(runningTitles().size(), 2);
        // Two windows of one application have one row, the row of the top window.
        Window third(f.s.newClient, "new");
        third.setTitle("Third title");
        QVERIFY(f.s.map(f.s.newClient, third).isValid());
        QVERIFY(runningTitles().contains(QStringLiteral("Third title")));
        QCOMPARE(runningTitles().size(), 2);
    }

    /// "Off" of a workspace and of one part of a split output is the mode "off" of the placement engine too.
    void offIsAModeOfTheAssignmentStates()
    {
        Fixture f;
        QVERIFY(f.init());
        const QString assignments = QStringLiteral("assignments");
        const QString off(PhosphorPlacementIpc::Mode::Off);
        QVERIFY(f.subscribe(assignments, QStringLiteral("changed")));
        const auto modes = [&]() {
            QMap<QString, QString> all;
            for (const QJsonValue& row : f.call(assignments, QStringLiteral("states")).result.toArray()) {
                const QJsonObject state = row.toObject();
                all.insert(state.value(QStringLiteral("screen")).toString(),
                           state.value(QStringLiteral("mode")).toString());
            }
            return all;
        };
        const auto setMode = [&](const QString& mode) {
            return f.call(QStringLiteral("workspaces"), QStringLiteral("setLayoutMode"), {QStringLiteral("1"), mode});
        };
        const QMap<QString, QString> before = modes();
        QCOMPARE(before.size(), 1);
        QVERIFY(before.first() != off);
        const QString output = before.firstKey();

        f.events.clear();
        QVERIFY(!setMode(off).isError());
        QTRY_COMPARE(modes().value(output), off);
        QTRY_VERIFY(std::ranges::contains(f.events, QStringLiteral("assignments.changed"), &Fixture::Event::name));
        QVERIFY(!setMode(QStringLiteral("default")).isError());
        QTRY_COMPARE(modes(), before);

        const QStringList parts{PhosphorIdentity::VirtualScreenId::make(output, 0),
                                PhosphorIdentity::VirtualScreenId::make(output, 1)};
        PhosphorScreens::VirtualScreenConfig split{output, {}};
        for (int i = 0; i < 2; ++i) {
            split.screens.append({parts.at(i), output, QString::number(i), QRectF(i / 2.0, 0, 0.5, 1), i});
        }
        QVERIFY(f.placement->runtime()->settings()->setVirtualScreenConfig(output, split));
        QTRY_COMPARE(modes().keys(), parts);
        QVERIFY(f.placement->chooseLayoutModeOn(f.s.comp.activeWorkspace(), f.s.comp.primaryOutput(), parts.at(1),
                                                WorkspaceLayoutMode::Off));
        QTRY_COMPARE(modes().value(parts.at(1)), off);
        QVERIFY(modes().value(parts.at(0)) != off);
    }

    /// Another program holds the lock of a file for longer than the limit. The compositor does not stand still, and the
    /// change reaches the file by itself when the lock is free.
    void aFileInUseGetsTheChangeLater_data()
    {
        QTest::addColumn<QString>("kind");
        QTest::newRow("rules") << QStringLiteral("rules");
        QTest::newRow("layout") << QStringLiteral("layout");
        QTest::newRow("settings") << QStringLiteral("settings");
    }
    void aFileInUseGetsTheChangeLater()
    {
        QFETCH(const QString, kind);
        namespace Runtime = PhosphorEngineRuntime;
        Fixture f;
        QVERIFY(f.init());
        Runtime::EngineRuntime* const runtime = f.placement->runtime();
        PhosphorZones::LayoutRegistry* const registry = runtime->layoutManager();
        PhosphorZones::Layout* const layout = registry->addSavedLayout(
            std::unique_ptr<PhosphorZones::Layout>(PhosphorZones::Layout::createColumnsLayout(2)));
        QVERIFY(layout && QFile::exists(layout->sourcePath()));

        const QString path = kind == QLatin1String("rules") ? Runtime::ConfigDefaults::rulesFilePath()
            : kind == QLatin1String("layout")               ? layout->sourcePath()
                                                            : Runtime::ConfigDefaults::configFilePath();
        const auto text = [&path] {
            QFile file(path);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        };
        QFile lock(path + QStringLiteral(".lock"));
        QVERIFY(lock.open(QIODevice::ReadWrite));
        QCOMPARE(::flock(lock.handle(), LOCK_EX | LOCK_NB), 0);

        QElapsedTimer timer;
        timer.start();
        QByteArray expected = "written later";
        if (kind == QLatin1String("rules")) {
            PhosphorRules::Rule rule;
            rule.id = QUuid::createUuid();
            rule.name = QString::fromUtf8(expected);
            rule.match = PhosphorRules::MatchExpression::makeLeaf(
                PhosphorRules::Field::AppId, PhosphorRules::Operator::Equals, QStringLiteral("old"));
            rule.actions = {PhosphorRules::RuleAction{QString(PhosphorEngineRules::ActionType::SetOpacity),
                                                      QJsonObject{{PhosphorEngineRules::ActionParam::Value, 0.5}}}};
            QVERIFY(!runtime->ruleService()->addRule(
                QString::fromUtf8(QJsonDocument(rule.toJson()).toJson(QJsonDocument::Compact))));
        } else if (kind == QLatin1String("layout")) {
            layout->setName(QString::fromUtf8(expected));
        } else {
            runtime->settings()->setScreenLocked(QStringLiteral("written later"), true);
            (void)runtime->settings()->save();
        }
        const qint64 standstill = timer.elapsed();
        QVERIFY2(standstill < 1000, qPrintable(QString::number(standstill)));
        QVERIFY(!text().contains(expected));
        QVERIFY(lock.remove());
        lock.close();
        QTRY_VERIFY(text().contains(expected));
    }

    /// The sockets refuse these requests in a locked session. The compositor itself also gives no titles and shows no
    /// window behind the lock screen, for a request that came before the lock.
    void theLockHoldsForRequestsFromTheEngine()
    {
        Fixture f;
        QVERIFY(f.init());
        Compositor& comp = f.s.comp;
        f.s.oldWindow->setTitle("Letter to my doctor");
        QVERIFY(f.s.openNew());
        f.s.pump();
        auto* const service = f.placement->runtime()->settingsService();
        QSignalSpy available(service, &PhosphorEngineRuntime::SettingsService::runningWindowsAvailable);
        const auto running = [&]() {
            available.clear();
            service->requestRunningWindows();
            return available.isEmpty() ? QStringLiteral("no answer") : available.first().first().toString();
        };
        QVERIFY(running().contains(QStringLiteral("Letter to my doctor")));

        QVERIFY(comp.setViewMinimized(f.s.oldView, true));
        const QString id = f.placement->canonicalIdForView(f.s.oldView);
        QVERIFY(!id.isEmpty());
        LockScreen lock;
        QVERIFY(lock.lock(comp));
        QCOMPARE(running(), QStringLiteral("[]"));
        auto* const tracker = f.placement->runtime()->windowTracker();
        tracker->activateWindow(id);
        QVERIFY(comp.views().hot(f.s.oldView)->minimized);

        lock.unlock(comp);
        QVERIFY(running().contains(QStringLiteral("Letter to my doctor")));
        tracker->activateWindow(id);
        QVERIFY(!comp.views().hot(f.s.oldView)->minimized);
        QCOMPARE(comp.activeView(), f.s.oldView);
    }

    void thePlacementTargetsFollowTheLock_data()
    {
        noTitleGoesOutWhileLocked_data();
    }

    void thePlacementTargetsFollowTheLock()
    {
        QFETCH(const bool, confirmsLock);
        const QString placement = QStringLiteral("placement");
        const QString title = QStringLiteral("title");
        Fixture f;
        QVERIFY(f.init(confirmsLock));
        f.s.oldWindow->setTitle("Letter to my doctor");
        f.s.pump();
        for (const char* const event : {"statusChanged", "windowsChanged"}) {
            QVERIFY(f.subscribe(placement, QString::fromLatin1(event)));
            QVERIFY(Fixture::subscribeOn(f.placementClient, placement, QString::fromLatin1(event)));
        }
        const auto titles = [&](PhosphorIpc::IpcClient& client) {
            QStringList all;
            const QJsonArray windows = Fixture::callOn(client, placement, QStringLiteral("windows")).result.toArray();
            for (const QJsonValue& window : windows) {
                all.append(window.toObject().value(title).toString());
            }
            return all;
        };
        const auto titlesOfEvents = [&](const QList<Fixture::Event>& events) {
            QStringList all;
            for (const auto& event : events) {
                if (event.name == QLatin1String("placement.windowsChanged")) {
                    for (const QJsonValue& window :
                         event.args.first().toObject().value(QStringLiteral("changed")).toArray()) {
                        all.append(window.toObject().value(title).toString());
                    }
                }
            }
            return all;
        };
        const auto lastLockState = [](const QList<Fixture::Event>& events) -> std::optional<bool> {
            std::optional<bool> locked;
            for (const auto& event : events) {
                if (event.name == QLatin1String("placement.statusChanged")) {
                    locked = event.args.first().toObject().value(QStringLiteral("locked")).toBool();
                }
            }
            return locked;
        };
        for (PhosphorIpc::IpcClient* const client : {&f.client, &f.placementClient}) {
            QCOMPARE(titles(*client), QStringList{QStringLiteral("Letter to my doctor")});
        }

        QTest::qWait(100);
        f.events.clear();
        f.placementEvents.clear();
        // The title changes right before the lock, and its event comes after it.
        f.s.oldWindow->setTitle("Second letter");
        f.s.pump();
        LockScreen lock;
        QVERIFY(lock.lock(f.s.comp));
        QCOMPARE(lock.confirmed, confirmsLock);
        QVERIFY(f.s.openNew());
        QTRY_VERIFY(!titlesOfEvents(f.events).isEmpty() && !titlesOfEvents(f.placementEvents).isEmpty());
        QTRY_VERIFY(lastLockState(f.events) == true && lastLockState(f.placementEvents) == true);
        for (const auto* const events : {&f.events, &f.placementEvents}) {
            for (const QString& sent : titlesOfEvents(*events)) {
                QCOMPARE(sent, QString());
            }
        }
        for (PhosphorIpc::IpcClient* const client : {&f.client, &f.placementClient}) {
            QCOMPARE(titles(*client), (QStringList{QString(), QString()}));
            QVERIFY(!Fixture::callOn(*client, placement, QStringLiteral("status")).isError());
            QCOMPARE(Fixture::callOn(*client, QStringLiteral("rules"), QStringLiteral("list")).errorCode,
                     QStringLiteral("SESSION_LOCKED"));
            QCOMPARE(Fixture::callOn(*client, QStringLiteral("assignments"), QStringLiteral("apply"),
                                     QJsonArray{QJsonValue(QJsonArray{})})
                         .errorCode,
                     QStringLiteral("SESSION_LOCKED"));
        }

        f.events.clear();
        f.placementEvents.clear();
        if (confirmsLock) {
            lock.unlock(f.s.comp);
        } else {
            lock.giveUp(f.s.comp);
        }
        QVERIFY(!f.s.comp.isSessionLocked());
        QTRY_VERIFY(lastLockState(f.events) == false && lastLockState(f.placementEvents) == false);
        QTRY_VERIFY(titlesOfEvents(f.events).contains(QStringLiteral("Second letter")));
        QTRY_VERIFY(titlesOfEvents(f.placementEvents).contains(QStringLiteral("Second letter")));
        QVERIFY(!f.call(QStringLiteral("rules"), QStringLiteral("list")).isError());
    }

    /// An engine that starts behind the lock screen knows of the lock.
    void anEngineThatStartsWhileLockedIsLocked()
    {
        Fixture f;
        QVERIFY(f.init());
        LockScreen lock;
        QVERIFY(lock.lock(f.s.comp));
        f.placement->stop();
        QVERIFY(!f.placement->ipcHost());
        QVERIFY(!f.router.listTargets().contains(QStringLiteral("placement")));
        QVERIFY(f.placement->start());
        QVERIFY(f.placement->ipcHost()->isSessionLocked());
        lock.unlock(f.s.comp);
        QVERIFY(!f.placement->ipcHost()->isSessionLocked());
    }

    /// Dynamic placement mode plugins drive placement.status, modes.*, and workspaces.setLayoutMode.
    void dynamicPlacementModesAndWorkspacesSetLayoutMode()
    {
        // Verify plugin directory resolution order: installed relative, build-tree parent/sibling, fallback.
        {
            QTemporaryDir tempDir;
            QVERIFY(tempDir.isValid());
            const QString appBin = tempDir.filePath(QStringLiteral("prefix/bin"));
            QVERIFY(QDir().mkpath(appBin));
            const QString fallbackDir = QStringLiteral("/fallback/placement-engine");
            const QString relInstalled = QStringLiteral("../lib64/phosphor-works/phosphor/plugins/placement-engine");
            QCOMPARE(resolvePlacementPluginDir(appBin, relInstalled, fallbackDir), fallbackDir);

            const QString buildSibling = QDir(appBin).filePath(QStringLiteral("plugins/placement-engine"));
            QVERIFY(QDir().mkpath(buildSibling));
            QCOMPARE(resolvePlacementPluginDir(appBin, relInstalled, fallbackDir), QDir::cleanPath(buildSibling));

            const QString buildParent = QDir(appBin).filePath(QStringLiteral("../plugins/placement-engine"));
            QVERIFY(QDir().mkpath(buildParent));
            QCOMPARE(resolvePlacementPluginDir(appBin, relInstalled, fallbackDir), QDir::cleanPath(buildParent));

            const QString installed = QDir(appBin).filePath(relInstalled);
            QVERIFY(QDir().mkpath(installed));
            QCOMPARE(resolvePlacementPluginDir(appBin, relInstalled, fallbackDir), QDir::cleanPath(installed));
        }

        // Full plugin discovery via default build-tree appPrivatePluginDir.
        Fixture f;
        QVERIFY(f.init());
        const QString resolvedPluginDir = resolvePlacementPluginDir();
        QVERIFY2(QDir(resolvedPluginDir).exists(), qPrintable(resolvedPluginDir));

        const QJsonObject status = f.call(QStringLiteral("placement"), QStringLiteral("status")).result.toObject();
        const QJsonArray statusModes = status.value(QStringLiteral("modes")).toArray();
        QCOMPARE(statusModes.size(), 3);
        QStringList modeIds;
        for (const QJsonValue& val : statusModes) {
            const QJsonObject modeObj = val.toObject();
            modeIds.append(modeObj.value(QStringLiteral("id")).toString());
            QVERIFY(!modeObj.value(QStringLiteral("name")).toString().isEmpty());
            QVERIFY(!modeObj.value(QStringLiteral("icon")).toString().isEmpty());
            QVERIFY(modeObj.contains(QStringLiteral("enabled")));
            QVERIFY(modeObj.value(QStringLiteral("activeScreens")).isArray());
            QVERIFY(!modeObj.value(QStringLiteral("layoutSupport")).toString().isEmpty());
            QVERIFY(!modeObj.value(QStringLiteral("dragModel")).toString().isEmpty());
            QVERIFY(!modeObj.value(QStringLiteral("shortcutScope")).toString().isEmpty());
            QVERIFY(modeObj.value(QStringLiteral("overviewActions")).isArray());
        }
        QCOMPARE(modeIds,
                 (QStringList{QStringLiteral("snapping"), QStringLiteral("autotile"), QStringLiteral("scrolling")}));
        QVERIFY(status.value(QStringLiteral("activeModeByScreen")).isObject());

        // modes.list advertises Phosphor host capabilities and loaded mode plugins.
        const QJsonObject modesList = f.call(QStringLiteral("modes"), QStringLiteral("list")).result.toObject();
        QStringList reportedCaps;
        const QJsonArray capsArr = modesList.value(QStringLiteral("hostCapabilities")).toArray();
        for (const QJsonValue& cap : capsArr) {
            reportedCaps.append(cap.toString());
        }
        QStringList expectedCaps = defaultPlacementHostCapabilities();
        reportedCaps.sort();
        expectedCaps.sort();
        QCOMPARE(reportedCaps, expectedCaps);
        const QJsonArray listModes = modesList.value(QStringLiteral("modes")).toArray();
        QCOMPARE(listModes.size(), 3);
        for (const QJsonValue& val : listModes) {
            QVERIFY(val.toObject().contains(QStringLiteral("order")));
        }

        // modes.setScreenMode, modes.state, and modes.invoke work over IPC.
        const QString screenId = f.placement->screenIdForOutput(f.s.comp.primaryOutput());
        QVERIFY(!screenId.isEmpty());
        const auto setRes =
            f.call(QStringLiteral("modes"), QStringLiteral("setScreenMode"), {screenId, QStringLiteral("autotile")});
        QVERIFY2(!setRes.isError(), qPrintable(setRes.errorMessage));
        const auto stateRes =
            f.call(QStringLiteral("modes"), QStringLiteral("state"), {screenId, QStringLiteral("autotile")});
        QVERIFY2(!stateRes.isError(), qPrintable(stateRes.errorMessage));
        const auto invokeRes = f.call(QStringLiteral("modes"), QStringLiteral("invoke"),
                                      {QStringLiteral("retile"), QJsonObject{}, QStringLiteral("autotile"), screenId});
        QVERIFY2(!invokeRes.isError(), qPrintable(invokeRes.errorMessage));

        // workspaces.setLayoutMode accepts canonical loaded mode IDs and existing aliases.
        const WorkspaceId ws = f.s.comp.activeWorkspace();
        QVERIFY(ws.isValid());
        const QString wsArg = QString::number(f.s.comp.workspaces().hot(ws)->number);
        for (const QString& validMode :
             {QStringLiteral("snapping"), QStringLiteral("autotile"), QStringLiteral("scrolling"),
              QStringLiteral("snap"), QStringLiteral("scroll"), QStringLiteral("off"), QStringLiteral("default")}) {
            const auto reply =
                f.call(QStringLiteral("workspaces"), QStringLiteral("setLayoutMode"), {wsArg, validMode});
            QVERIFY2(!reply.isError(), qPrintable(validMode + QStringLiteral(": ") + reply.errorMessage));
        }
        const auto invalidReply = f.call(QStringLiteral("workspaces"), QStringLiteral("setLayoutMode"),
                                         {wsArg, QStringLiteral("no-such-mode")});
        QCOMPARE(invalidReply.errorCode, QStringLiteral("INVALID_ARG"));

        // Omitting scrolling.so hides scrolling cleanly from placement.status, modes.list, and
        // workspaces.setLayoutMode.
        QTemporaryDir partialPluginDir;
        QVERIFY(partialPluginDir.isValid());
        for (const QString& pluginFile : {QStringLiteral("snapping.so"), QStringLiteral("autotile.so")}) {
            const QString src = QDir(resolvedPluginDir).filePath(pluginFile);
            QVERIFY2(QFile::exists(src), qPrintable(src));
            QVERIFY(QFile::copy(src, partialPluginDir.filePath(pluginFile)));
        }

        Fixture partial;
        partial.placementPluginSearchDirs = {partialPluginDir.path()};
        QVERIFY(partial.init());
        const QJsonArray partialModes = partial.call(QStringLiteral("placement"), QStringLiteral("status"))
                                            .result.toObject()
                                            .value(QStringLiteral("modes"))
                                            .toArray();
        QStringList partialIds;
        for (const QJsonValue& val : partialModes) {
            partialIds.append(val.toObject().value(QStringLiteral("id")).toString());
        }
        QCOMPARE(partialIds, (QStringList{QStringLiteral("snapping"), QStringLiteral("autotile")}));
        QCOMPARE(partial.call(QStringLiteral("modes"), QStringLiteral("list"))
                     .result.toObject()
                     .value(QStringLiteral("modes"))
                     .toArray()
                     .size(),
                 2);
        const WorkspaceId partialWs = partial.s.comp.activeWorkspace();
        QVERIFY(partialWs.isValid());
        const QString partialWsArg = QString::number(partial.s.comp.workspaces().hot(partialWs)->number);
        const auto missingScrollReply = partial.call(QStringLiteral("workspaces"), QStringLiteral("setLayoutMode"),
                                                     {partialWsArg, QStringLiteral("scrolling")});
        QCOMPARE(missingScrollReply.errorCode, QStringLiteral("INVALID_ARG"));

        // A 4th custom placement mode round-trips across multi-output workspaces and maps disabled faults to
        // NOT_SUPPORTED instead of WRITE_FAILED.
        struct CustomModeState
        {
            bool masterEnabled = true;
        };
        class MockIpcModeEngine final : public PhosphorEngine::PlacementEngineBase
        {
        public:
            MockIpcModeEngine(std::shared_ptr<CustomModeState> state, QObject* parent = nullptr)
                : PlacementEngineBase(parent)
                , m_state(std::move(state))
            {
            }
            QString modeId() const override
            {
                return QStringLiteral("monocle-mock");
            }
            QString engineId() const override
            {
                return QStringLiteral("monocle-mock");
            }
            bool isEnabled() const noexcept override
            {
                return !m_activeScreens.isEmpty();
            }
            bool isMasterEnabled() const override
            {
                return m_state->masterEnabled;
            }
            PhosphorEngine::LayoutSupport layoutSupport() const override
            {
                return PhosphorEngine::LayoutSupport::None;
            }
            bool isActiveOnScreen(const QString& screenId) const override
            {
                return m_activeScreens.contains(screenId);
            }
            QSet<QString> activeScreens() const override
            {
                return m_activeScreens;
            }
            void setActiveScreens(const QSet<QString>& screens) override
            {
                m_activeScreens = screens;
            }
            bool shouldClaimContext(const PhosphorEngine::ContextClaimQuery& query) const override
            {
                return m_state->masterEnabled && !query.contextDisabled
                    && query.assignedModeId == QLatin1String("monocle-mock");
            }
            void windowOpened(const QString&, const QString&, int, int) override
            {
            }
            void windowClosed(const QString&) override
            {
            }
            void windowFocused(const QString&, const QString&) override
            {
            }
            bool isWindowTracked(const QString&) const override
            {
                return false;
            }
            bool isWindowTiled(const QString&) const override
            {
                return false;
            }
            QString heldScreenForWindow(const QString&) const override
            {
                return {};
            }
            QString screenForTrackedWindow(const QString&) const override
            {
                return {};
            }
            bool isWindowFloating(const QString&) const override
            {
                return false;
            }
            QStringList floatingWindows() const override
            {
                return {};
            }
            using PlacementEngineBase::managedWindowOrder;
            QStringList managedWindowOrder(const QString&) const override
            {
                return {};
            }
            QString managedFocusedWindow(const QString&) const override
            {
                return {};
            }
            void toggleWindowFloat(const QString&, const QString&) override
            {
            }
            void setWindowFloat(const QString&, bool, const QString&) override
            {
            }
            void focusInDirection(const QString&, const PhosphorEngine::NavigationContext&) override
            {
            }
            void moveFocusedInDirection(const QString&, const PhosphorEngine::NavigationContext&) override
            {
            }
            void swapFocusedInDirection(const QString&, const PhosphorEngine::NavigationContext&) override
            {
            }
            void moveFocusedToPosition(int, const PhosphorEngine::NavigationContext&) override
            {
            }
            void rotateWindows(bool, const PhosphorEngine::NavigationContext&) override
            {
            }
            void reapplyLayout(const PhosphorEngine::NavigationContext&) override
            {
            }
            void snapAllWindows(const PhosphorEngine::NavigationContext&) override
            {
            }
            void cycleFocus(bool, const PhosphorEngine::NavigationContext&) override
            {
            }
            void pushToEmptyZone(const PhosphorEngine::NavigationContext&) override
            {
            }
            void restoreFocusedWindow(const PhosphorEngine::NavigationContext&) override
            {
            }
            void toggleFocusedFloat(const PhosphorEngine::NavigationContext&) override
            {
            }
            void saveState() override
            {
            }
            void loadState() override
            {
            }
            PhosphorEngine::IPlacementState* stateForScreen(const QString&) override
            {
                return nullptr;
            }
            const PhosphorEngine::IPlacementState* stateForScreen(const QString&) const override
            {
                return nullptr;
            }

        private:
            std::shared_ptr<CustomModeState> m_state;
            QSet<QString> m_activeScreens;
        };
        class MockIpcModePlugin final : public PhosphorEngine::IPlacementModePlugin
        {
        public:
            explicit MockIpcModePlugin(std::shared_ptr<CustomModeState> state)
                : m_state(std::move(state))
            {
            }
            PhosphorEngine::PlacementModeDescriptor descriptor() const override
            {
                return PhosphorEngine::PlacementModeDescriptor{
                    .id = QStringLiteral("monocle-mock"),
                    .apiVersion = PhosphorEngine::PlacementModeDescriptor::CurrentApiVersion,
                    .name = QStringLiteral("Monocle"),
                    .description = QStringLiteral("Mock fourth mode for IPC verification"),
                    .icon = QStringLiteral("view-fullscreen"),
                    .order = 40,
                    .layoutIdPrefix = QString(),
                    .supportsLayouts = false,
                    .layoutSupport = PhosphorEngine::LayoutSupport::None,
                    .dragModel = PhosphorEngine::PlacementModeDragModel::Passthrough,
                    .requiresHostCapabilities = {},
                    .optionalHostCapabilities = {},
                    .settingsModuleId = QStringLiteral("placement"),
                    .defaultEnabled = true,
                    .fallbackEligible = false,
                    .shortcutScope = QStringLiteral("monocle-mock"),
                    .overviewActions = {},
                };
            }
            std::unique_ptr<PhosphorEngine::PlacementEngineBase>
            createEngine(const PhosphorEngine::PlacementModeServices&, QObject* parent) const override
            {
                return std::make_unique<MockIpcModeEngine>(m_state, parent);
            }

        private:
            std::shared_ptr<CustomModeState> m_state;
        };

        auto customState = std::make_shared<CustomModeState>();
        Fixture custom;
        custom.placementModePlugins = {std::make_shared<MockIpcModePlugin>(customState)};
        QVERIFY(custom.init(/*confirmsLock=*/true, /*outputs=*/2));
        const WorkspaceId customWs = custom.s.comp.activeWorkspace();
        QVERIFY(customWs.isValid());
        const QString customWsArg = QString::number(custom.s.comp.workspaces().hot(customWs)->number);

        // Start in snap, switch to monocle-mock, verify all enabled outputs switched in one batch.
        QVERIFY(!custom
                     .call(QStringLiteral("workspaces"), QStringLiteral("setLayoutMode"),
                           {customWsArg, QStringLiteral("snapping")})
                     .isError());
        const auto setCustomReply = custom.call(QStringLiteral("workspaces"), QStringLiteral("setLayoutMode"),
                                                {customWsArg, QStringLiteral("monocle-mock")});
        QVERIFY2(!setCustomReply.isError(), qPrintable(setCustomReply.errorMessage));
        QCOMPARE(custom.call(QStringLiteral("workspaces"), QStringLiteral("layoutMode"), {customWsArg})
                     .result.toObject()
                     .value(QStringLiteral("mode"))
                     .toString(),
                 QStringLiteral("monocle-mock"));
        for (const OutputId oid : custom.s.comp.outputs().ids()) {
            QCOMPARE(custom.placement->runningModeId(customWs, oid), QStringLiteral("monocle-mock"));
        }

        // Switching from monocle-mock back to snapping (even though workspaceLayoutMode was already Snap) must
        // overwrite the custom assignment instead of no-oping.
        const auto backToSnapReply = custom.call(QStringLiteral("workspaces"), QStringLiteral("setLayoutMode"),
                                                 {customWsArg, QStringLiteral("snapping")});
        QVERIFY2(!backToSnapReply.isError(), qPrintable(backToSnapReply.errorMessage));
        QCOMPARE(custom.call(QStringLiteral("workspaces"), QStringLiteral("layoutMode"), {customWsArg})
                     .result.toObject()
                     .value(QStringLiteral("mode"))
                     .toString(),
                 QStringLiteral("snap"));
        for (const OutputId oid : custom.s.comp.outputs().ids()) {
            QCOMPARE(custom.placement->runningModeId(customWs, oid), QStringLiteral("snapping"));
        }

        // Switch to monocle-mock again and back to default.
        QVERIFY(!custom
                     .call(QStringLiteral("workspaces"), QStringLiteral("setLayoutMode"),
                           {customWsArg, QStringLiteral("monocle-mock")})
                     .isError());
        const auto backToDefaultReply = custom.call(QStringLiteral("workspaces"), QStringLiteral("setLayoutMode"),
                                                    {customWsArg, QStringLiteral("default")});
        QVERIFY2(!backToDefaultReply.isError(), qPrintable(backToDefaultReply.errorMessage));
        QVERIFY(custom.call(QStringLiteral("workspaces"), QStringLiteral("layoutMode"), {customWsArg})
                    .result.toObject()
                    .value(QStringLiteral("mode"))
                    .toString()
                != QStringLiteral("monocle-mock"));

        // Switching to a disabled custom mode returns NOT_SUPPORTED, never WRITE_FAILED.
        customState->masterEnabled = false;
        const auto disabledCustomReply = custom.call(QStringLiteral("workspaces"), QStringLiteral("setLayoutMode"),
                                                     {customWsArg, QStringLiteral("monocle-mock")});
        QCOMPARE(disabledCustomReply.errorCode, QStringLiteral("NOT_SUPPORTED"));
    }

    /// A subscriber finds an event by the declared signal, so a target that sends another name has a hidden event.
    void eachEventIsADeclaredSignal()
    {
        Fixture f;
        QVERIFY(f.init());
        static const QRegularExpression broadcast(
            QStringLiteral(R"re(broadcastEvent\(\s*QStringLiteral\("(\w+)"\),\s*QStringLiteral\("(\w+)"\))re"));
        static const QRegularExpression viewEvent(
            QStringLiteral(R"re(broadcastViewEvent\(\s*QStringLiteral\("(\w+)"\))re"));
        QSet<QString> sent;
        const QDir dir(QStringLiteral(PHOSPHOR_IPC_SOURCE_DIR));
        for (const QString& name : dir.entryList({QStringLiteral("*.cpp")}, QDir::Files)) {
            QFile file(dir.filePath(name));
            QVERIFY(file.open(QIODevice::ReadOnly));
            const QString text = QString::fromUtf8(file.readAll());
            for (const auto& match : broadcast.globalMatch(text)) {
                sent.insert(match.captured(1) + QLatin1Char('.') + match.captured(2));
            }
            for (const auto& match : viewEvent.globalMatch(text)) {
                sent.insert(QStringLiteral("windows.") + match.captured(1));
            }
        }
        QVERIFY(sent.size() >= 36);
        for (const QString& event : std::as_const(sent)) {
            const QObject* const target = f.targets.value(event.section(QLatin1Char('.'), 0, 0));
            QVERIFY2(target, qPrintable(event));
            const QByteArray signal = event.section(QLatin1Char('.'), 1).toLatin1();
            bool declared = false;
            for (int i = 0; i < target->metaObject()->methodCount(); ++i) {
                const QMetaMethod method = target->metaObject()->method(i);
                declared = declared || (method.methodType() == QMetaMethod::Signal && method.name() == signal);
            }
            QVERIFY2(declared, qPrintable(event));
        }
    }
};

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    TestIpcContract test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_ipc_contract.moc"
