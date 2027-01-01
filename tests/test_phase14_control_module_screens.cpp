// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// The screens of the settings module: the changes of the user, the question of Phosphor whether to keep them, and the
// entries of config.json. The question runs against a real compositor with two screens that are only in memory.

#include <nightlightscreensdomain.h>
#include <phosphorconfigstore.h>
#include <phosphoripcbridge.h>
#include <screensdomain.h>

#include <backend/HeadlessBackend.h>
#include <config/ConfigFileWatcher.h>
#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <ipc/ConfigIpcTarget.h>
#include <ipc/OutputsIpcTarget.h>

#include <PhosphorIpc/IpcRouter.h>

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QString>
#include <QTemporaryDir>
#include <QTest>
#include <QVariantMap>

#include <memory>
#include <utility>
#include <vector>

using namespace Phosphor;
using namespace Phosphor::ControlModule;

namespace {

const QString First = QStringLiteral("HEADLESS-1");
const QString Second = QStringLiteral("HEADLESS-2");

QJsonObject parsed(const QByteArray& json)
{
    return QJsonDocument::fromJson(json).object();
}

bool writeFile(const QString& path, const QByteArray& json)
{
    QFile file(path);
    return QJsonDocument::fromJson(json).isObject() && file.open(QIODevice::WriteOnly | QIODevice::Truncate)
        && file.write(json) == json.size();
}

QJsonObject readFile(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? parsed(file.readAll()) : QJsonObject();
}

/// The entry with @p name in a list of config.json
QJsonObject named(const QJsonValue& list, const QString& name)
{
    for (const QJsonValue& entry : list.toArray()) {
        if (entry.toObject().value(QLatin1String("name")).toString() == name) {
            return entry.toObject();
        }
    }
    return {};
}

/// An entry of `outputs.list`
QVariantMap connected(const QString& name, int x = 0)
{
    return {{QStringLiteral("name"), name},
            {QStringLiteral("make"), QStringLiteral("Acme")},
            {QStringLiteral("model"), QStringLiteral("M1")},
            {QStringLiteral("enabled"), true},
            {QStringLiteral("x"), x},
            {QStringLiteral("y"), 0},
            {QStringLiteral("width"), 1920},
            {QStringLiteral("height"), 1080},
            {QStringLiteral("pixelWidth"), 1920},
            {QStringLiteral("pixelHeight"), 1080},
            {QStringLiteral("refreshMilliHz"), 60000},
            {QStringLiteral("scale"), 1.0},
            {QStringLiteral("transform"), QStringLiteral("normal")}};
}

/// The entry of @p name in a list of ScreensDomain
QVariantMap shown(const QVariantList& list, const QString& name)
{
    for (const QVariant& entry : list) {
        if (entry.toMap().value(QLatin1String("name")).toString() == name) {
            return entry.toMap();
        }
    }
    return {};
}

/// A compositor with two screens, its configuration and its socket, and the settings that are connected to it
class Session final
{
public:
    Session()
        : m_runtimeDir(qgetenv("XDG_RUNTIME_DIR"))
    {
        qputenv("XDG_RUNTIME_DIR", m_dir.path().toUtf8());
    }

    ~Session()
    {
        closeSettings();
        router.stop();
        router.unregisterTarget(QStringLiteral("config"), config.get());
        router.unregisterTarget(QStringLiteral("outputs"), outputs.get());
        qputenv("XDG_RUNTIME_DIR", m_runtimeDir);
    }
    Q_DISABLE_COPY_MOVE(Session)

    [[nodiscard]] bool start(const QByteArray& json = "{}")
    {
        if (!m_dir.isValid() || !writeFile(path(), json)) {
            return false;
        }
        std::vector<OutputSpec> specs(2);
        for (std::size_t i = 0; i < specs.size(); ++i) {
            OutputSpec& spec = specs[i];
            spec.name = i == 0 ? "HEADLESS-1" : "HEADLESS-2";
            spec.make = "Acme";
            spec.model = i == 0 ? "M1" : "M2";
            spec.serial = i == 0 ? "SN-1" : "SN-2";
            spec.width = 1920;
            spec.height = 1080;
            spec.scale = 1.0;
            spec.modes = {OutputModeInfo{1920, 1080, 60000, true}, OutputModeInfo{1280, 720, 60000, false}};
        }
        if (!compositor.init(std::make_unique<HeadlessBackend>(std::move(specs)))) {
            return false;
        }
        m_manager = std::make_unique<PhosphorConfigManager>(path());
        if (!m_manager->reload()) {
            return false;
        }
        m_manager->applyTo(compositor, nullptr, nullptr);
        outputs = std::make_unique<OutputsIpcTarget>(&compositor, nullptr, &router);
        config = std::make_unique<ConfigIpcTarget>(m_manager.get(), &compositor, nullptr, nullptr, &router);
        outputs->setConfig(config.get());
        // Phosphor follows its file, as in the real program.
        ConfigFileWatcherHooks hooks;
        hooks.enabled = [] {
            return true;
        };
        hooks.turnsOn = [this] {
            return m_manager->fileTurnsWatchOn();
        };
        hooks.lock = [] {
            return ConfigWatchLock::Unlocked;
        };
        hooks.loaded = [this] {
            return m_manager->loadedFingerprint();
        };
        hooks.reload = [this] {
            (void)config->reload();
        };
        m_watcher = std::make_unique<ConfigFileWatcher>(m_manager->configPath(), std::move(hooks));
        config->setOnReloadedCallback([this] {
            ++reloads;
            m_watcher->onLoaded();
        });
        const QString socket = m_dir.filePath(QStringLiteral("p.sock"));
        if (!router.registerTarget(QStringLiteral("outputs"), outputs.get())
            || !router.registerTarget(QStringLiteral("config"), config.get()) || !router.start(socket)) {
            return false;
        }
        m_store = std::make_unique<PhosphorConfigStore>(path());
        bridge = std::make_unique<PhosphorIpcBridge>(socket);
        screens = std::make_unique<ScreensDomain>(m_store.get(), bridge.get());
        bridge->start();
        return QTest::qWaitFor([this] {
            return screens->screens().size() == 2;
        });
    }

    /// The window of the settings closes, without an answer.
    void closeSettings()
    {
        screens.reset();
        if (bridge) {
            bridge->stop();
        }
        bridge.reset();
    }

    [[nodiscard]] QString path() const
    {
        return m_dir.filePath(QStringLiteral("config.json"));
    }

    [[nodiscard]] QJsonObject file() const
    {
        return readFile(path());
    }

    /// What Phosphor shows now
    [[nodiscard]] QVariant live(const QString& name, const char* key)
    {
        return shown(outputs->list(), name).value(QLatin1String(key));
    }

    Compositor compositor;
    PhosphorIpc::IpcRouter router;
    std::unique_ptr<OutputsIpcTarget> outputs;
    std::unique_ptr<ConfigIpcTarget> config;
    std::unique_ptr<PhosphorIpcBridge> bridge;
    std::unique_ptr<ScreensDomain> screens;
    int reloads = 0;

private:
    QTemporaryDir m_dir;
    QByteArray m_runtimeDir;
    std::unique_ptr<PhosphorConfigManager> m_manager;
    std::unique_ptr<ConfigFileWatcher> m_watcher;
    std::unique_ptr<PhosphorConfigStore> m_store;
};

} // namespace

class TestPhase14ControlModuleScreens final : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void aKeptChangeGoesIntoTheFile()
    {
        Session session;
        QVERIFY(session.start());
        ScreensDomain& screens = *session.screens;
        QSignalSpy results(&screens, &ScreensDomain::applyResult);

        screens.setScreenScale(First, 1.5);
        screens.setScreenTransform(Second, QStringLiteral("90"));
        screens.setPrimaryScreen(Second);
        screens.setAllowTearing(true);
        QVERIFY(screens.isDirty());
        QCOMPARE(shown(screens.screens(), First).value(QLatin1String("width")).toInt(), 1280);
        // Nothing shows before the user applies it.
        QCOMPARE(session.live(First, "scale").toDouble(), 1.0);

        screens.apply();
        QTRY_VERIFY(screens.confirmSeconds() > 0);
        QCOMPARE(session.live(First, "scale").toDouble(), 1.5);
        QCOMPARE(session.live(Second, "transform").toString(), QStringLiteral("90"));
        QCOMPARE(session.live(Second, "primary").toBool(), true);
        // The file and the save wait for the answer.
        QCOMPARE(session.file(), QJsonObject());
        QCOMPARE(results.count(), 0);
        QVERIFY(screens.isDirty());
        // The question is about the changes as they are.
        screens.setScreenScale(First, 2.0);
        QCOMPARE(shown(screens.screens(), First).value(QLatin1String("scale")).toDouble(), 1.5);

        screens.keepSettings();
        QTRY_COMPARE(results.count(), 1);
        QVERIFY2(results.first().first().toBool(), qPrintable(results.first().at(1).toString()));
        QCOMPARE(screens.confirmSeconds(), 0);
        QVERIFY(!screens.isDirty());
        QVERIFY(!session.compositor.hasUnconfirmedOutputChanges());
        const QJsonObject first = named(session.file().value(QLatin1String("outputs")), First);
        QCOMPARE(first.value(QLatin1String("scale")).toDouble(), 1.5);
        QCOMPARE(first.value(QLatin1String("serial")).toString(), QStringLiteral("SN-1"));
        QVERIFY(!first.contains(QLatin1String("primary")));
        const QJsonObject second = named(session.file().value(QLatin1String("outputs")), Second);
        QCOMPARE(second.value(QLatin1String("transform")).toString(), QStringLiteral("90"));
        QCOMPARE(second.value(QLatin1String("primary")).toBool(), true);
        QCOMPARE(session.file().value(QLatin1String("display")).toObject().value(QLatin1String("allowTearing")),
                 QJsonValue(true));

        // Phosphor reads the file and shows the same.
        QTRY_VERIFY(session.reloads > 0);
        QCOMPARE(session.live(First, "scale").toDouble(), 1.5);
        QCOMPARE(session.live(Second, "transform").toString(), QStringLiteral("90"));
        QCOMPARE(session.live(Second, "primary").toBool(), true);
        QCOMPARE(session.live(First, "x"), shown(screens.screens(), First).value(QLatin1String("x")));
        QCOMPARE(session.live(Second, "x"), shown(screens.screens(), Second).value(QLatin1String("x")));
        QVERIFY(!screens.isDirty());
    }

    void goingBackKeepsTheOldStateAndSavesTheRest()
    {
        Session session;
        QVERIFY(session.start());
        ScreensDomain& screens = *session.screens;
        QSignalSpy results(&screens, &ScreensDomain::applyResult);

        screens.setScreenMode(First, 1280, 720, 60000);
        screens.setScreenEnabled(Second, false);
        screens.setScreenVrr(First, QStringLiteral("on"));
        screens.setAllowTearing(true);
        screens.apply();
        QTRY_VERIFY(screens.confirmSeconds() > 0);
        QCOMPARE(session.live(First, "pixelWidth").toInt(), 1280);
        QCOMPARE(session.live(Second, "enabled").toBool(), false);

        screens.goBack();
        QCOMPARE(screens.confirmSeconds(), 0);
        // It does not wait until the 15 seconds are over.
        QTRY_COMPARE_WITH_TIMEOUT(session.live(Second, "enabled").toBool(), true, 4000);
        QTRY_COMPARE(results.count(), 1);
        QVERIFY2(results.first().first().toBool(), qPrintable(results.first().at(1).toString()));
        QCOMPARE(session.live(First, "pixelWidth").toInt(), 1920);
        QVERIFY(!screens.isDirty());
        QCOMPARE(shown(screens.screens(), First).value(QLatin1String("pixelWidth")).toInt(), 1920);
        QCOMPARE(shown(screens.screens(), Second).value(QLatin1String("enabled")).toBool(), true);

        // The settings that show no other picture are saved.
        const QJsonObject file = session.file();
        QCOMPARE(file.value(QLatin1String("display")).toObject().value(QLatin1String("allowTearing")),
                 QJsonValue(true));
        const QJsonObject first = named(file.value(QLatin1String("outputs")), First);
        QCOMPARE(first.value(QLatin1String("vrr")).toString(), QStringLiteral("on"));
        QVERIFY(!first.contains(QLatin1String("width")));
        QVERIFY(named(file.value(QLatin1String("outputs")), Second).isEmpty());
        QTRY_VERIFY(session.reloads > 0);
        QCOMPARE(session.live(First, "pixelWidth").toInt(), 1920);
        QCOMPARE(session.live(Second, "enabled").toBool(), true);
    }

    // The screen with the window can be off, or show nothing. Then nobody can answer.
    void withNoAnswerTheOldStateComesBack()
    {
        Session session;
        QVERIFY(session.start());
        ScreensDomain& screens = *session.screens;
        QSignalSpy results(&screens, &ScreensDomain::applyResult);
        QSignalSpy seconds(&screens, &ScreensDomain::confirmSecondsChanged);

        screens.setScreenEnabled(First, false);
        screens.apply();
        QTRY_COMPARE(screens.confirmSeconds(), 15);
        QCOMPARE(session.live(First, "enabled").toBool(), false);
        QTRY_COMPARE_WITH_TIMEOUT(results.count(), 1, 20000);
        QVERIFY2(results.first().first().toBool(), qPrintable(results.first().at(1).toString()));
        QCOMPARE(screens.confirmSeconds(), 0);
        QVERIFY2(seconds.count() >= 15, qPrintable(QString::number(seconds.count())));
        QCOMPARE(session.live(First, "enabled").toBool(), true);
        QCOMPARE(shown(screens.screens(), First).value(QLatin1String("enabled")).toBool(), true);
        QVERIFY(!screens.isDirty());
        QCOMPARE(session.file(), QJsonObject());
    }

    void withTheWindowClosedTheOldStateComesBack()
    {
        Session session;
        QVERIFY(session.start());
        session.screens->setScreenEnabled(Second, false);
        session.screens->apply();
        QTRY_VERIFY(session.screens->confirmSeconds() > 0);
        QCOMPARE(session.live(Second, "enabled").toBool(), false);

        session.closeSettings();
        QTRY_COMPARE_WITH_TIMEOUT(session.live(Second, "enabled").toBool(), true, 20000);
        QCOMPARE(session.file(), QJsonObject());
    }

    void aLostConnectionEndsTheQuestion()
    {
        Session session;
        QVERIFY(session.start());
        ScreensDomain& screens = *session.screens;
        QSignalSpy results(&screens, &ScreensDomain::applyResult);
        screens.setScreenScale(First, 1.5);
        screens.apply();
        QTRY_VERIFY(screens.confirmSeconds() > 0);

        session.router.stop();
        QTRY_COMPARE(results.count(), 1);
        QCOMPARE(results.first().first().toBool(), false);
        QCOMPARE(results.first().at(1).toString(), QStringLiteral("Phosphor is not connected."));
        QCOMPARE(screens.confirmSeconds(), 0);
        QVERIFY(screens.screens().isEmpty());
        QCOMPARE(session.file(), QJsonObject());
    }

    void aRefusedChangeStaysAChange()
    {
        Session session;
        QVERIFY(session.start());
        ScreensDomain& screens = *session.screens;
        QSignalSpy results(&screens, &ScreensDomain::applyResult);
        screens.setScreenEnabled(First, false);
        screens.setScreenEnabled(Second, false);
        screens.apply();
        QTRY_COMPARE(results.count(), 1);
        QCOMPARE(results.first().first().toBool(), false);
        QVERIFY(!results.first().at(1).toString().isEmpty());
        QCOMPARE(screens.confirmSeconds(), 0);
        QVERIFY(screens.isDirty());
        QCOMPARE(session.live(First, "enabled").toBool(), true);
        QCOMPARE(session.file(), QJsonObject());

        screens.addScreenMode(First, 1, 1, 1);
        QTRY_VERIFY(!screens.actionError().isEmpty());
        screens.clearActionError();
        QCOMPARE(screens.actionError(), QString());
    }

    void anArrangementShowsAtOnceAndIsKeptByTheUser()
    {
        const QByteArray json = R"({"displayProfiles": [
            {"name": "Desk", "outputs": [{"name": "HEADLESS-1", "scale": 1}, {"name": "HEADLESS-2", "scale": 1}]},
            {"name": "Couch", "outputs": [{"name": "HEADLESS-1", "scale": 2}, {"name": "HEADLESS-2", "enabled": false}]}
        ]})";
        Session session;
        QVERIFY(session.start(json));
        ScreensDomain& screens = *session.screens;
        QSignalSpy results(&screens, &ScreensDomain::applyResult);
        const auto isActive = [&screens](const char* name) {
            return shown(screens.arrangements(), QString::fromLatin1(name)).value(QLatin1String("active")).toBool();
        };

        screens.useArrangement(QStringLiteral("Couch"));
        QTRY_VERIFY(screens.confirmSeconds() > 0);
        QCOMPARE(session.live(First, "scale").toDouble(), 2.0);
        QCOMPARE(session.live(Second, "enabled").toBool(), false);
        screens.goBack();
        QTRY_COMPARE_WITH_TIMEOUT(session.live(Second, "enabled").toBool(), true, 4000);
        QCOMPARE(session.live(First, "scale").toDouble(), 1.0);
        QVERIFY(!isActive("Couch"));
        QCOMPARE(session.file(), parsed(json));

        // A change that waits for a save stays one.
        screens.setVrrMode(QStringLiteral("on"));
        QTRY_COMPARE(shown(screens.screens(), First).value(QLatin1String("scale")).toDouble(), 1.0);
        screens.useArrangement(QStringLiteral("Couch"));
        QTRY_VERIFY(screens.confirmSeconds() > 0);
        screens.keepSettings();
        QTRY_VERIFY(isActive("Couch"));
        QCOMPARE(screens.actionError(), QString());
        QCOMPARE(session.live(First, "scale").toDouble(), 2.0);
        QCOMPARE(session.file().value(QLatin1String("activeDisplayProfile")).toString(), QStringLiteral("Couch"));
        QVERIFY(!session.file().contains(QLatin1String("display")));
        QVERIFY(screens.isDirty());
        QCOMPARE(screens.vrrMode(), QStringLiteral("on"));
        // An arrangement is no save of the page.
        QCOMPARE(results.count(), 0);

        // The changes of a screen go into the arrangement in use.
        screens.setScreenHdr(First, true);
        screens.apply();
        QCOMPARE(results.count(), 1);
        const QJsonValue profiles = session.file().value(QLatin1String("displayProfiles"));
        QCOMPARE(named(named(profiles, QStringLiteral("Couch")).value(QLatin1String("outputs")), First)
                     .value(QLatin1String("hdr")),
                 QJsonValue(true));
        QVERIFY(!named(named(profiles, QStringLiteral("Desk")).value(QLatin1String("outputs")), First)
                     .contains(QLatin1String("hdr")));
        QVERIFY(!session.file().contains(QLatin1String("outputs")));
    }

    void aMirrorEndsBesideTheOtherScreens()
    {
        Session session;
        QVERIFY(session.start());
        ScreensDomain& screens = *session.screens;
        QSignalSpy results(&screens, &ScreensDomain::applyResult);
        screens.setScreenMirror(Second, First);
        screens.apply();
        QTRY_VERIFY(screens.confirmSeconds() > 0);
        QCOMPARE(session.live(Second, "mirrorOf").toString(), First);
        screens.keepSettings();
        QTRY_COMPARE(results.count(), 1);
        QCOMPARE(named(session.file().value(QLatin1String("outputs")), Second).value(QLatin1String("mirrorOf")),
                 QJsonValue(First));

        QTRY_COMPARE(shown(screens.screens(), Second).value(QLatin1String("mirrorOf")).toString(), First);
        screens.setScreenMirror(Second, QString());
        QCOMPARE(shown(screens.screens(), Second).value(QLatin1String("x")).toInt(), 1920);
        screens.apply();
        QTRY_VERIFY(screens.confirmSeconds() > 0);
        screens.keepSettings();
        QTRY_COMPARE(results.count(), 2);
        QCOMPARE(session.live(Second, "mirrorOf").toString(), QString());
        QCOMPARE(session.live(Second, "x").toInt(), 1920);
        const QJsonObject entry = named(session.file().value(QLatin1String("outputs")), Second);
        QVERIFY(!entry.contains(QLatin1String("mirrorOf")));
        QCOMPARE(entry.value(QLatin1String("x")).toInt(), 1920);
    }

    void aChangeThatTheUserTakesBackIsNoChange()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("config.json"));
        QVERIFY(writeFile(path, "{}"));
        PhosphorConfigStore store(path);
        ScreensDomain screens(&store, nullptr);
        QSignalSpy dirty(&screens, &ScreensDomain::dirtyChanged);
        screens.setConnectedScreens({connected(QStringLiteral("DP-1"))});
        screens.setScreenScale(QStringLiteral("DP-1"), 1.25);
        QVERIFY(screens.isDirty());
        screens.setScreenScale(QStringLiteral("DP-1"), 0);
        QVERIFY(!screens.isDirty());
        QCOMPARE(dirty.count(), 2);
        // A screen that is not connected has nothing to change.
        screens.setScreenScale(QStringLiteral("DP-9"), 2);
        QVERIFY(!screens.isDirty());
        // A screen that goes away takes its changes with it.
        screens.setScreenVrr(QStringLiteral("DP-1"), QStringLiteral("on"));
        QVERIFY(screens.isDirty());
        screens.setConnectedScreens({});
        QVERIFY(!screens.isDirty());

        screens.setConnectedScreens({connected(QStringLiteral("DP-1"))});
        screens.setScreenVrr(QStringLiteral("DP-1"), QStringLiteral("on"));
        screens.discard();
        QVERIFY(!screens.isDirty());
        QCOMPARE(shown(screens.screens(), QStringLiteral("DP-1")).value(QLatin1String("vrr")).toString(),
                 QStringLiteral("off"));
    }

    // Two monitors of one kind without a serial number differ only in the connector.
    void twoEqualMonitorsHaveTheirOwnEntries()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("config.json"));
        QVERIFY(writeFile(
            path, R"({"outputs": [{"name": "DP-1", "make": "Acme", "model": "M1", "scale": 1, "vrr": "on"}]})"));
        PhosphorConfigStore store(path);
        ScreensDomain screens(&store, nullptr);
        const QString first = QStringLiteral("DP-1");
        const QString second = QStringLiteral("DP-2");
        screens.setConnectedScreens({connected(first), connected(second, 1920)});
        QVERIFY(screens.savedScreens().isEmpty());
        QCOMPARE(shown(screens.screens(), second).value(QLatin1String("vrr")).toString(), QStringLiteral("on"));

        screens.setScreenVrr(second, QStringLiteral("off"));
        QCOMPARE(shown(screens.screens(), first).value(QLatin1String("vrr")).toString(), QStringLiteral("on"));
        screens.apply();
        QVERIFY(!screens.isDirty());
        const QJsonValue outputs = readFile(path).value(QLatin1String("outputs"));
        QCOMPARE(outputs.toArray().size(), 2);
        QCOMPARE(named(outputs, first).value(QLatin1String("vrr")).toString(), QStringLiteral("on"));
        QCOMPARE(named(outputs, second).value(QLatin1String("vrr")).toString(), QStringLiteral("off"));

        ScreensDomain read(&store, nullptr);
        read.setConnectedScreens({connected(first), connected(second, 1920)});
        QCOMPARE(shown(read.screens(), first).value(QLatin1String("vrr")).toString(), QStringLiteral("on"));
        QCOMPARE(shown(read.screens(), second).value(QLatin1String("vrr")).toString(), QStringLiteral("off"));

        // The page Night light of the shell finds the same entry.
        NightLightScreensDomain nightLight(&store, nullptr);
        nightLight.setConnectedOutputs({connected(first), connected(second, 1920)});
        nightLight.setScreenNightLight(second, false);
        nightLight.apply();
        const QJsonValue after = readFile(path).value(QLatin1String("outputs"));
        QCOMPARE(after.toArray().size(), 2);
        QVERIFY(!named(after, first).contains(QLatin1String("nightLight")));
        QCOMPARE(named(after, second).value(QLatin1String("nightLight")), QJsonValue(false));
    }

    // An entry ends the rule for new screens, so what the rule gave must stay.
    void theRuleForNewScreensGoesIntoANewEntry()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("config.json"));
        const QByteArray rule = R"({"scale": 2, "vrr": "fullscreen", "hdr": true, "transform": "180"})";
        QVERIFY(writeFile(path, R"({"display": {"newOutputFallback": )" + rule + "}}"));
        PhosphorConfigStore store(path);
        ScreensDomain screens(&store, nullptr);
        const QString name = QStringLiteral("DP-1");
        QVariantMap live = connected(name);
        live.insert(QStringLiteral("scale"), 2.0);
        live.insert(QStringLiteral("transform"), QStringLiteral("180"));
        screens.setConnectedScreens({live});
        const QVariantMap before = shown(screens.screens(), name);
        QCOMPARE(before.value(QLatin1String("automaticScale")).toBool(), true);
        QCOMPARE(before.value(QLatin1String("vrr")).toString(), QStringLiteral("fullscreen"));
        QCOMPARE(before.value(QLatin1String("hdr")).toBool(), true);

        screens.setScreenDirectScanout(name, false);
        screens.apply();
        const QJsonObject entry = named(readFile(path).value(QLatin1String("outputs")), name);
        QCOMPARE(entry.value(QLatin1String("directScanout")), QJsonValue(false));
        QCOMPARE(entry.value(QLatin1String("scale")).toDouble(), 2.0);
        QCOMPARE(entry.value(QLatin1String("vrr")).toString(), QStringLiteral("fullscreen"));
        QCOMPARE(entry.value(QLatin1String("hdr")), QJsonValue(true));
        QCOMPARE(entry.value(QLatin1String("transform")).toString(), QStringLiteral("180"));
        QCOMPARE(readFile(path).value(QLatin1String("display")).toObject().value(QLatin1String("newOutputFallback")),
                 QJsonValue(parsed(rule)));
    }

    void oneScreenIsThePrimaryOne()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("config.json"));
        QVERIFY(writeFile(path, R"({"outputs": [{"name": "DP-1", "primary": true}, {"name": "DP-2"}]})"));
        PhosphorConfigStore store(path);
        ScreensDomain screens(&store, nullptr);
        QVariantMap first = connected(QStringLiteral("DP-1"));
        first.insert(QStringLiteral("primary"), true);
        screens.setConnectedScreens({first, connected(QStringLiteral("DP-2"), 1920)});
        screens.setPrimaryScreen(QStringLiteral("DP-2"));
        QCOMPARE(shown(screens.screens(), QStringLiteral("DP-1")).value(QLatin1String("primary")).toBool(), false);
        QCOMPARE(shown(screens.screens(), QStringLiteral("DP-2")).value(QLatin1String("primary")).toBool(), true);
        screens.apply();
        const QJsonValue outputs = readFile(path).value(QLatin1String("outputs"));
        QVERIFY(!named(outputs, QStringLiteral("DP-1")).contains(QLatin1String("primary")));
        QCOMPARE(named(outputs, QStringLiteral("DP-2")).value(QLatin1String("primary")), QJsonValue(true));
    }

    void oneScreenCanHaveTheValuesForAllAgain()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("config.json"));
        QVERIFY(writeFile(path, R"({"outputs": [{"name": "DP-1", "vrr": "on", "vfrIdle": true, "hdr": true,
                                                 "sdrBrightnessNits": 300}]})"));
        PhosphorConfigStore store(path);
        ScreensDomain screens(&store, nullptr);
        const QString name = QStringLiteral("DP-1");
        screens.setConnectedScreens({connected(name)});
        QCOMPARE(shown(screens.screens(), name).value(QLatin1String("ownRefresh")).toBool(), true);
        QCOMPARE(shown(screens.screens(), name).value(QLatin1String("ownColor")).toBool(), true);
        screens.resetScreenRefresh(name);
        QCOMPARE(shown(screens.screens(), name).value(QLatin1String("ownRefresh")).toBool(), false);
        QCOMPARE(shown(screens.screens(), name).value(QLatin1String("vrr")).toString(), QStringLiteral("off"));
        QCOMPARE(shown(screens.screens(), name).value(QLatin1String("ownColor")).toBool(), true);
        screens.resetScreenColor(name);
        QCOMPARE(shown(screens.screens(), name).value(QLatin1String("sdrBrightnessNits")).toDouble(), 200.0);
        screens.apply();
        QCOMPARE(readFile(path).value(QLatin1String("outputs")).toArray().first().toObject(),
                 parsed(R"({"name": "DP-1"})"));
    }

    void arrangementsHaveNamesOfTheirOwn()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("config.json"));
        QVERIFY(writeFile(path, R"({"displayProfiles": [{"name": "Desk", "outputs": [], "own": 1}]})"));
        PhosphorConfigStore store(path);
        ScreensDomain screens(&store, nullptr);
        screens.setConnectedScreens({connected(QStringLiteral("DP-1"))});
        QVERIFY(!screens.saveArrangement(QStringLiteral("  ")));
        QVERIFY(screens.saveArrangement(QStringLiteral(" Couch ")));
        QVERIFY(!screens.renameArrangement(QStringLiteral("Couch"), QStringLiteral("Desk")));
        QVERIFY(!screens.renameArrangement(QStringLiteral("Couch"), QString()));
        QVERIFY(screens.renameArrangement(QStringLiteral("Couch"), QStringLiteral("Sofa")));
        screens.apply();
        QJsonObject file = readFile(path);
        QCOMPARE(file.value(QLatin1String("activeDisplayProfile")).toString(), QStringLiteral("Sofa"));
        QCOMPARE(file.value(QLatin1String("displayProfiles")).toArray().size(), 2);
        QCOMPARE(named(file.value(QLatin1String("displayProfiles")), QStringLiteral("Desk")),
                 parsed(R"({"name": "Desk", "outputs": [], "own": 1})"));
        QCOMPARE(named(file.value(QLatin1String("displayProfiles")), QStringLiteral("Sofa"))
                     .value(QLatin1String("outputs"))
                     .toArray()
                     .size(),
                 1);

        // Without a connection the choice of an arrangement is a change like any other.
        screens.useArrangement(QStringLiteral("Desk"));
        QCOMPARE(screens.confirmSeconds(), 0);
        QVERIFY(screens.isDirty());
        QVERIFY(screens.removeArrangement(QStringLiteral("Sofa")));
        screens.apply();
        file = readFile(path);
        QCOMPARE(file.value(QLatin1String("activeDisplayProfile")).toString(), QStringLiteral("Desk"));
        QCOMPARE(file.value(QLatin1String("displayProfiles")).toArray().size(), 1);
    }
};

QTEST_GUILESS_MAIN(TestPhase14ControlModuleScreens)
#include "test_phase14_control_module_screens.moc"
