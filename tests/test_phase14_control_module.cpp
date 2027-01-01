// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <aboutpagecontroller.h>
#include <accessibilitypagecontroller.h>
#include <appearancepagecontroller.h>
#include <bindspagecontroller.h>
#include <compatibilitypagecontroller.h>
#include <decorationspagecontroller.h>
#include <effectspagecontroller.h>
#include <focuspagecontroller.h>
#include <gesturespagecontroller.h>
#include <keyboardcatalog.h>
#include <keyboardpagecontroller.h>
#include <outputspagecontroller.h>
#include <phosphorconfigstore.h>
#include <phosphoripcbridge.h>
#include <pluginspagecontroller.h>
#include <pointerlookdomain.h>
#include <pointerpagecontroller.h>
#include <privacypagecontroller.h>
#include <sessionpagecontroller.h>
#include <startupdomain.h>
#include <workspacespagecontroller.h>
#include <xwaylandpagecontroller.h>

#include "KeyboardData.h"

#include <backend/HeadlessBackend.h>
#include <config/ConfigFileWatcher.h>
#include <config/ConfigKeys.h>
#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <ipc/AccessibilityIpcTarget.h>
#include <ipc/BindsIpcTarget.h>
#include <ipc/ConfigIpcTarget.h>
#include <ipc/EffectsIpcTarget.h>
#include <ipc/InputIpcTarget.h>
#include <ipc/OutputsIpcTarget.h>
#include <ipc/PluginsIpcTarget.h>
#include <ipc/SessionIpcTarget.h>
#include <scripting/PluginHost.h>
#include <session/SessionManager.h>

#include <PhosphorIpc/IpcRouter.h>

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QLocalServer>
#include <QLocalSocket>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>
#include <memory>
#include <utility>

using namespace Phosphor;
using namespace Phosphor::ControlModule;

/// Phosphor follows its file, as in the real program.
std::unique_ptr<ConfigFileWatcher> follow(PhosphorConfigManager& manager, ConfigIpcTarget& target)
{
    ConfigFileWatcherHooks hooks;
    hooks.enabled = [&manager]() {
        return manager.data().configWatchReload;
    };
    hooks.turnsOn = [&manager]() {
        return manager.fileTurnsWatchOn();
    };
    hooks.lock = []() {
        return ConfigWatchLock::Unlocked;
    };
    hooks.loaded = [&manager]() {
        return manager.loadedFingerprint();
    };
    hooks.reload = [&target]() {
        (void)target.reload();
    };
    auto watcher = std::make_unique<ConfigFileWatcher>(manager.configPath(), std::move(hooks));
    target.setOnReloadedCallback([watcher = watcher.get()]() {
        watcher->onLoaded();
    });
    return watcher;
}

/// A change of the variables, as the list of the page makes it
bool setVariable(StartupDomain& startup, const QString& name, const QString& value)
{
    QVariantMap variables = startup.environment();
    variables.insert(name, value);
    return startup.setEnvironment(variables);
}

bool removeVariable(StartupDomain& startup, const QString& name)
{
    QVariantMap variables = startup.environment();
    return variables.remove(name) == 1 && startup.setEnvironment(variables);
}

class TestPhase14ControlModule final : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    // A page saves only what the user changed on it. The rest of the file stays: a wrong entry, its place, and what
    // came after the page read the file.
    void aPageSavesOnlyItsChanges()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        QString error;
        const auto write = [&](const QByteArray& json) {
            const QJsonDocument document = QJsonDocument::fromJson(json);
            QVERIFY(document.isObject());
            QVERIFY(store.replaceRootDirect(document.object(), QStringLiteral("test"), error));
        };
        const auto read = [&](const char* section) {
            QJsonObject root;
            return store.readRoot(root, error) ? root.value(QLatin1String(section)) : QJsonValue();
        };
        const auto json = [](const QByteArray& text) {
            return QJsonDocument::fromJson("[" + text + "]").array().first();
        };

        // The list of key bindings
        const QByteArray wrong[] = {
            R"({"combo": "Super+A", "action": 5})",
            R"({"combo": "Super+B", "command": ["afterglow", 5]})",
            R"({"combo": "Super+C", "action": "close", "allowWhenLocked": "yes"})",
            R"({"combo": "Super+D", "action": "close", "id": 7})",
            R"({"combo": "Super+E", "action": "close", "disabled": "yes"})",
            R"({"id": "bind-1", "combo": "Super+Foo", "action": "close"})",
        };
        const QByteArray good = R"({"combo": "Super+G", "action": "close"})";
        const QByteArray last = R"({"combo": "Super+H", "command": "afterglow --title  x"})";
        QByteArray list = good;
        for (const QByteArray& entry : wrong) {
            list += ", " + entry;
        }
        write("{\"binds\": [" + list + ", " + last + "]}");
        BindsPageController binds(QStringLiteral("phosphor:binds"), &store, nullptr);
        QCOMPARE(binds.binds().size(), 2);
        QVERIFY(binds.addBind(QStringLiteral("Super+N"), QStringLiteral("lambent")));
        // The ID of a wrong entry is not free.
        QCOMPARE(binds.binds().at(2).toMap().value(QLatin1String("id")).toString(), QStringLiteral("bind-2"));
        binds.apply();
        const QByteArray added = R"({"id": "bind-2", "combo": "Super+N", "command": ["lambent"]})";
        QCOMPARE(read("binds"), json("[" + list + ", " + last + ", " + added + "]"));

        // The user corrects one entry in the file while the page is open, and changes another one that the page shows.
        const QByteArray corrected = R"({"combo": "Super+A", "action": "maximize"})";
        const QByteArray changed = R"({"combo": "Super+G", "action": "minimize"})";
        write("{\"binds\": [" + changed + ", " + corrected + ", " + last + ", " + added + "]}");
        QVERIFY(binds.removeBind(2));
        binds.apply();
        QCOMPARE(read("binds"), json("[" + changed + ", " + corrected + ", " + last + "]"));
        QCOMPARE(binds.binds().size(), 3);
        QVERIFY(!binds.isDirty());

        // For the same keys, the entry of the page counts.
        write("{\"binds\": [" + changed + ", " + corrected + ", " + last
              + R"(, {"combo": "super+n", "action": "close"}]})");
        QVERIFY(binds.addBind(QStringLiteral("Super+N"), QStringLiteral("lambent")));
        binds.apply();
        QCOMPARE(read("binds").toArray().size(), 4);
        QCOMPARE(read("binds").toArray().last().toObject().value(QLatin1String("combo")).toString(),
                 QStringLiteral("Super+N"));

        // A change gives no entry the ID that the compositor makes for another one.
        write(R"({"useDefaultBinds": true, "binds": [
            {"combo": "Super+F1", "disabled": true},
            {"combo": "Super+F2", "action": "close"},
            {"combo": "Super+F3", "action": "maximize"},
            {"id": "config-bind-1", "combo": "Super+F4", "action": "close"}]})");
        binds.discard();
        QCOMPARE(binds.binds().size(), 3);
        QVERIFY(binds.updateBindEx(1,
                                   {{QStringLiteral("combo"), QStringLiteral("Super+F3")},
                                    {QStringLiteral("action"), QStringLiteral("minimize")}}));
        binds.apply();
        QVERIFY(!read("binds").toArray().at(2).toObject().contains(QLatin1String("id")));
        PhosphorConfigManager manager(store.configPath());
        QVERIFY(manager.reload());
        for (const char* combo : {"Super+F2", "Super+F3", "Super+F4"}) {
            QVERIFY2(std::ranges::any_of(manager.data().binds,
                                         [combo](const ConfigBindEntry& bind) {
                                             return bind.combo == combo;
                                         }),
                     combo);
        }

        // An entry that came after the page read the file keeps its ID, and the new one of the page gets another.
        write(R"({"binds": []})");
        binds.discard();
        QVERIFY(binds.addBind(QStringLiteral("Super+N"), QStringLiteral("lambent")));
        write(R"({"binds": [{"id": "bind-1", "combo": "Super+M", "action": "close"}]})");
        binds.apply();
        QCOMPARE(read("binds").toArray().size(), 2);
        QCOMPARE(read("binds").toArray().at(1).toObject().value(QLatin1String("id")).toString(),
                 QStringLiteral("bind-2"));

        // An entry that changed in the file and on the page stays one entry. Two spellings of the same keys are one,
        // too.
        write(R"({"useDefaultBinds": true, "binds": [{"id": "b1", "combo": "Super+F1", "action": "close"}]})");
        binds.discard();
        QVERIFY(binds.updateBindEx(0,
                                   {{QStringLiteral("combo"), QStringLiteral("Super+F2")},
                                    {QStringLiteral("action"), QStringLiteral("close")}}));
        QVERIFY(binds.addBind(QStringLiteral("Ctrl+Shift+F3"), QStringLiteral("lambent")));
        write(R"({"useDefaultBinds": true, "binds": [{"id": "b1", "combo": "Super+F1", "action": "maximize"},
                                                     {"combo": "Shift+Ctrl+F3", "action": "close"}]})");
        binds.apply();
        QStringList combos;
        for (const QJsonValue& entry : read("binds").toArray()) {
            combos.append(entry.toObject().value(QLatin1String("combo")).toString());
        }
        QCOMPARE(combos, (QStringList{QStringLiteral("Super+F2"), QStringLiteral("Ctrl+Shift+F3")}));

        // The page with only wrong entries shows the defaults, and a reset still takes the entries out.
        write("{\"useDefaultBinds\": true, \"binds\": [" + wrong[0] + "]}");
        binds.discard();
        QCOMPARE(binds.binds().size(), 0);
        QVERIFY(!binds.isDirty());
        binds.resetToDefaults();
        QVERIFY(binds.isDirty());
        binds.apply();
        QVERIFY(read("binds").isUndefined());
        QVERIFY(!binds.isDirty());
    }

    void theStartupAndPrivacySettingsSaveOnlyTheirChanges()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        QString error;
        const auto write = [&](const QByteArray& json) {
            const QJsonDocument document = QJsonDocument::fromJson(json);
            QVERIFY(document.isObject());
            QVERIFY(store.replaceRootDirect(document.object(), QStringLiteral("test"), error));
        };
        const auto root = [&] {
            QJsonObject object;
            return store.readRoot(object, error) ? object : QJsonObject{{QLatin1String("error"), error}};
        };
        const auto json = [](const QByteArray& text) {
            return QJsonDocument::fromJson(text).object();
        };

        write(R"({
            "startup": {
                "execOnce": [["sh", 5], "lambent --panel", ["sh", "-c", ""]],
                "execOnReload": "sh 5",
                "xdgAutostart": "no",
                "environment": {"LD_PRELOAD": "a.so", "LEVEL": 5, "EDITOR": "vi"}
            },
            "privacy": {"screencastBlockAppIds": ["org.a", 7, ""]}
        })");
        StartupDomain page(&store);
        PrivacyPageController privacy(QStringLiteral("phosphor:privacy"), &store);
        const std::initializer_list<PhosphorControl::StagingDomain*> both{&page, &privacy};
        const auto save = [&both] {
            for (PhosphorControl::StagingDomain* const domain : both) {
                domain->apply();
            }
        };
        const auto discard = [&both] {
            for (PhosphorControl::StagingDomain* const domain : both) {
                domain->discard();
            }
        };
        const auto reset = [&both] {
            for (PhosphorControl::StagingDomain* const domain : both) {
                domain->resetToDefaults();
            }
        };
        QCOMPARE(page.execOnce(), (QStringList{QStringLiteral("lambent --panel"), QStringLiteral("sh -c")}));
        QCOMPARE(page.execOnReload(), QStringList());
        QCOMPARE(page.environment().size(), 1);
        QCOMPARE(privacy.screencastBlockAppIds(), QStringList{QStringLiteral("org.a")});
        QVERIFY(setVariable(page, QStringLiteral("PAGER"), QStringLiteral("less")));
        save();
        QCOMPARE(root(), json(R"({
            "startup": {
                "execOnce": [["sh", 5], "lambent --panel", ["sh", "-c", ""]],
                "execOnReload": "sh 5",
                "xdgAutostart": "no",
                "environment": {"LD_PRELOAD": "a.so", "LEVEL": 5, "EDITOR": "vi", "PAGER": "less"}
            },
            "privacy": {"screencastBlockAppIds": ["org.a", 7, ""]}
        })"));

        // The compositor takes no list with a wrong entry, so a change of the list leaves the wrong entry out.
        QVERIFY(page.addCommand(QStringLiteral("afterglow")));
        QVERIFY(privacy.addBlockedAppId(QStringLiteral("org.b")));
        save();
        QCOMPARE(root(), json(R"({
            "startup": {
                "execOnce": ["lambent --panel", ["sh", "-c", ""], ["afterglow"]],
                "execOnReload": "sh 5",
                "xdgAutostart": "no",
                "environment": {"LD_PRELOAD": "a.so", "LEVEL": 5, "EDITOR": "vi", "PAGER": "less"}
            },
            "privacy": {"screencastBlockAppIds": ["org.a", "org.b"]}
        })"));

        // Back to a value of the defaults, but not with a reset: the wrong ones stay.
        QVERIFY(removeVariable(page, QStringLiteral("EDITOR")));
        QVERIFY(removeVariable(page, QStringLiteral("PAGER")));
        for (int i = 0; i < 3; ++i) {
            QVERIFY(page.removeCommand(0));
        }
        QVERIFY(privacy.removeBlockedAppId(0));
        QVERIFY(privacy.removeBlockedAppId(0));
        save();
        QCOMPARE(root(), json(R"({
            "startup": {
                "execOnReload": "sh 5",
                "xdgAutostart": "no",
                "environment": {"LD_PRELOAD": "a.so", "LEVEL": 5}
            }
        })"));
        QVERIFY(!page.isDirty());
        QVERIFY(!privacy.isDirty());
        reset();
        QVERIFY(page.isDirty());
        save();
        QCOMPARE(root(), QJsonObject());

        // The order of the commands is the order on the page. A name with a space around it is the same variable.
        write(R"({"startup": {"execOnce": ["a", "b"], "environment": {"FOO ": "1", " BAR": "2"}}})");
        discard();
        QVERIFY(page.removeCommand(0));
        QVERIFY(page.addCommand(QStringLiteral("a")));
        QVERIFY(setVariable(page, QStringLiteral("FOO"), QStringLiteral("3")));
        QVERIFY(removeVariable(page, QStringLiteral("BAR")));
        save();
        QCOMPARE(root(), json(R"({"startup": {"execOnce": ["b", "a"], "environment": {"FOO ": "3"}}})"));

        // A second entry that came later stays, and a section that is no object gets only the change.
        write(R"({"startup": {"execOnce": ["a"]}, "privacy": 5})");
        discard();
        write(R"({"startup": {"execOnce": ["a", "a"]}, "privacy": 5})");
        QVERIFY(page.addCommand(QStringLiteral("b")));
        save();
        QCOMPARE(root(), json(R"({"startup": {"execOnce": ["a", "a", ["b"]]}, "privacy": 5})"));
        reset();
        save();
        QCOMPARE(root(), QJsonObject());
        write(R"({"privacy": {"screencastBlockAppIds": ["org.a", "org.a", "org.b"]}})");
        discard();
        QVERIFY(privacy.removeBlockedAppId(0));
        save();
        QCOMPARE(root(), json(R"({"privacy": {"screencastBlockAppIds": ["org.b"]}})"));

        // A reset that changes nothing does not count for a later save. It touches no other section.
        write(R"({"gestures": {"topLeft": "overview"}})");
        discard();
        reset();
        QVERIFY(!page.isDirty());
        write(R"({"gestures": {"topLeft": "overview"}, "startup": {"exec": ["a"]}})");
        QVERIFY(page.addCommand(QStringLiteral("b")));
        save();
        QCOMPARE(root(), json(R"({"gestures": {"topLeft": "overview"},
                                  "startup": {"exec": ["a"], "execOnce": [["b"]]}})"));
        reset();
        save();
        QCOMPARE(root(), json(R"({"gestures": {"topLeft": "overview"}})"));

        // A good value in the other spelling counts, and a removed one does not come back from there.
        write(R"({"startup": {"environment": 5, "env": {"EDITOR": "vi", "PAGER": "less"},
                              "exec_once": ["lambent"], "exec": ["afterglow"], "own": 1}})");
        discard();
        QCOMPARE(page.environment().size(), 2);
        QVERIFY(removeVariable(page, QStringLiteral("PAGER")));
        QVERIFY(page.removeCommand(0));
        save();
        QCOMPARE(root(), json(R"({"startup": {"environment": {"EDITOR": "vi"}, "exec": ["afterglow"], "own": 1}})"));

        // What the user changes in the file while the page is open stays.
        write(R"({"startup": {"environment": {"EDITOR": "nano", "PAGER": "less"}, "execOnce": ["lambent"]}})");
        QVERIFY(setVariable(page, QStringLiteral("LEVEL"), QStringLiteral("6")));
        save();
        QCOMPARE(root(), json(R"({"startup": {"environment": {"EDITOR": "nano", "PAGER": "less", "LEVEL": "6"},
                                              "execOnce": ["lambent"]}})"));
        QCOMPARE(page.execOnce(), QStringList{QStringLiteral("lambent")});
        QCOMPARE(page.environment().size(), 3);
    }

    // A command keeps its place on the page when it changes the list, so the way back is no change.
    void aStartupCommandChangesItsList()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        QString error;
        const QJsonObject before{
            {QLatin1String("startup"),
             QJsonObject{{QLatin1String("execOnce"), QJsonArray{QStringLiteral("a"), QStringLiteral("b")}},
                         {QLatin1String("execOnReload"), QJsonArray{QStringLiteral("c")}}}}};
        QVERIFY(store.replaceRootDirect(before, QStringLiteral("test"), error));
        StartupDomain startup(&store);
        const auto shown = [&startup] {
            QStringList rows;
            for (const QVariant& entry : startup.commands()) {
                const QVariantMap row = entry.toMap();
                rows.append(row.value(QStringLiteral("command")).toString()
                            + (row.value(QStringLiteral("everyReload")).toBool() ? QLatin1String(" each")
                                                                                 : QLatin1String(" once")));
            }
            return rows;
        };
        QCOMPARE(shown(), (QStringList{QStringLiteral("a once"), QStringLiteral("b once"), QStringLiteral("c each")}));
        QCOMPARE(startup.commandCount(), 3);
        QVERIFY(!startup.setEveryReload(3, true));
        QVERIFY(!startup.setEveryReload(-1, true));
        QVERIFY(startup.setEveryReload(0, true));
        QCOMPARE(shown(), (QStringList{QStringLiteral("a each"), QStringLiteral("b once"), QStringLiteral("c each")}));
        QVERIFY(startup.isDirty());
        QVERIFY(startup.setEveryReload(0, false));
        QVERIFY(!startup.isDirty());

        QVERIFY(startup.setEveryReload(0, true));
        startup.apply();
        QVERIFY(!startup.isDirty());
        // The save does not move the row.
        QCOMPARE(shown(), (QStringList{QStringLiteral("a each"), QStringLiteral("b once"), QStringLiteral("c each")}));
        QJsonObject root;
        QVERIFY(store.readRoot(root, error));
        QCOMPARE(root,
                 (QJsonObject{{QLatin1String("startup"),
                               QJsonObject{{QLatin1String("execOnce"), QJsonArray{QStringLiteral("b")}},
                                           {QLatin1String("execOnReload"),
                                            QJsonArray{QJsonArray{QStringLiteral("a")}, QStringLiteral("c")}}}}}));
        QVERIFY(!startup.addCommand(QStringLiteral(" \"\" ")));
        QVERIFY(!startup.removeCommand(3));
    }

    // A change of one setting leaves each other one as the user wrote it, also a wrong one.
    void theOtherPagesSaveOnlyTheirChanges()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        QString error;
        const auto parsed = [](const QByteArray& text) {
            return QJsonDocument::fromJson(text).object();
        };
        const auto write = [&](const QByteArray& json) {
            QVERIFY(!parsed(json).isEmpty());
            QVERIFY(store.replaceRootDirect(parsed(json), QStringLiteral("test"), error));
        };
        const auto root = [&] {
            QJsonObject object;
            return store.readRoot(object, error) ? object : QJsonObject{{QLatin1String("error"), error}};
        };

        write(R"({"cursor": {"size": "big", "hideWhenTyping": 1}})");
        PointerLookDomain cursor(&store);
        cursor.setShakeToFind(!cursor.shakeToFind());
        cursor.apply();
        QCOMPARE(root(),
                 parsed(QStringLiteral(R"({"cursor": {"size": "big", "hideWhenTyping": 1, "shakeToFind": %1}})")
                            .arg(cursor.shakeToFind() ? QStringLiteral("true") : QStringLiteral("false"))
                            .toUtf8()));

        // One corner changes. The others keep their value, and no old spelling stays beside the new one.
        write(R"({"gestures": {"topLeft": "overview", "topRight": "none", "edgeTop": 5, "swipeDistancePx": 9999,
                               "bindings": [7, {"gesture": "swipe:3:up", "action": "overview"}]}})");
        GesturesPageController gestures(QStringLiteral("phosphor:gestures"), &store, nullptr);
        QCOMPARE(gestures.topLeft(), QStringLiteral("overview"));
        gestures.setBottomLeft(QStringLiteral("overview"));
        gestures.apply();
        const QJsonObject saved = root().value(QLatin1String("gestures")).toObject();
        QCOMPARE(saved.value(QLatin1String("hotCorners")).toObject().value(QLatin1String("topLeft")).toString(),
                 QStringLiteral("overview"));
        QCOMPARE(saved.value(QLatin1String("hotCorners")).toObject().value(QLatin1String("bottomLeft")).toString(),
                 QStringLiteral("overview"));
        QVERIFY(!saved.contains(QLatin1String("topLeft")));
        QCOMPARE(saved.value(QLatin1String("edgeTop")).toInt(), 5);
        QCOMPARE(saved.value(QLatin1String("swipeDistancePx")).toInt(), 9999);
        QCOMPARE(saved.value(QLatin1String("bindings")).toArray().size(), 2);

        write(R"({"input": {"repeatRate": "fast", "mouse": {"accelSpeed": 7, "own": 1},
                            "devices": [{"leftHanded": true}, {"matchName": "A"}, {"matchName": "B"}]}})");
        PointerPageController input(QStringLiteral("phosphor:pointer"), &store);
        input.removeDeviceOverride(0);
        input.apply();
        QCOMPARE(root(), parsed(R"({"input": {"repeatRate": "fast", "mouse": {"accelSpeed": 7, "own": 1},
                                              "devices": [{"leftHanded": true}, {"matchName": "B"}]}})"));

        // A section that is no object gets only the change, and an entry with a new name keeps its place.
        write(R"({"input": 5})");
        input.discard();
        input.addDeviceOverride(QStringLiteral("A"));
        input.apply();
        QCOMPARE(root(), parsed(R"({"input": {"devices": [{"matchName": "A"}]}})"));
        write(R"({"input": {"devices": [{"matchName": "A"}, {"leftHanded": true}, {"matchName": "B"}]}})");
        input.discard();
        input.updateDeviceOverride(0, {{QStringLiteral("matchName"), QStringLiteral("C")}});
        input.apply();
        QCOMPARE(root(), parsed(R"({"input": {"devices": [{"matchName": "C"}, {"leftHanded": true},
                                                          {"matchName": "B"}]}})"));

        // The page adds the second override of the same device last, and an override that moved is at its new place.
        write(R"({"input": {"devices": [{"matchName": "A"}, {"vendorId": "x"}, {"matchName": "B"}]}})");
        input.discard();
        input.removeDeviceOverride(0);
        input.addDeviceOverride(QStringLiteral("A"));
        input.addDeviceOverride(QStringLiteral("A"));
        input.apply();
        QStringList devices;
        for (const QJsonValue& device :
             root().value(QLatin1String("input")).toObject().value(QLatin1String("devices")).toArray()) {
            devices.append(device.toObject().value(QLatin1String("matchName")).toString(QStringLiteral("-")));
        }
        QCOMPARE(devices.join(QLatin1Char(' ')), QStringLiteral("B A - A"));

        write(R"({"display": {"vrr": 5}, "outputs": [{"scale": 2}, {"name": "DP-1", "transform": 1.4, "scale": 1},
                                                     {"name": "DP-2"}]})");
        OutputsPageController outputs(QStringLiteral("phosphor:outputs"), &store, nullptr);
        QCOMPARE(outputs.savedOutputs().size(), 2);
        QVERIFY(outputs.upsertSavedOutput(
            {{QStringLiteral("name"), QStringLiteral("DP-1")}, {QStringLiteral("scale"), 1.5}}));
        QVERIFY(outputs.removeSavedOutput(1));
        outputs.apply();
        const QJsonObject monitors = root();
        QCOMPARE(monitors.value(QLatin1String("display")), QJsonValue(QJsonObject{{QLatin1String("vrr"), 5}}));
        const QJsonArray list = monitors.value(QLatin1String("outputs")).toArray();
        QCOMPARE(list.size(), 2);
        QCOMPARE(list.at(0).toObject(), parsed(R"({"scale": 2})"));
        QCOMPARE(list.at(1).toObject().value(QLatin1String("name")).toString(), QStringLiteral("DP-1"));
        QCOMPARE(list.at(1).toObject().value(QLatin1String("scale")).toDouble(), 1.5);
        QVERIFY(!outputs.isDirty());

        // The user replaces the whole entry, so no wrong value stays in it: the compositor would take none of it.
        write(R"({"outputs": [{"name": "DP-1", "transform": 1.4, "scale": "2", "own": 1}]})");
        outputs.discard();
        QVERIFY(outputs.upsertSavedOutput({{QStringLiteral("name"), QStringLiteral("DP-1")},
                                           {QStringLiteral("scale"), 2.0},
                                           {QStringLiteral("transform"), QStringLiteral("normal")}}));
        QVERIFY(outputs.isDirty());
        outputs.apply();
        const QJsonValue entry = root().value(QLatin1String("outputs")).toArray().first();
        QCOMPARE(listEntryMistake(QLatin1StringView("outputs"), entry), QString());
        QCOMPARE(entry.toObject().value(QLatin1String("scale")).toDouble(), 2.0);
        QCOMPARE(entry.toObject().value(QLatin1String("own")).toInt(), 1);
    }

    void theMonitorPageReadsATransformAsTheCompositorDoes()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        QString error;
        const QJsonValue values[] = {1, 1.4, QStringLiteral("Flipped-90"), QStringLiteral("3"), 8, true};
        QJsonArray outputs;
        for (const QJsonValue& value : values) {
            outputs.append(QJsonObject{{QLatin1String("name"), QStringLiteral("DP-%1").arg(outputs.size())},
                                       {QLatin1String("transform"), value}});
        }
        QVERIFY(store.writeSectionArray(QStringLiteral("outputs"), outputs, error));
        OutputsPageController page(QStringLiteral("phosphor:outputs"), &store, nullptr);
        QStringList names;
        for (const QVariant& output : page.savedOutputs()) {
            names.append(output.toMap().value(QLatin1String("transform")).toString());
        }
        QCOMPARE(names.join(QLatin1Char(' ')), QStringLiteral("90 normal flipped-90 270 normal normal"));
    }

    // Without a compositor, the check of the file finds the same mistakes as the compositor.
    void theCheckWithoutTheCompositorFindsAWrongEntry()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        QString error;
        QVERIFY(store.replaceRootDirect(
            QJsonDocument::fromJson(R"({"binds": [{"combo": "Super+Foo", "action": "close"}], "own": 1})").object(),
            QStringLiteral("test"), error));
        CompatibilityPageController page(QStringLiteral("phosphor:compatibility"), &store, nullptr);
        page.validateConfig();
        QVERIFY(!page.validationValid());
        QStringList messages;
        for (const QVariant& line : page.validationDiagnostics()) {
            messages.append(line.toMap().value(QLatin1String("message")).toString());
        }
        QVERIFY2(messages.contains(QStringLiteral("in the key binding \"Super+Foo\", combo is not a key combination.")),
                 qPrintable(messages.join(QLatin1Char('\n'))));
        QVERIFY(messages.contains(QStringLiteral("Unknown setting.")));
    }

    void aSavedPageSendsNothing()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString socketPath = dir.filePath(QStringLiteral("phosphor.sock"));
        QLocalServer server;
        QVERIFY2(server.listen(socketPath), qPrintable(server.errorString()));
        QByteArray received;
        connect(&server, &QLocalServer::newConnection, &server, [&server, &received] {
            QLocalSocket* const peer = server.nextPendingConnection();
            connect(peer, &QLocalSocket::readyRead, peer, [peer, &received] {
                received += peer->readAll();
            });
        });
        PhosphorIpcBridge ipc(socketPath);
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        OutputsPageController outputs(QStringLiteral("phosphor:outputs"), &store, &ipc);
        EffectsPageController effects(QStringLiteral("phosphor:effects"), &store, &ipc);
        AccessibilityPageController accessibility(QStringLiteral("phosphor:accessibility"), &store);
        PointerLookDomain cursor(&store, &ipc);
        ipc.start();
        QTRY_VERIFY(ipc.isConnected());
        QTRY_VERIFY(!received.isEmpty());
        QTest::qWait(300); // The pages ask for the state after the connection.
        received.clear();

        outputs.setVrrMode(QStringLiteral("on"));
        outputs.setAllowTearing(true);
        effects.setBlurRadiusPx(24);
        effects.setWobblyEnabled(true);
        accessibility.setZoomFactor(2.0);
        accessibility.setColorFilter(QStringLiteral("grayscale"));
        cursor.setSize(40);
        for (PhosphorControl::StagingDomain* const page :
             std::initializer_list<PhosphorControl::StagingDomain*>{&outputs, &effects, &accessibility, &cursor}) {
            QVERIFY(page->isDirty());
            page->apply();
            QVERIFY(!page->isDirty());
        }
        QTest::qWait(300);
        QCOMPARE(received, QByteArray());
        ipc.stop();
    }

    /// A page and another program change different settings at the same time.
    void aSaveKeepsWhatAnotherProgramSets()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString configPath = dir.filePath(QStringLiteral("config.json"));
        const QString socketPath = dir.filePath(QStringLiteral("phosphor.sock"));
        {
            QFile file(configPath);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write(R"({"own": 1})");
        }
        // The path of a Wayland socket is short, and the folder of the test run can be deep.
        const QByteArray runtime = qgetenv("XDG_RUNTIME_DIR");
        qputenv("XDG_RUNTIME_DIR", dir.path().toUtf8());
        const auto restore = qScopeGuard([&runtime] {
            qputenv("XDG_RUNTIME_DIR", runtime);
        });
        Compositor compositor;
        QVERIFY(compositor.init(std::make_unique<HeadlessBackend>()));
        PhosphorConfigManager manager(configPath);
        QVERIFY(manager.reload());
        PhosphorIpc::IpcRouter router;
        ConfigIpcTarget target(&manager, &compositor, nullptr, nullptr, &router);
        QVERIFY(router.registerTarget(QStringLiteral("config"), &target));
        QVERIFY(router.start(socketPath));
        const std::unique_ptr<ConfigFileWatcher> watcher = follow(manager, target);
        PhosphorIpcBridge ipc(socketPath);
        PhosphorConfigStore store(configPath);
        PointerLookDomain cursor(&store, &ipc);
        ipc.start();
        QTRY_VERIFY(ipc.isConnected());

        cursor.setSize(40);
        QVERIFY(target.set(QStringLiteral("effects.blurRadiusPx"), 7));
        cursor.apply();
        QVERIFY(target.set(QStringLiteral("effects.wobblyEnabled"), true));
        QTRY_COMPARE(compositor.input().cursorConfig().size, 40);
        QCOMPARE(compositor.effectsConfig().blurRadiusPx, std::uint16_t{7});
        QVERIFY(compositor.effectsConfig().wobblyEnabled);
        QJsonObject root;
        QString error;
        QVERIFY(store.readRoot(root, error));
        QCOMPARE(root.value(QLatin1String("own")).toInt(), 1);
        QCOMPARE(root.value(QLatin1String("cursor")).toObject().value(QLatin1String("size")).toInt(), 40);
        const QJsonObject effects = root.value(QLatin1String("effects")).toObject();
        QCOMPARE(effects.value(QLatin1String("blurRadiusPx")).toInt(), 7);
        QCOMPARE(effects.value(QLatin1String("wobblyEnabled")).toBool(), true);
        ipc.stop();
        router.stop();
        router.unregisterTarget(QStringLiteral("config"), &target);
    }

    void testConfigStorePreservesUnrelatedSections()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString cfgPath = dir.filePath(QStringLiteral("config.json"));

        // Seed config with an unrelated xwayland section.
        {
            QFile f(cfgPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QJsonObject root;
            root.insert(QStringLiteral("xwayland"), QJsonObject{{QStringLiteral("enabled"), false}});
            f.write(QJsonDocument(root).toJson());
        }

        PhosphorConfigStore store(cfgPath);
        QString err;
        QVERIFY(store.writeSectionObject(QStringLiteral("input"),
                                         QJsonObject{{QStringLiteral("focusPolicy"), QStringLiteral("sloppy")}}, err));
        QVERIFY(err.isEmpty());

        QJsonObject root;
        QVERIFY(store.readRoot(root, err));
        QCOMPARE(root.value(QLatin1String("xwayland")).toObject().value(QLatin1String("enabled")).toBool(true), false);
        QCOMPARE(root.value(QLatin1String("input")).toObject().value(QLatin1String("focusPolicy")).toString(),
                 QStringLiteral("sloppy"));
    }

    void testConfigStoreRefusesWriteOnCorruptJson()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString cfgPath = dir.filePath(QStringLiteral("config.json"));
        const QByteArray broken = "{ not valid json";
        {
            QFile f(cfgPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(broken);
        }

        PhosphorConfigStore store(cfgPath);
        QJsonObject root;
        QString err;
        QVERIFY(!store.readRoot(root, err));
        QVERIFY(!err.isEmpty());

        QVERIFY(!store.writeSectionObject(QStringLiteral("input"),
                                          QJsonObject{{QStringLiteral("focusPolicy"), QStringLiteral("click")}}, err));

        // Controller apply and discard must both fail cleanly without overwriting the file.
        FocusPageController input(QStringLiteral("phosphor:focus"), &store);
        input.setFocusPolicy(QStringLiteral("sloppy"));
        QSignalSpy applySpy(&input, &FocusPageController::applyResult);
        input.apply();
        QCOMPARE(applySpy.count(), 1);
        QCOMPARE(applySpy.first().first().toBool(), false);
        QVERIFY(!applySpy.first().at(1).toString().isEmpty());

        QSignalSpy discardSpy(&input, &FocusPageController::discardResult);
        input.discard();
        QCOMPARE(discardSpy.count(), 1);
        QCOMPARE(discardSpy.first().first().toBool(), false);

        QFile f(cfgPath);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), broken);
    }

    /// One control of the page Pointer has two keys of the file, or a code in place of a word.
    void thePointerPageJoinsKeys()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("config.json"));
        PhosphorConfigStore store(path);
        QString error;
        const auto section = [&](QLatin1StringView device) {
            QJsonObject input;
            return store.readSectionObject(QStringLiteral("input"), input, error) ? input.value(device).toObject()
                                                                                  : QJsonObject();
        };
        PointerPageController pointer(QStringLiteral("phosphor:pointer"), &store);
        QCOMPARE(pointer.mouseScrollWith(), QStringLiteral("none"));
        QCOMPARE(pointer.trackpointScrollWith(), QStringLiteral("middle"));
        QCOMPARE(pointer.touchpadTapDrag(), QStringLiteral("on"));
        QCOMPARE(pointer.defaults().value(QStringLiteral("trackpointScrollWith")).toString(), QStringLiteral("middle"));
        QCOMPARE(pointer.defaults().value(QStringLiteral("touchpadTapToClick")).toBool(), true);

        pointer.setMouseScrollWith(QStringLiteral("back"));
        pointer.setTrackpointScrollWith(QStringLiteral("none"));
        pointer.setTouchpadTapDrag(QStringLiteral("lock"));
        pointer.apply();
        QCOMPARE(section(QLatin1StringView("mouse")),
                 (QJsonObject{{QLatin1String("scrollMethod"), QStringLiteral("on-button-down")},
                              {QLatin1String("scrollButton"), 275}}));
        QCOMPARE(section(QLatin1StringView("trackpoint")), (QJsonObject{{QLatin1String("scrollButton"), 0}}));
        QCOMPARE(section(QLatin1StringView("touchpad")), (QJsonObject{{QLatin1String("tapDragLock"), true}}));
        PhosphorConfigManager manager(path);
        QVERIFY(manager.reload());
        QCOMPARE(manager.data().inputDevices.mouse.scrollMethod, ScrollMethod::OnButtonDown);
        QCOMPARE(manager.data().inputDevices.trackpoint.scrollButton, 0u);

        pointer.setMouseScrollWith(QStringLiteral("none"));
        pointer.setTouchpadTapDrag(QStringLiteral("off"));
        pointer.apply();
        QVERIFY(manager.reload());
        QCOMPARE(manager.data().inputDevices.mouse.scrollMethod, ScrollMethod::None);
        QVERIFY(!manager.data().inputDevices.touchpad.tapAndDrag);
        QVERIFY(!manager.data().inputDevices.touchpad.tapDragLock);

        // The side buttons have two codes each, and the file can have what the page does not offer.
        const QList<std::pair<QByteArray, QString>> files{
            {R"({"scrollMethod": "on-button-down", "scrollButton": 278})", QStringLiteral("back")},
            {R"({"scrollMethod": "on-button-down", "scrollButton": 277})", QStringLiteral("forward")},
            {R"({"scrollMethod": "on-button-down", "scrollButton": 280})", QStringLiteral("280")},
            {R"({"scrollMethod": "on-button-down"})", QStringLiteral("default")},
            {R"({"scrollMethod": "edge", "scrollButton": 274})", QStringLiteral("edge")},
        };
        for (const auto& [mouse, shown] : files) {
            QVERIFY(store.writeSectionObject(
                QStringLiteral("input"), {{QLatin1String("mouse"), QJsonDocument::fromJson(mouse).object()}}, error));
            pointer.discard();
            QCOMPARE(pointer.mouseScrollWith(), shown);
            // The same word again changes nothing, and neither does a word that the page does not offer.
            pointer.setMouseScrollWith(shown);
            pointer.setTrackpointScrollWith(QStringLiteral("280"));
            pointer.setTouchpadTapDrag(pointer.touchpadTapDrag());
            QVERIFY(!pointer.isDirty());
        }
    }

    void testPageControllersStageApplyDiscardReset()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString cfgPath = dir.filePath(QStringLiteral("config.json"));
        PhosphorConfigStore store(cfgPath);

        // Outputs defaults & bounds match compositor ColorState / OutputsIpcTarget.
        OutputsPageController outputs(QStringLiteral("phosphor:outputs"), &store, nullptr);
        QCOMPARE(outputs.sdrBrightnessNits(), 200.0);
        QCOMPARE(outputs.minSdrBrightnessNits(), 80);
        QCOMPARE(outputs.maxSdrBrightnessNits(), 600);
        outputs.setSdrBrightnessNits(10.0);
        QCOMPARE(outputs.sdrBrightnessNits(), 80.0);
        outputs.setSdrBrightnessNits(900.0);
        QCOMPARE(outputs.sdrBrightnessNits(), 600.0);

        // Input page controller defaults & focus-policy alias normalization.
        FocusPageController input(QStringLiteral("phosphor:focus"), &store);
        QVERIFY(!input.isDirty());
        QVERIFY(input.supportsReset());
        input.setFocusPolicy(QStringLiteral("follow_mouse"));
        QCOMPARE(input.focusPolicy(), QStringLiteral("follow-mouse"));
        QVERIFY(input.isDirty());

        QSignalSpy inputApplySpy(&input, &FocusPageController::applyResult);
        input.apply();
        QCOMPARE(inputApplySpy.count(), 1);
        QCOMPARE(inputApplySpy.first().first().toBool(), true);
        QVERIFY(!input.isDirty());

        // Reload in PhosphorConfigManager to verify schema compatibility.
        PhosphorConfigManager mgr(cfgPath);
        QVERIFY(mgr.reload());
        QCOMPARE(mgr.data().focusPolicy, FocusPolicy::FollowMouse);

        // Discard restores saved state.
        input.setFocusPolicy(QStringLiteral("click"));
        QVERIFY(input.isDirty());
        QSignalSpy inputDiscardSpy(&input, &FocusPageController::discardResult);
        input.discard();
        QCOMPARE(inputDiscardSpy.count(), 1);
        QCOMPARE(inputDiscardSpy.first().first().toBool(), true);
        QVERIFY(!input.isDirty());
        QCOMPARE(input.focusPolicy(), QStringLiteral("follow-mouse"));

        // Reset stages factory defaults.
        input.resetToDefaults();
        QVERIFY(input.isDirty());
        QCOMPARE(input.focusPolicy(), QStringLiteral("click"));

        // The pages Focus and Pointer have the same section of the file, and each saves its own settings.
        PointerPageController pointer(QStringLiteral("phosphor:pointer"), &store);
        QVERIFY(!pointer.isDirty());
        QVERIFY(pointer.supportsReset());
        input.setWarpMouseToFocus(true);
        input.setFocusFollowsMouseDelayMs(150);
        pointer.setMiddleClickPaste(false);
        input.setFocusStealingPrevention(QStringLiteral("high"));
        pointer.setMouseAccelProfile(QStringLiteral("flat"));
        pointer.setMouseNaturalScroll(true);
        pointer.setTouchpadTapToClick(false);
        pointer.setTouchpadClickMethod(QStringLiteral("clickfinger"));
        pointer.setTabletOutputName(QStringLiteral("DP-1"));
        pointer.setTabletRotationDegrees(90);
        pointer.setTabletAreaX(40);
        pointer.setTabletAreaWidth(80); // Only 60 percent is left.
        QCOMPARE(pointer.tabletAreaWidth(), 60);
        pointer.setTabletAreaHeight(50);
        pointer.addDeviceOverride(QStringLiteral("Logitech"));
        pointer.updateDeviceOverride(0, QVariantMap{{QStringLiteral("naturalScroll"), true}});
        QVERIFY(input.isDirty());
        QVERIFY(pointer.isDirty());
        inputApplySpy.clear();
        input.apply();
        QCOMPARE(inputApplySpy.count(), 1);
        QCOMPARE(inputApplySpy.first().first().toBool(), true);
        pointer.apply();
        QVERIFY(!pointer.isDirty());
        QVERIFY(mgr.reload());
        QCOMPARE(mgr.data().focus.warpMouseToFocus, true);
        QCOMPARE(mgr.data().focus.focusFollowsMouseDelayMs, 150u);
        QCOMPARE(mgr.data().focus.middleClickPaste, false);
        QCOMPARE(mgr.data().focus.focusStealingPrevention, FocusStealingPrevention::High);
        QCOMPARE(mgr.data().inputDevices.tablet.regionX, 0.4);
        QCOMPARE(mgr.data().inputDevices.tablet.regionW, 0.6);
        QCOMPARE(mgr.data().inputDevices.tablet.regionH, 0.5);
        QCOMPARE(mgr.data().inputDevices.mouse.accelProfile, AccelProfile::Flat);
        QCOMPARE(mgr.data().inputDevices.touchpad.clickMethod, ClickMethod::Clickfinger);
        QCOMPARE(mgr.data().inputDevices.overrides.size(), std::size_t{1});

        PointerLookDomain cursorCtrl(&store);
        QVERIFY(!cursorCtrl.isDirty());
        QCOMPARE(cursorCtrl.size(), 24);
        cursorCtrl.setTheme(QStringLiteral("Breeze"));
        cursorCtrl.setSize(200); // clamps to 96
        QCOMPARE(cursorCtrl.size(), 96);
        cursorCtrl.setSize(32);
        cursorCtrl.setHideWhenTyping(true);
        cursorCtrl.setHideAfterInactiveMs(3000);
        cursorCtrl.setHardwarePolicy(QStringLiteral("software"));
        cursorCtrl.setShakeToFind(true);
        QVERIFY(cursorCtrl.isDirty());
        QSignalSpy cursorApplySpy(&cursorCtrl, &PointerLookDomain::applyResult);
        cursorCtrl.apply();
        QCOMPARE(cursorApplySpy.count(), 1);
        QCOMPARE(cursorApplySpy.first().first().toBool(), true);
        QVERIFY(!cursorCtrl.isDirty());
        QVERIFY(mgr.reload());
        QCOMPARE(QString::fromStdString(mgr.data().cursor.theme), QStringLiteral("Breeze"));
        QCOMPARE(mgr.data().cursor.size, 32);
        QCOMPARE(mgr.data().cursor.hideWhenTyping, true);
        QCOMPARE(mgr.data().cursor.hideAfterInactiveMs, 3000u);
        QCOMPARE(mgr.data().cursor.hardwarePolicy, HardwareCursorPolicy::ForceSoftware);
        QCOMPARE(mgr.data().cursor.shakeToFind, true);

        // PointerLookDomain discard, resetToDefaults, sparse theme removal & unknown-key preservation.
        {
            QJsonObject curObj;
            QString curErr;
            QVERIFY(store.readSectionObject(QStringLiteral("cursor"), curObj, curErr));
            curObj.insert(QLatin1String("customExtra"), QStringLiteral("preserve-me"));
            QVERIFY(store.writeSectionObject(QStringLiteral("cursor"), curObj, curErr));
        }
        cursorCtrl.setTheme(QStringLiteral("Other"));
        QVERIFY(cursorCtrl.isDirty());
        QSignalSpy cursorDiscardSpy(&cursorCtrl, &PointerLookDomain::discardResult);
        cursorCtrl.discard();
        QCOMPARE(cursorDiscardSpy.count(), 1);
        QCOMPARE(cursorDiscardSpy.first().first().toBool(), true);
        QCOMPARE(cursorCtrl.theme(), QStringLiteral("Breeze"));
        cursorCtrl.resetToDefaults();
        QVERIFY(cursorCtrl.isDirty());
        QCOMPARE(cursorCtrl.theme(), QString());
        cursorCtrl.apply();
        {
            QJsonObject curObj;
            QString curErr;
            QVERIFY(store.readSectionObject(QStringLiteral("cursor"), curObj, curErr));
            QVERIFY(!curObj.contains(QLatin1String("theme")));
            QCOMPARE(curObj.value(QLatin1String("customExtra")).toString(), QStringLiteral("preserve-me"));
        }

        // Enum alias parity, float-epsilon dirty, and deviceOverridesChanged
        // isolation.
        {
            QTemporaryDir aliasDir;
            QVERIFY(aliasDir.isValid());
            const QString aliasCfg = aliasDir.filePath(QStringLiteral("alias.json"));
            QFile f(aliasCfg);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(R"json({
                "input": {
                    "focusStealingPrevention": "normal",
                    "mouse": { "scrollMethod": "button", "scrollButton": 704 },
                    "touchpad": { "scrollMethod": "2fg", "clickMethod": "click-finger", "sendEventsMode": "off" },
                    "tablet": { "calibrationMatrix": [1, 0, 0, 0, 1, 0], "rotationDegrees": 360 },
                    "devices": [
                        { "vendorId": -1 },
                        { "vendorId": 100000 }
                    ]
                }
            })json");
            f.close();

            PhosphorConfigManager aliasMgr(aliasCfg);
            QVERIFY(aliasMgr.reload());
            QCOMPARE(aliasMgr.data().inputDevices.tablet.rotationDegrees, 0);
            QCOMPARE(aliasMgr.data().inputDevices.overrides.size(), std::size_t{0});

            PhosphorConfigStore aliasStore(aliasCfg);
            PointerPageController aliasCtrl(QStringLiteral("phosphor:pointer"), &aliasStore);
            QCOMPARE(aliasCtrl.tabletRotationDegrees(), 0);
            QCOMPARE(aliasCtrl.deviceOverrides().size(), 0);
            QCOMPARE(FocusPageController(QStringLiteral("phosphor:focus"), &aliasStore).focusStealingPrevention(),
                     QStringLiteral("medium"));
            QCOMPARE(aliasCtrl.mouseScrollMethod(), QStringLiteral("on-button-down"));
            QCOMPARE(aliasCtrl.mouseScrollButton(), 704);
            QCOMPARE(aliasCtrl.touchpadScrollMethod(), QStringLiteral("two-finger"));
            QCOMPARE(aliasCtrl.touchpadClickMethod(), QStringLiteral("clickfinger"));
            QCOMPARE(aliasCtrl.touchpadSendEventsMode(), QStringLiteral("disabled"));

            // Float-epsilon dirty check + deviceOverridesChanged must NOT emit on unrelated edits.
            QSignalSpy overridesSpy(&aliasCtrl, &PointerPageController::deviceOverridesChanged);
            aliasCtrl.setTabletPressureMin(0.1);
            QVERIFY(aliasCtrl.isDirty());
            aliasCtrl.setTabletPressureMin(0.0);
            QVERIFY(!aliasCtrl.isDirty());
            QCOMPARE(overridesSpy.count(), 0);

            // Editing tablet preserves unknown calibrationMatrix and keeps untouched trackpoint/touch sparse.
            aliasCtrl.setTabletLeftHanded(true);
            aliasCtrl.apply();
            QJsonObject writtenInput;
            QString aliasErr;
            QVERIFY(aliasStore.readSectionObject(QStringLiteral("input"), writtenInput, aliasErr));
            QCOMPARE(writtenInput.value(QLatin1String("tablet"))
                         .toObject()
                         .value(QLatin1String("calibrationMatrix"))
                         .toArray()
                         .size(),
                     6);
            QVERIFY(!writtenInput.contains(QLatin1String("trackpoint")));
            QVERIFY(!writtenInput.contains(QLatin1String("touch")));
        }

        // Decorations page controller defaults, modes, and cornerRadii override handling.
        DecorationsPageController deco(QStringLiteral("phosphor:decorations"), &store);
        QVERIFY(!deco.isDirty());
        QCOMPARE(deco.decorationMode(), QStringLiteral("server"));
        QCOMPARE(deco.titleBarHeight(), 36);
        QCOMPARE(deco.borderWidth(), 1);
        QCOMPARE(deco.cornerRadius(), 14);
        QCOMPARE(deco.shadowEnabled(), true);

        deco.setDecorationMode(QStringLiteral("client-side"));
        QCOMPARE(deco.decorationMode(), QStringLiteral("client"));
        deco.setDecorationMode(QStringLiteral("auto"));
        QCOMPARE(deco.decorationMode(), QStringLiteral("auto"));
        deco.setDecorationMode(QStringLiteral("client"));
        deco.setTitleBarHeight(32);
        deco.setBorderWidth(4);
        deco.setCornerRadius(10);
        deco.setShadowEnabled(false);
        deco.setBorderPack(QStringLiteral("border-rgb"));
        QVERIFY(deco.isDirty());
        QSignalSpy decoApplySpy(&deco, &DecorationsPageController::applyResult);
        deco.apply();
        QCOMPARE(decoApplySpy.count(), 1);
        QCOMPARE(decoApplySpy.first().first().toBool(), true);
        QVERIFY(!deco.isDirty());

        QVERIFY(mgr.reload());
        QCOMPARE(mgr.data().decorationMode, DecorationMode::ClientSide);
        QCOMPARE(mgr.data().decorationStyle.titleBarHeight, 32);
        QCOMPARE(mgr.data().decorationStyle.borderWidth, 4);
        QCOMPARE(mgr.data().decorationStyle.cornerRadii[0], std::uint16_t{10});
        QCOMPARE(mgr.data().decorationStyle.shadowEnabled, false);
        QCOMPARE(mgr.data().borderPackId, QStringLiteral("border-rgb"));

        // Per-corner cornerRadii in config.json is read and cleared once cornerRadius is edited.
        {
            QJsonObject decObj;
            QString err;
            QVERIFY(store.readSectionObject(QStringLiteral("decorations"), decObj, err));
            decObj.insert(QLatin1String("cornerRadii"), QJsonArray{20, 20, 20, 20});
            QVERIFY(store.writeSectionObject(QStringLiteral("decorations"), decObj, err));
        }
        DecorationsPageController decoRadii(QStringLiteral("phosphor:decorations"), &store);
        QCOMPARE(decoRadii.cornerRadius(), 20);
        decoRadii.setCornerRadius(8);
        decoRadii.apply();
        QVERIFY(mgr.reload());
        QCOMPARE(mgr.data().decorationStyle.cornerRadii[0], std::uint16_t{8});

        // Binds page controller validation, quoted args, unique IDs, and extra-key preservation.
        {
            QString err;
            QJsonObject existingBind;
            existingBind.insert(QLatin1String("id"), QStringLiteral("bind-1"));
            existingBind.insert(QLatin1String("combo"), QStringLiteral("Super+Return"));
            existingBind.insert(QLatin1String("command"),
                                QJsonArray{QStringLiteral("afterglow"), QStringLiteral("--title"),
                                           QStringLiteral("my \"terminal\""), QStringLiteral("a\\b")});
            existingBind.insert(QLatin1String("customMeta"), QStringLiteral("keep-me"));
            QVERIFY(store.writeSectionArray(QStringLiteral("binds"), QJsonArray{existingBind}, err));
        }

        BindsPageController binds(QStringLiteral("phosphor:binds"), &store, nullptr);
        QVERIFY(!binds.isDirty());
        QCOMPARE(binds.binds().size(), 1);
        QVERIFY(!binds.addBind(QString(), QStringLiteral("afterglow")));
        QVERIFY(!binds.addBind(QStringLiteral("NotAMod+Return"), QStringLiteral("afterglow")));
        QVERIFY(!binds.addBind(QStringLiteral("Super+"), QStringLiteral("afterglow")));
        QVERIFY(!binds.addBind(QStringLiteral("Super+Foo"), QStringLiteral("afterglow")));
        QVERIFY(!binds.addBind(QStringLiteral("Super+A"), QStringLiteral("\"\"")));
        QVERIFY(binds.addBind(QStringLiteral("Super+E"), QStringLiteral("afterglow --title \"two words\"")));
        QCOMPARE(binds.binds().size(), 2);
        QCOMPARE(binds.binds().at(1).toMap().value(QLatin1String("id")).toString(), QStringLiteral("bind-2"));
        // Removing bind-1 and adding another bind must not collide with bind-2.
        QVERIFY(binds.removeBind(0));
        QVERIFY(binds.addBind(QStringLiteral("Super+Q"), QStringLiteral("afterglow")));
        QCOMPARE(binds.binds().at(1).toMap().value(QLatin1String("id")).toString(), QStringLiteral("bind-1"));

        // Restore bind-1 via discard and re-apply after adding a second bind to check extra-key & arg preservation.
        binds.discard();
        QCOMPARE(binds.binds().size(), 1);
        QVERIFY(binds.addBind(QStringLiteral("Super+E"), QStringLiteral("afterglow --title \"two words\"")));
        QSignalSpy bindsApplySpy(&binds, &BindsPageController::applyResult);
        binds.apply();
        QCOMPARE(bindsApplySpy.count(), 1);
        QCOMPARE(bindsApplySpy.first().first().toBool(), true);
        QVERIFY(!binds.isDirty());

        QJsonArray writtenBinds;
        QString err;
        QVERIFY(store.readSectionArray(QStringLiteral("binds"), writtenBinds, err));
        QCOMPARE(writtenBinds.size(), 2);
        QCOMPARE(writtenBinds.at(0).toObject().value(QLatin1String("customMeta")).toString(),
                 QStringLiteral("keep-me"));
        QCOMPARE(writtenBinds.at(0).toObject().value(QLatin1String("command")).toArray().at(2).toString(),
                 QStringLiteral("my \"terminal\""));
        QCOMPARE(writtenBinds.at(0).toObject().value(QLatin1String("command")).toArray().at(3).toString(),
                 QStringLiteral("a\\b"));
        QCOMPARE(writtenBinds.at(1).toObject().value(QLatin1String("command")).toArray().at(2).toString(),
                 QStringLiteral("two words"));

        QVERIFY(mgr.reload());
        QCOMPARE(mgr.data().binds.size(), std::size_t{2});
        QCOMPARE(QString::fromStdString(mgr.data().binds[0].combo), QStringLiteral("Super+Return"));

        // Extended Tier 2B BindsPageController: actions, flags, submap, switches, validation, and key recorder.
        QVERIFY(!binds.availableActions().isEmpty());
        // The module and the compositor accept each action that the page offers. Else a load drops the key.
        QStringList offered{QStringLiteral("layout-mode off"), QStringLiteral("layout-mode floating")};
        const QVariantList options = BindsPageController::actionOptions();
        for (const QVariant& option : options) {
            offered.append(option.toMap().value(QStringLiteral("value")).toString());
        }
        // The texts and the order that the user sees.
        QStringList shown;
        for (const QVariant& option : options) {
            const QVariantMap map = option.toMap();
            shown.append(map.value(QStringLiteral("text")).toString() + QStringLiteral(" = ")
                         + map.value(QStringLiteral("value")).toString());
        }
        const QStringList expected{
            QStringLiteral("Close focused window = close"),
            QStringLiteral("Toggle maximize = maximize"),
            QStringLiteral("Toggle fullscreen = fullscreen"),
            QStringLiteral("Minimize window = minimize"),
            QStringLiteral("Toggle floating = toggle-floating"),
            QStringLiteral("Next workspace = workspace-next"),
            QStringLiteral("Previous workspace = workspace-prev"),
            QStringLiteral("Workspace 1 = workspace 1"),
            QStringLiteral("Workspace 2 = workspace 2"),
            QStringLiteral("Workspace 3 = workspace 3"),
            QStringLiteral("Workspace 4 = workspace 4"),
            QStringLiteral("Move window to workspace 1 = move-to-workspace 1"),
            QStringLiteral("Move window to workspace 2 = move-to-workspace 2"),
            QStringLiteral("Move window to workspace 3 = move-to-workspace 3"),
            QStringLiteral("Move window to workspace 4 = move-to-workspace 4"),
            QStringLiteral("Move window to next workspace = move-to-workspace-next"),
            QStringLiteral("Move window to previous workspace = move-to-workspace-prev"),
            QStringLiteral("Focus last used window = focus-last"),
            QStringLiteral("Switch windows = switch-windows"),
            QStringLiteral("Switch windows backward = switch-windows-prev"),
            QStringLiteral("Switch windows of the app = switch-app-windows"),
            QStringLiteral("Switch windows of the app backward = switch-app-windows-prev"),
            QStringLiteral("Focus next window = focus-next"),
            QStringLiteral("Focus previous window = focus-prev"),
            QStringLiteral("Focus desktop = focus-desktop"),
            QStringLiteral("Toggle overview = overview"),
            QStringLiteral("Cycle workspace layout mode = layout-mode-next"),
            QStringLiteral("Create window tab group = tab-group-create"),
            QStringLiteral("Next tab in group = tab-group-next"),
            QStringLiteral("Previous tab in group = tab-group-prev"),
            QStringLiteral("Ungroup active window = tab-group-ungroup"),
            QStringLiteral("Clear active tag view = tag-clear"),
            QStringLiteral("Toggle live PiP portal = toggle-pip"),
            QStringLiteral("Toggle capture privacy = toggle-private"),
            QStringLiteral("Focus window left = focus-left"),
            QStringLiteral("Focus window right = focus-right"),
            QStringLiteral("Focus window up = focus-up"),
            QStringLiteral("Focus window down = focus-down"),
            QStringLiteral("Zoom in = zoom-in"),
            QStringLiteral("Zoom out = zoom-out"),
            QStringLiteral("Reset zoom = zoom-reset"),
            QStringLiteral("Next keyboard layout = layout-next"),
            QStringLiteral("Lock session = lock"),
            QStringLiteral("Reload configuration = reload-config"),
            QStringLiteral("Reset active submap = submap-reset"),
            QStringLiteral("Quit compositor = quit"),
        };
        QCOMPARE(shown, expected);
        for (const QString& action : std::as_const(offered)) {
            QVERIFY2(BindsPageController::isValidCompositorAction(action), qPrintable(action));
            QVERIFY2(isValidCompositorAction(action.toStdString()), qPrintable(action));
        }
        QCOMPARE(binds.formatRecordedKey(Qt::Key_Return, Qt::MetaModifier), QStringLiteral("Super+Return"));
        QCOMPARE(binds.formatRecordedKey(Qt::Key_Left, Qt::ControlModifier | Qt::AltModifier),
                 QStringLiteral("Ctrl+Alt+Left"));
        QCOMPARE(binds.formatRecordedKey(Qt::Key_Exclam, Qt::MetaModifier | Qt::ShiftModifier),
                 QStringLiteral("Super+Shift+exclam"));
        QCOMPARE(binds.formatRecordedKey(Qt::Key_AsciiTilde, Qt::MetaModifier | Qt::ShiftModifier),
                 QStringLiteral("Super+Shift+asciitilde"));
        QCOMPARE(binds.formatRecordedKey(Qt::Key_Shift, Qt::ShiftModifier), QString());
        for (const auto& [key, name] : {std::pair{Qt::Key_MediaPlay, "XF86AudioPlay"},
                                        {Qt::Key_MediaPause, "XF86AudioPause"},
                                        {Qt::Key_MediaStop, "XF86AudioStop"},
                                        {Qt::Key_MediaNext, "XF86AudioNext"},
                                        {Qt::Key_MediaPrevious, "XF86AudioPrev"}}) {
            QCOMPARE(binds.formatRecordedKey(key, Qt::NoModifier), QString::fromLatin1(name));
        }

        // Reject invalid action, submap, multi-modifier-only trigger, and non-strict mouse/workspace numbers.
        QVERIFY(!binds.addBindEx({
            {QStringLiteral("combo"), QStringLiteral("Super+X")},
            {QStringLiteral("action"), QStringLiteral("no-such-action")},
        }));
        QVERIFY(!binds.addBindEx({
            {QStringLiteral("combo"), QStringLiteral("Super+Alt")},
            {QStringLiteral("action"), QStringLiteral("close")},
        }));
        // Lone modifier-tap triggers (e.g. "Super", "Super_L") are valid, while modifier+modifier keysyms are rejected.
        QVERIFY(binds.addBindEx({
            {QStringLiteral("combo"), QStringLiteral("Super")},
            {QStringLiteral("action"), QStringLiteral("overview")},
        }));
        QVERIFY(binds.removeBind(static_cast<int>(binds.binds().size()) - 1));
        QVERIFY(binds.addBindEx({
            {QStringLiteral("combo"), QStringLiteral("Super_L")},
            {QStringLiteral("action"), QStringLiteral("overview")},
        }));
        QVERIFY(binds.removeBind(static_cast<int>(binds.binds().size()) - 1));
        QVERIFY(!binds.addBindEx({
            {QStringLiteral("combo"), QStringLiteral("Super+Super_L")},
            {QStringLiteral("action"), QStringLiteral("overview")},
        }));
        QVERIFY(!binds.addBindEx({
            {QStringLiteral("combo"), QStringLiteral("Ctrl+Alt_L")},
            {QStringLiteral("action"), QStringLiteral("overview")},
        }));
        QVERIFY(!binds.addBindEx({
            {QStringLiteral("combo"), QStringLiteral("Super+X")},
            {QStringLiteral("action"), QStringLiteral("workspace +1")},
        }));
        QVERIFY(!binds.addBindEx({
            {QStringLiteral("combo"), QStringLiteral("Super+X")},
            {QStringLiteral("action"), QStringLiteral("workspace 001")},
        }));
        QVERIFY(!binds.addBindEx({
            {QStringLiteral("combo"), QStringLiteral("Super+X")},
            {QStringLiteral("action"), QStringLiteral("close")},
            {QStringLiteral("submap"), QStringLiteral("reset")},
        }));
        QVERIFY(!binds.addBindEx({
            {QStringLiteral("combo"), QStringLiteral("Super+Mouse:999")},
            {QStringLiteral("action"), QStringLiteral("close")},
        }));
        QVERIFY(!binds.addBindEx({
            {QStringLiteral("combo"), QStringLiteral("Super+Mouse:+272")},
            {QStringLiteral("action"), QStringLiteral("close")},
        }));

        // Preserve top-level "switches" section across BindsPageController::apply().
        {
            QJsonObject swObj;
            swObj.insert(QLatin1String("switch"), QStringLiteral("lid-close"));
            swObj.insert(QLatin1String("action"), QStringLiteral("lock"));
            QVERIFY(store.writeSectionArray(QStringLiteral("switches"), QJsonArray{swObj}, err));
        }

        QVERIFY(binds.addBindEx({
            {QStringLiteral("combo"), QStringLiteral("Super+WheelUp")},
            {QStringLiteral("action"), QStringLiteral("zoom-in")},
            {QStringLiteral("command"), QStringLiteral("\"\"")},
            {QStringLiteral("submap"), QStringLiteral("resize")},
            {QStringLiteral("allowWhenLocked"), true},
            {QStringLiteral("repeat"), true},
            {QStringLiteral("onRelease"), false},
            {QStringLiteral("inhibitBypass"), true},
        }));
        QCOMPARE(binds.binds().at(2).toMap().value(QLatin1String("command")).toString(), QString());
        QVERIFY(binds.addBindEx({
            {QStringLiteral("combo"), QStringLiteral("lid-close")},
            {QStringLiteral("action"), QStringLiteral("lock")},
            {QStringLiteral("allowWhenLocked"), true},
        }));
        binds.apply();

        // Sparse persistence: false flags and empty command omitted, top-level switches preserved.
        QJsonArray persistedBinds;
        QJsonArray persistedSwitches;
        QVERIFY(store.readSectionArray(QStringLiteral("binds"), persistedBinds, err));
        QVERIFY(store.readSectionArray(QStringLiteral("switches"), persistedSwitches, err));
        QCOMPARE(persistedSwitches.size(), 1);
        QVERIFY(!persistedBinds.at(2).toObject().contains(QLatin1String("onRelease")));
        QVERIFY(!persistedBinds.at(2).toObject().contains(QLatin1String("command")));
        QVERIFY(!persistedBinds.at(3).toObject().contains(QLatin1String("submap")));

        BindsPageController bindsReloaded(QStringLiteral("phosphor:binds"), &store, nullptr);
        QCOMPARE(bindsReloaded.binds().size(), 4);
        const QVariantMap wheelMap = bindsReloaded.binds().at(2).toMap();
        QCOMPARE(wheelMap.value(QLatin1String("combo")).toString(), QStringLiteral("Super+WheelUp"));
        QCOMPARE(wheelMap.value(QLatin1String("action")).toString(), QStringLiteral("zoom-in"));
        QCOMPARE(wheelMap.value(QLatin1String("submap")).toString(), QStringLiteral("resize"));
        QCOMPARE(wheelMap.value(QLatin1String("allowWhenLocked")).toBool(), true);
        QCOMPARE(wheelMap.value(QLatin1String("repeat")).toBool(), true);
        QCOMPARE(wheelMap.value(QLatin1String("onRelease")).toBool(), false);
        QCOMPARE(wheelMap.value(QLatin1String("inhibitBypass")).toBool(), true);

        QVERIFY(bindsReloaded.updateBindEx(2,
                                           {
                                               {QStringLiteral("combo"), QStringLiteral("Super+MouseRight")},
                                               {QStringLiteral("action"), QStringLiteral("close")},
                                               {QStringLiteral("submap"), QString()},
                                               {QStringLiteral("onRelease"), true},
                                           }));
        bindsReloaded.apply();

        // updateBind clears action when replacing with a command bind, and discard restores saved entry.
        QVERIFY(bindsReloaded.updateBind(2, QStringLiteral("Super+MouseRight"), QStringLiteral("afterglow")));
        QCOMPARE(bindsReloaded.binds().at(2).toMap().value(QLatin1String("action")).toString(), QString());
        bindsReloaded.discard();
        QCOMPARE(bindsReloaded.binds().at(2).toMap().value(QLatin1String("action")).toString(),
                 QStringLiteral("close"));
        QVERIFY(!bindsReloaded.isDirty());

        // resetToDefaults clears staged binds and restores useDefaultBinds without clobbering disk until apply.
        QCOMPARE(bindsReloaded.useDefaultBinds(), false);
        bindsReloaded.resetToDefaults();
        QCOMPARE(bindsReloaded.binds().size(), 0);
        QCOMPARE(bindsReloaded.useDefaultBinds(), true);
        QVERIFY(bindsReloaded.isDirty());
        bindsReloaded.discard();
        QCOMPARE(bindsReloaded.binds().size(), 4);
        QCOMPARE(bindsReloaded.useDefaultBinds(), false);

        const std::size_t defaultBinds = PhosphorConfigManager::defaultSessionBinds().size();
        // Verify apply() + resetToDefaults() preserve useDefaultBinds semantics in config.json.
        {
            QTemporaryDir defDir;
            QVERIFY(defDir.isValid());
            const QString defCfgPath = defDir.filePath(QStringLiteral("binds-defaults-roundtrip.json"));
            PhosphorConfigStore defStore(defCfgPath);
            BindsPageController defBinds(QStringLiteral("phosphor:binds"), &defStore, nullptr);
            QCOMPARE(defBinds.useDefaultBinds(), true);
            QVERIFY(defBinds.addBind(QStringLiteral("Super+T"), QStringLiteral("afterglow")));
            defBinds.apply();

            QJsonObject rootAfterAdd;
            QString defErr;
            QVERIFY(defStore.readRoot(rootAfterAdd, defErr));
            QCOMPARE(rootAfterAdd.value(QLatin1String("useDefaultBinds")).toBool(), true);
            QCOMPARE(rootAfterAdd.value(QLatin1String("binds")).toArray().size(), 1);

            PhosphorConfigManager defMgr(defCfgPath);
            QVERIFY(defMgr.reload());
            QCOMPARE(defMgr.data().useDefaultBinds, true);
            QCOMPARE(defMgr.data().binds.size(), defaultBinds + 1);

            defBinds.resetToDefaults();
            QCOMPARE(defBinds.useDefaultBinds(), true);
            defBinds.apply();
            QJsonObject rootAfterReset;
            QVERIFY(defStore.readRoot(rootAfterReset, defErr));
            QVERIFY(!rootAfterReset.contains(QLatin1String("binds")));
            QVERIFY(!rootAfterReset.contains(QLatin1String("useDefaultBinds")));
            QVERIFY(defMgr.reload());
            QCOMPARE(defMgr.data().useDefaultBinds, true);
            QCOMPARE(defMgr.data().binds.size(), defaultBinds);
        }

        // The page keeps the wrong entries of the user in the file, and does not show them.
        {
            QTemporaryDir wrongDir;
            QVERIFY(wrongDir.isValid());
            const QString path = wrongDir.filePath(QStringLiteral("config.json"));
            const QByteArray wrong = R"json([
                "no entry",
                { "combo": "Super+Foo", "command": "afterglow" },
                { "combo": "Super+B", "action": "fly", "command": "afterglow" },
                { "combo": "Super+C", "action": "close", "submap": "two words" },
                { "combo": "Super+D" }
            ])json";
            const QJsonArray wrongEntries = QJsonDocument::fromJson(wrong).array();
            QCOMPARE(wrongEntries.size(), 5);
            QJsonArray entries = wrongEntries;
            entries.append(QJsonObject{{QLatin1String("combo"), QStringLiteral("Super+E")},
                                       {QLatin1String("action"), QStringLiteral("close")}});
            PhosphorConfigStore wrongStore(path);
            QString error;
            QVERIFY(wrongStore.mutateRoot(
                [&entries](QJsonObject& root) {
                    root.insert(QLatin1String("binds"), entries);
                },
                QStringLiteral("test"), error));
            BindsPageController page(QStringLiteral("phosphor:binds"), &wrongStore, nullptr);
            QCOMPARE(page.binds().size(), 1);
            QVERIFY(page.addBind(QStringLiteral("Super+T"), QStringLiteral("afterglow")));
            page.apply();
            QJsonObject root;
            QVERIFY(wrongStore.readRoot(root, error));
            const QJsonArray saved = root.value(QLatin1String("binds")).toArray();
            QCOMPARE(saved.size(), 7);
            for (const QJsonValue& entry : wrongEntries) {
                QVERIFY(saved.contains(entry));
            }
            page.resetToDefaults();
            page.apply();
            QVERIFY(wrongStore.readRoot(root, error));
            QVERIFY(!root.contains(QLatin1String("binds")));
        }

        // The startup page does the same for the variables.
        {
            QTemporaryDir wrongDir;
            QVERIFY(wrongDir.isValid());
            PhosphorConfigStore wrongStore(wrongDir.filePath(QStringLiteral("config.json")));
            QString error;
            QVERIFY(wrongStore.mutateRoot(
                [](QJsonObject& root) {
                    root.insert(QLatin1String("startup"),
                                QJsonObject{{QLatin1String("env"),
                                             QJsonObject{{QLatin1String("LD_PRELOAD"), QStringLiteral("a.so")},
                                                         {QLatin1String("LEVEL"), 5},
                                                         {QLatin1String("LANGUAGE_LIST"), 7},
                                                         {QLatin1String("EDITOR"), QStringLiteral("vi")}}}});
                },
                QStringLiteral("test"), error));
            StartupDomain page(&wrongStore);
            QCOMPARE(page.environment().size(), 1);
            QVERIFY(setVariable(page, QStringLiteral("LEVEL"), QStringLiteral("6")));
            page.apply();
            QJsonObject root;
            QVERIFY(wrongStore.readRoot(root, error));
            const QJsonObject startup = root.value(QLatin1String("startup")).toObject();
            QCOMPARE(startup.value(QLatin1String("environment")).toObject(),
                     (QJsonObject{{QLatin1String("LD_PRELOAD"), QStringLiteral("a.so")},
                                  {QLatin1String("LEVEL"), QStringLiteral("6")},
                                  {QLatin1String("LANGUAGE_LIST"), 7},
                                  {QLatin1String("EDITOR"), QStringLiteral("vi")}}));
            QVERIFY(!startup.contains(QLatin1String("env")));
            page.resetToDefaults();
            page.apply();
            QVERIFY(wrongStore.readRoot(root, error));
            QVERIFY(!root.contains(QLatin1String("startup")));
        }

        // Verify disabled:true opt-out tombstones survive addBindEx()+apply(), stay out of binds(),
        // and are cleared by resetToDefaults()+apply().
        {
            QTemporaryDir disDir;
            QVERIFY(disDir.isValid());
            const QString disCfgPath = disDir.filePath(QStringLiteral("binds-disabled-tombstones.json"));
            QFile f(disCfgPath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(R"json({
                "useDefaultBinds": true,
                "binds": [
                    { "id": "default-overview", "disabled": true },
                    { "combo": "Super+L", "disabled": true }
                ]
            })json");
            f.close();

            PhosphorConfigStore disStore(disCfgPath);
            BindsPageController disBinds(QStringLiteral("phosphor:binds"), &disStore, nullptr);
            QCOMPARE(disBinds.useDefaultBinds(), true);
            QCOMPARE(disBinds.binds().size(), 0);
            QVERIFY(!disBinds.isDirty());

            QVERIFY(disBinds.addBindEx({
                {QStringLiteral("combo"), QStringLiteral("Super+T")},
                {QStringLiteral("command"), QStringLiteral("afterglow")},
            }));
            QCOMPARE(disBinds.binds().size(), 1);
            disBinds.apply();
            QVERIFY(!disBinds.isDirty());

            QJsonObject rootAfterAdd;
            QString disErr;
            QVERIFY(disStore.readRoot(rootAfterAdd, disErr));
            QCOMPARE(rootAfterAdd.value(QLatin1String("useDefaultBinds")).toBool(), true);
            const QJsonArray persisted = rootAfterAdd.value(QLatin1String("binds")).toArray();
            QCOMPARE(persisted.size(), 3);
            bool foundOverviewTombstone = false;
            bool foundLockTombstone = false;
            for (const QJsonValue& v : persisted) {
                const QJsonObject o = v.toObject();
                if (o.value(QLatin1String("disabled")).toBool(false)) {
                    if (o.value(QLatin1String("id")).toString() == QLatin1String("default-overview")) {
                        foundOverviewTombstone = true;
                    }
                    if (o.value(QLatin1String("combo")).toString() == QLatin1String("Super+L")) {
                        foundLockTombstone = true;
                    }
                }
            }
            QVERIFY(foundOverviewTombstone);
            QVERIFY(foundLockTombstone);

            PhosphorConfigManager disMgr(disCfgPath);
            QVERIFY(disMgr.reload());
            QCOMPARE(disMgr.data().useDefaultBinds, true);
            QCOMPARE(disMgr.data().binds.size(), defaultBinds - 1); // the defaults - 2 disabled + 1 custom

            // Re-binding Super+L over the prior {"combo": "Super+L", "disabled": true} tombstone survives reload.
            QVERIFY(disBinds.addBindEx({
                {QStringLiteral("combo"), QStringLiteral("Super+L")},
                {QStringLiteral("command"), QStringLiteral("custom-locker")},
            }));
            disBinds.apply();
            QVERIFY(disMgr.reload());
            QCOMPARE(disMgr.data().binds.size(), defaultBinds);
            bool foundCustomSuperL = false;
            for (const ConfigBindEntry& b : disMgr.data().binds) {
                if (b.combo == "Super+L") {
                    QCOMPARE(b.command, (std::vector<std::string>{"custom-locker"}));
                    foundCustomSuperL = true;
                }
            }
            QVERIFY(foundCustomSuperL);

            // resetToDefaults() marks dirty and clears both custom binds and disabled tombstones on apply().
            disBinds.resetToDefaults();
            QVERIFY(disBinds.isDirty());
            QCOMPARE(disBinds.binds().size(), 0);
            disBinds.apply();
            QVERIFY(!disBinds.isDirty());
            QJsonObject rootAfterReset;
            QVERIFY(disStore.readRoot(rootAfterReset, disErr));
            QVERIFY(!rootAfterReset.contains(QLatin1String("binds")));
            QVERIFY(!rootAfterReset.contains(QLatin1String("useDefaultBinds")));
            QVERIFY(disMgr.reload());
            QCOMPARE(disMgr.data().binds.size(), defaultBinds);
        }

        QVERIFY(mgr.reload());
        QCOMPARE(mgr.data().binds.size(), std::size_t{5}); // 4 binds + 1 top-level switch
        QCOMPARE(mgr.data().binds[2].trigger, BindTriggerKind::MouseButton);
        QCOMPARE(mgr.data().binds[3].trigger, BindTriggerKind::Switch);

        // Tier 2C controllers: Gestures, Startup, Privacy, and System & Compatibility.
        GesturesPageController gestures(QStringLiteral("phosphor:gestures"), &store);
        QVERIFY(!gestures.isDirty());
        gestures.setSwipe3Horizontal(QStringLiteral("workspace-switch"));
        gestures.setSwipeDistancePx(90);
        gestures.setTopLeft(QStringLiteral("overview"));
        gestures.setHotCornerDelayMs(250);
        QVERIFY(gestures.isDirty());
        gestures.apply();
        QVERIFY(!gestures.isDirty());
        GesturesPageController gesturesReloaded(QStringLiteral("phosphor:gestures"), &store);
        QCOMPARE(gesturesReloaded.swipe3Horizontal(), QStringLiteral("workspace-switch"));
        QCOMPARE(gesturesReloaded.swipeDistancePx(), 90);
        QCOMPARE(gesturesReloaded.topLeft(), QStringLiteral("overview"));
        QCOMPARE(gesturesReloaded.hotCornerDelayMs(), 250);

        // The actions of single gestures reach the compositor, and a command of the user stays.
        QVERIFY(!gestures.setBinding(QStringLiteral("pinch:4:left"), QStringLiteral("close")));
        QVERIFY(!gestures.setBinding(QStringLiteral("pinch:4:in"), QStringLiteral("no-such-action")));
        QVERIFY(gestures.setBinding(QStringLiteral("pinch:4:in"), QStringLiteral("close")));
        QVERIFY(gestures.setBinding(QStringLiteral("swipe:5:up"), QStringLiteral("maximize")));
        QVERIFY(gestures.setBinding(QStringLiteral("pinch:4:in"), QStringLiteral("overview")));
        QCOMPARE(gestures.bindings().size(), 2);
        QCOMPARE(gestures.bindings().first().toMap().value(QStringLiteral("target")).toString(),
                 QStringLiteral("Toggle overview"));
        gestures.apply();
        QVERIFY(mgr.reload());
        QCOMPARE(mgr.data().gestures.bindings.size(), std::size_t{2});
        QCOMPARE(mgr.data().gestures.bindings[0].action, std::string("overview"));
        QVERIFY(gestures.removeBinding(0));
        QVERIFY(gestures.removeBinding(0));
        QVERIFY(!gestures.removeBinding(0));
        gestures.apply();

        // The Workspaces page writes what the compositor reads.
        WorkspacesPageController workspaces(QStringLiteral("phosphor:workspaces"), &store);
        QCOMPARE(workspaces.dynamic(), mgr.data().workspaces.dynamic);
        QCOMPARE(workspaces.count(), static_cast<int>(mgr.data().workspaces.count));
        QCOMPARE(workspaces.maxCount(), static_cast<int>(WorkspaceConfig::kMaxCount));
        QCOMPARE(WorkspacesPageController::kMaxNameBytes, static_cast<int>(WorkspaceConfig::kMaxNameBytes));
        workspaces.setDynamic(false);
        workspaces.setCount(99);
        workspaces.setPerOutput(true);
        workspaces.setWrap(true);
        QVERIFY(workspaces.addName(QStringLiteral(" Code ")));
        QVERIFY(workspaces.addName(QStringLiteral("Web")));
        QVERIFY(!workspaces.addName(QStringLiteral("Code")));
        QVERIFY(!workspaces.addName(QStringLiteral("  ")));
        QVERIFY(!workspaces.renameAt(1, QStringLiteral("Code")));
        QVERIFY(workspaces.renameAt(1, QStringLiteral("Mail")));
        QVERIFY(workspaces.move(1, 0));
        QVERIFY(workspaces.isDirty());
        workspaces.apply();
        QVERIFY(!workspaces.isDirty());
        QVERIFY(mgr.reload());
        QCOMPARE(mgr.data().workspaces,
                 (WorkspaceConfig{.mode = WorkspaceSwitchMode::PerOutput,
                                  .dynamic = false,
                                  .count = WorkspaceConfig::kMaxCount,
                                  .wrap = true,
                                  .names = {"Mail", "Code"}}));
        workspaces.resetToDefaults();
        workspaces.apply();
        QVERIFY(mgr.reload());
        QCOMPARE(mgr.data().workspaces, (WorkspaceConfig{.dynamic = true, .count = 4}));

        QVERIFY(isValidEnvironmentName(QStringLiteral("MY_FLAG")));
        QVERIFY(!isValidEnvironmentName(QStringLiteral("PHOSPHOR_PLACEMENT_SOCKET")));
        StartupDomain startup(&store);
        PrivacyPageController privacy(QStringLiteral("phosphor:privacy"), &store);
        QVERIFY(!startup.isDirty());
        QVERIFY(startup.addCommand(QStringLiteral("lambent --panel")));
        QVERIFY(startup.addCommand(QStringLiteral("notify-send reloaded")));
        QVERIFY(startup.setEveryReload(1, true));
        startup.setXdgAutostart(false);
        QVERIFY(!setVariable(startup, QStringLiteral("WAYLAND_DISPLAY"), QStringLiteral("bad")));
        QVERIFY(!setVariable(startup, QStringLiteral("123BAD"), QStringLiteral("x")));
        QVERIFY(setVariable(startup, QStringLiteral("MOZ_ENABLE_WAYLAND"), QStringLiteral("1")));
        QVERIFY(privacy.addBlockedAppId(QStringLiteral("org.keepassxc.KeePassXC")));
        startup.apply();
        privacy.apply();
        QVERIFY(!startup.isDirty());

        StartupDomain startupReloaded(&store);
        QCOMPARE(startupReloaded.execOnce().size(), 1);
        QCOMPARE(startupReloaded.execOnReload().size(), 1);
        QCOMPARE(startupReloaded.xdgAutostart(), false);
        QCOMPARE(startupReloaded.environment().size(), 1);
        QCOMPARE(PrivacyPageController(QStringLiteral("phosphor:privacy"), &store).screencastBlockAppIds(),
                 QStringList{QStringLiteral("org.keepassxc.KeePassXC")});

        CompatibilityPageController compat(QStringLiteral("phosphor:compatibility"), &store, nullptr);
        QVERIFY(!compat.isDirty());
        compat.setPrimaryGpu(QStringLiteral("/dev/dri/card0"));
        compat.setDirectScanout(false);
        compat.setExplicitSync(false);
        compat.setVfrIdle(true);
        compat.setConfigWatchReload(false);
        compat.apply();
        QVERIFY(!compat.isDirty());

        const QString exportPath = dir.filePath(QStringLiteral("exported.json"));
        QVERIFY(compat.exportConfigToFile(exportPath));
        QVERIFY(QFile::exists(exportPath));

        const QString badImportPath = dir.filePath(QStringLiteral("corrupt-import.json"));
        {
            QFile f(badImportPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("{ not json");
        }
        QVERIFY(!compat.importConfigFromFile(badImportPath));
        QVERIFY(compat.importConfigFromFile(exportPath));

        QVERIFY(mgr.reload());
        QCOMPARE(mgr.data().gestures.topLeft, HotCornerAction::Overview);
        QCOMPARE(mgr.data().startup.xdgAutostart, false);
        QCOMPARE(mgr.data().privacy.screencastBlockAppIds.size(), 1);
        QCOMPARE(mgr.data().render.directScanout, false);
        QCOMPARE(mgr.data().configWatchReload, false);

        // About page controller
        AboutPageController about(QStringLiteral("phosphor:about"));
        QVERIFY(!about.isDirty());
        QVERIFY(!about.version().isEmpty());

        // Tier 1 controllers: Accessibility, XWayland, Session, Plugins, extended Decorations/Effects/Outputs.
        AccessibilityPageController a11y(QStringLiteral("phosphor:accessibility"), &store);
        QVERIFY(!a11y.isDirty());
        QCOMPARE(a11y.zoomFactor(), 1.0);
        a11y.setZoomFactor(2.5);
        a11y.setZoomStep(0.5);
        a11y.setPointerTracking(QStringLiteral("push"));
        a11y.apply();
        a11y.setPointerTracking(QStringLiteral("off"));
        QCOMPARE(a11y.pointerTracking(), QStringLiteral("off"));
        a11y.apply();
        QVERIFY(!a11y.isDirty());
        // A value on the way back to the one of the file is no change.
        a11y.setPointerTracking(QStringLiteral("proportional"));
        QVERIFY(a11y.isDirty());
        a11y.setPointerTracking(QStringLiteral("off"));
        QVERIFY(!a11y.isDirty());
        for (const QString& filter : {QStringLiteral("none"), QStringLiteral("grayscale"), QStringLiteral("inverted"),
                                      QStringLiteral("invertedGrayscale")}) {
            a11y.setColorFilter(filter);
            QCOMPARE(a11y.colorFilter(), filter);
        }
        a11y.setReducedMotion(true);
        QVERIFY(a11y.isDirty());
        a11y.apply();
        QVERIFY(!a11y.isDirty());
        QVERIFY(mgr.reload());
        QVERIFY(std::abs(mgr.data().accessibility.zoomFactor - 2.5f) < 1e-3f);
        QVERIFY(std::abs(mgr.data().accessibility.zoomStep - 0.5f) < 1e-3f);
        QCOMPARE(mgr.data().accessibility.trackingMode, ZoomTrackingMode::Push);
        QCOMPARE(mgr.data().accessibility.followPointer, false);
        QCOMPARE(mgr.data().accessibility.invertColors, true);
        QCOMPARE(mgr.data().accessibility.grayscale, true);
        QCOMPARE(mgr.data().accessibility.reducedMotion, true);

        XwaylandPageController xw(QStringLiteral("phosphor:xwayland"), &store);
        QVERIFY(!xw.restartRequired());
        xw.setEnabled(false);
        QVERIFY(xw.restartRequired());
        xw.setScaleMode(QStringLiteral("zero-scaling"));
        QCOMPARE(xw.scaleMode(), QStringLiteral("unscaled"));
        QSignalSpy xwValSpy(&xw, &XwaylandPageController::valuesChanged);
        xw.apply();
        QCOMPARE(xwValSpy.count(), 0);
        QVERIFY(!xw.isDirty());
        QVERIFY(xw.restartRequired());
        QVERIFY(mgr.reload());
        QCOMPARE(mgr.data().xwaylandEnabled, false);
        QCOMPARE(mgr.data().xwaylandScaleMode, XwaylandScaleMode::Unscaled);

        // Regression: discard must emit valuesChanged when restartRequired flips while staged matches reloaded.
        xw.setEnabled(true);
        {
            QJsonObject xwObj;
            QString err2;
            QVERIFY(store.readSectionObject(QStringLiteral("xwayland"), xwObj, err2));
            xwObj.insert(QLatin1String("enabled"), true);
            QVERIFY(store.writeSectionObject(QStringLiteral("xwayland"), xwObj, err2));
        }
        xwValSpy.clear();
        xw.discard();
        QCOMPARE(xw.restartRequired(), false);
        QCOMPARE(xwValSpy.count(), 1);
        // Restore disabled/unscaled state for subsequent checks.
        xw.setEnabled(false);
        xw.apply();

        SessionPageController sess(QStringLiteral("phosphor:session"), &store, nullptr);
        QCOMPARE(sess.lockCommand(), QStringLiteral("lambentctl call lock.lock"));
        sess.setLockCommand(QStringLiteral("swaylock --image \"C:\\wall paper\\a\"\"\"b\" \"\""));
        QCOMPARE(sess.lockCommand(), QStringLiteral("swaylock --image \"C:\\wall paper\\a\"\"\"b\""));
        sess.setLockCommand(QStringLiteral("swaylock --color \"#050916\""));
        sess.setLockBeforeSleep(false);
        sess.setIdleLockTimeoutSec(180);
        sess.setIdleDpmsTimeoutSec(420);
        sess.apply();
        QVERIFY(!sess.isDirty());
        QVERIFY(mgr.reload());
        QCOMPARE(mgr.data().lockCommand,
                 (QStringList{QStringLiteral("swaylock"), QStringLiteral("--color"), QStringLiteral("#050916")}));
        QCOMPARE(mgr.data().lockBeforeSleep, false);
        QCOMPARE(mgr.data().idleLockTimeoutSec, 180);
        QCOMPARE(mgr.data().idleDpmsTimeoutSec, 420);

        PluginsPageController plugins(QStringLiteral("phosphor:plugins"), &store, nullptr);
        plugins.setEnabled(false);
        QVERIFY(plugins.addSearchPath(QStringLiteral("/tmp/phosphor-extra-plugins")));
        QVERIFY(!plugins.addSearchPath(QStringLiteral("/tmp/phosphor-extra-plugins")));
        QVERIFY(plugins.addDisabledPlugin(QStringLiteral("noisy-plugin")));
        plugins.setTimeoutMs(250);
        plugins.setMemoryCapMiB(32);
        plugins.apply();
        QVERIFY(!plugins.isDirty());
        QVERIFY(mgr.reload());
        QCOMPARE(mgr.data().plugins.enabled, false);
        QCOMPARE(mgr.data().plugins.paths, QStringList{QStringLiteral("/tmp/phosphor-extra-plugins")});
        QCOMPARE(mgr.data().plugins.disabled, QStringList{QStringLiteral("noisy-plugin")});
        QCOMPARE(mgr.data().plugins.timeoutMs, 250);
        QCOMPARE(mgr.data().plugins.memoryCapMiB, 32);

        // Extended Effects fields.
        EffectsPageController fxExt(QStringLiteral("phosphor:effects"), &store, nullptr);
        fxExt.setBlurNoise(0.12);
        fxExt.setBlurBrightness(1.25);
        fxExt.setBlurContrast(0.85);
        fxExt.setBlurSaturation(1.4);
        fxExt.setWobblyStiffness(0.25);
        fxExt.setWobblyDrag(0.90);
        fxExt.apply();
        QVERIFY(mgr.reload());
        QVERIFY(std::abs(mgr.data().effects.blurNoise - 0.12f) < 1e-3f);
        QVERIFY(std::abs(mgr.data().effects.blurBrightness - 1.25f) < 1e-3f);
        QVERIFY(std::abs(mgr.data().effects.blurContrast - 0.85f) < 1e-3f);
        QVERIFY(std::abs(mgr.data().effects.blurSaturation - 1.4f) < 1e-3f);
        QVERIFY(std::abs(mgr.data().effects.wobblyStiffness - 0.25f) < 1e-3f);
        QVERIFY(std::abs(mgr.data().effects.wobblyDrag - 0.90f) < 1e-3f);

        // Extended Decorations fields (compact, inactiveBorderWidth, straight-RGBA colors, paths).
        DecorationsPageController decoExt(QStringLiteral("phosphor:decorations"), &store);
        decoExt.setCompact(true);
        decoExt.setInactiveBorderWidth(3);
        decoExt.setShadowOffsetX(6);
        decoExt.setShadowOffsetY(10);
        decoExt.setShadowColor(QStringLiteral("#80102030"));
        decoExt.setActiveTitleColor(QStringLiteral("#ff112233"));
        QVERIFY(decoExt.addSurfacePackPath(QStringLiteral("/tmp/custom-surface-packs")));
        decoExt.apply();
        QVERIFY(mgr.reload());
        QCOMPARE(mgr.data().decorationStyle.compact, true);
        QCOMPARE(mgr.data().decorationStyle.inactiveBorderWidth, 3);
        QCOMPARE(mgr.data().decorationStyle.shadowOffsetX, 6);
        QCOMPARE(mgr.data().decorationStyle.shadowOffsetY, 10);
        // Straight RGBA: #80102030 -> R=0x10/255, G=0x20/255, B=0x30/255, A=0x80/255 (not premultiplied).
        QVERIFY(std::abs(mgr.data().decorationStyle.shadowColor[0] - (16.0f / 255.0f)) < 1e-3f);
        QVERIFY(std::abs(mgr.data().decorationStyle.shadowColor[3] - (128.0f / 255.0f)) < 1e-3f);
        QCOMPARE(mgr.data().surfacePackPaths, QStringList{QStringLiteral("/tmp/custom-surface-packs")});

        // Regression: DecorationsPageController keeps surface-pack-derived keys sparse on untouched edits.
        {
            QTemporaryDir sparseDir;
            QVERIFY(sparseDir.isValid());
            PhosphorConfigStore sparseStore(sparseDir.filePath(QStringLiteral("config.json")));
            DecorationsPageController sparseDeco(QStringLiteral("phosphor:decorations"), &sparseStore);
            sparseDeco.setBorderPack(QStringLiteral("neon-border"));
            sparseDeco.apply();
            QJsonObject decObj;
            QString err2;
            QVERIFY(sparseStore.readSectionObject(QStringLiteral("decorations"), decObj, err2));
            QCOMPARE(decObj.value(QLatin1String("borderPack")).toString(), QStringLiteral("neon-border"));
            QVERIFY(!decObj.contains(QLatin1String("borderWidth")));
            QVERIFY(!decObj.contains(QLatin1String("shadowColor")));
        }

        // Regression: OutputsPageController saved-output key isolation, integer transform, and extra-key preservation.
        {
            QTemporaryDir outDir;
            QVERIFY(outDir.isValid());
            PhosphorConfigStore outStore(outDir.filePath(QStringLiteral("config.json")));
            QString err2;
            QJsonObject seeded;
            seeded.insert(QLatin1String("name"), QStringLiteral("DP-1"));
            seeded.insert(QLatin1String("make"), QStringLiteral("Acme"));
            seeded.insert(QLatin1String("model"), QStringLiteral("M1"));
            seeded.insert(QLatin1String("serial"), QStringLiteral("SER-1"));
            seeded.insert(QLatin1String("transform"), 1);
            seeded.insert(QLatin1String("width"), 0);
            seeded.insert(QLatin1String("height"), 0);
            seeded.insert(QLatin1String("customVendorKey"), QStringLiteral("keep"));
            QVERIFY(outStore.writeSectionArray(QStringLiteral("outputs"), QJsonArray{seeded}, err2));

            OutputsPageController outCtrl(QStringLiteral("phosphor:outputs"), &outStore, nullptr);
            QCOMPARE(outCtrl.savedOutputs().size(), 1);
            QCOMPARE(outCtrl.savedOutputs().first().toMap().value(QLatin1String("transform")).toString(),
                     QStringLiteral("90"));
            QVERIFY(!outCtrl.savedOutputs().first().toMap().contains(QLatin1String("width")));

            // Upserting a connector-only entry on DP-1 must NOT clobber the serial-pinned entry.
            QVERIFY(outCtrl.upsertSavedOutput(
                QVariantMap{{QStringLiteral("name"), QStringLiteral("DP-1")}, {QStringLiteral("scale"), 1.25}}));
            QCOMPARE(outCtrl.savedOutputs().size(), 2);
            outCtrl.apply();

            QJsonArray persisted;
            QVERIFY(outStore.readSectionArray(QStringLiteral("outputs"), persisted, err2));
            QCOMPARE(persisted.size(), 2);
            QCOMPARE(persisted.at(0).toObject().value(QLatin1String("customVendorKey")).toString(),
                     QStringLiteral("keep"));
        }

        // Regression: Tier 2C Gestures, Startup, and Compatibility controllers (discard, resetToDefaults,
        // sparse persistence, unknown-key preservation, gpuOptionsChanged, offline structured validation,
        // and backup import recovering a corrupt config.json).
        {
            QTemporaryDir t2cDir;
            QVERIFY(t2cDir.isValid());
            const QString t2cPath = t2cDir.filePath(QStringLiteral("config.json"));
            PhosphorConfigStore t2cStore(t2cPath);

            // Seed unknown keys in gestures, startup, privacy, render to verify preservation.
            {
                QString err2;
                QVERIFY(t2cStore.mutateRoot(
                    [](QJsonObject& root) {
                        root.insert(QLatin1String("gestures"), QJsonObject{{QLatin1String("customG"), 1}});
                        root.insert(QLatin1String("startup"), QJsonObject{{QLatin1String("customS"), 2}});
                        root.insert(QLatin1String("privacy"), QJsonObject{{QLatin1String("customP"), 3}});
                        root.insert(QLatin1String("render"), QJsonObject{{QLatin1String("customR"), 4}});
                    },
                    QStringLiteral("seed"), err2));
            }

            GesturesPageController gestCtrl(QStringLiteral("phosphor:gestures"), &t2cStore);
            QCOMPARE(gestCtrl.minSwipeDistancePx(), 40);
            QCOMPARE(gestCtrl.maxSwipeDistancePx(), 400);
            gestCtrl.setSwipe3Horizontal(QStringLiteral("workspace-switch"));
            gestCtrl.setTopLeft(QStringLiteral("overview"));
            gestCtrl.setSwipeDistancePx(200);
            QVERIFY(gestCtrl.isDirty());
            gestCtrl.discard();
            QVERIFY(!gestCtrl.isDirty());
            QCOMPARE(gestCtrl.swipe3Horizontal(), QStringLiteral("scrolling-pan"));
            QCOMPARE(gestCtrl.topLeft(), QStringLiteral("none"));

            gestCtrl.setTopLeft(QStringLiteral("lock"));
            gestCtrl.apply();
            QVERIFY(!gestCtrl.isDirty());
            gestCtrl.resetToDefaults();
            QVERIFY(gestCtrl.isDirty());
            gestCtrl.apply();
            QJsonObject gSec;
            QString err2;
            QVERIFY(t2cStore.readSectionObject(QStringLiteral("gestures"), gSec, err2));
            QCOMPARE(gSec.value(QLatin1String("customG")).toInt(), 1);
            QVERIFY(!gSec.contains(QLatin1String("hotCorners")));

            StartupDomain stCtrl(&t2cStore);
            PrivacyPageController prCtrl(QStringLiteral("phosphor:privacy"), &t2cStore);
            QVERIFY(!setVariable(stCtrl, QStringLiteral("LD_PRELOAD"), QStringLiteral("/tmp/x.so")));
            QVERIFY(!setVariable(stCtrl, QStringLiteral("DISPLAY"), QStringLiteral(":0")));
            QVERIFY(setVariable(stCtrl, QStringLiteral("FOO_BAR"), QStringLiteral("baz")));
            QVERIFY(removeVariable(stCtrl, QStringLiteral("FOO_BAR")));
            QVERIFY(!stCtrl.isDirty());
            QVERIFY(prCtrl.addBlockedAppId(QStringLiteral("org.keepassxc.KeePassXC")));
            prCtrl.apply();
            prCtrl.resetToDefaults();
            prCtrl.apply();
            QJsonObject pSec;
            QVERIFY(t2cStore.readSectionObject(QStringLiteral("privacy"), pSec, err2));
            QCOMPARE(pSec.value(QLatin1String("customP")).toInt(), 3);
            QVERIFY(!pSec.contains(QLatin1String("screencastBlockAppIds")));

            CompatibilityPageController compatCtrl(QStringLiteral("phosphor:compatibility"), &t2cStore, nullptr);
            QSignalSpy gpuSpy(&compatCtrl, &CompatibilityPageController::gpuOptionsChanged);
            compatCtrl.setPrimaryGpu(QStringLiteral("/dev/dri/card99"));
            QCOMPARE(gpuSpy.count(), 1);
            bool foundCustomGpu = false;
            for (const QVariant& item : compatCtrl.gpuOptions()) {
                if (item.toMap().value(QLatin1String("value")).toString() == QStringLiteral("/dev/dri/card99")) {
                    foundCustomGpu = true;
                }
            }
            QVERIFY(foundCustomGpu);
            compatCtrl.setDirectScanout(false);
            compatCtrl.apply();
            compatCtrl.resetToDefaults();
            compatCtrl.apply();
            QJsonObject rSec;
            QVERIFY(t2cStore.readSectionObject(QStringLiteral("render"), rSec, err2));
            QCOMPARE(rSec.value(QLatin1String("customR")).toInt(), 4);
            QVERIFY(!rSec.contains(QLatin1String("directScanout")));

            // Offline validation catches invalid structured sections.
            {
                QVERIFY(t2cStore.mutateRoot(
                    [](QJsonObject& root) {
                        root.insert(QLatin1String("render"),
                                    QJsonObject{{QLatin1String("directScanout"), QStringLiteral("bad")}});
                    },
                    QStringLiteral("bad"), err2));
                compatCtrl.validateConfig();
                QCOMPARE(compatCtrl.validationValid(), false);
                QVERIFY(!compatCtrl.validationDiagnostics().isEmpty());
            }

            // Invalid backup file is refused; valid backup file recovers a corrupt config.json!
            const QString badBackup = t2cDir.filePath(QStringLiteral("bad-backup.json"));
            {
                QFile f(badBackup);
                QVERIFY(f.open(QIODevice::WriteOnly));
                f.write(R"({"render":{"directScanout":"not-a-bool"}})");
            }
            QVERIFY(!compatCtrl.importConfigFromFile(badBackup));

            const QString goodBackup = t2cDir.filePath(QStringLiteral("good-backup.json"));
            {
                QFile f(goodBackup);
                QVERIFY(f.open(QIODevice::WriteOnly));
                f.write(
                    R"({"render":{"primaryGpu":"/dev/dri/card77","vfrIdle":true},"gestures":{"swipeDistancePx":160}})");
            }
            // Corrupt live config.json on disk.
            {
                QFile f(t2cPath);
                QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
                f.write("{corrupt json");
            }
            QVERIFY(compatCtrl.importConfigFromFile(goodBackup));
            QCOMPARE(compatCtrl.primaryGpu(), QStringLiteral("/dev/dri/card77"));
            QCOMPARE(compatCtrl.vfrIdle(), true);
        }
    }

    /// Without a claim the idle times of Phosphor run, so the page shows them also when the shell has a page for them.
    void thePageShowsTheIdleTimesThatRun()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString socket = dir.filePath(QStringLiteral("ipc.sock"));
        const QByteArray runtime = qgetenv("XDG_RUNTIME_DIR");
        qputenv("XDG_RUNTIME_DIR", dir.path().toUtf8());
        const auto restore = qScopeGuard([&runtime] {
            qputenv("XDG_RUNTIME_DIR", runtime);
        });
        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{OutputSpec{}})));
        SessionManager manager(&comp);
        QVERIFY(manager.start());
        PhosphorIpc::IpcRouter router;
        SessionIpcTarget target(&comp, &manager, &router);
        QVERIFY(router.registerTarget(QStringLiteral("session"), &target));
        QVERIFY(router.start(socket));

        PhosphorIpcBridge ipc(socket);
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        SessionPageController page(QStringLiteral("phosphor:session"), &store, &ipc);
        ipc.start();
        QTRY_VERIFY(!page.liveStatus().isEmpty());
        QVERIFY(!page.idleTimesInShell());

        const auto edit = [&page]() {
            page.setLockBeforeSleep(false);
            page.setIdleLockTimeoutSec(180);
            page.setIdleDpmsTimeoutSec(420);
        };
        edit();
        page.resetToDefaults();
        QCOMPARE(page.idleLockTimeoutSec(), 300);

        QSignalSpy changes(&page, &SessionPageController::liveStatusChanged);
        QVERIFY(manager.claimIdle(7, QStringLiteral("lambent")).has_value());
        QTRY_VERIFY(page.idleTimesInShell());
        QVERIFY(!changes.isEmpty());
        // The page does not show the two times now, so a reset keeps them.
        edit();
        page.resetToDefaults();
        QCOMPARE(page.lockBeforeSleep(), true);
        QCOMPARE(page.idleLockTimeoutSec(), 180);
        QCOMPARE(page.idleDpmsTimeoutSec(), 420);

        // The shell lost its connection to the compositor.
        manager.releaseIdleClaimOf(7);
        QTRY_VERIFY(!page.idleTimesInShell());
        QVERIFY(manager.claimIdle(8, QStringLiteral("lambent")).has_value());
        QTRY_VERIFY(page.idleTimesInShell());
        // The settings app lost its connection, so it does not know who runs the idle times.
        router.stop();
        QTRY_VERIFY(!page.idleTimesInShell());
    }

    /// The page does not show the color scheme that the shell has, so a reset of the page keeps its value.
    void aResetKeepsTheColorSchemeOfTheShell()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        for (const bool inShell : {false, true}) {
            AppearancePageController appearance(QStringLiteral("phosphor:appearance"), &store);
            appearance.setPortalColorSchemeInShell(inShell);
            appearance.setPortalColorScheme(QStringLiteral("dark"));
            appearance.setIconTheme(QStringLiteral("Papirus"));
            appearance.resetToDefaults();
            QCOMPARE(appearance.portalColorScheme(), inShell ? QStringLiteral("dark") : QStringLiteral("follow"));
            QVERIFY(appearance.iconTheme() != QLatin1String("Papirus"));
        }
    }

    void theKeyboardPageHasTheLayoutsOfTheSystem()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString cfgPath = dir.filePath(QStringLiteral("config.json"));
        const QString data = dir.filePath(QStringLiteral("xkb"));
        QVERIFY(writeKeyboardData(data));
        const auto write = [&cfgPath](const QByteArray& json) {
            QFile file(cfgPath);
            return file.open(QIODevice::WriteOnly) && file.write(json) == json.size();
        };
        PhosphorConfigStore store(cfgPath);
        const auto saved = [&store] {
            QJsonObject input;
            QString error;
            return store.readSectionObject(QStringLiteral("input"), input, error) ? input : QJsonObject();
        };

        // A folder with no data has no effect, and a second one adds nothing twice.
        const KeyboardCatalog catalog = KeyboardCatalog::read({dir.filePath(QStringLiteral("none")), data, data});
        QCOMPARE(catalog.layouts.size(), 6);
        QCOMPARE(catalog.models.size(), 2);
        QCOMPARE(catalog.optionGroups.size(), 3);
        QCOMPARE(catalog.layouts.constFirst().text, QStringLiteral("English (Dvorak)"));
        QCOMPARE(catalog.optionGroups.at(0).options.size(), 2);
        QVERIFY(catalog.optionGroups.at(0).isMultiple);
        QVERIFY(!catalog.optionGroups.at(1).isMultiple);

        // The second layout has no variant, and the last part is no layout. The system does not know the third one.
        QVERIFY(write(R"({"input": {"xkbLayout": "us, de,xx,", "xkbVariant": "dvorak,,yy", "xkbRules": "evdev",
                                    "xkbOptions": "own:option,caps:escape,own:other,own:option",
                                    "layoutToggleShortcut": "grp:shifts_toggle",
                                    "composeKey": "compose:own", "repeatRate": "fast", "focusPolicy": "sloppy",
                                    "own": 1}})"));
        KeyboardPageController keyboard(QStringLiteral("phosphor:keyboard"), &store, {data});
        QVERIFY(!keyboard.isDirty());
        QCOMPARE(
            keyboard.layouts(),
            (QStringList{QStringLiteral("English (Dvorak)"), QStringLiteral("German"), QStringLiteral("xx (yy)")}));
        QCOMPARE(keyboard.optionText(keyboard.layoutToggleShortcut()), QStringLiteral("Both Shifts together"));
        QCOMPARE(keyboard.optionText(keyboard.composeKey()), QStringLiteral("compose:own"));
        QCOMPARE(keyboard.keyboardModel(), QString());
        QVERIFY(keyboard.hasKeyboardModel());
        QCOMPARE(keyboard.keyboardModelText(), QStringLiteral("evdev"));
        QCOMPARE(keyboard.repeatRate(), 25);

        // The options that the system does not have come first.
        const QVariantList options = keyboard.otherOptions();
        QCOMPARE(options.size(), 9);
        QCOMPARE(options.at(0).toMap().value(QStringLiteral("text")).toString(), QStringLiteral("own:option"));
        QCOMPARE(options.at(1).toMap().value(QStringLiteral("text")).toString(), QStringLiteral("own:other"));

        // Another setting does not write the texts again.
        const QJsonObject before = saved();
        keyboard.setNumlockOnStartup(true);
        keyboard.apply();
        QJsonObject expected = before;
        expected.insert(QLatin1String("numlockOnStartup"), true);
        QCOMPARE(saved(), expected);

        // Each layout keeps its variant when the list changes.
        QVERIFY(keyboard.moveLayout(0, 1));
        QVERIFY(!keyboard.moveLayout(0, 3));
        QVERIFY(!keyboard.addLayout(QStringLiteral("de,")));
        QVERIFY(!keyboard.addLayout(QStringLiteral("unknown,")));
        QVERIFY(keyboard.addLayout(QStringLiteral("de,nodeadkeys")));
        QVERIFY(!keyboard.canAddLayout());
        QVERIFY(!keyboard.addLayout(QStringLiteral("fr,")));
        keyboard.apply();
        QCOMPARE(saved().value(QLatin1String("xkbLayout")).toString(), QStringLiteral("de,us,xx,de"));
        QCOMPARE(saved().value(QLatin1String("xkbVariant")).toString(), QStringLiteral(",dvorak,yy,nodeadkeys"));
        QCOMPARE(saved().value(QLatin1String("xkbOptions")).toString(),
                 QStringLiteral("own:option,caps:escape,own:other,own:option"));
        QCOMPARE(saved().value(QLatin1String("repeatRate")).toString(), QStringLiteral("fast"));
        PhosphorConfigManager mgr(cfgPath);
        QVERIFY(mgr.reload());
        QCOMPARE(mgr.data().keyboard.layout, std::string("de,us,xx,de"));
        QCOMPARE(mgr.data().keyboard.variant, std::string(",dvorak,yy,nodeadkeys"));
        QCOMPARE(mgr.data().keyboard.numlockOnStartup, true);

        // With no variant left the key goes. The last layout stays.
        QVERIFY(keyboard.removeLayout(3));
        QVERIFY(keyboard.removeLayout(2));
        QVERIFY(keyboard.removeLayout(1));
        QVERIFY(!keyboard.removeLayout(0));
        // The model replaces nothing but itself, and "Automatic" also clears the rules.
        keyboard.setKeyboardModel(QStringLiteral("thinkpad"));
        QCOMPARE(keyboard.keyboardModelText(), QStringLiteral("ThinkPad"));
        keyboard.setRepeatRate(40);
        keyboard.setRepeatDelayMs(300);
        keyboard.setPerWindowLayout(true);
        keyboard.apply();
        QCOMPARE(saved().value(QLatin1String("xkbLayout")).toString(), QStringLiteral("de"));
        QVERIFY(!saved().contains(QLatin1String("xkbVariant")));
        QCOMPARE(saved().value(QLatin1String("xkbRules")).toString(), QStringLiteral("evdev"));
        QVERIFY(mgr.reload());
        QCOMPARE(mgr.data().keyboard.model, std::string("thinkpad"));
        QCOMPARE(mgr.data().keyboard.repeatRate, 40);
        QCOMPARE(mgr.data().keyboard.repeatDelayMs, 300);
        QCOMPARE(mgr.data().keyboard.perWindowLayout, true);
        keyboard.setKeyboardModel(QString());
        QVERIFY(!keyboard.hasKeyboardModel());

        // Discard goes back to the file, and a reset changes only the settings of this page.
        keyboard.discard();
        QCOMPARE(keyboard.keyboardModel(), QStringLiteral("thinkpad"));
        QVERIFY(!keyboard.isDirty());
        keyboard.resetToDefaults();
        QCOMPARE(keyboard.layouts(), QStringList{QStringLiteral("English (US)")});
        keyboard.apply();
        QCOMPARE(saved().value(QLatin1String("xkbLayout")).toString(), QStringLiteral("us"));
        for (const char* const key : {"xkbModel", "xkbRules", "xkbOptions", "composeKey", "layoutToggleShortcut"}) {
            QVERIFY2(!saved().contains(QLatin1String(key)), key);
        }
        QCOMPARE(saved().value(QLatin1String("focusPolicy")).toString(), QStringLiteral("sloppy"));
        QCOMPARE(saved().value(QLatin1String("own")).toInt(), 1);

        // libxkbcommon takes the layout "us" for an empty text, so the page shows and keeps it.
        QVERIFY(write(R"({"input": {"xkbLayout": ""}})"));
        keyboard.discard();
        QCOMPARE(keyboard.layouts(), QStringList{QStringLiteral("English (US)")});
        QVERIFY(!keyboard.isDirty());
        QVERIFY(keyboard.addLayout(QStringLiteral("de,")));
        keyboard.apply();
        QCOMPARE(saved().value(QLatin1String("xkbLayout")).toString(), QStringLiteral("us,de"));

        QVERIFY(!KeyboardCatalog::systemFolders().isEmpty());
    }

    void testLiveIpcRoundTripWithHeadlessCompositor()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QVERIFY(QFile::setPermissions(dir.path(),
                                      QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const QByteArray prevRuntimeDir = qgetenv("XDG_RUNTIME_DIR");
        const bool hadRuntimeDir = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
        qputenv("XDG_RUNTIME_DIR", dir.path().toUtf8());
        auto runtimeGuard = qScopeGuard([&]() {
            if (hadRuntimeDir) {
                qputenv("XDG_RUNTIME_DIR", prevRuntimeDir);
            } else {
                qunsetenv("XDG_RUNTIME_DIR");
            }
        });
        const QString cfgPath = dir.filePath(QStringLiteral("config.json"));
        const QString sockPath = dir.filePath(QStringLiteral("phosphor-control-test.sock"));

        Compositor comp;
        OutputSpec spec;
        spec.name = "HEADLESS-1";
        spec.make = "PhosphorTest";
        spec.model = "VirtualPanel";
        spec.serial = "SN-001";
        spec.width = 1920;
        spec.height = 1080;
        spec.scale = 1.0;
        spec.modes = {
            OutputModeInfo{1920, 1080, 60000, true},
            OutputModeInfo{2560, 1440, 120000, false},
        };
        std::vector<OutputSpec> specs{spec};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        QCOMPARE(comp.outputs().size(), std::size_t{1});
        const OutputId oid = comp.outputs().ids().front();
        QVERIFY(oid.isValid());

        SessionManagerOptions sessOpts;
        SessionManager sessionMgr(&comp, std::move(sessOpts));
        QVERIFY(sessionMgr.start());
        PluginHost pluginHost(&comp);

        PhosphorConfigManager configMgr(cfgPath);
        QVERIFY(configMgr.reload());
        configMgr.applyTo(comp, nullptr, &sessionMgr);

        PhosphorIpc::IpcRouter router;
        OutputsIpcTarget outputsTarget(&comp, nullptr, &router);
        ConfigIpcTarget configTarget(&configMgr, &comp, nullptr, &sessionMgr, &router);
        configTarget.setPluginHost(&pluginHost);
        const std::unique_ptr<ConfigFileWatcher> watcher = follow(configMgr, configTarget);
        BindsIpcTarget bindsTarget(&comp, &router);
        EffectsIpcTarget effectsTarget(&comp, &router);
        AccessibilityIpcTarget a11yTarget(&comp, &router);
        InputIpcTarget inputTarget(&comp, &router);
        SessionIpcTarget sessionTarget(&comp, &sessionMgr, &router);
        PluginsIpcTarget pluginsTarget(&pluginHost, &router);
        QVERIFY(router.registerTarget(QStringLiteral("outputs"), &outputsTarget));
        QVERIFY(router.registerTarget(QStringLiteral("config"), &configTarget));
        QVERIFY(router.registerTarget(QStringLiteral("binds"), &bindsTarget));
        QVERIFY(router.registerTarget(QStringLiteral("effects"), &effectsTarget));
        QVERIFY(router.registerTarget(QStringLiteral("accessibility"), &a11yTarget));
        QVERIFY(router.registerTarget(QStringLiteral("input"), &inputTarget));
        QVERIFY(router.registerTarget(QStringLiteral("session"), &sessionTarget));
        QVERIFY(router.registerTarget(QStringLiteral("plugins"), &pluginsTarget));
        QVERIFY(router.start(sockPath));

        PhosphorIpcBridge ipc(sockPath);
        PhosphorConfigStore store(cfgPath);
        OutputsPageController outputsCtrl(QStringLiteral("phosphor:outputs"), &store, &ipc);
        EffectsPageController effectsCtrl(QStringLiteral("phosphor:effects"), &store, &ipc);
        BindsPageController bindsCtrl(QStringLiteral("phosphor:binds"), &store, &ipc);
        AccessibilityPageController a11yCtrl(QStringLiteral("phosphor:accessibility"), &store);
        SessionPageController sessionCtrl(QStringLiteral("phosphor:session"), &store, &ipc);
        PluginsPageController pluginsCtrl(QStringLiteral("phosphor:plugins"), &store, &ipc);

        ipc.start();
        QTRY_VERIFY_WITH_TIMEOUT(ipc.isConnected(), 2000);
        QTRY_COMPARE_WITH_TIMEOUT(outputsCtrl.outputs().size(), 1, 2000);
        const QVariantMap firstOut = outputsCtrl.outputs().first().toMap();
        QCOMPARE(firstOut.value(QLatin1String("name")).toString(), QStringLiteral("HEADLESS-1"));
        QCOMPARE(firstOut.value(QLatin1String("modes")).toList().size(), 2);

        // Live output scale via IPC, then snapshot to config.json and verify persistence.
        QSignalSpy liveSpy(&outputsCtrl, &OutputsPageController::liveActionFinished);
        outputsCtrl.applyOutputScale(QStringLiteral("HEADLESS-1"), 1.5);
        QTRY_COMPARE_WITH_TIMEOUT(liveSpy.count(), 1, 2000);
        QCOMPARE(liveSpy.first().first().toBool(), true);
        QVERIFY(std::abs(comp.outputs().hot(oid)->fractionalScale - 1.5) < 1e-3);
        QTRY_VERIFY_WITH_TIMEOUT(
            std::abs(outputsCtrl.outputs().first().toMap().value(QLatin1String("scale")).toDouble() - 1.5) < 1e-3,
            2000);
        QVERIFY(outputsCtrl.saveOutputConfig(QStringLiteral("HEADLESS-1")));
        QCOMPARE(outputsCtrl.savedOutputs().size(), 1);
        QCOMPARE(outputsCtrl.savedOutputs().first().toMap().value(QLatin1String("serial")).toString(),
                 QStringLiteral("SN-001"));

        // Display policy apply pushes VRR + tearing live and persists both display and outputs to config.json.
        outputsCtrl.setVrrMode(QStringLiteral("on-demand"));
        outputsCtrl.setAllowTearing(true);
        outputsCtrl.setHdr(true);
        outputsCtrl.setSdrBrightnessNits(250.0);
        outputsCtrl.apply();
        QTRY_COMPARE_WITH_TIMEOUT(comp.vrrMode(), VrrMode::OnDemand, 2000);
        QTRY_COMPARE_WITH_TIMEOUT(comp.allowTearing(), true, 2000);
        QTRY_COMPARE_WITH_TIMEOUT(configMgr.data().outputs.size(), std::size_t{1}, 2000);

        // Live per-output Tier 2D actions via OutputsPageController IPC.
        outputsCtrl.applyOutputVrr(QStringLiteral("HEADLESS-1"), QStringLiteral("fullscreen"));
        QTRY_VERIFY_WITH_TIMEOUT(comp.outputs().hot(oid)->vrrOverride.has_value()
                                     && *comp.outputs().hot(oid)->vrrOverride == VrrMode::Fullscreen,
                                 2000);
        outputsCtrl.applyOutputDirectScanout(QStringLiteral("HEADLESS-1"), QStringLiteral("off"));
        QTRY_VERIFY_WITH_TIMEOUT(comp.outputs().hot(oid)->directScanoutOverride.has_value()
                                     && !*comp.outputs().hot(oid)->directScanoutOverride,
                                 2000);
        outputsCtrl.applyOutputColorManagement(QStringLiteral("HEADLESS-1"), 0.05, 800.0, false);
        QTRY_COMPARE_WITH_TIMEOUT(comp.outputs().hot(oid)->nightLightEnabled, false, 2000);
        outputsCtrl.addOutputCustomMode(QStringLiteral("HEADLESS-1"), 1600, 900, 75000);
        QTRY_VERIFY_WITH_TIMEOUT(comp.outputs().cold(oid)->modes.size() >= 3, 2000);

        // Accessibility live apply round-trip.
        a11yCtrl.setZoomFactor(2.0);
        a11yCtrl.setColorFilter(QStringLiteral("grayscale"));
        a11yCtrl.setReducedMotion(true);
        a11yCtrl.apply();
        QTRY_VERIFY_WITH_TIMEOUT(std::abs(comp.accessibilityState().zoomFactor - 2.0f) < 1e-3f, 2000);
        QTRY_COMPARE_WITH_TIMEOUT(comp.accessibilityState().grayscale, true, 2000);
        QTRY_COMPARE_WITH_TIMEOUT(comp.accessibilityState().reducedMotion, true, 2000);
        QVERIFY(!a11yCtrl.isDirty());

        // Session live apply pushes idle timeouts to SessionManager .
        sessionCtrl.setIdleLockTimeoutSec(120);
        sessionCtrl.setIdleDpmsTimeoutSec(240);
        sessionCtrl.apply();
        QTRY_COMPARE_WITH_TIMEOUT(sessionMgr.idleLockTimeoutSec(), 120, 2000);
        QTRY_COMPARE_WITH_TIMEOUT(sessionMgr.idleDpmsTimeoutSec(), 240, 2000);

        // Plugins live apply pushes timeout and memory cap to PluginHost.
        pluginsCtrl.setTimeoutMs(300);
        pluginsCtrl.setMemoryCapMiB(48);
        pluginsCtrl.apply();
        QTRY_COMPARE_WITH_TIMEOUT(pluginHost.config().timeoutMs, 300, 2000);
        QTRY_COMPARE_WITH_TIMEOUT(pluginHost.config().memoryCapMiB, 48, 2000);

        // Effects apply pushes blur and wobbly live.
        effectsCtrl.setBlurEnabled(true);
        effectsCtrl.setBlurRadiusPx(24);
        effectsCtrl.setBlurStrength(0.6);
        effectsCtrl.setWobblyEnabled(true);
        effectsCtrl.apply();
        QTRY_COMPARE_WITH_TIMEOUT(comp.effectsConfig().wobblyEnabled, true, 2000);
        QTRY_COMPARE_WITH_TIMEOUT(comp.effectsConfig().blurRadiusPx, std::uint16_t{24}, 2000);

        // Binds apply live; submap IPC round-trips.
        QVERIFY(bindsCtrl.addBind(QStringLiteral("Super+T"), QStringLiteral("afterglow")));
        bindsCtrl.apply();
        QTRY_VERIFY_WITH_TIMEOUT(
            std::ranges::contains(bindsCtrl.liveBinds(), QStringList{QStringLiteral("afterglow")},
                                  [](const QVariant& bind) {
                                      return bind.toMap().value(QStringLiteral("command")).toStringList();
                                  }),
            2000);

        comp.input().setActiveSubmap("resize");
        QTRY_COMPARE_WITH_TIMEOUT(bindsCtrl.activeSubmap(), QStringLiteral("resize"), 2000);
        bindsCtrl.resetActiveSubmap();
        QTRY_COMPARE_WITH_TIMEOUT(bindsCtrl.activeSubmap(), QString(), 2000);

        // InputIpcTarget live query (status, devices, cursorThemes) + PointerLookDomain live apply.
        {
            PointerLookDomain liveCursor(&store, &ipc);
            liveCursor.setTheme(QStringLiteral("TestCursor"));
            liveCursor.setSize(40);
            liveCursor.setShakeToFind(true);
            liveCursor.apply();
            QTRY_COMPARE_WITH_TIMEOUT(comp.input().cursorConfig().size, 40, 2000);
            QTRY_COMPARE_WITH_TIMEOUT(comp.input().cursorConfig().shakeToFind, true, 2000);
            QTRY_COMPARE_WITH_TIMEOUT(sessionMgr.cursorTheme(), QStringLiteral("TestCursor"), 2000);
            QTRY_COMPARE_WITH_TIMEOUT(sessionMgr.cursorSize(), 40, 2000);

            const QVariantMap inputStatus =
                router.invoke(QStringLiteral("input"), QStringLiteral("status"), {}).toMap();
            QCOMPARE(inputStatus.value(QStringLiteral("cursorTheme")).toString(), QStringLiteral("TestCursor"));
            QCOMPARE(inputStatus.value(QStringLiteral("cursorSize")).toInt(), 40);
            QVERIFY(router.invoke(QStringLiteral("input"), QStringLiteral("devices"), {}).isValid());
            QVERIFY(router.invoke(QStringLiteral("input"), QStringLiteral("cursorThemes"), {}).isValid());
        }

        // CompatibilityPageController live validation via config.validate IPC.
        {
            CompatibilityPageController liveCompat(QStringLiteral("phosphor:compatibility"), &store, &ipc);
            liveCompat.validateConfig();
            QTRY_VERIFY_WITH_TIMEOUT(!liveCompat.validationSummary().isEmpty(), 2000);
            QCOMPARE(liveCompat.validationValid(), true);
        }

        ipc.stop();
        router.stop();
        router.unregisterTarget(QStringLiteral("plugins"), &pluginsTarget);
        router.unregisterTarget(QStringLiteral("session"), &sessionTarget);
        router.unregisterTarget(QStringLiteral("input"), &inputTarget);
        router.unregisterTarget(QStringLiteral("accessibility"), &a11yTarget);
        router.unregisterTarget(QStringLiteral("effects"), &effectsTarget);
        router.unregisterTarget(QStringLiteral("binds"), &bindsTarget);
        router.unregisterTarget(QStringLiteral("config"), &configTarget);
        router.unregisterTarget(QStringLiteral("outputs"), &outputsTarget);
        sessionMgr.stop();
    }

    void tier2dOutputsAndDecorationsControllers()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString cfgPath = dir.filePath(QStringLiteral("config.json"));

        // Seed unknown keys in both decorations and windows to verify preservation.
        {
            QFile f(cfgPath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(R"json({
                "decorations": {"customUnknownDec": "keep"},
                "windows": {"customUnknownWin": 99}
            })json");
        }

        // Create a discoverable SVG decoration theme pack in a custom theme folder.
        const QString themeRoot = dir.filePath(QStringLiteral("themes"));
        const QString packDir = QDir(themeRoot).filePath(QStringLiteral("aurora-svg"));
        QVERIFY(QDir().mkpath(packDir));
        {
            QFile mf(QDir(packDir).filePath(QStringLiteral("manifest.json")));
            QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
            mf.write(R"json({"id": "aurora-svg", "name": "Aurora SVG", "description": "Glow frame"})json");
        }

        PhosphorConfigStore store(cfgPath);

        // 1. OutputsPageController: display profiles, new-output fallback, on-demand VRR, extended saved output fields.
        {
            OutputsPageController outCtrl(QStringLiteral("phosphor:outputs"), &store, nullptr);
            outCtrl.setVrrMode(QStringLiteral("on-demand"));
            outCtrl.setFallbackPlacement(QStringLiteral("mirror-primary"));
            outCtrl.setFallbackScale(1.5);
            outCtrl.setFallbackVrr(QStringLiteral("fullscreen"));
            outCtrl.setFallbackHdr(QStringLiteral("on"));
            QVERIFY(outCtrl.upsertSavedOutput(QVariantMap{
                {QStringLiteral("name"), QStringLiteral("DP-1")},
                {QStringLiteral("primary"), true},
                {QStringLiteral("vrr"), QStringLiteral("on-demand")},
                {QStringLiteral("directScanout"), false},
                {QStringLiteral("nightLight"), false},
            }));
            QVERIFY(outCtrl.saveDisplayProfile(QStringLiteral("DeskDock")));
            QCOMPARE(outCtrl.activeDisplayProfile(), QStringLiteral("DeskDock"));
            QCOMPARE(outCtrl.displayProfiles().size(), 1);
            QVERIFY(outCtrl.isDirty());
            outCtrl.apply();
            QVERIFY(!outCtrl.isDirty());

            // Reload into a fresh controller and verify full persistence.
            OutputsPageController reloaded(QStringLiteral("phosphor:outputs"), &store, nullptr);
            QCOMPARE(reloaded.vrrMode(), QStringLiteral("on-demand"));
            QCOMPARE(reloaded.fallbackPlacement(), QStringLiteral("mirror-primary"));
            QVERIFY(std::abs(reloaded.fallbackScale() - 1.5) < 1e-3);
            QCOMPARE(reloaded.fallbackVrr(), QStringLiteral("fullscreen"));
            QCOMPARE(reloaded.fallbackHdr(), QStringLiteral("on"));
            QCOMPARE(reloaded.activeDisplayProfile(), QStringLiteral("DeskDock"));
            QCOMPARE(reloaded.displayProfiles().size(), 1);
            QCOMPARE(reloaded.savedOutputs().size(), 1);
            QCOMPARE(reloaded.savedOutputs().first().toMap().value(QStringLiteral("nightLight")).toBool(), false);

            // Remove profile clears activeDisplayProfile and persists cleanly.
            QVERIFY(reloaded.removeDisplayProfile(QStringLiteral("DeskDock")));
            QCOMPARE(reloaded.activeDisplayProfile(), QString());
            reloaded.discard();
            QCOMPARE(reloaded.displayProfiles().size(), 1);
        }

        // 2. DecorationsPageController: SVG theme discovery, titlebar buttons, window behavior, unknown-key
        // preservation.
        {
            DecorationsPageController decCtrl(QStringLiteral("phosphor:decorations"), &store);
            QVERIFY(decCtrl.addThemeSearchPath(themeRoot));
            bool foundAurora = false;
            for (const QVariant& item : decCtrl.availableDecorationThemes()) {
                if (item.toMap().value(QStringLiteral("id")).toString() == QLatin1String("aurora-svg")) {
                    foundAurora = true;
                }
            }
            QVERIFY(foundAurora);

            decCtrl.setDecorationTheme(QStringLiteral("aurora-svg"));
            decCtrl.setThemeFollowsPalette(false);
            QVERIFY(decCtrl.addTitlebarButton(QStringLiteral("left"), QStringLiteral("pin")));
            QVERIFY(decCtrl.addTitlebarButton(QStringLiteral("right"), QStringLiteral("shade")));
            QVERIFY(decCtrl.moveTitlebarButton(QStringLiteral("right"), 3, -1));
            QVERIFY(decCtrl.moveTitlebarButtonToOtherSide(QStringLiteral("left"), 0));
            QVERIFY(decCtrl.rightButtons().contains(QStringLiteral("pin")));
            decCtrl.setTitlebarDoubleClick(QStringLiteral("maximize"));
            decCtrl.setTitlebarMiddleClick(QStringLiteral("minimize"));
            decCtrl.setTitlebarWheelUp(QStringLiteral("shade"));
            decCtrl.setTitlebarWheelDown(QStringLiteral("lower"));
            decCtrl.setFloatingPlacement(QStringLiteral("smart"));
            decCtrl.setResizeBorderPx(14);
            decCtrl.setSnapResistancePx(22);
            decCtrl.setInactiveDimStrength(0.4);
            decCtrl.setInactiveDimDurationMs(240);
            decCtrl.apply();
            QVERIFY(!decCtrl.isDirty());

            QJsonObject root;
            QString err;
            QVERIFY(store.readRoot(root, err));
            QCOMPARE(
                root.value(QLatin1String("decorations")).toObject().value(QLatin1String("customUnknownDec")).toString(),
                QStringLiteral("keep"));
            QCOMPARE(root.value(QLatin1String("windows")).toObject().value(QLatin1String("customUnknownWin")).toInt(),
                     99);
            QCOMPARE(
                root.value(QLatin1String("decorations")).toObject().value(QLatin1String("decorationTheme")).toString(),
                QStringLiteral("aurora-svg"));
            QCOMPARE(
                root.value(QLatin1String("windows")).toObject().value(QLatin1String("floatingPlacement")).toString(),
                QStringLiteral("smart"));

            DecorationsPageController decReloaded(QStringLiteral("phosphor:decorations"), &store);
            QCOMPARE(decReloaded.decorationTheme(), QStringLiteral("aurora-svg"));
            QCOMPARE(decReloaded.themeFollowsPalette(), false);
            QCOMPARE(decReloaded.titlebarDoubleClick(), QStringLiteral("maximize"));
            QCOMPARE(decReloaded.titlebarMiddleClick(), QStringLiteral("minimize"));
            QCOMPARE(decReloaded.floatingPlacement(), QStringLiteral("smart"));
            QCOMPARE(decReloaded.resizeBorderPx(), 14);
            QCOMPARE(decReloaded.snapResistancePx(), 22);
            QVERIFY(std::abs(decReloaded.inactiveDimStrength() - 0.4) < 1e-3);
            QCOMPARE(decReloaded.inactiveDimDurationMs(), 240);

            decReloaded.resetToDefaults();
            QCOMPARE(decReloaded.decorationTheme(), QString());
            QCOMPARE(decReloaded.titlebarDoubleClick(), QStringLiteral("maximize"));
            QCOMPARE(decReloaded.titlebarMiddleClick(), QStringLiteral("lower"));
            QCOMPARE(decReloaded.floatingPlacement(), QStringLiteral("cascade"));

            // Sparse surface-pack persistence & "phosphor" theme normalization:
            // Unrelated edits (setCompact) and resetToDefaults()+apply() must NOT emit borderPack/shadowPack/
            // surfacePackPaths into config.json, keeping the "phosphor" preset active even when packs are installed.
            const QString packXdg = dir.filePath(QStringLiteral("sparse-xdg"));
            const QString packSurf = packXdg + QStringLiteral("/phosphor-works/shaders/surface/border");
            QVERIFY(QDir().mkpath(packSurf));
            {
                QFile pf(packSurf + QStringLiteral("/metadata.json"));
                QVERIFY(pf.open(QIODevice::WriteOnly | QIODevice::Truncate));
                pf.write(R"json({
                    "id": "border",
                    "name": "Border",
                    "fragmentShader": "effect.frag",
                    "parameters": [
                        { "id": "borderWidth", "type": "int", "default": 5 },
                        { "id": "cornerRadius", "type": "int", "default": 4 }
                    ]
                })json");
                QFile sf(packSurf + QStringLiteral("/effect.frag"));
                QVERIFY(sf.open(QIODevice::WriteOnly | QIODevice::Truncate));
                sf.write("// stub\n");
            }
            const QByteArray prevXdg = qgetenv("XDG_DATA_HOME");
            qputenv("XDG_DATA_HOME", packXdg.toUtf8());
            auto restoreSparseXdg = qScopeGuard([&]() {
                if (prevXdg.isEmpty()) {
                    qunsetenv("XDG_DATA_HOME");
                } else {
                    qputenv("XDG_DATA_HOME", prevXdg);
                }
            });

            const QString sparseCfgPath = dir.filePath(QStringLiteral("sparse-phosphor.json"));
            PhosphorConfigStore sparseStore(sparseCfgPath);
            DecorationsPageController sparseDeco(QStringLiteral("phosphor:decorations"), &sparseStore);
            sparseDeco.setCompact(true);
            sparseDeco.apply();
            QJsonObject sparseRoot;
            QString sparseErr;
            QVERIFY(sparseStore.readRoot(sparseRoot, sparseErr));
            const QJsonObject sparseDecObj = sparseRoot.value(QLatin1String("decorations")).toObject();
            QVERIFY(!sparseDecObj.contains(QLatin1String("borderPack")));
            QVERIFY(!sparseDecObj.contains(QLatin1String("shadowPack")));
            QVERIFY(!sparseDecObj.contains(QLatin1String("surfacePackPaths")));

            PhosphorConfigManager sparseMgr(sparseCfgPath);
            QVERIFY(sparseMgr.reload());
            QVERIFY(sparseMgr.loadedSurfacePacks().isEmpty());
            QCOMPARE(sparseMgr.data().decorationStyle.borderWidth, 1);
            QCOMPARE(sparseMgr.data().decorationStyle.cornerRadii[0], std::uint16_t{14});
            QCOMPARE(sparseMgr.data().decorationStyle.resolvedTitleBarHeight(), 30);

            // Setting a custom borderPack and then resetting to defaults + apply removes surface-pack keys cleanly.
            sparseDeco.setBorderPack(QStringLiteral("border-rgb"));
            sparseDeco.addSurfacePackPath(packXdg);
            sparseDeco.apply();
            sparseDeco.resetToDefaults();
            sparseDeco.apply();
            QVERIFY(sparseStore.readRoot(sparseRoot, sparseErr));
            const QJsonObject resetDecObj = sparseRoot.value(QLatin1String("decorations")).toObject();
            QVERIFY(!resetDecObj.contains(QLatin1String("borderPack")));
            QVERIFY(!resetDecObj.contains(QLatin1String("shadowPack")));
            QVERIFY(!resetDecObj.contains(QLatin1String("surfacePackPaths")));
            QVERIFY(sparseMgr.reload());
            QVERIFY(sparseMgr.loadedSurfacePacks().isEmpty());
            QCOMPARE(sparseMgr.data().decorationStyle.borderWidth, 1);
            QCOMPARE(sparseMgr.data().decorationStyle.cornerRadii[0], std::uint16_t{14});

            // Explicit "borderPack": "border" in config.json survives an unrelated edit.
            const QString explicitBorderCfgPath = dir.filePath(QStringLiteral("explicit-border-pack.json"));
            {
                QFile ef(explicitBorderCfgPath);
                QVERIFY(ef.open(QIODevice::WriteOnly | QIODevice::Truncate));
                ef.write(R"json({ "decorations": { "borderPack": "border" } })json");
            }
            PhosphorConfigStore explicitBorderStore(explicitBorderCfgPath);
            DecorationsPageController explicitBorderDeco(QStringLiteral("phosphor:decorations"), &explicitBorderStore);
            explicitBorderDeco.setCompact(true);
            explicitBorderDeco.apply();
            QJsonObject explicitBorderRoot;
            QVERIFY(explicitBorderStore.readRoot(explicitBorderRoot, sparseErr));
            QCOMPARE(explicitBorderRoot.value(QLatin1String("decorations"))
                         .toObject()
                         .value(QLatin1String("borderPack"))
                         .toString(),
                     QStringLiteral("border"));

            // Loading "decorationTheme": "phosphor" normalizes to built-in empty ID without dirtying state.
            const QString normCfgPath = dir.filePath(QStringLiteral("norm-phosphor.json"));
            {
                QFile nf(normCfgPath);
                QVERIFY(nf.open(QIODevice::WriteOnly | QIODevice::Truncate));
                nf.write(R"json({ "decorations": { "decorationTheme": "Phosphor" } })json");
            }
            PhosphorConfigStore normStore(normCfgPath);
            DecorationsPageController normDeco(QStringLiteral("phosphor:decorations"), &normStore);
            QCOMPARE(normDeco.decorationTheme(), QString());
            QVERIFY(!normDeco.isDirty());
            normDeco.setDecorationTheme(QStringLiteral("phosphor"));
            QCOMPARE(normDeco.decorationTheme(), QString());
            QVERIFY(!normDeco.isDirty());
            normDeco.resetToDefaults();
            QCOMPARE(normDeco.decorationTheme(), QString());
        }

        // 3. Offline CompatibilityPageController validation accepts the Tier 2D keys without a warning,
        //    and rejects invalid Tier 2D windows / newOutputFallback values.
        {
            CompatibilityPageController compat(QStringLiteral("phosphor:compatibility"), &store, nullptr);
            compat.validateConfig();
            QCOMPARE(compat.validationValid(), true);
            // Only the names that this test made up, as the compositor reports them.
            QStringList names;
            for (const QVariant& line : compat.validationDiagnostics()) {
                QCOMPARE(line.toMap().value(QStringLiteral("severity")).toString(), QStringLiteral("warning"));
                names.append(line.toMap().value(QStringLiteral("path")).toString());
            }
            QCOMPARE(names,
                     QStringList(
                         {QStringLiteral("decorations.customUnknownDec"), QStringLiteral("windows.customUnknownWin")}));

            const QString badPath = dir.filePath(QStringLiteral("bad-tier2d.json"));
            QFile bf(badPath);
            QVERIFY(bf.open(QIODevice::WriteOnly | QIODevice::Truncate));
            bf.write(R"json({
                "windows": {"floatingPlacement": "diagonal", "resizeBorderPx": "bad"},
                "display": {"newOutputFallback": {"placement": "diagonal"}}
            })json");
            bf.close();
            PhosphorConfigStore badStore(badPath);
            CompatibilityPageController badCompat(QStringLiteral("phosphor:compatibility"), &badStore, nullptr);
            badCompat.validateConfig();
            QCOMPARE(badCompat.validationValid(), false);
            QVERIFY(badCompat.validationDiagnostics().size() >= 3);
        }

        // 4. Reverting newOutputFallback to defaults removes managed keys while preserving transform/unknown keys.
        {
            const QString fbPath = dir.filePath(QStringLiteral("fb-preserve.json"));
            QFile ff(fbPath);
            QVERIFY(ff.open(QIODevice::WriteOnly | QIODevice::Truncate));
            ff.write(R"json({
                "display": {
                    "newOutputFallback": {"placement": "below", "transform": "90", "customFb": 7}
                }
            })json");
            ff.close();
            PhosphorConfigStore fbStore(fbPath);
            OutputsPageController fbCtrl(QStringLiteral("phosphor:outputs"), &fbStore, nullptr);
            fbCtrl.resetToDefaults();
            QVERIFY(fbCtrl.isDirty());
            fbCtrl.apply();
            QJsonObject root;
            QString err;
            QVERIFY(fbStore.readRoot(root, err));
            const QJsonObject fbObj =
                root.value(QLatin1String("display")).toObject().value(QLatin1String("newOutputFallback")).toObject();
            QVERIFY(!fbObj.contains(QLatin1String("placement")));
            QCOMPARE(fbObj.value(QLatin1String("transform")).toString(), QStringLiteral("90"));
            QCOMPARE(fbObj.value(QLatin1String("customFb")).toInt(), 7);
            // The reset left nothing to save.
            QVERIFY(!fbCtrl.isDirty());
            fbCtrl.resetToDefaults();
            QVERIFY(!fbCtrl.isDirty());
        }
        // A file that becomes empty stays, and the error names it.
        {
            const QString path = dir.filePath(QStringLiteral("emptied.json"));
            const auto write = [&path](const QByteArray& text) {
                QFile file(path);
                return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(text) == text.size();
            };
            QVERIFY(write(R"json({"focus": {"mode": "click"}})json"));
            PhosphorConfigStore emptied(path);
            QJsonObject root;
            QString err;
            QVERIFY(emptied.readRoot(root, err));
            QVERIFY(write(" \n"));
            QVERIFY(!emptied.writeSectionObject(QStringLiteral("gaps"), {{QStringLiteral("inner"), 4}}, err));
            QCOMPARE(err, QStringLiteral("Could not read Phosphor configuration file: %1 is empty").arg(path));
            QCOMPARE(QFileInfo(path).size(), 2);
        }
        // The default placement in the file is a rule of the user too. A reset takes it out, and no other edit does.
        {
            const QString fbPath = dir.filePath(QStringLiteral("fb-default.json"));
            QFile ff(fbPath);
            QVERIFY(ff.open(QIODevice::WriteOnly | QIODevice::Truncate));
            ff.write(R"json({"display": {"newOutputFallback": {"placement": "right", "scale": 2}}})json");
            ff.close();
            PhosphorConfigStore fbStore(fbPath);
            OutputsPageController fbCtrl(QStringLiteral("phosphor:outputs"), &fbStore, nullptr);
            const auto fallback = [&fbStore] {
                QJsonObject root;
                QString err;
                const bool isRead = fbStore.readRoot(root, err);
                return isRead
                    ? root.value(QLatin1String("display")).toObject().value(QLatin1String("newOutputFallback"))
                    : QJsonValue(err);
            };
            fbCtrl.setFallbackPlacement(QStringLiteral("left"));
            QVERIFY(fbCtrl.isDirty());
            fbCtrl.setFallbackPlacement(QStringLiteral("right"));
            QVERIFY(!fbCtrl.isDirty());
            fbCtrl.setFallbackScale(0.0);
            fbCtrl.apply();
            QCOMPARE(fallback().toObject(), QJsonObject({{QStringLiteral("placement"), QStringLiteral("right")}}));
            fbCtrl.resetToDefaults();
            QVERIFY(fbCtrl.isDirty());
            fbCtrl.apply();
            QVERIFY(fallback().isUndefined());
            QVERIFY(!fbCtrl.isDirty());
        }
    }

    void testWorkspace119GapClosureControllersAndPlugins()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString cfgPath = dir.filePath(QStringLiteral("config.json"));
        PhosphorConfigStore store(cfgPath);

        // 1. AppearancePageController (Fonts and icons) staging, persistence, discard, reset.
        AppearancePageController appCtrl(QStringLiteral("phosphor:appearance"), &store);
        QVERIFY(!appCtrl.isDirty());
        // The default is the bundled font, which has no name in the file.
        QCOMPARE(appCtrl.fixedWidthFont(), QString());
        QCOMPARE(appCtrl.portalColorScheme(), QStringLiteral("follow"));

        appCtrl.setFixedWidthFont(QStringLiteral("Iosevka"));
        appCtrl.setFixedWidthFontSize(12);
        appCtrl.setSubpixelRendering(QStringLiteral("grayscale"));
        appCtrl.setFontHinting(QStringLiteral("full"));
        appCtrl.setIconTheme(QStringLiteral("Papirus-Dark"));
        appCtrl.setPortalColorScheme(QStringLiteral("dark"));
        QVERIFY(appCtrl.isDirty());
        appCtrl.apply();
        QVERIFY(!appCtrl.isDirty());

        AppearancePageController appReload(QStringLiteral("phosphor:appearance"), &store);
        QCOMPARE(appReload.fixedWidthFont(), QStringLiteral("Iosevka"));
        QCOMPARE(appReload.fixedWidthFontSize(), 12);
        // The user goes back to the bundled font, and then to the saved one.
        appReload.setFixedWidthFont(QString());
        QCOMPARE(appReload.fixedWidthFont(), QString());
        QVERIFY(appReload.isDirty());
        appReload.setFixedWidthFont(QStringLiteral("Iosevka"));
        QVERIFY(!appReload.isDirty());
        QCOMPARE(appReload.subpixelRendering(), QStringLiteral("grayscale"));
        QCOMPARE(appReload.fontHinting(), QStringLiteral("full"));
        QCOMPARE(appReload.iconTheme(), QStringLiteral("Papirus-Dark"));
        QCOMPARE(appReload.portalColorScheme(), QStringLiteral("dark"));

        appReload.resetToDefaults();
        QVERIFY(appReload.isDirty());
        appReload.apply();
        QJsonObject rootAfterReset;
        QString err;
        QVERIFY(store.readRoot(rootAfterReset, err));
        QVERIFY(!rootAfterReset.contains(QLatin1String("appearance")));

        // 2. GesturesPageController screen-edge triggers persistence.
        GesturesPageController gestCtrl(QStringLiteral("phosphor:gestures"), &store);
        gestCtrl.setEdgeTop(QStringLiteral("overview"));
        gestCtrl.setEdgeBottom(QStringLiteral("lock"));
        gestCtrl.setEdgeLeft(QStringLiteral("workspace-prev"));
        gestCtrl.setEdgeRight(QStringLiteral("workspace-next"));
        QVERIFY(gestCtrl.isDirty());
        gestCtrl.apply();

        GesturesPageController gestReload(QStringLiteral("phosphor:gestures"), &store);
        QCOMPARE(gestReload.edgeTop(), QStringLiteral("overview"));
        QCOMPARE(gestReload.edgeBottom(), QStringLiteral("lock"));
        QCOMPARE(gestReload.edgeLeft(), QStringLiteral("workspace-prev"));
        QCOMPARE(gestReload.edgeRight(), QStringLiteral("workspace-next"));

        // 3. BindsPageController accepts plugin:<id>:<action> actions through addBindEx.
        BindsPageController bindsCtrl(QStringLiteral("phosphor:binds"), &store, nullptr);
        QVERIFY(bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+P")},
            {QStringLiteral("action"), QStringLiteral("plugin:my-plug:toggle")},
        }));
        QVERIFY(bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+O")},
            {QStringLiteral("action"), QStringLiteral("plugin:my_plug:run_cmd extra-arg")},
        }));
        QVERIFY(!bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+I")},
            {QStringLiteral("action"), QStringLiteral("plugin::missing")},
        }));
        QVERIFY(!bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+U")},
            {QStringLiteral("action"), QStringLiteral("plugin:onlyone")},
        }));
        QVERIFY(bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+1")},
            {QStringLiteral("action"), QStringLiteral("layout-mode scroll")},
        }));
        QVERIFY(bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+2")},
            {QStringLiteral("action"), QStringLiteral("layout-mode luau custom/grid.luau")},
        }));
        QVERIFY(bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+3")},
            {QStringLiteral("action"), QStringLiteral("layout-mode-next")},
        }));
        QVERIFY(bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+4")},
            {QStringLiteral("action"), QStringLiteral("tab-group-next")},
        }));
        QVERIFY(bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+5")},
            {QStringLiteral("action"), QStringLiteral("tag-view code")},
        }));
        QVERIFY(bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+6")},
            {QStringLiteral("action"), QStringLiteral("tag-toggle docs")},
        }));
        QVERIFY(bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+7")},
            {QStringLiteral("action"), QStringLiteral("tag-clear")},
        }));
        QVERIFY(!bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+8")},
            {QStringLiteral("action"), QStringLiteral("tag-view bad/tag")},
        }));
        QVERIFY(!bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+9")},
            {QStringLiteral("action"), QStringLiteral("layout-mode bogus")},
        }));
        QVERIFY(!bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+0")},
            {QStringLiteral("action"), QStringLiteral("layout-mode luau ../escape.luau")},
        }));
        QVERIFY(!bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+Minus")},
            {QStringLiteral("action"), QStringLiteral("layout-mode scroll trailing")},
        }));
        bool hasTogglePipAction = false;
        bool hasTogglePrivateAction = false;
        bool hasFocusLeftAction = false;
        bool hasFocusRightAction = false;
        bool hasFocusUpAction = false;
        bool hasFocusDownAction = false;
        for (const QVariant& opt : bindsCtrl.availableActions()) {
            const QString val = opt.toMap().value(QStringLiteral("value")).toString();
            if (val == QStringLiteral("toggle-pip")) {
                hasTogglePipAction = true;
            } else if (val == QStringLiteral("toggle-private")) {
                hasTogglePrivateAction = true;
            } else if (val == QStringLiteral("focus-left")) {
                hasFocusLeftAction = true;
            } else if (val == QStringLiteral("focus-right")) {
                hasFocusRightAction = true;
            } else if (val == QStringLiteral("focus-up")) {
                hasFocusUpAction = true;
            } else if (val == QStringLiteral("focus-down")) {
                hasFocusDownAction = true;
            }
        }
        QVERIFY(hasTogglePipAction);
        QVERIFY(hasTogglePrivateAction);
        QVERIFY(hasFocusLeftAction);
        QVERIFY(hasFocusRightAction);
        QVERIFY(hasFocusUpAction);
        QVERIFY(hasFocusDownAction);
        QVERIFY(bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+Equal")},
            {QStringLiteral("action"), QStringLiteral("toggle-pip")},
        }));
        QVERIFY(bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+BackSpace")},
            {QStringLiteral("action"), QStringLiteral("toggle-private")},
        }));
        QVERIFY(bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+H")},
            {QStringLiteral("action"), QStringLiteral("focus-left")},
        }));
        QVERIFY(bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+L")},
            {QStringLiteral("action"), QStringLiteral("focus-right")},
        }));
        QVERIFY(bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+Grave")},
            {QStringLiteral("action"), QStringLiteral("scratchpad term")},
        }));
        QVERIFY(!bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+Insert")},
            {QStringLiteral("action"), QStringLiteral("toggle-pip extra")},
        }));
        QVERIFY(!bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+Delete")},
            {QStringLiteral("action"), QStringLiteral("toggle-private extra")},
        }));
        QVERIFY(!bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+Home")},
            {QStringLiteral("action"), QStringLiteral("focus-left extra")},
        }));
        QVERIFY(!bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+End")},
            {QStringLiteral("action"), QStringLiteral("scratchpad ../bad")},
        }));
        QVERIFY(!bindsCtrl.addBindEx(QVariantMap{
            {QStringLiteral("combo"), QStringLiteral("Super+Alt+Prior")},
            {QStringLiteral("action"), QStringLiteral("scratchpad two words")},
        }));

        // 4. DecorationsPageController discovers nested phosphor-packages decoration packs.
        const QString pkgRoot = dir.filePath(QStringLiteral("packages"));
        const QString decoPack = pkgRoot + QStringLiteral("/pkg-one/decorations/nord-pack");
        QVERIFY(QDir().mkpath(decoPack));
        {
            QFile mf(decoPack + QStringLiteral("/manifest.json"));
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write(R"json({"id":"nord-pack","name":"Nord Pack","surfaceShaderPack":"glass"})json");
            mf.close();
        }
        DecorationsPageController decCtrl(QStringLiteral("phosphor:decorations"), &store);
        QVERIFY(decCtrl.addThemeSearchPath(pkgRoot));
        bool sawNord = false;
        for (const QVariant& item : decCtrl.availableDecorationThemes()) {
            if (item.toMap().value(QStringLiteral("id")).toString() == QLatin1String("nord-pack")) {
                sawNord = true;
                break;
            }
        }
        QVERIFY(sawNord);

        // 5. PluginHost discovers Luau plugins installed inside an isolated phosphor-packages store directory
        //    (plugin.luau, init.luau using package directory fallback ID, plugins/*.luau, and rejecting symlink
        //    escapes).
        const QString luauPkgDir = pkgRoot + QStringLiteral("/sample-luau-pkg");
        QVERIFY(QDir().mkpath(luauPkgDir));
        {
            QFile lf(luauPkgDir + QStringLiteral("/plugin.luau"));
            QVERIFY(lf.open(QIODevice::WriteOnly));
            lf.write(R"luau(
return {
    id = "pkg-hello",
    name = "Package Hello",
    onAction = function(action, args, ctx)
        return {}
    end,
}
)luau");
            lf.close();
        }
        const QString initPkgDir = pkgRoot + QStringLiteral("/auto-id-pkg");
        QVERIFY(QDir().mkpath(initPkgDir + QStringLiteral("/plugins")));
        {
            // Omits explicit id -> fallbackId must be "auto-id-pkg", not "init".
            QFile lf(initPkgDir + QStringLiteral("/init.luau"));
            QVERIFY(lf.open(QIODevice::WriteOnly));
            lf.write(R"luau(
return {
    name = "Auto Id Package",
    onAction = function(action, args, ctx)
        return {}
    end,
}
)luau");
            lf.close();
        }
        {
            QFile nf(initPkgDir + QStringLiteral("/plugins/nested-helper.luau"));
            QVERIFY(nf.open(QIODevice::WriteOnly));
            nf.write(R"luau(
return {
    id = "nested-helper",
    name = "Nested Helper",
}
)luau");
            nf.close();
        }
        // Outside file + symlink escape inside package must be ignored.
        const QString outsideDir = dir.filePath(QStringLiteral("outside"));
        QVERIFY(QDir().mkpath(outsideDir));
        {
            QFile of(outsideDir + QStringLiteral("/escape.luau"));
            QVERIFY(of.open(QIODevice::WriteOnly));
            of.write(R"luau(return { id = "escaped-plugin", name = "Escaped" })luau");
            of.close();
        }
        const QString escapePkgDir = pkgRoot + QStringLiteral("/escape-pkg");
        QVERIFY(QDir().mkpath(escapePkgDir));
        QVERIFY(QFile::link(outsideDir, escapePkgDir + QStringLiteral("/plugins")));

        // Isolate XDG/HOME so host user/system plugins are never loaded during unit tests.
        const auto saveEnv = [](const char* key) -> std::pair<bool, QByteArray> {
            return {qEnvironmentVariableIsSet(key), qgetenv(key)};
        };
        const auto prevRuntimeDir = saveEnv("XDG_RUNTIME_DIR");
        const auto prevHome = saveEnv("HOME");
        const auto prevCfg = saveEnv("XDG_CONFIG_HOME");
        const auto prevData = saveEnv("XDG_DATA_HOME");
        const auto prevDataDirs = saveEnv("XDG_DATA_DIRS");
        const QString isoHome = dir.filePath(QStringLiteral("iso-home"));
        QVERIFY(QDir().mkpath(isoHome + QStringLiteral("/.icons/cursor-only-theme")));
        QVERIFY(QDir().mkpath(isoHome + QStringLiteral("/.icons/valid-icon-theme")));
        {
            QFile cf(isoHome + QStringLiteral("/.icons/cursor-only-theme/index.theme"));
            QVERIFY(cf.open(QIODevice::WriteOnly));
            cf.write("[Icon Theme]\nName=Cursor Only\n");
            cf.close();
            QFile vf(isoHome + QStringLiteral("/.icons/valid-icon-theme/index.theme"));
            QVERIFY(vf.open(QIODevice::WriteOnly));
            vf.write("[Icon Theme]\nName=Valid Icons\nDirectories=24x24/actions\n");
            vf.close();
        }
        qputenv("XDG_RUNTIME_DIR", dir.path().toUtf8());
        qputenv("HOME", isoHome.toUtf8());
        qputenv("XDG_CONFIG_HOME", dir.filePath(QStringLiteral("iso-cfg")).toUtf8());
        qputenv("XDG_DATA_HOME", dir.filePath(QStringLiteral("iso-data")).toUtf8());
        qputenv("XDG_DATA_DIRS", dir.filePath(QStringLiteral("iso-sys")).toUtf8());
        const auto restoreEnv = qScopeGuard([&]() {
            auto put = [](const char* k, const std::pair<bool, QByteArray>& v) {
                if (v.first) {
                    qputenv(k, v.second);
                } else {
                    qunsetenv(k);
                }
            };
            put("XDG_RUNTIME_DIR", prevRuntimeDir);
            put("HOME", prevHome);
            put("XDG_CONFIG_HOME", prevCfg);
            put("XDG_DATA_HOME", prevData);
            put("XDG_DATA_DIRS", prevDataDirs);
        });

        // Verify cursor-only icon themes are filtered out while real icon themes are discovered.
        AppearancePageController iconCtrl(QStringLiteral("phosphor:appearance"), &store);
        QVERIFY(iconCtrl.availableIconThemes().contains(QStringLiteral("valid-icon-theme")));
        QVERIFY(!iconCtrl.availableIconThemes().contains(QStringLiteral("cursor-only-theme")));

        Compositor comp;
        std::vector<OutputSpec> specs{OutputSpec{}};
        specs.front().name = "HEADLESS-1";
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs)), "p14-pkg"));
        PluginHost host(&comp);
        PluginsConfig pcfg;
        pcfg.enabled = true;
        pcfg.paths = {pkgRoot};
        host.applyConfig(pcfg);
        QVERIFY(host.hasPlugin(QStringLiteral("pkg-hello")));
        QVERIFY(host.hasPlugin(QStringLiteral("auto-id-pkg")));
        QVERIFY(host.hasPlugin(QStringLiteral("nested-helper")));
        QVERIFY(!host.hasPlugin(QStringLiteral("escaped-plugin")));
        const PluginInvokeResult inv = host.invokeAction(QStringLiteral("pkg-hello"), QStringLiteral("ping"));
        QVERIFY(inv.ok);
        comp.shutdown();
    }

    void testFilterFixedWidthFonts()
    {
        using Candidate = AppearancePageController::FontCandidate;
        const QList<Candidate> candidates{
            {QStringLiteral("Manrope"), false, true},         {QStringLiteral("Noto Sans"), false, true},
            {QStringLiteral("Inter"), false, true},           {QStringLiteral("cursor.pcf"), true, false},
            {QStringLiteral("cursor.pcf.gz"), true, true},    {QStringLiteral("ter-u16n.pcf"), true, true},
            {QStringLiteral("ter-u16n.pcf.gz"), true, true},  {QStringLiteral("legacy.bdf"), true, true},
            {QStringLiteral("legacy.bdf.gz"), true, true},    {QStringLiteral("X11 Cursor"), true, true},
            {QStringLiteral("Fixed"), true, false},           {QStringLiteral("Zed Mono"), true, true},
            {QStringLiteral("Cascadia Code"), true, true},    {QStringLiteral("Liberation Mono"), true, true},
            {QStringLiteral("DejaVu Sans Mono"), true, true}, {QStringLiteral("Hack"), true, true},
            {QStringLiteral("IBM Plex Mono"), true, true},    {QStringLiteral("Noto Sans Mono"), true, true},
            {QStringLiteral("Iosevka"), true, true},          {QStringLiteral("Fira Code"), true, true},
            {QStringLiteral("JetBrains Mono"), true, true},   {QStringLiteral("JetBrains Mono"), true, true},
            {QStringLiteral("alpha mono"), true, true},       {QStringLiteral("   "), true, true},
        };

        const QStringList filtered = AppearancePageController::filterFixedWidthFonts(candidates);
        const QStringList expected{
            QStringLiteral("JetBrains Mono"),   QStringLiteral("Fira Code"),       QStringLiteral("Iosevka"),
            QStringLiteral("Noto Sans Mono"),   QStringLiteral("IBM Plex Mono"),   QStringLiteral("Hack"),
            QStringLiteral("DejaVu Sans Mono"), QStringLiteral("Liberation Mono"), QStringLiteral("alpha mono"),
            QStringLiteral("Cascadia Code"),    QStringLiteral("Zed Mono"),
        };
        QCOMPARE(filtered, expected);

        // In a guiless QCoreApplication, availableFixedWidthFonts() returns empty cleanly without aborting.
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        PhosphorConfigStore store(dir.filePath(QStringLiteral("config.json")));
        AppearancePageController ctrl(QStringLiteral("phosphor:appearance"), &store);
        QVERIFY(ctrl.availableFixedWidthFonts().isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestPhase14ControlModule)
#include "test_phase14_control_module.moc"
