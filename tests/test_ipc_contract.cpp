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

#include <PhosphorEngineRuntime/EngineRuntime.h>
#include <PhosphorEngineRuntime/Settings.h>
#include <PhosphorEngineRuntime/SettingsService.h>
#include <PhosphorEngineRuntime/WindowTracker.h>

#include <PhosphorIdentity/VirtualScreenId.h>
#include <PhosphorIpc/IpcClient.h>
#include <PhosphorIpc/IpcProtocol.h>
#include <PhosphorIpc/IpcRouter.h>
#include <PhosphorPlacementIpc/Names.h>
#include <PhosphorScreens/VirtualScreen.h>

#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaMethod>
#include <QRegularExpression>
#include <QSet>
#include <QSignalSpy>
#include <QSize>
#include <QtPlugin>

#include <algorithm>
#include <optional>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

using namespace Phosphor;
using namespace Phosphor::LockTest;

namespace Phosphor::IpcContractTest {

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
        set("HOME", home);
        set("XDG_CONFIG_HOME", home + QStringLiteral("/config"));
        set("XDG_DATA_HOME", home + QStringLiteral("/data"));
        set("XDG_STATE_HOME", home + QStringLiteral("/state"));
        set("XDG_CACHE_HOME", home + QStringLiteral("/cache"));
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
        config->applyTo(s.comp, nullptr, nullptr);
        PlacementControllerOptions options;
        options.registerOnSessionBus = false;
        options.enableInProcessOverlays = false;
        options.enableEffectsRuntime = false;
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
        add<SessionIpcTarget>("session", comp, nullptr, &router);
        add<ConfigIpcTarget>("config", config.get(), comp, nullptr, nullptr, &router);
        add<BindsIpcTarget>("binds", comp, config.get(), nullptr, nullptr, &router);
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

    [[nodiscard]] QString stableId() const
    {
        return QString::fromStdString(s.comp.views().cold(s.oldView)->stableId);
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

} // namespace Phosphor::IpcContractTest

using Fixture = IpcContractTest::Fixture;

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

    /// The lists are those of the decision, not of the code, so a class that changes by accident fails here.
    void eachFunctionFollowsItsClassWhileLocked()
    {
        const QSet<QString> allowedTargets{QStringLiteral("accessibility"), QStringLiteral("input"),
                                           QStringLiteral("shortcuts"), QStringLiteral("test")};
        const QSet<QString> allowed{
            QStringLiteral("binds.submap"),          QStringLiteral("session.lock"),   QStringLiteral("session.status"),
            QStringLiteral("outputs.list"),          QStringLiteral("effects.status"), QStringLiteral("effects.packs"),
            QStringLiteral("effects.overviewState"), QStringLiteral("plugins.status"), QStringLiteral("plugins.list")};
        // With an empty name and with false, the last two do their allowed part.
        const QSet<QString> reduced{QStringLiteral("windows.list"),
                                    QStringLiteral("windows.get"),
                                    QStringLiteral("windows.listGroups"),
                                    QStringLiteral("windows.listPortals"),
                                    QStringLiteral("windows.listScratchpads"),
                                    QStringLiteral("workspaces.list"),
                                    QStringLiteral("workspaces.settings"),
                                    QStringLiteral("workspaces.listTags"),
                                    QStringLiteral("workspaces.liveSnapshot"),
                                    QStringLiteral("binds.setSubmap"),
                                    QStringLiteral("effects.setOverview")};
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
             {"windows.get", "windows.focus", "windows.close", "windows.createGroup", "windows.removeFromGroup",
              "windows.togglePortal", "effects.windowEffects", "effects.ungroupWindow", "effects.activateTab",
              "placement.toggleFloating"}) {
            row(function, {none}, "NO_WINDOW");
        }
        for (const char* const function : {"windows.setFloating", "windows.setFullscreen", "windows.setMaximized",
                                           "windows.setPrivate", "workspaces.setWindowSticky", "effects.shadeWindow"}) {
            row(function, {none, true}, "NO_WINDOW");
        }
        for (const char* const function : {"windows.addTag", "windows.removeTag"}) {
            row(function, {none, QStringLiteral("tag")}, "NO_WINDOW");
        }
        row("windows.setTags", {none, QJsonArray{}}, "NO_WINDOW");
        row("windows.addToGroup", {win, none}, "NO_WINDOW");
        row("windows.activateTab", {win, none}, "NO_WINDOW");
        row("windows.bindScratchpad", {QStringLiteral("notes"), none, QString(), QString()}, "NO_WINDOW");
        row("windows.moveToWorkspace", {none, ws}, "NO_WINDOW");
        row("windows.moveToWorkspace", {win, none}, "NO_WORKSPACE");
        row("windows.moveToOutput", {none, out}, "NO_WINDOW");
        row("windows.moveToOutput", {win, none}, "NO_OUTPUT");
        row("windows.focusDirection", {QStringLiteral("sideways")}, "INVALID_ARG", "direction");
        row("windows.cycleTab", {none, 1}, "NO_TAB_GROUP");
        row("windows.removeFromGroup", {win}, "NO_TAB_GROUP");
        row("effects.ungroupWindow", {win}, "NO_TAB_GROUP");
        row("effects.activateTab", {win}, "NO_TAB_GROUP");
        row("effects.groupWindows", {win, none}, "NO_WINDOW");
        row("effects.groupWindows", {win, win}, "NOT_SUPPORTED");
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
        for (const char* const function : {"workspaces.moveWindow", "workspaces.pinWindow", "workspaces.unpinWindow"}) {
            row(function, {none, ws}, "NO_WINDOW");
            row(function, {win, none}, "NO_WORKSPACE");
        }
        row("workspaces.unpinWindow", {win, ws}, "NOT_SUPPORTED");
        row("workspaces.setWindowWorkspaces", {win, QJsonArray{none}}, "NO_WORKSPACE");
        row("workspaces.setWindowWorkspaces", {win, QJsonArray{}}, "INVALID_ARG", "workspaces");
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
        row("outputs.setVrrMode", {none}, "INVALID_ARG", "mode");
        row("outputs.setHdr", {none, true}, "NO_OUTPUT");
        row("outputs.setHdr", {out, true}, "NOT_SUPPORTED");
        row("outputs.setSdrBrightness", {out, 1.0}, "INVALID_ARG", "nits");
        row("outputs.setMirror", {out, none}, "NO_OUTPUT");
        row("outputs.setOutputVrr", {out, none}, "INVALID_ARG", "mode");
        row("outputs.setOutputDirectScanout", {out, none}, "INVALID_ARG", "mode");
        row("outputs.setOutputVfr", {out, none}, "INVALID_ARG", "mode");
        row("outputs.setColorManagement", {out, -1.0, 100.0, false}, "INVALID_ARG", "hdrMinLuminance");
        row("outputs.addCustomMode", {out, 1, 600, 60000}, "INVALID_ARG", "width");

        row("placement.retile", {none}, "NO_SCREEN");
        row("placement.resizeStep", {win, QJsonArray{QStringLiteral("middle")}, 10, 0}, "INVALID_ARG", "edges");
        row("placement.resizeStep", {win, QJsonArray{QStringLiteral("left"), QStringLiteral("middle")}, 10, 0},
            "INVALID_ARG", "edges");
        row("placement.resizeStep", {none, QJsonArray{QStringLiteral("left")}, 10, 0}, "NO_WINDOW");

        row("config.reloadEngine", {}, "UNAVAILABLE");

        row("effects.setBlur", {true, 65, 0.5}, "INVALID_ARG", "radiusPx");
        row("effects.setBlur", {true, -2, 0.5}, "INVALID_ARG", "radiusPx");
        row("effects.setBlur", {true, 10, 1.5}, "INVALID_ARG", "strength");
        row("effects.setBlur", {true, 10, -0.5}, "INVALID_ARG", "strength");
        row("binds.setSubmap", {none}, "NO_SUBMAP");
        row("binds.setSubmap", {QStringLiteral("bad space")}, "INVALID_ARG", "name");
        row("input.setLayoutGroup", {99}, "INVALID_ARG", "group");
        row("accessibility.setZoom", {-1.0}, "INVALID_ARG", "factor");
        row("accessibility.setZoomTracking", {none}, "INVALID_ARG", "mode");
        row("session.lock", {}, "UNAVAILABLE");
        row("shortcuts.closeSession", {none}, "NO_SHORTCUT_SESSION");
        row("shortcuts.closeSession", {QString()}, "INVALID_ARG", "sessionId");
        row("plugins.enable", {none}, "CALL_FAILED");
        row("test.capture", {QString(), QString()}, "UNAVAILABLE");
        QVERIFY2(wrong.isEmpty(), qPrintable(wrong.join(QLatin1Char('\n'))));
        QVERIFY(rows > 100);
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
                  std::tuple{"effects", "shadeWindow", QJsonArray{id, false}},
                  std::tuple{"workspaces", "setWindowSticky", QJsonArray{id, false}},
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
            {"windows", "setPrivate", {id, true}},
            {"windows", "moveToWorkspace", {id, one}},
            {"windows", "moveToOutput", {id, out}},
            {"windows", "focus", {id}},
            {"workspaces", "setPinned", {one, true}},
            {"workspaces", "activate", {one}},
            {"workspaces", "activateOnOutput", {one, out}},
            {"workspaces", "moveWindow", {id, one}},
            {"workspaces", "pinWindow", {id, one}},
            {"workspaces", "setWindowSticky", {id, true}},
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
        QCOMPARE(f.call(workspaces, QStringLiteral("setWindowWorkspaces"),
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

    void aReloadOfABadFileGivesTheDiagnostics()
    {
        Fixture f;
        QVERIFY(f.init());
        QVERIFY(f.writeConfig("{ not json"));
        for (const char* const target : {"config", "binds"}) {
            const auto reply = f.call(QString::fromLatin1(target), QStringLiteral("reload"));
            QCOMPARE(reply.errorCode, QStringLiteral("INVALID_CONFIG"));
            QVERIFY(!reply.errorMessage.isEmpty());
            QCOMPARE(reply.errorDetail.value(QStringLiteral("configPath")).toString(), f.configPath());
            QCOMPARE(reply.errorDetail.value(QStringLiteral("usingDefaults")).toBool(true), false);
        }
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
        const QStringList shared{QStringLiteral("assignments"), QStringLiteral("desktops"),  QStringLiteral("layouts"),
                                 QStringLiteral("overlay"),     QStringLiteral("placement"), QStringLiteral("rules"),
                                 QStringLiteral("screens"),     QStringLiteral("settings"),  QStringLiteral("strip")};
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

    /// The session bus has no check of its own, so the compositor gives no titles and shows no window behind the lock
    /// screen.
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
        QVERIFY(sent.size() >= 24);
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
